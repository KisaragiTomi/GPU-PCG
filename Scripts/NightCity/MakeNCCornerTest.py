# -*- coding: utf-8 -*-
"""L_NCCornerTest: a small clean level for the ground at corners (CSCityGround.h). A network of Night City's street with the ground
instanced over it and nothing else (no buildings, terraces, paths or field):

  a crossing at the origin    a street rising 2.5 % east-west, an avenue rising 8 % north-south
  a T at (200, 0) m           the street on east, a road north from it rising 5 %
  a bend at (60, -200) m      a road on its own, 2.5 % along x to the bend, then 5 % north; low enough that the ground between it and
                              the avenue's end (63 m, 3.5 m apart) is gentle too

  UnrealEditor.exe <project> -ExecCmds="py <this file>"

Makes the level if it is not there, else sets its network and its roads' points as below again; quits the editor when done. Photographed
by NCSlopeShots.py.
The network lays out batch buildings, every plot left empty: it writes the ground once those are written, so without them there is none.
"""
import unreal

NEVER = unreal.PropertyAccessChangeNotifyMode.NEVER
ASSETS = unreal.EditorAssetLibrary
ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
LEVELS = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
PATH = "/PCGPlugins/CSRoadNet/Houses/NCSimple/L_NCCornerTest"
TEMPLATE = "/Engine/Maps/Templates/Template_Default"
GROUND_KIT = "/PCGPlugins/CSRoadNet/Houses/NCSimple/DA_NCSimple_Ground"
BUILDING_KIT = "/PCGPlugins/CSRoadNet/Houses/NCSimple/DA_NCSimple_Styles"
# As MakeNCSimpleModules.py: Night City's street, wide sidewalks.
NC_ROAD = "Medium Road"
NC_ROAD_UPGRADE = (0, 0x20000, 0x20000)
# Roads: (label, [(x, y, z) m]).
ROADS = (("Street", ((-90.0, 0.0, -2.25), (0.0, 0.0, 0.0), (200.0, 0.0, 5.0), (290.0, 0.0, 7.25))),
         ("Avenue", ((0.0, -90.0, -7.2), (0.0, 0.0, 0.0), (0.0, 90.0, 7.2))),
         ("T road", ((200.0, 0.0, 5.0), (200.0, 90.0, 9.5))),
         ("Bend", ((-90.0, -200.0, -12.0), (60.0, -200.0, -8.25), (60.0, -110.0, -3.75))))


def log(text):
    unreal.log("CORNERTEST " + text)


def set_network(network):
    for prop, value in (("local_update", True), ("tile_size", 64.0), ("batch_buildings", True), ("building_kit", unreal.load_asset(BUILDING_KIT)),
                        ("build_ground", True), ("ground_kit", unreal.load_asset(GROUND_KIT))):
        network.set_editor_property(prop, value, notify_mode=NEVER)
    lots = network.get_editor_property("lots")
    lots.set_editor_property("vacancy", 1.0)
    network.set_editor_property("lots", lots, notify_mode=NEVER)


def rebuild_and_save(network):
    # Every tile in one go, whatever video memory another editor holds; put back before saving.
    batch, memory = network.get_editor_property("max_tiles_per_batch"), network.get_editor_property("min_free_video_memory")
    network.set_editor_property("max_tiles_per_batch", 0, notify_mode=NEVER)
    network.set_editor_property("min_free_video_memory", 0, notify_mode=NEVER)
    network.rebuild()
    log("{} ground tiles, error '{}'".format(network.get_editor_property("num_ground_tiles"), network.get_editor_property("last_error")))
    network.set_editor_property("max_tiles_per_batch", batch, notify_mode=NEVER)
    network.set_editor_property("min_free_video_memory", memory, notify_mode=NEVER)
    if LEVELS.save_current_level():
        log("saved " + PATH)
    else:
        unreal.log_error("CORNERTEST could not save " + PATH)


def run():
    if ASSETS.does_asset_exist(PATH):
        if not LEVELS.load_level(PATH):
            unreal.log_error("CORNERTEST could not open {}".format(PATH))
            return
        networks = [a for a in ACTORS.get_all_level_actors() if a.get_class().get_name() == "CSRoadNetworkActor"]
        if len(networks) != 1:
            unreal.log_error("CORNERTEST {} road networks in {}, wanted one".format(len(networks), PATH))
            return
        set_network(networks[0])
        set_roads(networks[0])
        rebuild_and_save(networks[0])
        return
    if not LEVELS.new_level_from_template(PATH, TEMPLATE):
        unreal.log_error("CORNERTEST could not create {}".format(PATH))
        return
    for actor in ACTORS.get_all_level_actors():
        component = actor.get_component_by_class(unreal.StaticMeshComponent) if isinstance(actor, unreal.StaticMeshActor) else None
        mesh = component.get_editor_property("static_mesh") if component else None
        if mesh and mesh.get_name() == "SM_Template_Map_Floor":
            ACTORS.destroy_actor(actor)
    network = ACTORS.spawn_actor_from_class(unreal.load_class(None, "/Script/CSRoadNet.CSRoadNetworkActor"), unreal.Vector(0.0, 0.0, 0.0))
    network.set_actor_label("Corner test roads")
    set_network(network)
    set_roads(network)
    rebuild_and_save(network)


def set_roads(network):
    """Each of ROADS, as a road spline under the network: the one of that name there, or a new one."""
    road_class = unreal.load_class(None, "/Script/CSRoadNet.CSRoadSplineActor")
    keep = unreal.AttachmentRule.KEEP_WORLD
    known = {a.get_actor_label(): a for a in ACTORS.get_all_level_actors() if a.get_class().get_name() == "CSRoadSplineActor"}
    for label, points in ROADS:
        road = known.get(label)
        if not road:
            road = ACTORS.spawn_actor_from_class(road_class, unreal.Vector(0.0, 0.0, 0.0))
            road.set_actor_label(label)
            road.attach_to_actor(network, "", keep, keep, keep, False)
        spline = road.get_editor_property("spline")
        spline.set_editor_property("prefab", NC_ROAD, notify_mode=NEVER)
        spline.set_editor_property("upgrade", unreal.IntVector(*NC_ROAD_UPGRADE), notify_mode=NEVER)
        spline.clear_spline_points(False)
        for x, y, z in points:
            spline.add_spline_point(unreal.Vector(x * 100.0, y * 100.0, z * 100.0), unreal.SplineCoordinateSpace.LOCAL, False)
            spline.set_spline_point_type(spline.get_number_of_spline_points() - 1, unreal.SplinePointType.LINEAR, False)
        spline.update_spline()


try:
    run()
finally:
    unreal.SystemLibrary.quit_editor()
