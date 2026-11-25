// Terraces cut by roads, the largest piece kept (CityEditGpu wave 7 T7, the user's ruling of 2026-11-22; CSCityTerrace.h's rulings have the rule
// and its numbers), and a level's edge squared where a road cuts it at a slant (CityEditGpu wave 8 T8, B4 (3), the user's ruling of 2026-11-23;
// below): how they are worked out. A stage at the head of every GPU outline run (CSCityTerraceTilesGpu.h) works them out over every painted
// page and writes the cut copy of the pages, which the run's vectorizer reads in place of the painted copy; CutTerracesByRoads, its twin on the
// CPU, works them out the same, cell for cell (the CPU path's, CSCity.TerraceTilesGpu 0, and the fallback where a stage does not come back
// whole). The cells it moves are the field's (ACSCityFieldActor, CSCityFieldActor.h), under those squaring moves: TerraceAt, the ground's copy
// of the cells and both vectorizers read the cells as cut; the painted cells stay as painted.
#pragma once

// The stage's passes (CSCityTerraceCut.usf; a thread a cell unless said). A cell's index: its page's slot x 16384 + its row x 128 + its column,
// the slots the painted pages row by row (the layout); a cell's class: its level as painted, then whether it is painted, under a road, cut.
// What a stage does is its desc's Work: the cut (WorkCut, CSCity.TerraceRoadCut: 3 to 9) and road squaring (WorkSquare, CSCity.TerraceRoad-
// Square: 10); the passes of a part it does not do are not run.
//  1. Unpack: each cell's level from the painted copy, the rest cleared.
//  2. Roads: a group a quad: the cells of the layout whose middles its two triangles take (GroundRoadAt's test, its arithmetic), each the least
//     quad's (InterlockedMin); of its box's cells only those of each row within a cell of where its edges cross the row (a long road at a slant
//     fills little of its box), past QuadCells of them FlagQuad. 3. Classify: a painted cell under a road is touched where the surface there
//     (the first triangle that takes the middle) is within TerraceCutRise of its top (the road runs on its top there).
//  3a. Stretches (the cells of one level under roads, 4-connected): StretchBlock, StretchUnion, StretchRoots, StretchFlatten label them as 4 to
//     6 below label the regions (in TCRegion, which the regions' labelling then writes over again); Touch marks a stretch touched anywhere at its
//     root; Cut cuts every cell of a stretch touched nowhere (the road runs off the level's top all along it). A stretch touched anywhere is not
//     cut at all: the road runs onto that level there, as a road climbing onto a terrace or running over its own filled ground does.
//  4. Block: a group a 16 x 16 block, in groupshared memory: its regions (one level, 4-connected) and pieces (also uncut), each cell labelled
//     with the least cell of its own (the least label of its neighbours, then its label's, a round; 260 rounds at the most); the block's roots
//     marked. 5. Union: the cells on a block's right and lower edges joined to those across (union-find by atomic min: a set's root is its least
//     cell whatever the threads' order; UnionTries tries, FindHops hops at the most). 6. Roots, then Flatten: every cell to its set's root.
//  7. Area: a piece's cells, at its root. Best: a region's most area; Tie: the least root of a piece with it (the piece kept); Drop: every other
//     piece of the region, an id each (DropRoom of them), the region's root marked.
//  8. Vote: a dropped piece's cells' sides facing another region or no terrace, counted by the level beyond (VoteLevels levels a piece); Pick:
//     a thread a dropped piece, the level most sides face, a painted one before none, then the lower; no side: kept as it is.
//  9. Move: a dropped piece's cells to its level. Share: each cut cell of a region with a piece dropped goes with the piece nearest along its
//     row and its column (ShareReach cells each way, through the region's cut cells only), the kept one on a tie, else the least root: to a
//     dropped one's level, so that the edge the cut makes lies under the road, not along its edge.
//  10. Road squaring (B4 (3), the rule below), from the cells as cut. SquareFind: a cell's sides (right and top; left and bottom where the cell
//     beyond is off the layout) where two levels meet with no road over either cell and one end only at a road (a road over one of the four
//     cells round that corner): a crossing at that corner, listed (InterlockedAdd; past the room, FlagCross) with its key (the cell's index x 4
//     + the side). SquareCut: a thread a crossing works its cut out (below) or none. SquareMark: a thread a crossing, over its cut's box: each
//     cell of its acute level in its cut marked with the greatest key of the cuts that take it (InterlockedMax), so that where two cuts reach a
//     cell the result is the same whatever order the crossings were listed in; SquareMove: each cell a crossing's key won to its other level.
//  11. Pack: the cut copy's pages, a slot a page of the layout. Print: a group a tile compared: two 32-bit sums over its cells the cut moved
//     (where, and to which level), against the field's table (a fresh slot: none moved); the tiles whose sums differ are the changed. OutScan,
//     OutCells: each tile read back (the run's, and the changed) and its moved cells.
//
// Road squaring (CityEditGpu wave 8 T8, B4 (3); the user's ruling of 2026-11-23: "where a carriageway cuts a terrace at a slant, the terrace's
// edge at the roadside is squared"). Where a level's edge (two levels side by side as cut, outside the roads) meets a road's edge (the edge of
// the cells under the roads that cut) at a slant, the tip of its acute side is cut off square to the road's edge, as squaring cuts a corner
// sharper than a right angle (CSCityTerrace.h): where the tip is SquareWidth (3 m) across, never more than MaxSquareCut (10 m) along the road
// from the point, the tip to the level on the edge's other side. Worked out from the cells, before any outline is traced, so that the CPU's and
// the GPU's vectorizers trace the same cells (as the tiles' cuts across a border are, CSCityTerraceTiles.h): the edge squared is a fitted edge,
// square to the road's edge to a degree or so. How:
//  - The level's edge is fitted from the road out: its cell sides from the crossing as far as they stay within Tolerance (0.7 cells) of one
//    least squares line, RoadSquareSideMost (24) at the most; under RoadSquareSideLeast (8, 4 m) it is not squared (its way is not known). It
//    stops at a junction (a third level), at a contact and where it meets a road again.
//  - The road's edge is fitted from the cells under the roads (no quad's outline: the cells are what the cut and the ground read), through the
//    crossing's corner both ways, as many sides each way (RoadSquareEdgeMost, 16, at the most) as stay within Tolerance of one line, at least
//    RoadSquareEdgeLeast (8) in all; a curved road's edge so comes out its tangent there.
//  - Oblique: the angle on the acute side between the level's edge and the road's edge under RoadSquareDegrees (87 degrees: within SnapDegrees,
//    3, of square counts as square, as the vectorizer snaps a line within 3 degrees of square to a direction; a road at right angles to an
//    edge changes nothing, and the fit of a staircase that is square comes out within a degree or so of it).
//  - Only where the road stands off the acute side's top by TerraceCutRise or more (a wall between the tip and the road, as the cut's rule;
//    the surface half a cell into the road from where the lines meet): where the acute side runs flush with the road there is no corner to
//    see. No terrace (none) has no top: it counts as off.
//  - The cut: square to the road's edge where the tip is SquareWidth across (along the road SquareWidth / tan of the angle from the point),
//    nearer the point where that is past MaxSquareCut along the road or past the fitted runs of either edge; halved (6 times at the most) while
//    a third level off the road lies in the tip; none under MinPiece (a cell) across. The tip's cells (the acute level's) go to the other level,
//    and with them the acute level's cells under the road between the cut's line and the edge's line, down to half the road's depth there and
//    RoadSquareDeepLeast .. RoadSquareDeepMost (2 to 5 m; RoadSquareDeepSlope x tan of the angle between, deeper the nearer square): the edge
//    so goes on square to the road under it, then back to where it ran, out of sight, and no edge runs along the road's own edge. The acute
//    level's cells within RoadSquareMargin (1.25 cells) past the edge's fitted line go too (the staircase's teeth), so that no sliver of them is
//    left.
//  - How square it comes out (City.TerraceRoadSquare, 11-24): the outline is fitted to the cells (Tolerance 0.7 cells), so the edge's line before
//    the cut takes in the cut's first cells, Tolerance / sin of the turn there (4 cells at 10 degrees off square), and the fit of what is left
//    of the cut's staircase decides the angle at the road: a slant of 30, 45 and 60 degrees came out 89.0, 90.0 and 89.3; 80 degrees came out
//    84.7 with the cut 2 m under the road, which is why it goes deeper the nearer square. Within a few degrees of square the cut is all taken in
//    and the edge stays about as it was: squaring it there would need the outlines' fit to know the roads (CSCityTerraceTiles.h), not done.
//  - Every crossing is worked out from the cells as cut alone (not from another's cut); where two cuts take a cell the one with the greater key
//    wins. Derived only: the painted cells stay, and a road moved or deleted takes its squaring with it. CSCity.TerraceRoadSquare 0 leaves the
//    edges as the cells have them.
//  - Every loop has a fixed bound (the walks, the fits, the halvings, a cut's box: RoadSquareBoxMost cells, each side tested first so that no
//    product overflows, more and the crossing is left as it is, on both sides; its corners within RoadSquareBoxReach of the crossing before they
//    become ints, and a NaN where the lines meet drops the crossing); only the room for crossings grows (FlagCross: run again with more, past
//    MostCross the CPU's twin). A stage over more than MostSlots painted pages is not run on the GPU (its cell passes would go past 65,535
//    groups a dispatch, and its buffers, ~42 bytes a cell, past ~260 MB): the CPU works the tiles out, a warning logged.
// The table is written only when a run lands (CommitTerraceCut), with the sums of the tiles whose neighbourhoods the run worked out, so that a
// run let go of before it lands leaves the table as it was.
// A road's change alone (a network's roads changed, no terrace cell written: ACSCityFieldActor::RoadsChanged) starts a run with no tile noted:
// its stage, and the extension for whatever tiles the stage finds changed. Nothing waits for such a run: ACSCityFieldActor::IsReadbackPending does
// not count it, EnsureCpuCopy does not wait for it, and TerraceChains keeps the outlines and the cells as they were until it lands. Why: counted,
// the ground writes the same build's scan had found would wait for it (the network's WriteGroundPending gives way while anything is pending), so
// they slipped past the build that made them (City.GroundDirtyGpu's road move wrote nothing), and every round of a road dragged over painted
// ground would wait for a run besides its own GPU work. It lands by the field's ticker (or the next reader that takes the outlines), and on the
// field's next tick GroundChanged tells whatever stands where the cut changed (the tiles are in the outline log too): the ground there is
// written again then. So after a road's move the ground near it is written once with the cut as it was, and again, a few frames later, where
// the cut changed. One such run at a time (CityEditGpu wave 8 T8): a road's change while one is on its way starts none; that one lands and is
// taken (the cut as the roads were when it started), and the next, started then, takes the roads as they are, every change meanwhile with it:
// a road dragged keeps one run on the GPU, not one a round, each let go of by the next. A stroke or a box meanwhile makes a run of its own,
// which carries the cut, and which the networks wait for as ever. Every
// loop whose length the data decides counts against a cap (FlagWork, FlagQuad), or against the room it has (FlagVote, FlagDrops, FlagCells,
// FlagCross: run again with more room, past MostDrops, MostCells, MostCross the CPU's twin); a stage flagged so is dropped with its run, and
// the CPU works the tiles out.

#include "CoreMinimal.h"
#include "CSCityGround.h"
#include "CSCityTerrace.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"

class FRHICommandListImmediate;
class FRHIGPUBufferReadback;

namespace CSCity
{
class FTerraceFieldGpu;
struct FTerraceTilesGpuPages;

// How far off a terrace's top a road's surface is to cut it (cm): half a step, where the ground shows a wall (CSCityTerrace.h).
inline double TerraceCutRise(double TerraceStep) { return 0.5 * TerraceStep; }

namespace TerraceCut
{
// What a stage works out (FTerraceCutStageDesc::Work, CutTerracesByRoads' Work): the cut (CSCity.TerraceRoadCut), road squaring
// (CSCity.TerraceRoadSquare).
enum EWork : uint32
{
	WorkCut = 1u,
	WorkSquare = 2u,
	WorkAll = 3u,
};
// How far a cut cell looks along its row and its column for the piece it goes with (cells).
inline constexpr int32 ShareReach = 64;
// Road squaring (above; the shader's TC_RS_*): the angle under which a crossing's acute side is squared (degrees), and the numbers of its fits,
// its cut and its caps (cells and cell sides).
inline constexpr double RoadSquareDegrees = 87.0;
inline constexpr uint32 RoadSquareSideMost = 24;
inline constexpr uint32 RoadSquareSideLeast = 8;
inline constexpr uint32 RoadSquareEdgeMost = 16;
inline constexpr uint32 RoadSquareEdgeLeast = 8;
inline constexpr float RoadSquareDeepLeast = 4.0f;
inline constexpr float RoadSquareDeepMost = 10.0f;
inline constexpr float RoadSquareDeepSlope = 20.0f;
inline constexpr int32 RoadSquareDeepSamples = 41;
inline constexpr float RoadSquareMargin = 1.25f;
inline constexpr float RoadSquareNear = 4.0f;
inline constexpr int32 RoadSquareHalvings = 6;
inline constexpr int32 RoadSquareBoxMost = 8192;
inline constexpr float RoadSquareBoxReach = 4096.0f;
inline constexpr float RoadSquareTie = 1e-5f;
inline constexpr float RoadSquareMinPiece = 1.0f;
// The room for crossings a stage has at first and the most it grows to.
inline constexpr uint32 FirstCross = 4096;
inline constexpr uint32 MostCross = 1u << 16;
// The cosine of RoadSquareDegrees as both sides take it (a float: a crossing whose acute side's cosine is more is squared).
inline float RoadSquareCos() { return float(FMath::Cos(FMath::DegreesToRadians(RoadSquareDegrees))); }
// The most painted pages a stage runs on the GPU (above), and a terrace tile's cells a side as the stage takes it (the shader's TCTileSide).
inline constexpr int32 MostSlots = 384;
inline int32 TileSideOf(int32 TileCells) { return FMath::Clamp(TileCells, 16, 4096); }
// The caps (the shader's TC_*): a find's hops, a union's tries, the cells a quad's rows take over the layout (a road 40 m wide and 400 m long in
// one straight quad), a block's rounds.
inline constexpr uint32 FindHops = 4096;
inline constexpr uint32 UnionTries = 256;
inline constexpr uint32 QuadCells = 1u << 16;
inline constexpr uint32 BlockRounds = 260;
// The levels a dropped piece's vote keeps (more: FlagVote).
inline constexpr uint32 VoteLevels = 8;
// The room a stage has at first and the most it grows to: dropped pieces, cells read back.
inline constexpr uint32 FirstDrops = 1024;
inline constexpr uint32 MostDrops = 1u << 16;
inline constexpr uint32 FirstCells = 1u << 16;
inline constexpr uint32 MostCells = 1u << 22;
// The words of the readback before the candidates' (TC_OUT_HEAD).
inline constexpr uint32 OutHead = 7u;
// What a stage ran out of or went past (the shader's TC_F_*).
enum EFlag : uint32
{
	FlagWork = 1u,
	FlagQuad = 2u,
	FlagVote = 4u,
	FlagDrops = 8u,
	FlagCells = 16u,
	FlagCross = 32u,
};
}

// The CPU's twin of the stage (above): Pages every painted page (any order), CellAt their cells as painted; Quads the roads that cut, in their
// order (world cm); TerraceStep the field's; Work what it works out (TerraceCut::EWork). The cells it moves, each one's level now (TerraceNone:
// none).
FTerraceMoved CutTerracesByRoads(TFunctionRef<int16(int32, int32)> CellAt, TConstArrayView<FIntPoint> Pages, TConstArrayView<FGroundSurface> Quads, double TerraceStep, uint32 Work = TerraceCut::WorkAll);

// A field's sums of each terrace tile's cut cells, kept on the GPU between its runs: the slots on the game thread, the buffer (two words a slot)
// on the render thread.
class FTerraceCutTable
{
public:
	class FGpu
	{
	public:
		TRefCountPtr<FRDGPooledBuffer> Buffer;
		uint32 Slots = 0;
	};
	const TSharedRef<FGpu> Gpu = MakeShared<FGpu>();

	// Key's slot, given the first time it is asked for. bOutFresh: no run has committed it since it was given (compared with no cell moved).
	int32 Acquire(const FIntPoint& Key, bool& bOutFresh);
	int32 Find(const FIntPoint& Key) const;
	void Release(const FIntPoint& Key);
	// Every slot let go: the next run compares every tile with no cell moved, and a commit of a run made before it is not taken.
	void Reset();
	// A commit wrote the slot.
	void Committed(int32 Slot);
	void Keys(TArray<FIntPoint>& Out) const;
	int32 Capacity() const { return HighWater; }
	uint32 Generation() const { return Gen; }

private:
	TMap<FIntPoint, int32> Slots;
	TArray<int32> Free;
	TBitArray<> Fresh;
	int32 HighWater = 0;
	uint32 Gen = 1;
};

// A tile a stage compares: its key, its slot, whether that is fresh, and whether its moved cells come back as they are (a tile its run works
// out); a changed tile's always do.
struct FTerraceCutCandidate
{
	FIntPoint Key = FIntPoint::ZeroValue;
	int32 Slot = 0;
	bool bFresh = true;
	bool bRead = false;
};

// What a stage works out from: the painted pages its run reads (their keys, any order: the layout takes them row by row), the roads that cut, the
// step, the terrace tiles' size, the table (its buffer, and the slots it must hold) and the tiles it compares.
struct FTerraceCutStageDesc
{
	TArray<FIntPoint> Pages;
	TArray<FGroundSurface> Quads;
	uint32 Work = TerraceCut::WorkAll;
	double TerraceStep = 75.0;
	int32 TileCells = 72;
	TSharedPtr<FTerraceCutTable::FGpu> Table;
	uint32 TableSlots = 0;
	TArray<FTerraceCutCandidate> Candidates;
};

// What a stage came back with. bOk false: it did not come back whole (flagged past a cap or its most room, or not read back).
struct FTerraceCutResult
{
	bool bOk = false;
	uint32 Flags = 0;
	int32 Runs = 0;
	// The tiles compared whose moved cells are not those the table has, row by row.
	TArray<FIntPoint> Changed;
	// Every tile read back (the run's and the changed), its moved cells (world cells; each one's level now): none, an empty entry.
	TMap<FIntPoint, FTerraceMoved> Cells;
	// Each candidate's sums as the stage made them (on the GPU, two words a candidate): what a commit writes into the table.
	TRefCountPtr<FRDGPooledBuffer> Prints;
	// Tests: what the stage's passes took (render thread, ms from enqueue to back) and the cells of its layout.
	double BackMs = 0.0;
	int32 LayoutCells = 0;
};

// A stage on its way: made on the game thread, then only its run's render-thread side touches it, until the run lands (CSCityTerraceTilesGpu.cpp).
class FTerraceCutStage
{
public:
	explicit FTerraceCutStage(FTerraceCutStageDesc&& InDesc);
	~FTerraceCutStage();

	const FTerraceCutStageDesc& Desc() const { return D; }
	// Render thread: its graph, reading Painted (the painted copy, or its words); OutCut: the cut copy its run's vectorizer reads.
	void Enqueue(FRHICommandListImmediate& RHICmdList, const FTerraceTilesGpuPages& Painted, TSharedPtr<FTerraceFieldGpu>& OutCut);
	// Render thread: whether it is done, its readback looked at (bWait: the GPU idle, waited for a while; one not back then is given up on). One
	// out of room is run again with more (OutCut then its new copy; bNoRerun: left for the next look, inside a scene's render).
	bool Look(FRHICommandListImmediate& RHICmdList, bool bWait, bool bNoRerun, const FTerraceTilesGpuPages& Painted, TSharedPtr<FTerraceFieldGpu>& OutCut);
	bool IsDone() const { return bDone; }
	bool IsOk() const { return bDone && Result.bOk; }
	// Render thread, once done: the tiles it found changed, row by row.
	const TArray<FIntPoint>& Changed() const { return Result.Changed; }
	// Game thread, once its run has landed.
	FTerraceCutResult TakeResult() { return MoveTemp(Result); }

private:
	FTerraceCutStageDesc D;
	// The layout: its first page and size, a page's slot (-1: none) and a slot's page, and the quads within it, relative to its corner.
	FIntPoint First = FIntPoint::ZeroValue;
	FIntPoint Size = FIntPoint::ZeroValue;
	TArray<int32> SlotTable;
	TArray<FIntVector4> SlotPages;
	TArray<FVector4f> QuadWords;
	uint32 NumQuads = 0;
	uint32 CapDrops = TerraceCut::FirstDrops;
	uint32 CapCells = TerraceCut::FirstCells;
	uint32 CapCross = TerraceCut::FirstCross;
	// More painted pages than TerraceCut::MostSlots: not run, never whole (the CPU works the tiles out).
	bool bTooBig = false;
	FRHIGPUBufferReadback* Readback = nullptr;
	uint32 ReadWords = 0;
	TRefCountPtr<FRDGPooledBuffer> Prints;
	double SentAt = 0.0;
	bool bDone = false;
	FTerraceCutResult Result;
};

// What a field's outline run keeps of its stage to land it by (CSCityTerraceTilesGpu.h's FTerraceOutlineRun::Cut): the tiles it compares, those
// the run noted (their neighbourhoods worked out; bAllNoted: every tile's), the table's generation it was made at, and the tiles compared only for
// the slot they had (off every painted page: let go once committed).
struct FTerraceCutRunInfo
{
	TArray<FTerraceCutCandidate> Candidates;
	TSet<FIntPoint> Noted;
	bool bAllNoted = false;
	uint32 Generation = 0;
	TArray<FIntPoint> OffPages;
};

// Game thread: a landed stage's sums of the candidates Commits names (indices among its desc's) written into the table (render thread, nothing
// waits), so that the next stage compares those tiles with what was taken. Not taken where the table was reset since (Generation).
void CommitTerraceCut(FTerraceCutTable& Table, uint32 Generation, const FTerraceCutResult& Result, const TArray<FTerraceCutCandidate>& Candidates, TConstArrayView<int32> Commits);

// Tests: how many stages have been enqueued (and run again) since the module loaded.
int32 TerraceCutStagesForTest();
}
