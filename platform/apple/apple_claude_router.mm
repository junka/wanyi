#include "apple_claude_router.hpp"

#include "apple_messages_client.hpp"

#if !__has_feature(objc_arc)
#error "apple_claude_router.mm must be compiled with ARC (-fobjc-arc)"
#endif

namespace agent::apple {

AppleClaudeTaskRouter::AppleClaudeTaskRouter(claude::RouterConfig config,
                                             std::function<void()> on_ready)
    : config_(std::move(config)),
      client_(std::make_unique<AppleMessagesClient>(config_.api_key, config_.base_url,
                                                    config_.http_timeout_ms,
                                                    std::move(on_ready))) {}

AppleClaudeTaskRouter::~AppleClaudeTaskRouter() = default;

AppleClaudeTaskRouter::Slot* AppleClaudeTaskRouter::find(RequestId id) noexcept {
    for (Slot& slot : slots_) {
        if (slot.active && slot.id == id) {
            return &slot;
        }
    }
    return nullptr;
}

bool AppleClaudeTaskRouter::submit(const TaskRouteRequest& request, RequestId& id) noexcept {
    Slot* slot = nullptr;
    for (Slot& candidate : slots_) {
        if (!candidate.active) {
            slot = &candidate;
            break;
        }
    }
    if (slot == nullptr) {
        last_error_ = "all routing slots busy";
        return false;
    }
    *slot = Slot{};
    slot->request = request;
    if (!claude::route_without_model(request, slot->decision)) {
        const std::string body = claude::build_route_request_body(config_, request);
        if (!client_->submit(body, nullptr, slot->client_id, last_error_)) {
            // Cannot even start (no key, bad URL): decide locally.
            claude::fallback_route(request, slot->decision);
            slot->client_id = 0;
            ++fallbacks_;
        }
    }
    next_id_ = next_id_ == UINT32_MAX ? 1 : next_id_ + 1;
    slot->id = next_id_;
    slot->active = true;
    id = slot->id;
    return true;
}

PollStatus AppleClaudeTaskRouter::poll(RequestId id, TaskRouteDecision& decision) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    if (slot->client_id != 0) {
        AppleMessagesClient::Result result;
        const PollStatus status = client_->poll(slot->client_id, result);
        if (status == PollStatus::pending) {
            return status;
        }
        std::string error;
        if (status != PollStatus::ready) {
            error = "routing request lost";
        } else if (!result.transport_error.empty()) {
            error = "transport: " + result.transport_error;
        } else {
            // Leaves error empty on success.
            claude::parse_route_response(result.http_status, result.body, slot->request,
                                         slot->decision, error);
        }
        if (!error.empty()) {
            last_error_ = error;
            claude::fallback_route(slot->request, slot->decision);
            ++fallbacks_;
        }
    }
    decision = slot->decision;
    *slot = Slot{};
    return PollStatus::ready;
}

void AppleClaudeTaskRouter::cancel(RequestId id) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) {
        return;
    }
    if (slot->client_id != 0) {
        client_->cancel(slot->client_id);
    }
    *slot = Slot{};
}

}  // namespace agent::apple
