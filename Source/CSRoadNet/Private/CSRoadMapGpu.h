// The road map: the roads the network draws, kept on the GPU for whatever else has to know where they are (2026-11-23; the user: houses
// will need to ask for junctions and whether a place is road). Every road a road tile draws, as the curves of its outline; every node, with
// the roads round it in order; a hashed grid of both. Asked from any pass through CSRoadMap.ush.
//
// Why curves and not a distance field (11-23): a junction is topology (which roads meet, in what order, where their corners are), which a
// field cannot say; plots keep to their kerbs within a millimetre and alleys are 2 m wide, where a 0.5 m field rounds the corners; bridges and
// tunnels lie over and under the ground's roads, which a plane cannot hold; and Palmsland (5,667 roads, 771 tiles of 256 m) at 0.5 m would be
// ~400 MB for 16 bits of distance alone, against a few MB of curves. The distance comes exactly from the curves (CSRoadMap.ush, RoadMapAt):
// a field, where something wants one (a material, a blur), is to be made from the map for a tile at a time, never kept as the truth.
//
// Rules (what is implemented):
//  - A road's record is its geometry as the build made it on the GPU (CSRoadGpuGeometry.h: EdgeGeometry, the start and end EdgeNodeGeometry,
//    its curve), written by a pass from the build's own pooled tables in a graph of its own after the tiles' meshes (nothing read back, the
//    CPU hands out slots): 15 curves (the centre, its two halves' edges, its share of the junction at each end: two halves and the middle
//    curve), its surface strips and outer edges as the ground takes them (UpdateGroundShapes: a point is on a road where the ground is cut),
//    the box of its curves' control points, its half width, flags (elevated, tunnel from its composition; alley and plots from its spline).
//    In the map's frame: world cm relative to Origin (a whole number of 64 m pages, as the plots' and the field's), z the world's.
//  - Written where the road tiles are (ACSRoadNetworkActor::AdvanceTiles): a tile written replaces its roads in the map, all of them (a road's
//    junctions depend on its neighbours: a road whose key stayed may still come out another way); a tile written empty, parked or removed
//    takes its roads out. So the map is what the tiles draw, a batch at a time: a tile left pending keeps its roads as drawn. A whole build
//    (bLocalUpdate off) replaces everything, its nodes by their entities. A road is kept by its key (FTileRoad::Key: prefab, curve, data and
//    both nodes' data), a node by its position's key (FTileRoad::StartNode/EndNode). A road written again keeps its slot; a slot let go may be
//    given again in the next update; another tile size, Reset or a whole build clears everything first.
//  - A node's record (written after the roads, from their records): where it is, its roads in order of their way out (counter-clockwise from
//    -X), how far their shares of it reach, its z range. The CPU lists a node's roads (those in the map ending on it); the GPU drops any whose
//    record is gone or no longer ends there (a slot given to another road), so a node rewritten after only some of its roads is right as far
//    as the map goes, and complete once the rest are written. A node with none left goes.
//  - The grid: 32 m cells hashed into 512 x 512 buckets (as CSCityLots.usf), binned again on the GPU at every update (count, scan, fill) by
//    each record's exact box (a node: its reach round it). Its room is counted on the CPU from looser boxes (the road's curve's control points
//    in the world, its half width and 40 m round them; a node: 60 m and the widest of its roads), so a box the GPU finds is within the CPU's
//    unless a junction reaches past that: what does not fit is dropped and counted (DropsForTest).
//  - Queries (CSRoadMap.ush): RoadMapAt (the nearest outer edge within reach, signed: negative on a road; the surface under the point and
//    whose), RoadMapIsRoad, RoadMapNearestNode (a junction: three roads or more), RoadMapCornerOf (the two roads either side of a point round
//    a node). Curves are taken as chords within 2 cm (the ground's tolerance). Ties go to the lower slot, so nothing depends on the order the
//    grid lists things in. Bridges and tunnels are kept, flagged: the ground's queries leave them out with Exclude.
//  - Consumers bind FCSRoadMapParameters (SetRoadMapParameters) in their own graphs. The render thread runs the map's updates and their
//    graphs in order, so a graph made after an update reads it. Nothing marks a consumer dirty when the map changes yet: whoever starts to
//    read it has to put what it reads into its own fingerprints (a building tile, CSCityGpuDirty.h), or a junction that changed under a plot
//    that did not would leave that tile as it was.
//  - It is written once the road meshes' geometry is back (FinishWholeBuild; a tile batch as it is written), frames after the building tiles'
//    scan of the same build was started (BuildBatchBuildings runs first): a scan reads the roads as they were. The air blocks (CityEditGpu C2)
//    read the plots' road stretches instead, which go up with the scan's own derive; a building pass that reads the map has to wait for it or
//    be scanned again once it is written.
//
// Numbers (estimates, not measured): 48 float4s (768 B) a road, 10 (160 B) a node; Palmsland ~5.7 k roads and about as many nodes: ~5.3 MB,
// the grid 1 MB of offsets and a few items a road. An update uploads 32 B a road written and 80 B a node, and bins every record again.
//
// Not done: nothing reads it yet but the tests (City.RoadMap*); the preview, the ground, the plots, the terrace cut and the traffic keep the
// copies of the roads they had (CSCityGroundResident.h, CSCityLotsGpu.h, CSCityTerraceCut.h, CSRoadTerrainLayer.h, CSRoadTrafficGpu.h);
// paths (ACSCityPathActor) are not in it; the carriageway's own edges are not kept apart from the outer ones.
#pragma once

#include "CoreMinimal.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"
#include "ShaderParameterStruct.h"

class FRDGBuilder;

// What a pass binds to ask the road map (CSRoadMap.ush), set by CSRoad::SetRoadMapParameters.
BEGIN_SHADER_PARAMETER_STRUCT(FCSRoadMapParameters, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RoadMapRoads)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RoadMapNodes)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, RoadMapGridOffsets)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, RoadMapGridItems)
	SHADER_PARAMETER(FVector2f, RoadMapShift)
	SHADER_PARAMETER(float, RoadMapInvCell)
	SHADER_PARAMETER(uint32, RoadMapItems)
	SHADER_PARAMETER(uint32, RoadMapOn)
END_SHADER_PARAMETER_STRUCT()

namespace CSRoad
{
struct FPooledGeometry;

// As CSRoadMapCommon.ush.
inline constexpr uint32 RoadMapRoadStride = 48;
inline constexpr uint32 RoadMapNodeStride = 10;
inline constexpr int32 RoadMapNodeRoads = 16;
inline constexpr double RoadMapCellCm = 3200.0;
inline constexpr uint32 RoadMapBuckets = 512u * 512u;
inline constexpr uint32 RoadMapItemNode = 0x80000000u;
inline constexpr uint32 RoadMapNodeEnd = 0x80000000u;
inline constexpr uint32 RoadMapNone = 0xFFFFFFFFu;

// A record's flags (the shader's ROADMAP_*).
namespace RoadMapFlag
{
inline constexpr uint32 Valid = 1u;
inline constexpr uint32 Elevated = 2u;
inline constexpr uint32 Tunnel = 4u;
inline constexpr uint32 Alley = 8u;
inline constexpr uint32 Plots = 16u;
}

// A road as a written tile draws it, for the map: its key, its entity in the build's tables, its nodes' keys and where they are (world cm),
// its flags (RoadMapFlag::Alley, Plots) and prefab (FRoadMapGpu::PrefabId), and a box its outline lies within (world cm: its curve's control
// points, its half width and a margin; the grid's room is counted from it).
struct FRoadMapRoad
{
	uint64 Key = 0;
	int32 Entity = 0;
	uint64 StartNode = 0;
	uint64 EndNode = 0;
	FVector2D StartAt = FVector2D::ZeroVector;
	FVector2D EndAt = FVector2D::ZeroVector;
	uint32 Flags = 0;
	uint32 Prefab = 0;
	double HalfWidth = 0.0;
	FBox2D Reach = FBox2D(ForceInit);
};

// The map's buffers, render thread only: set by its updates, read by the passes that bind them.
class FRoadMapGpuData
{
public:
	TRefCountPtr<FRDGPooledBuffer> Roads;
	TRefCountPtr<FRDGPooledBuffer> Nodes;
	TRefCountPtr<FRDGPooledBuffer> GridOffsets;
	TRefCountPtr<FRDGPooledBuffer> GridItems;
	TRefCountPtr<FRDGPooledBuffer> Stats;
	// Slots the buffers hold, the slots in use (one past the highest), the grid's room.
	uint32 RoadCapacity = 0;
	uint32 NodeCapacity = 0;
	uint32 RoadSlots = 0;
	uint32 NodeSlots = 0;
	uint32 GridCapacity = 0;
	FVector2D Origin = FVector2D::ZeroVector;
	uint32 Updates = 0;
};

// Render thread: Out bound to Data, for a pass whose points are relative to CallerOrigin (world cm); with no data, or nothing in it yet,
// RoadMapOn 0 and one-element buffers.
void SetRoadMapParameters(FRDGBuilder& GraphBuilder, const FRoadMapGpuData* Data, const FVector2D& CallerOrigin, FCSRoadMapParameters& Out);

// A query for the tests, and what it found (CSRoadMap.usf's RoadMapQueryCS).
struct FRoadMapQuery
{
	FVector2D Point = FVector2D::ZeroVector;
	double Reach = 3000.0;
	uint32 Exclude = RoadMapFlag::Elevated | RoadMapFlag::Tunnel;
};

struct FRoadMapAnswer
{
	// The nearest outer edge within reach: how far (negative on a road; 1e9 with none), its point (world), its road's slot and part.
	double Dist = 1e9;
	FVector Foot = FVector::ZeroVector;
	uint32 Road = RoadMapNone;
	uint32 Part = 0;
	// On a road: whose (RoadMapNone: none), the part, the surface's height.
	uint32 OnRoad = RoadMapNone;
	uint32 OnPart = 0;
	double SurfaceZ = 0.0;
	// The nearest junction within reach (RoadMapNone: none), how far, how many roads; the roads either side of the point round it.
	uint32 Junction = RoadMapNone;
	double JunctionDist = 1e9;
	int32 JunctionRoads = 0;
	uint32 CornerRight = RoadMapNone;
	uint32 CornerLeft = RoadMapNone;
};

// A network's road map (above). Game thread, but for what its commands do on the render thread.
class FRoadMapGpu
{
public:
	explicit FRoadMapGpu(const FVector2D& InOrigin);

	// A batch of road tiles written from one build, whose geometry Geometry keeps on the GPU: each tile with its roads as it draws them now
	// (none: it draws nothing). TileCm: the road tiles' size (another than the last's clears everything first). NetworkToWorld: the network's
	// transform (the build's space is CS2's: metres, y up).
	void WriteTiles(TConstArrayView<TPair<FIntPoint, TArray<FRoadMapRoad>>> Tiles, const FPooledGeometry& Geometry, const FTransform& NetworkToWorld, double TileCm);
	// A whole network built at once: everything held goes, and Roads come (their nodes keyed by their entities).
	void WriteAll(TArray<FRoadMapRoad>&& Roads, const FPooledGeometry& Geometry, const FTransform& NetworkToWorld);
	// The tiles' roads gone, a tile removed outside a write; every road tile's (a whole build's roads stay until the next whole build).
	void RemoveTiles(TConstArrayView<FIntPoint> Tiles);
	void DropTiles();
	// Everything gone.
	void Reset();

	// A prefab's id for the records (stable for the map's life), and back.
	uint32 PrefabId(const FString& Prefab);
	FString PrefabName(uint32 Id) const;

	const TSharedRef<FRoadMapGpuData>& GetData() const { return Data; }
	const FVector2D& GetOrigin() const { return Origin; }
	int32 NumRoads() const { return Roads.Num(); }
	int32 NumNodes() const { return Nodes.Num(); }
	// A road's or a node's slot by its key (INDEX_NONE: not in the map).
	int32 SlotOf(uint64 Key) const;
	int32 NodeSlotOf(uint64 Key) const;
	// The tiles that have roads in the map.
	int32 NumTiles() const { return TileRoads.Num(); }
	uint32 NumUpdates() const { return Updates; }

	// Tests (they wait for the GPU): the queries at Queries' points (world cm); what the last update's grid dropped (items past its room,
	// boxes too big).
	TArray<FRoadMapAnswer> QueryForTest(TConstArrayView<FRoadMapQuery> Queries) const;
	FUintVector2 DropsForTest() const;
	// Tests: every road slot's record as the GPU holds it (RoadMapRoadStride float4s a slot, the map's frame).
	TArray<FVector4f> ReadRoadsForTest() const;

private:
	struct FRoadEntry
	{
		int32 Slot = INDEX_NONE;
		uint64 StartNode = 0;
		uint64 EndNode = 0;
		int64 Cells = 0;
		// The tile that drew it last: only that tile's write takes it out.
		FIntPoint Tile = FIntPoint::ZeroValue;
	};
	struct FNodeEntry
	{
		int32 Slot = INDEX_NONE;
		// The roads in the map ending on it.
		TArray<uint64> Roads;
		FVector2D At = FVector2D::ZeroVector;
		double Reach = 0.0;
		int64 Cells = 0;
	};
	// What one update takes up (CSRoadMapGpu.cpp).
	struct FPending;

	const FVector2D Origin;
	const TSharedRef<FRoadMapGpuData> Data;
	TMap<uint64, FRoadEntry> Roads;
	TMap<uint64, FNodeEntry> Nodes;
	TMap<FIntPoint, TArray<uint64>> TileRoads;
	TArray<int32> FreeRoadSlots;
	TArray<int32> FreeNodeSlots;
	int32 RoadHighWater = 0;
	int32 NodeHighWater = 0;
	// The grid's room: every road's and node's loose cells.
	int64 GridCells = 0;
	double TileCm = 0.0;
	bool bCleared = false;
	uint32 Updates = 0;
	TMap<FString, uint32> PrefabIds;
	TArray<FString> PrefabNames;

	void TakeOut(uint64 Key, FPending& Pending);
	void PutIn(const FRoadMapRoad& Road, const FIntPoint& Tile, FPending& Pending);
	void Submit(FPending&& Pending, const FPooledGeometry* Geometry, const FTransform& NetworkToWorld);
};
}
