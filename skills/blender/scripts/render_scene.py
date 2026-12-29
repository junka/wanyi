"""Render a Blender scene (the open file, or --blend FILE) to a PNG.

Works both headless (`blender --background --python render_scene.py -- ...`,
or `run_blender.sh render_scene.py ...`) and inside Blender's Python console:
  WANYI_BLENDER_ARGS = ['--out', '/path/render.png']; exec(open('/.../render_scene.py').read())

Options (after `--`, or in WANYI_BLENDER_ARGS):
  --blend FILE        open this .blend first (default: the current scene)
  --out FILE.png      output image (required)
  --engine ENGINE     BLENDER_EEVEE (default) or CYCLES
  --samples N         render samples (default 32 for EEVEE, 64 for Cycles)
  --width W           resolution x (default: keep scene, or 1024)
  --height H          resolution y (default: keep scene, or 1280)
  --camera "x,y,z"    place the active camera here (optional)
  --target "x,y,z"    aim the camera at this point (optional)
  --lens MM           camera focal length (optional)
  --log FILE          write progress lines to this file too (optional)
Env fallbacks: WANYI_BLENDER_OUT, WANYI_BLENDER_ENGINE, WANYI_BLENDER_SAMPLES.
"""
import os
import sys
import time

import bpy
from mathutils import Vector


def _args():
    out = []
    argv = list(sys.argv)
    if "--" in argv:
        out += argv[argv.index("--") + 1:]
    try:
        out += list(globals().get("WANYI_BLENDER_ARGS", []) or [])
    except Exception:
        pass
    return out


ARGS = _args()


def opt(name, default=None):
    if name in ARGS:
        i = ARGS.index(name)
        if i + 1 < len(ARGS):
            return ARGS[i + 1]
    return default


def flag(name):
    return name in ARGS


def vec3(text):
    parts = [p.strip() for p in text.replace(" ", ",").split(",") if p.strip()]
    if len(parts) != 3:
        raise ValueError("expected x,y,z: " + text)
    return Vector((float(parts[0]), float(parts[1]), float(parts[2])))


def log_line(path, text):
    line = time.strftime("%Y-%m-%d %H:%M:%S") + " " + text
    print(line, flush=True)
    if path:
        with open(path, "a") as f:
            f.write(line + "\n")


def aim(obj, target):
    d = (target - obj.location)
    if d.length > 1e-6:
        obj.rotation_euler = d.to_track_quat("-Z", "Y").to_euler()


def main():
    log_path = opt("--log")
    blend = opt("--blend")
    if blend:
        bpy.ops.wm.open_mainfile(filepath=os.path.abspath(blend))
        log_line(log_path, "opened " + blend)
    out = opt("--out") or os.environ.get("WANYI_BLENDER_OUT")
    if not out:
        raise SystemExit("render_scene.py: --out FILE.png is required")
    out = os.path.abspath(out)
    os.makedirs(os.path.dirname(out) or ".", exist_ok=True)
    scene = bpy.context.scene
    engine = (opt("--engine") or os.environ.get("WANYI_BLENDER_ENGINE")
              or "BLENDER_EEVEE").upper()
    if engine in ("EEVEE", "BLENDER_EEVEE_NEXT"):
        engine = "BLENDER_EEVEE"
    scene.render.engine = engine
    samples_text = opt("--samples") or os.environ.get("WANYI_BLENDER_SAMPLES")
    if samples_text:
        samples = max(1, int(samples_text))
        if engine == "CYCLES":
            scene.cycles.samples = samples
            scene.cycles.device = "CPU"
        else:
            scene.eevee.taa_render_samples = samples
    if opt("--width") or opt("--height"):
        scene.render.resolution_x = int(opt("--width") or scene.render.resolution_x)
        scene.render.resolution_y = int(opt("--height") or scene.render.resolution_y)
        scene.render.resolution_percentage = 100
    cam = scene.camera
    if opt("--camera") and cam is not None:
        cam.location = vec3(opt("--camera"))
        if opt("--target"):
            aim(cam, vec3(opt("--target")))
    elif opt("--target") and cam is not None:
        aim(cam, vec3(opt("--target")))
    if opt("--lens") and cam is not None and cam.data is not None:
        cam.data.lens = float(opt("--lens"))
    scene.render.image_settings.file_format = "PNG"
    scene.render.filepath = out
    log_line(log_path, "rendering %s %sx%s engine=%s samples=%s" % (
        out, scene.render.resolution_x, scene.render.resolution_y, engine,
        opt("--samples") or "default"))
    bpy.ops.render.render(write_still=True)
    size = os.path.getsize(out) if os.path.exists(out) else 0
    if size <= 0:
        raise RuntimeError("render produced no file: " + out)
    log_line(log_path, "RENDER_DONE %s (%d bytes)" % (out, size))


if __name__ == "__main__":
    main()
