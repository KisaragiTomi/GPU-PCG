# -*- coding: utf-8 -*-
"""Shots of L_CityDemo (MakeCityDemo.py): alleys, the avenue over them, special and batch buildings.

  UnrealEditor.exe <project> /PCGPlugins/CSRoadNet/L_CityDemo -ExecCmds="py <this file>"

Rebuilds the network (an editor in the background does not tick it) and times warm rebuilds: whole,
in tiles from scratch, in tiles with nothing changed, after moving the avenue's middle point 5 m,
and after moving the tower 10 m (both moved back after). Then captures each view until Lumen
settles. Needs the real editor (in UnrealEditor-Cmd the captures come out black). Nothing is saved.

Output: Saved/CS2CityShots, <view>.png and summary.json (with the timings).
"""
import json
import os
import sys

import unreal

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import ue_shots

OUT_DIR = os.path.join(unreal.Paths.project_saved_dir(), "CS2CityShots")
NEVER = unreal.PropertyAccessChangeNotifyMode.NEVER
ALWAYS = unreal.PropertyAccessChangeNotifyMode.ALWAYS

ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
level_actors = ACTORS.get_all_level_actors()
network = next(a for a in level_actors if a.get_class().get_name() == "CSRoadNetworkActor")
avenue = next(a for a in level_actors if a.get_actor_label() == "Avenue")
tower = next(a for a in level_actors if a.get_actor_label() == "Tower")
network.rebuild()
keys = ("num_splines", "num_roads", "num_tiles", "num_buildings", "num_triangles", "num_marking_instances", "build_milliseconds", "last_error")
stats = {k: network.get_editor_property(k) for k in keys}
unreal.log("CS2CITYSHOT build " + json.dumps(stats))


def timed(label):
    network.rebuild()
    keys = ("build_milliseconds", "tiles_rebuilt", "roads_rebuilt", "building_tiles_rebuilt", "num_buildings", "last_error")
    result = {k: network.get_editor_property(k) for k in keys}
    unreal.log("CS2CITYSHOT time {} {}".format(label, json.dumps(result)))
    return result


def move_avenue(dy):
    spline = avenue.get_editor_property("spline")
    point = spline.get_location_at_spline_point(1, unreal.SplineCoordinateSpace.LOCAL)
    spline.set_location_at_spline_point(1, point + unreal.Vector(0.0, dy, 0.0), unreal.SplineCoordinateSpace.LOCAL, True)


def move_tower(dx):
    tower.set_actor_location(tower.get_actor_location() + unreal.Vector(dx, 0.0, 0.0), False, False)
    # Rebuilds the building's blocks and tells the network, as the editor's move does.
    tower.set_editor_property("height", tower.get_editor_property("height"), notify_mode=ALWAYS)


timings = {}
network.set_editor_property("local_update", False, notify_mode=NEVER)
timed("whole (warming up)")
timings["whole"] = timed("whole")
network.set_editor_property("local_update", True, notify_mode=NEVER)
timings["tiles from scratch"] = timed("tiles from scratch")
timings["tiles unchanged"] = timed("tiles unchanged")
move_avenue(500.0)
timings["avenue moved 5 m"] = timed("avenue moved 5 m")
move_avenue(-500.0)
timings["avenue moved back"] = timed("avenue moved back")
move_tower(1000.0)
timings["tower moved 10 m"] = timed("tower moved 10 m")
move_tower(-1000.0)
timings["tower moved back"] = timed("tower moved back")

views = [
    ("overview", unreal.Vector(-2000.0, -36000.0, 40000.0), unreal.Vector(0.0, -1000.0, 0.0)),
    ("top", unreal.Vector(0.0, -1.0, 52000.0), unreal.Vector(0.0, 0.0, 0.0)),
    ("avenue", unreal.Vector(-7000.0, -10000.0, 5000.0), unreal.Vector(0.0, -2000.0, 0.0)),
    ("townhall", unreal.Vector(-15000.0, -6000.0, 6500.0), unreal.Vector(-6000.0, 3500.0, 800.0)),
]


def finish():
    ue_shots.write_json(OUT_DIR, {"build": stats, "timings": timings, "shots": shots.done})


# 30 ticks before the first view: streaming, the proxies and the first Lumen frames.
shots = ue_shots.Shots("CS2CITYSHOT", OUT_DIR, views, fov=50.0, settle_ticks=30, on_finish=finish)
shots.start()
