#pragma once

#include "agent/platform.hpp"
#include "agent/task_stack.hpp"

namespace agent {

enum class AgentState : std::uint8_t {
    idle,
    waiting_task_route,
    waiting_compression,
    waiting_inference,
    waiting_network,
    waiting_tool,
};

enum class TickResult : std::uint8_t {
    idle,
    progress,
    waiting,
    error,
};

class AgentCore {
public:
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
              ContextBudget context_budget = {}) noexcept;

    TickResult tick() noexcept;
    bool restore_task(TaskId id) noexcept;
    AgentState state() const noexcept { return state_; }
    const TaskStack& tasks() const noexcept { return tasks_; }

private:
    TickResult start_next_event() noexcept;
    TickResult apply_task_route(const TaskRouteDecision& decision) noexcept;
    TickResult prepare_task_context() noexcept;
    TickResult begin_compression() noexcept;
    TickResult submit_inference() noexcept;
    TickResult dispatch(const AgentDecision& decision) noexcept;
    TickResult finish(const Text& text, bool is_error) noexcept;
    TickResult fail(const char* message) noexcept;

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

    AgentState state_ = AgentState::idle;
    AgentEvent current_event_;
    MemoryContext current_memory_;
    RequestId task_route_id_ = 0;
    RequestId compression_id_ = 0;
    RequestId request_id_ = 0;
    bool search_archive_ = false;
    Text archive_query_;
};

}  // namespace agent
