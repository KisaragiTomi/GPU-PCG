# -*- coding: utf-8 -*-
"""One shot from each camera of the open level whose label starts with Shot_: L_NCSimplePlacement (MakeNCSimpleModules.py,
the facade modules with their placement areas laid over them in their kinds' colours) or L_NCFacadeAttachments
(MakeNCFacadeAttachments.py, buildings with their air conditioners and signs).

  UnrealEditor.exe <project> /PCGPlugins/CSRoadNet/Houses/NCSimple/Placement/L_NCSimplePlacement -ExecCmds="py <this file>"

Needs the real editor (in UnrealEditor-Cmd the captures come out black). Nothing is saved.

Output: Saved/NCPlacementShots/<level>, <camera label>.png.
"""
import os
import sys

import unreal

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import ue_shots

OUT_DIR = os.path.join(unreal.Paths.project_saved_dir(), "NCPlacementShots", unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world().get_name())

ACTORS = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
cameras = sorted((actor for actor in ACTORS.get_all_level_actors() if isinstance(actor, unreal.CameraActor) and actor.get_actor_label().startswith("Shot_")),
                 key=lambda actor: actor.get_actor_label())
views = [(camera.get_actor_label(), camera.get_actor_location(), camera.get_actor_rotation(),
          camera.get_editor_property("camera_component").get_editor_property("field_of_view")) for camera in cameras]
if not views:
    unreal.log_error("NCPLACEMENTSHOT no Shot_ cameras in this level")

# Each view: at least 48 frames and 3 seconds (eye adaptation and Lumen settle in time, not in frames).
ue_shots.Shots("NCPLACEMENTSHOT", OUT_DIR, views, seconds=3.0).start()
