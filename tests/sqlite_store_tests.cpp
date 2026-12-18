// Tests for the durable SQLite store: behavioral parity with the in-memory
// LinuxAgentStore, restart recovery through AgentCore, quotas, Chinese
// archive search, crash durability, file hygiene and write latency.

#include "agent/agent_core.hpp"
#include "agent/basic_rules.hpp"
#include "linux_adapters.hpp"
#include "sqlite_store.hpp"

#include <sqlite3.h>

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

namespace {

using namespace agent;
using agent::sqlite::SqliteAgentStore;
using agent::sqlite::SqliteStoreLimits;

bool expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

// A fresh database path under a per-run temporary directory.
class TempDb {
public:
    TempDb() {
        char pattern[] = "./sqlite_store_test_XXXXXX";
        const char* dir = ::mkdtemp(pattern);
        dir_ = dir != nullptr ? dir : ".";
        path_ = dir_ + "/agent.db";
    }
    ~TempDb() {
        for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
            std::remove((path_ + suffix).c_str());
        }
        ::rmdir(dir_.c_str());
    }
    const char* path() const { return path_.c_str(); }
    std::string read_all() const {
        std::string bytes;
        for (const char* suffix : {"", "-wal"}) {
            std::ifstream in(path_ + suffix, std::ios::binary);
            bytes.append(std::istreambuf_iterator<char>(in), {});
        }
        return bytes;
    }

private:
    std::string dir_;
    std::string path_;
};

MemoryEntry entry(MemoryRole role, const char* text, bool protected_fact = false,
                  bool archive = false, std::uint32_t id = 0) {
    MemoryEntry e;
    e.role = role;
    e.event_id = id;
    e.timestamp_ms = id * 10U;
    e.protected_fact = protected_fact;
    e.retention = archive ? RetentionPolicy::archive_allowed : RetentionPolicy::task_only;
    e.text.assign(text);
    return e;
}

TaskSnapshot task(TaskId id, TaskStatus status, std::uint32_t updated) {
    TaskSnapshot t;
    t.id = id;
    t.status = status;
    t.updated_at_ms = updated;
    t.title.assign("task");
    return t;
}

// Runs one scenario through the store interfaces and returns a transcript,
// so two implementations can be compared byte for byte.
template <typename Store>
std::string run_scenario(Store& store) {
    std::string log;
    auto note_recall = [&](const char* label) {
        MemoryContext c;
        const bool ok = store.recall(1, Text{}, c);
        log += std::string(label) + " ok=" + (ok ? "1" : "0") +
               " truncated=" + (c.recent_truncated ? "1" : "0") + "\nrecent:\n" +
               c.recent.c_str() + "protected:\n" + c.protected_facts.c_str();
    };
    auto note_search = [&](const char* query) {
        Text q;
        q.assign(query);
        ArchiveResults r;
        const bool ok = store.search_archive(1, q, r);
        log += std::string("search '") + query + "' ok=" + (ok ? "1" : "0") +
               " count=" + std::to_string(r.count) + "\n";
        for (std::size_t i = 0; i < r.count; ++i) {
            log += "  #" + std::to_string(r.items[i].id) + " " +
                   std::to_string(static_cast<int>(r.items[i].role)) + " " +
                   r.items[i].text.c_str() + "\n";
        }
    };

    log += store.save(task(1, TaskStatus::active, 5)) ? "save1\n" : "save1 failed\n";
    log += store.save(task(2, TaskStatus::suspended, 3)) ? "save2\n" : "save2 failed\n";
    for (std::uint32_t i = 0; i < 14; ++i) {
        const std::string text = "entry " + std::to_string(i);
        const bool ok = store.remember(
            1, entry(i % 2 == 0 ? MemoryRole::user : MemoryRole::agent, text.c_str(),
                     i % 5 == 0, i % 3 == 0, i));
        log += ok ? "" : "remember " + text + " failed\n";
    }
    log += store.remember(99, entry(MemoryRole::user, "orphan")) ? "orphan stored\n"
                                                                    : "orphan rejected\n";
    note_recall("after 14");
    note_search("entry 1");
    note_search("1");
    note_search("missing");
    note_search("");
    log += store.archive_before_compression(1) ? "archived\n" : "archive failed\n";
    note_search("entry");
    MemoryText compacted;
    compacted.assign("[summary] earlier entries condensed\n");
    log += store.apply_compression(1, compacted) ? "compressed\n" : "compress failed\n";
    note_recall("after compression");
    log += store.remember(1, entry(MemoryRole::user, "after compaction")) ? "" : "late failed\n";
    note_recall("after late entry");
    log += store.erase_task(1) ? "erased\n" : "erase failed\n";
    note_recall("after erase");
    note_search("entry");
    TaskSnapshot t;
    log += store.load(1, t) ? "snapshot kept\n" : "snapshot gone\n";
    return log;
}

bool test_parity_with_memory_store() {
    linux_port::LinuxAgentStore memory;
    TempDb db;
    SqliteAgentStore durable;
    bool ok = expect(durable.open(db.path()), "sqlite store opens");
    const std::string expected = run_scenario(memory);
    const std::string actual = run_scenario(durable);
    ok = expect(expected == actual, "sqlite store behaves exactly like the memory store") && ok;
    if (expected != actual) {
        std::cerr << "--- memory store ---\n" << expected << "--- sqlite store ---\n"
                  << actual;
    }
    return ok;
}

class CapturingOutput final : public IAgentOutput {
public:
    bool publish(const AgentResponse& response) noexcept override {
        last = response;
        ++count;
        errors += response.is_error ? 1U : 0U;
        return true;
    }
    AgentResponse last;
    std::size_t count = 0;
    std::size_t errors = 0;
};

struct Agent {
    linux_port::FixedEventQueue events;
    linux_port::StubTaskRouter router;
    linux_port::ApproxTokenCounter counter;
    linux_port::BoundedExtractiveCompressor compressor;
    BasicSensorRules rules;
    linux_port::StubInferenceEngine inference;
    linux_port::LoopbackNetworkClient network;
    linux_port::DemoToolExecutor tools;
    CapturingOutput output;
    AgentCore core;

    explicit Agent(SqliteAgentStore& store)
        : core(events, store, router, store, counter, &compressor, rules, output,
               &inference, &network, &tools) {}

    bool turn(std::uint32_t id, const char* text,
              TaskRouteHint hint = TaskRouteHint::automatic, TaskId resume = 0,
              bool protected_fact = false) {
        AgentEvent event;
        event.id = id;
        event.timestamp_ms = id * 1000U;
        event.text.assign(text);
        event.task_route_hint = hint;
        event.requested_task_id = resume;
        if (protected_fact) {
            event.protected_fact = true;
            event.importance = 2;
            event.retention = RetentionPolicy::archive_allowed;
        }
        const std::size_t before = output.count;
        if (!events.try_push(event)) {
            return false;
        }
        for (int i = 0; i < 64 && output.count == before; ++i) {
            core.tick();
        }
        return output.count == before + 1 && !output.last.is_error;
    }
};

bool test_restart_through_core() {
    TempDb db;
    bool ok = true;
    {
        SqliteAgentStore store;
        ok = expect(store.open(db.path()), "first process opens the database") && ok;
        Agent agent(store);
        ok = expect(agent.turn(1, "my door code is 4711", TaskRouteHint::automatic, 0, true) &&
                        agent.output.last.task_id == 1,
                    "first task records a protected fact") && ok;
        ok = expect(agent.turn(2, "plan dinner", TaskRouteHint::new_task) &&
                        agent.output.last.task_id == 2,
                    "second task becomes active") && ok;
    }  // process "exits"

    SqliteAgentStore store;
    ok = expect(store.open(db.path()), "second process reopens the database") && ok;
    Agent agent(store);
    ok = expect(agent.core.restore_active_task() && agent.core.tasks().has_active_task() &&
                    agent.core.tasks().active_task().id == 2,
                "the active task survives a restart") && ok;
    ok = expect(agent.turn(3, "add dessert") && agent.output.last.task_id == 2,
                "ordinary input continues the restored task") && ok;
    ok = expect(agent.turn(4, "back to the door", TaskRouteHint::resume_task, 1) &&
                    agent.output.last.task_id == 1 &&
                    std::strstr(agent.inference.last_request().memory.protected_facts.c_str(),
                                "4711") != nullptr,
                "a resumed task brings back its persisted protected fact") && ok;
    ok = expect(agent.turn(5, "new errand", TaskRouteHint::new_task) &&
                    agent.output.last.task_id == 3,
                "task ids continue after a restart instead of colliding") && ok;
    return ok;
}

bool test_many_tasks() {
    TempDb db;
    SqliteAgentStore store;
    bool ok = expect(store.open(db.path()), "store opens");
    Agent agent(store);
    bool all = true;
    for (std::uint32_t i = 1; i <= 20; ++i) {
        all = agent.turn(i, "another task", TaskRouteHint::new_task) && all;
    }
    ok = expect(all && agent.output.errors == 0,
                "twenty tasks never break routing (the old catalog failed past eight)") && ok;
    TaskSnapshotList list;
    ok = expect(store.list_suspended(list) && list.count == kTaskCatalogCapacity &&
                    list.truncated && list.items[0].id == 19 && list.items[7].id == 12,
                "the catalog holds the eight newest suspended tasks and flags the rest") &&
         ok;
    return ok;
}

bool test_quotas() {
    TempDb db;
    SqliteStoreLimits limits;
    limits.recent_window = 3;
    limits.protected_per_task = 2;
    limits.archive_total = 3;
    limits.tasks_total = 2;
    SqliteAgentStore store(limits);
    bool ok = expect(store.open(db.path()), "store opens") &&
              expect(store.save(task(1, TaskStatus::active, 1)) &&
                         store.save(task(2, TaskStatus::suspended, 1)),
                     "two tasks fit");
    ok = expect(!store.save(task(3, TaskStatus::suspended, 1)) &&
                    store.last_error() == "task quota exhausted",
                "the task quota fails instead of evicting") && ok;

    ok = expect(store.remember(1, entry(MemoryRole::user, "p1", true)) &&
                    store.remember(1, entry(MemoryRole::user, "p2", true)) &&
                    !store.remember(1, entry(MemoryRole::user, "p3", true)),
                "the protected-fact quota fails the third fact") && ok;
    ok = expect(store.remember(1, entry(MemoryRole::user, "a1", false, true)) &&
                    store.remember(1, entry(MemoryRole::user, "a2", false, true)) &&
                    store.remember(1, entry(MemoryRole::user, "a3", false, true)) &&
                    !store.remember(1, entry(MemoryRole::user, "a4", false, true)),
                "the archive quota fails the fourth archived record") && ok;
    MemoryContext c;
    ok = expect(store.recall(1, Text{}, c) &&
                    std::strstr(c.recent.c_str(), "a4") == nullptr &&
                    std::strstr(c.protected_facts.c_str(), "p3") == nullptr,
                "a rejected write leaves nothing behind") && ok;
    ok = expect(std::strcmp(c.recent.c_str(),
                            "[recent] user: a3\n[recent] user: a2\n[recent] user: a1\n") == 0 &&
                    std::strcmp(c.protected_facts.c_str(),
                                "[protected] user: p1\n[protected] user: p2\n") == 0,
                "the recent window keeps three rows while protected facts stay") && ok;
    return ok;
}

bool test_chinese_search() {
    TempDb db;
    SqliteAgentStore store;
    bool ok = expect(store.open(db.path()), "store opens") &&
              expect(store.save(task(1, TaskStatus::active, 1)), "task saved");
    ok = expect(store.remember(1, entry(MemoryRole::user, "我的储物柜密码是4721", false, true)) &&
                    store.remember(1, entry(MemoryRole::user, "Locker is in \"Hall B\"", false,
                                            true)),
                "archived records stored") && ok;
    auto hits = [&](const char* query) {
        Text q;
        q.assign(query);
        ArchiveResults r;
        return store.search_archive(1, q, r) ? static_cast<int>(r.count) : -1;
    };
    ok = expect(hits("储物柜") == 1, "a three-character Chinese substring hits via FTS") && ok;
    ok = expect(hits("密码") == 1, "a two-character query falls back to a scan") && ok;
    ok = expect(hits("是4721") == 1 && hits("4721") == 1, "mixed-script substrings hit") && ok;
    ok = expect(hits("Locker") == 1 && hits("locker") == 0,
                "matching is exact and case-sensitive, like the memory store") && ok;
    ok = expect(hits("\"Hall B\"") == 1 && hits("\"Hall C") == 0,
                "quotes in queries are matched literally") && ok;
    ok = expect(hits("柜子") == 0, "non-substrings miss") && ok;
    return ok;
}

bool test_crash_durability() {
    TempDb db;
    const pid_t child = ::fork();
    if (child == 0) {
        SqliteAgentStore store;
        const bool ok = store.open(db.path()) && store.save(task(1, TaskStatus::active, 1)) &&
                        store.remember(1, entry(MemoryRole::user, "survives the crash", false,
                                                true));
        ::_exit(ok ? 0 : 1);  // no close, no destructors
    }
    int status = 0;
    ::waitpid(child, &status, 0);
    bool ok = expect(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                     "child wrote and exited without closing");
    SqliteAgentStore store;
    Text q;
    q.assign("survives");
    ArchiveResults r;
    ok = expect(store.open(db.path()) && store.search_archive(1, q, r) && r.count == 1,
                "a record whose remember() returned is present after the process dies") && ok;
    return ok;
}

bool test_multiple_active_tasks_persist() {
    TempDb db;
    SqliteAgentStore store;
    bool ok = expect(store.open(db.path()), "store opens");
    TaskStack stack(store);
    const TaskId live[] = {1, 2};
    for (TaskId id = 1; id <= 3; ++id) {
        TaskRouteDecision d;
        d.action = TaskRouteAction::resume_task;
        d.task_id = id;
        AgentEvent event;
        event.id = id;
        event.timestamp_ms = id * 1000U;
        event.text.assign("go");
        if (id == 1) {
            ok = expect(store.save(task(1, TaskStatus::suspended, 100)), "task 1 seeded") && ok;
        } else if (id == 2) {
            ok = expect(store.save(task(2, TaskStatus::suspended, 200)), "task 2 seeded") && ok;
        } else {
            ok = expect(store.save(task(3, TaskStatus::suspended, 300)), "task 3 seeded") && ok;
        }
        TaskId bound = 0;
        ok = expect(stack.apply_route(d, event, live, 2, bound) && bound == id,
                    "task resumed") && ok;
    }
    ok = expect(stack.is_active(1) && stack.is_active(2) && stack.is_active(3),
                "three live turns keep three active tasks in the store") && ok;
    TaskSnapshot stored;
    ok = expect(store.load(1, stored) && stored.status == TaskStatus::active &&
                    store.load(2, stored) && stored.status == TaskStatus::active &&
                    store.load(3, stored) && stored.status == TaskStatus::active,
                "each active snapshot is readable after the schema v5 upgrade") && ok;
    return ok;
}

bool test_file_hygiene_and_schema() {
    TempDb db;
    bool ok = true;
    {
        SqliteAgentStore store;
        ok = expect(store.open(db.path()), "store opens") && ok;
        struct stat info {};
        ok = expect(::stat(db.path(), &info) == 0 && (info.st_mode & 0777) == 0600,
                    "the database file is private (0600)") && ok;

        ok = expect(store.save(task(1, TaskStatus::active, 1)) &&
                        store.remember(1, entry(MemoryRole::user, "SECRET-PASSPHRASE-91",
                                                true, true)),
                    "secret recorded") && ok;
        ok = expect(db.read_all().find("SECRET-PASSPHRASE-91") != std::string::npos,
                    "the secret is on disk before erasure (sanity check)") && ok;
        ok = expect(store.erase_task(1) && store.erase(1), "erase succeeds") && ok;
        ok = expect(db.read_all().find("SECRET-PASSPHRASE-91") == std::string::npos,
                    "erased text is gone from the database and WAL files") && ok;
    }

    sqlite3* raw = nullptr;
    sqlite3_open(db.path(), &raw);
    sqlite3_exec(raw, "PRAGMA user_version = 99", nullptr, nullptr, nullptr);
    sqlite3_close(raw);
    SqliteAgentStore newer;
    ok = expect(!newer.open(db.path()) &&
                    newer.last_error() == "database schema is newer than this build",
                "a database from a newer build is refused, not misread") && ok;
    return ok;
}

bool test_write_latency() {
    TempDb db;
    SqliteAgentStore store;
    bool ok = expect(store.open(db.path()) && store.save(task(1, TaskStatus::active, 1)),
                     "store opens");
    const std::uint64_t before = store.write_stats().commits;
    const std::uint64_t before_total = store.write_stats().total_us;
    for (std::uint32_t i = 0; i < 200; ++i) {
        ok = store.remember(1, entry(MemoryRole::user, "latency probe", false, i % 2 == 0, i)) &&
             ok;
    }
    const auto& stats = store.write_stats();
    const std::uint64_t commits = stats.commits - before;
    std::cout << "remember() commit latency over " << commits << " writes: avg "
              << (stats.total_us - before_total) / (commits == 0 ? 1 : commits)
              << " us, max " << stats.max_us << " us (WAL, synchronous=FULL, fullfsync)\n";
    return expect(ok && commits == 200, "every write commits once") && ok;
}

// Read-only inspection through a second connection (WAL allows it).
class Inspect {
public:
    explicit Inspect(const char* path) {
        sqlite3_open_v2(path, &db_, SQLITE_OPEN_READONLY, nullptr);
    }
    ~Inspect() { sqlite3_close(db_); }
    std::int64_t integer(const char* sql) {
        sqlite3_stmt* stmt = nullptr;
        std::int64_t value = -1;
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK &&
            sqlite3_step(stmt) == SQLITE_ROW) {
            value = sqlite3_column_int64(stmt, 0);
        }
        sqlite3_finalize(stmt);
        return value;
    }

private:
    sqlite3* db_ = nullptr;
};

bool test_upgrade_from_v1() {
    TempDb db;
    bool ok = true;
    {
        SqliteAgentStore v1;
        ok = expect(v1.open(db.path(), 1), "a v1 database can be created for the test") && ok;
    }
    sqlite3* raw = nullptr;
    sqlite3_open(db.path(), &raw);
    const char* seed =
        "INSERT INTO tasks(id, status, title, summary, updated_at_ms, turn_count) "
        "VALUES (1, 0, 'legacy', '', 1000, 3);"
        "INSERT INTO memory(task_id, role, event_id, timestamp_ms, importance, retention, "
        "protected, text) VALUES (1, 0, 1, 1000, 0, 1, 0, 'legacy fact');"
        "INSERT INTO archive(task_id, memory_seq, role, event_id, timestamp_ms, text) "
        "VALUES (1, 1, 0, 1, 1000, 'legacy fact');";
    ok = expect(sqlite3_exec(raw, seed, nullptr, nullptr, nullptr) == SQLITE_OK,
                "v1 rows seeded") && ok;
    sqlite3_close(raw);

    std::array<std::uint8_t, 16> device{};
    std::array<std::uint8_t, 16> again{};
    {
        SqliteAgentStore store;
        ok = expect(store.open(db.path()), "a v1 database upgrades on open") && ok;
        ok = expect(store.device_id(device), "the upgrade creates a device id") && ok;
        TaskSnapshot legacy;
        Text q;
        q.assign("legacy");
        ArchiveResults hits;
        ok = expect(store.load(1, legacy) && legacy.title.equals("legacy") &&
                        legacy.sync == SyncScope::local_only &&
                        store.search_archive(1, q, hits) && hits.count == 1 &&
                        store.remember(1, entry(MemoryRole::user, "after upgrade")),
                    "upgraded data stays readable and writable, defaulting to local_only") &&
             ok;
    }
    Inspect inspect(db.path());
    ok = expect(inspect.integer("PRAGMA user_version") == 6, "schema is now v6") && ok;
    ok = expect(inspect.integer("SELECT COUNT(*) FROM user_facts") == 0 &&
                    inspect.integer("SELECT COUNT(*) FROM user_profile") == 0,
                "the upgrade adds empty cross-session user memory tables") && ok;
    ok = expect(inspect.integer("SELECT COUNT(*) FROM compactions") == 0,
                "the upgrade adds an empty compaction log") && ok;
    ok = expect(inspect.integer("SELECT COUNT(*) FROM memory WHERE invalidated_at_ms IS NOT NULL") ==
                        0 &&
                    inspect.integer(
                        "SELECT COUNT(*) FROM archive WHERE invalidated_at_ms IS NOT NULL") == 0,
                "upgraded records are all still valid") && ok;
    ok = expect(inspect.integer("SELECT COUNT(*) FROM tasks WHERE length(uuid) = 16") == 1 &&
                    inspect.integer("SELECT COUNT(*) FROM memory WHERE length(uuid) <> 16 "
                                    "OR uuid IS NULL") == 0 &&
                    inspect.integer("SELECT COUNT(*) FROM archive a JOIN memory m "
                                    "ON a.memory_seq = m.seq WHERE a.uuid = m.uuid") == 1,
                "existing rows are backfilled; an archive copy keeps its record's uuid") && ok;
    ok = expect(inspect.integer("SELECT COUNT(*) FROM memory WHERE "
                                "substr(hex(uuid), 13, 1) = '7' AND "
                                "substr(hex(uuid), 17, 1) IN ('8','9','A','B')") == 2,
                "uuids are version 7 with the RFC variant") && ok;
    {
        SqliteAgentStore store;
        ok = expect(store.open(db.path()) && store.device_id(again) && again == device,
                    "the device id is stable across opens") && ok;
    }
    return ok;
}

bool test_sync_scope_and_tombstones() {
    TempDb db;
    SqliteAgentStore store;
    bool ok = expect(store.open(db.path()), "store opens");
    Agent agent(store);

    AgentEvent cloud_fact;
    cloud_fact.id = 1;
    cloud_fact.timestamp_ms = 1000;
    cloud_fact.text.assign("shared shopping list");
    cloud_fact.sync = SyncScope::cloud;
    cloud_fact.retention = RetentionPolicy::archive_allowed;
    agent.events.try_push(cloud_fact);
    for (int i = 0; i < 16; ++i) {
        agent.core.tick();
    }
    ok = expect(agent.output.count == 1 && !agent.output.last.is_error,
                "a cloud-scoped turn completes") && ok;
    ok = expect(agent.turn(2, "private note"), "a local turn completes") && ok;

    {
        Inspect inspect(db.path());
        ok = expect(inspect.integer("SELECT sync_scope FROM tasks WHERE id = 1") == 1,
                    "a task inherits the cloud opt-in of the event that created it") && ok;
        ok = expect(inspect.integer("SELECT COUNT(*) FROM memory WHERE sync_scope = 1") == 2 &&
                        inspect.integer("SELECT COUNT(*) FROM memory WHERE sync_scope = 0") == 2,
                    "each record carries its own event's scope (user and agent entries)") &&
             ok;
        ok = expect(inspect.integer("SELECT COUNT(*) FROM archive WHERE sync_scope = 1") == 2,
                    "archive copies keep the record's scope") && ok;
    }

    ok = expect(agent.core.set_task_sync_scope(1, SyncScope::local_only), "opt out") && ok;
    TaskSnapshot snapshot;
    ok = expect(store.load(1, snapshot) && snapshot.sync == SyncScope::local_only &&
                    agent.core.tasks().active_task().sync == SyncScope::local_only,
                "set_task_sync_scope persists and updates the active copy") && ok;

    std::int64_t records = 0;
    {
        Inspect inspect(db.path());
        records = inspect.integer("SELECT COUNT(*) FROM memory WHERE task_id = 1");
    }
    ok = expect(agent.core.erase_task(1), "erase succeeds") && ok;
    {
        Inspect inspect(db.path());
        ok = expect(inspect.integer("SELECT COUNT(*) FROM sync_tombstones WHERE entity = 1") ==
                            1 &&
                        inspect.integer("SELECT COUNT(*) FROM sync_tombstones WHERE entity = 2") ==
                            records &&
                        inspect.integer("SELECT MIN(erased_at_ms) FROM sync_tombstones") >
                            1700000000000LL,
                    "erasure leaves wall-clock tombstones for the task and each record") && ok;
    }

    sqlite3* raw = nullptr;
    sqlite3_open(db.path(), &raw);
    const int rc = sqlite3_exec(raw,
                                "INSERT INTO tasks(id, status, title, summary, updated_at_ms, "
                                "turn_count) VALUES (50, 1, 'x', '', 1, 0)",
                                nullptr, nullptr, nullptr);
    sqlite3_close(raw);
    ok = expect(rc != SQLITE_OK, "rows without a uuid are rejected") && ok;
    return ok;
}

}  // namespace

bool test_fact_role() {
    TempDb db;
    SqliteAgentStore store;
    bool ok = expect(store.open(db.path()), "store opens") &&
              expect(store.save(task(1, TaskStatus::active, 1)), "task saved");
    ok = expect(store.remember(1, entry(MemoryRole::fact, "likes green tea", true, true, 3)),
                "a model-kept fact is stored") && ok;
    store.close();
    ok = expect(store.open(db.path()), "store reopens") && ok;
    MemoryContext context;
    Text q;
    q.assign("tea");
    ArchiveResults hits;
    ok = expect(store.recall(1, Text{}, context) &&
                    std::string(context.protected_facts.c_str()).find("fact: likes green tea") !=
                        std::string::npos,
                "the fact role survives a restart and renders as fact:") && ok;
    ok = expect(store.search_archive(1, q, hits) && hits.count == 1 &&
                    hits.items[0].role == MemoryRole::fact,
                "an archived fact keeps its role") && ok;
    return ok;
}

bool test_invalidate_fact() {
    TempDb db;
    SqliteAgentStore store;
    bool ok = expect(store.open(db.path()), "store opens") &&
              expect(store.save(task(1, TaskStatus::active, 1)), "task saved");
    ok = expect(store.remember(1, entry(MemoryRole::fact, "lives in Paris", true, true, 1)) &&
                    store.remember(1, entry(MemoryRole::fact, "lives in Paris suburbs", true,
                                            false, 2)) &&
                    store.remember(1, entry(MemoryRole::user, "allergic to peanuts", true,
                                            false, 3)),
                "facts stored") && ok;
    auto invalidate = [&](const char* match, std::uint64_t at) {
        Text m;
        m.assign(match);
        return store.invalidate_fact(1, m, at);
    };
    ok = expect(invalidate("Berlin", 9) == FactInvalidation::not_found,
                "no fact contains the text") && ok;
    ok = expect(invalidate("lives in", 9) == FactInvalidation::ambiguous,
                "two facts contain the text and neither equals it") && ok;
    ok = expect(invalidate("lives in Paris", 5000) == FactInvalidation::invalidated,
                "an exact match wins over a longer fact containing it") && ok;
    store.close();
    ok = expect(store.open(db.path()), "store reopens") && ok;
    MemoryContext context;
    ok = expect(store.recall(1, Text{}, context), "recall works") && ok;
    const std::string facts = context.protected_facts.c_str();
    ok = expect(facts.find("fact: lives in Paris\n") == std::string::npos &&
                    facts.find("lives in Paris suburbs") != std::string::npos &&
                    facts.find("allergic to peanuts") != std::string::npos,
                "only the invalidated fact leaves protected recall, across a restart") && ok;
    Text q;
    q.assign("Paris");
    ArchiveResults hits;
    ok = expect(store.search_archive(1, q, hits) && hits.count == 1 &&
                    hits.items[0].invalidated_at_ms == 5000 &&
                    hits.items[0].text.equals("lives in Paris"),
                "the archive keeps the fact as history with its invalidation time") && ok;
    ok = expect(invalidate("lives in Paris", 6000) == FactInvalidation::invalidated &&
                    store.recall(1, Text{}, context) &&
                    std::string(context.protected_facts.c_str()).find("suburbs") ==
                        std::string::npos,
                "with the exact match gone the remaining containing fact is unique") && ok;
    ok = expect(invalidate("peanuts", 7000) == FactInvalidation::invalidated,
                "user-protected facts can be invalidated too") && ok;

    // Invalidation frees the protected quota slot.
    SqliteStoreLimits limits;
    limits.protected_per_task = 1;
    TempDb small_db;
    SqliteAgentStore small(limits);
    Text first;
    first.assign("first");
    ok = expect(small.open(small_db.path()) && small.save(task(1, TaskStatus::active, 1)) &&
                    small.remember(1, entry(MemoryRole::fact, "first", true, false, 1)) &&
                    !small.remember(1, entry(MemoryRole::fact, "second", true, false, 2)) &&
                    small.invalidate_fact(1, first, 1) == FactInvalidation::invalidated &&
                    small.remember(1, entry(MemoryRole::fact, "second", true, false, 3)),
                "an invalidated fact no longer counts against the protected quota") && ok;
    return ok;
}

bool test_compaction_log_and_history() {
    MemoryText compacted;
    compacted.assign("summary of ten turns");
    auto fill = [](SqliteAgentStore& store, int from, int to) {
        bool ok = true;
        for (int i = from; i < to; ++i) {
            const std::string text = "turn " + std::to_string(i);
            ok = store.remember(1, entry(MemoryRole::user, text.c_str(), false, false,
                                         static_cast<std::uint32_t>(i))) &&
                 ok;
        }
        return ok;
    };

    // Default: compaction is logged, and compacted rows are dropped at once.
    TempDb db;
    {
        SqliteAgentStore store;
        bool ok = expect(store.open(db.path()) && store.save(task(1, TaskStatus::active, 1)) &&
                             fill(store, 1, 11) &&
                             store.remember(1, entry(MemoryRole::user, "keep me", true, false, 11)),
                         "rows stored");
        ok = expect(store.apply_compression(1, compacted), "compaction applied") && ok;
        if (!ok) {
            return false;
        }
    }
    bool ok = true;
    {
        Inspect inspect(db.path());
        ok = expect(inspect.integer("SELECT COUNT(*) FROM compactions WHERE task_id = 1 AND "
                                    "compacted_recent = 'summary of ten turns' AND at_ms > 0") ==
                            1 &&
                        inspect.integer("SELECT through_seq FROM compactions") ==
                            inspect.integer("SELECT MAX(seq) FROM memory"),
                    "a compaction is logged with the rows it covered and its output") && ok;
        ok = expect(inspect.integer("SELECT COUNT(*) FROM memory WHERE protected = 0") == 0 &&
                        inspect.integer("SELECT COUNT(*) FROM memory WHERE protected = 1") == 1,
                    "by default compacted rows are dropped and protected ones kept") && ok;
    }

    // With history retention the verbatim rows outlive the compaction.
    SqliteStoreLimits limits;
    limits.history_per_task = 4;
    limits.compactions_per_task = 2;
    TempDb kept_db;
    SqliteAgentStore kept(limits);
    ok = expect(kept.open(kept_db.path()) && kept.save(task(1, TaskStatus::active, 1)) &&
                    fill(kept, 1, 11) && kept.apply_compression(1, compacted) &&
                    kept.apply_compression(1, compacted) && fill(kept, 11, 13) &&
                    kept.apply_compression(1, compacted),
                "history store runs three compactions") && ok;
    MemoryContext context;
    ok = expect(kept.recall(1, Text{}, context) &&
                    std::string(context.recent.c_str()).find("turn 10") == std::string::npos &&
                    std::string(context.recent.c_str()).find("summary of ten turns") !=
                        std::string::npos,
                "recall still shows the compacted context, not the kept history") && ok;
    {
        Inspect inspect(kept_db.path());
        ok = expect(inspect.integer("SELECT COUNT(*) FROM memory WHERE in_recent = 0") == 4 &&
                        inspect.integer("SELECT MIN(event_id) FROM memory") == 9,
                    "the newest history_per_task rows are kept verbatim") && ok;
        ok = expect(inspect.integer("SELECT COUNT(*) FROM compactions") == 2,
                    "the compaction log is bounded per task") && ok;
    }
    ok = expect(kept.erase_task(1), "erase task") && ok;
    {
        Inspect inspect(kept_db.path());
        ok = expect(inspect.integer("SELECT COUNT(*) FROM compactions") == 0 &&
                        inspect.integer("SELECT COUNT(*) FROM memory") == 0,
                    "erasing a task erases its history and compaction log") && ok;
    }
    return ok;
}

bool test_user_facts() {
    TempDb db;
    SqliteAgentStore store;
    bool ok = expect(store.open(db.path()), "store opens") &&
              expect(store.save(task(1, TaskStatus::active, 1)) &&
                         store.save(task(2, TaskStatus::suspended, 1)),
                     "two tasks saved");
    Text tea;
    tea.assign("likes green tea");
    Text door;
    door.assign("door code 4711");
    ok = expect(store.remember(1, entry(MemoryRole::fact, "likes green tea", true, true, 1)) &&
                    store.remember(1, entry(MemoryRole::fact, "door code 4711", true, true, 2)),
                "facts remembered") && ok;
    ok = expect(store.promote_user_fact(1, tea, 100) &&
                    store.promote_user_fact(1, tea, 101) &&
                    store.promote_user_fact(1, door, 102) &&
                    store.user_fact_count() == 2,
                "promoted facts are deduplicated by text") && ok;

    // A second task sees the promoted user facts, but not task 1's own recall.
    MemoryText facts;
    bool truncated = true;
    ok = expect(store.recall_user_facts(facts, truncated) && !truncated &&
                    std::string(facts.c_str()).find("user: likes green tea") !=
                        std::string::npos &&
                    std::string(facts.c_str()).find("user: door code 4711") !=
                        std::string::npos,
                "recall_user_facts returns promoted facts across tasks") && ok;

    // Restart keeps them.
    store.close();
    ok = expect(store.open(db.path()), "reopens") && ok;
    facts = MemoryText{};
    ok = expect(store.recall_user_facts(facts, truncated) &&
                    std::string(facts.c_str()).find("likes green tea") != std::string::npos,
                "user facts survive a restart") && ok;

    // Consolidation replaces the profile and folds contained facts.
    MemoryText profile;
    profile.assign("user: likes green tea and jasmine\nuser: lives in Berlin\n");
    ok = expect(store.replace_user_facts(profile) &&
                    store.recall_user_facts(facts, truncated) &&
                    std::string(facts.c_str()).find("likes green tea and jasmine") !=
                        std::string::npos &&
                    std::string(facts.c_str()).find("door code 4711") != std::string::npos,
                "the profile comes first and keeps un-folded facts") && ok;
    ok = expect(store.user_fact_count() == 1, "a fact contained in the profile is folded away") && ok;

    // Invalidation removes the promoted copy.
    ok = expect(store.invalidate_fact(1, door, 200) == FactInvalidation::invalidated &&
                    store.user_fact_count() == 0 &&
                    store.recall_user_facts(facts, truncated) &&
                    std::string(facts.c_str()).find("door code 4711") == std::string::npos,
                "invalidating a fact drops its cross-session copy") && ok;

    ok = expect(store.erase_task(1), "erase task") && ok;
    return ok;
}

int main() {
    bool ok = test_parity_with_memory_store();
    ok = test_restart_through_core() && ok;
    ok = test_many_tasks() && ok;
    ok = test_quotas() && ok;
    ok = test_chinese_search() && ok;
    ok = test_crash_durability() && ok;
    ok = test_multiple_active_tasks_persist() && ok;
    ok = test_file_hygiene_and_schema() && ok;
    ok = test_write_latency() && ok;
    ok = test_upgrade_from_v1() && ok;
    ok = test_sync_scope_and_tombstones() && ok;
    ok = test_fact_role() && ok;
    ok = test_invalidate_fact() && ok;
    ok = test_compaction_log_and_history() && ok;
    ok = test_user_facts() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "All SQLite store tests passed\n";
    return 0;
}
