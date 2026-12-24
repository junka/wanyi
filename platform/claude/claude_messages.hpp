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
    // Appended to the agent system prompt: the surface's capability boundary
    // (link::boundary_prompt, docs/agent-boundaries.md). Fixed per config, so
    // the prompt cache holds.
    std::string boundaries;
    // Replaces the shared on-device system prompt when set (a host surface
    // with a larger screen answers with a different length hint). When set,
    // boundaries are not appended automatically: the caller composes the full
    // prompt. Mirrors openai::ChatConfig::system_prompt.
    std::string system_prompt;
    // Request server-sent events (stream: true) so thinking and reply deltas
    // arrive while the model is generating. The engine still returns the same
    // complete AgentDecision from poll(); deltas go to its sink.
    bool stream = false;
};

// One assistant turn that ended in a tool call, kept so the next request of
// the same agent turn can replay it. Claude requires the assistant content to
// come back unchanged (thinking blocks included), followed by a tool_result
// that names the tool_use id.
struct RecordedToolTurn {
    std::string content_json;  // The response's "content" array.
    std::string tool_use_id;
};

// An image shown to the model with the user's message. The core's events
// hold only bounded text, so platforms keep images beside the event and hand
// them to the transport for that event's requests.
struct ImageInput {
    std::string media_type;  // image/jpeg, image/png, image/gif or image/webp
    std::string base64;      // Encoded image bytes, no data: prefix.
};

// Messages API version and the beta header that enables the refusal
// fallback (ClaudeConfig::refusal_fallback). Shared by every transport.
constexpr const char* kAnthropicVersion = "2026-10-21";
constexpr const char* kRefusalFallbackBeta = "server-side-fallback-2026-07-01";

// Shared with the other model dialects (OpenAI-compatible), so every
// backend gives the model the same instructions and context.
const char* agent_system_prompt();
// The system prompt with a boundary section after it (empty: the prompt alone).
std::string agent_system_prompt(const std::string& boundaries);
// The volatile per-turn context: task, summary, facts, recent turns,
// archive hits and the user's message.
std::string build_user_content(const InferenceRequest& request);
// A reply decision; text longer than Text is cut at a UTF-8 boundary and
// ends with "…". False only when even that does not fit.
bool assign_reply(const std::string& text, AgentDecision& decision, std::string& error);

// Pure request/response mapping, exposed for offline tests. turns[i] is the
// recorded assistant turn for request.steps.items[i]; it must hold exactly
// request.steps.count entries. images, when given, come before the text in
// the first user message (the same on every step of the turn).
std::string build_request_body(const ClaudeConfig& config,
                               const InferenceRequest& request,
                               const std::vector<RecordedToolTurn>& turns = {},
                               const std::vector<ImageInput>& images = {});
// Maps a Messages API response to an AgentDecision. A tool_use block becomes
// call_tool; otherwise text blocks become a reply. A reply longer than Text
// is cut at a UTF-8 boundary and ends with "…" (visible, never silent).
// Returns false with a diagnostic in error (no secrets) on refusal, malformed
// JSON, empty output or tool arguments that do not fit ToolArgs.
// When turn is not null and the decision is call_tool, it receives the
// assistant content and tool_use id to replay on the next step.
// When reasoning is non-null, the text of any "thinking" blocks is appended to
// it (chain-of-thought display; never persisted and never required for a
// successful parse).
bool parse_response(long http_status,
                    const std::string& body,
                    AgentDecision& decision,
                    std::string& error,
                    RecordedToolTurn* turn = nullptr,
                    std::string* reasoning = nullptr);

// Bounded store of recorded assistant turns, keyed by the continuation
// handle a call_tool decision carries. The oldest record is overwritten;
// handles are never 0 and not reused until the 32-bit counter wraps.
class RecordedTurnStore {
public:
    static constexpr std::size_t kCapacity = 16;

    std::uint32_t put(RecordedToolTurn turn);
    const RecordedToolTurn* get(std::uint32_t handle) const noexcept;
    // The recorded turn of every step, oldest first. False when one was
    // evicted: the caller must fail rather than replay an edited history.
    bool collect(const ToolSteps& steps, std::vector<RecordedToolTurn>& turns) const;

private:
    struct Entry {
        std::uint32_t handle = 0;
        RecordedToolTurn turn;
    };
    std::array<Entry, kCapacity> entries_{};
    std::uint32_t next_handle_ = 0;
};

}  // namespace agent::claude
