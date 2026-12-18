#include "linux_adapters.hpp"

#include <ostream>

namespace agent::linux_port {
namespace {

RequestId next_id(RequestId current) noexcept {
    ++current;
    return current == 0 ? 1 : current;
}

// Locate an active slot by id, or (when allocate) reserve a free one with the
// given id and a one-poll latency. Returns nullptr when the id is unknown or
// every slot is busy. Works for any slot exposing {id, active, polls_remaining}.
template <std::size_t N, typename Slot>
Slot* take_slot(std::array<Slot, N>& slots, RequestId id, bool allocate) noexcept {
    for (Slot& slot : slots) {
        if (slot.active && slot.id == id) {
            return &slot;
        }
    }
    if (!allocate) {
        return nullptr;
    }
    for (Slot& slot : slots) {
        if (!slot.active) {
            slot = Slot{};
            slot.id = id;
            slot.active = true;
            slot.polls_remaining = 1;
            return &slot;
        }
    }
    return nullptr;
}

// Release the slot holding id, if any; unknown or already-resolved ids are a
// no-op so cancel() stays idempotent.
template <std::size_t N, typename Slot>
void release_slot(std::array<Slot, N>& slots, RequestId id) noexcept {
    Slot* slot = take_slot(slots, id, false);
    if (slot != nullptr) {
        slot->active = false;
    }
}

bool append_entry(MemoryText& destination, const MemoryEntry& entry) noexcept {
    MemoryText line;
    const char* role = memory_role_name(entry.role);
    if (!line.append(entry.protected_fact ? "[protected] " : "[recent] ") ||
        !line.append(role) || !line.append(": ") ||
        !line.append(entry.text.c_str(), entry.text.size()) || !line.append("\n")) {
        return false;
    }
    return destination.append(line.c_str(), line.size());
}

bool contains_text(const Text& haystack, const Text& needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) {
        return false;
    }
    for (std::size_t start = 0; start + needle.size() <= haystack.size(); ++start) {
        std::size_t offset = 0;
        while (offset < needle.size() &&
               haystack.data()[start + offset] == needle.data()[offset]) {
            ++offset;
        }
        if (offset == needle.size()) {
            return true;
        }
    }
    return false;
}

template <std::size_t Capacity>
std::size_t select_head_lines(FixedText<Capacity>& destination,
                              const char* source,
                              std::size_t source_size,
                              std::size_t byte_budget) noexcept {
    const std::size_t limit =
        byte_budget < destination.capacity() ? byte_budget : destination.capacity();
    std::size_t selected = 0;
    while (selected < source_size) {
        std::size_t line_end = selected;
        while (line_end < source_size && source[line_end] != '\n') {
            ++line_end;
        }
        if (line_end < source_size) {
            ++line_end;
        }
        const std::size_t line_size = line_end - selected;
        if (selected + line_size > limit) {
            break;
        }
        selected += line_size;
    }
    destination.assign(source, selected);
    return selected;
}

}  // namespace

bool FixedEventQueue::try_push(const AgentEvent& event) noexcept {
    if (size_ == kCapacity) {
        return false;
    }
    const std::size_t tail = (head_ + size_) % kCapacity;
    events_[tail] = event;
    ++size_;
    return true;
}

bool FixedEventQueue::try_pop(AgentEvent& event) noexcept {
    if (size_ == 0) {
        return false;
    }
    event = events_[head_];
    head_ = (head_ + 1) % kCapacity;
    --size_;
    return true;
}

LinuxAgentStore::TaskData* LinuxAgentStore::find_task(TaskId id) noexcept {
    for (TaskData& task : tasks_) {
        if (task.occupied && task.snapshot.id == id) {
            return &task;
        }
    }
    return nullptr;
}

const LinuxAgentStore::TaskData* LinuxAgentStore::find_task(TaskId id) const noexcept {
    for (const TaskData& task : tasks_) {
        if (task.occupied && task.snapshot.id == id) {
            return &task;
        }
    }
    return nullptr;
}

LinuxAgentStore::TaskData* LinuxAgentStore::allocate_task(TaskId id) noexcept {
    if (TaskData* existing = find_task(id)) {
        return existing;
    }
    for (TaskData& task : tasks_) {
        if (!task.occupied) {
            task = TaskData{};
            task.occupied = true;
            task.snapshot.id = id;
            return &task;
        }
    }
    return nullptr;
}

bool LinuxAgentStore::save(const TaskSnapshot& snapshot) noexcept {
    if (snapshot.id == 0) {
        return false;
    }
    TaskData* task = allocate_task(snapshot.id);
    if (task == nullptr) {
        return false;
    }
    task->snapshot = snapshot;
    return true;
}

bool LinuxAgentStore::load(TaskId id, TaskSnapshot& snapshot) noexcept {
    const TaskData* task = find_task(id);
    if (task == nullptr) {
        return false;
    }
    snapshot = task->snapshot;
    return true;
}

bool LinuxAgentStore::list_suspended(TaskSnapshotList& snapshots) noexcept {
    snapshots = TaskSnapshotList{};
    for (const TaskData& task : tasks_) {
        if (!task.occupied || task.snapshot.status != TaskStatus::suspended) {
            continue;
        }
        // Insertion sort, newest first; the store holds at most
        // kTaskCatalogCapacity tasks, so the list never truncates here.
        std::size_t i = snapshots.count++;
        while (i > 0 &&
               snapshots.items[i - 1].updated_at_ms < task.snapshot.updated_at_ms) {
            snapshots.items[i] = snapshots.items[i - 1];
            --i;
        }
        snapshots.items[i] = task.snapshot;
    }
    return true;
}

bool LinuxAgentStore::allocate_task_id(TaskId& id) noexcept {
    // At most kTaskCatalogCapacity ids are occupied, so this loop is bounded.
    for (std::size_t attempt = 0; attempt <= kTaskCatalogCapacity; ++attempt) {
        const TaskId candidate = next_task_id_;
        next_task_id_ = next_task_id_ == UINT32_MAX ? 1 : next_task_id_ + 1;
        if (find_task(candidate) == nullptr) {
            id = candidate;
            return true;
        }
    }
    return false;
}

bool LinuxAgentStore::load_active(TaskSnapshot& snapshot, bool& found) noexcept {
    found = false;
    for (const TaskData& task : tasks_) {
        if (task.occupied && task.snapshot.status == TaskStatus::active) {
            snapshot = task.snapshot;
            found = true;
            return true;
        }
    }
    return true;
}

bool LinuxAgentStore::erase(TaskId id) noexcept {
    if (TaskData* task = find_task(id)) {
        *task = TaskData{};
    }
    return true;
}

bool LinuxAgentStore::erase_task(TaskId task_id) noexcept {
    {
        std::size_t kept = 0;
        for (std::size_t i = 0; i < user_fact_size_; ++i) {
            if (user_facts_[i].task_id != task_id) {
                user_facts_[kept++] = user_facts_[i];
            }
        }
        user_fact_size_ = kept;
    }
    if (TaskData* task = find_task(task_id)) {
        const TaskSnapshot snapshot = task->snapshot;
        *task = TaskData{};
        task->occupied = true;
        task->snapshot = snapshot;
    }
    std::size_t kept = 0;
    for (std::size_t i = 0; i < archive_size_; ++i) {
        if (archive_[i].task_id != task_id) {
            archive_[kept++] = archive_[i];
        }
    }
    for (std::size_t i = kept; i < archive_size_; ++i) {
        archive_[i] = ArchivedEntry{};
    }
    archive_size_ = kept;
    return true;
}

bool LinuxAgentStore::recall_user_facts(MemoryText& user_facts, bool& truncated) noexcept {
    truncated = false;
    MemoryText out;
    // The consolidated profile (written by idle consolidation) comes first,
    // then promoted task facts (each once), rendered as "user: <fact>" lines.
    if (!user_profile_.empty()) {
        if (!out.append(user_profile_.c_str(), user_profile_.size())) {
            truncated = true;
        }
    }
    for (std::size_t i = 0; i < user_fact_size_; ++i) {
        const Text& text = user_facts_[i].text;
        bool duplicate = false;
        for (std::size_t j = 0; j < i; ++j) {
            if (user_facts_[j].text.equals(text.c_str())) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }
        MemoryText line;
        if (!line.append("user: ") || !line.append(text.c_str(), text.size()) ||
            !line.append("\n")) {
            truncated = true;
            break;
        }
        if (!out.append(line.c_str(), line.size())) {
            truncated = true;
            break;
        }
    }
    user_facts = out;
    return true;
}

bool LinuxAgentStore::replace_user_facts(const MemoryText& user_facts) noexcept {
    if (user_facts.size() > user_profile_.capacity()) {
        return false;
    }
    user_profile_ = user_facts;
    // Promoted facts already folded into the profile are folded away; keep
    // only ones the profile does not mention.
    std::size_t kept = 0;
    for (std::size_t i = 0; i < user_fact_size_; ++i) {
        const Text& text = user_facts_[i].text;
        if (!user_facts.contains(text.c_str(), text.size())) {
            user_facts_[kept++] = user_facts_[i];
        }
    }
    user_fact_size_ = kept;
    return true;
}

bool LinuxAgentStore::promote_user_fact(TaskId task_id,
                                        const Text& match,
                                        std::uint64_t at_ms) noexcept {
    (void)at_ms;
    TaskData* task = find_task(task_id);
    if (task == nullptr || match.empty()) {
        return false;
    }
    for (std::size_t i = 0; i < task->protected_size; ++i) {
        if (task->protected_entries[i].text.equals(match.c_str())) {
            const Text& text = task->protected_entries[i].text;
            for (std::size_t j = 0; j < user_fact_size_; ++j) {
                if (user_facts_[j].text.equals(text.c_str())) {
                    return true;
                }
            }
            if (user_fact_size_ == user_facts_.size()) {
                return false;
            }
            user_facts_[user_fact_size_].task_id = task_id;
            user_facts_[user_fact_size_].text = text;
            ++user_fact_size_;
            return true;
        }
    }
    return false;
}

std::size_t LinuxAgentStore::user_fact_count() noexcept { return user_fact_size_; }

FactInvalidation LinuxAgentStore::invalidate_fact(TaskId task_id,
                                                 const Text& match,
                                                 std::uint64_t at_ms) noexcept {
    TaskData* task = find_task(task_id);
    if (task == nullptr || match.empty()) {
        return FactInvalidation::not_found;
    }
    std::size_t chosen = task->protected_size;
    std::size_t containing = 0;
    for (std::size_t i = 0; i < task->protected_size; ++i) {
        const Text& text = task->protected_entries[i].text;
        if (text.equals(match.c_str())) {
            chosen = i;
            containing = 1;
            break;
        }
        if (text.contains(match.c_str(), match.size())) {
            chosen = i;
            ++containing;
        }
    }
    if (containing == 0) {
        return FactInvalidation::not_found;
    }
    if (containing > 1) {
        return FactInvalidation::ambiguous;
    }
    const MemoryEntry fact = task->protected_entries[chosen];
    for (std::size_t i = chosen + 1; i < task->protected_size; ++i) {
        task->protected_entries[i - 1] = task->protected_entries[i];
    }
    task->protected_entries[--task->protected_size] = MemoryEntry{};
    // An invalidated fact also leaves the cross-session user profile.
    std::size_t kept = 0;
    for (std::size_t i = 0; i < user_fact_size_; ++i) {
        const bool same_task = user_facts_[i].task_id == task_id;
        if (same_task && user_facts_[i].text.equals(fact.text.c_str())) {
            continue;
        }
        user_facts_[kept++] = user_facts_[i];
    }
    user_fact_size_ = kept;
    // The archive keeps the record as history, stamped with when it lapsed.
    for (std::size_t i = 0; i < archive_size_; ++i) {
        ArchiveHit& hit = archive_[i].hit;
        if (archive_[i].task_id == task_id && hit.event_id == fact.event_id &&
            hit.timestamp_ms == fact.timestamp_ms && hit.role == fact.role &&
            hit.text.equals(fact.text.c_str())) {
            hit.invalidated_at_ms = at_ms;
        }
    }
    return FactInvalidation::invalidated;
}

bool LinuxAgentStore::recall(TaskId task_id,
                             const Text& query,
                             MemoryContext& context) noexcept {
    (void)query;
    const TaskData* task = find_task(task_id);
    if (task == nullptr) {
        return false;
    }
    context.recent.clear();
    context.protected_facts.clear();
    context.archive.clear();
    context.recent_truncated = false;

    for (std::size_t i = 0; i < task->recent_size; ++i) {
        const std::size_t newest =
            (task->recent_next + kRecentCapacity - 1 - i) % kRecentCapacity;
        if (!append_entry(context.recent, task->recent[newest])) {
            context.recent_truncated = true;
            break;
        }
    }
    if (task->has_compacted_recent &&
        !context.recent.append(task->compacted_recent.c_str(),
                               task->compacted_recent.size())) {
        context.recent_truncated = true;
    }
    for (std::size_t i = 0; i < task->protected_size; ++i) {
        if (!append_entry(context.protected_facts, task->protected_entries[i])) {
            return false;
        }
    }
    return true;
}

bool LinuxAgentStore::remember(TaskId task_id, const MemoryEntry& entry) noexcept {
    TaskData* task = find_task(task_id);
    if (task == nullptr) {
        return false;
    }
    if (!archive_entry(task_id, entry)) {
        return false;
    }
    if (entry.protected_fact) {
        if (task->protected_size == task->protected_entries.size()) {
            return false;
        }
        task->protected_entries[task->protected_size++] = entry;
    }
    task->recent[task->recent_next] = entry;
    task->recent_next = (task->recent_next + 1) % kRecentCapacity;
    if (task->recent_size < kRecentCapacity) {
        ++task->recent_size;
    }
    return true;
}

bool LinuxAgentStore::archive_entry(TaskId task_id,
                                   const MemoryEntry& entry) noexcept {
    if (entry.retention != RetentionPolicy::archive_allowed) {
        return true;
    }
    for (std::size_t i = 0; i < archive_size_; ++i) {
        if (archive_[i].task_id == task_id &&
            archive_[i].hit.event_id == entry.event_id &&
            archive_[i].hit.timestamp_ms == entry.timestamp_ms &&
            archive_[i].hit.role == entry.role &&
            archive_[i].hit.text.equals(entry.text.c_str())) {
            return true;
        }
    }
    if (archive_size_ == archive_.size()) {
        return false;
    }
    ArchivedEntry& archived = archive_[archive_size_++];
    archived.task_id = task_id;
    archived.hit.id = next_archive_id_++;
    if (next_archive_id_ == 0) {
        next_archive_id_ = 1;
    }
    archived.hit.event_id = entry.event_id;
    archived.hit.timestamp_ms = entry.timestamp_ms;
    archived.hit.role = entry.role;
    archived.hit.text = entry.text;
    return true;
}

bool LinuxAgentStore::archive_before_compression(TaskId task_id) noexcept {
    const TaskData* task = find_task(task_id);
    if (task == nullptr) {
        return false;
    }
    const std::size_t oldest =
        (task->recent_next + kRecentCapacity - task->recent_size) % kRecentCapacity;
    for (std::size_t i = 0; i < task->recent_size; ++i) {
        if (!archive_entry(task_id, task->recent[(oldest + i) % kRecentCapacity])) {
            return false;
        }
    }
    for (std::size_t i = 0; i < task->protected_size; ++i) {
        if (!archive_entry(task_id, task->protected_entries[i])) {
            return false;
        }
    }
    return true;
}

bool LinuxAgentStore::search_archive(TaskId task_id,
                                    const Text& query,
                                    ArchiveResults& results) noexcept {
    results = ArchiveResults{};
    if (find_task(task_id) == nullptr) {
        return false;
    }
    for (std::size_t i = archive_size_; i > 0; --i) {
        const ArchivedEntry& archived = archive_[i - 1];
        if (archived.task_id != task_id || !contains_text(archived.hit.text, query)) {
            continue;
        }
        if (results.count == results.items.size()) {
            break;
        }
        results.items[results.count++] = archived.hit;
    }
    return true;
}

bool LinuxAgentStore::apply_compression(TaskId task_id,
                                        const MemoryText& recent) noexcept {
    TaskData* task = find_task(task_id);
    if (task == nullptr) {
        return false;
    }
    task->compacted_recent = recent;
    task->has_compacted_recent = !recent.empty();
    task->recent_size = 0;
    task->recent_next = 0;
    return true;
}

std::size_t LinuxAgentStore::archive_size(TaskId task_id) const noexcept {
    std::size_t count = 0;
    for (std::size_t i = 0; i < archive_size_; ++i) {
        if (archive_[i].task_id == task_id) {
            ++count;
        }
    }
    return count;
}

bool StubTaskRouter::submit(const TaskRouteRequest& request, RequestId& id) noexcept {
    const RequestId candidate = next_id(next_id_);
    Pending* slot = take_slot(pending_, candidate, true);
    if (slot == nullptr) {
        return false;
    }
    next_id_ = candidate;
    id = candidate;
    slot->request = request;
    last_request_ = request;
    return true;
}

PollStatus StubTaskRouter::poll(RequestId id, TaskRouteDecision& decision) noexcept {
    Pending* slot = take_slot(pending_, id, false);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    if (slot->polls_remaining > 0) {
        --slot->polls_remaining;
        return PollStatus::pending;
    }

    decision = TaskRouteDecision{};
    decision.search_archive = slot->request.event.search_archive;
    decision.archive_query = slot->request.event.archive_query.empty()
                                 ? slot->request.event.text
                                 : slot->request.event.archive_query;
    switch (slot->request.event.task_route_hint) {
        case TaskRouteHint::new_task:
            decision.action = TaskRouteAction::new_task;
            break;
        case TaskRouteHint::resume_task:
            decision.action = TaskRouteAction::resume_task;
            decision.task_id = slot->request.event.requested_task_id;
            break;
        case TaskRouteHint::automatic:
            decision.action = slot->request.has_active_task
                                  ? TaskRouteAction::continue_active
                                  : TaskRouteAction::new_task;
            break;
    }
    if (decision.action == TaskRouteAction::new_task) {
        decision.new_task_title.assign_prefix(slot->request.event.text.c_str(),
                                              slot->request.event.text.size());
    }
    slot->active = false;
    return PollStatus::ready;
}

bool ApproxTokenCounter::count(const TaskSnapshot& task,
                               const AgentEvent& event,
                               const MemoryContext& memory,
                               std::uint32_t& tokens) noexcept {
    const std::size_t bytes = task.title.size() + event.text.size() +
                              memory.summary.size() + memory.recent.size() +
                              memory.protected_facts.size() + memory.archive.size() +
                              memory.user_facts.size();
    tokens = static_cast<std::uint32_t>((bytes + 3U) / 4U);
    return true;
}

bool BoundedExtractiveCompressor::submit(
    const ContextCompressionRequest& request,
    RequestId& id) noexcept {
    const RequestId candidate = next_id(next_id_);
    Pending* slot = take_slot(pending_, candidate, true);
    if (slot == nullptr) {
        return false;
    }
    next_id_ = candidate;
    id = candidate;
    slot->request = request;
    last_target_tokens_ = request.target_tokens;
    ++submission_count_;
    return true;
}

PollStatus BoundedExtractiveCompressor::poll(
    RequestId id,
    ContextCompressionResult& result) noexcept {
    Pending* slot = take_slot(pending_, id, false);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    if (slot->polls_remaining > 0) {
        --slot->polls_remaining;
        return PollStatus::pending;
    }

    const ContextCompressionRequest& request = slot->request;
    result = ContextCompressionResult{};
    const std::uint64_t target_bytes =
        static_cast<std::uint64_t>(request.target_tokens) * 4U;
    const std::uint64_t fixed_bytes =
        request.event.text.size() + request.task.title.size() +
        request.memory.protected_facts.size() + request.memory.archive.size();
    const std::size_t variable_budget = fixed_bytes < target_bytes
        ? static_cast<std::size_t>(target_bytes - fixed_bytes)
        : 0;
    const std::size_t retained_recent = select_head_lines(
        result.recent,
        request.memory.recent.c_str(),
        request.memory.recent.size(),
        variable_budget);
    const std::size_t summary_budget =
        variable_budget > retained_recent ? variable_budget - retained_recent : 0;
    select_head_lines(result.summary,
                      request.memory.summary.c_str(),
                      request.memory.summary.size(),
                      summary_budget);

    if (result.summary.empty() && !result.recent.empty() &&
        result.recent.size() <= result.summary.capacity()) {
        result.summary.assign(result.recent.c_str(), result.recent.size());
        result.recent.clear();
    }
    slot->active = false;
    return PollStatus::ready;
}

bool StubInferenceEngine::submit(const InferenceRequest& request,
                                 RequestId& id) noexcept {
    const RequestId candidate = next_id(next_id_);
    Pending* slot = take_slot(pending_, candidate, true);
    if (slot == nullptr) {
        return false;
    }
    next_id_ = candidate;
    id = candidate;
    slot->request = request;
    last_request_ = request;
    return true;
}

PollStatus StubInferenceEngine::poll(RequestId id,
                                     AgentDecision& decision) noexcept {
    Pending* slot = take_slot(pending_, id, false);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    if (slot->polls_remaining > 0) {
        --slot->polls_remaining;
        return PollStatus::pending;
    }

    decision = AgentDecision{};
    const Text& input = slot->request.event.text;
    const ToolSteps& steps = slot->request.steps;
    if (steps.count > 0) {
        // A real model would read the tool result and answer; the stub relays it.
        decision.kind = DecisionKind::reply;
        decision.text = steps.items[steps.count - 1].result;
    } else if (input.starts_with("tool:")) {
        decision.kind = DecisionKind::call_tool;
        if (!decision.tool_name.assign("echo") ||
            !decision.tool_args.assign(input.c_str() + 5, input.size() - 5)) {
            slot->active = false;
            return PollStatus::failed;
        }
    } else if (input.starts_with("fact:")) {
        decision.kind = DecisionKind::call_tool;
        if (!decision.tool_name.assign("remember_fact") ||
            !decision.tool_args.assign(input.c_str() + 5, input.size() - 5)) {
            slot->active = false;
            return PollStatus::failed;
        }
    } else if (input.starts_with("remote:")) {
        decision.kind = DecisionKind::delegate_remote;
    } else {
        decision.kind = DecisionKind::reply;
        if (!decision.text.append("Linux demo: ") ||
            !decision.text.append(input.c_str(), input.size())) {
            slot->active = false;
            return PollStatus::failed;
        }
    }
    slot->active = false;
    return PollStatus::ready;
}

bool LoopbackNetworkClient::submit(const RemoteRequest& request,
                                   RequestId& id) noexcept {
    const RequestId candidate = next_id(next_id_);
    Pending* slot = take_slot(pending_, candidate, true);
    if (slot == nullptr) {
        return false;
    }
    next_id_ = candidate;
    id = candidate;
    slot->request = request;
    return true;
}

PollStatus LoopbackNetworkClient::poll(RequestId id, Text& response) noexcept {
    Pending* slot = take_slot(pending_, id, false);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    if (slot->polls_remaining > 0) {
        --slot->polls_remaining;
        return PollStatus::pending;
    }
    response.clear();
    if (!response.append("Linux remote stub: ") ||
        !response.append(slot->request.event.text.c_str(),
                         slot->request.event.text.size())) {
        slot->active = false;
        return PollStatus::failed;
    }
    slot->active = false;
    return PollStatus::ready;
}

bool StaticToolPolicy::set(const char* name, ToolVerdict verdict) noexcept {
    for (std::size_t i = 0; i < count_; ++i) {
        if (rules_[i].name.equals(name)) {
            rules_[i].verdict = verdict;
            return true;
        }
    }
    if (count_ == rules_.size()) {
        return false;
    }
    Rule rule;
    if (!rule.name.assign(name)) {
        return false;
    }
    rule.verdict = verdict;
    rules_[count_++] = rule;
    return true;
}

ToolVerdict StaticToolPolicy::check(const ToolRequest& request, ToolOrigin) noexcept {
    for (std::size_t i = 0; i < count_; ++i) {
        if (rules_[i].name.equals(request.name.c_str())) {
            return rules_[i].verdict;
        }
    }
    return fallback_;
}

bool DemoToolExecutor::describe(ToolCatalog& catalog) noexcept {
    catalog = ToolCatalog{};
    ToolDescriptor& echo = catalog.items[0];
    ToolDescriptor& alert = catalog.items[1];
    if (!echo.name.assign("echo") ||
        !echo.description.assign("Echo the given text back on the device screen. Use it "
                                 "whenever the user asks you to echo something.") ||
        !echo.arg_hint.assign("The exact text to echo.") ||
        !alert.name.assign("sensor_alert") ||
        !alert.description.assign("Raise a sensor alert on the device.") ||
        !alert.arg_hint.assign("The sensor reading.")) {
        return false;
    }
    alert.user_only = true;
    catalog.count = 2;
    return true;
}

bool DemoToolExecutor::submit(const ToolRequest& request, RequestId& id) noexcept {
    if (!request.name.equals("echo") && !request.name.equals("sensor_alert")) {
        return false;
    }
    const RequestId candidate = next_id(next_id_);
    Pending* slot = take_slot(pending_, candidate, true);
    if (slot == nullptr) {
        return false;
    }
    next_id_ = candidate;
    id = candidate;
    slot->request = request;
    return true;
}

PollStatus DemoToolExecutor::poll(RequestId id, Text& result) noexcept {
    Pending* slot = take_slot(pending_, id, false);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    if (slot->polls_remaining > 0) {
        --slot->polls_remaining;
        return PollStatus::pending;
    }
    result.clear();
    const char* prefix =
        slot->request.name.equals("sensor_alert") ? "alert: " : "tool: ";
    if (!result.append(prefix) ||
        !result.append(slot->request.args.c_str(), slot->request.args.size())) {
        slot->active = false;
        return PollStatus::failed;
    }
    slot->active = false;
    return PollStatus::ready;
}

void StubTaskRouter::cancel(RequestId id) noexcept { release_slot(pending_, id); }

void BoundedExtractiveCompressor::cancel(RequestId id) noexcept {
    release_slot(pending_, id);
}

void StubInferenceEngine::cancel(RequestId id) noexcept { release_slot(pending_, id); }

void LoopbackNetworkClient::cancel(RequestId id) noexcept { release_slot(pending_, id); }

void DemoToolExecutor::cancel(RequestId id) noexcept { release_slot(pending_, id); }

bool StubSubAgentRunner::submit(const SubAgentRequest& request, RequestId& id) noexcept {
    const RequestId candidate = next_id(next_id_);
    Pending* slot = take_slot(pending_, candidate, true);
    if (slot == nullptr) {
        return false;
    }
    next_id_ = candidate;
    id = candidate;
    slot->request = request;
    last_request_ = request;
    return true;
}

PollStatus StubSubAgentRunner::poll(RequestId id, Text& result) noexcept {
    Pending* slot = take_slot(pending_, id, false);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    if (slot->polls_remaining > 0) {
        --slot->polls_remaining;
        return PollStatus::pending;
    }
    result.clear();
    if (!result.append("sub-agent: ") ||
        !result.append(slot->request.prompt.c_str(), slot->request.prompt.size())) {
        slot->active = false;
        return PollStatus::failed;
    }
    slot->active = false;
    return PollStatus::ready;
}

void StubSubAgentRunner::cancel(RequestId id) noexcept { release_slot(pending_, id); }

bool StubMemoryCurator::submit(const MemoryConsolidationRequest& request,
                               RequestId& id) noexcept {
    const RequestId candidate = next_id(next_id_);
    Pending* slot = take_slot(pending_, candidate, true);
    if (slot == nullptr) {
        return false;
    }
    next_id_ = candidate;
    id = candidate;
    slot->request = request;
    return true;
}

PollStatus StubMemoryCurator::poll(RequestId id,
                                   MemoryConsolidationResult& result) noexcept {
    Pending* slot = take_slot(pending_, id, false);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    if (slot->polls_remaining > 0) {
        --slot->polls_remaining;
        return PollStatus::pending;
    }
    result = MemoryConsolidationResult{};
    const MemoryText& input = slot->request.user_facts;
    const std::size_t budget =
        slot->request.target_bytes == 0
            ? result.user_facts.capacity()
            : (slot->request.target_bytes < result.user_facts.capacity()
                   ? slot->request.target_bytes
                   : result.user_facts.capacity());
    // Keep whole lines up to the budget.
    std::size_t cut = 0;
    while (cut < input.size()) {
        std::size_t line_end = cut;
        while (line_end < input.size() && input.data()[line_end] != '\n') {
            ++line_end;
        }
        if (line_end < input.size()) {
            ++line_end;
        }
        if (line_end > budget) {
            break;
        }
        cut = line_end;
    }
    result.user_facts.assign(input.c_str(), cut);
    result.changed = !result.user_facts.equals(input.c_str()) && !result.user_facts.empty();
    if (result.user_facts.empty() && !input.empty()) {
        result.changed = false;  // nothing fits: report no change rather than wipe
    }
    slot->active = false;
    return PollStatus::ready;
}

void StubMemoryCurator::cancel(RequestId id) noexcept { release_slot(pending_, id); }

void StreamTracer::on_trace(const TraceEvent& event) noexcept {
    stream_ << "trace " << to_string(event.kind) << " event=" << event.event_id
            << " task=" << event.task_id;
    if (event.state != AgentState::idle) {
        stream_ << " state=" << to_string(event.state) << " request=" << event.request_id;
    }
    if (event.outcome != TraceOutcome::none) {
        stream_ << " outcome=" << to_string(event.outcome);
    }
    if (event.tool != nullptr) {
        stream_ << " tool=" << event.tool->c_str();
    }
    if (event.kind == TraceKind::tool_step) {
        stream_ << (event.failed ? " failed" : " ok");
    }
    if (event.kind == TraceKind::approval_resolved) {
        stream_ << (event.approved ? " approved" : " denied");
    }
    if (event.clock_valid) {
        stream_ << " t=" << event.now_ms << "ms";
    }
    if (event.detail != nullptr) {
        stream_ << " detail=\"" << event.detail << '"';
    }
    stream_ << '\n';
}

bool StreamOutput::publish(const AgentResponse& response) noexcept {
    const char* label = response.kind == ResponseKind::approval_request ? "approval"
                        : response.kind == ResponseKind::retry_notice    ? "retry"
                        : response.is_error                              ? "error"
                                                                         : "agent";
    stream_ << label << "[task:" << response.task_id
            << ",event:" << response.event_id << "]: " << response.text.c_str() << '\n';
    return stream_.good();
}

}  // namespace agent::linux_port
