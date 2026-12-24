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
    // The most recently updated suspended tasks, newest first, at most
    // kTaskCatalogCapacity; set truncated when more exist. Must not fail just
    // because many tasks are stored.
    virtual bool list_suspended(TaskSnapshotList& snapshots) noexcept = 0;
    // Hand out a task id never used by a stored task. Persistent stores keep
    // the counter durable so ids are not reused across restarts.
    virtual bool allocate_task_id(TaskId& id) noexcept = 0;
    // The task whose status is active, if any (found=false when none).
    // Returns false only on a storage error.
    virtual bool load_active(TaskSnapshot& snapshot, bool& found) noexcept = 0;
    // Delete a snapshot. Deleting an unknown id succeeds.
    virtual bool erase(TaskId id) noexcept = 0;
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
    // Mark one protected record of the task as no longer true, instead of
    // deleting it. The record whose text equals match wins; otherwise exactly
    // one record must contain match. It leaves protected recall (freeing its
    // quota slot) and its archive copy is stamped with at_ms. The default
    // reports unsupported.
    virtual FactInvalidation invalidate_fact(TaskId task_id,
                                             const Text& match,
                                             std::uint64_t at_ms) noexcept {
        (void)task_id;
        (void)match;
        (void)at_ms;
        return FactInvalidation::unsupported;
    }
    // Delete every memory and archive record of a task (data erasure).
    // Erasing a task with no records succeeds.
    virtual bool erase_task(TaskId task_id) noexcept = 0;

    // Cross-session user memory: durable facts about the user recalled into
    // every task (protected facts across tasks plus the consolidated profile
    // written by replace_user_facts). Bounded; set truncated when more facts
    // exist than fit. The default reports no user memory.
    virtual bool recall_user_facts(MemoryText& user_facts, bool& truncated) noexcept {
        (void)user_facts;
        truncated = false;
        return true;
    }
    // Persist the consolidated user profile produced by idle consolidation
    // (IMemoryCurator). The default reports unsupported.
    virtual bool replace_user_facts(const MemoryText& user_facts) noexcept {
        (void)user_facts;
        return false;
    }
    // Mark a protected fact as part of the long-term user profile: it is
    // recalled through recall_user_facts into every task/session, not only
    // its own. Used for `remember_fact` (a model-kept durable fact). The
    // default reports unsupported.
    virtual bool promote_user_fact(TaskId task_id,
                                   const Text& match,
                                   std::uint64_t at_ms) noexcept {
        (void)task_id;
        (void)match;
        (void)at_ms;
        return false;
    }
    // Distinct long-term facts available across sessions (for metrics/tests).
    virtual std::size_t user_fact_count() noexcept { return 0; }
};

// Raw storage behind the core's tiered long-term memory (docs/architecture.md
// "long-term memory"): line-oriented read/write plus a replace-on-save
// transaction. The core owns the format, tiers, categories and consolidation
// rules; a platform supplies only this bounded IO (a markdown file on the
// host, a flash log on a device). Every method is synchronous and bounded.
class ILongTermMemoryIo {
public:
    virtual ~ILongTermMemoryIo() = default;
    // Restart a read from the first stored line.
    virtual bool rewind() noexcept = 0;
    // Read the next raw line (no leading "- ", section headers included).
    // Returns true with eof=true at the end; false on an IO error.
    virtual bool next(MemoryLine& line, bool& eof) noexcept = 0;
    // Replace the stored content: begin_write, write each line, commit.
    virtual bool begin_write() noexcept = 0;
    virtual bool write(const MemoryLine& line) noexcept = 0;
    virtual bool commit() noexcept = 0;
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
    // Optional diagnostic for the most recent failed submit or poll (never
    // contains secrets). The core keeps its stable error text and appends
    // this detail after ": " when it is non-empty; null keeps the plain text.
    virtual const char* failure_detail() const noexcept { return nullptr; }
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
    // Declare the tools this executor runs. When the catalog is non-empty the
    // core accepts a model call only for a listed tool that is not user_only.
    // The default declares nothing, which keeps that check off.
    virtual bool describe(ToolCatalog& catalog) noexcept {
        catalog = ToolCatalog{};
        return true;
    }
    virtual PollStatus poll(RequestId id, Text& result) noexcept = 0;
    // Abandon an in-flight request: release its resources and make later
    // poll(id) calls report failed. Must be idempotent and ignore unknown ids.
    // The default is a no-op for backends that cannot reclaim work; such
    // backends must still bound how long an abandoned job holds resources.
    virtual void cancel(RequestId id) noexcept { (void)id; }
};

enum class ToolVerdict : std::uint8_t {
    allow,
    deny,
    // Run only after a person confirms (AgentCore::resolve_approval).
    ask,
};

enum class ToolOrigin : std::uint8_t {
    model,     // The inference backend chose the call.
    rule,      // The rule engine dispatched it without inference.
    realtime,  // A realtime session asked for it (cannot pause for approval).
};

// Gate checked before every tool call. Must be synchronous and bounded: a
// local rule table, not a network round trip. Deny always wins; there is no
// way for a model, rule or session to bypass the verdict.
class IToolPolicy {
public:
    virtual ~IToolPolicy() = default;
    virtual ToolVerdict check(const ToolRequest& request, ToolOrigin origin) noexcept = 0;
};

// Picks the tools to offer the model for one turn (Tool RAG, after
// TinyAgent): a small on-device model does better with a few relevant tools
// than with every tool's schema in its context. Synchronous and bounded.
// Returning false offers every available tool.
class IToolSelector {
public:
    virtual ~IToolSelector() = default;
    virtual bool select(const AgentEvent& event,
                        const ToolCatalog& available,
                        ToolCatalog& offered) noexcept = 0;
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

// --- Retry policy (automatic retry after a failed stage) -------------------

enum class RetryAction : std::uint8_t {
    // End the turn with an error response (advice message, if any, is shown).
    stop,
    // Grant one more round of automatic retries (bounded by AgentLimits).
    retry,
};

// What failed, for IRetryAdvisor. stage/error are static/owned during the call.
struct RetryContext {
    std::uint32_t event_id = 0;
    TaskId task_id = 0;
    const char* stage = nullptr;
    const char* error = nullptr;
    // Consecutive failed attempts so far, including the one that just failed.
    std::uint8_t attempts = 0;
    std::uint8_t max_auto_retries = 0;
    // Extra rounds already granted by the advisor this turn.
    std::uint8_t extra_rounds_used = 0;
};

// Decides how to proceed once automatic retries are exhausted ("optimizer").
// Synchronous and bounded; must not call back into AgentCore. `guidance`, when
// left non-empty on stop, replaces the raw error text shown to the user.
class IRetryAdvisor {
public:
    virtual ~IRetryAdvisor() = default;
    virtual RetryAction advise(const RetryContext& context, Text& guidance) noexcept = 0;
};

// --- Multi-agent delegation -------------------------------------------------

// Runs a bounded sub-task (delegate_agent built-in tool) asynchronously.
// Several sub-agents may be in flight at once (one per turn slot).
class ISubAgentRunner {
public:
    virtual ~ISubAgentRunner() = default;
    virtual bool submit(const SubAgentRequest& request, RequestId& id) noexcept = 0;
    // ready: result receives the sub-agent's bounded reply (Text capacity).
    virtual PollStatus poll(RequestId id, Text& result) noexcept = 0;
    virtual void cancel(RequestId id) noexcept { (void)id; }
};

// --- Idle-time user memory consolidation ------------------------------------

class IMemoryCurator {
public:
    virtual ~IMemoryCurator() = default;
    virtual bool submit(const MemoryConsolidationRequest& request, RequestId& id) noexcept = 0;
    virtual PollStatus poll(RequestId id, MemoryConsolidationResult& result) noexcept = 0;
    virtual void cancel(RequestId id) noexcept { (void)id; }
};

}  // namespace agent
