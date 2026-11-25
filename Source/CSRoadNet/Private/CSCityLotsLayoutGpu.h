// The batch buildings' base laid out on the GPU (CityEditGpu wave 8 L8; the user's rulings of 2026-11-06 and 11-23: the field's building maps,
// which the CPU never reads, lay the base out, so the GPU lays all of it out).
//
// CSCity::LayoutLots (CSCityLayout.cpp) in its two halves, neither of which depends on the order things are done in (CSCityLotsLayout.usf):
//  - Slots: each anchor side in N slots Pitch apart from the anchor's start (LayoutLots' split: with bFill as many whole slots as come nearest
//    its frontage, none when it is shorter than its least width and a Gap; else one every frontage), each a candidate address.
//  - Candidates, a thread group each, from its inputs alone: with bFill Fit (what of its front's first MinFill the roads' clearance, the other
//    roads' ground and the reserved plots take, the widest stretch left; the back at the drawn depth with room to FillDepth flat, else at the
//    slant of 13 with the most ground; Shrink against the roads and the reserved plots), else clear of every road and reserved plot or none;
//    Finish; its heights along the anchor; its least size; Place (the network's: on the snapshot's terrain no road more than 3 m off the
//    ground under it; with a plinth seated at the top of the road along its front; else half a metre into the ground); its priority.
//  - Give-way, a thread a candidate: the candidates drawn before it (priority, then id) that are in its way, as they were drawn (with bFill
//    nearer than a Gap, else overlapping); with bFill it comes forward a Gap short of all of them, else it goes. Then vacancy (LotVacant).
//  So the base is a pure function of its inputs: any part of it laid out again on its own comes out bit for bit as in the whole.
// The field's building maps in it (CSCityFieldBuildingMaps.h; the user's choices of 2026-11-23), read on the GPU alone; nothing painted, the
// layout is LayoutLots' as above:
//  - Size: an anchor side's slots by the sizes painted along it, 2 m in from its plots' fronts, a metre apart (each clamped to the least plot
//    and a Gap .. SizeCap; unpainted, the anchor's frontage): U, the integral of 1 / size, in N = round(U) equal shares (filled; none on an
//    anchor shorter than its least slot and a Gap; floor(U) where a share under one would leave a slot painted the least size narrower than
//    that, its plot then left out) or N = floor(U) whole units; a slot's depth drawn and scaled by its sizes to the frontage (the deepest a
//    plot can be at most). Each side its own. A side has room for as many slots as the least plot and a Gap fit along it (FLotsGpu's rows,
//    fixed with the base): sizes can never make more.
//  - Density, over a slot's front band (its length by MinDepth, 4 m cells, unpainted cells as all of it): the share of the slot its building
//    takes, at its middle (half the slot's least width at the least); the rest is left green.
//  - Facing, the painted directions over the front band summed (when they mostly agree): a plot facing that way more than another is drawn
//    before it wherever they meet (corners: the plot nearest the direction stands); and one facing it more than the plots of another road
//    facing that road (read at their front band) by 0.25 keeps that road's claim off, running back to FillDepth (the other gives way).
//  - Storeys: not the layout's (CSCityLotsGpu.h, the derive).
// Laid out again where the maps changed (FLotsGpu::Relayout): only the anchor sides a box reaches get their slots and candidates made again,
// every candidate gives way again, and only the rows that come out otherwise are written and listed; the base is the same function of the
// same inputs, so what a relayout gives is what laying out all of it again gives.
// The roads as LayoutLots takes them: each line's segments with the steps LayoutLots splits them in (worked out here in double), binned by
// box in a hashed grid of 32 m cells, the points made on the GPU; the reserved plots and the candidates likewise binned.
// Ids and draws are LayoutLots' exactly (splitmix64 in two 32-bit words). Positions are floats relative to Origin (a whole number of 64 m
// pages): within about half a centimetre of LayoutLots' doubles; a plot right on a threshold (two front stretches within 0.01 cm as wide, a
// slant's score, Place's 3 m) can go the other way. City.LotsLayoutGpuParity measures it.
// Limits, each counted (FLotsLayoutStats), the candidate then no plot: 2048 road segments and 32 reserved plots within reach of a slot,
// 512 front stretches taken, 32 rivals before it; a bucket's first 8192 items; a box's first 64 cells each way binned, 16 looked at (a
// query past them: no plot); a reserved plot of more than eight corners as its smallest box (CSCity::PackPolygonRows); 8192 size samples
// (8 km) an anchor side; 64 boxes a relayout (more: their union). Packed (counted as Cut): an anchor's first 4096 points, 8192 slots a side,
// 4M candidate addresses (the anchors past them packed none); the base tiles the rows are listed by 2048 each way (LotsIndexRectOf).
// Every loop and dispatch keeps to a constant (the GPU rules of 2026-11-24): 1D dispatches wrap past 65535 groups.
#pragma once

#include "CoreMinimal.h"
#include "CSCityLayout.h"
#include "RenderGraphFwd.h"
#include "RenderGraphResources.h"

namespace CSRoad
{
struct FSavedTerrain;
}

namespace CSCity
{
class FBuildingMapsGpu;

// How a layout's plots stand on the ground (the network's Place, ACSRoadNetworkActor::BuildBatchBuildings): the snapshot's terrain (none: the
// road's heights), the network's transform between the world and the terrain's space, a kit with a plinth.
struct FLotsLayoutPlace
{
	const CSRoad::FSavedTerrain* Terrain = nullptr;
	// Holds Terrain until the layout has run on the render thread (its maps may go up then).
	TSharedPtr<const void> KeepTerrain;
	FTransform NetworkToWorld = FTransform::Identity;
	bool bPlinth = false;
};

// What a layout counts (the shader's LAYOUT_STAT_*): the candidates that were plots, those left out at a limit, the plots it gave, the boxes
// binned or looked at in fewer cells than they take, the rows a relayout changed; what PackLotsLayout left out (Cut, FLotsLayoutInputs::Cut:
// no GPU pass writes it).
enum class ELotsLayoutStat : uint8
{
	Candidates,
	Segments,
	Taken,
	Kept,
	Before,
	Grid,
	Plots,
	Cells,
	Changed,
	Cut,
	Num
};

struct FLotsLayoutStats
{
	uint32 Counts[uint8(ELotsLayoutStat::Num)] = {};

	uint32 Get(ELotsLayoutStat Stat) const { return Counts[uint8(Stat)]; }
	// Left out at a limit (none in a sound layout): candidates, items not binned, what was not packed.
	uint32 Dropped() const
	{
		return Get(ELotsLayoutStat::Segments) + Get(ELotsLayoutStat::Taken) + Get(ELotsLayoutStat::Kept) + Get(ELotsLayoutStat::Before) + Get(ELotsLayoutStat::Grid)
			+ Get(ELotsLayoutStat::Cells) + Get(ELotsLayoutStat::Cut);
	}
};

// One layout's inputs as the passes take them: packed on the game thread, read on the render thread.
struct FLotsLayoutInputs
{
	FVector2D Origin = FVector2D::ZeroVector;
	// LAYOUT_ANCHOR_STRIDE rows an anchor; its points (relative to Origin; z; the length along it to there); LAYOUT_SEGMENT_STRIDE rows a road
	// segment; the reserved plots (PackPolygonRows).
	TArray<FUintVector4> Anchors;
	TArray<FVector4f> AnchorPoints;
	TArray<FUintVector4> Segments;
	TArray<FUintVector4> Reserved;
	uint32 NumAnchors = 0;
	uint32 NumSegments = 0;
	uint32 NumReserved = 0;
	// Two sides of every anchor's slots.
	uint32 NumAddresses = 0;
	// What was left out packing it (the layout's Cut stat): anchors' points past 4096, sides' slots past 8192, anchors past 4M addresses.
	uint32 Cut = 0;
	// Each anchor's box (relative to Origin), its first address and its room a side: what a relayout's rows can be (FLotsGpu::RelayoutBound).
	TArray<FBox2D> AnchorBoxes;
	// The grid cells each set of items takes at most (its items' room).
	int64 SegmentCells = 0;
	int64 ReservedCells = 0;
	int64 CandidateCells = 0;
	// The settings as the passes take them (CSCityLotsLayout.usf's LayoutSizes*, LayoutFlags).
	FVector4f Sizes0 = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FVector4f Sizes1 = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FVector4f Sizes2 = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	bool bFill = true;
	float KeptGrow = 0.0f;
	float RivalGrow = 0.0f;
	FUintVector2 Seed = FUintVector2(0u, 0u);
	uint32 SeedRaw = 0;
	bool bVacancy = false;
	FUintVector2 Vacancy = FUintVector2(0u, 0u);
	// The building maps' sizes as the slots take them: the narrowest and widest a size paints (cm); how far from an anchor its plots and what
	// they read lie (a relayout's boxes reach a side within it).
	float SizeLeast = 0.0f;
	float SizeCap = 0.0f;
	float SideReach = 0.0f;
	// Place.
	const CSRoad::FSavedTerrain* Terrain = nullptr;
	TSharedPtr<const void> KeepTerrain;
	bool bPlinth = false;
	FVector4f PlayableOffsetSize = FVector4f(0.0f, 0.0f, 1.0f, 1.0f);
	FVector4f WorldOffsetSize = FVector4f(0.0f, 0.0f, 1.0f, 1.0f);
	FIntVector4 TerrainDims = FIntVector4(1, 1, 1, 1);
	FVector2f HeightScaleOffset = FVector2f(0.0f, 0.0f);
	FVector4f ToUnity = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FVector4f ToUnity2 = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FVector4f WorldZ = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	// The building tiles the rows' plots are in (the network's tile frame as CSCityLotsGpu.cpp gives it the derive; none: one tile each way,
	// 256 m).
	FVector4f TileFrame = FVector4f(0.0f, 0.0f, 1.0f, 0.0f);
	FVector4f TileFrame2 = FVector4f(0.0f, 1.0f, 1.0f / 25600.0f, 0.0f);
};

// A layout packed: LayoutLots' inputs (Anchors, Roads, Reserved, Settings) with the network's Place, relative to Origin; with Vacancy above 0,
// LotVacant's plots left out. SlotRoom above 0: the narrowest size the building maps paint, and each anchor side has room for as many slots
// as fit along it that far apart (an anchor with room and no slot still packed); else room for its slots. SizeCap: the widest size painted.
TSharedRef<FLotsLayoutInputs> PackLotsLayout(const TArray<FRoadLine>& Anchors, const TArray<FRoadLine>& Roads, const TArray<FPolygon>& Reserved,
	const FLotSettings& Settings, double Vacancy, const FLotsLayoutPlace& Place, const FVector2D& Origin, double SlotRoom = 0.0, double SizeCap = 0.0);

// What a layout keeps on the GPU between laying it out and laying parts of it out again (FLotsGpu's; render thread): its inputs and their
// grids, the slots, each anchor side's flags, the candidates, each row's registry.
struct FLotsLayoutResident
{
	TRefCountPtr<FRDGPooledBuffer> Anchors;
	TRefCountPtr<FRDGPooledBuffer> AnchorPoints;
	TRefCountPtr<FRDGPooledBuffer> Segments;
	TRefCountPtr<FRDGPooledBuffer> SegmentOffsets;
	TRefCountPtr<FRDGPooledBuffer> SegmentItems;
	TRefCountPtr<FRDGPooledBuffer> Reserved;
	TRefCountPtr<FRDGPooledBuffer> ReservedOffsets;
	TRefCountPtr<FRDGPooledBuffer> ReservedItems;
	TRefCountPtr<FRDGPooledBuffer> Slots;
	TRefCountPtr<FRDGPooledBuffer> SideFlags;
	TRefCountPtr<FRDGPooledBuffer> Candidates;
	TRefCountPtr<FRDGPooledBuffer> Registry;
	uint32 SegmentCapacity = 1;
	uint32 ReservedCapacity = 1;
};

// Laying part of a layout out again: the boxes the maps changed in (relative to Origin: min, max; 64 at most), room for the rows that change.
struct FLotsRelayoutPass
{
	TArray<FVector4f> Boxes;
	uint32 ChangedCapacity = 1;
};

// The passes (render thread): every candidate address's plot as a base row (CSCityLotsGpu.cpp's layout; none: all 0) into Base (made when
// none is given: NumAddresses rows), each address's (has a plot, base tile) as a registry row, and the counts; with Maps, the building maps
// read. Resident: kept for laying out again (its buffers made and kept), or, with Relayout, what is laid out again: only the rows that changed
// written, each listed in Changed ((row, has a plot, tile)) and ChangedRows (the row alone), their count the Changed stat.
struct FLotsLayoutBuffers
{
	FRDGBufferRef Base = nullptr;
	FRDGBufferRef Registry = nullptr;
	FRDGBufferRef Stats = nullptr;
	FRDGBufferRef Changed = nullptr;
	FRDGBufferRef ChangedRows = nullptr;
};
FLotsLayoutBuffers AddLotsLayoutPasses(FRDGBuilder& GraphBuilder, const FLotsLayoutInputs& In, FRDGBufferRef Base = nullptr, const FBuildingMapsGpu* Maps = nullptr,
	FLotsLayoutResident* Resident = nullptr, const FLotsRelayoutPass* Relayout = nullptr);

// The rows with a plot by base tile (render thread): Order the rows, a tile's together; TileIndex a tile of Rect (its first tile, how many each
// way) where its rows start in Order and how many (a tile past Rect: the edge's).
struct FLotsOrderBuffers
{
	FRDGBufferRef Order = nullptr;
	FRDGBufferRef TileIndex = nullptr;
};
FLotsOrderBuffers AddLotsOrderPasses(FRDGBuilder& GraphBuilder, FRDGBufferRef Registry, uint32 Rows, const FIntVector4& Rect);

// The rectangle of base tiles the rows are listed by (its first tile, how many each way): one each way at least, LotsMaxIndexSide at most (the
// shader's LAYOUT_MAX_TILE_CELLS), what AddLotsOrderPasses and the tiles' fingerprints both take. A row past it lists at its edge.
inline constexpr int32 LotsMaxIndexSide = 2048;
FIntVector4 LotsIndexRectOf(const FIntVector4& Rect);

// A base row's plot back in the world (false for none).
bool LotFromBaseRow(const uint32* Words, const FVector2D& Origin, FLot& Out);

// A layout of its own (the parity test; a street's plots later): LayoutLots' plots, less the vacant ones, sorted by id, landed on the game
// thread with the city's GPU writes (CSMeshWrite::LandMeshWrites brings it on for tests). Its origin: the first anchor's first point, to a
// whole 64 m page.
void StartLotsLayoutRun(const TArray<FRoadLine>& Anchors, const TArray<FRoadLine>& Roads, const TArray<FPolygon>& Reserved, const FLotSettings& Settings,
	double Vacancy, const FLotsLayoutPlace& Place, TFunction<void(TArray<FLot>&&, const FLotsLayoutStats&)> Landed);
}
