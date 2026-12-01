# 手机通知转发到眼镜（ANCS）

来电、短信、微信消息和语音通话、日历提醒等手机通知，按用户在手机上设置的规则转发到眼镜：有的只显示一行字，有的同时振动，来电会持续提醒；推送太多的 App 可以关掉。

代码：
- **ANCS 协议**：`platform/link/ancs.{hpp,cpp}`，眼镜端客户端，以及模拟用的 iPhone 端；
- **连接生命周期**：`platform/link/ancs_session.{hpp,cpp}`，包括广播、配对、发现、订阅顺序、错误处理和重连，以及 GATT 层的 iPhone 模型；
- **BlueZ 后端**：`platform/linux/bluez_ancs.{hpp,cpp}`（GDBus），守护进程为 `app/ancs_daemon.cpp`（`wanyi_ancs`）；
- **过滤规则**：`platform/link/notify_filter.{hpp,cpp}`；
- **手机自推通知（Android）**：`platform/link/notify_filter.{hpp,cpp}` 的 `notice_frame`/`read_notice`，发送侧 `agent::android_app::AndroidAgent::send_notice`；
- **模拟器里 SoC 上的通知中心**：`sim/glasses/notify_center.{hpp,cpp}`；
- **手机设置页**：`ios/App/NotifySettings.swift`，桥接接口为 `sendNotifyRulesToGlasses:`，统计通过 `AGTGlassesEventNotifyStats` 事件回传；
- **Linux 容器测试**：`sim/tools/test_bluez_ancs.sh`，配合模拟 BlueZ 的 `sim/tools/mock_bluez.py`。

## 1. 为什么走 ANCS，而不是手机 App

iOS 不允许第三方 App 读取其他 App 的通知，没有 Android 那样的通知监听接口。所以本 App 拿不到微信、短信、来电的推送，也就无法替眼镜转发。

iOS 给配件留的正式通道是 **ANCS**（Apple Notification Center Service）：

- 眼镜作为 BLE 配件与 iPhone 绑定，订阅 ANCS 后，iOS 把每条通知直接推给眼镜，包括来电、短信、微信、日历提醒等；
- 每条通知带 App 标识（如 `com.tencent.xin`）、类别（来电、社交、日程……）、标题和正文；
- 手表和手环都是这样拿到通知的；
- 第一次连接时 iOS 会询问是否允许配件接收通知，之后可以在 设置 › 蓝牙 › 眼镜 › 共享系统通知 中修改。

因此分工是：

```text
iPhone ──BLE ANCS──► 眼镜 SoC 的 Wi-Fi/蓝牙二合一芯片 ──host wake──► SoC（BlueZ + wanyi_ancs）
                                                                       │ 过滤
                                                     显示一行 / 振动 ◄──┘（经核间链路交给 MCU）
   手机 App：设置页 ── notify_rules ──► SoC（Wi-Fi 链路）
                    ◄── notify_stats ── SoC（各 App 推送次数，给设置页用）
```

- **蓝牙在 SoC 的二合一芯片上**：MCU 参考芯片 STM32N6 没有蓝牙射频，所以 ANCS 由 SoC 上的 BlueZ 处理。
- **每条通知短暂唤醒 SoC**：SoC 休眠时，蓝牙芯片通过 host-wake 唤醒它，处理一条通知约 300 ms，不开相机，处理完接着休眠。
- **显示和振动由 MCU 执行**：显示一行字和振动通过核间链路交给 MCU（`hud`、`haptic` 帧）；朗读由 SoC 直接做。
- **来电的持续振动也在 MCU 上**：SoC 只发一次 `ring_start`（显示内容和最长时长），来电结束时再发 `ring_stop`。每 2 秒的振动、轻触静音、超时和摘下停止都由 MCU 自己处理，期间 SoC 照常休眠。这样 SoC 不必为整个响铃过程保持清醒，在演示场景里 SoC 能耗从 3.7 mWh 降到 0.54 mWh。
- **系统闹钟不经过 ANCS**：时钟 App 的闹钟和计时器不是普通通知，眼镜收不到。日历和提醒事项的提醒会经过 ANCS（类别为“日程”）。

### Android 手机：手机自己读通知，不需要 ANCS

Android 提供 `NotificationListenerService`，App 在用户授权后可以读全部通知，所以 Android 版没有 ANCS 这一层：手机直接把通知经 Wi-Fi 链路推给眼镜（帧格式见第 4 节“手机自己读通知”），眼镜沿用同一套 `NotifyFilter` 和 `NotifyCenter`，显示、振动、来电提醒的行为与 iOS 完全一致。这省掉了蓝牙配对、iOS 的“共享系统通知”授权和 SoC 被 ANCS 唤醒的功耗；代价是手机 App 必须在运行（前台服务或常驻保活），且链路要在线。

```text
Android 手机（NotificationListenerService）
   └─ notice 帧（Wi-Fi 链路）──► 眼镜 SoC ──► NotifyCenter（同一套过滤规则）
                                              显示一行 / 振动 / 来电 / 朗读
```

## 2. 协议（`ancs.hpp`）

| 特征 | 方向 | 内容 |
| --- | --- | --- |
| Notification Source | iPhone → 眼镜（notify） | 8 字节：事件（新增 / 修改 / 移除）、标志、类别、类别计数、uid |
| Control Point | 眼镜 → iPhone（write） | 取通知属性（App 标识、标题 63、副标题 63、正文 159 字节）；取 App 属性（显示名） |
| Data Source | iPhone → 眼镜（notify） | 上面两种请求的回答，按 MTU 分成多个包 |

`AncsClient` 的处理：

- **只用固定缓冲**：16 条待取队列、512 字节重组缓冲、16 个 App 名缓存，不分配内存。现在跑在 SoC 上，以后换到 MCU 旁的蓝牙芯片上也能直接用。
- **一次只有一个请求在途**：回答拼完整后才取下一条，2 秒没回答就放弃这一条。
- **App 显示名每个 App 只取一次**，之后从缓存读。
- **跳过连接前就有的通知**（PreExisting 标志），避免每次重连都刷屏。
- **“移除”事件会通知上层**：来电接起或挂断时 iOS 会移除通知，眼镜据此停止振动。
- **截断不切断汉字**：iOS 按字节截断时可能切到汉字中间，客户端会退回到完整的 UTF-8 字符。

`AncsPhoneModel` 在模拟器和测试里扮演 iPhone：按 20 字节的 MTU 分包回答，测试里覆盖了分包重组。

## 2a. 连接生命周期（`ancs_session.hpp`）

`AncsSession` 通过一个很薄的蓝牙接口（`IAncsBle`：广播、配对、发现、订阅、写 Control Point、断开）驱动连接。每个蓝牙协议栈实现这个接口：硬件上是 BlueZ，模拟器和测试里是 `AncsGattPhone`。

| 状态 | 做什么 |
| --- | --- |
| 广播（advertising） | 可连接广播，征集 ANCS 服务，iOS 会在蓝牙设置里列出眼镜；已绑定的 iPhone 会自己回连 |
| 已连接（connected） | 在 iPhone 上找 ANCS |
| 配对（pairing） | ANCS 只在加密并绑定的链路上可见、可读：配对一次（iOS 弹窗确认），之后再找 |
| 等待（waiting） | 已绑定，但用户还没允许“共享系统通知”：每 10 秒再找一次 |
| 订阅（subscribing） | 先订阅 Data Source，再订阅 Notification Source（Apple 规定的顺序：回答能到之前，不让通知先到） |
| 就绪（ready） | 通知交给 `AncsClient` |

- **超时和断线都回到广播**：任一步骤 15 秒没有回应，或者连接断开，都回到广播。绑定保留，iPhone 会自动回连，不需要重新配对。
- **Control Point 报错只跳过这一条**：例如 `0xA2` 表示通知已经被撤回，客户端跳过它，继续取下一条。

## 2b. BlueZ 后端（`bluez_ancs.hpp`，`wanyi_ancs`）

| 操作 | BlueZ D-Bus 接口 |
| --- | --- |
| 广播 | 导出 `LEAdvertisement1`（Type `peripheral`、眼镜名、外观 0x01C0 “眼镜”、SolicitUUIDs 为 ANCS），调用 `LEAdvertisingManager1.RegisterAdvertisement` |
| 配对 | 对已连接的 iPhone 调用 `Device1.Pair`；导出的 `Agent1` 负责确认（默认 NoInputNoOutput，iOS 上由用户确认；`--display-yes-no` 时配对码交给眼镜显示） |
| 发现 | 读取 BlueZ 解析出的 iPhone GATT 对象（`ServicesResolved`）：ANCS 服务和三个特征。未配对时立刻报告没有；配对后最多等 4 秒，因为 iOS 可能在加密之后才通过 Service Changed 加入 ANCS |
| 订阅 | `GattCharacteristic1.AcquireNotify`：拿到一个 socket，每条通知一个包。bluetoothd 可能合并短时间内的 `Value` 属性变化信号而丢包，所以不用信号；BlueZ 不支持时退回 `StartNotify` |
| 写 Control Point | `WriteValue`，type 为 `request`（需要应答的写入）；从 D-Bus 错误里解析 ATT 错误码和 ANCS 错误码（0xA0–0xA3） |

- **单线程**：D-Bus 回复和信号都在 `iterate()` 里派发，直接交给会话层，不需要加锁。
- **输出格式**：`wanyi_ancs` 每个决定输出一行 JSON 到 stdout，交给负责显示、振动和朗读的进程：

```text
{"uid":5,"level":"ring","kind":"来电","app":"com.apple.mobilephone","name":"电话","line":"来电 妈妈","speech":"妈妈来电","reason":"分类"}
{"removed":5}
{"state":"ready"}
```

- **编译**：只在 Linux 上、找到 gio-2.0 时编译（CMake 选项 `AGENT_WITH_BLUEZ`）。

### Linux 容器测试（`sim/tools/test_bluez_ancs.sh`）

在 Debian 容器里编译 `wanyi_ancs`，让它在私有的 D-Bus 会话总线上连接 `mock_bluez.py`。后者占用 `org.bluez`，实现上表用到的接口，并在背后扮演一部 iPhone：

1. 眼镜广播后 iPhone 连上来，此时 ANCS 不可见；
2. 配对时调用眼镜的 Agent 确认配对码，配对后才出现 ANCS；
3. `AcquireNotify` 给出 SEQPACKET socket，回答按 20 字节分包；
4. 撤回的通知返回 `0xA2`；
5. 断开一次，再以已绑定的身份回连。

```bash
sim/tools/test_bluez_ancs.sh          # 需要 Docker；在 Linux 上可以加 --here 直接跑
```

结果：

- **全部 11 项检查通过**：广播内容、经 Agent 配对、先订阅 Data Source、不重放旧通知、20 字节分包重组、短信广告丢弃、验证码提醒、来电与结束、`0xA2` 跳过、断线回连后继续收、只配对一次；
- 编译没有警告。

### 上真机前要做的

这些还没有在真机上验证：

- **BlueZ 版本**：需要 5.46 或更新，`AcquireNotify` 从这个版本开始提供。bluetoothd 要开启 LE，`/etc/bluetooth/main.conf` 里设置 `ControllerMode = le` 或 `dual`。
- **蓝牙唤醒**：二合一芯片的 host-wake GPIO 要配置成唤醒源（设备树和 `power/wakeup`），并确认挂起时控制器仍保持连接。不同芯片做法不同。
- **iPhone 用随机地址**：绑定后 BlueZ 通过 IRK 认出同一部手机；`Device1` 路径以绑定后的身份地址为准。
- **一次真实连接**：用 Linux 开发板（或带蓝牙的 Linux 电脑）跑 `wanyi_ancs`，iPhone 在 设置 › 蓝牙 里连接眼镜，确认配对弹窗和“共享系统通知”授权。

## 3. 过滤规则（`notify_filter.hpp`）

每条通知得到一个级别：

| 级别 | 眼镜的表现 |
| --- | --- |
| 关闭 | 丢弃，只记入统计 |
| 只计数 | 不显示，只记入统计 |
| 显示 | MCU 显示一行，例如“微信 张三：晚上一起吃饭吗” |
| 显示并振动 | 一行字加一次振动；命中重要词时还会唤醒 SoC 朗读 |
| 来电式提醒 | 显示来电，每 2 秒振动一次，SoC 朗读一次“妈妈来电” |

来电式提醒在以下任一情况停止：

- 来电结束（iOS 移除了这条通知）；
- 用户轻触眼镜：MCU 直接静音，这一下不会再触发“看一看”，也不唤醒 SoC；
- 超过 30 秒。微信和 QQ 通话的通知结束时不会被撤回，所以只提醒 15 秒。

决定的顺序：

1. **基础级别**：用户为这个 App 设了级别就用 App 的，否则按类别。
   - 默认按类别：来电是来电式提醒；未接来电、语音留言、消息、金融是显示；日程是显示并振动；邮件、健康、位置是只计数；新闻、娱乐是关闭。
   - 微信和 QQ 的语音、视频通话按正文里的“语音通话”“视频通话”认作来电，用来电的级别。
2. **忽略词**：命中就丢弃，例如短信广告里的“退订”。来电不受影响。
3. **重要词**：命中就至少提醒并朗读，例如“验证码”“取件码”“紧急”。iOS 标为重要的通知，“显示”会升为“显示并振动”。
4. **免打扰时段**：降为只计数，跨午夜也正确；可以设置来电仍然提醒。
5. **刷屏限流**：同一 App 在 60 秒内超过 N 条（默认 3 条）时，之后的降为只计数。来电和重要通知不受限制。
6. **未佩戴**：摘下眼镜时什么都不显示。

**统计**：每个 App 记录收到、显示、过滤的条数，最多 32 个 App，满了就替换次数最少的。统计有变化时最多每 5 秒报给手机一次。

**容量**：32 条 App 规则、重要词和忽略词各 12 个，都是固定数组。

## 4. 链路帧和 JSON

```text
手机 → 眼镜  {"type":"notify_rules","rules":{
               "enabled":true,
               "categories":{"incoming_call":"ring","social":"show",...},
               "apps":{"com.taobao.taobao4iphone":"off"},
               "important":["紧急","验证码","取件码"],"ignore":["退订","【广告】"],
               "quiet":{"enabled":true,"from":"23:00","to":"07:00","calls":true},
               "burst":{"max":3,"window_s":60},"im_calls":true,"only_when_worn":true}}
眼镜 → 手机  {"type":"notify_stats","apps":[{"id":"com.tencent.xin","name":"微信","count":12,"shown":8,"filtered":4}]}
```

- 规则在 SoC 上执行，SoC 用与 `wanyi_ancs --rules` 相同的格式读取。
- 规则里缺的字段保持默认值。手机每次连上眼镜都发一遍规则，设置一改马上再发（防抖 0.4 秒）。
- 级别取值：`off`、`quiet`、`show`、`alert`、`ring`；类别名称与 ANCS 一致。

### 手机自己读通知（Android）

iOS 读不到别的 App 的通知，只能让眼镜当 ANCS 配件。Android 有 `NotificationListenerService`，**手机 App 自己就能读**，所以 Android 手机直接把通知经 Wi-Fi 链路推给眼镜，眼镜完全不需要 ANCS/蓝牙：

```text
手机 → 眼镜  {"type":"notice","event":"added","uid":42,"flags":2,
               "category":"incoming_call","app":"com.android.dialer","name":"电话",
               "title":"妈妈","subtitle":"移动","message":""}
手机 → 眼镜  {"type":"notice","event":"removed","uid":42}
```

- 眼镜侧的 `NotifyCenter` 用同一套过滤规则和同一套输出（显示一行 / 振动 / 来电持续提醒 / 朗读），`NotifyCenter::on_phone_notice` 的处理路径与 ANCS 完全一致。
- `category` 用与 ANCS 相同的类别名；`flags` 与 ANCS 的 Notification Source 标志同义（bit0 silent、bit1 important），Android 发送侧按通知的静音/高优先级状态设置，过滤器照常据此提升或封顶级别。`uid` 由手机分配，`removed` 只带 `uid` 就能停掉来电提醒。
- 发送接口：`agent::android_app::AndroidAgent::send_notice(notice, event)`（`platform/android`）；从 Android 的 `StatusBarNotification` 出发用 `post_notice(draft, key)`，撤回用 `remove_notice(key)`，映射在 `platform/link/phone_notice.{hpp,cpp}`。
- 未知类别、缺少 `app`、字段超长会整帧拒绝，不猜测（与 `link_codec` 其它帧一致）。

## 5. 手机设置页

设置 › AI 眼镜 › 通知转发：

- **总开关**，页脚说明 ANCS 和 iOS 的“共享系统通知”开关；
- **按类别**：12 个 ANCS 类别各选一个级别，只有“来电”可以选来电式提醒；
- **按 App**：按眼镜报回的推送次数排序，显示“收到 N 条 · 显示 M · 过滤 K”，每个 App 可以选“按类别”或某个级别。还没推送过的 App 可以手填 App ID 关闭；
- **关键词**：重要词、忽略词，用逗号分隔；
- **免打扰**：开始、结束时间，来电是否仍然提醒；
- **其他**：同一 App 每分钟最多显示几条、微信和 QQ 通话是否按来电提醒、摘下时是否显示。

规则保存在手机的 UserDefaults 里，统计也会保存，眼镜重启后列表不会清空。

## 6. 模拟器

```bash
./build-strict/wanyi_glasses_sim --scenario sim/scenarios/phone_notices.txt \
  --notify-rules sim/scenarios/notify_rules.json --fast
```

场景命令：

- `notify <App ID> <类别> <标题> | <正文>`：模拟 iPhone 推送一条通知；
- `call <名字> [秒数] [answered]`：来电，到时间后移除；没接时还会推送一条未接来电；
- `clock HH:MM`：设定眼镜的本地时间，用于免打扰时段。

连接真机时（`--phone`），手机 App 发来的 `notify_rules` 会应用到 SoC 的过滤器，眼镜也会把 `notify_stats` 报回手机。

**查看器面板**（`--view`）：“手机通知”面板扮演 iPhone，可以选 App、填标题和正文推送，也有快捷按钮（验证码短信、短信广告、群消息 ×5、微信语音通话、来电接或不接、走出或回到蓝牙范围、深夜或中午）。面板显示：

- ANCS 连接状态；
- 收到和显示的条数；
- 蓝牙唤醒 SoC 的次数和时长；
- 眼镜时间；
- 来电提醒中的标记；
- 最近 8 条的处理结果（级别、显示内容、原因）；
- 各 App 的收到、显示、过滤条数。

SDL 窗口多一行蓝牙状态和最近一条通知。

**运行报告**里有一行汇总，例如：

```text
  通知（ANCS，ready，连接 1 次）：收到 15 条，显示 8 条，来电提醒 3 次；蓝牙唤醒 SoC 17 次，共 5.1 s（多耗约 0.534 mWh，不开相机）
    按 App：微信 8（显示 3，过滤 5），电话 3（显示 3，过滤 0），信息 2（显示 1，过滤 1），…
```

模拟器里的 iPhone 是 `AncsGattPhone`，它已经绑定，开机就连上，驱动连接的是和硬件上同一个 `AncsSession`。`phone_ble off|on` 模拟手机走出蓝牙范围再回来。SoC 的统计里有 `bt_wakes`，记录被蓝牙唤醒的次数。

实测（`phone_notices.txt`）：

- 微信消息：显示；
- 短信广告（含“退订”）：丢弃；
- 验证码短信：显示、振动并朗读；
- 妈妈来电：持续振动，7 秒后结束，显示“未接来电 妈妈”；
- 微信语音通话：按来电提醒，15 秒后停止；
- 新闻：关闭；
- 工作群连发 4 条：第 1 条显示，后 3 条被限流；
- 23:30 的微信：落在免打扰时段，只计数；
- 爸爸来电：接起后停止提醒，没有未接通知；
- 摘下眼镜后的消息：不显示。

### 真机验证（iPhone 14）

眼镜模拟器连接真机 App：手机在连上后 0.1 秒发来规则，眼镜应用后按规则过滤（短信广告被丢弃）。眼镜回传的统计在手机上只更新设置页，没有日志，这次没有单独确认。

## 7. 局限与后续

- **BlueZ 后端还没在真机上跑过**：已经在 Linux 容器里对着模拟 BlueZ 验证过 D-Bus 这一层，真实的 iPhone 和蓝牙芯片还没测（见 2b）。
- **还不能在眼镜上接听或挂断**：ANCS 支持对通知执行肯定或否定操作（来电即接听或挂断），眼镜目前只提醒，不执行这类操作。
- **微信、QQ 通话靠正文关键词识别**：它们的文案改了就需要更新关键词。
- **规则只在眼镜上生效**：手机自己的通知不受影响。
