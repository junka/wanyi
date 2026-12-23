# Portable Agent Core

A dependency-free C++17 Agent runtime using fixed-capacity value types and
platform-injected services. Linux is the executable validation target. Android,
iOS, SoC Linux, and RTOS ports implement the interfaces in
`include/agent/platform.hpp`.

## Developer documentation

- [Architecture and design principles](docs/architecture.md)
- [Agent capability boundary: act / confirm / hand off / refuse, one list per surface](docs/agent-boundaries.md)
- [Bounded elements vs. no dynamic containers: the core / UI boundary](docs/ui-boundaries.md)
- [Development, build, and test guide](docs/development.md)
- [Host agent: run the core on a Linux desktop for personal workflows](docs/host-agent.md)
- [Test command handbook (host, device, glasses link)](docs/testing.md)
- [Realtime multimodal API and wire protocol](docs/realtime-api.md)
- [Platform porting guide](docs/porting.md)
- [SoC (AI glasses) <-> phone link](docs/soc-link.md)
- [AI glasses simulator (MCU + SoC, app API)](docs/glasses-sim.md)
- [Device-side minimal simulation (MCU firmware + SoC Linux processes on the IPC wire)](docs/device-sim.md)
- [Third-party apps on the glasses: process isolation and the app host](docs/app-host.md)
- [Core hardware BOM and part selection (AR1 Gen 1 + STM32N6)](docs/bom.md)
- [MCU always-on perception: STM32N6 and TinyML choices](docs/mcu-perception.md)
- [First-person (POV) test clips and evaluation](docs/pov-datasets.md)
- [LLM size on the glasses SoC (Qualcomm AR1)](docs/soc-llm.md)
- [SoC vision-language prompts, prefix and ViT caches](docs/soc-prompts.md)
- [Scene taxonomy: domain → kind → action, step-by-step refinement](docs/scene-taxonomy.md)
- [IMU: activity and falls on the MCU, JSON simulation input](docs/imu.md)
- [Wear detection, sound events, gyroscope uses](docs/sensors.md)
- [Phone sensors in prompts: per-scene prefetch and the phone_sensors tool](docs/phone-context.md)
- [Read-only phone tool: calendar, reminders, contacts, device (phone_lookup)](docs/phone-tools.md)
- [Phone notifications to the glasses over ANCS, with filter rules set on the phone](docs/phone-notify.md)
- [Full-color glasses display: home, notifications, navigation, menu ordering, payment](docs/hud-ui.md)
- [iOS client](ios/README.md)
- [Android port: build wiring and the portable app facade](android/README.md)
- [Storage design (SQLite)](docs/storage.md)
- [Cloud sync design (per-user drive backups; schema reservations done)](docs/cloud-sync.md)

## Runtime flow

```text
event -> task router -> TaskStack -> task memory/archive
                                -> token budget/compressor
                                -> inference -> tool/network -> output
```

`AgentCore::tick()` advances a bounded set of concurrent turns
(`kMaxConcurrentTurns`): every in-flight event owns its own task binding, context
and backend request, so a device can work on several tasks at once. Each tick
steps every in-flight turn once (routing, compression, inference, network, and
tools all use submit/poll APIs) and then admits queued events into free slots;
once every slot is busy, new events stay queued. A model tool call loops: its
result goes back to inference as a `ToolStep` until the model replies, bounded
by `AgentLimits::max_tool_steps` (at most `kToolStepCapacity` = 4); failed or
timed-out tools reach the model as failed steps.
The UI can remain a single conversation stream: `AgentResponse` carries an
internal task ID for rendering or diagnostics, while the UI decides whether to
show it.

Live audio/image/video uses the separate `IRealtimeSession` event API described
in [the realtime guide](docs/realtime-api.md). `RealtimeAgentBridge` routes
realtime turns into `TaskStack` and task memory without going through the
`AgentCore::tick()` state machine (the realtime provider's reply is the final
output). The bridge has its own wait limit (`set_wait_timeout_ms`) and a
`reset()` that releases in-flight backend requests before a session rebuild.

Call `tick(now_ms)` with a monotonic millisecond clock and pass
`AgentTimeouts{wait_timeout_ms}` to bound each backend wait: a wait that stays
pending that long is cancelled on the backend via `cancel(id)` and reported as
an error response. `cancel_turn()` abandons every in-flight turn on demand (for
example when the user barges in). The clockless `tick()` never times out.

`TaskStack` owns a bounded set of active tasks and delegates snapshots to
`ITaskSnapshotStore`. New-task routing suspends the other active tasks except any
that still has a turn in flight, so a switch never pulls a snapshot out from
under a running turn. Resume routing restores a suspended snapshot. The task
router receives the most recent active snapshot and a bounded catalog of
suspended tasks, and may choose to search the task archive. The catalog holds at
most the eight most recently suspended tasks (`truncated` marks more), and the
store allocates task ids so they are never reused. At startup call
`AgentCore::restore_active_task()` to re-adopt the persisted active task;
`AgentCore::erase_task(id)` deletes a task's memory, archive and snapshot.

## Memory and context budget

- Working context is per request: current input, task summary, recent turns,
  protected facts, and optionally retrieved archive records.
- Short-term task state is stored in `TaskSnapshot::summary` plus bounded recent
  memory. `IContextCompressor` can replace the summary and recent context.
- `RetentionPolicy::archive_allowed` explicitly authorizes exact-record
  archival. Protected facts stay in a separate context field and cannot be
  removed by the compressor. Task-only data is not copied to the archive.
- The platform/input policy must identify protected facts and set the retention
  flags; the core does not infer privacy labels on its own.
- `ITokenCounter` counts the actual assembled prompt for the target model. The
  default budget triggers compression at 80 percent and requires the result to
  fit within 50 percent. Configure `max_tokens` as the usable input budget after
  reserving system instructions, tool schemas, and output tokens. A result that
  misses the low-water target is rejected.
- Exact archive search is an interface operation. Production ports can use
  semantic/vector retrieval and durable storage; no result should be invented
  when retrieval fails.

The Linux adapters are deterministic verification implementations, not
production AI or persistent services. `StubTaskRouter` routes using explicit
event hints, `ApproxTokenCounter` estimates one token per four bytes, and
`BoundedExtractiveCompressor` keeps a bounded verbatim excerpt rather than
generating a semantic LLM summary. `LinuxAgentStore` uses fixed in-process
arrays, exact substring archive search, and enforces archive opt-in. Replace
these adapters with a model-aware router/summarizer/tokenizer and a durable
store for production.

## Linux demo

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/agent_linux_demo
```

`CMakePresets.json` (CMake >= 3.21) wraps the usual configurations:

```sh
cmake --preset dev       && cmake --build --preset dev       && ctest --preset dev
cmake --preset strict    && cmake --build --preset strict    && ctest --preset strict
cmake --preset core-only && cmake --build --preset core-only && ctest --preset core-only
```

`dev` is Debug with ASan/UBSan in `build/`, `strict` is Release with
`-Werror` in `build-strict/` (the gate each commit passes), and `core-only`
builds without libcurl or SQLite. Code style is in `.clang-format`.

Commands:

- Ordinary text continues the active task.
- `/new <text>` starts a task and suspends the current one.
- `/resume <id> <text>` restores a suspended task.
- `/archive <text>` opts that turn into exact archival.
- `/recall <phrase>` searches the active task's archive.
- `/important <text>` marks the input as protected and explicitly archiveable.
- `fact:<text>` makes the stub model call the built-in `remember_fact` tool,
  which stores the text as a protected `fact:` record.
- `tool:<text>` and `remote:<text>` exercise tool and network routes. Start
  with `--confirm-tools` to be asked `approve? [y/N]` before the tool runs,
  and `--trace` to print every state wait, tool step and turn to stderr.
- `/wake`, `/gesture`, and `/threshold <value>` exercise inference-free rules.

The in-memory Linux store is bounded: at most eight task snapshots, twelve
recent records and eight protected facts per task, and 32 archive records in
total. It fails rather than silently evict protected facts or authorized
archive records when those capacities are exhausted.

## Durable storage (SQLite)

`platform/sqlite/` implements `ITaskSnapshotStore` and `ITaskMemory` on
SQLite (>= 3.34, FTS5 trigram for Chinese substring search). Every write is
one transaction committed with WAL, `synchronous=FULL` and `fullfsync`, so a
`remember()` that returns has reached stable storage; quotas fail instead of
evicting; erasure purges the FTS index and WAL. It builds when CMake finds
SQLite3. Event timestamps are wall-clock Unix milliseconds (64-bit) so
persisted tasks stay ordered across restarts. Schema v2 reserves cloud
sync: every task/record has a UUIDv7 and a `SyncScope` (default
`local_only`; set it on `AgentEvent` or with
`AgentCore::set_task_sync_scope()`), the database has a device id, and
erasure writes tombstones. Design and measurements:
[docs/storage.md](docs/storage.md).

```sh
./build/agent_linux_demo --db agent.db                    # persistent memory
./build/agent_linux_demo --db agent.db --backend claude   # real model + durable store
```

## End-to-end with the Claude API

`platform/claude/` holds a real `IInferenceEngine` over the Claude Messages
API (raw HTTPS through libcurl's non-blocking multi interface; it builds only
when CMake finds libcurl, and `agent_core` stays dependency-free). Local
tools come from the executor's own `ToolCatalog` (`claude::tools_from_catalog`,
which hides `user_only` tools) and are offered to Claude as strict client tools,
one call per step: a
`tool_use` answer becomes `call_tool`, text becomes `reply`. On the next step
the adapter replays the recorded assistant turn unchanged (thinking blocks
included) followed by the `tool_result`. The model defaults to
`claude-opus-5-5` at effort `medium` (override with `AGENT_CLAUDE_MODEL`), and
server-side refusal fallback (`fallbacks: "default"`, beta
`server-side-fallback-2026-07-01`) is enabled; set
`ClaudeConfig::refusal_fallback = false` if your account lacks that beta.
Replies longer than `Text` (191 bytes) are cut on a UTF-8 boundary and end
with a visible `…`.

```sh
export ANTHROPIC_API_KEY=...              # never commit it
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure            # offline; claude_e2e is skipped
AGENT_E2E=1 ctest --test-dir build -L e2e --output-on-failure   # live, spends credits
./build/agent_linux_demo --backend claude             # chat with the real model
```

`claude_adapter_tests` runs offline: JSON handling, request/response mapping,
and the full libcurl path against a local fake HTTP server. `claude_e2e`
drives `AgentCore` with the real API through four turns (protected fact,
memory recall, a model-initiated `echo` tool call, a Chinese turn). Routing,
token counting and compression remain the deterministic Linux adapters.

## Porting notes

- **Android:** build `agent_core` with the NDK and implement the interfaces via
  JNI/NDK adapters. `android/CMakeLists.txt` builds the shared port source list
  (`cmake/port_library.cmake`) as one static library, including the libcurl
  transport and model router in `platform/http/` (the host counterpart of
  Apple's NSURLSession adapters) and the portable app facade in
  `platform/android/` (the C++ half of `AGTAgent`, no JNI types). The same
  sources run under host ctest (`port_wiring_tests`, `android_facade_tests`);
  only the JNI shim and Android platform services are left to the device
  build. See [docs/porting.md](docs/porting.md).
- **iOS:** build with an iOS CMake toolchain or Xcode and bridge Swift using
  Objective-C++.
- **SoC Linux:** replace demo adapters with production inference, tokenizer,
  semantic task routing, durable archive, and memory backends. The glasses can
  instead delegate routing and inference to a paired phone over the local
  network (`platform/link/`, [docs/soc-link.md](docs/soc-link.md));
  `wanyi_soc_sim` simulates the glasses side for self-tests.
- **FreeRTOS/Zephyr MCU:** build only `agent_core`; use a platform-verified
  bounded queue and rule-only execution when semantic services are unavailable.
  Task routing, summarization, and archive search can be delegated to a phone or
  cloud service.

The supplied Linux queue and stores are single-threaded and not ISR-safe.
Platform ports own synchronization, persistence, privacy/retention controls,
task priorities, stack sizing, and memory placement.
