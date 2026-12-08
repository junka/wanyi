# 架构与设计原则

本文描述当前仓库中已经实现的 C++17 Agent 核心。平台接入和生产服务中尚未落地的能力会明确标为“适配器职责”或“后续工作”。

## 1. 设计目标

### 单一交互流，多个后台任务

面向用户的 UI 可以始终保持一条连续对话流，不要求用户手动创建或切换会话。内部仍为每个独立目标维护 `TaskId`、任务摘要和任务记忆。路由器根据输入决定继续当前任务、创建新任务、恢复暂停任务或要求用户澄清。任务 ID 是运行时与诊断信息，不要求 UI 将其暴露为会话切换控件。

当前 Linux demo 使用显式命令 `/new` 和 `/resume` 验证任务生命周期；`StubTaskRouter` 不具备语义意图识别。自动语义路由属于生产 `ITaskRouter` 适配器的职责。

### 显式状态，不使用黑盒循环

一次事件通过 `AgentCore::tick()` 推进。每次调用只执行一个有限步骤或轮询一个异步后端，不在核心内等待网络、模型或工具完成。状态和完成条件可检查、可测试，也便于将事件循环接入服务线程或 RTOS 任务。

### 核心与平台依赖反转

`agent_core` 只依赖固定容量值类型和抽象接口。队列、任务路由、记忆存储、tokenizer、压缩器、推理、网络、工具及输出通过构造函数注入。核心不直接依赖操作系统、数据库、HTTP 栈、推理 SDK 或 UI 框架。

### 有界资源与明确失败

核心数据结构使用 `FixedText`、`std::array` 和固定容量结构，不依赖 `std::string`、`std::vector` 等动态容器。容量不足、后端失败、上下文无法压到目标范围时以失败结果返回，不静默丢弃受保护事实或已获授权的归档记录。核心中的固定容量不代表所有平台适配器天然无分配；各端必须审计自己的运行时和第三方库。

这条纪律只约束**核心值类型**，不约束 UI：屏幕上的图元、卡片是"有界元素"（数量上限是编译期常量，限内可随内容和时间变化），不是"无动态容器"。两者的边界、各自超限时的行为，以及移植时各层怎么办，见 [ui-boundaries.md](ui-boundaries.md)。

### 隐私策略显式输入

核心不推断输入是否包含 PII，也不自动授予长期留存权限。调用方应为事件设置 `protected_fact` 和 `RetentionPolicy`。归档仅允许 `archive_allowed` 记录；受保护事实与归档授权是两个独立维度：前者表示压缩时不得丢弃，后者表示允许保留到归档层。

## 2. 模块结构

```text
app/linux_demo.cpp                 Linux 命令行入口与对象组装
platform/linux/                   固定容量队列、内存存储和确定性桩后端
src/agent_core.cpp                事件编排、状态迁移、上下文调度
src/task_stack.cpp                活跃任务、暂停快照和恢复
src/basic_rules.cpp               不依赖模型的传感器规则
include/agent/types.hpp           事件、任务、记忆、请求/响应值类型
include/agent/platform.hpp        核心依赖的接口契约
include/agent/realtime.hpp        双向实时会话与多模态分片契约
include/agent/realtime_bridge.hpp 实时 session 到任务/记忆域的应用层桥
src/realtime_bridge.cpp           实时 turn 路由、记忆写入与工具回传
include/agent/fixed_text.hpp      固定容量文本类型
platform/claude/                  Claude Messages 请求/响应映射、模型任务路由（无传输）
platform/openai/                  OpenAI 兼容 Chat Completions 映射（DeepSeek、通义、Kimi、GLM、Ollama…）
platform/apple/                   NSURLSession 传输与两种协议的推理引擎、任务路由
platform/link/                    眼镜（SoC）与手机的局域网链路与 RPC 适配器（见 soc-link.md）
app/soc_sim.cpp                   SoC 侧链路模拟器，与手机互联自检
sim/glasses/                      MCU+SoC 双核眼镜模拟器、应用 API（McuSkill/SocApp）与示例应用
app/glasses_sim.cpp               眼镜模拟器命令行（场景回放、交互、手机/云端后端）
tests/core_tests.cpp              Linux 验证适配器上的行为测试
```

依赖方向：

```text
应用装配层
  ├── AgentCore / TaskStack
  │     ├── 固定容量领域类型
  │     └── 平台接口（虚接口）
  └── 平台适配器实现接口
```

`agent_core` 是可单独构建的目标。`agent_linux` 仅为 Linux demo 和测试提供验证实现，不是核心依赖。

实时音视频会话与 `AgentCore` request/response 流程并列。普通文字问答和后台任务继续使用 `IInferenceEngine`/`INetworkClient`；连续语音、图像帧、视频和流式语音回复使用 `IRealtimeSession`。`RealtimeAgentBridge` 把实时 session 接入 `TaskStack` 和 `ITaskMemory`，但不经过 `AgentCore::tick()`：实时 provider 自己的回复就是最终输出，再走本地推理会重复作答。bridge 只借任务栈做路由、借记忆写入文本，是 `SessionId` 与 `TaskId` 的唯一翻译边界。

## 3. 运行时流程与状态机

核心状态定义在 `AgentState`：

| 状态 | 含义 | 完成后的转移 |
| --- | --- | --- |
| `idle` | 等待事件；取出事件后先尝试规则处理 | 规则命中则派发；普通文本提交任务路由 |
| `waiting_task_route` | 等待 `ITaskRouter` 返回任务动作 | `clarify` 发布澄清；其他动作更新任务栈并装配上下文 |
| `waiting_compression` | 等待 `IContextCompressor` 返回摘要与近期记忆 | 重新计数并持久化压缩结果，然后提交推理 |
| `waiting_inference` | 等待本地/云端推理决策 | 直接回复、调用工具或委派网络 |
| `waiting_tool` | 等待系统工具结果 | 模型发起的调用：结果作为工具步骤交回推理；规则发起的调用：结果即回复，结束本轮 |
| `waiting_network` | 等待远端处理结果 | 结束本轮并写入任务记忆 |
| `waiting_approval` | 工具调用等待人工确认（无后端在途） | 批准则执行工具；拒绝或超时则作为失败步骤交回模型 |

同步流转概览：

```text
事件队列
  -> 规则引擎（命中时可不经过 LLM）
  -> 任务路由 -> 更新/恢复 TaskStack
  -> 回忆任务上下文 -> 可选归档检索 -> token 预算判断
  -> 可选：压缩前归档 -> 压缩 -> 复核 token -> 持久化压缩结果
  -> 推理 -> reply / tool / remote
       tool -> 执行工具 -> 结果追加为工具步骤 -> 再次推理（至多 max_tool_steps 次）
  -> 写入本轮记忆 -> 发布 AgentResponse
```

### 工具循环

模型返回 `call_tool` 时，核心执行工具，把调用与结果追加到本轮的 `ToolSteps`，再带着它重新提交推理，直到模型给出 `reply` 或 `delegate_remote`。设计要点：

- **有界**：`ToolSteps` 是固定容量数组（`kToolStepCapacity = 4`）。`AgentLimits{max_tool_steps}` 设定上限，超过时本轮以 `"tool step limit reached"` 失败；大于容量的值被截到容量，`0` 禁止模型调用工具。单步等待超时仍由 `AgentTimeouts` 负责，二者合起来限制一轮的总耗时。
- **失败交给模型**：模型发起的工具失败或超时不会直接结束本轮，而是作为 `failed = true` 的步骤（结果固定为 `"tool failed"` / `"tool timed out"`）交回模型，由模型决定换个办法或向用户说明。这与实时 bridge 的工具超时语义一致。规则引擎发起的工具调用不经过模型，仍是"结果即回复、失败即报错"。
- **请求只追加**：同一轮的每次推理都带着相同的事件、任务快照和记忆，只是 `steps` 变长。这让后端可以把历史构造成只追加的对话（Claude 的 thinking 块校验与提示缓存都依赖这一点）。
- **续接句柄**：`AgentDecision::continuation` 是后端自定义的不透明句柄，核心原样放回对应 `ToolStep`。Claude 适配器用它找回自己记录的 assistant 原始内容（含 thinking 块），下一步原样回放并附上 `tool_result`；记录已被淘汰时 `submit` 失败，不会回放被改动过的历史。
- **步骤不入记忆**：工具步骤是本轮的临时状态，结束后丢弃；任务记忆只写用户输入和最终回复。
- **工具审批**：见下一节。
- **token 预算**：`ITokenCounter` 只在第一次推理前统计上下文，不包含工具步骤。`ContextBudget::max_tokens` 需要为最多 `kToolStepCapacity` 个步骤（每步约 名称 32 + 参数 128 + 结果 192 字节）预留空间。

### 工具目录

执行器通过 `ISystemToolExecutor::describe(ToolCatalog&)` 声明自己提供的工具（至多 `kToolCatalogCapacity = 9` 个），每个包含工具名、给模型看的说明、参数说明和 `user_only` 标志，思路同 xiaozhi-esp32 固件里的 `AddTool` / `AddUserOnlyTool`。这样模型看到的工具清单和设备实际能执行的清单出自同一处，不会各写一份后渐渐不一致。

- 目录非空时，核心只接受目录中、且不是 `user_only` 的模型调用。模型编造的工具记为 `"unknown tool"`，仅用户可调的工具记为 `"tool not available to the model"`，都以失败步骤交回模型，执行器不会收到请求。这一检查在策略之前进行。
- `user_only` 工具仍可由规则引擎调用（例如阈值告警 `sensor_alert`）。
- 默认实现声明空目录，此时不做检查，兼容未声明目录的执行器。
- 目录在第一次模型工具调用时读取并缓存；外设增减工具后，在空闲时调用 `AgentCore::refresh_tool_catalog()` 重新读取。
- Claude 适配器用 `claude::tools_from_catalog()` 从同一目录生成 tools 声明，并去掉 `user_only` 工具：模型不应看到它不能调用的工具。
- 实时 bridge 在第一次工具调用时读取同一目录，做同样的检查。

### 工具检索（每轮挑选工具）

每轮第一次推理前，核心先确定本轮提供哪些工具，写入 `InferenceRequest::tools`，整轮不变：从 `model_tool_catalog()` 中去掉 `user_only` 工具，再交给可选的 `IToolSelector` 缩小范围（`AgentCore::set_tool_selector`，只能在空闲时设置）。思路来自 TinyAgent 的 Tool RAG：端侧小模型面对少数几个相关工具，比面对全部工具说明表现更好。

- 选择器的返回值会被过滤，只保留真实存在、模型可调、不重复的工具；它返回 `false` 时提供全部工具。
- 模型调用本轮没有提供的工具记为 `"tool not offered this turn"`；目录里根本没有的工具仍记为 `"unknown tool"`。
- 零依赖的 `KeywordToolSelector`（`include/agent/tool_selector.hpp`）按词重合度给工具打分：英文单词不分大小写，中文按单字。可以 `pin()` 固定必选的工具，例如 `remember_fact`；没有匹配时按目录顺序补满名额。这是一个词法基线，可以在同一接口后换成向量检索。
- Claude 适配器默认仍声明固定的工具列表：每轮变化的工具列表会让提示缓存失效，工具很多时应使用 Claude 服务端的 tool search。`ClaudeConfig::per_request_tools = true` 时改为声明本轮选出的子集。

### 工具审批

手机和眼镜的工具目录、审批策略和给模型的边界说明都从同一张能力清单生成（`CapabilityPolicy`、`build_tool_catalog`），见 [agent-boundaries.md](agent-boundaries.md)。下面是核心的审批机制。

每次工具调用执行前，核心先问可选的 `IToolPolicy::check(request, origin)`，得到 `allow`、`deny` 或 `ask`（未注入策略时全部允许）。策略必须同步且有界，例如本地规则表，不能是网络往返。Linux 的 `StaticToolPolicy` 按工具名查表，未列出的工具默认拒绝。

- `deny`：工具不执行。模型发起的调用以失败步骤 `"tool denied by policy"` 交回模型；规则引擎发起的调用直接让本轮失败。
- `ask`：核心发布 `kind = ResponseKind::approval_request` 的响应（文本为 `"<工具名>: <参数>"`，放不下时只放工具名；完整请求可通过 `pending_approval()` 读取），然后进入 `waiting_approval`，此时没有后端在途。平台拿到用户的回答后调用 `resolve_approval(true/false)`：批准就执行工具；拒绝就记为 `"tool denied by user"`，处理方式与 `deny` 相同。
- 审批超时：`AgentTimeouts::approval_timeout_ms` 使用 `tick(now_ms)` 的时钟计时，到期按拒绝处理（`"tool approval timed out"`）；`0` 表示一直等。人工确认通常比后端等待长得多，所以它与 `wait_timeout_ms` 分开设置。
- `cancel_turn()` 会放弃待审批的调用，工具不执行。
- 掉电或重启：待审批状态和 turn 的其余状态一样只在内存中，重启后整轮丢失，工具不会执行。这是安全的默认行为；需要"重启后继续等审批"时，再把在途 turn 持久化。
- 实时 bridge 可注入同一个策略，`ask` 在那里按拒绝处理，见 [realtime-api.md](realtime-api.md) 第 7 点。

`TickResult` 的意义：

- `idle`：当前没有可处理事件，或核心已回到空闲且没有新进展。
- `progress`：本次调用推进了状态、提交了工作或发布了响应。
- `waiting`：异步后端仍处于 `PollStatus::pending`，调用方之后应再次 tick。
- `error`：本轮失败；核心会尝试发布错误响应并返回空闲，当前没有内建自动重试队列。

后端 `poll()` 必须有界且非阻塞。五类异步后端（router、compressor、inference、network、tool）都有 `cancel(id)`：放弃请求时核心调用它，后端应释放资源并让之后的 `poll(id)` 返回 `failed`；默认实现为空操作。`AgentCore` 是单消费者状态机，不承诺可被多个线程并发调用。

### 并发模型：多轮在途

`AgentCore` 内部没有线程、锁或原子量，但它现在同时推进**多个 turn**：`turns_` 是一个固定容量（`kMaxConcurrentTurns`，默认 4）的 turn 槽数组。`tick()` 每一轮先推进所有在途 turn 各一步（每个 turn 只 poll 一次自己的后端），再用空闲槽从事件队列取新事件启动新 turn。因此多个查询可以真正并行——例如"同时检索不同内容"。

- **turn 与任务绑定**。每个 turn 在路由后绑定一个 `TaskId`，并持有自己的 `current_event_`/`MemoryContext`/后端请求对象，互不共享。`TaskStack` 维护一个有界的活跃任务集合（`kMaxActiveTasks`），不再只有一个活跃任务。
- **切任务不打断在途 turn**。`new_task`/`resume_task` 只 suspend **没有在途 turn 的**活跃任务；有 turn 正在用的任务保持 active。核心把在途 turn 的任务 id 传给 `TaskStack::apply_route` 表达这一点。
- **有界**。turn 槽固定容量；当所有槽都忙时，新事件留在队列里（不启动第 5 个 turn），队列满则 `try_push` 失败。后端请求也应各自有界（Linux 验证适配器为每后端 `kMaxInFlightRequests` 个）。
- **线程边界仍在 `IEventQueue` 和 `IAgentOutput`**；`AgentCore` 本身仍是单消费者，必须由**一个**执行上下文调用 `tick()`，不承诺多线程并发调用。
- **共享任务的并发写入需上层串行化**。两个 turn 落在同一任务上时，`update_summary`/`record_turn` 会互相覆盖对方的快照字段；核心不提供跨 turn 事务。要"不同任务并行"没问题，要"同一任务并行"请由应用层避免。

- **仍不支持多个独立 Agent 进程**。多个 turn 共享一个 `AgentCore`、事件队列与存储；要各自独立的 agent，仍须起多个实例。
- **可取消**。`cancel_turn()` 放弃**所有**在途 turn：对每个正在等待的后端调用 `cancel(id)`，为各自事件发布 `is_error` 的 `"turn cancelled"` 响应并释放槽位；被放弃的 turn 不写入任务记忆（任务路由若已生效，任务栈变更保留）。没有在途 turn 时返回 `false`。它与 `tick()` 一样只能由单一消费者线程调用。
- **单步等待超时**。构造时传入 `AgentTimeouts{wait_timeout_ms}` 并使用 `tick(now_ms)`（单调毫秒时钟，`uint32_t` 回绕安全）。每个 turn 的后端等待持续 `pending` 达到上限时，核心取消**该 turn** 的请求并发布 `"<阶段> timed out"` 错误，其他 turn 不受影响。上限按每个 turn 的单个等待计时，不是整轮总时长；`0` 关闭超时。无参 `tick()` 没有时钟，永不超时；在 `tick()` 下开始的等待从第一次 `tick(now_ms)` 起计时。由 `test_wait_timeout_cancels_backend`、`test_cancel_turn_releases_backend` 固定。

实时多模态通道（`IRealtimeSession` + `RealtimeAgentBridge`）与上述模型并列且互不阻塞：实时 session 由自己的 owner 驱动 `pump()`，bridge 借用 `TaskStack`/`ITaskMemory` 但不进入 `tick()` 的状态机。bridge 有自己的等待上限（`set_wait_timeout_ms`）和 `reset()`，语义见 [realtime-api.md](realtime-api.md) 第 6 点。若同一任务既有实时 turn 又有文本 turn，二者对任务快照/记忆的写入需要应用层串行化——核心不提供跨两者的事务。

`TickResult` 的聚合：任一 turn 出错返回 `error`；否则有推进返回 `progress`；否则有在途返回 `waiting`；都没有则 `idle`。`tick()` 每轮对每个在途 turn 只走一步，保持"submit 与 poll 分属不同 tick"的原有契约。`state()` 返回代表状态（第一个在途 turn 的状态，全空闲时为 `idle`），具体槽位用 `turn_state(i)` 查看。

### 观测（trace）

`AgentCore::set_tracer(IAgentTracer*)` 注入可选的观测钩子，参考各 agent SDK 给每一步记一个 span 的做法，但写到哪里由平台决定，不会默认上报到第三方。事件同步回调，必须有界、不阻塞，且不能回调 `AgentCore`；事件中的指针只在回调期间有效。并发时每个事件都带自己的 `event_id`/`task_id`，多个 turn 的 trace 按这些字段区分。

| 事件 | 时机与字段 |
| --- | --- |
| `turn_started` | 从队列取出事件 |
| `wait_started` / `wait_ended` | 每次后端请求（`state` 指明是路由、压缩、推理、网络还是工具；同一请求的 `request_id` 一致）；结束时 `outcome` 为 `ready`/`failed`/`timed_out`/`cancelled` |
| `tool_step` | 一次模型工具调用完成（`tool`、`failed`，失败时 `detail` 为原因） |
| `approval_requested` / `approval_resolved` | 工具审批；`approved`，超时或取消时带 `outcome` 与 `detail`。审批不算后端等待 |
| `turn_finished` / `turn_failed` | 发布回复（含澄清）或错误（`detail` 为错误文本） |

事件带 `tick(now_ms)` 的时钟（`clock_valid`），平台据此计算每段耗时。Linux 的 `StreamTracer` 每个事件打印一行，demo 加 `--trace` 后输出到 stderr。

规则引擎在任务路由之前运行。当前 `BasicSensorRules` 可对唤醒词、手势直接回复，并把阈值事件转成工具调用；它不创建任务，也不经过推理。没有规则处理的非文本传感器事件会产生错误。

## 4. 任务栈与快照

这里的“任务栈”不是任意深度的调用栈：运行时维护一个有界的活跃任务集合（`kMaxActiveTasks`，与在途 turn 对应），其余任务以暂停快照形式保存在 `ITaskSnapshotStore` 中。路由请求包含最近活跃任务快照和有界的暂停任务目录：`list_suspended()` 只返回最近更新的至多 8 个暂停任务（按时间倒序），更多时置 `truncated`，存储中任务再多也不会使路由失败。任务 ID 由存储的 `allocate_task_id()` 分配，持久存储须保证跨重启不复用。切换任务时只 suspend 没有在途 turn 的活跃任务。

- `continue_active`：更新最近活跃任务时间戳；若尚无活跃任务，则创建一个。
- `new_task`：创建新任务，并 suspend 其余活跃任务——但保留仍有在途 turn 的活跃任务，使其快照不被在途 turn 抽走。
- `resume_task`：加载目标快照并置为活跃；同样只 suspend 没有在途 turn 的其他活跃任务。
- `clarify`：不改动任务栈，不创建快照，直接将澄清问题返回给用户。
- `AgentCore::restore_task(id)`：只允许在没有在途 turn 时调用，恢复指定的持久化任务（启动时使用）。
- `AgentCore::restore_active_task()`：启动时调用一次，重新接管存储中标记为活跃的任务（`load_active()`）；没有则保持无活跃任务。
- `AgentCore::erase_task(id)`：只允许在没有在途 turn 时调用，先删记忆与归档（`ITaskMemory::erase_task`），再删快照（`ITaskSnapshotStore::erase`），失败时不会留下无主记录。
- `TaskStack::is_active(id)`：查询某任务当前是否在活跃集合内。

`TaskSnapshot` 当前包含 ID、状态、更新时间、轮数、标题和短期摘要。近期逐字记录和归档不在快照值本身，而通过 `ITaskMemory` 单独读取。要支持进程重启，平台必须让快照存储和记忆存储均持久化；Linux 验证 store 仅在进程内有效。

任务创建、暂停和恢复可能涉及多个存储写入。当前接口没有跨快照/记忆的事务，平台存储应保证单次 `save` 原子性，并在掉电恢复、容量耗尽和部分失败时定义一致性策略。核心在常见失败路径尝试恢复原活跃任务，但不能代替底层事务。

## 5. 记忆层次与生命周期

工作上下文由 `MemoryContext` 提供给 token counter、compressor、推理和网络请求，字段为：

| 字段 | 当前用途 |
| --- | --- |
| `summary` | 来自当前任务快照的短期摘要 |
| `recent` | 同任务内近期对话记录；Linux store 优先返回最新记录 |
| `protected_facts` | 独立于近期记忆的受保护事实，压缩请求必须保留 |
| `archive` | 本轮显式检索到的归档命中，不在每轮自动装入上下文 |
| `recent_truncated` | 记忆适配器因上下文容量限制截断近期记录时置位 |

成功结束的文本事件会写入用户输入和 Agent 输出；Agent 输出继承本轮 retention policy，但不会被标为 protected fact。若任一必要写入失败，本轮按错误处理。接口当前没有成对写入事务，因此后端需使用幂等键（例如 task/event/role）防止重试产生重复数据。

短期摘要保存在 `TaskSnapshot::summary`。压缩结果替换摘要和近期上下文；受保护事实及已检索归档保持独立。具体如何生成高质量语义摘要由 `IContextCompressor` 实现，Linux 的 `BoundedExtractiveCompressor` 仅按行截取文本，不理解语义。

长期归档需显式允许：`RetentionPolicy::archive_allowed`。归档检索通过 `search_archive` 完成；当前 Linux 实现是精确子串搜索，最多返回 4 条最新命中。语义/向量检索、持久化、加密、删除策略和跨设备同步均不属于现有核心实现。

### 模型维护的事实

受保护事实默认只能由调用方写入（`AgentEvent::protected_fact`）。参考 Letta / MemGPT 让 agent 用工具编辑核心记忆块的做法，`AgentCore::set_memory_tools(true)` 会向模型开放内置工具 `remember_fact`：

- 模型调用它时，核心把参数写成活跃任务的一条受保护记录，角色为 `MemoryRole::fact`，渲染为 `fact: ...`，之后的轮次都能看到，压缩时也不会丢。
- 留存和同步权限沿用当前事件（`retention`、`sync`），模型不能借此扩大用户给出的授权。
- 它和其他工具一样先经过目录检查和 `IToolPolicy`（工具名为 `kRememberFactTool`）。核心同步执行它，不经过执行器。
- 默认关闭：是否允许模型写入长期记忆由平台决定。开启后，`model_tool_catalog()` 返回"执行器目录 + 内置工具"，适配器据此声明工具，例如 `ClaudeInferenceEngine::set_tools(claude::tools_from_catalog(...))`。目录已满时它返回 `false`，不会悄悄漏掉内置工具。
- 事实变化时不删除旧事实：模型调用 `invalidate_fact`，参数为旧事实原文，或者只有它包含的一段文本。存储层（`ITaskMemory::invalidate_fact`）先找正文完全相等的记录，否则要求只有一条记录包含该文本。命中多条时返回 `ambiguous`，让模型给出更具体的文本，不会猜。选中的事实从受保护召回中移除，归档副本记下失效时间。思路参考 Graphiti 的 `invalid_at`：保留"以前相信什么、何时不再成立"，而不是覆盖历史。之后的归档检索把它标成 `(no longer valid)`。存储不支持时返回 `unsupported`。

隐私注意：若调用方同时设置 `protected_fact=true` 与 `archive_allowed`，该事实在压缩前会进入归档。需要“保留在任务内但不进入长期归档”的敏感事实，应设 `task_only`。平台负责授权、数据加密、用户删除请求和保留期限。

## 6. Token 预算与滞回压缩

默认 `ContextBudget`：最大输入预算 4096 token，高水位 80%，低水位 50%。`max_tokens` 应是扣除 system prompt、工具 schema 和输出 token 预留后的实际输入预算。

1. 每次推理前，由 `ITokenCounter` 统计最终组装上下文；达到或超过高水位时触发压缩。
2. 压缩前调用 `archive_before_compression(task_id)`，保证允许归档的可回溯记录先被处理。
3. compressor 收到低水位对应的 `target_tokens`，返回新摘要和近期记忆。
4. 核心使用同一 token counter 重新计数；高于低水位即拒绝结果，不提交推理。
5. 只有复核通过后才写入压缩记忆和任务摘要；受保护事实/归档上下文不由 compressor 改写。

预算必须满足：`max_tokens > 0`、`0 < target_percent < trigger_percent <= 100`，且两个百分比换算后的 token 数均非零。token 计数失败、压缩器缺失、归档失败或压缩结果未达标都会显式报错。若固定内容本身（输入、标题、受保护事实、归档结果等）已超过低水位，当前核心不会擅自删除这些内容，而是失败；产品层应决定是否缩短输入、减少检索结果或向用户说明。

### 分级压缩与压缩日志

- `ChainedCompressor`（`include/agent/compressor_chain.hpp`，属于零依赖的 `agent_core`）按顺序串起至多 3 个压缩器，便宜的放前面：前一级失败，或者结果用同一个 `ITokenCounter` 计数后仍超过 `target_tokens`，就交给下一级。每一级拿到的都是**原始请求**，后面的 LLM 级不会受前面有损输出的拖累；最后一级的结果即使超标也照样返回，由核心照常报"未达标"。参考 OpenHands 的 pipeline condenser：确定性的截取往往已经够用，省掉一次模型调用。
- 压缩不再悄悄改写历史：SQLite 把每次压缩记进 `compactions` 日志，包括覆盖到的记录 `through_seq`、压缩产出和时间，参考 OpenHands 的 Condensation 事件。原文默认仍在压缩后删除（`history_per_task = 0`，最保护隐私）；调大这个上限后，最近的若干条原文会在压缩后保留，用于审计，或以后用更好的压缩器重新压缩。

生产 tokenizer 必须使用目标模型真实的 tokenizer，并对实际发送的 prompt 计数。Linux `ApproxTokenCounter` 使用约 4 字节估算 1 token，仅用于演示和确定性测试。

## 7. 固定容量参考

`FixedText<N>` 的 `N` 是底层数组大小，最多可保存 `N - 1` 个内容字节，剩余 1 字节用于 `\0`。超长赋值/追加返回 `false`，不会部分截断。

| 类型 | 数组大小 | 最大内容字节数 |
| --- | ---: | ---: |
| `Text` | 192 | 191 |
| `MemoryText` | 512 | 511 |
| `TaskTitle` | 64 | 63 |
| `TaskSummary` | 256 | 255 |
| `ToolName` | 32 | 31 |
| `ToolArgs` | 128 | 127 |

其他主要上限：任务目录 8，单次归档检索结果 4。Linux 验证适配器额外限制：事件队列 16、任务快照 8、每任务近期记录 12、每任务受保护事实 8、全局归档记录 32。超限时操作失败，不应将这些 Linux 数字误认为所有平台的强制值。

实时通道的值类型只含元数据：`RealtimePayload` 约 240 字节、`RealtimeEvent` 约 664 字节，媒体字节经 `RealtimeMediaView` 借用或在 adapter 自有池中持有，因此事件可在有界队列中整体复制。loopback 的媒体池为上传 4 槽 + 下行 8 槽，每槽 1 KiB。

## 8. 当前未实现的生产能力

- Linux router 不做语义意图分类；Linux inference、network 和 tool 都是确定性桩。`platform/claude/` 提供真实的 Claude Messages API 推理 adapter（libcurl，可选构建），用于主机平台端到端验证；路由、计数与压缩仍为桩。
- Linux store 不落盘、不加密、不跨进程保留；archive 只做精确子串搜索。持久化由 `platform/sqlite/` 的 SQLite store 提供（见 [storage.md](storage.md)），尚无语义检索与跨任务检索。
- Linux tokenizer 是字节近似；压缩器是抽取式截断，不是模型摘要。
- 尚无全局长期用户记忆、RAG 文档索引、跨任务语义检索或自动 PII 识别；工具授权按设备各一张能力清单（见 agent-boundaries.md），尚无跨设备的统一授权。
- 支持多个并行 turn（不同任务），但仍不支持多个独立 Agent 进程，也无持久化事件队列和自动重试机制。核心是多轮在途状态机，支持按等待计时的超时与显式取消，但没有自动重试；同一任务上的并发写入需应用层串行化（见第 3 节）。
- 多模态实时 API 已定义固定容量 session/turn/packet/event 契约并有 Linux loopback 验证；媒体字节不内嵌于公共事件类型。`RealtimeAgentBridge` 已实现实时 turn 到任务路由/记忆/本地工具的回传，但仍是验证级实现，且没有生产 WebSocket/WebRTC adapter。

新接入的生产功能应通过平台接口实现，或先评估后扩展核心值类型和接口；不要在 `agent_core` 中直接引入某个平台 SDK。
