#pragma once

#include "agent/platform.hpp"

#include <array>
#include <cstddef>

namespace agent {

// Runs context compressors in order, cheapest first, and returns the first
// result that fits the request's target_tokens (as counted by the same
// ITokenCounter the core uses). A stage that fails or misses the target
// hands over to the next one; every stage gets the original request, so a
// later (e.g. LLM) stage is never limited by an earlier stage's lossy output.
// The last stage's result is returned even when it misses the target; the
// core then reports the miss as usual.
//
// After the pipeline condenser of OpenHands: deterministic truncation or
// extraction often suffices and avoids a model call.
//
// Holds up to kMaxConcurrentRequests requests at once, matching
// AgentCore::kMaxConcurrentTurns, so concurrent turns can compress in
// parallel. One stage instance may be asked to run several requests at once;
// a stage that supports only one should refuse the second submit, and the
// chain reports that request as failed (the core then retries/fails that
// turn) without disturbing the others. Stages must outlive the chain.
class ChainedCompressor final : public IContextCompressor {
public:
    static constexpr std::size_t kMaxStages = 3;
    static constexpr std::size_t kMaxConcurrentRequests = 4;

    explicit ChainedCompressor(ITokenCounter& counter) noexcept : counter_(counter) {}

    // Append a stage; false when kMaxStages are already set.
    bool add_stage(IContextCompressor& stage) noexcept;

    bool submit(const ContextCompressionRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, ContextCompressionResult& result) noexcept override;
    void cancel(RequestId id) noexcept override;

    // Index of the stage that produced the last ready result (diagnostics).
    std::size_t last_stage() const noexcept { return last_stage_; }

private:
    struct Slot {
        bool active = false;
        RequestId id = 0;
        ContextCompressionRequest request;
        std::size_t stage = 0;
        RequestId inner_id = 0;
    };

    Slot* find(RequestId id) noexcept;
    bool start_stage(Slot& slot, std::size_t stage) noexcept;
    bool fits(const ContextCompressionRequest& request,
              const ContextCompressionResult& result, bool& ok) noexcept;

    ITokenCounter& counter_;
    std::array<IContextCompressor*, kMaxStages> stages_{};
    std::size_t stage_count_ = 0;

    std::array<Slot, kMaxConcurrentRequests> slots_{};
    RequestId next_id_ = 0;
    std::size_t last_stage_ = 0;
};

}  // namespace agent
