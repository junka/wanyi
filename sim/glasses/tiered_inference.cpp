#include "tiered_inference.hpp"

namespace agent::glasses {

TieredInferenceEngine::Slot* TieredInferenceEngine::free_slot() noexcept {
    for (Slot& slot : slots_) {
        if (!slot.active) {
            return &slot;
        }
    }
    return nullptr;
}

TieredInferenceEngine::Slot* TieredInferenceEngine::find(RequestId id) noexcept {
    for (Slot& slot : slots_) {
        if (slot.active && slot.id == id) {
            return &slot;
        }
    }
    return nullptr;
}

IInferenceEngine* TieredInferenceEngine::engine_for(Escalation tier) const {
    return tier == Escalation::phone ? phone_ : tier == Escalation::cloud ? cloud_ : nullptr;
}

bool TieredInferenceEngine::available(Escalation tier) const {
    if (tier == Escalation::phone) {
        return phone_ != nullptr && (!phone_available_ || phone_available_());
    }
    if (tier == Escalation::cloud) {
        return cloud_ != nullptr && (!cloud_available_ || cloud_available_());
    }
    return true;
}

void TieredInferenceEngine::note(std::uint32_t event_id, Escalation tier) {
    tiers_[event_id] = tier;
    while (tiers_.size() > 64) {
        tiers_.erase(tiers_.begin());
    }
    ++counts_[static_cast<int>(tier)];
    if (note_) {
        note_(event_id, tier);
    }
}

Escalation TieredInferenceEngine::tier_of(std::uint32_t event_id) const {
    auto it = tiers_.find(event_id);
    return it == tiers_.end() ? Escalation::automatic : it->second;
}

bool TieredInferenceEngine::local_busy() const {
    for (const Slot& slot : slots_) {
        if (slot.active && slot.kind == Kind::local) {
            return true;
        }
    }
    return false;
}

bool TieredInferenceEngine::submit(const InferenceRequest& request, RequestId& id) noexcept {
    Slot* slot = free_slot();
    if (slot == nullptr) {
        return false;
    }
    *slot = Slot{};
    slot->request = request;
    const std::uint32_t event_id = request.event.id;
    const Escalation hint = hints_ ? hints_(event_id) : Escalation::automatic;

    Escalation tier = Escalation::automatic;
    if (request.steps.count > 0) {
        // Tool steps continue on the tier that made the call.
        tier = tier_of(event_id);
    } else if (hint == Escalation::local ||
               (hint == Escalation::automatic && local_.can_answer(request))) {
        tier = Escalation::local;
    } else {
        Escalation order[2] = {Escalation::phone, Escalation::cloud};
        if (hint == Escalation::cloud || (hint == Escalation::automatic && !prefer_phone_)) {
            order[0] = Escalation::cloud;
            order[1] = Escalation::phone;
        }
        for (Escalation candidate : order) {
            if (available(candidate)) {
                tier = candidate;
                break;
            }
        }
        // Pinned to a remote tier that is away: the medium model is better
        // than nothing when it can answer at all.
        if (tier == Escalation::automatic && hint != Escalation::automatic &&
            local_.can_answer(request)) {
            tier = Escalation::local;
        }
    }

    if (tier == Escalation::phone || tier == Escalation::cloud) {
        IInferenceEngine* engine = engine_for(tier);
        if (engine == nullptr || !engine->submit(request, slot->inner)) {
            tier = Escalation::automatic;
        } else {
            slot->kind = Kind::delegated;
            slot->engine = engine;
        }
    }
    if (tier == Escalation::local) {
        slot->kind = Kind::local;
        slot->ready_at = clock_() + local_.latency_ms();
    } else if (tier == Escalation::automatic) {
        slot->kind = Kind::offline;
    }
    if (request.steps.count == 0) {
        note(event_id, tier);
    }
    next_id_ = next_id_ == UINT32_MAX ? 1 : next_id_ + 1;
    slot->id = next_id_;
    slot->active = true;
    id = slot->id;
    return true;
}

PollStatus TieredInferenceEngine::poll(RequestId id, AgentDecision& decision) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    switch (slot->kind) {
        case Kind::local:
            if (clock_() < slot->ready_at) {
                return PollStatus::pending;
            }
            decision = local_.answer(slot->request);
            break;
        case Kind::offline:
            decision = AgentDecision{};
            decision.kind = DecisionKind::reply;
            decision.text.assign("这个问题需要手机或网络，眼镜现在都连不上");
            break;
        case Kind::delegated: {
            const PollStatus status = slot->engine->poll(slot->inner, decision);
            if (status == PollStatus::pending) {
                return status;
            }
            *slot = Slot{};
            return status;
        }
    }
    *slot = Slot{};
    return PollStatus::ready;
}

void TieredInferenceEngine::cancel(RequestId id) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) {
        return;
    }
    if (slot->kind == Kind::delegated) {
        slot->engine->cancel(slot->inner);
    }
    *slot = Slot{};
}

}  // namespace agent::glasses
