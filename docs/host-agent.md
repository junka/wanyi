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
| `web_search` | act | 必应搜索：返回前 4 条结果的标题、链接和摘要 |
| `fetch_url` | act | 抓取 http/https 页面并返回可读文本（去掉标签，超长按 `Text` 截断） |
| `write_file` | confirm | 写/覆盖 workspace 内文件，需确认 |
| `memory` | act | agent 自己维护 `memory.md`：`read [archive]` / `write <text>` / `pin <text>` / `replace <old> => <new>` / `move <text>` / `delete <text>` / `search <q>`；每轮自动召回 Core+Notes |
| `bash`（别名 `run_command`） | confirm, outward | 用 bash 执行 shell 命令（10 s 超时、输出截断），需确认 |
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

## 3. 交互

直接输入文字；`/new <text>` 强制新任务，`/resume <id> <text>` 恢复暂停任务，`/tasks` 列出活跃/暂停任务，`/context` 查看当前活跃任务的上下文组成（预算、各记忆段字节数、固定容量、提示与工具数），`/cot` 打开/关闭 chain-of-thought 显示，`/quit` 退出。流式输出时，thinking 增量以 `cot: ` 开头、回复增量以 `reply: ` 开头即时打印；最终 `AgentResponse` 若与已流式打印的文本一致就不再重复打印。需要确认的工具会打印 `approve? [y/N]`，回车/N 表示拒绝。

```sh
cmake -S . -B build-host -DCMAKE_BUILD_TYPE=Release \
  -DCURL_INCLUDE_DIR=/opt/gwm/third_party/release/x86_2404/curl-8.11.1/include \
  -DCURL_LIBRARY=/opt/gwm/third_party/release/x86_2404/curl-8.11.1/lib/libcurl.so \
  -DSQLite3_INCLUDE_DIR=/opt/gwm/third_party/release/x86_2404/sqlite-3.50.0/include
cmake --build build-host --target wanyi_host_agent host_agent_tests -j
./build-host/wanyi_host_agent --workspace ~/notes
```

## 4. 局限

- 核心文本容量仍是眼镜级固定值（`Text` 191 字节、`ToolArgs` 127 字节、`MemoryText` 511 字节）；超长输入在入口被拒绝，工具结果被按 UTF-8 边界截断，回复会被截断并加“…”——这是 core 的有界设计，不是桌面增强。
- 子 agent 委派（`delegate_agent`）和空闲记忆整理（`IMemoryCurator`）尚未接入本机入口。
- `web_search` 用必应 HTML 页解析（国家可达的 Bing 域名），依赖本机网络；`fetch_url` 是 10 秒超时的同步 GET，不做 JS 渲染；两者结果受 `Text` 191 字节限制。
- CoT 显示的是响应里的 `thinking` 块原文：Claude 适配器提取后交给 sink，不进入回复、不写入任务记忆；网关若返回空 thinking 则没有输出。
- `bash` 的参数拼接使用单引号转义，仅适合受控工作流；真正的产品化需要沙箱与更严格的命令白名单。
