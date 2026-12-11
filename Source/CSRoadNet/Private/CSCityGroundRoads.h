// The ground's roads from the road map (CityEditGpu C3, P2, 2026-11-30; CSCityGround.h has the rules): a ground tile's quads of the roads'
// surfaces and pieces of their outer edges, made on the GPU from the network's road map (CSRoadMapGpu.h) when the tile is written, and gone once
// it is (Shaders/Private/CSRoad/CSCityGroundRoads.ush does the work):
//  - Which roads: those the map holds but bridges, viaducts and tunnels (ROADMAP_ELEVATED | ROADMAP_TUNNEL, the user's 11-30). A quad or a piece is
//    the tile's when its box (relative to the tile's middle) reaches the tile and GroundTileMargin and the road's half width (at most
//    GroundRoadHalfWidthMax) round it.
//  - Their chords: a strip at the steps RoadMapOnRoad takes it at (RoadMapStripSteps), an outer edge at the steps of the strip it is a side of, so
//    that the pieces lie on the quads' very sides; the points RoadMapChordPoint's. The shader works both out itself, each operation kept apart
//    from the next (GroundRoadKeep): NVIDIA's compiler fused products into the sums after them despite precise DXIL, and the rows came out up to 8
//    ulps off the CPU's twin (2026-11-30). So the CPU's twin (GroundRoadRowsCpu) and the fingerprint's hash (GroundRoadHashCS) take the very same
//    bits as the rows, on any GPU.
//  - Their order: the roads by their centre curve's start and end (x, y), then their slots (which slot a road holds never shows); a road's quads
//    strip by strip, its pieces edge by edge, each by its steps. Quads 4 float4s (L0, R0, R1, L1), pieces 2 (A, B), as the passes read
//    GroundSurfaces and GroundBorders (CSCityGroundQuery.ush: xyz, relative to the tile's origin).
//  - A write makes them in the graph that counts and keeps them for the graph that writes (the map may change between the two), the ground's and
//    the ground props' each their own. Their room is the network's guess (FGroundRoadRoom); when it was short the count runs again on the render
//    thread with what they need (twice at the most; then they are cut, and the write tells).
//  - How many there are, and the pieces' lowest and highest z, come back with the counts (the info, GroundRoadInfoWords): the passes read the
//    counts from the info, and dispatch as many threads as there is room for.
//  - The enclosures (CityEditGpu wave 11 T; CSCityGroundEnclosure.h), where the write binds the network's (CSCity.GroundEnclosed): a piece's
//    first row keeps in .w what its side is to the ground (GroundEnclosureCode, as a float: 1 enclosed, 2 grows a band, 4 only the band
//    reaches it), its second the band's width where it grows one (cm, else 0). A road that grows a band is taken, and its pieces kept, as far
//    again as the band reaches; those beyond the reach above are marked 4 (no cut, no wall, no part of the z range: a reader takes them for
//    how far the band reaches, and nothing else). The info's flags say whether the window (the tile and GroundTileMargin round it) holds
//    enclosed ground and open ground (GroundRoadFlag::Enclosed, Open): from the pieces that meet it, or with none, from the rims' winding round
//    its middle. None bound: the rows, their info and their hashes as before, bit for bit.
#pragma once

#include "CoreMinimal.h"
#include "CSCityGround.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"

#include <atomic>

class FRDGBuilder;

namespace CSRoad
{
class FRoadMapGpuData;
struct FRoadMapMirror;
}

namespace CSCity
{
class FGroundEnclosureGpu;
struct FGroundEnclosureCpu;

// As the shader's GROUND_ROAD*: roads a tile's rows take at the most (past it they are cut and counted: GroundRoadFlag::RoadsPast), a road's half
// width as the reach takes it at the most (cm), the rows' room (quads, and pieces) at the most and at the start, grid cells a tile's reach takes a
// way at the most.
inline constexpr int32 GroundRoadsMax = 512;
inline constexpr double GroundRoadHalfWidthMax = 5000.0;
inline constexpr uint32 GroundRoadRowsMax = 65536;
inline constexpr uint32 GroundRoadRowsFirst = 2048;
inline constexpr int32 GroundRoadCellsMax = 96;
// The info's words: quads written, pieces written, quads in all, pieces in all, the written pieces' lowest and highest z (GroundRoadOrdered's
// bits), flags (GroundRoadFlag), roads taken.
inline constexpr uint32 GroundRoadInfoWords = 8;
namespace GroundRoadFlag
{
inline constexpr uint32 RoadsPast = 1u;
inline constexpr uint32 QuadsPast = 2u;
inline constexpr uint32 BordersPast = 4u;
inline constexpr uint32 CellsPast = 8u;
inline constexpr uint32 NotFinite = 16u;
// The enclosures' (none bound: neither): the window holds enclosed ground, open ground (both: an enclosure's rim runs through it).
inline constexpr uint32 Enclosed = 32u;
inline constexpr uint32 Open = 64u;
}
// What the rows are made by, for the ground's fingerprints' seed (another rule, every tile looked at again).
inline constexpr uint64 GroundRoadRowsRule = 0x4333503230313131ull;

// A tile as the passes take it: its middle less the map's origin (float: exact for tiles of whole cm), half its size, 0. The 0 has to stay 0:
// the shaders take it for the zero that keeps the chords' operations apart (CSCityGroundRoads.ush, GroundRoadKeep).
FVector4f GroundRoadTile(const FVector2D& Middle, double Size, const FVector2D& MapOrigin);
// A ground tile's middle (Key, TileCm wide), as its write's inputs have it (CSCity_Inputs: its corner and half its size).
FVector2D GroundTileMiddle(const FIntPoint& Key, double TileCm);
// The room for so many rows: a quarter more, a power of two, GroundRoadRowsFirst to GroundRoadRowsMax.
uint32 GroundRoadRoomFor(uint32 Rows);
// The info's z bits as the float they are.
float GroundRoadOrderedToFloat(uint32 Bits);

// The room a network's writes give their road rows: the most any write found (raised on the render thread as their counts come back).
struct FGroundRoadRoom
{
	std::atomic<uint32> Quads { 0 };
	std::atomic<uint32> Borders { 0 };

	FUintVector2 Get() const;
	void Saw(uint32 InQuads, uint32 InBorders);
};

// A tile's rows: made in the graph that counts, kept for the one that writes (render thread).
struct FGroundRoadRows
{
	TRefCountPtr<FRDGPooledBuffer> Surfaces;
	TRefCountPtr<FRDGPooledBuffer> Borders;
	TRefCountPtr<FRDGPooledBuffer> Info;
	FUintVector2 Room = FUintVector2(0u, 0u);
};

// A graph's view of them (null: no rows of the map's: the passes take the rows they were given).
struct FGroundRoadRowsRdg
{
	FRDGBufferRef Surfaces = nullptr;
	FRDGBufferRef Borders = nullptr;
	FRDGBufferRef Info = nullptr;
};

// Render thread: a tile's rows from Map (null, or nothing in it: none) into new buffers with Room (each at least 1, at most GroundRoadRowsMax);
// extracted into Kept when given. bReadable: they may be copied back (tests), the info always may. Enclosure: the network's enclosures, brought
// up to Map first (SetGroundEnclosureParameters; null: none bound).
FGroundRoadRowsRdg AddGroundRoadRowsPass(FRDGBuilder& GraphBuilder, const CSRoad::FRoadMapGpuData* Map, const FVector4f& Tile, FUintVector2 Room, FGroundRoadRows* Kept,
	bool bReadable = false, FGroundEnclosureGpu* Enclosure = nullptr);
// Render thread, in a scan's graph: each tile's rows hashed place by place as the fingerprint takes them (CSCityGroundFingerprint.h): 4 uints a
// tile (the two lanes, the flags, the roads). Nonce: a tile with more roads than its rows take reads as changed every scan. Enclosure: as the
// rows' (the codes, the widths and the flags hashed with them).
FRDGBufferRef AddGroundRoadHashPass(FRDGBuilder& GraphBuilder, const CSRoad::FRoadMapGpuData* Map, TConstArrayView<FVector4f> Tiles, uint32 Nonce,
	FGroundEnclosureGpu* Enclosure = nullptr);

// Tests: a tile's rows (its middle and size in the world) as the GPU makes them (waits for it; with Room, ample by default: those written), and
// as the CPU's twin makes them from a mirror of the same map: bit for bit the same (but the GPU's grid limits, which the twin takes as the GPU's
// but for a full bucket). With enclosures: the GPU's brought up to the map, the twin's built from the same mirror (its Band the GPU's).
struct FGroundRoadRowsRead
{
	TArray<FVector4f> Surfaces;
	TArray<FVector4f> Borders;
	uint32 Info[GroundRoadInfoWords] = {};
};
FGroundRoadRowsRead ReadGroundRoadRowsForTest(const TSharedPtr<const CSRoad::FRoadMapGpuData>& Map, const FVector2D& Middle, double Size,
	FUintVector2 Room = FUintVector2(GroundRoadRowsMax, GroundRoadRowsMax), const TSharedPtr<FGroundEnclosureGpu, ESPMode::ThreadSafe>& Enclosure = nullptr);
FGroundRoadRowsRead GroundRoadRowsCpu(const CSRoad::FRoadMapMirror& Mirror, const FVector2D& Middle, double Size, const FGroundEnclosureCpu* Enclosure = nullptr);
// CityEditGpu wave 11 T: the shader's GroundDefaultAt (CSCityGroundQuery.ush) from a tile's rows (Size wide; P relative to its middle, as the
// rows are), for the CPU's height (ACSRoadNetworkActor::GroundHeightAt) and the fill: whether unpainted ground there reads as level 0
// (CSCityGround.h): no further from a piece that grows a band than its width, or enclosed by the info's flags (with both, the side of the piece
// nearest it, each cut to the window). False where the rows were made with no enclosures.
bool GroundRowsDefaultAt(const FGroundRoadRowsRead& Rows, const FVector2f& P, float Size);

// The height map's fill (ACSRoadNetworkActor::FillGroundHeightMap): every ground road of a mirror (bridges, viaducts and tunnels not) as pieces
// along its driving strips (its halves, its junction shares' halves; strips 0, 1, 2, 3, 7, 8), a piece a chord: its middle line at the lower
// edge's height, the narrower end's half width, the road's grade (its centre curve's steepest control leg over 1 m of run). World cm.
void GroundFillPieces(const CSRoad::FRoadMapMirror& Mirror, TArray<FGroundRoad>& Out);
// CityEditGpu wave 11 T: the fill past the kit's Reach (CSCity.GroundEnclosed): every ground road's outer edges as the rows have them (their
// chords; GroundRoadRowsCpu), world cm, each piece with what its side is to the ground by the enclosures' twin (GroundEnclosureCode: Enclosed,
// Band) and the band's width where it grows one (cm, else 0).
struct FGroundFillBorder
{
	FVector2D A = FVector2D::ZeroVector;
	FVector2D B = FVector2D::ZeroVector;
	uint32 Code = 0;
	float Wide = 0.0f;
};
void GroundFillBorders(const CSRoad::FRoadMapMirror& Mirror, const FGroundEnclosureCpu& Enclosure, TArray<FGroundFillBorder>& Out);
}
