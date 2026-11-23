# -*- coding: utf-8 -*-
"""The pipes up the Night City kits' walls (FCSCityFacadePipes in CSCityFacadeKit.h; the rules from nc_pipes.py):

  /PCGPlugins/CSRoadNet/Props/Pipes/M_NCPipe_VertexColor   the material: base colour = vertex RGB (decoded from sRGB) times a
                                                         paint the instance's random picks (tan, dark grey, off-white, rust:
                                                         all of one pipe's pieces share their random, so a pipe is one colour);
                                                         vertex alpha 0.5 is bare metal (the brackets)
  /PCGPlugins/CSRoadNet/Props/Pipes/SM_NCPipe_Straight     for a pipe 100 across: along +Z from 0 to 100
  /PCGPlugins/CSRoadNet/Props/Pipes/SM_NCPipe_Elbow        in along +Z at the origin, out along +X at (100, 0, 100), a flange at each end
  /PCGPlugins/CSRoadNet/Props/Pipes/SM_NCPipe_Tee          through along Z from -60 to 60 (a sleeve over the pipe), its branch along +X to 60
  /PCGPlugins/CSRoadNet/Props/Pipes/SM_NCPipe_Bracket      a strap round a pipe along Z, its arm back to a plate on the wall at Y = -80
  /PCGPlugins/CSRoadNet/Houses/NCSimple/L_NCPipes          a street of the concrete kit with more pipes than the kit's own odds
                                                         (its copy Props/Pipes/DA_NCSimple_Concrete_Pipes: odds 0.6, a branch
                                                         along every storey wherever there is room), Shot_ cameras for
                                                         NCPlacementShots.py

and each DA_NCSimple_* kit's Pipes: the four pieces and its odds (concrete and the others 0.35, glass 0.12).

  UnrealEditor-Cmd.exe <project> -ExecutePythonScript=<this file> -unattended -nosplash -RenderOffscreen

Makes what does not exist and leaves the rest as it is; sets the kits' Pipes every time. NCPIPES_LEVEL=1 makes the level again;
NCPIPES_REBUILD=1 deletes the meshes, the material and the level first and makes them again.
"""
import math
import os

import unreal

FOLDER = "/PCGPlugins/CSRoadNet/Props/Pipes"
MATERIAL = "M_NCPipe_VertexColor"
KITS = "/PCGPlugins/CSRoadNet/Houses/NCSimple"
LEVEL = KITS + "/L_NCPipes"
TEMPLATE = "/Engine/Maps/Templates/Template_Default"
REBUILD = os.environ.get("NCPIPES_REBUILD") == "1"

ASSETS = unreal.EditorAssetLibrary
TOOLS = unreal.AssetToolsHelpers.get_asset_tools()
EDIT = unreal.MaterialEditingLibrary
ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
LEVELS = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
ALWAYS = unreal.PropertyAccessChangeNotifyMode.ALWAYS
NEVER = unreal.PropertyAccessChangeNotifyMode.NEVER

# The kits and their odds of a pipe system on a wall (Night City's ordinary facades: 4%; these are for its denser look).
KIT_CHANCE = {"DA_NCSimple_Concrete": 0.35, "DA_NCSimple_Glass": 0.12, "DA_NCSimple_Round": 0.35, "DA_NCSimple_RoundLarge": 0.35,
              "DA_NCSimple_Chamfer": 0.35, "DA_NCSimple_Pilotis": 0.35, "DA_NCSimple_Styles": 0.35}
PIPE = (0.86, 0.86, 0.86, 0.0)       # painted: the material's tint gives its colour
COLLAR = (0.62, 0.62, 0.62, 0.0)
STEEL = (0.10, 0.10, 0.11, 0.5)

# The paint by the instance's random: tan (most), dark grey, off-white, rust.
TINT_CODE = """float r = frac(Random * 7.31 + 0.137);
if (r < 0.45) return float3(0.62, 0.50, 0.33);
if (r < 0.75) return float3(0.10, 0.105, 0.12);
if (r < 0.88) return float3(0.80, 0.78, 0.70);
return float3(0.42, 0.21, 0.12);"""


def log(text):
    unreal.log("NCPIPES " + text)


def fail(text):
    unreal.log_error("NCPIPES " + text)


def first(result):
    return result[0] if isinstance(result, tuple) else result


def srgb(value):
    """A linear channel encoded sRGB: copying a dynamic mesh into a static mesh takes its vertex colours as sRGB (see
    MakeNCSimpleProps.py)."""
    value = min(max(value, 0.0), 1.0)
    return value * 12.92 if value <= 0.0031308 else 1.055 * value ** (1.0 / 2.4) - 0.055


# ---------------------------------------------------------------------------
# Geometry: triangles with their own corners, smooth normals where given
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


def unit(a):
    n = math.sqrt(dot(a, a))
    return mul(a, 1.0 / n) if n > 1e-9 else a


class Mesh:
    def __init__(self):
        self.corners = []    # (position, normal, colour), three a triangle

    def quad(self, points, normals, colour):
        """Two triangles of four corners, each with its normal; faced so that the normals point out."""
        a, b, c, d = points
        na, nb, nc, nd = normals
        self.tri((a, b, c), (na, nb, nc), colour)
        self.tri((a, c, d), (na, nc, nd), colour)

    def tri(self, points, normals, colour):
        a, b, c = points
        mean = unit(add(add(normals[0], normals[1]), normals[2]))
        # UE: a triangle a, b, c faces away from cross(b - a, c - a).
        if dot(cross(sub(b, a), sub(c, a)), mean) > 0.0:
            points = (a, c, b)
            normals = (normals[0], normals[2], normals[1])
        for p, n in zip(points, normals):
            self.corners.append((p, n, colour))

    def ring_band(self, ring0, ring1, normals0, normals1, colour):
        """The band between two rings of the same count, closed round."""
        n = len(ring0)
        for i in range(n):
            j = (i + 1) % n
            self.quad((ring0[i], ring0[j], ring1[j], ring1[i]), (normals0[i], normals0[j], normals1[j], normals1[i]), colour)

    def disc(self, centre, ring, normal, colour):
        n = len(ring)
        for i in range(n):
            self.tri((centre, ring[i], ring[(i + 1) % n]), (normal, normal, normal), colour)

    def box(self, lo, hi, colour):
        x0, y0, z0 = lo
        x1, y1, z1 = hi
        faces = [((1, 0, 0), [(x1, y0, z0), (x1, y1, z0), (x1, y1, z1), (x1, y0, z1)]),
                 ((-1, 0, 0), [(x0, y0, z0), (x0, y1, z0), (x0, y1, z1), (x0, y0, z1)]),
                 ((0, 1, 0), [(x0, y1, z0), (x1, y1, z0), (x1, y1, z1), (x0, y1, z1)]),
                 ((0, -1, 0), [(x0, y0, z0), (x1, y0, z0), (x1, y0, z1), (x0, y0, z1)]),
                 ((0, 0, 1), [(x0, y0, z1), (x1, y0, z1), (x1, y1, z1), (x0, y1, z1)]),
                 ((0, 0, -1), [(x0, y0, z0), (x1, y0, z0), (x1, y1, z0), (x0, y1, z0)])]
        for normal, points in faces:
            self.quad(points, (normal,) * 4, colour)


SIDES = 16


def frame(d):
    """Two unit vectors at right angles to the unit vector d and to each other."""
    other = (1.0, 0.0, 0.0) if abs(d[0]) < 0.9 else (0.0, 1.0, 0.0)
    u = unit(cross(other, d))
    return u, cross(d, u)


def ring(centre, d, r, u=None, v=None):
    if u is None:
        u, v = frame(d)
    points, normals = [], []
    for i in range(SIDES):
        a = 2.0 * math.pi * i / SIDES
        radial = add(mul(u, math.cos(a)), mul(v, math.sin(a)))
        points.append(add(centre, mul(radial, r)))
        normals.append(radial)
    return points, normals


def tube(m, a, b, r, colour, caps=(True, True)):
    """A cylinder of radius r from a to b, smooth round, flat caps."""
    d = unit(sub(b, a))
    u, v = frame(d)
    p0, n0 = ring(a, d, r, u, v)
    p1, n1 = ring(b, d, r, u, v)
    m.ring_band(p0, p1, n0, n1, colour)
    if caps[0]:
        m.disc(a, p0, mul(d, -1.0), colour)
    if caps[1]:
        m.disc(b, p1, d, colour)


def straight():
    m = Mesh()
    tube(m, (0.0, 0.0, 0.0), (0.0, 0.0, 100.0), 50.0, PIPE)
    return m


def elbow():
    """A quarter bend of radius 100 round (100, 0, 0) in the XZ plane, from the origin going +Z to (100, 0, 100) going +X."""
    m = Mesh()
    steps = 10
    rings = []
    for k in range(steps + 1):
        t = 0.5 * math.pi * k / steps
        centre = (100.0 - 100.0 * math.cos(t), 0.0, 100.0 * math.sin(t))
        d = (math.sin(t), 0.0, math.cos(t))
        rings.append(ring(centre, d, 50.0, (math.cos(t), 0.0, -math.sin(t)), (0.0, 1.0, 0.0)))
    for k in range(steps):
        m.ring_band(rings[k][0], rings[k + 1][0], rings[k][1], rings[k + 1][1], PIPE)
    # A flange at each end, flush with the end.
    tube(m, (0.0, 0.0, 0.0), (0.0, 0.0, 6.0), 56.0, COLLAR)
    tube(m, (94.0, 0.0, 100.0), (100.0, 0.0, 100.0), 56.0, COLLAR)
    return m


def tee():
    m = Mesh()
    # A sleeve over the through pipe, a stub branch with a flange at its end.
    tube(m, (0.0, 0.0, -60.0), (0.0, 0.0, 60.0), 56.0, COLLAR)
    tube(m, (0.0, 0.0, 0.0), (54.0, 0.0, 0.0), 50.0, PIPE, (False, False))
    tube(m, (54.0, 0.0, 0.0), (60.0, 0.0, 0.0), 56.0, COLLAR)
    return m


def bracket():
    m = Mesh()
    # The strap round the pipe (outside and inside faces), an arm back to the wall, a plate on it.
    d = (0.0, 0.0, 1.0)
    p_out0, n_out0 = ring((0.0, 0.0, -6.0), d, 57.0)
    p_out1, n_out1 = ring((0.0, 0.0, 6.0), d, 57.0)
    p_in0, n_in0 = ring((0.0, 0.0, -6.0), d, 51.0)
    p_in1, n_in1 = ring((0.0, 0.0, 6.0), d, 51.0)
    m.ring_band(p_out0, p_out1, n_out0, n_out1, STEEL)
    m.ring_band(p_in0, p_in1, [mul(n, -1.0) for n in n_in0], [mul(n, -1.0) for n in n_in1], STEEL)
    for i in range(SIDES):
        j = (i + 1) % SIDES
        m.quad((p_in1[i], p_in1[j], p_out1[j], p_out1[i]), ((0, 0, 1),) * 4, STEEL)
        m.quad((p_in0[i], p_in0[j], p_out0[j], p_out0[i]), ((0, 0, -1),) * 4, STEEL)
    m.box((-5.0, -75.0, -6.0), (5.0, -55.0, 6.0), STEEL)
    m.box((-20.0, -80.0, -15.0), (20.0, -74.0, 15.0), STEEL)
    return m


PIECES = {"Straight": straight, "Elbow": elbow, "Tee": tee, "Bracket": bracket}


# ---------------------------------------------------------------------------
# Assets
# ---------------------------------------------------------------------------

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
    # The build stores vertex colours sRGB and the shader reads them raw.
    colour = node(unreal.MaterialExpressionPower, -1250, -250, const_exponent=2.2)
    wire(vc, "", colour, "Base")
    random = node(unreal.MaterialExpressionPerInstanceRandom, -1250, -450)
    tint = node(unreal.MaterialExpressionCustom, -1000, -450, code=TINT_CODE, output_type=unreal.CustomMaterialOutputType.CMOT_FLOAT3, description="PipePaint")
    custom_input = unreal.CustomInput()
    custom_input.set_editor_property("input_name", "Random")
    tint.set_editor_property("inputs", [custom_input])
    wire(random, "", tint, "Random")
    base = node(unreal.MaterialExpressionMultiply, -750, -300)
    wire(colour, "", base, "A")
    wire(tint, "", base, "B")
    # Bare metal: alpha over 0.25.
    metal_sub = node(unreal.MaterialExpressionSubtract, -1250, 150, const_b=0.25)
    wire(vc, "A", metal_sub, "A")
    metal_mul = node(unreal.MaterialExpressionMultiply, -1100, 150, const_b=8.0)
    wire(metal_sub, "", metal_mul, "A")
    metal = node(unreal.MaterialExpressionSaturate, -950, 150)
    wire(metal_mul, "", metal, "")
    rough_paint = node(unreal.MaterialExpressionScalarParameter, -800, 300, parameter_name="Roughness", default_value=0.6)
    rough_metal = node(unreal.MaterialExpressionScalarParameter, -800, 400, parameter_name="MetalRoughness", default_value=0.4)
    rough = node(unreal.MaterialExpressionLinearInterpolate, -550, 300)
    wire(rough_paint, "", rough, "A")
    wire(rough_metal, "", rough, "B")
    wire(metal, "", rough, "Alpha")
    EDIT.connect_material_property(base, "", unreal.MaterialProperty.MP_BASE_COLOR)
    EDIT.connect_material_property(metal, "", unreal.MaterialProperty.MP_METALLIC)
    EDIT.connect_material_property(rough, "", unreal.MaterialProperty.MP_ROUGHNESS)
    made.set_editor_property("used_with_instanced_static_meshes", True)
    made.set_editor_property("used_with_nanite", True)
    EDIT.recompile_material(made)
    ASSETS.save_loaded_asset(made, False)
    log("made " + path)
    return made


def build_mesh(name, mesh_data, material):
    path = "{}/SM_NCPipe_{}".format(FOLDER, name)
    if ASSETS.does_asset_exist(path):
        return ASSETS.load_asset(path)
    positions, normals, colours, triangles = [], [], [], []
    for k, (p, n, c) in enumerate(mesh_data.corners):
        positions.append(unreal.Vector(p[0], p[1], p[2]))
        normals.append(unreal.Vector(n[0], n[1], n[2]))
        colours.append(unreal.LinearColor(srgb(c[0]), srgb(c[1]), srgb(c[2]), c[3]))
        if k % 3 == 2:
            triangles.append(unreal.IntVector(k - 2, k - 1, k))
    dynamic = unreal.DynamicMesh()
    dynamic = first(unreal.GeometryScript_MeshEdits.add_vertices_to_mesh(dynamic, unreal.GeometryScript_List.convert_array_to_vector_list(positions)))
    dynamic = first(unreal.GeometryScript_MeshEdits.add_triangles_to_mesh(dynamic, unreal.GeometryScript_List.convert_array_to_triangle_list(triangles), 0))
    dynamic = first(unreal.GeometryScript_VertexColors.set_mesh_per_vertex_colors(dynamic, unreal.GeometryScript_List.convert_array_to_color_list(colours)))
    dynamic = first(unreal.GeometryScript_Normals.set_mesh_per_vertex_normals(dynamic, unreal.GeometryScript_List.convert_array_to_vector_list(normals)))
    if dynamic.get_triangle_count() != len(triangles):
        fail("{}: {} triangles in the dynamic mesh, {} asked for".format(name, dynamic.get_triangle_count(), len(triangles)))
    mesh = TOOLS.create_asset("SM_NCPipe_" + name, FOLDER, unreal.StaticMesh, None)
    if not mesh:
        fail("could not make " + path)
        return None
    options = unreal.GeometryScriptCopyMeshToAssetOptions()
    options.set_editor_property("enable_recompute_normals", False)
    options.set_editor_property("enable_recompute_tangents", False)
    options.set_editor_property("replace_materials", True)
    options.set_editor_property("new_materials", [material])
    options.set_editor_property("new_material_slot_names", ["Pipe"])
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
    b = mesh.get_bounding_box()
    log("{:9s} {:5d} triangles, box ({:.0f}, {:.0f}, {:.0f}) .. ({:.0f}, {:.0f}, {:.0f})".format(name, len(triangles), b.min.x, b.min.y, b.min.z, b.max.x, b.max.y, b.max.z))
    return mesh


def set_kits(meshes):
    for name, chance in KIT_CHANCE.items():
        path = KITS + "/" + name
        if not ASSETS.does_asset_exist(path):
            log("no " + path)
            continue
        kit = ASSETS.load_asset(path)
        pipes = kit.get_editor_property("pipes")
        for piece, mesh in meshes.items():
            module = unreal.CSCityFacadeModule()
            module.set_editor_property("mesh", mesh)
            module.set_editor_property("quarter_turns", 0)
            pipes.set_editor_property(piece.lower(), module)
        pipes.set_editor_property("chance", chance)
        kit.set_editor_property("pipes", pipes)
        if not ASSETS.save_loaded_asset(kit, False):
            fail("could not save " + path)
        log("{}: pipes, odds {}".format(name, chance))


# ---------------------------------------------------------------------------
# The review level: a street of the concrete kit, its buildings with pipes on half their walls
# ---------------------------------------------------------------------------

def review_kit():
    """The review street's own copy of the concrete kit (made once, its pipes set every run): pipes on more walls, a branch along
    every storey wherever there is room, so that the comb shows."""
    if not ASSETS.does_asset_exist(KITS + "/DA_NCSimple_Concrete"):
        fail("missing DA_NCSimple_Concrete")
        return None
    copy = FOLDER + "/DA_NCSimple_Concrete_Pipes"
    kit = ASSETS.load_asset(copy) if ASSETS.does_asset_exist(copy) else ASSETS.duplicate_asset(KITS + "/DA_NCSimple_Concrete", copy)
    if not kit:
        fail("could not make " + copy)
        return None
    pipes = kit.get_editor_property("pipes")
    pipes.set_editor_property("chance", 0.6)
    pipes.set_editor_property("branch_chance", 1.0)
    kit.set_editor_property("pipes", pipes)
    ASSETS.save_loaded_asset(kit, False)
    return kit


def camera(label, eye, target, fov=70.0):
    actor = ACTORS.spawn_actor_from_class(unreal.CameraActor, eye, unreal.MathLibrary.find_look_at_rotation(eye, target))
    actor.set_actor_label(label)
    actor.get_editor_property("camera_component").set_editor_property("field_of_view", fov)


def make_level():
    if ASSETS.does_asset_exist(LEVEL):
        if os.environ.get("NCPIPES_LEVEL") != "1":
            log("{} exists; NCPIPES_LEVEL=1 makes it again".format(LEVEL))
            return
        ASSETS.delete_asset(LEVEL)
    if not LEVELS.new_level_from_template(LEVEL, TEMPLATE):
        fail("could not create " + LEVEL)
        return
    for actor in ACTORS.get_all_level_actors():
        component = actor.get_component_by_class(unreal.StaticMeshComponent) if isinstance(actor, unreal.StaticMeshActor) else None
        mesh = component.get_editor_property("static_mesh") if component else None
        if mesh and mesh.get_name() == "SM_Template_Map_Floor":
            ACTORS.destroy_actor(actor)
        elif isinstance(actor, unreal.DirectionalLight):
            actor.set_actor_rotation(unreal.Rotator(0.0, -35.0, 30.0), False)
    length = 9000.0
    ground = ACTORS.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(length * 0.5, 0.0, 0.0))
    ground.set_actor_label("Ground")
    ground.set_actor_scale3d(unreal.Vector(length / 100.0 + 60.0, 120.0, 1.0))
    component = ground.get_component_by_class(unreal.StaticMeshComponent)
    component.set_editor_property("static_mesh", unreal.load_asset("/Engine/BasicShapes/Plane"))
    component.set_material(0, unreal.load_asset("/Engine/BasicShapes/BasicShapeMaterial"))
    kit = review_kit()
    if not kit:
        return
    street_class = unreal.load_class(None, "/Script/CSRoadNet.CSCityStreetActor")
    street = ACTORS.spawn_actor_from_class(street_class, unreal.Vector(0.0, 0.0, 0.0), unreal.Rotator(0.0, 0.0, 0.0))
    street.set_actor_label("PipeStreet")
    street.set_editor_property("fabric", unreal.CSCityFabric.STREET_WALL, notify_mode=ALWAYS)
    street.set_editor_property("vacancy", 0.0, notify_mode=NEVER)
    street.set_editor_property("street_width", 12.0, notify_mode=NEVER)
    street.set_editor_property("on_ground", False, notify_mode=NEVER)
    street.set_editor_property("kit", kit, notify_mode=NEVER)
    spline = street.get_editor_property("street")
    spline.set_spline_points([unreal.Vector(0.0, 0.0, 0.0), unreal.Vector(length, 0.0, 0.0)], unreal.SplineCoordinateSpace.WORLD, True)
    street.set_editor_property("seed", street.get_editor_property("seed"), notify_mode=ALWAYS)
    log("street: {} buildings".format(street.get_editor_property("num_buildings")))
    # Along the north side's lit facades from the south sidewalk; closer at a stretch of them; up one; the south side in shade.
    camera("Shot_01_North", unreal.Vector(600.0, -450.0, 300.0), unreal.Vector(3600.0, 900.0, 900.0))
    camera("Shot_02_Close", unreal.Vector(3000.0, -200.0, 500.0), unreal.Vector(3600.0, 1000.0, 900.0), 60.0)
    camera("Shot_03_Up", unreal.Vector(5000.0, -300.0, 200.0), unreal.Vector(5400.0, 900.0, 1800.0), 80.0)
    camera("Shot_04_South", unreal.Vector(6500.0, 450.0, 300.0), unreal.Vector(4000.0, -900.0, 900.0))
    camera("Shot_05_Above", unreal.Vector(4500.0, -3500.0, 3500.0), unreal.Vector(4500.0, 800.0, 600.0), 60.0)
    # Straight at the facades, a stretch of each side at a time.
    for k, x in enumerate((1500.0, 4500.0, 7500.0)):
        camera("Shot_{:02d}_FaceNorth".format(6 + k), unreal.Vector(x, -450.0, 700.0), unreal.Vector(x, 1200.0, 900.0), 85.0)
    for k, x in enumerate((3000.0, 6000.0)):
        camera("Shot_{:02d}_FaceSouth".format(9 + k), unreal.Vector(x, 450.0, 700.0), unreal.Vector(x, -1200.0, 900.0), 85.0)
    if not LEVELS.save_current_level():
        fail("could not save " + LEVEL)
        return
    log("saved " + LEVEL)


def rebuild_clean():
    if ASSETS.does_asset_exist(LEVEL):
        ASSETS.delete_asset(LEVEL)
    for name in PIECES:
        path = "{}/SM_NCPipe_{}".format(FOLDER, name)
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
    for name, maker in PIECES.items():
        meshes[name] = build_mesh(name, maker(), material)
        if not meshes[name]:
            return
    set_kits(meshes)
    review_kit()
    make_level()
    log("done")


run()
