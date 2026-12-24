#include "sleep_consolidator.hpp"

#include <ctime>

namespace agent::host {
namespace {

std::string today_string() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    char text[16];
    std::strftime(text, sizeof(text), "%Y-%m-%d", &local);
    return text;
}

}  // namespace

void MemorySleepCurator::consolidate_now() noexcept {
    MemoryFile file(memory_path_);
    file.load();
    // Digest the bounded recall view BEFORE the pass moves idle notes out of
    // Notes: that is the picture the model was working with, and it is the
    // "consolidated profile" the curator reports.
    bool truncated = false;
    const std::string view = file.recall_text(MemoryText{}.capacity(), truncated);
    const std::string today = today_.empty() ? today_string() : today_;
    const std::size_t folded = file.fold(today, kMemoryFoldIdleDays);
    const std::size_t merged = file.consolidate_duplicates();
    if (folded > 0 || merged > 0) file.save();
    // The memory.md file stays the source of truth, and the core's
    // replace_user_facts write-back is deliberately left untouched (changed =
    // false) so the SQLite store does not get a flattened copy of the file.
    MemoryConsolidationResult result;
    result.user_facts.assign(view.c_str(), view.size());
    result.changed = false;
    pending_result_ = result;
    last_report_ = "folded " + std::to_string(folded) + ", merged " + std::to_string(merged) +
                   ", profile " + std::to_string(view.size()) + "B" +
                   (truncated ? " (truncated)" : "");
}

bool MemorySleepCurator::submit(const MemoryConsolidationRequest&, RequestId& id) noexcept {
    consolidate_now();
    next_id_ = next_id_ == UINT32_MAX ? 1 : next_id_ + 1;
    active_id_ = next_id_;
    pending_ = true;
    id = active_id_;
    return true;
}

PollStatus MemorySleepCurator::poll(RequestId id, MemoryConsolidationResult& result) noexcept {
    if (!pending_ || id != active_id_) return PollStatus::failed;
    pending_ = false;
    result = pending_result_;
    return PollStatus::ready;
}

void MemorySleepCurator::cancel(RequestId id) noexcept {
    if (id == active_id_) pending_ = false;
}

}  // namespace agent::host
