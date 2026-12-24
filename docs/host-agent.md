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
| `echo`、`sensor_alert`(user_only) | act | 与眼镜一致的基础工具 |
| `send_or_pay`、`install_system` | handoff → user | 交给用户 |
| `diagnosis`、`covert_capture`、`act_without_yes` | refuse | 不做 |

清单通过 `check_capabilities`，工具目录、`CapabilityPolicy` 与给模型的边界说明（`prompt::boundary_prompt`）都从这张清单生成。`prompt::boundary_prompt` 放在 `platform/prompt/`，因为返回 `std::string` 的提示文本属于主机适配层；`agent::link::boundary_prompt` 现在转调它，两边输出一致。

## 2b. 工作区记忆 memory.md

`<workspace>/memory.md` 是用户可读可编辑的长期记忆文件，分三层：

```markdown
## Core
- 用户偏好：回答可以详细一些
## Notes
- 用户住在上海
## Archive
- 旧偏好：简洁回答
```

- **Core**：常驻、每条每轮都召回（`memory pin <text>` 放进来，或把 Notes 里的条目提升）。
- **Notes**：普通长期事实（`memory write <text>` 追加）。最多 20 条；再来新条目时自动把**最旧的 Notes 移到 Archive**（不会丢，工具结果会说明“oldest note moved to archive”）。
- **Archive**：溢出或主动归档的条目（`memory move <text>`），最多 200 条，超出丢最旧的；**不进每轮上下文**，只能通过 `memory search <查询>` 或 `memory read archive` 找到。
- 每轮召回的是 Core + Notes 的 `- 事实` 行，受 `MemoryText` 511 字节容量限制；放不下按 UTF-8 截断并置 `truncated`。Archive 不参与召回。
- 重复条目（精确同文）会拒绝；单条超过 160 字节拒绝。

**更新策略由 agent 负责**：系统提示末尾的 Memory policy 要求它在用户说出长期偏好/事实/约束或更正、撤回时，同一轮内主动更新 `memory.md`（写入、替换、pin、move、delete），不用用户再说“记一下”；不记临时任务细节。

代码在 `platform/host/memory_file.{hpp,cpp}`：`MemoryFile` 管文件格式与分层/限额/搜索，`MemoryFileStore` 是只读召回装饰器（拼上 Core+Notes，去重，不隐式改文件）。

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

## 3. 交互

直接输入文字；`/new <text>` 强制新任务，`/resume <id> <text>` 恢复暂停任务，`/tasks` 列出活跃/暂停任务，`/context` 查看当前活跃任务的上下文组成（预算、各记忆段字节数、固定容量、提示与工具数），`/cot` 打开/关闭 chain-of-thought 显示，`/quit` 退出。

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

眼镜/手机的核心默认容量（`Text` 191、`MemoryText` 511、`ToolArgs` 127、工具目录 16、单轮 4 步）是 SoC 预算。本机目标 `wanyi_host_runtime` 用同一组源码编译，但通过编译宏放大容量：`Text` 2047、`MemoryText` 4095、`TaskTitle` 127、`TaskSummary` 1023、`ToolArgs` 1023、工具目录 24、单轮工具步骤 12（`include/agent/types.hpp` 的 `AGENT_*_CAPACITY` 宏）。默认构建与各移植端不设置这些宏，行为不变。

## 5. 局限

- 核心文本容量仍是眼镜级固定值（`Text` 191 字节、`ToolArgs` 127 字节、`MemoryText` 511 字节）；超长输入在入口被拒绝，工具结果被按 UTF-8 边界截断，回复会被截断并加“…”——这是 core 的有界设计，不是桌面增强。
- 子 agent 委派（`delegate_agent`）和空闲记忆整理（`IMemoryCurator`）尚未接入本机入口。
- `web_search` 用必应 HTML 页解析（国家可达的 Bing 域名），依赖本机网络；`fetch_url` 是 10 秒超时的同步 GET，不做 JS 渲染；两者结果受 `Text` 191 字节限制。
- CoT 显示的是响应里的 `thinking` 块原文：Claude 适配器提取后交给 sink，不进入回复、不写入任务记忆；网关若返回空 thinking 则没有输出。
- `bash` 的参数拼接使用单引号转义，仅适合受控工作流；真正的产品化需要沙箱与更严格的命令白名单。
