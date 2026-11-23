// Lane and crosswalk decals on the GPU (Shaders/Private/CSRoad/CSRoadDecal.usf). They sit on the road
// surface, so they come after it: the road mesh's graph gathers each node's receivers
// (AddDecalReceiverPasses); the heights the junction connectors' and crosswalks' grids land on
// (AddDecalFitPasses) and the instances (AddDecalInstancePasses) follow, in that graph (the tests'
// blocking runs) or in one graph for every tile written in a round (the network actor's, FDecalPool::Flush,
// CSRoadDecalInstances.h: CityEditGpu B3). For a round the receivers are kept as corners (36 bytes a slot,
// a triangle index's 4 bytes otherwise; slots are reserved for every triangle of an instance at a node), so
// only tiles do that: a round holds at most MaxTilesPerBatch tiles' (a few MB a tile). A whole build, whose
// receivers are the whole network's, fits in its road mesh's graph as before, and its round takes those
// heights (FDecalFitReadback::Enqueue).
#pragma once

#include "CSRoadDecals.h"

namespace CSRoad
{
// The road mesh as the decal passes read it: its typed streams (world space) in the current graph.
struct FGpuRoadStreams
{
	FRDGBufferRef Positions = nullptr;
	FRDGBufferRef Tangents = nullptr;
	FRDGBufferRef Indices = nullptr;
	// Inverse of the LocalToWorld the road mesh was written with.
	FMatrix44f WorldToLocal = FMatrix44f::Identity;
};

// What the decal passes count (CSRoadDecal.usf StatsRW).
struct FGpuDecalStats
{
	// Runs whose area was too wide to pack their candidates, so they walked the node's receivers.
	uint32 InMemoryRuns = 0;
	// Grids whose candidates did not fit, gathered again per run of vertices.
	uint32 PerRunGrids = 0;
};

struct FGpuDecalReceivers
{
	// Per FGpuDecalInput receiver slot: a road mesh triangle (Slots, its index in the graph's road mesh), or
	// its corners (Corners, three float3, the network's space, m: what a graph without the road mesh fits
	// against, nine times the memory); per segment: how many slots it filled; per chunk of slots: the union of
	// its receivers' boxes.
	FRDGBufferRef Slots = nullptr;
	FRDGBufferRef Corners = nullptr;
	FRDGBufferRef SegmentCounts = nullptr;
	FRDGBufferRef ChunkBoxes = nullptr;
};

// Receivers a road mesh's graph gathered, as corners, for a later graph's fit (FGpuDecalInput::Gathered):
// render thread only, set when that graph runs and read by the round's, which the render thread runs after it.
struct FDecalGathered
{
	TRefCountPtr<FRDGPooledBuffer> Corners;
	TRefCountPtr<FRDGPooledBuffer> SegmentCounts;
	TRefCountPtr<FRDGPooledBuffer> ChunkBoxes;
};

// Render thread, after the road mesh passes of the same graph: the receivers as triangles of that mesh; with
// Decals.Gathered set, as corners, kept there for the round.
FGpuDecalReceivers AddDecalReceiverPasses(FRDGBuilder& GraphBuilder, const FGpuRoadMeshInput& Mesh, const FGpuDecalInput& Decals, const FGpuRoadStreams& Road);

// Render thread, after the receivers: the heights the projected and clipped items' grids land on
// (FGpuDecalInput::NumFitHeights floats, Unity metres; NaN off the surface). OutStats (optional):
// the FGpuDecalStats buffer, as uint32s. Null when Decals.Gathered is set: the round fits them.
FRDGBufferRef AddDecalFitPasses(FRDGBuilder& GraphBuilder, const FGpuRoadMeshInput& Mesh, const FGpuDecalInput& Decals, const FGpuRoadStreams& Road, const FGpuDecalReceivers& Receivers,
	FRDGBufferRef* OutStats = nullptr);

// The same in any graph, over receivers gathered as corners (Decals' slots, segments and nodes: a round's).
FRDGBufferRef AddDecalFitPasses(FRDGBuilder& GraphBuilder, const FGpuDecalInput& Decals, const FGpuDecalReceivers& Receivers, FRDGBufferRef* OutStats = nullptr);

// Game thread, tests: the road mesh, then the decals' receivers and heights (AddDecalFitPasses).
// Mesh must have its refinement. bAsRound: the receivers as corners and the round's fit over them (the way
// the network actor's tiles go), which must land every point where the road mesh's own fit does.
bool RunDecalFitBlocking(const FGpuGeometryInput& Geometry, const FGpuRoadMeshInput& Mesh, const FGpuDecalInput& Decals, TArray<float>& OutHeights, FString& OutError,
	FGpuDecalStats* OutStats = nullptr, bool bAsRound = false);

// A page's buffers as a round writes them (CSRoadDecalInstances.h): a strip page's row buffer, or a
// fitted page's one per DecalFitColumnChoices; its custom data, CustomDataStride floats a row; the rows
// to hide first, and its pieces (item, piece of it), each written at its item's row (FDecalPlacement::Rows)
// plus the piece.
struct FDecalPageTarget
{
	FRDGBufferRef Rows[4] = {};
	int32 NumVariants = 1;
	FRDGBufferRef CustomData = nullptr;
	uint32 CustomDataStride = 0;
	TArray<uint32> Hide;
	TArray<FUintVector2> Pieces;
};

// Where the instance passes put the items: per item where its curve starts in the world (cm, worked
// out in double: the instances' offsets keep float precision however far out the network lies) and its
// first row in its page; the network's space (Unity m) to the world's (cm), unmoved, as the rows of its
// 3x3; its largest scale (widths, lifts) and 100 times its z scale (heights).
struct FDecalPlacement
{
	TArray<FVector4f> Places;
	TArray<uint32> Rows;
	FVector4f ToWorld[3] = { FVector4f(ForceInitToZero), FVector4f(ForceInitToZero), FVector4f(ForceInitToZero) };
	float DecalScale = 1.0f;
	float HeightScale = 100.0f;

	// Places and the transform for Decals' items under NetworkToWorld (the network actor's transform);
	// Rows sized, zero.
	void Make(const FGpuDecalInput& Decals, const FTransform& NetworkToWorld);
};

// Render thread: the columns each fitted grid draws, then each page's hidden rows and its pieces'
// instances (CSRoadDecal.usf DecalColumnsCS, DecalHideCS, DecalWriteCS). Heights: AddDecalFitPasses'
// for Decals (null without fitted items).
void AddDecalInstancePasses(FRDGBuilder& GraphBuilder, const FGpuDecalInput& Decals, FRDGBufferRef Heights, const FDecalPlacement& Placement, TArrayView<const FDecalPageTarget> Pages);

// Tests: an item's instances as the GPU wrote them, read back: per piece its origin and size (world cm)
// and its floats (Floats a piece: CSRoadDecalInstances.h DecalData::Count, a fitted grid's
// DecalData::FittedCount(Columns)); Columns 0 for a strip.
struct FDecalItemInstances
{
	int32 Columns = 0;
	int32 Floats = 0;
	TArray<FVector> Origins;
	TArray<FVector> Sizes;
	TArray<float> Data;
};

// Game thread, tests: the road mesh, its receivers, the heights and every item's instances, the items of
// each material slot, renderer priority and kind on a page of their own (blocking). NetworkToWorld: the
// network actor's transform. OutHeights (optional): the heights the instances were made from.
bool RunDecalInstancesBlocking(const FGpuGeometryInput& Geometry, const FGpuRoadMeshInput& Mesh, const FGpuDecalInput& Decals, const FTransform& NetworkToWorld,
	TArray<FDecalItemInstances>& OutItems, FString& OutError, TArray<float>* OutHeights = nullptr);

// A tile write's decals on their way to the round that draws them: the network actor queues one with
// each road mesh write (DrawDecals) and draws the latest of every tile in one round a tick
// (TickAllDecalFits, FDecalPool::Flush). Named for the heights readback it replaced: since CityEditGpu B3
// nothing comes back from the GPU.
class FDecalFitReadback
{
public:
	// Render thread, in the road mesh's graph: heights that graph fitted itself (a decal input without
	// Gathered: a whole build's), kept for the round, which takes them in place of fitting; null when the
	// receivers were left for the round to fit against (AddDecalFitPasses: a tile's).
	void Enqueue(FRDGBuilder& GraphBuilder, FRDGBufferRef Heights, uint32 NumHeights);
	// Game thread: what the round needs of the decals written: everything but the lane graph.
	void Take(const FGpuDecalInput& Written);

	FGpuDecalInput Decals;
	// Render thread: Enqueue's heights.
	TRefCountPtr<FRDGPooledBuffer> Heights;
};
}
