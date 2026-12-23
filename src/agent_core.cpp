#include "agent/agent_core.hpp"

#include <cstdint>

namespace agent {
namespace {

constexpr const char* kTaskRouteFailed = "task routing failed";
constexpr const char* kTaskSnapshotFailed = "task snapshot operation failed";
constexpr const char* kMemoryUnavailable = "task memory recall failed";
constexpr const char* kArchiveUnavailable = "archive retrieval failed";
constexpr const char* kArchiveFailed = "archive before compression failed";
constexpr const char* kCompressionUnavailable = "context compressor unavailable";
constexpr const char* kCompressionSubmitFailed = "context compression submission failed";
constexpr const char* kCompressionFailed = "context compression failed";
constexpr const char* kCompressionTargetMissed = "compressed context exceeds target budget";
constexpr const char* kTokenCountFailed = "token counting failed";
constexpr const char* kInvalidContextBudget = "invalid context budget";
constexpr const char* kInferenceUnavailable = "inference backend unavailable";
constexpr const char* kInferenceSubmitFailed = "inference submission failed";
constexpr const char* kInferenceFailed = "inference failed";
constexpr const char* kNetworkUnavailable = "network backend unavailable";
constexpr const char* kNetworkSubmitFailed = "network submission failed";
constexpr const char* kNetworkFailed = "remote request failed";
constexpr const char* kToolUnavailable = "tool executor unavailable";
constexpr const char* kToolSubmitFailed = "tool submission failed";
constexpr const char* kToolFailed = "tool execution failed";
constexpr const char* kNoSensorHandler = "no rule or inference handler for event";
constexpr const char* kMemoryWriteFailed = "task memory write failed";
constexpr const char* kTaskRouteTimedOut = "task routing timed out";
constexpr const char* kCompressionTimedOut = "context compression timed out";
constexpr const char* kInferenceTimedOut = "inference timed out";
constexpr const char* kNetworkTimedOut = "remote request timed out";
constexpr const char* kToolTimedOut = "tool execution timed out";
constexpr const char* kTurnCancelled = "turn cancelled";
constexpr const char* kToolStepLimit = "tool step limit reached";
constexpr const char* kToolResultFailed = "tool failed";
constexpr const char* kToolResultTimedOut = "tool timed out";
constexpr const char* kToolDeniedByPolicy = "tool denied by policy";
constexpr const char* kToolUnknown = "unknown tool";
constexpr const char* kToolUserOnly = "tool not available to the model";
constexpr const char* kToolNotOffered = "tool not offered this turn";
constexpr const char* kToolCatalogFailed = "tool catalog unavailable";
constexpr const char* kFactRemembered = "remembered";
constexpr const char* kFactEmpty = "empty fact";
constexpr const char* kFactNoTask = "no active task";
constexpr const char* kFactWriteFailed = "memory write failed";
constexpr const char* kFactInvalidated = "fact invalidated";
constexpr const char* kFactNotFound = "no matching fact";
constexpr const char* kFactAmbiguous = "several facts match; quote one exactly";
constexpr const char* kFactUnsupported = "fact invalidation unsupported";
constexpr const char* kToolDeniedByUser = "tool denied by user";
constexpr const char* kApprovalTimedOut = "tool approval timed out";
constexpr const char* kApprovalPublishFailed = "approval request could not be published";
constexpr const char* kSubAgentUnavailable = "sub-agent unavailable";
constexpr const char* kSubAgentSubmitFailed = "sub-agent submission failed";
constexpr const char* kSubAgentFailed = "sub-agent failed";
constexpr const char* kSubAgentTimedOut = "sub-agent timed out";
constexpr const char* kSubAgentEmpty = "empty sub-task";
constexpr const char* kRetryNoticeText = "retrying after error";

const char* stage_name(AgentState stage) noexcept {
    switch (stage) {
        case AgentState::waiting_task_route: return "route";
        case AgentState::waiting_compression: return "compression";
        case AgentState::waiting_inference: return "inference";
        case AgentState::waiting_network: return "network";
        case AgentState::waiting_tool: return "tool";
        case AgentState::waiting_sub_agent: return "sub_agent";
        case AgentState::waiting_approval:
        case AgentState::idle:
            break;
    }
    return "unknown";
}

std::uint32_t percent_of(std::uint32_t value, std::uint8_t percent) noexcept {
    return static_cast<std::uint32_t>(
        (static_cast<std::uint64_t>(value) * percent) / 100U);
}

bool append_archive_hit(MemoryText& archive, const ArchiveHit& hit) noexcept {
    MemoryText line;
    const char* role = memory_role_name(hit.role);
    const char* stale = hit.invalidated_at_ms != 0 ? " (no longer valid)" : "";
    char digits[10];
    std::size_t digit_count = 0;
    ArchiveId value = hit.id;
    do {
        digits[digit_count++] = static_cast<char>('0' + (value % 10U));
        value /= 10U;
    } while (value != 0 && digit_count < sizeof(digits));
    if (!line.append("[archive ")) {
        return false;
    }
    while (digit_count > 0) {
        const char digit = digits[--digit_count];
        if (!line.append(&digit, 1)) {
            return false;
        }
    }
    if (!line.append("] ") || !line.append(role) || !line.append(stale) ||
        !line.append(": ") ||
        !line.append(hit.text.c_str(), hit.text.size()) || !line.append("\n")) {
        return false;
    }
    return archive.append(line.c_str(), line.size());
}

// Insert a built-in tool into the model catalog, shadowing an executor entry
// of the same name. False when the catalog is full of other tools.
bool upsert_builtin(ToolCatalog& catalog, const char* name, const char* description,
                    const char* arg_hint) noexcept {
    ToolDescriptor* slot = nullptr;
    for (std::size_t i = 0; i < catalog.count; ++i) {
        if (catalog.items[i].name.equals(name)) {
            slot = &catalog.items[i];
        }
    }
    if (slot == nullptr) {
        if (catalog.count == catalog.items.size()) {
            return false;
        }
        slot = &catalog.items[catalog.count++];
    }
    *slot = ToolDescriptor{};
    return slot->name.assign(name) && slot->description.assign(description) &&
           slot->arg_hint.assign(arg_hint);
}

bool valid_budget(const ContextBudget& budget) noexcept {
    return budget.max_tokens != 0 && budget.trigger_percent != 0 &&
           budget.trigger_percent <= 100 && budget.target_percent != 0 &&
           budget.target_percent < budget.trigger_percent &&
           percent_of(budget.max_tokens, budget.trigger_percent) != 0 &&
           percent_of(budget.max_tokens, budget.target_percent) != 0;
}

}  // namespace

const char* to_string(AgentState state) noexcept {
    switch (state) {
        case AgentState::idle: return "idle";
        case AgentState::waiting_task_route: return "task_route";
        case AgentState::waiting_compression: return "compression";
        case AgentState::waiting_inference: return "inference";
        case AgentState::waiting_network: return "network";
        case AgentState::waiting_tool: return "tool";
        case AgentState::waiting_approval: return "approval";
        case AgentState::waiting_sub_agent: return "sub_agent";
    }
    return "unknown";
}

const char* to_string(TraceKind kind) noexcept {
    switch (kind) {
        case TraceKind::turn_started: return "turn_started";
        case TraceKind::wait_started: return "wait_started";
        case TraceKind::wait_ended: return "wait_ended";
        case TraceKind::tool_step: return "tool_step";
        case TraceKind::approval_requested: return "approval_requested";
        case TraceKind::approval_resolved: return "approval_resolved";
        case TraceKind::turn_finished: return "turn_finished";
        case TraceKind::turn_failed: return "turn_failed";
        case TraceKind::retry_scheduled: return "retry_scheduled";
        case TraceKind::retry_stopped: return "retry_stopped";
        case TraceKind::session_decision: return "session_decision";
    }
    return "unknown";
}

const char* to_string(TraceOutcome outcome) noexcept {
    switch (outcome) {
        case TraceOutcome::none: return "none";
        case TraceOutcome::ready: return "ready";
        case TraceOutcome::failed: return "failed";
        case TraceOutcome::timed_out: return "timed_out";
        case TraceOutcome::cancelled: return "cancelled";
    }
    return "unknown";
}

AgentCore::AgentCore(IEventQueue& events,
                     ITaskSnapshotStore& task_store,
                     ITaskRouter& task_router,
                     ITaskMemory& memory,
                     ITokenCounter& token_counter,
                     IContextCompressor* compressor,
                     IRuleEngine& rules,
                     IAgentOutput& output,
                     IInferenceEngine* inference,
                     INetworkClient* network,
                     ISystemToolExecutor* tools,
                     ContextBudget context_budget,
                     AgentTimeouts timeouts,
                     AgentLimits limits,
                     IToolPolicy* tool_policy,
                     ISubAgentRunner* sub_agents,
                     IRetryAdvisor* retry_advisor,
                     IMemoryCurator* memory_curator,
                     ConsolidationPolicy consolidation,
                     SessionPolicy session_policy) noexcept
    : events_(events),
      task_router_(task_router),
      memory_(memory),
      token_counter_(token_counter),
      compressor_(compressor),
      rules_(rules),
      output_(output),
      inference_(inference),
      network_(network),
      tools_(tools),
      tasks_(task_store),
      context_budget_(context_budget),
      timeouts_(timeouts),
      limits_(limits),
      tool_policy_(tool_policy),
      sub_agents_(sub_agents),
      retry_advisor_(retry_advisor),
      memory_curator_(memory_curator),
      consolidation_(consolidation),
      session_policy_(session_policy) {
    if (limits_.max_tool_steps > kToolStepCapacity) {
        limits_.max_tool_steps = static_cast<std::uint8_t>(kToolStepCapacity);
    }
    // attempts is a uint8_t saturating counter; 255 would never exhaust.
    if (limits_.max_retries > 254) {
        limits_.max_retries = 254;
    }
}

bool AgentCore::restore_task(TaskId id) noexcept {
    return turn_count_ == 0 && tasks_.restore(id);
}

bool AgentCore::restore_active_task() noexcept {
    return turn_count_ == 0 && tasks_.restore_active();
}

bool AgentCore::set_task_sync_scope(TaskId id, SyncScope scope) noexcept {
    return turn_count_ == 0 && tasks_.set_sync_scope(id, scope);
}

bool AgentCore::erase_task(TaskId id) noexcept {
    return turn_count_ == 0 && id != 0 && memory_.erase_task(id) && tasks_.erase(id);
}

std::size_t AgentCore::allocate_turn() noexcept {
    for (std::size_t i = 0; i < turns_.size(); ++i) {
        if (!turns_[i].in_use) {
            const std::size_t index = i;
            turns_[index] = Turn{};
            turns_[index].in_use = true;
            ++turn_count_;
            return index;
        }
    }
    return turns_.size();
}

void AgentCore::release_turn(std::size_t index) noexcept {
    if (turns_[index].in_use) {
        if (turns_[index].task_id != 0) {
            tasks_.unregister_live_task(turns_[index].task_id);
        }
        turns_[index] = Turn{};
        --turn_count_;
    }
}

AgentState AgentCore::state() const noexcept {
    for (const Turn& turn : turns_) {
        if (turn.in_use) {
            return turn.state;
        }
    }
    return AgentState::idle;
}

const ToolRequest* AgentCore::pending_approval() const noexcept {
    for (const Turn& turn : turns_) {
        if (turn.in_use && turn.state == AgentState::waiting_approval) {
            return &turn.pending_tool;
        }
    }
    return nullptr;
}

TickResult AgentCore::tick() noexcept {
    clock_valid_ = false;
    const bool consolidation_progress = poll_consolidation();
    const TickResult turns = advance_all();
    if (turns == TickResult::idle && consolidation_progress) {
        return TickResult::progress;
    }
    return turns;
}

TickResult AgentCore::tick(std::uint32_t now_ms) noexcept {
    now_ms_ = now_ms;
    clock_valid_ = true;
    // Idle-time user memory consolidation runs beside the turn loop.
    const bool consolidation_progress = poll_consolidation();
    const TickResult turns = advance_all();
    if (turns == TickResult::idle && consolidation_progress) {
        return TickResult::progress;
    }
    return turns;
}

bool AgentCore::poll_consolidation() noexcept {
    if (!consolidation_active_) {
        return false;
    }
    if (memory_curator_ == nullptr) {
        consolidation_active_ = false;
        return false;
    }
    MemoryConsolidationResult result;
    const PollStatus status = memory_curator_->poll(consolidation_id_, result);
    if (status == PollStatus::pending) {
        if (!clock_valid_) {
            return false;
        }
        if (!consolidation_wait_valid_) {
            consolidation_wait_valid_ = true;
            consolidation_wait_started_ms_ = now_ms_;
            return false;
        }
        if (timeouts_.wait_timeout_ms != 0 &&
            now_ms_ - consolidation_wait_started_ms_ >= timeouts_.wait_timeout_ms) {
            memory_curator_->cancel(consolidation_id_);
            consolidation_active_ = false;
            consolidation_wait_valid_ = false;
        }
        return false;
    }
    consolidation_active_ = false;
    consolidation_wait_valid_ = false;
    return status == PollStatus::ready && finish_consolidation(result);
}

TickResult AgentCore::advance_all() noexcept {
    // Aggregate one pass over all turns: report error if any turn failed,
    // otherwise progress if anything advanced, otherwise waiting while a
    // backend is pending, and idle only when there is nothing left to do.
    bool progressed = false;
    bool any_waiting = false;
    bool any_error = false;

    // Advance turns that are already in flight first, then admit new events.
    // Keeping the two phases separate preserves "submit and poll happen on
    // different ticks": a turn started this tick is not polled until the next.
    for (std::size_t i = 0; i < turns_.size(); ++i) {
        if (!turns_[i].in_use) {
            continue;
        }
        const TickResult result = step_turn(i);
        if (result == TickResult::progress) {
            progressed = true;
        } else if (result == TickResult::waiting) {
            any_waiting = true;
        } else if (result == TickResult::error) {
            any_error = true;
        }
    }

    for (std::size_t i = 0; i < turns_.size(); ++i) {
        if (turns_[i].in_use) {
            continue;
        }
        const TickResult started = start_next_event();
        if (started == TickResult::progress) {
            progressed = true;
            continue;
        }
        if (started == TickResult::error) {
            any_error = true;
            continue;
        }
        break;  // no event available right now
    }

    if (any_error) {
        idle_since_valid_ = false;
        return TickResult::error;
    }
    if (progressed) {
        // Any activity resets the idle clock: consolidation only measures
        // quiet time after the last work, never stale idle time from before.
        idle_since_valid_ = false;
        return TickResult::progress;
    }
    if (any_waiting || consolidation_active_) {
        idle_since_valid_ = false;
        return TickResult::waiting;
    }
    // Idle: arm the idle clock and start a consolidation once it has been
    // quiet long enough (and the interval since the previous run allows).
    if (clock_valid_) {
        if (!idle_since_valid_) {
            idle_since_ms_ = now_ms_;
            idle_since_valid_ = true;
        }
        if (consolidation_.idle_delay_ms != 0 && memory_curator_ != nullptr &&
            !consolidation_active_ && turn_count_ == 0 &&
            now_ms_ - idle_since_ms_ >= consolidation_.idle_delay_ms &&
            (!consolidation_last_valid_ ||
             now_ms_ - consolidation_last_start_ms_ >= consolidation_.min_interval_ms)) {
            if (start_consolidation()) {
                idle_since_valid_ = false;
                return TickResult::progress;
            }
        }
    } else {
        idle_since_valid_ = false;
    }
    return TickResult::idle;
}

bool AgentCore::cancel_turn() noexcept {
    if (turn_count_ == 0) {
        return false;
    }
    for (std::size_t i = 0; i < turns_.size(); ++i) {
        Turn& turn = turns_[i];
        if (!turn.in_use) {
            continue;
        }
        if (turn.state == AgentState::waiting_approval) {
            trace(i, TraceKind::approval_resolved, TraceOutcome::cancelled, kTurnCancelled,
                  &turn.pending_tool.name, false);
        } else {
            trace(i, TraceKind::wait_ended, TraceOutcome::cancelled);
        }
        cancel_backend(turn);
        fail(i, kTurnCancelled);
    }
    return true;
}

TickResult AgentCore::enter_wait(std::size_t index, AgentState state) noexcept {
    Turn& turn = turns_[index];
    turn.state = state;
    turn.wait_started_ms = now_ms_;
    turn.wait_started_valid = clock_valid_;
    turn.retry_waiting = false;
    turn.retry_wait_valid = false;
    if (state != AgentState::waiting_approval) {
        trace(index, TraceKind::wait_started);
    }
    return TickResult::progress;
}

RequestId AgentCore::current_request_id(const Turn& turn) const noexcept {
    switch (turn.state) {
        case AgentState::waiting_task_route:
            return turn.route_id;
        case AgentState::waiting_compression:
            return turn.compression_id;
        case AgentState::waiting_inference:
        case AgentState::waiting_network:
        case AgentState::waiting_tool:
            return turn.request_id;
        case AgentState::waiting_sub_agent:
            return turn.sub_agent_id;
        case AgentState::waiting_approval:
        case AgentState::idle:
            break;
    }
    return 0;
}

void AgentCore::trace(std::size_t index, TraceKind kind, TraceOutcome outcome,
                      const char* detail, const ToolName* tool, bool failed,
                      bool approved) noexcept {
    if (tracer_ == nullptr) {
        return;
    }
    const Turn& turn = turns_[index];
    TraceEvent event;
    event.kind = kind;
    event.state = turn.state;
    event.outcome = outcome;
    event.event_id = turn.event.id;
    event.task_id = turn.task_id;
    event.request_id = current_request_id(turn);
    event.now_ms = now_ms_;
    event.clock_valid = clock_valid_;
    event.failed = kind == TraceKind::tool_step && failed;
    event.approved = kind == TraceKind::approval_resolved && approved;
    event.tool = tool;
    event.detail = detail;
    tracer_->on_trace(event);
}

bool AgentCore::wait_expired(Turn& turn, std::uint32_t limit_ms) noexcept {
    if (!clock_valid_ || limit_ms == 0) {
        return false;
    }
    if (!turn.wait_started_valid) {
        // The wait began under the clockless tick(); start timing it now.
        turn.wait_started_ms = now_ms_;
        turn.wait_started_valid = true;
        return false;
    }
    const std::uint32_t elapsed = now_ms_ - turn.wait_started_ms;
    return elapsed >= limit_ms;
}

TickResult AgentCore::on_pending(std::size_t index, const char* timeout_message) noexcept {
    Turn& turn = turns_[index];
    if (!wait_expired(turn, timeouts_.wait_timeout_ms)) {
        return TickResult::waiting;
    }
    trace(index, TraceKind::wait_ended, TraceOutcome::timed_out);
    const AgentState stage = turn.state;
    cancel_backend(turn);
    return handle_failure(index, timeout_message, true, stage);
}

void AgentCore::reset_retry_stage(Turn& turn) noexcept {
    turn.attempts = 0;
    turn.exhausted = false;
    turn.retry_waiting = false;
    turn.retry_wait_valid = false;
    turn.retry_start_ms = 0;
    turn.retry_delay_ms = 0;
}

void AgentCore::notify_retry(AgentResponse& notice, const char* message) noexcept {
    if (!notice.text.assign(kRetryNoticeText) || !notice.text.append(": ") ||
        !notice.text.append(message)) {
        notice.text.assign(kRetryNoticeText);
    }
    output_.publish(notice);
}

TickResult AgentCore::schedule_retry(std::size_t index, const char* message,
                                     AgentState resume_state) noexcept {
    Turn& turn = turns_[index];
    turn.state = resume_state;
    trace(index, TraceKind::retry_scheduled, TraceOutcome::failed, message);
    // Tell the user an error happened and the agent is retrying it.
    AgentResponse notice;
    notice.event_id = turn.event.id;
    notice.task_id = turn.task_id;
    notice.kind = ResponseKind::retry_notice;
    notify_retry(notice, message);
    turn.failed_stage = resume_state;
    if (limits_.retry_backoff_ms != 0) {
        std::uint64_t delay = limits_.retry_backoff_ms;
        for (std::uint8_t i = 1; i < turn.attempts && i < 32; ++i) {
            if (delay > 0xFFFFFFFFULL / 2) {
                delay = 0xFFFFFFFFULL;
                break;
            }
            delay *= 2;
        }
        if (limits_.retry_backoff_max_ms != 0 && delay > limits_.retry_backoff_max_ms) {
            delay = limits_.retry_backoff_max_ms;
        }
        // The delay is a uint32_t; never let a huge backoff wrap to a tiny one.
        if (delay > 0xFFFFFFFFULL) {
            delay = 0xFFFFFFFFULL;
        }
        turn.retry_delay_ms = static_cast<std::uint32_t>(delay);
        turn.retry_start_ms = now_ms_;
        turn.retry_wait_valid = clock_valid_;
        turn.retry_waiting = true;
        return TickResult::progress;
    }
    turn.retry_waiting = false;
    return resume_after_retry(index, resume_state);
}

TickResult AgentCore::handle_failure(std::size_t index, const char* message, bool retryable,
                                     AgentState resume_state, bool tool_step) noexcept {
    Turn& turn = turns_[index];
    // Keep the stable error text the core owns and append the engine's
    // diagnostic after ": " when one is available; the message stays the
    // same for retry notices, the advisor and the final response.
    Text composed;
    if (inference_ != nullptr && !tool_step &&
        resume_state == AgentState::waiting_inference &&
        (message == kInferenceFailed || message == kInferenceSubmitFailed)) {
        const char* detail = inference_->failure_detail();
        if (detail != nullptr && detail[0] != '\0' && composed.assign(message) &&
            composed.append(": ") && composed.append(detail)) {
            message = composed.c_str();
        }
    }
    const auto stop = [&](const char* text) {
        reset_retry_stage(turn);
        if (tool_step) {
            Text failed;
            failed.assign(text != nullptr ? text : message);
            return on_tool_result(index, PollStatus::failed, failed);
        }
        return fail(index, text != nullptr ? text : message);
    };
    if (!retryable || limits_.max_retries == 0) {
        return stop(nullptr);
    }
    if (turn.attempts < 255) {
        ++turn.attempts;
    }
    if (turn.attempts <= limits_.max_retries) {
        return schedule_retry(index, message, resume_state);
    }
    // The automatic retry budget is exhausted: let the advisor decide.
    if (!turn.exhausted) {
        turn.exhausted = true;
        const char* guidance_text = nullptr;
        if (retry_advisor_ != nullptr && turn.extra_rounds < limits_.max_advisor_rounds) {
            RetryContext context;
            context.event_id = turn.event.id;
            context.task_id = turn.task_id;
            context.stage = stage_name(resume_state);
            context.error = message;
            context.attempts = turn.attempts;
            context.max_auto_retries = limits_.max_retries;
            context.extra_rounds_used = turn.extra_rounds;
            Text guidance;
            const RetryAction action = retry_advisor_->advise(context, guidance);
            if (action == RetryAction::retry) {
                ++turn.extra_rounds;
                turn.attempts = 0;
                turn.exhausted = false;
                return schedule_retry(index, message, resume_state);
            }
            if (!guidance.empty()) {
                guidance_text = guidance.c_str();
            }
        }
        trace(index, TraceKind::retry_stopped, TraceOutcome::failed,
              guidance_text != nullptr ? guidance_text : message);
        return stop(guidance_text);
    }
    return stop(nullptr);
}

TickResult AgentCore::resume_after_retry(std::size_t index, AgentState stage) noexcept {
    switch (stage) {
        case AgentState::waiting_task_route:
            return begin_route(index);
        case AgentState::waiting_compression:
            return begin_compression(index);
        case AgentState::waiting_inference:
            return submit_inference(index);
        case AgentState::waiting_network:
            return submit_remote(index);
        case AgentState::waiting_tool:
            return submit_tool(index);
        case AgentState::waiting_sub_agent:
            return submit_sub_agent(index);
        case AgentState::waiting_approval:
        case AgentState::idle:
            break;
    }
    return fail(index, "cannot resume failed stage");
}

void AgentCore::cancel_backend(Turn& turn) noexcept {
    switch (turn.state) {
        case AgentState::waiting_task_route:
            task_router_.cancel(turn.route_id);
            break;
        case AgentState::waiting_compression:
            if (compressor_ != nullptr) {
                compressor_->cancel(turn.compression_id);
            }
            break;
        case AgentState::waiting_inference:
            if (inference_ != nullptr) {
                inference_->cancel(turn.request_id);
            }
            break;
        case AgentState::waiting_network:
            if (network_ != nullptr) {
                network_->cancel(turn.request_id);
            }
            break;
        case AgentState::waiting_tool:
            if (tools_ != nullptr) {
                tools_->cancel(turn.request_id);
            }
            break;
        case AgentState::waiting_sub_agent:
            if (sub_agents_ != nullptr) {
                sub_agents_->cancel(turn.sub_agent_id);
            }
            break;
        case AgentState::waiting_approval:
        case AgentState::idle:
            break;
    }
}

TickResult AgentCore::step_turn(std::size_t index) noexcept {
    Turn& turn = turns_[index];
    if (turn.retry_waiting && turn.state != AgentState::idle) {
        bool ready = false;
        if (!clock_valid_) {
            ready = true;  // clockless tick(): retry on the next tick
        } else if (!turn.retry_wait_valid) {
            turn.retry_wait_valid = true;
            turn.retry_start_ms = now_ms_;
        } else {
            ready = now_ms_ - turn.retry_start_ms >= turn.retry_delay_ms;
        }
        if (!ready) {
            return TickResult::waiting;
        }
        turn.retry_waiting = false;
        turn.retry_wait_valid = false;
        return resume_after_retry(index, turn.failed_stage);
    }
    switch (turn.state) {
        case AgentState::waiting_task_route: {
            TaskRouteDecision decision;
            const PollStatus status = task_router_.poll(turn.route_id, decision);
            if (status == PollStatus::pending) {
                return on_pending(index, kTaskRouteTimedOut);
            }
            trace(index, TraceKind::wait_ended,
                  status == PollStatus::ready ? TraceOutcome::ready : TraceOutcome::failed);
            if (status == PollStatus::failed) {
                return handle_failure(index, kTaskRouteFailed, true,
                                      AgentState::waiting_task_route);
            }
            turn.state = AgentState::idle;
            return apply_task_route(index, decision);
        }

        case AgentState::waiting_compression: {
            ContextCompressionResult result;
            const PollStatus status = compressor_->poll(turn.compression_id, result);
            if (status == PollStatus::pending) {
                return on_pending(index, kCompressionTimedOut);
            }
            trace(index, TraceKind::wait_ended,
                  status == PollStatus::ready ? TraceOutcome::ready : TraceOutcome::failed);
            if (status == PollStatus::failed) {
                return handle_failure(index, kCompressionFailed, true,
                                      AgentState::waiting_compression);
            }

            MemoryContext compressed = turn.memory;
            compressed.summary = result.summary;
            compressed.recent = result.recent;

            std::uint32_t tokens = 0;
            if (!token_counter_.count(turn.task_snapshot, turn.event,
                                      compressed, tokens)) {
                return fail(index, kTokenCountFailed);
            }
            const std::uint32_t target =
                percent_of(context_budget_.max_tokens, context_budget_.target_percent);
            if (tokens > target) {
                return handle_failure(index, kCompressionTargetMissed, true,
                                      AgentState::waiting_compression);
            }
            if (!memory_.apply_compression(turn.task_id, compressed.recent) ||
                !tasks_.update_summary(turn.task_id, compressed.summary)) {
                return fail(index, kMemoryWriteFailed);
            }
            reset_retry_stage(turn);
            turn.memory = compressed;
            turn.task_snapshot.summary = compressed.summary;
            turn.state = AgentState::idle;
            return submit_inference(index);
        }

        case AgentState::waiting_inference: {
            AgentDecision decision;
            const PollStatus status = inference_->poll(turn.request_id, decision);
            if (status == PollStatus::pending) {
                return on_pending(index, kInferenceTimedOut);
            }
            trace(index, TraceKind::wait_ended,
                  status == PollStatus::ready ? TraceOutcome::ready : TraceOutcome::failed);
            if (status == PollStatus::failed) {
                return handle_failure(index, kInferenceFailed, true,
                                      AgentState::waiting_inference);
            }
            reset_retry_stage(turn);
            turn.state = AgentState::idle;
            turn.tool_from_model = true;
            return dispatch(index, decision);
        }

        case AgentState::waiting_approval: {
            if (!wait_expired(turn, timeouts_.approval_timeout_ms)) {
                return TickResult::waiting;
            }
            trace(index, TraceKind::approval_resolved, TraceOutcome::timed_out,
                  kApprovalTimedOut, &turn.pending_tool.name);
            turn.state = AgentState::idle;
            return reject_tool(index, kApprovalTimedOut);
        }

        case AgentState::waiting_network: {
            Text response;
            const PollStatus status = network_->poll(turn.request_id, response);
            if (status == PollStatus::pending) {
                return on_pending(index, kNetworkTimedOut);
            }
            trace(index, TraceKind::wait_ended,
                  status == PollStatus::ready ? TraceOutcome::ready : TraceOutcome::failed);
            if (status == PollStatus::failed) {
                return handle_failure(index, kNetworkFailed, true,
                                      AgentState::waiting_network);
            }
            reset_retry_stage(turn);
            turn.state = AgentState::idle;
            return finish(index, response, false);
        }

        case AgentState::waiting_tool: {
            Text result;
            PollStatus status = tools_->poll(turn.request_id, result);
            if (status == PollStatus::pending) {
                if (!turn.tool_from_model) {
                    return on_pending(index, kToolTimedOut);
                }
                if (!wait_expired(turn, timeouts_.wait_timeout_ms)) {
                    return TickResult::waiting;
                }
                // The model gets an explicit failed result and may try something else.
                trace(index, TraceKind::wait_ended, TraceOutcome::timed_out);
                tools_->cancel(turn.request_id);
                result.assign(kToolResultTimedOut);
                status = PollStatus::failed;
            } else {
                trace(index, TraceKind::wait_ended,
                      status == PollStatus::ready ? TraceOutcome::ready
                                                  : TraceOutcome::failed);
                if (status == PollStatus::failed) {
                    result.assign(kToolResultFailed);
                }
            }
            return on_tool_result(index, status, result);
        }

        case AgentState::waiting_sub_agent: {
            Text result;
            PollStatus status = sub_agents_->poll(turn.sub_agent_id, result);
            const char* failure = nullptr;
            if (status == PollStatus::pending) {
                if (!wait_expired(turn, timeouts_.wait_timeout_ms)) {
                    return TickResult::waiting;
                }
                trace(index, TraceKind::wait_ended, TraceOutcome::timed_out);
                sub_agents_->cancel(turn.sub_agent_id);
                status = PollStatus::failed;
                failure = kSubAgentTimedOut;
            } else {
                trace(index, TraceKind::wait_ended,
                      status == PollStatus::ready ? TraceOutcome::ready
                                                  : TraceOutcome::failed);
                if (status == PollStatus::failed) {
                    failure = kSubAgentFailed;
                }
            }
            if (failure == nullptr) {
                reset_retry_stage(turn);
                return on_tool_result(index, PollStatus::ready, result);
            }
            return handle_failure(index, failure, true, AgentState::waiting_sub_agent, true);
        }

        case AgentState::idle:
        default:
            return TickResult::idle;
    }
}

TickResult AgentCore::on_tool_result(std::size_t index, PollStatus status,
                                     const Text& result) noexcept {
    Turn& turn = turns_[index];
    turn.state = AgentState::idle;
    if (status == PollStatus::ready) {
        reset_retry_stage(turn);
    }
    if (!turn.tool_from_model) {
        if (status != PollStatus::ready) {
            return handle_failure(index, kToolFailed, true, AgentState::waiting_tool);
        }
        return finish(index, result, false);
    }
    ToolStep& step = turn.steps.items[turn.steps.count];
    step.failed = status != PollStatus::ready;
    step.result = result;
    ++turn.steps.count;
    trace(index, TraceKind::tool_step, TraceOutcome::none,
          step.failed ? step.result.c_str() : nullptr, &step.name, step.failed);
    return submit_inference(index);
}

TickResult AgentCore::start_next_event() noexcept {
    const std::size_t index = allocate_turn();
    if (index == turns_.size()) {
        return TickResult::idle;
    }
    Turn& turn = turns_[index];
    if (!events_.try_pop(turn.event)) {
        release_turn(index);
        return TickResult::idle;
    }
    trace(index, TraceKind::turn_started);

    turn.memory = MemoryContext{};
    turn.steps = ToolSteps{};
    turn.search_archive = turn.event.search_archive;

    // Rules run synchronously and need no task binding, so they never occupy a
    // backend slot.
    AgentDecision rule_decision;
    if (rules_.evaluate(turn.event, rule_decision)) {
        turn.tool_from_model = false;
        return dispatch(index, rule_decision);
    }

    if (turn.event.kind != EventKind::user_text) {
        return fail(index, kNoSensorHandler);
    }
    return begin_route(index);
}

TickResult AgentCore::begin_route(std::size_t index) noexcept {
    Turn& turn = turns_[index];
    // Implicit session management: a long silence ends the active session
    // automatically; the user perceives one continuous conversation because
    // durable user facts still carry across.
    if (session_policy_.new_session_gap_ms != 0 &&
        turn.event.task_route_hint == TaskRouteHint::automatic &&
        turn.event.requested_task_id == 0 && tasks_.has_active_task()) {
        const TaskSnapshot& active = tasks_.active_task();
        if (turn.event.timestamp_ms > active.updated_at_ms &&
            turn.event.timestamp_ms - active.updated_at_ms >=
                session_policy_.new_session_gap_ms) {
            trace(index, TraceKind::session_decision, TraceOutcome::none, "new");
            TaskRouteDecision decision;
            decision.action = TaskRouteAction::new_task;
            decision.new_task_title.assign_prefix(turn.event.text.c_str(),
                                                  turn.event.text.size());
            return apply_task_route(index, decision);
        }
    }
    TaskRouteRequest request;
    if (!tasks_.build_route_request(turn.event, request)) {
        return fail(index, kTaskSnapshotFailed);
    }
    if (!task_router_.submit(request, turn.route_id)) {
        return handle_failure(index, kTaskRouteFailed, true, AgentState::waiting_task_route);
    }
    return enter_wait(index, AgentState::waiting_task_route);
}

TickResult AgentCore::apply_task_route(std::size_t index,
                                       const TaskRouteDecision& decision) noexcept {
    Turn& turn = turns_[index];
    if (decision.action == TaskRouteAction::clarify) {
        if (decision.clarification.empty()) {
            return fail(index, "task router omitted clarification prompt");
        }
        reset_retry_stage(turn);
        AgentResponse response;
        response.event_id = turn.event.id;
        response.task_id = turn.task_id;
        response.text = decision.clarification;
        // A clarify turn completes without binding a task. Release the slot
        // first so a publish failure does not try to publish twice.
        const bool published = output_.publish(response);
        trace(index, TraceKind::turn_finished);
        release_turn(index);
        return published ? TickResult::progress : TickResult::error;
    }

    // A task switch must not suspend tasks that still have a live turn: every
    // bound turn is registered with the stack for its lifetime.
    TaskId bound = 0;
    if (!tasks_.apply_route(decision, turn.event, nullptr, 0, bound)) {
        return handle_failure(index, kTaskSnapshotFailed, true, AgentState::waiting_task_route);
    }
    reset_retry_stage(turn);
    if (bound != 0 && !tasks_.register_live_task(bound)) {
        return fail(index, kTaskSnapshotFailed);
    }
    turn.task_id = bound;
    if (session_policy_.compact_after_turns != 0 && compressor_ != nullptr &&
        (decision.action == TaskRouteAction::continue_active ||
         decision.action == TaskRouteAction::new_task)) {
        TaskSnapshot bound_task;
        if (tasks_.load(bound, bound_task) && bound_task.turn_count > 0 &&
            bound_task.turn_count % session_policy_.compact_after_turns == 0) {
            turn.force_compact = true;
            trace(index, TraceKind::session_decision, TraceOutcome::none, "compact");
        }
    }
    turn.search_archive = decision.search_archive || turn.event.search_archive;
    turn.archive_query = decision.archive_query.empty()
                             ? turn.event.archive_query
                             : decision.archive_query;
    if (turn.archive_query.empty()) {
        turn.archive_query = turn.event.text;
    }
    return prepare_task_context(index);
}

TickResult AgentCore::prepare_task_context(std::size_t index) noexcept {
    Turn& turn = turns_[index];
    if (!tasks_.load(turn.task_id, turn.task_snapshot)) {
        return fail(index, kTaskSnapshotFailed);
    }
    turn.memory = MemoryContext{};
    if (!memory_.recall(turn.task_id, turn.event.text, turn.memory)) {
        return fail(index, kMemoryUnavailable);
    }
    turn.memory.summary = turn.task_snapshot.summary;
    // Cross-session user memory: durable facts about the user, independent of
    // this task. A store that does not support it reports empty.
    if (!memory_.recall_user_facts(turn.memory.user_facts,
                                   turn.memory.user_facts_truncated)) {
        return fail(index, kMemoryUnavailable);
    }

    if (turn.search_archive) {
        ArchiveResults results;
        if (!memory_.search_archive(turn.task_id, turn.archive_query, results)) {
            return fail(index, kArchiveUnavailable);
        }
        for (std::size_t i = 0; i < results.count && i < results.items.size(); ++i) {
            if (!append_archive_hit(turn.memory.archive, results.items[i])) {
                return fail(index, kArchiveUnavailable);
            }
        }
        if (results.count > results.items.size()) {
            return fail(index, kArchiveUnavailable);
        }
    }

    if (!valid_budget(context_budget_)) {
        return fail(index, kInvalidContextBudget);
    }
    std::uint32_t tokens = 0;
    if (!token_counter_.count(turn.task_snapshot, turn.event, turn.memory, tokens)) {
        return fail(index, kTokenCountFailed);
    }
    const std::uint32_t trigger =
        percent_of(context_budget_.max_tokens, context_budget_.trigger_percent);
    if (tokens >= trigger) {
        return begin_compression(index);
    }
    if (turn.force_compact) {
        turn.force_compact = false;
        return begin_compression(index);
    }
    return submit_inference(index);
}

TickResult AgentCore::begin_compression(std::size_t index) noexcept {
    Turn& turn = turns_[index];
    if (compressor_ == nullptr) {
        return fail(index, kCompressionUnavailable);
    }
    if (!memory_.archive_before_compression(turn.task_id)) {
        return handle_failure(index, kArchiveFailed, true, AgentState::waiting_compression);
    }
    // Re-read the task so a concurrent turn on the same task sees the latest
    // summary rather than a stale snapshot. Kept on the turn because the
    // completed result is re-counted against it before it is applied.
    if (!tasks_.load(turn.task_id, turn.task_snapshot)) {
        return fail(index, kTaskSnapshotFailed);
    }
    // The request is built on the stack: backends copy request data before
    // submit returns, so the turn does not need to retain it.
    ContextCompressionRequest request;
    request.task = turn.task_snapshot;
    request.event = turn.event;
    request.memory = turn.memory;
    request.target_tokens =
        percent_of(context_budget_.max_tokens, context_budget_.target_percent);
    if (!compressor_->submit(request, turn.compression_id)) {
        return handle_failure(index, kCompressionSubmitFailed, true,
                              AgentState::waiting_compression);
    }
    return enter_wait(index, AgentState::waiting_compression);
}

TickResult AgentCore::submit_inference(std::size_t index) noexcept {
    Turn& turn = turns_[index];
    if (inference_ == nullptr) {
        return fail(index, kInferenceUnavailable);
    }
    if (turn.steps.count == 0 && !choose_offered_tools(turn)) {
        return fail(index, kToolCatalogFailed);
    }
    // Built on the stack: the engine copies what it needs before submit
    // returns, so keeping a second copy on every turn slot only wastes RAM.
    // The task snapshot was loaded once in prepare_task_context (and refreshed
    // by compression), so the tool loop does not re-query the store each round.
    InferenceRequest request;
    request.task = turn.task_snapshot;
    request.task_id = turn.task_id;
    request.event = turn.event;
    request.memory = turn.memory;
    request.steps = turn.steps;
    request.tools = turn.offered;
    if (!inference_->submit(request, turn.request_id)) {
        return handle_failure(index, kInferenceSubmitFailed, true,
                              AgentState::waiting_inference);
    }
    return enter_wait(index, AgentState::waiting_inference);
}

TickResult AgentCore::dispatch(std::size_t index, const AgentDecision& decision) noexcept {
    Turn& turn = turns_[index];
    if (decision.kind == DecisionKind::reply) {
        turn.state = AgentState::idle;
        return finish(index, decision.text, false);
    }

    if (decision.kind == DecisionKind::delegate_remote) {
        return submit_remote(index);
    }

    if (decision.kind == DecisionKind::call_tool) {
        // Built-in tools (memory tools, delegate_agent) run inside the core
        // and never reach the executor, so they work even without one.
        const bool builtin =
            turn.tool_from_model && is_builtin_tool(decision.tool_name);
        if (tools_ == nullptr && !builtin) {
            return fail(index, kToolUnavailable);
        }
        if (turn.tool_from_model) {
            if (turn.steps.count >= limits_.max_tool_steps) {
                return fail(index, kToolStepLimit);
            }
            ToolStep& step = turn.steps.items[turn.steps.count];
            step = ToolStep{};
            step.name = decision.tool_name;
            step.args = decision.tool_args;
            step.continuation = decision.continuation;
        }
        turn.pending_tool = ToolRequest{};
        turn.pending_tool.name = decision.tool_name;
        turn.pending_tool.args = decision.tool_args;
        if (turn.tool_from_model) {
            // Built-ins always come through offered; executor tools are
            // checked only when the executor declares a catalog.
            if (!builtin && !ensure_tool_catalog()) {
                return fail(index, kToolCatalogFailed);
            }
            if ((builtin || tool_catalog_.count > 0) &&
                turn.offered.find(turn.pending_tool.name) == nullptr) {
                const ToolDescriptor* tool =
                    builtin ? nullptr : tool_catalog_.find(turn.pending_tool.name);
                if (tool != nullptr && tool->user_only) {
                    return reject_tool(index, kToolUserOnly);
                }
                return reject_tool(index, builtin || tool != nullptr ? kToolNotOffered
                                                                     : kToolUnknown);
            }
        }
        const ToolVerdict verdict =
            tool_policy_ == nullptr
                ? ToolVerdict::allow
                : tool_policy_->check(turn.pending_tool,
                                      turn.tool_from_model ? ToolOrigin::model
                                                           : ToolOrigin::rule);
        if (verdict == ToolVerdict::allow) {
            return submit_tool(index);
        }
        if (verdict == ToolVerdict::ask) {
            return request_approval(index);
        }
        return reject_tool(index, kToolDeniedByPolicy);
    }

    return fail(index, "invalid agent decision");
}

bool AgentCore::ensure_tool_catalog() noexcept {
    if (tool_catalog_loaded_) {
        return true;
    }
    ToolCatalog catalog;
    if (tools_ == nullptr || !tools_->describe(catalog) ||
        catalog.count > catalog.items.size()) {
        return false;
    }
    tool_catalog_ = catalog;
    tool_catalog_loaded_ = true;
    return true;
}

bool AgentCore::refresh_tool_catalog() noexcept {
    if (turn_count_ != 0) {
        return false;
    }
    tool_catalog_loaded_ = false;
    return ensure_tool_catalog();
}

bool AgentCore::set_tool_selector(IToolSelector* selector) noexcept {
    if (turn_count_ != 0) {
        return false;
    }
    tool_selector_ = selector;
    return true;
}

bool AgentCore::choose_offered_tools(Turn& turn) noexcept {
    turn.offered = ToolCatalog{};
    ToolCatalog available;
    if (!model_tool_catalog(available)) {
        return false;
    }
    std::size_t callable = 0;
    for (std::size_t i = 0; i < available.count; ++i) {
        if (!available.items[i].user_only) {
            if (callable != i) {
                available.items[callable] = available.items[i];
            }
            ++callable;
        }
    }
    available.count = callable;
    if (tool_selector_ == nullptr) {
        turn.offered = available;
        return true;
    }
    ToolCatalog chosen;
    if (!tool_selector_->select(turn.event, available, chosen) ||
        chosen.count > chosen.items.size()) {
        turn.offered = available;
        return true;
    }
    // Keep only real, model-callable, unique tools, whatever the selector
    // returned. Descriptors are copied once from `available`, never re-read
    // from the selector's buffers.
    for (std::size_t i = 0; i < chosen.count; ++i) {
        const ToolDescriptor* tool = available.find(chosen.items[i].name);
        if (tool != nullptr && turn.offered.find(tool->name) == nullptr) {
            turn.offered.items[turn.offered.count++] = *tool;
        }
    }
    return true;
}

bool AgentCore::set_memory_tools(bool enabled) noexcept {
    if (turn_count_ != 0) {
        return false;
    }
    memory_tools_ = enabled;
    return true;
}

bool AgentCore::set_delegation_tools(bool enabled) noexcept {
    if (turn_count_ != 0) {
        return false;
    }
    if (enabled && sub_agents_ == nullptr) {
        return false;
    }
    delegation_tools_ = enabled;
    return true;
}

bool AgentCore::is_builtin_tool(const ToolName& name) const noexcept {
    return is_memory_tool(name) ||
           (delegation_tools_ && name.equals(kDelegateAgentTool));
}

TickResult AgentCore::submit_remote(std::size_t index) noexcept {
    Turn& turn = turns_[index];
    if (network_ == nullptr) {
        return fail(index, kNetworkUnavailable);
    }
    RemoteRequest request;
    request.task_id = turn.task_id;
    request.event = turn.event;
    request.memory = turn.memory;
    request.steps = turn.steps;
    if (!network_->submit(request, turn.request_id)) {
        return handle_failure(index, kNetworkSubmitFailed, true, AgentState::waiting_network);
    }
    return enter_wait(index, AgentState::waiting_network);
}

TickResult AgentCore::submit_sub_agent(std::size_t index) noexcept {
    Turn& turn = turns_[index];
    if (sub_agents_ == nullptr || turn.pending_tool.args.empty()) {
        Text result;
        result.assign(kSubAgentUnavailable);
        return on_tool_result(index, PollStatus::failed, result);
    }
    // Rebuilt on every submit so a retry resends the same bounded handoff
    // without the turn having to retain a copy between polls.
    SubAgentRequest request;
    request.parent_task_id = turn.task_id;
    request.event_id = turn.event.id;
    if (!request.prompt.assign(turn.pending_tool.args.c_str(),
                               turn.pending_tool.args.size())) {
        Text result;
        result.assign(kSubAgentEmpty);
        return on_tool_result(index, PollStatus::failed, result);
    }
    // Bounded handoff: parent task title/summary plus durable user facts;
    // the sub-agent gets no access to the parent transcript.
    TaskSnapshot task;
    if (tasks_.load(turn.task_id, task)) {
        if (!task.title.empty()) {
            if (!request.context.append("task: ") ||
                !request.context.append(task.title.c_str(), task.title.size()) ||
                !request.context.append("\n")) {
                request.context.clear();
            }
        }
        if (!task.summary.empty()) {
            if (!request.context.append("summary: ") ||
                !request.context.append(task.summary.c_str(), task.summary.size()) ||
                !request.context.append("\n")) {
                // Title + part of the summary is still a useful handoff.
            }
        }
    }
    if (!turn.memory.user_facts.empty()) {
        if (!request.context.append("user: ") ||
            !request.context.append(turn.memory.user_facts.c_str(),
                                    turn.memory.user_facts.size())) {
            // User facts are best-effort in the bounded handoff.
        }
    }
    if (!sub_agents_->submit(request, turn.sub_agent_id)) {
        return handle_failure(index, kSubAgentSubmitFailed, true,
                              AgentState::waiting_sub_agent, true);
    }
    return enter_wait(index, AgentState::waiting_sub_agent);
}

TickResult AgentCore::run_delegate_tool(std::size_t index) noexcept {
    Turn& turn = turns_[index];
    if (turn.pending_tool.args.empty()) {
        Text result;
        result.assign(kSubAgentEmpty);
        return on_tool_result(index, PollStatus::failed, result);
    }
    turn.attempts = 0;
    turn.exhausted = false;
    return submit_sub_agent(index);
}

bool AgentCore::finish_consolidation(const MemoryConsolidationResult& result) noexcept {
    if (!result.changed) {
        return false;
    }
    return memory_.replace_user_facts(result.user_facts);
}

bool AgentCore::start_consolidation() noexcept {
    if (memory_curator_ == nullptr || consolidation_active_ || turn_count_ != 0) {
        return false;
    }
    MemoryText facts;
    bool truncated = false;
    if (!memory_.recall_user_facts(facts, truncated) || facts.empty()) {
        return false;
    }
    MemoryConsolidationRequest request;
    request.user_facts = facts;
    request.target_bytes = consolidation_.target_bytes;
    request.wall_ms = wall_ms_;
    RequestId id = 0;
    if (!memory_curator_->submit(request, id)) {
        return false;
    }
    consolidation_id_ = id;
    consolidation_active_ = true;
    consolidation_wait_valid_ = false;
    consolidation_last_valid_ = clock_valid_;
    consolidation_last_start_ms_ = now_ms_;
    return true;
}

bool AgentCore::model_tool_catalog(ToolCatalog& catalog) noexcept {
    catalog = ToolCatalog{};
    if (tools_ != nullptr && !ensure_tool_catalog()) {
        return false;
    }
    // Fill the caller's catalog in place: no intermediate ToolCatalog copy.
    if (tools_ != nullptr && tool_catalog_.count <= catalog.items.size()) {
        catalog = tool_catalog_;
    }
    if (memory_tools_) {
        struct Builtin {
            const char* name;
            const char* description;
            const char* arg_hint;
        };
        static constexpr Builtin kBuiltins[] = {
            {kRememberFactTool,
             "Keep a durable fact about the user or this task (preferences, "
             "names, constraints) so it is available in later turns.",
             "The fact, as one short self-contained sentence."},
            {kInvalidateFactTool,
             "Mark a remembered fact as no longer true when the user corrects or "
             "updates it. Then remember the new fact if there is one.",
             "The old fact, quoted exactly as listed under protected facts."},
        };
        for (const Builtin& builtin : kBuiltins) {
            if (!upsert_builtin(catalog, builtin.name, builtin.description,
                                builtin.arg_hint)) {
                catalog = ToolCatalog{};
                return false;
            }
        }
    }
    if (delegation_tools_) {
        if (!upsert_builtin(
                catalog, kDelegateAgentTool,
                "Delegate a self-contained sub-task to a specialist agent and return "
                "its result.",
                "The sub-task, as one short self-contained instruction.")) {
            catalog = ToolCatalog{};
            return false;
        }
    }
    return true;
}

bool AgentCore::is_memory_tool(const ToolName& name) const noexcept {
    return memory_tools_ &&
           (name.equals(kRememberFactTool) || name.equals(kInvalidateFactTool));
}

TickResult AgentCore::run_memory_tool(std::size_t index) noexcept {
    Turn& turn = turns_[index];
    Text result;
    PollStatus status = PollStatus::failed;
    if (turn.task_id == 0) {
        result.assign(kFactNoTask);
    } else if (turn.pending_tool.args.empty()) {
        result.assign(kFactEmpty);
    } else if (turn.pending_tool.name.equals(kInvalidateFactTool)) {
        Text match;
        match.assign(turn.pending_tool.args.c_str(), turn.pending_tool.args.size());
        switch (memory_.invalidate_fact(turn.task_id, match, turn.event.timestamp_ms)) {
            case FactInvalidation::invalidated:
                status = PollStatus::ready;
                result.assign(kFactInvalidated);
                break;
            case FactInvalidation::not_found:
                result.assign(kFactNotFound);
                break;
            case FactInvalidation::ambiguous:
                result.assign(kFactAmbiguous);
                break;
            case FactInvalidation::unsupported:
                result.assign(kFactUnsupported);
                break;
            case FactInvalidation::failed:
                result.assign(kFactWriteFailed);
                break;
        }
    } else {
        MemoryEntry entry;
        entry.role = MemoryRole::fact;
        entry.event_id = turn.event.id;
        entry.timestamp_ms = turn.event.timestamp_ms;
        entry.importance = 2;
        // Never wider than what the user granted for this event.
        entry.retention = turn.event.retention;
        entry.sync = turn.event.sync;
        entry.protected_fact = true;
        entry.text.assign(turn.pending_tool.args.c_str(), turn.pending_tool.args.size());
        if (memory_.remember(turn.task_id, entry)) {
            // A model-kept fact is a durable user fact: promote it so it is
            // recalled across tasks and sessions (best effort; a store without
            // cross-session memory keeps it task-local).
            Text match;
            match.assign(entry.text.c_str(), entry.text.size());
            memory_.promote_user_fact(turn.task_id, match, turn.event.timestamp_ms);
            status = PollStatus::ready;
            result.assign(kFactRemembered);
        } else {
            result.assign(kFactWriteFailed);
        }
    }
    return on_tool_result(index, status, result);
}

TickResult AgentCore::submit_tool(std::size_t index) noexcept {
    Turn& turn = turns_[index];
    if (turn.tool_from_model && is_memory_tool(turn.pending_tool.name)) {
        return run_memory_tool(index);
    }
    if (turn.tool_from_model && delegation_tools_ &&
        turn.pending_tool.name.equals(kDelegateAgentTool)) {
        return run_delegate_tool(index);
    }
    if (!tools_->submit(turn.pending_tool, turn.request_id)) {
        // A model-issued tool that cannot even be submitted is reported back
        // as a failed step (like a poll failure or timeout) so the model can
        // try something else; a rule-engine tool fails the turn.
        return handle_failure(index, kToolSubmitFailed, true, AgentState::waiting_tool,
                              turn.tool_from_model);
    }
    return enter_wait(index, AgentState::waiting_tool);
}

TickResult AgentCore::reject_tool(std::size_t index, const char* reason) noexcept {
    Turn& turn = turns_[index];
    if (!turn.tool_from_model) {
        return fail(index, reason);
    }
    Text result;
    result.assign(reason);
    return on_tool_result(index, PollStatus::failed, result);
}

TickResult AgentCore::request_approval(std::size_t index) noexcept {
    Turn& turn = turns_[index];
    AgentResponse response;
    response.event_id = turn.event.id;
    response.task_id = turn.task_id;
    response.kind = ResponseKind::approval_request;
    // "name: args", or just the name when the pair does not fit Text; the
    // full call stays available through pending_approval().
    Text& text = response.text;
    if (!text.assign(turn.pending_tool.name.c_str()) || !text.append(": ") ||
        !text.append(turn.pending_tool.args.c_str(), turn.pending_tool.args.size())) {
        text.assign(turn.pending_tool.name.c_str());
    }
    if (!output_.publish(response)) {
        return fail(index, kApprovalPublishFailed);
    }
    trace(index, TraceKind::approval_requested, TraceOutcome::none, nullptr,
          &turn.pending_tool.name);
    return enter_wait(index, AgentState::waiting_approval);
}

bool AgentCore::resolve_approval(bool approved) noexcept {
    for (std::size_t i = 0; i < turns_.size(); ++i) {
        Turn& turn = turns_[i];
        if (!turn.in_use || turn.state != AgentState::waiting_approval) {
            continue;
        }
        trace(i, TraceKind::approval_resolved, TraceOutcome::none, nullptr,
              &turn.pending_tool.name, false, approved);
        turn.state = AgentState::idle;
        if (approved) {
            submit_tool(i);
        } else {
            reject_tool(i, kToolDeniedByUser);
        }
        return true;
    }
    return false;
}

bool AgentCore::resolve_approval(std::uint32_t event_id, bool approved) noexcept {
    for (std::size_t i = 0; i < turns_.size(); ++i) {
        Turn& turn = turns_[i];
        if (!turn.in_use || turn.state != AgentState::waiting_approval ||
            turn.event.id != event_id) {
            continue;
        }
        trace(i, TraceKind::approval_resolved, TraceOutcome::none, nullptr,
              &turn.pending_tool.name, false, approved);
        turn.state = AgentState::idle;
        if (approved) {
            submit_tool(i);
        } else {
            reject_tool(i, kToolDeniedByUser);
        }
        return true;
    }
    return false;
}

bool AgentCore::pending_approvals(PendingApproval* out, std::size_t capacity,
                                  std::size_t& count) const noexcept {
    count = 0;
    for (const Turn& turn : turns_) {
        if (!turn.in_use || turn.state != AgentState::waiting_approval) {
            continue;
        }
        if (out != nullptr && count < capacity) {
            out[count].event_id = turn.event.id;
            out[count].task_id = turn.task_id;
            out[count].request = turn.pending_tool;
        }
        ++count;
    }
    return count != 0;
}

TickResult AgentCore::finish(std::size_t index, const Text& text, bool is_error) noexcept {
    Turn& turn = turns_[index];
    const TaskId task_id = turn.task_id;
    if (!is_error && turn.event.kind == EventKind::user_text && task_id != 0) {
        MemoryEntry user_entry;
        user_entry.role = MemoryRole::user;
        user_entry.event_id = turn.event.id;
        user_entry.timestamp_ms = turn.event.timestamp_ms;
        user_entry.importance = turn.event.importance;
        user_entry.retention = turn.event.retention;
        user_entry.sync = turn.event.sync;
        user_entry.protected_fact = turn.event.protected_fact;
        user_entry.text = turn.event.text;
        if (!memory_.remember(task_id, user_entry)) {
            return fail(index, kMemoryWriteFailed);
        }

        MemoryEntry agent_entry;
        agent_entry.role = MemoryRole::agent;
        agent_entry.event_id = turn.event.id;
        agent_entry.timestamp_ms = turn.event.timestamp_ms;
        agent_entry.importance = turn.event.importance;
        agent_entry.retention = turn.event.retention;
        agent_entry.sync = turn.event.sync;
        agent_entry.text = text;
        if (!memory_.remember(task_id, agent_entry) ||
            !tasks_.record_turn(task_id, turn.event.timestamp_ms)) {
            return fail(index, kMemoryWriteFailed);
        }
    }

    AgentResponse response;
    response.event_id = turn.event.id;
    response.task_id = task_id;
    response.is_error = is_error;
    response.text = text;

    // Release first so a failed publish is reported once, without a second
    // attempt from fail().
    const bool published = output_.publish(response);
    trace(index, TraceKind::turn_finished);
    release_turn(index);
    return published ? TickResult::progress : TickResult::error;
}

TickResult AgentCore::fail(std::size_t index, const char* message) noexcept {
    Turn& turn = turns_[index];
    Text error;
    if (!error.assign(message)) {
        error.assign("agent error");
    }
    AgentResponse response;
    response.event_id = turn.event.id;
    response.task_id = turn.task_id;
    response.is_error = true;
    response.text = error;
    output_.publish(response);
    trace(index, TraceKind::turn_failed, TraceOutcome::none, error.c_str());
    release_turn(index);
    return TickResult::error;
}

}  // namespace agent
