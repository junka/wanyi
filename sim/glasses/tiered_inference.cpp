#include "tiered_inference.hpp"

#include "vision_policy.hpp"

#include <algorithm>

namespace agent::glasses {

const char* tier_reason_name(TierReason reason) noexcept {
    switch (reason) {
        case TierReason::unknown: return "unknown";
        case TierReason::continuation: return "continuation";
        case TierReason::local_pinned: return "local_pinned";
        case TierReason::local_available: return "local_available";
        case TierReason::policy_remote_only: return "policy_remote_only";
        case TierReason::local_declined: return "local_declined";
        case TierReason::phone_pinned: return "phone_pinned";
        case TierReason::cloud_pinned: return "cloud_pinned";
        case TierReason::pinned_absent_local: return "pinned_absent_local";
        case TierReason::no_backend: return "no_backend";
        case TierReason::submit_failed: return "submit_failed";
    }
    return "?";
}

std::string tier_decision_text(const TierDecision& decision) {
    std::string text = "策略 ";
    text += vision_tier_name(decision.policy);
    text += "（";
    text += vlm_task_name(decision.task);
    text += "）：";
    text += tier_reason_name(decision.reason);
    if (decision.fallback) {
        text += "，首选不可达";
    }
    if (decision.local_engine) {
        text += "，真实模型";
    }
    return text;
}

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

void TieredInferenceEngine::note(std::uint32_t event_id, const TierDecision& decision, bool counted) {
    tiers_[event_id] = decision;
    while (tiers_.size() > 64) {
        tiers_.erase(tiers_.begin());
    }
    if (counted) {
        ++counts_[static_cast<int>(decision.tier)];
    }
    if (note_) {
        note_(event_id, decision);
    }
}

Escalation TieredInferenceEngine::tier_of(std::uint32_t event_id) const {
    auto it = tiers_.find(event_id);
    return it == tiers_.end() ? Escalation::automatic : it->second.tier;
}

TierDecision TieredInferenceEngine::tier_decision(std::uint32_t event_id) const {
    auto it = tiers_.find(event_id);
    return it == tiers_.end() ? TierDecision{} : it->second;
}

std::uint32_t estimate_tokens(const char* text) noexcept {
    std::uint32_t cjk = 0;
    std::uint32_t other = 0;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p != 0;) {
        if (*p >= 0xE0) {  // 3- or 4-byte sequence: CJK and symbols
            ++cjk;
            p += *p >= 0xF0 ? 4 : 3;
        } else if (*p >= 0xC0) {
            other += 2;
            p += 2;
        } else {
            ++other;
            ++p;
        }
    }
    return cjk + (other + 3) / 4;
}

bool TieredInferenceEngine::waiting_on_host() const {
    for (const Slot& slot : slots_) {
        if (!slot.active) continue;
        if (slot.kind == Kind::local_engine && !slot.have_result) return true;
        // A delegated request runs on the phone link or over HTTP, outside the
        // virtual clock; a fast replay holds time until it answers, so the run
        // does not finish with the reply still in flight.
        if (slot.kind == Kind::delegated) return true;
    }
    return false;
}

bool TieredInferenceEngine::local_busy() const {
    for (const Slot& slot : slots_) {
        if (slot.active && (slot.kind == Kind::local || slot.kind == Kind::local_engine)) {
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

    // The small model's capacity is the policy table (vision_policy.hpp):
    // remote_only tasks never go local, even when the caller pinned local.
    const VlmPlan plan = plan_vlm(request.event.text.c_str());
    const VisionTier capacity = vision_tier(plan, request);
    const bool local_capable =
        local_engine_ != nullptr ? !local_.declines(request) : local_.can_answer(request);
    TierDecision decision;
    decision.task = plan.task;
    decision.policy = capacity;
    Escalation tier = Escalation::automatic;
    TierReason reason = TierReason::unknown;
    Escalation preferred = Escalation::automatic;
    bool fallback = false;
    if (request.steps.count > 0) {
        // Tool steps continue on the tier that made the call.
        tier = tier_of(event_id);
        reason = TierReason::continuation;
    } else if (capacity != VisionTier::remote_only &&
               (hint == Escalation::local || (hint == Escalation::automatic && local_capable))) {
        tier = Escalation::local;
        reason = hint == Escalation::local ? TierReason::local_pinned : TierReason::local_available;
    } else {
        Escalation order[2] = {Escalation::phone, Escalation::cloud};
        if (hint == Escalation::cloud || (hint == Escalation::automatic && !prefer_phone_)) {
            order[0] = Escalation::cloud;
            order[1] = Escalation::phone;
        }
        preferred = order[0];
        for (Escalation candidate : order) {
            if (available(candidate)) {
                tier = candidate;
                break;
            }
        }
        if (tier == Escalation::automatic) {
            // Pinned to a remote tier that is away: the medium model is better
            // than nothing when it can answer at all.
            fallback = hint != Escalation::automatic;
            if (hint != Escalation::automatic && capacity != VisionTier::remote_only &&
                local_capable) {
                tier = Escalation::local;
                reason = TierReason::pinned_absent_local;
            } else {
                // No remote tier is reachable and the small one did not take
                // it: the final tier is the offline reply (policy and task stay
                // in the decision for the log).
                reason = TierReason::no_backend;
            }
        } else if (hint == Escalation::local) {
            // Pinned local, refused by the vision policy: a remote tier stands in.
            reason = TierReason::policy_remote_only;
            fallback = true;
        } else if (hint == Escalation::phone) {
            reason = TierReason::phone_pinned;
            fallback = tier != Escalation::phone;
        } else if (hint == Escalation::cloud) {
            reason = TierReason::cloud_pinned;
            fallback = tier != Escalation::cloud;
        } else {
            // Automatic: why the small model was passed over, and `preferred`
            // says which remote tier came first.
            reason = capacity == VisionTier::remote_only ? TierReason::policy_remote_only
                                                         : TierReason::local_declined;
            fallback = tier != order[0];
        }
    }

    if (tier == Escalation::phone || tier == Escalation::cloud) {
        IInferenceEngine* engine = engine_for(tier);
        InferenceRequest delegated = request;
        if (device_context_) {
            const std::string context = device_context_(event_id);
            delegated.device_context.assign(context.c_str(), std::min(context.size(), delegated.device_context.capacity()));
        }
        if (image_info_) {
            delegated.image = image_info_(event_id);
        }
        bool submitted = engine != nullptr && engine->submit(delegated, slot->inner);
        if (!submitted) {
            // The chosen remote side refused the request (for example a frame
            // over the link budget, or its slots are busy): the other remote
            // side is the fallback before giving up with the offline reply.
            const Escalation other =
                tier == Escalation::phone ? Escalation::cloud : Escalation::phone;
            IInferenceEngine* alternate = available(other) ? engine_for(other) : nullptr;
            if (alternate != nullptr && alternate->submit(delegated, slot->inner)) {
                tier = other;
                engine = alternate;
                fallback = true;
                submitted = true;
            }
        }
        if (!submitted) {
            tier = Escalation::automatic;
            reason = TierReason::submit_failed;
            fallback = true;
        } else {
            slot->kind = Kind::delegated;
            slot->engine = engine;
        }
    }
    if (tier == Escalation::local) {
        slot->kind = Kind::local;
        slot->ready_at = clock_() + local_.latency_ms();
        slot->started = clock_();
        // The task and frames first: the host model's image lookup asks for
        // the same frames while it builds the request.
        std::vector<std::uint32_t> frames;
        if (local_engine_ != nullptr && vlm_frames_) frames = vlm_frames_(event_id, plan.task);
        if (local_engine_ != nullptr && local_engine_->submit(request, slot->inner)) {
            slot->kind = Kind::local_engine;
            slot->engine = local_engine_;
            ++health_.requests;
            // The target's caches change in submission order, as on the SoC.
            slot->cost = vlm_.admit(plan, frames);
            if (cost_note_) cost_note_(event_id, slot->cost);
        } else if (local_engine_ != nullptr) {
            // The engine refused the request: the simulated model answers.
            ++health_.requests;
            ++health_.failed;
            ++health_.fell_back;
        }
    } else if (tier == Escalation::automatic) {
        slot->kind = Kind::offline;
        if (reason == TierReason::unknown) reason = TierReason::no_backend;
    }
    decision.tier = tier;
    decision.reason = reason;
    decision.preferred = preferred;
    decision.fallback = fallback;
    decision.local_engine = slot->kind == Kind::local_engine;
    // A continuation updates the trace (why the tier stayed) but is not a
    // new answer: the tier counts only the first request of the turn.
    note(event_id, decision, request.steps.count == 0);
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
        case Kind::local_engine: {
            if (!slot->have_result) {
                AgentDecision decision_out;
                const PollStatus status = slot->engine->poll(slot->inner, decision_out);
                if (status == PollStatus::pending) {
                    return status;
                }
                slot->have_result = true;
                if (status == PollStatus::ready) {
                    slot->result = decision_out;
                } else {
                    // The host model failed: the simulated answer stands in,
                    // and the failure is counted so the run can report it.
                    // Nothing extra is shown: the wearer sees a normal reply,
                    // which is exactly why the count has to be readable later.
                    local_error_ = "local model failed";
                    ++health_.failed;
                    ++health_.fell_back;
                    slot->result = local_.answer(slot->request);
                }
                // Target timing: first token, then the reply's tokens.
                const std::uint32_t tokens = estimate_tokens(slot->result.text.c_str());
                const SimTime busy = slot->cost.ttft_ms +
                    static_cast<SimTime>(1000.0 * tokens / timing_.target.decode_tokens_per_s);
                slot->ready_at = slot->started + busy;
                npu_ms_ += busy;
                cpu_ms_ += timing_.cpu_ms_fixed +
                           static_cast<SimTime>(timing_.cpu_ms_per_token * (tokens + 1));
            }
            if (clock_() < slot->ready_at) {
                return PollStatus::pending;
            }
            decision = slot->result;
            break;
        }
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
    if (slot->kind == Kind::delegated || slot->kind == Kind::local_engine) {
        slot->engine->cancel(slot->inner);
    }
    *slot = Slot{};
}

}  // namespace agent::glasses
