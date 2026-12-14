#include "CSCityGroundPropsWrite.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityFieldActor.h"
#include "CSCityFieldProps.h"
#include "CSCityGpuWrite.h"
#include "CSCityGroundGpuInputs.h"
#include "CSCityTerrace.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSRoadNet.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/StaticMesh.h"
#include "GameFramework/Actor.h"
#include "GlobalShader.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

// What every pass of CSCityGroundProps.usf reads besides the ground's inputs: the prop set's table, the field's prop layers and building
// styles, and the candidates' grid and bins.
BEGIN_SHADER_PARAMETER_STRUCT(FCSCityGroundPropsParams, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PropTableF)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, PropTableU)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PropTermRanges)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, PropTermInfo)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, PropBuckets)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, PropPickProps)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PropPickUpTo)
	SHADER_PARAMETER_ARRAY(FVector4f, PropTypeRates, [CSCity::GroundPropTags])
	SHADER_PARAMETER_ARRAY(FVector4f, PropTypeClear, [CSCity::GroundPropTags])
	SHADER_PARAMETER_ARRAY(FUintVector4, PropStyleTypes, [CSCity::GroundPropTags / 4])
	SHADER_PARAMETER(uint32, PropNumStyleTypes)
	SHADER_PARAMETER(uint32, PropAutoType)
	SHADER_PARAMETER(float, PropAutoDensity)
	SHADER_PARAMETER(float, PropPitch)
	SHADER_PARAMETER(uint32, PropSeed)
	SHADER_PARAMETER(uint32, PropNumProps)
	SHADER_PARAMETER(uint32, PropAvailable)
	SHADER_PARAMETER(uint32, PropZone)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, PropFieldTable)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PropFieldCells)
	SHADER_PARAMETER(FIntVector4, PropFieldBox)
	SHADER_PARAMETER(uint32, PropFieldOn)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, PropStyles)
	SHADER_PARAMETER(uint32, PropStylesOn)
	SHADER_PARAMETER(FIntVector4, PropGrid)
	SHADER_PARAMETER(FVector4f, PropTileWorld)
	SHADER_PARAMETER(FVector4f, PropBins)
	SHADER_PARAMETER(uint32, PropNumBinsY)
	SHADER_PARAMETER(float, PropMaxReach)
END_SHADER_PARAMETER_STRUCT()

// A global shader of CSCityGroundProps.usf: its GROUND_PROPS_PASS.
#define CSCITYGROUNDPROPS_SHADER(Class, Pass) \
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); } \
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment) \
	{ \
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment); \
		OutEnvironment.SetDefine(TEXT("GROUND_PROPS_PASS"), Pass); \
	}

// Each prop's candidates in the tile, the tile's cells and tries: GroundPropCandidateCS as GROUND_PROPS_PASS_COUNT.
class FCSCityGroundPropCountCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundPropCountCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundPropCountCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityGroundCommon, Common)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityGroundPropsParams, Props)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, PropCounts)
	END_SHADER_PARAMETER_STRUCT()

	CSCITYGROUNDPROPS_SHADER(FCSCityGroundPropCountCS, 1)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundPropCountCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundProps.usf", "GroundPropCandidateCS", SF_Compute);

// Each cell's candidate: the same as GROUND_PROPS_PASS_CANDIDATES.
class FCSCityGroundPropCandidateCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundPropCandidateCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundPropCandidateCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityGroundCommon, Common)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityGroundPropsParams, Props)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, PropCandF)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, PropCandU)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, PropState)
	END_SHADER_PARAMETER_STRUCT()

	CSCITYGROUNDPROPS_SHADER(FCSCityGroundPropCandidateCS, 2)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundPropCandidateCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundProps.usf", "GroundPropCandidateCS", SF_Compute);

// The candidates into their bins' lists.
class FCSCityGroundPropLinkCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundPropLinkCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundPropLinkCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityGroundPropsParams, Props)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PropCandF)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, PropState)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, PropHead)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, PropNext)
	END_SHADER_PARAMETER_STRUCT()

	CSCITYGROUNDPROPS_SHADER(FCSCityGroundPropLinkCS, 3)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundPropLinkCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundProps.usf", "GroundPropLinkCS", SF_Compute);

// A round of weighing the candidates that meet against each other.
class FCSCityGroundPropResolveCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundPropResolveCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundPropResolveCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityGroundPropsParams, Props)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PropCandF)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, PropCandU)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, PropHead)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, PropNext)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, PropStateIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, PropStateOut)
		SHADER_PARAMETER(uint32, PropFinal)
	END_SHADER_PARAMETER_STRUCT()

	// Rounds a write runs: the priorities settle nearly every candidate in a handful, the last drops what is left (as the facade
	// attachments' FCSCityFacadeAttachResolveCS::Rounds).
	static constexpr int32 Rounds = 8;

	CSCITYGROUNDPROPS_SHADER(FCSCityGroundPropResolveCS, 4)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundPropResolveCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundProps.usf", "GroundPropResolveCS", SF_Compute);

// The kept ones in the tile written, up to 5 props' meshes a run.
class FCSCityGroundPropWriteCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundPropWriteCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundPropWriteCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityGroundPropsParams, Props)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PropCandF)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, PropCandU)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, PropState)
		SHADER_PARAMETER(FUintVector4, PropSlotIdsLo)
		SHADER_PARAMETER(uint32, PropSlotIdsHi)
		SHADER_PARAMETER(FUintVector4, PropCapacityLo)
		SHADER_PARAMETER(uint32, PropCapacityHi)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, PropOut0)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, PropOut1)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, PropOut2)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, PropOut3)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, PropOut4)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, PropOutCounter0)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, PropOutCounter1)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, PropOutCounter2)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, PropOutCounter3)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, PropOutCounter4)
	END_SHADER_PARAMETER_STRUCT()

	// The meshes one dispatch writes (more would be more UAVs than a shader may have).
	static constexpr int32 SlotsPerPass = 5;

	CSCITYGROUNDPROPS_SHADER(FCSCityGroundPropWriteCS, 5)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundPropWriteCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundProps.usf", "GroundPropWriteCS", SF_Compute);

#undef CSCITYGROUNDPROPS_SHADER

namespace CSCity
{
namespace
{
// As the shader's PROP_ROWS, PROP_CAND_F, PROP_CAND_U, PROP_STATS and its states and flags.
constexpr int32 CSCityGroundPropsWrite_Rows = 4;
constexpr uint32 CSCityGroundPropsWrite_CandF = 3;
constexpr uint32 CSCityGroundPropsWrite_CandU = 2;
constexpr uint32 CSCityGroundPropsWrite_Stats = 4;
constexpr uint32 CSCityGroundPropsWrite_None = 0xFFFFFFFFu;
constexpr uint32 CSCityGroundPropsWrite_InTile = 1u;
constexpr uint32 CSCityGroundPropsWrite_Attempt = 2u;
// The bins the candidates are weighed in (cm), and the most cells a tile's grid may have (a ground tile and its margin are far fewer).
constexpr double CSCityGroundPropsWrite_BinCm = 400.0;
constexpr uint32 CSCityGroundPropsWrite_MostCells = 4u * 1024u * 1024u;

// A prop's footprint's reach from its middle: half its diagonal.
double CSCityGroundPropsWrite_Reach(const FGroundProp& Prop)
{
	const FVector Size = Prop.Bounds.GetSize();
	return 0.5 * FVector2D(Size.X, Size.Y).Size();
}

// A set's table as the passes read it (the shader's PropTable*, PropTerm*, PropBuckets, PropPick*, PropType*).
struct FGroundPropGpuTable
{
	TArray<FVector4f> PropsF;
	TArray<FUintVector4> PropsU;
	TArray<FVector4f> TermRanges;
	TArray<uint32> TermInfo;
	TArray<uint32> Buckets;
	TArray<uint32> PickProps;
	TArray<float> PickUpTo;
	FVector4f TypeRates[GroundPropTags];
	FVector4f TypeClear[GroundPropTags];
	FUintVector4 StyleTypes[GroundPropTags / 4];
	uint32 NumStyleTypes = 0;
	uint32 AutoType = 0;
	float AutoDensity = 0.0f;
	float Pitch = 100.0f;
	uint32 Seed = 0;
	// The most a footprint's reach, a clearance and a MinSameSpacing come to; the tallest prop over the ground.
	float MaxReach = 0.0f;
	double MaxHeight = 0.0;
};

FGroundPropGpuTable CSCityGroundPropsWrite_Table(const FGroundPropTable& Table)
{
	FGroundPropGpuTable Out;
	// Each spacing group's widest GroupSpacing, which a prop of it looks as far for; each prop's first prop of the same mesh.
	TArray<float> Widest;
	Widest.SetNumZeroed(Table.SpacingGroups.Num());
	for (const FGroundProp& Prop : Table.Props) if (Widest.IsValidIndex(Prop.SpacingGroup)) Widest[Prop.SpacingGroup] = FMath::Max(Widest[Prop.SpacingGroup], Prop.GroupSpacing);
	double MaxReach = 0.0;
	double MaxClearance = 0.0;
	double MaxSame = 0.0;
	for (int32 Index = 0; Index < Table.Props.Num(); Index++)
	{
		const FGroundProp& Prop = Table.Props[Index];
		const FVector Size = Prop.Bounds.GetSize();
		const double Reach = CSCityGroundPropsWrite_Reach(Prop);
		MaxReach = FMath::Max(MaxReach, Reach);
		MaxClearance = FMath::Max(MaxClearance, double(Prop.Clearance));
		MaxSame = FMath::Max(MaxSame, double(Prop.MinSameSpacing));
		Out.MaxHeight = FMath::Max(Out.MaxHeight, Size.Z + FMath::Max(double(Prop.ZOffset), 0.0));
		int32 Same = Index;
		for (int32 Other = 0; Other < Index; Other++)
		{
			if (Table.Props[Other].Mesh != Prop.Mesh) continue;
			Same = Other;
			break;
		}
		Out.PropsF.Add(FVector4f(FVector3f(Prop.Bounds.Min), float(Prop.FootprintM2)));
		Out.PropsF.Add(FVector4f(FVector3f(Size), float(Reach)));
		Out.PropsF.Add(FVector4f(Prop.Clearance, Prop.ZOffset, Prop.MinSameSpacing, Prop.GroupSpacing));
		Out.PropsF.Add(FVector4f(FMath::DegreesToRadians(Prop.YawJitter), Widest.IsValidIndex(Prop.SpacingGroup) ? Widest[Prop.SpacingGroup] : 0.0f, 0.0f, 0.0f));
		const uint32 Packed = uint32(Prop.Turns & 3) | (uint32(Prop.Facing) << 4) | (uint32(FMath::Clamp(Prop.Layer, 0, 15)) << 8) | ((Prop.Zones & 0xFFFFu) << 16);
		Out.PropsU.Add(FUintVector4(Packed, uint32(Prop.FirstTerm), uint32(Prop.NumTerms), uint32(Same) | (uint32(Prop.SpacingGroup + 1) << 16)));
	}
	Out.MaxReach = float(MaxReach + MaxClearance + MaxSame);
	for (const FGroundPropTerm& Term : Table.Terms)
	{
		Out.TermRanges.Add(Term.Range);
		Out.TermInfo.Add(Term.Measure | (Term.bGroupStart ? 256u : 0u));
	}
	// A bucket's run: its first pick and how many, 16 bits each.
	ensure(Table.PickProps.Num() < 0x10000);
	for (const FGroundPropBucket& Run : Table.Buckets) Out.Buckets.Add(uint32(Run.First) | (uint32(Run.Count) << 16));
	for (const int32 Prop : Table.PickProps) Out.PickProps.Add(uint32(Prop));
	Out.PickUpTo = Table.PickUpTo;
	for (int32 Type = 0; Type < GroundPropTags; Type++)
	{
		const FGroundPropTypeRow& Row = Table.Types[Type];
		Out.TypeRates[Type] = FVector4f(Row.AttemptsPerM2, Row.DefaultDensity, Row.DefaultDirtiness, Row.bDefined ? 1.0f : 0.0f);
		Out.TypeClear[Type] = FVector4f(Row.BuildingClearance, Row.RoadClearance, Row.bHasProps ? 1.0f : 0.0f, 0.0f);
	}
	// A building style's type + 1, 0 where it names none.
	uint32 Styles[GroundPropTags] = {};
	Out.NumStyleTypes = uint32(FMath::Min(Table.StyleTypes.Num(), GroundPropTags));
	for (uint32 Style = 0; Style < Out.NumStyleTypes; Style++) Styles[Style] = Table.StyleTypes[Style] >= 0 ? uint32(Table.StyleTypes[Style]) + 1u : 0u;
	for (int32 Row = 0; Row < GroundPropTags / 4; Row++) Out.StyleTypes[Row] = FUintVector4(Styles[Row * 4], Styles[Row * 4 + 1], Styles[Row * 4 + 2], Styles[Row * 4 + 3]);
	Out.AutoType = uint32(FMath::Clamp(Table.AutoType, 0, GroundPropTags - 1));
	Out.AutoDensity = Table.AutoDensity;
	Out.Pitch = Table.CandidatePitch;
	Out.Seed = uint32(Table.Seed);
	return Out;
}

// One write of a tile's props, from the game thread to the render thread and back.
struct FGroundPropsJob : public FGpuWrite, public FGroundGpuInputs
{
	FGroundPropGpuTable Table;
	TSharedPtr<FPropFieldGpu> PropField;
	// The candidates' grid: its first world cell, cells across, down; the tile in the world (corner, size); the bins (corner relative to the
	// origin, size, across) and how many down.
	FIntVector4 Grid = FIntVector4(0, 0, 0, 0);
	FVector4f TileWorld = FVector4f::Zero();
	FVector4f Bins = FVector4f::Zero();
	uint32 NumBinsY = 0;
	uint32 NumProps = 0;
	double Margin = 0.0;
	bool bReadRows = false;
	// The slots it writes: Gpu's, then its banks' (MaxGpuWriteSlots props each), taken on the game thread when the write starts.
	TArray<TSharedPtr<FFacadeGpu>> SlotGpus;

	// Render thread, until it lands. Counts: each prop's candidates in the tile, then the tile's cells, tries, candidates, and all candidates.
	FRHIGPUBufferReadback* CountsReadback = nullptr;
	TArray<uint32> Counts;
	TArray<FFacadeGpu::FSlot> Landed;
	// Tests (bReadRows): the grid's cells as the passes left them, and each prop's instances as written.
	FRHIGPUBufferReadback* CandReadback[3] = {};
	TArray<FRHIGPUBufferReadback*> RowsReadback;
	TArray<FRHIGPUBufferReadback*> WrittenReadback;

	// Game thread, where it lands.
	TWeakObjectPtr<AActor> Owner;
	TWeakObjectPtr<USceneComponent> Parent;
	FString Name;
	FBox Bounds = FBox(ForceInit);
	TArray<TWeakObjectPtr<UStaticMesh>> Meshes;
	FFacadeComponents Components;

	virtual ~FGroundPropsJob() override
	{
		TArray<FRHIGPUBufferReadback*> Readbacks;
		if (CountsReadback) Readbacks.Add(CountsReadback);
		for (FRHIGPUBufferReadback* Readback : CandReadback) if (Readback) Readbacks.Add(Readback);
		for (FRHIGPUBufferReadback* Readback : RowsReadback) if (Readback) Readbacks.Add(Readback);
		for (FRHIGPUBufferReadback* Readback : WrittenReadback) if (Readback) Readbacks.Add(Readback);
		if (Readbacks.Num() == 0) return;
		ENQUEUE_RENDER_COMMAND(CSCityGroundPropsReadbacks)([Readbacks = MoveTemp(Readbacks)](FRHICommandListImmediate&) { for (FRHIGPUBufferReadback* Readback : Readbacks) delete Readback; });
	}

	uint32 Cells() const { return uint32(Grid.Z) * uint32(Grid.W); }
	// Render thread.
	FFacadeGpu::FSlot& SlotOf(int32 Prop) { return SlotGpus[Prop / MaxGpuWriteSlots]->Slots[Prop % MaxGpuWriteSlots]; }

	void FillProps(FRDGBuilder& GraphBuilder, FCSCityGroundPropsParams& Out) const
	{
		static const TArray<FVector4f> NoRows = { FVector4f::Zero() };
		static const TArray<FUintVector4> NoInfo = { FUintVector4(0u, 0u, 0u, 0u) };
		static const TArray<uint32> NoUints = { 0u };
		static const TArray<float> NoFloats = { 0.0f };
		Out.PropTableF = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Table.PropsF.Num() > 0 ? Table.PropsF : NoRows, TEXT("CSCityGroundProps.TableF"), false, true).SRV;
		Out.PropTableU = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Table.PropsU.Num() > 0 ? Table.PropsU : NoInfo, TEXT("CSCityGroundProps.TableU"), false, true).SRV;
		Out.PropTermRanges = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Table.TermRanges.Num() > 0 ? Table.TermRanges : NoRows, TEXT("CSCityGroundProps.TermRanges"), false, true).SRV;
		Out.PropTermInfo = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Table.TermInfo.Num() > 0 ? Table.TermInfo : NoUints, TEXT("CSCityGroundProps.TermInfo"), false, true).SRV;
		Out.PropBuckets = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Table.Buckets.Num() > 0 ? Table.Buckets : NoUints, TEXT("CSCityGroundProps.Buckets"), false, true).SRV;
		Out.PropPickProps = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Table.PickProps.Num() > 0 ? Table.PickProps : NoUints, TEXT("CSCityGroundProps.PickProps"), false, true).SRV;
		Out.PropPickUpTo = CSHelper::CreateUploadedStructuredBuffer<float>(GraphBuilder, Table.PickUpTo.Num() > 0 ? Table.PickUpTo : NoFloats, TEXT("CSCityGroundProps.PickUpTo"), false, true).SRV;
		for (int32 Type = 0; Type < GroundPropTags; Type++)
		{
			Out.PropTypeRates[Type] = Table.TypeRates[Type];
			Out.PropTypeClear[Type] = Table.TypeClear[Type];
		}
		for (int32 Row = 0; Row < GroundPropTags / 4; Row++) Out.PropStyleTypes[Row] = Table.StyleTypes[Row];
		Out.PropNumStyleTypes = Table.NumStyleTypes;
		Out.PropAutoType = Table.AutoType;
		Out.PropAutoDensity = Table.AutoDensity;
		Out.PropPitch = Table.Pitch;
		Out.PropSeed = Table.Seed;
		Out.PropNumProps = NumProps;
		Out.PropAvailable = GroundPropMeasuresV1;
		Out.PropZone = uint32(GroundPropZoneV1);
		// CityEditGpu G4: a copy of the prop layers' pool on the GPU (CSCityFieldProps.h), a float4 a cell as the CPU's upload was.
		const FPropFieldBinding Layers = BindPropField(GraphBuilder, PropField.Get());
		Out.PropFieldTable = Layers.Table;
		Out.PropFieldCells = Layers.Cells;
		Out.PropFieldBox = Layers.Box;
		Out.PropFieldOn = Layers.On;
		// The building styles, for the types they name where the field has none; laid out as the field's pages, which FillCommon binds.
		const FFieldBinding Styles = BindField(GraphBuilder, Field.Get());
		Out.PropStyles = Styles.Styles;
		Out.PropStylesOn = Styles.StylesOn;
		Out.PropGrid = Grid;
		Out.PropTileWorld = TileWorld;
		Out.PropBins = Bins;
		Out.PropNumBinsY = NumBinsY;
		Out.PropMaxReach = Table.MaxReach;
	}

	void RunCount(FRHICommandListImmediate& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GroundPropsRunCount);
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityGroundProps.Count"));
		const uint32 NumCounts = NumProps + CSCityGroundPropsWrite_Stats;
		// The counts, then the road rows' info (CityEditGpu C3, P2; zero without the road map, or with no pass).
		const uint32 Words = NumCounts + GroundRoadInfoWords;
		FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Words);
		Desc.Usage |= EBufferUsageFlags::SourceCopy;
		FRDGBufferRef Buffer = GraphBuilder.CreateBuffer(Desc, TEXT("CSCityGroundProps.Counts"));
		FRDGBufferUAVRef UAV = GraphBuilder.CreateUAV(Buffer);
		AddClearUAVPass(GraphBuilder, UAV, 0u);
		if (Cells() > 0 && NumProps > 0)
		{
			// The roads' rows from the map, made once here and kept for the write (the map may change before it).
			const FGroundRoadRowsRdg Rows = MakeRoadRows(GraphBuilder);
			FCSCityGroundPropCountCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGroundPropCountCS::FParameters>();
			FillCommon(GraphBuilder, Rows, Params->Common);
			FillProps(GraphBuilder, Params->Props);
			Params->PropCounts = UAV;
			TShaderMapRef<FCSCityGroundPropCountCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGroundProps.Count"), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(Cells()), 64));
			if (Rows.Info) AddCopyBufferPass(GraphBuilder, Buffer, uint64(NumCounts) * sizeof(uint32), Rows.Info, 0, uint64(GroundRoadInfoWords) * sizeof(uint32));
		}
		CountsReadback = new FRHIGPUBufferReadback(TEXT("CSCityGroundProps.CountsReadback"));
		AddEnqueueCopyPass(GraphBuilder, CountsReadback, Buffer, sizeof(uint32) * Words);
		GraphBuilder.Execute();
	}

	// The counts are back: each prop's slot grown or let go; the candidates made again (the field and the keys are the same, so they are what
	// was counted), linked into their bins, weighed a round at a time, and the kept ones in the tile written to their props' slots.
	void RunWrite(FRHICommandListImmediate& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GroundPropsRunWrite);
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityGroundProps.Write"));
		const int32 Props = int32(NumProps);
		TArray<int32> Used;
		TArray<FRDGBufferRef> Rows;
		TArray<FRDGBufferRef> Counters;
		Rows.SetNumZeroed(Props);
		Counters.SetNumZeroed(Props);
		for (int32 Prop = 0; Prop < Props; Prop++)
		{
			FFacadeGpu::FSlot& Slot = SlotOf(Prop);
			GrowSlot(Slot, Counts[Prop]);
			if (Counts[Prop] == 0) continue;
			Used.Add(Prop);
			Rows[Prop] = GraphBuilder.RegisterExternalBuffer(Slot.Rows, TEXT("CSCityGroundProps.Rows"));
			Counters[Prop] = GraphBuilder.RegisterExternalBuffer(Slot.Counter, TEXT("CSCityGroundProps.Counter"));
			// The component never clears it: a write starts from none.
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Counters[Prop], PF_R32_UINT)), 0u);
		}
		const uint32 NumCells = Cells();
		if (NumCells > 0 && Props > 0 && (Used.Num() > 0 || bReadRows))
		{
			FCSCityGroundCommon Common;
			// The road rows the count was made from (CityEditGpu C3, P2).
			FillCommon(GraphBuilder, KeptRoadRows(GraphBuilder), Common);
			FCSCityGroundPropsParams Shared;
			FillProps(GraphBuilder, Shared);
			FRDGBufferDesc CandFDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), NumCells * CSCityGroundPropsWrite_CandF);
			FRDGBufferDesc CandUDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), NumCells * CSCityGroundPropsWrite_CandU);
			FRDGBufferDesc StateDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), NumCells);
			if (bReadRows) for (FRDGBufferDesc* Desc : { &CandFDesc, &CandUDesc, &StateDesc }) Desc->Usage |= EBufferUsageFlags::SourceCopy;
			FRDGBufferRef CandF = GraphBuilder.CreateBuffer(CandFDesc, TEXT("CSCityGroundProps.CandF"));
			FRDGBufferRef CandU = GraphBuilder.CreateBuffer(CandUDesc, TEXT("CSCityGroundProps.CandU"));
			const FRDGBufferRef States[2] = { GraphBuilder.CreateBuffer(StateDesc, TEXT("CSCityGroundProps.StateA")), GraphBuilder.CreateBuffer(StateDesc, TEXT("CSCityGroundProps.StateB")) };
			const FIntVector ByCell = FComputeShaderUtils::GetGroupCount(int32(NumCells), 64);
			// Each pass its own copy of the parameters: AddPass clears what its shader does not read.
			{
				FCSCityGroundPropCandidateCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGroundPropCandidateCS::FParameters>();
				Params->Common = Common;
				Params->Props = Shared;
				Params->PropCandF = GraphBuilder.CreateUAV(CandF);
				Params->PropCandU = GraphBuilder.CreateUAV(CandU);
				Params->PropState = GraphBuilder.CreateUAV(States[0]);
				TShaderMapRef<FCSCityGroundPropCandidateCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGroundProps.Candidates"), Shader, Params, ByCell);
			}
			// The bins' lists, every one empty first.
			FRDGBufferRef Head = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), FMath::Max(uint32(Bins.W) * NumBinsY, 1u)), TEXT("CSCityGroundProps.Head"));
			FRDGBufferRef Next = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), NumCells), TEXT("CSCityGroundProps.Next"));
			FRDGBufferUAVRef HeadUAV = GraphBuilder.CreateUAV(Head);
			AddClearUAVPass(GraphBuilder, HeadUAV, CSCityGroundPropsWrite_None);
			{
				FCSCityGroundPropLinkCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGroundPropLinkCS::FParameters>();
				Params->Props = Shared;
				Params->PropCandF = GraphBuilder.CreateSRV(CandF);
				Params->PropState = GraphBuilder.CreateSRV(States[0]);
				Params->PropHead = HeadUAV;
				Params->PropNext = GraphBuilder.CreateUAV(Next);
				TShaderMapRef<FCSCityGroundPropLinkCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGroundProps.Link"), Shader, Params, ByCell);
			}
			// The rounds, each reading one state buffer and writing the other; the last leaves them in the first.
			TShaderMapRef<FCSCityGroundPropResolveCS> ResolveShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			for (int32 Round = 0; Round < FCSCityGroundPropResolveCS::Rounds; Round++)
			{
				FCSCityGroundPropResolveCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGroundPropResolveCS::FParameters>();
				Params->Props = Shared;
				Params->PropCandF = GraphBuilder.CreateSRV(CandF);
				Params->PropCandU = GraphBuilder.CreateSRV(CandU);
				Params->PropHead = GraphBuilder.CreateSRV(Head);
				Params->PropNext = GraphBuilder.CreateSRV(Next);
				Params->PropStateIn = GraphBuilder.CreateSRV(States[Round & 1]);
				Params->PropStateOut = GraphBuilder.CreateUAV(States[(Round + 1) & 1]);
				Params->PropFinal = Round + 1 == FCSCityGroundPropResolveCS::Rounds ? 1u : 0u;
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGroundProps.Resolve %d", Round), ResolveShader, Params, ByCell);
			}
			static_assert((FCSCityGroundPropResolveCS::Rounds & 1) == 0, "the rounds leave the states in the first buffer");
			const FRDGBufferRef Final = States[0];
			// The kept ones written, 5 props a pass; a pass short of props binds a scratch pair in the rest (cleared, never written: no
			// prop's id is there).
			FRDGBufferRef SpareRows = nullptr;
			FRDGBufferRef SpareCounter = nullptr;
			TShaderMapRef<FCSCityGroundPropWriteCS> WriteShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			for (int32 First = 0; First < Used.Num(); First += FCSCityGroundPropWriteCS::SlotsPerPass)
			{
				const int32 Count = FMath::Min(FCSCityGroundPropWriteCS::SlotsPerPass, Used.Num() - First);
				FCSCityGroundPropWriteCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGroundPropWriteCS::FParameters>();
				Params->Props = Shared;
				Params->PropCandF = GraphBuilder.CreateSRV(CandF);
				Params->PropCandU = GraphBuilder.CreateSRV(CandU);
				Params->PropState = GraphBuilder.CreateSRV(Final);
				FRDGBufferUAVRef* RowUAVs[FCSCityGroundPropWriteCS::SlotsPerPass] = { &Params->PropOut0, &Params->PropOut1, &Params->PropOut2, &Params->PropOut3, &Params->PropOut4 };
				FRDGBufferUAVRef* CounterUAVs[FCSCityGroundPropWriteCS::SlotsPerPass] = { &Params->PropOutCounter0, &Params->PropOutCounter1, &Params->PropOutCounter2, &Params->PropOutCounter3, &Params->PropOutCounter4 };
				uint32 Ids[FCSCityGroundPropWriteCS::SlotsPerPass] = { CSCityGroundPropsWrite_None, CSCityGroundPropsWrite_None, CSCityGroundPropsWrite_None, CSCityGroundPropsWrite_None, CSCityGroundPropsWrite_None };
				uint32 Capacity[FCSCityGroundPropWriteCS::SlotsPerPass] = {};
				for (int32 Local = 0; Local < FCSCityGroundPropWriteCS::SlotsPerPass; Local++)
				{
					FRDGBufferRef RowBuffer;
					FRDGBufferRef CounterBuffer;
					if (Local < Count)
					{
						const int32 Prop = Used[First + Local];
						RowBuffer = Rows[Prop];
						CounterBuffer = Counters[Prop];
						Ids[Local] = uint32(Prop);
						Capacity[Local] = SlotOf(Prop).Capacity;
					}
					else
					{
						if (!SpareRows)
						{
							SpareRows = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(FVector4f), CS_GPU_INSTANCED_ROW_FLOAT4S), TEXT("CSCityGroundProps.SpareRows"));
							SpareCounter = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1), TEXT("CSCityGroundProps.SpareCounter"));
							AddClearUAVFloatPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(SpareRows, PF_A32B32G32R32F)), 0.0f);
							AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(SpareCounter, PF_R32_UINT)), 0u);
						}
						RowBuffer = SpareRows;
						CounterBuffer = SpareCounter;
					}
					*RowUAVs[Local] = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(RowBuffer, PF_A32B32G32R32F));
					*CounterUAVs[Local] = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(CounterBuffer, PF_R32_UINT));
				}
				Params->PropSlotIdsLo = FUintVector4(Ids[0], Ids[1], Ids[2], Ids[3]);
				Params->PropSlotIdsHi = Ids[4];
				Params->PropCapacityLo = FUintVector4(Capacity[0], Capacity[1], Capacity[2], Capacity[3]);
				Params->PropCapacityHi = Capacity[4];
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGroundProps.Write %d of %d props", Count, Used.Num()), WriteShader, Params, ByCell);
			}
			if (bReadRows)
			{
				const FRDGBufferRef Read[3] = { CandF, CandU, Final };
				const uint32 Bytes[3] = { NumCells * CSCityGroundPropsWrite_CandF * uint32(sizeof(FVector4f)), NumCells * CSCityGroundPropsWrite_CandU * uint32(sizeof(FUintVector4)), NumCells * uint32(sizeof(uint32)) };
				for (int32 K = 0; K < 3; K++)
				{
					CandReadback[K] = new FRHIGPUBufferReadback(TEXT("CSCityGroundProps.CandReadback"));
					AddEnqueueCopyPass(GraphBuilder, CandReadback[K], Read[K], Bytes[K]);
				}
			}
		}
		if (bReadRows)
		{
			RowsReadback.SetNumZeroed(Props);
			WrittenReadback.SetNumZeroed(Props);
			for (const int32 Prop : Used)
			{
				RowsReadback[Prop] = new FRHIGPUBufferReadback(TEXT("CSCityGroundProps.RowsReadback"));
				AddEnqueueCopyPass(GraphBuilder, RowsReadback[Prop], Rows[Prop], uint32(Counts[Prop] * CS_GPU_INSTANCED_ROW_FLOAT4S * sizeof(FVector4f)));
				WrittenReadback[Prop] = new FRHIGPUBufferReadback(TEXT("CSCityGroundProps.WrittenReadback"));
				AddEnqueueCopyPass(GraphBuilder, WrittenReadback[Prop], Counters[Prop], sizeof(uint32));
			}
		}
		// The instanced components' passes only read them, and leave their state to whoever wrote them.
		for (const int32 Prop : Used)
		{
			GraphBuilder.SetBufferAccessFinal(Rows[Prop], ERHIAccess::SRVMask);
			GraphBuilder.SetBufferAccessFinal(Counters[Prop], ERHIAccess::SRVMask);
		}
		GraphBuilder.Execute();
		for (int32 Prop = 0; Prop < Props; Prop++) Landed[Prop] = SlotOf(Prop);
		// Written: the road rows are not needed any more.
		RoadRows = FGroundRoadRows();
	}

	virtual void Look(FRHICommandListImmediate& RHICmdList) override
	{
		if (State.load(std::memory_order_relaxed) != 0 || !CountsReadback || !CountsReadback->IsReady()) return;
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GroundPropsLook);
		const uint32 Bytes = sizeof(uint32) * uint32(Counts.Num());
		const uint8* Data = static_cast<const uint8*>(CountsReadback->Lock(Bytes + sizeof(uint32) * GroundRoadInfoWords));
		if (!Data)
		{
			State.store(2, std::memory_order_release);
			return;
		}
		FMemory::Memcpy(Counts.GetData(), Data, Bytes);
		FMemory::Memcpy(RoadInfo, Data + Bytes, sizeof(uint32) * GroundRoadInfoWords);
		CountsReadback->Unlock();
		if (Serial != Gpu->Latest.load(std::memory_order_acquire))
		{
			State.store(2, std::memory_order_release);
			return;
		}
		// CityEditGpu C3 (P2): the road rows had too little room: counted again with what they need, here on the render thread.
		if (RoadRowsAgain())
		{
			delete CountsReadback;
			CountsReadback = nullptr;
			RunCount(RHICmdList);
			return;
		}
		RunWrite(RHICmdList);
		State.store(1, std::memory_order_release);
	}

	virtual void Land() override
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GroundPropsLand);
		if (Serial != Gpu->Latest.load(std::memory_order_acquire)) return;
		AActor* Target = Owner.Get();
		TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>* Held = Components ? Components() : nullptr;
		if (!IsValid(Target) || !Held) return;
		// A component a prop; those of props the set no longer has go.
		for (int32 Index = int32(NumProps); Index < Held->Num(); Index++) if ((*Held)[Index]) (*Held)[Index]->DestroyComponent();
		Held->SetNum(int32(NumProps));
		for (int32 Prop = 0; Prop < int32(NumProps); Prop++) LandSlot(*Target, Parent.Get(), Name, /*bFollowParent*/ false, Origin, Bounds, Meshes[Prop].Get(), Counts[Prop], Landed[Prop], (*Held)[Prop]);
	}
};

// A write's inputs: the tile's, as the ground's (relative to its middle); the table; the candidates' grid over the tile and its margin, on
// the world's CandidatePitch cells, and its 4 m bins.
void CSCityGroundPropsWrite_Inputs(const FGroundPropTable& Table, const FGroundTile& Tile, FGroundPropsJob& Job)
{
	CSCityGround_Inputs(FGroundKitShape(), Tile, Job);
	// CityEditGpu item 15: the plots' ground floors, which the props keep off and face.
	Job.LotShapes = Tile.LotShapes;
	Job.Table = CSCityGroundPropsWrite_Table(Table);
	Job.NumProps = uint32(Table.Props.Num());
	Job.Margin = GroundPropMargin(Table);
	const double Pitch = double(Job.Table.Pitch);
	const FVector2D Low = Tile.Min - FVector2D(Job.Margin);
	const FVector2D High = Tile.Min + FVector2D(Tile.Size + Job.Margin);
	const FIntPoint First(FMath::FloorToInt32(Low.X / Pitch), FMath::FloorToInt32(Low.Y / Pitch));
	const FIntPoint End(FMath::CeilToInt32(High.X / Pitch), FMath::CeilToInt32(High.Y / Pitch));
	Job.Grid = FIntVector4(First.X, First.Y, FMath::Max(End.X - First.X, 0), FMath::Max(End.Y - First.Y, 0));
	if (Job.Cells() > CSCityGroundPropsWrite_MostCells)
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("ground props: a tile of %.0f cm at a pitch of %.0f cm is %u cells, more than %u; none placed"), Tile.Size, Pitch, Job.Cells(), CSCityGroundPropsWrite_MostCells);
		Job.Grid = FIntVector4(First.X, First.Y, 0, 0);
	}
	Job.TileWorld = FVector4f(float(Tile.Min.X), float(Tile.Min.Y), float(Tile.Size), float(Job.Margin));
	const FVector2D Corner = FVector2D(First) * Pitch - FVector2D(Job.Origin);
	const int32 BinsX = FMath::Max(FMath::CeilToInt32(double(Job.Grid.Z) * Pitch / CSCityGroundPropsWrite_BinCm), 1) + 1;
	const int32 BinsY = FMath::Max(FMath::CeilToInt32(double(Job.Grid.W) * Pitch / CSCityGroundPropsWrite_BinCm), 1) + 1;
	Job.Bins = FVector4f(float(Corner.X), float(Corner.Y), float(CSCityGroundPropsWrite_BinCm), float(BinsX));
	Job.NumBinsY = uint32(BinsY);
	Job.Counts.SetNumZeroed(int32(Job.NumProps + CSCityGroundPropsWrite_Stats));
	Job.Landed.SetNum(int32(Job.NumProps));
}

// The slots a write of Props props takes: Gpu's own, then a bank for each MaxGpuWriteSlots more, made here on the game thread.
TArray<TSharedPtr<FFacadeGpu>> CSCityGroundPropsWrite_Banks(const TSharedPtr<FFacadeGpu>& Gpu, int32 Props)
{
	const int32 Banks = FMath::Max(FMath::DivideAndRoundUp(Props, MaxGpuWriteSlots), 1);
	if (Gpu->Banks.Num() > Banks - 1) Gpu->Banks.SetNum(Banks - 1);
	while (Gpu->Banks.Num() < Banks - 1) Gpu->Banks.Add(MakeShared<FFacadeGpu>());
	TArray<TSharedPtr<FFacadeGpu>> Out = { Gpu };
	Out.Append(Gpu->Banks);
	return Out;
}
}

double GroundPropMargin(const FGroundPropTable& Table)
{
	double Reach = 0.0;
	double Clearance = 0.0;
	double Same = 0.0;
	double Group = 0.0;
	for (const FGroundProp& Prop : Table.Props)
	{
		Reach = FMath::Max(Reach, CSCityGroundPropsWrite_Reach(Prop));
		Clearance = FMath::Max(Clearance, double(Prop.Clearance));
		Same = FMath::Max(Same, double(Prop.MinSameSpacing));
		Group = FMath::Max(Group, double(Prop.GroupSpacing));
	}
	return FMath::Clamp(FMath::Max(2.0 * (2.0 * Reach + Clearance + Same), Group), GroundPropMarginMin, GroundPropMarginMax);
}

FGroundPropTags GroundPropTagsAt(const ACSCityFieldActor* Field, const FGroundPropTable& Table, const FVector2D& World)
{
	// A cell, its unset layers from the set, as the shader's PropResolveCell.
	auto Resolve = [Field, &Table](int32 X, int32 Y)
	{
		const FVector2D Middle((double(X) + 0.5) * PropCellCm, (double(Y) + 0.5) * PropCellCm);
		const int32 Type = Field ? Field->PropTypeAt(Middle) : -1;
		const float Density = Field ? Field->PropDensityAt(Middle) : -1.0f;
		const float Dirt = Field ? Field->PropDirtAt(Middle) : -1.0f;
		const int32 Style = Field ? Field->BuildingStyleAt(Middle) : 0;
		return Table.ResolveCell(Type < 0 ? -1.0f : float(Type), Density, Dirt, Style);
	};
	// In float, as the shader: the cell the point is in, then the four round it and how far it is between their middles.
	const FVector2f P(World);
	const float Cell = float(PropCellCm);
	FGroundPropTags Out;
	Out.Type = Resolve(FMath::FloorToInt32(P.X / Cell), FMath::FloorToInt32(P.Y / Cell)).Type;
	const FVector2f G = P / Cell - FVector2f(0.5f);
	const FIntPoint C0(FMath::FloorToInt32(G.X), FMath::FloorToInt32(G.Y));
	const FVector2f F = G - FVector2f(float(C0.X), float(C0.Y));
	const FGroundPropCell C00 = Resolve(C0.X, C0.Y);
	const FGroundPropCell C10 = Resolve(C0.X + 1, C0.Y);
	const FGroundPropCell C01 = Resolve(C0.X, C0.Y + 1);
	const FGroundPropCell C11 = Resolve(C0.X + 1, C0.Y + 1);
	Out.Density = FMath::Lerp(FMath::Lerp(C00.Density, C10.Density, F.X), FMath::Lerp(C01.Density, C11.Density, F.X), F.Y);
	Out.Dirt = FMath::Lerp(FMath::Lerp(C00.Dirt, C10.Dirt, F.X), FMath::Lerp(C01.Dirt, C11.Dirt, F.X), F.Y);
	Out.DirtTag = GroundPropTag(Out.Dirt);
	return Out;
}

void WriteGroundProps(AActor& Owner, USceneComponent* Parent, const FString& Name, const FGroundPropTable& Table, const FGroundTile& Tile, FFacadeComponents Components,
	TSharedPtr<FFacadeGpu>& Gpu)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_WriteGroundProps);
	if (!Gpu) Gpu = MakeShared<FFacadeGpu>();
	const TSharedRef<FGroundPropsJob> Job = MakeShared<FGroundPropsJob>();
	CSCityGroundPropsWrite_Inputs(Table, Tile, *Job);
	if (const ACSCityFieldActor* Field = ACSCityFieldActor::Find(Owner.GetWorld()))
	{
		Job->Field = Field->GpuField();
		Job->PropField = Field->PropField();
	}
	Job->SlotGpus = CSCityGroundPropsWrite_Banks(Gpu, Table.Props.Num());
	Job->Gpu = Gpu;
	Job->Serial = Gpu->Latest.fetch_add(1, std::memory_order_acq_rel) + 1u;
	Job->Owner = &Owner;
	Job->Parent = Parent;
	Job->Name = Name;
	Job->Components = MoveTemp(Components);
	for (const FGroundProp& Prop : Table.Props) Job->Meshes.Add(Prop.Mesh);
	// As high and low as the map's levels round it go, and the props' boxes over them.
	double Low = TNumericLimits<double>::Max();
	double High = TNumericLimits<double>::Lowest();
	GroundTerraceRange(Tile, Low, High);
	if (Low > High)
	{
		Low = 0.0;
		High = 0.0;
	}
	const double Half = Tile.Size * 0.5 + 200.0;
	Job->Bounds = FBox(FVector(-Half, -Half, Low - 200.0), FVector(Half, Half, High + Job->Table.MaxHeight + 200.0));
	ENQUEUE_RENDER_COMMAND(CSCityGroundPropsCount)([Job](FRHICommandListImmediate& RHICmdList) { Job->RunCount(RHICmdList); });
	AddGpuWrite(Job);
}

FGroundPropLayout LayoutGroundProps(const FGroundPropTable& Table, const FGroundTile& Tile, const TSharedPtr<FPropFieldGpu>& PropField, const TSharedPtr<FFacadeFieldGpu>& Field)
{
	FGroundPropLayout Out;
	const TSharedRef<FGroundPropsJob> Job = MakeShared<FGroundPropsJob>();
	CSCityGroundPropsWrite_Inputs(Table, Tile, *Job);
	Job->Field = Field;
	Job->PropField = PropField;
	Job->Gpu = MakeShared<FFacadeGpu>();
	Job->SlotGpus = CSCityGroundPropsWrite_Banks(Job->Gpu, Table.Props.Num());
	Job->Serial = 1;
	Job->Gpu->Latest = 1;
	Job->bReadRows = true;
	TArray<FVector4f> CandF;
	TArray<FUintVector4> CandU;
	TArray<uint32> States;
	TArray<TArray<FVector4f>> Rows;
	Rows.SetNum(Table.Props.Num());
	ENQUEUE_RENDER_COMMAND(CSCityGroundPropsLayout)([Job, &CandF, &CandU, &States, &Rows](FRHICommandListImmediate& RHICmdList)
	{
		Job->RunCount(RHICmdList);
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		// Not done yet: the counts not back, or counted again for want of road rows' room (CityEditGpu C3): the GPU given it and waited for.
		for (int32 Round = 0; Round < 1000 && Job->State.load() == 0; Round++)
		{
			Job->Look(RHICmdList);
			if (Job->State.load() == 0) RHICmdList.SubmitAndBlockUntilGPUIdle();
		}
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		auto Read = [](FRHIGPUBufferReadback* Readback, uint32 Bytes, void* Into)
		{
			if (!Readback || Bytes == 0) return false;
			for (int32 Round = 0; Round < 1000 && !Readback->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
			const void* Data = Readback->Lock(Bytes);
			if (!Data) return false;
			FMemory::Memcpy(Into, Data, Bytes);
			Readback->Unlock();
			return true;
		};
		const uint32 NumCells = Job->Cells();
		CandF.SetNumZeroed(int32(NumCells * CSCityGroundPropsWrite_CandF));
		CandU.SetNumZeroed(int32(NumCells * CSCityGroundPropsWrite_CandU));
		States.SetNumZeroed(int32(NumCells));
		if (!Read(Job->CandReadback[0], uint32(CandF.Num() * sizeof(FVector4f)), CandF.GetData()) || !Read(Job->CandReadback[1], uint32(CandU.Num() * sizeof(FUintVector4)), CandU.GetData())
			|| !Read(Job->CandReadback[2], uint32(States.Num() * sizeof(uint32)), States.GetData()))
		{
			CandF.Reset();
			CandU.Reset();
			States.Reset();
		}
		for (int32 Prop = 0; Prop < Job->RowsReadback.Num(); Prop++)
		{
			uint32 Written = 0;
			if (!Read(Job->WrittenReadback[Prop], sizeof(uint32), &Written)) continue;
			const uint32 Count = FMath::Min(Written, Job->Counts[Prop]);
			TArray<FVector4f> All;
			All.SetNumZeroed(int32(Job->Counts[Prop] * CS_GPU_INSTANCED_ROW_FLOAT4S));
			if (!Read(Job->RowsReadback[Prop], uint32(All.Num() * sizeof(FVector4f)), All.GetData())) continue;
			All.SetNum(int32(Count * CS_GPU_INSTANCED_ROW_FLOAT4S));
			Rows[Prop] = MoveTemp(All);
		}
	});
	FlushRenderingCommands();
	const uint32 Stats = Job->NumProps;
	Out.Cells = Job->Counts[int32(Stats)];
	Out.Attempts = Job->Counts[int32(Stats) + 1];
	Out.Live = Job->Counts[int32(Stats) + 2];
	Out.Margin = Job->Margin;
	const FVector Origin = Job->Origin;
	for (int32 Index = 0; Index < States.Num(); Index++)
	{
		const FVector4f* F = &CandF[Index * int32(CSCityGroundPropsWrite_CandF)];
		const FUintVector4* U = &CandU[Index * int32(CSCityGroundPropsWrite_CandU)];
		FGroundPropCandidate& One = Out.Candidates.AddDefaulted_GetRef();
		One.Cell = FIntPoint(int32(U[0].Y), int32(U[0].Z));
		One.Point = FVector2D(F[1].Z, F[1].W);
		One.Height = F[0].Z + Origin.Z;
		One.Along = FVector2D(F[1].X, F[1].Y);
		One.Type = int32(U[1].X & 255u);
		One.DirtTag = int32((U[1].X >> 8) & 255u);
		FMemory::Memcpy(&One.Density, &U[1].Z, sizeof(float));
		One.Dirt = F[2].Z;
		One.Prop = U[0].X == CSCityGroundPropsWrite_None ? INDEX_NONE : int32(U[0].X);
		One.KerbDist = F[2].X;
		One.WallDist = F[2].Y;
		One.Score = F[2].W;
		One.bAttempt = ((U[1].X >> 16) & CSCityGroundPropsWrite_Attempt) != 0;
		One.bInTile = ((U[1].X >> 16) & CSCityGroundPropsWrite_InTile) != 0;
		One.State = EGroundPropState(States[Index] & 3u);
	}
	for (int32 Prop = 0; Prop < Rows.Num(); Prop++)
	{
		const TArray<FVector4f>& Written = Rows[Prop];
		for (int32 Row = 0; Row + CS_GPU_INSTANCED_ROW_FLOAT4S <= Written.Num(); Row += CS_GPU_INSTANCED_ROW_FLOAT4S)
		{
			FGroundPropInstance& One = Out.Instances.AddDefaulted_GetRef();
			One.Prop = Prop;
			One.Frame = FMatrix(FVector(Written[Row]), FVector(Written[Row + 1]), FVector(Written[Row + 2]), FVector(Written[Row + 3]) + Origin);
			One.Random = Written[Row + 3].W;
			One.Centre = FVector(Written[Row + 4]) + Origin;
		}
	}
	return Out;
}
}
