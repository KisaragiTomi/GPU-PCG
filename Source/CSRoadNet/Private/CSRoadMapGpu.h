// The road map: the network's roads as they are now, kept on the GPU for whatever else has to know where they are (2026-11-23; the user:
// houses will need to ask for junctions and whether a place is road; CityEditGpu C3, 11-30: the one copy of the roads' surfaces that the
// ground, the terraces' cut and the terrain layer read). Every road, as the curves of its outline; every node, with the roads round it in
// order; a hashed grid of both. Asked from any pass through CSRoadMap.ush, and on the CPU from its mirror (CSRoadMapCpu.h).
//
// Why curves and not a distance field (11-23): a junction is topology (which roads meet, in what order, where their corners are), which a
// field cannot say; plots keep to their kerbs within a millimetre and alleys are 2 m wide, where a 0.5 m field rounds the corners; bridges and
// tunnels lie over and under the ground's roads, which a plane cannot hold; and Palmsland (5,667 roads, 771 tiles of 256 m) at 0.5 m would be
// ~400 MB for 16 bits of distance alone, against a few MB of curves. The distance comes exactly from the curves (CSRoadMap.ush, RoadMapAt):
// a field, where something wants one (a material, a blur), is to be made from the map for a tile at a time, never kept as the truth.
//
// Rules (what is implemented):
//  - A road's record is its geometry as the build made it on the GPU (CSRoadGpuGeometry.h: EdgeGeometry, the start and end EdgeNodeGeometry,
//    its curve), written by a pass from the build's own pooled tables in a graph of its own (the CPU hands out slots): 15 curves (the centre,
//    its two halves' edges, its share of the junction at each end: two halves and the middle curve), its surface strips and outer edges as
//    the ground takes them (CSCityGroundRoads.h: a point is on a road where the ground is cut), the box of its curves' control points, its half
//    width, flags (elevated, tunnel from its composition; alley and plots from its spline), and its deck's bottom as the bridge piers take it
//    (CSRoadBridgePiers::Deck: its edge composition's FMath::Min(-0.35f, m_HeightRange.min), in the build's metres, bit for bit; RoadMapDeckRow)
//    with its spline's id beside it (FRoadMapRoad::Group: the air blocks look past their own spline's roads, CSCityAirLotsGpu.h).
//    In the map's frame: world cm relative to Origin (a whole number of 64 m pages, as the plots' and the field's), z the world's.
//  - The current network (CityEditGpu C3, 11-30): a build in tiles (ACSRoadNetworkActor::AdvanceTiles) updates the map as soon as its
//    detection's GPU round trip lands, before it writes a tile (Update): every affected road (FTileState::Affected: within two rings of a
//    road that came, went or asks for something else) written from the detection sub-graph's geometry, which holds them with two rings more
//    at least and so has them as the whole network does (Subgraph.Reach), and the roads that went taken out (those the tile network's patch
//    replaced; with no patch, every key the map holds that the network has not). A build that changes no road (no candidate tile) leaves the
//    map as it is; one that only takes roads away has no round trip, and needs none. Which tiles a batch writes and which stay pending makes no
//    difference: where tiles wait, their meshes are older than the map (the user's 11-30: the ground, the traffic and the terrain follow the
//    map at once, the road meshes a batch at a time). The build commits its roads (FTileState::Commit) when it updates the map, its dirty tiles
//    pending until written, so that a build dropped after that (Rebuild while it waits for the GPU) leaves the next one to take its changes
//    from what the map holds. A build of everything and a whole build (bLocalUpdate off, its geometry just landed) replace it (Replace):
//    another tile size leaves the map as it is, since nothing in it is a tile's. Splines that make no road (none left) make a build of
//    nothing, in either mode, which succeeds and starts no job: the map is emptied (Reset), and what the last build drew goes with it (its
//    road tiles and their decals, the roads they committed: the next build in tiles is one of everything; a whole build's mesh and decals),
//    and what follows the roads as after an edit that took the last of them away (the batch buildings and the ground; the lane table on the GPU
//    written whole and empty, the bridge piers laid out whole from the emptied map once edits settle, the terrain layer following it;
//    ACSRoadNetworkActor::BuildRoads; PCGPlugins.CSRoadNet.Tiles.NoRoadLeft).
//  - A road is kept by its key (FTileRoad::Key: prefab, curve, data and both nodes' data; a whole build's: its index + 1), a node by its
//    position's key (FTileRoad::StartNode/EndNode; a whole build's: its entity). A key kept keeps its slot (a key whose nodes changed moves
//    between them); a slot let go may be given again in the next update; Reset (the content destroyed) clears everything. A record let go is
//    zero in every row (nothing of it stays).
//  - A key leaves out the road's spline, so a spline whose id, bAlley or bPlots changed alone writes no road again: a build in tiles retags
//    every road of its network after its batch's update (Retag, CityEditGpu P8 step 3), and only those whose alley and plots flags or spline
//    differ from what the map holds are written, their flags in row 0 and their spline in the deck row (RoadMapTagCS), the rest of each
//    record as it is. It is an update like any other (a serial, the mirror's readback) whose change log entry has no box: nothing of where
//    moved. Replace writes them all.
//  - A node's record (written after the roads, from their records): where it is, its roads in order of their way out (counter-clockwise from
//    -X), how far their shares of it reach, its z range. The CPU lists a node's roads (those in the map ending on it); the GPU drops any whose
//    record is gone or no longer ends there (a slot given to another road), so a node rewritten after only some of its roads is right as far
//    as the map goes, and complete once the rest are written. A node with none left goes.
//  - The grid: 32 m cells hashed into 512 x 512 buckets (as CSCityLots.usf), binned again on the GPU at every update (count, scan, fill) by
//    each record's exact box (a node: its reach round it). Its room is counted on the CPU from looser boxes (the road's curve's control points
//    in the world, its half width and 40 m round them; a node: 60 m and the widest of its roads), so a box the GPU finds is within the CPU's
//    unless a junction reaches past that: what does not fit is dropped and counted (DropsForTest).
//  - Queries (CSRoadMap.ush): RoadMapAt (the nearest outer edge within reach, signed: negative on a road; the surface under the point and
//    whose), RoadMapIsRoad, RoadMapNearestNode (a junction: three roads or more), RoadMapCornerOf (the two roads either side of a point round
//    a node). Curves are taken as chords within 2 cm (the ground's tolerance). Ties go to the lower slot, so nothing depends on the order the
//    grid lists things in. Bridges and tunnels are kept, flagged: the ground's queries leave them out with Exclude.
//  - Limits (the GPU rules 5 and 6, P4's review 11-30): a query whose point or reach is not a number or infinite, or whose reach is below
//    zero, finds nothing and looks at nothing; every cell a query or the grid works out is clamped to 2^29 cells either way before it becomes
//    an integer (ROADMAP_CELL_LIMIT, RoadMapCellLimit), so that no cell loop wraps however far out a point or a record lies; a record whose box
//    is not finite is binned nowhere (counted with the boxes too big); an update that writes or takes out a road or a node whose place or reach
//    is not a number or infinite logs everything (each box looked at alone: FBox2D's += lets a NaN go as it meets a number).
//  - The change log: every update has a serial (the map's id in the high 32 bits, unique in the process; its count of updates in the low)
//    and an entry: where it wrote, removed or added records, before and after, as boxes (world cm; a road's loose box: its curve's control
//    points, its half width and 40 m round them, with its nodes' boxes: their place, 60 m and the widest of their roads round it; boxes that
//    meet are merged), or everything (Replace, Reset, more than RoadMapUpdateBoxes). A reader keeps the serial it last saw and asks
//    ChangesSince; one older than the log (RoadMapHistoryUpdates updates, RoadMapHistoryBoxes boxes) or not this map's gets everything. The
//    boxes hold where records changed (but a retag's flags and spline: no box): a reader widens them by the reach of its own queries, and picks
//    its candidates from them (deciding what is dirty stays the GPU's). A reader that waits long (until edits settle) asks every tick and keeps
//    the boxes itself.
//  - The mirror (the user's 11-30: for the terraces' cut's CPU twin, its fallback and the ground height map's fill): every update's graph
//    copies the slots it wrote or cleared, in runs of slots, into one buffer read back (as FPagePool::ReadStroke); the game thread lands the
//    readbacks in order and never waits for them (CatchUpMirror does), so the CPU's copy is bit for bit the GPU's at its serial. They land
//    whenever the map is called and, while any is on its way, from a core ticker. A readback that cannot be read has the whole map read again;
//    the mirror is behind until it lands. Landing, every record is checked to lie within the boxes its update logged (LooseMissesForTest).
//  - The CPU's twin (CSRoadMapCpu.h: RoadMapAtCpu, RoadMapIsRoadCpu, and the chords, cells and binning they rest on, for other CPU twins to
//    take theirs from): whether a point is on a road and on whose, and every chord's step count and points, come out bit for bit as on the GPU
//    (CSRoadMapCommon.ush, "Bit for bit"): on the GPU every product and sum that another operation takes is rounded on its own, kept apart by
//    an integer step (RoadMapKeep), since NVIDIA's compiler fuses a product into the sum that takes it whatever the DXIL's precise says (P2,
//    12-02: chords 1 to 8 ulp off). The distance, the foot and the height pass a division or a square root and are within a few ulp; the
//    nearest edge's road is the same but at a near tie.
//  - Consumers bind FCSRoadMapParameters (SetRoadMapParameters) in their own graphs, every graph anew (an update replaces the grid's buffers,
//    a grown map the records'). The render thread runs the map's updates and their graphs in order: a reader asks ChangesSince on the game
//    thread, then enqueues its graphs, which read the map at that serial or later. A reader whose output follows the map works it out again
//    where the change log's boxes (grown by its reach) or its own inputs changed, and its fingerprints hash that output, not the map's cells:
//    a fingerprint of the cells would only have a tile written again from the same stale output.
//  - An edit's map goes up the tick its detection lands, after BuildBatchBuildings ran. The plots' derive and building dirty tile scan of a
//    build that may change the roads (and a new base's layout) start once the map is written and retagged, and the network's plots and air
//    blocks (CityEditGpu C2) read their roads from it (CityEditGpu P8, CSCityLotsGpu.h, CSCityAirLotsGpu.h). The city streets are laid out
//    then too, just before the plots are let go (CityEditGpu wave 13 C13, ACSRoadNetworkActor::RoadMapReadyForStreets).
//
// Numbers (estimates, unless said measured): 49 float4s (784 B) a road, 10 (160 B) a node; Palmsland ~5.7 k roads and about as many nodes: ~5.4 MB,
// the grid 1 MB of offsets and a few items a road. An update uploads 32 B a road written and 80 B a node, and bins every record again; its
// readback is the records it touched (an edit: tens of KB; a whole replace: the whole map). The mirror holds as much again on the CPU. A
// build in tiles' retag looks up every road of its network on the CPU (Palmsland: ~5.7 k finds a batch; measured 2026-12-07, CSRoad_RoadMapRetag
// about 0.3 ms a build dragging, 0.6 ms at load) and uploads 16 B a road retagged. Measured too: the write's pass about 0.01 ms of GPU a
// drag's build.
//
// Readers (CityEditGpu C3): the ground (P2) and the terraces' cut (P3); the terrain layer (P4); the bridge piers (P6) and the ground height
// map's fill, from the mirror (CSRoadBridgePiers.h, ACSRoadNetworkActor::FillGroundHeightMap); the network's plots and air blocks (P8,
// CSCityLotsGpu.h, CSCityAirLotsGpu.h); the city streets (wave 13 C13): their plots' layout (CSCityLotsLayout.usf's LAYOUT_ROAD_MAP, a
// road's points as many as the CPU's steps in its deck row's w), their scan's road inputs (CSCityStreetLots.usf's STREET_AIR_ROADS) and
// their air blocks (CSCityAirLotsGpu.h). ROADMAP_PLOTS is read by the plots' facing and the streets' layout. The traffic's lanes are a
// table of their own (CSRoadLanesGpu.h), written from the builds' geometry, not from the map; nothing is made again for the whole network
// once edits stop (P7, CSRoadTiles.h).
// Not done: paths (ACSCityPathActor) are not in it; the carriageway's own edges are not kept apart from the outer ones; nothing reads
// ROADMAP_ALLEY yet.
#pragma once

#include "CoreMinimal.h"
#include "CSCityGrid.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"
#include "ShaderParameterStruct.h"

class FRDGBuilder;

// What a pass binds to ask the road map (CSRoadMap.ush), set by CSRoad::SetRoadMapParameters.
BEGIN_SHADER_PARAMETER_STRUCT(FCSRoadMapParameters, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RoadMapRoads)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RoadMapNodes)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, RoadMapGridOffsets)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, RoadMapGridItems)
	SHADER_PARAMETER(FVector2f, RoadMapShift)
	SHADER_PARAMETER(float, RoadMapInvCell)
	SHADER_PARAMETER(uint32, RoadMapItems)
	SHADER_PARAMETER(uint32, RoadMapOn)
END_SHADER_PARAMETER_STRUCT()

namespace CSRoad
{
struct FPooledGeometry;

// As CSRoadMapCommon.ush.
inline constexpr uint32 RoadMapRoadStride = 49;
// The row of a road's record that holds its deck's bottom (ROADMAP_DECK_ROW): x below its surface, in the build's metres, as the bridge piers
// take it (CSRoadBridgePiers::Deck: its edge composition's FMath::Min(-0.35f, m_HeightRange.min)), bit for bit; y, z its spline's id
// (FRoadMapRoad::Group: its low and high 32 bits, as asuint; 0 none); w the steps its centre curve is sampled in (FRoadMapRoad::Steps, as a
// float; 0 none).
inline constexpr uint32 RoadMapDeckRow = 48;
inline constexpr uint32 RoadMapNodeStride = 10;
inline constexpr int32 RoadMapNodeRoads = 16;
// The map's cells (cm): the city's grid cells (32 m, CSCityGrid.h).
inline constexpr double RoadMapCellCm = CSCity::GridCellCm;
inline constexpr uint32 RoadMapBuckets = 512u * 512u;
inline constexpr uint32 RoadMapItemNode = 0x80000000u;
inline constexpr uint32 RoadMapNodeEnd = 0x80000000u;
inline constexpr uint32 RoadMapNone = 0xFFFFFFFFu;
inline constexpr uint32 RoadMapStripShift = 8;
inline constexpr uint32 RoadMapStrips = 12;
inline constexpr uint32 RoadMapBorderShift = 20;
inline constexpr uint32 RoadMapBorders = 8;
inline constexpr int32 RoadMapMaxCells = 64;
// A cell is taken within this many of the origin each way before it becomes an integer (ROADMAP_CELL_LIMIT: 2^29).
inline constexpr float RoadMapCellLimit = 536870912.0f;
inline constexpr uint32 RoadMapMaxSteps = 32;
inline constexpr int32 RoadMapQueryCells = 9;
// How far round a road's curve its loose box reaches past its half width (FRoadMapRoad::Reach), and round a node its junction past the widest
// of its roads (cm).
inline constexpr double RoadMapRoadMargin = 4000.0;
inline constexpr double RoadMapNodeMargin = 6000.0;
// The change log's bounds: updates kept, boxes kept in all, boxes an update may log (past that it is everything).
inline constexpr int32 RoadMapHistoryUpdates = 1024;
inline constexpr int32 RoadMapHistoryBoxes = 32768;
inline constexpr int32 RoadMapUpdateBoxes = 4096;
// The most items one of the map's passes dispatches over (65535 groups of 64).
inline constexpr uint32 RoadMapMaxItems = 65535u * 64u;

// A record's flags (the shader's ROADMAP_*).
namespace RoadMapFlag
{
inline constexpr uint32 Valid = 1u;
inline constexpr uint32 Elevated = 2u;
inline constexpr uint32 Tunnel = 4u;
inline constexpr uint32 Alley = 8u;
inline constexpr uint32 Plots = 16u;
}

// A road for the map: its key, its entity in the build's tables, its nodes' keys and where they are (world cm), its flags (RoadMapFlag::Alley,
// Plots), prefab (FRoadMapGpu::PrefabId) and spline (FSplineRoad::Id; 0 none), and a box its outline lies within (world cm: its curve's
// control points, its half width and a margin; the grid's room is counted from it, and the change log's boxes are made of it).
struct FRoadMapRoad
{
	uint64 Key = 0;
	int32 Entity = 0;
	uint64 StartNode = 0;
	uint64 EndNode = 0;
	FVector2D StartAt = FVector2D::ZeroVector;
	FVector2D EndAt = FVector2D::ZeroVector;
	uint32 Flags = 0;
	uint32 Prefab = 0;
	uint64 Group = 0;
	double HalfWidth = 0.0;
	FBox2D Reach = FBox2D(ForceInit);
	// CityEditGpu wave 13 C13: how many even steps of its parameter the network's CPU samples its centre curve in (CSRoadNetworkActor.cpp's
	// CSRoadNetworkActor_SampleSteps: 1 .. 256; 0 none), written into its deck row's w (RoadMapDeckRow), where the streets' layout reads it
	// (CSCityLotsLayout.usf's LayoutMapSteps) so that it takes the points the CPU took, a float's rounding of the count never in it.
	uint32 Steps = 0;
};

// A road held by its key, as Retag takes it: its flags (RoadMapFlag::Alley, Plots; others are left out) and its spline (0 none).
struct FRoadMapTag
{
	uint64 Key = 0;
	uint32 Flags = 0;
	uint64 Group = 0;
};

// A reader's place in a map's updates (the change log, the mirror): the map's id in the high 32 bits, unique in the process, and how many
// updates it had made in the low 32. 0: nothing seen.
using FRoadMapSerial = uint64;

// What changed in a map since a serial a reader saw (FRoadMapGpu::ChangesSince).
struct FRoadMapChanges
{
	FRoadMapSerial Serial = 0;              // the map's serial now: the reader keeps it for its next ask
	bool bAll = false;                      // everything may have changed: Replace or Reset since, older than the log, 0, another map's
	TArray<FBox2D> Boxes;                   // else: world cm, where records were written, removed or added, before and after
};

// The CPU's copy of a map's records (FRoadMapGpu::GetMirror): bit for bit the GPU's at Serial, slot for slot below the slot counts (the
// GPU's are zero above them). Read on the game thread; it changes only as readbacks land there.
struct FRoadMapMirror
{
	FRoadMapSerial Serial = 0;              // the update it has caught up with (0: none yet)
	FVector2D Origin = FVector2D::ZeroVector;  // the map's frame: world cm = a record's xy + Origin
	uint32 RoadSlots = 0;                   // as FRoadMapGpuData: one past the highest slot in use
	uint32 NodeSlots = 0;
	TArray<FVector4f> Roads;                // RoadSlots x RoadMapRoadStride (CSRoadMapCommon.ush's layout)
	TArray<FVector4f> Nodes;                // NodeSlots x RoadMapNodeStride
	TArray<uint64> RoadKeys;                // a slot's road key, where its record is valid
	TArray<uint64> NodeKeys;                // a slot's node key, where its record is valid

	// The records' fields (CSRoadMapCommon.ush): flags (RoadMapFlag, strips, outer edges), its nodes' slots (RoadMapNone: none), its box
	// (world cm, the valid curves' control points), half width (cm), its deck's bottom (the build's metres, RoadMapDeckRow), its spline (the
	// deck row's y, z; 0 none), curve K's control points (world cm); a node's place (world cm), how far its roads' shares of it reach, how many
	// roads it lists, its I'th road (a slot | RoadMapNodeEnd) and that road's way out (radians).
	uint32 RoadFlags(uint32 Slot) const;
	uint32 RoadNode(uint32 Slot, bool bEnd) const;
	FBox2D RoadBox(uint32 Slot) const;
	double RoadHalfWidth(uint32 Slot) const;
	float RoadDeckBottom(uint32 Slot) const;
	uint64 RoadGroup(uint32 Slot) const;
	void RoadCurve(uint32 Slot, uint32 K, FVector (&Out)[4]) const;
	FVector NodeAt(uint32 Slot) const;
	double NodeReach(uint32 Slot) const;
	uint32 NodeRoadCount(uint32 Slot) const;
	uint32 NodeRoad(uint32 Slot, uint32 I) const;
	float NodeWay(uint32 Slot, uint32 I) const;
	// The valid roads whose box meets Box (world cm), every slot looked at (Palmsland: some 6 k box tests).
	void RoadsIn(const FBox2D& Box, TArray<uint32>& Out) const;
};

// A straight road written without a network build (WriteSyntheticForTest; P2's and P3's tests): its curve from Start to End (world cm, z the
// surface's), its halves' edges HalfWidth to either side, no junction shares; Flags of RoadMapFlag::Elevated, Tunnel, Alley, Plots.
struct FRoadMapSyntheticRoad
{
	uint64 Key = 0;
	uint64 StartNode = 0;                   // roads giving one node key meet there
	uint64 EndNode = 0;
	FVector Start = FVector::ZeroVector;
	FVector End = FVector::ZeroVector;
	double HalfWidth = 300.0;
	uint32 Flags = 0;
	FString Prefab = TEXT("Synthetic");     // its id from PrefabId
	float DeckBottom = -0.35f;              // its deck's bottom (RoadMapDeckRow: the build's metres; -0.35 the least a deck has)
	uint64 Group = 0;                       // its spline (RoadMapDeckRow's y, z; 0 none)
};

// Tests: a straight road's record as WriteSyntheticForTest writes it (CSRoadMapCommon.ush's layout, RoadMapRoadStride rows, in the frame of a
// map whose origin is Origin): its curve, its halves' edges HalfWidth to either side (left as the build's: looking along the curve, z up), no
// junction shares, its strips and outer edges those of its halves, its deck's bottom DeckBottom and its spline Group; its nodes' slots and
// prefab id as given (RoadMapNone: none).
TArray<FVector4f> RoadMapSyntheticRecordForTest(const FRoadMapSyntheticRoad& Road, const FVector2D& Origin, uint32 StartNode = RoadMapNone, uint32 EndNode = RoadMapNone, uint32 Prefab = 0);

// The map's buffers, render thread only: set by its updates, read by the passes that bind them.
class FRoadMapGpuData
{
public:
	TRefCountPtr<FRDGPooledBuffer> Roads;
	TRefCountPtr<FRDGPooledBuffer> Nodes;
	TRefCountPtr<FRDGPooledBuffer> GridOffsets;
	TRefCountPtr<FRDGPooledBuffer> GridItems;
	TRefCountPtr<FRDGPooledBuffer> Stats;
	// Slots the buffers hold, the slots in use (one past the highest), the grid's room.
	uint32 RoadCapacity = 0;
	uint32 NodeCapacity = 0;
	uint32 RoadSlots = 0;
	uint32 NodeSlots = 0;
	uint32 GridCapacity = 0;
	FVector2D Origin = FVector2D::ZeroVector;
	// The serial of the last update run.
	FRoadMapSerial Serial = 0;
};

// Render thread: Out bound to Data, for a pass whose points are relative to CallerOrigin (world cm); with no data, or nothing in it yet,
// RoadMapOn 0 and one-element buffers.
void SetRoadMapParameters(FRDGBuilder& GraphBuilder, const FRoadMapGpuData* Data, const FVector2D& CallerOrigin, FCSRoadMapParameters& Out);

// A query for the tests, and what it found (CSRoadMap.usf's RoadMapQueryCS).
struct FRoadMapQuery
{
	FVector2D Point = FVector2D::ZeroVector;
	double Reach = 3000.0;
	uint32 Exclude = RoadMapFlag::Elevated | RoadMapFlag::Tunnel;
};

struct FRoadMapAnswer
{
	// The nearest outer edge within reach: how far (negative on a road; 1e9 with none), its point (world), its road's slot and part.
	double Dist = 1e9;
	FVector Foot = FVector::ZeroVector;
	uint32 Road = RoadMapNone;
	uint32 Part = 0;
	// On a road: whose (RoadMapNone: none), the part, the surface's height.
	uint32 OnRoad = RoadMapNone;
	uint32 OnPart = 0;
	double SurfaceZ = 0.0;
	// The nearest junction within reach (RoadMapNone: none), how far, how many roads; the roads either side of the point round it.
	uint32 Junction = RoadMapNone;
	double JunctionDist = 1e9;
	int32 JunctionRoads = 0;
	uint32 CornerRight = RoadMapNone;
	uint32 CornerLeft = RoadMapNone;
	// RoadMapIsRoad's answer: the lowest slot of the roads the point is on (RoadMapNone: none), its surface's height there.
	uint32 IsRoad = RoadMapNone;
	double IsRoadZ = 0.0;
	// Dist, Foot and SurfaceZ as the GPU's floats (the map's frame), for comparing bit for bit.
	float RawDist = 1.0e9f;
	FVector3f RawFoot = FVector3f::ZeroVector;
	float RawSurfaceZ = 0.0f;
	float RawIsRoadZ = 0.0f;
};

// The CPU's twin of the queries and of the chords they take, over a mirror: CSRoadMapCpu.h.

// A network's road map (above). Game thread, but for what its commands do on the render thread.
class FRoadMapGpu
{
public:
	explicit FRoadMapGpu(const FVector2D& InOrigin);
	~FRoadMapGpu();

	// Writing (each one update, if it changes anything: a serial, its entry in the change log, a readback for the mirror). An edit's update:
	// Put written, each into the slot its key holds or a free one (a key whose nodes changed leaves the old ones for the new); Remove's keys
	// taken out (a key not held: nothing). Geometry: the build's that Put's roads are in, kept on the GPU (not needed without Put);
	// NetworkToWorld the network's transform (the build's space is CS2's: metres, y up). Nothing put and nothing held removed: no update.
	void Update(TConstArrayView<FRoadMapRoad> Put, TConstArrayView<uint64> Remove, const FPooledGeometry* Geometry, const FTransform& NetworkToWorld);
	// A whole network at once (a build of everything, a whole build): Put is every road there is, every other road held goes. Always an
	// update; its change is everything.
	void Replace(TConstArrayView<FRoadMapRoad> Put, const FPooledGeometry* Geometry, const FTransform& NetworkToWorld);
	// Everything gone (the content destroyed); its change is everything.
	void Reset();
	// Roads held whose key did not change but whose flags (RoadMapFlag::Alley, Plots) or spline did (a spline's id, bAlley or bPlots changed
	// alone): each written where it differs from what the map holds (RoadMapTagCS: row 0's two flags, the deck row's y, z), nothing else of it;
	// a key not held is left out. Nothing that differs: no update. An update whose change log entry has no box.
	void Retag(TConstArrayView<FRoadMapTag> Tags);
	// The keys held (a build whose network was not patched finds the roads that went by them).
	void ForEachKey(TFunctionRef<void(uint64)> Visit) const;

	// A prefab's id for the records (stable for the map's life), and back; how many names have one (ids 0 to it).
	uint32 PrefabId(const FString& Prefab);
	FString PrefabName(uint32 Id) const;
	uint32 NumPrefabs() const { return uint32(PrefabNames.Num()); }

	const TSharedRef<FRoadMapGpuData>& GetData() const { return Data; }
	const FVector2D& GetOrigin() const { return Origin; }
	int32 NumRoads() const { return Roads.Num(); }
	int32 NumNodes() const { return Nodes.Num(); }
	// A road's or a node's slot by its key, as of the last update (INDEX_NONE: not in the map).
	int32 SlotOf(uint64 Key) const;
	int32 NodeSlotOf(uint64 Key) const;
	uint32 NumUpdates() const { return Updates; }

	// The change log (above): the serial of the last update; what changed since a serial seen.
	FRoadMapSerial GetSerial() const { return (FRoadMapSerial(MapId) << 32) | FRoadMapSerial(Updates); }
	FRoadMapChanges ChangesSince(FRoadMapSerial Seen) const;

	// The mirror (above), game thread. These never wait: what has come back lands first, and a look is asked for the rest. IsMirrorAt: it has
	// caught up with Serial (0: always). CatchUpMirror waits for the GPU (buttons, tests): whether it is now at the last update's serial (false
	// after a readback that failed: the whole map is read again, and the next call catches up).
	const FRoadMapMirror& GetMirror() const;
	bool IsMirrorAt(FRoadMapSerial Serial) const;
	bool CatchUpMirror() const;

	// Tests (they wait for the GPU): the queries at Queries' points (world cm); what the last update's grid dropped (items past its room,
	// boxes too big); every road or node slot's record as the GPU holds it (RoadMapRoadStride, RoadMapNodeStride float4s a slot).
	TArray<FRoadMapAnswer> QueryForTest(TConstArrayView<FRoadMapQuery> Queries) const;
	// Tests: the chords the GPU takes of curves (each a road's slot and which of its curves): RoadMapMaxSteps + 1 rows a curve, row S its
	// RoadMapChordPoint S (the map's frame) and, in w, asfloat of its RoadMapSteps; zero past its steps.
	TArray<FVector4f> ChordsForTest(TConstArrayView<FUintVector2> Curves) const;
	FUintVector2 DropsForTest() const;
	TArray<FVector4f> ReadRoadsForTest() const;
	TArray<FVector4f> ReadNodesForTest() const;
	// Tests: Put written as straight roads (FRoadMapSyntheticRoad; their records made on the CPU), Remove's keys taken out: an update like any
	// other.
	void WriteSyntheticForTest(TConstArrayView<FRoadMapSyntheticRoad> Put, TConstArrayView<uint64> Remove = {});
	// Tests: the records the mirror found outside the boxes their update logged; the change log's bounds.
	int32 LooseMissesForTest() const;
	void SetHistoryLimitsForTest(int32 InUpdates, int32 InBoxes);

private:
	struct FRoadEntry
	{
		int32 Slot = INDEX_NONE;
		uint64 StartNode = 0;
		uint64 EndNode = 0;
		int64 Cells = 0;
		// Its loose box (world cm): the change log's when it is written again or goes.
		FBox2D Reach = FBox2D(ForceInit);
		// Its flags (RoadMapFlag::Alley, Plots) and spline as last written (Retag compares).
		uint32 Flags = 0;
		uint64 Group = 0;
	};
	struct FNodeEntry
	{
		int32 Slot = INDEX_NONE;
		// The roads in the map ending on it.
		TArray<uint64> Roads;
		FVector2D At = FVector2D::ZeroVector;
		double Reach = 0.0;
		int64 Cells = 0;
	};
	// An update's entry in the change log: its count (the serial's low word), everything or its boxes.
	struct FChange
	{
		uint32 Count = 0;
		bool bAll = false;
		TArray<FBox2D> Boxes;
	};
	// What one update takes up; the mirror's state (CSRoadMapGpu.cpp).
	struct FPending;
	class FMirror;

	const FVector2D Origin;
	const TSharedRef<FRoadMapGpuData> Data;
	// Its id for its serials (unique in the process).
	const uint32 MapId;
	TMap<uint64, FRoadEntry> Roads;
	TMap<uint64, FNodeEntry> Nodes;
	TArray<int32> FreeRoadSlots;
	TArray<int32> FreeNodeSlots;
	int32 RoadHighWater = 0;
	int32 NodeHighWater = 0;
	// The grid's room: every road's and node's loose cells.
	int64 GridCells = 0;
	uint32 Updates = 0;
	TMap<FString, uint32> PrefabIds;
	TArray<FString> PrefabNames;
	// The change log, oldest first; the count of the newest update dropped from it; its bounds.
	TArray<FChange> History;
	int32 HistoryBoxes = 0;
	uint32 DroppedThrough = 0;
	int32 HistoryLimitUpdates = RoadMapHistoryUpdates;
	int32 HistoryLimitBoxes = RoadMapHistoryBoxes;
	TSharedRef<FMirror, ESPMode::ThreadSafe> Mirror;

	void TakeOut(uint64 Key, FPending& Pending);
	void PutIn(const FRoadMapRoad& Road, FPending& Pending);
	void Submit(FPending&& Pending, const FPooledGeometry* Geometry, const FTransform& NetworkToWorld);
	void Log(bool bAll, TArray<FBox2D>&& Boxes);
	// The mirror: the whole map read again (after a readback failed); what has come back landed, and (bWait) the rest waited for.
	void ReadWhole() const;
	void PumpMirror(bool bWait) const;
};
}
