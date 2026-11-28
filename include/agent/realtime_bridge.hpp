#pragma once

#include "agent/platform.hpp"
#include "agent/realtime.hpp"
#include "agent/task_stack.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace agent {

// Bridges an IRealtimeSession into the task/memory domain.
//
// The realtime provider produces the reply, so this bridge deliberately does
// not submit events to AgentCore's inference path; that would answer twice.
// Instead it owns the small amount of logic the realtime flow actually needs:
//
//   * route a finalized input transcript to continue/new/resume a task
//     (asynchronously, reusing ITaskRouter and TaskStack),
//   * record the user transcript and the assistant's final text into that task
//     (once per completed turn), skipping raw media entirely,
//   * forward streaming text deltas to the app immediately,
//   * run tool_call events through the local allow-listed executor and return
//     the result to the same realtime turn keyed by call_id.
//
// SessionId/TurnId and TaskId are distinct types and are never interchanged;
// translation happens only at this boundary.
class RealtimeAgentBridge {
public:
    RealtimeAgentBridge(IRealtimeSession& session,
                        TaskStack& tasks,
                        ITaskRouter& router,
                        ITaskMemory& memory,
                        ISystemToolExecutor* tools,
                        IAgentOutput* publisher) noexcept;

    // Poll the session once and advance any work in flight. Safe to call in a
    // loop; does nothing that blocks. Returns false only on an unrecoverable
    // session/backend failure (the app should rebuild the session).
    bool pump(RealtimeSessionId session_id,
              RealtimeTurnId turn_id,
              std::uint32_t now_ms) noexcept {
        return pump(session_id, turn_id, now_ms, now_ms);
    }
    // now_ms drives wait timeouts (monotonic); wall_ms stamps the records and
    // task snapshots this pump writes (Unix ms, see AgentEvent).
    bool pump(RealtimeSessionId session_id,
              RealtimeTurnId turn_id,
              std::uint32_t now_ms,
              std::uint64_t wall_ms) noexcept;

    // Streaming output (text delta / audio) is pushed to the UI via the
    // injected callback; see IRealtimeOutputSink.
    class IOutputSink {
    public:
        virtual ~IOutputSink() = default;
        virtual bool on_text_delta(const Text& delta) noexcept = 0;
        virtual bool on_audio(const RealtimeEvent& event) noexcept = 0;
        // Bytes of this turn's streamed reply text that reached the listener
        // (spoken or shown) when the turn was interrupted. A local TTS knows
        // it exactly; provider audio can map played audio time to text. The
        // default 0 means unknown, and nothing of the reply is kept.
        virtual std::size_t heard_text_bytes(RealtimeTurnId turn_id) noexcept {
            (void)turn_id;
            return 0;
        }
    };

    // Optional; when null, deltas and audio are dropped after acknowledgement
    // rules are applied.
    void set_output_sink(IOutputSink* sink) noexcept { sink_ = sink; }

    // How finalized text is retained. Defaults to task_only: realtime text is
    // not archived and is not treated as a protected fact. The application must
    // opt in explicitly, mirroring AgentEvent's policy fields.
    void set_transcript_policy(RetentionPolicy retention,
                               bool protected_fact) noexcept {
        retention_ = retention;
        protected_fact_ = protected_fact;
    }

    // Bound each backend wait, measured with pump()'s now_ms (wrap-safe);
    // 0 (the default) disables the limit.
    //   * A route still pending at the limit is cancelled and the transcript
    //     falls back to the active task (or a new one), exactly like a
    //     clarify decision, so the turn is never lost.
    //   * A tool still pending at the limit is cancelled and "tool timed out"
    //     is returned to the realtime turn so the model can finish its reply.
    void set_wait_timeout_ms(std::uint32_t timeout_ms) noexcept {
        wait_timeout_ms_ = timeout_ms;
    }

    // Abandon all in-flight work: cancel any pending route and tool request
    // on their backends and drop buffered/deferred turn state. Call this
    // before rebuilding a session after pump() returned false so backend
    // capacity is released. Task binding and memory already written are kept.
    void reset() noexcept;

    // Whether realtime transcripts and replies may enter the cloud backup.
    // Defaults to local_only, like every other policy field.
    void set_sync_scope(SyncScope scope) noexcept { sync_ = scope; }
    // Gate tool calls with the same policy as AgentCore (nullptr allows all).
    // A realtime turn cannot pause for a person, so ask is treated as deny:
    // the session gets "tool needs approval" and the tool does not run.
    void set_tool_policy(IToolPolicy* policy) noexcept { tool_policy_ = policy; }
    // Like AgentCore, a realtime call must name a catalogued tool that is not
    // user_only when the executor declares a catalog (read on first use).

    // Diagnostics for tests and metrics.
    std::size_t transcripts_recorded() const noexcept { return transcripts_recorded_; }
    std::size_t replies_recorded() const noexcept { return replies_recorded_; }
    std::size_t tool_calls_forwarded() const noexcept { return tool_calls_forwarded_; }
    std::size_t text_deltas_forwarded() const noexcept { return text_deltas_forwarded_; }
    bool routing_pending() const noexcept { return route_pending_; }
    bool tool_pending() const noexcept { return tool_pending_; }
    std::size_t route_timeouts() const noexcept { return route_timeouts_; }
    std::size_t tool_timeouts() const noexcept { return tool_timeouts_; }
    std::size_t tool_calls_denied() const noexcept { return tool_calls_denied_; }
    TaskId bound_task() const noexcept { return bound_task_; }
    bool last_error() const noexcept { return last_error_; }

private:
    bool handle_event(const RealtimeEvent& event,
                      RealtimeSessionId session_id,
                      RealtimeTurnId turn_id,
                      std::uint32_t now_ms) noexcept;
    bool begin_route(const AgentEvent& event, std::uint32_t now_ms) noexcept;
    bool apply_route(std::uint32_t now_ms) noexcept;
    bool commit_route(TaskRouteDecision decision) noexcept;
    bool wait_expired(std::uint32_t started_ms, std::uint32_t now_ms) const noexcept;
    bool record_turn() noexcept;
    bool keep_heard_reply(const RealtimeEvent& event, RealtimeSessionId session_id) noexcept;
    bool finalize_turn(RealtimeSessionId session_id,
                       RealtimeTurnId turn_id) noexcept;
    bool submit_tool_call(const RealtimeEvent& event, std::uint32_t now_ms) noexcept;
    bool poll_tool_result(std::uint32_t now_ms) noexcept;
    bool return_tool_result(const Text& result) noexcept;
    bool effective_task(TaskId& task_id) noexcept;

    IRealtimeSession& session_;
    TaskStack& tasks_;
    ITaskRouter& router_;
    ITaskMemory& memory_;
    ISystemToolExecutor* tools_;
    IOutputSink* sink_;
    IAgentOutput* publisher_;

    // Pending transcript awaiting an async routing decision.
    RequestId route_id_ = 0;
    bool route_pending_ = false;
    std::uint32_t route_started_ms_ = 0;
    AgentEvent pending_event_;
    RealtimeSessionId pending_session_ = 0;
    RealtimeTurnId pending_turn_ = 0;
    // A transcript arrived while a route was still in flight.
    bool transcript_buffered_ = false;
    AgentEvent buffered_event_;
    RealtimeSessionId buffered_session_ = 0;
    RealtimeTurnId buffered_turn_ = 0;

    // Accumulated assistant output for the turn; only committed on completion.
    // Stored in a Text (same bound as MemoryEntry::text), so a reply that does
    // not fit is dropped rather than persisted partially.
    Text reply_;
    bool reply_overflow_ = false;
    RealtimeSessionId reply_session_ = 0;
    RealtimeTurnId reply_turn_ = 0;
    bool reply_active_ = false;

    // response_completed arrived before its transcript finished routing.
    bool deferred_completion_ = false;
    RealtimeSessionId deferred_session_ = 0;
    RealtimeTurnId deferred_turn_ = 0;

    // One local tool call in flight at a time.
    RealtimeSessionId tool_session_ = 0;
    RealtimeTurnId tool_turn_ = 0;
    RealtimeCallId tool_call_ = 0;
    RequestId tool_request_ = 0;
    bool tool_pending_ = false;
    std::uint32_t tool_started_ms_ = 0;

    std::uint32_t wait_timeout_ms_ = 0;
    std::size_t route_timeouts_ = 0;
    std::size_t tool_timeouts_ = 0;
    std::size_t tool_calls_denied_ = 0;
    IToolPolicy* tool_policy_ = nullptr;
    ToolCatalog tool_catalog_;
    bool tool_catalog_loaded_ = false;
    bool refuse_tool_call(const RealtimeEvent& event, const char* reason) noexcept;

    TaskId bound_task_ = 0;
    std::uint64_t wall_ms_ = 0;  // set by pump(); stamps persisted records
    std::uint32_t next_event_id_ = 1;
    // Monotonic id for memory entries; realtime turn ids restart per session
    // and are not unique across sessions, so they are not used as store keys.
    std::uint32_t next_memory_id_ = 1;
    // Id shared by the user and agent entries of the current routed turn.
    std::uint32_t turn_memory_id_ = 0;
    RetentionPolicy retention_ = RetentionPolicy::task_only;
    bool protected_fact_ = false;
    SyncScope sync_ = SyncScope::local_only;

    std::size_t transcripts_recorded_ = 0;
    std::size_t replies_recorded_ = 0;
    std::size_t tool_calls_forwarded_ = 0;
    std::size_t text_deltas_forwarded_ = 0;
    bool last_error_ = false;
};

}  // namespace agent
