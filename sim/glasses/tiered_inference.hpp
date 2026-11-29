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

#include <array>
#include <functional>
#include <map>
#include <string>

namespace agent::glasses {

class TieredInferenceEngine final : public IInferenceEngine {
public:
    using Clock = std::function<SimTime()>;
    using Available = std::function<bool()>;
    using HintLookup = std::function<Escalation(std::uint32_t event_id)>;
    using RouteNote = std::function<void(std::uint32_t event_id, Escalation tier)>;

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
    void set_hint_lookup(HintLookup lookup) { hints_ = std::move(lookup); }
    void set_route_note(RouteNote note) { note_ = std::move(note); }

    bool submit(const InferenceRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override;
    void cancel(RequestId id) noexcept override;

    // Which tier answered the given event (automatic when unknown).
    Escalation tier_of(std::uint32_t event_id) const;
    std::uint32_t count(Escalation tier) const { return counts_[static_cast<int>(tier)]; }
    bool local_busy() const;

private:
    enum class Kind : std::uint8_t { local, delegated, offline };
    struct Slot {
        bool active = false;
        RequestId id = 0;
        Kind kind = Kind::local;
        IInferenceEngine* engine = nullptr;
        RequestId inner = 0;
        SimTime ready_at = 0;
        InferenceRequest request;
    };

    Slot* free_slot() noexcept;
    Slot* find(RequestId id) noexcept;
    IInferenceEngine* engine_for(Escalation tier) const;
    bool available(Escalation tier) const;
    void note(std::uint32_t event_id, Escalation tier);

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
    std::map<std::uint32_t, Escalation> tiers_;  // event id -> tier (bounded below)
    std::array<std::uint32_t, 4> counts_{};
};

}  // namespace agent::glasses
