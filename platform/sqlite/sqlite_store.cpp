#include "sqlite_store.hpp"

#include <sqlite3.h>

#include <sys/stat.h>

#include <chrono>
#include <cstring>

namespace agent::sqlite {
namespace {

// Same line format as LinuxAgentStore so prompts do not depend on the store.
bool append_entry(MemoryText& destination, MemoryRole role, bool protected_fact,
                  const char* text, std::size_t size) noexcept {
    MemoryText line;
    if (!line.append(protected_fact ? "[protected] " : "[recent] ") ||
        !line.append(memory_role_name(role)) ||
        !line.append(": ") || !line.append(text, size) || !line.append("\n")) {
        return false;
    }
    return destination.append(line.c_str(), line.size());
}

std::size_t utf8_length(const char* text, std::size_t size) noexcept {
    std::size_t count = 0;
    for (std::size_t i = 0; i < size; ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) {
            ++count;
        }
    }
    return count;
}

template <std::size_t N>
bool column_text(sqlite3_stmt* stmt, int column, FixedText<N>& out) noexcept {
    const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, column));
    const int size = sqlite3_column_bytes(stmt, column);
    if (text == nullptr) {
        out.clear();
        return true;
    }
    return out.assign(text, static_cast<std::size_t>(size));
}

std::uint32_t column_u32(sqlite3_stmt* stmt, int column) noexcept {
    return static_cast<std::uint32_t>(sqlite3_column_int64(stmt, column));
}

std::uint64_t column_u64(sqlite3_stmt* stmt, int column) noexcept {
    return static_cast<std::uint64_t>(sqlite3_column_int64(stmt, column));
}

// Unix-epoch milliseconds fit comfortably in SQLite's signed 64-bit integer.
sqlite3_int64 as_int64(std::uint64_t value) noexcept {
    return static_cast<sqlite3_int64>(value);
}

constexpr const char* kSchemaV1 = R"sql(
CREATE TABLE meta (
  key   TEXT PRIMARY KEY,
  value INTEGER NOT NULL
);
INSERT INTO meta(key, value) VALUES ('next_task_id', 1);

CREATE TABLE tasks (
  id               INTEGER PRIMARY KEY,
  status           INTEGER NOT NULL,
  title            TEXT    NOT NULL,
  summary          TEXT    NOT NULL,
  updated_at_ms    INTEGER NOT NULL,
  turn_count       INTEGER NOT NULL,
  compacted_recent TEXT
);
CREATE UNIQUE INDEX tasks_one_active ON tasks(status) WHERE status = 0;
CREATE INDEX tasks_by_status ON tasks(status, updated_at_ms DESC);

CREATE TABLE memory (
  seq          INTEGER PRIMARY KEY AUTOINCREMENT,
  task_id      INTEGER NOT NULL REFERENCES tasks(id) ON DELETE CASCADE,
  role         INTEGER NOT NULL,
  event_id     INTEGER NOT NULL,
  timestamp_ms INTEGER NOT NULL,
  importance   INTEGER NOT NULL,
  retention    INTEGER NOT NULL,
  protected    INTEGER NOT NULL,
  text         TEXT    NOT NULL,
  in_recent    INTEGER NOT NULL DEFAULT 1
);
CREATE INDEX memory_recent ON memory(task_id, in_recent, seq DESC);
CREATE INDEX memory_protected ON memory(task_id, seq) WHERE protected = 1;

CREATE TABLE archive (
  id           INTEGER PRIMARY KEY,
  task_id      INTEGER NOT NULL REFERENCES tasks(id) ON DELETE CASCADE,
  memory_seq   INTEGER UNIQUE REFERENCES memory(seq) ON DELETE SET NULL,
  role         INTEGER NOT NULL,
  event_id     INTEGER NOT NULL,
  timestamp_ms INTEGER NOT NULL,
  text         TEXT    NOT NULL
);
CREATE INDEX archive_by_task ON archive(task_id, id);

CREATE VIRTUAL TABLE archive_fts USING fts5(
  text, content = 'archive', content_rowid = 'id',
  tokenize = 'trigram case_sensitive 1');
CREATE TRIGGER archive_ai AFTER INSERT ON archive BEGIN
  INSERT INTO archive_fts(rowid, text) VALUES (new.id, new.text);
END;
CREATE TRIGGER archive_ad AFTER DELETE ON archive BEGIN
  INSERT INTO archive_fts(archive_fts, rowid, text) VALUES ('delete', old.id, old.text);
END;
)sql";

// Schema v2: cloud-sync reservations (docs/cloud-sync.md §9). uuid7()
// is registered on every connection by open().
constexpr const char* kSchemaV2 = R"sql(
ALTER TABLE tasks   ADD COLUMN uuid BLOB;
ALTER TABLE tasks   ADD COLUMN sync_scope INTEGER NOT NULL DEFAULT 0;
ALTER TABLE memory  ADD COLUMN uuid BLOB;
ALTER TABLE memory  ADD COLUMN sync_scope INTEGER NOT NULL DEFAULT 0;
ALTER TABLE archive ADD COLUMN uuid BLOB;
ALTER TABLE archive ADD COLUMN sync_scope INTEGER NOT NULL DEFAULT 0;

UPDATE tasks  SET uuid = uuid7() WHERE uuid IS NULL;
UPDATE memory SET uuid = uuid7() WHERE uuid IS NULL;
-- An archive row is a copy of a memory record and keeps its identity.
UPDATE archive SET uuid = COALESCE(
  (SELECT m.uuid FROM memory m WHERE m.seq = archive.memory_seq), uuid7())
  WHERE uuid IS NULL;

CREATE UNIQUE INDEX tasks_uuid   ON tasks(uuid);
CREATE UNIQUE INDEX memory_uuid  ON memory(uuid);
CREATE UNIQUE INDEX archive_uuid ON archive(uuid);
CREATE TRIGGER tasks_uuid_required BEFORE INSERT ON tasks WHEN new.uuid IS NULL
  BEGIN SELECT RAISE(ABORT, 'uuid required'); END;
CREATE TRIGGER memory_uuid_required BEFORE INSERT ON memory WHEN new.uuid IS NULL
  BEGIN SELECT RAISE(ABORT, 'uuid required'); END;
CREATE TRIGGER archive_uuid_required BEFORE INSERT ON archive WHEN new.uuid IS NULL
  BEGIN SELECT RAISE(ABORT, 'uuid required'); END;

CREATE TABLE identity (
  key   TEXT PRIMARY KEY,
  value BLOB NOT NULL
);
INSERT INTO identity(key, value) VALUES ('device_id', randomblob(16));

-- Erasures to propagate to other devices' backups. entity: 1 task, 2 record.
CREATE TABLE sync_tombstones (
  uuid         BLOB PRIMARY KEY,
  entity       INTEGER NOT NULL,
  erased_at_ms INTEGER NOT NULL
);
)sql";

// v3: facts are invalidated, not deleted (ITaskMemory::invalidate_fact).
// NULL means still valid. An invalidated memory row leaves protected recall;
// its archive copy keeps the record as history with the same stamp.
constexpr const char* kSchemaV3 = R"sql(
ALTER TABLE memory  ADD COLUMN invalidated_at_ms INTEGER;
ALTER TABLE archive ADD COLUMN invalidated_at_ms INTEGER;
)sql";

// v4: every compaction is logged as an event instead of silently replacing
// the window: which rows it covered (seq <= through_seq) and what it
// produced. Local only; deleted with the task.
constexpr const char* kSchemaV4 = R"sql(
CREATE TABLE compactions (
  id               INTEGER PRIMARY KEY,
  task_id          INTEGER NOT NULL REFERENCES tasks(id) ON DELETE CASCADE,
  through_seq      INTEGER NOT NULL,
  compacted_recent TEXT,
  at_ms            INTEGER NOT NULL
);
CREATE INDEX compactions_by_task ON compactions(task_id, id);
)sql";

// v5: concurrent turns may keep several tasks active (TaskStack's active set),
// so the single-active partial unique index from v1 would reject the second
// active snapshot. Replace it with a plain status index.
constexpr const char* kSchemaV5 = R"sql(
DROP INDEX tasks_one_active;
CREATE INDEX tasks_by_status_active ON tasks(status);
)sql";

// v6: cross-session user memory (ITaskMemory::recall_user_facts): durable
// facts promoted from tasks (user_facts, unique by text) and the consolidated
// profile written by idle-curation (user_profile, one row).
constexpr const char* kSchemaV6 = R"sql(
CREATE TABLE user_facts (
  seq     INTEGER PRIMARY KEY AUTOINCREMENT,
  task_id INTEGER NOT NULL REFERENCES tasks(id) ON DELETE CASCADE,
  text    TEXT    NOT NULL UNIQUE,
  at_ms   INTEGER NOT NULL
);
CREATE INDEX user_facts_by_task ON user_facts(task_id);
CREATE TABLE user_profile (
  id   INTEGER PRIMARY KEY CHECK (id = 1),
  text TEXT    NOT NULL
);
)sql";

// UUIDv7: 48-bit Unix milliseconds, version 7, then random bits from SQLite's
// OS-seeded PRNG. Time-ordered across rows; collisions are negligible.
void uuid7_function(sqlite3_context* context, int, sqlite3_value**) {
    unsigned char bytes[16];
    sqlite3_randomness(sizeof(bytes), bytes);
    const auto ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    for (int i = 0; i < 6; ++i) {
        bytes[i] = static_cast<unsigned char>(ms >> (8 * (5 - i)));
    }
    bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x70);
    bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80);
    sqlite3_result_blob(context, bytes, sizeof(bytes), SQLITE_TRANSIENT);
}

sqlite3_int64 wall_clock_ms() noexcept {
    return static_cast<sqlite3_int64>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

// Statements (cached by pointer identity).
constexpr const char* kTaskExists = "SELECT 1 FROM tasks WHERE id = ?1";
constexpr const char* kSaveTask =
    "INSERT INTO tasks(id, status, title, summary, updated_at_ms, turn_count, sync_scope, "
    "uuid) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, uuid7()) ON CONFLICT(id) DO UPDATE SET "
    "status = excluded.status, title = excluded.title, summary = excluded.summary, "
    "updated_at_ms = excluded.updated_at_ms, turn_count = excluded.turn_count, "
    "sync_scope = excluded.sync_scope";
constexpr const char* kCountTasks = "SELECT COUNT(*) FROM tasks WHERE ?1 >= 0";
constexpr const char* kLoadTask =
    "SELECT id, status, title, summary, updated_at_ms, turn_count, sync_scope FROM tasks WHERE id = ?1";
constexpr const char* kListSuspended =
    "SELECT id, status, title, summary, updated_at_ms, turn_count, sync_scope FROM tasks "
    "WHERE status = 1 ORDER BY updated_at_ms DESC, id DESC LIMIT ?1";
constexpr const char* kLoadActive =
    "SELECT id, status, title, summary, updated_at_ms, turn_count, sync_scope FROM tasks "
    "WHERE status = 0 LIMIT 1";
constexpr const char* kNextTaskId =
    "SELECT MAX((SELECT value FROM meta WHERE key = 'next_task_id'), "
    "(SELECT IFNULL(MAX(id), 0) + 1 FROM tasks))";
constexpr const char* kSetNextTaskId =
    "UPDATE meta SET value = ?1 WHERE key = 'next_task_id'";
constexpr const char* kEraseTask = "DELETE FROM tasks WHERE id = ?1";
constexpr const char* kRecent =
    "SELECT role, protected, text FROM memory WHERE task_id = ?1 AND in_recent = 1 "
    "ORDER BY seq DESC LIMIT ?2";
constexpr const char* kCompacted = "SELECT compacted_recent FROM tasks WHERE id = ?1";
constexpr const char* kProtected =
    "SELECT role, protected, text FROM memory WHERE task_id = ?1 AND protected = 1 "
    "ORDER BY seq";
constexpr const char* kCountProtected =
    "SELECT COUNT(*) FROM memory WHERE task_id = ?1 AND protected = 1";
constexpr const char* kCountArchive = "SELECT COUNT(*) FROM archive WHERE ?1 >= 0";
constexpr const char* kCountTaskArchive = "SELECT COUNT(*) FROM archive WHERE task_id = ?1";
constexpr const char* kInsertMemory =
    "INSERT INTO memory(task_id, role, event_id, timestamp_ms, importance, retention, "
    "protected, text, sync_scope, uuid) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, uuid7())";
constexpr const char* kArchiveMemory =
    "INSERT OR IGNORE INTO archive(task_id, memory_seq, role, event_id, timestamp_ms, text, "
    "uuid, sync_scope, invalidated_at_ms) SELECT task_id, seq, role, event_id, "
    "timestamp_ms, text, uuid, sync_scope, invalidated_at_ms FROM memory "
    "WHERE seq = ?1 AND retention = 1";
constexpr const char* kArchiveTask =
    "INSERT OR IGNORE INTO archive(task_id, memory_seq, role, event_id, timestamp_ms, text, "
    "uuid, sync_scope, invalidated_at_ms) SELECT task_id, seq, role, event_id, "
    "timestamp_ms, text, uuid, sync_scope, invalidated_at_ms FROM memory "
    "WHERE task_id = ?1 AND retention = 1 ORDER BY seq";
constexpr const char* kLeaveWindow =
    "UPDATE memory SET in_recent = 0 WHERE task_id = ?1 AND in_recent = 1 AND seq NOT IN "
    "(SELECT seq FROM memory WHERE task_id = ?1 AND in_recent = 1 ORDER BY seq DESC "
    "LIMIT ?2)";
constexpr const char* kDropOutside =
    "DELETE FROM memory WHERE task_id = ?1 AND in_recent = 0 AND protected = 0 "
    "AND seq NOT IN (SELECT seq FROM memory WHERE task_id = ?1 AND in_recent = 0 "
    "AND protected = 0 ORDER BY seq DESC LIMIT ?2)";
constexpr const char* kLogCompaction =
    "INSERT INTO compactions(task_id, through_seq, compacted_recent, at_ms) "
    "SELECT ?1, IFNULL(MAX(seq), 0), ?2, ?3 FROM memory WHERE task_id = ?1";
constexpr const char* kTrimCompactions =
    "DELETE FROM compactions WHERE task_id = ?1 AND id NOT IN "
    "(SELECT id FROM compactions WHERE task_id = ?1 ORDER BY id DESC LIMIT ?2)";
constexpr const char* kEraseCompactions = "DELETE FROM compactions WHERE task_id = ?1";
constexpr const char* kSetCompacted = "UPDATE tasks SET compacted_recent = ?2 WHERE id = ?1";
constexpr const char* kClearWindow =
    "UPDATE memory SET in_recent = 0 WHERE task_id = ?1 AND in_recent = 1";
constexpr const char* kSearchFts =
    "SELECT a.id, a.role, a.event_id, a.timestamp_ms, a.text, a.invalidated_at_ms "
    "FROM archive_fts "
    "JOIN archive a ON a.id = archive_fts.rowid "
    "WHERE archive_fts MATCH ?1 AND a.task_id = ?2 AND instr(a.text, ?3) > 0 "
    "ORDER BY a.id DESC LIMIT ?4";
constexpr const char* kSearchScan =
    "SELECT id, role, event_id, timestamp_ms, text, invalidated_at_ms FROM archive "
    "WHERE task_id = ?1 AND instr(text, ?2) > 0 ORDER BY id DESC LIMIT ?3";
constexpr const char* kEraseMemory = "DELETE FROM memory WHERE task_id = ?1";
constexpr const char* kTombstoneRecords =
    "INSERT OR IGNORE INTO sync_tombstones(uuid, entity, erased_at_ms) "
    "SELECT uuid, 2, ?2 FROM memory WHERE task_id = ?1 "
    "UNION SELECT uuid, 2, ?2 FROM archive WHERE task_id = ?1";
constexpr const char* kTombstoneTask =
    "INSERT OR IGNORE INTO sync_tombstones(uuid, entity, erased_at_ms) "
    "SELECT uuid, 1, ?2 FROM tasks WHERE id = ?1";
constexpr const char* kFactCandidates =
    "SELECT seq, text = ?2 FROM memory WHERE task_id = ?1 AND protected = 1 "
    "AND instr(text, ?2) > 0 ORDER BY seq";
constexpr const char* kInvalidateArchive =
    "UPDATE archive SET invalidated_at_ms = ?2 "
    "WHERE uuid = (SELECT uuid FROM memory WHERE seq = ?1)";
constexpr const char* kInvalidateMemory =
    "UPDATE memory SET protected = 0, invalidated_at_ms = ?2 WHERE seq = ?1";
constexpr const char* kDeviceId = "SELECT value FROM identity WHERE key = 'device_id'";
constexpr const char* kEraseArchive = "DELETE FROM archive WHERE task_id = ?1";
constexpr const char* kClearCompacted =
    "UPDATE tasks SET compacted_recent = NULL WHERE id = ?1";
constexpr const char* kSelectUserProfile = "SELECT text FROM user_profile WHERE id = 1";
constexpr const char* kUpsertUserProfile =
    "INSERT INTO user_profile(id, text) VALUES (1, ?1) "
    "ON CONFLICT(id) DO UPDATE SET text = excluded.text";
constexpr const char* kDeleteUserProfile = "DELETE FROM user_profile";
constexpr const char* kSelectUserFacts = "SELECT text FROM user_facts ORDER BY seq";
constexpr const char* kCountUserFacts = "SELECT COUNT(*) FROM user_facts WHERE ?1 >= 0";
constexpr const char* kPromoteUserFact =
    "INSERT OR IGNORE INTO user_facts(task_id, text, at_ms) VALUES (?1, ?2, ?3)";
constexpr const char* kDeleteUserFact =
    "DELETE FROM user_facts WHERE task_id = ?1 AND text = ?2";
constexpr const char* kFactText = "SELECT text FROM memory WHERE seq = ?1";
constexpr const char* kDeleteTaskUserFacts = "DELETE FROM user_facts WHERE task_id = ?1";
constexpr const char* kPruneProfileFacts =
    "DELETE FROM user_facts WHERE instr(?1, text) > 0";

}  // namespace

class SqliteAgentStore::ResetGuard {
public:
    explicit ResetGuard(SqliteAgentStore& store) noexcept : store_(store) {}
    ~ResetGuard() { store_.reset_all(); }

private:
    SqliteAgentStore& store_;
};

// BEGIN IMMEDIATE ... COMMIT; rolls back unless commit() succeeded.
class SqliteAgentStore::Transaction {
public:
    explicit Transaction(SqliteAgentStore& store) noexcept
        : store_(store), start_(std::chrono::steady_clock::now()) {
        began_ = store_.exec("BEGIN IMMEDIATE");
    }
    ~Transaction() {
        store_.reset_all();
        if (began_ && !committed_) {
            sqlite3_exec(store_.db_, "ROLLBACK", nullptr, nullptr, nullptr);
        }
    }
    bool began() const noexcept { return began_; }
    bool commit() noexcept {
        store_.reset_all();
        if (!began_ || !store_.exec("COMMIT")) {
            return false;
        }
        committed_ = true;
        const auto elapsed = std::chrono::steady_clock::now() - start_;
        store_.record_commit(static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()));
        return true;
    }

private:
    SqliteAgentStore& store_;
    std::chrono::steady_clock::time_point start_;
    bool began_ = false;
    bool committed_ = false;
};

SqliteAgentStore::SqliteAgentStore(SqliteStoreLimits limits) noexcept
    : limits_(limits) {}

SqliteAgentStore::~SqliteAgentStore() { close(); }

void SqliteAgentStore::close() noexcept {
    for (CachedStatement& cached : statements_) {
        if (cached.stmt != nullptr) {
            sqlite3_finalize(cached.stmt);
        }
        cached = CachedStatement{};
    }
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

bool SqliteAgentStore::fail(const char* context) noexcept {
    last_error_ = context;
    if (db_ != nullptr) {
        last_error_ += ": ";
        last_error_ += sqlite3_errmsg(db_);
    }
    return false;
}

bool SqliteAgentStore::exec(const char* sql) noexcept {
    char* message = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &message) != SQLITE_OK) {
        last_error_ = message != nullptr ? message : "sqlite3_exec failed";
        sqlite3_free(message);
        return false;
    }
    return true;
}

sqlite3_stmt* SqliteAgentStore::prepare(const char* sql) noexcept {
    for (CachedStatement& cached : statements_) {
        if (cached.sql == sql) {
            sqlite3_reset(cached.stmt);
            sqlite3_clear_bindings(cached.stmt);
            return cached.stmt;
        }
    }
    for (CachedStatement& cached : statements_) {
        if (cached.sql == nullptr) {
            if (sqlite3_prepare_v3(db_, sql, -1, SQLITE_PREPARE_PERSISTENT, &cached.stmt,
                                   nullptr) != SQLITE_OK) {
                fail("prepare");
                cached = CachedStatement{};
                return nullptr;
            }
            cached.sql = sql;
            return cached.stmt;
        }
    }
    last_error_ = "statement cache full";
    return nullptr;
}

void SqliteAgentStore::reset_all() noexcept {
    for (CachedStatement& cached : statements_) {
        if (cached.stmt != nullptr) {
            sqlite3_reset(cached.stmt);
        }
    }
}

void SqliteAgentStore::record_commit(std::uint64_t elapsed_us) noexcept {
    ++stats_.commits;
    stats_.total_us += elapsed_us;
    if (elapsed_us > stats_.max_us) {
        stats_.max_us = elapsed_us;
    }
}

bool SqliteAgentStore::open(const char* path, int schema_version) noexcept {
    close();
    if (sqlite3_libversion_number() < 3034000) {
        last_error_ = "SQLite 3.34 or newer is required (trigram tokenizer)";
        return false;
    }
    if (sqlite3_open_v2(path, &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                        nullptr) != SQLITE_OK) {
        fail("open");
        close();
        return false;
    }
    // Restrict the file before WAL/SHM files exist; they inherit its mode.
    if (std::strcmp(path, ":memory:") != 0 && ::chmod(path, S_IRUSR | S_IWUSR) != 0) {
        last_error_ = "chmod 0600 failed";
        close();
        return false;
    }
    if (sqlite3_create_function_v2(db_, "uuid7", 0, SQLITE_UTF8, nullptr, uuid7_function,
                                   nullptr, nullptr, nullptr) != SQLITE_OK) {
        fail("register uuid7");
        close();
        return false;
    }
    const bool configured = exec("PRAGMA journal_mode = WAL") &&
                            exec("PRAGMA synchronous = FULL") &&
                            // On Apple platforms fsync() does not flush the
                            // drive cache; F_FULLFSYNC does. Ignored elsewhere.
                            exec("PRAGMA fullfsync = ON") &&
                            exec("PRAGMA checkpoint_fullfsync = ON") &&
                            exec("PRAGMA foreign_keys = ON") &&
                            exec("PRAGMA secure_delete = ON") &&
                            exec("PRAGMA busy_timeout = 0");
    if (!configured || !migrate(schema_version)) {
        close();
        return false;
    }
    return true;
}

bool SqliteAgentStore::migrate(int target_version) noexcept {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "PRAGMA user_version", -1, &stmt, nullptr) != SQLITE_OK) {
        return fail("read schema version");
    }
    int version = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        version = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);

    if (version > kSchemaVersion) {
        last_error_ = "database schema is newer than this build";
        return false;
    }
    // Each step runs in its own transaction; a fresh database walks the same
    // chain as an upgraded one, so every step is exercised by every open.
    if (version < 1 && target_version >= 1) {
        Transaction txn(*this);
        if (!txn.began() || !exec(kSchemaV1) || !exec("PRAGMA user_version = 1")) {
            if (last_error_.find("fts5") != std::string::npos ||
                last_error_.find("tokenizer") != std::string::npos) {
                last_error_ = "SQLite FTS5 with the trigram tokenizer is required";
            }
            return false;
        }
        if (!txn.commit()) {
            return false;
        }
        version = 1;
    }
    if (version < 2 && target_version >= 2) {
        Transaction txn(*this);
        if (!txn.began() || !exec(kSchemaV2) || !exec("PRAGMA user_version = 2") ||
            !txn.commit()) {
            return false;
        }
        version = 2;
    }
    if (version < 3 && target_version >= 3) {
        Transaction txn(*this);
        if (!txn.began() || !exec(kSchemaV3) || !exec("PRAGMA user_version = 3") ||
            !txn.commit()) {
            return false;
        }
        version = 3;
    }
    if (version < 4 && target_version >= 4) {
        Transaction txn(*this);
        if (!txn.began() || !exec(kSchemaV4) || !exec("PRAGMA user_version = 4") ||
            !txn.commit()) {
            return false;
        }
        version = 4;
    }
    if (version < 5 && target_version >= 5) {
        Transaction txn(*this);
        if (!txn.began() || !exec(kSchemaV5) || !exec("PRAGMA user_version = 5") ||
            !txn.commit()) {
            return false;
        }
        version = 5;
    }
    if (version < 6 && target_version >= 6) {
        Transaction txn(*this);
        if (!txn.began() || !exec(kSchemaV6) || !exec("PRAGMA user_version = 6") ||
            !txn.commit()) {
            return false;
        }
        version = 6;
    }
    return true;
}

bool SqliteAgentStore::task_exists(TaskId id, bool& exists) noexcept {
    sqlite3_stmt* stmt = prepare(kTaskExists);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, id);
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        return fail("task lookup");
    }
    exists = rc == SQLITE_ROW;
    return true;
}

bool SqliteAgentStore::count(const char* sql, TaskId task_id, std::int64_t& value) noexcept {
    sqlite3_stmt* stmt = prepare(sql);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, task_id);
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        return fail("count");
    }
    value = sqlite3_column_int64(stmt, 0);
    return true;
}

bool SqliteAgentStore::read_snapshot(sqlite3_stmt* stmt, TaskSnapshot& snapshot) noexcept {
    snapshot = TaskSnapshot{};
    snapshot.id = column_u32(stmt, 0);
    snapshot.status = static_cast<TaskStatus>(sqlite3_column_int(stmt, 1));
    snapshot.updated_at_ms = column_u64(stmt, 4);
    snapshot.turn_count = column_u32(stmt, 5);
    snapshot.sync = static_cast<SyncScope>(sqlite3_column_int(stmt, 6));
    if (!column_text(stmt, 2, snapshot.title) || !column_text(stmt, 3, snapshot.summary)) {
        last_error_ = "stored task text exceeds capacity";
        return false;
    }
    return true;
}

bool SqliteAgentStore::save(const TaskSnapshot& snapshot) noexcept {
    if (db_ == nullptr || snapshot.id == 0) {
        return false;
    }
    Transaction txn(*this);
    if (!txn.began()) {
        return false;
    }
    bool exists = false;
    if (!task_exists(snapshot.id, exists)) {
        return false;
    }
    if (!exists) {
        std::int64_t tasks = 0;
        if (!count(kCountTasks, 0, tasks)) {
            return false;
        }
        if (static_cast<std::size_t>(tasks) >= limits_.tasks_total) {
            last_error_ = "task quota exhausted";
            return false;
        }
    }
    sqlite3_stmt* stmt = prepare(kSaveTask);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, snapshot.id);
    sqlite3_bind_int(stmt, 2, static_cast<int>(snapshot.status));
    sqlite3_bind_text(stmt, 3, snapshot.title.c_str(), static_cast<int>(snapshot.title.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, snapshot.summary.c_str(),
                      static_cast<int>(snapshot.summary.size()), SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 5, as_int64(snapshot.updated_at_ms));
    sqlite3_bind_int64(stmt, 6, snapshot.turn_count);
    sqlite3_bind_int(stmt, 7, static_cast<int>(snapshot.sync));
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        return fail("save task");
    }
    return txn.commit();
}

bool SqliteAgentStore::load(TaskId id, TaskSnapshot& snapshot) noexcept {
    ResetGuard reset(*this);
    if (db_ == nullptr) {
        return false;
    }
    sqlite3_stmt* stmt = prepare(kLoadTask);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, id);
    return sqlite3_step(stmt) == SQLITE_ROW && read_snapshot(stmt, snapshot);
}

bool SqliteAgentStore::list_suspended(TaskSnapshotList& snapshots) noexcept {
    ResetGuard reset(*this);
    snapshots = TaskSnapshotList{};
    if (db_ == nullptr) {
        return false;
    }
    sqlite3_stmt* stmt = prepare(kListSuspended);
    if (stmt == nullptr) {
        return false;
    }
    // One extra row reveals truncation.
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(snapshots.items.size() + 1));
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (snapshots.count == snapshots.items.size()) {
            snapshots.truncated = true;
            break;
        }
        if (!read_snapshot(stmt, snapshots.items[snapshots.count])) {
            return false;
        }
        ++snapshots.count;
    }
    return rc == SQLITE_ROW || rc == SQLITE_DONE ? true : fail("list suspended");
}

bool SqliteAgentStore::allocate_task_id(TaskId& id) noexcept {
    if (db_ == nullptr) {
        return false;
    }
    Transaction txn(*this);
    if (!txn.began()) {
        return false;
    }
    sqlite3_stmt* stmt = prepare(kNextTaskId);
    if (stmt == nullptr || sqlite3_step(stmt) != SQLITE_ROW) {
        return fail("next task id");
    }
    const sqlite3_int64 next = sqlite3_column_int64(stmt, 0);
    if (next <= 0 || next >= static_cast<sqlite3_int64>(UINT32_MAX)) {
        last_error_ = "task id space exhausted";
        return false;
    }
    sqlite3_stmt* update = prepare(kSetNextTaskId);
    if (update == nullptr) {
        return false;
    }
    sqlite3_bind_int64(update, 1, next + 1);
    if (sqlite3_step(update) != SQLITE_DONE || !txn.commit()) {
        return fail("advance task id");
    }
    id = static_cast<TaskId>(next);
    return true;
}

bool SqliteAgentStore::load_active(TaskSnapshot& snapshot, bool& found) noexcept {
    ResetGuard reset(*this);
    found = false;
    if (db_ == nullptr) {
        return false;
    }
    sqlite3_stmt* stmt = prepare(kLoadActive);
    if (stmt == nullptr) {
        return false;
    }
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        return true;
    }
    if (rc != SQLITE_ROW || !read_snapshot(stmt, snapshot)) {
        return fail("load active");
    }
    found = true;
    return true;
}

bool SqliteAgentStore::erase(TaskId id) noexcept {
    if (db_ == nullptr) {
        return false;
    }
    Transaction txn(*this);
    sqlite3_stmt* stmt = txn.began() ? prepare(kTombstoneTask) : nullptr;
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, id);
    sqlite3_bind_int64(stmt, 2, wall_clock_ms());
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        return fail("tombstone task");
    }
    stmt = prepare(kEraseTask);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        return fail("erase task");
    }
    return txn.commit() && purge_deleted();
}

bool SqliteAgentStore::purge_deleted() noexcept {
    reset_all();
    return exec("INSERT INTO archive_fts(archive_fts) VALUES ('optimize')") &&
           exec("PRAGMA wal_checkpoint(TRUNCATE)");
}

bool SqliteAgentStore::recall(TaskId task_id,
                              const Text& query,
                              MemoryContext& context) noexcept {
    ResetGuard reset(*this);
    (void)query;
    bool exists = false;
    if (db_ == nullptr || !task_exists(task_id, exists) || !exists) {
        return false;
    }
    context.recent.clear();
    context.protected_facts.clear();
    context.archive.clear();
    context.recent_truncated = false;

    sqlite3_stmt* stmt = prepare(kRecent);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, task_id);
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(limits_.recent_window));
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        if (!append_entry(context.recent, static_cast<MemoryRole>(sqlite3_column_int(stmt, 0)),
                          sqlite3_column_int(stmt, 1) != 0, text,
                          static_cast<std::size_t>(sqlite3_column_bytes(stmt, 2)))) {
            context.recent_truncated = true;
            break;
        }
    }
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        return fail("recall recent");
    }

    stmt = prepare(kCompacted);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, task_id);
    if (sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_type(stmt, 0) != SQLITE_NULL) {
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (!context.recent.append(text,
                                   static_cast<std::size_t>(sqlite3_column_bytes(stmt, 0)))) {
            context.recent_truncated = true;
        }
    }

    stmt = prepare(kProtected);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, task_id);
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        // A protected fact that does not fit fails recall; never drop one.
        if (!append_entry(context.protected_facts,
                          static_cast<MemoryRole>(sqlite3_column_int(stmt, 0)), true, text,
                          static_cast<std::size_t>(sqlite3_column_bytes(stmt, 2)))) {
            last_error_ = "protected facts exceed MemoryText capacity";
            return false;
        }
    }
    return rc == SQLITE_DONE ? true : fail("recall protected");
}

bool SqliteAgentStore::prune_recent(TaskId task_id) noexcept {
    sqlite3_stmt* stmt = prepare(kLeaveWindow);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, task_id);
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(limits_.recent_window));
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        return fail("prune window");
    }
    stmt = prepare(kDropOutside);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, task_id);
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(limits_.history_per_task));
    return sqlite3_step(stmt) == SQLITE_DONE ? true : fail("drop old rows");
}

bool SqliteAgentStore::remember(TaskId task_id, const MemoryEntry& entry) noexcept {
    if (db_ == nullptr) {
        return false;
    }
    Transaction txn(*this);
    bool exists = false;
    if (!txn.began() || !task_exists(task_id, exists) || !exists) {
        return false;
    }
    std::int64_t value = 0;
    if (entry.protected_fact) {
        if (!count(kCountProtected, task_id, value)) {
            return false;
        }
        if (static_cast<std::size_t>(value) >= limits_.protected_per_task) {
            last_error_ = "protected fact quota exhausted";
            return false;
        }
    }
    const bool archive = entry.retention == RetentionPolicy::archive_allowed;
    if (archive) {
        if (!count(kCountArchive, 0, value)) {
            return false;
        }
        if (static_cast<std::size_t>(value) >= limits_.archive_total) {
            last_error_ = "archive quota exhausted";
            return false;
        }
    }

    sqlite3_stmt* stmt = prepare(kInsertMemory);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, task_id);
    sqlite3_bind_int(stmt, 2, static_cast<int>(entry.role));
    sqlite3_bind_int64(stmt, 3, entry.event_id);
    sqlite3_bind_int64(stmt, 4, as_int64(entry.timestamp_ms));
    sqlite3_bind_int(stmt, 5, entry.importance);
    sqlite3_bind_int(stmt, 6, archive ? 1 : 0);
    sqlite3_bind_int(stmt, 7, entry.protected_fact ? 1 : 0);
    sqlite3_bind_text(stmt, 8, entry.text.c_str(), static_cast<int>(entry.text.size()),
                      SQLITE_STATIC);
    sqlite3_bind_int(stmt, 9, static_cast<int>(entry.sync));
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        return fail("insert memory");
    }
    const sqlite3_int64 seq = sqlite3_last_insert_rowid(db_);

    if (archive) {
        stmt = prepare(kArchiveMemory);
        if (stmt == nullptr) {
            return false;
        }
        sqlite3_bind_int64(stmt, 1, seq);
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            return fail("archive memory");
        }
    }
    return prune_recent(task_id) && txn.commit();
}

bool SqliteAgentStore::archive_before_compression(TaskId task_id) noexcept {
    if (db_ == nullptr) {
        return false;
    }
    Transaction txn(*this);
    bool exists = false;
    if (!txn.began() || !task_exists(task_id, exists) || !exists) {
        return false;
    }
    // archive_allowed rows are archived when remembered; this is the
    // idempotent catch-up (memory_seq is UNIQUE).
    sqlite3_stmt* stmt = prepare(kArchiveTask);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, task_id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        return fail("archive task");
    }
    std::int64_t total = 0;
    if (!count(kCountArchive, 0, total)) {
        return false;
    }
    if (static_cast<std::size_t>(total) > limits_.archive_total) {
        last_error_ = "archive quota exhausted";
        return false;
    }
    return txn.commit();
}

bool SqliteAgentStore::search_archive(TaskId task_id,
                                      const Text& query,
                                      ArchiveResults& results) noexcept {
    ResetGuard reset(*this);
    results = ArchiveResults{};
    bool exists = false;
    if (db_ == nullptr || !task_exists(task_id, exists) || !exists) {
        return false;
    }
    if (query.empty()) {
        return true;
    }
    const int size = static_cast<int>(query.size());
    const auto limit = static_cast<sqlite3_int64>(results.items.size());
    sqlite3_stmt* stmt = nullptr;
    std::string phrase;
    // Trigram indexes need at least three characters; shorter queries scan
    // this task's archive, which the archive quota bounds.
    if (utf8_length(query.c_str(), query.size()) >= 3) {
        phrase = "\"";
        for (std::size_t i = 0; i < query.size(); ++i) {
            phrase += query.c_str()[i];
            if (query.c_str()[i] == '"') {
                phrase += '"';
            }
        }
        phrase += '"';
        stmt = prepare(kSearchFts);
        if (stmt == nullptr) {
            return false;
        }
        sqlite3_bind_text(stmt, 1, phrase.c_str(), static_cast<int>(phrase.size()),
                          SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 2, task_id);
        sqlite3_bind_text(stmt, 3, query.c_str(), size, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 4, limit);
    } else {
        stmt = prepare(kSearchScan);
        if (stmt == nullptr) {
            return false;
        }
        sqlite3_bind_int64(stmt, 1, task_id);
        sqlite3_bind_text(stmt, 2, query.c_str(), size, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 3, limit);
    }
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        ArchiveHit& hit = results.items[results.count];
        hit.id = column_u32(stmt, 0);
        hit.role = static_cast<MemoryRole>(sqlite3_column_int(stmt, 1));
        hit.event_id = column_u32(stmt, 2);
        hit.timestamp_ms = column_u64(stmt, 3);
        hit.invalidated_at_ms =
            sqlite3_column_type(stmt, 5) == SQLITE_NULL ? 0 : column_u64(stmt, 5);
        if (!column_text(stmt, 4, hit.text)) {
            last_error_ = "archived text exceeds capacity";
            return false;
        }
        ++results.count;
    }
    return rc == SQLITE_DONE ? true : fail("search archive");
}

bool SqliteAgentStore::apply_compression(TaskId task_id,
                                         const MemoryText& recent) noexcept {
    if (db_ == nullptr) {
        return false;
    }
    Transaction txn(*this);
    bool exists = false;
    if (!txn.began() || !task_exists(task_id, exists) || !exists) {
        return false;
    }
    sqlite3_stmt* stmt = prepare(kSetCompacted);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, task_id);
    if (recent.empty()) {
        sqlite3_bind_null(stmt, 2);
    } else {
        sqlite3_bind_text(stmt, 2, recent.c_str(), static_cast<int>(recent.size()),
                          SQLITE_STATIC);
    }
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        return fail("store compacted context");
    }
    stmt = prepare(kLogCompaction);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, task_id);
    if (recent.empty()) {
        sqlite3_bind_null(stmt, 2);
    } else {
        sqlite3_bind_text(stmt, 2, recent.c_str(), static_cast<int>(recent.size()),
                          SQLITE_STATIC);
    }
    sqlite3_bind_int64(stmt, 3, wall_clock_ms());
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        return fail("log compaction");
    }
    stmt = prepare(kTrimCompactions);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, task_id);
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(limits_.compactions_per_task));
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        return fail("trim compactions");
    }
    stmt = prepare(kClearWindow);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, task_id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        return fail("clear window");
    }
    stmt = prepare(kDropOutside);
    if (stmt == nullptr) {
        return false;
    }
    sqlite3_bind_int64(stmt, 1, task_id);
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(limits_.history_per_task));
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        return fail("drop compacted rows");
    }
    return txn.commit();
}

bool SqliteAgentStore::erase_task(TaskId task_id) noexcept {
    if (db_ == nullptr) {
        return false;
    }
    Transaction txn(*this);
    if (!txn.began()) {
        return false;
    }
    sqlite3_stmt* tombstone = prepare(kTombstoneRecords);
    if (tombstone == nullptr) {
        return false;
    }
    sqlite3_bind_int64(tombstone, 1, task_id);
    sqlite3_bind_int64(tombstone, 2, wall_clock_ms());
    if (sqlite3_step(tombstone) != SQLITE_DONE) {
        return fail("tombstone records");
    }
    for (const char* sql : {kEraseArchive, kEraseMemory, kEraseCompactions, kClearCompacted,
                             kDeleteTaskUserFacts}) {
        sqlite3_stmt* stmt = prepare(sql);
        if (stmt == nullptr) {
            return false;
        }
        sqlite3_bind_int64(stmt, 1, task_id);
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            return fail("erase task memory");
        }
    }
    return txn.commit() && purge_deleted();
}

FactInvalidation SqliteAgentStore::invalidate_fact(TaskId task_id,
                                                  const Text& match,
                                                  std::uint64_t at_ms) noexcept {
    if (db_ == nullptr) {
        return FactInvalidation::failed;
    }
    if (match.empty()) {
        return FactInvalidation::not_found;
    }
    Transaction txn(*this);
    if (!txn.began()) {
        return FactInvalidation::failed;
    }
    sqlite3_stmt* candidates = prepare(kFactCandidates);
    if (candidates == nullptr) {
        return FactInvalidation::failed;
    }
    sqlite3_bind_int64(candidates, 1, task_id);
    sqlite3_bind_text(candidates, 2, match.c_str(), static_cast<int>(match.size()),
                      SQLITE_STATIC);
    std::int64_t chosen = 0;
    std::size_t containing = 0;
    bool exact = false;
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(candidates)) == SQLITE_ROW) {
        if (sqlite3_column_int(candidates, 1) != 0) {
            chosen = sqlite3_column_int64(candidates, 0);
            exact = true;
            break;
        }
        chosen = sqlite3_column_int64(candidates, 0);
        ++containing;
    }
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        fail("find fact");
        return FactInvalidation::failed;
    }
    if (!exact && containing == 0) {
        return FactInvalidation::not_found;
    }
    if (!exact && containing > 1) {
        return FactInvalidation::ambiguous;
    }
    // Remember the text before the row leaves protected recall.
    std::string fact_text;
    {
        sqlite3_stmt* text_stmt = prepare(kFactText);
        if (text_stmt == nullptr) {
            return FactInvalidation::failed;
        }
        sqlite3_bind_int64(text_stmt, 1, chosen);
        if (sqlite3_step(text_stmt) == SQLITE_ROW) {
            const auto* raw = reinterpret_cast<const char*>(sqlite3_column_text(text_stmt, 0));
            if (raw != nullptr) {
                fact_text.assign(raw, static_cast<std::size_t>(sqlite3_column_bytes(text_stmt, 0)));
            }
        }
        reset_all();
    }
    // Archive first: it finds its copy through the memory row's uuid.
    for (const char* sql : {kInvalidateArchive, kInvalidateMemory}) {
        sqlite3_stmt* stmt = prepare(sql);
        if (stmt == nullptr) {
            return FactInvalidation::failed;
        }
        sqlite3_bind_int64(stmt, 1, chosen);
        sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(at_ms));
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            fail("invalidate fact");
            return FactInvalidation::failed;
        }
    }
    // An invalidated fact leaves the cross-session profile too.
    {
        sqlite3_stmt* del = prepare(kDeleteUserFact);
        if (del == nullptr) {
            return FactInvalidation::failed;
        }
        sqlite3_bind_int64(del, 1, task_id);
        sqlite3_bind_text(del, 2, fact_text.c_str(), static_cast<int>(fact_text.size()),
                          SQLITE_STATIC);
        if (sqlite3_step(del) != SQLITE_DONE) {
            fail("drop user fact");
            return FactInvalidation::failed;
        }
    }
    return txn.commit() ? FactInvalidation::invalidated : FactInvalidation::failed;
}

bool SqliteAgentStore::recall_user_facts(MemoryText& user_facts, bool& truncated) noexcept {
    ResetGuard reset(*this);
    truncated = false;
    user_facts.clear();
    if (db_ == nullptr) {
        return false;
    }
    sqlite3_stmt* profile = prepare(kSelectUserProfile);
    if (profile == nullptr) {
        return false;
    }
    if (sqlite3_step(profile) == SQLITE_ROW) {
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(profile, 0));
        const int size = sqlite3_column_bytes(profile, 0);
        if (text != nullptr && !user_facts.append(text, static_cast<std::size_t>(size))) {
            truncated = true;
        }
    }
    reset_all();
    sqlite3_stmt* facts = prepare(kSelectUserFacts);
    if (facts == nullptr) {
        return false;
    }
    while (sqlite3_step(facts) == SQLITE_ROW) {
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(facts, 0));
        const int size = sqlite3_column_bytes(facts, 0);
        MemoryText line;
        if (text != nullptr) {
            if (!line.append("user: ") || !line.append(text, static_cast<std::size_t>(size)) ||
                !line.append("\n")) {
                truncated = true;
                break;
            }
        }
        // The consolidated profile already mentions this fact.
        if (!user_facts.empty() &&
            user_facts.contains(text != nullptr ? text : "", static_cast<std::size_t>(size))) {
            continue;
        }
        if (!user_facts.append(line.c_str(), line.size())) {
            truncated = true;
            break;
        }
    }
    return true;
}

bool SqliteAgentStore::replace_user_facts(const MemoryText& user_facts) noexcept {
    if (db_ == nullptr) {
        return false;
    }
    Transaction txn(*this);
    if (!txn.began()) {
        return false;
    }
    sqlite3_stmt* stmt = prepare(kUpsertUserProfile);
    if (stmt == nullptr) {
        return false;
    }
    if (user_facts.empty()) {
        stmt = prepare(kDeleteUserProfile);
        if (stmt == nullptr || sqlite3_step(stmt) != SQLITE_DONE) {
            return fail("clear user profile");
        }
    } else {
        if (stmt == nullptr) {
            return false;
        }
        sqlite3_bind_text(stmt, 1, user_facts.c_str(), static_cast<int>(user_facts.size()),
                          SQLITE_STATIC);
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            return fail("store user profile");
        }
        stmt = prepare(kPruneProfileFacts);
        if (stmt == nullptr) {
            return false;
        }
        sqlite3_bind_text(stmt, 1, user_facts.c_str(), static_cast<int>(user_facts.size()),
                          SQLITE_STATIC);
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            return fail("fold user facts");
        }
    }
    return txn.commit();
}

bool SqliteAgentStore::promote_user_fact(TaskId task_id,
                                         const Text& match,
                                         std::uint64_t at_ms) noexcept {
    if (db_ == nullptr || match.empty()) {
        return false;
    }
    Transaction txn(*this);
    bool exists = false;
    if (!txn.began() || !task_exists(task_id, exists) || !exists) {
        return false;
    }
    sqlite3_stmt* candidates = prepare(kFactCandidates);
    if (candidates == nullptr) {
        return false;
    }
    sqlite3_bind_int64(candidates, 1, task_id);
    sqlite3_bind_text(candidates, 2, match.c_str(), static_cast<int>(match.size()),
                      SQLITE_STATIC);
    std::int64_t chosen = 0;
    std::size_t containing = 0;
    bool exact = false;
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(candidates)) == SQLITE_ROW) {
        if (sqlite3_column_int(candidates, 1) != 0) {
            chosen = sqlite3_column_int64(candidates, 0);
            exact = true;
            break;
        }
        chosen = sqlite3_column_int64(candidates, 0);
        ++containing;
    }
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        fail("find fact to promote");
        return false;
    }
    if (!exact && containing != 1) {
        return false;
    }
    std::string fact_text;
    {
        sqlite3_stmt* text_stmt = prepare(kFactText);
        if (text_stmt == nullptr) {
            return false;
        }
        sqlite3_bind_int64(text_stmt, 1, chosen);
        if (sqlite3_step(text_stmt) == SQLITE_ROW) {
            const auto* raw = reinterpret_cast<const char*>(sqlite3_column_text(text_stmt, 0));
            if (raw != nullptr) {
                fact_text.assign(raw, static_cast<std::size_t>(sqlite3_column_bytes(text_stmt, 0)));
            }
        }
        reset_all();
    }
    if (fact_text.empty()) {
        return false;
    }
    sqlite3_stmt* insert = prepare(kPromoteUserFact);
    if (insert == nullptr) {
        return false;
    }
    sqlite3_bind_int64(insert, 1, task_id);
    sqlite3_bind_text(insert, 2, fact_text.c_str(), static_cast<int>(fact_text.size()),
                      SQLITE_STATIC);
    sqlite3_bind_int64(insert, 3, as_int64(at_ms));
    if (sqlite3_step(insert) != SQLITE_DONE) {
        return fail("promote user fact");
    }
    return txn.commit();
}

std::size_t SqliteAgentStore::user_fact_count() noexcept {
    ResetGuard reset(*this);
    std::int64_t value = 0;
    return db_ != nullptr && count(kCountUserFacts, 0, value)
               ? static_cast<std::size_t>(value)
               : 0;
}

std::size_t SqliteAgentStore::archive_size(TaskId task_id) noexcept {
    ResetGuard reset(*this);
    std::int64_t value = 0;
    return db_ != nullptr && count(kCountTaskArchive, task_id, value)
               ? static_cast<std::size_t>(value)
               : 0;
}

bool SqliteAgentStore::device_id(std::array<std::uint8_t, 16>& id) noexcept {
    ResetGuard reset(*this);
    sqlite3_stmt* stmt = db_ != nullptr ? prepare(kDeviceId) : nullptr;
    if (stmt == nullptr || sqlite3_step(stmt) != SQLITE_ROW ||
        sqlite3_column_bytes(stmt, 0) != static_cast<int>(id.size())) {
        return false;
    }
    std::memcpy(id.data(), sqlite3_column_blob(stmt, 0), id.size());
    return true;
}

}  // namespace agent::sqlite
