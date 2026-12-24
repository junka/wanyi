#pragma once

#include "agent/fixed_text.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace agent {

// Value-type capacities. The defaults are the glasses/SoC budget. A host
// build (the Linux desktop agent) compiles its own runtime with larger values
// through these macros (see platform/host, docs/host-agent.md); the core
// default and every port that does not set them stay unchanged.
#ifndef AGENT_TEXT_CAPACITY
#define AGENT_TEXT_CAPACITY 192
#endif
#ifndef AGENT_MEMORY_CONTEXT_CAPACITY
#define AGENT_MEMORY_CONTEXT_CAPACITY 512
#endif
#ifndef AGENT_TASK_TITLE_CAPACITY
#define AGENT_TASK_TITLE_CAPACITY 64
#endif
#ifndef AGENT_TASK_SUMMARY_CAPACITY
#define AGENT_TASK_SUMMARY_CAPACITY 256
#endif
#ifndef AGENT_TOOL_ARGS_CAPACITY
#define AGENT_TOOL_ARGS_CAPACITY 128
#endif
constexpr std::size_t kTextCapacity = AGENT_TEXT_CAPACITY;
constexpr std::size_t kMemoryContextCapacity = AGENT_MEMORY_CONTEXT_CAPACITY;
constexpr std::size_t kTaskTitleCapacity = AGENT_TASK_TITLE_CAPACITY;
constexpr std::size_t kTaskSummaryCapacity = AGENT_TASK_SUMMARY_CAPACITY;
constexpr std::size_t kToolNameCapacity = 32;
constexpr std::size_t kToolArgsCapacity = AGENT_TOOL_ARGS_CAPACITY;
constexpr std::size_t kTaskCatalogCapacity = 8;
constexpr std::size_t kArchiveResultsCapacity = 4;
// Tool calls the model may chain within one turn before it must reply.
#ifndef AGENT_TOOL_STEP_CAPACITY
#define AGENT_TOOL_STEP_CAPACITY 4
#endif
constexpr std::size_t kToolStepCapacity = AGENT_TOOL_STEP_CAPACITY;
// Tools in one surface's catalog. Raised from 12 to 16: the phone's executor
// carries seven (current_time, phone_lookup, copy_to_clipboard, echo,
// sensor_alert, phone_sensors, phone_maps) next to the builtin tools that
// share the budget (remember_fact, invalidate_fact, delegate_agent), and the
// Linux host agent already fills 12 with its desktop tools. The extra slots
// keep small additions from forcing tools to be merged into one
// (docs/agent-boundaries.md). Applies to every surface.
#ifndef AGENT_TOOL_CATALOG_CAPACITY
#define AGENT_TOOL_CATALOG_CAPACITY 16
#endif
constexpr std::size_t kToolCatalogCapacity = AGENT_TOOL_CATALOG_CAPACITY;
constexpr std::size_t kToolDescriptionCapacity = 128;
constexpr std::size_t kToolArgHintCapacity = 64;
// One long-term memory line: "[meta] {category} fact [used ...] [superseded ...]".
constexpr std::size_t kMemoryLineCapacity = 384;

using Text = FixedText<kTextCapacity>;
using MemoryText = FixedText<kMemoryContextCapacity>;
using TaskTitle = FixedText<kTaskTitleCapacity>;
using TaskSummary = FixedText<kTaskSummaryCapacity>;
using ToolName = FixedText<kToolNameCapacity>;
using ToolArgs = FixedText<kToolArgsCapacity>;
using ToolDescription = FixedText<kToolDescriptionCapacity>;
using ToolArgHint = FixedText<kToolArgHintCapacity>;
using MemoryLine = FixedText<kMemoryLineCapacity>;
using RequestId = std::uint32_t;
using TaskId = std::uint32_t;
using ArchiveId = std::uint32_t;

enum class TaskRouteHint : std::uint8_t {
    automatic,
    new_task,
    resume_task,
};

enum class TaskRouteAction : std::uint8_t {
    continue_active,
    new_task,
    resume_task,
    clarify,
};

enum class TaskStatus : std::uint8_t {
    active,
    suspended,
    completed,
};

enum class RetentionPolicy : std::uint8_t {
    task_only,
    archive_allowed,
};

// Whether data may leave the device for the user's cloud backup (see
// docs/cloud-sync.md). Independent of RetentionPolicy, which only governs
// local archival. The platform/input policy sets it; the core never infers it.
enum class SyncScope : std::uint8_t {
    local_only,
    cloud,
};

enum class EventKind : std::uint8_t {
    user_text,
    sensor,
};

enum class SensorCode : std::uint8_t {
    none,
    wake_word,
    gesture,
    threshold,
};

// Timestamps in events, snapshots and memory are wall-clock milliseconds
// since the Unix epoch, supplied by the platform. Persistent stores order
// tasks by them, so the clock must keep increasing across restarts. The
// AgentCore::tick(now_ms) timeout clock is separate and may be monotonic.
struct AgentEvent {
    std::uint32_t id = 0;
    std::uint64_t timestamp_ms = 0;
    EventKind kind = EventKind::user_text;
    SensorCode sensor = SensorCode::none;
    std::uint8_t importance = 0;
    TaskRouteHint task_route_hint = TaskRouteHint::automatic;
    TaskId requested_task_id = 0;
    RetentionPolicy retention = RetentionPolicy::task_only;
    SyncScope sync = SyncScope::local_only;
    bool protected_fact = false;
    bool search_archive = false;
    Text archive_query;
    Text text;
};

struct TaskSnapshot {
    TaskId id = 0;
    TaskStatus status = TaskStatus::active;
    std::uint64_t updated_at_ms = 0;
    std::uint32_t turn_count = 0;
    // Task-level cloud opt-in; its records sync only when both are cloud.
    SyncScope sync = SyncScope::local_only;
    TaskTitle title;
    TaskSummary summary;
};

struct TaskSnapshotList {
    std::array<TaskSnapshot, kTaskCatalogCapacity> items{};
    std::size_t count = 0;
    // More matching snapshots exist than fit in items.
    bool truncated = false;
};

struct TaskRouteRequest {
    AgentEvent event;
    bool has_active_task = false;
    TaskSnapshot active_task;
    TaskSnapshotList suspended_tasks;
};

struct TaskRouteDecision {
    TaskRouteAction action = TaskRouteAction::continue_active;
    TaskId task_id = 0;
    bool search_archive = false;
    Text archive_query;
    Text clarification;
    TaskTitle new_task_title;
};

enum class MemoryRole : std::uint8_t {
    user,
    agent,
    // A fact the model chose to keep (AgentCore memory tools); always protected.
    fact,
};

inline const char* memory_role_name(MemoryRole role) noexcept {
    switch (role) {
        case MemoryRole::user:
            return "user";
        case MemoryRole::agent:
            return "agent";
        case MemoryRole::fact:
            return "fact";
    }
    return "agent";
}

struct MemoryEntry {
    MemoryRole role = MemoryRole::user;
    std::uint32_t event_id = 0;
    std::uint64_t timestamp_ms = 0;
    std::uint8_t importance = 0;
    RetentionPolicy retention = RetentionPolicy::task_only;
    SyncScope sync = SyncScope::local_only;
    bool protected_fact = false;
    Text text;
};

struct ArchiveHit {
    ArchiveId id = 0;
    std::uint32_t event_id = 0;
    std::uint64_t timestamp_ms = 0;
    MemoryRole role = MemoryRole::user;
    // Non-zero once the fact was marked no longer true (wall-clock ms); the
    // archive keeps it as history of what was believed and when.
    std::uint64_t invalidated_at_ms = 0;
    Text text;
};

enum class FactInvalidation : std::uint8_t {
    invalidated,
    not_found,
    // Several protected facts match and none equals the text exactly.
    ambiguous,
    unsupported,
    failed,
};

struct ArchiveResults {
    std::array<ArchiveHit, kArchiveResultsCapacity> items{};
    std::size_t count = 0;
};

struct MemoryContext {
    TaskSummary summary;
    MemoryText recent;
    MemoryText protected_facts;
    MemoryText archive;
    bool recent_truncated = false;
    // Durable facts about the user that carry across tasks and sessions
    // (ITaskMemory::recall_user_facts): the consolidated user profile plus
    // long-term protected facts from every stored task. Empty when the store
    // has none or does not support cross-session memory.
    MemoryText user_facts;
    bool user_facts_truncated = false;
};

// A self-contained sub-task handed to a specialist agent (ISubAgentRunner).
struct SubAgentRequest {
    TaskId parent_task_id = 0;
    std::uint32_t event_id = 0;
    // The sub-task description (the tool argument).
    Text prompt;
    // Bounded handoff built by the core: parent task title and summary and the
    // user's durable facts. The sub-agent does not see the parent's transcript.
    MemoryText context;
};

// Idle-time user-memory consolidation (IMemoryCurator): merge and tidy the
// facts recalled across sessions into a compact durable profile.
struct MemoryConsolidationRequest {
    MemoryText user_facts;
    // Soft cap for the consolidated profile in bytes (0: store default).
    std::uint32_t target_bytes = 0;
    // Last wall-clock timestamp seen in an event (Unix ms), 0 when unknown.
    std::uint64_t wall_ms = 0;
};

struct MemoryConsolidationResult {
    MemoryText user_facts;
    bool changed = false;
};

struct ContextCompressionRequest {
    TaskSnapshot task;
    AgentEvent event;
    MemoryContext memory;
    std::uint32_t target_tokens = 0;
};

struct ContextCompressionResult {
    TaskSummary summary;
    MemoryText recent;
};

struct ContextBudget {
    std::uint32_t max_tokens = 4096;
    std::uint8_t trigger_percent = 80;
    std::uint8_t target_percent = 50;
};

enum class DecisionKind : std::uint8_t {
    reply,
    call_tool,
    delegate_remote,
};

struct AgentDecision {
    DecisionKind kind = DecisionKind::reply;
    Text text;
    ToolName tool_name;
    ToolArgs tool_args;
    // Opaque backend handle for a call_tool decision, echoed back in the
    // ToolStep of the next request. A backend that must replay its own record
    // of the model turn (for example Claude thinking blocks) keys it by this.
    // 0 means none; the core never interprets it.
    std::uint32_t continuation = 0;
};

// One tool call the model made earlier in the current turn, with its result.
// Steps are turn-local scratch state: they are not written to task memory.
struct ToolStep {
    ToolName name;
    ToolArgs args;
    Text result;
    // The tool failed or timed out; result holds a short diagnostic.
    bool failed = false;
    std::uint32_t continuation = 0;
};

struct ToolSteps {
    std::array<ToolStep, kToolStepCapacity> items{};
    std::size_t count = 0;
};

struct ToolRequest {
    ToolName name;
    ToolArgs args;
};

// A tool the device offers, declared by the executor itself so the list the
// model sees and the list the device runs cannot drift apart. Every tool
// takes one string argument (ToolRequest::args).
struct ToolDescriptor {
    ToolName name;
    ToolDescription description;  // What it does, for the model.
    ToolArgHint arg_hint;          // What the argument means.
    // Runs only on explicit user or rule-engine action; never offered to or
    // accepted from a model.
    bool user_only = false;
};

struct ToolCatalog {
    std::array<ToolDescriptor, kToolCatalogCapacity> items{};
    std::size_t count = 0;

    const ToolDescriptor* find(const ToolName& name) const noexcept {
        for (std::size_t i = 0; i < count && i < items.size(); ++i) {
            if (items[i].name.equals(name.c_str())) {
                return &items[i];
            }
        }
        return nullptr;
    }
};

// Media type of an image attached beside a request.
enum class ImageMediaType : std::uint8_t {
    none,
    jpeg,
    png,
    webp,
    gif,
};

// Metadata of an image attached beside a request: a 448x448 frame for a
// visual task, carried like RealtimeMediaView / ImageLookup. The bytes never
// live in this value type (it stays small enough to copy into a turn slot);
// platforms keep them and hand them to the transport for the request's event.
// bytes is the encoded (base64) byte count when known (0 before a transport
// measures it).
struct RequestImage {
    ImageMediaType media_type = ImageMediaType::none;
    std::uint16_t width = 0;
    std::uint16_t height = 0;
    std::uint32_t bytes = 0;

    bool present() const noexcept { return media_type != ImageMediaType::none; }
};

struct InferenceRequest {
    TaskId task_id = 0;
    TaskSnapshot task;
    AgentEvent event;
    MemoryContext memory;
    // Tools offered to the model this turn: the model catalog minus user_only
    // tools, narrowed by an IToolSelector when one is set. Fixed for the turn.
    ToolCatalog tools;
    // Tool calls already made this turn, oldest first. Empty on the first
    // inference of a turn; the backend shows them to the model as its own
    // earlier calls and their results.
    ToolSteps steps;
    // What the devices know about the moment, one "key: value" per line:
    // the glasses' scene, activity and ambient sound when they delegate, the
    // phone's sensors appended by the phone (docs/phone-context.md). Shown
    // to the model as its own section; empty for most requests.
    MemoryText device_context;
    // The frame attached to this request, if any (metadata only; the
    // platform keeps the bytes beside the request).
    RequestImage image;
};

struct RemoteRequest {
    TaskId task_id = 0;
    AgentEvent event;
    MemoryContext memory;
    ToolSteps steps;
};

enum class ResponseKind : std::uint8_t {
    // A reply, clarification or error for the event.
    reply,
    // The turn is paused until the platform calls
    // AgentCore::resolve_approval(); text describes the tool call.
    approval_request,
    // A transient error notice: the turn failed once and the core is retrying
    // automatically. is_error is false; text explains what is being retried.
    retry_notice,
};

struct AgentResponse {
    std::uint32_t event_id = 0;
    TaskId task_id = 0;
    ResponseKind kind = ResponseKind::reply;
    bool is_error = false;
    Text text;
};

}  // namespace agent
