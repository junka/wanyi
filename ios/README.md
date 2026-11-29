# iOS 客户端

SwiftUI 聊天客户端，通过 Objective-C++ 桥接层驱动 `AgentCore`。核心与可移植 adapter 直接从上级目录源码编译，与 Linux 测试使用同一份代码。

## 结构

```text
SwiftUI (App/)                 ChatView / TasksView / SettingsView，AgentSession 持有状态
  │  只传 Foundation 类型
AGTAgent (AgentBridge/)        Objective-C++ 门面；独占一个核心线程调用 tick()
  ├─ LockedEventQueue          任意线程入队，核心线程出队
  ├─ IOSToolExecutor           current_time / device_info / copy_to_clipboard(需确认) / echo
  ├─ SqliteAgentStore          Application Support/agent.db（不进 iCloud 备份）
  └─ AppleClaudeInferenceEngine  NSURLSession 传输 + claude_messages 请求/响应映射
AgentCore (../src, ../include)
```

- 线程：`AGTAgent` 的公开方法可在任意线程调用，内部投递到核心线程；delegate 回调都在主队列。核心空闲时阻塞等待，有请求在途时最多 10 ms 唤醒一次，Claude 响应到达会立即唤醒。
- 后端：设置里填写 API Key 使用 Claude（Key 只存钥匙串，`ThisDeviceOnly`）；留空则用离线 Stub，可输入 `tool:文字` 测试工具调用。
- 消息上限：核心 `Text` 是固定 191 字节 UTF-8，输入框显示字节计数，超限不能发送。
- 任务路由是隐式的：配置 API Key 后，每条消息先由 `AppleClaudeTaskRouter`（`platform/apple/`，默认 `claude-haiku-5-5`，低 effort + JSON schema 结构化输出，映射代码在 `platform/claude/claude_router.*`）判断继续当前任务、恢复暂停任务、新建任务或反问澄清；首条消息和纠正提示在本地决定，请求失败时退回“继续当前任务”，不会让这一轮失败。对话里用“新任务 / 回到任务”提示切换，长按可纠正下一条消息的归属；任务列表只读，只保留删除。离线 Stub 模式仍用 `platform/linux` 的规则路由（始终继续当前任务）。token 计数和压缩仍是验证实现（字节/4 估算、抽取式压缩）。供应商实时音视频（`IRealtimeSession`）尚未接入，见下方“语音”。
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

构建号默认取 UTC 时间戳（保证递增），版本号来自 `project(VERSION)`。App 只通过 HTTPS 调用 API，已声明 `ITSAppUsesNonExemptEncryption=false`；隐私清单在 `Resources/PrivacyInfo.xcprivacy`。

## 测试

桥接层（`AGTAgent` 全链路 + NSURLSession 引擎对本地 HTTP 服务）在 macOS 主机上随根目录 ctest 运行：

```sh
cmake --preset dev && cmake --build --preset dev && ctest --preset dev -R apple_bridge
```
