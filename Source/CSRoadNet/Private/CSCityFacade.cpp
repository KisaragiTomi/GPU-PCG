#include "CSCityFacade.h"

#include "ComputeShaderGenerateHelper.h"
#include "Containers/Ticker.h"
#include "CSCityFieldActor.h"
#include "CSCityGpuWrite.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSMeshWrite.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/StaticMesh.h"
#include "GameFramework/Actor.h"
#include "GlobalShader.h"
#include "Hash/xxhash.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

static_assert(CSCity::FacadeAllSlots <= CSCity::MaxGpuWriteSlots, "every facade slot needs its buffers in FFacadeGpu");

const FCSCityFacadeModule& UCSCityFacadeKit::Module(int32 Slot) const
{
	if (Slot >= CSCity::FacadePipeSlot)
	{
		switch (CSCity::EFacadePipePiece(FMath::Clamp(Slot - CSCity::FacadePipeSlot, 0, 3)))
		{
		case CSCity::EFacadePipePiece::Elbow: return Pipes.Elbow;
		case CSCity::EFacadePipePiece::Tee: return Pipes.Tee;
		case CSCity::EFacadePipePiece::Bracket: return Pipes.Bracket;
		default: return Pipes.Straight;
		}
	}
	if (Slot >= CSCity::FacadeBaseSlots)
	{
		const int32 Index = Slot - CSCity::FacadeBaseSlots;
		const FCSCityCornerSet* Sets[CSCity::FacadeCornerStyles] = { &SquareCorners, &ChamferCorners, &RoundCorners, &RoundLargeCorners };
		const FCSCityCornerSet& Set = *Sets[FMath::Clamp(Index / 4, 0, CSCity::FacadeCornerStyles - 1)];
		switch (CSCity::EFacadeCornerPiece(Index % 4))
		{
		case CSCity::EFacadeCornerPiece::Roof: return Set.RoofCorner;
		case CSCity::EFacadeCornerPiece::Parapet: return Set.ParapetCorner;
		case CSCity::EFacadeCornerPiece::Plinth: return Set.PlinthCorner;
		default: return Set.Corner;
		}
	}
	switch (CSCity::EFacadeSlot(Slot))
	{
	case CSCity::EFacadeSlot::Window: return Window;
	case CSCity::EFacadeSlot::Door: return Door;
	case CSCity::EFacadeSlot::Corner: return Corner;
	case CSCity::EFacadeSlot::Parapet: return Parapet;
	case CSCity::EFacadeSlot::Roof: return Roof;
	case CSCity::EFacadeSlot::CornerInner: return CornerInner;
	case CSCity::EFacadeSlot::GroundWall: return GroundWall;
	case CSCity::EFacadeSlot::GroundWindow: return GroundWindow;
	case CSCity::EFacadeSlot::RoofCorner: return RoofCorner;
	case CSCity::EFacadeSlot::ParapetCorner: return ParapetCorner;
	case CSCity::EFacadeSlot::Soffit: return Soffit;
	case CSCity::EFacadeSlot::Column: return Column;
	case CSCity::EFacadeSlot::Plinth: return Plinth;
	case CSCity::EFacadeSlot::PlinthCorner: return PlinthCorner;
	case CSCity::EFacadeSlot::Platform: return Platform;
	case CSCity::EFacadeSlot::Stair: return Stair;
	default: return Wall;
	}
}

UCSCityFacadeKit* UCSCityFacadeKit::Default()
{
	return LoadObject<UCSCityFacadeKit>(nullptr, TEXT("/PCGPlugins/CSRoadNet/Houses/Facade/DA_FacadeKit_Simple.DA_FacadeKit_Simple"));
}

BEGIN_SHADER_PARAMETER_STRUCT(FCSCityFacadeCommon, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FacadeBuildingsF)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FacadeBuildingsU)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FacadeFieldTable)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FacadeFieldPages)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FacadeFieldStyles)
	SHADER_PARAMETER(FIntVector4, FacadeFieldBox)
	SHADER_PARAMETER(uint32, FacadeFieldOn)
	SHADER_PARAMETER(uint32, FacadeFieldStylesOn)
	SHADER_PARAMETER(uint32, FacadeStyleBank)
	SHADER_PARAMETER(uint32, FacadeStyleKits)
	SHADER_PARAMETER(FVector4f, FacadeOrigin)
	SHADER_PARAMETER(uint32, FacadeNumBuildings)
	SHADER_PARAMETER(uint32, FacadeNumThreads)
	SHADER_PARAMETER_ARRAY(FVector4f, FacadeSlotMin, [CSCity::FacadeSlots])
	SHADER_PARAMETER_ARRAY(FVector4f, FacadeSlotSize, [CSCity::FacadeSlots])
	SHADER_PARAMETER(FVector4f, FacadeShapeWeights)
	SHADER_PARAMETER(FVector4f, FacadeChances)
	SHADER_PARAMETER(float, FacadeStorey)
	SHADER_PARAMETER(float, FacadeGround)
	SHADER_PARAMETER(float, FacadeParapet)
	SHADER_PARAMETER(float, FacadePlinthSink)
	SHADER_PARAMETER(float, FacadeWindowChance)
	SHADER_PARAMETER(float, FacadeSideWindowChance)
	SHADER_PARAMETER(float, FacadeBackWindowChance)
	SHADER_PARAMETER(float, FacadeGroundWindowChance)
	SHADER_PARAMETER(float, FacadeColumnInset)
	SHADER_PARAMETER(float, FacadePlatformDepth)
	SHADER_PARAMETER(float, FacadePlatformMinDrop)
	SHADER_PARAMETER(float, FacadeMaxCorner)
	SHADER_PARAMETER(uint32, FacadeColumnGroup)
	SHADER_PARAMETER(uint32, FacadeColumnEvery)
	SHADER_PARAMETER(uint32, FacadeStairEvery)
	SHADER_PARAMETER(uint32, FacadeOverhangBays)
	SHADER_PARAMETER(uint32, FacadeMinSetbackStoreys)
	SHADER_PARAMETER(FVector4f, FacadePipeOdds)
	SHADER_PARAMETER(FVector4f, FacadePipeSizes)
	SHADER_PARAMETER(FUintVector4, FacadePipeCounts)
END_SHADER_PARAMETER_STRUCT()

class FCSCityFacadeMassCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeMassCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeMassCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, FacadeMassOut)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("FACADE_PASS"), 0);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeMassCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeMassCS", SF_Compute);

class FCSCityFacadeCountCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeCountCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeCountCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FacadeMass)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, FacadeCounts)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("FACADE_PASS"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeCountCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeCellCS", SF_Compute);

class FCSCityFacadeModulesCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeModulesCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeModulesCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FacadeMass)
		SHADER_PARAMETER(FUintVector4, FacadeSlotIdsLo)
		SHADER_PARAMETER(uint32, FacadeSlotIdsHi)
		SHADER_PARAMETER(FUintVector4, FacadeCapacityLo)
		SHADER_PARAMETER(uint32, FacadeCapacityHi)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows0)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows1)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows2)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows3)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows4)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, FacadeCounter0)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, FacadeCounter1)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, FacadeCounter2)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, FacadeCounter3)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, FacadeCounter4)
	END_SHADER_PARAMETER_STRUCT()

	// The slots one dispatch writes (more would be more UAVs than a shader may have).
	static constexpr int32 SlotsPerPass = 5;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("FACADE_PASS"), 2);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeModulesCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeCellCS", SF_Compute);

// The attachments' tables (CSCity::FFacadeAttachKit), as the passes that try pieces read them.
BEGIN_SHADER_PARAMETER_STRUCT(FCSCityFacadeAttachTables, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AttachPiecesF)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AttachPiecesU)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AttachTris)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AttachRegions)
	SHADER_PARAMETER_ARRAY(FUintVector4, AttachSlotRegions, [CSCity::FacadeSlots])
	SHADER_PARAMETER(uint32, AttachNumPieces)
	SHADER_PARAMETER(float, AttachDensity)
END_SHADER_PARAMETER_STRUCT()

// A global shader of CSCityFacade.usf's attachment passes: its entry point and FACADE_PASS.
#define CSCITY_FACADE_ATTACH_SHADER(Class, Pass) \
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); } \
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment) \
	{ \
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment); \
		OutEnvironment.SetDefine(TEXT("FACADE_PASS"), Pass); \
	}

// The pieces tried, counted per building (at its index + 1) and per mesh: FacadeAttachCS as FACADE_PASS_COUNT.
class FCSCityFacadeAttachCountCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeAttachCountCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeAttachCountCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeAttachTables, Tables)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FacadeMass)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, FacadeCounts)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AttachOffsetsRW)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_FACADE_ATTACH_SHADER(FCSCityFacadeAttachCountCS, 1)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeAttachCountCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeAttachCS", SF_Compute);

// Each building's counted tries made into where its run of candidates starts.
class FCSCityFacadeAttachScanCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeAttachScanCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeAttachScanCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AttachOffsetsRW)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_FACADE_ATTACH_SHADER(FCSCityFacadeAttachScanCS, 4)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeAttachScanCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeAttachScanCS", SF_Compute);

// The tries fitted to the walls: the ones that fit are the candidates, in their buildings' runs.
class FCSCityFacadeAttachCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeAttachCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeAttachCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeAttachTables, Tables)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FacadeMass)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AttachOffsets)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AttachCursor)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, AttachCandF)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, AttachCandU)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AttachState)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_FACADE_ATTACH_SHADER(FCSCityFacadeAttachCS, 3)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeAttachCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeAttachCS", SF_Compute);

// A round of weighing the candidates whose boxes meet against each other.
class FCSCityFacadeAttachResolveCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeAttachResolveCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeAttachResolveCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AttachOffsets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AttachCursor)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AttachCandF)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AttachCandU)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AttachStateIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AttachStateOut)
		SHADER_PARAMETER(uint32, AttachTotal)
		SHADER_PARAMETER(uint32, AttachFinal)
		SHADER_PARAMETER(float, AttachReach)
	END_SHADER_PARAMETER_STRUCT()

	// Rounds a write runs: random priorities settle nearly every candidate in a handful, the last drops what is left.
	static constexpr int32 Rounds = 8;

	CSCITY_FACADE_ATTACH_SHADER(FCSCityFacadeAttachResolveCS, 5)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeAttachResolveCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeAttachResolveCS", SF_Compute);

// The kept candidates' meshes written, up to 5 meshes a run as the modules are.
class FCSCityFacadeAttachWriteCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeAttachWriteCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeAttachWriteCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AttachPiecesF)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AttachPiecesU)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AttachCandF)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AttachCandU)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AttachState)
		SHADER_PARAMETER(uint32, AttachTotal)
		SHADER_PARAMETER(FUintVector4, FacadeSlotIdsLo)
		SHADER_PARAMETER(uint32, FacadeSlotIdsHi)
		SHADER_PARAMETER(FUintVector4, FacadeCapacityLo)
		SHADER_PARAMETER(uint32, FacadeCapacityHi)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows0)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows1)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows2)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows3)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows4)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, FacadeCounter0)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, FacadeCounter1)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, FacadeCounter2)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, FacadeCounter3)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, FacadeCounter4)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_FACADE_ATTACH_SHADER(FCSCityFacadeAttachWriteCS, 6)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeAttachWriteCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeAttachWriteCS", SF_Compute);

namespace CSCity
{
int32 FacadeCornerSlot(ECSCityCornerStyle Style, EFacadeCornerPiece Piece)
{
	if (Style == ECSCityCornerStyle::Auto)
	{
		switch (Piece)
		{
		case EFacadeCornerPiece::Roof: return int32(EFacadeSlot::RoofCorner);
		case EFacadeCornerPiece::Parapet: return int32(EFacadeSlot::ParapetCorner);
		case EFacadeCornerPiece::Plinth: return int32(EFacadeSlot::PlinthCorner);
		default: return int32(EFacadeSlot::Corner);
		}
	}
	return FacadeBaseSlots + (int32(Style) - 1) * 4 + int32(Piece);
}

FFieldBinding BindField(FRDGBuilder& GraphBuilder, const FFacadeFieldGpu* Field)
{
	FFieldBinding Out;
	static const TArray<uint32> Nothing = { 0u };
	const FRDGBufferSRVRef None = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Nothing, TEXT("CSCityField.None"), false, true).SRV;
	Out.Table = None;
	Out.Pages = None;
	Out.Styles = None;
	if (!Field || !Field->Table.IsValid() || !Field->Pages.IsValid()) return Out;
	Out.Table = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Field->Table)));
	Out.Pages = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Field->Pages)));
	Out.Box = FIntVector4(Field->FirstPage.X, Field->FirstPage.Y, Field->TableSize.X, Field->TableSize.Y);
	Out.On = 1;
	if (Field->Styles.IsValid())
	{
		Out.Styles = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Field->Styles)));
		Out.StylesOn = 1;
	}
	return Out;
}

void GrowSlot(FFacadeGpu::FSlot& Slot, uint32 Count)
{
	if (Count == 0)
	{
		Slot = FFacadeGpu::FSlot();
		return;
	}
	if (Slot.Rows.IsValid() && Slot.Capacity >= Count) return;
	const uint32 Capacity = Align(Count + Count / 4, 16u);
	FRDGBufferDesc RowsDesc = FRDGBufferDesc::CreateBufferDesc(sizeof(FVector4f), Capacity * CS_GPU_INSTANCED_ROW_FLOAT4S);
	RowsDesc.Usage |= EBufferUsageFlags::SourceCopy;
	Slot.Rows = AllocatePooledBuffer(RowsDesc, TEXT("CSCity.Rows"));
	FRDGBufferDesc CounterDesc = FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1);
	CounterDesc.Usage |= EBufferUsageFlags::SourceCopy;
	Slot.Counter = AllocatePooledBuffer(CounterDesc, TEXT("CSCity.Counter"));
	Slot.Capacity = Capacity;
}

void LandSlot(AActor& Owner, USceneComponent* Parent, const FString& Name, bool bFollowParent, const FVector& Origin, const FBox& Bounds, UStaticMesh* Mesh, uint32 Count, const FFacadeGpu::FSlot& Landed, TObjectPtr<UCSGpuInstancedMeshComponent>& Component)
{
	if (Count == 0 || !Mesh)
	{
		if (Component) Component->DestroyComponent();
		Component = nullptr;
		return;
	}
	if (!Component || !IsValid(Component))
	{
		// Made at build time, never saved or copied.
		const FName Unique = MakeUniqueObjectName(&Owner, UCSGpuInstancedMeshComponent::StaticClass(), FName(*Name));
		Component = NewObject<UCSGpuInstancedMeshComponent>(&Owner, Unique, RF_Transient | RF_DuplicateTransient);
		if (Parent) Component->SetupAttachment(Parent);
		Component->SetUsingAbsoluteLocation(!bFollowParent);
		Component->SetUsingAbsoluteRotation(!bFollowParent);
		Component->SetUsingAbsoluteScale(true);
		Component->RegisterComponent();
	}
	if (Component->BaseMesh != Mesh) Component->SetBaseMesh(Mesh);
	if (!Component->GetComponentLocation().Equals(Origin, 0.01) || !Component->GetComponentQuat().Equals(FQuat::Identity, 1e-6)) Component->SetWorldLocationAndRotation(Origin, FQuat::Identity);
	FCSGpuInstanceSourceGPU Source;
	Source.PackedInstances = Landed.Rows;
	Source.Counter = Landed.Counter;
	Source.Capacity = Landed.Capacity;
	Source.LocalBounds = Bounds.IsValid ? Bounds : FBox(FVector(-100.0), FVector(100.0));
	// Every write lands here and says so.
	Source.bNotifiesChanges = true;
	const FCSGpuInstanceSourceGPU& Held = Component->GetInstanceSourceGPU();
	const bool bSame = Held.PackedInstances == Source.PackedInstances && Held.Counter == Source.Counter && Held.Capacity == Source.Capacity && Held.LocalBounds.Equals(Source.LocalBounds) && Held.bNotifiesChanges;
	if (bSame) Component->NotifyInstanceSourceChanged();
	else Component->SetInstanceSourceGPU(Source);
}

namespace
{
// A facade slot's capacity for Count instances (CityEditGpu A10): steps of 2^k and 1.5 x 2^k from 32, the smallest with a quarter more room
// than Count; what it holds is kept while Count stays between a quarter of it and all of it. A component is given a new source, and on the
// Nanite path a new proxy (its GPU-Scene slots are the capacity), only when its capacity moves; a write of about the same size keeps it.
uint32 CSCityFacade_Capacity(uint32 Held, uint32 Count)
{
	if (Count == 0) return 0;
	if (Held >= Count && uint64(Count) * 4u >= Held) return Held;
	const uint64 Wanted = uint64(Count) + Count / 4u;
	uint64 Step = 32;
	while (Step < Wanted) Step = (Step & (Step - 1)) == 0 ? Step + Step / 2 : Step / 3 * 4;
	return uint32(FMath::Min<uint64>(Step, MAX_uint32));
}

// A facade slot's buffers for Count instances, at CSCityFacade_Capacity (render thread): kept as they are while the capacity holds, let go
// with none. (The ground's writes grow theirs by GrowSlot.)
void CSCityFacade_GrowSlot(FFacadeGpu::FSlot& Slot, uint32 Count)
{
	const uint32 Capacity = CSCityFacade_Capacity(Slot.Rows.IsValid() ? Slot.Capacity : 0u, Count);
	if (Capacity == 0)
	{
		Slot = FFacadeGpu::FSlot();
		return;
	}
	if (Slot.Rows.IsValid() && Slot.Capacity == Capacity) return;
	FRDGBufferDesc RowsDesc = FRDGBufferDesc::CreateBufferDesc(sizeof(FVector4f), Capacity * CS_GPU_INSTANCED_ROW_FLOAT4S);
	RowsDesc.Usage |= EBufferUsageFlags::SourceCopy;
	Slot.Rows = AllocatePooledBuffer(RowsDesc, TEXT("CSCity.Rows"));
	FRDGBufferDesc CounterDesc = FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1);
	CounterDesc.Usage |= EBufferUsageFlags::SourceCopy;
	Slot.Counter = AllocatePooledBuffer(CounterDesc, TEXT("CSCity.Counter"));
	Slot.Capacity = Capacity;
}

// The box a slot's component is given (CityEditGpu A10), in its space (the write's origin, unturned): what the write's buildings may fill
// (Needed), grown out to a 16 m grid; or the box it holds already while that holds Needed and is no more than a step larger each way.
FBox CSCityFacade_StableBounds(const FBox& Needed, const FBox& Held)
{
	if (!Needed.IsValid) return Needed;
	constexpr double Step = 1600.0;
	const FVector Min(FMath::FloorToDouble(Needed.Min.X / Step), FMath::FloorToDouble(Needed.Min.Y / Step), FMath::FloorToDouble(Needed.Min.Z / Step));
	const FVector Max(FMath::CeilToDouble(Needed.Max.X / Step), FMath::CeilToDouble(Needed.Max.Y / Step), FMath::CeilToDouble(Needed.Max.Z / Step));
	const FBox Snapped(Min * Step, Max * Step);
	if (Held.IsValid && Held.IsInsideOrOn(Needed) && Snapped.ExpandBy(Step).IsInsideOrOn(Held)) return Held;
	return Snapped;
}

// The slots a kit with bPlacedByOrigin places by their mesh's origin: the outer corners' pieces (the kit's own and each corner
// style's, all but the roof's), the parapet and the plinth, which may stand out of the walls.
bool CSCityFacade_ByOrigin(int32 Slot)
{
	if (Slot >= FacadeBaseSlots && Slot < FacadePipeSlot) return EFacadeCornerPiece((Slot - FacadeBaseSlots) % 4) != EFacadeCornerPiece::Roof;
	const EFacadeSlot Kind = EFacadeSlot(Slot);
	return Slot < FacadeBaseSlots && (Kind == EFacadeSlot::Corner || Kind == EFacadeSlot::ParapetCorner || Kind == EFacadeSlot::PlinthCorner || Kind == EFacadeSlot::Parapet || Kind == EFacadeSlot::Plinth);
}

// How far a corner piece reaches along the wall it starts and into the building: placed by its origin, what of its box lies past the
// origin that way (what stands out of the walls does not count); else its box's size.
FVector2D CSCityFacade_CornerReach(const FFacadeKitShape& Shape, int32 Slot)
{
	const FBox& Box = Shape.Bounds[Slot];
	if (Shape.bPlacedByOrigin && CSCityFacade_ByOrigin(Slot)) return FVector2D(FMath::Max(Box.Max.X, 0.0), FMath::Max(-Box.Min.Y, 0.0));
	return FVector2D(Box.GetSize().X, Box.GetSize().Y);
}

// A box turned by quarter turns about Z, counter-clockwise from above.
FBox CSCityFacade_Turned(const FBox& Box, int32 Turns)
{
	FBox Out(ForceInit);
	for (const FVector& Corner : { Box.Min, Box.Max, FVector(Box.Min.X, Box.Max.Y, Box.Min.Z), FVector(Box.Max.X, Box.Min.Y, Box.Max.Z) })
	{
		FVector P = Corner;
		for (int32 T = 0; T < (Turns & 3); T++) P = FVector(-P.Y, P.X, P.Z);
		Out += P;
	}
	return Out;
}

// What the passes take: the kit's numbers.
struct FCSCityFacadeConstants
{
	FVector4f SlotMin[FacadeSlots];
	// .w: 0 without a mesh, 1 with one, 2 with one placed by its origin (the kit's bPlacedByOrigin, CSCityFacade_ByOrigin).
	FVector4f SlotSize[FacadeSlots];
	FVector4f ShapeWeights;
	FVector4f Chances;
	float Storey, Ground, Parapet, PlinthSink, WindowChance, SideWindowChance, BackWindowChance, GroundWindowChance, ColumnInset, PlatformDepth, PlatformMinDrop, MaxCorner;
	uint32 ColumnGroup, ColumnEvery, StairEvery, OverhangBays, MinSetbackStoreys;
	// The pipes (all 0 without them): a wall's odds, a branch's, to the top's, from the base's; the main and thin diameters, a branch's
	// height, the brackets' spacing; thin ones at most, a branch's bays at most.
	FVector4f PipeOdds = FVector4f::Zero();
	FVector4f PipeSizes = FVector4f::Zero();
	FUintVector4 PipeCounts = FUintVector4(0u, 0u, 0u, 0u);
	// Not the kit's: which bank of a write with style kits this is, and how many style kits it has (0: no vote).
	uint32 StyleBank = 0;
	uint32 StyleKits = 0;
};

FCSCityFacadeConstants CSCityFacade_Constants(const FFacadeKitShape& Shape)
{
	FCSCityFacadeConstants Out;
	for (int32 Slot = 0; Slot < FacadeSlots; Slot++)
	{
		const FBox& Box = Shape.Bounds[Slot];
		const bool bHas = Shape.bHas[Slot];
		// A kit put together by hand may leave a slot's box out: the counts do not need it.
		const bool bBox = bHas && Box.IsValid;
		const float Kind = !bHas ? 0.0f : bBox && Shape.bPlacedByOrigin && CSCityFacade_ByOrigin(Slot) ? 2.0f : 1.0f;
		Out.SlotMin[Slot] = bBox ? FVector4f(FVector3f(Box.Min), float(Shape.Turns[Slot])) : FVector4f::Zero();
		Out.SlotSize[Slot] = bBox ? FVector4f(FVector3f(Box.GetSize()), Kind) : FVector4f(1.0f, 1.0f, 1.0f, Kind);
	}
	// The widest corner piece any style has, as the passes take its width and depth from its box (FacadeSlotReach): how far round a
	// corner its roof tiles are looked for.
	double Widest = 0.0;
	for (int32 Style = 0; Style <= FacadeCornerStyles; Style++)
	{
		const int32 Slot = FacadeCornerSlot(ECSCityCornerStyle(Style), EFacadeCornerPiece::Corner);
		if (!Shape.bHas[Slot]) continue;
		const FVector2D Reach = Shape.Bounds[Slot].IsValid ? CSCityFacade_CornerReach(Shape, Slot) : FVector2D(1.0, 1.0);
		Widest = FMath::Max3(Widest, Reach.X, Reach.Y);
	}
	Out.MaxCorner = float(Widest);
	Out.ShapeWeights = FVector4f(Shape.ShapeWeights[0], Shape.ShapeWeights[1], Shape.ShapeWeights[2], Shape.ShapeWeights[3]);
	Out.Chances = FVector4f(Shape.ShapeWeights[4], Shape.SetbackChance, Shape.PodiumChance, Shape.OverhangChance);
	Out.Storey = float(Shape.Storey);
	Out.Ground = float(Shape.GroundHeight());
	Out.Parapet = float(Shape.Parapet);
	Out.PlinthSink = float(Shape.PlinthSink);
	Out.WindowChance = float(Shape.WindowChance);
	Out.SideWindowChance = float(Shape.SideWindowChance);
	Out.BackWindowChance = float(Shape.BackWindowChance);
	Out.GroundWindowChance = float(Shape.GroundWindowChance);
	Out.ColumnInset = float(Shape.ColumnInset);
	Out.PlatformDepth = float(Shape.PlatformDepth);
	Out.PlatformMinDrop = float(Shape.PlatformMinDrop);
	Out.ColumnGroup = uint32(Shape.ColumnGroup);
	Out.ColumnEvery = uint32(FMath::Max(Shape.ColumnEvery, 1));
	Out.StairEvery = uint32(FMath::Max(Shape.StairEvery, 1));
	Out.OverhangBays = uint32(FMath::Max(Shape.OverhangBays, 1));
	Out.MinSetbackStoreys = uint32(Shape.MinSetbackStoreys);
	if (Shape.HasPipes())
	{
		Out.PipeOdds = FVector4f(Shape.PipeChance, Shape.PipeBranchChance, Shape.PipeFullHeightChance, Shape.PipeFromBaseChance);
		Out.PipeSizes = FVector4f(float(Shape.PipeDiameter), float(Shape.PipeThinDiameter), float(Shape.PipeBranchHeight), float(Shape.PipeBracketEvery));
		Out.PipeCounts = FUintVector4(uint32(FMath::Clamp(Shape.PipeCompanions, 0, 2)), uint32(FMath::Clamp(Shape.PipeBranchBays, 1, 8)), 0u, 0u);
	}
	return Out;
}

// One write, from the game thread to the render thread and back.
struct FFacadeJob : public FGpuWrite
{
	virtual void Look(FRHICommandListImmediate& RHICmdList) override;
	virtual void Land() override;

	TArray<FVector4f> BuildingsF;
	TArray<FUintVector4> BuildingsU;
	FCSCityFacadeConstants Constants;
	FVector Origin = FVector::ZeroVector;
	uint32 NumThreads = 0;
	TSharedPtr<FFacadeFieldGpu> Field;
	bool bReadMass = false;
	bool bReadRows = false;
	// The kit's attachments, when it has any that can go on.
	FFacadeAttachKit Attach;
	bool bAttach = false;
	// The slots it writes (Gpu's own, or one of its banks for a style kit after the first) and which bank of how many it is: it lands
	// in the components from FacadeAllSlots * Bank on.
	TSharedPtr<FFacadeGpu> SlotGpu;
	int32 Bank = 0;
	int32 Banks = 1;

	// Render thread, until it lands. Counts: the modules a slot, then the candidates each attachment mesh may get; AttachTotal
	// the tries in all, and AttachOffsets each building's run of candidates, from the count graph to the modules graph.
	FRHIGPUBufferReadback* CountsReadback = nullptr;
	FRHIGPUBufferReadback* MassReadback = nullptr;
	FRHIGPUBufferReadback* RowsReadback[FacadeSlots] = {};
	uint32 Counts[FacadeAllSlots] = {};
	uint32 AttachTotal = 0;
	TRefCountPtr<FRDGPooledBuffer> AttachOffsets;
	TArray<FUintVector4> Mass;
	TArray<FVector4f> Rows[FacadeSlots];
	FFacadeGpu::FSlot Landed[FacadeAllSlots];
	// Tests (bReadRows): the candidates, their final states, and the instances written to each attachment mesh.
	FRHIGPUBufferReadback* AttachReadback[3] = {};
	FRHIGPUBufferReadback* AttachWrittenReadback[FacadeAttachSlots] = {};
	TArray<FVector4f> AttachCandF;
	TArray<FUintVector4> AttachCandU;
	TArray<uint32> AttachState;
	uint32 AttachWritten[FacadeAttachSlots] = {};

	// Game thread, where it lands.
	TWeakObjectPtr<AActor> Owner;
	TWeakObjectPtr<USceneComponent> Parent;
	FString Name;
	bool bFollowParent = false;
	FBox Bounds = FBox(ForceInit);
	TWeakObjectPtr<UStaticMesh> Meshes[FacadeAllSlots];
	FFacadeComponents Components;
	TFunction<void(TConstArrayView<FFacadeMassing>)> OnMassing;

	virtual ~FFacadeJob() override
	{
		TArray<FRHIGPUBufferReadback*> Readbacks;
		if (CountsReadback) Readbacks.Add(CountsReadback);
		if (MassReadback) Readbacks.Add(MassReadback);
		for (FRHIGPUBufferReadback* Readback : RowsReadback) if (Readback) Readbacks.Add(Readback);
		for (FRHIGPUBufferReadback* Readback : AttachReadback) if (Readback) Readbacks.Add(Readback);
		for (FRHIGPUBufferReadback* Readback : AttachWrittenReadback) if (Readback) Readbacks.Add(Readback);
		if (Readbacks.Num() == 0 && !AttachOffsets.IsValid()) return;
		// The readbacks and the buffer the two graphs share go on the render thread.
		ENQUEUE_RENDER_COMMAND(CSCityFacadeReadbacks)([Readbacks = MoveTemp(Readbacks), Offsets = MoveTemp(AttachOffsets)](FRHICommandListImmediate&) mutable
		{
			for (FRHIGPUBufferReadback* Readback : Readbacks) delete Readback;
			Offsets.SafeRelease();
		});
	}
};

// What every pass reads: the buildings and the field.
void CSCityFacade_Common(FRDGBuilder& GraphBuilder, const FFacadeJob& Job, FCSCityFacadeCommon& Out)
{
	Out.FacadeBuildingsF = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Job.BuildingsF, TEXT("CSCityFacade.BuildingsF"), false, true).SRV;
	Out.FacadeBuildingsU = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Job.BuildingsU, TEXT("CSCityFacade.BuildingsU"), false, true).SRV;
	const FFieldBinding Field = BindField(GraphBuilder, Job.Field.Get());
	Out.FacadeFieldTable = Field.Table;
	Out.FacadeFieldPages = Field.Pages;
	Out.FacadeFieldStyles = Field.Styles;
	Out.FacadeFieldBox = Field.Box;
	Out.FacadeFieldOn = Field.On;
	Out.FacadeFieldStylesOn = Field.StylesOn;
	Out.FacadeStyleBank = Job.Constants.StyleBank;
	Out.FacadeStyleKits = Job.Constants.StyleKits;
	Out.FacadeOrigin = FVector4f(FVector3f(Job.Origin), 0.0f);
	Out.FacadeNumBuildings = uint32(Job.BuildingsU.Num());
	Out.FacadeNumThreads = Job.NumThreads;
	const FCSCityFacadeConstants& C = Job.Constants;
	for (int32 Slot = 0; Slot < FacadeSlots; Slot++)
	{
		Out.FacadeSlotMin[Slot] = C.SlotMin[Slot];
		Out.FacadeSlotSize[Slot] = C.SlotSize[Slot];
	}
	Out.FacadeShapeWeights = C.ShapeWeights;
	Out.FacadeChances = C.Chances;
	Out.FacadeStorey = C.Storey;
	Out.FacadeGround = C.Ground;
	Out.FacadeParapet = C.Parapet;
	Out.FacadePlinthSink = C.PlinthSink;
	Out.FacadeWindowChance = C.WindowChance;
	Out.FacadeSideWindowChance = C.SideWindowChance;
	Out.FacadeBackWindowChance = C.BackWindowChance;
	Out.FacadeGroundWindowChance = C.GroundWindowChance;
	Out.FacadeColumnInset = C.ColumnInset;
	Out.FacadePlatformDepth = C.PlatformDepth;
	Out.FacadePlatformMinDrop = C.PlatformMinDrop;
	Out.FacadeMaxCorner = C.MaxCorner;
	Out.FacadeColumnGroup = C.ColumnGroup;
	Out.FacadeColumnEvery = C.ColumnEvery;
	Out.FacadeStairEvery = C.StairEvery;
	Out.FacadeOverhangBays = C.OverhangBays;
	Out.FacadeMinSetbackStoreys = C.MinSetbackStoreys;
	Out.FacadePipeOdds = C.PipeOdds;
	Out.FacadePipeSizes = C.PipeSizes;
	Out.FacadePipeCounts = C.PipeCounts;
}

// What the passes that try pieces read: the kit's attachments, uploaded.
void CSCityFacade_AttachTables(FRDGBuilder& GraphBuilder, const FFacadeJob& Job, FCSCityFacadeAttachTables& Out)
{
	const FFacadeAttachKit& Attach = Job.Attach;
	Out.AttachPiecesF = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Attach.PiecesF, TEXT("CSCityFacade.AttachPiecesF"), false, true).SRV;
	Out.AttachPiecesU = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Attach.PiecesU, TEXT("CSCityFacade.AttachPiecesU"), false, true).SRV;
	Out.AttachTris = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Attach.Tris, TEXT("CSCityFacade.AttachTris"), false, true).SRV;
	Out.AttachRegions = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Attach.Regions, TEXT("CSCityFacade.AttachRegions"), false, true).SRV;
	for (int32 Slot = 0; Slot < FacadeSlots; Slot++) Out.AttachSlotRegions[Slot] = Attach.SlotRegions[Slot];
	Out.AttachNumPieces = uint32(Attach.PiecesU.Num());
	Out.AttachDensity = Attach.Density;
}

FRDGBufferRef CSCityFacade_AddMass(FRDGBuilder& GraphBuilder, const FCSCityFacadeCommon& Common, const FFacadeJob& Job)
{
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), uint32(Job.BuildingsU.Num()) * 4u);
	Desc.Usage |= EBufferUsageFlags::SourceCopy;
	FRDGBufferRef Mass = GraphBuilder.CreateBuffer(Desc, TEXT("CSCityFacade.Mass"));
	FCSCityFacadeMassCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityFacadeMassCS::FParameters>();
	Params->Common = Common;
	Params->FacadeMassOut = GraphBuilder.CreateUAV(Mass);
	TShaderMapRef<FCSCityFacadeMassCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.Mass"), Shader, Params, FComputeShaderUtils::GetGroupCount(Job.BuildingsU.Num(), 64));
	return Mass;
}

// The buildings' massing and how many modules each slot gets, on their way back; with attachments, the pieces tried too, per
// mesh and per building, and each building's run of candidates kept for the modules graph.
void CSCityFacade_RunCount(FRHICommandListImmediate& RHICmdList, FFacadeJob& Job)
{
	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityFacade.Count"));
	FCSCityFacadeCommon Common;
	CSCityFacade_Common(GraphBuilder, Job, Common);
	FRDGBufferRef Mass = CSCityFacade_AddMass(GraphBuilder, Common, Job);
	// The modules a slot, the candidates an attachment mesh may get, the tries in all.
	const uint32 NumCounts = FacadeAllSlots + 1;
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), NumCounts);
	Desc.Usage |= EBufferUsageFlags::SourceCopy;
	FRDGBufferRef Counts = GraphBuilder.CreateBuffer(Desc, TEXT("CSCityFacade.Counts"));
	FRDGBufferUAVRef CountsUAV = GraphBuilder.CreateUAV(Counts);
	AddClearUAVPass(GraphBuilder, CountsUAV, 0u);
	FCSCityFacadeCountCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityFacadeCountCS::FParameters>();
	Params->Common = Common;
	Params->FacadeMass = GraphBuilder.CreateSRV(Mass);
	Params->FacadeCounts = CountsUAV;
	TShaderMapRef<FCSCityFacadeCountCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.Count"), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(Job.NumThreads), 64));
	if (Job.bAttach)
	{
		FRDGBufferRef Offsets = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), uint32(Job.BuildingsU.Num()) + 1u), TEXT("CSCityFacade.AttachOffsets"));
		FRDGBufferUAVRef OffsetsUAV = GraphBuilder.CreateUAV(Offsets);
		AddClearUAVPass(GraphBuilder, OffsetsUAV, 0u);
		FCSCityFacadeAttachCountCS::FParameters* Count = GraphBuilder.AllocParameters<FCSCityFacadeAttachCountCS::FParameters>();
		Count->Common = Common;
		CSCityFacade_AttachTables(GraphBuilder, Job, Count->Tables);
		Count->FacadeMass = GraphBuilder.CreateSRV(Mass);
		Count->FacadeCounts = CountsUAV;
		Count->AttachOffsetsRW = OffsetsUAV;
		TShaderMapRef<FCSCityFacadeAttachCountCS> CountShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.AttachCount"), CountShader, Count, FComputeShaderUtils::GetGroupCount(int32(Job.NumThreads), 64));
		FCSCityFacadeAttachScanCS::FParameters* Scan = GraphBuilder.AllocParameters<FCSCityFacadeAttachScanCS::FParameters>();
		Scan->Common = Common;
		Scan->AttachOffsetsRW = OffsetsUAV;
		TShaderMapRef<FCSCityFacadeAttachScanCS> ScanShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.AttachScan"), ScanShader, Scan, FIntVector(1, 1, 1));
		GraphBuilder.QueueBufferExtraction(Offsets, &Job.AttachOffsets, ERHIAccess::SRVMask);
	}
	Job.CountsReadback = new FRHIGPUBufferReadback(TEXT("CSCityFacade.CountsReadback"));
	AddEnqueueCopyPass(GraphBuilder, Job.CountsReadback, Counts, sizeof(uint32) * NumCounts);
	if (Job.bReadMass)
	{
		Job.MassReadback = new FRHIGPUBufferReadback(TEXT("CSCityFacade.MassReadback"));
		AddEnqueueCopyPass(GraphBuilder, Job.MassReadback, Mass, sizeof(FUintVector4) * 4u * uint32(Job.BuildingsU.Num()));
	}
	GraphBuilder.Execute();
}

// The counts are back: each slot's buffers grown or let go, and the modules written. The massing is drawn again: the seeds and the
// field are the same, so that is what was counted, and if the field has changed a later write is on its way and the capacity holds.
// With attachments, then: the tries fitted into candidates in their buildings' runs, the candidates weighed against each other a
// round at a time, and the kept ones written to their meshes' slots.
void CSCityFacade_RunModules(FRHICommandListImmediate& RHICmdList, FFacadeJob& Job)
{
	FFacadeGpu& Gpu = Job.SlotGpu ? *Job.SlotGpu : *Job.Gpu;
	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityFacade.Modules"));
	const bool bAttach = Job.bAttach && Job.AttachTotal > 0 && Job.AttachOffsets.IsValid();
	TArray<int32> Used;
	TArray<int32> AttachUsed;
	FRDGBufferRef Rows[FacadeAllSlots] = {};
	FRDGBufferRef Counters[FacadeAllSlots] = {};
	for (int32 Slot = 0; Slot < FacadeAllSlots; Slot++)
	{
		FFacadeGpu::FSlot& One = Gpu.Slots[Slot];
		const uint32 Count = Slot < FacadeSlots || bAttach ? Job.Counts[Slot] : 0u;
		CSCityFacade_GrowSlot(One, Count);
		if (Count == 0) continue;
		(Slot < FacadeSlots ? Used : AttachUsed).Add(Slot);
		Rows[Slot] = GraphBuilder.RegisterExternalBuffer(One.Rows, TEXT("CSCityFacade.Rows"));
		Counters[Slot] = GraphBuilder.RegisterExternalBuffer(One.Counter, TEXT("CSCityFacade.Counter"));
		// The component never clears it: a write starts from none.
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Counters[Slot], PF_R32_UINT)), 0u);
	}
	// Up to 5 slots' rows and counters to a pass (their ids less Base); a pass short of slots binds a scratch buffer pair in the
	// rest (cleared, never written: no slot maps there).
	FRDGBufferRef SpareRows = nullptr;
	FRDGBufferRef SpareCounter = nullptr;
	auto BindSlots = [&](TConstArrayView<int32> Slots, uint32 Base, FRDGBufferUAVRef* const* RowUAVs, FRDGBufferUAVRef* const* CounterUAVs, FUintVector4& IdsLo, uint32& IdsHi, FUintVector4& CapacityLo, uint32& CapacityHi)
	{
		uint32 Ids[FCSCityFacadeModulesCS::SlotsPerPass] = { MAX_uint32, MAX_uint32, MAX_uint32, MAX_uint32, MAX_uint32 };
		uint32 Capacity[FCSCityFacadeModulesCS::SlotsPerPass] = {};
		for (int32 Local = 0; Local < FCSCityFacadeModulesCS::SlotsPerPass; Local++)
		{
			FRDGBufferRef RowBuffer;
			FRDGBufferRef CounterBuffer;
			if (Local < Slots.Num())
			{
				const int32 Slot = Slots[Local];
				RowBuffer = Rows[Slot];
				CounterBuffer = Counters[Slot];
				Ids[Local] = uint32(Slot) - Base;
				Capacity[Local] = Gpu.Slots[Slot].Capacity;
			}
			else
			{
				if (!SpareRows)
				{
					SpareRows = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(FVector4f), CS_GPU_INSTANCED_ROW_FLOAT4S), TEXT("CSCityFacade.SpareRows"));
					SpareCounter = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1), TEXT("CSCityFacade.SpareCounter"));
					AddClearUAVFloatPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(SpareRows, PF_A32B32G32R32F)), 0.0f);
					AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(SpareCounter, PF_R32_UINT)), 0u);
				}
				RowBuffer = SpareRows;
				CounterBuffer = SpareCounter;
			}
			*RowUAVs[Local] = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(RowBuffer, PF_A32B32G32R32F));
			*CounterUAVs[Local] = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(CounterBuffer, PF_R32_UINT));
		}
		IdsLo = FUintVector4(Ids[0], Ids[1], Ids[2], Ids[3]);
		IdsHi = Ids[4];
		CapacityLo = FUintVector4(Capacity[0], Capacity[1], Capacity[2], Capacity[3]);
		CapacityHi = Capacity[4];
	};
	FCSCityFacadeCommon Common;
	FRDGBufferSRVRef MassSRV = nullptr;
	if (Used.Num() > 0 || bAttach)
	{
		CSCityFacade_Common(GraphBuilder, Job, Common);
		MassSRV = GraphBuilder.CreateSRV(CSCityFacade_AddMass(GraphBuilder, Common, Job));
	}
	TShaderMapRef<FCSCityFacadeModulesCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	for (int32 First = 0; First < Used.Num(); First += FCSCityFacadeModulesCS::SlotsPerPass)
	{
		const int32 Count = FMath::Min(FCSCityFacadeModulesCS::SlotsPerPass, Used.Num() - First);
		FCSCityFacadeModulesCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityFacadeModulesCS::FParameters>();
		Params->Common = Common;
		Params->FacadeMass = MassSRV;
		FRDGBufferUAVRef* RowUAVs[FCSCityFacadeModulesCS::SlotsPerPass] = { &Params->FacadeRows0, &Params->FacadeRows1, &Params->FacadeRows2, &Params->FacadeRows3, &Params->FacadeRows4 };
		FRDGBufferUAVRef* CounterUAVs[FCSCityFacadeModulesCS::SlotsPerPass] = { &Params->FacadeCounter0, &Params->FacadeCounter1, &Params->FacadeCounter2, &Params->FacadeCounter3, &Params->FacadeCounter4 };
		BindSlots(MakeArrayView(Used).Slice(First, Count), 0u, RowUAVs, CounterUAVs, Params->FacadeSlotIdsLo, Params->FacadeSlotIdsHi, Params->FacadeCapacityLo, Params->FacadeCapacityHi);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.Modules %d of %d slots", Count, Used.Num()), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(Job.NumThreads), 64));
	}
	if (bAttach)
	{
		const uint32 Total = Job.AttachTotal;
		FRDGBufferRef Offsets = GraphBuilder.RegisterExternalBuffer(Job.AttachOffsets, TEXT("CSCityFacade.AttachOffsets"));
		FRDGBufferRef Cursor = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), uint32(Job.BuildingsU.Num())), TEXT("CSCityFacade.AttachCursor"));
		FRDGBufferDesc CandFDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), Total * 3u);
		FRDGBufferDesc CandUDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Total);
		FRDGBufferDesc StateDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Total);
		for (FRDGBufferDesc* Desc : { &CandFDesc, &CandUDesc, &StateDesc }) Desc->Usage |= EBufferUsageFlags::SourceCopy;
		FRDGBufferRef CandF = GraphBuilder.CreateBuffer(CandFDesc, TEXT("CSCityFacade.AttachCandF"));
		FRDGBufferRef CandU = GraphBuilder.CreateBuffer(CandUDesc, TEXT("CSCityFacade.AttachCandU"));
		const FRDGBufferRef States[2] = { GraphBuilder.CreateBuffer(StateDesc, TEXT("CSCityFacade.AttachStateA")), GraphBuilder.CreateBuffer(StateDesc, TEXT("CSCityFacade.AttachStateB")) };
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Cursor), 0u);
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(States[0]), 0u);
		// The tries fitted to the walls: each that fits a candidate, in its building's run.
		FCSCityFacadeAttachCS::FParameters* Fit = GraphBuilder.AllocParameters<FCSCityFacadeAttachCS::FParameters>();
		Fit->Common = Common;
		CSCityFacade_AttachTables(GraphBuilder, Job, Fit->Tables);
		Fit->FacadeMass = MassSRV;
		Fit->AttachOffsets = GraphBuilder.CreateSRV(Offsets);
		Fit->AttachCursor = GraphBuilder.CreateUAV(Cursor);
		Fit->AttachCandF = GraphBuilder.CreateUAV(CandF);
		Fit->AttachCandU = GraphBuilder.CreateUAV(CandU);
		Fit->AttachState = GraphBuilder.CreateUAV(States[0]);
		TShaderMapRef<FCSCityFacadeAttachCS> FitShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.AttachFit"), FitShader, Fit, FComputeShaderUtils::GetGroupCount(int32(Job.NumThreads), 64));
		// The rounds, each reading one state buffer and writing the other; the last leaves them in the first.
		TShaderMapRef<FCSCityFacadeAttachResolveCS> ResolveShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		for (int32 Round = 0; Round < FCSCityFacadeAttachResolveCS::Rounds; Round++)
		{
			FCSCityFacadeAttachResolveCS::FParameters* Resolve = GraphBuilder.AllocParameters<FCSCityFacadeAttachResolveCS::FParameters>();
			Resolve->Common = Common;
			Resolve->AttachOffsets = GraphBuilder.CreateSRV(Offsets);
			Resolve->AttachCursor = GraphBuilder.CreateSRV(Cursor);
			Resolve->AttachCandF = GraphBuilder.CreateSRV(CandF);
			Resolve->AttachCandU = GraphBuilder.CreateSRV(CandU);
			Resolve->AttachStateIn = GraphBuilder.CreateSRV(States[Round & 1]);
			Resolve->AttachStateOut = GraphBuilder.CreateUAV(States[(Round + 1) & 1]);
			Resolve->AttachTotal = Total;
			Resolve->AttachFinal = Round + 1 == FCSCityFacadeAttachResolveCS::Rounds ? 1u : 0u;
			Resolve->AttachReach = Job.Attach.Reach;
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.AttachResolve %d", Round), ResolveShader, Resolve, FComputeShaderUtils::GetGroupCount(int32(Total), 64));
		}
		static_assert((FCSCityFacadeAttachResolveCS::Rounds & 1) == 0, "the rounds leave the states in the first buffer");
		const FRDGBufferRef Final = States[0];
		// The kept ones written, 5 meshes a pass, from the pieces the fit uploaded.
		const FRDGBufferSRVRef PiecesF = Fit->Tables.AttachPiecesF;
		const FRDGBufferSRVRef PiecesU = Fit->Tables.AttachPiecesU;
		TShaderMapRef<FCSCityFacadeAttachWriteCS> WriteShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		for (int32 First = 0; First < AttachUsed.Num(); First += FCSCityFacadeModulesCS::SlotsPerPass)
		{
			const int32 Count = FMath::Min(FCSCityFacadeModulesCS::SlotsPerPass, AttachUsed.Num() - First);
			FCSCityFacadeAttachWriteCS::FParameters* Write = GraphBuilder.AllocParameters<FCSCityFacadeAttachWriteCS::FParameters>();
			Write->Common = Common;
			Write->AttachPiecesF = PiecesF;
			Write->AttachPiecesU = PiecesU;
			Write->AttachCandF = GraphBuilder.CreateSRV(CandF);
			Write->AttachCandU = GraphBuilder.CreateSRV(CandU);
			Write->AttachState = GraphBuilder.CreateSRV(Final);
			Write->AttachTotal = Total;
			FRDGBufferUAVRef* RowUAVs[FCSCityFacadeModulesCS::SlotsPerPass] = { &Write->FacadeRows0, &Write->FacadeRows1, &Write->FacadeRows2, &Write->FacadeRows3, &Write->FacadeRows4 };
			FRDGBufferUAVRef* CounterUAVs[FCSCityFacadeModulesCS::SlotsPerPass] = { &Write->FacadeCounter0, &Write->FacadeCounter1, &Write->FacadeCounter2, &Write->FacadeCounter3, &Write->FacadeCounter4 };
			BindSlots(MakeArrayView(AttachUsed).Slice(First, Count), uint32(FacadeSlots), RowUAVs, CounterUAVs, Write->FacadeSlotIdsLo, Write->FacadeSlotIdsHi, Write->FacadeCapacityLo, Write->FacadeCapacityHi);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.AttachWrite %d of %d meshes", Count, AttachUsed.Num()), WriteShader, Write, FComputeShaderUtils::GetGroupCount(int32(Total), 64));
		}
		if (Job.bReadRows)
		{
			const FRDGBufferRef Read[3] = { CandF, CandU, Final };
			const uint32 Bytes[3] = { Total * 3u * uint32(sizeof(FVector4f)), Total * uint32(sizeof(FUintVector4)), Total * uint32(sizeof(uint32)) };
			for (int32 K = 0; K < 3; K++)
			{
				Job.AttachReadback[K] = new FRHIGPUBufferReadback(TEXT("CSCityFacade.AttachReadback"));
				AddEnqueueCopyPass(GraphBuilder, Job.AttachReadback[K], Read[K], Bytes[K]);
			}
		}
	}
	if (Job.bReadRows)
	{
		for (const int32 Slot : Used)
		{
			Job.RowsReadback[Slot] = new FRHIGPUBufferReadback(TEXT("CSCityFacade.RowsReadback"));
			AddEnqueueCopyPass(GraphBuilder, Job.RowsReadback[Slot], Rows[Slot], Job.Counts[Slot] * CS_GPU_INSTANCED_ROW_FLOAT4S * sizeof(FVector4f));
		}
		for (const int32 Slot : AttachUsed)
		{
			Job.AttachWrittenReadback[Slot - FacadeSlots] = new FRHIGPUBufferReadback(TEXT("CSCityFacade.AttachWrittenReadback"));
			AddEnqueueCopyPass(GraphBuilder, Job.AttachWrittenReadback[Slot - FacadeSlots], Counters[Slot], sizeof(uint32));
		}
	}
	// The instanced components' passes only read them, and leave their state to whoever wrote them.
	for (const TArray<int32>* Slots : { &Used, &AttachUsed })
	{
		for (const int32 Slot : *Slots)
		{
			GraphBuilder.SetBufferAccessFinal(Rows[Slot], ERHIAccess::SRVMask);
			GraphBuilder.SetBufferAccessFinal(Counters[Slot], ERHIAccess::SRVMask);
		}
	}
	GraphBuilder.Execute();
	for (int32 Slot = 0; Slot < FacadeAllSlots; Slot++) Job.Landed[Slot] = Gpu.Slots[Slot];
}

// On the render thread: the counts, if they are back, and on with the write.
void FFacadeJob::Look(FRHICommandListImmediate& RHICmdList)
{
	FFacadeJob& Job = *this;
	if (Job.State.load(std::memory_order_relaxed) != 0) return;
	if (Job.NumThreads > 0)
	{
		if (!Job.CountsReadback || !Job.CountsReadback->IsReady() || (Job.MassReadback && !Job.MassReadback->IsReady())) return;
		const void* CountsBack = Job.CountsReadback->Lock(sizeof(uint32) * (FacadeAllSlots + 1));
		if (!CountsBack)
		{
			Job.State.store(2, std::memory_order_release);
			return;
		}
		FMemory::Memcpy(Job.Counts, CountsBack, sizeof(uint32) * FacadeAllSlots);
		Job.AttachTotal = static_cast<const uint32*>(CountsBack)[FacadeAllSlots];
		Job.CountsReadback->Unlock();
		if (Job.MassReadback)
		{
			const uint32 Bytes = sizeof(FUintVector4) * 4u * uint32(Job.BuildingsU.Num());
			if (const void* MassBack = Job.MassReadback->Lock(Bytes))
			{
				Job.Mass.SetNumUninitialized(Job.BuildingsU.Num() * 4);
				FMemory::Memcpy(Job.Mass.GetData(), MassBack, Bytes);
				Job.MassReadback->Unlock();
			}
		}
	}
	if (Job.Serial != Job.Gpu->Latest.load(std::memory_order_acquire))
	{
		Job.State.store(2, std::memory_order_release);
		return;
	}
	CSCityFacade_RunModules(RHICmdList, Job);
	Job.State.store(1, std::memory_order_release);
}

// A building's massing from its 4 rows.
FFacadeMassing CSCityFacade_Massing(const FUintVector4* Rows)
{
	FFacadeMassing Out;
	Out.GridX = int32(Rows[0].X & 127u);
	Out.GridY = int32((Rows[0].X >> 7) & 127u);
	Out.Shape = ECSCityMassShape((Rows[0].X >> 14) & 7u);
	Out.Stack = ECSCityMassStack((Rows[0].X >> 17) & 7u);
	const int32 Tiers = int32((Rows[0].X >> 20) & 3u);
	Out.Storeys = int32(Rows[0].Y);
	Out.OverhangFaces = Rows[0].Z & 15u;
	Out.OverhangDepth = int32(Rows[0].Z >> 4);
	Out.Style = int32(Rows[1].Z);
	auto In = [](uint32 Rect, int32 I, int32 J) { return I >= int32(Rect & 255u) && I < int32((Rect >> 8) & 255u) && J >= int32((Rect >> 16) & 255u) && J < int32(Rect >> 24); };
	const uint32 Clips[3] = { Rows[2].X, Rows[2].Z, Rows[3].X };
	const uint32 Ranges[3] = { Rows[2].Y, Rows[2].W, Rows[3].Y };
	for (int32 T = 0; T < Tiers; T++)
	{
		FFacadeTier& Tier = Out.Tiers.AddDefaulted_GetRef();
		Tier.First = int32(Ranges[T] & 0xFFFFu);
		Tier.End = int32(Ranges[T] >> 16);
		Tier.Cells.SetNumZeroed(Out.GridX * Out.GridY);
		for (int32 J = 0; J < Out.GridY; J++) for (int32 I = 0; I < Out.GridX; I++) Tier.Cells[J * Out.GridX + I] = In(Clips[T], I, J) && !In(Rows[1].X, I, J) && !In(Rows[1].Y, I, J) ? 1 : 0;
	}
	return Out;
}

// A write's inputs: the kit's numbers and each building with a box, a thread per bay.
void CSCityFacade_Inputs(const FFacadeKitShape& Shape, TConstArrayView<FFacadeBuilding> Buildings, const FVector& Origin, FFacadeJob& Job)
{
	Job.Constants = CSCityFacade_Constants(Shape);
	Job.Origin = Origin;
	Job.Attach = Shape.Attach;
	Job.bAttach = Shape.Attach.IsOn();
	Job.BuildingsF.Reserve(Buildings.Num() * 3);
	Job.BuildingsU.Reserve(Buildings.Num());
	for (const FFacadeBuilding& Building : Buildings)
	{
		const FBlock& Block = Building.Block;
		if (Block.Width <= 0.0 || Block.Depth <= 0.0 || Block.Height <= 0.0) continue;
		const int32 NX = FMath::Clamp(FMath::RoundToInt32(Block.Width / Shape.Bay), 1, 64);
		const int32 NY = FMath::Clamp(FMath::RoundToInt32(Block.Depth / Shape.Bay), 1, 64);
		const int32 S = FMath::Clamp(FMath::RoundToInt32(Block.Height / Shape.Storey), 1, 0xFFFF);
		const FVector Base = Block.Base - Origin;
		const FVector2D Front = Block.Front.GetSafeNormal();
		Job.BuildingsF.Add(FVector4f(float(Base.X), float(Base.Y), float(Base.Z), float(Building.Drop)));
		Job.BuildingsF.Add(FVector4f(float(Front.X), float(Front.Y), float(Building.DropX), float(Building.DropY)));
		Job.BuildingsF.Add(FVector4f(float(Block.Width), float(Block.Depth), float(Building.FrontRoom), float(Building.DoorAt)));
		// An air block: bit 16, and the storey it starts at in the 3 bits over it.
		const uint32 Airborne = Building.bAirborne ? (1u << 16) | (uint32(FMath::Clamp(Building.AirStorey, 0, 7)) << 17) : 0u;
		const uint32 Asked = uint32(Building.Shape) | (uint32(Building.Stack) << 4) | (uint32(Building.Overhang) << 8) | (Building.bLockMassing ? 1u << 12 : 0u) | (uint32(Building.CornerStyle) << 13) | Airborne;
		Job.BuildingsU.Add(FUintVector4(Building.Seed, uint32(NX) | (uint32(NY) << 8) | (uint32(S) << 16), Asked, Job.NumThreads));
		Job.NumThreads += uint32(NX * NY);
	}
}

// Writes on their way, and whether the ticker is looking at them.
TArray<TSharedRef<FGpuWrite>> GGpuWrites;
bool GGpuWritesTicking = false;
std::atomic<bool> GGpuWritesLooking { false };

// Game thread: the components take what landed.
void FFacadeJob::Land()
{
	FFacadeJob& Job = *this;
	if (Job.Serial != Job.Gpu->Latest.load(std::memory_order_acquire)) return;
	AActor* Target = Job.Owner.Get();
	TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>* Held = Job.Components ? Job.Components() : nullptr;
	if (!IsValid(Target) || !Held) return;
	// Each bank lands in its own run; the first lets go of the runs of banks the write no longer has.
	const int32 First = FacadeAllSlots * Job.Bank;
	if (Job.Bank == 0)
	{
		for (int32 Index = FacadeAllSlots * Job.Banks; Index < Held->Num(); Index++) if ((*Held)[Index]) (*Held)[Index]->DestroyComponent();
		if (Held->Num() > FacadeAllSlots * Job.Banks) Held->SetNum(FacadeAllSlots * Job.Banks);
	}
	if (Held->Num() < First + FacadeAllSlots) Held->SetNum(First + FacadeAllSlots);
	for (int32 Slot = 0; Slot < FacadeAllSlots; Slot++)
	{
		TObjectPtr<UCSGpuInstancedMeshComponent>& Component = (*Held)[First + Slot];
		// The box it holds, kept while it holds this write (CSCityFacade_StableBounds): with the same buffers, the write lands as a notice.
		const FBox Kept = IsValid(Component) ? Component->GetInstanceSourceGPU().LocalBounds : FBox(ForceInit);
		LandSlot(*Target, Job.Parent.Get(), Job.Name, Job.bFollowParent, Job.Origin, CSCityFacade_StableBounds(Job.Bounds, Kept), Job.Meshes[Slot].Get(), Job.Counts[Slot], Job.Landed[Slot], Component);
	}
	if (Job.OnMassing && Job.Mass.Num() > 0)
	{
		TArray<FFacadeMassing> Massing;
		for (int32 Row = 0; Row + 4 <= Job.Mass.Num(); Row += 4) Massing.Add(CSCityFacade_Massing(&Job.Mass[Row]));
		Job.OnMassing(Massing);
	}
}

// Game thread: those that have landed or come to nothing, off the list.
void CSCityGpuWrites_Finish()
{
	for (int32 I = 0; I < GGpuWrites.Num();)
	{
		const TSharedRef<FGpuWrite> Write = GGpuWrites[I];
		const int32 State = Write->State.load(std::memory_order_acquire);
		if (State == 0)
		{
			I++;
			continue;
		}
		GGpuWrites.RemoveAt(I);
		Write->Gpu->InFlight--;
		CSMeshWrite::AddWriteInFlight(-1);
		if (State == 1) Write->Land();
	}
}

void CSCityGpuWrites_Look()
{
	if (GGpuWrites.Num() == 0 || GGpuWritesLooking.exchange(true)) return;
	ENQUEUE_RENDER_COMMAND(CSCityGpuWritesLook)([Writes = GGpuWrites](FRHICommandListImmediate& RHICmdList)
	{
		GGpuWritesLooking.store(false);
		for (const TSharedRef<FGpuWrite>& Write : Writes) Write->Look(RHICmdList);
	});
}

// While LandMeshWrites waits: the GPU done with everything queued, a look at the counts, then what landed.
void CSCityGpuWrites_Pump()
{
	if (GGpuWrites.Num() == 0) return;
	ENQUEUE_RENDER_COMMAND(CSCityGpuWritesWait)([](FRHICommandListImmediate& RHICmdList) { RHICmdList.SubmitAndBlockUntilGPUIdle(); });
	CSCityGpuWrites_Look();
	FlushRenderingCommands();
	CSCityGpuWrites_Finish();
}
}

void AddGpuWrite(const TSharedRef<FGpuWrite>& Write)
{
	GGpuWrites.Add(Write);
	Write->Gpu->InFlight++;
	CSMeshWrite::AddWriteInFlight(1);
	CSMeshWrite::AddLandPump(&CSCityGpuWrites_Pump);
	if (GGpuWritesTicking) return;
	GGpuWritesTicking = true;
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([](float)
	{
		CSCityGpuWrites_Finish();
		CSCityGpuWrites_Look();
		GGpuWritesTicking = GGpuWrites.Num() > 0;
		return GGpuWritesTicking;
	}));
}

FFacadeKitShape KitShape(const UCSCityFacadeKit& Kit, bool bAttachments)
{
	FFacadeKitShape Shape;
	Shape.Bay = FMath::Max(double(Kit.BayWidth), 50.0);
	Shape.Storey = FMath::Max(double(Kit.StoreyHeight), 100.0);
	Shape.Ground = Kit.GroundStoreyHeight > 0.0f ? FMath::Max(double(Kit.GroundStoreyHeight), 100.0) : 0.0;
	Shape.WindowChance = FMath::Clamp(double(Kit.WindowChance), 0.0, 1.0);
	Shape.SideWindowChance = Kit.SideWindowChance < 0.0f ? Shape.WindowChance : FMath::Clamp(double(Kit.SideWindowChance), 0.0, 1.0);
	Shape.BackWindowChance = Kit.BackWindowChance < 0.0f ? Shape.WindowChance : FMath::Clamp(double(Kit.BackWindowChance), 0.0, 1.0);
	Shape.GroundWindowChance = FMath::Clamp(double(Kit.GroundWindowChance), 0.0, 1.0);
	Shape.ColumnGroup = FMath::Clamp(Kit.ColumnGroup, 1, 8);
	for (int32 Slot = 0; Slot < FacadeSlots; Slot++)
	{
		const FCSCityFacadeModule& Module = Kit.Module(Slot);
		const FBox Box = Module.Mesh ? Module.Mesh->GetBoundingBox() : FBox(ForceInit);
		if (!Box.IsValid) continue;
		Shape.bHas[Slot] = true;
		// The pipes' pieces are placed by frames of their own: never turned.
		Shape.Turns[Slot] = Slot >= FacadePipeSlot ? 0 : Module.QuarterTurns & 3;
		Shape.Bounds[Slot] = CSCityFacade_Turned(Box, Shape.Turns[Slot]);
	}
	const FCSCityFacadePipes& Pipes = Kit.Pipes;
	Shape.PipeChance = FMath::Clamp(Pipes.Chance, 0.0f, 1.0f);
	Shape.PipeBranchChance = FMath::Clamp(Pipes.BranchChance, 0.0f, 1.0f);
	Shape.PipeFullHeightChance = FMath::Clamp(Pipes.FullHeightChance, 0.0f, 1.0f);
	Shape.PipeFromBaseChance = FMath::Clamp(Pipes.FromBaseChance, 0.0f, 1.0f);
	Shape.PipeDiameter = FMath::Max(double(Pipes.Diameter), 4.0);
	Shape.PipeThinDiameter = FMath::Max(double(Pipes.ThinDiameter), 4.0);
	Shape.PipeCompanions = FMath::Clamp(Pipes.Companions, 0, 2);
	Shape.PipeBranchHeight = FMath::Max(double(Pipes.BranchHeight), 0.0);
	Shape.PipeBranchBays = FMath::Clamp(Pipes.BranchBays, 1, 8);
	Shape.PipeBracketEvery = FMath::Max(double(Pipes.BracketEvery), 50.0);
	Shape.bPlacedByOrigin = Kit.bPlacedByOrigin;
	if (Shape.bHas[int32(EFacadeSlot::Parapet)]) Shape.Parapet = Shape.Bounds[int32(EFacadeSlot::Parapet)].GetSize().Z;
	Shape.OverhangChance = FMath::Clamp(Kit.OverhangChance, 0.0f, 1.0f);
	Shape.OverhangBays = FMath::Clamp(Kit.OverhangBays, 1, 4);
	Shape.ColumnEvery = FMath::Clamp(Kit.ColumnEvery, 1, 16);
	Shape.ColumnInset = FMath::Max(double(Kit.ColumnInset), 0.0);
	Shape.PlinthSink = Shape.bHas[int32(EFacadeSlot::Plinth)] ? FMath::Max(double(Kit.PlinthSink), 0.0) : 0.0;
	Shape.PlatformDepth = FMath::Max(double(Kit.PlatformDepth), 0.0);
	Shape.PlatformMinDrop = FMath::Max(double(Kit.PlatformMinDrop), 0.0);
	Shape.StairEvery = FMath::Clamp(Kit.StairEvery, 1, 32);
	const float Weights[5] = { Kit.BoxWeight, Kit.LWeight, Kit.UWeight, Kit.TWeight, Kit.CourtyardWeight };
	for (int32 K = 0; K < 5; K++) Shape.ShapeWeights[K] = FMath::Max(Weights[K], 0.0f);
	Shape.SetbackChance = FMath::Clamp(Kit.SetbackChance, 0.0f, 1.0f);
	Shape.PodiumChance = FMath::Clamp(Kit.PodiumChance, 0.0f, 1.0f);
	Shape.MinSetbackStoreys = FMath::Max(Kit.MinSetbackStoreys, 2);
	if (bAttachments && Kit.Attachments.Num() > 0) Shape.Attach = AttachKit(Kit, Shape);
	return Shape;
}

uint64 HashKitShape(const UCSCityFacadeKit& Kit, const FFacadeKitShape& Shape)
{
	FXxHash64Builder Hash;
	// The pipes' slots and numbers only for a kit with pipes, so that kits without them hash as before.
	const int32 Hashed = Shape.HasPipes() ? FacadeSlots : FacadePipeSlot;
	for (int32 Slot = 0; Slot < Hashed; Slot++)
	{
		const UStaticMesh* Mesh = Shape.bHas[Slot] ? Kit.Module(Slot).Mesh.Get() : nullptr;
		Hash.Update(&Mesh, sizeof(Mesh));
		Hash.Update(&Shape.Turns[Slot], sizeof(int32));
		if (Shape.bHas[Slot]) Hash.Update(&Shape.Bounds[Slot], sizeof(FBox));
	}
	if (Shape.HasPipes())
	{
		for (const float Value : { Shape.PipeChance, Shape.PipeBranchChance, Shape.PipeFullHeightChance, Shape.PipeFromBaseChance }) Hash.Update(&Value, sizeof(Value));
		for (const double Value : { Shape.PipeDiameter, Shape.PipeThinDiameter, Shape.PipeBranchHeight, Shape.PipeBracketEvery }) Hash.Update(&Value, sizeof(Value));
		for (const int32 Value : { Shape.PipeCompanions, Shape.PipeBranchBays }) Hash.Update(&Value, sizeof(Value));
	}
	// Placing by the origin only for a kit that does, so that the others hash as before.
	if (Shape.bPlacedByOrigin)
	{
		const uint8 Mark = 0x0B;
		Hash.Update(&Mark, sizeof(Mark));
	}
	for (const double Value : { Shape.Bay, Shape.Storey, Shape.Ground, Shape.WindowChance, Shape.GroundWindowChance, Shape.ColumnInset, Shape.PlinthSink, Shape.PlatformDepth, Shape.PlatformMinDrop }) Hash.Update(&Value, sizeof(Value));
	// The sides' and back's own odds only where they differ, so that kits without them hash as before.
	if (Shape.SideWindowChance != Shape.WindowChance || Shape.BackWindowChance != Shape.WindowChance) for (const double Value : { Shape.SideWindowChance, Shape.BackWindowChance }) Hash.Update(&Value, sizeof(Value));
	Hash.Update(&Shape.ColumnGroup, sizeof(Shape.ColumnGroup));
	Hash.Update(Shape.ShapeWeights, sizeof(Shape.ShapeWeights));
	for (const float Value : { Shape.SetbackChance, Shape.PodiumChance, Shape.OverhangChance }) Hash.Update(&Value, sizeof(Value));
	for (const int32 Value : { Shape.MinSetbackStoreys, Shape.OverhangBays, Shape.ColumnEvery, Shape.StairEvery }) Hash.Update(&Value, sizeof(Value));
	// The attachments as the passes read them: any change to a piece's data or a module's regions comes through here.
	const FFacadeAttachKit& Attach = Shape.Attach;
	Hash.Update(Attach.PiecesF.GetData(), Attach.PiecesF.Num() * sizeof(FVector4f));
	Hash.Update(Attach.PiecesU.GetData(), Attach.PiecesU.Num() * sizeof(FUintVector4));
	Hash.Update(Attach.Tris.GetData(), Attach.Tris.Num() * sizeof(FVector4f));
	Hash.Update(Attach.Regions.GetData(), Attach.Regions.Num() * sizeof(FUintVector4));
	Hash.Update(Attach.SlotRegions, sizeof(Attach.SlotRegions));
	Hash.Update(Attach.Meshes.GetData(), Attach.Meshes.Num() * sizeof(UStaticMesh*));
	Hash.Update(&Attach.Density, sizeof(Attach.Density));
	return Hash.Finalize().Hash;
}

FFacadeBuilding LotBuilding(const FLot& Lot)
{
	FFacadeBuilding Building;
	Building.Block = LotBlock(Lot);
	Building.Seed = uint32(Lot.Id ^ (Lot.Id >> 32));
	Building.Drop = Lot.Drop;
	Building.DropX = Lot.DropX;
	Building.DropY = Lot.DropY;
	Building.FrontRoom = Lot.FrontRoom;
	return Building;
}

uint32 FFacadeLayout::Modules() const
{
	uint32 Sum = 0;
	for (const uint32 Count : Counts) Sum += Count;
	return Sum;
}

FFacadeLayout LayoutFacade(const FFacadeKitShape& Kit, const FFacadeBuilding& Building, const TSharedPtr<FFacadeFieldGpu>& Field, int32 StyleBank, int32 StyleKits,
	TConstArrayView<FFacadeBuilding> Others)
{
	FFacadeLayout Out;
	const TSharedRef<FFacadeJob> Job = MakeShared<FFacadeJob>();
	TArray<FFacadeBuilding> All;
	All.Add(Building);
	All.Append(Others.GetData(), Others.Num());
	CSCityFacade_Inputs(Kit, All, FVector::ZeroVector, *Job);
	if (Job->NumThreads == 0) return Out;
	Job->Constants.StyleBank = uint32(FMath::Max(StyleBank, 0));
	Job->Constants.StyleKits = uint32(FMath::Clamp(StyleKits, 0, ACSCityFieldActor::MaxBuildingStyle));
	Job->Field = Field;
	Job->Gpu = MakeShared<FFacadeGpu>();
	Job->Serial = 1;
	Job->Gpu->Latest = 1;
	Job->bReadMass = true;
	Job->bReadRows = true;
	ENQUEUE_RENDER_COMMAND(CSCityFacadeLayout)([Job](FRHICommandListImmediate& RHICmdList)
	{
		CSCityFacade_RunCount(RHICmdList, *Job);
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && Job->State.load() == 0; Round++)
		{
			Job->Look(RHICmdList);
			if (Job->State.load() == 0) FPlatformProcess::Sleep(0.001f);
		}
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Slot = 0; Slot < FacadeSlots; Slot++)
		{
			FRHIGPUBufferReadback* Readback = Job->RowsReadback[Slot];
			if (!Readback) continue;
			for (int32 Round = 0; Round < 1000 && !Readback->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
			const uint32 Rows = Job->Counts[Slot] * CS_GPU_INSTANCED_ROW_FLOAT4S;
			if (const void* Data = Readback->Lock(Rows * sizeof(FVector4f)))
			{
				Job->Rows[Slot].SetNumUninitialized(int32(Rows));
				FMemory::Memcpy(Job->Rows[Slot].GetData(), Data, Rows * sizeof(FVector4f));
				Readback->Unlock();
			}
		}
		// The attachments' candidates, their final states, and the instances written to each attachment mesh.
		auto Read = [](FRHIGPUBufferReadback* Readback, uint32 Bytes, void* Into)
		{
			if (!Readback || Bytes == 0) return;
			for (int32 Round = 0; Round < 1000 && !Readback->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
			if (const void* Data = Readback->Lock(Bytes))
			{
				FMemory::Memcpy(Into, Data, Bytes);
				Readback->Unlock();
			}
		};
		if (Job->AttachReadback[0])
		{
			const uint32 Total = Job->AttachTotal;
			Job->AttachCandF.SetNumZeroed(int32(Total * 3u));
			Job->AttachCandU.SetNumZeroed(int32(Total));
			Job->AttachState.SetNumZeroed(int32(Total));
			Read(Job->AttachReadback[0], Total * 3u * uint32(sizeof(FVector4f)), Job->AttachCandF.GetData());
			Read(Job->AttachReadback[1], Total * uint32(sizeof(FUintVector4)), Job->AttachCandU.GetData());
			Read(Job->AttachReadback[2], Total * uint32(sizeof(uint32)), Job->AttachState.GetData());
		}
		for (int32 Slot = 0; Slot < FacadeAttachSlots; Slot++) Read(Job->AttachWrittenReadback[Slot], sizeof(uint32), &Job->AttachWritten[Slot]);
	});
	FlushRenderingCommands();
	if (Job->Mass.Num() >= 4) Out.Massing = CSCityFacade_Massing(Job->Mass.GetData());
	const FBlock& Block = Building.Block;
	const FVector2D Front = Block.Front.GetSafeNormal();
	const FVector2D AxisX(Front.Y, -Front.X);
	// The kept pieces (state 2; 0 is a run's unused end), in the building's frame.
	auto ToBuilding = [&Block, &Front, &AxisX](const FVector& P) { const FVector2D D(P - Block.Base); return FVector(D.Dot(AxisX), D.Dot(Front), P.Z - Block.Base.Z); };
	for (int32 K = 0; K < Job->AttachState.Num(); K++)
	{
		if (Job->AttachState[K] != 0u) Out.AttachCandidates++;
		if (Job->AttachState[K] != 2u) continue;
		const FVector4f& F0 = Job->AttachCandF[K * 3];
		const FVector4f& F1 = Job->AttachCandF[K * 3 + 1];
		const FVector4f& F2 = Job->AttachCandF[K * 3 + 2];
		const FVector2D Into(F0.W, F1.W);
		FFacadeAttachmentPlaced& Placed = Out.Attachments.AddDefaulted_GetRef();
		const int32 Piece = int32(Job->AttachCandU[K].X);
		Placed.Entry = Job->Attach.Entries.IsValidIndex(Piece) ? Job->Attach.Entries[Piece] : INDEX_NONE;
		Placed.Anchor = ToBuilding(FVector(F2.X, F2.Y, F2.Z));
		Placed.Out = -FVector(Into.Dot(AxisX), Into.Dot(Front), 0.0);
		Placed.Centre = ToBuilding(FVector(F0.X, F0.Y, F0.Z));
		Placed.Half = FVector(F1.X, F1.Y, F1.Z);
		Placed.Clearance = F2.W;
	}
	FMemory::Memcpy(Out.AttachWritten, Job->AttachWritten, sizeof(Out.AttachWritten));
	for (int32 Slot = 0; Slot < FacadeSlots; Slot++)
	{
		Out.Counts[Slot] = Job->Counts[Slot];
		const TArray<FVector4f>& Rows = Job->Rows[Slot];
		const FBox& Bounds = Kit.Bounds[Slot];
		for (int32 Row = 0; Row + CS_GPU_INSTANCED_ROW_FLOAT4S <= Rows.Num(); Row += CS_GPU_INSTANCED_ROW_FLOAT4S)
		{
			const FVector X(Rows[Row]), Y(Rows[Row + 1]), Z(Rows[Row + 2]), O(Rows[Row + 3]);
			FBox Box(ForceInit);
			for (int32 Corner = 0; Corner < 8; Corner++)
			{
				const FVector M((Corner & 1) ? Bounds.Max.X : Bounds.Min.X, (Corner & 2) ? Bounds.Max.Y : Bounds.Min.Y, (Corner & 4) ? Bounds.Max.Z : Bounds.Min.Z);
				const FVector P = X * M.X + Y * M.Y + Z * M.Z + O - Block.Base;
				Box += FVector(FVector2D(P).Dot(AxisX), FVector2D(P).Dot(Front), P.Z);
			}
			Out.Boxes[Slot].Add(Box);
		}
	}
	auto Count = [&Out](EFacadeSlot Slot) { return Out.Counts[int32(Slot)]; };
	Out.Doors = Count(EFacadeSlot::Door);
	Out.GroundCells = Count(EFacadeSlot::GroundWall) + Count(EFacadeSlot::GroundWindow) + Out.Doors;
	Out.FacadeCells = Count(EFacadeSlot::Wall) + Count(EFacadeSlot::Window) + Out.GroundCells;
	Out.Corners = Count(EFacadeSlot::Corner);
	Out.InnerCorners = Count(EFacadeSlot::CornerInner);
	Out.Parapets = Count(EFacadeSlot::Parapet);
	Out.Roofs = Count(EFacadeSlot::Roof);
	Out.RoofCorners = Count(EFacadeSlot::RoofCorner);
	Out.Soffits = Count(EFacadeSlot::Soffit);
	Out.Columns = Count(EFacadeSlot::Column);
	Out.Plinths = Count(EFacadeSlot::Plinth);
	Out.PlinthCorners = Count(EFacadeSlot::PlinthCorner);
	Out.Platforms = Count(EFacadeSlot::Platform);
	Out.Stairs = Count(EFacadeSlot::Stair);
	if (Out.Boxes[int32(EFacadeSlot::Door)].Num() > 0 && Out.Massing.GridX > 0)
	{
		const double Middle = Out.Boxes[int32(EFacadeSlot::Door)][0].GetCenter().X;
		Out.DoorCell = FMath::Clamp(FMath::FloorToInt32((Middle + 0.5 * Block.Width) / (Block.Width / Out.Massing.GridX)), 0, Out.Massing.GridX - 1);
	}
	double Far = TNumericLimits<double>::Lowest();
	for (const FBox& Box : Out.Boxes[int32(EFacadeSlot::Platform)]) Far = FMath::Max(Far, Box.Max.Y);
	if (Out.Platforms > 0)
	{
		const double Rim = Kit.bHas[int32(EFacadeSlot::Plinth)] && Kit.Bounds[int32(EFacadeSlot::Plinth)].IsValid ? Kit.Bounds[int32(EFacadeSlot::Plinth)].GetSize().Y : 0.0;
		Out.PlatformDepth = Far + Rim - 0.5 * Block.Depth;
	}
	return Out;
}

FFacadeMassing MassFacade(const FFacadeKitShape& Kit, const FFacadeBuilding& Building, const TSharedPtr<FFacadeFieldGpu>& Field, int32 StyleBank, int32 StyleKits)
{
	return LayoutFacade(Kit, Building, Field, StyleBank, StyleKits).Massing;
}

TArray<FFacadeMassing> MassFacades(const FFacadeKitShape& Kit, TConstArrayView<FFacadeBuilding> Buildings, const TSharedPtr<FFacadeFieldGpu>& Field, int32 StyleBank, int32 StyleKits)
{
	TArray<FFacadeMassing> Out;
	Out.SetNum(Buildings.Num());
	const TSharedRef<FFacadeJob> Job = MakeShared<FFacadeJob>();
	CSCityFacade_Inputs(Kit, Buildings, FVector::ZeroVector, *Job);
	if (Job->NumThreads == 0) return Out;
	// Only the massing: the count graph draws it and reads it back; nothing is written.
	Job->bAttach = false;
	Job->Constants.StyleBank = uint32(FMath::Max(StyleBank, 0));
	Job->Constants.StyleKits = uint32(FMath::Clamp(StyleKits, 0, ACSCityFieldActor::MaxBuildingStyle));
	Job->Field = Field;
	Job->Gpu = MakeShared<FFacadeGpu>();
	Job->bReadMass = true;
	ENQUEUE_RENDER_COMMAND(CSCityFacadeMass)([Job](FRHICommandListImmediate& RHICmdList)
	{
		CSCityFacade_RunCount(RHICmdList, *Job);
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		FRHIGPUBufferReadback* Readback = Job->MassReadback;
		if (!Readback) return;
		for (int32 Round = 0; Round < 1000 && !Readback->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		const uint32 Bytes = sizeof(FUintVector4) * 4u * uint32(Job->BuildingsU.Num());
		if (const void* Data = Readback->Lock(Bytes))
		{
			Job->Mass.SetNumUninitialized(Job->BuildingsU.Num() * 4);
			FMemory::Memcpy(Job->Mass.GetData(), Data, Bytes);
			Readback->Unlock();
		}
	});
	FlushRenderingCommands();
	// Four rows a building that has a box (as CSCityFacade_Inputs took them).
	int32 Row = 0;
	for (int32 Index = 0; Index < Buildings.Num(); Index++)
	{
		const FBlock& Block = Buildings[Index].Block;
		if (Block.Width <= 0.0 || Block.Depth <= 0.0 || Block.Height <= 0.0) continue;
		if (Row + 4 <= Job->Mass.Num()) Out[Index] = CSCityFacade_Massing(&Job->Mass[Row]);
		Row += 4;
	}
	return Out;
}

bool FacadeWritePending(const TSharedPtr<FFacadeGpu>& Gpu)
{
	return Gpu && Gpu->InFlight > 0;
}

void WriteFacade(AActor& Owner, USceneComponent* Parent, const FString& Name, const FVector& Origin, const UCSCityFacadeKit& Kit, TConstArrayView<FFacadeBuilding> Buildings,
	FFacadeComponents Components, TSharedPtr<FFacadeGpu>& Gpu, bool bFollowParent, TFunction<void(TConstArrayView<FFacadeMassing>)> OnMassing,
	TConstArrayView<const UCSCityFacadeKit*> StyleKits)
{
	TArray<TSharedRef<const FFacadeKitTables>> Banks;
	const int32 NumStyles = FMath::Min(StyleKits.Num(), ACSCityFieldActor::MaxBuildingStyle);
	Banks.Add(KitTablesNow(Kit));
	for (int32 Style = 0; Style < NumStyles; Style++) Banks.Add(StyleKits[Style] ? KitTablesNow(*StyleKits[Style]) : Banks[0]);
	WriteFacade(Owner, Parent, Name, Origin, Banks, Buildings, MoveTemp(Components), Gpu, bFollowParent, MoveTemp(OnMassing));
}

void WriteFacade(AActor& Owner, USceneComponent* Parent, const FString& Name, const FVector& Origin, TConstArrayView<TSharedRef<const FFacadeKitTables>> KitBanks,
	TConstArrayView<FFacadeBuilding> Buildings, FFacadeComponents Components, TSharedPtr<FFacadeGpu>& Gpu, bool bFollowParent,
	TFunction<void(TConstArrayView<FFacadeMassing>)> OnMassing)
{
	if (KitBanks.Num() == 0) return;
	if (!Gpu) Gpu = MakeShared<FFacadeGpu>();
	const int32 Banks = FMath::Min(KitBanks.Num(), 1 + ACSCityFieldActor::MaxBuildingStyle);
	const int32 NumStyles = Banks - 1;
	// A bank of slots a style kit; banks a write no longer has go with their buffers (their components until the first bank lands).
	if (Gpu->Banks.Num() > Banks - 1) Gpu->Banks.SetNum(Banks - 1);
	while (Gpu->Banks.Num() < Banks - 1) Gpu->Banks.Add(MakeShared<FFacadeGpu>());
	const uint32 Serial = Gpu->Latest.fetch_add(1, std::memory_order_acq_rel) + 1u;
	TSharedPtr<FFacadeFieldGpu> FieldGpu;
	if (const ACSCityFieldActor* Field = ACSCityFieldActor::Find(Owner.GetWorld())) FieldGpu = Field->GpuField();
	for (int32 Bank = 0; Bank < Banks; Bank++)
	{
		const FFacadeKitTables& Tables = *KitBanks[Bank];
		const FFacadeKitShape& Shape = Tables.Shape;
		const TSharedRef<FFacadeJob> Job = MakeShared<FFacadeJob>();
		CSCityFacade_Inputs(Shape, Buildings, Origin, *Job);
		Job->Constants.StyleBank = uint32(Bank);
		Job->Constants.StyleKits = uint32(NumStyles);
		Job->Field = FieldGpu;
		Job->Gpu = Gpu;
		Job->SlotGpu = Bank == 0 ? Gpu : Gpu->Banks[Bank - 1];
		Job->Bank = Bank;
		Job->Banks = Banks;
		Job->Serial = Serial;
		Job->bReadMass = bool(OnMassing);
		Job->Owner = &Owner;
		Job->Parent = Parent;
		Job->Name = Name;
		Job->bFollowParent = bFollowParent;
		// The last bank takes them; the others a copy.
		Job->Components = Bank + 1 < Banks ? Components : MoveTemp(Components);
		if (OnMassing) Job->OnMassing = Bank + 1 < Banks ? OnMassing : MoveTemp(OnMassing);
		// The modules' meshes where the kit has them, the attachments' when they go on (FFacadeKitTables::Meshes).
		for (int32 Slot = 0; Slot < FacadeAllSlots; Slot++) Job->Meshes[Slot] = Tables.Meshes[Slot];

		// The boxes they may fill: the parapet over the top and the modules' thickness round them, the platform in front, and under the
		// base as far as the plane of the ground goes over the box and the room in front, and the sink below that. An air block from the
		// storey it starts at to its parapet, its soffits under it.
		const bool bPlatform = Shape.bHas[int32(EFacadeSlot::Platform)];
		for (const FFacadeBuilding& Building : Buildings)
		{
			const FBlock& Block = Building.Block;
			if (Block.Width <= 0.0 || Block.Depth <= 0.0 || Block.Height <= 0.0) continue;
			const FVector Base = Block.Base - Origin;
			const FVector2D Front = Block.Front.GetSafeNormal();
			const int32 Storeys = FMath::Max(FMath::RoundToInt32(Block.Height / Shape.Storey), 1);
			const double Room = bPlatform && !Building.bAirborne ? Building.FrontRoom : 0.0;
			const FVector2D Half = FVector2D(FMath::Abs(Front.Y) * Block.Width + FMath::Abs(Front.X) * Block.Depth, FMath::Abs(Front.X) * Block.Width + FMath::Abs(Front.Y) * Block.Depth) * 0.5 + FVector2D(Room);
			double Low = -(FMath::Abs(Building.Drop) + FMath::Abs(Building.DropX) * Block.Width + FMath::Abs(Building.DropY) * (Block.Depth + Building.FrontRoom) + Shape.PlinthSink);
			double Top = Shape.StoreyBase(Storeys) + Shape.Parapet;
			if (Building.bAirborne)
			{
				const double Lift = Shape.StoreyBase(FMath::Clamp(Building.AirStorey, 0, 7));
				Low = Lift - 100.0;
				Top = Lift + Storeys * Shape.Storey + Shape.Parapet;
			}
			Job->Bounds += FBox(FVector(Base.X - Half.X, Base.Y - Half.Y, Base.Z + Low), FVector(Base.X + Half.X, Base.Y + Half.Y, Base.Z + Top));
		}
		// And whatever stands out of the walls.
		if (Job->Bounds.IsValid) Job->Bounds = Job->Bounds.ExpandBy(200.0 + (Job->bAttach ? double(Shape.Attach.Reach) : 0.0));

		// Braced: the macro is more than one statement.
		if (Job->NumThreads > 0)
		{
			ENQUEUE_RENDER_COMMAND(CSCityFacadeCount)([Job](FRHICommandListImmediate& RHICmdList) { CSCityFacade_RunCount(RHICmdList, *Job); });
		}
		AddGpuWrite(Job);
	}
}

void ReleaseFacade(TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>& Components, TSharedPtr<FFacadeGpu>& Gpu)
{
	for (UCSGpuInstancedMeshComponent* Component : Components) if (Component) Component->DestroyComponent();
	Components.Reset();
	ReleaseFacadeGpu(Gpu);
}

void ReleaseFacadeGpu(TSharedPtr<FFacadeGpu>& Gpu)
{
	if (!Gpu) return;
	Gpu->Latest.fetch_add(1, std::memory_order_acq_rel);
	// The buffers go on the render thread, after any write still to run there.
	ENQUEUE_RENDER_COMMAND(CSCityFacadeRelease)([Released = MoveTemp(Gpu)](FRHICommandListImmediate&) mutable { Released.Reset(); });
	Gpu.Reset();
}
}
