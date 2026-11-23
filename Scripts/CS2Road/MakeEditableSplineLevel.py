"""Save the current spline-road level as an editable copy, then enable snapping.

Run in the editor with the source level open. Refuses to overwrite the destination.
Imported positions, tangents and node offsets are retained. The offset names a
shared junction while keeping each road's curve end at its original position;
lane ports connect different-width roads without flattening these anchors.
Automatic length/turn subdivision and short-segment merging are disabled
independently of snapping and intersection generation.
"""
import json
import os

import unreal


SOURCE = "/PCGPlugins/CSRoadNet/L_PalmslandSplines"
DESTINATION = "/PCGPlugins/CSRoadNet/L_PalmslandSplines_Editable"
NEVER = unreal.PropertyAccessChangeNotifyMode.NEVER
LOCAL = unreal.SplineCoordinateSpace.LOCAL


def vector_copy(value):
    # Struct properties can alias their owner's storage; keep independent values for verification.
    return unreal.Vector(value.x, value.y, value.z)


def make_editable_copy():
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    editor = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem)
    world = editor.get_editor_world()
    if world.get_path_name().split(".")[0] != SOURCE:
        raise RuntimeError("Open the source level before running: " + SOURCE)
    if unreal.EditorAssetLibrary.does_asset_exist(DESTINATION):
        raise RuntimeError("Destination already exists: " + DESTINATION)
    selected = {a.get_name() for a in actors.get_selected_level_actors()}
    # SaveMap writes a copy but leaves the source world open; load the copy explicitly.
    if not unreal.EditorLoadingAndSavingUtils.save_map(world, DESTINATION):
        raise RuntimeError("Could not save the level copy")
    if not unreal.EditorLoadingAndSavingUtils.load_map(DESTINATION):
        raise RuntimeError("Could not open the level copy")
    result = convert_current_level()
    actors.set_selected_level_actors([a for a in actors.get_all_level_actors() if a.get_name() in selected])
    return result


def convert_current_level():
    """Convert only the explicitly named copy, including after a separate load."""
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    editor = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem)
    if editor.get_editor_world().get_path_name().split(".")[0] != DESTINATION:
        raise RuntimeError("Open the copied level before converting: " + DESTINATION)

    all_actors = actors.get_all_level_actors()
    networks = [a for a in all_actors if a.get_class().get_name() == "CSRoadNetworkActor"]
    roads = [a for a in all_actors if a.get_class().get_name() == "CSRoadSplineActor"]
    if len(networks) != 1 or not roads:
        raise RuntimeError("Expected one road network and its spline roads")
    network = networks[0]
    before = []
    for actor in roads:
        spline = actor.get_editor_property("spline")
        metadata = spline.get_editor_property("road_metadata")
        # unreal.Array indexing returns struct copies; keep Python-owned structs until writeback.
        data = list(metadata.get_editor_property("points"))
        if len(data) != spline.get_number_of_spline_points():
            raise RuntimeError("Point metadata mismatch: " + actor.get_name())
        before.append((actor, spline, metadata, data, [
            (vector_copy(spline.get_location_at_spline_point(i, LOCAL)),
             vector_copy(point.get_editor_property("node_offset")),
             vector_copy(spline.get_arrive_tangent_at_spline_point(i, LOCAL)),
             vector_copy(spline.get_leave_tangent_at_spline_point(i, LOCAL)),
             spline.get_spline_point_type(i))
            for i, point in enumerate(data)
        ]))

    result = {"source": SOURCE, "destination": DESTINATION, "roads": len(roads),
              "points": 0, "offsets_preserved": 0, "snap_distance_m": 1.0,
              "max_geometry_drift_cm": 0.0}
    with unreal.ScopedEditorTransaction("Make copied spline roads editable"):
        network.modify()
        settings = network.get_editor_property("spline_settings")
        settings.set_editor_property("snap_distance", 1.0)
        settings.set_editor_property("max_segment_length", 0.0)
        settings.set_editor_property("max_segment_turn", 0.0)
        settings.set_editor_property("min_segment_length", 0.0)
        network.set_editor_property("spline_settings", settings, notify_mode=NEVER)

        for actor, spline, metadata, data, points in before:
            actor.modify()
            spline.modify()
            for i, (position, offset, arrive, leave, point_type) in enumerate(points):
                result["points"] += 1
                result["offsets_preserved"] += int(offset.length() > 0.0)
            spline.set_editor_property("adjust_segments", True, notify_mode=NEVER)
            spline.update_spline()
            for i, (position, offset, arrive, leave, point_type) in enumerate(points):
                drift = (spline.get_location_at_spline_point(i, LOCAL) - position).length()
                offset_drift = (metadata.get_editor_property("points")[i].get_editor_property("node_offset") - offset).length()
                arrive_drift = (spline.get_arrive_tangent_at_spline_point(i, LOCAL) - arrive).length()
                leave_drift = (spline.get_leave_tangent_at_spline_point(i, LOCAL) - leave).length()
                result["max_geometry_drift_cm"] = max(result["max_geometry_drift_cm"], drift, offset_drift, arrive_drift, leave_drift)
                if spline.get_spline_point_type(i) != point_type:
                    raise RuntimeError("A point type changed: " + actor.get_name())

    if result["max_geometry_drift_cm"] > 0.001:
        raise RuntimeError("Conversion changed imported geometry: " + str(result))
    if not unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).save_current_level():
        raise RuntimeError("Could not save the converted level")
    report = os.path.join(unreal.Paths.project_saved_dir(), "CSRoadEditable", "conversion.json")
    os.makedirs(os.path.dirname(report), exist_ok=True)
    with open(report, "w", encoding="utf-8") as stream:
        json.dump(result, stream, indent=2)
    # This network updates on editor actor ticks, which require a realtime viewport.
    unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).editor_set_viewport_realtime(True)
    print("CS2EDIT_CONVERTED " + json.dumps(result))
    return result


if __name__ == "__main__":
    make_editable_copy()
