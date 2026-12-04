# -*- coding: utf-8 -*-
"""The ground props' assets (CSCityGroundProps.h) and their demo level.

1. A UCSCityGroundPropProfile a ground mesh, /PCGPlugins/CSRoadNet/Props/Ground/DA_GroundProp_<the mesh's name without SM_>: the 44
   ground SM_NCProp_* of MakeNCSimpleProps.py (its 18 ground PROPS and its 26 GROUND_PLACEHOLDERS) and the planters and cart shops
   the ground kit placed before its slots were retired (SM_NC_*), from GROUND_PROPS below.
2. The set /PCGPlugins/CSRoadNet/Props/Ground/DA_NCGroundProps: the types by tag (TYPES: 0 nothing, 1 rich / greenery, 2 slum,
   3 construction, 4 snack street) and the profiles in GROUND_PROPS' order. AutoType AUTO_TYPE (1, rich) at AUTO_DENSITY (0.23): ground
   the field paints no type on, nor a building style names one for, has a try about every 144 m2, as often as the retired planters
   came (25% of each 6 m square; the user's ruling of 2026-11-30).
3. The link from the default ground kit (UCSCityGroundKit::Default, /PCGPlugins/CSRoadNet/Houses/NCSimple/DA_NCSimple_Ground), whose
   Props takes the set: every level of that kit has it, and places nothing until the field's prop layers are painted.
4. The demo level /PCGPlugins/CSRoadNet/Props/Ground/L_NCGroundProps: one straight street of Night City's along X with buildings on
   both sides, and four districts along it (DISTRICTS), one a type, each four ground tiles of 64 m, one a dirt 0..3, painted with
   the field's SetProp*InBox on the ground within BAND_M of the street, and type 0 (nothing) over the rest of the ground (CLEAR_EXTENT),
   so that AutoType places nothing past the bands. Made again whenever this step runs.

Made only where missing: an asset that is there stays as it is (the editor's edits win), but a profile the set lacks is added to its
Props. NCGROUNDPROPS_RETAG=1 writes the table's values over the profiles, the set's types and props order and the kit's link.
NCGROUNDPROPS_STEP=assets or level runs only that part; NCGROUNDPROPS_LINK=0 leaves the ground kit alone. The ground kit is only
loaded, given Props and saved, and only when its Props changes: its file carries the ground's own edits, which stay as they are.

New meshes (the plan's step 7 placeholders, GROUND_PLACEHOLDERS rows of kind "ground" in MakeNCSimpleProps.py, made there as SM_NCProp_*): a row
each in GROUND_PROPS. A row whose mesh is not there yet is left out with a log line; the next run, plain or with
NCGROUNDPROPS_RETAG=1, makes its profile and adds it to the set. This script makes no meshes. Never run MakeNCSimpleProps.py with
NCPROPS_REBUILD=1: it deletes every prop and the material that the facade attachment profiles (DA_Attachment_NCProp_*) point at.

  UnrealEditor-Cmd <project> -ExecCmds="py <this file>" -unattended -nosplash -stdout -RenderOffscreen "-NoZenAutoLaunch=127.0.0.1:8558" -AbsLog=<log>

-ExecCmds and not -ExecutePythonScript: the level waits frames for the roads before the ground's height map is filled from them, and
for the props after. Started for this file alone, it quits the editor when done; from an open editor it leaves it open. The log's
lines start NCGROUNDPROPS; the last is "done" or "FAILED". Photographed by NCGroundPropsShots.py.

Where a prop likes to stand (the ground props plan's section 8): the trash bin and the vending machines take its terms, whose
distances are from the prop's edge. v1 measures KerbDist (the ground's RoadDist) and WallDist (its PlotDist) at the prop's middle
and keeps the middle its reach (half its footprint's diagonal) off the roads and the plots, so every corner of those terms gets
the reach added here: the same shape, where the placement can reach it (a vending machine 180 wide stands 49 to 79 cm off its wall,
not 0 to 30). The types' clearances are 0, as the plan's section 10 says: they would add to that reach and cut the terms off.
"""
import math
import os
import time

import unreal

FOLDER = "/PCGPlugins/CSRoadNet/Props/Ground"
SET_NAME = "DA_NCGroundProps"
LEVEL = FOLDER + "/L_NCGroundProps"
GROUND_KIT = "/PCGPlugins/CSRoadNet/Houses/NCSimple/DA_NCSimple_Ground"
BUILDING_KIT = "/PCGPlugins/CSRoadNet/Houses/NCSimple/DA_NCSimple_Styles"
TEMPLATE = "/Engine/Maps/Templates/Template_Default"
P = "/PCGPlugins/CSRoadNet/Props/SM_NCProp_"
K = "/PCGPlugins/CSRoadNet/Houses/NCSimple/SM_NC_"

RETAG = os.environ.get("NCGROUNDPROPS_RETAG") == "1"
STEP = os.environ.get("NCGROUNDPROPS_STEP", "").lower()
LINK = os.environ.get("NCGROUNDPROPS_LINK") != "0"
NEVER = unreal.PropertyAccessChangeNotifyMode.NEVER
ASSETS = unreal.EditorAssetLibrary
TOOLS = unreal.AssetToolsHelpers.get_asset_tools()
ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
LEVELS = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
# Started for this file (it is on the command line): quit when done. Run from an open editor: leave it open.
QUIT = "makencgroundprops" in unreal.SystemLibrary.get_command_line().lower()
BIG = 1.0e6

# ECSCityPropZone's bits, in its order (append only: the GPU reads them).
ZONES = ("Furniture", "Through", "Frontage", "DoorApron", "Forecourt", "Plaza", "CrossingLanding")
FURNITURE, THROUGH, FRONTAGE, DOOR_APRON, FORECOURT, PLAZA, CROSSING_LANDING = (1 << i for i in range(len(ZONES)))
OPEN = FORECOURT | PLAZA
LITTER = FURNITURE | THROUGH | FRONTAGE | FORECOURT | PLAZA

# The set's types, by tag. AttemptsPerM2 is the tries a square metre at density 1 (calibrated on L_NCGroundProps's counts): slum and
# snack street crowded, a rich street a planter or a bench every 70 m2 or so, a building site between the two. Every type's
# BuildingClearance and RoadClearance are 0 (see the docstring); the profiles' Clearance keeps the props apart.
#   tag  name            map colour (R, G, B)  tries/m2  density  dirt
TYPES = (
    (0, "Nothing",       (96, 96, 96),         0.0,      0.0,     0),
    (1, "Rich",          (90, 190, 80),        0.03,     1.0,     0),
    (2, "Slum",          (170, 110, 60),       0.07,     1.0,     2),
    (3, "Construction",  (235, 190, 40),       0.04,     1.0,     1),
    (4, "Snack street",  (225, 70, 120),       0.08,     1.0,     1),
)
# Where the field paints no type and no building style names one (the user's ruling of 2026-11-30): rich, at 0.23 of its 0.03 tries a
# square metre, a try about every 144 m2, as often as the retired planters came (25% of each 6 m square of free ground).
AUTO_TYPE = 1
AUTO_DENSITY = 0.23

# Section 8's terms, (measure, group, A, B, C, D), distances from the prop's edge (cm); the reach is added on writing (terms()).
# A trash bin by the kerb or by a wall; a vending machine against a wall and well off the kerb. Then, in the same spirit: a drain
# grate at the kerb; an open gutter along the kerb or a wall; scaffolding and a portable toilet against a wall.
BIN_TERMS = (("KERB_DIST", 1, 20.0, 40.0, 80.0, 120.0), ("WALL_DIST", 2, 0.0, 5.0, 40.0, 80.0))
VENDING_TERMS = (("WALL_DIST", 0, 0.0, 2.0, 15.0, 30.0), ("KERB_DIST", 0, 180.0, 180.0, BIG, BIG))
GRATE_TERMS = (("KERB_DIST", 0, 0.0, 0.0, 30.0, 80.0),)
GUTTER_TERMS = (("KERB_DIST", 1, 0.0, 0.0, 40.0, 120.0), ("WALL_DIST", 2, 0.0, 0.0, 40.0, 120.0))
SCAFFOLD_TERMS = (("WALL_DIST", 0, 0.0, 0.0, 20.0, 60.0),)
TOILET_TERMS = (("WALL_DIST", 0, 0.0, 0.0, 30.0, 80.0),)


MEASURES = ("KERB_DIST", "WALL_DIST", "DOOR_DIST", "CROSSING_DIST", "WIDTH", "LINGER", "SHELTERED", "DIRT")
FACINGS = ("RANDOM", "BACK_TO_KERB", "BACK_TO_WALL", "BACK_TO_NEAREST_EDGE", "ALONG_EDGE")


def prop(mesh, types, layer, facing, zones, **more):
    """A row of GROUND_PROPS: what its profile says, the rest the defaults below. What is wrong with it goes into its problems, and
    make_profiles leaves it out with an error, rather than stopping the script before it can quit the editor."""
    row = {"mesh": mesh, "types": tuple(types), "dirt": (0, 15), "layer": layer, "facing": facing, "zones": zones, "group": "", "spacing": 0.0,
           "terms": (), "weight": 1.0, "clearance": 10.0, "same": 0.0, "jitter": 0.0, "turns": 0, "base": 0.0, "cluster": (1, 1),
           "cluster_gap": 0.0, "linger": 0.0}
    problems = ["no field '{}'".format(key) for key in more if key not in row]
    row.update((key, value) for key, value in more.items() if key in row)
    if not row["types"] or any(not 1 <= kind <= 15 for kind in row["types"]):
        problems.append("types {} are not 1..15".format(row["types"]))
    if len(row["dirt"]) != 2 or not 0 <= row["dirt"][0] <= row["dirt"][1] <= 15:
        problems.append("dirt {} is not (lowest, highest) within 0..15".format(row["dirt"]))
    if layer not in (-1, 0, 1, 2):
        problems.append("layer {} is not -1..2".format(layer))
    if facing not in FACINGS:
        problems.append("facing {} is not one of {}".format(facing, ", ".join(FACINGS)))
    for term in row["terms"]:
        if len(term) != 6 or term[0] not in MEASURES or not term[2] <= term[3] <= term[4] <= term[5]:
            problems.append("term {} is not (measure, group, A <= B <= C <= D)".format(term))
    row["problems"] = problems
    return row


# The ground meshes, a row each: prop(mesh, types, layer, facing, zones, and what differs from prop()'s defaults):
#   types           the type tags it serves (TYPES)
#   dirt            (lowest, highest) dirt it shows at: Dirtiness and MaxDirtiness; default (0, 15), from clean up
#   layer           0 big pieces, 1 bins and furniture, 2 litter (-1: by its footprint)
#   facing          one of FACINGS; jitter: degrees either way
#   zones           ZONES' bits; v1 places only in FORECOURT, so every row has it
#   group, spacing  its spacing group and GroupSpacing (cm, middle to middle, the larger of two applies); same: MinSameSpacing (cm,
#                   between two of its own footprints)
#   terms           section 8's (measure, group, A, B, C, D): KERB_DIST and WALL_DIST from the prop's edge (cm), the reach is added
#   weight, clearance (cm), turns (QuarterTurns), base (an override footprint: a square of this half side under the mesh's height,
#   as an umbrella's foot, so that what stands under its canopy fits), cluster (min, max) and cluster_gap, linger (LingerEmit)
#
# Tagged as the plan's section 5 has them. The litter joins the slum at dirt 1 (the bag pile at 2) and the snack street's bags at 1;
# the slum's crate stacks and pallets at 1, its burning barrels at 2; its sewer's gutters at 1, open manholes and pipes at 2, sludge
# at 3; the rich street's bonsai, round planters and cafe chairs only up to 1; the rest shows from clean up. Layer as section 8's,
# set rather than left to the footprint, which would put the umbrellas (their foot) in 1 and the flat cardboard and the bag pile
# (0.7 and 1.1 m2) in 1 and 0; the sewer's flat pieces in 0, so that they take their ground before what would stand on them.
# Weights: a bin, a vending machine, a grate, a gutter, scaffolding or a toilet is kept only where its terms allow (a band along the
# kerbs and walls), so it is picked more often than it stands; the slum's stools are few, its drums and crates lead. Canopy: the
# umbrellas, carts, stalls and cart shops keep their middles apart by the larger of their GroupSpacing (a canopy's or a roof's
# width), so that no canopy runs into another while stools and tables still stand under one (an umbrella's footprint is its foot).
# The grill would stand by the stalls, but v1 has no measure of that (Linger has no source): it stands anywhere. A cone's cluster is
# for later, as is LingerEmit (for the zone layer; v1 reads neither): what people stop at.
GROUND_PROPS = (
    # 1 rich / greenery
    prop(P + "Planter_Box_W66", (1,), 1, "ALONG_EDGE", FRONTAGE | OPEN, weight=2.0, clearance=20.0, turns=1),
    prop(K + "Planter_W300_D150", (1,), 0, "ALONG_EDGE", OPEN, weight=1.5, clearance=30.0, same=100.0),
    prop(K + "PlanterTree_W200", (1,), 0, "RANDOM", OPEN, clearance=30.0, same=200.0),
    prop(P + "Bench_W200", (1,), 0, "BACK_TO_NEAREST_EDGE", FURNITURE | OPEN, clearance=40.0, same=150.0, jitter=5.0, linger=1.0),
    prop(P + "Umbrella_D210", (1,), 0, "RANDOM", OPEN, weight=0.5, base=20.0, group="Canopy", spacing=210.0),
    prop(P + "Vending_Slim_W70", (1,), 1, "BACK_TO_WALL", FRONTAGE | FORECOURT, weight=2.0, clearance=20.0, group="Vending", spacing=1000.0,
         terms=VENDING_TERMS, cluster=(1, 3)),
    prop(P + "TrashBin_D48", (1, 4), 1, "BACK_TO_NEAREST_EDGE", FURNITURE | FRONTAGE | FORECOURT, weight=1.5, clearance=15.0, group="TrashBin",
         spacing=1500.0, terms=BIN_TERMS),
    prop(P + "Bonsai_Pot_W62", (1,), 1, "ALONG_EDGE", FRONTAGE | OPEN, dirt=(0, 1), weight=1.5, clearance=15.0),
    prop(P + "Planter_Round_D80", (1,), 1, "RANDOM", FRONTAGE | OPEN, dirt=(0, 1), weight=1.5, clearance=20.0),
    prop(P + "Chair_Cafe_W42", (1,), 1, "RANDOM", OPEN, dirt=(0, 1), weight=2.0, clearance=5.0),
    # 2 slum; the dumpster is 3 construction's too
    prop(P + "Cardboard_Box_W50", (2,), 2, "RANDOM", LITTER, dirt=(1, 15), weight=2.0, clearance=0.0),
    prop(P + "Cardboard_Flat_W80", (2,), 2, "RANDOM", LITTER, dirt=(1, 15), weight=2.0, clearance=0.0),
    prop(P + "TrashBag_D77", (2, 4), 2, "RANDOM", LITTER, dirt=(1, 15), weight=3.0, clearance=0.0),
    prop(P + "TrashBag_Pile_W105", (2,), 2, "RANDOM", LITTER, dirt=(2, 15), weight=2.0, clearance=0.0),
    prop(P + "Dumpster_W240", (2, 3), 0, "BACK_TO_WALL", FRONTAGE | OPEN, weight=0.5, clearance=40.0, jitter=5.0, group="Dumpster", spacing=600.0),
    prop(P + "Table_W80", (2, 4), 1, "RANDOM", OPEN, clearance=10.0, same=50.0),
    prop(P + "Stool_D38", (2, 4), 1, "RANDOM", OPEN, weight=0.75, clearance=5.0),
    prop(P + "Stall_Small_W150", (2, 4), 0, "BACK_TO_WALL", OPEN, clearance=30.0, jitter=4.0, linger=1.0),
    prop(P + "Drum_Oil_D60", (2,), 1, "RANDOM", FRONTAGE | OPEN, weight=2.0, clearance=5.0),
    prop(P + "Crate_Wood_W60", (2,), 1, "RANDOM", FRONTAGE | OPEN, weight=2.0, clearance=5.0),
    prop(P + "Crate_Stack_W122", (2,), 1, "BACK_TO_NEAREST_EDGE", FRONTAGE | OPEN, dirt=(1, 15), weight=1.5, clearance=10.0, jitter=10.0),
    prop(P + "Pallet_W120", (2,), 1, "RANDOM", FRONTAGE | OPEN, dirt=(1, 15), weight=1.5, clearance=5.0),
    prop(P + "Barrel_Burn_D60", (2,), 1, "RANDOM", OPEN, dirt=(2, 15), clearance=40.0, group="BurnBarrel", spacing=1200.0, linger=1.0),
    # 2 slum, its exposed sewer
    prop(P + "Manhole_D84", (2,), 0, "RANDOM", FURNITURE | THROUGH | OPEN, weight=0.5, clearance=0.0, group="Manhole", spacing=1200.0),
    prop(P + "Manhole_Open_D84", (2,), 0, "RANDOM", FURNITURE | THROUGH | OPEN, dirt=(2, 15), weight=0.4, clearance=30.0, group="Manhole",
         spacing=1200.0),
    prop(P + "Grate_W80", (2,), 0, "ALONG_EDGE", FURNITURE | OPEN, clearance=0.0, terms=GRATE_TERMS),
    prop(P + "Gutter_Open_W300", (2,), 0, "ALONG_EDGE", FURNITURE | FRONTAGE | OPEN, dirt=(1, 15), clearance=0.0, terms=GUTTER_TERMS),
    prop(P + "Pipe_Sewer_W200", (2,), 0, "RANDOM", OPEN, dirt=(2, 15), weight=0.5, clearance=20.0),
    prop(P + "Sludge_W150", (2,), 0, "RANDOM", LITTER, dirt=(3, 15), clearance=0.0),
    # 3 construction
    prop(P + "Barrier_Jersey_W200", (3,), 0, "ALONG_EDGE", FURNITURE | OPEN, weight=2.0, clearance=5.0),
    prop(P + "Cone_Traffic_W36", (3,), 1, "RANDOM", FURNITURE | THROUGH | OPEN, weight=3.0, clearance=10.0, cluster=(2, 5), cluster_gap=80.0),
    prop(P + "Fence_Panel_W280", (3,), 0, "ALONG_EDGE", OPEN, weight=2.0, clearance=5.0),
    prop(P + "Scaffold_W250", (3,), 0, "BACK_TO_WALL", FRONTAGE | FORECOURT, weight=1.5, clearance=20.0, terms=SCAFFOLD_TERMS),
    prop(P + "Rebar_Stack_W300", (3,), 0, "ALONG_EDGE", OPEN, clearance=20.0),
    prop(P + "Sand_Pile_W300", (3,), 0, "RANDOM", OPEN, weight=0.75, clearance=30.0),
    prop(P + "Toilet_Portable_W110", (3,), 0, "BACK_TO_WALL", FRONTAGE | FORECOURT, weight=0.75, clearance=30.0, group="Toilet", spacing=2000.0,
         terms=TOILET_TERMS),
    prop(P + "Generator_W120", (3,), 0, "BACK_TO_NEAREST_EDGE", OPEN, weight=0.75, clearance=40.0),
    # 4 snack street
    prop(P + "Cart_Food_W230", (4,), 0, "BACK_TO_WALL", OPEN, weight=1.5, clearance=50.0, jitter=8.0, group="Canopy", spacing=230.0, linger=1.0),
    prop(P + "Stall_Market_W350", (4,), 0, "BACK_TO_WALL", OPEN, clearance=60.0, jitter=4.0, group="Canopy", spacing=360.0, linger=1.0),
    prop(K + "CartShop_W240", (4,), 0, "BACK_TO_WALL", OPEN, weight=0.75, clearance=50.0, group="Canopy", spacing=240.0, linger=1.0),
    prop(K + "CartShop_W300", (4,), 0, "BACK_TO_WALL", OPEN, weight=0.75, clearance=50.0, group="Canopy", spacing=300.0, linger=1.0),
    prop(P + "Umbrella_D320", (4,), 0, "RANDOM", OPEN, base=28.0, group="Canopy", spacing=320.0),
    prop(P + "Umbrella_Square_W460", (4,), 0, "RANDOM", OPEN, weight=0.5, base=60.0, group="Canopy", spacing=460.0),
    prop(P + "Vending_W180", (4,), 0, "BACK_TO_WALL", FRONTAGE | FORECOURT, weight=2.0, clearance=20.0, group="Vending", spacing=1000.0,
         terms=VENDING_TERMS, cluster=(1, 3)),
    prop(P + "Grill_W80", (4,), 1, "BACK_TO_NEAREST_EDGE", OPEN, clearance=30.0, linger=1.0),
    prop(P + "Chair_Plastic_W45", (4,), 1, "RANDOM", OPEN, weight=2.0, clearance=5.0),
    prop(P + "Crates_Drink_W83", (4,), 1, "BACK_TO_WALL", FRONTAGE | OPEN, clearance=10.0),
    prop(P + "Sign_Stand_W60", (4,), 1, "BACK_TO_NEAREST_EDGE", FURNITURE | FRONTAGE | FORECOURT, clearance=20.0),
)

# The demo (NCGroundPropsShots.py has the same numbers): ground tiles TILE_M square from x = 0; district k is tiles 4k..4k+3, of
# type kind, the tiles' dirts in that order. Each district's dirt runs the other way to the one before, so that the dirt never steps
# across a district's end (the dirt is interpolated between cells, the type is not): a tile's props all come from its own
# (type, dirt) bucket.
TILE_M = 64.0
DISTRICTS = ((1, "rich", (0, 1, 2, 3)), (2, "slum", (3, 2, 1, 0)), (3, "construction", (0, 1, 2, 3)), (4, "snack", (3, 2, 1, 0)))
# The types painted to BAND_M either side of the street's middle: its 12 m half width, an 8 m forecourt, the plots and a little
# ground behind them. Past it type 0 is painted (CLEAR_EXTENT): no props, whatever AutoType says. The dirt a cell further (DIRT_BAND_M),
# so that it does not fall towards the band's edge (type 0's is clean): a rich tile's dirt 2 never shows its dirt 0..1 pieces.
BAND_M = 40.0
DIRT_BAND_M = BAND_M + 4.0
# The street (m), a tile past the districts at both ends; Night City's (MakeNCSimpleModules.py: Medium Road, wide sidewalks, 24 m).
STREET = ((-TILE_M, 0.0, 0.0), (17.0 * TILE_M, 0.0, 0.0))
NC_ROAD = "Medium Road"
NC_ROAD_UPGRADE = (0, 0x20000, 0x20000)
# The plots as NC_LOTS but an 8 m forecourt and 4 m gaps: room for every prop's reach between the street and the fronts. A quarter
# of the plots left empty.
DEMO_LOTS = (("frontage", 18.0), ("gap", 4.0), ("setback", 8.0), ("min_depth", 10.0), ("max_depth", 18.0), ("min_height", 8.5),
             ("max_height", 28.5), ("vacancy", 0.25))
# The filled ground and more (m), type 0 painted over it first, the bands' types over that: nothing stands past the bands.
CLEAR_EXTENT = ((-200.0, -100.0), (1350.0, 100.0))

STATE = {"failed": 0, "phase": "", "handle": None, "since": 0.0, "ticks": 0}


def log(text):
    unreal.log("NCGROUNDPROPS " + text)


def warn(text):
    unreal.log_warning("NCGROUNDPROPS " + text)


def fail(text):
    STATE["failed"] += 1
    unreal.log_error("NCGROUNDPROPS " + text)


def mesh_name(row):
    return row["mesh"].rsplit("/", 1)[1]


def profile_name(row):
    # DA_Attachment_NCProp_* names drop the SM_ too.
    return "DA_GroundProp_" + mesh_name(row)[3:]


# ---------------------------------------------------------------------------------------------------------------------------------
# The assets.
# ---------------------------------------------------------------------------------------------------------------------------------

def footprint(row, mesh):
    """The prop's footprint as the set's table takes it (CSCity::GroundPropBounds): the override (row's base) or the mesh's box. Its
    reach is half its diagonal (CSCityGroundPropsWrite.cpp), which quarter turns leave as it is."""
    box = mesh.get_bounding_box()
    if row["base"] > 0.0:
        half = row["base"]
        # FBox's make is its constructor in Python (HasNativeMake: KismetMathLibrary.MakeBox is not on unreal.MathLibrary).
        box = unreal.Box(min=unreal.Vector(-half, -half, box.min.z), max=unreal.Vector(half, half, box.max.z))
    size_x, size_y = box.max.x - box.min.x, box.max.y - box.min.y
    return box, 0.5 * math.hypot(size_x, size_y), size_x * size_y / 10000.0


def terms(row, reach):
    """The row's terms as FCSCityPropTerm, KerbDist's and WallDist's corners moved out by the reach (from the edge to the middle)."""
    out = []
    for measure, group, a, b, c, d in row["terms"]:
        shift = reach if measure in ("KERB_DIST", "WALL_DIST") else 0.0
        corners = [v + shift if v < BIG * 0.5 else v for v in (a, b, c, d)]
        term = unreal.CSCityPropTerm()
        term.set_editor_property("measure", getattr(unreal.CSCityPropMeasure, measure))
        term.set_editor_property("group", group)
        for name, value in zip(("a", "b", "c", "d"), corners):
            term.set_editor_property(name, value)
        out.append(term)
    return out


def interval(low, high):
    out = unreal.Int32Interval()
    out.set_editor_property("min", low)
    out.set_editor_property("max", high)
    return out


def write_profile(profile, row, mesh, box, reach):
    values = [("mesh", mesh), ("quarter_turns", row["turns"]), ("types", list(row["types"])), ("dirtiness", row["dirt"][0]), ("max_dirtiness", row["dirt"][1]),
              ("weight", row["weight"]), ("override_bounds", row["base"] > 0.0), ("clearance", row["clearance"]), ("z_offset", 0.0),
              ("zones", row["zones"]), ("terms", terms(row, reach)), ("facing", getattr(unreal.CSCityPropFacing, row["facing"])),
              ("yaw_jitter", row["jitter"]), ("layer", row["layer"]), ("min_same_spacing", row["same"]), ("spacing_group", row["group"]),
              ("group_spacing", row["spacing"]), ("cluster_count", interval(*row["cluster"])), ("cluster_gap", row["cluster_gap"]),
              ("linger_emit", row["linger"])]
    if row["base"] > 0.0:
        values.append(("bounds", box))
    for name, value in values:
        profile.set_editor_property(name, value)


def enum_name(value):
    # "<CSCityPropFacing.BACK_TO_WALL: 2>" -> "BACK_TO_WALL"
    return str(value).split(".")[-1].split(":")[0].strip("<> ")


def describe(profile):
    """One log line of what a profile says now, read back from it (the asset's values, which may be the editor's), with its
    footprint's reach and area as the set's table takes them."""
    mesh = profile.get_editor_property("mesh")
    box = profile.get_editor_property("bounds") if profile.get_editor_property("override_bounds") else mesh.get_bounding_box() if mesh else None
    size_x, size_y = (box.max.x - box.min.x, box.max.y - box.min.y) if box else (0.0, 0.0)
    reach, area = 0.5 * math.hypot(size_x, size_y), size_x * size_y / 10000.0
    zones = profile.get_editor_property("zones")
    facing = enum_name(profile.get_editor_property("facing"))
    group = str(profile.get_editor_property("spacing_group"))
    text = "{}: types {}, dirt {}..{}, weight {:g}, layer {}, {}, zones {}, clearance {:g}".format(
        profile.get_name(), list(profile.get_editor_property("types")), profile.get_editor_property("dirtiness"),
        profile.get_editor_property("max_dirtiness"), profile.get_editor_property("weight"), profile.get_editor_property("layer"), facing,
        "|".join(name for i, name in enumerate(ZONES) if zones & (1 << i)), profile.get_editor_property("clearance"))
    if profile.get_editor_property("min_same_spacing") > 0.0:
        text += ", same {:g}".format(profile.get_editor_property("min_same_spacing"))
    if group and group != "None":
        text += ", {} {:g}".format(group, profile.get_editor_property("group_spacing"))
    for term in profile.get_editor_property("terms"):
        measure = enum_name(term.get_editor_property("measure"))
        text += ", g{} {} [{:.0f}, {:.0f}, {:.0f}, {:.0f}]".format(term.get_editor_property("group"), measure, *(term.get_editor_property(n) for n in "abcd"))
    if profile.get_editor_property("override_bounds"):
        text += ", footprint overridden"
    log(text + "; reach {:.0f} cm, {:.2f} m2".format(reach, area))


def make_profiles():
    """Each row's profile: made if missing, written over with NCGROUNDPROPS_RETAG=1, else left as it is. In GROUND_PROPS' order."""
    if not ASSETS.does_directory_exist(FOLDER):
        ASSETS.make_directory(FOLDER)
    out = []
    for row in GROUND_PROPS:
        name = profile_name(row)
        path = FOLDER + "/" + name
        if row["problems"]:
            fail("{}: {}; left out".format(name, "; ".join(row["problems"])))
            continue
        mesh = unreal.load_asset(row["mesh"]) if ASSETS.does_asset_exist(row["mesh"]) else None
        if not isinstance(mesh, unreal.StaticMesh):
            # A placeholder MakeNCSimpleProps.py has not made yet: the next run picks it up.
            log("{}: no mesh {} yet, left out".format(name, row["mesh"]))
            continue
        box, reach, _ = footprint(row, mesh)
        profile = ASSETS.load_asset(path) if ASSETS.does_asset_exist(path) else None
        if profile and not isinstance(profile, unreal.CSCityGroundPropProfile):
            fail("{} is a {}, not a ground prop profile".format(path, profile.get_class().get_name()))
            continue
        made = False
        if not profile:
            factory = unreal.DataAssetFactory()
            factory.set_editor_property("data_asset_class", unreal.CSCityGroundPropProfile.static_class())
            profile = TOOLS.create_asset(name, FOLDER, unreal.CSCityGroundPropProfile, factory)
            if not profile:
                fail("could not make " + path)
                continue
            made = True
        if made or RETAG:
            write_profile(profile, row, mesh, box, reach)
            if not ASSETS.save_loaded_asset(profile, False):
                fail("could not save " + path)
            log("{} {}".format("made" if made else "retagged", path))
        describe(profile)
        out.append(profile)
    return out


def type_row(name, colour, attempts, density, dirt):
    out = unreal.CSCityGroundPropType()
    red, green, blue = colour
    # Keywords: FColor's members are B, G, R, A in that order.
    for prop_name, value in (("name", name), ("map_color", unreal.Color(r=red, g=green, b=blue, a=255)), ("attempts_per_m2", attempts),
                             ("default_density", density), ("default_dirtiness", dirt), ("building_clearance", 0.0), ("road_clearance", 0.0)):
        out.set_editor_property(prop_name, value)
    return out


def make_set(profiles):
    """The set: made with TYPES and the profiles if missing; the types and the props' order written again with NCGROUNDPROPS_RETAG=1
    (props the table does not have stay, after its own); else only the profiles it lacks added at the end."""
    path = FOLDER + "/" + SET_NAME
    prop_set = ASSETS.load_asset(path) if ASSETS.does_asset_exist(path) else None
    if prop_set and not isinstance(prop_set, unreal.CSCityGroundPropSet):
        fail("{} is a {}, not a ground prop set".format(path, prop_set.get_class().get_name()))
        return None
    made = not prop_set
    if made:
        factory = unreal.DataAssetFactory()
        factory.set_editor_property("data_asset_class", unreal.CSCityGroundPropSet.static_class())
        prop_set = TOOLS.create_asset(SET_NAME, FOLDER, unreal.CSCityGroundPropSet, factory)
        if not prop_set:
            fail("could not make " + path)
            return None
    changed = made
    if made or RETAG:
        if [tag for tag, *_ in TYPES] != list(range(len(TYPES))):
            raise ValueError("TYPES must list the tags 0.. in order")
        prop_set.set_editor_property("types", [type_row(*rest) for _, *rest in TYPES])
        prop_set.set_editor_property("auto_type", AUTO_TYPE)
        prop_set.set_editor_property("auto_density", AUTO_DENSITY)
        prop_set.set_editor_property("style_types", [])
        prop_set.set_editor_property("candidate_pitch", 100.0)
        changed = True
    listed = [p for p in prop_set.get_editor_property("props")]
    if made or RETAG:
        ordered = profiles + [p for p in listed if p is not None and p not in profiles]
    else:
        ordered = listed + [p for p in profiles if p not in listed]
    if ordered != listed:
        prop_set.set_editor_property("props", ordered)
        changed = True
    if changed:
        if not ASSETS.save_loaded_asset(prop_set, False):
            fail("could not save " + path)
        log("{} {}: {} types, {} props, AutoType {} at {:g}".format("made" if made else "updated", path, len(prop_set.get_editor_property("types")),
                                                                    len(ordered), prop_set.get_editor_property("auto_type"), prop_set.get_editor_property("auto_density")))
    else:
        log("{} there, left as it is: {} props".format(path, len(listed)))
    for tag, row in enumerate(prop_set.get_editor_property("types")):
        colour = row.get_editor_property("map_color")
        log("type {} {}: {:g} tries/m2, density {:g}, dirt {}, clearances {:g} / {:g}, colour ({}, {}, {})".format(
            tag, row.get_editor_property("name"), row.get_editor_property("attempts_per_m2"), row.get_editor_property("default_density"),
            row.get_editor_property("default_dirtiness"), row.get_editor_property("building_clearance"), row.get_editor_property("road_clearance"),
            colour.r, colour.g, colour.b))
    return prop_set


def link_kit(prop_set):
    """The default ground kit's Props: the set, if it has none (or with NCGROUNDPROPS_RETAG=1). The kit is loaded, never made, and
    nothing of it but Props is set; it is saved only when Props changes: its file also carries the ground's own edits."""
    kit = unreal.load_asset(GROUND_KIT)
    if not isinstance(kit, unreal.CSCityGroundKit):
        fail("no ground kit at " + GROUND_KIT)
        return
    linked = kit.get_editor_property("props")
    if linked == prop_set:
        log("{} already takes {}".format(kit.get_name(), prop_set.get_name()))
        return
    if linked and not RETAG:
        warn("{} takes {}, left as it is (NCGROUNDPROPS_RETAG=1 links {})".format(kit.get_name(), linked.get_path_name(), prop_set.get_name()))
        return
    kit.set_editor_property("props", prop_set)
    if not ASSETS.save_loaded_asset(kit, False):
        fail("could not save " + GROUND_KIT)
        return
    if unreal.load_asset(GROUND_KIT).get_editor_property("props") != prop_set:
        fail("{}: Props reads back wrong after saving".format(GROUND_KIT))
        return
    log("{} takes {} now{}".format(kit.get_name(), prop_set.get_name(), " (was {})".format(linked.get_path_name()) if linked else ""))


def check_set(prop_set):
    """CheckProps: its problems into the log (it logs them itself too, as LogCSRoadNet warnings)."""
    prop_set.check_props()
    problems = list(prop_set.get_editor_property("problems"))
    for problem in problems:
        warn("CheckProps: " + problem)
    if not problems:
        log("CheckProps: every prop can be placed")
    return problems


def make_assets():
    profiles = make_profiles()
    prop_set = make_set(profiles)
    if not prop_set:
        return None
    if LINK:
        link_kit(prop_set)
    check_set(prop_set)
    return prop_set


# ---------------------------------------------------------------------------------------------------------------------------------
# The demo level.
# ---------------------------------------------------------------------------------------------------------------------------------

def tiles():
    """Each painted ground tile: (district index, type, district name, dirt, x0 m)."""
    out = []
    for k, (kind, name, dirts) in enumerate(DISTRICTS):
        for slot, dirt in enumerate(dirts):
            out.append((k, kind, name, dirt, (4 * k + slot) * TILE_M))
    return out


def cells(x0, y0, x1, y1):
    """A box (m) for the field's Set*InBox, taken in by half a metre: those take every 4 m cell the box touches."""
    return unreal.Vector2D(x0 * 100.0 + 50.0, y0 * 100.0 + 50.0), unreal.Vector2D(x1 * 100.0 - 50.0, y1 * 100.0 - 50.0)


def open_level():
    """The level, made from the template (its floor gone) or opened; its network, street and field, found or made."""
    if ASSETS.does_asset_exist(LEVEL):
        if not LEVELS.load_level(LEVEL):
            fail("could not open " + LEVEL)
            return None
        log("opened " + LEVEL)
    else:
        if not LEVELS.new_level_from_template(LEVEL, TEMPLATE):
            fail("could not make {} from {}".format(LEVEL, TEMPLATE))
            return None
        for actor in ACTORS.get_all_level_actors():
            component = actor.get_component_by_class(unreal.StaticMeshComponent) if isinstance(actor, unreal.StaticMeshActor) else None
            mesh = component.get_editor_property("static_mesh") if component else None
            if mesh and mesh.get_name() == "SM_Template_Map_Floor":
                ACTORS.destroy_actor(actor)
        log("made " + LEVEL)
    actors = ACTORS.get_all_level_actors()
    networks = [a for a in actors if a.get_class().get_name() == "CSRoadNetworkActor"]
    fields = [a for a in actors if a.get_class().get_name() == "CSCityFieldActor"]
    if len(networks) > 1 or len(fields) > 1:
        fail("{} networks and {} fields in {}, wanted one of each".format(len(networks), len(fields), LEVEL))
        return None
    middle = unreal.Vector(8.0 * TILE_M * 100.0, 0.0, 0.0)
    network = networks[0] if networks else ACTORS.spawn_actor_from_class(unreal.load_class(None, "/Script/CSRoadNet.CSRoadNetworkActor"), unreal.Vector(0.0, 0.0, 0.0))
    network.set_actor_label("Ground props demo")
    field = fields[0] if fields else ACTORS.spawn_actor_from_class(unreal.load_class(None, "/Script/CSRoadNet.CSCityFieldActor"), middle)
    field.set_actor_label("City Field")
    roads = [a for a in actors if a.get_class().get_name() == "CSRoadSplineActor" and a.get_actor_label() == "Demo street"]
    road = roads[0] if roads else None
    if not road:
        keep = unreal.AttachmentRule.KEEP_WORLD
        road = ACTORS.spawn_actor_from_class(unreal.load_class(None, "/Script/CSRoadNet.CSRoadSplineActor"), unreal.Vector(0.0, 0.0, 0.0))
        road.set_actor_label("Demo street")
        road.attach_to_actor(network, "", keep, keep, keep, False)
    return network, road, field


def set_network(network, road):
    for name, value in (("local_update", True), ("tile_size", 64.0), ("ground_tile_size", TILE_M), ("batch_buildings", True),
                        ("building_kit", unreal.load_asset(BUILDING_KIT)), ("build_ground", True), ("ground_kit", unreal.load_asset(GROUND_KIT))):
        network.set_editor_property(name, value, notify_mode=NEVER)
    lots = network.get_editor_property("lots")
    for name, value in DEMO_LOTS:
        lots.set_editor_property(name, value)
    network.set_editor_property("lots", lots, notify_mode=NEVER)
    spline = road.get_editor_property("spline")
    spline.set_editor_property("prefab", NC_ROAD, notify_mode=NEVER)
    spline.set_editor_property("upgrade", unreal.IntVector(*NC_ROAD_UPGRADE), notify_mode=NEVER)
    spline.clear_spline_points(False)
    for x, y, z in STREET:
        spline.add_spline_point(unreal.Vector(x * 100.0, y * 100.0, z * 100.0), unreal.SplineCoordinateSpace.WORLD, False)
        spline.set_spline_point_type(spline.get_number_of_spline_points() - 1, unreal.SplinePointType.LINEAR, False)
    spline.update_spline()


def paint(field):
    """Everything off the field; type 0 (nothing) over CLEAR_EXTENT, so that AutoType places nothing past the bands; each tile's type and
    dirt over the band. Before the ground is there, so that no stroke writes props on its own."""
    field.clear_field()
    (x0, y0), (x1, y1) = CLEAR_EXTENT
    field.set_prop_type_in_box(unreal.Vector2D(x0 * 100.0, y0 * 100.0), unreal.Vector2D(x1 * 100.0, y1 * 100.0), 0)
    for _, kind, _, dirt, x in tiles():
        field.set_prop_type_in_box(*cells(x, -BAND_M, x + TILE_M, BAND_M), kind)
        field.set_prop_dirt_in_box(*cells(x, -DIRT_BAND_M, x + TILE_M, DIRT_BAND_M), float(dirt))


def check_paint(field):
    """The cells read back: each tile's type and dirt on both sides; type 0 (nothing) past the band."""
    wrong = []
    for _, kind, name, dirt, x in tiles():
        for y in (-BAND_M * 0.5, BAND_M * 0.5):
            at = unreal.Vector2D((x + TILE_M * 0.5) * 100.0, y * 100.0)
            got = (field.prop_type_at(at), field.prop_dirt_at(at))
            if got[0] != kind or abs(got[1] - dirt) > 1e-3:
                wrong.append("{} d{} at ({:.0f}, {:.0f}) m: type {}, dirt {:g}".format(name, dirt, x + TILE_M * 0.5, y, got[0], got[1]))
        outside = field.prop_type_at(unreal.Vector2D((x + TILE_M * 0.5) * 100.0, (BAND_M + 6.0) * 100.0))
        if outside != 0:
            wrong.append("{} d{}: type {} past the band, wanted 0".format(name, dirt, outside))
    if wrong:
        fail("painted cells read back wrong: " + "; ".join(wrong))
    else:
        log("painted {} tiles of {:.0f} m, types and dirts read back right; {} prop pages".format(len(tiles()), TILE_M, field.get_editor_property("num_prop_pages")))


def try_fill(network, field):
    """The ground's height map filled from the roads: True when done, False while the roads are not built yet."""
    network.fill_ground_height_map()
    error = network.get_editor_property("last_error")
    if error.startswith("Fill Ground Height Map: build the network"):
        return False
    if error.startswith("Fill Ground Height Map"):
        raise RuntimeError(error)
    # The levels go to the GPU (ACSCityFieldActor::FillEmptyTerraceCells, since CityEditGpu wave 4 W): the field's own copy of the pages,
    # which num_terrace_pages counts, comes back later (the save lands it); report() checks it.
    log("height map filled")
    return True


def stats(network):
    return "{} ground tiles ({} m), {} with props written, {} buildings, {} pending, error '{}'".format(
        network.get_editor_property("num_ground_tiles"), network.get_editor_property("ground_tile_size_in_use"),
        network.get_editor_property("ground_prop_tiles_rebuilt"), network.get_editor_property("num_buildings"),
        network.get_editor_property("pending_tiles"), network.get_editor_property("last_error"))


def prop_counts(network):
    """The props drawn, read back from the GPU (blocking): {(type, dirt): {mesh: count}} for the painted tiles, the rest under (0, -1).
    A tile's components stand at its middle (CSCityGroundGpuInputs.cpp)."""
    by_tile = {}
    content = network.get_content()
    tile_cm = TILE_M * 100.0
    for component in content.get_components_by_class(unreal.CSGpuInstancedMeshComponent) if content else []:
        if not component.get_name().startswith("GroundProps"):
            continue
        column = int(math.floor(component.get_world_location().x / tile_cm))
        key = (0, -1)
        if 0 <= column < 4 * len(DISTRICTS):
            kind, _, dirts = DISTRICTS[column // 4]
            key = (kind, dirts[column % 4])
        mesh = component.get_editor_property("base_mesh")
        name = mesh.get_name() if mesh else "?"
        counts = by_tile.setdefault(key, {})
        counts[name] = counts.get(name, 0) + component.debug_read_drawn_instance_count_sync()
    return by_tile


def finish_level(network, field, restore):
    """After the second build: the network's settings put back, the level saved; then the props waited for and counted."""
    log("built: " + stats(network))
    check_paint(field)
    for name, value in restore:
        network.set_editor_property(name, value, notify_mode=NEVER)
    if LEVELS.save_current_level():
        log("saved " + LEVEL)
    else:
        fail("could not save " + LEVEL)
    STATE["phase"] = "settle"
    STATE["since"] = time.time()
    STATE["network"] = network


def settle(network):
    """True when the writes have landed (nothing pending, the props' components there and their number steady), or after 120 s."""
    components = 0
    content = network.get_content()
    for component in content.get_components_by_class(unreal.CSGpuInstancedMeshComponent) if content else []:
        components += component.get_name().startswith("GroundProps")
    steady = components > 0 and components == STATE.get("components") and network.get_editor_property("pending_tiles") == 0
    STATE["components"] = components
    if steady:
        STATE["steady"] = STATE.get("steady", 0) + 1
    else:
        STATE["steady"] = 0
    if STATE["steady"] >= 3:
        return True
    if time.time() - STATE["since"] > 120.0:
        warn("props not steady after 120 s ({} components): counted as they are".format(components))
        return True
    return False


def report(network):
    pages = STATE["level"][1].get_editor_property("num_terrace_pages")
    if pages <= 0:
        fail("the fill painted no terrace cells")
    else:
        log("height map: {} terrace pages".format(pages))
    counts = prop_counts(network)
    log("landed: " + stats(network))
    for _, kind, name, dirt, _ in tiles():
        found = counts.get((kind, dirt), {})
        log("t{} {} d{}: {} props: {}".format(kind, name, dirt, sum(found.values()), ", ".join("{} {}".format(m, n) for m, n in sorted(found.items()))))
    totals = {}
    for (kind, _), found in counts.items():
        totals[kind] = totals.get(kind, 0) + sum(found.values())
    log("by type: " + ", ".join("{} {}".format(kind, totals[kind]) for kind in sorted(totals)))
    if counts.get((0, -1)):
        fail("props outside the painted tiles: {}".format(counts[(0, -1)]))


def end():
    if STATE["handle"] is not None:
        unreal.unregister_slate_post_tick_callback(STATE["handle"])
        STATE["handle"] = None
    if STATE["failed"]:
        unreal.log_error("NCGROUNDPROPS FAILED ({} errors)".format(STATE["failed"]))
    else:
        log("done")
    if QUIT:
        unreal.SystemLibrary.quit_editor()


def tick(delta):
    # Not again from inside itself: a save (its revision control dialog, its thumbnails) or a build ticks the editor's UI, which calls
    # this again before the phase it is in has moved on.
    if STATE.get("busy"):
        return
    STATE["busy"] = True
    try:
        tick_once()
    finally:
        STATE["busy"] = False


def tick_once():
    # Whatever goes wrong ends it: a callback that raises every tick never quits the editor.
    try:
        STATE["ticks"] += 1
        if STATE["ticks"] % 5:
            return
        network, field, restore = STATE["level"]
        if STATE["phase"] == "fill":
            if try_fill(network, field):
                network.rebuild()
                finish_level(network, field, restore)
            elif time.time() - STATE["since"] > 120.0:
                raise RuntimeError("the roads were not built after 120 s: {}".format(network.get_editor_property("last_error")))
            elif STATE["ticks"] % 25 == 0:
                # A headless editor ticks no actor (no realtime viewport): the rebuild the network asks for once its kits' attachment
                # meshes are in never runs there, so it is built again from here while it waits.
                network.rebuild()
        elif STATE["phase"] == "settle":
            if settle(network):
                report(network)
                end()
    except Exception as error:
        fail("level: {}".format(error))
        end()


def make_level():
    """The level, its network built once for its roads, the height map filled from them, built again over it. The rest by ticks."""
    found = open_level()
    if not found:
        return False
    network, road, field = found
    set_network(network, road)
    paint(field)
    # Every tile in one go, whatever video memory another editor holds; put back before saving.
    restore = [(name, network.get_editor_property(name)) for name in ("max_tiles_per_batch", "min_free_video_memory")]
    network.set_editor_property("max_tiles_per_batch", 0, notify_mode=NEVER)
    network.set_editor_property("min_free_video_memory", 0, notify_mode=NEVER)
    network.rebuild()
    STATE["level"] = (network, field, restore)
    STATE["since"] = time.time()
    if try_fill(network, field):
        network.rebuild()
        finish_level(network, field, restore)
    else:
        log("waiting for the roads before filling the height map")
        STATE["phase"] = "fill"
    return True


def run():
    try:
        if STEP in ("", "all", "assets"):
            make_assets()
        if STEP in ("", "all", "level") and not STATE["failed"]:
            if make_level():
                STATE["handle"] = unreal.register_slate_post_tick_callback(tick)
                return
        end()
    except Exception as error:
        fail("{}".format(error))
        end()


run()
