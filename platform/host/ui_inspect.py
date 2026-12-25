#!/usr/bin/env python3
"""Identify readable text, editable fields and buttons in a window or screen.

Two sources, in priority order:

1. accessibility tree (AT-SPI): exact roles, labels, states and rectangles.
   Used when the application exposes a frame matching the target window.
2. vision fallback: PP-OCRv4 text detection/recognition on the captured
   screenshot, plus filled-rectangle button detection and placeholder-text
   editable detection. Covers apps without usable accessibility geometry
   (e.g. Chromium/CEF content, some canvas apps).

Usage:
  ui_inspect.py --rect X Y W H [--full] [--pid PID] [--mode auto|a11y|cv]
                [--image FILE] [--space screen|image]
                [--origin OX OY] [--scale SX SY]
                [--models DIR] [--limit N]

Output (TSV, one line per element):
  # <source> <counts>
  <kind>\t<role>\t<x>\t<y>\t<w>\t<h>\t<flags>\t<label>
kind: readable | editable | button. Coordinates are in screen pixels, or in
the screenshot image's pixel space when --space image is given.
Exit 0 on success, 1 with a message on stderr otherwise.
"""
import argparse
import os
import sys
import warnings

warnings.filterwarnings("ignore")

IMAGE_W = 1280


# --------------------------------------------------------------------------
# Accessibility tree
# --------------------------------------------------------------------------

def _import_atspi():
    """Imports gi/Atspi; the system dist-packages holds gi even when the
    active python is a venv, so append it to sys.path as a fallback."""
    try:
        import gi
        gi.require_version("Atspi", "2.0")
        from gi.repository import Atspi
        return Atspi
    except Exception:  # noqa: BLE001
        for candidate in ("/usr/lib/python3/dist-packages",):
            if os.path.isdir(candidate) and candidate not in sys.path:
                sys.path.append(candidate)
        import gi
        gi.require_version("Atspi", "2.0")
        from gi.repository import Atspi
        return Atspi


def a11y_available():
    try:
        _import_atspi()
        return True
    except Exception:  # noqa: BLE001
        return False


def _a11y_frames(target_rect, pid, full):
    """Returns [(app, [frames])] that match the target window/screen."""
    Atspi = _import_atspi()
    tx, ty, tw, th = target_rect

    def rect(obj):
        try:
            e = obj.get_extents(Atspi.CoordType.SCREEN)
            return e.x, e.y, e.width, e.height
        except Exception:  # noqa: BLE001
            return 0, 0, 0, 0

    desktop = Atspi.get_desktop(0)
    apps = []
    for i in range(desktop.get_child_count()):
        a = desktop.get_child_at_index(i)
        if a is not None:
            apps.append(a)
    candidates = []
    for a in apps:
        try:
            apid = a.get_process_id()
        except Exception:  # noqa: BLE001
            apid = 0
        try:
            frames = []
            for i in range(min(a.get_child_count(), 120)):
                f = a.get_child_at_index(i)
                if f is not None:
                    frames.append(f)
        except Exception:  # noqa: BLE001
            frames = []
        if full:
            keep = []
            for f in frames:
                ax, ay, aw, ah = rect(f)
                if aw > 0 and ah > 0 and ax < tx + tw and ax + aw > tx and ay < ty + th and ay + ah > ty:
                    keep.append(f)
            candidates.append((a, keep))
            continue
        if pid and apid != pid:
            continue
        # A frame must match the window rectangle closely; the GTK/AT-SPI
        # frame often excludes the client-side title bar (a few dozen pixels
        # taller) or is offset by window decorations, so allow a modest margin
        # on every side, but reject frames that mostly lie outside the window
        # (apps with docked/hidden subframes or CEF views at stale positions).
        keep = []
        for f in frames:
            ax, ay, aw, ah = rect(f)
            cx, cy = ax + aw / 2.0, ay + ah / 2.0
            inside = (tx - 4 <= cx <= tx + tw + 4) and (ty - 4 <= cy <= ty + th + 4)
            near = (abs(ax - tx) <= 48 and abs(ay - ty) <= 96 and
                    abs(aw - tw) <= max(48, int(tw * 0.25)) and
                    abs(ah - th) <= max(96, int(th * 0.35)))
            if inside and near:
                keep.append(f)
        candidates.append((a, keep))
    if not pid and not full:
        # Prefer apps that actually have a matching frame.
        matched = [(a, k) for a, k in candidates if k]
        candidates = matched
    return candidates


def a11y_collect(target_rect, pid, full, limit, title=None):
    Atspi = _import_atspi()

    tx, ty, tw, th = target_rect

    def state_set(obj):
        try:
            return obj.get_state_set()
        except Exception:  # noqa: BLE001
            return None

    def has_state(st, name):
        try:
            return st is not None and st.contains(getattr(Atspi.StateType, name))
        except Exception:  # noqa: BLE001
            return False

    def rect(obj):
        try:
            e = obj.get_extents(Atspi.CoordType.SCREEN)
            return e.x, e.y, e.width, e.height
        except Exception:  # noqa: BLE001
            return 0, 0, 0, 0

    def text_of(obj, role):
        try:
            name = obj.get_name() or ""
        except Exception:  # noqa: BLE001
            name = ""
        if role == "password text":
            return ""
        if role == "terminal":
            try:
                n = Atspi.Text.get_character_count(obj)
                if n and n > 0:
                    return "[terminal] " + Atspi.Text.get_text(obj, 0, min(n, 400))
            except Exception:  # noqa: BLE001
                pass
            return name
        if name:
            return name
        if role in ("static", "heading", "label", "paragraph", "text", "entry"):
            try:
                n = Atspi.Text.get_character_count(obj)
                if n and n > 0:
                    text = Atspi.Text.get_text(obj, 0, min(n, 400)).strip()
                    if text:
                        return text
            except Exception:  # noqa: BLE001
                pass
        # Editable fields often expose their placeholder as an attribute
        # (GTK: placeholder-text) rather than as name/text.
        if role in ("entry", "text", "password text", "text field"):
            try:
                attrs = obj.get_attributes() or {}
                for key in ("placeholder-text", "placeholder", "hint", "description"):
                    value = attrs.get(key) if isinstance(attrs, dict) else None
                    if value:
                        return value
            except Exception:  # noqa: BLE001
                pass
        return ""

    def classify(role, st):
        if role in ("entry", "password text", "text field"):
            return "editable"
        if role == "text" and has_state(st, "EDITABLE"):
            return "editable"
        if role == "terminal":
            return "editable"
        if has_state(st, "EDITABLE"):
            return "editable"
        if role in ("push button", "button", "toggle button", "check box",
                    "radio button", "check menu item", "radio menu item",
                    "menu item", "link", "page tab", "tab", "combo box",
                    "slider", "spin button"):
            return "button"
        if role in ("static", "heading", "label", "paragraph", "caption"):
            return "readable"
        return None

    def clean(text):
        text = text.replace("\n", " ").replace("\r", " ").replace("\t", " ")
        while "  " in text:
            text = text.replace("  ", " ")
        return text.strip()

    candidates = _a11y_frames(target_rect, pid, full)

    rows = []
    visited = 0

    def walk(obj, depth):
        nonlocal visited
        if depth > 30 or visited > 8000 or len(rows) >= limit:
            return
        visited += 1
        try:
            role = obj.get_role_name() or ""
            st = state_set(obj)
            if not has_state(st, "SHOWING"):
                return
            x, y, w, h = rect(obj)
            if w <= 0 or h <= 0:
                return
            cx, cy = x + w // 2, y + h // 2
            inside = (cx >= tx and cx < tx + tw and cy >= ty and cy < ty + th) or (
                x >= tx and y >= ty and x + w <= tx + tw and y + h <= ty + th)
            overlaps = x < tx + tw and x + w > tx and y < ty + th and y + h > ty
            if full and not overlaps:
                return
            if x < -1000 or y < -1000:
                return
            kind = classify(role, st)
            # In a window query, containers may be larger than or offset from
            # the window itself (embedded webview frames); walk through them
            # and keep only elements whose box is inside the window.
            if not full and not inside and kind is not None:
                for i in range(min(obj.get_child_count(), 300)):
                    c = obj.get_child_at_index(i)
                    if c is not None:
                        walk(c, depth + 1)
                        if len(rows) >= limit:
                            return
                return
            label = clean(text_of(obj, role))
            if role == "terminal" and len(label) > 200:
                label = label[:18] + "..." + label[-180:]
            if kind is not None and (label or role == "terminal" or kind == "editable"):
                flags = ""
                if has_state(st, "FOCUSED"):
                    flags += "F"
                if not has_state(st, "ENABLED"):
                    flags += "D"
                if has_state(st, "CHECKED"):
                    flags += "C"
                rows.append((kind, role, x, y, w, h, flags, label[:120]))
                if len(rows) >= limit:
                    return
            for i in range(min(obj.get_child_count(), 300)):
                c = obj.get_child_at_index(i)
                if c is not None:
                    walk(c, depth + 1)
                    if len(rows) >= limit:
                        return
        except Exception:  # noqa: BLE001
            return

    for _, frames in candidates:
        for f in frames:
            walk(f, 0)
            if len(rows) >= limit:
                break
        if len(rows) >= limit:
            break
    return rows


def a11y_act(target_rect, pid, full, elem_rect, role, label, action, text):
    """Performs `action` on the a11y element matching elem_rect (screen
    pixels) in the target window. Returns (ok, how, detail); ok=False when no
    matching node exposes the needed interface (caller falls back to
    pointer/keyboard input)."""
    Atspi = _import_atspi()
    tx, ty, tw, th = target_rect
    ex, ey, ew, eh = elem_rect
    ecx, ecy = ex + ew // 2, ey + eh // 2

    def state_set(obj):
        try:
            return obj.get_state_set()
        except Exception:  # noqa: BLE001
            return None

    def has_state(st, name):
        try:
            return st is not None and st.contains(getattr(Atspi.StateType, name))
        except Exception:  # noqa: BLE001
            return False

    def rect(obj):
        try:
            e = obj.get_extents(Atspi.CoordType.SCREEN)
            return e.x, e.y, e.width, e.height
        except Exception:  # noqa: BLE001
            return 0, 0, 0, 0

    def name_of(obj):
        try:
            nm = obj.get_name() or ""
        except Exception:  # noqa: BLE001
            nm = ""
        if nm:
            return nm
        try:
            n = Atspi.Text.get_character_count(obj)
            if n and n > 0:
                return Atspi.Text.get_text(obj, 0, min(n, 200))
        except Exception:  # noqa: BLE001
            pass
        return ""

    candidates_frames = _a11y_frames(target_rect, pid, full)
    matches = []

    def walk(obj, depth):
        if depth > 30:
            return
        try:
            st = state_set(obj)
            if not has_state(st, "SHOWING"):
                return
            x, y, w, h = rect(obj)
            if w <= 0 or h <= 0 or x < -1000 or y < -1000:
                return
            # Containers may be larger than the window; descend only if the
            # node overlaps the inspected region at all.
            if not ix_overlap((x, y, w, h), (tx, ty, tw, th)):
                return
            # Match the element: center close to the recorded center and role
            # equal. Label equality disambiguates identical boxes.
            cx, cy = x + w // 2, y + h // 2
            dx = abs(cx - ecx)
            dy = abs(cy - ecy)
            if dx <= 6 and dy <= 6:
                rname = obj.get_role_name() or ""
                score = 0
                if role and rname == role:
                    score += 4
                elif not role:
                    score += 1
                nm = name_of(obj)
                if label and nm and (label in nm or nm in label):
                    score += 2
                if score > 0:
                    matches.append((score, obj))
            for i in range(min(obj.get_child_count(), 300)):
                c = obj.get_child_at_index(i)
                if c is not None:
                    walk(c, depth + 1)
        except Exception:  # noqa: BLE001
            return

    def ix_overlap(a, b):
        return (a[0] < b[0] + b[2] and a[0] + a[2] > b[0] and
                a[1] < b[1] + b[3] and a[1] + a[3] > b[1])

    for _, frames in candidates_frames:
        for f in frames:
            walk(f, 0)
    if not matches:
        return False, "accessibility", "no matching accessibility element"
    matches.sort(key=lambda t: -t[0])
    obj = matches[0][1]

    def find_action(prefer):
        try:
            n = Atspi.Action.get_n_actions(obj)
        except Exception:  # noqa: BLE001
            return -1, ""
        names = []
        for i in range(max(0, n)):
            try:
                names.append((Atspi.Action.get_action_name(obj, i) or "").lower())
            except Exception:  # noqa: BLE001
                names.append("")
        for i, nm in enumerate(names):
            if any(p in nm for p in prefer):
                return i, nm
        if n > 0:
            return 0, names[0] if names else ""
        return -1, ""

    if action in ("click", "activate", "right_click", "double_click"):
        idx, nm = find_action(("click", "activate", "press", "toggle", "open", "select"))
        if idx >= 0:
            try:
                if Atspi.Action.do_action(obj, idx):
                    return True, "accessibility", f"do_action {nm or idx}"
            except Exception:  # noqa: BLE001
                pass
    if action in ("focus", "type", "set_text", "click", "activate"):
        try:
            if Atspi.Component.grab_focus(obj):
                if action == "focus":
                    return True, "accessibility", "grab_focus"
        except Exception:  # noqa: BLE001
            pass
    if action == "set_text":
        try:
            if Atspi.EditableText.set_text_contents(obj, text):
                return True, "accessibility", "set_text_contents"
        except Exception:  # noqa: BLE001
            pass
        try:
            n = Atspi.Text.get_character_count(obj)
            if Atspi.EditableText.delete_text(obj, 0, n if n > 0 else 0) and Atspi.EditableText.insert_text(obj, 0, text, len(text)):
                return True, "accessibility", "delete_text+insert_text"
        except Exception:  # noqa: BLE001
            pass
    return False, "accessibility", f"element has no {action} action"


# --------------------------------------------------------------------------
# Vision fallback: PP-OCRv4 + rectangle/text heuristics
# --------------------------------------------------------------------------

def find_models(explicit):
    dirs = []
    if explicit:
        dirs.append(explicit)
    env = os.environ.get("WANYI_OCR_DIR")
    if env:
        dirs.append(env)
    home = os.path.expanduser("~")
    dirs.append(os.path.join(home, ".wanyi-host", "models", "ppocr"))
    src = os.environ.get("WANYI_SOURCE_DIR")
    if src:
        dirs.append(os.path.join(src, "sim", "models"))
    for d in dirs:
        if (os.path.exists(os.path.join(d, "ch_PP-OCRv4_det_infer.onnx")) and
                os.path.exists(os.path.join(d, "ch_PP-OCRv4_rec_infer.onnx")) and
                os.path.exists(os.path.join(d, "ppocr_keys_v1.txt"))):
            return d
    return None


def vision_collect(image_path, target_rect, space, origin, scale, models_dir, limit):
    try:
        import numpy as np
        from PIL import Image
        import onnxruntime as ort
    except Exception as exc:  # noqa: BLE001
        raise RuntimeError(f"vision dependencies unavailable: {exc}")

    model_dir = find_models(models_dir)
    if not model_dir:
        raise RuntimeError(
            "OCR models not found (expected ch_PP-OCRv4_det_infer.onnx, "
            "ch_PP-OCRv4_rec_infer.onnx, ppocr_keys_v1.txt under "
            "~/.wanyi-host/models/ppocr)")
    det_path = os.path.join(model_dir, "ch_PP-OCRv4_det_infer.onnx")
    rec_path = os.path.join(model_dir, "ch_PP-OCRv4_rec_infer.onnx")
    keys_path = os.path.join(model_dir, "ppocr_keys_v1.txt")
    with open(keys_path, encoding="utf-8") as fh:
        keys = [line.rstrip("\n") for line in fh]
    keys.append(" ")

    img = np.asarray(Image.open(image_path).convert("RGB"))
    height, width = img.shape[:2]

    # Detection: scale longest side to <= 960, both sides multiples of 32.
    det = ort.InferenceSession(det_path, providers=["CPUExecutionProvider"])
    rec = ort.InferenceSession(rec_path, providers=["CPUExecutionProvider"])
    det_in = det.get_inputs()[0].name
    rec_in = rec.get_inputs()[0].name

    max_side = 960.0
    sc = min(1.0, max_side / float(max(width, height)))
    dw = max(32, int(round(width * sc / 32.0)) * 32)
    dh = max(32, int(round(height * sc / 32.0)) * 32)
    resized = np.asarray(Image.fromarray(img).resize((dw, dh), Image.BILINEAR), dtype=np.float32)
    x = resized[:, :, ::-1] / 255.0  # BGR
    mean = np.array([0.485, 0.456, 0.406], np.float32)
    std = np.array([0.229, 0.224, 0.225], np.float32)
    x = ((x - mean) / std).transpose(2, 0, 1)[None].astype(np.float32)
    prob = det.run(None, {det_in: x})[0][0, 0]

    # Connected components of prob > 0.3 (8-connectivity).
    mask = prob > 0.3
    seen = np.zeros_like(mask, dtype=bool)
    boxes = []
    ph, pw = mask.shape
    for start_y in range(ph):
        row = mask[start_y]
        if not row.any():
            continue
        for start_x in range(pw):
            if not row[start_x] or seen[start_y, start_x]:
                continue
            stack = [(start_x, start_y)]
            seen[start_y, start_x] = True
            x0 = x1 = start_x
            y0 = y1 = start_y
            count = 0
            score_sum = 0.0
            while stack:
                px, py = stack.pop()
                count += 1
                score_sum += float(prob[py, px])
                if px < x0:
                    x0 = px
                if px > x1:
                    x1 = px
                if py < y0:
                    y0 = py
                if py > y1:
                    y1 = py
                for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1), (1, 1), (1, -1), (-1, 1), (-1, -1)):
                    nx, ny = px + dx, py + dy
                    if 0 <= nx < pw and 0 <= ny < ph and mask[ny, nx] and not seen[ny, nx]:
                        seen[ny, nx] = True
                        stack.append((nx, ny))
            if count < 10:
                continue
            if score_sum / count < 0.6:
                continue
            bw = x1 - x0 + 1
            bh = y1 - y0 + 1
            # Unclip: grow by area * 1.5 / perimeter.
            d = bw * bh * 1.5 / (2.0 * (bw + bh))
            sx, sy = float(width) / dw, float(height) / dh
            ax0 = max(0, int((x0 - d) * sx))
            ay0 = max(0, int((y0 - d) * sy))
            ax1 = min(width, int((x1 + 1 + d) * sx))
            ay1 = min(height, int((y1 + 1 + d) * sy))
            if ax1 - ax0 < 6 or ay1 - ay0 < 6:
                continue
            boxes.append((ax0, ay0, ax1, ay1))

    # Recognition: height 48, width by aspect, BGR (v-0.5)/0.5, greedy CTC.
    def recognize(box):
        bx0, by0, bx1, by1 = box
        crop = Image.fromarray(img[by0:by1, bx0:bx1])
        cw, ch = crop.size
        rh = 48
        rw = max(16, min(1280, int(48.0 * cw / ch + 0.999)))
        r = np.asarray(crop.resize((rw, rh), Image.BILINEAR), dtype=np.float32)
        rx = ((r[:, :, ::-1] / 255.0) - 0.5) / 0.5
        rxin = rx.transpose(2, 0, 1)[None].astype(np.float32)
        probs = rec.run(None, {rec_in: rxin})[0][0]  # [T, C]
        idx = probs.argmax(axis=1)
        mx = probs.max(axis=1)
        text = []
        scores = []
        prev = 0
        for t, k in enumerate(idx):
            k = int(k)
            if k != 0 and k != prev:
                if k - 1 < len(keys) - 1:
                    text.append(keys[k - 1])
                else:
                    text.append(" ")
                scores.append(float(mx[t]))
            prev = k
        return "".join(text).strip(), (sum(scores) / len(scores) if scores else 0.0)

    ocr = []
    for box in boxes:
        text, score = recognize(box)
        if text and score >= 0.6:
            ocr.append({"text": text, "score": score, "box": box})

    # Geometry: filled-rectangle candidates for buttons (OpenCV when available).
    rects = []
    try:
        import cv2
        bgr = np.asarray(Image.open(image_path).convert("RGB"))[:, :, ::-1].copy()
        gray = cv2.cvtColor(bgr, cv2.COLOR_BGR2GRAY)
        edges = cv2.Canny(gray, 30, 90)
        edges = cv2.dilate(edges, np.ones((3, 3), np.uint8), iterations=1)
        cnts, _ = cv2.findContours(edges, cv2.RETR_LIST, cv2.CHAIN_APPROX_SIMPLE)
        ih, iw = gray.shape
        cands = []
        for c in cnts:
            rx, ry, rw, rh = cv2.boundingRect(c)
            if rw < 30 or rh < 16 or rh > 90 or rw > 500:
                continue
            ar = rw / float(rh)
            if ar < 1.1 or ar > 16:
                continue
            area = cv2.contourArea(c)
            if area / float(rw * rh + 1e-6) < 0.6:
                continue
            ix0, iy0, ix1, iy1 = rx + 5, ry + 5, rx + rw - 5, ry + rh - 5
            if ix1 - ix0 < 4 or iy1 - iy0 < 4:
                continue
            interior = bgr[iy0:iy1, ix0:ix1].reshape(-1, 3).astype(np.float32)
            med = np.median(interior, axis=0)
            near = (np.abs(interior - med).max(axis=1) < 22).mean()
            if near < 0.62:
                continue
            pad = 4
            ox0, oy0 = max(0, rx - pad), max(0, ry - pad)
            ox1, oy1 = min(iw, rx + rw + pad), min(ih, ry + rh + pad)
            outer = bgr[oy0:oy1, ox0:ox1]
            omask = np.ones(outer.shape[:2], dtype=bool)
            omask[pad:pad + rh, pad:pad + rw] = False
            if omask.sum() == 0:
                continue
            omed = np.median(outer[omask], axis=0)
            if float(np.abs(med - omed).max()) < 18:
                continue
            cands.append((rx, ry, rw, rh))
        cands.sort(key=lambda t: -(t[2] * t[3]))
        for cand in cands:
            cx, cy, cw_, ch_ = cand
            dup = False
            for k in rects:
                kx, ky, kw, kh = k
                ix = max(0, min(cx + cw_, kx + kw) - max(cx, kx))
                iy = max(0, min(cy + ch_, ky + kh) - max(cy, ky))
                if ix * iy > 0.5 * cw_ * ch_:
                    dup = True
                    break
            if not dup:
                rects.append(cand)
    except Exception:  # noqa: BLE001
        pass

    def overlaps_inner(inner, outer, margin=4):
        ix, iy, iw, ih = inner
        ox, oy, ow, oh = outer
        if iw <= 0 or ih <= 0:
            return False
        ix0, iy0, ix1, iy1 = ix - margin, iy - margin, ix + iw + margin, iy + ih + margin
        return ix0 >= ox and iy0 >= oy and ix1 <= ox + ow and iy1 <= oy + oh

    rows = []
    used = set()
    # Buttons: filled rectangles, labelled by OCR text inside them.
    for r in rects:
        rx, ry, rw, rh = r
        label = ""
        for i, line in enumerate(ocr):
            bx, by = line["box"][0], line["box"][1]
            bw = line["box"][2] - bx
            bh = line["box"][3] - by
            if overlaps_inner((bx, by, bw, bh), r):
                label = (label + " " + line["text"]).strip()
                used.add(i)
        rows.append(("button", "card", rx, ry, rw, rh, "", label[:120]))

    placeholders = ("请输入", "输入", "搜索", "Search", "Type", "Message", "Reply",
                    "Filter", "Find")
    for i, line in enumerate(ocr):
        if i in used:
            continue
        bx, by, bx1, by1 = line["box"]
        bw, bh = bx1 - bx, by1 - by
        text = line["text"]
        kind = "readable"
        role = "text"
        # A placeholder-like string in a wide, single-line box reads as an
        # editable field.
        if any(text.startswith(p) for p in placeholders) and bw >= 70:
            kind = "editable"
            role = "field"
        else:
            role = ""
        rows.append((kind, role, bx, by, bw, bh, "", text[:120]))

    # Empty wide editable guess: skip; no reliable signal without a11y.
    if space == "image":
        pass
    else:
        ox, oy = origin
        sx, sy = scale
        rows = [(k, ro, int(ox + x * sx), int(oy + y * sy), int(w * sx), int(h * sy), f, t)
                for (k, ro, x, y, w, h, f, t) in rows]
    return rows


def to_image_space(rows, origin, scale):
    ox, oy = origin
    sx, sy = scale
    out = []
    for (k, ro, x, y, w, h, f, t) in rows:
        ix = int(round((x - ox) / sx)) if sx else x
        iy = int(round((y - oy) / sy)) if sy else y
        iw = int(round(w / sx)) if sx else w
        ih = int(round(h / sy)) if sy else h
        out.append((k, ro, ix, iy, iw, ih, f, t))
    return out


def _center_inside(inner, outer, slack=2):
    ix, iy, iw, ih = inner
    ox, oy, ow, oh = outer
    cx, cy = ix + iw / 2.0, iy + ih / 2.0
    return (ox - slack <= cx <= ox + ow + slack) and (oy - slack <= cy <= oy + oh + slack)


def _overlap_area(a, b):
    ax, ay, aw, ah = a
    bx, by, bw, bh = b
    ix = max(0, min(ax + aw, bx + bw) - max(ax, bx))
    iy = max(0, min(ay + ah, by + bh) - max(ay, by))
    return ix * iy


def merge_rows(a11y_rows, cv_rows):
    """Combines accessibility elements with vision OCR text: controls from
    a11y win; OCR lines whose text is not already covered by an a11y element
    and that do not sit inside an a11y control are added as readable text."""
    merged = list(a11y_rows)
    controls = [r for r in a11y_rows if r[0] in ("editable", "button")]
    a11y_readable = [r for r in a11y_rows if r[0] == "readable"]
    for row in cv_rows:
        kind = row[0]
        label = (row[7] or "").strip()
        if not label:
            continue
        rx, ry, rw, rh = row[2], row[3], row[4], row[5]
        if kind in ("editable", "button"):
            # OCR controls are noisy; only add when no a11y control covers
            # the same box.
            covered = False
            for c in controls:
                if _overlap_area((rx, ry, rw, rh), (c[2], c[3], c[4], c[5])) > 0.5 * rw * rh:
                    covered = True
                    break
            if not covered:
                merged.append(row)
            continue
        inside_control = False
        for c in controls:
            if _center_inside((rx, ry, rw, rh), (c[2], c[3], c[4], c[5])):
                inside_control = True
                break
        if inside_control:
            continue
        duplicate = False
        for r in a11y_readable:
            if _overlap_area((rx, ry, rw, rh), (r[2], r[3], r[4], r[5])) <= 0:
                continue
            at = (r[7] or "").strip()
            if not at:
                continue
            if label == at or label in at or at in label:
                duplicate = True
                break
        if not duplicate:
            merged.append(row)
    return merged


def output(rows, source, limit):
    counts = {"readable": 0, "editable": 0, "button": 0}
    for r in rows:
        counts[r[0]] = counts.get(r[0], 0) + 1
    # Prefer controls over plain text when over the limit.
    controls = [r for r in rows if r[0] in ("editable", "button")]
    texts = [r for r in rows if r[0] == "readable"]
    if len(rows) > limit:
        ctrl_budget = min(len(controls), max(limit * 2 // 3, limit - len(texts)))
        text_budget = max(0, limit - ctrl_budget)
        if len(controls) > ctrl_budget:
            # Keep controls in reading order; truncate the tail.
            controls.sort(key=lambda r: (r[3], r[2]))
            controls = controls[:ctrl_budget]
        texts.sort(key=lambda r: (r[3], r[2]))
        texts = texts[:text_budget]
        rows = controls + texts
    rows.sort(key=lambda r: (r[3], r[2], r[1]))
    seen = set()
    deduped = []
    for r in rows:
        key = (r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7])
        if key in seen:
            continue
        seen.add(key)
        deduped.append(r)
    print(f"# {source} elements={len(deduped)} editable={counts.get('editable', 0)} "
          f"button={counts.get('button', 0)} readable={counts.get('readable', 0)}")
    for kind, role, x, y, w, h, flags, label in deduped:
        safe = label.replace("\t", " ").replace("\n", " ").replace("\r", " ")
        print(f"{kind}\t{role}\t{x}\t{y}\t{w}\t{h}\t{flags}\t{safe}", flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rect", nargs=4, type=int, required=True)
    ap.add_argument("--full", action="store_true")
    ap.add_argument("--pid", type=int, default=0)
    ap.add_argument("--mode", choices=("auto", "a11y", "cv"), default="auto")
    ap.add_argument("--image", default="")
    ap.add_argument("--space", choices=("screen", "image"), default="screen")
    ap.add_argument("--origin", nargs=2, type=int, default=[0, 0])
    ap.add_argument("--scale", nargs=2, type=float, default=[1.0, 1.0])
    ap.add_argument("--models", default="")
    ap.add_argument("--limit", type=int, default=300)
    # Semantic actions (AT-SPI). elem/action/text are in screen pixels.
    ap.add_argument("--act", default="")
    ap.add_argument("--elem-rect", nargs=4, type=int, default=[0, 0, 0, 0])
    ap.add_argument("--elem-role", default="")
    ap.add_argument("--elem-label", default="")
    ap.add_argument("--text", default="")
    args = ap.parse_args()
    target = tuple(args.rect)

    if args.act:
        if not a11y_available():
            print("no\ta11y unavailable", flush=True)
            return 1
        try:
            ok, how, detail = a11y_act(target, args.pid, args.full,
                                       tuple(args.elem_rect), args.elem_role,
                                       args.elem_label, args.act, args.text)
        except Exception as exc:  # noqa: BLE001
            print(f"no\ta11y action failed: {exc}", flush=True)
            return 1
        if ok:
            print(f"yes\t{how}\t{detail}", flush=True)
            return 0
        print(f"no\t{how}\t{detail}", flush=True)
        return 2

    a11y_rows = []
    if args.mode in ("auto", "a11y") and a11y_available():
        try:
            a11y_rows = a11y_collect(target, args.pid, args.full, args.limit)
        except Exception as exc:  # noqa: BLE001
            if args.mode == "a11y":
                sys.stderr.write(f"a11y failed: {exc}\n")
                return 1
            a11y_rows = []
    if args.mode == "a11y":
        if not a11y_rows:
            sys.stderr.write("no accessibility elements matched the target window\n")
            return 1
        if args.space == "image":
            a11y_rows = to_image_space(a11y_rows, args.origin, args.scale)
        output(a11y_rows, "accessibility", args.limit)
        return 0

    cv_rows = []
    cv_error = ""
    if args.image:
        # In auto mode always run vision alongside accessibility: the tree
        # covers native controls, OCR covers web canvas content it misses.
        try:
            cv_rows = vision_collect(args.image, target, args.space, tuple(args.origin),
                                     tuple(args.scale), args.models, args.limit)
        except Exception as exc:  # noqa: BLE001
            cv_error = str(exc)
    if a11y_rows and cv_rows:
        if args.space == "image":
            a11y_rows = to_image_space(a11y_rows, args.origin, args.scale)
        output(merge_rows(a11y_rows, cv_rows), "accessibility+vision", args.limit)
        return 0
    if a11y_rows:
        if args.space == "image":
            a11y_rows = to_image_space(a11y_rows, args.origin, args.scale)
        output(a11y_rows, "accessibility", args.limit)
        return 0
    if cv_rows:
        output(cv_rows[: args.limit * 2], "vision", args.limit)
        return 0
    if cv_error:
        sys.stderr.write(f"vision inspection failed: {cv_error}\n")
    elif not args.image:
        sys.stderr.write("no accessibility elements and no image for the vision fallback\n")
    else:
        sys.stderr.write("no readable, editable or button elements found\n")
    return 1


if __name__ == "__main__":
    sys.exit(main())
