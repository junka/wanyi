#pragma once

#include "claude_messages.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace agent::claude {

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
    static constexpr std::size_t kRecordedTurns = RecordedTurnStore::kCapacity;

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

    Slot* find(RequestId id) noexcept;
    void release(Slot& slot) noexcept;
    void drive() noexcept;

    ClaudeConfig config_;
    void* multi_ = nullptr;  // CURLM*
    std::array<Slot, kMaxInFlight> slots_{};
    RequestId next_id_ = 0;
    RecordedTurnStore recorded_;
    std::string last_error_;
};

}  // namespace agent::claude
