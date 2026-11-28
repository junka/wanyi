#pragma once

#include "agent/platform.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace agent::claude {

// A local tool offered to Claude. Each tool takes one string argument named
// "text", which becomes ToolRequest::args when Claude calls it.
struct ToolSpec {
    std::string name;
    std::string description;
    std::string text_description;
};

// Tools to offer Claude, built from the executor's own catalog. user_only
// tools are left out: the model must not see what it may not call.
std::vector<ToolSpec> tools_from_catalog(const ToolCatalog& catalog);

struct ClaudeConfig {
    std::string api_key;  // Never logged or echoed in errors.
    std::string base_url = "https://api.anthropic.com";
    std::string model = "claude-opus-5-5";
    std::string effort = "medium";
    std::uint32_t max_tokens = 16000;
    // Transport backstop; AgentTimeouts should normally fire first.
    std::uint32_t http_timeout_ms = 120000;
    // Server-side refusal fallback (beta). On by default for this model.
    bool refusal_fallback = true;
    std::vector<ToolSpec> tools;
    // Declare InferenceRequest::tools (the turn's selected subset) instead of
    // the fixed list above. Off by default: a tool list that changes per turn
    // invalidates Claude's prompt cache; for large catalogs prefer the
    // server-side tool search tool. Meant for selectors tuned for cost.
    bool per_request_tools = false;
};

// One assistant turn that ended in a tool call, kept so the next request of
// the same agent turn can replay it. Claude requires the assistant content to
// come back unchanged (thinking blocks included), followed by a tool_result
// that names the tool_use id.
struct RecordedToolTurn {
    std::string content_json;  // The response's "content" array.
    std::string tool_use_id;
};

// Pure request/response mapping, exposed for offline tests. turns[i] is the
// recorded assistant turn for request.steps.items[i]; it must hold exactly
// request.steps.count entries.
std::string build_request_body(const ClaudeConfig& config,
                               const InferenceRequest& request,
                               const std::vector<RecordedToolTurn>& turns = {});
// Maps a Messages API response to an AgentDecision. A tool_use block becomes
// call_tool; otherwise text blocks become a reply. A reply longer than Text
// is cut at a UTF-8 boundary and ends with "…" (visible, never silent).
// Returns false with a diagnostic in error (no secrets) on refusal, malformed
// JSON, empty output or tool arguments that do not fit ToolArgs.
// When turn is not null and the decision is call_tool, it receives the
// assistant content and tool_use id to replay on the next step.
bool parse_response(long http_status,
                    const std::string& body,
                    AgentDecision& decision,
                    std::string& error,
                    RecordedToolTurn* turn = nullptr);

// IInferenceEngine over the Claude Messages API using libcurl's multi
// interface: submit() enqueues an HTTP request and poll() advances transfers
// without blocking. cancel() aborts the transfer.
//
// Tool loop: a call_tool decision carries a continuation handle that indexes
// a bounded store of recorded assistant turns. When the core asks again with
// ToolSteps, the engine replays those turns and their results. A step whose
// record was evicted (more than kRecordedTurns tool calls since) fails the
// submit rather than replaying an edited history.
//
// Host-platform adapter: it allocates (std::string/vector) and is meant for
// Linux/macOS/Android/iOS hosts, not MCUs. Single-threaded like the core.
class ClaudeInferenceEngine final : public IInferenceEngine {
public:
    static constexpr std::size_t kMaxInFlight = 4;
    static constexpr std::size_t kRecordedTurns = 16;

    explicit ClaudeInferenceEngine(ClaudeConfig config) noexcept;
    ~ClaudeInferenceEngine() override;
    ClaudeInferenceEngine(const ClaudeInferenceEngine&) = delete;
    ClaudeInferenceEngine& operator=(const ClaudeInferenceEngine&) = delete;

    bool submit(const InferenceRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override;
    void cancel(RequestId id) noexcept override;

    // Replace the offered tools (e.g. with claude::tools_from_catalog of
    // AgentCore::model_tool_catalog()). Applies to later submits; changing the
    // tool list invalidates the prompt cache, so set it once at startup.
    void set_tools(std::vector<ToolSpec> tools) { config_.tools = std::move(tools); }

    // Diagnostic for the most recent failure (HTTP status, API error type,
    // refusal, parse error). Never contains the API key.
    const std::string& last_error() const noexcept { return last_error_; }

private:
    struct Slot {
        RequestId id = 0;
        void* easy = nullptr;  // CURL*
        void* headers = nullptr;  // curl_slist*
        std::string body;
        std::string response;
        bool done = false;
        int curl_code = 0;
        long http_status = 0;
    };

    struct Recorded {
        std::uint32_t handle = 0;
        RecordedToolTurn turn;
    };

    Slot* find(RequestId id) noexcept;
    const RecordedToolTurn* recorded(std::uint32_t handle) const noexcept;
    void release(Slot& slot) noexcept;
    void drive() noexcept;

    ClaudeConfig config_;
    void* multi_ = nullptr;  // CURLM*
    std::array<Slot, kMaxInFlight> slots_{};
    RequestId next_id_ = 0;
    std::array<Recorded, kRecordedTurns> recorded_{};
    std::uint32_t next_handle_ = 0;
    std::string last_error_;
};

}  // namespace agent::claude
