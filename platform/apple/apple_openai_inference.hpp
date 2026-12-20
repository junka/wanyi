#pragma once

// OpenAI-compatible IInferenceEngine for Apple platforms over NSURLSession:
// OpenAI, DeepSeek, Qwen, Kimi, GLM, or a local Ollama / vLLM server. Same
// threading and lifecycle as AppleClaudeInferenceEngine. Plain C++ header;
// the implementation is Objective-C++ (ARC).

#include "openai_chat.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace agent::apple {

class AppleOpenAIInferenceEngine final : public IInferenceEngine {
public:
    explicit AppleOpenAIInferenceEngine(openai::ChatConfig config,
                                        std::function<void()> on_ready = {});
    ~AppleOpenAIInferenceEngine() override;
    AppleOpenAIInferenceEngine(const AppleOpenAIInferenceEngine&) = delete;
    AppleOpenAIInferenceEngine& operator=(const AppleOpenAIInferenceEngine&) = delete;

    bool submit(const InferenceRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override;
    void cancel(RequestId id) noexcept override;

    void set_tools(std::vector<claude::ToolSpec> tools);
    void set_per_request_tools(bool on);
    using ImageLookup = std::function<std::vector<claude::ImageInput>(std::uint32_t event_id)>;
    void set_image_lookup(ImageLookup lookup);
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
