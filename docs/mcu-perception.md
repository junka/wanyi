# MCU 常开感知：STM32N6 与 TinyML 选型

本文记录眼镜 MCU 侧常开视觉感知的选型结论、在模拟器里的落地方式，以及所依据的公开资料。模拟器的整体结构见 [glasses-sim.md](glasses-sim.md)，MCU 在整机物料中的位置见 [bom.md](bom.md)。

## 1. 结论

- **芯片**：以 STM32N6 作为 MCU 侧参考平台。它在一颗 MCU 里同时具备 NPU（Neural-ART）、MIPI CSI-2 相机接口和 ISP，ISP 能从同一路输入并行输出多路图像，一路缩小后经 DMA 直送 NPU。这和本项目“同一路 MIPI 相机分给两个处理单元、MCU 先跑感知”的设计吻合。
- **推理框架**：ST Edge AI Core（原 STM32Cube.AI / X-CUBE-AI）。只有它能把模型编译到 Neural-ART NPU。TFLite Micro + CMSIS-NN 只能用 Cortex-M55 的 CPU；ExecuTorch 的 Ethos-U 后端不适用，因为 N6 的 NPU 是 ST 自研的，不是 Arm Ethos。
- **模型**：从 STM32 Model Zoo 里选 int8 量化的轻量检测模型。人体检测首选 ST 自己训练的 **st_yoloxn**（YOLOX-nano，COCO person）：常开层用 192×192，SoC 唤醒后的复核用 256×256。没有现成模型的类别（“有没有字”“前方危险”等），用 MobileNet v2 一类分类网络拿自有数据微调。
- **功耗**：N6 是高性能 MCU，不是微瓦级常开芯片，适合按 1 fps 占空比运行：推理时约两百毫瓦，其余时间进 Stop 模式（核心域约 10 mW）。真正需要长期常开的部分（语音唤醒、运动检测）可以交给一颗超低功耗 MCU 先判断，再唤醒 N6，CamThink NE301 就是这种结构。所有数字都应在目标板上实测。

## 2. STM32N6 要点（附出处）

| 项目 | 内容 | 出处 |
| --- | --- | --- |
| CPU | Cortex-M55，最高 800 MHz | ST 产品页 [STM32N647X0](https://www.st.com/en/microcontrollers-microprocessors/stm32n647x0.html) |
| 片上内存 | 4.2 MB 连续 SRAM | 同上 |
| NPU | Neural-ART，600 GOPS，约 3 TOPS/W | [ST 博客：STM32N6](https://blog.st.com/de/stm32n6/)，[Neural-ART 概览](https://www.st.com/content/dam/st-developer-zone/st-edge-ai-suite/edge-ai-explained/pdf/presentation-ST-neural-art-accelerator-overview.pdf) |
| 相机 | 并口与 2-lane MIPI CSI-2 | [STM32N647B0](https://www.st.com/en/microcontrollers-microprocessors/stm32n647b0.html) |
| ISP | 同一输入流上三路并行处理通路，输出可经 DMA 送 NPU | [STM32N657A0](https://www.st.com/en/microcontrollers-microprocessors/stm32n657a0.html)，[STM32N647I0](https://www.st.com/en/microcontrollers-microprocessors/stm32n647i0.html) |
| 低功耗 | Sleep / Stop / Standby；Stop 下核心域约 10 mW（标称条件） | [STM32N647L0](https://www.st.com/en/microcontrollers-microprocessors/stm32n647l0.html)，[AN6000](https://www.st.com/resource/en/application_note/an6000-how-to-build-the-discrete-power-supply-for-stm32n6-mcus-stmicroelectronics.pdf) |
| 推理功耗参考 | YOLOv8n 256×256 约 28 次/秒，整机平均约 225 mW；MobileNet v2 224 约 257 mW | [ST wiki：模型性能](https://wiki.st.com/stm32mcu/wiki/AI%3ASTM32Cube.AI%20model%20performances) |
| 数据手册 | DS14791（STM32N6x5/N6x7） | [datasheet PDF](https://www.st.com/resource/en/datasheet/stm32n645i0.pdf) |

ST 资料里的 ISP 通路在数据手册中归在相机接口（DCMIPP）一章；三路通路的具体分工以数据手册为准。

## 3. 工具链与部署流程

1. 从 [STM32 Model Zoo](https://stm32ai.st.com/model-zoo/)（[GitHub](https://github.com/STMicroelectronics/stm32ai-modelzoo)）选模型，或用 [model zoo services](https://github.com/STMicroelectronics/stm32ai-modelzoo-services) 训练、量化（int8 QDQ ONNX 或 int8 TFLite）、评估。
2. 用 ST Edge AI Core 生成 NPU 代码：`stedgeai generate --model <模型> --target stm32n6 --st-neural-art ... --input-data-type uint8`。社区经验是还要加 `--inputs-ch-position chlast`，见 [ST Community 教程](https://community.st.com/stm32-mcus-60/how-to-run-ai-models-from-model-zoo-on-stm32n6-153170)。
3. 用 ST Edge AI Developer Cloud 在真板上测延迟和内存，得到的数字填回模拟器的 `latency_ms` 和功耗参数。
4. 应用骨架参考 [STM32N6-GettingStarted-ObjectDetection](https://github.com/STMicroelectronics/STM32N6-GettingStarted-ObjectDetection)：相机 → ISP 两路输出（显示 / NN）→ NPU → 后处理 → 显示。
5. Ultralytics YOLO 的部署方法见 [ST wiki](https://wiki.st.com/stm32mcu/wiki/AI%3AHow_to_deploy_Ultralytics_YOLO_models_to_STM32N6)。注意 Ultralytics 模型本身采用 AGPL-3.0 许可；ST 在 model zoo 里提供的 yolov8n / yolov11n 文件标的是 SLA0044，选用前要核对许可。

社区帖子里记录过的坑：ST Edge AI Core 运行时版本与生成代码不匹配会出问题；`series` 写成 `stm32n6` 还是 `stm32n6npu` 也要和目标一致（[帖子 1](https://community.st.com/edge-ai-134/issues-with-custom-model-object-detection-on-stm32n6570-dk-164707)、[帖子 2](https://community.st.com/t5/edge-ai/issue-with-deploying-object-detection-project-on-stm32n6-dk/td-p/782658)）。

## 4. 选定的模型

| 用途 | 模型（Model Zoo 路径） | 输入 | 许可 |
| --- | --- | --- | --- |
| MCU 常开人体检测 | `object_detection/st_yoloxn/ST_pretrainedmodel_public_dataset/coco_2017_person/st_yoloxn_d033_w025_192/st_yoloxn_d033_w025_192_qdq_int8.onnx` | 192×192 RGB | SLA0044 |
| SoC 唤醒后复核 | 同目录 `st_yoloxn_d033_w025_256/..._256_qdq_int8.onnx` | 256×256 RGB | SLA0044 |
| SoC 物体（人、车辆等 80 类） | `object_detection/st_yoloxn/ST_pretrainedmodel_public_dataset/coco_2017_80_classes/st_yoloxn_d100_w025_480/..._480_qdq_int8.onnx` | 480×480 RGB | SLA0044 |
| SoC 读字 | PaddleOCR PP-OCRv4 mobile 检测 `ch_PP-OCRv4_det_infer.onnx` + 识别 `ch_PP-OCRv4_rec_infer.onnx`（RapidOCR 项目的 ONNX 导出）+ 字典 `ppocr_keys_v1.txt` | 动态尺寸 | Apache-2.0 |

模型的预处理和后处理按 ST 自己的代码实现，不是凭推测：

- **预处理**：取自模型配置 `st_yoloxn_d033_w025_192_config.yaml`。RGB，`rescaling: scale 1/255`，`resizing: aspect_ratio: fit, interpolation: nearest`（直接拉伸到输入尺寸，不加黑边）。ONNX 导出为 NCHW，形状 `[1,3,192,192]`。
- **输出**：三个尺度 `[1,6,24,24]`、`[1,6,12,12]`、`[1,6,6,6]`（步长 8/16/32）。每个格子 6 个通道：`[tx, ty, tw, th, objectness, class]`。
- **解码**：依据训练端代码（model zoo services 的 `object_detection/tf/src/postprocessing/postprocess.py` 与 `utils/parse_config.py`）。
  - 配置没写 `yolo_anchors` 时，st_yoloxn 默认 anchor 是 `[0.5, 0.5]`，每个尺度都乘以 `输入尺寸 / 步长`。
  - `xy = (sigmoid(t) + grid) / dims`，`wh = exp(t) · anchor / dims`，`score = sigmoid(objectness)`（单类，softmax 恒为 1），最后做类别无关的 NMS（IoU 0.5）。
- **anchor 的真实含义**：配置里的 `yolo_anchors` 是一组 anchor，**每个尺度都用全部 anchor**（训练端 `yolo_head` 把输出变形为 `[H, W, num_anchors, 5+C]`）。
  - 人体模型的配置没写 anchor，于是用默认的一个 `[0.5, 0.5]`，输出 6 个通道；
  - COCO 80 类模型的配置写了三个 `(0.5, 0.5)`、`(0.07, 0.25)`、`(0.23, 0.7)`，输出 3×85=255 个通道；
  - 两者靠输出通道数自动区分；类别概率先 softmax，再与 objectness 相乘得到分数。
- **一处不一致**：STM32MP 示例应用（`application_code/.../st_yoloxn_pp.py`）把三个 anchor 拆成“每个尺度一个”。按那份代码解码人体模型，框的宽度只有人体的一半左右。本实现以训练端为准，在真实照片上框与人体吻合。

这两个模型文件都是 ST 依 SLA0044 授权的作品，该许可限定在 ST 产品的开发与使用范围内。仓库不包含模型文件：用 `sim/tools/fetch_models.sh --accept-st-license` 从 ST 官方仓库下载到 `sim/models/`（已加入 gitignore），脚本会校验 SHA-256。

## 5. 模拟器里的落地

- **STM32N6 配置**（`--mcu n6`，`apply_mcu_profile`）：
  - 相机增加一路 NN 通路，在 MCU 帧上把画面拉伸为 `nn_size`×`nn_size` 的 RGB（对应 ISP 的 NN 输出）；
  - 小模型延迟默认 20 ms（估计值，待实测）；
  - MCU 功耗设为 Stop 10 mW，推理时另加 215 mW（以 ST 公布的 YOLOv8n 256 整机 225 mW 作为上限）。
- **真实小模型**（`--mcu-model 文件.onnx`，`VisionTinyModel`）：
  - 用 ONNX Runtime 在主机上运行与芯片上同一个 int8 模型；
  - “人”完全由画面像素决定，标注里的 person 会被忽略；其他类别（文字、危险……）仍来自标注，直到有对应的真实模型；
  - 检测框（最多 4 个，千分比坐标，定长结构）随 `PerceptionResult` 传给 McuSkill，并画在网页查看器和 SDL 窗口的相机画面与 MCU 输入上。
- **SoC 复核**（`--soc-model 文件.onnx`，`VisionSceneModel`）：SoC 唤醒后用更大的输入在全帧上确认有没有人、有几个人。认脸和 OCR 仍来自标注（人名、文字内容），所以没有标注时，熟人提醒会判断为“不认识的人”，不打扰用户。
- **验证**：
  - 用一张 CC0 授权的街景照片（Wikimedia Commons，[Pedestrians on a crosswalk (Unsplash)](https://commons.wikimedia.org/wiki/File:Pedestrians_on_a_crosswalk_(Unsplash).jpg)）做成“先拍楼、再下移到人行横道”的视频，全程不给场景标注。
  - 前 8 秒没有误触发；镜头移到行人后，MCU 在下一帧检测到人，连续两帧确认后唤醒 SoC；SoC 用 256 模型确认“前方有 8 个人”。
  - 主机上单次推理 192 约 1 ms、256 约 1.5–2 ms（Apple M 系列 CPU，与芯片上的延迟无关）。

```bash
brew install onnxruntime                      # Linux：发行版包或官方预编译包
sim/tools/fetch_models.sh --accept-st-license --ocr
sim/tools/make_demo_video.sh /tmp/glasses_demo.mp4
SESSION_VIDEO=/tmp/glasses_demo.mp4 sim/tools/make_session.sh sim/sessions/real_vision.tar pov_taps
./build-strict/wanyi_glasses_sim --session sim/sessions/real_vision.tar --once --mcu n6 \
  --mcu-model sim/models/st_yoloxn_d033_w025_192.onnx \
  --soc-model sim/models/st_yoloxn_d100_w025_480.onnx --ocr-dir sim/models --window
# 只用人体模型：
./build-strict/wanyi_glasses_sim --session sim/sessions/real_vision.tar --mcu n6 \
  --mcu-model sim/models/st_yoloxn_d033_w025_192.onnx \
  --soc-model sim/models/st_yoloxn_d033_w025_256.onnx --window
```

参数：`--mcu generic|n6`、`--mcu-model`（人体或 COCO 模型均可）、`--mcu-model-ms`（虚拟延迟）、`--mcu-threshold`（默认 0.45）、`--soc-model`（人体或 COCO 模型）、`--ocr-dir`（PP-OCRv4 所在目录）。没装 ONNX Runtime 时 CMake 会跳过这部分（也可以用 `-DAGENT_WITH_ONNXRUNTIME=OFF` 关闭），模拟器回到按标注判断。

## 6. 去掉标注：物体、危险与读字

- **危险**（`label_for_detection`）：COCO 检测到车辆（自行车、汽车、摩托车、公交车、卡车）时，框高至少占画面 40%、且中心在画面中间一半，才算“危险”（车辆近在前方）。路边停着的车、远处的车都只算“物体”。行人与车道的关系、速度和方向还没考虑，这是最朴素的版本。
- **SoC 中模型**（`VisionSceneModel`）：80 类检测的结果汇总成一句描述，例如“前方有 9 辆汽车、4 个人、2 个红绿灯、1 辆公交车”，同时决定标签，优先级为危险 > 人 > 文字 > 物体。只有认脸（人名）和非车辆类危险（如台阶）还来自标注。
- **读字**（`PaddleOcr`）：按 PaddleOCR 自己的处理流程实现：
  - 检测：BGR 顺序，最长边不超过 960 且取 32 的倍数，ImageNet 均值和方差归一化，概率阈值 0.3，区域平均分 ≥ 0.6，按 `面积·1.5/周长` 外扩；
  - 识别：高度缩放到 48，归一化 `(x/255-0.5)/0.5`，贪心 CTC，类别 0 是空白，1–6623 是字典字符，6624 是空格；
  - 简化：文字区域只取水平矩形（连通域），不做旋转矩形，倾斜的字读得差一些；
  - SoC 只采用置信度 ≥ 0.85 的行，避免把读错的字交给翻译。
- **应用**：轻触（“看一看”）时，画面里有文字就读出来；是外文就请 Agent 翻译，中模型答不了，于是交给手机或云端。没有文字时，描述画面。
- **手势**：暂未接入。Model Zoo 里的手部关键点模型只有 TFLite 格式，还需要先做手掌检测；ONNX Runtime 跑不了 TFLite，要么转换格式，要么接入 TFLite 运行时。
- **验证**（`sim/tools/make_demo_video.sh` 生成视频，`make_session.sh` 打包成 `real_vision.tar`，场景脚本里只有佩戴者的动作）：
  - 街景：SoC 描述“前方有 9 辆汽车、4 个人、2 个红绿灯、1 辆公交车”；
  - 霓虹招牌：OCR 读出“BOULEVARD”，送去翻译。手写体的“Hotel”读成了“Hetee”（置信度 0.84），被 0.85 的门槛挡掉；
  - 双核把关：MCU 的 192 人体模型在霓虹招牌上误检出“人”（75%），连续两帧后唤醒了 SoC；SoC 用 480 模型复核，判定没有人，熟人提醒不打扰用户。MCU 判断要宽、SoC 复核要严，这次正好体现了出来；
  - 局限：街景照片里的“HOTEL”招牌太小，缩到 960 后字高约 10 像素，读不出来。识别小字需要更高的检测分辨率或先放大局部，这会增加 SoC 的耗时。
- **主机耗时**（Apple M 系列 CPU，仅供参考）：192 人体约 1–1.5 ms，480 COCO 约 8 ms，OCR 整图约 50–250 ms（取决于文字行数）。

第一视角视频上的评估和据此做的修正（只对离得近的人触发、自身遮挡过滤、街景外类别的置信度门槛、OCR 忽略区域）见 [pov-datasets.md](pov-datasets.md)。

## 7. 后续

- 用 Developer Cloud 实测 st_yoloxn 192 在 N6 上的延迟和功耗，替换估计值。
- 画面比例：ST 的配置是直接拉伸。8:3 这类宽画面拉成 1:1 后人会被压扁，框偏小、置信度下降。产品上应让传感器输出比例接近模型输入，或在 ISP 里先裁剪。
- 认脸：接入人脸检测（Model Zoo 的 BlazeFace，Apache-2.0；或 YuNet），再加人脸特征比对，让熟人提醒不再依赖标注。
- 手势：接入 TFLite 运行时，或把手掌检测和手部关键点模型转成 ONNX。
- 危险：加入多帧跟踪（框变大即接近），把“前方有车”升级为“车在靠近”。
- 小字：OCR 检测分辨率可调，或先由检测模型找出招牌区域再放大识别。
- 语音唤醒放到低功耗通路（独立的唤醒词模型，例如 Model Zoo 里的音频事件检测类模型），与视觉的 1 fps 占空比分开评估功耗。

## 8. 资料来源

- STM32 Model Zoo：<https://stm32ai.st.com/model-zoo/>，<https://github.com/STMicroelectronics/stm32ai-modelzoo>
- 目标检测模型许可：<https://github.com/STMicroelectronics/stm32ai-modelzoo/blob/main/object_detection/LICENSE.md>
- Model zoo services（训练、后处理代码）：<https://github.com/STMicroelectronics/stm32ai-modelzoo-services>
- STM32N6 目标检测入门工程：<https://github.com/STMicroelectronics/STM32N6-GettingStarted-ObjectDetection>
- 部署 Ultralytics YOLO 到 STM32N6：<https://wiki.st.com/stm32mcu/wiki/AI%3AHow_to_deploy_Ultralytics_YOLO_models_to_STM32N6>
- Model zoo 模型部署到 STM32N6（社区教程）：<https://community.st.com/stm32-mcus-60/how-to-run-ai-models-from-model-zoo-on-stm32n6-153170>
- 模型性能与功耗（ST wiki）：<https://wiki.st.com/stm32mcu/wiki/AI%3ASTM32Cube.AI%20model%20performances>
- STM32N6 介绍（ST 博客）：<https://blog.st.com/de/stm32n6/>
- Neural-ART 概览：<https://www.st.com/content/dam/st-developer-zone/st-edge-ai-suite/edge-ai-explained/pdf/presentation-ST-neural-art-accelerator-overview.pdf>
- 产品页：<https://www.st.com/en/microcontrollers-microprocessors/stm32n647x0.html>，<https://www.st.com/en/microcontrollers-microprocessors/stm32n647b0.html>，<https://www.st.com/en/microcontrollers-microprocessors/stm32n657a0.html>，<https://www.st.com/en/microcontrollers-microprocessors/stm32n647i0.html>，<https://www.st.com/en/microcontrollers-microprocessors/stm32n647l0.html>
- 数据手册 DS14791：<https://www.st.com/resource/en/datasheet/stm32n645i0.pdf>
- AN6000（电源设计，含 Stop 功耗）：<https://www.st.com/resource/en/application_note/an6000-how-to-build-the-discrete-power-supply-for-stm32n6-mcus-stmicroelectronics.pdf>
- CamThink NeoEyes NE301（N6 + U0 的低功耗相机）：<https://www.cnx-software.com/2025/11/06/camthink-neoeyes-ne301-an-ultra-low-power-stm32n6-based-edge-ai-camera/>
- ST Community 部署问题帖：<https://community.st.com/edge-ai-134/issues-with-custom-model-object-detection-on-stm32n6570-dk-164707>，<https://community.st.com/t5/edge-ai/issue-with-deploying-object-detection-project-on-stm32n6-dk/td-p/782658>
- PaddleOCR（预处理 `ppocr/data/imaug/operators.py`、后处理 `ppocr/postprocess/db_postprocess.py` 与 `rec_postprocess.py`、字典 `ppocr/utils/ppocr_keys_v1.txt`，Apache-2.0）：<https://github.com/PaddlePaddle/PaddleOCR>
- PP-OCRv4 ONNX 模型（RapidOCR，Apache-2.0）：<https://huggingface.co/SWHL/RapidOCR>
- COCO 80 类模型配置（三个 anchor）：<https://github.com/STMicroelectronics/stm32ai-modelzoo/blob/main/object_detection/st_yoloxn/ST_pretrainedmodel_public_dataset/coco_2017_80_classes/st_yoloxn_d100_w025_480/st_yoloxn_d100_w025_480_config.yaml>
- 训练端后处理（`yolo_head`、默认 anchor）：<https://github.com/STMicroelectronics/stm32ai-modelzoo-services/blob/main/object_detection/tf/src/postprocessing/postprocess.py>，<https://github.com/STMicroelectronics/stm32ai-modelzoo-services/blob/main/object_detection/tf/src/utils/parse_config.py>
- 验证用照片（CC0）：<https://commons.wikimedia.org/wiki/File:Pedestrians_on_a_crosswalk_(Unsplash).jpg>
- 验证用照片（公共领域）：<https://commons.wikimedia.org/wiki/File:Boulevard_Hotel_(Neon_sign),_Miami_Beach.jpg>
