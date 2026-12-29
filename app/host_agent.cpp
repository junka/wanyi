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
// Commands: /new [text], /resume <id> <text>, /tasks, /context, /cot, /sleep,
//           /voice [audio-file | seconds], /tts [on|off], /quit.

#include "agent/agent_core.hpp"
#include "agent/basic_rules.hpp"
#include "agent/compressor_chain.hpp"
#include "boundary_prompt.hpp"
#include "claude_settings.hpp"
#include "guard.hpp"
#include "hooks.hpp"
#include "os_primitives.hpp"
#include "host_capabilities.hpp"
#include "host_tools.hpp"
#include "agent/long_term_memory.hpp"
#include "markdown_memory_io.hpp"
#include "plugin.hpp"
#include "skill.hpp"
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

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <unistd.h>

namespace {

using namespace agent;

// Terminal presentation for the host agent. Plain text only (no TUI, no ANSI
// cursor control): the final product will carry this in a GUI, so the
// terminal just needs clear, readable structure.
//
//   reply    │ <streamed reply text, wrapped to kWidth with aligned
//            │ continuation lines>
//   thinking │ <chain-of-thought, shown only when /cot is on; each thinking
//            │ block is wrapped the same way, never mixed into the reply>
//   tool ok: <name> / tool failed: <name>
//   agent    │ <a final response that was not streamed verbatim>
//   approval │ <tool call waiting for y/N>
//   error    │ <error response>
class Terminal {
public:
    static constexpr std::size_t kWidth = 88;
    static constexpr const char* kReplyPrefix = "reply    \xE2\x94\x82 ";
    static constexpr const char* kThinkPrefix = "thinking \xE2\x94\x82 ";
    static constexpr const char* kAgentPrefix = "agent    \xE2\x94\x82 ";
    static constexpr const char* kErrorPrefix = "error    \xE2\x94\x82 ";

    void configure(bool show_cot) {
        if (!show_cot && mode_ == 'c') end_line();
        show_cot_ = show_cot;
    }
    bool show_cot() const noexcept { return show_cot_; }

    // One SSE delta (streaming on) or a whole thinking block (no streaming).
    void on_delta(bool reasoning, const std::string& delta) {
        if (reasoning && !show_cot_) return;
        const char mode = reasoning ? 'c' : 't';
        if (mode_ != mode) {
            end_line();
            mode_ = mode;
            if (!std::cout.good()) return;
            write_prefix(reasoning ? kThinkPrefix : kReplyPrefix);
        }
        if (!reasoning) streamed_text_ += delta;
        write_wrapped(delta);
        std::cout << std::flush;
    }

    void on_thinking(const std::string& thinking) {
        if (!show_cot_ || thinking.empty()) return;
        on_delta(true, thinking);
        end_line();
    }

    // Tool calls and retries from the core tracer stay visible without
    // --trace.
    void on_trace(const TraceEvent& event) {
        if (event.kind == TraceKind::tool_step && event.tool != nullptr) {
            end_line();
            std::cout << "  " << (event.failed ? "tool failed: " : "tool ok: ")
                      << event.tool->c_str() << "\n";
        } else if (event.kind == TraceKind::retry_scheduled ||
                   event.kind == TraceKind::retry_stopped) {
            end_line();
            std::cout << "  " << (event.kind == TraceKind::retry_scheduled ? "retrying: "
                                                                          : "stopped: ")
                      << (event.detail != nullptr ? event.detail : "") << "\n";
        }
        std::cout << std::flush;
    }

    // Final AgentResponse from the core. True when the reply was already
    // streamed verbatim (the caller must not print it again).
    bool consumed(const AgentResponse& response) {
        end_line();
        const bool same = response.kind == ResponseKind::reply && !response.is_error &&
                          !streamed_text_.empty() &&
                          streamed_text_ == std::string(response.text.c_str(), response.text.size());
        streamed_text_.clear();
        return same;
    }

    void show_response(const AgentResponse& response) {
        end_line();
        const char* prefix = kAgentPrefix;
        if (response.kind == ResponseKind::approval_request) prefix = "approval \xE2\x94\x82 ";
        else if (response.kind == ResponseKind::retry_notice) prefix = "retry    \xE2\x94\x82 ";
        else if (response.is_error) prefix = kErrorPrefix;
        std::cout << "\n";
        write_prefix(prefix);
        write_wrapped(response.text.c_str());
        std::cout << "\n" << std::flush;
    }

    void end_line() {
        if (mode_ != 0) {
            std::cout << "\n";
            mode_ = 0;
        }
    }

private:
    void write_prefix(const char* prefix) {
        std::cout << prefix;
        const std::size_t len = std::strlen(prefix);
        col_ = len;
        indent_ = len;
        // Continuation: spaces up to the separator, then the separator and a
        // space so wrapped lines align under the text.
        continuation_.assign(len, ' ');
        continuation_ += "\xE2\x94\x82 ";
    }

    // Display width of one UTF-8 character: CJK ideographs and full-width
    // punctuation take two terminal columns, everything else one.
    static std::size_t utf8_len(const std::string& text, std::size_t i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        std::size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        return std::min(len, text.size() - i);
    }

    static unsigned decode_utf8(const std::string& text, std::size_t i, std::size_t len) {
        unsigned cp = static_cast<unsigned char>(text[i]);
        if (len == 2) cp = ((cp & 0x1F) << 6) | (static_cast<unsigned char>(text[i + 1]) & 0x3F);
        else if (len == 3) {
            cp = ((cp & 0x0F) << 12) | ((static_cast<unsigned char>(text[i + 1]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(text[i + 2]) & 0x3F);
        } else if (len == 4) {
            cp = ((cp & 0x07) << 18) | ((static_cast<unsigned char>(text[i + 1]) & 0x3F) << 12) |
                 ((static_cast<unsigned char>(text[i + 2]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(text[i + 3]) & 0x3F);
        }
        return cp;
    }

    static std::size_t display_width(unsigned cp) {
        if ((cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) ||
            (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
            (cp >= 0xFE30 && cp <= 0xFE4F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
            (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1FAFF)) {
            return 2;
        }
        return 1;
    }

    // Writes text at the current column, wrapping at kWidth with continuation
    // lines aligned under the text. Explicit newlines continue at the same
    // alignment. UTF-8 characters are never split; CJK characters use two
    // display columns. ASCII words are kept whole when a space is nearby.
    void write_wrapped(const std::string& text) {
        std::size_t i = 0;
        while (i < text.size()) {
            if (text[i] == '\n') {
                std::cout << "\n" << continuation_;
                col_ = indent_;
                ++i;
                continue;
            }
            const std::size_t len = utf8_len(text, i);
            const unsigned cp = decode_utf8(text, i, len);
            const std::size_t w = display_width(cp);
            // ASCII prose: if this byte starts a word, measure the whole word
            // and wrap before it when it would cross the margin.
            if (cp <= 0x7F && cp != ' ' && w == 1 &&
                (i == 0 || text[i - 1] == ' ' || text[i - 1] == '\n')) {
                std::size_t word_end = i;
                std::size_t word_w = 0;
                while (word_end < text.size() && text[word_end] != ' ' &&
                       text[word_end] != '\n') {
                    const std::size_t l = utf8_len(text, word_end);
                    word_w += display_width(decode_utf8(text, word_end, l));
                    word_end += l;
                }
                if (col_ > indent_ && col_ + word_w > kWidth) {
                    std::cout << "\n" << continuation_;
                    col_ = indent_;
                }
            }
            if (col_ + w > kWidth) {
                std::cout << "\n" << continuation_;
                col_ = indent_;
            }
            std::cout.write(text.data() + i, static_cast<std::streamsize>(len));
            col_ += w;
            i += len;
        }
    }

    bool show_cot_ = false;
    char mode_ = 0;  // 0 none, 'c' thinking, 't' reply
    std::size_t col_ = 0;
    std::size_t indent_ = 0;
    std::string continuation_;
    std::string streamed_text_;
};

class HostOutput final : public IAgentOutput {
public:
    HostOutput(Terminal& term, host::HookRunner& hooks,
               const host::IOsPrimitives& os, const bool& speak_replies)
        : term_(term), hooks_(hooks), os_(os), speak_replies_(speak_replies) {}
    bool publish(const AgentResponse& response) noexcept override {
        last = response;
        ++count;
        if (term_.consumed(response)) {
            // A streamed reply was already shown; hooks still fire.
        } else {
            term_.show_response(response);
        }
        const std::string text(response.text.c_str(), response.text.size());
        host::HookPayload payload;
        payload.text = text;
        payload.task_id = response.task_id;
        payload.is_error = response.is_error;
        host::HookEvent event = host::HookEvent::turn_finished;
        if (response.kind == ResponseKind::approval_request) {
            event = host::HookEvent::approval_request;
        } else if (response.kind == ResponseKind::retry_notice) {
            event = host::HookEvent::retry;
        } else if (response.is_error) {
            event = host::HookEvent::error;
        }
        hooks_.fire(event, payload);
        // Speech output (platform capability): with `/tts on`, replies and
        // approval requests are spoken while the terminal stays usable.
        if (speak_replies_ && !response.is_error && !text.empty() &&
            (response.kind == ResponseKind::reply ||
             response.kind == ResponseKind::approval_request)) {
            host::SpeechOutput speech;
            if (!os_.speak_text(text, speech) && !speech.error.empty()) {
                std::cerr << "tts: " << speech.error << "\n";
            }
        }
        return true;
    }
    AgentResponse last;
    std::size_t count = 0;

private:
    Terminal& term_;
    host::HookRunner& hooks_;
    const host::IOsPrimitives& os_;
    const bool& speak_replies_;
};

// Trace adapter that combines the human-readable terminal events (tool calls,
// retries) with the optional --trace stream.
class HostTracer final : public IAgentTracer {
public:
    HostTracer(Terminal& term, bool verbose, host::HookRunner& hooks)
        : term_(term), verbose_(verbose), hooks_(hooks) {}
    void on_trace(const TraceEvent& event) noexcept override {
        term_.on_trace(event);
        if (verbose_) stream_.on_trace(event);
        if (event.kind == TraceKind::tool_step && event.tool != nullptr) {
            host::HookPayload payload;
            payload.task_id = event.task_id;
            payload.tool.assign(event.tool->c_str(), event.tool->size());
            if (event.detail != nullptr) payload.text = event.detail;
            payload.is_error = event.failed;
            hooks_.fire(host::HookEvent::tool_result, payload);
        } else if (event.kind == TraceKind::turn_started) {
            host::HookPayload payload;
            payload.task_id = event.task_id;
            hooks_.fire(host::HookEvent::turn_started, payload);
        }
    }

private:
    Terminal& term_;
    bool verbose_;
    host::HookRunner& hooks_;
    agent::linux_port::StreamTracer stream_{std::cerr};
};

struct Options {
    bool stub = false;
    bool trace = false;
    bool show_cot = false;
    bool stream = true;
    std::string settings_path;
    std::string db_path;
    std::string workspace = ".";
    std::string skills_dir;
    std::string plugins_dir;
    std::string hooks_dir;
    bool notify = true;
    bool speak = false;
    std::string router_model;
};

std::string trim_copy(const std::string& text) {
    std::size_t b = 0, e = text.size();
    while (b < e && (text[b] == ' ' || text[b] == '\t' || text[b] == '\r' || text[b] == '\n')) ++b;
    while (e > b && (text[e - 1] == ' ' || text[e - 1] == '\t' || text[e - 1] == '\r' ||
                     text[e - 1] == '\n')) {
        --e;
    }
    return text.substr(b, e - b);
}

// A random task name for a bare `/new` (new session with no text yet): time
// of day plus four random letters, e.g. "新任务 1530-kfqx".
std::string random_session_title() {
    static const char kLetters[] = "abcdefghijklmnopqrstuvwxyz";
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    char stamp[16];
    std::strftime(stamp, sizeof(stamp), "%H%M", &local);
    const std::uint32_t seed = static_cast<std::uint32_t>(
        std::chrono::steady_clock::now().time_since_epoch().count() ^
        static_cast<std::uint64_t>(::getpid()) * 2654435761ULL ^ now);
    std::uint32_t x = seed != 0 ? seed : 0x9E3779B9u;
    std::string suffix;
    for (int i = 0; i < 4; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        suffix += kLetters[x % 26u];
    }
    return std::string("新任务 ") + stamp + "-" + suffix;
}

AgentEvent make_event(std::uint32_t id) {
    AgentEvent event;
    event.id = id;
    event.timestamp_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    return event;
}

// Starts a new task through the core's task stack without routing: used by a
// bare `/new` (the user wants a fresh session, not a model turn). The current
// active task is suspended by TaskStack::apply_route; the event text names
// the session ("new session ...") because a TaskSnapshot has no empty-title
// state and the title comes from the decision.
bool start_empty_session(AgentCore& core, std::uint32_t& event_id, std::string& error) {
    AgentEvent event = make_event(event_id++);
    event.task_route_hint = TaskRouteHint::new_task;
    event.text.assign("new session");
    TaskRouteDecision decision;
    decision.action = TaskRouteAction::new_task;
    const std::string title = random_session_title();
    if (!decision.new_task_title.assign(title.c_str())) {
        error = "cannot build the new task title";
        return false;
    }
    TaskId bound = 0;
    if (!core.tasks().apply_route(decision, event, nullptr, 0, bound)) {
        error = "cannot start a new task (task store unavailable)";
        return false;
    }
    return true;
}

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
        } else if (arg == "--skills" && has_value) {
            options.skills_dir = argv[++i];
        } else if (arg == "--plugins" && has_value) {
            options.plugins_dir = argv[++i];
        } else if (arg == "--hooks" && has_value) {
            options.hooks_dir = argv[++i];
        } else if (arg == "--no-notify") {
            options.notify = false;
        } else if (arg == "--speak") {
            options.speak = true;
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
                     " [--workspace DIR] [--skills DIR] [--plugins DIR] [--hooks DIR]"
                     " [--router-model MODEL] [--trace] [--show-cot] [--no-stream] [--no-notify]"
                     " [--speak]\n";
        return 2;
    }

    const std::filesystem::path workspace_path =
        std::filesystem::weakly_canonical(options.workspace);
    HostToolExecutor tools(workspace_path.string());

    // Process plugins: <workspace>/plugins and ~/.wanyi-host/plugins. Each
    // plugin.json adds one tool through the same capability list as the
    // built-ins (catalog, policy and boundary prompt stay in step).
    host::PluginCatalog plugins;
    const std::string plugins_dir = options.plugins_dir.empty()
                                        ? (workspace_path / "plugins").string()
                                        : options.plugins_dir;
    plugins.load(plugins_dir);
    {
        const char* home_env = std::getenv("HOME");
        if (home_env != nullptr && *home_env != '\0') {
            plugins.add(std::string(home_env) + "/.wanyi-host/plugins");
        }
    }
    if (!plugins.errors().empty()) {
        std::cerr << "plugin skipped: " << plugins.last_error() << "\n";
    }
    host::CombinedCapabilities combined;
    std::string plugin_error;
    if (!combined.add_plugins(plugins, plugin_error)) {
        std::cerr << "plugins rejected: " << plugin_error << "\n";
        return 2;
    }
    tools.set_plugins(&plugins);
    tools.set_capabilities(combined.set());
    host::HostToolPolicy policy(combined.set());

    // Hooks: shell scripts under <workspace>/hooks or ~/.wanyi-host/hooks,
    // named <event>.sh (turn_finished, tool_call, approval_request, error,
    // retry, ...), driven from the tracer/output below. The built-in desktop
    // notification is on unless --no-notify.
    host::HookRunner hooks(workspace_path.string());
    {
        const char* home_env = std::getenv("HOME");
        if (home_env != nullptr && *home_env != '\0') {
            hooks.load(std::string(home_env) + "/.wanyi-host/hooks");
        }
    }
    hooks.load(options.hooks_dir.empty() ? (workspace_path / "hooks").string()
                                         : options.hooks_dir);
    hooks.set_system_notify(options.notify);
    tools.set_hooks(&hooks);
    // OS primitives: the Linux desktop backend (notifications, clipboard,
    // open_url, calendar/contacts/location, system actions). Another platform
    // plugs its own IOsPrimitives implementation here.
    host::LinuxOs os_backend;
    tools.set_os(&os_backend);

    // Workspace skills: <workspace>/skills and ~/.wanyi-host/skills (the
    // workspace wins on a name clash). Loaded once at startup; the system
    // prompt carries only a short index, full instructions come through the
    // `skill` tool on demand.
    host::SkillCatalog skills;
    const std::string skills_dir = options.skills_dir.empty()
                                       ? (workspace_path / "skills").string()
                                       : options.skills_dir;
    skills.load(skills_dir);
    const char* home_env = std::getenv("HOME");
    if (home_env != nullptr && *home_env != '\0') {
        skills.add(std::string(home_env) + "/.wanyi-host/skills");
    }
    tools.set_skills(&skills);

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
    // Long-term memory is a core module (agent::LongTermMemory): tiers,
    // categories and rules live in agent_core; the platform supplies only the
    // raw line IO (MarkdownMemoryIo over <workspace>/memory.md). The store
    // decorator appends the bounded recall view to every turn's context; the
    // SQLite store remains the per-task memory underneath.
    const std::string memory_path =
        (std::filesystem::path(std::filesystem::weakly_canonical(options.workspace)) /
         "memory.md")
            .string();
    host::MarkdownMemoryIo memory_io(memory_path);
    agent::LongTermMemory long_term_memory(memory_io);
    agent::LongTermMemoryStore file_memory(memory, &long_term_memory);
    memory = &file_memory;
    tools.set_long_term_memory(&long_term_memory);

    ApproxTokenCounter tokens;
    BoundedExtractiveCompressor compressor;
    BasicSensorRules rules;
    LoopbackNetworkClient network;
    Terminal terminal;
    terminal.configure(options.show_cot);
    bool speak_replies = options.speak;
    HostOutput output(terminal, hooks, os_backend, speak_replies);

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
    std::string settings_model_name = "stub";
#if defined(AGENT_HAVE_CLAUDE) && defined(AGENT_HAVE_HTTP)
    std::unique_ptr<claude::ClaudeInferenceEngine> claude_engine;
    std::unique_ptr<http::CurlModelTaskRouter> claude_router;
    const bool have_http = true;
#else
    const bool have_http = false;
#endif

    // Tracks which screenshot capture has been attached to a request; the
    // image lookup lambda captures it, so it must outlive the setup block.
    std::uint64_t attached_shot_seq = 0;
    std::uint64_t attached_cam_seq = 0;
    std::uint64_t attached_view_seq = 0;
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
        std::string boundaries = prompt::boundary_prompt(combined.set());
        boundaries +=
            "\nMemory policy: memory.md tiers mirror memory use: Core (pinned, always recalled), Insights "
            "(consolidated understanding), Notes (active facts; soft cap 60, least-recently-used overflow "
            "to Warm), Warm (semi-active; folded after unused for weeks) and Archive (cold history; "
            "search only). Organize facts by category so the memory stays navigable without growing the "
            "context. You decide the taxonomy at runtime and may make it as fine-grained as useful: "
            "write with `memory write 大类/小类/...::<fact>` (e.g. 学习/数学/代数::..., "
            "生活/吃喝/中餐::..., 运动/球类/羽毛球::...), use `memory classify <fact> => <category>` "
            "to file or re-file an existing entry, `memory rename-category <old> => <new>` to tidy "
            "the tree, and `memory category [prefix]` (or `memory category tree`) to review the "
            "taxonomy with counts. Keep top-level names stable and reuse existing nodes before "
            "inventing new ones; names <= 24 bytes per level, <= 4 levels. Only Core, Insights and as "
            "many Notes as fit the per-turn budget enter the context automatically; everything else "
            "is reached through remember/history/category/search. "
            "Entries are immutable: never "
            "rewrite or delete a fact. Facts can be wrong or only true under some conditions, so history "
            "must survive revision: to correct or withdraw, mark the old entry superseded (memory "
            "supersede <old>, or memory replace <old> => <new> which supersedes it and writes the new "
            "statement as a fresh entry with its own timestamp) - the old line keeps its text and gets a "
            "[superseded time] tag in Archive. A correction may itself be wrong or condition-dependent: "
            "do not treat the newest line as final. When you recall, use memory remember <query> (searches "
            "all tiers, marks hits used, brings Warm/Archive hits back to Notes); when a topic recurs or "
            "two entries disagree, use memory history <query> to see every version oldest first, compare "
            "them, and if a stable understanding emerges record it with memory insight <text> (always "
            "recalled). When the user states a durable preference, fact or constraint, update memory.md "
            "in that same turn without being asked: write new facts (memory write), pin always-relevant "
            "ones (memory pin <text>), move unimportant ones to archive (memory move <text>). Keep entries "
            "short, one fact per line; do not record transient task details. Entries carry a timestamp and "
            "location tag added automatically by the memory tool: '[YYYY-MM-DD HH:MM @place]'. When the "
            "user changes place (a new wifi/network or city), record a sparse location note once, not on "
            "every turn; while moving, location notes may be updated more often as the place changes.";
        // Environment block: the few facts that change between runs (the
        // prompt itself stays stable for caching; only this tail varies).
        std::string environment;
        {
            std::time_t now = std::time(nullptr);
            std::tm local{};
            localtime_r(&now, &local);
            char date[32];
            std::strftime(date, sizeof(date), "%Y-%m-%d", &local);
            environment += "  date: ";
            environment += date;
            environment += "\n  workspace: ";
            environment += workspace_path.string();
            environment += "\n  platform: Linux\n  shell: bash (through the `bash` tool, working "
                           "directory = workspace)\n";
            environment += "  model: ";
            environment += config.model;
            environment += "\n";
        }
        config.system_prompt =
            prompt::host_system_prompt(boundaries, skills.index_prompt(), environment);
        config.stream = options.stream;
        settings_model_name = config.model;
        claude_engine = std::make_unique<claude::ClaudeInferenceEngine>(config);
        // Vision: when the model called `screenshot` in this turn, the capture
        // is attached to the next inference request(s) of the turn as an image
        // block so it can read the screen and pick coordinates. Each capture
        // is attached once (until the next capture or the turn's end).
        claude_engine->set_image_lookup([&tools, &attached_shot_seq, &attached_cam_seq,
                                         &attached_view_seq](std::uint32_t) {
            std::vector<claude::ImageInput> out;
            const ScreenShot& shot = tools.last_screenshot();
            if (shot.ok() && tools.screenshot_seq() != attached_shot_seq) {
                attached_shot_seq = tools.screenshot_seq();
                out.push_back({shot.media_type, shot.base64});
            }
            // A camera frame attaches the same way when the model asked to
            // look through the camera (a fixed camera for "看看周围环境").
            const CameraFrame& cam = tools.last_camera_frame();
            if (cam.ok() && tools.camera_seq() != attached_cam_seq) {
                attached_cam_seq = tools.camera_seq();
                out.push_back({cam.media_type, cam.base64});
            }
            // A local image opened with view_image (e.g. checking a Blender
            // render) attaches once, like a screenshot.
            const ScreenShot& view = tools.last_local_image();
            if (view.ok() && tools.local_image_seq() != attached_view_seq) {
                attached_view_seq = tools.local_image_seq();
                out.push_back({view.media_type, view.base64});
            }
            return out;
        });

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
            claude_engine->set_delta_sink([&terminal](bool reasoning, const std::string& delta) {
                terminal.on_delta(reasoning, delta);
            });
        } else {
            claude_engine->set_reasoning_sink([&terminal](const std::string& thinking) {
                terminal.on_thinking(thinking);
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

    // Sleep-time consolidation: when the agent has been idle for 2 minutes,
    // the core's IMemoryCurator hook runs the memory pass (fold idle notes
    // into Warm, merge near-duplicates, rebuild the bounded profile); the
    // core also compacts the task context between turns via SessionPolicy and
    // the token-budget compressor.
    agent::LongTermMemoryCurator sleep_curator(long_term_memory);
    constexpr std::uint32_t kSleepIdleMs = 120000;
    constexpr std::uint32_t kSleepMinIntervalMs = 600000;
    ConsolidationPolicy consolidation;
    consolidation.idle_delay_ms = kSleepIdleMs;
    consolidation.min_interval_ms = kSleepMinIntervalMs;
    consolidation.target_bytes = static_cast<std::uint32_t>(MemoryText{}.capacity());

    AgentCore core(events, *snapshots, *router, *memory, tokens, &compressor, rules, output,
                   inference, &network, &tools, budget, AgentTimeouts{wait_timeout_ms, 300000},
                   limits, &policy, nullptr, nullptr, &sleep_curator, consolidation, session);
    HostTracer tracer(terminal, options.trace, hooks);
    core.set_tracer(&tracer);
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
              << workspace_path.string() << ", skills " << skills.skills().size()
              << ", plugins " << plugins.plugins().size() << "\n"
              << "Commands: /new [text], /resume <id> <text>, /tasks, /context, /cot, /sleep, "
                 "/voice [audio-file | seconds], /tts [on|off], /quit\n";

    const auto start = std::chrono::steady_clock::now();
    const auto now_ms = [&start] {
        return static_cast<std::uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start)
                .count());
    };
    // Sparse location memory: record a location note when the place changes
    // (wifi/network change) rather than on every turn; while moving (cellular
    // link up), update the note at most every kMovingNoteMs. Notes go through
    // the same memory.md tiers with the automatic time/place metadata.
    std::string last_place;
    std::chrono::steady_clock::time_point last_move_note{};
    bool has_move_note = false;
    const auto record_location_if_changed = [&]() {
        const host::LocationReading loc = os_backend.location_reading();
        if (loc.place.empty()) return;
        if (!long_term_memory.load()) return;
        bool dirty = false;
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_r(&now, &local);
        char when[32];
        std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &local);
        const std::string meta = std::string("[") + when + " @" + loc.place + "]";
        if (loc.moving) {
            const auto now_tp = std::chrono::steady_clock::now();
            if (!has_move_note || now_tp - last_move_note >= std::chrono::minutes(5)) {
                bool dup = false, over = false;
                std::string note = "移动中：" + (loc.detail.empty() ? loc.place : loc.detail);
                if (long_term_memory.add(note.c_str(), note.size(), meta.c_str(), "", dup,
                                         over)) {
                    dirty = true;
                }
                last_move_note = now_tp;
                has_move_note = true;
            }
        } else if (loc.place != last_place) {
            last_place = loc.place;
            has_move_note = false;
            bool dup = false, over = false;
            // The place label is "City, Country / wifi:SSID"; detail carries
            // coordinates and source when geolocated.
            std::string note = "位置：" + loc.place;
            if (loc.has_coords) {
                char coords[64];
                std::snprintf(coords, sizeof(coords), " (%.4f,%.4f)",
                              loc.latitude, loc.longitude);
                note += coords;
            }
            if (long_term_memory.add(note.c_str(), note.size(), meta.c_str(), "", dup, over)) {
                dirty = true;
            }
        }
        if (dirty) (void)long_term_memory.save();
    };
    if (!options.stub) record_location_if_changed();

    std::string line;
    std::uint32_t event_id = 1;
    while (std::cout << "> " && std::getline(std::cin, line)) {
        if (line == "/quit") break;
        if (line == "/cot") {
            terminal.configure(!terminal.show_cot());
            std::cout << "thinking display " << (terminal.show_cot() ? "on" : "off") << "\n";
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
                // Rebuild with the same environment block the model sees.
                std::time_t now = std::time(nullptr);
                std::tm local{};
                localtime_r(&now, &local);
                char date[32];
                std::strftime(date, sizeof(date), "%Y-%m-%d", &local);
                std::string environment = std::string("  date: ") + date + "\n  workspace: " +
                                          workspace_path.string() +
                                          "\n  platform: Linux\n  shell: bash (through the `bash` "
                                          "tool, working directory = workspace)\n  model: " +
                                          (options.stub ? "stub" : settings_model_name) + "\n";
                std::cout << "system prompt: "
                          << prompt::host_system_prompt(
                                 prompt::boundary_prompt(combined.set()),
                                 skills.index_prompt(), environment)
                                 .size()
                          << "B (" << skills.index_prompt().size() << "B skill index)\n";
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
        if (line == "/sleep") {
            // Manual sleep-time consolidation, same pass as the idle hook.
            sleep_curator.consolidate_now();
            std::cout << "sleep consolidation: " << sleep_curator.last_report().c_str() << "\n";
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
        if (line == "/tts" || line.compare(0, 5, "/tts ") == 0) {
            // Speech output (platform capability): when on, every reply and
            // approval request is spoken through the local TTS model while
            // the terminal stays usable; a new reply replaces the speech.
            const std::string arg = line.size() > 5 ? trim_copy(line.substr(5)) : "";
            if (arg.empty()) {
                std::cout << "speech output " << (speak_replies ? "on" : "off") << "\n";
                continue;
            }
            if (arg == "on") {
                speak_replies = true;
                std::cout << "speech output on\n";
                continue;
            }
            if (arg == "off") {
                speak_replies = false;
                host::SpeechOutput ignored;
                (void)os_backend.speak_text({}, ignored);
                std::cout << "speech output off\n";
                continue;
            }
            std::cout << "usage: /tts [on|off]\n";
            continue;
        }
        if (line == "/voice" || line.compare(0, 7, "/voice ") == 0) {
            // Voice input is a platform capability: the Linux OS backend runs a
            // local small model (platform/host/asr.py, sherpa-onnx), returning
            // plain text the same way iOS/Android system speech does. The
            // transcript becomes an ordinary user message ("[语音] ...").
            std::string arg = line.size() > 7 ? trim_copy(line.substr(7)) : "";
            std::string audio_path;
            int seconds = 15;
            std::error_code voice_ec;
            if (!arg.empty()) {
                if (std::filesystem::exists(arg, voice_ec)) {
                    audio_path = arg;
                } else {
                    char* end = nullptr;
                    const long parsed = std::strtol(arg.c_str(), &end, 10);
                    if (end == arg.c_str() || *end != '\0' || parsed < 1 || parsed > 60) {
                        std::cout << "usage: /voice [audio-file | seconds]\n";
                        continue;
                    }
                    seconds = static_cast<int>(parsed);
                }
            }
            // Don't let the microphone hear the assistant's own speech.
            {
                host::SpeechOutput ignored;
                (void)os_backend.speak_text({}, ignored);
            }
            std::cout << (audio_path.empty()
                              ? "voice    | listening (" + std::to_string(seconds) +
                                    "s, Enter stops)..."
                              : "voice    | transcribing " + audio_path + "...")
                      << "\n"
                      << std::flush;
            std::string last_partial;
            SpeechResult speech;
            const bool voice_ok = os_backend.transcribe_speech(
                audio_path, seconds,
                [&last_partial](const std::string& partial) {
                    if (partial.empty() || partial == last_partial) return;
                    last_partial = partial;
                    std::cout << "voice    | " << partial << "\n" << std::flush;
                },
                speech);
            if (!voice_ok) {
                std::cout << "voice    | " << (speech.error.empty() ? "speech recognition failed"
                                                                    : speech.error)
                          << "\n";
                continue;
            }
            if (speech.text.empty()) {
                std::cout << "voice    | (no speech heard)\n";
                continue;
            }
            if (speech.text != last_partial) {
                std::cout << "voice    | " << speech.text << "\n";
            }
            line = "[语音] " + speech.text;
        }
        AgentEvent event;
        event.id = event_id++;
        event.timestamp_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
        if (line == "/new" || trim_copy(line) == "/new") {
            // A bare /new starts a fresh session without sending anything to
            // the model: the task is created here with a generated name and
            // the previous active task is suspended (TaskStack::apply_route).
            std::string error;
            if (!start_empty_session(core, event_id, error)) {
                std::cout << error << "\n";
                continue;
            }
            const TaskSnapshot& active = core.tasks().active_task();
            std::cout << "new task #" << active.id << ": " << active.title.c_str()
                      << " (active task suspended; type your first message)\n";
            continue;
        }
        if (line.compare(0, 5, "/new ") == 0) {
            event.task_route_hint = TaskRouteHint::new_task;
            line.erase(0, 5);
            const std::string rest = trim_copy(line);
            if (rest.empty()) {
                // "/new   " with only whitespace is a bare /new too.
                std::string error;
                if (!start_empty_session(core, event_id, error)) {
                    std::cout << error << "\n";
                    continue;
                }
                const TaskSnapshot& active = core.tasks().active_task();
                std::cout << "new task #" << active.id << ": " << active.title.c_str()
                          << " (active task suspended; type your first message)\n";
                continue;
            }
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
            core.set_wall_clock_ms(static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count()));
            const TickResult result = core.tick(now_ms());
            if (result == TickResult::idle) break;
            if (core.pending_approval() != nullptr) {
                std::string answer;
                std::cout << "approve? [y/N] ";
                if (!std::getline(std::cin, answer)) answer.clear();
                const bool approved = answer == "y" || answer == "yes";
                std::cout << "  " << (approved ? "approved" : "denied") << ": "
                          << core.pending_approval()->name.c_str() << "\n";
                core.resolve_approval(approved);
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
        if (!options.stub) record_location_if_changed();
    }
    return 0;
}
