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
//
// The bridge piers with CSRoad.BridgeIslands 1 (CityEditGpu C3 P6, CSRoadBridgePiers.h) follow the road map instead, island by island: a build
// in tiles notes the roads it put into the map or took out of it (AdvanceTiles, once the map is updated and the build committed), a build of
// everything and a whole build mark them whole, and once edits settle (as the preview waits) and the map's mirror has caught up they are laid
// out again (TickBridgePiers: Apply, or Rebuild when whole). BuildPreview leaves them out, ClearPreview leaves them standing, PreviewSignature
// leaves out the pier settings (TickBridgePiers follows those, the material at once), and a setting of theirs builds nothing. With
// bTraceBridgeGround on, the ground the terrain layer changed is traced again (TakeTerrainGroundChanges, taken while they stand on any);
// RegroundBridgePiers traces every pier's again. Test: Bridge.IslandsNetwork.
//
// The traffic's lanes with CSRoad.LanesGpu 1 (CityEditGpu C3 P5, CSRoadLanesGpu.h) follow the network as the road map does instead: a build in
// tiles writes the lanes of the roads its edit affected, from the detection's sub-graph, and takes out those of the roads gone, as soon as the
// detection lands, whatever tiles stay pending (AdvanceTiles: UpdateTrafficLanes); a build of everything and a whole build write the table
// whole. The cars on it are carried over in the update's own graph (TrafficRepairCS). BuildPreview leaves the traffic out and ClearPreview
// leaves it driving; the counts come from the table (TickPreview). An update the table refuses (out of step with the network) leaves it to be
// written whole from the preview's graph once edits settle (TickPreviewJob). Switched off, the table is let go and the preview's CPU lanes
// drive the traffic again; switched on, a table not written since is written whole the same way. Test: Lanes.GpuNetwork.
#pragma once

#include "CSRoadBridgePiers.h"
#include "CSRoadLanes.h"
#include "CSRoadTrafficGpu.h"

struct FCSRoadNetworkPreview
{
	// CityEditGpu C3: the lane table on the GPU (CSRoadLanesGpu.h) the traffic drives on while CSRoad.LanesGpu is 1, written road by road as
	// edits land (Traffic.UpdateLanes) and whole by a whole build. Declared before the traffic, which reads it.
	CSRoad::FLanesGpu Lanes;
	// CSRoad.LanesGpu as TickPreview last saw it (a switch lets the table go, or has it written whole), and the update whose counts it logged.
	bool bLanesGpu = false;
	uint32 LoggedLaneSerial = 0;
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
	// CityEditGpu C3 P6: the bridge piers that follow the road map (CSRoad.BridgeIslands 1, above), and whether the map was replaced since they
	// were laid out (a build of everything, a whole build): laid out whole (Rebuild), not island by island.
	CSRoadBridgePiers::FPiers Piers;
	bool bPiersWhole = false;
};
