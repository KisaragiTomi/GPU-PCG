// The terraces' outlines worked out a tile at a time on the GPU (CityEditGpu B4, the GPU half, 2026-11-20): CSCityTerraceTiles.h's rules,
// step for step, read from the painted pages on the GPU (CSCityTerraceGpu.h). Wired in on 2026-11-20 (wave 5 X): the field's TerraceChains
// takes the tiles it works out (CSCityFieldActor.h has the rules of when it runs and how it lands). The field's way by default since 11-22
// (CSCity.TerraceTilesGpu 1, wave 6 X6: CSCityFieldActor.cpp's CVar has the measurement and the decision); the CPU's per-tile version
// (FTerraceTileCache::Recompute) stays the reference the tests check this against (City.TerraceTilesGpu*, City.TerraceOutlinesGpu) and the
// field's fallback (CSCity.TerraceTilesGpu 0, a run that does not come back whole, past its work cap, or a reader off the game thread).
#pragma once

// The passes (CSCityTerraceTiles.usf; a thread an item unless said), and the CPU's steps each does (CSCityTerraceTiles.cpp):
//  1. Despeckle: a cell of the area (the tiles within two of those worked out, a slot each): FTileCells' cells, despeckled from the pages.
//     Cells past the area are despeckled from the pages where they are read.
//  2. CutFind: a cell of the tiles' cells and SpikeFar round them: its four sides as sharp points (the turn, 6 steps each way, and the local
//     most, 12 each way) and its corner as a junction (CSCityTerraceTiles_SharpCuts' finding). 3. CutSort: a candidate, its rank by the CPU's
//     order (points by their steps' corners, then junctions row by row). 4. Cut, CutScan, CutEmit: a cut (CutPoint's five widths, CutJunction):
//     whether it cuts and how many cells, where they go (a prefix in the cuts' order), then the same trial again writing them. A cut is a pure
//     function of the despeckled cells, so it is worked out once for every tile that takes it. Wave 6 X6: Cut and CutEmit a group a cut
//     (CutLanes lanes): each lane walks the cut's sides (its own copy of the walk, the cells read alike), the lanes fit the walk's lengths at
//     once, a length a lane, to find where it stopped (the first fit past Tolerance: the steps past it are forgotten, as the CPU never walked
//     them); a point's five trials then a lane each, each in a squaring region of its own (the cuts' room in CutRegionSets sets), lane 0
//     taking them in CutPoint's order; a junction's sides are all walked before any is made a chain (CutJunction stops at the first too
//     short: no cut either way).
//  5. ViewMark: a group a cut and tile: the cuts within SpikeFar of the tile over its window (its cells and Margin + 4 round them), a later
//     cut's cells over an earlier's. The window is the tile's view from here on (FTileCells after Override).
//  6. Steps: a group a tile: its cells' sides where the level falls, numbered in the CPU's order (cells row by row, sides right, left, top,
//     bottom) by a prefix over the group (wave 6 X6 tuning: a cell's four sides from five reads, TT_SideMask, kept a nibble a cell between
//     the count and the numbering, a lane's cells up to 1024: 504-cell tiles' 993 a lane fit). 7. Next: a step: its next where that is the
//     tile's too. 8. Rank: a group a tile: pointer jumping
//     over the links, twice (each loop's least step, then each step's stretch and place); open stretches by their first step, then loops by
//     theirs, as the CPU traces them. 9. Ends: a stretch: its Q, its ends at junctions, contacts or crossings (CSCityTerraceTiles_Cross, its
//     8 + 8 steps). 10. Groups: a tile (wave 6 X6: a group a tile, one thread): the union-find in the CPU's order, so that each group's root
//     (FTerraceChain::Loop) is the CPU's.
//  11. FitSplit: a stretch: the loop's start, the greedy split, the run to a crossing, Refine, the lines. Wave 6 X6: a group a stretch (FitLanes
//     lanes, FitGroups groups a tile each taking its stretches one after another): the split's candidate ends a batch at a time, a lane each
//     (8, 16, 32, then 64), the least that stops the run from every lane's answer; Refine's boundaries one after another in the CPU's order, a
//     boundary's seven places' two fits a lane each and lane 0 taking the best, a boundary looked at again only where a start it reads moved
//     since (it would come out the same); the lines a lane a run. Every fit is the one thread's (TT_FitRange, its points in order), so the
//     decisions are the same floats' as before. 12. MainDir: a group's root: the histogram over its stretches' runs in their order.
//     13. FitFinish: a stretch: snap, merge, the lines at crossings, corners, short edges, the small-piece fix; its points become a chain of
//     the tile's squaring.
//  14. Obstacle, ObstacleClear: other tiles' sides within Margin in the tile's way, less those within GoingOn of its crossings.
//  15. Square: a tile (wave 6 X6: a group a tile, one thread: the tiles' threads went different ways in one wave, which took them one after
//     another, the pass about the sum of its tiles' rounds): FTerraceSquarer::Run as SquareStretches runs it, in the CPU's order (the chains in
//     order, each from its last corner back, then the ends map's points in the order they first come, then Merge, up to 32 sweeps). The
//     header's sketch (a thread a corner, conflicts settled by order) is this pass's order kept whole: a cut changes its neighbours' corners and
//     what lies in later cuts' way, so the corners are settled one after another by one thread, against which a thread a corner would have to
//     be undone and run again. Wave 6 X6: Merge builds the ends map once and keeps it up to date merge by merge (the CPU builds it again after
//     each and takes the first point that merges in its order: the least place, a point's first end in the chains' order; a merge changes no
//     point's ends but its own and its far end's, nor whether another point merges), and takes the sweep's map where no junction was squared
//     since; whether a point is kept is worked out once a map (a word a point), its crossings at whole border points are a bit each.
//     Not done (wave 6 X6): corners in rounds of ones whose cuts cannot meet (the busiest tile's rounds are now its sweeps' ends maps, 26 %,
//     and the cuts' own Clear, Move and sides, 45 %: a round of corners would need each lane's own chains and cells to settle against).
//  16. Moved: a group a tile: squaring's moves, its own cells its cuts moved, its own specks (wave 6 X6 tuning: the count's cells moved kept
//     a bit each, a lane's up to 2048, so that the writing goes over those alone). 17. OutScan, OutWrite: the readback.
//
// What keeps a result from the order of the atomics: the candidates are appended (InterlockedAdd) and then ranked by a key no two share;
// the cuts' cells are laid out by a prefix in the cuts' order; a tile's view takes the cut of the greatest order (InterlockedMax on
// (order + 1) << 16 | level); the sides near a crossing are taken out by InterlockedAnd; every list (steps, stretches, chains, cells moved, the
// readback) is laid out by a prefix in the CPU's order; everything the CPU does one after another (groups, a main direction, squaring, a cut)
// is one thread doing it in that order. No float is summed by an atomic. (City.TerraceTilesGpuDeterminism.) Wave 6 X6: a group pass's lanes
// try candidates at once and take the least (InterlockedMin, or lane 0 over the lanes' answers), each candidate worked out as the one thread
// did it; what follows is decided by lane 0 in the CPU's order.
// Wave 6 X6, a group pass's barriers: every lane meets the same ones. How many is decided by what the lanes read alike (a stretch's points,
// lane 0's walk's length through groupshared, the group's least), never by a lane's own work: a lane past the work cap stops its loops
// (TT_Go) and its answers are wrong, but it meets the barriers the others do (the run is then dropped, FlagWork), so that a cap reached is
// never a group left waiting. Every loop round a barrier has a fixed bound (a stretch's points; TT_SPIKE_SIDE + 1 batches; 8 passes). The
// offline check runs a group's lanes each on a thread of its own with the group's barriers, and says where a group's lanes met different
// numbers of them (none, over the suites below, nor at work caps of 60 to 2000 that stop lanes part way).
//
// Precision: floats, in cells from the tile's corner (a cut's: its home tile's), so a coordinate is under ~120 and its rounding ~1e-5 cells. A
// line's centroid is taken from its run's first point, and a fit with no cross term is the axis exactly, so that a run along an axis lies on it
// exactly as the CPU's doubles have it; a snap to 0 or 90 degrees is the axis exactly. Where the CPU's doubles give a value just off an axis,
// what follows from it is kept (a run straight down is 89.99999999999999 degrees to the CPU: histogram bin 89). The trigonometry is Cephes'
// single precision (the GPU's own only bounds the absolute error). The CPU's "equal up to rounding" tests (1e-6, 1e-9) are 1e-4 and 1e-6
// here, Refine's cost 1e-5 (measured: 1e-4 skips small real gains on arcs, under 1e-6 float noise flips exact ties).
// Ties: cells' staircases make exact ties (a run's farthest point exactly Tolerance off its line, an edge exactly MinEdge or 3 cells long, a
// cut's least and most reach equal, two sides equal, a cell's middle exactly on a cut or between its two sides). A value within TT_TIE (1e-5
// cells) of what it is tested against goes the way exact arithmetic takes it, so that the GPU decides a tie the same every time.
// Tolerance: a point within 0.5 cm (0.01 cell) of the CPU's; measured 0.0013 cm at the most over V's shapes, 0.16 cm over random fields.
// A crossing (CSCityTerraceTiles.h) is worked out by both tiles across it, each in its own frame; wave 5 X: from the corner it crosses at, so
// that both fit the same numbers and their stretches end at the very same point (bit for bit), as the CPU's doubles have it and as the
// ground's GatherGroundTerraces and StitchTerraceChains pair them (in the tile's frame, a window of other than 16 steps left a centroid
// each tile rounded its own way: 6 of 1805 crossings over 60 random fields came out a float's ulp apart, and 32 of 1572 over 495 fields built
// to cut a window short with a junction just past the border; none since, over those, V's shapes at 72 and 144 cells and 2011 such fields:
// the offline check, Saved/CityEditGpu_Wave5/X/OfflineCheck, which also checks this pairing; City.TerraceCrossingsPaired paints seven).
//
// Where this differs from the CPU (the offline check, Saved/CityEditGpu_Wave4/T/OfflineCheck: the shader run as C++ against the CPU's code):
// V's shapes, squared and not, at the origin and ten tiles off, all chain for chain. Random fields (rectangles, discs, wedges, holes over nine
// tiles): 435 of 462 runs. The rest are exact ties the CPU's doubles decide by their last bit, either way (no float can follow it):
//  - a run whose farthest point is exactly Tolerance off its line, the line exactly along an axis (a symmetric bump): about 1 field in 40;
//  - a cell's middle exactly on a cut's side or its two sides (a junction's sides along exact slopes, a cut stopped by a short side): one cell;
//  - a small acute loop squaring cuts again and again (each cut leaves another acute one, up to the 32 sweeps), where two cuts' edges are both
//    exactly SquareWidth long and the longest decides where the loop starts, or the cuts spiral: about 1 field in 15.
// Wave 5 X, the same check at other tiles' sizes: 144 cells (72 m, L_NCCornerTest's ground and the network tests'), V's shapes all, random
// fields 57 of 60 runs (1000, 1005, 1022 squared); 504 cells (252 m, a network's default), V's shapes all, random fields 16 of 20 (1000, 1002,
// 1005, 1006 squared): the same ties, the shader before wave 5 X's change as after it. With the GPU's on, such a tie is decided the GPU's way
// (CityEditGpu_Plan.md 3.4: the GPU's is the field's).
// Wave 6 X6: L_NCCornerTest's two corners the GPU's outlines lacked (tile (-1, 0) at 144 cells, its stretches 0|-2 and 8|6) are the first
// kind: two bumps along an axis (x = -66.3, y = 133.7 cells from the tile's corner) whose farthest point is exactly 0.7 cells (Tolerance)
// off the run's line; the CPU's doubles have it 0.70000000000000306 and 0.70000000000001705 (FVector2D /= n multiplies by 1 / n; the
// vertical direction's cos(pi / 2) is 6e-17), so its run stops there, and the GPU's goes on, as exact arithmetic has it. Following the CPU's
// last bit would take its doubles' rounding: not done. Its tests with 1e-9 cells of room (Saved/CityEditGpu_Wave6/X6/Patches/
// CPU_TieRoom.patch: the split, the crossing rule, the merge of lines, MinEdge, the crossings' and the cuts' fits) make the level's dump the
// same tile for tile, open and after a stroke; the random fields' failures stay (squaring ties, the third kind, and random 1010's one
// point 1.16 cm off at 72 cells, as since wave 5).
// Wave 6 X6, the offline check (Saved/CityEditGpu_Wave6/X6/OfflineCheck, a group's lanes on threads of their own): wave 5's results, run
// for run, over V's shapes and random fields at 72 cells (102 runs, 3 failed: 1000 squared, 1010 both), 144 (102, 2: 1000 and 1005
// squared) and 504 (70, 2: 1000 and 1002 squared); the large fields (TT_BIG) that come back whole the CPU's chain for chain, every one at
// 72 and 144 cells (checkerboards down to 2-cell blocks at 72, 3 at 144) and at 504 the disc, ring, turned square, sawtooth, star and
// 32- and 16-cell checkerboards; the fill as before (past the cap); L_NCCornerTest's dump, 79 tiles, tile (-1, 0) alone differing, open
// and after a stroke. No group's lanes met different numbers of barriers in any of them.
//
// Room (FTerraceTilesGpuRoom; a run that runs out says what it needed and is run again with it, at most 4 times; wave 5 X: and while its
// buffers then stay within 4 x BytesPerRun, never past the work cap, WorkCapOf): a tile's steps (stretches,
// Q 4 x, a chain pool 8 x + 1024 points, chains + 64, a hash 4 x chains), the cuts and their cells, the readback. A tile's window is
// (S + 2 x (Margin + 4))^2 cells (156^2 at 72 cells and MaxSquareCut 20). Memory at the default room: ~1.6 MB a tile worked out (25 tiles:
// ~40 MB, transient) plus 20 KB a slot of the area. The readback is the run's room: 64 KB a tile at the default. Wave 5 X: a batch takes
// tiles, row by row, while its buffers stay within BytesPerRun (TerraceTilesGpu::PlanBytes; 256 MB, one tile at least): at 72 cells that is
// the 64 of TilesPerRun as before; at 504 cells a tile takes ~11 MB and an area slot ~1 MB, so a stroke's 3 x 3 tiles (49 slots) take ~150 MB
// in one batch, and a row of tiles goes about 14 to a batch. Wave 6 X6: a cut's squaring room (8 chains, 64 points, 64 hash slots, 16 ends:
// ~2.9 KB a slot; 2 x Cuts slots, points' and junctions') has 4 x Cuts more slots for a point's trials 1 .. 4, run at once: 6 x Cuts in all
// (CutRegionSets), 4.5 MB at the default 256 cuts, 289 MB at the most a run grows to (16384; 96 MB before).
// GPU time. Measured on 11-20 (L_NCCornerTest, RTX 5070, Saved/CityEditGpu_Wave5/Measure/strokes_on; the estimate before it, ~0.3 to 0.6 ms,
// was wrong): a stroke's run 41.2-41.4 ms at the centre (1 tile noted, 9 worked out), 44.6-46.5 ms at a corner (4, 16): FitSplit 26.5-28.9,
// Square 5.8-8.3, Cut 4.3-4.8, CutEmit 1.1-1.5, CutFind 1.4, Steps 0.75, Ends 0.37, Moved 0.34, the rest under 0.2 each. A round of one
// thread's loop takes ~0.24-0.3 us (FitSplit: 91,356 rounds in 26.5 ms), and a wave whose threads go different ways takes about the sum of
// their rounds (Square's 9 tiles in one wave: 24,543 rounds in 5.85 ms). Wave 6 X6, estimated from the offline check's rounds at those costs
// (not measured): at the centre FitSplit 7,096 rounds on its longest group's critical path (at each barrier its longest lane; 166 barriers)
// ~2.2 ms; Square 6,849 in a wave of its own (11,669 before, in a shared one) ~1.6-3.4 ms; Cut 1,219 (6,092) ~0.4-0.9 ms; CutEmit 1,065
// (4,887) ~0.3 ms; Groups ~0.1 ms; the passes not changed ~3.4 ms: ~8 to 10 ms a stroke; a corner's the same (FitSplit 7,096, Square 6,364,
// Cut 1,219, CutEmit 988). Measured on 11-21 (the same 12 strokes, Saved/CityEditGpu_Wave6/X6/Tune/strokes_on): a stroke's run 8.2-8.9 ms
// at the centre and the corner alike: FitSplit 1.7-1.9, Square 1.9-2.0, CutFind 1.3-1.4, Cut 0.8-0.9, Steps 0.75-0.9, CutEmit 0.5-0.6,
// Ends 0.37, Moved 0.34. The tuning after it (strokes_on_t1, strokes_on_t2): the run 8.0-8.4 ms, Steps 0.28-0.30 and Moved 0.26 (above,
// 6 and 16); CutFind's sharp points from one walk a cell, kept in the thread's arrays (TT_MostTurn over 2 x 18 steps), came out slower
// (1.45-2.15 ms) and was taken back. Left: FitSplit, Square and CutFind, 1.3-2 ms each; under ~4-5 ms for the whole run the outlines would
// come back with the stroke's cells (frame +2) and leave the GPU no frame behind (CSCityFieldActor.cpp's CSCity.TerraceTilesGpu; 11-22:
// 7.9-8.7 ms). Async compute would not bring them sooner: each pass reads the last, so the run could only go beside the next frame's scene,
// which hides GPU time the frames do not miss (the longest is the CPU path's or less) and makes the run itself no shorter.
// Wave 5 X: a field of many small pieces makes a thread go round hundreds of millions of times (WorkCapOf), which hung the GPU; every loop
// whose length the data decides counts against the work cap, and the CPU takes such a field.
//
// Wiring (wave 5 X): the input is the painted pages (FTerraceResident::PaintedCopy: the pool's entries without the squared pages over them,
// a stroke's slots over its pages' while one is on, held as Update's copies are); the output lands per tile as FTerraceTile and goes into
// the field's FTerraceTileCache by Land, as Recompute's would. A run lands without anything waiting for it (the writes' ticker,
// CSCityGpuWrite.h, or FTerraceTilesGpuRun::Poll, whichever finds it back first); FTerraceTilesGpuRun::Wait lands it now for a reader that
// cannot wait (the GPU idle first). Wave 6 X6 (11-21, on since 11-22): the render thread looks for it in every scene's render too, after its
// visibility (CSCityTerraceTilesGpu.cpp's FCSCityTerraceTilesGpu_LookExtension: a look that never waits and leaves a run that ran out of room
// to the next look, as a scene's graph is being set up there), which is where the render thread waits for the GPU after a run put it a
// frame behind; so a run is found back before the network's next tick, not after it (the network then builds 18-21 ms after a stroke's
// end, not 27-29). Not done: the moved cells written into the squared pages on the GPU instead of coming back (they come back with the
// outlines, which the CPU needs anyway, and the squared pages are written from them as before: CSCityTerraceGpu.h).

// CityEditGpu wave 7 T7: a run may have a cut stage at its head (CSCityTerraceCut.h: terraces cut by roads, the largest piece kept). It reads the
// painted pages and writes the cut copy, which the run's batches read in place of them; once its readback is back (render thread), the tiles it
// found changed that the run does not work the neighbourhoods of (Noted) are worked out too, with the ring round them, in batches of their own
// added to the run (the extension), so that a run lands with every tile the cut changed; it lands once the stage and every batch are back, not
// whole if the stage is not. With no tile to work out but a stage, the stage alone runs, and the extension then.

#include "CoreMinimal.h"
#include "CSCityTerraceTiles.h"

namespace CSCity
{
class FTerraceFieldGpu;
// CityEditGpu wave 7 T7 (CSCityTerraceCut.h; only pointers to them here, so that the offline check's C++ build of this header takes nothing more).
class FTerraceCutStage;
struct FTerraceCutResult;
struct FTerraceCutRunInfo;

// The painted pages a run reads (not the copy the ground reads: there a page squaring moved cells on has a slot of its own). A copy on the
// GPU (Gpu: a table over the painted entries and the pool, render thread), or words uploaded with the run (TerraceTilesGpuPagesOf).
struct FTerraceTilesGpuPages
{
	TSharedPtr<FTerraceFieldGpu> Gpu;
	TArray<uint32> Table;
	TArray<uint32> Pool;
	FIntPoint FirstPage = FIntPoint::ZeroValue;
	FIntPoint TableSize = FIntPoint::ZeroValue;
};

// The room a run has (each grows to what a run said it needed when it ran out, the run then run again).
struct FTerraceTilesGpuRoom
{
	// Steps a tile may have (a 36 m tile's outline across it is ~150).
	int32 StepsPerTile = 2048;
	// Sharp points a run may cut in the cells, and junctions.
	int32 Cuts = 256;
	// Cells those cuts may move in all.
	int32 CutCells = 65536;
	// Words a tile's outlines and cells moved may take in the readback.
	int32 OutWordsPerTile = 16384;
	// Tiles a run works out at the most (more go in further runs, in the same render command).
	int32 TilesPerRun = 64;
	// Wave 5 X: and the bytes a run's buffers may take (TerraceTilesGpu::PlanBytes; a run takes one tile at least); run again with more room,
	// 4 x this at the most (past it the CPU works its tiles out).
	int64 BytesPerRun = 256ll * 1024 * 1024;
};

// What landed: the tiles worked out (Dirty and the ring round them, row by row) and each tile's outlines (world cm) and cells moved, as
// VectorizeTerraceTile has them. bOk false: it could not be read back, or ran out of room every time (then Results is empty).
struct FTerraceTilesGpuResult
{
	TArray<FIntPoint> Tiles;
	TArray<FTerraceTile> Results;
	bool bOk = false;
	// What ran out of room the last time (TerraceTilesGpu::EFlag), and the runs it took.
	uint32 Flags = 0;
	int32 Runs = 0;
	// CityEditGpu wave 7 T7: whether it had a cut stage, and what that came back with (Tiles then has the extension's tiles too).
	bool bCut = false;
	TSharedPtr<FTerraceCutResult> Cut;
};

// Wave 5 X: a run on its way, as the start hands it out (game thread): whether it has landed (Landed called), and a wait for it that lands it
// now (the GPU idle first, its readback looked at until it is back, run again where it ran out of room; true once landed, now or before):
// for a reader that cannot wait for it (ACSCityFieldActor::TerraceChains), and tests. Poll lands it if the render thread has found it back
// since, never waiting, and else has the render thread look again (true once landed): for an asker that goes on without the writes' ticker
// (ACSCityFieldActor::IsReadbackPending, which a road network's tick asks; Tiles.PreviewOnlyForRoads ticks the network alone).
class FTerraceTilesGpuRun
{
public:
	virtual ~FTerraceTilesGpuRun() = default;
	virtual bool HasLanded() const = 0;
	virtual bool Wait() = 0;
	virtual bool Poll() = 0;
};

// Works out the tiles an edit touched (Dirty) and the ring round them on the GPU, reading Pages; Landed runs on the game thread once the
// readback is back (CSCityGpuWrite.h's writes: nothing waits for it; CSMeshWrite::LandMeshWrites, or the run's Wait, brings it on). With no
// tile, Landed runs before it returns.
TSharedPtr<FTerraceTilesGpuRun> StartTerraceTilesGpu(FTerraceTilesGpuPages&& Pages, TConstArrayView<FIntPoint> Dirty, int32 TileCells, const FTerraceVectorSettings& Settings, TFunction<void(FTerraceTilesGpuResult&&)> Landed, const FTerraceTilesGpuRoom& Room = FTerraceTilesGpuRoom());
// Wave 5 X: the same of these very tiles (any order: they are worked out, and land, row by row), no ring added: FTerraceTileCache::RecomputeAll's
// set (the painted tiles, the ring round them, and those kept before).
TSharedPtr<FTerraceTilesGpuRun> StartTerraceTilesGpuExact(FTerraceTilesGpuPages&& Pages, TConstArrayView<FIntPoint> Tiles, int32 TileCells, const FTerraceVectorSettings& Settings, TFunction<void(FTerraceTilesGpuResult&&)> Landed, const FTerraceTilesGpuRoom& Room = FTerraceTilesGpuRoom());
// CityEditGpu wave 7 T7: the same with a cut stage at its head (above): Noted the tiles whose neighbourhoods Tiles are (bAllNoted: every tile's),
// the changed tiles outside them worked out too.
TSharedPtr<FTerraceTilesGpuRun> StartTerraceTilesGpuCut(FTerraceTilesGpuPages&& Pages, TConstArrayView<FIntPoint> Tiles, TSet<FIntPoint>&& Noted, bool bAllNoted, const TSharedPtr<FTerraceCutStage>& Cut, int32 TileCells, const FTerraceVectorSettings& Settings, TFunction<void(FTerraceTilesGpuResult&&)> Landed, const FTerraceTilesGpuRoom& Room = FTerraceTilesGpuRoom());

// Wave 5 X: a run the field (ACSCityFieldActor, CSCityFieldActor.h) started, kept until TerraceChains takes what it worked out: its serial; the
// field's count of terrace writes when it started (a write after it means it is not the cells as they are); what it works out (Work: 1 the tiles
// noted and the ring round them, 2 every tile into the cache kept, 3 every tile into a new cache) with which tiles' size and squaring, into which
// cache (only to tell it is the same one); the run itself, and what landed (bLanded).
struct FTerraceOutlineRun
{
	uint32 Serial = 0;
	uint32 Writes = 0;
	uint8 Work = 0;
	int32 TileCells = 0;
	bool bSquare = true;
	const FTerraceTileCache* Cache = nullptr;
	TSharedPtr<FTerraceTilesGpuRun> Run;
	bool bLanded = false;
	FTerraceTilesGpuResult Result;
	// CityEditGpu wave 7 T7: its cut stage's candidates and what it noted (CSCityTerraceCut.h's FTerraceCutRunInfo; null: it has no stage), and
	// whether it is a road's change alone (no tile noted): nothing waits for that (ACSCityFieldActor::IsReadbackPending does not count it).
	TSharedPtr<FTerraceCutRunInfo> Cut;
	bool bRoadOnly = false;
	// CityEditGpu wave 8 T8: the field's count of road changes when it started (ACSCityFieldActor::RoadWrites): one since leaves the cut stale
	// once this run is taken, and the next run takes the roads as they are then.
	uint32 RoadWrites = 0;
};

// What the CPU does of a run (CSCityTerraceTilesGpu.cpp), with no RDG in it: shared with the offline check that runs the shader as C++.
namespace TerraceTilesGpu
{
// What ran out of room (the shader's TT_F_*).
enum EFlag : uint32
{
	FlagCuts = 1u,
	FlagCutCells = 2u,
	FlagSteps = 4u,
	FlagSquare = 8u,
	FlagOut = 16u,
	FlagWindow = 32u,
	// Wave 5 X: a thread went past the plan's WorkCap (TT_F_WORK). Not room: the run is never run again, the CPU works the tiles out.
	FlagWork = 64u,
};

// Wave 5 X: the work a thread of a run may do (the shader's TT_Go: a count every loop whose length the data decides adds to as it goes round),
// from a tile's cells. Past it the thread's loops stop, the run is flagged FlagWork and dropped (never run again), and the CPU works the tiles
// out: a field past what the GPU is meant for, or a bug, is a logged error, never a GPU hung on one thread.
// Why: City.FieldPolygonFillGpu's fill (diagonal stripes of five levels a cell wide, over a 260 x 200 box) hung the GPU on 11-20
// (DXGI_ERROR_DEVICE_HUNG; this machine's TDR is 60 s): on its 504-cell tiles the second run's Square (a thread a tile) goes round 990,845,573
// times (2.2 s on one CPU core: Merge builds the ends map again after every merge, as the CPU's does), 584 million at 144 cells, 27 million at
// 72. A round of Square takes ~0.6 to 0.9 us on one GPU thread (RTX 5070: that run stopped at 6.6 million rounds came back after 4.25 s, at
// 778,304 after 0.69 s), against ~2 ns on a CPU core.
// - WorkCapOf, every pass: 2^19 and a round a cell, 3 x 2^18 at the most (529,472 at 72 cells, 545,024 at 144, 778,304 at 504): ~0.7 s of
//   Square at the most, within Windows' default TDR of 2 s (City.TerraceTilesGpuWorkCap's field past it on 11-20: 0.1 s). Wave 6 X6: a
//   group pass's lane counts its own work (its group's critical path, at each barrier its longest lane, ~1.1 to 1.5 times its busiest
//   lane's). The most a field worked out whole took (the offline check, TT_WORK_CAP=off; TT_BIG=1, fields scaled to a tile), wave 6 X6: V's
//   shapes and random fields at 72 and 144 cells Square 9,588, FitSplit 6,034 (critical path 8,056), Cut 1,408, CutEmit 1,128 (wave 5:
//   11,085, 46,892 at 72 and 139,541 at 144, 7,345); a star of 24 points' Square 122,092 at 72 cells, 98,650 at 504; checkerboards of k-cell
//   blocks of five levels over a whole tile, Square 23,920 at 72 cells k = 3 and 141,665 at k = 2 (past the cap before Merge kept its map:
//   ~1 million), 42,076 at 504 k = 16, 161,114 at k = 8 and 640,582 at k = 4 (both past it before), Groups 21,385 at 72 k = 2 and
//   256,812 at 504 k = 4; FitSplit 43,330 at 504 (a disc; the sawtooth's critical path 54,422). Stripes of five levels a cell wide (the
//   fill's pattern) go past it at every size, by Square (City.TerraceTilesGpuWorkCap's at 72 cells; City.FieldPolygonFillGpu's fill at
//   504, its Groups 255,005 and MainDir 125,582 within it), as do 2-cell checkerboards at 144 cells and 3 at 504 and finer.
// - FitWorkCapOf, FitSplit: wave 6 X6, WorkCapOf (a lane fits a candidate run end or a Refine place: its most ~6,000 at 72 and 144 cells,
//   43,330 at 504). Before, a thread a stretch: 12 a cell and 2^19 more, 2^22 at the most, its most 46,892 / 139,541 /
//   312,906 over V's shapes and random fields at 72 / 144 / 504 cells, a sawtooth across a 504-cell tile 1,445,771 and a square turned 30
//   degrees 1,302,319 (0.22 s and 0.33 s on the GPU, City.TerraceTilesGpuWorkCap: ~0.17 us a round).
// The passes' pipelines are made the first time a run is sent after the shader changed: 32 s on 11-20 with the driver's cache cold (the
// first run of City.FieldPolygonFillGpu), 0.1 s since.
inline uint32 WorkCapOf(int32 S)
{
	const uint64 Cells = uint64(FMath::Max(S, 16)) * uint64(FMath::Max(S, 16));
	return uint32(FMath::Min<uint64>(Cells + (1ull << 19), 3ull << 18));
}

inline uint32 FitWorkCapOf(int32 S)
{
	return WorkCapOf(S);
}

// Wave 6 X6: a point's cut's trials (the shader's TT_CUT_TRIALS), run at once by a group a cut (TT_CUT_LANES), and the cuts' squaring
// regions in sets of CapCand (TT_CutRegion: the points' and the junctions' own, then a point's trials 1 .. 4).
inline constexpr uint32 CutTrials = 5u;
inline constexpr uint32 CutLanes = 8u;
inline constexpr uint32 CutRegionSets = 2u + (CutTrials - 1u);
// FitSplit's lanes a group and groups a tile (TT_FIT_LANES, TT_FIT_GROUPS).
inline constexpr uint32 FitLanes = 64u;
inline constexpr uint32 FitGroups = 64u;

// The words of the readback before the tiles' (TT_OUT_HEAD) and a tile's (TT_OUT_TILE).
inline constexpr uint32 OutHead = 4u;
inline constexpr uint32 OutTile = 4u;

// The tiles a run works out: Dirty and the ring round them, row by row (FTerraceTileCache::Recompute's).
inline TArray<FIntPoint> RunTiles(TConstArrayView<FIntPoint> Dirty)
{
	TSet<FIntPoint> Round;
	for (const FIntPoint& Tile : Dirty) for (int32 Y = -1; Y <= 1; Y++) for (int32 X = -1; X <= 1; X++) Round.Add(Tile + FIntPoint(X, Y));
	TArray<FIntPoint> Out = Round.Array();
	Out.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	return Out;
}

// A run's layout: its tiles, the area of cells it keeps despeckled (the tiles within two of them, a slot each), the cells it looks at for
// sharp points and junctions, CSCityTerraceTiles.cpp's numbers as clamped, and its room. The element counts are the shader's layout.
struct FPlan
{
	int32 S = 72;
	int32 Far = 36;
	int32 Margin = 38;
	int32 Radius = 24;
	int32 ViewPad = 42;
	int32 ViewSize = 156;
	TArray<FIntPoint> Tiles;
	TArray<FIntPoint> SlotTiles;
	FIntPoint AreaFirst = FIntPoint::ZeroValue;
	FIntPoint AreaSize = FIntPoint::ZeroValue;
	TArray<int32> AreaTable;
	FIntPoint CutFirst = FIntPoint::ZeroValue;
	FIntPoint CutSize = FIntPoint::ZeroValue;
	uint32 CapSteps = 2048;
	uint32 CapCand = 256;
	uint32 CapCutCells = 65536;
	uint32 CapOut = 0;
	// Wave 5 X: a thread's work (WorkCapOf), and FitSplit's (FitWorkCapOf).
	uint32 WorkCap = 0;
	uint32 FitWorkCap = 0;

	uint32 NumTiles() const { return uint32(Tiles.Num()); }
	uint32 WindowCells() const { return uint32(ViewSize * ViewSize); }
	uint32 TileCells() const { return uint32(S * S); }
	uint32 StepSlots() const { return NumTiles() * CapSteps; }
	uint32 QSlots() const { return 4u * StepSlots(); }
	// Wave 6 X6: the cuts' room in CutRegionSets sets (a point's trials run at once, each in a region of its own).
	uint32 ChainSlots() const { return NumTiles() * (CapSteps + 64u) + CutRegionSets * CapCand * 8u; }
	uint32 PoolSlots() const { return NumTiles() * (8u * CapSteps + 1024u) + CutRegionSets * CapCand * 64u; }
	uint32 HashSlots() const { return NumTiles() * 4u * (CapSteps + 64u) + CutRegionSets * CapCand * 64u; }
	uint32 EndSlots() const { return NumTiles() * 2u * (CapSteps + 64u) + CutRegionSets * CapCand * 16u; }
};

inline FPlan MakePlan(const TArray<FIntPoint>& Tiles, int32 TileCells, const FTerraceVectorSettings& Settings, uint32 CapSteps, uint32 CapCand, uint32 CapCutCells, uint32 OutWordsPerTile)
{
	FPlan Plan;
	Plan.S = FMath::Max(TileCells, 16);
	const int32 S = Plan.S;
	Plan.Far = FMath::Min(38, S / 2);
	Plan.Margin = FMath::Clamp(FMath::CeilToInt32(Settings.MaxSquareCut * 1.5) + 8, 8, S - 2);
	Plan.Radius = FMath::Min(FMath::CeilToInt32(Settings.MaxSquareCut * 1.1) + 2, S - 2);
	Plan.ViewPad = Plan.Margin + 4;
	Plan.ViewSize = S + 2 * Plan.ViewPad;
	Plan.Tiles = Tiles;
	Plan.CapSteps = FMath::Max(CapSteps, 64u);
	Plan.CapCand = FMath::Max(CapCand, 16u);
	Plan.CapCutCells = FMath::Max(CapCutCells, 1024u);
	Plan.CapOut = OutHead + OutTile * uint32(Tiles.Num()) + FMath::Max(OutWordsPerTile, 256u) * uint32(Tiles.Num());
	Plan.WorkCap = WorkCapOf(S);
	Plan.FitWorkCap = FitWorkCapOf(S);
	if (Tiles.Num() == 0) return Plan;
	// The area: the tiles within two of a tile worked out (bit 30 of an entry: within one).
	TSet<FIntPoint> Near;
	TSet<FIntPoint> Area;
	FIntPoint Lo = Tiles[0];
	FIntPoint Hi = Tiles[0];
	for (const FIntPoint& Tile : Tiles)
	{
		Lo = FIntPoint(FMath::Min(Lo.X, Tile.X), FMath::Min(Lo.Y, Tile.Y));
		Hi = FIntPoint(FMath::Max(Hi.X, Tile.X), FMath::Max(Hi.Y, Tile.Y));
		for (int32 Y = -2; Y <= 2; Y++)
		{
			for (int32 X = -2; X <= 2; X++)
			{
				Area.Add(Tile + FIntPoint(X, Y));
				if (FMath::Abs(X) <= 1 && FMath::Abs(Y) <= 1) Near.Add(Tile + FIntPoint(X, Y));
			}
		}
	}
	Plan.SlotTiles = Area.Array();
	Plan.SlotTiles.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	Plan.AreaFirst = Lo - FIntPoint(2, 2);
	Plan.AreaSize = Hi - Lo + FIntPoint(5, 5);
	Plan.AreaTable.Init(-1, Plan.AreaSize.X * Plan.AreaSize.Y);
	for (int32 Slot = 0; Slot < Plan.SlotTiles.Num(); Slot++)
	{
		const FIntPoint R = Plan.SlotTiles[Slot] - Plan.AreaFirst;
		Plan.AreaTable[R.Y * Plan.AreaSize.X + R.X] = Slot | (Near.Contains(Plan.SlotTiles[Slot]) ? 0x40000000 : 0);
	}
	// The cells looked at for sharp points (their steps' cells) and junctions (corners): within SpikeFar of the tiles' cells.
	Plan.CutFirst = Lo * S - FIntPoint(Plan.Far, Plan.Far);
	Plan.CutSize = (Hi - Lo + FIntPoint(1, 1)) * S + FIntPoint(2 * Plan.Far + 1, 2 * Plan.Far + 1);
	return Plan;
}

// Wave 5 X: the bytes a run's buffers take (CSCityTerraceTilesGpu.cpp's Enqueue), from its tiles and the area's slots, Plan's numbers (the
// tiles' size, its window, its room: any plan made with them) and the readback's words a tile.
inline uint64 PlanBytes(uint64 NumTiles, uint64 NumSlots, const FPlan& Plan, uint32 OutWordsPerTile)
{
	const uint64 Window = uint64(Plan.WindowCells());
	const uint64 Cells = uint64(Plan.TileCells());
	const uint64 Steps = NumTiles * Plan.CapSteps;
	const uint64 Cand = 2ull * Plan.CapCand;
	const uint64 Sets = uint64(CutRegionSets) * Plan.CapCand;
	const uint64 Chains = NumTiles * (Plan.CapSteps + 64ull) + Sets * 8ull;
	const uint64 Pool = NumTiles * (8ull * Plan.CapSteps + 1024ull) + Sets * 64ull;
	const uint64 Hash = NumTiles * 4ull * (Plan.CapSteps + 64ull) + Sets * 64ull;
	const uint64 Ends = NumTiles * 2ull * (Plan.CapSteps + 64ull) + Sets * 16ull;
	const uint64 Out = OutHead + NumTiles * (OutTile + FMath::Max(OutWordsPerTile, 256u));
	return NumSlots * Cells * 4ull + Cand * (16ull + 16ull + 4ull + 8ull) + 3ull * Plan.CapCutCells * 4ull + NumTiles * Window * (4ull + 4ull + 8ull) + NumTiles * 64ull
		+ NumTiles * Cells * 16ull + Steps * (4ull * 3ull + 32ull + 8ull + 16ull * 2ull + 4ull + 16ull + 4ull * 2ull) + 4ull * Steps * (8ull + 4ull + 16ull) + Chains * 48ull
		+ Pool * 8ull + Hash * 16ull + Ends * 64ull + Out * 4ull;
}

inline float FloatOfBits(uint32 Bits)
{
	float F = 0.0f;
	FMemory::Memcpy(&F, &Bits, sizeof(F));
	return F;
}

// The readback read into each tile's outlines (world cm) and cells moved. False where something ran out of room (OutFlags) or the words
// are not a run's of these tiles; OutNeedSteps, OutNeedWords: what it would have taken.
inline bool ParseOut(const FPlan& Plan, TConstArrayView<uint32> Words, TArray<FTerraceTile>& Out, uint32& OutFlags, uint32& OutNeedSteps, uint32& OutNeedWords)
{
	Out.Reset();
	OutFlags = 0;
	OutNeedSteps = 0;
	OutNeedWords = 0;
	const uint32 NT = Plan.NumTiles();
	if (uint32(Words.Num()) < OutHead + OutTile * NT) return false;
	OutFlags = Words[0];
	OutNeedSteps = Words[1];
	OutNeedWords = Words[2];
	if (OutFlags != 0u || Words[3] != NT || OutNeedWords > uint32(Words.Num())) return false;
	Out.SetNum(int32(NT));
	for (uint32 T = 0; T < NT; T++)
	{
		const uint32 Head = OutHead + OutTile * T;
		const uint32 NumChains = Words[Head];
		const uint32 NumMoved = Words[Head + 1];
		uint32 At = Words[Head + 2];
		const uint32 MovedAt = Words[Head + 3];
		const FIntPoint Origin = Plan.Tiles[int32(T)] * Plan.S;
		FTerraceTile& Tile = Out[int32(T)];
		for (uint32 C = 0; C < NumChains; C++)
		{
			if (At + 5u > OutNeedWords) return false;
			FTerraceChain& Chain = Tile.Chains.AddDefaulted_GetRef();
			Chain.Left = int16(int32(Words[At]));
			Chain.Right = int16(int32(Words[At + 1]));
			Chain.bClosed = Words[At + 2] != 0u;
			Chain.Loop = int32(Words[At + 3]);
			const uint32 Count = Words[At + 4];
			At += 5u;
			if (At + 2u * Count > OutNeedWords) return false;
			for (uint32 I = 0; I < Count; I++, At += 2u) Chain.Points.Add(FVector2D(double(Origin.X) + double(FloatOfBits(Words[At])), double(Origin.Y) + double(FloatOfBits(Words[At + 1]))) * TerraceCellCm);
		}
		if (MovedAt + 3u * NumMoved > OutNeedWords) return false;
		for (uint32 I = 0; I < NumMoved; I++) Tile.Moved.Add(FIntPoint(int32(Words[MovedAt + 3u * I]), int32(Words[MovedAt + 3u * I + 1u])), int16(int32(Words[MovedAt + 3u * I + 2u])));
	}
	return true;
}
}

// Tests (and readers on the CPU's copy): painted cells as pages' words, 128 cells a side, as FTerraceResident keeps them (a page all one level
// in its entry, none: no entry).
inline FTerraceTilesGpuPages TerraceTilesGpuPagesOf(const TMap<FIntPoint, int16>& Cells)
{
	FTerraceTilesGpuPages Pages;
	if (Cells.Num() == 0) return Pages;
	TMap<FIntPoint, TArray<int16>> ByPage;
	FIntPoint Lo(MAX_int32, MAX_int32);
	FIntPoint Hi(-MAX_int32, -MAX_int32);
	for (const TPair<FIntPoint, int16>& Pair : Cells)
	{
		const FIntPoint Page(Pair.Key.X >> 7, Pair.Key.Y >> 7);
		TArray<int16>* Found = ByPage.Find(Page);
		if (!Found)
		{
			Found = &ByPage.Add(Page, TArray<int16>());
			Found->Init(TerraceNone, TerracePageCells * TerracePageCells);
			Lo = FIntPoint(FMath::Min(Lo.X, Page.X), FMath::Min(Lo.Y, Page.Y));
			Hi = FIntPoint(FMath::Max(Hi.X, Page.X), FMath::Max(Hi.Y, Page.Y));
		}
		(*Found)[(Pair.Key.Y & (TerracePageCells - 1)) * TerracePageCells + (Pair.Key.X & (TerracePageCells - 1))] = Pair.Value;
	}
	Pages.FirstPage = Lo;
	Pages.TableSize = Hi - Lo + FIntPoint(1, 1);
	Pages.Table.Init(0u, Pages.TableSize.X * Pages.TableSize.Y);
	uint32 Slots = 0;
	for (const TPair<FIntPoint, TArray<int16>>& Pair : ByPage)
	{
		const TArray<int16>& Page = Pair.Value;
		bool bUniform = true;
		for (int32 I = 1; I < Page.Num() && bUniform; I++) bUniform = Page[I] == Page[0];
		uint32& Entry = Pages.Table[(Pair.Key.Y - Lo.Y) * Pages.TableSize.X + (Pair.Key.X - Lo.X)];
		if (bUniform)
		{
			Entry = Page[0] == TerraceNone ? 0u : (0x80000000u | uint32(uint16(Page[0])));
			continue;
		}
		Entry = ++Slots;
		for (int32 W = 0; W < Page.Num() / 2; W++) Pages.Pool.Add(uint32(uint16(Page[2 * W])) | (uint32(uint16(Page[2 * W + 1])) << 16));
	}
	if (Pages.Pool.Num() == 0) Pages.Pool.Add(0x80008000u);
	return Pages;
}
}
