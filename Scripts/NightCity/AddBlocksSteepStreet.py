# -*- coding: utf-8 -*-
"""Adds the hill's steep street (MakeNCSimpleModules.py STEEP_STREET, CSCityGround.h) to the saved L_NCBlocksHill, leaving the rest
as it is (making the level again would measure its terraces against the ground anew), writes the network again and saves the level.

  UnrealEditor.exe <project> /PCGPlugins/CSRoadNet/Houses/NCSimple/L_NCBlocksHill -ExecCmds="py <this file>"

If the level has a road of that name already, sets its points again. Quits the editor when done.
"""
import unreal

NEVER = unreal.PropertyAccessChangeNotifyMode.NEVER
ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
LEVELS = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
# As MakeNCSimpleModules.py: the street, its prefab and upgrade.
STEEP_STREET = ((200.0, 100.0, 6.0), (290.0, 100.0, 33.0))
NC_ROAD = "Medium Road"
NC_ROAD_UPGRADE = (0, 0x20000, 0x20000)


def log(text):
    unreal.log("STEEPSTREET " + text)


def run():
    actors = ACTORS.get_all_level_actors()
    networks = [a for a in actors if a.get_class().get_name() == "CSRoadNetworkActor"]
    if len(networks) != 1:
        unreal.log_error("STEEPSTREET {} road networks in the level, wanted one".format(len(networks)))
        return
    network = networks[0]
    known = [a for a in actors if a.get_actor_label() == "Steep street"]
    if known:
        road = known[0]
        log("the level has a steep street already: its points set again")
    else:
        road = ACTORS.spawn_actor_from_class(unreal.load_class(None, "/Script/CSRoadNet.CSRoadSplineActor"), unreal.Vector(0.0, 0.0, 0.0))
        road.set_actor_label("Steep street")
        keep = unreal.AttachmentRule.KEEP_WORLD
        road.attach_to_actor(network, "", keep, keep, keep, False)
    spline = road.get_editor_property("spline")
    spline.set_editor_property("prefab", NC_ROAD, notify_mode=NEVER)
    spline.set_editor_property("upgrade", unreal.IntVector(*NC_ROAD_UPGRADE), notify_mode=NEVER)
    spline.clear_spline_points(False)
    for x, y, z in STEEP_STREET:
        spline.add_spline_point(unreal.Vector(x * 100.0, y * 100.0, z * 100.0), unreal.SplineCoordinateSpace.LOCAL, False)
        spline.set_spline_point_type(spline.get_number_of_spline_points() - 1, unreal.SplinePointType.LINEAR, False)
    spline.update_spline()
    # Every tile in one go, whatever video memory another editor holds; put back before saving.
    batch, memory = network.get_editor_property("max_tiles_per_batch"), network.get_editor_property("min_free_video_memory")
    network.set_editor_property("max_tiles_per_batch", 0, notify_mode=NEVER)
    network.set_editor_property("min_free_video_memory", 0, notify_mode=NEVER)
    network.rebuild()
    log("{} buildings, {} ground tiles, error '{}'".format(network.get_editor_property("num_buildings"), network.get_editor_property("num_ground_tiles"),
        network.get_editor_property("last_error")))
    network.set_editor_property("max_tiles_per_batch", batch, notify_mode=NEVER)
    network.set_editor_property("min_free_video_memory", memory, notify_mode=NEVER)
    if LEVELS.save_current_level():
        log("saved")
    else:
        unreal.log_error("STEEPSTREET could not save the level")


try:
    run()
finally:
    unreal.SystemLibrary.quit_editor()
