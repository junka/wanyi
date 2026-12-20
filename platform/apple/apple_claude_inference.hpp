#pragma once

// Claude IInferenceEngine for Apple platforms (iOS/macOS) over NSURLSession,
// for hosts without libcurl. The header is plain C++ so it can be included
// from C++ or Objective-C++; the implementation is Objective-C++ (ARC).

#include "claude_messages.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace agent::apple {

// Same request/response mapping and tool-turn replay as
// claude::ClaudeInferenceEngine, with NSURLSession as the transport:
// submit() starts a data task and returns at once; the completion handler
// runs on a URLSession queue and only stores the result; poll() picks it up
// on the core thread. cancel() cancels the data task.
//
// Single-threaded like the core except for the completion handler, which
// touches only a mutex-guarded slot. on_ready (optional) is called from the
// URLSession queue when a response lands, so the owner can wake its tick
// loop instead of polling on a short timer; it must be thread-safe.
class AppleClaudeInferenceEngine final : public IInferenceEngine {
public:
    static constexpr std::size_t kMaxInFlight = 4;

    explicit AppleClaudeInferenceEngine(claude::ClaudeConfig config,
                                        std::function<void()> on_ready = {});
    ~AppleClaudeInferenceEngine() override;
    AppleClaudeInferenceEngine(const AppleClaudeInferenceEngine&) = delete;
    AppleClaudeInferenceEngine& operator=(const AppleClaudeInferenceEngine&) = delete;

    bool submit(const InferenceRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override;
    void cancel(RequestId id) noexcept override;

    // Applies to later submits; set once at startup (prompt cache).
    void set_tools(std::vector<claude::ToolSpec> tools);
    // Declare each request's own tools (serving the glasses over the link).
    void set_per_request_tools(bool on);
    // Images attached to an event, looked up on every submit for that event
    // (each tool step resends them). Called on the core thread.
    using ImageLookup = std::function<std::vector<claude::ImageInput>(std::uint32_t event_id)>;
    void set_image_lookup(ImageLookup lookup);
    // Diagnostic for the most recent failure. Never contains the API key.
    const std::string& last_error() const noexcept { return last_error_; }
    const char* failure_detail() const noexcept override {
        return last_error_.empty() ? nullptr : last_error_.c_str();
    }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::string last_error_;
};

}  // namespace agent::apple
