"""Save and export the open Blender scene (or --blend FILE).

Works headless and in Blender's console:
  WANYI_BLENDER_ARGS = ['--save', '/path/scene.blend', '--glb', '/path/scene.glb']; exec(open('/.../export_scene.py').read())

Options (after `--`, or in WANYI_BLENDER_ARGS):
  --blend FILE        open this .blend first (default: the current scene)
  --save FILE.blend   save the scene as a .blend (optional)
  --glb FILE.glb      export glTF binary (optional)
  --obj FILE.obj      export Wavefront OBJ (optional)
  --prefix NAME       export only objects whose name starts with NAME
                      (default: all objects except lights/cameras for glTF)
  --log FILE          write progress lines to this file too (optional)
"""
import os
import sys
import time

import bpy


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


def log_line(path, text):
    line = time.strftime("%Y-%m-%d %H:%M:%S") + " " + text
    print(line, flush=True)
    if path:
        with open(path, "a") as f:
            f.write(line + "\n")


def select_for_export(prefix):
    view_layer = bpy.context.view_layer
    if view_layer is None:
        return
    for obj in view_layer.objects:
        try:
            obj.select_set(False)
        except Exception:
            pass
    chosen = []
    for obj in view_layer.objects:
        if obj.type not in {"MESH", "CURVE", "SURFACE", "META", "FONT", "ARMATURE", "EMPTY"}:
            continue
        if prefix and not obj.name.startswith(prefix):
            continue
        # Skip helper objects that were hidden from the render.
        if obj.hide_render:
            continue
        try:
            obj.select_set(True)
            chosen.append(obj)
        except Exception:
            pass
    if chosen:
        view_layer.objects.active = chosen[0]
    return len(chosen)


def main():
    log_path = opt("--log")
    blend = opt("--blend")
    if blend:
        bpy.ops.wm.open_mainfile(filepath=os.path.abspath(blend))
        log_line(log_path, "opened " + blend)
    save = opt("--save")
    glb = opt("--glb")
    obj_file = opt("--obj")
    if not (save or glb or obj_file):
        raise SystemExit("export_scene.py: pass at least one of --save/--glb/--obj")
    if save:
        save = os.path.abspath(save)
        os.makedirs(os.path.dirname(save) or ".", exist_ok=True)
        bpy.ops.wm.save_as_mainfile(filepath=save, check_existing=False)
        log_line(log_path, "SAVE_DONE %s (%d bytes)" % (save, os.path.getsize(save)))
    prefix = opt("--prefix")
    if glb:
        glb = os.path.abspath(glb)
        os.makedirs(os.path.dirname(glb) or ".", exist_ok=True)
        count = select_for_export(prefix)
        log_line(log_path, "exporting %d objects to %s" % (count or 0, glb))
        bpy.ops.export_scene.gltf(filepath=glb, export_format="GLB",
                                  use_selection=bool(count), export_apply=True)
        log_line(log_path, "GLB_DONE %s (%d bytes)" % (glb, os.path.getsize(glb)))
    if obj_file:
        obj_file = os.path.abspath(obj_file)
        os.makedirs(os.path.dirname(obj_file) or ".", exist_ok=True)
        count = select_for_export(prefix)
        bpy.ops.wm.obj_export(filepath=obj_file, export_selected_objects=bool(count),
                              export_materials=True)
        log_line(log_path, "OBJ_DONE %s (%d bytes)" % (obj_file, os.path.getsize(obj_file)))


if __name__ == "__main__":
    main()
