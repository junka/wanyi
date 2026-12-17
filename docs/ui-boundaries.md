# 无动态容器与有界元素：核心和 UI 的边界

本文回答一个容易混淆的问题：**"核心无动态容器"是不是"显示元素不可调整"？** 不是。这是两条不同的纪律，作用在不同的层，目的也不同。把它们划清，移植到 MCU / SoC 时才不会有人误以为"无动态容器 = 画面不能动"，或反过来把核心也写成 `std::vector`。

相关：[architecture.md](architecture.md) §1「有界资源与明确失败」、§7「固定容量参考」；[porting.md](porting.md) §7「MCU / RTOS」；[hud-ui.md](hud-ui.md)（界面与图元）；[glasses-sim.md](glasses-sim.md)（模拟器与应用 API）。

## 1. 两条纪律，两个层

| | **核心：无动态容器** | **UI：有界元素** |
| --- | --- | --- |
| 约束对象 | 核心状态机里流转的值类型（事件、任务快照、工具步骤、记忆、请求/响应） | 屏幕上的图元、卡片、折线、点位（`Widget`、`HudCard`、路线、菜单行……） |
| 容器策略 | 不用 `std::string` / `std::vector` / `std::map` 等会堆分配、会长大的容器；用 `FixedText<N>`、`std::array`、定长结构 | 允许用动态容器，但**数量上限是编译期常量**，运行期只能在上限内变化 |
| 为什么 | 内存、WCET、生命周期可证明；值可整体复制进有界队列、可持久化；不依赖分配器 | 显示内容本来就要变（导航进度、菜单光标、通知排队），但 MCU 的 RAM/显存有限，必须能预算 |
| 超限怎么办 | **失败返回**，不静默截断、不丢受保护事实（architecture.md §1） | 截断到上限并标记（如折线超过 `kMaxRoutePoints` 就抽稀），不崩、不静默画飞 |
| 谁遵守 | `agent_core` 及其公共值类型（`include/agent/`） | 显示层：模板、布局、图元、渲染（`platform/glasses_ui/`、未来的 MCU UI） |

一句话：**核心是"容量编译期定死、超限即失败"；UI 是"上限编译期定死、限内自由变化、超限截断"。** 两者都是"有界、可证明"，只是核心更严（连容器类型都不许变），UI 允许在界内动态。

## 2. 为什么核心要无动态容器

`agent_core` 是平台无关的状态机，会被编译进 Linux、Android `.so`、iOS framework、SoC Linux 和 RTOS 固件。它不依赖分配器，是因为：

- **可证明**：值类型大小固定，放进有界队列、做快照、过核间链路时，内存占用是编译期已知的常量，不随运行增长。
- **可整体处理**：`AgentEvent`、`TaskSnapshot`、`ToolStep`、`MemoryContext` 这些**要进队列、要持久化、要跨边界复制**的东西，必须能整体按字节处理。`std::string`/`std::vector` 的指针和堆块让这件事变复杂（要深拷贝、要管理生命周期）。
- **RTOS 友好**：小 SRAM 的 MCU 上，堆分配要么慢要么不确定，`FixedText<N>` 这类字节数组没有这个问题（porting.md §7）。
- **不静默失败**：容量不足时核心返回错误，而不是悄悄截断受保护事实或归档记录（architecture.md §1「有界资源与明确失败」）。

固定容量的具体数字见 architecture.md §7：`Text` 192、`MemoryText` 512、`TaskTitle` 64、`TaskSummary` 256、`ToolName` 32、`ToolArgs` 128；任务目录 8、归档检索 4。这些是**核心**的上限，不是所有平台的强制值。

## 3. 为什么 UI 不能照搬"无动态容器"

UI 的核心诉求是**画面要随内容和时间变化**：

- 导航卡：箭头、到路口距离、路名、进度条、剩余距离——每个 fix 都在变；
- 菜单卡：5 行菜、光标高亮、已点份数——随用户操作变；
- 通知横幅：排队、倒计时条、"还有 N 条"徽标——随时间变；
- 字幕：按阅读速度逐行出现、滚动、渐隐——纯时间驱动。

如果强行让 `Widget` 也"无动态容器"，画面就动不起来，或者要为每种变化预设固定槽位，反而更笨重。UI 的正确纪律是**有界**：

- 一张卡的图元数量有上限（`kMaxRoutePoints = 128` 个折线点、菜单最多显示 5 行、备选路线最多 `kMaxRouteOptions = 3` 条）；
- 文本长度有上限（`Widget::set_text` 按 `kWidgetTextCap` 截断，渲染器再按宽度裁剪加省略号）；
- 图层固定 5 层（`kHudLayers = 5`），通知队列最多排 3 条（`kMaxQueued = 3`）；
- 像素缓冲按面板尺寸定死（`Framebuffer` 宽×高×3），单个 image 图元的像素不超过 `kWidgetImageCap`。

这些上限都是**编译期常量**，所以 MCU 仍能预算显存和 RAM——只是"限内可以动态"，不是"编译期画死"。

`Widget` 的三个可变字段已经按这个纪律收了口（`platform/glasses_ui/hud_ui.hpp`）：

| 字段 | 上限 | 超限行为 |
| --- | --- | --- |
| `text` | `kWidgetTextCap`（512 字节） | `set_text()` 按 UTF-8 字符边界截断，绝不切半个字符；渲染器再按宽度裁剪加省略号 |
| `points`（line / sparkline） | `kWidgetPointsCap`（256 个值） | `push_point()` 丢弃超出部分（折线变短，不失败） |
| `pixels`（image） | `kWidgetImageCap`（65536 字节 RGB） | 超标的图不画（节点仍参与布局，不影响屏幕其余部分）；缓冲是**借用**的（生产方持有并保证存活），和实时通道的 `RealtimeMediaView` 同思路 |
| `alpha`（image 的可选透明通道） | 与 `pixels` 同尺寸 `pw * ph` 字节（每像素 1 字节，0 = 全透明，255 = 不透明） | 缺失或尺寸不符时按**全不透明**处理（和没有这个字段时一样），越界不会被读 |

注意容器本身仍是 `std::string` / `std::vector` / `shared_ptr`——**有界指的是容量上限，不是容器类型**。这是显示展开层的实现选择（选项 A，见 §5）：过边界的值固定容量，展开层允许有界分配。

## 4. 边界在哪：数据怎么流

```text
核心（agent_core）            UI / 显示层                    渲染 / 面板
无动态容器                    有界元素                       适配器职责
─────────────────            ─────────────────             ─────────────────
AgentEvent ──┐
TaskSnapshot ├─→ 应用逻辑 ──→ 模板字段 ──→ Widget 列表 ──→ IRasterizer ──→ IPanel
ToolStep     │   （规则/路由）  （编号+字段）   （展开，有界）    （图元→像素）    （帧→面板）
             │
记忆/归档  ──┘
```

- **核心 → UI**：核心只产出**语义事件和决策**（`AgentEvent`、`AgentResponse`、工具调用），不产出图元。UI 拿到的是"该画什么"的意图（一个模板编号 + 字段），不是像素。
- **UI 内部**：模板字段 → 布局组件 → `Widget` 列表。这一层**允许动态容器**（`std::vector<Widget>` 展开一张卡），但图元数量、文本长度、点位数量都有编译期上限。
- **渲染 / 面板**：`IRasterizer`（图元 → 帧）和 `IPanel`（帧 → 面板）是**平台适配器**，主机用 stb_truetype + Noto + MIPI DCS，MCU 用 LVGL + 自带字体 + 真面板驱动。它们消费有界图元，产出固定尺寸帧。

**核间 / 端间链路**（SoC → MCU）传的是**模板帧**（编号 + 有界字段），不是展开好的 `Widget`，更不是像素。这样 MCU 能用自己的 UI 库重画，链路字节也有界。模板帧格式尚未定（hud-ui.md「局限」），这是移植时要补的第一块。

## 5. 移植时各层怎么办

| 层 | 移植纪律 | 现状 / 待办 |
| --- | --- | --- |
| 核心值类型 | 无动态容器，固定容量，超限失败 | ✅ 已遵守（`FixedText`、`std::array`） |
| 跨核 / 端间帧 | 可序列化、字段有界（模板帧） | ⚠️ 模板帧格式未定，是移植首要任务 |
| UI 规范（图元、卡片、图层、模板目录） | 有界元素：数量/长度上限是编译期常量 | ✅ `Widget` 已收口：`text` ≤ `kWidgetTextCap`、`points` ≤ `kWidgetPointsCap`、`pixels` ≤ `kWidgetImageCap`（§3）；折线 ≤ `kMaxRoutePoints`、备选 ≤ `kMaxRouteOptions`、图层 5、通知排队 ≤ 3 |
| UI 展开（模板 → 图元） | 允许有界分配；布局算法字体无关 | ✅ `hud_layout` 已是字体无关估算，可移植 |
| UI 构建目标 | 独立编译链接，不依赖核心 / MCU / SoC | ✅ 已拆成 `glasses_ui` 库并挪到 `platform/glasses_ui/`（`hud_*` + `microled_panel`），只依赖标准库 + 链路消息类型（`nav_link`/`workout_link`）+ `mini_json`；`glasses_sim` 链它。`sim_types.hpp` 的 `SimTime` 仍借用 `sim/glasses/`（待 UI 自有时钟类型后去掉） |
| 渲染（`IRasterizer`） | 平台实现；主机 stb_truetype，MCU LVGL | ✅ 已接口化：`IRasterizer`（`platform/glasses_ui/hud_raster.hpp`）+ 主机实现 `StbRasterizer` + `make_rasterizer()`；模拟器用 `set_rasterizer()` 换入移植方的实现（回归测试 `test_rasterizer_interface`） |
| 面板（`IPanel`） | 平台实现；已是插件 | ✅ `MicroLedPanel` 是参考驱动，换面板实现 `IPanel` 即可 |

**`Widget` 的容器选了 A：过边界的值固定容量，展开层允许有界分配。** `Widget` 的 `text`/`points`/`pixels` 已有编译期上限和超限行为（§3 的表），但容器本身仍是 `std::string`/`std::vector`/`shared_ptr`——理由：导航折线 ≤128 点、QR 图固定尺寸、菜单 ≤5 行，上限本来就小；LVGL 自己也用动态容器，MCU 侧渲染允许有界分配。

**没有选 B（`Widget` 彻底固定容量：`FixedText<N>`、`std::array`、外部缓冲）**，因为那要求渲染路径零分配可证明，代价是丢掉动态容器的便利，而 LVGL 一类库本来就用动态容器。如果目标 MCU 要求渲染路径也零分配，再切到 B——上限常量（`kWidgetTextCap` 等）不变，只换容器类型，改动集中在 `Widget` 的读写点。

## 6. 常见误解

- **"无动态容器 = 画面元素不可调整"** → 错。画面元素当然可调，只是调整的**上限**编译期定死。核心无动态容器约束的是**核心值类型**，不是 UI。
- **"UI 用了 `std::vector` 就违反了核心原则"** → 不。`Widget`/`HudCard` 不在核心里，核心根本不碰它们。UI 是有界元素，不是无动态容器。
- **"固定容量就是不能变"** → 不是。`FixedText<192>` 能装 191 字节以内的任何内容，内容随运行变，容量编译期定。有界 ≠ 静态。
- **"超限截断没关系"** → 核心**不允许**静默截断（要失败返回）；UI **允许**截断到上限并标记（省略号、抽稀折线），因为画面截断比崩溃好，但必须可见、可预算。

## 7. 检查清单（移植新平台时）

- [ ] 核心值类型没有引入 `std::string`/`std::vector`/`std::map`；超限路径返回失败，不静默截断。
- [ ] 跨核 / 端间帧是可序列化的模板帧（编号 + 有界字段），不是展开的图元或像素。
- [ ] UI 图元数量、文本长度、点位数量都有编译期上限，且上限被渲染器和布局算法共同遵守。
- [ ] UI 编成独立目标（`glasses_ui`），不依赖核心 / MCU / SoC；移植时换渲染器和面板实现，模板/布局/图元语义不动。
- [ ] 渲染（`IRasterizer`）和面板（`IPanel`）是平台适配器，主机和 MCU 各一份实现，模板/布局/图元语义共享。
- [ ] MCU 侧确认 `Widget` 走的是 A（过边界的值固定容量，展开层有界分配，§5）；若目标要求渲染路径零分配，切到 B 并审计渲染路径的分配（LVGL、字体、第三方库）。
- [ ] 容量上限的数字（`kWidgetTextCap`、`kWidgetPointsCap`、`kWidgetImageCap`、`kMaxRoutePoints`、`kMaxRouteOptions`、`kHudLayers`、`kMaxQueued` 等）在文档里可查，不被误认为核心强制值。