# -*- coding: utf-8 -*-
"""Shots of the small levels (MakeNCSimpleModules.py), whichever is open: L_NCSlopeStreets and L_NCSlopeRoad, the buildings level
beside the slope with a plinth, a platform and steps (CSCityGround.h); L_NCFieldTest, a street under the city's field.

  UnrealEditor.exe <project> /PCGPlugins/CSRoadNet/Houses/NCSimple/L_NCSlopeStreets -ExecCmds="py <this file>"
  UnrealEditor.exe <project> /PCGPlugins/CSRoadNet/Houses/NCSimple/L_NCSlopeRoad -ExecCmds="py <this file>"
  UnrealEditor.exe <project> /PCGPlugins/CSRoadNet/Houses/NCSimple/L_NCFieldTest -ExecCmds="py <this file>"

Needs the real editor (in UnrealEditor-Cmd the captures come out black). Nothing is saved.

Output: Saved/NCSlopeShots/<level>, <view>.png and summary.json (each actor's drawn modules per slot).
"""
import json
import os

import unreal

W, H = 1600, 900
WARMUP = 48
SLOTS = ("Wall", "Window", "Door", "Corner", "Parapet", "Roof", "CornerInner", "GroundWall", "GroundWindow", "RoofCorner", "ParapetCorner", "Soffit", "Column", "Plinth", "PlinthCorner", "Platform", "Stair")
SLOTS += tuple(style + piece for style in ("Square", "Chamfer", "Round", "RoundLarge") for piece in ("Corner", "Roof", "Parapet", "Plinth"))

ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
LEVEL = world.get_name()
OUT_DIR = os.path.join(unreal.Paths.project_saved_dir(), "NCSlopeShots", LEVEL)
streets = [a for a in ACTORS.get_all_level_actors() if a.get_class().get_name() == "CSCityStreetActor"]
networks = [a for a in ACTORS.get_all_level_actors() if a.get_class().get_name() == "CSRoadNetworkActor"]
for network in networks:
    # The network does not tick in a background editor.
    network.set_editor_property("min_free_video_memory", 0)
    # All of it in one go: the ground waits for the buildings.
    network.set_editor_property("max_tiles_per_batch", 0)
    network.rebuild()
# The sun from the cameras' side, more sky, so that the shaded sides can be read. Nothing is saved.
for actor in ACTORS.get_all_level_actors():
    if isinstance(actor, unreal.DirectionalLight):
        actor.set_actor_rotation(unreal.Rotator(roll=0.0, pitch=-35.0, yaw=62.0), False)
    if isinstance(actor, unreal.SkyLight):
        actor.get_component_by_class(unreal.SkyLightComponent).set_intensity(3.0)


def street_views(name, y, rise, low_x=3000.0, high_x=9000.0):
    """A street at y (cm), rising rise (cm) over 120 m: from above, along it from the sidewalk at both ends, and one building's
    front from across the street."""
    z = lambda x: rise * x / 12000.0
    side = y - 1200.0   # the sidewalk of the street's -Y side
    return [
        (name + "_top", unreal.Vector(6000.0, y - 7000.0, 5500.0), unreal.Vector(6000.0, y, 300.0), 70.0),
        (name + "_uphill", unreal.Vector(-800.0, y - 400.0, z(0.0) + 220.0), unreal.Vector(4500.0, side - 1200.0, z(4500.0) + 200.0), 60.0),
        (name + "_downhill", unreal.Vector(12800.0, y - 400.0, z(12000.0) + 300.0), unreal.Vector(7500.0, side - 1200.0, z(7500.0) + 100.0), 60.0),
        (name + "_front", unreal.Vector(low_x, y + 300.0, z(low_x) + 900.0), unreal.Vector(low_x, side - 1400.0, z(low_x) + 100.0), 80.0),
        (name + "_front2", unreal.Vector(high_x, y + 300.0, z(high_x) + 900.0), unreal.Vector(high_x, side - 1400.0, z(high_x) + 100.0), 80.0),
        (name + "_close", unreal.Vector(low_x - 1100.0, side + 250.0, z(low_x) + 180.0), unreal.Vector(low_x + 400.0, side - 900.0, z(low_x) + 150.0), 70.0),
    ]


def field_views():
    """The street along X, stretch by stretch: from above, and each stretch from the sidewalk on its -Y side."""
    out = [("overview", unreal.Vector(10000.0, -11000.0, 9000.0), unreal.Vector(10000.0, 0.0, 500.0), 75.0)]
    for name, x in (("overhang", 2500.0), ("round", 7500.0), ("chamfer", 12500.0), ("plain", 17500.0)):
        out.append((name + "_top", unreal.Vector(x, -5000.0, 4500.0), unreal.Vector(x, 0.0, 700.0), 70.0))
        out.append((name + "_north", unreal.Vector(x, -500.0, 300.0), unreal.Vector(x, 1400.0, 800.0), 90.0))
        out.append((name + "_south", unreal.Vector(x, 500.0, 300.0), unreal.Vector(x, -1400.0, 800.0), 90.0))
    return out


def blocks_views():
    """Four blocks 100 m across on a hill: from above, each block's free ground from above and from its street (named by the gap styles they
    were painted with, now their ground prop types: rich, snack street, half of each, nothing), then the field's maps."""
    out = [("overview", unreal.Vector(-6000.0, -8000.0, 12000.0), unreal.Vector(10000.0, 10000.0, 200.0), 65.0),
           ("overview_ne", unreal.Vector(27000.0, 27000.0, 9000.0), unreal.Vector(10000.0, 10000.0, 600.0), 65.0),
           ("top", unreal.Vector(10000.0, 10000.0, 26000.0), unreal.Vector(10000.0, 10001.0, 0.0), 60.0)]
    for name, x, y, z in (("planter", 5000.0, 5000.0, 300.0), ("market", 15000.0, 5000.0, 400.0), ("mixed", 5000.0, 15000.0, 700.0), ("empty", 15000.0, 15000.0, 800.0)):
        out.append((name + "_top", unreal.Vector(x, y - 3500.0, z + 4000.0), unreal.Vector(x, y, z), 70.0))
        out.append((name + "_yard", unreal.Vector(x - 2200.0, y - 2200.0, z + 500.0), unreal.Vector(x + 800.0, y + 800.0, z), 75.0))
    # A vacant plot from the street in the market, and the seam where the middle of the third block is raised.
    out.append(("market_street", unreal.Vector(15000.0, 1100.0, 330.0), unreal.Vector(15000.0, 3000.0, 400.0), 75.0))
    out.append(("mixed_raised", unreal.Vector(5000.0, 9500.0, 4500.0), unreal.Vector(5000.0, 15000.0, 900.0), 60.0))
    # Both sides of the avenue at x = 100 m, 9 m up there: where the ground meets its edge.
    out.append(("edge_east", unreal.Vector(10200.0, 15000.0, 1250.0), unreal.Vector(11400.0, 15200.0, 900.0), 60.0))
    out.append(("edge_west", unreal.Vector(9800.0, 15000.0, 1250.0), unreal.Vector(8600.0, 15200.0, 900.0), 60.0))
    # The terraces and paths (MakeNCSimpleModules.add_blocks_terraces): the first block's plaza and its paths, the podium along the second
    # block's street with buildings on it, the path over the third block's raised middle, the fourth block's sunk plaza.
    out += [("plaza", unreal.Vector(5000.0, 2400.0, 4300.0), unreal.Vector(5000.0, 5200.0, 525.0), 65.0),
            ("plaza_path", unreal.Vector(5300.0, 300.0, 600.0), unreal.Vector(5000.0, 4000.0, 350.0), 70.0),
            ("podium", unreal.Vector(12500.0, -2800.0, 1300.0), unreal.Vector(14000.0, 1800.0, 450.0), 65.0),
            ("podium_stairs", unreal.Vector(14400.0, -700.0, 650.0), unreal.Vector(14000.0, 1500.0, 450.0), 70.0),
            ("mound_path", unreal.Vector(5600.0, 10300.0, 1250.0), unreal.Vector(5000.0, 14000.0, 800.0), 70.0),
            ("sunk", unreal.Vector(15000.0, 12600.0, 3400.0), unreal.Vector(15000.0, 15000.0, 750.0), 65.0),
            ("sunk_path", unreal.Vector(14000.0, 15700.0, 1000.0), unreal.Vector(16500.0, 15000.0, 780.0), 70.0)]
    # The second block's outer corner, where its street and avenue end: the strip between the roads' rails and the ground's walls.
    out += [("corner_se", unreal.Vector(17000.0, 3200.0, 1700.0), unreal.Vector(19700.0, 300.0, 450.0), 65.0),
            ("corner_se_low", unreal.Vector(18200.0, 1150.0, 560.0), unreal.Vector(19600.0, 950.0, 420.0), 70.0),
            ("corner_se_top", unreal.Vector(19300.0, 700.0, 2600.0), unreal.Vector(19300.0, 701.0, 0.0), 60.0)]
    # Sidewalks' outer edges close up, where the ground used to stand over them (CSCityGround.h): the south-west bend's outside, the
    # west road's edge on the hill, a path's end at the street, and a crossing's corner where the sidewalk ramps down.
    out += [("sidewalk_bend_sw", unreal.Vector(900.0, 300.0, 280.0), unreal.Vector(-200.0, -500.0, 0.0), 70.0),
            ("sidewalk_edge_w", unreal.Vector(-300.0, 10100.0, 480.0), unreal.Vector(-1300.0, 10900.0, 300.0), 70.0),
            ("sidewalk_path", unreal.Vector(13300.0, 400.0, 460.0), unreal.Vector(14000.0, 1300.0, 270.0), 70.0),
            ("sidewalk_corner", unreal.Vector(9500.0, 10500.0, 1000.0), unreal.Vector(8800.0, 11250.0, 790.0), 70.0)]
    # The planter block's four corners from above, close: the bands along the sidewalks' outer edges round the bends (CSCityGround.h
    # 15.13). Each looks at the block's corner, 12 m in from the crossing both ways (Medium Road with wide sidewalks is 24 m), from 9 m up.
    for name, x, y, z, sx, sy in (("corner_sw", 0.0, 0.0, 0.0, 1, 1), ("corner_se_planter", 10000.0, 0.0, 200.0, -1, 1),
                                  ("corner_nw", 0.0, 10000.0, 300.0, 1, -1), ("corner_ne", 10000.0, 10000.0, 800.0, -1, -1)):
        cx, cy = x + sx * 1200.0, y + sy * 1200.0
        out.append((name + "_close", unreal.Vector(cx + sx * 900.0, cy + sy * 900.0, z + 900.0), unreal.Vector(cx - sx * 100.0, cy - sy * 100.0, z), 70.0))
    # The steep street (CSCityGround.h, AddBlocksSteepStreet.py): east from (200, 100) m, 6 to 24 m up; the ground by it in levels, by
    # the avenue it leaves following the avenue. And the outside of the hill's south-west bend from above: the face filling the margin's round
    # turn in to a right angle.
    out += [("steep_top", unreal.Vector(24500.0, 4000.0, 6500.0), unreal.Vector(24500.0, 10000.0, 1500.0), 70.0),
            ("steep_up", unreal.Vector(19000.0, 8200.0, 1500.0), unreal.Vector(27000.0, 9200.0, 2000.0), 70.0),
            ("bend_sw_out", unreal.Vector(-2600.0, -2600.0, 1500.0), unreal.Vector(-900.0, -900.0, 0.0), 70.0)]
    out += [("map_prop_type", unreal.Vector(10000.0, 10000.0, 26000.0), unreal.Vector(10000.0, 10001.0, 0.0), 60.0),
            ("map_elevation", unreal.Vector(10000.0, 10000.0, 26000.0), unreal.Vector(10000.0, 10001.0, 0.0), 60.0)]
    return out


def terraces_views():
    """L_NCTerraces: from above, along the sloping street's terrace from its sidewalk, each of the others close, then the outlines on the map."""
    return [("overview", unreal.Vector(-3000.0, -6000.0, 9000.0), unreal.Vector(6000.0, 8000.0, 0.0), 65.0),
            ("top", unreal.Vector(6000.0, 9000.0, 24000.0), unreal.Vector(6000.0, 9001.0, 0.0), 60.0),
            ("street_terrace", unreal.Vector(1500.0, 950.0, 400.0), unreal.Vector(8000.0, 1600.0, 120.0), 70.0),
            ("street_stairs", unreal.Vector(6000.0, -800.0, 500.0), unreal.Vector(6000.0, 1500.0, 150.0), 65.0),
            # The stairs cut into the terrace, in their well, from the sidewalk and from above.
            ("street_well", unreal.Vector(6450.0, 300.0, 420.0), unreal.Vector(6000.0, 1350.0, 160.0), 70.0),
            ("street_well_top", unreal.Vector(6000.0, 1150.0, 1400.0), unreal.Vector(6000.0, 1151.0, 0.0), 60.0),
            # The ground south of the sloping street: level, a flight at a time, walls between, and along the sidewalk.
            ("street_levels", unreal.Vector(1000.0, -3200.0, 900.0), unreal.Vector(7000.0, -800.0, 100.0), 65.0),
            ("levels_top", unreal.Vector(6000.0, -2500.0, 5500.0), unreal.Vector(6000.0, -2499.0, 0.0), 60.0),
            ("turned", unreal.Vector(4500.0 - 2500.0, 5500.0 - 2500.0, 1300.0), unreal.Vector(4500.0, 5500.0, 200.0), 65.0),
            # Its south-west end, up the path's way: the stairs in their well.
            ("turned_stairs", unreal.Vector(3288.0, 4800.0, 450.0), unreal.Vector(3980.0, 5200.0, 150.0), 70.0),
            # Not from the south, where the path comes in: from there the camera looks down the stairs at their own slope and they vanish.
            ("octagon_in", unreal.Vector(9000.0, 6900.0, 150.0), unreal.Vector(9000.0, 5900.0, 0.0), 70.0),
            ("octagon_north", unreal.Vector(9000.0, 9200.0, 900.0), unreal.Vector(9000.0, 6200.0, -50.0), 70.0),
            ("nested", unreal.Vector(2500.0, 8500.0, 1200.0), unreal.Vector(2500.0, 12500.0, 300.0), 65.0),
            ("cut", unreal.Vector(5000.0, 15500.0, 1500.0), unreal.Vector(8000.0, 14000.0, 150.0), 65.0),
            ("map_terrace", unreal.Vector(6000.0, 9000.0, 24000.0), unreal.Vector(6000.0, 9001.0, 0.0), 60.0)]


def corner_test_views():
    """L_NCCornerTest (MakeNCCornerTest.py, CSCityGround.h): a crossing at the origin (street 2.5 %, avenue 8 %), a T at (200, 0) m, a
    bend at (60, -200) m; each corner from above, close (Medium Road with wide sidewalks is 24 m: 12 m in from the crossing both ways, from 9 m
    up), the bend's outside and inside, and one low view up the avenue."""
    out = [("overview", unreal.Vector(5000.0, -36000.0, 20000.0), unreal.Vector(7000.0, -6000.0, 0.0), 65.0),
           ("top", unreal.Vector(7000.0, -6000.0, 34000.0), unreal.Vector(7000.0, -5999.0, 0.0), 70.0)]
    for name, x, y, z, sx, sy in (("cross_ne", 0.0, 0.0, 0.0, 1, 1), ("cross_nw", 0.0, 0.0, 0.0, -1, 1), ("cross_se", 0.0, 0.0, 0.0, 1, -1),
                                  ("cross_sw", 0.0, 0.0, 0.0, -1, -1), ("t_ne", 20000.0, 0.0, 500.0, 1, 1), ("t_nw", 20000.0, 0.0, 500.0, -1, 1),
                                  ("bend_in", 6000.0, -20000.0, 375.0, -1, 1)):
        cx, cy = x + sx * 1200.0, y + sy * 1200.0
        out.append((name, unreal.Vector(cx + sx * 900.0, cy + sy * 900.0, z + 900.0), unreal.Vector(cx - sx * 100.0, cy - sy * 100.0, z), 70.0))
    out += [("bend_out", unreal.Vector(6000.0 + 2600.0, -20000.0 - 2600.0, 375.0 + 1500.0), unreal.Vector(6000.0 + 900.0, -20000.0 - 900.0, 375.0), 70.0),
            ("bend_out_top", unreal.Vector(6000.0 + 1300.0, -20000.0 - 1300.0, 375.0 + 3500.0), unreal.Vector(6000.0 + 1300.0, -20000.0 - 1299.0, 0.0), 60.0),
            ("avenue_up", unreal.Vector(2200.0, -8000.0, -100.0), unreal.Vector(1500.0, 0.0, 0.0), 70.0)]
    return out


def corner_test_holes_views():
    """Straight down onto each junction and the bend, for NCSLOPE_HOLES."""
    return [("cross", unreal.Vector(0.0, 0.0, 6000.0), unreal.Vector(0.0, 1.0, 0.0), 60.0),
            ("tee", unreal.Vector(20000.0, 0.0, 6000.0), unreal.Vector(20000.0, 1.0, 0.0), 60.0),
            ("bend", unreal.Vector(6000.0, -20000.0, 6000.0), unreal.Vector(6000.0, -19999.0, 0.0), 60.0),
            ("avenue", unreal.Vector(0.0, -6000.0, 6000.0), unreal.Vector(0.0, -5999.0, 0.0), 60.0)]


# A view named so shows the field's map of that channel.
MAP_VIEWS = {"map_prop_type": "PROP_TYPE", "map_elevation": "ELEVATION", "map_corner": "CORNER_STYLE", "map_overhang": "OVERHANG", "map_terrace": "TERRACE"}

if LEVEL == "L_NCFieldTest":
    views = field_views()
elif LEVEL == "L_NCBlocksHill":
    views = blocks_views()
elif LEVEL == "L_NCTerraces":
    views = terraces_views()
elif LEVEL == "L_NCCornerTest":
    views = corner_test_views()
elif LEVEL == "L_NCSlopeStreets":
    views = [("overview", unreal.Vector(-5000.0, -9000.0, 11000.0), unreal.Vector(6000.0, 13000.0, 0.0), 65.0)]
    views += street_views("round", 0.0, 480.0) + street_views("pilotis", 13000.0, 480.0) + street_views("chamfer", 26000.0, 960.0)
else:
    views = [("overview", unreal.Vector(-5000.0, -6000.0, 9000.0), unreal.Vector(6000.0, 6500.0, 0.0), 65.0)]
    views += street_views("batch", 0.0, 600.0) + street_views("hung", 13000.0, 600.0)

# NCSLOPE_SLANT=<cm>: L_NCCornerTest with a parallelogram of the height map painted at that height across the street's north edge east of
# the crossing, its sides at 60 degrees to the street: how the walls meet the road's edge at a slant, the higher level in the acute angle at
# the west side and in the obtuse one at the east (CSCityGround.h). Not saved.
if os.environ.get("NCSLOPE_SLANT") and LEVEL == "L_NCCornerTest":
    OUT_DIR = OUT_DIR + "_slant"
    field = [a for a in ACTORS.get_all_level_actors() if a.get_class().get_name() == "CSCityFieldActor"][0]
    field.set_terrace_in_polygon([unreal.Vector2D(4500.0, 300.0), unreal.Vector2D(7500.0, 300.0), unreal.Vector2D(8500.0, 2032.0), unreal.Vector2D(5500.0, 2032.0)],
                                 float(os.environ["NCSLOPE_SLANT"]))
    for network in networks:
        network.rebuild()
    # The street's north edge is at y = 12 m; the sides cross it at x = 50.2 and 80.2 m, the street there 1.3 and 2 m up.
    views = [("slant_overview", unreal.Vector(6500.0, -2200.0, 2600.0), unreal.Vector(6500.0, 1400.0, 150.0), 70.0)]
    for name, x, z in (("slant_w", 5020.0, 130.0), ("slant_e", 8020.0, 200.0)):
        views += [(name + "_top", unreal.Vector(x, 1250.0, z + 900.0), unreal.Vector(x, 1251.0, z), 60.0),
                  (name + "_road", unreal.Vector(x - 300.0, 300.0, z + 350.0), unreal.Vector(x, 1250.0, z), 70.0),
                  (name + "_ground", unreal.Vector(x + 250.0, 2300.0, z + 450.0), unreal.Vector(x, 1200.0, z), 70.0)]

# NCSLOPE_CAM="x,y,z,pitch,yaw[,fov]": one view from there (an editor viewport's camera, say), out to <level>_cam.
if os.environ.get("NCSLOPE_CAM"):
    OUT_DIR = OUT_DIR + "_cam"
    c = [float(v) for v in os.environ["NCSLOPE_CAM"].split(",")]
    at = unreal.Vector(c[0], c[1], c[2])
    ahead = unreal.Rotator(roll=0.0, pitch=c[3], yaw=c[4]).get_forward_vector()
    views = [("cam", at, at + ahead * 1000.0, c[5] if len(c) > 5 else 90.0)]

# NCSLOPE_HOLES=1: where the ground does not reach. A magenta floor 50 m down shows through wherever nothing covers it, and the views are
# straight down onto the roads' edges (and one along an edge, low), out to <level>_holes.
if os.environ.get("NCSLOPE_HOLES") == "1":
    OUT_DIR = OUT_DIR + "_holes"
    floor = ACTORS.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(10000.0, 10000.0, -5000.0))
    floor.set_actor_scale3d(unreal.Vector(2000.0, 2000.0, 1.0))
    floor_mesh = floor.get_component_by_class(unreal.StaticMeshComponent)
    floor_mesh.set_editor_property("static_mesh", unreal.load_asset("/Engine/BasicShapes/Plane"))
    tint = floor_mesh.create_dynamic_material_instance(0, unreal.load_asset("/PCGPlugins/CSRoadNet/Houses/Facade/M_FacadeKit"))
    tint.set_vector_parameter_value("Colour", unreal.LinearColor(1.0, 0.0, 1.0, 1.0))
    floor_mesh.set_cast_shadow(False)
    views = [("street0_x50", unreal.Vector(5000.0, 900.0, 1800.0), unreal.Vector(5000.0, 901.0, 0.0), 60.0),
             ("street0_x150", unreal.Vector(15000.0, 900.0, 2100.0), unreal.Vector(15000.0, 901.0, 0.0), 60.0),
             ("avenue100_y50", unreal.Vector(10000.0, 5000.0, 2200.0), unreal.Vector(10001.0, 5000.0, 0.0), 60.0),
             ("street100_x150", unreal.Vector(15000.0, 10000.0, 2500.0), unreal.Vector(15000.0, 10001.0, 0.0), 60.0),
             ("corner_se", unreal.Vector(19300.0, 700.0, 2600.0), unreal.Vector(19300.0, 701.0, 0.0), 60.0),
             ("corner_se_out", unreal.Vector(20300.0, -300.0, 3000.0), unreal.Vector(20300.0, -299.0, 0.0), 60.0),
             ("junction_cross", unreal.Vector(10000.0, 10000.0, 3600.0), unreal.Vector(10000.0, 10001.0, 0.0), 60.0),
             ("junction_t", unreal.Vector(10000.0, -200.0, 2800.0), unreal.Vector(10000.0, -199.0, 0.0), 60.0),
             ("street0_low", unreal.Vector(4000.0, 1300.0, 350.0), unreal.Vector(6500.0, 1000.0, 150.0), 70.0)]
    # The whole network in quarters, straight down, about 7 cm a pixel.
    views += [("quarter_%s" % name, unreal.Vector(x, y, 9500.0), unreal.Vector(x, y + 1.0, 0.0), 60.0)
              for name, x, y in (("sw", 5000.0, 5000.0), ("se", 15000.0, 5000.0), ("nw", 5000.0, 15000.0), ("ne", 15000.0, 15000.0))]
    # The steep street's ground in levels (CSCityGround.h), straight down, its north and south sides.
    views += [("steep_down_n", unreal.Vector(24500.0, 13000.0, 9500.0), unreal.Vector(24500.0, 13001.0, 0.0), 60.0),
              ("steep_down_s", unreal.Vector(24500.0, 6000.0, 9500.0), unreal.Vector(24500.0, 6001.0, 0.0), 60.0)]
    if LEVEL == "L_NCCornerTest":
        floor.set_actor_location(unreal.Vector(7000.0, -6000.0, -5000.0), False, False)
        views = corner_test_holes_views()

# NCSLOPE_ONLY="a,b": only the views whose names start with one of those.
if os.environ.get("NCSLOPE_ONLY"):
    wanted = [w.strip() for w in os.environ["NCSLOPE_ONLY"].split(",") if w.strip()]
    views = [v for v in views if any(v[0].startswith(w) for w in wanted)]

rt = unreal.RenderingLibrary.create_render_target2d(world, W, H, unreal.TextureRenderTargetFormat.RTF_RGBA8, unreal.LinearColor(0, 0, 0, 1), False)
capture = ACTORS.spawn_actor_from_class(unreal.SceneCapture2D, unreal.Vector(0, 0, 0))
comp = capture.get_component_by_class(unreal.SceneCaptureComponent2D)
comp.set_editor_property("texture_target", rt)
comp.set_editor_property("capture_source", unreal.SceneCaptureSource.SCS_FINAL_COLOR_LDR)
comp.set_editor_property("capture_every_frame", False)
comp.set_editor_property("capture_on_movement", False)
# Without a view state the level's post-process exposure does not apply and Lumen never runs.
comp.set_editor_property("always_persist_rendering_state", True)

STATE = {"ticks": 0, "view": -1, "frames": 0, "handle": None, "done": []}


def modules():
    """Each street's drawn modules per slot, read back from the GPU (blocking)."""
    out = {}
    for street in streets:
        counts = {}
        for slot, component in zip(SLOTS, street.get_editor_property("facade")):
            if component:
                counts[slot] = component.debug_read_drawn_instance_count_sync()
        out[street.get_actor_label()] = {"status": street.get_editor_property("status"), "buildings": street.get_editor_property("num_buildings"), "modules": counts, "plots": list(street.get_editor_property("plots"))}
    for network in networks:
        ground = {}
        content = network.get_content()
        for component in content.get_components_by_class(unreal.CSGpuInstancedMeshComponent) if content else []:
            if component.get_name().startswith("GroundTile"):
                mesh = component.get_editor_property("base_mesh")
                key = mesh.get_name() if mesh else "?"
                ground[key] = ground.get(key, 0) + component.debug_read_drawn_instance_count_sync()
        # The walls and bands where the ground steps: a mesh a tile (CSCityGround.h), its triangles and sections.
        edges = {"tiles": 0, "triangles": 0, "sections": {}, "empty": []}
        for component in content.get_components_by_class(unreal.CSMeshRenderComponent) if content else []:
            if not component.get_name().startswith("GroundTile"):
                continue
            mesh = component.get_gpu_mesh()
            edges["tiles"] += 1
            triangles = mesh.get_triangle_count_sync() if mesh else 0
            edges["triangles"] += triangles
            sections = len(mesh.get_sections()) if mesh else -1
            edges["sections"][str(sections)] = edges["sections"].get(str(sections), 0) + 1
            if triangles == 0:
                edges["empty"].append(component.get_name())
        out[network.get_actor_label()] = {"buildings": network.get_editor_property("num_buildings"), "ground_tiles": network.get_editor_property("num_ground_tiles"), "ground": ground, "edges": edges,
                                          "error": network.get_editor_property("last_error")}
    return out


def show_map(channel):
    """The field's map over the shots: a capture draws as a game view, so hidden-in-game has to go too."""
    for actor in ACTORS.get_all_level_actors():
        if actor.get_class().get_name() != "CSCityFieldActor":
            continue
        field_map = actor.get_editor_property("map")
        field_map.set_editor_property("always_show", True)
        actor.set_editor_property("brush_channel", getattr(unreal.CSCityFieldChannel, channel), notify_mode=unreal.PropertyAccessChangeNotifyMode.ALWAYS)
        field_map.set_hidden_in_game(False)
        # Its proxy made again, with the channel and the flag it was given.
        field_map.set_visibility(False)
        field_map.set_visibility(True)


def begin(index):
    name, location, target, fov = views[index]
    if name in MAP_VIEWS:
        show_map(MAP_VIEWS[name])
    comp.set_editor_property("fov_angle", fov)
    capture.set_actor_location_and_rotation(location, unreal.MathLibrary.find_look_at_rotation(location, target), False, True)
    STATE["view"] = index
    STATE["frames"] = 0


def finish():
    unreal.unregister_slate_post_tick_callback(STATE["handle"])
    os.makedirs(OUT_DIR, exist_ok=True)
    drawn = modules()
    with open(os.path.join(OUT_DIR, "summary.json"), "w", encoding="utf-8") as f:
        json.dump({"actors": drawn, "shots": STATE["done"]}, f, indent=2, ensure_ascii=False)
    unreal.log("NCSLOPESHOT " + json.dumps(drawn))
    ACTORS.destroy_actor(capture)
    unreal.log("NCSLOPESHOT done")
    unreal.SystemLibrary.quit_editor()


def tick(delta):
    # Anything going wrong ends it: a callback that raises every tick never quits the editor.
    try:
        step()
    except Exception as error:
        unreal.log_error("NCSLOPESHOT failed: {}".format(error))
        unreal.unregister_slate_post_tick_callback(STATE["handle"])
        unreal.SystemLibrary.quit_editor()


def step():
    STATE["ticks"] += 1
    # Let streaming, the proxies, the facade writes and the first Lumen frames settle before the first shot.
    if STATE["ticks"] < 60:
        return
    if STATE["view"] < 0:
        begin(0)
    comp.capture_scene()
    STATE["frames"] += 1
    if STATE["frames"] < WARMUP:
        return
    name = views[STATE["view"]][0]
    unreal.RenderingLibrary.export_render_target(world, rt, OUT_DIR, name + ".png")
    STATE["done"].append(name)
    unreal.log("NCSLOPESHOT shot " + name)
    if STATE["view"] + 1 < len(views):
        begin(STATE["view"] + 1)
    else:
        finish()


STATE["handle"] = unreal.register_slate_post_tick_callback(tick)
