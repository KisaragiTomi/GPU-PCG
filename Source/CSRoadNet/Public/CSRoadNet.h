#pragma once

// The CS2 Road Lab port (Docs/CS2RoadsGpu.md was folded into the module's headers and deleted on 2026-11-12):
//  - Conventions: struct layouts shared by C++ (CSRoadCore.h) and HLSL in Shaders/Private/CSRoad/CSRoadTypes.ush, hand-edited
//    since the C# side settled; entities, prefabs and composition tables count from 1 (0 = Entity.Null). Work is in Unity
//    metres (y up) and written to UCSMesh as (x, -z, y) * 100 times the actor transform, swapping each triangle's 2nd and 3rd
//    index (Unity's front face is the other way round). Road and tile components live in world space under a separate Root
//    with an identity transform: made the actor's root they would apply the actor's transform twice.
//  - Precision: Unity.Mathematics min/max/clamp differ from HLSL's on NaN, use CSRoadMath.ush's U_ versions; every kernel's
//    outputs are `precise` (DXC's default fast flag reorders a + 18b - 18c + 6d and is off by metres); trig is U_sin/U_cos/
//    U_tan/U_acos (Cephes, 1-2 ulp). HLSL 2021: vector logic via and()/or()/select(), no ?: on structs, and line/triangle/
//    point are keywords.
//  - Differences from the original: imported networks have no sub-objects or aux nets (CalculateMiddleRadius and
//    GetFixedNodeOffset are 0); CalculateNodeGeometry's second round reads a copy taken before it; TightBounds takes the limit
//    f4 / (2 f3) when the cubic term is 0; at most 16 edges a node (GpuMaxNodeEdges); refinement midpoints are not shared
//    (more vertices than C#, same positions, closed), depth limit 19; traffic is a preview only.
//  - Verification is the CSRoadNet automation suite (Golden RoadLab exports under Data/CS2Road/Golden; the C# reference is
//    itself only stable to a few ulp, which can move geometry by metres) and the levels L_RoadTierMini / L_RoadTierTest /
//    L_PalmslandSplines with Scripts/CS2Road/*Check.py.

#include "CoreMinimal.h"
#include "Modules/ModuleManager.h"

DECLARE_LOG_CATEGORY_EXTERN(LogCSRoadNet, Log, All);

// The CS2 data the road network reads, kept in the plugin so that it needs no CitiesSkylines-Road2-C# checkout:
// <PCGPlugins>/Data/CS2Road with Prefabs (prefabs.json, raw-prefabs.json, pieces.bin), Palmsland (a snapshot and its
// heightmaps) and Golden (the tests' RoadLab export). Extracted from the game, so not in git (CSRoadNet.h, "数据").
CSROADNET_API FString CSRoadDataDir();

class FCSRoadNetModule : public IModuleInterface
{
public:
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;
};
