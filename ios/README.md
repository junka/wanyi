# iOS 客户端

SwiftUI 聊天客户端，通过 Objective-C++ 桥接层驱动 `AgentCore`。核心与可移植 adapter 直接从上级目录源码编译，与 Linux 测试使用同一份代码。

## 结构

```text
SwiftUI (App/)                 ChatView / TasksView / SettingsView，AgentSession 持有状态
  │  只传 Foundation 类型
AGTAgent (AgentBridge/)        Objective-C++ 门面；独占一个核心线程调用 tick()
  ├─ LockedEventQueue          任意线程入队，核心线程出队
  ├─ IOSToolExecutor           current_time / phone_lookup(只读：日程、提醒、联系人、设备) / phone_sensors / copy_to_clipboard(需确认) / echo
  ├─ SqliteAgentStore          Application Support/agent.db（不进 iCloud 备份）
  ├─ AppleClaudeInferenceEngine / AppleOpenAIInferenceEngine  NSURLSession 传输 + 两种协议映射
  ├─ AppleModelTaskRouter      同一厂商的小模型做隐式任务路由
  └─ LinkEndpoint + LinkService  与 AI 眼镜配对，替眼镜完成路由和推理（../platform/link）
AgentCore (../src, ../include)
```

- 线程：`AGTAgent` 的公开方法可在任意线程调用，内部投递到核心线程；delegate 回调都在主队列。核心空闲时阻塞等待，有请求在途时最多 10 ms 唤醒一次，Claude 响应到达会立即唤醒。
- 后端：设置 → 模型 里选厂商并填 API Key：Claude（Anthropic Messages API），或 OpenAI、DeepSeek、通义千问、Kimi、智谱 GLM 和自定义 OpenAI 兼容服务（Chat Completions，`platform/openai/`）。每个厂商各存一份 Key（钥匙串，`ThisDeviceOnly`），模型、路由模型、API 地址可改；预设里的模型名只是起点，以厂商控制台为准。“自定义”可以不填 Key，用于局域网内的 Ollama / vLLM（ATS 只对本地网络放开 HTTP）。OpenAI 兼容厂商的识图需在设置里打开“模型支持图片”。没有可用模型时用离线 Stub，可输入 `tool:文字` 测试工具调用。
- 消息上限：核心 `Text` 是固定 191 字节 UTF-8，输入框显示字节计数，超限不能发送。
- 任务路由是隐式的：配置模型后，每条消息先由 `AppleModelTaskRouter`（`platform/apple/`；Claude 默认 `claude-haiku-5-5`，低 effort + JSON schema 结构化输出；OpenAI 兼容厂商用 JSON 模式；映射代码在 `platform/claude/claude_router.*` 与 `platform/openai/`）判断继续当前任务、恢复暂停任务、新建任务或反问澄清；首条消息和纠正提示在本地决定，请求失败时退回“继续当前任务”，不会让这一轮失败。对话里用“新任务 / 回到任务”提示切换，长按可纠正下一条消息的归属；任务列表只读，只保留删除。离线 Stub 模式仍用 `platform/linux` 的规则路由（始终继续当前任务）。token 计数和压缩仍是验证实现（字节/4 估算、抽取式压缩）。供应商实时音视频（`IRealtimeSession`）尚未接入，见下方“语音”。
- AI 眼镜：设置 → AI 眼镜。开启后在局域网内用 mDNS 自动寻找眼镜（也可手填地址），首次输入眼镜显示的 6 位配对码，之后凭保存的密钥自动认证、断线自动重连。手机用当前配置的模型替眼镜做任务路由和推理，对话里以“眼镜听到 / 眼镜显示”镜像眼镜的输入和回复；➕ 里的“发给眼镜”把文字交给眼镜自己的 Agent。协议、安全边界和自检步骤见 [../docs/soc-link.md](../docs/soc-link.md)。
- 跑步：设置 → AI 眼镜 → 跑步（`App/Workout.swift`）。手机负责记录：Core Location 算距离和配速（当前配速按最近 30 秒计算，熄屏后靠后台定位继续记录）；心率优先取蓝牙心率设备（标准心率服务 0x180D，心率带或打开了心率广播的手表），没有时读取 Apple Watch 写入 HealthKit 的心率。每 5 秒把一条 `workout` 消息发给眼镜，眼镜显示跑步屏。对眼镜说“开始跑步”等命令时，眼镜发来 `soc_action`（`workout`），手机照此开始、暂停、继续或结束。结束后可以把这次跑步保存到“健康”（跑步体能训练，含距离和心率带的心率）。最大心率和“导航时的背景”（调暗的地图、转向提示或只看数据）也在这里设置。HealthKit 需要 entitlement（`Resources/WanyiAgent.entitlements`），自动签名时会给 App ID 加上 HealthKit 能力。
- 传感器：设置 → 传感器。唤醒词（前台本机语音识别）、摇一摇手势和阈值读数由桥接层的 `IOSSensorRules` 在本地回应，不调用模型；回复文本和阈值可配置，运行中通过 `updateSensorRules:` 生效。
- 图片：➕ 里可选本机照片（PhotosPicker，无需相册权限）或拍照，每条最多 4 张，缩放到长边 1568 px 后以 JPEG 发送。核心事件只有固定文本，图片由桥接层按事件 ID 暂存在内存，`AppleClaudeInferenceEngine` 组请求时作为 image 块附在本轮用户消息前（工具步骤也会带上）；任务记忆只记录文本里的 `[图片]` 标记，之后的轮次看不到图片本身。离线 Stub 看不到图片。
- 语音：输入框左侧切换到语音模式后“按住 说话”，上滑取消，松开发送（最长 60 秒）。录音保存为 AAC 文件并在对话里显示为可播放的语音条；录音同时做语音识别，Agent 收到的是 `[语音] 转写文本`（Claude API 不接收音频），转写显示在语音条下方。识别优先在本机进行，系统未开启“听写”时改用 Apple 服务器识别并提示（唤醒词例外，只用本机识别）。右上角电话按钮进入通话：本机识别 + 1.2 秒静音断句发送给 Agent，回复用系统 TTS 朗读，开启回声消除，说话可打断朗读，工具确认可说“允许/拒绝”。它复用普通文本后端，不是端到端的实时语音模型；单句仍受 191 字节上限约束（超出截断）。仅前台可用。

## 构建

需要 Xcode 15+、CMake 3.21+，部署目标 iOS 17。

```sh
cd ios
cmake --preset ios-sim && cmake --build --preset ios-sim   # 模拟器（不签名）
open ../build-ios-sim/WanyiAgent.xcodeproj
```

真机：`cmake --preset ios -DAGENT_DEVELOPMENT_TEAM=<团队ID> -DAGENT_BUNDLE_ID=<你的 bundle id>`，然后打开 `../build-ios/WanyiAgent.xcodeproj` 选择设备运行。模拟器和真机使用两个独立的构建目录，因为 CMake 会把配置时所用 SDK 的 Swift 运行库路径写死在工程里，同一个工程无法同时链接两种平台。

## TestFlight

前提：Apple Developer Program 会员；已在 App Store Connect 用自己的 Bundle ID 建好 App 记录；已在 Xcode 登录账号，或准备好 App Store Connect API Key。另外 Xcode 26 的 `actool` 需要装有 iOS 模拟器运行时才能编译图标（`xcodebuild -downloadPlatform iOS`）。

```sh
TEAM_ID=ABCDE12345 BUNDLE_ID=com.you.agent UPLOAD=0 ios/scripts/testflight.sh   # 只导出 ipa，验证签名
TEAM_ID=ABCDE12345 BUNDLE_ID=com.you.agent ios/scripts/testflight.sh            # 归档并上传
# 使用 API Key：再加上 ASC_KEY_ID=… ASC_ISSUER_ID=… ASC_KEY_PATH=~/.appstoreconnect/AuthKey_XXX.p8
```

构建号默认取 UTC 时间戳（保证递增），版本号来自 `project(VERSION)`。App 调用云端模型 API 只走 HTTPS（局域网本地模型服务除外）；眼镜链路在 HMAC 认证之外用 Noise_NNpsk0（X25519 + XChaCha20-Poly1305，Monocypher）加密，因此 Info.plist 声明 `ITSAppUsesNonExemptEncryption=true`，上架时按加密出口合规流程处理；隐私清单在 `Resources/PrivacyInfo.xcprivacy`。

## 测试

真机构建、安装、带参数启动和眼镜互联自检的命令见 [../docs/testing.md](../docs/testing.md)。

桥接层（`AGTAgent` 全链路 + NSURLSession 引擎对本地 HTTP 服务）在 macOS 主机上随根目录 ctest 运行：

```sh
cmake --preset dev && cmake --build --preset dev && ctest --preset dev -R apple_bridge
```
