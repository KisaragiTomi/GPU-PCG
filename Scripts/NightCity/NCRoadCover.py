# -*- coding: utf-8 -*-
"""Where the network's ground stands over its roads (CSCityGround.h). Straight down, orthographic, base colour only (no light, no
shadow), square by square over the network: once with the ground hidden (the roads as they are), once with it shown, each of its slots in a
colour of its own; the buildings hidden both times. A pixel the roads have in the first and a slot's colour takes in the second is ground
over a road. NCRoadCoverReport.py reads the pairs.

  UnrealEditor.exe <project> /PCGPlugins/CSRoadNet/Houses/NCSimple/L_NCBlocksHill -ExecCmds="py <this file>"

Needs the real editor (in UnrealEditor-Cmd the captures come out black). Nothing is saved.

Output: Saved/NCRoadCover/<level>: road_<i>_<j>.png, both_<i>_<j>.png and squares.json (each square's middle and size, the slots' colours).
NCROADCOVER_SQUARE (cm, default 4000) and NCROADCOVER_PIXELS (default 1600) set the squares; NCROADCOVER_BOX="x0,y0,x1,y1" (cm) the area,
else the network's roads' box.
"""
import json
import os

import unreal

PIXELS = int(os.environ.get("NCROADCOVER_PIXELS", "1600"))
SQUARE = float(os.environ.get("NCROADCOVER_SQUARE", "4000"))
FRAMES = 4
# The slots' colours, by module (linear base colour); anything else of the ground's grey.
COLOURS = {
    "SM_NC_Slab_W300": (1.0, 0.0, 0.0),
    "SM_NC_RetainWall_W300_H100": (0.0, 1.0, 0.0),
    "SM_NC_TerraceWall_W300_H200": (0.0, 0.0, 1.0),
    "SM_NC_PathSlab_W300": (1.0, 1.0, 0.0),
    "SM_NC_TerraceStair_W300_D150_H75": (0.0, 1.0, 1.0),
    "SM_NC_Planter_W300_D150": (1.0, 0.0, 1.0),
    "SM_NC_PlanterTree_W200": (1.0, 0.5, 0.0),
    "SM_NC_CartShop_W240": (0.5, 0.0, 1.0),
    "SM_NC_CartShop_W300": (0.0, 0.5, 1.0),
}
OTHER = (0.5, 0.5, 0.5)

ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
LEVEL = world.get_name()
OUT_DIR = os.path.join(unreal.Paths.project_saved_dir(), "NCRoadCover", LEVEL)
networks = [a for a in ACTORS.get_all_level_actors() if a.get_class().get_name() == "CSRoadNetworkActor"]
for network in networks:
    # The network does not tick in a background editor; all of it in one go (the ground waits for the buildings).
    network.set_editor_property("min_free_video_memory", 0)
    network.set_editor_property("max_tiles_per_batch", 0)
    network.rebuild()

# The network's own components: its ground (by module), and the rest (its buildings) to hide.
ground = []
buildings = []
roads = []
contents = []
for network in networks:
    content = network.get_content()
    if not content:
        continue
    contents.append(content)
    for component in content.get_components_by_class(unreal.PrimitiveComponent):
        if component.get_class().get_name() == "CSGpuInstancedMeshComponent":
            if component.get_name().startswith("GroundTile"):
                mesh = component.get_editor_property("base_mesh")
                ground.append((component, mesh.get_name() if mesh else "?"))
            else:
                buildings.append(component)
        else:
            roads.append(component)
# What else the level draws out of the captures (they draw as a game view): meshes and city buildings or streets. The network's generators
# (splines, paths, the field) draw nothing in a game view and are left alone, so that nothing of theirs asks for a rebuild.
classes = {}
for actor in ACTORS.get_all_level_actors():
    name = actor.get_class().get_name()
    classes[name] = classes.get(name, 0) + 1
    if isinstance(actor, unreal.StaticMeshActor) or "Building" in name or "Street" in name:
        actor.set_actor_hidden_in_game(True)
unreal.log("NCROADCOVER actors: " + json.dumps(classes))
for component in buildings:
    component.set_visibility(False)

# The squares: over the given box, else over the roads' (the road components' bounds), a little past it.
box = os.environ.get("NCROADCOVER_BOX")
if box:
    x0, y0, x1, y1 = [float(v) for v in box.split(",")]
else:
    x0 = y0 = 1e12
    x1 = y1 = -1e12
    for component in roads:
        origin, extent, _ = unreal.SystemLibrary.get_component_bounds(component)
        if extent.x > 1e6:
            continue
        x0, y0 = min(x0, origin.x - extent.x), min(y0, origin.y - extent.y)
        x1, y1 = max(x1, origin.x + extent.x), max(y1, origin.y + extent.y)
    x0, y0, x1, y1 = x0 - 200.0, y0 - 200.0, x1 + 200.0, y1 + 200.0
nx = max(1, int((x1 - x0) / SQUARE + 0.999))
ny = max(1, int((y1 - y0) / SQUARE + 0.999))
squares = [(i, j, x0 + (i + 0.5) * SQUARE, y0 + (j + 0.5) * SQUARE) for j in range(ny) for i in range(nx)]
unreal.log("NCROADCOVER {} ground components, {} roads, {} buildings hidden; {} x {} squares of {:.0f} cm over ({:.0f}, {:.0f}) - ({:.0f}, {:.0f})".format(
    len(ground), len(roads), len(buildings), nx, ny, SQUARE, x0, y0, x1, y1))

rt = unreal.RenderingLibrary.create_render_target2d(world, PIXELS, PIXELS, unreal.TextureRenderTargetFormat.RTF_RGBA8, unreal.LinearColor(0, 0, 0, 1), False)
capture = ACTORS.spawn_actor_from_class(unreal.SceneCapture2D, unreal.Vector(0, 0, 0))
comp = capture.get_component_by_class(unreal.SceneCaptureComponent2D)
comp.set_editor_property("texture_target", rt)
comp.set_editor_property("capture_source", unreal.SceneCaptureSource.SCS_BASE_COLOR)
comp.set_editor_property("projection_type", unreal.CameraProjectionMode.ORTHOGRAPHIC)
comp.set_editor_property("ortho_width", SQUARE)
comp.set_editor_property("capture_every_frame", False)
comp.set_editor_property("capture_on_movement", False)
comp.set_editor_property("always_persist_rendering_state", True)
HEIGHT = 20000.0
# Straight down, the picture's right the world's +Y and its top +X: pixel (u, v) is at x = cx + (H/2 - v) * s, y = cy + (u - W/2) * s.
DOWN = unreal.Rotator(roll=0.0, pitch=-90.0, yaw=0.0)

STATE = {"ticks": 0, "pass": "road", "index": -1, "frames": 0, "handle": None}


def tint():
    """The ground shown, each slot in its colour."""
    made = {}
    base = unreal.load_asset("/PCGPlugins/CSRoadNet/Houses/Facade/M_FacadeKit")
    for component, mesh in ground:
        if mesh not in made:
            material = unreal.MaterialLibrary.create_dynamic_material_instance(world, base)
            colour = COLOURS.get(mesh, OTHER)
            material.set_vector_parameter_value("Colour", unreal.LinearColor(colour[0], colour[1], colour[2], 1.0))
            made[mesh] = material
        component.set_instance_material(made[mesh])
        component.set_visibility(True)


def begin(index):
    i, j, cx, cy = squares[index]
    capture.set_actor_location_and_rotation(unreal.Vector(cx, cy, HEIGHT), DOWN, False, True)
    STATE["index"] = index
    STATE["frames"] = 0


def finish():
    unreal.unregister_slate_post_tick_callback(STATE["handle"])
    with open(os.path.join(OUT_DIR, "squares.json"), "w", encoding="utf-8") as f:
        json.dump({"pixels": PIXELS, "square": SQUARE, "squares": [{"i": i, "j": j, "x": cx, "y": cy} for i, j, cx, cy in squares],
                   "colours": COLOURS, "other": OTHER}, f, indent=1)
    ACTORS.destroy_actor(capture)
    unreal.log("NCROADCOVER done")
    unreal.SystemLibrary.quit_editor()


def tick(delta):
    # Anything going wrong ends it: a callback that raises every tick never quits the editor.
    try:
        step()
    except Exception as error:
        unreal.log_error("NCROADCOVER failed: {}".format(error))
        unreal.unregister_slate_post_tick_callback(STATE["handle"])
        unreal.SystemLibrary.quit_editor()


def step():
    STATE["ticks"] += 1
    if STATE["ticks"] == 2:
        for component, mesh in ground:
            component.set_visibility(False)
    # Let the proxies and the GPU writes settle first.
    if STATE["ticks"] < 40:
        return
    if STATE["index"] < 0:
        os.makedirs(OUT_DIR, exist_ok=True)
        begin(0)
    comp.capture_scene()
    STATE["frames"] += 1
    if STATE["frames"] < FRAMES:
        return
    i, j, cx, cy = squares[STATE["index"]]
    unreal.RenderingLibrary.export_render_target(world, rt, OUT_DIR, "{}_{}_{}.png".format(STATE["pass"], i, j))
    if STATE["index"] + 1 < len(squares):
        begin(STATE["index"] + 1)
    elif STATE["pass"] == "road":
        STATE["pass"] = "both"
        tint()
        # A few ticks for the tinted proxies.
        STATE["ticks"] = 30
        STATE["index"] = -1
    else:
        finish()


STATE["handle"] = unreal.register_slate_post_tick_callback(tick)
