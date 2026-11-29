// Screenshot of the simulator viewer through Chrome's DevTools protocol
// (headless --screenshot does not wait for live pages correctly).
//
//   node sim/tools/screenshot.mjs http://127.0.0.1:8090/ out.png 3000 [1400 900]
//
// CHROME overrides the browser path.
const [url, out, waitMs, w = '1400', h = '900'] = process.argv.slice(2);
const { spawn } = await import('node:child_process');
const fs = await import('node:fs');
const chrome = spawn(process.env.CHROME || '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome',
  ['--headless=new', '--disable-gpu', '--hide-scrollbars', '--remote-debugging-port=9333',
   `--window-size=${w},${h}`, '--user-data-dir=' + (process.env.TMPDIR || '/tmp') + '/wanyi-cdp-profile', 'about:blank'],
  { stdio: 'ignore' });
const sleep = ms => new Promise(r => setTimeout(r, ms));
let target;
for (let i = 0; i < 50 && !target; ++i) {
  await sleep(200);
  try { target = (await (await fetch('http://127.0.0.1:9333/json')).json()).find(t => t.type === 'page'); } catch {}
}
const ws = new WebSocket(target.webSocketDebuggerUrl);
await new Promise(r => ws.onopen = r);
let id = 0; const pending = new Map();
ws.onmessage = m => { const d = JSON.parse(m.data); if (pending.has(d.id)) { pending.get(d.id)(d.result); pending.delete(d.id); } };
const call = (method, params = {}) => new Promise(r => { pending.set(++id, r); ws.send(JSON.stringify({ id, method, params })); });
await call('Page.enable');
await call('Page.navigate', { url });
await sleep(Number(waitMs));
const shot = await call('Page.captureScreenshot', { format: 'png' });
fs.writeFileSync(out, Buffer.from(shot.data, 'base64'));
ws.close(); chrome.kill();
process.exit(0);
