# 开发、构建与测试

## 1. 环境要求

- CMake 3.16 或更新版本。
- 支持 C++17 的 GCC 或 Clang；MSVC 可尝试构建，但当前警告和 `-fno-exceptions` 配置仅针对 GNU/Clang。
- Linux demo 和测试不需要第三方依赖。

核心目标依赖 C++ 标准库中的固定容量组件，不依赖 Linux adapter。构建目录默认位于仓库根目录的 `build/`，并由 `.gitignore` 排除。

## 2. 构建与运行

可选依赖：libcurl（Claude / OpenAI 兼容云端引擎）、SQLite（持久化）、ffmpeg 命令行（眼镜模拟器的视频输入）、SDL3 + SDL3_ttf（眼镜模拟器的原生窗口，`brew install sdl3 sdl3_ttf`）、ONNX Runtime（眼镜模拟器的真实小模型，`brew install onnxruntime`）、zxing-cpp（眼镜模拟器的二维码解码，`brew install zxing-cpp`）、llama.cpp（SoC 图文模型，`brew install llama.cpp`）。缺少时对应功能自动关闭。

完整构建、测试并运行 demo：

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/agent_linux_demo
```

推荐在发布验证时单独使用 Release 构建目录：

```sh
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release -j
ctest --test-dir build-release --output-on-failure
```

只构建可移植核心库，不构建 Linux demo 和测试：

```sh
cmake -S . -B build-core \
  -DAGENT_BUILD_LINUX_DEMO=OFF \
  -DAGENT_BUILD_TESTS=OFF
cmake --build build-core -j
```

主要 CMake 目标和选项：

| 名称 | 默认值 | 说明 |
| --- | --- | --- |
| `agent_core` | 始终构建 | 平台无关的 Agent 状态机、规则和任务栈 |
| `agent_linux` | demo 或测试开启时构建 | Linux 验证适配器 |
| `agent_linux_demo` | `AGENT_BUILD_LINUX_DEMO=ON` | 命令行交互 demo |
| `agent_device_sim` | demo 或测试开启时 | 设备侧极简仿真库（MCU 规则循环 + SoC 软件循环，IPC 帧传输，[device-sim.md](device-sim.md)） |
| `wanyi_device_sim` | `AGENT_BUILD_LINUX_DEMO=ON` | 设备侧进程内/双进程联调命令行 |
| `agent_core_tests` | `AGENT_BUILD_TESTS=ON` | 核心行为测试可执行文件 |

GNU/Clang 下 `agent_core` 启用 `-Wall -Wextra -Wpedantic -Wconversion -Wshadow` 和 `-fno-exceptions`；Linux adapter 启用常用警告。测试当前是一个自定义断言式可执行程序，通过 CTest 注册。

## 3. Linux demo 命令

| 输入 | 行为 |
| --- | --- |
| 普通文本 | 自动路由；没有活跃任务时创建任务，否则继续当前任务 |
| `/new <文本>` | 暂停当前任务并创建新任务 |
| `/resume <id> <文本>` | 恢复指定暂停任务 |
| `/archive <文本>` | 本轮记录显式允许归档 |
| `/important <文本>` | 本轮输入标记为受保护，并显式允许归档 |
| `/recall <短语>` | 搜索当前任务归档中的精确子串 |
| `tool:<文本>` | 触发 demo 推理 stub 的 echo 工具路由 |
| `remote:<文本>` | 触发 loopback 网络路由 |
| `/wake`、`/gesture` | 验证不经过推理的传感器规则 |
| `/threshold <值>` | 验证规则引擎调用 `sensor_alert` 工具 |
| `/quit` | 退出 demo |

示例：

```text
> 修复传感器驱动
> /new 规划周末出行
> /resume 1 继续检查驱动日志
> /quit
```

demo 的任务存储只在当前进程内存活，程序退出后不会恢复。它用于观察路由、快照、压缩和归档流程，不代表可直接部署的服务端。

## 4. 测试覆盖

完整的测试命令（三套预设、真机构建安装、眼镜链路互联自检）见 [testing.md](testing.md)。

当前 `tests/core_tests.cpp` 覆盖：

- 固定文本边界与溢出不变性。
- 默认不归档、显式授权归档、受保护任务记忆可回忆。
- reply、工具调用、远端委派及任务轮数更新。
- 新建任务时暂停旧任务、恢复快照和跨任务记忆隔离。
- 新建 `TaskStack`/`AgentCore` 时从已有存储恢复任务。
- 异步任务路由状态和歧义澄清不改变任务目录。
- 无推理后端时传感器规则仍可工作。
- 高水位压缩、低水位复核、压缩前归档和归档检索。
- 固定容量事件队列满载时拒绝新事件。
- 实时会话协商、端点模式拒绝/RTC 回退、turn 生命周期、上传背压、图片/视频分片、下行音频确认（`borrow_media` 借用字节）、文本 delta 与响应打断。
- 打断后音频 discontinuity 标记、`abort_media_frame` 丢弃计数，以及 `fail_transport()` 触发的 `RealtimePollStatus::failed`。
- 实时桥接：transcript 异步路由到任务、流式文本投递 sink 并仅在完成时落库、同任务续轮、`new_task` 提示切换任务、本地工具结果按 `call_id` 回传、打断不落库。
- 多轮在途并发：慢后端下两个事件同时到达后端、并行推进、各自完成一次；turn 槽有界不超限;不同任务的并发 turn 记忆互不泄漏。详见 [architecture.md](architecture.md) 的「并发模型」。

运行单测：

```sh
ctest --test-dir build --output-on-failure
```

直接运行测试二进制可看到简短结果：

```sh
./build/agent_core_tests
```

可选 UndefinedBehaviorSanitizer 验证：

```sh
cmake -S . -B build-ubsan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=undefined"
cmake --build build-ubsan -j
ctest --test-dir build-ubsan --output-on-failure
```

`tests/agent_core_unit_tests.cpp` 用可配置的故障注入假后端逐分支验证核心契约（23+14 组：原有失败路径/任务栈/工具/审批/取消/目录，以及自动重试与优化器、`delegate_agent` 子 agent、跨会话用户事实、隐式会话策略 `SessionPolicy`、空闲整理 `IMemoryCurator`）；`tests/core_tests.cpp` 用 Linux 确定性适配器做端到端行为回归。

测试使用确定性 stub，可复现地验证核心编排，但不能证明真实模型输出质量、网络重试行为、磁盘掉电一致性或多线程安全。新增持久化 adapter 时应另加故障注入、重启恢复和容量耗尽测试；新增并发队列时应加线程/ISR 场景测试。

## 5. 目录与代码导航

| 路径 | 职责 |
| --- | --- |
| `include/agent/types.hpp` | 固定容量领域对象、事件、路由决策和上下文 |
| `include/agent/platform.hpp` | 平台接口及异步调用约定 |
| `include/agent/realtime.hpp` | 实时多模态 session/turn/packet/event API |
| `include/agent/realtime_bridge.hpp`、`src/realtime_bridge.cpp` | 实时 session 到任务路由、记忆与本地工具的应用层桥 |
| `include/agent/agent_core.hpp`、`src/agent_core.cpp` | 编排主循环与异步状态机 |
| `include/agent/task_stack.hpp`、`src/task_stack.cpp` | 活跃任务管理、快照与恢复 |
| `include/agent/fixed_text.hpp` | 不动态分配的固定容量文本类型 |
| `include/agent/basic_rules.hpp`、`src/basic_rules.cpp` | 基础传感器规则示例 |
| `platform/linux/linux_adapters.*` | Linux 确定性验证 adapter |
| `platform/linux/realtime_loopback.*` | 实时 session API 的有界 loopback adapter |
| `app/linux_demo.cpp` | CLI 输入解析、对象装配和 tick 驱动 |
| `tests/core_tests.cpp` | 行为回归测试 |

详细架构、状态和内存语义见 [architecture.md](architecture.md)；平台移植步骤见 [porting.md](porting.md)。

## 6. 新增平台 adapter 的契约

实现接口时请遵守 `include/agent/platform.hpp` 中的约定：

1. `submit()` 返回前复制调用方传入的数据；核心提交后可能重用自己的事件和上下文对象。
2. `poll()` 必须有界、非阻塞；未完成返回 `pending`，成功返回 `ready`，失败返回 `failed`。
3. 所有接口方法标记为 `noexcept`。实现内部应处理资源错误，不能让异常越过 ABI 边界。
4. 在核心 tick 路径上避免无界 I/O、等待锁和不可控分配。若平台 SDK 只能阻塞，使用独立 worker 并通过有界队列传递结果。
5. tokenizer 应对最终 prompt 精确计数；压缩器返回后由核心复核低水位，不能假设估算一定准确。
6. `archive_allowed` 记录必须在 `remember()` 成功返回前可靠提交；归档写满时失败，不可静默覆盖历史。
7. 受保护事实应独立保留且不可因近期记忆环形覆盖而丢失。容量不足时返回失败，并由上层处理。
8. `IAgentOutput::publish()` 可能失败；调用方应定义输出队列满载时的背压/持久化策略。
9. 实时媒体 `send()` 返回 `accepted` 才表示 adapter 已复制 `payload.size` 字节到自有有界队列；`would_block` 时原序号原包重试。`payload.size` 必须等于 `media.size`。`session_ready` 必须报告实际协商结果。
10. 下行音频事件标记 `requires_ack` 时，先 `poll()` 拿到元数据，再 `borrow_media()` 复制到有界播放队列，最后 `acknowledge()`；不能在播放队列满时提前归还窗口。借用视图只在事件被确认前有效。
11. 打断（`interrupt`/`abort_media_frame`）丢弃已入队音频时必须标记后续音频 `payload.discontinuity`，不得静默续接。

`cancel(id)` 必须幂等、忽略未知 id，取消后该 id 的 `poll()` 返回 `failed` 且不再占用资源；无法回收工作的后端可保留默认空实现，但必须自行限制被放弃请求的资源占用时间。接口不提供事务或并行 turn；自动重试由核心统一处理（`AgentLimits::max_retries` + 退避 + 可选的 `IRetryAdvisor`，见 [architecture.md](architecture.md)「自动重试与优化器」），adapter 只需让 `poll()` 如实返回 `failed`，不要自己静默重试后仍报同一个 request id。可选扩展接口 `ISubAgentRunner`、`IRetryAdvisor`、`IMemoryCurator` 都有默认空实现/可传 `nullptr`，不影响现有 adapter。

实时多模态 API 和首版 wire protocol 见 [realtime-api.md](realtime-api.md)。当前 loopback 只验证 API 语义，不连接真实模型服务。

## 7. 推荐开发流程

1. 从领域行为和可观察失败条件开始，在 `tests/core_tests.cpp` 增加回归用例。
2. 只有跨平台必需的状态和抽象才进入 `include/agent/` 或 `src/`；OS、数据库、网络 SDK 留在平台目录。
3. 所有新增核心数据先设定容量与溢出行为，再实现流程，避免默认无限增长。
4. 异步操作按 submit/poll 建模，不在 `tick()` 内等待。
5. 本地运行完整 CMake/CTest；涉及内存和边界的变更再跑 UBSan。
6. 检查 README 和架构文档是否仍准确，明确标注 stub、限制和后续工作。
