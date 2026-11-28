#include "agent/agent_core.hpp"
#include "agent/basic_rules.hpp"
#include "linux_adapters.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>

int main() {
    using namespace agent;
    using namespace agent::linux_port;

    FixedEventQueue events;
    LinuxAgentStore memory;
    StubTaskRouter task_router;
    ApproxTokenCounter token_counter;
    BoundedExtractiveCompressor compressor;
    BasicSensorRules rules;
    StubInferenceEngine inference;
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
                   &inference,
                   &network,
                   &tools,
                   budget);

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
        // Drain until the core is idle. A turn is bounded by a handful of
        // async steps, so a small cap is enough; the cap only exists so a
        // misbehaving backend cannot spin this loop forever (there is no
        // cancellation or timeout in core yet).
        for (std::size_t i = 0; i < 64; ++i) {
            if (core.tick() == TickResult::idle) {
                break;
            }
        }
    }
    return 0;
}
