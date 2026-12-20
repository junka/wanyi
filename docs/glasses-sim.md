# AI 眼镜模拟器（MCU + SoC 双核）

`sim/glasses/` 在主机上模拟整副眼镜（相机可以接视频文件，浏览器里实时显示透过眼镜看到的画面和眼镜显示内容），目的是在拿到硬件之前就能开发和调试眼镜应用：一份应用代码按硬件拆成 MCU 部分和 SoC 部分，在模拟器里用场景脚本反复回放，验证“什么时候唤醒 SoC、交给哪一级模型、耗多少电”。命令行入口是 `wanyi_glasses_sim`（`app/glasses_sim.cpp`），测试在 `tests/glasses_sim_tests.cpp`。

整机物料清单、外设归属和与本文硬件模型的差异见 [bom.md](bom.md)。

## 1. 硬件模型

```text
           MIPI CSI-2 相机，传感器 30 fps（视频文件或合成画面；硬件分路，同一帧缓冲给两个接收端）
                     ┌───────────────┴────────────────┐
                     ▼ 1 fps，64×48 灰度缩略图          ▼ 5 / 10 fps 全帧（仅 SoC 清醒时）
┌────────────────────────────────────┐   UART/SPI   ┌─────────────────────────────────────────┐
│ MCU（FreeRTOS，常开）               │  核间帧+CRC   │ SoC（裁剪 Linux，平时休眠）               │
│  感知任务：小模型分类 64×48 缩略图   │ ───trigger──▶│  中模型：检测/认脸/OCR/描述（全分辨率帧）│
│  McuSkill：去抖、判断是否唤醒 SoC    │              │  SocApp：应用逻辑                         │
│  传感任务：唤醒词、触控、IMU         │ ◀──hud────── │  AgentCore + 分级推理                     │
│  规则核心：即时反馈（聆听中、跌倒）   │ ◀─sleep/awake│   ├ SoC 本地中模型（简单问题）             │
│  显示屏、振动马达                    │              │   ├ 手机 Agent（局域网链路，见 soc-link.md）│
└────────────────────────────────────┘              │   └ 云端大模型（SoC 直连 Claude / OpenAI 兼容）│
                                                     │  扬声器（TTS）、Wi-Fi                      │
                                                     └─────────────────────────────────────────┘
```

处理逐级升级，每一级只在必要时唤醒下一级：

1. **MCU 常开感知**：相机以 1 fps 把缩略图送给 MCU（`--mcu-fps`），小模型（`ITinyModel`，目标是 TFLite Micro / NPU 分类器）每帧给出标签和分数。`McuSkill` 去抖后判断是否值得唤醒 SoC；危险、跌倒这类事 MCU 自己先振动、显示，不等 SoC。
2. **SoC 中模型**：收到触发后 SoC 冷启动（900 ms）或从休眠恢复（150 ms），打开 CSI 以 10 fps（`--soc-fps 5` 可改）接收全帧，用中模型（`ISceneModel`）分析**唤醒后的新帧**。启动期间画面可能已经变了，应用要能处理这种情况，测试里有覆盖。然后交给订阅了该触发的 `SocApp`。
3. **Agent 分级推理**：应用通过 `ask()` 把问题交给 SoC 上的 `AgentCore`，由 `TieredInferenceEngine` 决定谁来答：
   - SoC 本地中模型（`ILocalLlm`）能答且允许，就本地答；
   - 否则按策略交给手机 Agent 或云端大模型，谁可达用谁（默认手机优先：手机上有用户的记忆，也是手机付模型费用）；
   - 都不可达时给出明确的离线回复，不编造答案。
   应用可以用 `Escalation` 指定某一级，例如认人提醒指定手机，“看一看”指定本地。同一轮的工具调用会留在发起它的那一级。每次路由在日志里留下决策行 `事件 N 交给 …（策略 <档>（<任务>）：<原因>）`，原因和评估基线见 [soc-prompts.md](soc-prompts.md) 8.1–8.2。
4. **回到休眠**：SoC 空闲 6 秒后关闭 CSI、通知 MCU 并挂起到内存；显示屏由 MCU 驱动，SoC 休眠时照常可用。

## 2. 视频输入与眼镜画面

### 视频作为相机

会话包里的 `video` 成员（H.264 裸流或任意 ffmpeg 能读的文件）用 ffmpeg 命令行解码成相机帧：缩放到工作分辨率（`--width`，默认 640，保持宽高比），按传感器帧率 30 fps 输出，默认循环播放（`--once` 播完即停）。同一帧缓冲同时给两个核：MCU 每秒取 1 帧并缩成 64×48 灰度图（小模型的真实输入），SoC 清醒时每秒取 5 或 10 帧全帧。没有视频时，用按场景标签绘制的合成画面。

模拟模型不看像素，靠标注知道画面里是什么。给视频配一份场景脚本（时间与视频时间对齐），或在查看器里随手标注当前画面（“标注”按钮，等同于 `/scene person 张三`）。接入真实模型后，标注就不需要了。

### 查看器

```bash
./build-strict/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --view --open
```

`--view [端口]`（默认 8090，只监听 127.0.0.1）启动本地网页，`--open` 自动打开浏览器。页面内容：

- **透过眼镜看到的画面**：相机视频上叠加眼镜显示区（右上方的绿色光波导区域）。MCU 和 SoC 发出的显示行几秒后淡出，聆听状态、SoC 清醒状态和手机连接以图标标出，扬声器播报显示为底部字幕。
- **两个核各自收到的画面**：MCU 的 1 fps 64×48 灰度缩略图，SoC 清醒时的 5/10 fps 全帧；SoC 休眠时显示“CSI 关闭”。
- **眼镜显示屏**：单色微显示屏上的最近几行，标注是 MCU 还是 SoC 写的。下面是**合成预览**：相机画面叠上显示屏的像素，按真实光学比例缩放——屏在光波导上张角 24°（横向）、相机横向 78°，所以屏占画面宽度的 24/78。合成用加色（`lighter`）而不是直接贴图：MicroLED 是自发光面板，黑色像素不发光，光波导在那些像素上是透明的，于是场景从黑的地方透出来（这正是 AR 的意思）。显示区域背后的场景先被压暗（调光镜片/光波导的衰减），再把面板的像素加在它上面；不压暗的话，一个把相机画面画进自己卡片的应用（视频透视，射箭游戏就是）会让同一幅景象叠两遍，那块区域亮成一块板子。这一块是给"AR 形象是否融进环境"用的：把一个准 3D 立绘（下面射箭游戏的僵尸）放上去，尺寸和光照对不上时一眼就能看出来。

  注意合成预览只能说明"显示像素叠在相机画面上是什么样"，不代表真的几何对齐：立绘在屏上的位置是应用算的（按相对方位角），不是相机标定的结果。真机上要做世界锁定，还得有相机-显示标定和内参（`hud_caption.hpp` 的 `HudOptics` 是一个占位的假设值）。
- **控制**：对眼镜说话、唤醒词、轻触、跌倒、标注画面。
- **统计和日志**：MCU 推理与 CPU 占用、触发次数、SoC 清醒比例、各级回答次数、各电源轨能耗，以及按虚拟时间排序的日志。

页面通过 `/events`（SSE）接收事件，按虚拟时间淡出显示行。相机画面走 `/stream/camera.h264`：模拟器把已经解码好的帧编码成一路 Annex-B H.264（同一个流给所有页面，只编码一次），页面用 WebCodecs `VideoDecoder` 解码后画到 canvas 上，满 30 fps，没有逐帧请求。MCU 和 SoC 两个小窗不再单独推流，而是从这张 canvas 里采样：MCU 每秒一次、缩成 64×48（N6 的 NN 通路是边长 nn_size 的方形）并转灰度，SoC 清醒时每 100 ms 一次全帧。微显示屏（`/frame/oled.jpg`）仍然走 JPEG——它是面板自己的像素，不是相机画面。

微显示屏的刷新不能挂在状态快照上。它原来在每次状态事件（每 250 ms 仿真时间）里才换图，于是最高 4 Hz：一个由头部控制的应用（射箭游戏）转起头来是一格一格跳的。现在面板像素在一轮主循环里只要版本号变了就编码推送（`enc->submit("oled", …)`），页面用自驱动的 JPEG 轮询（一个请求在飞，`onload` 立刻发下一个）尽快取帧，实测跟着游戏的重绘率约 17–20 fps。查询串（`?r=…`）在 `Viewer::State::serve` 里被剥掉再匹配路径——否则 `/stream/oled?1755` 会被当成一个叫 `oled?1755` 的流，页面就是黑的。

没有 WebCodecs 的浏览器（或 H.264 编码器起不来时）自动退回旧路径：`/frame/<camera|mcu|soc>.jpg` 轮询，相机 15 fps。`/stream/<名字>` 仍是 MJPEG，可以用 `ffplay http://127.0.0.1:8090/stream/camera` 播放。JPEG 由内置的基线编码器在单独线程里生成，只编码最新帧，模拟线程从不等待编码。H.264 流里每个关键帧都自带 SPS/PPS（编码器本来就每个 IDR 前重发一次，切分器再缓存一份、缺了就补），所以中途打开的页面在下一个关键帧（最多 0.5 s）就能开始解码。

编码默认先试 VAAPI（`h264_vaapi`，本机 Intel/AMD 核显），不行就用 x264 `superfast -tune zerolatency -g 15`。实测 640×360 下，H.264 路径整机 CPU 约 24%（模拟器 2%，解码 ffmpeg 15%，编码 ffmpeg 6%），JPEG 路径约 27%；1280 宽下差距更大（36% vs 51%），因为内置 JPEG 编码器是纯软件、没有 SIMD。带宽也从 480 KB/s 降到约 70 KB/s（640 宽）。

只有页面真的在读 `/stream/camera.h264` 时才编码：没有读者时帧根本不送进编码器（在 observer 里丢掉），所有页面关掉后开销归零；页面中途断开，服务端在空闲的那次唤醒（最多 0.5 s）发现连接已关，随即停止。ffmpeg 和模拟器在同一个进程组里，所以 Ctrl-C 和 SIGTERM 都能传到它；模拟器正常退出时先关编码器的输入（EOF），等它最多 1 秒，还不退就 SIGKILL，不会留下占着端口的孤儿进程。ASan 调试构建下画面帧率会低一些，看画面建议用 Release 构建（`build-strict/`）。

### 原生窗口（SDL3）

```bash
brew install sdl3 sdl3_ttf          # Linux：libsdl3-dev libsdl3-ttf-dev
cmake --preset strict && cmake --build --preset strict
./build-strict/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --window
```

`--window` 打开一个桌面窗口，内容和网页查看器一样：带眼镜显示叠加的相机画面和底部字幕、两个核各自收到的画面、微显示屏、状态和日志。窗口在主线程里随模拟循环一起刷新（约 30 fps），直接上传像素，不经过 JPEG 编码，可以和 `--view` 同时使用。

| 按键 | 作用 |
| --- | --- |
| W / T / F | 唤醒词 / 轻触 / 跌倒 |
| 0–5 | 标注画面：无、人、文字、危险、手势、物体 |
| 回车 | 输入一句话交给眼镜（支持中文输入法），以 `/` 开头的是命令，比如 `/scene person 张三` |
| S | 截图存为 `glasses-<时间>.jpg` |
| Esc | 取消输入 / 退出 |

中文字体按顺序尝试冬青黑体、华文黑体、苹方，Linux 上尝试 Noto CJK 和文泉驿；也可以用 `--font` 指定。字体里缺的符号（⚠、● 等）从 Apple Symbols、Arial Unicode 或 DejaVu 补齐。`--shot 秒:文件`（可重复）在指定的模拟时间自动截图，适合脚本化检查画面。没装 SDL3 时 CMake 会跳过窗口（`-DAGENT_WITH_SDL3=OFF` 也可以主动关闭），其余功能不受影响。

网页查看器的自动截图（检查页面效果，比如在 CI 里）：

```bash
node sim/tools/screenshot.mjs http://127.0.0.1:8090/ view.png 3000
```

### MCU 用真实模型（STM32N6）

`--mcu n6` 套用 STM32N6 的参数：ISP 给 MCU 输出一路 RGB 的 NN 图像，NPU 延迟和功耗用公开数据估算。`--mcu-model` 在主机上用 ONNX Runtime 运行 ST Model Zoo 的 int8 人体检测模型（与芯片上部署的是同一个文件），这样“人”由视频像素决定，检测框会画在画面和 MCU 输入上。`--soc-model` 让 SoC 唤醒后用更大的模型复核（COCO 80 类模型还能识别车辆和其他物体，近在前方的车辆算危险），`--ocr-dir` 让 SoC 用 PP-OCRv4 读出画面里的文字。选型、出处、解码细节和验证结果见 [mcu-perception.md](mcu-perception.md)。

```bash
sim/tools/fetch_models.sh --accept-st-license --ocr   # ST 模型为 SLA0044 许可，都不进仓库
sim/tools/make_demo_video.sh /tmp/glasses_demo.mp4     # 两张公共领域 / CC0 照片拼成的视频
SESSION_VIDEO=/tmp/glasses_demo.mp4 sim/tools/make_session.sh sim/sessions/real_vision.tar pov_taps
./build-strict/wanyi_glasses_sim --session sim/sessions/real_vision.tar --once --mcu n6 \
  --mcu-model sim/models/st_yoloxn_d033_w025_192.onnx \
  --soc-model sim/models/st_yoloxn_d100_w025_480.onnx --ocr-dir sim/models --window
```

### SoC 本地图文模型（InternVL3.5-1B）

`--soc-vlm` 让 SoC 本地层用真实的图文模型回答。模型服务（llama.cpp 的 llama-server）由模拟器自己管理：启动时在眼镜开机前拉起并等模型加载完（约 5–20 秒），模拟器退出时一起关掉，包括关窗口、`/quit`、Ctrl-C；模拟器被强杀时，守护脚本在 1 秒内关掉它。所以窗口、视频、语音交互都直接可用，不用另开终端。服务日志写在 `$TMPDIR/wanyi_soc_vlm_<pid>.log`。`--soc-vlm-dir` 指定模型目录（默认 `sim/models`），`--llama-server` 指定可执行文件；`--soc-vlm http://…/v1` 则改用已经在跑的服务（例如另一台机器）。

工作方式：模拟器把触发时的画面缩放成一块 448×448，连同问题发给本机 llama.cpp 服务的 InternVL3.5-1B（2k 上下文、贪心解码、回答最多 64 token），配置与生产的 W4A16 / NPU 版本对齐。难的问题（翻译、总结、解释、计划等）仍交给手机或云端。请求用固定的系统提示和任务模板（回答 / 描述 / 变化 / 翻译），按“系统 → 图片 → 任务 → 问题”排列以便前缀缓存；回答按目标端的缓存行为计时（ViT 按帧、只算没缓存的 token），每次请求在日志里打出复用了多少，见 [soc-prompts.md](soc-prompts.md)。`--soc-vlm-watch` 让 SoC 醒着时每秒编码一帧进 ViT 缓存，供“什么在动”这类问题使用；`--fast` 时开启锁步，主机算得慢也不影响回放结果。报告的 Agent 一行给出 SoC 模型的 NPU 和 CPU 时间。上下文大小和对齐细节见 [soc-llm.md](soc-llm.md) 7.5–7.6。

```bash
brew install llama.cpp
sim/tools/fetch_models.sh --internvl          # 约 1.1 GB，不进仓库
SESSION_VIDEO=sim/media/pov/walk_nanjing_road.mp4 sim/tools/make_session.sh sim/sessions/real_vision.tar pov_taps
./build-strict/wanyi_glasses_sim --session sim/sessions/real_vision.tar --once --mcu n6 \
  --mcu-model sim/models/st_yoloxn_d033_w025_192.onnx \
  --soc-model sim/models/st_yoloxn_d100_w025_480.onnx --ocr-dir sim/models \
  --soc-vlm --window
```

交互时在窗口或终端输入问题（相当于唤醒词加说话），或轻触，回答由 InternVL 看当时的画面给出。

### 动作：扫码支付、翻译、读字、危险提醒

轻触或说“扫一下 / 翻译 / 读一下”时，SoC 用确定的信号决定做什么：
- 检测器规则判定的危险；
- SoC 解码出的二维码，区分收款码和普通链接；
- OCR 文字的语种，外文翻译、中文读出；
- 都没有时由 VLM 描述。

支付和链接要二次确认：8 秒内再轻触或说“确认”，才通过 `soc_action` 帧交给手机。二维码解码需要 `brew install zxing-cpp`。规则、实测和为什么不让 1B 模型选动作，见 [soc-prompts.md](soc-prompts.md) 第 7 节。轻触时先把场景分到“大类 › 小类”（出行、消费、阅读、社交、室内、户外）；规则拿不准时，逐级问 VLM 大类和小类，每一步都在同一帧上，图片只算一次。见 [scene-taxonomy.md](scene-taxonomy.md)。

### IMU（6 轴）

会话包的 `imu` 成员给 MCU 接上一颗 6 轴 IMU。JSON 可以按时段写运动模式（由模拟器合成信号），也可以给录制的原始采样，还可以给 GPS 速度和跌倒时刻。MCU 据此判断静止、步行、跑步、骑行、乘车，并检测跌倒。运动状态随 trigger 传给 SoC，作为场景分类的证据。例如骑行时画面里看不出车把，也能直接判为“出行 › 骑行”。查看器和 SDL 窗口都会显示 IMU 的运动状态、特征和最近 4 秒的加速度与陀螺仪曲线；查看器上还有切换运动模式的按钮。格式、算法和实测见 [imu.md](imu.md)，示例在 `make_session.sh` 生成的 `imu.json`。

### 佩戴检测、声音、陀螺仪

同一个 JSON 时间线还可以写：
- 佩戴状态：摘下后关相机，掉落不报跌倒；
- 声音事件：喇叭、警笛、车铃立即提醒并说出方向；
- 环境声：作为场景大类的证据；
- 头部动作：转头时跳过模糊帧，低头盯着看时主动读字。

说明见 [sensors.md](sensors.md)，示例在 `make_session.sh` 生成的 `sensors.tar`。

### 主动查看道路

眼镜在路上走着，没人轻触也没人说话，它也会自己抬头看一眼：MCU 的小模型新加了一个“道路”标签（`Label::road`），去抖后（2 帧 / 2.5 秒，然后静默 1 分钟，走完同一条街只问一次）唤醒 SoC。SoC 唤醒后先用中模型把这一帧归到“出行 › 街道”（`scene_taxonomy` 的规则），再由 `前方道路` 应用（`RoadWatcher`）把当前帧交给看图模型：

- SoC 有本地图文模型（`--soc-vlm`）时交给本地；
- 否则按 `prefer_phone`（`--prefer phone|cloud`，默认手机优先）在可达的远端里选：手机路径（`--phone` / `--phone-service` / `--phone-sim`，经链路带一帧）或 SoC 直连的云端模型（`--cloud claude|openai`，请求带图，见下）；首选远端不可达或拒绝提交时，另一个远端自动兜底（`submit_failed` 只在两个远端都失败后出现）；
- 都不可用时只记录中模型的描述，不编造。

选择由能力策略表（`sim/glasses/vision_policy.hpp` 的 `vision_side_for`）统一给出，应用和路由器共用同一张表：本地是否可接任务、手机是否在线、直连云端是否可用、`prefer_phone` 四个输入，输出 `local` / `phone` / `cloud` / `none`。

回答以字幕显示、不朗读，避免打断通话或与人交谈。示例（`make_session.sh … road_watch` 生成）：

```bash
./build-strict/wanyi_glasses_sim --session sim/sessions/road_watch.tar --fast --until 70           # 只有道路检测与中模型描述
./build-strict/wanyi_glasses_sim --session sim/sessions/road_watch.tar --until 70 --cloud claude   # 交给云端看图
```

**云端看图**：`--cloud` 配的是 Claude / OpenAI 兼容引擎，也可以被 SoC 直接拿来看图。是否带当前帧由能力策略表决定（`sim/glasses/vision_policy.hpp`、[soc-prompts.md](soc-prompts.md) 第 8 节）：固定视觉任务（`[场景]`、`[道路]`、`[翻译]`、`[分类]`）和关于画面的提问带图（缩放成 448×448 的 JPEG）；问候和知识类问题（天气、解释、总结等）不带图，不为此多付一次图像费用。本地真实模型用同一张表：`vlm_frames` 对不带图的事件返回空帧。手机路径用同一张表：`SocNode::event_image` 给视觉事件编一张 448×448 JPEG（base64，≤192 KiB），随 `infer` 帧的可选 `image` 发给手机（`LinkInferenceEngine::set_image_source`），手机边（`--phone-service`/真机）放进只活在任务期间的内存存储再交给手机模型；`--phone-sim` 的云引擎直接读同一张表。超过链路帧预算的图会在眼镜侧拒绝（`图片过大`），不会把半帧发出去。应用用 `SocContext::vision_side(task)` 按任务拿到统一结论（`can_see_locally(task)` / `can_see_in_cloud(task)` 等价于结论为 local / cloud）。

### 其他传感器（插件）

传感器是可插拔组件（`sim/glasses/sensors.hpp`）：会话包的 `sensors` 成员按 `kind` 建出传感器，按 `domain`（`mcu` 常开 / `soc` 仅清醒时读）挂到对应核心的总线。每条读数固定形状（至多 4 个数值、单位、可选文本），应用用 `McuContext::sensor(id)` / `SocContext::sensor(id)` 读最新值。传感器自己的场景命令以它的 id 开头（`temperature set 36.5`），由模拟器按 id 派发——核心不认识它的类型，加一种新传感器只动 `sensors.cpp`。示例（MCU 镜腿温度 + SoC 片内温度，`make_session.sh … sensors` 生成）：

```bash
./build-strict/wanyi_glasses_sim --session sim/sessions/sensors.tar --fast
```

报告、网页查看器和 SDL 窗口都会显示插件传感器的读数；SoC 的传感器在休眠时不读，读数停在最后一次。说明见 [sensors.md](sensors.md) 第 0 节。

### 仿真手机（手机传感器）

`--phone-sim FILE.json` 在进程内放一部手机，不用真 iPhone（会话包的 `phone` 成员会代替它）；它只提供传感器数据，不经过链路协议，完整的手机服务见下一节。
- 它的地点、运动、气压、时间来自 JSON 时间线（示例 `sim/configs/phone_day.json`）。
- 眼镜交给手机的问题，会带上眼镜的场景，手机再按场景附加自己的传感器数据。
- 模型用 `--cloud` 配置的引擎，没有配置时用本地桩回显。

见 [phone-context.md](phone-context.md)。

### 手机服务（`--phone-service`）

`--phone-service` 在同一个进程里跑一部**完整的模拟手机**，它和眼镜之间走真实链路协议（回环上的两个 `LinkEndpoint`，配对、心跳、`route`/`infer` 帧一个不少），而不是进程内直接调用。所以一条运行里经过的就是真机那条代码路径。

手机服务自己是一个 agent，对每个请求：

1. 从请求里读出眼镜的场景，按场景附加手机传感器（地点、运动、高度、时间）；
2. 把手机自己的工具（`phone_sensors`、`phone_lookup`）交给模型，并在手机上执行，不占链路往返；
3. **选择本地还是云端**：手机不跑本地模型，配了 `--cloud-*` 时每个请求都转给云端（`PhoneAgent::set_cloud_only`），等模型的时间因此不落在手机上；没配云端时用本地桩回答。每次选择都计数并写进报告；
4. 本地失败时回退到模拟回答并计数，报告里能看到降级。

报告末尾会多一行：

```
  手机服务：本地 3，云端 1，失败 0（0 次回退），工具调用 2
```

**预处理钩子**（拆分/合并等）已经留好接口：

```cpp
agent.set_preprocessor([](const InferenceRequest& whole, link::PhoneTask& task, std::string& error) {
    task.parts.push_back(whole);          // 拆成几段
    task.parts.push_back(whole);
    task.merge = [](const std::vector<std::string>& answers) { /* 合并 */ };
    return true;
});
```

默认没有预处理，请求整段通过；具体拆法加在钩子里，链路和 SoC 不用改。

`--phone`（真 iPhone）、`--phone-service`（模拟手机服务）、`--phone-sim`（只有传感器的 JSON 手机）三选一。

手机通知（ANCS）：场景命令 `notify <App ID> <类别> <标题> | <正文>`、`call <名字> [秒数] [answered]`、`clock HH:MM`，过滤规则用 `--notify-rules FILE.json`，或者由连接的手机 App 下发。查看器有“手机通知”面板，可以推送通知，并查看 ANCS 状态、处理结果和各 App 统计；运行报告里有通知和蓝牙唤醒的汇总。见 [phone-notify.md](phone-notify.md)。

全彩显示屏（640×400）上有待机表盘、通知横幅、来电卡、导航、扫码点菜和付款确认等界面，场景见 `sim/sessions/hud_apps.tar`，各场景的显示方式（通知排队、回答滚动字幕、翻译跟随原文、聆听和危险提醒）见 `hud_scenes`，跑步屏（配速、心率区间、距离，导航时背景可选调暗的地图、转向提示或只看数据）见 `sim/sessions/run_hud.tar`（都用 `sim/tools/make_session.sh` 生成）。说明见 [hud-ui.md](hud-ui.md)。

### 第一视角素材

`sim/tools/fetch_pov_clips.sh` 下载骑电动车、骑自行车、骑摩托和步行的第一视角宽屏片段（Wikimedia Commons，CC BY，附署名文件），`sim/tools/eval_pov.sh` 用真实模型批量回放并输出结果表。素材清单、评估结果和据此做的修正（只对离得近的人触发、过滤佩戴者自己的手、屏蔽视频水印）见 [pov-datasets.md](pov-datasets.md)。

## 3. 时间、确定性与功耗

- 全部组件跑在同一个虚拟毫秒时钟上，每毫秒推进一次。随机性（小模型漏检、误检）来自固定种子，所以同一个场景加同一个种子，每次回放结果都一样。`--fast` 尽可能快地跑完，交互模式和手机互联时按墙钟推进（`--speed` 可以加速）。
- 模型延迟在虚拟时间里体现：小模型 25 ms、中模型 280 ms、本地 LLM 450 ms、语音识别 300 ms。核间链路按 3 Mbit/s 波特率计算传输时间，外加 1 ms 延迟。这些都在 `GlassesConfig` 里配置。核间链路默认是 UART；`--ipc shm` 换成共享内存信箱（同一颗 SoC 上 MCU 是一个常开核时才物理成立，见第 7 节），没有线时间也没有 CRC 错误，只有每帧一次缓存行屏障（`barrier_ms`，一致总线上为 0）。
- 功耗按电源轨随时间积分：每档稳态功耗加上每次推理的突发功耗（`PowerProfile`）。默认轨是 MCU、相机、SoC、无线、显示屏；轨是数据而不是枚举，新硬件（比如功放、LTE 模组）用 `PowerMeter::add_rail()` 加一条，`set()` / `add_burst()` 也接受字符串 id，报告、查看器和 `SimSnapshot::rails` 会自动带上它，代码不用改。示例：说话时功放的耗电单独记在"功放"轨上（`Speaker::account_power`）。报告给出每条轨的能耗、平均功耗和按此估算的续航。默认数值是眼镜级设计的典型量级，接入真实硬件后应换成实测值。

运行结束时的报告示例：

```text
运行 61.0 s
  MCU：收到 61 帧，丢弃 0，小模型推理 61 次（CPU 占用 2.5%），触发 SoC 7 次，振动 4 次
  SoC：冷启动 1 次，恢复 3 次，清醒 47.6 s（78%），处理触发 7 个，中模型分析 4 次
  Agent：SoC 中模型 2，手机 0，云端 0，离线 4
  核间：22 帧 / 609 字节，CRC 错误 0，丢弃 0
  功耗：MCU 0.078 mWh  相机 0.993 mWh  SoC 5.406 mWh  无线 0.000 mWh  | 平均 382.3 mW，按此续航约 1.5 小时
```

什么都不发生时，SoC 一直不启动，平均功耗只有几十毫瓦（测试 `test_idle_power`）。触发阈值、去抖参数和空闲超时，就是在这两者之间权衡续航。

## 4. 开发应用

一个应用由两部分组成，接口在 `sim/glasses/app_api.hpp`：

| 部分 | 运行在 | 约束 | 能做什么 |
| --- | --- | --- | --- |
| `McuSkill` | MCU 感知/传感任务 | 有界、无堆分配、不阻塞（将来按 FreeRTOS 编译） | 看每个小模型结果和传感器事件；`show()`、`haptic()`；填写 `Trigger` 唤醒 SoC |
| `SocApp` | SoC（Linux） | 普通 C++ | 声明要哪些触发（`wants`），是否需要中模型分析（`needs_scene`）；`show`、`speak`、`ask`（可指定 `Escalation`）、`keep_awake`、`take_utterance`/`utterance`/`claim_utterance`、`sensor(id)`、`head_input()`；在 `on_reply` 里处理 Agent 的回答；在 `on_tick` 里跑自己的循环（游戏、动画） |

**头部控制与应用循环**（为体感交互和小游戏加的，都向后兼容）：

- `SocContext::head_input()` → `HeadInput{yaw_deg, pitch_deg, rate, still_ms}`：头部的朝向和稳定度，来自 MCU 的 IMU（yaw 是陀螺仪积分，向左转为正；`still_ms` 是头静止多久，`|gyro| < 0.25 rad/s` 算静止）。在 `on_tick` 里轮询它做头部控制——转动看四周、静止瞄准。没有 IMU 时全零。
- `SocContext::ambient_light()`：SoC 最新一帧相机的平均亮度（Rec. 601 加权，0..1；还没有帧时 0.5）。AR 叠加层用它把颜色对准环境光——调过亮度的立绘读起来像在场景里，不调就像贴上去的。射箭游戏的僵尸 sprite 按它调色（暗环境 0.55 倍、日光下 1.3 倍）。
- `SocContext::camera_frame()`：SoC 相机最新一帧（`FramePtr`，借用；CSI 关闭或还没帧时为空）。**面板只发出画在它上面的东西**——它身后没有"外面的世界"，所以想做成透视效果的 AR 应用要自己把这一帧画到卡片背景上（视频透视）。射箭游戏就是这么做的：把相机画面按卡片的宽高比居中裁切、缩到 180×112（受 `kWidgetImageCap` 的 65536 字节预算限制）、压暗一点，再叠准星、立绘和 HUD。不画的话，卡片背景就是黑的，立绘站进了一片虚空。
- `SocApp::on_tick(now, ctx)`：SoC 清醒时调用（默认空实现，老应用不受影响）。游戏、动画这类"随时间推进而非只随触发"的应用在这里跑循环；用 `ctx.keep_awake()` 保持清醒。**声明了 `wants_lifecycle()` 的应用由应用宿主按 `tick_hz`（60 Hz）调用**，其余仍走 SoC 的每毫秒节拍——见下面的"应用宿主"。
- **应用宿主（`sim/glasses/app_host.{hpp,cpp}`）**：一个应用可以用 `SocApp::wants_lifecycle()` 声明自己遵循进程模型（`docs/app-host.md`）。宿主于是管它的前台/后台：失焦就"冻结"——不再收到 tick、不再拿到相机帧、`ambient_light()` 回到 0.5，但内存原样保留；回到前台用 `on_resume(ResumeReason::shown, …)` 通知它（`away_ms` 是离开多久）。注意 `on_tick` 的 `now` 是宿主的时钟，冻结期间它没有停——恢复后第一个 `now` 就比冻结前大了 `away_ms`。所以用 `now - last` 计时的应用要在 `on_resume` 里用 `away_ms` 重新锚定（射箭游戏就是：把开局时刻、下次生成、下次射击各往前推 `away_ms`，并把 `last_tick_` 清零，否则第一个 tick 的 `dt` 就是整个冻结时长，僵尸一步贴脸）。后台超过 `max_background`（缺省 2）时淘汰最久不用的那个，内存压力下淘汰 RSS 最大的那个，两条路都先调 `on_suspend(SocStateWriter&)` 让它写一份 ≤4 KiB 的状态，下次回来是冷启动语义（`ResumeReason::restored` + 状态）。前台永远不被淘汰。射箭游戏就是这样一个应用；它让 `on_suspend` 返回 `false`（一局状态不值得存），被淘汰后重开一局。没有声明 `wants_lifecycle()` 的应用完全不受影响——它们仍是一直在、每毫秒被调。
- **卡片跨边界**：`show_card()` 现在真的把卡片编码成有界的 `CardFrame`（`platform/glasses_ui/card_frame.{hpp,cpp}`）再解码上屏，即使两者在同一个进程里。超限的卡片（文字/点/位图超过 widget 上限，或整卡超过 1 MiB）被**拒绝**并写日志，不会画出一张走样的界面。这是第一步的进程内模型：`docs/app-host.md` §12.1。
- 语音命令的共享：`utterance()` 是窥探（不消费），`claim_utterance()`/`take_utterance()` 是认领（消费并标记，第一个认领的应用拿到，后面的拿到空）。多个应用听到同一条命令时（游戏用"开始射箭"启动、语音助手也听到），先认领的处理，其余的让开——游戏在 `SampleApps::create()` 里注册在语音助手之前，所以它能先认领自己的命令。
- 游戏运行期间独占语音通道：射箭游戏在运行中认领**所有**说法，而不是只认领"结束"。放给语音助手会更糟——在既没有手机也没有网络的会话里（`archery` 就是），助手只能回答"这个问题需要手机或网络，眼镜现在都连不上"，这句话会盖在正在跑的游戏上。所以游戏运行中听到任何话都自己回一句（"正在射箭，转动头部瞄准，说'结束'退出"），退出后语音助手恢复。这是"谁在占屏谁答话"的一条通用规则：一个正在跑的应用应当接管语音，而不是让别人的无关回答覆盖它的界面。
- 重绘要限速：`on_tick` 每毫秒调用一次，而重建一张卡片是一次整屏光栅化加面板差分。每个 tick 都重绘会把仿真拖慢（实测一次 12 秒的虚拟时间要 44 秒墙钟），面板也就跟不上头部。射箭游戏按 `kDrawMs = 50`（20 Hz）重绘，状态照旧每 tick 推进。

**准 3D 立绘（离线烘焙的 sprite）**：射箭游戏的僵尸不是几个圆，而是一个小 3D 模型离线渲染出来的 12 个角度图（每 30° 一张），带透明通道（`sim/glasses/archery_assets.{hpp,cpp}`，由 `sim/tools/bake_sprite.cpp` 生成，不要手改）。管线是：

```sh
cmake --build build --target bake_archery_sprite      # 编译离线烘焙工具（不链进模拟器）
./build/bake_archery_sprite --out sim/glasses --preview /tmp # --preview 另出一张全角度 PPM 拼图
```

模型是两种解析几何体拼出来的：圆台胶囊（四肢、手指、发束）和定向椭球（头、躯干、衣片、靴子），光线直接求交（没有网格、没有图片库），法线是真的，所以明暗、遮挡和轮廓都是 3D 的。造型是少年漫风格的女僵尸：齐刘海加侧发、及腰长发、红发带、斜襟深红长袍、腰间朱红腰带、单肩叠片金属护肩、缠绷带的前臂和直指前方的手、过膝长靴、一脚在前一脚在后的步态。

着色是动画赛璐璐那一路，不是写实 PBR：主光做硬边明暗交界（`smoothstep` 的 toon 渐变），阴影面染成偏冷的紫蓝；阴影用阴影锥内的多条光线软采样；环境光遮蔽用半球内几条光线打真实几何（发下、肘弯、褶皱里的暗部）；边缘补一道偏冷背光的轮廓光；头发有一条被发丝切碎的高光带（纯 `N·H` 阈值会在头顶画出一个圆环，所以按表面位置加噪声调幅）；金属和皮革各有各自的高光指数。脸是画在头部表面上的（头部局部坐标的程序纹理）：大眼睛的虹膜从红到琥珀渐变、深色瞳孔、左上方一点白高光、上睫毛和眼尾、细眉、眼下淡淡的倦色、小鼻影和小嘴——这些让形象是"动漫角色"而不是"胶囊人"。最后叠一层动画描边：轮廓边缘和深度跳变（一条胳膊挡在身前）处压成墨色线。

每个角度 3×3 超采样，alpha 由覆盖采样数得到，边缘平滑；阴影与 AO 的采样用像素坐标做确定性抖动（同一份源码重跑逐字节一致，与线程数无关）。整件事在渲染时只剩一次缩放的位图混合。

为什么离线烘焙而不是实时画：MCU 上没有 GPU，实时 3D 是不现实的；而"预渲染多角度 + 按头部朝向选一张"在视觉上就是准 3D——真有体积和光照，只是角度量化到 12 档（30°）。`ui::image()` 的 alpha 通道让透明背景真的透明（`docs/ui-boundaries.md`），接触阴影是脚下一块椭圆，环境光用 `ambient_light()` 调色，背景用 `camera_frame()` 画相机画面——这四样加上上面的合成预览，就是让形象"融进环境"的全部手段。

背景这一条很容易漏：面板是自发光器件，黑像素不发光，所以"透明背景的立绘 + 黑色底色"在面板上看起来只有立绘，没有场景——立绘浮在虚空里。把相机帧画成卡片背景之后，立绘才真正站在草地上。代价是这是**视频透视**：应用重画了一遍相机已经看到的东西。真机上如果光波导是透明的，同一幅景象会出现两次（透过镜片一次、画在屏上一次），所以视频透视的设备通常配调光镜片（把透过的世界压暗）。合成预览按这个模型画：显示区域先把背后的场景压暗，再把面板的像素加上去。

两个上下文都能读传感器：`McuContext::sensor(id)` 读 MCU 上常开的传感器，`SocContext::sensor(id)` 读 SoC 清醒时读的那些（[sensors.md](sensors.md) 第 0 节）。不认识的返回 null。

最小例子：看到“二维码”时唤醒 SoC，并把识别结果交给手机处理：

```cpp
class QrSkill final : public McuSkill {            // MCU：只决定要不要叫醒 SoC
public:
    const char* name() const override { return "二维码"; }
    bool on_perception(const PerceptionResult& r, McuContext& ctx, Trigger& wake) override {
        if (r.label != Label::object || r.score < 75 || !debounce_.hit(ctx.now())) return false;
        wake.label = r.label;
        wake.score = r.score;
        return true;
    }
private:
    Debouncer debounce_{3, 1500, 10000};            // 1.5 秒内 3 帧命中，之后静默 10 秒
};

class QrApp final : public SocApp {                 // SoC：中模型看清楚，再决定交给谁
public:
    const char* name() const override { return "二维码"; }
    bool wants(const Trigger& t) const override { return t.label == Label::object; }
    void on_trigger(const Trigger&, const SceneResult* scene, SocContext& ctx) override {
        if (scene == nullptr || scene->label != Label::object) return;   // 启动期间移开了
        ctx.ask("[场景] " + scene->caption + "，帮我打开它", Escalation::phone);
    }
};

// 注册并回放
GlassesSimulator sim(config, backends, log);
QrSkill skill; QrApp app;
sim.add_skill(&skill);
sim.add_app(&app);
```

`sample_apps.cpp` 里的示例可以当模板用：语音助手、熟人提醒（指定交给手机，只显示不播报）、文字翻译（外文交给手机或云端，中文直接显示）、危险提醒（MCU 先振动，SoC 再播报）、前方道路（MCU 由道路检测主动唤醒，交给能看图的本地或云端模型，字幕显示不播报）、跌倒求助（MCU 告警，SoC 让手机通知紧急联系人）、看一看（轻触后由本地中模型描述画面）、射箭小游戏（`archery_game.cpp`，头部控制的 demo：说"开始射箭"开始，转头看四周，静止瞄准自动射击，僵尸从四周过来）。

新增感知类别时，在 `sim_types.hpp` 的 `Label` 和 `label_name()` 里加一项，场景脚本就能直接使用它。

### 4b. 第三方应用插件（SDK）

上面的应用是**编译进**模拟器/固件的。要让第三方独立开发应用，走**插件**：应用编译成一个 `.so`，宿主（模拟器，将来的固件应用宿主）`dlopen` 它、读描述符、注册它的 `SocApp`/`McuSkill`。这是**开发模式**（同一进程里迭代最快）；第三方真实部署的进程隔离模型见 [app-host.md](app-host.md)，本文 4b 节末的"边界"说明了两者的区别。

**SDK 的头文件表面是无依赖的**（`docs/ui-boundaries.md`）：应用 API（`app_api.hpp`）、UI 库（`platform/glasses_ui/`）、链路消息类型、核心的值类型（`agent/types.hpp`）都只用标准库和彼此，不拉进 `agent_core` 的实现。UI 库 `glasses_ui` 是共享库（`.so`），插件链接它，和模拟器加载同一份。

**写一个插件**（完整例子见 `examples/hello_app/`）：

```cpp
#include <glasses/app.hpp>          // 应用 API + UI 库 + 插件入口
using namespace agent::glasses;

class MyApp final : public SocApp {
public:
    const char* name() const override { return "我的应用"; }
    bool wants(const Trigger& t) const override { return t.reason == TriggerReason::touch; }
    void on_trigger(const Trigger&, const SceneResult*, SocContext& ctx) override {
        // 用 UI 库画卡片（有界元素，见 docs/ui-boundaries.md）
        ctx.show_card(HudLayer::app, my_card());
    }
};

SocApp* create() { return new MyApp(); }
void destroy(SocApp* a) { delete a; }
WANYI_APP("我的应用", &create, &destroy, nullptr, nullptr)   // 导出 wanyi_app_descriptor()
```

`WANYI_APP` 宏定义宿主加载器找的唯一定符号 `wanyi_app_descriptor()`，它返回一个 C 结构（名字 + 创建/销毁函数）。ABI 版本不对的 `.so` 会被拒绝，不会误读。插件和宿主用同一工具链和 libstdc++（开发模型：在 Linux 上对着模拟器开发，同一个 `.so` 跑到眼镜上），所以跨 `dlopen` 边界传 `SocApp*` 是可靠的。

**构建和运行**：

```sh
# 构建模拟器（含 glasses_ui 共享库），并安装 SDK（头文件 + libglasses_ui + CMake package）
cmake -S . -B build && cmake --build build -j
cmake --install build --prefix /opt/wanyi-sdk        # AGENT_INSTALL_SDK=ON 时

# 构建一个插件：第三方用 find_package(glasses_sdk)
cmake -S examples/hello_app -B build-hello -DCMAKE_PREFIX_PATH=/opt/wanyi-sdk
cmake --build build-hello

# 跑：--plugin 加载一个 .so，--plugin-dir 加载一个目录下所有 .so
./build/wanyi_glasses_sim --session sim/sessions/hud_apps.tar \
    --plugin build-hello/libhello_app.so --view --open

# 进程应用：--app 一个程序，--app-dir 一个目录下所有可执行文件（--app-camera 授相机）
./build/wanyi_glasses_sim --session sim/sessions/hud_apps.tar \
    --app ./build-core/test_process_app
```

仓库内的例子默认走免安装路径（`-DWANYI_SDK_ROOT=<wanyi 构建目录>`，头文件取自源码树、
链接构建目录里的 `libglasses_ui.so`），所以不装 SDK 也能构建；`find_package(glasses_sdk)`
找到已安装的包时优先用它。SDK 的 CMake package 在 `lib/cmake/glasses_sdk/`，导出
`glasses_sdk::sdk`（接口目标：staged 头文件目录 + 链接 `glasses_sdk::glasses_ui`）。

加载器在 `sim/glasses/plugin_loader.{hpp,cpp}`：`load_plugin()` 加载单个 `.so`，`load_plugins_dir()` 加载目录下全部（按名排序，确定性）。回归测试在 `tests/glasses_sim_tests.cpp::test_plugin_loader`（插件是 `tests/test_plugin.cpp`，编成 `.so` 由测试 `dlopen`，验证整条链：SDK 头 → 插件 `.so` → 宿主加载 → 应用运行）。

**边界**：插件模型目前只在模拟器上验证（开发 + 运行代理）。"跑到真眼镜上"= 用真 SoC 的工具链交叉编译同一份应用代码 + 固件侧的应用宿主做同样的 `dlopen` + 注册；仓库里还没有真眼镜的交叉编译目标（`docs/porting.md` §6）。

**`.so` 只是开发模式，不是第三方部署模型**：`dlopen` 的插件和宿主同进程、同地址空间，应用能绕开 `SocContext` 直接读配对密钥、发网络包、拖死设备。第三方分发要走**应用宿主 + 进程隔离**：一个应用一个进程，`SocContext` 变成服务端 + IPC 客户端，宿主管配额、焦点和能力授权。完整设计（IPC 帧、共享内存相机帧、卡片序列化、seccomp/Landlock、签名、MCU 侧的声明式规则）见 [app-host.md](app-host.md)。

**第一步已经落地**（`sim/glasses/app_host.*`、`platform/glasses_ui/card_frame.*`）：生命周期（前台/冻结/淘汰）、有界状态和卡片边界都是真的，只是两端还在一个进程里。插件只要声明 `wants_lifecycle()` 就能用上——测试里 `test_archery_hosted` 跑的就是射箭游戏作为托管应用的完整路径。

**第二步也落地了：一个真的进程边界**（`sim/glasses/app_process.*`、`app_client.*`、`app_ipc.*`）。`AppProcess` 仍然是一个 `SocApp`，宿主对它的焦点/冻结/淘汰逻辑一行没变；但它现在是 `fork/exec` 出来的独立程序，中间只有 `socketpair`（fd 3，`SOCK_SEQPACKET`，消息帧 `u32 length | u16 type | u16 flags | payload`）和一条相机 `memfd` 环（fd 4）。应用侧只链接 `glasses_app_client`（运行时 + `glasses_ui`），不链接模拟器——这是边界真实的结构性证明。写一个进程应用就是：

```cpp
#include <glasses/app.hpp>
#include "app_client.hpp"        // run_app_process()

class MyApp final : public agent::glasses::SocApp {
    const char* name() const override { return "我的应用"; }
    // 进程模式：冻结时不能被问，所以启动时声明（SocApp::describe）
    Interests describe() const override {
        Interests out;
        out.reasons = {TriggerReason::touch};
        out.launch_words = {"我的应用"};
        return out;
    }
    void on_tick(SimTime now, SocContext& ctx) override { /* ... */ }
};

int main() { MyApp app; return run_app_process(app); }
```

同一份 `SocApp` 源码既能编成 `.so` 插件也能编成进程应用，因为两边只看公开 API。宿主侧的执行：`AppProcess::start()` 握手（`hello` 带 `grant`、`ready` 带名字与声明），每个回调是一条 `call` 等一条 `reply`，应用自己的 `SocContext` 调用（`show`/`speak`/`ask`/`show_card`/…）在同一条通道上反向发 `call`，宿主的 `serve()` 用与进程内完全相同的设备方法回答。回调超 `callback_ms`（缺省 200 ms 墙钟）就 `SIGKILL` 并计为**崩溃**（不是淘汰：不调 `on_suspend`、不进 `AppHost` 的淘汰计数、按自己的退避重启）。身份来自内核：通道打开 `SO_PASSCRED`，每条消息带 `SCM_CREDENTIALS`，宿主核对 `ready` 的发送者 pid 就是自己 fork 的那个（`SO_PEERCRED` 在 socketpair 上只会报创建者，即宿主自己）。

测试应用是 `tests/test_process_app.cpp`，覆盖在 `test_app_process_roundtrip` / `_camera_ring` / `_crash` / `_restart`：真的跨进程握手、相机字节过环、死循环被 `SIGKILL` 且**眼镜继续运行**、退避后重新拉起。

## 5. 场景脚本

```text
# 时间   命令    参数
0        scene   none
2s       scene   person 张三        # 画面里出现张三
+5s      scene   text Exit          # 相对上一行 5 秒
+3s      say     你好               # 唤醒词 + 说的话
12s      tap                        # 轻触
15s      fall                       # 跌倒（直接注入传感器事件）
18s      motion  ride 18            # IMU 仿真切到骑行，手机 GPS 18 km/h
+20s     imu_fall                   # 经 IMU 信号合成一次跌倒（失重 + 撞击）
+2s      sound   horn left_back 85  # 声音事件；ambient / wear / head 见 docs/sensors.md
+10s     end
```

时间可以写成 `2s`、`1500ms`、`2.5s`，或 `+3s`（相对上一行）。`scene` 的标签有 `none`、`person`、`text`、`hazard`、`hand_gesture`、`object`、`road`，后面跟的细节由中模型“读出来”（人名、文字内容等）。`road` 表示前方是道路，会被主动查看（见“主动查看道路”）；示例脚本见 `sim/sessions/nanjing_walk.tar` 的 `scenario.txt`（`make_session.sh` 生成）。

### 会话包（一次运行的全部输入）

视频、IMU、传感器、定位、导航、网络请求、通知和场景脚本可以打成一个 tar，运行时用 `--session` 一个路径加载：

```bash
./build-strict/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --view
sim/tools/make_session.sh sim/sessions/nanjing_walk.tar   # 生成示例包
```

包内是 `manifest.json` 加各份输入：视频用 H.264 裸流，定位/导航/网络/通知用 JSONL（一行一个对象，便于 diff、追加和流式记录），IMU 和传感器沿用各自的 JSON。**仿真数据只从会话包读**，没有单独的 `--video`、`--scenario`、`--imu` 等开关；`--width`、`--mcu-fps`、`--soc-fps` 仍可覆盖包里的相机参数。格式、各 JSONL 的字段和样例见 [session-bundle.md](session-bundle.md)。

## 6. 命令行

```bash
# 快速回放场景并输出报告
./build/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --fast

# 交互：输入文字＝唤醒词+说话；/scene person 张三、/wake、/tap、/swipe f|b、/fall、/status、/report、/quit
./build/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar

# 视频 + 浏览器查看器（SoC 5 fps）
./build-strict/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --soc-fps 5 --view --open

# 与手机互联（手机：设置 → AI 眼镜，输入配对码）；复杂问题交给手机 Agent
./build/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --phone --pair-code 246802

# SoC 直连云端大模型（不经过手机）；--prefer cloud 时云端优先
ANTHROPIC_API_KEY=… ./build/wanyi_glasses_sim --cloud claude
OPENAI_API_KEY=… ./build/wanyi_glasses_sim --cloud openai --cloud-url https://api.deepseek.com/v1 --cloud-model deepseek-chat
```

会话包：`--session FILE.tar`（必需，见 [session-bundle.md](session-bundle.md)）。相机覆盖：`--once`、`--width`、`--mcu-fps`（默认 1）、`--soc-fps`（默认 10）。查看器：`--view [端口]`、`--open`；原生窗口：`--window`、`--font`、`--shot 秒:文件`（这些都不能和 `--fast` 同时用）。真实模型：`--mcu generic|n6`、`--mcu-model`、`--mcu-model-ms`、`--mcu-threshold`、`--soc-model`、`--ocr-dir`、`--ocr-ignore x0,y0,x1,y1`、`--soc-vlm [URL]`、`--soc-vlm-dir`、`--llama-server`、`--soc-vlm-vit-ms`、`--soc-vlm-prefill-tps`、`--soc-vlm-tps`、`--soc-vlm-watch`、`--panel FILE.json`（微显示光机，见 [hud-ui.md](hud-ui.md)）、`--phone-sim FILE.json`（或用包内的 `phone` 成员）、`--notify-rules FILE.json`（或用包内的 `notify_rules` 成员）。循环：`--loop [N]` 把整个会话反复回放（不给 N 就无限循环），每一轮重建模拟器，虚拟时钟和所有节点从零开始，视频从头播；`/quit` 或关闭页面结束。`--fast` 不能和 `--loop` 同用。其他选项：`--seed N`（随机种子）、`--until 秒`、`--speed N`、`--no-apps`（不装示例应用）、`--port`、`--no-mdns`、`--name`、`--state 目录`。

## 7. 走向真机

| 模拟器里的部分 | 真机上替换成 |
| --- | --- |
| `SimTinyModel` / `VisionTinyModel` | STM32N6 上由 ST Edge AI Core 编译的同一个 int8 模型（Neural-ART NPU），输入是 ISP 的 NN 通路 |
| `SimSceneModel`、`SimLocalLlm`（或 `--soc-vlm` 的 llama.cpp） | SoC 上的中等视觉模型和 InternVL3.5-1B（QAIRT 编译，只在 NPU 上运行） |
| `IPanel`（`MicroLedPanel` 是参考光机驱动） | 另一颗光机的驱动：`--panel` 给出尺寸和功耗，或用 `set_panel()` 换一个 `IPanel` 实现 |
| `ICamera`（`MipiCamera` 是参考实现，`VideoFileSource` 是其像素来源） | 真实传感器：SoC 侧 V4L2，MCU 侧 DCMI/CSI 驱动；实现 `ICamera`，用 `set_camera()` 换掉 |
| `IIpcLink`（`IpcLink` 是模拟 UART，`SharedMemoryIpc` 是共享内存信箱） | UART/SPI 驱动：实现 `IIpcLink` 的五个方法，用 `set_ipc_link()` 换掉模拟链路；帧格式（`encode_ipc` / `decode_ipc`）不变，MCU 侧没有 JSON、没有堆分配。共享内存只属于 MCU 与 SoC 同芯片的方案：现在 N6 与 AR1 是两颗独立芯片，物理上只能走 UART/SPI |
| `McuNode` 的各个“任务” | FreeRTOS 任务和队列（帧队列深度 2、传感器队列深度 8），`McuSkill` 原样编译 |
| SoC 电源状态 | 真实的挂起/恢复（suspend-to-RAM）与 GPIO 唤醒线 |
| `ISpeaker`（`Speaker` 是参考实现） | 真实音频通路：实现 `ISpeaker`，用 `set_speaker()` 换掉 |
| `IHaptics`（`HapticMotor` 是参考实现，`DetachedHaptics` 是没装马达） | 真实马达驱动；设计里没有这颗件（[bom.md](bom.md)），代码已有的振动调用按插件建模，`set_haptics()` 换实现 |
| `link::IPhoneLink`（`AncsGattPhone` 是模拟 iPhone） | 手机侧链路的另一个实现（桥接真机、回放日志）：实现 `IPhoneLink`，用 `set_phone_link()` 换掉；会话（`AncsSession`）和通知中心不变 |
| 手机、云端 | 已有的 `platform/link`（局域网链路）与 curl 版 Claude / OpenAI 兼容引擎 |

## 8. 当前限制

- 默认模型是模拟的：读取场景脚本或页面标注给出的“真值”（带漏检、误检）。人、车辆和其他物体、危险（车辆近在前方）、文字都可以换成真实模型（`--mcu-model`、`--soc-model`、`--ocr-dir`）；认脸、手势、非车辆类危险仍依赖标注。
- 视频解码依赖 ffmpeg 命令行工具；查看器只监听本机。
- 语音只模拟了唤醒词和识别结果，没有音频流；SoC 休眠时与手机的连接视为保持（相当于 Wi-Fi 唤醒）。
- MCU 部分目前编译为主机 C++，还没有用 FreeRTOS 工具链交叉编译；`McuNode` 内部使用了 `std::deque` 和 `AgentCore` 的验证存储，移植时要换成静态队列和裁剪过的存储。
- 功耗数值是典型量级，不是任何具体芯片的实测值。
