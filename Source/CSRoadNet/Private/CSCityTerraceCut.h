// Terraces cut by roads, the largest piece kept (CityEditGpu wave 7 T7, the user's ruling of 2026-11-22; CSCityTerrace.h's rulings have the rule
// and its numbers), and a level's edge squared where a road cuts it at a slant (CityEditGpu wave 8 T8, B4 (3), the user's ruling of 2026-11-23;
// below): how they are worked out. A stage at the head of every GPU outline run (CSCityTerraceTilesGpu.h) works them out over every painted
// page and writes the cut copy of the pages, which the run's vectorizer reads in place of the painted copy; CutTerracesByRoads, its twin on the
// CPU, works them out the same, cell for cell (the CPU path's, CSCity.TerraceTilesGpu 0, and the fallback where a stage does not come back
// whole). The cells it moves are the field's (ACSCityFieldActor, CSCityFieldActor.h), under those squaring moves: TerraceAt, the ground's copy
// of the cells and both vectorizers read the cells as cut; the painted cells stay as painted.
//
// CityEditGpu C3 (11-30): the roads that cut are each network's road map (CSRoadMapGpu.h), no longer the quads its ground takes. The rules:
//  - Which roads: every network that writes ground for batch buildings (ACSRoadNetworkActor::TerraceCutMap: bBatchBuildings and bBuildGround),
//    in the order of their paths. Bridges, viaducts and tunnels cut nothing (ROADMAP_ELEVATED | ROADMAP_TUNNEL left out, as the ground leaves
//    them out). A road the map's grid bins nowhere (its box past RoadMapMaxCells cells a way, some 2 km) is found by no query and cuts
//    nothing; the field warns of such roads once (the user's ruling of 11-30).
//  - A cell is under a road where a network's map has its middle on a road (RoadMapIsRoad: the lowest slot whose surface's chord triangles
//    take it), the first network's that has; the cell keeps the surface's height there (TCRoad; the twin's Road), which the classify and
//    squaring's probe read. On the GPU a pass a network (TCMapRoadsCS); a query the CPU's twin cannot follow (a bucket past
//    ROADMAP_QUERY_ITEMS items, a grid that dropped items) flags the stage (FlagMap). The twin rasterizes each road's surface over the layout
//    by the map's own walk (CSRoadMapCpu.h, RoadMapSurfaceCpu), a network, then a slot, then a triangle at a time in that order, each cell
//    taken by the first that takes it: whether a cell is under a road comes out bit for bit as on the GPU, its height within a few ulp.
//  - What a run cuts with (FTerraceCutRoads): the maps' records as their mirrors had them when it started, each mirror caught up with its map,
//    a slot's record shared with the copies before and after it while it stays the same (MakeTerraceCutRoads). A stage tells the serial it
//    read each map at (MapSerials): a bounded stage that read another than it was bounded with (only a run again with more room, which comes
//    later) is not whole (FlagStale); a stage of every page that did leaves what the cut was worked out with unknown.
//  - Bounded stages (below): what changed is the strips that differ between the roads the cut was last worked out with and those now
//    (ChangedRoadsBox: a strip's bit or either of its two curves; the boxes of their control points as they were and are), of those near a
//    painted page; the walls' levels are the roads' now, and the old records' of the slots that changed. A road's change alone waits for the
//    maps' mirrors (a few frames, RoadRunWaitSeconds at the most, then every page: the user's ruling of 11-30, a dragged road's cut lands a
//    few frames later but bounded), and starts no run where no strip near a painted page changed.
//  - A network tells the field (ACSRoadNetworkActor::TellTerraceCut) at every tick's end and every build's end whatever the cut reads of it
//    changed (its map's serial, or whether it cuts): the boxes its map logged (ChangesSince), or everything.
//  - Not done (the user's ruling of 11-30): squaring by the road's exact edge (RoadMapAt's Along) in place of the edge fitted from the cells.
#pragma once

// The stage's passes (CSCityTerraceCut.usf; a thread a cell unless said). A cell's index: its page's slot x 16384 + its row x 128 + its column,
// the slots the painted pages row by row (the layout); a cell's class: its level as painted, then whether it is painted, under a road, cut.
// What a stage does is its desc's Work: the cut (WorkCut, CSCity.TerraceRoadCut: 3 to 9) and road squaring (WorkSquare, CSCity.TerraceRoad-
// Square: 10); the passes of a part it does not do are not run.
//  1. Unpack: each cell's level from the painted copy, the rest cleared.
//  2. MapRoads: a pass a network's road map, a thread a cell (above): each cell the surface's height over its middle of the road that cuts
//     there. 3. Classify: a painted cell under a road is touched where the surface there is within TerraceCutRise of its top (the road runs
//     on its top there).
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
//  - The road's edge is fitted from the cells under the roads (no road's outline: the cells are what the cut and the ground read), through the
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
// loop whose length the data decides counts against a cap (FlagWork), or against the room it has (FlagVote, FlagDrops, FlagCells,
// FlagCross: run again with more room, past MostDrops, MostCells, MostCross the CPU's twin); a stage flagged so is dropped with its run, and
// the CPU works the tiles out.
//
// Bounded stages (CityEditGpu wave 9 T8): the stage of a road's change alone works over the pages round the roads changed, not every painted page,
// where that comes out as the whole pool's would, cell for cell (BoundTerraceCut; the field's run, ACSCityFieldActor::StartOutlineRun); where it
// cannot be shown it works over every page, as before, and a big map so stays on the GPU (past MostSlots pages the CPU's twin works it out).
//  - Every cell's road is worked out in the world (cell middles in world cm, the roads in their maps' frames, not from the layout's corner), so
//    that a cell lies under the same roads whatever pages the layout holds; union-find roots, ties and squaring's keys order cells as the pages
//    row by row and the cells row by row in each, the same in any layout.
//  - Whole regions: a piece's fate needs its region's every piece, and a road changed anywhere along a stretch can make it cut or not (a sunken
//    stretch connected through the road dragged away cuts once alone). A region's cutters change only where a cell under a road changed, or beside
//    one, is a wall (the road the rise or more off its top) as the roads were or are; so the regions of every such level (walls within a cell of
//    the box of the roads changed, under the roads the cut was last worked out with and those now; the box is that of the strips that differ,
//    ChangedRoadsBox) are closed over the pages: from the pages over the box, a page across a border its level crosses (the level
//    on both sides of the border at one place).
//  - The cut was last worked out with roads and a step the field keeps (the run taken last, or the CPU's twin); another step, other
//    networks, the cells on their way back from the GPU or a stroke on: every page.
//  - Every other cell the layout holds must be as it was: a region with a cell the cut moved (its level as cut, before road squaring, not as
//    painted; the stage tells them, TC_OUT_CUTMOVED, the field keeps them by tile) is closed too, its level from that page, until none is left
//    in the layout. Squaring's moves need no such region: they are worked out again.
//  - A region that goes on past the layout cannot tell its largest piece: a piece of one dropped flags the stage (FlagEdge), and the field works
//    the whole pool out instead (the painted copy, which every page is in, says whether a cell off the layout is the region's level).
//  - Margins: a crossing reads and writes within its reach (BoundReach cells; a cut's box past it flags the stage, FlagReach), so a cell's squaring
//    depends on cells within twice that: the tiles compared are those within it of the closed pages and the pages over the box; the vectorizer
//    reads a tile, the ring round it and the ring round that (two tiles past a changed one); and the layout holds a reach twice more past those,
//    where its edge (cells off the layout read as no terrace) would put crossings that are not there. The tiles compared lie that far in.
//  - The layout at most MostSlots pages and BoundMostShare of the pool, or the whole pool. On a level as small as L_NCCornerTest the margins
//    alone hold every page: there the bound never takes. It gives up as soon as it can tell: the layout holds every seed's margins whatever else
//    it takes, so where those alone are past the most it may take it gives up before a cell is read (the measurement of 11-25: on that level the
//    wall levels and the regions' closing, worked out only to give up, were 1.7 ms of every round of a road dragged).

#include "CoreMinimal.h"
#include "CSCityGround.h"
#include "CSCityTerrace.h"
#include "CSRoadMapGpu.h"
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
// CityEditGpu wave 9 T8, bounded stages (above): how far from its crossing's corner a crossing's cut may reach (cells), and the most of the pool's
// pages a bounded layout takes.
inline constexpr int32 BoundReach = 48;
inline constexpr double BoundMostShare = 0.75;
inline int32 TileSideOf(int32 TileCells) { return FMath::Clamp(TileCells, 16, 4096); }
// The caps (the shader's TC_*): a find's hops, a union's tries, a block's rounds.
inline constexpr uint32 FindHops = 4096;
inline constexpr uint32 UnionTries = 256;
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
	FlagVote = 4u,
	FlagDrops = 8u,
	FlagCells = 16u,
	FlagCross = 32u,
	// CityEditGpu wave 9 T8, a bounded stage's (above): a piece dropped of a region that goes on past the layout; a cut past BoundReach.
	FlagEdge = 64u,
	FlagReach = 128u,
	// CityEditGpu C3 (above): a road map's query the CPU's twin cannot follow (the shader's TC_F_MAP); a bounded stage that read a map at
	// another serial than it was bounded with (told on the CPU).
	FlagMap = 256u,
	FlagStale = 512u,
};
// CityEditGpu C3 (above): how long a road's change alone waits for the road maps' mirrors before it works over every page (seconds).
inline constexpr double RoadRunWaitSeconds = 0.25;
}

// CityEditGpu C3 (above): a road's record as its map holds it (CSRoadMapCommon.ush's layout).
struct FTerraceCutRoadRecord
{
	FVector4f Rows[CSRoad::RoadMapRoadStride];
};

// A network that cuts as a run takes its roads (above): who (its path; a test's name), its map's serial (the map's id in the high 32 bits)
// and origin, and by slot the record of each road that cuts (valid, neither elevated nor a tunnel, binned by the map's grid; null: none),
// shared with the copies before and after it while the slot stays the same; how many roads cut, and how many the grid bins nowhere.
struct FTerraceCutRoadsNet
{
	FString Who;
	CSRoad::FRoadMapSerial Serial = 0;
	FVector2D Origin = FVector2D::ZeroVector;
	TArray<TSharedPtr<const FTerraceCutRoadRecord>> Slots;
	int32 NumRoads = 0;
	int32 NumUnbinned = 0;
};

// The roads a run cuts with: every network that cuts, in their order.
struct FTerraceCutRoads
{
	TArray<FTerraceCutRoadsNet> Nets;
	int32 NumRoads() const;
};

// What the field hands a run: a network that cuts and its road map, in the networks' order.
struct FTerraceCutNetIn
{
	FString Who;
	const CSRoad::FRoadMapGpu* Map = nullptr;
};

// Game thread: the roads of Nets as their maps' mirrors have them (each caught up with its map: FRoadMapGpu::IsMirrorAt(GetSerial())), Last's
// records shared where a network's slot holds the same (the map's change log since Last's serial says which slots to look at; everything:
// every slot).
TSharedRef<const FTerraceCutRoads> MakeTerraceCutRoads(TConstArrayView<FTerraceCutNetIn> Nets, const FTerraceCutRoads* Last);

// Tests: a network's roads from records made on the CPU (CSRoad::RoadMapSyntheticRecordForTest), each record's slot its index (empty: none).
void AddTerraceCutRoadsForTest(FTerraceCutRoads& Out, const FString& Who, const FVector2D& Origin, CSRoad::FRoadMapSerial Serial, TConstArrayView<TArray<FVector4f>> Records);

// CityEditGpu C3: what changed between the roads a cut was worked out with (Old) and those now (New), as a bounded stage takes it (above): the
// box (world cm) round the control points of every strip of a slot that is not the same (its bit, or either of its curves), as it was and is,
// of those within a cell of a page of Pages; the slots so changed ((network, slot), OutSlots). False where the networks are not the same ones
// in the same order (another map, or another network): no box tells what changed. Nothing changed near a page: an empty box.
bool ChangedRoadsBox(const FTerraceCutRoads& Old, const FTerraceCutRoads& New, const TSet<FIntPoint>& Pages, FBox2D& OutBox, TArray<FIntPoint>* OutSlots = nullptr);

// What the CPU's twin tells besides the cells it moves (CityEditGpu wave 9 T8): what the stage would have flagged (FlagEdge, FlagReach), and the
// cells the cut moved (their levels as cut, before road squaring, not as painted).
struct FTerraceCutTwinExtra
{
	uint32 Flags = 0;
	TSet<FIntPoint> CutMoved;
};

// The CPU's twin of the stage (above): Pages every painted page (any order), CellAt their cells as painted (CityEditGpu wave 9 T8: any cell, off
// the pages too: a bounded layout's edge reads it); Roads the roads that cut (CityEditGpu C3: the road maps', above); TerraceStep the field's;
// Work what it works out (TerraceCut::EWork); ReachLimit a bounded stage's (0: none). The cells it moves, each one's level now (TerraceNone:
// none).
FTerraceMoved CutTerracesByRoads(TFunctionRef<int16(int32, int32)> CellAt, TConstArrayView<FIntPoint> Pages, const FTerraceCutRoads& Roads, double TerraceStep, uint32 Work = TerraceCut::WorkAll, int32 ReachLimit = 0, FTerraceCutTwinExtra* OutExtra = nullptr);
// Tests (CityEditGpu C3): the twin's roads over Pages' cells (above), each cell under one the surface's height there.
TMap<FIntPoint, float> TerraceCutRoadCellsForTest(TConstArrayView<FIntPoint> Pages, const FTerraceCutRoads& Roads);

// CityEditGpu wave 9 T8: what a bounded stage of a road's change alone is given (above): every painted page; the box of the roads changed (world
// cm: ChangedRoadsBox's, as they were and are); the roads the cut was last worked out with and those now, and the slots that changed between
// them, whose old records' walls count too (the caller keeps them while the bound works); the step, the terrace tiles' size, the reach; how
// many pages it may take at the most, and what share of the pool; whether it gives up early where the pages round the seeds alone are more
// than that (tests turn it off to show it gives up only where it would anyway).
struct FTerraceCutBoundIn
{
	TArray<FIntPoint> Pages;
	FBox2D Changed = FBox2D(ForceInit);
	const FTerraceCutRoads* OldRoads = nullptr;
	const FTerraceCutRoads* NewRoads = nullptr;
	TConstArrayView<FIntPoint> ChangedSlots;
	double TerraceStep = 75.0;
	int32 TileCells = 72;
	int32 Reach = TerraceCut::BoundReach;
	int32 MostPages = TerraceCut::MostSlots;
	double MostShare = TerraceCut::BoundMostShare;
	bool bEarly = true;
};

// What comes out: the layout's pages and the tiles compared (row by row); the levels whose regions were closed, and how many pages that took.
struct FTerraceCutBound
{
	TArray<FIntPoint> Pages;
	TArray<FIntPoint> Tiles;
	TArray<int16> Levels;
	int32 Closed = 0;
};

// The layout of a bounded stage (above), or false (OutWhy, if given, why): the whole pool then. CellAt: a cell's level as painted (the CPU's copy,
// as the pool has it); CutLevelsIn: the levels as painted of a page's cells the cut moved, as last worked out (each once).
bool BoundTerraceCut(TFunctionRef<int16(int32, int32)> CellAt, TFunctionRef<void(const FIntPoint&, TArray<int16>&)> CutLevelsIn, const FTerraceCutBoundIn& In, FTerraceCutBound& Out, FString* OutWhy = nullptr);

// CityEditGpu wave 9 T8 (the measurement of 11-26): whether any page's margins (above) fit the most pages a bounded stage over Pages may take.
// False: no road's change over them can be bounded (BoundTerraceCut gives up early whatever the roads, the seeds holding a page's margins), so a
// field asks nothing more of a road's change, the roads not compared (a level as small as L_NCCornerTest's).
bool TerraceCutBoundFits(TConstArrayView<FIntPoint> Pages, int32 TileCells, int32 Reach = TerraceCut::BoundReach, int32 MostPages = TerraceCut::MostSlots, double MostShare = TerraceCut::BoundMostShare);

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
// CityEditGpu C3: a network that cuts as a stage reads it on the render thread: its map's buffers, the serial the game thread saw it at,
// how many roads it held then (none: no pass).
struct FTerraceCutMap
{
	TSharedPtr<CSRoad::FRoadMapGpuData, ESPMode::ThreadSafe> Data;
	CSRoad::FRoadMapSerial Serial = 0;
	int32 NumRoads = 0;
};

struct FTerraceCutStageDesc
{
	TArray<FIntPoint> Pages;
	// CityEditGpu C3 (above): the road maps that cut, in the networks' order.
	TArray<FTerraceCutMap> Maps;
	uint32 Work = TerraceCut::WorkAll;
	double TerraceStep = 75.0;
	int32 TileCells = 72;
	TSharedPtr<FTerraceCutTable::FGpu> Table;
	uint32 TableSlots = 0;
	TArray<FTerraceCutCandidate> Candidates;
	// CityEditGpu wave 9 T8: a bounded stage's reach (TerraceCut::BoundReach; 0: none, the whole pool's).
	int32 ReachLimit = 0;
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
	// CityEditGpu wave 9 T8: of those, the cells the cut moved (their levels as cut, before road squaring, not as painted), by tile: none, no entry.
	TMap<FIntPoint, TArray<FIntPoint>> CutMoved;
	// Each candidate's sums as the stage made them (on the GPU, two words a candidate): what a commit writes into the table.
	TRefCountPtr<FRDGPooledBuffer> Prints;
	// CityEditGpu C3: the serial each road map was read at (FRoadMapGpuData::Serial as its stage's last run found it), the desc's order.
	TArray<CSRoad::FRoadMapSerial> MapSerials;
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
	// The layout: its first page and size, a page's slot (-1: none) and a slot's page.
	FIntPoint First = FIntPoint::ZeroValue;
	FIntPoint Size = FIntPoint::ZeroValue;
	TArray<int32> SlotTable;
	TArray<FIntVector4> SlotPages;
	// CityEditGpu C3: the roads of the maps read (a pass each map that has any).
	int32 NumMapRoads = 0;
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
	// CityEditGpu wave 9 T8: the step it works the cut out with, and whether it is bounded (above). CityEditGpu C3: the roads (the road maps'
	// records) it was started with (null: not known, a mirror behind its map then; once taken, unknown too where its stage read a map at another
	// serial): once it is taken, what the field's cut is of, from which a bounded stage's next tells what changed (ChangedRoadsBox).
	double Step = 0.0;
	bool bBounded = false;
	TSharedPtr<const FTerraceCutRoads> Roads;
};

// Game thread: a landed stage's sums of the candidates Commits names (indices among its desc's) written into the table (render thread, nothing
// waits), so that the next stage compares those tiles with what was taken. Not taken where the table was reset since (Generation).
void CommitTerraceCut(FTerraceCutTable& Table, uint32 Generation, const FTerraceCutResult& Result, const TArray<FTerraceCutCandidate>& Candidates, TConstArrayView<int32> Commits);

// Tests: how many stages have been enqueued (and run again) since the module loaded.
int32 TerraceCutStagesForTest();
}
