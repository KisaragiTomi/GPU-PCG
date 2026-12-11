// Air blocks on the GPU (CityEditGpu C2, 2026-11-23; CSCityAirLots.h has what a block is, CSCityAirLots.usf the passes).
//
// The rules (as the CPU's LayoutAirLots had them, which this replaces):
//  - Each anchor (a spline's segment with plots; a street's own line) has a slot every Frontage along it, from its start; on each side it has
//    plots on, a slot gets a block at odds Chance: Bays (MinBays..MaxBays, no more than Frontage less Gap takes; none for fewer than MinBays,
//    CityEditGpu wave 12 W2) of Bay along, centred in its slot, DepthBays out (MinDepthBays..MaxDepthBays, none where the side's air holds
//    fewer than MinDepthBays, no more than it holds: from Embed behind the building line, HalfWidth plus
//    Setback out from the middle, to half CentreGap short of the middle), MinStoreys..MaxStoreys tall from the kit's storey FirstStorey up. On
//    a curve the chord between its ends gives its way; it stands at the road's highest along it. Its id and draws are the anchor's id, its slot
//    and side, hashed (LOTS_SALT_AIR) and salted with the settings' Seed: the same blocks whatever order the anchors come in.
//  - None comes within a road's half width and JunctionMargin of another road (a junction, a cross street; its own road's other parts, the
//    anchor's group, do not count). The network's roads are its road map (CSRoadMapGpu.h; CityEditGpu P8 step 3): every valid record, bridges
//    and tunnels too, whose spline (its deck row's y, z) is not the anchor's group; its centre curve (curve 0) as the map's chords, the true
//    distance from the block to each; its half width its prefab's default (the plots' table, FLotsRoadSource's z; past the table the widest).
//    A record is looked for in the map's grid round the block grown by JunctionMargin, the widest half width and 8 cm, in the first 8 cells
//    each way and 4096 items in all, once (in the first cell its box shares with that). A spline whose id, bAlley or bPlots alone changed
//    reaches the map by FRoadMapGpu::Retag before the scan starts. A run's own roads are stretches (CSCityLotsGpu.h's ForEachRoadStretch: its
//    lines as given, a stretch as long as one keeps within 2 cm of straight), the true distance from the block to the stretch.
//  - None overlaps a plot or a reserved polygon in front of its building line (a corner plot of a cross street pokes there): the network's
//    plots as they stand on the GPU (C1's current set) and its reserved plots as the plots keep from them (half a Gap more); a run's own
//    polygons as given.
//  - Of two that meet, the one that goes later goes (the lower anchor id, then the lower slot, the right side first): every block that came
//    through is weighed against every other that meets it, kept or not, so that what a tile gets hangs on its neighbours only, never on what
//    a chain of them further off did; a block loses out where the CPU's greedy order would have kept it only in a chain of three meeting.
//  - User ruling 2026-11-23: a block over the street needs nothing behind or under it (for now): it is placed whatever stands behind.
//
// Where it runs:
//  - The network: in each scan of its building tiles (CSCityLotsGpu.h, AddLotsAirPasses), after the plots were derived, before the tiles'
//    fingerprints: the anchors reaching the tiles scanned (their input tiles, FCSRoadBuildingInputs::ByTile), the blocks whose middle is in a
//    tile scanned listed with it and summed into its lots lane (and the field's cells over them into its field lane), so that a tile is
//    written again only when its blocks changed. The list comes back with the scan (FGpuDirtyResult::Extra); the CPU only keeps the anchors'
//    slots (FAirAnchorTable) and hands each written tile what came back for it.
//  - A run of its own (StartAirLotsRun: a street, tests): its anchors as lines, the roads and polygons in its way uploaded with it, every block
//    that stays read back.
//
// Numbers: an anchor is 80 B on the GPU (5k anchors: 400 kB); a scan's scratch is 16 B a point of its anchors (Palmsland, every tile: ~0.5 M
// points, 8 MB) and 96 B a block that came through, two grids of 64 k buckets (256 kB each) and a few items a box. Not measured yet.
//
// A network's scan reads the road map as the scan was started (FLotsPrintInputs::Roads), written once a build's detection round trip lands
// (CityEditGpu C3), which the scan waits for (CityEditGpu P8, CSCityLotsGpu.h; the user, 2026-12-03: the buildings wait for the roads, no
// second scan after it), so that it sees the roads as they are. A run of its own always takes its own roads. The two sources are
// AirCandidatesCS's two AIR_ROAD_MAP permutations (1 the map, 0 a run's stretches), so that the 0 one's code stays what it was
// (CSCityAirLots.usf, AirNearRoadMap).
#pragma once

#include "CoreMinimal.h"
#include "CSCityAirLots.h"
#include "CSCityLotsGpu.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"

class FRDGBuilder;

namespace CSCity
{
class FFacadeFieldGpu;
class FAirAnchorsGpuData;
struct FAirAnchorWrites;
struct FGpuDirtyCandidate;

// An anchor as the network keeps it: a spline's segment, a cubic Bézier in the world (cm), sampled at Steps even steps of its parameter as
// CSRoadNetworkActor_Sample samples it.
struct FAirAnchorCurve
{
	uint64 Id = 0;
	// Its road (a spline): its other parts are no junction. 0: Id.
	uint64 Group = 0;
	FVector Curve[4] = { FVector::ZeroVector, FVector::ZeroVector, FVector::ZeroVector, FVector::ZeroVector };
	int32 Steps = 1;
	double HalfWidth = 0.0;
	// From its edge to the building line (cm; the settings' when the road sets none).
	double Setback = 0.0;
	// Bit 0 its right, bit 1 its left (FRoadLine::Sides).
	uint8 Sides = 3;
};

// A network's anchors on the GPU, a slot each by its input key (game thread; the buffer is the render thread's). What changed goes up with the
// next pass that reads them (TakeWrites).
class FAirAnchorTable
{
public:
	explicit FAirAnchorTable(const FVector2D& InOrigin);
	~FAirAnchorTable();

	void Put(uint64 Key, const FAirAnchorCurve& Anchor);
	void Remove(uint64 Key);
	bool Has(uint64 Key) const { return Slots.Contains(Key); }
	int32 Num() const { return Slots.Num(); }
	const FVector2D& GetOrigin() const { return Origin; }
	// A pass's row for the anchor: its slot, where its points go (Points, moved on past them), how many, the most blocks it can have a slot
	// every Frontage (cm) along it.
	bool List(uint64 Key, double Frontage, uint32& Points, FUintVector4& OutRow) const;
	// What changed since the last time, for the next pass to write first.
	TSharedPtr<FAirAnchorWrites> TakeWrites();
	const TSharedRef<FAirAnchorsGpuData>& GetData() const { return Data; }

private:
	struct FEntry
	{
		int32 Slot = 0;
		uint32 Points = 0;
		// Its control polygon's length (no shorter than the curve).
		double Upper = 0.0;
	};
	const FVector2D Origin;
	const TSharedRef<FAirAnchorsGpuData> Data;
	TMap<uint64, FEntry> Slots;
	TArray<int32> Free;
	int32 HighWater = 0;
	TSharedPtr<FAirAnchorWrites> Pending;
	FAirAnchorWrites& Next();
};

// What a pass lays the blocks out from (game thread, then captured for the render thread).
struct FAirLotsPlan
{
	FAirLotSettings Settings;
	// The frame (world cm, a whole number of 64 m pages) the GPU works in, and its building tiles (FLotsTileFrame's GpuFrame and GpuOrigin;
	// none: every block in one tile).
	FVector2D Origin = FVector2D::ZeroVector;
	FVector4f TileFrame = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FIntVector4 TileOrigin = FIntVector4(0, 0, 0, 0);
	// The anchors: a table's (with what to write into it first), or a run's own lines.
	TSharedPtr<FAirAnchorsGpuData> Anchors;
	TSharedPtr<FAirAnchorWrites> Writes;
	TArray<FUintVector4> LineAnchors;
	TArray<FVector4f> LinePoints;
	// The anchors this pass lays out (AirAnchorList's rows), their points and blocks at most.
	TArray<FUintVector4> List;
	uint32 Points = 0;
	uint32 Capacity = 0;
	// A run's own roads (stretches as ForEachRoadStretch packs them) and the grid cells they take at most.
	TArray<FUintVector4> Roads;
	int32 NumRoads = 0;
	int64 RoadCells = 0;
	// The polygons in the way (AirPolygons' rows) and the cells they take at most; the cells a plot's piece takes at most.
	TArray<FUintVector4> Polygons;
	int32 NumPolygons = 0;
	int64 PolygonCells = 0;
	int32 PieceCells = 9;

	// A network's: an anchor of its table listed (none such: nothing).
	void AddAnchor(const FAirAnchorTable& Table, uint64 Key);
	bool IsEmpty() const { return List.Num() == 0; }
	// The polygons in the way (world), grown by GrowBy (as the plots keep from the reserved ones) and packed as the plots' reserved rows; or
	// rows packed so already (relative to Origin).
	void SetPolygons(TConstArrayView<FPolygon> InPolygons, double GrowBy);
	void SetPolygonRows(const TArray<FUintVector4>& Rows);
	void SetTileFrame(const FLotsTileFrame& Frame);
};

// What the passes read of the caller's graph: the road map and the plots' current set (NumPieceItems pieces, LotPieces a plot).
struct FAirLotsGraphInputs
{
	// CityEditGpu P8 step 3: the network's roads from the road map (set: the plan's Roads are not read; none: the plan's own Roads, binned
	// here), each prefab's half width from Clearance's z (FLotsRoadSource, by the map's prefab id; null: no table, every road's half width 0).
	const CSRoad::FRoadMapGpuData* RoadMap = nullptr;
	const TArray<FVector4f>* Clearance = nullptr;
	FRDGBufferSRVRef Pieces = nullptr;
	uint32 NumPieceItems = 0;
	// The field whose cells over each block go into its tile's fingerprint.
	const FFacadeFieldGpu* Field = nullptr;
	FIntPoint OriginFieldCell = FIntPoint::ZeroValue;
	// CityLotEdit: the field's manual buildings (CSCityManualLots.h), in the way as the plan's polygons are, after them; grown by GrowBy.
	const FManualLotsGpu::FRender* Manual = nullptr;
	double ManualGrowBy = 0.0;
};

// Render thread, in a graph: the blocks laid out. With Tiles, a block is listed only if its middle is in one of them (with its tile's index),
// and with Prints its terms are summed into that tile's fingerprint words (PrintStride a tile: the lots lane's two, the field lane's two).
// Returns the list (AIR_OUT words: a head, then a block a record; ReadAirLots reads it) and its size in words.
FRDGBufferRef AddAirLotsPasses(FRDGBuilder& GraphBuilder, const FAirLotsPlan& Plan, const FAirLotsGraphInputs& In, TConstArrayView<FGpuDirtyCandidate> Tiles,
	FRDGBufferUAVRef Prints, uint32 PrintStride, uint32& OutWords);

// What a list told besides its blocks.
struct FAirLotsStats
{
	// Blocks that came through the roads and the plots, those past the scratch's capacity, those past the list's; items past a grid's
	// capacity (the obstacles', the blocks', a run's roads').
	uint32 CameThrough = 0;
	uint32 OverCapacity = 0;
	uint32 OverList = 0;
	uint32 GridOver[3] = { 0, 0, 0 };
	int32 Listed = 0;
};
// The list read back: each block in the world with the index of the tile it was listed for.
void ReadAirLots(const uint32* Words, uint32 NumWords, const FVector2D& Origin, TFunctionRef<void(int32 Tile, FAirLot&&)> Each, FAirLotsStats& OutStats);

// A run of its own (a street's, tests'): its anchors' lines (FRoadLine: Points, Id, Group, HalfWidth, Setback, Sides), the roads in its way,
// the polygons in its way; the blocks land on the game thread, sorted by id, with the city's GPU writes (CSMeshWrite::LandMeshWrites brings
// them on). Settings.Setback is a line's that sets none.
void StartAirLotsRun(const TArray<FRoadLine>& Anchors, const TArray<FRoadLine>& Roads, const TArray<FPolygon>& Obstacles, const FAirLotSettings& Settings,
	TFunction<void(TArray<FAirLot>&&)> Landed);
}
