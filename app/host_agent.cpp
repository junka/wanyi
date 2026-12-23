// Host agent: the portable AgentCore run as a personal-workflow agent on a
// Linux desktop (the same architecture as the glasses SoC agent, with a wider
// capability list).
//
// Model connection settings come from the user's Claude Code settings
// (~/.claude/settings.json, env.ANTHROPIC_BASE_URL / API key / model); process
// environment variables override them. Persistence is SQLite by default
// (~/.wanyi-host/agent.db). Tools are confined to a workspace directory
// (--workspace, default the current directory); mutating tools (write_file,
// run_command) wait for a y/N confirmation.
//
//   wanyi_host_agent [--backend claude|stub] [--settings PATH] [--db PATH]
//                    [--workspace DIR] [--router-model MODEL] [--trace] [--show-cot]
//
// Commands: /new <text>, /resume <id> <text>, /tasks, /context, /cot, /quit.

#include "agent/agent_core.hpp"
#include "agent/basic_rules.hpp"
#include "agent/compressor_chain.hpp"
#include "boundary_prompt.hpp"
#include "claude_settings.hpp"
#include "host_capabilities.hpp"
#include "host_tools.hpp"
#include "memory_file.hpp"
#include "linux_adapters.hpp"
#if defined(AGENT_HAVE_CLAUDE)
#include "claude_inference.hpp"
#endif
#if defined(AGENT_HAVE_HTTP)
#include "http_router.hpp"
#endif
#if defined(AGENT_HAVE_SQLITE)
#include "sqlite_store.hpp"
#endif

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

namespace {

using namespace agent;

// Live display of streamed model deltas: chain-of-thought (when show_cot is
// on) and reply text. A newline ends each run; the final AgentResponse is
// suppressed when it is exactly the text already streamed.
class StreamPrinter {
public:
    void on_delta(bool reasoning, const std::string& delta) {
        if (reasoning && !show_cot) return;
        const char mode = reasoning ? 'c' : 't';
        if (mode != mode_) {
            if (mode_ != 0) std::cout << "\n";
            mode_ = mode;
            std::cout << (reasoning ? "cot: " : "reply: ") << std::flush;
        }
        if (!reasoning) streamed_text_ += delta;
        std::cout << delta << std::flush;
    }
    // Called when a final response is published; true when it was already
    // streamed verbatim and should not be printed again.
    bool consumed(const AgentResponse& response) {
        if (mode_ != 0) {
            std::cout << "\n";
            mode_ = 0;
        }
        const bool same = response.kind == ResponseKind::reply && !response.is_error &&
                          !streamed_text_.empty() &&
                          streamed_text_ == std::string(response.text.c_str(), response.text.size());
        streamed_text_.clear();
        return same;
    }
    bool show_cot = false;

private:
    char mode_ = 0;
    std::string streamed_text_;
};

class HostOutput final : public IAgentOutput {
public:
    explicit HostOutput(StreamPrinter& printer) : printer_(printer) {}
    bool publish(const AgentResponse& response) noexcept override {
        last = response;
        ++count;
        if (printer_.consumed(response)) {
            return true;
        }
        const char* label = response.kind == ResponseKind::approval_request ? "approval"
                            : response.kind == ResponseKind::retry_notice    ? "retry"
                            : response.is_error                              ? "error"
                                                                             : "agent";
        std::cout << label << "[task:" << response.task_id << "]: " << response.text.c_str()
                  << std::endl;
        return true;
    }
    AgentResponse last;
    std::size_t count = 0;

private:
    StreamPrinter& printer_;
};

struct Options {
    bool stub = false;
    bool trace = false;
    bool show_cot = false;
    bool stream = true;
    std::string settings_path;
    std::string db_path;
    std::string workspace = ".";
    std::string router_model;
};

bool parse_options(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool has_value = i + 1 < argc;
        if (arg == "--backend" && has_value) {
            const std::string value = argv[++i];
            if (value == "stub") options.stub = true;
            else if (value != "claude") return false;
        } else if (arg == "--settings" && has_value) {
            options.settings_path = argv[++i];
        } else if (arg == "--db" && has_value) {
            options.db_path = argv[++i];
        } else if (arg == "--workspace" && has_value) {
            options.workspace = argv[++i];
        } else if (arg == "--router-model" && has_value) {
            options.router_model = argv[++i];
        } else if (arg == "--trace") {
            options.trace = true;
        } else if (arg == "--show-cot") {
            options.show_cot = true;
        } else if (arg == "--no-stream") {
            options.stream = false;
        } else {
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    using namespace agent::host;
    using namespace agent::linux_port;

    Options options;
    if (!parse_options(argc, argv, options)) {
        std::cerr << "usage: " << argv[0]
                  << " [--backend claude|stub] [--settings PATH] [--db PATH]"
                     " [--workspace DIR] [--router-model MODEL] [--trace] [--show-cot]"
                     " [--no-stream]\n";
        return 2;
    }

    HostToolExecutor tools(std::filesystem::weakly_canonical(options.workspace).string());
    CapabilityPolicy policy(host_capabilities());

    FixedEventQueue events;
    LinuxAgentStore memory_store;
    ITaskSnapshotStore* snapshots = &memory_store;
    ITaskMemory* memory = &memory_store;
    std::string db_path = options.db_path;
    if (db_path.empty()) {
        const char* home = std::getenv("HOME");
        if (home != nullptr && *home != '\0') db_path = std::string(home) + "/.wanyi-host/agent.db";
    }
#if defined(AGENT_HAVE_SQLITE)
    sqlite::SqliteAgentStore sqlite_store;
    if (!db_path.empty()) {
        std::error_code ec;
        const std::filesystem::path parent = std::filesystem::path(db_path).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent, ec);
        if (!sqlite_store.open(db_path.c_str())) {
            std::cerr << "cannot open " << db_path << ": " << sqlite_store.last_error() << "\n";
            return 2;
        }
        snapshots = &sqlite_store;
        memory = &sqlite_store;
    }
#else
    (void)db_path;
#endif
    // The workspace memory.md is the agent's long-term memory: Core + Notes
    // sections are recalled every turn within MemoryText capacity (Archive
    // lines are reachable through the memory tool's search). Bounded tiering
    // lives in the tool; SQLite remains the task/memory store underneath.
    host::MemoryFileStore file_memory(
        memory, (std::filesystem::path(std::filesystem::weakly_canonical(options.workspace)) /
                 host::kMemoryFileName).string());
    memory = &file_memory;

    ApproxTokenCounter tokens;
    BoundedExtractiveCompressor compressor;
    BasicSensorRules rules;
    LoopbackNetworkClient network;
    StreamTracer tracer(std::cerr);
    StreamPrinter stream_printer;
    stream_printer.show_cot = options.show_cot;
    HostOutput output(stream_printer);

    // Model backends: Claude Messages (Anthropic-compatible) from the user's
    // Claude Code settings, or the deterministic local stubs.
    std::unique_ptr<ITaskRouter> router_owner;
    std::unique_ptr<IInferenceEngine> inference_owner;
    StubTaskRouter stub_router;
    StubInferenceEngine stub_inference;
    ITaskRouter* router = &stub_router;
    IInferenceEngine* inference = &stub_inference;
    std::uint32_t wait_timeout_ms = 2000;
    std::string model_description = "stub";
    bool show_cot = options.show_cot;
#if defined(AGENT_HAVE_CLAUDE) && defined(AGENT_HAVE_HTTP)
    std::unique_ptr<claude::ClaudeInferenceEngine> claude_engine;
    std::unique_ptr<http::CurlModelTaskRouter> claude_router;
    const bool have_http = true;
#else
    const bool have_http = false;
#endif

    if (!options.stub) {
#if defined(AGENT_HAVE_CLAUDE) && defined(AGENT_HAVE_HTTP)
        const ClaudeSettings settings = load_claude_settings(options.settings_path);
        if (!settings.usable()) {
            std::cerr << "model settings unavailable: " << settings.error
                      << " (run with --backend stub for the offline demo)\n";
            return 2;
        }
        claude::ClaudeConfig config;
        config.api_key = settings.api_key;
        config.base_url = settings.base_url;
        config.model = settings.model;
        config.effort = "medium";
        config.boundaries = prompt::boundary_prompt(host_capabilities());
        config.boundaries +=
            "\nMemory policy: you maintain the workspace memory.md yourself. It has Core (always-relevant, "
            "pinned), Notes (durable facts; at most 20, oldest overflow into Archive) and Archive (searchable "
            "with memory search). When the user states a durable preference, personal fact or standing "
            "constraint, or corrects or withdraws one, update memory.md in that same turn without being asked: "
            "write new facts (memory write), replace outdated ones (memory replace <old> => <new>), pin unless-"
            "always-relevant ones (memory pin <text>), move unimportant ones to archive (memory move <text>), "
            "delete ones no longer true (memory delete <text>). Keep entries short, one fact per line; do not "
            "record transient task details.";
        config.stream = options.stream;
        claude_engine = std::make_unique<claude::ClaudeInferenceEngine>(config);

        claude::RouterConfig router_config;
        router_config.api_key = settings.api_key;
        router_config.base_url = settings.base_url;
        // Route with the main model by default: a small router model that
        // hangs would stall every turn until the routing timeout, then fall
        // back to "continue active" and never switch tasks.
        router_config.model = options.router_model.empty() ? settings.model
                                                           : options.router_model;
        router_config.effort = "low";
        router_config.max_tokens = 2048;
        router_config.http_timeout_ms = 20000;
        claude_router = std::make_unique<http::CurlModelTaskRouter>(router_config);
        router = claude_router.get();
        inference = claude_engine.get();
        // Chain-of-thought display, toggled by --show-cot or /cot at runtime.
        // It is the model's thinking blocks as returned by the endpoint; some
        // endpoints (Anthropic-compatible proxies) omit them, in which case
        // nothing is printed. Not saved to task memory.
        if (options.stream) {
            claude_engine->set_delta_sink([&stream_printer](bool reasoning, const std::string& delta) {
                stream_printer.on_delta(reasoning, delta);
            });
        } else {
            claude_engine->set_reasoning_sink([&show_cot](const std::string& thinking) {
                if (!show_cot) return;
                std::cout << "cot: " << thinking << std::endl;
            });
        }
        wait_timeout_ms = 120000;
        model_description = config.model + " @ " + config.base_url +
                            " (router: " + router_config.model + ")";
#else
        std::cerr << "built without libcurl: model backends unavailable (use --backend stub)\n";
        return 2;
#endif
    }
    (void)have_http;

    AgentLimits limits;
    limits.max_tool_steps = kToolStepCapacity;
    limits.max_retries = 2;
    limits.retry_backoff_ms = 500;
    limits.retry_backoff_max_ms = 5000;
    SessionPolicy session;
    session.new_session_gap_ms = 30ULL * 60ULL * 1000ULL;
    session.compact_after_turns = 20;
    ContextBudget budget;
    budget.max_tokens = 2048;

    AgentCore core(events, *snapshots, *router, *memory, tokens, &compressor, rules, output,
                   inference, &network, &tools, budget, AgentTimeouts{wait_timeout_ms, 300000},
                   limits, &policy, nullptr, nullptr, nullptr, ConsolidationPolicy{}, session);
    if (options.trace) {
        core.set_tracer(&tracer);
    }
#if defined(AGENT_HAVE_CLAUDE) && defined(AGENT_HAVE_HTTP)
    if (claude_engine) {
        ToolCatalog catalog;
        if (!core.model_tool_catalog(catalog)) {
            std::cerr << "cannot read the tool catalog\n";
            return 2;
        }
        claude_engine->set_tools(claude::tools_from_catalog(catalog));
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
    std::cout << "Host agent (" << model_description << "), workspace "
              << std::filesystem::weakly_canonical(options.workspace).string() << "\n"
              << "Commands: /new <text>, /resume <id> <text>, /tasks, /context, /cot, /quit\n";

    const auto start = std::chrono::steady_clock::now();
    const auto now_ms = [&start] {
        return static_cast<std::uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start)
                .count());
    };
    std::string line;
    std::uint32_t event_id = 1;
    while (std::cout << "> " && std::getline(std::cin, line)) {
        if (line == "/quit") break;
        if (line == "/cot") {
            show_cot = !show_cot;
            stream_printer.show_cot = show_cot;
            std::cout << "cot display " << (show_cot ? "on" : "off") << "\n";
            continue;
        }
        if (line == "/context") {
            const TaskId task_id = core.tasks().has_active_task()
                                       ? core.tasks().active_task().id
                                       : 0;
            std::cout << "budget: max_tokens=" << budget.max_tokens
                      << " trigger=" << (budget.max_tokens * budget.trigger_percent / 100)
                      << " target=" << (budget.max_tokens * budget.target_percent / 100)
                      << " (approx 4 bytes/token)\n";
            std::cout << "core capacities: Text=" << (kTextCapacity - 1)
                      << " ToolArgs=" << (kToolArgsCapacity - 1)
                      << " MemoryText=" << (kMemoryContextCapacity - 1)
                      << " TaskTitle=" << (kTaskTitleCapacity - 1)
                      << " TaskSummary=" << (kTaskSummaryCapacity - 1)
                      << " tool_steps=" << kToolStepCapacity
                      << " tools=" << kToolCatalogCapacity << "\n";
            if (task_id != 0) {
                TaskSnapshot snap;
                if (core.tasks().load(task_id, snap)) {
                    std::cout << "task #" << snap.id << " turns=" << snap.turn_count
                              << " title(" << snap.title.size() << ")=" << snap.title.c_str()
                              << "\n  summary(" << snap.summary.size() << "): "
                              << snap.summary.c_str() << "\n";
                }
                MemoryContext ctx;
                const bool recall_ok = memory->recall(task_id, Text{}, ctx);
                bool user_truncated = false;
                const bool facts_ok =
                    memory->recall_user_facts(ctx.user_facts, user_truncated);
                ctx.summary = snap.summary;
                std::cout << "recalled=" << (recall_ok && facts_ok ? "ok" : "failed")
                          << "\n";
                auto show = [](const char* name, const char* data, std::size_t size) {
                    std::cout << "  " << name << " (" << size << "B):\n";
                    if (size == 0) {
                        std::cout << "    (empty)\n";
                        return;
                    }
                    std::string text(data, size);
                    std::size_t start = 0;
                    while (start < text.size()) {
                        const std::size_t end = text.find('\n', start);
                        const std::size_t len = end == std::string::npos ? text.size() - start
                                                                         : end - start;
                        std::cout << "    " << text.substr(start, len) << "\n";
                        if (end == std::string::npos) break;
                        start = end + 1;
                    }
                };
                show("recent", ctx.recent.c_str(), ctx.recent.size());
                show("protected_facts", ctx.protected_facts.c_str(),
                     ctx.protected_facts.size());
                show("user_facts", ctx.user_facts.c_str(), ctx.user_facts.size());
                show("archive", ctx.archive.c_str(), ctx.archive.size());
                std::cout << "  recent_truncated=" << (ctx.recent_truncated ? 1 : 0)
                          << " user_facts_truncated=" << (user_truncated ? 1 : 0) << "\n";
                std::uint32_t approx = 0;
                tokens.count(snap, AgentEvent{}, ctx, approx);
                std::cout << "approx input tokens (without new event, system prompt and "
                             "tools): "
                          << approx << "\n";
            } else {
                std::cout << "no active task (start one with /new <text>)\n";
            }
            if (!options.stub) {
                std::cout << "system prompt: " << std::strlen(claude::agent_system_prompt())
                          << "B + boundaries "
                          << prompt::boundary_prompt(host_capabilities()).size() << "B\n";
                ToolCatalog model_catalog;
                if (core.model_tool_catalog(model_catalog)) {
                    std::cout << "model tools offered: " << model_catalog.count << "\n";
                    for (std::size_t i = 0; i < model_catalog.count; ++i) {
                        const ToolDescriptor& t = model_catalog.items[i];
                        std::cout << "  - " << t.name.c_str();
                        if (t.user_only) std::cout << " (user_only)";
                        std::cout << "\n";
                    }
                }
            }
            continue;
        }
        if (line == "/tasks") {
            if (core.tasks().has_active_task()) {
                const TaskSnapshot& t = core.tasks().active_task();
                std::cout << "active #" << t.id << " " << t.title.c_str() << " | "
                          << t.summary.c_str() << "\n";
            }
            TaskSnapshotList list;
            if (snapshots->list_suspended(list)) {
                for (std::size_t i = 0; i < list.count; ++i) {
                    std::cout << "suspended #" << list.items[i].id << " "
                              << list.items[i].title.c_str() << " | "
                              << list.items[i].summary.c_str() << "\n";
                }
            }
            continue;
        }
        AgentEvent event;
        event.id = event_id++;
        event.timestamp_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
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
            if (end == id_text.c_str() || *end != '\0' || parsed == 0 || parsed > UINT32_MAX) {
                std::cout << "invalid task id\n";
                continue;
            }
            event.task_route_hint = TaskRouteHint::resume_task;
            event.requested_task_id = static_cast<TaskId>(parsed);
            line.erase(0, id_end + 1);
        }
        if (!event.text.assign(line.c_str())) {
            std::cout << "input exceeds the core's fixed text capacity ("
                      << (kTextCapacity - 1) << " bytes)\n";
            continue;
        }
        if (!events.try_push(event)) {
            std::cout << "event queue full\n";
            continue;
        }
        for (;;) {
            const TickResult result = core.tick(now_ms());
            if (result == TickResult::idle) break;
            if (core.pending_approval() != nullptr) {
                std::string answer;
                std::cout << "approve? [y/N] ";
                if (!std::getline(std::cin, answer)) answer.clear();
                core.resolve_approval(answer == "y" || answer == "yes");
                continue;
            }
            if (result == TickResult::waiting) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
#if defined(AGENT_HAVE_HTTP)
        if (claude_router && !claude_router->last_error().empty()) {
            std::cerr << "route: " << claude_router->last_error() << "\n";
            claude_router->clear_error();
        }
#endif
#if defined(AGENT_HAVE_CLAUDE)
        if (claude_engine && !claude_engine->last_error().empty()) {
            std::cerr << "model: " << claude_engine->last_error() << "\n";
        }
#endif
    }
    return 0;
}
