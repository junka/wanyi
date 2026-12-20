# 手机传感器进 prompt：按场景预取 + 按需调用

手机知道的比眼镜多：GPS 定位和所在地点、协处理器判断的运动方式、GPS 速度和航向、气压计的高度变化、本地时间、电量。眼镜把问题交给手机时，手机先补上这些信息，再交给大模型。回答更贴合当下，返回给眼镜的内容也更具体。

代码：
- 核心模块：`platform/link/phone_context.{hpp,cpp}`，iOS 和模拟器共用；
- iOS 传感器：`ios/AgentBridge/AGTPhoneSensors.{h,mm}`；
- 模拟器里的仿真手机：`sim/glasses/phone_sim.{hpp,cpp}`。

## 1. 原来的链路

眼镜（SoC）把请求（`InferenceRequest`，含眼镜的工具清单）通过 `infer` 帧发给手机。手机只做推理，返回决定：回复，或者调用某个工具。工具由眼镜自己的 AgentCore 执行，结果放进 `steps` 再请求一次（[soc-link.md](soc-link.md)）。手机端原来没有用过任何传感器。

## 2. 设计

```text
眼镜 SoC                           链路                      手机
───────                            ────                      ────
InferenceRequest                                             PhoneContextEngine（包在原来的引擎外面）
  device_context:              infer{request}                 ① 读眼镜的场景
    glasses scene: commerce/dining  ───────────►              ② 按场景查表，读一次传感器，追加
    glasses motion: still                                        phone place: 星巴克（咖啡店），上海市黄浦区，中国
    glasses ambient: restaurant                                  phone time: 周五 18:41
                                                              ③ 工具清单加上 phone_sensors
                                                              ④ 模型调 phone_sensors → 手机就地执行，再推理一次
                                   infer_result{decision} ◄── ⑤ 回复，或调用眼镜的工具 → 交还眼镜执行
```

### 2.1 设备上下文（`InferenceRequest::device_context`）

- 一行一个 `key: value`，最多 512 字节，在 prompt 里单独成一节 `Device context:`，位置在记忆之后、用户消息之前。
- **眼镜写**：委托给手机或云端时，`TieredInferenceEngine` 填入眼镜知道的内容：
  - `glasses scene`：最近 30 秒内的场景路径，例如 `commerce/dining (消费 › 用餐)`；
  - `glasses motion`：IMU 判断的运动状态；
  - `glasses ambient`：环境声。
- **手机追加**：`phone place`、`phone motion`、`phone altitude`、`phone time`、`phone battery`，以及只在明确要求时才给的 `phone coords`。
- **链路兼容**：这个字段只在非空时才写进 `infer` 帧，读取时可以缺省。旧版本的眼镜不发这个字段，手机照常工作。

### 2.2 按场景预取（不增加模型往返）

| 眼镜的场景 / 运动 | 手机补充的字段 | 为什么 |
| --- | --- | --- |
| 出行，或运动为骑行、乘车 | 运动（方式、速度、朝向）+ 地点 | “往哪走”“还有多远”需要速度和朝向 |
| 消费、社交、室内 | 地点（店名、类型、街区） | “这家店叫什么”“这里能刷卡吗” |
| 阅读（外文） | 地点（含国家） | 国家决定外文是什么语言、怎么译 |
| 户外 | 地点 + 高度变化 | 爬山、上下坡 |
| 运动为步行、跑步 | 再加高度变化 | 上下楼梯 |
| 任何场景 | 本地时间、电量 | 营业时间、要不要省电 |
| 未知 | 地点 + 时间 | |

传感器只读一次，读的是缓存，不会等 GPS 定位。

### 2.3 按需调用：`phone_sensors` 工具

- **声明**：手机在眼镜的工具清单后面加上 `phone_sensors`（参数：`place | motion | altitude | time | coords | all`）。如果清单已满就不加，这时只有预取的数据。
- **执行**：模型调用它时，由手机就地执行，结果作为一步追加，然后再问一次模型。眼镜看不到这一步。
- **眼镜的工具不受影响**：调用眼镜工具的决定照常交回眼镜。
- **手机自己的对话**：手机 App 本身的工具目录也加了 `phone_sensors` 和 `phone_maps`（7 个设备工具加 2 个记忆工具，再加可选的 `delegate_agent` 内置工具也放得下；目录容量为 12）。

### 2.4 隐私与云端层

- **默认只给地点名**：进 prompt 的是店名、街区、国家，不是坐标。坐标只有模型明确要 `coords` 时才给（例如导航）。
- **只在需要时读传感器**：手机收到眼镜请求或工具调用时才开始读，这时 iOS 才弹出权限请求；Info.plist 里写明了用途。
- **云端层也经过上下文引擎**：`PhoneAgent` 的云端层和本地层一样先过 `PhoneContextEngine`（附场景上下文和手机工具，手机工具就地执行），再交给云端引擎。因此**云端会看到这些信息**：地点（以及模型明确要的坐标）会随 prompt 发给模型服务商；用本地模型时不会离开手机。
- **帧不落盘**：眼镜按视觉策略随请求转发的单帧（448×448 JPEG）在手机的有界内存里只活到这条任务结束/取消/断链，手机不持久化；手机自己的事件图片用另一份存储（`ImageAttachmentStore`），两者按不同事件源分开，不会互相串图。

## 3. iOS 实现

| 数据 | 来源 |
| --- | --- |
| 位置、速度、航向 | CoreLocation（使用期间授权，精度 10 m 级） |
| 地点名、区、国家 | CLGeocoder 反向地理编码（移动超过 100 m 或间隔 2 分钟才重做） |
| 地点类型 | MapKit 附近 60 m 内的兴趣点（咖啡店、餐厅、地铁站等） |
| 运动方式 | CMMotionActivityManager（静止、步行、跑步、骑行、驾车，带置信度） |
| 气压、高度变化 | CMAltimeter（最近 5 分钟的相对高度变化） |
| 电量、时间 | UIDevice、系统时钟 |

眼镜请求的推理引擎外面包了一层 `PhoneContextEngine`，每次附加的内容会以 `[phone-context]` 打到控制台。手机自己的工具执行器多了 `phone_sensors`。在 macOS 上跑桥接测试时只提供时间。

- **开链路时预热**：打开眼镜链路时就启动传感器，所以眼镜的第一个问题就能带上地点。权限请求也在这时弹出，不会等到提问时才弹。
- **反向地理编码失败会重试**：每 5 秒重试一次，最多 3 次。之后等下一次位置更新再试，因为手机不动时，iOS 很久都不会报告新位置。
- **地点名以附近的兴趣点为准**：两个查询谁后返回都不会互相覆盖，地点名和类型总是来自同一个兴趣点。

### 真机验证（iPhone 14，iOS，2026-11-29）

用眼镜模拟器连接真机（[testing.md](testing.md) 第 3 节）：

```bash
./build-strict/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --phone --pair-code 246802
xcrun devicectl device process launch --console --terminate-existing --device $DEVICE_ID $BUNDLE_ID \
  -- -linkEnabled YES -linkHost "" -linkPairCode 246802
```

手机控制台的实际输出（手机放在室内桌上）：

| 眼镜的上下文 | 手机附加的内容 |
| --- | --- |
| 运动：步行（IMU 仿真） | `phone place: 绿地公寓，上海市长宁区，中国`、`phone altitude: 102.5 kPa, +0 m in the last 5 min`、`phone time: 星期日 20:45`、`phone battery: 95%` |
| 场景：消费 › 用餐 | 地点、时间、电量 |
| 运动：骑行（IMU 仿真） | 地点、`phone motion: stationary (90%)`、时间、电量 |

- **定位、反向地理编码、气压计、运动方式、电量**：都有真实读数。开链路时预热后，启动 4 秒后提的第一个问题就带上了地点。
- **速度和朝向**：手机静止且在室内，GPS 没有给出速度，所以这两项没有输出，符合预期。
- **和眼镜不一致时**：最后一行眼镜判为骑行（仿真数据），手机判为静止（真实数据），两条都原样交给模型。

## 4. 模拟器：仿真手机

```bash
./build-strict/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar [--cloud openai …]   # 包内自带 phone.json
```

`--phone-sim` 在进程内放一部手机：
- 传感器来自 JSON 时间线，每条只改它写到的字段；
- 模型用 `--cloud` 配置的引擎，没有配置时用本地桩（只回显，便于查看附加了什么）；
- 日志里会打出“手机 附加手机传感器：……”。

实测（`sensors_day.json` + `phone_day.json`）：

| 时间 | 眼镜 | 问题 | 手机附加的内容 |
| --- | --- | --- | --- |
| 25 s | 餐厅环境声，轻触判为“消费 › 用餐” | 为什么这里这么吵 | `phone place: 星巴克（南京东路店）（咖啡店），上海市黄浦区，中国`；时间、电量 |
| 45 s | IMU 判为骑行 | 我现在往哪个方向走 | 地点 + `phone motion: cycling (90%), 18 km/h，朝东北`；时间、电量 |

## 5. 局限与后续

- 场景到字段的映射表是人工定的，还没有根据回答质量调整过。
- 日程、提醒事项、联系人和设备状态已经做成只读工具 `phone_lookup`，由模型按需调用（[phone-tools.md](phone-tools.md)）。天气、附近的店这类需要联网的信息还没接。
- 手机的回复长度仍然受眼镜显示的 180 字节限制。更详细的内容可以留在手机对话里，眼镜只显示摘要。
