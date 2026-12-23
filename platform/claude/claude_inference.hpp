#pragma once

#include "claude_messages.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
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

    // Declare each request's own tools (serving the glasses over the link).
    void set_per_request_tools(bool on) { config_.per_request_tools = on; }

    // Images attached to an event, looked up on every submit for that event
    // (each tool step resends them). Called on the core thread.
    using ImageLookup = std::function<std::vector<ImageInput>(std::uint32_t event_id)>;
    void set_image_lookup(ImageLookup lookup) { images_ = std::move(lookup); }

    // Chain-of-thought display: receives the text of the response's thinking
    // blocks when a response is parsed (on the core thread, before the
    // decision reaches the core). Not persisted and not part of the reply.
    // Null (the default) drops the thinking text.
    using ReasoningSink = std::function<void(const std::string& thinking)>;
    void set_reasoning_sink(ReasoningSink sink) { reasoning_ = std::move(sink); }

    // Streaming deltas (only when ClaudeConfig::stream is on): called as each
    // thinking_delta (reasoning = true) or text_delta (reasoning = false)
    // arrives, on the core thread during poll(). Not persisted. The complete
    // AgentDecision still comes back from poll() as usual.
    using DeltaSink = std::function<void(bool reasoning, const std::string& delta)>;
    void set_delta_sink(DeltaSink sink) { delta_ = std::move(sink); }

    // Diagnostic for the most recent failure (HTTP status, API error type,
    // refusal, parse error). Never contains the API key.
    const std::string& last_error() const noexcept { return last_error_; }
    const char* failure_detail() const noexcept override {
        return last_error_.empty() ? nullptr : last_error_.c_str();
    }

private:
    struct StreamBlock {
        std::string type;  // text, thinking, tool_use
        std::string id;
        std::string name;
        std::string text;          // text / thinking content
        std::string partial_json;  // tool_use input fragments
        std::string signature;     // thinking signature, when sent
    };
    struct Slot {
        RequestId id = 0;
        void* easy = nullptr;  // CURL*
        void* headers = nullptr;  // curl_slist*
        std::string body;
        std::string response;
        bool done = false;
        int curl_code = 0;
        long http_status = 0;
        // Incremental SSE parsing state (stream mode).
        std::size_t scanned = 0;
        bool stream_error = false;
        std::string stream_error_text;
        std::string stop_reason;
        std::vector<StreamBlock> blocks;
        bool saw_stop = false;
    };

    Slot* find(RequestId id) noexcept;
    void release(Slot& slot) noexcept;
    void drive() noexcept;
    // Parse complete SSE lines from slot.response[scanned..], forwarding deltas
    // to the delta sink. Sets stream_error on an error event.
    void drain_stream(Slot& slot) noexcept;
    // The equivalent non-streaming response body built from parsed blocks.
    std::string stream_body(const Slot& slot) const;

    ClaudeConfig config_;
    ImageLookup images_;
    ReasoningSink reasoning_;
    DeltaSink delta_;
    void* multi_ = nullptr;  // CURLM*
    std::array<Slot, kMaxInFlight> slots_{};
    RequestId next_id_ = 0;
    RecordedTurnStore recorded_;
    std::string last_error_;
};

}  // namespace agent::claude
