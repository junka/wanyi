---
name: blender
description: Model, render and export 3D scenes in Blender (GUI keys or Python scripts).
when: User asks to operate Blender, model or render a 3D character/object in Blender.
---
# Blender skill v2 (Blender 5.3, GUI keys + scripted pipeline)

Two ways to drive Blender. Use **scripts** for anything complex (characters,
materials, lights, cameras, renders, long jobs); use **GUI keys** only for a
quick primitive or inspecting the open scene.

## A. Scripted pipeline (recommended)

Blender's built-in Python (`bpy`) does the heavy lifting; scripts live in
`skills/blender/scripts/` so they are versioned with the skill and need no
extra tool arguments:

| Script | Purpose |
| --- | --- |
| `cyber_character.py` | Builds the cybernetic humanoid scene (slim short-haired woman, bionic right leg + left arm, weapon, headphones, glasses, neon materials, lights, camera, platform/backdrop) and renders/saves/exports it |
| `render_scene.py` | Renders the open scene or `--blend FILE` to PNG (`--engine BLENDER_EEVEE|CYCLES`, `--samples`, `--width/--height`, `--camera x,y,z`, `--target x,y,z`, `--lens`, `--out`) |
| `export_scene.py` | Saves `.blend` (`--save`), exports `.glb` (`--glb`, `--prefix`) or `.obj` (`--obj`) |
| `run_blender.sh` | Headless wrapper: `run_blender.sh <script> [args...]` (`blender --background --factory-startup --python ... -- args`) |
| `install.sh` | Seeds `~/.wanyi-host/apps/Blender.yaml` (pre-learned UI knowledge) |

Typical workflow for "做一个超现实科技感赛博人类，仿生右腿和左臂，苗条短发女性，佩戴武器/耳机/眼镜，渲染":

1. `skill blender` (load this file), then review/adapt the script with
   `read_file skills/blender/scripts/cyber_character.py` and `edit_file` if the
   brief differs (colors, pose, props are plain parameters at the top of the
   file: `SKIN`, `HAIR`, `NEON_CYAN`, `NEON_PINK`, and the `build_character`
   sections).
2. Start the render as a **long job** (it can take seconds to minutes):
   `job run skills/blender/scripts/run_blender.sh cyber_character.py --out "$PWD/blender_out" --name cyber --render --save --glb --engine BLENDER_EEVEE --width 1080 --height 1350`
3. Poll with `job status <id>` / `job wait <id> 30`; copy the exact paths
   Blender printed: `blender_out/cyber.png`, `cyber.blend`, `cyber.glb`, and
   `blender_out/cyber.log` (the script logs `RENDER_DONE`, `SAVE_DONE`,
   `GLB_DONE`, `ALL_DONE`).
4. Look at the render with `view_image blender_out/cyber.png`: the image is
   attached to the next message; judge composition/lighting and iterate by
   editing the script and rerunning the job.
5. For Cycles instead of EEVEE pass `--engine CYCLES --samples 48` (CPU-only,
   slower but soft shadows/reflections); EEVEE is fast and gives the neon
   look. Keep renders bounded (`--width 1080 --height 1350`) on this machine.

Notes learned on this machine (Blender 5.3.1, Python 3.13):
- Headless works without a display (`run_blender.sh` uses `--background`);
  no GL context is needed for EEVEE or Cycles CPU.
- In Blender's Python console inside a GUI window, run a disk script with
  `exec(open('/path/script.py').read())`; pass options through
  `WANYI_BLENDER_ARGS = ['--out', '/path/out', '--render']` before `exec`.
  In background mode (the desktop is in use) open the console with
  `desktop_control 'window Blender; click 400 300; key shift+f4'`, type the
  `exec(...)` line, then `key Return`; no focus or pointer change.
- `cyber_character.py` options: `--out DIR --name NAME --engine BLENDER_EEVEE|CYCLES --samples N --width W --height H --render|--no-render --save --glb --lighting neon|studio`.
- Character faces -Y for the camera at -Y; character's right side is -X, left
  is +X (so bionic right leg = -X, bionic left arm = +X in the script's
  `RIGHT`/`LEFT` constants).

## B. GUI keys (v1, still valid for quick edits)

Blender is a self-drawn canvas app: `ui_inspect` sees noisy OCR and few widgets, so drive it with keyboard shortcuts through `desktop_control` (confirm tool; chain actions with `;` to fit the turn's tool-step budget). Prefix actions with `window Blender;` (or `window "<dialog title>";`) to drive it in the **background** without stealing focus or the pointer: coordinates still come from the last screenshot (mapped to screen pixels), and `screenshot` captures the window cleanly even when it is covered (XComposite). Without the prefix, `desktop_control` uses global XTest input and moves the real pointer (`move 400 300` in the viewport; never leave it over the timeline); click left (`click X Y left`) to focus the viewport first.

Core shortcuts (verified):
- Clear scene: `key a; key x; key Return`
- Search any command: `key F3; type <words>; key Return` (e.g. `add uv sphere`, `add cube`, `add cone`, `shade smooth`, `export gltf`)
- Transform modal: one `type` call with axis+number, then `key Return`: `s0.5` (uniform scale), `sz0.6` (axis scale), `gz1` (move), `rz45` (rotate). Negative values: `gz-0.5`.
- Rename: `key F2; type Name; key Return`
- Select all: `key a`; join selected into active: `key ctrl+j`; shade smooth: `key a; key F3; type shade smooth; key Return`
- Save As: `key ctrl+shift+s` opens a separate "Blender File View" window. `screenshot "Blender File View"` (so later click coordinates map into that window: origin is added automatically). In background mode use `desktop_control 'window "Blender File View"; click ...'`; otherwise focus it with `window_control focus "Blender File View"`. Click the directory path field near the top (~43% width, 3% height of the dialog), `key ctrl+a; type <dir>; key Return` (or click a bookmark in Recent), click the filename field at the bottom (~36%, 95%), `key ctrl+a; type <name>.blend; key Return`, then click the Blue **Save As** button at the bottom-right (~93% width, 95% height) — its center in a 1104x625 dialog at origin (385,57) is screen (1410,659). Wait ~1s; verify the title no longer shows `*` and the file exists.
- Export glTF: `key F3; type export gltf; key Return` opens the same file view in the blend directory with `<name>.glb`; `screenshot "Blender File View"`, click the bottom-right **Export glTF 2.0** button (screen ~(1416,661) for that dialog size/origin) or `key Return`; wait ~2s and verify the `.glb` exists.

GUI workflow: launch_app Blender -> dismiss splash with a left click -> viewport pointer -> clear scene -> build each part (F3 add, scale, move, rename) -> shade smooth -> optionally ctrl+j + rename -> save .blend -> export .glb -> `screenshot Blender` to verify and `read_file`/`os_lookup`? use bash `ls -l` or `glob` to confirm outputs. In background mode keep every step under `window Blender; ...` and `window "Blender File View"; ...`; the real pointer and keyboard focus stay where the user left them.

More detail, verified command log and UI knowledge tree: read `skills/blender/reference/blender_notes.md` and `skills/blender/reference/blender_ui_knowledge.yaml`; seed the app tree with `bash skills/blender/scripts/install.sh`.
