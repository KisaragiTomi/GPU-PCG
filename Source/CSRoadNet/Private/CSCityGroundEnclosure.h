// The ground's enclosures (CityEditGpu wave 11 T, 2026-12-07; the user's: unpainted ground the roads close in reads as level 0, and so does a
// band along the roads that close nothing in, CSCityGround.h): which sides of a network's ground roads lie in an area its roads close round,
// and which grow a band, worked out on the GPU from the network's road map (CSRoadMapGpu.h) whenever the map changes
// (Shaders/Private/CSRoad/CSCityGroundEnclosure.usf does the work; CSCityGroundEnclosure.ush holds what the ground's passes ask).
//
// Rules (what is implemented):
//  - The graph: the map's ground roads (valid, neither elevated nor a tunnel: bridges, viaducts and tunnels cut no ground, the user's 11-30,
//    so they close nothing in), each an edge along its centre curve between its two nodes, which list their roads in order of their way out
//    (CSRoadMap.usf). Alleys count; the field's paths are not in the map. Each network on its own: what only two networks' roads together
//    close in is not enclosed (11-12: each actor looks after its own).
//  - Half-edges: H = 2 slot is the road from its start to its end, 2 slot + 1 back. A face lies on a half-edge's left as the plane turns (x
//    right, y up), which is the road's right as the build has it (the world's x forward, y right). A half-edge's next is, at the node it
//    reaches, the first ground road clockwise from its own way back (none, a dead end: itself back). A face's turning (along its half-edges'
//    chords, the map's of their centre curves, and at their nodes, from the ways the nodes hold; 65536 units a radian, each half-edge's
//    rounded) is +2 pi for a bounded face and -2 pi for the outside of a connected part of the graph: bounded when its sum is above 0. A sum
//    more than a quarter turn off a whole one is counted odd (roads that cross without a node and the like); a node that does not list a road
//    that ends on it is taken as its dead end and counted (Unlisted).
//  - Enclosed: a bounded face, and the outside of a part of the graph that lies within a bounded face of another part. A part's nest is the
//    winding round a point 1 cm left of the middle of the first chord of its outside's least half-edge of the rims (the roads with one side
//    bounded and the other not), each taken the way that has its bounded side on its left (a ray to +x, the crossings counted half open, the
//    side from the sign of a cross product: no division). So a dead end within a loop has both sides enclosed, one outside neither, and a road
//    or a little network within a loop both.
//  - The band (the user's, 12-07: a road that closes nothing in grows ground a little way out to either side; 12-16: so does a network's
//    outer ring, outwards): the sides GroundEnclosureBandSides (CSCityGroundEnclosure.ush) gives, the one place that says which: every side of
//    a ground road that is not enclosed. A dead end, an open block, a lone road, both sides; a rim of a network's outside, the side away from
//    what it bounds; a road within an enclosure, or a rim nested within another part, none. How far out (cm from the road's outer edge,
//    GroundEnclosureBandMax at the most) is the network's, given when its enclosures are made; the road rows carry it with each piece
//    (CSCityGroundRoads.h).
//  - A road slot's bits (GroundEnclosureBit): its left side enclosed, its right side, a rim, a rim bounded on its left, a ground road, its
//    left side grows a band, its right side. Kept on the GPU by slot with the rims' list (FGroundEnclosureGpu) for the ground's road rows to
//    read (CSCityGroundRoads.ush); an outer edge's side from GroundEnclosureBorderRight (its start share's outer curves are the junction's: their
//    left is the road's right).
//  - Each update reads back a block (FGroundEnclosureLanded, world cm): its counts (GroundEnclosureStat); the flips, the box of the roads whose
//    sides or bands changed or that moved with a side enclosed and the other not or with a band, before and after (the ground there may have
//    changed far from any road the map's change log holds: a loop closed or opened, a rim dragged; a reader widens it by the band); each
//    outside's box of its rims (where the enclosures lie, GroundEnclosureFacesMax of them at the most) and the box of every rim; each band
//    road's box (GroundEnclosureBandsMax at the most) and the box of every one (a reader widens them by the band).
//  - Only with CSCity.GroundEnclosed (1 by default, the user's of 2026-12-16; wave 11 step 6): with it 0 the ground makes none and binds none,
//    and its road rows and their hashes are as they were without, bit for bit.
//  - The CPU's twin (FGroundEnclosureCpu) makes the same bits and rims from the map's mirror (the faces' signs and the nests do not hang on an
//    ulp: the angles are each side's own atan2), and WindingAt the same winding as the GPU's at a point, bit for bit (the same chords and
//    products, each rounded on its own).
//
// Numbers (estimates): Palmsland's ~5.7 k roads are ~11.4 k half-edges: an update is some 20 small dispatches (the jumps' rounds, 14 there,
// the most of them), a few tenths of a millisecond; ~6 uints a half-edge while it runs (~270 KB), the bits, boxes and rims kept (~140 KB),
// the block 32 KB. Every loop of the passes has a bound whatever the data: a node's 16 roads, a curve's 32 chords, 2^20 rims, the jumps'
// ceil(log2) rounds.
#pragma once

#include "CoreMinimal.h"
#include "HAL/CriticalSection.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"
#include "ShaderParameterStruct.h"

#include <atomic>

class FRDGBuilder;

namespace CSRoad
{
class FRoadMapGpuData;
struct FRoadMapMirror;
}

// What a pass binds to read the enclosures (CSCityGroundEnclosure.ush), set by CSCity::SetGroundEnclosureParameters.
BEGIN_SHADER_PARAMETER_STRUCT(FCSCityGroundEnclosureParameters, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, GroundEnclosureBits)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, GroundEnclosureRims)
	SHADER_PARAMETER(uint32, GroundEnclosureSlots)
	SHADER_PARAMETER(uint32, GroundEnclosureOn)
	SHADER_PARAMETER(float, GroundEnclosureBand)
END_SHADER_PARAMETER_STRUCT()

namespace CSCity
{
// A road slot's bits (the shader's GROUND_ENCLOSURE_*).
namespace GroundEnclosureBit
{
inline constexpr uint32 Left = 1u;
inline constexpr uint32 Right = 2u;
inline constexpr uint32 Rim = 4u;
inline constexpr uint32 RimLeft = 8u;
inline constexpr uint32 Ground = 16u;
inline constexpr uint32 BandLeft = 32u;
inline constexpr uint32 BandRight = 64u;
}
// What an outer edge's side is to the ground (the shader's GROUND_ENCLOSURE_CODE_*; the road rows keep it with each piece).
namespace GroundEnclosureCode
{
inline constexpr uint32 Enclosed = 1u;
inline constexpr uint32 Band = 2u;
inline constexpr uint32 BandOnly = 4u;      // the rows': a piece only the band reaches, beyond the reach the ground is cut within
inline constexpr uint32 OutLeft = 8u;       // with Band: the band lies on the piece's left as the plane turns (its curve a strip's right one)
}
// The outer edges (CSRoadMapCommon.ush's eight) on a road's right: 1, 3 (its halves'), 4 (its start share's, the junction's left) and 7.
inline constexpr uint32 GroundEnclosureBorderRight = 0x9Au;
// The outer edges that are a strip's right curve (CSCityGroundRoads.ush's GroundRoadBorderStrip): 1, 3, 5, 7. A piece runs along its strip,
// so the ground beyond such an edge (a band's way out) lies on its left as the plane turns, beyond the others' on their right.
inline constexpr uint32 GroundEnclosureBorderOutLeft = 0xAAu;
// A rim's entry: its slot, with this where it is taken from its end to its start (its bounded side its left).
inline constexpr uint32 GroundEnclosureReversed = 0x80000000u;
// The most rims a winding looks at.
inline constexpr uint32 GroundEnclosureMaxRims = 1048576u;
// The widest band (cm; GROUND_ENCLOSURE_BAND_MAX).
inline constexpr float GroundEnclosureBandMax = 20000.0f;
// The block's counts.
namespace GroundEnclosureStat
{
inline constexpr int32 Unlisted = 0;    // half-edges the node they reach does not list (taken as dead ends)
inline constexpr int32 NotFinite = 1;   // half-edges whose turning is not a number or infinite (taken as none)
inline constexpr int32 Bounded = 2;     // bounded faces
inline constexpr int32 Outsides = 3;    // outsides: the graph's connected parts
inline constexpr int32 Nested = 4;      // outsides within a bounded face of another part
inline constexpr int32 Rims = 5;        // rims
inline constexpr int32 Odd = 6;         // faces that do not turn once round (within a quarter turn)
inline constexpr int32 FacesPast = 7;   // outsides with rims past GroundEnclosureFacesMax (in the box of every rim only)
inline constexpr int32 Bands = 8;       // roads that grow a band
inline constexpr int32 BandsPast = 9;   // of them, those past GroundEnclosureBandsMax (in the box of every one only)
inline constexpr int32 Num = 10;
}
// The block (the shader's ENCLOSURE_BLOCK_*): the counts (16 words), the flips' box, the box of every rim, the box of every band road, how
// many outsides have rims and how many band roads a box, the outsides' boxes, the band roads' boxes.
inline constexpr int32 GroundEnclosureFacesMax = 1024;
inline constexpr int32 GroundEnclosureBandsMax = 1024;
inline constexpr uint32 GroundEnclosureBlockFlips = 16u;
inline constexpr uint32 GroundEnclosureBlockRimmed = 20u;
inline constexpr uint32 GroundEnclosureBlockBanded = 24u;
inline constexpr uint32 GroundEnclosureBlockFaces = 28u;
inline constexpr uint32 GroundEnclosureBlockBandCount = 29u;
inline constexpr uint32 GroundEnclosureBlockFaceBoxes = 32u;
inline constexpr uint32 GroundEnclosureBlockBandBoxes = GroundEnclosureBlockFaceBoxes + 4u * uint32(GroundEnclosureFacesMax);
inline constexpr uint32 GroundEnclosureBlockWords = GroundEnclosureBlockBandBoxes + 4u * uint32(GroundEnclosureBandsMax);
// A turning's units a radian; a whole turn (2 pi) in them, and the slack a face is counted as turning once round within (a quarter turn).
inline constexpr float GroundEnclosureTurnUnits = 65536.0f;
inline constexpr int32 GroundEnclosureTurnFull = 411775;
inline constexpr int32 GroundEnclosureTurnQuarter = 102944;

// CSCity.GroundEnclosed: whether the ground reads the enclosures and the bands (1, the default, the user's of 2026-12-16).
bool GroundEnclosedOn();

// GroundEnclosureBandSides (CSCityGroundEnclosure.ush), the one place that says which sides of a road grow a band: from its bits as they
// are without, the band's bits to add.
uint32 GroundEnclosureBandSidesCpu(uint32 Bits);

// What an update found, landed on the game thread (FGroundEnclosureGpu::TakeLanded). World cm.
struct FGroundEnclosureLanded
{
	uint64 Serial = 0;                      // the road map's serial it was made from
	bool bFirst = false;                    // the first update (or one after others were lost): what was enclosed before is not known
	bool bRead = false;                     // false: its block could not be read back (everything below empty; take everything as changed)
	uint32 Stats[GroundEnclosureStat::Num] = {};
	FBox2D Flips = FBox2D(ForceInit);      // the roads whose sides or bands changed, or that moved with them: before and after
	FBox2D Rimmed = FBox2D(ForceInit);     // every rim
	TArray<FBox2D> Faces;                   // each outside's rims (GroundEnclosureFacesMax at the most; the rest in Rimmed only)
	FBox2D Banded = FBox2D(ForceInit);     // every road that grows a band (not widened by it)
	TArray<FBox2D> Bands;                   // each one (GroundEnclosureBandsMax at the most; the rest in Banded only)
};

// A network's enclosures on the GPU: render thread, but for Enqueue, TakeLanded and HasPending (game thread). Band: how far a band reaches
// from its road's outer edge (cm; 0 none), fixed for its life (another band: another one, whose first update says so).
class FGroundEnclosureGpu : public TSharedFromThis<FGroundEnclosureGpu, ESPMode::ThreadSafe>
{
public:
	explicit FGroundEnclosureGpu(float InBand = 0.0f);
	~FGroundEnclosureGpu();

	// Render thread: brought up to Map (another serial or frame than the last update's, or none yet): its passes added to GraphBuilder, its
	// block's readback queued, the bits, the boxes and the rims kept for the graphs after it (and for this one's passes after it: the same
	// buffers, registered again). Whether it ran.
	bool Update(FRDGBuilder& GraphBuilder, const CSRoad::FRoadMapGpuData& Map);
	// Game thread: an update in a graph of its own on the render thread, from Map as the render thread has it then.
	void Enqueue(const TSharedPtr<const CSRoad::FRoadMapGpuData>& Map);
	// Game thread: the updates whose blocks are back, in order. Never waits: a look is asked on the render thread for the rest. bWait (buttons,
	// tests): waits for the GPU and lands them all, those enqueued whose command has not run yet included.
	TArray<FGroundEnclosureLanded> TakeLanded(bool bWait = false);
	// Whether an update is on its way: enqueued and its command not run yet, or its block not landed.
	bool HasPending() const;
	// Render thread (a watcher's look, CSCityGpuWrite.h): what has come back read, without waiting; whether every update enqueued so far is in
	// and read (TakeLanded lands them all then).
	bool LookLanded();

	float GetBand() const { return Band; }
	// Render thread: the kept buffers (null before the first update) and the slots the bits are for.
	const TRefCountPtr<FRDGPooledBuffer>& GetBits() const { return Bits; }
	const TRefCountPtr<FRDGPooledBuffer>& GetRims() const { return Rims; }
	uint32 GetSlots() const { return Slots; }

private:
	struct FRead;

	// Render thread: what has come back read (bWait: all of it, the GPU idle by then).
	void Look(bool bWait);

	const float Band;
	TRefCountPtr<FRDGPooledBuffer> Bits;
	TRefCountPtr<FRDGPooledBuffer> Boxes;
	TRefCountPtr<FRDGPooledBuffer> Rims;
	uint32 Capacity = 0;
	uint32 Slots = 0;
	uint64 Serial = 0;
	FVector2D Origin = FVector2D::ZeroVector;
	bool bRun = false;
	// The updates' readbacks, oldest first (at most a bound: past it the oldest go, and the next one is a first); whether a look is on its way.
	mutable FCriticalSection ReadsLock;
	TArray<TSharedRef<FRead, ESPMode::ThreadSafe>> Reads;
	bool bReadsLost = false;
	std::atomic<bool> bLooking { false };
	// Updates enqueued whose command has not run: their reads are not in Reads till it has (counted down after the read is in).
	std::atomic<int32> Queued { 0 };
};

// Render thread: Out bound to Enclosure brought up to Map (FGroundEnclosureGpu::Update), or, with no enclosure or no map, to none
// (GroundEnclosureOn 0, a zero for each buffer, no band).
void SetGroundEnclosureParameters(FRDGBuilder& GraphBuilder, FGroundEnclosureGpu* Enclosure, const CSRoad::FRoadMapGpuData* Map, FCSCityGroundEnclosureParameters& Out);

// The CPU's twin (above), from a map's mirror.
struct FGroundEnclosureCpu
{
	TArray<uint32> Bits;                    // a road slot's (the mirror's slots), as the GPU's
	TArray<uint32> Rims;                    // the rims' entries in slot order (the GPU lists them in whatever order its atomics take)
	uint32 Stats[GroundEnclosureStat::Num] = {};
	float Band = 0.0f;                      // as FGroundEnclosureGpu's (cm): the road rows' twin takes it (CSCityGroundRoads.h)

	void Build(const CSRoad::FRoadMapMirror& Mirror);
	// The rims' winding round Q (the map's frame), as the GPU's GroundEnclosureWindingShare summed over a group: bit for bit.
	int32 WindingAt(const CSRoad::FRoadMapMirror& Mirror, const FVector2f& Q) const;
	// GroundEnclosureBandWidth: the band's width (cm) as the GPU takes it, 0 for none.
	float BandWidth() const;
	// GroundEnclosureBands and GroundEnclosureCodeOfBorder: whether road slot Road grows a band, and what the side of its outer edge Border is
	// to the ground (GroundEnclosureCode::Enclosed, Band, OutLeft).
	bool Bands(uint32 Road) const;
	uint32 CodeOfBorder(uint32 Road, uint32 Border) const;
};

// The shader's GroundEnclosureCross and GroundEnclosureMeetsSquare, bit for bit (CSCityGroundEnclosure.ush).
int32 GroundEnclosureCrossCpu(const FVector2f& A, const FVector2f& B, const FVector2f& Q);
bool GroundEnclosureMeetsSquareCpu(const FVector2f& A, const FVector2f& B, float E);

// Tests (they wait for the GPU): Enclosure brought up to Map and read back: its bits (its slots') and its rims' entries (as the GPU lists them).
struct FGroundEnclosureRead
{
	TArray<uint32> Bits;
	TArray<uint32> Rims;
};
FGroundEnclosureRead ReadGroundEnclosureForTest(const TSharedRef<FGroundEnclosureGpu, ESPMode::ThreadSafe>& Enclosure, const TSharedPtr<const CSRoad::FRoadMapGpuData>& Map);
}
