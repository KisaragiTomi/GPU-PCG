# UE Python: the local bounds (cm) of Night City's pipe meshes (nc_pipe_meshes.json from nc_pipe_instances.py) -> nc_pipe_bounds.json,
# both in the data folder: the NC_DATA environment variable, else this script's folder. nc_pipes.py takes each piece's pipe axis,
# diameter and length from them.
#
#   UnrealEditor-Cmd.exe <project> -ExecutePythonScript=<this file> -unattended -nosplash -RenderOffscreen
import json
import os

import unreal

DATA = os.environ.get("NC_DATA") or os.path.dirname(os.path.abspath(__file__))
NC = "/Game/BuildingGenerator/Cyberpunk2077/Meshes"
out = {}
for asset in json.load(open(os.path.join(DATA, "nc_pipe_meshes.json"))):
    mesh = unreal.EditorAssetLibrary.load_asset("{}/{}/{}".format(NC, asset[3:5], asset))
    if not mesh:
        continue
    box = mesh.get_bounding_box()
    out[asset] = [round(box.min.x, 1), round(box.min.y, 1), round(box.min.z, 1), round(box.max.x, 1), round(box.max.y, 1), round(box.max.z, 1)]
with open(os.path.join(DATA, "nc_pipe_bounds.json"), "w") as f:
    json.dump(out, f)
unreal.log("NCPIPEBOUNDS done {}".format(len(out)))
