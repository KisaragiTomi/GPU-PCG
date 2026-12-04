// The field's ground prop layers (CSCityFieldActor.h, CSCityGroundProps.h): a type, a density and a dirt a 4 m cell, floats, -1 unset, in
// pages of their own, kept on the GPU (CityEditGpu G4, CSCityFieldProps.h). What the boxes and the brush paint there, the CPU's copy of
// them (it follows by readback), the map of them and their copy for the props' passes. A prop edit tells only the road networks
// (PropsChanged), which write again only the props of the ground tiles whose cells it changed (ACSRoadNetworkActor::PropsChanged): it
// changes neither the field's pages nor GpuField, and no building or street is told.
#include "CSCityFieldProps.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityFieldActor.h"
#include "CSRoadNetworkActor.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"

namespace
{
constexpr int32 CSCityFieldProps_PageSize = CSCity::PropPageCells * CSCity::PropPageCells;
constexpr double CSCityFieldProps_PageCm = CSCity::PropCellCm * CSCity::PropPageCells;

int32 CSCityFieldProps_Cell(double World)
{
	return FMath::FloorToInt32(World / CSCity::PropCellCm);
}

// The cell's page and its place in the page.
FIntPoint CSCityFieldProps_Page(int32 X, int32 Y)
{
	return FIntPoint(X >> 4, Y >> 4);
}

int32 CSCityFieldProps_Index(int32 X, int32 Y)
{
	return (Y & 15) * CSCity::PropPageCells + (X & 15);
}

// Which prop layer a channel paints (0 type, 1 density, 2 dirt); -1 for the field's other channels.
int32 CSCityFieldProps_Layer(ECSCityFieldChannel Channel)
{
	switch (Channel)
	{
	case ECSCityFieldChannel::PropType: return 0;
	case ECSCityFieldChannel::PropDensity: return 1;
	case ECSCityFieldChannel::PropDirt: return 2;
	default: return -1;
	}
}

// A value as a layer keeps it: below 0 (or not a number) unset, -1; else at most Most, and 0 never -0 (the hash reads the bits).
float CSCityFieldProps_Value(float Value, float Most)
{
	if (!(Value >= 0.0f)) return -1.0f;
	return Value == 0.0f ? 0.0f : FMath::Min(Value, Most);
}

// A type as the type layer keeps it: a whole number 0..15, or -1.
float CSCityFieldProps_Type(int32 Type)
{
	return Type < 0 ? -1.0f : float(FMath::Min(Type, CSCity::GroundPropTags - 1));
}

float CSCityFieldProps_Get(const TMap<FIntPoint, FCSCityPropPage>& Pages, int32 X, int32 Y, int32 Layer)
{
	const FCSCityPropPage* Page = Pages.Find(CSCityFieldProps_Page(X, Y));
	if (!Page) return -1.0f;
	const TArray<float>& Cells = Page->Layer(Layer);
	return Cells.Num() > 0 ? Cells[CSCityFieldProps_Index(X, Y)] : -1.0f;
}

// The cells of a world box, as the CPU's loop went over them before CityEditGpu G4: those the box's corners are in, and all between.
CSCity::FPageDab CSCityFieldProps_BoxDab(const FBox2D& Box, int32 Layer, float Value)
{
	CSCity::FPageDab Dab;
	Dab.Shape = CSCity::FPageDab::EShape::Box;
	Dab.First = FIntPoint(CSCityFieldProps_Cell(Box.Min.X), CSCityFieldProps_Cell(Box.Min.Y));
	Dab.Last = FIntPoint(CSCityFieldProps_Cell(Box.Max.X), CSCityFieldProps_Cell(Box.Max.Y));
	Dab.Layer = Layer;
	Dab.FloatValue = Value;
	return Dab;
}

// What each layer's values look like on the map. The set's MapColor would do for the types, but the field does not see the set before
// the ground kit links it.
FColor CSCityFieldProps_Color(int32 Layer, float Value)
{
	const uint8 Alpha = 110;
	if (Value < 0.0f) return FColor(0, 0, 0, 0);
	if (Layer == 0)
	{
		// A hue a type, round the wheel by the golden angle as the building styles' are, from another start; nothing, grey.
		const int32 Type = CSCity::GroundPropTag(Value);
		if (Type == 0) return FColor(90, 90, 90, Alpha);
		FColor Out = FLinearColor::MakeFromHSV8(uint8((uint32(Type) * 97u + 40u) & 255u), 200, 240).ToFColor(true);
		Out.A = Alpha;
		return Out;
	}
	if (Layer == 1)
	{
		// In tenths, dark green to bright.
		const int32 Step = FMath::Clamp(FMath::RoundToInt32(Value * 10.0f), 0, 10);
		return FColor(uint8(30 + 4 * Step), uint8(70 + 18 * Step), uint8(50 + 4 * Step), Alpha);
	}
	// By tag, pale to dark brown.
	const int32 Tag = CSCity::GroundPropTag(Value);
	return FColor(uint8(200 - 7 * Tag), uint8(200 - 9 * Tag), uint8(170 - 9 * Tag), Alpha);
}
}

void ACSCityFieldActor::SetPropTypeInBox(FVector2D Min, FVector2D Max, int32 Type)
{
	FillProps(FBox2D(Min.ComponentMin(Max), Min.ComponentMax(Max)), 0, CSCityFieldProps_Type(Type));
}

void ACSCityFieldActor::SetPropDensityInBox(FVector2D Min, FVector2D Max, float Density)
{
	FillProps(FBox2D(Min.ComponentMin(Max), Min.ComponentMax(Max)), 1, CSCityFieldProps_Value(Density, 1.0f));
}

void ACSCityFieldActor::SetPropDirtInBox(FVector2D Min, FVector2D Max, float Dirt)
{
	FillProps(FBox2D(Min.ComponentMin(Max), Min.ComponentMax(Max)), 2, CSCityFieldProps_Value(Dirt, float(CSCity::GroundPropTags - 1)));
}

int32 ACSCityFieldActor::PropTypeAt(FVector2D World) const
{
	EnsureCpuCopy();
	const float Value = CSCityFieldProps_Get(PropPages, CSCityFieldProps_Cell(World.X), CSCityFieldProps_Cell(World.Y), 0);
	return Value < 0.0f ? -1 : CSCity::GroundPropTag(Value);
}

float ACSCityFieldActor::PropDensityAt(FVector2D World) const
{
	EnsureCpuCopy();
	return CSCityFieldProps_Get(PropPages, CSCityFieldProps_Cell(World.X), CSCityFieldProps_Cell(World.Y), 1);
}

float ACSCityFieldActor::PropDirtAt(FVector2D World) const
{
	EnsureCpuCopy();
	return CSCityFieldProps_Get(PropPages, CSCityFieldProps_Cell(World.X), CSCityFieldProps_Cell(World.Y), 2);
}

CSCity::FPropResident& ACSCityFieldActor::PropResident() const
{
	if (!PropGpu) PropGpu = MakeShared<CSCity::FPropResident>();
	return *PropGpu;
}

void ACSCityFieldActor::FillProps(const FBox2D& Box, int32 Layer, float Value)
{
	if (!Box.bIsValid) return;
	Modify();
	// CityEditGpu G4: a pass over the box's pages on the GPU, the cells the CPU's loop went over.
	WriteBox(CSCity::EPageKind::Props, CSCityFieldProps_BoxDab(Box, Layer, Value));
	PropsChanged(Box);
}

void ACSCityFieldActor::PaintPropBox(const FBox2D& Box)
{
	switch (BrushChannel)
	{
	case ECSCityFieldChannel::PropType: SetPropTypeInBox(Box.Min, Box.Max, BrushPropType); break;
	case ECSCityFieldChannel::PropDensity: SetPropDensityInBox(Box.Min, Box.Max, BrushPropDensity); break;
	case ECSCityFieldChannel::PropDirt: SetPropDirtInBox(Box.Min, Box.Max, BrushPropDirt); break;
	default: break;
	}
}

bool ACSCityFieldActor::PaintPropDab(const FVector2D& World)
{
	const int32 Layer = CSCityFieldProps_Layer(BrushChannel);
	if (Layer < 0) return false;
	const double Radius = FMath::Max(double(BrushRadius), 0.5) * 100.0;
	const FBox2D Box(World - FVector2D(Radius), World + FVector2D(Radius));
	const float Value = Layer == 0 ? CSCityFieldProps_Type(BrushPropType) : Layer == 1 ? CSCityFieldProps_Value(BrushPropDensity, 1.0f) : CSCityFieldProps_Value(BrushPropDirt, float(CSCity::GroundPropTags - 1));
	// CityEditGpu G4: one pass on the GPU (PropDabCS). The type is always set hard, and so is taking a layer off. Density and dirt fade out over
	// the outer BrushPropSoftness of the radius: a cell goes from what it held before the stroke (unset as 0) as far towards the brush as the
	// most the stroke has given it, so that passing over it again does not build it up.
	CSCity::FPageDab Dab;
	Dab.Centre = World;
	Dab.Radius = Radius;
	Dab.Layer = Layer;
	Dab.FloatValue = Value;
	Dab.Soft = Layer == 0 || Value < 0.0f ? 0.0 : FMath::Clamp(double(BrushPropSoftness), 0.0, 1.0) * Radius;
	BeginGpuStroke(CSCity::EPageKind::Props);
	TArray<FIntPoint> Reached;
	if (PropResident().Pool.Dab(Dab, nullptr, &Reached))
	{
		bStrokeWrote = true;
		AddMapPreview(CSCity::EPageKind::Props, Reached);
	}
	bStrokeOn = true;
	PropStrokeBox += Box;
	return true;
}

void ACSCityFieldActor::EndPropStroke()
{
	if (!PropStrokeBox.bIsValid) return;
	const FBox2D Box = PropStrokeBox;
	PropStrokeBox = FBox2D(ForceInit);
	PropsChanged(Box);
}

void ACSCityFieldActor::ErasePropBox(const FBox2D& Box)
{
	if (!Box.bIsValid) return;
	// Nothing on the GPU or the CPU to take off.
	if (PropPages.Num() == 0 && (!PropGpu || (PropGpu->Pool.Entries.Num() == 0 && !PropGpu->Pool.IsStroke()))) return;
	Modify();
	// CityEditGpu G4: a pass a layer, each cell of the box unset.
	for (int32 Layer = 0; Layer < CSCity::PropLayers; Layer++) WriteBox(CSCity::EPageKind::Props, CSCityFieldProps_BoxDab(Box, Layer, -1.0f));
	PropsChanged(Box);
}

void ACSCityFieldActor::ClearProps()
{
	const FBox2D Box = PropPagesBox();
	PropPages.Reset();
	PropStrokeBox = FBox2D(ForceInit);
	NumPropPages = 0;
	PropResident().TouchAll();
	if (Box.bIsValid) PropsChanged(Box);
}

void ACSCityFieldActor::DropEmptyPropPages()
{
	// A layer of unset cells, or a page with no layer left, goes, and its entry on the GPU with it.
	for (auto It = PropPages.CreateIterator(); It; ++It)
	{
		bool bAny = false;
		for (int32 Layer = 0; Layer < CSCity::PropLayers; Layer++)
		{
			TArray<float>& Cells = It.Value().Layer(Layer);
			bool bSet = false;
			for (int32 Cell = 0; Cell < Cells.Num() && !bSet; Cell++) bSet = Cells[Cell] >= 0.0f;
			if (!bSet) Cells.Empty();
			bAny |= bSet;
		}
		if (bAny) continue;
		PropResident().Touch(It.Key());
		It.RemoveCurrent();
	}
	NumPropPages = PropPages.Num();
}

void ACSCityFieldActor::LandPropReadback(const CSCity::FPageReadback& Readback)
{
	// A page's cells, a float4 a cell (type, density, dirt, 0): a layer with nothing set left empty (DropEmptyPropPages drops what it
	// emptied).
	const int32 Words = Readback.Words;
	for (int32 I = 0; I < Readback.Pages.Num(); I++)
	{
		FCSCityPropPage& Page = PropPages.FindOrAdd(Readback.Pages[I]);
		const uint32* From = Readback.Data.GetData() + int64(I) * Readback.Layers * Words;
		for (int32 Layer = 0; Layer < CSCity::PropLayers; Layer++)
		{
			bool bSet = false;
			for (int32 Cell = 0; Cell < CSCityFieldProps_PageSize && !bSet; Cell++) bSet = FMath::AsFloat(From[Cell * 4 + Layer]) >= 0.0f;
			TArray<float>& Cells = Page.Layer(Layer);
			if (!bSet)
			{
				Cells.Empty();
				continue;
			}
			Cells.SetNumUninitialized(CSCityFieldProps_PageSize);
			for (int32 Cell = 0; Cell < CSCityFieldProps_PageSize; Cell++) Cells[Cell] = FMath::AsFloat(From[Cell * 4 + Layer]);
		}
	}
	NumPropPages = PropPages.Num();
}

FBox2D ACSCityFieldActor::PropPagesBox() const
{
	FBox2D Box(ForceInit);
	for (const TPair<FIntPoint, FCSCityPropPage>& Pair : PropPages)
	{
		const FVector2D Min(Pair.Key.X * CSCityFieldProps_PageCm, Pair.Key.Y * CSCityFieldProps_PageCm);
		Box += Min;
		Box += Min + FVector2D(CSCityFieldProps_PageCm);
	}
	return Box;
}

bool ACSCityFieldActor::BuildPropMap(TArray<FMapTile>& Out, const TSet<FIntPoint>* Skip) const
{
	const int32 Layer = CSCityFieldProps_Layer(BrushChannel);
	if (Layer < 0) return false;
	for (const TPair<FIntPoint, FCSCityPropPage>& Pair : PropPages)
	{
		// CityEditGpu G4: a page the map's preview draws.
		if (Skip && Skip->Contains(Pair.Key)) continue;
		const TArray<float>& Cells = Pair.Value.Layer(Layer);
		if (Cells.Num() == 0) continue;
		const FVector2D Origin(Pair.Key.X * CSCityFieldProps_PageCm, Pair.Key.Y * CSCityFieldProps_PageCm);
		for (int32 Y = 0; Y < CSCity::PropPageCells; Y++)
		{
			// Each row's cells of one colour, as one tile.
			for (int32 X = 0; X < CSCity::PropPageCells;)
			{
				const FColor Color = CSCityFieldProps_Color(Layer, Cells[Y * CSCity::PropPageCells + X]);
				int32 End = X + 1;
				while (End < CSCity::PropPageCells && CSCityFieldProps_Color(Layer, Cells[Y * CSCity::PropPageCells + End]) == Color) End++;
				if (Color.A > 0)
				{
					FMapTile& Tile = Out.AddDefaulted_GetRef();
					Tile.Box = FBox2D(Origin + FVector2D(X, Y) * CSCity::PropCellCm, Origin + FVector2D(End, Y + 1) * CSCity::PropCellCm);
					Tile.Color = Color;
				}
				X = End;
			}
		}
	}
	return true;
}

bool ACSCityFieldActor::PropMapPalette(TArray<uint32>& Out, int32& OutLayer) const
{
	// CityEditGpu G4: the map's colours of the layer the brush paints, as CSCityFieldMap.usf looks them up: by tag (the type, the dirt) or by
	// tenth (the density).
	OutLayer = CSCityFieldProps_Layer(BrushChannel);
	if (OutLayer < 0) return false;
	Out.SetNumZeroed(CSCity::GroundPropTags);
	for (int32 I = 0; I < CSCity::GroundPropTags; I++) Out[I] = CSCityFieldProps_Color(OutLayer, OutLayer == 1 ? float(FMath::Min(I, 10)) * 0.1f : float(I)).DWColor();
	return true;
}

void ACSCityFieldActor::PropsReloaded()
{
	// As saved, but never a layer or a page of unset cells only: a page is kept while something is set in it (NumPropPages counts them). On
	// the GPU, all of them again.
	DropEmptyPropPages();
	PropStrokeBox = FBox2D(ForceInit);
	PropResident().TouchAll();
	// What was written before the field loaded, or before the undo, was written from other cells.
	if (!IsTemplate() && PropPages.Num() > 0) PropsChanged(PropPagesBox());
}

void ACSCityFieldActor::PropsChanged(const FBox2D& Box)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_PropsChanged);
	RedrawMap();
	UWorld* World = GetWorld();
	if (!World || !Box.bIsValid) return;
	// The road networks only, and only their ground props (ACSRoadNetworkActor::PropsChanged: no rebuild, so no plot layout, and no
	// ground). A candidate reads the cells round it, a cell further.
	const FBox2D Reach = Box.ExpandBy(CSCity::PropCellCm);
	for (ACSRoadNetworkActor* Network : TActorRange<ACSRoadNetworkActor>(World)) Network->PropsChanged(Reach);
}

TSharedPtr<CSCity::FPropFieldGpu> ACSCityFieldActor::PropField() const
{
	// CityEditGpu G4: a copy of the pool on the GPU, made again when the pages changed there; while a stroke is on, the copy from before it.
	CSCity::FPropResident& Resident = PropResident();
	if (!Resident.Pool.IsStroke()) EnsureCpuCopy();
	return Resident.Update(PropPages);
}

namespace CSCity
{
FPropResident::FPropResident()
	: Pool([]()
	{
		FPagePool::FConfig Config;
		// The cells, and the stroke's weights; a float4 a cell, a structured buffer of float4s.
		Config.Layers = 2;
		Config.Side = PropPageCells;
		Config.Bits = 128;
		Config.CellCm = PropCellCm;
		Config.Empty = FMath::AsUInt(PropUnset);
		Config.bFloat = true;
		Config.Stride = sizeof(FVector4f);
		Config.ReadLayers = 1;
		Config.Name = TEXT("CSCityProps.Pool");
		return Config;
	}())
{
}

void FPropResident::Sync(const TMap<FIntPoint, FCSCityPropPage>& Pages)
{
	if (!bAll && Dirty.Num() == 0) return;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityProps_Sync);
	// Pages written again from the CPU copy, a float4 a cell, unset where a layer is empty; no weight given. A page that went, no entry.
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
		const int32 Layers = Pool.Config.Layers;
		TArray<uint32> Data;
		Data.SetNumZeroed(Keys.Num() * Layers * Words);
		TArray<int32> Slots;
		Pool.BeginSlots(Keys.Num());
		for (int32 I = 0; I < Keys.Num(); I++)
		{
			const FCSCityPropPage& Page = Pages[Keys[I]];
			const int32 Slot = Pool.AllocateSlot();
			Pool.Entries.Add(Keys[I], uint32(Slot) + 1u);
			Slots.Add(Slot);
			uint32* Out = &Data[I * Layers * Words];
			for (int32 Cell = 0; Cell * 4 < Words; Cell++)
			{
				for (int32 Layer = 0; Layer < PropLayers; Layer++)
				{
					const TArray<float>& Cells = Page.Layer(Layer);
					Out[Cell * 4 + Layer] = FMath::AsUInt(Cells.IsValidIndex(Cell) ? Cells[Cell] : PropUnset);
				}
			}
		}
		Pool.Upload(Slots, MoveTemp(Data));
	}
	Dirty.Reset();
	bAll = false;
	bPublish = true;
}

TSharedPtr<FPropFieldGpu> FPropResident::Update(const TMap<FIntPoint, FCSCityPropPage>& Pages)
{
	// A stroke on: the copy from before it, so that a write running now never sees half a stroke.
	if (Pool.IsStroke() || (Latest && !bAll && !bPublish && Dirty.Num() == 0)) return Latest;
	if (!Latest && !bAll && !bPublish && Dirty.Num() == 0 && Pool.Entries.Num() == 0) return nullptr;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityProps_Update);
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
	// The copy: its table, and the pool's cells as they are now.
	const FPagePool::FTable Table = Pool.MakeTable();
	const TSharedPtr<FPropFieldGpu> Copy = MakeShared<FPropFieldGpu>();
	Copy->FirstPage = Table.First;
	Copy->TableSize = Table.Size;
	Pool.Hold([Weak = TWeakPtr<FPropFieldGpu>(Copy)]() { return Weak.IsValid(); }, Table.Slots);
	ENQUEUE_RENDER_COMMAND(CSCityPropsPublish)([Copy, Buffers = Pool.Buffers, Words = Table.Words](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityProps.Publish"));
		GraphBuilder.QueueBufferExtraction(UploadPageWords(GraphBuilder, Words, TEXT("CSCityProps.Table")), &Copy->Table, ERHIAccess::SRVMask);
		GraphBuilder.Execute();
		if (Buffers && Buffers->Layers.Num() > 0) Copy->Cells = Buffers->Layers[0];
	});
	Latest = Copy;
	return Latest;
}

FPropFieldBinding BindPropField(FRDGBuilder& GraphBuilder, const FPropFieldGpu* Field)
{
	FPropFieldBinding Out;
	if (!Field || !Field->Table.IsValid() || !Field->Cells.IsValid())
	{
		static const TArray<uint32> NoTable = { 0u };
		static const TArray<FVector4f> NoCells = { FVector4f(PropUnset, PropUnset, PropUnset, 0.0f) };
		Out.Table = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, NoTable, TEXT("CSCityPropField.None"), false, true).SRV;
		Out.Cells = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, NoCells, TEXT("CSCityPropField.NoCells"), false, true).SRV;
		return Out;
	}
	Out.Table = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Field->Table)));
	Out.Cells = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Field->Cells)));
	Out.Box = FIntVector4(Field->FirstPage.X, Field->FirstPage.Y, Field->TableSize.X, Field->TableSize.Y);
	Out.On = 1;
	return Out;
}

TMap<FIntPoint, TArray<FVector4f>> ReadPropFieldForTest(const TSharedPtr<FPropFieldGpu>& Field)
{
	TMap<FIntPoint, TArray<FVector4f>> Out;
	if (!Field) return Out;
	TArray<TRefCountPtr<FRDGPooledBuffer>> Buffers;
	ENQUEUE_RENDER_COMMAND(CSCityPropsReadForTestBuffers)([Field, &Buffers](FRHICommandListImmediate&)
	{
		Buffers = { Field->Table, Field->Cells };
	});
	FlushRenderingCommands();
	const TArray<TArray<uint32>> Read = ReadBuffersForTest(Buffers);
	const FIntPoint Size = Field->TableSize;
	for (int32 I = 0; I < Read[0].Num() && I < Size.X * Size.Y; I++)
	{
		const uint32 Entry = Read[0][I];
		if (Entry == 0u) continue;
		TArray<FVector4f>& Cells = Out.Add(Field->FirstPage + FIntPoint(I % Size.X, I / Size.X));
		Cells.Init(FVector4f(-1.0f, -1.0f, -1.0f, 0.0f), CSCityFieldProps_PageSize);
		const int64 Base = int64(Entry - 1u) * CSCityFieldProps_PageSize * 4;
		const TArray<uint32>& Words = Read[1];
		for (int32 Cell = 0; Cell < CSCityFieldProps_PageSize; Cell++)
		{
			for (int32 Layer = 0; Layer < 4; Layer++)
			{
				const int64 At = Base + Cell * 4 + Layer;
				if (At < Words.Num()) Cells[Cell][Layer] = FMath::AsFloat(Words[int32(At)]);
			}
		}
	}
	return Out;
}
}
