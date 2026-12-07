// Local updates of a road network built in square tiles of the world (FTileFrame; CSCityGrid.h, CityTiles_Plan.md: since 2026-11-27 every
// city tile runs from the world's origin along its x and y, 32 m times a power of two wide, so the road tiles line up with the ground's, the
// buildings' and the field's pages however the network lies; before, they were squares of the network's own ground plane, Unity x and z).
// A road belongs to the tile its curve's middle lies in and draws there: its edge and both node
// meshes, and its decals (a junction connector goes with its source road).
//
// A rebuild finds what to draw again without building the whole graph. A road's compositions and GPU
// geometry depend only on the roads within two rings of it, a ring being a node in common (checked
// bit for bit on Palmsland: Subgraph.Reach). So a road that came, went or asks for something
// else can change only the output of the roads within two rings of it (the affected roads), and only
// the tiles of the roads within a ring of those, and of the roads that went, can change (Candidates).
// Their roads are built again, in a sub-graph holding three rings more, and the GPU compares, tile by
// tile, what the roads at their roads' nodes come out as with the last time (CityEditGpu B1:
// CSRoadTileFingerprint.h). Every tile holding a road at a node of a road whose output changed, came
// or went is drawn again, from a sub-graph holding its roads, the roads at their nodes and two rings
// more: all of those come out as in a build of the whole network.
//
// A build may write only some of the tiles to rebuild (a batch): the others stay pending, rebuilt
// by a later build whatever its comparison finds, since the roads they hold are already committed.
//
// Rules (CityEditGpu wave 5 S, 2026-11-20; what is implemented):
//  - A road's cell is the one its middle lies in with the cells' edges taken half a metre below where they lie (CSRoadTiles_EdgeMargin): a
//    road drawn along an edge belongs to the cell on its positive side however an edit's conversion wobbles its curve, up to half a metre.
//    The sides are the world's since the tiles went to the world (2026-11-27): +x and +y (they were Unity +x and +z, the network's +x and -y).
//    Before, floor() of the middle decided it, and any wobble below the edge flipped it. L_RoadTierMini's Alley y0 lies on the edge z = 0 of
//    its 64 m cells, and ClipAlleys ends both of its parts round C Crossing on one point of C's centre line: the foot on C of the alley's
//    sample nearest the crossing (64 samples a run). C upright, that point is on the alley's line; C dragged, it is off it by up to half a
//    sample's spacing times the sine of C's tilt, either way as the samples fall: 0.3 mm after the first 25 cm, about 1 cm after 7.5 m
//    (a run of ~34 m on a 230 m road), and the parts' middles move by up to 0.7 of that. So every few rounds of dragging C all of Alley y0's parts went to
//    the row north of the edge and back, and the tiles (0, 0) and (2, 0), which hold nothing else, were emptied and filled again: their
//    components destroyed and made anew ("RoadTile_0_1 .. 0_3", "RoadTile_2_1 .. 2_3" in the 11-18 and 11-20 measurements are each one
//    tile made three times, the engine numbering its name's row anew, CSTiledMeshSet.h; the tile count went 19, 17, 19 as they did). It was
//    never the dragged road's middle crossing a border. A road drawn half a metre below an edge would flip as one on the edge did; a crossing
//    far from square widens the wobble (a 45 degree one: up to ~0.2 m, at the widest roads ~0.4 m).
//  - A tile an edit's build leaves without roads keeps its component (and its bake's) while edits go on, drawing nothing: its GPU mesh, bake
//    and decals let go (UCSMeshRenderComponent::ReleaseContent), its key in FTileState::Parked. A road dragged back over the border draws in
//    it again, into a GPU mesh made on the render thread as for any tile coming out of a bake; one dragged on over it draws in the next tile's
//    component, kept too. ACSRoadNetworkActor::ReleaseOldTiles lets the empty ones go once edits settle (EditsSettled, below). A build of
//    everything, or one that waits (Rebuild), removes them. NumTiles counts the tiles that draw.
//    Test Tiles.BorderDrag.
#pragma once

// ---------------------------------------------------------------------------------------------------------------------
// Design and measurements (LocalUpdateSystem_Plan.md and Docs/CS2RoadsGpu.md, folded in here and deleted on 2026-11-12):
//  - The user's rulings (2026-10-25): the alley layout is generated once and never again (ACSCityAlleyRegion stores it as
//    Tier = Alley splines); main roads only cut and join alleys (ClipAlleys, derived at every build with CS2's own T and
//    cross junctions, alley splines untouched); reserved plots are left before generation; updates go tile by tile. Nothing is
//    made again for the whole network once edits stop (CityEditGpu C3 P7, 2026-12; until then the traffic preview and the
//    bridge piers were, 0.3 s after the edits stopped, user 10-28). What follows the roads takes each edit as its detection
//    lands: the road map (CSRoadMapGpu.h), the traffic's lane table road by road (CSRoadLanesGpu.h) and the terrain layer, from
//    the map (CSRoadTerrainLayer.h); the bridge piers keep their place while editing (user 10-28, kept 11-30) and are laid out
//    again island by island once edits settle (CSRoadBridgePiers.h). The one piece of whole-network work left then is the lane
//    table written whole when an edit's update left it out of step (ACSRoadNetworkActor::StartLaneResync). Edits settle when no
//    build is on or asked for and none has been for EditsSettleSeconds (ACSRoadNetworkActor::EditsSettled): the piers, the lane
//    resync, the street plots' reslot, the road tiles left empty, and the terrain layer's whole merges and deferred collision
//    wait for it.
//  - Roads and nodes carry no ids: snapshot ids become indices on load and owners were removed (10-29), so an edit does not
//    renumber the rest. A batch writes at most MaxTilesPerBatch tiles (default 16; buildings have their own cap); an edit
//    writes only the tiles it and earlier edits dirtied, the backlog follows a batch a frame, nearest the camera first.
//  - Detection sub-graph = the candidate tiles' roads + 3 rings, which after an edit serves the drawing too; drawing sub-graph =
//    the batch's roads, the roads at their nodes and 2 rings more. Tiles drawn from them equal a whole-network build road for
//    road (tests Tiles.Actor, Tiles.Subgraph).
//  - Tick never waits for the GPU (test Tiles.NoWait counts blocking flushes): the build is a task (FCSRoadNetworkActor_
//    TileJob) whose GPU round trips poll a copy once a frame; tile meshes go through CSMeshWrite::WriteMeshAsync. Rebuild() (button,
//    Python, tests) still waits.
//  - Palmsland as splines (5,667 roads, 771 tiles of 256 m, 10-28/29): whole build 1.2-1.5 s; tiles from scratch 15-25 s over
//    53 frames; moving one spline point 5 m 57-66 ms (two road tiles, one building tile); nothing changed 58-78 ms. Before
//    sub-graphs one point cost ~240 ms and, with the GPU busy elsewhere, up to 0.9 s.
//  - Why batches: D3D12's upload heap is recycled ~20 frames late and RDG's pooled buffers ~30; writing every tile in one
//    frame (each re-uploading the whole geometry) ran Palmsland out of video memory (10-27).
//  - Since 2026-11-12 the tiles themselves are a UCSTiledMeshSet of ComputeShaderGenerator (CSTiledMeshSet.h: what
//    happens when TileSize changes, the budget's count) of UCSMeshRenderComponents (each draws its mesh as a GPU mesh or
//    frozen into Nanite, and decides which); this file keeps what is the roads' own: which roads a tile holds and which
//    tiles an edit dirties.
//  - Left: drawing all dirty tiles in one set of RDG graphs; converting only the edited splines (done on 10-30 as
//    FSplineNetworkCache, verify with bVerifyIncremental); a road very long dirties every tile it crosses; no conflict report
//    when a main road covers a reserved plot. (One upload of the composition meshes for all tiles: done 11-20, CityEditGpu B2,
//    CSRoadGpuMesh.h.)
// ---------------------------------------------------------------------------------------------------------------------

#include "CSCityGpuDirty.h"
#include "CSRoadGpuMesh.h"

namespace CSRoad
{
struct FSplineNetworkDiff;
struct FSavedNetwork;
// Edits settle once no build has been on or asked for this long, in seconds (ACSRoadNetworkActor::EditsSettled; the rules above): what waits for
// edits to stop goes then.
inline constexpr double EditsSettleSeconds = 0.3;
// One road as the tiles see it, taken from its spec and nodes alone.
struct FTileRoad
{
	// What was asked for: prefab, curve, data and both nodes' data (a repeat gets its own key).
	uint64 Key = 0;
	FIntPoint Tile = FIntPoint::ZeroValue;
	// Its nodes, by position.
	uint64 StartNode = 0;
	uint64 EndNode = 0;
	int32 SavedStart = INDEX_NONE;
	int32 SavedEnd = INDEX_NONE;
};

// Where a network's road tiles are (CityTiles_Plan.md, CSCityGrid.h): squares of the world from its origin along its x and y, TileCm wide,
// however the network lies; a road's from its curve's middle (Unity metres of the network's space) taken into the world.
struct FTileFrame
{
	FTransform NetworkToWorld = FTransform::Identity;
	double TileCm = 25600.0;

	FTileFrame() = default;
	FTileFrame(const FTransform& InNetworkToWorld, double InTileCm) : NetworkToWorld(InNetworkToWorld), TileCm(InTileCm) {}
	// The tile a point of the network's space (Unity metres: x, y up, z) is in, the tiles' edges taken EdgeCm below where they lie.
	FIntPoint TileOf(const FVector& UnityMetres, double EdgeCm) const;
	bool operator==(const FTileFrame& Other) const { return TileCm == Other.TileCm && NetworkToWorld.Equals(Other.NetworkToWorld, 0.0); }
};

// A network's roads in spec order, and which of them meet: a node in common.
class FTileNetwork
{
public:
	TArray<FTileRoad> Roads;
	// This build's changes, only when the previous index was patched in place.
	bool bIncremental = false;
	int32 KeysBuilt = 0;
	TArray<int32> ChangedRoads;
	TArray<FTileRoad> PreviousRoads;

	void Build(const TArray<FRoadSpec>& Specs, const TArray<FSavedNode>& Nodes, const FTileFrame& Frame);
	bool Patch(const TArray<FRoadSpec>& Specs, const TArray<FSavedNode>& Nodes, const FTileFrame& Frame, const FSplineNetworkDiff& Diff);
	bool ContainsKey(uint64 Key) const { return ByKey.Contains(Key); }
	TArray<int32> InTiles(const TSet<FIntPoint>& Tiles) const;
	const TArray<int32>* InTile(const FIntPoint& Tile) const { return AtTile.Find(Tile); }
	const TArray<int32>* At(uint64 Node) const { return AtNode.Find(Node); }
	void AllTiles(TSet<FIntPoint>& Out) const;
	// The roads within Rings rings of Roads and of the given nodes (a road at one of those nodes is one
	// ring from them), Roads included; in spec order.
	TArray<int32> Around(const TArray<int32>& From, const TSet<uint64>& Nodes, int32 Rings) const;

private:
	TMap<uint64, TArray<int32>> AtNode;
	TMap<int32, TArray<int32>> AtSavedNode;
	TMap<FIntPoint, TArray<int32>> AtTile;
	TMap<uint64, int32> ByKey;
	FTileFrame Frame;
	bool bRepeatedKeys = false;
	void Index(int32 Road);
	void Unindex(int32 Road);
};

class FTileState
{
public:
	// Kept between builds: the meshes of compositions FAssets has made.
	FCompositionMeshCache Compositions;
	// CityEditGpu B1 (CSRoadTileFingerprint.h): each tile's last fingerprint on the GPU, a slot a tile, one lane; and the tiles given a slot
	// whose fingerprint was never stored (the build that scanned them dropped before it committed), compared as fresh.
	CSCity::FGpuDirtyTable Fingerprints { 1, TEXT("CSRoad.TileFingerprints") };
	TSet<FIntPoint> Unstored;
	// CityEditGpu B1, tests: what the last build in tiles did: the tiles it had the GPU look at, those the list the GPU sent back named
	// changed (sorted), the GPU round trips it waited for, and the ticks it waited.
	int32 LastScanned = 0;
	TArray<FIntPoint> LastFound;
	int32 LastRoundTrips = 0;
	int32 LastWaitTicks = 0;
	// CityEditGpu wave 5 S: the tiles an edit's build left without roads whose components the network keeps, drawing nothing, until edits settle
	// (ACSRoadNetworkActor::ReleaseOldTiles); one that gets roads again draws in the component it had.
	TSet<FIntPoint> Parked;
	// CityEditGpu wave 9 F8: the tiles whose writes left decals to fit, for the next round (ACSRoadNetworkActor::TickAllDecalFits): it looks at
	// those, not every tile. A tile listed whose decals went since has none to fit.
	TSet<FIntPoint> DecalFits;

	// The index moves into a job, then back after commit; no full-array copy on a drag.
	void Prepare(const TSharedPtr<const FSavedNetwork>& Snapshot, const FSplineNetworkDiff* Diff, const FTileFrame& Frame, FTileNetwork& Out);
	void KeepNetwork(FTileNetwork&& Network, const TSharedPtr<const FSavedNetwork>& Snapshot);

	// Signature: whatever else the meshes are made from (tile size, transform, materials, settings);
	// when it differs from the last build's, everything is rebuilt.
	bool Matches(uint64 Signature) const { return bValid && LastSignature == Signature; }
	// The roads whose output may differ from the last build's: those within two rings of a road that
	// came, went or asks for something else. In spec order.
	TArray<int32> Affected(const FTileNetwork& Network) const;
	// The tiles of the roads that went.
	TSet<FIntPoint> TilesGone(const FTileNetwork& Network) const;
	// The tiles whose meshes may differ from the last build's, which the GPU compares (CityEditGpu B1): those of the roads within a ring of
	// Affected (a tile is drawn from its roads and the roads at their nodes), and those of the roads that went. By row, then column.
	TArray<FIntPoint> Candidates(const FTileNetwork& Network, const TArray<int32>& Affected) const;
	// The tiles to rebuild, each with the roads drawn in it (spec order; an empty list removes the tile):
	// Changed, the tiles the GPU found a road at their roads' nodes came out different in, came or went
	// (CSRoadTileFingerprint.h), and the tiles of the roads that went (fresh); then those left pending, the
	// ones an edit dirtied first. Each part in FCSTileGrid::Before's order. bEverything: every tile, Existing
	// (the tiles drawn now) included, and none counts as an edit's. OutEdited: how many of the first are an
	// edit's, this one's or an earlier one's; OutFresh: how many are this one's.
	TMap<FIntPoint, TArray<int32>> Dirty(const FTileNetwork& Network, const TSet<FIntPoint>& Changed, bool bEverything, const TArray<FIntPoint>& Existing,
		int32& OutEdited, int32& OutFresh, const FVector2D* Focus = nullptr) const;
	// The network as built; of the dirty tiles, Written were rebuilt and the others stay pending, the first
	// NumEdited of them still an edit's. (The fingerprints the GPU found go into its table with CommitTileScan.)
	void Commit(const FTileNetwork& Network, uint64 Signature, const TMap<FIntPoint, TArray<int32>>& Dirty, int32 NumEdited, const TArray<FIntPoint>& Written);
	// The next build rebuilds everything, the fingerprints forgotten.
	void Reset();
	// CityEditGpu B1: every tile's fingerprint forgotten (a build of everything): each is compared as fresh.
	void ForgetFingerprints();
	int32 NumPending() const { return Pending.Num(); }
	// Whether a tile was left for a later build.
	bool IsPending(const FIntPoint& Tile) const { return Pending.Contains(Tile); }

private:
	FTileNetwork Indexed;
	TWeakPtr<const FSavedNetwork> IndexedSnapshot;
	// The roads as last committed, by key (what they came out as is the GPU's: Fingerprints).
	TMap<uint64, FTileRoad> Last;
	TSet<FIntPoint> Pending;
	// Of the pending tiles, those an edit dirtied: they go before the rest.
	TSet<FIntPoint> Edited;
	uint64 LastSignature = 0;
	bool bValid = false;
};

// The mesh instances a tile writes: its roads' edge and node instances, drawn; and (OutContext) as the
// receivers of its fitted decals, the edge instance and the node instance there of every other road at
// their nodes. Roads: FGraph::Roads indices; RoadOfEntity: FGraph::Roads index per entity (INDEX_NONE
// for nodes).
void TileInstances(const FGraph& Graph, const TArray<int32>& RoadOfEntity, const TArray<int32>& Roads, TArray<FGpuInstanceRef>& OutDrawn, TArray<FGpuInstanceRef>* OutContext);
}
