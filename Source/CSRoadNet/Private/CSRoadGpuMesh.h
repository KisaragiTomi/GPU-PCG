// Road surface meshes on the GPU (Shaders/Private/CSRoad/CSRoadMesh.usf): CompositionParameters
// per road, RoadLab's junction seams and node mesh refinement, every composition mesh deformed
// onto the GPU geometry and written into the typed streams of a UCSMesh resident set.
//
// Refinement decides the node meshes' size on the GPU, so a build is two graphs: the count graph
// (RunRefineCountsBlocking, FRefineCountsReadback) refines and lays the output out
// (FGpuRoadMeshInput::ApplyRefinement), then AddRoadMeshPasses writes it.
//
// Rules (CityEditGpu B8, wave 4 M, 2026-11-20; what is implemented):
//  - Level by level. Every split triangle of a depth is split at once, a thread each (CSRoadRefine.ush, the passes in CSRoadMesh.usf),
//    instead of one thread taking a base triangle all the way down: there the deepest tree set the time, 2.5 ms a pass whatever the
//    size, and every graph that wrote a tile ran it twice, count and emit. A split triangle is a node (its parent, its split mask,
//    which child it is, 12 bytes, and its subtree's three counts, 12 more); its corners are walked down to from its base triangle.
//  - Counted once, written once. The count graph builds the trees, sums them back up (RefineGatherCS) and keeps them on the GPU
//    with the inputs they were made from (FGpuRefinement, in the input's Refinement). ApplyRefinementFrom shares it with the inputs
//    drawn from that count, the road tiles of a round; the first graph that draws from it writes every refined instance's midpoints
//    and leaves (RefineEmitRootCS, RefineEmitCS: no split decision taken again), and every graph, that one too, copies its own
//    instances' from there (DeformVerticesCS reads the midpoints at RefinedVertexOffset, WriteIndicesCS the leaves at
//    RefinedLeafOffsets). So a round's tiles refine in one set of passes instead of each its own, twice.
//  - The same output. The trees are Refine's (RMR_Split, RMR_Child, RMR_SplitMask, the same code); a node's leaves and midpoints sit
//    after its item's offsets, its own midpoints first, then its children's subtrees in child order: where the depth-first walk
//    puts them, bit for bit (test Refine.LevelByLevel against the depth-first refinement, kept for it as bLegacyRefine).
//  - Determinism: atomics only allocate nodes and add integer counts. Where a node is stored never shows in the output, which is
//    laid out by the trees; every leaf and midpoint slot is written exactly once.
//  - Room. The count graph allocates the nodes atomically from room for its base triangles times the last count's split triangles
//    per base triangle (1 before any), a quarter more and 4096, at most 128 MiB of nodes (24 bytes each). A count short of room says
//    so in bit 31 of the totals' w (the rest: how many split triangles it asked for) and counts again with twice the room, or what it
//    asked for and a quarter, up to 1 GiB: FRefineCountsReadback::Poll queues the recount without waiting, RunRefineCountsBlocking
//    waits for it. NumRefineRecounts counts them. The room, the items' counts and offsets and the counted input's uploads stay on the
//    GPU from the count to the first graph that draws; the midpoints and leaves after it, as long as an input drawn from them lives.
//  - CityEditGpu B1 (wave 4 R): FRefineCountsExtra rides the count graph (fingerprint passes on its geometry, their buffers back
//    with the counts). A recount runs the counts alone: the tables and the extra copies have landed with the first round trip.
// Numbers (11-20, L_RoadTierMini, a 30-frame drag of C Crossing, ProfileGPU, before B8): every 4th frame wrote 14-16 road tiles in
// 74-80 ms of a 78-85 ms GPU frame; a tile's graph 5.7 ms, of it RefineCount 2.47 and RefineEmit 2.56 (medians of 58; each tile at
// 2.46-2.59 or at 1.1-1.7), the rest under 0.5 (decal fit 0.40, deform 0.03); the round trip's count over every road of the round
// 2.49 ms, as one tile's: the time follows the deepest tree, not the work. Frames that wrote no tile: 6.8 ms. The level-by-level
// passes were not measured yet (written without a build); what stays in the write frame besides them is a tile's decal fit.
//
// Rules (CityEditGpu B2, wave 5 S, 2026-11-20; what is implemented):
//  - The composition meshes go to the GPU once a network, not once a tile. FCompositionMeshCache (FTileState::Compositions) keeps every
//    composition a tile or a count of the network drew in a pool on the GPU (FGpuCompositionPool): its vertices, its whole triangles' indices,
//    each triangle's atlas code and, for a node composition, its base triangles as Refine takes them (FResidentComposition). A composition
//    goes up the first time it is drawn and never again (FAssets keeps it for good, so its identity is its key, as for the CPU meshes):
//    what an edit uploads is the compositions of the roads it changed that the pool did not hold yet, none on most rounds of a drag.
//  - Flush sends what was appended to the render thread, ahead of any graph queued after it (BuildResident flushes before it returns); the
//    first graph that registers the pool writes it in. A buffer short of room is replaced by one a quarter larger than needed (at least half
//    again what it had), what it held copied in: a range never moves, and a refinement holding the buffer it was counted on still reads it.
//  - A tile selects its subset on the GPU by range: BuildResident lists its instances, their layout and its material slots exactly as
//    BuildSubset does, with each composition's range in the pool in Meshes (by graph composition, as before) instead of a copy of its mesh;
//    the passes read the pool through those ranges. What goes up a tile is its instance table, its ranges, its atlas map, its refined
//    instances and the graph's road of each entity: a few kilobytes at most, none of its meshes.
//  - Material slots: the pool holds an atlas code (one per MeshMaterial::m_MaterialIndex it met) where an input of its own holds its slot,
//    and AtlasSlots takes the codes to the input's slots, numbered as BuildSubset numbers them (its compositions in graph order, each one's
//    materials in order, an atlas at its first appearance); a triangle no material group covers is slot 0, as there (CSRoadMesh.usf RM_Slot,
//    in WriteIndicesCS and the depth-first RMR_WriteLeaf). The refinement's leaves keep the code, so each tile of a round maps the shared
//    leaves to its own slots. Drawn from a count of their own (BuildSubset + ApplyRefinementFrom, B8), the leaves kept the counting input's
//    slot numbers, which differ from a tile's wherever the count took a composition with an atlas the tile does not have, first in graph
//    order; the tests' networks never showed it. ApplyRefinementFrom refuses an input and a count of different pools (or one of none).
//  - The same output: per tile, the instances, offsets, vertices, indices and material ids BuildSubset gives it, bit for bit (test
//    Tiles.ResidentSubsets, against BuildSubset counted on its own, over edits). Whole builds (Build) and the tests' inputs are inputs of
//    their own, as before.
// Numbers (estimated from the code and the 11-20 L_RoadTierMini drag log, not measured): the tick that writes 16 tiles spent 3.0-3.6 ms
// of its 4.0-7.4 ms in the tiles besides their GPU mesh edits, ~0.2 ms a tile, an estimated half to two thirds of it BuildSubset: copying
// the tile's compositions' vertices (40 B each) and indices, and building its node compositions' base triangles (a TMap of edges per
// material group, a few thousand look-ups); the rest is the decal input (B3), the refinement's sizes and the write's bookkeeping.
// BuildResident is a pass over the tile's instances and its compositions' material lists, ~10-20 us. Expected: the write tick 1.3-2.4 ms
// shorter (from 4.5-5.5 to ~3 ms; what stays: the sub-graph's landing, the lanes 0.3-0.4 ms, the decal inputs), the detection tick
// ~0.3-0.6 ms shorter (its count input), and the render thread no longer copies and uploads a tile's compositions (~100-250 KB a tile).
// The pool holds what the CPU cache holds: L_RoadTierMini about 1-2 MB; Palmsland's ~2,100 compositions an estimated 55-70 MB of video
// memory, kept while the network is (nothing drops a composition no road uses; not counted in GpuMeshBudget).
#pragma once

#include "CSRoadCompositionMesh.h"
#include "CSRoadGpuGeometry.h"

namespace CSRoad
{
struct FGpuMeshRange
{
	uint32 VertexOffset = 0;
	uint32 VertexCount = 0;
	uint32 IndexOffset = 0;
	uint32 IndexCount = 0;
	// Node compositions: their base triangles in RefineTriangles.
	uint32 RefineOffset = 0;
	uint32 RefineCount = 0;
};

// One composition mesh drawn with one CompositionParameters entry (road * 3 + edge/start/end).
struct FGpuMeshInstance
{
	uint32 Mesh = 0;
	uint32 Parameters = 0;
	uint32 VertexOffset = 0;
	uint32 IndexOffset = 0;
	// Parameters for node instances, whose deform goes through their junction surface; NoJunction for edges.
	uint32 JunctionSlot = NoJunction;
	// Refined node instances: first of their per-base-triangle items.
	uint32 RefineItemOffset = 0;
	// After ApplyRefinement: the instance's midpoints (after the composition mesh's own vertices) and
	// leaf triangles. Zero counts draw the composition mesh as is. RefinedVertexOffset: its first
	// midpoint in its refinement's midpoints (ApplyRefinementFrom: the counted input's).
	uint32 RefinedVertexOffset = 0;
	uint32 RefinedVertexCount = 0;
	uint32 RefinedTriangleCount = 0;

	static constexpr uint32 NoJunction = 0xFFFFFFFFu;
};

// CSRoadRefine.ush FRefineTriangle: composition-local corners; Flags = material slot | flips of the
// edges ab, bc, ca against their defining direction (bits 29, 30, 31).
struct FGpuRefineTriangle
{
	uint32 A = 0;
	uint32 B = 0;
	uint32 C = 0;
	uint32 Flags = 0;
};

// One mesh instance of a road: Road is its FGraph::Roads index, Kind 0 the edge, 1 the start node,
// 2 the end node. Road * 3 + Kind is its CompositionParameters slot.
struct FGpuInstanceRef
{
	int32 Road = INDEX_NONE;
	int32 Kind = 0;

	int32 Slot() const { return Road * 3 + Kind; }
};

// CityEditGpu B2: a composition in the pool (FCompositionMeshCache::Resident): its vertices, indices, triangles' atlases and (a node
// composition) base triangles there, and its materials' atlases (MeshMaterial::m_MaterialIndex), each at its first appearance, with the
// pool's code for each.
struct FResidentComposition
{
	FGpuMeshRange Range;
	TArray<int32> Atlases;
	TArray<uint32> Codes;
};

// CityEditGpu B2: what Resident appended since the last Flush, and where in the pool it goes: the triangles' atlas codes from FirstIndex / 3
// on, the base triangles' from FirstRefineTriangle on.
struct FCompositionUpload
{
	uint32 FirstVertex = 0;
	uint32 FirstIndex = 0;
	uint32 FirstRefineTriangle = 0;
	TArray<FCompositionVertex> Vertices;
	TArray<uint32> Indices;
	TArray<uint32> TriangleAtlases;
	TArray<FGpuRefineTriangle> RefineTriangles;
};

// CityEditGpu B2: the pool's buffers on the render thread (CSRoadGpuMesh.cpp).
struct FGpuCompositionPool;

// GenerateCompositionMesh is the costly part of a mesh input (Palmsland's ~2,100 compositions take
// ~230 ms) and a composition never changes once FAssets made it, so builds that run often keep them.
// CityEditGpu B2: and keep them on the GPU, once each (Resident).
class FCompositionMeshCache
{
public:
	const FCompositionMesh& Get(FAssets& Assets, const FComposition& Composition);
	// CityEditGpu B2: the composition in the pool, appended the first time it is asked for (its mesh, each triangle's atlas code, a node
	// composition's base triangles as Refine takes them); the upload goes with the next Flush.
	const FResidentComposition& Resident(FAssets& Assets, const FComposition& Composition);
	// Game thread: what Resident appended since the last call on its way to the render thread, ahead of any graph queued after it.
	void Flush();
	const TSharedPtr<FGpuCompositionPool>& GetPool();
	int32 NumResident() const { return ResidentOf.Num(); }
	// Tests: the vertices, indices and base triangles the pool holds, each sent to the GPU once.
	FUintVector3 ResidentSizes() const { return FUintVector3(NumVertices, NumIndices, NumRefineTriangles); }
	// A triangle no material group covers (slot 0 wherever it is drawn).
	static constexpr uint32 NoAtlas = 0x1FFFFFFFu;

private:
	TMap<const FComposition*, TUniquePtr<FCompositionMesh>> Meshes;
	// CityEditGpu B2: the pool's compositions by identity (held where they are: what Resident returns stays put); an atlas's code; the totals
	// appended (where the next one goes); what Flush has yet to send; the render thread's side.
	TMap<const FComposition*, TUniquePtr<FResidentComposition>> ResidentOf;
	TMap<int32, uint32> CodeOfAtlas;
	uint32 NumVertices = 0;
	uint32 NumIndices = 0;
	uint32 NumRefineTriangles = 0;
	TUniquePtr<FCompositionUpload> Pending;
	TSharedPtr<FGpuCompositionPool> Pool;
};

// A refinement kept on the GPU from its count graph to the graphs that draw it (CSRoadGpuMesh.cpp).
struct FGpuRefinement;

// The composition meshes a graph uses (GenerateCompositionMesh, CPU) and the output layout.
struct FGpuRoadMeshInput
{
	TArray<FCompositionVertex> Vertices;
	// Local to the composition mesh's own vertices.
	TArray<uint32> Indices;
	TArray<uint32> TriangleMaterials;
	// Per graph composition index (0 unused).
	TArray<FGpuMeshRange> Meshes;
	// Per road: edge, start node, end node (BuildSubset: the drawn instances, then the context ones).
	TArray<FGpuMeshInstance> Instances;
	// Per CompositionParameters slot (FGpuInstanceRef::Slot): its Instances index, INDEX_NONE when this
	// input does not write it.
	TArray<int32> InstanceOfSlot;
	// Instances [0, NumDrawnInstances) are drawn; the rest are written past the draw counters, as
	// receivers for the decals of the drawn ones.
	uint32 NumDrawnInstances = 0;
	uint32 NumDrawnVertices = 0;
	uint32 NumDrawnIndices = 0;
	// Road index (FGraph::Roads position) of each entity, -1 for nodes.
	TArray<int32> RoadOfEntity;
	// Base triangles of the node compositions, in Refine's order (material groups, then index order).
	TArray<FGpuRefineTriangle> RefineTriangles;
	// Instances whose node mesh is refined (RoadRenderer.Add refines General.Node compositions).
	TArray<uint32> RefineInstances;
	uint32 NumRefineItems = 0;
	bool bRefinementApplied = false;
	uint32 NumMidpoints = 0;
	// Leaves Refine would still split after its 20 passes (the C# throws); drawn as they are.
	uint32 NumUnconverged = 0;
	// The instance with the most of them (Instances index, INDEX_NONE with none) and its count.
	int32 MostUnconvergedInstance = INDEX_NONE;
	uint32 MostUnconverged = 0;
	// Atlas name of each material slot (MeshTriangleMaterials values).
	TArray<FString> MaterialSlots;
	uint32 NumVertices = 0;
	uint32 NumIndices = 0;
	// Conservative bounds of the drawn output before LocalToWorld (UE space, cm).
	FBox Bounds = FBox(ForceInit);
	// CityEditGpu B8. Per Instances entry, after ApplyRefinement: a refined instance's first leaf in its refinement's leaves, as
	// RefinedVertexOffset is its first midpoint there (ApplyRefinementFrom: where the counted input has them).
	TArray<uint32> RefinedLeafOffsets;
	// The refinement the refined instances are drawn from: made with the input, filled by its count graph, shared by
	// ApplyRefinementFrom with the inputs drawn from that count.
	TSharedPtr<FGpuRefinement> Refinement;
	// Tests: the depth-first refinement B8 replaced (one thread a base triangle), counted and written in each graph.
	bool bLegacyRefine = false;
	// Tests: the count graph's first room, in split triangles (0: from the last counts' numbers).
	uint32 RefineRoomForTest = 0;
	// The counts that found too little room and counted again with more.
	uint32 NumRefineRecounts = 0;
	// CityEditGpu B2: the pool the instances are drawn from (BuildResident). Meshes then holds the compositions' ranges there, Vertices,
	// Indices, TriangleMaterials and RefineTriangles stay empty, and AtlasSlots takes the pool's atlas codes to MaterialSlots (CSRoadMesh.usf
	// RM_Slot; empty for an input of its own, whose triangles hold their slots). Null: an input of its own.
	TSharedPtr<FGpuCompositionPool> Pool;
	TArray<uint32> AtlasSlots;
	bool IsResident() const { return Pool.IsValid(); }

	// Every instance of every road, drawn. bRefine = false draws the node meshes unrefined (the deform
	// tests compare those).
	bool Build(const FGraph& Graph, FAssets& Assets, FString& OutError, bool bRefine = true);
	// Some instances: Drawn ones, then Context ones, which are written but not drawn. The parameters,
	// seams and refinement of an instance do not depend on which others are written, so each comes out
	// as it does in a whole build. Cache (optional) keeps the composition meshes between builds.
	bool BuildSubset(const FGraph& Graph, FAssets& Assets, const TArray<FGpuInstanceRef>& Drawn, const TArray<FGpuInstanceRef>& Context, FCompositionMeshCache* Cache,
		FString& OutError, bool bRefine = true);
	// CityEditGpu B2: BuildSubset drawn from Cache's pool on the GPU: the same instances, layout and slots, each composition a range there (the
	// ones not there yet appended and sent, Flush) instead of a copy of its mesh.
	bool BuildResident(const FGraph& Graph, FAssets& Assets, const TArray<FGpuInstanceRef>& Drawn, const TArray<FGpuInstanceRef>& Context, FCompositionMeshCache& Cache,
		FString& OutError, bool bRefine = true);
	bool NeedsRefinementCounts() const { return RefineInstances.Num() > 0 && !bRefinementApplied; }
	// Per refine instance (leaves, midpoints, unconverged, room word) from the count graph: sizes the refined instances and lays
	// every instance out again, and the refinement with them. False when the count ran out of room (bit 31 of w).
	bool ApplyRefinement(const TArray<FUintVector4>& Totals, FString& OutError);
	// The refinement sizes of Counted (an input of the same graph with ApplyRefinement done, holding at
	// least the refined instances of this one), without counting again; drawn from Counted's refinement.
	// CityEditGpu B2: both drawn from the same pool, or both inputs of their own.
	bool ApplyRefinementFrom(const FGpuRoadMeshInput& Counted, FString& OutError);

private:
	bool BuildInstances(const FGraph& Graph, FAssets& Assets, const TArray<FGpuInstanceRef>& Drawn, const TArray<FGpuInstanceRef>& Context, FCompositionMeshCache* Cache,
		FString& OutError, bool bRefine, bool bResident = false);
	// ApplyRefinement's sizes and this input's own layout of the midpoints and leaves.
	bool ApplyTotals(const TArray<FUintVector4>& Totals, FString& OutError);
	bool Layout(FString& OutError);
};

// Destination of AddRoadMeshPasses: a UCSMesh's typed streams, or DebugVertices for the tests.
struct FGpuRoadMeshTarget
{
	FRDGBufferRef Positions = nullptr;
	FRDGBufferRef Tangents = nullptr;
	FRDGBufferRef TexCoords = nullptr;
	FRDGBufferRef Colors = nullptr;
	FRDGBufferRef Indices = nullptr;
	FRDGBufferRef MaterialIds = nullptr;
	uint32 VertexCapacity = 0;
	uint32 IndexCapacity = 0;
	FMatrix44f LocalToWorld = FMatrix44f::Identity;
	// When set, the deform writes Unity-space position, normal and UV (8 floats per vertex) here
	// instead of the streams, and only the refined instances' indices are written (to Indices).
	FRDGBufferRef DebugVertices = nullptr;
};

// Render thread, after AddGeometryPasses in the same graph. Mesh is copied into the graph. A mesh
// with refined instances must have had ApplyRefinement; the first graph that draws from a refinement
// writes it (CityEditGpu B8).
void AddRoadMeshPasses(FRDGBuilder& GraphBuilder, const FGpuGeometryOutput& Geometry, const FGpuRoadMeshInput& Mesh, const FGpuRoadMeshTarget& Target);

// Game thread: the first graph of a refined build (geometry, parameters, seams, refinement counts),
// then Mesh.ApplyRefinement; with OutGeometry it also reads back the roads' edge and node geometry
// (the CPU lane graph and decal setup need it). A no-op when there is nothing to count or read.
// Shared: an empty one keeps this graph's geometry for the build's later graphs; one that holds a
// geometry is used instead of running the passes again.
bool RunRefineCountsBlocking(const FGpuGeometryInput& Geometry, FGpuRoadMeshInput& Mesh, FString& OutError, FGpuGeometryResult* OutGeometry = nullptr, FPooledGeometry* Shared = nullptr);

// What an FRefineCountsReadback takes besides the counts (CityEditGpu B1, the road tiles' detection on the GPU: CSRoadTileFingerprint.h).
// bTables: the edge and node tables come back (FGpuGeometryResult; only the CPU's lanes and decals read them), else Finish leaves its
// OutResult empty. AddPasses: render thread, in the round trip's graph once the geometry and count passes are in, passes of the caller's on
// that geometry; the buffers it returns are copied back with the rest, Words[i] uints of the i-th, and Finish hands them over (OutExtra).
struct FRefineCountsExtra
{
	bool bTables = true;
	TFunction<TArray<FRDGBufferRef>(FRDGBuilder&, const FGpuGeometryOutput&)> AddPasses;
	TArray<uint32> Words;
};

// RunRefineCountsBlocking for a game thread that must not wait on the GPU: made, it takes the inputs and
// queues the same graph and copies (the geometry kept, its tables read back unless Extra leaves them out,
// Extra's buffers); Poll looks, at most once a frame, whether the copies have landed (and counts again,
// queued the same way, when the counts ran out of room); Finish then hands the inputs back as
// RunRefineCountsBlocking leaves them. KeepAlive holds what the inputs point to (the terrain) until the
// graph is recorded.
class FRefineCountsReadback
{
public:
	FRefineCountsReadback(FGpuGeometryInput&& Geometry, FGpuRoadMeshInput&& Mesh, TSharedPtr<const void> KeepAlive, FRefineCountsExtra&& Extra = FRefineCountsExtra());
	~FRefineCountsReadback();

	// Game thread: whether the copies have landed (or failed); never waits.
	bool Poll();
	// Game thread: Poll, waiting for the GPU.
	void Wait();
	// Game thread, once Poll is true: the inputs back, Mesh's refinement applied (when it needed it), the
	// tables (empty without them) and the kept geometry; OutExtra, the copies of Extra's buffers in order. False
	// when the copies failed or the counts did not fit.
	bool Finish(FGpuGeometryInput& OutGeometry, FGpuRoadMeshInput& OutMesh, FGpuGeometryResult& OutResult, FPooledGeometry& OutShared, FString& OutError,
		TArray<TArray<uint32>>* OutExtra = nullptr);

private:
	struct FShared;
	TSharedPtr<FShared, ESPMode::ThreadSafe> Shared;
};

// Game thread, tests: geometry + deform, reading back the Unity-space vertices (8 floats each), and
// optionally the junction seam partner of every side (parameter slot * 2 + side: 0 = none, else
// partner + 1, before the mutuality check) and the index buffer (refined instances only, UE winding).
bool RunDeformBlocking(const FGpuGeometryInput& Geometry, const FGpuRoadMeshInput& Mesh, TArray<float>& OutVertices, TArray<uint32>* OutPartners,
	TArray<uint32>* OutIndices, FString& OutError);

// Game thread: records one graph, runs it, waits for the GPU and copies each returned buffer's first
// Targets[i].Value bytes into Targets[i].Key. Record returns the buffers in Targets order.
bool RunGraphBlocking(TFunctionRef<TArray<FRDGBufferRef>(FRDGBuilder&)> Record, const TArray<TPair<void*, uint32>>& Targets);

// Game thread, tests: geometry, parameters and seam matching only; OutPartners as above.
bool RunJunctionBlocking(const FGpuGeometryInput& Geometry, const FGpuRoadMeshInput& Mesh, TArray<uint32>& OutPartners, FString& OutError);
}
