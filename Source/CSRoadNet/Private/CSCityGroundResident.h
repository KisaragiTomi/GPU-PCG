// The ground's inputs kept on the GPU (CityEditGpu G2, 2026-11-18; CSCityGround.h): the roads' surfaces and their outer edges, the plots (and
// what the city buildings and streets keep), the terraces' outline edges and the paths. Each kind is one set for the whole world and an index
// of it by ground tile, changed and uploaded only where what it is made from changed. A tile's passes take their inputs from there: a pass
// (CSCityGroundResident.usf) packs the tile's slice of each set into the rows the passes read, on the GPU, instead of the CPU gathering what
// reaches each tile it writes and uploading it with the write.
//
// Rules and numbers (what is implemented):
//  - A set is a record an element (a header: the first column and row of tiles it reaches, where its columns' and rows' values are; then
//    its constants, float4s), then the values of its columns and rows of tiles, a uint4 each: the x (y) of its points relative to the middle
//    of each column (row) of tiles it reaches, worked out in double and rounded to float on the CPU exactly as CSCityGround_Inputs rounds
//    them for a tile. The pass only moves those bits, so a tile's rows are bit for bit what the CPU's gathering packed (City.GroundResident).
//    Rows an element packs into, constants it keeps: surfaces 4, 1 (the corners' heights); borders 2, 1 (the ends' heights); plots 2, 1
//    (front, half width, half depth); edges 3, 2 (the ways before and after it; the tops either side); paths 2, 1 (half width).
//  - The index is by ground tile (GroundTileCm squares of the world, a whole number of the 36 m cells; made again when that size changes):
//    each tile's entries are the elements the CPU's gathering took for it, in its order, by its own tests in double: an outline edge whose
//    segment passes through the tile's box and GroundTileMargin round it (CSCityGround_SegmentInBox); a piece of path whose box and half
//    width reach that box; a plot over the tiles GroundLotTiles gives (TilesAround: its middle with its radius and the kit's
//    BuildingClearance + 7 m); a road's surface quad or outer edge whose box reaches the tile's box and GroundTileMargin plus the road's half
//    width, of a road whose control points' box reaches as far (TilesAround). An entry is where its element's record is in the set's buffer
//    (an offset, uint4s; CityEditGpu G3).
//  - What a write takes of the CPU is a tile's slices (first entry, count) and, of the borders, the lowest and highest end over it (for its
//    bounds): kept with the index, so no counts come back from the GPU and the passes' parameters are as before.
//  - The sets are what the ground's GPU fingerprints hash (CSCityGroundFingerprint.h): a tile's slices, by place, constants and the values
//    the pack moves; record offsets are not in it. The CPU keeps no copies of what the sets hold for a hash of its own.
//  - Every kind is kept by owner (the roads since CityEditGpu G3, the rest since wave 6 G6, 2026-11-21; FGroundKeyedSetLive in
//    CSCityGroundResident.cpp): a road by its key (the surfaces, the borders); a terrace tile (the edges); a building tile, and the reserved
//    blocks as one owner after them (the plots); a path actor, by GroundPathKey (its pieces). An owner's elements are a block of their own in
//    the set's buffer (their descriptors first, then each element's record and values); a tile's entries a run of their own in the index:
//    the owners that reach it in the order of their keys, each owner's elements in their order. That is the CPU gathering's order: the roads
//    by key (CSRoadNetworkActor's gathering for tests takes them so), the terrace tiles row by row as TerraceChains lists their chains
//    (GatherGroundTerraces), the building tiles row by row (the network's gathering for tests takes them so since wave 6 G6; the passes and
//    the fingerprint take the nearest plot, so the plots' order is no input), the paths by GroundPathKey (GatherGroundTerraces sorts them so
//    since wave 6 G6: TActorRange's order is a hash set's, and one path more could reorder all). Blocks and runs come from free lists, a power
//    of two long (at least 4). An update takes out the owners gone or changed (their blocks let go, their counts taken off their tiles), puts
//    in the new ones (blocks given, records and values written), makes every tile that took or lost one a new run, and uploads only what
//    changed: the new blocks' words (GroundResidentPatchCS) and the index's work items (below), the buffers grown first (doubling, what they
//    held copied). Each update is a version of the set (a new FGroundInputSet, its slices a copy, its buffers shared); a block or run let go
//    is given again only once no version older than the one that let it go is still held (by a write or a scan on its way), so a write on its
//    way always reads what it was made from. Counted for tests: owners kept, put in and taken out, uint4s uploaded and held, entries written,
//    work items, tiles touched (Stats; and, since MarkForTest, Totals).
//  - What changes an owner (wave 6 G6): a road the network says is new or changed (bChanged: its curve or its shape's hash); a terrace tile the
//    field logs as come out different since the set was made (ACSCityFieldActor::TerraceTilesChangedSince, which also logs each tile across a
//    crossing whose end there changed way), its edges made again from the field's tiles (GroundTerraceTileEdges: the tile's chains in their
//    order, the ways at a crossing from the tile and the eight round it, which hold every end on its border); a building tile whose plots
//    differ from those it was made of (compared as FGroundLot bits), the reserved blocks the same; a path whose pieces differ, looked at only
//    when the paths' revision (PathsChanged, ACSCityPathActor::Changed) or their actors changed. Made anew (every owner put in again): another
//    tile size; another plots' reach (the kit's clearance); the paths of another world; the edges when the field cannot say (a new cache,
//    another step, the log past 64 revisions), or they were made for another field, step or terrace tile size, or with none.
//  - Which ground tiles the network's GPU scan looks at for them (ACSRoadNetworkActor::WriteGroundTiles): the tiles whose runs an update made
//    again (their slices are all a tile's passes read of these inputs, so these are exact); for the edges also those the changed terrace
//    tiles' boxes reach with TerraceTileReach (4 cells, 2 m) round them, for the cells their cuts moved (CityEditGpu B4, wave 4 W: a tile's
//    edges lie within its box but for corners a cell or so past it, the cells its cuts move within it but for its own small cuts near its
//    border, a few cells past it); every tile when the edges were made anew. Before wave 6 G6 every tile also when the plots were made again,
//    which every build that laid any plot out again did (with C1, every round of a road dragged on a network with batch buildings).
//  - The index is written on the GPU (wave 6 G6; CityEditGpu_Plan.md 3.4): the CPU keeps the allocation and the change list, the GPU the
//    entries. Each element's descriptor (its record, the columns and rows of tiles its values cover, a flag) is the CPU's, and with it the
//    tiles the element reaches: the box of them (the box kinds' tests are a box), and for an edge the rows of each column (its segment's test in
//    double; the rows a column passes are one run, the test's bounds only growing with the row, so they are found from either end: about four
//    tests a column, where the gathering tested every tile round the segment's box). Also the CPU's: each tile's count of each owner's
//    elements (kept as owners come and go), its run, and each owner's place in it. GroundResidentIndexCS: a thread group a work item (an
//    owner's share of a tile the update touched), its elements 64 at a time, each thread whether its element reaches the tile (count), the
//    group's sum of those before it (prefix), its record's offset written there in the run (scatter). The CPU no longer lists, sorts or
//    uploads any tile's entries. City.GroundTileIndexGpu reads the index back and checks it, entry for entry, against the CPU's own tests.
//  - Gains (estimated, not measured; L_NCCornerTest's 237 stretches, ~1230 edges over 41 terrace tiles): a terrace stroke changes 3 to 9 terrace
//    tiles' edges (with the tiles across their crossings), so it uploads ~100 to 300 edges' records and values instead of all ~1230 and every
//    tile's index, and makes and tests no other tile's edges (GatherGroundTerraces and every edge's tiles went every stroke). A road dragged
//    beside batch buildings has the scan look at the tiles its plots and roads reach (a few to tens) instead of every painted tile.
//  - Not done: B4's GPU half for the ground (X6): the edges made from the GPU run's chains on the GPU, never coming back (a terrace tile's block
//    written by a pass; PatchTerraceTiles is the way in, as the CPU's edges come now). A GPU maker of edges has to give each edge's rows of a
//    column as the CPU's double test has them, or the index differs from the gathering's in the last bit at a margin. Which tiles an element
//    reaches, and each tile's counts, are still the CPU's: the passes' counts are uniforms and thread counts set on the CPU
//    (CSCityGroundGpuInputs.h, the props' passes too), so counts the GPU found would have to come back before a write could take them (with
//    the scan's list: a round trip each edit); the CPU's share is a box an element, an edge's rows a column, and integer counts.
#pragma once

#include "CoreMinimal.h"
#include "CSCityGround.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"

class ACSCityFieldActor;
class FRDGBuilder;
class UWorld;

namespace CSCity
{
// The kinds kept, as the shader's INPUT_*.
enum class EGroundInput : uint8 { Surfaces, Borders, Lots, TerraceEdges, Paths };
inline constexpr int32 GroundInputKinds = 5;
// The float4s an element of a kind packs into (CSCityGround_Inputs' layout), and the float4 constants its record keeps.
uint32 GroundInputRows(EGroundInput Kind);
uint32 GroundInputConsts(EGroundInput Kind);

// A set's buffers, set on the render thread by its updates and only read there: the records and values (uint4), the index (uint).
class FGroundInputSetGpu
{
public:
	TRefCountPtr<FRDGPooledBuffer> Data;
	TRefCountPtr<FRDGPooledBuffer> Entries;
};

// A tile's entries in the index.
struct FGroundInputSlice
{
	uint32 First = 0;
	uint32 Count = 0;
};

// One version of a kind's set as an update made it (game thread), never changed after (its buffers are written on, but only where no version
// still held reads).
class FGroundInputSet
{
public:
	EGroundInput Kind = EGroundInput::Surfaces;
	double TileCm = 0.0;
	int32 NumElements = 0;
	// Where each tile's entries are in the index (only the GPU has the entries: CityEditGpu wave 6 G6).
	TMap<FIntPoint, FGroundInputSlice> Tiles;
	// Borders only: the lowest and highest ends over each tile (cm).
	TMap<FIntPoint, FVector2D> Heights;
	// Shared by the versions of the set (it is written where they do not read).
	TSharedRef<FGroundInputSetGpu> Gpu = MakeShared<FGroundInputSetGpu>();

	FGroundInputSlice Slice(const FIntPoint& Key) const;
};

// The sets a write takes, one of each kind (null: none), all made for tiles of TileCm.
class FGroundInputsSnapshot
{
public:
	double TileCm = 0.0;
	TSharedPtr<const FGroundInputSet> Sets[GroundInputKinds];

	const FGroundInputSet* Set(EGroundInput Kind) const { return Sets[int32(Kind)].Get(); }
	FGroundInputSlice Slice(EGroundInput Kind, const FIntPoint& Key) const;
	// The borders' ends over a tile, lowest and highest (cm): false with none.
	bool BorderHeights(const FIntPoint& Key, double& OutLow, double& OutHigh) const;
};

// A road as the road sets take it: its key (FGroundCurve::Key), its surface quads and outer edges in the world, the tiles its control points'
// box reaches with Reach round it (as the network's TilesAround has them), and Reach: how far past a tile's box its pieces are looked for
// (GroundTileMargin and its half width). bChanged: new, or its pieces changed since the last update (CityEditGpu G3).
struct FGroundResidentRoad
{
	uint64 Key = 0;
	const TArray<FGroundSurface>* Surfaces = nullptr;
	const TArray<FGroundBorder>* Borders = nullptr;
	FIntRect Tiles;
	double Reach = 0.0;
	bool bChanged = true;
};

// What an update did to a kind's set (CityEditGpu G3, the roads'; wave 6 G6, every kind's): tests. As Totals (since MarkForTest), Kept is how
// many updates changed the set, the rest summed (bWhole: any made it anew; Owners and Rows as the set stands).
struct FGroundRoadUpdateStats
{
	int32 Kept = 0;
	int32 Added = 0;
	int32 Removed = 0;
	// uint4s of descriptors, records and values uploaded; index entries written for the tiles touched (by the GPU since wave 6 G6: the CPU
	// uploads none); uint4s the set's owners hold.
	int64 RowsUploaded = 0;
	int64 EntriesUploaded = 0;
	int64 Rows = 0;
	int32 TilesTouched = 0;
	// CityEditGpu wave 6 G6: the GPU's work items (a tile and an owner each), whether the set was made anew, the owners it holds.
	int32 WorkItems = 0;
	bool bWhole = false;
	int32 Owners = 0;
};

// CityEditGpu G3, wave 6 G6: a kind's set kept by owner (CSCityGroundResident.cpp).
class FGroundKeyedSetLive;

// A ground tile's box and GroundTileMargin round it, as the network works it out (the tile Key, TileCm wide).
FBox2D GroundTileRound(const FIntPoint& Key, double TileCm);
// CityEditGpu B4 (wave 4 W): how far past a terrace tile that came out different its edges and moved cells may lie (cells; at the top of this
// file).
inline constexpr double TerraceTileReach = 4.0;
// Whether a segment passes through a box, as a tile's gathering tests an outline edge (CSCityGround.cpp).
bool GroundSegmentReachesBox(const FVector2D& A, const FVector2D& B, const FBox2D& Box);
// CityEditGpu wave 6 G6: the ground tiles (inclusive) that take a plot: those its middle reaches with its radius and LotReach round it, as the
// network's TilesAround has them.
FIntRect GroundLotTiles(const FGroundLot& Lot, double LotReach, double TileCm);
// CityEditGpu wave 6 G6: an owner's key for a tile of the world (a terrace tile, a building tile): in the order of the tiles row by row.
uint64 GroundTileOwnerKey(const FIntPoint& Tile);

// A count of the changes the paths told of (ACSCityPathActor::Changed), by which the paths' set knows to look at them again.
void PathsChanged();
uint32 PathsRevision();

// A road network's sets: each changed, and uploaded, only where what it is made from changed (at the top of this file).
class FGroundInputsResident
{
public:
	FGroundInputsResident();
	~FGroundInputsResident();
	// Each true when it changed its set; the tiles it changed in (runs made again) added to OutTiles. UpdateTerraceEdges (CityEditGpu B4, wave 4
	// W): with OutTiles, also the ground tiles the cells moved by the terrace tiles that came out different may lie in; bOutEvery, set when the
	// edges were made anew (any tile may have changed).
	bool UpdatePaths(const UWorld* World, double TileCm, TSet<FIntPoint>* OutTiles = nullptr);
	bool UpdateTerraceEdges(const ACSCityFieldActor* Field, double TileCm, TSet<FIntPoint>* OutTiles = nullptr, bool* bOutEvery = nullptr);
	// CityEditGpu wave 6 G6: the plots by building tile as the network lists them (what stands), then the reserved blocks, with how far past a
	// plot's radius its tiles are taken (the kit's clearance and 7 m; GroundLotTiles).
	bool UpdateLots(const TMap<FIntPoint, TArray<FGroundLot>>& ByTile, TConstArrayView<FGroundLot> Reserved, double LotReach, double TileCm, TSet<FIntPoint>* OutTiles = nullptr);
	// CityEditGpu G3: the roads, by road (at the top of this file): those not given taken out, those new or changed put in, the rest kept; every
	// road anew with another tile size. True when the sets changed; the tiles they changed in are added to OutTiles.
	bool UpdateRoads(TConstArrayView<FGroundResidentRoad> Roads, double TileCm, TSet<FIntPoint>& OutTiles);
	// CityEditGpu wave 6 G6: the edges' way in, a terrace tile at a time (B4 ②): each of Tiles taken out and put in again with the edges EdgesOf
	// gives it, in their order (none: it has no outline). UpdateTerraceEdges takes the CPU's outlines in by it; the GPU's (B4's GPU half, X6) are
	// to come in by it too. The set must have been made for the field, its step and its tiles' size as they are (UpdateTerraceEdges).
	bool PatchTerraceTiles(TConstArrayView<FIntPoint> Tiles, TFunctionRef<void(const FIntPoint&, TArray<FGroundTerraceEdge>&)> EdgesOf, TSet<FIntPoint>* OutTiles = nullptr);
	// The sets as they stand: the same while none changes.
	TSharedRef<const FGroundInputsSnapshot> Snapshot();
	void Reset();

	// Tests: the uploads of each kind (EGroundInput) so far; what the last update that changed each kind did (the roads' two as before); what
	// the updates of each kind did since MarkForTest, and the tiles they touched.
	int32 Uploads[GroundInputKinds] = {};
	FGroundRoadUpdateStats RoadStats[2];
	FGroundRoadUpdateStats Stats[GroundInputKinds];
	FGroundRoadUpdateStats Totals[GroundInputKinds];
	TSet<FIntPoint> TotalTouched[GroundInputKinds];
	void MarkForTest();
	// Tests (CityEditGpu wave 6 G6): each tile's entries of a kind's set as it stands: as the CPU's tests have them (OutCpu: the owners that reach
	// it in their keys' order, each one's elements in theirs whose box, or segment, reaches it), and as the GPU wrote them (OutGpu, read back:
	// waits for the GPU). False with no set, or none read back.
	bool IndexForTest(EGroundInput Kind, TMap<FIntPoint, TArray<uint32>>& OutCpu, TMap<FIntPoint, TArray<uint32>>& OutGpu) const;

private:
	TSharedPtr<const FGroundInputSet> Sets[GroundInputKinds];
	TSharedPtr<const FGroundInputsSnapshot> Last;
	TUniquePtr<FGroundKeyedSetLive> Live[GroundInputKinds];
	// What the paths were looked at in: the world, the paths' revision, their keys.
	TWeakObjectPtr<const UWorld> PathWorld;
	uint32 PathRevision = 0;
	TArray<uint64> PathKeys;
	// What the edges were made at: the field (null: none with terraces), how many times it had worked its outlines out, its step, its terrace
	// tiles' size.
	TWeakObjectPtr<const ACSCityFieldActor> EdgeField;
	bool bEdges = false;
	uint32 OutlineRevision = 0;
	double TerraceStep = 0.0;
	int32 EdgeTileCells = 0;
	// How far past a plot's radius its tiles were taken.
	double LotReach = -1.0;

	FGroundKeyedSetLive& LiveOf(EGroundInput Kind);
	// An update's end: its set's tiles made again, a version published (and counted), the tiles it touched added to OutTiles.
	bool Finish(EGroundInput Kind, TSet<FIntPoint>* OutTiles);
	void Made(EGroundInput Kind, const TSharedRef<FGroundInputSet>& Set);
};

// A tile's slice of a set packed into the rows its passes read (CSCityGround_Inputs' layout), by a pass added to GraphBuilder: null when the
// slice is empty. bReadable: it may be copied back (tests).
FRDGBufferRef PackGroundInput(FRDGBuilder& GraphBuilder, const FGroundInputSet& Set, const FIntPoint& Key, bool bReadable = false);

// Tests: the rows a tile's passes would read of each kind, as CSCityGround_Inputs packs them on the CPU or, with the tile's inputs kept on the
// GPU (FGroundTile::Inputs), as the pass packs them there (read back, waiting for the GPU).
struct FGroundPackedInputs
{
	TArray<FVector4f> Rows[GroundInputKinds];
};
FGroundPackedInputs PackGroundInputsForTest(const FGroundTile& Tile);
}
