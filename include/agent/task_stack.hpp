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
    // Re-adopt the task the store marks active, e.g. after a restart.
    // Succeeds with no active task when the store has none.
    bool restore_active() noexcept;
    // Delete a task snapshot; clears the active task if it is the one erased.
    bool erase(TaskId id) noexcept;
    // Persist a task's cloud opt-in, keeping the active copy in step.
    bool set_sync_scope(TaskId id, SyncScope scope) noexcept;
    bool update_summary(const TaskSummary& summary) noexcept;
    bool record_turn(std::uint64_t timestamp_ms) noexcept;

    bool has_active_task() const noexcept { return has_active_; }
    const TaskSnapshot& active_task() const noexcept { return active_; }

private:
    bool suspend_active(std::uint64_t timestamp_ms) noexcept;
    bool create_task(const TaskRouteDecision& decision,
                     const AgentEvent& event) noexcept;

    ITaskSnapshotStore& store_;
    TaskSnapshot active_;
    bool has_active_ = false;
};

}  // namespace agent
