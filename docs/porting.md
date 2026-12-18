# 平台移植指南

目标是复用状态机、任务调度和记忆策略，而不是强求所有端使用同一套网络、推理或存储实现。先构建 `agent_core`，再按平台能力实现 `include/agent/platform.hpp` 的接口。

## 1. 移植原则

- **核心不感知 OS**：不在核心引入 JNI、Objective-C、POSIX、RTOS 头文件或平台 SDK。
- **核心无动态容器，UI 有界元素**：核心值类型用 `FixedText`/`std::array`，超限失败返回；UI 图元允许动态容器但数量上限是编译期常量。两者边界、超限行为和移植时各层纪律见 [ui-boundaries.md](ui-boundaries.md)。
- **能力按端注入**：某端没有本地 LLM、网络或系统工具时，对应可选依赖传 `nullptr`；调用到该能力时核心返回明确错误。
- **主路径有界**：`tick()`、队列操作、存储操作和 `poll()` 不应长时间阻塞。慢操作交给 worker/RTOS 任务处理。
- **内存预算先行**：统计对象静态大小、任务栈、线程/任务栈、DMA 与推理 arena；调低类型容量时同步更新测试和上下游协议。
- **实时路径与 Agent 路径分离**：ISR 仅采样/入有界队列，不运行路由、摘要、推理、网络或阻塞存储。
- **数据策略不隐式升级**：设备端必须明确标注受保护事实和归档授权，并提供删除、加密和保留周期策略。

## 2. 平台接口清单

| 接口 | 必需性 | 平台实现要点 |
| --- | --- | --- |
| `IEventQueue` | 必需 | 有界事件队列；多生产者/ISR 场景需安全实现并定义溢出策略 |
| `ITaskSnapshotStore` | 必需 | 保存、加载、列举快照；若需重启恢复则使用持久化原子写入 |
| `ITaskRouter` | 必需 | 异步选择继续/新建/恢复/澄清；可在手机或云端完成语义分类 |
| `ITaskMemory` | 必需 | 任务记忆、受保护事实、归档、检索和压缩结果持久化 |
| `ITokenCounter` | 必需 | 对目标模型实际输入格式精确计数 |
| `IRuleEngine` | 必需 | 快速本地确定性规则；适合唤醒、手势、硬阈值等逻辑 |
| `IAgentOutput` | 必需 | 有界发布用户响应；处理 UI/IPC 队列背压 |
| `IContextCompressor` | 条件可选 | 可能触发高水位压缩时必须提供；否则该请求会报错。可在端侧或远端实现，核心会复核压缩后 token |
| `IInferenceEngine` | 条件可选 | 普通文本默认会提交推理；仅当规则引擎能处理该产品接收的全部事件时才可不提供 |
| `INetworkClient` | 可选 | 云端 Agent/服务请求；必须有超时、断网和取消/过期策略 |
| `ISystemToolExecutor` | 可选 | OS 能力封装；必须做权限校验、参数校验和最小权限控制 |
| `IRealtimeSession` | 实时多模态场景需要 | 长连接双向控制和媒体事件；媒体队列有界，时间戳/序号、消费确认和打断语义明确 |
| `ISubAgentRunner` | 可选 | `delegate_agent` 工具的子 agent 运行器（每个在途 turn 至多一个异步子任务）；可交给独立 AgentCore 实例、另一个模型或远端代理 |
| `IRetryAdvisor` | 可选 | 自动重试用尽后的“优化器”：同步、有界地决定停止（可给出给用户看的建议文本）还是再给一轮有界重试 |
| `IMemoryCurator` | 可选 | 空闲时整理跨会话用户事实（`recall_user_facts` → 合并 → `replace_user_facts`）的异步整理器；需要平台提供墙钟（`set_wall_clock_ms`） |

所有接口继承虚析构并使用 `noexcept`。对 submit/poll 异步接口：`submit()` 必须复制入参并快速返回 request ID；`poll()` 不阻塞，结果要写入调用者提供的固定容量对象。request ID 应能识别陈旧结果，失败不得返回部分伪造成功数据。

`AgentCore` 持有接口引用或指针，故接口对象生命周期必须长于核心对象。传入空指针代表该能力不可用；一旦流程需要该能力，核心会返回错误，而不是自动模拟成功。核心状态只允许一个执行上下文访问。若 UI、音频、传感器或网络线程并发产生事件，应在线程安全队列处分界，而不是并发调用 `AgentCore::tick()`。

`IRealtimeSession` 是事件驱动接口：控制方法快速返回 `RealtimeResult`，媒体/服务端状态通过 `poll()` 异步交付；`would_block` 不代表数据已发送，必须按原序号重试。生产实现可由单独 I/O worker 驱动，但公开 API 的 session 状态应由一个 owner 线程串行操作。

实时会话的 C++ 调用、控制消息和 52 字节媒体包头格式见 [realtime-api.md](realtime-api.md)。实时 session 是设备/用户的通信会话，不等同于 Agent `TaskId`；一个长连接可跨多个任务 turn。

## 3. Linux 服务端

Linux 是行为和算法验证基线。当前仓库只带有内存型验证 adapter。生产替换建议按独立 adapter 实现：

- `IEventQueue`：服务内部有界队列，并设置清晰的拒绝、背压或优先级丢弃规则。
- `ITaskSnapshotStore` / `ITaskMemory`：SQLite 或其他事务数据库；保护快照状态转换和记忆提交一致性，做好加密、迁移和删除。若要跨会话用户记忆，实现 `recall_user_facts`/`replace_user_facts`/`promote_user_fact`（默认实现返回空/false，不影响只做任务记忆的端）。
- `ITaskRouter`：模型或分类器判断任务延续/切换；输入包括活跃任务和有限暂停任务目录，歧义应返回 `clarify`。
- `ITokenCounter`：按实际模型模板、系统提示和工具 schema 计数。
- `IContextCompressor`：生成结构化短期摘要，并原样保留受保护事实字段；摘要写入前核验容量。
- `IInferenceEngine` / `INetworkClient`：异步请求池，带 deadline、限流、重试预算和请求追踪 ID。
- `ISystemToolExecutor`：工具 allowlist、参数 schema、超时、审计和授权检查。

若在 Linux 使用 `std::thread`、gRPC、Protobuf、SQLite 或 llama.cpp，尽量将这些依赖限制在 adapter/应用目标，不传入公共核心值类型，也不让库的全局状态隐式影响 AgentCore。

## 4. Android

使用 Android NDK 将纯 C++ 核心编译进 `.so`。JNI/Kotlin 层负责生命周期、权限、网络与系统服务桥接；不要让 JNI 对象或 `JNIEnv*` 进入核心库。

注册了 port 库（见下）后，可以直接复用的部分和 iOS 完全一致：

| 层 | 来源 | 说明 |
| --- | --- | --- |
| 核心 + 可移植 adapter | `cmake/port_library.cmake` 的 core 源列表 | 与 iOS 同一份代码，含 `platform/linux` 的验证 adapter（它本身就是可移植主机代码） |
| 模型协议映射 | `platform/claude`、`platform/openai` | 无传输，纯请求/响应映射 |
| libcurl 传输 + 路由器 + 引擎 | `platform/http`、`platform/claude/claude_inference`、`platform/openai/openai_inference` | `http::HttpClient` 是 Apple `AppleMessagesClient` 的主机版；`http::CurlModelTaskRouter` 是 `AppleModelTaskRouter` 的对应实现 |
| 眼镜链路 | `platform/link` | POSIX TCP、配对、RPC、通知过滤 |
| SQLite 持久化 | `platform/sqlite` | 需自备 sqlite3（见下） |

`android/CMakeLists.txt` 用 `wanyi_add_port_library()` 把这些编成一个静态库 `wanyi_agent`，供 JNI 门面链接进 `libwanyi_agent.so`。主机上由根 `ctest` 的 `port_wiring_tests` 和 `http_router_tests` 验证同一份源列表能编译、链接并工作：

```sh
cmake --preset strict -DAGENT_BUILD_PORT_LIBRARY=ON   # 构建 wanyi_port_check
ctest --test-dir build-strict -R "port_wiring|http_router|android_facade"
```

**门面层已实现**：`platform/android/android_agent.{hpp,cpp}`（`agent::android_app::AndroidAgent`）是 iOS `AGTAgent` 的 C++ 对应物——单核心线程，公开 API 可跨线程调用，回调经 `Callbacks::dispatch` 投递。它不含任何 JNI/Android 类型，由 `android_facade_tests` 在主机上驱动完整对话和眼镜链路。JNI 层只需：Java `String`/`byte[]` ↔ C++ 参数转换、`Callbacks` ↔ Java 回调、`dispatch` 里 post 到主线程 looper。

Android 特有的接入点：

- **libcurl**：NDK 不提供。为目标 ABI 交叉编译 libcurl（或静态库）后设 `CMAKE_PREFIX_PATH`；没有时配置 `-DWANYI_WITH_HTTP=OFF`，门面退回离线 Stub 后端（与 iOS 未填 Key 时同一条路径，不静默降级——`backend_description()` 会写明）。
- **SQLite**：NDK 导出 `sqlite3` 符号但**没有头文件**，也不能保证 FTS5。vendor SQLite amalgamation 为 `sqlite3.c`，配置 `-DSQLITE3_AMALGAMATION=<path>`（`android/CMakeLists.txt` 会加 `SQLITE_ENABLE_FTS5`，`docs/storage.md` 的 trigram 子串检索依赖它）。缺省时 `-DWANYI_WITH_SQLITE=OFF`，任务只留内存。
- **mDNS 发现**：NDK 无 `dns_sd.h`，`platform/link/link_discovery.cpp` 自动走文档化的降级分支（`discovery_available()` 返回 `false`）。App 用 `NsdManager` 找眼镜后调用 `AndroidAgent::set_glasses_target(host, port)`，核心不改。
- **平台能力**：地点/活动/气压用 `FusedLocation` + `Activity Recognition`，日历/联系人用 `*Contract`，相机/相册编码后作 base64 传入，语音走 `SpeechRecognizer`/`TextToSpeech`——分别实现 `link::IPhoneSensors`/`IPhoneLookup` 并注入，或在 Kotlin 侧处理；对应 iOS 的 `AGTPhoneSensors`/`AGTPhoneLookup`/`Workout`/`Speech`。
- **通知转发**：与 iOS 不同，Android 可用 `NotificationListenerService` 由手机自己把通知发给眼镜，但需扩链路协议（当前手机侧只处理 `notify_rules`/`notify_stats`），属新功能。

其余建议：

- 网络、数据库和推理调用放在平台 worker；`poll()` 从完成队列读取结果。
- 传感器/音频回调向 `IEventQueue` 投递轻量事件，不从回调直接执行 Agent。
- Vulkan、NNAPI 或厂商 NPU 后端应封装在 `IInferenceEngine` 或新增计算接口中；当前核心并没有通用 `ComputeTask` API。

**本仓库尚未验证的部分**：`android/` 只有 CMake 接线和可移植门面，没有 JNI 实现、Gradle 工程或移动端 CI（缺 NDK 工具链与设备）。主机侧已验证的是 port 源列表、路由器与 `AndroidAgent` 全链路；真机上的交叉编译、`libwanyi_agent.so` 打包、JNI 类型转换、`NsdManager`、`NotificationListenerService` 等仍需在设备上补测。

## 5. iOS

通过 Xcode/CMake iOS toolchain 将核心构建为静态库或 framework。使用 Objective-C++ 边界适配 Swift；Swift/Foundation 类型不要穿透到核心接口。

- Swift/Objective-C++ 层负责应用生命周期、权限、Keychain 和系统框架调用。
- Core ML、Metal 等实现放入 inference/compute adapter；核心维持 C++ ABI 边界。
- 实时音视频可先用 WebSocket adapter；后续 WebRTC adapter 复用同一 session API，不让 Apple 框架类型进入公共 C++ 头文件。
- 遵循 iOS 后台执行限制；异步请求必须允许挂起/恢复，并避免假设进程长期存活。
- 通过 host 构建验证通用核心，再在 Xcode 做架构切片、签名和设备集成验证。

iOS 已有可运行的参考客户端：[`ios/`](../ios/README.md)（SwiftUI + Objective-C++ 桥接 `AGTAgent`，NSURLSession 版 Claude 引擎 `platform/apple/`，桥接层在 macOS 主机上由 `apple_bridge_tests` 覆盖）。Android 已有 port 库接线（`android/`）和主机验证（`port_wiring_tests`），但还没有 JNI 门面或 Gradle 工程，见第 4 节。

## 6. SoC Linux / AI 眼镜

复用核心 C++ 目标与 Linux adapter 的接口设计，但根据镜像和 SoC 实际 ABI 替换工具链、sysroot、线程/网络/存储实现。不要因为 SoC 厂商提供 Linux 用户态就假定具备完整桌面发行版能力。

- 先验证 C++ 标准库、异常/RTTI 选项、原子操作、文件系统和动态库支持。
- 将推理 backend 与设备算子库隔离，按模型量化、RAM、NPU 驱动和热设计选择实现。
- 对音频/传感器常开路径采用规则引擎和轻量特征事件；把摘要、语义路由和大模型请求委托给手机或云端。委托给手机的局域网链路已实现：`platform/link/`（TCP + mDNS 发现 + 配对码/HMAC 双向认证 + 心跳重连），`LinkTaskRouter` / `LinkInferenceEngine` 作为眼镜核心的路由与推理后端，手机端由 `LinkService` 用自己配置的模型应答，见 [soc-link.md](soc-link.md)。`app/soc_sim.cpp`（`wanyi_soc_sim`）在主机上模拟眼镜一侧，可与 iOS 客户端真机互联自检。MCU + SoC 双核眼镜（同一 MIPI 相机分路给两个核、MCU 小模型感知后唤醒 SoC、SoC 中模型再按需升级到手机或云端）的完整模拟器与应用开发接口见 [glasses-sim.md](glasses-sim.md)。
- 做长时间待机、弱网、设备热降频、内存压力与升级迁移测试。

本项目没有 SoC 专属算子或 llama.cpp/TFLite 集成。选型需以具体芯片 SDK、模型和功耗实测为准。

## 7. MCU / RTOS

MCU 模式应视为“本地规则执行器”，而非完整大模型 Agent。优先构建 `agent_core` 子集，只接入可满足内存、实时与存储约束的能力。

建议架构：

```text
ISR / DMA
  -> 固定容量 SPSC 队列（只传小型采样/事件）
  -> 高优先级传感器采集任务
  -> 中优先级 AgentCore 任务 + IRuleEngine
  -> 低优先级 IPC/串口/Wi-Fi 上报任务
  -> 手机/网关执行语义路由、归档、摘要和 LLM
```

- ISR 中不调用 `AgentCore`、虚函数、日志、堆分配或存储驱动。队列必须经过目标编译器和芯片验证；Linux `FixedEventQueue` 单线程使用，不是 lock-free，也不是 ISR-safe。
- 在 FreeRTOS/Zephyr 任务内单线程调用 `tick()`。给模型/网络能力传 `nullptr`，并保证规则、输出与必要 memory adapter 可用。
- `RealtimePayload`/`RealtimeEvent` 只含元数据，媒体字节通过 `RealtimeMediaView` 非拥有视图或在 adapter 自有媒体池中传递，所以事件本身可安全放入有界队列。但 Linux loopback 仍静态预留上传/事件环形队列和媒体池（上传 4 槽 + 下行 8 槽 × 1 KiB）；小 SRAM MCU 不应实例化该 loopback 或把大媒体池放进核内，应由手机/网关承载实时媒体，MCU 只发送轻量传感器事件。若必须直连 MCU 媒体，应实现基于静态 DMA pool 的 `IRealtimeSession`，`borrow_media()` 返回 DMA 缓冲视图，并维持同样的背压、帧序号和取消语义。
- 通过静态任务栈、静态队列和链接脚本控制内存。当前代码避免动态容器，但 C++ 虚接口、RTOS adapter、libc、启动代码及第三方库是否分配，仍需全链路审计。
- 显示路径单独评估：核心无动态容器不约束 UI 图元（`Widget`/`HudCard` 是有界元素，数量上限编译期定死）。MCU 上渲染用 LVGL 一类库时，模板帧 → 图元的展开允许有界分配，但要审计字体、折线点位、像素缓冲的占用；是否把 `Widget` 也固定容量化见 [ui-boundaries.md](ui-boundaries.md) §5。
- `FixedText` 是字节数组，不是 Unicode 字符容器；UTF-8 文本截断/长度需由边界层按字节容量校验，禁止在码点中间截断。
- `noexcept` 不能替代无分配证明。用 map 文件、heap hook、链接符号检查和运行期分配监控确认目标固件没有非预期堆使用。
- 评估 `uint32_t` 时间回绕、任务 ID 回绕、时钟单调性、掉电写入和 NVM 擦写寿命。
- 视资源情况裁剪 `TaskStack` 活跃任务数与 `AgentCore::kMaxConcurrentTurns`（二者与后端每后端在途请求数应协调一致；每增加一个 turn 就多一份事件/上下文快照和一份后端请求槽）、任务快照、归档和 token 计数；若需要编译开关，应保持不同配置下值类型布局与 IPC ABI 明确一致。多 turn 并发不引入线程，但在途 turn 数直接决定每轮 `tick()` 的 WCET，需按最坏情况评估。

当前没有 FreeRTOS/Zephyr BSP、ISR 队列或 MCU 交叉编译测试。必须在目标硬件上验证栈水位、WCET、延迟、丢包、功耗和掉电恢复。

## 8. 跨端验证清单

每个新平台至少验证：

- 核心目标能独立交叉编译，公共头文件不泄漏平台依赖。
- 接口对象生命周期正确，所有异步提交参数都有独立副本。
- 每个 backend 的 pending、ready、failed、超时和队列满载路径均有测试。
- 快照保存/加载、切换任务、掉电/进程重启恢复状态一致。
- token counter 与目标模型真实模板对齐；压缩后超过低水位会失败关闭。
- `task_only` 数据不进入长期归档，授权记录按承诺持久化，删除策略可验证。
- 最大文本、任务目录、归档、工具参数和输出队列达到上限时行为确定。
- 线程、ISR、功耗、栈/堆使用、内存碎片和长期运行符合平台目标。
