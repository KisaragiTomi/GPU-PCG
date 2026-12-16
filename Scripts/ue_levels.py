# -*- coding: utf-8 -*-
"""What the plugin's level generators (Scripts/NightCity/Make*.py, Scripts/CS2Road/Make*.py) share: a new level from the engine's
default template without the template's floor, and the plane they lay as ground.

A script in one of those folders puts this folder on sys.path and imports it:

  sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
  import ue_levels
"""
import unreal

# The engine's default level: sky, sun, fog and a 10 m floor (SM_Template_Map_Floor).
TEMPLATE = "/Engine/Maps/Templates/Template_Default"


def new_level(path):
    """A level made at path from TEMPLATE and opened, the template's floor taken out: the generators lay their own ground (or none,
    where a floor would cut through the roads). False when the editor could not make it."""
    if not unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).new_level_from_template(path, TEMPLATE):
        return False
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    for actor in actors.get_all_level_actors():
        component = actor.get_component_by_class(unreal.StaticMeshComponent) if isinstance(actor, unreal.StaticMeshActor) else None
        mesh = component.get_editor_property("static_mesh") if component else None
        if mesh and mesh.get_name() == "SM_Template_Map_Floor":
            actors.destroy_actor(actor)
    return True


def ground_plane(location, scale, material="/Engine/BasicShapes/BasicShapeMaterial", label="Ground", rotation=None):
    """The engine's 1 m plane (/Engine/BasicShapes/Plane) placed at location (turned by rotation, when given), scaled by scale and
    labelled label, material on it: a path, loaded after the plane is placed, or a material."""
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    if rotation is None:
        ground = actors.spawn_actor_from_class(unreal.StaticMeshActor, location)
    else:
        ground = actors.spawn_actor_from_class(unreal.StaticMeshActor, location, rotation)
    ground.set_actor_label(label)
    ground.set_actor_scale3d(scale)
    component = ground.get_component_by_class(unreal.StaticMeshComponent)
    component.set_editor_property("static_mesh", unreal.load_asset("/Engine/BasicShapes/Plane"))
    component.set_material(0, unreal.load_asset(material) if isinstance(material, str) else material)
    return ground
