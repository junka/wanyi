---
name: blender
description: Drive Blender GUI to model, save .blend and export .glb via desktop_control keys.
when: User asks to operate Blender or model a 3D object in the desktop app.
---
# Blender GUI skill (Blender 5.3, keyboard-first)

Blender is a self-drawn canvas app: `ui_inspect` sees noisy OCR and few widgets, so drive it with keyboard shortcuts through `desktop_control` (confirm tool; chain actions with `;` to fit the turn's tool-step budget). Prefix actions with `window Blender;` (or `window "<dialog title>";`) to drive it in the **background** without stealing focus or the pointer: coordinates still come from the last screenshot (mapped to screen pixels), and `screenshot` captures the window cleanly even when it is covered (XComposite). Without the prefix, `desktop_control` uses global XTest input and moves the real pointer (`move 400 300` in the viewport; never leave it over the timeline); click left (`click X Y left`) to focus the viewport first.

Core shortcuts (verified):
- Clear scene: `key a; key x; key Return`
- Search any command: `key F3; type <words>; key Return` (e.g. `add uv sphere`, `add cube`, `add cone`, `shade smooth`, `export gltf`)
- Transform modal: one `type` call with axis+number, then `key Return`: `s0.5` (uniform scale), `sz0.6` (axis scale), `gz1` (move), `rz45` (rotate). Negative values: `gz-0.5`.
- Rename: `key F2; type Name; key Return`
- Select all: `key a`; join selected into active: `key ctrl+j`; shade smooth: `key a; key F3; type shade smooth; key Return`
- Save As: `key ctrl+shift+s` opens a separate "Blender File View" window. `screenshot "Blender File View"` (so later click coordinates map into that window: origin is added automatically). In background mode use `desktop_control 'window "Blender File View"; click ...'`; otherwise focus it with `window_control focus "Blender File View"`. Click the directory path field near the top (~43% width, 3% height of the dialog), `key ctrl+a; type <dir>; key Return` (or click a bookmark in Recent), click the filename field at the bottom (~36%, 95%), `key ctrl+a; type <name>.blend; key Return`, then click the Blue **Save As** button at the bottom-right (~93% width, 95% height) — its center in a 1104x625 dialog at origin (385,57) is screen (1410,659). Wait ~1s; verify the title no longer shows `*` and the file exists.
- Export glTF: `key F3; type export gltf; key Return` opens the same file view in the blend directory with `<name>.glb`; `screenshot "Blender File View"`, click the bottom-right **Export glTF 2.0** button (screen ~(1416,661) for that dialog size/origin) or `key Return`; wait ~2s and verify the `.glb` exists.

Workflow: launch_app Blender -> dismiss splash with a left click -> viewport pointer -> clear scene -> build each part (F3 add, scale, move, rename) -> shade smooth -> optionally ctrl+j + rename -> save .blend -> export .glb -> `screenshot Blender` to verify and `read_file`/`os_lookup`? use bash `ls -l` or `glob` to confirm outputs. In background mode keep every step under `window Blender; ...` and `window "Blender File View"; ...`; the real pointer and keyboard focus stay where the user left them.

More detail, verified command log and UI knowledge tree: read `skills/blender/reference/blender_notes.md` and `skills/blender/reference/blender_ui_knowledge.yaml`; seed the app tree with `bash skills/blender/scripts/install.sh`.
