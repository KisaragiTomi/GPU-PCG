#include "CSCityStreetLotsGpu.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityGpuWrite.h"
#include "CSRoadNet.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "ShaderParameterStruct.h"

// The passes of CSCityStreetLots.usf (CSCityStreetLotsGpu.h), each its own STREET_PASS.
#define CSCITYSTREET_SHADER_ENV(Pass) \
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); } \
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment) \
	{ \
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment); \
		OutEnvironment.SetDefine(TEXT("STREET_PASS"), Pass); \
	}

class FCSCityStreetSiteCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityStreetSiteCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityStreetSiteCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, StreetBase)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, StreetLayoutStats)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, StreetBands)
		SHADER_PARAMETER(uint32, StreetNumAddresses)
		SHADER_PARAMETER(uint32, StreetNumBands)
		SHADER_PARAMETER(uint32, StreetNumStats)
		SHADER_PARAMETER(uint32, StreetGroupsX)
		SHADER_PARAMETER(float, StreetMaxReach)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldPages)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldStyles)
		SHADER_PARAMETER(FIntVector4, LotsFieldBox)
		SHADER_PARAMETER(uint32, LotsFieldOn)
		SHADER_PARAMETER(uint32, LotsFieldStylesOn)
		SHADER_PARAMETER(FIntPoint, LotsOriginFieldCell)
		SHADER_PARAMETER_STRUCT_INCLUDE(CSCity::FSiteShaderParameters, Site)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, StreetOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, StreetTerms)
	END_SHADER_PARAMETER_STRUCT()

	CSCITYSTREET_SHADER_ENV(0)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityStreetSiteCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityStreetLots.usf", "StreetSiteCS", SF_Compute);

class FCSCityStreetPrintCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityStreetPrintCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityStreetPrintCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, StreetTermsIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, StreetOutIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, StreetInputs)
		SHADER_PARAMETER(uint32, StreetNumAddresses)
		SHADER_PARAMETER(uint32, StreetNumBands)
		SHADER_PARAMETER(uint32, StreetNumInputs)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, PrintFingerprints)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, PrintPayloads)
	END_SHADER_PARAMETER_STRUCT()

	CSCITYSTREET_SHADER_ENV(1)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityStreetPrintCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityStreetLots.usf", "StreetPrintCS", SF_Compute);

namespace CSCity
{
namespace
{
// The shader's: an address's rows read back (its base row and its site), its terms; the layout's counts' rows after the addresses.
constexpr uint32 CSCityStreetLots_OutStride = 9;
constexpr uint32 CSCityStreetLots_BaseWords = 32;
constexpr uint32 CSCityStreetLots_TermWords = 4;
constexpr uint32 CSCityStreetLots_StatRows = 4;
constexpr int32 CSCityStreetLots_Lanes = 3;
// How far from the frame's origin a box may reach, and a side (cm): the passes' loops over cells are bounded whatever a box holds.
constexpr double CSCityStreetLots_MaxReach = 10000000.0;

uint32 CSCityStreetLots_Addresses(const FStreetLotsRequest& Request)
{
	return FMath::Min(Request.Layout ? Request.Layout->NumAddresses : 0u, uint32(StreetMaxAddresses));
}

// Render thread, in the scan's graph: the layout, the sites and terms, the lanes; what is read back as the scan's Extra.
void CSCityStreetLots_AddPass(FRDGBuilder& GraphBuilder, const FStreetLotsRequest& Request, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers)
{
	if (Candidates.Num() == 0 || !Request.Layout) return;
	const FLotsLayoutInputs& In = *Request.Layout;
	const FLotsLayoutBuffers Layout = AddLotsLayoutPasses(GraphBuilder, In);
	const uint32 NumAddresses = CSCityStreetLots_Addresses(Request);
	const uint32 NumBands = FMath::Min(uint32(Request.Bands.Num()), uint32(StreetMaxBands));
	const uint32 NumInputs = FMath::Min(uint32(Request.Inputs.Num()), uint32(StreetMaxInputs));
	const uint32 Items = FMath::Max(NumAddresses + NumBands, 1u);
	const uint32 OutRows = NumAddresses * CSCityStreetLots_OutStride + CSCityStreetLots_StatRows;
	FRDGBufferDesc OutDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), OutRows);
	OutDesc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Out = GraphBuilder.CreateBuffer(OutDesc, TEXT("CSCityStreetLots.Out"));
	const FRDGBufferRef Terms = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Items * CSCityStreetLots_TermWords), TEXT("CSCityStreetLots.Terms"));
	// Never an empty buffer: a box of nothing, a row of nothing.
	static const TArray<FVector4f> NoBand = { FVector4f(0.0f, 0.0f, 0.0f, 0.0f) };
	static const TArray<FUintVector4> NoInput = { FUintVector4(0u, 0u, 0u, 0u) };
	const FIntPoint OriginFieldCell(FMath::RoundToInt32(In.Origin.X / 400.0), FMath::RoundToInt32(In.Origin.Y / 400.0));
	{
		FCSCityStreetSiteCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityStreetSiteCS::FParameters>();
		Params->StreetBase = GraphBuilder.CreateSRV(Layout.Base);
		Params->StreetLayoutStats = GraphBuilder.CreateSRV(Layout.Stats);
		Params->StreetBands = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, NumBands > 0 ? Request.Bands : NoBand, TEXT("CSCityStreetLots.Bands"), false, true).SRV;
		Params->StreetNumAddresses = NumAddresses;
		Params->StreetNumBands = NumBands;
		Params->StreetNumStats = uint32(ELotsLayoutStat::Num);
		const FIntVector Groups = FComputeShaderUtils::GetGroupCountWrapped(int32(Items), 64);
		Params->StreetGroupsX = uint32(Groups.X);
		Params->StreetMaxReach = float(CSCityStreetLots_MaxReach);
		const FFieldBinding Field = BindField(GraphBuilder, Request.Field.Get());
		Params->LotsFieldTable = Field.Table;
		Params->LotsFieldPages = Field.Pages;
		Params->LotsFieldStyles = Field.Styles;
		Params->LotsFieldBox = Field.Box;
		Params->LotsFieldOn = Field.On;
		Params->LotsFieldStylesOn = Field.StylesOn;
		Params->LotsOriginFieldCell = OriginFieldCell;
		SetSiteParameters(GraphBuilder, Request.Site, Params->Site);
		Params->StreetOut = GraphBuilder.CreateUAV(Out);
		Params->StreetTerms = GraphBuilder.CreateUAV(Terms);
		TShaderMapRef<FCSCityStreetSiteCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityStreetLots.Site (%u)", NumAddresses), Shader, Params, Groups);
	}
	{
		FCSCityStreetPrintCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityStreetPrintCS::FParameters>();
		Params->StreetTermsIn = GraphBuilder.CreateSRV(Terms);
		Params->StreetOutIn = GraphBuilder.CreateSRV(Out);
		Params->StreetInputs = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, NumInputs > 0 ? Request.Inputs : NoInput, TEXT("CSCityStreetLots.Inputs"), false, true).SRV;
		Params->StreetNumAddresses = NumAddresses;
		Params->StreetNumBands = NumBands;
		Params->StreetNumInputs = NumInputs;
		Params->PrintFingerprints = Buffers.Fingerprints;
		Params->PrintPayloads = Buffers.Payloads;
		TShaderMapRef<FCSCityStreetPrintCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityStreetLots.Print"), Shader, Params, FIntVector(1, 1, 1));
	}
	if (Buffers.ExtraOut) *Buffers.ExtraOut = Out;
	if (Buffers.ExtraWordsOut) *Buffers.ExtraWordsOut = OutRows * 4u;
}

// What came back: the lanes changed, the counts, and the plots from the rows read back.
FStreetLotsResult CSCityStreetLots_Result(const FStreetLotsRequest& Request, const FGpuDirtyResult& Result)
{
	FStreetLotsResult Out;
	Out.bRead = Result.bRead;
	Out.Mask = Result.bRead ? 0u : StreetLanes;
	for (const FGpuDirtyEntry& Entry : Result.Dirty) if (Entry.Candidate == 0) Out.Mask |= Entry.Mask & StreetLanes;
	const uint32 NumAddresses = CSCityStreetLots_Addresses(Request);
	const uint32 Words = (NumAddresses * CSCityStreetLots_OutStride + CSCityStreetLots_StatRows) * 4u;
	Out.bPlotsRead = Result.bExtraRead && uint32(Result.Extra.Num()) >= Words;
	if (!Out.bPlotsRead) return Out;
	const uint32* Rows = Result.Extra.GetData();
	const FVector2D Origin = Request.Layout->Origin;
	// An address's slot: one anchor's, its right side's room of slots first, then its left side's (CSCityLotsLayout.usf's LayoutSlotsCS).
	const uint32 Room = Request.Layout->NumAnchors == 1 ? Request.Layout->NumAddresses / 2u : 0u;
	int32 Untold = 0;
	for (uint32 A = 0; A < NumAddresses; A++)
	{
		const uint32* Row = Rows + A * CSCityStreetLots_OutStride * 4u;
		FLot Lot;
		if (!LotFromBaseRow(Row, Origin, Lot)) continue;
		const uint32 Site = Row[CSCityStreetLots_BaseWords];
		if (Site != 1u && Site != 2u)
		{
			Out.SiteLeftOut++;
			continue;
		}
		FStreetPlot& Plot = Out.Plots.AddDefaulted_GetRef();
		Plot.Lot = MoveTemp(Lot);
		Plot.Site = Site == 2u ? ELotSite::Terrace : ELotSite::Ground;
		float Top = 0.0f;
		FMemory::Memcpy(&Top, &Row[CSCityStreetLots_BaseWords + 1u], sizeof(Top));
		Plot.Top = Site == 2u ? double(Top) : 0.0;
		const bool bRight = A < Room;
		const int32 Slot = int32(bRight ? A : A - Room);
		if (Room > 0u && A < 2u * Room && LotId(Request.AnchorId, Slot, bRight) == Plot.Lot.Id)
		{
			Plot.bRight = bRight;
			Plot.Slot = Slot;
		}
		else Untold++;
	}
	if (Untold > 0) UE_LOG(LogCSRoadNet, Warning, TEXT("CSCity street: %d plots whose id is not their address's (LotId): no slot for their Overrides"), Untold);
	Out.Plots.Sort([](const FStreetPlot& A, const FStreetPlot& B) { return A.Lot.Id < B.Lot.Id; });
	const uint32* Counts = Rows + NumAddresses * CSCityStreetLots_OutStride * 4u;
	for (int32 I = 0; I < int32(ELotsLayoutStat::Num); I++) Out.Stats.Counts[I] = Counts[I];
	Out.Stats.Counts[uint8(ELotsLayoutStat::Cut)] += Request.Layout->Cut;
	return Out;
}
}

TSharedRef<FGpuDirtyTable> MakeStreetLotsTable()
{
	return MakeShared<FGpuDirtyTable>(CSCityStreetLots_Lanes, TEXT("CSCity.StreetLots"));
}

void StartStreetLotsScan(FGpuDirtyTable& Table, FStreetLotsRequest&& Request, TFunction<void(FStreetLotsResult&&)> Landed)
{
	bool bFresh = false;
	const int32 Slot = Table.Acquire(FIntPoint::ZeroValue, bFresh);
	FGpuDirtyScanDesc Desc;
	FGpuDirtyCandidate& Candidate = Desc.Candidates.AddDefaulted_GetRef();
	Candidate.Slot = Slot;
	Candidate.bFresh = bFresh;
	const TSharedRef<FStreetLotsRequest> Shared = MakeShared<FStreetLotsRequest>(MoveTemp(Request));
	Desc.AddPass = [Shared](FRDGBuilder& GraphBuilder, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers)
	{
		CSCityStreetLots_AddPass(GraphBuilder, *Shared, Candidates, Buffers);
	};
	Desc.Landed = [Shared, Landed = MoveTemp(Landed)](FGpuDirtyResult&& Result)
	{
		if (Landed) Landed(CSCityStreetLots_Result(*Shared, Result));
	};
	StartGpuDirtyScan(Table, MoveTemp(Desc));
}
}
