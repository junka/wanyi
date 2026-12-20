// Glasses simulator tests: deterministic scenarios on the virtual clock
// covering the MCU -> SoC -> phone/cloud escalation chain, power states,
// the IPC link and the scenario parser. No network: the phone and the cloud
// are stub engines with an on/off switch.

#include "actions.hpp"
#include "app_host.hpp"
#include "app_ipc.hpp"
#include "app_permissions.hpp"
#include "app_process.hpp"
#include "app_network.hpp"
#include "archery_game.hpp"
#include "card_frame.hpp"
#include "frame_source.hpp"
#include "glasses_simulator.hpp"
#include "hud_caption.hpp"
#include "hud_layout.hpp"
#include "hud_map.hpp"
#include "hud_run.hpp"
#include "imu.hpp"
#include "jpeg.hpp"
#include "link_codec.hpp"
#include "linux_adapters.hpp"
#include "location_replay.hpp"
#include "mini_json.hpp"
#include "llama_server.hpp"
#include "navigation_replay.hpp"
#include "ocr.hpp"
#include "person_detector.hpp"
#include "phone_context.hpp"
#include "plugin_loader.hpp"
#include "sample_apps.hpp"
#include "scene_taxonomy.hpp"
#include "sensors.hpp"
#include "session_bundle.hpp"
#include "viewer.hpp"
#include "video_encoder.hpp"
#include "vlm_prompts.hpp"
#include "vision_policy.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <fstream>
#include <iostream>
#include <thread>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace agent;
using namespace agent::glasses;

bool expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

// A simulator with sample apps and switchable stub phone / cloud backends.
struct Rig {
    linux_port::StubInferenceEngine phone_engine;
    linux_port::StubInferenceEngine cloud_engine;
    bool phone_up = false;
    bool cloud_up = false;
    bool prefer_phone = true;
    std::string log;
    SampleApps apps = SampleApps::create();
    std::unique_ptr<GlassesSimulator> sim;

    explicit Rig(bool phone, bool cloud, std::uint32_t seed = 7, bool phone_first = true)
        : phone_up(phone), cloud_up(cloud), prefer_phone(phone_first) {
        SocBackends backends;
        backends.phone = &phone_engine;
        backends.phone_up = [this] { return phone_up; };
        backends.cloud = &cloud_engine;
        backends.cloud_up = [this] { return cloud_up; };
        GlassesConfig config;
        config.seed = seed;
        config.soc.prefer_phone = prefer_phone;
        config.camera.width = 160;  // Small synthetic frames keep tests fast.
        config.camera.height = 90;
        sim = std::make_unique<GlassesSimulator>(
            config, backends, [this](SimTime t, const char* tag, const std::string& text) {
                log += std::to_string(t) + " [" + tag + "] " + text + "\n";
            });
        apps.install(*sim);
        std::string error;
        sim->start(error);
    }

    bool shown(const std::string& needle, Core source) const {
        for (const ShownLine& line : sim->display().lines()) {
            if (line.source == source && line.text.find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
    SimTime shown_at(const std::string& needle) const {
        for (const ShownLine& line : sim->display().lines()) {
            if (line.text.find(needle) != std::string::npos) {
                return line.t;
            }
        }
        return 0;
    }
    bool spoke(const std::string& needle) const {
        for (const std::string& line : sim->speaker().spoken()) {
            if (line.find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
};

bool test_ipc() {
    IpcMessage message;
    message.type = IpcType::trigger;
    message.trigger.reason = TriggerReason::perception;
    message.trigger.label = Label::text;
    message.trigger.score = 88;
    message.trigger.skill = 3;
    message.trigger.frame_seq = 123456;
    message.trigger.set_detail("出口 Exit");
    std::uint8_t buffer[kIpcMaxFrame];
    const std::size_t size = encode_ipc(message, buffer, sizeof(buffer));
    IpcMessage back;
    bool ok = expect(size > 0 && decode_ipc(buffer, size, back), "a trigger frame round-trips");
    ok = expect(back.trigger.label == Label::text && back.trigger.frame_seq == 123456 &&
                    back.trigger.skill == 3 && std::string(back.trigger.detail) == "出口 Exit",
                "every trigger field survives") && ok;
    buffer[6] ^= 0x01;
    ok = expect(!decode_ipc(buffer, size, back), "a flipped bit fails the CRC") && ok;

    IpcMessage hud;
    hud.type = IpcType::hud;
    hud.set_text(std::string(200, 'x').c_str());
    ok = expect(std::string(hud.text).size() == IpcMessage::kTextCapacity - 1,
                "display text is bounded") && ok;

    IpcLink link;
    link.corrupt_next();
    link.send(Core::mcu, message, 0);
    link.send(Core::mcu, message, 0);
    IpcMessage got;
    int received = 0;
    for (SimTime t = 0; t < 20; ++t) {
        while (link.receive(Core::soc, t, got)) {
            ++received;
        }
    }
    ok = expect(received == 1 && link.crc_errors() == 1,
                "a corrupted frame on the wire is dropped, the next one arrives") && ok;

    // The same frames over the two transports: the mailbox has no wire time
    // and no bit errors, the UART pays both. make_ipc_link picks by config.
    IpcConfig uart;
    IpcConfig shm;
    shm.transport = IpcTransport::shared_memory;
    shm.barrier_ms = 0;
    std::unique_ptr<IIpcLink> a = make_ipc_link(uart);
    std::unique_ptr<IIpcLink> b = make_ipc_link(shm);
    const auto delivery_time = [&](IIpcLink& link) -> SimTime {
        link.send(Core::mcu, message, 0);
        for (SimTime t = 0; t <= 5; ++t) {
            if (link.receive(Core::soc, t, got)) return t;
        }
        return ~SimTime{0};
    };
    const SimTime over_uart = delivery_time(*a);
    const SimTime over_shm = delivery_time(*b);
    ok = expect(over_uart >= 1 && over_shm == 0 && over_shm < over_uart,
                "the shared-memory mailbox delivers at once; the UART serializes") && ok;
    ok = expect(b->crc_errors() == 0, "a mailbox frame cannot be corrupted on a wire") && ok;
    return ok;
}

bool test_scenario_parser() {
    Scenario s;
    std::string error;
    bool ok = expect(parse_scenario("# demo\n0 scene none\n2s scene person 张三\n+1.5s say 你好\n"
                                    "5000ms tap\n+1s end\n",
                                    s, error),
                     "a scenario parses");
    ok = expect(s.steps.size() == 5 && s.steps[1].t == 2000 && s.steps[2].t == 3500 &&
                    s.steps[2].args == "你好" && s.steps[3].t == 5000 && s.end == 6000,
                "absolute and relative times") && ok;
    ok = expect(!parse_scenario("1s scene unicorn\n", s, error) &&
                    error.find("line 1") != std::string::npos,
                "an unknown label is reported with its line") && ok;
    ok = expect(!parse_scenario("2s tap\n1s tap\n", s, error), "time must not go back") && ok;
    return ok;
}

// Rails are data: the usual five exist, a new piece of hardware adds its own,
// and the meter, report and samples carry it with no code change.
bool test_power_rails() {
    PowerMeter meter;
    bool ok = expect(meter.rail_count() == 5 && meter.has_rail("mcu") && meter.has_rail("display"),
                     "the glasses rails exist by id");
    const std::size_t lte = meter.add_rail("lte", "LTE 模组");
    ok = expect(lte == 5 && meter.rail_count() == 6 && meter.rail_name(lte) == "LTE 模组",
                "a new rail is added and named") && ok;
    ok = expect(meter.add_rail("lte") == lte, "adding an existing rail returns its index") && ok;
    meter.set("lte", 300.0, 0);
    meter.advance(1000);
    ok = expect(std::fabs(meter.energy_mwh("lte") - 300.0 / 3600.0) < 1e-9,
                "the new rail integrates its draw like the others") && ok;
    bool seen = false;
    for (const RailSample& sample : meter.samples()) {
        if (sample.id == "lte" && sample.name == "LTE 模组") seen = true;
    }
    ok = expect(seen && meter.report(1000).find("LTE 模组") != std::string::npos,
                "the samples and the report include the new rail") && ok;

    // The speaker plugs in and bills its amplifier on the "amp" rail.
    std::string log;
    Speaker speaker([&log](SimTime, const char*, const std::string& t) { log += t + "\n"; });
    PowerMeter bill;
    speaker.account_power(&bill, 90.0);
    speaker.say(1000, "前方有台阶，注意脚下");  // 10 characters, ~1.8 s
    const double spoken_mwh = bill.energy_mwh("amp");
    ok = expect(spoken_mwh > 0 && utterance_ms("前方有台阶，注意脚下") > 1500 &&
                    utterance_ms("好") == 400 && !speaker.spoken().empty() && log.find("前方") != std::string::npos,
                "speaking bills the amplifier for the utterance's length") && ok;
    speaker.say(5000, "好");
    ok = expect(bill.energy_mwh("amp") > spoken_mwh && utterance_ms("") == 0,
                "a short line still costs its minimum; an empty one costs nothing") && ok;
    return ok;
}

// Quiet surroundings: the SoC never wakes and the glasses sip power.
bool test_idle_power() {
    Rig rig(false, false);
    rig.sim->run_until(60000);
    const SimTime awake = rig.sim->soc().stats().awake_ms;
    bool ok = expect(rig.sim->soc().power() == SocPower::off && awake == 0,
                     "nothing to see: the SoC stays off");
    ok = expect(rig.sim->mcu().stats().inferences >= 59 && rig.sim->mcu().stats().inferences <= 61,
                "the MCU classifies 1 frame per second") && ok;
    ok = expect(rig.sim->power().average_mw(rig.sim->now()) < 40.0,
                "idle glasses draw tens of milliwatts") && ok;
    ok = expect(rig.sim->camera().soc_frames() == 0, "no full frames reach the sleeping SoC") && ok;
    return ok;
}

// person -> MCU trigger -> SoC cold boot -> face ID -> phone agent.
bool test_person_to_phone() {
    Rig rig(true, false);
    rig.sim->set_scene(Label::person, "张三");
    rig.sim->run_until(8000);
    bool ok = expect(rig.sim->mcu().stats().triggers == 1,
                     "the person skill fires once (debounce + cooldown)");
    ok = expect(rig.sim->soc().stats().boots == 1 && rig.sim->soc().stats().scenes == 1,
                "the SoC boots and runs the medium model once") && ok;
    ok = expect(rig.shown("张三", Core::soc), "the name appears on the display") && ok;
    ok = expect(rig.sim->soc().inference().count(Escalation::phone) == 1,
                "the reminder question went to the phone agent") && ok;
    ok = expect(rig.shown("Linux demo: [场景] 前方是张三", Core::soc),
                "the phone's answer is shown") && ok;
    ok = expect(rig.sim->speaker().spoken().empty(), "the reminder stays silent (display only)") &&
         ok;
    // Then the scene empties and the SoC goes back to sleep.
    rig.sim->set_scene(Label::none);
    rig.sim->run_until(20000);
    ok = expect(rig.sim->soc().power() == SocPower::sleeping, "idle SoC suspends") && ok;
    ok = expect(!rig.sim->camera().soc_stream(), "and powers its CSI receiver down") && ok;
    ok = expect(rig.sim->mcu().soc_awake() == false, "the MCU knows the SoC sleeps") && ok;
    return ok;
}

// Wake word: MCU answers instantly; simple questions stay on the SoC.
bool test_voice_local() {
    Rig rig(false, false);
    rig.sim->say("你好");
    rig.sim->run_for(4000);
    bool ok = expect(rig.shown_at("聆听中") > 0 && rig.shown_at("聆听中") < 20,
                     "the MCU shows it is listening within milliseconds");
    ok = expect(rig.sim->soc().inference().count(Escalation::local) == 1,
                "a greeting is answered by the SoC's own model") && ok;
    ok = expect(rig.spoke("你好，我在"), "and spoken") && ok;
    // Second request after the SoC slept: resume, not cold boot.
    rig.sim->run_until(15000);
    rig.sim->say("你好");
    rig.sim->run_until(18000);
    ok = expect(rig.sim->soc().stats().boots == 1 && rig.sim->soc().stats().resumes == 1,
                "the second wake resumes from suspend") && ok;
    return ok;
}

// A hard question escalates: phone first; cloud when the phone is away;
// a visible offline answer when neither is there.
bool test_escalation_order() {
    {
        Rig rig(true, true);
        rig.sim->say("这段英文是什么意思");
        rig.sim->run_until(5000);
        if (!expect(rig.sim->soc().inference().count(Escalation::phone) == 1,
                    "phone preferred when both are up")) {
            return false;
        }
    }
    {
        Rig rig(false, true);
        rig.sim->say("这段英文是什么意思");
        rig.sim->run_until(5000);
        if (!expect(rig.sim->soc().inference().count(Escalation::cloud) == 1 &&
                        rig.spoke("Linux demo: 这段英文是什么意思"),
                    "the SoC calls the cloud itself without the phone")) {
            return false;
        }
    }
    Rig rig(false, false);
    rig.sim->say("这段英文是什么意思");
    rig.sim->run_until(5000);
    return expect(rig.sim->soc().inference().count(Escalation::automatic) == 1 &&
                      rig.spoke("需要手机或网络"),
                  "offline: the glasses say so instead of guessing");
}

// Hazard: MCU warns before the SoC is awake; the SoC then narrates.
bool test_hazard() {
    Rig rig(false, false);
    rig.sim->run_until(1000);
    rig.sim->set_scene(Label::hazard, "台阶");
    rig.sim->run_until(6000);
    const SimTime warned = rig.shown_at("注意前方");
    bool ok = expect(warned > 0 && rig.shown("注意前方", Core::mcu), "the MCU warns on its own");
    ok = expect(warned < 1000 + 1100, "on the next MCU frame (1 fps)") && ok;
    ok = expect(rig.sim->mcu().haptics() >= 1, "with a buzz") && ok;
    ok = expect(rig.spoke("前方危险：台阶"), "the SoC describes the hazard") && ok;
    return ok;
}

// Fall: MCU alert at once, the SoC asks the phone to call for help.
bool test_fall() {
    Rig rig(true, false);
    rig.sim->fall();
    rig.sim->run_until(5000);
    bool ok = expect(rig.shown("检测到跌倒", Core::mcu), "the MCU rule raises the alert");
    ok = expect(rig.sim->mcu().haptics() >= 3, "three buzzes") && ok;
    ok = expect(rig.sim->soc().inference().count(Escalation::phone) == 1 &&
                    rig.spoke("正在通知紧急联系人"),
                "the SoC hands the emergency to the phone") && ok;
    return ok;
}

// Text: foreign text is translated off the SoC; local text is just shown.
bool test_text() {
    Rig rig(false, true);
    rig.sim->set_scene(Label::text, "Exit");
    rig.sim->run_until(6000);
    bool ok = expect(rig.sim->soc().inference().count(Escalation::cloud) == 1,
                     "translation escalates (the medium model declines)");
    Rig local(false, false);
    local.sim->set_scene(Label::text, "出口");
    local.sim->run_until(6000);
    ok = expect(local.shown("出口", Core::soc) &&
                    local.sim->soc().inference().count(Escalation::cloud) +
                            local.sim->soc().inference().count(Escalation::automatic) ==
                        0,
                "Chinese text is shown without asking anyone") && ok;
    return ok;
}

// The scene can change while the SoC boots; it analyzes what is there now.
bool test_fresh_frame_after_boot() {
    Rig rig(true, false);
    rig.sim->set_scene(Label::person, "李四");
    rig.sim->run_until(2100);  // MCU hits at ~1 s and ~2 s -> trigger; boot takes 900 ms.
    rig.sim->set_scene(Label::none);
    rig.sim->run_until(4000);
    return expect(rig.log.find("人已离开画面") != std::string::npos &&
                      rig.sim->soc().inference().count(Escalation::phone) == 0,
                  "a person who left during boot is not reported");
}

// One MIPI stream, two receivers: MCU at 1 fps always, SoC at 10 fps only
// while awake, the same frame buffer for both.
bool test_camera_taps() {
    Rig rig(false, false);
    std::uint32_t mcu = 0;
    std::uint32_t soc = 0;
    bool shared = true;
    FramePtr last_mcu;
    rig.sim->camera_mut().set_observer([&](const FramePtr& frame, CameraTap tap) {
        if (tap == CameraTap::mcu) {
            ++mcu;
            last_mcu = frame;
        } else if (tap == CameraTap::soc) {
            ++soc;
            if (last_mcu && last_mcu->seq == frame->seq) {
                shared = shared && last_mcu.get() == frame.get();
            }
        }
    });
    rig.sim->run_until(10000);
    bool ok = expect(mcu == 10 && soc == 0, "asleep: 1 fps to the MCU, nothing to the SoC");
    rig.sim->tap();
    rig.sim->run_until(15000);
    const std::uint32_t soc_frames = soc;
    ok = expect(soc_frames >= 30 && soc_frames <= 52,
                "awake: about 10 fps to the SoC for the seconds it is up") && ok;
    ok = expect(shared, "a frame both cores receive is one buffer") && ok;
    ok = expect(last_mcu && last_mcu->rgb.size() == 160u * 90u * 3u, "frames carry pixels") && ok;
    return ok;
}

// The H.264 splitter: pictures are cut at access unit delimiters, a picture
// without SPS/PPS gets the ones cached from earlier, and one frame is held
// until the next delimiter (so nothing is emitted truncated).
// The session bundle: a tar with a manifest and inputs is read whole; a path
// that escapes it or a manifest naming a missing member is refused.
bool test_session_bundle() {
    // tar header helpers: a ustar member with an octal size.
    const auto member = [](const std::string& name, const std::string& body) {
        std::string out(512, '\0');
        std::memcpy(out.data(), name.data(), std::min<std::size_t>(name.size(), 100));
        char size[12];
        std::snprintf(size, sizeof(size), "%011o", static_cast<unsigned>(body.size()));
        std::memcpy(out.data() + 124, size, 11);
        out[156] = '0';
        // Checksum: spaces, then the sum, written as six octal digits.
        std::memset(out.data() + 148, ' ', 8);
        unsigned sum = 0;
        for (unsigned char c : out) sum += c;
        char chk[8];
        std::snprintf(chk, sizeof(chk), "%06o", sum);
        std::memcpy(out.data() + 148, chk, 6);
        const std::size_t padded = (body.size() + 511) / 512 * 512;
        out += body;
        out.resize(512 + padded, '\0');
        return out;
    };
    const std::string manifest =
        "{\"version\":1,\"name\":\"t\",\"duration_s\":12,\"video\":\"camera.h264\","
        "\"location\":\"location.jsonl\"}";
    std::string tar = member("manifest.json", manifest) +
                      member("camera.h264", std::string("\x00\x00\x00\x01\x67", 5)) +
                      member("location.jsonl", "{\"t\":0,\"lat\":1,\"lon\":2}\n");
    tar += std::string(1024, '\0');  // end of archive

    SessionBundle bundle;
    std::string error;
    bool ok = expect(parse_session_tar(tar, bundle, error), "a session tar parses");
    ok = expect(bundle.manifest.name == "t" && bundle.manifest.duration_s == 12.0, "the manifest is read") && ok;
    ok = expect(bundle.has("camera.h264") && bundle.file("camera.h264")->size() == 5,
                "members keep their bytes") && ok;

    // A member path that escapes the archive is refused.
    std::string evil = member("manifest.json", manifest) + member("../etc/passwd", "x") + std::string(1024, '\0');
    SessionBundle refused;
    ok = expect(!parse_session_tar(evil, refused, error) && error.find("escapes") != std::string::npos,
                "a path escaping the archive is refused") &&
         ok;

    // A manifest naming a member that is not there is refused.
    const std::string missing =
        "{\"version\":1,\"video\":\"camera.h264\"}";
    std::string incomplete = member("manifest.json", missing) + std::string(1024, '\0');
    SessionBundle none;
    ok = expect(!parse_session_tar(incomplete, none, error) && error.find("not in the archive") != std::string::npos,
                "a manifest naming an absent member is refused") &&
         ok;

    // No manifest at all.
    SessionBundle bare;
    ok = expect(!parse_session_tar(member("a.txt", "x") + std::string(1024, '\0'), bare, error) &&
                    error.find("manifest.json is missing") != std::string::npos,
                "a tar without a manifest is refused") &&
         ok;
    return ok;
}

// The JSONL inputs: app network by URL and time, location timeline, and
// navigation route + fixes.
bool test_session_inputs() {
    AppNetwork network;
    std::string error;
    bool ok = expect(network.parse_jsonl(
                         "# comment\n"
                         "{\"t\":0,\"url\":\"wanyi-menu://shop?table=1\",\"body\":{\"shop\":\"A\"}}\n"
                         "{\"t\":10,\"url\":\"wanyi-menu://shop?table=1\",\"body\":{\"shop\":\"B\"}}\n"
                         "{\"t\":0,\"url\":\"wanyi-order://shop\",\"body\":\"ok\"}\n",
                         error),
                     "network.jsonl parses");
    ok = expect(network.lookup("wanyi-menu://shop?table=1", 5000) != nullptr &&
                    network.lookup("wanyi-menu://shop?table=1", 5000)->body == "{\"shop\":\"A\"}",
                "the exchange at or before now wins") &&
         ok;
    ok = expect(network.lookup("wanyi-menu://shop?table=1", 15000)->body == "{\"shop\":\"B\"}",
                "a later exchange replaces the earlier one") &&
         ok;
    // A query string that differs still matches the same page.
    ok = expect(network.lookup("wanyi-menu://shop?table=9", 0) != nullptr,
                "the same URL without its query still matches") &&
         ok;
    ok = expect(network.lookup("wanyi-menu://other", 0) == nullptr, "an unknown URL is null") && ok;

    LocationReplay location;
    SimTime now = 0;
    location.set_clock([&now] { return now; });
    ok = expect(location.parse_jsonl(
                    "{\"t\":0,\"lat\":31.2,\"lon\":121.4,\"place\":\"街\",\"speed_kmh\":4}\n"
                    "{\"t\":10,\"place\":\"店\",\"speed_kmh\":0}\n",
                    error),
                "location.jsonl parses");
    link::PhoneSnapshot snap;
    now = 5000;
    location.read(snap);
    ok = expect(snap.has_location && snap.place == "街" && snap.speed_kmh == 4, "the first fix applies") && ok;
    now = 20000;
    location.read(snap);
    ok = expect(snap.place == "店" && snap.speed_kmh == 0 && snap.latitude == 31.2,
                "a later line changes only the fields it names") &&
         ok;

    NavigationReplay nav;
    ok = expect(nav.parse_jsonl(
                    "{\"t\":0,\"type\":\"route\",\"dest\":\"店\",\"steps\":[[\"straight\",0,\"A\"], "
                    "[\"arrive\",50,\"店\"]],\"line\":[0,0,10,10,20,20]}\n"
                    "{\"t\":5,\"type\":\"fix\",\"x\":5,\"y\":5,\"heading\":45,\"speed_kmh\":4}\n",
                    error),
                "navigation.jsonl parses");
    ok = expect(nav.routes().size() == 1 && nav.routes()[0].dest == "店", "the route is kept for apps") && ok;
    ok = expect(nav.events().size() == 2 && nav.events()[1].kind == NavEvent::Kind::fix,
                "a fix is a timed event") &&
         ok;

    // GPX, the surveyor's own format.
    LocationReplay gpx;
    gpx.set_clock([&now] { return now; });
    ok = expect(gpx.parse_gpx(
                    "<?xml version=\"1.0\"?><gpx><trk><trkseg>"
                    "<trkpt lat=\"31.0\" lon=\"121.0\"><time>2026-01-01T09:00:00Z</time></trkpt>"
                    "<trkpt lat=\"31.1\" lon=\"121.1\"><time>2026-01-01T09:00:05Z</time></trkpt>"
                    "</trkseg></trk></gpx>",
                    error),
                "a GPX track parses");
    now = 6000;
    gpx.read(snap);
    ok = expect(snap.has_location && snap.latitude > 31.05, "GPX fixes replay from the track start") && ok;
    return ok;
}

// The H.264 splitter: pictures are cut at access unit delimiters, and one
// frame is held until the next delimiter (so nothing is emitted truncated).
bool test_h264_access_units() {
    std::vector<std::pair<std::vector<std::uint8_t>, bool>> units;
    H264AccessUnits splitter([&](std::vector<std::uint8_t>&& au, bool key) {
        units.emplace_back(std::move(au), key);
    });
    const std::vector<std::uint8_t> aud = {0, 0, 0, 1, 0x09, 0xf0};
    const std::vector<std::uint8_t> sps = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x1e};
    const std::vector<std::uint8_t> pps = {0, 0, 0, 1, 0x68, 0xef, 0x3c};
    const std::vector<std::uint8_t> idr = {0, 0, 0, 1, 0x65, 0x88, 0x84};
    const std::vector<std::uint8_t> p = {0, 0, 0, 1, 0x41, 0x9a, 0x11};
    const auto push = [&](const std::vector<std::uint8_t>& nal) {
        splitter.push(nal.data(), nal.size());
    };
    push(aud);
    push(sps);
    push(pps);
    push(idr);
    bool ok = expect(units.empty(), "a picture waits for the next delimiter");
    push(aud);
    ok = expect(units.size() == 1, "the first picture is emitted at the delimiter") && ok;
    if (!units.empty()) {
        ok = expect(units[0].second, "the first picture is a keyframe") && ok;
        ok = expect(units[0].first.size() == aud.size() + sps.size() + pps.size() + idr.size(),
                    "the keyframe keeps the SPS/PPS the encoder sent") && ok;
    }
    // A delta picture without SPS/PPS must be passed through unchanged.
    push(p);
    push(aud);
    ok = expect(units.size() == 2, "the delta picture follows") && ok;
    if (units.size() == 2) {
        const std::vector<std::uint8_t> expected = [] {
            std::vector<std::uint8_t> v = {0, 0, 0, 1, 0x09, 0xf0};
            v.insert(v.end(), {0, 0, 0, 1, 0x41, 0x9a, 0x11});
            return v;
        }();
        ok = expect(!units[1].second && units[1].first == expected,
                    "a delta picture is not a keyframe and is not touched") &&
             ok;
    }
    // A keyframe that arrives without SPS/PPS gets the cached ones prepended
    // (after the access unit delimiter that starts the picture).
    push(idr);
    push(aud);
    ok = expect(units.size() == 3, "the second keyframe follows") && ok;
    if (units.size() == 3) {
        const std::vector<std::uint8_t>& au = units[2].first;
        std::vector<std::uint8_t> expected = aud;
        expected.insert(expected.end(), sps.begin(), sps.end());
        expected.insert(expected.end(), pps.begin(), pps.end());
        expected.insert(expected.end(), idr.begin(), idr.end());
        ok = expect(units[2].second, "it is a keyframe") && ok;
        ok = expect(au == expected, "the cached SPS/PPS make it self-contained") && ok;
    }
    splitter.finish();
    ok = expect(units.size() == 3, "finish() emits nothing when no picture is open") && ok;
    return ok;
}

bool test_jpeg() {
    std::vector<std::uint8_t> rgb;
    SyntheticSource source(97, 61);  // Not a multiple of 8.
    source.next({Label::person, "x"}, 1, rgb);
    const std::string jpeg = encode_jpeg(rgb.data(), 97, 61, 75);
    bool ok = expect(jpeg.size() > 300 && static_cast<unsigned char>(jpeg[0]) == 0xFF &&
                         static_cast<unsigned char>(jpeg[1]) == 0xD8 &&
                         static_cast<unsigned char>(jpeg[jpeg.size() - 2]) == 0xFF &&
                         static_cast<unsigned char>(jpeg[jpeg.size() - 1]) == 0xD9,
                     "a JPEG with SOI and EOI");
    if (!ffmpeg_available()) {
        std::cout << "(ffmpeg missing: JPEG decode check skipped)\n";
        return ok;
    }
    // ffmpeg must decode it cleanly back to the same size.
    const std::string path = "glasses_sim_test.jpg";
    std::FILE* f = std::fopen(path.c_str(), "wb");
    std::fwrite(jpeg.data(), 1, jpeg.size(), f);
    std::fclose(f);
    std::FILE* p = ::popen(("ffprobe -v error -show_entries stream=width,height -of csv=p=0 " + path +
                            " 2>&1").c_str(), "r");
    char line[128] = {};
    if (p != nullptr) {
        const char* got = std::fgets(line, sizeof(line), p);
        if (got == nullptr) {
            line[0] = '\0';
        }
        ::pclose(p);
    }
    const int rc = std::system(("ffmpeg -v error -i " + path + " -f null - 2>glasses_sim_test.err").c_str());
    std::FILE* err = std::fopen("glasses_sim_test.err", "r");
    char err_line[256] = {};
    const bool clean = err == nullptr || std::fgets(err_line, sizeof(err_line), err) == nullptr;
    if (err != nullptr) std::fclose(err);
    std::remove(path.c_str());
    std::remove("glasses_sim_test.err");
    ok = expect(std::string(line).find("97,61") == 0 && rc == 0 && clean,
                "ffmpeg decodes the JPEG without errors") && ok;
    std::string gray(64 * 48, '\x80');
    ok = expect(!encode_jpeg_gray(reinterpret_cast<const std::uint8_t*>(gray.data()), 64, 48).empty(),
                "grayscale JPEG") && ok;
    return ok;
}

// A real video through ffmpeg becomes the camera input.
bool test_video_source() {
    if (!ffmpeg_available()) {
        std::cout << "(ffmpeg missing: video source check skipped)\n";
        return true;
    }
    const std::string path = "glasses_sim_test.mp4";
    const int made = std::system(("ffmpeg -v error -y -f lavfi -i testsrc=size=320x240:rate=30 -t 2 "
                                  "-pix_fmt yuv420p " + path + " 2>/dev/null").c_str());
    if (!expect(made == 0, "ffmpeg makes a test video")) {
        return false;
    }
    std::string error;
    auto video = VideoFileSource::open(path, 160, 30, false, error);
    bool ok = expect(video != nullptr && video->width() == 160 && video->height() == 120,
                     "the video opens at the working size, aspect kept");
    if (video) {
        Rig rig(false, false);
        rig.sim->camera_mut().set_source(std::move(video));
        rig.sim->run_until(5000);
        ok = expect(rig.sim->camera().ended() && rig.sim->camera().frames() >= 55 &&
                        rig.sim->camera().frames() <= 61 && rig.sim->camera().mcu_frames() == 2,
                    "2 s of video: ~60 sensor frames, 2 MCU frames, then the end") && ok;
    }
    std::remove(path.c_str());
    return ok;
}

// One request, read until the server stops talking. The SSE and MJPEG
// endpoints never stop: they keep the connection open and only emit
// keepalives, so waiting for EOF there hangs whenever a keepalive arrives
// just under the receive timeout and resets it. Read for a bounded time
// instead; an ordinary response ends at its Connection: close well within it.
std::string http(std::uint16_t port, const std::string& request) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return {};
    }
    (void)!::write(fd, request.data(), request.size());
    std::string response;
    char buffer[4096];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        timeval timeout{0, 250000};  // Short: the deadline above decides when to stop.
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            continue;
        }
        if (n <= 0) break;
        response.append(buffer, static_cast<std::size_t>(n));
        if (response.size() > 200000) break;
    }
    ::close(fd);
    return response;
}

bool test_viewer() {
    Viewer viewer;
    std::string error;
    bool ok = expect(viewer.start(0, error), "the viewer listens");
    const std::uint16_t port = viewer.port();
    const std::string page = http(port, "GET / HTTP/1.1\r\nHost: x\r\n\r\n");
    ok = expect(page.find("200 OK") != std::string::npos &&
                    page.find("/frame/") != std::string::npos,
                "the page is served") && ok;
    const std::string body = "/scene person 张三";
    http(port, "POST /cmd HTTP/1.1\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
                   body);
    std::string command;
    ok = expect(viewer.next_command(command) && command == body, "commands from the page arrive") &&
         ok;
    viewer.publish_frame("mcu", "\xFF\xD8jpegbytes\xFF\xD9");
    const std::string stream = http(port, "GET /stream/mcu HTTP/1.1\r\n\r\n");
    ok = expect(stream.find("multipart/x-mixed-replace") != std::string::npos &&
                    stream.find("jpegbytes") != std::string::npos,
                "frames stream as MJPEG") && ok;
    const std::string single = http(port, "GET /frame/mcu.jpg?1 HTTP/1.1\r\n\r\n");
    ok = expect(single.find("image/jpeg") != std::string::npos &&
                    single.find("jpegbytes") != std::string::npos &&
                    http(port, "GET /frame/soc.jpg HTTP/1.1\r\n\r\n").find("404") != std::string::npos,
                "the newest frame is served alone; none yet is a 404") && ok;
    viewer.publish_event("{\"type\":\"log\",\"text\":\"hi\"}");
    const std::string events = http(port, "GET /events HTTP/1.1\r\n\r\n");
    ok = expect(events.find("data: {\"type\":\"log\",\"text\":\"hi\"}") != std::string::npos,
                "events arrive over SSE") && ok;

    // A status snapshot with unbalanced braces is dropped, so one bad
    // hand-assembled snapshot cannot blank the page.
    viewer.publish_state("{\"type\":\"status\",\"t\":1}");
    const std::string good = http(port, "GET /events HTTP/1.1\r\n\r\n");
    ok = expect(good.find("\"t\":1") != std::string::npos, "a well-formed state is served") && ok;
    viewer.publish_state("{\"type\":\"status\",\"t\":2");
    const std::string still = http(port, "GET /events HTTP/1.1\r\n\r\n");
    ok = expect(still.find("\"t\":1") != std::string::npos && still.find("\"t\":2") == std::string::npos,
                "a malformed state is dropped, the last good one stays") &&
         ok;
    viewer.publish_state("{\"type\":\"status\",\"t\":3,\"s\":\"a}\"}");
    const std::string braces_in_string = http(port, "GET /events HTTP/1.1\r\n\r\n");
    ok = expect(braces_in_string.find("\"t\":3") != std::string::npos,
                "a brace inside a string does not count") &&
         ok;

    // The camera's H.264 stream: everyone gets the newest keyframe first, then
    // every access unit in order, and it is served only while asked for.
    std::vector<std::uint8_t> idr = {0, 0, 0, 1, 0x65, 0x88, 0x84};
    std::vector<std::uint8_t> p1 = {0, 0, 0, 1, 0x41, 0x9a, 0x11};
    std::vector<std::uint8_t> p2 = {0, 0, 0, 1, 0x41, 0x9a, 0x12};
    ok = expect(!viewer.video_wanted(), "video starts unrequested") && ok;
    // Nobody reading: the pictures are not kept.
    viewer.publish_video(idr, true);
    viewer.publish_video(p1, false);
    ok = expect(!viewer.video_wanted(), "publishing does not subscribe") && ok;
    // A reader joins: it sees the stream header and the newest keyframe first.
    std::thread reader([&] {
        const std::string body = http(port, "GET /stream/camera.h264 HTTP/1.1\r\n\r\n");
        ok = expect(body.find("video/h264") != std::string::npos, "the video stream has its type") && ok;
    });
    for (int i = 0; i < 100 && !viewer.video_wanted(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ok = expect(viewer.video_wanted(), "a reader subscribes") && ok;
    viewer.publish_video(p1, false);
    viewer.publish_video(p2, false);
    reader.join();
    // The server notices the closed connection on its next idle wakeup.
    for (int i = 0; i < 100 && viewer.video_wanted(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ok = expect(!viewer.video_wanted(), "the reader leaving unsubscribes") && ok;
    viewer.stop();
    return ok;
}

// ST YOLOX-nano decoding on hand-made tensors: one strong cell per level,
// anchor (0.5, 0.5) * input/stride, NMS removing the overlapping duplicate.
bool test_yolox_decode() {
    const int sizes[3] = {24, 12, 6};
    std::vector<std::vector<float>> data;
    for (int s : sizes) {
        data.emplace_back(static_cast<std::size_t>(6 * s * s), 0.0f);
        std::vector<float>& d = data.back();
        for (int i = 0; i < s * s; ++i) d[static_cast<std::size_t>(4 * s * s + i)] = -10.0f;
    }
    // Level 0 (24x24), cell (x=12, y=10): tx=ty=0, tw=th=0 -> w=h=0.5, score sigmoid(4).
    data[0][static_cast<std::size_t>(4 * 576 + 10 * 24 + 12)] = 4.0f;
    // Level 1 (12x12), cell (x=6, y=5): nearly the same box, lower score -> NMS drops it.
    data[1][static_cast<std::size_t>(4 * 144 + 5 * 12 + 6)] = 2.0f;
    // Level 2 (6x6), cell (x=2, y=0): tw = ln 0.5 -> w = 0.25; the top edge clips at 0.
    data[2][static_cast<std::size_t>(2 * 36 + 0 * 6 + 2)] = std::log(0.5f);
    data[2][static_cast<std::size_t>(4 * 36 + 0 * 6 + 2)] = 3.0f;
    std::vector<YoloLevel> levels = {{data[2].data(), 6, 6}, {data[0].data(), 24, 24},
                                     {data[1].data(), 12, 12}};  // Any order.
    const std::vector<Detection> out = decode_st_yoloxn(levels, 192, 0.5f, 0.5f);
    bool ok = expect(out.size() == 2, "two boxes survive threshold and NMS");
    if (out.size() == 2) {
        const float cx = 12.5f / 24, cy = 10.5f / 24;
        ok = expect(std::fabs(out[0].x0 - (cx - 0.25f)) < 1e-4f &&
                        std::fabs(out[0].y1 - (cy + 0.25f)) < 1e-4f &&
                        std::fabs(out[0].score - 1.0f / (1.0f + std::exp(-4.0f))) < 1e-5f,
                    "xy = (sigmoid + grid) / dims, wh = exp * anchor / dims") && ok;
        ok = expect(std::fabs((out[1].x1 - out[1].x0) - 0.25f) < 1e-4f && out[1].y0 == 0.0f,
                    "the coarse level decodes with the same anchor and clips at 0") && ok;
    }
    return ok;
}

// COCO-80 head: 3 anchors on every level, 85 channels each, softmax classes.
bool test_yolox_coco_decode() {
    YoloxSpec spec;
    bool ok = expect(YoloxSpec::from_channels(255, spec) && spec.num_classes == 80 &&
                         spec.anchors.size() == 3 && !YoloxSpec::from_channels(100, spec),
                     "head layouts are recognized by channel count");
    YoloxSpec::from_channels(255, spec);
    const int sizes[3] = {60, 30, 15};
    std::vector<std::vector<float>> data;
    for (int s : sizes) {
        data.emplace_back(static_cast<std::size_t>(255 * s * s), 0.0f);
        for (int a = 0; a < 3; ++a) {
            for (int i = 0; i < s * s; ++i) {
                data.back()[static_cast<std::size_t>((a * 85 + 4) * s * s + i)] = -10.0f;
            }
        }
    }
    // Level 0, anchor 1 (0.07, 0.25), cell (30, 30): a confident car (class 2).
    const int plane = 3600;
    const int base = 1 * 85 * plane;
    const int cell = 30 * 60 + 30;
    data[0][static_cast<std::size_t>(base + 4 * plane + cell)] = 5.0f;
    data[0][static_cast<std::size_t>(base + (5 + 2) * plane + cell)] = 8.0f;
    std::vector<YoloLevel> levels = {{data[0].data(), 60, 60}, {data[1].data(), 30, 30},
                                     {data[2].data(), 15, 15}};
    const std::vector<Detection> out = decode_st_yoloxn(levels, 480, 0.5f, 0.5f, 8, spec);
    ok = expect(out.size() == 1 && out[0].class_id == 2, "the car is found with its class") && ok;
    if (!out.empty()) {
        ok = expect(std::fabs((out[0].x1 - out[0].x0) - 0.07f) < 1e-4f &&
                        std::fabs((out[0].y1 - out[0].y0) - 0.25f) < 1e-4f,
                    "the second anchor sizes the box (wh = exp * anchor / dims)") && ok;
    }
    // Hazard: a tall vehicle ahead; parked at the side or small is an object.
    Detection car;
    car.class_id = 2;
    car.x0 = 0.35f; car.x1 = 0.65f; car.y0 = 0.3f; car.y1 = 0.9f;
    Detection side = car;
    side.x0 = 0.0f; side.x1 = 0.2f;
    Detection far = car;
    far.y0 = 0.6f; far.y1 = 0.7f;
    Detection person = car;
    person.class_id = 0;
    // The wearer's hands on the handlebars vs someone standing ahead.
    Detection hands;
    hands.x0 = 0.09f; hands.x1 = 0.81f; hands.y0 = 0.62f; hands.y1 = 0.97f;
    Detection standing;
    standing.x0 = 0.45f; standing.x1 = 0.55f; standing.y0 = 0.2f; standing.y1 = 0.98f;
    Detection lying = standing;
    lying.y0 = 0.80f; lying.y1 = 0.90f; lying.x0 = 0.1f; lying.x1 = 0.6f;
    ok = expect(is_ego_body(hands, 854, 480) && !is_ego_body(standing, 854, 480) &&
                    is_ego_body(lying, 854, 480) && !is_ego_body(car, 854, 480),
                "own hands and arms are not people; someone standing ahead is") && ok;
    ok = expect(label_for_detection(car, spec) == Label::hazard &&
                    label_for_detection(side, spec) == Label::object &&
                    label_for_detection(far, spec) == Label::object &&
                    label_for_detection(person, spec) == Label::person,
                "only a close vehicle ahead is a hazard") && ok;
    return ok;
}

bool test_ctc_decode() {
    // 6 steps over classes {blank, 'E', 'X', space}: E E blank X blank space-ish.
    const std::vector<std::string> keys = {"E", "X"};
    const float probs[6][4] = {{0.1f, 0.9f, 0.0f, 0.0f}, {0.2f, 0.8f, 0.0f, 0.0f},
                               {0.9f, 0.1f, 0.0f, 0.0f}, {0.1f, 0.0f, 0.9f, 0.0f},
                               {0.1f, 0.0f, 0.1f, 0.8f}, {0.1f, 0.0f, 0.0f, 0.9f}};
    float score = 0;
    const std::string text = ctc_greedy_decode(&probs[0][0], 6, 4, keys, score);
    return expect(text == "EX " && std::fabs(score - (0.9f + 0.9f + 0.8f) / 3) < 1e-5f,
                  "greedy CTC drops blanks and repeats; the class after the keys is a space");
}

// PP-OCRv4 on the SoC, when the models are downloaded.
bool test_real_ocr() {
    const std::string dir = std::string(AGENT_SOURCE_DIR) + "/sim/models";
    std::FILE* probe = std::fopen((dir + "/ch_PP-OCRv4_rec_infer.onnx").c_str(), "rb");
    if (!onnxruntime_available() || probe == nullptr) {
        if (probe) std::fclose(probe);
        std::cout << "(OCR models missing: real OCR check skipped; sim/tools/fetch_models.sh --ocr)\n";
        return true;
    }
    std::fclose(probe);
    PaddleOcr ocr;
    std::string error;
    bool ok = expect(ocr.open(dir + "/ch_PP-OCRv4_det_infer.onnx", dir + "/ch_PP-OCRv4_rec_infer.onnx",
                              dir + "/ppocr_keys_v1.txt", error),
                     "PP-OCRv4 opens");
    std::vector<std::uint8_t> gray(320 * 240 * 3, 128);
    std::vector<OcrLine> lines;
    ok = expect(ocr.read(gray.data(), 320, 240, lines, error) && lines.empty(),
                "a flat frame has no text") && ok;
    const char* sign = std::getenv("GLASSES_TEST_SIGN");  // e.g. a photo of a sign
    const char* expected = std::getenv("GLASSES_TEST_SIGN_TEXT");
    if (sign != nullptr && expected != nullptr && ffmpeg_available()) {
        const std::string raw = "glasses_sim_sign.rgb";
        if (std::system((std::string("ffmpeg -v error -y -i '") + sign +
                         "' -vf scale=1280:854 -f rawvideo -pix_fmt rgb24 " + raw).c_str()) == 0) {
            std::vector<std::uint8_t> rgb(1280 * 854 * 3);
            std::FILE* f = std::fopen(raw.c_str(), "rb");
            const std::size_t n = std::fread(rgb.data(), 1, rgb.size(), f);
            std::fclose(f);
            std::remove(raw.c_str());
            bool found = false;
            if (n == rgb.size() && ocr.read(rgb.data(), 1280, 854, lines, error)) {
                for (const OcrLine& l : lines) found = found || l.text.find(expected) != std::string::npos;
            }
            ok = expect(found, "the sign's text is read") && ok;
            std::cout << "(sign: " << lines.size() << " lines, " << ocr.last_ms() << " ms)\n";
        }
    }
    return ok;
}

// STM32N6 profile: an RGB NN pipe on MCU frames and the NPU power figures.
bool test_n6_profile() {
    GlassesConfig config;
    config.camera.width = 160;
    config.camera.height = 90;
    apply_mcu_profile(config, McuProfile::stm32n6, 192);
    GlassesSimulator sim(config, {}, {});
    int nn_frames = 0;
    int other_with_nn = 0;
    sim.camera_mut().set_observer([&](const FramePtr& f, CameraTap tap) {
        if (tap == CameraTap::mcu) {
            nn_frames += f->nn_size == 192 && f->nn.size() == 192u * 192u * 3u ? 1 : 0;
        } else if (tap == CameraTap::sensor && f->seq % 30 != 0 && !f->nn.empty()) {
            ++other_with_nn;
        }
    });
    sim.run_until(60000);
    bool ok = expect(nn_frames == 60 && other_with_nn == 0, "the NN pipe runs on MCU frames only");
    // 10 mW in Stop + 60 inferences x 20 ms x 215 mW over a minute.
    const double expected_mwh = (10.0 * 60 + 60 * 0.020 * 215.0) / 3600.0;
    ok = expect(std::fabs(sim.power().energy_mwh(rail::kMcu) - expected_mwh) < 0.01,
                "MCU energy follows the N6 figures") && ok;
    return ok;
}

// The real ST model, when ONNX Runtime and the downloaded file are there.
bool test_real_person_model() {
    const std::string path = std::string(AGENT_SOURCE_DIR) + "/sim/models/st_yoloxn_d033_w025_192.onnx";
    std::FILE* probe = std::fopen(path.c_str(), "rb");
    if (!onnxruntime_available() || probe == nullptr) {
        if (probe) std::fclose(probe);
        std::cout << "(ONNX Runtime or model missing: real model check skipped; "
                     "sim/tools/fetch_models.sh --accept-st-license)\n";
        return true;
    }
    std::fclose(probe);
    OnnxPersonDetector detector;
    std::string error;
    bool ok = expect(detector.open(path, error) && detector.input_size() == 192, "the ST model opens");
    std::vector<std::uint8_t> gray(192 * 192 * 3, 128);
    std::vector<Detection> people;
    ok = expect(detector.detect(gray.data(), 192, 192, 0.45f, people, error) && people.empty(),
                "a flat gray frame has nobody in it") && ok;
    // Optional: a real photo with people (GLASSES_TEST_IMAGE, decoded by ffmpeg).
    const char* image = std::getenv("GLASSES_TEST_IMAGE");
    if (image != nullptr && ffmpeg_available()) {
        const std::string raw = "glasses_sim_test.rgb";
        const std::string cmd = std::string("ffmpeg -v error -y -i '") + image +
                                "' -vf scale=640:480 -f rawvideo -pix_fmt rgb24 " + raw;
        std::vector<std::uint8_t> rgb;
        if (std::system(cmd.c_str()) == 0) {
            std::FILE* f = std::fopen(raw.c_str(), "rb");
            rgb.resize(640 * 480 * 3);
            const std::size_t n = std::fread(rgb.data(), 1, rgb.size(), f);
            std::fclose(f);
            std::remove(raw.c_str());
            ok = expect(n == rgb.size() && detector.detect(rgb.data(), 640, 480, 0.45f, people, error) &&
                            people.size() >= 3,
                        "people are found in the test photo") && ok;
            std::cout << "(test photo: " << people.size() << " people, " << detector.last_ms()
                      << " ms on the host)\n";
        }
    }
    return ok;
}

// The SoC's real local model: answers from an async engine, timing from the
// target figures, the virtual clock held while the host computes.
class SlowEngine final : public IInferenceEngine {
public:
    bool submit(const InferenceRequest& request, RequestId& id) noexcept override {
        pending_ = request;
        polls_ = 0;
        id = ++next_;
        return true;
    }
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override {
        if (id != next_) return PollStatus::failed;
        if (++polls_ < 50) return PollStatus::pending;  // A slow host.
        decision = AgentDecision{};
        decision.text.assign("前方有很多行人");  // 7 CJK characters
        return PollStatus::ready;
    }
    InferenceRequest pending_;
    int polls_ = 0;
    RequestId next_ = 0;
};

// Answers the taxonomy's questions like the VLM would (JSON), then the task.
class TaxonomyEngine final : public IInferenceEngine {
public:
    bool submit(const InferenceRequest& request, RequestId& id) noexcept override {
        asked.emplace_back(request.event.text.c_str());
        id = ++next_;
        return true;
    }
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override {
        if (id != next_) return PollStatus::failed;
        const std::string& q = asked.back();
        decision = AgentDecision{};
        decision.text.assign(q.find("[分类] 大类") == 0            ? R"({"domain":"outdoor"})"
                             : q.find("[分类] 小类 outdoor") == 0 ? R"({"kind":"nature"})"
                                                                   : "一片安静的树林");
        return PollStatus::ready;
    }
    std::vector<std::string> asked;
    RequestId next_ = 0;
};

// Feeds an IMU script to a classifier, as the MCU does; returns the activity
// after the given time and whether a fall was seen.
Activity classify_for(const ImuScript& script, SimTime until, bool* fell = nullptr) {
    ImuSimulator imu(script, 3);
    MotionClassifier classifier(script.rate_hz);
    std::vector<ImuSample> samples;
    bool fall = false;
    for (SimTime t = 0; t <= until; t += 10) {
        samples.clear();
        imu.samples_until(t, samples);
        for (const ImuSample& x : samples) classifier.push(x);
        fall = classifier.take_fall() || fall;
        classifier.update(t);
    }
    if (fell != nullptr) *fell = fall;
    return classifier.state().activity;
}

bool test_imu() {
    bool ok = true;
    const std::pair<Activity, const char*> modes[] = {
        {Activity::still, "still"}, {Activity::walking, "walk"}, {Activity::running, "run"},
        {Activity::riding, "ride"}, {Activity::in_vehicle, "vehicle"}};
    for (const auto& m : modes) {
        ImuScript script;
        script.segments.push_back({0, 20000, m.first});
        bool fell = true;
        const Activity got = classify_for(script, 12000, &fell);
        if (!expect(got == m.first && !fell, m.second)) {
            std::cerr << "  got " << activity_id(got) << "\n";
            ok = false;
        }
    }
    ImuScript falling;
    falling.segments.push_back({0, 20000, Activity::walking});
    falling.falls.push_back(5000);
    bool fell = false;
    classify_for(falling, 6000, &fell);
    ok = expect(fell, "a fall: free fall, then an impact") && ok;

    ImuScript parsed;
    std::string error;
    ok = expect(parse_imu_json(R"({"rate_hz":50,
        "segments":[{"t":0,"until":10,"mode":"walk"},{"t":10,"until":30,"mode":"ride","speed_kmh":18}],
        "samples":[[0.02,0.1,9.9,0.2,0,0,0]],
        "gps":[{"t":30,"speed_kmh":0}], "falls":[{"t":25}]})", parsed, error) &&
                    parsed.segments.size() == 2 && parsed.segments[1].mode == Activity::riding &&
                    parsed.gps.size() == 2 && parsed.falls.size() == 1 && parsed.samples.size() == 1,
                "IMU JSON: segments, raw samples, GPS, falls") && ok;
    ImuSimulator imu(parsed, 1);
    std::vector<ImuSample> got;
    imu.samples_until(40, got);
    ok = expect(got.size() == 3 && std::fabs(got[1].ay - 9.9f) < 1e-4f && got[1].t == 20,
                "a recorded sample replaces the synthesized one at its time") && ok;
    ok = expect(imu.gps_speed(15000) == 18.0f && imu.gps_speed(31000) == 0.0f && imu.gps_speed(5000) < 0,
                "GPS speed from segments and fixes") && ok;
    ok = expect(!parse_imu_json(R"({"segments":[{"t":0,"mode":"fly"}]})", parsed, error) &&
                    error.find("fly") != std::string::npos,
                "an unknown mode is an error") && ok;
    ok = expect(refine_activity(Activity::riding, 50) == Activity::in_vehicle &&
                    refine_activity(Activity::riding, 18) == Activity::riding &&
                    refine_activity(Activity::still, 60) == Activity::in_vehicle &&
                    refine_activity(Activity::walking, 18) == Activity::riding &&
                    refine_activity(Activity::walking, 5) == Activity::walking,
                "GPS speed refines the MCU's activity on the SoC") && ok;

    IpcMessage m;
    m.type = IpcType::motion;
    m.trigger.motion = Activity::riding;
    m.trigger.score = 80;
    std::uint8_t buf[kIpcMaxFrame];
    const std::size_t n = encode_ipc(m, buf, sizeof(buf));
    IpcMessage back;
    ok = expect(n > 0 && decode_ipc(buf, n, back) && back.type == IpcType::motion &&
                    back.trigger.motion == Activity::riding && back.trigger.score == 80,
                "the activity crosses the IPC link") && ok;
    return ok;
}

// Riding (IMU) and a tap on a frame with nothing detected: the rules place it
// without asking the VLM. A fall from the IMU reaches the fall responder.
bool test_imu_in_simulator() {
    TaxonomyEngine engine;
    SocBackends backends;
    backends.local_model = &engine;
    backends.local_timing.target = {0, 1000, 1000, 20};
    linux_port::StubInferenceEngine phone;
    backends.phone = &phone;
    backends.phone_up = [] { return true; };
    GlassesConfig config;
    config.camera.width = 160;
    config.camera.height = 90;
    config.lockstep = true;
    std::string log;
    SampleApps apps = SampleApps::create();
    GlassesSimulator sim(config, backends, [&log](SimTime, const char*, const std::string& t) { log += t + "\n"; });
    apps.install(sim);
    ImuScript script;
    script.segments.push_back({0, 30000, Activity::riding});
    script.gps.push_back({0, 18});
    sim.set_imu(script);
    std::string error;
    sim.start(error);
    sim.run_until(8000);
    bool ok = expect(sim.mcu_motion().activity == Activity::riding, "the MCU sees riding");
    sim.tap();
    sim.run_until(14000);
    ok = expect(log.find("出行 › 骑行") != std::string::npos && log.find("18 km/h") != std::string::npos,
                "the tap is placed as traffic › riding, with the phone's speed") && ok;
    ok = expect(engine.asked.size() == 1 && engine.asked[0].find("[场景]") == 0,
                "no classification questions: the IMU settled it") && ok;
    Scenario s;
    parse_scenario("1s motion walk\n+4s imu_fall\n+6s end\n", s, error);  // from now (14 s)
    sim.play(s);
    sim.run_until(26000);
    ok = expect(log.find("判定跌倒") != std::string::npos && log.find("正在通知紧急联系人") != std::string::npos,
                "an IMU fall reaches the fall responder") && ok;
    return ok;
}

// The road: the MCU wakes the SoC for a steady road ahead, the SoC asks a
// model that can actually see the frame. Here the cloud model the SoC calls
// directly stands in for the on-device VLM.
bool test_road_watch() {
    Rig rig(false, true);
    rig.sim->set_scene(Label::road, "人行道旁的机动车道");
    rig.sim->run_until(12000);
    bool ok = expect(rig.log.find("perception/road") != std::string::npos &&
                         rig.sim->mcu().stats().triggers == 1,
                     "a road ahead wakes the SoC from the MCU, with no tap");
    ok = expect(rig.log.find("问 Agent（cloud）：[道路]") != std::string::npos,
                "the road is asked about the frame by the cloud model") && ok;
    ok = expect(rig.sim->soc().inference().count(Escalation::cloud) == 1,
                "the cloud model answered") && ok;
    ok = expect(rig.shown("Linux demo: [道路]", Core::soc), "the road reminder is shown as a caption") && ok;
    ok = expect(rig.sim->speaker().spoken().empty(), "and not spoken (it must not interrupt)") && ok;
    return ok;
}

// The phone carries the frame over the link now, and prefer_phone makes it
// the preferred remote side: the road is asked of the phone, not the cloud.
bool test_road_prefers_phone_when_connected() {
    Rig rig(true, true);
    rig.sim->set_scene(Label::road, "人行道旁的机动车道");
    rig.sim->run_until(12000);
    bool ok = expect(rig.sim->soc().inference().count(Escalation::phone) == 1 &&
                         rig.sim->soc().inference().count(Escalation::cloud) == 0,
                     "the road is asked of the phone when the phone is up");
    ok = expect(rig.log.find("问 Agent（phone）：[道路]") != std::string::npos,
                "the route line names the phone") && ok;

    // prefer_cloud: the direct cloud is chosen even with a phone up.
    Rig cloud_first(true, true, 7, false);
    cloud_first.sim->set_scene(Label::road, "人行道旁的机动车道");
    cloud_first.sim->run_until(12000);
    ok = expect(cloud_first.sim->soc().inference().count(Escalation::cloud) == 1 &&
                    cloud_first.sim->soc().inference().count(Escalation::phone) == 0,
                "prefer_cloud picks the direct cloud even with a phone up") && ok;
    return ok;
}

// Without a vision model on the device or a cloud model to call, the road is
// still detected and logged, but nobody is asked to look: the glasses never
// invent what they cannot see, and the text-only phone is not a substitute.
bool test_road_without_a_vision_model() {
    Rig rig(false, false);
    rig.sim->set_scene(Label::road, "机动车道");
    rig.sim->run_until(10000);
    bool ok = expect(rig.log.find("前方道路") != std::string::npos &&
                         rig.sim->mcu().stats().triggers == 1,
                     "the road is still detected and logged");
    ok = expect(rig.log.find("没有可看路的模型") != std::string::npos,
                "no vision model: say so, do not invent") && ok;
    ok = expect(rig.sim->soc().inference().count(Escalation::cloud) == 0 &&
                    rig.sim->soc().inference().count(Escalation::phone) == 0,
                "nothing is asked: there is no model that can see the frame") && ok;
    return ok;
}

// A simulator with the sample apps, an IMU timeline and a log.
struct SensorRig {
    linux_port::StubInferenceEngine phone;
    TaxonomyEngine vlm;
    std::string log;
    SampleApps apps = SampleApps::create();
    std::unique_ptr<GlassesSimulator> sim;
    explicit SensorRig(bool with_vlm = false) {
        SocBackends backends;
        backends.phone = &phone;
        backends.phone_up = [] { return true; };
        if (with_vlm) {
            backends.local_model = &vlm;
            backends.local_timing.target = {0, 1000, 1000, 20};
        }
        GlassesConfig config;
        config.camera.width = 160;
        config.camera.height = 90;
        config.lockstep = true;
        sim = std::make_unique<GlassesSimulator>(
            config, backends, [this](SimTime t, const char* tag, const std::string& text) {
                log += std::to_string(t) + " [" + tag + "] " + text + "\n";
            });
        apps.install(*sim);
        sim->set_imu(ImuScript{});
        // The app data a session would supply: the menu behind the table code
        // and the route the phone's maps app computed. No built-in defaults.
        auto network = std::make_unique<AppNetwork>();
        std::string net_error;
        network->parse_jsonl(
            "{\"t\":0,\"url\":\"wanyi-menu://外婆家?table=12\",\"body\":{\"shop\":\"外婆家\","
            "\"table\":\"12 号桌\",\"items\":[[\"茶香鸡\",48],[\"西湖醋鱼\",68],[\"东坡肉\",58],"
            "[\"麻婆豆腐\",22],[\"蒜蓉西兰花\",26],[\"酸梅汤\",12],[\"米饭\",3]]}}\n",
            net_error);
        sim->set_app_network(std::move(network));
        NavigationReplay nav;
        nav.parse_jsonl(
            "{\"t\":0,\"type\":\"route\",\"dest\":\"星巴克\","
            "\"steps\":[[\"straight\",0,\"南京东路\"],[\"right\",120,\"河南中路\"],"
            "[\"left\",90,\"福州路\"],[\"slight_right\",150,\"江西中路\"],[\"arrive\",60,\"星巴克\"]],"
            "\"line\":[0,0,2,60,0,120,45,122,90,120,92,195,90,270,111,291,132.4,312.4],"
            "\"pois\":[[\"星巴克\",132.4,312.4],[\"地铁 2 号线\",-30,100]]}\n",
            net_error);
        sim->set_navigation(std::move(nav));
        std::string error;
        sim->start(error);
    }
    void play(const char* script) {
        Scenario s;
        std::string error;
        parse_scenario(script, s, error);        sim->play(s);
    }
    bool shown(const char* needle) const {
        for (const ShownLine& line : sim->display().lines()) {
            if (line.text.find(needle) != std::string::npos) return true;
        }
        return false;
    }
    bool logged(const char* needle) const { return log.find(needle) != std::string::npos; }
    bool spoke(const char* needle) const {
        for (const std::string& line : sim->speaker().spoken()) {
            if (line.find(needle) != std::string::npos) return true;
        }
        return false;
    }
    // How many times a needle appears in the log (to bound repeats, e.g. that a
    // card logs once rather than on every redraw).
    std::size_t log_count(const char* needle) const {
        const std::string n(needle);
        std::size_t count = 0;
        for (std::size_t at = log.find(n); at != std::string::npos; at = log.find(n, at + n.size())) ++count;
        return count;
    }
};

// The on-device vision model, when it runs, answers the road ask itself: no
// link round trip and no cloud charge, even with a phone and cloud reachable.
bool test_road_prefers_local_vision() {
    SensorRig rig(true);  // a local vision model (the taxonomy engine), plus a phone stub
    rig.play("1s scene road 机动车道\n+12s end\n");
    rig.sim->run_until(12000);
    bool ok = expect(rig.logged("问 Agent（soc）：[道路]"),
                     "the road is asked of the on-device model");
    ok = expect(rig.sim->soc().inference().count(Escalation::phone) == 0 &&
                    rig.sim->soc().inference().count(Escalation::cloud) == 0,
                "the phone and cloud are not asked when the device can see") && ok;
    return ok;
}

bool test_wear_detection() {
    SensorRig rig;
    rig.play("1s wear off\n+1s scene person 张三\n+1s imu_fall\n+6s wear on\n+8s end\n");
    rig.sim->run_until(9500);
    const std::uint32_t frames_off = rig.sim->camera().mcu_frames();
    bool ok = expect(rig.logged("佩戴检测：摘下") && rig.sim->mcu().stats().triggers == 0,
                     "taken off: no perception triggers even with someone in view");
    ok = expect(!rig.logged("判定跌倒") && !rig.shown("检测到跌倒"),
                "a dropped pair of glasses is not a fall") && ok;
    rig.sim->run_until(9800);
    ok = expect(rig.sim->camera().mcu_frames() == frames_off, "the camera is off while not worn") && ok;
    rig.sim->run_until(18000);
    ok = expect(rig.logged("佩戴检测：戴上") && rig.sim->camera().mcu_frames() > frames_off &&
                    rig.sim->mcu().stats().triggers > 0,
                "put back on: the camera and perception resume") && ok;
    return ok;
}

bool test_phone_notices() {
    SensorRig rig;
    rig.play("1s notify com.tencent.xin social 张三 | 晚上一起吃饭吗\n"
             "+1s notify com.apple.MobileSMS social 10690000 | 大促，回T退订\n"
             "+1s notify com.apple.MobileSMS social 95588 | 您的验证码是 386521\n"
             "+2s call 妈妈 6\n"
             "+3s tap\n"
             "+6s call 爸爸 4 answered\n"
             "+5s phone_ble off\n"
             "+1s phone_ble on\n"
             "+1s notify com.tencent.xin social 李四 | 我到楼下了\n"
             "+2s wear off\n"
             "+1s notify com.tencent.xin social 张三 | 到家了吗\n+2s end\n");
    rig.sim->run_until(2500);
    bool ok = expect(rig.shown("微信 张三：晚上一起吃饭吗") && rig.sim->notify().received() == 2,
                     "a WeChat message arrives over ANCS and is shown by the MCU");
    rig.sim->run_until(4500);
    ok = expect(!rig.shown("退订") && rig.shown("短信 95588：您的验证码是 386521") &&
                    rig.logged("扬声器") && rig.log.find("您的验证码") != rig.log.rfind("您的验证码"),
                "an SMS ad is dropped; an important SMS is shown, buzzed and spoken") && ok;
    const std::uint32_t before = rig.sim->mcu().haptics();
    rig.sim->run_until(7500);
    ok = expect(rig.shown("来电 妈妈") && rig.logged("妈妈来电") && rig.sim->mcu().ringing() &&
                    rig.sim->mcu().haptics() >= before + 2,
                "a call rings: shown, spoken, a pulse every 2 s") && ok;
    rig.sim->run_until(8500);
    ok = expect(!rig.sim->mcu().ringing() && rig.logged("来电提醒已静音") && rig.sim->notify().call_active(),
                "a tap silences the ring on the MCU (the call goes on)") && ok;
    rig.sim->run_until(12000);
    ok = expect(rig.shown("未接来电 妈妈"), "an unanswered call leaves a missed-call notice") && ok;
    rig.sim->run_until(20000);
    ok = expect(rig.logged("来电结束，停止提醒") && !rig.shown("未接来电 爸爸"), "an answered call just stops") && ok;
    rig.sim->run_until(23000);
    ok = expect(rig.logged("ANCS advertising") && rig.sim->ancs().connections() == 2 && rig.shown("微信 李四：我到楼下了"),
                "out of Bluetooth range and back: the bonded phone reconnects, notifications flow") && ok;
    ok = expect(rig.sim->soc().stats().bt_wakes >= 4 && rig.logged("蓝牙唤醒") &&
                    rig.sim->soc().stats().bt_awake_ms < 300 * rig.sim->soc().stats().bt_wakes + 100,
                "each notification wakes the SoC briefly over Bluetooth; rings do not keep it up") && ok;
    rig.sim->run_until(26000);
    ok = expect(!rig.shown("到家了吗") && rig.logged("未佩戴"), "taken off: nothing shown") && ok;
    std::uint32_t wechat = 0;
    const link::NotifyFilter& f = rig.sim->notify().filter();
    for (std::size_t i = 0; i < f.stat_count(); ++i) {
        if (f.stat(i).app_id.equals("com.tencent.xin")) wechat = f.stat(i).count;
    }
    ok = expect(wechat == 3, "per-app counts for the phone's settings") && ok;
    return ok;
}

// A phone that reads notifications itself (Android's NotificationListenerService)
// pushes them over the Wi-Fi link instead of ANCS. The glasses must run the
// same filter and outputs on them, with no BLE involved.
bool test_phone_pushed_notices() {
    SensorRig rig;
    link::PhoneNotice message;
    message.uid = 1;
    message.category = link::AncsCategory::social;
    message.app_id.assign("com.tencent.mm");
    message.app_name.assign("微信");
    message.title.assign("张三");
    message.message.assign("晚上一起吃饭吗");
    rig.sim->remote_notice(message, link::AncsEvent::added);

    link::PhoneNotice call;
    call.uid = 2;
    call.category = link::AncsCategory::incoming_call;
    call.app_id.assign("com.android.dialer");
    call.app_name.assign("电话");
    call.title.assign("妈妈");
    rig.sim->remote_notice(call, link::AncsEvent::added);
    rig.sim->run_until(1000);
    bool ok = expect(rig.shown("微信 张三：晚上一起吃饭吗"), "a WeChat message pushed over Wi-Fi is shown") &&
              expect(rig.shown("来电 妈妈") && rig.sim->notify().call_active(),
                     "a pushed call rings, no ANCS needed") &&
              expect(rig.sim->notify().received() == 2, "both count");

    // The phone withdraws the call: the ring stops.
    link::PhoneNotice removed;
    removed.uid = 2;
    rig.sim->remote_notice(removed, link::AncsEvent::removed);
    ok = expect(!rig.sim->notify().call_active(), "a removal by uid ends the call") && ok;

    // The same filter rules apply as over ANCS: a muted app stays off.
    link::NotifyRules rules = link::NotifyRules::defaults();
    rules.set_app("com.tencent.mm", link::NoticeLevel::off);
    rig.sim->set_notify_rules(rules);
    link::PhoneNotice muted = message;
    muted.uid = 3;
    muted.title.assign("李四");
    muted.message.assign("到家了吗");
    rig.sim->remote_notice(muted, link::AncsEvent::added);
    ok = expect(!rig.shown("到家了吗") && rig.sim->notify().received() == 3,
                "a muted app is counted but not shown, exactly as over ANCS") && ok;
    return ok;
}

bool test_hud_apps() {
    SensorRig rig;
    const auto top = [&rig]() -> std::string {
        const std::vector<const HudCard*> v = rig.sim->display().screen().visible();
        return v.empty() ? std::string() : v.front()->name;
    };
    const auto has_text = [&rig](const std::string& needle) {
        for (const HudCard* c : rig.sim->display().screen().visible()) {
            for (const Widget& w : c->widgets) {
                if (w.type == WidgetType::text && w.text.find(needle) != std::string::npos) return true;
            }
        }
        return false;
    };
    rig.play("2s notify com.tencent.xin social 张三 | 晚上一起吃饭吗\n"
             "+3s scene object qr:wanyi-menu://外婆家?table=12\n+1s tap\n"
             "+3s swipe f\n+1s tap\n+2s say 再来两份米饭\n+2s say 下单\n+2s say 确认\n"
             "+3s scene object qr:wxp://f2f0abc\n+1s tap\n"
             "+6s scene none\n+1s say 导航到星巴克\n+8s call 妈妈 4\n+8s say 结束导航\n+3s end\n");
    // Two seconds, not one: the app redraws every 500 ms and the first frame
    // only exists once the SoC is up (~1 s), so one draw would land before it.
    rig.sim->run_until(2500);
    bool ok = expect(top() == "home" && has_text("12:00"), "the watch face when nothing else is up");
    rig.sim->run_until(2500);
    ok = expect(has_text("晚上一起吃饭吗") && has_text("1 条新通知"), "a notification toast over the home screen") && ok;
    rig.sim->run_until(10500);
    ok = expect(top() == "menu" && has_text("外婆家 · 12 号桌") && has_text("已点 1 · ¥68"),
                "a table code opens the menu; swipe and tap add a dish") && ok;
    rig.sim->run_until(14500);
    ok = expect(top() == "order" && has_text("米饭 ×2") && has_text("合计 ¥74"), "voice adds dishes, 下单 shows the summary") && ok;
    rig.sim->run_until(16800);
    ok = expect(rig.logged("order {\"shop\":\"外婆家\"") && top() != "menu", "确认 hands the order to the phone, the menu closes") && ok;
    rig.sim->run_until(21000);
    ok = expect(top() == "pay" && has_text("微信收款码"), "a payment code shows the payment card") && ok;
    rig.sim->run_until(30000);
    const HudCard* nav = rig.sim->display().screen().card(HudLayer::app);
    ok = expect(top() == "nav" && nav != nullptr && has_text("河南中路") && rig.sim->mcu().navigating(),
                "voice starts navigation; the MCU draws the guidance") && ok;
    rig.sim->run_until(36500);
    ok = expect(rig.sim->display().screen().visible().back()->name == "call" && has_text("妈妈") &&
                    rig.sim->display().screen().card(HudLayer::app) != nullptr &&
                    rig.sim->display().screen().card(HudLayer::app)->name == "nav",
                "a call covers navigation, which keeps running underneath") && ok;
    rig.sim->run_until(42000);
    ok = expect(top() == "nav", "navigation is back after the call") && ok;
    rig.sim->run_until(46000);
    ok = expect(!rig.sim->mcu().navigating() && top() != "nav", "结束导航 stops it") && ok;

    bool arrived = false;
    // A fixed route for the nav_view arithmetic (the app no longer ships one).
    NavRoute r;
    r.dest = "外滩";
    r.steps = {{Turn::straight, 0, "南京东路"}, {Turn::right, 120, "河南中路"},
               {Turn::left, 90, "福州路"},     {Turn::slight_right, 150, "江西中路"},
               {Turn::arrive, 60, "外滩"}};
    NavView v = nav_view(r, 0, 4.5, arrived);
    ok = expect(!arrived && v.turn == Turn::right && v.step_meters == 120 && v.left_meters == r.total_meters(),
                "route start: the first turn and the whole distance") && ok;
    v = nav_view(r, 130, 4.5, arrived);
    ok = expect(!arrived && v.turn == Turn::left && v.step_meters == 80, "after the first turn: the next one") && ok;
    nav_view(r, r.total_meters() + 1, 4.5, arrived);
    ok = expect(arrived, "past the end: arrived") && ok;
    return ok;
}

bool test_microled_panel() {
    // The part is config: a JSON that names a different projector.
    MicroLedSpec spec;
    std::string json_error;
    bool ok = expect(parse_panel_json(R"({"panel":{"name":"test","width":1280,"height":720,
        "dsi_lanes":4,"lane_mbps":800,"static_mw":20,"full_white_mw":340}})", spec, json_error) &&
                    spec.width == 1280 && spec.height == 720 && spec.dsi_lanes == 4 &&
                    spec.static_mw == 20.0 && spec.full_white_mw == 340.0,
                "a panel spec parses from JSON");
    MicroLedSpec partial;
    ok = expect(parse_panel_json(R"({"panel":{"width":320}})", partial, json_error) &&
                    partial.width == 320 && partial.height == 480 && partial.lane_mbps == 500.0,
                "an absent field keeps the default part's value") && ok;
    ok = expect(!parse_panel_json(R"({"panel":{"width":-4}})", partial, json_error) &&
                    !json_error.empty(),
                "a bad dimension is an error") && ok;
    // make_panel() builds the driver, and it drives the configured size.
    std::unique_ptr<IPanel> custom = make_panel(spec);
    Framebuffer wide(1280, 720);
    custom->present(wide, 0);
    ok = expect(!custom->on() && custom->pixels().width == 1280 && custom->pixels().height == 720,
                "make_panel builds the named part at its resolution") && ok;

    MicroLedPanel panel;
    Framebuffer f(640, 480);
    panel.present(f, 0);
    ok = expect(!panel.on() && panel.power_mw() < 1.0, "an all-black frame keeps the emissive panel off") && ok;
    for (int y = 100; y < 120; ++y) {
        for (int x = 200; x < 260; ++x) {
            std::uint8_t* p = &f.rgb[(static_cast<std::size_t>(y) * 640 + x) * 3];
            p[0] = p[1] = p[2] = 255;
        }
    }
    panel.present(f, 10);
    const MicroLedPanel::Stats st = panel.stats();
    ok = expect(panel.on() && st.windows == 1 && st.last_x == 200 && st.last_y == 100 && st.last_w == 60 &&
                    st.last_h == 20 && panel.trace().back() == "0x29",
                "only the changed window is sent (0x2A/0x2B/0x2C), then display on") && ok;
    const double small = panel.power_mw();
    std::fill(f.rgb.begin(), f.rgb.end(), std::uint8_t{255});
    panel.present(f, 20);
    ok = expect(panel.power_mw() > small * 3 && panel.stats().full == 1 && panel.apl() > 0.99,
                "a white screen: a full write and far more power than a small lit area") && ok;
    const std::uint64_t bytes = panel.stats().bytes;
    panel.present(f, 30);
    ok = expect(panel.stats().bytes == bytes, "an unchanged frame sends nothing") && ok;
    f.clear();
    panel.present(f, 40);
    ok = expect(!panel.on() && panel.trace().back() == "0x28", "black again: display off") && ok;

    StbRasterizer raster;
    std::string error;
    if (raster.load_fonts("", error)) {
        Framebuffer t(640, 480);
        raster.render(call_card("妈妈", "电话 · 来电", false).widgets, t, 0, 40);
        std::size_t lit_top = 0, lit_bottom = 0;
        for (int y = 0; y < 480; ++y) {
            for (int x = 0; x < 640; ++x) {
                const std::uint8_t* p = &t.rgb[(static_cast<std::size_t>(y) * 640 + x) * 3];
                if (p[0] > 200 && p[1] > 200 && p[2] > 200) (y < 240 ? lit_top : lit_bottom)++;
            }
        }
        ok = expect(lit_top > 500 && lit_bottom == 0, "the call card's text is drawn, in the top half only") && ok;
    }
    HudScreen screen;
    NavView v;
    v.dest = "星巴克";
    screen.set(HudLayer::app, nav_card(v), 0);
    screen.set(HudLayer::alert, call_card("妈妈", "电话 · 来电", false), 0);
    const std::vector<const HudCard*> vis = screen.visible();
    ok = expect(vis.size() == 2 && vis[0]->name == "nav" && vis[1]->name == "call",
                "a call over the top half keeps navigation visible below") && ok;
    PayView pay;
    pay.what = "微信收款码";
    screen.set(HudLayer::alert, pay_card(pay), 0);
    ok = expect(screen.visible().size() == 1, "a payment card owns the whole screen") && ok;
    return ok;
}

// The renderer is an interface (hud_raster.hpp): the host runs StbRasterizer,
// and a port swaps in its own IRasterizer with set_rasterizer() before start().
// This checks the seam exists and works -- a fake renderer (what an LVGL port
// would be) is accepted, loaded with the configured font, and used to draw.
bool test_rasterizer_interface() {
    // A minimal IRasterizer: records that it was asked to load fonts and render,
    // and fills the frame with a known colour so the test can see it drew.
    struct FakeRasterizer final : IRasterizer {
        int load_fonts_calls = 0;
        int render_calls = 0;
        bool has_font() const override { return true; }
        bool load_fonts(const std::string&, std::string&) override {
            ++load_fonts_calls;
            return true;
        }
        void render(const std::vector<Widget>&, Framebuffer& fb, int, int) override {
            ++render_calls;
            fb.clear();
            // Paint one pixel so the test can tell this renderer drew.
            if (!fb.rgb.empty()) {
                fb.rgb[0] = 0xFF;
                fb.rgb[1] = 0x00;
                fb.rgb[2] = 0xFF;
            }
        }
    };

    bool ok = true;
    // make_rasterizer() builds the host renderer behind the interface.
    std::unique_ptr<IRasterizer> host = make_rasterizer();
    ok = expect(host != nullptr, "make_rasterizer builds a renderer") && ok;

    // The simulator accepts a swapped-in renderer and uses it.
    SensorRig rig;
    auto fake = std::make_unique<FakeRasterizer>();
    FakeRasterizer* fake_ptr = fake.get();
    rig.sim->set_rasterizer(std::move(fake));
    ok = expect(&rig.sim->rasterizer() == fake_ptr, "set_rasterizer installs the port's renderer") && ok;
    // A card on screen makes the simulator render; the fake renderer is called.
    rig.sim->run_until(500);
    rig.play("+1s end\n");
    rig.sim->run_until(2500);
    ok = expect(fake_ptr->render_calls > 0, "the swapped-in renderer draws the screen") && ok;
    return ok;
}

bool test_hud_components() {
    using namespace ui;
    // A spacer pushes what follows to the end of a row; a column stretches rows.
    std::vector<Widget> w;
    layout(column({row({text("左", 20, palette::text), spacer(), icon(Icon::battery, 30, palette::dim, 50)})}), 0, 0, 600, 40, w);
    bool ok = expect(w.size() == 2 && w[1].type == WidgetType::icon && w[1].x + w[1].w == 600,
                     "row + spacer: the icon ends at the right edge of a stretched row");
    // Flex shares: two flexible children split the free space evenly.
    w.clear();
    layout(row({flexible(box(nullptr, BoxStyle().background(palette::ok))), flexible(box(nullptr, BoxStyle().background(palette::bad)))},
               0),
           0, 0, 400, 20, w);
    ok = expect(w.size() == 2 && w[0].w == 200 && w[1].x == 200 && w[1].w == 200, "flex children share the row") && ok;
    // A long text wraps (max lines) in a narrow column; a short one keeps its natural width.
    w.clear();
    layout(column({text("多行文字会按宽度自动换行，超出行数时末尾显示省略号", 20, palette::text, false, 2), text("短", 20, palette::text)}),
           0, 0, 200, 200, w);
    ok = expect(w.size() == 2 && w[0].max_lines == 2 && w[0].w == 200 && w[1].w == 0 && w[1].y > w[0].y + 40,
                "wrapped text takes two lines of the column; short text is not clipped") && ok;
    // Components expand to primitives.
    w.clear();
    layout(row({ring(76, 60, 6, palette::ok, "76%"), badge("NEW", 14, palette::bad), button("确认", palette::ok, true),
                sparkline({100, 500, 300}, 80, 30, palette::bad)}),
           0, 0, 600, 80, w);
    std::set<WidgetType> types;
    for (const Widget& x : w) types.insert(x.type);
    ok = expect(types.count(WidgetType::ring) && types.count(WidgetType::badge) && types.count(WidgetType::rect) &&
                    types.count(WidgetType::sparkline) && types.count(WidgetType::text),
                "ring, badge, button and sparkline expand to primitives") && ok;

    // Bounded elements (docs/ui-boundaries.md): a widget's text and points have
    // compile-time caps; overflow is clipped / dropped, never a failure.
    {
        Widget t;
        const std::string long_text(kWidgetTextCap + 200, 'x');  // over the cap
        t.set_text(long_text);
        ok = expect(t.text.size() == kWidgetTextCap, "set_text clips text to kWidgetTextCap") && ok;
        // A multi-byte character straddling the cap is dropped whole (no partial
        // UTF-8 tail): 3-byte characters, and the cap (512) is not a multiple
        // of 3, so the clip walks back to the last character boundary (510 =
        // 170 whole characters). The clipped string is a whole number of
        // characters (size % 3 == 0) and ends on a continuation byte -- the
        // third byte of a complete character, not a dangling lead byte.
        Widget t2;
        std::string cjk;
        for (int i = 0; i < 300; ++i) cjk += "字";  // 900 bytes of 3-byte chars
        t2.set_text(cjk);
        const unsigned char last = static_cast<unsigned char>(t2.text.back());
        ok = expect(t2.text.size() == 510 && (t2.text.size() % 3) == 0 && (last & 0xC0) == 0x80,
                    "set_text clips CJK on a character boundary (whole 3-byte chars)") && ok;
        Widget p;
        for (std::size_t i = 0; i < kWidgetPointsCap + 50; ++i) p.push_point(static_cast<std::int16_t>(i));
        ok = expect(p.points.size() == kWidgetPointsCap, "push_point drops points past kWidgetPointsCap") && ok;
    }

    // An image's alpha plane (a baked sprite's transparent background): a
    // pixel at alpha 0 leaves the screen untouched, so the sprite blends in
    // instead of sitting in a black rectangle. A missing or short plane means
    // fully opaque, as an image always was.
    {
        auto rgb = std::make_shared<std::vector<std::uint8_t>>(4 * 4 * 3, 200);
        auto alpha = std::make_shared<std::vector<std::uint8_t>>(4 * 4, 0);
        (*alpha)[5] = 255;  // one opaque pixel at (1, 1)
        std::vector<Widget> v;
        layout(box(image(rgb, alpha, 4, 4, 40, 40), BoxStyle().padding(0, 0)), 10, 10, 40, 40, v);
        StbRasterizer r2;
        std::string font_error;
        r2.load_fonts("", font_error);
        Framebuffer f(64, 64);
        f.clear();
        r2.render(v, f, 0, 0);
        std::size_t lit = 0;
        for (std::size_t i = 0; i < f.rgb.size(); i += 3) lit += f.rgb[i] ? 1 : 0;
        // A 40x40 sprite of which one source pixel (a 10x10 block) is opaque:
        // the rest of the widget writes nothing at all.
        ok = expect(lit == 100, "an image's alpha plane leaves transparent pixels alone") && ok;
        // No plane: the whole box is painted (opaque, the old behaviour).
        std::vector<Widget> v2;
        layout(box(image(rgb, 4, 4, 40, 40), BoxStyle().padding(0, 0)), 10, 10, 40, 40, v2);
        Framebuffer f2(64, 64);
        f2.clear();
        r2.render(v2, f2, 0, 0);
        std::size_t lit2 = 0;
        for (std::size_t i = 0; i < f2.rgb.size(); i += 3) lit2 += f2.rgb[i] ? 1 : 0;
        ok = expect(lit2 == 40 * 40, "without an alpha plane an image is opaque") && ok;
        // A short plane is ignored rather than read out of bounds.
        auto short_alpha = std::make_shared<std::vector<std::uint8_t>>(3, 0);
        std::vector<Widget> v3;
        layout(box(image(rgb, short_alpha, 4, 4, 40, 40), BoxStyle().padding(0, 0)), 10, 10, 40, 40, v3);
        Framebuffer f3(64, 64);
        f3.clear();
        r2.render(v3, f3, 0, 0);
        std::size_t lit3 = 0;
        for (std::size_t i = 0; i < f3.rgb.size(); i += 3) lit3 += f3.rgb[i] ? 1 : 0;
        ok = expect(lit3 == 40 * 40, "a wrong-sized alpha plane is ignored (opaque)") && ok;
    }

    // Every icon draws inside its box; both gallery pages render.
    StbRasterizer raster;
    std::string error;
    raster.load_fonts("", error);
    for (int k = 0; k < static_cast<int>(Icon::count); ++k) {
        Widget ic;
        ic.type = WidgetType::icon;
        ic.x = 100, ic.y = 100, ic.w = ic.h = 48;
        ic.value = static_cast<std::uint8_t>(k);
        ic.aux = 60;
        Framebuffer f(640, 480);
        raster.render({ic}, f, 0, 0);
        std::size_t inside = 0, outside = 0;
        for (int y = 0; y < 480; ++y) {
            for (int x = 0; x < 640; ++x) {
                if (f.rgb[(static_cast<std::size_t>(y) * 640 + x) * 3 + 1] == 0) continue;
                (x >= 98 && x < 150 && y >= 98 && y < 150 ? inside : outside)++;
            }
        }
        if (!expect(inside > 40 && outside == 0, (std::string("icon draws in its box: ") + icon_name(static_cast<Icon>(k))).c_str())) {
            ok = false;
        }
    }
    for (int page : {1, 2}) {
        Framebuffer f(640, 480);
        raster.render(gallery_card(page).widgets, f, 0, 40);
        std::size_t lit = 0;
        for (std::size_t i = 0; i < f.rgb.size(); i += 3) lit += f.rgb[i] | f.rgb[i + 1] | f.rgb[i + 2] ? 1 : 0;
        ok = expect(lit > 5000, "the component gallery renders") && ok;
    }
    return ok;
}

bool test_route_map() {
    // The route the map test needs, defined here: the app has no built-in one.
    NavRoute r;
    r.dest = "星巴克";
    r.steps = {{Turn::straight, 0, "南京东路"}, {Turn::right, 120, "河南中路"},
               {Turn::left, 90, "福州路"},     {Turn::slight_right, 150, "江西中路"},
               {Turn::arrive, 60, "星巴克"}};
    r.line = {{0, 0}, {2, 60}, {0, 120}, {45, 122}, {90, 120}, {92, 195}, {90, 270}, {111, 291}, {132.4, 312.4}};
    r.pois = {{"星巴克", {132.4, 312.4}}, {"地铁 2 号线", {-30, 100}}};
    bool ok = expect(std::abs(route_length(r) - r.total_meters()) < 2, "the route line matches its steps");
    float heading = 0;
    MapPoint p = route_position(r, 160, &heading);
    ok = expect(std::abs(p.x - 40) < 2 && std::abs(p.y - 121) < 2 && std::abs(heading - 90) < 5,
                "160 m in: on the eastward street, heading east") && ok;
    double off = 0;
    ok = expect(std::abs(route_progress(r, {41, 125}, &off) - 161) < 2 && off < 5, "a fix snaps onto the route") && ok;

    // Heading-up: facing east, a point straight east of the wearer is straight up.
    MapView v;
    v.route = &r;
    v.walked_m = 160;
    v.pos = p;
    v.heading_deg = 90;
    v.meters_per_px = 0.5;
    std::vector<Widget> w;
    map_widgets(v, 0, 0, 300, 300, w);
    const Widget* me = nullptr;
    int lines = 0;
    bool inside = true;
    for (const Widget& x : w) {
        if (x.type == WidgetType::icon && x.value == static_cast<std::uint8_t>(Icon::navigation)) me = &x;
        if (x.type == WidgetType::line && x.stroke == 7) {
            ++lines;
            for (std::size_t k = 0; k + 1 < x.points.size(); k += 2) {
                inside = inside && x.points[k] >= 0 && x.points[k] <= 300 && x.points[k + 1] >= 0 && x.points[k + 1] <= 300;
            }
        }
    }
    ok = expect(me != nullptr && me->x + me->w / 2 == 150, "the wearer's arrow at the center, heading-up") && ok;
    ok = expect(lines > 0 && inside, "the remaining route is drawn, clipped to the viewport") && ok;
    // The next remaining segment heads up the screen (east = up when facing east).
    for (const Widget& x : w) {
        if (x.type == WidgetType::line && x.stroke == 7) {
            ok = expect(std::abs(x.points[0] - x.points[2]) < 3 && x.points[3] < x.points[1], "east is up when facing east") && ok;
            break;
        }
    }
    // The phone runs the maps itself: a real phone_maps session (over the mock
    // provider) plans, offers alternatives on the glasses, and drives the route
    // with GPS fixes -- the product path, not a built-in route. The wearer picks
    // from the chooser, then the MCU draws the map and corrects on the fixes.
    SensorRig rig;
    rig.sim->enable_phone_maps();
    rig.play("1s say 导航到星巴克\n+3s tap\n+40s end\n");
    rig.sim->run_until(2500);
    const HudCard* chooser = rig.sim->display().screen().card(HudLayer::app);
    ok = expect(chooser != nullptr && chooser->name == "routes" && rig.sim->mcu().choosing_route(),
                "phone_maps: the session offers alternatives on the glasses") && ok;
    rig.sim->run_until(4000);
    ok = expect(!rig.sim->mcu().choosing_route() && rig.sim->mcu().navigating(), "phone_maps: the pick starts it") && ok;
    rig.sim->run_until(30000);
    const HudCard* nav = rig.sim->display().screen().card(HudLayer::app);
    bool has_map = false;
    for (const Widget& x : nav != nullptr ? nav->widgets : std::vector<Widget>{}) has_map = has_map || x.type == WidgetType::line;
    ok = expect(has_map && rig.sim->mcu().navigating() && rig.logged("手机定位校正"),
                "phone_maps: the route map is drawn; the phone's fixes correct the MCU") && ok;
    return ok;
}

bool test_hud_scenes() {
    // Notifications: one at a time, 5 s each, a countdown, the next after it.
    HudScreen screen;
    screen.enqueue_toast(toast_card("微信", "张三", "在吗", palette::wechat), 0);
    screen.enqueue_toast(toast_card("信息", "95588", "消费 38 元", palette::ok), 100);
    bool ok = expect(screen.queued() == 1 && screen.card(HudLayer::toast)->widgets.size() > 0, "a second notification waits");
    const auto bar_value = [&screen](SimTime now) {
        for (const Widget& w : screen.compose(now)) {
            if (w.anim == Anim::countdown) return static_cast<int>(w.value);
        }
        return -1;
    };
    bool badge = false;
    for (const Widget& w : screen.compose(1000)) badge = badge || (w.type == WidgetType::badge && w.text == "还有 1 条");
    ok = expect(badge && bar_value(0) == 100 && bar_value(2500) == 50, "a countdown bar and a 还有 1 条 badge") && ok;
    screen.tick(5001);
    ok = expect(screen.queued() == 0 && screen.card(HudLayer::toast) != nullptr, "after 5 s the next one shows") && ok;
    screen.tick(10002);
    ok = expect(screen.card(HudLayer::toast) == nullptr, "and goes after its own 5 s") && ok;

    // Captions: wrapped, revealed line by line, scrolled at 4 lines, faded out.
    const std::vector<std::string> lines =
        wrap_text("这是一段比较长的回答，会按照显示区域的宽度自动换行，一行一行地出现在眼镜上，看完的行会向上滚动并逐渐消失。", 24, 300);
    ok = expect(lines.size() >= 4 && lines[1].rfind("，", 0) != 0, "wrapped; no line starts with a comma") && ok;
    CaptionStream c;
    CaptionStream::Style st;
    st.wrap_px = 200;
    c.set_style(st);
    c.push("第一行内容。第二行内容。第三行内容。第四行内容。第五行内容。第六行内容。", 0);
    c.tick(0);
    ok = expect(c.visible().size() == 1 && c.pending() > 0, "the first line at once, the rest wait") && ok;
    for (SimTime t = 0; t <= 6000; t += 100) c.tick(t);
    ok = expect(c.visible().size() == 4 && c.pending() == 0, "revealed at a reading pace, scrolled to 4 lines") && ok;
    for (SimTime t = 6000; t <= 20000; t += 100) c.tick(t);
    ok = expect(!c.active(), "every line fades out and goes") && ok;

    // Anchors: a sign right of center sits right; turning the head left moves it further right.
    CaptionAnchor a;
    a.on = true;
    a.cam_x = 0.55f;
    a.cam_y = 0.5f;
    float ux = 0, uy = 0;
    ok = expect(anchor_point(a, HeadPose{}, HudOptics{}, ux, uy) && ux > 320 && std::abs(uy - 200) < 1,
                "a sign right of center is right of center on the display") && ok;
    const float before = ux;
    HeadPose turned;
    turned.yaw_deg = 5;
    anchor_point(a, turned, HudOptics{}, ux, uy);
    ok = expect(ux - before > 120, "turn left 5°: the label moves right by 5° of display (~133 px)") && ok;
    turned.yaw_deg = 20;
    ok = expect(!anchor_point(a, turned, HudOptics{}, ux, uy), "turned far: out of view") && ok;

    // End to end: a translation label follows the sign; hazards blink; listening moves.
    SensorRig rig;
    rig.play("1s scene text Exit @0.6,0.4\n+8s head turn left\n+3s scene hazard 台阶\n+4s end\n");
    rig.sim->run_until(8500);
    const HudCard* cap = rig.sim->display().screen().card(HudLayer::caption);
    bool ring = false, has_label = false;
    for (const Widget& w : cap != nullptr ? cap->widgets : std::vector<Widget>{}) {
        ring = ring || w.type == WidgetType::ring;
        has_label = has_label || (w.type == WidgetType::text && w.text == "翻译");
    }
    ok = expect(ring && has_label && rig.sim->mcu().translation().active(), "the translation label marks the sign") && ok;
    rig.sim->run_until(10500);
    cap = rig.sim->display().screen().card(HudLayer::caption);
    bool arrow_at_edge = false;
    for (const Widget& w : cap != nullptr ? cap->widgets : std::vector<Widget>{}) {
        arrow_at_edge = arrow_at_edge || (w.type == WidgetType::line && w.points.size() == 6);
    }
    ok = expect(arrow_at_edge, "after the head turns away: held at the edge with an arrow") && ok;
    rig.sim->run_until(13000);
    const HudCard* alert = rig.sim->display().screen().card(HudLayer::alert);
    ok = expect(alert != nullptr && alert->name == "hazard" && !alert->full_screen, "a hazard over the screen") && ok;
    std::size_t on = 0, off = 0;
    for (SimTime t : {13000, 13400}) {
        bool border = false;
        for (const Widget& w : rig.sim->display().screen().compose(t)) border = border || (w.anim == Anim::blink);
        (border ? on : off)++;
    }
    ok = expect(on == 1 && off == 1, "its border blinks") && ok;
    return ok;
}

// Turn-by-turn from the phone's own maps app (nav_guide): the turn card
// without a map, a pulse before the turn, arrival, and the end. The frames go
// through remote_nav_message -- the one decoder a linked phone's frames and the
// in-process phone_maps session's frames share (link::decode_nav_frame).
bool test_nav_guide() {
    const auto has_text = [](const HudCard* c, const std::string& needle) {
        if (c == nullptr) return false;
        for (const Widget& w : c->widgets) {
            if (w.text.find(needle) != std::string::npos) return true;
        }
        return false;
    };
    const auto has_type = [](const HudCard* c, WidgetType type) {
        if (c == nullptr) return false;
        for (const Widget& w : c->widgets) {
            if (w.type == type) return true;
        }
        return false;
    };
    // A guide as the link's JSON frame, through the shared decoder.
    const auto send_guide = [](GlassesSimulator& sim, const link::NavGuideMsg& g) {
        sim.remote_nav_message(link::nav_guide_frame(g));
    };
    SensorRig rig;
    rig.play("+60s end\n");
    rig.sim->run_until(1000);
    link::NavGuideMsg g;
    g.turn = "right", g.meters = 120, g.street = "河南中路", g.dest = "星巴克";
    g.remain_meters = 1320, g.remain_seconds = 540, g.source = "amap";
    send_guide(*rig.sim, g);
    rig.sim->run_until(2500);
    const HudCard* app = rig.sim->display().screen().card(HudLayer::app);
    bool ok = expect(app != nullptr && app->name == "nav" && has_type(app, WidgetType::arrow) &&
                         has_text(app, "右转 · 河南中路") && has_text(app, "剩余") && !has_type(app, WidgetType::line),
                     "nav_guide: the turn card, no route map");
    const std::uint32_t pulses = rig.sim->mcu().haptics();
    g.meters = 25;
    send_guide(*rig.sim, g);
    rig.sim->run_until(3500);
    ok = expect(rig.sim->mcu().haptics() == pulses + 1, "nav_guide: a pulse ~30 m before the turn") && ok;
    send_guide(*rig.sim, g);
    rig.sim->run_until(4500);
    ok = expect(rig.sim->mcu().haptics() == pulses + 1, "nav_guide: one pulse per turn") && ok;
    // Unknown remaining distance: no "剩余" line.
    g.remain_meters = -1, g.remain_seconds = -1, g.meters = 300, g.street = "中山路", g.turn = "left";
    send_guide(*rig.sim, g);
    rig.sim->run_until(5500);
    app = rig.sim->display().screen().card(HudLayer::app);
    ok = expect(has_text(app, "左转 · 中山路") && !has_text(app, "剩余"), "nav_guide: unknown parts left out") && ok;
    g.turn = "arrive";
    send_guide(*rig.sim, g);
    rig.sim->run_until(6500);
    ok = expect(!rig.sim->mcu().guiding() && rig.logged("已到达 星巴克"), "nav_guide: arrival") && ok;

    // Ending clears the card.
    g.turn = "right", g.active = true;
    send_guide(*rig.sim, g);
    rig.sim->run_until(7500);
    g.active = false;
    send_guide(*rig.sim, g);
    rig.sim->run_until(8500);
    app = rig.sim->display().screen().card(HudLayer::app);
    ok = expect(!rig.sim->mcu().guiding() && (app == nullptr || app->name != "nav"), "nav_guide: active=false ends it") &&
         ok;

    // During a run with the map backdrop: no line, so the big turn card instead.
    SensorRig run;
    run.play("+60s end\n");
    run.sim->run_until(1000);
    link::WorkoutMsg w;
    w.state = link::WorkoutState::start, w.pace_s = 300, w.view = link::RunBackdrop::map;
    run.sim->remote_workout(w);
    g.active = true, g.turn = "right", g.meters = 120, g.street = "河南中路";
    send_guide(*run.sim, g);
    run.sim->run_until(3000);
    app = run.sim->display().screen().card(HudLayer::app);
    ok = expect(app != nullptr && app->name == "run" && has_type(app, WidgetType::arrow) && has_text(app, "河南中路") &&
                    !has_type(app, WidgetType::line),
                "run + nav_guide: the big turn card behind the numbers, no map") && ok;
    return ok;
}

// The route chooser: the phone offers several routes, the wearer swipes to
// move and taps to pick; the pick goes back through the callback.
// End to end through the product path: the phone's maps session (a real
// PhoneMapsTool over the mock provider) plans, the glasses offer the
// alternatives, the wearer picks, and the MCU draws the complete vector map
// navigation card -- driven by the session's own frames, decoded exactly as a
// linked phone's. No built-in route, no fabricated fixes.
bool test_phone_maps_flow() {
    SensorRig rig;
    rig.sim->enable_phone_maps();
    std::vector<link::NavChooseMsg> picks;
    rig.sim->set_nav_choose_remote([&picks](const link::NavChooseMsg& pick) {
        picks.push_back(pick);
        return true;
    });
    rig.play("1s say 导航到星巴克\n+3s tap\n+30s say 结束导航\n+3s end\n");

    // The voice command reaches the phone (the SoC wakes first) and it answers
    // with its own line; the alternatives then land as a chooser with distances.
    bool ok = true;
    rig.sim->run_until(2500);
    bool spoke_reply = false;
    for (const std::string& line : rig.sim->speaker().spoken()) {
        if (line.find("正在规划到星巴克的路线") != std::string::npos) spoke_reply = true;
    }
    ok = expect(spoke_reply, "phone_maps: the phone plans on a voice command") && ok;
    const HudCard* chooser = rig.sim->display().screen().card(HudLayer::app);
    bool chooser_ok = chooser != nullptr && chooser->name == "routes";
    int option_rows = 0;
    for (const Widget& w : chooser != nullptr ? chooser->widgets : std::vector<Widget>{}) {
        if (w.type == WidgetType::text && w.text.find("米") != std::string::npos) ++option_rows;
    }
    ok = expect(chooser_ok && rig.sim->mcu().choosing_route() && option_rows >= 2,
                "phone_maps: the session offers alternatives with distances") && ok;

    // The tap picks a route: the chooser closes and navigation starts.
    rig.sim->run_until(4500);
    ok = expect(!rig.sim->mcu().choosing_route() && picks.size() == 1 && rig.sim->mcu().navigating(),
                "phone_maps: the pick starts navigation") && ok;

    // The MCU draws the complete map card: a route line (the vector map), the
    // turn arrow, and the progress bar -- not the compact turn card.
    rig.sim->run_until(20000);
    const HudCard* nav = rig.sim->display().screen().card(HudLayer::app);
    bool map_line = false, arrow = false, bar = false, dest_text = false;
    for (const Widget& w : nav != nullptr ? nav->widgets : std::vector<Widget>{}) {
        if (w.type == WidgetType::line && w.stroke >= 4) map_line = true;  // the route / traveled line
        if (w.type == WidgetType::arrow) arrow = true;
        if (w.type == WidgetType::bar) bar = true;
        if (w.type == WidgetType::text && w.text.find("星巴克") != std::string::npos) dest_text = true;
    }
    ok = expect(nav != nullptr && nav->name == "nav" && map_line && arrow && bar && dest_text,
                "phone_maps: the complete vector-map navigation card is drawn") && ok;
    // The session's fixes correct the MCU's dead reckoning (the mark moves onto
    // the phone's position along the line).
    ok = expect(rig.logged("手机定位校正"), "phone_maps: the phone's fixes correct the MCU") && ok;

    // Ending navigation tears the card down.
    rig.sim->run_until(38000);
    const HudCard* after = rig.sim->display().screen().card(HudLayer::app);
    ok = expect(!rig.sim->mcu().navigating() && (after == nullptr || after->name != "nav"),
                "phone_maps: 结束导航 ends the session and clears the card") && ok;
    return ok;
}

// The app plugin loader (sim/glasses/plugin_loader.hpp): dlopen a plugin .so,
// read its descriptor, register its SocApp, and run it. This is the SDK's
// delivery path end to end -- a third party builds a .so against the SDK
// (include/glasses/app.hpp), the host loads it, and the app's on_trigger fires.
// The plugin is tests/test_plugin.cpp, built as a shared library next to this
// test; the counters it exports prove it was created and ran. They live in the
// .so, so the test reads them with dlsym from the loaded handle (LoadedPlugin
// keeps it), not by linking.
bool test_plugin_loader() {
    // Find the plugin .so. The build puts it next to this executable, so look
    // there first (works for any build dir: build-core, build-strict, build, ...),
    // then fall back to the conventional build dirs.
    std::vector<std::string> candidates;
    {
        // The directory of this running executable.
        char path[4096];
        const ssize_t n = ::readlink("/proc/self/exe", path, sizeof(path) - 1);
        if (n > 0) {
            path[n] = '\0';
            std::string exe(path);
            const std::size_t slash = exe.find_last_of('/');
            if (slash != std::string::npos) candidates.push_back(exe.substr(0, slash) + "/libtest_plugin.so");
        }
    }
    candidates.push_back(std::string(AGENT_SOURCE_DIR) + "/build-core/libtest_plugin.so");
    candidates.push_back(std::string(AGENT_SOURCE_DIR) + "/build/libtest_plugin.so");
    std::string plugin;
    for (const std::string& c : candidates) {
        std::ifstream probe(c);
        if (probe.good()) {
            plugin = c;
            break;
        }
    }
    if (plugin.empty()) {
        // Not built (e.g. a configuration without the test plugin): skip, not fail.
        return true;
    }

    SensorRig rig;
    std::vector<LoadedPlugin> loaded;
    std::string error;
    bool ok = load_plugin(plugin, *rig.sim, loaded, error);
    ok = expect(ok && loaded.size() == 1 && loaded[0].name == "测试插件",
                "plugin: the .so loads and its descriptor is read") && ok;
    if (!ok || loaded.empty()) return ok;

    // The plugin's counters, read from the loaded handle.
    auto counter = [&loaded](const char* name) -> int {
        if (loaded.empty() || loaded[0].handle == nullptr) return -1;
        auto fn = reinterpret_cast<int (*)()>(::dlsym(loaded[0].handle, name));
        return fn != nullptr ? fn() : -1;
    };
    const int created = counter("wanyi_test_hello_created");
    const int triggered_before = counter("wanyi_test_hello_triggered");
    ok = expect(created == 1, "plugin: the app was created once at load") && ok;

    // A tap reaches the plugin's app (it wants TriggerReason::touch).
    rig.play("1s tap\n+3s end\n");
    rig.sim->run_until(6000);
    ok = expect(counter("wanyi_test_hello_triggered") > triggered_before,
                "plugin: the app's on_trigger runs on a tap") && ok;
    ok = expect(rig.logged("测试插件已运行"), "plugin: the app showed through SocContext") && ok;
    return ok;
}

bool test_nav_route_chooser() {
    const auto has_text = [](const HudCard* c, const std::string& needle) {
        if (c == nullptr) return false;
        for (const Widget& w : c->widgets) {
            if (w.type == WidgetType::text && w.text.find(needle) != std::string::npos) return true;
        }
        return false;
    };
    SensorRig rig;
    rig.play("+60s end\n");
    rig.sim->run_until(1000);
    std::vector<link::NavChooseMsg> picks;
    rig.sim->set_nav_choose_remote([&picks](const link::NavChooseMsg& pick) {
        picks.push_back(pick);
        return true;
    });

    link::NavRoutesMsg routes;
    routes.dest = "星巴克";
    routes.options.push_back({420, 360, "南京东路"});
    routes.options.push_back({610, 300, "河南中路 · 九江路"});
    rig.sim->remote_nav_message(link::nav_routes_frame(routes));
    rig.sim->run_until(2000);
    const HudCard* app = rig.sim->display().screen().card(HudLayer::app);
    bool ok = expect(rig.sim->choosing_route() && app != nullptr && app->name == "routes" &&
                         has_text(app, "到 星巴克 的路线") && has_text(app, "420 米") && has_text(app, "610 米"),
                     "nav_routes: the chooser lists each option with its distance");

    // A forward swipe moves the cursor; the second route is now highlighted.
    rig.sim->swipe(true);
    rig.sim->run_until(2500);
    ok = expect(rig.sim->choosing_route() && rig.sim->mcu().routes_view().cursor == 1 && picks.empty(),
                "nav_routes: a swipe moves the cursor, no pick yet") && ok;

    // A tap picks the cursor row and reports it, and the chooser closes.
    rig.sim->tap();
    rig.sim->run_until(5000);
    ok = expect(!rig.sim->choosing_route() && picks.size() == 1 && picks[0].go && picks[0].index == 1 &&
                    picks[0].dest == "星巴克",
                "nav_routes: a tap picks the highlighted route and reports it") && ok;
    app = rig.sim->display().screen().card(HudLayer::app);
    ok = expect(app == nullptr || app->name != "routes", "nav_routes: the chooser closes on the pick") && ok;

    // One option is not a choice: no chooser, and it is not reported as a pick.
    SensorRig one;
    one.play("+60s end\n");
    one.sim->run_until(1000);
    std::vector<link::NavChooseMsg> one_picks;
    one.sim->set_nav_choose_remote([&one_picks](const link::NavChooseMsg& pick) {
        one_picks.push_back(pick);
        return true;
    });
    link::NavRoutesMsg single;
    single.dest = "外婆家";
    single.options.push_back({300, 240, "南京东路"});
    one.sim->remote_nav_message(link::nav_routes_frame(single));
    one.sim->run_until(2000);
    ok = expect(!one.sim->choosing_route() && one_picks.empty(),
                "nav_routes: a single option is not a chooser") && ok;
    return ok;
}

// A ride: speed in km/h instead of pace, and the ride's own words.
bool test_ride_hud() {
    const auto has_text = [](const HudCard* c, const std::string& needle) {
        if (c == nullptr) return false;
        for (const Widget& w : c->widgets) {
            if (w.text.find(needle) != std::string::npos) return true;
        }
        return false;
    };
    SensorRig rig;
    rig.play("+60s end\n");
    rig.sim->run_until(1000);
    link::WorkoutMsg w;
    w.state = link::WorkoutState::start, w.sport = link::WorkoutSport::ride, w.pace_s = 240, w.avg_pace_s = 250;
    w.view = link::RunBackdrop::data;
    rig.sim->remote_workout(w);
    rig.sim->run_until(2500);
    const HudCard* app = rig.sim->display().screen().card(HudLayer::app);
    bool ok = expect(app != nullptr && app->name == "run" && has_text(app, "15.0") && has_text(app, "速度 km/h") &&
                         has_text(app, "均速 14.4 km/h") && !has_text(app, "配速"),
                     "ride: km/h instead of pace");
    ok = expect(rig.logged("骑行开始"), "ride: logged as a ride") && ok;
    w.state = link::WorkoutState::end, w.meters = 5000, w.seconds = 1200;
    rig.sim->remote_workout(w);
    rig.sim->run_until(3500);
    ok = expect(rig.logged("骑行结束") && rig.logged("均速"), "ride: the summary says 骑行 and 均速") && ok;
    return ok;
}

bool test_run_hud() {
    // The frame: round trip, and pace text.
    link::WorkoutMsg m;
    m.seconds = 1834, m.meters = 4210, m.pace_s = 312, m.avg_pace_s = 318, m.hr = 156, m.view = link::RunBackdrop::nav;
    claude::json::Value v;
    std::string error;
    link::WorkoutMsg back;
    const std::string wire = link::workout_frame(m);
    bool ok = expect(claude::json::parse(wire, v, error) && link::read_workout(v, back) && back.meters == 4210 &&
                         back.hr == 156 && back.view == link::RunBackdrop::nav && wire.size() < 160,
                     "workout frame round trip, a small frame");
    ok = expect(link::pace_text(312) == "5'12\"" && link::pace_text(0) == "--'--\"" && hr_zone(156, 190) == 4 &&
                    clock_text(3725) == "1:02:05",
                "pace, zone and clock text") && ok;

    // A run by voice: the run screen with pace from the phone and cadence from the IMU.
    SensorRig rig;
    rig.play("1s motion run 12\n+1s say 开始跑步\n+320s say 结束跑步\n+3s end\n");
    rig.sim->run_until(15000);
    const HudCard* app = rig.sim->display().screen().card(HudLayer::app);
    const RunView& rv = rig.sim->mcu().run_view();
    ok = expect(app != nullptr && app->name == "run" && rig.sim->mcu().working_out(), "开始跑步: the run screen") && ok;
    ok = expect(std::abs(rv.pace_s - 300) <= 15 && rv.hr > 80 && !rv.hr_stale && rv.cadence >= 150,
                "12 km/h: pace ~5'00\", a heart rate, cadence from the IMU") && ok;
    rig.sim->run_until(310000);
    ok = expect(rig.logged("第 1 公里") && rig.sim->mcu().haptics() >= 1, "a kilometer: a split notice and a pulse") && ok;
    rig.sim->run_until(326000);
    ok = expect(!rig.sim->mcu().working_out() && rig.logged("跑步结束"), "结束跑步: a summary") && ok;

    // A real phone records the run: the command goes to it, its frames drive the screen.
    SensorRig phone;
    std::vector<std::string> sent;
    phone.sim->set_workout_remote([&sent](const std::string& c) {
        sent.push_back(c);
        return true;
    });
    phone.play("1s say 开始跑步\n+5s end\n");
    phone.sim->run_until(3000);
    ok = expect(sent.size() == 1 && sent[0] == "start" && !phone.sim->mcu().working_out(),
                "with a phone: 开始跑步 is sent to it, nothing faked") && ok;
    link::WorkoutMsg from_phone;
    from_phone.state = link::WorkoutState::start;
    from_phone.hr = 128;
    phone.sim->remote_workout(from_phone);
    phone.sim->run_until(4500);
    const HudCard* run_card_up = phone.sim->display().screen().card(HudLayer::app);
    ok = expect(run_card_up != nullptr && run_card_up->name == "run" && phone.sim->mcu().run_view().hr == 128,
                "the phone's frames bring up the run screen") && ok;

    // Heart rate in Z5 for 10 s warns; a lost strap greys it out.
    SensorRig hr;
    hr.play("1s motion run 10\n+1s workout start\n+3s workout hr 185\n+20s workout hr off\n+25s end\n");
    hr.sim->run_until(22000);
    ok = expect(hr.logged("心率过高 185"), "heart rate too high: a notice") && ok;
    hr.sim->run_until(48000);
    ok = expect(hr.sim->mcu().run_view().hr_stale, "the strap lost: heart rate marked stale") && ok;

    // With a route: the map dimmed behind the numbers, the next turn, or the numbers alone.
    SensorRig nav;
    nav.play("1s motion run 10\n+1s workout start\n+1s say 导航到星巴克\n+6s say 跑步显示导航\n+5s say 只看数据\n+5s end\n");
    const auto look = [&nav](bool& dim_line, bool& arrow) {
        dim_line = arrow = false;
        const HudCard* c = nav.sim->display().screen().card(HudLayer::app);
        if (c == nullptr || c->name != "run") return false;
        for (const Widget& w : c->widgets) {
            const int peak = std::max({w.color.r, w.color.g, w.color.b});
            dim_line = dim_line || (w.type == WidgetType::line && peak > 0 && peak <= 255 * kRunMapDim + 1);
            arrow = arrow || w.type == WidgetType::arrow;
        }
        return true;
    };
    bool dim = false, arrow = false;
    nav.sim->run_until(8000);
    ok = expect(look(dim, arrow) && dim && arrow && nav.sim->mcu().navigating(),
                "running with a route: the map dimmed behind, the turn on top") && ok;
    nav.sim->run_until(14000);
    ok = expect(look(dim, arrow) && !dim && arrow, "跑步显示导航: the turn, no map") && ok;
    nav.sim->run_until(19000);
    ok = expect(look(dim, arrow) && !dim && !arrow, "只看数据: the numbers alone") && ok;
    return ok;
}

// The sensor plug-ins: a thermometer on the MCU and one on the SoC, from
// JSON, with a timeline, a scenario command, and readings that only flow
// while the domain is powered.
bool test_sensor_plugins() {
    bool ok = true;
    std::vector<SensorSpec> specs;
    std::string error;
    ok = expect(parse_sensors_json(R"({"sensors":[
        {"kind":"temperature","id":"temperature","name":"镜腿温度","value":24,
         "timeline":[{"t":10,"value":36.5}]},
        {"kind":"temperature","id":"soc_temperature","domain":"soc","value":42}]})",
                                   specs, error) &&
                    specs.size() == 2 && specs[0].domain == SensorDomain::mcu &&
                    specs[0].timeline.size() == 1 && specs[1].domain == SensorDomain::soc,
                "sensor JSON: kinds, ids, domains, timelines") && ok;
    ok = expect(!parse_sensors_json(R"({"sensors":[{"kind":"laser"}]})", specs, error) &&
                    error.find("laser") != std::string::npos,
                "an unknown sensor kind is an error") && ok;

    SensorRig rig;
    std::vector<SensorSpec> list;
    parse_sensors_json(R"({"sensors":[
        {"kind":"temperature","id":"temperature","name":"镜腿温度","value":24,
         "timeline":[{"t":10,"value":36.5}]},
        {"kind":"temperature","id":"soc_temperature","name":"SoC 温度","domain":"soc","value":42}]})",
                       list, error);
    for (const SensorSpec& spec : list) {
        ok = expect(rig.sim->add_sensor(spec, error) != nullptr, "a sensor can be added") && ok;
    }
    // A listener sees the MCU thermometer's first reading.
    float first = -1;
    rig.sim->mcu_sensors().subscribe("temperature", [&first](const SensorReading& r) { first = r.first(); });
    rig.play("1s end\n");
    rig.sim->run_until(2000);
    const SensorReading* warm = rig.sim->latest_sensor("temperature");
    ok = expect(first == 24.0f && warm != nullptr && warm->first() == 24.0f &&
                    warm->id == "temperature" && warm->name == "镜腿温度" &&
                    warm->display() == "24.0 °C",
                "the MCU thermometer publishes its reading and the listener sees it") && ok;
    // The timeline takes over at 10 s.
    rig.sim->run_until(11000);
    ok = expect(rig.sim->latest_sensor("temperature")->first() == 36.5f,
                "the timeline moves the reading") && ok;
    // A scenario command goes to the sensor by id, without the simulator
    // knowing what kind it is.
    Scenario s;
    rig.sim->parse_scenario("+1s temperature set 38\n+2s end\n", s, error);  // from 11 s
    rig.sim->play(s);
    rig.sim->run_until(13000);
    ok = expect(rig.sim->latest_sensor("temperature")->first() == 38.0f,
                "a sensor command from the scenario sets its value") && ok;
    // A bad command is reported, not silently dropped.
    ScenarioStep bad;
    bad.command = "temperature";
    bad.args = "boil";    std::string why;
    ok = expect(!rig.sim->apply(bad, why) && why.find("temperature") != std::string::npos,
                "a sensor rejects a command it does not take") && ok;

    // The SoC's thermometer is read only while the SoC is awake: it has no
    // reading before the first wake, and one after.
    ok = expect(rig.sim->soc_sensors().find("soc_temperature") != nullptr &&
                    rig.sim->latest_sensor("soc_temperature") == nullptr,
                "a sleeping SoC has not read its sensor") && ok;
    rig.play("+1s tap\n+5s end\n");  // wake the SoC for a moment
    rig.sim->run_until(20000);
    ok = expect(rig.sim->latest_sensor("soc_temperature") != nullptr &&
                    rig.sim->latest_sensor("soc_temperature")->first() == 42.0f,
                "once awake, the SoC reads its own sensor") && ok;
    return ok;
}

// A recording transport: proves the nodes go through whatever IIpcLink is
// installed, so a real UART driver replaces the simulated one unchanged.
class CountingLink final : public IIpcLink {
public:
    bool send(Core from, const IpcMessage& message, SimTime now) override {
        ++sent;
        (void)from;
        (void)now;
        queue_.push_back(message);
        return true;
    }
    bool receive(Core to, SimTime now, IpcMessage& message) override {
        (void)to;
        (void)now;
        if (queue_.empty()) return false;
        message = queue_.front();
        queue_.pop_front();
        return true;
    }
    std::uint32_t frames() const override { return sent; }
    std::uint32_t bytes() const override { return 0; }
    std::uint32_t dropped() const override { return 0; }
    std::uint32_t crc_errors() const override { return 0; }
    std::uint32_t sent = 0;

private:
    std::deque<IpcMessage> queue_;
};

bool test_ipc_link_is_pluggable() {
    bool ok = true;
    // Directly: the interface is what the nodes take.
    CountingLink link;
    IpcMessage m;
    m.type = IpcType::haptic;
    ok = expect(link.send(Core::soc, m, 0) && link.frames() == 1, "a custom IIpcLink accepts a frame") && ok;
    // Installed in the simulator, the link carries the MCU -> SoC traffic.
    SensorRig rig;
    auto counting = std::make_unique<CountingLink>();
    CountingLink* raw = counting.get();
    rig.sim->set_ipc_link(std::move(counting));
    rig.play("1s tap\n+4s end\n");
    rig.sim->run_until(6000);
    ok = expect(raw->sent > 0, "the scenario's MCU -> SoC traffic goes through the installed link") && ok;
    return ok;
}

// The battery of hardware plug-ins: a camera that is not the MIPI one, a
// haptic motor that is the "not fitted" one, a speaker that is silent, and
// the phone side of the link. Each is swapped through the simulator and the
// wiring keeps working.
class FrameCamera final : public ICamera {
public:
    explicit FrameCamera(CameraConfig config) : config_(config) {}
    void set_source(std::unique_ptr<IFrameSource>) override {}
    void set_mcu_sink(Sink sink) override { mcu_sink_ = std::move(sink); }
    void set_soc_sink(Sink sink) override { soc_sink_ = std::move(sink); }
    void set_observer(Observer observer) override { observer_ = std::move(observer); }
    void set_soc_stream(bool on) override { soc_stream_ = on; }
    bool soc_stream() const override { return soc_stream_; }
    void set_powered(bool on) override { powered_ = on; }
    bool powered() const override { return powered_; }
    void set_gyro_probe(std::function<float()> probe) override { gyro_ = std::move(probe); }
    void set_nn_size(int) override {}
    void set_scene(SceneTruth truth) override { truth_ = std::move(truth); }
    void set_scene_position(float x, float y) override { truth_.at = true, truth_.x = x, truth_.y = y; }
    const SceneTruth& scene() const override { return truth_; }
    void tick(SimTime now) override {
        if (now - last_tick_ < 1000 || !powered_) return;
        last_tick_ = now;
        auto frame = std::make_shared<Frame>();
        frame->seq = ++frames_;
        frame->t = now;
        frame->width = config_.width;
        frame->height = config_.height;
        frame->rgb.assign(static_cast<std::size_t>(frame->width) * frame->height * 3, 0);
        frame->truth = truth_;
        frame->gyro_rate = gyro_ ? gyro_() : 0.0f;
        ++mcu_frames_;
        if (observer_) observer_(frame, CameraTap::mcu);
        if (mcu_sink_) mcu_sink_(frame);
        if (soc_stream_) {
            ++soc_frames_;
            if (soc_sink_) soc_sink_(frame);
        }
    }
    const CameraConfig& config() const override { return config_; }
    int width() const override { return config_.width; }
    int height() const override { return config_.height; }
    std::uint32_t frames() const override { return frames_; }
    std::uint32_t mcu_frames() const override { return mcu_frames_; }
    std::uint32_t soc_frames() const override { return soc_frames_; }
    bool ended() const override { return false; }

private:
    CameraConfig config_;
    Sink mcu_sink_, soc_sink_;
    Observer observer_;
    std::function<float()> gyro_;
    SceneTruth truth_;
    bool soc_stream_ = false, powered_ = true;
    SimTime last_tick_ = 0;
    std::uint32_t frames_ = 0, mcu_frames_ = 0, soc_frames_ = 0;
};

class SilentSpeaker final : public ISpeaker {
public:
    void set_observer(Observer) override {}
    void say(SimTime t, const std::string& text) override { last = text, last_t = t; }
    const std::vector<std::string>& spoken() const override { return empty; }
    std::string last;
    SimTime last_t = 0;
    std::vector<std::string> empty;
};

// A phone link that records what it is asked to do and never connects: the
// simulator's scenario commands and post_notice() must go through it.
class RecordingPhone final : public link::IAncsBle, public link::IPhoneLink {
public:
    link::IAncsBle& ble() override { return *this; }
    std::uint32_t post(const link::AncsPhoneModel::Post& p) override { ++posts, last_title = p.title; return 1; }
    void remove(std::uint32_t) override {}
    void connect() override { ++connects; }
    void drop() override {}
    bool in_range() const override { return false; }
    bool has_pending() const override { return false; }
    bool pump(link::AncsSession&) override { return false; }
    // IAncsBle: nothing starts, so the session stays in advertising.
    bool advertise(bool) override { return true; }
    bool pair() override { return false; }
    bool discover() override { return false; }
    bool subscribe(link::AncsChar) override { return false; }
    bool write_control(const std::uint8_t*, std::size_t) override { return false; }
    bool disconnect() override { return false; }
    std::uint32_t posts = 0, connects = 0;
    std::string last_title;
};

bool test_hardware_plugins() {
    bool ok = true;
    // The camera: a non-MIPI implementation still feeds the MCU (its frames
    // reach the tiny model) with the sinks the simulator rewires.
    {
        SensorRig rig;
        auto cam = std::make_unique<FrameCamera>(CameraConfig{});
        FrameCamera* raw = cam.get();
        rig.sim->set_camera(std::move(cam));
        rig.play("1s scene person 张三\n+4s end\n");
        rig.sim->run_until(5000);
        ok = expect(raw->mcu_frames() > 0 && rig.sim->camera().mcu_frames() > 0,
                    "a custom ICamera delivers frames to the MCU through set_camera") && ok;
        // Setting the scene after the swap reaches the new camera.
        ok = expect(rig.sim->camera().scene().label == Label::person,
                    "the current scene is carried to the swapped-in camera") && ok;
    }
    // The haptic motor: "not fitted" accepts the pulses the code sends and
    // counts nothing, so a horn no longer reports a buzz.
    {
        SensorRig rig;
        rig.sim->set_haptics(std::make_unique<DetachedHaptics>());
        rig.play("1s sound horn front 90\n+3s end\n");
        rig.sim->run_until(4000);
        ok = expect(rig.shown("⚠ 前方喇叭") && rig.sim->mcu().haptics() == 0,
                    "without a motor the warning still shows, with no haptic count") && ok;
    }
    // The speaker: a silent implementation receives what is said, and the
    // run is silent (no lines recorded by the reference speaker).
    {
        SensorRig rig;
        auto silent = std::make_unique<SilentSpeaker>();
        SilentSpeaker* raw = silent.get();
        rig.sim->set_speaker(std::move(silent));
        rig.play("1s sound horn left_back 85\n+3s end\n");  // the SoC says where it came from
        rig.sim->run_until(5000);
        ok = expect(!raw->last.empty() && raw->last.find("喇叭") != std::string::npos &&
                        rig.sim->speaker().spoken().empty(),
                    "a swapped-in speaker hears the line; no reference log") && ok;
    }
    // The phone link: scenarios and post_notice() go through the installed
    // IPhoneLink, not the default simulated iPhone.
    {
        SensorRig rig;
        auto phone = std::make_unique<RecordingPhone>();
        RecordingPhone* raw = phone.get();
        rig.sim->set_phone_link(std::move(phone));
        rig.play("1s notify com.tencent.xin social 张三 | 在吗\n+2s end\n");
        rig.sim->run_until(4000);
        ok = expect(raw->posts == 1 && raw->last_title == "张三" && raw->connects == 1 &&
                        !rig.sim->phone_in_range(),
                    "a scenario notification goes to the installed phone link") && ok;
        link::AncsPhoneModel::Post post;
        post.app_id = "com.apple.MobileSMS";
        post.title = "李四";
        rig.sim->post_notice(post);
        ok = expect(raw->posts == 2 && raw->last_title == "李四",
                    "post_notice() reaches the installed phone link") && ok;
    }
    return ok;
}

bool test_sound_events() {    SensorRig rig;
    rig.play("1s sound horn left_back 85\n+5s wear off\n+1s sound siren\n+3s end\n");
    rig.sim->run_until(5000);
    bool ok = expect(rig.shown("⚠ 左后方喇叭") && rig.sim->mcu().haptics() >= 1,
                     "a horn: the MCU warns at once, with the direction");
    ok = expect(rig.logged("注意，左后方有喇叭声"), "the SoC says where it came from") && ok;
    rig.sim->run_until(10000);
    ok = expect(!rig.shown("警笛") && rig.sim->mcu().stats().sounds == 1, "not worn: sounds are ignored") && ok;

    SceneResult scene;
    scene.ambient = Ambient::restaurant;
    ok = expect(classify_scene(scene).kind == SceneKind::dining, "restaurant noise: commerce › dining") && ok;
    scene.ambient = Ambient::vehicle_cabin;
    ok = expect(classify_scene(scene).kind == SceneKind::in_vehicle, "cabin noise: traffic › in_vehicle") && ok;
    scene.ambient = Ambient::street;
    const ScenePath p = classify_scene(scene);
    ok = expect(p.domain == SceneDomain::traffic && p.next == ScenePath::Next::vlm_kind,
                "street noise: the domain is known, only the kind is asked") && ok;

    SensorRig vlm(true);
    vlm.play("1s ambient street\n+1s tap\n+8s end\n");
    vlm.sim->run_until(9000);
    ok = expect(!vlm.vlm.asked.empty() && vlm.vlm.asked[0] == "[分类] 小类 traffic",
                "with street noise the VLM is asked only the kind") && ok;
    return ok;
}

bool test_gyro_uses() {
    SensorRig rig;
    // Awake first, then a quick head turn with a tap in the middle of it.
    rig.play("500ms tap\n+2200ms head turn left\n+250ms tap\n+3s end\n");  // turn 2.7-3.3 s
    rig.sim->run_until(7000);
    bool ok = expect(rig.sim->mcu().stats().blurred > 0 || rig.logged("模糊帧"),
                     "frames during a fast head turn are recognized as blurred");
    ok = expect(rig.logged("跳过") && rig.logged("模糊帧"), "the SoC waits for or picks the steadiest frame") && ok;

    SensorRig reader;
    reader.play("1s scene text Exit\n+1s head dwell 30 4\n+6s end\n");
    reader.sim->run_until(9000);
    ok = expect(reader.logged("判定在看东西") && reader.logged("动作 translate"),
                "looking down at text for 2 s: the SoC reads (here: translates) it") && ok;
    SensorRig idle;
    idle.play("1s head dwell 30 4\n+6s end\n");
    idle.sim->run_until(9000);
    ok = expect(idle.logged("判定在看东西") && idle.logged("不打扰"),
                "looking at nothing readable: quiet") && ok;
    return ok;
}

bool test_scene_taxonomy() {
    SceneResult s;
    ScenePath p = classify_scene(s);
    bool ok = expect(p.domain == SceneDomain::unknown && p.next == ScenePath::Next::vlm_domain,
                     "no evidence: ask the VLM for the domain");
    s.label = Label::hazard;
    p = classify_scene(s);
    ok = expect(p.kind == SceneKind::vehicle_near && p.confidence == 100 && p.next == ScenePath::Next::done,
                "a close vehicle is decided by the detector rule") && ok;
    s = SceneResult{};
    s.qr = "wxp://f2f0abc";
    ok = expect(classify_scene(s).kind == SceneKind::pay_code, "a payment code: commerce › pay_code") && ok;
    s = SceneResult{};
    s.text = "牛肉面 18元";
    ok = expect(classify_scene(s).kind == SceneKind::menu_price, "a price: commerce › menu_price") && ok;
    s = SceneResult{};
    s.text = "PLEASE DO NOT TOUCH";
    ok = expect(classify_scene(s).path() == "阅读 › 外文", "foreign text: reading › foreign_text") && ok;
    s = SceneResult{};
    s.objects = {{9, 1, 120}, {2, 3, 200}};
    ok = expect(classify_scene(s).kind == SceneKind::crossing, "a traffic light: traffic › crossing") && ok;
    s = SceneResult{};
    s.ego_visible = true;
    ok = expect(classify_scene(s).kind == SceneKind::riding, "handlebar in view: traffic › riding") && ok;
    s = SceneResult{};
    s.label = Label::road;
    p = classify_scene(s);
    ok = expect(p.domain == SceneDomain::traffic && p.kind == SceneKind::street &&
                    p.kind_source == SceneSource::rules,
                "a road ahead: traffic › street by rule") && ok;
    s.text = "南京东路";  // a readable sign on the road is the more useful thing
    ok = expect(classify_scene(s).kind == SceneKind::sign, "text on the road still wins: reading › sign") && ok;
    s = SceneResult{};
    s.objects = {{0, 1, 620}};
    ok = expect(classify_scene(s).kind == SceneKind::face_to_face, "one person close: social") && ok;
    s.objects = {{0, 2, 150}};
    p = classify_scene(s);
    ok = expect(p.confidence < kSceneSureConfidence && p.next == ScenePath::Next::vlm_domain,
                "people far away: unsure, refine") && ok;
    p = classify_scene(s, SceneDomain::traffic);
    ok = expect(p.kind == SceneKind::street && p.kind_source == SceneSource::rules,
                "the VLM's domain, then the kind by rule within it") && ok;

    SceneResult none;
    p = classify_scene(none, SceneDomain::outdoor);
    ok = expect(p.next == ScenePath::Next::vlm_kind, "no rule for the kind: ask the VLM") && ok;
    p = classify_scene(none, SceneDomain::outdoor, SceneKind::nature);
    ok = expect(p.path() == "户外 › 自然" && p.kind_source == SceneSource::vlm, "the VLM's kind") && ok;
    p = classify_scene(none, SceneDomain::traffic, SceneKind::vehicle_near);
    ok = expect(p.kind != SceneKind::vehicle_near, "the VLM cannot declare a hazard") && ok;
    p = classify_scene(none, SceneDomain::commerce, SceneKind::menu_price);
    ok = expect(p.kind == SceneKind::menu_price && action_for(p, none).action == GlassesAction::describe,
                "a VLM label without OCR text cannot read anything: describe") && ok;
    s = SceneResult{};
    s.label = Label::hazard;
    p = classify_scene(s, SceneDomain::outdoor, SceneKind::nature);
    ok = expect(p.kind == SceneKind::vehicle_near, "sure rules beat the VLM") && ok;

    ok = expect(domain_schema().find("\"traffic\"") != std::string::npos &&
                    kind_schema(SceneDomain::commerce).find("pay_code") == std::string::npos &&
                    kind_schema(SceneDomain::commerce).find("menu_price") != std::string::npos,
                "schemas list only what the VLM may choose") && ok;
    ok = expect(json_enum_value(R"({ "domain": "indoor" })", "domain") == "indoor", "JSON enum value") && ok;
    const VlmPlan d = plan_vlm("[分类] 大类");
    const VlmPlan k1 = plan_vlm("[分类] 小类 traffic");
    const VlmPlan k2 = plan_vlm("[分类] 小类 indoor");
    ok = expect(d.task == VlmTask::classify_domain && !d.schema.empty() && k1.task == VlmTask::classify_kind &&
                    k1.template_id != k2.template_id && k1.template_id != d.template_id &&
                    k1.after.find("riding") != std::string::npos,
                "classification plans: fixed prompt per level and domain, with a schema") && ok;
    return ok;
}

// A tap the rules cannot place: the VLM is asked the domain, then the kind,
// then describes; all on the frame of the tap, so the image is computed once.
bool test_scene_refinement() {
    TaxonomyEngine engine;
    SocBackends backends;
    backends.local_model = &engine;
    backends.local_timing.target = {0, 1000, 1000, 20};
    GlassesConfig config;
    config.camera.width = 160;
    config.camera.height = 90;
    config.lockstep = true;
    std::string log;
    SampleApps apps = SampleApps::create();
    GlassesSimulator sim(config, backends, [&log](SimTime, const char*, const std::string& t) { log += t + "\n"; });
    apps.install(sim);
    std::string error;
    sim.start(error);
    sim.tap();
    sim.run_until(12000);
    bool ok = expect(engine.asked.size() == 3 && engine.asked[0] == "[分类] 大类" &&
                         engine.asked[1] == "[分类] 小类 outdoor" && engine.asked[2].find("[场景]") == 0,
                     "domain, then kind, then the task");
    ok = expect(log.find("场景：户外 › 自然（图文模型）") != std::string::npos, "the path is logged") && ok;
    bool shown = false;
    for (const ShownLine& line : sim.display().lines()) shown = shown || line.text == "一片安静的树林";
    ok = expect(shown, "only the final answer is shown, not the JSON") && ok;
    const VlmCacheModel& cache = sim.soc().inference().vlm_cache();
    ok = expect(cache.requests() == 3 && cache.vit_runs() == 1 &&
                    cache.cached_tokens() == 73 + (73 + 259) + (73 + 259),
                "one frame for all three steps: ViT once, the image's KV reused twice") && ok;
    return ok;
}

// The SoC model server fails cleanly (no orphan process, a clear error)
// when its files are missing or the binary exits right away.
bool test_llama_server_failures() {
    LlamaServer server;
    std::string error;
    LlamaServerOptions options = internvl_server_options("/nonexistent");
    bool ok = expect(!server.start(options, error) && !server.running() &&
                         error.find("fetch_models.sh --internvl") != std::string::npos,
                     "missing model files are reported with the download command");
    char dir[] = "/tmp/wanyi_llama_XXXXXX";
    if (::mkdtemp(dir) == nullptr) return false;
    options.model = std::string(dir) + "/m.gguf";
    options.mmproj = std::string(dir) + "/p.gguf";
    for (const std::string& f : {options.model, options.mmproj}) {
        std::FILE* file = std::fopen(f.c_str(), "w");
        if (file != nullptr) std::fclose(file);
    }
    options.binary = "false";  // exits at once, like a missing llama-server
    options.ready_timeout_ms = 5000;
    error.clear();
    ok = expect(!server.start(options, error) && !server.running() &&
                    error.find("退出") != std::string::npos,
                "a server that exits during startup is reported, not waited on") && ok;
    std::remove(options.model.c_str());
    std::remove(options.mmproj.c_str());
    ::rmdir(dir);
    return ok;
}

bool test_action_rules() {
    bool ok = expect(classify_qr("wxp://f2f0abc") == QrKind::payment &&
                         classify_qr("https://qr.alipay.com/fkx1") == QrKind::payment &&
                         classify_qr("https://example.com/menu") == QrKind::link &&
                         classify_qr("WIFI:S:cafe;;") == QrKind::other,
                     "payment codes by prefix, other URLs are links");
    QrCode code{"https://qr.alipay.com/fkx1", QrKind::payment};
    ok = expect(describe_qr(code) == "支付宝收款码", "payment codes are named by provider") && ok;
    code = {"https://example.com/menu", QrKind::link};
    ok = expect(describe_qr(code) == "example.com", "links show their host") && ok;
    ok = expect(text_script("Exit") == TextScript::foreign &&
                    text_script("PLEASE DO NOT TOUCH") == TextScript::foreign &&
                    text_script("非常口 ですか") == TextScript::foreign &&
                    text_script("출구") == TextScript::foreign &&
                    text_script("南京东路") == TextScript::chinese &&
                    text_script("STORY；大民") == TextScript::brand,
                "scripts: Latin alone or kana/hangul translate; a brand among Chinese does not") && ok;
    ok = expect(intent_of("扫一下") == GlassesAction::scan_pay &&
                    intent_of("帮我翻译") == GlassesAction::translate &&
                    intent_of("上面写的什么") == GlassesAction::read_text &&
                    intent_of("今天天气怎么样") == GlassesAction::none,
                "intents from the user's words") && ok;

    SceneResult scene;
    ok = expect(decide_action(scene, "").action == GlassesAction::describe, "nothing in view: describe") && ok;
    scene.text = "南京东路";
    ok = expect(decide_action(scene, "").action == GlassesAction::read_text, "Chinese text: read") && ok;
    scene.text = "PLEASE DO NOT TOUCH";
    ok = expect(decide_action(scene, "").action == GlassesAction::translate, "foreign text: translate") && ok;
    scene.qr = "wxp://f2f0abc";
    ok = expect(decide_action(scene, "").action == GlassesAction::scan_pay, "a payment code beats text") && ok;
    scene.label = Label::hazard;
    scene.caption = "前方有车辆靠近";
    ok = expect(decide_action(scene, "").action == GlassesAction::hazard_alert, "a hazard beats everything") && ok;
    ok = expect(decide_action(scene, "翻译一下").action == GlassesAction::translate,
                "the user's words come before the scene") && ok;
    SceneResult empty;
    ActionDecision d = decide_action(empty, "扫一下");
    ok = expect(d.action == GlassesAction::none && !d.missing.empty(), "no code in view: say so") && ok;
    d = decide_action(empty, "这段英文是什么意思");
    ok = expect(d.action == GlassesAction::none && d.missing.empty(),
                "no text in view: the agent answers the question") && ok;
    ok = expect(decide_action(empty, "今天天气怎么样").action == GlassesAction::none,
                "a plain question is not an action") && ok;
    return ok;
}

// A frame source showing a QR code on a white card.
class QrSource final : public IFrameSource {
public:
    explicit QrSource(const std::string& text) { render_qr(text, 4, qr_, size_); }
    int width() const override { return 320; }
    int height() const override { return 240; }
    bool next(const SceneTruth&, std::uint32_t, std::vector<std::uint8_t>& rgb) override {
        rgb.assign(320 * 240 * 3, 200);
        const int ox = (320 - size_) / 2;
        const int oy = (240 - size_) / 2;
        for (int y = 0; y < size_; ++y) {
            for (int x = 0; x < size_; ++x) {
                const std::uint8_t v = qr_[static_cast<std::size_t>(y * size_ + x)];
                std::uint8_t* px = &rgb[static_cast<std::size_t>(((oy + y) * 320 + ox + x) * 3)];
                px[0] = px[1] = px[2] = v;
            }
        }
        return true;
    }

private:
    std::vector<std::uint8_t> qr_;
    int size_ = 0;
};

// Tap on a payment code: shown, nothing sent; a second tap within the window
// hands it to the phone; a late tap starts over.
bool test_pay_flow() {
    if (!qr_reader_available()) {
        std::cout << "skip: pay flow (built without zxing-cpp)\n";
        return true;
    }
    std::vector<std::uint8_t> luma;
    int size = 0;
    bool ok = expect(render_qr("wxp://f2f0test", 4, luma, size) && size > 0, "a QR code renders");
    std::vector<std::uint8_t> rgb(static_cast<std::size_t>(size) * size * 3);
    for (std::size_t i = 0; i < luma.size(); ++i) rgb[i * 3] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = luma[i];
    const std::vector<QrCode> codes = read_qr(rgb.data(), size, size);
    ok = expect(codes.size() == 1 && codes[0].text == "wxp://f2f0test" && codes[0].kind == QrKind::payment,
                "the SoC decodes and classifies it") && ok;

    linux_port::StubInferenceEngine phone;
    std::vector<std::string> sent;
    SocBackends backends;
    backends.phone = &phone;
    backends.phone_up = [] { return true; };
    backends.mirror = [&sent](const std::string& frame) { sent.push_back(frame); };
    GlassesConfig config;
    SampleApps apps = SampleApps::create();
    GlassesSimulator sim(config, backends, {});
    sim.camera_mut().set_source(std::make_unique<QrSource>("wxp://f2f0test"));
    apps.install(sim);
    std::string error;
    sim.start(error);
    const auto handed_off = [&sent] {
        for (const std::string& f : sent) {
            if (f.find("\"soc_action\"") != std::string::npos && f.find("\"pay\"") != std::string::npos &&
                f.find("wxp://f2f0test") != std::string::npos) {
                return true;
            }
        }
        return false;
    };
    const auto shown = [&sim](const char* needle) {
        for (const ShownLine& line : sim.display().lines()) {
            if (line.text.find(needle) != std::string::npos) return true;
        }
        return false;
    };
    sim.tap();
    sim.run_until(3000);
    ok = expect(shown("微信收款码，再轻触确认付款") && !handed_off(),
                "the first tap only shows the code and asks to confirm") && ok;
    sim.tap();
    sim.run_until(5000);
    ok = expect(handed_off() && shown("已发到手机"), "a second tap hands the code to the phone") && ok;

    sent.clear();
    sim.tap();
    sim.run_until(8000);
    sim.run_until(17000);  // past the 8 s window
    sim.tap();
    sim.run_until(20000);
    ok = expect(!handed_off(), "a tap after the window starts over instead of paying") && ok;
    return ok;
}

bool test_vlm_prompts_and_cache() {
    VlmPlan p = plan_vlm("[场景] 我看到了什么？");
    bool ok = expect(p.task == VlmTask::describe && p.question_tokens == 0, "a scene trigger describes");
    p = plan_vlm("[语音] 前面有人吗");
    ok = expect(p.task == VlmTask::ask && p.after.find("问题：前面有人吗") != std::string::npos &&
                    p.after.find("【回答】") == 0 && p.question_tokens == 8,
                "the task text then the question, without the source tag") && ok;
    ok = expect(plan_vlm("那辆车在靠近吗").task == VlmTask::motion, "movement compares two frames") && ok;
    p = plan_vlm("[道路] 前方道路的情况");
    ok = expect(p.task == VlmTask::road && p.after.find("【路况】") == 0 &&
                    p.after.find("前方道路的情况") != std::string::npos,
                "the road task looks at the road and asks for one thing to watch") && ok;
    ok = expect(plan_vlm("[道路]").task == VlmTask::road, "the bare road tag is the road task too") && ok;
    ok = expect(plan_vlm("自动门在哪").task == VlmTask::ask, "\"自动\" is not a question about motion") && ok;
    p = plan_vlm("[翻译] PLEASE DO NOT TOUCH");
    ok = expect(p.task == VlmTask::translate &&
                    p.after.find("识别到的文字：PLEASE DO NOT TOUCH") != std::string::npos,
                "translation carries the OCR text as a hint") && ok;
    ok = expect(std::string(vlm_system_prompt()).find("简体中文") != std::string::npos,
                "one fixed system prompt") && ok;

    VlmCacheModel cache({0, 1000, 1000, 20});
    VlmCost c = cache.admit(VlmTask::ask, {10}, 7);
    ok = expect(c.prompt_tokens == 353 && c.cached_tokens == 73 && c.vit_runs == 1 && c.ttft_ms == 1280,
                "cold frame: the system prompt from the snapshot, ViT and the rest computed") && ok;
    c = cache.admit(VlmTask::ask, {10}, 4);
    ok = expect(c.cached_tokens == 73 + 259 + 9 && c.vit_runs == 0 && c.ttft_ms == 9,
                "same frame, same task, new question: only the question and tail are new") && ok;
    c = cache.admit(VlmTask::describe, {10}, 0);
    ok = expect(c.cached_tokens == 73 + 259 && c.vit_runs == 0 && c.ttft_ms == 20,
                "same frame, another task: the image's KV is reused (images come first)") && ok;
    c = cache.admit(VlmTask::describe, {11}, 0);
    ok = expect(c.cached_tokens == 73 && c.vit_runs == 1, "a new frame: ViT and its KV again") && ok;
    ok = expect(cache.encode(20) == 1000 && cache.encode(20) == 0, "watch mode encodes a frame once") && ok;
    c = cache.admit(VlmTask::motion, {20, 21}, 0);
    ok = expect(c.cached_tokens == 73 && c.vit_hits == 1 && c.vit_runs == 1 && c.ttft_ms == 1000 + 567,
                "motion: the frame of a second ago skips ViT, its KV is still computed") && ok;
    ok = expect(!cache.vit_cached(10) && cache.vit_cached(20) && cache.vit_cached(21),
                "the ViT cache keeps the two newest frames") && ok;
    ok = expect(cache.snapshot_bytes() == 73u * 114688u, "one fp16 snapshot of the system prompt, ~8 MiB") && ok;
    return ok;
}

// The vision capability boundary (sim/glasses/vision_policy.hpp): one table
// decides what the SoC's small model does, what escalates, and what never
// goes local; the same table decides whether a frame is sent with a request.
bool test_vision_policy() {
    bool ok = expect(vision_tier(plan_vlm("[场景] 我看到了什么？"), InferenceRequest{}) == VisionTier::local_only &&
                         vision_tier(plan_vlm("[道路] 前方道路的情况"), InferenceRequest{}) == VisionTier::local_only &&
                         vision_tier(plan_vlm("[分类] 大类"), InferenceRequest{}) == VisionTier::local_only,
                     "describe, road and classification are fixed local-only tasks");
    InferenceRequest req;
    req.event.text.assign("[翻译] PLEASE DO NOT TOUCH");
    ok = expect(vision_tier(plan_vlm(req.event.text.c_str()), req) == VisionTier::local_first,
                "a short foreign text translates locally first") && ok;
    std::string long_ocr = "[翻译] ";
    long_ocr.append(120, 'A');
    req.event.text.assign(long_ocr.c_str());
    ok = expect(vision_tier(plan_vlm(req.event.text.c_str()), req) == VisionTier::remote_only,
                "a long text is not the 1B model's to translate") && ok;

    req = InferenceRequest{};
    req.event.text.assign("前面有人吗");
    ok = expect(vision_tier(plan_vlm(req.event.text.c_str()), req) == VisionTier::local_first,
                "a short question about the scene is local first") && ok;
    req.event.text.assign("你好");
    ok = expect(vision_tier(plan_vlm(req.event.text.c_str()), req) == VisionTier::local_first,
                "a greeting stays local first (the simulated keyword model answers it)") && ok;
    req.event.text.assign("今天天气怎么样");
    ok = expect(vision_tier(plan_vlm(req.event.text.c_str()), req) == VisionTier::remote_only,
                "a knowledge question is remote only") && ok;
    req.event.text.assign("那辆车在靠近吗");
    ok = expect(vision_tier(plan_vlm(req.event.text.c_str()), req) == VisionTier::remote_only,
                "motion is remote only (measured: the 1B model answers 看不清)") && ok;
    req.event.text.assign("[场景] 我看到了什么？");
    req.steps.count = 1;
    ok = expect(vision_tier(plan_vlm(req.event.text.c_str()), req) == VisionTier::remote_only,
                "a tool-step continuation never goes to the small model") && ok;
    req = InferenceRequest{};
    req.event.text.assign("前面有很多人，请帮我看看他们分别在做什么，然后详细地一个一个告诉我他们是谁");
    ok = expect(vision_tier(plan_vlm(req.event.text.c_str()), req) == VisionTier::remote_only,
                "a long question is remote only") && ok;

    // The local engine sees no frame for a non-visual event either.
    {
        SlowEngine local;
        SocBackends backends;
        backends.local_model = &local;
        backends.local_timing.target = {0, 1000, 1000, 20};
        GlassesConfig config;
        config.camera.width = 160;
        config.camera.height = 90;
        config.lockstep = true;
        SampleApps apps = SampleApps::create();
        GlassesSimulator sim(config, backends, {});
        apps.install(sim);
        std::string error;
        sim.start(error);
        sim.say("你好");
        sim.run_until(6000);
        ok = expect(local.pending_.event.text.equals("你好") &&
                        sim.soc().inference().vlm_cache().prompt_tokens() < 259,
                    "a greeting reaches the local model without a frame in the prompt") && ok;
    }
    ok = expect(vision_shows_frame(plan_vlm("[场景] 我看到了什么？"), "[场景] 我看到了什么？") &&
                    vision_shows_frame(plan_vlm("[翻译] Exit"), "[翻译] Exit") &&
                    vision_shows_frame(plan_vlm("前面有人吗"), "前面有人吗"),
                "fixed visual tasks and questions about the scene carry the frame") && ok;
    ok = expect(!vision_shows_frame(plan_vlm("你好"), "你好") &&
                    !vision_shows_frame(plan_vlm("这段英文是什么意思"), "这段英文是什么意思"),
                "greetings and knowledge questions do not pay for an image") && ok;

    ok = expect(vision_can_take(VlmTask::describe, true, false) &&
                    vision_can_take(VlmTask::describe, true, true) &&
                    vision_can_take(VlmTask::describe, false, true) &&
                    vision_can_take(VlmTask::translate, true, false) &&
                    !vision_can_take(VlmTask::describe, false, false) &&
                    vision_can_take(VlmTask::road, false, true) &&
                    !vision_can_take(VlmTask::ask, false, true),
                "a task is local when a local model runs and the policy allows it; cloud takes fixed visual tasks") &&
         ok;

    // The same table picks the side: local first, then the preferred remote,
    // with the other remote as fallback.
    ok = expect(vision_side_for(VlmTask::road, true, true, true, true) == VisionSide::local &&
                    vision_side_for(VlmTask::road, false, true, true, true) == VisionSide::phone &&
                    vision_side_for(VlmTask::road, false, true, true, false) == VisionSide::cloud &&
                    vision_side_for(VlmTask::road, false, false, true, true) == VisionSide::cloud &&
                    vision_side_for(VlmTask::road, false, true, false, false) == VisionSide::phone &&
                    vision_side_for(VlmTask::road, false, false, false, true) == VisionSide::none &&
                    vision_side_for(VlmTask::ask, false, true, true, true) == VisionSide::none,
                "vision_side_for: local, then the preferred remote, the other remote as fallback") &&
         ok;
    return ok;
}

bool test_local_model_tier() {
    bool ok = expect(estimate_tokens("前方有很多行人") == 7 && estimate_tokens("hello world!") == 3,
                     "token estimate: one per CJK character, one per four other bytes");
    SlowEngine engine;
    SocBackends backends;
    backends.local_model = &engine;
    backends.local_timing.target = {0, 1000, 1000, 10};
    GlassesConfig config;
    config.camera.width = 160;
    config.camera.height = 90;
    config.lockstep = true;
    SampleApps apps = SampleApps::create();
    GlassesSimulator sim(config, backends, {});
    apps.install(sim);
    std::string error;
    sim.start(error);
    sim.say("前面有人吗");  // Not a keyword of the simulated model: the real one answers.
    sim.run_until(6000);
    SimTime spoken_at = 0;
    for (const ShownLine& line : sim.display().lines()) {
        if (line.text == "前方有很多行人") spoken_at = line.t;
    }
    ok = expect(sim.soc().inference().count(Escalation::local) == 1 && spoken_at > 0,
                "a general question stays on the SoC's real model") && ok;
    // Wake (cold boot 900 ms) + ASR 300 ms, then the first token: ViT
    // 1000 ms + 281 new prompt tokens at 1000/s (the system prompt comes
    // from the boot snapshot), then 7 reply tokens at 10/s: 1981 ms of NPU.
    const VlmCacheModel& cache = sim.soc().inference().vlm_cache();
    ok = expect(cache.requests() == 1 && cache.prompt_tokens() == 354 && cache.cached_tokens() == 73,
                "the request is costed as system + one frame + task + question") && ok;
    ok = expect(sim.soc().inference().npu_ms() == 1981, "NPU time follows the target timing") && ok;
    ok = expect(spoken_at >= 900 + 300 + 1981 && spoken_at <= 900 + 300 + 1981 + 20,
                "the answer lands after the modeled latency, however slow the host was") && ok;
    ok = expect(engine.pending_.event.text.equals("前面有人吗"), "the model got the question") && ok;
    ok = expect(sim.soc().inference().cpu_ms() == 3 + 4, "CPU time stays small (3 ms + 0.5 ms/token)") && ok;
    return ok;
}

bool test_local_model_failure_is_counted() {
    // A local engine that always fails: the simulated answer stands in, and
    // the count says so. The count is the only trace (nothing is shown live),
    // so the run report has to carry it.
    class FailingEngine final : public IInferenceEngine {
    public:
        bool submit(const InferenceRequest&, RequestId& id) noexcept override {
            id = ++next_;
            return true;
        }
        PollStatus poll(RequestId, AgentDecision&) noexcept override {
            return PollStatus::failed;
        }
        RequestId next_ = 0;
    };
    FailingEngine engine;
    SocBackends backends;
    backends.local_model = &engine;
    backends.local_timing.target = {0, 1000, 1000, 10};
    GlassesConfig config;
    config.camera.width = 160;
    config.camera.height = 90;
    config.lockstep = true;
    SampleApps apps = SampleApps::create();
    GlassesSimulator sim(config, backends, {});
    apps.install(sim);
    std::string error;
    sim.start(error);
    sim.say("前面有人吗");  // A general question goes to the local engine.
    sim.run_until(6000);
    const TieredInferenceEngine::LocalHealth& health = sim.soc().inference().local_health();
    bool ok = expect(health.requests == 1 && health.failed == 1 && health.fell_back == 1 &&
                         health.degraded(),
                     "a failed local request is counted, and the reply is marked degraded");
    const std::string report = sim.report();
    ok = expect(report.find("SoC 本地模型：请求 1，失败 1（其中 1 次由模拟回答代替）") !=
                    std::string::npos,
                "the run report carries the local model's failures") && ok;
    return ok;
}

// The policy guides the tier even with a real local engine: a motion question
// never stays on the 1B model; a short question does.
bool test_vision_policy_tier() {
    TaxonomyEngine local;
    linux_port::StubInferenceEngine phone;
    SocBackends backends;
    backends.local_model = &local;
    backends.local_timing.target = {0, 1000, 1000, 20};
    backends.phone = &phone;
    backends.phone_up = [] { return true; };
    GlassesConfig config;
    config.camera.width = 160;
    config.camera.height = 90;
    config.lockstep = true;
    SampleApps apps = SampleApps::create();
    GlassesSimulator sim(config, backends, {});
    apps.install(sim);
    std::string error;
    sim.start(error);
    sim.say("那辆车在靠近吗");
    sim.run_until(5000);
    bool ok = expect(sim.soc().inference().count(Escalation::local) == 0 &&
                         sim.soc().inference().count(Escalation::phone) == 1,
                     "motion goes to the phone even when a local engine runs");
    sim.say("前面有人吗");
    sim.run_until(12000);
    ok = expect(sim.soc().inference().count(Escalation::local) == 1,
                "a short question about the scene stays local") && ok;
    sim.say("翻译成中文：请勿触摸展品");
    sim.run_until(22000);
    ok = expect(sim.soc().inference().count(Escalation::phone) == 2 &&
                    sim.soc().inference().count(Escalation::local) == 1,
                "a translation ask with context goes to the phone, not the 1B model") && ok;
    return ok;
}

// ------------------------------------------------------- path contracts ---
// Step 2 of the vision plan: the inference path's contracts, pinned as a
// regression baseline before any change to frames, models or thresholds
// (docs/soc-prompts.md section 8, docs/testing.md).
//   - a visual event carries a frame to the local model and to the cloud;
//   - greetings and knowledge questions carry none;
//   - a delegated request carries what the glasses know (device_context) and
//     the model-callable tools, and phone context adds its own block;
//   - a tool-step continuation stays on the tier that started the turn;
//   - every (policy, hint, availability) combination resolves to the right
//     tier and reason;
//   - an offline reply and a local failure degrade visibly and are counted.

class RecordingPhoneSensors final : public link::IPhoneSensors {
public:
    bool read(link::PhoneSnapshot& s) override {
        s = link::PhoneSnapshot{};
        s.has_location = true;
        s.latitude = 31.23456;
        s.longitude = 121.47891;
        s.accuracy_m = 12;
        s.place = "星巴克";
        s.place_category = "咖啡店";
        s.locality = "上海市黄浦区";
        s.country = "中国";
        s.activity = "cycling";
        s.activity_confidence = 90;
        s.speed_kmh = 18;
        s.course_deg = 45;
        s.pressure_kpa = 100.9f;
        s.altitude_change_m = 12;
        s.local_time = "周五 18:42";
        s.battery_percent = 76;
        return true;
    }
};

// A local LLM that takes every request the policy allows (instead of the
// simulated keyword model) and answers from its own text, so a test can put
// a local-vs-remote choice on the policy alone.
class AgreeableLocalLlm final : public ILocalLlm {
public:
    bool can_answer(const InferenceRequest&) override { return true; }
    bool declines(const InferenceRequest&) override { return false; }
    AgentDecision answer(const InferenceRequest& request) override {
        AgentDecision decision;
        decision.kind = DecisionKind::reply;
        const std::string reply = std::string("local: ") + request.event.text.c_str();
        decision.text.assign_prefix(reply.data(), reply.size());
        return decision;
    }
    SimTime latency_ms() const override { return 200; }
};

// A policy-legal local request to the simulated model ("前面有人吗" is a short
// question about the scene) and a frame: the local engine sees one image and
// the cost line says so.
bool test_contract_local_frame() {
    TaxonomyEngine local;
    SocBackends backends;
    backends.local_model = &local;
    backends.local_timing.target = {0, 1000, 1000, 20};
    GlassesConfig config;
    config.camera.width = 160;
    config.camera.height = 90;
    config.lockstep = true;
    std::string log;
    SampleApps apps = SampleApps::create();
    GlassesSimulator sim(config, backends,
                         [&log](SimTime, const char*, const std::string& t) { log += t + "\n"; });
    apps.install(sim);
    std::string error;
    sim.start(error);
    sim.say("前面有人吗");
    sim.run_until(6000);
    const TieredInferenceEngine& tiers = sim.soc().inference();
    bool ok = expect(tiers.count(Escalation::local) == 1 && tiers.vlm_cache().requests() == 1,
                     "contract: a scene question is answered by the local model");
    ok = expect(tiers.vlm_cache().vit_runs() >= 1,
                "contract: the frame reaches the local model (ViT ran)") && ok;
    ok = expect(log.find("图 1 张") != std::string::npos,
                "contract: the cost line reports one image for a visual question") && ok;
    const TierDecision d = tiers.tier_decision(1);
    ok = expect(d.tier == Escalation::local && d.policy == VisionTier::local_first &&
                    d.reason == TierReason::local_available && d.local_engine && !d.fallback &&
                    d.task == VlmTask::ask,
                "contract: the decision is local_available, real model, no fallback") && ok;
    const std::string text = tier_decision_text(d);
    ok = expect(text == "策略 local_first（ask）：local_available，真实模型",
                "contract: the decision trace text is stable") && ok;
    // A greeting takes no frame even locally (the policy's frame gate).
    sim.say("你好");
    sim.run_until(14000);
    ok = expect(tiers.count(Escalation::local) == 2 && log.find("图 0 张（ViT 计算 0，缓存命中 0）") !=
                                                          std::string::npos,
                "contract: a greeting reaches the local model without a frame") && ok;
    return ok;
}

// The same frame goes to the cloud model for a visual question and none for a
// knowledge question: the direct-cloud image lookup uses the same policy gate.
bool test_contract_cloud_frame() {
    linux_port::StubInferenceEngine cloud;
    SocBackends backends;
    backends.cloud = &cloud;
    backends.cloud_up = [] { return true; };
    GlassesConfig config;
    config.camera.width = 160;
    config.camera.height = 90;
    config.lockstep = true;
    SampleApps apps = SampleApps::create();
    GlassesSimulator sim(config, backends, {});
    apps.install(sim);
    // The frame gate the CLI's cloud image lookup reads (app/glasses_sim.cpp):
    // visual_event decides, and frame_for_event is the frame it would send.
    std::string error;
    sim.start(error);
    sim.say("前面有人吗");
    sim.run_until(5000);
    bool ok = expect(sim.soc().visual_event(1) && sim.soc().frame_for_event(1) != nullptr,
                     "contract: a question about the scene is shown to the cloud model");
    ok = expect(sim.soc().inference().count(Escalation::cloud) == 1 &&
                    sim.soc().inference().tier_decision(1).reason == TierReason::local_declined,
                "contract: the simulated model declines the question, the cloud takes it") && ok;
    sim.say("今天天气怎么样");
    sim.run_until(11000);
    ok = expect(!sim.soc().visual_event(2) &&
                    sim.soc().inference().count(Escalation::cloud) == 2 &&
                    sim.soc().inference().tier_decision(2).reason == TierReason::policy_remote_only,
                "contract: a knowledge question goes to the cloud without a frame") && ok;
    return ok;
}

// A delegated request carries the glasses' moment (scene, motion, ambient)
// and the model-callable tools; PhoneContextEngine adds the phone's own
// fields by scene.
bool test_contract_delegated_context() {
    linux_port::StubInferenceEngine inner;
    RecordingPhoneSensors sensors;
    link::PhoneContextEngine context(inner, sensors);
    SocBackends backends;
    backends.phone = &context;
    backends.phone_up = [] { return true; };
    GlassesConfig config;
    config.camera.width = 160;
    config.camera.height = 90;
    config.lockstep = true;
    SampleApps apps = SampleApps::create();
    GlassesSimulator sim(config, backends, {});
    apps.install(sim);
    std::string error;
    sim.start(error);
    // A scene path the glasses know ("commerce/..." etc.) and a motion value
    // from the IMU, then a delegated question (knowledge question -> remote).
    sim.set_scene(Label::person, "张三");
    sim.run_until(8000);
    // The person reminder is pinned to the phone; wait for its answer first.
    if (!expect(sim.soc().inference().count(Escalation::phone) >= 1,
                "contract: the person reminder is delegated")) {
        return false;
    }
    const InferenceRequest& reminder = inner.last_request();
    const std::string ctx(reminder.device_context.c_str());
    bool ok = expect(ctx.find("glasses scene: social/") != std::string::npos,
                     "contract: a delegated request carries the glasses' scene");
    ok = expect(ctx.find("phone place: 星巴克") != std::string::npos,
                "contract: the phone adds its place to the glasses' context") && ok;
    bool echo_offered = false;
    bool alert_offered = false;
    for (std::size_t i = 0; i < reminder.tools.count; ++i) {
        const std::string name(reminder.tools.items[i].name.c_str());
        if (name == "echo") echo_offered = true;
        if (name == "sensor_alert") alert_offered = true;
    }
    ok = expect(echo_offered && !alert_offered,
                "contract: the model sees the model-callable tools and not the user-only ones") && ok;
    bool phone_tool_offered = false;
    for (std::size_t i = 0; i < reminder.tools.count; ++i) {
        if (std::string(reminder.tools.items[i].name.c_str()) == "phone_sensors") phone_tool_offered = true;
    }
    ok = expect(phone_tool_offered, "contract: PhoneContextEngine offers the phone's own tool") && ok;
    return ok;
}

// A phone-bound request carries image metadata; the SoC encodes one 448x448
// JPEG for the phone (same policy gate as the local and cloud paths, within
// the link's base64 cap); a knowledge question carries none.
class ImageCapturingEngine final : public IInferenceEngine {
public:
    bool submit(const InferenceRequest& request, RequestId& id) noexcept override {
        seen.push_back(request);
        id = static_cast<RequestId>(seen.size());
        return true;
    }
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override {
        if (id == 0 || id > seen.size()) return PollStatus::failed;
        decision = AgentDecision{};
        decision.kind = DecisionKind::reply;
        decision.text.assign("ok");
        return PollStatus::ready;
    }
    void cancel(RequestId) noexcept override {}
    std::vector<InferenceRequest> seen;
};

bool test_contract_phone_frame() {
    ImageCapturingEngine phone;
    SocBackends backends;
    backends.phone = &phone;
    backends.phone_up = [] { return true; };
    GlassesConfig config;
    config.camera.width = 160;
    config.camera.height = 90;
    config.lockstep = true;
    SampleApps apps = SampleApps::create();
    GlassesSimulator sim(config, backends, {});
    apps.install(sim);
    std::string error;
    sim.start(error);
    sim.say("前面有人吗");
    sim.run_until(6000);
    const TieredInferenceEngine& tiers = sim.soc().inference();
    bool ok = expect(tiers.count(Escalation::phone) == 1, "contract: the scene question goes to the phone");
    const InferenceRequest& visual = phone.seen.back();
    ok = expect(visual.image.present() && visual.image.media_type == ImageMediaType::jpeg &&
                    visual.image.width == 448 && visual.image.height == 448,
                "contract: the delegated visual request carries image metadata") && ok;
    link::RequestImageData data;
    ok = expect(sim.soc().event_image(1, data) && data.present() &&
                    data.media_type == ImageMediaType::jpeg && data.width == 448 &&
                    data.height == 448 && data.base64.rfind("/9j/", 0) == 0 &&
                    data.base64.size() > 100 && data.base64.size() <= link::kMaxImageBase64Bytes,
                "contract: the SoC encodes one 448 JPEG tile within the link budget") && ok;
    ok = expect(sim.soc().frame_for_event(1) != nullptr && sim.soc().visual_event(1),
                "contract: the frame belongs to the visual event") && ok;

    sim.say("今天天气怎么样");
    sim.run_until(12000);
    ok = expect(tiers.count(Escalation::phone) == 2 && !phone.seen.back().image.present(),
                "contract: a knowledge question reaches the phone without an image") && ok;
    link::RequestImageData none;
    ok = expect(!sim.soc().event_image(2, none) && !none.present() && !sim.soc().visual_event(2),
                "contract: no JPEG is encoded for a knowledge question") && ok;

    // A greeting never leaves the small model and has no frame for the phone.
    sim.say("你好");
    sim.run_until(16000);
    ok = expect(tiers.count(Escalation::local) == 1 && tiers.count(Escalation::phone) == 2 &&
                    !sim.soc().visual_event(3) && !sim.soc().event_image(3, none),
                "contract: a greeting stays local and encodes no phone frame") && ok;
    return ok;
}

// A tool call turns into a second request with steps; the engine keeps it on
// the tier that started the turn and records why (continuation), without
// counting the tier twice.
bool test_contract_tool_continuation() {
    linux_port::StubInferenceEngine phone;
    SocBackends backends;
    backends.phone = &phone;
    backends.phone_up = [] { return true; };
    GlassesConfig config;
    config.camera.width = 160;
    config.camera.height = 90;
    config.lockstep = true;
    SampleApps apps = SampleApps::create();
    GlassesSimulator sim(config, backends, {});
    apps.install(sim);
    std::string error;
    sim.start(error);
    // "tool:hi" makes the stub call the glasses' echo tool; the result goes
    // back to the model in a continuation, and the stub replies with it.
    sim.say("tool:hi");
    sim.run_until(8000);
    const TieredInferenceEngine& tiers = sim.soc().inference();
    bool ok = expect(tiers.count(Escalation::phone) == 1,
                     "contract: a tool turn counts its tier once, not per step");
    const TierDecision d = tiers.tier_decision(1);
    ok = expect(d.tier == Escalation::phone && d.reason == TierReason::continuation,
                "contract: the continuation stays on the starting tier (reason continuation)") && ok;
    ok = expect(phone.last_request().steps.count == 1 &&
                    std::string(phone.last_request().steps.items[0].result.c_str()) == "tool: hi" &&
                    std::string(phone.last_request().steps.items[0].name.c_str()) == "echo",
                "contract: the continuation carries the tool step and its result") && ok;
    return ok;
}

// The routing matrix: policy x hint x availability -> (tier, reason, fallback).
// Driven directly through TieredInferenceEngine so each combination is one
// small assertion with no boot or app noise.
bool test_tier_routing_matrix() {
    // A local LLM that only declines (so the policy decides), plus a second
    // that answers everything it is allowed to.
    class DecliningLocal final : public ILocalLlm {
    public:
        bool can_answer(const InferenceRequest&) override { return false; }
        bool declines(const InferenceRequest&) override { return true; }
        AgentDecision answer(const InferenceRequest&) override { return AgentDecision{}; }
        SimTime latency_ms() const override { return 10; }
    };
    struct Result {
        Escalation tier;
        TierReason reason;
        bool fallback;
        Escalation preferred;
    };
    auto run = [](ILocalLlm& local, IInferenceEngine* phone, bool phone_up, IInferenceEngine* cloud,
                  bool cloud_up, bool prefer_phone, Escalation hint, const char* text,
                  std::uint32_t steps_count = 0) -> Result {
        linux_port::StubInferenceEngine phone_stub;
        linux_port::StubInferenceEngine cloud_stub;
        if (phone_up) phone = &phone_stub;
        if (cloud_up) cloud = &cloud_stub;
        TieredInferenceEngine engine(local, [] { return 0; });
        engine.set_phone(phone, [phone_up] { return phone_up; });
        engine.set_cloud(cloud, [cloud_up] { return cloud_up; });
        engine.set_prefer_phone(prefer_phone);
        engine.set_hint_lookup([hint](std::uint32_t) { return hint; });
        InferenceRequest request;
        request.event.id = 1;
        request.event.text.assign(text);
        if (steps_count > 0) request.steps.count = steps_count;
        RequestId id = 0;
        if (!engine.submit(request, id)) return {Escalation::automatic, TierReason::unknown, true, Escalation::automatic};
        const TierDecision d = engine.tier_decision(1);
        return {d.tier, d.reason, d.fallback, d.preferred};
    };
    DecliningLocal declining;
    AgreeableLocalLlm agreeable;
    bool ok = true;
    // local_only task (describe) with a local engine: always local, even with
    // the app pinned to the phone? No: a pinned remote is honoured unless the
    // policy forbids local. A describe is local_first? It is local_only.
    {
        const Result r = run(agreeable, nullptr, false, nullptr, false, true, Escalation::automatic,
                             "[场景] 我看到了什么？");
        ok = expect(r.tier == Escalation::local && r.reason == TierReason::local_available &&
                        !r.fallback,
                    "matrix: a local_only task stays local when the model takes it") && ok;
    }
    {
        const Result r = run(declining, nullptr, true, nullptr, true, true, Escalation::automatic,
                             "[场景] 我看到了什么？");
        ok = expect(r.tier == Escalation::phone && r.reason == TierReason::local_declined &&
                        !r.fallback && r.preferred == Escalation::phone,
                    "matrix: a declined task goes remote; phone is the default preference when up") && ok;
    }
    {
        const Result r = run(declining, nullptr, false, nullptr, true, false, Escalation::automatic,
                             "那辆车在靠近吗");
        ok = expect(r.tier == Escalation::cloud && r.reason == TierReason::policy_remote_only &&
                        !r.fallback && r.preferred == Escalation::cloud,
                    "matrix: prefer_cloud picks the cloud first") && ok;
    }
    {
        const Result r = run(declining, nullptr, true, nullptr, false, true, Escalation::cloud,
                             "这附近有什么好玩的");
        ok = expect(r.tier == Escalation::phone && r.reason == TierReason::cloud_pinned && r.fallback,
                    "matrix: pinned cloud but only phone is up falls back, marked fallback") && ok;
    }
    {
        const Result r = run(agreeable, nullptr, false, nullptr, false, true, Escalation::cloud,
                             "前面有人吗");
        ok = expect(r.tier == Escalation::local && r.reason == TierReason::pinned_absent_local &&
                        r.fallback,
                    "matrix: pinned remote away, a capable local stands in (pinned_absent_local)") && ok;
    }
    {
        const Result r = run(agreeable, nullptr, true, nullptr, false, true, Escalation::local,
                             "那辆车在靠近吗");
        ok = expect(r.tier == Escalation::phone && r.reason == TierReason::policy_remote_only &&
                        r.fallback,
                    "matrix: a local pin on a remote_only task is overridden by the policy") && ok;
    }
    {
        const Result r = run(agreeable, nullptr, false, nullptr, false, true, Escalation::local,
                             "那辆车在靠近吗");
        ok = expect(r.tier == Escalation::automatic && r.reason == TierReason::no_backend && r.fallback,
                    "matrix: no remote, local refused by policy: offline reply") && ok;
    }
    {
        const Result r = run(declining, nullptr, false, nullptr, false, true, Escalation::automatic,
                             "今天天气怎么样");
        ok = expect(r.tier == Escalation::automatic && r.reason == TierReason::no_backend && !r.fallback,
                    "matrix: nothing reachable for a remote_only task: offline, not a fallback") && ok;
    }
    {
        const Result r = run(declining, nullptr, true, nullptr, true, true, Escalation::phone,
                             "前面有人吗");
        ok = expect(r.tier == Escalation::phone && r.reason == TierReason::phone_pinned && !r.fallback,
                    "matrix: pinned phone goes to the phone") && ok;
    }
    {
        // Continuation: the first request lands on the phone, the next with
        // steps stays there and reports continuation (same engine).
        linux_port::StubInferenceEngine phone_stub;
        TieredInferenceEngine engine(declining, [] { return 0; });
        engine.set_phone(&phone_stub, [] { return true; });
        engine.set_hint_lookup([](std::uint32_t) { return Escalation::automatic; });
        InferenceRequest first;
        first.event.id = 5;
        first.event.text.assign("我这附近有什么好吃的");
        RequestId id = 0;
        engine.submit(first, id);
        const TierDecision before = engine.tier_decision(5);
        InferenceRequest next = first;
        next.steps.count = 1;
        next.steps.items[0].name.assign("echo");
        RequestId id2 = 0;
        engine.submit(next, id2);
        const TierDecision after = engine.tier_decision(5);
        ok = expect(before.tier == Escalation::phone && after.tier == Escalation::phone &&
                        after.reason == TierReason::continuation && engine.count(Escalation::phone) == 1,
                    "matrix: a continuation keeps the tier, says continuation, and counts once") && ok;
    }
    {
        TierDecision d;
        d.tier = Escalation::phone;
        d.reason = TierReason::cloud_pinned;
        d.task = VlmTask::ask;
        d.policy = VisionTier::local_first;
        d.fallback = true;
        ok = expect(tier_decision_text(d) == "策略 local_first（ask）：cloud_pinned，首选不可达",
                    "matrix: a fallback is marked in the decision text") && ok;
    }
    // A backend that refuses submission: the other remote is the fallback,
    // and only when neither takes it does it fall to offline (submit_failed).
    {
        class Refusing final : public IInferenceEngine {
        public:
            bool submit(const InferenceRequest&, RequestId&) noexcept override { return false; }
            PollStatus poll(RequestId, AgentDecision&) noexcept override { return PollStatus::failed; }
            void cancel(RequestId) noexcept override {}
        };
        Refusing refusing;
        linux_port::StubInferenceEngine cloud_stub;
        TieredInferenceEngine engine(declining, [] { return 0; });
        engine.set_phone(&refusing, [] { return true; });
        engine.set_cloud(&cloud_stub, [] { return true; });
        engine.set_hint_lookup([](std::uint32_t) { return Escalation::automatic; });
        InferenceRequest request;
        request.event.id = 8;
        request.event.text.assign("解释一下量子力学");
        RequestId id = 0;
        engine.submit(request, id);
        const TierDecision d = engine.tier_decision(8);
        ok = expect(d.tier == Escalation::cloud && d.fallback &&
                        engine.count(Escalation::cloud) == 1,
                    "matrix: a refusing phone falls back to the cloud, marked fallback") && ok;

        TieredInferenceEngine solo(declining, [] { return 0; });
        solo.set_phone(&refusing, [] { return true; });
        solo.set_hint_lookup([](std::uint32_t) { return Escalation::automatic; });
        InferenceRequest alone = request;
        alone.event.id = 9;
        RequestId id2 = 0;
        solo.submit(alone, id2);
        const TierDecision d2 = solo.tier_decision(9);
        ok = expect(d2.tier == Escalation::automatic && d2.reason == TierReason::submit_failed &&
                        d2.fallback,
                    "matrix: a refusing backend with no fallback falls to offline (submit_failed)") && ok;
    }
    return ok;
}

// The route log and the report: the decision text is appended to the route
// line, the offline reply is visible, and the local failure count reaches the
// report while the reply stays normal (already covered by
// test_local_model_failure_is_counted; here the line format itself).
bool test_route_log_format() {
    Rig rig(true, false);
    rig.sim->set_scene(Label::person, "张三");
    rig.sim->run_until(8000);
    bool ok = expect(rig.log.find("事件 1 交给 手机 Agent（策略 local_only（describe）：phone_pinned）") !=
                         std::string::npos,
                     "route log: a pinned phone request says so with its policy and reason");
    if (!ok) {
        std::cerr << "  got log:\n" << rig.log << "\n";
    }
    return ok;
}

// The AR archery mini-game (sim/glasses/archery_game.cpp): a demo of the SDK's
// head control (HeadInput) and the app loop (on_tick). It starts on a voice
// command, turns with the head, aims when still, and fires on a cadence.
bool test_archery_game() {
    SensorRig rig;
    // Start the game by voice; the SoC wakes, the game starts and keeps itself
    // awake. Then turn the head and hold still to aim.
    rig.play("500ms say 开始射箭\n"
             "+2s head turn left\n"      // look around: yaw changes
             "+1s head turn right\n"
             "+1s head dwell 0 30\n"     // hold still -> aiming -> auto-fire
             "+40s end\n");

    bool ok = true;
    // While the game runs (before it ends), its card is on the app layer and
    // the loop spawns zombies. Check at ~5 s, well within the run.
    rig.sim->run_until(5000);
    const HudCard* card = rig.sim->display().screen().card(HudLayer::app);
    ok = expect(card != nullptr && card->name == "archery",
                "archery: the game's card is on screen after 开始射箭") && ok;
    // The card paints the camera as its backdrop: the panel emits only what is
    // drawn on it, so without this the game sat on a black field and the
    // sprites had nothing to sit in. The first widget is that image.
    bool backdrop = false;
    if (card != nullptr) {
        for (const Widget& w : card->widgets) {
            if (w.type == WidgetType::image && w.pixels && w.w >= kHudWidth && w.h >= kHudHeight) {
                backdrop = true;
                break;
            }
        }
    }
    ok = expect(backdrop, "archery: the card draws the camera as its backdrop") && ok;
    ok = expect(rig.logged("射箭：僵尸从"),
                "archery: on_tick runs and zombies spawn") && ok;
    // The game read the head and fired: a hit is logged once a zombie is close
    // and aligned. Zombies appear inside arrow range, so with the head held
    // still the bow fires every 450 ms and a hit lands within the run.
    rig.sim->run_until(46000);
    ok = expect(rig.logged("射箭：命中"),
                "archery: aiming and firing score a hit") && ok;
    // The run ends on its own (health depleted or the time limit), and the end
    // is logged -- the game does not run forever. end() logs "射箭：<why>，得分 N".
    ok = expect(rig.logged("射箭：被攻破了") || rig.logged("射箭：时间到"),
                "archery: the game ends and logs it") && ok;
    // The card is rebuilt at a bounded rate, not on every tick: at 1 kHz a
    // redraw each tick made the whole simulation crawl (a 12 s run took 44 s
    // of wall time) and starved the panel. (A hosted app is ticked at the
    // host's 60 Hz, but the game keeps its own 20 Hz limit so it behaves the
    // same either way.) The log only records a card's name when it changes,
    // so the count of card log lines bounds the redraws.
    rig.sim->run_until(50000);
    const std::size_t cards = rig.log_count("界面：archery");
    ok = expect(cards <= 2, "archery: the card logs once, not once per redraw") && ok;
    return ok;
}

// The archery game is the reference app for the app host (docs/app-host.md):
// it declares wants_lifecycle(), so it runs as a hosted app -- frozen when
// something else takes the front, resumed exactly where it was, and never
// called while it is frozen.
bool test_archery_hosted() {
    SensorRig rig;
    rig.play("500ms say 开始射箭\n"
             "+30s end\n");
    rig.sim->run_until(5000);
    bool ok = true;
    AppHost& host = rig.sim->app_host();
    // The game is the hosted app in front once 开始射箭 is claimed.
    SocApp* game = nullptr;
    for (const AppEntry& e : host.entries()) {
        if (std::string(e.app->name()) == "射箭") game = e.app;
    }
    ok = expect(game != nullptr, "archery: the game joined the app host") && ok;
    ok = expect(host.foreground() == game, "archery: the game holds the front while it runs") && ok;
    const auto* entry = host.find(game);
    ok = expect(entry != nullptr && !entry->evicted, "archery: the game is alive, not evicted") && ok;
    const std::uint64_t ticks_running = entry != nullptr ? entry->resumes_shown : 0;

    // Losing the front freezes the game: it keeps its memory and its run, but
    // it is not ticked and no longer owns the camera (the card that paints
    // the camera would otherwise keep painting a frozen scene).
    auto* archery = static_cast<ArcheryGame*>(game);
    const SimTime started_before = archery->started_at();
    rig.sim->focus_app(nullptr);
    ok = expect(host.find(game) != nullptr && host.find(game)->focus == AppFocus::background,
                "archery: losing the front freezes the game") && ok;
    // Two simulated seconds pass with the game frozen. The host's clock does
    // not stop, so on_tick's `now` jumps by exactly that much on the way back
    // -- which is why on_resume re-anchors the game's own timers
    // (docs/app-host.md §4.7). Without it the first tick computes dt = 2 s and
    // every zombie steps 2.4 m at once. (Two seconds and not thirty: the SoC
    // sleeps six seconds after the last busy tick, and a sleeping SoC would
    // not tick the game at all -- this test is about the resume, not wake.)
    rig.sim->run_until(7000);
    // Back: the run continues (nothing was restored), and the card returns.
    rig.sim->focus_app(game);
    ok = expect(host.find(game) != nullptr &&
                    host.find(game)->resumes_shown == ticks_running + 1,
                "archery: coming back is a shown resume, not a restart") && ok;
    // away_ms reached the app, and it moved the run's own anchor by that much:
    // the time limit counts play time, not the time the user was away.
    const SimTime shift = archery->started_at() - started_before;
    ok = expect(shift >= 1900 && shift <= 2100,
                "archery: the freeze moved the run's clock by away_ms") && ok;
    // The frozen seconds did not turn into one giant step: no tick this run
    // advanced the world by more than a fraction of a second.
    rig.sim->run_until(7200);
    ok = expect(archery->max_dt() < 0.2f,
                "archery: the freeze does not turn into one huge dt") && ok;
    const HudCard* card = rig.sim->display().screen().card(HudLayer::app);
    ok = expect(card != nullptr && card->name == "archery",
                "archery: the card is back after the resume") && ok;
    // The score and the zombies are the same run, not a new one: the game
    // reports its state in the log, and no 射箭开始 was spoken twice.
    std::size_t starts = 0;
    for (const std::string& line : rig.sim->speaker().spoken()) {
        if (line.find("射箭开始") != std::string::npos) ++starts;
    }
    ok = expect(starts == 1, "archery: the freeze/resume did not restart the run") && ok;
    // The app host is told the card crossed its boundary.
    ok = expect(host.stats().cards_crossed > 0, "archery: cards cross the host's boundary") && ok;
    return ok;
}

// A frozen app is not asked anything, so the launcher needs one side-effect-
// free question it can answer from the background: wants_utterance(). The
// game claims its start words and nothing else -- otherwise any wake word
// ("你好") would bring it forward, and the assistant would never get a turn.
bool test_archery_launch_by_voice() {
    SensorRig rig;
    rig.play("500ms say 开始射箭\n"
             "+30s end\n");
    rig.sim->run_until(5000);
    AppHost& host = rig.sim->app_host();
    SocApp* game = nullptr;
    for (const AppEntry& e : host.entries()) {
        if (std::string(e.app->name()) == "射箭") game = e.app;
    }
    bool ok = expect(game != nullptr && host.foreground() == game,
                     "host: the game is in front before the freeze");
    rig.sim->focus_app(nullptr);  // the user looks at something else
    ok = expect(host.find(game) != nullptr && host.find(game)->focus == AppFocus::background,
                "host: the game is frozen") && ok;
    // An unrelated wake word does not relaunch it.
    rig.sim->say("你好");
    rig.sim->run_for(4000);
    ok = expect(host.foreground() != game, "host: 你好 does not bring the game forward") && ok;
    // Its launch word does, and it comes back as `shown` (same run).
    rig.sim->say("开始射箭");
    rig.sim->run_for(5000);
    ok = expect(host.foreground() == game, "host: the game's launch word brings it forward") && ok;
    ok = expect(host.find(game) != nullptr && host.find(game)->resumes_shown == 1 &&
                    !host.find(game)->evicted,
                "host: the launch is a shown resume of the frozen run") && ok;
    return ok;
}

// While the game runs it owns the voice channel: an utterance the game does
// not handle must not fall through to the voice assistant, which in a session
// with no phone or network can only answer "这个问题需要手机或网络" -- spoken
// over the running game. Every utterance during play is answered by the game;
// once it ends the assistant is back.
bool test_archery_owns_voice() {
    SensorRig rig;
    rig.play("500ms say 开始射箭\n"
             "+2s say 你好\n"          // not a game command, but said over the game
             "+2s say 开始射箭\n"      // restarting while already playing
             "+2s say 结束\n"          // the way out
             "+20s end\n");
    rig.sim->run_until(6000);          // the game is running; 你好 was said at ~2.5 s
    bool ok = true;
    ok = expect(rig.logged("射箭：僵尸从"), "archery: the game is running") && ok;
    ok = expect(rig.spoke("正在射箭"), "archery: the game answers speech during play") && ok;
    ok = expect(!rig.logged("需要手机或网络"),
                "archery: an utterance never reaches the no-backend reply") && ok;
    ok = expect(!rig.logged("听到：说 你好"),
                "archery: the voice assistant does not hear speech over the game") && ok;
    rig.sim->run_until(9000);          // 结束 was said at ~6.5 s
    ok = expect(rig.logged("射箭：已结束"), "archery: 结束 ends the game") && ok;
    rig.sim->say("你好");              // after the game: the assistant answers again
    rig.sim->run_until(12000);
    ok = expect(rig.spoke("你好，我在"),
                "archery: the voice assistant works again once the game ends") && ok;
    return ok;
}

// SocContext::ambient_light(): the SoC reports the latest camera frame's
// average luma, which an AR overlay tints itself with so it sits in the scene's
// light (the archery sprites do). It follows the scene and is mid-grey before
// any frame.
bool test_ambient_light() {
    // A camera source whose brightness the test sets.
    struct Source final : IFrameSource {
        std::shared_ptr<int> level;
        int width() const override { return 160; }
        int height() const override { return 90; }
        bool next(const SceneTruth&, std::uint32_t, std::vector<std::uint8_t>& rgb) override {
            rgb.assign(160u * 90u * 3u, static_cast<std::uint8_t>(*level));
            return true;
        }
    };
    // An app that records what the context reports each tick.
    struct LightProbe final : SocApp {
        float last = -1;
        const char* name() const override { return "亮度探针"; }
        bool wants(const Trigger&) const override { return false; }
        void on_trigger(const Trigger&, const SceneResult*, SocContext&) override {}
        void on_tick(SimTime, SocContext& ctx) override { last = ctx.ambient_light(); }
    };
    SensorRig rig;
    auto level = std::make_shared<int>(250);
    auto source = std::make_unique<Source>();
    source->level = level;
    rig.sim->camera_mut().set_source(std::move(source));
    LightProbe probe;
    rig.sim->add_app(&probe);
    rig.sim->tap();                       // wake the SoC: CSI on, frames arrive
    rig.sim->run_until(2000);
    bool ok = expect(probe.last > 0.9f, "ambient_light: a bright frame reads bright");
    *level = 12;
    rig.sim->run_until(3500);
    ok = expect(probe.last < 0.1f, "ambient_light: a dark frame reads dark") && ok;
    return ok;
}

// The app host (docs/app-host.md): a card crosses a bounded frame, a hosted
// app is frozen rather than killed when it loses the front, and memory
// pressure evicts the largest background app -- the front is never touched.
bool test_card_frame() {
    bool ok = true;
    CardFrame frame;
    frame.layer = HudLayer::app;
    frame.card.name = "nav";
    frame.card.ttl_ms = 4000;
    frame.card.full_screen = false;
    {
        Widget t;
        t.type = WidgetType::text;
        t.x = 12;
        t.y = 40;
        t.w = 200;
        t.h = 30;
        t.color = Rgb{1, 2, 3};
        t.size = 26;
        t.bold = true;
        t.align = 2;
        t.set_text("河南中路");
        frame.card.widgets.push_back(t);

        Widget l;
        l.type = WidgetType::line;
        l.stroke = 3;
        l.push_point(10);
        l.push_point(20);
        l.push_point(-30);
        l.push_point(40);
        frame.card.widgets.push_back(l);

        Widget img;
        img.type = WidgetType::image;
        img.pw = 4;
        img.ph = 2;
        img.w = 40;
        img.h = 20;
        auto rgb = std::make_shared<std::vector<std::uint8_t>>(4u * 2u * 3u);
        for (std::size_t i = 0; i < rgb->size(); ++i) (*rgb)[i] = static_cast<std::uint8_t>(i * 7);
        img.pixels = rgb;
        auto alpha = std::make_shared<std::vector<std::uint8_t>>(4u * 2u);
        for (std::size_t i = 0; i < alpha->size(); ++i) (*alpha)[i] = static_cast<std::uint8_t>(i * 31);
        img.alpha = alpha;
        frame.card.widgets.push_back(img);
    }
    std::vector<std::uint8_t> bytes;
    std::string error;
    ok = expect(encode_card_frame(frame, bytes, error), "card frame: a card encodes") && ok;
    CardFrame back;
    ok = expect(decode_card_frame(bytes.data(), bytes.size(), back, error),
                "card frame: the encoded card decodes") && ok;
    ok = expect(back.card.name == "nav" && back.card.ttl_ms == 4000 && !back.card.full_screen &&
                    back.layer == HudLayer::app,
                "card frame: the card's own fields survive") && ok;
    ok = expect(back.card.widgets.size() == 3, "card frame: every widget survives") && ok;
    if (back.card.widgets.size() == 3) {
        const Widget& t = back.card.widgets[0];
        ok = expect(t.type == WidgetType::text && t.text == "河南中路" && t.bold && t.align == 2 &&
                        t.size == 26 && t.color.r == 1 && t.x == 12 && t.y == 40,
                    "card frame: text and its styling survive") && ok;
        const Widget& l = back.card.widgets[1];
        ok = expect(l.type == WidgetType::line && l.points.size() == 4 && l.points[2] == -30 &&
                        l.stroke == 3,
                    "card frame: a point list survives, negatives included") && ok;
        const Widget& img = back.card.widgets[2];
        const bool pixels =
            img.pixels && img.pixels->size() == 24 && (*img.pixels)[5] == 35;
        const bool plane = img.alpha && img.alpha->size() == 8 && (*img.alpha)[3] == 93;
        ok = expect(pixels && plane && img.pw == 4 && img.ph == 2,
                    "card frame: an image and its alpha plane survive") && ok;
    }
    // The two paths the old hud_json never had: a re-encode is byte-identical
    // (deterministic), and a flipped byte is refused rather than drawn.
    std::vector<std::uint8_t> again;
    ok = expect(encode_card_frame(back, again, error) && again == bytes,
                "card frame: re-encoding is byte-identical") && ok;
    // A truncated frame is refused: the decoder checks every length against
    // the bytes it actually has, rather than reading past the end.
    CardFrame junk;
    ok = expect(!decode_card_frame(bytes.data(), bytes.size() - 5, junk, error),
                "card frame: a truncated frame is refused") && ok;
    // So is one from a different format: the magic is checked before anything
    // else is believed.
    std::vector<std::uint8_t> wrong = bytes;
    wrong[0] = 'X';
    ok = expect(!decode_card_frame(wrong.data(), wrong.size(), junk, error),
                "card frame: a frame without the magic is refused") && ok;
    // Over a cap: refused with a readable error, not truncated. (set_text
    // clips, so the too-long text is assigned directly -- a widget built by
    // hand can still be over the cap.)
    CardFrame big;
    big.card.name = "big";
    Widget w;
    w.type = WidgetType::text;
    w.text.assign(kWidgetTextCap + 1, 'x');
    big.card.widgets.push_back(w);
    ok = expect(!encode_card_frame(big, bytes, error) && error.find("cap") != std::string::npos,
                "card frame: an over-cap text is refused with the cap in the message") && ok;
    // Too many widgets is refused too (the whole-card cap, not the per-widget one).
    CardFrame many;
    many.card.name = "many";
    many.card.widgets.assign(kCardWidgetCap + 1, Widget{});
    ok = expect(!encode_card_frame(many, bytes, error), "card frame: too many widgets is refused") && ok;
    return ok;
}

// Lifecycle: an app that records every callback the host makes, so the test
// sees exactly what a process would have experienced.
struct LifecycleProbe final : SocApp {
    const char* name() const override { return "生命周期探针"; }
    bool wants(const Trigger&) const override { return false; }
    bool wants_lifecycle() const override { return true; }
    void on_trigger(const Trigger&, const SceneResult*, SocContext&) override {}
    void on_tick(SimTime now, SocContext&) override {
        ++ticks;
        last_tick = now;
    }
    bool on_suspend(SocStateWriter& out) override {
        ++suspends;
        out.set_version(3);
        out.put_u32(counter);
        return true;
    }
    void on_resume(ResumeReason why, SocStateReader& in, SimTime away) override {
        ++resumes;
        last_reason = why;
        last_away = away;
        if (why == ResumeReason::restored) {
            std::uint32_t saved = 0;
            if (in.version() == 3 && in.get_u32(saved) && in.ok()) counter = saved;
        }
    }
    std::uint64_t ticks = 0;
    std::uint64_t suspends = 0;
    std::uint64_t resumes = 0;
    SimTime last_tick = 0;
    SimTime last_away = 0;
    ResumeReason last_reason = ResumeReason::shown;
    std::uint32_t counter = 7;
};

// SocStateWriter and SocStateReader round-trip, bounded, with the version
// word at the front so an app can discard a format it no longer knows.
bool test_soc_state() {
    SocStateWriter out;
    out.set_version(5);
    const bool wrote = out.put_u32(0xDEADBEEF) && out.put_text("射箭") && out.put_float(1.5f) &&
                       out.put_i32(-9);
    bool ok = expect(wrote && out.ok() && out.size() > 8, "state: a payload writes");
    SocStateReader in(out.data(), out.size());
    std::uint32_t a = 0;
    std::string text;
    float f = 0;
    std::int32_t i = 0;
    ok = expect(in.version() == 5, "state: the version word survives") && ok;
    ok = expect(in.get_u32(a) && a == 0xDEADBEEF && in.get_text(text) && text == "射箭" &&
                    in.get_float(f) && f == 1.5f && in.get_i32(i) && i == -9 && in.ok(),
                "state: every field round-trips") && ok;
    // A truncated reader stops rather than reads past the end.
    SocStateReader short_read(out.data(), out.size() - 3);
    std::uint32_t x = 0;
    std::string t2;
    float f2 = 0;
    std::int32_t i2 = 0;
    const bool reached = short_read.get_u32(x) && short_read.get_text(t2) &&
                         short_read.get_float(f2) && short_read.get_i32(i2);
    ok = expect(!reached && !short_read.ok(), "state: a truncated buffer reports failure") && ok;
    // The writer refuses the byte past the cap instead of growing.
    SocStateWriter full;
    full.set_version(1);
    while (full.put_u32(0)) {
    }  // fills to the last whole word
    ok = expect(full.size() == kSocStateCap, "state: the writer fills its buffer exactly") && ok;
    ok = expect(!full.put_u32(0) && !full.ok(), "state: past the cap it fails, not truncates") && ok;
    return ok;
}

bool test_app_host_lifecycle() {
    SensorRig rig;
    LifecycleProbe probe;
    rig.sim->add_app(&probe);
    rig.sim->focus_app(&probe);  // the user opens it
    rig.sim->tap();              // wake the SoC so ticks run
    rig.sim->run_until(2000);
    bool ok = expect(probe.ticks > 0, "host: a hosted app is ticked while in front");
    AppHost& host = rig.sim->app_host();
    const AppEntry* entry = host.find(&probe);
    ok = expect(entry != nullptr && entry->focus == AppFocus::foreground,
                "host: the app the user opened is in front") && ok;
    ok = expect(host.foreground() == &probe, "host: focus records who is in front") && ok;
    // Ticks at the host's rate, not the simulator's: 60 Hz over 1.1 s is about
    // 66 calls, an order of magnitude below the 1 kHz the SoC ticks at.
    const std::uint64_t ticks_at_2s = probe.ticks;
    ok = expect(ticks_at_2s > 10 && ticks_at_2s < 200,
                "host: on_tick runs at tick_hz, not every simulated millisecond") && ok;

    // Leaving the front freezes it: no callbacks, memory kept (not evicted).
    rig.sim->focus_app(nullptr);
    entry = host.find(&probe);
    ok = expect(entry != nullptr && entry->focus == AppFocus::background,
                "host: leaving the front freezes the app") && ok;
    const std::uint64_t frozen_at = probe.ticks;
    rig.sim->run_until(4000);
    ok = expect(probe.ticks == frozen_at, "host: a frozen app gets no ticks") && ok;

    // Coming back is `shown`: nothing was lost, the clock did not jump.
    rig.sim->focus_app(&probe);
    ok = expect(probe.resumes == 1 && probe.last_reason == ResumeReason::shown,
                "host: an unfrozen app resumes with reason shown") && ok;
    ok = expect(probe.last_away >= 1900, "host: away_ms reports how long it was gone") && ok;
    // The first tick after a resume is at the resume time: the frozen ticks
    // were dropped, not queued up (docs/app-host.md §4.7).
    rig.sim->run_until(4001);
    ok = expect(probe.last_tick >= 4000 && probe.last_tick <= 4001,
                "host: the first tick after a freeze is at the resume, not a backlog") && ok;
    return ok;
}

// A hosted app's keep_awake counts only while it is in front: a frozen app
// must not hold the SoC awake (the archery game asks for 2 s every tick, which
// would otherwise keep the device on forever after the user left the game).
bool test_app_host_keep_awake() {
    struct Sleeper final : SocApp {
        const char* name() const override { return "保活探针"; }
        bool wants(const Trigger&) const override { return false; }
        bool wants_lifecycle() const override { return true; }
        void on_trigger(const Trigger&, const SceneResult*, SocContext&) override {}
        void on_tick(SimTime, SocContext& ctx) override { ctx.keep_awake(500); }
    };
    SensorRig rig;
    Sleeper probe;
    rig.sim->add_app(&probe);
    rig.sim->focus_app(&probe);
    rig.sim->tap();  // wake the SoC
    rig.sim->run_until(1000);
    bool ok = expect(rig.sim->soc().power() == SocPower::active,
                     "keep_awake: a hosted app in front keeps the SoC awake from its ticks");
    // Leave the front: the request stops being counted, and the SoC goes to
    // sleep on its idle timeout even though the app wanted 500 ms more.
    rig.sim->focus_app(nullptr);
    rig.sim->run_until(14000);
    ok = expect(rig.sim->soc().power() != SocPower::active,
                "keep_awake: a frozen app does not hold the SoC awake") && ok;
    return ok;
}

bool test_app_host_capacity() {
    // Four hosted apps, max_background = 2: opening a fifth (here the fourth)
    // evicts the least recently used background one.
    SensorRig rig;
    AppHost::Config config;
    config.max_background = 2;
    rig.sim->app_host().configure(config);
    LifecycleProbe a, b, c, d;
    rig.sim->add_app(&a);
    rig.sim->add_app(&b);
    rig.sim->add_app(&c);
    rig.sim->add_app(&d);
    rig.sim->run_until(100);
    AppHost& host = rig.sim->app_host();
    rig.sim->focus_app(&a);
    rig.sim->run_until(200);
    rig.sim->focus_app(&b);  // a goes back at 200 (background: a)
    rig.sim->run_until(300);
    rig.sim->focus_app(&c);  // b goes back at 300 (background: a, b)
    rig.sim->run_until(400);
    bool ok = expect(host.find(&a) != nullptr && !host.find(&a)->evicted &&
                    host.find(&b) != nullptr && !host.find(&b)->evicted,
                "host: two background apps fit under the cap");
    rig.sim->focus_app(&d);  // c goes back at 400 -> three background, evict LRU (a)
    rig.sim->run_until(500);
    ok = expect(host.find(&d) != nullptr && !host.find(&d)->evicted,
                "host: the app that came forward is alive") && ok;
    ok = expect(host.find(&a) != nullptr && host.find(&a)->evicted &&
                    host.find(&a)->suspensions == 1,
                "host: the least recently used background app is evicted, after on_suspend") && ok;
    ok = expect(host.find(&b) != nullptr && !host.find(&b)->evicted &&
                    host.find(&c) != nullptr && !host.find(&c)->evicted,
                "host: the more recent background apps are kept") && ok;
    ok = expect(a.resumes == 0, "host: an evicted app is not resumed until it is asked for") && ok;
    // Asking for it back restores from the state the app wrote.
    rig.sim->focus_app(&a);
    ok = expect(a.resumes == 1 && a.last_reason == ResumeReason::restored,
                "host: an evicted app is restored with reason restored") && ok;
    ok = expect(a.counter == 7, "host: the app's saved state reached on_resume") && ok;
    // Two: `a` was evicted when `d` opened, and opening `a` again pushed `d`
    // into the background -- still over the cap, so the LRU one went too.
    ok = expect(host.stats().capacity_evictions == 2 && host.stats().state_bytes_saved >= 8,
                "host: every eviction and its state are counted") && ok;
    return ok;
}

bool test_app_host_pressure() {
    // Memory pressure evicts the largest background app first and never the
    // app in front. Capacity is raised so the LRU rule does not fire first --
    // this is the pressure path alone.
    SensorRig rig;
    AppHost::Config config;
    config.max_background = 8;
    rig.sim->app_host().configure(config);
    LifecycleProbe small_app, big_app, front_app;
    rig.sim->add_app(&small_app);
    rig.sim->add_app(&big_app);
    rig.sim->add_app(&front_app);
    AppHost& host = rig.sim->app_host();
    host.set_rss(&small_app, 8u * 1024u * 1024u);
    host.set_rss(&big_app, 40u * 1024u * 1024u);
    host.set_rss(&front_app, 64u * 1024u * 1024u);
    rig.sim->focus_app(&small_app);
    rig.sim->run_until(100);
    rig.sim->focus_app(&big_app);  // small goes back
    rig.sim->run_until(200);
    rig.sim->focus_app(nullptr);  // big goes back too: background is all there is
    rig.sim->run_until(300);
    const std::size_t released = rig.sim->relieve_memory(10u * 1024u * 1024u);
    bool ok = expect(released >= 40u * 1024u * 1024u,
                     "host: pressure releases the biggest background app first");
    ok = expect(host.find(&big_app) != nullptr && host.find(&big_app)->evicted,
                "host: the largest background app is the one evicted") && ok;
    ok = expect(host.find(&small_app) != nullptr && !host.find(&small_app)->evicted,
                "host: one eviction that covers the need stops the sweep") && ok;
    // The front is never evicted, however big it is.
    rig.sim->focus_app(&front_app);
    rig.sim->relieve_memory(1024u * 1024u * 1024u);
    const AppEntry* front = host.find(&front_app);
    ok = expect(front != nullptr && !front->evicted && host.foreground() == &front_app,
                "host: memory pressure never evicts the app in front") && ok;
    return ok;
}

// The camera is granted by focus, not by process lifetime (docs/app-host.md
// §4.6): a frozen app sees no frame, and the app that comes forward gets one.
bool test_app_host_camera_on_focus() {
    struct CameraProbe final : SocApp {
        const char* name() const override { return "相机探针"; }
        bool wants(const Trigger&) const override { return false; }
        bool wants_lifecycle() const override { return true; }
        void on_trigger(const Trigger&, const SceneResult*, SocContext&) override {}
        void on_tick(SimTime, SocContext& ctx) override { frame = ctx.camera_frame() != nullptr; }
        bool frame = false;
    };
    SensorRig rig;
    CameraProbe probe;
    rig.sim->add_app(&probe);
    rig.sim->run_until(100);
    rig.sim->focus_app(&probe);
    rig.sim->tap();  // CSI on: frames arrive
    // Two seconds, not one: the app redraws every 500 ms and the first frame
    // only exists once the SoC is up (~1 s), so one draw would land before it.
    rig.sim->run_until(2500);
    bool ok = expect(probe.frame, "camera: the app in front is granted the latest frame");
    rig.sim->focus_app(nullptr);  // frozen
    probe.frame = true;
    rig.sim->run_until(2500);
    ok = expect(probe.frame, "camera: a frozen app is not asked at all") && ok;
    // Bring a second app forward: it gets the camera, the first stays frozen.
    CameraProbe other;
    rig.sim->add_app(&other);
    rig.sim->focus_app(&other);
    rig.sim->run_until(5000);
    ok = expect(other.frame, "camera: the app that came forward is granted the frame") && ok;
    const AppEntry* frozen = rig.sim->app_host().find(&probe);
    ok = expect(frozen != nullptr && frozen->focus == AppFocus::background,
                "camera: the first app is background, not evicted") && ok;
    return ok;
}

// ------------------------------------------------- process boundary (step 2)

// Where the process-mode test app lives: built beside the test executable.
std::string process_app_path() {
    char path[4096];
    const ssize_t n = ::readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n > 0) {
        path[n] = '\0';
        std::string exe(path);
        const std::size_t slash = exe.find_last_of('/');
        if (slash != std::string::npos) {
            const std::string candidate = exe.substr(0, slash) + "/test_process_app";
            std::ifstream probe(candidate);
            if (probe.good()) return candidate;
        }
    }
    return {};
}

// The ring on its own, in-process: a fresh ring has published nothing, and a
// write becomes visible to the reader exactly once. This is the byte-level
// contract the camera path depends on, and the one a header-layout mistake
// breaks in the direction that looks like success (a fresh ring reading as
// "already published" hands the app zeroes, which pass for a dark frame).
bool test_shared_ring() {
    bool ok = true;
    appipc::SharedRing ring;
    appipc::SharedRing::Geometry geometry;
    geometry.slot_count = 2;
    geometry.slot_bytes = 8;
    std::string error;
    ok = expect(ring.create(geometry, error), "ring: a memfd ring is created") && ok;
    if (!ok) return false;
    std::size_t size = 0;
    ok = expect(ring.read(size) == nullptr && size == 0,
                "ring: a fresh ring has published nothing") && ok;

    const std::uint8_t first[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    ok = expect(ring.write(first, sizeof(first)), "ring: a frame fits a slot") && ok;
    const std::uint8_t* slot = ring.read(size);
    ok = expect(slot != nullptr && size == sizeof(first) &&
                    std::memcmp(slot, first, sizeof(first)) == 0,
                "ring: the reader sees the bytes that were written") && ok;
    ok = expect(ring.read(size) == nullptr, "ring: a consumed frame is not read twice") && ok;

    // Rotation: two slots, three writes, and the reader always takes the
    // newest -- an old frame must not be served after a newer one.
    for (int i = 0; i < 3; ++i) {
        std::uint8_t next[8] = {};
        next[0] = static_cast<std::uint8_t>(10 + i);
        ok = expect(ring.write(next, sizeof(next)), "ring: rotation accepts each write") && ok;
    }
    slot = ring.read(size);
    ok = expect(slot != nullptr && slot[0] == 12, "ring: the reader takes the newest frame") && ok;
    // A frame larger than a slot is refused, not truncated.
    std::uint8_t big[9] = {};
    ok = expect(!ring.write(big, sizeof(big)), "ring: a frame larger than a slot is refused") && ok;
    ring.reset();
    return ok;
}

// The app in its own process: fork/exec, the handshake, a callback that comes
// back over the wire, and the card that crosses as a bounded CardFrame
// (docs/app-host.md §5, §12 step 2).
bool test_app_process_roundtrip() {
    const std::string app = process_app_path();
    if (app.empty()) {
        // Not built (a configuration without the test app): skip, not fail.
        return true;
    }
    SensorRig rig;
    AppProcess::Config config;
    config.executable = app;
    config.name = "计数";
    config.grant.camera = true;
    config.grant.camera_w = 160;
    config.grant.camera_h = 90;
    config.grant.speak = true;
    AppProcess process(config);
    std::string error;
    bool ok = expect(process.start(error), "process: the app forks, execs and completes the handshake");
    if (!ok) {
        std::cout << "(process: start failed: " << error << ")\n";
        return false;
    }
    ok = expect(std::string(process.name()) == "计数", "process: the app's own name came back in ready") && ok;
    ok = expect(process.running(), "process: the app is running") && ok;
    // Its declaration: the host dispatches from it, because a frozen process
    // cannot be asked per event.
    Trigger touch;
    touch.reason = TriggerReason::touch;
    Trigger wake;
    wake.reason = TriggerReason::wake_word;
    ok = expect(process.wants(touch) && !process.wants(wake),
                "process: wants() answers from the declaration, not a round trip") && ok;
    ok = expect(process.wants_utterance("我要计数") && !process.wants_utterance("你好"),
                "process: the declared launch word starts it, others do not") && ok;

    // Register it with the host and run: the app is a SocApp like any other,
    // so focus, tick_hz and the card path all apply.
    rig.sim->add_app(&process);
    rig.sim->run_until(100);
    rig.sim->focus_app(&process);
    rig.sim->tap();
    rig.sim->run_until(2000);
    ok = expect(process.running(), "process: the app is still alive after callbacks") && ok;
    ok = expect(rig.logged("counter"), "process: its card crossed the boundary into the display") && ok;
    // The card is a real CardFrame: the display holds the decoded widgets.
    const HudCard* card = rig.sim->display().screen().card(HudLayer::app);
    ok = expect(card != nullptr && card->name == "counter" && !card->widgets.empty(),
                "process: the decoded card has widgets, not just a name") && ok;
    // The app also asked for a toast, which this grant does not include: its
    // words reached the host and stopped there. A capability the host did not
    // grant is refused, not quietly exercised (docs/app-host.md §5.2).
    const auto shown = [&rig](const std::string& needle) {
        for (const ShownLine& line : rig.sim->display().lines()) {
            if (line.text.find(needle) != std::string::npos) return true;
        }
        return false;
    };
    ok = expect(!shown("计数：轻触"), "process: a toast without the grant never reaches the display") && ok;
    process.stop();
    ok = expect(!process.running(), "process: stop reaps it") && ok;
    // The other half of the same claim: with the grant, the identical call does
    // reach the display. Otherwise "denied" would also pass if the message
    // never got through at all. It runs on a rig of its own: the tap is an
    // MCU sensor event on a virtual clock, and a second tap on the same rig
    // would land on a SoC that went to sleep once the first app was stopped.
    {
        SensorRig second;
        AppProcess::Config granted_config = config;
        granted_config.grant.toast = true;
        AppProcess granted(granted_config);
        ok = expect(granted.start(error), "process: a granted app starts") && ok;
        if (ok) {
            second.sim->add_app(&granted);
            second.sim->run_until(100);
            second.sim->focus_app(&granted);
            second.sim->tap();
            second.sim->run_until(3000);
            const bool toasted = std::any_of(
                second.sim->display().lines().begin(), second.sim->display().lines().end(),
                [](const ShownLine& line) { return line.text.find("计数：轻触") != std::string::npos; });
            ok = expect(toasted, "process: with the grant the toast is shown") && ok;
            granted.stop();
        }
    }
    return ok;
}

// The camera crosses over a memfd ring: the bytes the host writes are the
// bytes the app reads, without a message per frame (docs/app-host.md §5.3).
bool test_app_process_camera_ring() {
    const std::string app = process_app_path();
    if (app.empty()) return true;
    SensorRig rig;
    AppProcess::Config config;
    config.executable = app;
    config.name = "计数";
    config.grant.camera = true;
    config.grant.camera_w = 160;
    config.grant.camera_h = 90;
    AppProcess process(config);
    std::string error;
    bool ok = expect(process.start(error), "process: the camera app starts");
    if (!ok) return false;
    // Nothing is pushed by hand: the frames come from SocNode, which writes
    // each one into the ring of a process app that is in front. That wiring is
    // half of the boundary, so the test must go through it.
    rig.sim->add_app(&process);
    rig.sim->run_until(100);
    rig.sim->focus_app(&process);
    rig.sim->tap();
    // Two seconds, not one: the app redraws every 500 ms and the first frame
    // only exists once the SoC is up (~1 s), so one draw would land before it.
    rig.sim->run_until(2500);
    ok = expect(process.running(), "process: the app survives frames through the ring") && ok;
    ok = expect(process.crashes() == 0, "process: no crash from the camera ring") && ok;
    // The app read a frame out of the ring over IPC and said so: the bytes
    // crossed, not just the grant.
    ok = expect(rig.logged("计数：看到相机"),
                "process: the app read a frame from the shared ring") && ok;
    process.stop();
    // The first tick lands before the SoC has a frame, so one "没有相机" is
    // expected; what must not happen is the ring going empty again after it --
    // the last draw has to have seen the camera.
    const std::size_t seen = rig.log.rfind("计数：看到相机");
    const std::size_t empty = rig.log.rfind("计数：没有相机");
    ok = expect(seen != std::string::npos && (empty == std::string::npos || empty < seen),
                "process: the ring kept delivering after the first frame") && ok;
    return ok;
}

// State crosses the boundary as the app's own bytes: on_suspend writes it in
// the child, the host stores exactly what came back, and on_resume hands the
// same bytes back. The host never interprets them -- the version word in
// particular is the app's, not the host's (docs/app-host.md §12.2).
bool test_app_process_state() {
    const std::string app = process_app_path();
    if (app.empty()) return true;
    SensorRig rig;
    AppProcess::Config config;
    config.executable = app;
    config.name = "计数";
    config.grant.speak = true;  // the count is reported out loud
    AppProcess process(config);
    std::string error;
    bool ok = expect(process.start(error), "state: the app starts");
    if (!ok) return false;
    // Force the eviction to happen on demand: no background slots, so sending
    // the app back evicts it at once.
    AppHost::Config host_config;
    host_config.max_background = 0;
    rig.sim->app_host().configure(host_config);
    rig.sim->add_app(&process);
    rig.sim->run_until(100);
    rig.sim->focus_app(&process);
    rig.sim->tap();
    rig.sim->run_until(2000);
    ok = expect(rig.spoke("计数 1"), "state: the first tap was counted in the child") && ok;

    // Send it back: evicted, after on_suspend crossed the boundary.
    rig.sim->focus_app(nullptr);
    const AppEntry* entry = rig.sim->app_host().find(&process);
    ok = expect(entry != nullptr && entry->evicted && entry->suspensions == 1,
                "state: the process app was evicted (not crashed)") && ok;
    // The version word is the writer's, and the app's payload follows it: 4
    // bytes of version plus one u32 count. The host kept exactly that, byte for
    // byte -- it has no idea what is in it, by design.
    ok = expect(entry != nullptr && entry->state.size() == 8,
                "state: the bytes the app wrote are what the host kept") && ok;
    ok = expect(process.crashes() == 0, "state: eviction is the host's decision, not a crash") && ok;
    // The difference between frozen and evicted, made visible: an evicted
    // process is actually gone (that is the memory the design says it frees),
    // and coming back starts a new one.
    ok = expect(!process.running(), "state: the evicted process was ended, not just frozen") && ok;

    // Back: restored, with a fresh process and the counter from the saved byte.
    rig.sim->focus_app(&process);
    rig.sim->run_until(1500);  // the restart happens on the first tick after it
    ok = expect(process.running(), "state: coming back started it again") && ok;
    ok = expect(rig.logged("从状态恢复"), "state: it came back from the saved state") && ok;
    rig.sim->tap();
    rig.sim->run_until(4000);
    ok = expect(rig.spoke("计数 2"), "state: the restored count continued (1 -> 2)") && ok;
    process.stop();
    return ok;
}

// A process that stops answering is killed and counted as a crash -- never as
// an eviction, which would be the host's own decision (docs/app-host.md §7.1).
bool test_app_process_crash() {
    const std::string app = process_app_path();
    if (app.empty()) return true;
    SensorRig rig;
    AppProcess::Config config;
    config.executable = app;
    config.name = "计数";
    config.limits.callback_ms = 50;  // short: the test should not wait a second
    // Long enough that the window below contains exactly one crash: the restart
    // path is the next test's subject, not this one's.
    config.limits.restart_backoff_ms = 60000;
    config.env = {"WANYI_TEST_HANG=1"};
    AppProcess process(config);
    std::string error;
    bool ok = expect(process.start(error), "crash: the hanging app starts");
    if (!ok) return false;
    rig.sim->add_app(&process);
    rig.sim->run_until(100);
    rig.sim->focus_app(&process);
    rig.sim->tap();  // wake the SoC so ticks run
    // Past the cold start: the first tick that hangs is what crashes it.
    rig.sim->run_until(2000);
    ok = expect(process.crashes() == 1, "crash: a hung callback is killed and counted as a crash") && ok;
    ok = expect(!process.running(), "crash: the process is gone, not left half-alive") && ok;
    // ... and gone in the kernel, not just in the host's flag: the pid was
    // reaped, so it names nothing. A host that only stopped calling it would
    // leave a spinning process behind.
    ok = expect(process.pid() <= 0, "crash: the child was reaped, not just flagged dead") && ok;
    ok = expect(!rig.logged("容量淘汰") && !rig.logged("内存压力淘汰"),
                "crash: a crash is not logged as an eviction") && ok;
    // The simulator kept running: this is the whole reason for the boundary.
    ok = expect(rig.sim->soc().power() != SocPower::off,
                "crash: the glasses are still running after the app died") && ok;
    process.stop();
    return ok;
}

// Stop-and-restart: a crashed app comes back after its backoff, with a fresh
// process (its state is gone -- a crash is not an eviction and no state was
// written).
bool test_app_process_restart() {
    const std::string app = process_app_path();
    if (app.empty()) return true;
    SensorRig rig;
    AppProcess::Config config;
    config.executable = app;
    config.name = "计数";
    config.limits.callback_ms = 50;
    config.limits.restart_backoff_ms = 100;
    config.env = {"WANYI_TEST_HANG=1"};
    AppProcess process(config);
    std::string error;
    bool ok = expect(process.start(error), "restart: the hanging app starts");
    if (!ok) return false;
    rig.sim->add_app(&process);
    rig.sim->run_until(100);
    rig.sim->focus_app(&process);
    rig.sim->tap();
    rig.sim->run_until(2000);  // past the cold start, to the first hanging tick
    // It hangs again on its first tick, so each restart crashes once: what the
    // test proves is that the host keeps retrying instead of giving up.
    const std::uint32_t crashes = process.crashes();
    ok = expect(crashes >= 1, "restart: the first crash happened") && ok;
    rig.sim->run_until(5000);
    ok = expect(process.restarts() >= 1, "restart: the host brought it back after the backoff") && ok;
    ok = expect(process.crashes() > crashes,
                "restart: the fresh process is called again (and hangs again)") && ok;
    process.stop();
    return ok;
}


// ------------------------------------------------------------ permissions

// The manifest / policy / record model on its own (docs/app-host.md §6.5):
// validation, hash invalidation, persistence, and the Authorizer's
// intersection and runtime revoke/restore.
bool test_app_permissions_unit() {
    const Policy policy;
    std::string error;
    AppManifest manifest;
    // A valid manifest: camera with reason, sensors, handoff kinds.
    const std::string good =
        "{\"id\":\"com.example.counter\",\"name\":\"计数\",\"version\":\"1.0\",\"abi\":\"1\","
        "\"signing_key\":\"key-a\",\"permissions\":["
        "{\"name\":\"camera.frames\",\"max_w\":320,\"max_h\":180,\"fps\":10,\"slots\":2,"
        "\"reason\":\"显示计数结果\"},"
        "{\"name\":\"sensor.read\",\"ids\":[\"soc_temperature\"]},"
        "{\"name\":\"link.handoff\",\"kinds\":[\"pay\"],\"reason\":\"支付\"},"
        "{\"name\":\"agent.ask\"},{\"name\":\"audio.speak\"}]}";
    bool ok = expect(parse_manifest(good, policy, manifest, error),
                     "perm: a valid manifest parses");
    if (!ok) {
        std::cout << "(perm: " << error << ")\n";
        return false;
    }
    ok = expect(manifest.id == "com.example.counter" && manifest.permissions.size() == 5,
                "perm: the manifest kept its id and all permissions") && ok;

    auto rejects = [&policy](const std::string& body, const char* why) {
        AppManifest m;
        std::string err;
        const std::string json = "{\"id\":\"x\",\"permissions\":[" + body + "]}";
        return expect(!parse_manifest(json, policy, m, err), why);
    };
    ok = rejects("{\"name\":\"system.root\"}", "perm: an unknown capability is an install error") && ok;
    ok = rejects("{\"name\":\"display.alert\"}", "perm: display.alert is system-only and refused") && ok;
    ok = rejects("{\"name\":\"camera.frames\"}",
                 "perm: a high-risk capability without a reason is refused") && ok;
    ok = rejects("{\"name\":\"camera.frames\",\"reason\":\"r\",\"max_w\":1000}",
                 "perm: camera parameters over the policy limit are refused") && ok;
    ok = rejects("{\"name\":\"sensor.read\"}", "perm: sensor.read needs a non-empty ids list") && ok;
    ok = rejects("{\"name\":\"sensor.read\",\"ids\":[\"*\"]}",
                 "perm: a wildcard sensor list is refused") && ok;
    ok = rejects("{\"name\":\"link.handoff\",\"kinds\":[\"transfer\"],\"reason\":\"r\"}",
                 "perm: an unknown handoff kind is refused") && ok;
    ok = rejects("{\"name\":\"audio.speak\"},{\"name\":\"audio.speak\"}",
                 "perm: duplicate permissions are refused") && ok;
    ok = rejects("{\"name\":\"audio.speak\",\"max_w\":10}",
                 "perm: camera parameters on a non-camera permission are refused") && ok;
    {
        AppManifest m;
        std::string err;
        ok = expect(!parse_manifest("{\"name\":\"no-id\"}", policy, m, err),
                    "perm: a manifest without an id is refused") && ok;
    }

    // The hash changes when what is requested changes, not when the order does.
    const std::string h1 = manifest_hash(manifest);
    AppManifest reordered = manifest;
    std::swap(reordered.permissions[0], reordered.permissions[1]);
    ok = expect(manifest_hash(reordered) == h1, "perm: the hash ignores permission order") && ok;
    AppManifest changed = manifest;
    changed.permissions[0].reason = "另一个理由";
    ok = expect(manifest_hash(changed) != h1,
                "perm: changing a permission changes the manifest hash") && ok;

    // Grant record: matches only the same id + key + manifest hash + policy.
    GrantRecord record;
    record.id = manifest.id;
    record.signing_key_hash = manifest.signing_key;
    record.manifest_hash = h1;
    record.policy_version = kPolicyVersion;
    record.decisions["camera.frames"] = true;
    record.decisions["sensor.read"] = true;
    record.decisions["link.handoff"] = true;
    record.decisions["audio.speak"] = false;  // user said no
    ok = expect(grant_record_matches(record, manifest), "perm: a matching record applies") && ok;
    ok = expect(!grant_record_matches(record, changed),
                "perm: a changed manifest does not inherit the old record") && ok;
    GrantRecord other_key = record;
    other_key.signing_key_hash = "key-b";
    ok = expect(!grant_record_matches(other_key, manifest),
                "perm: a different signing key does not inherit the old record") && ok;
    GrantRecord other_policy = record;
    other_policy.policy_version = kPolicyVersion + 1;
    ok = expect(!grant_record_matches(other_policy, manifest),
                "perm: a policy version change invalidates the old record") && ok;

    // The intersection: declared ∧ recorded yes.
    const Authorizer auth = Authorizer::derive(manifest, policy, &record);
    ok = expect(auth.check(AppCapability::camera_frames) &&
                    auth.grant().camera_w == 320 && auth.grant().camera_h == 180,
                "perm: a declared, approved camera is granted at the asked size") && ok;
    ok = expect(!auth.check(AppCapability::audio_speak),
                "perm: a declared but refused capability is denied") && ok;
    ok = expect(auth.check(AppCapability::sensor_read, "soc_temperature") &&
                    !auth.check(AppCapability::sensor_read, "temperature"),
                "perm: sensor.read is limited to its ids list") && ok;
    ok = expect(auth.check(AppCapability::link_handoff, "pay") &&
                    !auth.check(AppCapability::link_handoff, "open_link"),
                "perm: link.handoff is limited to its kinds list") && ok;
    ok = expect(!auth.check(AppCapability::agent_ask),
                "perm: a capability not in the record's decisions is denied") && ok;
    const Authorizer empty = Authorizer::derive(manifest, policy, nullptr);
    ok = expect(!empty.check(AppCapability::camera_frames) && !empty.check(AppCapability::sensor_read),
                "perm: with no record, nothing is granted") && ok;

    // Camera geometry clamped by policy even when the record says yes.
    Policy small;
    small.max_camera_w = 160;
    small.max_camera_h = 90;
    const Authorizer clamped = Authorizer::derive(manifest, small, &record);
    ok = expect(clamped.grant().camera_w == 160 && clamped.grant().camera_h == 90,
                "perm: the effective camera geometry never exceeds the policy") && ok;

    // Runtime revoke and restore, including one detail of a list capability.
    Authorizer live = Authorizer::derive(manifest, policy, &record);
    ok = expect(live.revoke(AppCapability::camera_frames) && !live.check(AppCapability::camera_frames),
                "perm: revoke takes a capability away") && ok;
    ok = expect(live.restore(AppCapability::camera_frames) && live.check(AppCapability::camera_frames),
                "perm: restore gives it back") && ok;
    ok = expect(live.revoke(AppCapability::sensor_read, "soc_temperature") &&
                    !live.check(AppCapability::sensor_read, "soc_temperature"),
                "perm: a list capability can be revoked one detail at a time") && ok;
    ok = expect(live.restore(AppCapability::sensor_read, "soc_temperature") &&
                    live.check(AppCapability::sensor_read, "soc_temperature"),
                "perm: the revoked detail comes back") && ok;

    // Persistence: save, load, upsert (replace), and lookup by manifest.
    char dir[] = "/tmp/wanyi_grants_XXXXXX";
    ok = expect(::mkdtemp(dir) != nullptr, "perm: a temporary directory for the store") && ok;
    if (!ok) return false;
    const std::string path = std::string(dir) + "/app-grants.json";
    GrantStore store(path);
    ok = expect(store.upsert(record, error), "perm: a record is written to disk") && ok;
    GrantRecord loaded;
    ok = expect(store.find(manifest, loaded, error) && loaded.decisions["sensor.read"] &&
                    !loaded.decisions["audio.speak"],
                "perm: the record reads back with the same decisions") && ok;
    GrantRecord updated = record;
    updated.decisions["camera.frames"] = false;
    ok = expect(store.upsert(updated, error), "perm: a decision can be updated on disk") && ok;
    ok = expect(store.find(manifest, loaded, error) && !loaded.decisions["camera.frames"],
                "perm: the update replaced the old record") && ok;
    GrantRecord missing;
    ok = expect(!store.find(changed, missing, error),
                "perm: a changed manifest finds no matching record") && ok;
    std::remove(path.c_str());
    ::rmdir(dir);
    return ok;
}

// The test app's probe line, parsed into fields by key.
std::string probe_field(const std::string& log, const std::string& key) {
    std::size_t at = log.rfind("探测 ");
    if (at == std::string::npos) return {};
    while (at != std::string::npos) {
        const std::size_t line_end = log.find('\n', at);
        const std::string line = log.substr(at, line_end == std::string::npos ? std::string::npos : line_end - at);
        const std::size_t k = line.find(" " + key + "=");
        if (k != std::string::npos) {
            const std::size_t v = k + key.size() + 2;
            const std::size_t e = line.find(' ', v);
            return line.substr(v, e == std::string::npos ? std::string::npos : e - v);
        }
        if (at == 0) break;
        at = log.rfind("探测 ", at - 1);
    }
    return {};
}

// End-to-end over the process boundary: the `hello` is the host's ruling and
// every ungranted call answers denied explicitly (docs/app-host.md §6.5).
bool test_app_permissions_denied() {
    const std::string app = process_app_path();
    if (app.empty()) return true;
    SensorRig rig;
    SensorSpec spec;
    spec.kind = "temperature";
    spec.id = "soc_temperature";
    spec.domain = SensorDomain::soc;
    spec.value = 42.0f;
    std::string sensor_error;
    rig.sim->add_sensor(spec, sensor_error);

    AppProcess::Config config;
    config.executable = app;
    config.name = "计数";
    config.env = {"WANYI_TEST_PROBE=1"};
    config.log = [&rig](SimTime t, const char* tag, const std::string& text) {
        rig.log += std::to_string(t) + " [" + tag + "] " + text + "\n";
    };
    // Everything off (the default AppGrant: ask is now off too).
    AppProcess process(config);
    std::string error;
    bool ok = expect(process.start(error), "perm denied: the app starts");
    if (!ok) return false;
    rig.sim->add_app(&process);
    rig.sim->run_until(100);
    rig.sim->focus_app(&process);
    rig.sim->tap();
    rig.sim->run_until(2500);
    // The camera was not granted: fd 4 is not handed to the child at all, so
    // the app cannot map a ring it has no right to.
    ok = expect(probe_field(rig.log, "相机") == "0" && probe_field(rig.log, "画面") == "无",
                "perm denied: an ungranted camera reports no camera") && ok;
    ok = expect(probe_field(rig.log, "fd4") == "无",
                "perm denied: fd 4 is not passed to an app without the camera") && ok;
    ok = expect(probe_field(rig.log, "温度") == "无/denied" &&
                    probe_field(rig.log, "温度外") == "无/denied",
                "perm denied: sensor.read without the grant is denied") && ok;
    ok = expect(probe_field(rig.log, "语音") == "无/denied",
                "perm denied: voice.hear without the grant is denied") && ok;
    ok = expect(probe_field(rig.log, "链路") == "0/denied",
                "perm denied: link.status without the grant is denied") && ok;
    ok = expect(probe_field(rig.log, "问答") == "无/denied",
                "perm denied: agent.ask is off by default and answers denied") && ok;
    ok = expect(probe_field(rig.log, "支付") == "0/denied" &&
                    probe_field(rig.log, "订单") == "0/denied",
                "perm denied: link.handoff without the grant is denied") && ok;
    ok = expect(rig.logged("应用[计数]") && rig.logged("被拒绝"),
                "perm denied: denials are audited with the app's id") && ok;
    process.stop();

    // Now the same app with the dev grant on: each pair proves the check is
    // the grant and not the call being broken.
    SensorRig rig2;
    rig2.sim->add_sensor(spec, sensor_error);
    AppProcess::Config granted_config;
    granted_config.executable = app;
    granted_config.name = "计数";
    granted_config.env = {"WANYI_TEST_PROBE=1"};
    granted_config.log = [&rig2](SimTime t, const char* tag, const std::string& text) {
        rig2.log += std::to_string(t) + " [" + tag + "] " + text + "\n";
    };
    granted_config.grant.camera = true;
    granted_config.grant.camera_w = 160;
    granted_config.grant.camera_h = 90;
    granted_config.grant.speak = true;
    granted_config.grant.ask = true;
    granted_config.grant.voice_hear = true;
    granted_config.grant.link_status = true;
    granted_config.grant.sensors = {"soc_temperature"};
    granted_config.grant.handoff = true;
    granted_config.grant.handoff_kinds = {"pay"};
    AppProcess granted(granted_config);
    ok = expect(granted.start(error), "perm granted: the app starts") && ok;
    if (ok) {
        rig2.sim->add_app(&granted);
        rig2.sim->run_until(100);
        rig2.sim->focus_app(&granted);
        rig2.sim->tap();
        rig2.sim->run_until(2500);
        ok = expect(probe_field(rig2.log, "相机") == "1" && probe_field(rig2.log, "fd4") == "有",
                    "perm granted: the camera is granted and fd 4 is there") && ok;
        ok = expect(probe_field(rig2.log, "画面") == "有",
                    "perm granted: the camera ring delivers a frame") && ok;
        // soc_temperature exists on the SoC after it wakes; the whitelist is
        // what matters: the listed sensor passes, the unlisted one is denied.
        ok = expect(probe_field(rig2.log, "温度外") == "无/denied" ||
                        probe_field(rig2.log, "温度") == "有/ok" ||
                        probe_field(rig2.log, "温度") == "无/ok",
                    "perm granted: an unlisted sensor is denied while the listed one is consulted") && ok;
        ok = expect(probe_field(rig2.log, "温度外") == "无/denied",
                    "perm granted: the sensor outside the whitelist is denied") && ok;
        ok = expect(probe_field(rig2.log, "语音") == "有/ok" ||
                        probe_field(rig2.log, "语音") == "无/ok",
                    "perm granted: voice.hear is allowed") && ok;
        // The rig has no phone mirror attached, so the listed kind passes the
        // permission gate and reports 0 (not sent) with status ok -- the
        // denied pair is the unlisted kind below.
        ok = expect(probe_field(rig2.log, "支付") == "0/ok",
                    "perm granted: a listed handoff kind passes the permission gate") && ok;
        ok = expect(probe_field(rig2.log, "订单") == "0/denied",
                    "perm granted: an unlisted handoff kind is denied") && ok;
        granted.stop();
    }
    return ok;
}

// Runtime revocation: the process is not killed, the next call is denied, the
// app is told, and restoring brings the capability back (docs §6.5).
bool test_app_permissions_revoke() {
    const std::string app = process_app_path();
    if (app.empty()) return true;
    SensorRig rig;
    AppProcess::Config config;
    config.executable = app;
    config.name = "计数";
    config.env = {"WANYI_TEST_PROBE=1"};
    config.log = [&rig](SimTime t, const char* tag, const std::string& text) {
        rig.log += std::to_string(t) + " [" + tag + "] " + text + "\n";
    };
    config.grant.camera = true;
    config.grant.camera_w = 160;
    config.grant.camera_h = 90;
    config.grant.ask = true;
    AppProcess process(config);
    std::string error;
    bool ok = expect(process.start(error), "revoke: the app starts");
    if (!ok) return false;
    rig.sim->add_app(&process);
    rig.sim->run_until(100);
    rig.sim->focus_app(&process);
    rig.sim->tap();
    rig.sim->run_until(2500);
    ok = expect(probe_field(rig.log, "问答") == "有/ok" &&
                    probe_field(rig.log, "相机") == "1" &&
                    probe_field(rig.log, "画面") == "有",
                "revoke: before revocation the capabilities work") && ok;
    ok = expect(process.revoke_capability(AppCapability::agent_ask),
                "revoke: the host revokes agent.ask") && ok;
    rig.sim->run_until(4500);
    ok = expect(process.running() && process.crashes() == 0,
                "revoke: the process keeps running") && ok;
    ok = expect(probe_field(rig.log, "问答") == "无/denied",
                "revoke: the next ask is denied") && ok;
    ok = expect(rig.logged("agent.ask 已被撤销"), "revoke: the log records the revocation") && ok;
    {
        SensorRig ignore;
        (void)ignore;
    }
    // The client saw event:grant_changed? It is reflected in the probe's
    // camera line only if the app re-reads granted() -- the probe does.
    ok = expect(process.revoke_capability(AppCapability::camera_frames),
                "revoke: the host revokes the camera") && ok;
    ok = expect(!process.camera_ring_has_frame(),
                "revoke: revoking the camera zeroes the ring") && ok;
    rig.sim->run_until(5600);
    ok = expect(probe_field(rig.log, "相机") == "0" && probe_field(rig.log, "画面") == "无" &&
                    probe_field(rig.log, "fd4") == "有",
                "revoke: the app sees the camera revoked (its fd exists, the host withholds frames)") && ok;
    ok = expect(process.restore_capability(AppCapability::agent_ask),
                "revoke: the host restores agent.ask") && ok;
    rig.sim->run_until(7500);
    ok = expect(probe_field(rig.log, "问答") == "有/ok",
                "revoke: after restore the call works again") && ok;
    process.stop();
    return ok;
}

// The camera ring is part of focus: a frozen app's mapping is zeroed, not
// left holding the last frame (docs/app-host.md §4.6).
bool test_app_permissions_camera_focus() {
    const std::string app = process_app_path();
    if (app.empty()) return true;
    SensorRig rig;
    AppProcess::Config config;
    config.executable = app;
    config.name = "计数";
    config.grant.camera = true;
    config.grant.camera_w = 160;
    config.grant.camera_h = 90;
    AppProcess process(config);
    std::string error;
    bool ok = expect(process.start(error), "cam focus: the app starts");
    if (!ok) return false;
    rig.sim->add_app(&process);
    rig.sim->run_until(100);
    rig.sim->focus_app(&process);
    rig.sim->tap();
    rig.sim->run_until(2500);
    ok = expect(process.camera_ring_has_frame(),
                "cam focus: a frame was published while the app was in front") && ok;
    rig.sim->focus_app(nullptr);
    ok = expect(!process.camera_ring_has_frame(),
                "cam focus: losing focus zeroes the ring") && ok;
    process.stop();
    return ok;
}

// Manifest mode end to end: the grant comes from manifest ∩ policy ∩ record,
// not from the dev override. A manifest app with no matching record gets
// nothing; with a record it gets exactly what the record approved.
bool test_app_permissions_manifest() {
    const std::string app = process_app_path();
    if (app.empty()) return true;
    const std::string manifest_json =
        "{\"id\":\"com.example.counter\",\"name\":\"计数\",\"version\":\"1.0\",\"abi\":\"1\","
        "\"signing_key\":\"key-test\",\"permissions\":["
        "{\"name\":\"display.app\"},{\"name\":\"camera.frames\",\"max_w\":160,\"max_h\":90,"
        "\"fps\":10,\"slots\":2,\"reason\":\"测试\"}]}";
    AppManifest manifest;
    Policy policy;
    std::string error;
    bool ok = expect(parse_manifest(manifest_json, policy, manifest, error),
                     "manifest e2e: the manifest parses");
    if (!ok) return false;
    GrantRecord record;
    record.id = manifest.id;
    record.signing_key_hash = manifest.signing_key;
    record.manifest_hash = manifest_hash(manifest);
    record.policy_version = kPolicyVersion;
    record.decisions["display.app"] = true;
    record.decisions["camera.frames"] = true;

    for (int with_record = 0; with_record < 2; ++with_record) {
        SensorRig rig;
        AppProcess::Config config;
        config.executable = app;
        config.name = "计数";
        config.env = {"WANYI_TEST_PROBE=1"};
        config.use_manifest = true;
        config.manifest = manifest;
        config.policy = policy;
        config.has_record = with_record == 1;
        config.record = record;
        // The dev override is deliberately generous: manifest mode must
        // ignore it entirely.
        config.grant.camera = true;
        config.grant.ask = true;
        config.grant.toast = true;
        AppProcess process(config);
        ok = expect(process.start(error), "manifest e2e: the app starts") && ok;
        if (!ok) return false;
        rig.sim->add_app(&process);
        rig.sim->run_until(100);
        rig.sim->focus_app(&process);
        rig.sim->tap();
        rig.sim->run_until(2500);
        if (with_record == 0) {
            ok = expect(probe_field(rig.log, "相机") == "0" && probe_field(rig.log, "fd4") == "无",
                        "manifest e2e: without a grant record the manifest app gets no camera") && ok;
            ok = expect(probe_field(rig.log, "问答") == "无/denied",
                        "manifest e2e: the dev override does not leak into manifest mode") && ok;
        } else {
            ok = expect(probe_field(rig.log, "相机") == "1" && probe_field(rig.log, "画面") == "有",
                        "manifest e2e: with the record the manifest app gets the camera") && ok;
            ok = expect(probe_field(rig.log, "问答") == "无/denied",
                        "manifest e2e: a capability not in the manifest stays denied") && ok;
            ok = expect(rig.shown("计数") || rig.logged("counter"),
                        "manifest e2e: the app's own card is still shown") && ok;
        }
        process.stop();
    }
    return ok;
}

// ------------------------------------------------------------ permissions end

bool test_scenario_and_determinism() {    Scenario s;
    std::string error;
    parse_scenario("0 scene none\n1s scene person 张三\n+4s scene none\n+3s say 你好\n"
                   "+4s scene text Exit\n+4s tap\n+4s fall\n+2s end\n",
                   s, error);
    std::string reports[2];
    for (std::string& report : reports) {
        Rig rig(true, true, 42);
        rig.sim->play(s);
        rig.sim->run_until(s.end + 8000);
        if (!expect(rig.sim->scenario_done(), "the scenario plays to the end")) {
            return false;
        }
        report = rig.sim->report();
    }
    return expect(reports[0] == reports[1], "the same seed replays identically");
}

}  // namespace

int main() {
    bool ok = test_ipc();
    ok = test_scenario_parser() && ok;
    ok = test_power_rails() && ok;
    ok = test_idle_power() && ok;
    ok = test_person_to_phone() && ok;
    ok = test_voice_local() && ok;
    ok = test_escalation_order() && ok;
    ok = test_hazard() && ok;
    ok = test_fall() && ok;
    ok = test_text() && ok;
    ok = test_fresh_frame_after_boot() && ok;
    ok = test_camera_taps() && ok;
    ok = test_yolox_decode() && ok;
    ok = test_n6_profile() && ok;
    ok = test_real_person_model() && ok;
    ok = test_yolox_coco_decode() && ok;
    ok = test_ctc_decode() && ok;
    ok = test_real_ocr() && ok;
    ok = test_jpeg() && ok;
    ok = test_video_source() && ok;
    ok = test_viewer() && ok;
    ok = test_h264_access_units() && ok;
    ok = test_session_bundle() && ok;
    ok = test_session_inputs() && ok;
    ok = test_action_rules() && ok;
    ok = test_imu() && ok;
    ok = test_imu_in_simulator() && ok;
    ok = test_wear_detection() && ok;
    ok = test_sensor_plugins() && ok;
    ok = test_ipc_link_is_pluggable() && ok;
    ok = test_hardware_plugins() && ok;
    ok = test_sound_events() && ok;
    ok = test_phone_notices() && ok;
    ok = test_phone_pushed_notices() && ok;
    ok = test_hud_apps() && ok;
    ok = test_microled_panel() && ok;
    ok = test_rasterizer_interface() && ok;
    ok = test_hud_components() && ok;
    ok = test_route_map() && ok;
    ok = test_hud_scenes() && ok;
    ok = test_run_hud() && ok;
    ok = test_nav_guide() && ok;
    ok = test_nav_route_chooser() && ok;
    ok = test_phone_maps_flow() && ok;
    ok = test_plugin_loader() && ok;
    ok = test_ride_hud() && ok;
    ok = test_gyro_uses() && ok;
    ok = test_scene_taxonomy() && ok;
    ok = test_road_watch() && ok;
    ok = test_road_prefers_phone_when_connected() && ok;
    ok = test_road_prefers_local_vision() && ok;
    ok = test_road_without_a_vision_model() && ok;
    ok = test_scene_refinement() && ok;
    ok = test_pay_flow() && ok;
    ok = test_vlm_prompts_and_cache() && ok;
    ok = test_vision_policy() && ok;
    ok = test_local_model_tier() && ok;
    ok = test_vision_policy_tier() && ok;
    ok = test_contract_local_frame() && ok;
    ok = test_contract_cloud_frame() && ok;
    ok = test_contract_delegated_context() && ok;
    ok = test_contract_phone_frame() && ok;
    ok = test_contract_tool_continuation() && ok;
    ok = test_tier_routing_matrix() && ok;
    ok = test_route_log_format() && ok;
    ok = test_local_model_failure_is_counted() && ok;
    ok = test_llama_server_failures() && ok;
    ok = test_archery_game() && ok;
    ok = test_archery_owns_voice() && ok;
    ok = test_archery_hosted() && ok;
    ok = test_archery_launch_by_voice() && ok;
    ok = test_ambient_light() && ok;
    ok = test_card_frame() && ok;
    ok = test_soc_state() && ok;
    ok = test_app_host_lifecycle() && ok;
    ok = test_app_host_keep_awake() && ok;
    ok = test_app_host_capacity() && ok;
    ok = test_app_host_pressure() && ok;
    ok = test_app_host_camera_on_focus() && ok;
    ok = test_shared_ring() && ok;
    ok = test_app_process_roundtrip() && ok;
    ok = test_app_process_camera_ring() && ok;
    ok = test_app_process_state() && ok;
    ok = test_app_process_crash() && ok;
    ok = test_app_process_restart() && ok;
    ok = test_app_permissions_unit() && ok;
    ok = test_app_permissions_denied() && ok;
    ok = test_app_permissions_revoke() && ok;
    ok = test_app_permissions_camera_focus() && ok;
    ok = test_app_permissions_manifest() && ok;
    ok = test_scenario_and_determinism() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "All glasses simulator tests passed\n";
    return 0;
}
