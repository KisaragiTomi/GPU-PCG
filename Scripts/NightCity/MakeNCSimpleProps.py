# -*- coding: utf-8 -*-
"""Simplified versions of the props Night City hangs on its buildings and puts in its streets (air conditioners and
their brackets, signs, billboards, vents, pipes, antennas, lanterns, umbrellas, carts and market stalls, vending
machines, benches, trash, planters), and placeholders for the ground props' district types that had none (oil drums,
a burning barrel, crates, a pallet, manholes, a grate, an open gutter, a sewer pipe and sludge for slums; a Jersey
barrier, a cone, a fence panel, scaffolding, rebar, sand, a portable toilet and a generator for building sites; a grill,
a plastic chair, bottle crates and a sign stand for snack streets; a bonsai, a round planter and a cafe chair for rich
ones), made of boxes, cylinders and cones in the plugin, with no textures: every part's colour is in its vertex
colours, which one material reads (CSCityAttachmentProfile.h).

  /PCGPlugins/CSRoadNet/Props/M_NCProp_VertexColor   the material: base colour = vertex RGB (decoded from sRGB), the
                                                     vertex alpha says what the surface is: 0 matte, 0.5 metal,
                                                     1 glowing (neon, screens, lamps)
  /PCGPlugins/CSRoadNet/Props/SM_NCProp_*            63 props (37 and 26 placeholders), Nanite on, one material slot each
  /PCGPlugins/CSRoadNet/Props/L_NCProps              the 37: the wall props on a wall, the rest in two rows (the
                                                     placeholders stand in MakeNCGroundProps.py's L_NCGroundProps)

The sizes are those of the Night City meshes each stands for (placements over the whole city, Scripts/NightCity/
nc_props.py), a placeholder's those of a real one where Night City has none (its row says "none"); nothing of Night
City's meshes is copied.

Axes: a prop for a wall has its back on Y = 0 (the wall's face) and stands out along +Y, centred on X, its bottom at
Z = 0 (an air conditioner's bottom is the top of its bracket's arms, so the two share one transform; a lantern hangs
from Z = 0). A prop for the ground or a roof stands centred on its origin, its bottom at Z = 0, its front +Y.

  UnrealEditor-Cmd.exe <project> -ExecutePythonScript=<this file> -unattended -nosplash -RenderOffscreen

Makes what does not exist and leaves the rest as it is (building a loaded mesh again in place trips a render resource
check). NCPROPS_REBUILD=1 in the environment deletes the level, the props and the material first and makes them again.
"""
import math
import os

import unreal

FOLDER = "/PCGPlugins/CSRoadNet/Props"
MATERIAL = "M_NCProp_VertexColor"
LEVEL = FOLDER + "/L_NCProps"
TEMPLATE = "/Engine/Maps/Templates/Template_Default"
REBUILD = os.environ.get("NCPROPS_REBUILD") == "1"

ASSETS = unreal.EditorAssetLibrary
TOOLS = unreal.AssetToolsHelpers.get_asset_tools()
EDIT = unreal.MaterialEditingLibrary
ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
LEVELS = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)

# Vertex colours: linear RGB (the build stores them sRGB, the material decodes them) and what the surface is.
MATTE, METAL, GLOW = 0.0, 0.5, 1.0
C = {
    "ac": (0.55, 0.54, 0.50, MATTE),          # air conditioner casing
    "ac_dark": (0.025, 0.025, 0.03, MATTE),   # fan cavities, louvres
    "fan": (0.18, 0.18, 0.19, METAL),
    "grille": (0.08, 0.08, 0.09, METAL),
    "rust": (0.10, 0.055, 0.035, METAL),      # brackets
    "steel": (0.42, 0.42, 0.44, METAL),
    "dsteel": (0.05, 0.05, 0.055, METAL),
    "copper": (0.50, 0.20, 0.08, METAL),
    "black": (0.02, 0.02, 0.022, MATTE),
    "rubber": (0.012, 0.012, 0.012, MATTE),
    "white": (0.68, 0.68, 0.66, MATTE),
    "concrete": (0.28, 0.27, 0.25, MATTE),
    "wood": (0.28, 0.14, 0.06, MATTE),
    "red": (0.50, 0.03, 0.025, MATTE),
    "cream": (0.72, 0.68, 0.58, MATTE),
    "teal": (0.02, 0.22, 0.22, MATTE),
    "yellow": (0.70, 0.45, 0.02, MATTE),
    "green_paint": (0.04, 0.16, 0.06, MATTE),
    "blue_paint": (0.02, 0.07, 0.30, MATTE),
    "cardboard": (0.36, 0.23, 0.11, MATTE),
    "cardboard_dark": (0.20, 0.12, 0.05, MATTE),
    "bag": (0.010, 0.010, 0.012, MATTE),
    "leaf": (0.035, 0.14, 0.025, MATTE),
    "soil": (0.05, 0.035, 0.025, MATTE),
    "cloth_red": (0.55, 0.05, 0.03, MATTE),
    "cloth_yellow": (0.75, 0.55, 0.05, MATTE),
    "neon_pink": (1.0, 0.04, 0.42, GLOW),
    "neon_cyan": (0.02, 0.72, 1.0, GLOW),
    "neon_yellow": (1.0, 0.62, 0.02, GLOW),
    "neon_green": (0.12, 1.0, 0.22, GLOW),
    "neon_red": (1.0, 0.06, 0.04, GLOW),
    "screen": (0.05, 0.30, 1.0, GLOW),
    "lamp_warm": (1.0, 0.52, 0.18, GLOW),
    "lamp_white": (0.92, 0.92, 1.0, GLOW),
    "lantern": (1.0, 0.22, 0.05, GLOW),
    # The ground props' placeholders.
    "orange": (0.80, 0.15, 0.01, MATTE),      # traffic cones
    "sand": (0.40, 0.28, 0.14, MATTE),
    "hole": (0.003, 0.003, 0.003, MATTE),     # the dark of an open shaft or a drain
    "sludge": (0.035, 0.030, 0.012, MATTE),
    "sludge_wet": (0.010, 0.013, 0.007, MATTE),
    "ember": (1.0, 0.18, 0.02, GLOW),         # charcoal, a fire in a drum
    "wood_light": (0.42, 0.27, 0.13, MATTE),  # pallets, crates, scaffold boards
}


def log(text):
    unreal.log("NCPROPS " + text)


def fail(text):
    unreal.log_error("NCPROPS " + text)


# ---------------------------------------------------------------------------
# The material
# ---------------------------------------------------------------------------

# The glowing parts' hue turned about the grey axis by a random amount per instance (and per actor, from where it
# stands), up to Variation of a full turn.
HUE_CODE = """float a = frac(Random + dot(Position, float3(0.0137, 0.0071, 0.0029))) * Variation * 6.2831853;
float c = cos(a);
float s = sin(a);
float3 k = float3(0.57735027, 0.57735027, 0.57735027);
return Color * c + cross(k, Color) * s + k * dot(k, Color) * (1.0 - c);"""


def make_material():
    path = FOLDER + "/" + MATERIAL
    if ASSETS.does_asset_exist(path):
        return ASSETS.load_asset(path)
    made = TOOLS.create_asset(MATERIAL, FOLDER, unreal.Material, unreal.MaterialFactoryNew())
    if not made:
        fail("could not make " + path)
        return None

    def node(cls, x, y, **props):
        expression = EDIT.create_material_expression(made, cls, x, y)
        for key, value in props.items():
            expression.set_editor_property(key, value)
        return expression

    def wire(a, a_out, b, b_in):
        if not EDIT.connect_material_expressions(a, a_out, b, b_in):
            fail("could not wire {}.{} to {}.{}".format(a.get_name(), a_out, b.get_name(), b_in))

    vc = node(unreal.MaterialExpressionVertexColor, -1500, 0)
    # The build stores vertex colours sRGB (StaticMeshBuilder: ToFColor(true)) and the shader reads them raw.
    colour = node(unreal.MaterialExpressionPower, -1250, -250, const_exponent=2.2)
    wire(vc, "", colour, "Base")
    # Glowing: alpha over 0.75; metal: alpha over 0.25 and not glowing.
    glow_sub = node(unreal.MaterialExpressionSubtract, -1250, 150, const_b=0.75)
    wire(vc, "A", glow_sub, "A")
    glow_mul = node(unreal.MaterialExpressionMultiply, -1100, 150, const_b=8.0)
    wire(glow_sub, "", glow_mul, "A")
    glow = node(unreal.MaterialExpressionSaturate, -950, 150)
    wire(glow_mul, "", glow, "")
    metal_sub = node(unreal.MaterialExpressionSubtract, -1250, 300, const_b=0.25)
    wire(vc, "A", metal_sub, "A")
    metal_mul = node(unreal.MaterialExpressionMultiply, -1100, 300, const_b=8.0)
    wire(metal_sub, "", metal_mul, "A")
    metal_sat = node(unreal.MaterialExpressionSaturate, -950, 300)
    wire(metal_mul, "", metal_sat, "")
    metal = node(unreal.MaterialExpressionSubtract, -800, 300)
    wire(metal_sat, "", metal, "A")
    wire(glow, "", metal, "B")
    rough_matte = node(unreal.MaterialExpressionScalarParameter, -800, 450, parameter_name="Roughness", default_value=0.7)
    rough_metal = node(unreal.MaterialExpressionScalarParameter, -800, 550, parameter_name="MetalRoughness", default_value=0.35)
    rough = node(unreal.MaterialExpressionLinearInterpolate, -550, 450)
    wire(rough_matte, "", rough, "A")
    wire(rough_metal, "", rough, "B")
    wire(metal, "", rough, "Alpha")
    # The glow: hue turned per instance, times the glowing mask and the strength.
    random = node(unreal.MaterialExpressionPerInstanceRandom, -1250, -500)
    position = node(unreal.MaterialExpressionObjectPositionWS, -1250, -400)
    # Off by default: the vertex colours are what tell the parts apart. Raise it in an instance for varied neon.
    variation = node(unreal.MaterialExpressionScalarParameter, -1250, -650, parameter_name="GlowHueVariation", default_value=0.0)
    hue = node(unreal.MaterialExpressionCustom, -950, -450, code=HUE_CODE, output_type=unreal.CustomMaterialOutputType.CMOT_FLOAT3, description="HueTurn")
    inputs = []
    for name in ("Color", "Random", "Position", "Variation"):
        custom_input = unreal.CustomInput()
        custom_input.set_editor_property("input_name", name)
        inputs.append(custom_input)
    hue.set_editor_property("inputs", inputs)
    wire(colour, "", hue, "Color")
    wire(random, "", hue, "Random")
    wire(position, "", hue, "Position")
    wire(variation, "", hue, "Variation")
    masked = node(unreal.MaterialExpressionMultiply, -650, -350)
    wire(hue, "", masked, "A")
    wire(glow, "", masked, "B")
    strength = node(unreal.MaterialExpressionScalarParameter, -650, -200, parameter_name="GlowStrength", default_value=8.0)
    emissive = node(unreal.MaterialExpressionMultiply, -450, -300)
    wire(masked, "", emissive, "A")
    wire(strength, "", emissive, "B")
    EDIT.connect_material_property(colour, "", unreal.MaterialProperty.MP_BASE_COLOR)
    EDIT.connect_material_property(metal, "", unreal.MaterialProperty.MP_METALLIC)
    EDIT.connect_material_property(rough, "", unreal.MaterialProperty.MP_ROUGHNESS)
    EDIT.connect_material_property(emissive, "", unreal.MaterialProperty.MP_EMISSIVE_COLOR)
    # Drawn as GPU instances (the city's components) and by Nanite.
    made.set_editor_property("used_with_instanced_static_meshes", True)
    made.set_editor_property("used_with_nanite", True)
    EDIT.recompile_material(made)
    ASSETS.save_loaded_asset(made, False)
    log("made " + path)
    return made


# ---------------------------------------------------------------------------
# Geometry: faces of their own vertices (flat shading), each with its outward normal and colour
# ---------------------------------------------------------------------------

def add(a, b):
    return (a[0] + b[0], a[1] + b[1], a[2] + b[2])


def sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def mul(a, s):
    return (a[0] * s, a[1] * s, a[2] * s)


def dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])


def length(a):
    return math.sqrt(dot(a, a))


def unit(a):
    n = length(a)
    return mul(a, 1.0 / n) if n > 1e-9 else a


def perp(d):
    """Two unit vectors at right angles to the unit vector d and to each other."""
    other = (0.0, 0.0, 1.0) if abs(d[2]) < 0.9 else (1.0, 0.0, 0.0)
    u = unit(cross(d, other))
    return u, cross(d, u)


class Prop:
    def __init__(self):
        self.faces = []

    def face(self, points, normal, colour):
        self.faces.append(([tuple(float(c) for c in p) for p in points], normal, C[colour] if isinstance(colour, str) else colour))

    def box(self, lo, hi, colour):
        x0, y0, z0 = lo
        x1, y1, z1 = hi
        if x1 - x0 <= 0.01 or y1 - y0 <= 0.01 or z1 - z0 <= 0.01:
            return
        self.face([(x1, y0, z0), (x1, y1, z0), (x1, y1, z1), (x1, y0, z1)], (1, 0, 0), colour)
        self.face([(x0, y0, z0), (x0, y1, z0), (x0, y1, z1), (x0, y0, z1)], (-1, 0, 0), colour)
        self.face([(x0, y1, z0), (x1, y1, z0), (x1, y1, z1), (x0, y1, z1)], (0, 1, 0), colour)
        self.face([(x0, y0, z0), (x1, y0, z0), (x1, y0, z1), (x0, y0, z1)], (0, -1, 0), colour)
        self.face([(x0, y0, z1), (x1, y0, z1), (x1, y1, z1), (x0, y1, z1)], (0, 0, 1), colour)
        self.face([(x0, y0, z0), (x1, y0, z0), (x1, y1, z0), (x0, y1, z0)], (0, 0, -1), colour)

    def obox(self, centre, axes, half, colour):
        """A box turned: its axes (three unit vectors at right angles) and half sizes along them."""
        for i in range(3):
            n, hn = axes[i], half[i]
            u, hu = axes[(i + 1) % 3], half[(i + 1) % 3]
            v, hv = axes[(i + 2) % 3], half[(i + 2) % 3]
            for s in (1.0, -1.0):
                middle = add(centre, mul(n, s * hn))
                points = [add(add(middle, mul(u, a * hu)), mul(v, b * hv)) for a, b in ((-1, -1), (1, -1), (1, 1), (-1, 1))]
                self.face(points, mul(n, s), colour)

    def rod(self, a, b, half, colour):
        """A square bar from a to b."""
        d = unit(sub(b, a))
        u, v = perp(d)
        self.obox(mul(add(a, b), 0.5), (d, u, v), (length(sub(b, a)) * 0.5, half, half), colour)

    def lathe(self, origin, d, rings, sides, colours, cap0=None, cap1=None, phase=0.0, ellipse=(1.0, 1.0)):
        """A turned solid along the unit axis d from origin: rings (t, r) at distance t along it (t growing), radius r
        (0: a point); the sides between the rings, coloured from colours (one, or a list going round), and caps at
        the ends in cap0 and cap1 (None: open)."""
        u, v = perp(d)

        def ring(t, r, a):
            return add(add(origin, mul(d, t)), add(mul(u, r * ellipse[0] * math.cos(a)), mul(v, r * ellipse[1] * math.sin(a))))

        angles = [phase + 2.0 * math.pi * i / sides for i in range(sides + 1)]
        palette = colours if isinstance(colours, list) else [colours]
        for k in range(len(rings) - 1):
            (t0, r0), (t1, r1) = rings[k], rings[k + 1]
            for i in range(sides):
                a0, a1 = angles[i], angles[i + 1]
                am = 0.5 * (a0 + a1)
                radial = add(mul(u, math.cos(am)), mul(v, math.sin(am)))
                normal = unit(add(mul(radial, max(t1 - t0, 1e-3)), mul(d, r0 - r1)))
                points = [ring(t0, r0, a0), ring(t0, r0, a1)] if r0 > 1e-6 else [ring(t0, 0.0, 0.0)]
                points += [ring(t1, r1, a1), ring(t1, r1, a0)] if r1 > 1e-6 else [ring(t1, 0.0, 0.0)]
                if len(points) >= 3:
                    self.face(points, normal, palette[i % len(palette)])
        if cap0 and rings[0][1] > 1e-6:
            self.face([ring(rings[0][0], rings[0][1], a) for a in angles[:-1]], mul(d, -1.0), cap0)
        if cap1 and rings[-1][1] > 1e-6:
            self.face([ring(rings[-1][0], rings[-1][1], a) for a in angles[:-1]], d, cap1)

    def cyl(self, a, b, r, sides, colour, caps=True):
        self.lathe(a, unit(sub(b, a)), [(0.0, r), (length(sub(b, a)), r)], sides, colour, colour if caps else None, colour if caps else None)

    def tube(self, origin, d, depth, r_out, r_in, sides, colour):
        """A ring: a pipe of the two radii, depth long along d."""
        u, v = perp(d)

        def at(t, r, a):
            return add(add(origin, mul(d, t)), add(mul(u, r * math.cos(a)), mul(v, r * math.sin(a))))

        for i in range(sides):
            a0, a1 = 2.0 * math.pi * i / sides, 2.0 * math.pi * (i + 1) / sides
            am = 0.5 * (a0 + a1)
            radial = add(mul(u, math.cos(am)), mul(v, math.sin(am)))
            self.face([at(0, r_out, a0), at(0, r_out, a1), at(depth, r_out, a1), at(depth, r_out, a0)], radial, colour)
            self.face([at(0, r_in, a0), at(0, r_in, a1), at(depth, r_in, a1), at(depth, r_in, a0)], mul(radial, -1.0), colour)
            self.face([at(0, r_out, a0), at(0, r_out, a1), at(0, r_in, a1), at(0, r_in, a0)], mul(d, -1.0), colour)
            self.face([at(depth, r_out, a0), at(depth, r_out, a1), at(depth, r_in, a1), at(depth, r_in, a0)], d, colour)

    def both_sides_x(self, x, y0, z0, y1, z1, depth, colour):
        """A plate depth thick on both faces of a slab whose faces are at -x and +x."""
        self.box((x, y0, z0), (x + depth, y1, z1), colour)
        self.box((-x - depth, y0, z0), (-x, y1, z1), colour)


# ---------------------------------------------------------------------------
# Props
# ---------------------------------------------------------------------------

def fan_front(p, cx, cz, y_face, r):
    """A condenser fan in a casing's face at Y = y_face (out +Y), centred at (cx, cz)."""
    d = (0.0, 1.0, 0.0)
    p.lathe((cx, y_face - 1.0, cz), d, [(0.0, r - 1.0), (1.6, r - 1.0)], 16, "ac_dark", None, "ac_dark")
    p.tube((cx, y_face, cz), d, 3.0, r + 3.0, r, 16, "grille")
    for k in range(3):
        a = math.radians(30.0 + 120.0 * k)
        ax = (math.cos(a), 0.0, math.sin(a))
        az = (-math.sin(a), 0.0, math.cos(a))
        p.obox((cx + ax[0] * r * 0.45, y_face + 1.2, cz + ax[2] * r * 0.45), (ax, d, az), (r * 0.42, 0.6, r * 0.14), "fan")
    p.lathe((cx, y_face, cz), d, [(0.0, r * 0.18), (2.4, r * 0.18)], 10, "fan", None, "fan")
    for f in (-0.5, 0.0, 0.5):
        p.box((cx - r, y_face + 2.4, cz + f * r - 1.0), (cx + r, y_face + 3.4, cz + f * r + 1.0), "grille")


def fan_top(p, cx, cy, z_face, r):
    """A fan in a casing's top at Z = z_face, blowing up."""
    d = (0.0, 0.0, 1.0)
    p.lathe((cx, cy, z_face - 1.0), d, [(0.0, r - 1.0), (1.6, r - 1.0)], 16, "ac_dark", None, "ac_dark")
    p.tube((cx, cy, z_face), d, 4.0, r + 3.0, r, 16, "grille")
    for k in range(3):
        a = math.radians(120.0 * k)
        ax = (math.cos(a), math.sin(a), 0.0)
        ay = (-math.sin(a), math.cos(a), 0.0)
        p.obox((cx + ax[0] * r * 0.45, cy + ax[1] * r * 0.45, z_face + 1.2), (ax, ay, d), (r * 0.42, r * 0.14, 0.6), "fan")
    for f in (-0.5, 0.0, 0.5):
        p.box((cx - r, cy + f * r - 1.0, z_face + 3.0), (cx + r, cy + f * r + 1.0, z_face + 4.0), "grille")


def ac_casing(p, w, d, h):
    """An outdoor unit's casing from 2 cm off the wall to d, louvres on its sides, a plate on top, its pipes into the wall."""
    p.box((-w / 2, 2, 0), (w / 2, d, h), "ac")
    for x, s in ((-w / 2, -1.0), (w / 2, 1.0)):
        for k in range(int((h - 20) / 11)):
            z = 12 + k * 11
            p.box((min(x, x + s * 1.5), 12, z), (max(x, x + s * 1.5), d - 10, z + 3), "ac_dark")
    p.box((-w / 2 + 6, 8, h), (w / 2 - 6, d - 8, h + 1.0), "ac_dark")
    p.box((-w / 2 + 4, d, 8), (-w / 2 + 24, d + 0.6, 14), "white")
    # Two refrigerant pipes from the casing's side into the wall.
    for z in (16, 24):
        p.cyl((w / 2 + 3, 30, z), (w / 2 + 3, 0, z), 1.6, 8, "copper")
        p.cyl((w / 2, 30, z), (w / 2 + 4.6, 30, z), 1.6, 8, "copper")


def ac_d():
    # airconditioner_exterior_d: 83 wide, 86 out, 93 tall (13,384 placements).
    p = Prop()
    ac_casing(p, 83.0, 86.0, 93.0)
    fan_front(p, 0.0, 50.0, 86.0, 31.0)
    return p


def ac_e():
    # airconditioner_exterior_e: 150 wide, 91 out, 96 tall, two fans (5,844).
    p = Prop()
    ac_casing(p, 150.0, 90.0, 96.0)
    for x in (-37.0, 37.0):
        fan_front(p, x, 50.0, 90.0, 31.0)
    return p


def ac_a():
    # airconditioner_exterior_a: 142 wide, 64 out, 69 tall, one fan and a grille (9,648).
    p = Prop()
    ac_casing(p, 142.0, 64.0, 69.0)
    fan_front(p, -30.0, 35.0, 64.0, 27.0)
    for x in range(15, 66, 5):
        p.box((x, 64, 8), (x + 2, 65.2, 62), "ac_dark")
    return p


def ac_bracket(span, reach, drop):
    """Two angle-iron frames span apart: arms reach out along +Y with their tops at Z = 0, braces down to drop below."""
    p = Prop()
    for x in (-span / 2, span / 2):
        p.box((x - 2.5, 0, -5), (x + 2.5, reach, 0), "rust")
        p.box((x - 2.5, 0, -drop - 6), (x + 2.5, 2, 20), "rust")
        p.rod((x, 2, -drop), (x, reach - 8, -5), 2.0, "rust")
        for z in (-drop + 4, 10):
            p.box((x - 3.5, 2, z), (x + 3.5, 3, z + 3), "dsteel")
    p.box((-span / 2, reach - 6, -5), (span / 2, reach - 2, -1), "rust")
    return p


def ac_unit_w300():
    # airconditioner_exterior_01_b_medium: 303 long, 61 deep, 100 tall (611); fans on top, louvres in front.
    p = Prop()
    p.box((-151, 0, 6), (151, 61, 100), "ac")
    for x in (-140, 136):
        p.box((x, 5, 0), (x + 4, 56, 6), "dsteel")
    for x in (-100.0, 0.0, 100.0):
        fan_top(p, x, 30.5, 100.0, 24.0)
    for z in range(12, 90, 8):
        p.box((-145, 61, z), (145, 62, z + 2), "ac_dark")
    p.box((120, 61, 70), (145, 62.5, 92), "white")
    return p


def sign_neon_arm():
    # neon_kiroshi_arm: a sign on an arm, 81 out, 32 thick, 55 tall (2,068).
    p = Prop()
    p.box((-6, 0, 50), (6, 2, 74), "dsteel")
    p.box((-2, 2, 60), (2, 82, 64), "dsteel")
    p.box((-1, 18, 50), (1, 20, 60), "dsteel")
    p.box((-1, 66, 50), (1, 68, 60), "dsteel")
    p.box((-6, 10, 0), (6, 78, 50), "black")
    p.both_sides_x(6.0, 14, 5, 74, 45, 0.6, "neon_pink")
    for z in (14, 24, 34):
        p.both_sides_x(6.6, 20, z, 68, z + 2.5, 0.6, "black")
    return p


def sign_blade():
    # A vertical sign standing out from a wall, 300 tall: a dark blade with a neon outline and four characters.
    p = Prop()
    p.box((-3, 0, 270), (3, 22, 278), "dsteel")
    p.box((-3, 0, 20), (3, 22, 28), "dsteel")
    p.box((-12, 22, 0), (12, 112, 300), "black")
    for y0, z0, y1, z1 in ((26, 290, 108, 294), (26, 6, 108, 10), (104, 6, 108, 294), (26, 6, 30, 294)):
        p.both_sides_x(12.0, y0, z0, y1, z1, 0.8, "neon_cyan")
    for k, (z0, z1) in enumerate(((232, 276), (176, 220), (120, 164), (64, 108))):
        p.both_sides_x(12.0, 40, z0, 92, z1, 0.8, "neon_yellow" if k % 2 == 0 else "neon_pink")
    p.box((-4, 112, 10), (4, 113, 290), "neon_pink")
    return p


def sign_board():
    # A shop's fascia sign, 300 wide, 80 tall: a light box with dark letters.
    p = Prop()
    p.box((-150, 0, 0), (150, 20, 80), "black")
    p.box((-146, 20, 4), (146, 21.5, 76), "lamp_white")
    for x0, x1 in ((-120, -90), (-80, -44), (-34, -8), (2, 38), (48, 78), (88, 122)):
        p.box((x0, 21.5, 22), (x1, 24, 58), "black")
    for lo, hi in (((-150, 20, 76), (150, 23, 80)), ((-150, 20, 0), (150, 23, 4)), ((-150, 20, 4), (-146, 23, 76)), ((146, 20, 4), (150, 23, 76))):
        p.box(lo, hi, "dsteel")
    return p


def sign_banner():
    # A cloth banner hanging from an arm, 300 tall, with four characters.
    p = Prop()
    p.box((-4, 0, 290), (4, 2, 310), "dsteel")
    p.box((-1.5, 2, 300), (1.5, 72, 303), "dsteel")
    p.box((-0.8, 10, 24), (0.8, 66, 300), "cloth_red")
    p.box((-1.5, 8, 20), (1.5, 68, 24), "dsteel")
    for z0, z1 in ((240, 280), (180, 220), (120, 160), (60, 100)):
        p.both_sides_x(0.8, 22, z0, 54, z1, 0.4, "cloth_yellow")
    return p


def billboard():
    # billboard_frame_k and its screen: 642 wide, 209 tall (2,366 and 1,790), three lamps over it.
    p = Prop()
    p.box((-321, 0, 0), (321, 16, 209), "dsteel")
    for lo, hi in (((-321, 16, 201), (321, 24, 209)), ((-321, 16, 0), (321, 24, 8)), ((-321, 16, 8), (-313, 24, 201)), ((313, 16, 8), (321, 24, 201))):
        p.box(lo, hi, "dsteel")
    p.box((-313, 16, 8), (313, 20, 201), "screen")
    for x in (-220.0, 0.0, 220.0):
        p.box((x - 2, 16, 209), (x + 2, 60, 213), "dsteel")
        p.box((x - 12, 55, 200), (x + 12, 65, 212), "lamp_white")
    return p


def vent_duct():
    # ventilation_shaft_01_n: a 48 x 48 duct, a 100 cm length of it with its flanges (15,108).
    p = Prop()
    p.box((-24, 4, 0), (24, 52, 100), "steel")
    p.box((-26, 2, 0), (26, 54, 4), "dsteel")
    p.box((-26, 2, 96), (26, 54, 100), "dsteel")
    for x0 in (-26.0, 22.0):
        p.box((x0, 0, 45), (x0 + 4, 4, 55), "dsteel")
    return p


def vent_hood():
    # An exhaust hood on a wall, 88 wide (ventilation_shaft_01_f is 136 x 88 x 88).
    p = Prop()
    p.box((-44, 0, 0), (44, 56, 46), "steel")
    p.box((-47, 0, 46), (47, 60, 52), "dsteel")
    for z in (6, 14, 22, 30, 38):
        p.box((-40, 56, z), (40, 58, z + 3), "dsteel")
    return p


def pipe_drain():
    # A drain pipe, a storey's length (400) with two clamps.
    p = Prop()
    p.cyl((0, 12, 0), (0, 12, 400), 6.5, 10, "steel")
    for z in (60.0, 320.0):
        p.tube((0, 12, z), (0.0, 0.0, 1.0), 4.0, 8.5, 6.5, 10, "dsteel")
        p.box((-1.5, 0, z), (1.5, 5, z + 4), "dsteel")
    return p


def pipe_bundle():
    # Three pipes side by side (pipes_smallest_01 and cable_bundle_pipe_01 are 15-20 thick), a storey's length.
    p = Prop()
    for x, y, r, colour in ((-14.0, 9.0, 4.0, "copper"), (-2.0, 11.0, 6.0, "dsteel"), (14.0, 13.0, 8.0, "steel")):
        p.cyl((x, y, 0), (x, y, 400), r, 10, colour)
    for z in (80.0, 320.0):
        p.box((-22, 20, z), (25, 23, z + 5), "dsteel")
        p.box((-22, 0, z), (-19, 20, z + 5), "dsteel")
        p.box((22, 0, z), (25, 20, z + 5), "dsteel")
    return p


def antenna_dish():
    # antenna_ah_disc: a dish 160 across on a wall arm, tipped 20 degrees up (972 + 1,255).
    p = Prop()
    p.box((-14, 0, 0), (14, 3, 32), "dsteel")
    p.box((-3, 3, 13), (3, 46, 19), "dsteel")
    a = math.radians(20.0)
    d = (0.0, math.cos(a), math.sin(a))
    base = (0.0, 50.0, 16.0)
    p.lathe(base, d, [(0.0, 18.0), (14.0, 52.0), (22.0, 80.0)], 16, "white", "white", "white")
    face = add(base, mul(d, 22.0))
    u, v = perp(d)
    p.obox(add(face, mul(d, 27.5)), (d, u, v), (27.5, 1.5, 1.5), "dsteel")
    p.obox(add(face, mul(d, 57.0)), (d, u, v), (5.0, 4.0, 4.0), "black")
    return p


def antenna_mast():
    # A roof mast 300 tall with three cross bars and a red light.
    p = Prop()
    p.box((-25, -25, 0), (25, 25, 4), "dsteel")
    p.cyl((0, 0, 4), (0, 0, 300), 3.0, 8, "steel")
    for z, half in ((210, 60), (245, 45), (280, 30)):
        p.box((-half, -1.5, z), (half, 1.5, z + 3), "steel")
        for x in (-half, half):
            p.box((x - 1, -1, z - 15), (x + 1, 1, z + 18), "steel")
    p.box((-3, -3, 300), (3, 3, 306), "neon_red")
    return p


def lantern():
    # japanese_lantern_a: 56 across, 92 below its hook at Z = 0 (442).
    p = Prop()
    down = (0.0, 0.0, -1.0)
    p.cyl((0, 0, 0), (0, 0, -12), 0.8, 6, "black")
    p.lathe((0, 0, -12), down, [(0.0, 14.0), (6.0, 14.0)], 12, "black", "black", "black")
    p.lathe((0, 0, -18), down, [(0.0, 14.0), (3.0, 20.0), (12.0, 26.0), (30.0, 28.0), (48.0, 26.0), (60.0, 20.0), (66.0, 14.0)], 12, "lantern", "lantern", "lantern")
    p.lathe((0, 0, -84), down, [(0.0, 14.0), (5.0, 14.0)], 12, "black", "black", "black")
    p.box((-2, -2, -98), (2, 2, -89), "cloth_red")
    return p


def canopy(p, radius, z_rim, z_apex, thick, sides, colours, under, phase=0.0, valance=0.0):
    """An umbrella's canopy: a pyramid of sides facets from the rim at z_rim up to the apex, thick deep, its facets
    coloured round from colours, its underside under; a valance hanging valance deep from each edge."""
    angles = [phase + 2.0 * math.pi * i / sides for i in range(sides)]

    def rim(a, z):
        return (radius * math.cos(a), radius * math.sin(a), z)

    for i in range(sides):
        a0, a1 = angles[i], angles[(i + 1) % sides]
        am = phase + 2.0 * math.pi * (i + 0.5) / sides
        colour = colours[i % len(colours)]
        out = (math.cos(am), math.sin(am), 0.0)
        p.face([rim(a0, z_rim), rim(a1, z_rim), (0.0, 0.0, z_apex)], (0.0, 0.0, 1.0), colour)
        p.face([rim(a0, z_rim - thick), rim(a1, z_rim - thick), (0.0, 0.0, z_apex - thick)], (0.0, 0.0, -1.0), under)
        p.face([rim(a0, z_rim), rim(a1, z_rim), rim(a1, z_rim - thick), rim(a0, z_rim - thick)], out, colour)
        if valance > 0.0:
            flap = [rim(a0, z_rim - thick), rim(a1, z_rim - thick), rim(a1, z_rim - thick - valance), rim(a0, z_rim - thick - valance)]
            p.face(flap, out, colour)
            p.face(flap, mul(out, -1.0), under)


def umbrella(radius, z_rim, z_apex, base_r, colours, sides=8, pole_r=2.5, phase=0.0, valance=12.0):
    p = Prop()
    p.lathe((0, 0, 0), (0.0, 0.0, 1.0), [(0.0, base_r), (8.0, base_r), (12.0, base_r * 0.4)], 16, "concrete", "concrete", "concrete")
    p.cyl((0, 0, 12), (0, 0, z_apex), pole_r, 8, "steel")
    canopy(p, radius, z_rim, z_apex, 3.0, sides, colours, "cream", phase, valance)
    p.cyl((0, 0, z_apex), (0, 0, z_apex + 8), 2.5, 8, "steel")
    for i in range(sides):
        a = phase + 2.0 * math.pi * i / sides
        p.rod((0.0, 0.0, z_rim - 40.0), (radius * 0.93 * math.cos(a), radius * 0.93 * math.sin(a), z_rim - 4.0), 0.8, "steel")
    return p


def umbrella_square():
    # kiosk_umbrella_a: a square market canopy, 460 across (131 placements); on a pole with crossed feet.
    p = Prop()
    p.box((-60, -6, 0), (60, 6, 8), "dsteel")
    p.box((-6, -60, 0), (6, 60, 8), "dsteel")
    p.box((-10, -10, 0), (10, 10, 22), "dsteel")
    p.cyl((0, 0, 22), (0, 0, 320), 4.0, 8, "steel")
    canopy(p, 230.0 * math.sqrt(2.0), 270.0, 320.0, 4.0, 4, ["red", "cream"], "cream", math.pi / 4.0, 18.0)
    for i in range(4):
        a = math.pi / 4.0 + math.pi * 0.5 * i
        r = 230.0 * math.sqrt(2.0) * 0.93
        p.rod((0.0, 0.0, 225.0), (r * math.cos(a), r * math.sin(a), 266.0), 1.2, "steel")
    return p


def cart_food():
    # A food cart on two wheels (Night City's small stands, poor_market_stand_small_a, are 214 x 102 x 181): a steel body,
    # a counter, a striped roof on four posts, a lamp and a sign; its handle at -X, its front +Y.
    p = Prop()
    p.box((-90, -40, 28), (90, 40, 95), "steel")
    p.box((-86, 40, 34), (86, 41.5, 90), "yellow")
    p.box((-70, 41.5, 45), (-10, 43, 80), "lamp_white")
    p.box((-100, -46, 95), (100, 56, 100), "white")
    for y0, y1 in ((-46.0, -40.0), (40.0, 46.0)):
        p.cyl((45, y0, 26), (45, y1, 26), 25.0, 14, "rubber")
        p.cyl((45, y0 - 0.5, 26), (45, y1 + 0.5, 26), 8.0, 10, "steel")
    p.box((-80, -36, 0), (-72, -30, 28), "dsteel")
    p.box((-80, 30, 0), (-72, 36, 28), "dsteel")
    p.box((-122, -32, 86), (-90, -28, 90), "dsteel")
    p.box((-122, 28, 86), (-90, 32, 90), "dsteel")
    p.box((-126, -32, 84), (-122, 32, 92), "black")
    for x in (-95.0, 95.0):
        for y in (-45.0, 50.0):
            p.box((x - 1.5, y - 1.5, 100), (x + 1.5, y + 1.5, 212), "dsteel")
    for k in range(5):
        x0 = -105.0 + 42.0 * k
        p.box((x0, -55, 212), (x0 + 42, 60, 217), "red" if k % 2 == 0 else "cream")
    for k in range(10):
        x0 = -105.0 + 21.0 * k
        p.box((x0, 59, 200), (x0 + 21, 60.5, 212), "red" if k % 2 == 0 else "cream")
    p.box((-70, 52, 217), (70, 56, 242), "black")
    p.box((-65, 56, 220), (65, 57.5, 239), "neon_yellow")
    p.cyl((0, 10, 212), (0, 10, 200), 0.6, 6, "black")
    p.box((-8, 2, 188), (8, 18, 200), "lamp_warm")
    p.cyl((40, 0, 100), (40, 0, 118), 13.0, 12, "steel")
    p.cyl((-30, 5, 100), (-30, 5, 112), 16.0, 12, "steel")
    return p


def stall_market():
    # market_stand_01: a counter 320 wide (543 placements), posts 320 tall (1,418 + 817), a roof 350 by 390 and its sign
    # 344 wide (744); shelves at the back, hanging lamps. Its front +Y.
    p = Prop()
    for x in (-170.0, 170.0):
        for y in (-180.0, 180.0):
            p.box((x - 6, y - 6, 0), (x + 6, y + 6, 320), "dsteel")
    p.box((-178, -192, 320), (178, 192, 328), "teal")
    p.box((-178, 186, 300), (178, 192, 320), "teal")
    p.box((-172, 178, 328), (172, 196, 365), "black")
    p.box((-165, 196, 332), (165, 197.5, 361), "neon_cyan")
    p.box((-160, 110, 0), (160, 180, 100), "wood")
    p.box((-165, 105, 100), (165, 186, 106), "steel")
    p.box((-160, 180, 10), (160, 181.5, 20), "dsteel")
    p.box((-160, -172, 0), (160, -168, 220), "wood")
    for x0 in (-160.0, 156.0):
        p.box((x0, -168, 0), (x0 + 4, -128, 220), "wood")
    for z in (60.0, 120.0, 180.0):
        p.box((-156, -168, z), (156, -128, z + 4), "wood")
    for x, colour in ((-130, "red"), (-80, "yellow"), (-30, "green_paint"), (20, "cardboard"), (70, "blue_paint"), (115, "red")):
        p.box((x, -160, 64), (x + 35, -136, 64 + 30), colour)
        p.box((x + 5, -160, 124), (x + 30, -136, 124 + 25), "cardboard")
    p.box((-140, 120, 106), (-100, 160, 130), "cardboard")
    p.box((-90, 125, 106), (-50, 165, 122), "red")
    p.cyl((20, 145, 106), (20, 145, 130), 14.0, 10, "yellow")
    p.box((60, 120, 106), (110, 160, 126), "green_paint")
    for x in (-100.0, 0.0, 100.0):
        p.cyl((x, 140, 320), (x, 140, 300), 0.6, 6, "black")
        p.lathe((x, 140, 300), (0.0, 0.0, -1.0), [(0.0, 3.0), (12.0, 14.0)], 10, "dsteel", None, "lamp_warm")
    return p


def stall_small():
    # poor_market_stand_small_d: a table 150 by 68 with crates on it, 112 tall (354).
    p = Prop()
    p.box((-75, -34, 74), (75, 34, 80), "wood")
    for x in (-70.0, 65.0):
        for y in (-29.0, 24.0):
            p.box((x, y, 0), (x + 5, y + 5, 74), "dsteel")
    p.box((-75, 32, 12), (75, 34, 74), "cloth_red")
    p.box((-65, -25, 80), (-25, 25, 105), "cardboard")
    p.box((-20, -28, 80), (25, 22, 100), "red")
    p.box((30, -24, 80), (68, 24, 112), "green_paint")
    p.box((-15, 30, 80), (15, 32, 96), "white")
    return p


def vending():
    # vending_machine_b: 179 wide, 117 deep, 232 tall (3,541): a lit window of shelves, buttons, a slot below.
    p = Prop()
    p.box((-90, -58, 10), (90, 58, 232), "red")
    p.box((-90, -58, 0), (90, 60, 10), "black")
    p.box((-82, 58, 95), (28, 59.5, 215), "lamp_white")
    for z in (120.0, 145.0, 170.0, 195.0):
        p.box((-82, 59.5, z), (28, 61, z + 3), "dsteel")
    p.box((36, 58, 100), (82, 59.5, 200), "black")
    for k in range(6):
        p.box((44, 59.5, 170 - 12 * k), (52, 61, 176 - 12 * k), "neon_green")
    p.box((60, 59.5, 140), (76, 61, 160), "screen")
    p.box((-75, 58, 25), (20, 61, 60), "black")
    p.box((-86, 58, 218), (86, 59.5, 228), "screen")
    return p


def vending_slim():
    # vending_machine_n: 70 wide, 52 deep, 266 tall (1,676).
    p = Prop()
    p.box((-35, -26, 0), (35, 26, 266), "blue_paint")
    p.box((-30, 26, 70), (30, 27.5, 250), "screen")
    for z in range(95, 246, 30):
        p.box((-30, 27.5, z), (30, 29, z + 2), "dsteel")
    p.box((-25, 26, 20), (25, 29, 50), "black")
    p.box((-36, -27, 266), (36, 27, 270), "dsteel")
    return p


def bench():
    # outdoor_bench_a: 200 long, 60 deep, 110 tall (2,673): wooden slats on two steel frames.
    p = Prop()
    for x in (-85.0, 85.0):
        p.box((x - 3, 14, 0), (x + 3, 20, 44), "dsteel")
        p.box((x - 3, -26, 0), (x + 3, -20, 108), "dsteel")
        p.box((x - 3, -26, 40), (x + 3, 20, 44), "dsteel")
    for k in range(4):
        y0 = -24.0 + 12.0 * k
        p.box((-100, y0, 44), (100, y0 + 10, 48), "wood")
    for k, z in enumerate((60.0, 76.0, 92.0)):
        y = -30.0 - 1.5 * k
        p.box((-100, y - 4, z), (100, y, z + 10), "wood")
    return p


def table():
    # poor_utility_table_a: a plastic table 81 by 85, 83 tall (948).
    p = Prop()
    p.box((-40, -42, 76), (40, 42, 81), "red")
    for x in (-36.0, 32.0):
        for y in (-38.0, 34.0):
            p.box((x, y, 0), (x + 4, y + 4, 76), "red")
    return p


def stool():
    # poor_utility_stool_b: a plastic stool 38 across, 46 tall (1,044).
    p = Prop()
    p.cyl((0, 0, 40), (0, 0, 45), 19.0, 14, "blue_paint")
    for x in (-13.0, 10.0):
        for y in (-13.0, 10.0):
            p.box((x, y, 0), (x + 3, y + 3, 40), "blue_paint")
    p.box((-13, -13, 14), (13, 13, 16), "blue_paint")
    return p


def bag(p, cx, cy, s, ellipse=(1.0, 0.8)):
    """A tied garbage bag, scaled s from garbage_bag_a (77 x 62 x 64)."""
    p.lathe((cx, cy, 0), (0.0, 0.0, 1.0), [(0.0, 28 * s), (8 * s, 36 * s), (30 * s, 38 * s), (48 * s, 26 * s), (56 * s, 8 * s), (58 * s, 0.0)], 10, "bag", "bag", None, 0.3, ellipse)
    p.box((cx - 4 * s, cy - 4 * s, 55 * s), (cx + 4 * s, cy + 4 * s, 64 * s), "bag")


def trash_bag():
    # garbage_bag_a (50,950 placements; bags and packaging are the city's most placed props).
    p = Prop()
    bag(p, 0.0, 0.0, 1.0)
    return p


def trash_bag_pile():
    # garbage_bag_k_pile: 106 by 103, 64 tall (34,008).
    p = Prop()
    bag(p, -22.0, -18.0, 1.0)
    bag(p, 25.0, -8.0, 0.8, (0.8, 1.0))
    bag(p, 0.0, 26.0, 0.75)
    return p


def cardboard_flat():
    # cardboard_trash_d: a flattened box 78 by 90 (54,291).
    p = Prop()
    p.box((-39, -45, 0), (39, 45, 1.5), "cardboard")
    p.box((-39, -1, 1.5), (39, 1, 1.8), "cardboard_dark")
    return p


def cardboard_box():
    p = Prop()
    p.box((-25, -20, 0), (25, 20, 35), "cardboard")
    p.box((-25, -4, 35), (25, 4, 35.5), "cream")
    return p


def dumpster():
    # dumpsters_regular_a: 243 long, 158 deep (4,351), its lids (4,029); on four wheels.
    p = Prop()
    p.box((-118, -72, 18), (118, 72, 128), "green_paint")
    p.box((-120, -74, 124), (120, 74, 130), "dsteel")
    p.box((-118, -76, 130), (-1, 74, 134), "black")
    p.box((1, -76, 130), (118, 74, 134), "black")
    for x in (-100.0, 100.0):
        for y in (-60.0, 60.0):
            p.cyl((x, y - 4, 9), (x, y + 4, 9), 9.0, 10, "rubber")
    for x0 in (-122.0, 118.0):
        p.box((x0, -40, 70), (x0 + 4, 40, 90), "dsteel")
    p.box((-110, 72, 95), (110, 73.5, 105), "yellow")
    return p


def trash_bin():
    # entropy_trashbin_a: 48 by 36, 86 tall (2,604).
    p = Prop()
    p.box((-24, -18, 0), (24, 18, 80), "blue_paint")
    p.box((-25, -19, 80), (25, 19, 86), "dsteel")
    p.box((-15, 18, 62), (15, 19.5, 72), "black")
    p.box((-6, 18, 30), (6, 19.5, 42), "neon_cyan")
    return p


def planter_wall():
    # planter_large_02_a: a trough against a wall, 100 wide, 22.5 deep, 110 to the leaves' top (24,458).
    p = Prop()
    p.box((-50, 0, 0), (50, 22, 60), "concrete")
    p.box((-46, 4, 60), (46, 18, 61), "soil")
    p.box((-46, 2, 61), (-16, 21, 98), "leaf")
    p.box((-18, 3, 61), (16, 20, 110), "leaf")
    p.box((14, 2, 61), (46, 21, 94), "leaf")
    return p


def planter_box():
    # planter_large_01_a: 66 by 100, 80 tall (7,764).
    p = Prop()
    p.box((-33, -50, 0), (33, 50, 58), "concrete")
    p.box((-29, -46, 58), (29, 46, 59), "soil")
    for lo, hi in (((-28, -44, 59), (4, -6, 92)), ((-6, -20, 59), (28, 20, 104)), ((-26, 10, 59), (6, 44, 86)), ((4, 8, 59), (28, 44, 96))):
        p.box(lo, hi, "leaf")
    return p


# ---------------------------------------------------------------------------
# The ground props' placeholders (the ground props plan, section 5): what its district types had no mesh for. Each
# stands centred on its origin on faces at Z = 0, its front +Y.
# ---------------------------------------------------------------------------

def hull(points):
    """The convex hull of the points (x, y), counter-clockwise."""
    points = sorted(set(points))

    def chain(seq):
        out = []
        for q in seq:
            while len(out) >= 2 and (out[-1][0] - out[-2][0]) * (q[1] - out[-2][1]) - (out[-1][1] - out[-2][1]) * (q[0] - out[-2][0]) <= 0.0:
                out.pop()
            out.append(q)
        return out

    return chain(points)[:-1] + chain(points[::-1])[:-1]


def blob(cx, cy, rx, ry, wobble, phase=0.0):
    """A convex patch round (cx, cy) of radii rx and ry, a corner for each factor in wobble pulling its edge in or out."""
    n = len(wobble)
    return hull([(cx + rx * f * math.cos(phase + 2.0 * math.pi * i / n), cy + ry * f * math.sin(phase + 2.0 * math.pi * i / n)) for i, f in enumerate(wobble)])


def prism(p, points, z0, z1, colour):
    """A slab from z0 up to z1 over a convex polygon of points (x, y), counter-clockwise."""
    p.face([(x, y, z1) for x, y in points], (0.0, 0.0, 1.0), colour)
    p.face([(x, y, z0) for x, y in points], (0.0, 0.0, -1.0), colour)
    for i in range(len(points)):
        (xa, ya), (xb, yb) = points[i], points[(i + 1) % len(points)]
        p.face([(xa, ya, z0), (xb, yb, z0), (xb, yb, z1), (xa, ya, z1)], unit((yb - ya, xa - xb, 0.0)), colour)


def crate(p, x, y, z, yaw, w, d, h):
    """A wooden crate w by d, h tall, the middle of its bottom at (x, y, z), turned yaw degrees: seams round its sides at
    a third and two thirds up and along its lid, a batten up each corner."""
    a = math.radians(yaw)
    axes = ((math.cos(a), math.sin(a), 0.0), (-math.sin(a), math.cos(a), 0.0), (0.0, 0.0, 1.0))

    def at(u, v, t):
        return (x + axes[0][0] * u + axes[1][0] * v, y + axes[0][1] * u + axes[1][1] * v, z + t)

    p.obox(at(0.0, 0.0, h * 0.5), axes, (w * 0.5, d * 0.5, h * 0.5), "wood_light")
    for f in (1.0 / 3.0, 2.0 / 3.0):
        p.obox(at(0.0, 0.0, h * f), axes, (w * 0.5 + 0.2, d * 0.5 + 0.2, 0.4), "wood")
    for v in (-d / 6.0, d / 6.0):
        p.obox(at(0.0, v, h + 0.1), axes, (w * 0.5 - 1.0, 0.4, 0.1), "wood")
    for u in (-1.0, 1.0):
        for v in (-1.0, 1.0):
            p.obox(at(u * (w * 0.5 - 2.5), v * (d * 0.5 - 2.5), (h + 0.3) * 0.5), axes, (3.0, 3.0, (h + 0.3) * 0.5), "wood")


def pipe_x(p, x0, x1, r_out, r_in, sides, outer, inner, ends):
    """A pipe along X from x0 to x1 lying on the ground, a facet flat on Z = 0 (sides a multiple of 4): its outside
    coloured outer, its inside inner, its two end rings ends."""
    cz = r_out * math.cos(math.pi / sides)

    def at(x, r, a):
        z = cz + r * math.sin(a)
        return (x, r * math.cos(a), 0.0 if abs(z) < 1e-9 else z)

    for i in range(sides):
        a0, a1 = math.pi * (2 * i + 1) / sides, math.pi * (2 * i + 3) / sides
        radial = (0.0, math.cos(0.5 * (a0 + a1)), math.sin(0.5 * (a0 + a1)))
        p.face([at(x0, r_out, a0), at(x1, r_out, a0), at(x1, r_out, a1), at(x0, r_out, a1)], radial, outer)
        p.face([at(x0, r_in, a0), at(x1, r_in, a0), at(x1, r_in, a1), at(x0, r_in, a1)], mul(radial, -1.0), inner)
        for x, s in ((x0, -1.0), (x1, 1.0)):
            p.face([at(x, r_out, a0), at(x, r_out, a1), at(x, r_in, a1), at(x, r_in, a0)], (s, 0.0, 0.0), ends)


def drink_crate(p, x, z, colour):
    """A plastic bottle crate 40 by 30, 28 tall, the middle of its bottom at (x, 0, z): a lip round its top, a hand hole
    in each end."""
    p.box((x - 20, -15, z), (x + 20, 15, z + 28), colour)
    p.box((x - 20.4, -15.4, z + 25), (x + 20.4, 15.4, z + 27), colour)
    for s in (-1.0, 1.0):
        p.box((x + s * 20.4 - 0.2, -6, z + 18), (x + s * 20.4 + 0.2, 6, z + 23), "black")


# 2 slum

def drum_oil():
    # barrel_drum_b: a steel drum 60 across, 88 tall: its rims, two rolling hoops, the bungs in its lid.
    p = Prop()
    up = (0.0, 0.0, 1.0)
    p.lathe((0, 0, 0), up, [(0.0, 29.0), (1.5, 30.0), (86.5, 30.0), (88.0, 29.0)], 16, "blue_paint", "dsteel", "dsteel")
    for z in (28.0, 58.0):
        p.lathe((0, 0, z), up, [(0.0, 30.0), (0.8, 30.6), (2.2, 30.6), (3.0, 30.0)], 16, "blue_paint")
    p.cyl((14, 0, 88), (14, 0, 89.5), 3.5, 8, "dsteel")
    p.cyl((-17, 0, 88), (-17, 0, 89), 2.0, 8, "dsteel")
    return p


def barrel_burn():
    # The slums' brazier, a drum the size of barrel_drum_c with its lid cut off: rust outside, soot inside, embers 20 below
    # the rim, flames over it, draught holes glowing round its foot.
    p = Prop()
    up = (0.0, 0.0, 1.0)
    sides, r_out, r_in, top, embers = 16, 30.0, 29.2, 86.0, 66.0
    p.lathe((0, 0, 0), up, [(0.0, r_out), (top, r_out)], sides, "rust", "rust", None)

    def at(r, a, z):
        return (r * math.cos(a), r * math.sin(a), z)

    for i in range(sides):
        a0, a1 = 2.0 * math.pi * i / sides, 2.0 * math.pi * (i + 1) / sides
        am = 0.5 * (a0 + a1)
        p.face([at(r_in, a0, embers), at(r_in, a1, embers), at(r_in, a1, top), at(r_in, a0, top)], (-math.cos(am), -math.sin(am), 0.0), "black")
        p.face([at(r_out, a0, top), at(r_out, a1, top), at(r_in, a1, top), at(r_in, a0, top)], up, "rust")
    p.face([at(r_in, 2.0 * math.pi * i / sides, embers) for i in range(sides)], up, "ember")
    for x, y, r, h, colour in ((-7.0, -4.0, 10.0, 40.0, "lamp_warm"), (9.0, 6.0, 8.0, 30.0, "ember"), (3.0, -12.0, 6.0, 22.0, "lantern")):
        p.lathe((x, y, embers), up, [(0.0, r), (h, 0.0)], 5, colour, None, None, 0.3)
    for k in range(4):
        am = 2.0 * math.pi * (4 * k + 0.5) / sides
        radial = (math.cos(am), math.sin(am), 0.0)
        p.obox(add(mul(radial, r_out * math.cos(math.pi / sides) + 0.25), (0.0, 0.0, 12.0)), (radial, (-radial[1], radial[0], 0.0), up), (0.25, 3.0, 3.0), "ember")
    return p


def crate_wood():
    # A wooden crate 60 by 40, 32 tall (the size of Night City's small crates, lootable_crate_small_*).
    p = Prop()
    crate(p, 0.0, 0.0, 0.0, 0.0, 60.0, 40.0, 32.0)
    return p


def crate_stack():
    # Three of them (stack_of_crates_tape, lower): two side by side, one on them turned a little.
    p = Prop()
    crate(p, -30.5, 0.0, 0.0, 0.0, 60.0, 40.0, 32.0)
    crate(p, 30.5, 1.5, 0.0, 0.0, 60.0, 40.0, 32.0)
    crate(p, -6.0, 0.0, 32.3, 9.0, 60.0, 40.0, 32.0)
    return p


def pallet():
    # A euro pallet, 120 by 80, 14.4 tall (cargo_pallet_a is 112 by 143): three boards under nine blocks, three boards
    # across them, five deck boards.
    p = Prop()
    for y in (-32.75, 0.0, 32.75):
        p.box((-60, y - 7.25, 0), (60, y + 7.25, 2.2), "wood_light")
        for x in (-52.75, 0.0, 52.75):
            p.box((x - 7.25, y - 7.25, 2.2), (x + 7.25, y + 7.25, 10.0), "wood")
    for x in (-52.75, 0.0, 52.75):
        p.box((x - 7.25, -40, 10.0), (x + 7.25, 40, 12.2), "wood_light")
    for y0, y1 in ((-40.0, -25.5), (-20.25, -10.25), (-5.0, 5.0), (10.25, 20.25), (25.5, 40.0)):
        p.box((-60, y0, 12.2), (60, y1, 14.4), "wood_light")
    return p


# 2 slum, its exposed sewer

def manhole(shaft):
    # A round manhole, its cast frame 84 across and 2.5 proud of the ground (Night City's sewer access, street_a_deco_sewer_
    # access_a_l120, is square). Closed: its cover 65 across with a raised grid. Open: the dark of the shaft in the frame.
    p = Prop()
    up = (0.0, 0.0, 1.0)
    p.tube((0, 0, 0), up, 2.5, 42.0, 33.0, 24, "rust")
    if shaft:
        p.lathe((0, 0, 0), up, [(0.0, 33.0), (0.3, 33.0)], 24, "hole", "hole", "hole")
        return p
    p.lathe((0, 0, 0), up, [(0.0, 32.5), (1.8, 32.5)], 24, "dsteel", "dsteel", "dsteel")
    for k in range(-2, 3):
        c = 11.0 * k
        h = math.sqrt(32.5 ** 2 - c ** 2) - 3.0
        p.box((c - 1.0, -h, 1.8), (c + 1.0, h, 2.3), "grille")
        p.box((-h, c - 1.0, 1.8), (h, c + 1.0, 2.4), "grille")
    return p


def grate():
    # A drain grate in its frame, 80 by 50, 2.5 proud of the ground (Night City's are in the kerb, street_a_curb_storm_
    # drain_*): bars across over the dark of the drain.
    p = Prop()
    p.box((-40, -25, 0), (40, -21, 2.5), "rust")
    p.box((-40, 21, 0), (40, 25, 2.5), "rust")
    p.box((-40, -21, 0), (-36, 21, 2.5), "rust")
    p.box((36, -21, 0), (40, 21, 2.5), "rust")
    p.box((-36, -21, 0), (36, 21, 0.3), "hole")
    for k in range(12):
        x = -33.0 + 6.0 * k
        p.box((x - 1.2, -21, 0.3), (x + 1.2, 21, 2.2), "dsteel")
    p.box((-36, -1, 0.3), (36, 1, 1.8), "dsteel")
    return p


def gutter_open():
    # An open drain, street_a_gutter_a (300 long, 60 wide) lying on the ground: a concrete channel in three lengths, dark
    # water in it.
    p = Prop()
    p.box((-150, -30, 0), (150, 30, 4), "concrete")
    for y0, y1 in ((-30.0, -18.0), (18.0, 30.0)):
        p.box((-150, y0, 4), (150, y1, 15), "concrete")
        for x in (-50.0, 50.0):
            p.box((x - 0.6, y0, 15), (x + 0.6, y1, 15.3), "black")
    p.box((-150, -18, 4), (150, 18, 5.5), "sludge_wet")
    return p


def pipe_sewer():
    # A concrete sewer pipe 100 across and 200 long lying on the ground (sewer_pipe_a, smaller), dark inside.
    p = Prop()
    pipe_x(p, -100.0, 100.0, 50.0, 41.0, 16, "concrete", "black", "concrete")
    return p


def sludge():
    # A patch of sludge 150 by 95, a centimetre deep: overlapping blobs, the wettest the darkest and highest, and drops.
    p = Prop()
    prism(p, blob(0.0, 0.0, 72.0, 50.0, (1.0, 0.93, 1.04, 0.88, 0.97, 1.03, 0.9, 1.02, 0.95, 0.86, 1.04, 0.96)), 0.0, 0.6, "sludge")
    prism(p, blob(-14.0, 6.0, 40.0, 28.0, (1.0, 0.86, 1.08, 0.92, 1.0, 0.82, 1.06, 0.94), 0.4), 0.0, 0.9, "sludge_wet")
    prism(p, blob(30.0, -14.0, 22.0, 15.0, (1.0, 0.9, 1.1, 0.84, 1.0, 0.94), 0.7), 0.0, 1.2, "sludge_wet")
    for x, y, r in ((66.0, 34.0, 7.0), (-70.0, -30.0, 5.0), (52.0, -46.0, 4.0)):
        prism(p, blob(x, y, r, r * 0.8, (1.0, 0.9, 1.05, 0.95, 1.0), 0.2), 0.0, 0.5, "sludge")
    return p


# 3 construction site

def barrier_jersey():
    # A concrete Jersey barrier 200 long (none in Night City; its road_barrier_* are plastic): 60 wide at its foot, 15 at
    # its top 81 up, the slope breaking at 33; slots for a fork at its foot.
    p = Prop()
    profile = [(-30.0, 0.0), (30.0, 0.0), (30.0, 7.5), (12.0, 33.0), (7.5, 81.0), (-7.5, 81.0), (-12.0, 33.0), (-30.0, 7.5)]
    for i in range(len(profile)):
        (ya, za), (yb, zb) = profile[i], profile[(i + 1) % len(profile)]
        p.face([(-100.0, ya, za), (100.0, ya, za), (100.0, yb, zb), (-100.0, yb, zb)], unit((0.0, zb - za, ya - yb)), "concrete")
    for x, s in ((-100.0, -1.0), (100.0, 1.0)):
        p.face([(x, y, z) for y, z in profile[:4] + [(-12.0, 33.0), (-30.0, 7.5)]], (s, 0.0, 0.0), "concrete")
        p.face([(x, y, z) for y, z in profile[3:7]], (s, 0.0, 0.0), "concrete")
    for x in (-50.0, 50.0):
        for y0, y1 in ((-30.4, -29.9), (29.9, 30.4)):
            p.box((x - 15, y0, 0), (x + 15, y1, 6), "black")
    return p


def cone_traffic():
    # A traffic cone 70 tall on a base 36 square (none in Night City): orange, two white bands.
    p = Prop()
    p.box((-18, -18, 0), (18, 18, 3.5), "rubber")
    up = (0.0, 0.0, 1.0)
    bands = ((3.5, "orange"), (30.0, "white"), (40.0, "orange"), (47.0, "white"), (55.0, "orange"), (70.0, None))
    for (z0, colour), (z1, _) in zip(bands, bands[1:]):
        r0, r1 = 15.0 - (z0 - 3.5) * 12.5 / 66.5, 15.0 - (z1 - 3.5) * 12.5 / 66.5
        p.lathe((0, 0, z0), up, [(0.0, r0), (z1 - z0, r1)], 12, colour, None, colour if z1 == 70.0 else None)
    return p


def fence_panel():
    # A building site's fence panel (construction_fence_frame_a: 279 by 206) in two feet (construction_fence_stand_a: 25
    # by 58, 14 tall): a frame of tube, a mesh of wire.
    p = Prop()
    for x in (-128.0, 128.0):
        p.box((x - 12.5, -29, 0), (x + 12.5, 29, 14), "concrete")
    x0, x1, z0, z1, t = -138.0, 138.0, 8.0, 206.0, 2.0
    for x in (x0, x1):
        p.box((x - t, -t, z0), (x + t, t, z1), "steel")
    for z in (z0, z1 - 2.0 * t):
        p.box((x0 + t, -t, z), (x1 - t, t, z + 2.0 * t), "steel")
    for k in range(1, 20):
        x = x0 + (x1 - x0) * k / 20.0
        p.box((x - 0.3, -0.3, z0 + 2.0 * t), (x + 0.3, 0.3, z1 - 2.0 * t), "grille")
    for k in range(1, 10):
        z = z0 + 2.0 * t + (z1 - z0 - 4.0 * t) * k / 10.0
        p.box((x0 + t, -0.6, z - 0.3), (x1 - t, 0.6, z + 0.3), "grille")
    return p


def scaffold():
    # A bay of tube scaffolding 250 long, 90 deep (Night City's scaffolding_*): four standards on base plates; ledgers and
    # transoms at the foot, under the deck at 200 and as its guard rails; a brace across the back; the deck's boards and a
    # toe board.
    p = Prop()
    xs, ys = (-117.5, 117.5), (-37.5, 37.5)
    for x in xs:
        for y in ys:
            p.box((x - 7.5, y - 7.5, 0), (x + 7.5, y + 7.5, 1.0), "dsteel")
            p.box((x - 2.4, y - 2.4, 1.0), (x + 2.4, y + 2.4, 300.0), "steel")
    for z in (20.0, 200.0, 250.0, 297.0):
        for y in ys:
            p.box((xs[0] + 2.4, y - 2.2, z - 2.2), (xs[1] - 2.4, y + 2.2, z + 2.2), "steel")
        for x in xs:
            p.box((x - 2.0, ys[0] + 2.4, z - 2.0), (x + 2.0, ys[1] - 2.4, z + 2.0), "steel")
    for k in range(5):
        y = -36.5 + 14.75 * k
        p.box((xs[0] + 2.4, y, 202.2), (xs[1] - 2.4, y + 14.0, 206.2), "wood_light")
    p.box((xs[0] + 2.4, 32.5, 206.2), (xs[1] - 2.4, 35.5, 221.2), "yellow")
    p.rod((xs[0], -42.1, 6.0), (xs[1], -42.1, 294.0), 2.0, "steel")
    return p


def rebar_stack():
    # A bundle of rebar 3 m long on two bearers (rebar_a): four layers of bars 2 cm thick, two wire ties.
    p = Prop()
    for x in (-100.0, 100.0):
        p.box((x - 6, -30, 0), (x + 6, 30, 8), "wood")
    for layer in range(4):
        z = 8.0 + 2.0 * layer
        for k in range(10):
            y = -23.5 + 5.0 * k + (1.5 if layer % 2 else 0.0)
            p.box((-150, y - 1.0, z), (150, y + 1.0, z + 2.0), "rust")
    for x in (-60.0, 60.0):
        p.box((x - 0.6, -26.0, 7.6), (x + 0.6, 26.0, 16.4), "black")
    return p


def sand_pile():
    # A pile of sand (sand_pile_e: 317 across, 67 tall), longer along X.
    p = Prop()
    p.lathe((0, 0, 0), (0.0, 0.0, 1.0), [(0.0, 150.0), (10.0, 132.0), (28.0, 98.0), (45.0, 60.0), (58.0, 28.0), (65.0, 8.0)], 16, "sand", "sand", "sand", 0.1, (0.82, 1.0))
    return p


def toilet_portable():
    # A portable toilet 110 wide, 120 deep, 230 tall (none in Night City): a plastic cabin on its base, a pale roof; the
    # door in front with a vent, a handle and the vacant sign.
    p = Prop()
    p.box((-55, -60, 0), (55, 60, 10), "dsteel")
    p.box((-53, -58, 10), (53, 58, 215), "blue_paint")
    p.box((-55, -60, 215), (55, 60, 222), "white")
    p.box((-47, -52, 222), (47, 52, 230), "white")
    p.box((-40, 58, 16), (40, 59.5, 206), "blue_paint")
    p.box((-34, 59.5, 186), (34, 60.3, 199), "grille")
    p.box((26, 59.5, 104), (31, 63.0, 114), "steel")
    p.box((8, 59.5, 122), (22, 60.1, 128), "green_paint")
    return p


def generator():
    # A building site's generator 120 by 70, 90 tall (attachment_generator_01_a is 119 by 94): a yellow hood on its skid,
    # louvres in its ends, a control panel in front with a lit lamp, a hatch, an exhaust and a lifting eye on top.
    p = Prop()
    p.box((-60, -35, 0), (60, 35, 8), "dsteel")
    p.box((-56, -32, 8), (56, 32, 82), "yellow")
    for s in (-1.0, 1.0):
        for k in range(6):
            z = 28.0 + 8.0 * k
            p.box((s * 56.0 - 0.5, -22, z), (s * 56.0 + 0.5, 22, z + 3), "grille")
    p.box((-48, 32, 36), (-8, 33.5, 72), "black")
    p.box((-42, 33.5, 60), (-36, 34.3, 66), "neon_green")
    p.box((-30, 33.5, 48), (-14, 34.3, 64), "white")
    p.box((10, 32, 20), (40, 33.2, 50), "dsteel")
    p.cyl((34, -14, 82), (34, -14, 98), 3.0, 8, "dsteel")
    p.box((-4, -2, 82), (4, 2, 90), "dsteel")
    return p


# 4 snack street

def grill():
    # A street grill 80 by 40 on its legs, its grate at 86 (none in Night City): a tray of glowing charcoal, skewers on the
    # grate, a shelf below.
    p = Prop()
    for x in (-37.0, 34.0):
        for y in (-19.0, 16.0):
            p.box((x, y, 0), (x + 3, y + 3, 72), "dsteel")
    p.box((-36.5, -18.5, 24), (36.5, 18.5, 26), "dsteel")
    p.box((-40, -20, 72), (40, 20, 74), "black")
    p.box((-40, -20, 74), (40, -18.5, 86), "dsteel")
    p.box((-40, 18.5, 74), (40, 20, 86), "dsteel")
    p.box((-40, -18.5, 74), (-38.5, 18.5, 86), "dsteel")
    p.box((38.5, -18.5, 74), (40, 18.5, 86), "dsteel")
    p.box((-38.5, -18.5, 74), (38.5, 18.5, 79), "ember")
    for k in range(13):
        x = -36.0 + 6.0 * k
        p.box((x - 0.4, -18.5, 85), (x + 0.4, 18.5, 86), "steel")
    for x in (-24.0, -12.0, 0.0, 12.0, 24.0):
        p.box((x - 1.6, -15, 86), (x + 1.6, 15, 89), "cardboard")
        p.box((x - 0.3, 15, 87.2), (x + 0.3, 26, 87.8), "wood")
    return p


def chair_plastic():
    # A plastic chair, a monobloc (none in Night City): a seat 45 square at 45, four legs, arms, a back to 82 leaning back.
    # It faces +Y.
    p = Prop()
    for x in (-21.5, 18.5):
        for y in (-21.5, 18.5):
            p.box((x, y, 0), (x + 3, y + 3, 42), "white")
    p.box((-22.5, -22.5, 42), (22.5, 22.5, 45), "white")
    back = unit((0.0, -0.18, 1.0))
    p.obox(add((0.0, -21.0, 45.0), mul(back, 19.0)), ((1.0, 0.0, 0.0), cross(back, (1.0, 0.0, 0.0)), back), (21.0, 1.5, 19.0), "white")
    for x in (-22.5, 19.5):
        p.box((x, 16.5, 45), (x + 3, 19.5, 62), "white")
        p.box((x, -24.0, 62), (x + 3, 19.5, 65), "white")
    return p


def crates_drink():
    # Bottle crates in two stacks, three and two (none in Night City), bottle tops showing in the top ones.
    p = Prop()
    for k in range(3):
        drink_crate(p, -21.0, 28.0 * k, "red")
    for k in range(2):
        drink_crate(p, 21.0, 28.0 * k, "yellow")
    for cx, top in ((-21.0, 84.0), (21.0, 56.0)):
        for i in range(4):
            for j in range(3):
                x, y = cx - 15.0 + 10.0 * i, -10.0 + 10.0 * j
                p.box((x - 2.0, y - 2.0, top), (x + 2.0, y + 2.0, top + 4.0), "green_paint")
    return p


def sign_stand():
    # A sandwich board 60 wide, 100 tall (ad_sign_stand_small_b: 52 wide, 91 tall): two boards leaning together on rubber
    # feet, a menu on each, a hinge bar along their top.
    p = Prop()
    lean = math.radians(12.0)
    for s in (1.0, -1.0):
        along = (0.0, -s * math.sin(lean), math.cos(lean))
        out = (0.0, s * math.cos(lean), math.sin(lean))
        axes = ((1.0, 0.0, 0.0), out, along)
        foot = (0.0, s * 100.0 * math.sin(lean), 1.5)
        middle = add(foot, mul(along, 50.0))
        p.obox(middle, axes, (30.0, 1.2, 50.0), "wood")
        p.obox(add(middle, mul(out, 1.4)), axes, (26.0, 0.2, 42.0), "black")
        p.obox(add(add(middle, mul(out, 1.6)), mul(along, 30.0)), axes, (23.0, 0.2, 7.0), "red")
        p.obox(add(add(middle, mul(out, 1.6)), mul(along, -4.0)), axes, (21.0, 0.2, 20.0), "cream")
        for x in (-27.0, 27.0):
            p.box((x - 2.5, foot[1] - 2.5, 0), (x + 2.5, foot[1] + 2.5, 1.5), "rubber")
    p.box((-30, -1.5, 98.5), (30, 1.5, 101.5), "dsteel")
    return p


# 1 rich street

def bonsai_pot():
    # A bonsai in a glazed pot 60 by 40 on four feet (none in Night City): a crooked trunk, a branch, three pads of leaves.
    p = Prop()
    for x in (-27.0, 23.0):
        for y in (-17.0, 13.0):
            p.box((x, y, 0), (x + 4, y + 4, 3), "black")
    p.box((-30, -20, 3), (30, 20, 21), "teal")
    p.box((-31, -21, 21), (31, 21, 24), "teal")
    p.box((-28, -18, 24), (28, 18, 24.6), "soil")
    p.rod((-4.0, 1.0, 22.0), (-10.0, 2.0, 44.0), 3.2, "wood")
    p.rod((-10.0, 2.0, 44.0), (6.0, -2.0, 64.0), 2.6, "wood")
    p.rod((6.0, -2.0, 64.0), (12.0, 0.0, 80.0), 2.0, "wood")
    p.rod((-10.0, 2.0, 44.0), (-20.0, 4.0, 54.0), 1.6, "wood")
    prism(p, blob(-19.0, 4.0, 10.0, 8.0, (1.0, 0.9, 1.06, 0.88, 1.0, 0.94, 1.04, 0.9)), 52.0, 59.0, "leaf")
    prism(p, blob(5.0, -2.0, 18.0, 12.0, (1.0, 0.92, 1.05, 0.86, 0.98, 1.0, 0.9, 1.04), 0.3), 62.0, 71.0, "leaf")
    prism(p, blob(12.0, 0.0, 11.0, 8.0, (1.0, 0.9, 1.08, 0.92, 1.0, 0.88), 0.6), 78.0, 87.0, "leaf")
    return p


def planter_round():
    # A round concrete planter 80 across, 55 tall (small_city_planter_c is 48 across): its rim round the soil, a clipped
    # shrub.
    p = Prop()
    up = (0.0, 0.0, 1.0)
    p.lathe((0, 0, 0), up, [(0.0, 36.0), (50.0, 40.0), (55.0, 40.0)], 16, "concrete", "concrete", "concrete")
    p.lathe((0, 0, 55), up, [(0.0, 35.0), (0.6, 35.0)], 16, "soil", None, "soil")
    p.lathe((0, 0, 55.6), up, [(0.0, 0.0), (5.0, 18.0), (14.0, 28.0), (27.0, 31.0), (40.0, 27.0), (50.0, 17.0), (56.0, 0.0)], 12, "leaf")
    return p


def chair_cafe():
    # A bistro chair (none in Night City): a round woven seat 42 across at 47, four thin steel legs, posts up from the back
    # legs to a top rail at 86, three slats. It faces +Y.
    p = Prop()
    for x, y in ((-15.0, -15.0), (15.0, -15.0), (-15.0, 15.0), (15.0, 15.0)):
        p.cyl((x, y, 0), (x, y, 44), 1.2, 6, "dsteel")
    p.lathe((0, 0, 44), (0.0, 0.0, 1.0), [(0.0, 21.0), (3.0, 21.0)], 16, "cardboard", "cardboard", "cardboard")
    for x in (-15.0, 15.0):
        p.cyl((x, -15.0, 47), (x * 1.06, -19.0, 86), 1.2, 6, "dsteel")
    p.box((-17.5, -20.5, 80), (17.5, -17.5, 86), "dsteel")
    for x in (-8.0, 0.0, 8.0):
        p.box((x - 1.5, -19.6, 47), (x + 1.5, -18.0, 80), "cardboard")
    return p


# Name -> (maker, where it goes, the Night City mesh it stands for).
PROPS = {
    "AC_D_W83": (ac_d, "wall", "airconditioner_exterior_d"),
    "AC_E_W150": (ac_e, "wall", "airconditioner_exterior_e"),
    "AC_A_W142": (ac_a, "wall", "airconditioner_exterior_a"),
    "AC_Bracket_W88": (lambda: ac_bracket(76.0, 80.0, 50.0), "wall", "airconditioner_exterior_f_mounting"),
    "AC_Bracket_W138": (lambda: ac_bracket(130.0, 100.0, 55.0), "wall", "airconditioner_exterior_h_mounting"),
    "AC_Unit_W300": (ac_unit_w300, "roof", "airconditioner_exterior_01_b_medium"),
    "Sign_NeonArm_W80": (sign_neon_arm, "wall", "neon_kiroshi_arm"),
    "Sign_Blade_H300": (sign_blade, "wall", "advertising/signage (vertical signs)"),
    "Sign_Board_W300": (sign_board, "wall", "advertising/signage (shop signs)"),
    "Sign_Banner_H300": (sign_banner, "wall", "advertising/signage (banners)"),
    "Billboard_W640": (billboard, "wall", "billboard_frame_k, billboard_frame_k_screen_a"),
    "Vent_Duct_W48": (vent_duct, "wall", "ventilation_shaft_01_n"),
    "Vent_Hood_W88": (vent_hood, "wall", "ventilation_shaft_01_f"),
    "Pipe_Drain_H400": (pipe_drain, "wall", "pipes_small_01"),
    "Pipe_Bundle_H400": (pipe_bundle, "wall", "pipes_smallest_01, cable_bundle_pipe_01"),
    "Antenna_Dish_D160": (antenna_dish, "wall", "antenna_ah_disc_a"),
    "Antenna_Mast_H300": (antenna_mast, "roof", "antenna_aa"),
    "Lantern_D56": (lantern, "hanging", "japanese_lantern_a"),
    "Planter_Wall_W100": (planter_wall, "wall", "planter_large_02_a"),
    "Umbrella_D320": (lambda: umbrella(160.0, 300.0, 340.0, 28.0, ["red", "cream"]), "ground", "umbrella_a"),
    "Umbrella_D210": (lambda: umbrella(105.0, 160.0, 185.0, 20.0, ["teal", "cream"], valance=8.0), "ground", "umbrella_b_small"),
    "Umbrella_Square_W460": (umbrella_square, "ground", "kiosk_umbrella_a"),
    "Cart_Food_W230": (cart_food, "ground", "poor_market_stand_small_a"),
    "Stall_Market_W350": (stall_market, "ground", "market_stand_01_a"),
    "Stall_Small_W150": (stall_small, "ground", "poor_market_stand_small_d"),
    "Vending_W180": (vending, "ground", "vending_machine_b"),
    "Vending_Slim_W70": (vending_slim, "ground", "vending_machine_n"),
    "Bench_W200": (bench, "ground", "outdoor_bench_a"),
    "Table_W80": (table, "ground", "poor_utility_table_a"),
    "Stool_D38": (stool, "ground", "poor_utility_stool_b"),
    "TrashBag_D77": (trash_bag, "ground", "garbage_bag_a"),
    "TrashBag_Pile_W105": (trash_bag_pile, "ground", "garbage_bag_k_pile"),
    "Cardboard_Flat_W80": (cardboard_flat, "ground", "cardboard_trash_d"),
    "Cardboard_Box_W50": (cardboard_box, "ground", "cardboard boxes"),
    "Dumpster_W240": (dumpster, "ground", "dumpsters_regular_a"),
    "TrashBin_D48": (trash_bin, "ground", "entropy_trashbin_a"),
    "Planter_Box_W66": (planter_box, "ground", "planter_large_01_a"),
}


# The ground props' placeholders (the ground props plan, section 5; MakeNCGroundProps.py gives them their profiles), by the
# district type they are for: rows as PROPS', made with them. Not in PROPS: NCSimpleAttachmentGeometry.py reads PROPS (and so
# MakeNCSimpleAttachmentAssets.py and its test take every row of it), and these need no attachment profiles.
GROUND_PLACEHOLDERS = {
    # 2 slum
    "Drum_Oil_D60": (drum_oil, "ground", "barrel_drum_b"),
    "Barrel_Burn_D60": (barrel_burn, "ground", "barrel_drum_c"),
    "Crate_Wood_W60": (crate_wood, "ground", "lootable_crate_small_*"),
    "Crate_Stack_W122": (crate_stack, "ground", "stack_of_crates_tape"),
    "Pallet_W120": (pallet, "ground", "cargo_pallet_a"),
    # 2 slum, its exposed sewer
    "Manhole_D84": (lambda: manhole(False), "ground", "none"),
    "Manhole_Open_D84": (lambda: manhole(True), "ground", "none"),
    "Grate_W80": (grate, "ground", "none"),
    "Gutter_Open_W300": (gutter_open, "ground", "street_a_gutter_a"),
    "Pipe_Sewer_W200": (pipe_sewer, "ground", "sewer_pipe_a"),
    "Sludge_W150": (sludge, "ground", "none"),
    # 3 construction site
    "Barrier_Jersey_W200": (barrier_jersey, "ground", "none"),
    "Cone_Traffic_W36": (cone_traffic, "ground", "none"),
    "Fence_Panel_W280": (fence_panel, "ground", "construction_fence_frame_a, construction_fence_stand_a"),
    "Scaffold_W250": (scaffold, "ground", "scaffolding_*"),
    "Rebar_Stack_W300": (rebar_stack, "ground", "rebar_a"),
    "Sand_Pile_W300": (sand_pile, "ground", "sand_pile_e"),
    "Toilet_Portable_W110": (toilet_portable, "ground", "none"),
    "Generator_W120": (generator, "ground", "attachment_generator_01_a"),
    # 4 snack street
    "Grill_W80": (grill, "ground", "none"),
    "Chair_Plastic_W45": (chair_plastic, "ground", "none"),
    "Crates_Drink_W83": (crates_drink, "ground", "none"),
    "Sign_Stand_W60": (sign_stand, "ground", "ad_sign_stand_small_b"),
    # 1 rich street
    "Bonsai_Pot_W62": (bonsai_pot, "ground", "none"),
    "Planter_Round_D80": (planter_round, "ground", "small_city_planter_c"),
    "Chair_Cafe_W42": (chair_cafe, "ground", "none"),
}


def first(result):
    """A Geometry Script call's dynamic mesh (Python returns it with the out parameters as a tuple)."""
    return result[0] if isinstance(result, tuple) else result


def srgb(value):
    """A linear channel encoded sRGB. A dynamic mesh's vertex colours are taken as sRGB when it is copied into a static
    mesh (FConversionToMeshDescriptionOptions::bTransformVtxColorsSRGBToLinear), so the palette goes in encoded: it
    comes out linear in the mesh description, the build stores it sRGB again, the material decodes it."""
    value = min(max(value, 0.0), 1.0)
    return value * 12.92 if value <= 0.0031308 else 1.055 * value ** (1.0 / 2.4) - 0.055


def build_mesh(name, prop, material):
    path = "{}/SM_NCProp_{}".format(FOLDER, name)
    if ASSETS.does_asset_exist(path):
        return ASSETS.load_asset(path)
    # The faces into a dynamic mesh, each of its own vertices (flat shading), their colours per vertex: the static mesh
    # description has no vertex colours in Python, Geometry Script has.
    positions = []
    colours = []
    normals = []
    triangles = []
    for points, normal, colour in prop.faces:
        # UE: a triangle a, b, c faces away from cross(b - a, c - a) (FDynamicMesh3's normals agree: VectorUtil::Normal).
        a, b, c = points[0], points[1], points[2]
        if dot(cross(sub(b, a), sub(c, a)), normal) > 0.0:
            points = [points[0]] + points[1:][::-1]
        a, b, c = points[0], points[1], points[2]
        flat = unit(mul(cross(sub(b, a), sub(c, a)), -1.0))
        base = len(positions)
        for point in points:
            positions.append(unreal.Vector(point[0], point[1], point[2]))
            colours.append(unreal.LinearColor(srgb(colour[0]), srgb(colour[1]), srgb(colour[2]), colour[3]))
            normals.append(unreal.Vector(flat[0], flat[1], flat[2]))
        for k in range(1, len(points) - 1):
            triangles.append(unreal.IntVector(base, base + k, base + k + 1))
    dynamic = unreal.DynamicMesh()
    dynamic = first(unreal.GeometryScript_MeshEdits.add_vertices_to_mesh(dynamic, unreal.GeometryScript_List.convert_array_to_vector_list(positions)))
    dynamic = first(unreal.GeometryScript_MeshEdits.add_triangles_to_mesh(dynamic, unreal.GeometryScript_List.convert_array_to_triangle_list(triangles), 0))
    dynamic = first(unreal.GeometryScript_VertexColors.set_mesh_per_vertex_colors(dynamic, unreal.GeometryScript_List.convert_array_to_color_list(colours)))
    # Each face's own flat normal. The asset build's recompute (bRecomputeNormals) blends faces whose corners merely sit
    # at the same place: a dish's front cap took the backward normals of the cone round its rim and went dark in the sun.
    dynamic = first(unreal.GeometryScript_Normals.set_mesh_per_vertex_normals(dynamic, unreal.GeometryScript_List.convert_array_to_vector_list(normals)))
    made = dynamic.get_triangle_count()
    if made != len(triangles):
        fail("{}: {} triangles in the dynamic mesh, {} asked for".format(name, made, len(triangles)))
    mesh = TOOLS.create_asset("SM_NCProp_" + name, FOLDER, unreal.StaticMesh, None)
    if not mesh:
        fail("could not make " + path)
        return None
    options = unreal.GeometryScriptCopyMeshToAssetOptions()
    options.set_editor_property("enable_recompute_normals", False)
    options.set_editor_property("enable_recompute_tangents", False)
    options.set_editor_property("replace_materials", True)
    options.set_editor_property("new_materials", [material])
    options.set_editor_property("new_material_slot_names", ["Prop"])
    # Nanite on, its fallback the full mesh; never a fast build (memory: ue-staticmesh-fastbuild-no-nanite).
    nanite = unreal.MeshNaniteSettings()
    nanite.set_editor_property("enabled", True)
    nanite.set_editor_property("fallback_target", unreal.NaniteFallbackTarget.RELATIVE_ERROR)
    nanite.set_editor_property("fallback_relative_error", 0.0)
    options.set_editor_property("apply_nanite_settings", True)
    options.set_editor_property("new_nanite_settings", nanite)
    options.set_editor_property("emit_transaction", False)
    target = unreal.GeometryScriptMeshWriteLOD()
    target.set_editor_property("lod_index", 0)
    result = unreal.GeometryScript_AssetUtils.copy_mesh_to_static_mesh(dynamic, mesh, options, target, False)
    outcome = result[1] if isinstance(result, tuple) and len(result) > 1 else None
    if outcome is not None and outcome != unreal.GeometryScriptOutcomePins.SUCCESS:
        fail("{}: copy to the static mesh: {}".format(name, outcome))
        return None
    mesh.set_editor_property("light_map_resolution", 16)
    ASSETS.save_loaded_asset(mesh, False)
    bounds = mesh.get_bounding_box()
    log("{:22s} {:5d} triangles, box ({:.0f}, {:.0f}, {:.0f}) .. ({:.0f}, {:.0f}, {:.0f}), Nanite {}".format(
        name, len(triangles), bounds.min.x, bounds.min.y, bounds.min.z, bounds.max.x, bounds.max.y, bounds.max.z,
        mesh.get_editor_property("nanite_settings").get_editor_property("enabled")))
    return mesh


# ---------------------------------------------------------------------------
# The showcase level
# ---------------------------------------------------------------------------

# On the wall (its face at Y = 0): name, x, z. An air conditioner and its bracket share their place.
WALL = [
    ("AC_D_W83", -600, 260), ("AC_Bracket_W88", -600, 260),
    ("AC_E_W150", -350, 260), ("AC_Bracket_W138", -350, 260),
    ("AC_A_W142", -80, 270), ("AC_Bracket_W88", -80, 270),
    ("Sign_NeonArm_W80", 200, 300), ("Sign_Blade_H300", 420, 200), ("Sign_Board_W300", 800, 330),
    ("Sign_Banner_H300", 1150, 150), ("Billboard_W640", 1650, 420),
    ("Vent_Duct_W48", 2150, 0), ("Vent_Duct_W48", 2150, 100), ("Vent_Duct_W48", 2150, 200), ("Vent_Duct_W48", 2150, 300), ("Vent_Duct_W48", 2150, 400),
    ("Vent_Hood_W88", 2350, 320), ("Pipe_Drain_H400", 2550, 0), ("Pipe_Drain_H400", 2550, 400), ("Pipe_Bundle_H400", 2700, 0), ("Pipe_Bundle_H400", 2700, 400),
    ("Antenna_Dish_D160", 3000, 520), ("Planter_Wall_W100", 3300, 0), ("Planter_Wall_W100", 3420, 0),
]
# Hanging from (x, y, z), and on the ground: name, x, y, yaw.
HANGING = [("Lantern_D56", 690, 60, 320), ("Lantern_D56", 800, 60, 320), ("Lantern_D56", 910, 60, 320)]
GROUND = [
    ("Vending_Slim_W70", 3530, 27, 0), ("Vending_W180", 3700, 60, 0),
    ("Umbrella_D320", -500, 700, 0), ("Table_W80", -500, 700, 0), ("Stool_D38", -575, 700, 0), ("Stool_D38", -425, 700, 0),
    ("Umbrella_D210", 0, 700, 0), ("Stool_D38", 40, 690, 0), ("Umbrella_Square_W460", 550, 750, 0),
    ("Cart_Food_W230", 1150, 700, 0), ("Stall_Market_W350", 1800, 750, 0), ("Stall_Small_W150", 2350, 700, 0),
    ("AC_Unit_W300", 2850, 650, 0), ("Antenna_Mast_H300", 3400, 700, 0),
    ("Bench_W200", -500, 1350, 0), ("TrashBin_D48", -250, 1350, 0), ("Dumpster_W240", 100, 1350, 0), ("TrashBag_D77", 450, 1350, 0),
    ("TrashBag_Pile_W105", 620, 1350, 0), ("Cardboard_Flat_W80", 800, 1350, 0), ("Cardboard_Box_W50", 930, 1350, 0), ("Planter_Box_W66", 1100, 1350, 0),
]


def make_level(meshes):
    if ASSETS.does_asset_exist(LEVEL):
        log("{} exists; delete it (or NCPROPS_REBUILD=1) to make it again".format(LEVEL))
        return
    if not LEVELS.new_level_from_template(LEVEL, TEMPLATE):
        fail("could not create {} from {}".format(LEVEL, TEMPLATE))
        return
    for actor in ACTORS.get_all_level_actors():
        component = actor.get_component_by_class(unreal.StaticMeshComponent) if isinstance(actor, unreal.StaticMeshActor) else None
        mesh = component.get_editor_property("static_mesh") if component else None
        if mesh and mesh.get_name() == "SM_Template_Map_Floor":
            ACTORS.destroy_actor(actor)

    def shape(label, mesh, location, scale):
        actor = ACTORS.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(*location))
        actor.set_actor_label(label)
        actor.set_actor_scale3d(unreal.Vector(*scale))
        component = actor.get_component_by_class(unreal.StaticMeshComponent)
        component.set_editor_property("static_mesh", unreal.load_asset(mesh))
        component.set_material(0, unreal.load_asset("/Engine/BasicShapes/BasicShapeMaterial"))
        return actor

    shape("Ground", "/Engine/BasicShapes/Plane", (1500.0, 1000.0, 0.0), (60.0, 30.0, 1.0))
    shape("Wall", "/Engine/BasicShapes/Cube", (1500.0, -25.0, 400.0), (46.0, 0.5, 8.0))
    # The sun in front of the wall, so that the props' fronts (+Y) are lit.
    for actor in ACTORS.get_all_level_actors():
        if isinstance(actor, unreal.DirectionalLight):
            actor.set_actor_rotation(unreal.Rotator(0.0, -40.0, -110.0), False)

    def place(name, location, yaw):
        actor = ACTORS.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(*location), unreal.Rotator(0.0, 0.0, yaw))
        actor.set_actor_label(name)
        actor.get_component_by_class(unreal.StaticMeshComponent).set_editor_property("static_mesh", meshes[name])

    for name, x, z in WALL:
        place(name, (x, 0.0, z), 0.0)
    for name, x, y, z in HANGING:
        place(name, (x, y, z), 0.0)
    for name, x, y, yaw in GROUND:
        place(name, (x, y, 0.0), yaw)
    if not LEVELS.save_current_level():
        fail("could not save " + LEVEL)
        return
    log("saved " + LEVEL)


def rebuild_clean():
    """Everything this script made, gone, so that it is made again."""
    if ASSETS.does_asset_exist(LEVEL):
        ASSETS.delete_asset(LEVEL)
    for name in list(PROPS) + list(GROUND_PLACEHOLDERS):
        path = "{}/SM_NCProp_{}".format(FOLDER, name)
        if ASSETS.does_asset_exist(path) and not ASSETS.delete_asset(path):
            fail("could not delete " + path)
    path = FOLDER + "/" + MATERIAL
    if ASSETS.does_asset_exist(path) and not ASSETS.delete_asset(path):
        fail("could not delete " + path)


def run():
    if REBUILD:
        rebuild_clean()
    material = make_material()
    if not material:
        return
    meshes = {}
    for name, (maker, _, _) in list(PROPS.items()) + list(GROUND_PLACEHOLDERS.items()):
        meshes[name] = build_mesh(name, maker(), material)
        if not meshes[name]:
            return
    make_level(meshes)
    log("done: {} props".format(len(meshes)))


run()
