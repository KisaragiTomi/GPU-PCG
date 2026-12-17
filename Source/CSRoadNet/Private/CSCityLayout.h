// The city layout's plain geometry, in the ground plane (UE centimetres, x/y, z up): convex polygons; the alleys
// laid out beforehand (a region split into blocks, keeping out of reserved plots) and cut back at the roads; and
// the plots as the CPU sees them: a plot and its id, how far an input reaches, its seat, its building's box and
// mesh, and the network's record of the tiles it wrote. The plots themselves are laid out and kept on the GPU
// (CSCityLotsLayoutGpu.h, CSCityLotsGpu.h), the CPU's own layout of them being gone. No engine state: the alley
// regions, the buildings placed by hand, the streets and the road networks feed it.
#pragma once

#include "CoreMinimal.h"

namespace CSCity
{
// Convex polygons run counter-clockwise seen from above.
using FPolygon = TArray<FVector2D>;

// Counter-clockwise; fewer than three distinct points give fewer.
FPolygon ConvexHull(TArray<FVector2D> Points);
// A convex polygon with its edges pushed out by Distance (mitred corners).
FPolygon Grow(const FPolygon& Polygon, double Distance);
bool Contains(const FPolygon& Polygon, const FVector2D& Point);
// Two convex polygons share area (separating axes).
bool Overlap(const FPolygon& A, const FPolygon& B);
// Segment AB enters the convex polygon.
bool SegmentHits(const FPolygon& Polygon, const FVector2D& A, const FVector2D& B);
// The parts of segment AB outside the convex polygon, in order from A.
TArray<TPair<FVector2D, FVector2D>> SegmentOutside(const FPolygon& Polygon, const FVector2D& A, const FVector2D& B);

struct FAlleyLayoutSettings
{
	// Blocks are split until no side is longer.
	double BlockSize = 9000.0;
	// No split leaves a block narrower than this.
	double MinBlockSize = 3500.0;
	// How far from the middle a split may fall (share of the block), and how far it may turn (degrees).
	double Jitter = 0.2;
	double TurnJitter = 8.0;
	// Alleys keep this far out of reserved plots: half their width and some.
	double Clearance = 600.0;
	// Alleys round the region's edge too (cut where they would cross a reserved plot).
	bool bBoundary = true;
	int32 Seed = 1;
};

struct FAlley
{
	FVector2D A;
	FVector2D B;
};

// The convex region cut into blocks by straight alleys: each block is split across its longer side
// until short enough; a split that would cross a reserved plot is tried at other places, and a block
// no split fits stays whole. The same region, plots and settings give the same alleys.
TArray<FAlley> LayoutAlleys(const FPolygon& Region, const TArray<FPolygon>& Reserved, const FAlleyLayoutSettings& Settings);

struct FLotSettings
{
	// Along the road per plot, of which Gap stays between neighbours.
	double Frontage = 1600.0;
	double Gap = 200.0;
	// From the road's edge to the plot, for roads that set none (FRoadLine::Setback).
	double Setback = 300.0;
	double MinDepth = 1000.0;
	double MaxDepth = 1800.0;
	double MinHeight = 600.0;
	double MaxHeight = 2400.0;
	// Plots in a block the roads close in run back to whatever stops them within FillDepth of their front (halfway to
	// the plots of another road, a road's clearance, a reserved plot), a Gap short, their back slanted to fit; plots
	// with nothing that near take MinDepth..MaxDepth. Near a corner or a road joining, a plot gives up the side of its
	// front that is not its own. A filled plot shallower than half MinDepth on a side, or narrower than 40% of its
	// slot, is left out. Without it, plots take MinDepth..MaxDepth and give way whole.
	bool bFill = true;
	double FillDepth = 4000.0;
	// A plot narrower or shallower than this (its Width by Depth rectangle) is left out: no slivers of building. 0: none is.
	double MinSize = 0.0;
	int32 Seed = 1;
};

// A road's centre line, sampled, with its half width (world cm).
struct FRoadLine
{
	// Plot ids derive from it: stable for the line's source (a spline's segment).
	uint64 Id = 0;
	// The road it is part of (a spline): a plot never makes way for its own road's other parts. 0: Id.
	uint64 Group = 0;
	TArray<FVector> Points;
	double HalfWidth = 0.0;
	// From its edge to the plots along it; negative: FLotSettings::Setback. Every plot keeps half of it from the road.
	double Setback = -1.0;
	// Along it per plot, Gap included; negative: FLotSettings::Frontage, which it never exceeds.
	double Frontage = -1.0;
	// It has plots along it: with FLotSettings::bFill, the plots of other roads stop halfway to them.
	bool bZoned = true;
	// As an anchor, the sides it has plots on: bit 0 to its right (looking along it from above, +Y right of +X), bit 1 to
	// its left.
	uint8 Sides = 3;
};

// The alleys with the stretches under the roads taken out: where an alley comes within a road's half
// width plus Reach of its centre line, the road at most HeightTolerance off Height there. A cut end goes
// onto the centre line of the road that cut it (both ends of a stretch crossing a road straight over at
// one point), unless that would meet the road flatter than 30 degrees: then it stops where the cover
// starts. Pieces shorter than MinLength are dropped.
TArray<FAlley> CutAlleys(const TArray<FAlley>& Alleys, const TArray<FRoadLine>& Roads, double Reach, double Height, double HeightTolerance, double MinLength);

struct FLot
{
	uint64 Id = 0;
	// Counter-clockwise, standing on Base: a rectangle, or with FLotSettings::bFill a trapezoid whose back is slanted.
	FPolygon Corners;
	double Base = 0.0;
	double Height = 0.0;
	// The middle of the Width by Depth rectangle on its front, which lies within Corners.
	FVector2D Centre = FVector2D::ZeroVector;
	// Towards the road it faces; its size along that road (the stretch of its slot it takes) and away from it (the
	// shallower side of a slanted plot).
	FVector2D Front = FVector2D::UnitX();
	double Width = 0.0;
	double Depth = 0.0;
	// The road's height at the two ends of the stretch of its front it takes, at the -X and +X ends of its building's frame
	// (FBlock::Front turned clockwise is +X), and how far its front stands from the road's edge.
	double FrontHeightStart = 0.0;
	double FrontHeightEnd = 0.0;
	double FrontRoom = 0.0;
	// How far the ground lies under its base, as a plane in the building's frame from the middle of the Width by Depth
	// rectangle: Drop + DropX * x + DropY * y (cm). None until it is seated (SeatLot).
	double Drop = 0.0;
	double DropX = 0.0;
	double DropY = 0.0;
	// CityBitmapLayout_Plan.md step 1 (CSCityLotCells.h): its drawn shape in its network's pool on the GPU, a base plot's, or the cut shape
	// the derive wrote for a piece; 0: none (its rectangle built whole).
	uint32 Cells = 0;
};

// Whether a plot is left empty: Vacancy of them are, drawn from its id.
bool LotVacant(const FLot& Lot, int32 Seed, double Vacancy);

// The road's height under a point of a plot's Width by Depth rectangle, going on past its ends: what the ground is taken to
// be where nothing else says.
double LotRoadHeight(const FLot& Lot, const FVector2D& Point);
// Seats a plot: its base at Base, and the ground under it the plane through Ground at the rectangle's corners. A building
// stands level whatever the road beside it does; what lies between its base and the ground is left to its plinth and
// platform (CSCityFacade.h).
void SeatLot(FLot& Lot, double Base, TFunctionRef<double(const FVector2D&)> Ground);

// splitmix64: what the plots' ids and draws come from (LotId, LotMesh, the alleys' jitter, the interior pieces, the layout's seed), so
// that the same inputs give the same city. The GPU's layout and interior draw the same in two 32-bit words (CSCityLotsCommon.ush's
// LotsMix64).
inline uint64 SplitMix64(uint64 X)
{
	X += 0x9E3779B97F4A7C15ull;
	X = (X ^ (X >> 30)) * 0xBF58476D1CE4E5B9ull;
	X = (X ^ (X >> 27)) * 0x94D049BB133111EBull;
	return X ^ (X >> 31);
}

// The id of the plot in slot Slot (from 0 at the anchor's start) on its right (bRight) or left: what the layout gives it
// (CSCityLotsLayoutGpu.h, on the GPU), so it depends only on its anchor line, side and slot. The streets' layouts, the parity's
// and the tests' runs only: the network's take a plot's id from its slot's middle (CityEditGpu wave 11 L, FLotsLayoutInputs'
// bCentreIds).
uint64 LotId(uint64 AnchorId, int32 Slot, bool bRight);

// How far past an input's bounds the centres of the plots it can change lie (cm). Every plot lies in its strip,
// Frontage - Gap wide, from its front back by the deepest a plot can be; LotStrip is the strip's diagonal. A plot
// depends on its anchor line, on the roads whose half width, setback and that depth reach its strip, on the reserved
// plots near it, and on the plots it gives way to (their strips within a few Gaps of its own) with what those depend
// on; nothing farther. So the layout (CSCityLotsLayoutGpu.h) run on the inputs whose bounds lie within reach of a window
// gives every plot centred in the window as a run on all of them does. Setback: the line's own, negative for the settings'.
double LotStrip(const FLotSettings& Settings);
double AnchorReach(const FLotSettings& Settings, double HalfWidth, double Setback = -1.0);
double RoadReach(const FLotSettings& Settings, double HalfWidth, double Setback = -1.0);
double ReservedReach(const FLotSettings& Settings);

// The batch buildings' tiles as the network has written them (CityEditGpu C1: the plots are the GPU's, CSCityLotsGpu.h; these are what came
// back): what the base was laid out from and whether its plots are back (until then no tile counts as written), the tiles the GPU found changed
// and not written yet, and the plots with a building on them, by tile: what the ground of a tile and its neighbours goes by. The network owns
// the persistent inputs and their reverse tile index.
struct FLotState
{
	uint64 Signature = 0;
	bool bValid = false;
	// CityEditGpu wave 12 D6a (CSCityLotsGpu.h, Projected): whether the base that landed is projected: a plot's corners the shape its edges
	// were cut or pushed to, its building the rectangle inscribed in it.
	bool bProjected = false;
	TSet<FIntPoint> Pending;
	TMap<FIntPoint, TArray<FLot>> TileLots;

	void Reset()
	{
		Signature = 0;
		bValid = false;
		bProjected = false;
		Pending.Reset();
		TileLots.Reset();
	}
};

// A box standing on the ground (world cm): the middle of its bottom, which way its front faces, and its size along the
// front (Width), back from it (Depth) and up (Height). Buildings are put together on it from a facade kit (CSCityFacade.h).
struct FBlock
{
	FVector Base = FVector::ZeroVector;
	FVector2D Front = FVector2D::UnitX();
	double Width = 0.0;
	double Depth = 0.0;
	double Height = 0.0;
};

// A plot's building as a box: the Width by Depth rectangle on its front, from its base up by its height.
FBlock LotBlock(const FLot& Lot);
// The smallest box around a convex footprint with a side along one of the footprint's, from Base up by Height; its front
// faces out of that side. Fewer than three corners: an empty box.
FBlock HullBlock(const FPolygon& Footprint, double Base, double Height);

// Which of Count meshes stands on a plot: drawn from its id, so an edit elsewhere leaves it as it was.
int32 LotMesh(const FLot& Lot, int32 Seed, int32 Count);

// A mesh on a plot as an instance's transform, the plot's Height aside: turned so that its front (Bounds is its
// local box; it faces FrontYaw degrees from +X towards +Y) faces the plot's road, shrunk as a whole until it
// fits the plot (never grown), its front on the plot's near edge, its bottom on Base. It stays within the plot.
FTransform LotInstance(const FLot& Lot, const FBox& Bounds, double FrontYaw);
}
