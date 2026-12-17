#include "viewer.hpp"

namespace agent::glasses {

const char* viewer_page() {
    return R"HTML(<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>眼镜模拟器</title>
<style>
:root {
  --bg: #0f1115; --panel: #171a21; --line: #262a33; --text: #e6e8ec; --dim: #8a909c;
  --hud: #7dffb0; --warn: #ffb547; --bad: #ff6b6b; --ok: #4cd97b; --accent: #6aa8ff;
}
* { box-sizing: border-box; }
body { margin: 0; background: var(--bg); color: var(--text);
  font: 14px/1.45 -apple-system, "PingFang SC", "Noto Sans CJK SC", system-ui, sans-serif; }
header { display: flex; flex-wrap: wrap; gap: 8px 16px; align-items: center; padding: 10px 16px;
  border-bottom: 1px solid var(--line); }
header h1 { font-size: 16px; margin: 0 8px 0 0; font-weight: 600; }
.chip { padding: 2px 10px; border-radius: 999px; background: var(--panel); border: 1px solid var(--line);
  color: var(--dim); font-size: 12px; white-space: nowrap; }
.chip b { color: var(--text); font-weight: 600; }
.chip.on b { color: var(--ok); } .chip.warn b { color: var(--warn); }
main { display: grid; grid-template-columns: minmax(0, 1fr) 360px; gap: 16px; padding: 16px; align-items: start; }
.cols3 { display: grid; grid-template-columns: repeat(3, minmax(0, 1fr)); gap: 16px; }
.cols3 h3 { font-size: 12px; font-weight: 600; color: var(--accent); margin: 0 0 6px; }
.pair2 { display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 16px; align-items: start; }
@media (max-width: 1100px) { .pair2 { grid-template-columns: 1fr; } }
@media (max-width: 700px) { .cols3 { grid-template-columns: 1fr; } }
@media (max-width: 900px) { main { grid-template-columns: 1fr; } }
.panel { background: var(--panel); border: 1px solid var(--line); border-radius: 10px; padding: 12px; }
.panel h2 { font-size: 12px; font-weight: 600; color: var(--dim); margin: 0 0 8px; letter-spacing: .04em; }
.stack { display: flex; flex-direction: column; gap: 16px; min-width: 0; }

/* The view through the glasses: camera + display overlay. */
.view { position: relative; border-radius: 10px; overflow: hidden; background: #000; line-height: 0; }
.view img { width: 100%; display: block; }
.lens { position: absolute; top: 6%; right: 5%; width: 42%; min-height: 22%; padding: 10px 14px;
  border-radius: 10px; background: rgba(0, 30, 12, .28); border: 1px solid rgba(125, 255, 176, .25);
  line-height: 1.4; backdrop-filter: blur(1px); }
.lens .line { color: var(--hud); font-size: clamp(13px, 1.7vw, 20px); font-weight: 600;
  text-shadow: 0 0 6px rgba(125, 255, 176, .7), 0 0 1px #000; transition: opacity .6s; }
.lens .line.mcu::before { content: "MCU "; font-size: .55em; opacity: .7; }
.lens .line.soc::before { content: "SoC "; font-size: .55em; opacity: .7; }
.lens .icons { display: flex; gap: 8px; justify-content: flex-end; font-size: 12px; color: var(--hud); opacity: .85; }
.caption { position: absolute; left: 50%; bottom: 6%; transform: translateX(-50%); max-width: 80%;
  padding: 6px 14px; border-radius: 8px; background: rgba(0, 0, 0, .65); color: #fff; line-height: 1.4;
  font-size: clamp(13px, 1.6vw, 18px); transition: opacity .6s; }
.badge { position: absolute; left: 10px; top: 10px; line-height: 1.4; font-size: 12px; padding: 2px 8px;
  border-radius: 6px; background: rgba(0, 0, 0, .55); color: #fff; }
.taps { display: grid; grid-template-columns: 1fr 1fr; gap: 12px; }
.tap { position: relative; background: #000; border-radius: 8px; overflow: hidden; line-height: 0; aspect-ratio: 4 / 3; }
.tap img { width: 100%; height: 100%; object-fit: contain; }
.tap img.pixel { image-rendering: pixelated; }
/* The H.264 page: the camera draws into this canvas; the taps and the MCU
   thumbnail are derived from it in the browser, not streamed separately. */
#camCanvas { width: 100%; display: block; background: #000; }
.tap canvas { width: 100%; height: 100%; object-fit: contain; display: block; }
.tap canvas.pixel { image-rendering: pixelated; }
.boxes { position: absolute; inset: 0; pointer-events: none; }
.box { position: absolute; border: 2px solid #ffd84d; border-radius: 2px; box-shadow: 0 0 0 1px rgba(0,0,0,.5); }
.box span { position: absolute; left: -2px; top: -18px; font: 11px/16px ui-monospace, Menlo, monospace;
  background: #ffd84d; color: #000; padding: 0 4px; border-radius: 2px; white-space: nowrap; }
.tap .shade { position: absolute; inset: 0; display: flex; align-items: center; justify-content: center;
  background: rgba(10, 12, 16, .82); color: var(--dim); line-height: 1.4; font-size: 13px; }
.sub { font-size: 12px; color: var(--dim); margin-top: 6px; }

/* The micro-display itself (monochrome green panel). Dragging it left/right
   steers the head (the IMU's sustained yaw rate), so a head-controlled app --
   the archery game -- can be played with the mouse. */
#oledImg { width: 100%; aspect-ratio: 640 / 480; display: block; background: #000; border-radius: 10px;
  outline: 1px solid #262a33; image-rendering: pixelated; cursor: ew-resize; touch-action: none; }
/* What the wearer sees: the camera with the display added over it at the
   display's real angular size, through a tinted waveguide. */
#compositeCanvas { width: 100%; display: block; background: #000; border-radius: 10px;
  outline: 1px solid #262a33; margin-top: 8px; }
.drv { margin-top: 6px; font-size: 12px; }
.dcs { margin-top: 6px; font: 11px/1.45 ui-monospace, Menlo, monospace; color: #59606c; white-space: pre; overflow: hidden; }
.oled { background: #000; border-radius: 8px; padding: 10px 12px; min-height: 120px;
  font-family: ui-monospace, "SF Mono", Menlo, monospace; color: var(--hud); font-size: 13px; }
.oled div { white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
.oled .src { color: #3d8a5d; margin-right: 6px; }

.grid2 { display: grid; grid-template-columns: 1fr 1fr; gap: 4px 12px; font-size: 13px; }
.grid2 span:nth-child(odd) { color: var(--dim); }
.controls { display: flex; flex-direction: column; gap: 8px; }
.row { display: flex; gap: 6px; flex-wrap: wrap; }
input, select, button { font: inherit; color: var(--text); background: #0f1218; border: 1px solid var(--line);
  border-radius: 6px; padding: 6px 8px; }
input { flex: 1; min-width: 0; }
button { cursor: pointer; background: #1d2330; }
button:hover { border-color: var(--accent); }
canvas.plot { width: 100%; display: block; background: #0b0d11; border-radius: 6px; margin-top: 6px; }
.legend { display: flex; gap: 10px; font-size: 11px; color: var(--dim); margin-top: 4px; flex-wrap: wrap; }
.legend i { display: inline-block; width: 10px; height: 3px; margin-right: 4px; vertical-align: middle; }
.feat { display: grid; grid-template-columns: repeat(4, 1fr); gap: 4px 8px; font-size: 12px; margin-top: 8px; }
.feat span { color: var(--dim); } .feat b { color: var(--text); font-weight: 600; display: block; }
.ntable { width: 100%; border-collapse: collapse; font-size: 12px; margin-top: 6px; }
.ntable td { padding: 3px 4px; border-top: 1px solid var(--line); vertical-align: top; }
.ntable td.dim { color: var(--dim); white-space: nowrap; }
.lv { padding: 0 6px; border-radius: 4px; font-size: 11px; white-space: nowrap; background: #232836; color: var(--dim); }
.lv.show { color: var(--text); } .lv.alert { color: var(--warn); } .lv.ring { color: var(--bad); }
.compose { display: grid; grid-template-columns: auto 1fr 2fr auto; gap: 6px; margin-top: 8px; }
@media (max-width: 640px) { .compose { grid-template-columns: 1fr 1fr; } }
.pair { border: 1px dashed var(--accent); border-radius: 8px; padding: 8px 10px; margin-bottom: 8px; }
.pair .code { font: 600 30px/1.2 ui-monospace, Menlo, monospace; letter-spacing: .25em; color: var(--hud); margin-top: 4px; }
#log { height: 260px; overflow-y: auto; font: 12px/1.5 ui-monospace, Menlo, monospace; color: var(--dim); }
#log .t { color: #59606c; } #log .tag { color: var(--accent); }
#log .mcu .tag { color: var(--warn); } #log .soc .tag { color: var(--ok); }
</style>
</head>
<body>
<header>
  <h1>👓 眼镜模拟器</h1>
  <span class="chip">时间 <b id="t">0.0 s</b></span>
  <span class="chip" id="socChip">SoC <b id="soc">off</b></span>
  <span class="chip">Agent <b id="agent">idle</b></span>
  <span class="chip" id="linkChip">手机 <b id="link">未开启</b></span>
  <span class="chip">画面 <b id="scene">none</b></span>
  <span class="chip">平均 <b id="mw">0</b> mW · 续航 <b id="hours">–</b></span>
</header>
<main>
  <div class="stack">
    <div class="view">
      <canvas id="camCanvas" style="display:none"></canvas>
      <img id="camImg" alt="相机画面">
      <div class="boxes" id="camBoxes"></div>
      <span class="badge" id="camBadge">相机 30 fps</span>
      <div class="lens" id="lens"><div class="icons" id="icons"></div><div id="hudLines"></div></div>
      <div class="caption" id="caption" style="opacity:0"></div>
    </div>
    <div class="panel">
      <h2>统计</h2>
      <div class="cols3">
        <div><h3>MCU（常开）</h3><div class="grid2" id="statsMcu"></div></div>
        <div><h3>SoC</h3><div class="grid2" id="statsSoc"></div></div>
        <div><h3>手机 / 云端</h3><div class="grid2" id="statsPhone"></div></div>
      </div>
      <div class="sub" id="statsPower"></div>
    </div>
    <div class="pair2">
      <div class="panel">
        <h2>传感器（IMU 6 轴、佩戴检测、麦克风，MCU 读取）</h2>
        <div class="row">
          <span class="chip" id="imuChip">运动 <b id="imuAct">未接 IMU</b></span>
          <span class="chip">手机 GPS <b id="imuGps">–</b></span>
          <span class="chip" id="wearChip">佩戴 <b id="wear">–</b></span>
          <span class="chip">环境声 <b id="ambient">–</b></span>
          <span class="chip" id="soundChip">声音 <b id="sound">–</b></span>
        </div>
        <div class="row" id="pluginSensors"></div>
        <div class="feat">
          <div><span>头部角速度</span><b id="hRate">–</b></div><div><span>头部静止</span><b id="hStill">–</b></div>
          <div><span>俯仰（低头为正）</span><b id="hPitch">–</b></div><div><span>模糊帧 / 注视</span><b id="hCount">–</b></div>
        </div>
        <div class="feat">
          <div><span>波动</span><b id="fVar">–</b></div><div><span>振动</span><b id="fVib">–</b></div>
          <div><span>步频周期性</span><b id="fPer">–</b></div><div><span>步频</span><b id="fCad">–</b></div>
        </div>
        <canvas class="plot" id="imuAcc" height="96"></canvas>
        <div class="legend"><span><i style="background:#ff6b6b"></i>ax</span><span><i style="background:#4cd97b"></i>ay</span>
          <span><i style="background:#6aa8ff"></i>az</span><span><i style="background:#ffb547"></i>|a|</span>
          <span id="accRange">加速度 m/s² · 最近 4 s</span></div>
        <canvas class="plot" id="imuGyro" height="64"></canvas>
        <div class="legend"><span><i style="background:#ff6b6b"></i>gx</span><span><i style="background:#4cd97b"></i>gy</span>
          <span><i style="background:#6aa8ff"></i>gz</span><span id="gyroRange">角速度 rad/s</span></div>
        <div class="row" style="margin-top:8px">
          <button onclick="cmd('/motion still 0')">静止</button>
          <button onclick="cmd('/motion walk 4')">步行</button>
          <button onclick="cmd('/motion run 10')">跑步</button>
          <button onclick="cmd('/motion ride 18')">骑行</button>
          <button onclick="cmd('/motion vehicle 45')">乘车</button>
          <button onclick="cmd('/imu_fall')">IMU 跌倒</button>
        </div>
        <div class="row" style="margin-top:6px">
          <button onclick="cmd('/workout start')">开始跑步</button>
          <button onclick="cmd('/workout pause')">暂停</button>
          <button onclick="cmd('/workout resume')">继续</button>
          <button onclick="cmd('/workout end')">结束跑步</button>
          <select onchange="if (this.value) cmd('/workout ' + this.value); this.value = ''">
            <option value="">跑步时…</option><option value="view map">背景地图</option><option value="view nav">转向提示</option>
            <option value="view data">只看数据</option><option value="hr 185">心率 185</option><option value="hr auto">心率恢复</option>
            <option value="hr off">心率带断开</option><option value="hr on">心率带恢复</option>
          </select>
        </div>
        <div class="row" style="margin-top:6px">
          <button onclick="toggleWear()" id="wearBtn">摘下</button>
          <button onclick="cmd('/sound horn left_back 85')">左后方喇叭</button>
          <button onclick="cmd('/sound siren front 90')">警笛</button>
          <button onclick="cmd('/head turn left')">转头</button>
          <button onclick="cmd('/head dwell 30 4')">低头注视 4 s</button>
          <select onchange="if (this.value) cmd('/ambient ' + this.value); this.value = ''">
            <option value="">环境声…</option><option value="street">街道</option><option value="restaurant">餐厅</option>
            <option value="vehicle_cabin">车厢</option><option value="quiet_indoor">安静室内</option><option value="nature">自然</option>
          </select>
        </div>
        <div class="sub">按钮切换仿真的运动模式（含 GPS 速度）；MCU 每秒判断一次，切换约滞后 3 秒。</div>
      </div>
      <div class="panel">
        <h2>手机通知（iPhone ANCS → 眼镜 SoC 的蓝牙，SoC 过滤后交给 MCU 显示和振动）</h2>
        <div class="row">
          <span class="chip" id="ancsChip">蓝牙 <b id="ancs">–</b></span>
          <span class="chip">收到 / 显示 <b id="nCount">0 / 0</b></span>
          <span class="chip">蓝牙唤醒 SoC <b id="btWakes">0</b></span>
          <span class="chip">眼镜时间 <b id="nClock">–</b></span>
          <span class="chip" id="ringChip" style="display:none">📞 <b>来电提醒中（轻触静音）</b></span>
        </div>
        <div class="compose">
          <select id="nApp">
            <option value="com.tencent.xin social">微信</option>
            <option value="com.apple.MobileSMS social">短信</option>
            <option value="com.apple.mobilecal schedule">日历</option>
            <option value="com.apple.mobilemail email">邮件</option>
            <option value="com.taobao.taobao4iphone other">淘宝</option>
            <option value="com.netease.news news">新闻</option>
            <option value="com.alipay.iphoneclient business_finance">支付宝</option>
          </select>
          <input id="nTitle" placeholder="标题（发送人）" value="张三">
          <input id="nText" placeholder="正文" value="晚上一起吃饭吗">
          <button onclick="sendNotice()">推送</button>
        </div>
        <div class="row" style="margin-top:6px">
          <button onclick="cmd('/notify com.apple.MobileSMS social 95588 | 您的验证码是 386521，5 分钟内有效')">验证码短信</button>
          <button onclick="cmd('/notify com.apple.MobileSMS social 10690000 | 双十一大促，全场五折，回T退订')">短信广告</button>
          <button onclick="flood()">群消息 ×5</button>
          <button onclick="cmd('/notify com.tencent.xin social 李四 | 邀请你语音通话')">微信语音通话</button>
          <button onclick="cmd('/call 妈妈 8')">来电（不接）</button>
          <button onclick="cmd('/call 爸爸 4 answered')">来电（接听）</button>
        </div>
        <div class="row" style="margin-top:6px">
          <button onclick="toggleRange()" id="rangeBtn">手机走出蓝牙范围</button>
          <button onclick="cmd('/clock 23:30')">深夜 23:30</button>
          <button onclick="cmd('/clock 12:00')">中午 12:00</button>
          <button onclick="cmd('/tap')">轻触</button>
        </div>
        <table class="ntable" id="nRecent"></table>
        <table class="ntable" id="nApps"></table>
        <div class="sub">规则来自 --notify-rules，或连接的手机 App（设置 › AI 眼镜 › 通知转发）。深夜按钮配合免打扰规则使用。</div>
      </div>
    </div>
    <div class="panel">
      <h2>日志</h2>
      <div id="log"></div>
    </div>
  </div>
  <div class="stack">
    <div class="panel">
      <h2>两个核各自收到的画面（MIPI 分路）</h2>
      <div class="taps">
        <div>
          <div class="tap" id="mcuTap"><img class="pixel" id="mcuImg" alt="MCU"><canvas class="pixel" id="mcuCanvas" style="display:none"></canvas><div class="boxes" id="mcuBoxes"></div></div>
          <div class="sub" id="mcuSub">MCU · 1 fps · 64×48 灰度</div>
        </div>
        <div>
          <div class="tap"><img id="socImg" alt="SoC"><canvas id="socCanvas" style="display:none"></canvas><div class="shade" id="socShade">SoC 休眠 · CSI 关闭</div></div>
          <div class="sub" id="socSub">SoC · 10 fps · 仅清醒时</div>
        </div>
      </div>
    </div>
    <div class="panel">
      <h2>眼镜显示屏</h2>
      <div class="pair" id="pairBanner" style="display:none">
        <div class="sub" style="margin:0">手机 App：设置 › AI 眼镜 › 打开“连接 AI 眼镜” → 输入配对码</div>
        <div class="code" id="pairCode">––––––</div>
      </div>
      <img id="oledImg" alt="显示屏像素">
      <div class="sub" style="margin-top:8px">合成预览 · 相机画面 + 显示屏（按 24° / 78° 视场缩放，黑像素在光波导上透明）</div>
      <canvas id="compositeCanvas" width="640" height="360"></canvas>
      <div class="sub" id="hudLayers">640×480 MicroLED · 黑色像素不发光（在光波导上是透明的）· 在画面上按住左右拖动＝转头</div>
      <div class="grid2 drv" id="panelInfo"></div>
      <div class="dcs" id="dcsTrace"></div>
      <div class="sub" style="margin-top:8px">显示记录</div>
      <div class="oled" id="oled"></div>
    </div>
    <div class="panel">
      <h2>控制</h2>
      <div class="controls">
        <div class="row">
          <input id="say" placeholder="对眼镜说话（会先说唤醒词）">
          <button onclick="sayIt()">说</button>
        </div>
        <div class="row">
          <button onclick="cmd('/wake')">唤醒词</button>
          <button onclick="cmd('/tap')">轻触</button>
          <button onclick="cmd('/fall')">跌倒</button>
          <button onclick="cmd('/status')">状态</button>
        </div>
        <div class="row">
          <select id="label">
            <option value="none">画面：无</option><option value="person">人</option>
            <option value="text">文字</option><option value="hazard">危险</option>
            <option value="hand_gesture">手势</option><option value="object">物体</option>
            <option value="road">道路</option>
          </select>
          <input id="detail" placeholder="细节（人名、文字…）">
          <button onclick="scene()">标注</button>
        </div>
        <div class="row">
          <button onclick="cmd('/scene object qr:wanyi-menu://外婆家?table=12'); setTimeout(() => cmd('/tap'), 400)">扫点菜码</button>
          <button onclick="cmd('/scene object qr:wxp://f2f0abc'); setTimeout(() => cmd('/tap'), 400)">扫收款码</button>
          <button onclick="cmd('/swipe b')">后滑</button>
          <button onclick="cmd('/swipe f')">前滑</button>
          <button onclick="cmd('下单')">说“下单”</button>
          <button onclick="cmd('确认')">说“确认”</button>
        </div>
        <div class="row">
          <button onclick="cmd('导航到星巴克')">说“导航到星巴克”</button>
          <button onclick="cmd('结束导航')">说“结束导航”</button>
          <button onclick="cmd('/scene none')">清空画面</button>
          <button onclick="cmd('/ui_demo 1')">图标一览</button>
          <button onclick="cmd('/ui_demo 2')">组件一览</button>
          <button onclick="cmd('/ui_demo off')">关闭一览</button>
        </div>
        <div class="sub">视频画面由模拟模型“识别”：用标注（或场景脚本）告诉模型画面里是什么。</div>
      </div>
    </div>
  </div>
</main>
<script>
const $ = id => document.getElementById(id);
let det = null;       // Latest MCU perception {t, label, score, boxes}
const hud = [];       // {text, src, t} (simulation ms)
const oled = [];
let simNow = 0;
let speech = null;    // {text, t}
let videoMode = 'jpeg';  // 'h264' once the camera decodes from the stream
let videoFrames = 0;     // pictures decoded from the H.264 stream so far
let mcuSquare = 0;       // N6 NN pipe: a square input; 0 = 64x48 luma

// The camera view is an H.264 stream (Annex-B) decoded with WebCodecs: no
// per-frame request, and the browser decodes on its own thread. The MCU and
// SoC taps are copies of the same picture drawn into small canvases, so they
// cost the server nothing. Without WebCodecs the page falls back to JPEG
// polling at 15 fps, which is what it always did.
const camCanvas = $('camCanvas');
const camCtx = camCanvas.getContext('2d', { alpha: false });
const socCanvas = $('socCanvas');
const socCtx = socCanvas.getContext('2d', { alpha: false });
const mcuCanvas = $('mcuCanvas');
const mcuCtx = mcuCanvas.getContext('2d', { alpha: false });

// Each view fetches the newest frame, then the next one after a pause.
function feed(id, name, interval) {
  const img = $(id);
  const next = () => setTimeout(() => { img.src = '/frame/' + name + '.jpg?' + Date.now(); }, interval);
  img.onload = () => { next(); if (id === 'camImg') drawComposite(); };
  img.onerror = () => setTimeout(next, 500);
  next();
}

// Copies the camera picture into the two taps: MCU at ~1 fps as a tiny
// grayscale thumbnail, the SoC at ~10 fps while it is awake.
let lastMcuDraw = 0, lastSocDraw = 0, socAwake = false;
function deriveTaps(now) {
  const w = camCanvas.width, h = camCanvas.height;
  if (!w || !h) return;
  if (now - lastMcuDraw >= 1000) {
    lastMcuDraw = now;
    const side = mcuSquare || 64;
    const mh = mcuSquare ? side : 48;
    if (mcuCanvas.width !== side || mcuCanvas.height !== mh) {
      mcuCanvas.width = side; mcuCanvas.height = mh;
      $('mcuTap').style.aspectRatio = side + ' / ' + mh;
    }
    mcuCtx.imageSmoothingEnabled = true;
    mcuCtx.filter = 'grayscale(1)';
    mcuCtx.drawImage(camCanvas, 0, 0, side, mh);
    mcuCtx.filter = 'none';
  }
  if (socAwake && now - lastSocDraw >= 100) {
    lastSocDraw = now;
    if (socCanvas.width !== w || socCanvas.height !== h) {
      socCanvas.width = w; socCanvas.height = h;
    }
    socCtx.drawImage(camCanvas, 0, 0, w, h);
  }
}

// Finds the SPS in an Annex-B access unit and builds the WebCodecs codec
// string from its profile/constraints/level, so any profile decodes.
function codecFromSps(au) {
  for (let i = 0; i + 4 < au.length; ++i) {
    let len = 0;
    if (au[i] === 0 && au[i + 1] === 0 && au[i + 2] === 1) len = 3;
    else if (au[i] === 0 && au[i + 1] === 0 && au[i + 2] === 0 && au[i + 3] === 1) len = 4;
    else continue;
    const nal = i + len;
    if (nal + 4 > au.length || (au[nal] & 0x1f) !== 7) continue;
    const hex = b => b.toString(16).padStart(2, '0');
    return 'avc1.' + hex(au[nal + 1]) + hex(au[nal + 2]) + hex(au[nal + 3]);
  }
  return '';
}

// Starts reading the H.264 stream and decoding it. Resolves true once the
// first picture is on the canvas (so the caller knows whether to fall back),
// false when the browser cannot decode or the stream does not start in time.
// The reader keeps running in the background after that.
function startH264() {
  const ready = {};
  ready.promise = new Promise(resolve => { ready.resolve = resolve; });
  if (typeof VideoDecoder === 'undefined') {
    ready.resolve(false);
    return ready.promise;
  }
  let first = true;
  let timer = setTimeout(() => { if (first) ready.resolve(false); }, 2500);

  (async () => {
    let stream;
    try {
      const res = await fetch('/stream/camera.h264');
      if (!res.ok || !res.body) return false;
      stream = res.body;
    } catch { return false; }

    const reader = stream.getReader();
    const queue = [];          // received bytes not yet parsed
    let queuedBytes = 0;
    let decoder = null;
    let keySeen = false;
    let dropped = 0;
    let timestamp = 0;

    const startCode = (b, i) => {
      if (i + 3 > b.length || b[i] || b[i + 1]) return 0;
      if (b[i + 2] === 1) return 3;
      if (i + 4 <= b.length && b[i + 2] === 0 && b[i + 3] === 1) return 4;
      return 0;
    };
    // Pulls out every complete access unit (a picture between two AUDs).
    const takeUnits = buf => {
      const units = [];
      let start = -1, pos = 0;
      for (;;) {
        const len = startCode(buf, pos);
        if (!len) { if (pos + 3 > buf.length) break; ++pos; continue; }
        const nal = pos + len;
        if (nal >= buf.length) break;
        if ((buf[nal] & 0x1f) === 9) {         // access unit delimiter
          if (start >= 0) units.push(buf.subarray(start, pos));
          start = pos;
        }
        pos = nal + 1;
      }
      return { units, rest: start >= 0 ? buf.subarray(start) : new Uint8Array(0) };
    };
    const hasIdr = au => {
      for (let i = 0; i + 4 < au.length;) {
        const len = startCode(au, i);
        if (!len) { ++i; continue; }
        if ((au[i + len] & 0x1f) === 5) return true;
        i += len + 1;
      }
      return false;
    };

    try {
      for (;;) {
        const { value, done } = await reader.read();
        if (done) break;
        queue.push(value); queuedBytes += value.length;
        if (queuedBytes < 2048) continue;      // parse in ~2 KB steps
        const all = new Uint8Array(queuedBytes);
        let off = 0;
        for (const q of queue) { all.set(q, off); off += q.length; }
        queue.length = 0; queuedBytes = 0;
        const { units, rest } = takeUnits(all);
        if (rest.length) { queue.push(rest); queuedBytes = rest.length; }
        for (const au of units) {
          const key = hasIdr(au);
          const codec = codecFromSps(au) || 'avc1.42E01E';
          if (decoder === null) {
            decoder = new VideoDecoder({
              output: frame => {
                if (first) {
                  // Size the canvas before the first draw, or it is clipped.
                  first = false;
                  clearTimeout(timer);
                  camCanvas.width = frame.displayWidth;
                  camCanvas.height = frame.displayHeight;
                  showH264();
                  ready.resolve(true);
                }
                camCtx.drawImage(frame, 0, 0);
                frame.close();
                videoFrames++;
                deriveTaps(performance.now());
                drawComposite();
              },
              error: e => {
                console.warn('H.264 解码出错，改用 JPEG', e);
                if (first) { first = false; clearTimeout(timer); ready.resolve(false); }
                fallBackToJpeg();
              },
            });
            decoder.configure({ codec, avc: { format: 'annexb' }, optimizeForLatency: true });
          }
          if (decoder.state !== 'configured') continue;
          // A decoder that cannot keep up is reset, not grown: skip to the
          // next keyframe instead of accumulating latency.
          if (decoder.decodeQueueSize > 8) {
            if (++dropped > 3) {
              try {
                decoder.reset();
                decoder.configure({ codec, avc: { format: 'annexb' }, optimizeForLatency: true });
              } catch {}
              dropped = 0;
              keySeen = false;
            }
          }
          if (!keySeen) { if (!key) continue; keySeen = true; }
          decoder.decode(new EncodedVideoChunk({ type: key ? 'key' : 'delta', timestamp: timestamp++, data: au }));
        }
      }
    } catch (e) {
      console.warn('H.264 流中断', e);
      if (first) { first = false; clearTimeout(timer); ready.resolve(false); }
      fallBackToJpeg();
    }
    return true;
  })().then(ok => {
    if (!ok) { clearTimeout(timer); first = false; ready.resolve(false); }
  });
  return ready.promise;
}

// The taps (MCU and SoC) are this same picture sampled in the browser, so
// they can only be shown once H.264 is decoding.
let jpegFeedsOn = false, switched = false;
function showH264() {
  if (switched) return;
  switched = true;
  videoMode = 'h264';
  camCanvas.style.display = 'block';
  $('camImg').style.display = 'none';
  $('mcuImg').style.display = 'none';
  $('socImg').style.display = 'none';
  $('mcuCanvas').style.display = 'block';
  $('socCanvas').style.display = 'block';
  // The SoC tap is a full copy of the picture, so size it now: the shade
  // covers it until the SoC wakes.
  if (socCanvas.width !== camCanvas.width || socCanvas.height !== camCanvas.height) {
    socCanvas.width = camCanvas.width;
    socCanvas.height = camCanvas.height;
  }
}
function fallBackToJpeg() {
  if (switched) { switched = false; }
  videoMode = 'jpeg';
  camCanvas.style.display = 'none';
  $('camImg').style.display = 'block';
  $('mcuCanvas').style.display = 'none';
  $('socCanvas').style.display = 'none';
  $('mcuImg').style.display = '';
  $('socImg').style.display = '';
  if (!jpegFeedsOn) {
    jpegFeedsOn = true;
    feed('camImg', 'camera', 60);
    feed('mcuImg', 'mcu', 400);
    feed('socImg', 'soc', 90);
  }
}

// Which transport the page is actually using, for the badge.
function startCamera() {
  startH264().then(ok => {
    if (!ok) fallBackToJpeg();
  });
}
startCamera();

function cmd(line) { fetch('/cmd', { method: 'POST', body: line }); }
function sayIt() { const v = $('say').value.trim(); if (v) { cmd(v); $('say').value = ''; } }
$('say').addEventListener('keydown', e => { if (e.key === 'Enter') sayIt(); });
function scene() { cmd(('/scene ' + $('label').value + ' ' + $('detail').value).trim()); }

// Mouse-drag steering: press and drag on the display to turn the head. The drag
// speed maps to a sustained yaw rate (rad/s) sent as /head rotate; releasing
// sets it to 0, so the head is still and a head-controlled app can aim. This is
// the continuous control the discrete 转头/低头 buttons cannot give.
//
// The rate decays on its own when the pointer stops moving: a drag that halts
// without lifting must stop the head too, or the last non-zero rate would keep
// it spinning. A short timer flushes it to 0 once no pointermove has arrived.
(function headDrag() {
  const img = $('oledImg');
  let dragging = false, lastX = 0, lastT = 0, sending = false, idle = null;
  const maxRate = 3.0;  // rad/s at the edge of a fast drag; the IMU integrates it to yaw
  const send = (rate) => { if (!sending) { sending = true; cmd('/head rotate ' + rate.toFixed(2));
    setTimeout(() => { sending = false; }, 30); } };
  // No movement for this long means the drag stopped where it is: stop the head.
  const armIdle = () => {
    clearTimeout(idle);
    idle = setTimeout(() => { if (dragging) send(0); }, 90);
  };
  img.addEventListener('pointerdown', (e) => {
    dragging = true; lastX = e.clientX; lastT = performance.now();
    img.setPointerCapture(e.pointerId);
    e.preventDefault();
  });
  img.addEventListener('pointermove', (e) => {
    if (!dragging) return;
    const now = performance.now();
    const dt = Math.max(1, now - lastT);
    // Horizontal speed in px/ms -> a yaw rate. Dragging right turns right
    // (negative, since positive yaw is left); a full-width swipe in ~0.3 s is a
    // brisk turn.
    const vx = (e.clientX - lastX) / dt;             // px per ms
    const rate = Math.max(-maxRate, Math.min(maxRate, -vx * 6.0));
    send(rate);
    lastX = e.clientX; lastT = now;
    armIdle();
    e.preventDefault();
  });
  const stop = (e) => {
    if (!dragging) return;
    dragging = false;
    clearTimeout(idle);
    send(0);                                          // release: the head is still
    if (e && e.pointerId != null) { try { img.releasePointerCapture(e.pointerId); } catch (_) {} }
  };
  img.addEventListener('pointerup', stop);
  img.addEventListener('pointercancel', stop);
  img.addEventListener('pointerleave', stop);
})();

// The MCU's detections, drawn on the camera view and on the MCU's input
// (both are stretched views of the same frame, so boxes map directly).
function renderBoxes() {
  for (const id of ['camBoxes', 'mcuBoxes']) {
    const box = $(id);
    box.innerHTML = '';
    if (!det || simNow - det.t > 1600) continue;
    det.boxes.forEach(b => {
      const d = document.createElement('div');
      d.className = 'box';
      d.style.left = (b[0] / 10) + '%'; d.style.top = (b[1] / 10) + '%';
      d.style.width = ((b[2] - b[0]) / 10) + '%'; d.style.height = ((b[3] - b[1]) / 10) + '%';
      if (b[5] && b[5].startsWith('危险')) d.style.borderColor = '#ff6b6b';
      if (id === 'camBoxes') { const s = document.createElement('span'); s.textContent = (b[5] || det.label) + ' ' + b[4] + '%'; if (b[5] && b[5].startsWith('危险')) s.style.background = '#ff6b6b'; d.appendChild(s); }
      box.appendChild(d);
    });
  }
}
setInterval(renderBoxes, 200);
$('mcuImg').addEventListener('load', () => {
  const img = $('mcuImg');
  // Square NN input (N6 pipe) or 4:3 thumbnail: fit the box to the image.
  $('mcuTap').style.aspectRatio = img.naturalWidth + ' / ' + img.naturalHeight;
  img.classList.toggle('pixel', img.naturalWidth < 100);
});
// The glasses keep a line up for a few seconds of simulation time.
function renderHud() {
  const box = $('hudLines');
  box.innerHTML = '';
  hud.filter(l => simNow - l.t < 7000 && l.t <= simNow + 500).slice(-3).forEach(l => {
    const d = document.createElement('div');
    d.className = 'line ' + l.src;
    d.textContent = l.text;
    d.style.opacity = simNow - l.t > 5500 ? 0.25 : 1;
    box.appendChild(d);
  });
  $('lens').style.visibility = box.children.length || $('icons').textContent ? 'visible' : 'hidden';
  const showCaption = speech && simNow - speech.t < 5000;
  $('caption').style.opacity = showCaption ? 1 : 0;
  if (showCaption) $('caption').textContent = '🔊 ' + speech.text;
}
setInterval(renderHud, 300);

function renderOled() {
  const box = $('oled');
  box.innerHTML = '';
  oled.slice(-6).forEach(l => {
    const d = document.createElement('div');
    const s = document.createElement('span');
    s.className = 'src'; s.textContent = l.src.toUpperCase();
    d.appendChild(s); d.appendChild(document.createTextNode(l.text));
    box.appendChild(d);
  });
}

function addLog(e) {
  const box = $('log');
  const d = document.createElement('div');
  const tag = e.tag || '';
  d.className = tag.startsWith('MCU') || tag.includes('MCU') ? 'mcu' : tag.startsWith('SoC') ? 'soc' : '';
  d.innerHTML = '<span class="t"></span> <span class="tag"></span> <span class="x"></span>';
  d.querySelector('.t').textContent = (e.t / 1000).toFixed(3) + 's';
  d.querySelector('.tag').textContent = tag;
  d.querySelector('.x').textContent = e.text;
  const stick = box.scrollTop + box.clientHeight >= box.scrollHeight - 20;
  box.appendChild(d);
  while (box.children.length > 400) box.removeChild(box.firstChild);
  if (stick) box.scrollTop = box.scrollHeight;
}

// One plot: series of a flat [x, y, z, ...] array against "ms ago" times.
function plot(id, flat, ago, span, colors, minRange, withNorm) {
  const c = $(id), dpr = window.devicePixelRatio || 1;
  const w = c.clientWidth * dpr, h = c.clientHeight * dpr;
  if (c.width !== w) c.width = w;
  if (c.height !== h) c.height = h;
  const g = c.getContext('2d');
  g.clearRect(0, 0, w, h);
  const n = ago.length;
  if (n < 2) return null;
  const series = [[], [], []];
  for (let i = 0; i < n; i++) for (let k = 0; k < 3; k++) series[k].push(flat[i * 3 + k]);
  if (withNorm) series.push(series[0].map((x, i) => Math.hypot(x, series[1][i], series[2][i])));
  let lo = Infinity, hi = -Infinity;
  series.forEach(s => s.forEach(v => { lo = Math.min(lo, v); hi = Math.max(hi, v); }));
  if (hi - lo < minRange) { const m = (hi + lo) / 2; lo = m - minRange / 2; hi = m + minRange / 2; }
  const pad = (hi - lo) * 0.08; lo -= pad; hi += pad;
  const X = a => w - (a / span) * w, Y = v => h - ((v - lo) / (hi - lo)) * h;
  g.strokeStyle = '#262a33'; g.lineWidth = 1;
  if (lo < 0 && hi > 0) { g.beginPath(); g.moveTo(0, Y(0)); g.lineTo(w, Y(0)); g.stroke(); }
  for (let s = 1; s < span / 1000; s++) { g.beginPath(); g.moveTo(X(s * 1000), 0); g.lineTo(X(s * 1000), h); g.stroke(); }
  // |a| first and wide, the axes over it: at rest ay and |a| overlap (gravity).
  const order = series.length === 4 ? [3, 0, 1, 2] : [0, 1, 2];
  order.forEach(k => {
    const s = series[k];
    g.strokeStyle = colors[k]; g.lineWidth = (k === 3 ? 3 : 1.2) * dpr; g.beginPath();
    s.forEach((v, i) => { const x = X(ago[i]), y = Y(v); i ? g.lineTo(x, y) : g.moveTo(x, y); });
    g.stroke();
  });
  return [lo + pad, hi - pad];
}
const axisColors = ['#ff6b6b', '#4cd97b', '#6aa8ff', '#ffb547'];
let worn = true;
function toggleWear() { cmd('/wear ' + (worn ? 'off' : 'on')); }
function imu(m) {
  if (!m) return;
  worn = m.worn;
  $('wear').textContent = m.worn ? '戴着' : '摘下';
  $('wearChip').className = 'chip ' + (m.worn ? 'on' : 'warn');
  $('wearBtn').textContent = m.worn ? '摘下' : '戴上';
  $('ambient').textContent = m.ambient;
  const fresh = m.sound_ago >= 0 && m.sound_ago < 5000;
  $('sound').textContent = m.sound_ago >= 0 ? m.sound + ' · ' + (m.sound_ago / 1000).toFixed(0) + ' s 前' : '–';
  $('soundChip').className = 'chip ' + (fresh ? 'warn' : '');
  $('hRate').textContent = m.head_rate.toFixed(2) + ' rad/s' + (m.head_rate > 1 ? ' · 模糊' : '');
  $('hStill').textContent = (m.still_ms / 1000).toFixed(1) + ' s';
  $('hPitch').textContent = m.pitch.toFixed(0) + '°';
  $('hCount').textContent = m.blurred + ' / ' + m.gazes;
  $('imuAct').textContent = m.zh + (m.conf ? ' · ' + m.conf + '%' : '');
  $('imuChip').className = 'chip ' + (m.activity === 'unknown' ? '' : 'on');
  $('imuGps').textContent = m.gps >= 0 ? m.gps.toFixed(0) + ' km/h' : '–';
  $('fVar').textContent = m.var.toFixed(2);
  $('fVib').textContent = m.vib.toFixed(2);
  $('fPer').textContent = m.per.toFixed(2);
  $('fCad').textContent = m.per > 0.5 ? m.cad.toFixed(1) + ' Hz' : '–';
  const ra = plot('imuAcc', m.a, m.t, m.span, axisColors, 4, true);
  const rg = plot('imuGyro', m.g, m.t, m.span, axisColors, 0.2, false);
  if (ra) $('accRange').textContent = '加速度 ' + ra[0].toFixed(1) + '…' + ra[1].toFixed(1) + ' m/s² · 最近 4 s';
  if (rg) $('gyroRange').textContent = '角速度 ' + rg[0].toFixed(2) + '…' + rg[1].toFixed(2) + ' rad/s';
}

// The other sensor plug-ins (sensors.hpp), a chip each: a thermometer, the
// SoC's die temperature, whatever the run was configured with.
function pluginSensors(list) {
  const box = $('pluginSensors');
  if (!box) return;
  box.innerHTML = '';
  (list || []).forEach(s => {
    const chip = document.createElement('span');
    chip.className = 'chip';
    const name = document.createElement('span');
    name.textContent = s.name + ' ';
    const value = document.createElement('b');
    value.textContent = s.display;
    chip.appendChild(name); chip.appendChild(value);
    box.appendChild(chip);
  });
}

const ancsNames = { stopped: '关闭', advertising: '广播中，等手机连接', connected: '已连接，查找 ANCS', pairing: '配对中',
  waiting: '等待用户允许共享通知', subscribing: '订阅中', ready: '已就绪' };
let inRange = true;
function sendNotice() {
  const title = $('nTitle').value.replace(/\|/g, ' ').trim() || '通知';
  cmd('/notify ' + $('nApp').value + ' ' + title + ' | ' + $('nText').value.trim());
}
function flood() {
  ['收到', '好的', '收到+1', '明天几点开会', '+1'].forEach((t, i) =>
    setTimeout(() => cmd('/notify com.tencent.xin social 工作群 | ' + t), i * 300));
}
function toggleRange() { cmd('/phone_ble ' + (inRange ? 'off' : 'on')); }
function cell(tr, text, cls) {
  const td = document.createElement('td'); td.textContent = text; if (cls) td.className = cls; tr.appendChild(td); return td;
}
function notify(n) {
  if (!n) return;
  inRange = n.in_range;
  $('ancs').textContent = ancsNames[n.state] || n.state;
  $('ancsChip').className = 'chip ' + (n.state === 'ready' ? 'on' : n.state === 'advertising' ? '' : 'warn');
  $('nCount').textContent = n.received + ' / ' + n.shown;
  $('btWakes').textContent = n.bt_wakes + ' 次 · ' + (n.bt_awake_ms / 1000).toFixed(1) + ' s';
  $('nClock').textContent = n.clock;
  $('ringChip').style.display = n.ringing ? '' : 'none';
  $('rangeBtn').textContent = n.in_range ? '手机走出蓝牙范围' : '手机回到范围内';
  const recent = $('nRecent');
  recent.innerHTML = '';
  n.recent.slice().reverse().forEach(e => {
    const tr = document.createElement('tr');
    cell(tr, (e.ago / 1000).toFixed(0) + ' s 前', 'dim');
    const lv = document.createElement('span'); lv.className = 'lv ' + e.level; lv.textContent = e.zh;
    tr.appendChild(document.createElement('td')).appendChild(lv);
    cell(tr, e.line);
    cell(tr, e.reason, 'dim');
    recent.appendChild(tr);
  });
  const apps = $('nApps');
  apps.innerHTML = '';
  if (n.apps.length) {
    const h = document.createElement('tr');
    ['App', '收到', '显示', '过滤'].forEach(t => cell(h, t, 'dim'));
    apps.appendChild(h);
  }
  n.apps.forEach(a => {
    const tr = document.createElement('tr');
    cell(tr, a.name).title = a.id;
    cell(tr, a.count); cell(tr, a.shown); cell(tr, a.filtered);
    apps.appendChild(tr);
  });
}

// The color display: widgets from hud_ui.hpp on a 640x400 canvas.
let hudKey = '';
function arrowPath(turn) {  // unit-square polylines; the head goes on the last segment
  switch (turn) {
    case 1: return [[0.62, 0.95], [0.62, 0.45], [0.18, 0.45]];          // left
    case 2: return [[0.38, 0.95], [0.38, 0.45], [0.82, 0.45]];          // right
    case 3: return [[0.6, 0.95], [0.6, 0.55], [0.25, 0.2]];             // slight left
    case 4: return [[0.4, 0.95], [0.4, 0.55], [0.75, 0.2]];             // slight right
    case 5: return [[0.68, 0.95], [0.68, 0.35], [0.5, 0.2], [0.32, 0.35], [0.32, 0.72]];  // u-turn
    default: return [[0.5, 0.95], [0.5, 0.12]];                         // straight
  }
}
function drawArrow(g, w) {
  const lw = Math.max(6, w.w * 0.11);
  g.strokeStyle = g.fillStyle = w.c; g.lineWidth = lw; g.lineCap = 'round'; g.lineJoin = 'round';
  if (w.v === 6) {  // arrive: a ring with a check mark
    g.beginPath(); g.arc(w.x + w.w / 2, w.y + w.h / 2, w.w * 0.42, 0, Math.PI * 2); g.stroke();
    g.beginPath(); g.moveTo(w.x + w.w * 0.3, w.y + w.h * 0.52); g.lineTo(w.x + w.w * 0.45, w.y + w.h * 0.66);
    g.lineTo(w.x + w.w * 0.72, w.y + w.h * 0.36); g.stroke(); return;
  }
  const pts = arrowPath(w.v).map(([u, v]) => [w.x + u * w.w, w.y + v * w.h]);
  const [ax, ay] = pts[pts.length - 2], [bx, by] = pts[pts.length - 1];
  const ang = Math.atan2(by - ay, bx - ax), head = lw * 2.2;
  const ex = bx - Math.cos(ang) * head * 0.8, ey = by - Math.sin(ang) * head * 0.8;
  g.beginPath(); g.moveTo(pts[0][0], pts[0][1]);
  for (let i = 1; i < pts.length - 1; ++i) g.lineTo(pts[i][0], pts[i][1]);
  g.lineTo(ex, ey); g.stroke();
  g.beginPath(); g.moveTo(bx, by);
  g.lineTo(ex + Math.cos(ang + Math.PI / 2) * head, ey + Math.sin(ang + Math.PI / 2) * head);
  g.lineTo(ex + Math.cos(ang - Math.PI / 2) * head, ey + Math.sin(ang - Math.PI / 2) * head);
  g.closePath(); g.fill();
}
function fitText(g, text, max) {
  if (!max || g.measureText(text).width <= max) return text;
  let t = text;
  while (t.length > 1 && g.measureText(t + '…').width > max) t = t.slice(0, -1);
  return t + '…';
}
function drawHud(ui) {
  if (!ui) return;
  const key = JSON.stringify(ui);
  if (key === hudKey) return;
  hudKey = key;
  const g = $('hudCanvas').getContext('2d');
  g.fillStyle = '#000'; g.fillRect(0, 0, 640, 400);
  for (const w of ui.w) {
    if (w.t === 'rect') { g.fillStyle = w.c; g.fillRect(w.x, w.y, w.w, w.h); }
    else if (w.t === 'frame') { g.strokeStyle = w.c; g.lineWidth = 2; g.beginPath(); g.roundRect(w.x, w.y, w.w, w.h, 14); g.stroke(); }
    else if (w.t === 'bar') {
      g.fillStyle = '#262a33'; g.fillRect(w.x, w.y, w.w, w.h);
      g.fillStyle = w.c; g.fillRect(w.x, w.y, w.w * w.v / 100, w.h);
    } else if (w.t === 'arrow') drawArrow(g, w);
    else if (w.t === 'text') {
      g.font = (w.b ? '600 ' : '') + w.s + 'px -apple-system, "PingFang SC", "Noto Sans CJK SC", sans-serif';
      g.fillStyle = w.c;
      const t = fitText(g, w.txt, w.w);
      g.textAlign = w.a === 1 ? 'center' : w.a === 2 ? 'right' : 'left';
      const x = w.a === 1 ? w.x + w.w / 2 : w.a === 2 ? w.x + w.w : w.x;
      g.fillText(t, x, w.y);
    }
  }
  $('hudLayers').textContent = '640×400 全彩 · 黑色在光波导上是透明的 · 当前：' + (ui.layers.join(' + ') || '空');
}

// The micro-display: the panel's pixels, polled as fast as the browser will
// take them. Each response is one JPEG; onload starts the next request, so the
// rate is set by the simulator (it re-encodes only when the panel changed),
// not by the 250 ms status snapshot. A multipart/x-mixed-replace stream was
// tried first and does not render in a plain <img> on Chrome, so the display
// stayed black; the self-driven poll is what the page already used, just
// without the status-cadence gate.
let oledBusy = false;
function loadOled() {
  if (oledBusy) return;
  oledBusy = true;
  const img = $('oledImg');
  const next = () => {
    if (!oledBusy) return;
    oledBusy = false;
    setTimeout(loadOled, 16);   // one frame in flight; ~60 Hz ceiling
  };
  img.onload = () => { next(); drawComposite(); };
  img.onerror = next;           // a missing frame (sim restarting) retries
  img.src = '/frame/oled.jpg?r=' + Date.now();
}

// The wearer's view: the camera with the display added over it. The optics are
// not a picture-in-picture: the panel is emissive, its black pixels emit
// nothing, and the waveguide is transparent there, so what the wearer sees is
// the scene plus the display's light ('lighter', not a pasted rectangle). Two
// details make the result read as AR:
//  - size: the panel subtends 24 degrees across through the waveguide while
//    the camera sees 78, so the display covers 24/78 of the frame's width. Put
//    an AR figure in a room and its scale is what decides whether it sits in
//    the room or floats on the picture.
//  - brightness: a MicroLED panel is orders of magnitude brighter than a
//    sunlit scene, which is why an overlay stays legible outdoors.
//
// An app may paint the camera into its own card (the archery game does: the
// panel emits only what is drawn on it, so a game wants a scene behind its
// sprites). That is video see-through, and on a *transparent* waveguide the
// painted scene adds to the real one behind the glasses -- double imaging,
// visible here as a brighter rectangle. The preview shows it on purpose: it is
// the reason video-see-through hardware occludes the world instead of passing
// it through. A text-only card leaves its background black, and there the
// preview is plain optical see-through: only the glyphs glow.
const kDispHfov = 24, kCamHfov = 78;
function drawComposite() {
  const c = $('compositeCanvas');
  const cam = videoMode === 'h264' ? camCanvas : $('camImg');
  const cw = cam.naturalWidth || cam.width, ch = cam.naturalHeight || cam.height;
  if (!cw || !ch) return;
  if (c.width !== cw || c.height !== ch) { c.width = cw; c.height = ch; }
  const g = c.getContext('2d');
  g.globalCompositeOperation = 'source-over';
  g.filter = 'none';
  g.drawImage(cam, 0, 0, cw, ch);
  const oled = $('oledImg');
  if (!oled.complete || !oled.naturalWidth) return;
  const dw = cw * kDispHfov / kCamHfov;
  const dh = dw * oled.naturalHeight / oled.naturalWidth;
  // The waveguide sits centred: its optical axis is the camera's.
  const dx = (cw - dw) / 2, dy = (ch - dh) / 2;
  // The lens is tinted (these glasses are also sunglasses, and a tinted lens
  // is what keeps a painted scene from double-imaging: the world behind the
  // panel is attenuated before the panel's light is added on top). Without an
  // attenuator, an app that paints the camera into its card -- video
  // see-through -- would show the same scene twice, once through the lens and
  // once on it.
  g.fillStyle = 'rgba(0, 0, 0, .55)';
  g.fillRect(dx, dy, dw, dh);
  g.globalCompositeOperation = 'lighter';
  g.filter = 'brightness(1.15)';
  g.drawImage(oled, dx, dy, dw, dh);
  g.filter = 'none';
  g.globalCompositeOperation = 'source-over';
  // A faint rectangle marks the display's footprint; without it a dark scene
  // gives no hint of where the panel is.
  g.strokeStyle = 'rgba(125, 255, 176, .18)';
  g.lineWidth = Math.max(1, cw / 640);
  g.strokeRect(dx, dy, dw, dh);
}
function panel(p, ui) {
  if (!p) return;
  loadOled();
  $('hudLayers').textContent = p.name + ' · 当前：' + ((ui && ui.layers.join(' + ')) || '空') +
    (p.font ? '' : ' · 未找到中文字体');
  const rows = [
    ['状态', p.on ? '点亮' : '关闭（全黑，0x28）'], ['平均亮度', (p.apl * 100).toFixed(1) + '%'],
    ['显示屏功耗', p.mw.toFixed(1) + ' mW'], ['刷新 / 窗口', p.presents + ' / ' + p.windows + '（整屏 ' + p.full + '）'],
    ['最近窗口', p.win[2] ? p.win[2] + '×' + p.win[3] + ' @ ' + p.win[0] + ',' + p.win[1] : '–'],
    ['DSI 链路', p.kb.toFixed(1) + ' KB · ' + p.link_ms.toFixed(1) + ' ms'],
  ];
  const box = $('panelInfo');
  box.innerHTML = '';
  rows.forEach(([k, v]) => {
    const a = document.createElement('span'); a.textContent = k;
    const b = document.createElement('span'); b.textContent = v;
    box.appendChild(a); box.appendChild(b);
  });
  $('dcsTrace').textContent = 'DCS ' + p.trace.slice(-6).join('\n    ');
}

const socNames = { off: '关机', booting: '启动中', active: '清醒', sleeping: '休眠' };
function status(s) {
  simNow = s.t;
  $('t').textContent = (s.t / 1000).toFixed(1) + ' s';
  $('soc').textContent = socNames[s.soc] || s.soc;
  $('socChip').className = 'chip ' + (s.soc === 'active' ? 'on' : s.soc === 'booting' ? 'warn' : '');
  $('agent').textContent = s.agent;
  $('link').textContent = s.link;
  $('linkChip').className = 'chip ' + (s.link === '已连接' ? 'on' : '');
  const pairing = s.link.startsWith('等待配对');
  $('pairBanner').style.display = pairing ? '' : 'none';
  if (pairing) $('pairCode').textContent = s.link.replace('等待配对', '').trim();
  $('scene').textContent = s.scene;
  $('mw').textContent = s.avg_mw.toFixed(0);
  $('hours').textContent = s.battery_h > 0 ? s.battery_h.toFixed(1) + ' h' : '–';
  $('socShade').style.display = s.soc === 'active' ? 'none' : 'flex';
  $('socShade').textContent = s.soc === 'booting' ? 'SoC 启动中…' : 'SoC ' + (socNames[s.soc] || s.soc) + ' · CSI 关闭';
  socAwake = s.soc === 'active';
  const square = /^(\d+)² RGB$/.exec(s.mcu_input || '');
  if (square) mcuSquare = Number(square[1]);
  if (videoMode === 'h264') {
    // The taps are the same picture this page is showing, sampled here.
    $('camBadge').textContent = '相机 ' + s.fps + ' fps · ' + s.source + ' · H.264 ' + videoFrames + ' 帧';
    $('mcuSub').textContent = 'MCU · ' + s.mcu_fps + ' fps · ' + s.mcu_input + '（画面采样）';
    $('socSub').textContent = 'SoC · ' + s.soc_fps + ' fps · 仅清醒时（画面采样）';
  } else {
    $('camBadge').textContent = '相机 ' + s.fps + ' fps · ' + s.source;
    $('mcuSub').textContent = 'MCU · ' + s.mcu_fps + ' fps · ' + s.mcu_input + ' · 已收 ' + s.mcu_frames + ' 帧';
    $('socSub').textContent = 'SoC · ' + s.soc_fps + ' fps · 仅清醒时 · 已收 ' + s.soc_frames + ' 帧';
  }
  const icons = [];
  if (s.listening) icons.push('🎙 聆听');
  if (s.soc === 'active') icons.push('● SoC');
  if (s.link === '已连接') icons.push('📱');
  $('icons').textContent = icons.join('  ');
  const fill = (id, rows) => {
    const box = $(id);
    box.innerHTML = '';
    rows.forEach(([k, v]) => {
      const a = document.createElement('span'); a.textContent = k;
      const b = document.createElement('span'); b.textContent = v;
      box.appendChild(a); box.appendChild(b);
    });
  };
  const mwh = v => (v || 0).toFixed(3) + ' mWh';
  const rails = s.rails || {};
  const n = s.notify || { received: 0, shown: 0, bt_wakes: 0, bt_awake_ms: 0, state: '–' };
  fill('statsMcu', [
    ['小模型推理', s.mcu_inferences], ['CPU', s.mcu_cpu.toFixed(1) + '%'],
    ['已收帧', s.mcu_frames], ['触发 SoC', s.triggers],
    ['MCU 能耗', mwh(rails.mcu)], ['相机能耗', mwh(rails.camera)],
    ['显示屏能耗', mwh(rails.display)],
  ]);
  fill('statsSoc', [
    ['状态', socNames[s.soc] || s.soc], ['清醒', s.awake_pct.toFixed(0) + '%'],
    ['冷启动/恢复', s.boots + ' / ' + s.resumes], ['中模型分析', s.scenes],
    ['本地模型答', s.tiers.soc], ['离线回复', s.tiers.offline],
    ['蓝牙唤醒', n.bt_wakes + ' 次 · ' + (n.bt_awake_ms / 1000).toFixed(1) + ' s'], ['SoC 能耗', mwh(rails.soc)],
  ]);
  fill('statsPhone', [
    ['链路', s.link], ['蓝牙 ANCS', ancsNames[n.state] || n.state],
    ['手机答', s.tiers.phone], ['云端答', s.tiers.cloud],
    ['通知 收到/显示', n.received + ' / ' + n.shown], ['无线能耗', mwh(rails.radio)],
  ]);
  $('statsPower').textContent = '整机平均 ' + s.avg_mw.toFixed(0) + ' mW · 按此续航 ' +
    (s.battery_h > 0 ? s.battery_h.toFixed(1) + ' h' : '–');
  imu(s.imu);
  pluginSensors(s.sensors);
  notify(s.notify);
  panel(s.panel, s.ui);
}

const es = new EventSource('/events');
es.onmessage = m => {
  let e;
  try {
    e = JSON.parse(m.data);
  } catch (err) {
    // One malformed event must not stop the page: log it once and go on.
    if (!window.__badEvent) {
      window.__badEvent = true;
      console.error('事件 JSON 解析失败（其余事件照常）', err, m.data.slice(0, 200));
    }
    return;
  }
  if (e.type === 'status') status(e);
  else if (e.type === 'det') { det = e; renderBoxes(); }
  else if (e.type === 'hud') {
    hud.push({ text: e.text, src: e.src, t: e.t });
    oled.push({ text: e.text, src: e.src });
    if (hud.length > 20) hud.shift();
    if (oled.length > 20) oled.shift();
    renderHud(); renderOled();
  } else if (e.type === 'speech') {
    speech = { text: e.text, t: e.t };
    renderHud();
  } else if (e.type === 'log') addLog(e);
};
</script>
</body>
</html>
)HTML";
}

}  // namespace agent::glasses
