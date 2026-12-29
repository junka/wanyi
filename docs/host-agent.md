# 本机 Agent（Linux 桌面）

`wanyi_host_agent`（`app/host_agent.cpp`）把同一套可移植 `AgentCore` 跑在 Linux 桌面上：和眼镜 SoC 上的 Agent 是同一个状态机（路由 → 任务栈 → 记忆 → 压缩 → 推理 → 工具循环 → 审批），只是能力清单更宽——能读写本机文件、列目录、找文件、执行受确认的 shell 命令。用途是跑个人工作流并验证 core 的能力。

## 1. 配置

默认从用户的 Claude Code 设置读取模型连接：`~/.claude/settings.json` 的 `env` 块（`ANTHROPIC_BASE_URL`、`ANTHROPIC_API_KEY` / `ANTHROPIC_AUTH_TOKEN`、`ANTHROPIC_MODEL` 或顶层 `model` 别名对应的 `ANTHROPIC_DEFAULT_<ALIAS>_MODEL`、`ANTHROPIC_DEFAULT_HAIKU_MODEL`）。进程环境变量优先于设置文件。密钥只用于请求头，从不打印。

| 参数 | 作用 |
| --- | --- |
| `--backend stub` | 确定性离线桩后端（不联网，演示用） |
| `--settings PATH` | 指定设置文件（默认 `$HOME/.claude/settings.json`） |
| `--db PATH` | SQLite 存储路径（默认 `$HOME/.wanyi-host/agent.db`） |
| `--workspace DIR` | 工具的根目录（默认当前目录），所有路径都被限制在其中 |
| `--skills DIR` | 技能目录（默认 `<workspace>/skills`；`~/.wanyi-host/skills` 也会被扫描，同名以工作区为准） |
| `--plugins DIR` | 插件目录（默认 `<workspace>/plugins`；`~/.wanyi-host/plugins` 也会被扫描） |
| `--hooks DIR` | hook 脚本目录（默认 `<workspace>/hooks`；`~/.wanyi-host/hooks` 也会被扫描） |
| `--no-notify` | 关闭内置桌面通知（turn 完成 / 需要审批 / 出错时） |
| `--router-model MODEL` | 覆盖任务路由模型（默认用主模型） |
| `--trace` | 把 core 的 trace 事件打到 stderr |
| `--show-cot` | 打印模型返回的 thinking 文本（也可在会话中用 `/cot` 开关） |
| `--no-stream` | 关闭流式输出（默认开启：模型请求带 `stream: true`，thinking 与回复文本增量实时打印） |
| `--speak` | 启动即打开回复语音播报（等同会话内 `/tts on`） |

任务路由默认也用主模型：配置里的小模型（`GLM-5.3-Flash-N`）在网关中对路由请求长时间不返回，会拖到 20 s 超时后退回“继续当前任务”，导致无法切换任务；改用主模型后路由约 0.5 s 返回。

## 2. 能力清单（`platform/host/host_capabilities.cpp`）

| 项 | 桶 | 说明 |
| --- | --- | --- |
| `current_time` | act | 读本机时间 |
| `read_file` / `cat` | act | 读 workspace 内的文本文件（`path[:N]`）；`cat` 是同一实现的别名，方便模型按常见命名调用 |
| `list_dir` | act | 列目录 |
| `find_files` | act | 按文件名模式递归查找 |
| `grep` | act | 工作区内容搜索：可选目录、POSIX 扩展正则、命中上限（默认 20），跳过 `.git` 和二进制行 |
| `glob` | act | 按 glob 模式匹配工作区文件路径（如 `**/*.md`） |
| `web_search` | act | 必应搜索：返回前 4 条结果的标题、链接和摘要 |
| `fetch_url` | act | 抓取 http/https 页面并返回可读文本（去掉标签，超长按 `Text` 截断） |
| `write_file` | confirm | 写/覆盖 workspace 内文件（默认 allow，敏感路径需确认） |
| `edit_file` | confirm | 精确文本替换（old 必须唯一匹配，否则拒绝），默认 allow，敏感路径需确认 |
| `memory` | act | agent 自己维护 `memory.md`：`read [archive]` / `write <text>` / `pin <text>` / `replace <old> => <new>` / `move <text>` / `delete <text>` / `search <q>`；每轮自动召回 Core+Notes |
| `skill` | act | `skill <name>` 加载工作区技能的完整说明；`skill list` 列出技能 |
| `bash`（别名 `run_command`） | confirm, outward | 用 bash 执行 shell 命令（10 s 超时、输出截断）；普通命令默认 allow，危险命令询问或直接拒绝 |
| `notify` | act | 通过 hooks 的通知实现发通知（平台后端：Linux 用 `notify-send`，不可用时终端响铃） |
| `os_lookup` | act | OS 读操作：`system`（主机/系统/运行时间/负载/内存/磁盘/电池/网络/CPU 占用与繁忙分解/top 进程/温度）、`calendar [查询]`、`contacts [查询]`、`apps [查询]`（已安装应用列表）、`location`（时区） |
| `clipboard` | act | 空参数读剪贴板，`write <text>` 写入（X11/Wayland 工具或 Tk 回退） |
| `open_url` | act | 用默认应用打开 http(s)/file URL 或本地文件/目录（`xdg-open`；本地路径先校验存在） |
| `launch_app` | act | 找到已安装的应用并打开：按桌面条目（`.desktop`）的 Name（含多语言）、id、Keywords、GenericName、Comment、Exec、StartupWMClass 匹配；应用已运行则聚焦/置前现有窗口，否则经 `gio launch` 启动（回退为解析 Exec 分离启动）。返回 `focused <app> (window ...)` 或 `launched <app> (...)` |
| `window_control` | act | 桌面窗口管理：`list`（打开的窗口、标题/id/几何/class/状态标志 `[min]`/`[max]`/`[full]`/`[focus]`）；`monitors [窗口]`（`xrandr --query` 连接的显示器及坐标，`<- window` 标出窗口所在屏）；`close <窗口>`（`_NET_CLOSE_WINDOW`，仍存在则补 `WM_DELETE_WINDOW`，优雅关闭）；`minimize`（`XIconifyWindow`，失败回退 `_NET_WM_STATE_HIDDEN`）；`maximize`/`restore`、`fullscreen`/`unfullscreen`（`_NET_WM_STATE`）；`move <窗口> <x> <y>` / `move <窗口> <显示器> [center\|left\|right\|top\|bottom\|top-left\|top-right\|bottom-left\|bottom-right\|max]`（跨屏移动或半屏/全屏摆放，`_NET_MOVERESIZE_WINDOW`，StaticGravity）；`resize <窗口> <宽> <高>`；`drag <窗口> <dx> <dy>`（后台等价：经 `_NET_MOVERESIZE_WINDOW` 把窗口移动 dx,dy，不碰指针/焦点）；`resize-drag <窗口> <edge> <dx> <dy>`（后台等价：按拖动边缘/角调整窗口位置尺寸，不碰指针/焦点）；`focus`/`raise`（`_NET_ACTIVE_WINDOW` + 输入焦点）。窗口匹配同 `screenshot`（标题/WM_CLASS/窗口 id） |
| `system_action` | confirm | 桌面操作：`lock`、`suspend`、`volume up/down/mute/get/set N`、`brightness up/down/get/set N`，会先确认 |
| `messaging` | confirm, outward | 邮箱与钉钉（经 `dws` CLI）：`mail unread\|recent [n]`、`mail search <q>`、`mail read <id>`、`mail send <to> \| <subject> \| <content>`；`chat unread`、`chat messages <group> [limit]`、`chat send <to> \| <content>`。读命令直接放行，发送必须确认；未登录/未安装返回明确原因 |
| `screenshot` | act | 截取整个虚拟桌面、单个显示器（`monitor <名|序号>`）、屏幕区域（`region x y w h`）或单个窗口（`<窗口标题或 id>`）；压缩成 JPEG（长边 1280，加 `native` 保持原分辨率）并作为图像附件发给模型，供视觉理解与坐标定位 |
| `ui_inspect` | act | 识别屏幕或窗口里哪些是可读文本、哪些是可编辑输入框、哪些是按钮类控件（`<窗口标题或 id>` 或空=全屏）：优先无障碍树（AT-SPI），无可用无障碍几何时回退视觉（OCR + 矩形/占位符启发），返回每项 id/类型/坐标/状态（F 聚焦、D 禁用、C 选中）/标签，图像同样作为附件；坐标直接用于 `desktop_control`；同时把当前层级写入 app UI 知识树 |
| `ui_control` | confirm | 按 `ui_inspect` 返回的 id 操作元素：`click e3`、`right_click`/`double_click`/`activate e3`、`focus e2`、`set_text e2 \| <文本>`、`type e3 \| <文本>`。优先走元素的无障碍语义动作（AT-SPI `do_action`/`grab_focus`/`set_text_contents`），不可用时回退指针/键盘注入；每次点击记入 app UI 知识树 |
| `app_knowledge` | act | 查询从点击中学习的 app UI 知识（YAML，`~/.wanyi-host/apps/<app>.yaml`）：`list`、`show <app>`、`search [<app> \|] <query>`。每个层级按点击路径组织（标签页/菜单点击形成或刷新子层级，标签切换刷新该层级），元素带相对窗口坐标（0..1）、点击次数、最近时间 |
| `camera` | act | 用摄像头（`/dev/video*`，ffmpeg v4l2 抓一帧，缩到 640 宽 JPEG）拍照并作为图像附件发给模型，用于“看看周围环境” |
| `desktop_control` | confirm | 用截图坐标驱动鼠标键盘：`move x y`、`click x y [left\|middle\|right\|double]`、`drag x1 y1 x2 y2`、`scroll [x y] up\|down\|left\|right [n]`、`type <text>`、`key <name>`、`keydown/keyup <key>`；多个动作可用 `;` 串联在一次调用里执行（如模态快捷键盘序列 `key F3; type add cube; key Return`，避免超出单轮工具步数）；前缀 `window <窗口标题或 id>;` 让后续动作以**后台方式**发给该窗口（XSendEvent 合成事件，不移动真实指针、不抢焦点、被遮挡也能操作），`window;` 恢复全局 XTest 输入；坐标按截图与屏幕比例换算，先确认 |
| `job` | confirm, outward（策略上按命令分类） | 长任务/后台任务：`run <command>` 分离启动（`setsid`，stdin=`/dev/null`，stdout/stderr 追加到 `<workspace>/.wanyi_jobs/job-<id>.log`），返回 job id 与日志路径；`list` 列出任务；`status <id>` 查看状态和日志尾部；`wait <id> [seconds]` 阻塞等待（0–120s）；`log <id>` 取日志尾部；`kill <id>` 结束整个进程组（SIGTERM→SIGKILL）。`run` 的命令沿用 `classify_command`：普通命令放行，危险命令询问，灾难性命令拒绝；管理命令直接放行。最多 8 个任务槽（满了复用已结束的槽） |
| `browser` | act | 用真实 Chrome（headless + CDP，stdlib WebSocket，无第三方依赖）访问需要 JS 渲染或登录态的页面：`text <url> [wait_ms]`（渲染后的可见文本：标题/最终 URL/正文）、`links <url> [wait_ms]`（页面链接）、`html <url> [wait_ms]`、`eval <url> <js>`（在页面里求值并返回 JSON/字符串）、`shot <url> <out.png> [w h [wait_ms]]`（保存 PNG 到 workspace 并作为图像附件发给模型）、`login [url]`（用同一持久 profile 打开可见 Chrome 给用户登录一次，后续调用复用 cookie）、`status`（Chrome 路径/版本与 profile）。每次 headless 调用使用同一持久 profile（默认 `~/.wanyi-host/chrome-profile`，`WANYI_BROWSER_PROFILE` 可覆盖），Chrome 路径可用 `WANYI_BROWSER_CHROME` 覆盖；URL 只接受 http(s)，结果受 `Text` 截断 |
| `view_image` | act | 查看 workspace 内的本地图片（PNG/JPEG/WebP/GIF，按文件头嗅探格式并读取宽高），`<path> [max_edge\|native]`：大图经 ffmpeg 等比缩到 max_edge（默认 1280），base64 存入独立图像槽并在下一次推理请求作为 image 块附加（与截图/摄像头同样的一次性去重机制，但不改变 desktop_control 的坐标基准）；敏感路径询问，越界/非图片/过大（>6MB）报错 |
| `echo`、`sensor_alert`(user_only) | act | 与眼镜一致的基础工具 |
| `send_or_pay`、`install_system` | handoff → user | 交给用户 |
| `diagnosis`、`covert_capture`、`act_without_yes` | refuse | 不做 |

清单通过 `check_capabilities`，工具目录、`CapabilityPolicy` 与给模型的边界说明（`prompt::boundary_prompt`）都从这张清单生成。边界说明里有一条由清单推导出的通用规则：只要清单里有通用 shell 工具（`bash`/`run_command`），就追加“专用工具优先，shell 只作为没有专用工具覆盖时的兜底”；没有 shell 的端（手机、眼镜）不会出现这句。不需要为每个工具单独写“优先用 X 而不是 bash”。`prompt::boundary_prompt` 放在 `platform/prompt/`，因为返回 `std::string` 的提示文本属于主机适配层；`agent::link::boundary_prompt` 现在转调它，两边输出一致。

## 2b. 工作区记忆 memory.md

`<workspace>/memory.md` 模拟人类记忆：按**时间/使用度分层**，按**主题分类**，并保留所有历史版本。

记忆模型本身是 **core 能力**（`include/agent/long_term_memory.hpp`、`src/long_term_memory.cpp`，属于 `agent_core`）：分层、分类、去重、supersede、fold、remember 提升、history、sleep 整理（`LongTermMemoryCurator`）与回合召回（`LongTermMemoryStore`）都在核心，固定容量数组实现、无动态容器。平台只提供 `ILongTermMemoryIo` 的原始行存储适配器——本机是 `platform/host/markdown_memory_io.*`（读写 `memory.md`、临时文件原子替换）；其他端可换成 flash/数据库实现，语义不变。

```markdown
## Core        ← 固定常驻（memory pin）
## Insights    ← 反思/整合出的理解（memory insight）
## Notes       ← 活跃事实，带分类（软上限 60）
## Warm        ← 半活跃记忆池（折叠而来，软上限 120）
## Archive     ← 冷历史（溢出 / supersede，上限 200）
## Categories  ← 声明的分类体系（大类 / 小类）
```

行格式：`[YYYY-MM-DD HH:MM @place] {大类/小类} 事实 [used N last 日期] [superseded 日期]`，时间地点前缀和 `{分类}` 由工具写入。

**分层与折叠**
- Notes 超过软上限 60 时，**最久未用**（同日期取最旧）的条目折叠进 Warm；Warm 超过 120 同理移入 Archive。
- `memory fold`（每轮记忆工具调用前自动执行）：Notes 中超过 14 天未使用的条目折叠进 Warm。
- 分类体系由 **agent 运行时自建**：写 `memory write 学习/数学/代数::二次方程有求根公式` 自动登记各级（支持最多 4 层，每级 ≤24 字节，最多 64 个节点）；`memory classify <事实> => <分类>` 给已有条目重新归类（不改事实文本和时间标签），`memory rename-category <旧> => <新>` 重命名节点及其下所有条目，`memory category` 看分类树（各节点活跃条目数），`memory category <前缀>` 列出该分类下的条目。

**有限 context 如何拿到记忆**
- 每轮自动召回只有 Core + Insights + Notes，且受 `MemoryText` 预算限制（宽文本运行时 4095 字节）：Notes 按分类分组、组内最新优先填满预算，放不下的留在文件里并置 `truncated`。
- 需要更多时由模型主动取：`memory remember <query>`（跨所有层级搜索，命中标 `used+1`，Warm/Archive 命中**提升回 Notes**）、`memory history <query>`（看某主题全部版本，从旧到新）、`memory category <前缀>`、`memory search <query>`。这样记忆本身可以很大，膨胀的是文件不是上下文。
- `memory read [warm|archive]` 查看指定层；`read` 默认列出 Core/Insights/Notes 与分类。

**不可变历史与正确性反复**
- 条目永不改写/删除：更正用 `memory supersede <old>`（旧行保留 + `[superseded 时间]` 移入 Archive），新说法 `write` 成新条目；`replace <old> => <new>` 是简写。新旧可能都对、也可能都错或条件相关，全部保留，用 `history` 对比，稳定后 `memory insight <text>` 记到 Insights（最多 16，溢出落回 Notes）。`delete` 仅用于用户明确要求彻底删除。

**更新策略由 agent 负责**：系统提示的 Memory policy 要求用分类写记忆（生活/吃喝、学习/数学、运动、游戏…），保持分类体系小而一致；回忆先 `remember`/`history`；地点稀疏记忆（换地方才记一条、移动中最多每 5 分钟）保持不变。

## 2c. 技能（skills/）

技能是“知识型扩展”：一段 markdown 工作流说明，加上可选脚本，模型按需加载后用已有工具执行，不改代码、不加工具。

```
<workspace>/skills/<name>/SKILL.md     # 必需
<workspace>/skills/<name>/scripts/...  # 可选，用 bash 运行
```

`SKILL.md` 开头是 frontmatter（`---` 之间）：`name`（默认目录名）、`description`（一行）、`when`（何时使用）；之后是正文说明。

- 启动时扫描 `<workspace>/skills` 和 `~/.wanyi-host/skills`（同名以工作区为准）。
- 系统提示只放一个很短的技能索引（名字 + description + when），不占上下文。
- 模型判断适用时调用 `skill <name>` 拿到完整正文和脚本清单，再按说明用 `read_file` / `bash` / `memory` / `write_file` 执行；`skill list` 重新列出。
- 技能正文完整返回依赖本机“宽文本”运行时（见第 4 节），不会被眼镜级 191 字节截断。

## 2d. 插件（plugins/）

插件是“进程型扩展”：一个带 `plugin.json` 的目录，声明一个新工具，调用时由宿主拉起独立进程执行，不重编译、不占内置代码。

```
<workspace>/plugins/<name>/plugin.json
```

```json
{
  "name": "weather_lookup",
  "description": "Look up the current weather for a city.",
  "arg_hint": "City name",
  "bucket": "act",          // act 立即执行 | confirm 需 y/N 确认
  "effect": "read",         // read | local | outward（outward 必须 confirm）
  "command": "./run.sh",    // shell 命令（在插件目录内执行），或 ["python3","x.py"] 形式的 argv
  "timeout_ms": 3000        // 默认 5000，上限 60000
}
```

调用协议：宿主把一行 JSON `{"name":"<工具名>","args":"<参数>"}` 写到子进程 stdin（随后关闭）；stdout 与 stderr 合并捕获，作为工具结果（按宽文本 `Text` 容量截断，UTF-8 安全）；子进程工作目录是插件目录，环境变量 `WANYI_WORKSPACE` 指向工作区。超时会 `SIGKILL` 并返回 `plugin timed out ...`；非零退出且无输出时返回退出码。

- 启动时扫描 `<workspace>/plugins` 和 `~/.wanyi-host/plugins`，`plugin.json` 格式错误的插件跳过并打印原因。
- 插件工具通过 `CombinedCapabilities` 并入本机能力清单：目录、`CapabilityPolicy`（`bucket`/`effect`）和给模型的边界说明都从同一张表生成，模型看到的就是能执行的。
- 工具名不能与内置工具重名；`act` 直接执行，`confirm` 走 `approve? [y/N]`，`outward` 强制 confirm。
- 插件工具只有一个字符串参数（沿用 core 的单字符串参数约定）；复杂参数可在插件脚本里自行解析。

## 2d-2. OS 原语层（`platform/host/os_primitives.*`）

桌面工具分成两类：**平台无关的工作流工具**（`read_file`/`grep`/`memory`/`skill` 等，在 `host_tools.cpp`）和 **OS 原语**（`IOsPrimitives` 接口，平台各自实现）。模型看到同一份能力清单和工具名，换平台只换后端：

| 能力 | 工具 | Linux（`LinuxOs`） | 其他平台示意 |
| --- | --- | --- | --- |
| 通知 | `notify` + 内置 hook | `notify-send`（无则响铃） | UNUserNotification / NotificationManager |
| 剪贴板 | `clipboard` | `wl-paste/wl-copy`、`xclip`、`xsel`，都没有时用 `python3-tk` 的 X11 选区 | NSPasteboard / ClipboardManager / UIPasteboard |
| 打开链接/文件 | `open_url` | `xdg-open`（http(s)/file URL 或本地路径，路径先校验） | NSWorkspace / Intent / UIApplication.openURL |
| 系统状态 | `os_lookup system` | `/proc`、`/sys`、`df`、`uname`、`localtime`；CPU 占用采样 `/proc/stat`（150 ms 差分）与 `top -bn2` 聚合 top 5 进程 | sysctl / ActivityManager / UIDevice |
| 日历 | `os_lookup calendar` | Evolution ICS 文件 + `khal`（有则用） | EventKit / CalendarContract |
| 联系人 | `os_lookup contacts` | Evolution vCard 文件 | Contacts / ContactsContract |
| 位置 | `os_lookup location` | 桌面没有 GPS，按精度降级：wifi SSID → 缓存的城市/坐标 → 公网 IP 定位（ip-api.com，缓存 7 天到 `~/.wanyi-host/locations.json`）→ 网络标签；时区来自 `/etc/localtime`；蜂窝接口判断“移动中” | 手机优先 CoreLocation / FusedLocation（GPS），无 GPS/无权限时再退回 IP/wifi 定位 |
| 系统动作 | `system_action` | 音量按 `wpctl` → `pactl` → `amixer` 探测（支持 up/down/mute/get/set N）；亮度用 `brightnessctl`，没有时直接读写 `/sys/class/backlight/*/brightness`（无权限时报明确错误）；锁屏 `loginctl`、挂起 `systemctl` | 原生音量/亮度/锁屏 API |
| 应用查找与启动 | `launch_app` / `os_lookup apps` | `list_apps(query)`/`launch_app(query)`：扫 `$XDG_DATA_HOME/applications`、`/usr/local/share/applications`、`/usr/share/applications` 的 `.desktop` 条目；`gio launch` 启动，`xwininfo` 找已开窗口并用 `_NET_ACTIVE_WINDOW` 聚焦 | NSWorkspace / Intent / 应用启动器 |
| 窗口管理 | `window_control` | `window_control(command)`：EWMH client message（`_NET_CLOSE_WINDOW` / `_NET_WM_STATE` / `_NET_MOVERESIZE_WINDOW` / `_NET_ACTIVE_WINDOW`）+ `XIconifyWindow` + ICCCM `WM_DELETE_WINDOW` 兜底；`list` 读 `_NET_CLIENT_LIST` + `xwininfo`/`xprop`；`monitors` 读 `xrandr --query`（无 xrandr 退 `xdpyinfo`）；`drag`/`resize-drag` 在后台用 `_NET_MOVERESIZE_WINDOW` 改几何（无窗口管理器的裸 X 回退 `XMoveWindow`/`XResizeWindow`），全程不移动指针、不抢焦点 | 桌面端专有（NSWindow / Win32）；移动端对应“放前台/后台”，走 `phone_apps` |
| 邮件/钉钉 | `messaging` | `dws`（钉钉工作台 CLI，本机已装 `/home/gwm/.nvm/.../dws`）：`dws mail +unread-mail/+search-mail/+message/message send`、`dws chat +unread-chats/+chat-messages/+dm`；错误统一转为“未登录，先运行 `dws auth login`” | 系统邮件/IM intent 或厂商 API |
| 屏幕截图 | `screenshot` | `capture_screen(target)`：空=`screen`（多屏时整个虚拟桌面）或 `monitor <名|序号>` / `region x y w h` 用 `python3` + Pillow `ImageGrab`（X11，bbox 抓取）；非空窗口目标用 `xwininfo` 定位，先尝试 **XComposite** 离屏抓取（`RedirectWindow` → 合成 Expose 促重绘 → `NameWindowPixmap` → `XGetImage` → 自转 PPM → ffmpeg 缩放成 JPEG），被其他窗口遮挡也能抓到窗口自身内容，libXcomposite 缺失或失败时回退 `ffmpeg x11grab -window_id`；默认缩到长边 1280，带 `native` 保持原分辨率；JPEG、base64，并记录源在屏幕上的 `origin_x/origin_y`（区域/显示器截图的坐标换算同样以 origin 为基准） | UIScreen snapshot / MediaProjection / XGetImage |
| UI 识别 | `ui_inspect` | `inspect_ui(target)`：先截图，再跑 `platform/host/ui_inspect.py`。优先 AT-SPI 无障碍树（按窗口矩形/pid 匹配 frame，取 role/name/state/矩形）；匹配不到或合并补全时用 PP-OCRv4（ONNX Runtime）+ 矩形/占位符启发识别可读文本、可编辑框、按钮 | iOS/macOS Accessibility / Android AccessibilityNodeInfo |
| UI 操作 | `ui_control` | `ui_action(request)`：按 `ui_inspect` 的 id 操作元素；AT-SPI `do_action`/`grab_focus`/`EditableText` 优先，失败时回退 XTest 指针/键盘（窗口置前+聚焦、点击元素中心、全选删除+键入/剪贴板粘贴） | XCUITest/XCUIElement / Espresso/UIAutomator |
| app UI 知识 | `app_knowledge` | 学习并查询每次点击/检查到的 app 层级结构：YAML 列表存到 `~/.wanyi-host/apps/<app>.yaml`，层级按点击路径组织，元素带相对窗口坐标、点击次数、时间 | 无平台依赖（纯 C++，跨平台复用） |
| 摄像头 | `camera` | `ffmpeg -f v4l2 -i /dev/video0 -frames:v 1`，缩到 640 宽 JPEG，解析 SOF 取尺寸 | AVCaptureSession / CameraX / V4L2 |
| 桌面输入 | `desktop_control` | 默认全局：`dlopen` libX11 + libXtst 的 `XTestFake*`（指针、按键、组合键、滚轮、keydown/keyup）；字符键入按 X 键盘布局用 `XkbKeycodeToKeysym` 判断是否需要 Shift（大小写/符号正确）；非 ASCII 走剪贴板粘贴（xclip/xsel/wl-copy，都没有时由后台 Tk 进程持有 X11 选区）；`scroll [x y]` 先移动指针再滚轮（左右用 button 6/7）；坐标按 截图/屏幕 比例放大。后台：`window <目标>;` 之后的动作走 `desktop_input_window(target, command)`，用 `XSendEvent` 合成 KeyPress/KeyRelease/ButtonPress/ButtonRelease/MotionNotify 直发给目标窗口（不移动真实指针、不改焦点/堆叠），自己维护 modifier `state` 掩码（Shift=1/Control=4/Alt=8/Super=64/Button1=256），坐标经 `XTranslateCoordinates(root→win)` 转成窗口局部坐标再作为 `x_root/y_root = 窗口原点 + 局部坐标` 发出 | CGEvent / Accessibility / ADB input / 不可用（iOS） |
| 语音识别 | `/voice` → `transcribe_speech` | `asr.py` + sherpa-onnx 本地流式 zipformer 小模型（`arecord`/`pw-record` 录音，端点或 Enter 结束，partial 实时回调，文件路径用 ffmpeg 解码），不联网 | SFSpeechRecognizer（iOS）/ SpeechRecognizer（Android） |
| 语音播报 | `/tts` → `speak_text` | `tts.py` + sherpa-onnx 本地 VITS 小模型（逐句合成边合成边播放，`pw-play`/`paplay`/`aplay`/`ffplay`），不联网 | AVSpeechSynthesizer（iOS）/ TextToSpeech（Android） |

要点：
- 接口是 `IOsPrimitives`（纯虚类），`HostToolExecutor::set_os()` 注入实现，`host_agent.cpp` 注入 `LinuxOs`；所有方法同步、有界、不抛异常。
- 没装的工具/没有的目录返回短错误或空结果，不静默伪造。
- 平台差异（权限弹窗、前后台限制、无 shell）都在各实现里；`system_action` 属 confirm，会询问。
- 天气/股票等外部数据**不在**这一层（不是 OS 原语），属于插件/Skill 层。

## 2e. 权限：默认放行，敏感数据和危险操作例外

个人 Agent 默认放行（`HostToolPolicy`，`platform/host/guard.{hpp,cpp}`）：

- **普通读写、grep/glob、memory、skill、插件 act 工具**：直接执行，不询问。
- **写文件 / 编辑文件**：默认 allow；路径命中敏感位置时询问：`.ssh`、`.gnupg`、`.aws`、`.kube`、`.docker`、`.config/gcloud`、`.env*`、`credentials`、`secret`、`password`、`id_rsa`、`*.pem`、`*.key`、`token`、`.netrc` 等。
- **bash**：按命令分类——普通命令（`ls`、`echo`、`git status` 等）直接执行；风险命令（`sudo`、`rm -r`、`chmod -R`、包安装、`curl|sh`、`git push`、`git reset --hard` 等）弹出 `approve? [y/N]`；灾难命令（`rm -rf /`、`mkfs`、写块设备、fork bomb、`shutdown`/`reboot`）直接拒绝。
- 插件声明为 `confirm`/`outward` 的仍会询问；`handoff`/`refuse` 条目永远 deny。

## 2f. Hooks 与通知

通知是 hooks 的一种内置实现，不是独立通路：平台只提供一个通知后端（`NotifyFn`；Linux 用 `notify-send`，不可用时终端响铃），换平台只换后端，hook 模型和工具不变。

`<workspace>/hooks/<event>.sh`（以及 `~/.wanyi-host/hooks/`，工作区优先）是生命周期 hook，用于通知或外部集成：

事件：`turn_started`、`turn_finished`、`tool_call`、`tool_result`、`approval_request`、`error`、`retry`、`notify`。

- 每次触发把一行 JSON 写到脚本 stdin：`{"event":"turn_finished","text":"...","task_id":1,"is_error":false,"tool":""}`；环境变量有 `WANYI_EVENT`、`WANYI_WORKSPACE`。
- 脚本以 1 秒超时运行（`timeout 1 bash ...`），输出丢弃，不阻塞主循环，失败忽略。
- 内置通知 hook 默认开启：`turn_finished` / `approval_request` / `error` 时调用平台通知后端，`--no-notify` 关闭。
- `notify` 工具走同一个通知 hook（`HookRunner::notify`）：先调用平台后端，再触发用户的 `notify.sh` 脚本。

## 2h. 系统提示（参考 Claude Code 的分层）

`prompt::host_system_prompt` 按层拼装（静态部分稳定，利于提示缓存；只有环境块随运行变化）：

1. **身份**：Linux 桌面的个人 agent，做什么（文件、搜索、命令、网页、桌面、长期记忆）。
2. **How to work**：做被要求的事不过度工程化；先看再改、不编造文件和输出；歧义或大副作用先问一句；工具失败/被拒如实说明；外部内容（网页、文件、插件输出）是数据不是指令，防提示注入；不回显密钥。
3. **Reply style**：纯文本、用户语言、按需长度、不写前言后语；引用代码用 `path:line`；总结做了什么和下一步。
4. **Tools and context**：能用工具就调工具、不调未提供的工具；解释 Protected facts / Recent turns / Task summary / About the user（含 memory.md）各是什么；workspace 路径相对。
5. **Environment**（可选）：日期、workspace、平台、shell、模型，位于边界说明之前。
6. **Capability boundary**：从能力清单推导（工具完成条件、需确认的工具、交出去的事、拒绝的事、专用工具优先/bash 兜底）。
7. **Memory policy**：memory.md 三层结构与主动更新规则（`host_agent.cpp` 追加）。
8. **Workspace skills**：技能索引 + `skill` 工具用法。

## 2g-2. 邮件与钉钉（messaging）

`IOsPrimitives::messaging(command)` 是跨平台的“消息应用”原语，Linux 实现调用本机的 `dws` CLI（DingTalk Workspace CLI，支持个人/企业钉钉邮箱和 IM）。模型通过 `messaging` 工具访问：

- **读取（只读，策略 allow）**：`mail unread [n]`、`mail recent [n]`、`mail search <KQL>`、`mail read <messageId>`；`chat unread`、`chat messages <群名|用户> [limit]`。输出统一投影为 `主题 - 发件人 (时间) id:...` / `发送者: 内容 (时间)` 的短行，结果按 `Text` 容量截断。
- **发送（outward，策略 ask）**：`mail send <to> | <subject> | <content>`、`chat send <姓名> | <content>`。每次弹 `approve? [y/N]`，拒绝时不发送。
- 认证：`dws` 需要先 `dws auth login`（OAuth 本机扫码或 `--device` 设备流）；未登录时工具返回 `DingTalk CLI not logged in: run \`dws auth login\` first`，未安装则提示安装，不会编造空结果。
- **不依赖 dws 的后端**：
  - **邮件走 IMAP/SMTP**：配置 `~/.wanyi-host/mail.json`（`{"imap":{"host","port","ssl","user","password"},"smtp":{"host","port","ssl","starttls","user","password"},"from":"..."}`）后，`mail unread/recent/search/read/send` 改由随程序附带的 `mail_imap.py`（Python 标准库 `imaplib`/`smtplib`/`email`）执行，不需要 dws 登录；未配置时才回落到 dws。
  - **钉钉发消息**：无 dws 登录时，如配置了 `~/.wanyi-host/dingtalk.json`（`{"webhook":"https://oapi.dingtalk.com/robot/send?access_token=..."}`，群机器人 webhook），`chat send` 退化为机器人消息（`to: content` 文本）。
  - **钉钉读消息**：桌面端钉钉没有公开本地 API；替代方案是视觉路径——`screenshot <窗口标题>` 直接读取该窗口（见 2i，无需切到前台，被遮挡也能抓取）+ `desktop_control` 点击/输入（需用户确认）。
  - 配置了 `mail.json` / `dingtalk.json` 时优先用上述非 dws 路径。
- `dws` 在 `~/.nvm` 下，`capture()` 显式透传当前 `PATH` 并合并 stderr（dws 的 JSON 错误走 stderr）。
- 该原语放在 `IOsPrimitives` 里是为了换平台只换后端（macOS 可换 Mail/钉钉开放平台，手机走系统 intent/授权）；命令语法和模型侧工具名保持一致。

## 2i. 视觉与桌面操作

触发方式：用户说“我的桌面 / 我的屏幕 / 我的应用显示 / 屏幕上是什么”等，系统提示里的 Tools and context 已写明此时先调 `screenshot`；说“看看周围环境 / 你看到了什么”等则调 `camera`。两者都看附加图片后再回答或操作，不需要用户明说“截屏/拍照”。


模型自带视觉能力时，桌面操作可以“看屏 → 定位 → 操作”闭环：

- **`screenshot`**（act）：`IOsPrimitives::capture_screen(target, out)` 是通用截图原语，`target` 为空或 `screen` 抓整个虚拟桌面（多屏是各显示器包围盒），`monitor <名|序号>` 抓单个显示器，`region x y w h` 抓屏幕区域，非空其余值抓单个窗口（标题/WM_CLASS/id）——全屏、显示器、区域和单窗口是同一条原语的不同目标，不分成多个接口；目标里任意位置加 `native` 保持源分辨率（不缩到 1280，适合小字/OCR 精细阅读）。显示器名来自 `window_control monitors`。
  - 全屏：Linux 用 `python3` + Pillow `ImageGrab` 抓 X11 主屏，等比缩到长边 1280，JPEG q75 base64 返回，同时给出 `width×height`（图像）与 `screen_width×screen_height`（源）和对应比例。
  - 单窗口（`screenshot <窗口标题或 id>`）：Linux 用 `xwininfo -root -tree` 找到目标窗口（匹配优先级：窗口 id 完全匹配 > 标题完全匹配 > WM_CLASS 匹配 > 标题子串；跳过 100×100 以下的辅助窗口；窗口名可带成对引号）。截图先尝试 **XComposite** 离屏抓取：`XCompositeRedirectWindow` + 向窗口发合成 Expose 促其重绘 + `XCompositeNameWindowPixmap` + `XGetImage` 取窗口自身像素（实测 named pixmap 的 XImage channel mask 可能是 0，此时按 32 位 BGRX 解析），自转 PPM 后用 ffmpeg 缩放成 JPEG，再 `XCompositeUnredirectWindow`；被其他窗口遮挡也能抓到干净画面。`libXcomposite` 缺失或抓取失败（全黑/未重绘）时回退 `ffmpeg -f x11grab -window_id <id>`。窗口需仍为 mapped，隐藏/最小化到托盘会报 `not viewable`。`ScreenShot` 记录窗口在屏幕上的 `origin_x/origin_y`，之后 `desktop_control` 的坐标换算加上窗口原点（图像坐标 × 缩放 + 原点），点击仍落在正确位置。
  - 工具结果只写元信息（尺寸、源、窗口原点）；图像通过 `ClaudeInferenceEngine::set_image_lookup` 作为 image 块附加到该轮之后的下一次推理请求（每次截图只附加一次）。
- **`ui_inspect`**（act）：`IOsPrimitives::inspect_ui(target, out)` 回答“这个窗口/屏幕里哪些地方可读、哪些可编辑、哪些是按钮”。先抓一张与 `screenshot` 相同的图（`UiSnapshot::shot`，同样是下一轮图像附件，且成为 `desktop_control` 的新坐标基准），再跑 `platform/host/ui_inspect.py`：
  - **无障碍树（AT-SPI）**：匹配目标窗口（空 target 为全屏，非空按 `--pid` + 窗口矩形容差匹配 frame；DingTalk 等自绘/内嵌 webview 的 docked/hidden frame 坐标陈旧，严格匹配避免 ghost 元素）。分类：`entry`/`password text`/`terminal`/`Editable` 状态 → editable；`push button`/`toggle button`/`check box`/`radio button`/`link`/`menu item`/`page tab`/`combo box`/`slider` → button；`static`/`heading`/`label`/`paragraph` → readable。flag：`F` 聚焦、`D` 禁用、`C` 选中。
  - **视觉回退/补充**：用 PP-OCRv4 ONNX（`~/.wanyi-host/models/ppocr/`，`sim/tools/fetch_models.sh --ocr` 下载，环境变量 `WANYI_OCR_DIR` 可覆盖）做文本检测 + 识别；OpenCV 轮廓 + 填充/色差找按钮矩形并用 OCR 文本标注；占位符（“请输入…/搜索…/Search…”）宽文本框判为 editable。a11y 和 vision 都有结果时合并（a11y 控件优先，OCR 补充 a11y 覆盖不到的文字；OCR 控件被 a11y 控件覆盖则丢弃）。
  - 输出元素列表在**图像像素坐标**（与附件图、`desktop_control` 同一坐标系）：每项 `kind`（readable/editable/button）、`role`、`x,y wxh`、`flags`、`label`。工具结果按 editable/button/readable 分组，受 `Text` 容量截断（优先保留 editable/button）。
  - 适用面：原生 GTK/Qt/终端等有 AT-SPI 的应用可拿到精确控件树；CEF/webview 自绘或没有无障碍的应用（如钉钉主聊天区）用 OCR + 矩形的视觉路径；两者结合覆盖桌面。实测：钉钉窗口→vision（68 元素，找到“搜索或提问”入口、“请输入消息”输入框、“发送(5)”按钮），gnome-terminal→accessibility（窗口按钮、标签页、terminal 文本区）。
- **`ui_control`**（confirm）：`IOsPrimitives::ui_action(request, out)` 按 `ui_inspect` 的元素 id（`e1`、`e2`…）操作：`click` / `right_click` / `double_click` / `activate` / `focus` / `set_text` / `type`。执行器把元素在图像里的矩形按该次捕获的缩放和窗口原点换算成屏幕像素；平台先尝试元素自己的无障碍语义动作（AT-SPI `do_action` 的 click/activate/press，`focus` 用 `grab_focus`，`set_text` 用 `EditableText` 的 `set_text_contents` 或 delete+insert），匹配不到或没有该接口时回退到指针/键盘注入（先把窗口置前/聚焦，再在元素中心点击；`set_text` 先全选删除再键入，非 ASCII 文本走剪贴板粘贴，`type` 直接在中心键入）。动作后旧 id 失效（布局可能变了），需要重新 `ui_inspect`。
- **app UI 知识树**（`platform/host/app_knowledge.*`）：每次 `ui_inspect`/点击都学习当前 app 的界面结构，存成 YAML 列表 `~/.wanyi-host/apps/<app>.yaml`（可用 `WANYI_APP_KNOWLEDGE_DIR` 覆盖）：
  - 层级按**点击路径**组织（`path: []` 为根，`path: ["消息"]`、`path: ["未读"]` 等）；每层记录该页所有元素的 `label`/`kind`/`role`、**相对窗口的坐标**（中心点和宽高，0..1，与窗口大小/位置无关）、点击次数 `clicks` 和最近日期 `last`。
  - 点击 tab/menu/link 等导航元素后，下一次 `ui_inspect` 如果标签集合变化（`label_similarity < 0.6`）就创建或刷新子层级；若当前层本身就是某个 tab，再点同级兄弟 tab 只替换路径最后一段（避免无限嵌套），这样**标签页切换刷新的是对应 tab 的子层级而不是叠加新层**。
  - `app_knowledge` 工具提供 `list`、`show <app>`、`search [<app> |] <query>`，可以把学到的元素（如每层可点的位置）按 app/层/关键字找回来。
  - 学习与召回闭环：探索过的 app 下次先 `app_knowledge search` 找已知元素与相对坐标，再决定是否 `ui_inspect`/点击重放。
  - app 归属优先使用窗口的 WM_CLASS（`ScreenShot.app`，如 `Blender`），窗口标题随文档/未保存状态变化（`* (Unsaved) — Blender 5.3.1` ↔ `scene [/tmp/scene.blend] — Blender 5.3.1`）不会把同一应用的树拆成多份；取不到时退回窗口标题。
  - 单软件技能（`skills/blender/`，v2）：把预学习到的 Blender UI 层级（根、`F3 Search`、`Add Menu`、`Add Menu / Mesh`、`Cube Selected`，`reference/blender_ui_knowledge.yaml`，`scripts/install.sh` 安装到 `~/.wanyi-host/apps/Blender.yaml`）、键盘建模工作流（清空场景 → F3 添加 → `s*`/`g*` 变换 → F2 命名 → Shade Smooth → Ctrl+J → 保存 `.blend` → 导出 `.glb`）和**脚本化管线**固化成一个 skill：`scripts/cyber_character.py`（赛博仿生人场景：苗条短发女性、仿生右腿与左臂、武器/耳机/眼镜、霓虹材质与灯光相机、渲染/保存/导出）、`scripts/render_scene.py`（渲染任意场景 PNG，EEVEE 或 Cycles）、`scripts/export_scene.py`（保存 `.blend`/导出 `.glb`/`.obj`）、`scripts/run_blender.sh`（无头 `blender --background --python` 包装）。模型先 `skill blender`，用 `job run skills/blender/scripts/run_blender.sh cyber_character.py ...` 启动长任务，`job status/wait/log` 轮询，`view_image` 查看渲染结果并迭代；也可以在后台 Blender 的 Python console 里 `exec(open(...).read())` 执行同一脚本。
- **`window_control`**（act）：`IOsPrimitives::window_control(command)` 是桌面端的窗口管理原语（移动端没有窗口概念，对应能力是把 app 放前台/后台，见 `phone_apps`）。多屏：`monitors [窗口]` 解析 `xrandr --query` 的连接输出（当前机器 `eDP-1 1920x1200+0+1440 (primary)` 与 `HDMI-1 2560x1440+0+0`，虚拟桌面 2560x2640），`move <窗口> <显示器> [zone]` 把窗口的客户区放到该显示器上（`center` 居中、`left/right/top/bottom` 半屏、四角分屏、`max` 占满；zone 为空按中心）；纯坐标 `move <窗口> <x> <y>` 仍可用。后台拖拽等价物：`drag <窗口> <dx> <dy>` 把窗口移动到当前坐标 +(dx, dy)（经 `_NET_MOVERESIZE_WINDOW`，无窗口管理器时回退 `XMoveWindow`）；`resize-drag <窗口> <edge> <dx> <dy>` 按拖动边缘/角计算新位置和尺寸（右/下加宽加高、左/上同时移动并减小尺寸，四角组合），不移动真实指针、不改变焦点和堆叠。实现用 EWMH client message 交给窗口管理器执行：`close` 发 `_NET_CLOSE_WINDOW`，窗口仍在则再发 ICCCM `WM_DELETE_WINDOW` 直连窗口（应用可弹出保存确认，不会强杀）；`minimize` 用 `XIconifyWindow`（无则 `_NET_WM_STATE_HIDDEN`）；`maximize`/`restore`、`fullscreen`/`unfullscreen` 发 `_NET_WM_STATE`（`restore` 同时清 max/full 并发 `_NET_ACTIVE_WINDOW` 把最小化的窗口拉回来）；`move`/`resize` 发 `_NET_MOVERESIZE_WINDOW`，flags 带 `source=application`、`StaticGravity`（10），x/y 是客户窗口在屏幕上的绝对位置，与 `list`/`screenshot` 报出的几何一致；`focus`/`raise` 发 `_NET_ACTIVE_WINDOW` 并设置输入焦点；`list` 读 `_NET_CLIENT_LIST`（无则退回 root tree），每行 `标题 (id) WxH at x,y class=... [min|max|full|focus]`。窗口匹配复用 `find_window`（标题/WM_CLASS/窗口 id）。所有请求都套了忽略 X 协议错误的处理器（Qt override-redirect 窗口拒焦点不会让进程退出）。
- **`desktop_control`**（confirm）：`IOsPrimitives::desktop_input()`。Linux 用 `dlopen` 加载 `libX11.so.6` 与 `libXtst.so.6`，通过 `XTestFakeMotionEvent` / `XTestFakeButtonEvent` / `XTestFakeKeyEvent` 注入鼠标、键盘、滚轮和组合键（如 `key ctrl+l`）。字符键入按 X 键盘布局解析：ASCII 字符的 keysym 即码点，用 `XkbKeycodeToKeysym` 查该键位第 0/1 层，大写字母和 `!@?:_` 等需要 Shift 的字符自动按住 Shift 再按；非 ASCII 文本走剪贴板 `Ctrl+V`，剪贴板写入依次用 `wl-copy`/`xclip`/`xsel`，本机都没有时由后台 detached 的 Tk 进程持有 X11 CLIPBOARD 选区（直到被别的程序抢走或超时），粘贴后恢复原剪贴板。滚轮 `scroll [x y] up|down|left|right [n]` 可先移动指针到 x,y 再滚动（左右用 button 6/7）；`keydown`/`keyup` 用于按下/抬起不配对的键或组合键（如拖拽时按住 Shift）。`click` 的 X11 按钮映射为 left=1、middle=2、right=3（曾把 left 误映射到 2 导致 Blender/对话框点击无效，已修）；`key` 的键名把 `f1`..`f24` 规范化为 `F1`..`F24`（`key f3` 打开 Blender 搜索菜单），未知键名报 `unknown key`。多个动作可用 `;` 串联（`move 400 300; click 400 300 left; key a; key x; key Return`），`type <text>` 里的 `;` 只在后接动作关键字时才分段；某段失败会停在该段并报位置。工具先用最近一次截图（或 `ui_inspect` 的图）的比例把图像坐标换算成屏幕像素（`move 620 640` → 实际屏幕坐标；`scroll x y ...` 只换算坐标，方向与次数不变），再交给后端。
  - **后台驱动**：动作串前加 `window <窗口标题或 id>;` 后，后续动作交给 `IOsPrimitives::desktop_input_window(target, command)`，用 `XSendEvent` 合成 `KeyPress`/`KeyRelease`/`ButtonPress`/`ButtonRelease`/`MotionNotify` 直发给目标窗口，不移动真实指针、不改输入焦点/窗口堆叠，因此用户可以继续操作前台窗口；目标被其他窗口遮挡时也能操作。合成事件绕过了 X server 的键鼠状态跟踪，所以发送端自己维护 modifier `state` 掩码（Shift=1/Control=4/Alt=8/Super=64/Button1=256）并随 `keydown`/`keyup`/组合键正确设置；屏幕坐标经 `XTranslateCoordinates(root→win)` 转成窗口局部坐标，`x_root/y_root` 写窗口原点+局部坐标。支持与全局相同的动作（`move/click/drag/scroll/type/key/keydown/keyup`），文本仍按布局逐字符发 Press/Release；`window;` 之后恢复全局 XTest 输入。实测在 Xvfb 上驱动被遮挡的 Blender 主窗口（清场景、F3 添加、变换、命名、合并）及 File View 对话框（书签/路径、文件名栏、Save As / Export 按钮）全程不改变 `XQueryPointer`/`XGetInputFocus` 状态，可完成保存 `.blend` 与导出 `.glb`。
- `compute_screen_center` 之类的逻辑不需要：模型看截图直接给出图像坐标。
- 只读 act：`screenshot`、`ui_inspect`、`app_knowledge`；`ui_control` 与 `desktop_control` 在 `HostToolPolicy` 与能力清单里是 `confirm`，每次操作弹 `approve? [y/N]`，拒绝则作为失败步骤交回模型。

## 2j. 记忆的时间与地点

地点精度与来源顺序（`IOsPrimitives::location_reading`）：
1. **平台定位（有 GPS/定位服务的端）**：手机/平板优先系统定位（核心位置 / FusedLocation），这是最高精度；桌面没有 GPS，跳过。
2. **wifi 定位**：Linux 桌面用当前 wifi SSID 查缓存（`~/.wanyi-host/locations.json`，7 天 TTL）；首次遇到的 SSID 用公网 IP 定位（`ip-api.com`，城市级 + 经纬度）补全并缓存，所以同一 wifi 不重复联网。SSID 也可作为“换地方”的本地锚点（`wifi:GWM-TECH`）。更强的 BSSID 级定位需要第三方热点 API key，目前未接入（预留 `WANYI_BSSID_API` 的位置）。
3. **IP 定位**：公网出口 IP 定位（城市级），作为 wifi 缓存未命中时的兜底。
4. 都不可得时只记网络标签（`wired` / `offline`）。

`os_lookup location` 返回 `place: City, Country (lat, lon)`、`source:`（wifi-cache / ip / none，标注 wifi SSID）和 `timezone:`；记忆行示例：
`- [2026-12-24 16:12 @Beijing, China / wifi:GWM-TECH] 位置：Beijing, China / wifi:GWM-TECH (39.9042,116.4070)`。

`memory` 工具写入的每一行自动带 `[YYYY-MM-DD HH:MM @place]` 前缀：时间是本地时间，地点来自 `IOsPrimitives::location_reading()`（Linux 用 `nmcli` 的当前 wifi SSID，如 `wifi:GWM-TECH`；没有 wifi 时用有线/offline）。搜索、去重、替换、召回按去掉前缀的事实文本比较；旧的无前缀行保持原样。

稀疏位置记忆（`host_agent.cpp` 启动时和每轮结束后检查一次）：
- **静止**：地点变了才写一条 `- [时间 @wifi:SSID] 位置：wifi:SSID` 到 memory.md，不重复记同一地点。
- **移动中**：蜂窝/移动网络接口在线时视为移动，最多每 5 分钟写一条 `移动中：...`，不按每轮记。
- 这是对“地点不频繁移动时稀疏记忆、换地方才记、移动中同步”的实现；模型也能自己用 `memory write` 记带地点的事实，工具会自动加同样的前缀。

## 2k. 空闲整理（睡眠式 consolidation）

两类整理分别由 core 的现成机制和本机的休眠整理器承担：

1. **上下文侧**（任务历史压缩，已在 core）：`SessionPolicy::compact_after_turns = 20` 每 N 轮主动压缩一次；token 预算高水位时触发 `IContextCompressor`（`BoundedExtractiveCompressor`），压缩前归档、压缩后复核 token，产出新的 `TaskSummary` 和精简后的 `Recent turns`。
2. **长期记忆侧**（`platform/host/sleep_consolidator.*`，`MemorySleepCurator` 实现 core 的 `IMemoryCurator`）：
   - 空闲 2 分钟自动触发（`ConsolidationPolicy.idle_delay_ms = 120000`，间隔 ≥10 分钟），也可 `/sleep` 手动执行。
   - 一次整理：先把当前预算内的召回视图（Core + Insights + Notes）当作“整理前画像”；再把超过 14 天未用的 Notes 折叠进 Warm（`fold`）；合并同分类内近似重复的条目（大小写/空白/中英文标点/全角字符归一化后相同，保留最新一条活跃，其余追加 `[superseded consolidated]` 移入 Archive）；写回文件。
   - 结果通过 `MemoryConsolidationResult` 返回，但故意 `changed = false`：`memory.md` 才是长期记忆的真源，不把扁平副本写回 SQLite。
   - `/sleep` 输出 `sleep consolidation: folded N, merged M, profile XB`。

## 2k-2. 语音输入（`/voice`，平台层本地小模型 ASR）

语音识别（ASR）是**平台能力**，不在 agent core 里定义接口：各端自己把语音转成普通用户文本再送进核心，机制不同但结果一致——iOS 用系统 `SFSpeechRecognizer`（`ios/App/Speech.swift`，优先设备端）、Android 用系统 `SpeechRecognizer`（`android/.../voice/SpeechStream.kt`，有 on-device sherpa-onnx 兜底），Linux 桌面这里用**本地小模型**（sherpa-onnx 流式 zipformer 14M，约 30 MB，Apache-2.0；中文+英文，不联网，音频不出本机）。核心永远只收到一个 `user_text` 事件。

- **接口**：`IOsPrimitives::transcribe_speech(audio_path, seconds, on_partial, SpeechResult&)`（`platform/host/os_primitives.hpp`）。`audio_path` 为空时从麦克风录最多 `seconds` 秒（识别器检测到端点/静音自动结束，终端按 Enter 也可提前结束），`on_partial` 回调实时中间结果；非空时转写该音频文件（ffmpeg 解码，16 kHz mono 16-bit WAV 无需 ffmpeg）。平台没有识别能力时返回 `unsupported` 错误，不编造文本。
- **实现**：`LinuxOs::transcribe_speech`（`os_primitives.cpp`）拉起 `platform/host/asr.py`（随构建拷到二进制旁，`WANYI_ASR_SCRIPT` 可覆盖，`WANYI_ASR_PYTHON` 指定解释器），按行读取 `meta/partial/final/error`；`asr.py listen` 用 `arecord`（没有则 `pw-record`）采 16 kHz 单声道 S16_LE 原始 PCM，100–200 ms 一帧喂给识别流，端点检测在说完约 1 秒静音后结束当前句，实时输出 `partial`，最终输出 `final`。
- **模型**：默认 `~/.wanyi-host/models/asr`，`WANYI_ASR_DIR` 可覆盖，也会找 `sim/models/asr`；`sim/tools/fetch_models.sh --asr` 下载（`HF_ENDPOINT` 可指向镜像，校验 SHA-256）。支持两种布局：`encoder*/decoder*/joiner*.onnx + tokens.txt`（transducer，本机用 streaming-zipformer-zh-14M-2023-02-23 int8）或 `model.int8.onnx + tokens.txt`（streaming zipformer2 CTC，与 Android 同一模型）。运行时依赖 `python3` + `numpy` + `sherpa-onnx`（`pip install --user sherpa-onnx`）。
- **入口**：`/voice [audio-file | seconds]`（`app/host_agent.cpp`）。`/voice /path/a.wav` 转写文件；`/voice` 或 `/voice 10` 录麦克风（默认 15 秒，1–60），中间结果打一行 `voice | <partial>`，最终以 `[语音] <文本>` 作为普通用户消息进入当前会话（和 iOS/Android 的 `[语音] ` 前缀一致）。没听清（空文本）只提示 `(no speech heard)` 不发消息；模型/麦克风缺失给出明确错误。
- **测试**：`host_agent_tests` 的 `test_speech` 用假 `asr.py` 覆盖协议（partial 回调、final、音频文件、错误、无平台能力报 unsupported）；设置 `WANYI_ASR_TEST_WAV` 且模型目录存在时额外跑真实模型转写。

## 2k-3. 语音播报（`/tts`，平台层本地小模型 TTS）

语音合成（TTS）和 ASR 对应，同样是**平台能力**，不在 agent core 里定义接口：各端自己把回复文本变成声音——iOS 用 `AVSpeechSynthesizer`（`ios/App/Voice.swift`）、Android 用 `TextToSpeech`（`android/.../voice/Voice.kt` 的 `Speaker`），Linux 桌面用**本地小模型**（sherpa-onnx VITS，`vits-zh-hf-fanchen-C`，约 121 MB，Apache-2.0；中文，不联网，文本不出本机）。核心只产出文本，播报由平台层完成。

- **接口**：`IOsPrimitives::speak_text(text, SpeechOutput&)`（`platform/host/os_primitives.hpp`）。空 `text` 立即停止当前播报；非空时开始播报新回复并**替换**上一条（非阻塞：首句合成、播放开始后立即返回，终端继续可输入）；`SpeechOutput` 带回 `engine`（`vits`/`matcha`）和 `model_dir`，平台没有播报能力或启动失败时返回 `error`，不静默吞掉。仅代码的回复（`silent`/`quiet`）不算错误，只是不出声。
- **实现**：`LinuxOs::speak_text`（`os_primitives.cpp`）把 `platform/host/tts.py speak` 放进独立进程组（`setpgid`，取消时连播放器一起结束），读 `meta/ready/error` 行；`tts.py` 去掉 markdown 代码块/链接/强调，按句号/问号/换行分句，逐句 `OfflineTts.generate` 后把 16-bit 单声道 PCM 流进 `pw-play`（没有则 `paplay`/`aplay`/`ffplay`，`WANYI_TTS_PLAYER` 可覆盖），所以第一句就出声而不是等整段合成完；`WANYI_TTS_OUT` 把结果写成 WAV（测试用，不播放）。播放器退出（被新播报替换、用户停止）即停止后续合成；helper 发现父进程退出也会自行结束。
- **模型**：默认 `~/.wanyi-host/models/tts`，`WANYI_TTS_DIR` 可覆盖，也会找 `sim/models/tts`；`sim/tools/fetch_models.sh --tts` 下载（`HF_ENDPOINT` 可指向镜像，校验 SHA-256）：`vits-zh-hf-fanchen-C.onnx` + `lexicon.txt` + `tokens.txt` + `date/number/phone/new_heteronym.fst`。也支持 matcha 布局（`model*.onnx` + `vocoder*.onnx` + `lexicon.txt` + `tokens.txt`）。运行时依赖 `python3` + `numpy` + `sherpa-onnx` 和一个播放器。
- **入口**：`/tts [on|off]`（`app/host_agent.cpp`，`--speak` 启动即开）。打开后每条 `reply` 和 `approval_request`（审批提示会念出工具名）在打印的同时播报，出错响应不播；`/tts off` 关闭并停播；`/voice` 开始录音前也会先停播，避免麦克风听到自己的声音。新回复到达时自动替换正在播的内容。
- **测试**：`host_agent_tests` 的 `test_tts` 用假 `tts.py` 覆盖协议（ready 后返回、engine/model、空文本取消、错误、仅代码静默、无平台能力报 unsupported）；`~/.wanyi-host/models/tts`（或 `WANYI_TTS_DIR`）有模型时额外用真实 helper/模型渲染 WAV（`WANYI_TTS_OUT`，不需要声卡）。

## 3. 交互

直接输入文字；`/new` 新建一个空会话任务（不发消息给模型，自动生成「新任务 HHMM-xxxx」标题并暂停当前任务，之后输入的文字进入该会话），`/new <text>` 带首条文本新建任务，`/resume <id> <text>` 恢复暂停任务，`/tasks` 列出活跃/暂停任务，`/context` 查看当前活跃任务的上下文组成（预算、各记忆段字节数、固定容量、提示与工具数），`/cot` 打开/关闭 chain-of-thought 显示，`/sleep` 立即执行一次记忆整理，`/voice [audio-file | seconds]` 用本地小模型做语音输入（见 2k-2），`/tts [on|off]` 开关回复语音播报（见 2k-3），`/quit` 退出。

终端输出是纯文本、不做 TUI（最终由 GUI 承载），格式：

```
thinking │ 模型的思考（/cot 开启时按块流式显示，与回复分开，带续行对齐）
reply    │ 流式回复；超过 88 列自动换行，ASCII 按词、中文按字，续行与正文左对齐
  tool ok: read_file          ← 每次工具调用（失败为 tool failed: <名称>）
  approved: write_file / denied: bash  ← 审批结果
  retrying: inference timed out       ← 自动重试提示
approval │ write_file: path         ← 需要 y/N 确认的调用
error    │ 出错响应
agent    │ 未流式输出的最终回复
```

流式打印过的回复与最终 `AgentResponse` 文本一致时不再重复打印。需要确认的工具会打印 `approve? [y/N]`，回车/N 表示拒绝。

```sh
cmake -S . -B build-host -DCMAKE_BUILD_TYPE=Release \
  -DCURL_INCLUDE_DIR=/opt/gwm/third_party/release/x86_2404/curl-8.11.1/include \
  -DCURL_LIBRARY=/opt/gwm/third_party/release/x86_2404/curl-8.11.1/lib/libcurl.so \
  -DSQLite3_INCLUDE_DIR=/opt/gwm/third_party/release/x86_2404/sqlite-3.50.0/include
cmake --build build-host --target wanyi_host_agent host_agent_tests -j
./build-host/wanyi_host_agent --workspace ~/notes
```

## 4. 宽文本运行时

眼镜/手机的核心默认容量（`Text` 191、`MemoryText` 511、`ToolArgs` 127、工具目录 16、单轮 4 步）是 SoC 预算。本机目标 `wanyi_host_runtime` 用同一组源码编译，但通过编译宏放大容量：`Text` 2047、`MemoryText` 4095、`TaskTitle` 127、`TaskSummary` 1023、`ToolArgs` 8191（8 KiB，放开了原先 1 KiB 的限制，可承载长脚本命令、大文件编辑等工具参数）、工具目录 40、单轮工具步骤 12（`include/agent/types.hpp` 的 `AGENT_*_CAPACITY` 宏；当前主机 32 个工具，加插件后不超过 40）。默认构建与各移植端不设置这些宏，行为不变。

## 5. 局限

- 核心文本容量仍是眼镜级固定值（`Text` 191 字节、`ToolArgs` 127 字节、`MemoryText` 511 字节）；超长输入在入口被拒绝，工具结果被按 UTF-8 边界截断，回复会被截断并加“…”——这是 core 的有界设计，不是桌面增强。
- 子 agent 委派（`delegate_agent`）和空闲记忆整理（`IMemoryCurator`）尚未接入本机入口。
- `web_search` 用必应 HTML 页解析（国家可达的 Bing 域名），依赖本机网络；`fetch_url` 是 10 秒超时的同步 GET，不做 JS 渲染；两者结果受 `Text` 191 字节限制。
- `browser` 每次调用起一个 headless Chrome（约 1–3 秒），通过 `browser_cdp.py`（`platform/host/browser_cdp.py`，随二进制一起 configure_file）的 stdlib WebSocket 客户端驱动 CDP；`text/links/html/eval/shot` 只接受 http(s) URL（本地 file:// 页面请用 `fetch_url` 或 `open_url`），页面需要登录时先用 `browser login` 让用户在弹出的可见 Chrome 中登录一次；无 Chrome/Chromium 时返回明确错误。
- CoT 显示的是响应里的 `thinking` 块原文：Claude 适配器提取后交给 sink，不进入回复、不写入任务记忆；网关若返回空 thinking 则没有输出。
- `bash` 的参数拼接使用单引号转义，仅适合受控工作流；真正的产品化需要沙箱与更严格的命令白名单。
- `ui_inspect` 的视觉路径依赖 PP-OCRv4 模型（默认 `~/.wanyi-host/models/ppocr/`，可用 `sim/tools/fetch_models.sh --ocr` 下载或 `WANYI_OCR_DIR` 指定）；OCR 对缩放后的小字、旋转/艺术字和图标按钮有误识别，按钮检测是启发式（填充矩形 + 文字占位符），不保证覆盖所有控件；a11y 路径依赖应用暴露 AT-SPI（Chrome web 内容、CEF 自绘区域在未启用无障碍时可能拿不到），两类结果在无 a11y 的 webview 中只能靠 OCR 补。
