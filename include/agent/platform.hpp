#pragma once

#include "agent/types.hpp"

namespace agent {

enum class PollStatus : std::uint8_t {
    pending,
    ready,
    failed,
};

class IEventQueue {
public:
    virtual ~IEventQueue() = default;
    virtual bool try_pop(AgentEvent& event) noexcept = 0;
};

class ITaskSnapshotStore {
public:
    virtual ~ITaskSnapshotStore() = default;
    // Store value snapshots; implementations may persist them across restarts.
    virtual bool save(const TaskSnapshot& snapshot) noexcept = 0;
    virtual bool load(TaskId id, TaskSnapshot& snapshot) noexcept = 0;
    virtual bool list_snapshots(TaskSnapshotList& snapshots) noexcept = 0;
};

class ITaskRouter {
public:
    virtual ~ITaskRouter() = default;
    // Copy request data before returning; semantic classification belongs here.
    virtual bool submit(const TaskRouteRequest& request, RequestId& id) noexcept = 0;
    virtual PollStatus poll(RequestId id, TaskRouteDecision& decision) noexcept = 0;
    // Abandon an in-flight request: release its resources and make later
    // poll(id) calls report failed. Must be idempotent and ignore unknown ids.
    // The default is a no-op for backends that cannot reclaim work; such
    // backends must still bound how long an abandoned job holds resources.
    virtual void cancel(RequestId id) noexcept { (void)id; }
};

class ITaskMemory {
public:
    virtual ~ITaskMemory() = default;

    // Tick-time operations must be bounded and non-blocking.
    // Recall should prioritize newest turns, set recent_truncated when needed,
    // and fail rather than omit a protected fact.
    virtual bool recall(TaskId task_id,
                        const Text& query,
                        MemoryContext& context) noexcept = 0;
    // archive_allowed records must be durably appended before this returns.
    virtual bool remember(TaskId task_id, const MemoryEntry& entry) noexcept = 0;

    // Archive only records whose retention policy allows it; protected facts
    // remain available in working context even when archival is not allowed.
    virtual bool archive_before_compression(TaskId task_id) noexcept = 0;
    virtual bool search_archive(TaskId task_id,
                               const Text& query,
                               ArchiveResults& results) noexcept = 0;
    virtual bool apply_compression(TaskId task_id,
                                   const MemoryText& recent) noexcept = 0;
};

class ITokenCounter {
public:
    virtual ~ITokenCounter() = default;
    // Include fixed prompts and tool schemas; max_tokens is the usable input
    // budget after the caller reserves output capacity.
    virtual bool count(const TaskSnapshot& task,
                       const AgentEvent& event,
                       const MemoryContext& memory,
                       std::uint32_t& tokens) noexcept = 0;
};

class IContextCompressor {
public:
    virtual ~IContextCompressor() = default;
    // Copy input before returning. Protected facts are supplied separately and
    // must not be rewritten or discarded by the compressor.
    virtual bool submit(const ContextCompressionRequest& request,
                        RequestId& id) noexcept = 0;
    virtual PollStatus poll(RequestId id,
                            ContextCompressionResult& result) noexcept = 0;
    // Abandon an in-flight request: release its resources and make later
    // poll(id) calls report failed. Must be idempotent and ignore unknown ids.
    // The default is a no-op for backends that cannot reclaim work; such
    // backends must still bound how long an abandoned job holds resources.
    virtual void cancel(RequestId id) noexcept { (void)id; }
};

class IInferenceEngine {
public:
    virtual ~IInferenceEngine() = default;
    // A backend must copy request data before submit returns; poll must not block.
    virtual bool submit(const InferenceRequest& request, RequestId& id) noexcept = 0;
    virtual PollStatus poll(RequestId id, AgentDecision& decision) noexcept = 0;
    // Abandon an in-flight request: release its resources and make later
    // poll(id) calls report failed. Must be idempotent and ignore unknown ids.
    // The default is a no-op for backends that cannot reclaim work; such
    // backends must still bound how long an abandoned job holds resources.
    virtual void cancel(RequestId id) noexcept { (void)id; }
};

class INetworkClient {
public:
    virtual ~INetworkClient() = default;
    // A backend must copy request data before submit returns; poll must not block.
    virtual bool submit(const RemoteRequest& request, RequestId& id) noexcept = 0;
    virtual PollStatus poll(RequestId id, Text& response) noexcept = 0;
    // Abandon an in-flight request: release its resources and make later
    // poll(id) calls report failed. Must be idempotent and ignore unknown ids.
    // The default is a no-op for backends that cannot reclaim work; such
    // backends must still bound how long an abandoned job holds resources.
    virtual void cancel(RequestId id) noexcept { (void)id; }
};

class ISystemToolExecutor {
public:
    virtual ~ISystemToolExecutor() = default;
    // Long-running tools should use submit/poll rather than block the Agent task.
    virtual bool submit(const ToolRequest& request, RequestId& id) noexcept = 0;
    virtual PollStatus poll(RequestId id, Text& result) noexcept = 0;
    // Abandon an in-flight request: release its resources and make later
    // poll(id) calls report failed. Must be idempotent and ignore unknown ids.
    // The default is a no-op for backends that cannot reclaim work; such
    // backends must still bound how long an abandoned job holds resources.
    virtual void cancel(RequestId id) noexcept { (void)id; }
};

class IRuleEngine {
public:
    virtual ~IRuleEngine() = default;
    virtual bool evaluate(const AgentEvent& event, AgentDecision& decision) noexcept = 0;
};

class IAgentOutput {
public:
    virtual ~IAgentOutput() = default;
    virtual bool publish(const AgentResponse& response) noexcept = 0;
};

}  // namespace agent
