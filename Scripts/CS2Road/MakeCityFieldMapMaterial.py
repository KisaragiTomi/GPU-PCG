"""Makes the material the city field's map preview draws a terrace stroke's edges in (CityEditGpu G4; ACSCityFieldActor::UpdateMapPreview,
CSCityFieldGpu.h's CollectMapPreview, CSCityFieldMap.usf):

- /PCGPlugins/CSRoadNet/Editor/M_CityFieldMap: unlit, translucent, two-sided, drawn over everything (no depth test), as the map's own
  lines are. Its colour is a vector parameter named Color, which the map's proxy sets for each draw (FColoredMaterialRenderProxy, as it
  colours the engine's debug mesh material for the map's tiles and the preview's fills): emissive its red, green and blue, opacity its alpha.
  Without it the edges are drawn in the tiles' material.

Run in the editor with -ExecutePythonScript=<this file> (RHI enabled: the material compiles). Checks every connection it makes
(the editing library returns False on a wrong pin name and saves the material broken).
"""
import unreal

PATH = '/PCGPlugins/CSRoadNet/Editor'
NAME = 'M_CityFieldMap'

TOOLS = unreal.AssetToolsHelpers.get_asset_tools()
LIB = unreal.EditorAssetLibrary
MEL = unreal.MaterialEditingLibrary


def log(text):
    unreal.log('CITYFIELDMAPMAT ' + text)


def expr(mat, cls, x, y, **props):
    node = MEL.create_material_expression(mat, cls, x, y)
    for key, value in props.items():
        node.set_editor_property(key, value)
    return node


def output(a, pin, prop):
    if not MEL.connect_material_property(a, pin, prop):
        raise RuntimeError('Cannot connect material output ' + str(prop))


def build():
    path = PATH + '/' + NAME
    mat = LIB.load_asset(path) if LIB.does_asset_exist(path) else TOOLS.create_asset(NAME, PATH, unreal.Material, unreal.MaterialFactoryNew())
    if not isinstance(mat, unreal.Material):
        raise RuntimeError('Could not make ' + path)
    MEL.delete_all_material_expressions(mat)
    mat.set_editor_property('blend_mode', unreal.BlendMode.BLEND_TRANSLUCENT)
    mat.set_editor_property('shading_model', unreal.MaterialShadingModel.MSM_UNLIT)
    mat.set_editor_property('two_sided', True)
    mat.set_editor_property('disable_depth_test', True)
    mat.set_editor_property('translucency_pass', unreal.MaterialTranslucencyPass.MTP_BEFORE_DOF)
    mat.set_editor_property('used_with_instanced_static_meshes', False)

    # The parameter's first output is its red, green and blue; 'A' its alpha.
    color = expr(mat, unreal.MaterialExpressionVectorParameter, -400, 0, parameter_name='Color', default_value=unreal.LinearColor(1.0, 1.0, 1.0, 1.0))
    output(color, '', unreal.MaterialProperty.MP_EMISSIVE_COLOR)
    output(color, 'A', unreal.MaterialProperty.MP_OPACITY)

    MEL.recompile_material(mat)
    if not LIB.save_loaded_asset(mat, only_if_is_dirty=False):
        raise RuntimeError('Save failed ' + path)
    names = [str(n) for n in MEL.get_vector_parameter_names(mat)]
    if 'Color' not in names:
        raise RuntimeError('No Color parameter on ' + path + ': ' + ', '.join(names))
    log('saved ' + path)


try:
    build()
except Exception as error:
    unreal.log_error('CITYFIELDMAPMAT failed: {}'.format(error))
