#include "agent/agent_core.hpp"
#include "agent/basic_rules.hpp"
#include "linux_adapters.hpp"
#if defined(AGENT_HAVE_CLAUDE)
#include "claude_inference.hpp"
#endif
#if defined(AGENT_HAVE_SQLITE)
#include "sqlite_store.hpp"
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

    bool use_claude = false;
    bool confirm_tools = false;
    bool trace = false;
    const char* db_path = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--backend") == 0 && i + 1 < argc &&
            std::strcmp(argv[i + 1], "claude") == 0) {
            use_claude = true;
            ++i;
        } else if (std::strcmp(argv[i], "--db") == 0 && i + 1 < argc) {
            db_path = argv[++i];
        } else if (std::strcmp(argv[i], "--confirm-tools") == 0) {
            confirm_tools = true;
        } else if (std::strcmp(argv[i], "--trace") == 0) {
            trace = true;
        } else {
            std::cerr << "usage: " << argv[0]
                      << " [--backend claude] [--db <path>] [--confirm-tools] [--trace]\n";
            return 2;
        }
    }

    FixedEventQueue events;
    LinuxAgentStore memory_store;
    ITaskSnapshotStore* snapshots = &memory_store;
    ITaskMemory* memory = &memory_store;
#if defined(AGENT_HAVE_SQLITE)
    sqlite::SqliteAgentStore sqlite_store;
    if (db_path != nullptr) {
        if (!sqlite_store.open(db_path)) {
            std::cerr << "cannot open " << db_path << ": " << sqlite_store.last_error()
                      << "\n";
            return 2;
        }
        snapshots = &sqlite_store;
        memory = &sqlite_store;
        std::cout << "Using SQLite store (" << db_path << ")\n";
    }
#else
    if (db_path != nullptr) {
        std::cerr << "built without the SQLite store (SQLite3 not found)\n";
        return 2;
    }
#endif
    StubTaskRouter task_router;
    ApproxTokenCounter token_counter;
    BoundedExtractiveCompressor compressor;
    BasicSensorRules rules;
    StubInferenceEngine stub_inference;
    IInferenceEngine* inference = &stub_inference;
    std::uint32_t wait_timeout_ms = 2000;
    DemoToolExecutor tools;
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
    // Only the demo's own tools may run; --confirm-tools asks before echo.
    StaticToolPolicy tool_policy;
    tool_policy.set("echo", confirm_tools ? ToolVerdict::ask : ToolVerdict::allow);
    tool_policy.set("sensor_alert", ToolVerdict::allow);
    tool_policy.set(kRememberFactTool, ToolVerdict::allow);
    StreamOutput output(std::cout);
    ContextBudget budget;
    budget.max_tokens = 192;
    AgentCore core(events,
                   *snapshots,
                   task_router,
                   *memory,
                   token_counter,
                   &compressor,
                   rules,
                   output,
                   inference,
                   &network,
                   &tools,
                   budget,
                   AgentTimeouts{wait_timeout_ms, 0},
                   AgentLimits{},
                   &tool_policy);
    const auto start = std::chrono::steady_clock::now();
    const auto now_ms = [&start]() {
        return static_cast<std::uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start)
                .count());
    };

    // The model may keep facts it judges durable (remember_fact). Claude is
    // offered exactly the tools the core accepts, minus user_only ones.
    core.set_memory_tools(true);
    StreamTracer tracer(std::cerr);
    if (trace) {
        core.set_tracer(&tracer);
    }
#if defined(AGENT_HAVE_CLAUDE)
    if (claude_inference) {
        ToolCatalog catalog;
        if (!core.model_tool_catalog(catalog)) {
            std::cerr << "cannot read the tool catalog\n";
            return 2;
        }
        claude_inference->set_tools(claude::tools_from_catalog(catalog));
    }
#endif

    if (!core.restore_active_task()) {
        std::cerr << "cannot restore the active task\n";
        return 2;
    }
    if (core.tasks().has_active_task()) {
        std::cout << "Resumed task " << core.tasks().active_task().id << " ("
                  << core.tasks().active_task().title.c_str() << ")\n";
    }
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
        // Wall-clock Unix ms: persisted tasks are ordered by it across runs.
        event.timestamp_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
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
            if (core.pending_approval() != nullptr) {
                std::string answer;
                std::cout << "approve? [y/N] ";
                if (!std::getline(std::cin, answer)) {
                    answer.clear();
                }
                core.resolve_approval(answer == "y" || answer == "yes");
                continue;
            }
            if (result == TickResult::waiting) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
    }
    return 0;
}
