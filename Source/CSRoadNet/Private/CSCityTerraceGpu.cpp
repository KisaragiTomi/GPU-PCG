#include "CSCityTerraceGpu.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityFieldActor.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "RHIGPUReadback.h"

namespace CSCity
{
bool TerracePageCellsOf(const FCSCityTerracePage* Page, const TMap<FIntPoint, int16>* Squared, int16* Out, int16& OutLevel)
{
	if (Page && Page->Cells.Num() == TerracePageSize) FMemory::Memcpy(Out, Page->Cells.GetData(), TerracePageSize * sizeof(int16));
	else
	{
		const int16 Fill = Page ? Page->Uniform : TerraceNone;
		for (int32 I = 0; I < TerracePageSize; I++) Out[I] = Fill;
	}
	if (Squared) for (const TPair<FIntPoint, int16>& Pair : *Squared) Out[(Pair.Key.Y & (TerracePageCells - 1)) * TerracePageCells + (Pair.Key.X & (TerracePageCells - 1))] = Pair.Value;
	OutLevel = Out[0];
	for (int32 I = 1; I < TerracePageSize; I++) if (Out[I] != OutLevel) return false;
	return true;
}

FTerraceResident::FTerraceResident()
	: Pool([]()
	{
		FPagePool::FConfig Config;
		Config.Layers = 1;
		Config.Side = TerracePageCells;
		Config.Bits = 16;
		Config.CellCm = TerraceCellCm;
		// No terrace, two to a word.
		Config.Empty = 0x80008000u;
		Config.bUniform = true;
		Config.Name = TEXT("CSCityTerraces.Pool");
		return Config;
	}())
{
}

void FTerraceResident::Restroked(const TArray<FIntPoint>& Pages)
{
	for (const FIntPoint& Page : Pages) MovedDirty.Add(Page);
	bPublish = true;
}

// The pages' words, page after page, into slots of their own (copy on write: never one a copy, an entry or a stroke reads), the entries
// (Into) pointing at them.
void CSCityTerraceGpu_Write(FPagePool& Pool, const TArray<FIntPoint>& Keys, TArray<uint32> Words, TMap<FIntPoint, uint32>& Into, const TMap<FIntPoint, uint32>* Also)
{
	if (Keys.Num() == 0) return;
	TArray<int32> Slots;
	Pool.BeginSlots(Keys.Num(), Also);
	for (const FIntPoint& Key : Keys)
	{
		const int32 Slot = Pool.AllocateSlot();
		Into.Add(Key, uint32(Slot) + 1u);
		Slots.Add(Slot);
	}
	Pool.Upload(Slots, MoveTemp(Words));
}

void CSCityTerraceGpu_Pack(const TArray<int16>& Cells, TArray<uint32>& Words)
{
	for (int32 W = 0; W < TerracePageWords; W++) Words.Add(uint32(uint16(Cells[2 * W])) | (uint32(uint16(Cells[2 * W + 1])) << 16));
}

void FTerraceResident::Sync(const TMap<FIntPoint, FCSCityTerracePage>& Pages)
{
	if (!bAll && Dirty.Num() == 0) return;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityTerraces_Sync);
	// Painted pages written again from the CPU's copy (not a stroke's: those are on the GPU already); a page all one level in its entry, a
	// page that went (or with no terrace left) none.
	TArray<FIntPoint> Painted;
	if (bAll)
	{
		for (auto It = Pool.Entries.CreateIterator(); It; ++It) if (!Pages.Contains(It.Key())) It.RemoveCurrent();
		Pages.GetKeys(Painted);
	}
	else for (const FIntPoint& Key : Dirty)
	{
		if (Pages.Contains(Key)) Painted.Add(Key);
		else Pool.Entries.Remove(Key);
	}
	TArray<int16> Cells;
	Cells.SetNumUninitialized(TerracePageSize);
	TArray<FIntPoint> Write;
	TArray<uint32> Words;
	for (const FIntPoint& Key : Painted)
	{
		int16 Level = TerraceNone;
		if (!TerracePageCellsOf(Pages.Find(Key), nullptr, Cells.GetData(), Level))
		{
			Write.Add(Key);
			CSCityTerraceGpu_Pack(Cells, Words);
		}
		else if (Level == TerraceNone) Pool.Entries.Remove(Key);
		else Pool.Entries.Add(Key, TerraceUniformEntry | uint32(uint16(Level)));
	}
	CSCityTerraceGpu_Write(Pool, Write, MoveTemp(Words), Pool.Entries, &Moved);
	// Their cells squaring moved go up again with the next copy.
	if (bAll) bMovedAll = true;
	else MovedDirty.Append(Dirty);
	Dirty.Reset();
	bAll = false;
	bPublish = true;
}

TSharedPtr<FTerraceFieldGpu> FTerraceResident::Update(const TMap<FIntPoint, FCSCityTerracePage>& Pages, const TMap<FIntPoint, TMap<FIntPoint, int16>>& Squared)
{
	// A stroke on: the copy from before it, so that a write running now never sees half a stroke.
	if (Pool.IsStroke()) return Latest;
	if (Latest && !bAll && !bMovedAll && !bPublish && Dirty.Num() == 0 && MovedDirty.Num() == 0) return Latest;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityTerraces_Update);
	// Painted pages dropped on the CPU (emptied), whether or not they were told of; then what changed there.
	for (auto It = Pool.Entries.CreateIterator(); It; ++It) if (!Pages.Contains(It.Key())) It.RemoveCurrent();
	Sync(Pages);
	// Pages with cells squaring moved, as the ground reads them: from the CPU's copy, where those cells or the painted ones changed. A page
	// left with none read as painted again; one all one level (none too) in its entry.
	for (auto It = Moved.CreateIterator(); It; ++It)
	{
		const TMap<FIntPoint, int16>* Squares = Squared.Find(It.Key());
		if (!Squares || Squares->Num() == 0) It.RemoveCurrent();
	}
	TArray<int16> Cells;
	Cells.SetNumUninitialized(TerracePageSize);
	TArray<FIntPoint> Write;
	TArray<uint32> Words;
	for (const TPair<FIntPoint, TMap<FIntPoint, int16>>& Pair : Squared)
	{
		if (Pair.Value.Num() == 0) continue;
		if (!bMovedAll && Moved.Contains(Pair.Key) && !MovedDirty.Contains(Pair.Key)) continue;
		int16 Level = TerraceNone;
		if (!TerracePageCellsOf(Pages.Find(Pair.Key), &Pair.Value, Cells.GetData(), Level))
		{
			Write.Add(Pair.Key);
			CSCityTerraceGpu_Pack(Cells, Words);
		}
		else Moved.Add(Pair.Key, TerraceUniformEntry | uint32(uint16(Level)));
	}
	CSCityTerraceGpu_Write(Pool, Write, MoveTemp(Words), Moved, &Moved);
	MovedDirty.Reset();
	bMovedAll = false;
	bPublish = false;
	LastWritten = Pool.Written;
	bLastNewPool = Pool.bGrew;
	Capacity = Pool.Capacity;
	Pool.Written = 0;
	Pool.bGrew = false;
	// The copy: its table, the moved pages' entries over the painted ones, and the pool as it is now.
	const FPagePool::FTable Table = Pool.MakeTable(&Moved);
	if (Table.Words.Num() == 0)
	{
		Latest = nullptr;
		return nullptr;
	}
	const TSharedPtr<FTerraceFieldGpu> Copy = MakeShared<FTerraceFieldGpu>();
	Copy->FirstPage = Table.First;
	Copy->TableSize = Table.Size;
	Pool.Hold([Weak = TWeakPtr<FTerraceFieldGpu>(Copy)]() { return Weak.IsValid(); }, Table.Slots);
	ENQUEUE_RENDER_COMMAND(CSCityTerracesPublish)([Copy, Buffers = Pool.Buffers, TableWords = Table.Words](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityTerraces.Publish"));
		GraphBuilder.QueueBufferExtraction(UploadPageWords(GraphBuilder, TableWords, TEXT("CSCityTerraces.Table")), &Copy->Table, ERHIAccess::SRVMask);
		GraphBuilder.Execute();
		if (Buffers && Buffers->Layers.Num() > 0) Copy->Pool = Buffers->Layers[0];
	});
	Latest = Copy;
	return Latest;
}

TSharedPtr<FTerraceFieldGpu> FTerraceResident::PaintedCopy()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityTerraces_PaintedCopy);
	const FPagePool::FTable Table = Pool.MakeTable(nullptr, /*bWithStroke*/ true);
	if (Table.Words.Num() == 0) return nullptr;
	const TSharedPtr<FTerraceFieldGpu> Copy = MakeShared<FTerraceFieldGpu>();
	Copy->FirstPage = Table.First;
	Copy->TableSize = Table.Size;
	Pool.Hold([Weak = TWeakPtr<FTerraceFieldGpu>(Copy)]() { return Weak.IsValid(); }, Table.Slots);
	ENQUEUE_RENDER_COMMAND(CSCityTerracesPainted)([Copy, Buffers = Pool.Buffers, TableWords = Table.Words](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityTerraces.Painted"));
		GraphBuilder.QueueBufferExtraction(UploadPageWords(GraphBuilder, TableWords, TEXT("CSCityTerraces.PaintedTable")), &Copy->Table, ERHIAccess::SRVMask);
		GraphBuilder.Execute();
		if (Buffers && Buffers->Layers.Num() > 0) Copy->Pool = Buffers->Layers[0];
	});
	return Copy;
}

FTerraceBinding BindTerraces(FRDGBuilder& GraphBuilder, const FTerraceFieldGpu* Terraces)
{
	FTerraceBinding Out;
	const bool bTable = Terraces && Terraces->Table.IsValid();
	const bool bPool = Terraces && Terraces->Pool.IsValid();
	FRDGBufferSRVRef None = nullptr;
	if (!bTable || !bPool)
	{
		static const TArray<uint32> Nothing = { 0u };
		None = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Nothing, TEXT("CSCityTerraces.None"), false, true).SRV;
	}
	Out.Table = bTable ? GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Terraces->Table))) : None;
	Out.Pool = bPool ? GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Terraces->Pool))) : None;
	if (bTable) Out.Pages = FIntVector4(Terraces->FirstPage.X, Terraces->FirstPage.Y, Terraces->TableSize.X, Terraces->TableSize.Y);
	return Out;
}

TMap<FIntPoint, TArray<int16>> ReadTerracesForTest(const TSharedPtr<FTerraceFieldGpu>& Terraces)
{
	TMap<FIntPoint, TArray<int16>> Out;
	if (!Terraces) return Out;
	TArray<uint32> Table;
	TArray<uint32> Pool;
	ENQUEUE_RENDER_COMMAND(CSCityTerracesReadForTest)([Terraces, &Table, &Pool](FRHICommandListImmediate& RHICmdList)
	{
		if (!Terraces->Table.IsValid()) return;
		const uint32 TableBytes = uint32(Terraces->Table->Desc.GetSize());
		const uint32 PoolBytes = Terraces->Pool.IsValid() ? uint32(Terraces->Pool->Desc.GetSize()) : 0u;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityTerraces.ReadForTest"));
		FRHIGPUBufferReadback TableBack(TEXT("CSCityTerraces.TableReadback"));
		FRHIGPUBufferReadback PoolBack(TEXT("CSCityTerraces.PoolReadback"));
		AddEnqueueCopyPass(GraphBuilder, &TableBack, GraphBuilder.RegisterExternalBuffer(Terraces->Table), TableBytes);
		if (PoolBytes > 0) AddEnqueueCopyPass(GraphBuilder, &PoolBack, GraphBuilder.RegisterExternalBuffer(Terraces->Pool), PoolBytes);
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !TableBack.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const void* Data = TableBack.Lock(TableBytes))
		{
			Table.SetNumUninitialized(int32(TableBytes / sizeof(uint32)));
			FMemory::Memcpy(Table.GetData(), Data, TableBytes);
			TableBack.Unlock();
		}
		if (PoolBytes == 0) return;
		for (int32 Round = 0; Round < 1000 && !PoolBack.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const void* Data = PoolBack.Lock(PoolBytes))
		{
			Pool.SetNumUninitialized(int32(PoolBytes / sizeof(uint32)));
			FMemory::Memcpy(Pool.GetData(), Data, PoolBytes);
			PoolBack.Unlock();
		}
	});
	FlushRenderingCommands();
	const FIntPoint Size = Terraces->TableSize;
	for (int32 I = 0; I < Table.Num() && I < Size.X * Size.Y; I++)
	{
		const uint32 Entry = Table[I];
		if (Entry == 0u) continue;
		TArray<int16>& Cells = Out.Add(Terraces->FirstPage + FIntPoint(I % Size.X, I / Size.X));
		Cells.SetNumUninitialized(TerracePageSize);
		if ((Entry & TerraceUniformEntry) != 0u)
		{
			for (int16& Cell : Cells) Cell = int16(uint16(Entry & 0xFFFFu));
			continue;
		}
		const int64 Base = int64(Entry - 1u) * TerracePageWords;
		for (int32 W = 0; W < TerracePageWords; W++)
		{
			// Past what came back: no terrace, which a test sees as wrong where there is one.
			const uint32 Word = Base + W < Pool.Num() ? Pool[int32(Base + W)] : 0x80008000u;
			Cells[2 * W] = int16(uint16(Word & 0xFFFFu));
			Cells[2 * W + 1] = int16(uint16(Word >> 16));
		}
	}
	return Out;
}
}
