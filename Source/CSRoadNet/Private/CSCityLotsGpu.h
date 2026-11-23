// The batch buildings' plots on the GPU (CityEditGpu C1, scheme one; the user's rulings of 2026-11-18 and 11-19, CityEditGpu_Plan.md 6.1).
//
// The base (the user's 底稿)
//  - Laid out once by CSCity::LayoutLots on the CPU, the whole network: at the first build, when the batch buildings come back on, when the
//    content goes (ACSRoadNetworkActor::DestroyContent), and when what the plots are made from changes: the lot settings (Lots, its Seed and
//    Vacancy too), the building tile size, the network's transform, the snapshot's terrain, the prefab data, whether the kit has a plinth.
//    The Rebuild button and every edit leave it as it is. Filled: every road with plots has them. A new road never grows plots of its own;
//    to have them, lay the base out again (switch Batch Buildings off and on, or change a lot setting).
//  - Its Place is the terrain's only (the snapshot's ground, the plinth's seat). Paths and terraces are not in it: the GPU sites every plot
//    against them as they are now (below), so a path or terrace taken away gives the plots back.
//  - Vacant plots are left out of it. It goes up once and stays on the GPU as it is (FLotsGpu::SetBase), with, for each plot, what its
//    columns met in the base (lo0, hi0) and a fingerprint of the obstacles round it: edits never change it (BaseForTest reads it back).
//
// Edits: only the plots near what changed are derived again, from the base against the obstacles as they are now (LotsDeriveCS, a thread
// group a plot), and stay on the GPU as the current set:
//  - Obstacles: every road with references, as its centre line sampled about 2 m apart (as LayoutLots takes Roads) and merged into stretches
//    as long as it keeps within 2 cm of straight, each stretch a box as wide as the road and half its setback each side and as far past its
//    ends (FLotsGpu::PutRoad, by the road's input key; kept on the GPU by slot, a hashed grid of 32 m cells, 512 x 512 buckets, rebuilt on the
//    GPU whenever a road comes or goes: count, scan, fill; each with its spline, the group the air blocks along it look past, CSCityAirLotsGpu.h);
//    every reserved plot grown by half a Gap (more than eight corners: its smallest box).
//    Paths are not obstacles: they only site plots.
//  - Affected: a plot whose obstacles over its strip (across it, from the deepest a plot can be and a setback in front of it to its back, in
//    its own frame) sum to the base's fingerprint is the base plot exactly. Otherwise its 16 columns (strips across it, s across the plot, t
//    back from its base front):
//    per column the first obstacle the column's ray meets in front (lo: where it ends; or, the front itself covered, where the chain of
//    obstacles over it ends) and the next one behind (hi).
//  - Projection: the front follows the obstacle in front: per column lo - lo0 (none in front in the base: lo plus half that road's setback,
//    so that the front keeps the whole setback from its kerb). The front stays straight: the most of its columns' (no column nearer its road
//    than in the base); a column with nothing in front within reach does not count (a road gone: the base's front). It comes forward no
//    further than the deepest a plot can be. Only the first obstacle a column's ray meets counts, so a plot never reaches past a road and
//    the two sides of a road each keep to their own kerb.
//  - Cutting: where an obstacle now comes nearer behind the front than in the base (hi < hi0) the plot is cut there; a column with no room
//    left (a road along it) is closed. The open columns in runs; a run is a plot: its front the most of its columns', its back the line
//    under every column's limit and the base's back with the most area at one of LayoutLots' 13 slants (-1.5 to 1.5, the same small
//    penalty for a slant): a rectangle or a trapezoid cut at the back (the shape fix), trimmed a column at a time while it is too small.
//    At most two from the front (the larger keeps the base plot's id, two at least a Gap apart) and one from behind the obstacle that cut
//    it (its front at that road's kerb and setback, facing it as the plot did). Narrower or shallower than the least size: left out.
//  - Unchanged in effect (front shift 0, nothing cut or closed): the base plot exactly, bit for bit. So a road taken away gives the base back.
//  - Site (CSCity::SiteLot's rule, on the GPU, every plot written): a path within LotPathClearance of the Width by Depth rectangle, or a
//    terrace's side through it, leaves it out; wholly on one terrace, it stands on its top (with a plinth seated level on it).
//  - Tile: the building tile its middle is in, worked out on the GPU from the network's frame (tiles of BuildingTileCm).
//  - Its pieces go into the current set (LotPieces a base plot) and, for the CPU, into a compact list of the plots asked for, read back
//    with the city's GPU writes (CSCityGpuWrite.h): nothing waits.
//
// Which building tiles to write (G3's table, CSCityGpuDirty.h; LotsTilePrintCS): a tile's two lanes are the pieces whose tile it is (all
// they hold) with the air blocks whose middle is in it (AddLotsAirPasses), and the field's facade cells (overhang, corner, building style)
// round each piece's and block's box, a cell more; each with the writes' seed (the kit and style kits, the meshes, their yaw, the air
// blocks' settings). The candidates are the tiles within LotsRadius of the base tiles
// derived again (a piece lands at most that far from its base plot's tile). Only terraces, paths, roads and settings move plots (the A3
// rule): a style, overhang or gap stroke derives the plots there again and they come out the same; only the field lane differs, so the
// tile's facade is written again and no plot changes, and nothing is laid out on the CPU.
//
// What the CPU still does per edit: keeps the roads' input keys and boxes (FCSRoadBuildingInputs, as before), samples the roads that came,
// packs their stretches (48 B each), turns the boxes of what changed into candidate tiles, lists the base plots in them, and starts the
// derive and the scan. When both have landed (in order): the plots that came back replace what it held of those base plots, the tiles the
// scan listed are written from them (their CPU plots, LotState->TileLots, thrown away and made again: the interaction data), a batch at
// most, nearest the camera first, each with the air blocks the scan listed for it (CityEditGpu C2), and the ground written once no tile is
// left. It hashes nothing, compares nothing and lays nothing out.
//
// Numbers (Palmsland: ~23 k plots, ~6.2 k roads): the base 128 B a plot and 144 B of its columns, the current set 3 x 112 B a plot, the
// stretches 48 B a slot (a straight road is one; 190 k at most, 2 m apart), the grid 1 MB of offsets and a few items a stretch: under 20 MB
// in all. A road drag derives the few hundred plots within reach (a thread group each, 16 of its threads a column each), reads back about
// 336 B a plot asked for, and scans the tiles round them. Not measured yet; nothing in it waits.
//
// Limits and pitfalls:
//  - At most LotsMaxObstacles obstacles over a plot's strip: past it, the plot stays as the base has it (counted, FLotsDerived::Overflows,
//    and logged).
//  - Float on the GPU: positions relative to Origin (a whole number of 64 m pages, so that terrace and field cells line up exactly);
//    the plots that come back are within about a millimetre of the CPU's doubles. The base itself is written from what came back too.
//  - The table is kept through a new base (only a new tile size resets it): a scan of every tile then writes only what changed. A derive or
//    scan of an older base lands on nothing; the tiles it listed are written again from the current plots.
#pragma once

#include "CoreMinimal.h"
#include "CSCityGpuDirty.h"
#include "CSCityLayout.h"

class FRDGBuilder;

namespace CSCity
{
class FTerraceFieldGpu;
class FFacadeFieldGpu;
class FLotsGpuData;
struct FLotsUpload;
struct FGroundPath;
struct FAirLotsPlan;

// What a base plot can come to (pieces), the columns a plot is worked in, the obstacles round one at most, and a building tile's lanes.
inline constexpr int32 LotPieces = 3;
inline constexpr int32 LotColumns = 16;
inline constexpr int32 LotsMaxObstacles = 256;
inline constexpr int32 LotsLanes = 2;
enum class ELotsLane : uint8 { Lots, Field };
// The obstacles' grid (the shader's LOTS_GRID_*): 32 m cells hashed into 512 x 512 buckets.
inline constexpr double LotsGridCellCm = 3200.0;

// What the derivation keeps to (cm), fixed with the base.
struct FLotsGpuSettings
{
	// A piece narrower or shallower (its shallow side) than these is left out.
	double MinWidth = 400.0;
	double MinDepth = 200.0;
	// Kept between two pieces of one base plot.
	double Gap = 200.0;
	// How far in front of its base front a plot's columns look for the road it faces: the deepest a plot can be and a setback.
	double FrontReach = 4300.0;
	// The deepest a plot can be (its front comes forward no further).
	double Deepest = 4000.0;
	// The width LayoutLots weighs a slanted back by (Frontage - Gap).
	double SlantWidth = 1400.0;
	bool bPlinth = false;
};

// Where the network's building tiles are: a world point to its tile, as ACSRoadNetworkActor's TileOf has it.
struct FLotsTileFrame
{
	// World cm; a whole number of 64 m pages.
	FVector2D Origin = FVector2D::ZeroVector;
	// The network's tile frame (cm) at Origin + (x, y): L0 + Lx x + Ly y.
	FVector2D L0 = FVector2D::ZeroVector;
	FVector2D Lx = FVector2D(1.0, 0.0);
	FVector2D Ly = FVector2D(0.0, 1.0);
	double TileCm = 25600.0;
	// How many tiles from its base plot's tile a piece can land.
	int32 Radius = 1;
};

// A plot as the GPU gave it back, and the building tile it is in (the GPU's word).
struct FLotPiece
{
	FLot Lot;
	FIntPoint Tile = FIntPoint::ZeroValue;
	// Its flags (the shader's LOTS_PIECE_*): bit 0 the base plot as it is, 1 on a terrace, 2 cut, 3 behind a cut, 4 too many obstacles.
	uint32 Flags = 0;
};

// A derive landed: the base plots asked for (their indices in the base), each with its pieces.
struct FLotsDerived
{
	uint32 BaseSerial = 0;
	TArray<int32> Lots;
	TArray<TArray<FLotPiece, TInlineAllocator<LotPieces>>> Pieces;
	// False: not read back (the pieces are then none: the caller keeps what it had).
	bool bRead = false;
	int32 Overflows = 0;
};

// What a scan's pass reads (the current set, the base's tile index, the field), as the game thread had it when the scan started.
struct FLotsPrintInputs
{
	TSharedPtr<FLotsGpuData> Data;
	TSharedPtr<FFacadeFieldGpu> Field;
	FIntPoint OriginFieldCell = FIntPoint::ZeroValue;
	int32 Radius = 1;
	uint64 LotsSeed = 0;
	uint64 FieldSeed = 0;
	// What the air blocks' passes take of the plots besides (CSCityAirLotsGpu.h): the frame, the settings, the reserved plots as the derives
	// keep from them (packed).
	FLotsTileFrame Frame;
	FLotsGpuSettings Settings;
	TArray<FUintVector4> Reserved;
};

// A road's line (world cm) as the plots' obstacles take it (PutRoad): stretches as long as it keeps within 2 cm of straight, each a box as
// wide as the road and half its setback each side and as far past its ends: its corners (relative to Origin) and (half the setback, flags 1,
// Group's two words), with the box round it.
void ForEachRoadStretch(TConstArrayView<FVector> Points, double HalfWidth, double Setback, uint64 Group, const FVector2D& Origin,
	TFunctionRef<void(const FUintVector4& Row0, const FUintVector4& Row1, const FUintVector4& Head, const FVector2D& RelMin, const FVector2D& RelMax)> Each);
// A polygon (world) grown by GrowBy as the plots' reserved rows have it (LOTS_RESERVED_STRIDE rows: the corners' count, then eight corners
// relative to Origin; past eight corners, the smallest box round it); false and nothing added for fewer than three corners.
bool PackPolygonRows(const FPolygon& Polygon, double GrowBy, const FVector2D& Origin, TArray<FUintVector4>& Out, FVector2D& OutRelMin, FVector2D& OutRelMax);
// The cells (LotsGridCellCm) a box relative to the origin takes, a bound: one more each way than its cells.
int32 LotsGridCells(const FVector2D& RelMin, const FVector2D& RelMax);

// One network's plots on the GPU (above). Game thread, but for what its commands do on the render thread.
class FLotsGpu
{
public:
	FLotsGpu(const FLotsTileFrame& Frame, const FLotsGpuSettings& Settings);
	~FLotsGpu();

	// The base: the plots, each with the base tile its middle is in (as the network's CPU TileOf has it). They go up with the next derive,
	// in order of their tiles; BaseLotsIn then lists them by tile.
	void SetBase(TArray<FLot>&& Lots, const TArray<FIntPoint>& Tiles);
	uint32 BaseSerial() const { return Serial; }
	int32 NumBaseLots() const { return NumLots; }
	// The base plots of a base tile (indices in the base).
	void BaseLotsIn(const FIntPoint& Tile, TArray<int32>& Out) const;
	// Every base tile with plots.
	void BaseTiles(TArray<FIntPoint>& Out) const;

	// The obstacles: a road (its input key; its centre line, world cm; its spline, which the air blocks along it look past) put, or put again,
	// or taken away; the reserved plots and the paths, all of them, each derive.
	void PutRoad(uint64 Key, TConstArrayView<FVector> Points, double HalfWidth, double Setback, uint64 Group);
	void RemoveRoad(uint64 Key);
	bool HasRoad(uint64 Key) const { return RoadSlots.Contains(Key); }
	void SetReserved(TConstArrayView<FPolygon> Plots);
	void SetPaths(TConstArrayView<FGroundPath> Paths);

	// Derives the base plots Lots (indices) again (bBase: the base pass, which also keeps each plot's columns and fingerprint: every plot,
	// once, right after SetBase), sited on Terraces (TerraceStep cm a level). What changed of the obstacles goes up first. Landed (game
	// thread) gets what came back; with no plots it is called before this returns.
	void Derive(TArray<int32>&& Lots, bool bBase, const TSharedPtr<FTerraceFieldGpu>& Terraces, double TerraceStep, TFunction<void(FLotsDerived&&)> Landed);

	// A scan's inputs (the tiles' pass, AddLotsPrintPass).
	FLotsPrintInputs PrintInputs(const TSharedPtr<FFacadeFieldGpu>& Field, uint64 LotsSeed, uint64 FieldSeed) const;

	// Tests: the base as the GPU holds it, read back (waits for the GPU): the plots in their base order.
	TArray<FLot> ReadBaseForTest() const;

	const FLotsTileFrame& GetFrame() const { return Frame; }
	const FLotsGpuSettings& GetSettings() const { return Settings; }

private:
	const FLotsTileFrame Frame;
	const FLotsGpuSettings Settings;
	const TSharedRef<FLotsGpuData> Data;
	// What the city's write pump counts a derive on its way by.
	const TSharedRef<FFacadeGpu> InFlight;
	uint32 Serial = 0;
	int32 NumLots = 0;
	// The base plots by tile: the first and how many, in base order.
	TMap<FIntPoint, FIntPoint> ByTile;
	// The stretches' slots by road, those let go, past the highest given, and the grid cells each slot's box takes (a bound).
	TMap<uint64, TArray<int32>> RoadSlots;
	TArray<int32> FreeSlots;
	int32 HighWater = 0;
	TArray<int32> SlotCells;
	int64 Cells = 0;
	// The reserved plots and the paths as the derives take them (packed).
	TArray<FUintVector4> ReservedRows;
	int32 NumReserved = 0;
	TArray<FUintVector4> PathRows;
	int32 NumPaths = 0;
	// What goes up with the next derive (CSCityLotsGpu.cpp).
	TSharedPtr<FLotsUpload> Pending;
	FLotsUpload& Next();
};

// Render thread, in a scan's graph (FGpuDirtyScanDesc::AddPass): the building tiles' fingerprints and payloads (the pieces in each).
void AddLotsPrintPass(FRDGBuilder& GraphBuilder, const FLotsPrintInputs& In, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers);

// Render thread, in a scan's graph before AddLotsPrintPass: the air blocks of the tiles scanned (CSCityAirLotsGpu.h) against the roads'
// stretches and the current set, summed into the tiles' fingerprints, their list read back with the scan's (Buffers.ExtraOut).
void AddLotsAirPasses(FRDGBuilder& GraphBuilder, const FLotsPrintInputs& In, const FAirLotsPlan& Plan, TConstArrayView<FGpuDirtyCandidate> Candidates,
	const FGpuDirtyPassBuffers& Buffers);
}
