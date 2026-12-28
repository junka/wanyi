// AI glasses simulator: MCU (FreeRTOS) + SoC (Linux) sharing one MIPI
// camera, with the phone and the cloud as optional backends, and a local
// web viewer showing what the wearer sees with the glasses display on top.
// See docs/glasses-sim.md.
//
//   wanyi_glasses_sim --session FILE.tar [--once] [--width N] [--mcu-fps N] [--soc-fps N]
//                     [--mcu generic|n6] [--mcu-model FILE.onnx] [--mcu-model-ms N]
//                     [--mcu-threshold F] [--soc-model FILE.onnx] [--ocr-dir DIR]
//                     [--ocr-ignore X0,Y0,X1,Y1]...
//                     [--soc-vlm [URL]] [--soc-vlm-dir DIR] [--llama-server PATH]
//                     [--soc-vlm-vit-ms N] [--soc-vlm-prefill-tps N] [--soc-vlm-tps N]
//                     [--soc-vlm-watch] [--soc-vlm-max-tokens N] [--panel FILE.json]
//                     [--phone-sim FILE.json] [--notify-rules FILE.json]
//                     [--fast] [--speed N] [--until SEC] [--loop [N]]
//                     [--view [PORT]] [--open] [--window] [--font FILE] [--shot SEC:FILE]...
//                     [--phone] [--port N] [--pair-code CODE] [--no-mdns]
//                     [--name NAME] [--state DIR]
//                     [--cloud claude|openai] [--cloud-model M] [--cloud-url URL]
//                     [--cloud-max-tokens N] [--prefer phone|cloud] [--seed N] [--no-apps]
//
// The run's data — the camera video, IMU, sensors, phone location, navigation,
// app network, notifications and the scenario script — all comes from one
// session bundle (session_bundle.hpp, docs/session-bundle.md); there are no
// per-input flags.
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
#include "phone_agent.hpp"
#include "phone_sim.hpp"
#include "vlm_prompts.hpp"
#include "imu.hpp"
#include "person_detector.hpp"
#include "plugin_loader.hpp"
#include "sample_apps.hpp"
#include "app_permissions.hpp"
#include "app_process.hpp"
#include "app_network.hpp"
#include "location_replay.hpp"
#include "navigation_replay.hpp"
#include "session_bundle.hpp"
#include "video_encoder.hpp"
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
#include <dirent.h>
#include <climits>
#include <unistd.h>
#include <algorithm>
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
    // A recorded session as one tar (session_bundle.hpp): its manifest fills
    // the video, IMU, sensors, location, navigation, network and scenario
    // inputs below unless the matching flag overrides one.
    std::string session;  // required: every input comes from this bundle
    bool loop = true;     // the camera video loops (--once plays it once)
    // --loop N: replay the whole bundle N times (0: forever), rebuilding the
    // simulator each round so virtual time and every node start from zero.
    int rounds = 1;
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
    std::string panel;    // the micro-display part (JSON, docs/hud-ui.md)
    std::string ipc = "uart";  // uart | shm (docs/glasses-sim.md)
    std::string phone_sim;  // an in-process phone with JSON sensors (docs/phone-context.md)
    std::string notify_rules;  // ANCS notification filter rules (docs/phone-notify.md)
    bool fast = false;
    double speed = 1.0;
    double until_s = 0;
    int view_port = -1;  // -1: no viewer.
    bool open_browser = false;
    bool window = false;  // Native SDL3 window.
    std::string font;
    std::vector<std::pair<double, std::string>> shots;  // --shot SEC:FILE
    bool phone = false;
    // A simulated phone service in this process: its own endpoint answers the
    // SoC over the real link protocol (docs/session-bundle.md).
    bool phone_service = false;
    // The simulated phone's maps: a real phone_maps session over the mock map
    // provider runs in-process, so "导航到 X" plans and drives navigation the
    // way a product phone does (no built-in route). On by default.
    bool phone_maps = true;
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
    // Process-mode apps: the camera is the one grant the CLI can make a
    // decision about without asking the app (--app-camera).
    bool app_camera = false;
    // App plugins (.so) to load: a file (--plugin) or every .so in a directory
    // (--plugin-dir). Loaded after the built-in sample apps, before start().
    std::vector<std::string> plugins;
    std::string plugin_dir;
    // Process-mode apps (docs/app-host.md §12.2): programs, not .so files. Each
    // is fork/exec'd and reached only through the channel (--app FILE), or
    // every executable in a directory (--app-dir DIR).
    std::vector<std::string> app_programs;
    std::string app_dir;
    // Whether the matching flag was given, so a session's manifest only fills
    // what the command line did not say.
    bool width_set = false, mcu_fps_set = false, soc_fps_set = false;
};

bool parse(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool v = i + 1 < argc;
        if (a == "--session" && v) o.session = argv[++i];
        else if (a == "--once") o.loop = false;
        else if (a == "--loop") {
            // --loop: forever; --loop N (N >= 1): that many rounds.
            o.rounds = 0;
            if (v && argv[i + 1][0] != '-') {
                const int n = std::atoi(argv[++i]);
                o.rounds = n > 0 ? n : 0;
            }
        }
        else if (a == "--width" && v) o.width = std::atoi(argv[++i]), o.width_set = true;
        else if (a == "--mcu-fps" && v) o.mcu_fps = static_cast<std::uint32_t>(std::atoi(argv[++i])), o.mcu_fps_set = true;
        else if (a == "--soc-fps" && v) o.soc_fps = static_cast<std::uint32_t>(std::atoi(argv[++i])), o.soc_fps_set = true;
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
        else if (a == "--phone-service") o.phone_service = true;
        else if (a == "--no-phone-maps") o.phone_maps = false;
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
        else if (a == "--plugin" && v) o.plugins.emplace_back(argv[++i]);
        else if (a == "--plugin-dir" && v) o.plugin_dir = argv[++i];
        else if (a == "--app" && v) o.app_programs.emplace_back(argv[++i]);
        else if (a == "--app-dir" && v) o.app_dir = argv[++i];
        else if (a == "--app-camera") o.app_camera = true;
        else return false;
    }
    if (o.open_browser && o.view_port < 0) o.view_port = 8090;
    return o.speed > 0 && o.width >= 64 && o.mcu_fps > 0 && o.soc_fps > 0 &&
           (o.mcu == "generic" || o.mcu == "n6") &&
           !(o.fast && (o.view_port >= 0 || o.window)) &&
           // --fast replays one run in virtual time; a loop is a live replay.
           !(o.rounds != 1 && o.fast) &&
           // One phone at a time: a real one, a JSON one, or the service.
           !(o.phone_service && (o.phone || !o.phone_sim.empty()));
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

// notifications.jsonl (session_bundle.hpp) -> scenario steps for the ANCS
// path: a notification, a call (with its end), a clock change, or a wear
// change. `t` is seconds:
//
//   {"t":2,"type":"notify","app":"com.tencent.xin","category":"social",
//    "title":"张三","message":"晚上一起吃饭吗"}
//   {"t":14,"type":"call","name":"妈妈","seconds":7,"answered":false}
//   {"t":30,"type":"clock","time":"23:30"}
//   {"t":45,"type":"wear","worn":false}
bool parse_notifications_jsonl(const std::string& text, Scenario& scenario, std::string& error) {
    scenario = Scenario{};
    std::istringstream in(text);
    std::string line;
    int line_no = 0;
    SimTime last = 0;
    while (std::getline(in, line)) {
        ++line_no;
        const std::size_t begin = line.find_first_not_of(" \t\r");
        if (begin == std::string::npos || line[begin] == '#') continue;
        json::Value v;
        std::string why;
        if (!json::parse(line.substr(begin), v, why)) {
            error = "line " + std::to_string(line_no) + ": " + why;
            return false;
        }
        if (v.kind != json::Value::Kind::object) {
            error = "line " + std::to_string(line_no) + ": not an object";
            return false;
        }
        SimTime t = 0;
        if (const json::Value* tv = v.get("t"); tv != nullptr && tv->kind == json::Value::Kind::number) {
            t = static_cast<SimTime>(std::max(0.0, tv->number) * 1000.0 + 0.5);
        }
        last = std::max(last, t);
        const std::string type = v.get("type") != nullptr ? v.get("type")->str() : "notify";
        const auto str = [&v](const char* key) {
            const json::Value* f = v.get(key);
            return f != nullptr ? f->str() : std::string();
        };
        ScenarioStep step;
        step.t = t;
        step.line = line_no;
        if (type == "notify") {
            const std::string app = str("app");
            const std::string category = str("category");
            const std::string title = str("title");
            const std::string message = str("message");
            if (app.empty() || category.empty()) {
                error = "line " + std::to_string(line_no) + ": notify needs app and category";
                return false;
            }
            step.command = "notify";
            step.args = app + " " + category + " " + title + " | " + message;
        } else if (type == "call") {
            const std::string name = str("name");
            if (name.empty()) {
                error = "line " + std::to_string(line_no) + ": call needs a name";
                return false;
            }
            double seconds = 8;
            if (const json::Value* s = v.get("seconds"); s != nullptr && s->kind == json::Value::Kind::number) {
                seconds = s->number;
            }
            bool answered = false;
            if (const json::Value* a = v.get("answered"); a != nullptr && a->kind == json::Value::Kind::boolean) {
                answered = a->boolean;
            }
            char tail[48];
            std::snprintf(tail, sizeof(tail), "%.1f%s", seconds, answered ? " answered" : "");
            step.command = "call";
            step.args = name + " " + tail;
        } else if (type == "clock") {
            const std::string time = str("time");
            if (time.empty()) {
                error = "line " + std::to_string(line_no) + ": clock needs a time (HH:MM)";
                return false;
            }
            step.command = "clock";
            step.args = time;
        } else if (type == "wear") {
            const json::Value* w = v.get("worn");
            step.command = "wear";
            step.args = (w != nullptr && w->kind == json::Value::Kind::boolean && w->boolean) ? "on" : "off";
        } else {
            error = "line " + std::to_string(line_no) + ": unknown type \"" + type +
                    "\" (notify, call, clock, wear)";
            return false;
        }
        scenario.steps.push_back(std::move(step));
    }
    scenario.end = last;
    return true;
}

// Removes a session's temp directory and the files written into it.
void remove_session_temp(const std::string& dir) {
    if (dir.empty()) return;
    if (DIR* d = ::opendir(dir.c_str())) {
        while (dirent* e = ::readdir(d)) {
            const std::string name = e->d_name;
            if (name == "." || name == "..") continue;
            ::unlink((dir + "/" + name).c_str());
        }
        ::closedir(d);
    }
    ::rmdir(dir.c_str());
}

// Every executable file in `dir`, sorted: the process-mode apps of an install
// (docs/app-host.md §12.2). A directory of programs, not of .so files -- the
// two loader paths are deliberately separate (--plugin vs --app-dir).
std::vector<std::string> app_programs_in(const std::string& dir, std::string& error) {
    std::vector<std::string> programs;
    DIR* d = ::opendir(dir.c_str());
    if (d == nullptr) {
        error = "cannot open directory " + dir;
        return programs;
    }
    while (dirent* e = ::readdir(d)) {
        const std::string name = e->d_name;
        if (name == "." || name == "..") continue;
        const std::string path = dir + "/" + name;
        struct stat info {};
        if (::stat(path.c_str(), &info) != 0) continue;
        if (!S_ISREG(info.st_mode)) continue;
        if (::access(path.c_str(), X_OK) != 0) continue;
        programs.push_back(path);
    }
    ::closedir(d);
    std::sort(programs.begin(), programs.end());
    return programs;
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
                  << " --session FILE.tar [--once] [--width N] [--mcu-fps N] [--soc-fps N]"
                     " [--mcu generic|n6] [--mcu-model FILE.onnx] [--mcu-model-ms N] [--mcu-threshold F]"
                     " [--soc-model FILE.onnx] [--ocr-dir DIR] [--ocr-ignore X0,Y0,X1,Y1]..."
                     " [--soc-vlm [URL]] [--soc-vlm-dir DIR] [--llama-server PATH]"
                     " [--soc-vlm-vit-ms N] [--soc-vlm-prefill-tps N] [--soc-vlm-tps N] [--soc-vlm-watch]"
                     " [--soc-vlm-max-tokens N] [--panel FILE.json]"
                     " [--phone-sim FILE.json] [--notify-rules FILE.json]"
                     " [--fast] [--speed N] [--until SEC] [--loop [N]] [--view [PORT]] [--open]"
                     " [--phone | --phone-service] [--no-phone-maps] [--port N] [--pair-code CODE] [--no-mdns] [--name NAME] [--state DIR]"
                     " [--cloud claude|openai] [--cloud-model M] [--cloud-url URL] [--cloud-max-tokens N]"
                     " [--prefer phone|cloud] [--seed N] [--no-apps] [--plugin FILE.so] [--plugin-dir DIR]"
                     " [--app FILE] [--app-dir DIR] [--app-camera]\n"
                     " [--window] [--font FILE]\n"
                     "The simulation's data (video, IMU, sensors, location, navigation, network,\n"
                     "notifications, scenario) comes from the session bundle; see docs/session-bundle.md.\n"
                     "(--fast cannot be combined with --view, --window or --loop)\n"
                     "--loop [N]: replay the bundle N times (no N: forever); each round\n"
                     "starts the clock and every node from zero. /quit stops it.\n";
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

    // A recorded session (session_bundle.hpp): the one place the run's data
    // comes from. There is no per-input flag any more; a manifest may name
    // only the members it has. The video and the scenario go to a temp file
    // (ffmpeg and the scenario loader read by name); the other members are
    // parsed straight from memory.
    if (o.session.empty()) {
        std::cerr << "需要 --session FILE.tar：仿真的全部输入都来自一个会话包，见 docs/session-bundle.md\n";
        return 2;
    }
    SessionBundle session;
    if (!load_session_tar(o.session, session, error)) {
        std::cerr << "--session: " << error << '\n';
        return 2;
    }
    std::shared_ptr<const AppNetwork> app_network;
    LocationReplay location_replay;
    NavigationReplay navigation_replay;
    ImuScript session_imu;
    bool have_imu = false;
    std::vector<SensorSpec> session_sensors;
    std::string video_path;          // where ffmpeg reads the camera from
    std::string video_in_bundle;     // the member, for the log
    std::string notifications_text;  // notifications.jsonl, if the session has one
    std::string scenario_path;       // the scenario script, written out for its parser
    std::string notify_rules_path;   // rules from the bundle, unless --notify-rules
    std::string phone_sim_path;      // phone from the bundle, unless --phone-sim
    std::string session_tmp_dir;
    {
        const SessionManifest& m = session.manifest;
        log(0, "会话", "会话包 " + o.session + (m.name.empty() ? "" : "（" + m.name + "）"));
        if (m.duration_s > 0 && o.until_s == 0) o.until_s = m.duration_s;
        if (o.seed == 1) o.seed = m.seed;
        if (!o.width_set) o.width = m.camera.width;
        if (!o.mcu_fps_set) o.mcu_fps = m.camera.mcu_fps;
        if (!o.soc_fps_set) o.soc_fps = m.camera.soc_fps;
        // A helper that writes a member to the session's temp directory.
        const auto write_member = [&](const std::string& member, const std::string& name) -> std::string {
            const std::string* bytes = session.file(member);
            if (bytes == nullptr) return {};
            if (session_tmp_dir.empty()) {
                char dir[] = "/tmp/wanyi-session-XXXXXX";
                if (::mkdtemp(dir) == nullptr) return {};
                session_tmp_dir = dir;
            }
            const std::string path = session_tmp_dir + "/" + name;
            std::FILE* f = std::fopen(path.c_str(), "wb");
            if (f == nullptr) return {};
            std::fwrite(bytes->data(), 1, bytes->size(), f);
            std::fclose(f);
            return path;
        };
        if (!m.video.empty()) {
            const std::string suffix =
                m.video.size() > 5 && m.video.compare(m.video.size() - 5, 5, ".h264") == 0 ? ".h264" : ".bin";
            video_path = write_member(m.video, "camera" + suffix);
            if (video_path.empty()) {
                std::cerr << "--session: cannot write the video member " << m.video << '\n';
                return 2;
            }
            video_in_bundle = m.video;
        }
        if (!m.scenario.empty()) {
            scenario_path = write_member(m.scenario, "scenario.txt");
            if (scenario_path.empty()) {
                std::cerr << "--session: cannot write the scenario member " << m.scenario << '\n';
                return 2;
            }
        }
        if (const std::string* bytes = session.file(m.imu)) {
            if (!parse_imu_json(*bytes, session_imu, error)) {
                std::cerr << "--session: " << error << '\n';
                return 2;
            }
            have_imu = true;
        }
        if (const std::string* bytes = session.file(m.sensors)) {
            if (!parse_sensors_json(*bytes, session_sensors, error)) {
                std::cerr << "--session: " << error << '\n';
                return 2;
            }
        }
        if (const std::string* bytes = session.file(m.location)) {
            if (!location_replay.parse_jsonl(*bytes, error)) {
                std::cerr << "--session: " << error << '\n';
                return 2;
            }
            log(0, "定位", "会话定位：" + std::to_string(location_replay.fixes()) + " 个位置点");
        }
        if (const std::string* bytes = session.file(m.navigation)) {
            if (!navigation_replay.parse_jsonl(*bytes, error)) {
                std::cerr << "--session: " << error << '\n';
                return 2;
            }
            log(0, "导航", "会话导航：" + std::to_string(navigation_replay.events().size()) + " 条事件");
        }
        if (const std::string* bytes = session.file(m.network)) {
            auto network = std::make_shared<AppNetwork>();
            if (!network->parse_jsonl(*bytes, error)) {
                std::cerr << "--session: " << error << '\n';
                return 2;
            }
            log(0, "网络", "会话 App 网络包：" + std::to_string(network->exchanges().size()) + " 条");
            app_network = std::move(network);
        }
        if (const std::string* bytes = session.file(m.notifications)) notifications_text = *bytes;
        // Configuration members: a matching flag still wins over the bundle.
        if (o.notify_rules.empty() && !m.notify_rules.empty()) {
            notify_rules_path = write_member(m.notify_rules, "notify_rules.json");
            if (notify_rules_path.empty()) {
                std::cerr << "--session: cannot write the notify_rules member " << m.notify_rules << '\n';
                return 2;
            }
        }
        if (o.phone_sim.empty() && !m.phone.empty()) {
            phone_sim_path = write_member(m.phone, "phone.json");
            if (phone_sim_path.empty()) {
                std::cerr << "--session: cannot write the phone member " << m.phone << '\n';
                return 2;
            }
        }
        if (!video_in_bundle.empty()) log(0, "会话", "视频取自会话包：" + video_in_bundle);
    }
    // Optional phone link (the SoC's Wi-Fi).
    std::unique_ptr<link::FilePairingStore> pairings;
    std::unique_ptr<link::LinkEndpoint> endpoint;
    std::unique_ptr<link::LinkAdvertiser> advertiser;
    std::unique_ptr<link::LinkRemote> remote;
    std::unique_ptr<link::LinkTaskRouter> link_router;
    std::unique_ptr<link::LinkInferenceEngine> link_inference;
    GlassesSimulator* sim_ptr = nullptr;
    location_replay.set_clock([&sim_ptr] { return sim_ptr != nullptr ? sim_ptr->now() : SimTime{0}; });
    SocBackends backends;
    // One 448x448 JPEG tile for a visual event (the vision policy's frame
    // gate), shared by every path that shows a model the frame: the SoC's
    // direct cloud model, the in-process phone's cloud model, the link's
    // image source (--phone, --phone-service) and the real phone's engine.
    auto event_image = [&sim_ptr](std::uint32_t event_id, link::RequestImageData& out) {
        if (sim_ptr == nullptr) return false;
        return sim_ptr->soc().event_image(event_id, out);
    };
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
        // Frames for visual events travel inside the infer frame (optional
        // image member); the phone hands them to its model.
        link_inference->set_image_source([&event_image](const InferenceRequest& request,
                                                        link::RequestImageData& out) {
            return event_image(request.event.id, out);
        });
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
                } else if (message.type == "nav_routes" || message.type == "nav_route" ||
                           message.type == "nav_fix" || message.type == "nav_guide") {
                    // A phone's navigation frame (phone_maps): the alternatives,
                    // the chosen route, a position fix, or a turn guide. All four
                    // go through the one decoder (GlassesSimulator::remote_nav_message
                    // -> link::decode_nav_frame) the in-process phone_maps session's
                    // frames use too, so a linked phone and the simulated one cannot
                    // drift.
                    sim_ptr->remote_nav_message(message.json);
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

    auto event_images = [&event_image](std::uint32_t event_id) {
        std::vector<claude::ImageInput> out;
        link::RequestImageData image;
        if (event_image(event_id, image)) out.push_back({"image/jpeg", image.base64});
        return out;
    };

    // Optional direct cloud access from the SoC.
    // Two engines for two paths that must not be confused:
    //   cloud      the SoC's own cloud model; it is shown the frame for the
    //              requests about what the wearer sees (see images below).
    //   phone_cloud the phone's cloud model (--phone-service forwards to it,
    //              --phone-sim runs in-process). It gets the frame the SoC
    //              forwards for a visual event (same policy gate).
    std::unique_ptr<IInferenceEngine> cloud;
    std::unique_ptr<IInferenceEngine> phone_cloud;
#if !defined(AGENT_HAVE_CURL)
    auto set_cloud_image_lookup = [](IInferenceEngine*, auto) {};
#endif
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
        // Frames for the requests about what the wearer sees (set_image_lookup
        // below); the model is only shown one for a visual event.
        config.vision = true;
        config.boundaries = link::boundary_prompt(link::glasses_capabilities());
        cloud = std::make_unique<openai::CurlChatInferenceEngine>(config);
        openai::ChatConfig phone_config = config;
        // The phone's model can be shown the frame the SoC forwards over the
        // link (visual events only, same policy gate); its lookup is set below.
        phone_config.vision = true;
        phone_cloud = std::make_unique<openai::CurlChatInferenceEngine>(phone_config);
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
        // Claude has no vision switch; it only gets images through the lookup
        // set below for the phone path.
        phone_cloud = std::make_unique<claude::ClaudeInferenceEngine>(config);
        log(0, "云端", "Claude：" + config.model);
    } else if (!o.cloud.empty()) {
        std::cerr << "--cloud takes claude or openai\n";
        return 2;
    }
    auto set_cloud_image_lookup = [&o](IInferenceEngine* engine, auto lookup) {
        if (engine == nullptr) return;
        if (o.cloud == "openai") {
            static_cast<openai::CurlChatInferenceEngine*>(engine)->set_image_lookup(std::move(lookup));
        } else if (o.cloud == "claude") {
            static_cast<claude::ClaudeInferenceEngine*>(engine)->set_image_lookup(std::move(lookup));
        }
    };
    if (cloud) {
        set_cloud_image_lookup(cloud.get(), event_images);
    }
    // The phone's cloud copy gets its lookup where its path is wired below:
    // over the link's bounded image store (phone-service) or the SoC frames
    // (in-process phone-sim).
#endif
    backends.cloud = cloud.get();

    // A simulated phone service: the SoC talks to it over the real link
    // protocol (its own endpoint), and the phone answers as its own agent --
    // phone sensors by scene, the phone's tools, local or cloud, and a
    // preprocessing hook. Nothing here is a direct function call between the
    // two sides, so a run exercises the protocol a real phone uses.
    std::unique_ptr<link::MemoryPairingStore> svc_soc_store;
    std::unique_ptr<link::MemoryPairingStore> svc_phone_store;
    std::unique_ptr<link::LinkEndpoint> svc_soc_link;    // the glasses' side
    std::unique_ptr<link::LinkEndpoint> svc_phone_link;  // the phone service's side
    std::unique_ptr<link::LinkRemote> svc_remote;
    std::unique_ptr<link::LinkTaskRouter> svc_router;
    std::unique_ptr<link::LinkInferenceEngine> svc_inference;
    std::unique_ptr<link::PhoneContextEngine> svc_context;  // unused; PhoneAgent owns it
    link::LinkImageStore svc_images;  // frames in flight over the link, in memory only
    std::unique_ptr<link::PhoneAgent> svc_agent;
    std::unique_ptr<link::PhoneRouter> svc_phone_router;
    std::unique_ptr<link::PhoneEngine> svc_phone_engine;
    std::unique_ptr<link::LinkService> svc_service;
    linux_port::StubInferenceEngine svc_local;
    if (o.phone_service) {
        // The glasses' side listens; the phone service connects to it, exactly
        // as a real phone would.
        svc_soc_store = std::make_unique<link::MemoryPairingStore>();
        svc_phone_store = std::make_unique<link::MemoryPairingStore>();
        link::LinkConfig soc_cfg;
        soc_cfg.role = link::LinkRole::soc;
        soc_cfg.device_id = "glasses-sim";
        soc_cfg.device_name = o.name;
        soc_cfg.port = 0;  // any free port on loopback
        soc_cfg.pairings = svc_soc_store.get();
        svc_soc_link = std::make_unique<link::LinkEndpoint>(soc_cfg);
        if (!svc_soc_link->start(error)) {
            std::cerr << error << '\n';
            return 1;
        }
        link::LinkConfig phone_cfg;
        phone_cfg.role = link::LinkRole::phone;
        phone_cfg.device_id = "phone-service";
        phone_cfg.device_name = "模拟手机";
        phone_cfg.host = "127.0.0.1";
        phone_cfg.port = svc_soc_link->status().port;
        phone_cfg.pairings = svc_phone_store.get();
        phone_cfg.pair_code = svc_soc_link->status().pair_code;
        svc_phone_link = std::make_unique<link::LinkEndpoint>(phone_cfg);
        if (!svc_phone_link->start(error)) {
            std::cerr << error << '\n';
            return 1;
        }
        // The phone does not run a model of its own: it forwards every request
        // to its cloud engine, so the wait for the model is off the device.
        // The phone's copy is not shown the glasses' frames: the link carries
        // text only, so neither does the phone's cloud path.
        svc_agent = std::make_unique<link::PhoneAgent>(
            svc_local, phone_cloud.get(), &location_replay, nullptr,
            [&log, &sim_ptr](const std::string& what) {
                log(sim_ptr != nullptr ? sim_ptr->now() : SimTime{0}, "手机服务", what);
            },
            [] { return std::string("模拟手机模型不可用"); });
        svc_agent->set_cloud_only(phone_cloud != nullptr);
        svc_phone_router = std::make_unique<link::PhoneRouter>(*svc_agent);
        svc_phone_engine = std::make_unique<link::PhoneEngine>(*svc_agent);
        // The phone's serving model reads the frame from the link's image
        // store by the glasses event id; nothing is persisted.
        set_cloud_image_lookup(phone_cloud.get(), link::link_image_lookup(svc_images));
        svc_service = std::make_unique<link::LinkService>(*svc_phone_link, *svc_phone_router,
                                                          *svc_phone_engine, nullptr, &svc_images);
        // The glasses: routing and inference forwarded over the link.
        svc_remote = std::make_unique<link::LinkRemote>(*svc_soc_link, 60000);
        svc_router = std::make_unique<link::LinkTaskRouter>(*svc_remote);
        svc_inference = std::make_unique<link::LinkInferenceEngine>(*svc_remote);
        svc_inference->set_image_source([&sim_ptr, &event_image](const InferenceRequest& request,
                                                                  link::RequestImageData& out) {
            return event_image(request.event.id, out);
        });
        backends.router = svc_router.get();
        backends.phone = svc_inference.get();
        backends.phone_up = [r = svc_remote.get()] { return r->connected(); };
        // pump runs on the SoC's millisecond tick: it drains the SoC side,
        // then the phone side answers and its results go back.
        backends.pump = [r = svc_remote.get(), service = svc_service.get(),
                         phone = svc_phone_link.get(), &sim_ptr, log] {
            r->pump([&sim_ptr, log](const link::LinkMessage& message) {
                if (message.type == "soc_input" && sim_ptr != nullptr) {
                    AgentEvent event;
                    std::string input_error;
                    if (link::read_soc_input(message.json, event, input_error)) {
                        log(sim_ptr->now(), "手机服务→眼镜", event.text.c_str());
                        sim_ptr->remote_input(event);
                    }
                }
            });
            link::LinkMessage message;
            while (phone->receive(message)) {
                service->handle(message);
            }
            service->poll();
        };
        backends.mirror = [e = svc_phone_link.get()](const std::string& frame) { e->send(frame); };
        log(0, "手机服务", "模拟手机服务已启动（回环链路，端口 " +
                               std::to_string(svc_soc_link->status().port) + "）");
    }

    // A phone in the process (no iPhone needed): its sensors from JSON, its
    // model the cloud engine when there is one (else the stub), with the
    // phone's sensor context added to every request the glasses delegate.
    JsonPhoneSensors phone_sensors;
    std::unique_ptr<linux_port::StubInferenceEngine> phone_stub;
    std::unique_ptr<link::PhoneContextEngine> phone_sim;
    // --phone links a real iPhone and --phone-service runs the simulated one
    // over the link; a JSON-only phone (flag or bundle) is then not used, so
    // the three never fight over `backends.phone`.
    const std::string phone_path =
        (o.phone || o.phone_service) ? std::string()
                                     : (o.phone_sim.empty() ? phone_sim_path : o.phone_sim);
    if (!phone_path.empty()) {
        if (!phone_sensors.load(phone_path, error)) {
            std::cerr << error << '\n';
            return 2;
        }
        phone_sensors.set_clock([&sim_ptr] { return sim_ptr != nullptr ? sim_ptr->now() : SimTime{0}; });
        // The phone's model: its own copy of the cloud engine (never shown the
        // glasses' frames), else the stub. Not the SoC's direct cloud engine.
        IInferenceEngine* inner = phone_cloud.get();
        if (inner == nullptr) {
            phone_stub = std::make_unique<linux_port::StubInferenceEngine>();
            inner = phone_stub.get();
        } else {
            // The simulated phone's cloud model sees the frame for visual
            // events (same gate as the direct-cloud path); the stub does not.
            set_cloud_image_lookup(phone_cloud.get(), event_images);
        }
        phone_sim = std::make_unique<link::PhoneContextEngine>(
            *inner, phone_sensors, [&log, &sim_ptr](const std::string& what) {
                std::string line = what;
                while (!line.empty() && line.back() == '\n') line.pop_back();
                for (std::size_t at; (at = line.find('\n')) != std::string::npos;) line.replace(at, 1, "；");
                log(sim_ptr != nullptr ? sim_ptr->now() : 0, "手机", line);
            });
        phone_sim->set_lookup(&phone_sensors);  // calendar / reminders / contacts from the JSON
        phone_sim->set_apps(&phone_sensors);    // open an app / go home from the JSON apps list
        backends.phone = phone_sim.get();
        backends.phone_up = [] { return true; };
        log(0, "手机", "仿真手机：" + phone_path + (phone_cloud ? "，模型用云端引擎" : "，模型用本地桩（--cloud 接真模型）"));
    } else if (location_replay.fixes() > 0 && !o.phone && !o.phone_service) {
        // A session with location but no phone-sim: the place, GPS speed and
        // course still reach the glasses' prompts through a phone context
        // engine (the clock comes from the location replay's own clock).
        // With --phone the linked iPhone speaks for itself, so none is made.
        IInferenceEngine* inner = phone_cloud.get();
        if (inner == nullptr) {
            phone_stub = std::make_unique<linux_port::StubInferenceEngine>();
            inner = phone_stub.get();
        } else {
            set_cloud_image_lookup(phone_cloud.get(), event_images);
        }
        phone_sim = std::make_unique<link::PhoneContextEngine>(
            *inner, location_replay, [&log, &sim_ptr](const std::string& what) {
                std::string line = what;
                while (!line.empty() && line.back() == '\n') line.pop_back();
                for (std::size_t at; (at = line.find('\n')) != std::string::npos;) line.replace(at, 1, "；");
                log(sim_ptr != nullptr ? sim_ptr->now() : 0, "手机", line);
            });
        backends.phone = phone_sim.get();
        backends.phone_up = [] { return true; };
        log(0, "手机", "会话定位作为手机上下文（" + std::to_string(location_replay.fixes()) + " 个位置点）");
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
    std::shared_ptr<ITinyModel> tiny;  // shared: a looped run keeps it across rounds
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
        tiny = std::make_shared<VisionTinyModel>(std::move(detector), o.seed, vision, config.tiny_model);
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
    std::shared_ptr<ISceneModel> scene;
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
        auto vision = std::make_shared<VisionSceneModel>(std::move(detector), config.scene_model_ms,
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
    // A run is one round; --loop replays it, rebuilding the simulator each
    // round on the same loaded models so virtual time and every node start
    // from zero. rounds == 1 (the default) runs once.
    for (int round = 0; round < (o.rounds > 0 ? o.rounds : INT_MAX); ++round) {
    if (round > 0) log(0, "循环", "第 " + std::to_string(round + 1) + " 轮");
    auto sim = std::make_unique<GlassesSimulator>(config, backends, log, std::move(tiny), std::move(scene));
    sim_ptr = sim.get();
    // The simulated phone's maps: a real phone_maps session over the mock
    // provider, so "导航到 X" plans and drives navigation in-process. It is not
    // used when a real iPhone (--phone) or an out-of-process phone service
    // (--phone-service) provides the maps (they send nav frames over the link),
    // nor when the session bundle carries its own recorded navigation (that
    // bundle is the phone then, and two phones would fight over the route).
    if (o.phone_maps && !o.phone && !o.phone_service && navigation_replay.events().empty()) {
        sim->enable_phone_maps();
    }
    if (endpoint) {
        // "开始跑步" said to the glasses: the connected phone records the run.
        link::LinkEndpoint* e = endpoint.get();
        link::LinkRemote* r = remote.get();
        sim->set_workout_remote([e, r, log, &sim](const std::string& command) {
            if (!r->connected() || !e->send(link::soc_action_frame("workout", command))) return false;
            log(sim->now(), "眼镜→手机", "跑步命令：" + command);
            return true;
        });
        // The wearer's route pick goes back to the phone as a nav_choose frame.
        sim->set_nav_choose_remote([e, r, log, &sim](const link::NavChooseMsg& pick) {
            if (!r->connected() || !e->send(link::nav_choose_frame(pick))) return false;
            log(sim->now(), "眼镜→手机", "选择路线 " + std::to_string(pick.index + 1) +
                                             (pick.go ? "" : "（取消）") + " → " + pick.dest);
            return true;
        });
    }
    const std::string rules_path = o.notify_rules.empty() ? notify_rules_path : o.notify_rules;
    if (!rules_path.empty()) {
        std::ifstream in(rules_path);
        std::stringstream text;
        text << in.rdbuf();
        claude::json::Value v;
        link::NotifyRules rules = link::NotifyRules::defaults();
        if (!in || !claude::json::parse(text.str(), v, error) || !link::read_notify_rules(v, rules)) {
            std::cerr << "--notify-rules: cannot read " << rules_path << " " << error << '\n';
            return 2;
        }
        sim->set_notify_rules(rules);
        log(0, "通知", "过滤规则：" + rules_path);
    }
    if (have_imu) {
        log(0, "IMU", "6 轴 IMU：" + std::to_string(session_imu.rate_hz) + " Hz，" +
                         std::to_string(session_imu.segments.size()) + " 段，" +
                         std::to_string(session_imu.samples.size()) + " 个录制采样");
        sim->set_imu(session_imu);  // copied: a looped run reuses it each round
    }
    for (const SensorSpec& spec : session_sensors) {
        if (sim->add_sensor(spec, error) == nullptr) {
            std::cerr << "--session: 传感器 " << spec.id << "：" << error << '\n';
            return 2;
        }
        log(0, "传感器", std::string(sensor_domain_zh(spec.domain)) + " 传感器：" + spec.id + "（" + spec.name +
                         "，" + std::to_string(spec.period_ms) + " ms）");
    }

    // Camera input: a video file, or the synthetic picture.
    std::string source_name = "合成画面";
    if (!video_path.empty()) {
        auto video = VideoFileSource::open(video_path, o.width, config.camera.fps, o.loop, error);
        if (!video) {
            std::cerr << error << '\n';
            return 2;
        }
        log(0, "相机", "视频 " + (video_in_bundle.empty() ? video_path : o.session + ":" + video_in_bundle) +
                           "（" + std::to_string(video->width()) + "×" +
                           std::to_string(video->height()) + "，" + (o.loop ? "循环" : "播放一次") + "）");
        source_name = "视频";
        sim->camera_mut().set_source(std::move(video));
    }

    // Viewer feeds: the camera as H.264 (the page decodes it; MCU and SoC
    // taps are sampled from that picture in the browser), JPEG frames for
    // the micro-display and as the fallback, the display, the speaker.
    SimTime listening_since = 0;
    std::unique_ptr<VideoEncoder> video_encoder;
    std::unique_ptr<FrameEncoder> encoder;
    if (view != nullptr) {
        encoder = std::make_unique<FrameEncoder>(*view);
        VideoEncoderOptions options;
        // Same size the camera runs at: the video's, or 16:9 synthetic.
        options.width = sim->camera().width() > 0 ? sim->camera().width() : o.width;
        options.height = sim->camera().height() > 0 ? sim->camera().height() : 360;
        options.fps = static_cast<int>(config.camera.fps);
        auto video = std::make_unique<VideoEncoder>();
        if (video->start(options, [view](std::vector<std::uint8_t>&& au, bool key) {
                view->publish_video(std::move(au), key);
            })) {
            log(0, "查看器", "相机画面用 H.264（" + video->backend() + " 编码），页面用 WebCodecs 解");
            video_encoder = std::move(video);
        } else {
            log(0, "查看器", "H.264 编码不可用（ffmpeg），相机画面仍用 JPEG");
        }
    }
    FrameEncoder* enc = encoder.get();
    VideoEncoder* vid = video_encoder.get();
    Viewer* const page = view;
    SimTime next_camera_jpeg = 0;
    sim->camera_mut().set_observer([&, enc, vid, page](const FramePtr& frame, CameraTap tap) {
#if defined(AGENT_HAVE_SDL3)
        if (win != nullptr) win->set_frame(tap, frame);
#endif
        const bool h264_page = vid != nullptr && page != nullptr && page->video_wanted();
        if (tap == CameraTap::sensor && vid != nullptr) {
            // Only while a page reads the H.264 stream: the browser asks for
            // it before the first frame is encoded, so nothing is wasted on a
            // page that fell back to JPEG.
            if (h264_page) {
                vid->submit(frame);
                return;
            }
            if (enc == nullptr) return;
            // The JPEG fallback page polls at 60 ms, so 15 fps is enough.
            if (frame->t >= next_camera_jpeg) {
                next_camera_jpeg = frame->t + 66;
                enc->submit("camera", frame, false);
            }
            return;
        }
        if (enc == nullptr) return;
        switch (tap) {
            case CameraTap::sensor:
                break;
            case CameraTap::mcu:
                // The page whose H.264 stream is running samples the taps
                // from the picture it draws, so only fallback pages need these.
                if (!h264_page) enc->submit("mcu", frame, true);
                break;
            case CameraTap::soc:
                if (!h264_page) enc->submit("soc", frame, false);
                break;
        }
    });
    sim->display_mut().set_observer([&](const ShownLine& line) {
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
    sim->speaker_mut().set_observer([&](SimTime t, const std::string& text) {
#if defined(AGENT_HAVE_SDL3)
        if (win != nullptr) win->set_speech(t, text);
#endif
        if (view != nullptr) view->publish_event(event_json("speech", t, "text", text));
    });

    sim->set_perception_observer([&](const PerceptionResult& result) {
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

    if (app_network != nullptr) sim->set_app_network(app_network);
    if (!navigation_replay.events().empty()) {
        // The routes become what the phone's maps app has (phone_route), so a
        // "导航到…" starts with the session's route; fixes replay by time.
        sim->set_navigation(navigation_replay);  // copied: a looped run reuses it
    }

    SampleApps apps = SampleApps::create();
    if (o.apps) {
        apps.install(*sim);
    }
    // App plugins (.so): loaded after the built-in apps, before start(), so a
    // plugin's SocApp / McuSkill join the same dispatch. A plugin that fails to
    // load is reported and skipped; the rest still load.
    std::vector<LoadedPlugin> plugins;
    for (const std::string& so : o.plugins) {
        std::string plugin_error;
        if (!load_plugin(so, *sim, plugins, plugin_error)) {
            log(0, "插件", plugin_error);
        }
    }
    if (!o.plugin_dir.empty()) {
        std::string plugin_error;
        const std::size_t n = load_plugins_dir(o.plugin_dir, *sim, plugins, plugin_error);
        log(0, "插件", "从 " + o.plugin_dir + " 载入 " + std::to_string(n) + " 个应用" +
                           (plugin_error.empty() ? "" : "（" + plugin_error + "）"));
    }
    // Process-mode apps: programs the host fork/execs and reaches only over the
    // channel (docs/app-host.md §12.2). The same source also builds as a .so
    // plugin; a program is the deployment model, a plugin the dev model.
    //
    // One AppProcess per round: a looped run rebuilds the simulator, and the
    // app's child belongs to that simulator's lifetime (it is stopped when the
    // round's vector goes, before the simulator does).
    std::vector<std::string> program_paths = o.app_programs;
    if (!o.app_dir.empty()) {
        std::string scan_error;
        std::vector<std::string> found = app_programs_in(o.app_dir, scan_error);
        if (!scan_error.empty()) log(0, "应用宿主", scan_error);
        log(0, "应用宿主", "从 " + o.app_dir + " 载入 " + std::to_string(found.size()) +
                               " 个进程应用");
        for (std::string& program : found) program_paths.push_back(std::move(program));
    }
    // The grant store for manifest-mode apps (docs/app-host.md §6.5): one JSON
    // file under --state. Absent records mean nothing was approved yet.
    const std::string grant_store_path = o.state_dir + "/app-grants.json";
    std::vector<std::unique_ptr<AppProcess>> process_apps;
    for (const std::string& program : program_paths) {
        AppProcess::Config app_config;
        // An absolute path: the child's cwd is not promised, and it gets
        // exactly the environment and the fds it was handed, nothing more.
        app_config.executable = program;
        app_config.name = program.substr(program.find_last_of('/') + 1);
        app_config.log = log;
        app_config.grant_store_path = grant_store_path;
        // A bundle's manifest sits next to the program. With one, the grant is
        // manifest ∩ policy ∩ recorded consent -- no dev override, no record
        // means no permissions (only the app card under the default policy).
        // Without one this is a development program: a warning, and the CLI's
        // --app-camera is the one switch it offers.
        const std::string manifest_path =
            program.substr(0, program.find_last_of('/')) + "/app.json";
        const bool has_manifest = ::access(manifest_path.c_str(), R_OK) == 0;
        if (has_manifest) {
            std::string manifest_error;
            if (!load_manifest(manifest_path, app_config.policy, app_config.manifest,
                               manifest_error)) {
                log(0, "应用宿主", program + "：" + manifest_error + "（不加载）");
                continue;
            }
            if (app_config.manifest.name.empty()) app_config.manifest.name = app_config.name;
            app_config.name = app_config.manifest.name;
            app_config.use_manifest = true;
            GrantRecord record;
            std::string store_error;
            GrantStore store(grant_store_path);
            if (store.find(app_config.manifest, record, store_error)) {
                app_config.has_record = true;
                app_config.record = record;
            } else if (!store_error.empty()) {
                log(0, "应用宿主", "授权记录不可读：" + store_error);
            }
        } else {
            log(0, "应用宿主",
                program + "：没有 app.json，按开发模式启动（仅 app 图层" +
                    std::string(o.app_camera ? "，相机已由 --app-camera 打开" : "") + "）");
            app_config.grant.camera = o.app_camera;
            // The camera is the simulator's working resolution: the ring's slot
            // size must match the frames SocNode writes into it.
            app_config.grant.camera_w = static_cast<std::uint32_t>(sim->camera().width());
            app_config.grant.camera_h = static_cast<std::uint32_t>(sim->camera().height());
        }
        auto process = std::make_unique<AppProcess>(std::move(app_config));
        sim->add_app(process.get());  // starts it; a failure is logged there
        // Say it is here, with the name it gave in `ready` (not the file name):
        // a registered app that never comes forward is otherwise invisible.
        log(sim->now(), "应用宿主",
            std::string(process->name()) + (process->running() ? "：进程已就绪" : "：未能启动"));
        process_apps.push_back(std::move(process));
    }
    if (!sim->start(error)) {
        std::cerr << error << '\n';
        return 1;
    }

    Scenario scenario;
    if (!scenario_path.empty()) {
        if (!sim->load_scenario(scenario_path, scenario, error)) {
            std::cerr << "--session: " << error << '\n';
            return 2;
        }
    }
    // A session's notifications.jsonl becomes extra scenario steps, so they
    // run through the same ANCS path (filter, ringing, removal on a call end).
    Scenario notification_steps;
    if (!notifications_text.empty() &&
        !parse_notifications_jsonl(notifications_text, notification_steps, error)) {
        std::cerr << "--session: " << error << '\n';
        return 2;
    }
    for (const ScenarioStep& step : notification_steps.steps) {
        scenario.steps.push_back(step);
        scenario.end = std::max(scenario.end, step.t);
    }
    if (!scenario.steps.empty()) {
        std::stable_sort(scenario.steps.begin(), scenario.steps.end(),
                         [](const ScenarioStep& a, const ScenarioStep& b) { return a.t < b.t; });
        sim->play(scenario);
    }

    if (o.fast) {
        const SimTime until = o.until_s > 0 ? static_cast<SimTime>(o.until_s * 1000)
                                            : scenario.end + 8000;
        sim->run_until(until);
        std::printf("\n%s\n", sim->report().c_str());
        if (svc_agent) {
            std::printf("  手机服务：本地 %u，云端 %u，失败 %u（%u 次回退），工具调用 %u\n",
                        svc_agent->local_count(), svc_agent->cloud_count(), svc_agent->failed(),
                        svc_agent->fell_back(), svc_agent->phone_tool_calls());
        }
        remove_session_temp(session_tmp_dir);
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
    std::printf("交互模式：输入文字＝唤醒词+说话；/scene <none|person|text|hazard|hand_gesture|object|road> "
                "[细节]、/wake、/tap、/swipe f|b、/fall、/status、/report、/quit\n");

    bool quit = false;
    const auto handle = [&](const std::string& line) {
        if (line.empty()) return;
        if (line == "/quit") {
            quit = true;
        } else if (line == "/status") {
            log(sim->now(), "状态", sim->status());
        } else if (line == "/report") {
            std::printf("%s\n", sim->report().c_str());
            if (view != nullptr) view->publish_event(event_json("log", sim->now(), "tag", "报告", "text", sim->report()));
        } else if (line[0] == '/') {
            ScenarioStep step;
            const std::size_t space = line.find(' ');
            step.command = line.substr(1, space == std::string::npos ? std::string::npos : space - 1);
            step.args = space == std::string::npos ? "" : line.substr(space + 1);
            if (!sim->apply(step, error)) {
                log(sim->now(), "命令", error);
            }
        } else {
            sim->say(line);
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
        sim->run_until(static_cast<SimTime>(wall_ms * o.speed));
        if (o.until_s > 0 && sim->now() >= static_cast<SimTime>(o.until_s * 1000)) {
            break;
        }
        std::string link_label = "未开启";
        if (endpoint) {
            const link::LinkStatus st = endpoint->status();
            link_label = st.state == link::LinkState::connected ? "已连接" : "等待配对 " + st.pair_code;
            if (st.state != last_link) {
                last_link = st.state;
                log(sim->now(), "链路",
                    st.state == link::LinkState::connected
                        ? "已连接手机：" + st.peer_name
                        : "等待手机连接，配对码 " + st.pair_code +
                              (st.detail.empty() ? "" : "（" + st.detail + "）"));
            }
            if (endpoint->connected() && sim->now() - last_link_status > 10000) {
                endpoint->send(link::soc_status_frame(soc_power_name(sim->soc().power()), 80, ""));
                last_link_status = sim->now();
            }
            // Per-app notification counts for the phone's settings, when they change.
            if (endpoint->connected() && sim->now() - last_notify_stats > 5000 && sim->take_notify_stats_changed()) {
                endpoint->send(link::notify_stats_frame(sim->notify().filter()));
                last_notify_stats = sim->now();
            }
        }
#if defined(AGENT_HAVE_SDL3)
        if (win != nullptr) {
            for (auto it = o.shots.begin(); it != o.shots.end();) {
                if (static_cast<double>(sim->now()) >= it->first * 1000) {
                    win->request_shot(it->second);
                    it = o.shots.erase(it);
                } else {
                    ++it;
                }
            }
            win->set_status(sim->snapshot(), link_label, source_name);
            std::vector<std::string> commands;
            if (!win->pump(commands)) {
                quit = true;
            }
            for (const std::string& command : commands) {
                handle(command);
            }
        }
#endif
        if (view != nullptr && sim->now() - last_view_status >= 250) {
            last_view_status = sim->now();
            const McuStats& m = sim->mcu().stats();
            const SocStats& s = sim->soc().stats();
            const TieredInferenceEngine& tiers = sim->soc().inference();
            const PowerMeter& p = sim->power();
            const SimTime now = sim->now();
            const SceneTruth& truth = sim->camera().scene();
            char numbers[640];
            std::snprintf(
                numbers, sizeof(numbers),
                ",\"fps\":%u,\"mcu_fps\":%u,\"soc_fps\":%u,\"mcu_frames\":%u,\"soc_frames\":%u,"
                "\"mcu_inferences\":%u,\"mcu_cpu\":%.2f,\"triggers\":%u,\"boots\":%u,\"resumes\":%u,"
                "\"scenes\":%u,\"awake_pct\":%.1f,\"avg_mw\":%.1f,\"battery_h\":%.2f,"
                "\"listening\":%s,\"tiers\":{\"soc\":%u,\"phone\":%u,\"cloud\":%u,\"offline\":%u}",
                config.camera.fps, o.mcu_fps, o.soc_fps, sim->camera().mcu_frames(),
                sim->camera().soc_frames(), m.inferences,
                now > 0 ? 100.0 * static_cast<double>(m.busy_ms) / static_cast<double>(now) : 0.0,
                m.triggers, s.boots, s.resumes, s.scenes,
                now > 0 ? 100.0 * static_cast<double>(s.awake_ms) / static_cast<double>(now) : 0.0,
                p.average_mw(now), p.battery_hours(now),
                listening_since != 0 && now - listening_since < 4000 ? "true" : "false",
                tiers.count(Escalation::local), tiers.count(Escalation::phone),
                tiers.count(Escalation::cloud), tiers.count(Escalation::automatic));
            std::string status = "{\"type\":\"status\",\"t\":" + std::to_string(now) + ",\"soc\":\"" +
                                 soc_power_name(sim->soc().power()) + "\",\"agent\":\"" +
                                 to_string(sim->soc().agent_state()) + "\",\"link\":";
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
            const SimSnapshot snap = sim->snapshot();
            if (snap.imu) {
                // The IMU panel: verdict, features, and the last 4 s of samples
                // thinned to ~25 Hz (flat [x, y, z, x, y, z, ...] per sensor).
                // (numbers already closed "tiers"; the top-level object is
                // still open, so this is just another member of it.)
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
                // The imu object closes here; the top-level object stays open.
                status += head + std::string(extra) + a + "]" + g + "]" + ts + "]}";
            }
            // The notification panel (ANCS on the SoC, docs/phone-notify.md).
            // (The top-level object stays open: the panel, the sensors and the
            // closing brace come after these.)
            status += ",\"notify\":" + sim->notify_json() + ",\"ui\":" + sim->display().screen_json();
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
            const IPanel& panel = sim->panel();
            const IPanel::Stats& ps = panel.stats();
            char pnum[400];
            std::snprintf(pnum, sizeof(pnum),
                          ",\"panel\":{\"on\":%s,\"apl\":%.4f,\"mw\":%.1f,\"presents\":%u,\"windows\":%u,"
                          "\"full\":%u,\"kb\":%.1f,\"link_ms\":%.2f,\"win\":[%d,%d,%d,%d],\"version\":%u,"
                          "\"font\":%s,\"name\":",
                          panel.on() ? "true" : "false", panel.apl(), panel.power_mw(), ps.presents, ps.windows, ps.full,
                          static_cast<double>(ps.bytes) / 1024.0, ps.link_ms, ps.last_x, ps.last_y, ps.last_w, ps.last_h,
                          ps.version, sim->rasterizer().has_font() ? "true" : "false");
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
        }
        // Publish the micro-display's pixels whenever they change, every loop
        // pass: tying it to the 250 ms status cadence capped the panel at 4 Hz,
        // so a head-controlled app updated in visible steps.
        if (enc != nullptr) {
            const std::uint32_t version = sim->panel().stats().version;
            if (version != published_panel && sim->panel_frame()) {
                published_panel = version;
                enc->submit("oled", sim->panel_frame(), false);
            }
        }
        // Drain the viewer's commands every loop pass, not only when a status
        // snapshot is due: mouse-drag steering sends /head rotate at ~30 ms
        // intervals, and holding them for the 250 ms status cadence would make
        // the head lag the pointer.
        if (view != nullptr) {
            std::string line;
            while (view->next_command(line)) {
                handle(line);
            }
        }
        std::string line;
        while (reader.next(line)) {
            handle(line);
        }
        if (sim->camera().ended()) {
            log(sim->now(), "相机", "视频播放结束");
            break;
        }
        // Piped input ends the run once the scenario has played out.
        const bool played = scenario.steps.empty() || (sim->scenario_done() &&
                                                       sim->now() > scenario.end + 8000);
        if (reader.eof() && played && o.until_s == 0 && !o.phone && view == nullptr && !o.window) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    // End of one round: the report, then release what holds the simulation
    // thread (observers, the H.264 encoder) so the next round starts clean.
    std::printf("\n%s\n", sim->report().c_str());
    if (svc_agent) {
        std::printf("  手机服务：本地 %u，云端 %u，失败 %u（%u 次回退），工具调用 %u\n",
                    svc_agent->local_count(), svc_agent->cloud_count(), svc_agent->failed(),
                    svc_agent->fell_back(), svc_agent->phone_tool_calls());
    }
    sim->camera_mut().set_observer({});
    video_encoder.reset();
    encoder.reset();
    if (quit) break;  // /quit: stop looping
    if (o.rounds == 1) break;  // a single run
    }  // for (round)
    if (advertiser) advertiser->stop();
    if (endpoint) endpoint->stop();
    if (viewer) viewer->stop();
    remove_session_temp(session_tmp_dir);
    return 0;
}
