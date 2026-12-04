#include "CSCityGroundFingerprint.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityFieldProps.h"
#include "CSCityGpuWrite.h"
#include "CSCityGround.h"
#include "CSCityGroundResident.h"
#include "CSCityGroundRoads.h"
#include "CSCityTerraceGpu.h"
#include "CSRoadMapGpu.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "ShaderParameterStruct.h"

#include <atomic>

// A ground tile's fingerprints (CSCityGroundFingerprint.h): a thread group a candidate.
class FCSCityGroundFingerprintCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundFingerprintCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundFingerprintCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FpCandidates)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FpSlices)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FpData0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FpData1)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FpData2)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FpData3)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FpData4)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FpEntries0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FpEntries1)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FpEntries2)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FpEntries3)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FpEntries4)
		SHADER_PARAMETER(FUintVector4, FpStrides)
		SHADER_PARAMETER(uint32, FpStride4)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FpTerraceTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FpTerracePool)
		SHADER_PARAMETER(FIntVector4, FpTerracePages)
		SHADER_PARAMETER(uint32, FpTerraceOn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FpFieldTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FpFieldStyles)
		SHADER_PARAMETER(FIntVector4, FpFieldBox)
		SHADER_PARAMETER(uint32, FpFieldOn)
		SHADER_PARAMETER(uint32, FpFieldStylesOn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FpPropTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FpPropCells)
		SHADER_PARAMETER(FIntVector4, FpPropBox)
		SHADER_PARAMETER(uint32, FpPropOn)
		SHADER_PARAMETER(int32, FpTileCm)
		SHADER_PARAMETER(int32, FpWindowMargin)
		SHADER_PARAMETER(int32, FpPropReach)
		SHADER_PARAMETER(FUintVector4, FpSeeds)
		SHADER_PARAMETER(uint32, FpNumCandidates)
		SHADER_PARAMETER(uint32, FpGroupsX)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, FpFingerprints)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, FpPayloads)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FpRoadPrints)
		SHADER_PARAMETER(uint32, FpRoadsOn)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundFingerprintCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundFingerprint.usf", "GroundFingerprintCS", SF_Compute);

namespace CSCity
{
void GroundTileWindow(const FIntPoint& Key, double TileCm, FIntPoint& OutFirst, FIntPoint& OutSize)
{
	// As the shader works it out, in whole cm: the tile's box and the margin round it, the cells its corners are in.
	const FVector2D Min = FVector2D(Key) * TileCm - FVector2D(GroundTileMargin);
	const FVector2D Max = FVector2D(Key + FIntPoint(1, 1)) * TileCm + FVector2D(GroundTileMargin);
	OutFirst = FIntPoint(FMath::FloorToInt32(Min.X / TerraceCellCm), FMath::FloorToInt32(Min.Y / TerraceCellCm));
	const FIntPoint Last(FMath::FloorToInt32(Max.X / TerraceCellCm), FMath::FloorToInt32(Max.Y / TerraceCellCm));
	OutSize = Last - OutFirst + FIntPoint(1, 1);
}

void AddGroundFingerprintPass(FRDGBuilder& GraphBuilder, const FGroundFingerprintInputs& In, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers)
{
	const int32 Count = Candidates.Num();
	if (Count == 0) return;
	FCSCityGroundFingerprintCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGroundFingerprintCS::FParameters>();
	Params->FpCandidates = Buffers.Candidates;
	// Each kind's set as it stands on the render thread; a kind with none (or one read before its upload ran) has nothing in any tile.
	static const TArray<FUintVector4> NoData = { FUintVector4(0u, 0u, 0u, 0u) };
	static const TArray<uint32> NoEntries = { 0u };
	FRDGBufferSRVRef* Data[GroundInputKinds] = { &Params->FpData0, &Params->FpData1, &Params->FpData2, &Params->FpData3, &Params->FpData4 };
	FRDGBufferSRVRef* Entries[GroundInputKinds] = { &Params->FpEntries0, &Params->FpEntries1, &Params->FpEntries2, &Params->FpEntries3, &Params->FpEntries4 };
	const FGroundInputSet* Sets[GroundInputKinds] = {};
	for (int32 Kind = 0; Kind < GroundInputKinds; Kind++)
	{
		// CityEditGpu C3 (P2): with the road map the roads are its rows (FpRoadPrints below), not the sets'.
		const bool bRoads = In.bRoadMap && (EGroundInput(Kind) == EGroundInput::Surfaces || EGroundInput(Kind) == EGroundInput::Borders);
		const FGroundInputSet* Set = In.Inputs && !bRoads ? In.Inputs->Set(EGroundInput(Kind)) : nullptr;
		if (Set && Set->Gpu->Data.IsValid() && Set->Gpu->Entries.IsValid())
		{
			Sets[Kind] = Set;
			*Data[Kind] = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Set->Gpu->Data, TEXT("CSCityGroundFingerprint.Data")));
			*Entries[Kind] = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Set->Gpu->Entries, TEXT("CSCityGroundFingerprint.Entries")));
			continue;
		}
		ensureMsgf(!Set, TEXT("CSCityGroundFingerprint: a set read before its upload ran"));
		*Data[Kind] = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, NoData, TEXT("CSCityGroundFingerprint.NoData"), false, true).SRV;
		*Entries[Kind] = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, NoEntries, TEXT("CSCityGroundFingerprint.NoEntries"), false, true).SRV;
	}
	// Each candidate's slices of them, two kinds a uint4 (their index is only read once made).
	TArray<FUintVector4> Slices;
	Slices.SetNumZeroed(Count * 3);
	for (int32 C = 0; C < Count; C++)
	{
		for (int32 Kind = 0; Kind < GroundInputKinds; Kind++)
		{
			const FGroundInputSlice Slice = Sets[Kind] ? Sets[Kind]->Slice(Candidates[C].Key) : FGroundInputSlice();
			FUintVector4& Row = Slices[C * 3 + Kind / 2];
			if (Kind & 1)
			{
				Row.Z = Slice.First;
				Row.W = Slice.Count;
			}
			else
			{
				Row.X = Slice.First;
				Row.Y = Slice.Count;
			}
		}
	}
	Params->FpSlices = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Slices, TEXT("CSCityGroundFingerprint.Slices"), false, true).SRV;
	auto Stride = [](EGroundInput Kind) { return 1u + GroundInputConsts(Kind); };
	Params->FpStrides = FUintVector4(Stride(EGroundInput::Surfaces), Stride(EGroundInput::Borders), Stride(EGroundInput::Lots), Stride(EGroundInput::TerraceEdges));
	Params->FpStride4 = Stride(EGroundInput::Paths);
	const FTerraceBinding Terraces = BindTerraces(GraphBuilder, In.Terraces.Get());
	Params->FpTerraceTable = Terraces.Table;
	Params->FpTerracePool = Terraces.Pool;
	Params->FpTerracePages = Terraces.Pages;
	Params->FpTerraceOn = In.Terraces ? 1u : 0u;
	const FFieldBinding Field = BindField(GraphBuilder, In.Field.Get());
	Params->FpFieldTable = Field.Table;
	Params->FpFieldStyles = Field.Styles;
	Params->FpFieldBox = Field.Box;
	Params->FpFieldOn = Field.On;
	Params->FpFieldStylesOn = Field.StylesOn;
	const FPropFieldBinding Props = BindPropField(GraphBuilder, In.PropField.Get());
	Params->FpPropTable = Props.Table;
	Params->FpPropCells = Props.Cells;
	Params->FpPropBox = Props.Box;
	Params->FpPropOn = Props.On;
	Params->FpTileCm = FMath::RoundToInt32(In.TileCm);
	Params->FpWindowMargin = FMath::RoundToInt32(GroundTileMargin);
	Params->FpPropReach = FMath::CeilToInt32(In.PropReach);
	Params->FpSeeds = FUintVector4(uint32(In.GroundSeed), uint32(In.GroundSeed >> 32), uint32(In.PropSeed), uint32(In.PropSeed >> 32));
	Params->FpNumCandidates = uint32(Count);
	// A group a candidate, in rows of at most 65535.
	const int32 GroupsX = FMath::Min(Count, 65535);
	Params->FpGroupsX = uint32(GroupsX);
	Params->FpFingerprints = Buffers.Fingerprints;
	Params->FpPayloads = Buffers.Payloads;
	// CityEditGpu C3 (P2): each candidate's road rows as its write makes them from the map (where it sits in the map's frame, as
	// FGroundGpuInputs::MakeRoadRows has it), hashed in a pass before; a scan's number, for tiles with more roads than their rows take.
	if (In.bRoadMap)
	{
		const FVector2D MapOrigin = In.RoadMap ? In.RoadMap->Origin : FVector2D::ZeroVector;
		TArray<FVector4f> Tiles;
		Tiles.SetNumUninitialized(Count);
		for (int32 C = 0; C < Count; C++) Tiles[C] = GroundRoadTile(GroundTileMiddle(Candidates[C].Key, In.TileCm), In.TileCm, MapOrigin);
		static std::atomic<uint32> Scans { 0u };
		Params->FpRoadPrints = GraphBuilder.CreateSRV(AddGroundRoadHashPass(GraphBuilder, In.RoadMap.Get(), Tiles, Scans.fetch_add(1u, std::memory_order_relaxed) + 1u));
		Params->FpRoadsOn = 1u;
	}
	else
	{
		static const TArray<uint32> NoPrints = { 0u, 0u, 0u, 0u };
		Params->FpRoadPrints = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, NoPrints, TEXT("CSCityGroundFingerprint.NoRoadPrints"), false, true).SRV;
		Params->FpRoadsOn = 0u;
	}
	TShaderMapRef<FCSCityGroundFingerprintCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGround.Fingerprint (%d tiles)", Count), Shader, Params, FIntVector(GroupsX, FMath::DivideAndRoundUp(Count, GroupsX), 1));
}
}
