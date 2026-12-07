// What the network keeps for the roads as a whole besides the road map (CSRoadMapGpu.h) and its tiles: the traffic, its lane table and its cars
// on the GPU (CSRoadTrafficGpu.h), and the bridge piers. It is named for the whole network's preview it was, made from the whole network's graph
// and GPU geometry by every build that had every road and once edits settled (CityEditGpu C3 took it apart; P7, 2026-12, took out the last of
// it), and so are the network's names for it and for what waited for it (Preview, PreviewForTest, PreviewRoads, PreviewTerrain, PreviewJob,
// bPreviewStale, IsPreviewPending; the test Tiles.PreviewOnlyForRoads): nothing here is made from the whole network's graph any more, but the
// lane table when it is out of step (below). The ground takes its roads from the road map (CSCityGroundRoads.h) and the terrain layer
// (bShapeTerrain) follows the map itself (CSRoadTerrainLayer.h): nothing here is theirs. The traffic runs on the GPU and keeps running in the
// editor (bTrafficInEditor; CityEditGpu C4).
//
// The traffic's lanes (CityEditGpu C3 P5, CSRoadLanesGpu.h) follow the network as the road map does: a build in tiles writes the lanes of the
// roads its edit affected, from the detection's sub-graph, and takes out those of the roads gone, as soon as the detection lands, whatever tiles
// stay pending (AdvanceTiles: UpdateTrafficLanes); a build of everything and a whole build write the table whole. The cars on it are carried
// over in the update's own graph (TrafficRepairCS); the counts come from the table (TickPreview). An update the table refuses leaves it out of
// step (FLanesGpu::NeedsReplaceAll): once edits settle it is written whole from the network as last built (ACSRoadNetworkActor::StartLaneResync:
// the whole network's graph and GPU geometry made again, its tables not read back); in step, edits settling costs it nothing. A whole update it
// refuses is not tried again until the next road edit. Tests: Lanes.GpuNetwork, Lanes.GpuResync.
//
// The bridge piers (CityEditGpu C3 P6, CSRoadBridgePiers.h) follow the road map's mirror, island by island: a build in tiles notes the roads it
// put into the map or took out of it (AdvanceTiles, once the map is updated and the build committed), a build of everything and a whole build
// mark them whole, and once edits settle and the mirror has caught up they are laid out again (TickBridgePiers: Apply, or Rebuild when whole).
// Their settings build nothing (the material at once, the rest once edits settle); turned off they go, turned on they are laid out whole from
// the mirror. With bTraceBridgeGround on, the ground the terrain layer changed is traced again (TakeTerrainGroundChanges, taken while they stand
// on any); RegroundBridgePiers traces every pier's again. Test: Bridge.IslandsNetwork.
//
// A build in tiles that changed a road (FTileState's affected roads and tiles gone), an update that left the lane table out of step, and a build
// that dropped a lane resync on its way (RunBuild) have the network wait for edits to settle (bPreviewStale; IsPreviewPending for the tests); a
// build of everything, which wrote the table whole, and a build whose only change is field, terrace, path or reserved-plot boxes do not, and
// nothing here reads those boxes (CityEditGpu 2026-11-18: before, a terrace stroke cost the whole preview once edits settled, 196-307 ms on
// Palmsland). Edits settle when no build is on or asked for and none has been for a moment (ACSRoadNetworkActor::EditsSettled). Test:
// Tiles.PreviewOnlyForRoads.
#pragma once

#include "CSRoadBridgePiers.h"
#include "CSRoadLanes.h"
#include "CSRoadTrafficGpu.h"

struct FCSRoadNetworkPreview
{
	// CityEditGpu C3: the lane table on the GPU (CSRoadLanesGpu.h) the traffic drives on, written road by road as edits land
	// (Traffic.UpdateLanes) and whole by a whole build. Declared before the traffic, which reads it.
	CSRoad::FLanesGpu Lanes;
	// The table's update whose counts TickPreview last logged (CSRoad.Traffic.Log).
	uint32 LoggedLaneSerial = 0;
	// CityEditGpu C4: the traffic on the GPU (CSRoadTrafficGpu.h), and the settings its last reset took (Count INDEX_NONE: never started). The
	// preview lives as long as the network; DestroyContent retires its lanes.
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
	// CityEditGpu C3 P6: the bridge piers that follow the road map (above), and whether the map was replaced since they were laid out (a build
	// of everything, a whole build): laid out whole (Rebuild), not island by island.
	CSRoadBridgePiers::FPiers Piers;
	bool bPiersWhole = false;
};
