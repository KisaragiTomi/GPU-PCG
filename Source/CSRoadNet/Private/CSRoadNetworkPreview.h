// The whole network's preview (ACSRoadNetworkActor::BuildPreview, CSRoadNetworkPreview.cpp): made from the whole network's graph,
// lanes and GPU geometry, by a whole build, by a build in tiles that had every road, and once edits settle (RefreshPreview). It
// holds the traffic (its lanes and cars on the GPU, CSRoadTrafficGpu.h), and brings up to date what else needs the whole network: the terrain layer
// (bShapeTerrain), the bridge piers (bBuildBridgePiers), and the roads' shapes the ground keeps clear (UpdateGroundShapes).
//
// The roads' shapes are taken only while the network makes ground (bBuildGround): with it off they were the preview's largest
// part and nothing read them (CityEditGpu A8, 2026-11-18; measured 11-17 on Palmsland: 173 ms of a 294 ms preview frame, 169k road
// pieces and 266k surface quads). Off, the preview takes none and drops any it kept. Turned on, the ground's first write takes
// the roads as their curves, and the preview after that build (edits settled, or at once with every road) lands their shapes and
// writes the tiles they change again: what the ground ends up as is what it was. The terrain layer, the bridge piers and the
// traffic are made as before; the traffic runs on the GPU and keeps running in the editor (bTrafficInEditor; CityEditGpu C4), its cars carried
// over from one preview to the next where their lanes did not change (ClearPreview only retires its lanes).
//
// Made again only when something it reads changed (CityEditGpu, 2026-11-18; before, every build in tiles asked for it, and a terrace
// stroke, which changes no road, cost the whole preview once edits settled: 1 ms on L_NCCornerTest, 196-307 ms on Palmsland). A
// build in tiles marks it stale when a road came, went or asks for something else (FTileState's affected roads and tiles gone, or
// every road after a change of the tile signature) or when PreviewSignature differs from the last preview's: the ground, terrain and
// pier settings BuildPreview reads, and the snapshot terrain it is made on. A build whose only change is field, terrace, path or
// reserved-plot boxes leaves it as it is, and none of it reads those: lanes, piers, the terrain footprint and the ground's road
// shapes come from the graph, its GPU geometry and the snapshot's terrain, and the piers' ground trace (bTraceBridgeGround) ignores
// the network and its content, while the field and the paths have no collision. A landscape sculpted or a mesh placed under a
// bridge since is traced at the next preview a road or a setting asks for. The terrain settings mark it stale themselves
// (PostEditChangeProperty), the traffic settings are TickPreview's, a build that drops a preview on its way asks for it again, and
// a whole build makes it every time. Test: Tiles.PreviewOnlyForRoads (PreviewBuildsForTest counts BuildPreview).
#pragma once

#include "CSRoadLanes.h"
#include "CSRoadTrafficGpu.h"

struct FCSRoadNetworkPreview
{
	// CityEditGpu C4: the traffic on the GPU (CSRoadTrafficGpu.h), and the settings its last reset took (Count INDEX_NONE: never started). The
	// preview lives as long as the network: ClearPreview retires the lanes, the next BuildPreview carries the cars over.
	CSRoadTraffic::FSimulation Traffic;
	int32 Count = INDEX_NONE;
	int32 Seed = 0;
	float Speed = 0;
	float Gap = 0;
	// CityEditGpu C4: the game thread's time in the traffic's tick over the current second (TrafficGameThreadMs, CSRoad.Traffic.Log), and the
	// steps when it began.
	double WindowStart = 0.0;
	double WindowMs = 0.0;
	int32 WindowFrames = 0;
	uint64 WindowSteps = 0;
};
