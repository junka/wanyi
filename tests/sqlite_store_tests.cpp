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

}  // namespace

int main() {
    bool ok = test_parity_with_memory_store();
    ok = test_restart_through_core() && ok;
    ok = test_many_tasks() && ok;
    ok = test_quotas() && ok;
    ok = test_chinese_search() && ok;
    ok = test_crash_durability() && ok;
    ok = test_file_hygiene_and_schema() && ok;
    ok = test_write_latency() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "All SQLite store tests passed\n";
    return 0;
}
