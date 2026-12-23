// Unit tests for AgentCore and TaskStack contracts: state transitions, wait
// timeouts, cancellations, tool/approval paths, memory writes, failure
// reporting and TaskStack rollback/persistence invariants.
//
// Unlike tests/core_tests.cpp (which drives the deterministic Linux adapters
// end to end), every backend here is a small configurable fake so each error
// branch and rollback path is reached on purpose.

#include "agent/agent_core.hpp"
#include "agent/basic_rules.hpp"
#include "linux_adapters.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>

namespace {

using namespace agent;
using linux_port::FixedEventQueue;
using linux_port::LinuxAgentStore;
using linux_port::StaticToolPolicy;

bool expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        return false;
    }
    return true;
}

template <std::size_t Capacity>
bool contains_text(const FixedText<Capacity>& text, const char* needle) {
    return text.contains(needle, std::char_traits<char>::length(needle));
}

AgentEvent text_event(std::uint32_t id, const char* text) {
    AgentEvent event;
    event.id = id;
    event.timestamp_ms = id * 1000U;
    event.text.assign(text);
    return event;
}

AgentEvent threshold_event(std::uint32_t id, const char* reading) {
    AgentEvent event;
    event.id = id;
    event.timestamp_ms = id * 1000U;
    event.kind = EventKind::sensor;
    event.sensor = SensorCode::threshold;
    event.text.assign(reading);
    return event;
}

TaskSnapshot make_snapshot(TaskId id, TaskStatus status) {
    TaskSnapshot s;
    s.id = id;
    s.status = status;
    s.updated_at_ms = id * 100U;
    s.title.assign("task");
    return s;
}

AgentDecision reply_decision(const char* text) {
    AgentDecision d;
    d.kind = DecisionKind::reply;
    d.text.assign(text);
    return d;
}

AgentDecision tool_decision(const char* name, const char* args) {
    AgentDecision d;
    d.kind = DecisionKind::call_tool;
    d.tool_name.assign(name);
    d.tool_args.assign(args);
    return d;
}

AgentDecision remote_decision() {
    AgentDecision d;
    d.kind = DecisionKind::delegate_remote;
    return d;
}

// Store wrapper with an independent failure knob per interface method. The
// real behaviour stays in LinuxAgentStore so successful paths are unchanged.
struct FaultStore final : ITaskSnapshotStore, ITaskMemory {
    LinuxAgentStore inner;
    bool fail_save = false;
    bool fail_load = false;
    bool fail_list_suspended = false;
    bool fail_list_oversized = false;
    bool fail_list_truncated = false;
    bool fail_allocate_id = false;
    bool allocate_zero_id = false;
    bool fail_load_active = false;
    bool fail_erase = false;
    bool fail_recall = false;
    bool fail_remember = false;
    bool fail_archive_before = false;
    bool fail_search_archive = false;
    bool search_oversized = false;
    bool fail_apply_compression = false;
    bool fail_erase_task = false;
    bool fail_recall_user_facts = false;
    bool fail_replace_user_facts = false;
    bool force_invalidation = false;
    FactInvalidation invalidation = FactInvalidation::invalidated;
    std::array<Text, 4> forced_archive_texts{};
    std::size_t forced_archive_count = 0;
    int fail_save_at = 0;  // 1-based save call that fails, 0 = none
    int fail_remember_at = 0;
    Text last_archive_query;
    int archive_searches = 0;
    int remembers = 0;
    int recalls = 0;
    int saves = 0;
    MemoryEntry last_remembered{};

    bool save(const TaskSnapshot& snapshot) noexcept override {
        ++saves;
        if (fail_save_at > 0 && saves == fail_save_at) {
            return false;
        }
        return !fail_save && inner.save(snapshot);
    }
    bool load(TaskId id, TaskSnapshot& snapshot) noexcept override {
        return !fail_load && inner.load(id, snapshot);
    }
    bool list_suspended(TaskSnapshotList& snapshots) noexcept override {
        if (fail_list_suspended) {
            return false;
        }
        if (fail_list_oversized) {
            snapshots = TaskSnapshotList{};
            snapshots.count = snapshots.items.size() + 1;
            return true;
        }
        if (!inner.list_suspended(snapshots)) {
            return false;
        }
        if (fail_list_truncated) {
            snapshots.truncated = true;
        }
        return true;
    }
    bool allocate_task_id(TaskId& id) noexcept override {
        if (fail_allocate_id) {
            return false;
        }
        if (allocate_zero_id) {
            id = 0;
            return true;
        }
        return inner.allocate_task_id(id);
    }
    bool load_active(TaskSnapshot& snapshot, bool& found) noexcept override {
        return !fail_load_active && inner.load_active(snapshot, found);
    }
    bool erase(TaskId id) noexcept override {
        return !fail_erase && inner.erase(id);
    }
    bool recall(TaskId task_id, const Text& query, MemoryContext& context) noexcept override {
        ++recalls;
        return !fail_recall && inner.recall(task_id, query, context);
    }
    bool remember(TaskId task_id, const MemoryEntry& entry) noexcept override {
        ++remembers;
        if (fail_remember_at > 0 && remembers == fail_remember_at) {
            return false;
        }
        last_remembered = entry;
        return !fail_remember && inner.remember(task_id, entry);
    }
    bool archive_before_compression(TaskId task_id) noexcept override {
        return !fail_archive_before && inner.archive_before_compression(task_id);
    }
    bool search_archive(TaskId task_id, const Text& query,
                        ArchiveResults& results) noexcept override {
        ++archive_searches;
        last_archive_query = query;
        if (fail_search_archive) {
            return false;
        }
        if (forced_archive_count > 0) {
            results = ArchiveResults{};
            results.count = search_oversized ? results.items.size() + 1 : forced_archive_count;
            for (std::size_t i = 0; i < results.items.size() && i < forced_archive_count; ++i) {
                results.items[i].id = static_cast<ArchiveId>(i + 1);
                results.items[i].text = forced_archive_texts[i];
            }
            return true;
        }
        if (search_oversized) {
            results = ArchiveResults{};
            results.count = results.items.size() + 1;
            return true;
        }
        return inner.search_archive(task_id, query, results);
    }
    bool apply_compression(TaskId task_id, const MemoryText& recent) noexcept override {
        return !fail_apply_compression && inner.apply_compression(task_id, recent);
    }
    FactInvalidation invalidate_fact(TaskId task_id, const Text& match,
                                     std::uint64_t at_ms) noexcept override {
        if (force_invalidation) {
            return invalidation;
        }
        return inner.invalidate_fact(task_id, match, at_ms);
    }
    bool erase_task(TaskId task_id) noexcept override {
        return !fail_erase_task && inner.erase_task(task_id);
    }
    bool recall_user_facts(MemoryText& user_facts, bool& truncated) noexcept override {
        return !fail_recall_user_facts && inner.recall_user_facts(user_facts, truncated);
    }
    bool replace_user_facts(const MemoryText& user_facts) noexcept override {
        return !fail_replace_user_facts && inner.replace_user_facts(user_facts);
    }
    bool promote_user_fact(TaskId task_id, const Text& match,
                           std::uint64_t at_ms) noexcept override {
        return inner.promote_user_fact(task_id, match, at_ms);
    }
    std::size_t user_fact_count() noexcept override { return inner.user_fact_count(); }
};

struct FakeRouter final : ITaskRouter {
    bool fail_submit = false;
    bool fail_poll = false;
    int fail_polls_remaining = 0;
    int fail_results = 0;
    bool clarify = false;
    bool clarify_empty = false;
    bool use_custom = false;
    TaskRouteDecision custom{};
    int pending_polls = 0;
    int submits = 0;
    int cancels = 0;
    RequestId next_id = 0;
    RequestId active_id = 0;
    bool active = false;
    TaskRouteRequest last_request;

    bool submit(const TaskRouteRequest& request, RequestId& id) noexcept override {
        if (fail_submit) {
            return false;
        }
        ++submits;
        id = ++next_id;
        active_id = id;
        active = true;
        last_request = request;
        return true;
    }
    PollStatus poll(RequestId id, TaskRouteDecision& decision) noexcept override {
        if (fail_poll || !active || id != active_id) {
            return PollStatus::failed;
        }
        if (pending_polls > 0) {
            --pending_polls;
            return PollStatus::pending;
        }
        if (fail_polls_remaining > 0) {
            --fail_polls_remaining;
            active = false;
            ++fail_results;
            return PollStatus::failed;
        }
        active = false;
        decision = TaskRouteDecision{};
        if (clarify || clarify_empty) {
            decision.action = TaskRouteAction::clarify;
            if (!clarify_empty) {
                decision.clarification.assign("which task?");
            }
        } else if (use_custom) {
            decision = custom;
        } else {
            switch (last_request.event.task_route_hint) {
                case TaskRouteHint::new_task:
                    decision.action = TaskRouteAction::new_task;
                    break;
                case TaskRouteHint::resume_task:
                    decision.action = TaskRouteAction::resume_task;
                    decision.task_id = last_request.event.requested_task_id;
                    break;
                case TaskRouteHint::automatic:
                    decision.action = last_request.has_active_task
                                          ? TaskRouteAction::continue_active
                                          : TaskRouteAction::new_task;
                    break;
            }
            if (decision.action == TaskRouteAction::new_task) {
                decision.new_task_title.assign_prefix(last_request.event.text.c_str(),
                                                      last_request.event.text.size());
            }
        }
        return PollStatus::ready;
    }
    void cancel(RequestId id) noexcept override {
        if (active && id == active_id) {
            active = false;
            ++cancels;
        }
    }
};

struct FakeCompressor final : IContextCompressor {
    bool fail_submit = false;
    bool fail_poll = false;
    int fail_polls_remaining = 0;
    int fail_results = 0;
    PollStatus status = PollStatus::ready;
    int pending_polls = 0;
    int submits = 0;
    int cancels = 0;
    RequestId next_id = 0;
    RequestId active_id = 0;
    bool active = false;
    ContextCompressionResult result{};
    ContextCompressionRequest last_request;

    bool submit(const ContextCompressionRequest& request, RequestId& id) noexcept override {
        if (fail_submit) {
            return false;
        }
        ++submits;
        id = ++next_id;
        active_id = id;
        active = true;
        last_request = request;
        return true;
    }
    PollStatus poll(RequestId id, ContextCompressionResult& out) noexcept override {
        if (fail_poll || !active || id != active_id) {
            return PollStatus::failed;
        }
        if (pending_polls > 0) {
            --pending_polls;
            return PollStatus::pending;
        }
        if (fail_polls_remaining > 0) {
            --fail_polls_remaining;
            active = false;
            ++fail_results;
            return PollStatus::failed;
        }
        if (status == PollStatus::pending) {
            return PollStatus::pending;
        }
        active = false;
        if (status == PollStatus::failed) {
            return PollStatus::failed;
        }
        out = result;
        return PollStatus::ready;
    }
    void cancel(RequestId id) noexcept override {
        if (active && id == active_id) {
            active = false;
            ++cancels;
        }
    }
};

struct FakeInference final : IInferenceEngine {
    std::array<AgentDecision, 8> script{};
    std::size_t script_count = 0;
    std::size_t script_pos = 0;
    std::array<InferenceRequest, 8> requests{};
    std::size_t request_count = 0;
    bool fail_submit = false;
    bool fail_poll = false;
    int fail_polls_remaining = 0;
    int fail_results = 0;
    PollStatus status = PollStatus::ready;
    int pending_polls = 0;
    int submits = 0;
    int polls = 0;
    int cancels = 0;
    RequestId next_id = 0;
    RequestId active_id = 0;
    bool active = false;
    std::string detail;

    const char* failure_detail() const noexcept override {
        return detail.empty() ? nullptr : detail.c_str();
    }
    void push(const AgentDecision& decision) {
        if (script_count < script.size()) {
            script[script_count++] = decision;
        }
    }
    void push_reply(const char* text) { push(reply_decision(text)); }
    void push_tool(const char* name, const char* args) { push(tool_decision(name, args)); }
    void push_remote() { push(remote_decision()); }
    void push_invalid() {
        AgentDecision d;
        d.kind = static_cast<DecisionKind>(99);
        push(d);
    }
    const InferenceRequest& request(std::size_t index) const {
        return requests[index < requests.size() ? index : requests.size() - 1];
    }

    bool submit(const InferenceRequest& request, RequestId& id) noexcept override {
        if (fail_submit) {
            return false;
        }
        ++submits;
        if (request_count < requests.size()) {
            requests[request_count] = request;
        }
        ++request_count;
        id = ++next_id;
        active_id = id;
        active = true;
        return true;
    }
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override {
        ++polls;
        if (fail_poll || !active || id != active_id) {
            return PollStatus::failed;
        }
        if (pending_polls > 0) {
            --pending_polls;
            return PollStatus::pending;
        }
        if (fail_polls_remaining > 0) {
            --fail_polls_remaining;
            active = false;
            ++fail_results;
            return PollStatus::failed;
        }
        if (status == PollStatus::pending) {
            return PollStatus::pending;
        }
        active = false;
        if (status == PollStatus::failed) {
            return PollStatus::failed;
        }
        if (script_pos >= script_count) {
            return PollStatus::failed;
        }
        decision = script[script_pos++];
        return PollStatus::ready;
    }
    void cancel(RequestId id) noexcept override {
        if (active && id == active_id) {
            active = false;
            ++cancels;
        }
    }
};

struct FakeNetwork final : INetworkClient {
    bool fail_submit = false;
    bool fail_poll = false;
    int fail_polls_remaining = 0;
    int fail_results = 0;
    PollStatus status = PollStatus::ready;
    int pending_polls = 0;
    int submits = 0;
    int cancels = 0;
    RequestId next_id = 0;
    RequestId active_id = 0;
    bool active = false;
    Text response;
    RemoteRequest last_request;

    bool submit(const RemoteRequest& request, RequestId& id) noexcept override {
        if (fail_submit) {
            return false;
        }
        ++submits;
        id = ++next_id;
        active_id = id;
        active = true;
        last_request = request;
        return true;
    }
    PollStatus poll(RequestId id, Text& out) noexcept override {
        if (fail_poll || !active || id != active_id) {
            return PollStatus::failed;
        }
        if (pending_polls > 0) {
            --pending_polls;
            return PollStatus::pending;
        }
        if (fail_polls_remaining > 0) {
            --fail_polls_remaining;
            active = false;
            ++fail_results;
            return PollStatus::failed;
        }
        if (status == PollStatus::pending) {
            return PollStatus::pending;
        }
        active = false;
        if (status == PollStatus::failed) {
            return PollStatus::failed;
        }
        out = response;
        return PollStatus::ready;
    }
    void cancel(RequestId id) noexcept override {
        if (active && id == active_id) {
            active = false;
            ++cancels;
        }
    }
};

struct FakeTools final : ISystemToolExecutor {
    bool fail_submit = false;
    bool fail_poll = false;
    int fail_polls_remaining = 0;
    int fail_results = 0;
    bool fail_describe = false;
    bool catalog_oversized = false;
    ToolCatalog catalog{};
    bool use_catalog = false;
    PollStatus status = PollStatus::ready;
    int pending_polls = 0;
    int submits = 0;
    int describes = 0;
    int cancels = 0;
    RequestId next_id = 0;
    RequestId active_id = 0;
    bool active = false;
    ToolRequest last_request;
    Text result;

    FakeTools() { result.assign("tool result"); }

    bool describe(ToolCatalog& out) noexcept override {
        ++describes;
        if (fail_describe) {
            return false;
        }
        out = catalog;
        if (catalog_oversized) {
            out.count = out.items.size() + 1;
        }
        if (!use_catalog) {
            out = ToolCatalog{};
        }
        return true;
    }
    bool submit(const ToolRequest& request, RequestId& id) noexcept override {
        if (fail_submit) {
            return false;
        }
        ++submits;
        id = ++next_id;
        active_id = id;
        active = true;
        last_request = request;
        return true;
    }
    PollStatus poll(RequestId id, Text& out) noexcept override {
        if (fail_poll || !active || id != active_id) {
            return PollStatus::failed;
        }
        if (pending_polls > 0) {
            --pending_polls;
            return PollStatus::pending;
        }
        if (fail_polls_remaining > 0) {
            --fail_polls_remaining;
            active = false;
            ++fail_results;
            return PollStatus::failed;
        }
        if (status == PollStatus::pending) {
            return PollStatus::pending;
        }
        active = false;
        if (status == PollStatus::failed) {
            return PollStatus::failed;
        }
        out = result;
        return PollStatus::ready;
    }
    void cancel(RequestId id) noexcept override {
        if (active && id == active_id) {
            active = false;
            ++cancels;
        }
    }
};

struct FixedCounter final : ITokenCounter {
    std::array<std::uint32_t, 8> values{};
    std::uint32_t fallback = 1;
    bool fail = false;
    int calls = 0;

    bool count(const TaskSnapshot&, const AgentEvent&, const MemoryContext&,
               std::uint32_t& tokens) noexcept override {
        if (fail) {
            return false;
        }
        const std::size_t index = static_cast<std::size_t>(calls);
        tokens = index < values.size() && values[index] != 0 ? values[index] : fallback;
        ++calls;
        return true;
    }
};

struct FakeOutput final : IAgentOutput {
    std::array<AgentResponse, 16> responses{};
    std::size_t count = 0;
    bool fail = false;
    int fail_on_call = -1;
    int calls = 0;

    bool publish(const AgentResponse& response) noexcept override {
        const int call = calls++;
        if (fail || call == fail_on_call) {
            return false;
        }
        if (count < responses.size()) {
            responses[count] = response;
        }
        ++count;
        return true;
    }
    const AgentResponse* last() const {
        if (count == 0) {
            return nullptr;
        }
        return &responses[count < responses.size() ? count - 1 : responses.size() - 1];
    }
};

struct FixedRules final : IRuleEngine {
    bool match = false;
    int calls = 0;
    AgentDecision decision{};
    bool evaluate(const AgentEvent&, AgentDecision& out) noexcept override {
        ++calls;
        if (!match) {
            return false;
        }
        out = decision;
        return true;
    }
};

struct FixedPolicy final : IToolPolicy {
    ToolVerdict verdict = ToolVerdict::allow;
    int checks = 0;
    ToolOrigin last_origin = ToolOrigin::model;
    ToolRequest last_request;
    ToolVerdict check(const ToolRequest& request, ToolOrigin origin) noexcept override {
        ++checks;
        last_request = request;
        last_origin = origin;
        return verdict;
    }
};

struct Tracer final : IAgentTracer {
    std::array<TraceEvent, 64> events{};
    std::array<Text, 64> details{};
    std::array<ToolName, 64> tool_names{};
    std::size_t count = 0;
    bool has_tool = false;

    void on_trace(const TraceEvent& event) noexcept override {
        if (count >= events.size()) {
            return;
        }
        events[count] = event;
        if (event.detail != nullptr) {
            details[count].assign(event.detail);
        }
        if (event.tool != nullptr) {
            tool_names[count] = *event.tool;
            has_tool = true;
        }
        ++count;
    }
    int count_kind(TraceKind kind) const {
        int total = 0;
        for (std::size_t i = 0; i < count; ++i) {
            if (events[i].kind == kind) {
                ++total;
            }
        }
        return total;
    }
    const TraceEvent* last_of(TraceKind kind) const {
        for (std::size_t i = count; i > 0; --i) {
            if (events[i - 1].kind == kind) {
                return &events[i - 1];
            }
        }
        return nullptr;
    }
    // The copied detail text of the last matching event (TraceEvent::detail
    // is only valid during on_trace()).
    const Text* last_detail_of(TraceKind kind) const {
        for (std::size_t i = count; i > 0; --i) {
            if (events[i - 1].kind == kind) {
                return events[i - 1].detail != nullptr ? &details[i - 1] : nullptr;
            }
        }
        return nullptr;
    }
};

struct FakeRetryAdvisor final : IRetryAdvisor {
    bool retry = false;
    Text guidance;
    int calls = 0;
    RetryContext last_context;
    RetryAction advise(const RetryContext& context, Text& out) noexcept override {
        ++calls;
        last_context = context;
        if (!guidance.empty()) {
            out = guidance;
        }
        return retry ? RetryAction::retry : RetryAction::stop;
    }
};

struct FakeSubAgents final : ISubAgentRunner {
    bool fail_submit = false;
    int fail_polls_remaining = 0;
    int pending_polls = 0;
    int submits = 0;
    int cancels = 0;
    SubAgentRequest last_request;
    Text result;
    RequestId next_id = 0;
    RequestId active_id = 0;
    bool active = false;

    FakeSubAgents() { result.assign("sub result"); }

    bool submit(const SubAgentRequest& request, RequestId& id) noexcept override {
        if (fail_submit) {
            return false;
        }
        ++submits;
        id = ++next_id;
        active_id = id;
        active = true;
        last_request = request;
        return true;
    }
    PollStatus poll(RequestId id, Text& out) noexcept override {
        if (!active || id != active_id) {
            return PollStatus::failed;
        }
        if (pending_polls > 0) {
            --pending_polls;
            return PollStatus::pending;
        }
        if (fail_polls_remaining > 0) {
            --fail_polls_remaining;
            active = false;
            return PollStatus::failed;
        }
        active = false;
        out = result;
        return PollStatus::ready;
    }
    void cancel(RequestId id) noexcept override {
        if (active && id == active_id) {
            active = false;
            ++cancels;
        }
    }
};

struct FakeCurator final : IMemoryCurator {
    bool fail_submit = false;
    bool fail_poll = false;
    int pending_polls = 0;
    int submits = 0;
    int cancels = 0;
    MemoryText output;
    bool changed = true;
    MemoryConsolidationRequest last_request;
    RequestId next_id = 0;
    RequestId active_id = 0;
    bool active = false;

    bool submit(const MemoryConsolidationRequest& request, RequestId& id) noexcept override {
        if (fail_submit) {
            return false;
        }
        ++submits;
        id = ++next_id;
        active_id = id;
        active = true;
        last_request = request;
        return true;
    }
    PollStatus poll(RequestId id, MemoryConsolidationResult& result) noexcept override {
        if (fail_poll || !active || id != active_id) {
            return PollStatus::failed;
        }
        if (pending_polls > 0) {
            --pending_polls;
            return PollStatus::pending;
        }
        active = false;
        result = MemoryConsolidationResult{};
        result.user_facts = output;
        result.changed = changed;
        return PollStatus::ready;
    }
    void cancel(RequestId id) noexcept override {
        if (active && id == active_id) {
            active = false;
            ++cancels;
        }
    }
};

template <typename Rules>
struct HarnessBase {
    FixedEventQueue events;
    FaultStore store;
    FakeRouter router;
    FixedCounter counter;
    FakeCompressor compressor;
    Rules rules;
    FakeInference inference;
    FakeNetwork network;
    FakeTools tools;
    FakeOutput output;
    FakeRetryAdvisor advisor;
    FakeSubAgents sub_agents;
    FakeCurator curator;
    bool with_advisor = false;
    bool with_sub_agents = false;
    bool with_curator = false;

    explicit HarnessBase(ContextBudget budget = {}, AgentTimeouts timeouts = {},
                         AgentLimits limits = {}, IToolPolicy* policy = nullptr,
                         bool with_compressor = true, bool with_inference = true,
                         bool with_network = true, bool with_tools = true,
                         bool advisor_on = false, bool sub_agents_on = false,
                         bool curator_on = false, ConsolidationPolicy consolidation = {},
                         SessionPolicy session = {})
        : with_advisor(advisor_on),
          with_sub_agents(sub_agents_on),
          with_curator(curator_on),
          core(events, store, router, store, counter,
               with_compressor ? &compressor : nullptr, rules, output,
               with_inference ? &inference : nullptr,
               with_network ? &network : nullptr,
               with_tools ? &tools : nullptr, budget, timeouts, limits, policy,
               sub_agents_on ? &sub_agents : nullptr, advisor_on ? &advisor : nullptr,
               curator_on ? &curator : nullptr, consolidation, session) {}

    AgentCore core;
};

// A fake inference script: submitted requests append to requests; script
// decides the reply; fail_polls_remaining fails the first N polls.

using SensorHarness = HarnessBase<BasicSensorRules>;
using CoreHarness = HarnessBase<FixedRules>;
using Harness = SensorHarness;
using FixedHarness = CoreHarness;

// Tick with a zero clock until idle; returns false on error or a stall.
bool drain(SensorHarness& h, std::uint32_t now_ms = 0, int limit = 32) {
    for (int i = 0; i < limit; ++i) {
        const TickResult result = h.core.tick(now_ms);
        if (result == TickResult::idle) {
            return true;
        }
        if (result == TickResult::error) {
            return false;
        }
    }
    return false;
}

bool drain(CoreHarness& h, std::uint32_t now_ms = 0, int limit = 32) {
    for (int i = 0; i < limit; ++i) {
        const TickResult result = h.core.tick(now_ms);
        if (result == TickResult::idle) {
            return true;
        }
        if (result == TickResult::error) {
            return false;
        }
    }
    return false;
}

// Tick with a zero clock until every turn has finished, whether with a reply
// or an error. Returns true when no turn is left in flight.
template <typename H>
bool drive(H& h, std::uint32_t now_ms = 0, int limit = 64) {
    bool saw_turn = false;
    for (int i = 0; i < limit; ++i) {
        h.core.tick(now_ms);
        if (h.core.active_turns() != 0) {
            saw_turn = true;
            continue;
        }
        if (saw_turn) {
            return true;
        }
    }
    return saw_turn && h.core.active_turns() == 0;
}

bool last_error_is(const SensorHarness& h, const char* message) {
    const AgentResponse* response = h.output.last();
    return response != nullptr && response->is_error && response->text.equals(message);
}

bool last_error_is(const CoreHarness& h, const char* message) {
    const AgentResponse* response = h.output.last();
    return response != nullptr && response->is_error && response->text.equals(message);
}

// ---------------------------------------------------------------------------
// AgentCore failure paths: every backend failure publishes one error response
// and releases the turn slot.
// ---------------------------------------------------------------------------

bool test_router_submit_failure() {
    Harness h;
    h.router.fail_submit = true;
    bool ok = expect(h.events.try_push(text_event(1, "hello")), "queue accepts");
    h.core.tick(0);
    h.core.tick(0);
    ok = expect(h.core.active_turns() == 0 && last_error_is(h, "task routing failed") &&
                    h.output.count == 1 && h.output.responses[0].event_id == 1,
                "router submit failure publishes a routing error and frees the turn") && ok;
    return ok;
}

bool test_router_poll_failure_and_clarify() {
    FixedHarness h;
    h.router.fail_poll = true;
    bool ok = expect(h.events.try_push(text_event(1, "hello")), "queue accepts");
    h.core.tick(0);
    ok = expect(h.core.turn_state(0) == AgentState::waiting_task_route,
                "turn waits for the router") && ok;
    h.core.tick(0);
    ok = expect(last_error_is(h, "task routing failed") && h.core.active_turns() == 0,
                "router poll failure fails the turn") && ok;

    FixedHarness clarifying;
    clarifying.router.clarify = true;
    ok = expect(clarifying.events.try_push(text_event(2, "which?")), "queue accepts") && ok;
    drain(clarifying);
    ok = expect(clarifying.output.count == 1 && !clarifying.output.last()->is_error &&
                    clarifying.output.last()->text.equals("which task?") &&
                    clarifying.output.last()->task_id == 0 && !clarifying.core.tasks().has_active_task(),
                "clarify publishes the prompt without binding a task") && ok;

    FixedHarness empty;
    empty.router.clarify_empty = true;
    ok = expect(empty.events.try_push(text_event(3, "which?")), "queue accepts") && ok;
    drain(empty);
    ok = expect(empty.output.count == 1 && empty.output.last()->is_error &&
                    empty.output.last()->text.equals("task router omitted clarification prompt"),
                "clarify without a prompt is an error") && ok;
    return ok;
}

bool test_route_request_and_snapshot_failures() {
    Harness h;
    h.store.fail_list_suspended = true;
    bool ok = expect(h.events.try_push(text_event(1, "hello")), "queue accepts");
    h.core.tick(0);
    ok = expect(h.core.turn_state(0) == AgentState::idle && h.router.submits == 0 &&
                    last_error_is(h, "task snapshot operation failed"),
                "listing suspended tasks failure stops before the router") && ok;

    Harness oversized;
    oversized.store.fail_list_oversized = true;
    ok = expect(oversized.events.try_push(text_event(2, "hello")), "queue accepts") && ok;
    drain(oversized);
    ok = expect(last_error_is(oversized, "task snapshot operation failed") &&
                    oversized.router.submits == 0,
                "an oversized suspended list is rejected") && ok;

    FixedHarness truncated;
    truncated.inference.push_reply("ok");
    truncated.store.fail_list_truncated = true;
    ok = expect(truncated.events.try_push(text_event(3, "hello")), "queue accepts") && ok;
    drain(truncated);
    ok = expect(truncated.output.count == 1 && !truncated.output.last()->is_error &&
                    truncated.router.last_request.suspended_tasks.truncated,
                "truncation is forwarded, not treated as a failure") && ok;

    Harness no_id;
    no_id.store.fail_allocate_id = true;
    ok = expect(no_id.events.try_push(text_event(4, "hello")), "queue accepts") && ok;
    drain(no_id);
    ok = expect(last_error_is(no_id, "task snapshot operation failed") && no_id.output.count == 1,
                "id allocation failure fails the turn") && ok;

    Harness zero_id;
    zero_id.store.allocate_zero_id = true;
    ok = expect(zero_id.events.try_push(text_event(5, "hello")), "queue accepts") && ok;
    drain(zero_id);
    ok = expect(last_error_is(zero_id, "task snapshot operation failed"),
                "task id zero is rejected") && ok;

    Harness save_fail;
    save_fail.store.fail_save = true;
    ok = expect(save_fail.events.try_push(text_event(6, "hello")), "queue accepts") && ok;
    drain(save_fail);
    ok = expect(last_error_is(save_fail, "task snapshot operation failed") &&
                    !save_fail.core.tasks().has_active_task(),
                "saving the new task fails the turn and leaves no active task") && ok;
    return ok;
}

bool test_task_load_recall_and_archive_failures() {
    FixedHarness h;
    h.store.fail_load = true;
    TaskRouteDecision resume;
    resume.action = TaskRouteAction::resume_task;
    resume.task_id = 7;
    h.router.use_custom = true;
    h.router.custom = resume;
    bool ok = expect(h.store.save(make_snapshot(7, TaskStatus::suspended)),
                     "target task seeded");
    ok = expect(h.events.try_push(text_event(1, "hello")), "queue accepts") && ok;
    drain(h);
    ok = expect(last_error_is(h, "task snapshot operation failed") &&
                    h.store.recalls == 0,
                "failing to load the bound task stops before recall") && ok;

    Harness recall;
    recall.store.fail_recall = true;
    ok = expect(recall.events.try_push(text_event(2, "hello")), "queue accepts") && ok;
    drain(recall);
    ok = expect(last_error_is(recall, "task memory recall failed") &&
                    recall.inference.submits == 0,
                "recall failure fails the turn before inference") && ok;

    Harness search_fail;
    search_fail.store.fail_search_archive = true;
    AgentEvent wanted = text_event(3, "find it");
    wanted.search_archive = true;
    wanted.archive_query.assign("query");
    ok = expect(search_fail.events.try_push(wanted), "queue accepts") && ok;
    drain(search_fail);
    ok = expect(last_error_is(search_fail, "archive retrieval failed") &&
                    search_fail.store.archive_searches == 1 &&
                    search_fail.store.last_archive_query.equals("query"),
                "archive search failure fails the turn") && ok;

    Harness oversized;
    oversized.store.search_oversized = true;
    AgentEvent too_many = text_event(4, "find it");
    too_many.search_archive = true;
    ok = expect(oversized.events.try_push(too_many), "queue accepts") && ok;
    drain(oversized);
    ok = expect(last_error_is(oversized, "archive retrieval failed") &&
                    oversized.store.last_archive_query.equals("find it"),
                "an oversized archive result set fails, empty query falls back to event text") &&
         ok;

    FixedHarness appended;
    appended.inference.push_reply("found");
    appended.store.forced_archive_count = 2;
    appended.store.forced_archive_texts[0].assign("first hit");
    appended.store.forced_archive_texts[1].assign("second hit");
    AgentEvent with_hits = text_event(5, "find it");
    with_hits.search_archive = true;
    ok = expect(appended.events.try_push(with_hits), "queue accepts") && ok;
    drain(appended);
    const MemoryText& archive =
        appended.inference.request(appended.inference.request_count - 1).memory.archive;
    ok = expect(appended.output.count == 1 && !appended.output.last()->is_error &&
                    contains_text(archive, "[archive 1] user: first hit\n") &&
                    contains_text(archive, "[archive 2] user: second hit\n"),
                "archive hits are appended to the model context") && ok;
    return ok;
}

bool test_context_budget_and_token_counter_failures() {
    Harness bad_budget(ContextBudget{4096, 0, 50});
    bool ok = expect(bad_budget.events.try_push(text_event(1, "hello")), "queue accepts");
    drain(bad_budget);
    ok = expect(last_error_is(bad_budget, "invalid context budget") &&
                    bad_budget.counter.calls == 0,
                "a zero trigger percent is rejected before counting") && ok;

    Harness inverted(ContextBudget{4096, 50, 50});
    ok = expect(inverted.events.try_push(text_event(2, "hello")), "queue accepts") && ok;
    drain(inverted);
    ok = expect(last_error_is(inverted, "invalid context budget"),
                "target equal to trigger is rejected") && ok;

    Harness small(ContextBudget{1, 80, 50});
    ok = expect(small.events.try_push(text_event(3, "hello")), "queue accepts") && ok;
    drain(small);
    ok = expect(last_error_is(small, "invalid context budget"),
                "budgets whose percentages round to zero tokens are rejected") && ok;

    Harness count_fail;
    count_fail.counter.fail = true;
    ok = expect(count_fail.events.try_push(text_event(4, "hello")), "queue accepts") && ok;
    drain(count_fail);
    ok = expect(last_error_is(count_fail, "token counting failed") &&
                    count_fail.inference.submits == 0,
                "a failing token counter fails the turn") && ok;
    return ok;
}

bool test_compression_failures_and_timeout() {
    ContextBudget budget{100, 80, 50};
    Harness no_compressor(budget, AgentTimeouts{}, AgentLimits{}, nullptr, false);
    no_compressor.counter.fallback = 90;
    bool ok = expect(no_compressor.events.try_push(text_event(1, "hello")), "queue accepts");
    drain(no_compressor);
    ok = expect(last_error_is(no_compressor, "context compressor unavailable"),
                "reaching the trigger without a compressor fails") && ok;

    Harness archive_fail(budget);
    archive_fail.counter.fallback = 90;
    archive_fail.store.fail_archive_before = true;
    ok = expect(archive_fail.events.try_push(text_event(2, "hello")), "queue accepts") && ok;
    drain(archive_fail);
    ok = expect(last_error_is(archive_fail, "archive before compression failed") &&
                    archive_fail.compressor.submits == 0,
                "archive failure stops before compressor submit") && ok;

    Harness submit_fail(budget);
    submit_fail.counter.fallback = 90;
    submit_fail.compressor.fail_submit = true;
    ok = expect(submit_fail.events.try_push(text_event(3, "hello")), "queue accepts") && ok;
    drain(submit_fail);
    ok = expect(last_error_is(submit_fail, "context compression submission failed"),
                "compressor submit failure fails the turn") && ok;

    Harness poll_fail(budget);
    poll_fail.counter.fallback = 90;
    poll_fail.compressor.status = PollStatus::failed;
    ok = expect(poll_fail.events.try_push(text_event(4, "hello")), "queue accepts") && ok;
    drain(poll_fail);
    ok = expect(last_error_is(poll_fail, "context compression failed") &&
                    poll_fail.compressor.last_request.target_tokens == 50,
                "compressor poll failure fails the turn and the target is the low-water mark") &&
         ok;

    Harness missed(budget);
    missed.counter.fallback = 90;
    missed.compressor.result.recent.assign(std::string(60, 'x').c_str());
    ok = expect(missed.events.try_push(text_event(5, "hello")), "queue accepts") && ok;
    drain(missed);
    ok = expect(last_error_is(missed, "compressed context exceeds target budget") &&
                    missed.inference.submits == 0,
                "a result over the target is refused") && ok;

    Harness apply_fail(budget);
    apply_fail.counter.values[0] = 90;
    apply_fail.counter.values[1] = 10;
    apply_fail.counter.fallback = 10;
    apply_fail.compressor.result.summary.assign("short");
    apply_fail.store.fail_apply_compression = true;
    ok = expect(apply_fail.events.try_push(text_event(6, "hello")), "queue accepts") && ok;
    drain(apply_fail);
    ok = expect(last_error_is(apply_fail, "task memory write failed") &&
                    apply_fail.inference.submits == 0,
                "failing to persist compression fails the turn") && ok;

    Harness timeout(budget, AgentTimeouts{100});
    timeout.counter.fallback = 90;
    timeout.compressor.pending_polls = 100;
    ok = expect(timeout.events.try_push(text_event(7, "hello")), "queue accepts") && ok;
    for (int i = 0; i < 4 && timeout.core.state() != AgentState::waiting_compression; ++i) {
        timeout.core.tick(1000);
    }
    ok = expect(timeout.core.state() == AgentState::waiting_compression &&
                    timeout.core.tick(1099) == TickResult::waiting &&
                    timeout.core.tick(1100) == TickResult::error &&
                    timeout.compressor.cancels == 1 &&
                    last_error_is(timeout, "context compression timed out"),
                "a stuck compressor is cancelled at the wait limit") && ok;
    return ok;
}

// ---------------------------------------------------------------------------
// Inference / network / tool dispatch and memory write failures.
// ---------------------------------------------------------------------------

bool test_inference_failures_and_invalid_decision() {
    FixedHarness h;
    h.inference.fail_submit = true;
    bool ok = expect(h.events.try_push(text_event(1, "hello")), "queue accepts");
    drain(h);
    ok = expect(last_error_is(h, "inference submission failed"), "submit failure reported") && ok;

    FixedHarness no_engine(ContextBudget{}, AgentTimeouts{}, AgentLimits{}, nullptr, true,
                           false);
    ok = expect(no_engine.events.try_push(text_event(2, "hello")), "queue accepts") && ok;
    drain(no_engine);
    ok = expect(last_error_is(no_engine, "inference backend unavailable"),
                "missing inference engine fails explicitly") && ok;

    FixedHarness poll_fail;
    poll_fail.inference.status = PollStatus::failed;
    ok = expect(poll_fail.events.try_push(text_event(3, "hello")), "queue accepts") && ok;
    drain(poll_fail);
    ok = expect(last_error_is(poll_fail, "inference failed"), "poll failure reported") && ok;

    FixedHarness invalid;
    invalid.inference.push_invalid();
    ok = expect(invalid.events.try_push(text_event(4, "hello")), "queue accepts") && ok;
    drain(invalid);
    ok = expect(last_error_is(invalid, "invalid agent decision"), "unknown decision kind reported") &&
         ok;
    return ok;
}

// The engine's diagnostic is appended to the core's stable error text (and
// travels into retry notices, the advisor's context and the final response);
// with no detail the plain text is unchanged (covered by the tests above).
bool test_inference_failure_detail() {
    FixedHarness submit;
    submit.inference.fail_submit = true;
    submit.inference.detail = "missing API key";
    bool ok = expect(submit.events.try_push(text_event(1, "hello")), "queue accepts");
    drain(submit);
    ok = expect(last_error_is(submit, "inference submission failed: missing API key"),
                "submit failure carries the engine detail") && ok;

    FixedHarness poll;
    poll.inference.status = PollStatus::failed;
    poll.inference.detail = "HTTP 503 overloaded";
    ok = expect(poll.events.try_push(text_event(2, "hello")), "queue accepts") && ok;
    drain(poll);
    ok = expect(last_error_is(poll, "inference failed: HTTP 503 overloaded"),
                "poll failure carries the engine detail") && ok;

    FixedHarness retry(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 2}, nullptr, true, true,
                       true, true, true, false, false);
    retry.inference.fail_polls_remaining = 100;
    retry.inference.detail = "transport: timeout";
    ok = expect(retry.events.try_push(text_event(3, "hello")), "queue accepts") && ok;
    ok = expect(drive(retry), "the turn ends") && ok;
    ok = expect(retry.output.responses[0].kind == ResponseKind::retry_notice &&
                    retry.output.responses[0].text.equals(
                        "retrying after error: inference failed: transport: timeout") &&
                    retry.advisor.last_context.error != nullptr &&
                    std::strcmp(retry.advisor.last_context.error,
                                "inference failed: transport: timeout") == 0 &&
                    last_error_is(retry, "inference failed: transport: timeout"),
                "the detail reaches the retry notice, the advisor and the final error") && ok;

    // An over-long detail is dropped rather than truncating the stable text.
    FixedHarness long_detail;
    long_detail.inference.status = PollStatus::failed;
    long_detail.inference.detail = std::string(300, 'x');
    ok = expect(long_detail.events.try_push(text_event(4, "hello")), "queue accepts") && ok;
    drain(long_detail);
    ok = expect(last_error_is(long_detail, "inference failed"),
                "an over-capacity detail keeps the plain stable error") && ok;
    return ok;
}

bool test_remote_dispatch_failures_and_timeout() {
    FixedHarness h;
    h.inference.push_remote();
    h.network.fail_submit = true;
    bool ok = expect(h.events.try_push(text_event(1, "remote")), "queue accepts");
    drain(h);
    ok = expect(last_error_is(h, "network submission failed"), "network submit failure reported") && ok;

    FixedHarness no_network(ContextBudget{}, AgentTimeouts{}, AgentLimits{}, nullptr, true, true,
                            false);
    no_network.inference.push_remote();
    ok = expect(no_network.events.try_push(text_event(2, "remote")), "queue accepts") && ok;
    drain(no_network);
    ok = expect(last_error_is(no_network, "network backend unavailable"),
                "missing network client fails explicitly") && ok;

    FixedHarness poll_fail;
    poll_fail.inference.push_remote();
    poll_fail.network.status = PollStatus::failed;
    ok = expect(poll_fail.events.try_push(text_event(3, "remote")), "queue accepts") && ok;
    drain(poll_fail);
    ok = expect(last_error_is(poll_fail, "remote request failed"), "network poll failure reported") &&
         ok;

    FixedHarness timeout(ContextBudget{}, AgentTimeouts{100});
    timeout.inference.push_remote();
    timeout.network.pending_polls = 100;
    ok = expect(timeout.events.try_push(text_event(4, "remote")), "queue accepts") && ok;
    for (int i = 0; i < 6 && timeout.core.state() != AgentState::waiting_network; ++i) {
        timeout.core.tick(1000);
    }
    ok = expect(timeout.core.state() == AgentState::waiting_network &&
                    timeout.core.tick(1099) == TickResult::waiting &&
                    timeout.core.tick(1100) == TickResult::error &&
                    timeout.network.cancels == 1 &&
                    last_error_is(timeout, "remote request timed out"),
                "a stuck network request is cancelled at the wait limit") && ok;

    // Successful remote reply writes memory and records a turn.
    FixedHarness complete;
    complete.inference.push_remote();
    complete.network.response.assign("cloud answer");
    ok = expect(complete.events.try_push(text_event(5, "remote")), "queue accepts") && ok;
    drain(complete);
    ok = expect(complete.output.count == 1 && complete.output.last()->text.equals("cloud answer") &&
                    complete.store.last_remembered.text.equals("cloud answer"),
                "remote success publishes the response and records agent memory") && ok;
    return ok;
}

bool test_tool_dispatch_failures() {
    FixedHarness h;
    h.inference.push_tool("echo", "hi");
    h.inference.push_reply("could not run");
    h.tools.fail_submit = true;
    bool ok = expect(h.events.try_push(text_event(1, "echo")), "queue accepts");
    drain(h);
    ok = expect(h.inference.request_count == 2 &&
                    h.inference.request(1).steps.count == 1 &&
                    h.inference.request(1).steps.items[0].failed &&
                    h.inference.request(1).steps.items[0].result.equals("tool submission failed"),
                "a model tool that fails to submit becomes a failed step for the model") && ok;
    ok = expect(h.output.count == 1 && !h.output.last()->is_error &&
                    h.output.last()->text.equals("could not run"),
                "the model still answers after a tool submission failure") && ok;

    // A rule-engine tool call cannot be handed back to the model: it fails the turn.
    FixedHarness rule_submit(ContextBudget{}, AgentTimeouts{}, AgentLimits{}, nullptr, true,
                             true, true, true);
    rule_submit.rules.match = true;
    rule_submit.rules.decision = tool_decision("sensor_alert", "x");
    rule_submit.tools.fail_submit = true;
    ok = expect(rule_submit.events.try_push(threshold_event(2, "x")), "queue accepts") && ok;
    drain(rule_submit);
    ok = expect(last_error_is(rule_submit, "tool submission failed"),
                "rule tool submit failure fails the turn") && ok;

    FixedHarness no_tools(ContextBudget{}, AgentTimeouts{}, AgentLimits{}, nullptr, true, true,
                          true, false);
    no_tools.inference.push_tool("echo", "hi");
    ok = expect(no_tools.events.try_push(text_event(2, "echo")), "queue accepts") && ok;
    drain(no_tools);
    ok = expect(last_error_is(no_tools, "tool executor unavailable"),
                "missing executor fails explicitly") && ok;

    // Rule-engine tool call failure and timeout (result is the reply, so an
    // error fails the turn).
    FixedHarness rule_fail;
    rule_fail.rules.match = true;
    rule_fail.rules.decision = tool_decision("sensor_alert", "x");
    rule_fail.tools.status = PollStatus::failed;
    ok = expect(rule_fail.events.try_push(threshold_event(3, "x")), "queue accepts") && ok;
    drain(rule_fail);
    ok = expect(last_error_is(rule_fail, "tool execution failed"),
                "rule tool poll failure fails the turn") && ok;

    FixedHarness rule_timeout(ContextBudget{}, AgentTimeouts{100});
    rule_timeout.rules.match = true;
    rule_timeout.rules.decision = tool_decision("sensor_alert", "x");
    rule_timeout.tools.pending_polls = 100;
    ok = expect(rule_timeout.events.try_push(threshold_event(4, "x")), "queue accepts") && ok;
    for (int i = 0; i < 4 && rule_timeout.core.state() != AgentState::waiting_tool; ++i) {
        rule_timeout.core.tick(1000);
    }
    ok = expect(rule_timeout.core.state() == AgentState::waiting_tool &&
                    rule_timeout.core.tick(1099) == TickResult::waiting &&
                    rule_timeout.core.tick(1100) == TickResult::error &&
                    rule_timeout.tools.cancels == 1 &&
                    last_error_is(rule_timeout, "tool execution timed out"),
                "a stuck rule-engine tool is cancelled at the wait limit") && ok;
    return ok;
}

bool test_memory_write_failures_in_finish() {
    FixedHarness h;
    h.inference.push_reply("done");
    h.store.fail_remember_at = 1;
    bool ok = expect(h.events.try_push(text_event(1, "remember this")), "queue accepts");
    drain(h);
    ok = expect(h.output.count == 1 && last_error_is(h, "task memory write failed") &&
                    h.store.remembers == 1,
                "failing to write the user entry fails the turn") && ok;

    FixedHarness agent_fail;
    agent_fail.inference.push_reply("done");
    agent_fail.store.fail_remember_at = 2;
    ok = expect(agent_fail.events.try_push(text_event(2, "hi")), "queue accepts") && ok;
    drain(agent_fail);
    ok = expect(last_error_is(agent_fail, "task memory write failed") &&
                    agent_fail.store.remembers == 2 &&
                    agent_fail.output.count == 1,
                "failing to write the agent entry fails the turn after the user entry") && ok;

    FixedHarness sensor;
    sensor.rules.match = true;
    sensor.rules.decision = reply_decision("wake");
    ok = expect(sensor.events.try_push(threshold_event(3, "x")), "queue accepts") && ok;
    drain(sensor);
    ok = expect(sensor.output.count == 1 && !sensor.output.last()->is_error &&
                    sensor.store.remembers == 0,
                "sensor replies do not write conversation memory") && ok;
    return ok;
}

bool test_publish_failures_and_tracing() {
    FixedHarness h;
    h.inference.push_reply("done");
    h.output.fail = true;
    Tracer tracer;
    h.core.set_tracer(&tracer);
    bool ok = expect(h.events.try_push(text_event(1, "hi")), "queue accepts");
    for (int i = 0; i < 8; ++i) {
        if (h.core.tick(0) == TickResult::idle) {
            break;
        }
    }
    ok = expect(h.core.active_turns() == 0 && h.output.count == 0 &&
                    tracer.count_kind(TraceKind::turn_finished) == 1 &&
                    tracer.count_kind(TraceKind::turn_failed) == 0,
                "a failed reply publish releases the turn without a second attempt") && ok;

    FixedHarness clarify;
    clarify.router.clarify = true;
    clarify.output.fail = true;
    ok = expect(clarify.events.try_push(text_event(2, "which?")), "queue accepts") && ok;
    ok = expect(!drain(clarify, 0, 8) && clarify.core.active_turns() == 0,
                "a failed clarification publish returns error and frees the slot") && ok;

    // Approval publish failure: the turn fails, the tool never runs.
    StaticToolPolicy policy;
    policy.set("echo", ToolVerdict::ask);
    FixedHarness approval(ContextBudget{}, AgentTimeouts{}, AgentLimits{}, &policy);
    approval.inference.push_tool("echo", "hi");
    approval.output.fail_on_call = 0;
    ok = expect(approval.events.try_push(text_event(3, "echo")), "queue accepts") && ok;
    drain(approval);
    ok = expect(last_error_is(approval, "approval request could not be published") &&
                    approval.tools.submits == 0 && !approval.core.resolve_approval(true),
                "a failed approval publish fails the turn and leaves no approval pending") && ok;

    return ok;
}

bool test_memory_tool_failures() {
    FixedHarness h;
    bool ok = expect(h.core.set_memory_tools(true), "memory tools enabled");

    // Invalidation outcomes map to fixed diagnostics; the step stays a failed
    // tool step and the model is asked again.
    struct Case {
        FactInvalidation result;
        const char* message;
    };
    const Case cases[] = {
        {FactInvalidation::unsupported, "fact invalidation unsupported"},
        {FactInvalidation::failed, "memory write failed"},
        {FactInvalidation::ambiguous, "several facts match; quote one exactly"},
    };
    h.store.force_invalidation = true;
    for (std::size_t i = 0; i < 3; ++i) {
        h.store.invalidation = cases[i].result;
        h.inference.push_tool(kInvalidateFactTool, "a fact");
        h.inference.push_reply("ok");
        const std::uint32_t id = static_cast<std::uint32_t>(i + 1);
        ok = expect(h.events.try_push(text_event(id, "correct it")), "queue accepts") && ok;
        drain(h);
        const ToolStep& step = h.inference.requests[h.inference.request_count - 1].steps
                                   .items[0];
        ok = expect(step.failed && step.result.equals(cases[i].message),
                    "invalidation result maps to the documented diagnostic") && ok;
    }

    // remember_fact reports a storage failure to the model; the final reply
    // also fails to write memory while remembers are failing.
    h.store.force_invalidation = false;
    h.store.fail_remember = true;
    h.inference.push_tool(kRememberFactTool, "likes tea");
    h.inference.push_reply("sorry");
    ok = expect(h.events.try_push(text_event(10, "remember tea")), "queue accepts") && ok;
    drain(h);
    const ToolStep& step =
        h.inference.requests[h.inference.request_count - 1].steps.items[0];
    ok = expect(step.failed && step.result.equals("memory write failed"),
                "a failing remember_fact is reported to the model as a failed step") && ok;
    ok = expect(last_error_is(h, "task memory write failed"),
                "failing memory writes also fail the finishing turn") && ok;
    return ok;
}

// ---------------------------------------------------------------------------
// TaskStack invariants: rollback on partial failure, active-slot limits,
// suspension of only non-live tasks, and restore/erase edge cases.
// ---------------------------------------------------------------------------

bool test_task_stack_route_request_failures() {
    FaultStore store;
    TaskStack stack(store);
    AgentEvent event = text_event(1, "hello");
    TaskRouteRequest request;
    bool ok = expect(stack.build_route_request(event, request) &&
                         !request.has_active_task && request.suspended_tasks.count == 0,
                     "an empty stack builds an empty route request");
    store.fail_list_suspended = true;
    ok = expect(!stack.build_route_request(event, request),
                "a failing suspended listing fails the route request") && ok;
    store.fail_list_suspended = false;
    store.fail_list_oversized = true;
    ok = expect(!stack.build_route_request(event, request),
                "an oversized suspended listing fails the route request") && ok;

    FaultStore seeded;
    ok = expect(seeded.save(make_snapshot(1, TaskStatus::suspended)) &&
                    seeded.save(make_snapshot(2, TaskStatus::active)) &&
                    seeded.save(make_snapshot(3, TaskStatus::completed)),
                "snapshots seeded") && ok;
    TaskStack stack2(seeded);
    AgentEvent e = text_event(2, "hi");
    TaskRouteDecision d;
    d.action = TaskRouteAction::resume_task;
    d.task_id = 2;
    TaskId bound = 0;
    ok = expect(stack2.apply_route(d, e, nullptr, 0, bound) && bound == 2,
                "active task resumed") && ok;
    ok = expect(stack2.build_route_request(e, request) && request.has_active_task &&
                    request.active_task.id == 2 && request.suspended_tasks.count == 1 &&
                    request.suspended_tasks.items[0].id == 1,
                "route request carries the active task and only suspended tasks") && ok;
    return ok;
}

bool test_task_stack_continue_and_new_task_rollback() {
    FaultStore store;
    TaskStack stack(store);
    AgentEvent event = text_event(1, "first message");
    TaskRouteDecision cont;
    cont.action = TaskRouteAction::continue_active;
    TaskId bound = 0;
    // continue_active with no active task creates one, using the title from the event.
    bool ok = expect(stack.apply_route(cont, event, nullptr, 0, bound) && bound == 1 &&
                         stack.active_task().id == 1 &&
                         stack.active_task().title.equals("first message"),
                     "continue_active with no task creates and activates one");
    TaskSnapshot stored;
    ok = expect(store.load(1, stored) && stored.status == TaskStatus::active &&
                    stored.updated_at_ms == 1000 && stored.sync == SyncScope::local_only,
                "the created task is persisted as active") && ok;
    TaskRouteDecision titled;
    titled.action = TaskRouteAction::new_task;
    titled.new_task_title.assign("custom title");
    AgentEvent e2 = text_event(2, "second");
    e2.sync = SyncScope::cloud;
    bound = 0;
    ok = expect(stack.apply_route(titled, e2, nullptr, 0, bound) && bound == 2 &&
                    stack.active_task().title.equals("custom title") &&
                    stack.active_task().sync == SyncScope::cloud,
                "new_task uses the decision title and inherits the event sync scope") && ok;
    ok = expect(store.load(1, stored) && stored.status == TaskStatus::suspended,
                "the previous active task is suspended") && ok;

    // If suspending the old task fails, no new task is activated.
    FaultStore failing;
    ok = expect(failing.save(make_snapshot(1, TaskStatus::active)),
                "active task seeded") && ok;
    TaskStack failing_stack(failing);
    TaskRouteDecision r;
    r.action = TaskRouteAction::resume_task;
    r.task_id = 1;
    bound = 0;
    ok = expect(failing_stack.apply_route(r, text_event(3, "x"), nullptr, 0, bound) &&
                    bound == 1,
                "seeded task activated") && ok;
    // The first save is the resume of task 1, then suspend of existing active? No:
    // task 1 is active, resume saves restored (1st), suspends others (none), activate.
    // Now switching to a new task: create_task save (2nd), suspend task 1 (3rd).
    failing.fail_save_at = failing.saves + 2;
    TaskRouteDecision n;
    n.action = TaskRouteAction::new_task;
    bound = 0;
    ok = expect(!failing_stack.apply_route(n, text_event(4, "new"), nullptr, 0, bound),
                "a failure while suspending fails new_task") && ok;
    ok = expect(failing_stack.active_task().id == 1 && failing_stack.is_active(1),
                "the active task stays active after the failed switch") && ok;
    TaskSnapshot gone;
    ok = expect(bound == 0 && !failing.inner.load(2, gone),
                "the partially created next task is rolled back out of the store") && ok;
    return ok;
}

bool test_task_stack_resume_validation_and_active_limit() {
    FaultStore store;
    bool ok = expect(store.save(make_snapshot(1, TaskStatus::suspended)) &&
                         store.save(make_snapshot(2, TaskStatus::completed)) &&
                         store.save(make_snapshot(3, TaskStatus::suspended)) &&
                         store.save(make_snapshot(4, TaskStatus::suspended)) &&
                         store.save(make_snapshot(5, TaskStatus::suspended)),
                     "tasks seeded");
    TaskStack stack(store);
    AgentEvent event = text_event(1, "go");
    TaskRouteDecision d;
    d.action = TaskRouteAction::resume_task;
    TaskId bound = 0;
    d.task_id = 0;
    ok = expect(!stack.apply_route(d, event, nullptr, 0, bound), "task id zero is rejected") && ok;
    d.task_id = 99;
    ok = expect(!stack.apply_route(d, event, nullptr, 0, bound),
                "an unknown task cannot be resumed") && ok;
    d.task_id = 2;
    ok = expect(!stack.apply_route(d, event, nullptr, 0, bound),
                "a completed task cannot be resumed") && ok;

    // Fill all active slots with live turns so nothing is suspended, then a
    // fifth distinct task cannot be activated.
    const TaskId live[] = {1, 3, 4, 5};
    for (TaskId id : live) {
        d.task_id = id;
        ok = expect(stack.apply_route(d, event, live, 4, bound) && bound == id,
                    "task resumed") && ok;
    }
    ok = expect(stack.is_active(1) && stack.is_active(3) && stack.is_active(4) &&
                    stack.is_active(5),
                "four tasks are active") && ok;
    d.task_id = 6;
    ok = expect(store.save(make_snapshot(6, TaskStatus::suspended)),
                "fifth task persisted") && ok;
    ok = expect(!stack.apply_route(d, event, live, 4, bound),
                "a fifth active task is refused while every slot is live") && ok;
    ok = expect(stack.is_active(1) && stack.is_active(3) && stack.is_active(4) &&
                    stack.is_active(5) && !stack.is_active(6),
                "the refused task is not activated and nothing else changed") && ok;
    return ok;
}

bool test_task_stack_live_registry_protects_turns() {
    // Tasks registered as having live turns survive a switch even when the
    // caller passes no live list (how a realtime bridge sharing the stack
    // applies a route).
    FaultStore store;
    bool ok = expect(store.save(make_snapshot(1, TaskStatus::active)) &&
                         store.save(make_snapshot(2, TaskStatus::suspended)),
                     "tasks seeded");
    TaskStack stack(store);
    ok = expect(stack.restore_active() && stack.active_task().id == 1,
                "task 1 active") && ok;
    ok = expect(stack.register_live_task(1) && stack.is_live_task(1) &&
                    !stack.is_live_task(2) && !stack.register_live_task(0),
                "live task registered; id zero refused") && ok;

    TaskRouteDecision resume;
    resume.action = TaskRouteAction::resume_task;
    resume.task_id = 2;
    TaskId bound = 0;
    ok = expect(stack.apply_route(resume, text_event(1, "b"), nullptr, 0, bound) &&
                    bound == 2 && stack.is_active(1) && stack.is_active(2),
                "a switch without a live list keeps the registered task active") && ok;
    ok = expect(stack.unregister_live_task(1) && !stack.is_live_task(1),
                "unregister clears the task") && ok;

    // With the live task no longer registered, a switch suspends it.
    TaskRouteDecision fresh;
    fresh.action = TaskRouteAction::new_task;
    ok = expect(stack.apply_route(fresh, text_event(2, "c"), nullptr, 0, bound) &&
                    bound == 3 && !stack.is_active(1) && stack.is_active(3),
                "without registration a switch suspends the other tasks") && ok;

    // The deduplication is only a remove-one contract: two turns on one task
    // need two unregisters before the task is no longer live.
    ok = expect(stack.register_live_task(3) && stack.register_live_task(3) &&
                    stack.unregister_live_task(3) && stack.is_live_task(3) &&
                    stack.unregister_live_task(3) && !stack.is_live_task(3),
                "duplicate registrations are tracked per registration") && ok;

    // The registry is bounded; overflow refuses rather than evicting.
    TaskStack small(store);
    for (TaskId id = 1; id <= 8; ++id) {
        ok = expect(small.register_live_task(id), "live task registered") && ok;
    }
    ok = expect(!small.register_live_task(9), "a full live registry refuses") && ok;
    return ok;
}

bool test_memory_tool_without_executor() {
    FixedHarness h(ContextBudget{}, AgentTimeouts{}, AgentLimits{}, nullptr, true, true, true,
                   false);
    bool ok = expect(h.core.set_memory_tools(true), "memory tools enabled");
    h.inference.push_tool(kRememberFactTool, "likes tea");
    h.inference.push_reply("noted");
    ok = expect(h.events.try_push(text_event(1, "remember that I like tea")), "queue accepts") &&
         ok;
    drain(h);
    ok = expect(h.output.count == 1 && !h.output.last()->is_error &&
                    h.output.last()->text.equals("noted"),
                "a built-in memory tool needs no system tool executor") && ok;
    const ToolSteps& steps = h.inference.request(1).steps;
    ok = expect(h.inference.request_count == 2 && steps.count == 1 &&
                    !steps.items[0].failed && steps.items[0].result.equals("remembered"),
                "remember_fact runs even when the executor is absent") && ok;
    MemoryContext context;
    ok = expect(h.store.inner.recall(1, Text{}, context) &&
                    contains_text(context.protected_facts, "likes tea"),
                "the fact is stored on the task") && ok;

    // Rule-engine tool calls still require the executor.
    Harness rule_harness(ContextBudget{}, AgentTimeouts{}, AgentLimits{}, nullptr, true,
                         false, true, false);
    ok = expect(rule_harness.events.try_push(threshold_event(2, "high")), "queue accepts") &&
         ok;
    drain(rule_harness);
    ok = expect(last_error_is(rule_harness, "tool executor unavailable"),
                "a rule-engine tool call still needs an executor") && ok;
    return ok;
}

bool test_memory_tool_with_approval() {
    StaticToolPolicy policy;
    policy.set(kRememberFactTool, ToolVerdict::ask);
    FixedHarness h(ContextBudget{}, AgentTimeouts{}, AgentLimits{}, &policy);
    bool ok = expect(h.core.set_memory_tools(true), "memory tools enabled");
    h.inference.push_tool(kRememberFactTool, "prefers aisle seats");
    h.inference.push_reply("saved");
    ok = expect(h.events.try_push(text_event(1, "I prefer aisle seats")), "queue accepts") &&
         ok;
    for (int i = 0; i < 8 && h.core.state() != AgentState::waiting_approval; ++i) {
        h.core.tick(0);
    }
    ok = expect(h.core.state() == AgentState::waiting_approval && h.output.count == 1 &&
                    h.output.last()->kind == ResponseKind::approval_request &&
                    h.output.last()->text.equals("remember_fact: prefers aisle seats"),
                "an ask policy pauses a built-in memory tool like any tool") && ok;
    ok = expect(h.core.resolve_approval(true) &&
                    h.core.state() == AgentState::waiting_inference &&
                    h.inference.submits == 2,
                "approval runs the built-in synchronously and asks the model again") && ok;
    drain(h);
    ok = expect(h.output.count == 2 && h.output.last()->text.equals("saved"),
                "the approved memory tool turn finishes") && ok;
    MemoryContext context;
    ok = expect(h.store.inner.recall(1, Text{}, context) &&
                    contains_text(context.protected_facts, "prefers aisle seats"),
                "the approved fact is stored") && ok;
    return ok;
}

bool test_concurrent_approvals_can_be_answered_by_event() {
    // Two rule-engine turns (sensor threshold -> sensor_alert, policy ask) can
    // await approval at the same time.
    FixedPolicy policy;
    policy.verdict = ToolVerdict::ask;
    FixedHarness with(ContextBudget{}, AgentTimeouts{}, AgentLimits{}, &policy);
    with.rules.match = true;
    with.rules.decision = tool_decision("sensor_alert", "42");
    bool ok = expect(with.events.try_push(threshold_event(1, "101")) &&
                         with.events.try_push(threshold_event(2, "102")),
                     "two sensor events queued");
    for (int i = 0; i < 8 && with.output.count < 2; ++i) {
        with.core.tick(0);
    }
    ok = expect(with.core.active_turns() == 2 &&
                    with.output.responses[0].kind == ResponseKind::approval_request &&
                    with.output.responses[1].kind == ResponseKind::approval_request,
                "both turns publish an approval request") && ok;
    AgentCore::PendingApproval pending[AgentCore::kMaxConcurrentTurns];
    std::size_t count = 0;
    ok = expect(with.core.pending_approvals(pending, AgentCore::kMaxConcurrentTurns, count) &&
                    count == 2 && pending[0].event_id == 1 && pending[1].event_id == 2 &&
                    pending[0].request.name.equals("sensor_alert") &&
                    pending[1].request.name.equals("sensor_alert"),
                "both pending approvals are listed with their event ids and tool") && ok;
    ok = expect(with.core.resolve_approval(2, true) &&
                    !with.core.resolve_approval(2, true),
                "the second turn is answered by its event id") && ok;
    ok = expect(with.core.pending_approvals(pending, AgentCore::kMaxConcurrentTurns, count) &&
                    count == 1 && pending[0].event_id == 1,
                "only the other turn stays pending") && ok;
    ok = expect(!with.core.resolve_approval(99, true),
                "an unknown event id is not resolved") && ok;
    ok = expect(with.core.resolve_approval(false),
                "the event-less form still resolves the first pending approval") && ok;
    ok = expect(!with.core.pending_approvals(pending, AgentCore::kMaxConcurrentTurns, count) &&
                    count == 0 && with.tools.submits == 1,
                "an approved rule tool runs and a denied one does not") && ok;
    // The denied rule-engine turn ends in an error; the approved one finished.
    for (int i = 0; i < 8 && with.core.active_turns() != 0; ++i) {
        with.core.tick(0);
    }
    bool saw_denied = false;
    for (std::size_t i = 0; i < with.output.count; ++i) {
        if (with.output.responses[i].is_error &&
            with.output.responses[i].text.equals("tool denied by user")) {
            saw_denied = true;
        }
    }
    ok = expect(with.core.active_turns() == 0 && with.tools.submits == 1 && saw_denied &&
                    !with.output.last()->is_error,
                "both turns finish; the denied rule-engine tool is an error, the approved one replies") &&
         ok;
    return ok;
}

bool test_task_stack_failed_route_leaves_no_orphan() {
    // new_task: create saves the new active snapshot; a later suspend failure
    // must roll the created snapshot back.
    FaultStore store;
    bool ok = expect(store.save(make_snapshot(1, TaskStatus::active)), "task seeded");
    TaskStack stack(store);
    ok = expect(stack.restore_active() && stack.active_task().id == 1,
                "active task restored") && ok;
    store.fail_save_at = store.saves + 2;  // create succeeds, suspend fails
    TaskRouteDecision create;
    create.action = TaskRouteAction::new_task;
    TaskId bound = 0;
    ok = expect(!stack.apply_route(create, text_event(2, "new"), nullptr, 0, bound),
                "new_task fails when suspending the old active task fails") && ok;
    TaskSnapshot created;
    ok = expect(!store.inner.load(2, created) &&
                    stack.active_task().id == 1 && stack.is_active(1) &&
                    !stack.is_active(2),
                "a failed new_task leaves no orphan snapshot behind") && ok;

    // resume_task: the target was saved active before suspending others; a
    // suspend failure must restore the target's previous snapshot.
    FaultStore resume_store;
    ok = expect(resume_store.save(make_snapshot(1, TaskStatus::suspended)) &&
                    resume_store.save(make_snapshot(2, TaskStatus::suspended)) &&
                    resume_store.save(make_snapshot(3, TaskStatus::suspended)),
                "three tasks seeded") && ok;
    TaskStack resume_stack(resume_store);
    TaskRouteDecision resume;
    resume.action = TaskRouteAction::resume_task;
    const TaskId live_all[] = {1, 2};
    resume.task_id = 1;
    ok = expect(resume_stack.apply_route(resume, text_event(1, "a"), live_all, 1, bound) &&
                    bound == 1,
                "task 1 activated") && ok;
    resume.task_id = 2;
    ok = expect(resume_stack.apply_route(resume, text_event(2, "b"), live_all, 2, bound) &&
                    bound == 2,
                "task 2 activated alongside live task 1") && ok;
    const TaskId live_one[] = {2};
    resume.task_id = 3;
    resume_store.fail_save_at = resume_store.saves + 2;  // save target, then suspend fails
    ok = expect(!resume_stack.apply_route(resume, text_event(3, "c"), live_one, 1, bound),
                "resume fails when suspending a non-live active task fails") && ok;
    TaskSnapshot target;
    ok = expect(resume_store.inner.load(3, target) &&
                    target.status == TaskStatus::suspended && !resume_stack.is_active(3) &&
                    resume_stack.is_active(1) && resume_stack.is_active(2),
                "a failed resume leaves the target suspended and others unchanged") && ok;

    // activate failure: every active slot is live, so a created task cannot be
    // activated; its snapshot must not stay in the store.
    FaultStore full_store;
    for (TaskId id = 1; id <= 4; ++id) {
        ok = expect(full_store.save(make_snapshot(id, TaskStatus::suspended)),
                    "task seeded") && ok;
    }
    TaskStack full_stack(full_store);
    const TaskId all_live[] = {1, 2, 3, 4};
    for (TaskId id = 1; id <= 4; ++id) {
        resume.task_id = id;
        ok = expect(full_stack.apply_route(resume, text_event(id, "go"), all_live, 4, bound) &&
                        bound == id,
                    "task activated") && ok;
    }
    create.action = TaskRouteAction::new_task;
    ok = expect(!full_stack.apply_route(create, text_event(5, "overflow"), all_live, 4, bound),
                "a new task is refused while every active slot is live") && ok;
    TaskSnapshot fifth;
    ok = expect(!full_store.inner.load(5, fifth),
                "the refused task snapshot is not left active in the store") && ok;
    return ok;
}

bool test_task_stack_continue_active_and_restore_rollback() {
    FaultStore store;
    bool ok = expect(store.save(make_snapshot(1, TaskStatus::active)),
                     "active task seeded");
    TaskSnapshot seeded;
    seeded.id = 1;
    seeded.status = TaskStatus::active;
    seeded.updated_at_ms = 100;
    seeded.title.assign("task");
    ok = expect(store.save(seeded), "snapshot updated") && ok;
    TaskStack stack(store);
    ok = expect(stack.restore_active() && stack.active_task().updated_at_ms == 100,
                "active task restored") && ok;
    AgentEvent event = text_event(2, "continue");
    TaskRouteDecision cont;
    cont.action = TaskRouteAction::continue_active;
    store.fail_save_at = store.saves + 1;
    TaskId bound = 0;
    ok = expect(!stack.apply_route(cont, event, nullptr, 0, bound),
                "continue_active reports a save failure") && ok;
    ok = expect(stack.active_task().updated_at_ms == 100,
                "a failed continue_active keeps the previous timestamp") && ok;
    ok = expect(stack.apply_route(cont, event, nullptr, 0, bound) && bound == 1 &&
                    stack.active_task().updated_at_ms == event.timestamp_ms,
                "a later continue_active succeeds") && ok;

    // restore: the stored active task is suspended before the target is saved;
    // a failure on the second save must put the old task back to active.
    FaultStore restore_store;
    ok = expect(restore_store.save(make_snapshot(1, TaskStatus::active)) &&
                    restore_store.save(make_snapshot(2, TaskStatus::suspended)),
                "tasks seeded") && ok;
    TaskStack restore_stack(restore_store);
    ok = expect(restore_stack.restore_active() && restore_stack.active_task().id == 1,
                "old active task restored") && ok;
    restore_store.fail_save_at = restore_store.saves + 2;
    ok = expect(!restore_stack.restore(2), "restore fails on the second write") && ok;
    TaskSnapshot first;
    TaskSnapshot second;
    ok = expect(restore_store.inner.load(1, first) && first.status == TaskStatus::active &&
                    restore_store.inner.load(2, second) &&
                    second.status == TaskStatus::suspended &&
                    restore_stack.active_task().id == 1,
                "a failed restore leaves the old active task unchanged") && ok;
    ok = expect(restore_stack.restore(2) && restore_stack.active_task().id == 2,
                "a later restore succeeds") && ok;
    TaskSnapshot completed = make_snapshot(3, TaskStatus::completed);
    ok = expect(restore_store.save(completed) && !restore_stack.restore(3) &&
                    !restore_stack.restore(0) && !restore_stack.restore(99),
                "completed, zero and unknown tasks cannot be restored") && ok;

    // erase: a storage failure keeps the active task.
    FaultStore erase_store;
    ok = expect(erase_store.save(make_snapshot(1, TaskStatus::active)), "task seeded") && ok;
    TaskStack erase_stack(erase_store);
    ok = expect(erase_stack.restore_active(), "restored") && ok;
    erase_store.fail_erase = true;
    ok = expect(!erase_stack.erase(1) && erase_stack.is_active(1) &&
                    !erase_stack.erase(0),
                "a failed erase keeps the task active") && ok;
    erase_store.fail_erase = false;
    ok = expect(erase_stack.erase(1) && !erase_stack.is_active(1) &&
                    erase_stack.erase(99),
                "erase drops the task from the active set; erasing an unknown task succeeds") &&
         ok;
    erase_store.fail_load_active = true;
    ok = expect(!erase_stack.restore_active(),
                "a failing load_active is reported") && ok;
    return ok;
}

bool test_agent_core_idle_only_operations_and_erase_failures() {
    FixedHarness h;
    h.inference.push_reply("ok");
    bool ok = expect(h.events.try_push(text_event(1, "hi")), "queue accepts");
    h.core.tick(0);
    ok = expect(h.core.active_turns() == 1 && !h.core.restore_task(1) &&
                    !h.core.restore_active_task() && !h.core.set_task_sync_scope(1, SyncScope::cloud),
                "restore and sync scope changes are refused while a turn is in flight") && ok;
    drain(h);
    ok = expect(h.core.set_memory_tools(true) && h.core.set_memory_tools(false),
                "memory tools toggle while idle") && ok;

    TaskSnapshot stored;
    FixedHarness fresh;
    ok = expect(fresh.store.inner.save(make_snapshot(9, TaskStatus::active)) &&
                    fresh.core.restore_active_task() &&
                    fresh.core.tasks().active_task().id == 9,
                "restore_active_task adopts the stored active task") && ok;
    ok = expect(h.store.inner.save(make_snapshot(10, TaskStatus::suspended)) &&
                    h.core.restore_task(10) && h.core.tasks().active_task().id == 10,
                "restore_task adopts a persisted task") && ok;

    h.store.fail_erase_task = true;
    ok = expect(!h.core.erase_task(10) && h.store.inner.load(10, stored) &&
                    h.core.tasks().is_active(10),
                "failing to erase memory keeps the task and snapshot") && ok;
    h.store.fail_erase_task = false;
    h.store.fail_erase = true;
    ok = expect(!h.core.erase_task(10) && h.store.inner.load(10, stored) &&
                    h.core.tasks().is_active(10),
                "failing to erase the snapshot is reported") && ok;
    h.store.fail_erase = false;
    ok = expect(h.core.erase_task(10) && !h.store.inner.load(10, stored) &&
                    !h.core.tasks().has_active_task(),
                "erasing the task succeeds after the failures clear") && ok;
    return ok;
}

bool test_cancel_turn_in_each_state() {
    FixedHarness route;
    route.router.pending_polls = 100;
    Tracer route_tracer;
    route.core.set_tracer(&route_tracer);
    bool ok = expect(route.events.try_push(text_event(1, "route")), "queue accepts") &&
              expect(route.core.tick(0) == TickResult::progress &&
                         route.core.state() == AgentState::waiting_task_route,
                     "turn waits on route") &&
              expect(route.core.cancel_turn() && route.router.cancels == 1 &&
                         last_error_is(route, "turn cancelled"),
                     "cancelling a routing turn cancels the router request");
    const TraceEvent* ended = route_tracer.last_of(TraceKind::wait_ended);
    ok = expect(ended != nullptr && ended->outcome == TraceOutcome::cancelled &&
                    ended->state == AgentState::waiting_task_route,
                "a cancelled wait is traced as cancelled") && ok;

    FixedHarness inference;
    inference.inference.pending_polls = 100;
    ok = expect(inference.events.try_push(text_event(2, "infer")), "queue accepts") && ok;
    for (int i = 0; i < 6 && inference.core.state() != AgentState::waiting_inference; ++i) {
        inference.core.tick(0);
    }
    ok = expect(inference.core.state() == AgentState::waiting_inference &&
                    inference.core.cancel_turn() && inference.inference.cancels == 1,
                "cancelling an inference turn cancels the engine request") && ok;

    FixedHarness network;
    network.inference.push_remote();
    network.network.pending_polls = 100;
    ok = expect(network.events.try_push(text_event(3, "remote")), "queue accepts") && ok;
    for (int i = 0; i < 6 && network.core.state() != AgentState::waiting_network; ++i) {
        network.core.tick(0);
    }
    ok = expect(network.core.state() == AgentState::waiting_network &&
                    network.core.cancel_turn() && network.network.cancels == 1,
                "cancelling a network turn cancels the network request") && ok;

    FixedHarness tool;
    tool.inference.push_tool("echo", "hi");
    tool.tools.pending_polls = 100;
    ok = expect(tool.events.try_push(text_event(4, "echo")), "queue accepts") && ok;
    for (int i = 0; i < 6 && tool.core.state() != AgentState::waiting_tool; ++i) {
        tool.core.tick(0);
    }
    ok = expect(tool.core.state() == AgentState::waiting_tool && tool.core.cancel_turn() &&
                    tool.tools.cancels == 1,
                "cancelling a tool turn cancels the tool request") && ok;

    ContextBudget budget{100, 80, 50};
    FixedHarness compression(budget);
    compression.counter.fallback = 90;
    compression.compressor.pending_polls = 100;
    ok = expect(compression.events.try_push(text_event(5, "compress")), "queue accepts") &&
         ok;
    for (int i = 0; i < 6 && compression.core.state() != AgentState::waiting_compression; ++i) {
        compression.core.tick(0);
    }
    ok = expect(compression.core.state() == AgentState::waiting_compression &&
                    compression.core.cancel_turn() && compression.compressor.cancels == 1,
                "cancelling a compression turn cancels the compressor request") && ok;
    return ok;
}

bool test_tool_catalog_configuration_errors() {
    FixedHarness h;
    h.tools.use_catalog = true;
    h.tools.catalog.items[0].name.assign("echo");
    h.tools.catalog.items[0].description.assign("Echo.");
    h.tools.catalog.items[0].arg_hint.assign("Text.");
    h.tools.catalog.count = 1;
    ToolCatalog catalog;
    bool ok = expect(h.core.model_tool_catalog(catalog) && catalog.count == 1,
                     "the executor catalog is returned");
    h.tools.fail_describe = true;
    ok = expect(!h.core.refresh_tool_catalog() && !h.core.model_tool_catalog(catalog),
                "a failing describe makes the catalog unavailable") && ok;
    h.tools.fail_describe = false;
    h.tools.catalog_oversized = true;
    ok = expect(!h.core.refresh_tool_catalog(),
                "an oversized catalog is rejected") && ok;
    h.tools.catalog_oversized = false;
    ok = expect(h.core.refresh_tool_catalog() && h.core.model_tool_catalog(catalog) &&
                    catalog.count == 1,
                "the catalog recovers after refresh") && ok;

    // The executor cannot see a model call when its catalog failed to load.
    FixedHarness broken;
    broken.tools.use_catalog = true;
    broken.tools.fail_describe = true;
    broken.inference.push_tool("echo", "hi");
    ok = expect(broken.events.try_push(text_event(1, "echo")), "queue accepts") && ok;
    broken.core.tick(0);
    ok = expect(broken.core.active_turns() == 1 && !broken.core.set_tool_selector(nullptr),
                "setting the selector is refused while a turn is in flight") && ok;
    drain(broken);
    ok = expect(last_error_is(broken, "tool catalog unavailable") &&
                    broken.tools.submits == 0,
                "a catalog load failure fails the model tool call") && ok;

    // Built-ins shadow an executor entry of the same name.
    FixedHarness shadow;
    shadow.tools.use_catalog = true;
    shadow.tools.catalog.items[0].name.assign(kRememberFactTool);
    shadow.tools.catalog.items[0].description.assign("executor version");
    shadow.tools.catalog.items[0].arg_hint.assign("x");
    shadow.tools.catalog.items[0].user_only = true;
    shadow.tools.catalog.items[1].name.assign("echo");
    shadow.tools.catalog.count = 2;
    ok = expect(shadow.core.set_memory_tools(true) && shadow.core.model_tool_catalog(catalog),
                "model catalog built with memory tools") && ok;
    ToolName remember;
    remember.assign(kRememberFactTool);
    ok = expect(catalog.count == 3 && catalog.find(remember) != nullptr &&
                    !catalog.find(remember)->user_only &&
                    catalog.find(remember)->description.starts_with("Keep a durable fact"),
                "a built-in shadows an executor tool of the same name") && ok;

    FixedHarness full;
    full.tools.use_catalog = true;
    for (std::size_t i = 0; i < full.tools.catalog.items.size(); ++i) {
        char name[8] = {'t', static_cast<char>('0' + static_cast<int>(i)), '\0'};
        full.tools.catalog.items[i].name.assign(name);
    }
    full.tools.catalog.count = full.tools.catalog.items.size();
    ok = expect(full.core.set_memory_tools(true) && !full.core.model_tool_catalog(catalog),
                "a full catalog cannot take the built-ins") && ok;
    return ok;
}


// ---------------------------------------------------------------------------
// Automatic retry with user-visible notices and a pluggable advisor
// ---------------------------------------------------------------------------

bool test_retry_basic_notice_and_success() {
    FixedHarness h(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 2});
    Tracer tracer;
    h.core.set_tracer(&tracer);
    h.inference.push_reply("recovered");
    h.inference.fail_polls_remaining = 2;
    bool ok = expect(h.events.try_push(text_event(1, "hello")), "queue accepts");
    ok = expect(drain(h), "turn completes after two retries") && ok;
    ok = expect(h.inference.submits == 3 && h.inference.fail_results == 2,
                "the failed inference is retried twice") && ok;
    ok = expect(h.output.count == 3 && h.output.responses[0].kind == ResponseKind::retry_notice &&
                    !h.output.responses[0].is_error &&
                    std::strstr(h.output.responses[0].text.c_str(), "inference failed") != nullptr &&
                    h.output.responses[1].kind == ResponseKind::retry_notice &&
                    h.output.last()->kind == ResponseKind::reply && !h.output.last()->is_error &&
                    h.output.last()->text.equals("recovered"),
                "each retry announces the error to the user, then the final reply arrives") && ok;
    ok = expect(tracer.count_kind(TraceKind::retry_scheduled) == 2 &&
                    tracer.count_kind(TraceKind::turn_failed) == 0,
                "each retry is traced; the turn does not fail") && ok;
    const TraceEvent* scheduled = tracer.last_of(TraceKind::retry_scheduled);
    ok = expect(scheduled != nullptr && scheduled->state == AgentState::waiting_inference &&
                    scheduled->outcome == TraceOutcome::failed,
                "the retry trace names the failed stage") && ok;
    return ok;
}

bool test_retry_exhausted_calls_advisor() {
    FixedHarness h(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 2}, nullptr, true, true,
                   true, true, true, false, false);
    h.advisor.guidance.assign("service down; try later");
    Tracer tracer;
    h.core.set_tracer(&tracer);
    h.inference.fail_polls_remaining = 100;
    bool ok = expect(h.events.try_push(text_event(1, "hello")), "queue accepts");
    ok = expect(drive(h), "the turn ends") && ok;
    ok = expect(h.inference.fail_results == 3 && h.core.active_turns() == 0,
                "two automatic retries happen, the third failure exhausts them") && ok;
    ok = expect(h.advisor.calls == 1 && h.advisor.last_context.stage != nullptr &&
                    std::strcmp(h.advisor.last_context.stage, "inference") == 0 &&
                    h.advisor.last_context.attempts == 3 &&
                    h.advisor.last_context.max_auto_retries == 2 &&
                    h.advisor.last_context.extra_rounds_used == 0,
                "the advisor is consulted once with the stage and attempt count") && ok;
    ok = expect(last_error_is(h, "service down; try later") &&
                    tracer.count_kind(TraceKind::retry_stopped) == 1,
                "the advisor's guidance replaces the raw error shown to the user") && ok;
    ok = expect(tracer.last_detail_of(TraceKind::retry_stopped) != nullptr &&
                    tracer.last_detail_of(TraceKind::retry_stopped)->equals(
                        "service down; try later"),
                "stopping is traced with the message shown") && ok;
    ok = expect(h.output.count == 3 && h.output.responses[0].kind == ResponseKind::retry_notice &&
                    h.output.responses[1].kind == ResponseKind::retry_notice &&
                    h.output.last()->kind == ResponseKind::reply && h.output.last()->is_error,
                "each automatic retry was announced before the final error") && ok;
    return ok;
}

bool test_retry_advisor_grants_round_once() {
    FixedHarness h(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 1, 1}, nullptr, true, true,
                   true, true, true, false, false);
    h.advisor.retry = true;
    h.inference.fail_polls_remaining = 3;
    h.inference.push_reply("finally");
    bool ok = expect(h.events.try_push(text_event(1, "hello")), "queue accepts");
    ok = expect(drain(h), "the advisor's extra round lets the turn recover") && ok;
    ok = expect(h.inference.submits == 4 && h.advisor.calls == 1 && h.core.active_turns() == 0 &&
                    h.output.last()->kind == ResponseKind::reply &&
                    h.output.last()->text.equals("finally"),
                "one extra round is granted: 1 auto + 1 advisor round, then success") && ok;

    // With the advisor retrying again, the rounds are capped: the second
    // exhaustion stops without asking the advisor a second time.
    FixedHarness capped(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 1, 1}, nullptr, true,
                        true, true, true, true, false, false);
    capped.advisor.retry = true;
    capped.inference.fail_polls_remaining = 100;
    ok = expect(capped.events.try_push(text_event(1, "hello")), "queue accepts") && ok;
    ok = expect(drive(capped), "the turn ends") && ok;
    ok = expect(capped.advisor.calls == 1 && capped.inference.fail_results == 4 &&
                    last_error_is(capped, "inference failed"),
                "max_advisor_rounds bounds how often the advisor can extend retries") && ok;

    // Two rounds allowed: the advisor is asked twice.
    FixedHarness two(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 1, 2}, nullptr, true,
                     true, true, true, true, false, false);
    two.advisor.retry = true;
    two.inference.fail_polls_remaining = 100;
    ok = expect(two.events.try_push(text_event(1, "hello")), "queue accepts") && ok;
    ok = expect(drive(two) && two.advisor.calls == 2 && two.inference.fail_results == 6,
                "each allowed extra round is requested from the advisor") && ok;
    return ok;
}

bool test_retry_limits_are_bounded() {
    // max_retries = 255 would saturate the uint8 attempt counter and retry
    // forever; it is clamped so the turn stops after a bounded number.
    AgentLimits limits;
    limits.max_retries = 255;
    FixedHarness h(ContextBudget{}, AgentTimeouts{}, limits);
    h.inference.fail_polls_remaining = 1000;
    bool ok = expect(h.events.try_push(text_event(1, "hello")), "queue accepts");
    ok = expect(drive(h, 0, 2000) && h.core.active_turns() == 0 &&
                    h.inference.submits == 255 && h.inference.fail_results == 255 &&
                    h.output.count == 255,
                "max_retries = 255 is clamped to a bounded retry count") && ok;

    // A huge backoff without a cap must not wrap a uint32 to ~0 and retry
    // immediately on the second attempt.
    AgentLimits huge;
    huge.max_retries = 2;
    huge.retry_backoff_ms = 0x80000000U;
    FixedHarness backoff(ContextBudget{}, AgentTimeouts{}, huge);
    backoff.inference.fail_polls_remaining = 100;
    ok = expect(backoff.events.try_push(text_event(2, "hello")), "queue accepts") && ok;
    backoff.core.tick(0);  // admit + route submit
    backoff.core.tick(0);  // route ready -> inference submit
    backoff.core.tick(0);  // first failure arms the 0x80000000 ms backoff at t=0
    ok = expect(backoff.inference.fail_results == 1 && backoff.inference.submits == 1,
                "first backoff armed") && ok;
    ok = expect(backoff.core.tick(1) == TickResult::waiting &&
                    backoff.inference.submits == 1,
                "the huge backoff keeps waiting") && ok;
    ok = expect(backoff.core.tick(0x80000000U) == TickResult::progress &&
                    backoff.inference.submits == 2,
                "retry runs once the huge backoff expires") && ok;
    // No clock advance: the second failure doubles the delay, which would
    // overflow uint32. It must clamp to the maximum, not wrap to zero.
    backoff.core.tick(0x80000000U);  // poll fails again, retry armed at t=0x80000000
    ok = expect(backoff.inference.fail_results == 2 &&
                    backoff.core.tick(0x80000000U) == TickResult::waiting &&
                    backoff.inference.submits == 2,
                "a doubled backoff that would overflow is clamped, not wrapped to zero") && ok;
    return ok;
}

bool test_retry_advisor_stop_without_guidance() {
    FixedHarness h(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 1}, nullptr, true, true,
                   true, true, true, false, false);
    h.advisor.retry = false;
    h.inference.fail_polls_remaining = 100;
    bool ok = expect(h.events.try_push(text_event(1, "hello")), "queue accepts");
    ok = expect(drive(h), "the turn ends") && ok;
    ok = expect(h.advisor.calls == 1 && last_error_is(h, "inference failed"),
                "without guidance the original error text is shown") && ok;
    return ok;
}

bool test_retry_backoff_waits_for_clock() {
    AgentLimits limits;
    limits.max_retries = 2;
    limits.retry_backoff_ms = 100;
    limits.retry_backoff_max_ms = 150;
    FixedHarness h(ContextBudget{}, AgentTimeouts{}, limits);
    h.inference.fail_polls_remaining = 2;
    h.inference.push_reply("later");
    bool ok = expect(h.events.try_push(text_event(1, "hello")), "queue accepts");
    h.core.tick(0);  // admit + route submit
    h.core.tick(0);  // route ready -> inference submit
    ok = expect(h.inference.submits == 1, "first inference submitted") && ok;
    h.core.tick(0);  // poll -> first failure, retry armed at t=0 with 100 ms delay
    ok = expect(h.inference.fail_results == 1 && h.core.active_turns() == 1 &&
                    h.core.turn_attempts(0) == 1,
                "a retry is scheduled after the first failure") && ok;
    ok = expect(h.core.tick(50) == TickResult::waiting && h.inference.submits == 1,
                "before the backoff deadline the turn just waits") && ok;
    ok = expect(h.core.tick(100) == TickResult::progress && h.inference.submits == 2,
                "at the deadline the stage is resubmitted") && ok;
    h.core.tick(100);  // second failure -> backoff doubled to 150 (capped)
    ok = expect(h.inference.fail_results == 2 && h.inference.submits == 2 &&
                    h.core.turn_attempts(0) == 2,
                "the second failure arms another backoff") && ok;
    ok = expect(h.core.tick(150) == TickResult::waiting &&
                    h.core.tick(249) == TickResult::waiting,
                "the doubled backoff waits the full 150 ms") && ok;
    ok = expect(h.core.tick(250) == TickResult::progress && h.inference.submits == 3,
                "the retry runs when the capped backoff expires") && ok;
    ok = expect(drain(h, 250) && h.output.last()->kind == ResponseKind::reply &&
                    h.output.last()->text.equals("later"),
                "the turn completes after the backed-off retries") && ok;

    // A clockless tick() retries immediately on the next tick.
    FixedHarness clockless(ContextBudget{}, AgentTimeouts{}, limits);
    clockless.inference.fail_polls_remaining = 1;
    clockless.inference.push_reply("ok");
    ok = expect(clockless.events.try_push(text_event(1, "hello")), "queue accepts") && ok;
    for (int i = 0; i < 12 && (i == 0 || clockless.core.active_turns() != 0); ++i) {
        clockless.core.tick();
    }
    ok = expect(clockless.output.last() != nullptr &&
                    clockless.output.last()->text.equals("ok") &&
                    clockless.inference.submits == 2,
                "without a clock the backoff does not block the retry") && ok;
    return ok;
}

bool test_retry_timeout_and_backend_stages() {
    // Route timeout is retried on the same clock.
    FixedHarness route(ContextBudget{}, AgentTimeouts{100}, AgentLimits{4, 1});
    route.router.pending_polls = 100;
    route.inference.push_reply("routed");
    bool ok = expect(route.events.try_push(text_event(1, "hello")), "queue accepts");
    route.core.tick(0);  // admit + route submit
    route.core.tick(0);  // route poll pending (wait started at t=0, valid)
    ok = expect(route.router.submits == 1 && route.core.state() == AgentState::waiting_task_route,
                "route pending") && ok;
    ok = expect(route.core.tick(100) == TickResult::progress && route.router.cancels == 1 &&
                    route.router.submits == 2,
                "a timed-out route is cancelled and resubmitted as a retry") && ok;
    route.router.pending_polls = 0;
    ok = expect(drain(route, 100) && route.output.count == 2 &&
                    route.output.responses[0].kind == ResponseKind::retry_notice &&
                    route.router.submits == 2,
                "the route stage retries transparently and finishes") && ok;

    // Remote request failure retries; the second attempt succeeds.
    FixedHarness remote(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 1});
    remote.inference.push_remote();
    remote.network.fail_polls_remaining = 1;
    remote.network.response.assign("remote ok");
    ok = expect(remote.events.try_push(text_event(1, "ask")), "queue accepts") && ok;
    ok = expect(drain(remote) && remote.network.submits == 2 &&
                    remote.output.last()->text.equals("remote ok"),
                "a failed remote request is retried") && ok;

    // Compression stage: an over-target result is retried.
    ContextBudget budget;
    budget.max_tokens = 100;
    budget.trigger_percent = 80;
    budget.target_percent = 50;
    FixedHarness compression(budget, AgentTimeouts{}, AgentLimits{4, 3});
    compression.counter.values = {90, 90, 40};
    compression.counter.fallback = 10;
    compression.compressor.result.recent.assign("short");
    compression.inference.push_reply("done");
    ok = expect(compression.events.try_push(text_event(1, "compress")), "queue accepts") && ok;
    ok = expect(drain(compression) && compression.compressor.submits == 2 &&
                    compression.output.responses[0].kind == ResponseKind::retry_notice &&
                    std::strstr(compression.output.responses[0].text.c_str(),
                                "compressed context exceeds target budget") != nullptr &&
                    compression.output.last()->kind == ResponseKind::reply,
                "an over-target compression is retried and then succeeds") && ok;

    // Rule-engine tool failure: retried, the tool runs again.
    FixedHarness rule(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 1});
    rule.rules.match = true;
    rule.rules.decision = tool_decision("sensor_alert", "42");
    rule.tools.fail_polls_remaining = 1;
    rule.tools.result.assign("alerted");
    ok = expect(rule.events.try_push(threshold_event(1, "42")), "queue accepts") && ok;
    ok = expect(drain(rule) && rule.tools.submits == 2 &&
                    rule.output.last()->text.equals("alerted") &&
                    rule.output.count == 2,
                "a rule-engine tool failure is retried before failing the turn") && ok;
    return ok;
}

bool test_retry_cancel_and_disabled() {
    // Without max_retries the old behaviour is unchanged: one error, no notice.
    FixedHarness plain;
    plain.inference.fail_polls_remaining = 100;
    bool ok = expect(plain.events.try_push(text_event(1, "x")), "queue accepts");
    ok = expect(drive(plain) && plain.output.count == 1 && plain.output.last()->is_error &&
                    plain.output.last()->kind == ResponseKind::reply &&
                    plain.inference.submits == 1,
                "max_retries = 0 disables retry and notices") && ok;

    // cancel_turn during a backoff publishes the cancellation and frees the turn.
    AgentLimits limits;
    limits.max_retries = 3;
    limits.retry_backoff_ms = 500;
    FixedHarness backing(ContextBudget{}, AgentTimeouts{}, limits);
    backing.inference.fail_polls_remaining = 100;
    ok = expect(backing.events.try_push(text_event(1, "x")), "queue accepts") && ok;
    backing.core.tick(0);
    backing.core.tick(0);
    backing.core.tick(0);  // inference poll fails -> backoff armed
    ok = expect(backing.core.active_turns() == 1 && backing.core.cancel_turn() &&
                    backing.core.active_turns() == 0 && last_error_is(backing, "turn cancelled") &&
                    backing.inference.submits == 1,
                "cancelling during the retry backoff drops the turn without touching the backend") &&
         ok;

    // A retrying turn and a later turn both complete.
    FixedHarness two(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 1});
    two.inference.fail_polls_remaining = 1;
    two.inference.push_reply("first");
    two.inference.push_reply("second");
    ok = expect(two.events.try_push(text_event(1, "a")), "queue accepts") && ok;
    ok = expect(drain(two) && two.output.last()->text.equals("first") &&
                    two.inference.submits == 2,
                "the failing turn retries and finishes") && ok;
    ok = expect(two.events.try_push(text_event(2, "b")) && drain(two) &&
                    two.output.last()->text.equals("second") &&
                    two.inference.submits == 3 && two.core.active_turns() == 0,
                "a later turn runs normally after a retry") && ok;
    return ok;
}

bool test_memory_tool_survives_retry() {
    FixedHarness h(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 1});
    bool ok = expect(h.core.set_memory_tools(true), "memory tools enabled");
    h.inference.push_tool(kRememberFactTool, "likes tea");
    h.inference.push_reply("noted");
    h.inference.fail_polls_remaining = 1;
    ok = expect(h.events.try_push(text_event(1, "remember tea")), "queue accepts") && ok;
    ok = expect(drain(h) && h.output.last()->kind == ResponseKind::reply &&
                    h.output.last()->text.equals("noted") && h.output.count == 2,
                "the first inference is retried before the memory tool runs") && ok;
    ok = expect(h.inference.submits == 3 && h.store.user_fact_count() == 1,
                "remember_fact ran once and promoted the fact") && ok;
    return ok;
}

// ---------------------------------------------------------------------------
// Multi-agent delegation (delegate_agent built-in)
// ---------------------------------------------------------------------------

bool test_sub_agent_delegation() {
    FixedHarness h(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 0}, nullptr, true, true,
                   true, true, false, false, false);
    bool ok = expect(!h.core.set_delegation_tools(true),
                     "delegation needs a sub-agent runner");
    FixedHarness with(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 0}, nullptr, true, true,
                      true, true, false, true, false);
    ok = expect(with.core.set_delegation_tools(true), "delegation enabled with a runner") && ok;
    ToolCatalog catalog;
    ToolName delegate_name;
    delegate_name.assign(kDelegateAgentTool);
    ok = expect(with.core.model_tool_catalog(catalog) &&
                    catalog.find(delegate_name) != nullptr &&
                    !catalog.find(delegate_name)->description.empty(),
                "delegate_agent is added to the model catalog") && ok;
    with.inference.push_tool(kDelegateAgentTool, "check the weather");
    with.inference.push_reply("the sub-agent says sunny");
    with.sub_agents.result.assign("sunny");
    AgentEvent event = text_event(1, "will it rain?");
    bool ok2 = expect(with.events.try_push(event), "queue accepts");
    with.core.tick(0);
    with.core.tick(0);  // route
    with.core.tick(0);  // inference submitted, poll pending? FakeInference returns ready on poll
    for (int i = 0; i < 12 && with.core.state() != AgentState::waiting_sub_agent; ++i) {
        with.core.tick(0);
    }
    ok = ok && ok2;
    ok = expect(with.core.state() == AgentState::waiting_sub_agent ||
                    with.sub_agents.submits == 1,
                "the turn waits for the sub-agent") && ok;
    ok = expect(with.sub_agents.submits == 1 &&
                    with.sub_agents.last_request.prompt.equals("check the weather") &&
                    std::strstr(with.sub_agents.last_request.context.c_str(), "task: will it rain?") !=
                        nullptr &&
                    with.sub_agents.last_request.event_id == 1 &&
                    with.tools.submits == 0,
                "the model tool call becomes a bounded sub-agent request, not an executor call") && ok;
    ok = expect(drain(with) && with.inference.submits == 2 &&
                    with.inference.request(1).steps.count == 1 &&
                    !with.inference.request(1).steps.items[0].failed &&
                    with.inference.request(1).steps.items[0].result.equals("sunny") &&
                    with.output.last()->text.equals("the sub-agent says sunny"),
                "the sub-agent result returns to the model as a tool step") && ok;

    // An empty prompt is a failed step, not a sub-agent call.
    FixedHarness empty(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 0}, nullptr, true, true,
                       true, true, false, true, false);
    ok = expect(empty.core.set_delegation_tools(true), "delegation enabled") && ok;
    empty.inference.push_tool(kDelegateAgentTool, "");
    empty.inference.push_reply("need a task");
    ok = expect(empty.events.try_push(text_event(1, "go")), "queue accepts") && ok;
    ok = expect(drain(empty) && empty.sub_agents.submits == 0 &&
                    empty.inference.request(1).steps.items[0].failed &&
                    empty.inference.request(1).steps.items[0].result.equals("empty sub-task"),
                "an empty sub-task is rejected without calling the runner") && ok;

    // Delegation also works without an executor at all.
    FixedHarness no_tools(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 0}, nullptr, true,
                          true, true, false, false, true, false);
    ok = expect(no_tools.core.set_delegation_tools(true), "delegation enabled") && ok;
    no_tools.inference.push_tool(kDelegateAgentTool, "echo hi");
    no_tools.inference.push_reply("done");
    ok = expect(no_tools.events.try_push(text_event(1, "go")), "queue accepts") && ok;
    ok = expect(drain(no_tools) && no_tools.sub_agents.submits == 1 &&
                    no_tools.output.last()->text.equals("done"),
                "built-in delegation needs no tool executor") && ok;
    return ok;
}

bool test_sub_agent_failure_retry_and_timeout() {
    // Failure is retried with a notice, then succeeds.
    FixedHarness h(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 1}, nullptr, true, true,
                   true, true, false, true, false);
    bool ok = expect(h.core.set_delegation_tools(true), "delegation enabled");
    h.inference.push_tool(kDelegateAgentTool, "research");
    h.inference.push_reply("got it");
    h.sub_agents.fail_polls_remaining = 1;
    ok = expect(h.events.try_push(text_event(1, "go")), "queue accepts") && ok;
    ok = expect(drain(h) && h.sub_agents.submits == 2 &&
                    h.output.responses[0].kind == ResponseKind::retry_notice &&
                    h.output.last()->kind == ResponseKind::reply,
                "a failed sub-agent is retried once and the result still reaches the model") && ok;

    // Retries exhausted: the model receives a failed step and can continue.
    FixedHarness dead(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 1}, nullptr, true, true,
                      true, true, false, true, false);
    ok = expect(dead.core.set_delegation_tools(true), "delegation enabled") && ok;
    dead.inference.push_tool(kDelegateAgentTool, "research");
    dead.inference.push_reply("fallback answer");
    dead.sub_agents.fail_polls_remaining = 100;
    ok = expect(dead.events.try_push(text_event(1, "go")), "queue accepts") && ok;
    ok = expect(drain(dead) && dead.sub_agents.submits == 2 &&
                    dead.inference.request(1).steps.items[0].failed &&
                    dead.inference.request(1).steps.items[0].result.equals("sub-agent failed") &&
                    dead.output.last()->text.equals("fallback answer"),
                "an exhausted sub-agent becomes a failed tool step for the model") && ok;

    // Timeout: with no retries it is a failed step "sub-agent timed out".
    FixedHarness slow(ContextBudget{}, AgentTimeouts{100}, AgentLimits{4, 0}, nullptr, true,
                      true, true, true, false, true, false);
    ok = expect(slow.core.set_delegation_tools(true), "delegation enabled") && ok;
    slow.inference.push_tool(kDelegateAgentTool, "slow");
    slow.inference.push_reply("timed out, sorry");
    slow.sub_agents.pending_polls = 100;
    ok = expect(slow.events.try_push(text_event(1, "go")), "queue accepts") && ok;
    for (int i = 0; i < 8 && slow.core.state() != AgentState::waiting_sub_agent; ++i) {
        slow.core.tick(0);
    }
    ok = expect(slow.core.state() == AgentState::waiting_sub_agent, "waiting for sub-agent") && ok;
    slow.core.tick(100);
    ok = expect(slow.core.tick(100) == TickResult::progress && slow.sub_agents.cancels == 1,
                "a timed-out sub-agent is cancelled") && ok;
    ok = expect(drain(slow, 100) && slow.inference.request(1).steps.items[0].failed &&
                    slow.inference.request(1).steps.items[0].result.equals("sub-agent timed out"),
                "the model receives a timed-out step and finishes the turn") && ok;

    // Submit refusal is a failed step too.
    FixedHarness refused(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 0}, nullptr, true,
                         true, true, true, false, true, false);
    ok = expect(refused.core.set_delegation_tools(true), "delegation enabled") && ok;
    refused.sub_agents.fail_submit = true;
    refused.inference.push_tool(kDelegateAgentTool, "x");
    refused.inference.push_reply("sorry");
    ok = expect(refused.events.try_push(text_event(1, "go")), "queue accepts") && ok;
    ok = expect(drain(refused) && refused.inference.request(1).steps.items[0].failed &&
                    refused.inference.request(1).steps.items[0].result.equals(
                        "sub-agent submission failed"),
                "a refused submission becomes a failed tool step") && ok;

    // Cancelling a turn waiting on the sub-agent cancels the runner request.
    FixedHarness cancel(ContextBudget{}, AgentTimeouts{}, AgentLimits{4, 0}, nullptr, true,
                        true, true, true, false, true, false);
    ok = expect(cancel.core.set_delegation_tools(true), "delegation enabled") && ok;
    cancel.sub_agents.pending_polls = 100;
    cancel.inference.push_tool(kDelegateAgentTool, "long");
    ok = expect(cancel.events.try_push(text_event(1, "go")), "queue accepts") && ok;
    for (int i = 0; i < 8 && cancel.core.state() != AgentState::waiting_sub_agent; ++i) {
        cancel.core.tick(0);
    }
    ok = expect(cancel.core.state() == AgentState::waiting_sub_agent && cancel.core.cancel_turn() &&
                    cancel.sub_agents.cancels == 1 && last_error_is(cancel, "turn cancelled"),
                "cancel_turn cancels an in-flight sub-agent") && ok;
    return ok;
}

// ---------------------------------------------------------------------------
// Cross-session user memory, implicit session policy and idle consolidation
// ---------------------------------------------------------------------------

bool test_cross_session_user_facts() {
    Harness h;
    bool ok = expect(h.core.set_memory_tools(true), "memory tools enabled");
    h.inference.push_tool(kRememberFactTool, "prefers green tea");
    h.inference.push_reply("noted");
    AgentEvent first = text_event(1, "remember I prefer green tea");
    ok = expect(h.events.try_push(first) && drain(h), "first task remembers a fact") && ok;
    ok = expect(h.store.user_fact_count() == 1, "the model fact was promoted to user memory") && ok;

    // A brand-new task sees the user fact even with no task-local facts.
    h.inference.push_reply("you like green tea");
    AgentEvent second = text_event(2, "what do I drink?");
    second.task_route_hint = TaskRouteHint::new_task;
    ok = expect(h.events.try_push(second) && drain(h), "a new task runs") && ok;
    const InferenceRequest& req = h.inference.requests[h.inference.request_count - 1];
    ok = expect(contains_text(req.memory.user_facts, "user: prefers green tea") &&
                    req.task.id != 1,
                "cross-session user facts are recalled into the new task") && ok;
    ok = expect(!contains_text(req.memory.protected_facts, "prefers green tea"),
                "the old task's protected facts stay task-scoped") && ok;

    // A store failure on user-fact recall fails the turn explicitly.
    FixedHarness broken;
    broken.store.fail_recall_user_facts = true;
    ok = expect(broken.events.try_push(text_event(1, "hi")), "queue accepts") && ok;
    broken.core.tick(0);
    ok = expect(!drain(broken) && last_error_is(broken, "task memory recall failed"),
                "a user-fact recall failure fails the turn instead of silently dropping facts") &&
         ok;

    // Store profile replacement shows up in recall.
    MemoryText profile;
    profile.assign("user: drinks green tea daily\n");
    ok = expect(h.store.replace_user_facts(profile), "profile replaced") && ok;
    MemoryContext ctx;
    Text q;
    ok = expect(h.store.recall_user_facts(ctx.user_facts, ctx.user_facts_truncated) &&
                    contains_text(ctx.user_facts, "drinks green tea daily"),
                "the consolidated profile is returned by recall_user_facts") && ok;
    return ok;
}

bool test_invalidate_fact_updates_user_facts() {
    Harness h;
    bool ok = expect(h.core.set_memory_tools(true), "memory tools enabled");
    h.inference.push_tool(kRememberFactTool, "lives in Paris");
    h.inference.push_reply("ok");
    ok = expect(h.events.try_push(text_event(1, "I live in Paris")) && drain(h) &&
                    h.store.user_fact_count() == 1,
                "fact promoted") && ok;
    h.inference.push_tool(kInvalidateFactTool, "lives in Paris");
    h.inference.push_reply("updated");
    AgentEvent moved = text_event(2, "I moved");
    moved.retention = RetentionPolicy::task_only;
    ok = expect(h.events.try_push(moved) && drain(h) && h.store.user_fact_count() == 0,
                "invalidating the fact removes it from cross-session memory") && ok;
    MemoryText facts;
    bool truncated = false;
    ok = expect(h.store.recall_user_facts(facts, truncated) &&
                    !contains_text(facts, "lives in Paris"),
                "the invalidated fact is gone from recall_user_facts") && ok;
    return ok;
}

bool test_idle_consolidation() {
    ConsolidationPolicy policy;
    policy.idle_delay_ms = 100;
    policy.min_interval_ms = 500;
    policy.target_bytes = 64;
    FixedHarness h(ContextBudget{}, AgentTimeouts{}, AgentLimits{}, nullptr, true, true, true,
                   true, false, false, true, policy);
    // Seed a promoted user fact directly (no turn involved).
    TaskSnapshot snapshot = make_snapshot(1, TaskStatus::active);
    MemoryEntry fact;
    fact.role = MemoryRole::fact;
    fact.protected_fact = true;
    fact.event_id = 1;
    fact.timestamp_ms = 10;
    fact.text.assign("likes tea");
    bool ok = expect(h.store.save(snapshot) && h.store.remember(1, fact), "fact seeded");
    Text match;
    match.assign("likes tea");
    ok = expect(h.store.promote_user_fact(1, match, 10), "fact promoted") && ok;
    h.core.set_wall_clock_ms(1700000000000ULL);
    h.curator.output.assign("user: likes tea\n");
    h.curator.pending_polls = 1;
    ok = expect(h.core.tick(0) == TickResult::idle && h.curator.submits == 0,
                "nothing happens before the idle delay") && ok;
    ok = expect(h.core.tick(50) == TickResult::idle && h.curator.submits == 0,
                "still idle before the delay elapses") && ok;
    ok = expect(h.core.tick(100) == TickResult::progress && h.curator.submits == 1 &&
                    h.core.consolidation_active(),
                "after the idle delay one consolidation starts") && ok;
    ok = expect(h.core.tick(100) == TickResult::waiting && h.curator.submits == 1,
                "while the curator is pending the core reports waiting") && ok;
    ok = expect(h.core.tick(101) == TickResult::progress && !h.core.consolidation_active(),
                "the curator result is applied on a later tick") && ok;
    ok = expect(h.curator.last_request.wall_ms == 1700000000000ULL &&
                    h.curator.last_request.target_bytes == 64 &&
                    contains_text(h.curator.last_request.user_facts, "user: likes tea"),
                "the curator receives the wall clock, target and gathered user facts") && ok;
    MemoryText facts;
    bool truncated = false;
    ok = expect(h.store.recall_user_facts(facts, truncated) &&
                    contains_text(facts, "likes tea"),
                "the consolidated profile is stored") && ok;

    // min_interval prevents an immediate second run even when idle.
    h.curator.pending_polls = 0;
    h.curator.output.assign("user: likes tea daily\n");
    h.core.set_wall_clock_ms(1700000001000ULL);
    ok = expect(h.core.tick(103) == TickResult::idle,
                "the idle clock restarts after a run") && ok;
    // Idle since 103; delay is reached at 203 but interval (100 -> 600) blocks.
    ok = expect(h.core.tick(203) == TickResult::idle && h.curator.submits == 1,
                "min_interval suppresses a second run") && ok;
    ok = expect(h.core.tick(600) == TickResult::progress && h.curator.submits == 2,
                "once both the idle delay and the interval pass, consolidation runs again") && ok;
    ok = expect(drain(h, 601), "consolidation finishes") && ok;

    // Tasks in flight postpone consolidation.
    h.curator.pending_polls = 0;
    h.core.set_wall_clock_ms(1700000002000ULL);
    h.inference.push_reply("hi");
    ok = expect(h.events.try_push(text_event(1, "hello")), "queue accepts") && ok;
    ok = expect(h.core.tick(2000) == TickResult::progress, "turn starts") && ok;
    const int before = h.curator.submits;
    for (int i = 0; i < 8 && h.core.active_turns() != 0; ++i) {
        h.core.tick(3000);
    }
    ok = expect(h.curator.submits == before, "no consolidation while a turn was in flight") && ok;

    // A curator failure or unchanged answer changes nothing.
    h.curator.changed = false;
    h.curator.output.clear();
    ok = expect(h.core.start_consolidation(), "manual start works while idle") && ok;
    const int submissions = h.curator.submits;
    ok = expect(h.core.tick(4000) == TickResult::idle && h.curator.submits == submissions,
                "an unchanged result reports no progress") && ok;
    h.curator.changed = true;
    h.curator.fail_poll = true;
    ok = expect(h.core.start_consolidation(), "manual start works") && ok;
    ok = expect(h.core.tick(4001) == TickResult::idle && !h.core.consolidation_active(),
                "a curator poll failure just ends the run") && ok;
    h.curator.fail_poll = false;
    h.store.fail_replace_user_facts = true;
    h.curator.output.assign("user: known\n");
    ok = expect(h.core.start_consolidation(), "manual start works") && ok;
    ok = expect(h.core.tick(4002) == TickResult::idle && !h.core.consolidation_active(),
                "a failed profile write does not keep the run active") && ok;

    // Curator timeout uses the wait timeout and cancels the request.
    FixedHarness slow(ContextBudget{}, AgentTimeouts{50}, AgentLimits{}, nullptr, true, true,
                      true, true, false, false, true, policy);
    ok = expect(slow.store.save(snapshot) && slow.store.remember(1, fact) &&
                    slow.store.promote_user_fact(1, match, 10),
                "fact seeded") && ok;
    slow.curator.pending_polls = 100;
    ok = expect(slow.core.tick(0) == TickResult::idle, "idle") && ok;
    ok = expect(slow.core.tick(100) == TickResult::progress && slow.curator.submits == 1,
                "consolidation started") && ok;
    ok = expect(slow.core.tick(100) == TickResult::waiting, "curator pending") && ok;
    ok = expect(slow.core.tick(150) == TickResult::idle && slow.curator.cancels == 1 &&
                    !slow.core.consolidation_active(),
                "a timed-out curator request is cancelled and the run ends") && ok;
    return ok;
}

bool test_session_policy_new_and_compact() {
    SessionPolicy session;
    session.new_session_gap_ms = 10000;
    SessionPolicy compact;
    compact.compact_after_turns = 2;
    FixedHarness h(ContextBudget{}, AgentTimeouts{}, AgentLimits{}, nullptr, true, true, true,
                   true, false, false, false, ConsolidationPolicy{}, session);
    Tracer tracer;
    h.core.set_tracer(&tracer);
    h.inference.push_reply("one");
    h.inference.push_reply("two");
    h.inference.push_reply("three");
    h.inference.push_reply("four");
    AgentEvent e1 = text_event(1, "first");
    e1.timestamp_ms = 1000;
    bool ok = expect(h.events.try_push(e1) && drain(h), "first turn runs");
    AgentEvent e2 = text_event(2, "second");
    e2.timestamp_ms = 5000;  // within the gap: still the same session
    ok = expect(h.events.try_push(e2) && drain(h) &&
                    h.output.last()->task_id == 1 && h.router.submits == 2,
                "a message within the gap continues the active task") && ok;
    AgentEvent e3 = text_event(3, "later");
    e3.timestamp_ms = 20000;  // 15 s after task 1 was updated: implicit new session
    ok = expect(h.events.try_push(e3) && drain(h), "third turn runs") && ok;
    ok = expect(h.output.last()->task_id == 2 && h.router.submits == 2,
                "after a long silence the core starts a new task without asking the router") && ok;
    ok = expect(tracer.count_kind(TraceKind::session_decision) == 1 &&
                    tracer.last_detail_of(TraceKind::session_decision) != nullptr &&
                    tracer.last_detail_of(TraceKind::session_decision)->equals("new"),
                "the implicit new-session decision is traced") && ok;

    // Explicit hints still win over the gap rule.
    AgentEvent forced = text_event(4, "continue the first");
    forced.timestamp_ms = 90000;
    forced.task_route_hint = TaskRouteHint::resume_task;
    forced.requested_task_id = 1;
    ok = expect(h.events.try_push(forced) && drain(h) && h.output.last()->task_id == 1,
                "a resume hint is not overridden by the gap rule") && ok;

    // compact_after_turns forces a proactive compression on the next turn.
    FixedHarness c(ContextBudget{}, AgentTimeouts{}, AgentLimits{}, nullptr, true, true, true,
                   true, false, false, false, ConsolidationPolicy{}, compact);
    Tracer ctracer;
    c.core.set_tracer(&ctracer);
    c.inference.push_reply("a");
    c.inference.push_reply("b");
    c.inference.push_reply("c");
    c.inference.push_reply("d");
    ok = expect(c.events.try_push(text_event(1, "one")) && drain(c) && c.compressor.submits == 0,
                "first turn needs no compaction") && ok;
    ok = expect(c.events.try_push(text_event(2, "two")) && drain(c) && c.compressor.submits == 0,
                "second turn sees turn_count 1: no compaction yet") && ok;
    ok = expect(c.events.try_push(text_event(3, "three")) && drain(c) &&
                    c.compressor.submits == 1 && c.output.last()->text.equals("c"),
                "at turn_count 2 the next continue compacts proactively") && ok;
    ok = expect(ctracer.count_kind(TraceKind::session_decision) == 1 &&
                    ctracer.last_detail_of(TraceKind::session_decision) != nullptr &&
                    ctracer.last_detail_of(TraceKind::session_decision)->equals("compact"),
                "the proactive compact decision is traced") && ok;
    ok = expect(c.events.try_push(text_event(4, "four")) && drain(c) &&
                    c.compressor.submits == 1,
                "turn_count 3 is not a compaction boundary") && ok;
    return ok;
}

bool test_to_string_tables() {
    using S = AgentState;
    using K = TraceKind;
    using O = TraceOutcome;
    bool ok = true;
    const struct {
        S state;
        const char* name;
    } states[] = {{S::idle, "idle"},
                  {S::waiting_task_route, "task_route"},
                  {S::waiting_compression, "compression"},
                  {S::waiting_inference, "inference"},
                  {S::waiting_network, "network"},
                  {S::waiting_tool, "tool"},
                  {S::waiting_approval, "approval"},
                  {S::waiting_sub_agent, "sub_agent"}};
    for (const auto& entry : states) {
        ok = expect(std::strcmp(to_string(entry.state), entry.name) == 0,
                    "state name matches") && ok;
    }
    const struct {
        K kind;
        const char* name;
    } kinds[] = {{K::turn_started, "turn_started"},
                 {K::wait_started, "wait_started"},
                 {K::wait_ended, "wait_ended"},
                 {K::tool_step, "tool_step"},
                 {K::approval_requested, "approval_requested"},
                 {K::approval_resolved, "approval_resolved"},
                 {K::turn_finished, "turn_finished"},
                 {K::turn_failed, "turn_failed"},
                 {K::retry_scheduled, "retry_scheduled"},
                 {K::retry_stopped, "retry_stopped"},
                 {K::session_decision, "session_decision"}};
    for (const auto& entry : kinds) {
        ok = expect(std::strcmp(to_string(entry.kind), entry.name) == 0,
                    "trace kind name matches") && ok;
    }
    const struct {
        O outcome;
        const char* name;
    } outcomes[] = {{O::none, "none"},
                    {O::ready, "ready"},
                    {O::failed, "failed"},
                    {O::timed_out, "timed_out"},
                    {O::cancelled, "cancelled"}};
    for (const auto& entry : outcomes) {
        ok = expect(std::strcmp(to_string(entry.outcome), entry.name) == 0,
                    "trace outcome name matches") && ok;
    }
    ok = expect(std::strcmp(to_string(static_cast<S>(200)), "unknown") == 0 &&
                    std::strcmp(to_string(static_cast<K>(200)), "unknown") == 0 &&
                    std::strcmp(to_string(static_cast<O>(200)), "unknown") == 0,
                "unknown enum values map to unknown") && ok;
    return ok;
}

}  // namespace

int main() {
    bool ok = test_router_submit_failure();
    ok = test_router_poll_failure_and_clarify() && ok;
    ok = test_route_request_and_snapshot_failures() && ok;
    ok = test_task_load_recall_and_archive_failures() && ok;
    ok = test_context_budget_and_token_counter_failures() && ok;
    ok = test_compression_failures_and_timeout() && ok;
    ok = test_inference_failures_and_invalid_decision() && ok;
    ok = test_inference_failure_detail() && ok;
    ok = test_remote_dispatch_failures_and_timeout() && ok;
    ok = test_tool_dispatch_failures() && ok;
    ok = test_memory_write_failures_in_finish() && ok;
    ok = test_publish_failures_and_tracing() && ok;
    ok = test_memory_tool_failures() && ok;
    ok = test_task_stack_route_request_failures() && ok;
    ok = test_task_stack_continue_and_new_task_rollback() && ok;
    ok = test_task_stack_resume_validation_and_active_limit() && ok;
    ok = test_memory_tool_without_executor() && ok;
    ok = test_task_stack_live_registry_protects_turns() && ok;
    ok = test_memory_tool_with_approval() && ok;
    ok = test_concurrent_approvals_can_be_answered_by_event() && ok;
    ok = test_task_stack_failed_route_leaves_no_orphan() && ok;
    ok = test_task_stack_continue_active_and_restore_rollback() && ok;
    ok = test_agent_core_idle_only_operations_and_erase_failures() && ok;
    ok = test_cancel_turn_in_each_state() && ok;
    ok = test_tool_catalog_configuration_errors() && ok;
    ok = test_retry_basic_notice_and_success() && ok;
    ok = test_retry_exhausted_calls_advisor() && ok;
    ok = test_retry_advisor_grants_round_once() && ok;
    ok = test_retry_advisor_stop_without_guidance() && ok;
    ok = test_retry_limits_are_bounded() && ok;
    ok = test_retry_backoff_waits_for_clock() && ok;
    ok = test_retry_timeout_and_backend_stages() && ok;
    ok = test_retry_cancel_and_disabled() && ok;
    ok = test_memory_tool_survives_retry() && ok;
    ok = test_sub_agent_delegation() && ok;
    ok = test_sub_agent_failure_retry_and_timeout() && ok;
    ok = test_cross_session_user_facts() && ok;
    ok = test_invalidate_fact_updates_user_facts() && ok;
    ok = test_idle_consolidation() && ok;
    ok = test_session_policy_new_and_compact() && ok;
    ok = test_to_string_tables() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "All agent core unit tests passed\n";
    return 0;
}
