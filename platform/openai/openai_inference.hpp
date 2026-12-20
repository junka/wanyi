#pragma once

// OpenAI-compatible IInferenceEngine over libcurl (Linux / SoC hosts): the
// same mapping as the Apple engine, for devices that call a cloud model
// directly. Host adapter (allocates); single-threaded like the core.

#include "openai_chat.hpp"

#include <array>
#include <functional>
#include <string>
#include <vector>

namespace agent::openai {

class CurlChatInferenceEngine final : public IInferenceEngine {
public:
    static constexpr std::size_t kMaxInFlight = 4;

    explicit CurlChatInferenceEngine(ChatConfig config) noexcept;
    ~CurlChatInferenceEngine() override;
    CurlChatInferenceEngine(const CurlChatInferenceEngine&) = delete;
    CurlChatInferenceEngine& operator=(const CurlChatInferenceEngine&) = delete;

    bool submit(const InferenceRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override;
    void cancel(RequestId id) noexcept override;

    void set_tools(std::vector<claude::ToolSpec> tools) { config_.tools = std::move(tools); }
    // Images shown with an event's requests (vision models), looked up by
    // event id on every submit.
    using ImageLookup = std::function<std::vector<claude::ImageInput>(std::uint32_t event_id)>;
    void set_image_lookup(ImageLookup lookup) { images_ = std::move(lookup); }
    const std::string& last_error() const noexcept { return last_error_; }
    const char* failure_detail() const noexcept override {
        return last_error_.empty() ? nullptr : last_error_.c_str();
    }

private:
    struct Slot {
        RequestId id = 0;
        void* easy = nullptr;
        void* headers = nullptr;
        std::string body;
        std::string response;
        bool done = false;
        int curl_code = 0;
        long http_status = 0;
    };
    Slot* find(RequestId id) noexcept;
    void release(Slot& slot) noexcept;
    void drive() noexcept;

    ChatConfig config_;
    ImageLookup images_;
    void* multi_ = nullptr;
    std::array<Slot, kMaxInFlight> slots_{};
    RequestId next_id_ = 0;
    std::string last_error_;
};

}  // namespace agent::openai
