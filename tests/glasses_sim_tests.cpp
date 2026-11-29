// Glasses simulator tests: deterministic scenarios on the virtual clock
// covering the MCU -> SoC -> phone/cloud escalation chain, power states,
// the IPC link and the scenario parser. No network: the phone and the cloud
// are stub engines with an on/off switch.

#include "frame_source.hpp"
#include "glasses_simulator.hpp"
#include "jpeg.hpp"
#include "linux_adapters.hpp"
#include "sample_apps.hpp"
#include "viewer.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <memory>
#include <string>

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
    std::string log;
    SampleApps apps = SampleApps::create();
    std::unique_ptr<GlassesSimulator> sim;

    explicit Rig(bool phone, bool cloud, std::uint32_t seed = 7) : phone_up(phone), cloud_up(cloud) {
        SocBackends backends;
        backends.phone = &phone_engine;
        backends.phone_up = [this] { return phone_up; };
        backends.cloud = &cloud_engine;
        backends.cloud_up = [this] { return cloud_up; };
        GlassesConfig config;
        config.seed = seed;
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
    rig.sim->run_until(4000);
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
    std::fgets(line, sizeof(line), p);
    ::pclose(p);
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
    timeval timeout{1, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    for (;;) {
        const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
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
    viewer.stop();
    return ok;
}

bool test_scenario_and_determinism() {
    Scenario s;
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
    ok = test_idle_power() && ok;
    ok = test_person_to_phone() && ok;
    ok = test_voice_local() && ok;
    ok = test_escalation_order() && ok;
    ok = test_hazard() && ok;
    ok = test_fall() && ok;
    ok = test_text() && ok;
    ok = test_fresh_frame_after_boot() && ok;
    ok = test_camera_taps() && ok;
    ok = test_jpeg() && ok;
    ok = test_video_source() && ok;
    ok = test_viewer() && ok;
    ok = test_scenario_and_determinism() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "All glasses simulator tests passed\n";
    return 0;
}
