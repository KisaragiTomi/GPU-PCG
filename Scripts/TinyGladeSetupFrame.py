# -*- coding: utf-8 -*-
"""
给演示关卡的房子接上门框砖 —— 用 Tiny Glade 提取出来的那块 brick。

TG 整个游戏只有一块砖网格（/PCGPlugins/HouseTest/TinyGladeAsset/Meshes/brick），是个 **100³ 的居中单位立方体**，
尺寸全靠逐实例非均匀缩放（逆向报告 §1.4「Affine3Packed transform，非均匀缩放 = 砖尺寸」）。
所以这里给的是"想要多大"，不是"选哪块"。
"""
import runpy
from pathlib import Path
import unreal

PKG = "/PCGPlugins/HouseTest"
BRICK = "/PCGPlugins/HouseTest/TinyGladeAsset/Meshes/brick"
MEL = unreal.MaterialEditingLibrary
TOOLS = unreal.AssetToolsHelpers.get_asset_tools()

brick = unreal.EditorAssetLibrary.load_asset(BRICK)
if not brick:
    unreal.log_error("FRAME SETUP FAILED: no brick at %s" % BRICK)
    raise SystemExit
size = brick.get_bounding_box().max - brick.get_bounding_box().min
unreal.log("FRAME brick mesh %s size=(%.1f, %.1f, %.1f)" % (brick.get_name(), size.x, size.y, size.z))

# ---- 砖材质。GPU 实例化那条 VF 必须勾 "Used with Instanced Static Meshes"，
#      否则材质在实例路径上不编译，砖会整批画成默认棋盘格。----
builder = Path(unreal.Paths.project_dir()) / 'Plugins/PCGPlugins/Scripts/TinyGladeMakeBrickMaterial.py'
mat = runpy.run_path(str(builder))['build']()

FRAME_PROPS = (
    ("FrameBrickMesh", brick),
    ("FrameMaterial", mat),
    ("bFrameEnabled", True),
    # 数值（尺寸、间距、概率、种子）以 BP_TinyGladeHouse 里存的为准（用户 2026-11-18 裁定），本脚本只接资产引用与开关，重跑不会把旧数值钉回去。
)

bp = unreal.EditorAssetLibrary.load_asset("%s/BP_TinyGladeHouse" % PKG)
if bp:
    cdo = unreal.get_default_object(bp.generated_class())
    for name, value in FRAME_PROPS:
        cdo.set_editor_property(name, value)
    unreal.EditorAssetLibrary.save_loaded_asset(bp)
    unreal.log("FRAME assigned to BP CDO")

unreal.EditorLoadingAndSavingUtils.load_map("%s/L_HouseGroundDemo" % PKG)
A = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
count = 0
for a in A.get_all_level_actors():
    if "House" not in a.get_class().get_name():
        continue
    # 实测陷阱：CDO 的默认值不传播到已存在的实例，实例上必须再写一份。
    for name, value in FRAME_PROPS:
        a.set_editor_property(name, value)
    a.call_method("RebuildHouse")
    unreal.log("FRAME %s bricks=%d openings=%d" % (a.get_actor_label(), a.get_frame_brick_count(), a.get_opening_count()))
    count += 1
unreal.EditorLoadingAndSavingUtils.save_current_level()
unreal.log("FRAME SETUP DONE (%d houses)" % count)
