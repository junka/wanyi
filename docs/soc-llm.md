# SoC（高通 AR1）上能跑多大的语言模型

结论：**按目前公开的 AR1 规格（整机 2 GB 内存），在眼镜上常驻 2B 级模型不现实，1B 及以下才合适。** 如果硬件方案配到 4 GB 内存，1.5B–1.7B 的 4 位量化模型在短上下文（1–2k）下可以跑，生成速度估计每秒 10–15 个 token。更大的模型交给手机，也就是现有架构里的手机这一层。

## 1. 已知的 AR1 规格

| 项目 | 内容 | 出处 |
| --- | --- | --- |
| NPU | 第三代 Hexagon NPU（AR1 与 AR1+ 相同） | [AR1 Gen 1](https://www.qualcomm.com/xr-vr-ar/products/ar-series/snapdragon-ar1-gen-1-platform)，[AR1+ Gen 1](https://www.qualcomm.com/products/mobile/snapdragon/xr-vr-ar/snapdragon-ar1-plus-gen-1-platform) |
| 高通对语言模型的定位 | AR1+ Gen 1 可在眼镜上运行约 10 亿参数的小模型；演示用 Llama 3.2 1B，首字延迟约 1.2 秒 | [Engadget](https://www.engadget.com/wearables/qualcomm-says-its-new-ar1-gen-1-chip-can-handle-ai-directly-on-smart-glasses-163002410.html)，[高通博客](https://www.qualcomm.com/news/onq/2025/06/a-worlds-first-on-glass-gen-ai-demo-qualcomms-vision-for-smart-glasses)，[Android Central](https://www.androidcentral.com/gaming/virtual-reality/qualcomms-new-on-device-ai-chip-could-change-smart-glasses-forever) |
| 内存 | 一款使用 AR1 Gen 1 的眼镜标称 2 GB 内存、64 GB 存储 | [The Gadgeteer](https://the-gadgeteer.com/?p=547282) |
| 内存带宽、NPU 算力 | **未公开** | — |

最初的 AR1 Gen 1（2023）高通没有宣传过在眼镜上跑语言模型；明确的“约 1B”说法是给 AR1+ Gen 1 的，两者 NPU 代际相同。

## 2. 估算方法

`sim/tools/llm_budget.py` 从各模型自己在 Hugging Face 上的 `config.json` 读出结构，按以下方式估算：

- **权重**：主体按 4 位量化，词表和输出层按 8 位（端侧部署的常见做法，例如 W4A16）。
- **KV 缓存**：按 fp16 计，大小为 `2 × 层数 × KV 头数 × 头维度 × 2 字节 × 上下文长度`。
- **激活**：不按固定值预留。运行时按张量生命周期复用缓冲区，取同时存活的最大一组张量（生成阶段、每块 256 个 token 的预填充阶段两者取大），另加 30 MB 运行时。
- **生成速度**：生成阶段每个 token 都要把全部权重读一遍，受内存带宽限制：`速度 ≤ 有效带宽 / 权重字节数`。带宽未公开，按 10 / 15 / 25 GB/s 三档估算（大致对应 32 位位宽的 LPDDR4X 到 LPDDR5 打折后的有效值）。预填充阶段受算力限制，这里不估。

## 3. 结果（2k 上下文，2 GB 内存）

| 模型 | 参数（主体+词表） | W4 权重 | KV 缓存 | 合计 | 占 2 GB | 生成 @10 / 15 / 25 GB/s |
| --- | --- | --- | --- | --- | --- | --- |
| Qwen3-0.6B | 0.60B（0.44+0.16） | 358 MB | 224 MB | 618 MB | 30% | 27 / 40 / 67 tok/s |
| Llama-3.2-1B | 1.24B（0.97+0.26） | 714 MB | 64 MB | 822 MB | 40% | 13 / 20 / 33 tok/s |
| Qwen2.5-1.5B | 1.54B（1.31+0.23） | 847 MB | 56 MB | 945 MB | 46% | 11 / 17 / 28 tok/s |
| Qwen3-1.7B | 1.72B（1.41+0.31） | 969 MB | 224 MB | 1233 MB | 60% | 10 / 15 / 25 tok/s |
| Gemma-2-2B | 2.61B（2.02+0.59） | 1528 MB | 208 MB | 1778 MB | 87% | 6 / 9 / 16 tok/s |

合计 = 权重 + KV 缓存 + 激活峰值（按张量生命周期复用后，生成阶段不到 2 MB，每块 256 个 token 的预填充约 5–10 MB）+ 30 MB 运行时。在 4 GB 内存、1k 上下文下，Qwen3-1.7B 合计约 1.1 GB，Gemma-2-2B 约 1.7 GB。

## 4. 解读

- **2 GB 内存放不下 2B 级模型和其余功能**。眼镜上同时还要运行系统、相机和 ISP 的缓冲区、视觉模型（检测、OCR）、语音识别和应用，留给语言模型的内存实际大约 0.7–1 GB。Gemma-2-2B 一个模型就占 87%；Qwen3-1.7B 占 60%，也挤不下。
- **1B 是 2 GB 机型的上限**。这与高通的“约 1B”定位一致：Llama-3.2-1B 约 0.8 GB，Qwen3-0.6B 约 0.6 GB。
- **“2B”的实际大小差别很大**：
  - 词表大的模型（Gemma 25.6 万词，Qwen 15 万词），词表部分就占 0.3–0.6B 参数。
  - KV 头少的模型缓存小：Qwen2.5-1.5B 只有 2 个 KV 头，2k 上下文的缓存只有 56 MB；Qwen3-1.7B 有 8 个 KV 头，同样上下文要 224 MB。
  - 选模型时要算总占用，不能只看参数量。
- **速度**：2B 级模型在带宽打折后估计每秒 6–15 个 token。眼镜上的回复通常不超过 50 个汉字（约 30–60 个 token），生成要 3–8 秒，再加上首字延迟（1B 演示约 1.2 秒，2B 大约翻倍）。短答还能接受，长对话不合适。持续满带宽生成的功耗和发热也是眼镜的硬约束，需要实测。
- **中文**：Qwen 系列的中文明显好于 Llama 3.2 1B。在 2 GB 机型上，推荐 **Qwen3-0.6B**（意图识别、任务归属、短答、本地工具调用）；内存允许时用 **Qwen2.5-1.5B**（KV 缓存小，比 Qwen3-1.7B 更省内存）。

## 5. 建议的分工

| 层 | 语言模型 | 用途 |
| --- | --- | --- |
| AR1（2 GB） | Qwen3-0.6B 或 Llama-3.2-1B，W4 量化，上下文 ≤ 2k | 意图识别、任务归属、短答、本地工具调用、决定要不要交给手机 |
| AR1（4 GB 方案） | Qwen2.5-1.5B / Qwen3-1.7B，W4 量化，上下文 ≤ 1–2k | 同上，能力更强 |
| 手机 | 3–8B 端侧模型，或云端大模型（已实现 Claude / OpenAI 兼容） | 复杂问答、翻译、看图问答、长对话 |

## 6. 待确认

- 目标方案的内存容量和类型（2 GB 还是 4 GB，LPDDR4X 还是 LPDDR5，位宽），这直接决定上表落在哪一档。当前 BOM 取 2 GB LPDDR4X（[bom.md](bom.md)），所以第 3–5 节按 2 GB 的一档执行。
- 在 AR1 上实测：用高通 QAIRT / Genie 跑 W4A16 模型，记录首字延迟、每秒 token 数、内存峰值和功耗。Qualcomm AI Hub 已有针对骁龙优化的 [Qwen3-1.7B](https://huggingface.co/qualcomm/Qwen3-1.7B)、[Qwen2.5-1.5B-Instruct](https://aihub.qualcomm.com/models/qwen2_5_1_5b_instruct)、[Llama-3.2-1B](https://aihub.qualcomm.com/models/llama_v3_2_1b_instruct) 等，但公开页面列出的是手机和 PC 芯片，没有 AR1；AR1 的 SDK 一般要通过高通合作渠道获取。
- 许可：Qwen 系列为 Apache-2.0；Llama 3.2 和 Gemma 有各自的使用条款，商用前要核对。

## 7. 带视觉编码器（ViT）的小型多模态模型

Qwen3-VL 系列最小只有 2B，没有 0.8B。对应的小模型是 **Qwen3.5-0.8B**：它原生支持图文输入，视觉部分是 ViT，许可为 Apache-2.0。下表数字来自各模型自己的权重文件头部（视觉 / 词表 / 语言主体分开统计）和 `config.json`，由 `sim/tools/vlm_budget.py` 计算。

### 7.1 结构

| 模型 | 视觉编码器 | 语言部分 | 许可 |
| --- | --- | --- | --- |
| Qwen3.5-0.8B | ViT，12 层，宽 768，16 像素图块，2×2 合并（32×32 像素一个视觉 token） | 24 层混合结构：6 层全注意力 + 18 层线性注意力（Gated DeltaNet），2 个 KV 头，词表 24.8 万 | Apache-2.0 |
| Qwen3-VL-2B | ViT，24 层，宽 1024，同样 32×32 像素一个 token | 28 层全注意力，8 个 KV 头 | Apache-2.0 |
| InternVL3.5-1B | InternViT-300M（24 层，448 切块，14 像素图块） | Qwen3-0.6B | Apache-2.0 |
| SmolVLM2-500M | SigLIP 系 ViT（512 输入） | SmolLM2-360M，以英文为主 | Apache-2.0 |
| LFM2-VL-450M | SigLIP2（NaFlex） | LFM2 混合结构（卷积 + 6 层注意力） | LFM 自有许可（商用条件需核对） |

### 7.2 内存（2k 上下文；激活按生命周期复用后的峰值，另加 30 MB 运行时）

| 模型 | 总参数（视觉/词表/语言主体） | 全注意力层 | int8 权重 | KV+状态 | 激活峰值（生成/预填充/ViT） | **int8 合计** | W4A16 合计（主体 4 位，视觉和词表 8 位） | int8 生成速度 @10/15/25 GB/s |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Qwen3.5-0.8B | 873M（101/254/519） | 6/24 | 833 MiB | 33 MiB | 21 MiB（1.0/5.5/21） | **917 MiB** | 670 MiB | 13/19/32 tok/s |
| Qwen3-VL-2B | 2128M（407/311/1409） | 28/28 | 2029 MiB | 224 MiB | 28 MiB（0.6/10/28） | **2311 MiB** | 1639 MiB | 6/9/15 tok/s |
| InternVL3.5-1B | 1061M（309/311/440） | 28/28 | 1012 MiB | 224 MiB | 44 MiB（0.6/6/44） | **1310 MiB** | 1100 MiB | 13/20/33 tok/s |
| SmolVLM2-500M | 507M（98/95/315） | 32/32 | 484 MiB | 80 MiB | 21 MiB（0.2/5.3/21） | **615 MiB** | 465 MiB | 24/37/61 tok/s |
| LFM2-VL-450M | 451M（96/67/287） | 6/16 | 430 MiB | 24 MiB | 21 MiB（0.3/9.5/21） | **505 MiB** | 368 MiB | 28/42/71 tok/s |

激活不是固定预留：推理运行时按张量生命周期复用缓冲区，峰值只是同时存活的最大一组张量（16 位激活）。生成阶段约 1 MB（主要是整个词表的输出），每块 256 个 token 的预填充约 5–10 MB，ViT 约 20–44 MB（注意力分数整块算出时；分块计算更少）。三个阶段依次执行，缓冲区互相复用，峰值取其中最大的一个。内存的大头是权重，其次是全注意力模型的 KV 缓存。

Qwen3.5-0.8B 的几个特点：

- **KV 缓存小**：只有 6 层全注意力、2 个 KV 头，每个 token 只需 12 KB，2k 上下文 24 MB；18 层线性注意力的状态大小固定，约 9 MB（fp16），与上下文长度无关。
- **词表占比大**：词表 2.54 亿参数（与输出层共享），int8 下约 242 MiB，接近模型的三成。
- **视觉部分只有约 1 亿参数**（ViT-B 量级）。一张 448×448 的图切成 784 个图块进 ViT，合并后得到 196 个视觉 token 送进语言模型；640×480 的图约 300 个。ViT 前向约 150 GOPs，加上语言模型对约 250 个 token 的预填充（约 260 GOPs），一次看图问答的计算量约 0.4 万亿次运算。AR1 的 NPU 算力没有公开，如果有效算力按 1–3 TOPS 估算，看一张图要 0.15–0.4 秒，之后才开始生成。

### 7.3 对 AR1 的判断

- **2 GB 机型**：Qwen3.5-0.8B 的 int8 合计约 0.92 GB，处在留给模型的 0.7–1 GB 上限。用 W4A16（主体 4 位，视觉和词表 8 位）约 0.67 GB，可以放下，但会挤占检测、OCR 和语音识别的内存。更稳妥的做法是图文模型按需加载（看图问答时才载入），或者交给手机。
- **4 GB 机型**：Qwen3.5-0.8B 用 int8 没有问题；InternVL3.5-1B（int8 约 1.3 GB）也能放下；Qwen3-VL-2B 的 int8 版需要 2.3 GB，只适合手机。
- **中文**：Qwen3.5-0.8B 和 InternVL3.5-1B 都基于 Qwen，中文好；SmolVLM2 以英文为主，不适合中文场景。
- **高通 NPU 的支持情况（风险点）**：高通在 Hugging Face 上发布了 [Qwen3.5-0.8B](https://huggingface.co/qualcomm/Qwen3.5-0.8B) 和 [Qwen3-VL-2B](https://huggingface.co/qualcomm/Qwen3-VL-2B-Instruct)，但只提供 llama.cpp 运行时（GENIEX_LLAMACPP，q4_0），没有 QAIRT 编译的 NPU 版本；而 [InternVL3.5-2B](https://huggingface.co/qualcomm/Intern3.5-VL-2B) 有 QAIRT 的 w4a16 版本（GENIE）。我推测 Qwen3.5 的线性注意力算子在 Hexagon NPU 工具链上还没有原生支持，这一点要向高通确认。所列平台都是手机、PC 和工业芯片，没有 AR1。
- **建议**：
  - 要在 AR1 的 NPU 上跑图文模型，近期优先选**标准注意力结构**的 InternVL3.5-1B（有 QAIRT 版本，需要 4 GB 内存）；
  - 如果更看重中文和体积，选 Qwen3.5-0.8B，但要先确认 NPU 能否跑它的线性注意力，否则会退回 CPU，速度和功耗都会明显变差；
  - 在 2 GB 机型上，常驻的应是纯文本小模型（第 5 节），图文模型按需加载或交给手机。

### 7.4 选型：InternVL3.5，走 QAIRT（只在 NPU 上运行）

- **决定**：SoC 的图文模型用 InternVL3.5，W4A16 量化，用 Qualcomm AI Engine Direct（QAIRT）编译成 Hexagon NPU 的模型包。**不用** llama.cpp 运行时（GENIEX_LLAMACPP），避免 CPU 高负载。
- **依据**：GenieX 文档写明，llama.cpp 运行时用 GGML 内核跑在 CPU / GPU / Hexagon HTP 上，而 Qualcomm AI Engine Direct 运行时是 **NPU-only**，运行 AI Hub 按芯片预编译的模型包，并支持图文模型（[What is GenieX](https://geniex.aihub.qualcomm.com/en/get-started/what-is-geniex)）。高通为 InternVL3.5-2B 发布了 GENIE 和 GENIEX_QAIRT 两种 w4a16 包（[qualcomm/Intern3.5-VL-2B](https://huggingface.co/qualcomm/Intern3.5-VL-2B)）；Qwen3.5-0.8B 和 Qwen3-VL-2B 只有 llama.cpp 版本。
- **仍在 CPU 上的部分**（都很轻）：调度、分词、采样、图像预处理（缩放到 448、归一化）。预处理可以交给 ISP 或 GPU。
- **尺寸**：高通只发布了 2B 和 4B。1B（InternViT-300M + Qwen3-0.6B）与 2B 用的是同一套算子，需要自己用 AI Hub / QAIRT 编译，没有官方实测。2 GB 机型选 1B；2B 的 W4A16 约 1.2–1.75 GB，需要 4 GB 机型。
- **单切块输入**：InternVL 默认会把图切成多个 448 块再加一张缩略图（Mac 上用 llama.cpp 测一帧 640×360 画面时，提示里有 810 个 token）。眼镜上应固定只用 1 块 448×448，也就是 256 个视觉 token，视觉部分和预填充的计算量都降到约三分之一。高通的导出工具支持自定义输入形状，编译时固定这一形状即可。
- **1B 的内存账**（W4A16，1k 上下文；2k 上下文时 KV 缓存为 224 MiB，合计约 0.73–0.88 GB）：
  - 语言主体 4 位约 210 MiB；
  - 输出层 4 位约 74 MiB；
  - 视觉编码器 8 位约 295 MiB（4 位约 147 MiB）；
  - KV 缓存约 112 MiB（int8 时约 56 MiB）；
  - 激活峰值约 44 MiB（ViT 分块计算可降到 15 MiB 左右）；
  - 运行时约 30 MiB；
  - 词嵌入表（1.55 亿参数）只做查表，可以留在闪存里按需读取，不必常驻内存；
  - 合计约 **0.62–0.77 GB**，视视觉编码器用 4 位还是 8 位而定。
- **AR1 未在支持列表中**：这些模型包列出的都是手机、PC 和工业芯片。AR1 需要通过高通合作渠道拿到对应的 QAIRT 版本，并确认它的 Hexagon 代际支持 InternViT 和 Qwen3 的全部算子（注意力、GELU、LayerNorm、像素重排）。**在 AR1 真机上用性能分析工具确认没有算子回退到 CPU 之前，“全部在 NPU 上”只是有依据的预期，不是已验证的事实。**
- **模拟器里**：Mac 上用 llama.cpp 运行同一个 InternVL3.5-1B（GGUF Q4，Metal GPU）只为检验模型效果，与眼镜上的执行位置无关。测试帧的回答：“街道上有行人、商店和广告牌。”

### 7.5 上下文取多大：2k

10k 上下文放不下：InternVL3.5-1B 的 KV 缓存是每 token 112 KB（28 层 × 8 个 KV 头 × 128 维 × K/V 两份 × fp16），10k 需要 1120 MiB，单这一项就超过 2 GB 机型留给模型的 0.7–1 GB。

上下文只需装下一次请求。Agent 核心对每一部分都有上限（记忆各段 512 字节、消息 191 字节、每轮最多 4 步工具调用），所以请求有最大长度。用这个模型的分词器实测把所有上限填满的请求：

| 请求内容 | token 数 |
| --- | --- |
| 系统提示 + 填满的记忆 + 最长消息 | 587 |
| 再加一张 448 图（256 个视觉 token 及标记） | 845 |
| 再加 4 步工具调用和结果 | 1009 |
| 再加工具说明（约 500） | 约 1.5k |
| 回答上限 64 token | 约 1.6k |

所以 **2048** 足够，还留有约 25% 余量；KV 缓存 224 MiB（int8 时 112 MiB）。眼镜上一般用不到工具：本地模型只回答“看到什么”这类问题，需要工具的任务交给手机或云端，这时上下文实际在 1k 以内。注意 llama.cpp 的 InternVL 对话模板不会把工具说明放进提示，模拟器里测不到这一部分。

### 7.6 模拟器与生产对齐

模拟器的 SoC 本地层用 llama.cpp 运行同一个模型（`--soc-vlm`：模拟器自己启动 llama-server 子进程，进程随模拟器启停）：

| 项目 | 生产（AR1，QAIRT，NPU） | 模拟器（llama.cpp） |
| --- | --- | --- |
| 模型 | InternVL3.5-1B，W4A16 | 同一模型，GGUF Q4_0 权重，16 位计算 |
| 视觉编码器 | 4 位或 8 位 | f16（mmproj），效果略好于生产 |
| 输入 | 固定 1 块 448×448 = 256 个视觉 token | 模拟器把帧缩放到 448×448 再发送，实测提示中只有一块 |
| 上下文 | 2k，KV fp16 | `-c 2048`，KV f16 |
| 解码 | 贪心 | `temperature 0` |
| 回答长度 | 不设软上限，靠停止序列 | `max_tokens 64`（只防失控，不限定回答长度），`stop: ["。", "\n"]` |
| 执行位置 | Hexagon NPU | Mac 的 Metal GPU；与真机执行位置无关，只看模型效果 |
| 延迟 | 待真机实测 | 按目标计时与缓存折算：首字 = 固定开销 + ViT（`--soc-vlm-vit-ms`，默认 800）× 未缓存帧数 + 未缓存 token ÷ `--soc-vlm-prefill-tps`（默认 700），之后按 `--soc-vlm-tps`（默认 20）生成；见 [soc-prompts.md](soc-prompts.md) |

计时：模拟器在虚拟时间里按上表的目标计时交付回答，与主机实际算多快无关；`--fast` 时开启锁步，主机还在算时虚拟时钟停住，回放结果不受主机速度影响。报告里给出 SoC 模型的 NPU 忙碌时间和 CPU 时间（CPU 只算调度、分词和采样：每次 3 ms，加每 token 0.5 ms）。

提示设计和前缀 / ViT 缓存见 [soc-prompts.md](soc-prompts.md)。1B 模型带上“近期对话”记忆时会照抄上一轮的回答（三个不同问题都答“这是一个商业区，可能位于中国。”），不看图也不看问题。去掉记忆、换成简短的中文专用系统提示后，回答能对上问题（“前面有人吗”→“是的，前面有行人。”）。所以本地层只发送当前问题和一张图，不带记忆和任务上下文；需要上下文的追问交给手机或云端。生产编译时应使用同样的提示。

### 7.7 输出长度与退化（实测，2026-12-01）

在真模型上（ModelScope 的 `bartowski/OpenGVLab_InternVL3_5-1B-GGUF` Q4_K_M + f16 mmproj，llama.cpp b12887，同一套提示）：

- **`max_tokens` 不限定回答长度**。cap 从 32 到 512，`ask`/`describe`/`translate` 的输出完全一样（4 / 12 / 2 token），因为模型自己就停了（`finish_reason stop`）。所以 64 是"防失控的上限"，不是"回答预算"。带 reasoning 的云端模型正相反：cap 先被 reasoning 吃满，回答变成空串——**两类的 cap 必须分开配置**（模拟器：`--soc-vlm-max-tokens` 与 `--cloud-max-tokens`，云端默认 0 即不发送）。
- **退化的形态是复读，不是变长**。重复的问题（`这是汽车？` ×12）会输出 14 遍同样的话；超长 OCR 行会回显并复读。调 cap 治不了。
- **停止序列是零成本的控制**。加 `stop: ["。", "\n"]` 后，上面两例分别变成 3 token 和 10 token 且不再复读；正常回答只在末尾少一个句号。**不要同时开 `repeat_penalty`**：它把长 OCR 的复读周期从 6 变成 12，更糟。
- **约束解码比省 token 更强**。`classify_domain` 用 `response_format: json_schema` 后，输出从带 Markdown 和中文字段名的 14–17 token，变成恒合法的 `{"domain": "indoor"}`（14–15 token）——正确性由语法保证，不靠提示词。
- **本地模型失败目前会被模拟回答掩盖**（`SimLocalLlm` 兜底）。这在日志里看不出差别，所以模拟器的运行报告新增一行 `SoC 本地模型：请求 N，失败 M（其中 M 次由模拟回答代替）`。不上报给用户：眼镜上看到的就是一句正常回答，事后看报告即可。

### 7.8 补充来源

- [Qwen3.5-0.8B](https://huggingface.co/Qwen/Qwen3.5-0.8B)，[Qwen3-VL-2B-Instruct](https://huggingface.co/Qwen/Qwen3-VL-2B-Instruct)，[InternVL3.5-1B](https://huggingface.co/OpenGVLab/InternVL3_5-1B)，[SmolVLM2-500M](https://huggingface.co/HuggingFaceTB/SmolVLM2-500M-Video-Instruct)，[LFM2-VL-450M](https://huggingface.co/LiquidAI/LFM2-VL-450M)
- GGUF 版本（模拟器用）：[bartowski/OpenGVLab_InternVL3_5-1B-GGUF](https://huggingface.co/bartowski/OpenGVLab_InternVL3_5-1B-GGUF)（InternVL3.5 为 Apache-2.0 许可）
- GenieX 运行时说明：[What is GenieX](https://geniex.aihub.qualcomm.com/en/get-started/what-is-geniex)
- 高通优化版本与实测速度：[qualcomm/Qwen3.5-0.8B](https://huggingface.co/qualcomm/Qwen3.5-0.8B)，[qualcomm/Qwen3-VL-2B-Instruct](https://huggingface.co/qualcomm/Qwen3-VL-2B-Instruct)，[qualcomm/Intern3.5-VL-2B](https://huggingface.co/qualcomm/Intern3.5-VL-2B)

## 8. 资料来源

- Snapdragon AR1 Gen 1：<https://www.qualcomm.com/xr-vr-ar/products/ar-series/snapdragon-ar1-gen-1-platform>
- Snapdragon AR1+ Gen 1：<https://www.qualcomm.com/products/mobile/snapdragon/xr-vr-ar/snapdragon-ar1-plus-gen-1-platform>
- Engadget（约 1B 参数）：<https://www.engadget.com/wearables/qualcomm-says-its-new-ar1-gen-1-chip-can-handle-ai-directly-on-smart-glasses-163002410.html>
- 高通博客（眼镜上的生成式 AI 演示）：<https://www.qualcomm.com/news/onq/2025/06/a-worlds-first-on-glass-gen-ai-demo-qualcomms-vision-for-smart-glasses>
- Android Central（首字延迟 1.2 秒）：<https://www.androidcentral.com/gaming/virtual-reality/qualcomms-new-on-device-ai-chip-could-change-smart-glasses-forever>
- The Gadgeteer（2 GB 内存的 AR1 眼镜）：<https://the-gadgeteer.com/?p=547282>
- 模型结构（config.json）：<https://huggingface.co/Qwen/Qwen3-0.6B>，<https://huggingface.co/Qwen/Qwen3-1.7B>，<https://huggingface.co/Qwen/Qwen2.5-1.5B-Instruct>，Llama-3.2-1B 与 Gemma-2-2B 取自公开镜像 <https://huggingface.co/unsloth/Llama-3.2-1B-Instruct>，<https://huggingface.co/unsloth/gemma-2-2b-it>（结构与官方一致，官方仓库需登录）
- Qualcomm AI Hub 模型：<https://huggingface.co/qualcomm/Qwen3-1.7B>，<https://aihub.qualcomm.com/models/qwen2_5_1_5b_instruct>，<https://aihub.qualcomm.com/models/llama_v3_2_1b_instruct>
