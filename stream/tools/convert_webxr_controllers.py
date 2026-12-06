# Converts the PICO 4 and PICO 4 Ultra controller models of the WebXR Input Profiles registry (immersive-web,
# MIT license, see resources/rendermodels/LICENSE-webxr-input-profiles.md) into SteamVR render models for the NewLink
# driver. Run with Blender (4.2 or later):
#   blender --background --factory-startup --python stream/tools/convert_webxr_controllers.py -- <webxr> <rendermodels>
# <webxr> holds the registry's profiles as published in @webxr-input-profiles/assets 1.0.20:
#   <webxr>/pico-4/left.glb, right.glb and <webxr>/pico-4u/left.glb, right.glb, from
#   https://cdn.jsdelivr.net/npm/@webxr-input-profiles/assets@1.0.20/dist/profiles/<profile>/<side>.glb
# Each model becomes a folder <name>/ with one OBJ (+ MTL) per part and a PNG per texture: the shell (static) and the
# moving parts (trigger, grip, face buttons, thumbstick), whose motion SteamVR plays from the controller's input. The
# WebXR models carry, for each moving part, the transforms at both ends of its travel ("_min" and "_max" nodes): the
# motions in <name>.json come from those. <name>.json also has the pose components SteamVR needs.
import json
import math
import os
import sys

import bpy
import numpy as np
from mathutils import Euler, Matrix, Quaternion, Vector

argv = sys.argv[sys.argv.index("--") + 1:]
SRC, OUT = os.path.abspath(argv[0]), os.path.abspath(argv[1])

# Where each glTF goes in the frame of PICO's own SteamVR models (the glTF as Blender imports it, Z up): fitted on the
# controllers' parts, to within a tenth of a millimetre. That frame is SteamVR's Touch frame, whose "openxr_grip"
# (below) marks where the runtime's grip pose sits on the controller.
PLACE = {
    ("pico-4", "left"): [[1.0, -0.000211, -0.000575, 0.002752], [0.000392, -0.501271, 0.865291, -0.010991],
                         [-0.000471, -0.865291, -0.50127, 0.073781], [0, 0, 0, 1]],
    ("pico-4", "right"): [[1.0, 0.0, -6e-06, -0.002739], [5e-06, -0.499999, 0.866026, -0.01105],
                          [-4e-06, -0.866026, -0.499999, 0.07379], [0, 0, 0, 1]],
    ("pico-4u", "left"): [[0.994484, -0.104473, 0.009322, -0.001], [-0.008727, 0.006153, 0.999943, -0.015],
                          [-0.104525, -0.994509, 0.005208, 0.075], [0, 0, 0, 1]],
    ("pico-4u", "right"): [[0.994484, 0.104812, 0.00401, -0.000757], [-0.008725, 0.044567, 0.998968, -0.014985],
                           [0.104525, -0.993493, 0.045235, 0.074815], [0, 0, 0, 1]],
}
# Sideways shift (m, toward the inside of the hand) that puts the head's centre on the tip's x (-/+1.14 cm): measured
# on the converted shells, head centre at about +/-0.6 cm (PICO 4) and +/-0.4 cm (PICO 4 Ultra).
CENTRE_ON_TIP = {"pico-4": 0.0124, "pico-4u": 0.0105}   # tuned in the headset (the measured value minus 5 mm)
STICK_TRAVEL = 0.9     # share of the glTF thumbstick tilt drawn by SteamVR (checked in the headset)
MODELS = (("pico-4", "newlink_pico4_controller"), ("pico-4u", "newlink_pico4ultra_controller"))


def orthonormal(m):
    """The fitted transform, its rotation cleaned up to an exact one (the fit carries a little noise)."""
    M = np.array(m, float)
    U, _, Vt = np.linalg.svd(M[:3, :3])
    M[:3, :3] = U @ Vt
    return Matrix(M.tolist())


def pose_matrix(origin, rotate_xyz):
    return Matrix.Translation(Vector(origin)) @ Euler([math.radians(a) for a in rotate_xyz], "XYZ").to_matrix().to_4x4()


def our_grip(left):
    """Where the runtime's grip pose sits in the frame of the pose the driver reports: GripToTouchPose (server.cpp)
    moves the grip by (q, p); undone, the grip is at -q^-1 p, turned by q^-1."""
    m = 1.0 if left else -1.0
    q = Quaternion((0, 1, 0), math.radians(6.0 * m)) @ Quaternion((1, 0, 0), math.radians(-6.0))
    p = Vector((-0.01 * m, -0.035, 0.0)) + q @ Vector((0, 0, -0.11))
    gq = q.inverted()
    return gq, -(gq @ p)


def model_to_device(profile, side):
    """glTF -> the frame of the pose the driver reports, which is SteamVR's Touch frame (the driver turns the PICO
    grip into a Touch pose): placed exactly like PICO's models. The model's openxr_grip component only tells the
    runtime where the grip is; it does not move the model, so no grip-based correction belongs here (one was tried
    and turned the drawn controller by about 30 degrees in the headset)."""
    # Then moved sideways so that the controller's head is centred on the pointer (the tip pose, which matches the real
    # controller): placed like PICO's models, the head sat about 1.6 to 1.7 cm outward of it (seen in the headset).
    dx = CENTRE_ON_TIP[profile] * (1.0 if side == "left" else -1.0)
    return Matrix.Translation((dx, 0.0, 0.0)) @ orthonormal(PLACE[(profile, side)])


def texture_of(mat):
    if mat and mat.node_tree:
        for n in mat.node_tree.nodes:
            if n.type == "TEX_IMAGE" and n.image:
                return n.image
    return None


def base_colour(mat):
    if mat and mat.node_tree:
        for n in mat.node_tree.nodes:
            if n.type == "BSDF_PRINCIPLED":
                return tuple(n.inputs["Base Color"].default_value)
    return (0.8, 0.8, 0.8, 1.0)


# Moving parts: the WebXR node that carries the motion -> SteamVR component and the input that drives it.
def moving_parts(left):
    xy = ("x", "y") if left else ("a", "b")
    return {
        "xr_standard_trigger_pressed_value": ("trigger", {"type": "rotate", "trigger_path": "/input/trigger",
                                                          "controller_axis": 1, "controller_axis_component": 0}),
        "xr_standard_squeeze_pressed_value": ("button_grip", {"type": "rotate", "trigger_path": "/input/grip",
                                                              "controller_axis": 2, "controller_axis_component": 0}),
        "%s_button_pressed_value" % xy[0]: ("button_" + xy[0], {"type": "translate",
                                                                "pressed_path": "/input/%s/click" % xy[0],
                                                                "controller_button": 2}),
        "%s_button_pressed_value" % xy[1]: ("button_" + xy[1], {"type": "translate",
                                                                "pressed_path": "/input/%s/click" % xy[1],
                                                                "controller_button": 1}),
        "LMenu_pressed_value": ("button_enter", {"type": "translate", "pressed_path": "/input/system/click",
                                                 "controller_button": 0}),
        "xr_standard_thumbstick_pressed_value": ("thumbstick", {"type": "joystick", "controller_axis": 0,
                                                                "component_path": "/input/joystick"}),
    }


def sibling(node, suffix):
    base = node.name[:-len("_value")]
    return bpy.data.objects.get(base + suffix)


def delta(node, end, M):
    """The move of `node` from its rest pose to the end of its travel (`end`: "_min" or "_max"), in the device
    frame: a 4x4 matrix D with world_moved = D @ world_rest."""
    other = sibling(node, end)
    if other is None:
        return Matrix.Identity(4)
    D = other.matrix_world @ node.matrix_world.inverted()
    return M @ D @ M.inverted()


def rotation_of(D):
    """Axis and angle (degrees) of the turn in a rigid move."""
    q = D.to_quaternion()
    angle = math.degrees(q.angle)
    if angle < 1e-3:
        return None, 0.0
    if angle > 180:
        angle -= 360
    return q.axis.normalized(), angle


def origin_of(node, M):
    """A part turns about its node's origin (WebXR moves the node between its two end transforms)."""
    return (M @ node.matrix_world).translation


def v3(v, digits=6):
    return [round(float(x), digits) for x in v]


def motion_for(node, base, M):
    m = dict(base)
    if m["type"] == "joystick":
        x = bpy.data.objects.get("xr_standard_thumbstick_xaxis_pressed_value")
        y = bpy.data.objects.get("xr_standard_thumbstick_yaxis_pressed_value")
        ax_min, a_min = rotation_of(delta(x, "_min", M))
        ax_max, a_max = rotation_of(delta(x, "_max", M))
        ay_min, b_min = rotation_of(delta(y, "_min", M))
        ay_max, b_max = rotation_of(delta(y, "_max", M))
        centre = origin_of(x, M)
        # SteamVR tilts the stick about the X and Z axes of the frame rotate_xyz gives (the stick along its Y): X for
        # the vertical input, Z for the horizontal one, as its own Touch models do.
        x_axis = ay_max.normalized()
        z_axis = (ax_max - ax_max.dot(x_axis) * x_axis).normalized()
        y_axis = z_axis.cross(x_axis)
        # The stick's Y points out of the face plate, as in SteamVR's own models (a press moves it the other way).
        o = origin_of(node, M)
        if y_axis.dot(delta(node, "_max", M) @ o - o) > 0:
            z_axis = -z_axis
            y_axis = -y_axis
        frame = Matrix((x_axis, y_axis, z_axis)).transposed()
        e = frame.to_euler("XYZ")

        def signed(axis, angle, ref):
            # STICK_TRAVEL: the glTF's full tilt looks a little too far in the headset.
            return 0.0 if axis is None else round(STICK_TRAVEL * angle * (1.0 if axis.dot(ref) >= 0 else -1.0), 2)

        m["center"] = v3(centre)
        m["rotate_xyz"] = [round(math.degrees(a), 3) for a in e]
        # [at input -1, at input +1]. WebXR's y axis runs the other way (its "_min" is the stick pushed up, which is
        # +1 for SteamVR); its x axis matches.
        m["joystick_rotation_x"] = [signed(ay_max, b_max, x_axis), signed(ay_min, b_min, x_axis)]
        m["joystick_rotation_y"] = [signed(ax_min, a_min, z_axis), signed(ax_max, a_max, z_axis)]
        o = origin_of(node, M)
        press = delta(node, "_max", M) @ o - o
        m["press_translate"] = v3(press)
        return m
    d_max = delta(node, "_max", M)
    d_min = delta(node, "_min", M)
    if m["type"] == "rotate":
        axis, angle = rotation_of(d_max)
        if axis is not None and abs(angle) > 3.0:
            _, a0 = rotation_of(d_min)
            m["pivot"] = v3(origin_of(node, M))
            m["axis"] = v3(axis)
            m["value_mapping"] = [round(a0, 3), round(angle, 3)]
            return m
        # This part slides instead (an analog input driving a translation).
        m = {"type": "translate", "component_path": base["trigger_path"], "controller_axis": base["controller_axis"]}
    o = origin_of(node, M)
    t_max = d_max @ o - o
    if t_max.length < 1e-6:
        return None
    axis = t_max.normalized()
    m["axis"] = v3(axis)
    m["value_mapping"] = [round((d_min @ o - o).dot(axis), 6), round(t_max.length, 6)]
    return m


def convert(profile, side, name):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.import_scene.gltf(filepath=os.path.join(SRC, profile, side + ".glb"))
    bpy.context.view_layer.update()
    M = model_to_device(profile, side)
    parts_of = moving_parts(side == "left")
    # Triangles grouped by part (a moving part, or the shell) and texture.
    groups = {}
    dg = bpy.context.evaluated_depsgraph_get()
    for ob in bpy.context.scene.objects:
        if ob.type != "MESH":
            continue
        part = "body"
        node = ob.parent
        while node is not None:
            if node.name in parts_of:
                part = node.name
                break
            node = node.parent
        ev = ob.evaluated_get(dg)
        me = ev.to_mesh()
        me.calc_loop_triangles()
        world = M @ ob.matrix_world
        rot = world.to_3x3().inverted().transposed()
        uv = me.uv_layers.active.data if me.uv_layers.active else None
        normals = me.corner_normals
        for tri in me.loop_triangles:
            mat = me.materials[tri.material_index] if me.materials else None
            img = texture_of(mat)
            key = (part, ("img", img.name) if img else ("colour", base_colour(mat)))
            g = groups.setdefault(key, {"part": part, "image": img, "colour": base_colour(mat), "tris": []})
            corners = []
            for li in tri.loops:
                p = world @ me.vertices[me.loops[li].vertex_index].co
                n = (rot @ normals[li].vector).normalized()
                t = tuple(uv[li].uv) if (uv and img) else (0.5, 0.5)
                corners.append((tuple(p), tuple(n), t))
            g["tris"].append(corners)
        ev.to_mesh_clear()
    d = os.path.join(OUT, name)
    os.makedirs(d, exist_ok=True)
    for f in os.listdir(d):
        os.remove(os.path.join(d, f))
    textures = {}
    comps = {}
    statics = 0
    for g in sorted(groups.values(), key=lambda g: (g["part"] != "body", -len(g["tris"]))):
        png = texture_file(d, name, g, textures)
        if g["part"] == "body":
            comp = "body" if statics == 0 else "body%d" % statics
            statics += 1
            entry = {}
        else:
            comp, base = parts_of[g["part"]]
            if comp in comps:     # a second texture on a moving part: drawn still (none here)
                comp = comp + "_2"
            motion = motion_for(bpy.data.objects[g["part"]], base, M)
            entry = {"motion": motion} if motion else {}
        file = "%s_%s" % (name, comp)
        write_obj(d, file, png, g["tris"])
        entry = dict({"filename": file + ".obj"}, **entry)
        comps[comp] = entry
    comps.update(pose_components(side == "left", M @ orthonormal(PLACE[(profile, side)]).inverted()))
    with open(os.path.join(d, name + ".json"), "w", newline="\n") as f:
        json.dump({"components": comps}, f, indent=2)
    return sum(len(g["tris"]) for g in groups.values()), [k for k, v in comps.items() if "motion" in v]


def texture_file(d, name, g, textures):
    key = g["image"].name if g["image"] is not None else ("colour", g["colour"][:3])
    if key in textures:
        return textures[key]
    png = "%s_tex%d.png" % (name, len(textures))
    if g["image"] is not None:
        img = g["image"]
        img.file_format = "PNG"
        img.save(filepath=os.path.join(d, png))
    else:
        img = bpy.data.images.new(png, 4, 4, alpha=False)
        r, gg, b = g["colour"][:3]
        img.pixels = [r, gg, b, 1.0] * 16
        img.filepath_raw = os.path.join(d, png)
        img.file_format = "PNG"
        img.save()
    textures[key] = png
    return png


def write_obj(d, file, png, tris):
    with open(os.path.join(d, file + ".mtl"), "w", newline="\n") as f:
        f.write("newmtl body\nKa 1 1 1\nKd 1 1 1\nKs 0.2 0.2 0.2\nNs 40\nmap_Kd %s\n" % png)
    tables = ({}, {}, {})
    texts = ([], [], [])
    fs = []

    def index(k, text):
        t = tables[k]
        if text not in t:
            t[text] = len(t) + 1
            texts[k].append(text)
        return t[text]

    for tri in tris:
        idx = [(index(0, "v %.5f %.5f %.5f" % p), index(1, "vt %.5f %.5f" % t), index(2, "vn %.4f %.4f %.4f" % n))
               for p, n, t in tri]
        fs.append("f " + " ".join("%d/%d/%d" % c for c in idx))
    lines = ["# NewLink controller model, converted from the WebXR Input Profiles registry (MIT license)",
             "mtllib %s.mtl" % file, "o " + file] + texts[0] + texts[1] + texts[2] + ["usemtl body", "s 1"] + fs
    with open(os.path.join(d, file + ".obj"), "w", newline="\n") as f:
        f.write("\n".join(lines) + "\n")


def pose_components(left, touch_to_device):
    """SteamVR's pose components (component_local, in the model's frame): where the pointer starts and points (tip,
    openxr_aim) and the OpenXR grip, from the driver's pose (see our_grip), the aim being the grip moved as the PICO
    runtime reports it (measured in the driver's log: about 34 degrees down, 3.9 cm forward, 3.3 cm ahead); the hand
    grip and the base are those of the Touch frame, moved with the model."""
    m = 1.0 if left else -1.0
    gq, gp = our_grip(left)
    aq = Quaternion((0.956, -0.292, 0.0, 0.0)).normalized()   # (w, x, y, z), about -34 degrees about x
    ap = Vector((-0.002 * m, -0.039, -0.033))
    tq = gq @ aq
    tp = gp + gq @ ap

    def comp(pos, rot):
        e = rot.to_euler("XYZ")
        return {"component_local": {"origin": [round(pos.x, 5), round(pos.y, 5), round(pos.z, 5)],
                                    "rotate_xyz": [round(math.degrees(a), 2) for a in e]}}

    def moved(origin, rotate_xyz):
        P = touch_to_device @ pose_matrix(origin, rotate_xyz)
        return comp(P.translation, P.to_quaternion())

    return {
        "tip": comp(tp, tq),
        "openxr_aim": comp(tp, tq),
        "openxr_grip": comp(gp, gq),
        "handgrip": moved((0.0, 0.003, 0.097), (5.037, 0.0, 0.0)),
        "base": moved((-0.0034 * m, -0.0034, 0.1491), (-0.4, 180.0, 0.0)),
    }


for profile, model in MODELS:
    for side in ("left", "right"):
        name = "%s_%s" % (model, side)
        n, moving = convert(profile, side, name)
        print("%s: %d triangles, moving: %s" % (name, n, ", ".join(moving)))
