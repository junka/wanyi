// SoC (AI glasses) simulator: runs the agent core the way the glasses would
// and links it with the phone over the local network (docs/soc-link.md).
//
// The glasses keep their own task stack, memory, rules and tools; semantic
// routing and the large model run on the paired phone. Type a line to speak
// to the glasses; /wake, /gesture and /threshold <n> simulate sensors and are
// answered locally even when the phone is away.
//
//   wanyi_soc_sim [--port 47100] [--name NAME] [--state DIR] [--pair-code CODE]
//                 [--no-mdns] [--say TEXT]... [--exit-after SEC] [--trace]

#include "agent/agent_core.hpp"
#include "link_crypto.hpp"
#include "link_discovery.hpp"
#include "link_endpoint.hpp"
#include "link_rpc.hpp"
#include "linux_adapters.hpp"
#include "pairing_store.hpp"

#include <sys/stat.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace agent;

std::uint64_t wall_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::system_clock::now().time_since_epoch())
                                          .count());
}

std::string timestamp() {
    const std::time_t t = std::time(nullptr);
    char text[16];
    std::strftime(text, sizeof(text), "%H:%M:%S", std::localtime(&t));
    return text;
}

void log_line(const std::string& tag, const std::string& text) {
    std::cout << timestamp() << " [" << tag << "] " << text << std::endl;
}

// Glasses rules: answered on the SoC without the phone.
class GlassesRules final : public IRuleEngine {
public:
    bool evaluate(const AgentEvent& event, AgentDecision& decision) noexcept override {
        if (event.kind != EventKind::sensor) {
            return false;
        }
        decision = AgentDecision{};
        switch (event.sensor) {
            case SensorCode::wake_word:
                return decision.text.assign("我在，请说");
            case SensorCode::gesture:
                return decision.text.assign("收到手势");
            case SensorCode::threshold:
                decision.kind = DecisionKind::call_tool;
                return decision.tool_name.assign("sensor_alert") &&
                       decision.tool_args.assign(event.text.c_str(), event.text.size());
            case SensorCode::none:
                return false;
        }
        return false;
    }
};

// The glasses' display: prints the reply and mirrors it to the phone.
class GlassesOutput final : public IAgentOutput {
public:
    explicit GlassesOutput(link::LinkEndpoint& endpoint) : endpoint_(endpoint) {}
    bool publish(const AgentResponse& response) noexcept override {
        log_line(response.is_error ? "眼镜屏幕·错误" : "眼镜屏幕", response.text.c_str());
        endpoint_.send(link::soc_response_frame(response));
        ++responses;
        return true;
    }
    std::size_t responses = 0;

private:
    link::LinkEndpoint& endpoint_;
};

std::string load_or_create_id(const std::string& dir) {
    const std::string path = dir + "/device_id";
    std::ifstream in(path);
    std::string id;
    if (std::getline(in, id) && !id.empty()) {
        return id;
    }
    id = "soc-" + link::random_hex(6);
    std::ofstream out(path);
    out << id << '\n';
    return id;
}

struct Options {
    std::uint16_t port = link::kDefaultPort;
    std::string name = "万一眼镜（模拟）";
    std::string state_dir = ".wanyi-soc";
    std::string pair_code;
    bool mdns = true;
    bool trace = false;
    std::vector<std::string> say;
    int exit_after_s = 0;
};

bool parse_options(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool has_value = i + 1 < argc;
        if (arg == "--port" && has_value) {
            options.port = static_cast<std::uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--name" && has_value) {
            options.name = argv[++i];
        } else if (arg == "--state" && has_value) {
            options.state_dir = argv[++i];
        } else if (arg == "--pair-code" && has_value) {
            options.pair_code = argv[++i];
        } else if (arg == "--say" && has_value) {
            options.say.push_back(argv[++i]);
        } else if (arg == "--exit-after" && has_value) {
            options.exit_after_s = std::atoi(argv[++i]);
        } else if (arg == "--no-mdns") {
            options.mdns = false;
        } else if (arg == "--trace") {
            options.trace = true;
        } else {
            return false;
        }
    }
    return true;
}

// stdin lines, read on their own thread so the loop never blocks.
class LineReader {
public:
    void start() {
        thread_ = std::thread([this] {
            std::string line;
            while (std::getline(std::cin, line)) {
                std::lock_guard<std::mutex> lock(mutex_);
                lines_.push_back(line);
            }
            eof_ = true;
        });
        thread_.detach();
    }
    bool next(std::string& line) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lines_.empty()) {
            return false;
        }
        line = std::move(lines_.front());
        lines_.pop_front();
        return true;
    }
    bool eof() const { return eof_; }

private:
    std::thread thread_;
    std::mutex mutex_;
    std::deque<std::string> lines_;
    std::atomic<bool> eof_{false};
};

}  // namespace

int main(int argc, char** argv) {
    using namespace agent::linux_port;
    Options options;
    if (!parse_options(argc, argv, options)) {
        std::cerr << "usage: " << argv[0]
                  << " [--port N] [--name NAME] [--state DIR] [--pair-code CODE] [--no-mdns]"
                     " [--say TEXT]... [--exit-after SEC] [--trace]\n";
        return 2;
    }
    ::mkdir(options.state_dir.c_str(), 0700);
    const std::string device_id = load_or_create_id(options.state_dir);
    link::FilePairingStore pairings(options.state_dir + "/pairings");

    link::LinkConfig config;
    config.role = link::LinkRole::soc;
    config.device_id = device_id;
    config.device_name = options.name;
    config.port = options.port;
    config.pairings = &pairings;
    config.pair_code = options.pair_code;
    link::LinkEndpoint endpoint(config);
    std::string error;
    if (!endpoint.start(error)) {
        std::cerr << error << '\n';
        return 1;
    }
    const std::uint16_t port = endpoint.status().port;
    link::LinkAdvertiser advertiser;
    if (options.mdns) {
        if (advertiser.start(options.name, port, device_id, error)) {
            log_line("链路", "已通过 mDNS 广播 " + std::string(link::kServiceType) + "（" +
                                 options.name + "）");
        } else {
            log_line("链路", "mDNS 不可用（" + error + "），请在手机上手动填写地址");
        }
    }
    log_line("链路", "眼镜 " + device_id + " 监听端口 " + std::to_string(port));

    // The core, as on the glasses: routing and inference go to the phone.
    link::LinkRemote remote(endpoint, 60000);
    link::LinkTaskRouter router(remote);
    link::LinkInferenceEngine inference(remote);
    FixedEventQueue events;
    LinuxAgentStore store;
    ApproxTokenCounter tokens;
    BoundedExtractiveCompressor compressor;
    GlassesRules rules;
    GlassesOutput output(endpoint);
    LoopbackNetworkClient network;
    DemoToolExecutor tools;
    StaticToolPolicy policy;
    policy.set("echo", ToolVerdict::allow);
    policy.set("sensor_alert", ToolVerdict::allow);
    policy.set(kRememberFactTool, ToolVerdict::allow);
    policy.set(kInvalidateFactTool, ToolVerdict::allow);
    ContextBudget budget;
    budget.max_tokens = 2048;
    AgentCore core(events, store, router, store, tokens, &compressor, rules, output, &inference,
                   &network, &tools, budget, AgentTimeouts{90000, 0}, AgentLimits{}, &policy);
    core.set_memory_tools(true);
    StreamTracer tracer(std::cerr);
    if (options.trace) {
        core.set_tracer(&tracer);
    }

    std::uint32_t next_event = 1;
    const auto enqueue = [&](AgentEvent event, const char* source) {
        event.id = next_event++;
        event.timestamp_ms = wall_ms();
        if (!events.try_push(event)) {
            log_line("眼镜", "事件队列已满");
            return;
        }
        std::string what = event.kind == EventKind::user_text ? event.text.c_str()
                           : event.sensor == SensorCode::wake_word ? "（唤醒词）"
                           : event.sensor == SensorCode::gesture   ? "（手势）"
                                                                   : "（阈值读数）";
        if (event.sensor == SensorCode::threshold) {
            what += event.text.c_str();
        }
        log_line(source, what);
        endpoint.send(link::soc_event_frame(event));
    };
    const auto line_to_event = [&](const std::string& line, AgentEvent& event) {
        event = AgentEvent{};
        if (line == "/wake") {
            event.kind = EventKind::sensor;
            event.sensor = SensorCode::wake_word;
            return true;
        }
        if (line == "/gesture") {
            event.kind = EventKind::sensor;
            event.sensor = SensorCode::gesture;
            return true;
        }
        if (line.compare(0, 11, "/threshold ") == 0) {
            event.kind = EventKind::sensor;
            event.sensor = SensorCode::threshold;
            return event.text.assign(line.c_str() + 11);
        }
        event.kind = EventKind::user_text;
        return event.text.assign(line.c_str());
    };

    std::cout << "命令：直接输入文字＝对眼镜说话；/wake /gesture /threshold <n> 模拟传感器；"
                 "/status；/unpair；/quit\n";
    LineReader reader;
    reader.start();

    const auto started = std::chrono::steady_clock::now();
    const auto now_ms = [&] {
        return static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now() - started)
                                              .count());
    };
    link::LinkState last_state = link::LinkState::stopped;
    std::string last_code;
    std::size_t said = 0;
    std::uint32_t last_status_ms = 0;
    int battery = 87;
    bool quit = false;
    while (!quit) {
        // Link status, as the glasses would show it.
        const link::LinkStatus status = endpoint.status();
        if (status.state != last_state || status.pair_code != last_code) {
            if (status.state == link::LinkState::connected) {
                log_line("链路", "已连接手机：" + status.peer_name + "（" + status.peer_id + "）");
                endpoint.send(link::soc_status_frame(to_string(core.state()), battery, "已连接"));
                last_status_ms = now_ms();
            } else if (status.state == link::LinkState::listening) {
                log_line("链路", "等待手机连接，配对码 " + status.pair_code +
                                     (status.detail.empty() ? "" : "（" + status.detail + "）"));
            }
            last_state = status.state;
            last_code = status.pair_code;
        }
        // Scripted lines (--say) once the phone is there.
        if (status.state == link::LinkState::connected && said < options.say.size() &&
            core.state() == AgentState::idle && events.size() == 0) {
            AgentEvent event;
            if (line_to_event(options.say[said], event)) {
                enqueue(event, "眼镜麦克风");
            }
            ++said;
        }
        std::string line;
        while (reader.next(line)) {
            if (line.empty()) {
                continue;
            }
            if (line == "/quit") {
                quit = true;
                break;
            }
            if (line == "/status") {
                const link::LinkStatus s = endpoint.status();
                log_line("链路", std::string(to_string(s.state)) + " peer=" + s.peer_name +
                                     " code=" + s.pair_code + " detail=" + s.detail +
                                     " core=" + to_string(core.state()));
                continue;
            }
            if (line == "/unpair") {
                for (const link::PairedPeer& peer : pairings.list()) {
                    endpoint.forget(peer.id);
                }
                log_line("链路", "已清除全部配对");
                continue;
            }
            AgentEvent event;
            if (!line_to_event(line, event)) {
                log_line("眼镜", "输入过长");
                continue;
            }
            enqueue(event, "眼镜麦克风");
        }
        // Messages from the phone: input typed there for the glasses.
        remote.pump([&](const link::LinkMessage& message) {
            if (message.type != "soc_input") {
                return;
            }
            AgentEvent event;
            std::string input_error;
            if (link::read_soc_input(message.json, event, input_error)) {
                enqueue(event, "手机→眼镜");
            } else {
                log_line("链路", "忽略无效输入：" + input_error);
            }
        });
        const TickResult result = core.tick(now_ms());
        if (!router.last_error().empty()) {
            log_line("路由", router.last_error());
            router.clear_error();
        }
        if (!inference.last_error().empty()) {
            log_line("推理", inference.last_error());
            inference.clear_error();
        }
        if (status.state == link::LinkState::connected && now_ms() - last_status_ms > 10000) {
            battery = battery > 5 ? battery - 1 : 100;
            endpoint.send(link::soc_status_frame(to_string(core.state()), battery, ""));
            last_status_ms = now_ms();
        }
        if (options.exit_after_s > 0 && now_ms() > static_cast<std::uint32_t>(options.exit_after_s) * 1000) {
            break;
        }
        if (result == TickResult::idle) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        } else if (result == TickResult::waiting) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    log_line("眼镜", "退出（共显示 " + std::to_string(output.responses) + " 条回复）");
    advertiser.stop();
    endpoint.stop();
    return 0;
}
