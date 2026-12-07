// The traffic's lanes on the GPU (CityEditGpu C3 P5, 2026-11-30; CityEditGpu_Plan.md 3.3): every road's edge lanes and every node's
// connectors, made on the GPU from a build's geometry kept there (FPooledGeometry; only its EdgeGeometry is read) into a table of slots the
// cars drive on (CSRoadTrafficGpu.h). Shaders: CSRoadLanes.usf. Tests: Tests/CSRoadLanesGpuTests.cpp (PCGPlugins.CSRoadNet.Lanes.Gpu*),
// Tests/CSRoadTrafficLanesTests.cpp (Traffic.LanesGpu, Traffic.LanesRepair).
//
// Rules (what is implemented):
//  - FRoadLanes::Build (CSRoadLanes.cpp) is followed step by step and stays as it is, for the decals and Lanes.Scenarios. What only the decals
//    read (the shared and connected counts, the lanes' widths) is not made here.
//  - A slot is a lane, of a fixed size: its record (FGpuLane, 48 bytes), 2 curves, 129 arc lengths (64 steps a curve and one more) and 16
//    successors, at slot * 2, slot * 129 and slot * 16 (the record says where: CurveFirst, DistanceFirst, NextFirst). Lanes come in groups
//    under stable keys: a road's edge lanes under its key (FTileRoad::Key), in lane order (definition order, a two-way lane's twin after
//    it); a node's connectors under its position's key (FTileRoad::StartNode / EndNode), as many slots as a bound counted from its roads'
//    lanes (FRoadLanes' pairing makes no more); the node's own slot (its connectors' Junction - 1) under the same key. A key that stays keeps
//    its slots. The CPU hands slots out from free lists (a slot let go may be given again in the same update); the buffers grow on the GPU
//    (cleared, the old part copied) and never shrink.
//  - An update (FLanesGpu::Update) writes the roads asked for (Write; their geometry exact in the sub-graph given, and that of every road at
//    their nodes), takes out the roads gone (Remove), and rewrites whole every node at an end of those: its connectors, and the successors of
//    every edge lane ending there. Nothing else can change: a road's lanes come from its own geometry and composition, a node's connectors
//    from its roads' lanes and end compositions, and a lane's successors are all at its end node. So no successor can point at a slot let go
//    or given to another lane: whatever pointed at it is rewritten in the same update (LanesCountCS counts any that does: Dangling, 0 in
//    every test). A successor past the 16 a slot holds is dropped and counted; the first time the stats show one, a warning.
//  - A touched node's roads in the sub-graph are checked against the network's (FTileNetwork::At): a sub-graph that does not hold them all
//    is refused (nothing applied) and the table asks for a whole update (NeedsReplaceAll). A road the table holds at one of the caller's
//    nodes that the network does not have there goes; one the network has there that the table does not is written (that far and no
//    further). A table not yet written whole (new, or Reset) takes nothing but a whole update (bReplaceAll).
//  - Before anything is written, every old slot of a group the update writes or removes is tagged with the update's serial and the group, and
//    keeps its content key (a hash of the curves, the length and whether the lane is driveable, a connector): the traffic's repair
//    (TrafficRepairCS, CSRoadTrafficGpu.h) looks in the group's new slots for the lane with that key.
//  - A roundabout node makes no connectors (FRoadLanes skips it: UnsupportedRoundaboutNodes), nor a node whose key two nodes of the sub-graph
//    share (two saved nodes in one place).
//  - Precision (CSRoadLanes.usf): the CPU's arithmetic throughout (FRoadLanes is compiled /fp:precise): the factor across the road is the
//    CPU's, uploaded; adds and multiplies precise, dot products left to right, square roots and quotients correctly rounded (the GPU's moved
//    to them ulp by ulp). An edge lane's curves and arc lengths are the CPU's bit for bit, so are the turn decisions and a connector's ends and
//    directions. Only FitCurve's acos and tan are Cephes' (the CPU rounds double ones): they move a connector's control point along its exact
//    direction by an ulp of its coordinates at most. That much matters: FitCurve takes a connector's direction from points ~2 km out, so a
//    unit tangent one ulp off turned it by an ulp of those coordinates, 1.95 mm at a control point 16 m on (11-30). Lanes.GpuParity compares
//    within 1 mm and 1e-5 relative, the topology exactly: it is what keeps the cars' lanes and the decals' (FRoadLanes) from drifting apart.
//  - The render thread runs updates and the traffic's steps in the order they were enqueued: a step enqueued after an update drives on the
//    new table. An update waits for nothing; the stats come back without waiting (RequestStats, GetStats).
//
// Numbers (estimates, Palmsland on 11-26: 14,744 edge lanes, 22,888 connectors): ~43 k slots of 748 bytes with the keys and tags, ~32 MB
// (+25% room when it grows), against ~17.5 MB for the packed table of a CPU upload. An edit (~11 roads written): < 10 KB uploaded, well
// under 0.1 ms of GPU; a whole update ~2-3 MB uploaded.
#pragma once

#include "CoreMinimal.h"
#include "CSRoadGpuGeometry.h"
#include "HAL/CriticalSection.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"

class FRDGBuilder;
class FRHIGPUBufferReadback;

namespace CSRoad
{
class FTileNetwork;

// As CSRoadLanes.usf: steps a curve; curves, arc lengths and successors a slot; lanes a road; roads and connectors a node.
inline constexpr uint32 LanesSteps = 64;
inline constexpr uint32 LanesCurves = 2;
inline constexpr uint32 LanesDistances = 129;
inline constexpr uint32 LanesSuccessors = 16;
inline constexpr uint32 LanesRoadLanes = 32;
inline constexpr uint32 LanesNodeRoads = 16;
inline constexpr uint32 LanesNodeConnectors = 1024;
inline constexpr uint32 LanesNone = 0xFFFFFFFFu;
// The most slots a table holds (a dispatch of 65535 groups of 64).
inline constexpr uint32 LanesMaxSlots = 65535u * 64u;
// The words of the stats read back: the counts (16), then the errors (16).
inline constexpr uint32 LanesStatWords = 32;

// A lane record's flags (CSRoadLanes.usf LANE_*); its curves << 8.
namespace LaneFlag
{
inline constexpr uint32 Valid = 1u;          // driveable: finite, longer than 1 cm, neither public-only nor two-way
inline constexpr uint32 Connector = 2u;
inline constexpr uint32 Live = 4u;           // the slot holds a lane
inline constexpr uint32 Join = 8u;           // a connector shorter than 1 cm, where a road is split into segments
}

// A lane as the traffic reads it (CSRoadTraffic.usf FTrafficLane, CSRoadLanes.usf FLaneRecord).
struct FGpuLane
{
	float Length = 0.0f;                     // m
	float SpeedLimit = 0.0f;                 // m/s
	uint32 Flags = 0;                        // LaneFlag, curves << 8
	uint32 Junction = 0;                     // connectors: the junction's index + 1 (a lane table's node slot); 0: none
	uint32 Signal = 0xFFFFu;                 // the approach's group | the junction's groups << 16; group 0xFFFF: none
	uint32 NextFirst = 0;                    // its successors in Next
	uint32 NextCount = 0;
	uint32 CurveFirst = 0;                   // its first curve (three float4 each)
	uint32 DistanceFirst = 0;                // its arc-length table's first entry
	uint32 StartNode = LanesNone;            // a lane table's: node slots where it starts and ends (a connector: its junction twice)
	uint32 EndNode = LanesNone;
	uint32 Source = LanesNone;               // a lane table's connectors: the edge lane they leave
};
static_assert(sizeof(FGpuLane) == 48, "FGpuLane must match CSRoadTraffic.usf and CSRoadLanes.usf");

// A road of an update's sub-graph by its stable keys.
struct FLaneRoadKeys
{
	uint64 Key = 0;                          // FTileRoad::Key
	uint64 StartNode = 0;                    // FTileRoad::StartNode: the node at Edge::m_Start
	uint64 EndNode = 0;                      // FTileRoad::EndNode
};

struct FLaneUpdate
{
	const FGraph* Graph = nullptr;           // the sub-graph Geometry was built from; read during Update only (none: only removals)
	FPooledGeometry Geometry;                // its geometry kept on the GPU (FCSRoadNetworkActor_Subgraph::Shared)
	TArray<FLaneRoadKeys> Keys;              // one a road of Graph, in Graph->Roads order (LaneKeys)
	TArray<int32> Write;                     // Graph->Roads to write: exact there, and so is every road at their nodes
	TArray<uint64> Remove;                   // keys of roads gone from the network (LanesGone)
	bool bReplaceAll = false;                // a whole network: every road of Graph written, every other key the table holds goes
	const FTileNetwork* Network = nullptr;   // the whole network's index: each touched node's roads checked against it (none: trusted)
};

// What the table holds, counted by every update on the GPU, and what it had to drop since it was made.
struct FLanesStats
{
	int32 Lanes = 0;
	int32 Driveable = 0;
	int32 Connectors = 0;
	int32 Joins = 0;                         // connectors shorter than 1 cm
	int32 DeadEnds = 0;                      // driveable edge lanes leading to no driveable lane
	int32 Dangling = 0;                      // successors not a live lane at the same node (0)
	int32 SignalNodes = 0;                   // nodes with an approach that has traffic lights
	int32 EdgeLanes = 0;
	int32 SuccessorOverflow = 0;             // successors past LanesSuccessors, dropped
	int32 ConnectorOverflow = 0;             // connectors past a node's bound, dropped
	int32 LaneOverflow = 0;                  // lanes past LanesRoadLanes
	int32 NonFinite = 0;                     // lanes whose length is not finite
	uint32 Serial = 0;                       // the update they were read after
};

// The table as the GPU holds it (tests).
struct FLanesTableForTest
{
	TArray<FGpuLane> Lanes;                  // NumLanes slots
	TArray<uint32> Next;                     // LanesSuccessors a slot
	TArray<FVector4f> Curves;                // 3 x LanesCurves a slot
	TArray<float> Distances;                 // LanesDistances a slot
	TArray<FUintVector2> Keys;               // a slot's content key
	TArray<uint32> NodeFlags;                // a node slot's approaches with traffic lights
	uint32 NumLanes = 0;
	uint32 NumNodes = 0;
	uint32 Serial = 0;
};

// A table's buffers and counts: render thread only, made and grown by the updates' commands.
class FLanesGpuData
{
public:
	FLanesGpuData();
	~FLanesGpuData();

	TRefCountPtr<FRDGPooledBuffer> Lanes;
	TRefCountPtr<FRDGPooledBuffer> Next;
	TRefCountPtr<FRDGPooledBuffer> Curves;
	TRefCountPtr<FRDGPooledBuffer> Distances;
	TRefCountPtr<FRDGPooledBuffer> Keys;
	TRefCountPtr<FRDGPooledBuffer> Tags;
	TRefCountPtr<FRDGPooledBuffer> OldKeys;
	TRefCountPtr<FRDGPooledBuffer> NodeFlags;
	TRefCountPtr<FRDGPooledBuffer> Counts;
	TRefCountPtr<FRDGPooledBuffer> Errors;
	uint32 LaneCapacity = 0;
	uint32 NodeCapacity = 0;
	// The slots in use (one past the highest): the traffic's lanes and junctions.
	uint32 NumLanes = 0;
	uint32 NumNodes = 0;
	uint32 Serial = 0;
	// The stats on their way back (FLanesGpu::RequestStats), and the last that landed: the game thread reads those under Lock.
	TUniquePtr<FRHIGPUBufferReadback> StatsReadback;
	bool bStatsPending = false;
	uint32 StatsSerial = 0;
	FCriticalSection Lock;
	TArray<uint32> Landed;
	uint32 LandedSerial = 0;
	bool bLanded = false;
};

// What an update's graph hands the pass that follows it in the same graph (the traffic's repair; render thread): the table's buffers, the
// update's groups (a group: its first new slot in GroupSlots, how many, removed) and the counts.
struct FLanesGraph
{
	FRDGBufferRef Lanes = nullptr;
	FRDGBufferRef Next = nullptr;
	FRDGBufferRef Curves = nullptr;
	FRDGBufferRef Distances = nullptr;
	FRDGBufferRef Keys = nullptr;
	FRDGBufferRef Tags = nullptr;
	FRDGBufferRef OldKeys = nullptr;
	FRDGBufferRef Groups = nullptr;
	FRDGBufferRef GroupSlots = nullptr;
	uint32 NumLanes = 0;
	uint32 NumNodes = 0;
	uint32 NumGroups = 0;
	uint32 Serial = 0;
};
using FLanesAfter = TFunction<void(FRDGBuilder&, const FLanesGraph&)>;

// One network's lane table. Game thread; its updates are render commands that wait for nothing.
class FLanesGpu
{
public:
	FLanesGpu();
	~FLanesGpu();
	FLanesGpu(const FLanesGpu&) = delete;
	FLanesGpu& operator=(const FLanesGpu&) = delete;

	// One graph enqueued: the lanes' passes, then After (in the same graph). False: nothing applied, OutError says why.
	bool Update(FLaneUpdate&& Update, FString& OutError, FLanesAfter&& After = FLanesAfter());
	// Everything gone; the next update must be whole. Every group is forgotten, the slots taken again untagged: no car can be carried over a
	// reset (GetResets).
	void Reset();

	const TSharedPtr<FLanesGpuData, ESPMode::ThreadSafe>& GetData() const { return Data; }
	// How many times Reset was called: the traffic carries cars over only on the table it drives on, reset as many times (CSRoadTrafficGpu.h).
	uint32 GetResets() const { return Resets; }
	int32 NumRoads() const { return Roads.Num(); }
	int32 NumNodes() const { return Nodes.Num(); }
	// As FRoadLanes::UnsupportedRoundaboutNodes.
	int32 NumUnsupportedRoundabouts() const { return Unsupported; }
	// Network space (cm), conservative: every road's curve grown by half its width.
	FBox GetBounds() const { return Bounds; }
	// Never written whole, or out of step with the network: only a whole update is taken.
	bool NeedsReplaceAll() const { return !bWritten || bOutOfStep; }
	uint32 GetSerial() const { return Serial; }
	int64 GetBytesHandedOver() const { return BytesHandedOver; }
	void ForEachKey(TFunctionRef<void(uint64)> Visit) const;
	// The stats read back without waiting: asked for (once a frame at most is plenty), they land a frame or two later.
	void RequestStats();
	bool GetStats(FLanesStats& Out) const;
	// A build that waits (Rebuild): the stats of the last update read back now, waiting for the GPU, and landed as GetStats has them.
	FLanesStats LandStatsNow();

	// Tests (blocking): the stats, the table, a road's or a node's slots, the keys held; the smallest capacity a growth takes.
	FLanesStats ReadStatsForTest() const;
	void ReadTableForTest(FLanesTableForTest& Out) const;
	TArray<int32> RoadSlotsForTest(uint64 Key) const;
	TArray<int32> NodeSlotsForTest(uint64 Key, int32& OutNodeSlot) const;
	TArray<uint64> RoadKeysForTest() const;
	TArray<uint64> NodeKeysForTest() const;
	void SetMinCapacityForTest(uint32 InLanes, uint32 InNodes);
	// Tests: marked out of step, as an update it refused leaves it (only a whole update puts it right).
	void MarkOutOfStepForTest() { bOutOfStep = true; }

private:
	struct FRoadEntry
	{
		TArray<int32> Slots;                 // its edge lanes' slots, in lane order
		uint64 StartNode = 0;                // its nodes' keys
		uint64 EndNode = 0;
		FBox Bounds = FBox(ForceInit);       // network cm
	};
	struct FNodeEntry
	{
		int32 Slot = INDEX_NONE;             // Junction - 1 of its connectors
		TArray<int32> Connectors;            // its connector slots, its bound of them
		TArray<uint64> Roads;                // the keys of the roads ending on it
		bool bUnsupported = false;           // a roundabout
	};

	TSharedPtr<FLanesGpuData, ESPMode::ThreadSafe> Data;
	TMap<uint64, FRoadEntry> Roads;
	TMap<uint64, FNodeEntry> Nodes;
	TArray<int32> FreeLanes;
	TArray<int32> FreeNodes;
	int32 LaneHighWater = 0;
	int32 NodeHighWater = 0;
	// The capacities the updates have asked the GPU for.
	uint32 LaneCapacity = 0;
	uint32 NodeCapacity = 0;
	uint32 MinLaneCapacity = 1024;
	uint32 MinNodeCapacity = 256;
	uint32 Serial = 0;
	uint32 Resets = 0;
	int32 Unsupported = 0;
	FBox Bounds = FBox(ForceInit);
	bool bWritten = false;
	bool bOutOfStep = false;
	mutable bool bWarnedOverflow = false;
	int64 BytesHandedOver = 0;
};

// The keys of every road of a sub-graph built from Specs (Graph.Roads[r].SpecIndex indexes Specs, Specs index Network.Roads; empty Specs:
// Graph was built from Network's specs themselves, in their order).
TArray<FLaneRoadKeys> LaneKeys(const FGraph& Graph, TConstArrayView<int32> Specs, const FTileNetwork& Network);
// The roads gone since Lanes was written: those Network's patch replaced that it no longer has, or, not patched, every key Lanes holds that
// Network has not.
TArray<uint64> LanesGone(const FTileNetwork& Network, const FLanesGpu& Lanes);
}
