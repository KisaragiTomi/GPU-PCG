# -*- coding: utf-8 -*-
"""The review level for air blocks over the street and building styles (CSCityAirLots.h, CSCityFacade.h):
/PCGPlugins/CSRoadNet/Houses/NCSimple/L_NCAirBlocks.

Two streets of NCSimple buildings (ACSCityStreetActor, the C street-wall fabric): a 12 m street and an 8 m lane 60 m north of it,
each 120 m long, both with air blocks over them. The street's own kit is DA_NCSimple_Concrete; its one style kit
DA_NCSimple_Glass. The city field paints style 1 over the east half (x >= 60 m), so the buildings and blocks there vote for glass.
Shot_ cameras: down each street at a pedestrian's height, up at the blocks from the sidewalk, over the style border, from above.
NCPlacementShots.py takes the shots.

  UnrealEditor-Cmd <project> -ExecutePythonScript=<this file> -unattended -RenderOffscreen "-NoZenAutoLaunch=127.0.0.1:8558"

Made when missing, or again with NCAIR_LEVEL=1.
"""
import os

import unreal

FOLDER = "/PCGPlugins/CSRoadNet/Houses/NCSimple"
LEVEL = FOLDER + "/L_NCAirBlocks"
TEMPLATE = "/Engine/Maps/Templates/Template_Default"
ALWAYS = unreal.PropertyAccessChangeNotifyMode.ALWAYS
NEVER = unreal.PropertyAccessChangeNotifyMode.NEVER
ASSETS = unreal.EditorAssetLibrary
ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
LEVELS = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
LENGTH = 12000.0
# (label, y of the street's middle, width in m)
STREETS = (("Street12", 0.0, 12.0), ("Lane8", 6000.0, 8.0))


def log(text):
    unreal.log("NCAIR " + text)


def fail(text):
    unreal.log_error("NCAIR " + text)


def camera(label, eye, target, fov=70.0):
    actor = ACTORS.spawn_actor_from_class(unreal.CameraActor, eye, unreal.MathLibrary.find_look_at_rotation(eye, target))
    actor.set_actor_label(label)
    actor.get_editor_property("camera_component").set_editor_property("field_of_view", fov)


def make_level():
    if ASSETS.does_asset_exist(LEVEL):
        if os.environ.get("NCAIR_LEVEL") != "1":
            log("{} exists; NCAIR_LEVEL=1 makes it again".format(LEVEL))
            return
        ASSETS.delete_asset(LEVEL)
    if not LEVELS.new_level_from_template(LEVEL, TEMPLATE):
        fail("could not create " + LEVEL)
        return
    for actor in ACTORS.get_all_level_actors():
        component = actor.get_component_by_class(unreal.StaticMeshComponent) if isinstance(actor, unreal.StaticMeshActor) else None
        mesh = component.get_editor_property("static_mesh") if component else None
        if mesh and mesh.get_name() == "SM_Template_Map_Floor":
            ACTORS.destroy_actor(actor)
        elif isinstance(actor, unreal.DirectionalLight):
            # A low sun from the south-west, so that the blocks' undersides are in shade and their fronts lit.
            actor.set_actor_rotation(unreal.Rotator(0.0, -35.0, 30.0), False)
    ground = ACTORS.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(LENGTH * 0.5, 3000.0, 0.0))
    ground.set_actor_label("Ground")
    ground.set_actor_scale3d(unreal.Vector(LENGTH / 100.0 + 60.0, 160.0, 1.0))
    component = ground.get_component_by_class(unreal.StaticMeshComponent)
    component.set_editor_property("static_mesh", unreal.load_asset("/Engine/BasicShapes/Plane"))
    component.set_material(0, unreal.load_asset("/Engine/BasicShapes/BasicShapeMaterial"))

    concrete = unreal.load_asset(FOLDER + "/DA_NCSimple_Concrete")
    glass = unreal.load_asset(FOLDER + "/DA_NCSimple_Glass")
    if not concrete or not glass:
        fail("missing the NCSimple kits")
        return
    field = ACTORS.spawn_actor_from_class(unreal.CSCityFieldActor, unreal.Vector(LENGTH * 0.5, 3000.0, 0.0))
    field.set_actor_label("CityField")
    # Style 1 (the street's first style kit, glass) over the east half of both streets.
    field.set_building_style_in_box(unreal.Vector2D(LENGTH * 0.5, -4000.0), unreal.Vector2D(LENGTH + 4000.0, 10000.0), 1)

    street_class = unreal.load_class(None, "/Script/CSRoadNet.CSCityStreetActor")
    for label, y, width in STREETS:
        street = ACTORS.spawn_actor_from_class(street_class, unreal.Vector(0.0, y, 0.0), unreal.Rotator(0.0, 0.0, 0.0))
        street.set_actor_label(label)
        street.set_editor_property("fabric", unreal.CSCityFabric.STREET_WALL, notify_mode=ALWAYS)
        street.set_editor_property("vacancy", 0.0, notify_mode=NEVER)
        street.set_editor_property("street_width", width, notify_mode=NEVER)
        street.set_editor_property("on_ground", False, notify_mode=NEVER)
        street.set_editor_property("kit", concrete, notify_mode=NEVER)
        street.set_editor_property("style_kits", [glass], notify_mode=NEVER)
        air = street.get_editor_property("air_blocks")
        air.set_editor_property("enabled", True)
        air.set_editor_property("chance", 0.7)
        street.set_editor_property("air_blocks", air, notify_mode=NEVER)
        spline = street.get_editor_property("street")
        spline.set_spline_points([unreal.Vector(0.0, y, 0.0), unreal.Vector(LENGTH, y, 0.0)], unreal.SplineCoordinateSpace.WORLD, True)
        # Rebuild is not a UFUNCTION: a property change with the notice lays it out again.
        street.set_editor_property("seed", street.get_editor_property("seed"), notify_mode=ALWAYS)
        log("{}: {} buildings, {} air blocks".format(label, street.get_editor_property("num_buildings"), street.get_editor_property("num_air_blocks")))

    # Down the 12 m street at a pedestrian's eye on its south sidewalk, both halves; up at the blocks; over the border; from above.
    camera("Shot_01_StreetConcrete", unreal.Vector(800.0, -480.0, 170.0), unreal.Vector(4000.0, 0.0, 900.0))
    camera("Shot_02_StreetGlass", unreal.Vector(7200.0, -480.0, 170.0), unreal.Vector(10400.0, 0.0, 900.0))
    camera("Shot_03_LookUp", unreal.Vector(3000.0, -350.0, 170.0), unreal.Vector(3600.0, 200.0, 1400.0), 90.0)
    camera("Shot_04_Lane", unreal.Vector(800.0, 6000.0 - 300.0, 170.0), unreal.Vector(4500.0, 6000.0, 800.0))
    # Down the 12 m street from over its middle, concrete in front and glass past the border at 60 m; the lit north side shows
    # the kits' bays (3 m against 6 m) best.
    camera("Shot_05_Border", unreal.Vector(2800.0, 0.0, 2400.0), unreal.Vector(9000.0, 400.0, 900.0))
    camera("Shot_06_Above", unreal.Vector(-2500.0, -4500.0, 6500.0), unreal.Vector(5000.0, 3000.0, 0.0), 60.0)
    if not LEVELS.save_current_level():
        fail("could not save " + LEVEL)
        return
    log("saved " + LEVEL)


make_level()
log("done")
