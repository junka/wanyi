# Android 移植

`android/` 把可移植的核心与主机 adapter 编成一个静态库 `wanyi_agent`，供 App 的 Kotlin/JNI 门面链接进 `libwanyi_agent.so`。Gradle 工程（`./gradlew`）能构建出 APK 并装到真机上；运行时行为还没在设备上验证过（见「还没做的」）。JNI 层照 [`ios/AgentBridge/AGTAgent.h`](../ios/AgentBridge/AGTAgent.h) 的公开 API 写，两边共用同一套接口和同一个核心线程模型。

## 环境

需要 JDK 17、Android SDK（`platform-tools`、`platforms;android-34`）和 NDK 27.0.12077973。AGP 8.5 只能跑在 Gradle 8.x 上，而 Gradle 8.x 不能运行在 JDK 25 上，所以 `JAVA_HOME` 要指向 JDK 17。

| | Linux | macOS（Intel / Apple Silicon） |
| --- | --- | --- |
| SDK | `$HOME/android-sdk` | `brew install --cask android-commandlinetools` → `/usr/local/share/android-commandlinetools`（或 Android Studio 的 `~/Library/Android/sdk`） |
| JDK 17 | `/usr/lib/jvm/java-17-openjdk-amd64` | Temurin 17 tar.gz 解到 `~/.jdks/`（Intel 上 Homebrew 没有 `openjdk@17` 的 bottle） |
| NDK 工具链目录 | `prebuilt/linux-x86_64` | `prebuilt/darwin-x86_64`（Apple Silicon 也是这个，通用二进制） |

```sh
sdkmanager "platform-tools" "platforms;android-34" "ndk;27.0.12077973"
export ANDROID_HOME=/usr/local/share/android-commandlinetools      # 按上表
export ANDROID_NDK_HOME=$ANDROID_HOME/ndk/27.0.12077973
export JAVA_HOME=$HOME/.jdks/jdk-17.0.21.1+2/Contents/Home         # macOS；Linux 用 /usr/lib/jvm/...
```

脚本和 CMake 按主机自动选 `include/linux` / `include/darwin` 与 NDK 的 `prebuilt/<host>`。

## 构建

```sh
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

`agent::android_app::AndroidAgent` 是 iOS `AGTAgent` 的 C++ 对应物：独占一个核心线程调用 `tick()`，公开方法可从任意线程调用，回调经 `Callbacks::dispatch` 投递。它**只依赖核心和可移植 adapter，不引用任何 JNI/Android 类型**，所以能在主机上完整测试。

## JNI 与 Java 边界（android/AgentBridge + app/src/main/java）

三层，职责分开：

```text
Kotlin: AgentSession（ViewModel，StateFlow）── ./gradlew assembleDebug 编译通过
  │
Java:  AgentEngine / NativeAgent / Configuration / SensorRules /
       PhoneNoticeDraft / PhoneSensorsProvider / PhoneLookupProvider
       ── javac 编译通过，-Xlint:all 无警告
  │  NativeAgent.nativeXxx(...)
C++:   android/AgentBridge/wanyi_agent_jni.cpp
       ── 主机（JDK 的 jni.h）与 NDK arm64（NDK 的 jni.h）均 -Werror 通过
  │
C++:   platform/android/android_agent.cpp（主机 ctest 覆盖）
```

**两份 jni.h**：App 实际按 NDK sysroot 里的 `jni.h` 编译，它和桌面 JDK 的不完全一样（例如 `AttachCurrentThread` 在 NDK 里收 `JNIEnv**`，在 JDK 里收 `void**`）。所以 `app/CMakeLists.txt` 默认不找 JDK，直接用 NDK 的；`check_jni.sh` 的主机编译用 JDK 的、arm64 编译用 NDK 的，两边都要过。

**签名由机器保证**：Java 侧的 `com_wanyi_agent_NativeAgent.h` 是 `javac -h` 生成的，原样提交；C++ 直接 include 它。两边签名不一致会**编译失败**，而不是运行时 `UnsatisfiedLinkError`。改 `NativeAgent.java` 后要重新生成：

```sh
javac -h android/AgentBridge -d /tmp/javac-out android/app/src/main/java/com/wanyi/agent/*.java
```

一个脚本会把这三步都跑一遍（编译 Java、比对头文件、编译 C++ 的主机版和 arm64 版并数符号）：

```sh
./android/scripts/check_jni.sh      # 需要 ANDROID_NDK_HOME，否则跳过 arm64
```

输出：

```
check_jni: header matches NativeAgent.java
check_jni: compiling for the host
check_jni: cross-compiling for arm64-v8a
check_jni: 29 JNI symbols exported for arm64-v8a
check_jni: OK
```

构建共享库（不需要 Gradle）：

```sh
cmake -S android/app -B build-android-app -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 \
  -DWANYI_WITH_SQLITE=ON -DSQLITE3_AMALGAMATION=/path/sqlite3.c
# jni.h 来自 NDK，不需要 JDK；要改用 JDK 的头文件才传 -DJAVA_INCLUDE_DIR=<jdk>/include
cmake --build build-android-app
# → libwanyi_agent.so（arm64-v8a，29 个 JNI 符号，仅依赖 libc/libm/libdl）
```

## 已验证 / 未验证

| 部分 | 状态 |
| --- | --- |
| `platform/android`（C++ 门面） | ✅ 主机 ctest 全链路 + arm64 交叉编译 |
| JNI ↔ Java 签名 | ✅ javac 生成头 + `check_jni.sh` 自动比对 |
| `AgentEngine` 等 Java 类 | ✅ `javac -Xlint:all` 无警告 |
| `libwanyi_agent.so` | ✅ arm64 交叉编译，29 个符号，仅依赖 libc/libm/libdl |
| `NotificationSource.kt`（通知监听） | ✅ 用独立 kotlinc 2.0.20 编译通过，无警告 |
| `AgentSession.kt`（ViewModel） | ✅ 同上（AndroidX 以最小 stub 替代） |
| Compose UI（`MainActivity`、`ui/` 四个界面） | ✅ 前端类型检查通过（真实 Compose 1.7 jar） |
| `Composer`（字节规则） | ✅ 单元测试真实运行（`ComposerCheck`） |
| **Compose 代码生成 / APK** | ✅ `./gradlew assembleDebug` 通过（Linux 与 macOS Intel），产出 14 MB APK（arm64 + x86_64） |
| 真机 / 模拟器运行 | ❌ 未运行（见下） |

整套 Gradle 构建（环境见上；Gradle 由 wrapper 固定为 8.9，带 SHA-256 校验）：

```sh
cd android
echo "sdk.dir=$ANDROID_HOME" > local.properties   # 不提交；cmake 不写时 AGP 从 PATH 找
./gradlew assembleDebug
# → app/build/outputs/apk/debug/app-debug.apk
```

wrapper 若下载不动 Gradle（分发站点重定向到 github.com，本机 TLS 不可信），可以先经 GitHub 代理把 zip 取下来，放进 `~/.gradle/wrapper/dists/gradle-8.9-bin/<hash>/`，或把 `gradle/wrapper/gradle-wrapper.properties` 的 `distributionUrl` 临时指向本地文件：

```sh
curl -L -o gradle.zip https://gh-proxy.org/https://github.com/gradle/gradle-distributions/releases/download/v8.9.0/gradle-8.9-bin.zip
```

## 在真机上运行

1. 手机：设置 → 关于手机 → 连点「版本号」7 次打开开发者选项；开发者选项里打开「USB 调试」（小米/OPPO/vivo 等还要打开「USB 安装」「USB 调试（安全设置）」）。
2. USB 连上电脑，USB 模式选「文件传输」，手机弹出「允许 USB 调试吗？」时勾选「始终允许」并确定。
3. 确认连上（状态必须是 `device`，`unauthorized` 说明手机上还没点允许）：

   ```sh
   adb devices -l
   ```

4. 构建、安装、启动：

   ```sh
   cd android
   ./gradlew installDebug
   adb shell am start -n com.wanyi.agent/.MainActivity
   ```

5. 看日志（`.so` 加载失败会是 `UnsatisfiedLinkError`，崩溃在 `AndroidRuntime`）：

   ```sh
   adb logcat -v color --pid=$(adb shell pidof com.wanyi.agent)
   adb logcat -b crash          # 只看崩溃
   ```

无线调试（Android 11+）：开发者选项 →「无线调试」→「使用配对码配对设备」，然后 `adb pair <ip>:<配对端口>`、`adb connect <ip>:<连接端口>`，之后同上。

三个更快的检查脚本各自独立，不需要 Gradle：

```sh
ANDROID_NDK_HOME=$HOME/android-sdk/ndk/27.0.12077973 ./android/scripts/check_jni.sh
ANDROID_SDK_ROOT=$HOME/android-sdk ./android/scripts/check_kotlin.sh
ANDROID_SDK_ROOT=$HOME/android-sdk ./android/scripts/check_ui.sh
```

`check_ui.sh` 从 Google Maven 取真实的 Compose/lifecycle/activity AAR（根目录返回 404，但 artifact URL 正常），解开 `classes.jar` 后用 kotlinc 做**前端类型检查**。它能抓出 UI 代码里的真实错误（未解析的 API、参数类型、重载歧义）；跑不了代码生成，因为 `@Composable` 需要 Compose 编译器插件，而插件只在非 embeddable 的 kotlinc 里能加载。

`check_kotlin.sh` 从 Maven Central 拉一个独立的 Kotlin 编译器（约 60 MB，缓存在 `$KT_CACHE`），只检查不依赖 Compose 的两个 Kotlin 文件。这不是 `assembleDebug` 的替代，但能在没有 Gradle 的环境里抓出真实的 Kotlin 类型错误——它在开发过程中确实抓到了三个：`ChatMessage` 的位置参数与默认 `id` 冲突、`List<Pair>` 与 `List<String[]>` 不匹配、以及一处把 `arguments`（Kotlin 软关键字）用作变量名。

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
| 通知转发 | `NotificationListenerService` | `post_notice(draft, key)` / `remove_notice(key)`（见下） |

**通知转发和 iOS 不同**：iOS 靠眼镜当 ANCS 配件直接收通知；Android 有通知监听权限，手机 App 自己就能读通知，经 Wi-Fi 链路发给眼镜语义更可控。这条路已经打通：

- 发送：`AndroidAgent::post_notice(draft, key)` 从 Android 报告的通知构造 `notice` 帧（`notify_filter.cpp` 的 `notice_frame`/`read_notice`）；`remove_notice(key)` 发撤回；
- 映射在 C++ 里（`platform/link/phone_notice.{hpp,cpp}`）：Android 的 `call`/`msg`/`email`/`event` 等类别 → ANCS 类别（微信/QQ 语音视频通话按 ANCS 同一规则判为来电）；字段按 UTF-8 边界截断，超长正文仍显示；`silent`/`high_importance` → ANCS flags；缺包名整条拒绝；
- uid 稳定：同一 key（Android 的包名+id+tag）始终得到同一 uid（`NoticeUidAllocator`，有界表），所以撤回能停掉正确的来电；
- 眼镜侧 `NotifyCenter::on_phone_notice` 复用同一套 `NotifyFilter`，显示/振动/来电提醒与 ANCS 完全一致，无需蓝牙；
- 主机测试：`link_tests` 覆盖映射与 uid 稳定性，`android_facade_tests` 覆盖 `post_notice` → 链路 → 眼镜解析 → `remove_notice` 撤回，`glasses_sim_tests::test_phone_pushed_notices` 覆盖显示、来电、撤回、静音。

JNI 侧只需在 `NotificationListenerService` 的回调里把 `StatusBarNotification` 填进 `PhoneNoticeDraft`（`packageName`、`notification.category`、`extras` 的 title/text、`silent`/`high_importance`）并调用上述方法。详见 [../docs/phone-notify.md](../docs/phone-notify.md)。

## 固件里的分层

```text
Kotlin (Compose)  ──同一套回调──►  AgentSession（状态、消息列表）
  │  JNI（只有基础类型）
JNI 门面（android/AgentBridge）              dispatch → 主线程 looper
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

APK 能构建、能安装，但下面这些还没在设备或模拟器上跑过：

- **运行时验证**：`.so` 加载、JNI 调用、Compose 渲染、通知监听授权流程、`NsdManager` 发现、后台定位/蓝牙。
- **平台能力实现**：`PhoneSensorsProvider` / `PhoneLookupProvider`（定位、日历、联系人）还只是接口，没有 Android 实现；图片编码（`ImageEncoding.encode`）是占位，返回 null。
- **语音**：`SpeechRecognizer` 输入、`TextToSpeech` 朗读、唤醒词都未接入。
- **API Key 存储**：目前明文在 `SharedPreferences`，发布前必须换成 `EncryptedSharedPreferences`。
- **libcurl 与 SQLite**：APK 目前用离线 Stub 后端、任务只留内存。要启用需交叉编译 libcurl 并 vendor SQLite amalgamation，见上面的「依赖」。
- **发布签名**：只有 debug 构建，没有 release 签名配置与混淆规则。
