#pragma once

// Core long-term memory: a tiered, categorized, append-only fact store shared
// by every surface (docs/architecture.md "Long-term memory").
//
// The core owns the model and rules; a platform adapter implements only
// ILongTermMemoryIo (raw line storage). Tiers:
//   core      pinned facts, always recalled
//   insights  consolidated understanding, always recalled
//   notes     hot facts (soft cap 60; LRU overflow -> warm)
//   warm      semi-active pool (cap 120; LRU overflow -> archive)
//   archive   cold history (cap 200; overflow drops the oldest); search only
// plus a bounded category taxonomy (up to 4 slash-separated levels).
//
// Line format (immutable content + metadata + tags):
//   [YYYY-MM-DD HH:MM @place] {cat} fact [used N last YYYY-MM-DD]
//                             [superseded YYYY-MM-DD HH:MM]
// A fact is never rewritten: superseding tags the line and moves it to
// archive; recall_query() searches all tiers, marks hits used and promotes
// warm/archive hits back to notes; fold() and consolidate_duplicates() are
// the sleep-time maintenance passes; recall_text() is the per-turn bounded
// view (core, insights, notes grouped by category until the capacity).
//
// Fixed-capacity: arrays only, no dynamic containers; overflow fails
// explicitly (false / truncated flag).

#include "agent/platform.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace agent {

enum class MemoryTier : std::uint8_t { core, insights, notes, warm, archive };

constexpr std::size_t kLongTermCoreCapacity = 16;
constexpr std::size_t kLongTermInsightsCapacity = 16;
constexpr std::size_t kLongTermNotesCapacity = 60;
constexpr std::size_t kLongTermWarmCapacity = 120;
constexpr std::size_t kLongTermArchiveCapacity = 200;
constexpr std::size_t kLongTermCategoryCapacity = 64;
constexpr std::size_t kLongTermMaxLineBytes = 160;
constexpr std::size_t kLongTermMaxCategoryBytes = 24;
constexpr std::size_t kLongTermMaxCategoryDepth = 4;
constexpr std::size_t kLongTermFoldIdleDays = 14;
constexpr std::size_t kMemoryMaxLineBytes = kLongTermMaxLineBytes;
using MemoryCategory = FixedText<kLongTermMaxCategoryBytes * kLongTermMaxCategoryDepth +
                                 kLongTermMaxCategoryDepth + 1>;

class LongTermMemory final {
public:
    explicit LongTermMemory(ILongTermMemoryIo& io) noexcept : io_(io) {}

    // Reads the storage through the IO adapter (missing/empty is an empty
    // memory). Replaces the in-memory state; false on an IO error.
    bool load() noexcept;
    // Writes every section and the category list back through the adapter.
    bool save() noexcept;

    std::size_t count(MemoryTier tier) const noexcept;
    const MemoryLine& line(MemoryTier tier, std::size_t index) const noexcept;
    std::size_t category_count() const noexcept { return category_count_; }
    const MemoryCategory& category(std::size_t index) const noexcept;

    // Appends to notes. False when the text is empty, longer than
    // kLongTermMaxLineBytes, duplicates an active fact, or the category is
    // invalid. `duplicate` / `overflowed` report why it failed or folded.
    bool add(const char* text, std::size_t text_size, const char* meta, const char* category,
             bool& duplicate, bool& overflowed) noexcept;
    // Records a consolidated understanding in insights (deduped).
    bool insight(const char* text, std::size_t text_size, const char* meta, bool& duplicate,
                 bool& overflowed) noexcept;
    // Adds to core (front) if not already active anywhere.
    bool pin(const char* text, std::size_t text_size, const char* meta) noexcept;
    // Hard delete of the first active line matching `match` (exact fact text
    // or substring). Only for explicit user requests.
    bool remove(const MemoryLine& match, bool allow_core) noexcept;
    // Marks the first active line matching `match` as superseded at `at`:
    // content untouched, " [superseded <at>]" appended, moved to archive.
    bool supersede(const MemoryLine& match, const char* at, MemoryLine* retired = nullptr) noexcept;
    // Tier change only: moves a matching active line into archive.
    bool move_to_archive(const MemoryLine& match, bool& found) noexcept;
    // Moves notes not used for more than `idle_days` (by `today`, YYYY-MM-DD)
    // into warm. Returns how many moved.
    std::size_t fold(const char* today, std::size_t idle_days) noexcept;
    // Remembering: searches every tier, marks hits used and promotes
    // warm/archive hits back to notes. Output is newline-joined
    // "<tier>: <line>" (promoted: "<tier> (remembered): <line>").
    bool recall_query(const char* query, const char* today, std::size_t limit,
                      MemoryText& out) noexcept;
    // Search only, no promotion or usage change.
    bool search(const char* query, std::size_t limit, MemoryText& out) const noexcept;
    // Every matching entry in every tier, oldest first.
    bool history(const char* query, std::size_t limit, MemoryText& out) const noexcept;
    // Active entries whose category equals or is under `prefix`.
    bool list_category(const char* prefix, MemoryText& out) const noexcept;
    // Declares a category and its ancestors (registers new nodes).
    bool declare_category(const char* category) noexcept;
    // Re-files the first active matching entry under `category`.
    bool classify(const MemoryLine& match, const char* category) noexcept;
    // Renames a category node and everything under it; returns moved entries.
    std::size_t rename_category(const char* from, const char* to) noexcept;
    // Taxonomy tree with active entry counts, one node per line.
    bool category_tree(MemoryText& out) const noexcept;
    // Sleep pass: merges near-duplicate active entries (normalized text),
    // keeping the most recent and superseding the rest into archive.
    std::size_t consolidate_duplicates() noexcept;

    // Per-turn bounded view: core, insights, then notes grouped by category
    // (alphabetical), newest first within a category, until `capacity` bytes.
    // `truncated` is set when active entries did not fit.
    bool recall_text(std::size_t capacity, bool& truncated, MemoryText& out) const noexcept;
    // Human-readable view of one tier (or active core+insights+notes when
    // `tier` is passed through `top_view`).
    bool read_tier(MemoryTier tier, MemoryText& out) const noexcept;
    bool read_view(MemoryText& out) const noexcept;
    // "N core, N insights, ..." plus category count.
    bool summary(MemoryText& out) const noexcept;

    // Parsing helpers (exposed for adapters and tests).
    static bool fact_of(const char* line, std::size_t size,
                        FixedText<kMemoryLineCapacity>& out) noexcept;
    static bool category_of(const char* line, std::size_t size,
                            FixedText<kMemoryLineCapacity>& out) noexcept;
    static bool is_superseded(const char* line, std::size_t size) noexcept;
    static const char* tier_name(MemoryTier tier) noexcept;

private:
    template <std::size_t N>
    struct Tier {
        std::array<MemoryLine, N> items{};
        std::size_t count = 0;
    };

    Tier<kLongTermCoreCapacity> core_;
    Tier<kLongTermInsightsCapacity> insights_;
    Tier<kLongTermNotesCapacity> notes_;
    Tier<kLongTermWarmCapacity> warm_;
    Tier<kLongTermArchiveCapacity> archive_;
    std::array<MemoryCategory, kLongTermCategoryCapacity> categories_{};
    std::size_t category_count_ = 0;
    ILongTermMemoryIo& io_;

    bool has_category(const char* category) const noexcept;
    bool remember_category(const char* category) noexcept;
    void enforce_limits() noexcept;
};

// Recall-only ITaskMemory decorator: appends the long-term memory's bounded
// recall view to the inner store's cross-session facts, so it is part of every
// turn's "About the user" context. Never edits the store; the memory tool does.
class LongTermMemoryStore final : public ITaskMemory {
public:
    LongTermMemoryStore(ITaskMemory* inner, LongTermMemory* memory) noexcept
        : inner_(inner), memory_(memory) {}

    bool recall(TaskId task_id, const Text& query, MemoryContext& context) noexcept override {
        return inner_->recall(task_id, query, context);
    }
    bool remember(TaskId task_id, const MemoryEntry& entry) noexcept override {
        return inner_->remember(task_id, entry);
    }
    bool archive_before_compression(TaskId task_id) noexcept override {
        return inner_->archive_before_compression(task_id);
    }
    bool search_archive(TaskId task_id, const Text& query,
                        ArchiveResults& results) noexcept override {
        return inner_->search_archive(task_id, query, results);
    }
    bool apply_compression(TaskId task_id, const MemoryText& recent) noexcept override {
        return inner_->apply_compression(task_id, recent);
    }
    FactInvalidation invalidate_fact(TaskId task_id, const Text& match,
                                     std::uint64_t at_ms) noexcept override {
        return inner_->invalidate_fact(task_id, match, at_ms);
    }
    bool erase_task(TaskId task_id) noexcept override { return inner_->erase_task(task_id); }
    bool recall_user_facts(MemoryText& user_facts, bool& truncated) noexcept override;
    bool replace_user_facts(const MemoryText& user_facts) noexcept override {
        return inner_->replace_user_facts(user_facts);
    }
    bool promote_user_fact(TaskId task_id, const Text& match,
                           std::uint64_t at_ms) noexcept override {
        return inner_->promote_user_fact(task_id, match, at_ms);
    }
    std::size_t user_fact_count() noexcept override { return inner_->user_fact_count(); }

private:
    ITaskMemory* inner_;
    LongTermMemory* memory_;
};

// Sleep-time curator over the long-term memory: folds idle notes into warm,
// merges near-duplicates, and reports the bounded profile. It never writes the
// profile back through replace_user_facts (changed stays false): the memory
// store is the source of truth.
class LongTermMemoryCurator final : public IMemoryCurator {
public:
    LongTermMemoryCurator(LongTermMemory& memory, const char* today = nullptr) noexcept;

    void consolidate_now() noexcept;

    bool submit(const MemoryConsolidationRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, MemoryConsolidationResult& result) noexcept override;
    void cancel(RequestId id) noexcept override;

    const MemoryLine& last_report() const noexcept { return last_report_; }

private:
    LongTermMemory& memory_;
    MemoryLine today_;
    RequestId next_id_ = 0;
    RequestId active_id_ = 0;
    bool pending_ = false;
    MemoryConsolidationResult pending_result_;
    MemoryLine last_report_;
};

}  // namespace agent
