#pragma once

// Workspace memory.md: a plain-text, agent-maintained long-term memory beside
// the workspace, with a bounded size and a two-tier layout.
//
//   ## Core          pinned facts the user must always be reminded of
//   ## Notes         regular durable facts
//   ## Archive       older/less-important facts moved here when Notes overflows
//
// The file format keeps the first two sections inside small per-turn recall
// (MemoryText capacity, 511 bytes): core + notes are recalled in full; archive
// lines are only brought in when a MAXLINES/BUDGET asks, through the memory
// tool's `search`. The `move <note> => <archive>` operation (or automatic
// overflow) moves the oldest note into Archive, so the active section stays
// small while nothing is lost.
//
// Rules:
//   - at most kMaxLines notes in the active section (default 20); when a
//     write would exceed it the oldest note is moved to Archive (an agent/
//     user alert is returned in the tool result);
//   - at most kMaxArchiveLines archive lines (default 200); the oldest are
//     dropped when exceeded;
//   - duplicate notes (exact line match) are rejected;
//   - a normal durable fact is a note; the agent may pin it to Core with
//     `memory pin <text>` when the user says it is always relevant, and
//     `memory move <text>` archives it.
//
// Everything is bounded and synchronous; the file is human-readable markdown.

#include "agent/platform.hpp"

#include <array>
#include <cstddef>
#include <string>
#include <vector>

namespace agent::host {

constexpr const char* kMemoryFileName = "memory.md";
constexpr std::size_t kMemoryMaxNotes = 20;
constexpr std::size_t kMemoryMaxArchive = 200;
constexpr std::size_t kMemoryMaxLineBytes = 160;

class MemoryFile final {
public:
    explicit MemoryFile(std::string path) : path_(std::move(path)) {}

    const std::string& path() const noexcept { return path_; }

    // Parses the file into sections (missing file is empty).
    void load();
    bool save() const;

    const std::vector<std::string>& core() const noexcept { return core_; }
    const std::vector<std::string>& notes() const noexcept { return notes_; }
    const std::vector<std::string>& archive() const noexcept { return archive_; }

    // Appends to Notes. False when text is empty, too long or a duplicate.
    // `meta` (e.g. "[2026-12-24 15:30 @wifi:GWM-TECH]") is prepended inside
    // the line; duplicates compare the fact text without the metadata.
    bool add(const std::string& text, bool& duplicate, bool& overflowed,
             const std::string& meta = {});
    // Adds to Core (front) if not already there; optional metadata is kept
    // when the line is created.
    bool pin(const std::string& text, const std::string& meta = {});
    // Removes the first line containing `match` from Notes (or Core, when
    // allow_core) and returns its text; empty if not found.
    std::string remove(const std::string& match, bool allow_core);
    // Replaces the first line containing `match` in place; keeps the line's
    // metadata unless a new `meta` is given. False on no match.
    bool replace(const std::string& match, const std::string& replacement,
                 const std::string& meta = {});
    // Replaces the fact text of the first line whose fact equals `exact`,
    // keeping its metadata; false when no line has that exact fact.
    bool update_fact(const std::string& exact, const std::string& replacement,
                     const std::string& meta = {});
    // Moves a matching note (or core line) into Archive, preserving the text.
    bool move_to_archive(const std::string& match, bool& found);
    // Removes a matching line from Archive.
    bool delete_from_archive(const std::string& match);
    // Case-insensitive substring search over all sections. Each hit is
    // rendered "<section>: <text>"; at most `limit` hits.
    std::vector<std::string> search(const std::string& query, std::size_t limit) const;

    // The always-recalled view: Core then Notes, "- fact" lines, bounded to
    // `capacity` bytes (UTF-8 safe); sets truncated when something did not fit.
    std::string recall_text(std::size_t capacity, bool& truncated) const;

    // Splits "[meta] fact" into (meta, fact); lines without metadata have an
    // empty meta.
    static void split_meta(const std::string& line, std::string& meta, std::string& fact);

private:
    std::string path_;
    std::vector<std::string> core_;
    std::vector<std::string> notes_;
    std::vector<std::string> archive_;

    void enforce_limits();
    static std::string trim(std::string text);
};

// Recall-only ITaskMemory decorator: appends memory.md's Core + Notes view
// (bounded to MemoryText's remaining capacity) to the inner store's
// cross-session facts, so the file is part of every turn's "About the user"
// context. It never edits the file; the agent's `memory` tool does.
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
