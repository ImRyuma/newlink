"""Draws the SteamVR status icons of the NewLink driver (stream/driver/resources/icons).

Run with Blender (4.2 or later):
  blender --background --factory-startup --python stream/tools/make_icons.py -- <webxr>
<webxr> holds the WebXR Input Profiles registry's profiles (@webxr-input-profiles/assets 1.0.20, MIT), as for
convert_webxr_controllers.py: <webxr>/<profile>/right.glb.

Controllers are drawn from their 3D models: each model is ray cast in an orthographic view chosen per controller, and
the picture is its silhouette with thin cut lines where parts meet (thumbstick, buttons, trigger) and where one part
passes in front of another (the PICO 4 ring and grip). Left controllers are the right ones mirrored. Headsets have no
free 3D models: they are the app's home screen drawings (app/ui/app.js), seen from the front, as shapes and lines.

Each device gets an icon per state SteamVR shows: off (grey), searching (the outline; searching_alert adds a badge),
ready, ready_alert, ready_low (battery badge), standby (dimmed) and error (grey with a red badge). Like SteamVR's own
icons, each comes at two sizes: <name>.png and <name>_2x.png, which SteamVR picks on high-DPI screens. Controllers are
32 x 32 (64 x 64), headsets 50 x 32 (100 x 64).
SPDX-License-Identifier: GPL-3.0-or-later
"""
import math
import os
import struct
import sys
import zlib

import numpy as np

SS = 8                      # samples per pixel and axis
MINT = (159, 225, 203)      # NewLink logo mint
GREY = (120, 120, 128)
RED = (240, 72, 72)
ORANGE = (255, 170, 40)
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "driver", "resources", "icons")

# Controllers: WebXR profile and view of the right controller, as the direction the camera looks along (glTF as
# Blender imports it: Z up, the controller pointing along +Y) and a roll of the picture, in degrees. Optionally,
# marks: features the model only engraves, drawn as small rings (a point on the surface and a radius, in metres).
FACE = ((0.0, -0.6, -0.8), 180.0)    # looking at the buttons, grip down
RING_UP = ((0.0, 0.6, -0.8), 0.0)    # from above and behind: a ring over the buttons stands above them
CONTROLLERS = {
    "pico4": ("pico-4", ((-0.7, 0.5, -0.5), -45.0)),   # three quarters, from the thumb side: the ring around the grip
    "pico4ultra": ("pico-4u", FACE),
    "quest2": ("oculus-touch-v3", FACE),
    "quest3": ("meta-quest-touch-plus", FACE),
    # The Touch Pro's own camera, at the top of its face, tells it apart from the Touch Plus (drawn a little larger than
    # its 3 mm so that it reads as a ring).
    "questpro": ("meta-quest-touch-pro", FACE, [((-0.0113, 0.0444, -0.0118), 0.0045)]),
    "vivefocus3": ("htc-vive-focus-3", RING_UP),
}
# Icon sets: headset drawing and controller model. The Quest 3S has the Quest 3's controllers, the XR Elite and the
# Focus Vision the Focus 3's.
SETS = {
    "pico4": ("pico4", "pico4"),
    "pico4ultra": ("pico4ultra", "pico4ultra"),
    "quest2": ("quest2", "quest2"),
    "quest3": ("quest3", "quest3"),
    "quest3s": ("quest3s", "quest3"),
    "questpro": ("questpro", "questpro"),
    "vivefocus3": ("vivefocus3", "vivefocus3"),
    "vivexrelite": ("vivexrelite", "vivefocus3"),
    "vivefocusvision": ("vivefocusvision", "vivefocus3"),
}


# ---- image helpers (boolean masks sampled SS x SS per pixel) ----

def shift(m, dy, dx):
    out = np.zeros_like(m)
    h, w = m.shape
    out[max(dy, 0):h + min(dy, 0), max(dx, 0):w + min(dx, 0)] = m[max(-dy, 0):h + min(-dy, 0), max(-dx, 0):w + min(-dx, 0)]
    return out


def dilate(m, r):
    """Grows a mask by a disk of radius r samples."""
    out = m.copy()
    k = int(math.ceil(r))
    for dy in range(-k, k + 1):
        for dx in range(-k, k + 1):
            if (dy or dx) and dy * dy + dx * dx <= r * r:
                out |= shift(m, dy, dx)
    return out


def erode(m, r):
    return ~dilate(~m, r)


def components(m):
    """Labels of the 8-connected components of a mask (0 outside): each sample takes its neighbours' smallest label,
    then the label its label points to (pointer jumping), until nothing changes."""
    h, w = m.shape
    big = m.size
    lab = np.where(m, np.arange(m.size).reshape(m.shape), big)
    while True:
        best = lab
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                if dy or dx:
                    s = shift(lab, dy, dx)
                    s[~shift(m, dy, dx)] = big
                    best = np.minimum(best, s)
        best = np.where(m, best, big)
        flat = np.append(best.ravel(), big)
        for _ in range(8):
            best = np.where(m, flat[best], big)
            flat = np.append(best.ravel(), big)
        if np.array_equal(best, lab):
            return np.where(m, lab + 1, 0)
        lab = best


def drop_small(m, min_samples):
    lab = components(m)
    ids, counts = np.unique(lab[m], return_counts=True)
    small = ids[counts < min_samples]
    return m & ~np.isin(lab, small)


def smooth(m, r):
    """Rounds off jagged edges: box blur of radius r samples, thresholded at one half."""
    if r < 1:
        return m
    k = int(r)
    f = m.astype(np.float32)
    c = np.cumsum(np.cumsum(np.pad(f, ((k + 1, k), (k + 1, k))), 0), 1)
    s = c[2 * k + 1:, 2 * k + 1:] - c[:-2 * k - 1, 2 * k + 1:] - c[2 * k + 1:, :-2 * k - 1] + c[:-2 * k - 1, :-2 * k - 1]
    return s / (2 * k + 1) ** 2 > 0.5


def coverage(m):
    h, w = m.shape
    return m.reshape(h // SS, SS, w // SS, SS).mean((1, 3))


def write_png(path, rgba):
    h, w = rgba.shape[:2]
    raw = b"".join(b"\0" + row.tobytes() for row in rgba)

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    data = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
    data += chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(data)


# ---- controllers, from their 3D models ----

def cast_controller(glb, view, w, h, marks=()):
    """Ray casts a glTF model: object index, depth and normal per sample, the model's size in the picture, and where
    the marks fall in it (x, y and radius, in samples)."""
    import bpy
    from mathutils import Vector
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.import_scene.gltf(filepath=glb)
    objs = [o for o in bpy.context.scene.objects if o.type == "MESH" and o.visible_get()]
    # Only the parts an icon shows keep their own index (cut lines around them): the thumbstick, the two face buttons
    # and the trigger. Smaller buttons (home, menu, capture, power) and the grip button are drawn as the shell.
    shown = ("thumbstick", "joystick", "a_button", "b_button", "trigger")
    index = {o.name: (i + 2 if any(k in o.name.lower() for k in shown) else 1) for i, o in enumerate(objs)}
    d = Vector(view[0]).normalized()
    roll = math.radians(view[1])
    right = d.cross(Vector((0, 0, 1))).normalized()
    up = right.cross(d).normalized()
    right, up = right * math.cos(roll) + up * math.sin(roll), up * math.cos(roll) - right * math.sin(roll)
    pts = np.array([[p.dot(right), p.dot(up), p.dot(d)]
                    for o in objs for p in (o.matrix_world @ v.co for v in o.data.vertices)])
    lo, hi = pts[:, :2].min(0), pts[:, :2].max(0)
    centre = (lo + hi) / 2
    W, H = w * SS, h * SS
    margin = 0.04
    scale = max((hi[0] - lo[0]) / (W * (1 - 2 * margin)), (hi[1] - lo[1]) / (H * (1 - 2 * margin)))  # m per sample
    z0 = pts[:, 2].min() - 1.0
    ids = np.zeros((H, W), np.int32)
    depth = np.zeros((H, W))
    normal = np.zeros((H, W, 3))
    dg = bpy.context.evaluated_depsgraph_get()
    scene = bpy.context.scene
    for y in range(H):
        v = centre[1] + (H / 2 - y - 0.5) * scale
        for x in range(W):
            u = centre[0] + (x + 0.5 - W / 2) * scale
            hit, loc, n, _, ob, _ = scene.ray_cast(dg, right * u + up * v + d * z0, d)
            if hit:
                ids[y, x] = index.get(ob.name, len(index) + 1)
                depth[y, x] = (loc - right * u - up * v).dot(d)
                normal[y, x] = n
    facing = np.abs(normal @ np.array(d))
    spots = [((Vector(p).dot(right) - centre[0]) / scale + W / 2, (centre[1] - Vector(p).dot(up)) / scale + H / 2, r / scale)
             for p, r in marks]
    return ids, depth, facing, scale, spots


def controller_mask(cast, gap):
    """The picture and the plain silhouette. The picture is the silhouette with cut lines gap pixels wide: between parts, and where the depth jumps (one part over another).
    Depth jumps between two samples seen edge-on are the slope of one surface, not an edge: skipped."""
    ids, depth, facing, scale, spots = cast
    mask = ids > 0
    graze = facing < 0.35
    edge = np.zeros_like(mask)
    for dy, dx in ((0, 1), (1, 0), (1, 1), (1, -1)):
        a, b = mask, shift(mask, -dy, -dx)
        ia, ib = ids, shift(ids, -dy, -dx)
        da, db = depth, shift(depth, -dy, -dx)
        ga, gb = graze, shift(graze, -dy, -dx)
        e = a & b & ((ia != ib) | ((np.abs(da - db) > 0.006) & ~(ga & gb)))   # parts meet, or a 6 mm step
        edge |= e | shift(e, dy, dx)
    edge = drop_small(edge, 3 * SS * SS // 2)           # stray ticks shorter than about a pixel and a half
    fill = mask & ~dilate(edge, gap * SS / 2)
    fill = drop_small(smooth(fill, SS * 0.4), SS * SS)  # crumbs under a pixel
    gaps = ~fill & mask
    fill |= gaps & ~drop_small(gaps, SS * SS // 2)   # close pinholes
    H, W = mask.shape
    ys, xs = np.mgrid[0:H, 0:W] + 0.5
    for sx, sy, r in spots:   # a cut line drawn as a circle, like those around the buttons
        r = max(r, 1.5 * SS)
        fill &= ~(np.abs(np.hypot(xs - sx, ys - sy) - r) <= gap * SS / 2)
    return fill, mask   # the picture and the plain silhouette


# ---- headsets, seen from the front ----

def grid(w, h):
    ys, xs = np.mgrid[0:h * SS, 0:w * SS]
    return (xs + 0.5) / SS, (ys + 0.5) / SS


def rbox(x, y, cx, cy, hw, hh, r):
    qx, qy = np.abs(x - cx) - hw + r, np.abs(y - cy) - hh + r
    return np.hypot(np.maximum(qx, 0), np.maximum(qy, 0)) + np.minimum(np.maximum(qx, qy), 0) - r


def circle(x, y, cx, cy, r):
    return np.hypot(x - cx, y - cy) - r


def pill(x, y, cx, cy, hw, hh):
    return rbox(x, y, cx, cy, hw, hh, min(hw, hh))


# The home screen's headset drawings (app/ui/app.js, ARTS and headsetArt()), in their 160 x 90 frame: keep the two in
# step. Per headset: "back" (strap mounts, face cushion, head dome: drawn behind the body, a line between them), "shell"
# (the body), "plate" (its front face: its edge is a line), "rings" (circles drawn as lines) and "holes" (cameras,
# grilles and slots, cut out; a lens is kept inside the larger cameras and pills). Shapes are SVG paths, rounded boxes
# ("box", x, y, w, h, r), pills ("pill", cx, cy, w, h; "slot" for one cut out whole) or circles ("cam", cx, cy, r;
# "pin" for a pinhole, allowed smaller than a camera).
PICO4_BODY = "M30 12H130Q154 12 154 38V50Q154 76 130 78H104Q96 78 91 72Q86 67 80 67Q74 67 69 72Q64 78 56 78H30Q6 76 6 50V38Q6 12 30 12Z"
PICO4_FACE = "M32 20H128Q146 20 146 38V48Q146 64 128 65H102Q95 65 90 61Q86 58 80 58Q74 58 70 61Q65 65 58 65H32Q14 64 14 48V38Q14 20 32 20Z"
QUEST_BODY = "M28 13H132Q153 13 153 34V46Q153 70 128 74Q114 76 100 76H60Q46 76 32 74Q7 70 7 46V34Q7 13 28 13Z"
QUEST_FACE = "M30 17H130Q149 17 149 35V46Q149 67 126 70Q113 72 100 72H60Q47 72 34 70Q11 67 11 46V35Q11 17 30 17Z"
FOCUS_BODY = "M30 12H130Q154 12 154 36V54Q154 78 130 78H100Q92 78 88 72Q84 68 80 68Q76 68 72 72Q68 78 60 78H30Q6 78 6 54V36Q6 12 30 12Z"
FOCUS_FACE = "M32 20H128Q146 20 146 38V50Q146 66 128 66H98Q90 66 86 60Q83 56 80 56Q77 56 74 60Q70 66 62 66H32Q14 66 14 50V38Q14 20 32 20Z"
HEADSETS = {
    # White frame with a nose cutout around the plate, the long vent grille above the plate, a camera at each frame
    # corner (checked on PICO's front views; the small grille over the nose is too small to draw).
    "pico4": {"shell": [PICO4_BODY], "plate": PICO4_FACE,
              "holes": [("slot", 80, 15.5, 40, 1.2),
                        ("cam", 17, 22, 2.2), ("cam", 143, 22, 2.2), ("cam", 24, 67, 2.2), ("cam", 136, 67, 2.2)]},
    # The PICO 4 body; a bar across the plate with a colour camera at each end and the depth sensor between them,
    # the same grille and corner cameras.
    "pico4ultra": {"shell": [PICO4_BODY], "plate": PICO4_FACE, "rings": [("pill", 80, 42, 62, 12)],
                   "holes": [("cam", 56, 42, 4), ("cam", 104, 42, 4), ("slot", 80, 42, 0.8, 10),
                             ("slot", 80, 15.5, 40, 1.2),
                             ("cam", 17, 22, 2.2), ("cam", 143, 22, 2.2), ("cam", 24, 67, 2.2), ("cam", 136, 67, 2.2)]},
    # Softly rounded one-piece front over the dark face cushion, two small cameras on the upper corners and two on the
    # lower part of the front, strap mounts on the sides and the strap on top.
    "quest2": {"back": [("box", 40, 5, 80, 10, 4), ("box", 72, 0, 16, 14, 2), ("box", 5, 31, 12, 24, 4), ("box", 143, 31, 12, 24, 4),
                        ("box", 34, 70, 92, 18, 8)],
               "shell": [("box", 14, 8, 132, 76, 30)],
               "holes": [("cam", 22, 20, 1.6), ("cam", 138, 20, 1.6), ("cam", 42, 72, 2.4), ("cam", 118, 72, 2.4)]},
    # Body narrower at the bottom, its front cover inset, three sensor pills grouped in the middle: the outer two hold
    # two cameras each, the middle one (the depth sensor) only two pinholes: one in its upper part, the microphone low.
    "quest3": {"shell": [QUEST_BODY], "plate": QUEST_FACE,
               "holes": [("pill", x, 47, 11, 25) for x in (62, 80, 98)]
                        + [("cam", x, y, 2.6) for x in (62, 98) for y in (41, 53)] + [("pin", 80, 42.5, 0.5), ("pin", 80, 53, 0.4)]},
    # Same body, a triangle of three cameras on each side of the middle.
    "quest3s": {"shell": [QUEST_BODY], "plate": QUEST_FACE,
                "holes": [("cam", 60, 43, 3.4), ("cam", 60, 55, 3.4), ("cam", 51, 49, 4),
                          ("cam", 100, 43, 3.4), ("cam", 100, 55, 3.4), ("cam", 109, 49, 4)]},
    # Tall visor with round sides and a wide nose arch, the head dome behind it; two large discs in its lower half,
    # each with a camera on its outer side, a third camera in the middle.
    "questpro": {"back": ["M32 34Q34 2 80 2Q126 2 128 34Z"],
                 "shell": ["M44 27H116Q141 27 142 54Q142 85 116 87H101Q91 87 87 81Q84 76 80 76Q76 76 73 81Q69 87 59 87H44Q18 85 18 54Q19 27 44 27Z"],
                 "plate": "M44 30H116Q138 30 139 54Q139 82 116 84H100Q92 84 88 78Q84 73 80 73Q76 73 72 78Q68 84 60 84H44Q21 82 21 54Q22 30 44 30Z",
                 "rings": [("cam", 60, 67, 9.5), ("cam", 100, 67, 9.5)],
                 "holes": [("cam", 54, 69, 2.3), ("cam", 106, 69, 2.3), ("cam", 80, 62, 2.6)]},
    # Visor with a nose cutout inset in a frame, one long slot on top of the frame, a camera at each frame corner, the
    # strap mounts on the sides and on top.
    "vivefocus3": {"back": [("box", 70, 1, 20, 16, 2), ("box", 1, 26, 9, 30, 3), ("box", 150, 26, 9, 30, 3)],
                   "shell": [FOCUS_BODY], "plate": FOCUS_FACE,
                   "holes": [("slot", 80, 16, 46, 2.6), ("cam", 17, 24, 2.4), ("cam", 143, 24, 2.4),
                             ("cam", 22, 71, 2.4), ("cam", 138, 71, 2.4)]},
    # VIVE XR Elite: two large lenses in frames joined by a narrow bridge that holds a grille, a small camera, the
    # round colour camera and the depth sensor at its foot; a tracking camera on the outer edge of each lens.
    "vivexrelite": {"back": [("box", 1, 36, 14, 12, 4), ("box", 145, 36, 14, 12, 4)],
                    "shell": [("box", 8, 15, 66, 62, 19), ("box", 86, 15, 66, 62, 19), ("box", 66, 17, 28, 52, 8)],
                    "plate": [("box", 13, 20, 56, 52, 15), ("box", 91, 20, 56, 52, 15)],
                    "holes": [("slot", 80, 22, 9, 3), ("cam", 80, 31, 1.6), ("cam", 80, 43, 4), ("cam", 80, 63, 1.6),
                              ("cam", 18, 46, 1.7), ("cam", 142, 46, 1.7)]},
    # VIVE Focus Vision: the Focus 3's frame and strap mounts around one visor with a nose cutout; the two colour
    # cameras at mid-height, a wide slot on top of the frame, the depth sensor at the nose, cameras on the frame
    # corners.
    "vivefocusvision": {"back": [("box", 70, 1, 20, 16, 2), ("box", 1, 26, 9, 30, 3), ("box", 150, 26, 9, 30, 3)],
                        "shell": [FOCUS_BODY], "plate": FOCUS_FACE,
                        "holes": [("slot", 80, 16, 30, 2.8), ("cam", 56, 41, 5.2), ("cam", 104, 41, 5.2), ("cam", 80, 62, 2.2),
                                  ("cam", 20, 22, 1.8), ("cam", 140, 22, 1.8), ("cam", 30, 72, 1.8), ("cam", 130, 72, 1.8)]},
}


def path_polygons(d, steps=12):
    """Polygons of an SVG path made of absolute M, L, H, V, Q and Z commands, its curves cut into segments."""
    import re
    toks = re.findall(r"[MLHVQZ]|-?\d*\.?\d+", d)
    polys, cur, x, y, i, cmd = [], [], 0.0, 0.0, 0, None
    while i < len(toks):
        if toks[i] in "MLHVQZ":
            cmd = toks[i]
            i += 1
            if cmd == "Z":
                if cur:
                    polys.append(cur)
                cur = []
                continue
        nums = lambda n: [float(t) for t in toks[i:i + n]]
        if cmd == "M":
            if cur:
                polys.append(cur)
            x, y = nums(2)
            cur = [(x, y)]
            i += 2
        elif cmd == "L":
            x, y = nums(2)
            cur.append((x, y))
            i += 2
        elif cmd == "H":
            x = nums(1)[0]
            cur.append((x, y))
            i += 1
        elif cmd == "V":
            y = nums(1)[0]
            cur.append((x, y))
            i += 1
        elif cmd == "Q":
            cx, cy, ex, ey = nums(4)
            for k in range(1, steps + 1):
                t = k / steps
                cur.append(((1 - t) ** 2 * x + 2 * (1 - t) * t * cx + t * t * ex, (1 - t) ** 2 * y + 2 * (1 - t) * t * cy + t * t * ey))
            x, y = ex, ey
            i += 4
    if cur:
        polys.append(cur)
    return polys


def inside_path(d, x, y):
    """Even-odd inside test of an SVG path on sample coordinates."""
    out = np.zeros(x.shape, bool)
    for poly in path_polygons(d):
        p = np.array(poly)
        x0, y0 = p[:, 0], p[:, 1]
        x1, y1 = np.roll(x0, -1), np.roll(y0, -1)
        for ax, ay, bx, by in zip(x0, y0, x1, y1):
            if ay == by:
                continue
            crosses = (ay > y) != (by > y)
            xi = ax + (y - ay) * (bx - ax) / (by - ay)
            out ^= crosses & (x < xi)
    return out


def shape_mask(s, x, y, grow=0.0):
    """A shape on sample coordinates (art units), grown by grow art units (circles and pills only)."""
    if isinstance(s, str):
        return inside_path(s, x, y)
    kind = s[0]
    if kind == "box":
        _, bx, by, bw, bh, r = s
        return rbox(x, y, bx + bw / 2, by + bh / 2, bw / 2, bh / 2, r) <= grow
    if kind in ("pill", "slot"):
        _, cx, cy, w, h = s
        return pill(x, y, cx, cy, w / 2, h / 2) <= grow
    _, cx, cy, r = s
    return circle(x, y, cx, cy, r) <= grow


def boundary(m):
    return m & ~erode(m, 1)


def headset_mask(kind, w, h, gap):
    """The picture and the plain silhouette of a headset, its home screen drawing fitted into w x h pixels."""
    art = HEADSETS[kind]
    # Fit: the drawing's extent (body and back), centred, one pixel of margin at 1x.
    xs, ys = np.mgrid[0:90 * 4, 0:160 * 4][::-1]
    xs, ys = (xs + 0.5) / 4, (ys + 0.5) / 4
    full = np.zeros(xs.shape, bool)
    for s in art.get("back", []) + art["shell"]:
        full |= shape_mask(s, xs, ys)
    yy, xx = np.nonzero(full)
    x0, x1, y0, y1 = xx.min() / 4, (xx.max() + 1) / 4, yy.min() / 4, (yy.max() + 1) / 4
    px = h / 32.0                                   # one 1x pixel, in pixels of this size
    scale = min((w - 2 * px) / (x1 - x0), (h - 2 * px) / (y1 - y0))   # pixels per art unit
    gx, gy = grid(w, h)
    x = (gx - w / 2) / scale + (x0 + x1) / 2
    y = (gy - h / 2) / scale + (y0 + y1) / 2
    back = np.zeros(x.shape, bool)
    for s in art.get("back", []):
        back |= shape_mask(s, x, y)
    shell = np.zeros(x.shape, bool)
    for s in art["shell"]:
        shell |= shape_mask(s, x, y)
    silhouette = back | shell
    half = gap * SS / 2
    cuts = np.zeros(x.shape, bool)
    if back.any():   # where the body meets what is behind it
        cuts |= dilate(boundary(shell) & dilate(back & ~shell, 2), half)
    if "plate" in art:
        plates = art["plate"] if isinstance(art["plate"], list) else [art["plate"]]
        plate = np.zeros(x.shape, bool)
        for s in plates:
            plate |= shape_mask(s, x, y)
        cuts |= dilate(boundary(plate), half)
    for s in art.get("rings", []):
        cuts |= dilate(boundary(shape_mask(s, x, y)), half)
    fill = silhouette & ~cuts
    min_r = 0.9 * px / scale                        # holes stay at least about two pixels wide at 1x
    for s in art.get("holes", []):
        if s[0] == "cam":
            s = (s[0], s[1], s[2], max(s[3], min_r))
        elif s[0] == "pin":   # a pinhole: about one pixel wide at 1x
            s = (s[0], s[1], s[2], max(s[3], 0.5 * px / scale))
        elif s[0] == "pill":
            s = (s[0], s[1], s[2], max(s[3], 2 * min_r), max(s[4], 2 * min_r))
        else:   # a slot: a line, as thin as the cut lines
            s = (s[0], s[1], s[2], max(s[3], gap / scale), max(s[4], gap / scale))
        hole = shape_mask(s, x, y)
        fill &= ~hole
        if s[0] not in ("slot", "pin"):   # a lens inside the cut ring when there is room
            fill |= shape_mask(s, x, y, -gap * 1.2 / scale) & silhouette
    return fill, silhouette


# ---- states ----

def badge(kind, w, h):
    """Status mark at the bottom right (mask, colour) and the room cleared around it."""
    s = h / 32.0
    x, y = grid(w, h)
    x, y = x / s, y / s
    cx, cy = w / s - 6.5, 25.5
    if kind == "low":   # battery, nearly empty
        shell = np.maximum(rbox(x, y, cx - 0.6, cy, 5.2, 3.4, 1.2), -rbox(x, y, cx - 0.6, cy, 3.9, 2.1, 0.4))
        tip = rbox(x, y, cx + 5.3, cy, 0.9, 1.5, 0.4)
        level = rbox(x, y, cx - 3.3, cy, 1.0, 1.4, 0.2)
        mark = np.minimum(np.minimum(shell, tip), level)
        outer = np.minimum(rbox(x, y, cx - 0.6, cy, 5.2, 3.4, 1.2), tip)
        return mark <= 0, outer <= 1.4, ORANGE
    disc = circle(x, y, cx, cy, 5.6)
    bang = np.minimum(pill(x, y, cx, cy - 1.1, 0.9, 2.6), circle(x, y, cx, cy + 3.1, 0.95))
    return (disc <= 0) & ~(bang <= 0), disc <= 1.4, (RED if kind == "error" else ORANGE)


def compose(w, h, layers):
    """layers: (mask, colour, alpha), drawn in order, as an RGBA image."""
    rgb = np.zeros((h, w, 3))
    a = np.zeros((h, w))
    for m, col, alpha in layers:
        ca = coverage(m) * alpha
        na = ca + a * (1 - ca)
        safe = np.where(na > 0, na, 1)
        rgb = (np.array(col)[None, None, :] * ca[..., None] + rgb * (a * (1 - ca))[..., None]) / safe[..., None]
        a = na
    out = np.zeros((h, w, 4), np.uint8)
    out[..., :3] = np.clip(rgb + 0.5, 0, 255).astype(np.uint8)
    out[..., 3] = np.clip(a * 255 + 0.5, 0, 255).astype(np.uint8)
    return out


def states(fill, silhouette, w, h):
    line = silhouette & ~erode(silhouette, 1.3 * SS * h / 32.0)
    out = {}

    def with_badge(base, kind):
        mark, room, col = badge(kind, w, h)
        return base & ~room, mark, col
    out["off"] = [(fill, GREY, 0.8)]
    out["searching"] = [(line, MINT, 1.0)]
    cut, mark, col = with_badge(line, "alert")
    out["searching_alert"] = [(cut, MINT, 1.0), (mark, col, 1.0)]
    out["ready"] = [(fill, MINT, 1.0)]
    cut, mark, col = with_badge(fill, "alert")
    out["ready_alert"] = [(cut, MINT, 1.0), (mark, col, 1.0)]
    cut, mark, col = with_badge(fill, "low")
    out["ready_low"] = [(cut, MINT, 1.0), (mark, col, 1.0)]
    out["standby"] = [(fill, MINT, 0.45)]
    cut, mark, col = with_badge(fill, "error")
    out["error"] = [(cut, GREY, 0.8), (mark, col, 1.0)]
    return out


def write_device(name, masks):
    for suffix, (fill, silhouette) in masks.items():
        h, w = fill.shape[0] // SS, fill.shape[1] // SS
        for state, layers in states(fill, silhouette, w, h).items():
            write_png(os.path.join(OUT, "%s_%s%s.png" % (name, state, suffix)), compose(w, h, layers))


def main():
    argv = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []
    if not argv:
        sys.exit("usage: blender -b --factory-startup -P make_icons.py -- <webxr profiles folder>")
    webxr = os.path.abspath(argv[0])
    os.makedirs(OUT, exist_ok=True)
    for f in os.listdir(OUT):   # drop icons of earlier sets
        if f.endswith(".png"):
            os.remove(os.path.join(OUT, f))
    controllers = {}
    for name, (profile, view, *marks) in CONTROLLERS.items():
        masks = {}
        for suffix, size, gap in (("", 32, 1.0), ("_2x", 64, 1.5)):
            masks[suffix] = controller_mask(cast_controller(os.path.join(webxr, profile, "right.glb"), view, size, size,
                                                            marks[0] if marks else ()), gap)
        controllers[name] = masks
        print("controller", name)
    for set_name, (hmd, ctl) in SETS.items():
        write_device(set_name + "_headset", {"": headset_mask(hmd, 50, 32, 1.0), "_2x": headset_mask(hmd, 100, 64, 1.5)})
        write_device(set_name + "_right_controller", controllers[ctl])
        write_device(set_name + "_left_controller", {k: (f[:, ::-1], m[:, ::-1]) for k, (f, m) in controllers[ctl].items()})
    print("icons written to", os.path.normpath(OUT))


if __name__ == "__main__":
    main()
