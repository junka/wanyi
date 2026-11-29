#include "apple_claude_inference.hpp"

#include "apple_messages_client.hpp"

#if !__has_feature(objc_arc)
#error "apple_claude_inference.mm must be compiled with ARC (-fobjc-arc)"
#endif

namespace agent::apple {

struct AppleClaudeInferenceEngine::Impl {
    claude::ClaudeConfig config;
    AppleMessagesClient client;
    claude::RecordedTurnStore recorded;
    ImageLookup images;

    Impl(claude::ClaudeConfig cfg, std::function<void()> on_ready)
        : config(std::move(cfg)),
          client(HttpEndpoint::claude(config.api_key, config.base_url,
                                      config.refusal_fallback ? claude::kRefusalFallbackBeta
                                                              : nullptr),
                 config.http_timeout_ms, std::move(on_ready)) {}
};

AppleClaudeInferenceEngine::AppleClaudeInferenceEngine(claude::ClaudeConfig config,
                                                       std::function<void()> on_ready)
    : impl_(std::make_unique<Impl>(std::move(config), std::move(on_ready))) {}

AppleClaudeInferenceEngine::~AppleClaudeInferenceEngine() = default;

void AppleClaudeInferenceEngine::set_image_lookup(ImageLookup lookup) {
    impl_->images = std::move(lookup);
}

void AppleClaudeInferenceEngine::set_tools(std::vector<claude::ToolSpec> tools) {
    impl_->config.tools = std::move(tools);
}

void AppleClaudeInferenceEngine::set_per_request_tools(bool on) {
    impl_->config.per_request_tools = on;
}

bool AppleClaudeInferenceEngine::submit(const InferenceRequest& request,
                                        RequestId& id) noexcept {
    Impl& impl = *impl_;
    if (!impl.client.usable()) {
        last_error_ = "missing API key";
        return false;
    }
    std::vector<claude::RecordedToolTurn> turns;
    if (!impl.recorded.collect(request.steps, turns)) {
        last_error_ = "tool step has no recorded assistant turn";
        return false;
    }
    std::vector<claude::ImageInput> images;
    if (impl.images) {
        images = impl.images(request.event.id);
    }
    const std::string body = claude::build_request_body(impl.config, request, turns, images);
    return impl.client.submit(body, id, last_error_);
}

PollStatus AppleClaudeInferenceEngine::poll(RequestId id, AgentDecision& decision) noexcept {
    Impl& impl = *impl_;
    AppleMessagesClient::Result result;
    const PollStatus status = impl.client.poll(id, result);
    if (status != PollStatus::ready) {
        return status;
    }
    if (!result.transport_error.empty()) {
        last_error_ = "transport: " + result.transport_error;
        return PollStatus::failed;
    }
    claude::RecordedToolTurn turn;
    if (!claude::parse_response(result.http_status, result.body, decision, last_error_, &turn)) {
        return PollStatus::failed;
    }
    if (decision.kind == DecisionKind::call_tool) {
        decision.continuation = impl.recorded.put(std::move(turn));
    }
    return PollStatus::ready;
}

void AppleClaudeInferenceEngine::cancel(RequestId id) noexcept { impl_->client.cancel(id); }

}  // namespace agent::apple
