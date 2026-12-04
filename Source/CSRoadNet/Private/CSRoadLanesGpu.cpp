#include "CSRoadLanesGpu.h"

#include "CSRoadGpuShaders.h"
#include "CSRoadNet.h"
#include "CSRoadTiles.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/ScopeLock.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "RHIGPUReadback.h"
#include "ShaderParameterStruct.h"

static TAutoConsoleVariable<int32> CVarCSRoadLanesGpu(TEXT("CSRoad.LanesGpu"), 1,
	TEXT("1 (the default since 12-03): the traffic drives on a lane table on the GPU, updated road by road as edits land (CSRoadLanesGpu.h); 0: on the CPU's lanes, uploaded with the preview."));

// The passes of CSRoadLanes.usf (CSRoadLanesGpu.h), each its own LANES_PASS and its own parameters.
#define CSROADLANES_SHADER(Pass) \
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); } \
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment) \
	{ \
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment); \
		OutEnvironment.SetDefine(TEXT("LANES_PASS"), Pass); \
	}

class FCSRoadLanesPrepareCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadLanesPrepareCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadLanesPrepareCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LanesPrepare)
		SHADER_PARAMETER(uint32, LanesNumPrepare)
		SHADER_PARAMETER(uint32, LanesSerial)
		SHADER_PARAMETER(uint32, LanesNumLanes)
		SHADER_PARAMETER(uint32, LanesNumNodes)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<FLaneRecord>, LanesRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint2>, LanesKeysRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint2>, LanesTagsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint2>, LanesOldKeysRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LanesNodeFlagsRW)
	END_SHADER_PARAMETER_STRUCT()

	CSROADLANES_SHADER(0)
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadLanesPrepareCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadLanes.usf", "LanesPrepareCS", SF_Compute);

class FCSRoadLanesEdgeCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadLanesEdgeCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadLanesEdgeCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LanesRoadInfo)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LanesLaneInfo)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<EdgeGeometry>, LanesEdgeGeometry)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint2>, LanesEdgeJobs)
		SHADER_PARAMETER(uint32, LanesNumEdgeJobs)
		SHADER_PARAMETER(uint32, LanesNumLanes)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<FLaneRecord>, LanesRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, LanesCurvesRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, LanesDistancesRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint2>, LanesKeysRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LanesErrorsRW)
	END_SHADER_PARAMETER_STRUCT()

	CSROADLANES_SHADER(1)
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadLanesEdgeCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadLanes.usf", "LanesEdgeCS", SF_Compute);

class FCSRoadLanesNodeCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadLanesNodeCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadLanesNodeCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LanesRoadInfo)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LanesLaneInfo)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<EdgeGeometry>, LanesEdgeGeometry)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LanesNodeJobs)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LanesNodeRoads)
		SHADER_PARAMETER(uint32, LanesNumNodeJobs)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LanesDescriptionsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LanesNodeCountsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LanesNodeFlagsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LanesErrorsRW)
	END_SHADER_PARAMETER_STRUCT()

	CSROADLANES_SHADER(2)
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadLanesNodeCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadLanes.usf", "LanesNodeCS", SF_Compute);

class FCSRoadLanesConnectorCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadLanesConnectorCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadLanesConnectorCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LanesConnectorJobs)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LanesNodeCounts)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LanesDescriptions)
		SHADER_PARAMETER(uint32, LanesNumConnectorJobs)
		SHADER_PARAMETER(uint32, LanesNumLanes)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<FLaneRecord>, LanesRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, LanesCurvesRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, LanesDistancesRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint2>, LanesKeysRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LanesErrorsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LanesNextRW)
	END_SHADER_PARAMETER_STRUCT()

	CSROADLANES_SHADER(3)
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadLanesConnectorCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadLanes.usf", "LanesConnectorCS", SF_Compute);

class FCSRoadLanesSuccessorCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadLanesSuccessorCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadLanesSuccessorCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LanesRoadInfo)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LanesLaneInfo)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LanesNodeJobs)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LanesNodeRoads)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LanesConnectorJobs)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LanesNodeCounts)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LanesDescriptions)
		SHADER_PARAMETER(uint32, LanesNumNodeJobs)
		SHADER_PARAMETER(uint32, LanesNumLanes)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<FLaneRecord>, LanesRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LanesNextRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LanesErrorsRW)
	END_SHADER_PARAMETER_STRUCT()

	CSROADLANES_SHADER(4)
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadLanesSuccessorCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadLanes.usf", "LanesSuccessorCS", SF_Compute);

class FCSRoadLanesCountCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadLanesCountCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadLanesCountCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FLaneRecord>, LanesIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LanesNextIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LanesNodeFlagsIn)
		SHADER_PARAMETER(uint32, LanesNumLanes)
		SHADER_PARAMETER(uint32, LanesNumNodes)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LanesCountsRW)
	END_SHADER_PARAMETER_STRUCT()

	CSROADLANES_SHADER(5)
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadLanesCountCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadLanes.usf", "LanesCountCS", SF_Compute);

#undef CSROADLANES_SHADER

namespace CSRoad
{
namespace
{
// CSRoadLanes.usf: threads a group, uint4 a connector's description, uint a stats block (counts or errors).
constexpr int32 CSRoadLanes_Group = 64;
constexpr uint32 CSRoadLanes_Description = 6;
constexpr uint32 CSRoadLanes_StatBlock = LanesStatWords / 2;
// FRoadLanes::Build's passenger-car lanes (CSRoadLanes.cpp:98).
constexpr uint32 CSRoadLanes_Selected = LaneFlags_Road | LaneFlags_Master | LaneFlags_Parking | LaneFlags_Utility | LaneFlags_BicyclesOnly | LaneFlags_Virtual;

uint32 CSRoadLanes_Bits(float Value)
{
	uint32 Bits;
	FMemory::Memcpy(&Bits, &Value, sizeof(Bits));
	return Bits;
}

FIntVector CSRoadLanes_Groups(int64 Threads)
{
	return FComputeShaderUtils::GetGroupCount(int32(FMath::Clamp<int64>(Threads, 1, int64(LanesMaxSlots))), CSRoadLanes_Group);
}

// A road's lanes as FRoadLanes::Build makes them (CSRoadLanes.cpp:104-130): (definition, twin), its edge composition's road lanes in order, a
// two-way one twice.
void CSRoadLanes_OfRoad(const FRoadInstance& Road, TArray<FIntPoint>& Out)
{
	Out.Reset();
	if (!Road.EdgeComposition) return;
	const TArray<NetCompositionLane>& Definitions = Road.EdgeComposition->Lanes;
	for (int32 K = 0; K < Definitions.Num(); K++)
	{
		if ((Definitions[K].m_Flags & CSRoadLanes_Selected) != LaneFlags_Road) continue;
		Out.Add(FIntPoint(K, 0));
		if ((Definitions[K].m_Flags & LaneFlags_Twoway) != 0) Out.Add(FIntPoint(K, 1));
	}
}

// Whether the lane runs along its edge (CSRoadLanes.cpp:107-127).
bool CSRoadLanes_Forward(const NetCompositionLane& Definition, int32 Twin)
{
	return ((Definition.m_Flags & LaneFlags_Invert) != 0) == (Twin != 0);
}

// What the passes read of a node's composition: its flags and its surface's lowest point.
FUintVector4 CSRoadLanes_Composition(const FComposition& Composition)
{
	const NetCompositionData& Data = Composition.Data;
	return FUintVector4(Data.m_Flags.m_General, Data.m_Flags.m_Left, Data.m_Flags.m_Right, CSRoadLanes_Bits(Data.m_SurfaceHeight.min));
}

// Where a road's lanes can be: its curve's control points grown by half its width (network cm, as FLaneTable::Bounds).
FBox CSRoadLanes_RoadBounds(const FGraph& Graph, const FRoadInstance& Road)
{
	FBox Box(ForceInit);
	if (!Graph.CurveData.IsValidIndex(Road.Entity)) return Box;
	const Bezier4x3& Curve = Graph.CurveData[Road.Entity].m_Bezier;
	for (const float3& P : { Curve.a, Curve.b, Curve.c, Curve.d }) Box += FVector(P.x, -P.z, P.y) * 100.0;
	return Box.ExpandBy(Road.EdgeComposition ? double(Road.EdgeComposition->Data.m_Width) * 50.0 : 0.0);
}

// Whether the sub-graph's roads at a node (At, Graph.Roads indices) are the network's there.
bool CSRoadLanes_SameRoads(const FTileNetwork& Network, uint64 Node, const TArray<int32>& At, const TArray<FLaneRoadKeys>& Keys)
{
	const TArray<int32>* Specs = Network.At(Node);
	if ((Specs ? Specs->Num() : 0) != At.Num()) return false;
	for (const int32 R : At)
	{
		if (!Specs->ContainsByPredicate([&Network, &Keys, R](int32 Spec) { return Network.Roads.IsValidIndex(Spec) && Network.Roads[Spec].Key == Keys[R].Key; })) return false;
	}
	return true;
}

// The buffer grown to Wanted slots of PerSlot elements of Stride bytes: cleared, what it held copied; registered as it is when it has room.
FRDGBufferRef CSRoadLanes_Grow(FRDGBuilder& GraphBuilder, TRefCountPtr<FRDGPooledBuffer>& Pooled, uint32 Held, uint32 Wanted, uint32 Stride, uint32 PerSlot, const TCHAR* Name)
{
	const FRDGBufferRef Old = Pooled.IsValid() ? GraphBuilder.RegisterExternalBuffer(Pooled, Name) : FRDGBufferRef(nullptr);
	if (Old && Held >= Wanted) return Old;
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(Stride, FMath::Max(Wanted, 1u) * PerSlot);
	Desc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Grown = GraphBuilder.CreateBuffer(Desc, Name);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Grown), 0u);
	if (Old && Held > 0) AddCopyBufferPass(GraphBuilder, Grown, 0, Old, 0, uint64(Held) * PerSlot * Stride);
	GraphBuilder.QueueBufferExtraction(Grown, &Pooled);
	return Grown;
}

template<typename T>
FRDGBufferSRVRef CSRoadLanes_Upload(FRDGBuilder& GraphBuilder, const TArray<T>& Rows, const TCHAR* Name)
{
	return GraphBuilder.CreateSRV(GpuDetail::Upload(GraphBuilder, Rows, Name));
}

// The counts and the errors side by side (LanesStatWords), for a readback.
FRDGBufferRef CSRoadLanes_StatsStaging(FRDGBuilder& GraphBuilder, const FLanesGpuData& D)
{
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), LanesStatWords);
	Desc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Staging = GraphBuilder.CreateBuffer(Desc, TEXT("CSRoadLanes.StatsStaging"));
	AddCopyBufferPass(GraphBuilder, Staging, 0, GraphBuilder.RegisterExternalBuffer(D.Counts), 0, CSRoadLanes_StatBlock * sizeof(uint32));
	AddCopyBufferPass(GraphBuilder, Staging, CSRoadLanes_StatBlock * sizeof(uint32), GraphBuilder.RegisterExternalBuffer(D.Errors), 0, CSRoadLanes_StatBlock * sizeof(uint32));
	return Staging;
}

// The stats that came back since, if any (render thread).
void CSRoadLanes_LandStats(FLanesGpuData& D)
{
	if (!D.bStatsPending || !D.StatsReadback || !D.StatsReadback->IsReady()) return;
	if (const uint32* Words = static_cast<const uint32*>(D.StatsReadback->Lock(LanesStatWords * sizeof(uint32))))
	{
		FScopeLock Lock(&D.Lock);
		D.Landed.SetNumUninitialized(LanesStatWords);
		FMemory::Memcpy(D.Landed.GetData(), Words, LanesStatWords * sizeof(uint32));
		D.LandedSerial = D.StatsSerial;
		D.bLanded = true;
		D.StatsReadback->Unlock();
	}
	D.bStatsPending = false;
}

FLanesStats CSRoadLanes_Stats(TConstArrayView<uint32> Words, uint32 Serial)
{
	FLanesStats Out;
	if (Words.Num() < int32(LanesStatWords)) return Out;
	Out.Lanes = int32(Words[0]);
	Out.Driveable = int32(Words[1]);
	Out.Connectors = int32(Words[2]);
	Out.Joins = int32(Words[3]);
	Out.DeadEnds = int32(Words[4]);
	Out.Dangling = int32(Words[5]);
	Out.SignalNodes = int32(Words[6]);
	Out.EdgeLanes = int32(Words[7]);
	Out.SuccessorOverflow = int32(Words[CSRoadLanes_StatBlock + 0]);
	Out.ConnectorOverflow = int32(Words[CSRoadLanes_StatBlock + 1]);
	Out.LaneOverflow = int32(Words[CSRoadLanes_StatBlock + 2]);
	Out.NonFinite = int32(Words[CSRoadLanes_StatBlock + 3]);
	Out.Serial = Serial;
	return Out;
}

// A buffer of the table read back whole, blocking (tests); empty when it has none.
TArray<uint8> CSRoadLanes_ReadSync(const TSharedPtr<FLanesGpuData, ESPMode::ThreadSafe>& Data, TFunction<TRefCountPtr<FRDGPooledBuffer>(const FLanesGpuData&)> Pick)
{
	TArray<uint8> Out;
	ENQUEUE_RENDER_COMMAND(CSRoadLanesReadForTest)([Data, Pick = MoveTemp(Pick), &Out](FRHICommandListImmediate& RHICmdList)
	{
		const TRefCountPtr<FRDGPooledBuffer> Buffer = Pick(*Data);
		if (!Buffer.IsValid()) return;
		const uint32 Bytes = uint32(Buffer->Desc.GetSize());
		FRHIGPUBufferReadback Readback(TEXT("CSRoadLanes.ReadForTest"));
		{
			FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadLanes.ReadForTest"));
			AddEnqueueCopyPass(GraphBuilder, &Readback, GraphBuilder.RegisterExternalBuffer(Buffer), Bytes);
			GraphBuilder.Execute();
		}
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !Readback.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const void* Mapped = Readback.Lock(Bytes))
		{
			Out.SetNumUninitialized(int32(Bytes));
			FMemory::Memcpy(Out.GetData(), Mapped, Bytes);
			Readback.Unlock();
		}
	});
	FlushRenderingCommands();
	return Out;
}

template<typename T>
void CSRoadLanes_ReadArray(const TSharedPtr<FLanesGpuData, ESPMode::ThreadSafe>& Data, TFunction<TRefCountPtr<FRDGPooledBuffer>(const FLanesGpuData&)> Pick, uint64 Count, TArray<T>& Out)
{
	const TArray<uint8> Bytes = CSRoadLanes_ReadSync(Data, MoveTemp(Pick));
	const int64 Num = FMath::Min<int64>(Bytes.Num() / int64(sizeof(T)), int64(Count));
	Out.SetNumUninitialized(int32(Num));
	if (Num > 0) FMemory::Memcpy(Out.GetData(), Bytes.GetData(), size_t(Num) * sizeof(T));
}

// One update on the render thread (FLanesGpu::Update): the table grown to the capacities asked for, the passes in order, then After.
struct FCSRoadLanes_Update
{
	TSharedPtr<FLanesGpuData, ESPMode::ThreadSafe> Data;
	FPooledGeometry Geometry;
	uint32 Serial = 0;
	uint32 LaneCapacity = 0;
	uint32 NodeCapacity = 0;
	uint32 NumLanes = 0;
	uint32 NumNodes = 0;
	// CSRoadLanes.usf's inputs (their layouts there).
	TArray<FUintVector4> Prepare;
	TArray<FUintVector4> RoadInfo;
	TArray<FUintVector4> LaneInfo;
	TArray<FUintVector2> EdgeJobs;
	TArray<FUintVector4> NodeJobs;
	TArray<uint32> NodeRoads;
	TArray<FUintVector4> ConnectorJobs;
	// The groups written or removed (a group: its first new slot in GroupSlots, how many, removed) for After.
	TArray<FUintVector4> GroupTable;
	TArray<uint32> GroupSlots;
	FLanesAfter After;

	void Run(FRHICommandListImmediate& RHICmdList);
};

void FCSRoadLanes_Update::Run(FRHICommandListImmediate& RHICmdList)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoadLanes_Gpu);
	FLanesGpuData& D = *Data;
	CSRoadLanes_LandStats(D);
	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadLanes.Update"));
	const uint32 HeldLanes = D.LaneCapacity;
	const uint32 HeldNodes = D.NodeCapacity;
	const uint32 Lanes = FMath::Max(LaneCapacity, HeldLanes);
	const uint32 Nodes = FMath::Max(NodeCapacity, HeldNodes);
	const FRDGBufferRef LaneBuffer = CSRoadLanes_Grow(GraphBuilder, D.Lanes, HeldLanes, Lanes, sizeof(FGpuLane), 1u, TEXT("CSRoadLanes.Lanes"));
	const FRDGBufferRef NextBuffer = CSRoadLanes_Grow(GraphBuilder, D.Next, HeldLanes, Lanes, sizeof(uint32), LanesSuccessors, TEXT("CSRoadLanes.Next"));
	const FRDGBufferRef CurveBuffer = CSRoadLanes_Grow(GraphBuilder, D.Curves, HeldLanes, Lanes, sizeof(FVector4f), LanesCurves * 3u, TEXT("CSRoadLanes.Curves"));
	const FRDGBufferRef DistanceBuffer = CSRoadLanes_Grow(GraphBuilder, D.Distances, HeldLanes, Lanes, sizeof(float), LanesDistances, TEXT("CSRoadLanes.Distances"));
	const FRDGBufferRef KeyBuffer = CSRoadLanes_Grow(GraphBuilder, D.Keys, HeldLanes, Lanes, sizeof(FUintVector2), 1u, TEXT("CSRoadLanes.Keys"));
	const FRDGBufferRef TagBuffer = CSRoadLanes_Grow(GraphBuilder, D.Tags, HeldLanes, Lanes, sizeof(FUintVector2), 1u, TEXT("CSRoadLanes.Tags"));
	const FRDGBufferRef OldKeyBuffer = CSRoadLanes_Grow(GraphBuilder, D.OldKeys, HeldLanes, Lanes, sizeof(FUintVector2), 1u, TEXT("CSRoadLanes.OldKeys"));
	const FRDGBufferRef NodeFlagBuffer = CSRoadLanes_Grow(GraphBuilder, D.NodeFlags, HeldNodes, Nodes, sizeof(uint32), 1u, TEXT("CSRoadLanes.NodeFlags"));
	const FRDGBufferRef CountBuffer = CSRoadLanes_Grow(GraphBuilder, D.Counts, D.Counts.IsValid() ? CSRoadLanes_StatBlock : 0u, CSRoadLanes_StatBlock, sizeof(uint32), 1u, TEXT("CSRoadLanes.Counts"));
	const FRDGBufferRef ErrorBuffer = CSRoadLanes_Grow(GraphBuilder, D.Errors, D.Errors.IsValid() ? CSRoadLanes_StatBlock : 0u, CSRoadLanes_StatBlock, sizeof(uint32), 1u, TEXT("CSRoadLanes.Errors"));
	D.LaneCapacity = Lanes;
	D.NodeCapacity = Nodes;
	D.NumLanes = NumLanes;
	D.NumNodes = NumNodes;
	D.Serial = Serial;

	// 0: the old slots of the groups written or removed tagged, those let go emptied (before anything is written over them).
	if (Prepare.Num() > 0)
	{
		FCSRoadLanesPrepareCS::FParameters* Parameters = GraphBuilder.AllocParameters<FCSRoadLanesPrepareCS::FParameters>();
		Parameters->LanesPrepare = CSRoadLanes_Upload(GraphBuilder, Prepare, TEXT("CSRoadLanes.Prepare"));
		Parameters->LanesNumPrepare = uint32(Prepare.Num());
		Parameters->LanesSerial = Serial;
		Parameters->LanesNumLanes = NumLanes;
		Parameters->LanesNumNodes = NumNodes;
		Parameters->LanesRW = GraphBuilder.CreateUAV(LaneBuffer);
		Parameters->LanesKeysRW = GraphBuilder.CreateUAV(KeyBuffer);
		Parameters->LanesTagsRW = GraphBuilder.CreateUAV(TagBuffer);
		Parameters->LanesOldKeysRW = GraphBuilder.CreateUAV(OldKeyBuffer);
		Parameters->LanesNodeFlagsRW = GraphBuilder.CreateUAV(NodeFlagBuffer);
		TShaderMapRef<FCSRoadLanesPrepareCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadLanes.Prepare (%d)", Prepare.Num()), Shader, Parameters, CSRoadLanes_Groups(Prepare.Num()));
	}

	// The sub-graph's edge geometry and the update's roads and lanes, for the edge lanes and the nodes.
	FRDGBufferSRVRef EdgeGeometrySRV = nullptr;
	FRDGBufferSRVRef RoadInfoSRV = nullptr;
	FRDGBufferSRVRef LaneInfoSRV = nullptr;
	if ((EdgeJobs.Num() > 0 || NodeJobs.Num() > 0) && Geometry.IsValid())
	{
		const FGpuGeometryOutput Built = Geometry.Register(GraphBuilder);
		EdgeGeometrySRV = GraphBuilder.CreateSRV(Built.EdgeGeometry);
		RoadInfoSRV = CSRoadLanes_Upload(GraphBuilder, RoadInfo, TEXT("CSRoadLanes.RoadInfo"));
		LaneInfoSRV = CSRoadLanes_Upload(GraphBuilder, LaneInfo, TEXT("CSRoadLanes.LaneInfo"));
	}

	// 1: the edge lanes of the roads written.
	if (EdgeJobs.Num() > 0 && EdgeGeometrySRV)
	{
		FCSRoadLanesEdgeCS::FParameters* Parameters = GraphBuilder.AllocParameters<FCSRoadLanesEdgeCS::FParameters>();
		Parameters->LanesRoadInfo = RoadInfoSRV;
		Parameters->LanesLaneInfo = LaneInfoSRV;
		Parameters->LanesEdgeGeometry = EdgeGeometrySRV;
		Parameters->LanesEdgeJobs = CSRoadLanes_Upload(GraphBuilder, EdgeJobs, TEXT("CSRoadLanes.EdgeJobs"));
		Parameters->LanesNumEdgeJobs = uint32(EdgeJobs.Num());
		Parameters->LanesNumLanes = NumLanes;
		Parameters->LanesRW = GraphBuilder.CreateUAV(LaneBuffer);
		Parameters->LanesCurvesRW = GraphBuilder.CreateUAV(CurveBuffer);
		Parameters->LanesDistancesRW = GraphBuilder.CreateUAV(DistanceBuffer);
		Parameters->LanesKeysRW = GraphBuilder.CreateUAV(KeyBuffer);
		Parameters->LanesErrorsRW = GraphBuilder.CreateUAV(ErrorBuffer);
		TShaderMapRef<FCSRoadLanesEdgeCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadLanes.Edge (%d)", EdgeJobs.Num()), Shader, Parameters, CSRoadLanes_Groups(EdgeJobs.Num()));
	}

	// 2-4: the touched nodes: their connectors worked out, made, and every edge lane ending there given its successors.
	if (NodeJobs.Num() > 0 && EdgeGeometrySRV)
	{
		const int32 NumNodeJobs = NodeJobs.Num() / 2;
		const FRDGBufferSRVRef NodeJobsSRV = CSRoadLanes_Upload(GraphBuilder, NodeJobs, TEXT("CSRoadLanes.NodeJobs"));
		const FRDGBufferSRVRef NodeRoadsSRV = CSRoadLanes_Upload(GraphBuilder, NodeRoads, TEXT("CSRoadLanes.NodeRoads"));
		const FRDGBufferSRVRef ConnectorJobsSRV = CSRoadLanes_Upload(GraphBuilder, ConnectorJobs, TEXT("CSRoadLanes.ConnectorJobs"));
		const FRDGBufferRef Descriptions = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), uint32(FMath::Max(1, ConnectorJobs.Num())) * CSRoadLanes_Description),
			TEXT("CSRoadLanes.Descriptions"));
		const FRDGBufferRef NodeCounts = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), uint32(FMath::Max(1, NumNodeJobs))), TEXT("CSRoadLanes.NodeCounts"));
		{
			FCSRoadLanesNodeCS::FParameters* Parameters = GraphBuilder.AllocParameters<FCSRoadLanesNodeCS::FParameters>();
			Parameters->LanesRoadInfo = RoadInfoSRV;
			Parameters->LanesLaneInfo = LaneInfoSRV;
			Parameters->LanesEdgeGeometry = EdgeGeometrySRV;
			Parameters->LanesNodeJobs = NodeJobsSRV;
			Parameters->LanesNodeRoads = NodeRoadsSRV;
			Parameters->LanesNumNodeJobs = uint32(NumNodeJobs);
			Parameters->LanesDescriptionsRW = GraphBuilder.CreateUAV(Descriptions);
			Parameters->LanesNodeCountsRW = GraphBuilder.CreateUAV(NodeCounts);
			Parameters->LanesNodeFlagsRW = GraphBuilder.CreateUAV(NodeFlagBuffer);
			Parameters->LanesErrorsRW = GraphBuilder.CreateUAV(ErrorBuffer);
			TShaderMapRef<FCSRoadLanesNodeCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadLanes.Nodes (%d)", NumNodeJobs), Shader, Parameters, CSRoadLanes_Groups(NumNodeJobs));
		}
		if (ConnectorJobs.Num() > 0)
		{
			FCSRoadLanesConnectorCS::FParameters* Parameters = GraphBuilder.AllocParameters<FCSRoadLanesConnectorCS::FParameters>();
			Parameters->LanesConnectorJobs = ConnectorJobsSRV;
			Parameters->LanesNodeCounts = GraphBuilder.CreateSRV(NodeCounts);
			Parameters->LanesDescriptions = GraphBuilder.CreateSRV(Descriptions);
			Parameters->LanesNumConnectorJobs = uint32(ConnectorJobs.Num());
			Parameters->LanesNumLanes = NumLanes;
			Parameters->LanesRW = GraphBuilder.CreateUAV(LaneBuffer);
			Parameters->LanesCurvesRW = GraphBuilder.CreateUAV(CurveBuffer);
			Parameters->LanesDistancesRW = GraphBuilder.CreateUAV(DistanceBuffer);
			Parameters->LanesKeysRW = GraphBuilder.CreateUAV(KeyBuffer);
			Parameters->LanesErrorsRW = GraphBuilder.CreateUAV(ErrorBuffer);
			Parameters->LanesNextRW = GraphBuilder.CreateUAV(NextBuffer);
			TShaderMapRef<FCSRoadLanesConnectorCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadLanes.Connectors (%d)", ConnectorJobs.Num()), Shader, Parameters, CSRoadLanes_Groups(ConnectorJobs.Num()));
		}
		{
			FCSRoadLanesSuccessorCS::FParameters* Parameters = GraphBuilder.AllocParameters<FCSRoadLanesSuccessorCS::FParameters>();
			Parameters->LanesRoadInfo = RoadInfoSRV;
			Parameters->LanesLaneInfo = LaneInfoSRV;
			Parameters->LanesNodeJobs = NodeJobsSRV;
			Parameters->LanesNodeRoads = NodeRoadsSRV;
			Parameters->LanesConnectorJobs = ConnectorJobsSRV;
			Parameters->LanesNodeCounts = GraphBuilder.CreateSRV(NodeCounts);
			Parameters->LanesDescriptions = GraphBuilder.CreateSRV(Descriptions);
			Parameters->LanesNumNodeJobs = uint32(NumNodeJobs);
			Parameters->LanesNumLanes = NumLanes;
			Parameters->LanesRW = GraphBuilder.CreateUAV(LaneBuffer);
			Parameters->LanesNextRW = GraphBuilder.CreateUAV(NextBuffer);
			Parameters->LanesErrorsRW = GraphBuilder.CreateUAV(ErrorBuffer);
			TShaderMapRef<FCSRoadLanesSuccessorCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadLanes.Successors (%d)", NumNodeJobs), Shader, Parameters, CSRoadLanes_Groups(NumNodeJobs));
		}
	}

	// 5: the whole table counted and checked again.
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(CountBuffer), 0u);
	if (NumLanes > 0 || NumNodes > 0)
	{
		FCSRoadLanesCountCS::FParameters* Parameters = GraphBuilder.AllocParameters<FCSRoadLanesCountCS::FParameters>();
		Parameters->LanesIn = GraphBuilder.CreateSRV(LaneBuffer);
		Parameters->LanesNextIn = GraphBuilder.CreateSRV(NextBuffer);
		Parameters->LanesNodeFlagsIn = GraphBuilder.CreateSRV(NodeFlagBuffer);
		Parameters->LanesNumLanes = NumLanes;
		Parameters->LanesNumNodes = NumNodes;
		Parameters->LanesCountsRW = GraphBuilder.CreateUAV(CountBuffer);
		TShaderMapRef<FCSRoadLanesCountCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadLanes.Count"), Shader, Parameters, CSRoadLanes_Groups(FMath::Max(NumLanes, NumNodes)));
	}

	// The pass that follows in the same graph (the traffic's repair).
	if (After)
	{
		FLanesGraph Graph;
		Graph.Lanes = LaneBuffer;
		Graph.Next = NextBuffer;
		Graph.Curves = CurveBuffer;
		Graph.Distances = DistanceBuffer;
		Graph.Keys = KeyBuffer;
		Graph.Tags = TagBuffer;
		Graph.OldKeys = OldKeyBuffer;
		Graph.Groups = GpuDetail::Upload(GraphBuilder, GroupTable, TEXT("CSRoadLanes.Groups"));
		Graph.GroupSlots = GpuDetail::Upload(GraphBuilder, GroupSlots, TEXT("CSRoadLanes.GroupSlots"));
		Graph.NumLanes = NumLanes;
		Graph.NumNodes = NumNodes;
		Graph.NumGroups = uint32(GroupTable.Num());
		Graph.Serial = Serial;
		After(GraphBuilder, Graph);
	}
	GraphBuilder.Execute();
}
}

FLanesGpuData::FLanesGpuData() = default;
FLanesGpuData::~FLanesGpuData() = default;

FLanesGpu::FLanesGpu()
	: Data(MakeShared<FLanesGpuData, ESPMode::ThreadSafe>())
{
}

FLanesGpu::~FLanesGpu()
{
	// The pooled buffers are let go on the render thread, after every command on its way.
	ENQUEUE_RENDER_COMMAND(CSRoadLanesRelease)([Held = MoveTemp(Data)](FRHICommandListImmediate&) mutable { Held.Reset(); });
}

bool FLanesGpu::Update(FLaneUpdate&& In, FString& OutError, FLanesAfter&& After)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoadLanes_Update);
	OutError.Reset();
	auto Refuse = [&OutError](FString&& Why)
	{
		OutError = MoveTemp(Why);
		return false;
	};
	const FGraph* Graph = In.Graph && In.Graph->Roads.Num() > 0 ? In.Graph : nullptr;
	const int32 NumGraphRoads = Graph ? Graph->Roads.Num() : 0;
	if (!bWritten && !In.bReplaceAll) return Refuse(TEXT("the lane table was never written whole: it takes only a whole update"));
	if (Graph && In.Keys.Num() != NumGraphRoads) return Refuse(FString::Printf(TEXT("%d keys for the sub-graph's %d roads"), In.Keys.Num(), NumGraphRoads));
	if (Graph && !In.Geometry.IsValid()) return Refuse(TEXT("the sub-graph's geometry is not on the GPU"));

	// The sub-graph: its roads by key and by entity, its nodes' entities by key (two under one key: that node makes no connectors).
	TMap<uint64, int32> RoadOfKey;
	TArray<int32> RoadOfEntity;
	TMap<uint64, int32> EntityOfNode;
	TSet<uint64> Clashing;
	if (Graph)
	{
		RoadOfKey.Reserve(NumGraphRoads);
		EntityOfNode.Reserve(NumGraphRoads);
		RoadOfEntity.Init(INDEX_NONE, Graph->NumEntities());
		for (int32 R = 0; R < NumGraphRoads; R++)
		{
			const FRoadInstance& Road = Graph->Roads[R];
			if (!Graph->EdgeData.IsValidIndex(Road.Entity) || !Road.EdgeComposition || !Road.StartComposition || !Road.EndComposition)
			{
				return Refuse(FString::Printf(TEXT("road %d of the sub-graph has no edge or no composition"), R));
			}
			if (RoadOfKey.Contains(In.Keys[R].Key)) return Refuse(FString::Printf(TEXT("two roads of the sub-graph share the key %016llx"), In.Keys[R].Key));
			RoadOfKey.Add(In.Keys[R].Key, R);
			RoadOfEntity[Road.Entity] = R;
			const Edge& Ends = Graph->EdgeData[Road.Entity];
			const uint64 NodeKeys[2] = { In.Keys[R].StartNode, In.Keys[R].EndNode };
			const int32 NodeEntities[2] = { Ends.m_Start, Ends.m_End };
			for (int32 End = 0; End < 2; End++)
			{
				if (const int32* Known = EntityOfNode.Find(NodeKeys[End]))
				{
					if (*Known != NodeEntities[End]) Clashing.Add(NodeKeys[End]);
				}
				else EntityOfNode.Add(NodeKeys[End], NodeEntities[End]);
			}
		}
	}

	// What is written, and what goes.
	TBitArray<> Written(false, NumGraphRoads);
	TArray<int32> Write;
	auto WriteRoad = [&Written, &Write](int32 R)
	{
		if (Written[R]) return;
		Written[R] = true;
		Write.Add(R);
	};
	if (In.bReplaceAll) for (int32 R = 0; R < NumGraphRoads; R++) WriteRoad(R);
	else
	{
		for (const int32 R : In.Write)
		{
			if (R < 0 || R >= NumGraphRoads) return Refuse(FString::Printf(TEXT("road %d to write is not in the sub-graph"), R));
			WriteRoad(R);
		}
	}
	TSet<uint64> Removed;
	for (const uint64 Key : In.Remove) if (Roads.Contains(Key) && !RoadOfKey.Contains(Key)) Removed.Add(Key);
	if (In.bReplaceAll) for (const TPair<uint64, FRoadEntry>& Pair : Roads) if (!RoadOfKey.Contains(Pair.Key)) Removed.Add(Pair.Key);

	// The nodes rewritten whole: both ends of every road written or removed (CSRoadLanesGpu.h: why that is all that can change).
	TArray<uint64> Touched;
	TSet<uint64> TouchedSet;
	auto Touch = [&Touched, &TouchedSet](uint64 Node)
	{
		bool bSeen = false;
		TouchedSet.Add(Node, &bSeen);
		if (!bSeen) Touched.Add(Node);
	};
	for (const int32 R : Write)
	{
		Touch(In.Keys[R].StartNode);
		Touch(In.Keys[R].EndNode);
		if (const FRoadEntry* Was = Roads.Find(In.Keys[R].Key))
		{
			Touch(Was->StartNode);
			Touch(Was->EndNode);
		}
	}
	for (const uint64 Key : Removed)
	{
		const FRoadEntry& Was = Roads.FindChecked(Key);
		Touch(Was.StartNode);
		Touch(Was.EndNode);
	}

	// Each touched node's roads in the sub-graph, in road order, checked against the network's. At the caller's nodes, with the network to
	// check against, a road the table holds that the network has not there goes, and one the network has there that the table has not is
	// written; any other difference refuses the update, the table out of step with the network.
	TMap<uint64, TArray<int32>> RoadsAt;
	RoadsAt.Reserve(Touched.Num());
	const int32 CallerNodes = Touched.Num();
	for (int32 I = 0; I < Touched.Num(); I++)
	{
		const uint64 Node = Touched[I];
		TArray<int32> At;
		if (const int32* Entity = Graph ? EntityOfNode.Find(Node) : nullptr)
		{
			for (const int32 EdgeEntity : Graph->ConnectedEdges[*Entity])
			{
				const int32 R = RoadOfEntity.IsValidIndex(EdgeEntity) ? RoadOfEntity[EdgeEntity] : INDEX_NONE;
				if (R != INDEX_NONE) At.AddUnique(R);
			}
			At.Sort();
		}
		if (In.Network && !CSRoadLanes_SameRoads(*In.Network, Node, At, In.Keys))
		{
			bOutOfStep = true;
			return Refuse(FString::Printf(TEXT("the sub-graph does not hold every road at node %016llx"), Node));
		}
		const bool bHeals = In.Network && I < CallerNodes;
		if (const FNodeEntry* Entry = Nodes.Find(Node))
		{
			for (const uint64 Key : Entry->Roads)
			{
				if (Removed.Contains(Key) || At.ContainsByPredicate([&In, Key](int32 R) { return In.Keys[R].Key == Key; })) continue;
				if (!bHeals)
				{
					bOutOfStep = true;
					return Refuse(FString::Printf(TEXT("the table holds road %016llx at node %016llx, the sub-graph does not"), Key, Node));
				}
				Removed.Add(Key);
				const FRoadEntry& Was = Roads.FindChecked(Key);
				Touch(Was.StartNode);
				Touch(Was.EndNode);
			}
		}
		for (const int32 R : At)
		{
			if (Written[R] || Roads.Contains(In.Keys[R].Key)) continue;
			if (!bHeals)
			{
				bOutOfStep = true;
				return Refuse(FString::Printf(TEXT("road %016llx at node %016llx is neither in the table nor written"), In.Keys[R].Key, Node));
			}
			WriteRoad(R);
			Touch(In.Keys[R].StartNode);
			Touch(In.Keys[R].EndNode);
		}
		RoadsAt.Add(Node, MoveTemp(At));
	}

	// Every road of the update (written, or at a touched node) and its lanes. One that is not written must hold as many in the table, and its
	// nodes must be the table's.
	TArray<int32> Involved;
	{
		TBitArray<> Seen(false, NumGraphRoads);
		for (const int32 R : Write) if (!Seen[R])
		{
			Seen[R] = true;
			Involved.Add(R);
		}
		for (const TPair<uint64, TArray<int32>>& Pair : RoadsAt) for (const int32 R : Pair.Value) if (!Seen[R])
		{
			Seen[R] = true;
			Involved.Add(R);
		}
		Involved.Sort();
	}
	TArray<int32> InfoOfRoad;
	InfoOfRoad.Init(INDEX_NONE, NumGraphRoads);
	TArray<TArray<FIntPoint>> LanesOf;
	LanesOf.SetNum(Involved.Num());
	int64 NewSlots = 0;
	for (int32 I = 0; I < Involved.Num(); I++)
	{
		const int32 R = Involved[I];
		InfoOfRoad[R] = I;
		CSRoadLanes_OfRoad(Graph->Roads[R], LanesOf[I]);
		if (LanesOf[I].Num() > int32(LanesRoadLanes)) return Refuse(FString::Printf(TEXT("road %016llx has %d lanes; a road may have %u"), In.Keys[R].Key, LanesOf[I].Num(), LanesRoadLanes));
		const FRoadEntry* Held = Roads.Find(In.Keys[R].Key);
		if (Written[R])
		{
			NewSlots += FMath::Max(0, LanesOf[I].Num() - (Held ? Held->Slots.Num() : 0));
			continue;
		}
		if (!Held || Held->Slots.Num() != LanesOf[I].Num() || Held->StartNode != In.Keys[R].StartNode || Held->EndNode != In.Keys[R].EndNode)
		{
			bOutOfStep = true;
			return Refuse(FString::Printf(TEXT("road %016llx is not in the table as the sub-graph has it"), In.Keys[R].Key));
		}
		for (const uint64 Node : { Held->StartNode, Held->EndNode })
		{
			if (TouchedSet.Contains(Node) || Nodes.Contains(Node)) continue;
			bOutOfStep = true;
			return Refuse(FString::Printf(TEXT("the table has no node %016llx for road %016llx"), Node, In.Keys[R].Key));
		}
	}

	// Each touched node with roads: its bound, the most connectors FRoadLanes' pairing can make there (CSRoadLanes.cpp:187-193: a pair of roads
	// at most as many as the larger of its lanes in and out); a roundabout none (:155-160), nor a node whose key two nodes share.
	struct FNodePlan
	{
		int32 Bound = 0;
		bool bUnsupported = false;
		bool bClash = false;
	};
	TArray<uint64> NodeOrder = Touched;
	NodeOrder.Sort();
	TMap<uint64, FNodePlan> Plans;
	for (const uint64 Node : NodeOrder)
	{
		const TArray<int32>& At = RoadsAt.FindChecked(Node);
		const FNodeEntry* Was = Nodes.Find(Node);
		if (At.Num() == 0) continue;
		if (At.Num() > int32(LanesNodeRoads)) return Refuse(FString::Printf(TEXT("node %016llx has %d roads; a node may have %u"), Node, At.Num(), LanesNodeRoads));
		FNodePlan& Plan = Plans.Add(Node);
		Plan.bClash = Clashing.Contains(Node);
		const int32 Entity = EntityOfNode.FindChecked(Node);
		int32 InLanes[LanesNodeRoads] = {};
		int32 OutLanes[LanesNodeRoads] = {};
		int32 AllIn = 0;
		int32 AllOut = 0;
		bool bRoundabout = false;
		for (int32 S = 0; S < At.Num(); S++)
		{
			const FRoadInstance& Road = Graph->Roads[At[S]];
			const Edge& Ends = Graph->EdgeData[Road.Entity];
			for (const FIntPoint& Lane : LanesOf[InfoOfRoad[At[S]]])
			{
				const bool bForward = CSRoadLanes_Forward(Road.EdgeComposition->Lanes[Lane.X], Lane.Y);
				if ((bForward ? Ends.m_End : Ends.m_Start) == Entity)
				{
					InLanes[S]++;
					const FComposition* Arrival = bForward ? Road.EndComposition : Road.StartComposition;
					bRoundabout |= (Arrival->Data.m_Flags.m_General & CompositionFlags_General_Roundabout) != 0;
				}
				if ((bForward ? Ends.m_Start : Ends.m_End) == Entity) OutLanes[S]++;
			}
			AllIn += InLanes[S];
			AllOut += OutLanes[S];
		}
		Plan.bUnsupported = bRoundabout && AllIn > 0 && AllOut > 0;
		int64 Bound = 0;
		if (!Plan.bUnsupported && !Plan.bClash)
		{
			for (int32 S = 0; S < At.Num(); S++) for (int32 T = 0; T < At.Num(); T++) if (S != T && InLanes[S] > 0 && OutLanes[T] > 0) Bound += FMath::Max(InLanes[S], OutLanes[T]);
		}
		Plan.Bound = int32(FMath::Min<int64>(Bound, LanesNodeConnectors));
		NewSlots += FMath::Max(0, Plan.Bound - (Was ? Was->Connectors.Num() : 0));
	}
	if (int64(LaneHighWater) + NewSlots > int64(LanesMaxSlots)) return Refuse(FString::Printf(TEXT("the table would hold more than %u lanes"), LanesMaxSlots));

	// Applied from here on: nothing refuses.
	Serial++;
	FCSRoadLanes_Update Command;
	Command.Data = Data;
	Command.Serial = Serial;
	auto TakeLane = [this]() { return FreeLanes.Num() > 0 ? FreeLanes.Pop(EAllowShrinking::No) : LaneHighWater++; };
	auto AddGroup = [&Command](bool bRemoved)
	{
		const int32 Group = Command.GroupTable.Num();
		Command.GroupTable.Add(FUintVector4(uint32(Command.GroupSlots.Num()), 0u, bRemoved ? 1u : 0u, 0u));
		return Group;
	};
	// A group's slots: the old ones tagged (those past Count let go), as many as Count kept or taken, listed for the repair.
	auto Resize = [this, &Command, &TakeLane](TArray<int32>& Slots, int32 Count, int32 Group)
	{
		for (int32 K = 0; K < Slots.Num(); K++)
		{
			const bool bFreed = K >= Count;
			Command.Prepare.Add(FUintVector4(uint32(Slots[K]), uint32(Group), bFreed ? 1u : 0u, 0u));
			if (bFreed) FreeLanes.Add(Slots[K]);
		}
		if (Slots.Num() > Count) Slots.SetNum(Count);
		while (Slots.Num() < Count) Slots.Add(TakeLane());
		for (const int32 Slot : Slots) Command.GroupSlots.Add(uint32(Slot));
		Command.GroupTable[Group].Y = uint32(Count);
	};

	// The roads that went.
	TArray<uint64> RemovedOrder = Removed.Array();
	RemovedOrder.Sort();
	for (const uint64 Key : RemovedOrder)
	{
		FRoadEntry Was;
		Roads.RemoveAndCopyValue(Key, Was);
		Resize(Was.Slots, 0, AddGroup(true));
	}
	// The roads written, their slots kept by ordinal where they were held.
	TArray<int32> WriteOrder = Write;
	WriteOrder.Sort();
	for (const int32 R : WriteOrder)
	{
		const FLaneRoadKeys& Keys = In.Keys[R];
		FRoadEntry& Entry = Roads.FindOrAdd(Keys.Key);
		Resize(Entry.Slots, LanesOf[InfoOfRoad[R]].Num(), AddGroup(false));
		Entry.StartNode = Keys.StartNode;
		Entry.EndNode = Keys.EndNode;
		Entry.Bounds = CSRoadLanes_RoadBounds(*Graph, Graph->Roads[R]);
	}
	// The touched nodes: rewritten whole, or let go with no road left.
	for (const uint64 Node : NodeOrder)
	{
		const TArray<int32>& At = RoadsAt.FindChecked(Node);
		FNodeEntry* Entry = Nodes.Find(Node);
		if (At.Num() == 0)
		{
			if (!Entry) continue;
			Resize(Entry->Connectors, 0, AddGroup(true));
			Command.Prepare.Add(FUintVector4(uint32(Entry->Slot), 0u, 2u, 0u));
			FreeNodes.Add(Entry->Slot);
			Unsupported -= Entry->bUnsupported ? 1 : 0;
			Nodes.Remove(Node);
			continue;
		}
		if (!Entry)
		{
			Entry = &Nodes.Add(Node);
			Entry->Slot = FreeNodes.Num() > 0 ? FreeNodes.Pop(EAllowShrinking::No) : NodeHighWater++;
		}
		const FNodePlan& Plan = Plans.FindChecked(Node);
		Resize(Entry->Connectors, Plan.Bound, AddGroup(false));
		Unsupported += (Plan.bUnsupported ? 1 : 0) - (Entry->bUnsupported ? 1 : 0);
		Entry->bUnsupported = Plan.bUnsupported;
		Entry->Roads.Reset(At.Num());
		for (const int32 R : At) Entry->Roads.Add(In.Keys[R].Key);
	}

	// The roads and lanes the passes read (CSRoadLanes.usf's layouts).
	Command.RoadInfo.Reserve(Involved.Num() * 4);
	for (int32 I = 0; I < Involved.Num(); I++)
	{
		const int32 R = Involved[I];
		const FRoadInstance& Road = Graph->Roads[R];
		const FLaneRoadKeys& Keys = In.Keys[R];
		const FRoadEntry& Entry = Roads.FindChecked(Keys.Key);
		const TArray<FIntPoint>& Lanes = LanesOf[I];
		const float SpeedLimit = FMath::Max(1.0f, Graph->PrefabRoad[Graph->PrefabRef[Road.Entity]].m_SpeedLimit);
		Command.RoadInfo.Add(FUintVector4(uint32(Road.Entity), uint32(Command.LaneInfo.Num() / 2), uint32(Lanes.Num()), CSRoadLanes_Bits(SpeedLimit)));
		Command.RoadInfo.Add(FUintVector4(uint32(Nodes.FindChecked(Keys.StartNode).Slot), uint32(Nodes.FindChecked(Keys.EndNode).Slot), 0u, 0u));
		Command.RoadInfo.Add(CSRoadLanes_Composition(*Road.StartComposition));
		Command.RoadInfo.Add(CSRoadLanes_Composition(*Road.EndComposition));
		const float Width = Road.EdgeComposition->Data.m_Width;
		for (int32 O = 0; O < Lanes.Num(); O++)
		{
			const NetCompositionLane& Definition = Road.EdgeComposition->Lanes[Lanes[O].X];
			// LaneEdgeCurve's factor across the road (CSRoadLanes.cpp:51), the CPU's float operations: the GPU's curves are then the CPU's.
			const float Across = Definition.m_Position.x / math::max(1.0f, Width) + 0.5f;
			Command.LaneInfo.Add(FUintVector4(uint32(Entry.Slots[O]), Definition.m_Flags, uint32(Lanes[O].Y), CSRoadLanes_Bits(Across)));
			Command.LaneInfo.Add(FUintVector4(CSRoadLanes_Bits(Definition.m_Position.x), CSRoadLanes_Bits(Definition.m_Position.y), 0u, 0u));
		}
	}
	for (const int32 R : WriteOrder) for (int32 O = 0; O < LanesOf[InfoOfRoad[R]].Num(); O++) Command.EdgeJobs.Add(FUintVector2(uint32(InfoOfRoad[R]), uint32(O)));
	for (const uint64 Node : NodeOrder)
	{
		const FNodePlan* Plan = Plans.Find(Node);
		if (!Plan) continue;
		const FNodeEntry& Entry = Nodes.FindChecked(Node);
		const TArray<int32>& At = RoadsAt.FindChecked(Node);
		const uint32 Job = uint32(Command.NodeJobs.Num() / 2);
		Command.NodeJobs.Add(FUintVector4(uint32(Entry.Slot), uint32(At.Num()), uint32(Command.NodeRoads.Num()), uint32(Command.ConnectorJobs.Num())));
		Command.NodeJobs.Add(FUintVector4(uint32(Plan->Bound), Plan->bUnsupported || Plan->bClash ? 1u : 0u, 0u, 0u));
		for (const int32 R : At) Command.NodeRoads.Add(uint32(InfoOfRoad[R]));
		for (int32 K = 0; K < Entry.Connectors.Num(); K++) Command.ConnectorJobs.Add(FUintVector4(Job, uint32(K), uint32(Entry.Connectors[K]), 0u));
	}
	if (Command.EdgeJobs.Num() > 0 || Command.NodeJobs.Num() > 0) Command.Geometry = In.Geometry;

	// Where the lanes are, and the room the buffers need (a growth leaves a quarter more).
	if (In.bReplaceAll)
	{
		Bounds = FBox(ForceInit);
		for (const TPair<uint64, FRoadEntry>& Pair : Roads) Bounds += Pair.Value.Bounds;
	}
	else for (const int32 R : WriteOrder) Bounds += Roads.FindChecked(In.Keys[R].Key).Bounds;
	auto Room = [](uint32 Held, uint32 Need, uint32 Least) { return Need <= Held ? Held : uint32(FMath::Clamp<uint64>(uint64(Need) * 5 / 4 + 1, Least, LanesMaxSlots)); };
	LaneCapacity = Room(LaneCapacity, uint32(LaneHighWater), MinLaneCapacity);
	NodeCapacity = Room(NodeCapacity, uint32(NodeHighWater), MinNodeCapacity);
	Command.LaneCapacity = LaneCapacity;
	Command.NodeCapacity = NodeCapacity;
	Command.NumLanes = uint32(LaneHighWater);
	Command.NumNodes = uint32(NodeHighWater);
	Command.After = MoveTemp(After);
	if (In.bReplaceAll)
	{
		bWritten = true;
		bOutOfStep = false;
	}
	BytesHandedOver += int64(Command.Prepare.NumBytes() + Command.RoadInfo.NumBytes() + Command.LaneInfo.NumBytes() + Command.EdgeJobs.NumBytes() + Command.NodeJobs.NumBytes()
		+ Command.NodeRoads.NumBytes() + Command.ConnectorJobs.NumBytes() + Command.GroupTable.NumBytes() + Command.GroupSlots.NumBytes());
	UE_LOG(LogCSRoadNet, Verbose, TEXT("CSRoadLanes: update %u: %d roads written, %d removed, %d nodes, %d edge lanes, %d connector slots; %d slots in use"), Serial, WriteOrder.Num(),
		RemovedOrder.Num(), NodeOrder.Num(), Command.EdgeJobs.Num(), Command.ConnectorJobs.Num(), LaneHighWater - FreeLanes.Num());
	ENQUEUE_RENDER_COMMAND(CSRoadLanesUpdate)([Command = MoveTemp(Command)](FRHICommandListImmediate& RHICmdList) mutable { Command.Run(RHICmdList); });
	return true;
}

void FLanesGpu::Reset()
{
	Roads.Reset();
	Nodes.Reset();
	FreeLanes.Reset();
	FreeNodes.Reset();
	LaneHighWater = 0;
	NodeHighWater = 0;
	Unsupported = 0;
	Bounds = FBox(ForceInit);
	bWritten = false;
	bOutOfStep = false;
	Resets++;
	// The buffers stay for the next whole update, which writes every slot it uses.
	ENQUEUE_RENDER_COMMAND(CSRoadLanesReset)([Held = Data](FRHICommandListImmediate&)
	{
		Held->NumLanes = 0;
		Held->NumNodes = 0;
	});
}

void FLanesGpu::ForEachKey(TFunctionRef<void(uint64)> Visit) const
{
	for (const TPair<uint64, FRoadEntry>& Pair : Roads) Visit(Pair.Key);
}

void FLanesGpu::RequestStats()
{
	ENQUEUE_RENDER_COMMAND(CSRoadLanesStats)([Held = Data](FRHICommandListImmediate& RHICmdList)
	{
		FLanesGpuData& D = *Held;
		CSRoadLanes_LandStats(D);
		if (D.bStatsPending || !D.Counts.IsValid() || !D.Errors.IsValid()) return;
		if (!D.StatsReadback) D.StatsReadback = MakeUnique<FRHIGPUBufferReadback>(TEXT("CSRoadLanes.Stats"));
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadLanes.Stats"));
		AddEnqueueCopyPass(GraphBuilder, D.StatsReadback.Get(), CSRoadLanes_StatsStaging(GraphBuilder, D), LanesStatWords * sizeof(uint32));
		GraphBuilder.Execute();
		D.bStatsPending = true;
		D.StatsSerial = D.Serial;
	});
}

bool FLanesGpu::GetStats(FLanesStats& Out) const
{
	{
		FScopeLock Lock(&Data->Lock);
		if (!Data->bLanded) return false;
		Out = CSRoadLanes_Stats(Data->Landed, Data->LandedSerial);
	}
	// Once: a node whose lanes have more successors than a slot holds (CSRoadLanesGpu.h).
	if (Out.SuccessorOverflow > 0 && !bWarnedOverflow)
	{
		bWarnedOverflow = true;
		UE_LOG(LogCSRoadNet, Warning, TEXT("CSRoadLanes: %d successors past the %u a lane holds were dropped"), Out.SuccessorOverflow, LanesSuccessors);
	}
	return true;
}

// The counts of the last update read back now, waiting for the GPU; landed as GetStats has them (bLand).
FLanesStats CSRoadLanes_ReadStatsNow(const TSharedPtr<FLanesGpuData, ESPMode::ThreadSafe>& Data, bool bLand)
{
	TArray<uint32> Words;
	uint32 At = 0;
	ENQUEUE_RENDER_COMMAND(CSRoadLanesStatsNow)([Held = Data, &Words, &At, bLand](FRHICommandListImmediate& RHICmdList)
	{
		FLanesGpuData& D = *Held;
		if (!D.Counts.IsValid() || !D.Errors.IsValid()) return;
		At = D.Serial;
		FRHIGPUBufferReadback Readback(TEXT("CSRoadLanes.StatsNow"));
		{
			FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadLanes.StatsNow"));
			AddEnqueueCopyPass(GraphBuilder, &Readback, CSRoadLanes_StatsStaging(GraphBuilder, D), LanesStatWords * sizeof(uint32));
			GraphBuilder.Execute();
		}
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !Readback.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const uint32* Mapped = static_cast<const uint32*>(Readback.Lock(LanesStatWords * sizeof(uint32))))
		{
			Words.Append(Mapped, LanesStatWords);
			Readback.Unlock();
		}
		if (!bLand || Words.Num() != int32(LanesStatWords)) return;
		FScopeLock Lock(&D.Lock);
		D.Landed = Words;
		D.LandedSerial = At;
		D.bLanded = true;
	});
	FlushRenderingCommands();
	return CSRoadLanes_Stats(Words, At);
}

FLanesStats FLanesGpu::LandStatsNow()
{
	return CSRoadLanes_ReadStatsNow(Data, true);
}

FLanesStats FLanesGpu::ReadStatsForTest() const
{
	return CSRoadLanes_ReadStatsNow(Data, false);
}

void FLanesGpu::ReadTableForTest(FLanesTableForTest& Out) const
{
	FlushRenderingCommands();
	Out = FLanesTableForTest();
	Out.NumLanes = Data->NumLanes;
	Out.NumNodes = Data->NumNodes;
	Out.Serial = Data->Serial;
	CSRoadLanes_ReadArray(Data, [](const FLanesGpuData& D) { return D.Lanes; }, Out.NumLanes, Out.Lanes);
	CSRoadLanes_ReadArray(Data, [](const FLanesGpuData& D) { return D.Next; }, uint64(Out.NumLanes) * LanesSuccessors, Out.Next);
	CSRoadLanes_ReadArray(Data, [](const FLanesGpuData& D) { return D.Curves; }, uint64(Out.NumLanes) * LanesCurves * 3, Out.Curves);
	CSRoadLanes_ReadArray(Data, [](const FLanesGpuData& D) { return D.Distances; }, uint64(Out.NumLanes) * LanesDistances, Out.Distances);
	CSRoadLanes_ReadArray(Data, [](const FLanesGpuData& D) { return D.Keys; }, Out.NumLanes, Out.Keys);
	CSRoadLanes_ReadArray(Data, [](const FLanesGpuData& D) { return D.NodeFlags; }, Out.NumNodes, Out.NodeFlags);
}

TArray<int32> FLanesGpu::RoadSlotsForTest(uint64 Key) const
{
	const FRoadEntry* Entry = Roads.Find(Key);
	return Entry ? Entry->Slots : TArray<int32>();
}

TArray<int32> FLanesGpu::NodeSlotsForTest(uint64 Key, int32& OutNodeSlot) const
{
	const FNodeEntry* Entry = Nodes.Find(Key);
	OutNodeSlot = Entry ? Entry->Slot : INDEX_NONE;
	return Entry ? Entry->Connectors : TArray<int32>();
}

TArray<uint64> FLanesGpu::RoadKeysForTest() const
{
	TArray<uint64> Out;
	Roads.GetKeys(Out);
	Out.Sort();
	return Out;
}

TArray<uint64> FLanesGpu::NodeKeysForTest() const
{
	TArray<uint64> Out;
	Nodes.GetKeys(Out);
	Out.Sort();
	return Out;
}

void FLanesGpu::SetMinCapacityForTest(uint32 InLanes, uint32 InNodes)
{
	MinLaneCapacity = FMath::Max(InLanes, 1u);
	MinNodeCapacity = FMath::Max(InNodes, 1u);
}

TArray<FLaneRoadKeys> LaneKeys(const FGraph& Graph, TConstArrayView<int32> Specs, const FTileNetwork& Network)
{
	TArray<FLaneRoadKeys> Out;
	Out.SetNum(Graph.Roads.Num());
	for (int32 R = 0; R < Graph.Roads.Num(); R++)
	{
		const int32 Local = Graph.Roads[R].SpecIndex;
		const int32 Spec = Specs.Num() > 0 ? (Specs.IsValidIndex(Local) ? Specs[Local] : INDEX_NONE) : Local;
		if (!Network.Roads.IsValidIndex(Spec)) continue;
		const FTileRoad& Road = Network.Roads[Spec];
		Out[R].Key = Road.Key;
		Out[R].StartNode = Road.StartNode;
		Out[R].EndNode = Road.EndNode;
	}
	return Out;
}

TArray<uint64> LanesGone(const FTileNetwork& Network, const FLanesGpu& Lanes)
{
	TArray<uint64> Out;
	if (Network.bIncremental)
	{
		for (const FTileRoad& Was : Network.PreviousRoads) if (!Network.ContainsKey(Was.Key)) Out.Add(Was.Key);
	}
	else Lanes.ForEachKey([&Network, &Out](uint64 Key) { if (!Network.ContainsKey(Key)) Out.Add(Key); });
	return Out;
}

bool UseGpuLanes()
{
	return CVarCSRoadLanesGpu.GetValueOnAnyThread() != 0;
}
}
