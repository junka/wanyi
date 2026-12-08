# 会话包（session bundle）：一次仿真运行的全部输入

一次运行的输入有视频、IMU、传感器、定位、导航、网络、通知和场景脚本，格式各不相同。会话包把它们收成一个 tar，运行时只要一个路径；**仿真数据只从这里读**，没有逐项的命令行开关，模型里也没有内置的菜单或演示路线：

```bash
./build-strict/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --view
```

同一个包在宿主机、CI 和手机端构建里都能重放，也让“录一段真实数据再回放”成为一条明确的流程。

## 1. 包的结构

```
session.tar
  manifest.json        这次会话：时长、相机、各输入的名字
  camera.h264          相机视频，H.264 Annex-B（ffmpeg 直接读裸流）
  imu.json             6 轴 IMU 时间线（imu.hpp 的格式）
  sensors.json         传感器插件（sensors.hpp）
  location.jsonl       手机定位：GPS、地点、运动方式，一行一个位置点
  navigation.jsonl     手机地图 App 发来的路线和位置修正
  network.jsonl        手机与互联网的交易（菜单、订单确认）
  notifications.jsonl  ANCS 通知和来电，一行一个事件
  scenario.txt         用户自己做了什么（场景脚本）
  notify_rules.json    （可选）通知过滤规则
  phone.json           （可选）仿真手机的日历 / 提醒 / 联系人
```

除 `manifest.json` 外每一个成员都可以缺（manifest 只能点名包内存在的成员）。成员路径必须相对、不能包含 `..` 或绝对路径：加载时直接读内存，从不把压缩包写到磁盘，视频和场景脚本写到临时目录、退出时删掉。

### manifest.json

```json
{
  "version": 1,
  "name": "南京东路晚高峰",
  "duration_s": 60,
  "seed": 1,
  "camera": {"fps": 30, "mcu_fps": 1, "soc_fps": 10, "width": 640},
  "video": "camera.h264",
  "imu": "imu.json",
  "sensors": "sensors.json",
  "location": "location.jsonl",
  "navigation": "navigation.jsonl",
  "network": "network.jsonl",
  "notifications": "notifications.jsonl",
  "scenario": "scenario.txt"
}
```

- `duration_s`：主循环跑到这里停（`--until` 仍可覆盖）。
- `camera`：决定 MCU/SoC 的取帧率和宽度；命令行 `--width/--mcu-fps/--soc-fps` 可以覆盖。
- 每个路径对应一个成员名；列出但不在包里会直接报错。
- 想换一段视频或场景，重新打一个包（`SESSION_VIDEO=… make_session.sh`），不再有 `--video`/`--scenario` 这类开关。
- 可选的配置成员：`notify_rules`（通知过滤规则）和 `phone`（仿真手机的日历/提醒/联系人）；`--notify-rules`、`--phone-sim`、`--phone` 仍可覆盖它们。

## 2. 各输入的数据格式

### 视频 `camera.h264`

原始 Annex-B H.264，没有容器。用 ffmpeg 解码一次，同一帧分给 MCU（1 fps、可选 NN 方形输入）和 SoC（10 fps）。模拟器用 `-stream_loop -1` 循环播放。

也可以直接放 mp4 等任意 ffmpeg 能读的格式，manifest 里写对应的成员名；裸 H.264 只是省掉容器、让包更小。

### IMU `imu.json`

沿用 `imu.hpp` 的格式：`rate_hz`、`segments`（按时段的运动方式，可带 `speed_kmh`）、`samples`（录制的 6 轴采样）、`falls`、`wear`、`sounds`、`ambient`、`head`。示例见 `sim/tools/make_session.sh` 生成的 `imu.json`。

### 传感器 `sensors.json`

沿用 `sensors.hpp` 的格式：`{"sensors":[{"kind":"temperature",...,"timeline":[...]}]}`。示例见 `sim/tools/make_session.sh` 生成的 `sensors.json`。

### 定位 `location.jsonl`

一行一个位置点，每行只改它点名的字段，从它的时间起生效（和 `phone_sim.hpp` 的时间线同一个语义）。`t` 单位是秒：

```json
{"t":0,"lat":31.2367,"lon":121.4805,"accuracy_m":15,
 "place":"南京东路步行街","category":"商业街","locality":"上海市黄浦区",
 "country":"中国","activity":"walking","activity_confidence":80,
 "speed_kmh":4,"course_deg":90,"pressure_kpa":101.2,"altitude_change_m":0,
 "local_time":"周五 18:40","battery":76}
```

它喂的是和真实手机同一个 `IPhoneSensors`（`phone_context.hpp`），所以眼镜委托给手机/云端的 prompt 里会带上真实的地点、速度、朝向。只有定位、没有 `--phone-sim` 时，模拟器会自己套一个手机上下文引擎。

也接受 **GPX** 轨迹（测绘和运动 App 的通用格式）：`<trkpt lat=".." lon=".."><time>..</time></trkpt>`，从第一个点的时间起算。

### 导航 `navigation.jsonl`

三种行，`t` 单位是秒：

```json
{"t":0,"type":"route","dest":"外婆家",
 "steps":[["straight",0,"南京东路"],["right",120,"河南中路"],["arrive",60,"外婆家"]],
 "line":[0,0,2,60,0,120,45,122,90,120],
 "pois":[["外婆家",90,120],["地铁 2 号线",-30,100]]}
{"t":5,"type":"fix","x":16,"y":8,"heading":80,"speed_kmh":4.2}
{"t":55,"type":"guide","turn":"arrive","meters":40,"street":"外婆家",
 "remain_meters":40,"remain_seconds":36,"dest":"外婆家","active":true}
```

- `route`：手机计算好的路线，由 App 在“导航到外婆家”时取用（`phone_route`）；不带 `"start":true` 时它本身不启动导航。`line` 是 x,y 对（米，东/北），也可以给 `origin` + `line_latlon`，加载时转成局部坐标。
- `fix`：手机 GPS 的位置修正，MCU 在两次修正之间自行推算。
- `guide`：没有路线线、只有转弯提示（另一款地图 App 的播报转录）。

包里有 `navigation.jsonl` 时，回放的 route/fix/guide 就是这次运行的手机；没有时，模拟器用进程内的真实 `phone_maps` 会话（mock provider + GPS 步行者，见 [phone-tools.md](phone-tools.md) 的模拟器一节）来规划和驱动导航——说“导航到 X”就走这套，不再有内置的演示路线。两者不同时驱动，避免两条“手机”互抢路线。

### 网络 `network.jsonl`

手机和互联网之间的交易，按 URL 查最近的记录：

```json
{"t":0,"method":"GET","url":"wanyi-menu://外婆家?table=12","status":200,
 "body":{"shop":"外婆家","table":"12 号桌","items":[["茶香鸡",48],["西湖醋鱼",68],["米饭",3]]}}
{"t":0,"method":"POST","url":"wanyi-order://外婆家","status":200,
 "body":{"order_id":"A1037","wait_minutes":12}}
```

App 用 `SocContext::lookup_app(url)` 查，菜单就是从这里来的。查不到时退回模拟器自带的固定菜单。同一个 URL 有多条时，时间不晚于当前的那条最晚记录生效；查询串不同但同一页面也能匹配。

### 通知 `notifications.jsonl`

一行一个事件，`t` 单位是秒。加载时转成场景步骤，走和真实 ANCS 同一条过滤/提醒路径：

```json
{"t":2,"type":"notify","app":"com.tencent.xin","category":"social","title":"张三","message":"晚上一起吃饭吗"}
{"t":8,"type":"call","name":"妈妈","seconds":7,"answered":false}
{"t":30,"type":"clock","time":"23:30"}
{"t":32,"type":"wear","worn":false}
```

### 场景 `scenario.txt`

用户自己做的事，沿用 `scenario.hpp` 的脚本格式（`2s scene person 张三`、`tap`、`say 导航到外婆家`……）。和通知文件合并后按时间排序。

## 3. 循环回放

```bash
# 无限循环（每一轮虚拟时间从 0 开始），按 /quit 或关页面结束
./build-strict/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --loop --view

# 回放 3 轮
./build-strict/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --loop 3 --view

# 每轮只跑 20 秒，循环 5 次
./build-strict/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --loop 5 --until 20
```

每一轮重建模拟器（MCU/SoC、电源、屏幕、相机都重新开始），但已加载的 ONNX 模型、llama-server、查看器保留，不重复加载。`--fast` 只跑一轮，不能和 `--loop` 同用。

## 4. 生成示例包

```bash
sim/tools/make_session.sh sim/sessions/nanjing_walk.tar               # 默认示例
sim/tools/make_session.sh sim/sessions/hud_apps.tar hud_apps          # 界面演示
sim/tools/make_session.sh sim/sessions/run_hud.tar run_hud            # 跑步屏
sim/tools/make_session.sh sim/sessions/sensors.tar sensors            # 传感器命令
sim/tools/make_session.sh sim/sessions/pov_taps.tar pov_taps          # 第一视角轻触
sim/tools/make_session.sh sim/sessions/road_watch.tar road_watch      # 道路主动查看（无轻触）

./build-strict/wanyi_glasses_sim --session sim/sessions/nanjing_walk.tar --view
```

脚本按会话名选场景脚本和时长，用 ffmpeg 合成对应长度的 640×360 视频（`SESSION_VIDEO=/path/to/clip.mp4` 可换成录制的片段），写出 IMU、传感器、定位、导航、网络、通知、场景和两份配置，打成 tar。生成的包在 `sim/sessions/`（已 gitignore，不提交）。

相机画面默认用一段**真实的城市公园第一视角步行**素材（有步道、林荫、道路、车辆和行人过斑马线），由 `sim/tools/fetch_session_video.sh` 下载并裁成 640×360：

```bash
sim/tools/fetch_session_video.sh          # 写到 sim/media/street_walk.mp4（约 10 MB）
sim/tools/make_session.sh sim/sessions/nanjing_walk.tar
```

素材来自 [samplelib.com](https://samplelib.com/sample-mp4.html)，作者原创、无许可限制；下载的文件不进仓库（`sim/media/.gitignore`）。没有下载时退回合成测试图，功能不变。想用自己录的片段，`SESSION_VIDEO=/path/to/clip.mp4` 覆盖。

## 5. 实现

- `sim/glasses/session_bundle.{hpp,cpp}`：读 tar（ustar，支持 GNU 长文件名和 pax 头），校验 manifest 和成员路径。
- `sim/glasses/location_replay.{hpp,cpp}`：location.jsonl / GPX -> `IPhoneSensors`。
- `sim/glasses/navigation_replay.{hpp,cpp}`：navigation.jsonl -> 路线、fix、guide。
- `sim/glasses/app_network.{hpp,cpp}`：network.jsonl -> 按 URL 和时间的查表。
- `app/glasses_sim.cpp`：`--session` 加载，通知转场景步骤，其余各自接到对应开关。
- 配置类输入仍可单独给：`--phone-sim`、`--notify-rules`、`--panel`；它们不随数据走，也可以用上面说的 bundle 成员。
