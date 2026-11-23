#include "CSRoadTrafficGpu.h"

#include "CSGpuSharedLayout.ush"
#include "CSRoadNet.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "Hash/xxhash.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "RHIGPUReadback.h"
#include "ShaderParameterStruct.h"

#include <atomic>

// One block for every traffic pass (CSRoadTraffic.usf); a pass takes a copy of its own, from which AddPass drops what the pass does not read.
BEGIN_SHADER_PARAMETER_STRUCT(FCSRoadTrafficParameters, )
	SHADER_PARAMETER(uint32, TrafficNumLanes)
	SHADER_PARAMETER(uint32, TrafficNumJunctions)
	SHADER_PARAMETER(uint32, TrafficCapacity)
	SHADER_PARAMETER(uint32, TrafficTarget)
	SHADER_PARAMETER(uint32, TrafficStep)
	SHADER_PARAMETER(uint32, TrafficSeed)
	SHADER_PARAMETER(uint32, TrafficSignals)
	SHADER_PARAMETER(uint32, TrafficSpawnRounds)
	SHADER_PARAMETER(uint32, TrafficNumRemap)
	SHADER_PARAMETER(uint32, TrafficCabins)
	SHADER_PARAMETER(float, TrafficStepSeconds)
	SHADER_PARAMETER(float, TrafficMaxSpeed)
	SHADER_PARAMETER(float, TrafficGap)
	SHADER_PARAMETER(float, TrafficSpawnAt)
	SHADER_PARAMETER(FVector4f, TrafficBodyScale)
	SHADER_PARAMETER(FVector4f, TrafficBodyOffset)
	SHADER_PARAMETER(FVector4f, TrafficBodySphere)
	SHADER_PARAMETER(FVector4f, TrafficCabinScale)
	SHADER_PARAMETER(FVector4f, TrafficCabinOffset)
	SHADER_PARAMETER(FVector4f, TrafficCabinSphere)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FTrafficLane>, TrafficLanes)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, TrafficNext)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, TrafficCurves)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, TrafficDistances)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, TrafficRemap)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<FTrafficCar>, TrafficCars)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TrafficLaneHeads)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, TrafficEntries)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TrafficHolders)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TrafficBids)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TrafficStats)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TrafficFree)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, TrafficLastSpawn)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, TrafficBodyRows)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, TrafficBodyCount)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, TrafficCabinRows)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, TrafficCabinCount)
END_SHADER_PARAMETER_STRUCT()

#define CSROAD_TRAFFIC_SHADER(ShaderClass, EntryPoint) \
	class ShaderClass : public FGlobalShader \
	{ \
	public: \
		using FParameters = FCSRoadTrafficParameters; \
		DECLARE_GLOBAL_SHADER(ShaderClass); \
		SHADER_USE_PARAMETER_STRUCT(ShaderClass, FGlobalShader); \
		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) \
		{ \
			return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); \
		} \
	}; \
	IMPLEMENT_GLOBAL_SHADER(ShaderClass, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadTraffic.usf", EntryPoint, SF_Compute)

CSROAD_TRAFFIC_SHADER(FCSRoadTrafficClearCS, "TrafficClearCS");
CSROAD_TRAFFIC_SHADER(FCSRoadTrafficOccupyCS, "TrafficOccupyCS");
CSROAD_TRAFFIC_SHADER(FCSRoadTrafficPlanCS, "TrafficPlanCS");
CSROAD_TRAFFIC_SHADER(FCSRoadTrafficMoveCS, "TrafficMoveCS");
CSROAD_TRAFFIC_SHADER(FCSRoadTrafficSpawnCS, "TrafficSpawnCS");
CSROAD_TRAFFIC_SHADER(FCSRoadTrafficResetCS, "TrafficResetCS");
CSROAD_TRAFFIC_SHADER(FCSRoadTrafficRemapCS, "TrafficRemapCS");
CSROAD_TRAFFIC_SHADER(FCSRoadTrafficHideCS, "TrafficHideCS");
CSROAD_TRAFFIC_SHADER(FCSRoadTrafficRenderCS, "TrafficRenderCS");

namespace CSRoadTraffic
{
// CSRoadTraffic.usf: threads a group, the spawn's one group, the GPU's counters (TRAFFIC_STAT_*), occupants a car, the lane flags.
static constexpr int32 GroupSize = 64;
static constexpr int32 NumStats = 8;
static constexpr uint32 EntriesPerCar = uint32(MaxTails) + 1u;
static constexpr uint32 LaneValid = 1u;
static constexpr uint32 LaneConnector = 2u;

// The render thread's buffers of one simulation (FSimulation::Gpu). Let go on the render thread: FSimulation's destructor hands its last
// reference to a render command.
class FGpuState
{
public:
	TRefCountPtr<FRDGPooledBuffer> Lanes;
	TRefCountPtr<FRDGPooledBuffer> Next;
	TRefCountPtr<FRDGPooledBuffer> Curves;
	TRefCountPtr<FRDGPooledBuffer> Distances;
	uint32 NumLanes = 0;
	uint32 NumJunctions = 0;
	// Made once, for MaxCars, by the first render command (FSimulation::EnsureBuffers) and never again: the game thread reads the four instance
	// buffers once bBuffersReady is set, and nothing writes these members after it.
	TRefCountPtr<FRDGPooledBuffer> Cars;
	TRefCountPtr<FRDGPooledBuffer> Stats;
	TRefCountPtr<FRDGPooledBuffer> BodyRows;
	TRefCountPtr<FRDGPooledBuffer> BodyCounter;
	TRefCountPtr<FRDGPooledBuffer> CabinRows;
	TRefCountPtr<FRDGPooledBuffer> CabinCounter;
	std::atomic<bool> bBuffersReady { false };
	// The counters on their way back (FSimulation::RequestStats), and the last that landed.
	TUniquePtr<FRHIGPUBufferReadback> StatsReadback;
	bool bStatsPending = false;
	std::atomic<int32> Alive { 0 };
};

struct FStep
{
	uint32 Index = 0;
	bool bSpawn = false;
};

// What one render command does, in this order: the tests' cars written; every slot emptied and the cars placed afresh (bReset); the cars carried
// over to new lanes (bRemap); the steps; the instances written (bRender; hidden without lanes) or hidden (bHide); the counters read back.
struct FCommand
{
	TSharedPtr<FGpuState, ESPMode::ThreadSafe> Gpu;
	// The slots the passes use (FSimulation::Capacity when the command was made; the buffers hold MaxCars).
	uint32 Capacity = 0;
	uint32 Target = 0;
	uint32 Seed = 1;
	// The steps run before this command (signals and random choices of a reset or a carry-over).
	uint32 Step = 0;
	bool bSignals = true;
	float MaxSpeed = DefaultSpeedLimit;
	float Gap = 2.0f;
	// Where a new car's front goes on its lane (FSimulation::SpawnDistance).
	float SpawnAt = 0.0f;
	FShape Shape;
	bool bLanes = false;
	bool bReset = false;
	bool bRemap = false;
	bool bRender = false;
	bool bHide = false;
	bool bWantStats = false;
	TArray<uint32> Remap;
	TArray<FGpuCar> TestCars;
	TArray<uint32> TestStats;
	TArray<FStep, TInlineAllocator<8>> Steps;
};

namespace
{
void CSRoadTraffic_HashFloat(FXxHash64Builder& Hash, float Value)
{
	Hash.Update(&Value, sizeof(Value));
}

// The new index of every old lane whose key is there once among the new lanes and was there once among the old (MAX_uint32: changed or gone).
TArray<uint32> CSRoadTraffic_Remap(const TArray<uint64>& Old, const TArray<uint64>& New)
{
	TMap<uint64, int32> NewByKey;
	NewByKey.Reserve(New.Num());
	for (int32 Index = 0; Index < New.Num(); Index++)
	{
		int32& Found = NewByKey.FindOrAdd(New[Index], Index);
		if (Found != Index) Found = INDEX_NONE;
	}
	TMap<uint64, int32> OldCount;
	OldCount.Reserve(Old.Num());
	for (const uint64 Key : Old) OldCount.FindOrAdd(Key, 0)++;
	TArray<uint32> Out;
	Out.SetNumUninitialized(Old.Num());
	for (int32 Index = 0; Index < Old.Num(); Index++)
	{
		const int32* Found = NewByKey.Find(Old[Index]);
		Out[Index] = Found && *Found != INDEX_NONE && OldCount.FindChecked(Old[Index]) == 1 ? uint32(*Found) : MAX_uint32;
	}
	return Out;
}

// A structured buffer holding Data (one zeroed element when it is empty).
template<typename T>
FRDGBufferRef CSRoadTraffic_Upload(FRDGBuilder& GraphBuilder, const TArray<T>& Data, const TCHAR* Name, bool bCopySource = false)
{
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(T), uint32(FMath::Max(1, Data.Num())));
	if (bCopySource) Desc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Buffer = GraphBuilder.CreateBuffer(Desc, Name);
	static const T Zero{};
	if (Data.Num() > 0) GraphBuilder.QueueBufferUpload(Buffer, Data.GetData(), uint64(sizeof(T)) * uint64(Data.Num()));
	else GraphBuilder.QueueBufferUpload(Buffer, &Zero, sizeof(T));
	return Buffer;
}

FRDGBufferUAVRef CSRoadTraffic_Scratch(FRDGBuilder& GraphBuilder, uint32 Stride, uint32 Count, const TCHAR* Name)
{
	return GraphBuilder.CreateUAV(GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(Stride, FMath::Max(Count, 1u)), Name));
}

template<typename TShader>
void CSRoadTraffic_Pass(FRDGBuilder& GraphBuilder, const FCSRoadTrafficParameters& Common, FIntVector Groups, FRDGEventName&& Name)
{
	// A copy each: AddPass clears what its shader does not bind, which another pass sharing the block may need (rdg-addpass-clears-shared-params).
	FCSRoadTrafficParameters* Parameters = GraphBuilder.AllocParameters<FCSRoadTrafficParameters>();
	*Parameters = Common;
	TShaderMapRef<TShader> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, MoveTemp(Name), Shader, Parameters, Groups);
}

FIntVector CSRoadTraffic_Groups(uint32 Threads)
{
	return FComputeShaderUtils::GetGroupCount(int32(FMath::Max(Threads, 1u)), GroupSize);
}

// The counters that came back since the last command, if any.
void CSRoadTraffic_LandStats(FGpuState& Gpu)
{
	if (!Gpu.bStatsPending || !Gpu.StatsReadback || !Gpu.StatsReadback->IsReady()) return;
	if (const uint32* Data = static_cast<const uint32*>(Gpu.StatsReadback->Lock(uint32(sizeof(uint32) * NumStats))))
	{
		Gpu.Alive.store(int32(Data[0]), std::memory_order_relaxed);
		Gpu.StatsReadback->Unlock();
	}
	Gpu.bStatsPending = false;
}

// A step's passes: the occupants listed, the moves planned and bid, made; once a second the occupants listed again and the new cars placed.
void CSRoadTraffic_AddSpawn(FRDGBuilder& GraphBuilder, FCSRoadTrafficParameters& Common, uint32 Rounds)
{
	const uint32 ClearThreads = FMath::Max(Common.TrafficNumLanes, Common.TrafficNumJunctions);
	CSRoadTraffic_Pass<FCSRoadTrafficClearCS>(GraphBuilder, Common, CSRoadTraffic_Groups(ClearThreads), RDG_EVENT_NAME("CSRoadTraffic.Clear"));
	CSRoadTraffic_Pass<FCSRoadTrafficOccupyCS>(GraphBuilder, Common, CSRoadTraffic_Groups(Common.TrafficCapacity), RDG_EVENT_NAME("CSRoadTraffic.Occupy"));
	Common.TrafficSpawnRounds = Rounds;
	CSRoadTraffic_Pass<FCSRoadTrafficSpawnCS>(GraphBuilder, Common, FIntVector(1, 1, 1), RDG_EVENT_NAME("CSRoadTraffic.Spawn (%u rounds)", Rounds));
	Common.TrafficSpawnRounds = 1u;
}

void CSRoadTraffic_Run(FRHICommandListImmediate& RHICmdList, FCommand& Command)
{
	FGpuState& Gpu = *Command.Gpu;
	const uint32 Capacity = FMath::Min(Command.Capacity, uint32(MaxCars));
	if (!Gpu.Cars.IsValid() || !Gpu.Stats.IsValid() || Capacity == 0) return;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoadTraffic_Gpu);
	CSRoadTraffic_LandStats(Gpu);
	const bool bLanes = Command.bLanes && Gpu.Lanes.IsValid() && Gpu.NumLanes > 0;
	const bool bSpawns = bLanes && (Command.bReset || Command.Steps.ContainsByPredicate([](const FStep& Step) { return Step.bSpawn; }));
	const bool bSteps = bLanes && Command.Steps.Num() > 0;

	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadTraffic"));
	FCSRoadTrafficParameters Common;
	Common.TrafficNumLanes = bLanes ? Gpu.NumLanes : 0u;
	Common.TrafficNumJunctions = bLanes ? Gpu.NumJunctions : 0u;
	Common.TrafficCapacity = Capacity;
	Common.TrafficTarget = FMath::Min(Command.Target, Capacity);
	Common.TrafficStep = Command.Step;
	Common.TrafficSeed = Command.Seed;
	Common.TrafficSignals = Command.bSignals ? 1u : 0u;
	Common.TrafficSpawnRounds = 1u;
	Common.TrafficNumRemap = 0u;
	Common.TrafficCabins = Command.Shape.bCabins ? 1u : 0u;
	Common.TrafficStepSeconds = float(StepSeconds);
	Common.TrafficMaxSpeed = Command.MaxSpeed;
	Common.TrafficGap = Command.Gap;
	Common.TrafficSpawnAt = Command.SpawnAt;
	Common.TrafficBodyScale = FVector4f(Command.Shape.BodyScale, 0.0f);
	Common.TrafficBodyOffset = FVector4f(Command.Shape.BodyOffset, 0.0f);
	Common.TrafficBodySphere = Command.Shape.BodySphere;
	Common.TrafficCabinScale = FVector4f(Command.Shape.CabinScale, 0.0f);
	Common.TrafficCabinOffset = FVector4f(Command.Shape.CabinOffset, 0.0f);
	Common.TrafficCabinSphere = Command.Shape.CabinSphere;

	const FRDGBufferRef Cars = GraphBuilder.RegisterExternalBuffer(Gpu.Cars);
	const FRDGBufferRef Stats = GraphBuilder.RegisterExternalBuffer(Gpu.Stats);
	const FRDGBufferRef BodyRows = GraphBuilder.RegisterExternalBuffer(Gpu.BodyRows);
	const FRDGBufferRef BodyCounter = GraphBuilder.RegisterExternalBuffer(Gpu.BodyCounter);
	const FRDGBufferRef CabinRows = GraphBuilder.RegisterExternalBuffer(Gpu.CabinRows);
	const FRDGBufferRef CabinCounter = GraphBuilder.RegisterExternalBuffer(Gpu.CabinCounter);
	Common.TrafficCars = GraphBuilder.CreateUAV(Cars);
	Common.TrafficStats = GraphBuilder.CreateUAV(Stats);
	Common.TrafficBodyRows = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(BodyRows, PF_A32B32G32R32F));
	Common.TrafficBodyCount = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(BodyCounter, PF_R32_UINT));
	Common.TrafficCabinRows = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(CabinRows, PF_A32B32G32R32F));
	Common.TrafficCabinCount = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(CabinCounter, PF_R32_UINT));
	if (bLanes)
	{
		Common.TrafficLanes = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Gpu.Lanes));
		Common.TrafficNext = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Gpu.Next));
		Common.TrafficCurves = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Gpu.Curves));
		Common.TrafficDistances = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Gpu.Distances));
	}
	// The step's scratch, made only when a step or a spawn reads it.
	if (bSteps || bSpawns)
	{
		Common.TrafficLaneHeads = CSRoadTraffic_Scratch(GraphBuilder, uint32(sizeof(uint32)), Gpu.NumLanes, TEXT("CSRoadTraffic.LaneHeads"));
		Common.TrafficEntries = CSRoadTraffic_Scratch(GraphBuilder, uint32(sizeof(FUintVector4)), Capacity * EntriesPerCar, TEXT("CSRoadTraffic.Entries"));
		Common.TrafficHolders = CSRoadTraffic_Scratch(GraphBuilder, uint32(sizeof(uint32)), Gpu.NumJunctions, TEXT("CSRoadTraffic.Holders"));
		Common.TrafficBids = CSRoadTraffic_Scratch(GraphBuilder, uint32(sizeof(uint32)), Gpu.NumJunctions, TEXT("CSRoadTraffic.Bids"));
	}
	if (bSpawns)
	{
		Common.TrafficFree = CSRoadTraffic_Scratch(GraphBuilder, uint32(sizeof(uint32)), Capacity, TEXT("CSRoadTraffic.Free"));
		Common.TrafficLastSpawn = CSRoadTraffic_Scratch(GraphBuilder, uint32(sizeof(float)), Command.bReset ? Gpu.NumLanes : 1u, TEXT("CSRoadTraffic.LastSpawn"));
	}

	if (Command.TestCars.Num() > 0)
	{
		const uint32 Count = uint32(FMath::Min(Command.TestCars.Num(), int32(Capacity)));
		const FRDGBufferRef Written = CSRoadTraffic_Upload(GraphBuilder, Command.TestCars, TEXT("CSRoadTraffic.TestCars"), true);
		AddCopyBufferPass(GraphBuilder, Cars, 0, Written, 0, uint64(Count) * sizeof(FGpuCar));
		const FRDGBufferRef Counters = CSRoadTraffic_Upload(GraphBuilder, Command.TestStats, TEXT("CSRoadTraffic.TestStats"), true);
		AddCopyBufferPass(GraphBuilder, Stats, 0, Counters, 0, uint64(FMath::Min(Command.TestStats.Num(), NumStats)) * sizeof(uint32));
	}
	if (Command.bReset)
	{
		CSRoadTraffic_Pass<FCSRoadTrafficResetCS>(GraphBuilder, Common, CSRoadTraffic_Groups(Capacity), RDG_EVENT_NAME("CSRoadTraffic.Reset"));
		if (bLanes) CSRoadTraffic_AddSpawn(GraphBuilder, Common, uint32(ResetRounds));
	}
	if (Command.bRemap && bLanes && Command.Remap.Num() > 0)
	{
		Common.TrafficRemap = GraphBuilder.CreateSRV(CSRoadTraffic_Upload(GraphBuilder, Command.Remap, TEXT("CSRoadTraffic.Remap")));
		Common.TrafficNumRemap = uint32(Command.Remap.Num());
		CSRoadTraffic_Pass<FCSRoadTrafficRemapCS>(GraphBuilder, Common, CSRoadTraffic_Groups(Capacity), RDG_EVENT_NAME("CSRoadTraffic.Remap"));
	}
	if (bSteps)
	{
		const uint32 ClearThreads = FMath::Max(Gpu.NumLanes, Gpu.NumJunctions);
		for (const FStep& Step : Command.Steps)
		{
			RDG_EVENT_SCOPE(GraphBuilder, "CSRoadTraffic.Step %u", Step.Index);
			Common.TrafficStep = Step.Index;
			CSRoadTraffic_Pass<FCSRoadTrafficClearCS>(GraphBuilder, Common, CSRoadTraffic_Groups(ClearThreads), RDG_EVENT_NAME("CSRoadTraffic.Clear"));
			CSRoadTraffic_Pass<FCSRoadTrafficOccupyCS>(GraphBuilder, Common, CSRoadTraffic_Groups(Capacity), RDG_EVENT_NAME("CSRoadTraffic.Occupy"));
			CSRoadTraffic_Pass<FCSRoadTrafficPlanCS>(GraphBuilder, Common, CSRoadTraffic_Groups(Capacity), RDG_EVENT_NAME("CSRoadTraffic.Plan"));
			CSRoadTraffic_Pass<FCSRoadTrafficMoveCS>(GraphBuilder, Common, CSRoadTraffic_Groups(Capacity), RDG_EVENT_NAME("CSRoadTraffic.Move"));
			if (Step.bSpawn) CSRoadTraffic_AddSpawn(GraphBuilder, Common, 1u);
		}
	}
	if (Command.bRender && bLanes) CSRoadTraffic_Pass<FCSRoadTrafficRenderCS>(GraphBuilder, Common, CSRoadTraffic_Groups(Capacity), RDG_EVENT_NAME("CSRoadTraffic.Render"));
	else if (Command.bRender || Command.bHide) CSRoadTraffic_Pass<FCSRoadTrafficHideCS>(GraphBuilder, Common, CSRoadTraffic_Groups(Capacity), RDG_EVENT_NAME("CSRoadTraffic.Hide"));
	if (Command.bWantStats && !Gpu.bStatsPending)
	{
		if (!Gpu.StatsReadback) Gpu.StatsReadback = MakeUnique<FRHIGPUBufferReadback>(TEXT("CSRoadTraffic.Stats"));
		AddEnqueueCopyPass(GraphBuilder, Gpu.StatsReadback.Get(), Stats, uint32(sizeof(uint32) * NumStats));
		Gpu.bStatsPending = true;
	}
	// Where the instanced components read them (their cull and GPU-Scene passes bind them as SRVs).
	for (const FRDGBufferRef Buffer : { BodyRows, BodyCounter, CabinRows, CabinCounter }) GraphBuilder.SetBufferAccessFinal(Buffer, ERHIAccess::SRVMask);
	GraphBuilder.Execute();
}

// A buffer of the GPU state read back, as bytes (blocking; tests).
TArray<uint8> CSRoadTraffic_ReadSync(const TSharedPtr<FGpuState, ESPMode::ThreadSafe>& Gpu, TFunction<TRefCountPtr<FRDGPooledBuffer>(const FGpuState&)> Pick)
{
	TArray<uint8> Out;
	ENQUEUE_RENDER_COMMAND(CSRoadTrafficReadForTest)([Gpu, Pick = MoveTemp(Pick), &Out](FRHICommandListImmediate& RHICmdList)
	{
		const TRefCountPtr<FRDGPooledBuffer> Buffer = Pick(*Gpu);
		if (!Buffer.IsValid()) return;
		const uint32 Bytes = uint32(Buffer->Desc.GetSize());
		FRHIGPUBufferReadback Readback(TEXT("CSRoadTraffic.ReadForTest"));
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadTraffic.ReadForTest"));
		AddEnqueueCopyPass(GraphBuilder, &Readback, GraphBuilder.RegisterExternalBuffer(Buffer), Bytes);
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !Readback.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const void* Data = Readback.Lock(Bytes))
		{
			Out.SetNumUninitialized(int32(Bytes));
			FMemory::Memcpy(Out.GetData(), Data, Bytes);
			Readback.Unlock();
		}
	});
	FlushRenderingCommands();
	return Out;
}

template<typename T>
void CSRoadTraffic_ReadArraySync(const TSharedPtr<FGpuState, ESPMode::ThreadSafe>& Gpu, TFunction<TRefCountPtr<FRDGPooledBuffer>(const FGpuState&)> Pick, TArray<T>& Out)
{
	const TArray<uint8> Bytes = CSRoadTraffic_ReadSync(Gpu, MoveTemp(Pick));
	Out.SetNumUninitialized(Bytes.Num() / int32(sizeof(T)));
	if (Out.Num() > 0) FMemory::Memcpy(Out.GetData(), Bytes.GetData(), Out.NumBytes());
}
}

void FLaneTable::Add(const FLane& Lane, TConstArrayView<CSRoad::Bezier4x3> LaneCurves, TConstArrayView<float> LaneDistances)
{
	const int32 Index = Lanes.Num();
	TArray<CSRoad::Bezier4x3, TInlineAllocator<1>> Straight;
	if (LaneCurves.IsEmpty())
	{
		const float Z = 10.0f * float(Index);
		Straight.Emplace(CSRoad::float3(0.0f, 0.0f, Z), CSRoad::float3(Lane.Length / 3.0f, 0.0f, Z), CSRoad::float3(Lane.Length * 2.0f / 3.0f, 0.0f, Z), CSRoad::float3(Lane.Length, 0.0f, Z));
		LaneCurves = Straight;
	}
	const int32 NumCurves = FMath::Min(LaneCurves.Num(), 255);
	const bool bValid = Lane.bDriveable && FMath::IsFinite(Lane.Length) && Lane.Length > 0.01f;
	FGpuLane& Out = Lanes.AddDefaulted_GetRef();
	Out.Length = Lane.Length;
	Out.SpeedLimit = Lane.SpeedLimit;
	Out.Flags = (bValid ? LaneValid : 0u) | (Lane.bConnector ? LaneConnector : 0u) | (uint32(NumCurves) << 8);
	if (Lane.bConnector && Lane.Junction > 0)
	{
		const int32* Dense = Junctions.Find(Lane.Junction);
		Out.Junction = uint32(Dense ? *Dense : Junctions.Add(Lane.Junction, NumJunctions++)) + 1u;
	}
	const uint32 Group = Lane.SignalGroup >= 0 && Lane.SignalGroup < 0xFFFF ? uint32(Lane.SignalGroup) : 0xFFFFu;
	Out.Signal = Group | (uint32(FMath::Clamp(Lane.SignalGroups, 0, 0xFFFF)) << 16);
	Out.NextFirst = uint32(Next.Num());
	Out.NextCount = uint32(Lane.Next.Num());
	for (const int32 Successor : Lane.Next) Next.Add(uint32(Successor));
	Out.CurveFirst = uint32(Curves.Num() / 3);

	FXxHash64Builder Hash;
	for (int32 Curve = 0; Curve < NumCurves; Curve++)
	{
		const CSRoad::Bezier4x3& C = LaneCurves[Curve];
		Curves.Emplace(C.a.x, C.a.y, C.a.z, C.b.x);
		Curves.Emplace(C.b.y, C.b.z, C.c.x, C.c.y);
		Curves.Emplace(C.c.z, C.d.x, C.d.y, C.d.z);
		for (const CSRoad::float3& P : { C.a, C.b, C.c, C.d })
		{
			CSRoadTraffic_HashFloat(Hash, P.x);
			CSRoadTraffic_HashFloat(Hash, P.y);
			CSRoadTraffic_HashFloat(Hash, P.z);
			Bounds += FVector(P.x, -P.z, P.y) * 100.0;
		}
	}
	CSRoadTraffic_HashFloat(Hash, Lane.Length);
	const uint32 Kind = Out.Flags & (LaneValid | LaneConnector);
	Hash.Update(&Kind, sizeof(Kind));
	Keys.Add(Hash.Finalize().Hash);

	// FRoadLane::Distances as it is, or even steps along a lane that has none.
	const int32 Entries = NumCurves * CurveSteps + 1;
	if (LaneDistances.Num() == Entries) Distances.Append(LaneDistances.GetData(), Entries);
	else for (int32 Entry = 0; Entry < Entries; Entry++) Distances.Add(Lane.Length * float(Entry) / float(Entries - 1));
}

FShape FShape::Make(const FBox& MeshBounds, bool bVehicleMesh, const FBox& CabinBounds)
{
	FShape Out;
	const FBox Bounds = MeshBounds.IsValid ? MeshBounds : FBox(FVector(-50.0), FVector(50.0));
	const FVector Size = bVehicleMesh ? FVector(420.0, 180.0, 150.0) : FVector(420.0, 180.0, 90.0);
	const FVector Scale = Size / Bounds.GetSize().ComponentMax(FVector(1.0));
	const FVector Lift(0.0, 0.0, Size.Z * 0.5 + 10.0);
	Out.BodyScale = FVector3f(Scale);
	Out.BodyOffset = FVector3f(Lift - Bounds.GetCenter() * Scale);
	Out.BodySphere = FVector4f(FVector3f(Lift), float((Bounds.GetExtent() * Scale).Size()));
	const FBox Cabin = CabinBounds.IsValid ? CabinBounds : FBox(FVector(-50.0), FVector(50.0));
	const FVector CabinScale(2.1, 1.5, 0.6);
	const FVector CabinAt(-25.0, 0.0, 120.0);
	Out.CabinScale = FVector3f(CabinScale);
	Out.CabinOffset = FVector3f(CabinAt);
	Out.CabinSphere = FVector4f(FVector3f(CabinAt + Cabin.GetCenter() * CabinScale), float((Cabin.GetExtent() * CabinScale).Size()));
	Out.bCabins = !bVehicleMesh;
	return Out;
}

FSimulation::FSimulation()
	: Gpu(MakeShared<FGpuState, ESPMode::ThreadSafe>())
{
}

FSimulation::~FSimulation()
{
	// The pooled buffers are let go on the render thread, after every command on its way.
	ENQUEUE_RENDER_COMMAND(CSRoadTrafficRelease)([State = MoveTemp(Gpu), Held = TArray<TRefCountPtr<FRDGPooledBuffer>>{ BodyRows, BodyCounter, CabinRows, CabinCounter }](FRHICommandListImmediate&) mutable
	{
		Held.Reset();
		State.Reset();
	});
	BodyRows.SafeRelease();
	BodyCounter.SafeRelease();
	CabinRows.SafeRelease();
	CabinCounter.SafeRelease();
}

int32 FSimulation::GetAliveEstimate() const
{
	return Gpu ? Gpu->Alive.load(std::memory_order_relaxed) : 0;
}

FCommand FSimulation::MakeCommand() const
{
	FCommand Command;
	Command.Gpu = Gpu;
	Command.Capacity = Capacity;
	Command.Target = uint32(Target);
	Command.Seed = Seed;
	Command.Step = uint32(Steps);
	Command.bSignals = bSignals;
	Command.MaxSpeed = MaxSpeed;
	Command.Gap = Gap;
	Command.SpawnAt = SpawnDistance(Gap);
	Command.Shape = Shape;
	Command.bLanes = bLanes;
	return Command;
}

float FSimulation::SpawnDistance(float InGap)
{
	return 2.0f * (CarLength + InGap);
}

void FSimulation::Enqueue(FCommand&& Command)
{
	CommandsEnqueued++;
	ENQUEUE_RENDER_COMMAND(CSRoadTraffic)([Command = MoveTemp(Command)](FRHICommandListImmediate& RHICmdList) mutable { CSRoadTraffic_Run(RHICmdList, Command); });
}

void FSimulation::EnsureBuffers()
{
	if (bBuffersRequested) return;
	bBuffersRequested = true;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoadTraffic_Buffers);
	CommandsEnqueued++;
	// AllocatePooledBuffer is the render thread's. The buffers are made there, once and for the most cars, and every command after this one
	// finds them (render commands run in order); the game thread waits for nothing and takes the instance buffers for the components once they
	// have landed (PollBuffers).
	ENQUEUE_RENDER_COMMAND(CSRoadTrafficBuffers)([State = Gpu](FRHICommandListImmediate& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSRoadTraffic_Buffers);
		auto Make = [](FRDGBufferDesc Desc, const TCHAR* Name)
		{
			Desc.Usage |= EBufferUsageFlags::SourceCopy;
			return AllocatePooledBuffer(Desc, Name);
		};
		// Typed buffers: the instanced component's cull reads Buffer<float4> rows and a Buffer<uint> counter.
		const uint32 Rows = uint32(MaxCars) * CS_GPU_INSTANCED_ROW_FLOAT4S;
		State->BodyRows = Make(FRDGBufferDesc::CreateBufferDesc(sizeof(FVector4f), Rows), TEXT("CSRoadTraffic.BodyRows"));
		State->BodyCounter = Make(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1), TEXT("CSRoadTraffic.BodyCounter"));
		State->CabinRows = Make(FRDGBufferDesc::CreateBufferDesc(sizeof(FVector4f), Rows), TEXT("CSRoadTraffic.CabinRows"));
		State->CabinCounter = Make(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1), TEXT("CSRoadTraffic.CabinCounter"));
		State->Cars = Make(FRDGBufferDesc::CreateStructuredDesc(sizeof(FGpuCar), uint32(MaxCars)), TEXT("CSRoadTraffic.Cars"));
		State->Stats = Make(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), NumStats), TEXT("CSRoadTraffic.Stats"));
		// The counters zeroed: a component handed the rows before a reset has written them draws nothing.
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadTraffic.Buffers"));
		for (const TRefCountPtr<FRDGPooledBuffer>& Counter : { State->BodyCounter, State->CabinCounter })
		{
			const FRDGBufferRef Buffer = GraphBuilder.RegisterExternalBuffer(Counter);
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Buffer, PF_R32_UINT)), 0u);
			GraphBuilder.SetBufferAccessFinal(Buffer, ERHIAccess::SRVMask);
		}
		GraphBuilder.Execute();
		State->bBuffersReady.store(true, std::memory_order_release);
	});
}

bool FSimulation::PollBuffers()
{
	if (BodyRows.IsValid() || !bBuffersRequested || !Gpu->bBuffersReady.load(std::memory_order_acquire)) return false;
	BodyRows = Gpu->BodyRows;
	BodyCounter = Gpu->BodyCounter;
	CabinRows = Gpu->CabinRows;
	CabinCounter = Gpu->CabinCounter;
	return true;
}

void FSimulation::UploadLanes(FLaneTable&& Table)
{
	BytesHandedOver += int64(Table.Lanes.NumBytes() + Table.Next.NumBytes() + Table.Curves.NumBytes() + Table.Distances.NumBytes());
	CommandsEnqueued++;
	ENQUEUE_RENDER_COMMAND(CSRoadTrafficLanes)([State = Gpu, Table = MoveTemp(Table)](FRHICommandListImmediate& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSRoadTraffic_Lanes);
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadTraffic.Lanes"));
		// External first: RDG sets a final access only on an external (or extracted) buffer.
		auto Keep = [&GraphBuilder](FRDGBufferRef Buffer)
		{
			const TRefCountPtr<FRDGPooledBuffer> Kept = GraphBuilder.ConvertToExternalBuffer(Buffer);
			GraphBuilder.SetBufferAccessFinal(Buffer, ERHIAccess::SRVMask);
			return Kept;
		};
		State->Lanes = Keep(CSRoadTraffic_Upload(GraphBuilder, Table.Lanes, TEXT("CSRoadTraffic.Lanes"), true));
		State->Next = Keep(CSRoadTraffic_Upload(GraphBuilder, Table.Next, TEXT("CSRoadTraffic.Next"), true));
		State->Curves = Keep(CSRoadTraffic_Upload(GraphBuilder, Table.Curves, TEXT("CSRoadTraffic.Curves"), true));
		State->Distances = Keep(CSRoadTraffic_Upload(GraphBuilder, Table.Distances, TEXT("CSRoadTraffic.Distances"), true));
		State->NumLanes = uint32(Table.Lanes.Num());
		State->NumJunctions = uint32(Table.NumJunctions);
		GraphBuilder.Execute();
	});
}

void FSimulation::SetLanes(FLaneTable&& Table, bool bCarryOver)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoadTraffic_SetLanes);
	const TArray<uint64> OldKeys = MoveTemp(Keys);
	Keys = Table.Keys;
	// A car reaches 2.4 m off its lane and 1.6 m above it; a body mesh of another size a little more.
	Bounds = Table.Bounds.IsValid ? Table.Bounds.ExpandBy(600.0) : FBox(ForceInit);
	bLanes = true;
	if (!bBuffersRequested)
	{
		// Never reset: nothing on the GPU yet, the lanes wait for the first Reset.
		Pending = MakeUnique<FLaneTable>(MoveTemp(Table));
		bRunning = false;
		return;
	}
	Pending.Reset();
	const bool bKeep = bCarryOver && bRunning;
	UploadLanes(MoveTemp(Table));
	FCommand Command = MakeCommand();
	if (bKeep && OldKeys != Keys)
	{
		Command.Remap = CSRoadTraffic_Remap(OldKeys, Keys);
		Command.bRemap = true;
		BytesHandedOver += int64(Command.Remap.NumBytes());
	}
	// Carried over, the cars show where they are; else they are done with until the next Reset.
	Command.bRender = bKeep;
	Command.bHide = !bKeep;
	bRunning = bKeep;
	Enqueue(MoveTemp(Command));
}

void FSimulation::RetireLanes()
{
	if (!bLanes) return;
	bLanes = false;
	Pending.Reset();
	if (!bBuffersRequested) return;
	FCommand Command = MakeCommand();
	Command.bHide = true;
	Enqueue(MoveTemp(Command));
}

void FSimulation::Reset(int32 Count, uint32 InSeed)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoadTraffic_Reset);
	Gap = FMath::IsFinite(Gap) ? FMath::Clamp(Gap, 0.5f, 20.0f) : 2.0f;
	MaxSpeed = FMath::IsFinite(MaxSpeed) ? FMath::Clamp(MaxSpeed, 0.0f, 55.0f) : DefaultSpeedLimit;
	Target = FMath::Clamp(Count, 0, MaxCars);
	Seed = InSeed != 0u ? InSeed : 1u;
	Steps = 0;
	Remainder = 0.0;
	SpawnClock = 0;
	EnsureBuffers();
	// The slots the passes use; the buffers hold MaxCars (a multiple of 64), so another count changes nothing on the GPU but this.
	Capacity = Align(uint32(FMath::Max(Target, 1)), 64u);
	if (Pending)
	{
		UploadLanes(MoveTemp(*Pending));
		Pending.Reset();
	}
	FCommand Command = MakeCommand();
	Command.bReset = true;
	Command.bRender = true;
	bRunning = bLanes;
	Enqueue(MoveTemp(Command));
}

int32 FSimulation::Advance(double Seconds)
{
	if (!FMath::IsFinite(Seconds) || Seconds <= 0.0 || !bRunning || !bLanes) return 0;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoadTraffic_Step);
	// Bounded catch-up keeps an editor hitch from becoming a teleport.
	Remainder += FMath::Min(Seconds, MaxCatchUp);
	FCommand Command = MakeCommand();
	while (Remainder + 1e-9 >= StepSeconds)
	{
		FStep& Step = Command.Steps.AddDefaulted_GetRef();
		Step.Index = uint32(Steps);
		Step.bSpawn = ++SpawnClock >= StepsPerSpawn;
		if (Step.bSpawn) SpawnClock = 0;
		Steps++;
		Remainder -= StepSeconds;
	}
	const int32 Count = Command.Steps.Num();
	if (Count == 0) return 0;
	Command.bRender = true;
	Command.bWantStats = bWantStats;
	bWantStats = false;
	Enqueue(MoveTemp(Command));
	return Count;
}

TArray<FGpuCar> FSimulation::ReadCarsForTest() const
{
	const TArray<uint8> Bytes = CSRoadTraffic_ReadSync(Gpu, [](const FGpuState& State) { return State.Cars; });
	TArray<FGpuCar> Out;
	// The slots in use: those past them hold what a larger count left (or nothing ever written).
	Out.SetNumUninitialized(FMath::Min(Bytes.Num() / int32(sizeof(FGpuCar)), int32(Capacity)));
	if (Out.Num() > 0) FMemory::Memcpy(Out.GetData(), Bytes.GetData(), Out.NumBytes());
	return Out;
}

FTrafficStats FSimulation::ReadStatsForTest() const
{
	const TArray<uint8> Bytes = CSRoadTraffic_ReadSync(Gpu, [](const FGpuState& State) { return State.Stats; });
	FTrafficStats Out;
	if (Bytes.Num() < int32(sizeof(uint32) * 5)) return Out;
	const uint32* Words = reinterpret_cast<const uint32*>(Bytes.GetData());
	Out.Alive = int32(Words[0]);
	Out.Completed = int32(Words[1]);
	Out.Transitions = int32(Words[2]);
	Out.NextId = int32(Words[3]);
	Out.Spawned = int32(Words[4]);
	return Out;
}

TArray<FVector4f> FSimulation::ReadRowsForTest(bool bCabins) const
{
	const TArray<uint8> Bytes = CSRoadTraffic_ReadSync(Gpu, [bCabins](const FGpuState& State) { return bCabins ? State.CabinRows : State.BodyRows; });
	TArray<FVector4f> Out;
	// The rows of the slots in use, which the components draw (the counter says as many).
	Out.SetNumUninitialized(FMath::Min(Bytes.Num() / int32(sizeof(FVector4f)), int32(Capacity * CS_GPU_INSTANCED_ROW_FLOAT4S)));
	if (Out.Num() > 0) FMemory::Memcpy(Out.GetData(), Bytes.GetData(), Out.NumBytes());
	return Out;
}

void FSimulation::ReadLanesForTest(TArray<FGpuLane>& OutLanes, TArray<uint32>& OutNext, TArray<FVector4f>& OutCurves) const
{
	CSRoadTraffic_ReadArraySync(Gpu, [](const FGpuState& State) { return State.Lanes; }, OutLanes);
	CSRoadTraffic_ReadArraySync(Gpu, [](const FGpuState& State) { return State.Next; }, OutNext);
	CSRoadTraffic_ReadArraySync(Gpu, [](const FGpuState& State) { return State.Curves; }, OutCurves);
	// The buffers hold one zeroed element when empty: as many lanes as uploaded.
	if (OutLanes.Num() > int32(Gpu->NumLanes)) OutLanes.SetNum(int32(Gpu->NumLanes));
}

void FSimulation::WriteCarsForTest(TConstArrayView<FGpuCar> Cars)
{
	EnsureBuffers();
	Capacity = FMath::Min(FMath::Max(Capacity, Align(uint32(FMath::Max(Cars.Num(), 1)), 64u)), uint32(MaxCars));
	if (Pending)
	{
		UploadLanes(MoveTemp(*Pending));
		Pending.Reset();
	}
	FCommand Command = MakeCommand();
	Command.TestCars.Init(FGpuCar(), int32(Capacity));
	uint32 NextId = 0;
	int32 Alive = 0;
	for (int32 Index = 0; Index < Cars.Num() && Index < int32(Capacity); Index++)
	{
		Command.TestCars[Index] = Cars[Index];
		if (Cars[Index].IsEmpty()) continue;
		Alive++;
		NextId = FMath::Max(NextId, Cars[Index].Id + 1u);
	}
	Command.TestStats.Init(0u, NumStats);
	Command.TestStats[0] = uint32(Alive);
	Command.TestStats[3] = NextId;
	Command.bRender = true;
	BytesHandedOver += int64(Command.TestCars.NumBytes());
	bRunning = bLanes;
	Enqueue(MoveTemp(Command));
}
}
