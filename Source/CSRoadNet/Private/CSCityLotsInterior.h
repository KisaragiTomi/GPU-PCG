// The batch buildings' interior layer (CityEditGpu wave 9 L8; the user's rulings of 2026-11-24 and 11-25, CityEditGpu_Plan.md 6.13: "generate a
// direction field any way for now"; "fill the interiors with buildings too, so the density maps take more easily"; "the map starts dense,
// the roads first cut the buildings they cover, an acute corner or too short an edge after the cut is mended as terraces are, a building cut
// too small goes").
//
// The plots along the roads (the street layer, CSCityLotsLayoutGpu.h) are joined by plots laid out along a direction field's streamlines,
// over a region round the roads, the block interiors and the ground under the roads included:
//  - The field is a source behind ICSCityInteriorField (the swap point: its source is to be settled; the placeholder is FWaveInteriorField).
//    The layout takes it as pieces of its streamlines, each piece an anchor of its own (a virtual one: a zero-wide road), so the street
//    layer's GPU layout (slots, candidates, give-way; the building maps) lays the interior out as it lays out roads' anchors: two rows a
//    streamline, back to back with the next streamline's a Gap apart where the claims meet halfway.
//  - The interior layer is a pure function of the field, the region, the lot settings and the building maps: no road, no reserved plot is
//    in it. A plot's id is its slot's middle's, as the street layer's (CityEditGpu wave 11 L; CSCityLotsLayoutGpu.h's bCentreIds), on a
//    layer of its own: the same wherever the roads go. A piece's id (from its streamline and its place along it) is LotId's anchor id
//    without that.
//  - Its plots' rows come first among the base's rows (the street layer's after them); its rows carry bit 1 of their word 19
//    (CSCityLotsLayout.usf's give-way). The derive (CSCityLots.usf) only cuts them: what covers a front closes it, what lies
//    behind it cuts it there, nothing ever pulls a front forward; a piece's back takes LotsInterior's slants (0: a rectangle, the user's
//    terrace rule of no corner under 89.5 degrees); a piece under the least size goes. Roads, reserved plots and the street layer's pieces as
//    they now stand (a Gap round each: the street's plots come first, CSCityLotsGpu.h) cut them.
//  - The region: the cells of InteriorRegionCellCm within Lots.InteriorReach of the roads as they are when the base is laid out (0: the
//    snapshot's playable area, else the roads' box); a plot whose middle is off it is none.
// Coupled (CSCity.LotsBaseDecoupled 0), only with Lots.bInterior, off by default. Decoupled, the default, it is the base over Base Area
// whatever that says (CSCityLotsGpu.h; the user's answers of 2026-12-08: the base's box, full facades, rectangles only).
//
// The facing layer (CityEditGpu wave 12 D3; CSCity.LotsFacingField, 1 by default since 2026-12-11; the user's answers 2, 3 and 11 of 2026-12-08): the interior
// layer laid out along the building maps' facing instead of the placeholder field, wherever there is an interior layer (decoupled, the base;
// coupled, with Lots.bInterior; with neither it changes nothing). FFacingInteriorLayout, CSCityLotsInterior.usf's InteriorFacingCS:
//  - The world's 256 m tiles (world aligned, InteriorFacingTileCm), each its own: a tile faces the 15 degree step (from the default facing,
//    Lots.FieldAngle + 90: what an unpainted cell faces, the answer 2) its own cells' facings come nearest, averaged as doubled angles (an axis),
//    then the way along it they lean. Its lines lie a spacing (InteriorDepth and a Gap) apart across that facing, from the world's origin, cut
//    into pieces of InteriorPieceCm along it from the world's origin too; the tile owns the pieces whose middles lie in it (one tile each, bit
//    for bit), and traces each from near its own middle through the field (the facings of the cells round each point, 11 x 11, as doubled
//    angles summed exactly in integers), 4 m steps by the midpoint rule. Nothing painted round a tile, or the field there within a degree of
//    the tile's facing (a byte's rounding: a tile painted all one way on its step): its lines straight on their seeds, exactly.
//  - A stroke changes only the plots near it (CityEditGpu wave 12 D7, the user's ruling of 2026-12-10): where the field runs a line straight
//    again it comes back onto its place as laid, half a step across a step at most, and is on it exactly from there; where the field faces
//    more than 60 degrees off the tile's facing, or a line strays past InteriorFacingMarginCm, it goes on straight back towards its place too,
//    those steps blocked (no plot on them: once the line stopped there, and its piece's every slot moved with its length). A piece's running
//    length and so its slots' pitch are the line's as laid, whatever bends it; its steps bent and blocked are marked after its points
//    (InteriorFacingPointStride), and its slots stay LayoutLots' split but where a stroke reaches (CSCityLotsLayout.usf's LayoutFacingSlots: a
//    slot over a bent step its width the line's there, over a blocked one unused; a run of slots with sizes painted cut afresh on the sizes'
//    lattices).
//  - One side a line (the answer 3): a line's plots stand on the side its tile faces from, fronts facing the way painted, InteriorDepth deep,
//    the next line's a Gap behind their backs: the line a road of no width they keep clear of, its steps whole (their fronts two thirds of a
//    Gap less a third of a centimetre off it, its clearance half that: the next line's clearance stops none of them short of the depth, and a
//    plot a bent line pushes back still stands a Gap from the plots behind it), claiming nothing. A candidate's virtual roads are its own
//    tile's lines; across tiles the give-way parts them.
//  - Ids: a piece's from its line and its place along it in the world and its tile's direction; a plot's its slot's middle's, as ever. A
//    stroke that leaves a tile's step as it was changes the ids of the lines it bends alone (the pieces whose points it reaches; plots whose
//    backs a bent line comes towards may come back shallower, their ids kept).
//  - Room: a tile has PerTile anchors (as many pieces as its middles can be, a line's spacing apart: at most 256), each one side's room; a
//    piece past them is none (counted as the layout's Cut).
//  - 「不建」 (the answer 11): the density map's no-build byte (CSCityFieldBuildingMaps.h) under a slot's band leaves it unused (this layer only).
//  - Nothing painted (CityEditGpu_Plan.md item 17, the user's ruling of 2026-12-14: 「没画的地方不铺」; decoupled only, FFacingInteriorLayout's
//    bPaintedOnly, CSCity.LotsBasePaintedOnly): a cell with nothing painted on any of the four maps under a slot's band leaves it unused, as
//    no-build does; with no maps, every slot. The base's box only bounds it from outside.
//  - Laid out again where the maps change (FLotsGpu::Reslot): the tiles whose lines read there are traced and their slots and candidates made
//    again, the rings round them whose plots can give way to theirs give way again (FacingRelayoutTiles); the rest stands as it was, the same
//    bits as laying all of it out again.
#pragma once

#include "CoreMinimal.h"
#include "CSCityGrid.h"
#include "RenderGraphFwd.h"

namespace CSCity
{
struct FRoadLine;
struct FBuildingMapsBinding;

// A streamline is cut into pieces of InteriorPieceSteps steps of InteriorStepCm (InteriorPiecePoints points), from the origin.
inline constexpr int32 InteriorPieceSteps = 64;
inline constexpr int32 InteriorPiecePoints = InteriorPieceSteps + 1;
inline constexpr double InteriorStepCm = 400.0;
inline constexpr double InteriorPieceCm = InteriorPieceSteps * InteriorStepCm;
// A piece's rows in the table the GPU reads (CSCityLotsInterior.usf's INTERIOR_TABLE_ROWS): (its line, its index along it, its first address,
// 0), (its id, its group).
inline constexpr int32 InteriorTableRows = 2;
// The region's cells (cm), relative to the origin: the city's pages (64 m, CSCityGrid.h).
inline constexpr double InteriorRegionCellCm = GridPageCm;
// CityEditGpu wave 12 D3, the facing layer (CSCityLotsInterior.usf's INTERIOR_* of InteriorFacingCS): its tiles (cm, world aligned); how far past
// its tile a line is traced; how far past it a tile reads the facing map (the margin, a step's midpoint, the 5 cells either way a point's field
// is summed over); its directions (15 degrees apart) and their axes; each direction's rows; a tile's anchors at most (its lines, a thread each).
inline constexpr double InteriorFacingTileCm = 25600.0;
inline constexpr double InteriorFacingMarginCm = 16000.0;
inline constexpr double InteriorFacingReadCm = InteriorFacingMarginCm + InteriorStepCm + 5.0 * 400.0;
inline constexpr int32 InteriorFacingDirections = 24;
inline constexpr int32 InteriorFacingAxes = InteriorFacingDirections / 2;
inline constexpr int32 InteriorFacingDirRows = 3;
inline constexpr uint32 InteriorFacingMaxPerTile = 256;
// CityEditGpu wave 12 D7: a facing anchor's rows of points (CSCityLotsInterior.usf's INTERIOR_FACING_STRIDE, CSCityLotsLayout.usf's
// LAYOUT_FACING_POINT_STRIDE): its piece's points, then its marks (the steps bent off the line as laid, those blocked, as uints).
inline constexpr int32 InteriorFacingPointStride = InteriorPiecePoints + 1;

// A piece of a streamline: an anchor of the interior layer. Its line and index (the field's), its id (the plots' ids come from it, never from
// a road) and group (its streamline: pieces of one streamline claim no ground from each other), the box round its points (relative to the
// origin).
struct FInteriorPiece
{
	int32 Line = 0;
	int32 Index = 0;
	uint64 Id = 0;
	uint64 Group = 0;
	FBox2D Box = FBox2D(ForceInit);
};

// The cells of InteriorRegionCellCm (relative to the origin) the interior layer is laid out over: Size of them each way from First, a bit
// a cell, row by row.
struct FInteriorRegion
{
	FIntPoint First = FIntPoint::ZeroValue;
	FIntPoint Size = FIntPoint::ZeroValue;
	TArray<uint32> Bits;

	bool IsEmpty() const { return Size.X <= 0 || Size.Y <= 0; }
	bool Contains(const FIntPoint& Cell) const;
	// Whether any of its cells under Box (relative to the origin) is set.
	bool Meets(const FBox2D& Box) const;
	// The box round its cells (relative to the origin).
	FBox2D Bounds() const;
	void Set(const FIntPoint& Cell);
};

// The region: every cell within Reach of the lines (world cm; a quarter cell more at most), relative to Origin; Box (relative): every cell under
// it.
FInteriorRegion InteriorRegionAround(TConstArrayView<FRoadLine> Lines, const FVector2D& Origin, double Reach);
FInteriorRegion InteriorRegionOver(const FBox2D& Box);

// The direction field the interior layer follows. Its plots follow pieces of its streamlines; how the streamlines are found is the source's.
class ICSCityInteriorField
{
public:
	virtual ~ICSCityInteriorField() = default;
	// What it is made from: another, and the interior layer is laid out anew.
	virtual uint64 Signature() const = 0;
	// The farthest apart two consecutive points of a piece can be (cm): what the layout's grid makes room for.
	virtual double MaxStep() const = 0;
	// Game thread: the pieces whose plots (Reach either side of them) can lie in Region, in the order their rows go.
	virtual void ListPieces(const FInteriorRegion& Region, double Reach, TArray<FInteriorPiece>& Out) const = 0;
	// Render thread: the x, y (relative to the origin) of each piece's InteriorPiecePoints points, the pieces as Table lists them (NumPieces
	// of them), into Points (InteriorPiecePoints a piece, in the table's order).
	virtual void AddPointsPass(FRDGBuilder& GraphBuilder, FRDGBufferSRVRef Table, uint32 NumPieces, FRDGBufferUAVRef Points) const = 0;
};

// The placeholder: parallel gentle waves, line k at s = (k + 1/2) Spacing - Wave sin(2 pi t / Wavelength + Phase), t along Angle (degrees,
// UE yaw: 0 +X, 90 +Y) from the origin, s across it; the phase drawn from Seed. Every line the same shape, Spacing apart along the normal; a
// piece's id and group from its line and index. A point a thread on the GPU, from the formula: nothing is traced.
class FWaveInteriorField final : public ICSCityInteriorField
{
public:
	FWaveInteriorField(double AngleDegrees, double Wave, double Wavelength, double Spacing, int32 Seed);
	virtual uint64 Signature() const override { return Hash; }
	virtual double MaxStep() const override;
	virtual void ListPieces(const FInteriorRegion& Region, double Reach, TArray<FInteriorPiece>& Out) const override;
	virtual void AddPointsPass(FRDGBuilder& GraphBuilder, FRDGBufferSRVRef Table, uint32 NumPieces, FRDGBufferUAVRef Points) const override;

private:
	FVector2D Along = FVector2D(1.0, 0.0);
	FVector2D Across = FVector2D(0.0, 1.0);
	double Spacing = 4000.0;
	double Wave = 0.0;
	double Wavelength = 80000.0;
	double Phase = 0.0;
	uint64 Hash = 0;
};

// CityEditGpu wave 12 D3: the facing layer as InteriorFacingCS takes it (PackFacingInteriorLayout). Its tiles in the order their anchors go (a
// tile's PerTile of them from its place times PerTile; each anchor one side's room of addresses from its index times that room).
struct FFacingInteriorLayout
{
	// A tile: its world tile x, y (InteriorFacingTileCm squares of the world), 0, 0; and its place, by its world tile.
	TArray<FIntVector4> Tiles;
	TMap<FIntPoint, int32> TileIndex;
	// Each direction's InteriorFacingDirRows rows (CSCityLotsInterior.usf's InteriorFacingDirs), the facing bytes' table (InteriorFacingBytes).
	TArray<FUintVector4> Dirs;
	TArray<FUintVector2> Bytes;
	// The world tile the origin lies in, and where in it (cm: a whole number of 64 m pages).
	FIntPoint OriginTile = FIntPoint::ZeroValue;
	FVector2f OriginRem = FVector2f(0.0f, 0.0f);
	// A tile's anchors; the lines' spacing (cm).
	uint32 PerTile = 0;
	float Spacing = 0.0f;
	// How far past a tile a change of the maps reaches its rows (cm: what its lines read, or what its slots read off them); the rings of tiles
	// round one whose plots can give way to its plots.
	double Reach = 0.0;
	int32 ResolveRings = 1;
	// CityEditGpu_Plan.md item 17 (CSCityLotsGpu.h, PaintedOnly): whether a slot over a building cell with nothing painted is unused, as over
	// the density map's no-build (CSCityLotsLayout.usf's LayoutPaintedOnly).
	bool bPaintedOnly = false;
};

// The interior layer as the layout takes it (FLotsLayoutInputs::Interior): the field that writes the pieces' points, the table of pieces
// (InteriorTableRows a piece), the region, each side's room (the same for every piece), the anchors' row (the front's offset off the line,
// the setback, the least slot width, the frontage), whether the points stand on the snapshot's terrain. CityEditGpu wave 12 D3: or the facing
// layer's (Facing; no field, no table), its anchors' one side's room.
struct FInteriorLayout
{
	TSharedPtr<const ICSCityInteriorField> Field;
	TArray<FUintVector4> Table;
	int32 NumPieces = 0;
	FInteriorRegion Region;
	uint32 Room = 0;
	FVector4f Anchor = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	float Gap = 0.0f;
	bool bTerrain = false;
	TSharedPtr<const FFacingInteriorLayout> Facing;
};

// CityEditGpu wave 12 D3: the facing layer's tiles and tables (PackFacingInteriorLayout, CSCityLotsLayoutGpu.h): the world's tiles whose
// squares grown by PlotReach meet Region (relative to Origin, a whole number of 64 m pages), by rows then columns, no more than MaxAddresses
// take at Room addresses an anchor (the tiles past them none: OutCut their anchors); unpainted facing Lots.FieldAngle + 90 (FieldAngle,
// degrees), its lines Spacing apart (cm). Reach and ResolveRings are the caller's.
TSharedRef<FFacingInteriorLayout> MakeFacingInteriorLayout(const FInteriorRegion& Region, const FVector2D& Origin, double FieldAngle, double Spacing, double PlotReach,
	uint32 Room, uint32 MaxAddresses, uint32& OutCut);

// CityEditGpu wave 12 D3: the facing layer's tiles a change of the maps over WorldBoxes (world cm) lays out again, by their places: those within
// Reach of a box (traced, their slots and candidates made again), then the others within ResolveRings of those (giving way again), then the
// others within twice that (their candidates read): OutList in that order, OutTraced and OutResolved its first two counts.
void FacingRelayoutTiles(const FFacingInteriorLayout& Facing, TConstArrayView<FBox2D> WorldBoxes, TArray<uint32>& OutList, uint32& OutTraced, uint32& OutResolved);

// What the interior anchors' ground is read from (the layout's terrain, CSCityLotsTerrain.ush).
struct FInteriorTerrainParams
{
	FRDGBufferSRVRef Playable = nullptr;
	FRDGBufferSRVRef World = nullptr;
	FVector4f PlayableOffsetSize = FVector4f(0.0f, 0.0f, 1.0f, 1.0f);
	FVector4f WorldOffsetSize = FVector4f(0.0f, 0.0f, 1.0f, 1.0f);
	FIntVector4 Dims = FIntVector4(1, 1, 1, 1);
	FVector2f HeightScaleOffset = FVector2f(0.0f, 0.0f);
	FVector4f ToUnity = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FVector4f ToUnity2 = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FVector4f WorldZ = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
};

// Render thread: the interior layer's anchors (CSCityLotsLayout.usf's anchor rows), its points and its segments, made on the GPU from its
// table (AddLotsLayoutPasses, for a layout whose inputs have Interior).
void AddInteriorAnchorPasses(FRDGBuilder& GraphBuilder, const FInteriorLayout& Interior, const FInteriorTerrainParams& Terrain, FRDGBufferRef Anchors, FRDGBufferRef Points,
	FRDGBufferRef Segments);

// CityEditGpu wave 12 D3, render thread: the facing layer's anchors and points (InteriorFacingCS) of the first NumListed tiles List names (their
// places in Interior.Facing's tiles) into Anchors and Points (laid out as AddInteriorAnchorPasses', a tile's after the last's), Serial in their
// A2.z; the facing read from Maps (OriginCell: the origin in 4 m cells); a piece past its tile's room counted in Stats (ELotsLayoutStat::Cut).
void AddInteriorFacingPass(FRDGBuilder& GraphBuilder, const FInteriorLayout& Interior, const FInteriorTerrainParams& Terrain, const FBuildingMapsBinding& Maps,
	const FIntPoint& OriginCell, FRDGBufferRef Anchors, FRDGBufferRef Points, FRDGBufferUAVRef Stats, FRDGBufferSRVRef List, uint32 NumListed, uint32 Serial);
}
