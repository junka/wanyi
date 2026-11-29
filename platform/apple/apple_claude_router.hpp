#pragma once

// Claude-backed ITaskRouter for Apple platforms over NSURLSession. Plain C++
// header; the implementation is Objective-C++ (ARC).

#include "claude_router.hpp"

#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>

namespace agent::apple {

class AppleMessagesClient;

// Asks a small model whether each message continues the active task,
// resumes a suspended one, starts a new one or needs a clarifying question.
// Route hints and the very first message are decided locally without a
// request. A failed request (offline, HTTP error, unusable output) never
// fails the turn: poll() reports the fallback decision (continue the active
// task) and records why in last_error().
class AppleClaudeTaskRouter final : public ITaskRouter {
public:
    static constexpr std::size_t kMaxInFlight = 4;

    explicit AppleClaudeTaskRouter(claude::RouterConfig config,
                                   std::function<void()> on_ready = {});
    ~AppleClaudeTaskRouter() override;
    AppleClaudeTaskRouter(const AppleClaudeTaskRouter&) = delete;
    AppleClaudeTaskRouter& operator=(const AppleClaudeTaskRouter&) = delete;

    bool submit(const TaskRouteRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, TaskRouteDecision& decision) noexcept override;
    void cancel(RequestId id) noexcept override;

    const std::string& last_error() const noexcept { return last_error_; }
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

    claude::RouterConfig config_;
    std::unique_ptr<AppleMessagesClient> client_;
    std::array<Slot, kMaxInFlight> slots_{};
    RequestId next_id_ = 0;
    std::string last_error_;
    std::uint32_t fallbacks_ = 0;
};

}  // namespace agent::apple
