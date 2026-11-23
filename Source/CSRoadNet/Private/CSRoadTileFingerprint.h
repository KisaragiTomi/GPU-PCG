// The road tiles' dirty detection on the GPU (CityEditGpu B1, wave 4 R, 2026-11-20; CityEditGpu_Plan.md 3.2). The user's ruling of 2026-11-18:
// deciding what is dirty is the GPU's (CSCityGpuDirty.h). The CPU says which tiles may have changed (FTileState::Candidates: the tiles of the
// roads within a ring of a road whose output may differ, and of the roads that went), which roads each of them reads, and reads back the list
// of those that did. It no longer hashes what the roads came out as (TileOutput, removed) nor reads their geometry back for that.
//
// Rules (what is implemented):
//  - A tile's fingerprint sums a term a road its mesh is made from: its own roads and every road at their nodes (its node meshes' seams and
//    its decals' receivers come from those: FTileNetwork::Around(the tile's roads, 1)). A road's term is its output, what the CPU hashed
//    before: its key (FTileRoad::Key, what was asked for), its three compositions (FRoadInstance, by identity: FAssets keeps them) and, every
//    word in order, its edge geometry and both edge-node geometries as the geometry passes left them in the sub-graph's graph. A term of the
//    tile's key and the seed (FTileState's signature: the settings) joins them. A sum (CSRoadTileFingerprint.usf), so that the roads' order
//    never shows. So a tile's fingerprint changes exactly when the CPU rule found it dirty: a road at its roads' nodes came out different,
//    came or went (a tile a road went from among them).
//  - Every road a candidate reads is in the detection sub-graph with two rings more (the sub-graph is the candidates' roads and three rings),
//    where it comes out bit for bit as in the whole network (Subgraph.Reach, Subgraph.Tiles): fingerprints from builds of different
//    sub-graphs compare. A read the sub-graph does not hold (none should) makes its tile fresh, and its fingerprint is not stored.
//  - The table is G3's (FGpuDirtyTable: one lane, 8 bytes a tile; FTileState::Fingerprints). The detection rides the sub-graph's own GPU
//    round trip (FRefineCountsReadback, whose graph runs the geometry: FRefineCountsExtra, a patch of CSRoadGpuMesh), the fingerprint pass
//    and G3's compaction (CSCityGroundFingerprint.usf's GpuDirtyCompactCS) in that graph, and the list comes back with the refinement counts,
//    polled by the job: the writes start in the tick the round trip lands, as before. StartGpuDirtyScan is not used: its scans land with
//    the city's GPU writes, at the core ticker after the actors' tick (a tick later), never in the tests' TickBuild, and its graph cannot
//    see the round trip's geometry.
//  - Two phases: the compaction compares with a copy of the table, and a build stores what it found changed only once it has committed
//    (CommitTileScan); a build dropped before (Rebuild while one waits for the GPU) leaves the table as it was. A tile given a slot whose
//    fingerprint was never stored is compared as fresh (FTileState::Unstored). A list that could not be read has every candidate changed
//    and stores none. Tiles left without roads let go of their slots.
//  - A build of everything (the first, a setting changed) forgets the table first; every tile is a candidate, so the table is full after it.
//  - The edge and node tables come back only when the tile writes read them: the CPU's lanes and decals (markings on), the preview (a build
//    of everything). Markings off, an edit's round trip brings back the counts and the list alone.
//
// Numbers: the list is 4 bytes and 32 a candidate, read back whole, against 864 bytes an entity of the sub-graph for the tables
// (EdgeGeometry 232 bytes, EdgeNodeGeometry 316, twice); the upload is 24 bytes a candidate, 4 a read and 48 a road; the table, 8 bytes a
// tile. A road's term mixes 225 words; a candidate is a thread group of 64, a road a thread. Not measured yet (estimated from the counts): a
// drag on Palmsland (256 m tiles) looks at the 4-10 tiles round the edit, a few dozen reads each.
#pragma once

#include "CSRoadTiles.h"

namespace CSRoad
{
// What a scan uploads: made on the game thread, read on the render thread (in the round trip's graph) and never changed in between.
struct FTileScanInput
{
	// A candidate: its key x, y (int), its slot, its flags (bit 0 fresh), as CSCityGpuDirty.h packs them.
	TArray<FUintVector4> Candidates;
	// A candidate: its first read, how many.
	TArray<FUintVector2> Ranges;
	// A read: the road it is (Roads, 3 a road).
	TArray<uint32> Reads;
	// 3 a road: (entity, key low, key high, 0), (edge composition low, high, start composition low, high), (end composition low, high, 0, 0).
	TArray<FUintVector4> Roads;
	// The seed's low and high words.
	FUintVector4 Seed = FUintVector4(0u, 0u, 0u, 0u);
	// The slots the table holds once these are given.
	uint32 TableSlots = 0;
};

// One detection: the candidate tiles and, once its round trip has landed (FinishTileRoundTrip), those whose fingerprint changed.
struct FTileScan
{
	TArray<CSCity::FGpuDirtyCandidate> Candidates;
	// The candidates that read a road the sub-graph does not hold: compared as fresh, their fingerprints never stored.
	TBitArray<> Incomplete;
	TSharedPtr<const FTileScanInput> Input;
	// The table's generation when the scan was made: its stores go only into that one.
	uint32 Generation = 0;
	bool bLanded = false;
	// False: the list could not be read, every candidate taken as changed (writes too much, never too little), none stored.
	bool bRead = false;
	// Indices into Candidates, and each one's new fingerprint.
	TArray<int32> Changed;
	TArray<uint64> Fingerprints;

	// The tiles found changed.
	TSet<FIntPoint> ChangedTiles() const;
};

// Game thread: the scan of Tiles, each reading its roads and the roads at their nodes (Network) in Graph, a sub-graph of Network that holds
// them all with two rings more (RoadOfSpec: its roads by spec). Each tile is given a slot in State's table. Seed: what the meshes are made
// from besides the roads (the signature).
TSharedRef<FTileScan> MakeTileScan(FTileState& State, const FTileNetwork& Network, const FGraph& Graph, const TMap<int32, int32>& RoadOfSpec, const TArray<FIntPoint>& Tiles,
	uint64 Seed);

// A sub-graph's GPU round trip for the road tiles (FRefineCountsReadback): the geometry kept, Mesh's refinement counted, the edge and node
// tables back only with bTables; with Scan, the detection in the same graph against Table, its list back with the rest.
TUniquePtr<FRefineCountsReadback> StartTileRoundTrip(FGpuGeometryInput&& Geometry, FGpuRoadMeshInput&& Mesh, TSharedPtr<const void> KeepAlive, bool bTables,
	const TSharedPtr<FTileScan>& Scan, CSCity::FGpuDirtyTable* Table);

// Game thread, once it has landed: FRefineCountsReadback::Finish, and Scan's list read.
bool FinishTileRoundTrip(FRefineCountsReadback& Readback, FGpuGeometryInput& OutGeometry, FGpuRoadMeshInput& OutMesh, FGpuGeometryResult& OutResult,
	FPooledGeometry& OutShared, FString& OutError, FTileScan* Scan);

// A build committed with the tiles Dirty (FTileState::Commit): the fingerprints Scan found changed go into State's table (render thread, in
// order with the scans after it), and the tiles left without roads let go of their slots.
void CommitTileScan(FTileState& State, const FTileScan* Scan, const TMap<FIntPoint, TArray<int32>>& Dirty);
}
