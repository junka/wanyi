#pragma once

#include "agent/platform.hpp"

#include <array>
#include <cstddef>

namespace agent {

// The runtime keeps a bounded set of active tasks so several turns can be in
// flight on different tasks at once. "Active" means a task that a live turn is
// using, or the task the next automatic turn would continue. Suspended tasks are
// the candidates the router may resume.
//
// A task switch (new_task/resume_task) suspends the other active tasks *unless*
// they still have a live turn: with concurrency, switching away must not pull a
// snapshot out from under an in-flight turn.
class TaskStack {
public:
    static constexpr std::size_t kMaxActiveTasks = 4;

    explicit TaskStack(ITaskSnapshotStore& store) noexcept : store_(store) {}

    // Candidates for routing: the most recently active task as the focus plus a
    // bounded catalog of suspended tasks.
    bool build_route_request(const AgentEvent& event,
                             TaskRouteRequest& request) noexcept;

    // Bind an event to a task per the decision and return its id through
    // bound_task. `live_tasks` lists tasks that have another turn in flight and
    // must not be suspended by a switch. Returns false when no active slot is
    // free (which the core reports as a routing failure).
    bool apply_route(const TaskRouteDecision& decision,
                     const AgentEvent& event,
                     const TaskId* live_tasks,
                     std::size_t live_count,
                     TaskId& bound_task) noexcept;

    // Make one persisted task the sole active focus (startup use).
    bool restore(TaskId id) noexcept;
    // Re-adopt the task the store marks active, e.g. after a restart.
    // Succeeds with no active task when the store has none.
    bool restore_active() noexcept;
    // Delete a task snapshot; drops it from the active set if present.
    bool erase(TaskId id) noexcept;
    // Persist a task's cloud opt-in, keeping the active copy in step.
    bool set_sync_scope(TaskId id, SyncScope scope) noexcept;
    bool update_summary(TaskId id, const TaskSummary& summary) noexcept;
    bool record_turn(TaskId id, std::uint64_t timestamp_ms) noexcept;
    // An active task's current snapshot, or the stored one when not active.
    bool load(TaskId id, TaskSnapshot& snapshot) const noexcept;
    bool is_active(TaskId id) const noexcept {
        return find(id) != kMaxActiveTasks;
    }

    bool has_active_task() const noexcept { return active_count_ != 0; }
    // The most recently used active task.
    const TaskSnapshot& active_task() const noexcept { return active_[0].snapshot; }

private:
    struct Active {
        TaskSnapshot snapshot;
    };

    std::size_t find(TaskId id) const noexcept;
    bool is_live(TaskId id, const TaskId* live, std::size_t count) const noexcept;
    // Insert or refresh a task at the front (most recent) of the active set.
    bool activate(const TaskSnapshot& snapshot) noexcept;
    // Persist a task as suspended and drop it from the active set.
    bool suspend(TaskId id, std::uint64_t timestamp_ms) noexcept;
    bool suspend_others(const TaskId* keep,
                        std::size_t keep_count,
                        std::uint64_t timestamp_ms) noexcept;
    bool create_task(const TaskRouteDecision& decision,
                     const AgentEvent& event,
                     TaskSnapshot& out) noexcept;

    ITaskSnapshotStore& store_;
    std::array<Active, kMaxActiveTasks> active_{};
    std::size_t active_count_ = 0;
};

}  // namespace agent
