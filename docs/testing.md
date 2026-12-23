# 测试命令手册

开发中实际用到的测试命令，按“主机测试 → 真机构建安装 → 眼镜链路互联自检”的顺序排列。所有命令都在仓库根目录执行。

## 1. 主机测试

三套预设，提交前都应通过：

```bash
# dev：Debug + ASan/UBSan，全部 adapter
cmake --preset dev && cmake --build --preset dev && ctest --test-dir build --output-on-failure

# strict：Release + -Werror（每次提交的门槛）
cmake --preset strict && cmake --build --preset strict && ctest --test-dir build-strict --output-on-failure

# core-only：不依赖 libcurl / SQLite 的最小构建
cmake --preset core-only && cmake --build --preset core-only && ctest --test-dir build-core --output-on-failure

# port：额外把 Android/iOS 共用的 port 源列表编成一个库并检查能力齐备
cmake --preset strict -DAGENT_BUILD_PORT_LIBRARY=ON && cmake --build --preset strict && ctest --test-dir build-strict -R "port_wiring|http_router" --output-on-failure
```

单独跑某个测试：

```bash
ctest --test-dir build -R link_tests --output-on-failure   # 眼镜链路
ctest --test-dir build -R openai_chat --output-on-failure  # OpenAI 兼容映射
ctest --test-dir build -R apple_bridge --output-on-failure # iOS 桥接层（仅 macOS）
./build/link_tests                                         # 也可以直接运行可执行文件
```

| 测试 | 覆盖内容 |
| --- | --- |
| `agent_core_tests` | 核心状态机、任务栈、记忆、工具循环（Linux 确定性适配器端到端） |
| `agent_core_unit_tests` | 核心单元测试：每个后端的失败注入、任务栈回滚、工具目录/审批/取消、自动重试与 `IRetryAdvisor`、`delegate_agent` 子 agent、跨会话用户事实、`SessionPolicy` 隐式会话、`IMemoryCurator` 空闲整理 |
| `sqlite_store_tests` | SQLite 持久化（fork 持久性用例偶发失败，与改动无关，可用 `-E sqlite_store_tests` 排除后单独重跑确认） |
| `claude_adapter_tests` | Claude 请求/响应映射、curl 引擎对本地 HTTP |
| `openai_chat_tests` | OpenAI 兼容请求体、图片、工具步骤、响应解析、JSON 模式路由 |
| `link_tests` | SHA-256/HMAC 向量、编解码、配对/重连/取消配对、眼镜核心经回环 TCP 完成路由+推理+工具往返、离线回复、`phone_maps` 会话（区域选 SDK 与回退、备选/选路/超时、自适应 `nav_fix` 节奏、map-match 进度、偏离重新规划、到达；坐标基准转换按 GCJ-02/WGS-84 真实走过，含“推给眼镜的 fix 落在路线上”的回归） |
| `http_router_tests` | `platform/http` 共享传输（端点/头部、本地假服务器往返、取消与容量上限）和 `CurlModelTaskRouter`（Claude 与 OpenAI 两种格式、失败退回继续当前任务） |
| `port_wiring_tests` | port 源列表（`cmake/port_library.cmake`）编成一个库后全部能力齐备：核心、协议映射、链路、libcurl 引擎与路由、SQLite 存储；需 `-DAGENT_BUILD_PORT_LIBRARY=ON` |
| `android_facade_tests` | `AndroidAgent` 全链路（离线 Stub）：工具往返、传感器规则、任务切换与删除、输入/图片校验，以及与真实 `LinkEndpoint` 眼镜的配对和 `soc_input`/`soc_action` 往返；需 `-DAGENT_BUILD_PORT_LIBRARY=ON` 且有 libcurl |
| `device_sim_tests` | 设备侧极简仿真（[device-sim.md](device-sim.md)）：IPC 帧流重组/CRC 重同步、`FdEndpoint` 双向传输、唤醒词跨 MCU→SoC→HUD 往返、跌倒 MCU 即时回答、SoC 冷启动/休眠/恢复、MCU 周期任务调度与唤醒延迟、SoC 经真实加密回环链路到 `PhoneDevice` 的 route/infer 往返、链路断开丢帧 |
| `glasses_sim_tests` | 眼镜模拟器：视觉策略与路径契约（本地/云端/手机带图门控同一张表，手机路径签出 448×448 JPEG 且不超链路预算，委托请求带图片元数据）、ST YOLOX-nano 解码（合成张量）、STM32N6 配置（NN 通路、功耗）、COCO 80 类解码与危险判定、CTC 解码、真实模型与 PP-OCRv4（有 ONNX Runtime 和模型文件时；`GLASSES_TEST_IMAGE` / `GLASSES_TEST_SIGN` 指定照片时检查人数和文字）、相机分路帧率（MCU 1 fps 常开、SoC 10 fps 仅清醒时、同一帧缓冲）、JPEG 编码（ffmpeg 解码校验）、视频文件输入、查看器 HTTP/SSE/MJPEG、核间帧与 CRC、场景解析、静默功耗、人→SoC→手机、唤醒词本地回答与休眠恢复、升级顺序（手机/云端/离线）、危险与跌倒的 MCU 即时反馈、启动期间画面变化、同种子回放一致、导航（矢量线路图的 map-match、选路页、`nav_guide` 转向卡、以及整条 `phone_maps` 流程：手机会话规划→备选→选路→完整地图卡渲染）、应用插件加载（`test_plugin_loader`：dlopen 一个 `.so`、读描述符、注册并运行 `SocApp`）、渲染器接口（`test_rasterizer_interface`：换入一个假的 `IRasterizer` 并确认它被用来画屏）、射箭小游戏（`test_archery_game`：语音开始→头部控制→静止瞄准自动射击→命中→结束；`test_archery_owns_voice`：运行中独占语音，不落到“需要手机或网络”）、环境光（`test_ambient_light`：亮帧读亮、暗帧读暗）、image 的透明通道（`test_hud_components` 里：alpha 为 0 的像素不写屏，缺 alpha 或尺寸不对时按不透明）、应用宿主（`test_card_frame`：卡片有界编解码往返与拒卡；`test_soc_state`：4 KiB 状态的读写与越界；`test_app_host_lifecycle`：失焦冻结不发 tick、回来 `shown`、恢复后第一个 tick 落在恢复时刻（不补发）；`test_app_host_capacity`：LRU 淘汰与 `restored`；`test_app_host_pressure`：先淘汰最大后台、前台不动；`test_app_host_camera_on_focus`：相机按焦点授权；`test_app_host_keep_awake`：前台应用的 keep_awake 才算数、失焦后 SoC 照常休眠；`test_archery_hosted`：射箭游戏走完整宿主生命周期（冻结、`shown`、`away_ms` 重新锚定计时）；`test_archery_launch_by_voice`：只有启动词能把冻结的游戏拉回来，`你好` 不行；`test_process_app` 是一个只链接 `glasses_app_client` 的独立程序，`test_shared_ring`：`memfd` 环的字节契约（新环无帧、读过不重读、取最新、超槽拒绝）；`test_app_process_roundtrip`：真的 `fork/exec` + 握手 + 声明驱动的 `wants()` + 卡片跨进程上屏；`test_app_process_camera_ring`：相机帧由 `SocNode` 写进环、经 `memfd` 过界；`test_app_process_state`：淘汰真的结束进程、状态跨进程原样保存并在冷启动后接着用；`test_app_process_crash`：回调死循环被 `SIGKILL`、pid 已回收、计为崩溃、眼镜继续运行；`test_app_process_restart`：崩溃后按退避重新拉起） |
| `apple_bridge_tests` | `AGTAgent` 全链路、NSURLSession 引擎、DeepSeek 兼容接口、眼镜链路配对与代推理 |
| `claude_e2e` | 真实 Claude API，默认跳过；`AGENT_E2E=1 ANTHROPIC_API_KEY=… ctest --test-dir build -L e2e` |

## 2. iOS 真机构建与安装

先设置自己的账号信息（不要把这些值和密钥文件提交进仓库）：

```bash
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
TEAM_ID=<开发团队 ID>
ASC_KEY_ID=<App Store Connect API Key ID>
ASC_ISSUER_ID=<Issuer ID>
ASC_KEY_PATH=~/.appstoreconnect/private_keys/AuthKey_${ASC_KEY_ID}.p8
DEVICE_UDID=<xcodebuild 用的设备 UDID>      # xcrun xctrace list devices
DEVICE_ID=<devicectl 用的设备 Identifier>   # xcrun devicectl list devices
BUNDLE_ID=com.wanyi.agent
```

```bash
# 新增/删除源文件后重新生成工程（保留已有缓存配置）
cmake -S ios -B build-ios

# 编译并签名（-allowProvisioningUpdates 自动更新描述文件）
xcodebuild -project build-ios/WanyiAgent.xcodeproj -scheme WanyiAgent -configuration Debug \
  -destination id=$DEVICE_UDID -derivedDataPath build-ios-dev \
  -allowProvisioningUpdates -authenticationKeyID $ASC_KEY_ID \
  -authenticationKeyIssuerID $ASC_ISSUER_ID -authenticationKeyPath $ASC_KEY_PATH \
  DEVELOPMENT_TEAM=$TEAM_ID build

# 安装
xcrun devicectl device install app --device $DEVICE_ID build-ios/Debug-iphoneos/WanyiAgent.app

# 启动（手机锁屏时会报 FBSOpenApplicationErrorDomain Locked，解锁后重试）
xcrun devicectl device process launch --terminate-existing --device $DEVICE_ID $BUNDLE_ID

# 启动并抓取控制台输出 N 秒（macOS 没有 timeout 命令，用 perl alarm）
perl -e 'alarm 60; exec @ARGV' xcrun devicectl device process launch --console \
  --terminate-existing --device $DEVICE_ID $BUNDLE_ID > console.log 2>&1
```

启动参数会进入 UserDefaults 参数域，优先于 App 里保存的设置，可用来免点界面地测试（`--` 之后是传给 App 的参数）：

```bash
xcrun devicectl device process launch --terminate-existing --device $DEVICE_ID $BUNDLE_ID \
  -- -linkEnabled YES -linkHost "" -linkPairCode 135790
```

| 参数 | 作用 |
| --- | --- |
| `-linkEnabled YES` | 开启眼镜链路 |
| `-linkHost ""` / `-linkHost 192.168.x.x` | 留空走 mDNS 自动发现，或指定地址 |
| `-linkPort 47100` | 眼镜端口 |
| `-linkPairCode 135790` | 本次启动用的一次性配对码 |
| `-phoneLookupProbe "calendar week;reminders;device"` | 不用模型自检 `phone_lookup`：启动 1 秒后和 20 秒后各查一遍，打印到控制台（[phone-tools.md](phone-tools.md)） |

## 3. 眼镜链路互联自检

手机和 Mac 需在同一局域网；首次连接时手机会弹“本地网络”权限，需要点允许。

```bash
ipconfig getifaddr en0                                   # Mac 的局域网地址（手填地址时用）
/usr/libexec/ApplicationFirewall/socketfilterfw --getglobalstate   # 防火墙开着可能挡住 47100
```

### 交互式

```bash
./build/wanyi_soc_sim --pair-code 135790
```

模拟器里直接输入文字＝对眼镜说话；`/wake`、`/gesture`、`/threshold 42` 模拟传感器；`/status` 查看链路；`/unpair` 清除配对；`/quit` 退出。手机上：设置 → AI 眼镜 → 打开开关（地址留空）→ 输入配对码。

其他选项：`--port N`、`--name 名称`、`--state 目录`（设备 id 和配对密钥，默认 `.wanyi-soc`）、`--no-mdns`、`--trace`、`--exit-after 秒`。

### 自动化（不碰手机界面）

```bash
# 1. 用全新的状态目录启动模拟器；--say 在手机连上后依次输入
rm -rf /tmp/soc-state
./build/wanyi_soc_sim --state /tmp/soc-state --pair-code 135790 \
  --say "你好眼镜" --say /wake --say "tool:眼镜工具测试" > /tmp/soc.log 2>&1 &

# 2. 确认 mDNS 广播（Ctrl-C 结束）
dns-sd -B _wanyi._tcp local.

# 3. 安装并带参数启动 App（见第 2 节），然后看模拟器日志
sleep 10; cat /tmp/soc.log
```

期望日志：

```text
[链路] 已连接手机：iPhone（phone-…）
[眼镜麦克风] 你好眼镜
[眼镜屏幕] Linux demo: 你好眼镜        ← 手机代推理（手机未配 Key 时是离线 Stub 的回复）
[眼镜麦克风] （唤醒词）
[眼镜屏幕] 我在，请说                  ← 眼镜本地规则
[眼镜麦克风] tool:眼镜工具测试
[眼镜屏幕] tool: 眼镜工具测试          ← 模型调用、眼镜执行工具、结果回传
```

### 重连与运行中输入

```bash
# 凭保存的密钥重连：不带配对码重启 App，日志应再次出现“已连接手机”
xcrun devicectl device process launch --terminate-existing --device $DEVICE_ID $BUNDLE_ID \
  -- -linkEnabled YES -linkHost ""
cut -f1,3 /tmp/soc-state/pairings          # 眼镜侧保存的已配对手机

# 眼镜重启后手机自动重连；用 FIFO 作 stdin，便于脚本继续往模拟器输入
pkill -f wanyi_soc_sim
rm -f /tmp/soc.in && mkfifo /tmp/soc.in
sleep 100000 > /tmp/soc.in &               # 保持 FIFO 写端打开
./build/wanyi_soc_sim --state /tmp/soc-state --pair-code 135790 < /tmp/soc.in > /tmp/soc2.log 2>&1 &
sleep 10; cat /tmp/soc2.log                # 几秒内应出现“已连接手机”

printf '帮我记一下明天九点开会\n/threshold 42\n/gesture\n/status\n' > /tmp/soc.in
sleep 4; tail /tmp/soc2.log

# 清理
pkill -f wanyi_soc_sim; pkill -f "sleep 100000"
```

## 4. 眼镜模拟器（MCU + SoC）

```bash
ctest --test-dir build -R glasses_sim --output-on-failure

# 快速回放示例场景，看逐级处理过程和最后的报告
./build/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --fast
sim/tools/make_session.sh sim/sessions/nanjing_walk.tar   # 先生成示例包（见 docs/session-bundle.md）

# 换种子看漏检/误检的影响
./build/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --fast --seed 3

# 交互模式
./build/wanyi_glasses_sim

# 视频输入 + 浏览器查看器（Release 构建画面更流畅）
ffmpeg -v error -y -f lavfi -i "testsrc2=size=1280x720:rate=30" -t 60 -pix_fmt yuv420p /tmp/demo.mp4
./build-strict/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --view --open

# 给页面截图（Chrome DevTools 协议；headless --screenshot 等不到实时页面）
node sim/tools/screenshot.mjs http://127.0.0.1:8090/ /tmp/view.png 3000

# 原生窗口（需要 SDL3：brew install sdl3 sdl3_ttf），在第 6.4 秒和第 27.3 秒自动截图
./build-strict/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar \
  --window --until 28 --shot 6.4:/tmp/person.jpg --shot 27.3:/tmp/hazard.jpg

# MCU 用真实模型（ONNX Runtime + ST model zoo，见 docs/mcu-perception.md）
brew install onnxruntime && cmake --preset strict && cmake --build --preset strict
sim/tools/fetch_models.sh --accept-st-license --ocr
sim/tools/make_demo_video.sh /tmp/glasses_demo.mp4
# SESSION_VIDEO 用录制的片段替换包里的合成画面
SESSION_VIDEO=/tmp/glasses_demo.mp4 sim/tools/make_session.sh sim/sessions/real_vision.tar pov_taps
./build-strict/wanyi_glasses_sim --session sim/sessions/real_vision.tar --once --mcu n6 \
  --mcu-model sim/models/st_yoloxn_d033_w025_192.onnx \
  --soc-model sim/models/st_yoloxn_d100_w025_480.onnx --ocr-dir sim/models --fast --until 34
# 第一视角素材批量评估（docs/pov-datasets.md）
sim/tools/fetch_pov_clips.sh && sim/tools/eval_pov.sh
# SoC 本地图文模型（InternVL3.5-1B，llama.cpp，2k 上下文；docs/soc-llm.md 7.5–7.6）
brew install llama.cpp && sim/tools/fetch_models.sh --internvl
./build-strict/wanyi_glasses_sim --session sim/sessions/real_vision.tar --once --mcu n6 \
  --mcu-model sim/models/st_yoloxn_d033_w025_192.onnx \
  --soc-model sim/models/st_yoloxn_d100_w025_480.onnx --ocr-dir sim/models \
  --soc-vlm --fast --until 70        # 模拟器自己启动并关闭 llama-server
# 交互：同样的参数去掉 --fast --until，加 --window；退出后 pgrep llama-server 应为空
# IMU 仿真（docs/imu.md）：整段通勤（静止 → 步行 → 骑行 → 乘车 → 步行 → 跌倒）
printf '80s end\n' > /tmp/idle80.txt
./build-strict/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --fast --until 80
# 佩戴、声音、陀螺仪（docs/sensors.md）：步行 → 餐厅低头看菜单 → 骑行遇喇叭 → 摘下后掉落
printf '70s end\n' > /tmp/idle70.txt
./build-strict/wanyi_glasses_sim --session sim/sessions/sensors.tar --fast --until 30
# 手机通知经 ANCS 到眼镜（docs/phone-notify.md）：过滤、来电持续提醒、限流、免打扰
# BlueZ ANCS 后端：在 Linux 容器里编译，对着模拟 BlueZ 跑一遍（需要 Docker）
sim/tools/test_bluez_ancs.sh
./build/wanyi_glasses_sim --session sim/sessions/hud_apps.tar --fast   # 包内自带通知与 notify_rules
# 仿真手机（docs/phone-context.md）：眼镜委托的问题带上场景，手机按场景附加地点 / 运动
printf '22s tap\n+3s say 为什么这里这么吵\n+20s say 我现在往哪个方向走\n+8s end\n' > /tmp/phone.txt
./build-strict/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --fast --until 55 | grep 手机
# 主动查看道路（docs/glasses-sim.md「主动查看道路」）：道路检测唤醒 SoC，交给能看图的模型
sim/tools/make_session.sh sim/sessions/road_watch.tar road_watch
./build-strict/wanyi_glasses_sim --session sim/sessions/road_watch.tar --fast --until 70      # 无模型：只记录中模型描述
./build-strict/wanyi_glasses_sim --session sim/sessions/road_watch.tar --until 70 --cloud claude  # 云端看图
# 二维码解码（扫码支付动作）：brew install zxing-cpp 后重新配置；测试 test_pay_flow 会生成二维码帧，
#   验证“轻触显示 → 再轻触交给手机 → 超时重来”
# 报告里看 “SoC 中模型 N … （SoC 模型 NPU x s，CPU y s）”；每次请求一行“图文模型[任务]：提示…复用 KV…ViT…”
# 加 --soc-vlm-watch 对比运动问题的 ViT 命中和 NPU 时间（docs/soc-prompts.md）
# 用照片检验真实模型：有人的照片统计人数，招牌照片检查读出的文字
GLASSES_TEST_IMAGE=/path/to/people.jpg GLASSES_TEST_SIGN=/path/to/sign.jpg \
  GLASSES_TEST_SIGN_TEXT=BOULEVARD ./build/glasses_sim_tests

# 用播放器看某一路画面
ffplay http://127.0.0.1:8090/stream/mcu

# 与真机互联：复杂问题交给手机 Agent（手机需解锁）
./build/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --phone --pair-code 246802
xcrun devicectl device process launch --terminate-existing --device $DEVICE_ID $BUNDLE_ID \
  -- -linkEnabled YES -linkHost "" -linkPairCode 246802
```

日志里的“事件 N 交给 SoC 中模型 / 手机 Agent / 云端大模型 / 无可用后端（离线回复）”标出了每个问题由哪一级回答；括号里是决策记录（`策略 <档>（<任务>）：<原因>[, 首选不可达][, 真实模型]`），原因取值和评估基线见 [soc-prompts.md](soc-prompts.md) 8.1–8.2。说明见 [glasses-sim.md](glasses-sim.md)。

视觉分级评估（同一会话、同一组帧分别跑本地 VLM / 仿真手机 / 直连云端，输出层级、决策、本地成本行、耗时和回答）：

```bash
sim/tools/make_session.sh /tmp/vision_tiers.tar vision_tiers
python3 sim/tools/eval_vision_tiers.py --paths phone,cloud
python3 sim/tools/eval_vision_tiers.py --paths local --llama-server /path/to/llama-server
```
