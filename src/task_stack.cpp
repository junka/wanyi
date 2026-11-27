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
    TaskSnapshotList all_tasks;
    if (!store_.list_snapshots(all_tasks) || all_tasks.count > all_tasks.items.size()) {
        return false;
    }
    for (std::size_t i = 0; i < all_tasks.count; ++i) {
        if (all_tasks.items[i].status != TaskStatus::suspended) {
            continue;
        }
        if (request.suspended_tasks.count == request.suspended_tasks.items.size()) {
            return false;
        }
        request.suspended_tasks.items[request.suspended_tasks.count++] = all_tasks.items[i];
    }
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
        TaskSnapshotList all_tasks;
        if (!store_.list_snapshots(all_tasks) || all_tasks.count > all_tasks.items.size()) {
            return false;
        }
        for (std::size_t i = 0; i < all_tasks.count; ++i) {
            TaskSnapshot& snapshot = all_tasks.items[i];
            if (snapshot.id == id || snapshot.status != TaskStatus::active) {
                continue;
            }
            snapshot.status = TaskStatus::suspended;
            if (!store_.save(snapshot)) {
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

bool TaskStack::record_turn(std::uint32_t timestamp_ms) noexcept {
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

bool TaskStack::suspend_active(std::uint32_t timestamp_ms) noexcept {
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
    if (!allocate_id(id)) {
        return false;
    }

    TaskSnapshot created;
    created.id = id;
    created.status = TaskStatus::active;
    created.updated_at_ms = event.timestamp_ms;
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

bool TaskStack::allocate_id(TaskId& id) noexcept {
    TaskId candidate = has_active_ ? active_.id + 1 : 1;
    if (candidate == 0) {
        candidate = 1;
    }

    for (std::size_t attempt = 0; attempt <= kTaskCatalogCapacity; ++attempt) {
        TaskSnapshot existing;
        if (!store_.load(candidate, existing)) {
            id = candidate;
            return true;
        }
        ++candidate;
        if (candidate == 0) {
            candidate = 1;
        }
    }
    return false;
}

}  // namespace agent
