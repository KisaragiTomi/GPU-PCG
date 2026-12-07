// The batch buildings' plots on the GPU (CityEditGpu C1, scheme one; the user's rulings of 2026-11-18 and 11-19, CityEditGpu_Plan.md 6.1).
//
// The base (the user's 底稿)
//  - Laid out on the GPU (CityEditGpu wave 8 L8: CSCityLotsLayoutGpu.h, CSCity::LayoutLots' rule there), the whole network, from what the
//    network has then: its roads, anchors, streets' reserved plots and lot settings. At the first build, when the batch buildings come back
//    on, when the content goes (ACSRoadNetworkActor::DestroyContent), when what the plots are made from changes (the lot settings, Lots' Seed
//    and Vacancy too, the building tile size, the network's transform, the snapshot's terrain, the prefab data, whether the kit has a plinth),
//    and with the details panel's Rebuild button (ACSRoadNetworkActor::RebuildAndRelayout; the user's choice of 2026-11-23): the roads there
//    then are the base's from then on. A build (Rebuild() in C++ and Python, every edit) leaves it as it is: a road drawn since has no plots of
//    its own until the street layer is laid out again (below) or the button lays the base out again; one of the base's taken away, its plots
//    come forward as below.
//  - Its rows are the layout's candidate addresses (an anchor side's slot each, NumRows of them: room for the slots the building maps' sizes
//    can make, and for anchors to come), each its plot's or none, fixed for this FLotsGpu (BaseSerial, unique to it): nothing grows while
//    roads are dragged or maps painted. Vacant plots are none.
//  - CityEditGpu wave 9 L8, the street layer laid out again in part (Reslot; the user's ruling of 2026-11-25: the roads that changed, both
//    sides): once a road edit settles, the street layer is packed afresh from the roads as they are now. The anchors that came (a road drawn,
//    moved or reshaped) are given rows and addresses of their own (free ones, else room left past those laid out) and slots, those that went
//    have their rows emptied (free from the reslot after). Every other side within reach of what changed since the street layer was last
//    packed (a road or a street's reserved plot that came or went, an anchor that came or went) keeps its rows and slots and has its
//    candidates laid out again among the roads as they are now: only its plots near the change take other shapes, and every row that can
//    change is then laid out among the roads its columns are kept among (R0, below; a candidate laid out among roads that changed since would
//    keep its columns among the new ones and stand over them uncut). Every candidate gives way again and only the rows that come out
//    otherwise are written. Farther anchors keep their candidates as they were. An anchor's plots keep their ids (LotId of its line, slot and
//    side): one moved has the same ids for the same slots. With no room left, the network lays the base out afresh.
//  - CityEditGpu wave 9 L8 (CSCityLotsInterior.h): with the interior layer, its rows come first, laid out on their own along a direction field
//    over the region round the roads (no road is in it); the derive only cuts its plots (FLotsGpuSettings' Interior*), never projects them.
//    The street layer's pieces cut them too, a Gap round each, as they stand once the same derive has done its street rows (those go first;
//    their pieces binned in a grid of their own between the two). A build derives again the interior rows round the street rows it derives
//    (ACSRoadNetworkActor's interior ring), so that every interior plot is cut by the street plots as they now stand.
//  - Where the building maps change (the field's boxes), it is laid out there again on the GPU (Reslot too; CityEditGpu wave 8 L8): from the
//    inputs it was laid out from last (the last reslot's packing, else the base's) and the maps as they are now, the anchor sides within reach
//    of the boxes, every candidate giving way again; the rows that come out otherwise are written in place, their columns kept again among the
//    roads and the streets' reserved plots as they were when the street layer was packed (R0: their copy), and listed back (LandLayout moves
//    them between base tiles). The rows, BaseSerial and the current set's room stay as they are; the rows changed are derived again after it.
//  - Its Place is the terrain's only (the snapshot's ground, the plinth's seat). Paths and terraces are not in it: the GPU sites every plot
//    against them as they are now (below), so a path or terrace taken away gives the plots back.
//  - It stays on the GPU as it is, with, for each plot, what its columns met in the base (lo0, hi0) and a fingerprint of the obstacles round
//    it (the base pass, right after the layout, which reads back each row's base tile: BaseLotsIn, BaseTiles); edits never change it
//    (BaseForTest reads it back). Its plots' pieces come with the derive of every one of them after that.
//
// Edits: only the plots near what changed are derived again, from the base against the obstacles as they are now (LotsDeriveCS, a thread
// group a plot), and stay on the GPU as the current set:
//  - Obstacles: the roads, from the network's road map (CityEditGpu P8, the user's rulings of 2026-12-03; CSRoadMapGpu.h; SetRoadSource,
//    FLotsRoadSource): every valid record, bridges and tunnels too (they still block plots), its centre curve (curve 0) as the map's chords
//    (the ground's and the terraces' chords, within 2 cm of the curve), each chord a box as far round it (across it and past its ends) as its
//    prefab's default half width and half its setback (the table by the map's prefab ids; a prefab the road assets do not know is no
//    obstacle, one past the table makes the plot too many to tell). A road the map does not hold (no composition) is none. A record is
//    looked for in the map's grid (32 m cells, 512 x 512 buckets) round the plot's strip grown by as far as a chord's box can reach past its
//    record's box (half as much again as the widest reach, and 8 cm), once (in the first cell its box shares with that). The base pass,
//    every derive and R0 (the map's records copied when the street layer is packed, with the grid the map had then) read the map alike, so
//    that a plot whose roads did not change is the base's exactly. NoteRoad keeps each road's box by its input key (what changed round it,
//    for the next reslot); the air blocks read the map too (CityEditGpu P8 step 3, CSCityAirLotsGpu.h). A prefab's entry of the table that
//    changed lays the base out afresh. Then every reserved plot grown by half a Gap (more than eight corners: its smallest box), of its kind
//    (ELotsReserved).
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
//  - Site (the rule every building on the ground keeps, CSCitySiteGpu.h; on the GPU, every plot written): a path within LotPathClearance of the
//    Width by Depth rectangle, or a terrace's side through it, leaves it out; wholly on one terrace, it stands on its top (with a plinth seated
//    level on it).
//  - Storeys (CityEditGpu wave 8 L8; the field's building maps, CSCityFieldBuildingMaps.h): every piece written, the base's as it is too, takes
//    its height from the storeys painted under it: of the 4 m cells whose middles lie in its Width by Depth rectangle, the count painted most
//    often (the smaller of two as often; the user's choice of 2026-11-23), times the kit's storey (LotsStoreyHeight; a style kit of another
//    storey rounds it to its own); none painted there: the height drawn for it. Only the height changes, so only the plot lane of the tiles
//    under a stroke changes and they are written again, their plots where they were (nothing else is laid out). A storey of another size
//    derives every base plot again.
//  - Tile: the building tile its middle is in, worked out on the GPU from the network's frame (FLotsTileFrame: squares of the world,
//    BuildingTileCm wide).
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
// What the CPU still does per edit: keeps the roads' input keys and boxes (FCSRoadBuildingInputs, as before), samples the roads that came
// (their boxes, NoteRoad), turns the boxes of what changed into candidate tiles, lists the base plots in them, and starts the derive and the
// scan. CityEditGpu P8 (the user, 2026-12-03: the buildings wait for the roads, no second scan after the map): a build that may change the
// roads starts them once its road map is written (CSRoadMapGpu.h: a build in tiles' batch stage, a whole build's replace, the splines making
// no road): what starts meanwhile (a new base's derive of every plot, a relayout's rows) is held and merged, the rows and tiles each once,
// and goes as one derive and one scan with the latest build's inputs. A build that fails before its map leaves them held for the next one
// that writes it; a new base drops them (its own derive covers every plot). The plots read their roads from that map (above, Obstacles), so
// a new base's layout waits too (made with its build, started when the map is written: its base pass and R0 read it); a build that comes
// while one waits lays the base out afresh from its own inputs (the one held never starts: the map it would read may not hold the roads it
// was packed from). Every build hands the plots its map and the prefabs' table, each prefab of the network given its id by the map first.
// The air blocks read the same map (step 3: the scan takes it with its inputs, FLotsPrintInputs::Roads).
// While they wait no reslot starts (it keeps the roads as R0) and the ground is not written (it follows the plots). A whole build that
// changes no road does not wait; a build in tiles that changes none comes to its batch stage at once. When both have landed (in order):
// the plots that came back replace what it held of those base plots, the tiles the scan listed are written from them (their CPU plots,
// LotState->TileLots, thrown away and made again: the interaction data), a batch at most, nearest the camera first, each with the air blocks
// the scan listed for it (CityEditGpu C2), and the ground written once no tile is left. It hashes nothing, compares nothing and lays
// nothing out.
//
// Numbers (Palmsland: ~23 k plots, ~6.2 k roads): a row (a candidate address; more rows than plots: room for the maps' slots) 128 B of base,
// 144 B of its columns, 3 x 112 B of the current set, and what a relayout reads (CSCityLotsLayoutGpu.h) 48 B of slot, 144 B of candidate and
// 16 B of registry; R0, a copy of the road map's records (784 B a road: Palmsland ~4.7 MB, copied at each packing) and the grid the map had
// then (~1-1.5 MB, held until the next packing); the layout's inputs and their grids besides. A road drag derives the few hundred plots
// within reach (a thread group each, 16 of its threads a column each), reads back about 336 B a plot asked for, and scans the tiles round
// them; a map stroke lays out again the sides within reach and reads back 16 B a row that changed. Measured on Palmsland (2026-12-07, the
// road map read against the stretches it replaced, three sessions each): R0 4.7 MB (the stretches, their grid and their R0 were 9.9 MB); a
// drag's build about 0.07 ms of derive on the GPU, the base pass 0.05 ms, the scan 0.02 ms, the map's write 0.01 ms (the stretches' upload
// and regrid, 0.6 ms a build, gone); a drag's latency the same (about 0.5 s); at load about 0.8 ms more of derive and base pass, once.
// Nothing in it blocks. An edit's derive and scan start once its road map is written (above): in tiles 1 to
// 3 frames after the edit (its detection's round trip), in a whole build once its geometry is back, at once when no road changed; a new
// base's layout too. A derive works out the chords of the few records round each plot itself (no table of them), the prefabs' table (16 B
// a prefab) going up with it (the air blocks' candidates work out the chords of the records round each block themselves).
//
// Limits and pitfalls:
//  - At most LotsMaxObstacles obstacles over a plot's strip: past it, the plot stays as the base has it (counted, FLotsDerived::Overflows,
//    and logged). So too past what the derive looks at (CSCityLots.usf's LOTS_MAX_*, the GPU rules of 2026-11-24): its strip's first 16
//    cells each way (and of an interior row's, a bucket's first 8192 items the street pieces' grid holds), 65536 reserved plots; the first
//    16 of the road map's cells each way round the strip grown by the reach, a bucket's first 8192 items the map's grid holds, a record's
//    prefab in the table. The first LotsMaxPaths paths (SetPaths, logged);
//    LotsMaxRadius tiles round a tile and a tile's first 65536 rows a fingerprint sums (past them a term of the cut; the radius logged). A
//    street piece is binned in 512 cells each way at most: every bucket of its rows, none lost. 1D dispatches wrap past 65535 groups.
//  - Float on the GPU: positions relative to Origin (a whole number of 64 m pages, so that terrace and field cells line up exactly);
//    the plots that come back are within about a millimetre of the CPU's doubles. The base itself is written from what came back too.
//  - The table is kept through a new base (only a new tile size resets it): a scan of every tile then writes only what changed. A derive or
//    scan of an older base lands on nothing; the tiles it listed are written again from the current plots.
#pragma once

#include "CoreMinimal.h"
#include "CSCityGpuDirty.h"
#include "CSCityLayout.h"
#include "CSCityLotsLayoutGpu.h"
#include "CSCityManualLots.h"

class FRDGBuilder;

namespace CSRoad
{
class FRoadMapGpuData;
}

namespace CSCity
{
class FTerraceFieldGpu;
class FFacadeFieldGpu;
class FBuildingMapsGpu;
class FLotsGpuData;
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
	// CityEditGpu wave 9 L8, an interior row's (CSCityLotsInterior.h): how far in front of its front its columns look (it never comes forward),
	// and the steepest its pieces' backs may slant (LayoutLots' slants are a quarter apart, 1.5 at most; 0: rectangles). The widest a street
	// plot can be along its road (the frontage, or the building maps' widest size): the street pieces that cut the interior's are binned with
	// room for it.
	double InteriorReach = 500.0;
	double InteriorSlant = 0.0;
	double Widest = 2400.0;
};

// Where the network's building tiles are: squares of the world from its origin, TileCm wide (CSCityGrid.h), a world point's tile
// floor(World / TileCm), as ACSRoadNetworkActor's TileOf has it.
struct FLotsTileFrame
{
	// World cm; a whole number of 64 m pages: what the GPU passes work relative to.
	FVector2D Origin = FVector2D::ZeroVector;
	double TileCm = 25600.0;
	// The tile Origin is in, and how far into it Origin lies (cm, each in [0, TileCm)): a point P relative to Origin is in tile
	// OriginTile + floor((P + OriginInTile) / TileCm), worked out in floats as exactly as P is small, however far Origin is from the world's.
	FIntPoint OriginTile = FIntPoint::ZeroValue;
	FVector2D OriginInTile = FVector2D::ZeroVector;
	// How many tiles from its base plot's tile a piece can land.
	int32 Radius = 1;

	// Origin and TileCm, and the tile Origin is in from them.
	void Place(const FVector2D& InOrigin, double InTileCm)
	{
		Origin = InOrigin;
		TileCm = FMath::Max(InTileCm, 1.0);
		OriginTile = TileOf(Origin);
		OriginInTile = Origin - FVector2D(OriginTile) * TileCm;
	}
	FIntPoint TileOf(const FVector2D& World) const { return FIntPoint(FMath::FloorToInt32(World.X / TileCm), FMath::FloorToInt32(World.Y / TileCm)); }
	// A tile's square of the world.
	FBox2D TileBox(const FIntPoint& Tile) const
	{
		const FVector2D Min = FVector2D(Tile) * TileCm;
		return FBox2D(Min, Min + FVector2D(TileCm));
	}
	// What the GPU passes take of it (the shaders' LotsTileFrame and LotsTileOrigin, LayoutTileFrame and LayoutTileOrigin, AirTileFrame and
	// AirTileOrigin): OriginInTile and 1 / TileCm, and OriginTile.
	FVector4f GpuFrame() const { return FVector4f(float(OriginInTile.X), float(OriginInTile.Y), float(1.0 / FMath::Max(TileCm, 1.0)), 0.0f); }
	FIntVector4 GpuOrigin() const { return FIntVector4(OriginTile.X, OriginTile.Y, 0, 0); }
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
// counted. Or part of it laid out again (FLotsGpu::Reslot, bPartial): the rows that came to have a plot or another one (Rows) and those left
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

// CityEditGpu P8: where the plots take their roads from (at the top of this file, Obstacles): the road map's records (CSRoadMapGpu.h), each
// road's centre curve as the map's chords; Clearance by the map's prefab id: x how far an obstacle's box reaches round its chord (half the
// prefab's default width and half its setback), y half its setback (in the obstacle's fingerprint, and what a front with none in front in the
// base keeps from it), z half its default width, w 1 for a prefab the road assets do not know (no obstacle; else 0); ReachMax the most of x.
// No map: no road.
struct FLotsRoadSource
{
	TSharedPtr<const CSRoad::FRoadMapGpuData> Map;
	TArray<FVector4f> Clearance;
	float ReachMax = 0.0f;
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
	// keep from them (packed), and the field's manual buildings after them (CityLotEdit: read on the GPU, CSCityManualLots.h).
	FLotsTileFrame Frame;
	FLotsGpuSettings Settings;
	TArray<FUintVector4> Reserved;
	TSharedPtr<FManualLotsGpu::FRender, ESPMode::ThreadSafe> Manual;
	// CityEditGpu P8 step 3: the roads' source as the scan started (FLotsGpu::SetRoadSource): the air blocks read its map.
	FLotsRoadSource Roads;
};

// A road's line (world cm) as a street's own run of air blocks takes it (StartAirLotsRun, CSCityAirLotsGpu.h): stretches as long as it keeps
// within 2 cm of straight, each a box as wide as the road and half its setback each side and as far past its ends: its corners (relative to
// Origin) and (half the setback, flags 1, Group's two words), with the box round it.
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

	// The base laid out on the GPU from Inputs (CSCityLotsLayoutGpu.h, packed with room for the maps' slots; the road source and reserved plots
	// set first, which its base pass keeps each plot's columns among) and the building maps Maps (null: none painted): Inputs.NumAddresses rows,
	// each a plot or none, the rows by tile within TileRect (the base tiles the anchors' inputs reach, inclusive; a plot past it is listed under
	// the nearest edge tile). Once, right after this is made. Landed (game thread) gets each row's base tile; LandLayout then takes them in.
	// CityEditGpu wave 9 L8: with Interior (PackInteriorLayout, CSCityLotsInterior.h), the interior layer's rows come first (its NumAddresses of
	// them: NumInteriorRows) and the street layer's after them, each laid out on its own into the one base. CityEditGpu P8: OutStart given, the
	// job is made now (with what goes up with it and what it is laid out from) and its start (its render command and the city's writes) handed
	// back for the caller to make (a base that reads the road map starts once the map has its build's roads).
	void LayOut(const TSharedRef<FLotsLayoutInputs>& Inputs, const TSharedPtr<FLotsLayoutInputs>& Interior, const FIntRect& TileRect, const TSharedPtr<FBuildingMapsGpu>& Maps,
		TFunction<void(FLotsLaidOut&&)> Landed, TFunction<void()>* OutStart = nullptr);
	// CityEditGpu wave 9 L8: the street layer as LayOut's Inputs was packed (PackLotsLayout's OutPlaces): each anchor's input key, line and place
	// in the order they were packed, PackedAddresses of the addresses they took (Inputs.NumAddresses has room past them for anchors to come), and
	// what they were packed with. What Reslot lays out again from. Right after LayOut.
	void SetStreetTable(TConstArrayView<uint64> Keys, TConstArrayView<FRoadLine> Lines, TConstArrayView<FLotsAnchorPlace> Places, uint32 PackedAddresses, const FLotSettings& LotSettings,
		double Vacancy, const FLotsLayoutPlace& Place, double SlotRoom, double SizeCap);
	// Laid out again in part (at the top of this file): CityEditGpu wave 9 L8, the anchors Came (their input keys and lines, a line a reference)
	// at rows and addresses of their own, those Gone (by key) emptied; where the building maps changed, the anchor sides within reach of
	// WorldBoxes (64 at most; more: their union) of both layers, from Maps as they are now. With Roads and Reserved (the streets' reserved plots:
	// what is there now; needed with Came or Gone), the street layer packed afresh, every street side within reach of what changed since it was
	// last packed laid out again too (R0 from then on); without, laid out from what it was laid out from last. Room for the rows that can
	// change. False, nothing started: no base landed yet, or nothing to lay out; bNoRoom: no room for Came (the caller lays the base out
	// afresh). Landed (game thread) gets the rows that changed; LandLayout takes them in.
	bool Reslot(TConstArrayView<uint64> CameKeys, TConstArrayView<FRoadLine> CameLines, TConstArrayView<uint64> Gone, const TArray<FRoadLine>* Roads, const TArray<FPolygon>* Reserved,
		TConstArrayView<FBox2D> WorldBoxes, const TSharedPtr<FBuildingMapsGpu>& Maps, TFunction<void(FLotsLaidOut&&)> Landed, bool& bNoRoom);
	// The most rows a relayout over WorldBoxes can change: those of every anchor whose box, grown by three side reaches, meets one (its own
	// sides' and those that give way to them or they to).
	int32 RelayoutBound(TConstArrayView<FBox2D> WorldBoxes) const;
	// Every street row's columns kept again among R0 and the reserved plots the street layer was packed with, and the whole registry read back
	// (a relayout whose list ran out of room): lands as a layout.
	void Relist(TFunction<void(FLotsLaidOut&&)> Landed);
	// A layout's rows replace what was held; part of it laid out again moves the rows that changed between base tiles. False: nothing taken in
	// (another base's, not read, or a relayout's list overflowed: Relist).
	bool LandLayout(const FLotsLaidOut& Result);
	// A row's base tile (false: no plot).
	bool BaseTileOf(int32 Row, FIntPoint& Out) const;
	// A number of this FLotsGpu's alone, never 0 and never another's (a process-wide count): a new base is a new FLotsGpu.
	uint32 BaseSerial() const { return Serial; }
	// The rows (a candidate address each, fixed with the base: the current set has room for them) and those with a plot (once landed); the
	// interior layer's rows, the first of them (CityEditGpu wave 9 L8).
	int32 NumRows() const { return Rows; }
	int32 NumBaseLots() const { return NumLots; }
	int32 NumInteriorRows() const { return InteriorRows; }
	// The rows with a plot of a base tile, every one of them, and every base tile with plots (once landed).
	void BaseLotsIn(const FIntPoint& Tile, TArray<int32>& Out) const;
	TArray<int32> BaseLots() const;
	void BaseTiles(TArray<FIntPoint>& Out) const;
	// Every base tile grown by as far as a piece can land from it (Frame.Radius tiles), in the world: where every piece is. None until landed.
	const FBox2D& BaseWorldBounds() const { return BaseBounds; }
	// The current set, to be read on the render thread (FLotsCurrentSet::Get).
	FLotsCurrentSet CurrentSet() const;
	// CityLotEdit: a count of the passes that may have written the current set (a layout, a reslot, a relist, a derive), each counted when it is
	// started: whoever reads the current set on the GPU after a change reads it again (the plots' handles, CSCityLotHandles.h).
	uint32 CurrentSerial() const { return CurrentWrites; }

	// The obstacles: a road (its input key; its centre line, world cm) noted, or noted again, or taken away: its box alone is kept (the roads
	// themselves come from the road map, SetRoadSource); the reserved plots (each of its kind) and the paths, all of them, each derive. Each
	// road and street's reserved plot that came or went is what changed round it for the next reslot (Reslot).
	void NoteRoad(uint64 Key, TConstArrayView<FVector> Points);
	void RemoveRoad(uint64 Key);
	void SetReserved(TConstArrayView<FPolygon> Plots, TConstArrayView<ELotsReserved> Kinds);
	void SetPaths(TConstArrayView<FGroundPath> Paths);
	// CityLotEdit: the field's manual buildings (CSCityManualLots.h; null: none), which every derive and the air blocks' passes read on the GPU as
	// reserved plots of buildings placed by hand, after those SetReserved packed (a pass turns the table's slots into their rows, grown by half a
	// Gap as PackPolygonRows grows the CPU's): nothing the CPU packs or hashes for them. What changed comes as the boxes the field tells
	// (ACSCityFieldActor::ManualLotsChanged, a FieldChanged's).
	void SetManual(const TSharedPtr<FManualLotsGpu>& InManual) { Manual = InManual; }
	// CityEditGpu P8: where the jobs started from now on take the roads from (FLotsRoadSource; every build sets it). A base's table only grows
	// (an entry that changed lays the base out afresh).
	void SetRoadSource(FLotsRoadSource&& Source);

	// Derives the base plots Lots (rows) again (bBase: with the base pass, which also keeps each plot's columns and fingerprint; LayOut's
	// keeps them), sited on Terraces (TerraceStep cm a level), their heights from the storeys BuildingMaps give them (StoreyHeight cm a storey;
	// null: none painted), among the obstacles as they are now. The street layer's rows first, then the interior layer's (cut by the
	// street pieces as they then stand); what comes back lists them in that order. Landed (game thread) gets what came back; with no plots it is
	// called before this returns.
	void Derive(TArray<int32>&& Lots, bool bBase, const TSharedPtr<FTerraceFieldGpu>& Terraces, double TerraceStep, const TSharedPtr<FBuildingMapsGpu>& BuildingMaps,
		double StoreyHeight, TFunction<void(FLotsDerived&&)> Landed);

	// A scan's inputs (the tiles' pass, AddLotsPrintPass).
	FLotsPrintInputs PrintInputs(const TSharedPtr<FFacadeFieldGpu>& Field, uint64 LotsSeed, uint64 FieldSeed) const;

	// Tests: the base as the GPU holds it, read back (waits for the GPU): the plots of its first RowsToRead rows (all of them by default), by id.
	TArray<FLot> ReadBaseForTest(int32 RowsToRead = MAX_int32) const;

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
	uint32 CurrentWrites = 0;
	int32 Rows = 0;
	int32 InteriorRows = 0;
	int32 NumLots = 0;
	// The rows with a plot by base tile, each row's (MIN_int32 both ways: none); the world's box round where their pieces can be.
	TMap<FIntPoint, TArray<int32>> ByTile;
	TArray<FIntPoint> RowTiles;
	FBox2D BaseBounds = FBox2D(ForceInit);
	void GrowBaseBounds(const FIntPoint& Tile);
	// What the base was laid out from last, for laying parts of it out again: the inputs (the street layer's and the interior layer's), the
	// tiles its rows are listed by, the reserved plots the street layer was last packed with (packed, as the base pass keeps the columns among
	// them, as R0 the roads); whether its rows landed.
	TSharedPtr<FLotsLayoutInputs> LayoutInputs;
	TSharedPtr<FLotsLayoutInputs> InteriorInputs;
	FIntVector4 IndexRect = FIntVector4(0, 0, 1, 1);
	TArray<FUintVector4> BaseReserved;
	int32 NumBaseReserved = 0;
	bool bLanded = false;
	// CityEditGpu wave 9 L8: the street layer's table (Reslot): each anchor by its input key (a line a reference: its line and place), the anchor
	// table's rows and the addresses free (first, count), the rows the last reslot emptied (free from the next), the rows in the table, the
	// addresses past those given, the addresses there are; what it is packed with; the last reslot's serial.
	struct FStreetAnchor
	{
		FRoadLine Line;
		FLotsAnchorPlace Place;
	};
	TMap<uint64, TArray<FStreetAnchor>> StreetAnchors;
	TArray<int32> FreeStreetRows;
	TArray<FUintVector2> FreeStreetAddresses;
	TArray<FLotsAnchorPlace> EmptiedStreet;
	int32 NumStreetRows = 0;
	uint32 StreetAddressHigh = 0;
	uint32 StreetRoom = 0;
	FLotSettings StreetSettings;
	double StreetVacancy = 0.0;
	FLotsLayoutPlace StreetPlace;
	double StreetSlotRoom = 0.0;
	double StreetSizeCap = 0.0;
	uint32 ReslotSerial = 0;
	// CityEditGpu wave 9 L8: what changed since the street layer was last packed (world boxes; past 64, the box round them all), for the next
	// reslot to lay out again round: each road noted or taken away (each road's box by input key) and each street's reserved plot that came or
	// went (the streets' as last set: each one's corners' hash, sorted, and box).
	TArray<FBox2D> ChangedSincePack;
	TMap<uint64, FBox2D> RoadBoxes;
	TArray<TPair<uint64, FBox2D>> StreetReserved;
	void NoteChanged(const FBox2D& Box);
	// The reserved plots and the paths as the derives take them (packed); the field's manual buildings (SetManual).
	TArray<FUintVector4> ReservedRows;
	int32 NumReserved = 0;
	TSharedPtr<FManualLotsGpu> Manual;
	TArray<FUintVector4> PathRows;
	int32 NumPaths = 0;
	// CityEditGpu P8: the roads' source (SetRoadSource).
	FLotsRoadSource RoadSource;
};

// Render thread, in a scan's graph (FGpuDirtyScanDesc::AddPass): the building tiles' fingerprints and payloads (the pieces in each).
void AddLotsPrintPass(FRDGBuilder& GraphBuilder, const FLotsPrintInputs& In, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers);

// Render thread, in a scan's graph before AddLotsPrintPass: the air blocks of the tiles scanned (CSCityAirLotsGpu.h) against the roads (In.Roads'
// road map, CityEditGpu P8 step 3) and the current set, summed into the tiles' fingerprints, their list read back with the scan's
// (Buffers.ExtraOut).
void AddLotsAirPasses(FRDGBuilder& GraphBuilder, const FLotsPrintInputs& In, const FAirLotsPlan& Plan, TConstArrayView<FGpuDirtyCandidate> Candidates,
	const FGpuDirtyPassBuffers& Buffers);
}
