#pragma once

#include "agent/platform.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

struct sqlite3;
struct sqlite3_stmt;

namespace agent::sqlite {

// Quotas replace the in-memory store's fixed arrays. Exceeding one fails the
// write; nothing protected or archived is ever evicted to make room.
struct SqliteStoreLimits {
    std::size_t recent_window = 12;        // recent rows kept per task
    std::size_t protected_per_task = 8;    // protected facts per task
    std::size_t archive_total = 10000;     // archive records across tasks
    std::size_t tasks_total = 1000;        // stored task snapshots
    // Unprotected rows kept per task after they leave the recent window or
    // are compacted, newest first. 0 drops them at once (the most private
    // choice); a larger value keeps verbatim history for audit or a better
    // re-compaction instead of letting compression destroy the only copy.
    std::size_t history_per_task = 0;
    // Compaction log entries kept per task (see the compactions table).
    std::size_t compactions_per_task = 16;
};

// Timing of committed write transactions (remember, compression, task
// saves), for judging the synchronous-write latency budget.
struct WriteStats {
    std::uint64_t commits = 0;
    std::uint64_t total_us = 0;
    std::uint64_t max_us = 0;
};

// Durable ITaskSnapshotStore + ITaskMemory on SQLite (see docs/storage.md).
//
// One connection, used only from the thread that ticks AgentCore. Every
// write is one transaction committed with WAL + synchronous=FULL, so a
// method that returns true has reached stable storage. Host-platform
// adapter: it allocates for error strings and is not meant for MCUs.
class SqliteAgentStore final : public ITaskSnapshotStore, public ITaskMemory {
public:
    static constexpr int kSchemaVersion = 6;

    explicit SqliteAgentStore(SqliteStoreLimits limits = {}) noexcept;
    ~SqliteAgentStore() override;
    SqliteAgentStore(const SqliteAgentStore&) = delete;
    SqliteAgentStore& operator=(const SqliteAgentStore&) = delete;

    // Opens or creates the database (file mode 0600) and migrates the
    // schema. Fails on SQLite < 3.34, missing FTS5, or a newer schema.
    bool open(const char* path) noexcept { return open(path, kSchemaVersion); }
    // Tools/tests only: migrate no further than schema_version. The store's
    // methods require kSchemaVersion; an older schema is for upgrade tests.
    bool open(const char* path, int schema_version) noexcept;
    void close() noexcept;
    bool is_open() const noexcept { return db_ != nullptr; }
    const std::string& last_error() const noexcept { return last_error_; }
    const WriteStats& write_stats() const noexcept { return stats_; }

    bool save(const TaskSnapshot& snapshot) noexcept override;
    bool load(TaskId id, TaskSnapshot& snapshot) noexcept override;
    bool list_suspended(TaskSnapshotList& snapshots) noexcept override;
    bool allocate_task_id(TaskId& id) noexcept override;
    bool load_active(TaskSnapshot& snapshot, bool& found) noexcept override;
    bool erase(TaskId id) noexcept override;

    bool recall(TaskId task_id,
                const Text& query,
                MemoryContext& context) noexcept override;
    bool remember(TaskId task_id, const MemoryEntry& entry) noexcept override;
    bool archive_before_compression(TaskId task_id) noexcept override;
    bool search_archive(TaskId task_id,
                       const Text& query,
                       ArchiveResults& results) noexcept override;
    bool apply_compression(TaskId task_id,
                           const MemoryText& recent) noexcept override;
    bool erase_task(TaskId task_id) noexcept override;
    FactInvalidation invalidate_fact(TaskId task_id,
                                     const Text& match,
                                     std::uint64_t at_ms) noexcept override;
    bool recall_user_facts(MemoryText& user_facts, bool& truncated) noexcept override;
    bool replace_user_facts(const MemoryText& user_facts) noexcept override;
    bool promote_user_fact(TaskId task_id,
                           const Text& match,
                           std::uint64_t at_ms) noexcept override;
    std::size_t user_fact_count() noexcept override;

    std::size_t archive_size(TaskId task_id) noexcept;
    // Stable random identity of this database, created with schema v2; the
    // cloud backup names this device's directory after it.
    bool device_id(std::array<std::uint8_t, 16>& id) noexcept;

private:
    class Transaction;
    struct CachedStatement {
        const char* sql = nullptr;
        sqlite3_stmt* stmt = nullptr;
    };

    sqlite3_stmt* prepare(const char* sql) noexcept;
    // Reset every cached statement so no read transaction stays open.
    void reset_all() noexcept;
    class ResetGuard;
    bool exec(const char* sql) noexcept;
    bool fail(const char* context) noexcept;
    bool migrate(int target_version) noexcept;
    bool task_exists(TaskId id, bool& exists) noexcept;
    bool count(const char* sql, TaskId task_id, std::int64_t& value) noexcept;
    bool read_snapshot(sqlite3_stmt* stmt, TaskSnapshot& snapshot) noexcept;
    bool prune_recent(TaskId task_id) noexcept;
    // After an erase: purge FTS tombstoned data and fold the WAL back into
    // the main file so deleted text does not linger in either.
    bool purge_deleted() noexcept;
    void record_commit(std::uint64_t elapsed_us) noexcept;

    SqliteStoreLimits limits_;
    sqlite3* db_ = nullptr;
    std::array<CachedStatement, 56> statements_{};
    std::string last_error_;
    WriteStats stats_;
};

}  // namespace agent::sqlite
