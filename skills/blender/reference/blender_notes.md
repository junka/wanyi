# Blender GUI notes (Blender 5.3.1, Linux X11)

Verified on 2026-12-28 by driving the real Blender window through `desktop_control`
(no scripts/console inside Blender, pure GUI input).

## Environment checks

- Desktop entry: `~/.local/share/applications/blender.desktop` (`Name=Blender`,
  `Exec=blender %f`, `StartupWMClass=Blender`). `launch_app blender` starts it or
  focuses the existing window.
- Blender window: title `(Unsaved) — Blender 5.3.1`, WM_CLASS `Blender`.
  Window capture at 1280x800 maps image px -> screen px by scale 1.25 on a
  1600x1000 display.
- Needs a GL context: under Xvfb start with
  `LIBGL_ALWAYS_SOFTWARE=1 MESA_GL_VERSION_OVERRIDE=4.5 blender --factory-startup --gpu-backend opengl`.
- Splash screen: click once inside the viewport (`move 400 300; click 400 300 left`).

## Interaction rules learned the hard way

1. The pointer must be over the 3D viewport before any shortcut. If it is over
   the timeline, `F3` triggers "No keyframes to slide between".
2. Function keys in `key`: pass `F3`/`f3` (f3 is normalized to F3 since the fix).
   Modifier combos: `key ctrl+shift+s`, `key shift+a`.
3. Use `move`/`click x y left`. X11 buttons are 1=left, 2=middle, 3=right.
   Earlier builds mapped left to 2; fixed 2026-12-28.
4. `key a` selects all; `key x` opens delete menu; `key Return` confirms.
5. F3 search: `key F3` -> `type add uv sphere` -> `key Return` adds at cursor.
6. Modal transforms accept a compact typed string in one call:
   `type sz0.6` then `key Return`; `type gz1.2` then `key Return`;
   `type s0.5`, `type rzz30` etc. Numbers with decimal point work; negative
   values work (`type gx-0.5`).
7. Rename: `key F2` -> `type Body` -> `key Return` (overwrites the name).
8. Shade smooth: select all (`key a`) then `key F3; type shade smooth; key Return`.
9. Join objects: with multiple selected, `key ctrl+j` joins into the active object.
10. Duplicate: `key shift+d` then `key x`/`key z` and numeric distance or Escape.

## Save / export

### Save .blend (`ctrl+shift+s`)

`key ctrl+shift+s` opens a separate X window titled `Blender File View`
(1104x625 in an 1600x1000 screen, at +385+57 under Xvfb without a WM; position
varies with the WM/desktop). Without a WM, focus it explicitly with
`window_control focus "Blender File View"` (or XSetInputFocus) for global
input, or drive it in the background with
`desktop_control 'window "Blender File View"; ...'` — XSendEvent synthetic
events go straight to the dialog without moving the pointer or changing focus
(verified for path field, bookmarks, filename field and Save As / Export
buttons; coordinates passed to `desktop_control` are screen pixels derived
from the last screenshot of that dialog, i.e. `image_coord * scale + origin`).

Inside that window (coordinates relative to its own 1104x625 pixels):
- directory path field: top bar, ~x=480, y=20 (click left, `key ctrl+a`,
  `type /tmp`, `key Return`). A relative/absolute path without trailing slash
  works; after confirmation the breadcrumb shows `/tmp/`.
- filename field: bottom bar, ~x=400, y=597 (click left, `key ctrl+a`,
  `type scene.blend`, `key Return` commits the edit). Then click the blue
  **Save As** button at bottom-right (~x=1031, y=604 in dialog pixels; screen
  (1410, 659) when origin is (385, 57)). A second blind `key Return` is not
  reliable; clicking the button works in background mode.
- After saving the main title becomes `scene [/tmp/scene.blend] — Blender 5.3.1`.

### Export glTF (.glb)

In the viewport: `key F3; type export gltf; key Return` opens the same
`Blender File View` in the blend's directory with `<name>.glb` prefilled, format
`glTF Binary (.glb)`. Focus it and `key Return` exports, or in background mode
click the blue **Export glTF 2.0** button at bottom-right (~x=1031, y=604
dialog pixels; screen (1416, 661) with origin (385, 57)). Verify with
`ls -l /tmp/<name>.glb` and check the GLB magic `glTF`.

### Background driving (no focus/pointer steal)

Prefix any `desktop_control` call with `window <target>;` (e.g.
`window Blender; key F3; type add cube; key Return`). This routes actions to
`IOsPrimitives::desktop_input_window`, which uses XSendEvent with its own
modifier-state tracking; `window;` restores global XTest input. Verified that
`XQueryPointer`/`XGetInputFocus` stay unchanged throughout a full model +
save + export run while another window covers Blender. `screenshot <window>`
uses XComposite to capture the real window content even when covered.

## Verified full modeling run (snowman)

Starting from default scene (`Cube`, `Camera`, `Light`), window 1280x800:

```
move 400 300; click 400 300 left          # dismiss splash, focus viewport
key a; key x; key Return                  # clear default scene
key F3; type add uv sphere; key Return    # Body
type sz0.8; key Return
type gz0.8; key Return
key F2; type Body; key Return
key F3; type add uv sphere; key Return    # Head
type s0.45; key Return
type gz1.9; key Return
key F2; type Head; key Return
key F3; type add cone; key Return         # Hat
type s0.5; key Return
type gz2.45; key Return
key F2; type Hat; key Return
key a; key F3; type shade smooth; key Return
key ctrl+j                                # join into one mesh
key F2; type Snowman; key Return
```

Result verified in Blender Properties panel: Snowman Location Z=2.45m,
Scale XYZ 0.5, single object in Outliner. Save produced a ~125 KB .blend; export
produced a ~50 KB .glb with node `Snowman`.

## App UI knowledge tree (pre-learned)

`~/.wanyi-host/apps/Blender.yaml` was seeded from `ui_inspect` on Blender with
levels (click paths): `/` root, `F3 Search`, `Add Menu`, `Add Menu / Mesh`,
`Cube Selected`. Because Blender has no AT-SPI tree and self-draws with low-contrast
text, OCR labels are noisy; treat the YAML as layout evidence (positions of the
Outliner, Properties transforms, menus) and use keyboard shortcuts for exact
actions. The tree is keyed by WM_CLASS `Blender` (via `ScreenShot.app`) so changing
the window title (unsaved `*`, file name) does not split the app knowledge.

## Useful searches

- F3 `add uv sphere`, `add ico sphere`, `add cone`, `add cube`, `add cylinder`,
  `add torus`, `add plane`
- F3 `shade smooth`, `shade auto smooth`
- F3 `export gltf`, `export obj`, `save as`
- F3 `duplicate objects`, `join`

## Scripted pipeline (v2, verified 2026-12-29)

Blender's built-in Python (`bpy`) plus the scripts in `skills/blender/scripts/`
replace long GUI key sequences for complex scenes (characters, materials,
lights, camera, render, save, export). Scripts are versioned in the skill
directory, so tool arguments stay short (the host runtime's ToolArgs is 8 KiB,
but scripts live on disk anyway).

### Headless (preferred, works with or without the GUI open)

`run_blender.sh` wraps `blender --background --factory-startup --python <script> -- <args>`:

```
skills/blender/scripts/run_blender.sh cyber_character.py \
    --out "$PWD/blender_out" --name cyber --render --save --glb \
    --engine BLENDER_EEVEE --width 1080 --height 1350
```

Run it through the `job` tool so the turn is not blocked:

```
job run skills/blender/scripts/run_blender.sh cyber_character.py --out "$PWD/blender_out" --name cyber --render --save --glb
job status <id>          # or: job wait <id> 60
job log <id>             # tail of .wanyi_jobs/job-<id>.log
view_image blender_out/cyber.png
```

The script writes `blender_out/cyber.png`, `cyber.blend`, `cyber.glb` and
`cyber.log` with `RENDER_DONE` / `SAVE_DONE` / `GLB_DONE` / `ALL_DONE` markers.
`view_image` attaches the render to the next model request for review; edit
the script (colors/sizes/parts are plain parameters) and rerun to iterate.

### Inside a GUI Blender via the Python console (background mode)

Click the viewport (`window Blender; click 400 300`), switch to the Python
console (`window Blender; key shift+f4`), then run a disk script:

```
window Blender; type WANYI_BLENDER_ARGS = ['--out', '/tmp/out', '--render']; key Return
window Blender; type exec(open('/path/skills/blender/scripts/cyber_character.py').read()); key Return
```

Synthetic background input keeps focus and pointer unchanged. Keep the
`type` text ASCII and single-line; for long commands write a small launcher
script to disk and `exec(open(...))` that.

### Verified primitives/API on Blender 5.3.1

- `bpy.ops.mesh.primitive_{uv_sphere,ico_sphere,cube,cone,cylinder,torus}_add(...)`,
  `bpy.ops.object.light_add(type='AREA'|'SPOT')`, `bpy.ops.object.camera_add(...)`.
- `mat.use_nodes = True`; Principled BSDF inputs: `Base Color`, `Metallic`,
  `Roughness`, `Emission Color`, `Emission Strength` (Blender 5 names; no
  `Emission` input).
- Engines: `BLENDER_EEVEE` (fast, `scene.eevee.taa_render_samples`) and
  `CYCLES` (`scene.cycles.device='CPU'`, `scene.cycles.samples`). EEVEE works
  headless without a GL context; Cycles CPU as well.
- `bpy.ops.export_scene.gltf(filepath=..., export_format='GLB',
  use_selection=True, export_apply=True)`; `bpy.ops.wm.save_as_mainfile(...)`.
- The cyber humanoid scene (`cyber_character.py`): slim short-haired female
  body, bionic right leg and left arm with emissive strips, human left leg and
  right arm, glasses with cyan lenses, headphones with pink emissive rings,
  back-slung blade + hilt, spine pack, neon floor grid, halo rings, key/fill/
  rim lights and a 3/4 front camera. Renders in ~1.5 s at 540x675 / 16 samples
  in EEVEE; full 1080x1350 / 32 samples takes a few seconds.
