// The plots' handles on the GPU (CityLotEdit, 2026-11-27; the plan: CityLotEdit_Plan.md 2.2; the actors: CSCityLotEditActor.h,
// CSCityLotHandleActor.h). The user: 「我希望cpu根据楼快生成可交互UI。然后我移动那些UI就可以移动楼块」, 「UI每帧从GPU读取，当楼快产生变化就更新
// 索引」, 「按摄像机距离与摄像机射线与地面的交点距离，两者作为出现距离」.
//
// Rules
//  - The index: every plot standing, a record each (its footprint's middle, its top, its source, its address there, its id), from the road
//    networks' current sets (CSCityLotsGpu.h: a piece a plot) and the field's manual table (CSCityManualLots.h), packed on the GPU. Made again,
//    whole, in the frame after a source changed (a network's layout, reslot, relist or derive started: FLotsGpu::CurrentSerial; an edit of the
//    table: FManualLotsGpu::Serial; a source came or went, or a network's base is another); else kept as it is.
//  - Each frame one pass keeps the records whose top is within CameraReach of the camera, or whose middle is within FocusReach of the point
//    the middle of the view looks at on the ground (either near enough: the user's 两者作为出现距离, as the plan reads it), at most MostOut,
//    each with how near it is (the smaller share of its reach). They come back without anything waiting, a couple of frames later; the
//    handles follow the latest that landed: nearest first, then by id, then by source and address (one order, whatever order the GPU's atomics
//    gave them in; a Near that is not a number last).
//  - The grid (wave 12 D4, 2026-12-08; the design the user approved, D/design.md 9.1: 「抓手分网格」; CSCity.LotHandlesGrid, 1 by default):
//    the index is sorted by bucket when it is made (only then: when plots change, never a frame for nothing), square cells of 163.84 m (2^14
//    cm, so that a middle's cell is exact) folded onto 128 x 128 buckets (any world fits; cells 20.97 km apart share a bucket), and one bucket
//    more for what no cell takes (a middle or a top not finite, a middle past 2^30 cells). Each scan lists the buckets of the cells the
//    camera's and the focus's squares reach into (each its reach grown by a ten-thousandth and a centimetre at least, past what the shader's
//    floats can err; the camera's reach is to a top, never nearer than to its middle) and that last one, each bucket once, and reads only
//    their records, with the same test as a scan of every record: the same records, so after the sort the same handles in the same order, bit
//    for bit (City.LotHandlesGrid). A camera, focus or reach not finite, a square wider than the fold, or more than 1024 buckets: that scan
//    reads every record.
//  - Past MostOut, which records are kept is the GPU's atomics' to say, with or without the grid, as before it (a few hundred within reach).
//  - Three scans on their way at most: a frame that would make a fourth makes none.
// Numbers (estimates, not measured): 32 B a record of the index (Palmsland: ~70 k records, ~2.2 MB; the whole playable area's ~3.8 M pieces
// ~121 MB), the grid's 64 KiB, and while it is made as much again as the index and 128 KiB; the scan's list 32 B a record (MostOut of them)
// and 4 B, read back each frame. A scan with the grid reads the records of a few buckets (the edit tool's default reaches, 150 m and 80 m: at
// most 13 and the special one) instead of every record.
// Tests: City.LotHandles, City.LotHandlesGrid.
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
	// Its source's place in the list the scan was given, and its piece in the network's current set (row x 3 + piece) or its slot in the table.
	uint32 Source = 0;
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
	// Tests: every scan on its way waited for (the GPU idle first); how many times the index was made; the grid on or off whatever
	// CSCity.LotHandlesGrid says (unset: as it says); how many scans listed the grid's buckets.
	void LandAllForTest();
	int32 IndexBuildsForTest() const { return IndexBuilds; }
	void SetGridForTest(TOptional<bool> bGrid) { GridForTest = bGrid; }
	int32 GridScansForTest() const { return GridScans; }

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
	// What the index was last made of (each source's owner and version, in order; with the grid or not) and whose records it holds.
	TArray<TPair<TWeakObjectPtr<AActor>, uint64>> Indexed;
	bool bIndexedGrid = false;
	TSharedRef<TArray<FOwner>, ESPMode::ThreadSafe> IndexOwners;
	int32 IndexBuilds = 0;
	TOptional<bool> GridForTest;
	int32 GridScans = 0;
	TArray<FLotHandleRecord> Latest;
	bool bLatest = false;
	void Poll(bool bWait);
};
}
