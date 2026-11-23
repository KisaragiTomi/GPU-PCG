"""Create/reload-check NC prop attachment assets without changing source meshes or existing levels.

UnrealEditor-Cmd <project> -run=pythonscript -script=<this file> -unattended -NullRHI
Options: --audit-only (read sources), --validate-only (reload everything; no writes).
Existing destinations must match exactly; never overwrite authored edits on a rerun.
Authoritative contact topology lives in UCSCityAttachmentProfile, previews are derived.
"""
from collections import Counter
import json
import math
from pathlib import Path
import sys
import uuid
import unreal

sys.path.insert(0, str(Path(__file__).resolve().parent))
from NCSimpleAttachmentGeometry import specs, source_points, check_exposure
from ExportPlacementSources import read_source

ROOT = Path(unreal.Paths.project_dir()).resolve()
OUT = ROOT/'Saved/CodexNCSimpleAttachments'
SOURCE = '/PCGPlugins/CSRoadNet/Props'
FOLDER = SOURCE+'/Attachment'
LEVEL = FOLDER+'/L_NCPropAttachments'
MARKER = 'NCSimpleAttachment.1'
ASSETS = unreal.EditorAssetLibrary
TOOLS = unreal.AssetToolsHelpers.get_asset_tools()
LIB = unreal.CSCityAttachmentLibrary
ROLES = {'SurfaceMount':unreal.CSCityAttachmentAnchorRole.SURFACE_MOUNT,
         'Plug':unreal.CSCityAttachmentAnchorRole.PLUG, 'Socket':unreal.CSCityAttachmentAnchorRole.SOCKET}
STATES = {'Ready':unreal.CSCityAttachmentState.READY, 'PendingReview':unreal.CSCityAttachmentState.PENDING_REVIEW}


def guid(key):
    result, valid = unreal.GuidLibrary.parse_string_to_guid(str(uuid.uuid5(uuid.NAMESPACE_URL, MARKER+'/'+key)))
    assert valid
    return result


def vec(v):
    return [v.x, v.y, v.z]


def close(a, b, tolerance=1e-4):
    return len(a) == len(b) and all(abs(x-y) < tolerance for x, y in zip(a, b))


def frame(a):
    rotation = unreal.MathLibrary.make_rot_from_xz(unreal.Vector(*a['normal']), unreal.Vector(*a['up']))
    return unreal.Transform(location=unreal.Vector(*a['origin']), rotation=rotation)


def canonical_triangle(points):
    return tuple(sorted(tuple(round(v, 3) for v in p) for p in points))


def check_source(row, source):
    expected = Counter(canonical_triangle([pts[0], pts[k], pts[k+1]])
                       for pts, _, _ in row['source_faces'] for k in range(1, len(pts)-1))
    actual = Counter(canonical_triangle([source['vertices'][i] for i in t[:3]]) for t in source['triangles'])
    assert expected == actual, 'Source differs from authored geometry: '+row['name']


def profile_path(row):
    return FOLDER+'/DA_Attachment_NCProp_'+row['name']


def preview_path(row):
    return FOLDER+'/Preview/SM_Contact_NCProp_'+row['name']


def checked_existing(path, cls):
    if not ASSETS.does_asset_exist(path):
        return None
    asset = unreal.load_asset(path)
    assert isinstance(asset, cls) and ASSETS.get_metadata_tag(asset, 'NCPropAttachment') == MARKER, 'Unrelated destination: '+path
    return asset


def check_profile(profile, row):
    assert profile is not None
    assert profile.validate_data() == '', profile.get_path_name()
    assert profile.profile_id.to_string() == guid(row['name']).to_string()
    assert profile.source_mesh == row['mesh'] and profile.source_geometry_hash == row['hash']
    assert profile.schema_version == 1 and profile.data_revision == 1
    assert profile.state == STATES[row['state']]
    assert len(profile.anchors) == len(row['anchors'])
    for saved, expected in zip(profile.anchors, row['anchors']):
        assert saved.anchor_id.to_string() == guid(row['name']+'/'+expected['label']).to_string()
        assert str(saved.label) == expected['label'] and saved.role == ROLES[expected['role']]
        assert str(saved.interface_type) == expected['interface'] and saved.max_connections == 1
        assert close(vec(saved.local_frame.translation), expected['origin'])
        for axis, key in [(unreal.Vector(1, 0, 0), 'normal'), (unreal.Vector(0, 0, 1), 'up')]:
            assert close(vec(saved.local_frame.rotation.rotate_vector(axis)), expected[key])
        assert len(saved.contact_vertices) == len(expected['vertices'])
        assert all(close([v.x, v.y], p) for v, p in zip(saved.contact_vertices, expected['vertices']))
        assert [tuple(vec(t)) for t in saved.contact_triangles] == expected['triangles']
        assert close(vec(saved.local_frame.scale3d), [1, 1, 1])
        for point, expected_point in zip(saved.contact_vertices, source_points(expected)):
            reconstructed = saved.local_frame.transform_location(unreal.Vector(0, point.x, point.y))
            assert close(vec(reconstructed), expected_point), 'Anchor-local/source-local mapping'


def save(asset):
    assert ASSETS.save_loaded_asset(asset, False), asset.get_path_name()


def make_profile(row):
    profile = checked_existing(profile_path(row), unreal.CSCityAttachmentProfile)
    if profile:
        check_profile(profile, row)
        return profile
    factory = unreal.DataAssetFactory()
    factory.set_editor_property('data_asset_class', unreal.CSCityAttachmentProfile.static_class())
    profile = TOOLS.create_asset('DA_Attachment_NCProp_'+row['name'], FOLDER, unreal.CSCityAttachmentProfile, factory)
    assert profile
    profile.set_editor_property('profile_id', guid(row['name']))
    profile.set_editor_property('source_mesh', row['mesh'])
    profile.set_editor_property('source_geometry_hash', row['hash'])
    profile.set_editor_property('state', STATES[row['state']])
    profile.set_editor_property('review_notes', 'Authored NC simple prop; '+row['where']+'. ContactVertices are anchor-local YZ, facing +X. '
                                'Contact patches are support only, not collision clearance or building exterior permission. '
                                +' '.join(row['notes']))
    anchors = []
    for a in row['anchors']:
        anchor = unreal.CSCityAttachmentAnchor()
        for key, value in [('anchor_id', guid(row['name']+'/'+a['label'])), ('label', a['label']),
                           ('local_frame', frame(a)), ('interface_type', a['interface']), ('role', ROLES[a['role']]),
                           ('contact_vertices', [unreal.Vector2D(*p) for p in a['vertices']]),
                           ('contact_triangles', [unreal.IntVector(*t) for t in a['triangles']])]:
            anchor.set_editor_property(key, value)
        anchors.append(anchor)
    profile.set_editor_property('anchors', anchors)
    ASSETS.set_metadata_tag(profile, 'NCPropAttachment', MARKER)
    check_profile(profile, row)
    save(profile)
    return profile


def material(role):
    name = 'M_Contact_'+role
    path = FOLDER+'/Preview/'+name
    m = checked_existing(path, unreal.Material)
    if m:
        return m
    m = TOOLS.create_asset(name, FOLDER+'/Preview', unreal.Material, unreal.MaterialFactoryNew())
    colour = {'SurfaceMount':(0.03, 0.65, 0.3), 'Plug':(1.0, 0.42, 0.02), 'Socket':(0.45, 0.10, 0.9)}[role]
    expression = unreal.MaterialEditingLibrary.create_material_expression(m, unreal.MaterialExpressionConstant3Vector)
    expression.set_editor_property('constant', unreal.LinearColor(*colour, 1))
    unreal.MaterialEditingLibrary.connect_material_property(expression, '', unreal.MaterialProperty.MP_EMISSIVE_COLOR)
    m.set_editor_property('shading_model', unreal.MaterialShadingModel.MSM_UNLIT)
    m.set_editor_property('two_sided', True)
    ASSETS.set_metadata_tag(m, 'NCPropAttachment', MARKER)
    unreal.MaterialEditingLibrary.recompile_material(m)
    save(m)
    return m


def preview_triangles(row):
    seen, result = set(), []
    for a in row['anchors']:
        points = source_points(a)
        for tri in a['triangles']:
            polygon = [points[k] for k in tri]
            key = canonical_triangle(polygon)
            if key not in seen:
                seen.add(key)
                result.append((a['role'], polygon))
    return result


def make_preview(row, materials):
    mesh = checked_existing(preview_path(row), unreal.StaticMesh)
    if mesh:
        return mesh
    mesh = TOOLS.create_asset('SM_Contact_NCProp_'+row['name'], FOLDER+'/Preview', unreal.StaticMesh, None)
    desc = unreal.StaticMesh.create_static_mesh_description()
    groups = {}
    for role in ROLES:
        group = desc.create_polygon_group()
        desc.set_polygon_group_material_slot_name(group, role)
        groups[role] = group
    for role, points in preview_triangles(row):
        ids = []
        # Opposite winding for UE render geometry; contact data itself faces +X mathematically.
        for p in [points[0], points[2], points[1]]:
            vertex = desc.create_vertex()
            desc.set_vertex_position(vertex, unreal.Vector(*p))
            instance = desc.create_vertex_instance(vertex)
            desc.set_vertex_instance_uv(instance, unreal.Vector2D(p[0]/100, (p[1]+p[2])/100), 0)
            ids.append(instance)
        desc.create_triangle(groups[role], ids)
    mesh.set_editor_property('static_materials', [unreal.StaticMaterial(material_interface=materials[r], material_slot_name=r) for r in ROLES])
    mesh.build_from_static_mesh_descriptions([desc], False, False)
    ASSETS.set_metadata_tag(mesh, 'NCPropAttachment', MARKER)
    ASSETS.set_metadata_tag(mesh, 'Profile', profile_path(row))
    ASSETS.set_metadata_tag(mesh, 'Purpose', 'Derived contact preview; source-local cm, no offset. Runtime authority: DataAsset anchor arrays.')
    save(mesh)
    return mesh


def check_preview(row, mesh):
    source = read_source(mesh)
    expected = Counter(canonical_triangle(points) for _, points in preview_triangles(row))
    actual = Counter(canonical_triangle([source['vertices'][i] for i in t[:3]]) for t in source['triangles'])
    assert expected == actual, 'Preview differs from authoritative contact data: '+row['name']


def connection_checks(profiles):
    checks = []
    pairs = [('AC_Bracket_W88', 'BodySocket', 'AC_D_W83', 'BracketPlug', (0, 1, 0)),
             ('AC_Bracket_W88', 'BodySocket', 'AC_A_W142', 'BracketPlug', (0, 1, 0)),
             ('AC_Bracket_W138', 'BodySocket', 'AC_E_W150', 'BracketPlug', (0, 1, 0)),
             ('Sign_Board_W300', 'LanternSocket', 'Lantern_D56', 'HangerPlug', (0, 10, 0))]
    pairs += [(n, 'Top', n, 'Bottom', (0, 0, h)) for n, h in
              [('Vent_Duct_W48', 100), ('Pipe_Drain_H400', 400), ('Pipe_Bundle_H400', 400)]]
    world = unreal.Transform(location=unreal.Vector(12345, -54321, 678), rotation=unreal.Rotator(pitch=12, yaw=37, roll=-8))
    def get(p, label):
        return next(a for a in p.anchors if str(a.label) == label)
    for host, hl, guest, gl, relative in pairs:
        hp, gp = profiles[host], profiles[guest]
        ha, ga = get(hp, hl), get(gp, gl)
        result = LIB.compute_connected_transform(hp, ha.anchor_id, world, gp, ga.anchor_id)
        assert result is not None, (host, guest)
        pose, error = result
        assert error == ''
        assert close(vec(pose.translation), vec(world.transform_location(unreal.Vector(*relative))))
        for axis in (unreal.Vector(1, 0, 0), unreal.Vector(0, 0, 1)):
            assert close(vec(pose.rotation.rotate_vector(axis)), vec(world.rotation.rotate_vector(axis)))
        checks.append(dict(host=host, socket=hl, guest=guest, plug=gl, relative_translation_cm=relative, rotated_world_verified=True))
    hp, gp = profiles['AC_Bracket_W138'], profiles['AC_D_W83']
    assert LIB.are_anchors_compatible(hp, get(hp, 'BodySocket').anchor_id, gp, get(gp, 'BracketPlug').anchor_id) is None
    hp, gp = profiles['Vent_Duct_W48'], profiles['Pipe_Drain_H400']
    assert LIB.are_anchors_compatible(hp, get(hp, 'Top').anchor_id, gp, get(gp, 'Bottom').anchor_id) is None
    return checks


def make_level(rows, profiles, previews):
    if ASSETS.does_asset_exist(LEVEL):
        return
    levels = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    assert levels.new_level_from_template(LEVEL, '/Engine/Maps/Templates/Template_Default')
    for actor in actors.get_all_level_actors():
        if isinstance(actor, unreal.StaticMeshActor):
            comp = actor.get_component_by_class(unreal.StaticMeshComponent)
            mesh = comp.get_editor_property('static_mesh')
            if mesh and mesh.get_name() == 'SM_Template_Map_Floor':
                actors.destroy_actor(actor)
        if isinstance(actor, unreal.DirectionalLight):
            actor.set_actor_rotation(unreal.Rotator(pitch=-45, yaw=-110), False)
    for i, row in enumerate(rows):
        base = ((i % 5)*1700.0, (i//5)*1500.0, 150.0)
        box = row['mesh'].get_bounding_box()
        width, height, depth = box.max.x-box.min.x, box.max.z-box.min.z, box.max.y-box.min.y
        separation = max(width, 100)+100
        centre = unreal.Vector(base[0]+(box.min.x+box.max.x+separation)/2,
                               base[1]+(box.min.y+box.max.y)/2, base[2]+(box.min.z+box.max.z)/2)
        for kind, mesh, dx in [('Source', row['mesh'], 0), ('Contact', previews[row['name']], separation)]:
            actor = actors.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(base[0]+dx, base[1], base[2]))
            actor.set_actor_label('{:02d}_{}_{}'.format(i+1, kind, row['name']))
            comp = actor.get_component_by_class(unreal.StaticMeshComponent)
            comp.set_editor_property('static_mesh', mesh)
            if kind == 'Contact':
                comp.set_editor_property('cast_shadow', False)
                comp.set_collision_enabled(unreal.CollisionEnabled.NO_COLLISION)
        text = actors.spawn_actor_from_class(unreal.TextRenderActor,
                unreal.Vector(centre.x, centre.y, base[2]+box.max.z+35), unreal.Rotator(yaw=90))
        text.set_actor_label(row['name']+'_Label')
        render = text.get_editor_property('text_render')
        render.set_editor_property('text', row['name']+(' [Review wheel support]' if row['state'] != 'Ready' else ''))
        render.set_editor_property('world_size', 16)
        render.set_editor_property('horizontal_alignment', unreal.HorizTextAligment.EHTA_CENTER)
        distance = max(width+separation, (height+90)*1.78)*.5/math.tan(math.radians(27.5))*1.25+depth*.5
        eye = unreal.Vector(centre.x, centre.y+distance*.82, centre.z+distance*.57)
        camera = actors.spawn_actor_from_class(unreal.CameraActor, eye,
                     unreal.MathLibrary.find_look_at_rotation(eye, centre))
        camera.set_actor_label('Shot_'+row['name'])
        camera.get_editor_property('camera_component').set_editor_property('field_of_view', 55)
    assert levels.save_current_level()


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    unreal.AssetRegistryHelpers.get_asset_registry().scan_paths_synchronous([SOURCE], True)
    rows, profiles, previews = specs(), {}, {}
    validate = '--validate-only' in sys.argv
    audit = '--audit-only' in sys.argv
    # Complete geometry and destination preflight before writing any assets.
    for row in rows:
        check_exposure(row)
        row['mesh'] = unreal.load_asset(SOURCE+'/SM_NCProp_'+row['name'])
        assert row['mesh'], row['name']
        source = read_source(row['mesh'])
        check_source(row, source)
        row['hash'] = source['source_geometry_hash']
        profile = checked_existing(profile_path(row), unreal.CSCityAttachmentProfile)
        preview = checked_existing(preview_path(row), unreal.StaticMesh)
        if profile:
            check_profile(profile, row)
        if preview:
            check_preview(row, preview)
        if validate:
            assert profile and preview, 'Missing saved assets: '+row['name']
            profiles[row['name']], previews[row['name']] = profile, preview
        unreal.log('NCPROPATTACH preflight '+row['name'])
    if not validate and not audit:
        materials = {r:material(r) for r in ROLES}
        for row in rows:
            profiles[row['name']] = make_profile(row)
            previews[row['name']] = make_preview(row, materials)
            check_preview(row, previews[row['name']])
        make_level(rows, profiles, previews)
    checks = [] if audit else connection_checks(profiles)
    if validate:
        assert ASSETS.does_asset_exist(LEVEL)
        # Previously shipped point-anchor examples must still deserialize and validate.
        for name in ('D_F_Body', 'D_F_Mount', 'E_H_Body', 'E_H_Mount'):
            old = unreal.load_asset('/PCGPlugins/NightCity/AttachmentBatch01/DA_Attachment_AC_'+name)
            assert old and old.validate_data() == ''
    report = dict(mode='audit' if audit else 'reload' if validate else 'create', profile_count=len(rows),
                  anchor_count=sum(len(r['anchors']) for r in rows),
                  contact_triangles=sum(len(a['triangles']) for r in rows for a in r['anchors']),
                  ready=sum(r['state'] == 'Ready' for r in rows),
                  pending_review=[r['name'] for r in rows if r['state'] != 'Ready'], connections=checks,
                  level=LEVEL, assets=[dict(name=r['name'], profile=profile_path(r), preview=preview_path(r),
                    source=r['mesh'].get_path_name(), source_geometry_hash=r['hash'], state=r['state'], notes=r['notes'], anchors=r['anchors']) for r in rows])
    (OUT/(report['mode']+'.json')).write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding='utf-8')
    unreal.log('NCPROPATTACH PASSED: {} profiles, {} anchors, {} contact triangles, {} connection pairs'.format(
        report['profile_count'], report['anchor_count'], report['contact_triangles'], len(checks)))


if __name__ == '__main__':
    main()
