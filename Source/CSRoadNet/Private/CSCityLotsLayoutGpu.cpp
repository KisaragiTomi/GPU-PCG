#include "CSCityLotsLayoutGpu.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityFieldBuildingMaps.h"
#include "CSCityGpuWrite.h"
#include "CSCityLotsGpu.h"
#include "CSRoadGpuGeometry.h"
#include "CSRoadNetworkFile.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

// The passes of CSCityLotsLayout.usf (CSCityLotsLayoutGpu.h), each its own LAYOUT_PASS.
class FCSCityLotsLayoutGridCountCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsLayoutGridCountCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsLayoutGridCountCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LayoutGridSource)
		SHADER_PARAMETER(uint32, LayoutGridMode)
		SHADER_PARAMETER(uint32, LayoutGridNumItems)
		SHADER_PARAMETER(float, LayoutGridGrow)
		SHADER_PARAMETER(float, LayoutInvCell)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LayoutGridCounts)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LAYOUT_PASS"), 0);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsLayoutGridCountCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotsLayout.usf", "LayoutGridCountCS", SF_Compute);

class FCSCityLotsLayoutGridScanCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsLayoutGridScanCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsLayoutGridScanCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutGridCountsIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LayoutGridOffsetsRW)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LAYOUT_PASS"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsLayoutGridScanCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotsLayout.usf", "LayoutGridScanCS", SF_Compute);

class FCSCityLotsLayoutGridFillCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsLayoutGridFillCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsLayoutGridFillCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LayoutGridSource)
		SHADER_PARAMETER(uint32, LayoutGridMode)
		SHADER_PARAMETER(uint32, LayoutGridNumItems)
		SHADER_PARAMETER(float, LayoutGridGrow)
		SHADER_PARAMETER(float, LayoutInvCell)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutGridOffsets)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LayoutGridCursor)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LayoutGridItemsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LayoutStatsRW)
		SHADER_PARAMETER(uint32, LayoutGridCapacity)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LAYOUT_PASS"), 2);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsLayoutGridFillCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotsLayout.usf", "LayoutGridFillCS", SF_Compute);

class FCSCityLotsLayoutSlotsCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsLayoutSlotsCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsLayoutSlotsCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LayoutAnchors)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, LayoutAnchorPoints)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, LayoutBoxes)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LayoutSlotsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LayoutSideFlagsRW)
		SHADER_PARAMETER(uint32, LayoutNumAnchors)
		SHADER_PARAMETER(FVector4f, LayoutSlotSizes)
		SHADER_PARAMETER(FUintVector4, LayoutSlotFlags)
		SHADER_PARAMETER(float, LayoutSideReach)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsBuildingTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsBuildingCells)
		SHADER_PARAMETER(FIntVector4, LotsBuildingBox)
		SHADER_PARAMETER(uint32, LotsBuildingOn)
		SHADER_PARAMETER(FIntPoint, LotsBuildingOriginCell)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LAYOUT_PASS"), 3);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsLayoutSlotsCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotsLayout.usf", "LayoutSlotsCS", SF_Compute);

class FCSCityLotsLayoutCandidateCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsLayoutCandidateCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsLayoutCandidateCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LayoutSlots)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutSideFlags)
		SHADER_PARAMETER(uint32, LayoutRelayout)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LayoutAnchors)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, LayoutAnchorPoints)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LayoutSegments)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutSegmentOffsets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutSegmentItems)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LayoutReserved)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutReservedOffsets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutReservedItems)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutTerrainPlayable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutTerrainWorld)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LayoutCandidatesRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LayoutStatsRW)
		SHADER_PARAMETER(float, LayoutInvCell)
		SHADER_PARAMETER(uint32, LayoutNumAddresses)
		SHADER_PARAMETER(uint32, LayoutGroupsX)
		SHADER_PARAMETER(uint32, LayoutSegmentCapacity)
		SHADER_PARAMETER(uint32, LayoutReservedCapacity)
		SHADER_PARAMETER(FVector4f, LayoutSizes0)
		SHADER_PARAMETER(FVector4f, LayoutSizes1)
		SHADER_PARAMETER(FVector4f, LayoutSizes2)
		SHADER_PARAMETER(FUintVector4, LayoutFlags)
		SHADER_PARAMETER(float, LayoutKeptGrow)
		SHADER_PARAMETER(FUintVector2, LayoutSeed)
		SHADER_PARAMETER(FVector4f, LayoutTerrainPlayableOffsetSize)
		SHADER_PARAMETER(FVector4f, LayoutTerrainWorldOffsetSize)
		SHADER_PARAMETER(FIntVector4, LayoutTerrainDims)
		SHADER_PARAMETER(FVector2f, LayoutTerrainHeightScaleOffset)
		SHADER_PARAMETER(FVector4f, LayoutToUnity)
		SHADER_PARAMETER(FVector4f, LayoutToUnity2)
		SHADER_PARAMETER(FVector4f, LayoutWorldZ)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsBuildingTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsBuildingCells)
		SHADER_PARAMETER(FIntVector4, LotsBuildingBox)
		SHADER_PARAMETER(uint32, LotsBuildingOn)
		SHADER_PARAMETER(FIntPoint, LotsBuildingOriginCell)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LAYOUT_PASS"), 4);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsLayoutCandidateCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotsLayout.usf", "LayoutCandidateCS", SF_Compute);

class FCSCityLotsLayoutResolveCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsLayoutResolveCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsLayoutResolveCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LayoutCandidates)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutCandidateOffsets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutCandidateItems)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LayoutBaseRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LayoutRegistryRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LayoutStatsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LayoutChangedRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LayoutChangedRowsRW)
		SHADER_PARAMETER(uint32, LayoutChangedCapacity)
		SHADER_PARAMETER(float, LayoutInvCell)
		SHADER_PARAMETER(uint32, LayoutNumAddresses)
		SHADER_PARAMETER(uint32, LayoutCandidateCapacity)
		SHADER_PARAMETER(FVector4f, LayoutSizes0)
		SHADER_PARAMETER(FUintVector4, LayoutFlags)
		SHADER_PARAMETER(float, LayoutRivalGrow)
		SHADER_PARAMETER(uint32, LayoutSeedRaw)
		SHADER_PARAMETER(FUintVector2, LayoutVacancy)
		SHADER_PARAMETER(FVector4f, LayoutTileFrame)
		SHADER_PARAMETER(FVector4f, LayoutTileFrame2)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LAYOUT_PASS"), 5);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsLayoutResolveCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotsLayout.usf", "LayoutResolveCS", SF_Compute);

class FCSCityLotsLayoutOrderCountCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsLayoutOrderCountCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsLayoutOrderCountCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LayoutRegistry)
		SHADER_PARAMETER(uint32, LayoutNumRows)
		SHADER_PARAMETER(FIntVector4, LayoutIndexRect)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LayoutTileCounts)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LAYOUT_PASS"), 6);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsLayoutOrderCountCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotsLayout.usf", "LayoutOrderCountCS", SF_Compute);

class FCSCityLotsLayoutOrderScanCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsLayoutOrderScanCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsLayoutOrderScanCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutTileCountsIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint2>, LayoutTileIndexRW)
		SHADER_PARAMETER(uint32, LayoutNumCells)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LAYOUT_PASS"), 7);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsLayoutOrderScanCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotsLayout.usf", "LayoutOrderScanCS", SF_Compute);

class FCSCityLotsLayoutOrderFillCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsLayoutOrderFillCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsLayoutOrderFillCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LayoutRegistry)
		SHADER_PARAMETER(uint32, LayoutNumRows)
		SHADER_PARAMETER(FIntVector4, LayoutIndexRect)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint2>, LayoutTileIndex)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LayoutTileCursor)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LayoutOrderRW)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LAYOUT_PASS"), 8);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsLayoutOrderFillCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotsLayout.usf", "LayoutOrderFillCS", SF_Compute);

namespace CSCity
{
namespace
{
// The layouts (uint4 rows), as the shader's LAYOUT_*_STRIDE.
constexpr uint32 CSCityLotsLayout_AnchorStride = 4;
constexpr uint32 CSCityLotsLayout_SegmentStride = 3;
constexpr uint32 CSCityLotsLayout_ReservedStride = 5;
constexpr uint32 CSCityLotsLayout_SlotStride = 3;
constexpr uint32 CSCityLotsLayout_CandidateStride = 9;
constexpr uint32 CSCityLotsLayout_BaseStride = 8;
constexpr uint32 CSCityLotsLayout_Buckets = 512u * 512u;
constexpr int32 CSCityLotsLayout_MaxPoints = 4096;
// As the shader's LAYOUT_MAX_SLOTS: a side's room at most, so that the slots pass writes every address it has (the hang audit, 2026-11-24).
constexpr int32 CSCityLotsLayout_MaxSlots = 8192;
// The candidate addresses a layout packs at most (an anchor past them packs none).
constexpr uint32 CSCityLotsLayout_MaxAddresses = 1u << 22;
constexpr uint32 CSCityLotsLayout_Stats = uint32(ELotsLayoutStat::Num);

uint32 CSCityLotsLayout_Bits(double Value)
{
	const float Single = float(Value);
	uint32 Out = 0;
	FMemory::Memcpy(&Out, &Single, sizeof(Out));
	return Out;
}

double CSCityLotsLayout_Float(uint32 Bits)
{
	float Single = 0.0f;
	FMemory::Memcpy(&Single, &Bits, sizeof(Single));
	return double(Single);
}

FUintVector4 CSCityLotsLayout_Row(double A, double B, double C, double D)
{
	return FUintVector4(CSCityLotsLayout_Bits(A), CSCityLotsLayout_Bits(B), CSCityLotsLayout_Bits(C), CSCityLotsLayout_Bits(D));
}

// splitmix64 (LayoutLots' Mix).
uint64 CSCityLotsLayout_Mix(uint64 X)
{
	X += 0x9E3779B97F4A7C15ull;
	X = (X ^ (X >> 30)) * 0xBF58476D1CE4E5B9ull;
	X = (X ^ (X >> 27)) * 0x94D049BB133111EBull;
	return X ^ (X >> 31);
}

FUintVector2 CSCityLotsLayout_Words(uint64 X)
{
	return FUintVector2(uint32(X), uint32(X >> 32));
}

// The cells (32 m) a box of Side cm takes at most each way, squared.
int64 CSCityLotsLayout_BoxCells(double Side)
{
	const int64 Axis = FMath::Clamp<int64>(FMath::FloorToInt64(FMath::Max(Side, 0.0) / LotsGridCellCm) + 2, 1, 64);
	return Axis * Axis;
}

template<typename T>
FRDGBufferSRVRef CSCityLotsLayout_Upload(FRDGBuilder& GraphBuilder, const TArray<T>& Rows, const TCHAR* Name)
{
	if (Rows.Num() > 0) return CSHelper::CreateUploadedStructuredBuffer<T>(GraphBuilder, Rows, Name, false, true).SRV;
	const TArray<T> One = { T() };
	return CSHelper::CreateUploadedStructuredBuffer<T>(GraphBuilder, One, Name, false, true).SRV;
}

struct FCSCityLotsLayout_Grid
{
	FRDGBufferSRVRef Offsets = nullptr;
	FRDGBufferSRVRef Items = nullptr;
	uint32 Capacity = 1;
};

// A grid of items (LayoutGridMode) binned by their boxes (grown by Grow): count, offsets, fill.
FCSCityLotsLayout_Grid CSCityLotsLayout_AddGrid(FRDGBuilder& GraphBuilder, FRDGBufferSRVRef Source, uint32 Mode, uint32 NumItems, float Grow, int64 Cells, FRDGBufferUAVRef Stats,
	const TCHAR* CountsName, const TCHAR* OffsetsName, const TCHAR* ItemsName)
{
	const float InvCell = float(1.0 / LotsGridCellCm);
	FCSCityLotsLayout_Grid Out;
	const FRDGBufferRef Counts = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSCityLotsLayout_Buckets), CountsName);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Counts), 0u);
	if (NumItems > 0)
	{
		FCSCityLotsLayoutGridCountCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsLayoutGridCountCS::FParameters>();
		Params->LayoutGridSource = Source;
		Params->LayoutGridMode = Mode;
		Params->LayoutGridNumItems = NumItems;
		Params->LayoutGridGrow = Grow;
		Params->LayoutInvCell = InvCell;
		Params->LayoutGridCounts = GraphBuilder.CreateUAV(Counts);
		TShaderMapRef<FCSCityLotsLayoutGridCountCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsLayout.GridCount (%u: %u)", Mode, NumItems), Shader, Params, FComputeShaderUtils::GetGroupCountWrapped(int32(NumItems), 64));
	}
	const FRDGBufferRef Offsets = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSCityLotsLayout_Buckets + 1u), OffsetsName);
	{
		FCSCityLotsLayoutGridScanCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsLayoutGridScanCS::FParameters>();
		Params->LayoutGridCountsIn = GraphBuilder.CreateSRV(Counts);
		Params->LayoutGridOffsetsRW = GraphBuilder.CreateUAV(Offsets);
		TShaderMapRef<FCSCityLotsLayoutGridScanCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsLayout.GridScan (%u)", Mode), Shader, Params, FIntVector(1, 1, 1));
	}
	Out.Capacity = uint32(FMath::Clamp<int64>(Cells, 1, MAX_int32 / 4));
	const FRDGBufferRef Items = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Out.Capacity), ItemsName);
	if (NumItems > 0)
	{
		// The counts again, as each bucket's cursor.
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Counts), 0u);
		FCSCityLotsLayoutGridFillCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsLayoutGridFillCS::FParameters>();
		Params->LayoutGridSource = Source;
		Params->LayoutGridMode = Mode;
		Params->LayoutGridNumItems = NumItems;
		Params->LayoutGridGrow = Grow;
		Params->LayoutInvCell = InvCell;
		Params->LayoutGridOffsets = GraphBuilder.CreateSRV(Offsets);
		Params->LayoutGridCursor = GraphBuilder.CreateUAV(Counts);
		Params->LayoutGridItemsRW = GraphBuilder.CreateUAV(Items);
		Params->LayoutStatsRW = Stats;
		Params->LayoutGridCapacity = Out.Capacity;
		TShaderMapRef<FCSCityLotsLayoutGridFillCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsLayout.GridFill (%u)", Mode), Shader, Params, FComputeShaderUtils::GetGroupCountWrapped(int32(NumItems), 64));
	}
	else AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Items), 0u);
	Out.Offsets = GraphBuilder.CreateSRV(Offsets);
	Out.Items = GraphBuilder.CreateSRV(Items);
	return Out;
}
}

TSharedRef<FLotsLayoutInputs> PackLotsLayout(const TArray<FRoadLine>& Anchors, const TArray<FRoadLine>& Roads, const TArray<FPolygon>& Reserved,
	const FLotSettings& Settings, double Vacancy, const FLotsLayoutPlace& Place, const FVector2D& Origin, double SlotRoom, double SizeCap)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_PackLotsLayout);
	const TSharedRef<FLotsLayoutInputs> Out = MakeShared<FLotsLayoutInputs>();
	FLotsLayoutInputs& In = *Out;
	In.Origin = Origin;
	const bool bFill = Settings.bFill;
	const double Gap = Settings.Gap;
	const double Deepest = FMath::Max3(Settings.MinDepth, Settings.MaxDepth, bFill ? Settings.FillDepth : 0.0);
	const double MinFill = FMath::Max(200.0, Settings.MinDepth * 0.5);
	auto SetbackOf = [&Settings](const FRoadLine& Line) { return Line.Setback >= 0.0 ? Line.Setback : Settings.Setback; };
	auto GroupOf = [](const FRoadLine& Line) { return Line.Group != 0 ? Line.Group : Line.Id; };
	In.bFill = bFill;
	In.KeptGrow = float(bFill ? Gap * 0.5 : 0.0);
	In.RivalGrow = float(bFill ? Gap : 0.0);
	In.Seed = CSCityLotsLayout_Words(CSCityLotsLayout_Mix(uint64(uint32(Settings.Seed)) + 0x5EEDull));
	In.SeedRaw = uint32(Settings.Seed);
	// LotVacant: a plot's draw (its 53 bits) under Vacancy of 2^53.
	In.bVacancy = Vacancy > 0.0;
	In.Vacancy = CSCityLotsLayout_Words(uint64(FMath::Min(FMath::CeilToDouble(FMath::Max(Vacancy, 0.0) * 9007199254740992.0), 9007199254740992.0)));

	// The roads: each segment with the steps LayoutLots makes it in (a metre or less apart), the last of a road one point more.
	double MaxClearance = 0.0;
	double MaxClaim = 0.0;
	for (const FRoadLine& Road : Roads)
	{
		const double Setback = SetbackOf(Road);
		MaxClearance = FMath::Max(MaxClearance, Road.HalfWidth + Setback * 0.5);
		MaxClaim = FMath::Max(MaxClaim, Road.HalfWidth + Setback);
		const uint64 Group = GroupOf(Road);
		for (int32 I = 0; I + 1 < Road.Points.Num(); I++)
		{
			const FVector2D A(Road.Points[I]);
			const FVector2D B(Road.Points[I + 1]);
			const double Length = FVector2D::Distance(A, B);
			const int32 Steps = FMath::Max(1, FMath::CeilToInt32(Length / 100.0));
			const uint32 Flags = (Road.bZoned ? 1u : 0u) | (I + 2 == Road.Points.Num() ? 2u : 0u);
			const FVector2D RelA = A - Origin;
			const FVector2D RelB = B - Origin;
			In.Segments.Add(CSCityLotsLayout_Row(RelA.X, RelA.Y, RelB.X, RelB.Y));
			In.Segments.Add(CSCityLotsLayout_Row(Road.HalfWidth, Setback, Length / Steps * 0.501, 0.0));
			In.Segments.Add(FUintVector4(uint32(Group), uint32(Group >> 32), uint32(Steps), Flags));
			In.NumSegments++;
			In.SegmentCells += LotsGridCells(FVector2D::Min(RelA, RelB), FVector2D::Max(RelA, RelB));
		}
	}

	// The reserved plots (as LayoutLots keeps them: three corners or more).
	for (const FPolygon& Plot : Reserved)
	{
		FVector2D RelMin;
		FVector2D RelMax;
		if (!PackPolygonRows(Plot, 0.0, Origin, In.Reserved, RelMin, RelMax)) continue;
		In.NumReserved++;
		In.ReservedCells += LotsGridCells(RelMin - FVector2D(In.KeptGrow), RelMax + FVector2D(In.KeptGrow));
	}

	// The anchors and their slots (LayoutLots' split, in double): a candidate address a slot a side. The widest a painted size makes a slot.
	const double Widest = FMath::Max(SizeCap, SlotRoom);
	double MostInner = 0.0;
	if (Settings.Frontage > Settings.Gap)
	{
		for (const FRoadLine& Anchor : Anchors)
		{
			if (Anchor.Points.Num() < 2) continue;
			const double Frontage = Anchor.Frontage > 0.0 ? FMath::Min(Anchor.Frontage, Settings.Frontage) : Settings.Frontage;
			if (Frontage <= Settings.Gap) continue;
			const double SlotMinWidth = FMath::Max(400.0, (Frontage - Settings.Gap) * 0.4);
			const int32 Count = FMath::Min(Anchor.Points.Num(), CSCityLotsLayout_MaxPoints);
			TArray<double> Along = { 0.0 };
			for (int32 I = 1; I < Anchor.Points.Num(); I++) Along.Add(Along.Last() + FVector2D::Distance(FVector2D(Anchor.Points[I - 1]), FVector2D(Anchor.Points[I])));
			const double Length = Along.Last();
			if (!FMath::IsFinite(Length)) continue;
			// LayoutLots' count (its own rounding, of a count kept to the room's most).
			const double MaxSlots = double(CSCityLotsLayout_MaxSlots);
			const double Units = FMath::Min(Length / Frontage, MaxSlots);
			const int32 Slots = !bFill ? FMath::FloorToInt32(Units) : Length < SlotMinWidth + Settings.Gap ? 0 : FMath::Max(1, FMath::RoundToInt32(Units));
			// Room for the slots the building maps' sizes can make (none narrower than SlotRoom): the rows a network keeps, fixed with its base.
			// 8192 a side at most (LAYOUT_MAX_SLOTS: the slots pass writes as many), the slots past them left out.
			const double Wanted = SlotRoom > 0.0 ? FMath::Max(double(Slots), FMath::CeilToDouble(Length / SlotRoom)) : double(Slots);
			const int32 Room = int32(FMath::Min(Wanted, MaxSlots));
			if (Wanted > MaxSlots || Anchor.Points.Num() > Count) In.Cut++;
			if (Room <= 0) continue;
			// The addresses a layout packs at most: an anchor past them packs none.
			if (In.NumAddresses + 2u * uint32(Room) > CSCityLotsLayout_MaxAddresses)
			{
				In.Cut++;
				continue;
			}
			const double Pitch = bFill && Slots > 0 ? Length / Slots : Frontage;
			const uint64 Group = GroupOf(Anchor);
			const uint32 FirstPoint = uint32(In.AnchorPoints.Num());
			FBox2D Box(ForceInit);
			for (int32 I = 0; I < Count; I++)
			{
				const FVector& Point = Anchor.Points[I];
				In.AnchorPoints.Add(FVector4f(float(Point.X - Origin.X), float(Point.Y - Origin.Y), float(Point.Z), float(Along[I])));
				Box += FVector2D(Point) - Origin;
			}
			In.AnchorBoxes.Add(Box);
			MostInner = FMath::Max(MostInner, Anchor.HalfWidth + SetbackOf(Anchor));
			const uint32 Capacity = uint32(Room);
			In.Anchors.Add(FUintVector4(uint32(Anchor.Id), uint32(Anchor.Id >> 32), uint32(Group), uint32(Group >> 32)));
			In.Anchors.Add(CSCityLotsLayout_Row(Anchor.HalfWidth + SetbackOf(Anchor), SetbackOf(Anchor), SlotMinWidth, Frontage));
			In.Anchors.Add(FUintVector4(FirstPoint, uint32(Count), uint32(Anchor.Sides), uint32(Slots)));
			In.Anchors.Add(FUintVector4(CSCityLotsLayout_Bits(Pitch), CSCityLotsLayout_Bits(Length), In.NumAddresses, Capacity));
			In.NumAnchors++;
			In.NumAddresses += 2u * Capacity;
			// A plot's box lies in its strip (its slot, at most one and a half frontages, by the deepest a plot can be, turned any way), grown by a
			// Gap.
			In.CandidateCells += 2 * int64(Capacity) * CSCityLotsLayout_BoxCells(FMath::Max3(Pitch, 1.5 * Frontage, Widest) - Settings.Gap + Deepest + 2.0 * In.RivalGrow);
		}
	}
	In.SizeLeast = float(SlotRoom);
	In.SizeCap = float(Widest);

	In.Sizes0 = FVector4f(float(Gap), float(MinFill), float(Deepest), float(Settings.FillDepth));
	In.Sizes1 = FVector4f(float(Settings.MinDepth), float(Settings.MaxDepth), float(Settings.MinHeight), float(Settings.MaxHeight));
	In.Sizes2 = FVector4f(float(Settings.MinSize), float(MaxClearance), float(MaxClaim), float(Settings.Frontage - Settings.Gap));
	// What a side's plots read lies within: its plots (their slot, the widest a size makes it, by the deepest a plot can be), the roads they look
	// at (as far again and a road's claim), where a claim's facing is read (a claim and 2 m past it), a cell more.
	In.SideReach = float(MostInner + 2.0 * Deepest + 2.0 * MaxClaim + Gap + 0.5 * FMath::Max(Widest, 1.5 * Settings.Frontage) + 200.0 + 400.0);

	// Place: the terrain's space from a point relative to Origin, and back to the world's z (the network's GroundAt, CSRoadNetworkActor.cpp).
	In.bPlinth = Place.bPlinth;
	if (Place.Terrain && Place.Terrain->IsValid())
	{
		const CSRoad::FSavedTerrain& Terrain = *Place.Terrain;
		In.Terrain = Place.Terrain;
		In.KeepTerrain = Place.KeepTerrain;
		In.PlayableOffsetSize = FVector4f(Terrain.Playable.Offset.x, Terrain.Playable.Offset.y, Terrain.Playable.Size.x, Terrain.Playable.Size.y);
		In.WorldOffsetSize = FVector4f(Terrain.World.Offset.x, Terrain.World.Offset.y, Terrain.World.Size.x, Terrain.World.Size.y);
		In.TerrainDims = FIntVector4(Terrain.Playable.Width, Terrain.Playable.Height, Terrain.World.Width, Terrain.World.Height);
		In.HeightScaleOffset = FVector2f(Terrain.HeightScaleOffset.x, Terrain.HeightScaleOffset.y);
		const FTransform& T = Place.NetworkToWorld;
		const FVector L0 = T.InverseTransformPosition(FVector(Origin, 0.0));
		const FVector Lx = T.InverseTransformVector(FVector(1.0, 0.0, 0.0));
		const FVector Ly = T.InverseTransformVector(FVector(0.0, 1.0, 0.0));
		// Unity x = local x / 100, Unity z = -local y / 100.
		In.ToUnity = FVector4f(float(L0.X / 100.0), float(Lx.X / 100.0), float(Ly.X / 100.0), float(-L0.Y / 100.0));
		In.ToUnity2 = FVector4f(float(-Lx.Y / 100.0), float(-Ly.Y / 100.0), 0.0f, 0.0f);
		// The world z over (local x, local y, a height of H metres): the transform's z row.
		const double Tz = T.TransformPosition(FVector::ZeroVector).Z;
		const double Mx = T.TransformVector(FVector(1.0, 0.0, 0.0)).Z;
		const double My = T.TransformVector(FVector(0.0, 1.0, 0.0)).Z;
		const double Mz = T.TransformVector(FVector(0.0, 0.0, 1.0)).Z;
		In.WorldZ = FVector4f(float(Tz + Mx * L0.X + My * L0.Y), float(Mx * Lx.X + My * Lx.Y), float(Mx * Ly.X + My * Ly.Y), float(Mz * 100.0));
	}
	return Out;
}

FLotsLayoutBuffers AddLotsLayoutPasses(FRDGBuilder& GraphBuilder, const FLotsLayoutInputs& In, FRDGBufferRef Base, const FBuildingMapsGpu* Maps, FLotsLayoutResident* Resident,
	const FLotsRelayoutPass* Relayout)
{
	FLotsLayoutBuffers Out;
	const bool bRelayout = Relayout && Resident && Resident->Slots.IsValid();
	const uint32 Addresses = FMath::Max(In.NumAddresses, 1u);
	const float InvCell = float(1.0 / LotsGridCellCm);
	FRDGBufferDesc StatsDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSCityLotsLayout_Stats);
	StatsDesc.Usage |= EBufferUsageFlags::SourceCopy;
	Out.Stats = GraphBuilder.CreateBuffer(StatsDesc, TEXT("CSCityLotsLayout.Stats"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Out.Stats), 0u);
	if (Base) Out.Base = Base;
	else
	{
		FRDGBufferDesc BaseDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Addresses * CSCityLotsLayout_BaseStride);
		BaseDesc.Usage |= EBufferUsageFlags::SourceCopy;
		Out.Base = GraphBuilder.CreateBuffer(BaseDesc, TEXT("CSCityLotsLayout.Base"));
	}
	// What changed, laying out again (room for ChangedCapacity rows).
	const uint32 ChangedCapacity = bRelayout ? FMath::Max(Relayout->ChangedCapacity, 1u) : 1u;
	FRDGBufferDesc ChangedDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), ChangedCapacity);
	ChangedDesc.Usage |= EBufferUsageFlags::SourceCopy;
	Out.Changed = GraphBuilder.CreateBuffer(ChangedDesc, TEXT("CSCityLotsLayout.Changed"));
	Out.ChangedRows = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), ChangedCapacity), TEXT("CSCityLotsLayout.ChangedRows"));
	auto Registered = [&GraphBuilder](const TRefCountPtr<FRDGPooledBuffer>& Pooled, const TCHAR* Name) { return GraphBuilder.RegisterExternalBuffer(Pooled, Name); };
	if (bRelayout) Out.Registry = Registered(Resident->Registry, TEXT("CSCityLotsLayout.Registry"));
	else
	{
		FRDGBufferDesc RegistryDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Addresses);
		RegistryDesc.Usage |= EBufferUsageFlags::SourceCopy;
		Out.Registry = GraphBuilder.CreateBuffer(RegistryDesc, TEXT("CSCityLotsLayout.Registry"));
	}
	if (In.NumAddresses == 0)
	{
		if (!bRelayout)
		{
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Out.Base), 0u);
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Out.Registry), 0u);
		}
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Out.Changed), 0u);
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Out.ChangedRows), 0u);
		return Out;
	}
	const FRDGBufferUAVRef Stats = GraphBuilder.CreateUAV(Out.Stats);

	// The inputs and their grids: uploaded and binned (and kept), or as they were kept.
	FRDGBufferRef Anchors = nullptr;
	FRDGBufferRef AnchorPoints = nullptr;
	FRDGBufferRef Segments = nullptr;
	FRDGBufferRef Reserved = nullptr;
	FRDGBufferSRVRef SegmentOffsets = nullptr;
	FRDGBufferSRVRef SegmentItems = nullptr;
	FRDGBufferSRVRef ReservedOffsets = nullptr;
	FRDGBufferSRVRef ReservedItems = nullptr;
	uint32 SegmentCapacity = 1;
	uint32 ReservedCapacity = 1;
	FRDGBufferRef Slots = nullptr;
	FRDGBufferRef SideFlags = nullptr;
	FRDGBufferRef Candidates = nullptr;
	if (bRelayout)
	{
		Anchors = Registered(Resident->Anchors, TEXT("CSCityLotsLayout.Anchors"));
		AnchorPoints = Registered(Resident->AnchorPoints, TEXT("CSCityLotsLayout.AnchorPoints"));
		Segments = Registered(Resident->Segments, TEXT("CSCityLotsLayout.Segments"));
		Reserved = Registered(Resident->Reserved, TEXT("CSCityLotsLayout.Reserved"));
		SegmentOffsets = GraphBuilder.CreateSRV(Registered(Resident->SegmentOffsets, TEXT("CSCityLotsLayout.SegmentOffsets")));
		SegmentItems = GraphBuilder.CreateSRV(Registered(Resident->SegmentItems, TEXT("CSCityLotsLayout.SegmentItems")));
		ReservedOffsets = GraphBuilder.CreateSRV(Registered(Resident->ReservedOffsets, TEXT("CSCityLotsLayout.ReservedOffsets")));
		ReservedItems = GraphBuilder.CreateSRV(Registered(Resident->ReservedItems, TEXT("CSCityLotsLayout.ReservedItems")));
		SegmentCapacity = Resident->SegmentCapacity;
		ReservedCapacity = Resident->ReservedCapacity;
		Slots = Registered(Resident->Slots, TEXT("CSCityLotsLayout.Slots"));
		SideFlags = Registered(Resident->SideFlags, TEXT("CSCityLotsLayout.SideFlags"));
		Candidates = Registered(Resident->Candidates, TEXT("CSCityLotsLayout.Candidates"));
	}
	else
	{
		auto Upload = [&GraphBuilder](const auto& Rows, const TCHAR* Name)
		{
			using FRow = typename TDecay<decltype(Rows)>::Type::ElementType;
			const FRDGBufferRef Buffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FRow), uint32(FMath::Max(Rows.Num(), 1))), Name);
			if (Rows.Num() > 0) GraphBuilder.QueueBufferUpload(Buffer, Rows.GetData(), Rows.Num() * sizeof(FRow));
			else AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Buffer), 0u);
			return Buffer;
		};
		Anchors = Upload(In.Anchors, TEXT("CSCityLotsLayout.Anchors"));
		AnchorPoints = Upload(In.AnchorPoints, TEXT("CSCityLotsLayout.AnchorPoints"));
		Segments = Upload(In.Segments, TEXT("CSCityLotsLayout.Segments"));
		Reserved = Upload(In.Reserved, TEXT("CSCityLotsLayout.Reserved"));
		const FCSCityLotsLayout_Grid SegmentGrid = CSCityLotsLayout_AddGrid(GraphBuilder, GraphBuilder.CreateSRV(Segments), 0u, In.NumSegments, 0.0f, In.SegmentCells, Stats,
			TEXT("CSCityLotsLayout.SegmentCounts"), TEXT("CSCityLotsLayout.SegmentOffsets"), TEXT("CSCityLotsLayout.SegmentItems"));
		const FCSCityLotsLayout_Grid ReservedGrid = CSCityLotsLayout_AddGrid(GraphBuilder, GraphBuilder.CreateSRV(Reserved), 1u, In.NumReserved, In.KeptGrow, In.ReservedCells, Stats,
			TEXT("CSCityLotsLayout.ReservedCounts"), TEXT("CSCityLotsLayout.ReservedOffsets"), TEXT("CSCityLotsLayout.ReservedItems"));
		SegmentOffsets = SegmentGrid.Offsets;
		SegmentItems = SegmentGrid.Items;
		ReservedOffsets = ReservedGrid.Offsets;
		ReservedItems = ReservedGrid.Items;
		SegmentCapacity = SegmentGrid.Capacity;
		ReservedCapacity = ReservedGrid.Capacity;
		Slots = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Addresses * CSCityLotsLayout_SlotStride), TEXT("CSCityLotsLayout.Slots"));
		// Every address unused until the slots pass writes it (it writes each side's room, PackLotsLayout keeping the room to what it writes).
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Slots), 0u);
		SideFlags = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), FMath::Max(In.NumAnchors * 2u, 1u)), TEXT("CSCityLotsLayout.SideFlags"));
		Candidates = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Addresses * CSCityLotsLayout_CandidateStride), TEXT("CSCityLotsLayout.Candidates"));
		if (Resident)
		{
			GraphBuilder.QueueBufferExtraction(Anchors, &Resident->Anchors);
			GraphBuilder.QueueBufferExtraction(AnchorPoints, &Resident->AnchorPoints);
			GraphBuilder.QueueBufferExtraction(Segments, &Resident->Segments);
			GraphBuilder.QueueBufferExtraction(Reserved, &Resident->Reserved);
			GraphBuilder.QueueBufferExtraction(SegmentOffsets->GetParent(), &Resident->SegmentOffsets);
			GraphBuilder.QueueBufferExtraction(SegmentItems->GetParent(), &Resident->SegmentItems);
			GraphBuilder.QueueBufferExtraction(ReservedOffsets->GetParent(), &Resident->ReservedOffsets);
			GraphBuilder.QueueBufferExtraction(ReservedItems->GetParent(), &Resident->ReservedItems);
			Resident->SegmentCapacity = SegmentCapacity;
			Resident->ReservedCapacity = ReservedCapacity;
		}
	}
	const FBuildingMapsBinding MapsBound = BindBuildingMaps(GraphBuilder, Maps);
	const FIntPoint OriginCell(FMath::RoundToInt32(In.Origin.X / 400.0), FMath::RoundToInt32(In.Origin.Y / 400.0));

	// The slots (laying out again, only the sides a box reaches).
	{
		TArray<FVector4f> Boxes;
		if (bRelayout) Boxes = Relayout->Boxes;
		FCSCityLotsLayoutSlotsCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsLayoutSlotsCS::FParameters>();
		Params->LayoutAnchors = GraphBuilder.CreateSRV(Anchors);
		Params->LayoutAnchorPoints = GraphBuilder.CreateSRV(AnchorPoints);
		Params->LayoutBoxes = CSCityLotsLayout_Upload(GraphBuilder, Boxes, TEXT("CSCityLotsLayout.Boxes"));
		Params->LayoutSlotsRW = GraphBuilder.CreateUAV(Slots);
		Params->LayoutSideFlagsRW = GraphBuilder.CreateUAV(SideFlags);
		Params->LayoutNumAnchors = In.NumAnchors;
		Params->LayoutSlotSizes = FVector4f(In.Sizes0.X, In.Sizes1.X, In.SizeLeast, In.SizeCap);
		Params->LayoutSlotFlags = FUintVector4(In.bFill ? 1u : 0u, bRelayout ? 1u : 0u, uint32(FMath::Min(Boxes.Num(), 64)), 0u);
		Params->LayoutSideReach = In.SideReach;
		Params->LotsBuildingTable = MapsBound.Table;
		Params->LotsBuildingCells = MapsBound.Cells;
		Params->LotsBuildingBox = MapsBound.Box;
		Params->LotsBuildingOn = MapsBound.On;
		Params->LotsBuildingOriginCell = OriginCell;
		TShaderMapRef<FCSCityLotsLayoutSlotsCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsLayout.Slots (%u anchors%s)", In.NumAnchors, bRelayout ? TEXT(", again") : TEXT("")), Shader, Params,
			FComputeShaderUtils::GetGroupCountWrapped(int32(In.NumAnchors * 2u), 64));
	}

	// The candidates, a thread group each (laying out again, those of the sides touched).
	{
		FCSCityLotsLayoutCandidateCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsLayoutCandidateCS::FParameters>();
		Params->LayoutSlots = GraphBuilder.CreateSRV(Slots);
		Params->LayoutSideFlags = GraphBuilder.CreateSRV(SideFlags);
		Params->LayoutRelayout = bRelayout ? 1u : 0u;
		Params->LayoutAnchors = GraphBuilder.CreateSRV(Anchors);
		Params->LayoutAnchorPoints = GraphBuilder.CreateSRV(AnchorPoints);
		Params->LayoutSegments = GraphBuilder.CreateSRV(Segments);
		Params->LayoutSegmentOffsets = SegmentOffsets;
		Params->LayoutSegmentItems = SegmentItems;
		Params->LayoutReserved = GraphBuilder.CreateSRV(Reserved);
		Params->LayoutReservedOffsets = ReservedOffsets;
		Params->LayoutReservedItems = ReservedItems;
		Params->LayoutTerrainPlayable = CSRoad::GpuTerrainMap(GraphBuilder, In.Terrain, 0);
		Params->LayoutTerrainWorld = CSRoad::GpuTerrainMap(GraphBuilder, In.Terrain, 1);
		Params->LayoutCandidatesRW = GraphBuilder.CreateUAV(Candidates);
		Params->LayoutStatsRW = Stats;
		Params->LayoutInvCell = InvCell;
		Params->LayoutNumAddresses = In.NumAddresses;
		const uint32 GroupsX = FMath::Min(In.NumAddresses, 65535u);
		Params->LayoutGroupsX = GroupsX;
		Params->LayoutSegmentCapacity = SegmentCapacity;
		Params->LayoutReservedCapacity = ReservedCapacity;
		Params->LayoutSizes0 = In.Sizes0;
		Params->LayoutSizes1 = In.Sizes1;
		Params->LayoutSizes2 = In.Sizes2;
		Params->LayoutFlags = FUintVector4(In.bFill ? 1u : 0u, In.bPlinth ? 1u : 0u, In.Terrain ? 1u : 0u, 0u);
		Params->LayoutKeptGrow = In.KeptGrow;
		Params->LayoutSeed = In.Seed;
		Params->LayoutTerrainPlayableOffsetSize = In.PlayableOffsetSize;
		Params->LayoutTerrainWorldOffsetSize = In.WorldOffsetSize;
		Params->LayoutTerrainDims = In.TerrainDims;
		Params->LayoutTerrainHeightScaleOffset = In.HeightScaleOffset;
		Params->LayoutToUnity = In.ToUnity;
		Params->LayoutToUnity2 = In.ToUnity2;
		Params->LayoutWorldZ = In.WorldZ;
		Params->LotsBuildingTable = MapsBound.Table;
		Params->LotsBuildingCells = MapsBound.Cells;
		Params->LotsBuildingBox = MapsBound.Box;
		Params->LotsBuildingOn = MapsBound.On;
		Params->LotsBuildingOriginCell = OriginCell;
		TShaderMapRef<FCSCityLotsLayoutCandidateCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsLayout.Candidates (%u)", In.NumAddresses), Shader, Params,
			FIntVector(int32(GroupsX), int32(FMath::DivideAndRoundUp(In.NumAddresses, GroupsX)), 1));
	}

	// The give-way, a thread a candidate, the candidates binned by the box they keep rivals in (all of them: one that changed bears on those
	// round it).
	const FRDGBufferSRVRef CandidatesIn = GraphBuilder.CreateSRV(Candidates);
	const FCSCityLotsLayout_Grid CandidateGrid = CSCityLotsLayout_AddGrid(GraphBuilder, CandidatesIn, 2u, In.NumAddresses, In.RivalGrow, In.CandidateCells, Stats,
		TEXT("CSCityLotsLayout.CandidateCounts"), TEXT("CSCityLotsLayout.CandidateOffsets"), TEXT("CSCityLotsLayout.CandidateItems"));
	{
		FCSCityLotsLayoutResolveCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsLayoutResolveCS::FParameters>();
		Params->LayoutCandidates = CandidatesIn;
		Params->LayoutCandidateOffsets = CandidateGrid.Offsets;
		Params->LayoutCandidateItems = CandidateGrid.Items;
		Params->LayoutBaseRW = GraphBuilder.CreateUAV(Out.Base);
		Params->LayoutRegistryRW = GraphBuilder.CreateUAV(Out.Registry);
		Params->LayoutStatsRW = Stats;
		Params->LayoutChangedRW = GraphBuilder.CreateUAV(Out.Changed);
		Params->LayoutChangedRowsRW = GraphBuilder.CreateUAV(Out.ChangedRows);
		Params->LayoutChangedCapacity = ChangedCapacity;
		Params->LayoutInvCell = InvCell;
		Params->LayoutNumAddresses = In.NumAddresses;
		Params->LayoutCandidateCapacity = CandidateGrid.Capacity;
		Params->LayoutSizes0 = In.Sizes0;
		Params->LayoutFlags = FUintVector4(In.bFill ? 1u : 0u, In.bVacancy ? 1u : 0u, bRelayout ? 1u : 0u, 0u);
		Params->LayoutRivalGrow = In.RivalGrow;
		Params->LayoutSeedRaw = In.SeedRaw;
		Params->LayoutVacancy = In.Vacancy;
		Params->LayoutTileFrame = In.TileFrame;
		Params->LayoutTileFrame2 = In.TileFrame2;
		TShaderMapRef<FCSCityLotsLayoutResolveCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsLayout.Resolve (%u%s)", In.NumAddresses, bRelayout ? TEXT(", again") : TEXT("")), Shader, Params,
			FComputeShaderUtils::GetGroupCountWrapped(int32(In.NumAddresses), 64));
	}
	// Kept once the passes above have written them (RDG extracts only what a pass already produced).
	if (Resident && !bRelayout)
	{
		GraphBuilder.QueueBufferExtraction(Slots, &Resident->Slots);
		GraphBuilder.QueueBufferExtraction(SideFlags, &Resident->SideFlags);
		GraphBuilder.QueueBufferExtraction(Candidates, &Resident->Candidates);
		GraphBuilder.QueueBufferExtraction(Out.Registry, &Resident->Registry);
	}
	return Out;
}

FIntVector4 LotsIndexRectOf(const FIntVector4& Rect)
{
	return FIntVector4(Rect.X, Rect.Y, FMath::Clamp(Rect.Z, 1, LotsMaxIndexSide), FMath::Clamp(Rect.W, 1, LotsMaxIndexSide));
}

FLotsOrderBuffers AddLotsOrderPasses(FRDGBuilder& GraphBuilder, FRDGBufferRef Registry, uint32 Rows, const FIntVector4& Rect)
{
	FLotsOrderBuffers Out;
	const FIntVector4 Index = LotsIndexRectOf(Rect);
	const uint32 Cells = uint32(Index.Z) * uint32(Index.W);
	const FRDGBufferRef Counts = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Cells), TEXT("CSCityLotsLayout.TileCounts"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Counts), 0u);
	const FRDGBufferSRVRef RegistryIn = GraphBuilder.CreateSRV(Registry);
	if (Rows > 0)
	{
		FCSCityLotsLayoutOrderCountCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsLayoutOrderCountCS::FParameters>();
		Params->LayoutRegistry = RegistryIn;
		Params->LayoutNumRows = Rows;
		Params->LayoutIndexRect = Index;
		Params->LayoutTileCounts = GraphBuilder.CreateUAV(Counts);
		TShaderMapRef<FCSCityLotsLayoutOrderCountCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsLayout.OrderCount (%u rows)", Rows), Shader, Params, FComputeShaderUtils::GetGroupCountWrapped(int32(Rows), 64));
	}
	Out.TileIndex = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector2), Cells), TEXT("CSCityLots.TileIndex"));
	{
		FCSCityLotsLayoutOrderScanCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsLayoutOrderScanCS::FParameters>();
		Params->LayoutTileCountsIn = GraphBuilder.CreateSRV(Counts);
		Params->LayoutTileIndexRW = GraphBuilder.CreateUAV(Out.TileIndex);
		Params->LayoutNumCells = Cells;
		TShaderMapRef<FCSCityLotsLayoutOrderScanCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsLayout.OrderScan (%u tiles)", Cells), Shader, Params, FIntVector(1, 1, 1));
	}
	Out.Order = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), FMath::Max(Rows, 1u)), TEXT("CSCityLots.Order"));
	if (Rows > 0)
	{
		// The counts again, as each tile's cursor.
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Counts), 0u);
		FCSCityLotsLayoutOrderFillCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsLayoutOrderFillCS::FParameters>();
		Params->LayoutRegistry = RegistryIn;
		Params->LayoutNumRows = Rows;
		Params->LayoutIndexRect = Index;
		Params->LayoutTileIndex = GraphBuilder.CreateSRV(Out.TileIndex);
		Params->LayoutTileCursor = GraphBuilder.CreateUAV(Counts);
		Params->LayoutOrderRW = GraphBuilder.CreateUAV(Out.Order);
		TShaderMapRef<FCSCityLotsLayoutOrderFillCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsLayout.OrderFill (%u rows)", Rows), Shader, Params, FComputeShaderUtils::GetGroupCountWrapped(int32(Rows), 64));
	}
	else AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Out.Order), 0u);
	return Out;
}

bool LotFromBaseRow(const uint32* Words, const FVector2D& Origin, FLot& Out)
{
	if ((Words[19] & 1u) == 0u) return false;
	auto F = [Words](int32 Word) { return CSCityLotsLayout_Float(Words[Word]); };
	const int32 Corners = FMath::Min<int32>(int32(Words[18]), 4);
	Out = FLot();
	Out.Id = uint64(Words[16]) | (uint64(Words[17]) << 32);
	for (int32 I = 0; I < Corners; I++) Out.Corners.Add(FVector2D(F(20 + I * 2), F(21 + I * 2)) + Origin);
	Out.Front = FVector2D(F(2), F(3));
	Out.Base = F(8);
	Out.Height = F(9);
	Out.FrontHeightStart = F(10);
	Out.FrontHeightEnd = F(11);
	Out.FrontRoom = F(12);
	Out.Drop = F(13);
	Out.DropX = F(14);
	Out.DropY = F(15);
	Out.Centre = FVector2D(F(28), F(29)) + Origin;
	Out.Width = F(30);
	Out.Depth = F(31);
	return true;
}

namespace
{
// A layout run of its own on its way (StartLotsLayoutRun): run on the render thread when started, looked at with the city's GPU writes,
// landed on the game thread.
class FCSCityLotsLayout_Run : public FGpuWrite
{
public:
	TSharedPtr<FLotsLayoutInputs> Inputs;
	TFunction<void(TArray<FLot>&&, const FLotsLayoutStats&)> Landed;
	TArray<FLot> Result;
	FLotsLayoutStats Stats;
	FRHIGPUBufferReadback* BaseReadback = nullptr;
	FRHIGPUBufferReadback* StatsReadback = nullptr;
	uint32 BaseBytes = 0;

	virtual ~FCSCityLotsLayout_Run() override
	{
		if (!BaseReadback && !StatsReadback) return;
		ENQUEUE_RENDER_COMMAND(CSCityLotsLayoutReadback)([BaseReadback = BaseReadback, StatsReadback = StatsReadback](FRHICommandListImmediate&)
		{
			delete BaseReadback;
			delete StatsReadback;
		});
	}

	void Run(FRHICommandListImmediate& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsLayoutRun);
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityLotsLayout.Run"));
		const FLotsLayoutBuffers Buffers = AddLotsLayoutPasses(GraphBuilder, *Inputs);
		BaseBytes = FMath::Max(Inputs->NumAddresses, 1u) * CSCityLotsLayout_BaseStride * sizeof(FUintVector4);
		BaseReadback = new FRHIGPUBufferReadback(TEXT("CSCityLotsLayout.BaseReadback"));
		AddEnqueueCopyPass(GraphBuilder, BaseReadback, Buffers.Base, BaseBytes);
		StatsReadback = new FRHIGPUBufferReadback(TEXT("CSCityLotsLayout.StatsReadback"));
		AddEnqueueCopyPass(GraphBuilder, StatsReadback, Buffers.Stats, CSCityLotsLayout_Stats * sizeof(uint32));
		GraphBuilder.Execute();
	}

	virtual void Look(FRHICommandListImmediate& RHICmdList) override
	{
		if (State.load(std::memory_order_relaxed) != 0) return;
		if (!BaseReadback || !StatsReadback)
		{
			State.store(1, std::memory_order_release);
			return;
		}
		if (!BaseReadback->IsReady() || !StatsReadback->IsReady()) return;
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsLayoutLook);
		if (const uint32* Words = static_cast<const uint32*>(BaseReadback->Lock(BaseBytes)))
		{
			for (uint32 C = 0; C < Inputs->NumAddresses; C++)
			{
				FLot Lot;
				if (LotFromBaseRow(Words + C * CSCityLotsLayout_BaseStride * 4u, Inputs->Origin, Lot)) Result.Add(MoveTemp(Lot));
			}
			BaseReadback->Unlock();
		}
		if (const uint32* Counts = static_cast<const uint32*>(StatsReadback->Lock(CSCityLotsLayout_Stats * sizeof(uint32))))
		{
			for (uint32 I = 0; I < CSCityLotsLayout_Stats; I++) Stats.Counts[I] = Counts[I];
			StatsReadback->Unlock();
		}
		Stats.Counts[uint8(ELotsLayoutStat::Cut)] += Inputs->Cut;
		Result.Sort([](const FLot& A, const FLot& B) { return A.Id < B.Id; });
		State.store(1, std::memory_order_release);
	}

	virtual void Land() override
	{
		if (Landed) Landed(MoveTemp(Result), Stats);
	}
};
}

void StartLotsLayoutRun(const TArray<FRoadLine>& Anchors, const TArray<FRoadLine>& Roads, const TArray<FPolygon>& Reserved, const FLotSettings& Settings,
	double Vacancy, const FLotsLayoutPlace& Place, TFunction<void(TArray<FLot>&&, const FLotsLayoutStats&)> Landed)
{
	FVector2D Origin = FVector2D::ZeroVector;
	for (const FRoadLine& Anchor : Anchors)
	{
		if (Anchor.Points.Num() == 0) continue;
		Origin = FVector2D(FMath::RoundToDouble(Anchor.Points[0].X / 6400.0) * 6400.0, FMath::RoundToDouble(Anchor.Points[0].Y / 6400.0) * 6400.0);
		break;
	}
	const TSharedRef<FCSCityLotsLayout_Run> Job = MakeShared<FCSCityLotsLayout_Run>();
	Job->Gpu = MakeShared<FFacadeGpu>();
	Job->Landed = MoveTemp(Landed);
	Job->Inputs = PackLotsLayout(Anchors, Roads, Reserved, Settings, Vacancy, Place, Origin);
	ENQUEUE_RENDER_COMMAND(CSCityLotsLayoutRun)([Job](FRHICommandListImmediate& RHICmdList) { Job->Run(RHICmdList); });
	AddGpuWrite(Job);
}
}
