// The ground's consumer of the GPU dirty scans (CityEditGpu G3, 2026-11-19; CSCityGpuDirty.h): what a ground tile's fingerprint takes in, on the
// GPU (CSCityGroundFingerprint.usf's GroundFingerprintCS, a thread group a candidate tile).
//
// Rules and numbers (what is implemented):
//  - A tile has two lanes in its network's table (FGpuDirtyTable, GroundLanes): its ground, and its props.
//  - The ground's lane sums a term a thing its passes read (CSCityGround.usf): the terrace cells of its window (GroundTileWindow: the tile
//    and GroundTileMargin round it, every cell, as the passes read the copy; nothing else of the field: CSCityGround.h), and its
//    slices of the inputs kept on the GPU (CSCityGroundResident.h), each entry by its place in the slice (the order matters to the passes:
//    ties and cuts go to the first; not the plots', of which they only take the nearest, so that plots listed in another order are the same),
//    its record's constants and the column and row values the pack would move for this tile; each kind's count; and GroundSeed, what holds for
//    every tile (the kit's shape and materials, the tile size, the terrace step, whether there are terraces). Record offsets are not in it:
//    an element moved to another slot (the road set's free list) is the same input.
//  - The props' lane is the ground's, the prop layers' cells and the field's building styles within PropReach of the tile, and PropSeed
//    (the prop set's table). So a tile whose ground changes has its props written too.
//  - The payload is the window's lowest and highest levels (TerraceNone: no cell), which the tile's bounds take (GroundTerraceRange), and the
//    road rows' flags (CSCity::GroundRoadFlag; 0 without the road map).
//  - The copies a scan hashes (the inputs' snapshot, the terraces', the field's, the prop layers') are those the writes it decides are made
//    from: a change after it is another scan's.
//  - With the road map (CityEditGpu C3, P2; CSCity.GroundRoadMap): the roads are not the sets' (their surfaces' and borders' slices are left
//    out) but the rows the tile's write makes from the map, made the same way in a pass before (GroundRoadHashCS, CSCityGroundRoads.h) and
//    hashed place by place, with their counts and flags, into the ground's lane. A tile with more roads than its rows take (GroundRoadsMax)
//    hashes the scan's number too, and is written every scan (its write warns).
#pragma once

#include "CoreMinimal.h"
#include "CSCityGpuDirty.h"

class FRDGBuilder;

namespace CSRoad
{
class FRoadMapGpuData;
}

namespace CSCity
{
class FGroundInputsSnapshot;
class FTerraceFieldGpu;
class FFacadeFieldGpu;
class FPropFieldGpu;

// A ground tile's lanes.
enum class EGroundLane : uint8 { Ground, Props };
inline constexpr int32 GroundLanes = 2;

// What a scan of a network's ground tiles reads (above).
struct FGroundFingerprintInputs
{
	double TileCm = 0.0;
	TSharedPtr<const FGroundInputsSnapshot> Inputs;
	TSharedPtr<FTerraceFieldGpu> Terraces;
	TSharedPtr<FFacadeFieldGpu> Field;
	TSharedPtr<FPropFieldGpu> PropField;
	double PropReach = 0.0;
	uint64 GroundSeed = 0;
	uint64 PropSeed = 0;
	// CityEditGpu C3 (P2): the ground's roads from RoadMap (null: none) instead of the inputs' road sets.
	TSharedPtr<const CSRoad::FRoadMapGpuData> RoadMap;
	bool bRoadMap = false;
};

// Render thread, in a scan's graph (FGpuDirtyScanDesc::AddPass): the fingerprints and payloads of the candidates, tiles of In's.
void AddGroundFingerprintPass(FRDGBuilder& GraphBuilder, const FGroundFingerprintInputs& In, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers);

// The terrace cells a ground tile's passes read (Key, TileCm wide): those over its box and GroundTileMargin round it, the far sides' own too.
void GroundTileWindow(const FIntPoint& Key, double TileCm, FIntPoint& OutFirst, FIntPoint& OutSize);
}
