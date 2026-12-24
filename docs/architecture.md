# 架构与设计原则

本文描述当前仓库中已经实现的 C++17 Agent 核心。平台接入和生产服务中尚未落地的能力会明确标为“适配器职责”或“后续工作”。

## 1. 设计目标

### 单一交互流，多个后台任务

面向用户的 UI 可以始终保持一条连续对话流，不要求用户手动创建或切换会话。内部仍为每个独立目标维护 `TaskId`、任务摘要和任务记忆。路由器根据输入决定继续当前任务、创建新任务、恢复暂停任务或要求用户澄清。任务 ID 是运行时与诊断信息，不要求 UI 将其暴露为会话切换控件。

用户不该感知“会话”本身：`AgentCore` 隐式地管理会话——在问路由器之前，自己判断一条消息是否已经是一段新会话（长时间沉默后自动 `new`），以及当前任务是否该先折叠历史（每 N 轮主动 `compact`，见 `SessionPolicy`）。跨任务的用户事实（`MemoryContext::user_facts`）把前后会话连成同一个人的连续助理，用户看到的是一个一直在跑的会话。**恢复（resume）** 某个暂停任务仍由路由器或事件提示（`TaskRouteHint::resume_task` + `requested_task_id`）决定，核心的间隔规则不覆盖显式提示。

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
include/agent/platform.hpp        核心依赖的接口契约（含 ISubAgentRunner / IRetryAdvisor / IMemoryCurator）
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
| `waiting_sub_agent` | `delegate_agent` 委派的子 agent 正在运行（无父级后端在途） | 结果作为工具步骤交回推理；失败/超时按重试机制处理，用尽后作为失败步骤交回模型 |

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
- **失败交给模型**：模型发起的工具失败、超时或提交被拒（`submit` 失败）不会直接结束本轮，而是作为 `failed = true` 的步骤（结果固定为 `"tool failed"` / `"tool timed out"` / `"tool submission failed"`）交回模型，由模型决定换个办法或向用户说明。实时 bridge 的工具超时和失败同样以 `"tool timed out"` / `"tool failed"` 作为该 `call_id` 的结果回传。规则引擎发起的工具调用不经过模型，仍是"结果即回复、失败即报错"。
- **请求只追加**：同一轮的每次推理都带着相同的事件、任务快照和记忆，只是 `steps` 变长。这让后端可以把历史构造成只追加的对话（Claude 的 thinking 块校验与提示缓存都依赖这一点）。
- **续接句柄**：`AgentDecision::continuation` 是后端自定义的不透明句柄，核心原样放回对应 `ToolStep`。Claude 适配器用它找回自己记录的 assistant 原始内容（含 thinking 块），下一步原样回放并附上 `tool_result`；记录已被淘汰时 `submit` 失败，不会回放被改动过的历史。
- **步骤不入记忆**：工具步骤是本轮的临时状态，结束后丢弃；任务记忆只写用户输入和最终回复。
- **工具审批**：见下一节。
- **token 预算**：`ITokenCounter` 只在第一次推理前统计上下文，不包含工具步骤。`ContextBudget::max_tokens` 需要为最多 `kToolStepCapacity` 个步骤（每步约 名称 32 + 参数 128 + 结果 192 字节）预留空间。

### 工具目录

执行器通过 `ISystemToolExecutor::describe(ToolCatalog&)` 声明自己提供的工具（至多 `kToolCatalogCapacity = 16` 个），每个包含工具名、给模型看的说明、参数说明和 `user_only` 标志，思路同 xiaozhi-esp32 固件里的 `AddTool` / `AddUserOnlyTool`。这样模型看到的工具清单和设备实际能执行的清单出自同一处，不会各写一份后渐渐不一致。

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

### 多 agent 委派（`delegate_agent`）

`AgentCore::set_delegation_tools(true)`（需在空闲时调用，且构造时注入了 `ISubAgentRunner`）向模型开放内置工具 `delegate_agent`：

- 模型返回 `call_tool("delegate_agent", "<子任务>")` 时，核心不经过 `ISystemToolExecutor`，而是构造 `SubAgentRequest{parent_task_id, event_id, prompt, context}` 交给 `ISubAgentRunner::submit()`，进入 `waiting_sub_agent`。子 agent 异步运行，核心轮询 `poll()`；等待超时沿用 `AgentTimeouts::wait_timeout_ms`，超时会 `cancel()` 子 agent。
- **有界交接**：`context` 只带父任务的标题、摘要和用户长期事实（`task: …` / `summary: …` / `user: …`），子 agent 看不到父任务的逐字对话或工具历史。子任务是模型给的 `ToolArgs`（非空；空则作为失败步骤 `"empty sub-task"`）。一次委派计为一个工具步骤（受 `max_tool_steps` 限制）。目录已满时 `model_tool_catalog()` 返回 `false`，不会悄悄漏掉它。
- 子 agent 结果作为 `ToolStep` 交回模型；失败、超时或 `submit` 被拒会先走自动重试（见上一节），用尽后模型收到失败步骤（`"sub-agent failed"` / `"sub-agent timed out"` / `"sub-agent submission failed"`），可以换个办法或向用户说明。多个在途 turn 可以各自委派一个子 agent（每个 turn 槽一个）。
- Linux 验证适配器提供确定性的 `StubSubAgentRunner`；生产端可把子任务交给同一状态机的独立实例、另一个模型或远端代理。工具名保留：启用时它会遮蔽执行器目录里的同名工具。

### 跨会话用户记忆（`user_facts`）

`MemoryContext` 增加 `user_facts`（及 `user_facts_truncated`），由 `ITaskMemory::recall_user_facts()` 在每轮装配上下文时填充：它跨任务、跨会话存在，与当前 `TaskId` 无关，是“用户是一个持续被服务的人”的载体。`AgentCore` 不暴露“会话列表”给用户；用户事实让新任务天然记得用户。存储层（Linux 与 SQLite）的实现：

- **提升**：模型通过 `remember_fact` 写入的受保护事实同时调用 `promote_user_fact(task_id, match, at_ms)` 提升为长期用户事实（存储在容量内、按文本去重）。不是受保护事实的普通记录不会自动提升；是否允许模型写长期记忆仍由平台通过 `set_memory_tools` 决定。
- **召回**：`recall_user_facts` 先返回合并后的用户画像（`user_profile`，由空闲整理写入），再返回尚未并入画像的已提升事实，每条渲染成 `"user: <事实>"` 加换行；超容量时置 `truncated`。失败会让本轮以 `"task memory recall failed"` 错误结束，不会静默丢事实。
- **纠正与删除**：`invalidate_fact` 删除受保护事实时一并删除它对应的用户事实；`erase_task` 删除该任务提升的用户事实。SQLite v6 的 `user_facts` 表随任务外键级联；画像在 `user_profile` 单行表。
- **注入模型**：推理适配器把 `user_facts` 渲染为单独一节（Claude/OpenAI 的 `About the user`，见 `platform/claude/claude_messages.cpp`），系统提示说明它与任务内的 `Protected facts`/`Recent turns` 的区别。链路层的 `write_memory`/`read_memory` 只在非空时输出 `user_facts`/`user_facts_truncated`，无用户记忆的帧与旧协议逐字节一致。

### 长期记忆模块（`LongTermMemory`）

长期记忆是核心模块（`include/agent/long_term_memory.hpp`、`src/long_term_memory.cpp`）：分层（core/insights/notes/warm/archive）、多级分类（模型运行时自建，最多 4 层）、不可变历史（supersede 标记归档）、`fold` 空闲折叠、`recall_query` 回忆并提升 warm/archive 命中、`history` 版本对比、`consolidate_duplicates` 合并近似重复、`LongTermMemoryStore` 每轮把预算内视图拼进 `user_facts`、`LongTermMemoryCurator` 实现空闲整理。平台只实现 `ILongTermMemoryIo`（原始行存储：rewind/next/begin_write/write/commit），主机端为 `MarkdownMemoryIo` 读写 `memory.md`。

### 空闲整理归档（`IMemoryCurator`）

用户记忆会随使用积累零散、重复的事实，不适合每轮都整理。核心在**没有在途 turn 且安静了 `ConsolidationPolicy::idle_delay_ms`** 之后，自动发起一次整理（`start_consolidation()`，也允许手动调用），并用 `min_interval_ms` 限制两次整理的起始间隔：

- 整理器（`IMemoryCurator`）收到 `MemoryConsolidationRequest{user_facts, target_bytes, wall_ms}`——当前召回的完整用户事实、软字节上限和平台墙钟——它异步返回 `MemoryConsolidationResult{user_facts, changed}`。`changed = true` 时核心调用 `replace_user_facts()` 写回合并后的画像，并折叠已被画像包含的已提升事实。
- 整理期间 `TickResult` 为 `waiting`（或在完成的那个 tick 为 `progress`），有 turn 进来时立即让位（turn 优先；整理只在空闲时运行）。整理器超时沿用 `wait_timeout_ms` 并 `cancel()`；整理失败、结果为空或 `changed = false` 都不改变现有记忆。时钟用 `tick(now_ms)`，墙钟通过 `set_wall_clock_ms()` 提供（用于给画像打时间或让远端整理器做更聪明的合并）。
- Linux 验证适配器提供确定性的 `StubMemoryCurator`（按整行截到 `target_bytes`）；生产端可以用模型做“合并重复、去掉过时偏好、压缩成一句话画像”的语义整理。

### 工具审批

手机和眼镜的工具目录、审批策略和给模型的边界说明都从同一张能力清单生成（`CapabilityPolicy`、`build_tool_catalog`），见 [agent-boundaries.md](agent-boundaries.md)。下面是核心的审批机制。

每次工具调用执行前，核心先问可选的 `IToolPolicy::check(request, origin)`，得到 `allow`、`deny` 或 `ask`（未注入策略时全部允许）。策略必须同步且有界，例如本地规则表，不能是网络往返。Linux 的 `StaticToolPolicy` 按工具名查表，未列出的工具默认拒绝。

- `deny`：工具不执行。模型发起的调用以失败步骤 `"tool denied by policy"` 交回模型；规则引擎发起的调用直接让本轮失败。
- `ask`：核心发布 `kind = ResponseKind::approval_request` 的响应（文本为 `"<工具名>: <参数>"`，放不下时只放工具名；带 `event_id` 与 `task_id`，完整请求可通过 `pending_approval()` 读取），然后进入 `waiting_approval`，此时没有后端在途。平台拿到用户的回答后调用 `resolve_approval(true/false)`（第一个待审批 turn）或 `resolve_approval(event_id, true/false)`（指定事件，多个 turn 可同时待审批）；`pending_approvals()` 列出所有待审批的事件 id 和工具。批准就执行工具；拒绝就记为 `"tool denied by user"`，处理方式与 `deny` 相同。
- 审批超时：`AgentTimeouts::approval_timeout_ms` 使用 `tick(now_ms)` 的时钟计时，到期按拒绝处理（`"tool approval timed out"`）；`0` 表示一直等。人工确认通常比后端等待长得多，所以它与 `wait_timeout_ms` 分开设置。
- `cancel_turn()` 会放弃待审批的调用，工具不执行。
- 掉电或重启：待审批状态和 turn 的其余状态一样只在内存中，重启后整轮丢失，工具不会执行。这是安全的默认行为；需要"重启后继续等审批"时，再把在途 turn 持久化。
- 实时 bridge 可注入同一个策略，`ask` 在那里按拒绝处理，见 [realtime-api.md](realtime-api.md) 第 7 点。

`TickResult` 的意义：

- `idle`：当前没有可处理事件，或核心已回到空闲且没有新进展。
- `progress`：本次调用推进了状态、提交了工作或发布了响应。
- `waiting`：异步后端仍处于 `PollStatus::pending`，调用方之后应再次 tick。
- `error`：本轮在重试与优化器判断之后仍无法继续，已发布错误响应并返回空闲（见下面的自动重试）。

后端 `poll()` 必须有界且非阻塞。异步后端（router、compressor、inference、network、tool、sub-agent）都有 `cancel(id)`：放弃请求时核心调用它，后端应释放资源并让之后的 `poll(id)` 返回 `failed`；默认实现为空操作。`AgentCore` 是单消费者状态机，不承诺可被多个线程并发调用。

### 自动重试与优化器（`IRetryAdvisor`）

可重试的阶段（路由、压缩、推理、网络、规则/模型工具、子 agent）失败或超时后不再立刻结束本轮，而是走统一的 `handle_failure`：

1. **提示用户**：每次安排重试前发布一条 `ResponseKind::retry_notice` 响应（`is_error = false`，文本为 `"retrying after error: <原因>"`），让 UI 显示“出了点问题，正在重试”。平台用 `isRetryNotice`（iOS）/ `is_retry_notice`（Android）区分它与普通回复。
2. **有界自动重试**：`AgentLimits::max_retries` 是同一阶段在一个轮次内自动重试的上限（默认 `0` 关闭，保持旧行为；大于 254 的值会被钳到 254，避免饱和计数器导致无限重试）。每次重试按 `retry_backoff_ms * 2^(n-1)` 指数退避，上限 `retry_backoff_max_ms`，并钳在 `uint32_t` 范围内（不会回绕成很短的等待）；退避在 `tick(now_ms)` 的时钟上计时，无时钟的 `tick()` 在下一个 tick 立即重试。阶段成功后计数清零（`reset_retry_stage`），同一轮里后续阶段重新计数。
3. **用尽后交给优化器**：自动重试耗尽时，若注入了 `IRetryAdvisor` 且本轮已获得的额外轮数小于 `max_advisor_rounds`（默认 `1`），核心调用 `advise(RetryContext{stage, error, attempts, max_auto_retries, extra_rounds_used}, guidance)`：
   - 返回 `RetryAction::retry`：允许再跑一整轮自动重试（`extra_rounds_used` 加一，计数归零），`max_advisor_rounds` 封顶；
   - 返回 `RetryAction::stop`：本轮结束并发布错误；`guidance` 非空时用它作为给用户的提示（替换原始错误文本），否则用原始错误。
   没有 advisor 或轮数已满时直接停止。
4. **规则引擎工具与子 agent 的失败**：模型发起的工具失败/超时仍会交给模型一个失败步骤（不直接结束本轮），但底层阶段本身（例如规则引擎的 `sensor_alert` 工具、`delegate_agent` 的子 agent）也享受自动重试与提示；重试用尽后，模型工具退回失败步骤交回模型，规则工具才以错误结束。
5. **不可重试的失败**保持原样直接报错：内存写入、token 计数、非法预算、工具步数上限、被取消的轮次、澄清缺失等。
6. **观测与状态**：每次重试记 `TraceKind::retry_scheduled`（`state` 指明阶段，`detail` 为错误），停止记 `TraceKind::retry_stopped`（`detail` 为最终提示）；`turn_attempts(slot)` 可读当前连续失败次数。`cancel_turn()` 在退避等待中同样生效并发布 `"turn cancelled"`。

Linux 验证适配器里的 `StubSubAgentRunner` 等桩可用于演示端到端流程；生产端应提供带真实预算的 `IRetryAdvisor`（例如按错误类型决定是否延长、给出用户可执行的建议）。

### 并发模型：多轮在途

`AgentCore` 内部没有线程、锁或原子量，但它现在同时推进**多个 turn**：`turns_` 是一个固定容量（`kMaxConcurrentTurns`，默认 4）的 turn 槽数组。`tick()` 每一轮先推进所有在途 turn 各一步（每个 turn 只 poll 一次自己的后端），再用空闲槽从事件队列取新事件启动新 turn。因此多个查询可以真正并行——例如"同时检索不同内容"。

- **turn 与任务绑定**。每个 turn 在路由后绑定一个 `TaskId`，并持有自己的事件与 `MemoryContext`/工具步骤，互不共享；后端请求对象在各自的 `submit_*` 里构造（后端契约要求 `submit` 返回前复制请求数据），turn 槽里只保留提交与轮询之间真正需要复用的状态（压缩复核用的任务快照等）。`Turn` 约 8 KB、`AgentCore` 约 37 KB（之前约 24 KB / 100 KB）。
- **切任务不打断在途 turn**。`new_task`/`resume_task` 只 suspend **没有在途 turn 的**活跃任务；有 turn 正在用的任务保持 active。`AgentCore` 在 turn 绑定任务时把它注册进 `TaskStack::register_live_task()`，释放时注销；任务栈的切换（包括通过共享同一 `TaskStack` 的 `RealtimeAgentBridge` 发起的切换）依据 live 集合保护这些任务，不再需要每个调用方传 live 数组。
- **有界**。turn 槽固定容量；当所有槽都忙时，新事件留在队列里（不启动第 5 个 turn），队列满则 `try_push` 失败。后端请求也应各自有界（Linux 验证适配器为每后端 `kMaxInFlightRequests` 个）。
- **线程边界仍在 `IEventQueue` 和 `IAgentOutput`**；`AgentCore` 本身仍是单消费者，必须由**一个**执行上下文调用 `tick()`，不承诺多线程并发调用。
- **共享任务的并发写入需上层串行化**。两个 turn 落在同一任务上时，`update_summary`/`record_turn` 会互相覆盖对方的快照字段；核心不提供跨 turn 事务。要"不同任务并行"没问题，要"同一任务并行"请由应用层避免。

- **仍不支持多个独立 Agent 进程**。多个 turn 共享一个 `AgentCore`、事件队列与存储；要各自独立的 agent，仍须起多个实例。
- **可取消**。`cancel_turn()` 放弃**所有**在途 turn：对每个正在等待的后端调用 `cancel(id)`，为各自事件发布 `is_error` 的 `"turn cancelled"` 响应并释放槽位；被放弃的 turn 不写入任务记忆（任务路由若已生效，任务栈变更保留）。没有在途 turn 时返回 `false`。它与 `tick()` 一样只能由单一消费者线程调用。
- **单步等待超时**。构造时传入 `AgentTimeouts{wait_timeout_ms}` 并使用 `tick(now_ms)`（单调毫秒时钟，`uint32_t` 回绕安全）。每个 turn 的后端等待持续 `pending` 达到上限时，核心取消**该 turn** 的请求并发布 `"<阶段> timed out"` 错误，其他 turn 不受影响。上限按每个 turn 的单个等待计时，不是整轮总时长；`0` 关闭超时。无参 `tick()` 没有时钟，永不超时；在 `tick()` 下开始的等待从第一次 `tick(now_ms)` 起计时。由 `test_wait_timeout_cancels_backend`、`test_cancel_turn_releases_backend` 固定。

实时多模态通道（`IRealtimeSession` + `RealtimeAgentBridge`）与上述模型并列且互不阻塞：实时 session 由自己的 owner 驱动 `pump()`，bridge 借用 `TaskStack`/`ITaskMemory` 但不进入 `tick()` 的状态机。bridge 有自己的等待上限（`set_wait_timeout_ms`）和 `reset()`，语义见 [realtime-api.md](realtime-api.md) 第 6 点。两者共享同一个 `TaskStack` 时（`AgentCore::tasks()` 可传给 bridge），任务栈的 live 注册表保护 core 在途 turn 绑定的任务不被 bridge 的切换挂起；但两个驱动仍需由应用层安排在同一线程（或串行化），核心不提供跨两者的事务。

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
| `retry_scheduled` | 某阶段失败后将按退避重试（`state` 指明阶段，`detail` 为错误） |
| `retry_stopped` | 自动重试与优化器判断后停止（`detail` 为最终给用户的文本） |
| `session_decision` | 隐式会话策略的决定（`detail` 为 `"new"` 或 `"compact"`） |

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
| `user_facts` | 跨任务/会话的用户事实（合并画像 + 已提升事实），见「跨会话用户记忆」 |
| `user_facts_truncated` | 用户事实超出 `MemoryText` 容量时置位 |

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

- `ChainedCompressor`（`include/agent/compressor_chain.hpp`，属于零依赖的 `agent_core`）按顺序串起至多 3 个压缩器，便宜的放前面：前一级失败，或者结果用同一个 `ITokenCounter` 计数后仍超过 `target_tokens`，就交给下一级。每一级拿到的都是**原始请求**，后面的 LLM 级不会受前面有损输出的拖累；最后一级的结果即使超标也照样返回，由核心照常报"未达标"。它同时容纳最多 `kMaxConcurrentRequests = 4` 个请求（与 `AgentCore::kMaxConcurrentTurns` 一致），多个并发 turn 可以各自压缩；单个 stage 只支持单请求时，第二个 `submit` 会被拒并使该请求失败，不影响其他请求。参考 OpenHands 的 pipeline condenser：确定性的截取往往已经够用，省掉一次模型调用。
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
- 已有跨会话用户记忆（`ITaskMemory::recall_user_facts`/`replace_user_facts`/`promote_user_fact`）和空闲整理接口（`IMemoryCurator`），但语义整理器（真正用模型合并/摘要画像）和跨设备同步仍属适配器/后续工作；RAG 文档索引、跨任务语义检索、自动 PII 识别也尚未实现。工具授权按设备各一张能力清单（见 agent-boundaries.md），尚无跨设备的统一授权。
- 支持多个并行 turn（不同任务）与 `delegate_agent` 子 agent 委派，但仍不支持多个独立 Agent 进程，也无持久化事件队列。核心已有有界的自动重试（`AgentLimits::max_retries` + 退避 + `IRetryAdvisor` 优化器）和隐式会话策略（`SessionPolicy`），生产端需要注入自己的 advisor/curator 实现；同一任务上的并发写入需应用层串行化（见第 3 节）。
- 多模态实时 API 已定义固定容量 session/turn/packet/event 契约并有 Linux loopback 验证；媒体字节不内嵌于公共事件类型。`RealtimeAgentBridge` 已实现实时 turn 到任务路由/记忆/本地工具的回传，但仍是验证级实现，且没有生产 WebSocket/WebRTC adapter。

新接入的生产功能应通过平台接口实现，或先评估后扩展核心值类型和接口；不要在 `agent_core` 中直接引入某个平台 SDK。
