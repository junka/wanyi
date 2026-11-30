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
-- wanyi_add_port_library(wanyi_agent): link=TRUE http=TRUE sqlite=TRUE
-- wanyi_agent (Android): http=ON sqlite=ON link=ON
```

## 依赖

| 依赖 | 来源 | 缺省时 |
| --- | --- | --- |
| libcurl | NDK 没有，需按目标 ABI 交叉编译后用 `CMAKE_PREFIX_PATH` 指过去 | `-DWANYI_WITH_HTTP=OFF`，退回离线 Stub 后端（`backendDescription` 会写明，不静默降级） |
| SQLite | NDK 有符号无头文件；把 amalgamation 放进来，`-DSQLITE3_AMALGAMATION=<path>/sqlite3.c`（自动加 `SQLITE_ENABLE_FTS5`） | `-DWANYI_WITH_SQLITE=OFF`，任务只留内存 |
| mDNS 发现 | 无 `dns_sd.h`，`LinkBrowser` 走文档化降级分支（只支持手填地址） | App 用 `NsdManager` 找到眼镜后填 `LinkConfig.host`，核心不改 |
| 线程 | `Threads::Threads`（bionic 内置 pthread） | — |

## 固件里的分层

```text
Kotlin (Compose)  ──连同一套 AgentDelegate 回调──►  AgentSession（状态、消息列表）
  │  JNI（只有基础类型）
JNI 门面（android/AgentBridge，未实现）          单核心线程 + 命令队列 + 主线程回调
  │  C++ 接口，AGTAgent.h 的公开 API
libwanyi_agent.so ─► wanyi_agent（android/CMakeLists.txt）
  ├─ agent_core + platform/linux 验证 adapter
  ├─ platform/claude, platform/openai（协议映射）
  ├─ platform/http（libcurl 传输 + CurlModelTaskRouter + 两个引擎）
  ├─ platform/link（眼镜链路：TCP、配对、通知过滤、跑步、导航）
  └─ platform/sqlite（+ 自带 sqlite3 amalgamation）
```

平台能力（相机、语音、Keychain 等价物、日历联系人、跑步、`NsdManager`）由 JNI 侧用 Android SDK 实现，对应 iOS 的 `AGTPhoneSensors` / `AGTPhoneLookup` / `Workout` / `Speech`。

## 主机验证

Android 用的源列表由主机 `ctest` 覆盖（不替代设备测试）：

```sh
cmake --preset strict -DAGENT_BUILD_PORT_LIBRARY=ON
cmake --build --preset strict
ctest --test-dir build-strict -R "port_wiring|http_router" --output-on-failure
```

- `port_wiring_tests`：这一份源列表编成一个库后，每层都能构造（核心、能力表、两个 curl 引擎、路由器、链路端点、SQLite store）。
- `http_router_tests`：`platform/http` 的传输和路由器对本地假服务器跑通，含失败退回。

## 还没做的

- JNI 门面和 Kotlin 侧的 `AgentSession`（照 `ios/App/AgentSession.swift` 的结构）。
- Gradle 工程与 AAR 打包；`c++_shared` 需要随 APK 打包。
- 设备上的集成测试：交叉编译、`.so` 加载、`NsdManager`、通知监听、后台定位/蓝牙。
