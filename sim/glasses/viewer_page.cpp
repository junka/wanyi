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
main { display: grid; grid-template-columns: minmax(0, 1fr) 340px; gap: 16px; padding: 16px; }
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
.boxes { position: absolute; inset: 0; pointer-events: none; }
.box { position: absolute; border: 2px solid #ffd84d; border-radius: 2px; box-shadow: 0 0 0 1px rgba(0,0,0,.5); }
.box span { position: absolute; left: -2px; top: -18px; font: 11px/16px ui-monospace, Menlo, monospace;
  background: #ffd84d; color: #000; padding: 0 4px; border-radius: 2px; white-space: nowrap; }
.tap .shade { position: absolute; inset: 0; display: flex; align-items: center; justify-content: center;
  background: rgba(10, 12, 16, .82); color: var(--dim); line-height: 1.4; font-size: 13px; }
.sub { font-size: 12px; color: var(--dim); margin-top: 6px; }

/* The micro-display itself (monochrome green panel). */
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
      <img id="camImg" alt="相机画面">
      <div class="boxes" id="camBoxes"></div>
      <span class="badge" id="camBadge">相机 30 fps</span>
      <div class="lens" id="lens"><div class="icons" id="icons"></div><div id="hudLines"></div></div>
      <div class="caption" id="caption" style="opacity:0"></div>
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
          <div class="tap" id="mcuTap"><img class="pixel" id="mcuImg" alt="MCU"><div class="boxes" id="mcuBoxes"></div></div>
          <div class="sub" id="mcuSub">MCU · 1 fps · 64×48 灰度</div>
        </div>
        <div>
          <div class="tap"><img id="socImg" alt="SoC"><div class="shade" id="socShade">SoC 休眠 · CSI 关闭</div></div>
          <div class="sub" id="socSub">SoC · 10 fps · 仅清醒时</div>
        </div>
      </div>
    </div>
    <div class="panel">
      <h2>眼镜显示屏</h2>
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
          </select>
          <input id="detail" placeholder="细节（人名、文字…）">
          <button onclick="scene()">标注</button>
        </div>
        <div class="sub">视频画面由模拟模型“识别”：用标注（或场景脚本）告诉模型画面里是什么。</div>
      </div>
    </div>
    <div class="panel">
      <h2>统计</h2>
      <div class="grid2" id="stats"></div>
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

// Each view fetches the newest frame, then the next one after a pause.
function feed(id, name, interval) {
  const img = $(id);
  const next = () => setTimeout(() => { img.src = '/frame/' + name + '.jpg?' + Date.now(); }, interval);
  img.onload = next;
  img.onerror = () => setTimeout(next, 500);
  next();
}
feed('camImg', 'camera', 60);
feed('mcuImg', 'mcu', 400);
feed('socImg', 'soc', 90);

function cmd(line) { fetch('/cmd', { method: 'POST', body: line }); }
function sayIt() { const v = $('say').value.trim(); if (v) { cmd(v); $('say').value = ''; } }
$('say').addEventListener('keydown', e => { if (e.key === 'Enter') sayIt(); });
function scene() { cmd(('/scene ' + $('label').value + ' ' + $('detail').value).trim()); }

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

const socNames = { off: '关机', booting: '启动中', active: '清醒', sleeping: '休眠' };
function status(s) {
  simNow = s.t;
  $('t').textContent = (s.t / 1000).toFixed(1) + ' s';
  $('soc').textContent = socNames[s.soc] || s.soc;
  $('socChip').className = 'chip ' + (s.soc === 'active' ? 'on' : s.soc === 'booting' ? 'warn' : '');
  $('agent').textContent = s.agent;
  $('link').textContent = s.link;
  $('linkChip').className = 'chip ' + (s.link === '已连接' ? 'on' : '');
  $('scene').textContent = s.scene;
  $('mw').textContent = s.avg_mw.toFixed(0);
  $('hours').textContent = s.battery_h > 0 ? s.battery_h.toFixed(1) + ' h' : '–';
  $('socShade').style.display = s.soc === 'active' ? 'none' : 'flex';
  $('socShade').textContent = s.soc === 'booting' ? 'SoC 启动中…' : 'SoC ' + (socNames[s.soc] || s.soc) + ' · CSI 关闭';
  $('camBadge').textContent = '相机 ' + s.fps + ' fps · ' + s.source;
  $('mcuSub').textContent = 'MCU · ' + s.mcu_fps + ' fps · ' + s.mcu_input + ' · 已收 ' + s.mcu_frames + ' 帧';
  $('socSub').textContent = 'SoC · ' + s.soc_fps + ' fps · 仅清醒时 · 已收 ' + s.soc_frames + ' 帧';
  const icons = [];
  if (s.listening) icons.push('🎙 聆听');
  if (s.soc === 'active') icons.push('● SoC');
  if (s.link === '已连接') icons.push('📱');
  $('icons').textContent = icons.join('  ');
  const rows = [
    ['MCU 推理', s.mcu_inferences], ['MCU CPU', s.mcu_cpu.toFixed(1) + '%'],
    ['触发 SoC', s.triggers], ['SoC 清醒', s.awake_pct.toFixed(0) + '%'],
    ['冷启动/恢复', s.boots + ' / ' + s.resumes], ['中模型分析', s.scenes],
    ['SoC 中模型答', s.tiers.soc], ['手机答', s.tiers.phone],
    ['云端答', s.tiers.cloud], ['离线回复', s.tiers.offline],
    ['MCU 能耗', s.rails.mcu.toFixed(3) + ' mWh'], ['相机能耗', s.rails.camera.toFixed(3) + ' mWh'],
    ['SoC 能耗', s.rails.soc.toFixed(3) + ' mWh'], ['无线能耗', s.rails.radio.toFixed(3) + ' mWh'],
  ];
  $('stats').innerHTML = '';
  rows.forEach(([k, v]) => {
    const a = document.createElement('span'); a.textContent = k;
    const b = document.createElement('span'); b.textContent = v;
    $('stats').appendChild(a); $('stats').appendChild(b);
  });
}

const es = new EventSource('/events');
es.onmessage = m => {
  const e = JSON.parse(m.data);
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
