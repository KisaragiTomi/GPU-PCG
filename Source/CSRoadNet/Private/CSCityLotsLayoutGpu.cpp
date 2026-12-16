#include "CSCityLotsLayoutGpu.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityFieldBuildingMaps.h"
#include "CSCityGpuWrite.h"
#include "CSCityLotsGpu.h"
#include "CSCityLotsInterior.h"
#include "CSRoadGpuGeometry.h"
#include "CSRoadMapGpu.h"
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

	// CityEditGpu wave 12 D3 (CSCityLotsLayoutGpu.h): 1 works the items of the facing layer's tiles listed (LayoutFacingTiles). A permutation, so
	// that the 0 one stays the code it was; so in the passes below.
	class FFacingDim : SHADER_PERMUTATION_BOOL("LAYOUT_FACING");
	using FPermutationDomain = TShaderPermutationDomain<FFacingDim>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LayoutGridSource)
		SHADER_PARAMETER(uint32, LayoutGridMode)
		SHADER_PARAMETER(uint32, LayoutGridNumItems)
		SHADER_PARAMETER(float, LayoutGridGrow)
		SHADER_PARAMETER(float, LayoutInvCell)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LayoutGridCounts)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutFacingTiles)
		SHADER_PARAMETER(uint32, LayoutFacingPerTile)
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

	class FFacingDim : SHADER_PERMUTATION_BOOL("LAYOUT_FACING");
	using FPermutationDomain = TShaderPermutationDomain<FFacingDim>;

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
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutFacingTiles)
		SHADER_PARAMETER(uint32, LayoutFacingPerTile)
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

	class FFacingDim : SHADER_PERMUTATION_BOOL("LAYOUT_FACING");
	using FPermutationDomain = TShaderPermutationDomain<FFacingDim>;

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
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutFacingTiles)
		SHADER_PARAMETER(uint32, LayoutFacingPerTile)
		// CityEditGpu_Plan.md item 17 (FFacingInteriorLayout::bPaintedOnly; the facing permutation only).
		SHADER_PARAMETER(uint32, LayoutPaintedOnly)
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

	class FFacingDim : SHADER_PERMUTATION_BOOL("LAYOUT_FACING");
	// CityEditGpu wave 13 C13: 1 reads the roads from the road map (a street's, FLotsLayoutInputs::RoadMap), never with the facing layer.
	class FRoadMapDim : SHADER_PERMUTATION_BOOL("LAYOUT_ROAD_MAP");
	using FPermutationDomain = TShaderPermutationDomain<FFacingDim, FRoadMapDim>;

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
		SHADER_PARAMETER(FIntVector4, LayoutIds)
		SHADER_PARAMETER(float, LayoutDepthFloor)
		SHADER_PARAMETER(FVector2f, LayoutSizedLeast)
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
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutRegionBits)
		SHADER_PARAMETER(FIntVector4, LayoutRegionBox)
		SHADER_PARAMETER(float, LayoutRegionInvCell)
		SHADER_PARAMETER(uint32, LayoutRegionOn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutFacingTiles)
		SHADER_PARAMETER(uint32, LayoutFacingPerTile)
		SHADER_PARAMETER(uint32, LayoutFacingAnchors)
		// CityEditGpu wave 13 C13 (FRoadMapDim 1): the road map, bound by this pass alone, and the network's table by its prefab ids
		// (FLotsLayoutRoadMap::Prefabs, one row at least) with how many rows it has. Neither is bound for the 0 one, which reads neither.
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSRoadMapParameters, RoadMap)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, LayoutRoadPrefabs)
		SHADER_PARAMETER(uint32, LayoutNumRoadPrefabs)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		const FPermutationDomain Permutation(Parameters.PermutationId);
		if (Permutation.Get<FFacingDim>() && Permutation.Get<FRoadMapDim>()) return false;
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}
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

	class FFacingDim : SHADER_PERMUTATION_BOOL("LAYOUT_FACING");
	using FPermutationDomain = TShaderPermutationDomain<FFacingDim>;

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
		SHADER_PARAMETER(FIntVector4, LayoutTileOrigin)
		SHADER_PARAMETER(uint32, LayoutRowBase)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutFacingTiles)
		SHADER_PARAMETER(uint32, LayoutFacingPerTile)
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

// Place: the terrain's space from a point relative to Origin, and back to the world's z (the network's GroundAt, CSRoadNetworkActor.cpp). With
// no terrain, only when bPlane (the interior layer's points stand on the network's plane then: CSCityLotsInterior.usf).
void CSCityLotsLayout_Place(FLotsLayoutInputs& In, const FLotsLayoutPlace& Place, const FVector2D& Origin, bool bPlane)
{
	In.bPlinth = Place.bPlinth;
	const bool bTerrain = Place.Terrain && Place.Terrain->IsValid();
	if (!bTerrain && !bPlane) return;
	if (bTerrain)
	{
		const CSRoad::FSavedTerrain& Terrain = *Place.Terrain;
		In.Terrain = Place.Terrain;
		In.KeepTerrain = Place.KeepTerrain;
		In.PlayableOffsetSize = FVector4f(Terrain.Playable.Offset.x, Terrain.Playable.Offset.y, Terrain.Playable.Size.x, Terrain.Playable.Size.y);
		In.WorldOffsetSize = FVector4f(Terrain.World.Offset.x, Terrain.World.Offset.y, Terrain.World.Size.x, Terrain.World.Size.y);
		In.TerrainDims = FIntVector4(Terrain.Playable.Width, Terrain.Playable.Height, Terrain.World.Width, Terrain.World.Height);
		In.HeightScaleOffset = FVector2f(Terrain.HeightScaleOffset.x, Terrain.HeightScaleOffset.y);
	}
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

// A grid of items (LayoutGridMode) binned by their boxes (grown by Grow): count, offsets, fill. CityEditGpu wave 12 D3: FacingTiles, the facing
// layer's tiles listed (NumItems: FacingPerTile items of each).
FCSCityLotsLayout_Grid CSCityLotsLayout_AddGrid(FRDGBuilder& GraphBuilder, FRDGBufferSRVRef Source, uint32 Mode, uint32 NumItems, float Grow, int64 Cells, FRDGBufferUAVRef Stats,
	const TCHAR* CountsName, const TCHAR* OffsetsName, const TCHAR* ItemsName, FRDGBufferSRVRef FacingTiles = nullptr, uint32 FacingPerTile = 0)
{
	const float InvCell = float(1.0 / LotsGridCellCm);
	FCSCityLotsLayout_Grid Out;
	const FRDGBufferRef Counts = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSCityLotsLayout_Buckets), CountsName);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Counts), 0u);
	const bool bFacing = FacingTiles != nullptr;
	if (NumItems > 0)
	{
		FCSCityLotsLayoutGridCountCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsLayoutGridCountCS::FParameters>();
		Params->LayoutGridSource = Source;
		Params->LayoutGridMode = Mode;
		Params->LayoutGridNumItems = NumItems;
		Params->LayoutGridGrow = Grow;
		Params->LayoutInvCell = InvCell;
		Params->LayoutGridCounts = GraphBuilder.CreateUAV(Counts);
		Params->LayoutFacingTiles = FacingTiles;
		Params->LayoutFacingPerTile = FacingPerTile;
		FCSCityLotsLayoutGridCountCS::FPermutationDomain Permutation;
		Permutation.Set<FCSCityLotsLayoutGridCountCS::FFacingDim>(bFacing);
		TShaderMapRef<FCSCityLotsLayoutGridCountCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel), Permutation);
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
		Params->LayoutFacingTiles = FacingTiles;
		Params->LayoutFacingPerTile = FacingPerTile;
		FCSCityLotsLayoutGridFillCS::FPermutationDomain Permutation;
		Permutation.Set<FCSCityLotsLayoutGridFillCS::FFacingDim>(bFacing);
		TShaderMapRef<FCSCityLotsLayoutGridFillCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel), Permutation);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsLayout.GridFill (%u)", Mode), Shader, Params, FComputeShaderUtils::GetGroupCountWrapped(int32(NumItems), 64));
	}
	else AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Items), 0u);
	Out.Offsets = GraphBuilder.CreateSRV(Offsets);
	Out.Items = GraphBuilder.CreateSRV(Items);
	return Out;
}
}

namespace
{
// An anchor as the layout splits it (LayoutLots' split, in double): its frontage and least slot width, the lengths along it to its points (its
// first 4096 are packed), its slots, its room a side, its pitch. False where it has no room (left out); Cut counts what of it is left out
// (points past 4096, slots past 8192).
struct FCSCityLotsLayout_Anchor
{
	double Frontage = 0.0;
	double SlotMinWidth = 0.0;
	TArray<double> Along;
	int32 Count = 0;
	int32 Slots = 0;
	int32 Room = 0;
	double Length = 0.0;
	double Pitch = 0.0;
};

bool CSCityLotsLayout_Split(const FRoadLine& Anchor, const FLotSettings& Settings, double SlotRoom, FCSCityLotsLayout_Anchor& Out, uint32& InOutCut)
{
	if (Settings.Frontage <= Settings.Gap || Anchor.Points.Num() < 2) return false;
	Out.Frontage = Anchor.Frontage > 0.0 ? FMath::Min(Anchor.Frontage, Settings.Frontage) : Settings.Frontage;
	if (Out.Frontage <= Settings.Gap) return false;
	Out.SlotMinWidth = FMath::Max(400.0, (Out.Frontage - Settings.Gap) * 0.4);
	Out.Count = FMath::Min(Anchor.Points.Num(), CSCityLotsLayout_MaxPoints);
	Out.Along = { 0.0 };
	for (int32 I = 1; I < Anchor.Points.Num(); I++) Out.Along.Add(Out.Along.Last() + FVector2D::Distance(FVector2D(Anchor.Points[I - 1]), FVector2D(Anchor.Points[I])));
	Out.Length = Out.Along.Last();
	if (!FMath::IsFinite(Out.Length)) return false;
	// LayoutLots' count (its own rounding, of a count kept to the room's most).
	const double MaxSlots = double(CSCityLotsLayout_MaxSlots);
	const double Units = FMath::Min(Out.Length / Out.Frontage, MaxSlots);
	Out.Slots = !Settings.bFill ? FMath::FloorToInt32(Units) : Out.Length < Out.SlotMinWidth + Settings.Gap ? 0 : FMath::Max(1, FMath::RoundToInt32(Units));
	// Filled, the count rounds up as well as down, so that a slot can come out narrower than a frontage: never so many that a plot of them is
	// narrower than MinSize and a centimetre (LayoutCandidateCS leaves out every plot under MinSize, a float's rounding there spared), one at least
	// (CityEditGpu wave 12 W2: a street's plots held to its kits' least size, CSCityStreetActor.cpp's Relayout, were all left out where it
	// rounded up).
	if (Settings.bFill && Settings.MinSize > 0.0 && Out.Slots > 1) Out.Slots = FMath::Clamp(FMath::FloorToInt32(Out.Length / (Settings.MinSize + Settings.Gap + 1.0)), 1, Out.Slots);
	// Room for the slots the building maps' sizes can make (none narrower than SlotRoom): the rows a network keeps, fixed with its base. 8192 a
	// side at most (LAYOUT_MAX_SLOTS: the slots pass writes as many), the slots past them left out.
	const double Wanted = SlotRoom > 0.0 ? FMath::Max(double(Out.Slots), FMath::CeilToDouble(Out.Length / SlotRoom)) : double(Out.Slots);
	Out.Room = int32(FMath::Min(Wanted, MaxSlots));
	if (Wanted > MaxSlots || Anchor.Points.Num() > Out.Count) InOutCut++;
	Out.Pitch = Settings.bFill && Out.Slots > 0 ? Out.Length / Out.Slots : Out.Frontage;
	return Out.Room > 0;
}

// What every packing of a layout starts with: the settings as the passes take them, the seed, the vacancy.
void CSCityLotsLayout_Begin(FLotsLayoutInputs& In, const FLotSettings& Settings, double Vacancy, const FVector2D& Origin)
{
	In.Origin = Origin;
	In.bFill = Settings.bFill;
	In.KeptGrow = float(Settings.bFill ? Settings.Gap * 0.5 : 0.0);
	In.RivalGrow = float(Settings.bFill ? Settings.Gap : 0.0);
	In.Seed = CSCityLotsLayout_Words(CSCityLotsLayout_Mix(uint64(uint32(Settings.Seed)) + 0x5EEDull));
	In.SeedRaw = uint32(Settings.Seed);
	// LotVacant: a plot's draw (its 53 bits) under Vacancy of 2^53.
	In.bVacancy = Vacancy > 0.0;
	In.Vacancy = CSCityLotsLayout_Words(uint64(FMath::Min(FMath::CeilToDouble(FMath::Max(Vacancy, 0.0) * 9007199254740992.0), 9007199254740992.0)));
}

// The roads: each segment with the steps LayoutLots makes it in (a metre or less apart), the last of a road one point more; the farthest a
// road's point keeps a plot and claims.
void CSCityLotsLayout_Roads(FLotsLayoutInputs& In, const TArray<FRoadLine>& Roads, const FLotSettings& Settings, const FVector2D& Origin, double& OutClearance, double& OutClaim)
{
	OutClearance = 0.0;
	OutClaim = 0.0;
	for (const FRoadLine& Road : Roads)
	{
		const double Setback = Road.Setback >= 0.0 ? Road.Setback : Settings.Setback;
		OutClearance = FMath::Max(OutClearance, Road.HalfWidth + Setback * 0.5);
		OutClaim = FMath::Max(OutClaim, Road.HalfWidth + Setback);
		const uint64 Group = Road.Group != 0 ? Road.Group : Road.Id;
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
}

// The reserved plots (as LayoutLots keeps them: three corners or more).
void CSCityLotsLayout_Reserved(FLotsLayoutInputs& In, const TArray<FPolygon>& Reserved, const FVector2D& Origin)
{
	for (const FPolygon& Plot : Reserved)
	{
		FVector2D RelMin;
		FVector2D RelMax;
		if (!PackPolygonRows(Plot, 0.0, Origin, In.Reserved, RelMin, RelMax)) continue;
		In.NumReserved++;
		In.ReservedCells += LotsGridCells(RelMin - FVector2D(In.KeptGrow), RelMax + FVector2D(In.KeptGrow));
	}
}

// An anchor's rows (its points, its box, its four rows at its first address First with Room a side; Serial into its A2.z, CityEditGpu wave 9
// L8: a reslot's anchors) and its candidates' cells.
void CSCityLotsLayout_PutAnchor(FLotsLayoutInputs& In, const FRoadLine& Anchor, const FCSCityLotsLayout_Anchor& Split, const FLotSettings& Settings, const FVector2D& Origin,
	uint32 First, uint32 Room, uint32 Serial, double Widest, double Deepest, double& InOutMostInner)
{
	const double Setback = Anchor.Setback >= 0.0 ? Anchor.Setback : Settings.Setback;
	const uint64 Group = Anchor.Group != 0 ? Anchor.Group : Anchor.Id;
	const uint32 FirstPoint = uint32(In.AnchorPoints.Num());
	FBox2D Box(ForceInit);
	for (int32 I = 0; I < Split.Count; I++)
	{
		const FVector& Point = Anchor.Points[I];
		In.AnchorPoints.Add(FVector4f(float(Point.X - Origin.X), float(Point.Y - Origin.Y), float(Point.Z), float(Split.Along[I])));
		Box += FVector2D(Point) - Origin;
	}
	In.AnchorBoxes.Add(Box);
	InOutMostInner = FMath::Max(InOutMostInner, Anchor.HalfWidth + Setback);
	In.Anchors.Add(FUintVector4(uint32(Anchor.Id), uint32(Anchor.Id >> 32), uint32(Group), uint32(Group >> 32)));
	In.Anchors.Add(CSCityLotsLayout_Row(Anchor.HalfWidth + Setback, Setback, Split.SlotMinWidth, Split.Frontage));
	In.Anchors.Add(FUintVector4(FirstPoint, uint32(Split.Count), uint32(Anchor.Sides) | (Serial << LotsAnchorSerialShift), uint32(Split.Slots)));
	In.Anchors.Add(FUintVector4(CSCityLotsLayout_Bits(Split.Pitch), CSCityLotsLayout_Bits(Split.Length), First, Room));
	In.NumAnchors++;
	// A plot's box lies in its strip (its slot, at most one and a half frontages, by the deepest a plot can be, turned any way), grown by a Gap.
	In.CandidateCells += 2 * int64(Room) * CSCityLotsLayout_BoxCells(FMath::Max3(Split.Pitch, 1.5 * Split.Frontage, Widest) - Settings.Gap + Deepest + 2.0 * In.RivalGrow);
}

// A row of no anchor (a reslot's: its line gone, or a row free): no point, no side, no slot; at First with Room a side, Serial into its A2.z
// (laid out again then: its plots go).
void CSCityLotsLayout_PutNoAnchor(FLotsLayoutInputs& In, uint32 First, uint32 Room, uint32 Serial)
{
	In.AnchorBoxes.Add(FBox2D(ForceInit));
	In.Anchors.Add(FUintVector4(0u, 0u, 0u, 0u));
	In.Anchors.Add(FUintVector4(0u, 0u, 0u, 0u));
	In.Anchors.Add(FUintVector4(uint32(In.AnchorPoints.Num()), 0u, Serial << LotsAnchorSerialShift, 0u));
	In.Anchors.Add(FUintVector4(0u, 0u, First, Room));
	In.NumAnchors++;
}

// A size painted over a slot, the least plot it keeps (FLotsLayoutInputs::SizedLeast): SlotRoom less a Gap and its centimetre wide, its
// shallow side as deep or as the derive's least piece where deeper (as ACSRoadNetworkActor::BuildBatchBuildings gives FLotsGpuSettings's
// MinDepth: half of MinDepth, 2 m at least); none without SlotRoom.
FVector2f CSCityLotsLayout_SizedLeast(const FLotSettings& Settings, double SlotRoom)
{
	const double Least = SlotRoom - Settings.Gap - 1.0;
	if (Least <= 0.0) return FVector2f(0.0f, 0.0f);
	return FVector2f(float(Least), float(FMath::Max(Least, FMath::Max(200.0, Settings.MinDepth * 0.5))));
}

// What every packing ends with: the sizes, how far a side's plots and what they read lie, Place.
void CSCityLotsLayout_End(FLotsLayoutInputs& In, const FLotSettings& Settings, const FLotsLayoutPlace& Place, const FVector2D& Origin, double SlotRoom, double SizeCap, double MaxClearance,
	double MaxClaim, double MostInner)
{
	const double Gap = Settings.Gap;
	const double Deepest = FMath::Max3(Settings.MinDepth, Settings.MaxDepth, Settings.bFill ? Settings.FillDepth : 0.0);
	const double MinFill = FMath::Max(200.0, Settings.MinDepth * 0.5);
	const double Widest = FMath::Max(SizeCap, SlotRoom);
	In.SizeLeast = float(SlotRoom);
	In.SizeCap = float(Widest);
	In.SizedLeast = CSCityLotsLayout_SizedLeast(Settings, SlotRoom);
	In.Sizes0 = FVector4f(float(Gap), float(MinFill), float(Deepest), float(Settings.FillDepth));
	In.Sizes1 = FVector4f(float(Settings.MinDepth), float(Settings.MaxDepth), float(Settings.MinHeight), float(Settings.MaxHeight));
	In.Sizes2 = FVector4f(float(Settings.MinSize), float(MaxClearance), float(MaxClaim), float(Settings.Frontage - Settings.Gap));
	// What a side's plots read lies within: its plots (their slot, the widest a size makes it, by the deepest a plot can be), the roads they look
	// at (as far again and a road's claim), where a claim's facing is read (a claim and 2 m past it), a cell more.
	In.SideReach = float(MostInner + 2.0 * Deepest + 2.0 * MaxClaim + Gap + 0.5 * FMath::Max(Widest, 1.5 * Settings.Frontage) + 200.0 + 400.0);
	CSCityLotsLayout_Place(In, Place, Origin, false);
}
}

FLotsGroundPlace LotsGroundPlace(const FLotsLayoutPlace& Place, const FVector2D& Origin)
{
	FLotsLayoutInputs In;
	CSCityLotsLayout_Place(In, Place, Origin, true);
	FLotsGroundPlace Out;
	Out.Terrain = In.Terrain;
	Out.KeepTerrain = In.KeepTerrain;
	Out.PlayableOffsetSize = In.PlayableOffsetSize;
	Out.WorldOffsetSize = In.WorldOffsetSize;
	Out.TerrainDims = In.TerrainDims;
	Out.HeightScaleOffset = In.HeightScaleOffset;
	Out.ToUnity = In.ToUnity;
	Out.ToUnity2 = In.ToUnity2;
	Out.WorldZ = In.WorldZ;
	return Out;
}

int32 LotsAnchorRoom(const FRoadLine& Anchor, const FLotSettings& Settings, double SlotRoom)
{
	FCSCityLotsLayout_Anchor Split;
	uint32 Cut = 0;
	return CSCityLotsLayout_Split(Anchor, Settings, SlotRoom, Split, Cut) ? Split.Room : 0;
}

TSharedRef<FLotsLayoutInputs> PackLotsLayout(const TArray<FRoadLine>& Anchors, const TArray<FRoadLine>& Roads, const TArray<FPolygon>& Reserved,
	const FLotSettings& Settings, double Vacancy, const FLotsLayoutPlace& Place, const FVector2D& Origin, double SlotRoom, double SizeCap, TArray<FLotsAnchorPlace>* OutPlaces,
	TSharedPtr<const FLotsLayoutRoadMap> RoadMap)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_PackLotsLayout);
	const TSharedRef<FLotsLayoutInputs> Out = MakeShared<FLotsLayoutInputs>();
	FLotsLayoutInputs& In = *Out;
	CSCityLotsLayout_Begin(In, Settings, Vacancy, Origin);
	double MaxClearance = 0.0;
	double MaxClaim = 0.0;
	// CityEditGpu wave 13 C13: a street's roads from the road map, no segment packed; the farthest a road keeps a plot and claims, the most of
	// every prefab its table knows (no less than those of the roads near it: the candidates' query reaches as far or further, nothing else).
	if (RoadMap)
	{
		In.RoadMap = RoadMap;
		for (const FVector4f& Prefab : RoadMap->Prefabs)
		{
			if (Prefab.W != 0.0f) continue;
			MaxClearance = FMath::Max(MaxClearance, double(Prefab.X) + double(Prefab.Y) * 0.5);
			MaxClaim = FMath::Max(MaxClaim, double(Prefab.X) + double(Prefab.Y));
		}
	}
	else CSCityLotsLayout_Roads(In, Roads, Settings, Origin, MaxClearance, MaxClaim);
	CSCityLotsLayout_Reserved(In, Reserved, Origin);
	// The anchors and their slots (LayoutLots' split, in double): a candidate address a slot a side, each anchor's after the last's. The widest a
	// painted size makes a slot.
	const double Widest = FMath::Max(SizeCap, SlotRoom);
	const double Deepest = FMath::Max3(Settings.MinDepth, Settings.MaxDepth, Settings.bFill ? Settings.FillDepth : 0.0);
	double MostInner = 0.0;
	if (OutPlaces) OutPlaces->Init(FLotsAnchorPlace(), Anchors.Num());
	for (int32 I = 0; I < Anchors.Num(); I++)
	{
		FCSCityLotsLayout_Anchor Split;
		if (!CSCityLotsLayout_Split(Anchors[I], Settings, SlotRoom, Split, In.Cut)) continue;
		// The addresses a layout packs at most: an anchor past them packs none.
		if (In.NumAddresses + 2u * uint32(Split.Room) > LotsMaxAddresses)
		{
			In.Cut++;
			continue;
		}
		if (OutPlaces)
		{
			FLotsAnchorPlace& At = (*OutPlaces)[I];
			At.Row = int32(In.NumAnchors);
			At.First = In.NumAddresses;
			At.Room = uint32(Split.Room);
		}
		CSCityLotsLayout_PutAnchor(In, Anchors[I], Split, Settings, Origin, In.NumAddresses, uint32(Split.Room), 0u, Widest, Deepest, MostInner);
		In.NumAddresses += 2u * uint32(Split.Room);
	}
	CSCityLotsLayout_End(In, Settings, Place, Origin, SlotRoom, SizeCap, MaxClearance, MaxClaim, MostInner);
	return Out;
}

TSharedRef<FLotsLayoutInputs> PackLotsLayoutAt(TConstArrayView<const FRoadLine*> Rows, TConstArrayView<FLotsAnchorPlace> Places, uint32 NumAddresses, uint32 Serial,
	const TArray<FRoadLine>& Roads, const TArray<FPolygon>& Reserved, const FLotSettings& Settings, double Vacancy, const FLotsLayoutPlace& Place, const FVector2D& Origin,
	double SlotRoom, double SizeCap)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_PackLotsLayoutAt);
	const TSharedRef<FLotsLayoutInputs> Out = MakeShared<FLotsLayoutInputs>();
	FLotsLayoutInputs& In = *Out;
	CSCityLotsLayout_Begin(In, Settings, Vacancy, Origin);
	double MaxClearance = 0.0;
	double MaxClaim = 0.0;
	CSCityLotsLayout_Roads(In, Roads, Settings, Origin, MaxClearance, MaxClaim);
	CSCityLotsLayout_Reserved(In, Reserved, Origin);
	const double Widest = FMath::Max(SizeCap, SlotRoom);
	const double Deepest = FMath::Max3(Settings.MinDepth, Settings.MaxDepth, Settings.bFill ? Settings.FillDepth : 0.0);
	double MostInner = 0.0;
	// Each row as its place has it: an anchor whose split still fits the room it was given there, else no anchor (its addresses' plots go).
	for (int32 Row = 0; Row < FMath::Min(Rows.Num(), Places.Num()); Row++)
	{
		const FLotsAnchorPlace& At = Places[Row];
		const uint32 RowSerial = At.bReslot ? Serial : 0u;
		FCSCityLotsLayout_Anchor Split;
		uint32 Cut = 0;
		if (Rows[Row] && CSCityLotsLayout_Split(*Rows[Row], Settings, SlotRoom, Split, Cut) && uint32(Split.Room) <= At.Room)
		{
			CSCityLotsLayout_PutAnchor(In, *Rows[Row], Split, Settings, Origin, At.First, At.Room, RowSerial, Widest, Deepest, MostInner);
			continue;
		}
		CSCityLotsLayout_PutNoAnchor(In, At.First, At.Room, RowSerial);
	}
	In.NumAddresses = NumAddresses;
	CSCityLotsLayout_End(In, Settings, Place, Origin, SlotRoom, SizeCap, MaxClearance, MaxClaim, MostInner);
	return Out;
}

TSharedRef<FLotsLayoutInputs> PackInteriorLayout(const TSharedRef<const ICSCityInteriorField>& Field, const FInteriorRegion& Region, const FLotSettings& Settings,
	double InteriorDepth, double Vacancy, const FLotsLayoutPlace& Place, const FVector2D& Origin, double SlotRoom, double SizeCap)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_PackInteriorLayout);
	const TSharedRef<FLotsLayoutInputs> Out = MakeShared<FLotsLayoutInputs>();
	FLotsLayoutInputs& In = *Out;
	In.Origin = Origin;
	// Filled, every plot InteriorDepth deep: a streamline's two rows face it half a Gap off, and each plot's back runs to the claim halfway to the
	// next streamline's plots (FillDepth a Gap past the depth, so that the claim always stops it first).
	const double Gap = Settings.Gap;
	const double Depth = FMath::Max(InteriorDepth, 200.0);
	const double FillDepth = Depth + Gap;
	const double MinFill = FMath::Max(200.0, Depth * 0.5);
	const double Frontage = Settings.Frontage;
	In.bFill = true;
	In.KeptGrow = float(Gap * 0.5);
	In.RivalGrow = float(Gap);
	In.Seed = CSCityLotsLayout_Words(CSCityLotsLayout_Mix(uint64(uint32(Settings.Seed)) + 0x5EEDull));
	In.SeedRaw = uint32(Settings.Seed);
	In.bVacancy = Vacancy > 0.0;
	In.Vacancy = CSCityLotsLayout_Words(uint64(FMath::Min(FMath::CeilToDouble(FMath::Max(Vacancy, 0.0) * 9007199254740992.0), 9007199254740992.0)));
	// A streamline is a road of no width whose setback is half a Gap: a plot's front half a Gap off it (the two rows' fronts a Gap apart), its
	// clearance a quarter of a Gap, its claim half a Gap.
	const double Setback = Gap * 0.5;
	const double Clearance = Setback * 0.5;
	const double SlotMinWidth = FMath::Max(400.0, (Frontage - Gap) * 0.4);
	const double Widest = FMath::Max(SizeCap, SlotRoom);
	const TSharedRef<FInteriorLayout> Interior = MakeShared<FInteriorLayout>();
	Interior->Field = Field;
	Interior->Region = Region;
	Interior->Anchor = FVector4f(float(Setback), float(Setback), float(SlotMinWidth), float(Frontage));
	Interior->Gap = float(Gap);
	// Each side's room: as many slots as the least size and a Gap (or a frontage, unpainted) fit along a piece and a tenth more (its bends).
	if (Frontage > Gap)
	{
		const double Along = InteriorPieceCm * 1.1;
		const double Room = FMath::Max(SlotRoom > 0.0 ? FMath::CeilToDouble(Along / SlotRoom) : 1.0, FMath::CeilToDouble(Along / Frontage));
		Interior->Room = uint32(FMath::Clamp(Room, 1.0, double(CSCityLotsLayout_MaxSlots)));
	}
	// The pieces whose plots can lie in the region (a plot reaches its front, its depth and a Gap off its piece); past the most addresses a
	// layout packs, none (Cut).
	TArray<FInteriorPiece> Pieces;
	const double PlotReach = Setback + FillDepth + Gap;
	if (Interior->Room > 0) Field->ListPieces(Region, PlotReach, Pieces);
	const uint32 PerPiece = 2u * Interior->Room;
	const double Deepest = FillDepth;
	const int64 BoxCells = CSCityLotsLayout_BoxCells(FMath::Max(1.5 * Frontage, Widest) - Gap + Deepest + 2.0 * In.RivalGrow);
	for (const FInteriorPiece& Piece : Pieces)
	{
		if (In.NumAddresses + PerPiece > LotsMaxAddresses)
		{
			In.Cut++;
			continue;
		}
		Interior->Table.Add(FUintVector4(uint32(Piece.Line), uint32(Piece.Index), In.NumAddresses, 0u));
		Interior->Table.Add(FUintVector4(uint32(Piece.Id), uint32(Piece.Id >> 32), uint32(Piece.Group), uint32(Piece.Group >> 32)));
		// The box round its points (the piece's box less its plots' reach).
		In.AnchorBoxes.Add(Piece.Box.ExpandBy(-PlotReach));
		In.NumAnchors++;
		In.NumAddresses += PerPiece;
		In.CandidateCells += int64(PerPiece) * BoxCells;
	}
	Interior->NumPieces = int32(In.NumAnchors);
	// Each piece's segments, a step each: a segment's box no wider either way than the field's longest step.
	In.NumSegments = In.NumAnchors * uint32(InteriorPieceSteps);
	const int64 StepCells = FMath::Clamp<int64>(FMath::FloorToInt64(FMath::Max(Field->MaxStep(), 0.0) / LotsGridCellCm) + 2, 2, 64);
	In.SegmentCells = int64(In.NumSegments) * StepCells * StepCells;
	In.SizeLeast = float(SlotRoom);
	In.SizeCap = float(Widest);
	In.SizedLeast = CSCityLotsLayout_SizedLeast(Settings, SlotRoom);
	In.Sizes0 = FVector4f(float(Gap), float(MinFill), float(Deepest), float(FillDepth));
	In.Sizes1 = FVector4f(float(Depth), float(Depth), float(Settings.MinHeight), float(Settings.MaxHeight));
	In.Sizes2 = FVector4f(float(Settings.MinSize), float(Clearance), float(Setback), float(Frontage - Gap));
	// As PackLotsLayout's: the front's offset, twice the deepest and the claim, a Gap, half the widest slot, the facing's 2 m and a cell.
	In.SideReach = float(Setback + 2.0 * Deepest + 2.0 * Setback + Gap + 0.5 * FMath::Max(Widest, 1.5 * Frontage) + 200.0 + 400.0);
	CSCityLotsLayout_Place(In, Place, Origin, true);
	Interior->bTerrain = In.Terrain != nullptr;
	In.Interior = Interior;
	return Out;
}

TSharedRef<FLotsLayoutInputs> PackFacingInteriorLayout(double FieldAngle, const FInteriorRegion& Region, const FLotSettings& Settings, double InteriorDepth, double Vacancy,
	const FLotsLayoutPlace& Place, const FVector2D& Origin, double SlotRoom, double SizeCap, bool bPaintedOnly)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_PackFacingInteriorLayout);
	const TSharedRef<FLotsLayoutInputs> Out = MakeShared<FLotsLayoutInputs>();
	FLotsLayoutInputs& In = *Out;
	In.Origin = Origin;
	// Filled, every plot InteriorDepth deep on its line's one side, facing it; the next line a Gap behind its back (the lines a depth and a Gap
	// apart), so that a plot's back stops at the depth, never at a claim (the lines claim nothing).
	const double Gap = Settings.Gap;
	const double Depth = FMath::Max(InteriorDepth, 200.0);
	const double MinFill = FMath::Max(200.0, Depth * 0.5);
	const double Frontage = Settings.Frontage;
	In.bFill = true;
	In.KeptGrow = float(Gap * 0.5);
	In.RivalGrow = float(Gap);
	In.Seed = CSCityLotsLayout_Words(CSCityLotsLayout_Mix(uint64(uint32(Settings.Seed)) + 0x5EEDull));
	In.SeedRaw = uint32(Settings.Seed);
	In.bVacancy = Vacancy > 0.0;
	In.Vacancy = CSCityLotsLayout_Words(uint64(FMath::Min(FMath::CeilToDouble(FMath::Max(Vacancy, 0.0) * 9007199254740992.0), 9007199254740992.0)));
	// A line is a road of no width, its plots' fronts Setback off it, kept half that off the other lines (the clearance, its steps whole:
	// CSCityLotsLayout.usf's LayoutTry): two thirds of a Gap less a third of a centimetre. A plot a Gap from the plots behind it (the lines
	// straight) clears the line there by half a centimetre more than the clearance; one a bent line pushes back to the clearance still stands a
	// Gap (less the centimetre the give-way spares, LayoutInTheWay) from those plots by half a centimetre: a stroke that bends a line never takes
	// a plot of the line behind it.
	const double Setback = FMath::Max((2.0 * Gap - 1.0) / 3.0, 0.0);
	const double Clearance = Setback * 0.5;
	const double SlotMinWidth = FMath::Max(400.0, (Frontage - Gap) * 0.4);
	const double Widest = FMath::Max(SizeCap, SlotRoom);
	const double HalfWidest = 0.5 * FMath::Max(Widest, 1.5 * Frontage);
	const TSharedRef<FInteriorLayout> Interior = MakeShared<FInteriorLayout>();
	Interior->Region = Region;
	Interior->Anchor = FVector4f(float(Setback), float(Setback), float(SlotMinWidth), float(Frontage));
	Interior->Gap = float(Gap);
	// An anchor's room (its one side): as PackInteriorLayout's.
	if (Frontage > Gap)
	{
		const double Along = InteriorPieceCm * 1.1;
		const double Room = FMath::Max(SlotRoom > 0.0 ? FMath::CeilToDouble(Along / SlotRoom) : 1.0, FMath::CeilToDouble(Along / Frontage));
		Interior->Room = uint32(FMath::Clamp(Room, 1.0, double(CSCityLotsLayout_MaxSlots)));
	}
	// As PackInteriorLayout's, the claim the setback.
	In.SideReach = float(Setback + 2.0 * Depth + 2.0 * Setback + Gap + HalfWidest + 200.0 + 400.0);
	// The tiles whose pieces' plots can lie in the region (a piece's middle in its tile, its points within the margin, a plot its front and depth
	// off them); the tiles past the most addresses a layout packs, none (Cut).
	uint32 Cut = 0;
	const TSharedRef<FFacingInteriorLayout> Facing = MakeFacingInteriorLayout(Region, Origin, FieldAngle, Depth + Gap, InteriorFacingMarginCm + Setback + Depth, Interior->Room,
		LotsMaxAddresses, Cut);
	In.Cut += Cut;
	// A change of the maps reaches a tile's rows from as far as its lines read the facing map, or as far as a slot of a line within the margin
	// reads (its side's reach). A plot lies no farther from its tile than the margin, its front, depth and half the widest slot: two such plots
	// a Gap apart (a metre spared) give way to one another within that many tiles.
	Facing->Reach = FMath::Max(InteriorFacingReadCm, InteriorFacingMarginCm + double(In.SideReach));
	Facing->ResolveRings = FMath::FloorToInt32((2.0 * (InteriorFacingMarginCm + Setback + Depth + HalfWidest) + Gap + 100.0) / InteriorFacingTileCm) + 1;
	Facing->bPaintedOnly = bPaintedOnly;
	In.NumAnchors = uint32(Facing->Tiles.Num()) * Facing->PerTile;
	In.NumAddresses = In.NumAnchors * Interior->Room;
	In.CandidateCells = int64(In.NumAddresses) * CSCityLotsLayout_BoxCells(FMath::Max(1.5 * Frontage, Widest) - Gap + Depth + 2.0 * In.RivalGrow);
	In.SizeLeast = float(SlotRoom);
	In.SizeCap = float(Widest);
	In.SizedLeast = CSCityLotsLayout_SizedLeast(Settings, SlotRoom);
	In.Sizes0 = FVector4f(float(Gap), float(MinFill), float(Depth), float(Depth));
	In.Sizes1 = FVector4f(float(Depth), float(Depth), float(Settings.MinHeight), float(Settings.MaxHeight));
	In.Sizes2 = FVector4f(float(Settings.MinSize), float(Clearance), float(Setback), float(Frontage - Gap));
	CSCityLotsLayout_Place(In, Place, Origin, true);
	Interior->bTerrain = In.Terrain != nullptr;
	Interior->Facing = Facing;
	In.Interior = Interior;
	return Out;
}

FLotsLayoutBuffers AddLotsLayoutPasses(FRDGBuilder& GraphBuilder, const FLotsLayoutInputs& In, FRDGBufferRef Base, const FBuildingMapsGpu* Maps, FLotsLayoutResident* Resident,
	const FLotsRelayoutPass* Relayout, const FLotsLayoutExtra& Extra)
{
	FLotsLayoutBuffers Out;
	const bool bRelayout = Relayout && Resident && Resident->Slots.IsValid();
	// A part of a base laid out in parts: its base and registry are the caller's, never made, cleared or kept here.
	const bool bPart = Extra.Registry != nullptr;
	// CityEditGpu wave 12 D3: the facing layer (CSCityLotsInterior.h), and its tiles worked: laid out afresh, every one (traced, giving way and
	// read alike); laid out again, the relayout's (FLotsRelayoutPass::Facing*, places in its tiles; one past them, or no serial to trace its
	// tiles with: nothing is laid out again).
	const FFacingInteriorLayout* Facing = In.Interior ? In.Interior->Facing.Get() : nullptr;
	TArray<uint32> FacingTiles;
	uint32 FacingTraced = 0;
	uint32 FacingResolved = 0;
	if (Facing && bRelayout)
	{
		FacingTiles = Relayout->FacingTiles;
		FacingTraced = Relayout->Serial != 0u ? FMath::Min(Relayout->FacingTraced, uint32(FacingTiles.Num())) : 0u;
		FacingResolved = FMath::Clamp(Relayout->FacingResolved, FacingTraced, uint32(FacingTiles.Num()));
		for (const uint32 Place : FacingTiles) if (Place >= uint32(Facing->Tiles.Num())) FacingTraced = 0;
	}
	else if (Facing)
	{
		FacingTiles.SetNumUninitialized(Facing->Tiles.Num());
		for (int32 Place = 0; Place < FacingTiles.Num(); Place++) FacingTiles[Place] = uint32(Place);
		FacingTraced = uint32(FacingTiles.Num());
		FacingResolved = FacingTraced;
	}
	const uint32 FacingAnchors = Facing ? Facing->PerTile : 0u;
	const uint32 FacingAddresses = Facing ? Facing->PerTile * In.Interior->Room : 0u;
	const uint32 Addresses = FMath::Max(In.NumAddresses, 1u);
	const float InvCell = float(1.0 / LotsGridCellCm);
	FRDGBufferDesc StatsDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSCityLotsLayout_Stats);
	StatsDesc.Usage |= EBufferUsageFlags::SourceCopy;
	Out.Stats = GraphBuilder.CreateBuffer(StatsDesc, TEXT("CSCityLotsLayout.Stats"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Out.Stats), 0u);
	if (Base) Out.Base = Base;
	else
	{
		FRDGBufferDesc BaseDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), (Extra.RowBase + Addresses) * CSCityLotsLayout_BaseStride);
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
	if (bPart) Out.Registry = Extra.Registry;
	else if (bRelayout) Out.Registry = Registered(Resident->Registry, TEXT("CSCityLotsLayout.Registry"));
	else
	{
		FRDGBufferDesc RegistryDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Addresses);
		RegistryDesc.Usage |= EBufferUsageFlags::SourceCopy;
		Out.Registry = GraphBuilder.CreateBuffer(RegistryDesc, TEXT("CSCityLotsLayout.Registry"));
	}
	if (In.NumAddresses == 0 || (Facing && FacingTraced == 0))
	{
		if (!bRelayout && !bPart)
		{
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Out.Base), 0u);
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Out.Registry), 0u);
		}
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Out.Changed), 0u);
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Out.ChangedRows), 0u);
		return Out;
	}
	const FRDGBufferUAVRef Stats = GraphBuilder.CreateUAV(Out.Stats);
	// The building maps (the slots and the candidates read them, the facing layer's lines too).
	const FBuildingMapsBinding MapsBound = BindBuildingMaps(GraphBuilder, Maps);
	const FIntPoint OriginCell(FMath::RoundToInt32(In.Origin.X / 400.0), FMath::RoundToInt32(In.Origin.Y / 400.0));
	// The facing layer's tiles listed, one buffer every pass of it reads (each the first of them it works).
	const FRDGBufferSRVRef FacingList = Facing ? CSCityLotsLayout_Upload(GraphBuilder, FacingTiles, TEXT("CSCityLotsLayout.FacingTiles")) : nullptr;
	// What the interior layer's anchors stand on.
	auto InteriorTerrain = [&GraphBuilder, &In]()
	{
		FInteriorTerrainParams Terrain;
		Terrain.Playable = CSRoad::GpuTerrainMap(GraphBuilder, In.Terrain, 0);
		Terrain.World = CSRoad::GpuTerrainMap(GraphBuilder, In.Terrain, 1);
		Terrain.PlayableOffsetSize = In.PlayableOffsetSize;
		Terrain.WorldOffsetSize = In.WorldOffsetSize;
		Terrain.Dims = In.TerrainDims;
		Terrain.HeightScaleOffset = In.HeightScaleOffset;
		Terrain.ToUnity = In.ToUnity;
		Terrain.ToUnity2 = In.ToUnity2;
		Terrain.WorldZ = In.WorldZ;
		return Terrain;
	};

	// The inputs and their grids: uploaded and binned (and kept), or as they were kept (laying out again from the inputs kept). The slots and the
	// candidates: made, or kept; each anchor side's flags made afresh (the slots pass writes every side's). The facing layer's inputs are never
	// packed afresh in a relayout: its tiles traced are traced again into those kept.
	const bool bFresh = !bRelayout || (Relayout->bFreshInputs && !Facing);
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
	FRDGBufferRef Candidates = nullptr;
	const FRDGBufferRef SideFlags = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), FMath::Max(In.NumAnchors * 2u, 1u)), TEXT("CSCityLotsLayout.SideFlags"));
	if (bRelayout)
	{
		Slots = Registered(Resident->Slots, TEXT("CSCityLotsLayout.Slots"));
		Candidates = Registered(Resident->Candidates, TEXT("CSCityLotsLayout.Candidates"));
	}
	else
	{
		Slots = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Addresses * CSCityLotsLayout_SlotStride), TEXT("CSCityLotsLayout.Slots"));
		// Every address unused until the slots pass writes it (it writes each side's room, PackLotsLayout keeping the room to what it writes).
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Slots), 0u);
		Candidates = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Addresses * CSCityLotsLayout_CandidateStride), TEXT("CSCityLotsLayout.Candidates"));
	}
	if (!bFresh)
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
		if (Facing)
		{
			// The facing layer's anchors and their points, traced on the GPU along the facing map (CSCityLotsInterior.h), every tile's; no
			// segment (a candidate's virtual roads are its tile's anchors' own points). CityEditGpu wave 12 D7: an anchor's points and its marks
			// row (InteriorFacingPointStride).
			Anchors = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), FMath::Max(In.NumAnchors * CSCityLotsLayout_AnchorStride, 1u)),
				TEXT("CSCityLotsLayout.Anchors"));
			AnchorPoints = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), FMath::Max(In.NumAnchors * uint32(InteriorFacingPointStride), 1u)),
				TEXT("CSCityLotsLayout.AnchorPoints"));
			Segments = Upload(In.Segments, TEXT("CSCityLotsLayout.Segments"));
			AddInteriorFacingPass(GraphBuilder, *In.Interior, InteriorTerrain(), MapsBound, OriginCell, Anchors, AnchorPoints, Stats, FacingList, FacingTraced, 0u);
		}
		else if (In.Interior)
		{
			// The interior layer's anchors, their points and segments, made on the GPU from its pieces (CSCityLotsInterior.h).
			Anchors = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), FMath::Max(In.NumAnchors * CSCityLotsLayout_AnchorStride, 1u)),
				TEXT("CSCityLotsLayout.Anchors"));
			AnchorPoints = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), FMath::Max(In.NumAnchors * uint32(InteriorPiecePoints), 1u)),
				TEXT("CSCityLotsLayout.AnchorPoints"));
			Segments = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), FMath::Max(In.NumSegments * CSCityLotsLayout_SegmentStride, 1u)),
				TEXT("CSCityLotsLayout.Segments"));
			AddInteriorAnchorPasses(GraphBuilder, *In.Interior, InteriorTerrain(), Anchors, AnchorPoints, Segments);
		}
		else
		{
			Anchors = Upload(In.Anchors, TEXT("CSCityLotsLayout.Anchors"));
			AnchorPoints = Upload(In.AnchorPoints, TEXT("CSCityLotsLayout.AnchorPoints"));
			Segments = Upload(In.Segments, TEXT("CSCityLotsLayout.Segments"));
		}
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
	// The facing layer laid out again: its tiles traced, traced again into the anchors and points kept (the pass's serial in theirs).
	if (Facing && !bFresh) AddInteriorFacingPass(GraphBuilder, *In.Interior, InteriorTerrain(), MapsBound, OriginCell, Anchors, AnchorPoints, Stats, FacingList, FacingTraced, Relayout->Serial);

	// The slots (laying out again, only the sides a box reaches and, CityEditGpu wave 9 L8, those of the anchors the pass's serial names). The
	// facing layer's: its tiles traced, their anchors' one side each.
	{
		TArray<FVector4f> Boxes;
		if (bRelayout) Boxes = Relayout->Boxes;
		const uint32 NumAnchors = Facing ? FacingTraced * FacingAnchors : In.NumAnchors;
		FCSCityLotsLayoutSlotsCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsLayoutSlotsCS::FParameters>();
		Params->LayoutAnchors = GraphBuilder.CreateSRV(Anchors);
		Params->LayoutAnchorPoints = GraphBuilder.CreateSRV(AnchorPoints);
		Params->LayoutBoxes = CSCityLotsLayout_Upload(GraphBuilder, Boxes, TEXT("CSCityLotsLayout.Boxes"));
		Params->LayoutSlotsRW = GraphBuilder.CreateUAV(Slots);
		Params->LayoutSideFlagsRW = GraphBuilder.CreateUAV(SideFlags);
		Params->LayoutNumAnchors = NumAnchors;
		Params->LayoutSlotSizes = FVector4f(In.Sizes0.X, In.Sizes1.X, In.SizeLeast, In.SizeCap);
		Params->LayoutSlotFlags = FUintVector4(In.bFill ? 1u : 0u, bRelayout ? 1u : 0u, uint32(FMath::Min(Boxes.Num(), 64)), bRelayout ? Relayout->Serial : 0u);
		Params->LayoutSideReach = In.SideReach;
		Params->LotsBuildingTable = MapsBound.Table;
		Params->LotsBuildingCells = MapsBound.Cells;
		Params->LotsBuildingBox = MapsBound.Box;
		Params->LotsBuildingOn = MapsBound.On;
		Params->LotsBuildingOriginCell = OriginCell;
		Params->LayoutFacingTiles = FacingList;
		Params->LayoutFacingPerTile = FacingAnchors;
		Params->LayoutPaintedOnly = Facing && Facing->bPaintedOnly ? 1u : 0u;
		FCSCityLotsLayoutSlotsCS::FPermutationDomain Permutation;
		Permutation.Set<FCSCityLotsLayoutSlotsCS::FFacingDim>(Facing != nullptr);
		TShaderMapRef<FCSCityLotsLayoutSlotsCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel), Permutation);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsLayout.Slots (%u anchors%s%s)", NumAnchors, bRelayout ? TEXT(", again") : TEXT(""),
			Facing ? TEXT(", facing") : TEXT("")), Shader, Params, FComputeShaderUtils::GetGroupCountWrapped(int32(Facing ? NumAnchors : NumAnchors * 2u), 64));
	}

	// The candidates, a thread group each (laying out again, those of the sides touched). The facing layer's: its tiles traced, every address of
	// theirs.
	{
		const uint32 NumCandidates = Facing ? FacingTraced * FacingAddresses : In.NumAddresses;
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
		Params->LayoutNumAddresses = NumCandidates;
		const uint32 GroupsX = FMath::Clamp(NumCandidates, 1u, 65535u);
		Params->LayoutGroupsX = GroupsX;
		Params->LayoutSegmentCapacity = SegmentCapacity;
		Params->LayoutReservedCapacity = ReservedCapacity;
		Params->LayoutSizes0 = In.Sizes0;
		Params->LayoutSizes1 = In.Sizes1;
		Params->LayoutSizes2 = In.Sizes2;
		Params->LayoutFlags = FUintVector4(In.bFill ? 1u : 0u, In.bPlinth ? 1u : 0u, In.Terrain ? 1u : 0u, 0u);
		Params->LayoutKeptGrow = In.KeptGrow;
		Params->LayoutSeed = In.Seed;
		// CityEditGpu wave 11 L: how the plots' ids are made, their layer, the id cell the origin is in (a whole one, Origin being a whole number
		// of pages; within 2^30 either way, as the shader's cells), and how shallow a size painted leaves a plot.
		auto IdCell = [](double Cm) { return int32(FMath::Clamp(FMath::RoundToDouble(Cm / LotsIdCellCm), -1073741824.0, 1073741824.0)); };
		Params->LayoutIds = FIntVector4(In.bCentreIds ? 1 : 0, In.Interior ? 1 : 0, IdCell(In.Origin.X), IdCell(In.Origin.Y));
		Params->LayoutDepthFloor = In.DepthFloor;
		Params->LayoutSizedLeast = In.SizedLeast;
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
		// The interior layer's region: a candidate whose middle is off it is none.
		const FInteriorRegion* Region = In.Interior ? &In.Interior->Region : nullptr;
		const bool bRegion = Region && !Region->IsEmpty() && Region->Bits.Num() > 0;
		Params->LayoutRegionBits = CSCityLotsLayout_Upload(GraphBuilder, bRegion ? Region->Bits : TArray<uint32>(), TEXT("CSCityLotsLayout.RegionBits"));
		Params->LayoutRegionBox = bRegion ? FIntVector4(Region->First.X, Region->First.Y, Region->Size.X, Region->Size.Y) : FIntVector4(0, 0, 0, 0);
		Params->LayoutRegionInvCell = float(1.0 / InteriorRegionCellCm);
		Params->LayoutRegionOn = In.Interior ? 1u : 0u;
		Params->LayoutFacingTiles = FacingList;
		Params->LayoutFacingPerTile = FacingAddresses;
		Params->LayoutFacingAnchors = FacingAnchors;
		// CityEditGpu wave 13 C13: a street's roads from the road map (FLotsLayoutInputs::RoadMap; never the facing or the interior layer's), the
		// map in this frame and the network's table.
		const FLotsLayoutRoadMap* RoadMap = !Facing && !In.Interior ? In.RoadMap.Get() : nullptr;
		if (RoadMap)
		{
			CSRoad::SetRoadMapParameters(GraphBuilder, RoadMap->Map.Get(), In.Origin, Params->RoadMap);
			Params->LayoutRoadPrefabs = CSCityLotsLayout_Upload(GraphBuilder, RoadMap->Prefabs, TEXT("CSCityLotsLayout.RoadPrefabs"));
			Params->LayoutNumRoadPrefabs = uint32(RoadMap->Prefabs.Num());
		}
		FCSCityLotsLayoutCandidateCS::FPermutationDomain Permutation;
		Permutation.Set<FCSCityLotsLayoutCandidateCS::FFacingDim>(Facing != nullptr);
		Permutation.Set<FCSCityLotsLayoutCandidateCS::FRoadMapDim>(RoadMap != nullptr);
		TShaderMapRef<FCSCityLotsLayoutCandidateCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel), Permutation);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsLayout.Candidates (%u%s%s)", NumCandidates, Facing ? TEXT(", facing") : TEXT(""),
			RoadMap ? TEXT(", road map") : TEXT("")), Shader, Params, FIntVector(int32(GroupsX), int32(FMath::DivideAndRoundUp(NumCandidates, GroupsX)), 1));
	}

	// The give-way, a thread a candidate, the candidates binned by the box they keep rivals in (all of them: one that changed bears on those
	// round it). The facing layer's: the candidates of its tiles listed binned (those of the tiles round the traced ones' rivals among them), those
	// of its tiles traced and round them giving way.
	const uint32 GridItems = Facing ? uint32(FacingTiles.Num()) * FacingAddresses : In.NumAddresses;
	const int64 GridCells = Facing ? In.CandidateCells / int64(FMath::Max(In.NumAddresses, 1u)) * int64(GridItems) : In.CandidateCells;
	const uint32 NumResolved = Facing ? FacingResolved * FacingAddresses : In.NumAddresses;
	const FRDGBufferSRVRef CandidatesIn = GraphBuilder.CreateSRV(Candidates);
	const FCSCityLotsLayout_Grid CandidateGrid = CSCityLotsLayout_AddGrid(GraphBuilder, CandidatesIn, 2u, GridItems, In.RivalGrow, GridCells, Stats,
		TEXT("CSCityLotsLayout.CandidateCounts"), TEXT("CSCityLotsLayout.CandidateOffsets"), TEXT("CSCityLotsLayout.CandidateItems"), FacingList, FacingAddresses);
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
		Params->LayoutNumAddresses = NumResolved;
		Params->LayoutCandidateCapacity = CandidateGrid.Capacity;
		Params->LayoutSizes0 = In.Sizes0;
		Params->LayoutFlags = FUintVector4(In.bFill ? 1u : 0u, In.bVacancy ? 1u : 0u, bRelayout ? 1u : 0u, In.Interior ? 1u : 0u);
		Params->LayoutRivalGrow = In.RivalGrow;
		Params->LayoutSeedRaw = In.SeedRaw;
		Params->LayoutVacancy = In.Vacancy;
		Params->LayoutTileFrame = In.TileFrame;
		Params->LayoutTileOrigin = In.TileOrigin;
		Params->LayoutRowBase = Extra.RowBase;
		Params->LayoutFacingTiles = FacingList;
		Params->LayoutFacingPerTile = FacingAddresses;
		FCSCityLotsLayoutResolveCS::FPermutationDomain Permutation;
		Permutation.Set<FCSCityLotsLayoutResolveCS::FFacingDim>(Facing != nullptr);
		TShaderMapRef<FCSCityLotsLayoutResolveCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel), Permutation);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsLayout.Resolve (%u%s%s)", NumResolved, bRelayout ? TEXT(", again") : TEXT(""), Facing ? TEXT(", facing") : TEXT("")),
			Shader, Params, FComputeShaderUtils::GetGroupCountWrapped(int32(NumResolved), 64));
	}
	// Kept once the passes above have written them (RDG extracts only what a pass already produced).
	if (Resident && !bRelayout)
	{
		GraphBuilder.QueueBufferExtraction(Slots, &Resident->Slots);
		GraphBuilder.QueueBufferExtraction(Candidates, &Resident->Candidates);
		if (!bPart) GraphBuilder.QueueBufferExtraction(Out.Registry, &Resident->Registry);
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
