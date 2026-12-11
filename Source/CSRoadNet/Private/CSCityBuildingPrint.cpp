#include "CSCityBuildingPrint.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityFieldActor.h"
#include "CSCityGpuWrite.h"
#include "CSCitySiteGpu.h"
#include "CSMeshWrite.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "ShaderParameterStruct.h"

// A city building's fingerprint and site (CSCityBuildingPrint.h): a group a candidate.
class FCSCityBuildingPrintCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityBuildingPrintCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityBuildingPrintCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PrintBoxes)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint2>, PrintHulls)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float2>, PrintCorners)
		SHADER_PARAMETER(uint32, PrintNumCandidates)
		SHADER_PARAMETER(float, PrintMaxSide)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldPages)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldStyles)
		SHADER_PARAMETER(FIntVector4, LotsFieldBox)
		SHADER_PARAMETER(uint32, LotsFieldOn)
		SHADER_PARAMETER(uint32, LotsFieldStylesOn)
		SHADER_PARAMETER(FIntPoint, LotsOriginFieldCell)
		SHADER_PARAMETER_STRUCT_INCLUDE(CSCity::FSiteShaderParameters, Site)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, PrintFingerprints)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, PrintPayloads)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FCSCityBuildingPrintCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityBuildingPrint.usf", "BuildingPrintCS", SF_Compute);

namespace CSCity
{
namespace
{
// The shader's lanes; its candidates a dispatch at most (a group each).
constexpr int32 CSCityBuildingPrint_Lanes = 2;
constexpr int32 CSCityBuildingPrint_MaxCandidates = 65535;

// What a scan's pass reads, made on the game thread: the frame (OriginCell: the field's page the hulls' middle is in, so that coordinates
// stay small), each candidate's hull's box and corners relative to it (then its second outline's, where it has one: Hulls' high half), the
// field's copy, the paths and terraces about them.
struct FCSCityBuildingPrint_Inputs
{
	TSharedPtr<FFacadeFieldGpu> Field;
	FIntPoint OriginCell = FIntPoint::ZeroValue;
	TArray<FVector4f> Boxes;
	TArray<FUintVector2> Hulls;
	TArray<FVector2f> Corners;
	FSiteGpuInputs Site;
};

bool CSCityBuildingPrint_Sound(const FVector2D& Point)
{
	return !Point.ContainsNaN() && Point.GetAbsMax() < 1e30;
}

// Past the corners the rule reads, its box: more ground than it takes, never less.
TArray<FVector2D> CSCityBuildingPrint_Corners(const TArray<FVector2D>& Outline)
{
	if (Outline.Num() <= SiteMaxCorners) return Outline;
	const FBox2D Box(Outline);
	return { Box.Min, FVector2D(Box.Max.X, Box.Min.Y), Box.Max, FVector2D(Box.Min.X, Box.Max.Y) };
}

// Seconds: each candidate's outline the paths are kept off in its hull's stead, by index (none, or fewer than three corners: its hull).
TSharedRef<FCSCityBuildingPrint_Inputs> CSCityBuildingPrint_MakeInputs(const UWorld* World, TConstArrayView<TArray<FVector2D>> Hulls,
	TConstArrayView<TArray<FVector2D>> Seconds = {})
{
	const TSharedRef<FCSCityBuildingPrint_Inputs> In = MakeShared<FCSCityBuildingPrint_Inputs>();
	// A box that is not finite is none; one past 10,000 km is held there, so that the pass's cells never come near an int's end (its loops
	// would not).
	FBox2D All(ForceInit);
	for (const TArray<FVector2D>& Hull : Hulls) for (const FVector2D& Corner : Hull) if (CSCityBuildingPrint_Sound(Corner)) All += Corner;
	for (const TArray<FVector2D>& Second : Seconds) for (const FVector2D& Corner : Second) if (CSCityBuildingPrint_Sound(Corner)) All += Corner;
	const FVector2D Middle = All.bIsValid ? FVector2D(FMath::Clamp(All.GetCenter().X, -1e9, 1e9), FMath::Clamp(All.GetCenter().Y, -1e9, 1e9)) : FVector2D::ZeroVector;
	In->OriginCell = FIntPoint(FMath::FloorToInt32(Middle.X / 6400.0) * 16, FMath::FloorToInt32(Middle.Y / 6400.0) * 16);
	const FVector2D Origin = FVector2D(In->OriginCell) * 400.0;
	for (int32 Index = 0; Index < Hulls.Num(); Index++)
	{
		const TArray<FVector2D> Corners = CSCityBuildingPrint_Corners(Hulls[Index]);
		const TArray<FVector2D> Second = Seconds.IsValidIndex(Index) && Seconds[Index].Num() >= 3 ? CSCityBuildingPrint_Corners(Seconds[Index]) : TArray<FVector2D>();
		bool bSound = Corners.Num() > 0;
		for (const FVector2D& Corner : Corners) bSound = bSound && CSCityBuildingPrint_Sound(Corner);
		const FBox2D Box = bSound ? FBox2D(Corners) : FBox2D(ForceInit);
		const FVector2D Min = bSound ? Box.Min - Origin : FVector2D::ZeroVector;
		const FVector2D Max = bSound ? Box.Max - Origin : FVector2D::ZeroVector;
		In->Boxes.Add(FVector4f(float(Min.X), float(Min.Y), float(Max.X), float(Max.Y)));
		In->Hulls.Add(FUintVector2(uint32(In->Corners.Num()), uint32(Corners.Num()) | (uint32(Second.Num()) << 16)));
		// A corner that is not finite goes as it is: the pass finds it so and does not build the hull.
		for (const FVector2D& Corner : Corners) In->Corners.Add(FVector2f(Corner - Origin));
		for (const FVector2D& Corner : Second) In->Corners.Add(FVector2f(Corner - Origin));
	}
	const ACSCityFieldActor* Field = World ? ACSCityFieldActor::Find(World) : nullptr;
	In->Field = Field ? Field->GpuField() : nullptr;
	In->Site = GatherSiteInputs(World, Origin, All);
	return In;
}

// Render thread, in a scan's graph: the candidates' fingerprints and sites.
void CSCityBuildingPrint_AddPass(FRDGBuilder& GraphBuilder, const FCSCityBuildingPrint_Inputs& In, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers)
{
	const int32 Count = FMath::Min3(Candidates.Num(), In.Hulls.Num(), CSCityBuildingPrint_MaxCandidates);
	if (Count == 0) return;
	// Never an empty buffer: a corner of nothing where no hull has any.
	static const TArray<FVector2f> NoCorner = { FVector2f::ZeroVector };
	FCSCityBuildingPrintCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityBuildingPrintCS::FParameters>();
	Params->PrintBoxes = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, In.Boxes, TEXT("CSCityBuildingPrint.Boxes"), false, true).SRV;
	Params->PrintHulls = CSHelper::CreateUploadedStructuredBuffer<FUintVector2>(GraphBuilder, In.Hulls, TEXT("CSCityBuildingPrint.Hulls"), false, true).SRV;
	Params->PrintCorners = CSHelper::CreateUploadedStructuredBuffer<FVector2f>(GraphBuilder, In.Corners.Num() > 0 ? In.Corners : NoCorner, TEXT("CSCityBuildingPrint.Corners"), false, true).SRV;
	Params->PrintNumCandidates = uint32(Count);
	Params->PrintMaxSide = float(BuildingPrintMaxSide);
	const FFieldBinding Field = BindField(GraphBuilder, In.Field.Get());
	Params->LotsFieldTable = Field.Table;
	Params->LotsFieldPages = Field.Pages;
	Params->LotsFieldStyles = Field.Styles;
	Params->LotsFieldBox = Field.Box;
	Params->LotsFieldOn = Field.On;
	Params->LotsFieldStylesOn = Field.StylesOn;
	Params->LotsOriginFieldCell = In.OriginCell;
	SetSiteParameters(GraphBuilder, In.Site, Params->Site);
	Params->PrintFingerprints = Buffers.Fingerprints;
	Params->PrintPayloads = Buffers.Payloads;
	TShaderMapRef<FCSCityBuildingPrintCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityBuildingPrint (%d)", Count), Shader, Params, FIntVector(Count, 1, 1));
}

// Candidate's part of what a scan came to. The list holds only the candidates that changed, each with its payload, the site the pass wrote
// (0 not built, 1 the ground, 2 a terrace; the top's bits).
FBuildingPrintResult CSCityBuildingPrint_Result(const FGpuDirtyResult& Result, int32 Candidate)
{
	FBuildingPrintResult Out;
	Out.bRead = Result.bRead;
	Out.bChanged = !Result.bRead;
	for (const FGpuDirtyEntry& Entry : Result.Dirty)
	{
		if (Entry.Candidate != Candidate) continue;
		Out.bChanged = true;
		if (!Result.bRead) break;
		Out.bSite = true;
		Out.Site = Entry.Payload.X == 2u ? ELotSite::Terrace : Entry.Payload.X == 1u ? ELotSite::Ground : ELotSite::None;
		float Top = 0.0f;
		FMemory::Memcpy(&Top, &Entry.Payload.Y, sizeof(Top));
		Out.Top = Out.Site == ELotSite::Terrace ? double(Top) : 0.0;
		break;
	}
	return Out;
}
}

TSharedRef<FGpuDirtyTable> MakeBuildingPrintTable()
{
	return MakeShared<FGpuDirtyTable>(CSCityBuildingPrint_Lanes, TEXT("CSCity.BuildingPrint"));
}

void StartBuildingPrintScan(FGpuDirtyTable& Table, const UWorld* World, const TArray<FVector2D>& Hull, TFunction<void(const FBuildingPrintResult&)> Landed,
	const TArray<FVector2D>& Second)
{
	bool bFresh = false;
	const int32 Slot = Table.Acquire(FIntPoint::ZeroValue, bFresh);
	FGpuDirtyScanDesc Desc;
	FGpuDirtyCandidate& Candidate = Desc.Candidates.AddDefaulted_GetRef();
	Candidate.Slot = Slot;
	Candidate.bFresh = bFresh;
	const TSharedRef<FCSCityBuildingPrint_Inputs> In = CSCityBuildingPrint_MakeInputs(World, MakeArrayView(&Hull, 1), MakeArrayView(&Second, 1));
	Desc.AddPass = [In](FRDGBuilder& GraphBuilder, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers)
	{
		CSCityBuildingPrint_AddPass(GraphBuilder, *In, Candidates, Buffers);
	};
	if (Landed) Desc.Landed = [Landed = MoveTemp(Landed)](FGpuDirtyResult&& Result) { Landed(CSCityBuildingPrint_Result(Result, 0)); };
	StartGpuDirtyScan(Table, MoveTemp(Desc));
}

void StartBuildingPrintScans(FGpuDirtyTable& Table, const UWorld* World, TConstArrayView<FIntPoint> Keys, TConstArrayView<TArray<FVector2D>> Hulls,
	TFunction<void(TConstArrayView<FIntPoint>, TArray<FBuildingPrintResult>&&)> Landed, TConstArrayView<TArray<FVector2D>> Seconds)
{
	const int32 Count = FMath::Min(Keys.Num(), Hulls.Num());
	for (int32 First = 0; First < Count; First += BuildingPrintMaxBatch)
	{
		const int32 Num = FMath::Min(BuildingPrintMaxBatch, Count - First);
		FGpuDirtyScanDesc Desc;
		TArray<FIntPoint> Batch;
		for (int32 I = First; I < First + Num; I++)
		{
			bool bFresh = false;
			FGpuDirtyCandidate& Candidate = Desc.Candidates.AddDefaulted_GetRef();
			Candidate.Key = Keys[I];
			Candidate.Slot = Table.Acquire(Keys[I], bFresh);
			Candidate.bFresh = bFresh;
			Batch.Add(Keys[I]);
		}
		const TSharedRef<FCSCityBuildingPrint_Inputs> In = CSCityBuildingPrint_MakeInputs(World, Hulls.Slice(First, Num),
			Seconds.Num() > First ? Seconds.Slice(First, FMath::Min(Num, Seconds.Num() - First)) : TConstArrayView<TArray<FVector2D>>());
		Desc.AddPass = [In](FRDGBuilder& GraphBuilder, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers)
		{
			CSCityBuildingPrint_AddPass(GraphBuilder, *In, Candidates, Buffers);
		};
		if (Landed)
		{
			Desc.Landed = [Landed, Batch = MoveTemp(Batch)](FGpuDirtyResult&& Result)
			{
				TArray<FBuildingPrintResult> Out;
				for (int32 I = 0; I < Batch.Num(); I++) Out.Add(CSCityBuildingPrint_Result(Result, I));
				Landed(Batch, MoveTemp(Out));
			};
		}
		StartGpuDirtyScan(Table, MoveTemp(Desc));
	}
}

TArray<FBuildingPrintResult> BuildingPrintsForTest(const UWorld* World, const TArray<TArray<FVector2D>>& Hulls, const TArray<TArray<FVector2D>>& Seconds)
{
	if (Hulls.Num() == 0 || Hulls.Num() > CSCityBuildingPrint_MaxCandidates) return {};
	const TSharedRef<FGpuDirtyTable> Table = MakeBuildingPrintTable();
	FGpuDirtyScanDesc Desc;
	for (int32 I = 0; I < Hulls.Num(); I++)
	{
		bool bFresh = false;
		FGpuDirtyCandidate& Candidate = Desc.Candidates.AddDefaulted_GetRef();
		Candidate.Key = FIntPoint(I, 0);
		Candidate.Slot = Table->Acquire(Candidate.Key, bFresh);
		Candidate.bFresh = bFresh;
	}
	const TSharedRef<FCSCityBuildingPrint_Inputs> In = CSCityBuildingPrint_MakeInputs(World, Hulls, Seconds);
	Desc.AddPass = [In](FRDGBuilder& GraphBuilder, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers)
	{
		CSCityBuildingPrint_AddPass(GraphBuilder, *In, Candidates, Buffers);
	};
	// Held by the landing, which may come after this returns if the writes do not all land.
	const TSharedRef<TArray<FBuildingPrintResult>> Out = MakeShared<TArray<FBuildingPrintResult>>();
	Desc.Landed = [Out, Count = Hulls.Num()](FGpuDirtyResult&& Result)
	{
		for (int32 I = 0; I < Count; I++) Out->Add(CSCityBuildingPrint_Result(Result, I));
	};
	StartGpuDirtyScan(*Table, MoveTemp(Desc));
	CSMeshWrite::LandMeshWrites();
	return *Out;
}
}
