// Dirty detection on the GPU (CityEditGpu G3, 2026-11-19; CityEditGpu_Plan.md 3.4). The user's ruling of 2026-11-18: the dirty system is the
// GPU's, deciding and writing alike. The CPU takes the edits, says which keys (tiles) may have changed, reads back the list of those that did
// and schedules the writes; it never hashes what a key reads, never compares fingerprints.
//
// The parts, for any consumer (the ground's tiles first, CSCityGroundFingerprint.h; the road tiles' outputs, B1, and the plots, C1, next):
//  - FGpuDirtyTable: a consumer's last fingerprints on the GPU, Lanes of 64 bits (two uint32) a slot, a slot a key. Slots are given on the
//    game thread (Acquire, Release); a slot given anew is fresh, and its first fingerprint counts as changed in every lane whatever the
//    buffer held there. Lanes are fingerprints of the same key that change apart (the ground: its tiles' ground and their props).
//  - A scan (StartGpuDirtyScan): its candidates (key, slot, fresh), the lanes it compares (LaneMask; a fresh slot compares all) and the
//    consumer's pass. On the render thread the scan uploads the candidates, clears a fingerprint buffer (Lanes x 2 uints a candidate) and a
//    payload buffer (a uint4 a candidate), has the consumer's pass fill them (a thread group a candidate is the way: a commutative 64-bit sum
//    over what the key reads, so that the threads' order never shows), then compacts: a thread a candidate compares each lane with the
//    table's, stores the new one, and where any compared lane changed appends (candidate, lanes changed, payload, its fingerprints) to a list.
//    Only the list and its count come back, by a readback polled with the city's GPU writes (CSCityGpuWrite.h): nothing waits, and
//    CSMeshWrite::LandMeshWrites brings it on for tests.
//  - The result lands on the game thread (Landed): the candidates, the entries that changed (their order is the atomic's: sort them if it
//    matters) and the table's generation when the scan started; a table Reset since makes that stale.
//  - What a key's pass hashes is the consumer's to say, and must be everything the writes it decides read: what it leaves out is never seen
//    to change. Its payload is the consumer's too (the ground: its cells' lowest and highest levels, for its bounds).
//
// The ground's numbers (L_NCCornerTest-sized tiles of 72 m): a candidate's group hashes ~41.6 k terrace cells, ~530 field cells and its input
// slices; a scan of every tile is a few thousand groups at most. The table is 16 bytes a tile for the ground's two lanes.
#pragma once

#include "CoreMinimal.h"
#include "CSCityGpuWrite.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"

class FRDGBuilder;

namespace CSCity
{
// The most lanes a table has.
inline constexpr int32 GpuDirtyMaxLanes = 4;

// A consumer's fingerprints on the GPU (above).
class FGpuDirtyTable
{
public:
	FGpuDirtyTable(int32 InLanes, const TCHAR* InName);

	// The table's buffer, a uint a word (slot x Lanes x 2 + lane x 2), and how many slots it holds: render thread only.
	class FGpu
	{
	public:
		TRefCountPtr<FRDGPooledBuffer> Buffer;
		uint32 Slots = 0;
	};

	const int32 Lanes;
	const TCHAR* const Name;
	const TSharedRef<FGpu> Gpu;
	// What the city's write pump counts a scan on its way by (FGpuWrite::Gpu).
	const TSharedRef<FFacadeGpu> InFlight;

	// The slot of Key, given the first time it is asked for (bOutFresh: given now).
	int32 Acquire(const FIntPoint& Key, bool& bOutFresh);
	int32 Find(const FIntPoint& Key) const;
	// Key's slot let go: given again, it is fresh.
	void Release(const FIntPoint& Key);
	// Every slot let go: what a scan on its way finds is of another generation.
	void Reset();
	int32 Num() const { return Slots.Num(); }
	// Past the highest slot ever given.
	int32 Capacity() const { return HighWater; }
	uint32 Generation() const { return Gen; }

private:
	TMap<FIntPoint, int32> Slots;
	TArray<int32> Free;
	int32 HighWater = 0;
	uint32 Gen = 1;
};

struct FGpuDirtyCandidate
{
	FIntPoint Key = FIntPoint::ZeroValue;
	int32 Slot = 0;
	bool bFresh = false;
};

// A candidate whose fingerprint changed in a lane the scan compared.
struct FGpuDirtyEntry
{
	int32 Candidate = 0;
	// The lanes it changed in.
	uint32 Mask = 0;
	// The consumer's payload, as its pass wrote it.
	FUintVector4 Payload = FUintVector4(0u, 0u, 0u, 0u);
	// Each lane's new fingerprint.
	uint64 Fingerprints[GpuDirtyMaxLanes] = {};
};

struct FGpuDirtyResult
{
	// The table's generation when the scan started: stale if it is not the table's now.
	uint32 Generation = 0;
	TArray<FGpuDirtyCandidate> Candidates;
	TArray<FGpuDirtyEntry> Dirty;
	// False: the list could not be read back. Every candidate is then in Dirty, changed in every lane, with no payload.
	bool bRead = false;
	// The consumer's own list, if its pass gave one (FGpuDirtyPassBuffers::ExtraOut), as its words; bExtraRead false: none, or not read.
	TArray<uint32> Extra;
	bool bExtraRead = false;
};

// What a consumer's pass gets in the scan's graph: the candidates (a uint4 each: key x, y as int, slot, flags: bit 0 fresh) and where it
// writes candidate c's fingerprints (Lanes x 2 uints from c x Lanes x 2) and its payload (uint4 c). Both are cleared to 0 first. A pass with
// more to say than a payload (the plots' air blocks, CSCityAirLotsGpu.h) sets *ExtraOut to a buffer of its graph (made with SourceCopy) and
// *ExtraWordsOut to how many words of it to read: it comes back with the list (FGpuDirtyResult::Extra).
struct FGpuDirtyPassBuffers
{
	FRDGBufferSRVRef Candidates = nullptr;
	FRDGBufferUAVRef Fingerprints = nullptr;
	FRDGBufferUAVRef Payloads = nullptr;
	uint32 NumCandidates = 0;
	FRDGBufferRef* ExtraOut = nullptr;
	uint32* ExtraWordsOut = nullptr;
};

struct FGpuDirtyScanDesc
{
	TArray<FGpuDirtyCandidate> Candidates;
	// The lanes compared and stored; a fresh slot's are all.
	uint32 LaneMask = 0xFFFFFFFFu;
	// Render thread, in the scan's graph: the consumer's pass.
	TFunction<void(FRDGBuilder&, TConstArrayView<FGpuDirtyCandidate>, const FGpuDirtyPassBuffers&)> AddPass;
	// Game thread, once the list is back.
	TFunction<void(FGpuDirtyResult&&)> Landed;
};

// Starts a scan of Table's keys (above). With no candidates it lands at once (an empty list), on the game thread before returning.
void StartGpuDirtyScan(FGpuDirtyTable& Table, FGpuDirtyScanDesc&& Desc);

// Tests: scans started and scans landed since the module loaded, and candidates sent to the GPU.
struct FGpuDirtyStats
{
	int64 Scans = 0;
	int64 Landed = 0;
	int64 Candidates = 0;
};
FGpuDirtyStats GpuDirtyStatsForTest();
}
