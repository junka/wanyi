// AI glasses simulator: MCU (FreeRTOS) + SoC (Linux) sharing one MIPI
// camera, with the phone and the cloud as optional backends, and a local
// web viewer showing what the wearer sees with the glasses display on top.
// See docs/glasses-sim.md.
//
//   wanyi_glasses_sim [--video FILE] [--once] [--width N] [--mcu-fps N] [--soc-fps N]
//                     [--scenario FILE] [--fast] [--speed N] [--until SEC]
//                     [--view [PORT]] [--open] [--window] [--font FILE] [--shot SEC:FILE]...
//                     [--phone] [--port N] [--pair-code CODE] [--no-mdns]
//                     [--name NAME] [--state DIR]
//                     [--cloud claude|openai] [--cloud-model M] [--cloud-url URL]
//                     [--prefer phone|cloud] [--seed N] [--no-apps]
//
// Interactive (default when no --fast): type to talk to the glasses
// (wake word + words), or /scene <label> [detail], /wake, /tap, /fall,
// /status, /report, /play FILE, /quit. The viewer page sends the same.

#include "glasses_simulator.hpp"
#include "link_crypto.hpp"
#include "link_discovery.hpp"
#include "link_endpoint.hpp"
#include "link_rpc.hpp"
#include "mini_json.hpp"
#include "pairing_store.hpp"
#include "sample_apps.hpp"
#include "viewer.hpp"
#if defined(AGENT_HAVE_SDL3)
#include "sdl_display.hpp"
#endif
#if defined(AGENT_HAVE_CURL)
#include "claude_inference.hpp"
#include "openai_inference.hpp"
#endif

#include <sys/stat.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {

using namespace agent;
using namespace agent::glasses;
namespace json = agent::claude::json;

struct Options {
    std::string video;
    bool loop = true;
    int width = 640;
    std::uint32_t mcu_fps = 1;
    std::uint32_t soc_fps = 10;
    std::string scenario;
    bool fast = false;
    double speed = 1.0;
    double until_s = 0;
    int view_port = -1;  // -1: no viewer.
    bool open_browser = false;
    bool window = false;  // Native SDL3 window.
    std::string font;
    std::vector<std::pair<double, std::string>> shots;  // --shot SEC:FILE
    bool phone = false;
    std::uint16_t port = link::kDefaultPort;
    std::string pair_code;
    bool mdns = true;
    std::string name = "万一眼镜（模拟器）";
    std::string state_dir = ".wanyi-glasses";
    std::string cloud;
    std::string cloud_model;
    std::string cloud_url;
    bool prefer_phone = true;
    std::uint32_t seed = 1;
    bool apps = true;
};

bool parse(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool v = i + 1 < argc;
        if (a == "--video" && v) o.video = argv[++i];
        else if (a == "--once") o.loop = false;
        else if (a == "--width" && v) o.width = std::atoi(argv[++i]);
        else if (a == "--mcu-fps" && v) o.mcu_fps = static_cast<std::uint32_t>(std::atoi(argv[++i]));
        else if (a == "--soc-fps" && v) o.soc_fps = static_cast<std::uint32_t>(std::atoi(argv[++i]));
        else if (a == "--scenario" && v) o.scenario = argv[++i];
        else if (a == "--fast") o.fast = true;
        else if (a == "--speed" && v) o.speed = std::atof(argv[++i]);
        else if (a == "--until" && v) o.until_s = std::atof(argv[++i]);
        else if (a == "--view") {
            o.view_port = 8090;
            if (v && argv[i + 1][0] != '-') o.view_port = std::atoi(argv[++i]);
        } else if (a == "--open") o.open_browser = true;
        else if (a == "--window") o.window = true;
        else if (a == "--font" && v) o.font = argv[++i];
        else if (a == "--shot" && v) {
            const std::string spec = argv[++i];
            const std::size_t colon = spec.find(':');
            if (colon == std::string::npos) return false;
            o.shots.emplace_back(std::atof(spec.substr(0, colon).c_str()), spec.substr(colon + 1));
        }
        else if (a == "--phone") o.phone = true;
        else if (a == "--port" && v) o.port = static_cast<std::uint16_t>(std::atoi(argv[++i]));
        else if (a == "--pair-code" && v) o.pair_code = argv[++i];
        else if (a == "--no-mdns") o.mdns = false;
        else if (a == "--name" && v) o.name = argv[++i];
        else if (a == "--state" && v) o.state_dir = argv[++i];
        else if (a == "--cloud" && v) o.cloud = argv[++i];
        else if (a == "--cloud-model" && v) o.cloud_model = argv[++i];
        else if (a == "--cloud-url" && v) o.cloud_url = argv[++i];
        else if (a == "--prefer" && v) o.prefer_phone = std::string(argv[++i]) != "cloud";
        else if (a == "--seed" && v) o.seed = static_cast<std::uint32_t>(std::atoi(argv[++i]));
        else if (a == "--no-apps") o.apps = false;
        else return false;
    }
    if (o.open_browser && o.view_port < 0) o.view_port = 8090;
    return o.speed > 0 && o.width >= 64 && o.mcu_fps > 0 && o.soc_fps > 0 &&
           !(o.fast && (o.view_port >= 0 || o.window));
}

void print_line(SimTime t, const char* tag, const std::string& text) {
    std::printf("[%8.3fs] %-10s %s\n", static_cast<double>(t) / 1000.0, tag, text.c_str());
    std::fflush(stdout);
}

class LineReader {
public:
    void start() {
        std::thread([this] {
            std::string line;
            while (std::getline(std::cin, line)) {
                std::lock_guard<std::mutex> lock(mutex_);
                lines_.push_back(line);
            }
            eof_ = true;
        }).detach();
    }
    bool next(std::string& line) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lines_.empty()) return false;
        line = std::move(lines_.front());
        lines_.pop_front();
        return true;
    }
    bool eof() const { return eof_; }

private:
    std::mutex mutex_;
    std::deque<std::string> lines_;
    std::atomic<bool> eof_{false};
};

std::string device_id(const std::string& dir) {
    std::ifstream in(dir + "/device_id");
    std::string id;
    if (std::getline(in, id) && !id.empty()) return id;
    id = "glasses-" + link::random_hex(6);
    std::ofstream(dir + "/device_id") << id << '\n';
    return id;
}

std::string event_json(const char* type, SimTime t, const char* key, const std::string& value,
                       const char* key2 = nullptr, const std::string& value2 = {}) {
    std::string out = "{\"type\":\"";
    out += type;
    out += "\",\"t\":" + std::to_string(t) + ",\"";
    out += key;
    out += "\":";
    json::append_string(out, value);
    if (key2 != nullptr) {
        out += ",\"";
        out += key2;
        out += "\":";
        json::append_string(out, value2);
    }
    return out + "}";
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    if (!parse(argc, argv, o)) {
        std::cerr << "usage: " << argv[0]
                  << " [--video FILE] [--once] [--width N] [--mcu-fps N] [--soc-fps N]"
                     " [--scenario FILE] [--fast] [--speed N] [--until SEC] [--view [PORT]] [--open]"
                     " [--phone] [--port N] [--pair-code CODE] [--no-mdns] [--name NAME] [--state DIR]"
                     " [--cloud claude|openai] [--cloud-model M] [--cloud-url URL]"
                     " [--prefer phone|cloud] [--seed N] [--no-apps]\n"
                     " [--window] [--font FILE]\n(--fast cannot be combined with --view or --window)\n";
        return 2;
    }

    // Viewer first, so log lines reach it.
    std::unique_ptr<Viewer> viewer;
    std::string error;
    if (o.view_port >= 0) {
        viewer = std::make_unique<Viewer>();
        if (!viewer->start(static_cast<std::uint16_t>(o.view_port), error)) {
            std::cerr << error << '\n';
            return 1;
        }
    }
    Viewer* view = viewer.get();

    // Native window (SDL3), on this (the main) thread.
#if defined(AGENT_HAVE_SDL3)
    std::unique_ptr<SdlDisplay> window;
    if (o.window) {
        window = std::make_unique<SdlDisplay>();
        SdlDisplayOptions window_options;
        window_options.font = o.font;
        if (!window->open(window_options, error)) {
            std::cerr << error << '\n';
            return 1;
        }
    }
    SdlDisplay* win = window.get();
#else
    if (o.window) {
        std::cerr << "built without SDL3: no --window (brew install sdl3 sdl3_ttf, then reconfigure)\n";
        return 2;
    }
#endif
    const LogSink log = [&](SimTime t, const char* tag, const std::string& text) {
        print_line(t, tag, text);
        if (view != nullptr) {
            view->publish_event(event_json("log", t, "tag", tag, "text", text));
        }
#if defined(AGENT_HAVE_SDL3)
        if (win != nullptr) win->add_log(t, tag, text);
#endif
    };

    // Optional phone link (the SoC's Wi-Fi).
    std::unique_ptr<link::FilePairingStore> pairings;
    std::unique_ptr<link::LinkEndpoint> endpoint;
    std::unique_ptr<link::LinkAdvertiser> advertiser;
    std::unique_ptr<link::LinkRemote> remote;
    std::unique_ptr<link::LinkTaskRouter> link_router;
    std::unique_ptr<link::LinkInferenceEngine> link_inference;
    GlassesSimulator* sim_ptr = nullptr;
    SocBackends backends;
    if (o.phone) {
        ::mkdir(o.state_dir.c_str(), 0700);
        pairings = std::make_unique<link::FilePairingStore>(o.state_dir + "/pairings");
        link::LinkConfig config;
        config.role = link::LinkRole::soc;
        config.device_id = device_id(o.state_dir);
        config.device_name = o.name;
        config.port = o.port;
        config.pairings = pairings.get();
        config.pair_code = o.pair_code;
        endpoint = std::make_unique<link::LinkEndpoint>(config);
        if (!endpoint->start(error)) {
            std::cerr << error << '\n';
            return 1;
        }
        if (o.mdns) {
            advertiser = std::make_unique<link::LinkAdvertiser>();
            if (!advertiser->start(o.name, endpoint->status().port, config.device_id, error)) {
                log(0, "链路", "mDNS 不可用（" + error + "），手机需手填地址");
            }
        }
        remote = std::make_unique<link::LinkRemote>(*endpoint, 60000);
        link_router = std::make_unique<link::LinkTaskRouter>(*remote);
        link_inference = std::make_unique<link::LinkInferenceEngine>(*remote);
        link::LinkRemote* r = remote.get();
        link::LinkEndpoint* e = endpoint.get();
        backends.router = link_router.get();
        backends.phone = link_inference.get();
        backends.phone_up = [r] { return r->connected(); };
        backends.pump = [r, &sim_ptr, log] {
            r->pump([&sim_ptr, log](const link::LinkMessage& message) {
                AgentEvent event;
                std::string input_error;
                if (message.type == "soc_input" && sim_ptr != nullptr &&
                    link::read_soc_input(message.json, event, input_error)) {
                    log(sim_ptr->now(), "手机→眼镜", event.text.c_str());
                    sim_ptr->remote_input(event);
                }
            });
        };
        backends.mirror = [e](const std::string& frame) { e->send(frame); };
        log(0, "链路", "监听端口 " + std::to_string(endpoint->status().port) + "，配对码 " +
                           endpoint->status().pair_code);
    }

    // Optional direct cloud access from the SoC.
    std::unique_ptr<IInferenceEngine> cloud;
#if !defined(AGENT_HAVE_CURL)
    if (!o.cloud.empty()) {
        std::cerr << "built without libcurl: no direct cloud access\n";
        return 2;
    }
#else
    if (o.cloud == "openai") {
        const char* key = std::getenv("OPENAI_API_KEY");
        openai::ChatConfig config;
        config.api_key = key != nullptr ? key : "";
        config.base_url = o.cloud_url.empty() ? "https://api.openai.com/v1" : o.cloud_url;
        config.model = o.cloud_model.empty() ? "gpt-5-mini" : o.cloud_model;
        config.per_request_tools = true;
        cloud = std::make_unique<openai::CurlChatInferenceEngine>(config);
        log(0, "云端", "OpenAI 兼容：" + config.base_url + " " + config.model);
    } else if (o.cloud == "claude") {
        const char* key = std::getenv("ANTHROPIC_API_KEY");
        if (key == nullptr || *key == '\0') {
            std::cerr << "ANTHROPIC_API_KEY is not set\n";
            return 2;
        }
        claude::ClaudeConfig config;
        config.api_key = key;
        if (!o.cloud_model.empty()) config.model = o.cloud_model;
        if (!o.cloud_url.empty()) config.base_url = o.cloud_url;
        config.per_request_tools = true;
        cloud = std::make_unique<claude::ClaudeInferenceEngine>(config);
        log(0, "云端", "Claude：" + config.model);
    } else if (!o.cloud.empty()) {
        std::cerr << "--cloud takes claude or openai\n";
        return 2;
    }
#endif
    backends.cloud = cloud.get();

    GlassesConfig config;
    config.seed = o.seed;
    config.camera.mcu_fps = o.mcu_fps;
    config.camera.soc_fps = o.soc_fps;
    config.soc.prefer_phone = o.prefer_phone;
    GlassesSimulator sim(config, backends, log);
    sim_ptr = &sim;

    // Camera input: a video file, or the synthetic picture.
    std::string source_name = "合成画面";
    if (!o.video.empty()) {
        auto video = VideoFileSource::open(o.video, o.width, config.camera.fps, o.loop, error);
        if (!video) {
            std::cerr << error << '\n';
            return 2;
        }
        log(0, "相机", "视频 " + o.video + "（" + std::to_string(video->width()) + "×" +
                           std::to_string(video->height()) + "，" +
                           (o.loop ? "循环" : "播放一次") + "）");
        source_name = "视频";
        sim.camera_mut().set_source(std::move(video));
    }

    // Viewer feeds: frames from each tap, the display, the speaker.
    SimTime listening_since = 0;
    SimTime next_camera = 0;
    std::unique_ptr<FrameEncoder> encoder;
    if (view != nullptr) {
        encoder = std::make_unique<FrameEncoder>(*view);
    }
    FrameEncoder* enc = encoder.get();
    sim.camera_mut().set_observer([&, enc](const FramePtr& frame, CameraTap tap) {
#if defined(AGENT_HAVE_SDL3)
        if (win != nullptr) win->set_frame(tap, frame);
#endif
        if (enc == nullptr) return;
        switch (tap) {
            case CameraTap::sensor:
                // The page does not need all 30 fps.
                if (frame->t >= next_camera) {
                    next_camera = frame->t + 66;
                    enc->submit("camera", frame, false);
                }
                break;
            case CameraTap::mcu:
                enc->submit("mcu", frame, true);
                break;
            case CameraTap::soc:
                enc->submit("soc", frame, false);
                break;
        }
    });
    sim.display_mut().set_observer([&](const ShownLine& line) {
        if (line.text.find("聆听") != std::string::npos) {
            listening_since = line.t;
        } else if (line.source == Core::soc) {
            listening_since = 0;
        }
#if defined(AGENT_HAVE_SDL3)
        if (win != nullptr) win->add_line(line);
#endif
        if (view != nullptr) {
            view->publish_event(event_json("hud", line.t, "src", line.source == Core::mcu ? "mcu" : "soc",
                                           "text", line.text));
        }
    });
    sim.speaker_mut().set_observer([&](SimTime t, const std::string& text) {
#if defined(AGENT_HAVE_SDL3)
        if (win != nullptr) win->set_speech(t, text);
#endif
        if (view != nullptr) view->publish_event(event_json("speech", t, "text", text));
    });

    SampleApps apps = SampleApps::create();
    if (o.apps) {
        apps.install(sim);
    }
    if (!sim.start(error)) {
        std::cerr << error << '\n';
        return 1;
    }

    Scenario scenario;
    if (!o.scenario.empty()) {
        if (!load_scenario(o.scenario, scenario, error)) {
            std::cerr << error << '\n';
            return 2;
        }
        sim.play(scenario);
    }

    if (o.fast) {
        const SimTime until = o.until_s > 0 ? static_cast<SimTime>(o.until_s * 1000)
                                            : scenario.end + 8000;
        sim.run_until(until);
        std::printf("\n%s\n", sim.report().c_str());
        return 0;
    }

    if (view != nullptr) {
        const std::string url = "http://127.0.0.1:" + std::to_string(view->port()) + "/";
        log(0, "查看器", "在浏览器打开 " + url);
        if (o.open_browser) {
#if defined(__APPLE__)
            const std::string command = "open " + url + " >/dev/null 2>&1 &";
#else
            const std::string command = "xdg-open " + url + " >/dev/null 2>&1 &";
#endif
            (void)!std::system(command.c_str());
        }
    }
    std::printf("交互模式：输入文字＝唤醒词+说话；/scene <none|person|text|hazard|hand_gesture|object> "
                "[细节]、/wake、/tap、/fall、/status、/report、/play 文件、/quit\n");

    bool quit = false;
    const auto handle = [&](const std::string& line) {
        if (line.empty()) return;
        if (line == "/quit") {
            quit = true;
        } else if (line == "/status") {
            log(sim.now(), "状态", sim.status());
        } else if (line == "/report") {
            std::printf("%s\n", sim.report().c_str());
            if (view != nullptr) view->publish_event(event_json("log", sim.now(), "tag", "报告", "text", sim.report()));
        } else if (line.compare(0, 6, "/play ") == 0) {
            Scenario s;
            if (load_scenario(line.substr(6), s, error)) {
                sim.play(s);
            } else {
                log(sim.now(), "场景", error);
            }
        } else if (line[0] == '/') {
            ScenarioStep step;
            const std::size_t space = line.find(' ');
            step.command = line.substr(1, space == std::string::npos ? std::string::npos : space - 1);
            step.args = space == std::string::npos ? "" : line.substr(space + 1);
            if (!sim.apply(step, error)) {
                log(sim.now(), "命令", error);
            }
        } else {
            sim.say(line);
        }
    };

    LineReader reader;
    reader.start();
    const auto start = std::chrono::steady_clock::now();
    SimTime last_link_status = 0;
    SimTime last_view_status = 0;
    link::LinkState last_link = link::LinkState::stopped;
    while (!quit) {
        const double wall_ms = std::chrono::duration<double, std::milli>(
                                   std::chrono::steady_clock::now() - start)
                                   .count();
        sim.run_until(static_cast<SimTime>(wall_ms * o.speed));
        if (o.until_s > 0 && sim.now() >= static_cast<SimTime>(o.until_s * 1000)) {
            break;
        }
        std::string link_label = "未开启";
        if (endpoint) {
            const link::LinkStatus st = endpoint->status();
            link_label = st.state == link::LinkState::connected ? "已连接" : "等待配对 " + st.pair_code;
            if (st.state != last_link) {
                last_link = st.state;
                log(sim.now(), "链路",
                    st.state == link::LinkState::connected
                        ? "已连接手机：" + st.peer_name
                        : "等待手机连接，配对码 " + st.pair_code +
                              (st.detail.empty() ? "" : "（" + st.detail + "）"));
            }
            if (endpoint->connected() && sim.now() - last_link_status > 10000) {
                endpoint->send(link::soc_status_frame(soc_power_name(sim.soc().power()), 80, ""));
                last_link_status = sim.now();
            }
        }
#if defined(AGENT_HAVE_SDL3)
        if (win != nullptr) {
            for (auto it = o.shots.begin(); it != o.shots.end();) {
                if (static_cast<double>(sim.now()) >= it->first * 1000) {
                    win->request_shot(it->second);
                    it = o.shots.erase(it);
                } else {
                    ++it;
                }
            }
            win->set_status(sim.snapshot(), link_label, source_name);
            std::vector<std::string> commands;
            if (!win->pump(commands)) {
                quit = true;
            }
            for (const std::string& command : commands) {
                handle(command);
            }
        }
#endif
        if (view != nullptr && sim.now() - last_view_status >= 250) {
            last_view_status = sim.now();
            const McuStats& m = sim.mcu().stats();
            const SocStats& s = sim.soc().stats();
            const TieredInferenceEngine& tiers = sim.soc().inference();
            const PowerMeter& p = sim.power();
            const SimTime now = sim.now();
            const SceneTruth& truth = sim.camera().scene();
            char numbers[640];
            std::snprintf(
                numbers, sizeof(numbers),
                ",\"fps\":%u,\"mcu_fps\":%u,\"soc_fps\":%u,\"mcu_frames\":%u,\"soc_frames\":%u,"
                "\"mcu_inferences\":%u,\"mcu_cpu\":%.2f,\"triggers\":%u,\"boots\":%u,\"resumes\":%u,"
                "\"scenes\":%u,\"awake_pct\":%.1f,\"avg_mw\":%.1f,\"battery_h\":%.2f,"
                "\"listening\":%s,\"tiers\":{\"soc\":%u,\"phone\":%u,\"cloud\":%u,\"offline\":%u},"
                "\"rails\":{\"mcu\":%.4f,\"camera\":%.4f,\"soc\":%.4f,\"radio\":%.4f}}",
                config.camera.fps, o.mcu_fps, o.soc_fps, sim.camera().mcu_frames(),
                sim.camera().soc_frames(), m.inferences,
                now > 0 ? 100.0 * static_cast<double>(m.busy_ms) / static_cast<double>(now) : 0.0,
                m.triggers, s.boots, s.resumes, s.scenes,
                now > 0 ? 100.0 * static_cast<double>(s.awake_ms) / static_cast<double>(now) : 0.0,
                p.average_mw(now), p.battery_hours(now),
                listening_since != 0 && now - listening_since < 4000 ? "true" : "false",
                tiers.count(Escalation::local), tiers.count(Escalation::phone),
                tiers.count(Escalation::cloud), tiers.count(Escalation::automatic),
                p.energy_mwh(Rail::mcu), p.energy_mwh(Rail::camera), p.energy_mwh(Rail::soc),
                p.energy_mwh(Rail::radio));
            std::string status = "{\"type\":\"status\",\"t\":" + std::to_string(now) + ",\"soc\":\"" +
                                 soc_power_name(sim.soc().power()) + "\",\"agent\":\"" +
                                 to_string(sim.soc().agent_state()) + "\",\"link\":";
            json::append_string(status, link_label);
            status += ",\"source\":";
            json::append_string(status, source_name);
            status += ",\"scene\":";
            json::append_string(status, std::string(label_name(truth.label)) +
                                            (truth.detail.empty() ? "" : " " + truth.detail));
            status += numbers;
            view->publish_state(status);
            std::string line;
            while (view->next_command(line)) {
                handle(line);
            }
        }
        std::string line;
        while (reader.next(line)) {
            handle(line);
        }
        if (sim.camera().ended()) {
            log(sim.now(), "相机", "视频播放结束");
            break;
        }
        // Piped input ends the run once the scenario has played out.
        const bool played = o.scenario.empty() || (sim.scenario_done() &&
                                                   sim.now() > scenario.end + 8000);
        if (reader.eof() && played && o.until_s == 0 && !o.phone && view == nullptr && !o.window) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    std::printf("\n%s\n", sim.report().c_str());
    if (advertiser) advertiser->stop();
    if (endpoint) endpoint->stop();
    sim.camera_mut().set_observer({});
    encoder.reset();
    if (viewer) viewer->stop();
    return 0;
}
