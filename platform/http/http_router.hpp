#pragma once

// Model-backed ITaskRouter over the shared libcurl transport (platform/http),
// for host ports: Linux, Android, SoC Linux, macOS. The same class as
// apple::AppleModelTaskRouter, which is the NSURLSession variant.
//
// Asks a small model whether each message continues the active task, resumes
// a suspended one, starts a new one or needs a clarifying question. Route
// hints and the very first message are decided locally without a request. A
// failed request (offline, HTTP error, unusable output) never fails the turn:
// poll() reports the fallback decision (continue the active task) and records
// why in last_error().

#include "claude_router.hpp"
#include "http_client.hpp"
#include "openai_chat.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace agent::http {

class CurlModelTaskRouter final : public ITaskRouter {
public:
    static constexpr std::size_t kMaxInFlight = 4;

    explicit CurlModelTaskRouter(claude::RouterConfig config) noexcept;
    explicit CurlModelTaskRouter(openai::RouterChatConfig config) noexcept;
    ~CurlModelTaskRouter() override;
    CurlModelTaskRouter(const CurlModelTaskRouter&) = delete;
    CurlModelTaskRouter& operator=(const CurlModelTaskRouter&) = delete;

    bool submit(const TaskRouteRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, TaskRouteDecision& decision) noexcept override;
    void cancel(RequestId id) noexcept override;

    const std::string& last_error() const noexcept { return last_error_; }
    void clear_error() noexcept { last_error_.clear(); }
    // Decisions that came from fallback_route() after a failed request.
    std::uint32_t fallbacks() const noexcept { return fallbacks_; }

private:
    struct Slot {
        RequestId id = 0;
        RequestId client_id = 0;  // 0: decided locally.
        bool active = false;
        TaskRouteRequest request;
        TaskRouteDecision decision;
    };

    Slot* find(RequestId id) noexcept;

    using BuildBody = std::function<std::string(const TaskRouteRequest&)>;
    using ParseResponse = std::function<bool(long, const std::string&, const TaskRouteRequest&,
                                             TaskRouteDecision&, std::string&)>;

    BuildBody build_;
    ParseResponse parse_;
    std::unique_ptr<HttpClient> client_;
    std::array<Slot, kMaxInFlight> slots_{};
    RequestId next_id_ = 0;
    std::string last_error_;
    std::uint32_t fallbacks_ = 0;
};

}  // namespace agent::http
