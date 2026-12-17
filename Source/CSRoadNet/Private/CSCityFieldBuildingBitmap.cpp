// The field's building bitmap (CSCityFieldBuildingBitmap.h has what it is): what the boxes and the brush draw there, the CPU's copy of it (it
// follows by readback, for saving, undo and the map only), and the map of it. None of it tells what stands there (no Changed): nothing reads the
// bitmap until the lots are made of it (CityBitmapLayout_Plan.md step 4).
#include "CSCityFieldBuildingBitmap.h"

#include "CSCityFieldActor.h"
#include "CSCityFieldBuildingMaps.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RenderingThread.h"

namespace
{
constexpr double CSCityFieldBuildingBitmap_PageCm = CSCity::BitmapCellCm * CSCity::BitmapPageCells;

int32 CSCityFieldBuildingBitmap_Cell(double World)
{
	return FMath::FloorToInt32(World / CSCity::BitmapCellCm);
}

// The cell's page and its place in the page.
FIntPoint CSCityFieldBuildingBitmap_Page(int32 X, int32 Y)
{
	return FIntPoint(X >> 6, Y >> 6);
}

int32 CSCityFieldBuildingBitmap_Index(int32 X, int32 Y)
{
	return (Y & 63) * CSCity::BitmapPageCells + (X & 63);
}

// The cells of a world box, as the field's other box tools take them: those the box's corners are in, and all between; each set to Byte.
CSCity::FPageDab CSCityFieldBuildingBitmap_BoxDab(const FBox2D& Box, uint8 Byte)
{
	CSCity::FPageDab Dab;
	Dab.Shape = CSCity::FPageDab::EShape::Box;
	Dab.First = FIntPoint(CSCityFieldBuildingBitmap_Cell(Box.Min.X), CSCityFieldBuildingBitmap_Cell(Box.Min.Y));
	Dab.Last = FIntPoint(CSCityFieldBuildingBitmap_Cell(Box.Max.X), CSCityFieldBuildingBitmap_Cell(Box.Max.Y));
	Dab.Mask = 0xFFu;
	Dab.Value = Byte;
	return Dab;
}

// What a cell looks like on the map: its storeys as the storeys map draws them (yellow to purple), no-build as the density map does (dark
// grey); nothing drawn, nothing.
FColor CSCityFieldBuildingBitmap_Color(uint8 Byte)
{
	if (Byte == CSCity::BitmapNoBuild) return CSCity::BuildingMapColor(CSCity::EBuildingMap::Density, CSCity::BuildingNoBuild);
	return CSCity::BuildingMapColor(CSCity::EBuildingMap::Storeys, Byte);
}
}

namespace CSCity
{
uint8 BuildingBitmapByte(double Value)
{
	// Below 0: no-build. Not a number, or 0: taken off. A fraction: at least a storey.
	if (Value < 0.0) return BitmapNoBuild;
	return Value > 0.0 ? uint8(FMath::Clamp(FMath::RoundToInt32(Value), 1, int32(BitmapMostStoreys))) : uint8(0);
}

int32 BuildingBitmapValue(uint8 Byte)
{
	return Byte == BitmapNoBuild ? -1 : int32(Byte);
}

FBuildingBitmapResident::FBuildingBitmapResident()
	: Pool([]()
	{
		FPagePool::FConfig Config;
		// A byte a cell, four to a word (FieldDabCS writes a word's cells together, the first in the low byte).
		Config.Layers = 1;
		Config.Side = BitmapPageCells;
		Config.Bits = 8;
		Config.CellCm = BitmapCellCm;
		Config.Empty = 0u;
		Config.Name = TEXT("CSCityBuildingBitmap.Pool");
		return Config;
	}())
{
}

void FBuildingBitmapResident::Sync(const TMap<FIntPoint, FCSCityBitmapPage>& Pages)
{
	if (!bAll && Dirty.Num() == 0) return;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityBuildingBitmap_Sync);
	// Pages written again from the CPU copy, four cells to a word as FieldDabCS reads them; a page that went, no entry.
	TArray<FIntPoint> Keys;
	if (bAll)
	{
		for (auto It = Pool.Entries.CreateIterator(); It; ++It) if (!Pages.Contains(It.Key())) It.RemoveCurrent();
		Pages.GetKeys(Keys);
	}
	else for (const FIntPoint& Key : Dirty)
	{
		if (Pages.Contains(Key)) Keys.Add(Key);
		else Pool.Entries.Remove(Key);
	}
	if (Keys.Num() > 0)
	{
		const int32 Words = Pool.Config.Words();
		TArray<uint32> Data;
		Data.SetNumZeroed(Keys.Num() * Words);
		TArray<int32> Slots;
		Pool.BeginSlots(Keys.Num());
		for (int32 I = 0; I < Keys.Num(); I++)
		{
			const TArray<uint8>& Cells = Pages[Keys[I]].Cells;
			const int32 Slot = Pool.AllocateSlot();
			Pool.Entries.Add(Keys[I], uint32(Slot) + 1u);
			Slots.Add(Slot);
			for (int32 Cell = 0; Cell < BitmapPageBytes && Cell < Cells.Num(); Cell++) Data[I * Words + (Cell >> 2)] |= uint32(Cells[Cell]) << ((Cell & 3) * 8);
		}
		Pool.Upload(Slots, MoveTemp(Data));
	}
	Dirty.Reset();
	bAll = false;
}

TMap<FIntPoint, TArray<uint8>> ReadBuildingBitmapForTest(const FBuildingBitmapResident& Resident)
{
	TMap<FIntPoint, TArray<uint8>> Out;
	const TSharedPtr<FPagePoolBuffers> Buffers = Resident.Pool.Buffers;
	if (!Buffers || Resident.Pool.Entries.Num() == 0) return Out;
	// The pool's buffer is the render thread's to hand out.
	TArray<TRefCountPtr<FRDGPooledBuffer>> Layer;
	ENQUEUE_RENDER_COMMAND(CSCityBuildingBitmapReadForTestBuffers)([Buffers, &Layer](FRHICommandListImmediate&)
	{
		if (Buffers->Layers.Num() > 0) Layer.Add(Buffers->Layers[0]);
	});
	FlushRenderingCommands();
	const TArray<TArray<uint32>> Read = ReadBuffersForTest(Layer);
	if (Read.Num() == 0) return Out;
	const int64 Words = Resident.Pool.Config.Words();
	for (const TPair<FIntPoint, uint32>& Pair : Resident.Pool.Entries)
	{
		TArray<uint8>& Bytes = Out.Add(Pair.Key);
		Bytes.SetNumZeroed(BitmapPageBytes);
		const int64 Base = int64(Pair.Value - 1u) * Words;
		for (int32 Cell = 0; Cell < BitmapPageBytes; Cell++)
		{
			const int64 At = Base + (Cell >> 2);
			if (At < Read[0].Num()) Bytes[Cell] = uint8((Read[0][int32(At)] >> ((Cell & 3) * 8)) & 0xFFu);
		}
	}
	return Out;
}
}

void ACSCityFieldActor::SetBuildingBitmapInBox(FVector2D Min, FVector2D Max, int32 Storeys)
{
	FillBuildingBitmap(FBox2D(Min.ComponentMin(Max), Min.ComponentMax(Max)), double(Storeys));
}

int32 ACSCityFieldActor::BuildingBitmapAt(FVector2D World) const
{
	EnsureCpuCopy();
	const int32 X = CSCityFieldBuildingBitmap_Cell(World.X);
	const int32 Y = CSCityFieldBuildingBitmap_Cell(World.Y);
	const FCSCityBitmapPage* Page = BitmapPages.Find(CSCityFieldBuildingBitmap_Page(X, Y));
	const int32 Index = CSCityFieldBuildingBitmap_Index(X, Y);
	return Page && Page->Cells.IsValidIndex(Index) ? CSCity::BuildingBitmapValue(Page->Cells[Index]) : 0;
}

CSCity::FBuildingBitmapResident& ACSCityFieldActor::BitmapResident() const
{
	if (!BitmapGpu) BitmapGpu = MakeShared<CSCity::FBuildingBitmapResident>();
	return *BitmapGpu;
}

void ACSCityFieldActor::FillBuildingBitmap(const FBox2D& Box, double Value)
{
	if (!Box.bIsValid) return;
	Modify();
	// One pass over the box's pages on the GPU (CSCityFieldGpu.h); the map is drawn again once the cells are back.
	WriteBox(CSCity::EPageKind::Bitmap, CSCityFieldBuildingBitmap_BoxDab(Box, CSCity::BuildingBitmapByte(Value)));
}

bool ACSCityFieldActor::PaintBuildingBitmapDab(const FVector2D& World)
{
	if (BrushChannel != ECSCityFieldChannel::BuildingBitmap) return false;
	// One pass on the GPU (FieldDabCS): a cell whose middle is within the radius takes the brush's byte. The map shows it from the pages
	// (UpdateMapPreview), then from the CPU's copy once the stroke's cells are back. The stroke's box is not kept (StrokeBox): nothing standing
	// there is told at its end.
	CSCity::FPageDab Dab;
	Dab.Centre = World;
	Dab.Radius = FMath::Max(double(BrushRadius), 0.5) * 100.0;
	Dab.Mask = 0xFFu;
	Dab.Value = CSCity::BuildingBitmapByte(double(BrushBuildingBitmap));
	BeginGpuStroke(CSCity::EPageKind::Bitmap);
	TArray<FIntPoint> Reached;
	if (BitmapResident().Pool.Dab(Dab, nullptr, &Reached))
	{
		bStrokeWrote = true;
		AddMapPreview(CSCity::EPageKind::Bitmap, Reached);
	}
	bStrokeOn = true;
	return true;
}

void ACSCityFieldActor::EraseBuildingBitmapBox(const FBox2D& Box)
{
	if (!Box.bIsValid) return;
	// Nothing on the GPU or the CPU to take off.
	if (BitmapPages.Num() == 0 && (!BitmapGpu || (BitmapGpu->Pool.Entries.Num() == 0 && !BitmapGpu->Pool.IsStroke()))) return;
	Modify();
	WriteBox(CSCity::EPageKind::Bitmap, CSCityFieldBuildingBitmap_BoxDab(Box, 0));
}

void ACSCityFieldActor::ClearBuildingBitmap()
{
	BitmapPages.Reset();
	NumBitmapPages = 0;
	BitmapResident().TouchAll();
}

void ACSCityFieldActor::DropEmptyBitmapPages()
{
	// A page with nothing drawn goes, and its entry on the GPU with it.
	for (auto It = BitmapPages.CreateIterator(); It; ++It)
	{
		bool bAny = false;
		for (const uint8 Byte : It.Value().Cells)
		{
			bAny = Byte != 0;
			if (bAny) break;
		}
		if (bAny) continue;
		BitmapResident().Touch(It.Key());
		It.RemoveCurrent();
	}
	NumBitmapPages = BitmapPages.Num();
}

void ACSCityFieldActor::LandBitmapReadback(const CSCity::FPageReadback& Readback)
{
	// A page's bytes as they are, four to a word (DropEmptyBitmapPages drops what a stroke emptied).
	const int32 Words = Readback.Words;
	for (int32 I = 0; I < Readback.Pages.Num(); I++)
	{
		TArray<uint8>& Cells = BitmapPages.FindOrAdd(Readback.Pages[I]).Cells;
		Cells.SetNumUninitialized(CSCity::BitmapPageBytes);
		const uint32* From = Readback.Data.GetData() + int64(I) * Readback.Layers * Words;
		for (int32 Cell = 0; Cell < CSCity::BitmapPageBytes; Cell++) Cells[Cell] = (Cell >> 2) < Words ? uint8((From[Cell >> 2] >> ((Cell & 3) * 8)) & 0xFFu) : uint8(0);
	}
	NumBitmapPages = BitmapPages.Num();
}

bool ACSCityFieldActor::BuildBuildingBitmapMap(TArray<FMapTile>& Out, const TSet<FIntPoint>* Skip) const
{
	if (BrushChannel != ECSCityFieldChannel::BuildingBitmap) return false;
	constexpr int32 Side = CSCity::BitmapPageCells;
	FColor Colors[256];
	for (int32 Byte = 0; Byte < 256; Byte++) Colors[Byte] = CSCityFieldBuildingBitmap_Color(uint8(Byte));
	for (const TPair<FIntPoint, FCSCityBitmapPage>& Pair : BitmapPages)
	{
		// A page the map's preview draws.
		if (Skip && Skip->Contains(Pair.Key)) continue;
		const TArray<uint8>& Cells = Pair.Value.Cells;
		if (Cells.Num() < CSCity::BitmapPageBytes) continue;
		const FVector2D Origin = FVector2D(Pair.Key) * CSCityFieldBuildingBitmap_PageCm;
		// Each row's runs of one colour. A run the row before had too (the same cells, the same colour) grows that row's tile instead of making one
		// of its own, so that a building drawn is a few tiles, not one a metre: the tile the run starting at a cell grew last row (INDEX_NONE:
		// none), and where that run ended.
		int32 Tiles[Side];
		int32 Ends[Side];
		for (int32 X = 0; X < Side; X++) Tiles[X] = INDEX_NONE;
		for (int32 X = 0; X < Side; X++) Ends[X] = 0;
		for (int32 Y = 0; Y < Side; Y++)
		{
			int32 RowTiles[Side];
			int32 RowEnds[Side];
			for (int32 X = 0; X < Side; X++) RowTiles[X] = INDEX_NONE;
			for (int32 X = 0; X < Side; X++) RowEnds[X] = 0;
			for (int32 X = 0; X < Side;)
			{
				const FColor Color = Colors[Cells[Y * Side + X]];
				int32 End = X + 1;
				while (End < Side && Colors[Cells[Y * Side + End]] == Color) End++;
				if (Color.A > 0)
				{
					int32 Index = Tiles[X];
					if (Index != INDEX_NONE && Ends[X] == End && Out[Index].Color == Color) Out[Index].Box.Max.Y = Origin.Y + double(Y + 1) * CSCity::BitmapCellCm;
					else
					{
						Index = Out.Num();
						FMapTile& Tile = Out.AddDefaulted_GetRef();
						Tile.Box = FBox2D(Origin + FVector2D(X, Y) * CSCity::BitmapCellCm, Origin + FVector2D(End, Y + 1) * CSCity::BitmapCellCm);
						Tile.Color = Color;
					}
					RowTiles[X] = Index;
					RowEnds[X] = End;
				}
				X = End;
			}
			FMemory::Memcpy(Tiles, RowTiles, sizeof(Tiles));
			FMemory::Memcpy(Ends, RowEnds, sizeof(Ends));
		}
	}
	return true;
}

bool ACSCityFieldActor::BuildingBitmapPalette(TArray<uint32>& Out) const
{
	// The map's colours by a cell's byte (CSCityFieldMap.usf looks them up by it).
	if (BrushChannel != ECSCityFieldChannel::BuildingBitmap) return false;
	Out.SetNumZeroed(256);
	for (int32 Byte = 0; Byte < 256; Byte++) Out[Byte] = CSCityFieldBuildingBitmap_Color(uint8(Byte)).DWColor();
	return true;
}

void ACSCityFieldActor::BitmapPagesReloaded()
{
	// As saved, but never a page with nothing drawn: a page is kept while anything is drawn in it. On the GPU, all of them again.
	DropEmptyBitmapPages();
	BitmapResident().TouchAll();
}

TMap<FIntPoint, TArray<uint8>> ACSCityFieldActor::BitmapOnGpuForTest() const
{
	EnsureCpuCopy();
	CSCity::FBuildingBitmapResident& Resident = BitmapResident();
	if (!Resident.Pool.IsStroke()) Resident.Sync(BitmapPages);
	return CSCity::ReadBuildingBitmapForTest(Resident);
}
