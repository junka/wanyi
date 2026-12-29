#!/usr/bin/env python3
"""Chrome automation helper for the host agent's `browser` tool.

Drives Chrome/Chromium over the DevTools Protocol (CDP) through a tiny
stdlib-only WebSocket client (no third-party packages needed). Every
headless call runs against the same persistent profile directory, so pages
that need a signed-in session work after the user logs in once (via
`login`, which opens a visible Chrome window on that profile).

Usage:
  browser_cdp.py text   <url> [wait_ms]
  browser_cdp.py links  <url> [wait_ms]
  browser_cdp.py html   <url> [wait_ms]
  browser_cdp.py shot   <url> <out.png> [width height] [wait_ms]
  browser_cdp.py eval   <url> <js expression>
  browser_cdp.py login  [url]
  browser_cdp.py status

Environment overrides:
  WANYI_BROWSER_CHROME   Chrome/Chromium binary
  WANYI_BROWSER_PROFILE  persistent profile directory
                         (default ~/.wanyi-host/chrome-profile)

Output: one result on stdout (text, links, html, JS value, or a short
status line); a failure prints `browser error: ...` and exits 1.
"""
import base64
import json
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import time
import urllib.request

MAX_TEXT = 200000
MAX_HTML = 200000
LOAD_TIMEOUT = 15.0
START_TIMEOUT = 15.0


def chrome_path():
    env = os.environ.get("WANYI_BROWSER_CHROME")
    if env:
        return env
    for name in ("google-chrome", "google-chrome-stable", "chromium", "chromium-browser", "chrome"):
        found = shutil.which(name)
        if found:
            return found
    return ""


def profile_dir():
    env = os.environ.get("WANYI_BROWSER_PROFILE")
    if env:
        return os.path.expanduser(env)
    return os.path.join(os.path.expanduser("~"), ".wanyi-host", "chrome-profile")


def clip(text, limit):
    text = text or ""
    if len(text) <= limit:
        return text
    return text[:limit] + "\n... (truncated)"


# --------------------------------------------------------------------------
# Minimal WebSocket client (RFC 6455, text frames, masking, ping/pong)
# --------------------------------------------------------------------------

class WebSocket:
    def __init__(self, url, timeout=20.0):
        if not url.startswith("ws://"):
            raise RuntimeError("unsupported websocket url: " + url)
        hostport, _, path = url[5:].partition("/")
        path = "/" + path
        if ":" in hostport:
            host, port_s = hostport.rsplit(":", 1)
            port = int(port_s)
        else:
            host, port = hostport, 80
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        request = (
            "GET %s HTTP/1.1\r\n"
            "Host: %s\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: %s\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n" % (path, hostport, key)
        )
        self.sock.sendall(request.encode("ascii"))
        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("websocket handshake closed")
            buf += chunk
        head, _, self.buf = buf.partition(b"\r\n\r\n")
        status = head.split(b"\r\n", 1)[0]
        if b" 101 " not in status:
            raise RuntimeError("websocket handshake failed: " + status.decode("latin1", "replace"))

    def _send_frame(self, opcode, data):
        mask = os.urandom(4)
        n = len(data)
        header = bytearray([0x80 | opcode])
        if n < 126:
            header.append(0x80 | n)
        elif n < 65536:
            header.append(0x80 | 126)
            header += struct.pack(">H", n)
        else:
            header.append(0x80 | 127)
            header += struct.pack(">Q", n)
        header += mask
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(data))
        self.sock.sendall(bytes(header) + masked)

    def send(self, text):
        self._send_frame(0x1, text.encode("utf-8"))

    def _read(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(max(4096, n - len(self.buf)))
            if not chunk:
                raise RuntimeError("websocket closed")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def recv(self):
        parts = []
        while True:
            b0, b1 = self._read(2)
            fin = b0 & 0x80
            opcode = b0 & 0x0F
            masked = b1 & 0x80
            n = b1 & 0x7F
            if n == 126:
                n = struct.unpack(">H", self._read(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", self._read(8))[0]
            mask = self._read(4) if masked else None
            payload = self._read(n)
            if mask:
                payload = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
            if opcode == 0x9:  # ping
                self._send_frame(0xA, payload)
                continue
            if opcode == 0xA:  # pong
                continue
            if opcode == 0x8:  # close
                raise RuntimeError("websocket closed by browser")
            parts.append(payload)
            if fin:
                return b"".join(parts).decode("utf-8", "replace")

    def close(self):
        try:
            self._send_frame(0x8, b"")
        except Exception:  # noqa: BLE001
            pass
        try:
            self.sock.close()
        except Exception:  # noqa: BLE001
            pass


# --------------------------------------------------------------------------
# Headless Chrome over CDP
# --------------------------------------------------------------------------

def _http_json(url, method="GET"):
    # Bypass any proxy for the localhost DevTools endpoint.
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    req = urllib.request.Request(url, method=method)
    with opener.open(req, timeout=5) as resp:
        return json.loads(resp.read().decode("utf-8", "replace"))


class Chrome:
    def __init__(self, width=1280, height=860):
        chrome = chrome_path()
        if not chrome:
            raise RuntimeError(
                "Chrome/Chromium not found (install google-chrome or set WANYI_BROWSER_CHROME)"
            )
        profile = profile_dir()
        os.makedirs(profile, exist_ok=True)
        # A visible Chrome on the same profile (from `login`) holds this lock;
        # a second instance would just hand the URL to it and exit without
        # exposing a DevTools port, so report it clearly instead.
        lock = os.path.join(profile, "SingletonLock")
        if os.path.islink(lock) or os.path.exists(lock):
            stale = False
            if os.path.islink(lock):
                target = os.readlink(lock)
                pid_text = target.rsplit("-", 1)[-1]
                if pid_text.isdigit() and not os.path.exists("/proc/" + pid_text):
                    stale = True
            if stale:
                try:
                    os.remove(lock)
                except OSError:
                    pass
            else:
                raise RuntimeError(
                    "the browser login window is still open on this profile; close it first"
                )
        port_file = os.path.join(profile, "DevToolsActivePort")
        try:
            os.remove(port_file)
        except OSError:
            pass
        args = [
            chrome,
            "--headless=new",
            "--disable-gpu",
            "--no-first-run",
            "--no-default-browser-check",
            "--disable-background-networking",
            "--disable-extensions",
            "--disable-sync",
            "--hide-scrollbars",
            "--window-size=%d,%d" % (width, height),
            "--user-data-dir=" + profile,
            "--remote-debugging-port=0",
            "--remote-allow-origins=*",
            "about:blank",
        ]
        self.proc = subprocess.Popen(
            args,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
        )
        self.ws = None
        self.seq = 0
        try:
            port = self._wait_port(port_file)
            self.ws = WebSocket(self._page_ws_url(port))
        except Exception:
            self.close()
            raise

    def _wait_port(self, port_file):
        deadline = time.time() + START_TIMEOUT
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError("Chrome exited during startup (status %s)" % self.proc.returncode)
            if os.path.exists(port_file):
                lines = open(port_file, encoding="utf-8").read().splitlines()
                if lines:
                    try:
                        return int(lines[0])
                    except ValueError:
                        pass
            time.sleep(0.05)
        raise RuntimeError("Chrome DevTools endpoint did not appear")

    def _page_ws_url(self, port):
        deadline = time.time() + 5.0
        while time.time() < deadline:
            try:
                targets = _http_json("http://127.0.0.1:%d/json/list" % port)
            except Exception:  # noqa: BLE001
                targets = []
            for target in targets:
                if target.get("type") == "page" and target.get("webSocketDebuggerUrl"):
                    return target["webSocketDebuggerUrl"]
            try:
                target = _http_json("http://127.0.0.1:%d/json/new?about:blank" % port, method="PUT")
                if target.get("webSocketDebuggerUrl"):
                    return target["webSocketDebuggerUrl"]
            except Exception:  # noqa: BLE001
                pass
            time.sleep(0.1)
        raise RuntimeError("no Chrome page target available")

    def call(self, method, params=None, timeout=20.0):
        self.seq += 1
        mid = self.seq
        self.ws.sock.settimeout(timeout)
        self.ws.send(json.dumps({"id": mid, "method": method, "params": params or {}}))
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                message = json.loads(self.ws.recv())
            except socket.timeout:
                continue
            if message.get("id") == mid:
                if "error" in message:
                    raise RuntimeError("%s: %s" % (method, message["error"]))
                return message.get("result", {})
        raise RuntimeError("CDP timeout waiting for " + method)

    def _read_event(self, timeout):
        self.ws.sock.settimeout(timeout)
        try:
            return json.loads(self.ws.recv())
        except socket.timeout:
            return None

    def evaluate(self, expression):
        result = self.call(
            "Runtime.evaluate",
            {"expression": expression, "returnByValue": True, "awaitPromise": True},
        )
        if "exceptionDetails" in result:
            raise RuntimeError("JS exception: " + json.dumps(result["exceptionDetails"])[:200])
        return result.get("result", {}).get("value")

    def navigate(self, url, wait_ms=0):
        self.call("Page.enable")
        result = self.call("Page.navigate", {"url": url})
        if result.get("errorText"):
            raise RuntimeError("navigate failed: " + str(result["errorText"]))
        deadline = time.time() + LOAD_TIMEOUT
        loaded = False
        while time.time() < deadline:
            message = self._read_event(min(0.5, max(0.05, deadline - time.time())))
            if message is None:
                try:
                    state = self.evaluate(
                        "JSON.stringify({s:document.readyState,h:location.href})"
                    )
                    parsed = json.loads(state) if state else {}
                    if parsed.get("s") == "complete" and parsed.get("h", "").startswith("http"):
                        loaded = True
                        break
                except Exception:  # noqa: BLE001
                    pass
                continue
            if message.get("method") == "Page.loadEventFired":
                loaded = True
                break
        if wait_ms > 0:
            time.sleep(min(wait_ms, 15000) / 1000.0)
        return loaded

    def set_viewport(self, width, height):
        self.call(
            "Emulation.setDeviceMetricsOverride",
            {"width": width, "height": height, "deviceScaleFactor": 1, "mobile": False},
        )

    def close(self):
        if self.ws is not None:
            self.ws.close()
            self.ws = None
        if self.proc is not None:
            try:
                os.killpg(os.getpgid(self.proc.pid), signal.SIGTERM)
            except Exception:  # noqa: BLE001
                pass
            try:
                self.proc.wait(timeout=3)
            except Exception:  # noqa: BLE001
                try:
                    os.killpg(os.getpgid(self.proc.pid), signal.SIGKILL)
                except Exception:  # noqa: BLE001
                    pass
            self.proc = None


def _with_page(url, width, height):
    page = Chrome(width=width, height=height)
    try:
        if width != 1280 or height != 860:
            page.set_viewport(width, height)
        page.navigate(url)
        return page
    except Exception:
        page.close()
        raise


def _page_info(page):
    raw = page.evaluate(
        "JSON.stringify({t:document.title||'',u:location.href,h:document.body?document.body.innerText:''})"
    )
    data = json.loads(raw) if raw else {}
    return data.get("t", ""), data.get("u", ""), data.get("h", "")


def cmd_text(url, wait_ms):
    page = _with_page(url, 1280, 860)
    try:
        if wait_ms:
            # navigate() consumed the load event; extra settle time here.
            time.sleep(min(wait_ms, 15000) / 1000.0)
        title, final_url, text = _page_info(page)
        lines = []
        if title:
            lines.append("title: " + title)
        if final_url:
            lines.append("url: " + final_url)
        body = clip((text or "").strip(), MAX_TEXT)
        return "\n".join(lines) + ("\n\n" + body if body else "\n\n(empty page text)")
    finally:
        page.close()


def cmd_links(url, wait_ms):
    page = _with_page(url, 1280, 860)
    try:
        if wait_ms:
            time.sleep(min(wait_ms, 15000) / 1000.0)
        title, final_url, _ = _page_info(page)
        raw = page.evaluate(
            "JSON.stringify(Array.from(document.querySelectorAll('a[href]')).map(function(a){"
            "var t=(a.innerText||a.getAttribute('aria-label')||'').trim().replace(/\\s+/g,' ');"
            "return {t:t.slice(0,120),h:a.href};"
            "}).filter(function(x){return /^https?:/.test(x.h);}).slice(0,60))"
        )
        links = json.loads(raw) if raw else []
        lines = []
        if title:
            lines.append("title: " + title)
        if final_url:
            lines.append("url: " + final_url)
        for i, link in enumerate(links, 1):
            lines.append("%d. %s\n%s" % (i, link.get("t") or "(link)", link.get("h", "")))
        if not links:
            lines.append("(no links)")
        return clip("\n".join(lines), MAX_TEXT)
    finally:
        page.close()


def cmd_html(url, wait_ms):
    page = _with_page(url, 1280, 860)
    try:
        if wait_ms:
            time.sleep(min(wait_ms, 15000) / 1000.0)
        title, final_url, _ = _page_info(page)
        html = page.evaluate("document.documentElement ? document.documentElement.outerHTML : ''")
        return clip("title: %s\nurl: %s\n\n%s" % (title, final_url, html or ""), MAX_HTML)
    finally:
        page.close()


def cmd_eval(url, js):
    page = _with_page(url, 1280, 860)
    try:
        wrapped = (
            "(async function(){try{var v=await eval(%s);"
            "if(v===undefined)return 'undefined';"
            "if(typeof v==='string')return v;"
            "try{return JSON.stringify(v);}catch(e){return String(v);}"
            "}catch(e){return 'eval error: '+String(e);}})()"
            % json.dumps(js)
        )
        value = page.evaluate(wrapped)
        if value is None:
            return "undefined"
        return clip(str(value), MAX_TEXT)
    finally:
        page.close()


def cmd_shot(url, out_path, width, height, wait_ms):
    parent = os.path.dirname(os.path.abspath(out_path))
    if parent:
        os.makedirs(parent, exist_ok=True)
    page = _with_page(url, width, height)
    try:
        if wait_ms:
            time.sleep(min(wait_ms, 15000) / 1000.0)
        title, final_url, _ = _page_info(page)
        shot = page.call("Page.captureScreenshot", {"format": "png"}, timeout=30.0)
        data = base64.b64decode(shot.get("data", ""))
        if not data:
            raise RuntimeError("Chrome returned an empty screenshot")
        with open(out_path, "wb") as handle:
            handle.write(data)
        return "shot %s (%dx%d, %d bytes) title: %s url: %s" % (
            out_path, width, height, len(data), title or "(no title)", final_url)
    finally:
        page.close()


def cmd_login(url):
    chrome = chrome_path()
    if not chrome:
        raise RuntimeError(
            "Chrome/Chromium not found (install google-chrome or set WANYI_BROWSER_CHROME)"
        )
    profile = profile_dir()
    os.makedirs(profile, exist_ok=True)
    args = [
        chrome,
        "--no-first-run",
        "--no-default-browser-check",
        "--user-data-dir=" + profile,
    ]
    if url:
        args.append(url)
    subprocess.Popen(
        args,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )
    return (
        "opened visible Chrome on the agent profile %s%s; the user can sign in there, "
        "and later browser calls reuse its cookies" % (profile, (" at " + url) if url else "")
    )


def cmd_status():
    chrome = chrome_path()
    profile = profile_dir()
    if not chrome:
        return "chrome: not found (install google-chrome or set WANYI_BROWSER_CHROME)\nprofile: " + profile
    version = ""
    try:
        version = subprocess.check_output([chrome, "--version"], timeout=5).decode("utf-8", "replace").strip()
    except Exception:  # noqa: BLE001
        pass
    return "chrome: %s (%s)\nprofile: %s (%s)" % (
        chrome, version or "version unknown", profile,
        "exists" if os.path.isdir(profile) else "not created yet")


def parse_wait(token):
    try:
        return max(0, min(15000, int(token)))
    except ValueError:
        return 0


def main():
    if len(sys.argv) < 2:
        print(__doc__.strip().splitlines()[0] if __doc__ else "browser_cdp.py <command>")
        return 2
    command = sys.argv[1]
    args = sys.argv[2:]
    try:
        if command == "status":
            print(cmd_status())
            return 0
        if command == "login":
            print(cmd_login(args[0] if args else ""))
            return 0
        if command in ("text", "links", "html"):
            if not args:
                print("browser error: missing URL")
                return 2
            wait_ms = parse_wait(args[1]) if len(args) > 1 else 0
            if command == "text":
                print(cmd_text(args[0], wait_ms))
            elif command == "links":
                print(cmd_links(args[0], wait_ms))
            else:
                print(cmd_html(args[0], wait_ms))
            return 0
        if command == "eval":
            if len(args) < 2:
                print("browser error: usage: eval <url> <js>")
                return 2
            print(cmd_eval(args[0], args[1]))
            return 0
        if command == "shot":
            if len(args) < 2:
                print("browser error: usage: shot <url> <out.png> [width height] [wait_ms]")
                return 2
            width = int(args[2]) if len(args) > 2 else 1280
            height = int(args[3]) if len(args) > 3 else 860
            wait_ms = parse_wait(args[4]) if len(args) > 4 else 0
            width = max(320, min(2560, width))
            height = max(200, min(2560, height))
            print(cmd_shot(args[0], args[1], width, height, wait_ms))
            return 0
        print("browser error: unknown command " + command)
        return 2
    except Exception as exc:  # noqa: BLE001
        print("browser error: " + str(exc))
        return 1


if __name__ == "__main__":
    sys.exit(main())
