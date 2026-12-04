// The terraces painted into the city's field (ACSCityFieldActor; CSCityGround.h): a bitmap of 0.5 m cells, each the
// terrace's top as a whole number of steps, and its outlines as straight edges. The bitmap is what is painted and kept; the
// edges are what the ground is made from, so that a terrace's side is a straight line at any angle and not the cells'
// staircase. The edges stay on the CPU: a ground tile being written takes those near it. The cells, as the ground has them, are
// also kept on the GPU, a page written again only when it changes (CSCityTerraceGpu.h, CityEditGpu A1). Since CityEditGpu B4's wiring
// (2026-11-20) the field works the outlines out a tile at a time (CSCityTerraceTiles.h, ACSCityFieldActor::TerraceChains); VectorizeTerraces,
// the whole map at once, is only the tests' reference, its output as it was.
#pragma once

// Rulings (2026-11-08/09, from the deleted CSCityGround.h-15): a terrace is an element of its own, not part of a
// building (a park's raised floor has no building) and not a spline: painted like Tiny Glade's brush as a level, then raised;
// a painted "path" across a step makes stairs, cut into the higher side in a walled well; roads cut terraces and the cut must
// not be jagged. Turning the bitmap into lines follows level pairs and breaks at points where three levels meet.
//
// No corner sharper than a right angle (the user, 2026-11-13: "avoid terraces making angles under 90 degrees"). Once the
// outlines are straight, every corner under SharpDegrees on either side - within a stretch, or between two stretches where
// they meet - is a spike of one level into another, and is cut off: square to its longer side, where the spike is
// SquareWidth across (nearer its point where its sides are too short, or another outline is in the way; never further back than
// MaxSquareCut). The piece cut off goes to the level beyond its other side, a painted level rather than none. A spike's point is
// too narrow for its cells to show it sharp: it comes back blunt, a short edge or two turning one way between its long sides,
// each corner over a right angle. Such a point (up to 1.5 m of short edges) counts as one corner, where the long sides would meet.
// A cut that would leave a scrap of a side goes on to the corner at its end instead, which is then squared in turn; where the side
// ends where stretches meet, the cut leaves it half at least. A speck - a loop round a cell or two, which the fill leaves and whose
// fit collapses to a point with sharp corners - goes, its cells to the level round it. Earlier rulings this follows (2026-11-09/10): corners
// square, small angles filled with a big rectangle, never a sliver. The painted cells stay as they were painted: the cells
// under a piece cut off are moved to its new level beside them (FTerraceMoved), so that where the ground reads the cells
// (further than CSCityGround.usf's TERRACE_EDGE_REACH from an edge) it agrees with the outlines. Where a terrace's edge meets a road's
// edge at a slant (the road is not the map's), the outlines do not square it: the roads' stage does, in the cells before they are traced
// (the user, 2026-11-23: "where a carriageway cuts a terrace at a slant, square the terrace's edge at the roadside"; CSCityTerraceCut.h,
// CSCity.TerraceRoadSquare).
//
// Roads cut terraces, the largest piece kept (the user, 2026-11-22: "after a road cuts a terrace, if it is in two pieces, keep the largest";
// CityEditGpu wave 7 T7, CSCityTerraceCut.h works it out). A terrace here is a region: the cells of one painted level joined side to side
// (4-connected, as the outlines take two cells corner to corner as two shapes). A road cuts a region only where it does not run on its top: at
// the cells whose middles lie under a road's surface (CityEditGpu C3: the surfaces the road maps of the networks that write ground for batch
// buildings hold, ACSRoadNetworkActor::TerraceCutMap, every road as built, by the map's own test; bridges, viaducts and tunnels cut nothing,
// as the ground takes none of them; CSCityTerraceCut.h) where that surface is TerraceCutRise (half a step) or more above or below the
// cell's top: where the ground shows a wall. Not every road cell, because the fill paints under the roads too, at their height rounded to a
// level, so every road would split the level it lies on: on L_NCCornerTest (its 568,706 cells and its road surfaces, offline, 11-22) cutting
// at every road cell
// split 16 of its 60 regions and moved 24 pieces, 95,507 cells (23,900 m2), to another level; with the rise, 1 region splits, 2 pieces of 33
// cells. And not cell by cell but a stretch at a time (T7, 11-22, after the ground's tests failed with the cut on: a road over its own filled
// ground steps through its levels, each up to a whole step off the road at its ends): the cells of one level under roads, joined side to side,
// are cut only where the road runs off that level's top all along the stretch; a stretch the road runs on the top of anywhere (the road
// climbing onto the level there) is not cut at all. The pieces are the region's cells off the cut, joined side to side, so pieces still joined
// anywhere off it (round a road's end, over a road on the terrace's top) are one. The piece with the most cells stays; of equal ones, the one
// whose first cell comes first (pages row by
// row, then cells row by row). Every other piece goes to the level round it: the level most of its sides beyond the region face, a painted one
// before none, then the lower; one with no side but the road's (ringed by it) stays as it is. The region's cells under the cut go each with
// the piece nearest along its row and its column (TerraceCut::ShareReach, 64 cells each way; the kept piece on a tie, then the first), so that
// the edge the cut makes between the kept level and the dropped one lies under the road, not along its outer edge, where it would leave a
// sliver of the old level beside the road. A terrace standing on a dropped piece is a region of its own and stays as painted. Paths never cut
// (they make stairs). The painted cells stay as they were painted: the cells moved are the field's, under those squaring moves (squaring and
// specks work from the cells as cut), so moving the road away or deleting it brings the terrace back whole. CSCity.TerraceRoadCut 0 shows the
// terraces uncut.

#include "CoreMinimal.h"

namespace CSCity
{
inline constexpr double TerraceCellCm = 50.0;
// Cells along a 64 m page.
inline constexpr int32 TerracePageCells = 128;
inline constexpr int16 TerraceNone = MIN_int16;

// A stretch of a terrace outline between two points where what lies on either side changes, or a whole loop. Walking along
// it, Left lies on its left and Right on its right (levels; TerraceNone: no terrace). The side with the greater level, no
// terrace counting lowest, is always Left.
struct FTerraceChain
{
	TArray<FVector2D> Points;
	int16 Left = TerraceNone;
	int16 Right = TerraceNone;
	bool bClosed = false;
	// The loop it was cut from: chains of one loop share their directions.
	int32 Loop = 0;
};

// The rules the cells' staircase is turned into straight edges by (CSCityGround.h), in cells.
struct FTerraceVectorSettings
{
	// How far an edge may lie from the staircase: a line drawn at any angle stays within it, so it comes back as one edge.
	double Tolerance = 0.7;
	// A direction this close to the world's axes, or to the loop's own main direction or square to it, is turned onto it.
	double SnapDegrees = 3.0;
	// Two neighbours this close in direction whose points fit one edge become one.
	double MergeDegrees = 3.0;
	// Shorter edges go into their neighbours.
	double MinEdge = 1.0;
	// A corner sharper than this (degrees) on either side is cut square (above); 0: none is.
	double SharpDegrees = 89.5;
	// How wide a spike is where it is cut off (cells; 6 = 3 m).
	double SquareWidth = 6.0;
	// How far back from its point a spike is cut at the most (cells; 20 = 10 m), so that a long thin one is not taken away whole.
	double MaxSquareCut = 20.0;
	// Told of each corner left sharp, where (world cm), how sharp (degrees) and why: for finding out (ACSCityFieldActor::TerraceSharpCorners).
	TFunction<void(const FVector2D&, double, const TCHAR*)> OnLeftSharp;
};

// The cells whose level a corner cut off has changed, and what each is now. Painted cells are never changed: this is what the
// ground reads instead.
using FTerraceMoved = TMap<FIntPoint, int16>;

// The outlines of the terraces in world cm. CellAt: a cell's level (TerraceNone outside every terrace); Cells: every cell
// with a terrace, in any order; OutMoved: the cells under the corners cut off.
TArray<FTerraceChain> VectorizeTerraces(TFunctionRef<int16(int32, int32)> CellAt, const TArray<FIntPoint>& Cells, const FTerraceVectorSettings& Settings = FTerraceVectorSettings(), FTerraceMoved* OutMoved = nullptr);

// How many corners of the outlines are sharper than Degrees on either side: within a stretch, and between stretches where they meet.
int32 CountSharpTerraceCorners(const TArray<FTerraceChain>& Chains, double Degrees = 89.5);
}
