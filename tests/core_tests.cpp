#include "agent/agent_core.hpp"
#include "agent/basic_rules.hpp"
#include "agent/capability.hpp"
#include "agent/compressor_chain.hpp"
#include "agent/realtime_bridge.hpp"
#include "agent/tool_selector.hpp"
#include "linux_adapters.hpp"
#include "realtime_loopback.hpp"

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
                         core.turn_state(0) == AgentState::waiting_task_route,
                     "task routing should be an explicit asynchronous state") &&
              expect(core.tick() == TickResult::progress,
                     "router clarification should be published") &&
              expect(output.count() == 1 &&
                         output.at(0).text.equals("Which task should I resume?") &&
                         output.at(0).task_id == 0,
                     "ambiguous intent should ask instead of silently creating a task");
    TaskSnapshotList snapshots;
    TaskSnapshot active;
    bool found = true;
    ok = expect(store.list_suspended(snapshots) && snapshots.count == 0 &&
                    store.load_active(active, found) && !found,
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

bool test_realtime_session_contract() {
    using namespace agent;
    using namespace agent::linux_port;

    LoopbackRealtimeSession session;
    RealtimeSessionConfig config;
    config.model.assign("loopback-realtime");
    config.input_modalities =
        modality_mask(RealtimeModality::text) |
        modality_mask(RealtimeModality::audio) |
        modality_mask(RealtimeModality::image) |
        modality_mask(RealtimeModality::video);
    config.output_modalities =
        modality_mask(RealtimeModality::text) |
        modality_mask(RealtimeModality::audio);
    config.endpoint_mode = RealtimeEndpointMode::manual;
    config.receive_window = 1;

    bool ok = expect(config.is_valid(), "realtime session config should validate");
    RealtimeSessionConfig semantic_config = config;
    semantic_config.endpoint_mode = RealtimeEndpointMode::semantic_endpointing;
    semantic_config.semantic_min_silence_ms = 900;
    semantic_config.semantic_max_wait_ms = 1500;
    ok = expect(semantic_config.is_valid(),
                "semantic endpoint settings should accept a bounded wait range") && ok;
    semantic_config.semantic_max_wait_ms = 800;
    ok = expect(!semantic_config.is_valid(),
                "semantic endpoint settings should reject an inverted wait range") && ok;
    semantic_config.semantic_max_wait_ms = 1500;
    LoopbackRealtimeSession semantic_session;
    ok = expect(semantic_session.open(53, semantic_config) == RealtimeResult::unsupported,
                "loopback should reject semantic VAD it does not implement") && ok;
    RealtimeSessionConfig rtc_required = config;
    rtc_required.transport = RealtimeTransportPreference::require_rtc_media;
    LoopbackRealtimeSession rtc_session;
    ok = expect(rtc_session.open(54, rtc_required) == RealtimeResult::unsupported,
                "required RTC transport should fail when the adapter lacks RTC") && ok;
    config.transport = RealtimeTransportPreference::prefer_rtc_media;
    ok = expect(session.open(54, RealtimeSessionConfig{}) ==
                         RealtimeResult::invalid_argument,
                     "session setup should reject a missing model") &&
              expect(session.open(55, config) == RealtimeResult::accepted,
                     "preferred RTC may fall back to a WebSocket-capable adapter") && ok;

    RealtimeEvent event;
    ok = expect(session.poll(event) == RealtimePollStatus::ready &&
                    event.kind == RealtimeEventKind::session_ready &&
                    event.session_id == 55 &&
                    event.negotiation.media_transport ==
                        RealtimeMediaTransport::websocket &&
                    event.negotiation.endpoint_mode == RealtimeEndpointMode::manual,
                "session readiness should report negotiated transport and endpoint") && ok;

    RealtimeTurnOptions options;
    options.automatic_response = false;
    ok = expect(session.begin_turn(55, 7, options) == RealtimeResult::accepted,
                "session should start a logical turn") && ok;
    ok = expect(session.poll(event) == RealtimePollStatus::ready &&
                    event.kind == RealtimeEventKind::turn_started &&
                    event.turn_id == 7,
                "turn start should be observable") && ok;

    RealtimeInputPacket packet;
    packet.session_id = 55;
    packet.turn_id = 7;
    packet.payload.modality = RealtimeModality::audio;
    packet.payload.encoding = RealtimeEncoding::opus;
    packet.payload.frame_id = 1;
    packet.payload.total_bytes = 4;
    packet.payload.size = 4;
    packet.payload.final_fragment = true;
    std::array<std::uint8_t, kRealtimePayloadCapacity> media_bytes{};
    media_bytes[0] = 0x11;
    media_bytes[1] = 0x22;
    media_bytes[2] = 0x33;
    media_bytes[3] = 0x44;
    packet.media.data = media_bytes.data();
    packet.media.size = packet.payload.size;

    // A payload that claims bytes the view does not provide is malformed.
    RealtimeInputPacket bad_media = packet;
    bad_media.sequence = 1;
    bad_media.media.size = 0;
    ok = expect(session.send(bad_media) == RealtimeResult::invalid_argument,
                "media view must match the payload size") && ok;
    bad_media.media.size = 3;
    ok = expect(session.send(bad_media) == RealtimeResult::invalid_argument,
                "truncated media view must be rejected") && ok;

    for (std::uint32_t sequence = 1;
         sequence <= LoopbackRealtimeSession::kUploadQueueCapacity;
         ++sequence) {
        packet.sequence = sequence;
        packet.payload.frame_id = sequence;
        media_bytes[0] = static_cast<std::uint8_t>(sequence);
        ok = expect(session.send(packet) == RealtimeResult::accepted,
                    "bounded upload queue should accept packets up to capacity") && ok;
    }
    packet.sequence = static_cast<std::uint32_t>(
        LoopbackRealtimeSession::kUploadQueueCapacity + 1);
    packet.payload.frame_id = packet.sequence;
    ok = expect(session.send(packet) == RealtimeResult::would_block,
                "full upload queue should report backpressure instead of dropping") && ok;

    RealtimeInputPacket uploaded;
    RealtimeMediaView uploaded_media;
    ok = expect(session.take_uploaded(uploaded, uploaded_media) &&
                    uploaded.sequence == 1 &&
                    uploaded_media.size == 4 &&
                    uploaded_media.data != nullptr &&
                    uploaded_media.data[0] == 0x01 &&
                    uploaded_media.data[3] == 0x44,
                "transport progress should free the oldest upload slot and expose "
                "its own adapter-owned copy of the bytes") && ok;
    // Retry the blocked packet with the same sequence after a slot frees up.
    media_bytes[0] = static_cast<std::uint8_t>(packet.sequence);
    ok = expect(session.send(packet) == RealtimeResult::accepted,
                "blocked packet should be retryable with the same sequence") && ok;
    // Each taken upload must report its own bytes, not the slot it shifted into.
    std::uint32_t drained = 0;
    while (session.take_uploaded(uploaded, uploaded_media)) {
        ok = expect(uploaded_media.size == 4 &&
                        uploaded_media.data[0] ==
                            static_cast<std::uint8_t>(uploaded.sequence),
                    "each dequeued upload keeps its own media bytes") && ok;
        ++drained;
    }
    ok = expect(drained == LoopbackRealtimeSession::kUploadQueueCapacity,
                "draining should visit every queued upload once") && ok;

    RealtimeInputPacket image;
    image.session_id = 55;
    image.turn_id = 7;
    image.payload.modality = RealtimeModality::image;
    image.payload.encoding = RealtimeEncoding::jpeg;
    image.payload.frame_id = 90;
    image.payload.total_bytes = 6;
    image.payload.width = 2;
    image.payload.height = 2;
    image.payload.size = 4;
    image.payload.final_fragment = false;
    image.media.data = media_bytes.data();
    image.media.size = image.payload.size;
    image.sequence = 5;
    ok = expect(session.send(image) == RealtimeResult::invalid_argument,
                "sequence reuse must be rejected after an accepted packet") && ok;
    image.sequence = 6;
    ok = expect(session.send(image) == RealtimeResult::accepted,
                "first image fragment should be accepted") && ok;
    image.sequence = 7;
    image.payload.byte_offset = 4;
    image.payload.size = 2;
    image.media.size = image.payload.size;
    image.payload.final_fragment = true;
    ok = expect(session.send(image) == RealtimeResult::accepted,
                "final image fragment should complete the frame") && ok;
    ok = expect(session.abort_media_frame(55, 7, 90) == RealtimeResult::accepted &&
                    !session.take_uploaded(uploaded),
                "aborting an image frame should remove queued fragments") && ok;

    RealtimeInputPacket video;
    video.session_id = 55;
    video.turn_id = 7;
    video.sequence = 8;
    video.payload.modality = RealtimeModality::video;
    video.payload.encoding = RealtimeEncoding::h264_annexb;
    video.payload.frame_id = 91;
    video.payload.total_bytes = 8;
    video.payload.width = 640;
    video.payload.height = 360;
    video.payload.size = 8;
    video.payload.final_fragment = true;
    video.payload.key_frame = true;
    video.media.data = media_bytes.data();
    video.media.size = video.payload.size;
    ok = expect(session.send(video) == RealtimeResult::accepted &&
                    session.take_uploaded(uploaded) &&
                    uploaded.payload.modality == RealtimeModality::video &&
                    uploaded.payload.key_frame,
                "H.264 video frames should preserve timestamp and keyframe metadata") && ok;

    packet.sequence = 9;
    packet.media = RealtimeMediaView{};
    packet.payload.modality = RealtimeModality::text;
    packet.payload.encoding = RealtimeEncoding::utf8;
    packet.payload.frame_id = 0;
    packet.payload.total_bytes = 0;
    packet.payload.size = 0;
    packet.payload.final_fragment = true;
    packet.payload.text.assign("look at this image");
    ok = expect(session.send(packet) == RealtimeResult::accepted,
                "text can share a realtime turn with media") && ok;
    ok = expect(session.take_uploaded(uploaded) && uploaded.payload.text.equals(
                    "look at this image"),
                "transport adapter should own a copy of accepted input") && ok;

    ok = expect(session.end_input(55, 7) == RealtimeResult::accepted &&
                    session.request_response(55, 7) == RealtimeResult::accepted,
                "manual turn should support end-input and response-create controls") && ok;

    RealtimeEvent audio;
    audio.turn_id = 7;
    audio.kind = RealtimeEventKind::output_audio;
    audio.requires_ack = true;
    audio.payload.modality = RealtimeModality::audio;
    audio.payload.encoding = RealtimeEncoding::opus;
    audio.payload.frame_id = 1;
    audio.payload.total_bytes = 2;
    audio.payload.size = 2;
    audio.payload.final_fragment = true;
    std::array<std::uint8_t, kRealtimePayloadCapacity> downlink_bytes{};
    downlink_bytes[0] = 0xAB;
    downlink_bytes[1] = 0xCD;
    RealtimeMediaView downlink_media;
    downlink_media.data = downlink_bytes.data();
    downlink_media.size = 2;
    ok = expect(session.inject_server_event(audio) == RealtimeResult::invalid_argument,
                "audio events must carry a matching media view") && ok;
    ok = expect(session.inject_server_event(audio, downlink_media) ==
                    RealtimeResult::accepted,
                "loopback should inject a server audio event") && ok;
    ok = expect(session.inject_server_event(audio, downlink_media) ==
                    RealtimeResult::would_block,
                "receive window should bound unacknowledged media") && ok;
    ok = expect(session.acknowledge(55, 3) == RealtimeResult::invalid_argument,
                "media cannot be acknowledged before it is polled by the consumer") && ok;
    ok = expect(session.poll(event) == RealtimePollStatus::ready &&
                    event.kind == RealtimeEventKind::output_audio &&
                    event.requires_ack,
                "downlink audio should be delivered as a typed event") && ok;
    RealtimeMediaView borrowed;
    ok = expect(!session.borrow_media(55, event.event_id + 1, borrowed),
                "undelivered event should not expose media") && ok;
    ok = expect(session.borrow_media(55, event.event_id, borrowed) &&
                    borrowed.size == 2 && borrowed.data != nullptr &&
                    borrowed.data[0] == 0xAB && borrowed.data[1] == 0xCD,
                "borrowed media should expose the adapter-owned audio bytes") && ok;
    ok = expect(session.acknowledge(55, event.event_id) == RealtimeResult::accepted,
                "consumer should return credit after accepting playback data") && ok;
    ok = expect(!session.borrow_media(55, event.event_id, borrowed),
                "acknowledged media should no longer be borrowable") && ok;
    ok = expect(session.inject_server_event(audio, downlink_media) ==
                    RealtimeResult::accepted,
                "acknowledgement should return receive capacity") && ok;
    ok = expect(session.poll(event) == RealtimePollStatus::ready &&
                    session.acknowledge(55, event.event_id) == RealtimeResult::accepted,
                "subsequent media event should be independently acknowledged") && ok;

    RealtimeEvent text_delta;
    text_delta.turn_id = 7;
    text_delta.kind = RealtimeEventKind::output_text_delta;
    text_delta.payload.text.assign("hello");
    ok = expect(session.inject_server_event(text_delta) == RealtimeResult::accepted &&
                    session.poll(event) == RealtimePollStatus::ready &&
                    event.kind == RealtimeEventKind::output_text_delta &&
                    event.payload.text.equals("hello"),
                "text deltas should be delivered independently from audio") && ok;

    ok = expect(session.interrupt(55, 7, 12) == RealtimeResult::accepted &&
                    session.poll(event) == RealtimePollStatus::ready &&
                    event.kind == RealtimeEventKind::response_interrupted &&
                    event.response_id == 12,
                "barge-in should produce an explicit response interruption") && ok;
    ok = expect(session.reconnect(55, event.sequence) == RealtimeResult::unsupported,
                "loopback should report that session resumption is unsupported") && ok;
    ok = expect(session.close(55) == RealtimeResult::accepted &&
                    session.poll(event) == RealtimePollStatus::ready &&
                    event.kind == RealtimeEventKind::session_closed &&
                    session.poll(event) == RealtimePollStatus::closed,
                "closing should drain a final event before reporting closed") && ok;
    return ok;
}

bool test_realtime_discontinuity_and_failure() {
    using namespace agent;
    using namespace agent::linux_port;

    RealtimeSessionConfig config;
    config.model.assign("loopback-realtime");
    config.endpoint_mode = RealtimeEndpointMode::manual;

    LoopbackRealtimeSession session;
    bool ok = expect(session.open(70, config) == RealtimeResult::accepted,
                     "plain audio session should open");
    RealtimeEvent event;
    while (session.poll(event) == RealtimePollStatus::ready) {
    }

    std::array<std::uint8_t, 4> bytes{};
    RealtimeInputPacket audio;
    audio.session_id = 70;
    audio.turn_id = 20;
    audio.payload.modality = RealtimeModality::audio;
    audio.payload.encoding = RealtimeEncoding::opus;
    audio.payload.total_bytes = 4;
    audio.payload.size = 4;
    audio.payload.final_fragment = true;
    audio.media.data = bytes.data();
    audio.media.size = 4;

    ok = expect(session.begin_turn(70, 20, RealtimeTurnOptions{}) ==
                    RealtimeResult::accepted,
                "turn for discontinuity check should start") && ok;
    audio.sequence = 1;
    audio.payload.frame_id = 1;
    ok = expect(session.send(audio) == RealtimeResult::accepted, "audio accepted") && ok;
    audio.sequence = 2;
    audio.payload.frame_id = 2;
    ok = expect(session.send(audio) == RealtimeResult::accepted, "audio accepted") && ok;

    ok = expect(session.interrupt(70, 20, 5) == RealtimeResult::accepted &&
                    session.dropped_audio_fragments() == 2,
                "interrupt should record the discarded, unsent audio fragments") && ok;
    while (session.poll(event) == RealtimePollStatus::ready) {
    }

    ok = expect(session.begin_turn(70, 21, RealtimeTurnOptions{}) ==
                    RealtimeResult::accepted,
                "post-interrupt turn should start") && ok;
    audio.turn_id = 21;
    audio.sequence = 3;
    audio.payload.frame_id = 3;
    ok = expect(session.send(audio) == RealtimeResult::accepted, "audio accepted") && ok;
    RealtimeInputPacket uploaded;
    ok = expect(session.take_uploaded(uploaded) && uploaded.payload.discontinuity,
                "first audio after barge-in must be flagged as a discontinuity") && ok;
    audio.sequence = 4;
    audio.payload.frame_id = 4;
    ok = expect(session.send(audio) == RealtimeResult::accepted &&
                    session.take_uploaded(uploaded) && !uploaded.payload.discontinuity,
                "continuity flag should clear once the gap has been signalled") && ok;

    LoopbackRealtimeSession failed_session;
    ok = expect(failed_session.open(71, config) == RealtimeResult::accepted,
                "second session should open") && ok;
    while (failed_session.poll(event) == RealtimePollStatus::ready) {
    }
    failed_session.fail_transport();
    ok = expect(failed_session.poll(event) == RealtimePollStatus::failed,
                "transport failure should surface as RealtimePollStatus::failed") && ok;
    return ok;
}

bool test_realtime_bridge_turns_and_memory() {
    using namespace agent;
    using namespace agent::linux_port;

    LinuxAgentStore store;
    TaskStack tasks(store);
    StubTaskRouter router;
    DemoToolExecutor tools;
    LoopbackRealtimeSession session;
    RealtimeAgentBridge bridge(session, tasks, router, store, &tools, nullptr);

    RealtimeSessionConfig config;
    config.model.assign("loopback-realtime");
    config.endpoint_mode = RealtimeEndpointMode::manual;
    bool ok = expect(session.open(90, config) == RealtimeResult::accepted,
                     "bridge session should open");

    struct Sink final : RealtimeAgentBridge::IOutputSink {
        std::array<std::uint32_t, 8> audio_events{};
        std::size_t audio_count = 0;
        Text text;
        bool on_text_delta(const Text& delta) noexcept override {
            return text.append(delta.c_str(), delta.size());
        }
        bool on_audio(const RealtimeEvent& event) noexcept override {
            if (audio_count == audio_events.size()) {
                return false;
            }
            audio_events[audio_count++] = event.event_id;
            return true;
        }
    } sink;
    bridge.set_output_sink(&sink);

    RealtimeEvent e;
    while (session.poll(e) == RealtimePollStatus::ready) {
    }

    // The stub router and tool executor each resolve after one extra poll, so
    // pump until quiescent. pump() itself never blocks.
    auto settle = [&bridge](RealtimeSessionId s, RealtimeTurnId t,
                            std::uint32_t now) {
        for (int i = 0; i < 6; ++i) {
            if (!bridge.pump(s, t, now)) {
                return false;
            }
            if (!bridge.routing_pending()) {
                return true;
            }
        }
        return !bridge.routing_pending();
    };

    // Turn 1: transcript -> new task, text deltas -> sink, completed -> memory.
    ok = expect(session.begin_turn(90, 1, RealtimeTurnOptions{}) ==
                    RealtimeResult::accepted,
                "turn 1 begins") && ok;
    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::input_transcript_final;
    e.turn_id = 1;
    e.message.assign("book a table");
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted,
                "transcript injected") && ok;
    ok = expect(bridge.pump(90, 1, 1000) && bridge.routing_pending(),
                "routing is asynchronous") && ok;
    ok = expect(settle(90, 1, 1000) && !bridge.routing_pending() &&
                    bridge.bound_task() == 1 &&
                    bridge.transcripts_recorded() == 1,
                "later pumps resolve the route and record the transcript") && ok;

    for (const char* piece : {"Sure", ", ", "table for two"}) {
        e = RealtimeEvent{};
        e.kind = RealtimeEventKind::output_text_delta;
        e.turn_id = 1;
        e.payload.text.assign(piece);
        ok = expect(session.inject_server_event(e) == RealtimeResult::accepted,
                    "text delta injected") && ok;
    }
    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::response_completed;
    e.turn_id = 1;
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted,
                "completion injected") && ok;
    ok = expect(settle(90, 1, 2000) &&
                    bridge.text_deltas_forwarded() == 3 &&
                    bridge.replies_recorded() == 1 &&
                    sink.text.equals("Sure, table for two"),
                "deltas stream to the sink and the reply is recorded on completion") && ok;

    MemoryContext context;
    ok = expect(store.recall(1, Text{}, context) &&
                    contains(context.recent, "book a table") &&
                    contains(context.recent, "Sure, table for two"),
                "user transcript and agent reply share one task") && ok;

    // Tool call within a second turn on the same task.
    ok = expect(session.begin_turn(90, 2, RealtimeTurnOptions{}) ==
                    RealtimeResult::accepted,
                "turn 2 begins") && ok;
    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::input_transcript_final;
    e.turn_id = 2;
    e.message.assign("echo the address");
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted,
                "turn 2 transcript injected") && ok;
    ok = expect(settle(90, 2, 3000) && bridge.bound_task() == 1,
                "turn 2 continues the active task") && ok;

    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::tool_call;
    e.turn_id = 2;
    e.tool_name.assign("echo");
    e.tool_args.assign("42 Main St");
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted,
                "tool call injected") && ok;
    ok = expect(bridge.pump(90, 2, 4000) && bridge.tool_calls_forwarded() == 1,
                "tool call is forwarded to the local executor") && ok;
    // Pump until the async tool executor yields its result.
    RealtimeCallId call_id = 0;
    Text tool_result;
    bool got_result = false;
    for (int i = 0; i < 6 && !got_result; ++i) {
        ok = expect(bridge.pump(90, 2, 4000), "tool result pump succeeds") && ok;
        got_result = session.take_tool_result(call_id, tool_result);
    }
    ok = expect(got_result && call_id != 0 &&
                    tool_result.equals("tool: 42 Main St"),
                "local tool result returns to the same realtime turn") && ok;
    // A response may only complete after its tool result has been returned.
    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::response_completed;
    e.turn_id = 2;
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted &&
                    settle(90, 2, 4000),
                "turn 2 completes after the tool round-trip") && ok;

    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::input_transcript_final;
    e.turn_id = 3;
    e.message.assign("now plan the trip");
    e.task_route_hint = TaskRouteHint::new_task;
    ok = expect(session.begin_turn(90, 3, RealtimeTurnOptions{}) ==
                    RealtimeResult::accepted &&
                    session.inject_server_event(e) == RealtimeResult::accepted,
                "turn 3 requests a new task") && ok;
    ok = expect(settle(90, 3, 5000) && bridge.bound_task() == 2,
                "a new-task hint switches the bridge to a fresh task") && ok;
    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::response_completed;
    e.turn_id = 3;
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted &&
                    settle(90, 3, 5000),
                "turn 3 completes") && ok;

    // Interruption must not persist a partial reply.
    ok = expect(session.begin_turn(90, 4, RealtimeTurnOptions{}) ==
                    RealtimeResult::accepted,
                "turn 4 begins") && ok;
    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::input_transcript_final;
    e.turn_id = 4;
    e.message.assign("tell me a story");
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted &&
                    settle(90, 4, 6000),
                "turn 4 transcript routed") && ok;
    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::output_text_delta;
    e.turn_id = 4;
    e.payload.text.assign("Once upon a time");
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted &&
                    bridge.pump(90, 4, 6000),
                "partial reply delta forwarded") && ok;
    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::response_interrupted;
    e.turn_id = 4;
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted &&
                    settle(90, 4, 6000),
                "interruption is handled") && ok;
    MemoryContext after;
    ok = expect(store.recall(2, Text{}, after) &&
                    !contains(after.recent, "Once upon a time"),
                "an interrupted reply is not persisted") && ok;
    return ok;
}

bool test_realtime_bridge_overflow_and_publisher() {
    using namespace agent;
    using namespace agent::linux_port;

    LinuxAgentStore store;
    TaskStack tasks(store);
    StubTaskRouter router;
    LoopbackRealtimeSession session;
    CapturingOutput output;
    RealtimeAgentBridge bridge(session, tasks, router, store, nullptr, &output);

    RealtimeSessionConfig config;
    config.model.assign("loopback-realtime");
    config.endpoint_mode = RealtimeEndpointMode::manual;
    bool ok = expect(session.open(91, config) == RealtimeResult::accepted,
                     "overflow session opens");
    RealtimeEvent e;
    while (session.poll(e) == RealtimePollStatus::ready) {
    }

    auto settle = [&bridge](RealtimeSessionId s, RealtimeTurnId t,
                            std::uint32_t now) {
        for (int i = 0; i < 6; ++i) {
            if (!bridge.pump(s, t, now)) {
                return false;
            }
            if (!bridge.routing_pending()) {
                return true;
            }
        }
        return !bridge.routing_pending();
    };

    ok = expect(session.begin_turn(91, 1, RealtimeTurnOptions{}) ==
                    RealtimeResult::accepted,
                "overflow turn begins") && ok;
    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::input_transcript_final;
    e.turn_id = 1;
    e.message.assign("summarize everything");
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted &&
                    settle(91, 1, 1000),
                "overflow transcript routed") && ok;

    // A single delta bigger than Text is rejected by the adapter (Text::assign
    // fails), so overflow must be demonstrated by many bounded deltas.
    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::output_text_delta;
    e.turn_id = 1;
    e.payload.text.assign("seed");
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted,
                "seed delta accepted") && ok;

    // Feed many deltas until overflow, then complete.
    const std::string chunk(100, 'y');
    for (int i = 0; i < 6; ++i) {
        e = RealtimeEvent{};
        e.kind = RealtimeEventKind::output_text_delta;
        e.turn_id = 1;
        e.payload.text.assign(chunk.c_str(), chunk.size());
        ok = expect(session.inject_server_event(e) == RealtimeResult::accepted,
                    "chunk accepted") && ok;
    }
    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::response_completed;
    e.turn_id = 1;
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted &&
                    settle(91, 1, 2000),
                "overflow completion handled without error") && ok;
    ok = expect(bridge.replies_recorded() == 0 && output.count() == 0,
                "an over-long reply is neither persisted nor published") && ok;

    // A normal reply is published to the output sink exactly once.
    ok = expect(session.begin_turn(91, 2, RealtimeTurnOptions{}) ==
                    RealtimeResult::accepted,
                "second overflow turn begins") && ok;
    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::input_transcript_final;
    e.turn_id = 2;
    e.message.assign("say hi");
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted &&
                    settle(91, 2, 3000),
                "second transcript routed") && ok;
    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::output_text_delta;
    e.turn_id = 2;
    e.payload.text.assign("hi there");
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted &&
                    bridge.pump(91, 2, 3000),
                "reply delta forwarded") && ok;
    e = RealtimeEvent{};
    e.kind = RealtimeEventKind::response_completed;
    e.turn_id = 2;
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted &&
                    settle(91, 2, 3000),
                "second completion handled") && ok;
    ok = expect(bridge.replies_recorded() == 1 && output.count() == 1 &&
                    output.at(0).text.equals("hi there"),
                "a normal reply is recorded and published once") && ok;
    return ok;
}

bool test_concurrent_turns_run_in_parallel() {
    using namespace agent;
    using namespace agent::linux_port;

    // A gated engine that holds several requests at once and only resolves them
    // when released. If the core were still single-turn, the second event could
    // not even reach the engine while the first is in flight.
    struct GatedEngine final : IInferenceEngine {
        bool submit(const InferenceRequest& request, RequestId& id) noexcept override {
            if (count_ == requests_.size()) {
                return false;
            }
            requests_[count_].id = next_++;
            requests_[count_].input = request.event.text;
            id = requests_[count_].id;
            ++count_;
            return true;
        }
        PollStatus poll(RequestId id, AgentDecision& decision) noexcept override {
            for (std::size_t i = 0; i < count_; ++i) {
                if (requests_[i].id != id) {
                    continue;
                }
                if (!ready_) {
                    return PollStatus::pending;
                }
                decision = AgentDecision{};
                decision.kind = DecisionKind::reply;
                if (!decision.text.append("done:") ||
                    !decision.text.append(requests_[i].input.c_str(),
                                          requests_[i].input.size())) {
                    return PollStatus::failed;
                }
                return PollStatus::ready;
            }
            return PollStatus::failed;
        }
        void cancel(RequestId) noexcept override {}
        void release() noexcept { ready_ = true; }
        std::size_t in_flight() const noexcept { return count_; }

    private:
        struct Req {
            RequestId id = 0;
            Text input;
        };
        std::array<Req, 4> requests_{};
        std::size_t count_ = 0;
        RequestId next_ = 1;
        bool ready_ = false;
    };

    FixedEventQueue events;
    LinuxAgentStore store;
    StubTaskRouter router;
    ApproxTokenCounter counter;
    BoundedExtractiveCompressor compressor;
    BasicSensorRules rules;
    GatedEngine engine;
    LoopbackNetworkClient network;
    DemoToolExecutor tools;
    CapturingOutput output;
    AgentCore core(events, store, router, store, counter, &compressor, rules,
                   output, &engine, &network, &tools, ContextBudget{});

    bool ok = expect(events.try_push(text_event(1, "first")) &&
                         events.try_push(text_event(2, "second")),
                     "two events enqueued");
    // Pump until both turns are parked on the slow backend.
    for (int i = 0; i < 16 && engine.in_flight() < 2; ++i) {
        if (core.tick() == TickResult::error) {
            break;
        }
    }
    ok = expect(engine.in_flight() == 2 && core.active_turns() == 2,
                "both events reach the backend at the same time") && ok;

    engine.release();
    ok = expect(run_until_idle(core), "core drains both turns") && ok;
    ok = expect(core.active_turns() == 0 && output.count() == 2,
                "both concurrent turns completed exactly once") && ok;

    // Turn slots are bounded: extra events stay queued rather than overrunning.
    for (std::uint32_t id = 3; id < 3 + AgentCore::kMaxConcurrentTurns + 2; ++id) {
        ok = expect(events.try_push(text_event(id, "more")),
                    "extra event enqueued") && ok;
    }
    // One pass starts at most kMaxConcurrentTurns turns.
    core.tick();
    ok = expect(core.active_turns() <= AgentCore::kMaxConcurrentTurns,
                "in-flight turns never exceed the bounded slot count") && ok;
    return ok;
}

bool test_concurrent_tasks_are_isolated() {
    using namespace agent;
    using namespace agent::linux_port;

    // Each task's turns must see only their own memory, even while running at
    // the same time. The stub engine answers immediately, so this exercises the
    // task-binding logic rather than backend overlap.
    Harness harness;
    AgentEvent a = text_event(1, "search topic alpha");
    a.task_route_hint = TaskRouteHint::new_task;
    AgentEvent b = text_event(2, "search topic beta");
    b.task_route_hint = TaskRouteHint::new_task;
    bool ok = expect(harness.events.try_push(a) && harness.events.try_push(b),
                     "two search events enqueued");

    // Let both turns run to completion, interleaved.
    for (int i = 0; i < 64; ++i) {
        if (harness.core.tick() == TickResult::idle) {
            break;
        }
    }
    ok = expect(harness.output.count() == 2, "both searches completed") && ok;
    ok = expect(harness.output.at(0).task_id != harness.output.at(1).task_id,
                "concurrent searches bind to distinct tasks") && ok;
    ok = expect(harness.output.at(0).text.equals("Linux demo: search topic alpha") &&
                    harness.output.at(1).text.equals("Linux demo: search topic beta"),
                "each turn keeps its own request") && ok;

    // Task memory must not leak across the two tasks.
    const TaskId first = harness.output.at(0).task_id;
    const TaskId second = harness.output.at(1).task_id;
    MemoryContext c1;
    MemoryContext c2;
    ok = expect(harness.store.recall(first, Text{}, c1) &&
                    contains(c1.recent, "search topic alpha") &&
                    !contains(c1.recent, "search topic beta"),
                "first task memory holds only its own turn") && ok;
    ok = expect(harness.store.recall(second, Text{}, c2) &&
                    contains(c2.recent, "search topic beta") &&
                    !contains(c2.recent, "search topic alpha"),
                "second task memory holds only its own turn") && ok;
    return ok;
}

bool test_task_stack_reactivation_keeps_all_active() {
    using namespace agent;
    using namespace agent::linux_port;

    LinuxAgentStore store;
    TaskStack tasks(store);

    auto make = [](std::uint32_t id, const char* title) {
        TaskSnapshot s;
        s.id = id;
        s.status = TaskStatus::active;
        s.title.assign(title);
        return s;
    };
    bool ok = expect(store.save(make(1, "one")) && store.save(make(2, "two")) &&
                         store.save(make(3, "three")),
                     "three tasks seeded");

    // Activate all three, each time declaring all three as having live turns so
    // no switch suspends another (this models the core's in-flight turns).
    TaskId live[3] = {1, 2, 3};
    AgentEvent event = text_event(1, "go");
    for (TaskId id = 1; id <= 3; ++id) {
        TaskRouteDecision d;
        d.action = TaskRouteAction::resume_task;
        d.task_id = id;
        TaskId bound = 0;
        ok = expect(tasks.apply_route(d, event, live, 3, bound) && bound == id,
                    "task activated") && ok;
    }
    ok = expect(tasks.is_active(1) && tasks.is_active(2) && tasks.is_active(3),
                "all three tasks are active") && ok;

    // Re-activate the front task while three are active; previously this dropped
    // one of the others from the active set.
    TaskRouteDecision again;
    again.action = TaskRouteAction::resume_task;
    again.task_id = 1;
    TaskId bound1 = 0;
    ok = expect(tasks.apply_route(again, event, live, 3, bound1) && bound1 == 1,
                "re-activating task 1 succeeds") && ok;
    ok = expect(tasks.is_active(1) && tasks.is_active(2) && tasks.is_active(3),
                "re-activation preserves every other active task") && ok;
    return ok;
}

bool test_backends_host_multiple_requests() {
    using namespace agent;
    using namespace agent::linux_port;

    // The Linux backends must keep more than one request in flight, otherwise no
    // amount of core-side work could run turns concurrently on the same backend.
    StubInferenceEngine engine;
    InferenceRequest a;
    a.event = text_event(1, "alpha");
    InferenceRequest b;
    b.event = text_event(2, "beta");
    RequestId id_a = 0;
    RequestId id_b = 0;
    bool ok = expect(engine.submit(a, id_a) && engine.submit(b, id_b) &&
                         id_a != id_b,
                     "inference engine accepts two concurrent submissions");

    // Resolve both by id; each returns its own result, independent of order.
    AgentDecision da;
    AgentDecision db;
    ok = expect(engine.poll(id_a, da) == PollStatus::pending,
                "first poll is pending") && ok;
    ok = expect(engine.poll(id_b, db) == PollStatus::pending,
                "second request also pending independently") && ok;
    ok = expect(engine.poll(id_b, db) == PollStatus::ready &&
                    db.text.equals("Linux demo: beta"),
                "second request resolves to its own input") && ok;
    ok = expect(engine.poll(id_a, da) == PollStatus::ready &&
                    da.text.equals("Linux demo: alpha"),
                "first request still resolves correctly after the second") && ok;
    ok = expect(engine.poll(id_a, da) == PollStatus::failed,
                "a resolved id is no longer known") && ok;

    // Exhaustion is reported, not silently queued.
    DemoToolExecutor tools;
    std::array<RequestId, kMaxInFlightRequests> ids{};
    for (std::size_t i = 0; i < ids.size(); ++i) {
        ToolRequest r;
        r.name.assign("echo");
        r.args.assign("x");
        ok = expect(tools.submit(r, ids[i]), "tool slot within capacity accepted") && ok;
    }
    ToolRequest extra;
    extra.name.assign("echo");
    extra.args.assign("x");
    RequestId overflow = 0;
    ok = expect(!tools.submit(extra, overflow),
                "once all request slots are busy, submit fails explicitly") && ok;
    return ok;
}

// Inference backend that never completes on its own; records cancellation so
// tests can prove the core reclaims abandoned work.
struct HangingEngine final : agent::IInferenceEngine {
    bool submit(const agent::InferenceRequest&, agent::RequestId& id) noexcept override {
        id_ = 41;
        id = id_;
        active_ = true;
        return true;
    }
    agent::PollStatus poll(agent::RequestId id, agent::AgentDecision&) noexcept override {
        return active_ && id == id_ ? agent::PollStatus::pending
                                    : agent::PollStatus::failed;
    }
    void cancel(agent::RequestId id) noexcept override {
        if (active_ && id == id_) {
            active_ = false;
            cancelled_id = id;
            ++cancel_count;
        }
    }
    bool active_ = false;
    agent::RequestId id_ = 0;
    agent::RequestId cancelled_id = 0;
    int cancel_count = 0;
};

struct HangingHarness {
    agent::linux_port::FixedEventQueue events;
    agent::linux_port::LinuxAgentStore store;
    agent::linux_port::StubTaskRouter router;
    agent::linux_port::ApproxTokenCounter counter;
    agent::linux_port::BoundedExtractiveCompressor compressor;
    agent::BasicSensorRules rules;
    HangingEngine engine;
    agent::linux_port::LoopbackNetworkClient network;
    agent::linux_port::DemoToolExecutor tools;
    CapturingOutput output;
    agent::AgentCore core;

    explicit HangingHarness(std::uint32_t timeout_ms)
        : core(events, store, router, store, counter, &compressor, rules, output,
               &engine, &network, &tools, agent::ContextBudget{},
               agent::AgentTimeouts{timeout_ms}) {}

    // Tick at a fixed time until the turn is waiting on inference.
    bool reach_inference(std::uint32_t now_ms) {
        for (int i = 0; i < 8; ++i) {
            if (core.state() == agent::AgentState::waiting_inference) {
                return true;
            }
            core.tick(now_ms);
        }
        return core.state() == agent::AgentState::waiting_inference;
    }
};

bool test_wait_timeout_cancels_backend() {
    using namespace agent;

    HangingHarness h(100);
    bool ok = expect(h.events.try_push(text_event(1, "hello")), "queue accepts input") &&
              expect(h.reach_inference(1000), "turn reaches inference wait");
    ok = expect(h.core.tick(1099) == TickResult::waiting && h.output.count() == 0,
                "a wait shorter than the limit keeps waiting") && ok;
    ok = expect(h.core.tick(1100) == TickResult::error &&
                    h.core.state() == AgentState::idle,
                "a wait reaching the limit fails the turn") && ok;
    ok = expect(h.engine.cancel_count == 1 && h.engine.cancelled_id == 41,
                "timeout cancels the backend request it abandons") && ok;
    ok = expect(h.output.count() == 1 && h.output.at(0).is_error &&
                    h.output.at(0).event_id == 1 &&
                    h.output.at(0).text.equals("inference timed out"),
                "timeout publishes an error naming the stage") && ok;

    // The clock is a wrapping uint32: elapsed time must survive the wrap.
    HangingHarness wrap(100);
    ok = expect(wrap.events.try_push(text_event(2, "wrap")), "queue accepts input") &&
         expect(wrap.reach_inference(0xFFFFFFF0U), "turn reaches inference wait") && ok;
    ok = expect(wrap.core.tick(0x00000053U) == TickResult::waiting,
                "99 ms across the wrap is still within the limit") && ok;
    ok = expect(wrap.core.tick(0x00000054U) == TickResult::error &&
                    wrap.engine.cancel_count == 1,
                "100 ms across the wrap times out") && ok;

    // Without a clock, or with the limit disabled, waits never time out.
    HangingHarness clockless(100);
    HangingHarness disabled(0);
    ok = expect(clockless.events.try_push(text_event(3, "a")) &&
                    disabled.events.try_push(text_event(4, "b")),
                "queues accept input") && ok;
    for (int i = 0; i < 8; ++i) {
        clockless.core.tick();
    }
    ok = expect(disabled.reach_inference(0), "disabled harness reaches inference") && ok;
    bool still_waiting = true;
    for (std::uint32_t t = 0; t < 10; ++t) {
        still_waiting = clockless.core.tick() == TickResult::waiting && still_waiting;
        still_waiting =
            disabled.core.tick(t * 1000000U) == TickResult::waiting && still_waiting;
    }
    ok = expect(still_waiting && clockless.engine.cancel_count == 0 &&
                    disabled.engine.cancel_count == 0,
                "clockless tick() and a zero limit never time out") && ok;

    // A wait begun under tick() starts timing at the first clocked tick.
    ok = expect(clockless.core.tick(5000) == TickResult::waiting &&
                    clockless.core.tick(5099) == TickResult::waiting &&
                    clockless.core.tick(5100) == TickResult::error,
                "a clockless wait is timed from the first clocked tick") && ok;
    return ok;
}

bool test_cancel_turn_releases_backend() {
    using namespace agent;
    using namespace agent::linux_port;

    Harness harness;
    bool ok = expect(!harness.core.cancel_turn(), "nothing to cancel while idle") &&
              expect(harness.events.try_push(text_event(1, "first")), "queue accepts input");
    for (int i = 0; i < 8 && harness.core.state() != AgentState::waiting_inference; ++i) {
        harness.core.tick();
    }
    ok = expect(harness.core.state() == AgentState::waiting_inference,
                "turn reaches inference wait") && ok;
    ok = expect(harness.core.cancel_turn() && harness.core.state() == AgentState::idle,
                "cancel_turn abandons the in-flight turn") && ok;
    ok = expect(harness.output.count() == 1 && harness.output.at(0).is_error &&
                    harness.output.at(0).event_id == 1 &&
                    harness.output.at(0).text.equals("turn cancelled"),
                "cancellation is reported for the abandoned event") && ok;

    // The cancelled request no longer occupies a backend slot.
    std::array<RequestId, kMaxInFlightRequests> ids{};
    bool all_accepted = true;
    for (RequestId& id : ids) {
        InferenceRequest request;
        request.event = text_event(9, "probe");
        all_accepted = harness.inference.submit(request, id) && all_accepted;
    }
    ok = expect(all_accepted, "cancel frees the slot the turn was holding") && ok;
    for (RequestId id : ids) {
        harness.inference.cancel(id);
        harness.inference.cancel(id);  // idempotent
    }
    AgentDecision decision;
    ok = expect(harness.inference.poll(ids[0], decision) == PollStatus::failed,
                "a cancelled id polls as failed") && ok;

    // Nothing about the cancelled turn was written to task memory, and the
    // next event runs normally.
    ok = expect(harness.events.try_push(text_event(2, "second")), "queue accepts input") && ok;
    for (int i = 0; i < 16 && harness.output.count() < 2; ++i) {
        harness.core.tick();
    }
    ok = expect(harness.output.count() == 2 && !harness.output.at(1).is_error &&
                    harness.output.at(1).event_id == 2,
                "the next turn completes after a cancellation") && ok;
    MemoryContext context;
    ok = expect(harness.store.recall(harness.output.at(1).task_id, Text{}, context) &&
                    !contains(context.recent, "first") &&
                    contains(context.recent, "second"),
                "a cancelled turn leaves no memory records") && ok;
    return ok;
}

// Router and tool executor that never finish on their own; they count cancels.
struct HangingRouter final : agent::ITaskRouter {
    bool submit(const agent::TaskRouteRequest&, agent::RequestId& id) noexcept override {
        id = ++next_;
        active_ = id;
        return true;
    }
    agent::PollStatus poll(agent::RequestId id, agent::TaskRouteDecision&) noexcept override {
        return id == active_ ? agent::PollStatus::pending : agent::PollStatus::failed;
    }
    void cancel(agent::RequestId id) noexcept override {
        if (id == active_) {
            active_ = 0;
            ++cancel_count;
        }
    }
    agent::RequestId next_ = 0;
    agent::RequestId active_ = 0;
    int cancel_count = 0;
};

struct HangingTools final : agent::ISystemToolExecutor {
    bool submit(const agent::ToolRequest&, agent::RequestId& id) noexcept override {
        id = ++next_;
        active_ = id;
        return true;
    }
    agent::PollStatus poll(agent::RequestId id, agent::Text&) noexcept override {
        return id == active_ ? agent::PollStatus::pending : agent::PollStatus::failed;
    }
    void cancel(agent::RequestId id) noexcept override {
        if (id == active_) {
            active_ = 0;
            ++cancel_count;
        }
    }
    agent::RequestId next_ = 0;
    agent::RequestId active_ = 0;
    int cancel_count = 0;
};

bool open_bridge_session(agent::linux_port::LoopbackRealtimeSession& session,
                         agent::RealtimeSessionId id) {
    agent::RealtimeSessionConfig config;
    config.model.assign("loopback-realtime");
    config.endpoint_mode = agent::RealtimeEndpointMode::manual;
    if (session.open(id, config) != agent::RealtimeResult::accepted) {
        return false;
    }
    agent::RealtimeEvent drained;
    while (session.poll(drained) == agent::RealtimePollStatus::ready) {
    }
    return session.begin_turn(id, 1, agent::RealtimeTurnOptions{}) ==
           agent::RealtimeResult::accepted;
}

bool inject(agent::linux_port::LoopbackRealtimeSession& session,
            agent::RealtimeEventKind kind,
            const char* text) {
    agent::RealtimeEvent e;
    e.kind = kind;
    e.turn_id = 1;
    if (kind == agent::RealtimeEventKind::tool_call) {
        e.tool_name.assign("echo");
        e.tool_args.assign(text);
    } else if (kind == agent::RealtimeEventKind::output_text_delta) {
        e.payload.text.assign(text);
    } else {
        e.message.assign(text);
    }
    return session.inject_server_event(e) == agent::RealtimeResult::accepted;
}

bool test_realtime_bridge_wait_timeouts() {
    using namespace agent;
    using namespace agent::linux_port;

    LinuxAgentStore store;
    TaskStack tasks(store);
    HangingRouter router;
    HangingTools tools;
    LoopbackRealtimeSession session;
    RealtimeAgentBridge bridge(session, tasks, router, store, &tools, nullptr);
    bridge.set_wait_timeout_ms(500);

    bool ok = expect(open_bridge_session(session, 93), "timeout session opens");

    // A stuck router is cancelled at the limit and the transcript falls back
    // to a locally created task instead of being lost.
    ok = expect(inject(session, RealtimeEventKind::input_transcript_final, "plan a trip") &&
                    bridge.pump(93, 1, 0xFFFFFF00U) && bridge.routing_pending(),
                "transcript waits on the router") && ok;
    ok = expect(bridge.pump(93, 1, 0x000000F3U) && bridge.routing_pending() &&
                    router.cancel_count == 0,
                "499 ms across the clock wrap is still within the limit") && ok;
    ok = expect(bridge.pump(93, 1, 0x000000F4U) && !bridge.routing_pending() &&
                    router.cancel_count == 1 && bridge.route_timeouts() == 1,
                "router is cancelled once the limit is reached") && ok;
    TaskSnapshot snapshot;
    ok = expect(bridge.bound_task() == 1 && bridge.transcripts_recorded() == 1 &&
                    store.load(1, snapshot) && snapshot.title.equals("plan a trip"),
                "timed-out route falls back to a local task and keeps the transcript") &&
         ok;

    // A stuck tool is cancelled and the model receives an explicit result,
    // so the response can still complete and be recorded.
    ok = expect(inject(session, RealtimeEventKind::tool_call, "x") &&
                    bridge.pump(93, 1, 1000) && bridge.tool_pending(),
                "tool call waits on the executor") && ok;
    ok = expect(bridge.pump(93, 1, 1499) && bridge.tool_pending(),
                "tool within the limit keeps waiting") && ok;
    RealtimeCallId call_id = 0;
    Text tool_result;
    ok = expect(bridge.pump(93, 1, 1500) && !bridge.tool_pending() &&
                    tools.cancel_count == 1 && bridge.tool_timeouts() == 1 &&
                    session.take_tool_result(call_id, tool_result) &&
                    tool_result.equals("tool timed out"),
                "timed-out tool is cancelled and reported to the realtime turn") && ok;
    ok = expect(inject(session, RealtimeEventKind::output_text_delta, "sorry, try later") &&
                    inject(session, RealtimeEventKind::response_completed, "") &&
                    bridge.pump(93, 1, 1600) && bridge.replies_recorded() == 1,
                "the response completes after a tool timeout") && ok;
    return ok;
}

bool test_realtime_bridge_reset_releases_backends() {
    using namespace agent;
    using namespace agent::linux_port;

    LinuxAgentStore store;
    TaskStack tasks(store);
    HangingRouter router;
    HangingTools tools;
    LoopbackRealtimeSession session;
    RealtimeAgentBridge bridge(session, tasks, router, store, &tools, nullptr);

    bool ok = expect(open_bridge_session(session, 94), "reset session opens");
    ok = expect(inject(session, RealtimeEventKind::input_transcript_final, "first") &&
                    inject(session, RealtimeEventKind::input_transcript_final, "second") &&
                    inject(session, RealtimeEventKind::tool_call, "x") &&
                    bridge.pump(94, 1, 0) && bridge.routing_pending() &&
                    bridge.tool_pending(),
                "route, buffered transcript and tool are all in flight") && ok;
    // No timeout configured: nothing is abandoned implicitly.
    ok = expect(bridge.pump(94, 1, 0xFFFFFFFFU) && bridge.routing_pending() &&
                    router.cancel_count == 0 && tools.cancel_count == 0,
                "with the limit disabled waits never expire") && ok;

    bridge.reset();
    ok = expect(!bridge.routing_pending() && !bridge.tool_pending() &&
                    router.cancel_count == 1 && tools.cancel_count == 1,
                "reset cancels the pending route and tool") && ok;
    ok = expect(bridge.pump(94, 1, 10) && !bridge.routing_pending() &&
                    bridge.transcripts_recorded() == 0,
                "reset also drops the buffered transcript") && ok;
    bridge.reset();
    ok = expect(router.cancel_count == 1 && tools.cancel_count == 1,
                "reset with nothing in flight cancels nothing") && ok;
    return ok;
}

bool test_realtime_bridge_tool_failure_answers_the_call() {
    using namespace agent;
    using namespace agent::linux_port;

    // A tool whose submit always fails and one whose poll fails.
    struct FailingSubmitTools final : ISystemToolExecutor {
        bool submit(const ToolRequest&, RequestId&) noexcept override { return false; }
        PollStatus poll(RequestId, Text&) noexcept override { return PollStatus::failed; }
    } fail_submit;
    struct FailingPollTools final : ISystemToolExecutor {
        bool submit(const ToolRequest&, RequestId& id) noexcept override {
            id = ++next;
            return true;
        }
        PollStatus poll(RequestId, Text&) noexcept override { return PollStatus::failed; }
        RequestId next = 0;
    } fail_poll;

    LinuxAgentStore store;
    TaskStack tasks(store);
    StubTaskRouter router;
    LoopbackRealtimeSession session;
    RealtimeAgentBridge bridge(session, tasks, router, store, &fail_submit, nullptr);
    bool ok = expect(open_bridge_session(session, 96), "submit-failure session opens");
    RealtimeCallId call_id = 0;
    Text result;
    ok = expect(inject(session, RealtimeEventKind::tool_call, "x") &&
                    bridge.pump(96, 1, 0) && !bridge.tool_pending() &&
                    !bridge.last_error() && session.take_tool_result(call_id, result) &&
                    result.equals("tool failed") && bridge.tool_calls_denied() == 0,
                "a tool whose submit fails answers \"tool failed\" instead of failing the bridge") &&
         ok;

    LinuxAgentStore store2;
    TaskStack tasks2(store2);
    LoopbackRealtimeSession session2;
    RealtimeAgentBridge poll_bridge(session2, tasks2, router, store2, &fail_poll, nullptr);
    ok = expect(open_bridge_session(session2, 97), "poll-failure session opens") && ok;
    ok = expect(inject(session2, RealtimeEventKind::tool_call, "y") &&
                    poll_bridge.pump(97, 1, 0) && poll_bridge.tool_pending() &&
                    poll_bridge.pump(97, 1, 10) && !poll_bridge.tool_pending() &&
                    !poll_bridge.last_error() && session2.take_tool_result(call_id, result) &&
                    result.equals("tool failed"),
                "a tool whose poll fails answers \"tool failed\" instead of failing the bridge") &&
         ok;
    return ok;
}

bool test_task_restart_and_erase() {
    using namespace agent;
    using namespace agent::linux_port;

    // First "process": three tasks, the third left active.
    Harness harness;
    bool ok = true;
    for (std::uint32_t i = 1; i <= 3; ++i) {
        AgentEvent event = text_event(i, i == 1 ? "alpha task" : i == 2 ? "beta task"
                                                                         : "gamma task");
        event.task_route_hint = TaskRouteHint::new_task;
        ok = expect(harness.events.try_push(event) && run_until_idle(harness.core),
                    "task turn completes") && ok;
    }
    TaskSnapshotList suspended;
    ok = expect(harness.store.list_suspended(suspended) && suspended.count == 2 &&
                    !suspended.truncated && suspended.items[0].id == 2 &&
                    suspended.items[1].id == 1,
                "suspended tasks are listed newest first") && ok;

    // Second "process" over the same store: the active task comes back and
    // new ids never collide with stored tasks.
    TaskStack restarted(harness.store);
    ok = expect(restarted.restore_active() && restarted.has_active_task() &&
                    restarted.active_task().id == 3,
                "restore_active re-adopts the stored active task") && ok;
    TaskRouteDecision fresh;
    fresh.action = TaskRouteAction::new_task;
    TaskId fresh_bound = 0;
    ok = expect(restarted.apply_route(fresh, text_event(9, "delta task"), nullptr, 0,
                                      fresh_bound) &&
                    fresh_bound == 4 && restarted.active_task().id == 4,
                "a new task after restart gets an unused id") && ok;
    LinuxAgentStore empty_store;
    TaskStack nothing(empty_store);
    ok = expect(nothing.restore_active() && !nothing.has_active_task(),
                "restore_active with no active task succeeds and stays empty") && ok;

    // Erasure removes memory, archive and snapshot, and only while idle.
    // A separate harness: the one above now has a second stack on its store.
    Harness eraser;
    AgentEvent fact = text_event(10, "my badge number is 5150");
    fact.retention = RetentionPolicy::archive_allowed;
    ok = expect(eraser.events.try_push(fact) && run_until_idle(eraser.core),
                "archiveable fact recorded") && ok;
    const TaskId target = eraser.core.tasks().active_task().id;
    ok = expect(eraser.store.archive_size(target) > 0, "fact reached the archive") && ok;
    ok = expect(eraser.core.erase_task(target), "erase_task succeeds while idle") && ok;
    TaskSnapshot gone;
    MemoryContext context;
    ok = expect(!eraser.store.load(target, gone) &&
                    eraser.store.archive_size(target) == 0 &&
                    !eraser.store.recall(target, Text{}, context) &&
                    !eraser.core.tasks().has_active_task(),
                "erasure removes the snapshot, memory and archive") && ok;
    ok = expect(eraser.core.erase_task(target) && !eraser.core.erase_task(0),
                "erasing an unknown task succeeds; id 0 is rejected") && ok;

    ok = expect(eraser.events.try_push(text_event(11, "epsilon task")), "queue accepts") &&
         ok;
    eraser.core.tick();
    ok = expect(eraser.core.state() != AgentState::idle && !eraser.core.erase_task(1),
                "erase_task is refused while a turn is in flight") && ok;
    ok = expect(run_until_idle(eraser.core), "the in-flight turn still completes") && ok;
    return ok;
}

bool test_task_sync_scope() {
    using namespace agent;

    Harness harness;
    AgentEvent shared = text_event(1, "shared trip plan");
    shared.sync = SyncScope::cloud;
    AgentEvent private_task = text_event(2, "private diary");
    private_task.task_route_hint = TaskRouteHint::new_task;
    bool ok = expect(harness.events.try_push(shared) && run_until_idle(harness.core) &&
                         harness.events.try_push(private_task) &&
                         run_until_idle(harness.core),
                     "two tasks created");
    TaskSnapshot first;
    TaskSnapshot second;
    ok = expect(harness.store.load(1, first) && first.sync == SyncScope::cloud &&
                    harness.store.load(2, second) && second.sync == SyncScope::local_only,
                "a new task inherits its creating event's sync scope") && ok;
    ok = expect(harness.core.set_task_sync_scope(1, SyncScope::local_only) &&
                    harness.store.load(1, first) && first.sync == SyncScope::local_only &&
                    first.status == TaskStatus::suspended,
                "a suspended task's scope can be changed in place") && ok;
    ok = expect(harness.core.set_task_sync_scope(2, SyncScope::cloud) &&
                    harness.core.tasks().active_task().sync == SyncScope::cloud &&
                    harness.store.load(2, second) && second.sync == SyncScope::cloud,
                "the active task's scope updates both the store and the active copy") && ok;
    ok = expect(!harness.core.set_task_sync_scope(99, SyncScope::cloud),
                "an unknown task is rejected") && ok;
    ok = expect(harness.events.try_push(text_event(3, "more")), "queue accepts") && ok;
    harness.core.tick();
    ok = expect(!harness.core.set_task_sync_scope(2, SyncScope::local_only) &&
                    run_until_idle(harness.core),
                "changing scope is refused while a turn is in flight") && ok;
    return ok;
}

}  // namespace


// Inference engine that plays back a fixed script of decisions and records
// every request, so tests can see what the model was shown at each step.
struct ScriptedEngine final : agent::IInferenceEngine {
    bool submit(const agent::InferenceRequest& request, agent::RequestId& id) noexcept override {
        if (request_count == requests.size()) {
            return false;
        }
        requests[request_count++] = request;
        id = ++next_;
        active_ = id;
        return true;
    }
    agent::PollStatus poll(agent::RequestId id, agent::AgentDecision& decision) noexcept override {
        if (id != active_ || script_pos == script_count) {
            return agent::PollStatus::failed;
        }
        active_ = 0;
        decision = script[script_pos++];
        return agent::PollStatus::ready;
    }
    void push_tool(const char* args, std::uint32_t continuation) {
        agent::AgentDecision& d = script[script_count++];
        d.kind = agent::DecisionKind::call_tool;
        d.tool_name.assign("echo");
        d.tool_args.assign(args);
        d.continuation = continuation;
    }
    void push_named_tool(const char* name, const char* args) {
        agent::AgentDecision& d = script[script_count++];
        d.kind = agent::DecisionKind::call_tool;
        d.tool_name.assign(name);
        d.tool_args.assign(args);
    }
    void push_reply(const char* text) {
        agent::AgentDecision& d = script[script_count++];
        d.kind = agent::DecisionKind::reply;
        d.text.assign(text);
    }
    std::array<agent::AgentDecision, 16> script{};
    std::size_t script_count = 0;
    std::size_t script_pos = 0;
    std::array<agent::InferenceRequest, 16> requests{};
    std::size_t request_count = 0;
    agent::RequestId next_ = 0;
    agent::RequestId active_ = 0;
};

template <typename Tools>
struct LoopHarness {
    agent::linux_port::FixedEventQueue events;
    agent::linux_port::LinuxAgentStore store;
    agent::linux_port::StubTaskRouter router;
    agent::linux_port::ApproxTokenCounter counter;
    agent::linux_port::BoundedExtractiveCompressor compressor;
    agent::BasicSensorRules rules;
    ScriptedEngine engine;
    agent::linux_port::LoopbackNetworkClient network;
    Tools tools;
    CapturingOutput output;
    agent::AgentCore core;

    explicit LoopHarness(agent::AgentLimits limits = {},
                         std::uint32_t timeout_ms = 0,
                         agent::IToolPolicy* policy = nullptr,
                         std::uint32_t approval_timeout_ms = 0)
        : core(events, store, router, store, counter, &compressor, rules, output,
               &engine, &network, &tools, agent::ContextBudget{},
               agent::AgentTimeouts{timeout_ms, approval_timeout_ms}, limits, policy) {}

    // Tick with a clock until the core is idle again (or give up).
    bool run(std::uint32_t now_ms = 0) {
        for (int i = 0; i < 64; ++i) {
            if (core.tick(now_ms) == agent::TickResult::idle) {
                return true;
            }
        }
        return false;
    }
};

bool test_tool_results_loop_back_to_the_model() {
    using namespace agent;

    LoopHarness<linux_port::DemoToolExecutor> h;
    h.engine.push_tool("first", 7);
    h.engine.push_tool("second", 8);
    h.engine.push_reply("both done");
    bool ok = expect(h.events.try_push(text_event(1, "do two things")), "queue accepts input") &&
              expect(h.run(), "tool loop returns to idle");
    ok = expect(h.engine.request_count == 3, "the model is asked again after each tool") && ok;
    const InferenceRequest& r0 = h.engine.requests[0];
    const InferenceRequest& r1 = h.engine.requests[1];
    const InferenceRequest& r2 = h.engine.requests[2];
    ok = expect(r0.steps.count == 0, "the first inference of a turn has no steps") && ok;
    ok = expect(r1.steps.count == 1 && r1.steps.items[0].name.equals("echo") &&
                    r1.steps.items[0].args.equals("first") &&
                    r1.steps.items[0].result.equals("tool: first") &&
                    !r1.steps.items[0].failed && r1.steps.items[0].continuation == 7,
                "the second inference sees the first call, its result and handle") && ok;
    ok = expect(r2.steps.count == 2 && r2.steps.items[1].result.equals("tool: second") &&
                    r2.steps.items[1].continuation == 8 &&
                    r2.steps.items[0].result.equals("tool: first"),
                "steps accumulate oldest first") && ok;
    ok = expect(r2.event.text.equals("do two things") && r2.task_id == r0.task_id &&
                    r2.memory.recent.equals(r0.memory.recent.c_str()),
                "every step resends the same event, task and memory") && ok;
    ok = expect(h.output.count() == 1 && !h.output.at(0).is_error &&
                    h.output.at(0).text.equals("both done"),
                "only the final reply is published") && ok;

    // Steps are turn-local: the next turn starts clean and memory holds
    // the user input and the final reply, not the tool traffic.
    h.engine.push_reply("next");
    ok = expect(h.events.try_push(text_event(2, "again")) && h.run(), "second turn runs") && ok;
    ok = expect(h.engine.request_count == 4 && h.engine.requests[3].steps.count == 0,
                "a new turn starts with no steps") && ok;
    ok = expect(contains(h.engine.requests[3].memory.recent, "both done") &&
                    !contains(h.engine.requests[3].memory.recent, "tool: first"),
                "memory keeps the final reply but not tool results") && ok;
    return ok;
}

bool test_tool_step_limit() {
    using namespace agent;

    LoopHarness<linux_port::DemoToolExecutor> h(AgentLimits{2});
    h.engine.push_tool("a", 0);
    h.engine.push_tool("b", 0);
    h.engine.push_tool("c", 0);
    h.engine.push_reply("never");
    bool ok = expect(h.events.try_push(text_event(1, "loop")), "queue accepts input");
    h.run();
    ok = expect(h.core.state() == AgentState::idle && h.engine.request_count == 3,
                "the model is consulted until it exceeds the limit") && ok;
    ok = expect(h.output.count() == 1 && h.output.at(0).is_error &&
                    h.output.at(0).text.equals("tool step limit reached"),
                "a third tool call over a limit of two fails the turn") && ok;

    LoopHarness<linux_port::DemoToolExecutor> none(AgentLimits{0});
    none.engine.push_tool("a", 0);
    ok = expect(none.events.try_push(text_event(1, "x")), "queue accepts input") && ok;
    none.run();
    ok = expect(none.output.count() == 1 && none.output.at(0).is_error &&
                    none.output.at(0).text.equals("tool step limit reached"),
                "a limit of zero forbids model tool calls") && ok;

    // Limits above the fixed capacity are clamped, never overflow the array.
    LoopHarness<linux_port::DemoToolExecutor> big(AgentLimits{200});
    for (std::size_t i = 0; i <= kToolStepCapacity; ++i) {
        big.engine.push_tool("x", 0);
    }
    ok = expect(big.events.try_push(text_event(1, "x")), "queue accepts input") && ok;
    big.run();
    ok = expect(big.engine.request_count == kToolStepCapacity + 1 &&
                    big.output.count() == 1 && big.output.at(0).is_error,
                "an oversized limit is clamped to kToolStepCapacity") && ok;
    return ok;
}

struct FailingTools final : agent::ISystemToolExecutor {
    bool submit(const agent::ToolRequest&, agent::RequestId& id) noexcept override {
        id = ++next_;
        return true;
    }
    agent::PollStatus poll(agent::RequestId, agent::Text& result) noexcept override {
        result.assign("partial garbage");
        return agent::PollStatus::failed;
    }
    agent::RequestId next_ = 0;
};

bool test_tool_failures_reach_the_model() {
    using namespace agent;

    LoopHarness<FailingTools> failing;
    failing.engine.push_tool("x", 0);
    failing.engine.push_reply("sorry, the lamp is offline");
    bool ok = expect(failing.events.try_push(text_event(1, "lamp on")) && failing.run(),
                     "failed tool turn returns to idle");
    const ToolStep& step = failing.engine.requests[1].steps.items[0];
    ok = expect(failing.engine.request_count == 2 && step.failed &&
                    step.result.equals("tool failed"),
                "a failed tool becomes a failed step with a fixed diagnostic") && ok;
    ok = expect(failing.output.count() == 1 && !failing.output.at(0).is_error &&
                    failing.output.at(0).text.equals("sorry, the lamp is offline"),
                "the model answers after a tool failure") && ok;

    LoopHarness<HangingTools> hanging(AgentLimits{}, 100);
    hanging.engine.push_tool("x", 0);
    hanging.engine.push_reply("it took too long");
    ok = expect(hanging.events.try_push(text_event(1, "slow")), "queue accepts input") && ok;
    for (int i = 0; i < 8 && hanging.core.state() != AgentState::waiting_tool; ++i) {
        hanging.core.tick(1000);
    }
    ok = expect(hanging.core.state() == AgentState::waiting_tool &&
                    hanging.core.tick(1099) == TickResult::waiting,
                "a tool within the limit keeps waiting") && ok;
    ok = expect(hanging.core.tick(1100) == TickResult::progress &&
                    hanging.tools.cancel_count == 1 &&
                    hanging.core.state() == AgentState::waiting_inference,
                "a timed-out model tool is cancelled and the model asked again") && ok;
    ok = expect(hanging.run(1100) && hanging.engine.request_count == 2 &&
                    hanging.engine.requests[1].steps.items[0].failed &&
                    hanging.engine.requests[1].steps.items[0].result.equals("tool timed out"),
                "the model sees the timeout as a failed step") && ok;
    ok = expect(hanging.output.count() == 1 &&
                    hanging.output.at(0).text.equals("it took too long"),
                "the turn ends with the model's reply") && ok;
    return ok;
}


// Demo executor that counts submissions, to prove a gated tool never ran.
struct CountingTools final : agent::ISystemToolExecutor {
    bool submit(const agent::ToolRequest& request, agent::RequestId& id) noexcept override {
        ++submits;
        return inner.submit(request, id);
    }
    agent::PollStatus poll(agent::RequestId id, agent::Text& result) noexcept override {
        return inner.poll(id, result);
    }
    void cancel(agent::RequestId id) noexcept override { inner.cancel(id); }
    bool describe(agent::ToolCatalog& catalog) noexcept override {
        ++describes;
        return inner.describe(catalog);
    }
    agent::linux_port::DemoToolExecutor inner;
    int submits = 0;
    int describes = 0;
};

bool test_tool_policy_deny_and_allow() {
    using namespace agent;

    linux_port::StaticToolPolicy policy;  // unlisted tools are denied
    LoopHarness<CountingTools> h(AgentLimits{}, 0, &policy);
    h.engine.push_tool("unlock", 0);
    h.engine.push_reply("I am not allowed to do that");
    bool ok = expect(h.events.try_push(text_event(1, "open the door")) && h.run(),
                     "denied turn returns to idle");
    ok = expect(h.tools.submits == 0, "a denied tool never reaches the executor") && ok;
    ok = expect(h.engine.request_count == 2 &&
                    h.engine.requests[1].steps.items[0].failed &&
                    h.engine.requests[1].steps.items[0].result.equals("tool denied by policy"),
                "the model learns the call was denied") && ok;
    ok = expect(h.output.count() == 1 && !h.output.at(0).is_error &&
                    h.output.at(0).text.equals("I am not allowed to do that"),
                "the model explains the denial") && ok;

    ok = expect(policy.set("echo", ToolVerdict::allow), "rule added") && ok;
    h.engine.push_tool("now allowed", 0);
    h.engine.push_reply("done");
    ok = expect(h.events.try_push(text_event(2, "echo")) && h.run() && h.tools.submits == 1 &&
                    h.engine.requests[3].steps.items[0].result.equals("tool: now allowed"),
                "an allowed tool runs") && ok;

    // A rule-engine tool call has no model to report to: denial fails the turn.
    linux_port::StaticToolPolicy deny_all;
    LoopHarness<CountingTools> rule(AgentLimits{}, 0, &deny_all);
    AgentEvent threshold;
    threshold.id = 3;
    threshold.kind = EventKind::sensor;
    threshold.sensor = SensorCode::threshold;
    threshold.text.assign("temperature=91");
    ok = expect(rule.events.try_push(threshold), "queue accepts sensor event") && ok;
    rule.run();
    ok = expect(rule.tools.submits == 0 && rule.output.count() == 1 &&
                    rule.output.at(0).is_error &&
                    rule.output.at(0).text.equals("tool denied by policy"),
                "a denied rule-engine tool fails the turn without running") && ok;
    return ok;
}

bool test_tool_approval() {
    using namespace agent;

    linux_port::StaticToolPolicy policy;
    policy.set("echo", ToolVerdict::ask);
    LoopHarness<CountingTools> h(AgentLimits{}, 0, &policy, 500);
    bool ok = expect(!h.core.resolve_approval(true) && h.core.pending_approval() == nullptr,
                     "nothing to approve while idle");

    // Approved: the tool runs and the model continues.
    h.engine.push_tool("lamp on", 0);
    h.engine.push_reply("the lamp is on");
    ok = expect(h.events.try_push(text_event(1, "turn on the lamp")), "queue accepts") && ok;
    for (int i = 0; i < 8 && h.core.state() != AgentState::waiting_approval; ++i) {
        h.core.tick(1000);
    }
    ok = expect(h.core.state() == AgentState::waiting_approval && h.tools.submits == 0,
                "the turn pauses before running the tool") && ok;
    ok = expect(h.output.count() == 1 &&
                    h.output.at(0).kind == ResponseKind::approval_request &&
                    !h.output.at(0).is_error && h.output.at(0).event_id == 1 &&
                    h.output.at(0).text.equals("echo: lamp on"),
                "an approval request names the tool and its arguments") && ok;
    ok = expect(h.core.pending_approval() != nullptr &&
                    h.core.pending_approval()->args.equals("lamp on"),
                "the pending call is inspectable") && ok;
    ok = expect(h.core.tick(1499) == TickResult::waiting, "approval keeps waiting") && ok;
    ok = expect(h.core.resolve_approval(true) && !h.core.resolve_approval(true),
                "approval resolves once") && ok;
    ok = expect(h.run(1499) && h.tools.submits == 1 &&
                    h.engine.requests[1].steps.items[0].result.equals("tool: lamp on") &&
                    h.output.count() == 2 && h.output.at(1).kind == ResponseKind::reply &&
                    h.output.at(1).text.equals("the lamp is on"),
                "an approved tool runs and the model replies") && ok;

    // Denied by the person: the tool never runs; the model is told.
    h.engine.push_tool("door", 0);
    h.engine.push_reply("ok, leaving it");
    ok = expect(h.events.try_push(text_event(2, "unlock")), "queue accepts") && ok;
    for (int i = 0; i < 8 && h.core.state() != AgentState::waiting_approval; ++i) {
        h.core.tick(2000);
    }
    ok = expect(h.core.resolve_approval(false) && h.run(2000) && h.tools.submits == 1 &&
                    h.engine.requests[3].steps.items[0].result.equals("tool denied by user") &&
                    h.output.at(h.output.count() - 1).text.equals("ok, leaving it"),
                "a denied approval reaches the model as a failed step") && ok;

    // Nobody answers: expiry counts as a denial.
    h.engine.push_tool("late", 0);
    h.engine.push_reply("no answer, skipped");
    ok = expect(h.events.try_push(text_event(3, "late")), "queue accepts") && ok;
    for (int i = 0; i < 8 && h.core.state() != AgentState::waiting_approval; ++i) {
        h.core.tick(3000);
    }
    ok = expect(h.core.tick(3499) == TickResult::waiting && h.core.tick(3500) != TickResult::waiting,
                "approval expires at the limit") && ok;
    ok = expect(h.run(3500) && h.tools.submits == 1 &&
                    h.engine.requests[5].steps.items[0].result.equals("tool approval timed out"),
                "an expired approval is a denial") && ok;

    // Cancelling the turn abandons the approval.
    h.engine.push_tool("x", 0);
    ok = expect(h.events.try_push(text_event(4, "x")), "queue accepts") && ok;
    for (int i = 0; i < 8 && h.core.state() != AgentState::waiting_approval; ++i) {
        h.core.tick(4000);
    }
    ok = expect(h.core.cancel_turn() && h.core.state() == AgentState::idle &&
                    !h.core.resolve_approval(true) && h.tools.submits == 1 &&
                    h.output.at(h.output.count() - 1).text.equals("turn cancelled"),
                "cancel_turn drops a pending approval without running the tool") && ok;
    return ok;
}

bool test_realtime_bridge_tool_policy() {
    using namespace agent;
    using namespace agent::linux_port;

    LinuxAgentStore store;
    TaskStack tasks(store);
    StubTaskRouter router;
    CountingTools tools;
    LoopbackRealtimeSession session;
    RealtimeAgentBridge bridge(session, tasks, router, store, &tools, nullptr);
    StaticToolPolicy policy;
    policy.set("echo", ToolVerdict::ask);
    bridge.set_tool_policy(&policy);

    bool ok = expect(open_bridge_session(session, 95), "policy session opens");
    RealtimeCallId call_id = 0;
    Text result;
    ok = expect(inject(session, RealtimeEventKind::tool_call, "x") && bridge.pump(95, 1, 0) &&
                    session.take_tool_result(call_id, result) &&
                    result.equals("tool needs approval") && tools.submits == 0 &&
                    bridge.tool_calls_denied() == 1 && !bridge.tool_pending(),
                "ask is refused on a realtime turn, which cannot pause") && ok;
    policy.set("echo", ToolVerdict::deny);
    ok = expect(inject(session, RealtimeEventKind::tool_call, "y") && bridge.pump(95, 1, 0) &&
                    session.take_tool_result(call_id, result) &&
                    result.equals("tool denied by policy") && tools.submits == 0,
                "deny answers the realtime call without running the tool") && ok;

    RealtimeEvent e;
    e.kind = RealtimeEventKind::tool_call;
    e.turn_id = 1;
    e.tool_name.assign("sensor_alert");
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted &&
                    bridge.pump(95, 1, 0) && session.take_tool_result(call_id, result) &&
                    result.equals("tool not available to the model") && tools.submits == 0,
                "a realtime model cannot call a user_only tool") && ok;
    e.tool_name.assign("format_disk");
    ok = expect(session.inject_server_event(e) == RealtimeResult::accepted &&
                    bridge.pump(95, 1, 0) && session.take_tool_result(call_id, result) &&
                    result.equals("unknown tool") && tools.submits == 0 &&
                    bridge.tool_calls_denied() == 4,
                "a realtime call to an unknown tool is refused") && ok;
    return ok;
}


bool test_tool_catalog() {
    using namespace agent;

    LoopHarness<CountingTools> h;
    h.engine.push_named_tool("format_disk", "now");
    h.engine.push_named_tool("sensor_alert", "fake");
    h.engine.push_tool("real", 0);
    h.engine.push_reply("done");
    bool ok = expect(h.events.try_push(text_event(1, "try things")) && h.run(),
                     "catalog turn returns to idle");
    const ToolSteps& steps = h.engine.requests[3].steps;
    ok = expect(steps.count == 3 && steps.items[0].failed &&
                    steps.items[0].result.equals("unknown tool"),
                "a tool missing from the catalog is refused") && ok;
    ok = expect(steps.items[1].failed &&
                    steps.items[1].result.equals("tool not available to the model"),
                "a user_only tool is refused to the model") && ok;
    ok = expect(!steps.items[2].failed && steps.items[2].result.equals("tool: real") &&
                    h.tools.submits == 1,
                "only the catalogued, model-callable tool runs") && ok;
    ok = expect(h.tools.describes == 1, "the catalog is read once and cached") && ok;

    // The rule engine may still use the user_only tool.
    AgentEvent threshold;
    threshold.id = 2;
    threshold.kind = EventKind::sensor;
    threshold.sensor = SensorCode::threshold;
    threshold.text.assign("temperature=91");
    ok = expect(h.events.try_push(threshold) && h.run() && h.tools.submits == 2 &&
                    h.output.at(h.output.count() - 1).text.equals("alert: temperature=91"),
                "user_only tools stay available to the rule engine") && ok;

    ok = expect(h.core.refresh_tool_catalog() && h.tools.describes == 2,
                "refresh re-reads the catalog while idle") && ok;
    h.engine.push_tool("x", 0);
    ok = expect(h.events.try_push(text_event(3, "x")), "queue accepts") && ok;
    h.core.tick(0);
    ok = expect(h.core.state() != AgentState::idle && !h.core.refresh_tool_catalog(),
                "refresh is refused while a turn is in flight") && ok;
    return ok;
}


// Executor that declares a full catalog, leaving no room for built-ins.
struct FullCatalogTools final : agent::ISystemToolExecutor {
    bool describe(agent::ToolCatalog& catalog) noexcept override {
        catalog = agent::ToolCatalog{};
        for (std::size_t i = 0; i < catalog.items.size(); ++i) {
            char name[8] = {'t', static_cast<char>('0' + i), '\0'};
            catalog.items[i].name.assign(name);
        }
        catalog.count = catalog.items.size();
        return true;
    }
    bool submit(const agent::ToolRequest&, agent::RequestId&) noexcept override { return false; }
    agent::PollStatus poll(agent::RequestId, agent::Text&) noexcept override {
        return agent::PollStatus::failed;
    }
};

bool test_memory_tools() {
    using namespace agent;

    LoopHarness<CountingTools> h;
    h.engine.push_named_tool(kRememberFactTool, "likes green tea");
    h.engine.push_reply("ok");
    bool ok = expect(h.events.try_push(text_event(1, "I like green tea")) && h.run(),
                     "turn with a disabled memory tool runs");
    ok = expect(h.engine.requests[1].steps.items[0].result.equals("unknown tool"),
                "memory tools are off by default") && ok;
    ToolCatalog catalog;
    ok = expect(h.core.model_tool_catalog(catalog) && catalog.count == 2 &&
                    catalog.find(ToolName{}) == nullptr,
                "the model catalog is the executor's when built-ins are off") && ok;

    ok = expect(h.core.set_memory_tools(true), "memory tools enabled while idle") && ok;
    ToolName remember;
    remember.assign(kRememberFactTool);
    ToolName invalidate;
    invalidate.assign(kInvalidateFactTool);
    ok = expect(h.core.model_tool_catalog(catalog) && catalog.count == 4 &&
                    catalog.find(remember) != nullptr && catalog.find(invalidate) != nullptr &&
                    !catalog.find(remember)->user_only &&
                    !catalog.find(remember)->description.empty(),
                "enabled built-ins are added to the model catalog") && ok;

    h.engine.push_named_tool(kRememberFactTool, "likes green tea");
    h.engine.push_named_tool(kRememberFactTool, "");
    h.engine.push_reply("noted");
    AgentEvent archived = text_event(2, "remember that I like green tea");
    archived.retention = RetentionPolicy::archive_allowed;
    ok = expect(h.events.try_push(archived) && h.run(), "memory tool turn runs") && ok;
    const ToolSteps& steps = h.engine.requests[4].steps;
    ok = expect(steps.count == 2 && !steps.items[0].failed &&
                    steps.items[0].result.equals("remembered") && steps.items[1].failed &&
                    steps.items[1].result.equals("empty fact"),
                "remember_fact stores a fact and rejects an empty one") && ok;
    ok = expect(h.tools.submits == 0, "built-ins never reach the executor") && ok;
    MemoryContext context;
    Text tea;
    tea.assign("green tea");
    ArchiveResults hits;
    ok = expect(h.store.recall(1, Text{}, context) &&
                    contains(context.protected_facts, "fact: likes green tea"),
                "the fact is a protected fact of the active task") && ok;
    ok = expect(h.store.search_archive(1, tea, hits) && hits.count >= 1,
                "an archive_allowed event lets the fact be archived") && ok;

    // Retention never widens: a task_only event keeps its fact out of the archive.
    h.engine.push_named_tool(kRememberFactTool, "parks on level 3");
    h.engine.push_reply("ok");
    Text level;
    level.assign("level 3");
    ok = expect(h.events.try_push(text_event(3, "I park on level 3")) && h.run() &&
                    h.store.recall(1, Text{}, context) &&
                    contains(context.protected_facts, "parks on level 3") &&
                    h.store.search_archive(1, level, hits) && hits.count == 0,
                "a task_only event keeps the fact task-only") && ok;

    // The policy gates built-ins like any tool.
    linux_port::StaticToolPolicy deny_all;
    LoopHarness<CountingTools> gated(AgentLimits{}, 0, &deny_all);
    ok = expect(gated.core.set_memory_tools(true), "enabled") && ok;
    gated.engine.push_named_tool(kRememberFactTool, "secret");
    gated.engine.push_reply("ok");
    ok = expect(gated.events.try_push(text_event(1, "x")) && gated.run() &&
                    gated.engine.requests[1].steps.items[0].result.equals(
                        "tool denied by policy") &&
                    gated.store.recall(1, Text{}, context) &&
                    !contains(context.protected_facts, "secret"),
                "a denied remember_fact writes nothing") && ok;

    gated.engine.push_named_tool(kRememberFactTool, "x");
    ok = expect(gated.events.try_push(text_event(2, "y")), "queue accepts") && ok;
    gated.core.tick(0);
    ok = expect(!gated.core.set_memory_tools(false), "the setting is idle-only") && ok;

    LoopHarness<FullCatalogTools> full;
    ok = expect(full.core.set_memory_tools(true) && !full.core.model_tool_catalog(catalog),
                "a full catalog leaves no room for built-ins and says so") && ok;
    return ok;
}


bool test_fact_invalidation() {
    using namespace agent;

    LoopHarness<CountingTools> h;
    bool ok = expect(h.core.set_memory_tools(true), "memory tools enabled");
    h.engine.push_named_tool(kRememberFactTool, "lives in Paris");
    h.engine.push_named_tool(kRememberFactTool, "works in Paris");
    h.engine.push_reply("noted");
    AgentEvent first = text_event(1, "I live and work in Paris");
    first.retention = RetentionPolicy::archive_allowed;
    ok = expect(h.events.try_push(first) && h.run(), "facts remembered") && ok;

    h.engine.push_named_tool(kInvalidateFactTool, "Paris");
    h.engine.push_named_tool(kInvalidateFactTool, "Rome");
    h.engine.push_named_tool(kInvalidateFactTool, "lives in Paris");
    h.engine.push_named_tool(kRememberFactTool, "lives in Berlin");
    h.engine.push_reply("updated");
    ok = expect(h.events.try_push(text_event(2, "I moved to Berlin")) && h.run(),
                "correction turn runs") && ok;
    const ToolSteps& steps = h.engine.requests[h.engine.request_count - 1].steps;
    ok = expect(steps.count == 4 && steps.items[0].failed &&
                    steps.items[0].result.equals("several facts match; quote one exactly") &&
                    steps.items[1].failed && steps.items[1].result.equals("no matching fact") &&
                    !steps.items[2].failed && steps.items[2].result.equals("fact invalidated") &&
                    steps.items[3].result.equals("remembered"),
                "ambiguous and unknown matches are refused; an exact one is invalidated") && ok;

    MemoryContext context;
    ok = expect(h.store.recall(1, Text{}, context) &&
                    !contains(context.protected_facts, "lives in Paris") &&
                    contains(context.protected_facts, "works in Paris") &&
                    contains(context.protected_facts, "lives in Berlin"),
                "protected recall drops only the invalidated fact") && ok;

    // The archive keeps the old fact, and the model sees it marked stale.
    h.engine.push_reply("you used to live in Paris");
    AgentEvent ask = text_event(3, "where did I live before?");
    ask.search_archive = true;
    ask.archive_query.assign("lives in Paris");
    ok = expect(h.events.try_push(ask) && h.run(), "archive search turn runs") && ok;
    const InferenceRequest& last = h.engine.requests[h.engine.request_count - 1];
    ok = expect(contains(last.memory.archive, "fact (no longer valid): lives in Paris"),
                "an invalidated archive hit is shown as no longer valid") && ok;
    ArchiveResults hits;
    Text q;
    q.assign("lives in Paris");
    ok = expect(h.store.search_archive(1, q, hits) && hits.count == 1 &&
                    hits.items[0].invalidated_at_ms == 2000,
                "the archive copy carries the invalidating event's time") && ok;
    return ok;
}


// Counts one token per byte of summary + recent, so tests pick exact targets.
struct ByteCounter final : agent::ITokenCounter {
    bool count(const agent::TaskSnapshot&, const agent::AgentEvent&,
               const agent::MemoryContext& memory, std::uint32_t& tokens) noexcept override {
        tokens = static_cast<std::uint32_t>(memory.summary.size() + memory.recent.size());
        return true;
    }
};

// Compressor stage with a canned outcome; records what it was asked.
struct FakeStage final : agent::IContextCompressor {
    static constexpr std::size_t kSlots = 4;
    struct Slot {
        agent::RequestId id = 0;
        int polls_left = 0;
    };
    bool submit(const agent::ContextCompressionRequest& request,
                agent::RequestId& id) noexcept override {
        std::size_t slot = kSlots;
        for (std::size_t i = 0; i < kSlots; ++i) {
            if (slots[i].id == 0) {
                slot = i;
                break;
            }
        }
        if (slot == kSlots) {
            return false;
        }
        ++submits;
        seen_recent = request.memory.recent;
        id = ++next_;
        slots[slot] = Slot{id, delay};
        return true;
    }
    agent::PollStatus poll(agent::RequestId id,
                          agent::ContextCompressionResult& result) noexcept override {
        Slot* slot = find(id);
        if (slot == nullptr) {
            return agent::PollStatus::failed;
        }
        if (slot->polls_left > 0) {
            --slot->polls_left;
            return agent::PollStatus::pending;
        }
        *slot = Slot{};
        if (fail) {
            return agent::PollStatus::failed;
        }
        result = agent::ContextCompressionResult{};
        result.recent.assign(output);
        return agent::PollStatus::ready;
    }
    void cancel(agent::RequestId id) noexcept override {
        Slot* slot = find(id);
        if (slot != nullptr) {
            *slot = Slot{};
            ++cancels;
        }
    }
    Slot* find(agent::RequestId id) noexcept {
        if (id == 0) {
            return nullptr;
        }
        for (Slot& slot : slots) {
            if (slot.id == id) {
                return &slot;
            }
        }
        return nullptr;
    }
    std::array<Slot, kSlots> slots{};
    const char* output = "";
    bool fail = false;
    int delay = 0;
    int submits = 0;
    int cancels = 0;
    agent::MemoryText seen_recent;
    agent::RequestId next_ = 0;
};

agent::PollStatus drive(agent::ChainedCompressor& chain, agent::RequestId id,
                        agent::ContextCompressionResult& result) {
    agent::PollStatus status = agent::PollStatus::pending;
    for (int i = 0; i < 16 && status == agent::PollStatus::pending; ++i) {
        status = chain.poll(id, result);
    }
    return status;
}

bool test_chained_compressor() {
    using namespace agent;

    ContextCompressionRequest request;
    request.memory.recent.assign("a long original window of recent turns");
    request.target_tokens = 10;
    ByteCounter counter;
    ContextCompressionResult result;
    RequestId id = 0;

    // The cheap stage fits: the expensive stage never runs.
    FakeStage cheap;
    FakeStage model;
    cheap.output = "short";
    model.output = "model";
    ChainedCompressor chain(counter);
    bool ok = expect(chain.add_stage(cheap) && chain.add_stage(model), "stages added");
    ok = expect(chain.submit(request, id) && drive(chain, id, result) == PollStatus::ready &&
                    result.recent.equals("short") && model.submits == 0 &&
                    chain.last_stage() == 0,
                "a cheap result within target skips the model stage") && ok;

    // Over target: the next stage gets the original request, not the cheap output.
    cheap.output = "still far too long for ten";
    model.delay = 2;
    ok = expect(chain.submit(request, id) && drive(chain, id, result) == PollStatus::ready &&
                    result.recent.equals("model") && model.submits == 1 &&
                    model.seen_recent.equals(request.memory.recent.c_str()) &&
                    chain.last_stage() == 1,
                "an over-target result hands the original request to the next stage") && ok;

    // A failing stage also hands over.
    cheap.fail = true;
    ok = expect(chain.submit(request, id) && drive(chain, id, result) == PollStatus::ready &&
                    result.recent.equals("model") && model.submits == 2,
                "a failed stage hands over to the next") && ok;

    // The last stage's result is returned even over target; the core judges it.
    cheap.fail = false;
    model.output = "the model could not get it short";
    ok = expect(chain.submit(request, id) && drive(chain, id, result) == PollStatus::ready &&
                    result.recent.equals("the model could not get it short"),
                "the last stage's result is returned even when over target") && ok;

    model.fail = true;
    cheap.fail = true;
    ok = expect(chain.submit(request, id) && drive(chain, id, result) == PollStatus::failed,
                "the chain fails when every stage fails") && ok;

    // Concurrent requests: a second request can run alongside the first,
    // and cancelling one leaves the other untouched.
    cheap.fail = false;
    model.fail = false;
    cheap.output = "short";
    cheap.delay = 5;
    RequestId other = 0;
    ok = expect(chain.submit(request, id) && chain.submit(request, other) && id != other,
                "a second request runs alongside the first") && ok;
    chain.cancel(id);
    ok = expect(chain.poll(id, result) == PollStatus::failed &&
                    chain.poll(other, result) == PollStatus::pending,
                "cancelling one request leaves the other running") && ok;
    ok = expect(drive(chain, other, result) == PollStatus::ready && result.recent.equals("short"),
                "the other request still completes") && ok;

    // A full chain refuses a new request until one finishes.
    RequestId many[ChainedCompressor::kMaxConcurrentRequests];
    bool accepted_all = true;
    for (RequestId& slot : many) {
        accepted_all = chain.submit(request, slot) && accepted_all;
    }
    RequestId overflow = 0;
    ok = expect(accepted_all && !chain.submit(request, overflow),
                "a full chain refuses another request") && ok;
    for (RequestId slot : many) {
        chain.cancel(slot);
    }

    ChainedCompressor empty(counter);
    ok = expect(!empty.submit(request, id), "a chain without stages refuses work") && ok;
    return ok;
}


// Output sink that reports how much reply text was heard before a barge-in.
struct HearingSink final : agent::RealtimeAgentBridge::IOutputSink {
    bool on_text_delta(const agent::Text&) noexcept override { return true; }
    bool on_audio(const agent::RealtimeEvent&) noexcept override { return true; }
    std::size_t heard_text_bytes(agent::RealtimeTurnId) noexcept override { return heard; }
    std::size_t heard = 0;
};

bool interrupted_turn(agent::RealtimeSessionId id, agent::RealtimeAgentBridge::IOutputSink* sink,
                      const char* reply, const char* provider_heard, agent::MemoryContext& after,
                      std::size_t& turns) {
    using namespace agent;
    using namespace agent::linux_port;
    LinuxAgentStore store;
    TaskStack tasks(store);
    StubTaskRouter router;
    LoopbackRealtimeSession session;
    RealtimeAgentBridge bridge(session, tasks, router, store, nullptr, nullptr);
    bridge.set_output_sink(sink);
    if (!open_bridge_session(session, id) ||
        !inject(session, RealtimeEventKind::input_transcript_final, "tell me a story")) {
        return false;
    }
    for (int i = 0; i < 8; ++i) {
        bridge.pump(id, 1, 1000);
    }
    RealtimeEvent e;
    e.kind = RealtimeEventKind::response_interrupted;
    e.turn_id = 1;
    e.message.assign(provider_heard);
    if (!inject(session, RealtimeEventKind::output_text_delta, reply) ||
        !bridge.pump(id, 1, 1000) ||
        session.inject_server_event(e) != RealtimeResult::accepted) {
        return false;
    }
    for (int i = 0; i < 4; ++i) {
        bridge.pump(id, 1, 1000);
    }
    TaskSnapshot snapshot;
    turns = store.load(1, snapshot) ? snapshot.turn_count : 0;
    return store.recall(1, Text{}, after);
}

bool test_realtime_interruption_keeps_heard_text() {
    using namespace agent;

    MemoryContext after;
    std::size_t turns = 0;
    HearingSink sink;
    sink.heard = 9;
    bool ok = expect(interrupted_turn(96, &sink, "Once upon a time", "", after, turns) &&
                         contains(after.recent, "agent: Once upon [interrupted]") &&
                         !contains(after.recent, "a time") && turns == 1,
                     "only the heard part of an interrupted reply is kept, marked as cut");

    sink.heard = 7;  // inside the third byte-triple: back off to a character boundary
    ok = expect(interrupted_turn(97, &sink, "\xE4\xBD\xA0\xE5\xA5\xBD\xE4\xB8\x96", "", after,
                                 turns) &&
                    contains(after.recent, "agent: \xE4\xBD\xA0\xE5\xA5\xBD [interrupted]"),
                "the heard prefix is cut on a UTF-8 boundary") && ok;

    ok = expect(interrupted_turn(98, nullptr, "Once upon a time", "Once upon a", after, turns) &&
                    contains(after.recent, "agent: Once upon a [interrupted]"),
                "a provider-reported heard transcript is used as is") && ok;

    // A transcript longer than a task title is cut on a character boundary.
    {
        using namespace agent::linux_port;
        LinuxAgentStore store;
        TaskStack tasks(store);
        StubTaskRouter router;
        LoopbackRealtimeSession session;
        RealtimeAgentBridge bridge(session, tasks, router, store, nullptr, nullptr);
        // "a" + 30 three-byte characters: a byte cut at 63 would split one.
        std::string long_text = "a";
        for (int i = 0; i < 30; ++i) {
            long_text += "\xE4\xBD\xA0";
        }
        ok = expect(open_bridge_session(session, 100) &&
                        inject(session, RealtimeEventKind::input_transcript_final,
                               long_text.c_str()),
                    "long transcript injected") && ok;
        for (int i = 0; i < 8; ++i) {
            bridge.pump(100, 1, 1000);
        }
        TaskSnapshot snapshot;
        ok = expect(store.load(1, snapshot) && snapshot.title.size() == 61,
                    "a truncated title never splits a UTF-8 character") && ok;
    }

    sink.heard = 0;
    ok = expect(interrupted_turn(99, &sink, "Once upon a time", "", after, turns) &&
                    !contains(after.recent, "Once upon") && turns == 0,
                "nothing heard: the partial reply is discarded as before") && ok;
    return ok;
}


agent::ToolDescriptor tool(const char* name, const char* description) {
    agent::ToolDescriptor d;
    d.name.assign(name);
    d.description.assign(description);
    return d;
}

bool test_keyword_tool_selector() {
    using namespace agent;

    ToolCatalog available;
    available.items[0] = tool("music", "Play music or a song.");
    available.items[1] = tool("light", "\xE6\x89\x93\xE5\xBC\x80\xE6\x88\x96\xE5\x85\xB3"
                                       "\xE9\x97\xAD\xE7\x81\xAF");  // 打开或关闭灯
    available.items[2] = tool("remember_fact", "Keep a durable fact.");
    available.count = 3;

    AgentEvent zh = text_event(1, "\xE6\x8A\x8A\xE7\x81\xAF\xE6\x89\x93\xE5\xBC\x80");  // 把灯打开
    AgentEvent en = text_event(2, "Play some MUSIC please");
    bool ok = expect(KeywordToolSelector::score(zh.text, available.items[1]) == 3 &&
                         KeywordToolSelector::score(zh.text, available.items[0]) == 0,
                     "Chinese matches character by character");
    ok = expect(KeywordToolSelector::score(en.text, available.items[0]) == 2,
                "English words match case-insensitively, each counted once") && ok;

    KeywordToolSelector one(1);
    ToolCatalog offered;
    ok = expect(one.select(zh, available, offered) && offered.count == 1 &&
                    offered.items[0].name.equals("light"),
                "the best-matching tool is offered") && ok;
    ok = expect(one.select(en, available, offered) && offered.count == 1 &&
                    offered.items[0].name.equals("music"),
                "a different request offers a different tool") && ok;

    KeywordToolSelector pinned(2);
    ok = expect(pinned.pin("remember_fact"), "pin accepted") && ok;
    ok = expect(pinned.select(en, available, offered) && offered.count == 2 &&
                    offered.items[0].name.equals("remember_fact") &&
                    offered.items[1].name.equals("music"),
                "pinned tools come first, then the best match") && ok;

    AgentEvent none = text_event(3, "hello there");
    KeywordToolSelector two(2);
    ok = expect(two.select(none, available, offered) && offered.count == 2 &&
                    offered.items[0].name.equals("music") &&
                    offered.items[1].name.equals("light"),
                "without matches the slots are filled in catalog order") && ok;
    return ok;
}

// Selector that returns names it was given plus junk, to prove the core
// only offers real, model-callable tools.
struct UnrulySelector final : agent::IToolSelector {
    bool select(const agent::AgentEvent&, const agent::ToolCatalog&,
                agent::ToolCatalog& offered) noexcept override {
        offered = agent::ToolCatalog{};
        offered.items[0].name.assign("echo");
        offered.items[1].name.assign("sensor_alert");  // user_only
        offered.items[2].name.assign("made_up");
        offered.items[3].name.assign("echo");  // duplicate
        offered.count = 4;
        return result;
    }
    bool result = true;
};

bool test_tool_selection_in_core() {
    using namespace agent;

    LoopHarness<CountingTools> h;
    bool ok = expect(h.core.set_memory_tools(true), "memory tools on");
    h.engine.push_reply("hi");
    ok = expect(h.events.try_push(text_event(1, "hi")) && h.run(), "plain turn") && ok;
    const ToolCatalog& all = h.engine.requests[0].tools;
    ok = expect(all.count == 3 && all.items[0].name.equals("echo") &&
                    all.find(ToolName{}) == nullptr,
                "without a selector every model-callable tool is offered") && ok;
    ToolName alert;
    alert.assign("sensor_alert");
    ok = expect(all.find(alert) == nullptr, "user_only tools are never offered") && ok;

    KeywordToolSelector selector(1);
    ok = expect(h.core.set_tool_selector(&selector), "selector set") && ok;
    h.engine.push_named_tool(kRememberFactTool, "x");
    h.engine.push_tool("hello", 0);
    h.engine.push_reply("done");
    ok = expect(h.events.try_push(text_event(2, "echo hello")) && h.run(), "selected turn") && ok;
    const InferenceRequest& first = h.engine.requests[1];
    const InferenceRequest& last = h.engine.requests[3];
    ok = expect(first.tools.count == 1 && first.tools.items[0].name.equals("echo") &&
                    last.tools.count == 1,
                "the selected subset is offered and stays fixed for the turn") && ok;
    ok = expect(last.steps.items[0].failed &&
                    last.steps.items[0].result.equals("tool not offered this turn") &&
                    !last.steps.items[1].failed && h.tools.submits == 1,
                "a tool left out this turn is refused; the offered one runs") && ok;

    UnrulySelector unruly;
    ok = expect(h.core.set_tool_selector(&unruly), "unruly selector set") && ok;
    h.engine.push_reply("ok");
    ok = expect(h.events.try_push(text_event(3, "x")) && h.run() &&
                    h.engine.requests[4].tools.count == 1 &&
                    h.engine.requests[4].tools.items[0].name.equals("echo"),
                "selector output is filtered to real, model-callable, unique tools") && ok;
    unruly.result = false;
    h.engine.push_reply("ok");
    ok = expect(h.events.try_push(text_event(4, "x")) && h.run() &&
                    h.engine.requests[5].tools.count == 3,
                "a selector that declines offers every tool") && ok;
    return ok;
}


struct RecordingTracer final : agent::IAgentTracer {
    void on_trace(const agent::TraceEvent& event) noexcept override {
        if (count < events.size()) {
            events[count] = event;
            if (event.detail != nullptr) {
                details[count].assign(event.detail);
            }
            if (event.tool != nullptr) {
                tools[count] = *event.tool;
            }
            ++count;
        }
    }
    std::string sequence() const {
        std::string out;
        for (std::size_t i = 0; i < count; ++i) {
            out += agent::to_string(events[i].kind);
            if (events[i].kind == agent::TraceKind::wait_started ||
                events[i].kind == agent::TraceKind::wait_ended) {
                out += std::string(":") + agent::to_string(events[i].state);
            }
            if (events[i].outcome != agent::TraceOutcome::none) {
                out += std::string("=") + agent::to_string(events[i].outcome);
            }
            out += ' ';
        }
        return out;
    }
    std::array<agent::TraceEvent, 32> events{};
    std::array<agent::Text, 32> details{};
    std::array<agent::ToolName, 32> tools{};
    std::size_t count = 0;
};

bool test_tracer() {
    using namespace agent;

    LoopHarness<CountingTools> h;
    RecordingTracer tracer;
    h.core.set_tracer(&tracer);
    h.engine.push_tool("lamp", 0);
    h.engine.push_reply("on");
    bool ok = expect(h.events.try_push(text_event(1, "lamp on")) && h.run(1000), "turn runs");
    ok = expect(tracer.sequence() ==
                    "turn_started wait_started:task_route wait_ended:task_route=ready "
                    "wait_started:inference wait_ended:inference=ready "
                    "wait_started:tool wait_ended:tool=ready tool_step "
                    "wait_started:inference wait_ended:inference=ready turn_finished ",
                "a tool-loop turn traces every wait and step in order") && ok;
    const TraceEvent& step = tracer.events[7];
    ok = expect(step.kind == TraceKind::tool_step && tracer.tools[7].equals("echo") &&
                    !step.failed && step.event_id == 1 && step.task_id == 1 &&
                    step.clock_valid && step.now_ms == 1000,
                "events carry the tool, ids and the tick clock") && ok;
    ok = expect(tracer.events[1].request_id != 0 &&
                    tracer.events[1].request_id == tracer.events[2].request_id,
                "a wait's start and end name the same request") && ok;

    // A timeout and a failure are traced with their detail.
    HangingHarness hang(100);
    RecordingTracer timeouts;
    hang.core.set_tracer(&timeouts);
    ok = expect(hang.events.try_push(text_event(2, "x")) && hang.reach_inference(0), "waits") &&
         ok;
    hang.core.tick(100);
    ok = expect(timeouts.count >= 2 &&
                    timeouts.events[timeouts.count - 2].outcome == TraceOutcome::timed_out &&
                    timeouts.events[timeouts.count - 2].state == AgentState::waiting_inference &&
                    timeouts.events[timeouts.count - 1].kind == TraceKind::turn_failed &&
                    timeouts.details[timeouts.count - 1].equals("inference timed out"),
                "a timeout traces the expired wait and the failed turn") && ok;

    // Approval and its cancellation.
    linux_port::StaticToolPolicy policy;
    policy.set("echo", ToolVerdict::ask);
    LoopHarness<CountingTools> ask(AgentLimits{}, 0, &policy);
    RecordingTracer approvals;
    ask.core.set_tracer(&approvals);
    ask.engine.push_tool("x", 0);
    ok = expect(ask.events.try_push(text_event(3, "x")), "queue accepts") && ok;
    for (int i = 0; i < 8 && ask.core.state() != AgentState::waiting_approval; ++i) {
        ask.core.tick(0);
    }
    ok = expect(ask.core.cancel_turn(), "cancel the pending approval") && ok;
    const std::string seq = approvals.sequence();
    ok = expect(seq.find("approval_requested approval_resolved=cancelled turn_failed") !=
                        std::string::npos &&
                    seq.find("wait_started:approval") == std::string::npos,
                "an approval is traced as requested and resolved, not as a backend wait") && ok;
    return ok;
}

// The capability list: invariants, the catalog built from it, and the
// policy's verdicts (docs/agent-boundaries.md).
bool test_capabilities() {
    using agent::Capability;
    using B = agent::CapabilityBucket;
    using E = agent::CapabilityEffect;
    bool ok = true;
    static constexpr Capability kList[] = {
        {"clock", B::act, E::read, false, false, "Read the time.", "Unused.", "time stated", nullptr},
        {"clip", B::confirm, E::local, false, false, "Copy text.", "Text.", "on the clipboard", nullptr},
        {"pay", B::confirm, E::outward, false, false, "Pay.", "Amount.", "receipt shown", nullptr},
        {"alarm", B::act, E::local, true, false, "Alarm.", "Reading.", "alarm shown", nullptr},
        {"remember_fact", B::act, E::local, false, true, "Remember.", "Fact.", "fact listed", nullptr},
        {"write_calendar", B::handoff, E::read, false, false, "adding events", nullptr, "user saves it", "user"},
        {"diagnose", B::refuse, E::read, false, false, "diagnosis", nullptr, "suggest a doctor", nullptr},
    };
    const agent::CapabilitySet set = agent::capability_set(kList);
    ok = expect(agent::check_capabilities(set).ok(), "a well-formed capability list passes") && ok;

    agent::ToolCatalog catalog;
    ok = expect(agent::build_tool_catalog(set, catalog) && catalog.count == 4 &&
                    catalog.items[0].name.equals("clock") && catalog.items[3].name.equals("alarm") &&
                    catalog.items[3].user_only && catalog.items[1].name.equals("clip") &&
                    catalog.items[2].name.equals("pay"),
                "the catalog holds the tools in order, without builtins, handoffs or refusals") && ok;

    const auto bad = [](const Capability& c) {
        const Capability one[] = {c};
        return agent::check_capabilities(agent::capability_set(one)).error;
    };
    ok = expect(bad({"send", B::act, E::outward, false, false, "Send.", "Text.", "sent", nullptr}) ==
                    agent::CapabilityError::outward_needs_confirm,
                "an outward tool cannot run without a yes") && ok;
    ok = expect(bad({"x", B::act, E::read, false, false, "X.", "Arg.", "", nullptr}) ==
                    agent::CapabilityError::missing_text,
                "every tool states when it is done") && ok;
    ok = expect(bad({"x", B::handoff, E::read, false, false, "x", nullptr, "next", nullptr}) ==
                    agent::CapabilityError::missing_text,
                "a handoff names who takes it") && ok;
    ok = expect(bad({"x", B::refuse, E::read, true, false, "x", nullptr, "no", nullptr}) ==
                    agent::CapabilityError::not_a_tool,
                "a refusal is not a tool") && ok;
    const std::string long_text(200, 'a');
    ok = expect(bad({"x", B::act, E::read, false, false, long_text.c_str(), "Arg.", "done", nullptr}) ==
                    agent::CapabilityError::too_long,
                "a description must fit the catalog") && ok;
    static constexpr Capability kTwice[] = {
        {"a", B::act, E::read, false, false, "A.", "Arg.", "done", nullptr},
        {"a", B::refuse, E::read, false, false, "a", nullptr, "no", nullptr},
    };
    ok = expect(agent::check_capabilities(agent::capability_set(kTwice)).error ==
                    agent::CapabilityError::duplicate_name && agent::check_capabilities(agent::capability_set(kTwice)).index == 1,
                "names are unique and the check points at the entry") && ok;

    agent::CapabilityPolicy policy(set);
    const auto verdict = [&policy](const char* name, agent::ToolOrigin origin) {
        agent::ToolRequest r;
        r.name.assign(name);
        return policy.check(r, origin);
    };
    using agent::ToolOrigin;
    using agent::ToolVerdict;
    ok = expect(verdict("clock", ToolOrigin::model) == ToolVerdict::allow &&
                    verdict("clip", ToolOrigin::model) == ToolVerdict::ask &&
                    verdict("pay", ToolOrigin::model) == ToolVerdict::ask &&
                    verdict("pay", ToolOrigin::realtime) == ToolVerdict::ask &&
                    verdict("remember_fact", ToolOrigin::model) == ToolVerdict::allow,
                "act runs, confirm asks") && ok;
    ok = expect(verdict("alarm", ToolOrigin::model) == ToolVerdict::deny &&
                    verdict("alarm", ToolOrigin::rule) == ToolVerdict::allow &&
                    verdict("clip", ToolOrigin::rule) == ToolVerdict::allow,
                "user_only tools run for rules only; rules skip the yes") && ok;
    ok = expect(verdict("write_calendar", ToolOrigin::model) == ToolVerdict::deny &&
                    verdict("diagnose", ToolOrigin::rule) == ToolVerdict::deny &&
                    verdict("made_up", ToolOrigin::model) == ToolVerdict::deny,
                "handoffs, refusals and unlisted names are denied") && ok;
    ok = expect(policy.set_confirm("clip", false) && verdict("clip", ToolOrigin::model) == ToolVerdict::allow &&
                    policy.set_confirm("clock", true) && verdict("clock", ToolOrigin::model) == ToolVerdict::ask,
                "a setting moves a local tool between act and confirm") && ok;
    ok = expect(!policy.set_confirm("pay", false) && verdict("pay", ToolOrigin::model) == ToolVerdict::ask &&
                    !policy.set_confirm("write_calendar", false),
                "an outward tool always asks; a handoff cannot become a tool") && ok;
    return ok;
}

int main() {
    bool ok = test_fixed_text_bounds();
    ok = test_archive_opt_in_policy() && ok;
    ok = test_reply_tools_and_remote_routing() && ok;
    ok = test_task_stack_snapshot_and_resume() && ok;
    ok = test_task_restart_and_erase() && ok;
    ok = test_task_sync_scope() && ok;
    ok = test_core_restores_persisted_task() && ok;
    ok = test_ambiguous_route_requests_clarification() && ok;
    ok = test_sensor_rules_without_inference() && ok;
    ok = test_archive_and_hysteresis_compression() && ok;
    ok = test_fixed_queue_capacity() && ok;
    ok = test_realtime_session_contract() && ok;
    ok = test_realtime_discontinuity_and_failure() && ok;
    ok = test_realtime_bridge_turns_and_memory() && ok;
    ok = test_realtime_bridge_overflow_and_publisher() && ok;
    ok = test_concurrent_turns_run_in_parallel() && ok;
    ok = test_concurrent_tasks_are_isolated() && ok;
    ok = test_task_stack_reactivation_keeps_all_active() && ok;
    ok = test_backends_host_multiple_requests() && ok;
    ok = test_wait_timeout_cancels_backend() && ok;
    ok = test_cancel_turn_releases_backend() && ok;
    ok = test_realtime_bridge_wait_timeouts() && ok;
    ok = test_realtime_bridge_reset_releases_backends() && ok;
    ok = test_realtime_bridge_tool_failure_answers_the_call() && ok;
    ok = test_tool_results_loop_back_to_the_model() && ok;
    ok = test_tool_step_limit() && ok;
    ok = test_tool_failures_reach_the_model() && ok;
    ok = test_tool_policy_deny_and_allow() && ok;
    ok = test_tool_approval() && ok;
    ok = test_realtime_bridge_tool_policy() && ok;
    ok = test_tool_catalog() && ok;
    ok = test_capabilities() && ok;
    ok = test_memory_tools() && ok;
    ok = test_fact_invalidation() && ok;
    ok = test_chained_compressor() && ok;
    ok = test_realtime_interruption_keeps_heard_text() && ok;
    ok = test_keyword_tool_selector() && ok;
    ok = test_tool_selection_in_core() && ok;
    ok = test_tracer() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "All core tests passed\n";
    return 0;
}
