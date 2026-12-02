# 第一视角（POV）测试素材与评估

眼镜看到的是佩戴者的第一视角：画面随头部和车把晃动，自己的手、车把、腿会入镜，人群和招牌离得很近。合成画面和静态照片测不出这些问题，所以这里收集了骑电动车、骑自行车、骑摩托和步行的第一视角视频，全部是宽屏（16:9），用来回放评估模拟器里的真实模型。用法见 [glasses-sim.md](glasses-sim.md)，模型选型见 [mcu-perception.md](mcu-perception.md)。

## 1. 素材清单

全部来自 Wikimedia Commons，均为 CC BY 许可（可商用，需署名）。下载的是 480p 转码版（854×480），从指定时间起截取 75 秒，重新编码为 H.264。素材不进仓库：

```bash
sim/tools/fetch_pov_clips.sh          # 下载到 sim/media/pov/，并生成 ATTRIBUTION.txt（署名）
```

| 片段 | 场景 | 作者 | 许可 | 原始分辨率 | 起点 |
| --- | --- | --- | --- | --- | --- |
| `scooter_ljubljana` | 电动踏板车通勤，车把视角，最接近外卖骑手 | Oddspite rides | CC BY 4.0 | 1920×1080 | 90 s |
| `bike_china` | 中国城市骑行：路口、车流、行人 | bike bike nudge nudge | CC BY 3.0 | 1920×1080 | 60 s |
| `bike_berlin` | 柏林 Alexanderplatz：密集行人、地铁站名、商店招牌（左上角有频道水印） | Berlin360° | CC BY 3.0 | 3840×2160 | 120 s |
| `walk_nanjing_road` | 雨天上海南京路步行：人群、雨伞、中文路牌、骑电动车的人 | Walking China | CC BY 3.0 | 3840×2160 | 40 s |
| `walk_shanghai_night` | 上海夜间步行：低照度、车流、霓虹 | AmbienceX | CC BY 3.0 | 1920×1080 | 60 s |
| `moto_slovenia` | 摩托头盔视角，乡间道路（左下角叠加了海拔和里程） | Big Mark Moto | CC BY 3.0 | 1920×1080 | 120 s |
| `walk_macao` | 澳门庙宇：右起横排的繁体匾额 | Nomadik Footprints | CC BY 3.0 | 3840×2160 | 10 s |

原始页面：

- [Daily Scooter Commute in Ljubljana – Episode 380](https://commons.wikimedia.org/wiki/File:Daily_Scooter_Commute_in_Ljubljana_%E2%80%93_Episode_380_-_POV_Ride_Experience.webm)
- [First-person videos from within the US and China](https://commons.wikimedia.org/wiki/File:First-person_videos_from_within_the_US_and_China_%E2%80%93_What_does_biking_infrastructure_look_like_in_China.webm)
- [Discover Berlin by bike - Alexanderplatz](https://commons.wikimedia.org/wiki/File:Discover_Berlin_by_bike-_Alexanderplatz_%26_Fernsehturm_-_Die_Tage_werden_wieder_l%C3%A4nger_-_endlich.webm)
- [Walking China - Nanjing Road](https://commons.wikimedia.org/wiki/File:Walking_China_-_A_Short_Stroll_Along_Nanjing_Road,_THE_Most_Famous_Shopping_Street_in_Shanghai.webm)
- [Explore Shanghai's Most Famous Shopping Street at Night](https://commons.wikimedia.org/wiki/File:Explore_Shanghai%27s_Most_Famous_Shopping_Street_at_Night_on_Foot_-_China_Walking_Tour.webm)
- [Yamaha XSR 125 Slovenian Countryside Ride](https://commons.wikimedia.org/wiki/File:Yamaha_XSR_125_Slovenian_Countryside_Ride,_Exhaust_Sound.webm)
- [13h30 in Macao](https://commons.wikimedia.org/wiki/File:13h30_in_Macao.webm)

下载时注意：Commons 对频繁请求会返回 429。脚本逐个整段下载 480p 转码，每条之间停 15 秒，并带上说明用途的 User-Agent；不要用 ffmpeg 直接远程跳转截取，那样会发出大量范围请求。

**缺口**：Commons 上没有找到许可清楚的“外卖骑手第一视角”视频，搜到的配送视频都是第三人称或新闻片段。最接近的是 `scooter_ljubljana`（踏板车车把视角）和 `walk_nanjing_road`（画面里有穿雨衣骑电动车的人）。要做贴近外卖场景的评估，最可靠的办法是自己采集：头盔或眼镜原型上装运动相机，在获得同意的前提下录制配送路线。公开的第一视角数据集（如 Ego4D、EPIC-KITCHENS）需要签署使用协议或限定非商用，使用前要核对许可。

## 2. 评估方法

```bash
sim/tools/fetch_models.sh --accept-st-license --ocr
sim/tools/eval_pov.sh                 # 每条片段一行 Markdown 结果
```

每条片段都用真实模型跑：MCU 用 STM32N6 配置和 192 人体检测模型（每秒 1 帧），SoC 用 COCO 80 类 480 模型加 PP-OCRv4。场景脚本（`make_session.sh … pov_taps` 生成的包里的 `scenario.txt`）里只有“每 15 秒轻触一次”（相当于问“前面是什么”），其余全部由画面决定。片段目录里的 `<名字>.ocr_ignore` 记录了视频自带叠加层的位置，评估时作为 `--ocr-ignore` 传入。

## 3. 结果

修正前（第一次运行）与修正后的对比。触发次数包含 4 次轻触，“其中靠视觉”是 MCU 由画面主动唤醒 SoC 的次数：

| 片段 | 触发（前→后） | 其中靠视觉（后） | SoC 清醒（前→后） | 平均功耗（前→后） | 读到的文字（后，节选） |
| --- | --- | --- | --- | --- | --- |
| bike_berlin | 9→7 | 2 | 70%→44% | 368→249 mW | （频道水印已屏蔽） |
| bike_china | 9→5 | 0 | 71%→36% | 373→205 mW | |
| moto_slovenia | 8→8 | 3 | 55%→55% | 298→298 mW | （海拔叠加已屏蔽） |
| scooter_ljubljana | 9→6 | 1 | 68%→40% | 360→226 mW | 60 |
| walk_macao | 9→8 | 3 | 66%→51% | 352→281 mW | 波杨不海 思流外中；卓悦 |
| walk_nanjing_road | 9→6 | 1 | 71%→35% | 373→203 mW | 除特种车辆外；司公羅惠 |
| walk_shanghai_night | 8→7 | 2 | 54%→47% | 296→258 mW | STORY；大民 |

功耗是按 [mcu-perception.md](mcu-perception.md) 的估算参数算出的相对值，不是实测值。

## 4. 发现与修正

| 问题 | 原因 | 修正 |
| --- | --- | --- |
| 人一多就频繁唤醒 SoC，清醒比例达 54–71% | “熟人检测”对画面里任何人都触发 | 只响应离得近的人：检测框高至少占画面 30%（`LabelSkill` 的 `min_height`） |
| 骑行一开始就“检测到人”，SoC 复核又说没人 | 车把上骑手自己的手套、手臂被当成人 | 自身遮挡过滤 `is_ego_body`：贴着画面底部、只在下半部分的人框，或宽远大于高的人框，都不算人。MCU 触发和 SoC 人数统计都用这条规则 |
| 夜景、杂乱画面里出现“飞机”“马”“火车” | 80 类小模型在街景以外的类别上误报 | 这些类别（`implausible_outdoors`）要求置信度 ≥ 0.8；常见类别补了中文名 |
| 频道水印、海拔叠加被读出来并拿去翻译 | 录制视频自带叠加层 | `--ocr-ignore x0,y0,x1,y1` 屏蔽指定区域，区域记录在素材清单里 |

修正后，中国街口和南京路这类人多的场景，SoC 清醒比例降到 35% 左右，平均功耗降低约 45%；中文路牌照常读出。

## 5. 仍未解决

- **右起横排的老式匾额**：“海不揚波”被读成“波杨不海”，“惠羅公司”被读成“司公羅惠”。OCR 默认从左往右排字，不知道传统匾额从右往左写，繁体字还会被识别成简体（“揚”成了“杨”）。需要判断书写方向，或用繁体识别模型。
- **摩托高速时的运动模糊**：树影被误检成人（每 75 秒约 3 次）。单帧规则解决不了，需要多帧一致性（例如连续几帧位置相近才算），或者让 MCU 在高速移动时提高阈值。
- **夜间读字**：低照度下只读出零星几个词。ISP 的降噪和曝光策略、OCR 的检测分辨率都会影响结果。
- **街景小字**：远处招牌在 480p 素材和 960 的检测上限下太小。真实眼镜的传感器分辨率更高，可以在 SoC 上局部放大再识别。
