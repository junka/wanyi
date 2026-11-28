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
// One request in flight at a time, like AgentCore. Stages must outlive it.
class ChainedCompressor final : public IContextCompressor {
public:
    static constexpr std::size_t kMaxStages = 3;

    explicit ChainedCompressor(ITokenCounter& counter) noexcept : counter_(counter) {}

    // Append a stage; false when kMaxStages are already set.
    bool add_stage(IContextCompressor& stage) noexcept;

    bool submit(const ContextCompressionRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, ContextCompressionResult& result) noexcept override;
    void cancel(RequestId id) noexcept override;

    // Index of the stage that produced the last ready result (diagnostics).
    std::size_t last_stage() const noexcept { return last_stage_; }

private:
    bool start_stage(std::size_t stage) noexcept;
    bool fits(const ContextCompressionResult& result, bool& ok) noexcept;

    ITokenCounter& counter_;
    std::array<IContextCompressor*, kMaxStages> stages_{};
    std::size_t stage_count_ = 0;

    ContextCompressionRequest request_;
    bool active_ = false;
    RequestId id_ = 0;
    std::size_t stage_ = 0;
    RequestId inner_id_ = 0;
    std::size_t last_stage_ = 0;
};

}  // namespace agent
