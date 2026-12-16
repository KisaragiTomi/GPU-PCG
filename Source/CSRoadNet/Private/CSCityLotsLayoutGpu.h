// The batch buildings' base laid out on the GPU (CityEditGpu wave 8 L8; the user's rulings of 2026-11-06 and 11-23: the field's building maps,
// which the CPU never reads, lay the base out, so the GPU lays all of it out).
//
// CSCity::LayoutLots, the CPU's layout this took the place of (CityEditGpu wave 9 L8: gone; what it gave on City.LotsLayoutGpuParity's cases
// is frozen in Tests/Data/LotsLayoutCpuGolden.json, which the GPU is held to, but for the plots on the reserved plots' half-Gap tie, which
// are the GPU's since the slack below; "LayoutLots" below is its rule), in its two halves, neither of which depends on the order things are
// done in (CSCityLotsLayout.usf):
//  - Slots: each anchor side in N slots Pitch apart from the anchor's start (LayoutLots' split: with bFill as many whole slots as come nearest
//    its frontage, none when it is shorter than its least width and a Gap; else one every frontage), each a candidate address.
//  - Candidates, a thread group each, from its inputs alone: with bFill Fit (what of its front's first MinFill the roads' clearance, the other
//    roads' ground and the reserved plots take, the widest stretch left; the back at the drawn depth with room to FillDepth flat, else at the
//    slant of 13 with the most ground; Shrink against the roads and the reserved plots, half a Gap from these less a quarter of a centimetre:
//    CityEditGpu wave 11 L, the user's ruling of 2026-12-07, LAYOUT_RESERVED_SLACK), else clear of every road and reserved plot or none;
//    Finish; its heights along the anchor; its least size; Place (the network's: on the snapshot's terrain no road more than 3 m off the
//    ground under it; with a plinth seated at the top of the road along its front; else half a metre into the ground); its priority.
//  - Give-way, a thread a candidate: the candidates drawn before it (priority, then id, then the lower address: CityEditGpu wave 11 L, two
//    plots of one id are a road's drawn twice over, and one of them stands) that are in its way, as they were drawn (with bFill nearer than a
//    Gap, else overlapping); with bFill it comes forward a Gap short of all of them, else it goes. Then vacancy (LotVacant).
//  So the base is a pure function of its inputs: any part of it laid out again on its own comes out bit for bit as in the whole.
// The field's building maps in it (CSCityFieldBuildingMaps.h; the user's choices of 2026-11-23), read on the GPU alone; nothing painted, the
// layout is LayoutLots' as above:
//  - Size: an anchor side's slots by the sizes painted along it, 2 m in from its plots' fronts, a metre apart (each clamped to the least plot
//    and a Gap .. SizeCap; unpainted, the anchor's frontage): U, the integral of 1 / size, in N = round(U) equal shares (filled; none on an
//    anchor shorter than its least slot and a Gap; ceil(U) where a share over one would stretch a slot where the most is painted past SizeCap,
//    CityEditGpu wave 12 D, the user's ruling of 2026-12-07; floor(U) where a share under one would leave a slot painted the least size
//    narrower than that, its plot then left out, which wins where the two meet, a slot's building then no wider than SizeCap less a Gap) or
//    N = floor(U) whole units; a slot's depth drawn and scaled by its sizes to the frontage (the deepest a plot can be at most; scaled down,
//    no shallower than DepthFloor, or than it was drawn if that is less). Each side its own. A side has room for as many slots as the least
//    plot and a Gap fit along it (FLotsGpu's rows, fixed with the base): sizes can never make more. The network's least plot (CityEditGpu
//    wave 11 L, the user's ruling of 2026-12-07; ACSRoadNetworkActor::BuildBatchBuildings): its MinWidth, 4 m and three of the widest bay of
//    its kits (its kit's and its style kits'; none with meshes) at least, its DepthFloor a centimetre more. A slot a size is painted over
//    holds its plot to that least plot (SizedLeast; CityEditGpu wave 12 D) where the slot's least width and MinFill ask more.
//    The facing layer (CityEditGpu wave 12 D7, the user's ruling of 2026-12-10: a stroke changes only the plots near it, the rest of its row
//    bit for bit; CSCityLotsLayout.usf's LayoutFacingSlots) keeps LayoutLots' split but where sizes are painted: a run of its slots with a
//    size painted over each is cut afresh, each cut the first at the least plot and a Gap (SizeLeast) past the one before or more that falls
//    on a whole number of the size painted there from the anchor's start (unpainted: of its pitch); what is left at the run's end under that
//    joins the slot before it; a slot then split evenly into the nearest whole number of its mean size, none past SizeCap where none comes
//    under the least. Its slots past its own take the spare addresses its slots keep (an even share each of the side's room). A size
//    painted alike cuts a row alike however the strokes went; nothing past the run (at most a slot each side of the metres painted) moves.
//  - Density, over a slot's front band (its length by MinDepth, 4 m cells, unpainted cells as all of it): the share of the slot its building
//    takes, at its middle (half the slot's least width at the least); the rest is left green.
//  - Facing, the painted directions over the front band summed (when they mostly agree): a plot facing that way more than another is drawn
//    before it wherever they meet (corners: the plot nearest the direction stands); and one facing it more than the plots of another road
//    facing that road (read at their front band) by 0.25 keeps that road's claim off, running back to FillDepth (the other gives way).
//  - Storeys: not the layout's (CSCityLotsGpu.h, the derive).
// Laid out again where the maps changed (FLotsGpu::Reslot): only the anchor sides a box reaches get their slots and candidates made again,
// every candidate gives way again, and only the rows that come out otherwise are written and listed; the base is the same function of the
// same inputs, so what a relayout gives is what laying out all of it again gives.
// The roads as LayoutLots takes them: each line's segments with the steps LayoutLots splits them in (worked out here in double), binned by
// box in a hashed grid of 32 m cells, the points made on the GPU; the reserved plots and the candidates likewise binned. A street's
// (CityEditGpu wave 13 C13, FLotsLayoutRoadMap): read from the road map instead, each road near a candidate made into points on the GPU at the
// steps the network's CPU sampled its centre curve in (the map's deck row), each pair of them a segment as above (in floats, the map's frame).
// Draws are LayoutLots' exactly (splitmix64 in two 32-bit words), and so are ids from an anchor, slot and side (CSCity::LotId: the streets',
// the parity's and the tests' runs). The network's layouts take a plot's id from its slot's middle instead (bCentreIds; CityEditGpu wave 11
// L, the user's ruling of 2026-12-07): the world's LotsIdCellCm cell it lies in, the eighth its side faces, its layer; so a plot keeps its
// id, and its looks, whatever its road is named, while its middle stays put. Positions are floats relative to Origin (a whole number of 64 m
// pages): within about half a centimetre of LayoutLots' doubles; a plot right on a threshold (two front stretches within 0.01 cm as wide, a
// slant's score, Place's 3 m) can go the other way. City.LotsLayoutGpuParity measures it.
// Limits, each counted (FLotsLayoutStats), the candidate then no plot: 2048 road segments and 32 reserved plots within reach of a slot,
// 1024 front stretches taken (CityEditGpu wave 12 D7, the user's words of 2026-12-10: and listed in runs, a thread's points' that meet one
// stretch, none wholly off the slot; the most a candidate listed counted, MostTaken), 32 rivals before it; a bucket's first 8192 items; a
// box's first 64 cells each way binned, 16 looked at (a query past them: no plot); a reserved plot of more than eight corners as its
// smallest box (CSCity::PackPolygonRows); 8192 size samples (8 km) an anchor side; 64 boxes a relayout (more: their union). Packed (counted
// as Cut): an anchor's first 4096 points, 8192 slots a side, 4M candidate addresses (the anchors past them packed none); the base tiles the
// rows are listed by 2048 each way (LotsIndexRectOf).
// Every loop and dispatch keeps to a constant (the GPU rules of 2026-11-24): 1D dispatches wrap past 65535 groups.
// CityEditGpu wave 12 D3 (CSCity.LotsFacingField; CSCityLotsInterior.h has the facing layer's rules): the interior layer laid out along the
// facing map (PackFacingInteriorLayout). Its anchors come a tile's in a row, each with one side; the passes (their LAYOUT_FACING 1
// permutations) work only the tiles a list names: laid out afresh, every tile; laid out again, the tiles the maps' boxes reach traced, their
// slots and candidates made, the tiles round them giving way again (FLotsRelayoutPass's Facing*). A candidate's roads are its own tile's
// lines, kept clear of (no road segment, no claim); a slot whose front band holds the density map's no-build byte is unused.
#pragma once

#include "CoreMinimal.h"
#include "CSCityLayout.h"
#include "RenderGraphFwd.h"
#include "RenderGraphResources.h"

namespace CSRoad
{
struct FSavedTerrain;
class FRoadMapGpuData;
}

namespace CSCity
{
class FBuildingMapsGpu;
class ICSCityInteriorField;
struct FInteriorLayout;
struct FInteriorRegion;

// CityEditGpu wave 13 C13: the roads a street's layout reads from its network's road map (CSRoadMapGpu.h; CSCityLotsLayout.usf's
// LAYOUT_ROAD_MAP 1) in place of road lines, as the network gives them once its map is ready (ACSRoadNetworkActor::PlotRoads): the map (null:
// no road), and two tables by the map's prefab ids, filled alike (ACSRoadNetworkActor's CSRoadNetworkActor_FillRoadTables): Prefabs, the
// layout's (x the prefab's default half width, y its plot setback, cm; z 1 where its roads have plots; w 1 for a prefab the road assets do
// not know), and Clearance, the batch plots' (CSCityLotsGpu.h's FLotsRoadSource), which a street's air blocks read as the network's do.
struct FLotsLayoutRoadMap
{
	TSharedPtr<const CSRoad::FRoadMapGpuData> Map;
	TArray<FVector4f> Prefabs;
	TArray<FVector4f> Clearance;
};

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

// CityEditGpu wave 12 D1 (CSCityLotsGpu.h, Seat): the ground as the derive seats its pieces on it (CSCityLotsTerrain.ush's parameters): a Place's
// terrain (none: the network's plane) and its terms from a point relative to Origin to the terrain's space and back to the world's z, as a
// layout packed with it has them (and on the plane where there is no terrain, as the interior layer's anchors take it).
struct FLotsGroundPlace
{
	const CSRoad::FSavedTerrain* Terrain = nullptr;
	// Holds Terrain until the derive has run on the render thread.
	TSharedPtr<const void> KeepTerrain;
	FVector4f PlayableOffsetSize = FVector4f(0.0f, 0.0f, 1.0f, 1.0f);
	FVector4f WorldOffsetSize = FVector4f(0.0f, 0.0f, 1.0f, 1.0f);
	FIntVector4 TerrainDims = FIntVector4(1, 1, 1, 1);
	FVector2f HeightScaleOffset = FVector2f(0.0f, 0.0f);
	FVector4f ToUnity = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FVector4f ToUnity2 = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FVector4f WorldZ = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
};
FLotsGroundPlace LotsGroundPlace(const FLotsLayoutPlace& Place, const FVector2D& Origin);

// What a layout counts (the shader's LAYOUT_STAT_*): the candidates that were plots, those left out at a limit, the plots it gave, the boxes
// binned or looked at in fewer cells than they take, the rows a relayout changed; what PackLotsLayout left out (Cut, FLotsLayoutInputs::Cut;
// CityEditGpu wave 12 D3: and a facing tile's pieces past its room, which CSCityLotsInterior.usf's InteriorFacingCS counts). CityEditGpu
// wave 12 D7: the most front stretches a candidate listed (MostTaken, LAYOUT_STAT_MOST_TAKEN: a most, not a count; past 1024 it was Taken).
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
	MostTaken,
	Num
};

struct FLotsLayoutStats
{
	uint32 Counts[uint8(ELotsLayoutStat::Num)] = {};

	uint32 Get(ELotsLayoutStat Stat) const { return Counts[uint8(Stat)]; }
	// Another layout's stats taken in: its counts added, its most the most of both.
	void Add(const FLotsLayoutStats& Other)
	{
		for (int32 I = 0; I < int32(ELotsLayoutStat::Num); I++) Counts[I] = I == int32(ELotsLayoutStat::MostTaken) ? FMath::Max(Counts[I], Other.Counts[I]) : Counts[I] + Other.Counts[I];
	}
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
	// CityEditGpu wave 12 D (the building maps' finding 2): a size painted over a slot, the least plot it keeps (cm), where the slot's least
	// width and Sizes0's MinFill ask more: as wide as the least plot a size makes (SizeLeast less a Gap and its centimetre), its shallow side as
	// deep or as the derive's least piece where deeper (half of MinDepth, 2 m at least: FLotsGpuSettings::MinDepth), so that no plot is laid
	// out for the derive to leave out (a street plot's MinFill is never more than that). 0: none.
	FVector2f SizedLeast = FVector2f(0.0f, 0.0f);
	// CityEditGpu wave 11 L (the user's ruling of 2026-12-07): the plots' ids from their slots' middles (CSCityLotsLayout.usf's LayoutCentreId:
	// the network's layouts, which ACSRoadNetworkActor::BuildBatchBuildings sets it on once packed and a reslot keeps it on), else from their
	// anchor, slot and side (CSCity::LotId). Their layer is Interior's (the street layer 0, the interior layer 1).
	bool bCentreIds = false;
	// CityEditGpu wave 11 L: the least a size painted scales a plot's drawn depth down to (cm; one drawn shallower keeps its own; 0: none).
	float DepthFloor = 0.0f;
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
	// The building tiles the rows' plots are in (FLotsTileFrame's GpuFrame and GpuOrigin, as the derive takes them; none: 256 m squares of
	// the world, Origin at a tile's corner).
	FVector4f TileFrame = FVector4f(0.0f, 0.0f, 1.0f / 25600.0f, 0.0f);
	FIntVector4 TileOrigin = FIntVector4(0, 0, 0, 0);
	// CityEditGpu wave 9 L8: the interior layer's (CSCityLotsInterior.h, PackInteriorLayout): its anchors, their points and segments are made
	// on the GPU from it (Anchors, AnchorPoints and Segments stay empty), a candidate off its region is none, and its rows are flagged as the
	// interior's. None: a layout of anchors along roads, as ever.
	TSharedPtr<const FInteriorLayout> Interior;
	// CityEditGpu wave 13 C13: a street's roads from the road map (PackLotsLayout's RoadMap; Segments then stay empty), which the candidates
	// read in their LAYOUT_ROAD_MAP 1 permutation. None: its segments, as ever.
	TSharedPtr<const FLotsLayoutRoadMap> RoadMap;
};

// A base row: LAYOUT_BASE_STRIDE uint4 a candidate address, CSCityLotsLayout.usf's LayoutBaseRows (LotFromBaseRow reads it back).
inline constexpr int32 LotsBaseRowWords = 32;
// The candidate addresses a layout packs at most (an anchor past them packs none).
inline constexpr uint32 LotsMaxAddresses = 1u << 22;
// CityEditGpu wave 9 L8: where an anchor row's A2.z keeps the serial of the reslot that laid it out last (FLotsRelayoutPass::Serial; its
// sides below it).
inline constexpr uint32 LotsAnchorSerialShift = 8;
// CityEditGpu wave 11 L: the world's cells a plot's slot's middle is taken to for its id (FLotsLayoutInputs::bCentreIds; cm, the shader's
// LAYOUT_ID_CELL): two slots' middles on one side lie three quarters of a frontage or a size painted apart at least, 3 m at the network's least
// frontage, more than a cell's diagonal. Origin, a whole number of 64 m pages, is a whole number of them.
inline constexpr double LotsIdCellCm = 200.0;

// An anchor's place in a layout: its row in the anchor table, its first candidate address, its room a side (its addresses: its right side's
// Room from First, then its left side's); for a reslot (PackLotsLayoutAt), whether it is laid out again. Row INDEX_NONE: not packed.
struct FLotsAnchorPlace
{
	int32 Row = INDEX_NONE;
	uint32 First = 0;
	uint32 Room = 0;
	bool bReslot = false;
};

// A layout packed: LayoutLots' inputs (Anchors, Roads, Reserved, Settings) with the network's Place, relative to Origin; with Vacancy above 0,
// LotVacant's plots left out. SlotRoom above 0: the narrowest size the building maps paint, and each anchor side has room for as many slots
// as fit along it that far apart (an anchor with room and no slot still packed); else room for its slots. SizeCap: the widest size painted.
// Each anchor's row and addresses after the last packed's; OutPlaces: each anchor's place (CityEditGpu wave 9 L8). CityEditGpu wave 13 C13:
// with RoadMap (a street's), the roads read from the road map in place of Roads, none of which is packed; the farthest a road keeps a plot and
// claims then the most its table's known prefabs do.
TSharedRef<FLotsLayoutInputs> PackLotsLayout(const TArray<FRoadLine>& Anchors, const TArray<FRoadLine>& Roads, const TArray<FPolygon>& Reserved,
	const FLotSettings& Settings, double Vacancy, const FLotsLayoutPlace& Place, const FVector2D& Origin, double SlotRoom = 0.0, double SizeCap = 0.0,
	TArray<FLotsAnchorPlace>* OutPlaces = nullptr, TSharedPtr<const FLotsLayoutRoadMap> RoadMap = nullptr);

// CityEditGpu wave 9 L8: an anchor's room a side as PackLotsLayout gives it (0: none, it packs no address).
int32 LotsAnchorRoom(const FRoadLine& Anchor, const FLotSettings& Settings, double SlotRoom);

// CityEditGpu wave 9 L8: a street layout packed again with each anchor at its place (FLotsGpu::Reslot): row R of the anchor table Rows[R]'s
// at Places[R] (none, or one that no longer fits its room: a row of no anchor, its addresses' plots gone when laid out again), those laid out
// again (bReslot) with Serial in their A2.z; NumAddresses addresses in all (room for anchors to come). The rest as PackLotsLayout.
TSharedRef<FLotsLayoutInputs> PackLotsLayoutAt(TConstArrayView<const FRoadLine*> Rows, TConstArrayView<FLotsAnchorPlace> Places, uint32 NumAddresses, uint32 Serial,
	const TArray<FRoadLine>& Roads, const TArray<FPolygon>& Reserved, const FLotSettings& Settings, double Vacancy, const FLotsLayoutPlace& Place, const FVector2D& Origin,
	double SlotRoom, double SizeCap);

// The interior layer packed (CityEditGpu wave 9 L8, CSCityLotsInterior.h): Field's pieces over Region (relative to Origin), each an anchor of
// Settings' frontage and Gap with plots InteriorDepth deep on both sides (Gap / 2 off it, two rows a streamline back to back), filled; Settings'
// heights, least size, seed; Vacancy, Place, SlotRoom and SizeCap as PackLotsLayout. No road, no reserved plot is in it: a pure function of the
// field. Each side has the same room (as many slots as the least size and a Gap fit along a piece and a tenth).
TSharedRef<FLotsLayoutInputs> PackInteriorLayout(const TSharedRef<const ICSCityInteriorField>& Field, const FInteriorRegion& Region, const FLotSettings& Settings,
	double InteriorDepth, double Vacancy, const FLotsLayoutPlace& Place, const FVector2D& Origin, double SlotRoom = 0.0, double SizeCap = 0.0);

// CityEditGpu wave 12 D3: the interior layer packed as the facing layer (CSCityLotsInterior.h, FFacingInteriorLayout): the world's tiles over
// Region (relative to Origin), unpainted facing FieldAngle + 90 degrees, each line's plots on one side, InteriorDepth deep, a Gap behind them
// the next line; Settings' frontage, Gap, heights, least size and seed, Vacancy, Place, SlotRoom and SizeCap as PackInteriorLayout. No road,
// no reserved plot is in it: a pure function of the building maps (laid out on the GPU from them). bPaintedOnly (CityEditGpu_Plan.md item 17;
// CSCityLotsGpu.h, PaintedOnly): no plot where nothing is painted.
TSharedRef<FLotsLayoutInputs> PackFacingInteriorLayout(double FieldAngle, const FInteriorRegion& Region, const FLotSettings& Settings, double InteriorDepth, double Vacancy,
	const FLotsLayoutPlace& Place, const FVector2D& Origin, double SlotRoom = 0.0, double SizeCap = 0.0, bool bPaintedOnly = false);

// What a layout keeps on the GPU between laying it out and laying parts of it out again (FLotsGpu's; render thread): its inputs and their
// grids, the slots, the candidates, each row's registry.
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
	TRefCountPtr<FRDGPooledBuffer> Candidates;
	TRefCountPtr<FRDGPooledBuffer> Registry;
	uint32 SegmentCapacity = 1;
	uint32 ReservedCapacity = 1;
};

// Laying part of a layout out again: the boxes the maps changed in (relative to Origin: min, max; 64 at most), room for the rows that change.
// CityEditGpu wave 9 L8 (a reslot, FLotsGpu::Reslot): bFreshInputs, the inputs laid out from are the pass's (uploaded and kept from then on),
// else those kept; the anchors whose A2.z holds Serial (above 0) laid out again whatever the boxes. CityEditGpu wave 12 D3, the facing layer
// (CSCityLotsInterior.h's FacingRelayoutTiles): its tiles laid out again, those traced first (FacingTraced of them: traced with Serial, their
// slots and candidates made), then those that give way again (to FacingResolved), then those whose candidates are read (the rest); never fresh.
struct FLotsRelayoutPass
{
	TArray<FVector4f> Boxes;
	uint32 ChangedCapacity = 1;
	bool bFreshInputs = false;
	uint32 Serial = 0;
	TArray<uint32> FacingTiles;
	uint32 FacingTraced = 0;
	uint32 FacingResolved = 0;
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
// CityEditGpu wave 9 L8: a layout that is a part of a base laid out in parts (the network's: the interior layer, then the street layer), its
// rows from RowBase on in Base and in Registry, the base's own (made and kept by the caller, never cleared here). Defaults: a layout of its own.
struct FLotsLayoutExtra
{
	uint32 RowBase = 0;
	FRDGBufferRef Registry = nullptr;
};
FLotsLayoutBuffers AddLotsLayoutPasses(FRDGBuilder& GraphBuilder, const FLotsLayoutInputs& In, FRDGBufferRef Base = nullptr, const FBuildingMapsGpu* Maps = nullptr,
	FLotsLayoutResident* Resident = nullptr, const FLotsRelayoutPass* Relayout = nullptr, const FLotsLayoutExtra& Extra = FLotsLayoutExtra());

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

// A layout of its own (the tests' plots): LayoutLots' plots, less the vacant ones, sorted by id, landed on the game thread with the city's GPU
// writes (CSMeshWrite::LandMeshWrites brings it on for tests). Its origin: the first anchor's first point, to a whole 64 m page.
void StartLotsLayoutRun(const TArray<FRoadLine>& Anchors, const TArray<FRoadLine>& Roads, const TArray<FPolygon>& Reserved, const FLotSettings& Settings,
	double Vacancy, const FLotsLayoutPlace& Place, TFunction<void(TArray<FLot>&&, const FLotsLayoutStats&)> Landed);
}
