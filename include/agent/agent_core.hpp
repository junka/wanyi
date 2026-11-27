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

// Bound the model-driven tool loop. After each tool result the core asks the
// model again; a turn that wants more than max_tool_steps tool calls fails.
// Values above kToolStepCapacity are clamped; 0 forbids model tool calls
// (rule-engine tool calls are unaffected).
// Name of the built-in memory tool (see AgentCore::set_memory_tools). It is
// reserved: an executor tool with the same name is shadowed while enabled.
constexpr const char* kRememberFactTool = "remember_fact";
constexpr const char* kInvalidateFactTool = "invalidate_fact";

struct AgentLimits {
    std::uint8_t max_tool_steps = kToolStepCapacity;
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
              IToolPolicy* tool_policy = nullptr) noexcept;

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
    // Offer the model the built-in memory tools (no turn in flight). remember_fact
    // stores its argument as a protected fact of the turn's task, with the
    // event's retention and sync scope; invalidate_fact marks a protected
    // fact as no longer true (ITaskMemory::invalidate_fact) rather than
    // deleting it. Both pass the same catalog and policy checks as any tool.
    // Off by default: the platform decides whether the model may write
    // long-lived memory.
    bool set_memory_tools(bool enabled) noexcept;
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
    TaskId turn_task(std::size_t index) const noexcept {
        return index < turns_.size() && turns_[index].in_use ? turns_[index].task_id : 0;
    }
    const TaskStack& tasks() const noexcept { return tasks_; }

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
        bool wait_started_valid = false;
        std::uint32_t wait_started_ms = 0;

        // Per-turn backend request objects, kept with the turn so concurrent
        // turns never share scratch state.
        InferenceRequest inference_request;
        RemoteRequest remote_request;
        ContextCompressionRequest compression_request;
    };

    std::size_t allocate_turn() noexcept;
    void release_turn(std::size_t index) noexcept;
    TickResult advance_all() noexcept;
    TickResult step_turn(std::size_t index) noexcept;
    TickResult enter_wait(std::size_t index, AgentState state) noexcept;
    void trace(std::size_t index, TraceKind kind,
               TraceOutcome outcome = TraceOutcome::none,
               const char* detail = nullptr, const ToolName* tool = nullptr,
               bool flag = false) noexcept;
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
    // Task ids with a turn still awaiting a backend result, so a task switch
    // does not suspend them.
    std::size_t collect_live_tasks(TaskId* out, std::size_t capacity) const noexcept;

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
    IToolSelector* tool_selector_ = nullptr;
    IAgentTracer* tracer_ = nullptr;

    std::uint32_t now_ms_ = 0;
    bool clock_valid_ = false;
};

}  // namespace agent
