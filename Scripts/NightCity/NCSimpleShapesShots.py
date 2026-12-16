# -*- coding: utf-8 -*-
"""Shots of L_NCSimpleShapes (MakeNCSimpleModules.py): the plugin's simplified Night City kits on every footprint and
stacking, from above (footprints, terraces) and from the street (ground floors, corners, setbacks).

  UnrealEditor.exe <project> /PCGPlugins/CSRoadNet/Houses/NCSimple/L_NCSimpleShapes -ExecCmds="py <this file>"

Needs the real editor (in UnrealEditor-Cmd the captures come out black). Nothing is saved.

Output: Saved/NCSimpleShapesShots, <view>.png and summary.json (each building's massing and drawn modules per slot).
"""
import os
import sys

import unreal

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import ue_shots

OUT_DIR = os.path.join(unreal.Paths.project_saved_dir(), "NCSimpleShapesShots")

ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
buildings = [a for a in ACTORS.get_all_level_actors() if a.get_class().get_name() == "CSCityBuildingActor"]
ue_shots.rebuild_buildings(buildings)

# Concrete kit: columns at x = 0, 40, 80, 120, 160 m (box, L, U, T, courtyard), rows at y = 0, 45, 90 m (none, setback,
# podium and tower); the glass kit's block 150 m further along y.
views = [
    ("concrete_top", unreal.Vector(8000.0, 4500.0, 30000.0), unreal.Vector(8000.0, 4501.0, 0.0), 50.0),
    ("glass_top", unreal.Vector(8000.0, 19500.0, 30000.0), unreal.Vector(8000.0, 19501.0, 0.0), 50.0),
    ("concrete_south", unreal.Vector(8000.0, -9000.0, 5000.0), unreal.Vector(8000.0, 4500.0, 1200.0), 70.0),
    ("concrete_north", unreal.Vector(8000.0, 19000.0, 6000.0), unreal.Vector(8000.0, 4500.0, 1200.0), 70.0),
    ("glass_south", unreal.Vector(8000.0, 6000.0, 5000.0), unreal.Vector(8000.0, 19500.0, 1200.0), 70.0),
    ("glass_north", unreal.Vector(8000.0, 34000.0, 6000.0), unreal.Vector(8000.0, 19500.0, 1200.0), 70.0),
    ("concrete_west", unreal.Vector(-9000.0, 4500.0, 4000.0), unreal.Vector(8000.0, 4500.0, 1200.0), 70.0),
    ("concrete_L_street", unreal.Vector(2200.0, -2600.0, 700.0), unreal.Vector(4000.0, 0.0, 600.0), 70.0),
    ("concrete_U_back", unreal.Vector(10500.0, 3200.0, 1600.0), unreal.Vector(8000.0, 0.0, 600.0), 70.0),
    ("glass_podium", unreal.Vector(-1800.0, 24000.0 - 5200.0, 2200.0), unreal.Vector(0.0, 24000.0, 1800.0), 70.0),
]


def finish():
    drawn = {building.get_actor_label(): ue_shots.drawn_modules(building) for building in buildings}
    ue_shots.write_json(OUT_DIR, {"modules": drawn, "shots": shots.done})
    empty = [label for label, counts in drawn.items() if sum(counts.values()) == 0]
    unreal.log("NCSIMPLESHOT {} buildings, {} drew nothing: {}".format(len(drawn), len(empty), empty))


shots = ue_shots.Shots("NCSIMPLESHOT", OUT_DIR, views, on_finish=finish)
shots.start()
