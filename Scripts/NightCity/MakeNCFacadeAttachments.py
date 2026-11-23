# -*- coding: utf-8 -*-
"""Air conditioners and signs on the walls of the NCSimple buildings (CSCityFacade.h, attachments).

1. Each piece's placement, written into its own data asset (UCSCityAttachmentProfile.Placement,
   /PCGPlugins/CSRoadNet/Props/Attachment/DA_Attachment_NCProp_*): the category a wall region must allow, the height it is
   most at home at (its wall mount anchor above the building's base) and how far from it it still goes, its lowest and
   highest, the room it keeps, and for an air conditioner the bracket that holds it. After this the assets are the authority:
   edit them in the editor; rerunning the script sets the table's values again.
2. The pieces, their weights and the density on the seven NCSimple facade kits (DA_NCSimple_*; the ground kit is not one).
3. The review level /PCGPlugins/CSRoadNet/Houses/NCSimple/L_NCFacadeAttachments: a building of each kit with a Shot_ camera
   each (NCPlacementShots.py takes them). Made when missing, or again with NCATTACH_LEVEL=1.

  UnrealEditor-Cmd <project> -ExecutePythonScript=<this file> -unattended -RenderOffscreen "-NoZenAutoLaunch=127.0.0.1:8558"

The props and their anchors come from MakeNCSimpleProps.py and MakeNCSimpleAttachmentAssets.py; the walls' regions from
MakeNCSimpleModules.py (NCSIMPLE_STEP=placement).
"""
import math
import os

import unreal

PROPS = "/PCGPlugins/CSRoadNet/Props/Attachment"
FOLDER = "/PCGPlugins/CSRoadNet/Houses/NCSimple"
LEVEL = FOLDER + "/L_NCFacadeAttachments"
TEMPLATE = "/Engine/Maps/Templates/Template_Default"
NEVER = unreal.PropertyAccessChangeNotifyMode.NEVER
ASSETS = unreal.EditorAssetLibrary
ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
LEVELS = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)

# Heights (cm) are of the piece's wall mount anchor above the building's base; spread 0 is any height alike. The ground storey
# is 450 tall, its shop sign band 340-390 with 60 of wall over it; a sign board's anchor is 40 above its bottom, a blade's and
# a banner's about 150, a billboard's about 105, an air conditioner's (its bracket's) about 40 under the unit's bottom.
#   piece               category          preferred spread lowest highest clearance bracket
PLACEMENT = {
    "AC_D_W83":         ("AirConditioner",   0.0,    0.0, 250.0, 0.0, 10.0, "AC_Bracket_W88"),
    "AC_A_W142":        ("AirConditioner",   0.0,    0.0, 250.0, 0.0, 10.0, "AC_Bracket_W88"),
    "AC_E_W150":        ("AirConditioner",   0.0,    0.0, 250.0, 0.0, 10.0, "AC_Bracket_W138"),
    "Sign_Board_W300":  ("Sign",           395.0,   60.0, 300.0, 0.0, 15.0, None),
    "Sign_NeonArm_W80": ("Sign",           400.0,  250.0, 280.0, 0.0, 15.0, None),
    "Sign_Blade_H300":  ("Sign",           700.0,  300.0, 450.0, 0.0, 15.0, None),
    "Sign_Banner_H300": ("Sign",           650.0,  300.0, 450.0, 0.0, 15.0, None),
    "Billboard_W640":   ("Sign",           800.0,  400.0, 600.0, 0.0, 20.0, None),
}
# Each piece is tried DENSITY x its weight times a square metre of wall that allows it, then kept at its height's odds. The
# shop sign fits only a 30 cm band of anchor heights (its 80 within the 110 of sign band and wall over the shop front), so it is
# tried the most; the air conditioners, at any height, the least.
WEIGHTS = {"AC_D_W83": 1.5, "AC_A_W142": 1.2, "AC_E_W150": 0.8, "Sign_Board_W300": 40.0, "Sign_NeonArm_W80": 10.0,
           "Sign_Blade_H300": 4.0, "Sign_Banner_H300": 4.0, "Billboard_W640": 2.0}
KITS = ("DA_NCSimple_Concrete", "DA_NCSimple_Glass", "DA_NCSimple_Round", "DA_NCSimple_RoundLarge", "DA_NCSimple_Chamfer",
        "DA_NCSimple_Pilotis", "DA_NCSimple_Styles")
# Tries per square metre for a unit of weight.
DENSITY = 0.02

# The review level: (label, kit, width, depth, height in m, shape, stack, overhang), 50 m apart along X.
BUILDINGS = (
    ("Concrete tall", "DA_NCSimple_Concrete", 18, 12, 48, "BOX", "NONE", "AUTO"),
    ("Concrete low", "DA_NCSimple_Concrete", 15, 9, 9, "BOX", "NONE", "AUTO"),
    ("Glass box", "DA_NCSimple_Glass", 24, 18, 24, "BOX", "NONE", "AUTO"),
    ("Round box", "DA_NCSimple_Round", 18, 12, 21, "BOX", "NONE", "AUTO"),
    ("Large round", "DA_NCSimple_RoundLarge", 24, 18, 21, "BOX", "NONE", "AUTO"),
    ("Chamfer L", "DA_NCSimple_Chamfer", 24, 18, 21, "L", "NONE", "AUTO"),
    ("Pilotis front", "DA_NCSimple_Pilotis", 36, 24, 25, "BOX", "OVERHANG", "FRONT"),
    ("Styles setback", "DA_NCSimple_Styles", 24, 18, 37, "BOX", "SETBACK", "AUTO"),
)
SPACING = 5000.0


def log(text):
    unreal.log("NCATTACH " + text)


def fail(text):
    unreal.log_error("NCATTACH " + text)


def profile(name):
    return unreal.load_asset("{}/DA_Attachment_NCProp_{}".format(PROPS, name))


def set_placements():
    """Each piece's placement into its data asset; saved when it changed."""
    for name, (category, preferred, spread, lowest, highest, clearance, bracket) in PLACEMENT.items():
        piece = profile(name)
        if not piece:
            fail("no profile for " + name)
            continue
        support = profile(bracket) if bracket else None
        if bracket and not support:
            fail("no profile for {}'s bracket {}".format(name, bracket))
            continue
        placement = piece.get_editor_property("placement")
        before = (str(placement.get_editor_property("category")), placement.get_editor_property("preferred_height"), placement.get_editor_property("height_spread"),
                  placement.get_editor_property("min_height"), placement.get_editor_property("max_height"), placement.get_editor_property("clearance"),
                  placement.get_editor_property("support"))
        placement.set_editor_property("category", category)
        placement.set_editor_property("preferred_height", preferred)
        placement.set_editor_property("height_spread", spread)
        placement.set_editor_property("min_height", lowest)
        placement.set_editor_property("max_height", highest)
        placement.set_editor_property("clearance", clearance)
        placement.set_editor_property("support", support)
        after = (category, preferred, spread, lowest, highest, clearance, support)
        if before == after:
            log("{}: as it was".format(name))
            continue
        piece.set_editor_property("placement", placement)
        error = piece.validate_data()
        if error is None or error:
            fail("{}: does not validate ({})".format(name, error))
            continue
        if not ASSETS.save_loaded_asset(piece, False):
            fail("could not save " + piece.get_path_name())
            continue
        log("{}: {} preferred {:.0f} spread {:.0f} from {:.0f}{}".format(name, category, preferred, spread, lowest, ", on " + bracket if bracket else ""))


def set_kits():
    """The pieces on every NCSimple facade kit; each kit's problems, if any, logged."""
    for name in KITS:
        kit = unreal.load_asset("{}/{}".format(FOLDER, name))
        if not kit:
            fail("no kit " + name)
            continue
        entries = []
        for piece_name, weight in WEIGHTS.items():
            entry = unreal.CSCityFacadeAttachment()
            entry.set_editor_property("piece", profile(piece_name))
            entry.set_editor_property("weight", weight)
            entries.append(entry)
        kit.set_editor_property("attachments", entries)
        kit.set_editor_property("attachment_density", DENSITY)
        if not ASSETS.save_loaded_asset(kit, False):
            fail("could not save " + kit.get_path_name())
            continue
        problems = kit.check_attachments() if hasattr(kit, "check_attachments") else []
        log("{}: {} pieces{}".format(name, len(entries), "; " + " | ".join(problems) if problems else ""))


def make_level():
    if ASSETS.does_asset_exist(LEVEL):
        if os.environ.get("NCATTACH_LEVEL") != "1":
            log("{} exists; NCATTACH_LEVEL=1 makes it again".format(LEVEL))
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
            # From behind the cameras, which look from -X -Y.
            actor.set_actor_rotation(unreal.Rotator(0.0, -40.0, 45.0), False)
    ground = ACTORS.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(SPACING * (len(BUILDINGS) - 1) * 0.5, 0.0, 0.0))
    ground.set_actor_label("Ground")
    ground.set_actor_scale3d(unreal.Vector(SPACING * len(BUILDINGS) / 100.0, 120.0, 1.0))
    component = ground.get_component_by_class(unreal.StaticMeshComponent)
    component.set_editor_property("static_mesh", unreal.load_asset("/Engine/BasicShapes/Plane"))
    component.set_material(0, unreal.load_asset("/Engine/BasicShapes/BasicShapeMaterial"))

    building_class = unreal.load_class(None, "/Script/CSRoadNet.CSCityBuildingActor")
    for index, (label, kit_name, width, depth, height, shape, stack, overhang) in enumerate(BUILDINGS):
        centre = unreal.Vector(index * SPACING, 0.0, 0.0)
        actor = ACTORS.spawn_actor_from_class(building_class, centre, unreal.Rotator(0.0, 0.0, 0.0))
        actor.set_actor_label(label)
        actor.set_editor_property("height", float(height), notify_mode=NEVER)
        actor.set_editor_property("kit", unreal.load_asset("{}/{}".format(FOLDER, kit_name)), notify_mode=NEVER)
        actor.set_editor_property("mass_shape", getattr(unreal.CSCityMassShape, shape), notify_mode=NEVER)
        actor.set_editor_property("mass_stack", getattr(unreal.CSCityMassStack, stack), notify_mode=NEVER)
        actor.set_editor_property("mass_overhang", getattr(unreal.CSCityMassOverhang, overhang), notify_mode=NEVER)
        outline = actor.get_editor_property("outline")
        outline.clear_spline_points(False)
        half_x, half_y = width * 50.0, depth * 50.0
        for x, y in ((-half_x, -half_y), (half_x, -half_y), (half_x, half_y), (-half_x, half_y)):
            outline.add_spline_point(unreal.Vector(x, y, 0.0), unreal.SplineCoordinateSpace.LOCAL, False)
            outline.set_spline_point_type(outline.get_number_of_spline_points() - 1, unreal.SplinePointType.LINEAR, False)
        outline.set_closed_loop(True, False)
        outline.update_spline()
        # Two cameras: from the -X -Y corner, two sides and the corner between them in view; and square on to the -Y side, its
        # whole face in view (a horizontal field of 60 degrees is 36 upright at 16:9), where nothing that stands out of the wall
        # looks as if it lay over its neighbours.
        target = unreal.Vector(centre.x, centre.y, height * 100.0 * 0.5)
        reach = max(width * 1.3, depth * 1.3, height * 1.25) * 100.0 + 1500.0
        eye = unreal.Vector(target.x - reach * 0.62, target.y - reach * 0.78, max(target.z * 0.5, 300.0))
        cameras = [("Shot_{:02d}_{}".format(index + 1, label.replace(" ", "")), eye, unreal.MathLibrary.find_look_at_rotation(eye, target))]
        distance = max(width * 0.5 / math.tan(math.radians(30.0)), height * 0.5 / math.tan(math.radians(18.0))) * 100.0 * 1.1 + depth * 50.0
        front = unreal.Vector(centre.x, centre.y - distance, target.z)
        cameras.append(("Shot_{:02d}F_{}".format(index + 1, label.replace(" ", "")), front, unreal.Rotator(0.0, 0.0, 90.0)))
        for camera_label, location, rotation in cameras:
            camera = ACTORS.spawn_actor_from_class(unreal.CameraActor, location, rotation)
            camera.set_actor_label(camera_label)
            camera.get_editor_property("camera_component").set_editor_property("field_of_view", 60.0)
    if not LEVELS.save_current_level():
        fail("could not save " + LEVEL)
        return
    log("saved " + LEVEL)


def run():
    set_placements()
    set_kits()
    make_level()
    log("done")


run()
