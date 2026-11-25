#include "CSCityBuildingPrint.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityGpuWrite.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "ShaderParameterStruct.h"

// A city building's fingerprint (CSCityBuildingPrint.h): a thread a candidate.
class FCSCityBuildingPrintCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityBuildingPrintCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityBuildingPrintCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PrintBoxes)
		SHADER_PARAMETER(uint32, PrintNumCandidates)
		SHADER_PARAMETER(float, PrintMaxSide)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldPages)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldStyles)
		SHADER_PARAMETER(FIntVector4, LotsFieldBox)
		SHADER_PARAMETER(uint32, LotsFieldOn)
		SHADER_PARAMETER(uint32, LotsFieldStylesOn)
		SHADER_PARAMETER(FIntPoint, LotsOriginFieldCell)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, PrintFingerprints)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FCSCityBuildingPrintCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityBuildingPrint.usf", "BuildingPrintCS", SF_Compute);

namespace CSCity
{
namespace
{
// Render thread, in a scan's graph: the candidates' fingerprints.
void CSCityBuildingPrint_AddPass(FRDGBuilder& GraphBuilder, const FBuildingPrintInputs& In, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers)
{
	const int32 Count = Candidates.Num();
	if (Count == 0) return;
	// The frame: the field's page (16 cells of 4 m) the box's middle is in, so that its coordinates stay small. A box that is not finite is
	// none; one past 10,000 km is held there, so that the pass's cells never come near an int's end (its loops would not).
	const bool bBox = In.Box.bIsValid && !In.Box.Min.ContainsNaN() && !In.Box.Max.ContainsNaN() && In.Box.Min.GetAbsMax() < 1e30 && In.Box.Max.GetAbsMax() < 1e30;
	const FVector2D Middle = bBox ? FVector2D(FMath::Clamp(In.Box.GetCenter().X, -1e9, 1e9), FMath::Clamp(In.Box.GetCenter().Y, -1e9, 1e9)) : FVector2D::ZeroVector;
	const FIntPoint OriginCell(FMath::FloorToInt32(Middle.X / 6400.0) * 16, FMath::FloorToInt32(Middle.Y / 6400.0) * 16);
	const FVector2D Origin = FVector2D(OriginCell) * 400.0;
	const FVector2D Min = bBox ? In.Box.Min - Origin : FVector2D::ZeroVector;
	const FVector2D Max = bBox ? In.Box.Max - Origin : FVector2D::ZeroVector;
	TArray<FVector4f> Boxes;
	Boxes.Init(FVector4f(float(Min.X), float(Min.Y), float(Max.X), float(Max.Y)), Count);
	FCSCityBuildingPrintCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityBuildingPrintCS::FParameters>();
	Params->PrintBoxes = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Boxes, TEXT("CSCityBuildingPrint.Boxes"), false, true).SRV;
	Params->PrintNumCandidates = uint32(Count);
	Params->PrintMaxSide = float(BuildingPrintMaxSide);
	const FFieldBinding Field = BindField(GraphBuilder, In.Field.Get());
	Params->LotsFieldTable = Field.Table;
	Params->LotsFieldPages = Field.Pages;
	Params->LotsFieldStyles = Field.Styles;
	Params->LotsFieldBox = Field.Box;
	Params->LotsFieldOn = Field.On;
	Params->LotsFieldStylesOn = Field.StylesOn;
	Params->LotsOriginFieldCell = OriginCell;
	Params->PrintFingerprints = Buffers.Fingerprints;
	TShaderMapRef<FCSCityBuildingPrintCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityBuildingPrint (%d)", Count), Shader, Params, FIntVector(FMath::DivideAndRoundUp(Count, 64), 1, 1));
}
}

TSharedRef<FGpuDirtyTable> MakeBuildingPrintTable()
{
	return MakeShared<FGpuDirtyTable>(1, TEXT("CSCity.BuildingPrint"));
}

void StartBuildingPrintScan(FGpuDirtyTable& Table, FBuildingPrintInputs&& In, TFunction<void(bool bChanged)> Landed)
{
	bool bFresh = false;
	const int32 Slot = Table.Acquire(FIntPoint::ZeroValue, bFresh);
	FGpuDirtyScanDesc Desc;
	FGpuDirtyCandidate& Candidate = Desc.Candidates.AddDefaulted_GetRef();
	Candidate.Slot = Slot;
	Candidate.bFresh = bFresh;
	Desc.AddPass = [In = MoveTemp(In)](FRDGBuilder& GraphBuilder, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers)
	{
		CSCityBuildingPrint_AddPass(GraphBuilder, In, Candidates, Buffers);
	};
	if (Landed) Desc.Landed = [Landed = MoveTemp(Landed)](FGpuDirtyResult&& Result) { Landed(!Result.bRead || Result.Dirty.Num() > 0); };
	StartGpuDirtyScan(Table, MoveTemp(Desc));
}
}
