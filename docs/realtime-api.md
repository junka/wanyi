# 实时多模态 API 与通信协议

本文定义跨平台实时会话 API 的语义，以及第一版可落地的 WebSocket wire protocol。当前仓库已提供 C++ API 和 Linux loopback 验证实现；`RealtimeAgentBridge` 已把实时 turn 接入任务路由与记忆（验证级）；真实 WebSocket、WebRTC 和供应商 adapter 尚未实现。

## 1. 目标与边界

实时语音不是把录音文件放进 `INetworkClient::submit()`。它是一条有状态、双向、可打断的长连接：输入音频连续分片上传，服务端可同时回传转写、文本增量、工具事件和语音分片。图片和视频帧复用同一 turn 与时钟，按需进入同一会话。

API 借鉴实时媒体系统的 session/track/event/flow-control 思路，但不要求核心依赖 WebRTC：

```text
应用采集/播放
    │ IRealtimeSession
    ├── 可靠控制面：session、turn、配置、打断、错误、转写、工具调用
    └── 媒体数据面：带时间戳的音频分片、图片帧、视频帧
             │
             ├── WebSocket-only：控制与媒体都走 WSS
             └── Hybrid：WSS 控制/信令 + RTC 媒体轨（可回退 WSS）
```

`IRealtimeSession` 是平台 adapter 的稳定边界。供应商自己的 WebSocket JSON、Base64、二进制帧、HTTP 或 RTC 细节都在 adapter 内转换，不进入跨端核心头文件。当前 `INetworkClient` 仍用于普通请求/最终响应，不用它承载连续媒体。

## 2. C++ API

公共定义位于 `include/agent/realtime.hpp`：

- `RealtimeSessionConfig`：模型名、输入/输出模态、音频编码、采样率、VAD/端点策略、传输偏好和下行接收窗口。
- `RealtimeSessionId`：设备到服务的逻辑通信会话 ID，不等同于 `TaskId`。
- `RealtimeTurnId`：一次用户发言/交互的 ID；长连接可包含多个 turn，也可跨 Agent task。
- `RealtimePayload`：单个有界文本片段或媒体分片的**元数据**（序号、媒体时间戳、帧 ID、分片 offset 和总帧长）。1 KiB 的媒体字节不在结构体内，见下。
- `RealtimeMediaView`：非拥有字节视图；`send()` 期间仅读取调用者内存，事件侧通过 `borrow_media()` 借用 adapter 自有存储。
- `RealtimeCallId`：单次工具调用的稳定 ID；模型可能重复流式输出同一调用，结果按此去重。
- `RealtimeEvent`：异步会话事件、转写 delta、文本 delta、音频输出、工具调用、错误和打断结果；工具调用事件带 `call_id`。
- `IRealtimeSession`：open、begin-turn、send、end-input、create-response、submit-tool-result、interrupt、borrow-media、acknowledge、reconnect、close 和 poll。

示意调用：

```cpp
agent::RealtimeSessionConfig config;
config.model.assign("realtime-model");
config.input_modalities =
    agent::modality_mask(agent::RealtimeModality::audio) |
    agent::modality_mask(agent::RealtimeModality::image);
config.input_audio_encoding = agent::RealtimeEncoding::pcm_s16le;
config.input_audio_sample_rate = 16000;
config.input_audio_channels = 1;
config.endpoint_mode = agent::RealtimeEndpointMode::semantic_endpointing;
config.transport = agent::RealtimeTransportPreference::prefer_rtc_media;

// IRealtimeSession 的平台实现从 adapter 配置中取得 endpoint 与凭据。
session.open(session_id, config);
// 等待 poll() 收到 session_ready 后再 begin_turn()/send()。
```

`open()` 返回 `accepted` 表示请求已排入 adapter；会话可用性通过 `session_ready` 或 `error` 事件异步通知。`session_ready.negotiation` 必须报告最终输入/输出模态、实际端点模式、VAD 位置和实际媒体传输。`prefer_rtc_media` 回退到 WebSocket 时必须明确报告，语义端点不支持时应拒绝或显式协商 acoustic fallback，不能静默降级。endpoint、访问令牌和平台证书从 adapter 的凭据提供器注入，不能放入 `RealtimeSessionConfig`、媒体 payload 或日志。

### 上传 packet

音频帧、JPEG/PNG 图片和 H.264 Annex-B 视频访问单元都按不大于 `kRealtimePayloadCapacity`（1024 字节）的片段发送。每个 session、每个方向的 `sequence` 单调递增；同一媒体帧所有片段使用同一个 `frame_id` 和 `total_bytes`，`byte_offset` 连续递增，末片设置 `final_fragment`。

公共值类型只携带元数据：`RealtimePayload` 内的 `size` 是本分片字节数，字节本身由 `RealtimeMediaView` 提供。`send()` 只在调用期间读取该视图，`accepted` 表示 adapter 已把 `size` 字节复制进自有有界队列，调用方可立即复用原缓冲区。`payload.size` 与 `media.size` 必须一致，否则返回 `invalid_argument`。文本片段不使用视图，放在 `payload.text`。

```cpp
agent::RealtimeInputPacket packet;
packet.session_id = session_id;
packet.turn_id = turn_id;
packet.sequence = next_sequence;
packet.payload.modality = agent::RealtimeModality::audio;
packet.payload.encoding = agent::RealtimeEncoding::pcm_s16le;
packet.payload.timestamp_us = capture_monotonic_us;
packet.payload.frame_id = audio_packet_id;
packet.payload.byte_offset = 0;
packet.payload.total_bytes = captured_bytes;
packet.payload.size = static_cast<std::uint16_t>(captured_bytes);
packet.payload.final_fragment = true;
packet.media.data = captured_bytes_ptr;   // caller-owned, valid during send()
packet.media.size = packet.payload.size;
session.send(packet);                     // adapter copies on accepted
```

不把 1024 字节内嵌进公共结构体，是为了让 `RealtimeInputPacket`/`RealtimeEvent` 在有界队列中保持较小体积：当前 `RealtimePayload` 约 240 字节、`RealtimeEvent` 约 664 字节，与平台无关、可整体复制。媒体池容量由 adapter 决定（loopback 为上传 4 槽 + 下行 8 槽）。

音频连续帧的时间戳必须使用单调时钟；同一会话的音频、图像和视频时间轴应由设备适配器映射到统一时钟。图像/视频的每个分片都重复帧尺寸和编码元信息。文本片段放在 `payload.text`，使用 UTF-8；调用方不得在 Unicode 码点中间切片。

### 返回值与状态语义

`RealtimeResult` 用于所有控制方法和 `send()`，语义统一：

| 返回值 | 语义 |
| --- | --- |
| `accepted` | 操作已完成或已入队：`send()` 表示 adapter 已复制整个 packet 到自有有界队列，调用方可复用原内存；`open()`/`begin_turn()`/`interrupt()`/`close()` 表示控制动作已接受，对应事件随 `poll()` 返回 |
| `would_block` | 未接收、无副作用：上传队列或事件队列满。`send()` 时保持相同 `sequence` 和 payload 稍后重试；`open()`/`begin_turn()`/`interrupt()`/`close()` 返回 `would_block` 表示事件槽已满，调用方应先 `poll()` 腾出空间后重新调用（例如 `close()` 在队列满时不改变 session 状态） |
| `invalid_argument` | 序号、模态、编码、turn、帧边界或媒体视图长度无效 |
| `invalid_state` | session/turn 生命周期不允许该操作（如未打开、turn 不匹配、已 `end_input`） |
| `unsupported` | 当前 adapter 或协商能力不支持该模态/传输/端点方式 |
| `failed` | 不可恢复的传输错误；也可通过 `poll()` 返回 `RealtimePollStatus::failed` 观察 |

`poll()` 的四种结果：

| 状态 | 含义 |
| --- | --- |
| `empty` | 当前没有待交付事件，但 session 仍可继续收发 |
| `ready` | `event` 已被填充，可交付 UI/播放层 |
| `closed` | session 已正常关闭且事件已排空，调用方应停止 poll |
| `failed` | 传输层不可恢复失败；调用方应重建 session，不再复用该连接 |

禁止“返回 accepted 但后台继续引用调用者临时缓冲区”。实时视频可以在尚未发送任何分片前丢弃旧帧以控制延迟；一旦一个帧的部分分片已接受，应继续完成该帧或调用 `abort_media_frame()`，不能让后续帧误拼接。音频丢帧必须由明确的 discontinuity/错误策略处理，不可沿用视频的 latest-frame-wins 策略。

### 下行流、接收窗口与打断

应用反复调用 `poll()` 消费事件。服务端输出文本用 `output_text_delta`，语音用带时间戳的 `output_audio` 事件；输入转写用 `input_transcript_delta` / `input_transcript_final`。事件含 `response_id` 和 `turn_id`，旧 response 的迟到音频可在播放前丢弃。

输出媒体事件的字节不内嵌在 `RealtimeEvent` 中。`poll()` 只交付元数据；应用通过 `borrow_media(session_id, event_id, view)` 取得 adapter 自有的字节视图，该视图在事件被 `acknowledge()` 或 session 关闭前有效，不得越过该生命周期保存。典型顺序：

```cpp
agent::RealtimeEvent event;
while (session.poll(event) == agent::RealtimePollStatus::ready) {
    if (event.kind == agent::RealtimeEventKind::output_audio) {
        agent::RealtimeMediaView media;
        if (!session.borrow_media(session_id, event.event_id, media)) {
            continue;  // 事件已被回收或不是媒体事件
        }
        if (!playback_queue.push(media)) {
            break;     // 播放队列满：暂缓 poll/ack，施加背压
        }
        session.acknowledge(session_id, event.event_id);  // 复制成功后归还窗口
    }
}
```

`borrow_media()` 只对已 `poll()` 交付且尚未 `acknowledge()` 的媒体事件成功；对未交付或已确认的事件返回 `false`。`receive_window` 默认 4、最大 8；播放队列满时暂缓 poll/ack，让传输层施加背压，不能先确认后静默丢音频。

用户插话时，UI/音频适配器应先立即清空本地尚未播放的旧 response 音频，再调用 `interrupt(session, turn, response)`。网络侧取消是异步的；取消确认到达前的旧 response chunk 必须通过 `response_id` 过滤。

`interrupt()` 会丢弃尚未发送的上传分片。音频不能静默续接：adapter 应统计被丢弃的音频分片，并把打断后第一个被接受的音频分片标记 `payload.discontinuity = true`，让传输/解码端查询真实状态而不是跨间隙拼接。视频仍使用 latest-frame-wins，直接丢弃即可。`abort_media_frame()` 丢弃已入队音频分片时同样设置该标志。

## 3. 断句与全双工模式

`RealtimeEndpointMode` 将端点策略显式化，避免把某一个 VAD 参数误当作所有实时模型的通用行为。配置表达期望模式，最终生效模式以 `session_ready.negotiation` 为准：

| 模式 | 行为 | 适用场景 |
| --- | --- | --- |
| `manual` | PTT/应用显式 `end_input()`，可再 `request_response()` | 对讲机、按钮录音、严格回合控制 |
| `acoustic_vad` | 按声学起止与静音时长判句；可在设备端或服务端执行 | 低延迟基础语音输入 |
| `semantic_endpointing` | 结合 partial transcript 与声学静音判断；句法未完整时可延长等待，但受最大等待时间限制 | 自然口语、停顿思考较多的场景 |
| `native_full_duplex` | provider 连续处理收发音频，自行决定说话、倾听和插话边界 | provider 明确支持原生全双工时 |

`vad_location` 指明声学 VAD 在设备端或服务端；`vad_silence_ms`、`vad_threshold_percent`、`semantic_min_silence_ms` 和 `semantic_max_wait_ms` 都是可配置起点，不是跨模型标准。语义端点依赖服务端的实时转写/语义能力；adapter 不支持时应返回 `unsupported` 或显式协商 acoustic fallback，不能悄悄改变语义。

`native_full_duplex` 下不能要求客户端先等完整 transcript 再启动响应；以 `speech_started`、`speech_stopped`、`response_started`、`response_interrupted` 和 `response_completed` 事件驱动 UI/播放。设备端 barge-in 检测仍可作为低延迟本地保护，但最终 turn 管理由支持该模式的 provider adapter 协商。

示例中的 500ms acoustic 静音、800ms semantic 最小静音和 1500ms 最大等待只是可调初值。需按语言、麦克风阵列、噪声环境、端侧播放回声和产品交互做线上/设备测试。

## 4. WebSocket 与 RTC 混合 wire protocol

### 传输选择

`RealtimeTransportPreference`：

- `websocket_only`：控制与媒体都经 WSS；首版最容易部署、调试和穿越企业网络。
- `prefer_rtc_media`：可靠控制面仍用 WSS/信令；协商成功则媒体走 RTC，否则回退到 WSS。
- `require_rtc_media`：必须建立 RTC 媒体轨，否则 open 失败。

推荐服务拓扑：

```text
移动端/眼镜
  ├── WSS：鉴权、会话协商、turn 控制、转写/文本/工具/错误事件
  └── RTC：音频上行与音频下行；需要时承载视频 track
           │
           v
Realtime Gateway / Media Edge
  ├── 弱网：jitter buffer、拥塞控制、丢包恢复、音频设备时钟同步
  └── Provider Adapter：转成具体模型厂商的 WebSocket/HTTP/RTC 协议
```

RTC 解决设备到媒体边缘节点的低延迟媒体传输，不等同于模型推理协议。模型 adapter 可以继续通过供应商 WebSocket 或 HTTP 调用 ASR/LLM/TTS。WebSocket-only 是初始实现路径；RTC 是可插拔媒体 adapter，不要求 AgentCore 自带完整 WebRTC 栈。

### 第一方 WebSocket v1

第一方 gateway 的控制帧使用 UTF-8 JSON，音视频使用独立二进制 WebSocket frame，避免 JSON/Base64 对大媒体造成额外复制与膨胀。供应商若要求 JSON/Base64 或不同事件名，由 provider adapter 转换；不要将下方示例误认为某一家模型的原生 API 格式。

客户端控制消息示例：

```json
{"v":1,"type":"session.open","session_id":"42","model":"realtime-model","input":["audio","image","video"],"output":["text","audio"],"audio":{"input_codec":"pcm_s16le","input_rate":16000,"input_channels":1},"endpoint":{"mode":"semantic_endpointing","min_silence_ms":800,"max_wait_ms":1500},"transport":"prefer_rtc_media"}
{"v":1,"type":"turn.begin","session_id":"42","turn_id":7,"automatic_response":false}
{"v":1,"type":"input.commit","session_id":"42","turn_id":7}
{"v":1,"type":"response.create","session_id":"42","turn_id":7}
{"v":1,"type":"response.cancel","session_id":"42","turn_id":7,"response_id":12}
{"v":1,"type":"flow.ack","session_id":"42","event_id":105}
{"v":1,"type":"tool.result","session_id":"42","turn_id":7,"call_id":31,"result":"42 Main St"}
```

`automatic_response=true` 时，`input.commit` 可触发服务端生成；设为 `false` 时，客户端必须显式发送 `response.create`。服务端控制事件示例：`session.ready`、`speech.started`、`speech.stopped`、`transcript.delta`、`transcript.final`、`response.started`、`text.delta`、`tool.call`、`response.done`、`response.interrupted`、`session.resumed` 和 `error`。`session.ready` 携带协商后的模态、端点模式、VAD 位置和媒体传输。其他事件都含版本、session、turn、server sequence；`tool.call` 含稳定 `call_id`，客户端以 `tool.result` 携带同一 `call_id` 回传本地执行结果，服务端按 `call_id` 去重。

二进制媒体 frame 固定使用 network byte order，不可直接 `memcpy` C++ struct 到 socket：

| 字段 | 字节 | 说明 |
| --- | ---: | --- |
| magic | 4 | ASCII `AGNT` |
| version | 1 | 当前为 1 |
| media kind | 1 | 1 audio、2 image、3 video |
| flags | 2 | bit 0 表示帧末片；bit 1 表示视频关键帧；bit 2 表示媒体 discontinuity |
| session id | 8 | 无符号整数 |
| turn id | 4 | 无符号整数 |
| sequence | 4 | 客户端或服务端各自单调递增 |
| timestamp_us | 8 | 单调媒体时钟微秒 |
| frame id | 4 | 同一媒体访问单元/图像帧标识 |
| byte offset | 4 | 本分片在完整帧中的起始偏移 |
| total bytes | 4 | 完整帧长度 |
| payload length | 2 | 后续 payload 字节数，最大 1024 |
| encoding | 2 | PCM S16LE、Opus、JPEG、PNG、H.264 Annex-B 等协议枚举 |
| width / height | 4 | 图像/视频尺寸；音频置零 |
| payload | 可变 | `payload length` 字节 |

总头长 52 字节。解析器必须先验证版本、长度、frame offset/total、session 状态和协商模态，再分配或入队。生产 gateway 可以调整传输分片大小，但 C++ API 仍保持固定容量，由 adapter 做聚合/切片。

### RTC adapter 映射

RTC 模式使用控制连接协商 ICE/DTLS-SRTP 与媒体能力；音频和视频映射到独立媒体轨，控制、转写 delta、工具事件和取消映射到可靠有序数据通道或伴随 WSS。映射时保留 C++ API 中的 session/turn/response ID、媒体时钟、消费确认及错误语义。弱网下视频优先丢弃过期帧，音频保持连续性并使用 jitter buffer/PLC；具体 codec、拥塞控制与 FEC 属于 RTC adapter。

## 5. 重连、鉴权与隐私

- 使用 TLS/WSS 和短时效凭据；凭据由平台安全存储/credential provider 注入，禁止放进日志、任务摘要或归档。
- `reconnect(last_server_sequence)` 只有服务端支持 session resume token 与事件去重时才可成功；loopback 当前返回 `unsupported`。
- 无法恢复时创建新 session，从任务快照重建文本上下文；不自动重播旧音频/视频，避免重复执行工具、重复回复或复用过期画面。
- 工具调用使用 response/call ID 幂等；执行权限仍由本地 `ISystemToolExecutor` 控制，不因为模型通过流返回 tool call 就直接执行。
- 实时媒体默认只在传输 buffer 和模型会话中短暂存在，不进入 `ITaskMemory` 或 archive。需要保存 transcript、图片或视频时，由用户授权策略显式选择 retention；图片/视频大对象应通过独立加密 blob store 引用，而不是扩大核心 packet。
- 记录 latency、sequence gap、jitter、丢包、重连和 VAD/endpoint 决策指标，但避免记录原始音视频和 bearer token。

## 6. 与 AgentCore 的集成边界

`IRealtimeSession` 是通信层；`RealtimeAgentBridge`（`include/agent/realtime_bridge.hpp`、`src/realtime_bridge.cpp`）是二者之间的应用层桥。核心设计是**不把实时事件灌进 `AgentCore::tick()`**：实时是 provider 生成回复的连续事件流，而 `AgentCore` 是本地推理的单消费者状态机；若把 transcript 变成 `AgentEvent` 再推理，会重复作答。因此 bridge 自己拥有实时流程需要的少量逻辑：

1. **路由**：把 `input_transcript_final` 翻译成内部 `AgentEvent`，复用 `ITaskRouter` + `TaskStack` 异步判定 continue/new/resume。可透传 `RealtimeEvent::task_route_hint` / `requested_task_id` 强制或禁止切换。路由是异步的，`pump()` 每次推进一点；路由期间到达的新 transcript 只保留最新一条（避免重复 turn）。
2. **记忆**：用户 transcript 在路由确定目标 task 后写入；assistant 文本按 `output_text_delta` 累积，仅在 `response_completed` 时提交。分配 bridge 本地单调 id（不直接用 turn id，因它按 session 重启），user/agent 两条共享同一 id、以 role 区分，用于关联；该 id 随进程重启归零，store 不得把它当作跨重启的去重键。`response_interrupted` 丢弃未完成回复，不写入。
3. **流式输出**：`output_text_delta` / `output_audio` 直接投递 `IOutputSink`，不等待整轮；音频仅在 sink 接受后才 `acknowledge()`，sink 为空时归还窗口的责任明确交回调用方。
4. **工具**：`tool_call` 交给 `ISystemToolExecutor`（本地 allowlist/授权），完成后调用 `submit_tool_result(session, turn, call_id, result)` 送回同一 turn。`call_id` 由 adapter 保证稳定且去重，重试安全。`response_completed` 在工具结果未返回前到达视为错误。执行器 `submit` 失败或 `poll` 返回 `failed` 时回传 `"tool failed"`，与超时一样让 provider 结束本次 response，不再让 `pump()` 失败拆掉整个 session（只有传输层/目录读取等不可恢复错误才返回 `false`）。
5. **竞态**：完成事件早于路由完成时暂存（`deferred`），路由落地后再提交；打断立即丢弃累积回复。
6. **超时与释放**：`set_wait_timeout_ms(ms)` 以 `pump()` 的 `now_ms`（`uint32_t` 回绕安全）限制每次后端等待，`0`（默认）关闭。路由超时：取消 router 请求，transcript 按 clarify 同样的规则落到活跃任务（无活跃任务则新建），turn 不丢失，计入 `route_timeouts()`。工具超时：取消执行器请求，并以 `"tool timed out"` 作为该 `call_id` 的结果回传，使 provider 能结束本次 response，计入 `tool_timeouts()`。`pump()` 返回 `false` 后、重建 session 前应调用 `reset()`：它取消在途的路由与工具请求并清空暂存/延迟状态，已绑定的任务和已写入的记忆保留。由 `test_realtime_bridge_wait_timeouts`、`test_realtime_bridge_reset_releases_backends` 固定。
7. **工具目录与策略**：执行器声明了工具目录时，目录外的调用回传 `"unknown tool"`，`user_only` 工具回传 `"tool not available to the model"`，都不执行。`set_tool_policy(IToolPolicy*)` 让实时工具调用经过与 `AgentCore` 相同的策略（来源为 `ToolOrigin::realtime`）。实时 turn 不能暂停等人确认，所以 `ask` 按拒绝处理：工具不执行，该 `call_id` 收到 `"tool needs approval"`；`deny` 收到 `"tool denied by policy"`。两者都计入 `tool_calls_denied()`，provider 的 response 仍能结束。由 `test_realtime_bridge_tool_policy` 固定。
8. **打断时只记录听到的部分**：被打断的回复不再整段丢弃，而是保留用户实际听到的部分，参考 LiveKit 和 Pipecat 的打断处理，以及 OpenAI Realtime 的 truncate。来源有两种，按优先级：provider 在 `response_interrupted` 的 `message` 里给出的已播放文本（例如它按实际播放的音频截断过转写）；否则由 `IOutputSink::heard_text_bytes(turn)` 报告本轮回复文本已经送达听者（说出或显示）的字节数，桥按 UTF-8 字符边界截取。截取结果加上 ` [interrupted]` 标记，按完成的 turn 写入记忆并计入轮数，避免下一轮模型以为用户听完了整句。两种来源都没有（默认）时，行为与以前相同：丢弃部分回复。路由未完成时同样延后记录。由 `test_realtime_interruption_keeps_heard_text` 固定。

`SessionId`/`TurnId`/`TaskId` 是不同类型，bridge 是唯一的翻译边界，绝不混用。

`platform/linux/realtime_loopback.*` 是确定性 API 验证适配器：固定 4 个上传 packet 槽、固定 8 个事件槽，媒体字节存于 adapter 自有池（上传 4 + 下行 8 槽），可注入模拟服务端事件（`inject_server_event(event, media)`），可通过 `fail_transport()` 模拟不可恢复传输失败以验证 `RealtimePollStatus::failed`，并以 `take_tool_result()` 取出 bridge 回传的本地工具结果。它只接受手动端点模式，RTC 优先时明确回退到 WebSocket，要求 RTC 或未实现的语义/全双工端点时返回 `unsupported`。它不访问网络、不做编解码或 VAD，也不代表生产持久化或弱网行为。

`RealtimeAgentBridge` 本身也是验证级实现：路由复用 `StubTaskRouter` 的 hint 逻辑，未接语义路由；不接 `IInferenceEngine`（provider 自带回复）；未处理 session 重建后的 resume 语义。
