#include "agent/agent_core.hpp"
#include "agent/basic_rules.hpp"
#include "linux_adapters.hpp"

#include <array>
#include <cstddef>
#include <iostream>
#include <string>

namespace {

class CapturingOutput final : public agent::IAgentOutput {
public:
    bool publish(const agent::AgentResponse& response) noexcept override {
        if (count_ == responses_.size()) {
            return false;
        }
        responses_[count_++] = response;
        return true;
    }

    std::size_t count() const noexcept { return count_; }
    const agent::AgentResponse& at(std::size_t index) const noexcept {
        return responses_[index];
    }

private:
    std::array<agent::AgentResponse, 32> responses_{};
    std::size_t count_ = 0;
};

struct Harness {
    agent::linux_port::FixedEventQueue events;
    agent::linux_port::LinuxAgentStore store;
    agent::linux_port::StubTaskRouter router;
    agent::linux_port::ApproxTokenCounter token_counter;
    agent::linux_port::BoundedExtractiveCompressor compressor;
    agent::BasicSensorRules rules;
    agent::linux_port::StubInferenceEngine inference;
    agent::linux_port::LoopbackNetworkClient network;
    agent::linux_port::DemoToolExecutor tools;
    CapturingOutput output;
    agent::AgentCore core;

    explicit Harness(agent::ContextBudget budget = {}, bool enable_inference = true)
        : core(events,
               store,
               router,
               store,
               token_counter,
               &compressor,
               rules,
               output,
               enable_inference ? &inference : nullptr,
               &network,
               &tools,
               budget) {}
};

class ClarifyingTaskRouter final : public agent::ITaskRouter {
public:
    bool submit(const agent::TaskRouteRequest&, agent::RequestId& id) noexcept override {
        id_ = 1;
        id = id_;
        active_ = true;
        return true;
    }

    agent::PollStatus poll(agent::RequestId id,
                          agent::TaskRouteDecision& decision) noexcept override {
        if (!active_ || id != id_) {
            return agent::PollStatus::failed;
        }
        decision = agent::TaskRouteDecision{};
        decision.action = agent::TaskRouteAction::clarify;
        decision.clarification.assign("Which task should I resume?");
        active_ = false;
        return agent::PollStatus::ready;
    }

private:
    agent::RequestId id_ = 0;
    bool active_ = false;
};

bool run_until_idle(agent::AgentCore& core) {
    for (std::size_t i = 0; i < 64; ++i) {
        const agent::TickResult result = core.tick();
        if (result == agent::TickResult::error) {
            return false;
        }
        if (result == agent::TickResult::idle) {
            return true;
        }
    }
    return false;
}

bool expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        return false;
    }
    return true;
}

template <std::size_t Capacity>
bool contains(const agent::FixedText<Capacity>& text, const char* needle) {
    const std::size_t needle_size = [&needle]() {
        std::size_t size = 0;
        while (needle[size] != '\0') {
            ++size;
        }
        return size;
    }();
    if (needle_size == 0 || needle_size > text.size()) {
        return false;
    }
    for (std::size_t start = 0; start + needle_size <= text.size(); ++start) {
        std::size_t offset = 0;
        while (offset < needle_size && text.data()[start + offset] == needle[offset]) {
            ++offset;
        }
        if (offset == needle_size) {
            return true;
        }
    }
    return false;
}

agent::AgentEvent text_event(std::uint32_t id, const char* text) {
    agent::AgentEvent event;
    event.id = id;
    event.timestamp_ms = id * 1000U;
    event.text.assign(text);
    return event;
}

bool test_fixed_text_bounds() {
    agent::FixedText<5> text;
    return expect(text.assign("four"), "FixedText should accept capacity minus one") &&
           expect(!text.append("x"), "FixedText should reject overflow") &&
           expect(text.equals("four"), "failed append should leave text unchanged");
}

bool test_archive_opt_in_policy() {
    using namespace agent;
    linux_port::LinuxAgentStore store;
    TaskSnapshot task;
    task.id = 41;
    task.status = TaskStatus::active;
    task.title.assign("privacy test");
    bool ok = expect(store.save(task), "task snapshot should be saved");

    MemoryEntry private_entry;
    private_entry.event_id = 1;
    private_entry.timestamp_ms = 1000;
    private_entry.protected_fact = true;
    private_entry.text.assign("private address 10 main street");
    ok = expect(store.remember(task.id, private_entry),
                "task-only memory should remain available in task scope") && ok;

    Text query;
    query.assign("private address");
    ArchiveResults results;
    ok = expect(store.search_archive(task.id, query, results) && results.count == 0,
                "task-only data should not enter the archive") && ok;
    MemoryContext context;
    ok = expect(store.recall(task.id, query, context) &&
                    contains(context.protected_facts, "private address"),
                "protected task-only data should remain in task context") && ok;

    MemoryEntry authorized;
    authorized.event_id = 2;
    authorized.timestamp_ms = 2000;
    authorized.retention = RetentionPolicy::archive_allowed;
    authorized.text.assign("order reference AB-771");
    ok = expect(store.remember(task.id, authorized),
                "explicitly authorized memory should be archived") && ok;
    query.assign("AB-771");
    ok = expect(store.search_archive(task.id, query, results) && results.count == 1,
                "authorized archive records should be immediately searchable") && ok;
    return ok;
}

bool test_reply_tools_and_remote_routing() {
    using namespace agent;
    Harness harness;

    AgentEvent first = text_event(1, "hello");
    bool ok = expect(harness.events.try_push(first), "queue should accept user input") &&
              expect(run_until_idle(harness.core), "reply flow should return to idle") &&
              expect(harness.output.count() == 1, "reply should be published") &&
              expect(harness.output.at(0).text.starts_with("Linux demo: "),
                     "stub inference should reply") &&
              expect(harness.output.at(0).task_id == 1, "first message should create a task");

    AgentEvent tool = text_event(2, "tool:lamp on");
    ok = expect(harness.events.try_push(tool), "queue should accept tool request") &&
         expect(run_until_idle(harness.core), "tool flow should return to idle") &&
         expect(harness.output.at(1).text.equals("tool: lamp on"),
                "tool result should be published") &&
         expect(harness.output.at(1).task_id == 1, "tool reply should remain in active task") && ok;

    AgentEvent remote = text_event(3, "remote:weather");
    ok = expect(harness.events.try_push(remote), "queue should accept remote request") &&
         expect(run_until_idle(harness.core), "remote flow should return to idle") &&
         expect(harness.output.at(2).text.equals("Linux remote stub: remote:weather"),
                "remote result should be published") && ok;

    TaskSnapshot snapshot;
    ok = expect(harness.store.load(1, snapshot), "active task snapshot should persist") &&
         expect(snapshot.turn_count == 3, "snapshot should track completed turns") && ok;
    return ok;
}

bool test_task_stack_snapshot_and_resume() {
    using namespace agent;
    Harness harness;

    AgentEvent first = text_event(1, "debug the sensor driver");
    bool ok = expect(harness.events.try_push(first), "queue should accept first task") &&
              expect(run_until_idle(harness.core), "first task should complete") &&
              expect(harness.output.at(0).task_id == 1, "first task id should be stable");

    AgentEvent second = text_event(2, "plan a weekend trip");
    second.task_route_hint = TaskRouteHint::new_task;
    ok = expect(harness.events.try_push(second), "queue should accept new-task event") &&
         expect(run_until_idle(harness.core), "new task should complete") &&
         expect(harness.output.at(1).task_id == 2, "new task should get a distinct id") && ok;

    TaskSnapshot first_snapshot;
    TaskSnapshot second_snapshot;
    ok = expect(harness.store.load(1, first_snapshot) &&
                    first_snapshot.status == TaskStatus::suspended,
                "starting a task should snapshot and suspend the previous task") &&
         expect(harness.store.load(2, second_snapshot) &&
                    second_snapshot.status == TaskStatus::active,
                "new task should be marked active") && ok;

    AgentEvent resume = text_event(3, "continue with the driver fix");
    resume.task_route_hint = TaskRouteHint::resume_task;
    resume.requested_task_id = 1;
    ok = expect(harness.events.try_push(resume), "queue should accept resume event") &&
         expect(run_until_idle(harness.core), "resumed task should complete") &&
         expect(harness.output.at(2).task_id == 1, "resume should restore the requested task") &&
         expect(harness.router.last_request().suspended_tasks.count == 1 &&
                    harness.router.last_request().suspended_tasks.items[0].id == 1,
                "router should receive suspended task candidates") && ok;
    ok = expect(contains(harness.inference.last_request().memory.recent,
                         "debug the sensor driver") &&
                    !contains(harness.inference.last_request().memory.recent,
                              "plan a weekend trip"),
                "restored task should recover its own context without cross-task leakage") && ok;

    TaskStack restarted(harness.store);
    ok = expect(restarted.restore(2), "task snapshot should restore into a fresh stack") &&
         expect(restarted.active_task().id == 2, "restored stack should activate requested task") &&
         expect(harness.store.load(1, first_snapshot) &&
                    first_snapshot.status == TaskStatus::suspended,
                "restoring another task should suspend the prior active task") && ok;
    return ok;
}

bool test_core_restores_persisted_task() {
    using namespace agent;
    Harness harness;
    TaskSnapshot persisted;
    persisted.id = 77;
    persisted.status = TaskStatus::suspended;
    persisted.title.assign("restored build task");
    persisted.summary.assign("last known task summary");
    bool ok = expect(harness.store.save(persisted), "persisted snapshot should be seeded") &&
              expect(harness.core.restore_task(77),
                     "AgentCore should expose startup snapshot restoration");

    AgentEvent event = text_event(1, "continue build");
    ok = expect(harness.events.try_push(event), "queue should accept restored task input") &&
         expect(run_until_idle(harness.core), "restored task should process input") &&
         expect(harness.output.at(0).task_id == 77,
                "restored task id should remain stable") &&
         expect(harness.inference.last_request().task.summary.equals("last known task summary"),
                "restored summary should be supplied to inference") && ok;
    return ok;
}

bool test_ambiguous_route_requests_clarification() {
    using namespace agent;
    linux_port::FixedEventQueue events;
    linux_port::LinuxAgentStore store;
    ClarifyingTaskRouter router;
    linux_port::ApproxTokenCounter token_counter;
    linux_port::BoundedExtractiveCompressor compressor;
    BasicSensorRules rules;
    linux_port::StubInferenceEngine inference;
    CapturingOutput output;
    AgentCore core(events,
                   store,
                   router,
                   store,
                   token_counter,
                   &compressor,
                   rules,
                   output,
                   &inference,
                   nullptr,
                   nullptr);

    AgentEvent event = text_event(1, "continue where we left off");
    bool ok = expect(events.try_push(event), "queue should accept ambiguous task request") &&
              expect(core.tick() == TickResult::progress &&
                         core.state() == AgentState::waiting_task_route,
                     "task routing should be an explicit asynchronous state") &&
              expect(core.tick() == TickResult::progress,
                     "router clarification should be published") &&
              expect(output.count() == 1 &&
                         output.at(0).text.equals("Which task should I resume?") &&
                         output.at(0).task_id == 0,
                     "ambiguous intent should ask instead of silently creating a task");
    TaskSnapshotList snapshots;
    ok = expect(store.list_snapshots(snapshots) && snapshots.count == 0,
                "clarification should not mutate task snapshots") && ok;
    return ok;
}

bool test_sensor_rules_without_inference() {
    using namespace agent;
    Harness harness({}, false);

    AgentEvent wake;
    wake.id = 1;
    wake.kind = EventKind::sensor;
    wake.sensor = SensorCode::wake_word;
    bool ok = expect(harness.events.try_push(wake), "queue should accept wake event") &&
              expect(run_until_idle(harness.core), "rule-only flow should return to idle") &&
              expect(harness.output.at(0).text.equals("wake acknowledged"),
                     "MCU-style rule path should work without inference");

    AgentEvent threshold;
    threshold.id = 2;
    threshold.kind = EventKind::sensor;
    threshold.sensor = SensorCode::threshold;
    threshold.text.assign("temperature=91");
    ok = expect(harness.events.try_push(threshold), "queue should accept threshold event") &&
         expect(run_until_idle(harness.core), "sensor tool flow should return to idle") &&
         expect(harness.output.at(1).text.equals("alert: temperature=91"),
                "threshold rule should dispatch a tool without inference") && ok;
    return ok;
}

bool test_archive_and_hysteresis_compression() {
    using namespace agent;
    ContextBudget budget;
    budget.max_tokens = 160;
    budget.trigger_percent = 80;
    budget.target_percent = 50;
    Harness harness(budget);

    AgentEvent seed = text_event(1, "invoice reference ZX-9921 for blue chair");
    seed.retention = RetentionPolicy::archive_allowed;
    seed.protected_fact = true;
    bool ok = expect(harness.events.try_push(seed), "queue should accept archiveable fact") &&
              expect(run_until_idle(harness.core), "seed conversation should complete");
    const TaskId task_id = harness.core.tasks().active_task().id;

    for (std::uint32_t i = 2; i < 9; ++i) {
        MemoryEntry entry;
        entry.role = (i % 2U) == 0 ? MemoryRole::user : MemoryRole::agent;
        entry.event_id = i;
        entry.timestamp_ms = i * 1000U;
        entry.retention = RetentionPolicy::archive_allowed;
        const std::string payload(100, static_cast<char>('a' + (i % 20U)));
        entry.text.assign(payload.c_str());
        ok = expect(harness.store.remember(task_id, entry),
                    "bounded task memory should accept test history") && ok;
    }

    AgentEvent followup = text_event(9, "continue the task");
    followup.retention = RetentionPolicy::archive_allowed;
    ok = expect(harness.events.try_push(followup), "queue should accept follow-up") &&
         expect(run_until_idle(harness.core), "compression flow should return to idle") &&
         expect(harness.compressor.submission_count() == 1,
                "context at the high-water mark should trigger compression") &&
         expect(harness.compressor.last_target_tokens() == 80,
                "compression target should be the 50 percent low-water mark") &&
         expect(harness.store.archive_size(task_id) >= 8,
                "authorized exact turns should be archived before compaction") &&
         expect(!harness.core.tasks().active_task().summary.empty(),
                "extractive short-term summary should be saved in the task snapshot") &&
         expect(contains(harness.inference.last_request().memory.protected_facts, "ZX-9921"),
                "protected fact should survive context compression") && ok;

    std::uint32_t compressed_tokens = 0;
    ok = expect(harness.token_counter.count(harness.inference.last_request().task,
                                           harness.inference.last_request().event,
                                           harness.inference.last_request().memory,
                                           compressed_tokens) &&
                    compressed_tokens <= 80,
                "compressed prompt should settle at or below the 50 percent target") && ok;

    AgentEvent recall = text_event(10, "what was that invoice again?");
    recall.search_archive = true;
    recall.archive_query.assign("ZX-9921");
    const bool queued = harness.events.try_push(recall);
    const bool completed = queued && run_until_idle(harness.core);
    if (queued && !completed && harness.output.count() > 0) {
        std::cerr << "archive query error: "
                  << harness.output.at(harness.output.count() - 1).text.c_str() << '\n';
    }
    ok = expect(queued, "queue should accept archive query") &&
         expect(completed, "archive retrieval flow should complete") &&
         expect(contains(harness.inference.last_request().memory.archive, "ZX-9921"),
                "archive retrieval should restore the exact earlier fact") && ok;
    return ok;
}

bool test_fixed_queue_capacity() {
    using namespace agent;
    linux_port::FixedEventQueue queue;
    AgentEvent event;
    for (std::size_t i = 0; i < linux_port::FixedEventQueue::kCapacity; ++i) {
        if (!queue.try_push(event)) {
            return expect(false, "queue should accept events up to fixed capacity");
        }
    }
    return expect(!queue.try_push(event), "queue should reject overflow without allocation");
}

}  // namespace

int main() {
    bool ok = test_fixed_text_bounds();
    ok = test_archive_opt_in_policy() && ok;
    ok = test_reply_tools_and_remote_routing() && ok;
    ok = test_task_stack_snapshot_and_resume() && ok;
    ok = test_core_restores_persisted_task() && ok;
    ok = test_ambiguous_route_requests_clarification() && ok;
    ok = test_sensor_rules_without_inference() && ok;
    ok = test_archive_and_hysteresis_compression() && ok;
    ok = test_fixed_queue_capacity() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "All core tests passed\n";
    return 0;
}
