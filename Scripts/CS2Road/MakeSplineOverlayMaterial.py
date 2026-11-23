"""Build the depth-independent vertex-color material used by the road editor UI."""
import unreal


def build():
    path = "/PCGPlugins/CSRoadNet/Editor"
    name = "M_RoadSplineOverlay"
    material = unreal.load_asset(path + "/" + name)
    if material is None:
        material = unreal.AssetToolsHelpers.get_asset_tools().create_asset(name, path, unreal.Material, unreal.MaterialFactoryNew())
    if not isinstance(material, unreal.Material):
        raise RuntimeError("Road spline overlay material could not be created")
    material.set_editor_property("blend_mode", unreal.BlendMode.BLEND_TRANSLUCENT)
    material.set_editor_property("shading_model", unreal.MaterialShadingModel.MSM_UNLIT)
    material.set_editor_property("disable_depth_test", True)
    material.set_editor_property("enable_responsive_aa", True)
    material.set_editor_property("two_sided", False)
    material.set_editor_property("translucency_pass", unreal.MaterialTranslucencyPass.MTP_BEFORE_DOF)
    edit = unreal.MaterialEditingLibrary
    edit.delete_all_material_expressions(material)
    color = edit.create_material_expression(material, unreal.MaterialExpressionVertexColor, -300, 0)
    if not edit.connect_material_property(color, "", unreal.MaterialProperty.MP_EMISSIVE_COLOR):
        raise RuntimeError("Could not connect the vertex color to the overlay")
    opacity = edit.create_material_expression(material, unreal.MaterialExpressionConstant, -300, 180)
    opacity.set_editor_property("r", 1.0)
    edit.connect_material_property(opacity, "", unreal.MaterialProperty.MP_OPACITY)
    edit.recompile_material(material)
    unreal.EditorAssetLibrary.save_loaded_asset(material)
    print("Road spline overlay material saved: " + material.get_path_name())
    return material


if __name__ == "__main__":
    build()
