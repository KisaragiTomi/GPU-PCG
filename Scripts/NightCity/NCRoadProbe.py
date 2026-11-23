# -*- coding: utf-8 -*-
"""Heights across a road's edge, as drawn (CSCityGround.h): at each probe point, straight down, orthographic, scene depth, once with
only the roads shown and once with only the ground; the heights along the row and the column through the point, a pixel apart.

  UnrealEditor.exe <project> /PCGPlugins/CSRoadNet/Houses/NCSimple/L_NCBlocksHill -ExecCmds="py <this file>"

NCROADPROBE_POINTS="x,y;x,y;..." (cm) the points. Output: Saved/NCRoadProbe/<level>/probe.json: per point, per pass, the heights (cm, the
camera's height less the depth; none where nothing is drawn) along +X and +Y through it, PIXELS of them WINDOW cm apart in all.
"""
import json
import os

import unreal

PIXELS = 400
WINDOW = 800.0
HEIGHT = 20000.0
FRAMES = 4
POINTS = [tuple(float(v) for v in p.split(",")) for p in os.environ.get("NCROADPROBE_POINTS", "0,0").split(";") if p.strip()]

ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
LEVEL = world.get_name()
OUT_DIR = os.path.join(unreal.Paths.project_saved_dir(), "NCRoadProbe", LEVEL)
networks = [a for a in ACTORS.get_all_level_actors() if a.get_class().get_name() == "CSRoadNetworkActor"]
for network in networks:
    network.set_editor_property("min_free_video_memory", 0)
    network.set_editor_property("max_tiles_per_batch", 0)
    network.rebuild()
ground, roads, buildings = [], [], []
for network in networks:
    content = network.get_content()
    for component in content.get_components_by_class(unreal.PrimitiveComponent) if content else []:
        if component.get_class().get_name() == "CSGpuInstancedMeshComponent":
            (ground if component.get_name().startswith("GroundTile") else buildings).append(component)
        else:
            roads.append(component)
for actor in ACTORS.get_all_level_actors():
    if isinstance(actor, unreal.StaticMeshActor):
        actor.set_actor_hidden_in_game(True)
for component in buildings:
    component.set_visibility(False)

rt = unreal.RenderingLibrary.create_render_target2d(world, PIXELS, PIXELS, unreal.TextureRenderTargetFormat.RTF_RGBA32F, unreal.LinearColor(0, 0, 0, 1), False)
capture = ACTORS.spawn_actor_from_class(unreal.SceneCapture2D, unreal.Vector(0, 0, 0))
comp = capture.get_component_by_class(unreal.SceneCaptureComponent2D)
comp.set_editor_property("texture_target", rt)
comp.set_editor_property("capture_source", unreal.SceneCaptureSource.SCS_SCENE_DEPTH)
comp.set_editor_property("projection_type", unreal.CameraProjectionMode.ORTHOGRAPHIC)
comp.set_editor_property("ortho_width", WINDOW)
comp.set_editor_property("capture_every_frame", False)
comp.set_editor_property("capture_on_movement", False)
comp.set_editor_property("always_persist_rendering_state", True)
# Straight down, the picture's right +Y and its top +X.
DOWN = unreal.Rotator(roll=0.0, pitch=-90.0, yaw=0.0)

STATE = {"ticks": 0, "pass": 0, "index": 0, "frames": 0, "handle": None, "out": [], "mode": None}
PASSES = ("road", "ground", "both")


def show(name):
    """Only the roads, only the ground, or both; hidden for a game view (the capture's) as well."""
    for component in roads:
        component.set_visibility(name != "ground")
        component.set_hidden_in_game(name == "ground")
    for component in ground:
        component.set_visibility(name != "road")
        component.set_hidden_in_game(name == "road")


def read_lines():
    """The heights along the middle row (+Y) and the middle column (+X)."""
    middle = PIXELS // 2
    samples = None
    try:
        samples = unreal.RenderingLibrary.read_render_target_raw(world, rt, False)
    except Exception:
        samples = None
    if samples is not None and len(samples) == PIXELS * PIXELS:
        depth = lambda u, v: samples[v * PIXELS + u].r
        STATE["mode"] = "bulk"
    else:
        depth = lambda u, v: unreal.RenderingLibrary.read_render_target_raw_pixel(world, rt, u, v, False).r
        STATE["mode"] = "pixel"
    height = lambda d: None if d <= 0.0 or d > 0.99 * HEIGHT * 2 else round(HEIGHT - d, 2)
    along_y = [height(depth(u, middle)) for u in range(PIXELS)]
    # The column runs down the picture, -X; flipped so that it runs +X.
    along_x = [height(depth(middle, v)) for v in range(PIXELS - 1, -1, -1)]
    return along_x, along_y


def tick(delta):
    try:
        step()
    except Exception as error:
        unreal.log_error("NCROADPROBE failed: {}".format(error))
        unreal.unregister_slate_post_tick_callback(STATE["handle"])
        unreal.SystemLibrary.quit_editor()


def step():
    STATE["ticks"] += 1
    if STATE["ticks"] == 2:
        show(PASSES[0])
    if STATE["ticks"] < 30:
        return
    x, y = POINTS[STATE["index"]]
    if STATE["frames"] == 0:
        capture.set_actor_location_and_rotation(unreal.Vector(x, y, HEIGHT), DOWN, False, True)
    comp.capture_scene()
    STATE["frames"] += 1
    if STATE["frames"] < FRAMES:
        return
    along_x, along_y = read_lines()
    if STATE["pass"] == 0:
        STATE["out"].append({"x": x, "y": y, "step": WINDOW / PIXELS})
    STATE["out"][STATE["index"]][PASSES[STATE["pass"]]] = {"along_x": along_x, "along_y": along_y}
    STATE["frames"] = 0
    STATE["index"] += 1
    if STATE["index"] < len(POINTS):
        return
    STATE["index"] = 0
    STATE["pass"] += 1
    if STATE["pass"] < len(PASSES):
        show(PASSES[STATE["pass"]])
        STATE["ticks"] = 20
        return
    unreal.unregister_slate_post_tick_callback(STATE["handle"])
    os.makedirs(OUT_DIR, exist_ok=True)
    with open(os.path.join(OUT_DIR, "probe.json"), "w", encoding="utf-8") as f:
        json.dump({"read": STATE["mode"], "points": STATE["out"]}, f)
    ACTORS.destroy_actor(capture)
    unreal.log("NCROADPROBE done ({})".format(STATE["mode"]))
    unreal.SystemLibrary.quit_editor()


STATE["handle"] = unreal.register_slate_post_tick_callback(tick)
