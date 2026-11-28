#include "agent/compressor_chain.hpp"

namespace agent {

bool ChainedCompressor::add_stage(IContextCompressor& stage) noexcept {
    if (stage_count_ == stages_.size()) {
        return false;
    }
    stages_[stage_count_++] = &stage;
    return true;
}

bool ChainedCompressor::start_stage(std::size_t stage) noexcept {
    for (; stage < stage_count_; ++stage) {
        if (stages_[stage]->submit(request_, inner_id_)) {
            stage_ = stage;
            return true;
        }
    }
    return false;
}

bool ChainedCompressor::submit(const ContextCompressionRequest& request,
                               RequestId& id) noexcept {
    if (active_ || stage_count_ == 0) {
        return false;
    }
    request_ = request;
    if (!start_stage(0)) {
        return false;
    }
    id_ = id_ == 0xFFFFFFFFU ? 1 : id_ + 1;
    active_ = true;
    id = id_;
    return true;
}

bool ChainedCompressor::fits(const ContextCompressionResult& result, bool& ok) noexcept {
    MemoryContext memory = request_.memory;
    memory.summary = result.summary;
    memory.recent = result.recent;
    std::uint32_t tokens = 0;
    ok = counter_.count(request_.task, request_.event, memory, tokens);
    return ok && tokens <= request_.target_tokens;
}

PollStatus ChainedCompressor::poll(RequestId id, ContextCompressionResult& result) noexcept {
    if (!active_ || id != id_) {
        return PollStatus::failed;
    }
    ContextCompressionResult candidate;
    const PollStatus status = stages_[stage_]->poll(inner_id_, candidate);
    if (status == PollStatus::pending) {
        return PollStatus::pending;
    }
    const bool last = stage_ + 1 == stage_count_;
    if (status == PollStatus::ready) {
        bool counted = false;
        if (fits(candidate, counted) || last) {
            active_ = false;
            last_stage_ = stage_;
            result = candidate;
            return PollStatus::ready;
        }
    }
    // Failed or over target: hand the original request to the next stage.
    if (!last && start_stage(stage_ + 1)) {
        return PollStatus::pending;
    }
    active_ = false;
    return PollStatus::failed;
}

void ChainedCompressor::cancel(RequestId id) noexcept {
    if (active_ && id == id_) {
        stages_[stage_]->cancel(inner_id_);
        active_ = false;
    }
}

}  // namespace agent
