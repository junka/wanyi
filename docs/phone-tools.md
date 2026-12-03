# 手机只读工具：phone_lookup

手机里已经有用户的日程、提醒事项和联系人，也知道自己的电量、存储和网络状态。`phone_lookup` 让模型按需查询这些信息，用来回答“我下午有什么安排”“还有什么待办”“林晓在哪个部门”这类问题。手机自己的对话能用，眼镜委托给手机的问题也能用。

**只读**：这个工具不新建、修改或删除任何日程、提醒和联系人，也不打开其他 App，只读取已有的信息。

代码：
- 核心模块：`platform/link/phone_lookup.{hpp,cpp}`，负责参数解析、结果格式化和权限提示，宿主机可测；
- iOS 数据来源：`ios/AgentBridge/AGTPhoneLookup.{h,mm}`；
- 模拟器里的仿真手机：`sim/glasses/phone_sim.{hpp,cpp}`，数据来自 JSON。

## 1. 为什么只用一个工具

工具目录最多 8 个工具（`kToolCatalogCapacity`），手机 App 原来已经用满：

- 6 个设备工具：current_time、device_info、copy_to_clipboard、echo、sensor_alert、phone_sensors；
- 2 个记忆工具：remember_fact、invalidate_fact。

做法是把各类查询合成一个工具，参数的第一个词选择数据来源，并用它替换 `device_info`：设备信息成了它的一个来源，内容比原来更多。这样不需要改核心层的容量，眼镜和 MCU 的内存也不受影响。

## 2. 参数

| 参数 | 含义 | 结果示例 |
| --- | --- | --- |
| `calendar today`（默认）/ `tomorrow` / `后天` | 某一天的日程 | `今天 2 项：今天 15:00-16:00 产品评审（3 楼会议室）；今天 19:30-21:00 和小林吃饭（外婆家）` |
| `calendar week` | 今天起 7 天内的日程 | `7 天内 4 项：…` |
| `calendar next` | 下一个还没开始的日程 | `接下来：今天 15:00-16:00 产品评审（3 楼会议室）` |
| `calendar <关键词>` | 30 天内标题或地点含关键词的日程 | `30 天内含“牙医”的日程 1 项：明天 09:30-10:00 牙医复诊（徐汇口腔诊所）` |
| `reminders [关键词]` | 未完成的提醒事项，按截止时间排序 | `未完成 3 项：取快递（今天 20:00）；交电费（周一）；买牛奶` |
| `contacts <名字>` | 按名字查联系人 | `找到 1 位：林晓（设计部）` |
| `contacts <名字> phone` | 同上，附电话号码 | `找到 1 位：林晓（设计部） 138 0000 1234` |
| `device` | 设备状态 | `iPhone14,7 iOS 18.6.2，电量 100%（充电中），可用存储 43 GB，网络 Wi-Fi，温度正常` |
| `music` | 现在播放的音乐（`音乐`、`歌` 也认） | `正在播放：晴天 — 周杰伦（叶惠美）` |
| `health` | 今天的活动与运动中的记录（`健康`、`步数`、`心率` 也认） | `今天 4210 步，步行 3.2 km，心率 78 bpm，运动中：跑步 3.2 km` |
| `nearby [关键词]` | 附近地点，关键词按名称或类别过滤（`附近`、`周围` 也认） | `附近 2 处：星巴克（咖啡店） 120 m；地铁 2 号线（地铁站） 300 m` |

- 来源词也认中文：日程、日历、安排；提醒、待办；联系人、通讯录；设备、电量、存储、网络。英文不分大小写。
- **结果长度**：工具结果最多 192 字节，不会截断半个 UTF-8 字符。放不下的条目写成“…等 N 项”，模型可以换更窄的范围再查。
- **工具说明的长度**：说明 99 字节，参数提示 60 字节，都在目录的上限（128 / 64）以内，测试里有检查。

## 3. 权限与隐私

- **首次使用才申请权限**：某个来源第一次被查询时才弹出系统权限请求，工具立即返回“已请求日历权限，用户允许后再查一次”，不会让工具调用一直等着用户点按。用户拒绝后返回“没有日历权限，可在 设置 › 隐私与安全性 中开启”。
- **iOS 权限**：日历和提醒事项需要完整读取权限（iOS 17 起只写权限读不到内容）。Info.plist 里的用途说明写明只读取、不修改。iOS 18 的“有限通讯录访问”也当作有权限。
- **音乐不需要权限**：`MPNowPlayingInfoCenter` 的媒体信息是公开可读的（仅限播放元数据，不含音频），所以 `music` 不弹授权。
- **健康需要一次授权**：HealthKit 的读取权限，iOS 对读取请求本身不显示“允许/拒绝”（避免探测谁有健康数据），没拿到数据时返回“健康数据暂时没有可读的”。
- **电话号码只在要的时候读**：不带 `phone` 时，连读取都不读电话号码，结果里只有姓名和单位。
- **云端会看到查到的内容**：用云端模型时，查询结果会作为工具结果发给模型服务商。
- **审批策略**：工具是只读的，策略设为直接允许，不需要用户确认。

## 4. 接入点

```text
手机自己的对话   IOSToolExecutor ── phone_lookup ──► run_phone_lookup(shared_phone_lookup())
眼镜委托的请求   PhoneContextEngine（set_lookup）── 在眼镜的工具清单后面加上 phone_lookup
                                                    模型调用时手机就地执行，再问一次模型，眼镜看不到这一步
```

眼镜的工具清单已满时就不加 `phone_lookup`。日志：手机控制台会打印 `[phone-context] 手机执行 phone_lookup(…)：…`。

## 5. iOS 实现

| 来源 | API |
| --- | --- |
| 日程 | EventKit `eventsMatchingPredicate`，最多 20 条；地点只取第一行 |
| 提醒事项 | EventKit `fetchRemindersMatchingPredicate`（异步，最多等 1.5 秒，超时就取消），只看未完成的 |
| 联系人 | Contacts `predicateForContactsMatchingName`，最多 5 位；只在要电话时才请求电话号码字段 |
| 设备 | `hw.machine`、UIDevice（系统版本、电量、充电状态）、低电量模式、`NSURLVolumeAvailableCapacityForImportantUsageKey`、Network 框架的路径监视（Wi-Fi / 蜂窝 / 无网络）、温度状态 |
| 音乐 | `MPNowPlayingInfoCenter.default().nowPlayingInfo`（标题、艺术家、专辑）与 `MPMusicPlayerController` 的播放状态；无权限 |
| 健康 | `HKStatisticsQuery`（今天步数、步行距离）、`HKAnchoredObjectQuery`（最近心率、静息心率）、`HKWorkoutSession` 的进行中记录；需 HealthKit 读权限 |
| 附近 | 用 `AGTPhoneSensors` 已有的定位，`MKLocalSearch` 按类别或名称搜附近；复用定位权限，不额外申请 |

在 macOS 上跑桥接测试时只有 `device`，其他来源返回“不能读取”。

### 真机自检（不需要模型 Key）

```bash
xcrun devicectl device process launch --console --terminate-existing --device $DEVICE_ID $BUNDLE_ID \
  -- -phoneLookupProbe "calendar week;calendar next;reminders;contacts 张;device"
```

App 启动 1 秒后和 20 秒后各查一遍，输出 `[phone-lookup] <参数> -> <结果>`。中间这 20 秒用来在手机上点“允许”。

iPhone 14（iOS 18.6.2）实测：

- `device`：`iPhone14,7 iOS 18.6.2，电量 100%（充电中），可用存储 43 GB，网络 Wi-Fi，温度正常`；
- 日历、提醒事项、通讯录：都正确返回了“已请求…权限”，但这次没有人点允许，**授权之后读到的真实内容还没验证**。

## 6. 模拟器

`--phone-sim` 的 JSON 可以带 `calendar`、`reminders`、`contacts`（格式见 `sim/glasses/phone_sim.hpp`，示例在 `sim/configs/phone_day.json`）。仿真手机的 `PhoneContextEngine` 会把 `phone_lookup` 提供给模型，用 `--cloud` 接一个能调工具的模型就能看到完整流程。本地的 InternVL 1B 不会调工具，会直接编答案，所以不能用它验证这条路径。

## 7. 权限与场景价值的取舍

手机能做的事受系统权限限制，所以按“权限门槛 × 眼镜场景的价值”筛选，而不是把能读的都塞进去。工具目录上限是 8 个（`kToolCatalogCapacity`），已用满，因此新能力都做成 `phone_lookup` 的来源，不新增工具。

| 能力 | iOS 权限 | 眼镜价值 | 结论 |
| --- | --- | --- | --- |
| 日程 / 提醒 / 联系人 / 设备 | EventKit + Contacts（一次授权） | 高 | 已有 |
| 音乐正在播放 | 无（`MPNowPlayingInfoCenter`） | 高：走路时“谁在唱” | **已加 `music`** |
| 今天的步数 / 心率 / 运动 | HealthKit 读权限 | 高：跑步、久坐提醒 | **已加 `health`** |
| 附近地点 | 无额外（用已有定位 + MapKit 搜索） | 高：“附近有什么” | **已加 `nearby`** |
| 剪贴板 | 无权限但**每次读都有系统提示** | 中 | 不加（打断用户） |
| 照片 / 相册 | Photos 权限 | 低（眼镜看的是现实） | 不加 |
| 短信 / 通话记录 | 没有公开 API | — | 不可用 |
| 通知内容 | 无直接读取 API | 已有 ANCS 走蓝牙 | 不加 |
| 打开 App / 发消息 | 需 URL Scheme + 用户确认 | 中 | 已有的 `soc_action`（付款、打开链接） |
| 闹钟 / 计时器 | AlarmKit（iOS 26+，且要用户确认） | 中 | 暂不加 |
| Wi-Fi / 蓝牙开关、其他 App 数据 | 无 API | — | 不可用 |

## 8. 局限与后续

- 照片（Photos）、闹钟（AlarmKit）、剪贴板（每次读有提示）还没接，理由见上一节。
- 手机上没有模型 Key，模型真正调用 `phone_lookup` 的完整流程只在宿主机测试里验证过。
- 手机上没有模型 Key，模型真正调用 `phone_lookup` 的完整流程只在宿主机测试里验证过。
- 日程的日期标签用的是手机当前的时区和日历。
