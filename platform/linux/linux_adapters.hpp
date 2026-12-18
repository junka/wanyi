#pragma once

#include "agent/agent_core.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <iosfwd>

namespace agent::linux_port {

class FixedEventQueue final : public IEventQueue {
public:
    static constexpr std::size_t kCapacity = 16;

    bool try_push(const AgentEvent& event) noexcept;
    bool try_pop(AgentEvent& event) noexcept override;
    std::size_t size() const noexcept { return size_; }

private:
    std::array<AgentEvent, kCapacity> events_{};
    std::size_t head_ = 0;
    std::size_t size_ = 0;
};

class LinuxAgentStore final : public ITaskSnapshotStore, public ITaskMemory {
public:
    static constexpr std::size_t kRecentCapacity = 12;
    static constexpr std::size_t kProtectedCapacity = 8;
    static constexpr std::size_t kArchiveCapacity = 32;

    bool save(const TaskSnapshot& snapshot) noexcept override;
    bool load(TaskId id, TaskSnapshot& snapshot) noexcept override;
    bool list_suspended(TaskSnapshotList& snapshots) noexcept override;
    bool allocate_task_id(TaskId& id) noexcept override;
    bool load_active(TaskSnapshot& snapshot, bool& found) noexcept override;
    bool erase(TaskId id) noexcept override;

    bool recall(TaskId task_id,
                const Text& query,
                MemoryContext& context) noexcept override;
    bool remember(TaskId task_id, const MemoryEntry& entry) noexcept override;
    bool archive_before_compression(TaskId task_id) noexcept override;
    bool search_archive(TaskId task_id,
                       const Text& query,
                       ArchiveResults& results) noexcept override;
    bool apply_compression(TaskId task_id,
                           const MemoryText& recent) noexcept override;
    bool erase_task(TaskId task_id) noexcept override;
    FactInvalidation invalidate_fact(TaskId task_id,
                                     const Text& match,
                                     std::uint64_t at_ms) noexcept override;
    bool recall_user_facts(MemoryText& user_facts, bool& truncated) noexcept override;
    bool replace_user_facts(const MemoryText& user_facts) noexcept override;
    bool promote_user_fact(TaskId task_id,
                           const Text& match,
                           std::uint64_t at_ms) noexcept override;
    std::size_t user_fact_count() noexcept override;

    std::size_t archive_size(TaskId task_id) const noexcept;

private:
    struct TaskData {
        bool occupied = false;
        TaskSnapshot snapshot;
        std::array<MemoryEntry, kRecentCapacity> recent{};
        std::size_t recent_next = 0;
        std::size_t recent_size = 0;
        std::array<MemoryEntry, kProtectedCapacity> protected_entries{};
        std::size_t protected_size = 0;
        MemoryText compacted_recent;
        bool has_compacted_recent = false;
    };

    struct ArchivedEntry {
        TaskId task_id = 0;
        ArchiveHit hit;
    };

    struct UserFact {
        TaskId task_id = 0;
        Text text;
    };

    TaskData* find_task(TaskId id) noexcept;
    const TaskData* find_task(TaskId id) const noexcept;
    TaskData* allocate_task(TaskId id) noexcept;
    bool archive_entry(TaskId task_id, const MemoryEntry& entry) noexcept;

    std::array<TaskData, kTaskCatalogCapacity> tasks_{};
    std::array<ArchivedEntry, kArchiveCapacity> archive_{};
    std::size_t archive_size_ = 0;
    ArchiveId next_archive_id_ = 1;
    TaskId next_task_id_ = 1;
    static constexpr std::size_t kUserFactCapacity = 16;
    std::array<UserFact, kUserFactCapacity> user_facts_{};
    std::size_t user_fact_size_ = 0;
    MemoryText user_profile_;
};

// Deterministic verification backends host several in-flight requests so the
// core can run concurrent turns. Production ports should size this to their own
// worker/queue capacity and honor the same contract: a request id identifies one
// in-flight job and poll() must never fabricate a result for an unknown id.
constexpr std::size_t kMaxInFlightRequests = 4;

class StubTaskRouter final : public ITaskRouter {
public:
    bool submit(const TaskRouteRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, TaskRouteDecision& decision) noexcept override;
    void cancel(RequestId id) noexcept override;
    // Most recently submitted request (kept for diagnostics/tests).
    const TaskRouteRequest& last_request() const noexcept { return last_request_; }

private:
    struct Pending {
        RequestId id = 0;
        TaskRouteRequest request;
        bool active = false;
        std::uint8_t polls_remaining = 0;
    };

    std::array<Pending, kMaxInFlightRequests> pending_{};
    TaskRouteRequest last_request_;
    RequestId next_id_ = 0;
};

class ApproxTokenCounter final : public ITokenCounter {
public:
    bool count(const TaskSnapshot& task,
               const AgentEvent& event,
               const MemoryContext& memory,
               std::uint32_t& tokens) noexcept override;
};

class BoundedExtractiveCompressor final : public IContextCompressor {
public:
    bool submit(const ContextCompressionRequest& request,
                RequestId& id) noexcept override;
    PollStatus poll(RequestId id, ContextCompressionResult& result) noexcept override;
    void cancel(RequestId id) noexcept override;
    std::uint32_t last_target_tokens() const noexcept { return last_target_tokens_; }
    std::size_t submission_count() const noexcept { return submission_count_; }

private:
    struct Pending {
        RequestId id = 0;
        ContextCompressionRequest request;
        bool active = false;
        std::uint8_t polls_remaining = 0;
    };

    std::array<Pending, kMaxInFlightRequests> pending_{};
    RequestId next_id_ = 0;
    std::uint32_t last_target_tokens_ = 0;
    std::size_t submission_count_ = 0;
};

class StubInferenceEngine final : public IInferenceEngine {
public:
    bool submit(const InferenceRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override;
    void cancel(RequestId id) noexcept override;
    const InferenceRequest& last_request() const noexcept { return last_request_; }

private:
    struct Pending {
        RequestId id = 0;
        InferenceRequest request;
        bool active = false;
        std::uint8_t polls_remaining = 0;
    };

    std::array<Pending, kMaxInFlightRequests> pending_{};
    InferenceRequest last_request_;
    RequestId next_id_ = 0;
};

class LoopbackNetworkClient final : public INetworkClient {
public:
    bool submit(const RemoteRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, Text& response) noexcept override;
    void cancel(RequestId id) noexcept override;

private:
    struct Pending {
        RequestId id = 0;
        RemoteRequest request;
        bool active = false;
        std::uint8_t polls_remaining = 0;
    };

    std::array<Pending, kMaxInFlightRequests> pending_{};
    RequestId next_id_ = 0;
};

class DemoToolExecutor final : public ISystemToolExecutor {
public:
    // echo (model-callable) and sensor_alert (user_only: rule engine only).
    bool describe(ToolCatalog& catalog) noexcept override;
    bool submit(const ToolRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, Text& result) noexcept override;
    void cancel(RequestId id) noexcept override;

private:
    struct Pending {
        RequestId id = 0;
        ToolRequest request;
        bool active = false;
        std::uint8_t polls_remaining = 0;
    };

    std::array<Pending, kMaxInFlightRequests> pending_{};
    RequestId next_id_ = 0;
};

// Fixed table of per-tool verdicts; tools not listed get the fallback, which
// defaults to deny so a new tool is never runnable by accident.
class StaticToolPolicy final : public IToolPolicy {
public:
    static constexpr std::size_t kCapacity = 8;

    explicit StaticToolPolicy(ToolVerdict fallback = ToolVerdict::deny) noexcept
        : fallback_(fallback) {}
    // Add or replace a rule; false when the table is full or the name too long.
    bool set(const char* name, ToolVerdict verdict) noexcept;
    ToolVerdict check(const ToolRequest& request, ToolOrigin origin) noexcept override;

private:
    struct Rule {
        ToolName name;
        ToolVerdict verdict = ToolVerdict::deny;
    };
    std::array<Rule, kCapacity> rules_{};
    std::size_t count_ = 0;
    ToolVerdict fallback_;
};

// Deterministic sub-agent stub: returns "sub-agent: <prompt>" after one
// pending poll. Holds several in-flight requests like the other stubs.
class StubSubAgentRunner final : public ISubAgentRunner {
public:
    bool submit(const SubAgentRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, Text& result) noexcept override;
    void cancel(RequestId id) noexcept override;
    const SubAgentRequest& last_request() const noexcept { return last_request_; }

private:
    struct Pending {
        RequestId id = 0;
        SubAgentRequest request;
        bool active = false;
        std::uint8_t polls_remaining = 0;
    };
    std::array<Pending, kMaxInFlightRequests> pending_{};
    SubAgentRequest last_request_;
    RequestId next_id_ = 0;
};

// Deterministic curator stub: rewrites the facts to a bounded profile of at
// most target_bytes bytes (keeps head lines) and reports changed when the
// text differs.
class StubMemoryCurator final : public IMemoryCurator {
public:
    bool submit(const MemoryConsolidationRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, MemoryConsolidationResult& result) noexcept override;
    void cancel(RequestId id) noexcept override;

private:
    struct Pending {
        RequestId id = 0;
        MemoryConsolidationRequest request;
        bool active = false;
        std::uint8_t polls_remaining = 0;
    };
    std::array<Pending, kMaxInFlightRequests> pending_{};
    RequestId next_id_ = 0;
};

// One line per trace event, e.g. for the demo's --trace.
class StreamTracer final : public IAgentTracer {
public:
    explicit StreamTracer(std::ostream& stream) noexcept : stream_(stream) {}
    void on_trace(const TraceEvent& event) noexcept override;

private:
    std::ostream& stream_;
};

class StreamOutput final : public IAgentOutput {
public:
    explicit StreamOutput(std::ostream& stream) noexcept : stream_(stream) {}
    bool publish(const AgentResponse& response) noexcept override;

private:
    std::ostream& stream_;
};

}  // namespace agent::linux_port
