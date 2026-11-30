# Android 移植

`android/` 把可移植的核心与主机 adapter 编成一个静态库 `wanyi_agent`，供 App 的 Kotlin/JNI 门面链接进 `libwanyi_agent.so`。**只有构建接线**：没有 JNI 门面、Gradle 工程或设备测试。JNI 层照 [`ios/AgentBridge/AGTAgent.h`](../ios/AgentBridge/AGTAgent.h) 的公开 API 写，两边共用同一套接口和同一个核心线程模型。

## 构建

```sh
export ANDROID_NDK_HOME=$HOME/Android/Sdk/ndk/27.0.12077973
cmake --preset android            # 在 android/ 目录，或 -S android -B build-android
cmake --build --preset android
```

也可以直接用 NDK 工具链：

```sh
cmake -S android -B build-android \
  -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 \
  -DCMAKE_PREFIX_PATH=/path/to/curl-android
```

配置完成会打印实际包含的能力，避免悄悄少编一层：

```
-- wanyi_add_port_library(wanyi_agent): link=TRUE http=TRUE sqlite=TRUE android=TRUE
-- wanyi_agent (Android): http=ON sqlite=ON link=ON
```

## 门面层（platform/android）

`agent::android_app::AndroidAgent` 是 iOS `AGTAgent` 的 C++ 对应物：独占一个核心线程调用 `tick()`，公开方法可从任意线程调用，回调经 `Callbacks::dispatch` 投递（JNI 层用它把回调 post 到主线程 looper）。它**只依赖核心和可移植 adapter，不引用任何 JNI/Android 类型**，所以能在主机上完整测试。

它负责和 iOS 相同的逻辑：输入校验（字节上限、JPEG/PNG 识别、图片数量）、事件入队、图片按事件 ID 暂存给引擎、审批请求、传感器规则、任务列表/删除、眼镜链路（配对、`soc_input`/`soc_action`/`notify_stats`/`soc_status`、通知规则、跑步帧）。

留**给 JNI 层**的是纯平台部分，对应 iOS 的 `AGTPhoneSensors`/`AGTPhoneLookup`/`Workout`/`Speech`：

| 能力 | JNI 侧实现 | 注入方式 |
| --- | --- | --- |
| 地点、POI、活动、气压、电量 | FusedLocation + Geocoder + Activity Recognition | `set_phone_sensors(IPhoneSensors*)` |
| 日程、提醒、联系人、设备 | CalendarContract / ContactsContract | `set_phone_lookup(IPhoneLookup*)` |
| 相机、相册、JPEG 编码 | CameraX / Photo Picker | 编码后作为 base64 `ImageInput` 传入 |
| 剪贴板 | `ClipboardManager` | 看到 `copy_to_clipboard` 工具成功后复制 |
| 语音识别、TTS | SpeechRecognizer / TextToSpeech | 转写文本走 `send(...)` |
| mDNS 发现 | `NsdManager` | 结果交给 `set_glasses_target(host, port)` |
| 通知转发 | `NotificationListenerService` | `send_notice(...)`（见下） |

**通知转发和 iOS 不同**：iOS 靠眼镜当 ANCS 配件直接收通知；Android 有通知监听权限，手机 App 自己就能读通知，经 Wi-Fi 链路发给眼镜语义更可控。这条路已经打通：

- 发送：`AndroidAgent::send_notice(link::PhoneNotice, link::AncsEvent)` → `notice` 帧（`notify_filter.cpp` 的 `notice_frame`/`read_notice`）；
- 眼镜侧 `NotifyCenter::on_phone_notice` 复用同一套 `NotifyFilter`，显示/振动/来电提醒与 ANCS 完全一致，无需蓝牙；
- `glasses_sim_tests::test_phone_pushed_notices` 覆盖了显示、来电、按 uid 撤回、按规则静音。

JNI 侧只需在 `NotificationListenerService` 的回调里把 `StatusBarNotification` 映射成 `PhoneNotice`（`sbn.packageName` → `app`、`notification.category` → ANCS 类别、`extras` 的 title/text → 标题正文）并调用 `send_notice`。详见 [../docs/phone-notify.md](../docs/phone-notify.md)。

## 固件里的分层

```text
Kotlin (Compose)  ──同一套回调──►  AgentSession（状态、消息列表）
  │  JNI（只有基础类型）
JNI 门面（android/AgentBridge，未实现）      dispatch → 主线程 looper
  │  C++ 接口
AndroidAgent（platform/android，已实现并测试）
  └─ wanyi_agent（android/CMakeLists.txt）
       ├─ agent_core + platform/linux 验证 adapter
       ├─ platform/claude, platform/openai（协议映射）
       ├─ platform/http（libcurl 传输 + CurlModelTaskRouter + 两个引擎）
       ├─ platform/link（眼镜链路：TCP、配对、通知过滤、跑步、导航）
       └─ platform/sqlite（+ 自带 sqlite3 amalgamation）
```

## 依赖

| 依赖 | 来源 | 缺省时 |
| --- | --- | --- |
| libcurl | NDK 没有，需按目标 ABI 交叉编译后用 `CMAKE_PREFIX_PATH` 指过去 | `-DWANYI_WITH_HTTP=OFF`，退回离线 Stub 后端（`backendDescription` 会写明，不静默降级） |
| SQLite | NDK 有符号无头文件；把 amalgamation 放进来，`-DSQLITE3_AMALGAMATION=<path>/sqlite3.c`（自动加 `SQLITE_ENABLE_FTS5`） | `-DWANYI_WITH_SQLITE=OFF`，任务只留内存 |
| mDNS 发现 | 无 `dns_sd.h`，`LinkBrowser` 走文档化降级分支（只支持手填地址） | App 用 `NsdManager` 找到眼镜后填 `LinkConfig.host`，核心不改 |
| 线程 | `Threads::Threads`（bionic 内置 pthread） | — |

## 主机验证

Android 用的源列表和门面由主机 `ctest` 覆盖（不替代设备测试）：

```sh
cmake --preset strict -DAGENT_BUILD_PORT_LIBRARY=ON
cmake --build --preset strict
ctest --test-dir build-strict -R "port_wiring|http_router|android_facade" --output-on-failure
```

- `port_wiring_tests`：这一份源列表编成一个库后，每层都能构造（核心、能力表、两个 curl 引擎、路由器、链路端点、SQLite store）。
- `http_router_tests`：`platform/http` 的传输和路由器对本地假服务器跑通，含失败退回。
- `android_facade_tests`：`AndroidAgent` 用离线 Stub 跑完整对话（工具往返、传感器规则、任务切换与删除、输入/图片校验），并以手机身份和一个真实 `LinkEndpoint` 眼镜配对，验证 `soc_input` 下发、`soc_action` 回调，以及 `notice` 通知帧到达眼镜。

## 还没做的

- **JNI 门面和 Kotlin 侧的 `AgentSession`**：C++ 门面（`platform/android`）已完成并有主机测试；JNI 只是把 `Callbacks` 转成 Java 回调、把 `String`/`byte[]` 转成参数、`dispatch` 里 post 到主线程。
- **`NotificationListenerService` 本身**：协议和眼镜侧已经完成（`send_notice` + `NotifyCenter::on_phone_notice`），但读取 `StatusBarNotification` 并映射成 `PhoneNotice` 的 Android 服务还没写。
- Gradle 工程与 AAR 打包；`c++_shared` 需要随 APK 打包。
- 设备上的集成测试：交叉编译、`.so` 加载、`NsdManager`、通知监听、后台定位/蓝牙。
