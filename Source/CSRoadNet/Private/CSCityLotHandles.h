// The plots' handles on the GPU (CityLotEdit, 2026-11-27; the plan: CityLotEdit_Plan.md 2.2; the actors: CSCityLotEditActor.h,
// CSCityLotHandleActor.h). The user: 「我希望cpu根据楼快生成可交互UI。然后我移动那些UI就可以移动楼块」, 「UI每帧从GPU读取，当楼快产生变化就更新
// 索引」, 「按摄像机距离与摄像机射线与地面的交点距离，两者作为出现距离」.
//
// Rules
//  - The index: every plot standing, a record each (its footprint's middle, its top, its source, its address there, its id), from the road
//    networks' current sets (CSCityLotsGpu.h: a piece a plot) and the field's manual table (CSCityManualLots.h), packed on the GPU. Made again,
//    whole, in the frame after a source changed (a network's layout, reslot, relist or derive started: FLotsGpu::CurrentSerial; an edit of the
//    table: FManualLotsGpu::Serial; a source came or went, or a network's base is another); else kept as it is.
//  - Each frame one pass over the index keeps the records whose top is within CameraReach of the camera, or whose middle is within FocusReach
//    of the point the middle of the view looks at on the ground (either near enough: the user's 两者作为出现距离, as the plan reads it), at
//    most MostOut, each with how near it is (the smaller share of its reach). They come back without anything waiting, a couple of frames
//    later; the handles follow the latest that landed (nearest first).
//  - No grid of cells: a thread a record each frame (~70 k on Palmsland) is less than keeping cells up to date.
//  - Three scans on their way at most: a frame that would make a fourth makes none.
// Numbers (estimates, not measured): 32 B a record of the index; the scan's list 32 B a record (MostOut of them) and 4 B, read back each frame.
// Tests: City.LotHandleScan.
#pragma once

#include "CoreMinimal.h"
#include "CSCityLotsGpu.h"
#include "CSCityManualLots.h"
#include "UObject/WeakObjectPtr.h"

#include <atomic>

class AActor;
class FRHIGPUBufferReadback;

namespace CSCity
{
// A source of plots: a road network's (its current set) or (Manual set) the field's manual table.
struct FLotHandleSource
{
	FLotsCurrentSet Plots;
	uint32 Pieces = 0;
	TSharedPtr<FManualLotsGpu::FRender, ESPMode::ThreadSafe> Manual;
	uint32 Slots = 0;
	// The actor it is of, and what moves whenever its plots may have changed.
	TWeakObjectPtr<AActor> Owner;
	uint64 Version = 0;
};

// A plot a scan kept.
struct FLotHandleRecord
{
	TWeakObjectPtr<AActor> Owner;
	bool bManual = false;
	// Its piece in the network's current set (row x 3 + piece), or its slot in the table.
	uint32 Address = 0;
	// Its id: a batch plot's (FLot::Id), or a manual building's (FCSCityManualLot::Id).
	uint64 Id = 0;
	// The middle of its top (world cm), and how near it is (0 at the camera or the focus; 1 at the reach).
	FVector Top = FVector::ZeroVector;
	float Near = 0.0f;
};

class FLotHandleScan
{
public:
	FLotHandleScan();
	~FLotHandleScan();

	// Game thread, once a frame: the index made again if the sources are not those it was made of, and a scan of it started (none while three are
	// on their way). What came back since is looked at first.
	void Scan(TArray<FLotHandleSource>&& Sources, const FVector& Camera, const FVector2D& Focus, double CameraReach, double FocusReach, int32 MostOut);
	// Game thread: the latest scan that has landed since the last call, nearest first (false: none).
	bool TakeLanded(TArray<FLotHandleRecord>& Out);
	// Tests: every scan on its way waited for (the GPU idle first); how many times the index was made.
	void LandAllForTest();
	int32 IndexBuildsForTest() const { return IndexBuilds; }

private:
	struct FRender;
	TSharedRef<FRender, ESPMode::ThreadSafe> Rt;
	struct FOwner
	{
		TWeakObjectPtr<AActor> Actor;
		bool bManual = false;
	};
	struct FScan;
	TArray<TSharedRef<FScan, ESPMode::ThreadSafe>> Scans;
	// What the index was last made of (each source's owner and version, in order) and whose records it holds.
	TArray<TPair<TWeakObjectPtr<AActor>, uint64>> Indexed;
	TSharedRef<TArray<FOwner>, ESPMode::ThreadSafe> IndexOwners;
	int32 IndexBuilds = 0;
	TArray<FLotHandleRecord> Latest;
	bool bLatest = false;
	void Poll(bool bWait);
};
}
