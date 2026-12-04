// The field's manual plot table on the GPU (CityLotEdit, 2026-11-27; the plan: CityLotEdit_Plan.md 2.1). The user: 「数据权威在gpu」.
//
// What it is
//  - A slot a manual building (FCSCityManualLot, CSCityManualLot.h), ManualLotStride uint4 rows (CSCityManualLots.usf has the layout): its id,
//    seed, corners (world cm, as floats), its building's box and its garage's place. A slot with no corners is empty. The slots are given out
//    by id on the game thread and never move while the id stands; one let go is given again.
//  - The GPU's copy is what counts: the edits (a building put in or replaced, moved, taken out) are events the game thread hands the render
//    thread, applied there in order (ManualEditCS), and the CPU's copy on the field (ACSCityFieldActor::ManualLots: what is saved, undone and
//    read by what still reads on the CPU) is read back once an edit is over (ReadBack). A whole table put back (a load, an undo) goes up at once.
//  - Moving is the GPU's alone: Move hands it the drag's step, it moves every point of the slot. The CPU's copy catches up when it lands.
//
// Who reads it on the GPU
//  - The road networks' plots (CSCityLotsGpu.h): a pass in every derive (and every air blocks' scan) turns the slots into reserved plots of a
//    building placed by hand (AddManualReservedRows), behind the rows the CPU packed, so that the batch plots under them are cut. Nothing the CPU
//    packs or hashes: what changed is told by the boxes the edits covered (ACSCityFieldActor::ManualLotsChanged).
//  - The plots' handles (CSCityLotHandles.h): their index and each frame's short list.
//
// Numbers: 144 B a slot; a slot moved is one event a frame (16 B up), a readback 144 B a slot touched.
#pragma once

#include "CoreMinimal.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"

#include <atomic>

class FRDGBuilder;
class FRHIGPUBufferReadback;
struct FCSCityManualLot;

namespace CSCity
{
// A slot's rows (CSCityManualLots.usf's MANUAL_STRIDE), its corners at most (as a reserved plot's, CSCityLotsGpu.cpp's).
inline constexpr int32 ManualLotStride = 9;
inline constexpr int32 ManualLotMaxCorners = 8;

// A slot's rows from a building, and the fields the GPU keeps taken back from them (its corners, box and garage; the rest is the CPU's).
void PackManualLot(const FCSCityManualLot& Lot, FUintVector4 (&Out)[ManualLotStride]);
void UnpackManualLot(const FUintVector4* Rows, FCSCityManualLot& InOut);
// The id a slot's rows hold (0: empty).
int64 ManualLotIdOf(const FUintVector4* Rows);

// What came back of a readback: each slot read and its rows.
struct FManualLotsRead
{
	TArray<int32> Slots;
	TArray<FUintVector4> Rows;
	bool bRead = false;
};

class FManualLotsGpu
{
public:
	FManualLotsGpu();
	~FManualLotsGpu();

	// Game thread. The slot of an id (INDEX_NONE: none), and the slots there are (every one up to the highest given): what the reserved rows
	// a network's passes take of it count.
	int32 SlotOf(int64 Id) const;
	int32 NumSlots() const { return HighWater; }
	int32 NumLots() const { return SlotById.Num(); }
	// A count of the edits handed out (each a change of the table on the GPU): whoever reads the table there reads it again after one.
	uint32 Serial() const { return Edits; }

	// Game thread: the edits, each on its way to the render thread at once, applied there in the order they were made.
	void Put(const FCSCityManualLot& Lot);
	void Move(int64 Id, const FVector& Delta);
	void Remove(int64 Id);
	// Every slot made again from Lots (a load, an undo): ids and slots as they come.
	void ReplaceAll(TConstArrayView<FCSCityManualLot> Lots);

	// Game thread: the slots edited since the last readback read back (nothing to read: false, nothing started). Landed runs on the game thread
	// once they are back (LandReadbacks), in order.
	bool ReadBack(TFunction<void(FManualLotsRead&&)> Landed);
	bool IsReadbackPending() const { return Readbacks.Num() > 0; }
	// Game thread: what has come back landed; bWait waits for all of it (the GPU idle first).
	void LandReadbacks(bool bWait);
	// Tests: the whole table as the GPU has it now, by slot (waits for the GPU).
	TArray<FUintVector4> ReadAllForTest() const;

	// Render thread: the table (null before the first edit), its slots (every one written so far, the empty ones too) and its room.
	struct FRender
	{
		TRefCountPtr<FRDGPooledBuffer> Table;
		uint32 Slots = 0;
		uint32 Capacity = 0;
	};
	TSharedRef<FRender, ESPMode::ThreadSafe> Rt = MakeShared<FRender, ESPMode::ThreadSafe>();

private:
	TMap<int64, int32> SlotById;
	TArray<int32> FreeSlots;
	int32 HighWater = 0;
	uint32 Edits = 0;
	// The slots edited since the last readback.
	TSet<int32> Touched;
	struct FReadback
	{
		TArray<int32> Slots;
		TFunction<void(FManualLotsRead&&)> Landed;
		// Render thread; State 0 on its way, 1 read, 2 lost.
		FRHIGPUBufferReadback* Readback = nullptr;
		TArray<FUintVector4> Rows;
		std::atomic<int32> State { 0 };
		~FReadback();
	};
	TArray<TSharedRef<FReadback, ESPMode::ThreadSafe>> Readbacks;
	int32 GiveSlot(int64 Id);
	// The edits as the render thread applies them: an op and its slot, then the rows (Put) or the step (Move).
	void Enqueue(uint32 Op, int32 Slot, const FUintVector4* Rows);
};

// Render thread: the reserved rows (CSCityLotsGpu.h's PackPolygonRows layout, LOTS_RESERVED_STRIDE rows a plot, kind Building) of every slot of
// Manual's table, relative to Origin (world cm) and grown by GrowBy (cm) besides each one's setback, written into Out from row FirstRow (in
// plots); an empty slot an empty plot. Returns how many plots it wrote (Manual's slots; 0 with no table: nothing written).
uint32 AddManualReservedRows(FRDGBuilder& GraphBuilder, const FManualLotsGpu::FRender& Manual, const FVector2D& Origin, double GrowBy, FRDGBufferRef Out, uint32 FirstRow);
// Render thread: CpuRows (Count plots, packed on the CPU) and then every slot of Manual as reserved rows (above), in one buffer; Count is then
// how many plots it holds. With no slot, CpuRows uploaded as they are (none: a one-plot buffer of nothing).
FRDGBufferRef ManualReservedBuffer(FRDGBuilder& GraphBuilder, TConstArrayView<FUintVector4> CpuRows, uint32& InOutCount, const FManualLotsGpu::FRender* Manual, const FVector2D& Origin,
	double GrowBy, const TCHAR* Name);
}
