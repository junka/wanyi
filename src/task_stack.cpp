#include "agent/task_stack.hpp"

#include <limits>

namespace agent {
namespace {

void assign_title(TaskTitle& title, const Text& text) noexcept {
    title.assign_prefix(text.c_str(), text.size());
}

}  // namespace

std::size_t TaskStack::find(TaskId id) const noexcept {
    for (std::size_t i = 0; i < active_count_; ++i) {
        if (active_[i].snapshot.id == id) {
            return i;
        }
    }
    return kMaxActiveTasks;
}

bool TaskStack::is_live(TaskId id,
                        const TaskId* live,
                        std::size_t count) const noexcept {
    for (std::size_t i = 0; i < count; ++i) {
        if (live[i] == id) {
            return true;
        }
    }
    return is_live_task(id);
}

bool TaskStack::register_live_task(TaskId id) noexcept {
    if (id == 0) {
        return false;
    }
    if (live_count_ == live_ids_.size()) {
        return false;
    }
    live_ids_[live_count_++] = id;
    return true;
}

bool TaskStack::unregister_live_task(TaskId id) noexcept {
    for (std::size_t i = 0; i < live_count_; ++i) {
        if (live_ids_[i] == id) {
            for (std::size_t j = i + 1; j < live_count_; ++j) {
                live_ids_[j - 1] = live_ids_[j];
            }
            --live_count_;
            return true;
        }
    }
    return false;
}

bool TaskStack::is_live_task(TaskId id) const noexcept {
    if (id == 0) {
        return false;
    }
    for (std::size_t i = 0; i < live_count_; ++i) {
        if (live_ids_[i] == id) {
            return true;
        }
    }
    return false;
}

bool TaskStack::load(TaskId id, TaskSnapshot& snapshot) const noexcept {
    const std::size_t index = find(id);
    if (index != kMaxActiveTasks) {
        snapshot = active_[index].snapshot;
        return true;
    }
    return store_.load(id, snapshot);
}

bool TaskStack::activate(const TaskSnapshot& snapshot) noexcept {
    const std::size_t existing = find(snapshot.id);
    const bool is_new = existing == kMaxActiveTasks;
    if (is_new && active_count_ == active_.size()) {
        return false;  // every slot is taken by another task
    }

    // Build the list with any previous copy of this task removed, then shift
    // right and insert at the front as most recently used. Moving an existing
    // task to the front keeps the total count the same.
    std::size_t count = active_count_;
    if (!is_new) {
        for (std::size_t i = existing + 1; i < active_count_; ++i) {
            active_[i - 1] = active_[i];
        }
        --count;
    }
    for (std::size_t i = count; i > 0; --i) {
        active_[i] = active_[i - 1];
    }
    active_[0].snapshot = snapshot;
    active_count_ = count + 1;
    return true;
}

bool TaskStack::suspend(TaskId id, std::uint64_t timestamp_ms) noexcept {
    const std::size_t index = find(id);
    if (index == kMaxActiveTasks) {
        return true;
    }
    TaskSnapshot suspended = active_[index].snapshot;
    suspended.status = TaskStatus::suspended;
    suspended.updated_at_ms = timestamp_ms;
    if (!store_.save(suspended)) {
        return false;
    }
    for (std::size_t i = index + 1; i < active_count_; ++i) {
        active_[i - 1] = active_[i];
    }
    --active_count_;
    return true;
}

bool TaskStack::suspend_others(const TaskId* keep,
                               std::size_t keep_count,
                               std::uint64_t timestamp_ms) noexcept {
    for (std::size_t i = active_count_; i > 0; --i) {
        const TaskId id = active_[i - 1].snapshot.id;
        if (is_live(id, keep, keep_count)) {
            continue;
        }
        if (!suspend(id, timestamp_ms)) {
            return false;
        }
    }
    return true;
}

bool TaskStack::build_route_request(const AgentEvent& event,
                                    TaskRouteRequest& request) noexcept {
    request = TaskRouteRequest{};
    request.event = event;
    request.has_active_task = has_active_task();
    if (has_active_task()) {
        request.active_task = active_[0].snapshot;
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
                            const AgentEvent& event,
                            const TaskId* live_tasks,
                            std::size_t live_count,
                            TaskId& bound_task) noexcept {
    if (decision.action == TaskRouteAction::continue_active) {
        if (has_active_task()) {
            const std::size_t index = find(active_[0].snapshot.id);
            const std::uint64_t previous = active_[index].snapshot.updated_at_ms;
            active_[index].snapshot.updated_at_ms = event.timestamp_ms;
            if (!store_.save(active_[index].snapshot)) {
                active_[index].snapshot.updated_at_ms = previous;
                return false;
            }
            bound_task = active_[index].snapshot.id;
            return true;
        }
        TaskSnapshot created;
        if (!create_task(decision, event, created)) {
            return false;
        }
        // Bind the newly created task and make it the active focus, so its
        // snapshot is readable and record_turn/update_summary can find it.
        if (!activate(created)) {
            return false;
        }
        bound_task = created.id;
        return true;
    }

    if (decision.action == TaskRouteAction::new_task) {
        // Refuse before writing anything when every active slot is held by a
        // task with a live turn: the new task could not be activated.
        std::size_t kept_active = 0;
        for (std::size_t i = 0; i < active_count_; ++i) {
            if (is_live(active_[i].snapshot.id, live_tasks, live_count)) {
                ++kept_active;
            }
        }
        if (kept_active >= active_.size()) {
            return false;
        }
        std::array<TaskSnapshot, kMaxActiveTasks> backup{};
        const std::size_t backup_count = active_count_;
        for (std::size_t i = 0; i < backup_count; ++i) {
            backup[i] = active_[i].snapshot;
        }
        TaskSnapshot created;
        if (!create_task(decision, event, created)) {
            return false;
        }
        // Suspend the other active tasks, except this one and any task that a
        // live turn is still using. live_tasks/count comes from the caller
        // (the core's in-flight turns) and is at most kMaxActiveTasks.
        TaskId kept[TaskStack::kMaxActiveTasks + 1];
        kept[0] = created.id;
        std::size_t kept_count = 1;
        for (std::size_t i = 0; i < live_count && kept_count < kMaxActiveTasks + 1; ++i) {
            kept[kept_count++] = live_tasks[i];
        }
        if (!suspend_others(kept, kept_count, event.timestamp_ms) ||
            !activate(created)) {
            // Roll back the switch: restore the snapshots that were suspended
            // and drop the task that was already persisted as active.
            for (std::size_t i = 0; i < backup_count; ++i) {
                store_.save(backup[i]);
                active_[i].snapshot = backup[i];
            }
            active_count_ = backup_count;
            store_.erase(created.id);
            return false;
        }
        bound_task = created.id;
        return true;
    }

    if (decision.action == TaskRouteAction::resume_task) {
        if (decision.task_id == 0) {
            return false;
        }
        TaskSnapshot restored;
        if (!load(decision.task_id, restored) ||
            restored.status == TaskStatus::completed) {
            return false;
        }
        const TaskSnapshot original = restored;
        // Refuse before writing anything when the active set is full of live
        // tasks and the target is not already among them.
        std::size_t kept_active = 0;
        bool already_active = false;
        for (std::size_t i = 0; i < active_count_; ++i) {
            const TaskId id = active_[i].snapshot.id;
            if (id == restored.id) {
                already_active = true;
                ++kept_active;
            } else if (is_live(id, live_tasks, live_count)) {
                ++kept_active;
            }
        }
        if (!already_active && kept_active >= active_.size()) {
            return false;
        }
        std::array<TaskSnapshot, kMaxActiveTasks> backup{};
        const std::size_t backup_count = active_count_;
        for (std::size_t i = 0; i < backup_count; ++i) {
            backup[i] = active_[i].snapshot;
        }
        restored.status = TaskStatus::active;
        restored.updated_at_ms = event.timestamp_ms;
        if (!store_.save(restored)) {
            return false;
        }
        TaskId kept[TaskStack::kMaxActiveTasks + 1];
        kept[0] = restored.id;
        std::size_t kept_count = 1;
        for (std::size_t i = 0; i < live_count && kept_count < kMaxActiveTasks + 1; ++i) {
            kept[kept_count++] = live_tasks[i];
        }
        if (!suspend_others(kept, kept_count, event.timestamp_ms) ||
            !activate(restored)) {
            // Roll back: put the target back to its previous snapshot and
            // restore the active tasks suspended by the failed switch.
            store_.save(original);
            for (std::size_t i = 0; i < backup_count; ++i) {
                store_.save(backup[i]);
                active_[i].snapshot = backup[i];
            }
            active_count_ = backup_count;
            return false;
        }
        bound_task = restored.id;
        return true;
    }

    return false;
}

bool TaskStack::restore(TaskId id) noexcept {
    TaskSnapshot restored;
    if (id == 0 || !store_.load(id, restored) ||
        restored.status == TaskStatus::completed) {
        return false;
    }
    // Restoration is a startup action: exactly one task becomes the active focus.
    // Any task still marked active in the store (for example from a previous
    // run) must not stay active alongside the restored one, and the restored
    // task replaces whatever the stack held before.
    TaskSnapshot active_snapshot;
    bool found = false;
    if (!store_.load_active(active_snapshot, found)) {
        return false;
    }
    if (found && active_snapshot.id != id) {
        active_snapshot.status = TaskStatus::suspended;
        if (!store_.save(active_snapshot)) {
            return false;
        }
    }
    restored.status = TaskStatus::active;
    if (!store_.save(restored)) {
        if (found && active_snapshot.id != id) {
            active_snapshot.status = TaskStatus::active;
            store_.save(active_snapshot);
        }
        return false;
    }
    active_count_ = 0;
    return activate(restored);
}

bool TaskStack::restore_active() noexcept {
    TaskSnapshot stored;
    bool found = false;
    if (!store_.load_active(stored, found)) {
        return false;
    }
    if (found) {
        active_count_ = 0;
        return activate(stored);
    }
    return true;
}

bool TaskStack::erase(TaskId id) noexcept {
    if (id == 0 || !store_.erase(id)) {
        return false;
    }
    const std::size_t index = find(id);
    if (index != kMaxActiveTasks) {
        for (std::size_t i = index + 1; i < active_count_; ++i) {
            active_[i - 1] = active_[i];
        }
        --active_count_;
    }
    return true;
}

bool TaskStack::set_sync_scope(TaskId id, SyncScope scope) noexcept {
    const std::size_t index = find(id);
    if (index != kMaxActiveTasks) {
        const SyncScope previous = active_[index].snapshot.sync;
        active_[index].snapshot.sync = scope;
        if (store_.save(active_[index].snapshot)) {
            return true;
        }
        active_[index].snapshot.sync = previous;
        return false;
    }
    TaskSnapshot stored;
    if (id == 0 || !store_.load(id, stored)) {
        return false;
    }
    stored.sync = scope;
    return store_.save(stored);
}

bool TaskStack::update_summary(TaskId id, const TaskSummary& summary) noexcept {
    const std::size_t index = find(id);
    if (index == kMaxActiveTasks) {
        return false;
    }
    const TaskSummary previous = active_[index].snapshot.summary;
    active_[index].snapshot.summary = summary;
    if (store_.save(active_[index].snapshot)) {
        return true;
    }
    active_[index].snapshot.summary = previous;
    return false;
}

bool TaskStack::record_turn(TaskId id, std::uint64_t timestamp_ms) noexcept {
    const std::size_t index = find(id);
    if (index == kMaxActiveTasks) {
        return false;
    }
    const TaskSnapshot previous = active_[index].snapshot;
    if (active_[index].snapshot.turn_count != std::numeric_limits<std::uint32_t>::max()) {
        ++active_[index].snapshot.turn_count;
    }
    active_[index].snapshot.updated_at_ms = timestamp_ms;
    if (store_.save(active_[index].snapshot)) {
        return true;
    }
    active_[index].snapshot = previous;
    return false;
}

bool TaskStack::create_task(const TaskRouteDecision& decision,
                            const AgentEvent& event,
                            TaskSnapshot& out) noexcept {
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
    // Persist before activating so a store failure leaves no active task behind.
    if (!store_.save(created)) {
        return false;
    }
    out = created;
    return true;
}

}  // namespace agent
