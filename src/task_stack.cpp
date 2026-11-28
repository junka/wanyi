#include "agent/task_stack.hpp"

#include <limits>

namespace agent {
namespace {

void assign_title(TaskTitle& title, const Text& text) noexcept {
    const std::size_t length =
        text.size() < title.capacity() ? text.size() : title.capacity();
    title.assign(text.c_str(), length);
}

}  // namespace

bool TaskStack::build_route_request(const AgentEvent& event,
                                   TaskRouteRequest& request) noexcept {
    request = TaskRouteRequest{};
    request.event = event;
    request.has_active_task = has_active_;
    if (has_active_) {
        request.active_task = active_;
    }
    TaskSnapshotList suspended;
    if (!store_.list_suspended(suspended) || suspended.count > suspended.items.size()) {
        return false;
    }
    for (std::size_t i = 0; i < suspended.count; ++i) {
        if (suspended.items[i].status == TaskStatus::suspended) {
            request.suspended_tasks.items[request.suspended_tasks.count++] =
                suspended.items[i];
        }
    }
    request.suspended_tasks.truncated = suspended.truncated;
    return true;
}

bool TaskStack::apply_route(const TaskRouteDecision& decision,
                            const AgentEvent& event) noexcept {
    if (decision.action == TaskRouteAction::continue_active) {
        if (!has_active_) {
            return create_task(decision, event);
        }
        active_.updated_at_ms = event.timestamp_ms;
        return store_.save(active_);
    }

    if (decision.action == TaskRouteAction::new_task) {
        const bool had_active = has_active_;
        const TaskSnapshot previous = active_;
        if (!suspend_active(event.timestamp_ms)) {
            return false;
        }
        if (create_task(decision, event)) {
            return true;
        }
        if (had_active) {
            TaskSnapshot rollback = previous;
            rollback.status = TaskStatus::active;
            if (store_.save(rollback)) {
                active_ = rollback;
                has_active_ = true;
            }
        }
        return false;
    }

    if (decision.action == TaskRouteAction::resume_task) {
        if (has_active_ && active_.id == decision.task_id) {
            active_.updated_at_ms = event.timestamp_ms;
            return store_.save(active_);
        }

        TaskSnapshot restored;
        if (decision.task_id == 0 || !store_.load(decision.task_id, restored) ||
            restored.status != TaskStatus::suspended) {
            return false;
        }
        const bool had_active = has_active_;
        const TaskSnapshot previous = active_;
        if (!suspend_active(event.timestamp_ms)) {
            return false;
        }
        restored.status = TaskStatus::active;
        restored.updated_at_ms = event.timestamp_ms;
        if (!store_.save(restored)) {
            if (had_active) {
                TaskSnapshot rollback = previous;
                rollback.status = TaskStatus::active;
                if (store_.save(rollback)) {
                    active_ = rollback;
                    has_active_ = true;
                }
            }
            return false;
        }
        active_ = restored;
        has_active_ = true;
        return true;
    }
    return false;
}

bool TaskStack::restore(TaskId id) noexcept {
    TaskSnapshot restored;
    if (id == 0 || !store_.load(id, restored)) {
        return false;
    }
    if (restored.status == TaskStatus::completed) {
        return false;
    }
    if (has_active_ && active_.id == id) {
        return true;
    }
    if (!suspend_active(restored.updated_at_ms)) {
        return false;
    }

    if (!has_active_) {
        // A stale active task (e.g. from before a restart) must not stay
        // active alongside the restored one.
        TaskSnapshot stale;
        bool found = false;
        if (!store_.load_active(stale, found)) {
            return false;
        }
        if (found && stale.id != id) {
            stale.status = TaskStatus::suspended;
            if (!store_.save(stale)) {
                return false;
            }
        }
    }
    restored.status = TaskStatus::active;
    if (!store_.save(restored)) {
        return false;
    }
    active_ = restored;
    has_active_ = true;
    return true;
}

bool TaskStack::restore_active() noexcept {
    TaskSnapshot stored;
    bool found = false;
    if (!store_.load_active(stored, found)) {
        return false;
    }
    if (found) {
        active_ = stored;
        has_active_ = true;
    }
    return true;
}

bool TaskStack::erase(TaskId id) noexcept {
    if (id == 0 || !store_.erase(id)) {
        return false;
    }
    if (has_active_ && active_.id == id) {
        active_ = TaskSnapshot{};
        has_active_ = false;
    }
    return true;
}

bool TaskStack::set_sync_scope(TaskId id, SyncScope scope) noexcept {
    if (has_active_ && active_.id == id) {
        const SyncScope previous = active_.sync;
        active_.sync = scope;
        if (store_.save(active_)) {
            return true;
        }
        active_.sync = previous;
        return false;
    }
    TaskSnapshot stored;
    if (id == 0 || !store_.load(id, stored)) {
        return false;
    }
    stored.sync = scope;
    return store_.save(stored);
}

bool TaskStack::update_summary(const TaskSummary& summary) noexcept {
    if (!has_active_) {
        return false;
    }
    const TaskSummary previous = active_.summary;
    active_.summary = summary;
    if (store_.save(active_)) {
        return true;
    }
    active_.summary = previous;
    return false;
}

bool TaskStack::record_turn(std::uint64_t timestamp_ms) noexcept {
    if (!has_active_) {
        return false;
    }
    const TaskSnapshot previous = active_;
    if (active_.turn_count != std::numeric_limits<std::uint32_t>::max()) {
        ++active_.turn_count;
    }
    active_.updated_at_ms = timestamp_ms;
    if (store_.save(active_)) {
        return true;
    }
    active_ = previous;
    return false;
}

bool TaskStack::suspend_active(std::uint64_t timestamp_ms) noexcept {
    if (!has_active_) {
        return true;
    }
    TaskSnapshot suspended = active_;
    suspended.status = TaskStatus::suspended;
    suspended.updated_at_ms = timestamp_ms;
    if (!store_.save(suspended)) {
        return false;
    }
    active_ = suspended;
    has_active_ = false;
    return true;
}

bool TaskStack::create_task(const TaskRouteDecision& decision,
                            const AgentEvent& event) noexcept {
    TaskId id = 0;
    if (!store_.allocate_task_id(id) || id == 0) {
        return false;
    }

    TaskSnapshot created;
    created.id = id;
    created.status = TaskStatus::active;
    created.updated_at_ms = event.timestamp_ms;
    // A task inherits the cloud opt-in of the event that created it.
    created.sync = event.sync;
    if (decision.new_task_title.empty()) {
        assign_title(created.title, event.text);
    } else {
        created.title = decision.new_task_title;
    }
    if (!store_.save(created)) {
        return false;
    }
    active_ = created;
    has_active_ = true;
    return true;
}

}  // namespace agent
