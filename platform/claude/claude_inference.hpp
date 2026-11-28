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
};

// Pure request/response mapping, exposed for offline tests.
std::string build_request_body(const ClaudeConfig& config,
                               const InferenceRequest& request);
// Maps a Messages API response to an AgentDecision. A tool_use block becomes
// call_tool; otherwise text blocks become a reply. A reply longer than Text
// is cut at a UTF-8 boundary and ends with "…" (visible, never silent).
// Returns false with a diagnostic in error (no secrets) on refusal, malformed
// JSON, empty output or tool arguments that do not fit ToolArgs.
bool parse_response(long http_status,
                    const std::string& body,
                    AgentDecision& decision,
                    std::string& error);

// IInferenceEngine over the Claude Messages API using libcurl's multi
// interface: submit() enqueues an HTTP request and poll() advances transfers
// without blocking. cancel() aborts the transfer.
//
// Host-platform adapter: it allocates (std::string/vector) and is meant for
// Linux/macOS/Android/iOS hosts, not MCUs. Single-threaded like the core.
class ClaudeInferenceEngine final : public IInferenceEngine {
public:
    static constexpr std::size_t kMaxInFlight = 4;

    explicit ClaudeInferenceEngine(ClaudeConfig config) noexcept;
    ~ClaudeInferenceEngine() override;
    ClaudeInferenceEngine(const ClaudeInferenceEngine&) = delete;
    ClaudeInferenceEngine& operator=(const ClaudeInferenceEngine&) = delete;

    bool submit(const InferenceRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override;
    void cancel(RequestId id) noexcept override;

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

    Slot* find(RequestId id) noexcept;
    void release(Slot& slot) noexcept;
    void drive() noexcept;

    ClaudeConfig config_;
    void* multi_ = nullptr;  // CURLM*
    std::array<Slot, kMaxInFlight> slots_{};
    RequestId next_id_ = 0;
    std::string last_error_;
};

}  // namespace agent::claude
