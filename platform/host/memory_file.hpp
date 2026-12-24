#pragma once

// Workspace memory.md: a plain-text, agent-maintained long-term memory beside
// the workspace, modeled on human memory: tiers by recency/use, categories by
// topic, and history for every revision.
//
// File layout (markdown):
//
//   ## Core                     pinned facts, always in context
//   ## Insights                 consolidated understanding, always in context
//   ## Notes                    hot facts, newest first, per category
//   ## Warm                     semi-active facts, per category
//   ## Archive                  cold history (overflow / superseded), search only
//   ## Categories               declared taxonomy: "top / sub"
//
// A line is immutable content plus tags:
//   [YYYY-MM-DD HH:MM @place] {cat} fact [used N last YYYY-MM-DD]
//                             [superseded YYYY-MM-DD HH:MM]
// `cat` is "top" or "top/sub" (e.g. 学习/数学). There is no fixed per-category
// cap: the taxonomy keeps a large memory navigable, while context stays
// bounded. What enters each turn's context is decided by a fixed budget:
//   - Core and Insights are always recalled (unless they alone overflow);
//   - Notes are recalled category by category (alphabetically), newest first,
//     until the budget is full; Notes outside the budget stay in the file and
//     are reached on demand through `remember` / `history` / `search`.
//
// Rules:
//   - `add(text, category, meta)` appends to Notes; exact duplicates of an
//     active fact (same text) are rejected regardless of category;
//   - Notes overflow: a faction (least recently used, then oldest) moves to
//     Warm when Notes exceeds kMemoryMaxNotes (a soft cap, 60); Warm overflow
//     moves the least recently used to Archive (cap 200);
//   - `fold(today, idle_days)` moves Notes not used for more than idle_days
//     into Warm;
//   - `remember(query, today)` searches every tier, marks hits used, promotes
//     Warm/Archive hits back to Notes, and returns each hit's tier;
//   - `history(query)` lists every matching entry in every tier oldest first
//     with its tags, for comparing contradictory versions over time;
//   - `insight(text)` records a consolidated understanding (always recalled);
//   - `supersede(match, at)` never rewrites content: tags the entry
//     "[superseded at]" and moves it to Archive.
//
// Everything is bounded and synchronous; the file is human-readable markdown.

#include "agent/platform.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace agent::host {

constexpr const char* kMemoryFileName = "memory.md";
// Soft caps for the non-pinned tiers; categories carry the real scale.
constexpr std::size_t kMemoryMaxNotes = 60;
constexpr std::size_t kMemoryMaxWarm = 120;
constexpr std::size_t kMemoryMaxInsights = 16;
constexpr std::size_t kMemoryMaxArchive = 200;
constexpr std::size_t kMemoryMaxLineBytes = 160;
constexpr std::size_t kMemoryFoldIdleDays = 14;
// Categories: a tiny self-managed taxonomy (arbitrary depth up to
// kMemoryMaxCategoryDepth levels, e.g. 学习/数学/代数). The model creates and
// extends it at runtime while writing or reclassifying; the taxonomy list is
// kept in the file so classification survives restarts.
constexpr std::size_t kMemoryMaxCategories = 64;
constexpr std::size_t kMemoryMaxCategoryBytes = 24;
constexpr std::size_t kMemoryMaxCategoryDepth = 4;

class MemoryFile final {
public:
    explicit MemoryFile(std::string path) : path_(std::move(path)) {}

    const std::string& path() const noexcept { return path_; }

    // Parses the file into sections and the category list (missing file is
    // empty; a legacy file without categories gets none until written).
    void load();
    bool save() const;

    const std::vector<std::string>& core() const noexcept { return core_; }
    const std::vector<std::string>& insights() const noexcept { return insights_; }
    const std::vector<std::string>& notes() const noexcept { return notes_; }
    const std::vector<std::string>& warm() const noexcept { return warm_; }
    const std::vector<std::string>& archive() const noexcept { return archive_; }
    const std::vector<std::string>& categories() const noexcept { return categories_; }

    // Appends to Notes under `category` ("top" or "top/sub"; empty means
    // "未分类"). False when text is empty, too long or a duplicate of an
    // active fact. The category is added to the taxonomy when new.
    bool add(const std::string& text, bool& duplicate, bool& overflowed,
             const std::string& meta = {}, const std::string& category = {});
    // Records a consolidated understanding in Insights (deduped).
    bool insight(const std::string& text, const std::string& meta, bool& duplicate,
                 bool& overflowed);
    // Adds to Core (front) if not already there; optional metadata is kept
    // when the line is created.
    bool pin(const std::string& text, const std::string& meta = {});
    // Removes the first active line containing `match` from Notes (or Core,
    // when allow_core) and returns its text; empty if not found. Hard delete:
    // only for explicit user requests.
    std::string remove(const std::string& match, bool allow_core);
    // Marks the first active line (Core/Insights/Notes/Warm) containing
    // `match` as superseded at `at`: the content is untouched, a
    // " [superseded <at>]" tag is appended, and the entry moves to Archive.
    bool supersede(const std::string& match, const std::string& at,
                   std::string* retired = nullptr);
    // True when the stored line carries the superseded tag.
    static bool is_superseded(const std::string& line) noexcept;
    // Moves a matching active note (or core line) into Archive, preserving
    // the text (tier change only).
    bool move_to_archive(const std::string& match, bool& found);
    // Moves Notes not used for more than `idle_days` (by `today`, YYYY-MM-DD)
    // into Warm. Returns how many moved.
    std::size_t fold(const std::string& today, std::size_t idle_days);
    // Remembering: searches every tier (case-insensitive substring), marks
    // hits used, and promotes Warm/Archive hits back to Notes. Each result is
    // "<tier>: <line>"; at most `limit`.
    std::vector<std::string> recall_query(const std::string& query, std::size_t limit,
                                          const std::string& today);
    // Search only (no promotion, usage untouched), all tiers.
    std::vector<std::string> search(const std::string& query, std::size_t limit) const;
    // History/diff view for a topic: every matching entry in every tier,
    // oldest first, labelled with tier and tags (created/used/superseded).
    std::vector<std::string> history(const std::string& query, std::size_t limit) const;
    // Listing by category: every active line (Core/Notes/Warm) whose category
    // starts with `prefix` (empty = all), grouped by category, newest first.
    std::vector<std::string> list_category(const std::string& prefix) const;
    // Declares a category (and its ancestors) at runtime without writing a
    // fact. False when the name is empty, too long or too deep.
    bool declare_category(const std::string& category);
    // Runtime (re)classification: moves the first active entry matching
    // `match` to `category` (the fact text and its creation metadata are
    // untouched; only the {cat} block changes). Declares the category.
    bool classify(const std::string& match, const std::string& category);
    // Renames a category (and every entry under it); sub-categories follow.
    // Refreshes the taxonomy. Returns how many active entries moved.
    std::size_t rename_category(const std::string& from, const std::string& to);
    // The taxonomy as a tree: "生活", "  生活/吃喝  [2]", ... with the active
    // entry count under each node.
    std::vector<std::string> category_tree() const;
    // Sleep-time consolidation (idle): merges near-duplicate active entries
    // in the same category (normalized text: case/space/punctuation-insensitive),
    // keeping the most recently created/last-used one active and superseding
    // the others (their text stays in Archive). Returns how many retired.
    std::size_t consolidate_duplicates();

    // The per-turn bounded view: Core (all, until budget), Insights (all,
    // until budget), then Notes grouped by category, newest first per
    // category, until `capacity` bytes. Sets truncated when some Notes did
    // not fit (they remain reachable by remember/search).
    std::string recall_text(std::size_t capacity, bool& truncated) const;

    // The category prefix of a line ("top" or "top/sub", empty when absent).
    static std::string category_of(const std::string& line);
    // Fact text without the "[meta]" prefix, "{cat}" prefix or trailing tags.
    static std::string fact_of(const std::string& line);
    // Splits "[meta] {cat} fact [tags]" into (meta, fact); lines without
    // metadata have an empty meta. Trailing tags are dropped from fact.
    static void split_meta(const std::string& line, std::string& meta, std::string& fact);
    // The creation date from the meta block (YYYY-MM-DD), or empty.
    static std::string created_date(const std::string& line);

private:
    std::string path_;
    std::vector<std::string> core_;
    std::vector<std::string> insights_;
    std::vector<std::string> notes_;
    std::vector<std::string> warm_;
    std::vector<std::string> archive_;
    std::vector<std::string> categories_;

    void enforce_limits();
    void remember_category(const std::string& category);
    static void bump_used(std::string& line, const std::string& today);
    static std::string trim(std::string text);
};

// Recall-only ITaskMemory decorator: appends memory.md's bounded recall view
// to the inner store's cross-session facts, so the file is part of every
// turn's "About the user" context. It never edits the file; the agent's
// `memory` tool does.
class MemoryFileStore final : public ITaskMemory {
public:
    MemoryFileStore(ITaskMemory* inner, std::string path) noexcept
        : inner_(inner), file_(std::move(path)) {}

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
    MemoryFile file_;
};

}  // namespace agent::host
