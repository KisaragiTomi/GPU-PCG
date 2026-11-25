// The batch buildings' plots on the GPU (CityEditGpu C1, scheme one; the user's rulings of 2026-11-18 and 11-19, CityEditGpu_Plan.md 6.1).
//
// The base (the user's 底稿)
//  - Laid out on the GPU (CityEditGpu wave 8 L8: CSCityLotsLayoutGpu.h, CSCity::LayoutLots' rule there), the whole network, from what the
//    network has then: its roads, anchors, streets' reserved plots and lot settings. At the first build, when the batch buildings come back
//    on, when the content goes (ACSRoadNetworkActor::DestroyContent), when what the plots are made from changes (the lot settings, Lots' Seed
//    and Vacancy too, the building tile size, the network's transform, the snapshot's terrain, the prefab data, whether the kit has a plinth),
//    and with the details panel's Rebuild button (ACSRoadNetworkActor::RebuildAndRelayout; the user's choice of 2026-11-23): the roads there
//    then are the base's from then on. A build (Rebuild() in C++ and Python, every edit) leaves it as it is: a road drawn since has no plots of
//    its own until the button lays the base out again; one of the base's taken away, its plots come forward as below.
//  - Its rows are the layout's candidate addresses (an anchor side's slot each, NumRows of them: room for the slots the building maps' sizes
//    can make), each its plot's or none, fixed for this FLotsGpu (BaseSerial, unique to it): nothing grows while roads are dragged or maps
//    painted. Vacant plots are none.
//  - Where the building maps change (the field's boxes), it is laid out there again on the GPU (Relayout; CityEditGpu wave 8 L8): from the
//    inputs it was laid out from and the maps as they are now, the anchor sides within reach of the boxes, every candidate giving way again;
//    the rows that come out otherwise are written in place, their columns kept again among the roads and the streets' reserved plots as they
//    were when it was laid out (R0: their copy), and listed back (LandLayout moves them between base tiles). Laying out all of it again would
//    give the same rows. The rows, BaseSerial and the current set's room stay as they are; the rows changed are derived again after it.
//  - Its Place is the terrain's only (the snapshot's ground, the plinth's seat). Paths and terraces are not in it: the GPU sites every plot
//    against them as they are now (below), so a path or terrace taken away gives the plots back.
//  - It stays on the GPU as it is, with, for each plot, what its columns met in the base (lo0, hi0) and a fingerprint of the obstacles round
//    it (the base pass, right after the layout, which reads back each row's base tile: BaseLotsIn, BaseTiles); edits never change it
//    (BaseForTest reads it back). Its plots' pieces come with the derive of every one of them after that.
//
// Edits: only the plots near what changed are derived again, from the base against the obstacles as they are now (LotsDeriveCS, a thread
// group a plot), and stay on the GPU as the current set:
//  - Obstacles: every road with references, as its centre line sampled about 2 m apart (as LayoutLots takes Roads) and merged into stretches
//    as long as it keeps within 2 cm of straight, each stretch a box as wide as the road and half its setback each side and as far past its
//    ends (FLotsGpu::PutRoad, by the road's input key; kept on the GPU by slot, a hashed grid of 32 m cells, 512 x 512 buckets, rebuilt on the
//    GPU whenever a road comes or goes: count, scan, fill; each with its spline, the group the air blocks along it look past, CSCityAirLotsGpu.h);
//    every reserved plot grown by half a Gap (more than eight corners: its smallest box), of its kind (ELotsReserved).
//    Paths are not obstacles: they only site plots.
//  - Reserved plots only cut (CityEditGpu wave 8 L8; the user's ruling of 2026-11-20 for buildings placed by hand): no plot's front faces one.
//    The projection below (the chain over a column's front, the first obstacle in front, the next one behind and what is behind a cut) is of
//    the roads alone; then a reserved plot over a column's front (as the piece now stands) closes the column, and one behind it cuts it there,
//    with nothing behind it (what lies past it faces no road). A street's reserved plots are in the base (it is laid out round them) and in the
//    base's fingerprint; a building's placed by hand are in neither: the base never changes with them, a plot they stand over is never the base's
//    as it is, and taking one away gives the base back. Within half a centimetre a reserved plot does not count (the base's plots end half a Gap
//    from a street's, which the rows are grown by).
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
//  - Cutting: where a road now comes nearer behind the front than in the base (hi < hi0) the plot is cut there; a column with no room
//    left (a road along it) is closed. The open columns in runs; a run is a plot: its front the most of its columns', its back the line
//    under every column's limit and the base's back with the most area at one of LayoutLots' 13 slants (-1.5 to 1.5, the same small
//    penalty for a slant): a rectangle or a trapezoid cut at the back (the shape fix), trimmed a column at a time while it is too small.
//    At most two from the front (the larger keeps the base plot's id, two at least a Gap apart) and one from behind the obstacle that cut
//    it (its front at that road's kerb and setback, facing it as the plot did). Narrower or shallower than the least size: left out.
//  - Unchanged in effect (front shift 0, nothing cut or closed): the base plot exactly, bit for bit. So a road taken away gives the base back.
//  - Site (CSCity::SiteLot's rule, on the GPU, every plot written): a path within LotPathClearance of the Width by Depth rectangle, or a
//    terrace's side through it, leaves it out; wholly on one terrace, it stands on its top (with a plinth seated level on it).
//  - Storeys (CityEditGpu wave 8 L8; the field's building maps, CSCityFieldBuildingMaps.h): every piece written, the base's as it is too, takes
//    its height from the storeys painted under it: of the 4 m cells whose middles lie in its Width by Depth rectangle, the count painted most
//    often (the smaller of two as often; the user's choice of 2026-11-23), times the kit's storey (LotsStoreyHeight; a style kit of another
//    storey rounds it to its own); none painted there: the height drawn for it. Only the height changes, so only the plot lane of the tiles
//    under a stroke changes and they are written again, their plots where they were (nothing else is laid out). A storey of another size
//    derives every base plot again.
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
// Numbers (Palmsland: ~23 k plots, ~6.2 k roads): a row (a candidate address; more rows than plots: room for the maps' slots) 128 B of base,
// 144 B of its columns, 3 x 112 B of the current set, and what a relayout reads (CSCityLotsLayoutGpu.h) 48 B of slot, 144 B of candidate and
// 16 B of registry; the stretches 48 B a slot (a straight road is one; 190 k at most, 2 m apart), the grid 1 MB of offsets and a few items a
// stretch, twice (R0); the layout's inputs and their grids besides. A road drag derives the few hundred plots within reach (a thread group
// each, 16 of its threads a column each), reads back about 336 B a plot asked for, and scans the tiles round them; a map stroke lays out again
// the sides within reach and reads back 16 B a row that changed. Not measured yet (Palmsland's total is to be measured on the machine);
// nothing in it waits.
//
// Limits and pitfalls:
//  - At most LotsMaxObstacles obstacles over a plot's strip: past it, the plot stays as the base has it (counted, FLotsDerived::Overflows,
//    and logged). So too past what the derive looks at (CSCityLots.usf's LOTS_MAX_*, the GPU rules of 2026-11-24): its strip's first 16
//    cells each way, a bucket's first 8192 items the grid holds, 65536 reserved plots. The first LotsMaxPaths paths (SetPaths, logged);
//    LotsMaxRadius tiles round a tile and a tile's first 65536 rows a fingerprint sums (past them a term of the cut; the radius logged). A
//    stretch is binned in 512 cells each way at most: every bucket of its rows, none lost. 1D dispatches wrap past 65535 groups.
//  - Float on the GPU: positions relative to Origin (a whole number of 64 m pages, so that terrace and field cells line up exactly);
//    the plots that come back are within about a millimetre of the CPU's doubles. The base itself is written from what came back too.
//  - The table is kept through a new base (only a new tile size resets it): a scan of every tile then writes only what changed. A derive or
//    scan of an older base lands on nothing; the tiles it listed are written again from the current plots.
#pragma once

#include "CoreMinimal.h"
#include "CSCityGpuDirty.h"
#include "CSCityLayout.h"
#include "CSCityLotsLayoutGpu.h"

class FRDGBuilder;

namespace CSCity
{
class FTerraceFieldGpu;
class FFacadeFieldGpu;
class FBuildingMapsGpu;
class FLotsGpuData;
struct FLotsUpload;
struct FGroundPath;
struct FAirLotsPlan;

// A reserved plot's kind (CityEditGpu wave 8 L8, at the top of this file): a street's (in the base, cut only) or a building's placed by hand
// (in no base, cut only). The shader's LOTS_RESERVED_* (the head row's y).
enum class ELotsReserved : uint8 { Street, Building };

// What a base plot can come to (pieces), the columns a plot is worked in, the obstacles round one at most, and a building tile's lanes.
inline constexpr int32 LotPieces = 3;
inline constexpr int32 LotColumns = 16;
inline constexpr int32 LotsMaxObstacles = 256;
// The paths the derive keeps a plot off at most, the tiles round a tile a fingerprint looks at (the shader's LOTS_MAX_PATHS, LOTS_MAX_RADIUS).
inline constexpr int32 LotsMaxPaths = 4096;
inline constexpr int32 LotsMaxRadius = 16;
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

// A new base back from the GPU (FLotsGpu::LayOut, Relist): the rows with a plot, each with its base tile (the GPU's word), and what the layout
// counted. Or part of it laid out again (FLotsGpu::Relayout, bPartial): the rows that came to have a plot or another one (Rows) and those left
// with none (Gone); bOverflow: more changed than its list had room for (LandLayout takes none of it, FLotsGpu::Relist reads every row back).
struct FLotsLaidOut
{
	uint32 BaseSerial = 0;
	// False: not read back (no row has a plot).
	bool bRead = false;
	bool bPartial = false;
	bool bOverflow = false;
	TArray<TPair<int32, FIntPoint>> Rows;
	TArray<int32> Gone;
	FLotsLayoutStats Stats;
};

// The current set as a render command takes it (FLotsGpu::CurrentSet, on the game thread): LotPieces pieces a row, each 7 uint4 as
// CSCityLots.usf's LotsWritePiece writes them (corners, middle and front, sizes, heights, drops and id, (tile, corners, flags)); a piece of no
// plot all 0. Origin: where its points are relative to.
struct FLotsCurrentSet
{
	FVector2D Origin = FVector2D::ZeroVector;
	TSharedPtr<FLotsGpuData> Data;

	// Render thread: the buffer and its rows (as many as it has room for, the rows written since all 0); false while there is none. Taken
	// afresh each time: a new base is a new buffer.
	bool Get(TRefCountPtr<FRDGPooledBuffer>& OutDerived, uint32& OutRows) const;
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
// A polygon (world) grown by GrowBy as the plots' reserved rows have it (LOTS_RESERVED_STRIDE rows: the corners' count and Kind (an
// ELotsReserved for the plots' rows), then eight corners relative to Origin; past eight corners, the smallest box round it); false and nothing
// added for fewer than three corners.
bool PackPolygonRows(const FPolygon& Polygon, double GrowBy, const FVector2D& Origin, TArray<FUintVector4>& Out, FVector2D& OutRelMin, FVector2D& OutRelMax, uint32 Kind = 0);
// The cells (LotsGridCellCm) a box relative to the origin takes, a bound: one more each way than its cells.
int32 LotsGridCells(const FVector2D& RelMin, const FVector2D& RelMax);

// One network's plots on the GPU (above). Game thread, but for what its commands do on the render thread.
class FLotsGpu
{
public:
	FLotsGpu(const FLotsTileFrame& Frame, const FLotsGpuSettings& Settings);
	~FLotsGpu();

	// The base laid out on the GPU from Inputs (CSCityLotsLayoutGpu.h, packed with room for the maps' slots; the roads and reserved plots put
	// first, which its base pass keeps each plot's columns among) and the building maps Maps (null: none painted): Inputs.NumAddresses rows,
	// each a plot or none, the rows by tile within TileRect (the base tiles the anchors' inputs reach, inclusive; a plot past it is listed under
	// the nearest edge tile). Once, right after this is made. Landed (game thread) gets each row's base tile; LandLayout then takes them in.
	void LayOut(const TSharedRef<FLotsLayoutInputs>& Inputs, const FIntRect& TileRect, const TSharedPtr<FBuildingMapsGpu>& Maps, TFunction<void(FLotsLaidOut&&)> Landed);
	// Laid out again where the building maps changed (at the top of this file): the anchor sides within reach of WorldBoxes (64 at most; more:
	// their union), from the inputs LayOut had and Maps as they are now. Room for RelayoutBound's rows changed. False, nothing started: no base
	// landed yet, or no rows. Landed (game thread) gets the rows that changed; LandLayout takes them in.
	bool Relayout(TConstArrayView<FBox2D> WorldBoxes, const TSharedPtr<FBuildingMapsGpu>& Maps, TFunction<void(FLotsLaidOut&&)> Landed);
	// The most rows a relayout over WorldBoxes can change: those of every anchor whose box, grown by three side reaches, meets one (its own
	// sides' and those that give way to them or they to).
	int32 RelayoutBound(TConstArrayView<FBox2D> WorldBoxes) const;
	// Every row's columns kept again among R0 and the whole registry read back (a relayout whose list ran out of room): lands as a layout.
	void Relist(TFunction<void(FLotsLaidOut&&)> Landed);
	// A layout's rows replace what was held; part of it laid out again moves the rows that changed between base tiles. False: nothing taken in
	// (another base's, not read, or a relayout's list overflowed: Relist).
	bool LandLayout(const FLotsLaidOut& Result);
	// A row's base tile (false: no plot).
	bool BaseTileOf(int32 Row, FIntPoint& Out) const;
	// A number of this FLotsGpu's alone, never 0 and never another's (a process-wide count): a new base is a new FLotsGpu.
	uint32 BaseSerial() const { return Serial; }
	// The rows (a candidate address each, fixed with the base: the current set has room for them) and those with a plot (once landed).
	int32 NumRows() const { return Rows; }
	int32 NumBaseLots() const { return NumLots; }
	// The rows with a plot of a base tile, every one of them, and every base tile with plots (once landed).
	void BaseLotsIn(const FIntPoint& Tile, TArray<int32>& Out) const;
	TArray<int32> BaseLots() const;
	void BaseTiles(TArray<FIntPoint>& Out) const;
	// Every base tile grown by as far as a piece can land from it (Frame.Radius tiles), in the world: where every piece is. None until landed.
	const FBox2D& BaseWorldBounds() const { return BaseBounds; }
	// The current set, to be read on the render thread (FLotsCurrentSet::Get).
	FLotsCurrentSet CurrentSet() const;

	// The obstacles: a road (its input key; its centre line, world cm; its spline, which the air blocks along it look past) put, or put again,
	// or taken away; the reserved plots (each of its kind) and the paths, all of them, each derive.
	void PutRoad(uint64 Key, TConstArrayView<FVector> Points, double HalfWidth, double Setback, uint64 Group);
	void RemoveRoad(uint64 Key);
	bool HasRoad(uint64 Key) const { return RoadSlots.Contains(Key); }
	void SetReserved(TConstArrayView<FPolygon> Plots, TConstArrayView<ELotsReserved> Kinds);
	void SetPaths(TConstArrayView<FGroundPath> Paths);

	// Derives the base plots Lots (rows) again (bBase: with the base pass, which also keeps each plot's columns and fingerprint; LayOut's
	// keeps them), sited on Terraces (TerraceStep cm a level), their heights from the storeys BuildingMaps give them (StoreyHeight cm a storey;
	// null: none painted). What changed of the obstacles goes up first. Landed (game thread) gets what came back; with no plots it is called
	// before this returns.
	void Derive(TArray<int32>&& Lots, bool bBase, const TSharedPtr<FTerraceFieldGpu>& Terraces, double TerraceStep, const TSharedPtr<FBuildingMapsGpu>& BuildingMaps,
		double StoreyHeight, TFunction<void(FLotsDerived&&)> Landed);

	// A scan's inputs (the tiles' pass, AddLotsPrintPass).
	FLotsPrintInputs PrintInputs(const TSharedPtr<FFacadeFieldGpu>& Field, uint64 LotsSeed, uint64 FieldSeed) const;

	// Tests: the base as the GPU holds it, read back (waits for the GPU): its plots by id.
	TArray<FLot> ReadBaseForTest() const;

	const FLotsTileFrame& GetFrame() const { return Frame; }
	const FLotsGpuSettings& GetSettings() const { return Settings; }

private:
	const FLotsTileFrame Frame;
	const FLotsGpuSettings Settings;
	const TSharedRef<FLotsGpuData> Data;
	// What the city's write pump counts a derive on its way by.
	const TSharedRef<FFacadeGpu> InFlight;
	const uint32 Serial;
	inline static uint32 LastSerial = 0;
	int32 Rows = 0;
	int32 NumLots = 0;
	// The rows with a plot by base tile, each row's (MIN_int32 both ways: none); the world's box round where their pieces can be.
	TMap<FIntPoint, TArray<int32>> ByTile;
	TArray<FIntPoint> RowTiles;
	FBox2D BaseBounds = FBox2D(ForceInit);
	void GrowBaseBounds(const FIntPoint& Tile);
	// What the base was laid out from, for laying parts of it out again: the inputs, the tiles its rows are listed by, the reserved plots then
	// (packed, as the base pass keeps the columns among them); whether its rows landed.
	TSharedPtr<FLotsLayoutInputs> LayoutInputs;
	FIntVector4 IndexRect = FIntVector4(0, 0, 1, 1);
	TArray<FUintVector4> BaseReserved;
	int32 NumBaseReserved = 0;
	bool bLanded = false;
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
