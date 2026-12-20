#pragma once

// The SoC's IInferenceEngine: picks, per request, which tier answers.
//
//   1. the SoC's own medium model (ILocalLlm) when it can and is allowed,
//   2. otherwise the phone's agent (over the link) or a cloud model called
//      directly, in the order the policy prefers, whichever is reachable,
//   3. otherwise a visible "offline" reply.
//
// A turn with tool steps stays on the tier that started it (tool-call
// continuations belong to one backend). Apps can pin a request to a tier
// with an Escalation hint, looked up by event id.

#include "agent/platform.hpp"
#include "models.hpp"
#include "vision_policy.hpp"
#include "vlm_prompts.hpp"

#include <array>
#include <functional>
#include <map>
#include <string>

namespace agent::glasses {

// Why a tier answered an event (the decision trace: log line, tests, eval).
enum class TierReason : std::uint8_t {
    unknown,
    continuation,         // tool steps continue on the tier that started the turn
    local_pinned,         // the app pinned local (and the policy allows it)
    local_available,      // automatic: the policy allows local and the model can take it
    policy_remote_only,   // the vision policy forbids the small model
    local_declined,       // the local model cannot answer; a remote tier takes it
    phone_pinned,         // the app pinned the phone
    cloud_pinned,         // the app pinned the cloud
    pinned_absent_local,  // the pinned remote tier is away; the local model stands in
    no_backend,           // nothing reachable: offline reply
    submit_failed,        // the chosen backend refused submission: offline reply
};

const char* tier_reason_name(TierReason reason) noexcept;

// One event's routing decision, kept for the route log and the report.
struct TierDecision {
    Escalation tier = Escalation::automatic;  // who answered (automatic: offline)
    TierReason reason = TierReason::unknown;
    VlmTask task = VlmTask::ask;
    VisionTier policy = VisionTier::local_first;
    Escalation preferred = Escalation::automatic;  // first remote candidate tried
    bool fallback = false;    // the preferred/pinned tier was unavailable
    bool local_engine = false;  // the real local model (not SimLocalLlm) answered
};

// A short description for the route log:
// "策略 local_first（ask）：local_available，真实模型".
std::string tier_decision_text(const TierDecision& decision);

// The SoC's own model as it runs on the target NPU: the answer comes from a
// real model on the host (llama.cpp serving the same weights), the timing
// from the target's figures and caches (vlm_prompts.hpp, docs/soc-prompts.md):
// the first token after setup + ViT for frames not cached + prefill of the
// prompt tokens not cached, then decode_tokens_per_s. CPU time covers what
// stays on the CPU (tokenizer, sampling, scheduling): cpu_ms_per_token plus
// cpu_ms_fixed per request.
struct LocalModelTiming {
    VlmTargetTiming target;
    double cpu_ms_per_token = 0.5;
    SimTime cpu_ms_fixed = 3;
};

class TieredInferenceEngine final : public IInferenceEngine {
public:
    using Clock = std::function<SimTime()>;
    using Available = std::function<bool()>;
    using HintLookup = std::function<Escalation(std::uint32_t event_id)>;
    using RouteNote = std::function<void(std::uint32_t event_id, const TierDecision& decision)>;
    // The frames (sequence numbers, oldest first) a local request shows the
    // model for its task; the same frames the host model is sent.
    using VlmFrames = std::function<std::vector<std::uint32_t>(std::uint32_t event_id, VlmTask task)>;
    using CostNote = std::function<void(std::uint32_t event_id, const VlmCost& cost)>;
    // What the glasses know about the moment, for requests they delegate
    // (InferenceRequest::device_context: scene, motion, ambient sound).
    using DeviceContext = std::function<std::string(std::uint32_t event_id)>;
    // Metadata of the frame attached to a delegated request, if any (the
    // bytes stay with the platform; RequestImage carries only the shape).
    using ImageInfo = std::function<RequestImage(std::uint32_t event_id)>;

    TieredInferenceEngine(ILocalLlm& local, Clock clock) : local_(local), clock_(std::move(clock)) {}

    void set_phone(IInferenceEngine* engine, Available available) {
        phone_ = engine;
        phone_available_ = std::move(available);
    }
    void set_cloud(IInferenceEngine* engine, Available available) {
        cloud_ = engine;
        cloud_available_ = std::move(available);
    }
    // True: phone before cloud (the phone has the user's context and pays
    // for the model); false: cloud first (lower latency without the phone).
    void set_prefer_phone(bool prefer) { prefer_phone_ = prefer; }
    // The local engine's failures, and how many of them were covered by the
    // simulated answer. Not reported live: a degraded reply looks like any
    // other reply on the display, so the count is read after the run (report,
    // trace) instead of interrupting the wearer. failed == fell_back means
    // every local failure was hidden behind SimLocalLlm's answer.
    struct LocalHealth {
        std::uint32_t requests = 0;   // local-engine submits
        std::uint32_t failed = 0;     // submissions that failed or errored
        std::uint32_t fell_back = 0;  // failures answered by the simulated model
        bool degraded() const noexcept { return fell_back != 0; }
    };
    const LocalHealth& local_health() const noexcept { return health_; }
    void set_hint_lookup(HintLookup lookup) { hints_ = std::move(lookup); }
    // A real model for the local tier (async, e.g. an OpenAI-compatible
    // llama.cpp server); the simulated ILocalLlm still decides what is local.
    void set_local_engine(IInferenceEngine* engine, LocalModelTiming timing = {}) {
        local_engine_ = engine;
        timing_ = timing;
        vlm_ = VlmCacheModel(timing.target);
    }
    void set_vlm_frames(VlmFrames frames) { vlm_frames_ = std::move(frames); }
    void set_cost_note(CostNote note) { cost_note_ = std::move(note); }
    void set_device_context(DeviceContext context) { device_context_ = std::move(context); }
    void set_image_info(ImageInfo info) { image_info_ = std::move(info); }
    // Watch mode: the SoC encodes a frame into the ViT cache; NPU time counts.
    void watch_encode(std::uint32_t frame) { npu_ms_ += vlm_.encode(frame); }
    const VlmCacheModel& vlm_cache() const { return vlm_; }
    // A local request is waiting for the host model (the simulator holds its
    // virtual clock meanwhile, so host speed never shows in virtual time).
    bool waiting_on_host() const;
    // Virtual time the local model kept the NPU busy, and CPU time around it.
    SimTime npu_ms() const { return npu_ms_; }
    SimTime cpu_ms() const { return cpu_ms_; }
    const std::string& last_local_error() const { return local_error_; }
    void set_route_note(RouteNote note) { note_ = std::move(note); }

    bool submit(const InferenceRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override;
    void cancel(RequestId id) noexcept override;

    // Which tier answered the given event (automatic when unknown).
    Escalation tier_of(std::uint32_t event_id) const;
    // The full decision (tier + why) for an event; default when unknown.
    TierDecision tier_decision(std::uint32_t event_id) const;
    std::uint32_t count(Escalation tier) const { return counts_[static_cast<int>(tier)]; }
    bool local_busy() const;

private:
    enum class Kind : std::uint8_t { local, local_engine, delegated, offline };
    struct Slot {
        bool active = false;
        RequestId id = 0;
        Kind kind = Kind::local;
        IInferenceEngine* engine = nullptr;
        RequestId inner = 0;
        SimTime ready_at = 0;
        SimTime started = 0;
        bool have_result = false;
        AgentDecision result;
        InferenceRequest request;
        VlmCost cost;
    };

    Slot* free_slot() noexcept;
    Slot* find(RequestId id) noexcept;
    IInferenceEngine* engine_for(Escalation tier) const;
    bool available(Escalation tier) const;
    void note(std::uint32_t event_id, const TierDecision& decision, bool counted);

    ILocalLlm& local_;
    Clock clock_;
    IInferenceEngine* phone_ = nullptr;
    IInferenceEngine* cloud_ = nullptr;
    Available phone_available_;
    Available cloud_available_;
    bool prefer_phone_ = true;
    HintLookup hints_;
    RouteNote note_;
    std::array<Slot, 4> slots_{};
    RequestId next_id_ = 0;
    std::map<std::uint32_t, TierDecision> tiers_;  // event id -> decision (bounded below)
    std::array<std::uint32_t, 4> counts_{};
    IInferenceEngine* local_engine_ = nullptr;
    LocalModelTiming timing_;
    VlmCacheModel vlm_;
    VlmFrames vlm_frames_;
    CostNote cost_note_;
    DeviceContext device_context_;
    ImageInfo image_info_;
    SimTime npu_ms_ = 0;
    SimTime cpu_ms_ = 0;
    std::string local_error_;
    LocalHealth health_;
};

// Rough token count of a reply for the timing model: one per CJK character,
// one per four other bytes (Qwen-family tokenizers).
std::uint32_t estimate_tokens(const char* text) noexcept;

}  // namespace agent::glasses
