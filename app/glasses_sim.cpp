// AI glasses simulator: MCU (FreeRTOS) + SoC (Linux) sharing one MIPI
// camera, with the phone and the cloud as optional backends, and a local
// web viewer showing what the wearer sees with the glasses display on top.
// See docs/glasses-sim.md.
//
//   wanyi_glasses_sim [--video FILE] [--once] [--width N] [--mcu-fps N] [--soc-fps N]
//                     [--mcu generic|n6] [--mcu-model FILE.onnx] [--mcu-model-ms N]
//                     [--mcu-threshold F] [--soc-model FILE.onnx] [--ocr-dir DIR]
//                     [--ocr-ignore X0,Y0,X1,Y1]...
//                     [--soc-vlm [URL]] [--soc-vlm-dir DIR] [--llama-server PATH]
//                     [--soc-vlm-vit-ms N] [--soc-vlm-prefill-tps N] [--soc-vlm-tps N]
//                     [--soc-vlm-watch] [--soc-vlm-max-tokens N] [--imu FILE.json]
//                     [--phone-sim FILE.json] [--notify-rules FILE.json]
//                     [--scenario FILE] [--fast] [--speed N] [--until SEC]
//                     [--view [PORT]] [--open] [--window] [--font FILE] [--shot SEC:FILE]...
//                     [--phone] [--port N] [--pair-code CODE] [--no-mdns]
//                     [--name NAME] [--state DIR]
//                     [--cloud claude|openai] [--cloud-model M] [--cloud-url URL]
//                     [--cloud-max-tokens N] [--prefer phone|cloud] [--seed N] [--no-apps]
//
// Interactive (default when no --fast): type to talk to the glasses
// (wake word + words), or /scene <label> [detail], /wake, /tap, /swipe f|b, /fall,
// /status, /report, /play FILE, /quit. The viewer page sends the same.

#include "glasses_simulator.hpp"
#include "capabilities.hpp"
#include "link_crypto.hpp"
#include "link_discovery.hpp"
#include "link_endpoint.hpp"
#include "link_rpc.hpp"
#include "jpeg.hpp"
#include "llama_server.hpp"
#include "mini_json.hpp"
#include "notify_filter.hpp"
#include "pairing_store.hpp"
#include "ocr.hpp"
#include "phone_context.hpp"
#include "phone_sim.hpp"
#include "vlm_prompts.hpp"
#include "imu.hpp"
#include "person_detector.hpp"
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

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <deque>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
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
    std::string mcu = "generic";
    std::string mcu_model;
    int mcu_model_ms = 0;
    double mcu_threshold = 0.45;
    std::string soc_model;
    std::string ocr_dir;
    std::vector<std::array<float, 4>> ocr_ignore;
    // SoC vision-language model: "auto" starts llama-server for the run
    // (same lifetime as the simulator); an http URL uses a running server.
    std::string soc_vlm;
    std::string soc_vlm_dir = "sim/models";
    std::string llama_server = "llama-server";
    // Target timing (docs/soc-prompts.md): ViT per frame, prefill and decode rates.
    int soc_vlm_vit_ms = 800;
    double soc_vlm_prefill_tps = 700;
    double soc_vlm_tps = 20;
    bool soc_vlm_watch = false;
    // Output caps are per model family, not global (see ChatConfig::max_tokens).
    // The SoC model answers directly in a few tokens, so a small cap only
    // bounds a runaway response. A cloud reasoning model spends the cap on its
    // reasoning first, so 0 (omit) is the safe default there.
    std::uint32_t soc_vlm_max_tokens = 64;
    std::uint32_t cloud_max_tokens = 0;
    std::string imu;  // 6-axis IMU simulation (JSON, docs/imu.md)
    std::string sensors;  // other sensor plug-ins (JSON, docs/sensors.md)
    std::string panel;    // the micro-display part (JSON, docs/hud-ui.md)
    std::string ipc = "uart";  // uart | shm (docs/glasses-sim.md)
    std::string phone_sim;  // an in-process phone with JSON sensors (docs/phone-context.md)
    std::string notify_rules;  // ANCS notification filter rules (docs/phone-notify.md)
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
        else if (a == "--mcu" && v) o.mcu = argv[++i];
        else if (a == "--mcu-model" && v) o.mcu_model = argv[++i];
        else if (a == "--mcu-model-ms" && v) o.mcu_model_ms = std::atoi(argv[++i]);
        else if (a == "--mcu-threshold" && v) o.mcu_threshold = std::atof(argv[++i]);
        else if (a == "--soc-model" && v) o.soc_model = argv[++i];
        else if (a == "--ocr-dir" && v) o.ocr_dir = argv[++i];
        else if (a == "--soc-vlm") {
            o.soc_vlm = v && std::strncmp(argv[i + 1], "http", 4) == 0 ? argv[++i] : "auto";
        } else if (a == "--soc-vlm-dir" && v) o.soc_vlm_dir = argv[++i];
        else if (a == "--llama-server" && v) o.llama_server = argv[++i];
        else if (a == "--soc-vlm-vit-ms" && v) o.soc_vlm_vit_ms = std::atoi(argv[++i]);
        else if (a == "--soc-vlm-prefill-tps" && v) o.soc_vlm_prefill_tps = std::atof(argv[++i]);
        else if (a == "--soc-vlm-watch") o.soc_vlm_watch = true;
        else if (a == "--soc-vlm-max-tokens" && v) o.soc_vlm_max_tokens = static_cast<std::uint32_t>(std::atoi(argv[++i]));
        else if (a == "--cloud-max-tokens" && v) o.cloud_max_tokens = static_cast<std::uint32_t>(std::atoi(argv[++i]));
        else if (a == "--imu" && v) o.imu = argv[++i];
        else if (a == "--sensors" && v) o.sensors = argv[++i];
        else if (a == "--panel" && v) o.panel = argv[++i];
        else if (a == "--ipc" && v) o.ipc = argv[++i];
        else if (a == "--phone-sim" && v) o.phone_sim = argv[++i];
        else if (a == "--notify-rules" && v) o.notify_rules = argv[++i];
        else if (a == "--soc-vlm-tps" && v) o.soc_vlm_tps = std::atof(argv[++i]);
        else if (a == "--ocr-ignore" && v) {
            std::array<float, 4> r{};
            if (std::sscanf(argv[++i], "%f,%f,%f,%f", &r[0], &r[1], &r[2], &r[3]) != 4) return false;
            o.ocr_ignore.push_back(r);
        }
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
           (o.mcu == "generic" || o.mcu == "n6") &&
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

// "person", or the detector's class name with the glasses label.
std::string box_tag(const PerceptionBox& b) {
    const std::string name = b.label == Label::person ? "人" : coco_class_zh(b.class_id);
    return b.label == Label::hazard ? "危险·" + name : name;
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    if (!parse(argc, argv, o)) {
        std::cerr << "usage: " << argv[0]
                  << " [--video FILE] [--once] [--width N] [--mcu-fps N] [--soc-fps N]"
                     " [--mcu generic|n6] [--mcu-model FILE.onnx] [--mcu-model-ms N] [--mcu-threshold F]"
                     " [--soc-model FILE.onnx] [--ocr-dir DIR] [--ocr-ignore X0,Y0,X1,Y1]..."
                     " [--soc-vlm [URL]] [--soc-vlm-dir DIR] [--llama-server PATH]"
                     " [--soc-vlm-vit-ms N] [--soc-vlm-prefill-tps N] [--soc-vlm-tps N] [--soc-vlm-watch]"
                     " [--soc-vlm-max-tokens N] [--imu FILE.json] [--sensors FILE.json]"
                     " [--phone-sim FILE.json] [--notify-rules FILE.json]"
                     " [--scenario FILE] [--fast] [--speed N] [--until SEC] [--view [PORT]] [--open]"
                     " [--phone] [--port N] [--pair-code CODE] [--no-mdns] [--name NAME] [--state DIR]"
                     " [--cloud claude|openai] [--cloud-model M] [--cloud-url URL] [--cloud-max-tokens N]"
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
                } else if (message.type == "workout" && sim_ptr != nullptr) {
                    // The phone's run (HealthKit / strap heart rate, GPS pace) for the run screen.
                    claude::json::Value v;
                    link::WorkoutMsg run;
                    if (claude::json::parse(message.json, v, input_error) && link::read_workout(v, run)) {
                        if (run.state == link::WorkoutState::start || run.state == link::WorkoutState::end) {
                            log(sim_ptr->now(), "手机→眼镜",
                                run.state == link::WorkoutState::start ? "跑步开始" : "跑步结束");
                        }
                        sim_ptr->remote_workout(run);
                    }
                } else if (message.type == "notify_rules" && sim_ptr != nullptr) {
                    // The phone's notification settings, applied on the MCU.
                    claude::json::Value v;
                    link::NotifyRules rules = link::NotifyRules::defaults();
                    if (claude::json::parse(message.json, v, input_error) && v.get("rules") != nullptr &&
                        link::read_notify_rules(*v.get("rules"), rules)) {
                        sim_ptr->set_notify_rules(rules);
                        log(sim_ptr->now(), "手机→眼镜", "通知过滤规则已更新（经 SoC 下发到 MCU）");
                    }
                } else if (message.type == "notice" && sim_ptr != nullptr) {
                    // A notification the phone read itself (Android), pushed
                    // over Wi-Fi instead of ANCS. Same filter on the SoC.
                    claude::json::Value v;
                    link::PhoneNotice notice;
                    link::AncsEvent event = link::AncsEvent::added;
                    if (claude::json::parse(message.json, v, input_error) &&
                        link::read_notice(v, notice, event)) {
                        sim_ptr->remote_notice(notice, event);
                    }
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
        // A cloud reasoning model spends its cap on reasoning first, so 0
        // (omit) unless the run asks for a bound explicitly.
        config.max_tokens = o.cloud_max_tokens;
        config.per_request_tools = true;
        config.boundaries = link::boundary_prompt(link::glasses_capabilities());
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
        config.boundaries = link::boundary_prompt(link::glasses_capabilities());
        cloud = std::make_unique<claude::ClaudeInferenceEngine>(config);
        log(0, "云端", "Claude：" + config.model);
    } else if (!o.cloud.empty()) {
        std::cerr << "--cloud takes claude or openai\n";
        return 2;
    }
#endif
    backends.cloud = cloud.get();

    // A phone in the process (no iPhone needed): its sensors from JSON, its
    // model the cloud engine when there is one (else the stub), with the
    // phone's sensor context added to every request the glasses delegate.
    JsonPhoneSensors phone_sensors;
    std::unique_ptr<linux_port::StubInferenceEngine> phone_stub;
    std::unique_ptr<link::PhoneContextEngine> phone_sim;
    if (!o.phone_sim.empty()) {
        if (o.phone) {
            std::cerr << "--phone-sim and --phone are exclusive\n";
            return 2;
        }
        if (!phone_sensors.load(o.phone_sim, error)) {
            std::cerr << error << '\n';
            return 2;
        }
        phone_sensors.set_clock([&sim_ptr] { return sim_ptr != nullptr ? sim_ptr->now() : SimTime{0}; });
        IInferenceEngine* inner = cloud.get();
        if (inner == nullptr) {
            phone_stub = std::make_unique<linux_port::StubInferenceEngine>();
            inner = phone_stub.get();
        }
        phone_sim = std::make_unique<link::PhoneContextEngine>(
            *inner, phone_sensors, [&log, &sim_ptr](const std::string& what) {
                std::string line = what;
                while (!line.empty() && line.back() == '\n') line.pop_back();
                for (std::size_t at; (at = line.find('\n')) != std::string::npos;) line.replace(at, 1, "；");
                log(sim_ptr != nullptr ? sim_ptr->now() : 0, "手机", line);
            });
        phone_sim->set_lookup(&phone_sensors);  // calendar / reminders / contacts from the JSON
        backends.phone = phone_sim.get();
        backends.phone_up = [] { return true; };
        log(0, "手机", "仿真手机：" + o.phone_sim + (cloud ? "，模型用云端引擎" : "，模型用本地桩（--cloud 接真模型）"));
    }

    // The SoC's own vision-language model, served by llama.cpp with the
    // production configuration (llama_server.hpp); timing follows the target
    // (docs/soc-llm.md), not the host. By default the simulator owns the
    // server process: it starts here, before the glasses boot, and stops
    // when the simulator exits (including Ctrl-C and closing the window).
#if defined(AGENT_HAVE_CURL)
    LlamaServer soc_vlm_server;
    std::unique_ptr<openai::CurlChatInferenceEngine> soc_vlm;
    if (!o.soc_vlm.empty()) {
        std::string vlm_url = o.soc_vlm;
        if (o.soc_vlm == "auto") {
            LlamaServerOptions server = internvl_server_options(o.soc_vlm_dir);
            server.binary = o.llama_server;
            const char* tmp = std::getenv("TMPDIR");
            std::string dir = tmp != nullptr && *tmp != '\0' ? tmp : "/tmp";
            while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
            server.log_path = dir + "/wanyi_soc_vlm_" +
                              std::to_string(::getpid()) + ".log";
            LlamaServer::install_signal_stop();
            log(0, "SoC", "启动本地图文模型 llama-server（InternVL3.5-1B，2k 上下文），加载中…");
            const auto t0 = std::chrono::steady_clock::now();
            if (!soc_vlm_server.start(server, error)) {
                std::cerr << error << '\n';
                return 1;
            }
            const double load_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            char loaded[64];
            std::snprintf(loaded, sizeof(loaded), "%.1f s", load_s);
            vlm_url = soc_vlm_server.base_url();
            log(0, "SoC", "模型已就绪（" + std::string(loaded) + "，端口 " +
                             std::to_string(soc_vlm_server.port()) + "，日志 " + server.log_path +
                             "），随模拟器退出而关闭");
        }
        openai::ChatConfig config;
        config.base_url = vlm_url;
        config.model = "internvl3.5-1b";
        config.vision = true;
        // The cap bounds a runaway, it does not shape the answer: the model
        // stops on its own at 2-12 tokens (measured at caps from 32 to 512).
        config.max_tokens = o.soc_vlm_max_tokens;
        config.temperature = 0;
        // Exact repetition is the failure this model shows (a repeated
        // question, an over-long OCR line): measured, "这是汽车？" x12 loops
        // for 14 passes without a stop, and answers in 3 tokens with one.
        // The sentence terminator and the newline end the turn before the
        // loop starts; a reply that ends without punctuation is fine here.
        config.stop = {"。", "\n"};
        config.http_timeout_ms = 60000;
        // Fixed prompts in prefix-cache order (vlm_prompts.hpp): the shared
        // system prompt, the frames, then the task text and the question.
        // No memory: the 1B model copies "Recent turns" instead of looking.
        config.system_prompt = vlm_system_prompt();
        config.user_parts = [](const InferenceRequest& request, std::string& before,
                               std::string& after) {
            const VlmPlan plan = plan_vlm(request.event.text.c_str());
            before.clear();
            after = plan.after;
            return true;
        };
        // Classification steps are constrained to the taxonomy's labels.
        config.response_format = [](const InferenceRequest& request) {
            const VlmPlan plan = plan_vlm(request.event.text.c_str());
            if (plan.schema.empty()) return std::string();
            return R"({"type":"json_schema","json_schema":{"name":"scene","schema":)" + plan.schema + "}}";
        };
        soc_vlm = std::make_unique<openai::CurlChatInferenceEngine>(config);
        // One 448x448 tile per frame, as the production build is compiled
        // for; the motion task gets the frame of a second ago first.
        soc_vlm->set_image_lookup([&sim_ptr](std::uint32_t event_id) {
            std::vector<claude::ImageInput> images;
            if (sim_ptr == nullptr) return images;
            for (const FramePtr& frame : sim_ptr->soc().vlm_frames(event_id)) {
                if (!frame || frame->rgb.empty()) continue;
                std::vector<std::uint8_t> tile;
                resize_nearest_rgb(frame->rgb.data(), frame->width, frame->height, 448, tile);
                images.push_back({"image/jpeg", base64_encode(encode_jpeg(tile.data(), 448, 448, 85))});
            }
            return images;
        });
        backends.local_model = soc_vlm.get();
        backends.local_timing.target.vit_ms = static_cast<SimTime>(o.soc_vlm_vit_ms);
        backends.local_timing.target.prefill_tokens_per_s = o.soc_vlm_prefill_tps;
        backends.local_timing.target.decode_tokens_per_s = o.soc_vlm_tps;
        char timing[200];
        std::snprintf(timing, sizeof(timing),
                      "目标计时：ViT %d ms/帧，预填充 %.0f tok/s，生成 %.0f tok/s%s",
                      o.soc_vlm_vit_ms, o.soc_vlm_prefill_tps, o.soc_vlm_tps,
                      o.soc_vlm_watch ? "；watch 模式每秒编码一帧" : "");
        log(0, "SoC", "本地图文模型 " + vlm_url + "（InternVL3.5-1B W4A16 对齐：单块 448、2k 上下文、"
                         "固定提示+前缀缓存；" + timing + "）");
    }
#else
    if (!o.soc_vlm.empty()) {
        std::cerr << "built without libcurl: no --soc-vlm\n";
        return 2;
    }
#endif

    GlassesConfig config;
    config.seed = o.seed;
    config.lockstep = o.fast;  // fast replays wait for host models in virtual time
    config.camera.mcu_fps = o.mcu_fps;
    config.camera.soc_fps = o.soc_fps;
    config.soc.prefer_phone = o.prefer_phone;
    config.soc.vlm_watch = o.soc_vlm_watch;
    if (!parse_ipc_transport(o.ipc, config.ipc.transport)) {
        std::cerr << "--ipc takes uart or shm\n";
        return 2;
    }

    // The MCU's tiny model: a real detector on the pixels, or annotations.
    std::unique_ptr<ITinyModel> tiny;
    std::string mcu_input = "64×48 灰度";
    if (!o.mcu_model.empty()) {
        auto detector = std::make_unique<OnnxPersonDetector>();
        if (!detector->open(o.mcu_model, error)) {
            std::cerr << "MCU 模型：" << error << '\n';
            return 2;
        }
        const int size = detector->input_size();
        apply_mcu_profile(config, o.mcu == "n6" ? McuProfile::stm32n6 : McuProfile::generic, size);
        config.camera.nn_size = size;
        VisionModelConfig vision;
        vision.threshold = static_cast<float>(o.mcu_threshold);
        vision.latency_ms = o.mcu_model_ms > 0 ? static_cast<SimTime>(o.mcu_model_ms)
                                               : config.tiny_model.latency_ms;
        log(0, "MCU", "小模型 " + o.mcu_model + "（输入 " + std::to_string(size) + "×" +
                         std::to_string(size) + " RGB，阈值 " + std::to_string(vision.threshold).substr(0, 4) +
                         "，虚拟延迟 " + std::to_string(vision.latency_ms) + " ms）：人来自画面像素，其余类别来自标注");
        tiny = std::make_unique<VisionTinyModel>(std::move(detector), o.seed, vision, config.tiny_model);
        mcu_input = std::to_string(size) + "² RGB";
    } else {
        apply_mcu_profile(config, o.mcu == "n6" ? McuProfile::stm32n6 : McuProfile::generic);
        if (config.camera.nn_size > 0) {
            mcu_input = std::to_string(config.camera.nn_size) + "² RGB";
        }
    }
    if (o.mcu == "n6") {
        log(0, "MCU", "STM32N6 配置：DCMIPP NN 通路 + Neural-ART 功耗估算（见 docs/mcu-perception.md）");
    }
    std::unique_ptr<ISceneModel> scene;
    if (!o.soc_model.empty()) {
        auto detector = std::make_unique<OnnxPersonDetector>();
        if (!detector->open(o.soc_model, error)) {
            std::cerr << "SoC 模型：" << error << '\n';
            return 2;
        }
        std::unique_ptr<PaddleOcr> ocr;
        if (!o.ocr_dir.empty()) {
            ocr = std::make_unique<PaddleOcr>();
            if (!ocr->open(o.ocr_dir + "/ch_PP-OCRv4_det_infer.onnx",
                           o.ocr_dir + "/ch_PP-OCRv4_rec_infer.onnx",
                           o.ocr_dir + "/ppocr_keys_v1.txt", error)) {
                std::cerr << "OCR：" << error << '\n';
                return 2;
            }
        }
        log(0, "SoC", "中模型 " + o.soc_model + "（输入 " + std::to_string(detector->input_size()) +
                         "，" + std::to_string(detector->spec().num_classes) + " 类）" +
                         (ocr ? "+ PP-OCRv4 读字" : "，文字来自标注") + "；认脸仍来自标注");
        auto vision = std::make_unique<VisionSceneModel>(std::move(detector), config.scene_model_ms,
                                                         0.5f, std::move(ocr));
        for (const auto& r : o.ocr_ignore) {
            vision->add_ocr_ignore(r[0], r[1], r[2], r[3]);
        }
        scene = std::move(vision);
    }
    config.font = o.font;
    if (!o.panel.empty()) {
        if (!load_panel_json(o.panel, config.panel, error)) {
            std::cerr << "--panel: " << error << '\n';
            return 2;
        }
    }
    GlassesSimulator sim(config, backends, log, std::move(tiny), std::move(scene));
    sim_ptr = &sim;
    if (endpoint) {
        // "开始跑步" said to the glasses: the connected phone records the run.
        link::LinkEndpoint* e = endpoint.get();
        link::LinkRemote* r = remote.get();
        sim.set_workout_remote([e, r, log, &sim](const std::string& command) {
            if (!r->connected() || !e->send(link::soc_action_frame("workout", command))) return false;
            log(sim.now(), "眼镜→手机", "跑步命令：" + command);
            return true;
        });
    }
    if (!o.notify_rules.empty()) {
        std::ifstream in(o.notify_rules);
        std::stringstream text;
        text << in.rdbuf();
        claude::json::Value v;
        link::NotifyRules rules = link::NotifyRules::defaults();
        if (!in || !claude::json::parse(text.str(), v, error) || !link::read_notify_rules(v, rules)) {
            std::cerr << "--notify-rules: cannot read " << o.notify_rules << " " << error << '\n';
            return 2;
        }
        sim.set_notify_rules(rules);
        log(0, "通知", "过滤规则：" + o.notify_rules);
    }
    if (!o.imu.empty()) {
        ImuScript imu;
        if (!load_imu_json(o.imu, imu, error)) {
            std::cerr << error << '\n';
            return 2;
        }
        log(0, "IMU", "6 轴 IMU 仿真：" + o.imu + "（" + std::to_string(imu.rate_hz) + " Hz，" +
                         std::to_string(imu.segments.size()) + " 段，" + std::to_string(imu.samples.size()) +
                         " 个录制采样）");
        sim.set_imu(std::move(imu));
    }
    if (!o.sensors.empty()) {
        std::vector<SensorSpec> specs;
        if (!load_sensors_json(o.sensors, specs, error)) {
            std::cerr << error << '\n';
            return 2;
        }
        for (const SensorSpec& spec : specs) {
            if (sim.add_sensor(spec, error) == nullptr) {
                std::cerr << "--sensors: " << error << '\n';
                return 2;
            }
            log(0, "传感器", std::string(sensor_domain_zh(spec.domain)) + " 传感器：" + spec.id + "（" + spec.name +
                             "，" + std::to_string(spec.period_ms) + " ms）");
        }
    }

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

    sim.set_perception_observer([&](const PerceptionResult& result) {
#if defined(AGENT_HAVE_SDL3)
        if (win != nullptr) win->set_perception(result);
#endif
        if (view == nullptr) return;
        std::string boxes = "[";
        for (std::size_t i = 0; i < result.box_count; ++i) {
            const PerceptionBox& b = result.boxes[i];
            if (i != 0) boxes += ',';
            boxes += "[" + std::to_string(b.x0) + "," + std::to_string(b.y0) + "," +
                     std::to_string(b.x1) + "," + std::to_string(b.y1) + "," +
                     std::to_string(b.score) + ",";
            json::append_string(boxes, box_tag(b));
            boxes += "]";
        }
        boxes += "]";
        view->publish_event("{\"type\":\"det\",\"t\":" + std::to_string(result.t) + ",\"label\":\"" +
                            label_name(result.label) + "\",\"score\":" + std::to_string(result.score) +
                            ",\"boxes\":" + boxes + "}");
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
        if (!sim.load_scenario(o.scenario, scenario, error)) {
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
            if (sim.load_scenario(line.substr(6), s, error)) {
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
    SimTime last_notify_stats = 0;
    std::uint32_t published_panel = ~0u;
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
            // Per-app notification counts for the phone's settings, when they change.
            if (endpoint->connected() && sim.now() - last_notify_stats > 5000 && sim.take_notify_stats_changed()) {
                endpoint->send(link::notify_stats_frame(sim.notify().filter()));
                last_notify_stats = sim.now();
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
                "\"listening\":%s,\"tiers\":{\"soc\":%u,\"phone\":%u,\"cloud\":%u,\"offline\":%u}",
                config.camera.fps, o.mcu_fps, o.soc_fps, sim.camera().mcu_frames(),
                sim.camera().soc_frames(), m.inferences,
                now > 0 ? 100.0 * static_cast<double>(m.busy_ms) / static_cast<double>(now) : 0.0,
                m.triggers, s.boots, s.resumes, s.scenes,
                now > 0 ? 100.0 * static_cast<double>(s.awake_ms) / static_cast<double>(now) : 0.0,
                p.average_mw(now), p.battery_hours(now),
                listening_since != 0 && now - listening_since < 4000 ? "true" : "false",
                tiers.count(Escalation::local), tiers.count(Escalation::phone),
                tiers.count(Escalation::cloud), tiers.count(Escalation::automatic));
            std::string status = "{\"type\":\"status\",\"t\":" + std::to_string(now) + ",\"soc\":\"" +
                                 soc_power_name(sim.soc().power()) + "\",\"agent\":\"" +
                                 to_string(sim.soc().agent_state()) + "\",\"link\":";
            json::append_string(status, link_label);
            status += ",\"mcu_input\":";
            json::append_string(status, mcu_input);
            status += ",\"source\":";
            json::append_string(status, source_name);
            // The power rails as an object id -> mWh, so a rail a new piece
            // of hardware added shows up without a viewer change.
            status += ",\"rails\":{";
            bool first_rail = true;
            for (const RailSample& rail : p.samples()) {
                char entry[96];
                std::snprintf(entry, sizeof(entry), "%s\"%s\":%.4f", first_rail ? "" : ",", rail.id.c_str(),
                              rail.energy_mwh);
                status += entry;
                first_rail = false;
            }
            status += "}";
            status += ",\"scene\":";
            json::append_string(status, std::string(label_name(truth.label)) +
                                            (truth.detail.empty() ? "" : " " + truth.detail));
            status += numbers;
            const SimSnapshot snap = sim.snapshot();
            if (snap.imu) {
                // The IMU panel: verdict, features, and the last 4 s of samples
                // thinned to ~25 Hz (flat [x, y, z, x, y, z, ...] per sensor).
                status.pop_back();  // reopen the top-level object
                char head[320];
                std::snprintf(head, sizeof(head),
                              ",\"imu\":{\"activity\":\"%s\",\"zh\":\"%s\",\"conf\":%u,\"gps\":%.1f,"
                              "\"var\":%.3f,\"vib\":%.3f,\"per\":%.2f,\"cad\":%.2f,\"span\":%llu",
                              activity_id(snap.motion.activity), activity_zh(snap.motion.activity),
                              snap.motion.confidence, snap.gps_kmh, snap.motion_features.variation,
                              snap.motion_features.vibration, snap.motion_features.periodicity,
                              snap.motion_features.cadence_hz,
                              static_cast<unsigned long long>(kImuHistoryMs));
                char extra[400];
                const bool heard = snap.last_sound.type != SoundType::none;
                std::snprintf(extra, sizeof(extra),
                              ",\"worn\":%s,\"ambient\":\"%s\",\"sound\":\"%s%s\",\"sound_ago\":%lld,"
                              "\"head_rate\":%.2f,\"still_ms\":%llu,\"pitch\":%.1f,\"blurred\":%u,\"gazes\":%u",
                              snap.worn ? "true" : "false", ambient_zh(snap.ambient),
                              heard ? sound_dir_zh(snap.last_sound.dir) : "",
                              heard ? sound_type_zh(snap.last_sound.type) : "",
                              heard ? static_cast<long long>(snap.t) - static_cast<long long>(snap.last_sound.t) : -1LL,
                              static_cast<double>(snap.head.rate),
                              static_cast<unsigned long long>(snap.head.still_ms),
                              static_cast<double>(snap.head.pitch_deg), snap.blurred, snap.gazes);
                std::string a = ",\"a\":[", g = ",\"g\":[", ts = ",\"t\":[";
                const std::size_t stride =
                    static_cast<std::size_t>(std::max(1, snap.imu_rate_hz / 25));
                bool first = true;
                char num[96];
                for (std::size_t i = 0; i < snap.imu_recent.size(); i += stride) {
                    const ImuSample& x = snap.imu_recent[i];
                    const char* sep = first ? "" : ",";
                    std::snprintf(num, sizeof(num), "%s%.2f,%.2f,%.2f", sep, x.ax, x.ay, x.az);
                    a += num;
                    std::snprintf(num, sizeof(num), "%s%.3f,%.3f,%.3f", sep, x.gx, x.gy, x.gz);
                    g += num;
                    ts += sep + std::to_string(static_cast<long long>(snap.t) - static_cast<long long>(x.t));
                    first = false;
                }
                status += head + std::string(extra) + a + "]" + g + "]" + ts + "]}}";
            }
            // The notification panel (ANCS on the SoC, docs/phone-notify.md).
            status.pop_back();
            status += ",\"notify\":" + sim.notify_json() + ",\"ui\":" + sim.display().screen_json();
            // Every sensor plug-in's latest reading (sensors.hpp): the
            // non-IMU ones; the IMU panel above already has its details.
            status += ",\"sensors\":[";
            bool first_sensor = true;
            for (const SensorReading& r : snap.sensors) {
                if (r.id == "imu") continue;
                status += first_sensor ? "{\"id\":" : ",{\"id\":";
                first_sensor = false;
                json::append_string(status, r.id);
                status += ",\"name\":";
                json::append_string(status, r.name);
                status += ",\"display\":";
                json::append_string(status, r.display());
                status += ",\"text\":";
                json::append_string(status, r.text);
                char nums[160];
                std::snprintf(nums, sizeof(nums), ",\"value\":%.2f,\"count\":%u,\"t\":%llu}",
                              static_cast<double>(r.first()), static_cast<unsigned>(r.count),
                              static_cast<unsigned long long>(r.t));
                status += nums;
            }
            status += "]";
            // The micro-display: its pixels as the "oled" stream when they change, and the driver.
            const IPanel& panel = sim.panel();
            if (enc != nullptr && panel.stats().version != published_panel && sim.panel_frame()) {
                published_panel = panel.stats().version;
                enc->submit("oled", sim.panel_frame(), false);
            }
            const IPanel::Stats& ps = panel.stats();
            char pnum[400];
            std::snprintf(pnum, sizeof(pnum),
                          ",\"panel\":{\"on\":%s,\"apl\":%.4f,\"mw\":%.1f,\"presents\":%u,\"windows\":%u,"
                          "\"full\":%u,\"kb\":%.1f,\"link_ms\":%.2f,\"win\":[%d,%d,%d,%d],\"version\":%u,"
                          "\"font\":%s,\"name\":",
                          panel.on() ? "true" : "false", panel.apl(), panel.power_mw(), ps.presents, ps.windows, ps.full,
                          static_cast<double>(ps.bytes) / 1024.0, ps.link_ms, ps.last_x, ps.last_y, ps.last_w, ps.last_h,
                          ps.version, sim.rasterizer().has_font() ? "true" : "false");
            status += pnum;
            json::append_string(status, panel.spec().name);
            status += ",\"trace\":[";
            bool first_cmd = true;
            for (const std::string& c : panel.trace()) {
                if (!first_cmd) status += ",";
                first_cmd = false;
                json::append_string(status, c);
            }
            status += "]}}";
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
