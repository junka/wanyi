#include "agent/agent_core.hpp"
#include "agent/basic_rules.hpp"
#include "linux_adapters.hpp"
#if defined(AGENT_HAVE_CLAUDE)
#include "claude_inference.hpp"
#endif

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

int main(int argc, char** argv) {
    using namespace agent;
    using namespace agent::linux_port;

    FixedEventQueue events;
    LinuxAgentStore memory;
    StubTaskRouter task_router;
    ApproxTokenCounter token_counter;
    BoundedExtractiveCompressor compressor;
    BasicSensorRules rules;
    StubInferenceEngine stub_inference;
    IInferenceEngine* inference = &stub_inference;
    std::uint32_t wait_timeout_ms = 2000;
    const bool use_claude =
        argc == 3 && std::strcmp(argv[1], "--backend") == 0 &&
        std::strcmp(argv[2], "claude") == 0;
    if (argc != 1 && !use_claude) {
        std::cerr << "usage: " << argv[0] << " [--backend claude]\n";
        return 2;
    }
#if defined(AGENT_HAVE_CLAUDE)
    std::unique_ptr<claude::ClaudeInferenceEngine> claude_inference;
    if (use_claude) {
        const char* key = std::getenv("ANTHROPIC_API_KEY");
        if (key == nullptr || *key == '\0') {
            std::cerr << "ANTHROPIC_API_KEY is not set\n";
            return 2;
        }
        claude::ClaudeConfig config;
        config.api_key = key;
        if (const char* model = std::getenv("AGENT_CLAUDE_MODEL")) {
            config.model = model;
        }
        // Matches DemoToolExecutor's allow-list.
        config.tools.push_back({"echo",
                                "Echo the given text back on the device screen.",
                                "The exact text to echo."});
        claude_inference = std::make_unique<claude::ClaudeInferenceEngine>(config);
        inference = claude_inference.get();
        wait_timeout_ms = 90000;
        std::cout << "Using Claude backend (" << config.model << ")\n";
    }
#else
    if (use_claude) {
        std::cerr << "built without the Claude adapter (libcurl not found)\n";
        return 2;
    }
#endif
    LoopbackNetworkClient network;
    DemoToolExecutor tools;
    StreamOutput output(std::cout);
    ContextBudget budget;
    budget.max_tokens = 192;
    AgentCore core(events,
                   memory,
                   task_router,
                   memory,
                   token_counter,
                   &compressor,
                   rules,
                   output,
                   inference,
                   &network,
                   &tools,
                   budget,
                   AgentTimeouts{wait_timeout_ms});
    const auto start = std::chrono::steady_clock::now();
    const auto now_ms = [&start]() {
        return static_cast<std::uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start)
                .count());
    };

    std::cout << "Portable Agent Linux demo. Commands: /wake, /gesture, "
                 "/threshold <value>, /new <task>, /resume <id> <text>, "
                 "/archive <text>, /recall <phrase>, /quit\n";
    std::string line;
    std::uint32_t event_id = 1;
    while (std::cout << "> " && std::getline(std::cin, line)) {
        if (line == "/quit") {
            break;
        }

        AgentEvent event;
        event.id = event_id++;
        event.timestamp_ms = event.id * 1000U;
        if (line == "/wake") {
            event.kind = EventKind::sensor;
            event.sensor = SensorCode::wake_word;
        } else if (line == "/gesture") {
            event.kind = EventKind::sensor;
            event.sensor = SensorCode::gesture;
        } else if (line.compare(0, 11, "/threshold ") == 0) {
            event.kind = EventKind::sensor;
            event.sensor = SensorCode::threshold;
            if (!event.text.assign(line.c_str() + 11)) {
                std::cout << "input exceeds fixed text capacity\n";
                continue;
            }
        } else {
            if (line.compare(0, 5, "/new ") == 0) {
                event.task_route_hint = TaskRouteHint::new_task;
                line.erase(0, 5);
            } else if (line.compare(0, 8, "/resume ") == 0) {
                const std::size_t id_end = line.find(' ', 8);
                if (id_end == std::string::npos) {
                    std::cout << "usage: /resume <task-id> <text>\n";
                    continue;
                }
                const std::string id_text = line.substr(8, id_end - 8);
                char* end = nullptr;
                const unsigned long parsed = std::strtoul(id_text.c_str(), &end, 10);
                if (end == id_text.c_str() || *end != '\0' || parsed == 0 ||
                    parsed > UINT32_MAX) {
                    std::cout << "invalid task id\n";
                    continue;
                }
                event.task_route_hint = TaskRouteHint::resume_task;
                event.requested_task_id = static_cast<TaskId>(parsed);
                line.erase(0, id_end + 1);
            } else if (line.compare(0, 9, "/archive ") == 0) {
                event.retention = RetentionPolicy::archive_allowed;
                line.erase(0, 9);
            } else if (line.compare(0, 8, "/recall ") == 0) {
                event.search_archive = true;
                line.erase(0, 8);
            } else if (line.compare(0, 11, "/important ") == 0) {
                event.importance = 2;
                event.protected_fact = true;
                event.retention = RetentionPolicy::archive_allowed;
                line.erase(0, 11);
            }
            if (!event.text.assign(line.c_str())) {
                std::cout << "input exceeds fixed text capacity\n";
                continue;
            }
        }

        if (!events.try_push(event)) {
            std::cout << "event queue full\n";
            continue;
        }
        // Drain until the core is idle. The core's wait timeout cancels a
        // stuck backend and publishes an error, so this loop always ends.
        for (;;) {
            const TickResult result = core.tick(now_ms());
            if (result == TickResult::idle) {
                break;
            }
            if (result == TickResult::waiting) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
    }
    return 0;
}
