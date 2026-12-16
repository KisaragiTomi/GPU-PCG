# -*- coding: utf-8 -*-
"""Shots of L_NCGroundProps (MakeNCGroundProps.py): the ground props (CSCityGroundProps.h) along a street, four districts, a ground tile
a dirt.

  UnrealEditor.exe <project> /PCGPlugins/CSRoadNet/Props/Ground/L_NCGroundProps -ExecCmds="py <this file>" -nosplash "-NoZenAutoLaunch=127.0.0.1:8558"

Needs the real editor (in UnrealEditor-Cmd the captures come out black). Nothing is saved. The network is built again on opening,
every tile in one go, and the shots wait for its props to land.

Views (1920 x 1080, a horizontal field of 60 degrees but where said):
  t<type>_<district>_d<dirt>_top     each painted ground tile straight down from 125 m, the street upright (+X up, +Y right): the
                                     tile's 64 m along the street and the ground beside it
  t<type>_<district>_d<dirt>_street  the district's cleanest and dirtiest tile from the south sidewalk, along its forecourt (75 degrees)
  t<type>_<district>_overview        the district's four tiles from the south-west, 60 m up
  map_type, map_dirt                 the field's map of the prop types, then of the dirt, over the whole demo from 1100 m up (+X right)

Output: Saved/NCGroundPropsShots/<view>.png and summary.json, and NCGROUNDPROPSSHOT lines in the log: the props drawn in each tile by
mesh (read back from the GPU), the totals by type and by mesh, the set's CheckProps problems, the network's stats and these checks:
  painted    the field's cells are the layout below, as MakeNCGroundProps.py paints it (the dirt a cell past the types, type 0 past the
             band)
  props      every painted tile has props
  buckets    each tile draws only meshes of its (type, dirt) bucket as the set's table makes it (CSCity::GroundPropTable): a district's
             type is never mixed with another's, and its dirt is the tile's own all over the band
  dirt       where a type has meshes with a Dirtiness over 0 (the slum's litter, the snack street's bags), they stand in its dirtiest tile
  unpainted  no props past the painted tiles
  old kit    no ground tile's own component draws a planter or cart shop mesh (the ground kit's slots for them are retired; a guard)
  readable   every count read back (-1 is a readback that failed)
Meshes of the set that stand nowhere are listed, not failed: the vending machines, which only a narrow band along the walls lets
stand, may miss a tile or all. The log's last line is "done" (every check passed) or "FAILED".
"""
import math
import os
import sys
import time

import unreal

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import ue_shots

# The demo's layout, as MakeNCGroundProps.py's: ground tiles TILE_M square from x = 0, district k on tiles 4k..4k+3, its type
# and its tiles' dirts in that order; types painted to BAND_M either side of the street (y = 0), dirts to DIRT_BAND_M, type 0 past them.
TILE_M = 64.0
DISTRICTS = ((1, "rich", (0, 1, 2, 3)), (2, "slum", (3, 2, 1, 0)), (3, "construction", (0, 1, 2, 3)), (4, "snack", (3, 2, 1, 0)))
BAND_M = 40.0
DIRT_BAND_M = BAND_M + 4.0
GROUND_KIT = "/PCGPlugins/CSRoadNet/Houses/NCSimple/DA_NCSimple_Ground"
OLD_KIT_MESHES = ("SM_NC_Planter_W300_D150", "SM_NC_PlanterTree_W200", "SM_NC_CartShop_W240", "SM_NC_CartShop_W300")
W, H = 1920, 1080
# Straight down: the street upright (+X up, +Y right), or across (+X right, +Y down, as the editor's top view).
TOP_UPRIGHT = unreal.Rotator(roll=0.0, pitch=-90.0, yaw=0.0)
TOP_ACROSS = unreal.Rotator(roll=0.0, pitch=-90.0, yaw=-90.0)

ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
OUT_DIR = os.path.join(unreal.Paths.project_saved_dir(), "NCGroundPropsShots")
networks = [a for a in ACTORS.get_all_level_actors() if a.get_class().get_name() == "CSRoadNetworkActor"]
fields = [a for a in ACTORS.get_all_level_actors() if a.get_class().get_name() == "CSCityFieldActor"]
# The wait for the props: since when, and their components' number the last look and how many looks running it held.
STATE = {"since": time.time(), "components": -1, "steady": 0}


def log(text):
    unreal.log("NCGROUNDPROPSSHOT " + text)


def tiles():
    """Each painted ground tile: (type, district name, dirt, column)."""
    out = []
    for k, (kind, name, dirts) in enumerate(DISTRICTS):
        for slot, dirt in enumerate(dirts):
            out.append((kind, name, dirt, 4 * k + slot))
    return out


def look(eye, target):
    return unreal.MathLibrary.find_look_at_rotation(eye, target)


def make_views():
    """(name, eye, rotation, horizontal field of view, the field's map channel to show or None); the maps last."""
    out = []
    tile = TILE_M * 100.0
    for k, (kind, name, dirts) in enumerate(DISTRICTS):
        label = "t{}_{}".format(kind, name)
        for slot, dirt in enumerate(dirts):
            out.append(("{}_d{}_top".format(label, dirt), unreal.Vector((4 * k + slot + 0.5) * tile, 0.0, 12500.0), TOP_UPRIGHT, 60.0, None))
        # From the south sidewalk (the street's edge is 12 m out), 3 m up, along the forecourt and the fronts beyond it.
        for dirt in (min(dirts), max(dirts)):
            x0 = (4 * k + dirts.index(dirt)) * tile
            eye = unreal.Vector(x0 + 400.0, -1050.0, 320.0)
            out.append(("{}_d{}_street".format(label, dirt), eye, look(eye, unreal.Vector(x0 + 3600.0, -1700.0, 80.0)), 75.0, None))
        x0 = 4 * k * tile
        eye = unreal.Vector(x0 - 3000.0, -9000.0, 6000.0)
        out.append(("{}_overview".format(label), eye, look(eye, unreal.Vector(x0 + 2.0 * tile, -800.0, 0.0)), 60.0, None))
    middle = unreal.Vector(2.0 * len(DISTRICTS) * tile, 0.0, 110000.0)
    out.append(("map_type", middle, TOP_ACROSS, 60.0, "PROP_TYPE"))
    out.append(("map_dirt", middle, TOP_ACROSS, 60.0, "PROP_DIRT"))
    return out


views = make_views()


# ---------------------------------------------------------------------------------------------------------------------------------
# What the props came to.
# ---------------------------------------------------------------------------------------------------------------------------------

def prop_set_of(network):
    kit = network.get_editor_property("ground_kit") or unreal.load_asset(GROUND_KIT)
    return kit.get_editor_property("props") if kit else None


def profiles_of(prop_set):
    """The set's props as the checks need them: mesh name -> types, dirt range."""
    out = {}
    for profile in prop_set.get_editor_property("props") if prop_set else []:
        mesh = profile.get_editor_property("mesh") if profile else None
        if not mesh or mesh.get_name() in out:
            continue
        out[mesh.get_name()] = {"types": set(profile.get_editor_property("types")), "dirt": profile.get_editor_property("dirtiness"),
                                "max": profile.get_editor_property("max_dirtiness")}
    return out


def bucket(profiles, kind, dirt):
    """The meshes the table may pick for (type, dirt) (CSCity::GroundPropTable): those serving the type whose dirt range holds the dirt;
    if none, those whose range is nearest it, the cleaner side on a tie."""
    serving = {name: p for name, p in profiles.items() if kind in p["types"]}
    match = {name for name, p in serving.items() if p["dirt"] <= dirt <= p["max"]}
    if match or not serving:
        return match
    gap = {name: dirt - p["max"] if p["max"] < dirt else p["dirt"] - dirt for name, p in serving.items()}
    nearest = min(gap.values())
    below = any(gap[name] == nearest and p["max"] < dirt for name, p in serving.items())
    return {name for name, p in serving.items() if gap[name] == nearest and (p["max"] < dirt) == below}


def read_components(network):
    """Every ground prop component and old kit slot of the network's content: its tile, its mesh, its count read back (blocking).
    A tile's components stand at its middle (CSCityGroundGpuInputs.cpp)."""
    props, old = [], 0
    content = network.get_content()
    tile_cm = TILE_M * 100.0
    for component in content.get_components_by_class(unreal.CSGpuInstancedMeshComponent) if content else []:
        name = component.get_name()
        mesh = component.get_editor_property("base_mesh")
        mesh_name = mesh.get_name() if mesh else "?"
        if name.startswith("GroundTile") and mesh_name in OLD_KIT_MESHES:
            old += max(component.debug_read_drawn_instance_count_sync(), 0)
        if not name.startswith("GroundProps"):
            continue
        at = component.get_world_location()
        props.append({"component": name, "tile": [int(math.floor(at.x / tile_cm)), int(math.floor(at.y / tile_cm))], "mesh": mesh_name,
                      "count": component.debug_read_drawn_instance_count_sync()})
    return props, old


def painted_problems(field):
    wrong = []
    tile = TILE_M * 100.0
    for kind, name, dirt, column in tiles():
        x = (column + 0.5) * tile
        for y in (-BAND_M * 50.0, BAND_M * 50.0):
            got = (field.prop_type_at(unreal.Vector2D(x, y)), field.prop_dirt_at(unreal.Vector2D(x, y)))
            if got[0] != kind or abs(got[1] - dirt) > 1e-3:
                wrong.append("{} d{} at ({:.0f}, {:.0f}) m: type {}, dirt {:g}".format(name, dirt, x / 100.0, y / 100.0, got[0], got[1]))
        # A cell past the types: type 0 (nothing, whatever the set's AutoType), the tile's dirt; past that, type 0 still.
        for y in (-(BAND_M + 2.0) * 100.0, (BAND_M + 2.0) * 100.0):
            got = (field.prop_type_at(unreal.Vector2D(x, y)), field.prop_dirt_at(unreal.Vector2D(x, y)))
            if got[0] != 0 or abs(got[1] - dirt) > 1e-3:
                wrong.append("{} d{} at ({:.0f}, {:.0f}) m: type {}, dirt {:g}, wanted 0 and {}".format(name, dirt, x / 100.0, y / 100.0, got[0], got[1], dirt))
        outside = field.prop_type_at(unreal.Vector2D(x, (DIRT_BAND_M + 2.0) * 100.0))
        if outside != 0:
            wrong.append("{} d{}: type {} past the band, wanted 0".format(name, dirt, outside))
    return wrong


def summarise(network):
    """The counts by tile, type and mesh, the checks, written to summary.json and the log; True when every check passed."""
    prop_set = prop_set_of(network)
    problems = []
    if prop_set:
        prop_set.check_props()
        problems = list(prop_set.get_editor_property("problems"))
    profiles = profiles_of(prop_set)
    components, old = read_components(network)
    by_column = {column: (kind, name, dirt) for kind, name, dirt, column in tiles()}
    counts = {}
    outside = {}
    unreadable = []
    for row in components:
        if row["count"] < 0:
            unreadable.append(row["component"])
        column = row["tile"][0]
        target = counts.setdefault(by_column[column], {}) if column in by_column else outside
        target[row["mesh"]] = target.get(row["mesh"], 0) + max(row["count"], 0)
    by_type, by_mesh = {}, {}
    for (kind, _, _), found in counts.items():
        by_type[kind] = by_type.get(kind, 0) + sum(found.values())
        for mesh, n in found.items():
            by_mesh[mesh] = by_mesh.get(mesh, 0) + n

    checks = []

    def check(name, ok, detail):
        checks.append({"check": name, "ok": bool(ok), "detail": detail})

    wrong = painted_problems(fields[0]) if fields else ["no field"]
    check("painted", not wrong, "; ".join(wrong) or "{} tiles as laid out".format(len(tiles())))
    empty = ["t{} {} d{}".format(kind, name, dirt) for kind, name, dirt, _ in tiles() if sum(counts.get((kind, name, dirt), {}).values()) == 0]
    check("props", not empty, "no props in " + ", ".join(empty) if empty else "every painted tile has props")
    strays = []
    for (kind, name, dirt), found in sorted(counts.items()):
        allowed = bucket(profiles, kind, dirt)
        extra = sorted(mesh for mesh, n in found.items() if n > 0 and mesh not in allowed)
        if extra:
            strays.append("t{} {} d{}: {}".format(kind, name, dirt, ", ".join(extra)))
    check("buckets", profiles and not strays, "; ".join(strays) if strays else "every tile's meshes from its bucket" if profiles else "no set on the kit")
    missing = []
    for kind, name, dirts in DISTRICTS:
        dirty = sorted(mesh for mesh, p in profiles.items() if kind in p["types"] and 0 < p["dirt"] <= max(dirts))
        found = counts.get((kind, name, max(dirts)), {})
        lacking = [mesh for mesh in dirty if found.get(mesh, 0) == 0]
        if dirty and len(lacking) == len(dirty):
            missing.append("t{} {} d{}: none of {}".format(kind, name, max(dirts), ", ".join(dirty)))
    check("dirt", not missing, "; ".join(missing) or "the dirtier meshes stand in each type's dirtiest tile")
    check("unpainted", not outside, "props past the painted tiles: {}".format(outside) if outside else "none past the painted tiles")
    check("old kit", old == 0, "{} old planters and cart shops".format(old))
    check("readable", not unreadable, "unread: " + ", ".join(unreadable) if unreadable else "{} components read".format(len(components)))
    never = sorted(mesh for mesh in profiles if by_mesh.get(mesh, 0) == 0)

    stats = {name: network.get_editor_property(name) for name in ("num_ground_tiles", "ground_tile_size_in_use", "ground_prop_tiles_rebuilt",
                                                                  "num_buildings", "pending_tiles", "last_error")}
    summary = {"counts": {"t{} {} d{}".format(kind, name, dirt): counts.get((kind, name, dirt), {}) for kind, name, dirt, _ in tiles()},
               "by_type": {str(kind): n for kind, n in sorted(by_type.items())}, "by_mesh": dict(sorted(by_mesh.items())), "never": never,
               "outside": outside, "old_kit": old, "checks": checks, "problems": problems, "network": {k: str(v) for k, v in stats.items()},
               "set": prop_set.get_path_name() if prop_set else None, "components": components, "shots": shots.done}
    ue_shots.write_json(OUT_DIR, summary)

    log("network: " + ", ".join("{} {}".format(k, v) for k, v in stats.items()))
    log("set {}: {}".format(summary["set"], "; ".join(problems) if problems else "CheckProps: every prop can be placed"))
    for kind, name, dirt, _ in tiles():
        found = counts.get((kind, name, dirt), {})
        log("counts t{} {} d{}: {} props: {}".format(kind, name, dirt, sum(found.values()), ", ".join("{} {}".format(m, n) for m, n in sorted(found.items()))))
    log("by type: " + ", ".join("{} {}".format(kind, n) for kind, n in sorted(by_type.items())))
    log("by mesh: " + ", ".join("{} {}".format(m, n) for m, n in sorted(by_mesh.items())))
    if never:
        log("never placed: " + ", ".join(never))
    for row in checks:
        text = "check {}: {} ({})".format(row["check"], "ok" if row["ok"] else "FAILED", row["detail"])
        if row["ok"]:
            log(text)
        else:
            unreal.log_error("NCGROUNDPROPSSHOT " + text)
    return all(row["ok"] for row in checks)


# ---------------------------------------------------------------------------------------------------------------------------------
# The shots.
# ---------------------------------------------------------------------------------------------------------------------------------

def landed(network):
    """The props' writes have landed: nothing pending and the props' components there, their number the same three looks running;
    or 180 s have gone by."""
    content = network.get_content()
    components = sum(1 for c in (content.get_components_by_class(unreal.CSGpuInstancedMeshComponent) if content else []) if c.get_name().startswith("GroundProps"))
    if components > 0 and components == STATE["components"] and network.get_editor_property("pending_tiles") == 0:
        STATE["steady"] += 1
    else:
        STATE["steady"] = 0
    STATE["components"] = components
    if STATE["steady"] >= 3:
        log("landed: {} prop components after {:.1f} s".format(components, time.time() - STATE["since"]))
        return True
    if time.time() - STATE["since"] > 180.0:
        unreal.log_warning("NCGROUNDPROPSSHOT props not steady after 180 s ({} components): shooting as they are".format(components))
        return True
    return False


def begin(view):
    if view[4]:
        ue_shots.show_field_map(fields, view[4])


# Each view: at least 48 frames and 3 seconds (eye adaptation and Lumen settle in time, not in frames). After the first 60 ticks
# (streaming, the proxies and the first Lumen frames) the props are looked at every 10 ticks until they have landed.
shots = ue_shots.Shots("NCGROUNDPROPSSHOT", OUT_DIR, views, width=W, height=H, seconds=3.0, ready=lambda: landed(networks[0]), ready_every=10,
                       on_begin=begin, on_finish=lambda: summarise(networks[0]) if len(networks) == 1 else False)

if len(networks) != 1 or len(fields) != 1:
    unreal.log_error("NCGROUNDPROPSSHOT {} networks and {} fields in {}, wanted one of each: open L_NCGroundProps".format(len(networks), len(fields), world.get_name()))
    ACTORS.destroy_actor(shots.capture)
    unreal.SystemLibrary.quit_editor()
else:
    ue_shots.build_network(networks[0])
    # The sun high from the south-west and more sky, so that the props' shaded sides read from above and along the street.
    ue_shots.turn_sun(pitch=-50.0, yaw=35.0, sky=3.0)
    log("{} views; waiting for the props".format(len(views)))
    shots.start()
