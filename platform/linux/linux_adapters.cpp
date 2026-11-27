#include "linux_adapters.hpp"

#include <ostream>

namespace agent::linux_port {
namespace {

RequestId next_id(RequestId current) noexcept {
    ++current;
    return current == 0 ? 1 : current;
}

bool append_entry(MemoryText& destination, const MemoryEntry& entry) noexcept {
    MemoryText line;
    const char* role = entry.role == MemoryRole::user ? "user" : "agent";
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

bool LinuxAgentStore::list_snapshots(TaskSnapshotList& snapshots) noexcept {
    snapshots = TaskSnapshotList{};
    for (const TaskData& task : tasks_) {
        if (task.occupied) {
            if (snapshots.count == snapshots.items.size()) {
                return false;
            }
            snapshots.items[snapshots.count++] = task.snapshot;
        }
    }
    return true;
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
    if (active_) {
        return false;
    }
    request_ = request;
    id_ = next_id(id_);
    id = id_;
    active_ = true;
    polls_remaining_ = 1;
    return true;
}

PollStatus StubTaskRouter::poll(RequestId id, TaskRouteDecision& decision) noexcept {
    if (!active_ || id != id_) {
        return PollStatus::failed;
    }
    if (polls_remaining_ > 0) {
        --polls_remaining_;
        return PollStatus::pending;
    }

    decision = TaskRouteDecision{};
    decision.search_archive = request_.event.search_archive;
    decision.archive_query = request_.event.archive_query.empty()
                                 ? request_.event.text
                                 : request_.event.archive_query;
    switch (request_.event.task_route_hint) {
        case TaskRouteHint::new_task:
            decision.action = TaskRouteAction::new_task;
            break;
        case TaskRouteHint::resume_task:
            decision.action = TaskRouteAction::resume_task;
            decision.task_id = request_.event.requested_task_id;
            break;
        case TaskRouteHint::automatic:
            decision.action = request_.has_active_task
                                  ? TaskRouteAction::continue_active
                                  : TaskRouteAction::new_task;
            break;
    }
    if (decision.action == TaskRouteAction::new_task) {
        const std::size_t title_size =
            request_.event.text.size() < decision.new_task_title.capacity()
                ? request_.event.text.size()
                : decision.new_task_title.capacity();
        decision.new_task_title.assign(request_.event.text.c_str(), title_size);
    }
    active_ = false;
    return PollStatus::ready;
}

bool ApproxTokenCounter::count(const TaskSnapshot& task,
                               const AgentEvent& event,
                               const MemoryContext& memory,
                               std::uint32_t& tokens) noexcept {
    const std::size_t bytes = task.title.size() + event.text.size() +
                              memory.summary.size() + memory.recent.size() +
                              memory.protected_facts.size() + memory.archive.size();
    tokens = static_cast<std::uint32_t>((bytes + 3U) / 4U);
    return true;
}

bool BoundedExtractiveCompressor::submit(
    const ContextCompressionRequest& request,
    RequestId& id) noexcept {
    if (active_) {
        return false;
    }
    request_ = request;
    id_ = next_id(id_);
    id = id_;
    active_ = true;
    polls_remaining_ = 1;
    last_target_tokens_ = request.target_tokens;
    ++submission_count_;
    return true;
}

PollStatus BoundedExtractiveCompressor::poll(
    RequestId id,
    ContextCompressionResult& result) noexcept {
    if (!active_ || id != id_) {
        return PollStatus::failed;
    }
    if (polls_remaining_ > 0) {
        --polls_remaining_;
        return PollStatus::pending;
    }

    result = ContextCompressionResult{};
    const std::uint64_t target_bytes =
        static_cast<std::uint64_t>(request_.target_tokens) * 4U;
    const std::uint64_t fixed_bytes =
        request_.event.text.size() + request_.task.title.size() +
        request_.memory.protected_facts.size() + request_.memory.archive.size();
    const std::size_t variable_budget = fixed_bytes < target_bytes
        ? static_cast<std::size_t>(target_bytes - fixed_bytes)
        : 0;
    const std::size_t retained_recent = select_head_lines(
        result.recent,
        request_.memory.recent.c_str(),
        request_.memory.recent.size(),
        variable_budget);
    const std::size_t summary_budget =
        variable_budget > retained_recent ? variable_budget - retained_recent : 0;
    select_head_lines(result.summary,
                      request_.memory.summary.c_str(),
                      request_.memory.summary.size(),
                      summary_budget);

    if (result.summary.empty() && !result.recent.empty() &&
        result.recent.size() <= result.summary.capacity()) {
        result.summary.assign(result.recent.c_str(), result.recent.size());
        result.recent.clear();
    }
    active_ = false;
    return PollStatus::ready;
}

bool StubInferenceEngine::submit(const InferenceRequest& request,
                                 RequestId& id) noexcept {
    if (active_) {
        return false;
    }
    request_ = request;
    id_ = next_id(id_);
    id = id_;
    active_ = true;
    polls_remaining_ = 1;
    return true;
}

PollStatus StubInferenceEngine::poll(RequestId id,
                                     AgentDecision& decision) noexcept {
    if (!active_ || id != id_) {
        return PollStatus::failed;
    }
    if (polls_remaining_ > 0) {
        --polls_remaining_;
        return PollStatus::pending;
    }

    decision = AgentDecision{};
    const Text& input = request_.event.text;
    if (input.starts_with("tool:")) {
        decision.kind = DecisionKind::call_tool;
        if (!decision.tool_name.assign("echo") ||
            !decision.tool_args.assign(input.c_str() + 5, input.size() - 5)) {
            active_ = false;
            return PollStatus::failed;
        }
    } else if (input.starts_with("remote:")) {
        decision.kind = DecisionKind::delegate_remote;
    } else {
        decision.kind = DecisionKind::reply;
        if (!decision.text.append("Linux demo: ") ||
            !decision.text.append(input.c_str(), input.size())) {
            active_ = false;
            return PollStatus::failed;
        }
    }
    active_ = false;
    return PollStatus::ready;
}

bool LoopbackNetworkClient::submit(const RemoteRequest& request,
                                   RequestId& id) noexcept {
    if (active_) {
        return false;
    }
    request_ = request;
    id_ = next_id(id_);
    id = id_;
    active_ = true;
    polls_remaining_ = 1;
    return true;
}

PollStatus LoopbackNetworkClient::poll(RequestId id, Text& response) noexcept {
    if (!active_ || id != id_) {
        return PollStatus::failed;
    }
    if (polls_remaining_ > 0) {
        --polls_remaining_;
        return PollStatus::pending;
    }
    response.clear();
    if (!response.append("Linux remote stub: ") ||
        !response.append(request_.event.text.c_str(), request_.event.text.size())) {
        active_ = false;
        return PollStatus::failed;
    }
    active_ = false;
    return PollStatus::ready;
}

bool DemoToolExecutor::submit(const ToolRequest& request, RequestId& id) noexcept {
    if (active_ ||
        (!request.name.equals("echo") && !request.name.equals("sensor_alert"))) {
        return false;
    }
    request_ = request;
    id_ = next_id(id_);
    id = id_;
    active_ = true;
    polls_remaining_ = 1;
    return true;
}

PollStatus DemoToolExecutor::poll(RequestId id, Text& result) noexcept {
    if (!active_ || id != id_) {
        return PollStatus::failed;
    }
    if (polls_remaining_ > 0) {
        --polls_remaining_;
        return PollStatus::pending;
    }
    result.clear();
    const char* prefix = request_.name.equals("sensor_alert") ? "alert: " : "tool: ";
    if (!result.append(prefix) ||
        !result.append(request_.args.c_str(), request_.args.size())) {
        active_ = false;
        return PollStatus::failed;
    }
    active_ = false;
    return PollStatus::ready;
}

bool StreamOutput::publish(const AgentResponse& response) noexcept {
    stream_ << (response.is_error ? "error" : "agent") << "[task:" << response.task_id
            << ",event:" << response.event_id << "]: " << response.text.c_str() << '\n';
    return stream_.good();
}

}  // namespace agent::linux_port
