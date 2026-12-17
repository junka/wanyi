# 应用宿主（app host）：第三方应用的进程隔离

眼镜上第三方应用怎么跑、能碰什么、碰不到什么。本文定的是**部署**模型：应用是独立进程，宿主（app host）是唯一能碰到设备能力的那一方，应用与宿主之间只有一条窄 IPC。

代码现状与本文的关系：`sim/glasses/plugin_loader.cpp` 的 `.so` 加载是**开发模式**——同一个进程、同一片地址空间，`RTLD_LOCAL | RTLD_NOW` 只保证符号不串，不保证安全。它让开发者在 Linux 上对着模拟器迭代，这很好用，但它不能作为第三方分发的执行模型。本文描述的宿主是它的替代品，两者在模拟器里并存：`--plugin` 走进程内（自用/调试），`--app-dir` 走进程隔离（第三方）。

## 1. 为什么 `.so` 不能用于真实部署

`SocContext`（`sim/glasses/app_api.hpp:119`）本身已经把能力收得很窄：`show / speak / ask / show_card / keep_awake / claim_utterance / head_input / ambient_light / camera_frame / sensor / hand_off`。问题不在接口，在进程：

| 接口收得住 | 进程收不住 |
| --- | --- |
| 应用"应该"只用那条 API | 应用"可以"直接 `open("/data/pairing.key")`、读 `AgentCore` 的记忆、`socket()` 发任意包、`ptrace` 宿主 |
| `camera_frame()` 返回借用指针 | 同一块内存里还有别的应用的帧、配对密钥、日志 |
| `keep_awake(2000)` 语义温和 | 每 tick 调一次就是永久清醒，续航归零，宿主无从拒绝 |
| `on_tick` 按 1 kHz 调用 | 回调里死循环就把整台设备（以及仿真）拖死 |
| 语音"先认领者赢" | 谁先注册谁劫持麦克风通道 |

这些不是靠文档约束能解决的。每一条都有对应的宿主强制手段，而强制需要一个边界——**进程边界**。

## 2. 目标与非目标

**目标**

- 应用崩溃、卡死、抢资源，不影响宿主、别的应用和面板。
- 应用默认什么都碰不到；能碰到的东西逐项授权，且宿主可审计（日志里有"谁、什么时候、用了什么"）。
- 同一份应用代码在模拟器和真机上行为一致（开发用同一套头文件与语义）。
- 能力、配额、焦点由宿主强制，不依赖应用自觉。
- **切走再切回来是原样**：失焦冻结、尽量保活；只有内存吃紧或后台超额时才淘汰（§4）。

**非目标**

- 不追求抵御恶意**本地 root**；目标是"恶意或粗心的第三方应用"。
- 不引入 JVM / WASM / 脚本语言。SDK 是 C++17 类 + `glasses_ui`，跨语言会切断现有应用（详见 §11 的取舍）。
- 不改 `SocApp` / `SocContext` 的**源码级**语义；应用不该察觉自己换了执行模型。

## 3. 结构

```text
┌──────────────────────────┐
│ 应用进程 A（前台）         │──┐
│ (SocApp 代码, 在跑)       │  │
└──────────────────────────┘  │ socketpair (SEQPACKET, fd 3)
┌──────────────────────────┐  │  + 只读 memfd 相机环（按焦点清零）
│ 应用进程 B（SIGSTOP 冻结） │──┤  + 读写 memfd 卡片出站环
│ (SocApp 代码, 内存保留)    │  │
└──────────────────────────┘  │
                              ▼
┌───────────────────────────────────────────────────────────────────┐
│ 宿主（SoC，单进程，可信）                                           │
│                                                                   │
│  app host ─ 会话 / 配额 / 焦点 / 生命周期 / 能力裁决 / LRU+水位淘汰   │
│      │                                                            │
│      ▼                                                            │
│  SocContext 服务端 ──▶ Display / Speaker / 相机 / IMU / AgentCore   │
│      │                                            │               │
└──────┼────────────────────────────────────────────┼───────────────┘
       │                                            ▼
       └──────────────────────────────────────▶ MCU / 面板
```

- **宿主**：SoC 上唯一可信的进程。它持有 `SocNode` 的 `SocContext`、显示、扬声器、相机接入点、AgentCore。它决定谁在前台、给谁多少配额、批准哪些调用、冻结或淘汰谁（§4）。
- **应用进程**：一个第三方 bundle 一个进程，跑它的 `SocApp` 代码。它拿不到任何设备句柄，只有一条与宿主的 socketpair。失焦的进程被 `SIGSTOP` 冻结、内存保留，直到超额或内存压力把它淘汰。
- **共享内存**：相机帧（宿主写、应用只读）和卡片位图（应用写、宿主只读），宿主创建，按焦点授权（§4.6）。

### 3.1 为什么一个应用一个进程，而不是一个进程装多个

- 崩溃隔离：射箭游戏 segfault 不该带走语音助手。
- 配额隔离：`RLIMIT_AS`、`RLIMIT_CPU`、cgroup 是**进程**粒度。
- 卸载干净：杀进程即回收，不用管 malloc 状态、静态构造、线程。

代价是常驻内存和进程启动开销，所以后台策略很关键——见 §4：**失焦即冻结、尽量保活（像 iOS 那样切回来是原样），内存压力下才淘汰**；淘汰时应用保存一份有界状态，下次切回来接着用。但冻结并不省内存（§4.8），所以能保几个由内存说了算。

## 4. 后台：冻结保活，内存压力下才淘汰

目标与 iOS 一样：**切回来要快、状态要是原样**。杀进程是最后手段，不是缺省动作；触发它的是内存水位和后台容量，而不是"失焦"这个事件本身。

### 4.1 三种"后台"要分开看

| 场景 | 谁在管 | 应用侧要做什么 |
| --- | --- | --- |
| SoC 整体挂起（AR1 suspend-to-RAM，`docs/bom.md:19`） | 内核冻结所有进程，DRAM 自刷新 | 什么都不做 |
| 应用失焦，SoC 仍清醒 | **宿主**（本节）：冻结 + 保留，压力下淘汰 | 被淘汰时保存状态 |
| 应用在前台但空闲 | 宿主降 tick 频率 | 无 |

第二行是本节全部内容。CPU 那半边容易：`SIGSTOP` 立刻让出 CPU，冻结的进程不在运行队列里，功耗上等于不存在。难的是两件事——内存留着值不值（4.8），以及冻结期间怎么保证它看不到、也碰不到不该碰的东西（4.6）。

另外，系统 alert（跌倒提醒、通知横幅）**不改变焦点**：它画在 `alert` / `toast` 层上，应用继续留在前台（或继续冻结）。这样就不需要"短暂冻结又立刻恢复"这种特例。

### 4.2 冻结是缺省，不是例外

失焦即 `SIGSTOP`，内存原样保留。理由不是"冷启动慢"——冷启动 + 握手 + 映射估算 30–80 ms（§14），单看延迟可以接受——而是**状态**：

- 射箭游戏打到一半、地图会话滚到某处、翻译读到第三句。重开就是从头发车。
- 有界状态（4.5）只能保住"用户位置"，保不住"进程里已经算出来的结果"。

后台容量由宿主直接管：

- **最多 `max_background` 个（缺省 2）**，按最近使用（LRU）排序。
- 第 3 个失焦时，最久不用的那个走 `on_suspend` → 杀。这是**容量**淘汰，与内存无关，代价可预测。
- 注意容量淘汰的是 LRU，不是"最占内存的"：内存还够的时候，不该拆掉用户刚离开的那个应用。

### 4.3 内存压力下的淘汰：同一优先级里先杀最占内存的

iOS 的 jetsam 规则可以简化成一句：**同一优先级带里，先杀 RSS 最大的那个**。理由很实际——用户感知的是"还能不能开下一个"，释放 20 MiB 比释放 5 MiB 更可能让系统回到水位以下；先杀小的往往救不了场，还得再杀一个。

优先级带（从上到下）：

| 带 | 例子 | 压力下 |
| --- | --- | --- |
| 宿主与系统组件 | 面板、相机/ISP、MCU 桥、语音会话中、跌倒检测 | **永不淘汰** |
| 前台应用 | 正在射箭的那个 | 永不淘汰；宁可淘汰全部后台 |
| 后台，最近 `max_background` 个 | 刚切走的 | 按 RSS 降序淘汰 |
| 更早的后台 | LRU 队尾 | 按 LRU 淘汰 |

规则细节：

- **逐个淘汰**：杀一个 → 重读水位（`MemAvailable` / cgroup `memory.current`）→ 够就停。不做"一次清算"，那会让用户切回一个本来还能活的应用时发现它没了。
- 触发分两层：某个应用顶到自己的 `memory.high`（§4.4）只压制**它**；全机水位进 `critical` 才驱逐后台。定时检查（例如 500 ms）兜住"没有越界但总量在涨"的情况。
- 因内存被淘汰**不算崩溃**，不进退避计数（§4.10 的 1s/2s/4s 只给崩溃）。
- 淘汰前先 `on_suspend`（4.5）：被淘汰和正常退出走同一条路，状态文件在，用户回来是"接着上次"而不是"从头"。

### 4.4 水位从哪来

- 每个应用一个 cgroup v2：`memory.max` 是硬上限（与 `RLIMIT_AS` 同量级），`memory.high` 是软上限——超过时**先压制**（应用变慢、页被回收），不直接杀；`memory.current` 是水位读数。
- 全机水位看 `MemAvailable`，三档：
  - `normal`：不动。
  - `warning`：后台本来就冻结着；这里主要回收文件页，并提示前台应用"内存偏紧"。
  - `critical`：按 4.3 淘汰。
- **不可杀名单是宿主配置，不是应用能声明的**：应用自报"我很重要"不算数，否则每个应用都会这么写。
- zram 可以开，但只当"干净的、可丢弃的页"的缓冲，不作为保活的后盾——见 4.8。

### 4.5 被淘汰时：应用自己声明的有界状态

```cpp
enum class ResumeReason : std::uint8_t {
    shown,     // the process survived, frozen: memory is intact, nothing was lost
               // except what the host revoked while it was away (the camera, 4.6)
    restored,  // fresh process after an eviction: `in` holds the last on_suspend
};

class SocApp {
    // …
    // The host is about to end this process: capacity (LRU) or memory pressure.
    // Write whatever you need to restore the user's place; false means "nothing
    // worth keeping" and the host just kills the process.
    virtual bool on_suspend(SocStateWriter& out) { return false; }
    // Back in front, either way. away_ms counts the time the user was gone, so
    // a game can decide "resume" vs "restart"; `why` says whether in-memory
    // state is still valid. on_tick's clock does not rewind and missed ticks
    // are not replayed (4.7) -- but the host's clock did run, so `now` on the
    // next tick is larger by away_ms: re-anchor anything timed with `now` here.
    virtual void on_resume(ResumeReason why, SocStateReader& in, SimTime away_ms) {}
};
```

- 状态是应用**自己决定的结构**，不是内存布局。有界（暂定 4 KiB/应用），带应用自报的 `state_version`，版本不认识的旧状态直接丢弃。
- 存在宿主管理的应用私有目录里，杀进程后仍在，随卸载删除。
- 恢复有两条路径，应用必须区分：冻结的进程 `SIGCONT`（`why == shown`，内存原样，只有被宿主收回的权限要重新申请）；被淘汰的进程冷启动（`why == restored`，内存里什么都没有，`in` 是上次的 `on_suspend`）。不做内存快照（4.9）。
- 这个区分必须显式给出，不能靠 `in` 是否为空推断：`on_suspend` 返回 `false` 时 `in` 也是空的，但进程是新的。

**保活买到的正是这条路径的消失**：`shown` 时内存原样，应用几乎不用写恢复代码——只需处理被宿主收回的权限（相机在 4.6 里重新授权，应用侧看到的只是 `camera_frame()` 短暂为空）。

**状态里不许放什么**：相机帧、用户语音、`ask()` 的回答正文、任何传感器原始数据。需要就重新请求，并重新走授权。清醒预算（`keep_awake` 的累计）也不进状态——那是宿主自己记的账，不该让应用改写。

### 4.6 冻结期间：相机与授权

保活带来一个旧方案没有的问题：进程冻着，但它对相机 memfd 的映射还在，最后一帧还躺在它的地址空间里。先把这一点解决掉，保活才不是安全上的妥协。

答案是宿主管着**写端**和**恢复时机**：

- 失焦时宿主立刻停止往环里写帧（`camera_fps` 归零），把环里的槽**清零**，`generation++`。应用被 `SIGSTOP` 着，读不到；它恢复运行时看到的是清零后的槽和新 generation。
- 回到前台时，宿主重新授权并恢复写入；在新一帧到达前，应用侧 `camera_frame()` 返回空。
- 也就是说：**相机授权按焦点生效**，不是按进程生命周期。这正是 iOS 的行为（后台不能开相机），而且比"杀了再重开"更精确——切回来立刻恢复，不用重走安装时那次授权。
- 麦克风、扬声器同理：焦点一走就关掉采集/播放，不等进程死。

这一条把冻结从"安全上的妥协"变回"纯调度手段"：冻结的进程没有任何**活的**设备通道，只有清零过的旧缓冲。

### 4.7 冻结的纪律：不发 tick、不补发、不替应用重锚时间

- **不向冻结的进程发 tick**：SEQPACKET 接收缓冲会积压，恢复时一次性涌入，应用看到一串同时间戳的 tick。分发前先看冻结标志，直接丢弃。
- **恢复时不补发错过的 tick**。`on_tick` 的 `now` 单调，且从**恢复时刻**继续；离开多久只通过 `on_resume` 的 `away_ms` 告诉应用。
- **但时钟本身没有停**：恢复后第一个 `now` 比冻结前大了 `away_ms`。这两件事要一起看——不补发 tick 让应用少收几千次回调，"时钟跳了"则是应用必须自己处理的那一半。射箭游戏的 `dt` 是从 `on_tick` 的 `now` 算的（`sim/glasses/archery_game.cpp:258`），冻结 30 秒再恢复，第一个 tick 的 `dt` 就是 30 秒：僵尸一步贴脸、血量瞬掉。
- 所以 **应用必须用 `away_ms` 把内部计时重新锚定**，宿主不代它做。射箭游戏的 `on_resume` 就是这样：把开局的时刻、下次生成和下次射击各往前推 `away_ms`，并把 `last_tick_` 清零，于是时间上限计的是"玩的时长"而不是"墙上时间"，第一个 tick 的 `dt` 从 0 开始。`test_archery_hosted` 检查这三件事（冻结 2 秒后 `started_at()` 恰好前移 2 秒、这一局里最大的 `dt` 小于一个 tick、卡片回来）。
- 游戏这类"状态不值得精确恢复"的应用让 `on_suspend` 返回 `false`——宿主不写状态，下次是一局新的。这比恢复到"半场僵尸贴脸"更符合用户预期。

### 4.8 预算：2 GB 上"保活"能保几个

诚实一点：这不是 iOS 的 6 GB 手机。

- **冻结不省内存**（这一点和 iOS 一样）：`SIGSTOP` 不回收匿名页，RSS 基本不变；能回收的只有干净的、文件支撑的页（`libapp.so`、libc 代码段）。`MADV_PAGEOUT` + zram 能把匿名页挤出去，但省下多少取决于应用的堆内容，不可控，所以不把它当保活的后盾。
- 2 GB 机型上系统、相机/ISP 缓冲、视觉模型、ASR 和 LLM 已经吃掉大部分（`docs/soc-llm.md`）。一个小的 C++ 应用常驻 RSS 大约 8–20 MiB，后台预算按 48 MiB 算就是 **1–3 个**。
- 于是 `max_background = 2` 是"体面"，不是"很多"；真到 `critical` 水位，后台往往一个都不剩。
- 这条要写进给开发者的文档：**后台保活是尽力而为的缓存，不是保证**。应用必须能在任意时刻被淘汰并被正确恢复。"我必须常驻后台"这类需求不该靠保活实现——后台服务是另一类进程（预算更小、无相机、无 `app` 层），单独设计。
- 但**淘汰的代价确实比崩溃低**：状态文件在，用户看到的是"接着上次"；而崩溃是"从头"外加一次退避重启。

### 4.9 为什么淘汰时不把内存镜像存到闪存（不做 CRIU 式换出）

既然目标是"切回来要快、状态原样"，最直觉的方案是把整个地址空间镜像到 eMMC、需要时恢复。放在 iOS 上也许值得讨论，放在这个目标上不成立：

1. **与安全模型冲突**。CRIU 依赖 `ptrace` 读对方地址空间；§9 的 seccomp 白名单恰好封掉 `ptrace`。宿主可以给自己开豁免，但"应用可以被 ptrace"本身就是隔离模型上的洞。
2. **成本数量级不对**。64 MiB 镜像按 eMMC 百 MB/s 量级的写读各要半秒上下，而冷启动 + 握手是 30–80 ms（§14）。**比杀掉重开慢一个数量级**，也就是说它连自己的目标（快）都做不到。
3. **隐私**。原始堆里有用户刚授权的相机像素、`ask()` 的回答正文、密钥派生的中间值。把明文堆写到 eMMC，等于在闪存上留一份用户没同意留存的画面，与 `docs/architecture.md` §"隐私策略显式输入"的纪律直接冲突——那张快照不可能是"显式授权"的产物。
4. **恢复的边界是脏的**。socketpair、相机 memfd 映射、seccomp 状态、rlimit、uid 全要重建；重建后还得重新验 peer 身份，等于把握手再做一遍。
5. **设备通道收不回来**。冻结期的相机问题（4.6）还能靠"宿主清环 + 按焦点授权"解决；而一份写到闪存的镜像，宿主既不知道里面还剩什么像素，也无法证明恢复后没有把它们重新映射。**淘汰（杀）是唯一能证明"什么都没留下"的动作。**

（考虑过 `MADV_PAGEOUT` + zram：它省内存但省多少取决于堆内容，不可控，而且不解决第 3、5 条。可以开 zram，但只把它当"干净可丢弃页的缓冲"，不当保活的后盾。）

### 4.10 小结

```text
失焦
  ├─ 后台数 < max_background → SIGSTOP（不发 tick，相机清零）→ 保留
  └─ 已满 → 对 LRU 队尾 on_suspend → SIGKILL（容量淘汰）
内存 critical
  └─ 逐个：RSS 最大的后台 → on_suspend → SIGKILL → 重读水位 → 够则停
回到前台
  ├─ 进程还在 → SIGCONT → on_resume(shown, none, away_ms) → 相机重新授权
  └─ 已被淘汰 → 冷启动 → on_resume(restored, 状态, away_ms)
```

内存什么时候让出来：被淘汰的那一刻，干净、可审计——日志里有"因容量/因内存压力淘汰"以及保存了多少字节。**冻着的应用也占内存（4.8），这是保活的价钱，不是 bug。**

**其余情况**（崩溃、无响应、卸载）沿用同一套收尾：

```text
宿主启动 → 扫描应用目录 → 校验签名/ABI → 登记但不执行
用户说"开始射箭" 或 点击图标
  → 宿主选中应用 → fork/exec 应用进程 → 握手（协议版本、能力协商）
  → 应用 on_trigger / on_tick 通过 IPC 到达
崩溃 / 无响应 → 记录 → 退避重启（1s、2s、4s…上限 60s，连续 5 次禁用）
卸载 → SIGKILL → 清理私有目录（含状态文件）→ 注销能力
```

**无响应的判定**是宿主的责任：每次回调调用都有墙钟上限（§7 的 `callback_ms`），超时即 `SIGKILL`，不尝试优雅退出——一个已经卡死 2 秒的应用没有资格跑清理逻辑。`on_suspend` 也受同一个上限约束：调用它之前先记下"本次是有序结束"，它超时的话按崩溃处理，不写状态。

## 5. IPC

### 5.1 传输

- `socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0)`，`exec` 前 `dup2` 给子进程（fd 3）。SOCK_SEQPACKET 保留消息边界，不需要自己拼流。
- 对方身份用 **`SO_PASSCRED` + 每消息的 `SCM_CREDENTIALS`** 取发送方的 pid/uid，**不信任应用自报的身份**。`SO_PEERCRED` 在这里没有用：它报告的是 `socketpair()` 那一刻的创建者，也就是宿主自己，而不是 fork 出来的子进程——这正是"身份必须来自内核、并且按消息取"的原因（§13 的 `test_app_process_*` 与 `Channel::request_peer_credentials` 覆盖了这一点）。
- 不使用文件系统路径：unix socket 路径会留权限和清理问题；socketpair 天然私有。
- 单条消息上限 **64 KiB**（控制面）。大块数据（相机帧、卡片位图）走共享内存（§5.3、§6）；一条卡片消息里只放几何、文字、点表和位图在共享内存里的偏移。

### 5.2 帧格式

```text
u32 length | u16 type | u16 flags | payload[length]
```

- `type`：`hello / ready / call / reply / event / error`。
- `call / reply` 的 payload 是 JSON（小、可读、可写进日志、便于测试），带一个 `seq` 把请求和回复对上。热路径只有卡片（20 Hz）和 tick，都在预算内；真正的图像数据不走这里。
- `flags` 预留：`FLAG_ONEWAY`（不需要回复的调用，如 `log`）、`FLAG_MORE`（分片，暂未用）。

握手：

```json
// 宿主 → 应用（fd 3 上第一条）。顶层字段就是授权表（§6.5 派生）。
{"proto":1,"app":"计数",
 "camera":true,"camera_w":160,"camera_h":90,"camera_slots":2,
 "tick_hz":60,"keep_awake_max_ms":60000,
 "speak":false,"ask":false,"handoff":true,"kinds":["pay","open_link"],
 "toast":true,"app_layer":true,"voice_hear":false,"link_status":true,
 "sensors":["soc_temperature"],
 "caps":["display.app","display.toast","camera.frames","link.status"]}
// 应用 → 宿主（第一条；name 是应用自己的名字，wants 是启动声明，见下）
{"proto":1,"name":"计数",
 "wants":{"reasons":["touch"],"labels":[],"launch_words":["计数"]}}
```

`hello` 是宿主的**裁决**（manifest ∩ 策略 ∩ 用户授权，§6.5），不是应用的请求。应用没有拿到某一项时，调用该能力一律在回复里得到 `{"ok":false,"error":"denied","cap":"<能力名>"}`（**显式失败，不静默降级**），同步调用在 `SocContext::last_status()` 上也能读到 `denied`；应用也可以在本地先问 `SocContext::granted("camera.frames")`（初始值来自 `hello`，运行期撤销时宿主发 `event: grant_changed`）。触发兴趣 `wants` 由 `SocApp::describe()` 声明，不是用户权限。

### 5.3 相机帧：共享内存环

`camera_frame()` 是唯一必须传大块数据的接口（且现在它给的是零拷贝借用指针）。方案：

- 宿主在启动应用时创建一个 `memfd`，`mmap` 一块固定大小的环（例如 4 帧 × 640×360×3 ≈ 2.7 MiB），把 `memfd` 以只读方式 `mmap` 到应用。
- 环的头部是一个小结构：`{u64 write_seq, u32 slot_count, u32 slot_bytes, u64 slot_seq[slot_count]}`。写者写完像素后以 release 递增 `write_seq`，读者见 `write_seq` 前不读新槽，槽由写入计数取模选定（实现见 `appipc::SharedRing`）。
- 应用通过 `camera_frame()` 拿到的 `FramePtr` 指向环内的一槽（只读视图），**生命周期只在本次回调内有效**；跨回调持有返回 `stale` 错误。现在的实现（`app_client.cpp` 的 `ClientContext::camera_frame`）在回调内把那一槽拷进一个 `Frame` 再给出：`FramePtr` 是共享所有权，跨回调合法，所以不拷贝就得把"借用"的语义也变了；一次 160×90 的拷贝在这个边界上不值得换语义。真要零拷贝，得连同 `FramePtr` 的生命周期约定一起改。
- 帧率/分辨率由 `grant` 决定，不是应用决定。宿主可以降采样（射箭游戏的背景只要 180×112 的观感，给 640×360 是浪费 IPC 带宽和内存）。

**隐私**：相机是眼镜上最敏感的资产。`grant.camera` 缺省关闭，安装时需要用户明确授权（应用商店列表里写明"需要相机"）；宿主日志记录每次应用启动时相机是否已授权。**授权按焦点生效**（§4.6）：应用失焦时宿主停止写帧并清零环，冻结的进程手里没有活的画面。

### 5.4 卡片位图：出站环

卡片和相机帧的形状一样——一帧大块的只读字节加一点元数据——所以用同样的办法，只是方向相反：

- 宿主再建一个 `memfd` 环（例如 2 槽 × 1 MiB），应用**读写**映射、宿主**只读**映射。
- 应用把整张 `CardFrame` 写进一个空闲槽，写完后在控制面发一条 `show_card {slot, seq, bytes}`（几十字节）。宿主在面板节拍取走、校验 `seq` 与长度、拷贝或直接引用，然后把槽还回去。
- 没有位图的小卡片（文字 + 几何，< 64 KiB）可以内联在控制消息里，省一次往返。
- 环满时 `show_card` 返回 `busy` 而不是阻塞：宿主合并重绘（§7.2）本来就只需要最新的一张，应用重试即可。

这样控制面永远只有小消息，任何大块数据都不经过 `read`/`write`，也就不需要为 64 KiB 上限做分片。

**现在的实现**（第 2 步）只做了上一条的"内联"分支：整张 `CardFrame` 放进控制消息的二进制尾（`kFlagBinary`），受 `kAppMsgCap` 约束，宿主 `decode_card_frame` 校验后才上屏。语义已经对齐（超限拒绝、图层授权、逐张解码），少的是出站环带来的零拷贝——一张 160×90 的卡片在 64 KiB 内，这一步够用；大位图卡片要等环。

## 6. 能力服务端：`SocContext` 的每一条

应用侧保留**完全相同的** `SocContext` 抽象类，只是实现换成 IPC 客户端。宿主侧是服务端实现，逐条如下：

| 接口 | 服务端行为 | 强制点 |
| --- | --- | --- |
| `now()` | 本地返回（握手时同步过一次虚拟时钟偏移） | 无（只读） |
| `head_input()` | 宿主订阅 IMU，按 tick 推送最近一次采样 | 无（只读） |
| `ambient_light()` | 从最近相机帧算，随 tick 推送 | 需要 `camera` 授权且应用在前台，否则 0.5 |
| `camera_frame()` | 只读共享内存槽（§5.3） | 需要 `camera` 授权且应用在前台；失焦时环被清零，返回空 |
| `show(text)` | 转成 `Display::record` + toast 卡片 | `display.toast`；冻结期间丢弃 |
| `speak(text)` | 交给 `ISpeaker`，计入功放功耗 | `audio.speak`（缺省关：TTS 会打断用户） |
| `ask(text, escalation)` | 宿主转给 AgentCore；回复回来时投递 `on_reply` 事件 | `agent.ask`（缺省关）；`escalation` 是**建议**，宿主按用户策略定最终去向 |
| `keep_awake(ms)` | 累加进本应用的清醒预算，**上限 `grant.keep_awake_max_ms`**，超出部分截断并记一条警告日志；**冻结期间不累计** | 预算 |
| `utterance()` / `claim_utterance()` | 宿主仲裁：同一句话只有一个应用拿到；前台应用优先（§8） | `voice.hear` + 焦点 |
| `phone_connected()` | 返回手机链路状态 | `link.status` |
| `show_card(layer, card)` | 卡片序列化后写进出站环（§5.4）或二进制尾，**宿主合并重绘**（§7.2） | `display.app`（`app` 层）、`display.toast`（`toast` 层）、`clear_card` 同；`alert` 系统专用 |
| `clear_card(layer)` | 同上 | 与 `show_card` 相同：只能清自己获批的图层；`clear_card(app)` 还需在前台 |
| `sensor(id)` | 按 `grant.sensors` 白名单查询 `SensorBus` | `sensor.read` + `ids` 白名单 |
| `hand_off(kind, payload)` | 宿主代发到手机链路 | `link.handoff` + `kinds` 白名单；`outward` 类动作仍按 `docs/agent-boundaries.md` 走确认 |
| `log(text)` | 进系统日志，带应用 id 前缀，限速 | 隐式（限速） |

**卡片的序列化**是这一节最重的一块，也是现有代码的缺口：`hud_json`（`platform/glasses_ui/hud_ui.cpp:113`）只序列化几何和文字，**不传 `Widget::pixels`**。隔离之后卡片必须真的跨边界，所以需要一个有界的卡片帧格式（第一步已经在用，`test_card_frame` 覆盖）：

```text
CardFrame {                            // 小端，无填充
  u8 magic 'W'; u8 version; u16 reserved;
  u8 layer; u8 flags;                  // flags: bit0 full_screen
  u16 name_len; char name[name_len];   // 图层内的卡片名，≤ kCardNameCap（64 B）
  u32 ttl_ms;
  u16 count;                           // ≤ kCardWidgetCap（256）
  Widget[count]                        // 定长记录，见下
  u32 text_bytes;  char text[text_bytes];       // 所有文字拼在一起
  u32 point_count; i16  points[point_count];    // 所有点表拼在一起
  u32 image_bytes; u8   image[image_bytes];     // 所有位图（rgb 交错）拼在一起
  u32 alpha_bytes; u8   alpha[alpha_bytes];     // 所有 alpha 平面拼在一起
}
// 一条 Widget 记录（定长 40 B）：type, x, y, w, h, color, size, bold, align,
// value, radius, stroke, max_lines, aux, aux_color, anim, pw, ph,
// text_off/text_len, points_off/points_len, image_off/image_len,
// alpha_off/alpha_len。
```

实现：`platform/glasses_ui/card_frame.{hpp,cpp}`。各段都在记录之后，因为记录的（偏移，长度）要等整卡数完才知道。

各段都有上限（沿用 `docs/ui-boundaries.md` 的纪律：单个 widget 的文字 `kWidgetTextCap`、点 `kWidgetPointsCap`、位图 `kWidgetImageCap`），并且**整张卡片另有上限**（暂定 1 MiB，因为一张卡可以有多个位图，逐 widget 的上限加不出总和上限）。超限时**卡片被拒绝**并在日志里写明（不是静默截断——一张画错的 UI 比不画更难查），这与 widget 内部"文字在 UTF-8 边界裁剪、点表溢出丢弃"的策略不同：widget 的裁剪是渲染细节，卡片超限是应用写错了协议。这一格式同时解决了 `docs/hud-ui.md` 里"核间的模板帧格式还没定"的另一半问题：将来 SoC→MCU 传的就是它的子集（模板编号 + 有界字段）。

### 6.5 权限模型：manifest 声明、宿主策略收窄、用户授权落盘

进程隔离的回答是"应用碰不到宿主的内存"；权限白名单的回答是"**碰得到的那几件事，也只有申请且获批的才能做**"。三者是三个独立的数据对象，宿主只信自己手里的那份：

| 对象 | 谁写 | 内容 | 作用 |
| --- | --- | --- | --- |
| `AppManifest`（bundle 里的 `app.json`） | 应用作者 | `id`、`name`、`version`、`abi`、`signing_key`（摘要）、`permissions[]`（名字 + 参数 + 高风险项的理由） | **申请**。没有声明的能力永远不会进入下面的交集。触发兴趣不在这里，仍由 `SocApp::describe()` 在 `ready` 里声明 |
| `Policy`（宿主的编译期常量表） | 第一方固件 | 每个能力的风险级、同意方式、参数上下限、缺省级别 | **收窄**。只能削，不能扩：manifest 要 640×360 相机，策略给的是 `min(要的, 策略上限)` |
| `GrantRecord`（落盘 JSON） | 用户在配对手机上做出的决定 | `record_version`、`id`、`signing_key_hash`、`manifest_hash`、`policy_version`、每项授权的 `decision` | **同意**。安装/首次启动时问，之后复用；manifest 哈希或签名 key 变了这项授权作废（不是继承） |

一次启动的授权 = `manifest.permissions ∩ policy(manifest) ∩ grant_record(id, key_hash, manifest_hash, policy_version)`。三项缺一就 `denied`；任何一项多出来也不会授予。`AppProcess` 拿到的 `AppGrant` 正是这个交集的投影（`hello` 的顶层字段），`serve()` 的每条调用都还要再问一次 `Authorizer::check(cap, detail)`——**唯一的强制点**。

**封闭能力表**（`sim/glasses/app_permissions.hpp` 的 `AppCapability` 枚举；未知名字在安装时就是错误，不是忽略）：

| 能力名 | 风险 | 同意 | 参数与上限 | 对应调用 |
| --- | --- | --- | --- | --- |
| `display.app` | 低 | 运行时首次使用 | 无 | `show_card(HudLayer::app, …)`、`clear_card(app)` |
| `display.toast` | 低 | 运行时首次使用 | 无 | `show(text)`、`show_card/clear_card(toast)` |
| `display.alert` | — | **系统专用**，永远不授予第三方 | 无 | `HudLayer::alert`；manifest 声明它直接安装失败 |
| `audio.speak` | 中（打断用户） | 运行时首次使用 | 无 | `speak(text)` |
| `voice.hear` | 高（麦克风） | 运行时首次使用 | 无 | `utterance()` / `claim_utterance()` |
| `camera.frames` | 高 | 运行时首次使用 | `max_w ≤ 640`、`max_h ≤ 360`、`fps ≤ 30`、`slots ≤ 4` | `camera_frame()`、`ambient_light()` |
| `agent.ask` | 中（走手机/云） | 安装时（配对手机） | 无 | `ask(text, …)` |
| `sensor.read` | 低 | 安装时（列出传感器） | `ids[]` 白名单，只允许已挂载的 SoC 传感器；`"*"` 不认 | `sensor(id)` |
| `link.status` | 低 | 安装时 | 无 | `phone_connected()` |
| `link.handoff` | 高（外部动作） | 安装时（列出种类） | `kinds[]` ⊂ `{pay, open_link, order}` | `hand_off(kind, payload)` |

`now()`、`head_input()`、`log()`、`keep_awake` 的预算、`release_focus` 是**隐式能力**（宿主管着预算，不需要申请）。`trigger` 的 `wants` 声明同理：它是应用想被什么事件叫醒，不是用户权限；调度器用 `wants()` 查缓存（§12.2）。

**缺省与拒绝语义**

- `ask` 的缺省是**关**（旧代码缺省 `true` 是错的）：问一次 agent 就可能出网、花钱。manifest 不申请就没有 `agent.ask`。
- 未授权调用的回复统一是 `{"seq":N,"ok":false,"error":"denied","cap":"<能力名>"}`。`camera_frame()` / `ambient_light()` 是本地读（没有往返）：未授权时 `hello` 里 `camera=false`，**fd 4 根本不传给子进程**，客户端不映射环，返回 `nullptr` / 0.5；`granted("camera.frames")` 是 false。
- 授权按**焦点**叠加（§4.6）：相机即使获批，失焦/冻结时宿主也停写并**清零环**（`SharedRing::reset_for_reuse()`），应用回来前读不到旧画面。
- 每次拒绝记一条审计日志：`应用[id] <能力> 被拒绝（<细节>）`，限速后进系统日志。

**生命周期**

1. **安装/更新**：解析 `app.json`，逐项校验（未知能力、参数超上限、`display.alert`、高风险缺 `reason`、未知传感器 id、未知 handoff 种类 → 安装失败并保留旧版本）；签名验证仍按 §10 留给第 3 步，这里用 `signing_key` 摘要占位。
2. **启动**：算交集；`hello` 发出；manifest 哈希/签名 key/策略版本变化的项**不会**继承旧决定（更新后新增权限要重新同意，删掉的权限自动消失）。
3. **运行期撤销**：宿主 `Authorizer::revoke(cap)` 改本进程的授权并把 `GrantRecord` 落盘；下一次 `serve()` 起该能力即 `denied`，宿主同时发 `event: grant_changed`（应用可选读，`ctx.granted()` 更新），进程**不杀**。
4. **持久化**：`GrantRecord` 由 `GrantStore` 读写单个 JSON 文件（`--state DIR/app-grants.json`；测试用临时目录）；记录以 `id + signing_key_hash` 为键，内容带 `manifest_hash`/`policy_version`，不匹配即丢弃（不复用旧授权）。

**代码位置与测试**：`sim/glasses/app_permissions.{hpp,cpp}`（能力名解析、manifest 解析与校验、风险/同意/上限表、`Authorizer`、`GrantStore`）；`AppProcess` 持有 `Authorizer`（从 `Config.manifest` + `Config.policy` + `Config.grant_record` 或开发覆盖 `Config.grant` 派生）；端到端测试见 §13 的 `test_app_permissions_*`。

## 7. 配额与看门狗

宿主对每个应用强制执行，应用无法绕过：

### 7.1 回调

| 项 | 缺省 | 手段 |
| --- | --- | --- |
| `on_tick` 频率 | 60 Hz（可配到 1 kHz，但需要理由） | 宿主管节拍，不是应用调多少就转多少 |
| 单次回调墙钟 | 50 ms | 超时 `SIGKILL` |
| CPU 时间 | `RLIMIT_CPU`，按清醒时长计 | 内核 |
| 内存 | `RLIMIT_AS`（例如 64 MiB，含映射的相机环和出站环）；cgroup v2 `memory.max` 同量级、`memory.high` 更松（§4.4） | 内核；`RLIMIT_AS` 超了 `malloc`/`mmap` 直接失败，应用自己处理 `bad_alloc` 或崩溃，宿主按本节重启 |
| 打开文件数 | `RLIMIT_NOFILE = 8`（0/1/2 + ipc + 预留） | 内核 |
| `keep_awake` | `grant.keep_awake_max_ms`（射箭是 60000） | 服务端截断 + 日志 |

**`on_tick` 频率要由宿主管**，这是从当前实现直接推出来的教训：射箭游戏在 `on_tick` 里每毫秒被调一次，第一次实现里每个 tick 重建卡片，把 12 秒的虚拟时间拖成 44 秒墙钟（`docs/glasses-sim.md` §4）。现在靠应用自己限速（`kDrawMs = 50`），对第三方不公平也不可靠。第一步已经把**节拍**从应用手里拿走（`AppHost::tick_due`，按 `tick_hz` 分发；托管应用不再被每毫秒调一次），但**重绘合并**还没有：卡片仍是一张一张同步解码上屏的。隔离后宿主再加合并：

### 7.2 重绘合并

卡片到达宿主后进一个"待渲染"槽，宿主在面板的刷新节拍（`GlassesSimulator::refresh_panel`）里取最新的一张。应用一秒钟送 1000 张卡片只会让宿主丢弃前 999 张，并记一条"重绘过频"的日志。面板差分、DSI 带宽、功耗都不受影响。

这条也顺带修掉一个隐患：现在 `show_card` 每次调用都往 `Display` 里塞一张新卡并 `++version_`，面板立刻重光栅化。

## 8. 焦点与语音仲裁

"先认领者赢"（`docs/glasses-sim.md` §4 的规则）在 demo 里成立，因为只有一个游戏。平台上必须由宿主仲裁：

- 宿主维护**焦点**：前台应用、系统 UI、语音助手三档。
- 一句话到来时，宿主按焦点顺序询问"你要不要"，问到的第一个拿走。后台应用**不参与**仲裁（冻结中的进程根本收不到）。
- 前台应用占屏期间，系统语音助手不自动接话（这正是射箭游戏踩到的坑：没有手机/网络时助手只会回答"这个问题需要手机或网络"，盖在游戏上）。
- 显示同理：只有前台应用能用 `app` 层；`alert` 层更高，只由系统组件（跌倒、危险提醒）使用，第三方应用无权。

越权使用图层返回 `denied`。

## 9. OS 级沙盒

进程隔离的第一层是"不同的地址空间"，第二层是"没有能用的系统调用"。宿主在 `exec` 前对子进程设：

| 手段 | 配置 | 挡住什么 |
| --- | --- | --- |
| 专用 uid | `app-<id>`，不属于任何组 | 读别的应用的数据目录、读配对密钥 |
| `seccomp` 白名单 | `read/write/close/mmap/munmap/mprotect/futex/clock_gettime/getrandom/exit/_exit/rt_sigreturn/madvise/mremap`（+ 应用显式申请的扩展） | `open`、`socket`、`ptrace`、`execve`、`ioctl` |
| 网络 | 无网络命名空间，或 seccomp 直接拒绝 `socket` | 绕过宿主上传数据 |
| `Landlock`（内有则用） | 只读 `/usr/lib/app-<id>/`、读写自己的数据目录 | 纵深防御 |
| 文件系统 | 只挂载 bundle 与私有数据目录；`/proc` 不挂 | 侧信道、环境变量泄露 |
| 环境变量 | 清空后只设 `APP_ID`、`APP_DATA` | 泄露宿主密钥 |
| rlimit | 见 §7.1 | fork bomb、内存炸弹 |
| 进程组 | 独立进程组 | 信号互相干扰 |

**关键点：应用没有 `open`/`socket`。** 这不是限制得太狠，而是把"我要读文件/联网"变成一次显式的能力申请，由宿主代理并审阅。这也解释了为什么 `ask()` 和 `hand_off()` 必须存在——它们就是应用唯一的"外部世界"。

**过滤器的安装时机**（容易写错的一点）：seccomp 必须在动态链接器把 `.so` 都载入、静态构造都跑完之后才安装，否则 `open`/`mmap` 被拦，进程根本启动不了。而"由应用自己装"又等于让被审计方装锁。所以结构是：

```text
fork/exec  →  exec 的是宿主提供的静态链接 launcher（可信，固定）
           →  launcher: 核对内核凭证（SO_PASSCRED/SCM_CREDENTIALS）、握手、mmap 相机环
           →  launcher: dlopen(libapp.so) + 跑静态构造
           → launcher: prctl(PR_SET_NO_NEW_PRIVS) + seccomp(白名单)
           → launcher: 应用主循环（此后只剩白名单里的系统调用）
```

launcher 静态链接、不依赖应用产物；应用只能在过滤器装好之后拿到控制权。想临时放宽（例如应用要读自己的资源文件），是 `app.json` 里声明、宿主在 launcher 里加进白名单的**具体路径规则**，不是"打开 file 系统调用"。

## 10. 安装与完整性

- bundle 是一个目录/归档：`app.json`（id、名字、版本、`abi`、`signing_key`、`permissions`（§6.5））+ `libapp.so`（或进程程序）+ 资源。
- 签名：Ed25519 签名由设备内置的根公钥链验证（应用商店或企业签名）。**现在仓库里没有签名机制**，`kGlassesAppAbi`（`include/glasses/plugin.hpp:41`）只做版本防误读，防不了恶意和降级。这一块要做，但可以晚于进程隔离落地。
- 版本：`abi` 是**协议版本**（本文 §5 的 `proto`），不再是 C++ ABI 版本。协议只增不改；主版本不一致拒绝加载，并给出可读错误。
- 回滚：保留上一版本目录，新版本首次启动失败则自动回退。

## 11. MCU 那一半：模板不是代码

`SocApp` 可以进进程；`McuSkill` 不行。MCU（STM32N6）没有 MMU、没有进程模型，MCU 上跑的代码就是固件。所以第三方 bundle 的 `McuSkill` 部分只能以**声明式规则**出现：

- `app.json` 里写"什么感知结果、什么传感器事件值得唤醒我"，即现有 `McuSkill` 判定逻辑的一个有界子集（阈值、去抖、组合条件）。
- 固件解析这张规则表并执行它（等价于 `Debouncer` + 字段比较），不需要加载任何代码。
- 真需要任意逻辑时，那是固件功能，走第一方发布。

这也符合现有设计：`docs/agent-boundaries.md` 的模型是"规则引擎在设备上即时执行、语义请求交给手机/云端"。第三方应用在 MCU 上同理——**规则，不是代码**。

## 12. 迁移现有应用

应用源码几乎不动。`SocApp` / `SocContext` 的类定义保持不变（`app_api.hpp`），新增一个"客户端实现"：

```cpp
// SDK 侧（应用进程内）：SocContext 的客户端实现
class IpcSocContext final : public SocContext {
public:
    SimTime now() const override { return now_; }
    HeadInput head_input() const override { return head_; }          // 由 tick 事件更新
    FramePtr camera_frame() const override { return ring_->frame(); } // 只读映射
    void show_card(HudLayer layer, HudCard card) override {          // 序列化进环 + call
        send_call("show_card", card_ring_->put(card));
    }
    void speak(const std::string& text) override { send_oneway("speak", text); }
    // …
};

// 应用入口：宿主 call 进来 -> 反序列化 -> 调 SocApp
WANYI_APP_HOST_LOOP(MyApp);   // 读 fd 3，分发 on_trigger / on_tick / on_reply
```

`app_api.hpp` 里那些 `virtual … = 0` 的方法签名不变，所以射箭游戏只是换一个宿主法编译一次。`on_tick` 从"每毫秒被调"变成"宿主按 `tick_hz` 调"，对应用是**行为收紧**（更少调用），不会让它出错。

`SocApp` 会新增两个**有默认实现**的回调（`on_suspend` / `on_resume`，§4.5），所以老应用不加任何代码也能编译；缺省 `on_suspend` 返回 `false`（没有状态要存），被淘汰后重开。射箭游戏适合保留这个缺省：一局游戏状态没有恢复价值，重开比恢复到半场更符合预期。要想"接着上次"，实现 `on_suspend` 即可，不必改任何调用点。

迁移顺序：

1. **进程内**的 host 服务端 + 客户端 shim，两者直接调用（不打 IPC）。这一步验证序列化和语义，跑现有 `test_archery_game`。**已实现**，见 §12.1。
2. 再把两端拆成两个进程，中间换成 socketpair，测试不变。**已实现**，见 §12.2。
3. 最后加 seccomp/Landlock 与签名。

### 12.1 第一步现在的样子（已经在仓库里）

代码：`sim/glasses/app_host.{hpp,cpp}`（策略）、`platform/glasses_ui/card_frame.{hpp,cpp}`（有界卡片）、`sim/glasses/app_api.hpp` 的 `SocStateWriter`/`SocStateReader`/`ResumeReason`。已经落地的部分：

| 设计里的东西 | 现在的实现 |
| --- | --- |
| 一个应用一个"进程"，失焦冻结 | `AppHost::focus()` 把上一个应用置为 background（内存原样），不再给它 tick、不给它相机 |
| 容量淘汰（LRU） | `max_background`（缺省 2）超了就淘汰最久不用的后台应用 |
| 内存压力淘汰（先杀最大的） | `AppHost::relieve(need)`，逐个杀、逐个重算；前台永不选中。进程内没有真的 cgroup 水位可看，所以还没有谁自己调它——它是接真的水位时要挂的钩子，也是测试里制造场景的入口 |
| `on_suspend` / `on_resume` | 已加入 `SocApp`，有默认实现（`false` / 空）；被淘汰时写状态，回来时 `shown` 或 `restored` |
| 有界状态 4 KiB | `SocStateWriter` 满了就失败（不截断）；`SocStateReader` 读到超界就失败 |
| 卡片跨边界 | `show_card()` 现在真的走 `encode_card_frame` → `decode_card_frame`；超限卡片被拒绝并记日志，不进显示 |
| tick 频率由宿主管 | `AppHost` 按 `tick_hz`（缺省 60 Hz）分发；冻结期间不发，恢复后不补发 |
| 相机按焦点授权 | `SocContext::camera_frame()` / `ambient_light()` 在应用不在前台时返回空 / 0.5 |
| 只有声明了才托管 | `SocApp::wants_lifecycle()`（缺省 false）：射箭游戏声明了，其余编译进来的应用完全不变 |
| 语音启动一个冻结应用 | `SocApp::wants_utterance()`（缺省 false）：宿主在把后台应用拉起来之前只问这一句，因为冻结的进程不会被问别的 |
| 应用自己结束 | `SocContext::release_focus()`：交还前台，停在最后一帧卡片 |
| `keep_awake` 是全局一个截止时间 | 托管应用各自一份，只有在前台才算数 |

还没做的是 §12 的第 3 步：seccomp/Landlock 与签名。第 2 步的进程边界见 §12.2，它不改变上面任何一条语义——只是把函数调用换成了消息。

**在进程内，"淘汰"淘汰的是进程而不是对象。** 一个真实的宿主会把进程杀掉，下次 `fork/exec` 出一个新的；进程内做不到这一点（`SocApp` 由模拟器拥有，生命周期跨越整个运行）。所以宿主建模的是**进程的状态**而不是对象：被淘汰的条目不再被调用、卡片被清掉、只有 `on_suspend` 写下的字节活着，回来时以 `restored` 恢复。对应用来说这与真的重启没有区别——除了它的构造函数没有重跑，而这一步的语义就是"构造函数的工作视为已给定"。

### 12.2 第二步现在的样子：真的进程边界

代码：`sim/glasses/app_ipc.{hpp,cpp}`（线上格式、`Channel`、`SharedRing`）、`sim/glasses/app_process.{hpp,cpp}`（宿主侧，`AppProcess : SocApp`）、`sim/glasses/app_client.{hpp,cpp}`（应用侧运行时 `run_app_process()`）。测试应用是 `tests/test_process_app.cpp`。

**边界是真的，而且可以检查**：测试应用只链接 `glasses_app_client`（应用运行时 + `glasses_ui`），不链接模拟器。它能编译、能跑，只因它只用了公开 API；这正是"两边共用的只有 `app_ipc.hpp`"的结构性证明。

| 设计里的东西 | 现在的实现 |
| --- | --- |
| `fork/exec`，fd 3 是通道、fd 4 是相机环 | `AppProcess::start()`：`fork` → `dup2` → `execve`；子进程拿到的是**配置里的环境**（缺省为空），不是宿主的环境 |
| 身份来自内核 | `SO_PASSCRED` + 每条消息的 `SCM_CREDENTIALS`；宿主核对 `ready` 的发送者 pid 就是自己 fork 的那个。（`SO_PEERCRED` 在这里报的是 socketpair 的创建者，即宿主自己——见 §5.1） |
| 单条消息 64 KiB | `kAppMsgCap`；`recvmsg(MSG_TRUNC)` 读超界消息时按真实长度拒绝，不静默截断 |
| 每种能力一个显式答复 | `serve()` 逐条回答 `show/speak/log/keep_awake/ask/utterance/claim_utterance/phone_connected/hand_off/sensor/show_card/clear_card/release_focus`；未授权就是 `denied`/空，不静默降级 |
| 相机走 `memfd` 环 | `SharedRing`（单写单读、`write_seq`/`slot_seq`、release/acquire）；应用只读映射，只在它位于前台时宿主才写 |
| 卡片跨边界 | 编成 `CardFrame` 放进消息的二进制尾（不是 §5.4 的出站环），宿主 `decode_card_frame` 校验后才上屏；未授权的图层被拒绝 |
| 回调预算 | `callback_ms`（墙钟，缺省 200 ms）；超时 `SIGKILL`、`crashes_++`、不调 `on_suspend`、不记淘汰日志 |
| 崩溃 ≠ 淘汰 | 崩溃走自己的退避（`restart_backoff_ms` 翻倍到上限），不进 `AppHost` 的淘汰计数，也不记淘汰日志；淘汰是宿主的选择，崩溃是应用的问题（`test_app_process_crash` / `test_app_process_state` 各证一半） |
| 冻结的进程不能被问 | `SocApp::describe()` 在启动时声明 `reasons`/`labels`/`launch_words`，宿主从 `ready` 缓存，`wants()`/`wants_utterance()` 查缓存，不往返 |
| 状态跨进程 | `on_suspend` 在子进程里写，宿主原样保存（版本字取应用自己的，见下）并**结束该进程**——淘汰要真的把内存还回来，这也让 `restored` 是真正的冷启动；`on_resume` 之前按需重新 `fork/exec`。宿主从不解释负载 |
| tick 的时钟与头部姿态 | 宿主把 `now` 与最近一次 `HeadInput` 一起放进 tick 消息；应用回调里没有第二次往返 |

**版本字这一处的坑**：应用侧的 `on_suspend` 用的是 `SocStateWriter`，它把 4 字节版本字留在负载最前面；宿主侧的 `on_suspend` 也要往自己的 `SocStateWriter` 里写，而它同样预留了 4 字节。第一版直接把应用返回的全部字节当成负载再写一遍，于是宿主写出的版本字是 0（应用从没写过 0），回来时应用按"版本不认识"把状态丢掉——看起来像"恢复功能没生效"。现在宿主把应用负载的前 4 字节取出来做 `set_version`，其余写在后面：两边各留一个字，但**是同一个字**。

**还没有的**：seccomp/Landlock/签名（第 3 步）；出站卡片环（现在多一次拷贝，语义不变）；RLIMIT/cgroup 配额（`callback_ms` 只抓"不回应"，不抓"吃光内存"）。

**怎么跑**：`wanyi_glasses_sim --session … --app build-core/test_process_app`，或 `--app-dir DIR` 把一个目录里所有可执行文件都登记进去（`--app-camera` 授相机）。启动时日志会写"计数：进程已就绪"——名字来自应用自己的 `ready`。

## 13. 测试

沿用仓库的习惯（确定性、可在 ctest 里跑）：

| 测试 | 状态 | 内容 |
| --- | --- | --- |
| `test_card_frame` | 已实现 | 卡片往返：文字、点、位图、alpha 平面；超限卡片被拒绝；截断/错 magic 被拒绝；重编码字节相同 |
| `test_soc_state` | 已实现 | 有界状态读写往返、版本字、截断读失败、写满后失败（不截断） |
| `test_app_host_lifecycle` | 已实现 | 托管应用在前台才有 tick、按 `tick_hz` 调用（不是每毫秒）；失焦后不再被调用；回来是 `shown`，`away_ms` 正确，恢复后的第一个 tick 落在恢复时刻（没有积压） |
| `test_app_host_capacity` | 已实现 | 超额时 LRU 后台被淘汰（先 `on_suspend`），再打开时以 `restored` 恢复并拿到写下的状态 |
| `test_app_host_pressure` | 已实现 | 内存压力先淘汰 RSS 最大的后台，逐个淘汰到够为止；前台永不选中 |
| `test_app_host_camera_on_focus` | 已实现 | 冻结的应用拿不到相机；进前台的拿到最新帧 |
| `test_app_host_keep_awake` | 已实现 | 前台托管的 `keep_awake` 生效；失焦后不再算数，SoC 照常休眠 |
| `test_archery_hosted` | 已实现 | 射箭游戏走真的生命周期：失焦冻结、回来 `shown`、卡片恢复、卡片跨边界；冻结期间流逝的时间靠 `away_ms` 重新锚定（开局时刻前移、这一局最大 `dt` 小于一个 tick） |
| `test_archery_launch_by_voice` | 已实现 | 冻结的应用不被任何说法打扰；只有 `wants_utterance()` 认的词把它拉回前台（`你好` 不会），回来是 `shown` |
| `test_shared_ring` | 已实现（第 2 步） | `memfd` 环的字节契约：新环没有发布任何帧、写入后可读一次、读过的帧不重读、环形槽总取最新、超槽帧被拒绝（**不截断**）。这条测试抓的是头部布局类的错误——`slot_count` 写错偏移会让新环读成"已发布 2^33 帧"，应用拿到一槽零像素，看上去像一帧黑画面 |
| `test_app_process_roundtrip` | 已实现（第 2 步） | 测试应用真的 `fork/exec`，走完握手；名字来自应用自己；`wants()`/`wants_utterance()` 从声明回答而不往返；托管后 tick、卡片编码→解码上屏、`stop()` 收尸 |
| `test_app_process_camera_ring` | 已实现（第 2 步） | 相机经 `memfd` 环过界，且**帧由 `SocNode` 写进环**（测试不手动 `push`）：应用在自己的进程里读到宿主写的像素（日志与卡片都证明"看到相机"） |
| `test_app_process_state` | 已实现（第 2 步） | 状态真的跨进程：应用在子进程里写 `on_suspend`，宿主原样保存（4 字节版本字 + 负载）并**结束进程**（淘汰要真省内存），回来时冷启动 + `restored`，计数从 1 接着 2 |
| `test_app_process_crash` | 已实现（第 2 步） | 回调死循环在 `callback_ms` 后被 `SIGKILL`、计为崩溃；进程在核里真的没了（pid 已回收，不只是标志位）；不记淘汰；**眼镜还在运行** |
| `test_app_process_restart` | 已实现（第 2 步） | 崩溃后按退避重启（新的进程），再次被调用、再次崩溃：宿主一直重试而不是放弃 |
| `test_app_host_card_ring` | 待后续 | 出站环：槽满返回 `busy` 而不阻塞；宿主持有的卡片不会被应用覆盖（`seq` 校验）；两条路径结果相同（现在卡片走二进制尾，语义已对，少的是零拷贝） |
| `test_app_host_denied` | 已实现（§6.5） | 未授权能力返回 `denied`（相机、图层、传感器、`voice.hear`、`agent.ask` 缺省关），且**不静默降级**；审计日志有 `应用[id]` 前缀 |
| `test_app_permissions_unit` | 已实现（§6.5） | manifest 校验（未知能力、`display.alert` 系统专用、高风险缺 reason、参数超策略、通配传感器、未知 handoff、重复）；哈希忽略顺序、内容变则变；`GrantRecord` 匹配条件（id/key/manifest 哈希/策略版本）与落盘读写、更新；`Authorizer` 交集、id/kind 白名单、几何截断、单条撤销/恢复 |
| `test_app_permissions_denied` | 已实现（§6.5） | 跨进程端到端：未授权相机时 fd 4 **根本没传给子进程**；`sensor.read`/`voice.hear`/`link.status`/`agent.ask`（缺省关）/`link.handoff` 全部 `denied` 且有 `应用[计数]` 审计日志；同一调用在授权后走通（成对断言），白名单外传感器与 kind 仍 `denied` |
| `test_app_permissions_camera_focus` | 已实现（§6.5） | 相机获批、前台有帧；失焦时宿主清零环（`published_seq` 归零），冻结进程手里没有活画面 |
| `test_app_permissions_revoke` | 已实现（§6.5） | 运行期撤销：进程不被杀，下一次调用 `denied`，`ctx.granted()` 变 false（经 `event: grant_changed`），撤销相机清零环；恢复后同一调用成功 |
| `test_app_permissions_manifest` | 已实现（§6.5） | manifest 模式端到端：开发覆盖 `Config.grant` 被忽略；无记录时零能力；有记录时只给 manifest ∩ 记录里的能力；应用卡片仍上屏 |
| `test_app_host_hostile` | 待第 3 步 | 恶意应用尝试 `open` / `socket` / `ptrace`，被 seccomp 拒绝且宿主存活 |
| `test_app_host_evict_not_crash` | 待后续 | 因内存淘汰不进崩溃退避计数；连续淘汰几次后应用仍能正常冷启动（进程外还没把淘汰接到真的"杀进程"） |

其中 `test_app_process_crash` 是这次设计真正要买到的东西：**应用崩溃时，眼镜应该还能说话。** 它在第 2 步里已经是一条会通过的断言，而不只是设计意图。

## 14. 未决问题

- **功耗**：多一个进程就是一份常驻 RAM 和一次上下文切换，冷启动的唤醒路径也要算。冻结的进程不再占 CPU（不在运行队列里），但它的内存仍占着。需要实测（真机或可信的 AR1 功耗模型）。
- **后台预算的实测**：§4.8 的 `max_background = 2`、48 MiB 的后台预算、`memory.high` 的取值都是按量级拍的，得在真机上按 RSS 实测（一个小 C++ 应用 8–20 MiB 也是估计）。
- **后台服务的形态**：§4.8 说"我必须常驻后台"这类需求不该靠保活实现，但"第三方能不能有后台服务、预算多少"没有设计。
- **淘汰策略的调参**：§4.3 选"同一优先级带里先杀 RSS 最大的"，但 RSS 不等于真实回收量（共享页、页缓存）。要不要按 PSS 算，得实测。
- **首帧延迟**：冷启动进程 + 握手 + 共享内存映射，估算 30–80 ms。对一个"说开始射箭就要立刻出画面"的交互，可能要预热（`fork` 好等 `exec`）。
- **`ask()` 等待**：Agent 的回复可能几秒后才来，`on_reply` 是异步事件。应用在等回复期间被切后台，回复不投（进程已经死了）；回到前台后要不要让应用重问，由应用自己决定——宿主不代它记住未完成的请求。
- **状态文件的大小**：4 KiB/应用是暂定值，要看真实的"恢复用户位置"需要多少。
- **签名与商店**：本文只定了协议位置，CA/审核/更新流没有设计。
- **iOS/Android**：手机侧的"应用"是系统应用，进程模型由 OS 提供，这套设计基本不重叠。眼镜侧是 SoC Linux，才是本文的靶子。

## 15. 与现有代码的关系

"之前"一列是第一步落地之前的样子（大部分仍适用于没声明 `wants_lifecycle()` 的应用）；"之后"一列标了哪一步做完了。

| 之前 | 之后 | 状态 |
| --- | --- | --- |
| `platform/glasses_ui/hud_ui.cpp:113` `hud_json`（不传像素） | 新增有界 `CardFrame` 编解码（`platform/glasses_ui/card_frame.{hpp,cpp}`），`hud_json` 保留给查看器/调试 | 第 1 步 ✅ |
| `show_card()` 直接把 `HudCard` 推进 `Display` | 每张卡片都经 `encode` → `decode` 才上屏；超限卡片被拒绝并记日志 | 第 1 步 ✅ |
| `on_tick` 1 kHz | 托管应用由 `AppHost` 按 `tick_hz`（60 Hz）分发 | 第 1 步 ✅ |
| `camera_frame()` 对任何应用都给最新帧 | 按焦点授权：不在前台返回空，`ambient_light()` 返回 0.5 | 第 1 步 ✅ |
| 应用注册后就一直在（`sim/glasses/soc_node.cpp` 的 `apps_`） | 声明 `wants_lifecycle()` 的应用由宿主管焦点与 LRU（§4）：失焦冻结、压力下淘汰 | 第 1 步 ✅ |
| `SocApp` 没有挂起/恢复的概念 | `on_suspend` / `on_resume`（有默认实现）、`SocStateWriter`/`SocStateReader`、`ResumeReason` | 第 1 步 ✅ |
| `sim/glasses/plugin_loader.cpp`（`dlopen`） | 保留为开发模式（`--plugin`）；进程应用为 `sim/glasses/app_process.cpp` + `app_client.cpp`，命令行入口 `--app FILE` / `--app-dir DIR`（相机授权 `--app-camera`） | 第 2 步 ✅ |
| `include/glasses/plugin.hpp` 的 `kGlassesAppAbi` | 进程应用不经过它：协议版本在 `hello`/`ready` 里，入口是 `run_app_process()`（`app_client.hpp`） | 第 2 步 ✅ |
| `SocNode` 直接实现 `SocContext` | 应用侧是 `ClientContext`（`app_client.cpp`）；宿主侧是 `AppProcess::Impl::serve()` + `AppProcess::Host` 钩子（不另起一个 `SocContext`） | 第 2 步 ✅ |
| `keep_awake` 无上限 | 服务端按 `grant.keep_awake_max_ms` 截断 | 第 2 步 ✅ |
| 每个 `show_card` 立即重光栅化 | 宿主合并，面板节拍取最新 | 待后续（tick 节拍已由宿主管，重绘合并还没做，§7.2） |
| `SocNode::keep_awake_until_`（`sim/glasses/soc_node.hpp`，全机共享一个清醒时间） | 托管应用一份自己的清醒时间（`AppEntry::awake_until`），只有在前台才算数；其余应用仍用全局那个 | 第 1 步 ✅ |
| 应用能读到设备的任何东西 | seccomp + 专用 uid + Landlock | 第 3 步 |
| 进程应用只有 `AppGrant` 开发开关，`ask` 缺省开、图层/传感器无白名单、相机 fd 4 无条件传、失焦不清环 | `sim/glasses/app_permissions.{hpp,cpp}`（manifest/policy/`GrantRecord`/`Authorizer`）+ `serve()` 单一强制点；fd 4 按授权传；失焦/撤销清零环；`denied` 显式回复与审计日志 | ✅ §6.5 |
