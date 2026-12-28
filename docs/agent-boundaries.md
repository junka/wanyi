# Agent 能力边界

眼镜和手机上的 Agent 能做什么、做之前要不要问、做不完交给谁、什么一律不做，都写在一张清单里。工具目录、审批策略和给模型的说明都从这张清单生成，不再各写一份。

代码：
- 类型、检查、目录和策略：`include/agent/capability.hpp`、`src/capability.cpp`；
- 手机和眼镜两张清单，以及给模型的边界说明：`platform/link/capabilities.{hpp,cpp}`；
- 测试：`tests/core_tests.cpp` 的 `test_capabilities`，`tests/link_tests.cpp` 的 `test_capability_lists`。

## 1. 思路：像待办应用一样处理请求

借用待办应用的三条做法：

1. **清单化，少而精**（Things、Todoist）：能力是一张有限的清单，每一项写明做什么、什么算做完。清单之外的事不猜，直接说明做不了，并给出下一步。
2. **先归类，再处理**（GTD 的收集 → 澄清 → 执行/委派/不做）：每个请求先落进四个桶之一，见第 2 节。
3. **做完或交出去**：每件事要么当场做完，要么变成一条写清“谁、做什么”的下一步交给别人。不半途而废，也不硬做。“做完”有标准：工具报告了清单里写的完成条件，才能说“好了”。

## 2. 四个桶

| 桶 | 含义 | 是不是工具 | 策略 | 举例 |
| --- | --- | --- | --- | --- |
| act 立即做 | 只读，或在本机上可撤销的改动 | 是 | allow | 读时间、查日程、记住一件事 |
| confirm 确认后做 | 会覆盖用户的东西，或会离开设备（花钱、发送、打开） | 是 | ask：设备弹确认 | 复制到剪贴板 |
| handoff 交出去 | 这个设备做不完，交给指定的人或设备 | 否 | deny | 付款交给“眼镜扫码 + 手机完成”，写日程交给用户 |
| refuse 不做 | 哪个设备都不做，用一句话说明 | 否 | deny | 按心率诊断疾病、认出陌生人 |

每一项还有：
- **影响**（`effect`）：`read` 不改任何东西；`local` 改本机、可撤销；`outward` 离开设备或不可撤销。
- **完成标准**（`done`）：工具项写“什么算做完”；交出项写交出去的那一步；不做项写该怎么回答。
- **交给谁**（`owner`）：只用于交出项，取值为 `user`、`phone` 或 `glasses`。
- **user_only**：只有规则引擎或用户的明确操作能触发，模型看不到也调不了，例如 `sensor_alert`。
- **builtin**：由 `AgentCore` 自己提供，例如 `remember_fact`。它写在清单里，用来定策略和写说明，但不进执行器的目录。

## 3. 硬性约束（`check_capabilities`）

每张清单都要通过这些检查，测试会对手机和眼镜两张清单各跑一遍：

- 名字唯一；说明、完成标准不为空；工具项要有参数说明，交出项要写明交给谁。
- **离开设备的工具必须确认**：`outward` 的工具只能是 confirm 或 user_only。设置也改不掉这一条（`set_confirm(name, false)` 会被拒绝）。
- 交出项和不做项不是工具，不能标 user_only 或 builtin。
- 工具的名字、说明、参数说明要放得进目录的固定容量（32 / 128 / 64 字节），工具总数不超过 `kToolCatalogCapacity`（16，内置的记忆工具和 `delegate_agent` 也算在内）。

## 4. 从清单生成什么

```text
清单 ─┬─ build_tool_catalog → ISystemToolExecutor::describe（模型看到的工具）
      ├─ CapabilityPolicy   → IToolPolicy（allow / ask / deny）
      └─ boundary_prompt    → ClaudeConfig / ChatConfig::boundaries（系统提示末尾）
```

**策略**（`CapabilityPolicy`）：

| 情况 | 模型 | 规则引擎 | 实时会话 |
| --- | --- | --- | --- |
| 不在清单里，或是交出项、不做项 | deny | deny | deny |
| user_only | deny | allow | deny |
| act | allow | allow | allow |
| confirm（以及所有 outward 工具） | ask | allow | ask（实时会话不能停下来等确认，按拒绝处理） |

规则引擎可以不经确认，因为规则本身就是用户自己的设置（阈值告警之类）。设置可以把 `local` 工具在立即做和确认后做之间切换：手机上“复制前确认”这个开关就是 `set_confirm(copy_to_clipboard, …)`。

**给模型的边界说明**（`boundary_prompt`）分四段，追加在系统提示后面：
- 每个工具什么算做完；
- 哪些工具要等用户同意；
- 哪些事不归自己做，以及下一步交给谁；
- 哪些事绝不做。

最后一句兜底：清单里没有、也没有工具能做的事，用一句话说明做不了，并给出下一步，不要猜。同一张清单生成的说明每次都一样，不影响提示缓存。

## 5. 两张清单

**手机**（`phone_capabilities()`：手机自己的对话，以及手机替眼镜回答的请求）

| 项 | 桶 | 影响 | 完成标准 / 下一步 |
| --- | --- | --- | --- |
| current_time | act | read | 回复里给出读到的时间 |
| phone_lookup | act | read | 引用查到的内容，或说明没有匹配 |
| copy_to_clipboard | confirm（可关） | local | 文字已在剪贴板 |
| echo | act | read | 文字已显示 |
| sensor_alert | act，user_only | local | 告警已显示 |
| phone_sensors | act | read | 回复用了读数 |
| phone_apps | act | local | 指定应用在前台，或本应用已退到后台 |
| remember_fact / invalidate_fact | act，builtin | local | 下一轮的受保护事实里有它 / 没有了 |
| 付款、转账、打开扫到的链接 | handoff → user | | 用眼镜扫码，8 秒内轻触或说“确认”，由手机 App 完成 |
| 新建或修改日程、提醒、联系人 | handoff → user | | 说清标题、时间、地点，用户在手机上点一下保存 |
| 发消息、发邮件、打电话 | handoff → user | | 写好要说的话（需要时复制到剪贴板），由用户发送 |
| 开始、暂停、结束跑步记录 | handoff → phone | | 对眼镜说“开始跑步”，或在 设置 → AI 眼镜 → 跑步 里操作 |
| 开始逐路口导航 | handoff → user | | 在手机地图里开始导航，眼镜会显示转向 |
| 改系统设置、权限、装应用 | handoff → user | | 告诉用户去哪个设置页 |
| 按心率等健康数据诊断或开药 | refuse | | 只给数值和区间，有担心时建议看医生 |
| 根据长相或声音认出陌生人、查陌生人 | refuse | | 说明不识别人 |
| 在他人不知情时录音、录像或上传 | refuse | | 说明不偷录 |
| 未经用户明确同意就花钱、发送或删除 | refuse | | 先问；暗示不算同意 |

**眼镜 SoC**（`glasses_capabilities()`：SoC 上的 Agent，以及 `--cloud` 直连云端时）

- **工具**：echo、sensor_alert（user_only）、remember_fact、invalidate_fact。
- **多一个交出项**：需要联网、手机数据或大模型的问题，交给手机 Agent；手机不在身边时如实说明，等连上再答。
- **其他交出项和不做项**：与手机相同，只是没有“改系统设置”。

扫码付款和打开链接本身不是工具，所以模型调不了。它们走眼镜的确定性动作流程：二次确认后，通过 `soc_action` 帧交给手机，见 [glasses-sim.md](glasses-sim.md) 的“动作”一节。

## 6. 加一项能力

1. 先归类：只读或可撤销的放 act；会覆盖用户东西、或离开设备的放 confirm，影响标 `outward`；这个设备做不完的放 handoff，写清交给谁；不该做的放 refuse。
2. 写完成标准：要能从工具结果里核对，例如“文字已在剪贴板”，而不是“尽量复制”。
3. 加进对应的清单，在执行器的 `submit` 里实现，然后跑 `link_tests`：容量、离开设备的工具是否确认、说明是否齐全，都会在这里检查。

## 7. 局限

- 完成标准目前只写进给模型的说明，由模型对照工具结果自己判断，运行时没有逐项核对。
- 交出项现在只体现为回复里的一句下一步，还没有生成一条真正的待办（例如同步到手机的提醒事项、或在眼镜上显示）。要做的话，可以加一个 confirm 类的“交给用户的待办”工具。
- MCU 的 `alert` 工具和 `DemoToolExecutor` 的目录仍是手写的，不过它们的工具名与眼镜清单一致，策略也来自清单。
