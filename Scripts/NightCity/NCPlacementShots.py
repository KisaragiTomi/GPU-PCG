# -*- coding: utf-8 -*-
"""One shot from each camera of the open level whose label starts with Shot_: L_NCSimplePlacement (MakeNCSimpleModules.py,
the facade modules with their placement areas laid over them in their kinds' colours) or L_NCFacadeAttachments
(MakeNCFacadeAttachments.py, buildings with their air conditioners and signs).

  UnrealEditor.exe <project> /PCGPlugins/CSRoadNet/Houses/NCSimple/Placement/L_NCSimplePlacement -ExecCmds="py <this file>"

Needs the real editor (in UnrealEditor-Cmd the captures come out black). Nothing is saved.

Output: Saved/NCPlacementShots/<level>, <camera label>.png.
"""
import os

import unreal

OUT_DIR = os.path.join(unreal.Paths.project_saved_dir(), "NCPlacementShots", unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world().get_name())
W, H = 1600, 900
# Each view: at least this many frames and seconds (eye adaptation and Lumen settle in time, not in frames).
WARMUP = 48
SECONDS = 3.0

ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
views = sorted((actor for actor in ACTORS.get_all_level_actors() if isinstance(actor, unreal.CameraActor) and actor.get_actor_label().startswith("Shot_")),
               key=lambda actor: actor.get_actor_label())

rt = unreal.RenderingLibrary.create_render_target2d(world, W, H, unreal.TextureRenderTargetFormat.RTF_RGBA8, unreal.LinearColor(0, 0, 0, 1), False)
capture = ACTORS.spawn_actor_from_class(unreal.SceneCapture2D, unreal.Vector(0, 0, 0))
comp = capture.get_component_by_class(unreal.SceneCaptureComponent2D)
comp.set_editor_property("texture_target", rt)
comp.set_editor_property("capture_source", unreal.SceneCaptureSource.SCS_FINAL_COLOR_LDR)
comp.set_editor_property("capture_every_frame", False)
comp.set_editor_property("capture_on_movement", False)
# Without a view state the level's post-process exposure does not apply and Lumen never runs.
comp.set_editor_property("always_persist_rendering_state", True)

STATE = {"ticks": 0, "view": -1, "frames": 0, "elapsed": 0.0, "handle": None}


def begin(index):
    camera = views[index]
    comp.set_editor_property("fov_angle", camera.get_editor_property("camera_component").get_editor_property("field_of_view"))
    capture.set_actor_location_and_rotation(camera.get_actor_location(), camera.get_actor_rotation(), False, True)
    STATE["view"] = index
    STATE["frames"] = 0
    STATE["elapsed"] = 0.0


def finish():
    unreal.unregister_slate_post_tick_callback(STATE["handle"])
    ACTORS.destroy_actor(capture)
    unreal.log("NCPLACEMENTSHOT done")
    unreal.SystemLibrary.quit_editor()


def tick(delta):
    STATE["ticks"] += 1
    if STATE["ticks"] < 60:
        return
    if not views:
        unreal.log_error("NCPLACEMENTSHOT no Shot_ cameras in this level")
        finish()
        return
    if STATE["view"] < 0:
        begin(0)
    comp.capture_scene()
    STATE["frames"] += 1
    STATE["elapsed"] += delta
    if STATE["frames"] < WARMUP or STATE["elapsed"] < SECONDS:
        return
    name = views[STATE["view"]].get_actor_label()
    unreal.RenderingLibrary.export_render_target(world, rt, OUT_DIR, name + ".png")
    unreal.log("NCPLACEMENTSHOT shot " + name)
    if STATE["view"] + 1 < len(views):
        begin(STATE["view"] + 1)
    else:
        finish()


os.makedirs(OUT_DIR, exist_ok=True)
STATE["handle"] = unreal.register_slate_post_tick_callback(tick)
