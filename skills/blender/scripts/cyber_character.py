"""Build a stylized cybernetic humanoid scene in Blender (v2 scripted skill).

Target character (from the user's brief): surreal, high-tech cyber human:
slim female body, short hair, bionic right leg and left arm prosthetics,
weapon, headphones and glasses. Built entirely from Blender primitives and
materials so it needs no external asset, runs headless, and renders on CPU
(EEVEE or Cycles).

Run headless:
  skills/blender/scripts/run_blender.sh cyber_character.py \
      --out "$PWD/blender_out" --name cyber --render --glb --save
Or inside a GUI Blender Python console (background mode works too):
  WANYI_BLENDER_ARGS = ['--out', '/path/blender_out', '--render', '--glb', '--save']
  exec(open('/path/to/skills/blender/scripts/cyber_character.py').read())

Coordinate convention: the character stands at the origin facing -Y (toward
the camera); up is +Z. In this frame the character's own right side is -X and
left side is +X.

Options (after `--`, in WANYI_BLENDER_ARGS, or env WANYI_BLENDER_ARGS):
  --out DIR           output directory (default: ./blender_out)
  --name NAME         base file name (default: cyber_character)
  --engine ENGINE     BLENDER_EEVEE (default) or CYCLES
  --samples N         render samples (default 32 EEVEE / 48 Cycles)
  --width W           render width (default 1080)
  --height H          render height (default 1350)
  --render            render a still PNG to <out>/<name>.png (on by default
                      unless --no-render is given)
  --save              save <out>/<name>.blend
  --glb               export <out>/<name>.glb
  --log FILE          append progress lines to this file (default <out>/<name>.log)
  --lighting neon     'neon' (default) or 'studio'
"""
import math
import os
import sys
import time

import bpy
from mathutils import Vector

# ---------------------------------------------------------------------------
# Args
# ---------------------------------------------------------------------------


def _args():
    out = []
    argv = list(sys.argv)
    if "--" in argv:
        out += argv[argv.index("--") + 1:]
    try:
        out += list(globals().get("WANYI_BLENDER_ARGS", []) or [])
    except Exception:
        pass
    env = os.environ.get("WANYI_BLENDER_ARGS")
    if env:
        out += env.split()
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


OUT = os.path.abspath(opt("--out", os.path.join(os.getcwd(), "blender_out")))
NAME = opt("--name", "cyber_character")
LOG = opt("--log", os.path.join(OUT, NAME + ".log"))


def log_line(text):
    line = time.strftime("%Y-%m-%d %H:%M:%S") + " " + text
    print(line, flush=True)
    try:
        os.makedirs(os.path.dirname(LOG) or ".", exist_ok=True)
        with open(LOG, "a") as f:
            f.write(line + "\n")
    except Exception:
        pass


# ---------------------------------------------------------------------------
# Scene / material helpers
# ---------------------------------------------------------------------------


def reset_scene():
    bpy.ops.object.select_all(action="SELECT")
    bpy.ops.object.delete(use_global=False)
    for block in (bpy.data.meshes, bpy.data.materials, bpy.data.cameras,
                  bpy.data.lights, bpy.data.curves):
        for item in list(block):
            if item.users == 0:
                block.remove(item)


def make_material(name, color, metallic=0.0, roughness=0.5, emission=None,
                  emission_strength=0.0, alpha=1.0):
    mat = bpy.data.materials.new(name)
    mat.use_nodes = True
    bsdf = mat.node_tree.nodes.get("Principled BSDF")
    if bsdf is not None:
        bsdf.inputs["Base Color"].default_value = (*color, 1.0)
        bsdf.inputs["Metallic"].default_value = metallic
        bsdf.inputs["Roughness"].default_value = roughness
        if "Alpha" in bsdf.inputs:
            bsdf.inputs["Alpha"].default_value = alpha
        if emission is not None:
            if "Emission Color" in bsdf.inputs:
                bsdf.inputs["Emission Color"].default_value = (*emission, 1.0)
            if "Emission Strength" in bsdf.inputs:
                bsdf.inputs["Emission Strength"].default_value = emission_strength
    if alpha < 1.0:
        mat.blend_method = "BLEND"
    mat.diffuse_color = (*color, alpha)
    return mat


def add_mesh_primitive(kind, name, location=(0, 0, 0), rotation=(0, 0, 0),
                       scale=(1, 1, 1), material=None, **kwargs):
    """Add a primitive mesh; kind: sphere/ico/cube/cone/cylinder/torus."""
    if kind in ("sphere", "ico"):
        if kind == "sphere":
            bpy.ops.mesh.primitive_uv_sphere_add(segments=24, ring_count=16,
                                                 radius=kwargs.get("radius", 1.0),
                                                 location=location)
        else:
            bpy.ops.mesh.primitive_ico_sphere_add(subdivisions=2,
                                                  radius=kwargs.get("radius", 1.0),
                                                  location=location)
    elif kind == "cube":
        bpy.ops.mesh.primitive_cube_add(size=kwargs.get("size", 1.0),
                                        location=location)
    elif kind == "cone":
        bpy.ops.mesh.primitive_cone_add(vertices=kwargs.get("vertices", 24),
                                        radius1=kwargs.get("radius1", 1.0),
                                        radius2=kwargs.get("radius2", 0.0),
                                        depth=kwargs.get("depth", 1.0),
                                        location=location)
    elif kind == "cylinder":
        bpy.ops.mesh.primitive_cylinder_add(vertices=kwargs.get("vertices", 24),
                                            radius=kwargs.get("radius", 1.0),
                                            depth=kwargs.get("depth", 1.0),
                                            location=location)
    elif kind == "torus":
        bpy.ops.mesh.primitive_torus_add(
            major_radius=kwargs.get("major_radius", 1.0),
            minor_radius=kwargs.get("minor_radius", 0.1),
            major_segments=kwargs.get("major_segments", 32),
            minor_segments=kwargs.get("minor_segments", 12),
            location=location)
    else:
        raise ValueError("unknown primitive: " + kind)
    obj = bpy.context.object
    obj.name = name
    obj.rotation_euler = rotation
    obj.scale = scale
    if material is not None:
        obj.data.materials.append(material)
    return obj


def smooth(obj):
    for poly in obj.data.polygons:
        poly.use_smooth = True


# ---------------------------------------------------------------------------
# Character geometry (1 unit = 1 m; character ~1.75m tall, facing -Y)
# ---------------------------------------------------------------------------

SKIN = (0.78, 0.56, 0.44)
HAIR = (0.05, 0.06, 0.09)
BIONIC_DARK = (0.06, 0.07, 0.09)
BIONIC_METAL = (0.62, 0.68, 0.74)
NEON_CYAN = (0.02, 0.85, 1.0)
NEON_PINK = (1.0, 0.05, 0.55)

# Character's own right side is -X and left side is +X (facing -Y).
RIGHT = -1.0
LEFT = 1.0


def build_character():
    skin = make_material("Skin", SKIN, metallic=0.0, roughness=0.55)
    cloth = make_material("Suit", (0.035, 0.04, 0.06), metallic=0.25, roughness=0.35)
    armor = make_material("Armor", (0.12, 0.14, 0.18), metallic=0.85, roughness=0.25)
    bionic = make_material("BionicMetal", BIONIC_METAL, metallic=1.0, roughness=0.18)
    bionic_dark = make_material("BionicDark", BIONIC_DARK, metallic=0.85, roughness=0.30)
    neon = make_material("NeonCyan", NEON_CYAN, metallic=0.0, roughness=0.2,
                         emission=NEON_CYAN, emission_strength=8.0)
    neon_pink = make_material("NeonPink", NEON_PINK, metallic=0.0, roughness=0.2,
                              emission=NEON_PINK, emission_strength=7.0)
    lens = make_material("Lens", (0.01, 0.02, 0.03), metallic=0.9, roughness=0.05,
                         emission=(0.05, 0.7, 0.9), emission_strength=1.2)
    hair_mat = make_material("Hair", HAIR, metallic=0.0, roughness=0.35)

    parts = []
    # --- Torso: slim hourglass silhouette from scaled spheres ---
    hips = add_mesh_primitive("sphere", "Hips", (0, 0, 0.98),
                              scale=(0.165, 0.115, 0.14), material=cloth)
    waist = add_mesh_primitive("sphere", "Waist", (0, 0, 1.15),
                               scale=(0.105, 0.08, 0.16), material=cloth)
    chest = add_mesh_primitive("sphere", "Chest", (0, 0, 1.36),
                               scale=(0.165, 0.11, 0.17), material=cloth)
    neck = add_mesh_primitive("cylinder", "Neck", (0, 0, 1.56), radius=0.045,
                              depth=0.12, material=skin)
    head = add_mesh_primitive("sphere", "Head", (0, 0, 1.69),
                              scale=(0.095, 0.105, 0.12), material=skin)
    for o in (hips, waist, chest, head, neck):
        smooth(o)
    parts += [hips, waist, chest, neck, head]

    # --- Short hair: cap + short swept fringe ---
    hair_cap = add_mesh_primitive("sphere", "HairCap", (0, 0.015, 1.74),
                                  scale=(0.105, 0.11, 0.10), material=hair_mat)
    smooth(hair_cap)
    parts.append(hair_cap)
    # Short side-swept bob pieces hugging the cheeks.
    for side in (RIGHT, LEFT):
        tag = "L" if side > 0 else "R"
        bob = add_mesh_primitive(
            "sphere", "HairSide" + tag, (side * 0.088, 0.005, 1.66),
            scale=(0.035, 0.065, 0.085), material=hair_mat)
        smooth(bob)
        parts.append(bob)
    fringe = add_mesh_primitive(
        "sphere", "HairFringe", (0.0, -0.075, 1.755),
        scale=(0.085, 0.035, 0.045), material=hair_mat)
    smooth(fringe)
    parts.append(fringe)

    # --- Glasses: thin frame + emissive cyan lenses ---
    for side in (RIGHT, LEFT):
        tag = "L" if side > 0 else "R"
        lens_obj = add_mesh_primitive(
            "cube", "Lens" + tag, (side * 0.045, -0.102, 1.70),
            scale=(0.038, 0.006, 0.022), material=lens)
        rim = add_mesh_primitive(
            "torus", "GlassesRim" + tag, (side * 0.045, -0.10, 1.70),
            rotation=(math.radians(90), 0, 0), scale=(1, 0.65, 1),
            material=armor, major_radius=0.042, minor_radius=0.005)
        smooth(rim)
        arm = add_mesh_primitive(
            "cube", "GlassesArm" + tag, (side * 0.09, -0.03, 1.70),
            scale=(0.004, 0.075, 0.005), material=armor)
        parts += [lens_obj, rim, arm]
    parts.append(add_mesh_primitive("cube", "GlassesBridge", (0, -0.105, 1.70),
                                    scale=(0.018, 0.004, 0.004), material=armor))

    # --- Headphones: ear cups + headband + glowing rings ---
    for side in (RIGHT, LEFT):
        tag = "L" if side > 0 else "R"
        cup = add_mesh_primitive(
            "cylinder", "EarCup" + tag, (side * 0.115, 0.0, 1.69),
            rotation=(0, math.radians(90), 0), radius=0.045, depth=0.04,
            material=armor)
        ring = add_mesh_primitive(
            "torus", "EarRing" + tag, (side * 0.137, 0.0, 1.69),
            rotation=(0, math.radians(90), 0), material=neon_pink,
            major_radius=0.043, minor_radius=0.006)
        smooth(cup); smooth(ring)
        parts += [cup, ring]
    band = add_mesh_primitive(
        "torus", "Headband", (0, 0.01, 1.735),
        rotation=(math.radians(90), 0, 0), scale=(1, 1, 0.30), material=armor,
        major_radius=0.116, minor_radius=0.012)
    smooth(band)
    parts.append(band)

    # --- Arms: right arm human (skin + sleeve), left arm bionic ---
    def human_arm(side, name):
        tag = "L" if side > 0 else "R"
        upper = add_mesh_primitive(
            "cylinder", name + "Upper" + tag, (side * 0.24, 0, 1.36),
            rotation=(0, math.radians(side * 18), 0), radius=0.045, depth=0.34,
            material=cloth)
        fore = add_mesh_primitive(
            "cylinder", name + "Fore" + tag, (side * 0.31, -0.02, 1.04),
            rotation=(math.radians(8), math.radians(side * 8), 0), radius=0.034,
            depth=0.32, material=skin)
        hand = add_mesh_primitive(
            "sphere", name + "Hand" + tag, (side * 0.33, -0.03, 0.85),
            scale=(0.036, 0.05, 0.07), material=skin)
        for o in (upper, fore, hand):
            smooth(o)
        return [upper, fore, hand]

    def bionic_arm(side, name):
        tag = "L" if side > 0 else "R"
        objs = []
        shoulder = add_mesh_primitive(
            "sphere", name + "Shoulder" + tag, (side * 0.20, 0, 1.42),
            scale=(0.075, 0.075, 0.075), material=bionic_dark)
        upper = add_mesh_primitive(
            "cylinder", name + "Upper" + tag, (side * 0.26, 0, 1.30),
            rotation=(0, math.radians(side * 20), 0), radius=0.042, depth=0.30,
            material=bionic)
        elbow = add_mesh_primitive(
            "sphere", name + "Elbow" + tag, (side * 0.31, 0.0, 1.15),
            scale=(0.05, 0.05, 0.05), material=bionic_dark)
        fore = add_mesh_primitive(
            "cylinder", name + "Fore" + tag, (side * 0.35, -0.05, 0.98),
            rotation=(math.radians(35), math.radians(side * 12), 0), radius=0.030,
            depth=0.30, material=bionic)
        wrist = add_mesh_primitive(
            "cylinder", name + "Wrist" + tag, (side * 0.38, -0.16, 0.86),
            rotation=(math.radians(55), math.radians(side * 10), 0), radius=0.034,
            depth=0.06, material=neon)
        hand = add_mesh_primitive(
            "sphere", name + "Hand" + tag, (side * 0.40, -0.22, 0.80),
            scale=(0.04, 0.06, 0.045), material=bionic_dark)
        for o in (shoulder, upper, elbow, fore, wrist, hand):
            smooth(o)
            objs.append(o)
        for i, z in enumerate((1.35, 1.24, 1.02, 0.94)):
            strip = add_mesh_primitive(
                "cube", name + "Neon%d" % i,
                (side * (0.235 + i * 0.035), -0.045 - i * 0.02, z),
                rotation=(0, math.radians(side * 16), 0),
                scale=(0.006, 0.04, 0.018), material=neon)
            objs.append(strip)
        return objs

    parts += human_arm(RIGHT, "ArmR")     # right arm: human
    parts += bionic_arm(LEFT, "ArmL")     # left arm: bionic

    # --- Legs: right leg bionic, left leg human ---
    def human_leg(side, name):
        tag = "L" if side > 0 else "R"
        thigh = add_mesh_primitive(
            "cylinder", name + "Thigh" + tag, (side * 0.09, 0, 0.66),
            rotation=(0, math.radians(side * 3), 0), radius=0.060, depth=0.52,
            material=cloth)
        calf = add_mesh_primitive(
            "cylinder", name + "Calf" + tag, (side * 0.085, 0, 0.26),
            radius=0.045, depth=0.46, material=skin)
        foot = add_mesh_primitive(
            "sphere", name + "Foot" + tag, (side * 0.085, -0.05, 0.045),
            scale=(0.045, 0.12, 0.045), material=armor)
        for o in (thigh, calf, foot):
            smooth(o)
        return [thigh, calf, foot]

    def bionic_leg(side, name):
        tag = "L" if side > 0 else "R"
        objs = []
        hip = add_mesh_primitive(
            "sphere", name + "Hip" + tag, (side * 0.095, 0, 0.92),
            scale=(0.075, 0.08, 0.075), material=bionic_dark)
        thigh = add_mesh_primitive(
            "cylinder", name + "Thigh" + tag, (side * 0.095, 0.005, 0.66),
            rotation=(0, math.radians(side * 4), 0), radius=0.055, depth=0.46,
            material=bionic)
        knee = add_mesh_primitive(
            "sphere", name + "Knee" + tag, (side * 0.095, -0.02, 0.42),
            scale=(0.06, 0.065, 0.06), material=bionic_dark)
        calf = add_mesh_primitive(
            "cylinder", name + "Calf" + tag, (side * 0.095, 0.0, 0.22),
            radius=0.042, depth=0.38, material=bionic)
        ankle = add_mesh_primitive(
            "cylinder", name + "Ankle" + tag, (side * 0.095, -0.01, 0.06),
            radius=0.036, depth=0.08, material=neon)
        foot = add_mesh_primitive(
            "sphere", name + "Foot" + tag, (side * 0.095, -0.05, 0.04),
            scale=(0.05, 0.13, 0.04), material=bionic_dark)
        for o in (hip, thigh, knee, calf, ankle, foot):
            smooth(o)
            objs.append(o)
        for i, (y, z) in enumerate(((-0.05, 0.80), (-0.055, 0.55), (-0.045, 0.30))):
            strip = add_mesh_primitive(
                "cube", name + "Neon%d" % i, (side * 0.095, y, z),
                scale=(0.02, 0.008, 0.045), material=neon)
            objs.append(strip)
        return objs

    parts += human_leg(LEFT, "LegL")      # left leg: human
    parts += bionic_leg(RIGHT, "LegR")    # right leg: bionic

    # --- Weapon: high-tech blade slung across the back + side hilt ---
    blade_rot = (math.radians(12), math.radians(62), math.radians(-22))
    blade = add_mesh_primitive(
        "cube", "Blade", (0.36, 0.10, 0.72), rotation=blade_rot,
        scale=(0.022, 0.016, 0.46), material=bionic)
    blade_edge = add_mesh_primitive(
        "cube", "BladeEdge", (0.38, 0.09, 0.75), rotation=blade_rot,
        scale=(0.007, 0.022, 0.45), material=neon)
    hilt = add_mesh_primitive(
        "cylinder", "Hilt", (0.235, 0.145, 1.02),
        rotation=(blade_rot[0], blade_rot[1] + math.radians(90), blade_rot[2]),
        radius=0.016, depth=0.22, material=bionic_dark)
    guard = add_mesh_primitive(
        "cube", "Guard", (0.27, 0.13, 0.95), rotation=blade_rot,
        scale=(0.075, 0.018, 0.022), material=armor)
    parts += [blade, blade_edge, hilt, guard]

    # --- Back spine tech pack ---
    pack = add_mesh_primitive(
        "cube", "SpinePack", (0, 0.105, 1.30),
        rotation=(math.radians(-8), 0, 0), scale=(0.09, 0.035, 0.20), material=armor)
    pack_glow = add_mesh_primitive(
        "cube", "SpineGlow", (0, 0.14, 1.30),
        rotation=(math.radians(-8), 0, 0), scale=(0.025, 0.008, 0.14), material=neon_pink)
    parts += [pack, pack_glow]
    return parts


# ---------------------------------------------------------------------------
# Environment: platform, floor grid, holographic backdrop
# ---------------------------------------------------------------------------


def build_environment():
    floor_mat = make_material("Floor", (0.015, 0.017, 0.022), metallic=0.4, roughness=0.25)
    grid_mat = make_material("GridNeon", (0.0, 0.35, 0.45), metallic=0.0, roughness=0.4,
                             emission=(0.0, 0.55, 0.7), emission_strength=2.0)
    backdrop_mat = make_material("Backdrop", (0.01, 0.012, 0.02), metallic=0.0,
                                 roughness=0.9)
    bpy.ops.mesh.primitive_plane_add(size=14, location=(0, 0, 0))
    floor = bpy.context.object
    floor.name = "Floor"
    floor.data.materials.append(floor_mat)

    for i in range(-6, 7):
        for axis in (0, 1):
            loc = (i * 0.6, 0, 0.002) if axis == 0 else (0, i * 0.6, 0.002)
            sc = (0.008, 3.4, 0.004) if axis == 0 else (3.4, 0.008, 0.004)
            bpy.ops.mesh.primitive_cube_add(size=1, location=loc)
            o = bpy.context.object
            o.name = "GridLine%d_%d" % (axis, i)
            o.scale = sc
            o.data.materials.append(grid_mat)

    # Circular back wall + halo rings behind the character
    bpy.ops.mesh.primitive_cylinder_add(vertices=64, radius=2.4, depth=0.05,
                                        location=(0, 2.2, 1.2),
                                        rotation=(math.radians(90), 0, 0))
    wall = bpy.context.object
    wall.name = "BackWall"
    wall.data.materials.append(backdrop_mat)

    halo_cyan = make_material("HaloCyan", (0.0, 0.7, 0.9), metallic=0.0, roughness=0.2,
                              emission=(0.02, 0.8, 1.0), emission_strength=6.0)
    halo_pink = make_material("HaloPink", (0.9, 0.05, 0.5), metallic=0.0, roughness=0.2,
                              emission=(1.0, 0.06, 0.55), emission_strength=4.0)
    for i, (r, mat) in enumerate(((1.35, halo_cyan), (1.75, halo_pink))):
        bpy.ops.mesh.primitive_torus_add(major_radius=r, minor_radius=0.012,
                                         major_segments=96, minor_segments=8,
                                         location=(0, 2.12 + i * 0.02, 1.25),
                                         rotation=(math.radians(90), 0, 0))
        o = bpy.context.object
        o.name = "Halo%d" % i
        o.data.materials.append(mat)
    return floor


# ---------------------------------------------------------------------------
# Lights and camera
# ---------------------------------------------------------------------------


def build_lights_and_camera(style="neon"):
    def area(name, loc, energy, color, size, rot):
        data = bpy.data.lights.new(name, type="AREA")
        data.energy = energy
        data.color = color
        data.size = size
        obj = bpy.data.objects.new(name, data)
        bpy.context.collection.objects.link(obj)
        obj.location = loc
        obj.rotation_euler = rot
        return obj

    def spot(name, loc, energy, color, rot, angle=math.radians(35)):
        data = bpy.data.lights.new(name, type="SPOT")
        data.energy = energy
        data.color = color
        data.spot_size = angle
        data.spot_blend = 0.4
        obj = bpy.data.objects.new(name, data)
        bpy.context.collection.objects.link(obj)
        obj.location = loc
        obj.rotation_euler = rot
        return obj

    area("KeyLight", (-2.2, -3.0, 3.0), 380, (1.0, 0.92, 0.85), 3.0,
         (math.radians(55), 0, math.radians(-35)))
    area("FillLight", (2.4, -2.4, 2.0), 160, (0.55, 0.72, 1.0), 2.5,
         (math.radians(62), 0, math.radians(40)))
    spot("RimCyan", (1.8, 2.4, 2.8), 650, (0.05, 0.85, 1.0),
         (math.radians(-55), 0, math.radians(150)))
    spot("RimPink", (-1.8, 2.4, 2.6), 550, (1.0, 0.08, 0.55),
         (math.radians(-55), 0, math.radians(-150)))
    if style == "studio":
        area("TopLight", (0, 0, 4.0), 400, (1, 1, 1), 3.0, (0, 0, 0))

    world = bpy.context.scene.world
    if world is None:
        world = bpy.data.worlds.new("World")
        bpy.context.scene.world = world
    world.use_nodes = True
    bg = world.node_tree.nodes.get("Background")
    if bg is not None:
        bg.inputs[0].default_value = (0.004, 0.006, 0.012, 1.0)
        bg.inputs[1].default_value = 1.0

    cam_data = bpy.data.cameras.new("Camera")
    cam_data.lens = 58
    cam = bpy.data.objects.new("Camera", cam_data)
    bpy.context.collection.objects.link(cam)
    cam.location = (1.55, -3.7, 1.28)
    target = Vector((0.0, 0.0, 0.95))
    cam.rotation_euler = (target - cam.location).to_track_quat("-Z", "Y").to_euler()
    bpy.context.scene.camera = cam
    return cam


# ---------------------------------------------------------------------------
# Render / save / export
# ---------------------------------------------------------------------------


def configure_render():
    scene = bpy.context.scene
    engine = (opt("--engine") or "BLENDER_EEVEE").upper()
    if engine in ("EEVEE", "BLENDER_EEVEE_NEXT"):
        engine = "BLENDER_EEVEE"
    scene.render.engine = engine
    scene.render.resolution_x = int(opt("--width", 1080))
    scene.render.resolution_y = int(opt("--height", 1350))
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = "PNG"
    scene.render.film_transparent = False
    samples = int(opt("--samples", 32 if engine == "BLENDER_EEVEE" else 48))
    if engine == "CYCLES":
        scene.cycles.samples = samples
        scene.cycles.device = "CPU"
        scene.cycles.max_bounces = 6
    else:
        scene.eevee.taa_render_samples = samples
    try:
        scene.view_settings.view_transform = "AgX"
    except Exception:
        pass
    return engine


def export_glb(path):
    bpy.ops.object.select_all(action="DESELECT")
    selected = 0
    for obj in bpy.context.view_layer.objects:
        if obj.type in {"MESH", "CURVE", "SURFACE", "FONT"} and not obj.hide_render:
            obj.select_set(True)
            selected += 1
    bpy.ops.export_scene.gltf(filepath=path, export_format="GLB",
                              use_selection=bool(selected), export_apply=True)
    log_line("GLB_DONE %s (%d bytes)" % (path, os.path.getsize(path)))


def main():
    os.makedirs(OUT, exist_ok=True)
    log_line("cyber_character start out=%s name=%s" % (OUT, NAME))
    reset_scene()
    parts = build_character()
    log_line("built %d character parts" % len(parts))
    build_environment()
    build_lights_and_camera(opt("--lighting", "neon"))
    engine = configure_render()
    do_render = not flag("--no-render") or flag("--render")
    if flag("--no-render"):
        do_render = False
    if flag("--render"):
        do_render = True
    if do_render:
        png = os.path.join(OUT, NAME + ".png")
        bpy.context.scene.render.filepath = png
        log_line("rendering %s (%s %dx%d)" % (
            png, engine, bpy.context.scene.render.resolution_x,
            bpy.context.scene.render.resolution_y))
        bpy.ops.render.render(write_still=True)
        log_line("RENDER_DONE %s (%d bytes)" % (png, os.path.getsize(png)))
    if flag("--save"):
        blend = os.path.join(OUT, NAME + ".blend")
        bpy.ops.wm.save_as_mainfile(filepath=blend, check_existing=False)
        log_line("SAVE_DONE %s (%d bytes)" % (blend, os.path.getsize(blend)))
    if flag("--glb"):
        export_glb(os.path.join(OUT, NAME + ".glb"))
    log_line("ALL_DONE name=%s" % NAME)


if __name__ == "__main__":
    main()
