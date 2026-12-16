# -*- coding: utf-8 -*-
"""Shots of L_CityStreets (MakeCityStreetDemo.py): each Night City fabric's street from the street and from above, the
curved street wall, and the street lining a stretch of a network road beside the network's batch buildings.

  UnrealEditor.exe <project> /PCGPlugins/CSRoadNet/Streets/L_CityStreets -ExecCmds="py <this file>"

Nothing is saved. Output: Saved/CityStreetShots, <view>.png and summary.json (each street's status, plots and the
modules it draws per slot).
"""
import os
import sys

import unreal

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import ue_shots

OUT_DIR = os.path.join(unreal.Paths.project_saved_dir(), "CityStreetShots")
SPACING = 15000.0

ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
streets = [a for a in ACTORS.get_all_level_actors() if a.get_class().get_name() == "CSCityStreetActor"]
# An editor in the background does not tick the network: it is built here (and lays its streets out with its roads).
networks = [a for a in ACTORS.get_all_level_actors() if a.get_class().get_name() == "CSRoadNetworkActor"]
for network in networks:
    network.rebuild()


def street_views(name, y):
    # From beyond the street's west end, raised; from above.
    return [
        (name + "_street", unreal.Vector(-4000.0, y - 3500.0, 2200.0), unreal.Vector(6000.0, y, 900.0), 70.0),
        (name + "_top", unreal.Vector(6000.0, y, 26000.0), unreal.Vector(6000.0, y + 1.0, 0.0), 50.0),
    ]


views = [("overview", unreal.Vector(-16000.0, -36000.0, 30000.0), unreal.Vector(6000.0, 25000.0, 0.0), 60.0)]
for i, name in enumerate(("A_scatter", "B_mixed", "C_wall", "D_core", "E_curve")):
    views += street_views(name, i * SPACING)
views += [
    ("D_core_far", unreal.Vector(-12000.0, 3 * SPACING - 16000.0, 9000.0), unreal.Vector(6000.0, 3 * SPACING, 5000.0), 60.0),
    ("F_road_top", unreal.Vector(6000.0, -20000.0, 34000.0), unreal.Vector(6000.0, -19999.0, 0.0), 50.0),
    ("F_road_street", unreal.Vector(-6000.0, -24000.0, 2500.0), unreal.Vector(6000.0, -20000.0, 800.0), 70.0),
]


def summary():
    out = {}
    for street in streets:
        counts = ue_shots.drawn_modules(street)
        out[street.get_actor_label()] = {
            "status": street.get_editor_property("status"),
            "buildings": street.get_editor_property("num_buildings"),
            "plots": list(street.get_editor_property("plots")),
            "modules": counts,
        }
    for network in networks:
        keys =("num_roads", "num_buildings", "num_streets", "streets_rebuilt", "last_error")
        out[network.get_actor_label()] = {k: network.get_editor_property(k) for k in keys}
    return out


def finish():
    drawn = summary()
    ue_shots.write_json(OUT_DIR, {"streets": drawn, "shots": shots.done})
    empty = [label for label, info in drawn.items() if "modules" in info and sum(info["modules"].values()) == 0]
    unreal.log("CITYSTREETSHOT {} streets, {} drew nothing: {}".format(len(streets), len(empty), empty))


# 90 ticks before the first view: the network builds, the facade writes land and the first Lumen frames settle.
shots = ue_shots.Shots("CITYSTREETSHOT", OUT_DIR, views, settle_ticks=90, on_finish=finish)
shots.start()
