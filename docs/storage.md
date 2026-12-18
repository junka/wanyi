# 存储机制设计（SQLite）

状态：**已实现**（`platform/sqlite/`，测试 `tests/sqlite_store_tests.cpp`）。本文定义任务快照与任务记忆的持久化方案，以及为此做的核心接口调整。实现相对初稿的调整见 §13；写入延迟预算仍待定（§7）。

## 1. 目标与非目标

目标：

- 任务快照、近期记忆、受保护事实、归档在进程重启/掉电后保留，启动可恢复到上次的活跃任务。
- 保持现有契约：`archive_allowed` 记录在 `remember()` 返回前可靠提交；受保护事实不因环形覆盖丢失；容量不足时**失败而不静默淘汰**。
- `agent_core` 仍零依赖：SQLite 只出现在 `platform/sqlite/` adapter 中，与 `platform/claude/` 一样可选构建。
- 主机平台（macOS/Linux/SoC Linux/Android/iOS）共用一份实现。

非目标（本期不做）：

- MCU/RTOS 上的持久化。那里不用 SQLite，按 [porting.md](porting.md) 用 flash KV 自行实现接口，或把记忆委托给手机/网关。
- 语义/向量检索、跨任务聊天记录检索（跨会话的**用户事实**已实现，见 §6 的 Schema v6；那是用户画像，不是跨任务全文检索）。
- 多进程共享同一数据库。

## 2. 现状中会被持久化放大的问题

内存版 `LinuxAgentStore` 最多 8 个任务，以下问题被这个上限掩盖；换成持久存储后任务会持续累积，它们会直接变成故障：

| # | 问题 | 位置 | 持久化后的后果 |
| --- | --- | --- | --- |
| P1 | `list_snapshots()` 返回**全部**任务，超过 `kTaskCatalogCapacity`(8) 即失败；`build_route_request()` 随之失败 | `src/task_stack.cpp:24` | 第 9 个任务产生后，**每一轮**文本 turn 都报 `task snapshot operation failed` |
| P2 | `allocate_id()` 从 `active+1`（无活跃任务时从 1）起最多试 9 个 id | `src/task_stack.cpp:214` | 重启后 id 1..9 已被占用即无法新建任务 |
| P3 | 启动时不知道哪个任务是活跃的；`TaskStack` 只提供 `restore(id)` | `TaskStack` | 重启后丢失活跃任务，下一轮新建任务 |
| P4 | `AgentEvent::id`、bridge 的 `next_memory_id_` 每次进程启动从 1 开始 | demo、`RealtimeAgentBridge` | 不能用 `(task, event_id, role)` 做跨重启去重键，否则新记录被误判为重复 |
| P5 | `ITaskMemory` 要求 tick 期间操作有界、非阻塞，同时要求 `archive_allowed` 落盘后才返回 | `platform.hpp` | 持久写必然有 fsync；需要明确延迟预算或改为异步写接口 |
| P6 | 无删除/擦除接口；`TaskStatus::completed` 没有任何代码设置 | 接口 | 数据只增不减，也无法响应“删除我的数据” |

## 3. 分层

```text
agent_core（零依赖） ── ITaskSnapshotStore / ITaskMemory ──┬─ LinuxAgentStore   内存验证实现（保留，测试用）
                                                          ├─ SqliteAgentStore  platform/sqlite，主机平台
                                                          └─ MCU 自行实现       flash KV 或远端委托
```

`SqliteAgentStore` 同时实现两个接口（与 `LinuxAgentStore` 相同），持有**一个**连接，只在驱动 `AgentCore::tick()` 的那个线程上使用。`RealtimeAgentBridge` 必须在同一线程上 `pump()`，或由应用层串行化。

## 4. Schema（v1）

```sql
PRAGMA journal_mode = WAL;        -- 读写不互斥，提交只追加 WAL
PRAGMA synchronous = FULL;        -- 每次提交 fsync WAL，满足“返回前落盘”
PRAGMA fullfsync = ON;            -- Apple 平台 fsync 不刷盘缓存，需 F_FULLFSYNC；其他平台忽略
PRAGMA checkpoint_fullfsync = ON;
PRAGMA secure_delete = ON;
PRAGMA foreign_keys = ON;
PRAGMA busy_timeout = 0;          -- 单连接，不应出现 BUSY；出现即失败，不在 tick 中等待
PRAGMA user_version = 1;          -- schema 版本，迁移按版本号顺序执行

CREATE TABLE meta (
  key   TEXT PRIMARY KEY,
  value INTEGER NOT NULL
);                                 -- next_task_id：单调递增，永不复用

CREATE TABLE tasks (
  id               INTEGER PRIMARY KEY,   -- TaskId
  status           INTEGER NOT NULL,      -- 0 active / 1 suspended / 2 completed
  title            TEXT    NOT NULL,
  summary          TEXT    NOT NULL,
  updated_at_ms    INTEGER NOT NULL,
  turn_count       INTEGER NOT NULL,
  compacted_recent TEXT                   -- apply_compression() 的结果；NULL 表示无
);
CREATE INDEX tasks_by_status ON tasks(status, updated_at_ms DESC);

CREATE TABLE memory (
  seq          INTEGER PRIMARY KEY AUTOINCREMENT,  -- 全局顺序，永不复用（解决 P4）
  task_id      INTEGER NOT NULL REFERENCES tasks(id) ON DELETE CASCADE,
  role         INTEGER NOT NULL,
  event_id     INTEGER NOT NULL,                   -- 仅作诊断，不作唯一键
  timestamp_ms INTEGER NOT NULL,
  importance   INTEGER NOT NULL,
  retention    INTEGER NOT NULL,                   -- 0 task_only / 1 archive_allowed
  protected    INTEGER NOT NULL,
  text         TEXT    NOT NULL,
  in_recent    INTEGER NOT NULL DEFAULT 1          -- 压缩后置 0（已并入 compacted_recent）
);
CREATE INDEX memory_recent    ON memory(task_id, in_recent, seq DESC);
CREATE INDEX memory_protected ON memory(task_id, seq) WHERE protected = 1;

CREATE TABLE archive (
  id           INTEGER PRIMARY KEY,                -- ArchiveId
  task_id      INTEGER NOT NULL REFERENCES tasks(id) ON DELETE CASCADE,
  memory_seq   INTEGER UNIQUE REFERENCES memory(seq) ON DELETE SET NULL,  -- 同一记录只归档一次
  role         INTEGER NOT NULL,
  event_id     INTEGER NOT NULL,
  timestamp_ms INTEGER NOT NULL,
  text         TEXT    NOT NULL
);
CREATE INDEX archive_by_task ON archive(task_id, id);

-- 子串检索：trigram 分词支持中文任意 3 字符以上子串（本机 SQLite 3.51 已验证）
CREATE VIRTUAL TABLE archive_fts USING fts5(
  text, content = 'archive', content_rowid = 'id',
  tokenize = 'trigram case_sensitive 1');   -- 与内存版一致：精确、区分大小写
-- 由 INSERT/DELETE 触发器同步 archive_fts（external content 表的标准写法）
```

只存文本与元数据，**不存原始音视频**，与 bridge 的现有规则一致。

### Schema v2（云同步预留，已实现）

v2 为 [cloud-sync.md](cloud-sync.md) §9 预留身份与许可字段，迁移在打开时自动执行（全新库也依次经过 v1→v2，迁移代码每次打开都被执行）：

```sql
-- tasks / memory / archive 各增加：
uuid       BLOB     -- UUIDv7，唯一索引；插入时由 uuid7() 生成，迁移时回填
sync_scope INTEGER NOT NULL DEFAULT 0   -- 0 local_only / 1 cloud
-- archive 行是记忆记录的副本，沿用来源记录的 uuid 与 sync_scope。
-- BEFORE INSERT 触发器拒绝 uuid 为 NULL 的行。

CREATE TABLE identity (key TEXT PRIMARY KEY, value BLOB NOT NULL);
-- ('device_id', randomblob(16))：本库的稳定设备身份

CREATE TABLE sync_tombstones (uuid BLOB PRIMARY KEY, entity INTEGER NOT NULL,
                              erased_at_ms INTEGER NOT NULL);
-- erase() 写任务墓碑（entity 1），erase_task() 写每条记录的墓碑（entity 2）
```

`uuid7()` 是在每个连接上注册的 SQL 函数：48 位 Unix 毫秒 + 版本 7 + SQLite 内置随机源（以系统熵为种子）。墓碑只含 uuid 与时间，不含正文；擦除后的 FTS `optimize` 与 WAL 截断照常执行。

### Schema v3（事实失效，已实现）

```sql
ALTER TABLE memory  ADD COLUMN invalidated_at_ms INTEGER;  -- NULL 表示仍有效
ALTER TABLE archive ADD COLUMN invalidated_at_ms INTEGER;
```

`invalidate_fact(task, match, at_ms)` 在本任务的受保护记录中查找：正文与 `match` 完全相等的优先；否则只能有一条包含 `match`（`instr`，精确且区分大小写），多条时返回 `ambiguous`，没有时返回 `not_found`。选中的记录在一个事务中处理：
- 记忆行：`protected = 0`，写入 `invalidated_at_ms`。它从受保护召回中消失，也不再占用受保护配额，之后按普通近期记录滑出窗口并被清理。
- 归档副本（同一 uuid）：写入同一时间戳。归档保留这条事实作为历史，检索结果带 `invalidated_at_ms`，核心渲染为 `fact (no longer valid): ...`。

所以"以前相信过什么、何时不再成立"只在归档中保留，前提是该记录允许归档（`archive_allowed`）。只允许留在任务内（`task_only`）的事实失效后不留副本，这与它本来的留存授权一致。

### Schema v4（压缩日志，已实现）

```sql
CREATE TABLE compactions (
  id INTEGER PRIMARY KEY,
  task_id INTEGER NOT NULL REFERENCES tasks(id) ON DELETE CASCADE,
  through_seq INTEGER NOT NULL,      -- 本次压缩覆盖到的最大 memory.seq
  compacted_recent TEXT,             -- 本次压缩的产出
  at_ms INTEGER NOT NULL
);
```

- `apply_compression()` 在同一事务里写日志，每个任务只保留最近 `SqliteStoreLimits::compactions_per_task` 条（默认 16）。
- `SqliteStoreLimits::history_per_task` 规定滑出近期窗口（或被压缩）后，每个任务还保留多少条非受保护原文，从最新的开始保留。默认 `0` 即立刻删除，与 v3 及以前的行为一致；调大后原文可以活过压缩，召回结果不变。
- 擦除任务时同时删除它的原文历史和压缩日志。压缩日志只留在本地，不进云备份（与 `compacted_recent` 同属设备本地视图）。

## 5. 接口语义映射

每个写方法是一个事务；失败即回滚并返回 `false`，内存中不留半状态。

| 方法 | 实现 |
| --- | --- |
| `save(snapshot)` | `INSERT ... ON CONFLICT(id) DO UPDATE`（upsert 全字段） |
| `load(id, out)` | 按主键读 |
| `list_suspended(out)`（新，见 §6 C1） | `WHERE status=1 ORDER BY updated_at_ms DESC LIMIT 8`，多余时置 `truncated` |
| `allocate_task_id(id)`（新，C2） | 事务内读并递增 `meta.next_task_id` |
| `load_active(out)`（新，C3） | `WHERE status=0 LIMIT 1` |
| `remember(task, entry)` | 插入 `memory`；`archive_allowed` 同事务插入 `archive`；受保护事实超过配额→失败；然后裁剪该任务 `in_recent=1 AND protected=0` 中超出近期窗口的最旧行（与现有环形缓冲语义一致）。一次提交，`synchronous=FULL` 下返回即落盘 |
| `recall(task, query, ctx)` | 近期：`compacted_recent` + 最新 N 条 `in_recent=1`（`LIMIT N+1` 判断 `recent_truncated`）；受保护事实全部取出，放不下 `MemoryText` 则**失败**（现有契约）。行格式复用 Linux store 的 `user: ...\n`，抽成共享函数 |
| `archive_before_compression(task)` | `INSERT OR IGNORE INTO archive ... SELECT` 该任务 `archive_allowed` 的近期与受保护记录；`memory_seq UNIQUE` 保证重复调用幂等 |
| `apply_compression(task, recent)` | 同一事务：写 `tasks.compacted_recent`，把该任务 `in_recent=1` 的行置 0 |
| `search_archive(task, query, results)` | 查询 ≥3 个字符走 `archive_fts MATCH`（按 `task_id` 过滤，`ORDER BY id DESC LIMIT 4`）；更短的查询用 `instr(text, ?)` 在该任务归档内扫描。结果数超过 4 时如实报告 `count`，与现有约定一致。检索失败返回 `false`，绝不编造结果 |
| `recall_user_facts(out, truncated)`（v6） | 读 `user_profile` 原文 + `user_facts` 按 `seq` 渲染成 `user: ...\n` 行，去重，超容量置 `truncated` |
| `replace_user_facts(profile)`（v6） | 事务：upsert（或删除空画像）`user_profile`，并删除被画像包含的 `user_facts` 行 |
| `promote_user_fact(task, match, at_ms)`（v6） | 事务：按与 `invalidate_fact` 相同的规则选中受保护事实，`INSERT OR IGNORE` 到 `user_facts` |

## 6. 需要先做的核心调整

按依赖顺序；每项单独提交、单独测试，并同步修改 `LinuxAgentStore`：

- **C1 有界任务目录（修 P1）**：`list_snapshots()` 改为 `list_suspended(TaskSnapshotList&)`，契约为“最近更新的至多 8 个暂停任务，按时间倒序”，`TaskSnapshotList` 增加 `truncated` 标志。`build_route_request()` 不再因任务多而失败。路由器看不到的更早任务，后续通过任务检索接口找回（不在本期）。
- **C2 存储分配任务 id（修 P2）**：`ITaskSnapshotStore` 增加 `allocate_task_id(TaskId&)`，由存储持久化单调计数器；`TaskStack::allocate_id()` 改为调用它。
- **C3 启动恢复活跃任务（修 P3）**：增加 `load_active(TaskSnapshot&)`；`TaskStack` 提供 `restore_active()`，应用启动时调用。
- **C4 去重键（修 P4）**：v1 不按 `event_id` 去重，记录以 `seq` 为身份。bridge 注释里“store 按 (task, turn, role) 去重”的说法改为“需要调用方提供跨重启唯一 id 才能去重”，跨重启幂等列为后续工作。
- **C5 擦除（P6 的最小部分）**：`ITaskMemory` 增加 `erase_task(TaskId)`（级联删除快照、记忆、归档，并 `VACUUM`/`secure_delete` 视平台而定），供应用实现“删除数据”。

不改的部分：`TaskStack::apply_route()` 的“先暂停旧任务再建新任务”是两次独立 `save()`，已有手工回滚；本期不引入跨方法事务接口。

### Schema v5（多活跃任务，已实现）

`TaskStack` 支持多个活跃任务（在途 turn 各自绑定任务，切任务只 suspend 没有在途 turn 的），v1 的 `tasks_one_active`（`status = 0` 唯一）会拒绝第二个活跃快照。v5 删除该索引，改为普通 `tasks_by_status_active`；`load_active()` 仍返回其中一个 active 任务，启动恢复的语义不变。

### Schema v6（跨会话用户记忆，已实现）

```sql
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
```

- `user_facts`：通过 `promote_user_fact(task_id, match, at_ms)` 从受保护事实提升的长期事实，按正文唯一（`INSERT OR IGNORE`）。`match` 的匹配规则与 `invalidate_fact` 相同：优先正文完全相等，否则唯一包含。随任务外键级联，`erase_task()` 也会显式删除该任务的行；`invalidate_fact()` 在同一事务里删除对应的 `(task_id, text)` 行。
- `user_profile`：空闲整理（`IMemoryCurator`）产出的合并画像，单行（`id = 1`）。`replace_user_facts()` 写入画像（空文本则删除）并 `DELETE FROM user_facts WHERE instr(profile, text) > 0`，把已被画像包含的提升事实折叠掉。
- `recall_user_facts()`：先返回画像原文，再按 `seq` 返回剩余提升事实，每条渲染为 `"user: <text>
"`；重复文本去重；超出 `MemoryText` 容量时置 `truncated` 而不是失败。
- 新表随 v6 迁移创建，旧库升级不丢已有任务与记忆；`kSchemaVersion` 升到 6，测试 `test_file_hygiene_and_schema` 校验新表为空且版本号为 6。

## 7. 持久性与 tick 延迟（P5）

v1 采用**同步写**：`remember()` 在 tick 中完成一次 WAL 提交（一次 fsync）。理由：契约是“返回前落盘”，同步写是唯一不改核心语义的做法；单条记录很小，WAL 只追加。

- 实测（Apple M5 Max 内置 SSD，WAL + `synchronous=FULL` + `fullfsync`，200 次 `remember()`）：平均约 0.5 ms，最大约 3 ms。不开 `fullfsync` 时平均约 0.24 ms，但在 Apple 平台上掉电不保证落盘。
- SD 卡/eMMC 低端 SoC 可能到数十毫秒，需在目标设备上跑 `sqlite_store_tests` 读取同一行输出。`SqliteAgentStore::write_stats()` 提供运行期统计。
- 若实测超出预算，v2 再引入异步写：`remember` 改为 submit/poll，“落盘”从“返回前”移到“`ready` 前”，`AgentCore` 在发布响应前等待写入完成。这是核心契约变更，届时单独设计。

读操作都带 `LIMIT`，在索引上有界。

## 8. 容量与保留

内存上限变为可配置配额，超限仍**失败而不淘汰**：

| 配额 | 默认 | 超限行为 |
| --- | --- | --- |
| 每任务近期窗口 | 12 行 | 裁剪最旧的非受保护行（现有环形语义） |
| 每任务受保护事实 | 8 条 | `remember()` 失败 |
| 归档总量 | 10 000 条 | `remember()`/归档失败 |
| 任务总数 | 1 000 | `allocate_task_id()` 失败 |

`task_only` 记录只在近期窗口内存在、从不进归档，裁剪即删除。完成态任务的清理策略（例如保留 N 天）需要先有设置 `completed` 的产品逻辑，列为后续。

## 9. 安全与隐私

- 数据库文件权限 0600，放在应用私有目录（iOS 应用沙盒并设 Data Protection，Android 内部存储）。
- 静态加密依赖平台文件加密；需要库级加密时换用 SQLCipher（同一 API，构建期替换），不在本期默认启用。
- 不存 API key 等凭据；不写日志正文。
- `PRAGMA secure_delete = ON`，使擦除不在页中残留明文。

## 10. 构建与平台

- `AGENT_WITH_SQLITE` 选项，默认 ON；macOS/iOS/Linux 用系统 `libsqlite3`（`find_package(SQLite3)`），找不到时跳过，不影响核心构建。
- Android NDK 不提供公开稳定的 `libsqlite` C 接口，需 vendor SQLite amalgamation（单个 `sqlite3.c`）编译进 adapter；同一选项可在任何平台强制使用 amalgamation，以统一版本与编译开关（需 FTS5）。
- 需要 SQLite ≥ 3.34（trigram 分词）；启动时检查 `sqlite_version()` 与 FTS5 可用性，不满足则打开失败并给出明确错误。

## 11. 测试计划

- **契约测试**：把现有针对 `LinuxAgentStore` 的行为测试参数化，对两种实现跑同一套用例（归档 opt-in、受保护事实不丢、压缩、检索、容量失败）。
- **重启测试**：写入 → 关闭连接 → 重新打开 → `restore_active()` → 记忆、归档、任务 id 计数器均延续；新建任务 id 不与旧任务冲突。
- **规模测试**：创建 >8、>1000 个任务，验证 C1 不再失败、配额按预期失败。
- **崩溃一致性**：子进程在 `remember()` 返回后立即 `_exit`，父进程重开数据库确认记录存在；在事务中途杀进程确认无半状态。
- **中文检索**：trigram 子串命中、1–2 字查询走 `instr` 回退。
- **迁移**：从 `user_version=1` 的库升级的框架测试（v1 时为空迁移）。
- **跨会话用户事实**：`test_user_facts()` 覆盖提升、跨任务召回、去重、画像替换与折叠、失效删除、任务擦除级联、空画像清除、重开数据库后仍保留。

## 12. 待决事项

1. 同步写的延迟预算（目标设备上单次 `remember()` 可接受的上限）。
2. `task_only` 记录是否允许在近期窗口之外保留更久（当前设计：不保留）。
3. 本期是否包含 C5 擦除接口，还是只做 C1–C4。

## 13. 实现记录（相对初稿的调整）

- **时间戳放宽为 64 位**：`AgentEvent`/`MemoryEntry`/`ArchiveHit::timestamp_ms` 与 `TaskSnapshot::updated_at_ms` 由 `uint32_t` 改为 `uint64_t`，语义定为 Unix 纪元毫秒，由平台提供且须跨重启递增。原因：持久存储按 `updated_at_ms` 排序暂停任务，32 位毫秒约 49.7 天回绕，且 demo 原先用 `event.id * 1000` 作时间戳，重启后新任务会排在旧任务之前。`AgentCore::tick(now_ms)` 的超时时钟不变。`RealtimeAgentBridge::pump()` 增加带 `wall_ms` 的重载，原 3 参数版本以 `now_ms` 兼作墙钟。
- **Apple 平台真正落盘**：开启 `fullfsync`/`checkpoint_fullfsync`（见 §4）。
- **擦除不残留**：`erase_task()`/`erase()` 提交后执行 FTS5 `optimize`（合并段，去掉墓碑化的旧索引数据）和 `wal_checkpoint(TRUNCATE)`（清空 WAL 中的旧页）。测试直接扫描数据库与 WAL 文件字节确认明文消失。
- **检索语义对齐**：trigram 设为区分大小写，并以 `instr()` 复核，结果与内存版逐字节一致；超过 4 条时按内存版行为只返回最新 4 条。
- **一致性测试**：同一操作序列分别跑内存版与 SQLite 版，要求输出完全相同；另有重启、20 个任务、配额、中文检索、子进程崩溃持久性、文件权限、schema 版本与延迟测试。
- **demo**：`agent_linux_demo --db <路径>` 使用 SQLite 存储并在启动时恢复活跃任务，可与 `--backend claude` 组合。
- 待决事项 1（延迟预算）保留；2 按初稿（`task_only` 不在近期窗口外保留）；3 已包含 C5。

