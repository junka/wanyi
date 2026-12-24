#pragma once

// Idle "sleep" consolidation for the host agent: the core's IMemoryCurator
// hook runs it when the agent has been idle (ConsolidationPolicy
// idle_delay_ms), and the host agent can also invoke the same pass on /sleep.
//
// What a pass does (bounded, deterministic):
//   - folds idle notes into the Warm pool (MemoryFile::fold, idle days);
//   - merges near-duplicate active entries (MemoryFile::consolidate_duplicates,
//     keeping the most recent, superseding the rest into Archive);
//   - builds a compact "About the user" profile from the always-recalled view
//     (Core + Insights + the Notes that fit) and returns it as the
//     MemoryConsolidationResult written back through replace_user_facts().
//
// Context-side consolidation is the core's own: SessionPolicy::compact_after_turns
// and the token-budget compressor fold long task history during a turn's
// pre-inference step; this class handles the long-term memory file between
// turns. The model-driven semantic merge can replace the deterministic merge
// later behind the same IMemoryCurator interface.

#include "agent/platform.hpp"
#include "memory_file.hpp"

#include <string>

namespace agent::host {

class MemorySleepCurator final : public agent::IMemoryCurator {
public:
    explicit MemorySleepCurator(std::string memory_path,
                                std::string today = {}) noexcept
        : memory_path_(std::move(memory_path)), today_(std::move(today)) {}

    // Runs the pass synchronously (the file is on local disk; the async
    // submit/poll contract is satisfied by completing on the first poll).
    void consolidate_now() noexcept;

    bool submit(const agent::MemoryConsolidationRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, agent::MemoryConsolidationResult& result) noexcept override;
    void cancel(RequestId id) noexcept override;

    const std::string& last_report() const noexcept { return last_report_; }

private:
    std::string memory_path_;
    std::string today_;
    RequestId next_id_ = 0;
    RequestId active_id_ = 0;
    bool pending_ = false;
    MemoryConsolidationResult pending_result_;
    std::string last_report_;
};

}  // namespace agent::host
