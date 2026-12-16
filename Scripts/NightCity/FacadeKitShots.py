# -*- coding: utf-8 -*-
"""Shots of L_FacadeKit_CharterHill (MakeFacadeKitNC.py): each Night City facade kit on three buildings, from the street
and from behind, to check that every part faces out.

  UnrealEditor.exe <project> /Game/BuildingGenerator/Cyberpunk2077/Tests/FacadeKit/L_FacadeKit_CharterHill -ExecCmds="py <this file>"

Needs the real editor (in UnrealEditor-Cmd the captures come out black). Nothing is saved.

Output: Saved/NCFacadeKitShots, <view>.png and summary.json (each building's drawn modules per slot).
"""
import json
import os
import sys

import unreal

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import ue_shots

OUT_DIR = os.path.join(unreal.Paths.project_saved_dir(), "NCFacadeKitShots")

ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
buildings = [a for a in ACTORS.get_all_level_actors() if a.get_class().get_name() == "CSCityBuildingActor"]
ue_shots.rebuild_buildings(buildings)

views = [
    ("overview", unreal.Vector(-3500.0, -6500.0, 4500.0), unreal.Vector(2500.0, 2000.0, 600.0)),
    ("a_street", unreal.Vector(1200.0, -2600.0, 700.0), unreal.Vector(2200.0, 0.0, 700.0)),
    ("a_tower", unreal.Vector(7600.0, -2600.0, 2200.0), unreal.Vector(4800.0, 0.0, 1800.0)),
    ("a_roof", unreal.Vector(-600.0, -1500.0, 1800.0), unreal.Vector(400.0, 0.0, 700.0)),
    ("b_street", unreal.Vector(1200.0, 1400.0, 700.0), unreal.Vector(2200.0, 4000.0, 700.0)),
    ("b_back", unreal.Vector(3200.0, 6600.0, 900.0), unreal.Vector(2200.0, 4000.0, 700.0)),
]


def finish():
    drawn = {building.get_actor_label(): ue_shots.drawn_modules(building) for building in buildings}
    ue_shots.write_json(OUT_DIR, {"modules": drawn, "shots": shots.done})
    unreal.log("NCFACADESHOT modules " + json.dumps(drawn))


shots = ue_shots.Shots("NCFACADESHOT", OUT_DIR, views, fov=60.0, on_finish=finish)
shots.start()
