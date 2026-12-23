# 设备侧极简仿真（第二层：MCU + SoC 软件联调）

`sim/glasses/` 的第一层模拟器回答“整副眼镜怎么工作、模型和功耗如何分级”：带相机、场景模型、UI 渲染、手机/云端后端和虚拟时钟。它面向应用与系统设计。

第二层（`sim/device/`、`agent_device_sim` 库、`wanyi_device_sim` 命令行）只保留真实设备上跑的最小软件骨架：**MCU 上的固件循环 + SoC 上的 Linux 进程循环**，两者用同一套 IPC 帧在字节流上通信。没有相机、没有模型、没有屏幕渲染，用来在两块开发板就绪之前就开发和验证 MCU/SoC 之间的软件接口与状态机。

## 1. 组成

| 文件 | 作用 |
| --- | --- |
| `sim/device/device_link.hpp/.cpp` | 传输层：`FrameStream` 从任意字节块重组 `0xA5 | type | len | payload | crc16` 帧，CRC 错计数并从下一个 `0xA5` 重新同步；`FdEndpoint` 走 socket/pipe（Unix socket 或真实 UART fd）；`MemoryLink` 进程内成对端点 |
| `sim/device/device_mcu.hpp/.cpp` | MCU 固件侧：`AgentCore`（仅规则，无模型/网络）+ 唤醒词/跌倒的即时本地回答；收到输入时发 `trigger` 帧（唤醒词文本放在 `trigger.detail`），收到 `hud`/`haptic`/`awake`/`sleep` 帧更新自身状态。按三类周期任务调度（IPC 1 ms、输入 10 ms、规则 5 ms，`McuSchedulerConfig` 可调），统计每类任务的运行次数/总耗时/最坏耗时（建模的 WCET）以及触发到首帧回来的唤醒延迟 |
| `sim/device/device_soc.hpp/.cpp` | SoC 软件侧：收到 `trigger` 后冷启动（默认 50 ms）或从休眠恢复（5 ms），发送 `awake_notice`；把唤醒词文本作为用户输入交给带确定性本地推理的 `AgentCore`，规则处理跌倒/手势；回答经 `hud` 帧回 MCU 并伴随一次 `haptic`；空闲超时后发 `sleep_notice` 并休眠 |
| `sim/device/device_node.hpp/.cpp` | 进程内把两侧用 `MemoryLink` 连起来，按虚拟毫秒同时 tick，测试和快速脚本用 |
| `sim/device/device_phone.hpp/.cpp` | 链路可用时编入：`PhoneDevice` 用 `platform/link` 的 `LinkEndpoint` + `LinkService` + `PhoneAgent` 起一个最小手机服务进程/线程（确定性本地模型）；`SocLinkClient` 在回环口监听并提供 `LinkTaskRouter` / `LinkInferenceEngine` 给 `SocDevice` |
| `app/device_sim.cpp` | `wanyi_device_sim`：进程内模式按 stdin 脚本驱动；`--split PATH --role mcu|soc` 启动两个真实进程，经 Unix socket 通信；`--with-phone` 让进程内 SoC 经真实加密回环链路连到手机服务 |

帧格式与第一层模拟器完全一致（`sim/glasses/ipc.cpp` 的 `encode_ipc` / `decode_ipc`），因此外层模拟器里跑过的 MCU 固件逻辑、触发原因、帧序号和 CRC 校验在设备侧原样有效；真机上替换 `FdEndpoint` 背后的 fd（UART/SPI 驱动或 Linux 串口设备节点）即可，协议不变。

## 2. 使用

```bash
cmake --build build-strict --target wanyi_device_sim device_sim_tests

# 进程内：stdin 依次是 wait/wake/tap/fall/quit
printf 'wake 你好\nwait 100\nquit\n' | ./build-strict/wanyi_device_sim

# 两个进程经 Unix socket 联调（先起 MCU 侧监听，再起 SoC 侧连接）
./build-strict/wanyi_device_sim --split /tmp/wanyi-dev.sock --role mcu &
./build-strict/wanyi_device_sim --split /tmp/wanyi-dev.sock --role soc &
# 在 MCU 进程的 stdin 输入：wake 你好

# SoC 经真实加密回环链路连到手机服务（配对码 123456），回答来自手机模型
printf 'wake 你好\nwait 200\nquit\n' | ./build-strict/wanyi_device_sim --with-phone
```

进程内输出示例：

```text
0 [MCU] 唤醒 SoC：wake_word/none 你好
1 [MCU] 显示：聆听中…
1 [SoC] 收到触发，冷启动 50 ms
51 [SoC] 就绪
55 [SoC] SoC: 你好
56 [MCU] 显示（SoC）：SoC: 你好
```

## 3. 测试

`device_sim_tests`（`tests/device_sim_tests.cpp`，纯主机、无网络）：

- 单字节注入 + junk 前缀重组成完整帧；CRC 错误计数并能重新同步；
- `FdEndpoint` 经 `socketpair` 双向传输所有触发字段与 HUD 文本；
- 唤醒词：SoC 冷启动、MCU 立即本地显示“聆听中…”，唤醒词文本随 trigger 到 SoC 并回答，回答以 `hud` 帧和一次 `haptic` 回 MCU；
- 跌倒：MCU 不等 SoC 立即给出本地回答，同时仍发 trigger 唤醒 SoC；
- 空闲超时：SoC 发 `sleep_notice` 休眠，后续 trigger 走恢复而非再次冷启动；
- 链路断开：`MemoryLink` 断开时 trigger 被丢弃且不计入已发送；
- MCU 周期任务：100 ms 内 IPC 跑 100 次、输入 10 次、规则 20 次并累计建模耗时；唤醒延迟在虚拟时钟上实测（冷启动 50 ms + 一个 IPC/规则节拍，断言 50–70 ms 区间）；
- 真实手机链路（`AGENT_DEVICE_HAVE_LINK` 时）：`SocDevice` 的 route/infer 走 `LinkTaskRouter`/`LinkInferenceEngine`，经回环 TCP 到 `PhoneDevice`（`LinkService` + `PhoneAgent`），回答 `手机: 你好` 以 HUD 帧回到 MCU。

## 4. 与真机的关系

这是“准备好真实设备”的最小软件底座，不代替 RTOS BSP：

- MCU 侧目前用 `FixedEventQueue` / `LinuxAgentStore` 这类主机验证适配器跑规则核心；上 FreeRTOS/Zephyr 时按 [porting.md](porting.md) §7 换成静态队列和裁剪存储，`McuDevice` 中的规则与 IPC 帧编解码不变。
- SoC 侧是普通 Linux 进程模型：`SocDevice` 用 `FdEndpoint` 接串口/UART 设备节点即可与真实 MCU 板通信；默认的 `EchoInference` 是占位，接上 `SocLinkClient` 后 route/infer 走真实 `platform/link` 协议到手机（见 [soc-link.md](soc-link.md) 与 [porting.md](porting.md)），真机上把手机服务换成真实手机即可。
- 交叉编译：主机有 `aarch64-linux-gnu-g++` 时可用它编译 `agent_device_sim` 与 `wanyi_device_sim` 的 SoC 侧；本仓库不含 QEMU/RTOS 工具链，运行期验证仍在目标板或主机完成。
