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
//    in it. A plot's id is LotId(its piece's id, its slot, its side), a piece's id from its streamline and its place along it.
//  - Its plots' rows come first among the base's rows (the street layer's after them); its rows carry bit 1 of their word 19 and no room to
//    grow forward (CSCityLotsLayout.usf's give-way). The derive (CSCityLots.usf) only cuts them: what covers a front closes it, what lies
//    behind it cuts it there, nothing ever pulls a front forward; a piece's back takes LotsInterior's slants (0: a rectangle, the user's
//    terrace rule of no corner under 89.5 degrees); a piece under the least size goes. Roads, reserved plots and the street layer's pieces as
//    they now stand (a Gap round each: the street's plots come first, CSCityLotsGpu.h) cut them.
//  - The region: the cells of InteriorRegionCellCm within Lots.InteriorReach of the roads as they are when the base is laid out (0: the
//    snapshot's playable area, else the roads' box); a plot whose middle is off it is none.
// Off by default (Lots.bInterior) until the user settles how far it fills and what its buildings are (CityEditGpu_Plan.md 6.13, Q1).
#pragma once

#include "CoreMinimal.h"
#include "RenderGraphFwd.h"

namespace CSCity
{
struct FRoadLine;

// A streamline is cut into pieces of InteriorPieceSteps steps of InteriorStepCm (InteriorPiecePoints points), from the origin.
inline constexpr int32 InteriorPieceSteps = 64;
inline constexpr int32 InteriorPiecePoints = InteriorPieceSteps + 1;
inline constexpr double InteriorStepCm = 400.0;
inline constexpr double InteriorPieceCm = InteriorPieceSteps * InteriorStepCm;
// A piece's rows in the table the GPU reads (CSCityLotsInterior.usf's INTERIOR_TABLE_ROWS): (its line, its index along it, its first address,
// 0), (its id, its group).
inline constexpr int32 InteriorTableRows = 2;
// The region's cells (cm), relative to the origin.
inline constexpr double InteriorRegionCellCm = 6400.0;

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

// The interior layer as the layout takes it (FLotsLayoutInputs::Interior): the field that writes the pieces' points, the table of pieces
// (InteriorTableRows a piece), the region, each side's room (the same for every piece), the anchors' row (the front's offset off the line,
// the setback, the least slot width, the frontage), whether the points stand on the snapshot's terrain.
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
};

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
}
