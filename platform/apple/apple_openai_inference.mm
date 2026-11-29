#include "apple_openai_inference.hpp"

#include "apple_messages_client.hpp"

#if !__has_feature(objc_arc)
#error "apple_openai_inference.mm must be compiled with ARC (-fobjc-arc)"
#endif

namespace agent::apple {

struct AppleOpenAIInferenceEngine::Impl {
    openai::ChatConfig config;
    AppleMessagesClient client;
    ImageLookup images;

    Impl(openai::ChatConfig cfg, std::function<void()> on_ready)
        : config(std::move(cfg)),
          client(HttpEndpoint::openai(config.api_key, config.base_url), config.http_timeout_ms,
                 std::move(on_ready)) {}
};

AppleOpenAIInferenceEngine::AppleOpenAIInferenceEngine(openai::ChatConfig config,
                                                       std::function<void()> on_ready)
    : impl_(std::make_unique<Impl>(std::move(config), std::move(on_ready))) {}

AppleOpenAIInferenceEngine::~AppleOpenAIInferenceEngine() = default;

void AppleOpenAIInferenceEngine::set_tools(std::vector<claude::ToolSpec> tools) {
    impl_->config.tools = std::move(tools);
}

void AppleOpenAIInferenceEngine::set_per_request_tools(bool on) {
    impl_->config.per_request_tools = on;
}

void AppleOpenAIInferenceEngine::set_image_lookup(ImageLookup lookup) {
    impl_->images = std::move(lookup);
}

bool AppleOpenAIInferenceEngine::submit(const InferenceRequest& request, RequestId& id) noexcept {
    Impl& impl = *impl_;
    std::vector<claude::ImageInput> images;
    if (impl.images && impl.config.vision) {
        images = impl.images(request.event.id);
    }
    const std::string body = openai::build_chat_body(impl.config, request, images);
    return impl.client.submit(body, id, last_error_);
}

PollStatus AppleOpenAIInferenceEngine::poll(RequestId id, AgentDecision& decision) noexcept {
    AppleMessagesClient::Result result;
    const PollStatus status = impl_->client.poll(id, result);
    if (status != PollStatus::ready) {
        return status;
    }
    if (!result.transport_error.empty()) {
        last_error_ = "transport: " + result.transport_error;
        return PollStatus::failed;
    }
    if (!openai::parse_chat_response(result.http_status, result.body, decision, last_error_)) {
        return PollStatus::failed;
    }
    return PollStatus::ready;
}

void AppleOpenAIInferenceEngine::cancel(RequestId id) noexcept { impl_->client.cancel(id); }

}  // namespace agent::apple
