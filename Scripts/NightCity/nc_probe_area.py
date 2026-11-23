# -*- coding: utf-8 -*-
"""Read-only: every static mesh and instance within R (cm, in plan) of a point of the Night City level open in the editor, with
its original name (Saved/CodexGroundTerraces/nc_catalog.csv maps the hashed SM_ names back to their depot paths), place, turn,
scale and world box. Nothing in the level is changed and the viewport is not moved.

Run it in the open editor (MCPUnreal: POST /api/editor/execute_script with exec(open(<this file>).read())), after setting P and R.
CSCityGround.h was read off its output at (-196040, -42530, 1730).

Output: Saved/NCProbe/<x>_<y>.json; prints RESULT with the item count.
"""
import csv
import json
import os
import traceback

import unreal

P = unreal.Vector(-196040.0, -42530.0, 1730.0)
R = 4000.0
SAVED = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_saved_dir())
OUT = os.path.join(SAVED, "NCProbe", "{:.0f}_{:.0f}.json".format(P.x, P.y))
CATALOG = os.path.join(SAVED, "CodexGroundTerraces", "nc_catalog.csv")
os.makedirs(os.path.dirname(OUT), exist_ok=True)

result = {"items": [], "error": None, "actors": 0}
try:
    names = {}
    if os.path.exists(CATALOG):
        with open(CATALOG, encoding="utf-8") as f:
            for row in csv.DictReader(f):
                names[row["asset"]] = row["depot"].replace("\\", "/").split("/")[-1]
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem).get_all_level_actors()
    result["actors"] = len(actors)

    def record(actor, comp, mesh, transform, index):
        bb = mesh.get_bounding_box()
        lo = [1e18, 1e18, 1e18]
        hi = [-1e18, -1e18, -1e18]
        for cx in (bb.min.x, bb.max.x):
            for cy in (bb.min.y, bb.max.y):
                for cz in (bb.min.z, bb.max.z):
                    w = transform.transform_location(unreal.Vector(cx, cy, cz))
                    for k, v in enumerate((w.x, w.y, w.z)):
                        lo[k] = min(lo[k], v)
                        hi[k] = max(hi[k], v)
        loc = transform.translation
        rot = transform.rotation.rotator()
        sc = transform.scale3d
        result["items"].append({
            "mesh": mesh.get_name(), "name": names.get(mesh.get_name(), ""), "actor": actor.get_actor_label(), "component": comp.get_name(), "index": index,
            "loc": [round(loc.x, 1), round(loc.y, 1), round(loc.z, 1)], "yaw": round(rot.yaw, 1), "pitch": round(rot.pitch, 1), "roll": round(rot.roll, 1),
            "scale": [round(sc.x, 3), round(sc.y, 3), round(sc.z, 3)],
            "min": [round(v, 1) for v in lo], "max": [round(v, 1) for v in hi],
            "local": [[round(bb.min.x, 1), round(bb.min.y, 1), round(bb.min.z, 1)], [round(bb.max.x, 1), round(bb.max.y, 1), round(bb.max.z, 1)]],
        })

    for actor in actors:
        try:
            origin, extent = actor.get_actor_bounds(False)
        except Exception:
            continue
        if abs(origin.x - P.x) > R + extent.x or abs(origin.y - P.y) > R + extent.y:
            continue
        for comp in actor.get_components_by_class(unreal.StaticMeshComponent):
            mesh = comp.get_editor_property("static_mesh")
            if not mesh:
                continue
            if isinstance(comp, unreal.InstancedStaticMeshComponent):
                for i in comp.get_instances_overlapping_sphere(P, R, True):
                    record(actor, comp, mesh, comp.get_instance_transform(i, True), i)
            else:
                t = comp.get_world_transform()
                d = t.translation - P
                if d.x * d.x + d.y * d.y <= R * R:
                    record(actor, comp, mesh, t, -1)
except Exception:
    result["error"] = traceback.format_exc()
with open(OUT, "w", encoding="utf-8") as f:
    json.dump(result, f, ensure_ascii=False)
print("RESULT items={} actors={} error={}".format(len(result["items"]), result["actors"], bool(result["error"])))
