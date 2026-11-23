# -*- coding: utf-8 -*-
"""Shots of L_NCProps (MakeNCSimpleProps.py): the vertex-coloured props by day, then again at night (the sun under the
horizon) so that their glowing parts show.

  UnrealEditor.exe <project> /PCGPlugins/CSRoadNet/Props/L_NCProps -ExecCmds="py <this file>"

Needs the real editor (in UnrealEditor-Cmd the captures come out black). Nothing is saved.

Output: Saved/NCPropsShots, <view>.png.
"""
import os

import unreal

OUT_DIR = os.path.join(unreal.Paths.project_saved_dir(), "NCPropsShots")
W, H = 1600, 900
# Each view: at least this many frames and seconds (eye adaptation and Lumen settle in time, not in frames; a fast
# editor runs 48 frames in under a second), and longer after the sun has gone down.
WARMUP = 48
SECONDS = 3.0
NIGHT_SECONDS = 10.0

ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()

# The wall's face is at Y = 0 from X = -800 to 3800; the ground props stand in rows at Y = 700 and 1350.
DAY = [
    ("day_overview", unreal.Vector(1500.0, 4200.0, 1700.0), unreal.Vector(1500.0, 600.0, 200.0), 75.0),
    ("day_ac", unreal.Vector(-350.0, 900.0, 420.0), unreal.Vector(-350.0, 0.0, 280.0), 70.0),
    ("day_signs", unreal.Vector(700.0, 1100.0, 450.0), unreal.Vector(700.0, 0.0, 320.0), 70.0),
    ("day_billboard", unreal.Vector(1900.0, 1500.0, 500.0), unreal.Vector(1900.0, 0.0, 350.0), 70.0),
    ("day_utilities", unreal.Vector(2900.0, 1300.0, 420.0), unreal.Vector(2900.0, 0.0, 300.0), 70.0),
    ("day_umbrellas", unreal.Vector(0.0, 1900.0, 450.0), unreal.Vector(0.0, 700.0, 150.0), 70.0),
    ("day_stalls", unreal.Vector(1700.0, 2100.0, 550.0), unreal.Vector(1700.0, 700.0, 150.0), 70.0),
    ("day_street", unreal.Vector(300.0, 2300.0, 350.0), unreal.Vector(300.0, 1350.0, 40.0), 70.0),
    ("day_roof", unreal.Vector(3150.0, 1650.0, 450.0), unreal.Vector(3150.0, 650.0, 100.0), 70.0),
]
NIGHT = [
    ("night_overview", unreal.Vector(1500.0, 4200.0, 1700.0), unreal.Vector(1500.0, 600.0, 200.0), 75.0),
    ("night_signs", unreal.Vector(700.0, 1100.0, 450.0), unreal.Vector(700.0, 0.0, 320.0), 70.0),
    ("night_stalls", unreal.Vector(1700.0, 2100.0, 550.0), unreal.Vector(1700.0, 700.0, 150.0), 70.0),
    ("night_utilities", unreal.Vector(2900.0, 1300.0, 420.0), unreal.Vector(2900.0, 0.0, 300.0), 70.0),
]
views = DAY + NIGHT

rt = unreal.RenderingLibrary.create_render_target2d(world, W, H, unreal.TextureRenderTargetFormat.RTF_RGBA8, unreal.LinearColor(0, 0, 0, 1), False)
capture = ACTORS.spawn_actor_from_class(unreal.SceneCapture2D, unreal.Vector(0, 0, 0))
comp = capture.get_component_by_class(unreal.SceneCaptureComponent2D)
comp.set_editor_property("texture_target", rt)
comp.set_editor_property("capture_source", unreal.SceneCaptureSource.SCS_FINAL_COLOR_LDR)
comp.set_editor_property("capture_every_frame", False)
comp.set_editor_property("capture_on_movement", False)
# Without a view state the level's post-process exposure does not apply and Lumen never runs.
comp.set_editor_property("always_persist_rendering_state", True)

STATE = {"ticks": 0, "view": -1, "frames": 0, "elapsed": 0.0, "wait": SECONDS, "handle": None, "night": False}


def go_night():
    """The sun under the horizon and the sky light captured again: the glowing parts are what lights the scene."""
    for actor in ACTORS.get_all_level_actors():
        if isinstance(actor, unreal.DirectionalLight):
            rotation = actor.get_actor_rotation()
            actor.set_actor_rotation(unreal.Rotator(rotation.roll, 12.0, rotation.yaw), False)
    for actor in ACTORS.get_all_level_actors():
        if isinstance(actor, unreal.SkyLight):
            light = actor.get_component_by_class(unreal.SkyLightComponent)
            light.set_editor_property("intensity", 0.15)
            light.recapture_sky()
    STATE["night"] = True
    unreal.log("NCPROPSSHOT night")


def begin(index):
    name, location, target, fov = views[index]
    STATE["wait"] = SECONDS
    if name.startswith("night") and not STATE["night"]:
        go_night()
        STATE["wait"] = NIGHT_SECONDS
    comp.set_editor_property("fov_angle", fov)
    capture.set_actor_location_and_rotation(location, unreal.MathLibrary.find_look_at_rotation(location, target), False, True)
    STATE["view"] = index
    STATE["frames"] = 0
    STATE["elapsed"] = 0.0


def finish():
    unreal.unregister_slate_post_tick_callback(STATE["handle"])
    ACTORS.destroy_actor(capture)
    unreal.log("NCPROPSSHOT done")
    unreal.SystemLibrary.quit_editor()


def tick(delta):
    STATE["ticks"] += 1
    if STATE["ticks"] < 60:
        return
    if STATE["view"] < 0:
        begin(0)
    comp.capture_scene()
    STATE["frames"] += 1
    STATE["elapsed"] += delta
    if STATE["frames"] < WARMUP or STATE["elapsed"] < STATE["wait"]:
        return
    name = views[STATE["view"]][0]
    unreal.RenderingLibrary.export_render_target(world, rt, OUT_DIR, name + ".png")
    unreal.log("NCPROPSSHOT shot " + name)
    if STATE["view"] + 1 < len(views):
        begin(STATE["view"] + 1)
    else:
        finish()


os.makedirs(OUT_DIR, exist_ok=True)
STATE["handle"] = unreal.register_slate_post_tick_callback(tick)
