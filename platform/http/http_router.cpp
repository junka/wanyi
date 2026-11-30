#include "http_router.hpp"

namespace agent::http {

CurlModelTaskRouter::CurlModelTaskRouter(claude::RouterConfig config) noexcept {
    client_ = std::make_unique<HttpClient>(
        HttpEndpoint::claude(config.api_key, config.base_url), config.http_timeout_ms);
    build_ = [config](const TaskRouteRequest& request) {
        return claude::build_route_request_body(config, request);
    };
    parse_ = claude::parse_route_response;
}

CurlModelTaskRouter::CurlModelTaskRouter(openai::RouterChatConfig config) noexcept {
    client_ = std::make_unique<HttpClient>(
        HttpEndpoint::openai(config.api_key, config.base_url), config.http_timeout_ms);
    build_ = [config](const TaskRouteRequest& request) {
        return openai::build_route_chat_body(config, request);
    };
    parse_ = openai::parse_route_chat_response;
}

CurlModelTaskRouter::~CurlModelTaskRouter() = default;

CurlModelTaskRouter::Slot* CurlModelTaskRouter::find(RequestId id) noexcept {
    for (Slot& slot : slots_) {
        if (slot.active && slot.id == id) {
            return &slot;
        }
    }
    return nullptr;
}

bool CurlModelTaskRouter::submit(const TaskRouteRequest& request, RequestId& id) noexcept {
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
        const std::string body = build_(request);
        if (!client_->submit(body, slot->client_id, last_error_)) {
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

PollStatus CurlModelTaskRouter::poll(RequestId id, TaskRouteDecision& decision) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    if (slot->client_id != 0) {
        HttpClient::Result result;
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
            parse_(result.http_status, result.body, slot->request, slot->decision, error);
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

void CurlModelTaskRouter::cancel(RequestId id) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) {
        return;
    }
    if (slot->client_id != 0) {
        client_->cancel(slot->client_id);
    }
    *slot = Slot{};
}

}  // namespace agent::http
