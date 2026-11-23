// RoadLab's decal items drawn as DBuffer mesh decals, each one or more instances of a unit mesh that a
// material lays along the item's curve from the instance's custom data. A strip (a lane along an
// edge) is a unit strip (DecalStripRows rows, two columns) that M_RoadDecal lays out as
// RoadDecals.AddLane lays a strip's vertices. A junction connector and a crosswalk, which RoadLab
// projects onto the surface, are a unit grid (DecalStripRows rows) that M_RoadDecalFitted lays on the
// surface: its points are among those of RoadLab's projected grid (a crosswalk's span its clipped
// footprint), as few columns as stay on the surface between them, and DecalFitCS's heights, carried
// in the instance, put each on the receiver RoadLab's TryProject picks; a triangle with a corner off
// the surface is not drawn, as RoadLab drops it. The DBuffer pass puts both on whatever receives
// decals there. Scripts/CS2Road/MakeRoadDecalMaterial.py makes the materials; their shader code reads
// the data below by index.
//
// On the GPU (CityEditGpu B3, 2026-11-20). The instances are worked out and written on the GPU
// (CSRoadDecal.usf DecalColumnsCS, DecalWriteCS) into UCSGpuInstancedMeshComponents through
// SetInstanceSourceGPU: no heights come back from the GPU, and there is no CPU instance array or ISM
// any more. The CPU's BuildDecalInstances (15.8 ms on Palmsland's 204,631 instances in the tick the
// heights landed, plus the ISMs' Clear/Add/SetCustomData) is gone; the tests keep it as their reference
// (Tests/CSRoadDecalGpuTests.cpp, Decals.GpuInstances: the GPU's instances equal it within float).
// - Pool. A network's decals are drawn by one pool (FDecalPool), not by components of each tile: every
//   GPU instanced component culls itself each frame (three or four passes), and a component per tile
//   and batch would be thousands on Palmsland. A group is a decal surface, renderer priority and kind;
//   its pages are row buffers of the instanced components' layout (CS_GPU_INSTANCED_ROW_FLOAT4S floats
//   a row) with their custom data (DecalData::Count floats a row, a fitted page's DecalFittedFloats: the
//   widest grid's). A strip page is one component; a fitted page is DecalVariants of them, one per
//   DecalFitColumnChoices, with a row buffer each and the custom data shared: a piece is written into
//   the row buffer of the columns its item draws and hidden ([3].w < 0) in the others, so the CPU sizes
//   everything without knowing what the GPU picks. Rows nobody holds are hidden; a page's counter is its
//   capacity.
// - Tiles. A tile (or a whole build) holds runs of rows, one per group it draws (FDecalTile, the tile's
//   companion data, no component of its own). A write hands its runs back and takes new ones, first fit
//   across the group's pages; a tile that goes hands them back as well (its FDecalTile's destructor).
//   Rows handed back are hidden in the next round (FlushHides when no round comes), before what that
//   round writes.
// - Rounds. A tile's road mesh write gathers its receivers in its own graph, as corners (AddDecalReceiverPasses
//   into FGpuDecalInput::Gathered), and fits nothing; its decals wait (the network actor's DrawDecals queues an
//   FDecalFitReadback) until the network's next tick, or FinishWrites, draws every tile's latest in one
//   round: one graph copies the tiles' receivers together, fits every item in one dispatch, picks the
//   fitted grids' columns and writes every piece (FDecalPool::Flush). A whole build (not in tiles) fits in
//   its road mesh's graph as before, its receivers being the whole network's (corners take 36 bytes a slot,
//   a triangle index 4), and its round takes those heights. The round's items, the placing of its pieces
//   and the run bookkeeping are the CPU's only work: O(items + groups), no per-instance work.
// - Same bits. A round's fit (the corners each tile's graph kept) and a road mesh's own fit (the corners read
//   from the mesh) must land every point alike, to the bit: a point on a receiver's edge that lands in one
//   and not in the other puts its whole grid on six columns instead of one, and the tiles no longer draw what
//   a whole build draws (Tiles.Subgraph, 2026-11-20: 53 pieces of 7,984). CSRoadDecal.usf works the corners
//   and the projection out `precise`, so its kernels cannot round them apart; Decals.GpuInstances holds the
//   two fits to the same bits.
// - Pages. A page is made when a group's pages have no free run long enough: its capacity is the most of
//   the group's capacity so far, half as much again as the run, and MinRows (4,096 rows for strips, 2,048
//   for fitted grids). Making one waits for the render thread (its buffers are pooled on the render
//   thread, and the component's first source allocates its resident set: UCSGpuInstancedMeshComponent's
//   RebuildGpuMesh, about four flushes a component), so it is the one wait left; a drag within the
//   room the pages have makes none (Tiles.DecalsNoWait). Pages are kept while the pool stands (empty ones
//   too: a tile written again finds them); the pool goes with the content, or once markings are off and
//   nothing is drawn, its components without a wait (DestroyDecalComponent; Tiles.DetectTicks).
// - Bounds. A page's components are given the union of its runs' boxes, each the run's items' curves'
//   hulls widened by half the width, the lift and a centimetre (fitted grids also 2 m up and down, as far
//   as TryProject lands a point): a change is a handover of the bounds alone (no flush).
// - Look. The same instances, transforms, custom data and materials as the CPU's assembly, but for float
//   (the CPU worked in double): positions are worked out from each item's start (FDecalPlacement), so the
//   offsets the material reads keep float precision; heights to the millimetre may round the other way at
//   a half millimetre; a fitted grid's columns may differ where a run between points lies within float of
//   DecalFitTolerance. The custom data of a fitted page is DecalFittedFloats a row whatever the columns:
//   the material reads only the first DecalData::FittedCount(Columns).
// - Needs. UCSGpuInstancedMeshComponent reads CS_GPU_INSTANCED_CUSTOM_DATA_FLOATS (2) floats of custom
//   data a row unless a source says how many it has: the patch Saved/CityEditGpu_Wave5/D/Patches/
//   ComputeShaderGenerator_CustomDataFloats.patch adds FCSGpuInstanceSourceGPU::CustomDataFloats (the
//   visible-source-index layout, r.CSGpuInstanced.VisibleSourceIndex 1, the default, honours it; the old
//   copying layout does not). Without it the decals draw wrong and a warning says so once.
// - Order. The GPU instanced component compacts what it draws with atomics, so the decals of one group
//   that overlap blend in an order that may change from frame to frame (an ISM drew them in instance
//   order). Overlapping decals of one surface and priority are rare (crossing connectors of one lane
//   type in a junction).
// - Expected (estimates, not measured yet). Landing tick: 15.8 ms on Palmsland (the CPU assembly and the
//   ISMs' updates, besides the ISMs' GPU-Scene upload on the render thread) to the round's CPU part: its
//   items merged, placed and boxed, O(items), estimated a few ms for a whole Palmsland build and under a
//   millisecond for a drag's few tiles. GPU, L_RoadTierMini drag (11-20: 5.8-6.2 ms of decal fitting, ~0.4
//   ms a tile in each tile's graph): one fit dispatch a round in place of one a tile; the receivers stay a
//   pass a tile (they read the tile's mesh), and a round adds its copies, a columns pass and a write pass a
//   page touched. Every frame: each component's cull (three or four small passes), a few dozen components
//   on a big network. Memory: a strip row 80 + 132 bytes, a fitted row 4 x 80 + 264, pages up to 1.5 times
//   what they hold, and MinRows a group (about 1 MB); against the ISMs' ~40 MB on Palmsland.
//   Measure with ProfileGPU: CSRoadDecalReceivers (a tile's graph), CSRoadDecalRound (CSRoadDecalFit,
//   CSRoadDecalInstances), CSGpuInstanced.Cull.
#pragma once

#include "CSRoadDecals.h"
#include "UObject/WeakObjectPtr.h"

class AActor;
class UCSGpuInstancedMeshComponent;
class UMaterialInterface;
class UObject;
class USceneComponent;
class UStaticMesh;

namespace CSRoad
{
class FDecalFitReadback;

// Rows of the unit meshes: an item of N rows takes ceil(N / DecalStripRows) instances.
constexpr int32 DecalStripRows = 8;
constexpr int32 DecalFitColumns = int32(FGpuDecalInput::FitColumns);
// The columns a fitted grid draws: the fewest of these whose grid stays within DecalFitTolerance (cm)
// of the surface at RoadLab's points between its own (divisors of DecalFitColumns, so its points are
// among RoadLab's); all of them where a point is off the surface, as RoadLab drops cells by them.
constexpr int32 DecalFitColumnChoices[] = { 1, 2, 3, DecalFitColumns };
constexpr double DecalFitTolerance = 0.5;

// The per-instance floats, world space and centimetres from the instance's origin (its box's
// minimum corner) unless noted.
namespace DecalData
{
constexpr int32 A = 0;           // the curve's control points, 3 floats each
constexpr int32 B = 3;
constexpr int32 C = 6;
constexpr int32 D = 9;
constexpr int32 Scale = 12;      // the instance's scale: its box's size (the unit mesh's local space is that box)
constexpr int32 T0 = 15;         // the stretch of the curve this instance draws (a fitted grid's T1 may pass 1)
constexpr int32 T1 = 16;
constexpr int32 Width = 17;
constexpr int32 Lift = 18;       // a strip: along its normal; fitted: straight up off the surface
constexpr int32 Straight = 19;   // 1: a crosswalk's footprint
constexpr int32 UMin = 20;       // UV0 across: DecalProperties.m_TextureArea x
constexpr int32 UMax = 21;
constexpr int32 VMin = 22;       // UV0 along at t = 0
constexpr int32 VCurve = 23;     // 4: the tiled texture distance's cubic, times the area's height
constexpr int32 Length = 27;     // metres, as the fades' distances to the ends
constexpr int32 Weights = 28;    // 2: vertex colour r at t = 0 / 1
constexpr int32 Connected = 30;  // 2: g and b, ends that do not fade
constexpr int32 Smoothing = 32;  // metres
constexpr int32 Count = 33;
// A fitted grid's columns (DecalFitColumnChoices), then per point (row-major, columns + 1 a row) its
// height above the curve point it lies across from, in millimetres plus FitHeightZero (FitHeightOff:
// off the surface), 12 bits; two a float as the integer first + second * 4096.
constexpr int32 Columns = 33;
constexpr int32 Heights = 34;
constexpr int32 FittedCount(int32 GridColumns) { return Heights + ((DecalStripRows + 1) * (GridColumns + 1) + 1) / 2; }
constexpr int32 FitHeightZero = 2048;
constexpr int32 FitHeightOff = 4095;
}

// A fitted page's row buffers, one per DecalFitColumnChoices, and the floats a row of its custom data.
constexpr int32 DecalVariants = int32(UE_ARRAY_COUNT(DecalFitColumnChoices));
constexpr int32 DecalFittedFloats = DecalData::FittedCount(DecalFitColumns);
// The row buffer a fitted grid of Columns is drawn from; INDEX_NONE for none of DecalFitColumnChoices.
int32 DecalVariant(int32 Columns);
// RoadDecals' renderer priority, from the lift it gave: .018 + priority * .0003 m.
int32 DecalPriority(const FGpuDecalItem& Item);
// The network's space (Unity metres, y up) to the actor's (cm, z up).
FVector DecalToUnreal(const float3& V);

// What a pool makes its components with: the network actor's.
struct FDecalPoolHost
{
	// The content actor (the components' outer) and what they hang from; Components keeps them (the content's).
	AActor* Owner = nullptr;
	USceneComponent* Parent = nullptr;
	TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>* Components = nullptr;
	// A decal surface's material, strips' or fitted grids'; null: its decals are not drawn.
	TFunction<UMaterialInterface*(const FString& Surface, bool bFitted)> Material;
	// The unit grid of Columns (DecalFitColumnChoices); 0: the unit strip.
	TFunction<UStaticMesh*(int32 Columns)> UnitMesh;
	FTransform NetworkToWorld = FTransform::Identity;
};

struct FDecalTile;

// One write's decals in a round (a tile's latest, or a whole build's), and where they go.
struct FDecalRoundEntry
{
	TSharedPtr<FDecalFitReadback> Write;
	// The tile's runs (made when null), handed back and taken anew.
	TSharedPtr<FDecalTile>* Tile = nullptr;
	// Out: the instances drawn.
	int32 Instances = 0;
};

// A network's decals on the GPU (see above). Game thread.
class FDecalPool : public TSharedFromThis<FDecalPool>
{
public:
	explicit FDecalPool(const AActor* InOwner);
	~FDecalPool();

	// Whether the pool's components are InOwner's: a pool is no use to another (the content made anew).
	bool IsFor(const AActor* InOwner) const;
	// Draws the entries' decals in one round (after the road mesh graphs that gathered their receivers):
	// hands back what their tiles drew, places their pieces, makes the pages missing (a wait), and has one
	// graph fit every item, write every piece and hide every row handed back. Sets each entry's Instances.
	void Flush(TArrayView<FDecalRoundEntry> Entries, const FDecalPoolHost& Host);
	// Hides the rows handed back since the last round, in a graph of its own.
	void FlushHides();
	// Whether no tile holds any row.
	bool IsEmpty() const;
	// The components drawing, the pages made since the pool was.
	int32 NumComponents() const;
	int32 PagesMade() const { return Made; }
	// Every component destroyed (DestroyDecalComponent: no wait) and taken out of Components; the pool holds nothing after.
	void DestroyComponents(TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>* Components);

	// Tests: every instance drawn (read back: waits for the GPU). Floats: DecalData::Count, a fitted
	// grid's DecalData::FittedCount of its columns.
	struct FDrawn
	{
		const UMaterialInterface* Material = nullptr;
		int32 Priority = 0;
		FVector Origin = FVector::ZeroVector;
		FVector Size = FVector::ZeroVector;
		TArray<float> Data;
	};
	bool ReadForTest(TArray<FDrawn>& Out);

private:
	friend struct FDecalTile;
	struct FGroup;
	struct FPage;
	// A tile's runs handed back: free again, hidden with the next round.
	void Release(FDecalTile& Tile);
	void FreeRows(FPage& Page, uint32 First, uint32 Count);
	// A run of Count rows in Group's pages (a new page when none has one); false when no page can be made.
	bool TakeRows(int32 Group, uint32 Count, const FDecalPoolHost& Host, int32& OutPage, uint32& OutFirst);
	int32 GroupOf(const FString& Surface, int32 Priority, bool bFitted);

	TWeakObjectPtr<const AActor> Owner;
	TArray<TUniquePtr<FGroup>> Groups;
	TMap<FString, int32> GroupKeys;
	TArray<TUniquePtr<FPage>> Pages;
	// Pages whose buffers and components are still to be made (this flush's).
	TArray<int32> NewPages;
	int32 Made = 0;
};

// A pool's component destroyed without waiting for the render thread: unregistered, its GPU mesh handed to the render thread
// (UCSMesh::ReleaseDeferred), then destroyed.
void DestroyDecalComponent(UCSGpuInstancedMeshComponent* Component);

// A tile's decals in its network's pool: its runs of rows, one per group it draws. Going, it hands them
// back (FDecalPool::Release).
struct FDecalTile
{
	~FDecalTile();

	TWeakPtr<FDecalPool> Pool;
	struct FRun
	{
		int32 Page = INDEX_NONE;
		uint32 First = 0;
		uint32 Count = 0;
	};
	TArray<FRun> Runs;
};

// The unit meshes, transient in Outer: DecalStripRows rows of Columns + 1 points (a strip's two).
// Local x along (0..1), y across (0..1); UV0 (across, along); z is y, so their bounds are the unit box.
UStaticMesh* MakeDecalStripMesh(UObject* Outer);
UStaticMesh* MakeDecalGridMesh(UObject* Outer, int32 Columns);
}
