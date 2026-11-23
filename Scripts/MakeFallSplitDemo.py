# -*- coding: utf-8 -*-
"""建 /Game/ClothSplitDemo/L_FallSplitDemo：Quinn 播 Mage_GroundSlam_RM，身体按带状分块碎成布条。

    UnrealEditor-Cmd.exe <工程> -ExecutePythonScript=<本文件> -unattended -RenderOffscreen

Houdini 场景 AnimationFallSplit 的 UE 移植（CSClothBandSplit.h）。Houdini 那边的角色与动画本来就是从这个工程
导出去的（geo/Mage_GroundSlam_RM.FBX、UE5_Character.bgeo.sc），所以这里直接用第三人称模板的小白人：
/Game/Characters/Mannequins 下的 SKM_Quinn 与 Mage_GroundSlam_RM。资产属于工程，关卡也就放在工程里，不进插件。

放开与身体的节奏照用户记得的 Houdini 爆开效果：只用起身那一段，人蹲着、一直不动、收缩时才站起来（2026-11-11 / 11-12）。
这里在动画里采样头的高度：蹲着的平台末尾（站起来之前头最低的那一刻）是开始起身，头回到站姿 3 cm 以内是站直
（ACSClothSplitActor 的 HoldPoseTime / StandUpEndTime）；角色从开始起身的那一刻起播、停住，放开后第 100 帧（录像帧）起身，
5.4 s 播完（bStartOnHoldPose / StandUpStartTime / StandUpSeconds 在 actor 构造里）。角色与布料是两段动画，布料收回的节奏
（圆罩胀满就旋起来、接着收，2026-11-13）不带动角色。
条带材质仿 Houdini 渲染（CharVellumOFFix）：深蓝、偏金属、菲涅尔边缘发光。材质已在就沿用。

切分事先烘好（Houdini 也是先切、再用 primuv 挂到动画角色上）：1 cm 均匀重网格（remesh2）+ 切条带，每段条带再按
放开正负号切成两截、用胶粘住（Split.bSplitHalves，actor 默认开；放开后 1.2–1.8 s 断开；绕身体闭合的环烘进一条先断的
切口，斜跨三分之一的周长（Split.RingCutSpan），录像第 53 帧（放开后 23/60 s）开口；
圆罩第 65 帧胀满就开始旋、开始收，收回的末尾按 Houdini 实际的绳长停在身体外那一层打圈、第 190 帧前后贴回身上
（近约束段，2026-11-15），这些时刻在 actor 的构造里），并带上沿条带的坐标
（ReturnTowDelay > 0 时收回先从一端拽，演示默认整段一起收），存成
/Game/ClothSplitDemo/SM_Quinn_Split 并设成 BakedSplit，运行时只读它。已有同名关卡就只重烘这一步并存盘；
要整个重建先删掉关卡。
"""
import math

import unreal

FOLDER = "/Game/ClothSplitDemo"
LEVEL = FOLDER + "/L_FallSplitDemo"
STRIPS = FOLDER + "/M_FallSplitStrips"
BAKED = FOLDER + "/SM_Quinn_Split"
REMESH_CM = 1.0                # Houdini remesh2 的 targetsize 0.01 m
TEMPLATE = "/Engine/Maps/Templates/Template_Default"
CHARACTER = "/Game/Characters/Mannequins/Meshes/SKM_Quinn"
ANIMATION = "/Game/Characters/Mannequins/Animations/Quinn/Mage_GroundSlam_RM"
HEAD_CHAIN = ["head", "neck_02", "neck_01", "spine_05", "spine_04", "spine_03", "spine_02", "spine_01", "pelvis", "root"]
NEVER = unreal.PropertyAccessChangeNotifyMode.NEVER

ASSETS = unreal.EditorAssetLibrary
TOOLS = unreal.AssetToolsHelpers.get_asset_tools()
EDIT = unreal.MaterialEditingLibrary
ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
LEVELS = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)

EYE = (420.0, -250.0, 190.0)   # 视口机位（相对地板顶面）
AIM = (0.0, 0.0, 95.0)


def log(text):
    unreal.log("FALLSPLIT " + text)


def look_at(eye, aim):
    """⚠️ unreal.Rotator 的位置参数序是 (roll, pitch, yaw)，只用关键字参数。"""
    dx, dy, dz = aim.x - eye.x, aim.y - eye.y, aim.z - eye.z
    return unreal.Rotator(roll=0.0, pitch=math.degrees(math.atan2(dz, max(math.hypot(dx, dy), 1e-3))),
                          yaw=math.degrees(math.atan2(dy, dx)))


def strips_material():
    if ASSETS.does_asset_exist(STRIPS):
        return ASSETS.load_asset(STRIPS)
    material = TOOLS.create_asset("M_FallSplitStrips", FOLDER, unreal.Material, unreal.MaterialFactoryNew())

    def node(cls, x, y, **properties):
        expression = EDIT.create_material_expression(material, cls, x, y)
        for name, value in properties.items():
            expression.set_editor_property(name, value)
        return expression

    base = node(unreal.MaterialExpressionConstant3Vector, -500, -200, constant=unreal.LinearColor(0.012, 0.014, 0.06, 1.0))
    metallic = node(unreal.MaterialExpressionConstant, -500, 0, r=0.6)
    rough = node(unreal.MaterialExpressionConstant, -500, 100, r=0.25)
    fresnel = node(unreal.MaterialExpressionFresnel, -700, 300, exponent=3.0)
    rim = node(unreal.MaterialExpressionConstant3Vector, -700, 450, constant=unreal.LinearColor(0.3, 0.4, 2.4, 1.0))
    glow = node(unreal.MaterialExpressionMultiply, -500, 300)
    EDIT.connect_material_expressions(fresnel, "", glow, "A")
    EDIT.connect_material_expressions(rim, "", glow, "B")
    EDIT.connect_material_property(base, "", unreal.MaterialProperty.MP_BASE_COLOR)
    EDIT.connect_material_property(metallic, "", unreal.MaterialProperty.MP_METALLIC)
    EDIT.connect_material_property(rough, "", unreal.MaterialProperty.MP_ROUGHNESS)
    EDIT.connect_material_property(glow, "", unreal.MaterialProperty.MP_EMISSIVE_COLOR)
    EDIT.recompile_material(material)
    ASSETS.save_loaded_asset(material, False)
    return material


def play_length(animation):
    for getter in (lambda: animation.get_play_length(), lambda: unreal.AnimationLibrary.get_sequence_length(animation)):
        try:
            return float(getter())
        except Exception:  # noqa: BLE001 - 引擎版本之间这两个接口有一个就行
            pass
    return 3.0


def head_height(animation, time):
    """头在组件空间里的高度：沿骨骼链把局部变换乘起来（root → head）。"""
    xf = unreal.Transform()
    for name in reversed(HEAD_CHAIN):
        xf = unreal.AnimationLibrary.get_bone_pose_for_time(animation, name, time, False).multiply(xf)
    return xf.translation.z


def slam_timing(animation):
    """(动画长度, 放开, 停住, 站直) 秒：头砸到最低的那一刻放开；之后头最低的平台末尾（开始站起来之前的那个低点）停住；
    站起来以后头回到站姿 3 cm 以内算站直。取不到骨骼时退回：放开在 40%，停在放开处，站直在末尾。"""
    length = play_length(animation)
    steps = int(length * 60.0)
    try:
        heights = [(length * i / steps, head_height(animation, length * i / steps)) for i in range(steps + 1)]
    except Exception:  # noqa: BLE001 - 骨骼名不对、接口变了都按退路走
        return length, length * 0.4, -1.0, -1.0
    stand = heights[-1][1]
    low = min(range(len(heights)), key=lambda i: heights[i][1])
    rise = next((i for i in range(low, len(heights)) if heights[i][1] > heights[low][1] + 0.25 * (stand - heights[low][1])),
                len(heights) - 1)
    hold = rise   # 从开始站起来的地方往回走到平台上最后那个低点
    while hold > low and heights[hold - 1][1] <= heights[hold][1]:
        hold -= 1
    up = next((i for i in range(rise, len(heights)) if heights[i][1] >= stand - 3.0), len(heights) - 1)
    release, hold_t, stand_t = heights[low][0], heights[hold][0], heights[up][0]
    log("animation {:.2f} s: head lowest {:.0f} cm at {:.2f} s (release), crouch held at {:.2f} s, standing again at {:.2f} s".format(
        length, heights[low][1], release, hold_t, stand_t))
    return length, release, hold_t, stand_t


# 与 ACSClothSplitActor 构造里的一致：角色从开始起身的那一刻起播（bStartOnHoldPose）、一直不动，放开后 70/60 s（录像第
# 100 帧）起身，5.4 s 匀速播完（StandUpSeconds；就是原先「收回段 1.8 s 走完时播到三分之一」的速度）。
RELEASE_DELAY = 0.5          # 放开前停 0.5 s（录像从放开前 0.5 s 起录）；不播砸地那段了，放开不必等到砸到最低
STAND_UP_START, STAND_UP_SECONDS = 70.0 / 60.0, 5.4


def apply_timing(split, length, release, hold, stand):
    """停住（开始起身）、站直写进关卡里的 actor；放开后留足条带飞散、停住、收回、慢慢站起来的时间再从头来。"""
    split.set_editor_property("hold_pose_until_return", True, notify_mode=NEVER)
    split.set_editor_property("hold_pose_time", hold, notify_mode=NEVER)
    split.set_editor_property("stand_up_end_time", stand, notify_mode=NEVER)
    stood_up = STAND_UP_START + STAND_UP_SECONDS
    split.set_editor_property("loop_period", RELEASE_DELAY + stood_up + 0.5, notify_mode=NEVER)
    split.get_editor_property("cloth_component").set_editor_property("release_delay", RELEASE_DELAY, notify_mode=NEVER)
    log("timing: start on the stand-up pose {:.2f} s, release after {:.1f} s, stand up from {:.2f} s after release "
        "(upright at {:.2f} s), loop {:.2f} s".format(hold, RELEASE_DELAY, STAND_UP_START, stood_up, RELEASE_DELAY + stood_up + 0.5))


def bake(split):
    """重网格 + 切分烘成 StaticMesh（存盘），设成 BakedSplit 后按它重建一次。"""
    split.set_editor_property("remesh_edge_length", REMESH_CM, notify_mode=NEVER)
    mesh = split.bake_split_to_asset(BAKED, True)
    if not mesh:
        unreal.log_error("FALLSPLIT baking {} failed".format(BAKED))
        return False
    split.restart()
    log("baked {} at {:.1f} cm: {} bands, {} pieces, {} particles".format(
        BAKED, REMESH_CM, split.get_num_bands(), split.get_num_pieces(),
        split.get_editor_property("cloth_component").get_particle_count()))
    return True


def rebake():
    """关卡已在：重算放开 / 停住 / 站直，重烘切分并存盘。"""
    LEVELS.load_level(LEVEL)
    splits = [a for a in ACTORS.get_all_level_actors() if isinstance(a, unreal.CSClothSplitActor)]
    if len(splits) != 1:
        unreal.log_error("FALLSPLIT expected one split actor in {}, found {}".format(LEVEL, len(splits)))
        return
    animation = splits[0].get_editor_property("animation")
    if animation:
        apply_timing(splits[0], *slam_timing(animation))
    if bake(splits[0]) and LEVELS.save_current_level():
        log("saved " + LEVEL)


def build():
    character = unreal.load_asset(CHARACTER)
    animation = unreal.load_asset(ANIMATION)
    if not character or not animation:
        unreal.log_error("FALLSPLIT needs {} and {} (third person template mannequin)".format(CHARACTER, ANIMATION))
        return
    material = strips_material()
    EDIT.get_statistics(material)   # FinishCompilation：打开就是条带材质而不是默认材质
    length, release, hold, stand = slam_timing(animation)

    if not LEVELS.new_level_from_template(LEVEL, TEMPLATE):
        unreal.log_error("FALLSPLIT could not create {} from {}".format(LEVEL, TEMPLATE))
        return
    floor_z = 0.0
    for actor in ACTORS.get_all_level_actors():
        if isinstance(actor, unreal.DirectionalLight):
            actor.set_actor_rotation(unreal.Rotator(roll=0.0, pitch=-35.0, yaw=200.0), False)
        elif isinstance(actor, unreal.StaticMeshActor):
            mesh = actor.static_mesh_component.get_editor_property("static_mesh")
            if mesh and mesh.get_name() == "SM_Template_Map_Floor":
                origin, extent = actor.get_actor_bounds(False)
                floor_z = origin.z + extent.z

    split = ACTORS.spawn_actor_from_class(unreal.CSClothSplitActor, unreal.Vector(0.0, 0.0, floor_z), unreal.Rotator(yaw=-90.0))
    split.set_actor_label("FallSplit_Quinn")
    split.get_editor_property("body").set_skeletal_mesh_asset(character)
    split.set_editor_property("animation", animation, notify_mode=NEVER)
    split.set_editor_property("material", material, notify_mode=NEVER)
    apply_timing(split, length, release, hold, stand)
    if not bake(split):
        return
    cloth = split.get_editor_property("cloth_component")
    log("{} bands, {} pieces, simulating = {}, release at {:.2f} s, loop {:.1f} s".format(
        split.get_num_bands(), split.get_num_pieces(), cloth.is_simulation_ready(), release,
        split.get_editor_property("loop_period")))

    if not LEVELS.save_current_level():
        unreal.log_error("FALLSPLIT could not save " + LEVEL)
        return
    log("saved " + LEVEL)
    eye = unreal.Vector(EYE[0], EYE[1], floor_z + EYE[2])
    aim = unreal.Vector(AIM[0], AIM[1], floor_z + AIM[2])
    unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).set_level_viewport_camera_info(eye, look_at(eye, aim))


if ASSETS.does_asset_exist(LEVEL):
    rebake()
else:
    build()
