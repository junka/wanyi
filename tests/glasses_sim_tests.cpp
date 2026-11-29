// Glasses simulator tests: deterministic scenarios on the virtual clock
// covering the MCU -> SoC -> phone/cloud escalation chain, power states,
// the IPC link and the scenario parser. No network: the phone and the cloud
// are stub engines with an on/off switch.

#include "frame_source.hpp"
#include "glasses_simulator.hpp"
#include "jpeg.hpp"
#include "linux_adapters.hpp"
#include "llama_server.hpp"
#include "ocr.hpp"
#include "person_detector.hpp"
#include "sample_apps.hpp"
#include "viewer.hpp"
#include "vlm_prompts.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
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
    ok = expect(std::fabs(sim.power().energy_mwh(Rail::mcu) - expected_mwh) < 0.01,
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

bool test_vlm_prompts_and_cache() {
    VlmPlan p = plan_vlm("[场景] 我看到了什么？");
    bool ok = expect(p.task == VlmTask::describe && p.after.empty(), "a scene trigger describes");
    p = plan_vlm("[语音] 前面有人吗");
    ok = expect(p.task == VlmTask::ask && p.after == "问题：前面有人吗" && p.question_tokens == 7,
                "a question goes after the image, without its source tag") && ok;
    ok = expect(plan_vlm("那辆车在靠近吗").task == VlmTask::motion, "movement compares two frames") && ok;
    ok = expect(std::string(vlm_system_prompt()).find("简体中文") != std::string::npos,
                "one fixed system prompt") && ok;

    VlmCacheModel cache({0, 1000, 1000, 20});
    VlmCost c = cache.admit(VlmTask::ask, {10}, 7);
    ok = expect(c.prompt_tokens == 352 && c.cached_tokens == 81 && c.vit_runs == 1 && c.ttft_ms == 1271,
                "cold frame: system + template from the snapshot, ViT and the rest computed") && ok;
    c = cache.admit(VlmTask::ask, {10}, 4);
    ok = expect(c.cached_tokens == 81 + 259 && c.vit_runs == 0 && c.ttft_ms == 9,
                "same frame, new question: only the question and tail are new") && ok;
    c = cache.admit(VlmTask::describe, {11}, 0);
    ok = expect(c.cached_tokens == 87 && c.vit_runs == 1, "another task reuses its own snapshot") && ok;
    ok = expect(cache.encode(20) == 1000 && cache.encode(20) == 0, "watch mode encodes a frame once") && ok;
    c = cache.admit(VlmTask::motion, {20, 21}, 0);
    ok = expect(c.cached_tokens == 116 && c.vit_hits == 1 && c.vit_runs == 1 && c.ttft_ms == 1000 + 523,
                "motion: the frame of a second ago skips ViT, its KV is still computed") && ok;
    ok = expect(!cache.vit_cached(10) && cache.vit_cached(20) && cache.vit_cached(21),
                "the ViT cache keeps the two newest frames") && ok;
    ok = expect(cache.snapshot_bytes() == 284u * 114688u, "three fp16 prefix snapshots, ~31 MiB") && ok;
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
    // 1000 ms + 271 new prompt tokens at 1000/s (system and template come
    // from the boot snapshot), then 7 reply tokens at 10/s: 1971 ms of NPU.
    const VlmCacheModel& cache = sim.soc().inference().vlm_cache();
    ok = expect(cache.requests() == 1 && cache.prompt_tokens() == 352 && cache.cached_tokens() == 81,
                "the request is costed as system + template + one frame + question") && ok;
    ok = expect(sim.soc().inference().npu_ms() == 1971, "NPU time follows the target timing") && ok;
    ok = expect(spoken_at >= 900 + 300 + 1971 && spoken_at <= 900 + 300 + 1971 + 20,
                "the answer lands after the modeled latency, however slow the host was") && ok;
    ok = expect(engine.pending_.event.text.equals("前面有人吗"), "the model got the question") && ok;
    ok = expect(sim.soc().inference().cpu_ms() == 3 + 4, "CPU time stays small (3 ms + 0.5 ms/token)") && ok;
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
    ok = test_yolox_decode() && ok;
    ok = test_n6_profile() && ok;
    ok = test_real_person_model() && ok;
    ok = test_yolox_coco_decode() && ok;
    ok = test_ctc_decode() && ok;
    ok = test_real_ocr() && ok;
    ok = test_jpeg() && ok;
    ok = test_video_source() && ok;
    ok = test_viewer() && ok;
    ok = test_vlm_prompts_and_cache() && ok;
    ok = test_local_model_tier() && ok;
    ok = test_llama_server_failures() && ok;
    ok = test_scenario_and_determinism() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "All glasses simulator tests passed\n";
    return 0;
}
