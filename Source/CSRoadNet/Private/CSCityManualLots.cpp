#include "CSCityManualLots.h"

#include "CSCityLayout.h"
#include "CSCityManualLot.h"
#include "ComputeShaderGenerateHelper.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

class FCSCityManualEditCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityManualEditCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityManualEditCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, ManualEdits)
		SHADER_PARAMETER(uint32, ManualNumEdits)
		SHADER_PARAMETER(uint32, ManualCapacity)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, ManualTableRW)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("MANUAL_PASS"), 0);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityManualEditCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityManualLots.usf", "ManualEditCS", SF_Compute);

class FCSCityManualReservedCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityManualReservedCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityManualReservedCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, ManualTable)
		SHADER_PARAMETER(uint32, ManualNumSlots)
		SHADER_PARAMETER(FVector2f, ManualOrigin)
		SHADER_PARAMETER(float, ManualGrowBy)
		SHADER_PARAMETER(uint32, ManualFirstRow)
		SHADER_PARAMETER(uint32, ManualGroupsX)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, ManualReservedRW)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("MANUAL_PASS"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityManualReservedCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityManualLots.usf", "ManualReservedCS", SF_Compute);

class FCSCityManualGatherCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityManualGatherCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityManualGatherCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, ManualTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ManualGatherSlots)
		SHADER_PARAMETER(uint32, ManualNumGather)
		SHADER_PARAMETER(uint32, ManualGroupsX)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, ManualGatherRW)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("MANUAL_PASS"), 2);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityManualGatherCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityManualLots.usf", "ManualGatherCS", SF_Compute);

FBox2D FCSCityManualLot::ReservedBox() const
{
	FBox2D Box(ForceInit);
	for (const FVector2D& Corner : Corners) Box += Corner;
	return Box.bIsValid ? Box.ExpandBy(FMath::Max(Setback, 0.0)) : Box;
}

bool FCSCityManualLot::GarageDoor(FVector& OutDoor, FVector& OutFacing) const
{
	if (!bHasGarage || Corners.Num() < 3) return false;
	FVector2D Middle = FVector2D::ZeroVector;
	for (const FVector2D& Corner : Corners) Middle += Corner / Corners.Num();
	const FVector2D Mark(GarageLocation);
	double Best = TNumericLimits<double>::Max();
	for (int32 I = 0; I < Corners.Num(); I++)
	{
		const FVector2D& A = Corners[I];
		const FVector2D& B = Corners[(I + 1) % Corners.Num()];
		const FVector2D Door = FMath::ClosestPointOnSegment2D(Mark, A, B);
		const double Distance = FVector2D::Distance(Mark, Door);
		FVector2D Out = FVector2D(B.Y - A.Y, A.X - B.X).GetSafeNormal();
		if (Distance >= Best || Out.IsNearlyZero()) continue;
		if (FVector2D::DotProduct(Out, Door - Middle) < 0.0) Out = -Out;
		Best = Distance;
		OutDoor = FVector(Door, Base);
		OutFacing = FVector(Out, 0.0);
	}
	return Best < TNumericLimits<double>::Max();
}

void FCSCityManualLot::Translate(const FVector& Delta)
{
	const FVector2D Step(Delta);
	for (FVector2D& Corner : Corners) Corner += Step;
	Centre += Step;
	Base += Delta.Z;
	GarageLocation += Delta;
}

FCSCityManualLotLook FCSCityManualLotLook::Of(const FCSCityManualLot& Lot)
{
	FCSCityManualLotLook Look;
	Look.Kit = Lot.Kit;
	Look.StyleKits = Lot.StyleKits;
	Look.Height = Lot.Height;
	Look.Setback = Lot.Setback;
	Look.Shape = Lot.Shape;
	Look.Stack = Lot.Stack;
	Look.Overhang = Lot.Overhang;
	Look.CornerStyle = Lot.CornerStyle;
	return Look;
}

void FCSCityManualLotLook::ApplyTo(FCSCityManualLot& Lot) const
{
	Lot.Kit = Kit;
	Lot.StyleKits = StyleKits;
	Lot.Height = Height;
	Lot.Setback = Setback;
	Lot.Shape = Shape;
	Lot.Stack = Stack;
	Lot.Overhang = Overhang;
	Lot.CornerStyle = CornerStyle;
	// As ACSCityBuildingActor's write has it (CSCityBuildingActor.cpp): a stacking set by hand is one the field leaves as it is.
	Lot.bLockMassing = Stack != ECSCityMassStack::Auto;
}

bool FCSCityManualLotLook::operator==(const FCSCityManualLotLook& Other) const
{
	return Kit == Other.Kit && StyleKits == Other.StyleKits && Height == Other.Height && Setback == Other.Setback && Shape == Other.Shape && Stack == Other.Stack
		&& Overhang == Other.Overhang && CornerStyle == Other.CornerStyle;
}

namespace CSCity
{
namespace
{
// As the shader's MANUAL_EDIT_STRIDE, MANUAL_OP_*, MANUAL_MAX_EDITS, MANUAL_RESERVED_STRIDE.
constexpr int32 CSCityManual_EditStride = 1 + ManualLotStride;
constexpr uint32 CSCityManual_OpPut = 1;
constexpr uint32 CSCityManual_OpMove = 2;
constexpr uint32 CSCityManual_OpClear = 3;
constexpr int32 CSCityManual_MaxEdits = 4096;
constexpr uint32 CSCityManual_ReservedStride = 5;

uint32 CSCityManual_Bits(double Value)
{
	const float AsFloat = float(Value);
	uint32 Out = 0;
	FMemory::Memcpy(&Out, &AsFloat, sizeof(Out));
	return Out;
}

double CSCityManual_Float(uint32 Bits)
{
	float Out = 0.0f;
	FMemory::Memcpy(&Out, &Bits, sizeof(Out));
	return double(Out);
}

// The table grown to hold Slots slots (steps of half again, 64 at least), what it held copied over, the rest cleared: the buffer as Graph has it.
FRDGBufferRef CSCityManual_Grow(FRDGBuilder& GraphBuilder, FManualLotsGpu::FRender& Rt, uint32 Slots)
{
	FRDGBufferRef Was = Rt.Table.IsValid() ? GraphBuilder.RegisterExternalBuffer(Rt.Table, TEXT("CSCityManual.Table")) : nullptr;
	if (Was && Slots <= Rt.Capacity)
	{
		Rt.Slots = FMath::Max(Rt.Slots, Slots);
		return Was;
	}
	const uint32 Capacity = FMath::Max(64u, FMath::Max(Slots, Rt.Capacity + Rt.Capacity / 2u));
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Capacity * ManualLotStride);
	Desc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Table = GraphBuilder.CreateBuffer(Desc, TEXT("CSCityManual.Table"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Table), 0u);
	if (Was && Rt.Capacity > 0) AddCopyBufferPass(GraphBuilder, Table, 0, Was, 0, uint64(Rt.Capacity) * ManualLotStride * sizeof(FUintVector4));
	GraphBuilder.QueueBufferExtraction(Table, &Rt.Table);
	Rt.Capacity = Capacity;
	Rt.Slots = FMath::Max(Rt.Slots, Slots);
	return Table;
}

FIntVector CSCityManual_Groups(uint32 Threads, uint32& OutGroupsX)
{
	const uint32 Groups = FMath::Max(1u, FMath::DivideAndRoundUp(Threads, 64u));
	OutGroupsX = FMath::Min(Groups, 65535u);
	return FIntVector(int32(OutGroupsX), int32(FMath::DivideAndRoundUp(Groups, OutGroupsX)), 1);
}
}

void PackManualLot(const FCSCityManualLot& Lot, FUintVector4 (&Out)[ManualLotStride])
{
	for (FUintVector4& Row : Out) Row = FUintVector4(0u, 0u, 0u, 0u);
	const int32 Count = Lot.Corners.Num() >= 3 ? FMath::Min(Lot.Corners.Num(), ManualLotMaxCorners) : 0;
	const uint64 Id = uint64(Lot.Id);
	Out[0] = FUintVector4(uint32(Id & 0xffffffffull), uint32(Id >> 32), uint32(Count), Lot.Seed);
	Out[1] = FUintVector4(CSCityManual_Bits(Lot.Centre.X), CSCityManual_Bits(Lot.Centre.Y), CSCityManual_Bits(Lot.Base), CSCityManual_Bits(Lot.Height));
	Out[2] = FUintVector4(CSCityManual_Bits(Lot.Front.X), CSCityManual_Bits(Lot.Front.Y), CSCityManual_Bits(Lot.Width), CSCityManual_Bits(Lot.Depth));
	Out[3] = FUintVector4(CSCityManual_Bits(Lot.Setback), CSCityManual_Bits(Lot.Drop), CSCityManual_Bits(Lot.DropX), CSCityManual_Bits(Lot.DropY));
	Out[4] = FUintVector4(CSCityManual_Bits(Lot.FrontRoom), CSCityManual_Bits(Lot.GarageLocation.X), CSCityManual_Bits(Lot.GarageLocation.Y), CSCityManual_Bits(Lot.GarageLocation.Z));
	for (int32 C = 0; C < Count; C++)
	{
		FUintVector4& Row = Out[5 + C / 2];
		if (C % 2 == 0)
		{
			Row.X = CSCityManual_Bits(Lot.Corners[C].X);
			Row.Y = CSCityManual_Bits(Lot.Corners[C].Y);
		}
		else
		{
			Row.Z = CSCityManual_Bits(Lot.Corners[C].X);
			Row.W = CSCityManual_Bits(Lot.Corners[C].Y);
		}
	}
}

void UnpackManualLot(const FUintVector4* Rows, FCSCityManualLot& InOut)
{
	const int32 Count = FMath::Min(int32(Rows[0].Z), ManualLotMaxCorners);
	InOut.Centre =FVector2D(CSCityManual_Float(Rows[1].X), CSCityManual_Float(Rows[1].Y));
	InOut.Base = CSCityManual_Float(Rows[1].Z);
	InOut.Height = CSCityManual_Float(Rows[1].W);
	InOut.Front = FVector2D(CSCityManual_Float(Rows[2].X), CSCityManual_Float(Rows[2].Y));
	InOut.Width = CSCityManual_Float(Rows[2].Z);
	InOut.Depth = CSCityManual_Float(Rows[2].W);
	InOut.GarageLocation = FVector(CSCityManual_Float(Rows[4].Y), CSCityManual_Float(Rows[4].Z), CSCityManual_Float(Rows[4].W));
	InOut.Corners.SetNum(Count);
	for (int32 C = 0; C < Count; C++)
	{
		const FUintVector4& Row = Rows[5 + C / 2];
		InOut.Corners[C] = C % 2 == 0 ? FVector2D(CSCityManual_Float(Row.X), CSCityManual_Float(Row.Y)) : FVector2D(CSCityManual_Float(Row.Z), CSCityManual_Float(Row.W));
	}
}

int64 ManualLotIdOf(const FUintVector4* Rows)
{
	return int64(uint64(Rows[0].X) | (uint64(Rows[0].Y) << 32));
}

FManualLotsGpu::FManualLotsGpu() = default;

FManualLotsGpu::~FManualLotsGpu() = default;

FManualLotsGpu::FReadback::~FReadback()
{
	if (!Readback) return;
	ENQUEUE_RENDER_COMMAND(CSCityManualReadbackFree)([Readback = Readback](FRHICommandListImmediate&) { delete Readback; });
}

int32 FManualLotsGpu::SlotOf(int64 Id) const
{
	const int32* Slot = SlotById.Find(Id);
	return Slot ? *Slot : INDEX_NONE;
}

int32 FManualLotsGpu::GiveSlot(int64 Id)
{
	if (const int32* Slot = SlotById.Find(Id)) return *Slot;
	const int32 Slot = FreeSlots.Num() > 0 ? FreeSlots.Pop(EAllowShrinking::No) : HighWater++;
	SlotById.Add(Id, Slot);
	return Slot;
}

void FManualLotsGpu::Enqueue(uint32 Op, int32 Slot, const FUintVector4* Rows)
{
	if (Slot < 0) return;
	TArray<FUintVector4> Edit;
	Edit.SetNumZeroed(CSCityManual_EditStride);
	Edit[0] = FUintVector4(Op, uint32(Slot), 0u, 0u);
	if (Rows) for (int32 R = 0; R < (Op == CSCityManual_OpMove ? 1 : ManualLotStride); R++) Edit[1 + R] = Rows[R];
	Touched.Add(Slot);
	Edits++;
	const uint32 Needed = uint32(HighWater);
	ENQUEUE_RENDER_COMMAND(CSCityManualEdit)([Rt = Rt, Edit = MoveTemp(Edit), Needed](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityManual.Edit"));
		const FRDGBufferRef Table = CSCityManual_Grow(GraphBuilder, *Rt, Needed);
		FCSCityManualEditCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityManualEditCS::FParameters>();
		Params->ManualEdits = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Edit, TEXT("CSCityManual.Edits"), false, true).SRV;
		Params->ManualNumEdits = uint32(Edit.Num() / CSCityManual_EditStride);
		Params->ManualCapacity = Rt->Capacity;
		Params->ManualTableRW = GraphBuilder.CreateUAV(Table);
		TShaderMapRef<FCSCityManualEditCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityManual.Edit"), Shader, Params, FIntVector(1, 1, 1));
		GraphBuilder.Execute();
	});
}

void FManualLotsGpu::Put(const FCSCityManualLot& Lot)
{
	if (Lot.Id == 0) return;
	const int32 Slot = GiveSlot(Lot.Id);
	FUintVector4 Rows[ManualLotStride];
	PackManualLot(Lot, Rows);
	Enqueue(CSCityManual_OpPut, Slot, Rows);
	// What the CPU put is what the GPU holds: nothing to read back for it.
	Touched.Remove(Slot);
}

void FManualLotsGpu::Move(int64 Id, const FVector& Delta)
{
	const int32 Slot = SlotOf(Id);
	if (Slot == INDEX_NONE || Delta.IsZero()) return;
	const FUintVector4 Step(CSCityManual_Bits(Delta.X), CSCityManual_Bits(Delta.Y), CSCityManual_Bits(Delta.Z), 0u);
	Enqueue(CSCityManual_OpMove, Slot, &Step);
}

void FManualLotsGpu::Remove(int64 Id)
{
	int32 Slot = INDEX_NONE;
	if (!SlotById.RemoveAndCopyValue(Id, Slot)) return;
	Enqueue(CSCityManual_OpClear, Slot, nullptr);
	Touched.Remove(Slot);
	FreeSlots.Add(Slot);
}

void FManualLotsGpu::ReplaceAll(TConstArrayView<FCSCityManualLot> Lots)
{
	SlotById.Reset();
	FreeSlots.Reset();
	Touched.Reset();
	HighWater = 0;
	Edits++;
	TArray<FUintVector4> Rows;
	for (const FCSCityManualLot& Lot : Lots)
	{
		if (Lot.Id == 0 || SlotById.Contains(Lot.Id)) continue;
		SlotById.Add(Lot.Id, HighWater++);
		FUintVector4 Packed[ManualLotStride];
		PackManualLot(Lot, Packed);
		Rows.Append(Packed, ManualLotStride);
	}
	const uint32 Slots = uint32(HighWater);
	// Room as a grown table has it, the slots past these empty.
	const uint32 Capacity = FMath::Max(64u, Slots + Slots / 2u);
	Rows.SetNumZeroed(int32(Capacity) * ManualLotStride);
	ENQUEUE_RENDER_COMMAND(CSCityManualReplace)([Rt = Rt, Rows = MoveTemp(Rows), Slots, Capacity](FRHICommandListImmediate& RHICmdList)
	{
		// The old table goes as a whole: what reads it next takes the new one (its slots as they are now).
		Rt->Table = nullptr;
		Rt->Capacity = 0;
		Rt->Slots = 0;
		if (Slots == 0) return;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityManual.Replace"));
		FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Capacity * ManualLotStride);
		Desc.Usage |= EBufferUsageFlags::SourceCopy;
		const FRDGBufferRef Table = GraphBuilder.CreateBuffer(Desc, TEXT("CSCityManual.Table"));
		GraphBuilder.QueueBufferUpload(Table, Rows.GetData(), uint64(Rows.Num()) * sizeof(FUintVector4));
		GraphBuilder.QueueBufferExtraction(Table, &Rt->Table);
		Rt->Capacity = Capacity;
		Rt->Slots = Slots;
		GraphBuilder.Execute();
	});
}

bool FManualLotsGpu::ReadBack(TFunction<void(FManualLotsRead&&)> Landed)
{
	if (Touched.Num() == 0) return false;
	const TSharedRef<FReadback, ESPMode::ThreadSafe> One = MakeShared<FReadback, ESPMode::ThreadSafe>();
	One->Slots = Touched.Array();
	One->Slots.Sort();
	One->Landed = MoveTemp(Landed);
	Touched.Reset();
	Readbacks.Add(One);
	ENQUEUE_RENDER_COMMAND(CSCityManualReadback)([Rt = Rt, One](FRHICommandListImmediate& RHICmdList)
	{
		if (!Rt->Table.IsValid())
		{
			One->State.store(2, std::memory_order_release);
			return;
		}
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityManual.Readback"));
		const FRDGBufferRef Table = GraphBuilder.RegisterExternalBuffer(Rt->Table, TEXT("CSCityManual.Table"));
		TArray<uint32> Slots;
		for (const int32 Slot : One->Slots) Slots.Add(uint32(Slot));
		const uint32 Rows = uint32(Slots.Num()) * ManualLotStride;
		FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Rows);
		Desc.Usage |= EBufferUsageFlags::SourceCopy;
		const FRDGBufferRef Out = GraphBuilder.CreateBuffer(Desc, TEXT("CSCityManual.Gathered"));
		FCSCityManualGatherCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityManualGatherCS::FParameters>();
		Params->ManualTable = GraphBuilder.CreateSRV(Table);
		Params->ManualGatherSlots = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Slots, TEXT("CSCityManual.GatherSlots"), false, true).SRV;
		Params->ManualNumGather = uint32(Slots.Num());
		const FIntVector Groups = CSCityManual_Groups(Rows, Params->ManualGroupsX);
		Params->ManualGatherRW = GraphBuilder.CreateUAV(Out);
		TShaderMapRef<FCSCityManualGatherCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityManual.Gather (%d)", Slots.Num()), Shader, Params, Groups);
		One->Readback = new FRHIGPUBufferReadback(TEXT("CSCityManual.Readback"));
		AddEnqueueCopyPass(GraphBuilder, One->Readback, Out, Rows * sizeof(FUintVector4));
		GraphBuilder.Execute();
	});
	return true;
}

void FManualLotsGpu::LandReadbacks(bool bWait)
{
	if (Readbacks.Num() == 0) return;
	TArray<TSharedRef<FReadback, ESPMode::ThreadSafe>> Waiting;
	for (const TSharedRef<FReadback, ESPMode::ThreadSafe>& One : Readbacks) if (One->State.load(std::memory_order_acquire) == 0) Waiting.Add(One);
	if (Waiting.Num() > 0)
	{
		ENQUEUE_RENDER_COMMAND(CSCityManualLook)([Waiting, bWait](FRHICommandListImmediate& RHICmdList)
		{
			if (bWait) RHICmdList.SubmitAndBlockUntilGPUIdle();
			for (const TSharedRef<FReadback, ESPMode::ThreadSafe>& One : Waiting)
			{
				if (One->State.load(std::memory_order_acquire) != 0) continue;
				if (!One->Readback || !One->Readback->IsReady())
				{
					// Back by now or never: the GPU has gone idle.
					if (bWait) One->State.store(2, std::memory_order_release);
					if (bWait) continue;
					break;
				}
				const uint32 Bytes = uint32(One->Slots.Num()) * ManualLotStride * sizeof(FUintVector4);
				if (const FUintVector4* Rows = static_cast<const FUintVector4*>(One->Readback->Lock(Bytes)))
				{
					One->Rows.Append(Rows, One->Slots.Num() * ManualLotStride);
					One->Readback->Unlock();
					One->State.store(1, std::memory_order_release);
				}
				else One->State.store(2, std::memory_order_release);
			}
		});
		if (bWait) FlushRenderingCommands();
	}
	// In order: one still on its way holds those after it.
	while (Readbacks.Num() > 0)
	{
		const TSharedRef<FReadback, ESPMode::ThreadSafe> One = Readbacks[0];
		const int32 State = One->State.load(std::memory_order_acquire);
		if (State == 0) break;
		Readbacks.RemoveAt(0);
		FManualLotsRead Read;
		Read.bRead = State == 1;
		Read.Slots = One->Slots;
		Read.Rows = MoveTemp(One->Rows);
		if (One->Landed) One->Landed(MoveTemp(Read));
	}
}

TArray<FUintVector4> FManualLotsGpu::ReadAllForTest() const
{
	TArray<FUintVector4> Out;
	FRHIGPUBufferReadback* Readback = nullptr;
	uint32 Rows = 0;
	ENQUEUE_RENDER_COMMAND(CSCityManualReadAll)([Rt = Rt, &Readback, &Rows](FRHICommandListImmediate& RHICmdList)
	{
		if (!Rt->Table.IsValid() || Rt->Slots == 0) return;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityManual.ReadAll"));
		const FRDGBufferRef Table = GraphBuilder.RegisterExternalBuffer(Rt->Table, TEXT("CSCityManual.Table"));
		Rows = Rt->Slots * ManualLotStride;
		Readback = new FRHIGPUBufferReadback(TEXT("CSCityManual.ReadAll"));
		AddEnqueueCopyPass(GraphBuilder, Readback, Table, Rows * sizeof(FUintVector4));
		GraphBuilder.Execute();
	});
	FlushRenderingCommands();
	if (!Readback) return Out;
	ENQUEUE_RENDER_COMMAND(CSCityManualReadAllLook)([&Readback, &Rows, &Out](FRHICommandListImmediate& RHICmdList)
	{
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		if (const FUintVector4* Data = static_cast<const FUintVector4*>(Readback->Lock(Rows * sizeof(FUintVector4))))
		{
			Out.Append(Data, int32(Rows));
			Readback->Unlock();
		}
		delete Readback;
		Readback = nullptr;
	});
	FlushRenderingCommands();
	return Out;
}

uint32 AddManualReservedRows(FRDGBuilder& GraphBuilder, const FManualLotsGpu::FRender& Manual, const FVector2D& Origin, double GrowBy, FRDGBufferRef Out, uint32 FirstRow)
{
	if (!Manual.Table.IsValid() || Manual.Slots == 0) return 0;
	const FRDGBufferRef Table = GraphBuilder.RegisterExternalBuffer(Manual.Table, TEXT("CSCityManual.Table"));
	FCSCityManualReservedCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityManualReservedCS::FParameters>();
	Params->ManualTable = GraphBuilder.CreateSRV(Table);
	Params->ManualNumSlots = Manual.Slots;
	Params->ManualOrigin = FVector2f(Origin);
	Params->ManualGrowBy = float(GrowBy);
	Params->ManualFirstRow = FirstRow;
	const FIntVector Groups = CSCityManual_Groups(Manual.Slots, Params->ManualGroupsX);
	Params->ManualReservedRW = GraphBuilder.CreateUAV(Out);
	TShaderMapRef<FCSCityManualReservedCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityManual.Reserved (%u)", Manual.Slots), Shader, Params, Groups);
	return Manual.Slots;
}

FRDGBufferRef ManualReservedBuffer(FRDGBuilder& GraphBuilder, TConstArrayView<FUintVector4> CpuRows, uint32& InOutCount, const FManualLotsGpu::FRender* Manual, const FVector2D& Origin,
	double GrowBy, const TCHAR* Name)
{
	const uint32 ManualSlots = Manual && Manual->Table.IsValid() ? Manual->Slots : 0u;
	const uint32 CpuPlots = InOutCount;
	if (ManualSlots == 0)
	{
		if (CpuPlots == 0) return CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, TArray<FUintVector4>({ FUintVector4(0u, 0u, 0u, 0u) }), Name, false, false).Buffer;
		return CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, TArray<FUintVector4>(CpuRows), Name, false, false).Buffer;
	}
	const uint32 Plots = CpuPlots + ManualSlots;
	const FRDGBufferRef Out = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Plots * CSCityManual_ReservedStride), Name);
	// The CPU's rows go in first (an upload to the buffer's start), the slots' after them (written by the pass).
	if (CpuPlots > 0) GraphBuilder.QueueBufferUpload(Out, CpuRows.GetData(), uint64(CpuPlots) * CSCityManual_ReservedStride * sizeof(FUintVector4));
	AddManualReservedRows(GraphBuilder, *Manual, Origin, GrowBy, Out, CpuPlots);
	InOutCount = Plots;
	return Out;
}
}
