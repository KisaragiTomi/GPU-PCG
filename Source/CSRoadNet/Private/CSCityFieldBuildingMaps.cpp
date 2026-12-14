// The field's four building maps (CSCityFieldBuildingMaps.h has what they are): what the boxes and the brush paint there, the CPU's copy of them
// (it follows by readback, for saving, undo and the map only), the map of them, and their copy for the plots' passes. A stroke or a box tells
// what stands there once (Changed), as the 4 m field's do: the road networks lay their base out again and derive their plots there on the GPU.
#include "CSCityFieldBuildingMaps.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityFieldActor.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"

namespace
{
constexpr double CSCityFieldBuildingMaps_CellCm = ACSCityFieldActor::CellCm;
constexpr double CSCityFieldBuildingMaps_PageCm = CSCityFieldBuildingMaps_CellCm * CSCity::BuildingPageCells;

int32 CSCityFieldBuildingMaps_Cell(double World)
{
	return FMath::FloorToInt32(World / CSCityFieldBuildingMaps_CellCm);
}

// The cell's page and its place in the page.
FIntPoint CSCityFieldBuildingMaps_Page(int32 X, int32 Y)
{
	return FIntPoint(X >> 4, Y >> 4);
}

int32 CSCityFieldBuildingMaps_Index(int32 X, int32 Y)
{
	return (Y & 15) * CSCity::BuildingPageCells + (X & 15);
}

// The cells of a world box, as the 4 m field's box tools take them: those the box's corners are in, and all between; the bits of Map's byte
// set to Byte.
CSCity::FPageDab CSCityFieldBuildingMaps_BoxDab(const FBox2D& Box, uint32 Mask, uint32 Value)
{
	CSCity::FPageDab Dab;
	Dab.Shape = CSCity::FPageDab::EShape::Box;
	Dab.First = FIntPoint(CSCityFieldBuildingMaps_Cell(Box.Min.X), CSCityFieldBuildingMaps_Cell(Box.Min.Y));
	Dab.Last = FIntPoint(CSCityFieldBuildingMaps_Cell(Box.Max.X), CSCityFieldBuildingMaps_Cell(Box.Max.Y));
	Dab.Layer = 0;
	Dab.Mask = Mask;
	Dab.Value = Value;
	return Dab;
}

uint32 CSCityFieldBuildingMaps_Mask(CSCity::EBuildingMap Map)
{
	return 0xFFu << (8u * uint32(Map));
}

// What each map's bytes look like on the map: density green (sparse) to red (dense), no-build dark grey, size pale to deep blue (6 to 64 m),
// storeys yellow to purple (1 to 40), facing a hue round the wheel; nothing painted, nothing drawn.
FColor CSCityFieldBuildingMaps_Color(CSCity::EBuildingMap Map, uint8 Byte)
{
	const uint8 Alpha = 110;
	if (Byte == 0) return FColor(0, 0, 0, 0);
	if (Map == CSCity::EBuildingMap::Density && Byte == CSCity::BuildingNoBuild) return FColor(60, 60, 60, Alpha);
	auto Ramp = [Alpha](const FColor& From, const FColor& To, double T)
	{
		const double A = FMath::Clamp(T, 0.0, 1.0);
		return FColor(uint8(FMath::RoundToInt32(FMath::Lerp(double(From.R), double(To.R), A))), uint8(FMath::RoundToInt32(FMath::Lerp(double(From.G), double(To.G), A))),
			uint8(FMath::RoundToInt32(FMath::Lerp(double(From.B), double(To.B), A))), Alpha);
	};
	switch (Map)
	{
	case CSCity::EBuildingMap::Density: return Ramp(FColor(40, 200, 90), FColor(220, 60, 40), (double(Byte) - 1.0) / 99.0);
	case CSCity::EBuildingMap::Size: return Ramp(FColor(150, 210, 255), FColor(20, 40, 160), (double(Byte) - 6.0) / 58.0);
	case CSCity::EBuildingMap::Storeys: return Ramp(FColor(250, 220, 60), FColor(120, 30, 160), (double(Byte) - 1.0) / 39.0);
	case CSCity::EBuildingMap::Facing:
	{
		FColor Out = FLinearColor::MakeFromHSV8(uint8(Byte - 1), 220, 240).ToFColor(true);
		Out.A = Alpha;
		return Out;
	}
	}
	return FColor(0, 0, 0, 0);
}
}

namespace CSCity
{
bool BuildingMapOf(ECSCityFieldChannel Channel, EBuildingMap& OutMap)
{
	switch (Channel)
	{
	case ECSCityFieldChannel::BuildingDensity: OutMap = EBuildingMap::Density; return true;
	case ECSCityFieldChannel::BuildingSize: OutMap = EBuildingMap::Size; return true;
	case ECSCityFieldChannel::BuildingStoreys: OutMap = EBuildingMap::Storeys; return true;
	case ECSCityFieldChannel::BuildingFacing: OutMap = EBuildingMap::Facing; return true;
	default: return false;
	}
}

uint8 BuildingMapByte(EBuildingMap Map, double Value)
{
	switch (Map)
	{
	case EBuildingMap::Facing:
	{
		// Below 0 (or not a number): taken off. Else round the wheel, 0 and 360 the same.
		if (!(Value >= 0.0)) return 0;
		double Degrees = FMath::Fmod(Value, 360.0);
		if (Degrees < 0.0) Degrees += 360.0;
		return uint8(1 + FMath::RoundToInt32(Degrees * 255.0 / 360.0) % 255);
	}
	case EBuildingMap::Density:
		// Below 0: no-build (CityEditGpu wave 12 D3). Not a number, or 0: taken off.
		if (Value < 0.0) return BuildingNoBuild;
		return Value > 0.0 ? uint8(FMath::Clamp(FMath::RoundToInt32(Value), 1, 100)) : uint8(0);
	default:
		return Value > 0.0 ? uint8(FMath::Clamp(FMath::RoundToInt32(Value), 1, 255)) : uint8(0);
	}
}

double BuildingMapValue(EBuildingMap Map, uint8 Byte)
{
	if (Map == EBuildingMap::Facing) return Byte == 0 ? -1.0 : double(Byte - 1) * 360.0 / 255.0;
	if (Map == EBuildingMap::Density && Byte == BuildingNoBuild) return -1.0;
	return double(Byte);
}

FBuildingMapsResident::FBuildingMapsResident()
	: Pool([]()
	{
		FPagePool::FConfig Config;
		// A word a cell: the four maps' bytes.
		Config.Layers = 1;
		Config.Side = BuildingPageCells;
		Config.Bits = 32;
		Config.CellCm = ACSCityFieldActor::CellCm;
		Config.Empty = 0u;
		Config.Name = TEXT("CSCityBuildingMaps.Pool");
		return Config;
	}())
{
}

void FBuildingMapsResident::Sync(const TMap<FIntPoint, FCSCityBuildingPage>& Pages)
{
	if (!bAll && Dirty.Num() == 0) return;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityBuildingMaps_Sync);
	// Pages written again from the CPU copy, a word a cell (0 where a page has none). A page that went, no entry.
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
			const FCSCityBuildingPage& Page = Pages[Keys[I]];
			const int32 Slot = Pool.AllocateSlot();
			Pool.Entries.Add(Keys[I], uint32(Slot) + 1u);
			Slots.Add(Slot);
			for (int32 Cell = 0; Cell < Words && Cell < Page.Cells.Num(); Cell++) Data[I * Words + Cell] = Page.Cells[Cell];
		}
		Pool.Upload(Slots, MoveTemp(Data));
	}
	Dirty.Reset();
	bAll = false;
	bPublish = true;
}

TSharedPtr<FBuildingMapsGpu> FBuildingMapsResident::Update(const TMap<FIntPoint, FCSCityBuildingPage>& Pages)
{
	// A stroke on: the copy from before it, so that a pass running now never sees half a stroke.
	if (Pool.IsStroke() || (Latest && !bAll && !bPublish && Dirty.Num() == 0)) return Latest;
	if (!Latest && !bAll && !bPublish && Dirty.Num() == 0 && Pool.Entries.Num() == 0) return nullptr;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityBuildingMaps_Update);
	// Pages dropped on the CPU (emptied), whether or not they were told of; then what changed there.
	for (auto It = Pool.Entries.CreateIterator(); It; ++It) if (!Pages.Contains(It.Key())) It.RemoveCurrent();
	Sync(Pages);
	bPublish = false;
	LastWritten = Pool.Written;
	bLastNewPool = Pool.bGrew;
	Capacity = Pool.Capacity;
	Pool.Written = 0;
	Pool.bGrew = false;
	if (Pool.Entries.Num() == 0)
	{
		Latest = nullptr;
		return nullptr;
	}
	// The copy: its table, and the pool's words as they are now.
	const FPagePool::FTable Table = Pool.MakeTable();
	const TSharedPtr<FBuildingMapsGpu> Copy = MakeShared<FBuildingMapsGpu>();
	Copy->FirstPage = Table.First;
	Copy->TableSize = Table.Size;
	Pool.Hold([Weak = TWeakPtr<FBuildingMapsGpu>(Copy)]() { return Weak.IsValid(); }, Table.Slots);
	ENQUEUE_RENDER_COMMAND(CSCityBuildingMapsPublish)([Copy, Buffers = Pool.Buffers, Words = Table.Words](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityBuildingMaps.Publish"));
		GraphBuilder.QueueBufferExtraction(UploadPageWords(GraphBuilder, Words, TEXT("CSCityBuildingMaps.Table")), &Copy->Table, ERHIAccess::SRVMask);
		GraphBuilder.Execute();
		if (Buffers && Buffers->Layers.Num() > 0) Copy->Cells = Buffers->Layers[0];
	});
	Latest = Copy;
	return Latest;
}

FBuildingMapsBinding BindBuildingMaps(FRDGBuilder& GraphBuilder, const FBuildingMapsGpu* Maps)
{
	FBuildingMapsBinding Out;
	if (!Maps || !Maps->Table.IsValid() || !Maps->Cells.IsValid())
	{
		static const TArray<uint32> Nothing = { 0u };
		Out.Table = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Nothing, TEXT("CSCityBuildingMaps.None"), false, true).SRV;
		Out.Cells = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Nothing, TEXT("CSCityBuildingMaps.NoCells"), false, true).SRV;
		return Out;
	}
	Out.Table = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Maps->Table)));
	Out.Cells = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Maps->Cells)));
	Out.Box = FIntVector4(Maps->FirstPage.X, Maps->FirstPage.Y, Maps->TableSize.X, Maps->TableSize.Y);
	Out.On = 1;
	return Out;
}

TMap<FIntPoint, TArray<uint32>> ReadBuildingMapsForTest(const TSharedPtr<FBuildingMapsGpu>& Maps)
{
	TMap<FIntPoint, TArray<uint32>> Out;
	if (!Maps) return Out;
	TArray<TRefCountPtr<FRDGPooledBuffer>> Buffers;
	ENQUEUE_RENDER_COMMAND(CSCityBuildingMapsReadForTestBuffers)([Maps, &Buffers](FRHICommandListImmediate&)
	{
		Buffers = { Maps->Table, Maps->Cells };
	});
	FlushRenderingCommands();
	const TArray<TArray<uint32>> Read = ReadBuffersForTest(Buffers);
	const FIntPoint Size = Maps->TableSize;
	for (int32 I = 0; I < Read[0].Num() && I < Size.X * Size.Y; I++)
	{
		const uint32 Entry = Read[0][I];
		if (Entry == 0u) continue;
		TArray<uint32>& Words = Out.Add(Maps->FirstPage + FIntPoint(I % Size.X, I / Size.X));
		Words.SetNumZeroed(BuildingPageWords);
		const int64 Base = int64(Entry - 1u) * BuildingPageWords;
		for (int32 Cell = 0; Cell < BuildingPageWords; Cell++) if (Base + Cell < Read[1].Num()) Words[Cell] = Read[1][int32(Base + Cell)];
	}
	return Out;
}
}

void ACSCityFieldActor::SetBuildingDensityInBox(FVector2D Min, FVector2D Max, float Percent)
{
	FillBuildingMap(FBox2D(Min.ComponentMin(Max), Min.ComponentMax(Max)), uint8(CSCity::EBuildingMap::Density), double(Percent));
}

void ACSCityFieldActor::SetBuildingSizeInBox(FVector2D Min, FVector2D Max, float Metres)
{
	FillBuildingMap(FBox2D(Min.ComponentMin(Max), Min.ComponentMax(Max)), uint8(CSCity::EBuildingMap::Size), double(Metres));
}

void ACSCityFieldActor::SetBuildingStoreysInBox(FVector2D Min, FVector2D Max, int32 Storeys)
{
	FillBuildingMap(FBox2D(Min.ComponentMin(Max), Min.ComponentMax(Max)), uint8(CSCity::EBuildingMap::Storeys), double(Storeys));
}

void ACSCityFieldActor::SetBuildingFacingInBox(FVector2D Min, FVector2D Max, float Degrees)
{
	FillBuildingMap(FBox2D(Min.ComponentMin(Max), Min.ComponentMax(Max)), uint8(CSCity::EBuildingMap::Facing), double(Degrees));
}

CSCity::FBuildingMapsResident& ACSCityFieldActor::BuildingResident() const
{
	if (!BuildingGpu) BuildingGpu = MakeShared<CSCity::FBuildingMapsResident>();
	return *BuildingGpu;
}

double ACSCityFieldActor::BrushBuildingValue(uint8 Layer) const
{
	switch (CSCity::EBuildingMap(Layer))
	{
	case CSCity::EBuildingMap::Density: return double(BrushBuildingDensity);
	case CSCity::EBuildingMap::Size: return double(BrushBuildingSize);
	case CSCity::EBuildingMap::Storeys: return double(BrushBuildingStoreys);
	case CSCity::EBuildingMap::Facing: return double(BrushBuildingFacing);
	}
	return 0.0;
}

void ACSCityFieldActor::FillBuildingMap(const FBox2D& Box, uint8 Layer, double Value)
{
	if (!Box.bIsValid) return;
	Modify();
	// One pass over the box's pages on the GPU, the one byte of each cell's word (CSCityFieldGpu.h).
	const CSCity::EBuildingMap Which = CSCity::EBuildingMap(Layer);
	const uint32 Shift = 8u * uint32(Layer);
	WriteBox(CSCity::EPageKind::Building, CSCityFieldBuildingMaps_BoxDab(Box, CSCityFieldBuildingMaps_Mask(Which), uint32(CSCity::BuildingMapByte(Which, Value)) << Shift));
	Changed(Box);
}

int32 ACSCityFieldActor::FillEmptyBuildingCells(const FIntPoint& First, const FIntPoint& Size, TConstArrayView<int16> Words)
{
	if (Size.X <= 0 || Size.Y <= 0 || Words.Num() != Size.X * Size.Y) return 0;
	// The cells given a word whose word the CPU's copy, caught up, holds 0: what the pass writes unless something is painted there first.
	EnsureCpuCopy();
	TArray<int16> Given(Words.GetData(), Words.Num());
	int32 Count = 0;
	FIntPoint Key(MAX_int32, MAX_int32);
	const FCSCityBuildingPage* Page = nullptr;
	for (int32 Y = 0; Y < Size.Y; Y++)
	{
		for (int32 X = 0; X < Size.X; X++)
		{
			int16& Word = Given[Y * Size.X + X];
			if (Word == 0) continue;
			const int32 CellX = First.X + X;
			const int32 CellY = First.Y + Y;
			if (CSCityFieldBuildingMaps_Page(CellX, CellY) != Key)
			{
				Key = CSCityFieldBuildingMaps_Page(CellX, CellY);
				Page = BuildingPages.Find(Key);
			}
			const int32 Index = CSCityFieldBuildingMaps_Index(CellX, CellY);
			if (Page && Page->Cells.IsValidIndex(Index) && Page->Cells[Index] != 0u) Word = 0;
			else Count++;
		}
	}
	if (Count == 0) return 0;
	Modify();
	CSCity::FPageDab Dab;
	Dab.Shape = CSCity::FPageDab::EShape::Fill;
	Dab.First = First;
	Dab.Last = First + Size - FIntPoint(1, 1);
	Dab.Fill = Given;
	Dab.Mask = 0xFFFFu;
	if (!WriteBox(CSCity::EPageKind::Building, Dab)) return 0;
	Changed(FBox2D(FVector2D(First) * CSCityFieldBuildingMaps_CellCm, FVector2D(First + Size) * CSCityFieldBuildingMaps_CellCm));
	return Count;
}

bool ACSCityFieldActor::PaintBuildingDab(const FVector2D& World)
{
	CSCity::EBuildingMap Which;
	if (!CSCity::BuildingMapOf(BrushChannel, Which)) return false;
	const double Radius = FMath::Max(double(BrushRadius), 0.5) * 100.0;
	const FBox2D Box(World - FVector2D(Radius), World + FVector2D(Radius));
	// One pass on the GPU (FieldDabCS), a cell whose middle is within the radius taking the value in its map's byte; the map shows it from the
	// pages (UpdateMapPreview), whatever stands there is told at the stroke's end (EndPaintStroke), as for the 4 m field's channels.
	CSCity::FPageDab Dab;
	Dab.Centre = World;
	Dab.Radius = Radius;
	Dab.Mask = CSCityFieldBuildingMaps_Mask(Which);
	Dab.Value = uint32(CSCity::BuildingMapByte(Which, BrushBuildingValue(uint8(Which)))) << (8u * uint32(Which));
	BeginGpuStroke(CSCity::EPageKind::Building);
	TArray<FIntPoint> Reached;
	if (BuildingResident().Pool.Dab(Dab, nullptr, &Reached))
	{
		bStrokeWrote = true;
		AddMapPreview(CSCity::EPageKind::Building, Reached);
	}
	bStrokeOn = true;
	StrokeBox += Box;
	return true;
}

void ACSCityFieldActor::EraseBuildingBox(const FBox2D& Box)
{
	if (!Box.bIsValid) return;
	// Nothing on the GPU or the CPU to take off.
	if (BuildingPages.Num() == 0 && (!BuildingGpu || (BuildingGpu->Pool.Entries.Num() == 0 && !BuildingGpu->Pool.IsStroke()))) return;
	Modify();
	// Every byte of each cell of the box, in one pass.
	WriteBox(CSCity::EPageKind::Building, CSCityFieldBuildingMaps_BoxDab(Box, 0xFFFFFFFFu, 0u));
	Changed(Box);
}

void ACSCityFieldActor::ClearBuildingMaps()
{
	BuildingPages.Reset();
	NumBuildingPages = 0;
	BuildingResident().TouchAll();
}

void ACSCityFieldActor::DropEmptyBuildingPages()
{
	// A page with nothing painted in any map goes, and its entry on the GPU with it.
	for (auto It = BuildingPages.CreateIterator(); It; ++It)
	{
		bool bAny = false;
		for (const uint32 Word : It.Value().Cells)
		{
			bAny = Word != 0u;
			if (bAny) break;
		}
		if (bAny) continue;
		BuildingResident().Touch(It.Key());
		It.RemoveCurrent();
	}
	NumBuildingPages = BuildingPages.Num();
}

void ACSCityFieldActor::LandBuildingReadback(const CSCity::FPageReadback& Readback)
{
	// A page's words as they are (DropEmptyBuildingPages drops what a stroke emptied).
	const int32 Words = Readback.Words;
	for (int32 I = 0; I < Readback.Pages.Num(); I++)
	{
		FCSCityBuildingPage& Page = BuildingPages.FindOrAdd(Readback.Pages[I]);
		Page.Cells.SetNumUninitialized(CSCity::BuildingPageWords);
		const uint32* From = Readback.Data.GetData() + int64(I) * Readback.Layers * Words;
		for (int32 Cell = 0; Cell < CSCity::BuildingPageWords; Cell++) Page.Cells[Cell] = Cell < Words ? From[Cell] : 0u;
	}
	NumBuildingPages = BuildingPages.Num();
}

FBox2D ACSCityFieldActor::BuildingPagesBox() const
{
	FBox2D Box(ForceInit);
	for (const TPair<FIntPoint, FCSCityBuildingPage>& Pair : BuildingPages)
	{
		const FVector2D Min(Pair.Key.X * CSCityFieldBuildingMaps_PageCm, Pair.Key.Y * CSCityFieldBuildingMaps_PageCm);
		Box += Min;
		Box += Min + FVector2D(CSCityFieldBuildingMaps_PageCm);
	}
	return Box;
}

bool ACSCityFieldActor::BuildBuildingMap(TArray<FMapTile>& Out, const TSet<FIntPoint>* Skip) const
{
	CSCity::EBuildingMap Which;
	if (!CSCity::BuildingMapOf(BrushChannel, Which)) return false;
	const uint32 Shift = 8u * uint32(Which);
	for (const TPair<FIntPoint, FCSCityBuildingPage>& Pair : BuildingPages)
	{
		// A page the map's preview draws.
		if (Skip && Skip->Contains(Pair.Key)) continue;
		const TArray<uint32>& Cells = Pair.Value.Cells;
		if (Cells.Num() < CSCity::BuildingPageWords) continue;
		const FVector2D Origin(Pair.Key.X * CSCityFieldBuildingMaps_PageCm, Pair.Key.Y * CSCityFieldBuildingMaps_PageCm);
		auto ColorAt = [&Cells, Which, Shift](int32 Cell) { return CSCityFieldBuildingMaps_Color(Which, uint8((Cells[Cell] >> Shift) & 0xFFu)); };
		for (int32 Y = 0; Y < CSCity::BuildingPageCells; Y++)
		{
			// Each row's cells of one colour, as one tile.
			for (int32 X = 0; X < CSCity::BuildingPageCells;)
			{
				const FColor Color = ColorAt(Y * CSCity::BuildingPageCells + X);
				int32 End = X + 1;
				while (End < CSCity::BuildingPageCells && ColorAt(Y * CSCity::BuildingPageCells + End) == Color) End++;
				if (Color.A > 0)
				{
					FMapTile& Tile = Out.AddDefaulted_GetRef();
					Tile.Box = FBox2D(Origin + FVector2D(X, Y) * CSCityFieldBuildingMaps_CellCm, Origin + FVector2D(End, Y + 1) * CSCityFieldBuildingMaps_CellCm);
					Tile.Color = Color;
				}
				X = End;
			}
		}
	}
	return true;
}

bool ACSCityFieldActor::BuildingMapPalette(TArray<uint32>& Out, int32& OutLayer) const
{
	// The map's colours of the map the brush paints, by its byte (CSCityFieldMap.usf looks them up by the cell's byte, MapLayer its place in the
	// word).
	CSCity::EBuildingMap Which;
	if (!CSCity::BuildingMapOf(BrushChannel, Which)) return false;
	OutLayer = int32(Which);
	Out.SetNumZeroed(256);
	for (int32 Byte = 0; Byte < 256; Byte++) Out[Byte] = CSCityFieldBuildingMaps_Color(Which, uint8(Byte)).DWColor();
	return true;
}

void ACSCityFieldActor::BuildingPagesReloaded()
{
	// As saved, but never a page with nothing painted: a page is kept while anything is painted in it. On the GPU, all of them again.
	DropEmptyBuildingPages();
	BuildingResident().TouchAll();
}

TSharedPtr<CSCity::FBuildingMapsGpu> ACSCityFieldActor::GpuBuildingMaps() const
{
	// A copy of the pool on the GPU, made again when the pages changed there; while a stroke is on, the copy from before it.
	CSCity::FBuildingMapsResident& Resident = BuildingResident();
	if (!Resident.Pool.IsStroke()) EnsureCpuCopy();
	return Resident.Update(BuildingPages);
}

uint32 ACSCityFieldActor::BuildingCellForTest(int32 CellX, int32 CellY) const
{
	const FCSCityBuildingPage* Page = BuildingPages.Find(CSCityFieldBuildingMaps_Page(CellX, CellY));
	const int32 Index = CSCityFieldBuildingMaps_Index(CellX, CellY);
	return Page && Page->Cells.IsValidIndex(Index) ? Page->Cells[Index] : 0u;
}
