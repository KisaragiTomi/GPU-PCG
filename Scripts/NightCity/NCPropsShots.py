# -*- coding: utf-8 -*-
"""Shots of L_NCProps (MakeNCSimpleProps.py): the vertex-coloured props by day, then again at night (the sun under the
horizon) so that their glowing parts show.

  UnrealEditor.exe <project> /PCGPlugins/CSRoadNet/Props/L_NCProps -ExecCmds="py <this file>"

Needs the real editor (in UnrealEditor-Cmd the captures come out black). Nothing is saved.

Output: Saved/NCPropsShots, <view>.png.
"""
import os
import sys

import unreal

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import ue_shots

OUT_DIR = os.path.join(unreal.Paths.project_saved_dir(), "NCPropsShots")
# Each view: at least 48 frames and SECONDS (eye adaptation and Lumen settle in time, not in frames; a fast editor runs 48
# frames in under a second), and longer after the sun has gone down.
SECONDS = 3.0
NIGHT_SECONDS = 10.0

ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)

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
STATE = {"night": False}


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


def begin(view):
    # The first night view waits longer: the eyes adapt to the dark.
    if view[0].startswith("night") and not STATE["night"]:
        go_night()
        return NIGHT_SECONDS
    return None


ue_shots.Shots("NCPROPSSHOT", OUT_DIR, views, seconds=SECONDS, on_begin=begin).start()
