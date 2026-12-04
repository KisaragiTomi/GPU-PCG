// The terraces' outlines worked out a tile at a time (CityEditGpu B4, the CPU half, 2026-11-19), so that an edit changes only the outlines near
// it. The whole map's VectorizeTerraces (CSCityTerrace.h) splits a stretch greedily from its start, starts a loop where the whole loop turns most
// and snaps lines to a direction weighted over a whole group of stretches: a 4 m bite out of a long curved edge moved corners 150 m off, and one
// small stroke wrote 39 ground tiles again. Here each of those works from a tile's own stretches. VectorizeTerraces stays as it is, the tests'
// reference. Wired in on 2026-11-20 (wave 4 W): the field keeps an FTerraceTileCache of the ground's tile size and works out only the tiles its
// writes reach (ACSCityFieldActor::TerraceChains, CSCityFieldActor.h has the rules), the ground takes the edges in the tiles' order with their
// ways across crossings (CSCityGround.cpp's GatherGroundTerraces), and the map draws a set of lines a tile.
#pragma once

// Rules and numbers (what is implemented):
//  - Tiles are squares of the world TileCells cells wide from cell 0 (the ground's tile: 32 m times a power of two, 64 cells and up).
//  - A cell all of whose eight neighbours are one other level (a speck the fill leaves) is read as that level everywhere, and listed as moved by
//    the tile it is in, so that a speck goes whichever tiles its sides fall in. A cell side where the level changes is a step, as in
//    VectorizeTerraces; it belongs to the cell on its greater side, and that cell's tile.
//  - A stretch goes on from a step to the next only at a plain corner (two levels round it, not corner to corner). It ends at a junction
//    (three levels or more round the corner), at a contact (two levels corner to corner: each shape's outline is broken there and closes on its
//    own, as the whole map's tracing turning left there keeps them; a contact is never a corner to cut, nor a place to join stretches), and where
//    the next step is another tile's: a crossing. At a crossing both tiles end their stretch at one point on the border: where the line through
//    the middles of the steps round it (8 each way, 4 at least, all within Tolerance of it) crosses the border, if it is 20 degrees or more off
//    the border, moved at most 0.49 of a cell along the border from the cells' own corner (so that crossings never pass each other) and within
//    the border the two tiles share; else that corner. Where the boundary goes through a tile's corner from one tile to the one diagonal to it,
//    that corner.
//  - Each stretch is fitted by itself as VectorizeTerraces fits one: split greedily from its start (a loop: from where it turns most), the splits
//    refined, the lines snapped to the axes or to their group's main direction (a group: the tile's stretches that meet), neighbours merged,
//    corners where the lines meet, edges under MinEdge out. A stretch's ends never move here; at a crossing its line there is moved (its
//    direction kept) to go through the crossing, so that the corner next to a border keeps the angle its lines were snapped to, and an edge
//    under MinEdge from a corner to a crossing stays; and where its split put its end at a crossing in with the run before it though more than
//    Tolerance off that run's line (the one point left over), the end and the point before it are a run of their own, so that the stretch
//    does not cut across to reach its end. A piece 3 cells across or less whose steps turn half round or more and that its fit
//    left with under three edges (a small loop a border or a contact broke) takes its cells' own corners instead, so that it does not fold flat.
//  - Sharp points (CSCityTerrace.h) whose cut reaches past a tile's border are cut first, in the cells, before anything is traced: every tile
//    finds them from the cells round it alike and moves the same cells, so each traces and fits the outline as cut, and a cut is as wide as
//    the whole map's wherever the borders lie (tile corners too). The outline is walked here as the whole map traces it, turning left through
//    contacts (a point's tip often ends in one), and a single cell's outline is never in a cut's way (a speck, which the whole map's squaring
//    drops first). A point: a step at which the outline turns 70 degrees or more (between where it
//    comes from 6 steps back and goes 6 steps on) and most within 12 steps either way (of two alike, the lesser step), within 38 cells of the
//    tile's own cells. Its two sides are fitted from 3 steps off it, each on as far as its steps stay within Tolerance of one line (24 steps
//    at the most, 8 at least: a shorter side's fit takes in the first point round its far corner and leans, an 8 cell square's right angle
//    coming out 86 degrees); where they meet (within 4 cells of the point's step), 3 degrees or more sharper than SharpDegrees (a near right
//    angle is left to the tile's own exact squaring, a cut that small would only shave a cell off it), it is cut as the whole map's
//    squarer cuts a corner (CutCornerAt: square to the longer side where it is SquareWidth across, short of the other cell sides round it), and
//    the cells under the piece cut off moved. Where the cells it moves and the steps its sides were fitted to all lie in its tip's tile, it is
//    left to that tile's own squaring below (the exact cut, as the whole map's). Where an end of the cut lies within 3 cells of a border, the
//    cut is made 15% or 30% wider or narrower if that keeps both ends 3 cells off it (so that the corners it makes lie within one tile's
//    outline), else as it was. Then the junctions (three levels or more round a cells' corner) within 38 cells of the tile's cells, row by row:
//    each boundary from one fitted from its first step on as far as its steps stay within Tolerance of one line (24 steps at the most, 8 at
//    least), turned about the junction, and the whole map's junction squaring run on those (its sharpest sector 3 degrees or more sharper
//    than SharpDegrees that can be cut, cut square where it is SquareWidth across, the piece to the level its rules give); left to the tile's
//    own squaring where the cells it moves and the steps fitted all lie in one tile. Cuts are taken in that order (points by their steps, then
//    junctions), a later cut's cells over an earlier's. The cells a cut moves in a tile are that tile's result.
//  - Then each tile's own corners and junctions as the whole map's squarer cuts them, except at a point another tile's stretch may end at too
//    (a crossing, any other point on its border that is not a cells' corner, or a cells' corner on its border with
//    another tile's step at it: no cut and no joining there; a junction on its border all of whose steps are its own is cut as any) and at a
//    contact (no cut). Checked against its own stretches and against the other tiles' cell sides within MaxSquareCut x 1.5 + 8 cells of it
//    (a side whose middle is within 2 cells of one of its crossings left out: its own outline going on). The cells a tile's cuts move are its
//    own result, also where they lie past its border; FTerraceTileCache::AllMoved takes the tiles in order, a later tile's over an earlier.
//  - A tile reads the cells of its own tile and of the eight round it, nothing else, and writes nothing but its result: an edit is caught up
//    with by working out again the tiles it touched and the ring round them (FTerraceTileCache::Recompute), which comes out tile for tile as
//    working out every tile does (City.TerraceTileLocality).
//  - Where this differs from the whole map's: a sharp point whose cut reaches past a border is cut in the cells and its outline fitted to them,
//    so the cut is a fitted edge, square to a degree or so (a corner it leaves under SharpDegrees is cut again by the tile, a few cm); a point
//    the cells-first cut cannot take (sides under 8 points, sides meeting more than 4 cells past its tip: a sliver sharper than about 14
//    degrees) is cut by its tile alone, short of the border or not at all where its tip lies right on one; a corner between SharpDegrees - 3
//    and SharpDegrees right at a crossing stays; a contact is never cut (the whole map has no contacts: its
//    stretches go through them); a group is one tile's stretches, so a straight edge across a border is two edges meeting at the crossing, in
//    line to about a degree; a run snapped to an axis or its group's direction and moved through a crossing is off its cells by up to its
//    length x sin(SnapDegrees) at its far end (the whole map's runs pivot at their middle, but run on past the borders); a shape of 2 x 2
//    cells or so over a tile's corner comes out a diamond (each tile's quarter of it is a single step's turn, which its fit cuts across); a
//    speck bigger than a cell goes only where its outline is all one tile's; the cells a speck's drop moves round it are the dropping tile's.
//
// The GPU version follows this step for step: CSCityTerraceTilesGpu.h has its passes, what keeps it deterministic, where it differs (exact ties
// a float decides apart) and its numbers. Since CityEditGpu wave 5 X (2026-11-20) the field takes the GPU's tiles (FTerraceTileCache::Land) and
// works them out here only behind CSCity.TerraceTilesGpu 0 or where a run does not come back whole (CSCityFieldActor.h); this stays the
// reference the GPU's tests check it against.
// Nothing here keeps any state but the cache: VectorizeTerraceTile runs tiles in parallel (ParallelFor) as they are.

#include "CoreMinimal.h"
#include "CSCityTerrace.h"

namespace CSCity
{
// A tile's outlines (world cm), in the order its steps were found (its cells row by row), and the cells its cuts and specks moved: each cell's
// level now (FTerraceMoved). Loop: the group of the tile's own stretches it is in, counted in the tile.
struct FTerraceTile
{
	TArray<FTerraceChain> Chains;
	FTerraceMoved Moved;

	bool IsEmpty() const { return Chains.Num() == 0 && Moved.Num() == 0; }
	// The same outlines (levels, loop or not, points bit for bit) and the same cells moved to the same levels.
	bool Same(const FTerraceTile& Other) const;
};

// The tile a cell is in; a tile's box (world cm).
FIntPoint TerraceTileOf(const FIntPoint& Cell, int32 TileCells);
FBox2D TerraceTileBox(const FIntPoint& Tile, int32 TileCells);

// One tile worked out (at the top of this file). CellAt: a cell's level as painted (TerraceNone: none), read for the tile and the eight round
// it, from any thread at once when tiles run in parallel. With Settings.OnLeftSharp set, call it from one thread only.
FTerraceTile VectorizeTerraceTile(TFunctionRef<int16(int32, int32)> CellAt, const FIntPoint& Tile, int32 TileCells, const FTerraceVectorSettings& Settings = FTerraceVectorSettings());
// CityEditGpu B4 (wave 5 X). Tests: how many tiles VectorizeTerraceTile has worked out on the CPU since the process started.
int32 TerraceTilesWorkedOnCpu();

// The tiles worked out so far, each kept until it is worked out again.
class FTerraceTileCache
{
public:
	explicit FTerraceTileCache(int32 InTileCells = 64) : TileCells(FMath::Max(InTileCells, 16)) {}

	int32 GetTileCells() const { return TileCells; }
	// The tiles an edit touched worked out again, with the ring round them; a tile that comes out empty is let go. OutChanged (if given): the
	// tiles whose outlines or moved cells came out different from what was kept, row by row: where the ground has to look again (the boxes
	// TerraceTileBox gives, and the moved cells' reach past them; CSCityTerraceTiles.cpp).
	void Recompute(TFunctionRef<int16(int32, int32)> CellAt, TConstArrayView<FIntPoint> Dirty, const FTerraceVectorSettings& Settings, TArray<FIntPoint>* OutChanged = nullptr);
	// Every tile that may have an outline: those with painted cells (Cells: every painted cell) and the ring round them, and those kept before.
	void RecomputeAll(TFunctionRef<int16(int32, int32)> CellAt, TConstArrayView<FIntPoint> Cells, const FTerraceVectorSettings& Settings, TArray<FIntPoint>* OutChanged = nullptr);
	// CityEditGpu B4 (wave 5 X): tiles worked out elsewhere (the GPU's, CSCityTerraceTilesGpu.h) put in as Recompute puts in its own: Results[I]
	// Keys[I]'s, each kept (one that came out empty let go); OutChanged as Recompute's.
	void Land(TConstArrayView<FIntPoint> Keys, TArray<FTerraceTile>&& Results, TArray<FIntPoint>* OutChanged = nullptr);
	// A tile's outlines and moved cells (null: none).
	const FTerraceTile* Find(const FIntPoint& Tile) const { return Tiles.Find(Tile); }
	// The tiles with anything, row by row.
	TArray<FIntPoint> Keys() const;
	// Every tile's outlines, the tiles row by row; every tile's moved cells, a later tile's over an earlier's.
	TArray<FTerraceChain> AllChains() const;
	FTerraceMoved AllMoved() const;
	void Reset() { Tiles.Reset(); }

private:
	int32 TileCells = 64;
	TMap<FIntPoint, FTerraceTile> Tiles;

	void Work(TFunctionRef<int16(int32, int32)> CellAt, TArray<FIntPoint> Keys, const FTerraceVectorSettings& Settings, TArray<FIntPoint>* OutChanged);
};

// Stretches joined where exactly two meet, one ending and one starting, parting the same two levels (a stretch whose ends so meet, a loop):
// the tiles' stretches across their crossings as one outline again (for the ground's ways before and after an edge, the map, tests).
TArray<FTerraceChain> StitchTerraceChains(const TArray<FTerraceChain>& Chains);
// CountSharpTerraceCorners of tiles' outlines: stitched first, and no angle counted at a contact (four ends or more at one point, all parting
// the same two levels: two shapes corner to corner).
int32 CountSharpTerraceCornersTiled(const TArray<FTerraceChain>& Chains, double Degrees = 89.5);

// What the tiles take of CSCityTerrace.cpp's own steps (cell units throughout). Not for anything else.
namespace TerraceDetail
{
// The line through points by least squares across it (its middle, OutDir its direction) and how far the farthest is from it.
FVector2D FitLine(TConstArrayView<FVector2D> Points, FVector2D& OutDir, double& OutWorst);
// Stretches fitted, VectorizeTerraces' steps 4 to 7 (above): Qs[I] stretch I's points (an open one's exact ends first and last), its bClosed and
// Loop (its group) set; its Points written. Through[I] (if given): its ends at a crossing (1 its start, 2 its end), whose lines are moved to go
// through them.
void FitStretches(TArray<FTerraceChain>& Chains, const TArray<TArray<FVector2D>>& Qs, const FTerraceVectorSettings& Settings, TConstArrayView<uint8> Through = TConstArrayView<uint8>());
// A tile's own sharp corners cut (VectorizeTerraces' step 8): Obstacles only in the way; no cut where KeepJunction says, no joining where
// KeepMerge says; loops broken at one point dropped as specks too. Moved: the cells moved, added to.
void SquareStretches(TArray<FTerraceChain>& Chains, TFunctionRef<int16(int32, int32)> CellAt, const FTerraceVectorSettings& Settings, FTerraceMoved& Moved,
	const TArray<FTerraceChain>& Obstacles, TFunction<bool(const FVector2D&)> KeepJunction, TFunction<bool(const FVector2D&)> KeepMerge);
// The corner of an open polyline at point At, or a blunt point through it, cut square if sharp (against Obstacles): true with the cut's two
// ends (OutBefore on the side before At) and Points as cut; Moved, the cells it moved, added to.
bool CutCornerAt(TArray<FVector2D>& Points, int32 At, int16 Left, int16 Right, TFunctionRef<int16(int32, int32)> CellAt, const FTerraceVectorSettings& Settings,
	const TArray<FTerraceChain>& Obstacles, FTerraceMoved& Moved, FVector2D& OutBefore, FVector2D& OutAfter);
// The sharpest sector that can be cut at a point where stretches end, cut square (the squarer's SquareJunction): Sides the stretches ending
// there; true with the cells it moved added to Moved.
bool CutJunctionAt(TArray<FTerraceChain>& Sides, const FVector2D& At, TFunctionRef<int16(int32, int32)> CellAt, const FTerraceVectorSettings& Settings,
	const TArray<FTerraceChain>& Obstacles, FTerraceMoved& Moved);
// Where exactly two stretches meet, one ending and one starting, the same two levels: one (the squarer's Merge, unkept).
void MergeStretches(TArray<FTerraceChain>& Chains);
// Each sharp corner, as CountSharpTerraceCorners finds them.
void ForEachSharp(const TArray<FTerraceChain>& Chains, double Degrees, TFunctionRef<void(const FVector2D&, double)> Visit);
}
}
