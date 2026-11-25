"""Makes the road network's plot hint materials (CSCityLotHints.h, CityEditGpu wave 8 H8):

- /PCGPlugins/CSRoadNet/Editor/M_CityLotHint: added to what is drawn (the default: the order the boxes are drawn in never shows);
- /PCGPlugins/CSRoadNet/Editor/M_CityLotHintTranslucent: laid over it.

Both unlit, both sides, no depth test, for UCSGpuInstancedMeshComponent (Used with Instanced Static Meshes), their world position offset always
evaluated. Each draws a unit box ([-0.5, 0.5]^2 x [0, 1], each face's UV 0..1) that the instance rows carry onto a plot, and reads the custom
primitive data the network writes (CSCity::LotHintData, five float4s):

    HintCamera  0: the camera of the view the cursor was taken in (world cm), the radius (cm; 0: no boxes)
    HintRay     4: the ray through the cursor (unit), the fade behind what is drawn (cm)
    HintOrigin  8: where the ray starts (world cm), the edges' width (pixels)
    HintColor  12: the colour, the faces' opacity
    HintEdge   16: the edges' opacity

The vertex shader projects the ray back onto the view for the cursor's UV, reads the scene depth there for the point under the cursor, and
measures how far each box's footprint lies from it: a box past the radius, or in a view whose camera is not the cursor's (another viewport, a
capture), is folded onto its origin by its world position offset and rasterises nothing. The pixel shader draws faint faces and edges a constant
number of pixels wide, fades a box in from the radius to half of it, and fades what lies behind what is drawn by how far behind.

Run in the editor with -ExecutePythonScript=<this file> (RHI enabled: the materials compile). Every wire is checked: a pin that does not
connect fails the script rather than saving a material that compiles to the default one.
"""
import unreal

PATH = '/PCGPlugins/CSRoadNet/Editor'

TOOLS = unreal.AssetToolsHelpers.get_asset_tools()
LIB = unreal.EditorAssetLibrary
MEL = unreal.MaterialEditingLibrary


def log(text):
    unreal.log('CSLOTHINTMAT ' + text)


def expr(mat, cls, x, y, **props):
    node = MEL.create_material_expression(mat, cls, x, y)
    for key, value in props.items():
        node.set_editor_property(key, value)
    return node


def wire(a, out, b, pin):
    if not MEL.connect_material_expressions(a, out, b, pin):
        raise RuntimeError('Cannot connect {} -> {}'.format(out, pin))


def wire_any(a, out, b, pins):
    for pin in pins:
        if MEL.connect_material_expressions(a, out, b, pin):
            return pin
    raise RuntimeError('Cannot connect {} -> any of {}'.format(out, pins))


def output(a, pin, prop):
    if not MEL.connect_material_property(a, pin, prop):
        raise RuntimeError('Cannot connect material output ' + str(prop))


def custom(mat, code, typ, inputs, x, y, description):
    node = expr(mat, unreal.MaterialExpressionCustom, x, y, code=code, output_type=typ, description=description)
    values = []
    for name in inputs:
        item = unreal.CustomInput()
        item.set_editor_property('input_name', name)
        values.append(item)
    node.set_editor_property('inputs', values)
    for name, (source, pin) in inputs.items():
        wire(source, pin, node, name)
    return node


def enum(owner, *names):
    for name in names:
        if hasattr(owner, name):
            return getattr(owner, name)
    raise RuntimeError('None of {} on {}'.format(names, owner))


def setp(obj, name, value, required=True):
    try:
        obj.set_editor_property(name, value)
    except Exception as error:
        if required:
            raise
        log('left {} as it was ({})'.format(name, error))


def cpd(mat, name, index, default, x, y):
    return expr(mat, unreal.MaterialExpressionVectorParameter, x, y, parameter_name=name, default_value=default,
                use_custom_primitive_data=True, primitive_data_index=index)


# The cursor's viewport UV: the ray's start, from this view's camera, a metre along the ray, projected onto the view (translated world: the
# camera at the origin).
CURSOR_UV = r'''
float4 Clip = mul(float4(P0 + Ray.xyz * 100.0f, 1.0f), ResolvedView.TranslatedWorldToClip);
if (Clip.w <= 1.0e-4f) return float2(-1.0f, -1.0f);
float2 Ndc = Clip.xy / Clip.w;
return float2(Ndc.x * 0.5f + 0.5f, 0.5f - Ndc.y * 0.5f);
'''

# How near the box's footprint comes to the point under the cursor: 1 within half the radius, 0 past it, and 0 in a view other than the
# cursor's (its camera a metre or more from it) or with no radius. The point: along the ray from its start to where the scene depth there puts
# it. The footprint: the instance's x and y axes (scaled; the box's width and depth) about its origin (the middle of its bottom).
NEAR = r'''
if (Camera.w <= 0.0f || dot(CamDelta, CamDelta) > 10000.0f) return 0.0f;
float3 Forward = ResolvedView.ViewForward;
float Facing = dot(Ray.xyz, Forward);
if (Facing <= 1.0e-3f) return 0.0f;
float3 Q = P0 + Ray.xyz * ((Depth - dot(P0, Forward)) / Facing);
float LX = max(length(AxisX.xy), 1.0f);
float LY = max(length(AxisY.xy), 1.0f);
float2 D = Q.xy - Centre.xy;
float2 Past = max(abs(float2(dot(D, AxisX.xy) / LX, dot(D, AxisY.xy) / LY)) - 0.5f * float2(LX, LY), 0.0f);
return 1.0f - smoothstep(0.5f * Camera.w, Camera.w, length(Past));
'''

# A box not near the cursor folded onto its origin: no triangle of it rasterised.
FOLD = r'''
return Near > 0.0f ? float3(0.0f, 0.0f, 0.0f) : Fold;
'''

# Its edges: where a face's UV comes within the edges' width (pixels) of 0 or 1.
EDGE = r'''
float2 W = max(fwidth(UV), 1.0e-5f);
float2 P = min(UV, 1.0f - UV) / W;
return 1.0f - saturate(min(P.x, P.y) - Origin.w);
'''

# How strongly a pixel shows: faces and edges, the box's nearness, and how far behind what is drawn it lies (over the fade).
ALPHA = r'''
float Behind = saturate((PixelDepth - SceneDepth) / max(Ray.w, 1.0f));
return saturate(Near) * (Color.w + Edge.x * EdgeLine) * (1.0f - Behind);
'''


def build(name, additive):
    path = PATH + '/' + name
    mat = LIB.load_asset(path) if LIB.does_asset_exist(path) else TOOLS.create_asset(name, PATH, unreal.Material, unreal.MaterialFactoryNew())
    if not isinstance(mat, unreal.Material):
        raise RuntimeError('Not a material: ' + path)
    MEL.delete_all_material_expressions(mat)
    setp(mat, 'blend_mode', unreal.BlendMode.BLEND_ADDITIVE if additive else unreal.BlendMode.BLEND_TRANSLUCENT)
    setp(mat, 'shading_model', unreal.MaterialShadingModel.MSM_UNLIT)
    setp(mat, 'two_sided', True)
    setp(mat, 'disable_depth_test', True)
    setp(mat, 'used_with_instanced_static_meshes', True)
    setp(mat, 'always_evaluate_world_position_offset', True)
    setp(mat, 'enable_responsive_aa', True)
    setp(mat, 'translucency_pass', unreal.MaterialTranslucencyPass.MTP_BEFORE_DOF)
    # Reading the scene depth is refused to a translucent material that writes velocity; no fog over the hints.
    setp(mat, 'output_translucent_velocity', False, required=False)
    setp(mat, 'use_translucency_vertex_fog', False, required=False)

    camera = cpd(mat, 'HintCamera', 0, unreal.LinearColor(0.0, 0.0, 0.0, 0.0), -2200, -200)
    ray = cpd(mat, 'HintRay', 4, unreal.LinearColor(0.0, 0.0, -1.0, 500.0), -2200, 0)
    origin = cpd(mat, 'HintOrigin', 8, unreal.LinearColor(0.0, 0.0, 0.0, 1.5), -2200, 200)
    color = cpd(mat, 'HintColor', 12, unreal.LinearColor(0.2, 0.8, 1.0, 0.05), -2200, 400)
    edge = cpd(mat, 'HintEdge', 16, unreal.LinearColor(0.8, 0.0, 0.0, 0.0), -2200, 600)

    # Positions from this view's camera (large-world differences, small once taken).
    eye = expr(mat, unreal.MaterialExpressionCameraPositionWS, -2200, 800)
    instance = expr(mat, unreal.MaterialExpressionObjectPositionWS, -2200, 950)
    world = expr(mat, unreal.MaterialExpressionWorldPosition, -2200, 1100,
                 world_position_shader_offset=enum(unreal.WorldPositionIncludedOffsets, 'WPT_EXCLUDE_ALL_SHADER_OFFSETS'))
    cam_delta = expr(mat, unreal.MaterialExpressionSubtract, -1900, -100)
    wire(eye, '', cam_delta, 'A')
    wire(camera, 'RGB', cam_delta, 'B')
    start = expr(mat, unreal.MaterialExpressionSubtract, -1900, 150)
    wire(origin, 'RGB', start, 'A')
    wire(eye, '', start, 'B')
    centre = expr(mat, unreal.MaterialExpressionSubtract, -1900, 900)
    wire(instance, '', centre, 'A')
    wire(eye, '', centre, 'B')
    fold = expr(mat, unreal.MaterialExpressionSubtract, -1900, 1100)
    wire(instance, '', fold, 'A')
    wire(world, '', fold, 'B')

    # The instance's axes (in the vertex shader, local is the instance's space).
    axes = []
    for index, axis in enumerate([(1.0, 0.0, 0.0), (0.0, 1.0, 0.0)]):
        const = expr(mat, unreal.MaterialExpressionConstant3Vector, -2200, 1300 + index * 150, constant=unreal.LinearColor(axis[0], axis[1], axis[2], 0.0))
        transform = expr(mat, unreal.MaterialExpressionTransform, -1900, 1300 + index * 150,
                         transform_source_type=enum(unreal.MaterialVectorCoordTransformSource, 'TRANSFORMSOURCE_LOCAL'),
                         transform_type=enum(unreal.MaterialVectorCoordTransform, 'TRANSFORM_WORLD'))
        wire(const, '', transform, '')
        axes.append(transform)

    cursor_uv = custom(mat, CURSOR_UV, unreal.CustomMaterialOutputType.CMOT_FLOAT2, {'P0': (start, ''), 'Ray': (ray, 'RGBA')}, -1600, 150, 'Cursor UV')
    depth = expr(mat, unreal.MaterialExpressionSceneDepth, -1350, 150,
                 input_mode=enum(unreal.MaterialSceneAttributeInputMode, 'COORDINATES', 'COORDINATE'))
    wire_any(cursor_uv, '', depth, ['', 'UVs', 'Input', 'Coordinates'])
    near = custom(mat, NEAR, unreal.CustomMaterialOutputType.CMOT_FLOAT1,
                  {'Camera': (camera, 'RGBA'), 'Ray': (ray, 'RGBA'), 'CamDelta': (cam_delta, ''), 'P0': (start, ''), 'Depth': (depth, ''),
                   'Centre': (centre, ''), 'AxisX': (axes[0], ''), 'AxisY': (axes[1], '')}, -1100, 300, 'Near the cursor')
    folded = custom(mat, FOLD, unreal.CustomMaterialOutputType.CMOT_FLOAT3, {'Near': (near, ''), 'Fold': (fold, '')}, -800, 900, 'Fold far boxes')
    output(folded, '', unreal.MaterialProperty.MP_WORLD_POSITION_OFFSET)
    near_ps = expr(mat, unreal.MaterialExpressionVertexInterpolator, -800, 300)
    wire_any(near, '', near_ps, ['', 'VS'])

    uv = expr(mat, unreal.MaterialExpressionTextureCoordinate, -1100, 600, coordinate_index=0)
    edge_line = custom(mat, EDGE, unreal.CustomMaterialOutputType.CMOT_FLOAT1, {'UV': (uv, ''), 'Origin': (origin, 'RGBA')}, -800, 600, 'Edges')
    pixel_depth = expr(mat, unreal.MaterialExpressionPixelDepth, -800, 750)
    scene_depth = expr(mat, unreal.MaterialExpressionSceneDepth, -800, 850)
    alpha = custom(mat, ALPHA, unreal.CustomMaterialOutputType.CMOT_FLOAT1,
                   {'Near': (near_ps, ''), 'EdgeLine': (edge_line, ''), 'PixelDepth': (pixel_depth, ''), 'SceneDepth': (scene_depth, ''),
                    'Ray': (ray, 'RGBA'), 'Color': (color, 'RGBA'), 'Edge': (edge, 'RGBA')}, -500, 500, 'Opacity')

    # What is shown: the colour (times the opacity when added), its brightness kept from the exposure (the eye adaptation undone).
    if additive:
        light = expr(mat, unreal.MaterialExpressionMultiply, -250, 300)
        wire(color, 'RGB', light, 'A')
        wire(alpha, '', light, 'B')
    else:
        light = color
    exposure = expr(mat, unreal.MaterialExpressionEyeAdaptationInverse, 0, 300)
    try:
        pin = wire_any(light, '' if additive else 'RGB', exposure, ['LightValue', 'LightValueInput', 'Light Value', ''])
        log('{}: eye adaptation undone through pin "{}"'.format(name, pin))
        output(exposure, '', unreal.MaterialProperty.MP_EMISSIVE_COLOR)
    except RuntimeError as error:
        log('{}: the eye adaptation left in ({})'.format(name, error))
        MEL.delete_material_expression(mat, exposure)
        output(light, '' if additive else 'RGB', unreal.MaterialProperty.MP_EMISSIVE_COLOR)
    if not additive:
        output(alpha, '', unreal.MaterialProperty.MP_OPACITY)

    MEL.recompile_material(mat)
    if not LIB.save_loaded_asset(mat, only_if_is_dirty=False):
        raise RuntimeError('Save failed ' + path)
    log('saved ' + path)


def main():
    build('M_CityLotHint', True)
    build('M_CityLotHintTranslucent', False)


try:
    main()
except Exception as error:
    unreal.log_error('CSLOTHINTMAT failed: {}'.format(error))
