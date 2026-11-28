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
                     IToolPolicy* tool_policy) noexcept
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
      tool_policy_(tool_policy) {
    if (limits_.max_tool_steps > kToolStepCapacity) {
        limits_.max_tool_steps = static_cast<std::uint8_t>(kToolStepCapacity);
    }
}

bool AgentCore::restore_task(TaskId id) noexcept {
    return state_ == AgentState::idle && tasks_.restore(id);
}

bool AgentCore::restore_active_task() noexcept {
    return state_ == AgentState::idle && tasks_.restore_active();
}

bool AgentCore::set_task_sync_scope(TaskId id, SyncScope scope) noexcept {
    return state_ == AgentState::idle && tasks_.set_sync_scope(id, scope);
}

bool AgentCore::erase_task(TaskId id) noexcept {
    return state_ == AgentState::idle && id != 0 && memory_.erase_task(id) &&
           tasks_.erase(id);
}

TickResult AgentCore::tick() noexcept {
    clock_valid_ = false;
    return advance();
}

TickResult AgentCore::tick(std::uint32_t now_ms) noexcept {
    now_ms_ = now_ms;
    clock_valid_ = true;
    return advance();
}

bool AgentCore::cancel_turn() noexcept {
    if (state_ == AgentState::idle) {
        return false;
    }
    if (state_ == AgentState::waiting_approval) {
        trace(TraceKind::approval_resolved, TraceOutcome::cancelled, kTurnCancelled,
              &pending_tool_.name, false);
    } else {
        trace(TraceKind::wait_ended, TraceOutcome::cancelled);
    }
    cancel_backend();
    fail(kTurnCancelled);
    return true;
}

TickResult AgentCore::enter_wait(AgentState state) noexcept {
    state_ = state;
    wait_started_ms_ = now_ms_;
    wait_started_valid_ = clock_valid_;
    if (state != AgentState::waiting_approval) {
        trace(TraceKind::wait_started);
    }
    return TickResult::progress;
}

RequestId AgentCore::current_request_id() const noexcept {
    switch (state_) {
        case AgentState::waiting_task_route:
            return task_route_id_;
        case AgentState::waiting_compression:
            return compression_id_;
        case AgentState::waiting_inference:
        case AgentState::waiting_network:
        case AgentState::waiting_tool:
            return request_id_;
        case AgentState::waiting_approval:
        case AgentState::idle:
            break;
    }
    return 0;
}

void AgentCore::trace(TraceKind kind, TraceOutcome outcome, const char* detail,
                      const ToolName* tool, bool flag) noexcept {
    if (tracer_ == nullptr) {
        return;
    }
    TraceEvent event;
    event.kind = kind;
    event.state = state_;
    event.outcome = outcome;
    event.event_id = current_event_.id;
    event.task_id = tasks_.has_active_task() ? tasks_.active_task().id : 0;
    event.request_id = current_request_id();
    event.now_ms = now_ms_;
    event.clock_valid = clock_valid_;
    event.failed = kind == TraceKind::tool_step && flag;
    event.approved = kind == TraceKind::approval_resolved && flag;
    event.tool = tool;
    event.detail = detail;
    tracer_->on_trace(event);
}

bool AgentCore::wait_expired(std::uint32_t limit_ms) noexcept {
    if (!clock_valid_ || limit_ms == 0) {
        return false;
    }
    if (!wait_started_valid_) {
        // The wait began under the clockless tick(); start timing it now.
        wait_started_ms_ = now_ms_;
        wait_started_valid_ = true;
        return false;
    }
    const std::uint32_t elapsed = now_ms_ - wait_started_ms_;
    return elapsed >= limit_ms;
}

TickResult AgentCore::on_pending(const char* timeout_message) noexcept {
    if (!wait_expired(timeouts_.wait_timeout_ms)) {
        return TickResult::waiting;
    }
    trace(TraceKind::wait_ended, TraceOutcome::timed_out);
    cancel_backend();
    return fail(timeout_message);
}

void AgentCore::cancel_backend() noexcept {
    switch (state_) {
        case AgentState::waiting_task_route:
            task_router_.cancel(task_route_id_);
            break;
        case AgentState::waiting_compression:
            compressor_->cancel(compression_id_);
            break;
        case AgentState::waiting_inference:
            inference_->cancel(request_id_);
            break;
        case AgentState::waiting_network:
            network_->cancel(request_id_);
            break;
        case AgentState::waiting_tool:
            tools_->cancel(request_id_);
            break;
        case AgentState::waiting_approval:
        case AgentState::idle:
            break;
    }
}

TickResult AgentCore::advance() noexcept {
    if (state_ == AgentState::idle) {
        return start_next_event();
    }

    if (state_ == AgentState::waiting_task_route) {
        TaskRouteDecision decision;
        const PollStatus status = task_router_.poll(task_route_id_, decision);
        if (status == PollStatus::pending) {
            return on_pending(kTaskRouteTimedOut);
        }
        trace(TraceKind::wait_ended,
              status == PollStatus::ready ? TraceOutcome::ready : TraceOutcome::failed);
        if (status == PollStatus::failed) {
            return fail(kTaskRouteFailed);
        }
        state_ = AgentState::idle;
        return apply_task_route(decision);
    }

    if (state_ == AgentState::waiting_compression) {
        ContextCompressionResult result;
        const PollStatus status = compressor_->poll(compression_id_, result);
        if (status == PollStatus::pending) {
            return on_pending(kCompressionTimedOut);
        }
        trace(TraceKind::wait_ended,
              status == PollStatus::ready ? TraceOutcome::ready : TraceOutcome::failed);
        if (status == PollStatus::failed) {
            return fail(kCompressionFailed);
        }

        MemoryContext compressed = current_memory_;
        compressed.summary = result.summary;
        compressed.recent = result.recent;

        std::uint32_t tokens = 0;
        if (!token_counter_.count(tasks_.active_task(), current_event_, compressed, tokens)) {
            return fail(kTokenCountFailed);
        }
        const std::uint32_t target =
            percent_of(context_budget_.max_tokens, context_budget_.target_percent);
        if (tokens > target) {
            return fail(kCompressionTargetMissed);
        }
        if (!memory_.apply_compression(tasks_.active_task().id, compressed.recent) ||
            !tasks_.update_summary(compressed.summary)) {
            return fail(kMemoryWriteFailed);
        }
        current_memory_ = compressed;
        state_ = AgentState::idle;
        return submit_inference();
    }

    if (state_ == AgentState::waiting_inference) {
        AgentDecision decision;
        const PollStatus status = inference_->poll(request_id_, decision);
        if (status == PollStatus::pending) {
            return on_pending(kInferenceTimedOut);
        }
        trace(TraceKind::wait_ended,
              status == PollStatus::ready ? TraceOutcome::ready : TraceOutcome::failed);
        if (status == PollStatus::failed) {
            return fail(kInferenceFailed);
        }
        state_ = AgentState::idle;
        tool_from_model_ = true;
        return dispatch(decision);
    }

    if (state_ == AgentState::waiting_approval) {
        if (!wait_expired(timeouts_.approval_timeout_ms)) {
            return TickResult::waiting;
        }
        trace(TraceKind::approval_resolved, TraceOutcome::timed_out, kApprovalTimedOut,
              &pending_tool_.name, false);
        state_ = AgentState::idle;
        return reject_tool(kApprovalTimedOut);
    }

    if (state_ == AgentState::waiting_network) {
        Text response;
        const PollStatus status = network_->poll(request_id_, response);
        if (status == PollStatus::pending) {
            return on_pending(kNetworkTimedOut);
        }
        trace(TraceKind::wait_ended,
              status == PollStatus::ready ? TraceOutcome::ready : TraceOutcome::failed);
        if (status == PollStatus::failed) {
            return fail(kNetworkFailed);
        }
        state_ = AgentState::idle;
        return finish(response, false);
    }

    Text result;
    PollStatus status = tools_->poll(request_id_, result);
    if (status == PollStatus::pending) {
        if (!tool_from_model_) {
            return on_pending(kToolTimedOut);
        }
        if (!wait_expired(timeouts_.wait_timeout_ms)) {
            return TickResult::waiting;
        }
        // The model gets an explicit failed result and may try something else.
        trace(TraceKind::wait_ended, TraceOutcome::timed_out);
        tools_->cancel(request_id_);
        result.assign(kToolResultTimedOut);
        status = PollStatus::failed;
    } else {
        trace(TraceKind::wait_ended,
              status == PollStatus::ready ? TraceOutcome::ready : TraceOutcome::failed);
        if (status == PollStatus::failed) {
            result.assign(kToolResultFailed);
        }
    }
    return on_tool_result(status, result);
}

TickResult AgentCore::on_tool_result(PollStatus status, const Text& result) noexcept {
    state_ = AgentState::idle;
    if (!tool_from_model_) {
        return status == PollStatus::ready ? finish(result, false) : fail(kToolFailed);
    }
    ToolStep& step = steps_.items[steps_.count];
    step.failed = status != PollStatus::ready;
    step.result = result;
    ++steps_.count;
    trace(TraceKind::tool_step, TraceOutcome::none, step.failed ? step.result.c_str() : nullptr,
          &step.name, step.failed);
    return submit_inference();
}

TickResult AgentCore::start_next_event() noexcept {
    if (!events_.try_pop(current_event_)) {
        return TickResult::idle;
    }
    trace(TraceKind::turn_started);

    current_memory_ = MemoryContext{};
    steps_ = ToolSteps{};
    search_archive_ = current_event_.search_archive;

    AgentDecision rule_decision;
    if (rules_.evaluate(current_event_, rule_decision)) {
        tool_from_model_ = false;
        return dispatch(rule_decision);
    }

    if (current_event_.kind != EventKind::user_text) {
        return fail(kNoSensorHandler);
    }

    TaskRouteRequest request;
    if (!tasks_.build_route_request(current_event_, request)) {
        return fail(kTaskSnapshotFailed);
    }
    if (!task_router_.submit(request, task_route_id_)) {
        return fail(kTaskRouteFailed);
    }
    return enter_wait(AgentState::waiting_task_route);
}

TickResult AgentCore::apply_task_route(const TaskRouteDecision& decision) noexcept {
    if (decision.action == TaskRouteAction::clarify) {
        if (decision.clarification.empty()) {
            return fail("task router omitted clarification prompt");
        }
        AgentResponse response;
        response.event_id = current_event_.id;
        response.task_id = tasks_.has_active_task() ? tasks_.active_task().id : 0;
        response.text = decision.clarification;
        state_ = AgentState::idle;
        const bool published = output_.publish(response);
        trace(TraceKind::turn_finished);
        current_event_ = AgentEvent{};
        archive_query_.clear();
        search_archive_ = false;
        return published ? TickResult::progress : TickResult::error;
    }
    if (!tasks_.apply_route(decision, current_event_)) {
        return fail(kTaskSnapshotFailed);
    }
    search_archive_ = decision.search_archive || current_event_.search_archive;
    archive_query_ = decision.archive_query.empty()
                         ? current_event_.archive_query
                         : decision.archive_query;
    if (archive_query_.empty()) {
        archive_query_ = current_event_.text;
    }
    return prepare_task_context();
}

TickResult AgentCore::prepare_task_context() noexcept {
    const TaskSnapshot& task = tasks_.active_task();
    current_memory_ = MemoryContext{};
    if (!memory_.recall(task.id, current_event_.text, current_memory_)) {
        return fail(kMemoryUnavailable);
    }
    current_memory_.summary = task.summary;

    if (search_archive_) {
        ArchiveResults results;
        if (!memory_.search_archive(task.id, archive_query_, results)) {
            return fail(kArchiveUnavailable);
        }
        for (std::size_t i = 0; i < results.count && i < results.items.size(); ++i) {
            if (!append_archive_hit(current_memory_.archive, results.items[i])) {
                return fail(kArchiveUnavailable);
            }
        }
        if (results.count > results.items.size()) {
            return fail(kArchiveUnavailable);
        }
    }

    if (context_budget_.max_tokens == 0 || context_budget_.trigger_percent == 0 ||
        context_budget_.trigger_percent > 100 ||
        context_budget_.target_percent == 0 ||
        context_budget_.target_percent >= context_budget_.trigger_percent ||
        percent_of(context_budget_.max_tokens, context_budget_.trigger_percent) == 0 ||
        percent_of(context_budget_.max_tokens, context_budget_.target_percent) == 0) {
        return fail(kInvalidContextBudget);
    }
    std::uint32_t tokens = 0;
    if (!token_counter_.count(task, current_event_, current_memory_, tokens)) {
        return fail(kTokenCountFailed);
    }
    const std::uint32_t trigger =
        percent_of(context_budget_.max_tokens, context_budget_.trigger_percent);
    if (tokens >= trigger) {
        return begin_compression();
    }
    return submit_inference();
}

TickResult AgentCore::begin_compression() noexcept {
    if (compressor_ == nullptr) {
        return fail(kCompressionUnavailable);
    }
    const TaskId task_id = tasks_.active_task().id;
    if (!memory_.archive_before_compression(task_id)) {
        return fail(kArchiveFailed);
    }

    ContextCompressionRequest request;
    request.task = tasks_.active_task();
    request.event = current_event_;
    request.memory = current_memory_;
    request.target_tokens =
        percent_of(context_budget_.max_tokens, context_budget_.target_percent);
    if (!compressor_->submit(request, compression_id_)) {
        return fail(kCompressionSubmitFailed);
    }
    return enter_wait(AgentState::waiting_compression);
}

TickResult AgentCore::submit_inference() noexcept {
    if (inference_ == nullptr) {
        return fail(kInferenceUnavailable);
    }
    InferenceRequest request;
    request.task_id = tasks_.active_task().id;
    request.task = tasks_.active_task();
    request.event = current_event_;
    request.memory = current_memory_;
    request.steps = steps_;
    if (steps_.count == 0 && !choose_offered_tools()) {
        return fail(kToolCatalogFailed);
    }
    request.tools = offered_;
    if (!inference_->submit(request, request_id_)) {
        return fail(kInferenceSubmitFailed);
    }
    return enter_wait(AgentState::waiting_inference);
}

TickResult AgentCore::dispatch(const AgentDecision& decision) noexcept {
    if (decision.kind == DecisionKind::reply) {
        state_ = AgentState::idle;
        return finish(decision.text, false);
    }

    if (decision.kind == DecisionKind::delegate_remote) {
        if (network_ == nullptr) {
            return fail(kNetworkUnavailable);
        }
        RemoteRequest request;
        request.task_id = tasks_.has_active_task() ? tasks_.active_task().id : 0;
        request.event = current_event_;
        request.memory = current_memory_;
        request.steps = steps_;
        if (!network_->submit(request, request_id_)) {
            return fail(kNetworkSubmitFailed);
        }
        return enter_wait(AgentState::waiting_network);
    }

    if (decision.kind == DecisionKind::call_tool) {
        if (tools_ == nullptr) {
            return fail(kToolUnavailable);
        }
        if (tool_from_model_) {
            if (steps_.count >= limits_.max_tool_steps) {
                return fail(kToolStepLimit);
            }
            ToolStep& step = steps_.items[steps_.count];
            step = ToolStep{};
            step.name = decision.tool_name;
            step.args = decision.tool_args;
            step.continuation = decision.continuation;
        }
        pending_tool_ = ToolRequest{};
        pending_tool_.name = decision.tool_name;
        pending_tool_.args = decision.tool_args;
        if (tool_from_model_) {
            // Built-ins always come through offered_; executor tools are
            // checked only when the executor declares a catalog.
            const bool builtin = is_memory_tool(pending_tool_.name);
            if (!builtin && !ensure_tool_catalog()) {
                return fail(kToolCatalogFailed);
            }
            if ((builtin || tool_catalog_.count > 0) &&
                offered_.find(pending_tool_.name) == nullptr) {
                const ToolDescriptor* tool =
                    builtin ? nullptr : tool_catalog_.find(pending_tool_.name);
                if (tool != nullptr && tool->user_only) {
                    return reject_tool(kToolUserOnly);
                }
                return reject_tool(builtin || tool != nullptr ? kToolNotOffered
                                                              : kToolUnknown);
            }
        }
        const ToolVerdict verdict =
            tool_policy_ == nullptr
                ? ToolVerdict::allow
                : tool_policy_->check(pending_tool_, tool_from_model_ ? ToolOrigin::model
                                                                      : ToolOrigin::rule);
        if (verdict == ToolVerdict::allow) {
            return submit_tool();
        }
        if (verdict == ToolVerdict::ask) {
            return request_approval();
        }
        return reject_tool(kToolDeniedByPolicy);
    }

    return fail("invalid agent decision");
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
    if (state_ != AgentState::idle) {
        return false;
    }
    tool_catalog_loaded_ = false;
    return ensure_tool_catalog();
}

bool AgentCore::set_tool_selector(IToolSelector* selector) noexcept {
    if (state_ != AgentState::idle) {
        return false;
    }
    tool_selector_ = selector;
    return true;
}

bool AgentCore::choose_offered_tools() noexcept {
    offered_ = ToolCatalog{};
    ToolCatalog all;
    if (!model_tool_catalog(all)) {
        return false;
    }
    ToolCatalog available;
    for (std::size_t i = 0; i < all.count; ++i) {
        if (!all.items[i].user_only) {
            available.items[available.count++] = all.items[i];
        }
    }
    ToolCatalog chosen;
    if (tool_selector_ != nullptr && tool_selector_->select(current_event_, available, chosen) &&
        chosen.count <= chosen.items.size()) {
        // Keep only real, model-callable tools, whatever the selector returned.
        for (std::size_t i = 0; i < chosen.count; ++i) {
            const ToolDescriptor* tool = available.find(chosen.items[i].name);
            if (tool != nullptr && offered_.find(tool->name) == nullptr) {
                offered_.items[offered_.count++] = *tool;
            }
        }
    } else {
        offered_ = available;
    }
    return true;
}

bool AgentCore::set_memory_tools(bool enabled) noexcept {
    if (state_ != AgentState::idle) {
        return false;
    }
    memory_tools_ = enabled;
    return true;
}

bool AgentCore::model_tool_catalog(ToolCatalog& catalog) noexcept {
    catalog = ToolCatalog{};
    if (tools_ != nullptr && !ensure_tool_catalog()) {
        return false;
    }
    ToolCatalog result = tools_ != nullptr ? tool_catalog_ : ToolCatalog{};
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
            ToolDescriptor* slot = nullptr;
            for (std::size_t i = 0; i < result.count; ++i) {
                if (result.items[i].name.equals(builtin.name)) {
                    slot = &result.items[i];  // the built-in shadows it
                }
            }
            if (slot == nullptr) {
                if (result.count == result.items.size()) {
                    return false;
                }
                slot = &result.items[result.count++];
            }
            *slot = ToolDescriptor{};
            slot->name.assign(builtin.name);
            slot->description.assign(builtin.description);
            slot->arg_hint.assign(builtin.arg_hint);
        }
    }
    catalog = result;
    return true;
}

bool AgentCore::is_memory_tool(const ToolName& name) const noexcept {
    return memory_tools_ &&
           (name.equals(kRememberFactTool) || name.equals(kInvalidateFactTool));
}

TickResult AgentCore::run_memory_tool() noexcept {
    Text result;
    PollStatus status = PollStatus::failed;
    if (!tasks_.has_active_task()) {
        result.assign(kFactNoTask);
    } else if (pending_tool_.args.empty()) {
        result.assign(kFactEmpty);
    } else if (pending_tool_.name.equals(kInvalidateFactTool)) {
        Text match;
        match.assign(pending_tool_.args.c_str(), pending_tool_.args.size());
        switch (memory_.invalidate_fact(tasks_.active_task().id, match,
                                        current_event_.timestamp_ms)) {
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
        entry.event_id = current_event_.id;
        entry.timestamp_ms = current_event_.timestamp_ms;
        entry.importance = 2;
        // Never wider than what the user granted for this event.
        entry.retention = current_event_.retention;
        entry.sync = current_event_.sync;
        entry.protected_fact = true;
        entry.text.assign(pending_tool_.args.c_str(), pending_tool_.args.size());
        if (memory_.remember(tasks_.active_task().id, entry)) {
            status = PollStatus::ready;
            result.assign(kFactRemembered);
        } else {
            result.assign(kFactWriteFailed);
        }
    }
    return on_tool_result(status, result);
}

TickResult AgentCore::submit_tool() noexcept {
    if (tool_from_model_ && is_memory_tool(pending_tool_.name)) {
        return run_memory_tool();
    }
    if (!tools_->submit(pending_tool_, request_id_)) {
        return fail(kToolSubmitFailed);
    }
    return enter_wait(AgentState::waiting_tool);
}

TickResult AgentCore::reject_tool(const char* reason) noexcept {
    if (!tool_from_model_) {
        return fail(reason);
    }
    Text result;
    result.assign(reason);
    return on_tool_result(PollStatus::failed, result);
}

TickResult AgentCore::request_approval() noexcept {
    AgentResponse response;
    response.event_id = current_event_.id;
    response.task_id = tasks_.has_active_task() ? tasks_.active_task().id : 0;
    response.kind = ResponseKind::approval_request;
    // "name: args", or just the name when the pair does not fit Text; the
    // full call stays available through pending_approval().
    Text& text = response.text;
    if (!text.assign(pending_tool_.name.c_str()) || !text.append(": ") ||
        !text.append(pending_tool_.args.c_str(), pending_tool_.args.size())) {
        text.assign(pending_tool_.name.c_str());
    }
    if (!output_.publish(response)) {
        return fail(kApprovalPublishFailed);
    }
    trace(TraceKind::approval_requested, TraceOutcome::none, nullptr, &pending_tool_.name);
    return enter_wait(AgentState::waiting_approval);
}

bool AgentCore::resolve_approval(bool approved) noexcept {
    if (state_ != AgentState::waiting_approval) {
        return false;
    }
    trace(TraceKind::approval_resolved, TraceOutcome::none, nullptr, &pending_tool_.name,
          approved);
    state_ = AgentState::idle;
    if (approved) {
        submit_tool();
    } else {
        reject_tool(kToolDeniedByUser);
    }
    return true;
}

TickResult AgentCore::finish(const Text& text, bool is_error) noexcept {
    const TaskId task_id = tasks_.has_active_task() ? tasks_.active_task().id : 0;
    if (!is_error && current_event_.kind == EventKind::user_text && task_id != 0) {
        MemoryEntry user_entry;
        user_entry.role = MemoryRole::user;
        user_entry.event_id = current_event_.id;
        user_entry.timestamp_ms = current_event_.timestamp_ms;
        user_entry.importance = current_event_.importance;
        user_entry.retention = current_event_.retention;
        user_entry.sync = current_event_.sync;
        user_entry.protected_fact = current_event_.protected_fact;
        user_entry.text = current_event_.text;
        if (!memory_.remember(task_id, user_entry)) {
            return fail(kMemoryWriteFailed);
        }

        MemoryEntry agent_entry;
        agent_entry.role = MemoryRole::agent;
        agent_entry.event_id = current_event_.id;
        agent_entry.timestamp_ms = current_event_.timestamp_ms;
        agent_entry.importance = current_event_.importance;
        agent_entry.retention = current_event_.retention;
        agent_entry.sync = current_event_.sync;
        agent_entry.text = text;
        if (!memory_.remember(task_id, agent_entry) ||
            !tasks_.record_turn(current_event_.timestamp_ms)) {
            return fail(kMemoryWriteFailed);
        }
    }

    AgentResponse response;
    response.event_id = current_event_.id;
    response.task_id = task_id;
    response.is_error = is_error;
    response.text = text;

    state_ = AgentState::idle;
    const bool published = output_.publish(response);
    trace(TraceKind::turn_finished);
    current_memory_ = MemoryContext{};
    steps_ = ToolSteps{};
    current_event_ = AgentEvent{};
    archive_query_.clear();
    search_archive_ = false;
    return published ? TickResult::progress : TickResult::error;
}

TickResult AgentCore::fail(const char* message) noexcept {
    Text error;
    if (!error.assign(message)) {
        error.assign("agent error");
    }
    AgentResponse response;
    response.event_id = current_event_.id;
    response.task_id = tasks_.has_active_task() ? tasks_.active_task().id : 0;
    response.is_error = true;
    response.text = error;
    state_ = AgentState::idle;
    output_.publish(response);
    trace(TraceKind::turn_failed, TraceOutcome::none, error.c_str());
    current_memory_ = MemoryContext{};
    steps_ = ToolSteps{};
    current_event_ = AgentEvent{};
    archive_query_.clear();
    search_archive_ = false;
    return TickResult::error;
}

}  // namespace agent
