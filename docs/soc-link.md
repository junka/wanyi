# SoC（AI 眼镜）与手机组网

本文描述眼镜（SoC Linux）与手机之间的局域网链路：如何分工、如何发现与配对、帧格式，以及怎样在一台 Mac 上自检。实现位于 `platform/link/`，眼镜模拟器是 `app/soc_sim.cpp`，iOS 端在 `ios/AgentBridge/AGTAgent.mm` 中接入。

## 1. 分工

眼镜和手机各跑一份 `AgentCore`，互相独立：

```text
眼镜（SoC）                                       手机
┌──────────────────────────────┐   局域网 TCP   ┌──────────────────────────────┐
│ AgentCore                    │ ─────────────▶ │ LinkService                  │
│  规则引擎（唤醒/手势/阈值）    │  route/infer   │  ├─ 任务路由（手机配置的模型） │
│  任务栈、任务记忆、本地工具    │ ◀───────────── │  └─ 推理（手机配置的模型）     │
│  LinkTaskRouter ──┐          │  *_result      │                              │
│  LinkInferenceEngine ┘       │                │ 手机自己的 AgentCore（不变）  │
│                              │ ─────────────▶ │ 对话里显示“眼镜听到/眼镜显示” │
│                              │  soc_event/…   │                              │
└──────────────────────────────┘                └──────────────────────────────┘
```

- 眼镜保留规则、任务栈、记忆和工具执行，这些都必须在设备上即时、离线可用。
- 眼镜负担不起的语义路由和大模型推理，以 `ITaskRouter` / `IInferenceEngine` 的实现注入（`LinkTaskRouter`、`LinkInferenceEngine`），把请求通过链路交给手机；手机用自己配置的模型（Claude 或 OpenAI 兼容厂商）回答。核心的接口约定不变：`submit` 复制请求后立即返回，`poll` 不阻塞。
- 工具在眼镜上执行。请求里带着眼镜的工具目录（`InferenceRequest::tools`），手机端服务用的引擎按每个请求声明工具（`per_request_tools`），所以模型看到的就是眼镜的工具。Claude 的 thinking 回放句柄（`continuation`）原样往返，同一轮的多步工具调用由手机上同一个引擎续接。
- 手机不在时：路由退回“继续当前任务”（`fallback_route`）；推理返回明确的离线回复（“手机未连接，眼镜现在只能处理唤醒和手势”），不编造答案；规则事件照常处理。
- 手机和眼镜的任务、记忆不合并。手机对话里只镜像眼镜的输入和回复（`soc_event` / `soc_response`），方便查看。

## 2. 发现与连接

- 眼镜监听 TCP 端口（默认 47100），并用 mDNS/DNS-SD 广播 `_wanyi._tcp`，TXT 记录带 `id`（设备 id）和 `v`（协议版本）。Apple 平台用系统 `dns_sd.h`；Linux 用 avahi-compat-libdns_sd，找不到时编译为不可用，手机需手动填地址。
- 手机浏览 `_wanyi._tcp`，优先连接已配对过的设备 id，否则连第一个发现的设备；也可在设置里手填地址。
- iOS 需要 `NSLocalNetworkUsageDescription` 和 `NSBonjourServices`（`_wanyi._tcp`），首次连接会弹出“本地网络”权限。

## 3. 帧与握手

每帧是 4 字节大端长度加一段内容：握手阶段是 UTF-8 JSON（必须含 `type`），连接建立后是密文（见下）。单帧上限 256 KiB。

握手（每个连接都做，互相证明，并在同一轮往返里建立加密）：

1. 双方各发 `{"type":"hello","v":1,"role":"soc|phone","id":…,"name":…,"nonce":<16 字节随机数 hex>}`。
2. 手机已配对时发 `auth`：`mac = HMAC-SHA256(secret, "auth/phone|" + nonce_soc + "|" + nonce_phone)`，并附 `"noise"` 字段（Noise 握手消息 0，hex）。首次连接发 `pair`：`mac = HMAC(code, "pair/phone|…")`，`code` 是眼镜显示的 6 位配对码，同样附 `noise`。
3. 眼镜校验 `mac` 通过后回 `auth_ok` / `pair_ok`，附自己的证明 `HMAC(secret, "auth/soc|…")` 和 `"noise"`（Noise 握手消息 1）；手机校验后链路进入可用状态，此后所有应用帧加密。配对时双方各自计算 `secret = HMAC(code, "secret|" + nonce_soc + "|" + nonce_phone)`，密钥本身不在网络上传输。
4. 校验失败时眼镜回 `error`（`unpaired` / `bad_code` / `locked` / `noise`）并断开。配对码连续错 5 次会换码并锁定 30 秒；配对码一次有效，用过即更换（`--pair-code` 固定码仅用于测试）。

**加密**：握手消息里的 `noise` 字段是一次 `Noise_NNpsk0_25519_XChaCha20Poly1305_SHA256` 握手（`platform/link/link_noise.{hpp,cpp}`，密码学原语来自内置的 Monocypher 4.0.2，见 `platform/link/third_party/monocypher/`）。双方用同一个预共享密钥（配对时是配对码，之后是上面派生的 `secret`）互相证明，并各自生成临时 X25519 密钥做 `ee` 交换，得到两个方向各一把传输密钥。

- **前向保密**：临时密钥用完即销毁，事后拿到配对密钥也解不开录下的流量。
- **篡改/重放**：每个应用帧用发送方的传输密钥加密，nonce 是该方向的序号（单调递增）；线上帧是「密文 + 16 字节 tag」，长度取自 TCP 帧头，帧头作为关联数据。序号不符（重放）、tag 不符（篡改）都会被拒绝并断开连接。
- **配对码不再只是 6 位数字的弱认证**：密码学强度来自 psk0 里的配对码本身（配对那次），以及上次配对派生的 256 位 `secret`（之后）；配合序号防重放，被动监听者和重放攻击都被挡住。抓到一次配对过程的人仍可离线尝试 6 位码——这正是 `bad_code` 锁定 30 秒所要减缓的；要彻底消除，需要更长的配对码或带外确认（后续工作）。
- **实现说明**：这套 suite 用 24 字节 nonce 的 XChaCha20 和 SHA-256，不是标准 Noise 栈默认的 ChaChaPoly（96 位 nonce）和 BLAKE2b。两端都是本仓库的代码，所以能互通；要与标准 Noise 实现互通，只需换回 96 位 nonce 的 AEAD 和 BLAKE2b 摘要。

证明绑定双方 nonce 和角色，不能重放到别的连接，也不能反射回去。两端的密钥分别保存在 `IPairingStore` 中：眼镜和模拟器用 `FilePairingStore`（0600 权限、原子写入），iOS 存在 Application Support 下且排除备份。

连接建立后：每 3 秒无发送就发 `ping`，10 秒收不到任何帧判定对端失联；手机按 0.5 秒起、翻倍、最长 8 秒退避重连。眼镜端同一时刻只保留一个已认证的手机连接，新连接认证成功后替换旧连接（手机换网或重启时旧 socket 可能还没超时）。

## 4. 应用帧

| 方向 | 帧 | 含义 |
| --- | --- | --- |
| 眼镜 → 手机 | `route` / `infer`，`{id, request}` | 任务路由 / 推理请求（`TaskRouteRequest` / `InferenceRequest` 的 JSON） |
| 手机 → 眼镜 | `route_result` / `infer_result`，`{id, ok, decision \| error}` | 结果 |
| 眼镜 → 手机 | `cancel`，`{id}` | 核心放弃了这次请求（超时、取消） |
| 眼镜 → 手机 | `soc_event`、`soc_response`、`soc_status` | 眼镜听到的输入、显示的回复、电量与状态 |
| 眼镜 → 手机 | `soc_action`，`{kind, payload}` | 佩戴者在眼镜上确认过的动作：`pay`（收款码，手机唤起支付 App）、`open_link`（打开网址）。手机端尚未处理，见 [soc-prompts.md](soc-prompts.md) 7.3 |
| 眼镜 → 手机 | `infer` 里可选的 `device_context` | 眼镜知道的场景、运动、环境声；手机据此追加自己的传感器（[phone-context.md](phone-context.md)） |
| 眼镜 → 手机 | `infer` 里可选的 `image` | 视觉事件的一帧画面（`{type, width, height, data}`，448×448 JPEG q85，base64，最多 192 KiB base64）；手机放进有界内存 `LinkImageStore`，任务结束、取消或断链即丢弃，不落盘；只按眼镜的 `event.id` 查，不和手机自己的事件图片混用 |
| 手机 → 眼镜 | `infer_result` 的 `ok:false` + `error` | 失败原因随帧回来（例如“图片过大”“手机模型不可用：<引擎诊断>”），眼镜的 `LinkInferenceEngine::failure_detail()` 把它附在核心的稳定错误文本后 |
| 手机 → 眼镜 | `soc_input`，`{kind, text}` | 手机替眼镜输入文字或模拟传感器（`text` / `wake_word` / `gesture` / `threshold`） |

核心类型的编码（`link_codec`）是严格的：超出固定容量的文本、缺字段或未知枚举值都会被拒绝，不会截断或猜测，保证两端看到的是同一个请求。

## 5. 当前限制

- **加密**：链路已用 Noise_NNpsk0 加密（见第 3 节），应用帧的机密性、完整性、前向保密和防重放都成立。剩余的弱点：配对时仍靠 6 位配对码，抓到一次配对过程的人可以离线枚举（`bad_code` 锁定 30 秒只是减缓）；要根治需要更长的配对码或带外确认（例如眼镜屏幕与手机同时确认一串短验证码）。
- 文本之外只带**按需的单帧图像**（`infer` 的可选 `image`，每帧一张 448×448 JPEG，受 256 KiB 帧上限约束；`motion` 的两帧不随链路发，仍走本地/直连云端）。音频流和连续画面后续走 `IRealtimeSession`（见 [realtime-api.md](realtime-api.md)）。
- 帧只留在内存里的有界存储（每条任务一张，容量 4）；手机不持久化，`soc_event`/`soc_response` 镜像也不含图。
- 手机端服务只在 App 前台运行时可用（iOS 后台限制）。

## 6. 自检

逐条可复制的命令（含真机安装、FIFO 输入、重连检查）见 [testing.md](testing.md)。

主机测试（无网络依赖）：

```bash
cmake --build --preset dev && ctest --preset dev
```

- `link_tests`：SHA-256 / HMAC 标准向量、编解码往返与越界拒绝、错误配对码与重新配对、凭密钥重连、眼镜取消配对、过期密钥；完整的眼镜 `AgentCore` 经回环 TCP 由“手机”`LinkService` 完成路由、推理和工具往返，以及手机离开后的离线回复；链路带图（旧帧不变、超限拒绝、图片在手机引擎的 lookup 里、任务结束/取消后清空、超时发 `cancel`、失败原因透传）、`PhoneContextEngine` 保留 `continuation`、云端层同样经过 `PhoneContextEngine`。
- `apple_bridge_tests`：`AGTAgent` 开启链路后用配对码连接测试用眼镜端，替眼镜推理，并上报眼镜事件。

用本机模拟眼镜、与真机互联：

```bash
./build/wanyi_soc_sim --pair-code 135790        # 打印配对码，mDNS 广播
```

手机上打开 设置 → AI 眼镜 → 连接 AI 眼镜（地址留空即自动发现），输入配对码。模拟器里直接输入文字就是对眼镜说话，`/wake`、`/gesture`、`/threshold 42` 模拟传感器，`/status` 查看链路，`/unpair` 清除配对。

调试时也可以不用点界面，用启动参数让 App 自动连接并配对（UserDefaults 参数域）：

```bash
xcrun devicectl device process launch --terminate-existing --device <设备> com.wanyi.agent \
    -- -linkEnabled YES -linkHost "" -linkPairCode 135790
./build/wanyi_soc_sim --pair-code 135790 --say "你好眼镜" --say /wake --say "tool:眼镜工具测试"
```

`--say` 在手机连上后依次发出这些输入，眼镜屏幕的输出打印在模拟器终端里。
