#include "CSRoadGpuDecals.h"

#include "CSRoadDecalInstances.h"
#include "CSRoadGpuShaders.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"

static_assert(sizeof(CSRoad::FGpuDecalItem) == 33 * sizeof(uint32), "FGpuDecalItem must match CSRoadDecal.usf FDecalItem");
static_assert(sizeof(CSRoad::FGpuReceiverSegment) == 12 * sizeof(uint32), "FGpuReceiverSegment must match CSRoadDecal.usf FReceiverSegment");
static_assert(sizeof(CSRoad::FGpuDecalStats) <= 4 * sizeof(uint32), "FGpuDecalStats must fit the stats buffer");
static_assert(CSRoad::FGpuDecalInput::ReceiverChunk == uint32(CSRoad::GpuDetail::GroupSize), "CSRoadDecal.usf boxes receiver chunks of THREADGROUP_SIZE");
// CSRoadDecal.usf's instance constants (RD_STRIP_ROWS, RD_FIT_COLUMNS, RD_FIT_HEIGHT_*, RD_DATA_*, the four row buffers).
static_assert(CSRoad::DecalStripRows == 8 && CSRoad::DecalFitColumns == 6 && CSRoad::DecalVariants == 4, "CSRoadDecal.usf lays its pieces out so");
static_assert(CSRoad::DecalData::FitHeightZero == 2048 && CSRoad::DecalData::FitHeightOff == 4095, "CSRoadDecal.usf quantizes heights so");
static_assert(CSRoad::DecalData::Count == 33 && CSRoad::DecalData::Columns == 33 && CSRoad::DecalData::Heights == 34 && CSRoad::DecalData::VCurve == 23 && CSRoad::DecalData::Smoothing == 32,
	"CSRoadDecal.usf RD_DATA_* must match DecalData");

BEGIN_SHADER_PARAMETER_STRUCT(FCSRoadDecalParameters, )
	SHADER_PARAMETER(uint32, NumSegments)
	SHADER_PARAMETER(uint32, SegmentGroupsX)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FReceiverSegment>, Segments)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FMeshInstance>, MeshInstances)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint2>, ReceiverNodes)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, ReceiverSlotsRW)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ReceiverSlots)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, ReceiverCornersRW)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float3>, ReceiverCorners)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, SegmentCountsRW)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, SegmentCounts)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, ChunkBoxesRW)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, ChunkBoxes)
	SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<float>, RoadPositions)
	SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, RoadTangents)
	SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, RoadIndices)
	SHADER_PARAMETER(FMatrix44f, WorldToLocal)
	SHADER_PARAMETER(uint32, NumItems)
	SHADER_PARAMETER(uint32, ItemGroupsX)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FDecalItem>, Items)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, StatsRW)
	SHADER_PARAMETER(uint32, ForceFallback)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, FitHeightsRW)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, FitHeights)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, ItemColumnsRW)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ItemColumns)
	SHADER_PARAMETER(uint32, ItemThreadGroupsX)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, ItemPlaces)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ItemRows)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint2>, Pieces)
	SHADER_PARAMETER(uint32, NumPieces)
	SHADER_PARAMETER(uint32, PieceGroupsX)
	SHADER_PARAMETER(FVector4f, NetworkToWorldX)
	SHADER_PARAMETER(FVector4f, NetworkToWorldY)
	SHADER_PARAMETER(FVector4f, NetworkToWorldZ)
	SHADER_PARAMETER(float, DecalScale)
	SHADER_PARAMETER(float, HeightScale)
	SHADER_PARAMETER(uint32, NumVariants)
	SHADER_PARAMETER(uint32, CustomDataStride)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, RowsRW0)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, RowsRW1)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, RowsRW2)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, RowsRW3)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float>, CustomDataRW)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, HideRows)
	SHADER_PARAMETER(uint32, NumHideRows)
	SHADER_PARAMETER(uint32, HideGroupsX)
END_SHADER_PARAMETER_STRUCT()

// Corners: CSRoadDecal.usf RD_CORNERS, receiver slots that keep corners (a round's) instead of triangles of the road mesh bound.
#define CSROAD_DECAL_SHADER(ShaderClass, EntryPoint, Corners) \
	class ShaderClass : public FGlobalShader \
	{ \
	public: \
		using FParameters = FCSRoadDecalParameters; \
		DECLARE_GLOBAL_SHADER(ShaderClass); \
		SHADER_USE_PARAMETER_STRUCT(ShaderClass, FGlobalShader); \
		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) \
		{ \
			return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); \
		} \
		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment) \
		{ \
			FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment); \
			OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), CSRoad::GpuDetail::GroupSize); \
			OutEnvironment.SetDefine(TEXT("RD_CORNERS"), Corners); \
		} \
	}; \
	IMPLEMENT_GLOBAL_SHADER(ShaderClass, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadDecal.usf", EntryPoint, SF_Compute)

CSROAD_DECAL_SHADER(FCSRoadReceiversCS, "ReceiversCS", 0);
CSROAD_DECAL_SHADER(FCSRoadReceiverCornersCS, "ReceiversCS", 1);
CSROAD_DECAL_SHADER(FCSRoadDecalFitCS, "DecalFitCS", 0);
CSROAD_DECAL_SHADER(FCSRoadDecalFitCornersCS, "DecalFitCS", 1);
CSROAD_DECAL_SHADER(FCSRoadDecalColumnsCS, "DecalColumnsCS", 0);
CSROAD_DECAL_SHADER(FCSRoadDecalWriteCS, "DecalWriteCS", 0);
CSROAD_DECAL_SHADER(FCSRoadDecalHideCS, "DecalHideCS", 0);

namespace CSRoad
{
namespace
{
FIntVector CSRoadGpuDecals_Groups(uint32 Count)
{
	return FIntVector(int32(FMath::Clamp(Count, 1u, 65535u)), int32(FMath::DivideAndRoundUp(FMath::Max(Count, 1u), 65535u)), 1);
}

// Groups for a kernel that takes one of Count a thread.
uint32 CSRoadGpuDecals_ThreadGroups(uint32 Count)
{
	return FMath::DivideAndRoundUp(Count, uint32(GpuDetail::GroupSize));
}

template<typename ShaderType>
void CSRoadGpuDecals_AddPass(FRDGBuilder& GraphBuilder, const FCSRoadDecalParameters& Common, uint32 Groups, FRDGEventName&& Name)
{
	if (Groups == 0) return;
	FCSRoadDecalParameters* Parameters = GraphBuilder.AllocParameters<FCSRoadDecalParameters>();
	*Parameters = Common;
	TShaderMapRef<ShaderType> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, MoveTemp(Name), Shader, Parameters, CSRoadGpuDecals_Groups(Groups));
}

// A structured buffer the decal passes fill (copied from by a round when kept for one).
template<typename T>
FRDGBufferRef CSRoadGpuDecals_Structured(FRDGBuilder& GraphBuilder, uint32 Count, const TCHAR* Name, bool bCopied)
{
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(T), FMath::Max(1u, Count));
	if (bCopied) Desc.Usage |= EBufferUsageFlags::SourceCopy;
	return GraphBuilder.CreateBuffer(Desc, Name);
}

// A buffer ReceiversCS fills: zeroed instead when there is no segment for it to run over, as the
// later passes still bind it. bCopied: kept for a round, which copies from it.
template<typename T>
FRDGBufferRef CSRoadGpuDecals_Received(FRDGBuilder& GraphBuilder, const FGpuDecalInput& Decals, uint32 Count, const TCHAR* Name, bool bCopied)
{
	FRDGBufferRef Buffer = CSRoadGpuDecals_Structured<T>(GraphBuilder, Count, Name, bCopied);
	if (Decals.Segments.Num() == 0) GraphBuilder.QueueBufferUpload(Buffer, GpuDetail::Zero);
	return Buffer;
}

// What every decal pass that reads the items binds: the receivers' layout and the items.
FCSRoadDecalParameters CSRoadGpuDecals_Layout(FRDGBuilder& GraphBuilder, const FGpuDecalInput& Decals)
{
	FCSRoadDecalParameters Common;
	Common.NumSegments = uint32(Decals.Segments.Num());
	Common.SegmentGroupsX = uint32(CSRoadGpuDecals_Groups(Common.NumSegments).X);
	Common.Segments = GpuDetail::UploadSRV(GraphBuilder, Decals.Segments, TEXT("CSRoad.ReceiverSegments"));
	Common.ReceiverNodes = GpuDetail::UploadSRV(GraphBuilder, Decals.ReceiverSegments, TEXT("CSRoad.ReceiverNodes"));
	Common.NumItems = uint32(Decals.Items.Num());
	Common.ItemGroupsX = uint32(CSRoadGpuDecals_Groups(Common.NumItems).X);
	Common.Items = GpuDetail::UploadSRV(GraphBuilder, Decals.Items, TEXT("CSRoad.DecalItems"));
	Common.ForceFallback = Decals.bForceFallback ? 1u : 0u;
	return Common;
}

// The road mesh into transient streams, as the decals read it (the tests' blocking runs).
FGpuRoadStreams CSRoadGpuDecals_RecordRoad(FRDGBuilder& GraphBuilder, const FGpuGeometryInput& Geometry, const FGpuRoadMeshInput& Mesh)
{
	const FGpuGeometryOutput GeometryOut = AddGeometryPasses(GraphBuilder, Geometry);
	FGpuRoadMeshTarget Target;
	Target.Positions = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(float), Mesh.NumVertices * 3u), TEXT("CSRoad.TestRoadPositions"));
	Target.Tangents = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), Mesh.NumVertices * 2u), TEXT("CSRoad.TestRoadTangents"));
	Target.TexCoords = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(float), Mesh.NumVertices * 2u), TEXT("CSRoad.TestRoadTexCoords"));
	Target.Colors = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), Mesh.NumVertices), TEXT("CSRoad.TestRoadColors"));
	Target.Indices = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), FMath::Max(1u, Mesh.NumIndices)), TEXT("CSRoad.TestRoadIndices"));
	Target.MaterialIds = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), FMath::Max(1u, Mesh.NumIndices / 3u)), TEXT("CSRoad.TestRoadMaterialIds"));
	Target.VertexCapacity = Mesh.NumVertices;
	Target.IndexCapacity = Mesh.NumIndices;
	AddRoadMeshPasses(GraphBuilder, GeometryOut, Mesh, Target);
	FGpuRoadStreams Road;
	Road.Positions = Target.Positions;
	Road.Tangents = Target.Tangents;
	Road.Indices = Target.Indices;
	return Road;
}

// A typed row buffer (Buffer<float4>, CS_GPU_INSTANCED_ROW_FLOAT4S a row) of a page or a test's.
FRDGBufferRef CSRoadGpuDecals_RowBuffer(FRDGBuilder& GraphBuilder, uint32 Rows, const TCHAR* Name)
{
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateBufferDesc(sizeof(FVector4f), FMath::Max(1u, Rows) * 5u);
	Desc.Usage |= EBufferUsageFlags::SourceCopy;
	return GraphBuilder.CreateBuffer(Desc, Name);
}

// The receivers in the road mesh's graph: triangles of that mesh, or (bCorners) their corners; bKept: copied from by a round.
FGpuDecalReceivers CSRoadGpuDecals_Receivers(FRDGBuilder& GraphBuilder, const FGpuRoadMeshInput& Mesh, const FGpuDecalInput& Decals, const FGpuRoadStreams& Road, bool bCorners, bool bKept)
{
	RDG_EVENT_SCOPE(GraphBuilder, "CSRoadDecalReceivers");
	FGpuDecalReceivers Out;
	if (bCorners) Out.Corners = CSRoadGpuDecals_Received<FVector3f>(GraphBuilder, Decals, Decals.NumReceiverSlots * 3u, TEXT("CSRoad.ReceiverCorners"), bKept);
	else Out.Slots = CSRoadGpuDecals_Received<uint32>(GraphBuilder, Decals, Decals.NumReceiverSlots, TEXT("CSRoad.ReceiverSlots"), false);
	Out.SegmentCounts = CSRoadGpuDecals_Received<uint32>(GraphBuilder, Decals, uint32(Decals.Segments.Num()), TEXT("CSRoad.SegmentCounts"), bKept);
	Out.ChunkBoxes = CSRoadGpuDecals_Received<FVector4f>(GraphBuilder, Decals, Decals.NumReceiverChunks(), TEXT("CSRoad.ReceiverChunkBoxes"), bKept);
	if (Decals.Segments.Num() == 0) return Out;
	FCSRoadDecalParameters Common;
	Common.NumSegments = uint32(Decals.Segments.Num());
	Common.SegmentGroupsX = uint32(CSRoadGpuDecals_Groups(Common.NumSegments).X);
	Common.Segments = GpuDetail::UploadSRV(GraphBuilder, Decals.Segments, TEXT("CSRoad.ReceiverSegments"));
	Common.MeshInstances = GpuDetail::UploadSRV(GraphBuilder, Mesh.Instances, TEXT("CSRoad.DecalMeshInstances"));
	Common.RoadPositions = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(Road.Positions, PF_R32_FLOAT));
	Common.RoadTangents = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(Road.Tangents, PF_R32_UINT));
	Common.RoadIndices = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(Road.Indices, PF_R32_UINT));
	Common.WorldToLocal = Road.WorldToLocal;
	Common.SegmentCountsRW = GraphBuilder.CreateUAV(Out.SegmentCounts);
	Common.ChunkBoxesRW = GraphBuilder.CreateUAV(Out.ChunkBoxes);
	if (bCorners)
	{
		Common.ReceiverCornersRW = GraphBuilder.CreateUAV(Out.Corners);
		CSRoadGpuDecals_AddPass<FCSRoadReceiverCornersCS>(GraphBuilder, Common, Common.NumSegments, RDG_EVENT_NAME("ReceiverCorners"));
	}
	else
	{
		Common.ReceiverSlotsRW = GraphBuilder.CreateUAV(Out.Slots);
		CSRoadGpuDecals_AddPass<FCSRoadReceiversCS>(GraphBuilder, Common, Common.NumSegments, RDG_EVENT_NAME("Receivers"));
	}
	return Out;
}

// The heights over the receivers: over their corners, or (Road, the graph's road mesh) over its triangles.
FRDGBufferRef CSRoadGpuDecals_Fit(FRDGBuilder& GraphBuilder, const FGpuDecalInput& Decals, const FGpuDecalReceivers& Receivers, const FGpuRoadStreams* Road, FRDGBufferRef* OutStats)
{
	RDG_EVENT_SCOPE(GraphBuilder, "CSRoadDecalFit");
	FRDGBufferRef Heights = CSRoadGpuDecals_Structured<float>(GraphBuilder, Decals.NumFitHeights, TEXT("CSRoad.DecalFitHeights"), true);
	FRDGBufferRef Stats = GpuDetail::Zeroed<uint32>(GraphBuilder, 4, TEXT("CSRoad.DecalFitStats"));
	FCSRoadDecalParameters Common = CSRoadGpuDecals_Layout(GraphBuilder, Decals);
	Common.SegmentCounts = GraphBuilder.CreateSRV(Receivers.SegmentCounts);
	Common.ChunkBoxes = GraphBuilder.CreateSRV(Receivers.ChunkBoxes);
	Common.StatsRW = GraphBuilder.CreateUAV(Stats);
	Common.FitHeightsRW = GraphBuilder.CreateUAV(Heights);
	// A heights buffer the pass does not reach in full (no projected or clipped item) is still read.
	if (Decals.NumFitHeights == 0) AddClearUAVPass(GraphBuilder, Common.FitHeightsRW, 0u);
	if (Receivers.Corners)
	{
		Common.ReceiverCorners = GraphBuilder.CreateSRV(Receivers.Corners);
		CSRoadGpuDecals_AddPass<FCSRoadDecalFitCornersCS>(GraphBuilder, Common, Common.NumItems, RDG_EVENT_NAME("DecalFitCorners"));
	}
	else if (Road && Receivers.Slots)
	{
		Common.ReceiverSlots = GraphBuilder.CreateSRV(Receivers.Slots);
		Common.RoadPositions = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(Road->Positions, PF_R32_FLOAT));
		Common.RoadTangents = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(Road->Tangents, PF_R32_UINT));
		Common.RoadIndices = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(Road->Indices, PF_R32_UINT));
		Common.WorldToLocal = Road->WorldToLocal;
		CSRoadGpuDecals_AddPass<FCSRoadDecalFitCS>(GraphBuilder, Common, Common.NumItems, RDG_EVENT_NAME("DecalFit"));
	}
	// Neither: nothing to land on.
	else if (Decals.NumFitHeights > 0) AddClearUAVPass(GraphBuilder, Common.FitHeightsRW, 0x7FC00000u);
	if (OutStats) *OutStats = Stats;
	return Heights;
}
}

FGpuDecalReceivers AddDecalReceiverPasses(FRDGBuilder& GraphBuilder, const FGpuRoadMeshInput& Mesh, const FGpuDecalInput& Decals, const FGpuRoadStreams& Road)
{
	// Kept as corners for the round's fit, a later graph (CityEditGpu B3).
	const bool bRound = Decals.Gathered.IsValid();
	const FGpuDecalReceivers Out = CSRoadGpuDecals_Receivers(GraphBuilder, Mesh, Decals, Road, bRound, bRound);
	if (bRound)
	{
		GraphBuilder.QueueBufferExtraction(Out.Corners, &Decals.Gathered->Corners);
		GraphBuilder.QueueBufferExtraction(Out.SegmentCounts, &Decals.Gathered->SegmentCounts);
		GraphBuilder.QueueBufferExtraction(Out.ChunkBoxes, &Decals.Gathered->ChunkBoxes);
	}
	return Out;
}

FRDGBufferRef AddDecalFitPasses(FRDGBuilder& GraphBuilder, const FGpuRoadMeshInput& Mesh, const FGpuDecalInput& Decals, const FGpuRoadStreams& Road, const FGpuDecalReceivers& Receivers,
	FRDGBufferRef* OutStats)
{
	// The round fits them, with the other tiles written with them.
	if (Decals.Gathered.IsValid()) return nullptr;
	return CSRoadGpuDecals_Fit(GraphBuilder, Decals, Receivers, &Road, OutStats);
}

FRDGBufferRef AddDecalFitPasses(FRDGBuilder& GraphBuilder, const FGpuDecalInput& Decals, const FGpuDecalReceivers& Receivers, FRDGBufferRef* OutStats)
{
	return CSRoadGpuDecals_Fit(GraphBuilder, Decals, Receivers, nullptr, OutStats);
}

bool RunDecalFitBlocking(const FGpuGeometryInput& Geometry, const FGpuRoadMeshInput& Mesh, const FGpuDecalInput& Decals, TArray<float>& OutHeights, FString& OutError, FGpuDecalStats* OutStats,
	bool bAsRound)
{
	if (Mesh.NeedsRefinementCounts() || Mesh.NumVertices == 0)
	{
		OutError = TEXT("The road mesh is empty or has no refinement counts");
		return false;
	}
	if (Decals.Gathered.IsValid())
	{
		OutError = TEXT("The decal input leaves its receivers for a round (FGpuDecalInput::Gathered): a blocking run fits them itself");
		return false;
	}
	OutHeights.SetNumZeroed(int32(FMath::Max(1u, Decals.NumFitHeights)));
	uint32 Stats[4] = {};
	const TArray<TPair<void*, uint32>> Targets = { { OutHeights.GetData(), uint32(OutHeights.Num() * sizeof(float)) }, { Stats, uint32(sizeof(Stats)) } };
	if (!RunGraphBlocking([&](FRDGBuilder& GraphBuilder)
		{
			const FGpuRoadStreams Road = CSRoadGpuDecals_RecordRoad(GraphBuilder, Geometry, Mesh);
			const FGpuDecalReceivers Receivers = CSRoadGpuDecals_Receivers(GraphBuilder, Mesh, Decals, Road, bAsRound, false);
			FRDGBufferRef StatsBuffer = nullptr;
			const FRDGBufferRef Heights = CSRoadGpuDecals_Fit(GraphBuilder, Decals, Receivers, bAsRound ? nullptr : &Road, &StatsBuffer);
			return TArray<FRDGBufferRef>{ Heights, StatsBuffer };
		}, Targets))
	{
		OutError = TEXT("The GPU decal fit readback did not complete");
		return false;
	}
	OutHeights.SetNum(int32(Decals.NumFitHeights));
	if (OutStats)
	{
		OutStats->InMemoryRuns = Stats[0];
		OutStats->PerRunGrids = Stats[1];
	}
	return true;
}

void FDecalPlacement::Make(const FGpuDecalInput& Decals, const FTransform& NetworkToWorld)
{
	Places.SetNumUninitialized(Decals.Items.Num());
	Rows.SetNumZeroed(Decals.Items.Num());
	for (int32 Index = 0; Index < Decals.Items.Num(); Index++) Places[Index] = FVector4f(FVector3f(NetworkToWorld.TransformPosition(DecalToUnreal(Decals.Items[Index].Curve.a))), 0.0f);
	// The network's x, y (up) and z, a metre each, in the world: DecalToUnreal's axes (x, -z, y) times 100 through the transform.
	const FVector X = NetworkToWorld.TransformVector(FVector(100.0, 0.0, 0.0));
	const FVector Y = NetworkToWorld.TransformVector(FVector(0.0, 0.0, 100.0));
	const FVector Z = NetworkToWorld.TransformVector(FVector(0.0, -100.0, 0.0));
	ToWorld[0] = FVector4f(float(X.X), float(Y.X), float(Z.X), 0.0f);
	ToWorld[1] = FVector4f(float(X.Y), float(Y.Y), float(Z.Y), 0.0f);
	ToWorld[2] = FVector4f(float(X.Z), float(Y.Z), float(Z.Z), 0.0f);
	DecalScale = float(NetworkToWorld.GetScale3D().GetAbsMax());
	HeightScale = float(100.0 * NetworkToWorld.GetScale3D().Z);
}

void AddDecalInstancePasses(FRDGBuilder& GraphBuilder, const FGpuDecalInput& Decals, FRDGBufferRef Heights, const FDecalPlacement& Placement, TArrayView<const FDecalPageTarget> Pages)
{
	bool bPieces = false;
	bool bAny = false;
	for (const FDecalPageTarget& Page : Pages)
	{
		bPieces |= Page.Pieces.Num() > 0;
		bAny |= Page.Pieces.Num() > 0 || Page.Hide.Num() > 0;
	}
	if (!bAny) return;
	RDG_EVENT_SCOPE(GraphBuilder, "CSRoadDecalInstances");
	// The row buffers a page has not (a strip page's three): bound, never reached (NumVariants).
	FRDGBufferRef Unused[3];
	for (FRDGBufferRef& Buffer : Unused) Buffer = CSRoadGpuDecals_RowBuffer(GraphBuilder, 1u, TEXT("CSRoad.DecalRowsUnused"));
	auto PageParameters = [&](FCSRoadDecalParameters& Out, const FDecalPageTarget& Page)
	{
		Out.NumVariants = uint32(FMath::Clamp(Page.NumVariants, 1, int32(DecalVariants)));
		Out.CustomDataStride = Page.CustomDataStride;
		FRDGBufferUAVRef* Rows[4] = { &Out.RowsRW0, &Out.RowsRW1, &Out.RowsRW2, &Out.RowsRW3 };
		for (int32 Variant = 0; Variant < 4; Variant++)
		{
			FRDGBufferRef Buffer = Variant < int32(Out.NumVariants) && Page.Rows[Variant] ? Page.Rows[Variant] : Unused[FMath::Max(Variant - 1, 0)];
			*Rows[Variant] = GraphBuilder.CreateUAV(Buffer, PF_A32B32G32R32F);
		}
	};

	// The hidden rows first: a row given up and taken again in the same round is written after.
	for (const FDecalPageTarget& Page : Pages)
	{
		if (Page.Hide.Num() == 0) continue;
		FCSRoadDecalParameters Hide;
		PageParameters(Hide, Page);
		Hide.HideRows = GpuDetail::UploadSRV(GraphBuilder, Page.Hide, TEXT("CSRoad.DecalHideRows"));
		Hide.NumHideRows = uint32(Page.Hide.Num());
		const uint32 Groups = CSRoadGpuDecals_ThreadGroups(Hide.NumHideRows);
		Hide.HideGroupsX = uint32(CSRoadGpuDecals_Groups(Groups).X);
		CSRoadGpuDecals_AddPass<FCSRoadDecalHideCS>(GraphBuilder, Hide, Groups, RDG_EVENT_NAME("DecalHide"));
	}
	if (!bPieces || Decals.Items.Num() == 0) return;

	// The columns each fitted grid draws.
	FCSRoadDecalParameters Common;
	Common.NumItems = uint32(Decals.Items.Num());
	Common.Items = GpuDetail::UploadSRV(GraphBuilder, Decals.Items, TEXT("CSRoad.DecalItems"));
	if (!Heights)
	{
		Heights = CSRoadGpuDecals_Structured<float>(GraphBuilder, 1u, TEXT("CSRoad.DecalFitHeightsNone"), false);
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Heights), 0x7FC00000u);
	}
	Common.FitHeights = GraphBuilder.CreateSRV(Heights);
	Common.HeightScale = Placement.HeightScale;
	const uint32 ItemGroups = CSRoadGpuDecals_ThreadGroups(Common.NumItems);
	Common.ItemThreadGroupsX = uint32(CSRoadGpuDecals_Groups(ItemGroups).X);
	FRDGBufferRef Columns = CSRoadGpuDecals_Structured<uint32>(GraphBuilder, Common.NumItems, TEXT("CSRoad.DecalColumns"), false);
	{
		FCSRoadDecalParameters Choose = Common;
		Choose.ItemColumnsRW = GraphBuilder.CreateUAV(Columns);
		CSRoadGpuDecals_AddPass<FCSRoadDecalColumnsCS>(GraphBuilder, Choose, ItemGroups, RDG_EVENT_NAME("DecalColumns"));
	}

	// Each page's pieces.
	Common.ItemColumns = GraphBuilder.CreateSRV(Columns);
	Common.ItemPlaces = GpuDetail::UploadSRV(GraphBuilder, Placement.Places, TEXT("CSRoad.DecalPlaces"));
	Common.ItemRows = GpuDetail::UploadSRV(GraphBuilder, Placement.Rows, TEXT("CSRoad.DecalItemRows"));
	Common.NetworkToWorldX = Placement.ToWorld[0];
	Common.NetworkToWorldY = Placement.ToWorld[1];
	Common.NetworkToWorldZ = Placement.ToWorld[2];
	Common.DecalScale = Placement.DecalScale;
	for (const FDecalPageTarget& Page : Pages)
	{
		if (Page.Pieces.Num() == 0 || !Page.CustomData) continue;
		FCSRoadDecalParameters Write = Common;
		PageParameters(Write, Page);
		Write.CustomDataRW = GraphBuilder.CreateUAV(Page.CustomData, PF_R32_FLOAT);
		Write.Pieces = GpuDetail::UploadSRV(GraphBuilder, Page.Pieces, TEXT("CSRoad.DecalPieces"));
		Write.NumPieces = uint32(Page.Pieces.Num());
		const uint32 Groups = CSRoadGpuDecals_ThreadGroups(Write.NumPieces);
		Write.PieceGroupsX = uint32(CSRoadGpuDecals_Groups(Groups).X);
		CSRoadGpuDecals_AddPass<FCSRoadDecalWriteCS>(GraphBuilder, Write, Groups, RDG_EVENT_NAME("DecalWrite"));
	}
}

bool RunDecalInstancesBlocking(const FGpuGeometryInput& Geometry, const FGpuRoadMeshInput& Mesh, const FGpuDecalInput& Decals, const FTransform& NetworkToWorld,
	TArray<FDecalItemInstances>& OutItems, FString& OutError, TArray<float>* OutHeights)
{
	OutItems.Reset();
	if (Mesh.NeedsRefinementCounts() || Mesh.NumVertices == 0)
	{
		OutError = TEXT("The road mesh is empty or has no refinement counts");
		return false;
	}
	if (Decals.Gathered.IsValid())
	{
		OutError = TEXT("The decal input leaves its receivers for a round (FGpuDecalInput::Gathered): a blocking run fits them itself");
		return false;
	}
	// A page for the items of each material slot, priority and kind, their pieces in item order.
	struct FTestPage
	{
		bool bFitted = false;
		uint32 Capacity = 0;
		TArray<FUintVector2> Pieces;
		TArray<FVector4f> Rows[DecalVariants];
		TArray<float> CustomData;
	};
	FDecalPlacement Placement;
	Placement.Make(Decals, NetworkToWorld);
	TMap<FIntVector, int32> PageOf;
	TArray<FTestPage> Pages;
	TArray<int32> ItemPage;
	ItemPage.Init(INDEX_NONE, Decals.Items.Num());
	for (int32 Index = 0; Index < Decals.Items.Num(); Index++)
	{
		const FGpuDecalItem& Item = Decals.Items[Index];
		const bool bFitted = Item.Kind != uint32(EDecalKind::Strip);
		const int32 Page = PageOf.FindOrAdd(FIntVector(int32(Item.MaterialSlot), DecalPriority(Item), bFitted ? 1 : 0), Pages.Num());
		if (Page == Pages.Num()) Pages.AddDefaulted_GetRef().bFitted = bFitted;
		ItemPage[Index] = Page;
		FTestPage& Into = Pages[Page];
		Placement.Rows[Index] = Into.Capacity;
		const int32 Pieces = FMath::DivideAndRoundUp(FMath::Max(int32(Item.Rows), 1), DecalStripRows);
		for (int32 Piece = 0; Piece < Pieces; Piece++) Into.Pieces.Add(FUintVector2(uint32(Index), uint32(Piece)));
		Into.Capacity += uint32(Pieces);
	}
	// What comes back: each page's row buffers and custom data, then the heights.
	TArray<float> Heights;
	Heights.SetNumZeroed(int32(FMath::Max(1u, Decals.NumFitHeights)));
	TArray<TPair<void*, uint32>> Targets;
	for (FTestPage& Page : Pages)
	{
		const int32 Variants = Page.bFitted ? DecalVariants : 1;
		for (int32 Variant = 0; Variant < Variants; Variant++)
		{
			Page.Rows[Variant].SetNumZeroed(int32(FMath::Max(1u, Page.Capacity) * 5u));
			Targets.Add({ Page.Rows[Variant].GetData(), uint32(Page.Rows[Variant].Num() * sizeof(FVector4f)) });
		}
		Page.CustomData.SetNumZeroed(int32(FMath::Max(1u, Page.Capacity) * uint32(Page.bFitted ? DecalFittedFloats : DecalData::Count)));
		Targets.Add({ Page.CustomData.GetData(), uint32(Page.CustomData.Num() * sizeof(float)) });
	}
	Targets.Add({ Heights.GetData(), uint32(Heights.Num() * sizeof(float)) });
	if (!RunGraphBlocking([&](FRDGBuilder& GraphBuilder)
		{
			const FGpuRoadStreams Road = CSRoadGpuDecals_RecordRoad(GraphBuilder, Geometry, Mesh);
			const FGpuDecalReceivers Receivers = CSRoadGpuDecals_Receivers(GraphBuilder, Mesh, Decals, Road, false, false);
			const FRDGBufferRef Fitted = CSRoadGpuDecals_Fit(GraphBuilder, Decals, Receivers, &Road, nullptr);
			TArray<FDecalPageTarget> PageTargets;
			TArray<FRDGBufferRef> Read;
			for (const FTestPage& Page : Pages)
			{
				FDecalPageTarget& Target = PageTargets.AddDefaulted_GetRef();
				Target.NumVariants = Page.bFitted ? DecalVariants : 1;
				Target.CustomDataStride = uint32(Page.bFitted ? DecalFittedFloats : DecalData::Count);
				for (int32 Variant = 0; Variant < Target.NumVariants; Variant++)
				{
					Target.Rows[Variant] = CSRoadGpuDecals_RowBuffer(GraphBuilder, Page.Capacity, TEXT("CSRoad.TestDecalRows"));
					AddClearUAVFloatPass(GraphBuilder, GraphBuilder.CreateUAV(Target.Rows[Variant], PF_A32B32G32R32F), -1.0f);
					Read.Add(Target.Rows[Variant]);
				}
				FRDGBufferDesc DataDesc = FRDGBufferDesc::CreateBufferDesc(sizeof(float), FMath::Max(1u, Page.Capacity) * Target.CustomDataStride);
				DataDesc.Usage |= EBufferUsageFlags::SourceCopy;
				Target.CustomData = GraphBuilder.CreateBuffer(DataDesc, TEXT("CSRoad.TestDecalData"));
				AddClearUAVFloatPass(GraphBuilder, GraphBuilder.CreateUAV(Target.CustomData, PF_R32_FLOAT), 0.0f);
				Read.Add(Target.CustomData);
				Target.Pieces = Page.Pieces;
			}
			AddDecalInstancePasses(GraphBuilder, Decals, Fitted, Placement, PageTargets);
			Read.Add(Fitted);
			return Read;
		}, Targets))
	{
		OutError = TEXT("The GPU decal instances' readback did not complete");
		return false;
	}
	// Each item's pieces from its page: a fitted grid's from the row buffer of the column choice it was drawn with.
	OutItems.SetNum(Decals.Items.Num());
	for (int32 Index = 0; Index < Decals.Items.Num(); Index++)
	{
		const FGpuDecalItem& Item = Decals.Items[Index];
		const FTestPage& Page = Pages[ItemPage[Index]];
		FDecalItemInstances& Out = OutItems[Index];
		const int32 Pieces = FMath::DivideAndRoundUp(FMath::Max(int32(Item.Rows), 1), DecalStripRows);
		const int32 Stride = Page.bFitted ? DecalFittedFloats : DecalData::Count;
		for (int32 Piece = 0; Piece < Pieces; Piece++)
		{
			const int32 Row = int32(Placement.Rows[Index]) + Piece;
			int32 Variant = 0;
			if (Page.bFitted)
			{
				Variant = INDEX_NONE;
				for (int32 Candidate = 0; Candidate < DecalVariants && Variant == INDEX_NONE; Candidate++) if (Page.Rows[Candidate][Row * 5 + 3].W >= 0.0f) Variant = Candidate;
				if (Variant == INDEX_NONE)
				{
					OutError = FString::Printf(TEXT("Item %d's piece %d is hidden in every row buffer of its page"), Index, Piece);
					return false;
				}
				const int32 Columns = DecalFitColumnChoices[Variant];
				if (Piece > 0 && Columns != Out.Columns)
				{
					OutError = FString::Printf(TEXT("Item %d's pieces were drawn with %d and %d columns"), Index, Out.Columns, Columns);
					return false;
				}
				Out.Columns = Columns;
			}
			const TArray<FVector4f>& Rows = Page.Rows[Variant];
			Out.Floats = Page.bFitted ? DecalData::FittedCount(Out.Columns) : DecalData::Count;
			Out.Origins.Add(FVector(Rows[Row * 5 + 3].X, Rows[Row * 5 + 3].Y, Rows[Row * 5 + 3].Z));
			Out.Sizes.Add(FVector(Rows[Row * 5 + 0].X, Rows[Row * 5 + 1].Y, Rows[Row * 5 + 2].Z));
			Out.Data.Append(Page.CustomData.GetData() + Row * Stride, Out.Floats);
		}
	}
	if (OutHeights)
	{
		*OutHeights = MoveTemp(Heights);
		OutHeights->SetNum(int32(Decals.NumFitHeights));
	}
	return true;
}

void FDecalFitReadback::Enqueue(FRDGBuilder& GraphBuilder, FRDGBufferRef InHeights, uint32 NumHeights)
{
	// Left for the round to fit (the network actor's way): nothing to keep.
	if (!InHeights || NumHeights == 0) return;
	GraphBuilder.QueueBufferExtraction(InHeights, &Heights);
}

void FDecalFitReadback::Take(const FGpuDecalInput& Written)
{
	Decals.Items = Written.Items;
	Decals.ItemBlocks.Reset();
	Decals.NumBlocks = Written.NumBlocks;
	Decals.MaterialSlots = Written.MaterialSlots;
	Decals.ReceiverNodes = Written.ReceiverNodes;
	Decals.ReceiverSegments = Written.ReceiverSegments;
	Decals.Segments = Written.Segments;
	Decals.NumReceiverSlots = Written.NumReceiverSlots;
	Decals.NumFitHeights = Written.NumFitHeights;
	Decals.bForceFallback = Written.bForceFallback;
	Decals.Gathered = Written.Gathered;
}
}
