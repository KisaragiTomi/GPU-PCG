"""Restore imported spline geometry in the editable copy without flattening node offsets.

The original level is loaded as a read-only asset. The current editable level is
matched by actor name and point index. The preflight refuses missing roads or
changed point counts, and writes a geometry checkpoint before changing anything.
"""
import json
import os
import unreal

SOURCE = "/PCGPlugins/CSRoadNet/L_PalmslandSplines"
TARGET = "/PCGPlugins/CSRoadNet/L_PalmslandSplines_Editable"
LOCAL = unreal.SplineCoordinateSpace.LOCAL
NEVER = unreal.PropertyAccessChangeNotifyMode.NEVER


def xyz(v):
    return [v.x, v.y, v.z]


def distance(a, b):
    return sum((x-y)**2 for x, y in zip(a, b))**0.5


def read_spline(actor):
    spline = actor.get_editor_property("spline")
    data = list(spline.get_editor_property("road_metadata").get_editor_property("points"))
    return {"prefab": spline.get_editor_property("prefab"), "closed": spline.is_closed_loop(), "points": [
        {"position": xyz(spline.get_location_at_spline_point(i, LOCAL)),
         "arrive": xyz(spline.get_arrive_tangent_at_spline_point(i, LOCAL)),
         "leave": xyz(spline.get_leave_tangent_at_spline_point(i, LOCAL)),
         "type": spline.get_spline_point_type(i).name,
         "offset": xyz(data[i].get_editor_property("node_offset"))}
        for i in range(spline.get_number_of_spline_points())]}


def restore(apply=False):
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    editor = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem)
    if editor.get_editor_world().get_path_name().split(".")[0] != TARGET:
        raise RuntimeError("Open the editable copy first: " + TARGET)
    original = unreal.load_asset(SOURCE)
    sources = {a.get_name(): a for a in unreal.GameplayStatics.get_all_actors_of_class(original, unreal.CSRoadSplineActor)}
    targets = {a.get_name(): a for a in actors.get_all_level_actors() if isinstance(a, unreal.CSRoadSplineActor)}
    if set(sources) != set(targets):
        raise RuntimeError("Road identities differ; refuse to replace unmatched roads")
    source_data = {name: read_spline(actor) for name, actor in sources.items()}
    before = {name: read_spline(actor) for name, actor in targets.items()}
    report = {"source": SOURCE, "target": TARGET, "roads": len(sources), "points": 0,
              "moved_points": 0, "offset_changes": 0, "tangent_changes": 0,
              "other_than_old_conversion": 0, "max_displacement_cm": 0,
              "transform_changes": 0, "max_remaining_error_cm": 0, "applied": apply}
    for name, saved in source_data.items():
        current = before[name]
        if saved["prefab"] != current["prefab"] or saved["closed"] != current["closed"] or len(saved["points"]) != len(current["points"]):
            raise RuntimeError("Spline structure differs: " + name)
        if not sources[name].get_editor_property("spline").get_world_transform().equals(targets[name].get_editor_property("spline").get_world_transform()):
            report["transform_changes"] += 1
        for p, q in zip(saved["points"], current["points"]):
            d = distance(p["position"], q["position"])
            report["points"] += 1
            report["moved_points"] += int(d > 0.001)
            report["offset_changes"] += int(distance(p["offset"], q["offset"]) > 0.001)
            report["tangent_changes"] += int(max(distance(p[k], q[k]) for k in ("arrive", "leave")) > 0.001)
            report["other_than_old_conversion"] += int(distance(q["position"], [a+b for a,b in zip(p["position"], p["offset"])]) > 0.001)
            report["max_displacement_cm"] = max(report["max_displacement_cm"], d)
    directory = os.path.join(unreal.Paths.project_saved_dir(), "CSRoadRestore")
    os.makedirs(directory, exist_ok=True)
    with open(os.path.join(directory, "audit.json"), "w") as f:
        json.dump(report, f, indent=2)
    if not apply:
        print("CS2_RESTORE_AUDIT " + json.dumps(report))
        return report
    # Never overwrite the first checkpoint if this script is run again.
    checkpoint = os.path.join(directory, "before_geometry.json")
    if not os.path.exists(checkpoint):
        with open(checkpoint, "w") as f:
            json.dump(before, f)
    with open(os.path.join(directory, "original_geometry.json"), "w") as f:
        json.dump(source_data, f)
    with unreal.ScopedEditorTransaction("Restore original CS2 spline geometry"):
        for name, saved in source_data.items():
            actor = targets[name]
            spline = actor.get_editor_property("spline")
            metadata = spline.get_editor_property("road_metadata")
            data = list(metadata.get_editor_property("points"))
            actor.modify()
            spline.modify()
            metadata.modify()
            spline.set_world_transform(sources[name].get_editor_property("spline").get_world_transform(), False, True)
            for i, p in enumerate(saved["points"]):
                spline.set_location_at_spline_point(i, unreal.Vector(*p["position"]), LOCAL, False)
                spline.set_tangents_at_spline_point(i, unreal.Vector(*p["arrive"]), unreal.Vector(*p["leave"]), LOCAL, False)
                spline.set_spline_point_type(i, getattr(unreal.SplinePointType, p["type"]), False)
                data[i].set_editor_property("node_offset", unreal.Vector(*p["offset"]))
            metadata.set_editor_property("points", data, notify_mode=NEVER)
            spline.set_editor_property("adjust_segments", True, notify_mode=NEVER)
            spline.update_spline()
    for name, saved in source_data.items():
        restored = read_spline(targets[name])
        for p, q in zip(saved["points"], restored["points"]):
            for key in ("position", "arrive", "leave", "offset"):
                report["max_remaining_error_cm"] = max(report["max_remaining_error_cm"], distance(p[key], q[key]))
            if p["type"] != q["type"]:
                raise RuntimeError("Point type not restored: " + name)
    if report["max_remaining_error_cm"] > 0.001:
        raise RuntimeError("Geometry verification failed: " + json.dumps(report))
    if not unreal.EditorLoadingAndSavingUtils.save_map(editor.get_editor_world(), TARGET):
        raise RuntimeError("Could not save restored level")
    with open(os.path.join(directory, "restoration.json"), "w") as f:
        json.dump(report, f, indent=2)
    print("CS2_RESTORED " + json.dumps(report))
    return report


if __name__ == "__main__":
    restore(apply=True)
