"""Create a small editable example of lane-port joins; never overwrite an existing level.

Each two-lane highway end has ports 2 m either side of its centreline. A one-lane
highway joins one of them with its own centreline left 2 m off the shared node.
Run with the editor Python console, after building CSRoadNet.
"""
import json
import unreal

LEVEL = "/PCGPlugins/CSRoadNet/L_LaneSnapDemo"
NEVER = unreal.PropertyAccessChangeNotifyMode.NEVER
LOCAL = unreal.SplineCoordinateSpace.LOCAL


def build():
    assets = unreal.EditorAssetLibrary
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    levels = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    if assets.does_asset_exist(LEVEL):
        raise RuntimeError("Level already exists: " + LEVEL)
    if not levels.new_level_from_template(LEVEL, "/Engine/Maps/Templates/Template_Default"):
        raise RuntimeError("Could not create " + LEVEL)
    for actor in actors.get_all_level_actors():
        component = actor.get_component_by_class(unreal.StaticMeshComponent) if isinstance(actor, unreal.StaticMeshActor) else None
        mesh = component.get_editor_property("static_mesh") if component else None
        if mesh and mesh.get_name() == "SM_Template_Map_Floor":
            actors.destroy_actor(actor)
    floor = actors.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(0, 0, -25))
    floor.set_actor_label("Ground")
    floor.set_actor_scale3d(unreal.Vector(300, 250, 1))
    component = floor.get_component_by_class(unreal.StaticMeshComponent)
    component.set_editor_property("static_mesh", unreal.load_asset("/Engine/BasicShapes/Plane"))
    component.set_material(0, unreal.load_asset("/PCGPlugins/CSRoadNet/M_SplineRoadDemoGround"))
    network = actors.spawn_actor_from_class(unreal.CSRoadNetworkActor, unreal.Vector())
    network.set_actor_label("Lane Snap Roads")
    settings = network.get_editor_property("spline_settings")
    for name, value in (("snap_distance", 1.0), ("max_segment_length", 0.0), ("max_segment_turn", 0.0), ("min_segment_length", 0.0)):
        settings.set_editor_property(name, value)
    network.set_editor_property("spline_settings", settings, notify_mode=NEVER)

    def road(label, prefab, points):
        actor = actors.spawn_actor_from_class(unreal.CSRoadSplineActor, unreal.Vector())
        actor.set_actor_label(label)
        actor.attach_to_actor(network, "", unreal.AttachmentRule.KEEP_WORLD, unreal.AttachmentRule.KEEP_WORLD, unreal.AttachmentRule.KEEP_WORLD, False)
        spline = actor.get_editor_property("spline")
        spline.set_editor_property("prefab", prefab, notify_mode=NEVER)
        spline.clear_spline_points(False)
        for point in points:
            spline.add_spline_point(unreal.Vector(*point), LOCAL, False)
        for i in range(len(points)):
            spline.set_spline_point_type(i, unreal.SplinePointType.LINEAR, False)
        spline.update_spline()
        return actor

    selected = []
    for y, offsets, label in ((-4500, (-200,), "Lane A"), (0, (200,), "Lane B"), (4500, (-200, 200), "Both lanes")):
        wide = road(label + " - two lanes", "Highway Oneway - 2 lanes", [(-6000, y, 0), (0, y, 0)])
        for offset in offsets:
            # The two branches diverge after the shared junction so their shoulders do not overlap.
            end_y = y + (offset * 8 if len(offsets) > 1 else offset)
            branch = road(label + " - one lane " + str(offset), "Highway Oneway - 1 lane", [(0, y + offset, 0), (1500, y + offset, 0), (6000, end_y, 0)])
            if y == 0:
                selected.extend((wide, branch))
    network.rebuild()
    error = network.get_editor_property("last_error")
    if error:
        raise RuntimeError(error)
    actors.set_selected_level_actors(selected)
    editor = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem)
    eye = unreal.Vector(-3500, -6000, 9000)
    editor.set_level_viewport_camera_info(eye, unreal.MathLibrary.find_look_at_rotation(eye, unreal.Vector(0, 0, 0)))
    levels.editor_set_viewport_realtime(True)
    if not levels.save_current_level():
        raise RuntimeError("Could not save " + LEVEL)
    unreal.log("LANE_SNAP_DEMO " + json.dumps({"level": LEVEL, "roads": network.get_editor_property("num_roads"), "triangles": network.get_editor_property("num_triangles"), "error": error}))


build()
