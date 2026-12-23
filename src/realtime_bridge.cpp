#include "agent/realtime_bridge.hpp"

namespace agent {
namespace {

// Largest prefix of text no longer than limit that ends on a UTF-8 boundary.
std::size_t utf8_prefix(const char* text, std::size_t size, std::size_t limit) noexcept {
    if (size <= limit) {
        return size;
    }
    std::size_t cut = limit;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return cut;
}

constexpr const char kInterruptedMark[] = " [interrupted]";

bool assign_truncated(Text& destination,
                      const char* source,
                      std::size_t size) noexcept {
    // Titles/events are bounded; truncate on a UTF-8 boundary rather than fail
    // (never split a multi-byte character).
    destination.assign_prefix(source, size);
    return true;
}

}  // namespace

RealtimeAgentBridge::RealtimeAgentBridge(IRealtimeSession& session,
                                         TaskStack& tasks,
                                         ITaskRouter& router,
                                         ITaskMemory& memory,
                                         ISystemToolExecutor* tools,
                                         IAgentOutput* publisher) noexcept
    : session_(session),
      tasks_(tasks),
      router_(router),
      memory_(memory),
      tools_(tools),
      sink_(nullptr),
      publisher_(publisher) {}

bool RealtimeAgentBridge::pump(RealtimeSessionId session_id,
                               RealtimeTurnId turn_id,
                               std::uint32_t now_ms,
                               std::uint64_t wall_ms) noexcept {
    last_error_ = false;
    wall_ms_ = wall_ms;

    // Finish any local tool call first so its result re-enters the same turn.
    if (tool_pending_) {
        if (!poll_tool_result(now_ms)) {
            return false;
        }
    }

    // Reroute a buffered transcript once the router is free.
    if (!route_pending_ && transcript_buffered_) {
        transcript_buffered_ = false;
        pending_event_ = buffered_event_;
        pending_session_ = buffered_session_;
        pending_turn_ = buffered_turn_;
        if (!begin_route(pending_event_, now_ms)) {
            return false;
        }
    }
    if (route_pending_) {
        if (!apply_route(now_ms)) {
            return false;
        }
    }

    RealtimeEvent event;
    for (;;) {
        const RealtimePollStatus status = session_.poll(event);
        if (status == RealtimePollStatus::empty) {
            break;
        }
        if (status == RealtimePollStatus::failed) {
            last_error_ = true;
            return false;
        }
        if (status == RealtimePollStatus::closed) {
            break;
        }
        if (!handle_event(event, session_id, turn_id, now_ms)) {
            return false;
        }
    }
    return true;
}

bool RealtimeAgentBridge::handle_event(const RealtimeEvent& event,
                                       RealtimeSessionId session_id,
                                       RealtimeTurnId turn_id,
                                       std::uint32_t now_ms) noexcept {
    // Ignore events from another session or an older turn. Session-level events
    // carry turn_id 0 and pass through.
    if (event.session_id != 0 && event.session_id != session_id) {
        return true;
    }
    if (event.turn_id != 0 && event.turn_id != turn_id) {
        return true;
    }

    switch (event.kind) {
        case RealtimeEventKind::input_transcript_final: {
            AgentEvent translated;
            translated.id = next_event_id_++;
            if (next_event_id_ == 0) {
                next_event_id_ = 1;
            }
            translated.timestamp_ms = wall_ms_;
            translated.kind = EventKind::user_text;
            translated.retention = retention_;
            translated.sync = sync_;
            translated.protected_fact = protected_fact_;
            translated.task_route_hint = event.task_route_hint;
            translated.requested_task_id = event.requested_task_id;
            if (!assign_truncated(translated.text, event.message.c_str(),
                                  event.message.size())) {
                last_error_ = true;
                return false;
            }
            if (transcript_buffered_ || route_pending_) {
                // Keep only the newest transcript; the older one is superseded
                // by continued speech and would create a duplicate turn.
                buffered_event_ = translated;
                buffered_session_ = session_id;
                buffered_turn_ = event.turn_id;
                transcript_buffered_ = true;
                return true;
            }
            pending_event_ = translated;
            pending_session_ = session_id;
            pending_turn_ = event.turn_id;
            return begin_route(pending_event_, now_ms);
        }

        case RealtimeEventKind::output_text_delta:
            ++text_deltas_forwarded_;
            if (sink_ != nullptr && !sink_->on_text_delta(event.payload.text)) {
                last_error_ = true;
                return false;
            }
            // Accumulate for the final memory record, bounded in length.
            if (!reply_active_ || reply_session_ != session_id ||
                reply_turn_ != event.turn_id) {
                reply_.clear();
                reply_overflow_ = false;
                reply_session_ = session_id;
                reply_turn_ = event.turn_id;
                reply_active_ = true;
            }
            if (!reply_overflow_ &&
                !reply_.append(event.payload.text.c_str(),
                               event.payload.text.size())) {
                // Exceeded the bounded reply buffer; the reply will be dropped
                // at completion rather than persisted truncated.
                reply_overflow_ = true;
            }
            return true;

        case RealtimeEventKind::output_audio:
            if (sink_ != nullptr) {
                if (!sink_->on_audio(event)) {
                    last_error_ = true;
                    return false;
                }
            }
            if (event.requires_ack) {
                // Acknowledge only after the sink accepted the bytes. If there
                // is no sink, drop the credit so the window is not silently
                // overrun by a consumer that never plays anything.
                if (sink_ != nullptr) {
                    const RealtimeResult ack = session_.acknowledge(
                        session_id, event.event_id);
                    if (ack != RealtimeResult::accepted) {
                        last_error_ = true;
                        return false;
                    }
                }
            }
            return true;

        case RealtimeEventKind::tool_call:
            return submit_tool_call(event, now_ms);

        case RealtimeEventKind::response_completed: {
            if (tool_pending_) {
                // A response must not complete while a tool result is owed.
                last_error_ = true;
                return false;
            }
            if (route_pending_ || transcript_buffered_) {
                // The transcript is still being routed; defer so the reply is
                // attached to the right task instead of being lost.
                deferred_completion_ = true;
                deferred_turn_ = event.turn_id;
                deferred_session_ = session_id;
                return true;
            }
            return finalize_turn(session_id, event.turn_id);
        }

        case RealtimeEventKind::response_interrupted:
            if (keep_heard_reply(event, session_id)) {
                // Record what the user heard, like a completed turn.
                if (route_pending_ || transcript_buffered_) {
                    deferred_completion_ = true;
                    deferred_turn_ = event.turn_id;
                    deferred_session_ = session_id;
                    return true;
                }
                return finalize_turn(session_id, event.turn_id);
            }
            // Nothing is known to have been heard: discard the partial reply.
            reply_active_ = false;
            reply_.clear();
            reply_overflow_ = false;
            return true;

        case RealtimeEventKind::error:
            last_error_ = true;
            return false;

        default:
            return true;
    }
}

void RealtimeAgentBridge::reset() noexcept {
    if (route_pending_) {
        router_.cancel(route_id_);
        route_pending_ = false;
    }
    if (tool_pending_ && tools_ != nullptr) {
        tools_->cancel(tool_request_);
    }
    tool_pending_ = false;
    transcript_buffered_ = false;
    deferred_completion_ = false;
    reply_active_ = false;
    reply_.clear();
    reply_overflow_ = false;
}

bool RealtimeAgentBridge::wait_expired(std::uint32_t started_ms,
                                       std::uint32_t now_ms) const noexcept {
    return wait_timeout_ms_ != 0 &&
           static_cast<std::uint32_t>(now_ms - started_ms) >= wait_timeout_ms_;
}

bool RealtimeAgentBridge::begin_route(const AgentEvent& event,
                                      std::uint32_t now_ms) noexcept {
    TaskRouteRequest request;
    if (!tasks_.build_route_request(event, request)) {
        last_error_ = true;
        return false;
    }
    if (!router_.submit(request, route_id_)) {
        last_error_ = true;
        return false;
    }
    route_pending_ = true;
    route_started_ms_ = now_ms;
    return true;
}

bool RealtimeAgentBridge::apply_route(std::uint32_t now_ms) noexcept {
    TaskRouteDecision decision;
    const PollStatus status = router_.poll(route_id_, decision);
    if (status == PollStatus::pending) {
        if (!wait_expired(route_started_ms_, now_ms)) {
            return true;
        }
        // The router is stuck: release it and route locally rather than
        // stall or drop the user's turn.
        router_.cancel(route_id_);
        route_pending_ = false;
        ++route_timeouts_;
        TaskRouteDecision fallback;
        fallback.action = TaskRouteAction::continue_active;
        return commit_route(fallback);
    }
    if (status == PollStatus::failed) {
        route_pending_ = false;
        last_error_ = true;
        return false;
    }
    route_pending_ = false;
    return commit_route(decision);
}

bool RealtimeAgentBridge::commit_route(TaskRouteDecision decision) noexcept {
    if (decision.action == TaskRouteAction::clarify) {
        // Voice flow has no modal prompt; treat as continuation so the turn is
        // never lost. A product can instead speak the clarification.
        decision.action = tasks_.has_active_task()
                              ? TaskRouteAction::continue_active
                              : TaskRouteAction::new_task;
    }
    // The bridge drives realtime turns; it does not know about the core's text
    // turns. When the two share a TaskStack, tasks with live turns are
    // protected by the stack's live-task registry (AgentCore registers each
    // bound turn's task), so a realtime switch never suspends them. The two
    // drivers must still be ticked on the same thread (or serialized by the
    // application), since TaskStack has no cross-driver transaction.
    TaskId bound = 0;
    if (!tasks_.apply_route(decision, pending_event_, nullptr, 0, bound)) {
        last_error_ = true;
        return false;
    }
    bound_task_ = bound;

    // Persist the user transcript now that the target task is known.
    MemoryEntry entry;
    entry.role = MemoryRole::user;
    // One id per routed turn, shared by the user and agent entries (they differ
    // by role) so the pair can be correlated. The id restarts with the
    // process, so stores must not treat it as a cross-restart dedupe key.
    turn_memory_id_ = next_memory_id_;
    ++next_memory_id_;
    if (next_memory_id_ == 0) {
        next_memory_id_ = 1;
    }
    entry.event_id = turn_memory_id_;
    entry.timestamp_ms = wall_ms_;
    entry.importance = pending_event_.importance;
    entry.retention = pending_event_.retention;
    entry.sync = pending_event_.sync;
    entry.protected_fact = pending_event_.protected_fact;
    if (!assign_truncated(entry.text, pending_event_.text.c_str(),
                          pending_event_.text.size())) {
        last_error_ = true;
        return false;
    }
    if (!memory_.remember(bound_task_, entry)) {
        last_error_ = true;
        return false;
    }
    ++transcripts_recorded_;

    // Start accumulating the assistant reply for this turn.
    reply_.clear();
    reply_overflow_ = false;
    reply_session_ = pending_session_;
    reply_turn_ = pending_turn_;
    reply_active_ = true;

    // A completion that arrived early can now be committed to this task.
    if (deferred_completion_ && deferred_session_ == pending_session_ &&
        deferred_turn_ == pending_turn_) {
        return finalize_turn(pending_session_, pending_turn_);
    }
    return true;
}

bool RealtimeAgentBridge::keep_heard_reply(const RealtimeEvent& event,
                                           RealtimeSessionId session_id) noexcept {
    const bool same_turn = reply_active_ && reply_session_ == session_id &&
                           reply_turn_ == event.turn_id;
    Text heard;
    if (!event.message.empty()) {
        heard = event.message;  // the provider's own account of playback
    } else if (same_turn && sink_ != nullptr) {
        std::size_t bytes = sink_->heard_text_bytes(event.turn_id);
        bytes = bytes < reply_.size() ? bytes : reply_.size();
        heard.assign(reply_.c_str(), utf8_prefix(reply_.c_str(), reply_.size(), bytes));
    }
    if (heard.empty()) {
        return false;
    }
    // Mark the cut so a later turn does not read it as a finished answer.
    const std::size_t mark = sizeof(kInterruptedMark) - 1;
    const std::size_t room = heard.capacity() - mark;
    reply_.assign(heard.c_str(), utf8_prefix(heard.c_str(), heard.size(), room));
    reply_.append(kInterruptedMark);
    reply_overflow_ = false;
    reply_active_ = true;
    reply_session_ = session_id;
    reply_turn_ = event.turn_id;
    return true;
}

bool RealtimeAgentBridge::finalize_turn(RealtimeSessionId session_id,
                                        RealtimeTurnId turn_id) noexcept {
    const bool same_turn = reply_active_ && reply_session_ == session_id &&
                           reply_turn_ == turn_id;
    if (same_turn) {
        if (!record_turn()) {
            return false;
        }
    }
    reply_active_ = false;
    reply_.clear();
    reply_overflow_ = false;
    deferred_completion_ = false;
    return true;
}

bool RealtimeAgentBridge::record_turn() noexcept {
    if (bound_task_ == 0) {
        return true;
    }
    // Never persist a reply that exceeded the bounded buffer: a truncated
    // assistant turn in long-term memory is worse than no entry. The user
    // transcript is already recorded, so the turn still exists.
    if (!reply_.empty() && !reply_overflow_) {
        MemoryEntry entry;
        entry.role = MemoryRole::agent;
        // Shares the user entry's turn id (correlation only, not a dedupe key).
        entry.event_id = turn_memory_id_;
        entry.timestamp_ms = wall_ms_;
        entry.retention = retention_;
        entry.sync = sync_;
        if (!assign_truncated(entry.text, reply_.c_str(), reply_.size())) {
            last_error_ = true;
            return false;
        }
        // Agent text is never a protected fact even if the user turn was.
        entry.protected_fact = false;
        if (!memory_.remember(bound_task_, entry)) {
            last_error_ = true;
            return false;
        }
        ++replies_recorded_;
    }
    if (publisher_ != nullptr && reply_active_ && !reply_.empty() &&
        !reply_overflow_) {
        AgentResponse response;
        response.task_id = bound_task_;
        response.event_id = turn_memory_id_;
        if (!assign_truncated(response.text, reply_.c_str(), reply_.size())) {
            last_error_ = true;
            return false;
        }
        if (!publisher_->publish(response)) {
            last_error_ = true;
            return false;
        }
    }
    if (!tasks_.record_turn(bound_task_, wall_ms_)) {
        last_error_ = true;
        return false;
    }
    return true;
}

bool RealtimeAgentBridge::submit_tool_call(const RealtimeEvent& event,
                                           std::uint32_t now_ms) noexcept {
    if (tools_ == nullptr) {
        last_error_ = true;
        return false;
    }
    if (tool_pending_) {
        // Cannot run two tools concurrently; surface the backpressure rather
        // than dropping the second call.
        last_error_ = true;
        return false;
    }
    ToolRequest request;
    request.name = event.tool_name;
    request.args = event.tool_args;
    if (!tool_catalog_loaded_) {
        if (!tools_->describe(tool_catalog_) ||
            tool_catalog_.count > tool_catalog_.items.size()) {
            tool_catalog_ = ToolCatalog{};
            last_error_ = true;
            return false;
        }
        tool_catalog_loaded_ = true;
    }
    if (tool_catalog_.count > 0) {
        const ToolDescriptor* tool = tool_catalog_.find(request.name);
        if (tool == nullptr) {
            return refuse_tool_call(event, "unknown tool");
        }
        if (tool->user_only) {
            return refuse_tool_call(event, "tool not available to the model");
        }
    }
    const ToolVerdict verdict = tool_policy_ == nullptr
                                    ? ToolVerdict::allow
                                    : tool_policy_->check(request, ToolOrigin::realtime);
    if (verdict != ToolVerdict::allow) {
        return refuse_tool_call(event, verdict == ToolVerdict::ask ? "tool needs approval"
                                                                   : "tool denied by policy");
    }
    if (!tools_->submit(request, tool_request_)) {
        // Tell the realtime turn the tool failed instead of tearing down the
        // session; only an unrecoverable transport/backend failure should.
        tool_session_ = event.session_id;
        tool_turn_ = event.turn_id;
        tool_call_ = event.call_id;
        Text failed;
        failed.assign("tool failed");
        return return_tool_result(failed);
    }
    tool_pending_ = true;
    tool_started_ms_ = now_ms;
    tool_session_ = event.session_id;
    tool_turn_ = event.turn_id;
    tool_call_ = event.call_id;
    ++tool_calls_forwarded_;
    return true;
}

bool RealtimeAgentBridge::refuse_tool_call(const RealtimeEvent& event,
                                           const char* reason) noexcept {
    // Answer the call so the realtime response can still complete.
    tool_session_ = event.session_id;
    tool_turn_ = event.turn_id;
    tool_call_ = event.call_id;
    ++tool_calls_denied_;
    Text refused;
    refused.assign(reason);
    return return_tool_result(refused);
}

bool RealtimeAgentBridge::poll_tool_result(std::uint32_t now_ms) noexcept {
    Text result;
    const PollStatus status = tools_->poll(tool_request_, result);
    if (status == PollStatus::pending) {
        if (!wait_expired(tool_started_ms_, now_ms)) {
            return true;
        }
        // Release the executor and answer the model so its response, which
        // cannot complete while a tool result is owed, can proceed.
        tools_->cancel(tool_request_);
        tool_pending_ = false;
        ++tool_timeouts_;
        Text timed_out;
        timed_out.assign("tool timed out");
        return return_tool_result(timed_out);
    }
    if (status == PollStatus::failed) {
        // The executor reported a tool failure: answer the call (the realtime
        // response can then finish) instead of failing the whole bridge.
        tool_pending_ = false;
        Text failed;
        failed.assign("tool failed");
        return return_tool_result(failed);
    }
    tool_pending_ = false;
    return return_tool_result(result);
}

bool RealtimeAgentBridge::return_tool_result(const Text& result) noexcept {
    const RealtimeResult submitted = session_.submit_tool_result(
        tool_session_, tool_turn_, tool_call_, result);
    if (submitted != RealtimeResult::accepted) {
        last_error_ = true;
        return false;
    }
    return true;
}

}  // namespace agent
