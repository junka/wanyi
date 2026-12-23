#include "agent/compressor_chain.hpp"

namespace agent {

bool ChainedCompressor::add_stage(IContextCompressor& stage) noexcept {
    if (stage_count_ == stages_.size()) {
        return false;
    }
    stages_[stage_count_++] = &stage;
    return true;
}

ChainedCompressor::Slot* ChainedCompressor::find(RequestId id) noexcept {
    if (id == 0) {
        return nullptr;
    }
    for (Slot& slot : slots_) {
        if (slot.active && slot.id == id) {
            return &slot;
        }
    }
    return nullptr;
}

bool ChainedCompressor::start_stage(Slot& slot, std::size_t stage) noexcept {
    for (; stage < stage_count_; ++stage) {
        if (stages_[stage]->submit(slot.request, slot.inner_id)) {
            slot.stage = stage;
            return true;
        }
    }
    return false;
}

bool ChainedCompressor::submit(const ContextCompressionRequest& request,
                               RequestId& id) noexcept {
    if (stage_count_ == 0) {
        return false;
    }
    Slot* free_slot = nullptr;
    for (Slot& slot : slots_) {
        if (!slot.active) {
            free_slot = &slot;
            break;
        }
    }
    if (free_slot == nullptr) {
        return false;
    }
    *free_slot = Slot{};
    free_slot->request = request;
    if (!start_stage(*free_slot, 0)) {
        *free_slot = Slot{};
        return false;
    }
    next_id_ = next_id_ == 0xFFFFFFFFU ? 1 : next_id_ + 1;
    free_slot->id = next_id_;
    free_slot->active = true;
    id = free_slot->id;
    return true;
}

bool ChainedCompressor::fits(const ContextCompressionRequest& request,
                             const ContextCompressionResult& result,
                             bool& ok) noexcept {
    MemoryContext memory = request.memory;
    memory.summary = result.summary;
    memory.recent = result.recent;
    std::uint32_t tokens = 0;
    ok = counter_.count(request.task, request.event, memory, tokens);
    return ok && tokens <= request.target_tokens;
}

PollStatus ChainedCompressor::poll(RequestId id, ContextCompressionResult& result) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    ContextCompressionResult candidate;
    const PollStatus status = stages_[slot->stage]->poll(slot->inner_id, candidate);
    if (status == PollStatus::pending) {
        return PollStatus::pending;
    }
    const bool last = slot->stage + 1 == stage_count_;
    if (status == PollStatus::ready) {
        bool counted = false;
        if (fits(slot->request, candidate, counted) || last) {
            last_stage_ = slot->stage;
            *slot = Slot{};
            result = candidate;
            return PollStatus::ready;
        }
    }
    // Failed or over target: hand the original request to the next stage.
    if (!last && start_stage(*slot, slot->stage + 1)) {
        return PollStatus::pending;
    }
    *slot = Slot{};
    return PollStatus::failed;
}

void ChainedCompressor::cancel(RequestId id) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) {
        return;
    }
    stages_[slot->stage]->cancel(slot->inner_id);
    *slot = Slot{};
}

}  // namespace agent
