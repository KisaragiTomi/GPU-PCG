# -*- coding: utf-8 -*-
"""What the plugin's mesh generators (Scripts/NightCity/Make*.py, Scripts/CS2Road/Make*.py) share: boxes and flat faces into a static
mesh description and from it a Nanite static mesh, one material slot per part; an instance of a colour material per part; and
triangles with a colour per vertex through Geometry Script into a Nanite static mesh, with the helpers for its vertex colour material.

A script in one of those folders puts this folder on sys.path and imports it:

  sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
  import ue_mesh_build

Every mesh made here has Nanite on before its build, its fallback the full mesh, and is never a fast build: a fast build keeps no
source geometry to build Nanite from (memory: ue-staticmesh-fastbuild-no-nanite).
"""
import unreal

ASSETS = unreal.EditorAssetLibrary
TOOLS = unreal.AssetToolsHelpers.get_asset_tools()
EDIT = unreal.MaterialEditingLibrary


def first(result):
    """A Blueprint call's return value (Python returns it with the out parameters as a tuple), such as a Geometry Script call's dynamic mesh."""
    return result[0] if isinstance(result, tuple) else result


def srgb(value):
    """A linear channel (clamped to 0..1) encoded sRGB. A dynamic mesh's vertex colours are taken as sRGB when it is copied into a static
    mesh (FConversionToMeshDescriptionOptions::bTransformVtxColorsSRGBToLinear), so a palette goes in encoded: it comes out linear in the
    mesh description, the build stores it sRGB again, the vertex colour material decodes it."""
    value = min(max(value, 0.0), 1.0)
    return value * 12.92 if value <= 0.0031308 else 1.055 * value ** (1.0 / 2.4) - 0.055


# ---------------------------------------------------------------------------
# Boxes and faces into a static mesh description
# ---------------------------------------------------------------------------

def quad(desc, group, corners, normal, axes):
    """A face of its own four vertices (flat normals), wound so that it faces along normal (UE: a triangle
    a, b, c faces away from cross(b - a, c - a))."""
    a, b, c = corners[0], corners[1], corners[2]
    e1 = (b[0] - a[0], b[1] - a[1], b[2] - a[2])
    e2 = (c[0] - a[0], c[1] - a[1], c[2] - a[2])
    cross = (e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0])
    if cross[0] * normal[0] + cross[1] * normal[1] + cross[2] * normal[2] > 0.0:
        corners = [corners[0], corners[3], corners[2], corners[1]]
    instances = []
    for p in corners:
        vertex = desc.create_vertex()
        desc.set_vertex_position(vertex, unreal.Vector(p[0], p[1], p[2]))
        instance = desc.create_vertex_instance(vertex)
        desc.set_vertex_instance_uv(instance, unreal.Vector2D(p[axes[0]] / 100.0, p[axes[1]] / 100.0), 0)
        instances.append(instance)
    desc.create_triangle(group, [instances[0], instances[1], instances[2]])
    desc.create_triangle(group, [instances[0], instances[2], instances[3]])


def face(desc, group, corners, normal, axes):
    """A flat polygon of its own vertices (a fan from its first), wound so that it faces along normal."""
    a, b, c = corners[0], corners[1], corners[2]
    e1 = (b[0] - a[0], b[1] - a[1], b[2] - a[2])
    e2 = (c[0] - a[0], c[1] - a[1], c[2] - a[2])
    cross = (e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0])
    if cross[0] * normal[0] + cross[1] * normal[1] + cross[2] * normal[2] > 0.0:
        corners = [corners[0]] + list(reversed(corners[1:]))
    instances = []
    for p in corners:
        vertex = desc.create_vertex()
        desc.set_vertex_position(vertex, unreal.Vector(p[0], p[1], p[2]))
        instance = desc.create_vertex_instance(vertex)
        desc.set_vertex_instance_uv(instance, unreal.Vector2D(p[axes[0]] / 100.0, p[axes[1]] / 100.0), 0)
        instances.append(instance)
    for k in range(1, len(instances) - 1):
        desc.create_triangle(group, [instances[0], instances[k], instances[k + 1]])


def box(desc, group, lo, hi):
    """The six faces of the box lo..hi (cm)."""
    x0, y0, z0 = lo
    x1, y1, z1 = hi
    quad(desc, group, [(x1, y0, z0), (x1, y1, z0), (x1, y1, z1), (x1, y0, z1)], (1, 0, 0), (1, 2))
    quad(desc, group, [(x0, y0, z0), (x0, y1, z0), (x0, y1, z1), (x0, y0, z1)], (-1, 0, 0), (1, 2))
    quad(desc, group, [(x0, y1, z0), (x1, y1, z0), (x1, y1, z1), (x0, y1, z1)], (0, 1, 0), (0, 2))
    quad(desc, group, [(x0, y0, z0), (x1, y0, z0), (x1, y0, z1), (x0, y0, z1)], (0, -1, 0), (0, 2))
    quad(desc, group, [(x0, y0, z1), (x1, y0, z1), (x1, y1, z1), (x0, y1, z1)], (0, 0, 1), (0, 1))
    quad(desc, group, [(x0, y0, z0), (x1, y0, z0), (x1, y1, z0), (x0, y1, z0)], (0, 0, -1), (0, 1))


def boxes_description(boxes):
    """A static mesh description of boxes: (part, lo, hi) the box lo..hi (cm), left out when it is 0.01 cm thin or less, or
    (part, "faces", [(corners, normal, axes), ...]) flat polygons (face). One polygon group per part, named after it, in the order the
    parts first come: the order of the mesh's material slots (build_static_mesh; a group the build finds no slot name for takes the
    slot of its index). Returns the description and the parts."""
    desc = unreal.StaticMesh.create_static_mesh_description()
    parts = []
    for part, _, _ in boxes:
        if part not in parts:
            parts.append(part)
    groups = {}
    for part in parts:
        group = desc.create_polygon_group()
        desc.set_polygon_group_material_slot_name(group, part)
        groups[part] = group
    for part, lo, hi in boxes:
        if lo == "faces":
            for corners, normal, axes in hi:
                face(desc, groups[part], corners, normal, axes)
            continue
        if hi[0] - lo[0] <= 0.01 or hi[1] - lo[1] <= 0.01 or hi[2] - lo[2] <= 0.01:
            continue
        box(desc, groups[part], lo, hi)
    return desc, parts


def full_nanite(settings):
    """settings (a MeshNaniteSettings) with Nanite on and its fallback the full mesh (relative error 0)."""
    settings.set_editor_property("enabled", True)
    settings.set_editor_property("fallback_target", unreal.NaniteFallbackTarget.RELATIVE_ERROR)
    settings.set_editor_property("fallback_relative_error", 0.0)
    return settings


def build_static_mesh(folder, asset_name, desc, parts, materials):
    """A new static mesh folder/asset_name built from desc (boxes_description): a material slot per part, materials[part] in it, Nanite
    (full_nanite) set before the build, light map resolution 16; saved. None when the asset could not be made."""
    mesh = TOOLS.create_asset(asset_name, folder, unreal.StaticMesh, None)
    if not mesh:
        return None
    mesh.set_editor_property("static_materials", [unreal.StaticMaterial(material_interface=materials[part], material_slot_name=part) for part in parts])
    mesh.set_editor_property("nanite_settings", full_nanite(mesh.get_editor_property("nanite_settings")))
    mesh.build_from_static_mesh_descriptions([desc], False, False)
    mesh.set_editor_property("light_map_resolution", 16)
    ASSETS.save_loaded_asset(mesh, False)
    return mesh


def part_materials(folder, prefix, parts, parent, log, fail):
    """An instance of parent for each of parts ({name: ((r, g, b), roughness)}) at folder/<prefix><name>, made when missing, its Colour
    and Roughness set and saved; log(text) is told of each one made, fail(text) of a Colour that does not read back. Returns
    {name: instance}."""
    out = {}
    for name, (rgb, roughness) in parts.items():
        path = "{}/{}{}".format(folder, prefix, name)
        if ASSETS.does_asset_exist(path):
            made = ASSETS.load_asset(path)
        else:
            made = TOOLS.create_asset(prefix + name, folder, unreal.MaterialInstanceConstant, unreal.MaterialInstanceConstantFactoryNew())
            log("made " + path)
        EDIT.set_material_instance_parent(made, parent)
        wanted = unreal.LinearColor(rgb[0], rgb[1], rgb[2], 1.0)
        # The setters report False even when they took the value: read it back instead.
        EDIT.set_material_instance_vector_parameter_value(made, "Colour", wanted)
        EDIT.set_material_instance_scalar_parameter_value(made, "Roughness", roughness)
        EDIT.update_material_instance(made)
        got = EDIT.get_material_instance_vector_parameter_value(made, "Colour")
        if abs(got.r - wanted.r) > 1e-3 or abs(got.g - wanted.g) > 1e-3 or abs(got.b - wanted.b) > 1e-3:
            fail("{}: Colour reads back {}".format(path, got))
        ASSETS.save_loaded_asset(made, False)
        out[name] = made
    return out


# ---------------------------------------------------------------------------
# Triangles with vertex colours, through Geometry Script
# ---------------------------------------------------------------------------

def expression_tools(material, fail):
    """Two helpers for building material's graph: node(cls, x, y, **props), a new expression of class cls at (x, y) with props set;
    wire(a, a_out, b, b_in), a's output a_out into b's input b_in, fail(text) told when the editor refuses it."""

    def node(cls, x, y, **props):
        expression = EDIT.create_material_expression(material, cls, x, y)
        for key, value in props.items():
            expression.set_editor_property(key, value)
        return expression

    def wire(a, a_out, b, b_in):
        if not EDIT.connect_material_expressions(a, a_out, b, b_in):
            fail("could not wire {}.{} to {}.{}".format(a.get_name(), a_out, b.get_name(), b_in))

    return node, wire


def fill_dynamic_mesh(dynamic, positions, normals, colours, triangles):
    """dynamic (a DynamicMesh) given positions (unreal.Vector), triangles (unreal.IntVector, three indices into positions) and a colour
    (unreal.LinearColor) and normal (unreal.Vector) per position. Returns it."""
    dynamic = first(unreal.GeometryScript_MeshEdits.add_vertices_to_mesh(dynamic, unreal.GeometryScript_List.convert_array_to_vector_list(positions)))
    dynamic = first(unreal.GeometryScript_MeshEdits.add_triangles_to_mesh(dynamic, unreal.GeometryScript_List.convert_array_to_triangle_list(triangles), 0))
    dynamic = first(unreal.GeometryScript_VertexColors.set_mesh_per_vertex_colors(dynamic, unreal.GeometryScript_List.convert_array_to_color_list(colours)))
    dynamic = first(unreal.GeometryScript_Normals.set_mesh_per_vertex_normals(dynamic, unreal.GeometryScript_List.convert_array_to_vector_list(normals)))
    return dynamic


def vertex_colour_static_mesh(folder, prefix, name, positions, normals, colours, triangles, material, slot_name, fail):
    """A new static mesh folder/<prefix><name> of triangles with a colour and normal per position (fill_dynamic_mesh): a dynamic mesh,
    since a static mesh description has no vertex colours in Python and Geometry Script has, copied into the static mesh with its
    normals and tangents as they are (no recompute), one slot (slot_name, material), Nanite (full_nanite), light map resolution 16; saved.
    fail(text) is told what went wrong, name in it. None when no mesh was made."""
    dynamic = fill_dynamic_mesh(unreal.DynamicMesh(), positions, normals, colours, triangles)
    made = dynamic.get_triangle_count()
    if made != len(triangles):
        fail("{}: {} triangles in the dynamic mesh, {} asked for".format(name, made, len(triangles)))
    mesh = TOOLS.create_asset(prefix + name, folder, unreal.StaticMesh, None)
    if not mesh:
        fail("could not make {}/{}{}".format(folder, prefix, name))
        return None
    options = unreal.GeometryScriptCopyMeshToAssetOptions()
    options.set_editor_property("enable_recompute_normals", False)
    options.set_editor_property("enable_recompute_tangents", False)
    options.set_editor_property("replace_materials", True)
    options.set_editor_property("new_materials", [material])
    options.set_editor_property("new_material_slot_names", [slot_name])
    nanite = full_nanite(unreal.MeshNaniteSettings())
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
    return mesh
