"""The plots' handles' Blueprint and its place in the city's levels (CityLotEdit, 2026-11-27; CSCityLotEditActor.h, CSCityLotEditSetup.h).

Makes /PCGPlugins/CSRoadNet/Editor/BP_CityLotEdit (a Blueprint of ACSCityLotEditActor whose function ToggleHandles, Call In Editor in the
ViewEdit category, calls the actor's ToggleLotHandles: the ViewEdit panel floats it at the viewport's top left while the actor is selected) and puts one in each
of LEVELS, saving them. Run in the editor, or headless:
  UnrealEditor-Cmd.exe <uproject> -ExecutePythonScript="<this file>" -unattended -nosplash -stdout -RenderOffscreen -AbsLog="<log>"
"""
import unreal

PACKAGE = "/PCGPlugins/CSRoadNet/Editor/BP_CityLotEdit"
LEVELS = [
    "/PCGPlugins/CSRoadNet/Houses/NCSimple/L_NCBlocksHill",
]


def main():
    path = unreal.CSCityLotEditSetup.make_lot_edit_blueprint(PACKAGE)
    if not path:
        unreal.log_error("CityLotEdit: no Blueprint made at " + PACKAGE)
        return
    unreal.log("CityLotEdit: Blueprint " + path)
    levels = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    editor = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem)
    for level in LEVELS:
        if not levels.load_level(level):
            unreal.log_error("CityLotEdit: could not load " + level)
            continue
        actor = unreal.CSCityLotEditSetup.place_lot_edit(editor.get_editor_world(), path, unreal.Vector(0.0, 0.0, 500.0))
        if not actor:
            unreal.log_error("CityLotEdit: nothing placed in " + level)
            continue
        saved = levels.save_current_level()
        unreal.log("CityLotEdit: %s in %s (saved: %s)" % (actor.get_name(), level, saved))


main()
