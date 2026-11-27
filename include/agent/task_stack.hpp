#pragma once

#include "agent/platform.hpp"

namespace agent {

class TaskStack {
public:
    explicit TaskStack(ITaskSnapshotStore& store) noexcept : store_(store) {}

    bool build_route_request(const AgentEvent& event,
                             TaskRouteRequest& request) noexcept;
    bool apply_route(const TaskRouteDecision& decision,
                     const AgentEvent& event) noexcept;
    bool restore(TaskId id) noexcept;
    bool update_summary(const TaskSummary& summary) noexcept;
    bool record_turn(std::uint32_t timestamp_ms) noexcept;

    bool has_active_task() const noexcept { return has_active_; }
    const TaskSnapshot& active_task() const noexcept { return active_; }

private:
    bool suspend_active(std::uint32_t timestamp_ms) noexcept;
    bool create_task(const TaskRouteDecision& decision,
                     const AgentEvent& event) noexcept;
    bool allocate_id(TaskId& id) noexcept;

    ITaskSnapshotStore& store_;
    TaskSnapshot active_;
    bool has_active_ = false;
};

}  // namespace agent
