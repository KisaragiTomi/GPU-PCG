#include "CSCityStreetLotsGpu.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityFieldBuildingMaps.h"
#include "CSCityGpuWrite.h"
#include "CSRoadMapGpu.h"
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

// CityEditGpu wave 13 C13: 1 with a band's roads (air blocks and a road map: FStreetLotsRequest::AirRoads), each address's and band's terms
// then two words more; the print pass takes the same, to read them.
class FCSCityStreetAirRoadsDim : SHADER_PERMUTATION_BOOL("STREET_AIR_ROADS");

class FCSCityStreetSiteCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityStreetSiteCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityStreetSiteCS, FGlobalShader);

	using FPermutationDomain = TShaderPermutationDomain<FCSCityStreetAirRoadsDim>;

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
		// CityEditGpu wave 13 S: FCSCityStreetMapsCS's verdicts (all 0 with no maps).
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, StreetMapsIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, StreetOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, StreetTerms)
		// CityEditGpu wave 13 C13 (STREET_AIR_ROADS 1): the road map in the street's frame, each prefab's half width by the map's id (FLotsRoadSource's
		// z), how many there are and the widest, the street's own road (its air blocks' group) and JunctionMargin. Not bound for the 0 one.
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSRoadMapParameters, RoadMap)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, StreetAirClearance)
		SHADER_PARAMETER(uint32, StreetAirNumClearance)
		SHADER_PARAMETER(float, StreetAirHalfMax)
		SHADER_PARAMETER(FUintVector2, StreetAirGroup)
		SHADER_PARAMETER(float, StreetAirMargin)
	END_SHADER_PARAMETER_STRUCT()

	CSCITYSTREET_SHADER_ENV(0)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityStreetSiteCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityStreetLots.usf", "StreetSiteCS", SF_Compute);

class FCSCityStreetPrintCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityStreetPrintCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityStreetPrintCS, FGlobalShader);

	using FPermutationDomain = TShaderPermutationDomain<FCSCityStreetAirRoadsDim>;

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

// CityEditGpu wave 13 S: the building maps' verdict on each address's plot, a group (of one thread) an address, before the site pass.
class FCSCityStreetMapsCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityStreetMapsCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityStreetMapsCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, StreetBase)
		SHADER_PARAMETER(uint32, StreetNumAddresses)
		SHADER_PARAMETER(uint32, StreetGroupsX)
		SHADER_PARAMETER(float, StreetMaxReach)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsBuildingTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsBuildingCells)
		SHADER_PARAMETER(FIntVector4, LotsBuildingBox)
		SHADER_PARAMETER(uint32, LotsBuildingOn)
		SHADER_PARAMETER(FIntPoint, LotsBuildingOriginCell)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, StreetMapsOut)
	END_SHADER_PARAMETER_STRUCT()

	CSCITYSTREET_SHADER_ENV(2)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityStreetMapsCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityStreetLots.usf", "StreetMapsCS", SF_Compute);

namespace CSCity
{
namespace
{
// The shader's: an address's rows read back (its base row, then its site, its site's top and its verdict), its terms (two words a lane but
// the inputs'; CityEditGpu wave 13 C13, STREET_AIR_ROADS 1: the inputs' two as well, a band's roads); the layout's counts' rows after the
// addresses.
constexpr uint32 CSCityStreetLots_OutStride = 9;
constexpr uint32 CSCityStreetLots_BaseWords = 32;
constexpr uint32 CSCityStreetLots_TermWords = 6;
constexpr uint32 CSCityStreetLots_AirRoadTermWords = 8;
constexpr uint32 CSCityStreetLots_StatRows = 4;
constexpr int32 CSCityStreetLots_Lanes = 4;
// A verdict (CSCityStreetLots.usf's STREET_VERDICT_NO_BUILD): the storeys painted in its low byte, this bit for no-build.
constexpr uint32 CSCityStreetLots_NoBuild = 0x100u;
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
	// CityEditGpu wave 13 C13: the bands' roads, with air blocks (bands) and a road map (STREET_AIR_ROADS 1 for both passes).
	const bool bAirRoads = Request.AirRoads.IsValid() && NumBands > 0;
	const uint32 TermWords = bAirRoads ? CSCityStreetLots_AirRoadTermWords : CSCityStreetLots_TermWords;
	const uint32 OutRows = NumAddresses * CSCityStreetLots_OutStride + CSCityStreetLots_StatRows;
	FRDGBufferDesc OutDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), OutRows);
	OutDesc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Out = GraphBuilder.CreateBuffer(OutDesc, TEXT("CSCityStreetLots.Out"));
	const FRDGBufferRef Terms = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Items * TermWords), TEXT("CSCityStreetLots.Terms"));
	// Never an empty buffer: a box of nothing, a row of nothing.
	static const TArray<FVector4f> NoBand = { FVector4f(0.0f, 0.0f, 0.0f, 0.0f) };
	static const TArray<FUintVector4> NoInput = { FUintVector4(0u, 0u, 0u, 0u) };
	const FIntPoint OriginFieldCell(FMath::RoundToInt32(In.Origin.X / 400.0), FMath::RoundToInt32(In.Origin.Y / 400.0));
	// CityEditGpu wave 13 S: the building maps' verdict on each address (their cells are the field's 4 m ones, framed the same), which the site
	// pass takes for the plots built on; with no maps or no address, every verdict 0, cleared.
	const FRDGBufferRef Verdicts = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), FMath::Max(NumAddresses, 1u)), TEXT("CSCityStreetLots.Maps"));
	if (Request.Maps && NumAddresses > 0)
	{
		FCSCityStreetMapsCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityStreetMapsCS::FParameters>();
		Params->StreetBase = GraphBuilder.CreateSRV(Layout.Base);
		Params->StreetNumAddresses = NumAddresses;
		const FIntVector Groups = FComputeShaderUtils::GetGroupCountWrapped(int32(NumAddresses));
		Params->StreetGroupsX = uint32(Groups.X);
		Params->StreetMaxReach = float(CSCityStreetLots_MaxReach);
		const FBuildingMapsBinding Maps = BindBuildingMaps(GraphBuilder, Request.Maps.Get());
		Params->LotsBuildingTable = Maps.Table;
		Params->LotsBuildingCells = Maps.Cells;
		Params->LotsBuildingBox = Maps.Box;
		Params->LotsBuildingOn = Maps.On;
		Params->LotsBuildingOriginCell = OriginFieldCell;
		Params->StreetMapsOut = GraphBuilder.CreateUAV(Verdicts);
		TShaderMapRef<FCSCityStreetMapsCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityStreetLots.Maps (%u)", NumAddresses), Shader, Params, Groups);
	}
	else AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Verdicts), 0u);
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
		Params->StreetMapsIn = GraphBuilder.CreateSRV(Verdicts);
		Params->StreetOut = GraphBuilder.CreateUAV(Out);
		Params->StreetTerms = GraphBuilder.CreateUAV(Terms);
		if (bAirRoads)
		{
			const FLotsLayoutRoadMap& Roads = *Request.AirRoads;
			CSRoad::SetRoadMapParameters(GraphBuilder, Roads.Map.Get(), In.Origin, Params->RoadMap);
			float HalfMax = 0.0f;
			for (const FVector4f& Clear : Roads.Clearance) HalfMax = FMath::Max(HalfMax, Clear.Z);
			static const TArray<FVector4f> NoClearance = { FVector4f(0.0f, 0.0f, 0.0f, 0.0f) };
			Params->StreetAirClearance = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Roads.Clearance.Num() > 0 ? Roads.Clearance : NoClearance,
				TEXT("CSCityStreetLots.AirClearance"), false, true).SRV;
			Params->StreetAirNumClearance = uint32(Roads.Clearance.Num());
			Params->StreetAirHalfMax = HalfMax;
			Params->StreetAirGroup = FUintVector2(uint32(Request.AirGroup), uint32(Request.AirGroup >> 32));
			Params->StreetAirMargin = float(Request.AirMargin);
		}
		FCSCityStreetSiteCS::FPermutationDomain Permutation;
		Permutation.Set<FCSCityStreetAirRoadsDim>(bAirRoads);
		TShaderMapRef<FCSCityStreetSiteCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel), Permutation);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityStreetLots.Site (%u%s)", NumAddresses, bAirRoads ? TEXT(", air roads") : TEXT("")), Shader, Params, Groups);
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
		FCSCityStreetPrintCS::FPermutationDomain Permutation;
		Permutation.Set<FCSCityStreetAirRoadsDim>(bAirRoads);
		TShaderMapRef<FCSCityStreetPrintCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel), Permutation);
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
		const uint32 Verdict = Row[CSCityStreetLots_BaseWords + 2u];
		Plot.PaintedStoreys = int32(Verdict & 255u);
		Plot.bNoBuild = (Verdict & CSCityStreetLots_NoBuild) != 0u;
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
