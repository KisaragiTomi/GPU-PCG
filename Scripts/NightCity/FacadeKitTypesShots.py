# -*- coding: utf-8 -*-
"""Shots of L_FacadeKit_Types (MakeFacadeKitNC.py): Night City's own round corners and overhang parts put together by the
GPU facade.

  UnrealEditor.exe <project> /Game/BuildingGenerator/Cyberpunk2077/Tests/FacadeKit/L_FacadeKit_Types -ExecCmds="py <this file>"

Needs the real editor (in UnrealEditor-Cmd the captures come out black). Nothing is saved.

Output: Saved/NCFacadeKitTypesShots, <view>.png and summary.json (each building's drawn modules per slot).
"""
import os
import sys

import unreal

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import ue_shots

OUT_DIR = os.path.join(unreal.Paths.project_saved_dir(), "NCFacadeKitTypesShots")
ROW, COLUMN = 7000.0, 6000.0

ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
actors = [a for a in ACTORS.get_all_level_actors() if a.get_class().get_name() == "CSCityBuildingActor"]
ue_shots.rebuild_buildings(actors)
# The sun from the cameras' side, more sky for the undersides.
ue_shots.turn_sun(pitch=-35.0, yaw=62.0, sky=3.0)


def close(name, row, column, dx=-3000.0, dy=-3800.0, dz=300.0, tz=1200.0, fov=70.0):
    x, y = column * COLUMN, row * ROW
    return (name, unreal.Vector(x + dx, y + dy, dz), unreal.Vector(x, y, tz), fov)


views = [("overview", unreal.Vector(-9000.0, -9000.0, 14000.0), unreal.Vector(9000.0, 10000.0, 0.0), 65.0)]
views += [
    close("lch_box", 0, 0), close("lch_box_top", 0, 0, dx=-1500.0, dy=-1500.0, dz=4000.0, tz=1800.0),
    close("lch_l", 0, 1), close("lch_setback", 0, 2, dz=1500.0, tz=2000.0), close("lch_tower", 0, 3, dx=-4000.0, dy=-4500.0, dz=1500.0, tz=2200.0),
    close("lch900_box", 1, 0, dx=-4000.0, dy=-4500.0, dz=1000.0), close("lch900_drum", 1, 1, dz=800.0, tz=1800.0), close("lch900_capsule", 1, 2, dx=-4000.0, dy=-4000.0, dz=1500.0),
    close("plaza_front", 2, 0, dx=-3800.0, dy=-4200.0, dz=200.0, tz=1300.0), close("plaza_sides", 2, 1, dx=-4200.0, dy=-3800.0, dz=200.0, tz=1300.0),
    close("plaza_front_sides", 2, 2, dx=-4200.0, dy=-4200.0, dz=200.0, tz=1300.0), close("plaza_all", 2, 3, dx=-4200.0, dy=-4200.0, dz=200.0, tz=1300.0),
    close("plaza_under", 2, 0, dx=-1800.0, dy=-2000.0, dz=180.0, tz=900.0, fov=90.0),
]


def finish():
    drawn = {actor.get_actor_label(): ue_shots.drawn_modules(actor) for actor in actors}
    ue_shots.write_json(OUT_DIR, {"modules": drawn, "shots": shots.done})
    empty = [label for label, counts in drawn.items() if sum(counts.values()) == 0]
    unreal.log("NCKITTYPES {} buildings, {} drew nothing: {}".format(len(drawn), len(empty), empty))


# 90 ticks before the first view: streaming, the proxies, the facade writes and the first Lumen frames.
shots = ue_shots.Shots("NCKITTYPES", OUT_DIR, views, settle_ticks=90, on_finish=finish)
shots.start()
