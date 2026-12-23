#pragma once

#include "agent/platform.hpp"
#include "agent/task_stack.hpp"

#include <array>
#include <cstddef>

namespace agent {

enum class AgentState : std::uint8_t {
    idle,
    waiting_task_route,
    waiting_compression,
    waiting_inference,
    waiting_network,
    waiting_tool,
    // A tool call needs a person's confirmation (no backend in flight).
    waiting_approval,
    // A delegate_agent sub-agent is running (no parent backend in flight).
    waiting_sub_agent,
};

enum class TickResult : std::uint8_t {
    idle,
    progress,
    waiting,
    error,
};

enum class TraceKind : std::uint8_t {
    turn_started,       // an event was taken from the queue
    wait_started,       // a backend request was submitted (state says which)
    wait_ended,         // that wait resolved; outcome says how
    tool_step,          // a model tool call finished (tool, failed)
    approval_requested, // tool awaits a person (tool)
    approval_resolved,  // approved says the answer; detail is set on expiry
    turn_finished,      // a reply or clarification was published
    turn_failed,        // an error response was published (detail)
    retry_scheduled,    // a failed stage will be retried (state names the stage)
    retry_stopped,      // retries exhausted; the turn ends in an error (detail)
    session_decision,   // implicit session management chose a task (detail)
};

enum class TraceOutcome : std::uint8_t {
    none,
    ready,
    failed,
    timed_out,
    cancelled,
};

// One observation. Pointers and references are valid only during the call.
struct TraceEvent {
    TraceKind kind = TraceKind::turn_started;
    AgentState state = AgentState::idle;
    TraceOutcome outcome = TraceOutcome::none;
    std::uint32_t event_id = 0;
    TaskId task_id = 0;
    RequestId request_id = 0;
    // The tick(now_ms) clock, when the current tick has one.
    std::uint32_t now_ms = 0;
    bool clock_valid = false;
    bool failed = false;
    bool approved = false;
    const ToolName* tool = nullptr;
    const char* detail = nullptr;
};

const char* to_string(AgentState state) noexcept;
const char* to_string(TraceKind kind) noexcept;
const char* to_string(TraceOutcome outcome) noexcept;

// Observability hook (spans/metrics/logs are the platform's choice, after
// the per-step spans of agent SDK tracers). Called synchronously from tick()
// and friends: must be bounded, must not block and must not call back into
// AgentCore.
class IAgentTracer {
public:
    virtual ~IAgentTracer() = default;
    virtual void on_trace(const TraceEvent& event) noexcept = 0;
};

// Bound how long one backend wait (route, compression, inference, network or
// tool) may stay pending. Measured with the caller-supplied monotonic clock of
// tick(now_ms); 0 disables the limit. The legacy tick() overload never times
// out because it has no clock.
struct AgentTimeouts {
    std::uint32_t wait_timeout_ms = 0;
    // How long a tool approval may wait for a person; 0 waits forever. Expiry
    // counts as a denial. Also measured with the tick(now_ms) clock.
    std::uint32_t approval_timeout_ms = 0;
};

// Name of the built-in memory tool (see AgentCore::set_memory_tools). It is
// reserved: an executor tool with the same name is shadowed while enabled.
constexpr const char* kRememberFactTool = "remember_fact";
constexpr const char* kInvalidateFactTool = "invalidate_fact";
// Built-in tool that hands a bounded sub-task to a specialist agent
// (ISubAgentRunner); enabled by set_delegation_tools(true).
constexpr const char* kDelegateAgentTool = "delegate_agent";

struct AgentLimits {
    // Bound the model-driven tool loop. After each tool result the core asks
    // the model again; a turn that wants more than max_tool_steps tool calls
    // fails. Values above kToolStepCapacity are clamped; 0 forbids model tool
    // calls (rule-engine tool calls are unaffected).
    std::uint8_t max_tool_steps = kToolStepCapacity;
    // Automatic retries of a failed/timed-out backend stage within one turn,
    // before the turn gives up (0 disables automatic retry). After this many
    // failed attempts the optional IRetryAdvisor decides whether to grant
    // another bounded round or stop with a user-facing message. Values above
    // 254 are clamped to 254 so the uint8_t attempt counter can never saturate
    // into an unbounded retry loop.
    std::uint8_t max_retries = 0;
    // Extra retry rounds one turn may receive from IRetryAdvisor.
    std::uint8_t max_advisor_rounds = 1;
    // Retry backoff: the n-th retry of a stage waits base * 2^(n-1), capped at
    // max. The wait is measured on the tick(now_ms) clock; the clockless
    // tick() retries immediately. 0 base retries on the next tick.
    std::uint32_t retry_backoff_ms = 0;
    std::uint32_t retry_backoff_max_ms = 0;
};

// Implicit session management. AgentCore already keeps one continuous user
// conversation across internal tasks; this policy lets the core decide by
// itself - before asking the task router - whether a message starts a fresh
// session (new) and whether the active session should fold its history first
// (compact). Resuming a suspended task remains the router's/hint's decision;
// cross-session user facts (ITaskMemory::recall_user_facts) keep the whole
// experience continuous without exposing sessions to the user. 0 disables
// each rule.
struct SessionPolicy {
    // Start a new task automatically when the active task has not been
    // touched for this much wall-clock time (event.timestamp_ms minus the
    // active task's updated_at_ms).
    std::uint64_t new_session_gap_ms = 0;
    // Compact the active task in place (proactive compression) on every Nth
    // completed turn when the router keeps the active task; requires a
    // compressor. 0 disables.
    std::uint32_t compact_after_turns = 0;
};

// Idle-time user memory consolidation settings.
struct ConsolidationPolicy {
    // Idle time after which one consolidation run is started (tick(now_ms));
    // 0 disables automatic consolidation.
    std::uint32_t idle_delay_ms = 0;
    // Minimum time between two runs (the previous run's start to the next).
    std::uint32_t min_interval_ms = 0;
    // Soft byte cap handed to IMemoryCurator.
    std::uint32_t target_bytes = 0;
};

class AgentCore {
public:
    // Turns run concurrently: every in-flight event owns its own task binding,
    // event, MemoryContext, tool steps and backend request objects, so a device
    // can work on several tasks at once. The count is bounded because each turn
    // pins a fixed-capacity context and a backend request slot; a new event
    // stays queued once every slot is busy.
    static constexpr std::size_t kMaxConcurrentTurns = 4;

    AgentCore(IEventQueue& events,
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
              ContextBudget context_budget = {},
              AgentTimeouts timeouts = {},
              AgentLimits limits = {},
              IToolPolicy* tool_policy = nullptr,
              ISubAgentRunner* sub_agents = nullptr,
              IRetryAdvisor* retry_advisor = nullptr,
              IMemoryCurator* memory_curator = nullptr,
              ConsolidationPolicy consolidation = {},
              SessionPolicy session_policy = {}) noexcept;

    // Advance without a clock; backend waits never time out.
    TickResult tick() noexcept;
    // Advance with a monotonic millisecond clock (wrap-safe). A wait that
    // stays pending for at least wait_timeout_ms is cancelled on the backend
    // and reported as an error response.
    TickResult tick(std::uint32_t now_ms) noexcept;
    // Abandon every in-flight turn: cancel each backend request, publish an
    // error response for each event, and free the slots. Returns false when no
    // turn is in flight. Must not be called concurrently with tick().
    bool cancel_turn() noexcept;
    // Answer the pending approval_request (the first turn awaiting approval).
    // Approved runs the tool; denied reports it to the model as a failed step
    // (or fails a rule-engine turn). Returns false when no approval is pending.
    // Same thread as tick().
    bool resolve_approval(bool approved) noexcept;
    // Answer the approval request of one specific event (event_id, as given in
    // the approval_request response). Returns false when that event is not
    // awaiting approval. Lets concurrent turns be approved independently.
    bool resolve_approval(std::uint32_t event_id, bool approved) noexcept;
    // Every turn currently awaiting approval, oldest turn slot first: its
    // event id and tool call. Returns false when none is pending. Count is
    // capped at capacity; the core has at most kMaxConcurrentTurns.
    struct PendingApproval {
        std::uint32_t event_id = 0;
        TaskId task_id = 0;
        ToolRequest request;
    };
    bool pending_approvals(PendingApproval* out, std::size_t capacity,
                           std::size_t& count) const noexcept;
    // Offer the model the built-in memory tools (no turn in flight). remember_fact
    // stores its argument as a protected fact of the turn's task, with the
    // event's retention and sync scope; invalidate_fact marks a protected
    // fact as no longer true (ITaskMemory::invalidate_fact) rather than
    // deleting it. Both pass the same catalog and policy checks as any tool.
    // Off by default: the platform decides whether the model may write
    // long-lived memory.
    bool set_memory_tools(bool enabled) noexcept;
    // Offer delegate_agent to the model (no turn in flight; requires a
    // sub-agent runner). One sub-agent call counts as one tool step.
    bool set_delegation_tools(bool enabled) noexcept;
    // Advance idle-time user memory consolidation using the tick(now_ms)
    // clock. Called automatically from tick(now_ms) when a curator is attached
    // and ConsolidationPolicy::idle_delay_ms is non-zero; also callable
    // directly (returns false when there is nothing to start). Runs only
    // while no turn and no consolidation is in flight.
    bool start_consolidation() noexcept;
    // Set the wall clock (Unix ms) included in consolidation requests.
    void set_wall_clock_ms(std::uint64_t wall_ms) noexcept { wall_ms_ = wall_ms; }
    // The tools the model may call: the executor's catalog plus enabled
    // built-ins. Inference adapters build their tool declarations from it.
    bool model_tool_catalog(ToolCatalog& catalog) noexcept;
    // Narrow the tools offered each turn (no turn in flight; nullptr offers all).
    bool set_tool_selector(IToolSelector* selector) noexcept;
    // Re-read the executor's tool catalog (no turn in flight), e.g. after a
    // peripheral that adds tools is attached. Loaded lazily otherwise.
    bool refresh_tool_catalog() noexcept;
    // The tool call awaiting approval, or nullptr.
    const ToolRequest* pending_approval() const noexcept;
    bool restore_task(TaskId id) noexcept;
    // Re-adopt the task the store marks active (call once at startup).
    bool restore_active_task() noexcept;
    // Erase a task's memory, archive and snapshot. Only with no turn in flight.
    // Memory goes first so a failure never leaves records without their task.
    bool erase_task(TaskId id) noexcept;
    // Turn cloud backup on or off for a task (no turn in flight). Records sync
    // only when both the task and the record are SyncScope::cloud.
    bool set_task_sync_scope(TaskId id, SyncScope scope) noexcept;
    // Observe the core (nullptr disables). May be changed at any time from
    // the tick() thread.
    void set_tracer(IAgentTracer* tracer) noexcept { tracer_ = tracer; }
    // Representative state: the state of the first in-flight turn, or idle
    // when no turn is running. Inspect a specific slot with turn_state().
    AgentState state() const noexcept;
    std::size_t active_turns() const noexcept { return turn_count_; }
    // State of one turn slot; idle when the slot is unused. Useful for tests
    // and diagnostics, not for driving control flow.
    AgentState turn_state(std::size_t index) const noexcept {
        return index < turns_.size() ? turns_[index].state : AgentState::idle;
    }
    // Consecutive failed attempts of the last turn on slot index (0 = none).
    std::uint8_t turn_attempts(std::size_t index) const noexcept {
        return index < turns_.size() && turns_[index].in_use ? turns_[index].attempts : 0;
    }
    // True while an idle consolidation run is in flight.
    bool consolidation_active() const noexcept { return consolidation_active_; }
    TaskId turn_task(std::size_t index) const noexcept {
        return index < turns_.size() && turns_[index].in_use ? turns_[index].task_id : 0;
    }
    const TaskStack& tasks() const noexcept { return tasks_; }
    // Mutable access for drivers that share this stack (RealtimeAgentBridge
    // takes TaskStack&). Sharing the core's stack lets the stack's live-task
    // registry protect tasks with in-flight turns from a switch applied by
    // another driver.
    TaskStack& tasks() noexcept { return tasks_; }

private:
    struct Turn {
        bool in_use = false;
        AgentState state = AgentState::idle;
        TaskId task_id = 0;
        AgentEvent event;
        MemoryContext memory;
        ToolSteps steps;
        // The in-flight tool call came from the model (loop back to inference)
        // rather than from the rule engine (its result is the reply).
        bool tool_from_model = false;
        ToolRequest pending_tool;
        // Tools offered to the model for this turn (chosen before its first
        // inference), fixed for the turn.
        ToolCatalog offered;
        bool search_archive = false;
        Text archive_query;
        RequestId route_id = 0;
        RequestId compression_id = 0;
        RequestId request_id = 0;
        RequestId sub_agent_id = 0;
        // Session policy asked to compact the active task before this turn.
        bool force_compact = false;
        bool wait_started_valid = false;
        std::uint32_t wait_started_ms = 0;

        // Retry state for this turn.
        AgentState failed_stage = AgentState::idle;  // stage to resume after retry
        std::uint8_t attempts = 0;                   // failed attempts for the stage
        std::uint8_t extra_rounds = 0;               // rounds granted by advisor
        bool retry_waiting = false;                  // backoff armed before retrying
        bool retry_wait_valid = false;               // clock was valid when armed
        std::uint32_t retry_start_ms = 0;
        std::uint32_t retry_delay_ms = 0;
        bool exhausted = false;                      // advisor already consulted

        // Snapshot the compression result is re-counted against; the only
        // state that must survive between submit and poll (backend requests
        // are built on the stack in their submit calls -- backends copy
        // request data before returning).
        TaskSnapshot task_snapshot;
    };
    // The turn being routed has no task yet, so at most kMaxConcurrentTurns - 1
    // other turns are live when it binds a task; the active set must therefore
    // hold at least one active task per concurrent turn.
    static_assert(TaskStack::kMaxActiveTasks >= kMaxConcurrentTurns,
                  "every live turn plus a newly bound task must fit in the active set");

    std::size_t allocate_turn() noexcept;
    void release_turn(std::size_t index) noexcept;
    TickResult advance_all() noexcept;
    TickResult step_turn(std::size_t index) noexcept;
    TickResult enter_wait(std::size_t index, AgentState state) noexcept;
    void trace(std::size_t index, TraceKind kind,
               TraceOutcome outcome = TraceOutcome::none,
               const char* detail = nullptr, const ToolName* tool = nullptr,
               bool failed = false, bool approved = false) noexcept;
    RequestId current_request_id(const Turn& turn) const noexcept;
    bool wait_expired(Turn& turn, std::uint32_t limit_ms) noexcept;
    bool ensure_tool_catalog() noexcept;
    bool choose_offered_tools(Turn& turn) noexcept;
    bool is_memory_tool(const ToolName& name) const noexcept;
    TickResult run_memory_tool(std::size_t index) noexcept;
    TickResult submit_tool(std::size_t index) noexcept;
    TickResult reject_tool(std::size_t index, const char* reason) noexcept;
    TickResult request_approval(std::size_t index) noexcept;
    TickResult on_pending(std::size_t index, const char* timeout_message) noexcept;
    TickResult on_tool_result(std::size_t index, PollStatus status,
                              const Text& result) noexcept;
    void cancel_backend(Turn& turn) noexcept;
    TickResult start_next_event() noexcept;
    TickResult begin_route(std::size_t index) noexcept;
    TickResult apply_task_route(std::size_t index,
                                const TaskRouteDecision& decision) noexcept;
    TickResult prepare_task_context(std::size_t index) noexcept;
    TickResult begin_compression(std::size_t index) noexcept;
    TickResult submit_inference(std::size_t index) noexcept;
    TickResult dispatch(std::size_t index, const AgentDecision& decision) noexcept;
    TickResult finish(std::size_t index, const Text& text, bool is_error) noexcept;
    TickResult fail(std::size_t index, const char* message) noexcept;
    TickResult handle_failure(std::size_t index, const char* message, bool retryable,
                              AgentState resume_state, bool tool_step = false) noexcept;
    void notify_retry(AgentResponse& notice, const char* message) noexcept;
    TickResult schedule_retry(std::size_t index, const char* message,
                              AgentState resume_state) noexcept;
    TickResult resume_after_retry(std::size_t index, AgentState stage) noexcept;
    TickResult run_delegate_tool(std::size_t index) noexcept;
    bool finish_consolidation(const MemoryConsolidationResult& result) noexcept;
    bool poll_consolidation() noexcept;
    bool is_builtin_tool(const ToolName& name) const noexcept;
    TickResult submit_remote(std::size_t index) noexcept;
    TickResult submit_sub_agent(std::size_t index) noexcept;
    void reset_retry_stage(Turn& turn) noexcept;

    IEventQueue& events_;
    ITaskRouter& task_router_;
    ITaskMemory& memory_;
    ITokenCounter& token_counter_;
    IContextCompressor* compressor_;
    IRuleEngine& rules_;
    IAgentOutput& output_;
    IInferenceEngine* inference_;
    INetworkClient* network_;
    ISystemToolExecutor* tools_;
    TaskStack tasks_;
    ContextBudget context_budget_;
    AgentTimeouts timeouts_;
    AgentLimits limits_;
    IToolPolicy* tool_policy_;

    std::array<Turn, kMaxConcurrentTurns> turns_{};
    std::size_t turn_count_ = 0;

    ToolCatalog tool_catalog_;
    bool tool_catalog_loaded_ = false;
    bool memory_tools_ = false;
    bool delegation_tools_ = false;
    IToolSelector* tool_selector_ = nullptr;
    IAgentTracer* tracer_ = nullptr;
    ISubAgentRunner* sub_agents_;
    IRetryAdvisor* retry_advisor_;
    IMemoryCurator* memory_curator_;
    ConsolidationPolicy consolidation_;
    SessionPolicy session_policy_;

    std::uint32_t now_ms_ = 0;
    bool clock_valid_ = false;
    std::uint64_t wall_ms_ = 0;

    // Idle-time consolidation.
    bool consolidation_active_ = false;
    RequestId consolidation_id_ = 0;
    bool consolidation_wait_valid_ = false;
    std::uint32_t consolidation_wait_started_ms_ = 0;
    bool consolidation_last_valid_ = false;
    std::uint32_t consolidation_last_start_ms_ = 0;
    bool idle_since_valid_ = false;
    std::uint32_t idle_since_ms_ = 0;
};

}  // namespace agent
