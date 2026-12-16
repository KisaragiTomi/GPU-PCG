#include "CSRoadMapGpu.h"

#include "ComputeShaderGenerateHelper.h"
#include "Containers/Ticker.h"
#include "CSMesh.h"
#include "CSRoadGpuGeometry.h"
#include "CSRoadNet.h"
#include "CSRoadGpuShaders.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "HAL/PlatformProcess.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

#include <atomic>

// The passes of CSRoadMap.usf (CSRoadMapGpu.h), each its own ROADMAP_PASS.
#define CSROADMAP_SHADER(Class, Pass, Entry) \
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); } \
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment) \
	{ \
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment); \
		OutEnvironment.SetDefine(TEXT("ROADMAP_PASS"), Pass); \
	}

class FCSRoadMapClearCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadMapClearCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadMapClearCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, RoadMapClears)
		SHADER_PARAMETER(uint32, RoadMapNumClears)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RoadMapRoadsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RoadMapNodesRW)
	END_SHADER_PARAMETER_STRUCT()

	CSROADMAP_SHADER(FCSRoadMapClearCS, 0, RoadMapClearCS)
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadMapClearCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadMap.usf", "RoadMapClearCS", SF_Compute);

class FCSRoadMapWriteCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadMapWriteCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadMapWriteCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, RoadMapWrites)
		SHADER_PARAMETER(uint32, RoadMapNumWrites)
		SHADER_PARAMETER(FVector4f, RoadMapToMapX)
		SHADER_PARAMETER(FVector4f, RoadMapToMapY)
		SHADER_PARAMETER(FVector4f, RoadMapToMapZ)
		SHADER_PARAMETER(float, RoadMapWidthScale)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<EdgeGeometry>, RoadMapEdgeGeometry)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<EdgeNodeGeometry>, RoadMapStartGeometry)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<EdgeNodeGeometry>, RoadMapEndGeometry)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<Curve>, RoadMapCurves)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<Composition>, RoadMapCompositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<NetCompositionData>, RoadMapCompositionData)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RoadMapRoadsRW)
	END_SHADER_PARAMETER_STRUCT()

	CSROADMAP_SHADER(FCSRoadMapWriteCS, 1, RoadMapWriteCS)
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadMapWriteCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadMap.usf", "RoadMapWriteCS", SF_Compute);

class FCSRoadMapNodeCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadMapNodeCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadMapNodeCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, RoadMapNodeWrites)
		SHADER_PARAMETER(uint32, RoadMapNumNodeWrites)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RoadMapRoadsIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RoadMapNodesRW)
	END_SHADER_PARAMETER_STRUCT()

	CSROADMAP_SHADER(FCSRoadMapNodeCS, 2, RoadMapNodeCS)
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadMapNodeCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadMap.usf", "RoadMapNodeCS", SF_Compute);

class FCSRoadMapGridCountCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadMapGridCountCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadMapGridCountCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RoadMapRoadsIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RoadMapNodesIn)
		SHADER_PARAMETER(uint32, RoadMapRoadSlots)
		SHADER_PARAMETER(uint32, RoadMapNodeSlots)
		SHADER_PARAMETER(float, RoadMapInvCellIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RoadMapStatsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RoadMapGridCounts)
	END_SHADER_PARAMETER_STRUCT()

	CSROADMAP_SHADER(FCSRoadMapGridCountCS, 3, RoadMapGridCountCS)
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadMapGridCountCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadMap.usf", "RoadMapGridCountCS", SF_Compute);

class FCSRoadMapGridScanCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadMapGridScanCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadMapGridScanCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, RoadMapGridCountsIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RoadMapGridOffsetsRW)
	END_SHADER_PARAMETER_STRUCT()

	CSROADMAP_SHADER(FCSRoadMapGridScanCS, 4, RoadMapGridScanCS)
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadMapGridScanCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadMap.usf", "RoadMapGridScanCS", SF_Compute);

class FCSRoadMapGridFillCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadMapGridFillCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadMapGridFillCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RoadMapRoadsIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RoadMapNodesIn)
		SHADER_PARAMETER(uint32, RoadMapRoadSlots)
		SHADER_PARAMETER(uint32, RoadMapNodeSlots)
		SHADER_PARAMETER(float, RoadMapInvCellIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RoadMapStatsRW)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, RoadMapGridOffsetsIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RoadMapGridCursor)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RoadMapGridItemsRW)
		SHADER_PARAMETER(uint32, RoadMapGridCapacity)
	END_SHADER_PARAMETER_STRUCT()

	CSROADMAP_SHADER(FCSRoadMapGridFillCS, 5, RoadMapGridFillCS)
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadMapGridFillCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadMap.usf", "RoadMapGridFillCS", SF_Compute);

class FCSRoadMapQueryCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadMapQueryCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadMapQueryCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSRoadMapParameters, RoadMap)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RoadMapQueryPoints)
		SHADER_PARAMETER(uint32, RoadMapNumQueries)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RoadMapQueryOut)
	END_SHADER_PARAMETER_STRUCT()

	CSROADMAP_SHADER(FCSRoadMapQueryCS, 6, RoadMapQueryCS)
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadMapQueryCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadMap.usf", "RoadMapQueryCS", SF_Compute);

class FCSRoadMapChordsCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadMapChordsCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadMapChordsCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSRoadMapParameters, RoadMap)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint2>, RoadMapChordCurves)
		SHADER_PARAMETER(uint32, RoadMapNumChordCurves)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RoadMapChordOut)
	END_SHADER_PARAMETER_STRUCT()

	CSROADMAP_SHADER(FCSRoadMapChordsCS, 7, RoadMapChordsCS)
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadMapChordsCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadMap.usf", "RoadMapChordsCS", SF_Compute);

class FCSRoadMapTagCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadMapTagCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadMapTagCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, RoadMapTags)
		SHADER_PARAMETER(uint32, RoadMapNumTags)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RoadMapRoadsRW)
	END_SHADER_PARAMETER_STRUCT()

	CSROADMAP_SHADER(FCSRoadMapTagCS, 8, RoadMapTagCS)
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadMapTagCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadMap.usf", "RoadMapTagCS", SF_Compute);

#undef CSROADMAP_SHADER

namespace CSRoad
{
namespace
{
// Every map's id, for its serials: unique in the process (FRoadMapSerial).
uint32 CSRoadMap_NextId()
{
	static std::atomic<uint32> Last { 0 };
	return Last.fetch_add(1u) + 1u;
}

float CSRoadMap_AsFloat(uint32 Bits)
{
	float Value;
	FMemory::Memcpy(&Value, &Bits, sizeof(Value));
	return Value;
}

uint32 CSRoadMap_AsUint(float Value)
{
	uint32 Bits;
	FMemory::Memcpy(&Bits, &Value, sizeof(Bits));
	return Bits;
}

// The grid cells a box (world cm) takes, relative to Origin: a bound, one more each way than its cells (as CSCity::LotsGridCells).
int64 CSRoadMap_Cells(const FBox2D& Box, const FVector2D& Origin)
{
	if (!Box.bIsValid) return 1;
	const FVector2D Min = Box.Min - Origin;
	const FVector2D Max = Box.Max - Origin;
	// Not a number, infinite or past the cells the grid's passes take (ROADMAP_CELL_LIMIT): a cell of room.
	const double Limit = double(RoadMapCellLimit) * RoadMapCellCm;
	if (!(FMath::Abs(Min.X) < Limit && FMath::Abs(Min.Y) < Limit && FMath::Abs(Max.X) < Limit && FMath::Abs(Max.Y) < Limit)) return 1;
	const int64 X = FMath::FloorToInt64(Max.X / RoadMapCellCm) - FMath::FloorToInt64(Min.X / RoadMapCellCm) + 2;
	const int64 Y = FMath::FloorToInt64(Max.Y / RoadMapCellCm) - FMath::FloorToInt64(Min.Y / RoadMapCellCm) + 2;
	return FMath::Clamp<int64>(X * Y, 1, 1 << 20);
}

// A node's loose box (world cm): its place, and its reach round it.
FBox2D CSRoadMap_NodeBox(const FVector2D& At, double Reach)
{
	return FBox2D(At - FVector2D(Reach), At + FVector2D(Reach));
}

// Whether Inner lies within Outer, sides included.
bool CSRoadMap_Within(const FBox2D& Outer, const FBox2D& Inner)
{
	return Outer.bIsValid && Inner.bIsValid && Inner.Min.X >= Outer.Min.X && Inner.Min.Y >= Outer.Min.Y && Inner.Max.X <= Outer.Max.X && Inner.Max.Y <= Outer.Max.Y;
}

// Whether a box is a number and finite on every side (an invalid one is: it says nothing).
bool CSRoadMap_Finite(const FBox2D& Box)
{
	return !Box.bIsValid || (FMath::IsFinite(Box.Min.X) && FMath::IsFinite(Box.Min.Y) && FMath::IsFinite(Box.Max.X) && FMath::IsFinite(Box.Max.Y));
}

// Slots as runs of consecutive ones (first, count), in order.
TArray<FUintVector2> CSRoadMap_Runs(TArray<uint32>& Slots)
{
	Slots.Sort();
	TArray<FUintVector2> Runs;
	for (const uint32 Slot : Slots)
	{
		if (Runs.Num() > 0 && Runs.Last().X + Runs.Last().Y == Slot) Runs.Last().Y++;
		else if (Runs.Num() == 0 || Runs.Last().X + Runs.Last().Y < Slot) Runs.Add(FUintVector2(Slot, 1u));
	}
	return Runs;
}

// A dispatch's groups of 64 over Count items, at most 65535 (the GPU rules of 11-24; past that the rest is left out, logged).
FIntVector CSRoadMap_Groups(uint32 Count)
{
	if (Count > RoadMapMaxItems) UE_LOG(LogCSRoadNet, Error, TEXT("CSRoadMap: %u items in one pass, more than %u: the rest left out"), Count, RoadMapMaxItems);
	return FComputeShaderUtils::GetGroupCount(int32(FMath::Min(Count, RoadMapMaxItems)), 64);
}

// The buffer grown to Need slots of Stride float4s, what it held kept and the rest zero; registered as it is when it has room.
FRDGBufferRef CSRoadMap_Grow(FRDGBuilder& GraphBuilder, TRefCountPtr<FRDGPooledBuffer>& Pooled, uint32& Capacity, uint32 Need, uint32 Stride, const TCHAR* Name)
{
	const FRDGBufferRef Held = Pooled.IsValid() ? GraphBuilder.RegisterExternalBuffer(Pooled, Name) : FRDGBufferRef(nullptr);
	if (Held && Capacity >= Need) return Held;
	const uint32 Slots = FMath::Max3(Need, Capacity * 2u, 256u);
	const FRDGBufferRef Grown = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), Slots * Stride), Name);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Grown), 0u);
	if (Held && Capacity > 0) AddCopyBufferPass(GraphBuilder, Grown, 0, Held, 0, uint64(Capacity) * Stride * sizeof(FVector4f));
	Capacity = Slots;
	GraphBuilder.QueueBufferExtraction(Grown, &Pooled);
	return Grown;
}

template<typename T>
FRDGBufferSRVRef CSRoadMap_Upload(FRDGBuilder& GraphBuilder, const TArray<T>& Rows, const TCHAR* Name)
{
	if (Rows.Num() > 0) return CSHelper::CreateUploadedStructuredBuffer<T>(GraphBuilder, Rows, Name, false, true).SRV;
	TArray<T> One;
	One.AddZeroed();
	return CSHelper::CreateUploadedStructuredBuffer<T>(GraphBuilder, One, Name, false, true).SRV;
}

// An update's records on their way back to the mirror (FRoadMapGpu::FMirror): the runs of slots it wrote or cleared, roads then nodes,
// copied into one buffer read back (as FPagePool::ReadStroke); the keys and loose boxes of the slots it wrote. Made on the game thread, which
// lands it; its rows filled on the render thread.
struct FCSRoadMap_MirrorRead
{
	FRoadMapSerial Serial = 0;
	// A Reset: the mirror empties before its rows land. A whole read (after one failed): every slot, every key.
	bool bClear = false;
	bool bWhole = false;
	uint32 RoadSlots = 0;
	uint32 NodeSlots = 0;
	TArray<FUintVector2> RoadRuns;
	TArray<FUintVector2> NodeRuns;
	TArray<TPair<uint32, uint64>> RoadKeys;
	TArray<TPair<uint32, uint64>> NodeKeys;
	TArray<TPair<uint32, FBox2D>> RoadBoxes;
	TArray<TPair<uint32, FBox2D>> NodeBoxes;
	// Float4s read back, and they once read.
	uint32 Rows = 0;
	TArray<FVector4f> Data;
	// 0 on its way, 1 read, 2 could not be read.
	std::atomic<int32> State { 0 };
	// Render thread.
	FRHIGPUBufferReadback* Readback = nullptr;

	~FCSRoadMap_MirrorRead()
	{
		if (!Readback) return;
		FRHIGPUBufferReadback* Doomed = Readback;
		ENQUEUE_RENDER_COMMAND(CSRoadMapMirrorReadGone)([Doomed](FRHICommandListImmediate&) { delete Doomed; });
	}

	// Render thread, in a graph after the map's passes: the runs copied out of Roads and Nodes, and read back.
	void Enqueue(FRDGBuilder& GraphBuilder, FRDGBufferRef Roads, FRDGBufferRef Nodes)
	{
		if (Rows == 0) return;
		FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), Rows);
		Desc.Usage |= EBufferUsageFlags::SourceCopy;
		const FRDGBufferRef Out = GraphBuilder.CreateBuffer(Desc, TEXT("CSRoadMap.MirrorRows"));
		const uint64 RoadBytes = uint64(RoadMapRoadStride) * sizeof(FVector4f);
		const uint64 NodeBytes = uint64(RoadMapNodeStride) * sizeof(FVector4f);
		uint64 At = 0;
		for (const FUintVector2& Run : RoadRuns)
		{
			AddCopyBufferPass(GraphBuilder, Out, At, Roads, uint64(Run.X) * RoadBytes, uint64(Run.Y) * RoadBytes);
			At += uint64(Run.Y) * RoadBytes;
		}
		for (const FUintVector2& Run : NodeRuns)
		{
			AddCopyBufferPass(GraphBuilder, Out, At, Nodes, uint64(Run.X) * NodeBytes, uint64(Run.Y) * NodeBytes);
			At += uint64(Run.Y) * NodeBytes;
		}
		Readback = new FRHIGPUBufferReadback(TEXT("CSRoadMap.MirrorReadback"));
		AddEnqueueCopyPass(GraphBuilder, Readback, Out, Rows * uint32(sizeof(FVector4f)));
	}

	// Render thread: read, if it is back. Whether it is no longer on its way (bWait: always, the GPU idle by then; one not back is given up).
	bool Look(bool bWait)
	{
		if (State.load(std::memory_order_acquire) != 0) return true;
		// Its graph made none: it will never come.
		if (!Readback)
		{
			State.store(2, std::memory_order_release);
			return true;
		}
		for (int32 Round = 0; bWait && Round < 2000 && !Readback->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (!Readback->IsReady())
		{
			if (!bWait) return false;
			State.store(2, std::memory_order_release);
			return true;
		}
		const uint32 Bytes = Rows * uint32(sizeof(FVector4f));
		if (const void* Source = Readback->Lock(Bytes))
		{
			Data.SetNumUninitialized(int32(Rows));
			FMemory::Memcpy(Data.GetData(), Source, Bytes);
			Readback->Unlock();
			State.store(1, std::memory_order_release);
		}
		else State.store(2, std::memory_order_release);
		return true;
	}
};

// One update of the map on the render thread (FRoadMapGpu::Submit).
struct FCSRoadMap_Update
{
	TSharedPtr<FRoadMapGpuData> Data;
	FVector2D Origin = FVector2D::ZeroVector;
	bool bClear = false;
	FPooledGeometry Geometry;
	bool bGeometry = false;
	TArray<FUintVector4> Writes;
	TArray<FUintVector4> NodeWrites;
	TArray<uint32> Clears;
	// Records written as they are (WriteSyntheticForTest): their slots, and RoadMapRoadStride rows each.
	TArray<uint32> RawSlots;
	TArray<FVector4f> RawRows;
	// Roads retagged (Retag), a row each: (slot, flags (RoadMapFlag::Alley, Plots), its spline's low and high 32 bits).
	TArray<FUintVector4> Tags;
	uint32 RoadSlots = 0;
	uint32 NodeSlots = 0;
	uint32 GridCapacity = 1;
	FVector4f ToMap[3] = { FVector4f::Zero(), FVector4f::Zero(), FVector4f::Zero() };
	float WidthScale = 100.0f;
	FRoadMapSerial Serial = 0;
	// What the mirror reads back of it.
	TSharedPtr<FCSRoadMap_MirrorRead, ESPMode::ThreadSafe> Read;

	void Run(FRHICommandListImmediate& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_RoadMapUpdate);
		FRoadMapGpuData& D = *Data;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadMap.Update"));
		if (bClear)
		{
			D.Roads.SafeRelease();
			D.Nodes.SafeRelease();
			D.RoadCapacity = 0;
			D.NodeCapacity = 0;
		}
		D.Origin = Origin;
		const FRDGBufferRef Roads = CSRoadMap_Grow(GraphBuilder, D.Roads, D.RoadCapacity, FMath::Max(RoadSlots, 1u), RoadMapRoadStride, TEXT("CSRoadMap.Roads"));
		const FRDGBufferRef Nodes = CSRoadMap_Grow(GraphBuilder, D.Nodes, D.NodeCapacity, FMath::Max(NodeSlots, 1u), RoadMapNodeStride, TEXT("CSRoadMap.Nodes"));

		// What went, every row zero.
		if (Clears.Num() > 0)
		{
			FCSRoadMapClearCS::FParameters* Params = GraphBuilder.AllocParameters<FCSRoadMapClearCS::FParameters>();
			Params->RoadMapClears = CSRoadMap_Upload(GraphBuilder, Clears, TEXT("CSRoadMap.Clears"));
			Params->RoadMapNumClears = uint32(Clears.Num());
			Params->RoadMapRoadsRW = GraphBuilder.CreateUAV(Roads);
			Params->RoadMapNodesRW = GraphBuilder.CreateUAV(Nodes);
			TShaderMapRef<FCSRoadMapClearCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadMap.Clear (%d)", Clears.Num()), Shader, Params, CSRoadMap_Groups(uint32(Clears.Num())));
		}

		// The roads written, from the build's own tables.
		if (Writes.Num() > 0 && bGeometry && Geometry.IsValid())
		{
			const FGpuGeometryOutput Built = Geometry.Register(GraphBuilder);
			const uint32 Count = uint32(Writes.Num() / 2);
			FCSRoadMapWriteCS::FParameters* Params = GraphBuilder.AllocParameters<FCSRoadMapWriteCS::FParameters>();
			Params->RoadMapWrites = CSRoadMap_Upload(GraphBuilder, Writes, TEXT("CSRoadMap.Writes"));
			Params->RoadMapNumWrites = Count;
			Params->RoadMapToMapX = ToMap[0];
			Params->RoadMapToMapY = ToMap[1];
			Params->RoadMapToMapZ = ToMap[2];
			Params->RoadMapWidthScale = WidthScale;
			Params->RoadMapEdgeGeometry = GraphBuilder.CreateSRV(Built.EdgeGeometry);
			Params->RoadMapStartGeometry = GraphBuilder.CreateSRV(Built.StartNodeGeometry);
			Params->RoadMapEndGeometry = GraphBuilder.CreateSRV(Built.EndNodeGeometry);
			Params->RoadMapCurves = Built.Parameters->CurveData;
			Params->RoadMapCompositions = Built.Parameters->CompositionData;
			Params->RoadMapCompositionData = Built.Parameters->PrefabCompositionData;
			Params->RoadMapRoadsRW = GraphBuilder.CreateUAV(Roads);
			TShaderMapRef<FCSRoadMapWriteCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadMap.Write (%u)", Count), Shader, Params, CSRoadMap_Groups(Count));
		}

		// Records written as they are, a copy a slot (tests: a few).
		if (RawSlots.Num() > 0)
		{
			const FRDGBufferRef Raw = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, RawRows, TEXT("CSRoadMap.RawRecords"), false, false).Buffer;
			const uint64 Bytes = uint64(RoadMapRoadStride) * sizeof(FVector4f);
			for (int32 I = 0; I < RawSlots.Num(); I++) AddCopyBufferPass(GraphBuilder, Roads, uint64(RawSlots[I]) * Bytes, Raw, uint64(I) * Bytes, Bytes);
		}

		// Roads retagged (Retag): their alley and plots flags and their spline, the rest of each record as it is.
		if (Tags.Num() > 0)
		{
			FCSRoadMapTagCS::FParameters* Params = GraphBuilder.AllocParameters<FCSRoadMapTagCS::FParameters>();
			Params->RoadMapTags = CSRoadMap_Upload(GraphBuilder, Tags, TEXT("CSRoadMap.Tags"));
			Params->RoadMapNumTags = uint32(Tags.Num());
			Params->RoadMapRoadsRW = GraphBuilder.CreateUAV(Roads);
			TShaderMapRef<FCSRoadMapTagCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadMap.Tag (%d)", Tags.Num()), Shader, Params, CSRoadMap_Groups(uint32(Tags.Num())));
		}

		// The nodes the roads that came or went end on.
		if (NodeWrites.Num() > 0)
		{
			const uint32 Count = uint32(NodeWrites.Num() / 5);
			FCSRoadMapNodeCS::FParameters* Params = GraphBuilder.AllocParameters<FCSRoadMapNodeCS::FParameters>();
			Params->RoadMapNodeWrites = CSRoadMap_Upload(GraphBuilder, NodeWrites, TEXT("CSRoadMap.NodeWrites"));
			Params->RoadMapNumNodeWrites = Count;
			Params->RoadMapRoadsIn = GraphBuilder.CreateSRV(Roads);
			Params->RoadMapNodesRW = GraphBuilder.CreateUAV(Nodes);
			TShaderMapRef<FCSRoadMapNodeCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadMap.Nodes (%u)", Count), Shader, Params, CSRoadMap_Groups(Count));
		}

		// Every record binned again: count, offsets, fill.
		const float InvCell = float(1.0 / RoadMapCellCm);
		const uint32 Items = RoadSlots + NodeSlots;
		const FRDGBufferRef Stats = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 2), TEXT("CSRoadMap.Stats"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Stats), 0u);
		const FRDGBufferRef Counts = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), RoadMapBuckets), TEXT("CSRoadMap.GridCounts"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Counts), 0u);
		if (Items > 0)
		{
			FCSRoadMapGridCountCS::FParameters* Params = GraphBuilder.AllocParameters<FCSRoadMapGridCountCS::FParameters>();
			Params->RoadMapRoadsIn = GraphBuilder.CreateSRV(Roads);
			Params->RoadMapNodesIn = GraphBuilder.CreateSRV(Nodes);
			Params->RoadMapRoadSlots = RoadSlots;
			Params->RoadMapNodeSlots = NodeSlots;
			Params->RoadMapInvCellIn = InvCell;
			Params->RoadMapStatsRW = GraphBuilder.CreateUAV(Stats);
			Params->RoadMapGridCounts = GraphBuilder.CreateUAV(Counts);
			TShaderMapRef<FCSRoadMapGridCountCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadMap.GridCount"), Shader, Params, CSRoadMap_Groups(Items));
		}
		const FRDGBufferRef Offsets = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), RoadMapBuckets + 1u), TEXT("CSRoadMap.GridOffsets"));
		{
			FCSRoadMapGridScanCS::FParameters* Params = GraphBuilder.AllocParameters<FCSRoadMapGridScanCS::FParameters>();
			Params->RoadMapGridCountsIn = GraphBuilder.CreateSRV(Counts);
			Params->RoadMapGridOffsetsRW = GraphBuilder.CreateUAV(Offsets);
			TShaderMapRef<FCSRoadMapGridScanCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadMap.GridScan"), Shader, Params, FIntVector(1, 1, 1));
		}
		const uint32 Capacity = FMath::Max(GridCapacity, 1u);
		const FRDGBufferRef GridItems = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Capacity), TEXT("CSRoadMap.GridItems"));
		if (Items > 0)
		{
			// The counts again, as each bucket's cursor.
			const FRDGBufferRef Cursor = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), RoadMapBuckets), TEXT("CSRoadMap.GridCursor"));
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Cursor), 0u);
			FCSRoadMapGridFillCS::FParameters* Params = GraphBuilder.AllocParameters<FCSRoadMapGridFillCS::FParameters>();
			Params->RoadMapRoadsIn = GraphBuilder.CreateSRV(Roads);
			Params->RoadMapNodesIn = GraphBuilder.CreateSRV(Nodes);
			Params->RoadMapRoadSlots = RoadSlots;
			Params->RoadMapNodeSlots = NodeSlots;
			Params->RoadMapInvCellIn = InvCell;
			Params->RoadMapStatsRW = GraphBuilder.CreateUAV(Stats);
			Params->RoadMapGridOffsetsIn = GraphBuilder.CreateSRV(Offsets);
			Params->RoadMapGridCursor = GraphBuilder.CreateUAV(Cursor);
			Params->RoadMapGridItemsRW = GraphBuilder.CreateUAV(GridItems);
			Params->RoadMapGridCapacity = Capacity;
			TShaderMapRef<FCSRoadMapGridFillCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadMap.GridFill"), Shader, Params, CSRoadMap_Groups(Items));
		}
		else AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(GridItems), 0u);
		// What the mirror reads back: the slots this wrote or cleared, as they are now.
		if (Read) Read->Enqueue(GraphBuilder, Roads, Nodes);
		GraphBuilder.QueueBufferExtraction(Offsets, &D.GridOffsets);
		GraphBuilder.QueueBufferExtraction(GridItems, &D.GridItems);
		GraphBuilder.QueueBufferExtraction(Stats, &D.Stats);
		GraphBuilder.Execute();
		D.RoadSlots = RoadSlots;
		D.NodeSlots = NodeSlots;
		D.GridCapacity = Capacity;
		D.Serial = Serial;
	}
};
}

// ---------------------------------------------------------------------------------------------------------------------
// Binding.
// ---------------------------------------------------------------------------------------------------------------------

void SetRoadMapParameters(FRDGBuilder& GraphBuilder, const FRoadMapGpuData* Data, const FVector2D& CallerOrigin, FCSRoadMapParameters& Out)
{
	const bool bOn = Data && Data->Roads.IsValid() && Data->Nodes.IsValid() && Data->GridOffsets.IsValid() && Data->GridItems.IsValid() && Data->RoadSlots > 0;
	Out.RoadMapInvCell = float(1.0 / RoadMapCellCm);
	if (bOn)
	{
		Out.RoadMapRoads = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Data->Roads, TEXT("CSRoadMap.Roads")));
		Out.RoadMapNodes = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Data->Nodes, TEXT("CSRoadMap.Nodes")));
		Out.RoadMapGridOffsets = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Data->GridOffsets, TEXT("CSRoadMap.GridOffsets")));
		Out.RoadMapGridItems = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Data->GridItems, TEXT("CSRoadMap.GridItems")));
		Out.RoadMapShift = FVector2f(CallerOrigin - Data->Origin);
		Out.RoadMapItems = Data->GridCapacity;
		Out.RoadMapOn = 1u;
		return;
	}
	Out.RoadMapRoads = GraphBuilder.CreateSRV(GpuDetail::Zeroed<FVector4f>(GraphBuilder, 1, TEXT("CSRoadMap.NoRoads")));
	Out.RoadMapNodes = GraphBuilder.CreateSRV(GpuDetail::Zeroed<FVector4f>(GraphBuilder, 1, TEXT("CSRoadMap.NoNodes")));
	Out.RoadMapGridOffsets = GraphBuilder.CreateSRV(GpuDetail::Zeroed<uint32>(GraphBuilder, 1, TEXT("CSRoadMap.NoGridOffsets")));
	Out.RoadMapGridItems = GraphBuilder.CreateSRV(GpuDetail::Zeroed<uint32>(GraphBuilder, 1, TEXT("CSRoadMap.NoGridItems")));
	Out.RoadMapShift = FVector2f::ZeroVector;
	Out.RoadMapItems = 0u;
	Out.RoadMapOn = 0u;
}

// ---------------------------------------------------------------------------------------------------------------------
// The mirror's records read (CSRoadMapCommon.ush's layout).
// ---------------------------------------------------------------------------------------------------------------------

uint32 FRoadMapMirror::RoadFlags(uint32 Slot) const
{
	return Slot < RoadSlots ? CSRoadMap_AsUint(Roads[int32(Slot * RoadMapRoadStride)].X) : 0u;
}

uint32 FRoadMapMirror::RoadNode(uint32 Slot, bool bEnd) const
{
	if (Slot >= RoadSlots) return RoadMapNone;
	const FVector4f& Head = Roads[int32(Slot * RoadMapRoadStride)];
	return CSRoadMap_AsUint(bEnd ? Head.Z : Head.Y);
}

FBox2D FRoadMapMirror::RoadBox(uint32 Slot) const
{
	if (Slot >= RoadSlots) return FBox2D(ForceInit);
	const FVector4f& Box = Roads[int32(Slot * RoadMapRoadStride + 1u)];
	return FBox2D(FVector2D(Box.X, Box.Y) + Origin, FVector2D(Box.Z, Box.W) + Origin);
}

double FRoadMapMirror::RoadHalfWidth(uint32 Slot) const
{
	return Slot < RoadSlots ? double(Roads[int32(Slot * RoadMapRoadStride + 2u)].Z) : 0.0;
}

float FRoadMapMirror::RoadDeckBottom(uint32 Slot) const
{
	return Slot < RoadSlots ? Roads[int32(Slot * RoadMapRoadStride + RoadMapDeckRow)].X : 0.0f;
}

uint64 FRoadMapMirror::RoadGroup(uint32 Slot) const
{
	if (Slot >= RoadSlots) return 0u;
	const FVector4f& Deck = Roads[int32(Slot * RoadMapRoadStride + RoadMapDeckRow)];
	return uint64(CSRoadMap_AsUint(Deck.Y)) | (uint64(CSRoadMap_AsUint(Deck.Z)) << 32);
}

void FRoadMapMirror::RoadCurve(uint32 Slot, uint32 K, FVector (&Out)[4]) const
{
	for (FVector& Point : Out) Point = FVector::ZeroVector;
	if (Slot >= RoadSlots || K >= 15u) return;
	const FVector4f* R = &Roads[int32(Slot * RoadMapRoadStride + 3u + K * 3u)];
	Out[0] = FVector(R[0].X, R[0].Y, R[0].Z);
	Out[1] = FVector(R[0].W, R[1].X, R[1].Y);
	Out[2] = FVector(R[1].Z, R[1].W, R[2].X);
	Out[3] = FVector(R[2].Y, R[2].Z, R[2].W);
	for (FVector& Point : Out) Point += FVector(Origin, 0.0);
}

FVector FRoadMapMirror::NodeAt(uint32 Slot) const
{
	if (Slot >= NodeSlots) return FVector::ZeroVector;
	const FVector4f& Head = Nodes[int32(Slot * RoadMapNodeStride)];
	return FVector(double(Head.X) + Origin.X, double(Head.Y) + Origin.Y, Head.Z);
}

double FRoadMapMirror::NodeReach(uint32 Slot) const
{
	return Slot < NodeSlots ? double(Nodes[int32(Slot * RoadMapNodeStride + 1u)].X) : 0.0;
}

uint32 FRoadMapMirror::NodeRoadCount(uint32 Slot) const
{
	return Slot < NodeSlots ? (CSRoadMap_AsUint(Nodes[int32(Slot * RoadMapNodeStride)].W) >> 8u) & 255u : 0u;
}

uint32 FRoadMapMirror::NodeRoad(uint32 Slot, uint32 I) const
{
	if (Slot >= NodeSlots || I >= uint32(RoadMapNodeRoads)) return RoadMapNone;
	return CSRoadMap_AsUint(Nodes[int32(Slot * RoadMapNodeStride + 2u + (I >> 2u))][int32(I & 3u)]);
}

float FRoadMapMirror::NodeWay(uint32 Slot, uint32 I) const
{
	if (Slot >= NodeSlots || I >= uint32(RoadMapNodeRoads)) return 0.0f;
	return Nodes[int32(Slot * RoadMapNodeStride + 6u + (I >> 2u))][int32(I & 3u)];
}

void FRoadMapMirror::RoadsIn(const FBox2D& Box, TArray<uint32>& Out) const
{
	Out.Reset();
	for (uint32 Slot = 0; Slot < RoadSlots; Slot++)
	{
		if ((RoadFlags(Slot) & RoadMapFlag::Valid) == 0u) continue;
		if (RoadBox(Slot).Intersect(Box)) Out.Add(Slot);
	}
}

// ---------------------------------------------------------------------------------------------------------------------
// The mirror (game thread; its readbacks looked at on the render thread).
// ---------------------------------------------------------------------------------------------------------------------

class FRoadMapGpu::FMirror : public TSharedFromThis<FRoadMapGpu::FMirror, ESPMode::ThreadSafe>
{
public:
	FRoadMapMirror Copy;
	// The updates' readbacks not landed yet, in order.
	TArray<TSharedRef<FCSRoadMap_MirrorRead, ESPMode::ThreadSafe>> Queue;
	// A look on its way on the render thread.
	std::atomic<bool> bLooking { false };
	// A readback could not be read: the ones after it are dropped until a whole read lands (bWholeAsked: one is on its way).
	bool bBroken = false;
	bool bWholeAsked = false;
	FTSTicker::FDelegateHandle Ticker;
	// Records found outside the boxes their update logged.
	int32 LooseMisses = 0;

	void Land(FCSRoadMap_MirrorRead& Read)
	{
		const bool bRead = Read.State.load(std::memory_order_acquire) == 1 && Read.Data.Num() == int32(Read.Rows);
		if (!bRead)
		{
			if (!bBroken) UE_LOG(LogCSRoadNet, Warning, TEXT("CSRoadMap: the mirror's readback of update %u did not come back; the map is read again whole"), uint32(Read.Serial));
			bBroken = true;
			if (Read.bWhole) bWholeAsked = false;
			return;
		}
		if (bBroken && !Read.bWhole) return;
		if (Read.bClear)
		{
			Copy.Roads.Reset();
			Copy.Nodes.Reset();
			Copy.RoadKeys.Reset();
			Copy.NodeKeys.Reset();
		}
		// The slots as the GPU holds them: those it has grown to are zero there too (CSRoadMap_Grow).
		Copy.RoadSlots = Read.RoadSlots;
		Copy.NodeSlots = Read.NodeSlots;
		Copy.Roads.SetNumZeroed(int32(Read.RoadSlots * RoadMapRoadStride));
		Copy.Nodes.SetNumZeroed(int32(Read.NodeSlots * RoadMapNodeStride));
		Copy.RoadKeys.SetNumZeroed(int32(Read.RoadSlots));
		Copy.NodeKeys.SetNumZeroed(int32(Read.NodeSlots));
		if (Read.bWhole)
		{
			FMemory::Memzero(Copy.RoadKeys.GetData(), Copy.RoadKeys.Num() * sizeof(uint64));
			FMemory::Memzero(Copy.NodeKeys.GetData(), Copy.NodeKeys.Num() * sizeof(uint64));
		}
		const FVector4f* Row = Read.Data.GetData();
		for (const FUintVector2& Run : Read.RoadRuns)
		{
			if (Run.X + Run.Y <= Read.RoadSlots) FMemory::Memcpy(&Copy.Roads[int32(Run.X * RoadMapRoadStride)], Row, uint64(Run.Y) * RoadMapRoadStride * sizeof(FVector4f));
			Row += uint64(Run.Y) * RoadMapRoadStride;
		}
		for (const FUintVector2& Run : Read.NodeRuns)
		{
			if (Run.X + Run.Y <= Read.NodeSlots) FMemory::Memcpy(&Copy.Nodes[int32(Run.X * RoadMapNodeStride)], Row, uint64(Run.Y) * RoadMapNodeStride * sizeof(FVector4f));
			Row += uint64(Run.Y) * RoadMapNodeStride;
		}
		for (const TPair<uint32, uint64>& Pair : Read.RoadKeys) if (Pair.Key < Read.RoadSlots) Copy.RoadKeys[int32(Pair.Key)] = Pair.Value;
		for (const TPair<uint32, uint64>& Pair : Read.NodeKeys) if (Pair.Key < Read.NodeSlots) Copy.NodeKeys[int32(Pair.Key)] = Pair.Value;
		// The change log logged these where the records lie (CSRoadMapGpu.h): a record outside its box would be missed by the readers.
		for (const TPair<uint32, FBox2D>& Pair : Read.RoadBoxes)
		{
			if ((Copy.RoadFlags(Pair.Key) & RoadMapFlag::Valid) == 0u || CSRoadMap_Within(Pair.Value, Copy.RoadBox(Pair.Key))) continue;
			if (LooseMisses++ == 0) UE_LOG(LogCSRoadNet, Warning, TEXT("CSRoadMap: road slot %u lies outside the box its update logged (a junction reaching past 60 m?); readers may miss that change"), Pair.Key);
		}
		for (const TPair<uint32, FBox2D>& Pair : Read.NodeBoxes)
		{
			if (Pair.Key >= Copy.NodeSlots || (CSRoadMap_AsUint(Copy.Nodes[int32(Pair.Key * RoadMapNodeStride)].W) & RoadMapFlag::Valid) == 0u) continue;
			const FVector At = Copy.NodeAt(Pair.Key);
			if (CSRoadMap_Within(Pair.Value, CSRoadMap_NodeBox(FVector2D(At), Copy.NodeReach(Pair.Key)))) continue;
			if (LooseMisses++ == 0) UE_LOG(LogCSRoadNet, Warning, TEXT("CSRoadMap: node slot %u reaches outside the box its update logged; readers may miss that change"), Pair.Key);
		}
		Copy.Serial = Read.Serial;
		if (Read.bWhole)
		{
			bBroken = false;
			bWholeAsked = false;
		}
	}

	// What has come back landed, in order; a look asked for the rest, and a ticker to land it, or (bWait) the GPU waited for and all landed.
	void Pump(bool bWait)
	{
		auto LandBack = [this]()
		{
			int32 Landed = 0;
			while (Landed < Queue.Num() && Queue[Landed]->State.load(std::memory_order_acquire) != 0) Land(*Queue[Landed++]);
			if (Landed > 0) Queue.RemoveAt(0, Landed);
		};
		LandBack();
		if (Queue.Num() == 0) return;
		if (bWait)
		{
			ENQUEUE_RENDER_COMMAND(CSRoadMapMirrorWait)([Reads = Queue](FRHICommandListImmediate& RHICmdList)
			{
				RHICmdList.SubmitAndBlockUntilGPUIdle();
				for (const TSharedRef<FCSRoadMap_MirrorRead, ESPMode::ThreadSafe>& Read : Reads) Read->Look(true);
			});
			UCSMesh::CountedBlockingFlush();
			LandBack();
			return;
		}
		if (!bLooking.exchange(true))
		{
			ENQUEUE_RENDER_COMMAND(CSRoadMapMirrorLook)([Self = AsShared(), Reads = Queue](FRHICommandListImmediate&)
			{
				for (const TSharedRef<FCSRoadMap_MirrorRead, ESPMode::ThreadSafe>& Read : Reads) if (!Read->Look(false)) break;
				Self->bLooking.store(false);
			});
		}
		if (Ticker.IsValid()) return;
		Ticker = FTSTicker::GetCoreTicker().AddTicker(TEXT("CSRoadMapMirror"), 0.0f, [Weak = AsWeak()](float)
		{
			const TSharedPtr<FMirror, ESPMode::ThreadSafe> Self = Weak.Pin();
			if (!Self) return false;
			Self->Pump(false);
			if (Self->Queue.Num() > 0) return true;
			Self->Ticker.Reset();
			return false;
		});
	}
};

// ---------------------------------------------------------------------------------------------------------------------
// The map (game thread).
// ---------------------------------------------------------------------------------------------------------------------

struct FRoadMapGpu::FPending
{
	bool bClear = false;
	// The change log's: everything (Replace, Reset), else Boxes (world cm).
	bool bAll = false;
	TArray<FBox2D> Boxes;
	// A write a slot (2 rows: CSRoadMap.usf's RoadMapWrites), the later in place of the earlier; or a record written as it is (tests).
	TMap<int32, TPair<FUintVector4, FUintVector4>> Writes;
	TMap<int32, TArray<FVector4f>> Raw;
	// A retag a slot (CSRoadMap.usf's RoadMapTags; Retag's alone): a slot written or let go in the same update drops it.
	TMap<int32, FUintVector4> Tags;
	// Of every slot written: its road's key, and the loose boxes (its own and its nodes') its record has to lie within.
	TMap<int32, uint64> Keys;
	TMap<int32, FBox2D> Loose;
	// Slots let go and not given again in this update.
	TSet<int32> FreedRoads;
	TSet<int32> FreedNodes;
	// Nodes whose roads came, went or were written again.
	TSet<uint64> Touched;

	bool IsEmpty() const
	{
		return !bClear && !bAll && Writes.Num() == 0 && Raw.Num() == 0 && Tags.Num() == 0 && FreedRoads.Num() == 0 && FreedNodes.Num() == 0 && Touched.Num() == 0;
	}
};

FRoadMapGpu::FRoadMapGpu(const FVector2D& InOrigin)
	: Origin(InOrigin)
	, Data(MakeShared<FRoadMapGpuData>())
	, MapId(CSRoadMap_NextId())
	, Mirror(MakeShared<FMirror, ESPMode::ThreadSafe>())
{
	Data->Origin = Origin;
	Mirror->Copy.Origin = Origin;
	// Caught up with no update.
	Mirror->Copy.Serial = GetSerial();
}

FRoadMapGpu::~FRoadMapGpu()
{
	if (Mirror->Ticker.IsValid()) FTSTicker::RemoveTicker(Mirror->Ticker);
	Mirror->Ticker.Reset();
}

void FRoadMapGpu::ForEachKey(TFunctionRef<void(uint64)> Visit) const
{
	for (const TPair<uint64, FRoadEntry>& Pair : Roads) Visit(Pair.Key);
}

int32 FRoadMapGpu::SlotOf(uint64 Key) const
{
	const FRoadEntry* Entry = Roads.Find(Key);
	return Entry ? Entry->Slot : INDEX_NONE;
}

int32 FRoadMapGpu::NodeSlotOf(uint64 Key) const
{
	const FNodeEntry* Entry = Nodes.Find(Key);
	return Entry ? Entry->Slot : INDEX_NONE;
}

uint32 FRoadMapGpu::PrefabId(const FString& Prefab)
{
	if (const uint32* Known = PrefabIds.Find(Prefab)) return *Known;
	const uint32 Id = uint32(PrefabNames.Add(Prefab));
	PrefabIds.Add(Prefab, Id);
	return Id;
}

FString FRoadMapGpu::PrefabName(uint32 Id) const
{
	return PrefabNames.IsValidIndex(int32(Id)) ? PrefabNames[int32(Id)] : FString();
}

void FRoadMapGpu::TakeOut(uint64 Key, FPending& Pending)
{
	FRoadEntry Entry;
	if (!Roads.RemoveAndCopyValue(Key, Entry)) return;
	// Where it was, and its nodes as they were (a box not a number or infinite says nothing of where: everything, before FBox2D's += lets it
	// go as it meets a number).
	FBox2D Changed(ForceInit);
	auto Add = [&Changed, &Pending](const FBox2D& Box)
	{
		if (!CSRoadMap_Finite(Box)) Pending.bAll = true;
		Changed += Box;
	};
	Add(Entry.Reach);
	FreeRoadSlots.Add(Entry.Slot);
	Pending.FreedRoads.Add(Entry.Slot);
	Pending.Writes.Remove(Entry.Slot);
	Pending.Raw.Remove(Entry.Slot);
	Pending.Tags.Remove(Entry.Slot);
	Pending.Keys.Remove(Entry.Slot);
	Pending.Loose.Remove(Entry.Slot);
	GridCells -= Entry.Cells;
	for (const uint64 NodeKey : { Entry.StartNode, Entry.EndNode })
	{
		if (FNodeEntry* Node = Nodes.Find(NodeKey))
		{
			Add(CSRoadMap_NodeBox(Node->At, Node->Reach));
			Node->Roads.Remove(Key);
		}
		Pending.Touched.Add(NodeKey);
	}
	if (Changed.bIsValid) Pending.Boxes.Add(Changed);
}

void FRoadMapGpu::PutIn(const FRoadMapRoad& Road, FPending& Pending)
{
	// Where it was and where it is now, with its nodes before and after (as TakeOut: one not a number or infinite, everything).
	FBox2D Changed(ForceInit);
	auto Add = [&Changed, &Pending](const FBox2D& Box)
	{
		if (!CSRoadMap_Finite(Box)) Pending.bAll = true;
		Changed += Box;
	};
	FRoadEntry* Entry = Roads.Find(Road.Key);
	if (Entry && (Entry->StartNode != Road.StartNode || Entry->EndNode != Road.EndNode))
	{
		// Its nodes are others now (a whole build's keys are its roads' indices): it leaves the ones it had.
		for (const uint64 NodeKey : { Entry->StartNode, Entry->EndNode })
		{
			if (FNodeEntry* Node = Nodes.Find(NodeKey))
			{
				Add(CSRoadMap_NodeBox(Node->At, Node->Reach));
				Node->Roads.Remove(Road.Key);
			}
			Pending.Touched.Add(NodeKey);
		}
		Entry->StartNode = Road.StartNode;
		Entry->EndNode = Road.EndNode;
	}
	if (!Entry)
	{
		Entry = &Roads.Add(Road.Key);
		Entry->Slot = FreeRoadSlots.Num() > 0 ? FreeRoadSlots.Pop(EAllowShrinking::No) : RoadHighWater++;
		Pending.FreedRoads.Remove(Entry->Slot);
		Entry->StartNode = Road.StartNode;
		Entry->EndNode = Road.EndNode;
	}
	else Add(Entry->Reach);
	GridCells -= Entry->Cells;
	Entry->Cells = CSRoadMap_Cells(Road.Reach, Origin);
	GridCells += Entry->Cells;
	Entry->Reach = Road.Reach;
	Add(Road.Reach);
	FBox2D Loose = Road.Reach;
	int32 NodeSlotsOf[2] = { INDEX_NONE, INDEX_NONE };
	for (int32 End = 0; End < 2; End++)
	{
		const uint64 NodeKey = End == 0 ? Road.StartNode : Road.EndNode;
		FNodeEntry* Node = Nodes.Find(NodeKey);
		if (!Node)
		{
			Node = &Nodes.Add(NodeKey);
			Node->Slot = FreeNodeSlots.Num() > 0 ? FreeNodeSlots.Pop(EAllowShrinking::No) : NodeHighWater++;
			Pending.FreedNodes.Remove(Node->Slot);
		}
		else Add(CSRoadMap_NodeBox(Node->At, Node->Reach));
		Node->Roads.AddUnique(Road.Key);
		Node->At = End == 0 ? Road.StartAt : Road.EndAt;
		Node->Reach = FMath::Max(Node->Reach, RoadMapNodeMargin + Road.HalfWidth);
		const FBox2D NodeBox = CSRoadMap_NodeBox(Node->At, Node->Reach);
		Add(NodeBox);
		Loose += NodeBox;
		NodeSlotsOf[End] = Node->Slot;
		Pending.Touched.Add(NodeKey);
	}
	Entry->Flags = Road.Flags & (RoadMapFlag::Alley | RoadMapFlag::Plots);
	Entry->Group = Road.Group;
	// CityEditGpu wave 13 C13: its steps beside its flags (CSRoadMap.usf's RoadMapWriteCS writes them into its deck row's w).
	Pending.Writes.Add(Entry->Slot, TPair<FUintVector4, FUintVector4>(
		FUintVector4(uint32(Entry->Slot), uint32(Road.Entity), Entry->Flags | (FMath::Min(Road.Steps, 0xFFFFu) << 16), Road.Prefab),
		FUintVector4(uint32(NodeSlotsOf[0]), uint32(NodeSlotsOf[1]), uint32(Road.Group), uint32(Road.Group >> 32))));
	Pending.Raw.Remove(Entry->Slot);
	Pending.Tags.Remove(Entry->Slot);
	Pending.Keys.Add(Entry->Slot, Road.Key);
	Pending.Loose.Add(Entry->Slot, Loose);
	Pending.Boxes.Add(Changed);
}

void FRoadMapGpu::Update(TConstArrayView<FRoadMapRoad> Put, TConstArrayView<uint64> Remove, const FPooledGeometry* Geometry, const FTransform& NetworkToWorld)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_RoadMapUpdate);
	FPending Pending;
	for (const uint64 Key : Remove) TakeOut(Key, Pending);
	for (const FRoadMapRoad& Road : Put) PutIn(Road, Pending);
	if (Pending.IsEmpty()) return;
	Submit(MoveTemp(Pending), Geometry, NetworkToWorld);
}

void FRoadMapGpu::Replace(TConstArrayView<FRoadMapRoad> Put, const FPooledGeometry* Geometry, const FTransform& NetworkToWorld)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_RoadMapReplace);
	FPending Pending;
	Pending.bAll = true;
	// Every road held that is not put goes first, in key order (so that the slots they free are given out the same way every time).
	TSet<uint64> Kept;
	Kept.Reserve(Put.Num());
	for (const FRoadMapRoad& Road : Put) Kept.Add(Road.Key);
	TArray<uint64> Gone;
	for (const TPair<uint64, FRoadEntry>& Pair : Roads) if (!Kept.Contains(Pair.Key)) Gone.Add(Pair.Key);
	Gone.Sort();
	for (const uint64 Key : Gone) TakeOut(Key, Pending);
	for (const FRoadMapRoad& Road : Put) PutIn(Road, Pending);
	Submit(MoveTemp(Pending), Geometry, NetworkToWorld);
}

void FRoadMapGpu::Reset()
{
	Roads.Reset();
	Nodes.Reset();
	FreeRoadSlots.Reset();
	FreeNodeSlots.Reset();
	RoadHighWater = 0;
	NodeHighWater = 0;
	GridCells = 0;
	FPending Pending;
	Pending.bClear = true;
	Pending.bAll = true;
	Submit(MoveTemp(Pending), nullptr, FTransform::Identity);
}

void FRoadMapGpu::Retag(TConstArrayView<FRoadMapTag> Tags)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_RoadMapRetag);
	FPending Pending;
	for (const FRoadMapTag& Tag : Tags)
	{
		FRoadEntry* Entry = Roads.Find(Tag.Key);
		const uint32 Flags = Tag.Flags & (RoadMapFlag::Alley | RoadMapFlag::Plots);
		if (!Entry || (Entry->Flags == Flags && Entry->Group == Tag.Group)) continue;
		Entry->Flags = Flags;
		Entry->Group = Tag.Group;
		Pending.Tags.Add(Entry->Slot, FUintVector4(uint32(Entry->Slot), Flags, uint32(Tag.Group), uint32(Tag.Group >> 32)));
		Pending.Keys.Add(Entry->Slot, Tag.Key);
	}
	if (Pending.IsEmpty()) return;
	Submit(MoveTemp(Pending), nullptr, FTransform::Identity);
}

void FRoadMapGpu::Submit(FPending&& Pending, const FPooledGeometry* Geometry, const FTransform& NetworkToWorld)
{
	FCSRoadMap_Update Update;
	Update.Data = Data;
	Update.Origin = Origin;
	Update.bClear = Pending.bClear;
	// What the mirror reads back: every slot written or cleared, with the keys and loose boxes of those written.
	const TSharedRef<FCSRoadMap_MirrorRead, ESPMode::ThreadSafe> Read = MakeShared<FCSRoadMap_MirrorRead, ESPMode::ThreadSafe>();
	Read->bClear = Pending.bClear;
	TArray<uint32> ReadRoads;
	TArray<uint32> ReadNodes;
	// The nodes whose roads changed: listed again, or let go with none left. In key order, so that an update is the same however it was made.
	TArray<uint64> Touched = Pending.Touched.Array();
	Touched.Sort();
	for (const uint64 NodeKey : Touched)
	{
		FNodeEntry* Node = Nodes.Find(NodeKey);
		if (!Node) continue;
		if (Node->Roads.Num() == 0)
		{
			FreeNodeSlots.Add(Node->Slot);
			Pending.FreedNodes.Add(Node->Slot);
			GridCells -= Node->Cells;
			Nodes.Remove(NodeKey);
			continue;
		}
		GridCells -= Node->Cells;
		Node->Cells = CSRoadMap_Cells(CSRoadMap_NodeBox(Node->At, Node->Reach), Origin);
		GridCells += Node->Cells;
		Read->NodeKeys.Add(TPair<uint32, uint64>(uint32(Node->Slot), NodeKey));
		Read->NodeBoxes.Add(TPair<uint32, FBox2D>(uint32(Node->Slot), CSRoadMap_NodeBox(Node->At, Node->Reach)));
		ReadNodes.Add(uint32(Node->Slot));
		Node->Roads.Sort();
		uint32 Refs[RoadMapNodeRoads];
		int32 Count = 0;
		for (const uint64 RoadKey : Node->Roads)
		{
			const FRoadEntry* Road = Roads.Find(RoadKey);
			if (!Road) continue;
			if (Road->StartNode == NodeKey && Count < RoadMapNodeRoads) Refs[Count++] = uint32(Road->Slot);
			if (Road->EndNode == NodeKey && Count < RoadMapNodeRoads) Refs[Count++] = uint32(Road->Slot) | RoadMapNodeEnd;
		}
		Update.NodeWrites.Add(FUintVector4(uint32(Node->Slot), uint32(Count), 0u, 0u));
		for (int32 Row = 0; Row < 4; Row++)
		{
			FUintVector4 Four(RoadMapNone, RoadMapNone, RoadMapNone, RoadMapNone);
			for (int32 C = 0; C < 4; C++) if (Row * 4 + C < Count) Four[C] = Refs[Row * 4 + C];
			Update.NodeWrites.Add(Four);
		}
	}
	TArray<int32> FreedRoads = Pending.FreedRoads.Array();
	FreedRoads.Sort();
	for (const int32 Slot : FreedRoads)
	{
		Update.Clears.Add(uint32(Slot));
		Read->RoadKeys.Add(TPair<uint32, uint64>(uint32(Slot), 0u));
		ReadRoads.Add(uint32(Slot));
	}
	TArray<int32> FreedNodes = Pending.FreedNodes.Array();
	FreedNodes.Sort();
	for (const int32 Slot : FreedNodes)
	{
		Update.Clears.Add(uint32(Slot) | RoadMapItemNode);
		Read->NodeKeys.Add(TPair<uint32, uint64>(uint32(Slot), 0u));
		ReadNodes.Add(uint32(Slot));
	}
	// A slot written: its key and the boxes its record has to lie within, for the mirror.
	auto Wrote = [&](int32 Slot)
	{
		Read->RoadKeys.Add(TPair<uint32, uint64>(uint32(Slot), Pending.Keys.FindRef(Slot)));
		if (const FBox2D* Loose = Pending.Loose.Find(Slot)) Read->RoadBoxes.Add(TPair<uint32, FBox2D>(uint32(Slot), *Loose));
		ReadRoads.Add(uint32(Slot));
	};
	TArray<int32> Written;
	Pending.Writes.GetKeys(Written);
	Written.Sort();
	for (const int32 Slot : Written)
	{
		const TPair<FUintVector4, FUintVector4>& Rows = Pending.Writes.FindChecked(Slot);
		Update.Writes.Add(Rows.Key);
		Update.Writes.Add(Rows.Value);
		Wrote(Slot);
	}
	TArray<int32> RawWritten;
	Pending.Raw.GetKeys(RawWritten);
	RawWritten.Sort();
	for (const int32 Slot : RawWritten)
	{
		Update.RawSlots.Add(uint32(Slot));
		Update.RawRows.Append(Pending.Raw.FindChecked(Slot));
		Wrote(Slot);
	}
	// Slots retagged (Retag): their keys for the mirror, no loose box (nothing of where moved).
	TArray<int32> Tagged;
	Pending.Tags.GetKeys(Tagged);
	Tagged.Sort();
	for (const int32 Slot : Tagged)
	{
		Update.Tags.Add(Pending.Tags.FindChecked(Slot));
		Wrote(Slot);
	}
	if (Geometry && Update.Writes.Num() > 0)
	{
		Update.Geometry = *Geometry;
		Update.bGeometry = true;
		// The build's space (CS2's: metres, y up) to the network's (CSRoadNetworkActor_ToUnreal: x, -z, y, times 100), to the world's, to
		// the map's (relative to Origin; z the world's).
		const FVector T = NetworkToWorld.TransformPosition(FVector::ZeroVector) - FVector(Origin, 0.0);
		const FVector X = NetworkToWorld.TransformVector(FVector(100.0, 0.0, 0.0));
		const FVector Y = NetworkToWorld.TransformVector(FVector(0.0, 0.0, 100.0));
		const FVector Z = NetworkToWorld.TransformVector(FVector(0.0, -100.0, 0.0));
		Update.ToMap[0] = FVector4f(float(X.X), float(Y.X), float(Z.X), float(T.X));
		Update.ToMap[1] = FVector4f(float(X.Y), float(Y.Y), float(Z.Y), float(T.Y));
		Update.ToMap[2] = FVector4f(float(X.Z), float(Y.Z), float(Z.Z), float(T.Z));
		Update.WidthScale = float(X.Size());
	}
	else if (Update.Writes.Num() > 0)
	{
		// No geometry to write them from: they stay as they were (none should be asked for).
		UE_LOG(LogCSRoadNet, Warning, TEXT("CSRoadMap: %d roads to write without the build's geometry"), Update.Writes.Num() / 2);
		Update.Writes.Reset();
	}
	Update.RoadSlots = uint32(RoadHighWater);
	Update.NodeSlots = uint32(NodeHighWater);
	Update.GridCapacity = uint32(FMath::Clamp<int64>(GridCells, 1, MAX_int32 / 4));
	Read->RoadSlots = Update.RoadSlots;
	Read->NodeSlots = Update.NodeSlots;
	Read->RoadRuns = CSRoadMap_Runs(ReadRoads);
	Read->NodeRuns = CSRoadMap_Runs(ReadNodes);
	for (const FUintVector2& Run : Read->RoadRuns) Read->Rows += Run.Y * RoadMapRoadStride;
	for (const FUintVector2& Run : Read->NodeRuns) Read->Rows += Run.Y * RoadMapNodeStride;
	Updates++;
	Update.Serial = GetSerial();
	Read->Serial = Update.Serial;
	// Nothing to read back (a Reset): it lands as soon as those before it have.
	if (Read->Rows == 0) Read->State.store(1, std::memory_order_release);
	Update.Read = Read;
	Mirror->Queue.Add(Read);
	Log(Pending.bAll || Pending.bClear, MoveTemp(Pending.Boxes));
	ENQUEUE_RENDER_COMMAND(CSRoadMapUpdate)([Update = MoveTemp(Update)](FRHICommandListImmediate& RHICmdList) mutable { Update.Run(RHICmdList); });
	PumpMirror(false);
}

void FRoadMapGpu::Log(bool bAll, TArray<FBox2D>&& Boxes)
{
	FChange& Change = History.AddDefaulted_GetRef();
	Change.Count = Updates;
	Boxes.RemoveAll([](const FBox2D& Box) { return !Box.bIsValid; });
	// A box not a number or infinite (a record written so) says nothing of where: everything.
	const bool bNotFinite = Boxes.ContainsByPredicate([](const FBox2D& Box) { return !(FMath::IsFinite(Box.Min.X) && FMath::IsFinite(Box.Min.Y) && FMath::IsFinite(Box.Max.X) && FMath::IsFinite(Box.Max.Y)); });
	Change.bAll = bAll || bNotFinite || Boxes.Num() > RoadMapUpdateBoxes;
	if (!Change.bAll)
	{
		// Boxes that meet, merged until none do (a drag's: a few; a great many are left as they are).
		for (bool bMerged = Boxes.Num() <= 1024; bMerged;)
		{
			bMerged = false;
			for (int32 I = 0; I < Boxes.Num(); I++)
			{
				for (int32 J = Boxes.Num() - 1; J > I; J--)
				{
					if (!Boxes[I].Intersect(Boxes[J])) continue;
					Boxes[I] += Boxes[J];
					Boxes.RemoveAtSwap(J, EAllowShrinking::No);
					bMerged = true;
				}
			}
		}
		Change.Boxes = MoveTemp(Boxes);
		HistoryBoxes += Change.Boxes.Num();
	}
	// The oldest go first; the newest stays whatever its size.
	while (History.Num() > 1 && (History.Num() > HistoryLimitUpdates || HistoryBoxes > HistoryLimitBoxes))
	{
		DroppedThrough = History[0].Count;
		HistoryBoxes -= History[0].Boxes.Num();
		History.RemoveAt(0);
	}
}

FRoadMapChanges FRoadMapGpu::ChangesSince(FRoadMapSerial Seen) const
{
	FRoadMapChanges Out;
	Out.Serial = GetSerial();
	if (Seen == Out.Serial) return Out;
	const uint32 SeenCount = uint32(Seen & 0xFFFFFFFFull);
	// Never seen, another map's, ahead of this one's, or older than what the log keeps: everything.
	if (Seen == 0 || uint32(Seen >> 32) != MapId || SeenCount > Updates || SeenCount < DroppedThrough)
	{
		Out.bAll = true;
		return Out;
	}
	for (const FChange& Change : History)
	{
		if (Change.Count <= SeenCount) continue;
		if (Change.bAll)
		{
			Out.bAll = true;
			Out.Boxes.Reset();
			return Out;
		}
		Out.Boxes.Append(Change.Boxes);
	}
	return Out;
}

void FRoadMapGpu::SetHistoryLimitsForTest(int32 InUpdates, int32 InBoxes)
{
	HistoryLimitUpdates = FMath::Max(InUpdates, 1);
	HistoryLimitBoxes = FMath::Max(InBoxes, 1);
	while (History.Num() > 1 && (History.Num() > HistoryLimitUpdates || HistoryBoxes > HistoryLimitBoxes))
	{
		DroppedThrough = History[0].Count;
		HistoryBoxes -= History[0].Boxes.Num();
		History.RemoveAt(0);
	}
}

// ---------------------------------------------------------------------------------------------------------------------
// The mirror (game thread).
// ---------------------------------------------------------------------------------------------------------------------

void FRoadMapGpu::ReadWhole() const
{
	const TSharedRef<FCSRoadMap_MirrorRead, ESPMode::ThreadSafe> Read = MakeShared<FCSRoadMap_MirrorRead, ESPMode::ThreadSafe>();
	Read->bWhole = true;
	Read->Serial = GetSerial();
	Read->RoadSlots = uint32(RoadHighWater);
	Read->NodeSlots = uint32(NodeHighWater);
	if (RoadHighWater > 0) Read->RoadRuns.Add(FUintVector2(0u, uint32(RoadHighWater)));
	if (NodeHighWater > 0) Read->NodeRuns.Add(FUintVector2(0u, uint32(NodeHighWater)));
	for (const TPair<uint64, FRoadEntry>& Pair : Roads) Read->RoadKeys.Add(TPair<uint32, uint64>(uint32(Pair.Value.Slot), Pair.Key));
	for (const TPair<uint64, FNodeEntry>& Pair : Nodes) Read->NodeKeys.Add(TPair<uint32, uint64>(uint32(Pair.Value.Slot), Pair.Key));
	Read->Rows = uint32(RoadHighWater) * RoadMapRoadStride + uint32(NodeHighWater) * RoadMapNodeStride;
	if (Read->Rows == 0) Read->State.store(1, std::memory_order_release);
	Mirror->Queue.Add(Read);
	Mirror->bWholeAsked = true;
	if (Read->Rows == 0) return;
	// After every update so far on the render thread: the buffers as they leave them.
	ENQUEUE_RENDER_COMMAND(CSRoadMapMirrorWhole)([Data = Data, Read](FRHICommandListImmediate& RHICmdList)
	{
		if (!Data->Roads.IsValid() || !Data->Nodes.IsValid()) return;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadMap.MirrorWhole"));
		const FRDGBufferRef Roads = GraphBuilder.RegisterExternalBuffer(Data->Roads);
		const FRDGBufferRef Nodes = GraphBuilder.RegisterExternalBuffer(Data->Nodes);
		Read->Enqueue(GraphBuilder, Roads, Nodes);
		GraphBuilder.SetBufferAccessFinal(Roads, ERHIAccess::SRVMask);
		GraphBuilder.SetBufferAccessFinal(Nodes, ERHIAccess::SRVMask);
		GraphBuilder.Execute();
	});
}

void FRoadMapGpu::PumpMirror(bool bWait) const
{
	if (Mirror->bBroken && !Mirror->bWholeAsked) ReadWhole();
	Mirror->Pump(bWait);
	// A readback found lost as it waited: the whole map read again, and waited for too.
	if (bWait && Mirror->bBroken && !Mirror->bWholeAsked)
	{
		ReadWhole();
		Mirror->Pump(true);
	}
}

const FRoadMapMirror& FRoadMapGpu::GetMirror() const
{
	PumpMirror(false);
	return Mirror->Copy;
}

bool FRoadMapGpu::IsMirrorAt(FRoadMapSerial Serial) const
{
	if (Serial == 0) return true;
	PumpMirror(false);
	return !Mirror->bBroken && uint32(Serial >> 32) == MapId && Mirror->Copy.Serial >= Serial;
}

bool FRoadMapGpu::CatchUpMirror() const
{
	PumpMirror(true);
	return !Mirror->bBroken && Mirror->Copy.Serial == GetSerial();
}

int32 FRoadMapGpu::LooseMissesForTest() const
{
	return Mirror->LooseMisses;
}

// ---------------------------------------------------------------------------------------------------------------------
// Synthetic roads (tests).
// ---------------------------------------------------------------------------------------------------------------------

TArray<FVector4f> RoadMapSyntheticRecordForTest(const FRoadMapSyntheticRoad& Road, const FVector2D& Origin, uint32 StartNode, uint32 EndNode, uint32 Prefab)
{
	TArray<FVector4f> Rows;
	Rows.SetNumZeroed(int32(RoadMapRoadStride));
	const FVector A(Road.Start.X - Origin.X, Road.Start.Y - Origin.Y, Road.Start.Z);
	const FVector D(Road.End.X - Origin.X, Road.End.Y - Origin.Y, Road.End.Z);
	const FVector M = (A + D) * 0.5;
	FVector2D Way = FVector2D(D - A).GetSafeNormal();
	if (Way.IsNearlyZero()) Way = FVector2D(1.0, 0.0);
	// The world's x forward, y right: left of +x is -y.
	const FVector Left(Way.Y * Road.HalfWidth, -Way.X * Road.HalfWidth, 0.0);
	FVector3f Lo(1.0e30f);
	FVector3f Hi(-1.0e30f);
	auto Put = [&](int32 K, const FVector& From, const FVector& To)
	{
		const FVector3f P[4] = { FVector3f(From), FVector3f(From + (To - From) / 3.0), FVector3f(From + (To - From) * (2.0 / 3.0)), FVector3f(To) };
		const int32 Row = 3 + K * 3;
		Rows[Row] = FVector4f(P[0].X, P[0].Y, P[0].Z, P[1].X);
		Rows[Row + 1] = FVector4f(P[1].Y, P[1].Z, P[2].X, P[2].Y);
		Rows[Row + 2] = FVector4f(P[2].Z, P[3].X, P[3].Y, P[3].Z);
		for (const FVector3f& Q : P)
		{
			Lo = FVector3f::Min(Lo, Q);
			Hi = FVector3f::Max(Hi, Q);
		}
	};
	Put(0, A, D);
	Put(1, A + Left, M + Left);
	Put(2, A - Left, M - Left);
	Put(3, M + Left, D + Left);
	Put(4, M - Left, D - Left);
	const uint32 Flags = RoadMapFlag::Valid | (0x3u << RoadMapStripShift) | (0xFu << RoadMapBorderShift)
		| (Road.Flags & (RoadMapFlag::Elevated | RoadMapFlag::Tunnel | RoadMapFlag::Alley | RoadMapFlag::Plots));
	Rows[0] = FVector4f(CSRoadMap_AsFloat(Flags), CSRoadMap_AsFloat(StartNode), CSRoadMap_AsFloat(EndNode), CSRoadMap_AsFloat(Prefab));
	Rows[1] = FVector4f(Lo.X, Lo.Y, Hi.X, Hi.Y);
	Rows[2] = FVector4f(Lo.Z, Hi.Z, float(Road.HalfWidth), float((D - A).Size()));
	Rows[RoadMapDeckRow] = FVector4f(Road.DeckBottom, CSRoadMap_AsFloat(uint32(Road.Group)), CSRoadMap_AsFloat(uint32(Road.Group >> 32)), 0.0f);
	return Rows;
}

void FRoadMapGpu::WriteSyntheticForTest(TConstArrayView<FRoadMapSyntheticRoad> Put, TConstArrayView<uint64> Remove)
{
	FPending Pending;
	for (const uint64 Key : Remove) TakeOut(Key, Pending);
	for (const FRoadMapSyntheticRoad& Road : Put)
	{
		FRoadMapRoad Entry;
		Entry.Key = Road.Key;
		Entry.StartNode = Road.StartNode;
		Entry.EndNode = Road.EndNode;
		Entry.StartAt = FVector2D(Road.Start);
		Entry.EndAt = FVector2D(Road.End);
		Entry.Flags = Road.Flags;
		Entry.Prefab = PrefabId(Road.Prefab);
		Entry.Group = Road.Group;
		Entry.HalfWidth = Road.HalfWidth;
		FBox2D Box(ForceInit);
		Box += FVector2D(Road.Start);
		Box += FVector2D(Road.End);
		Entry.Reach = Box.ExpandBy(Road.HalfWidth + RoadMapRoadMargin);
		PutIn(Entry, Pending);
	}
	// The records, once every road is in (its nodes' slots known): written as they are, not from a build's geometry.
	for (const FRoadMapSyntheticRoad& Road : Put)
	{
		const FRoadEntry* Entry = Roads.Find(Road.Key);
		if (!Entry) continue;
		Pending.Writes.Remove(Entry->Slot);
		Pending.Raw.Add(Entry->Slot, RoadMapSyntheticRecordForTest(Road, Origin, uint32(NodeSlotOf(Road.StartNode)), uint32(NodeSlotOf(Road.EndNode)), PrefabId(Road.Prefab)));
	}
	if (Pending.IsEmpty()) return;
	Submit(MoveTemp(Pending), nullptr, FTransform::Identity);
}

// ---------------------------------------------------------------------------------------------------------------------
// Tests.
// ---------------------------------------------------------------------------------------------------------------------

TArray<FRoadMapAnswer> FRoadMapGpu::QueryForTest(TConstArrayView<FRoadMapQuery> Queries) const
{
	TArray<FRoadMapAnswer> Answers;
	Answers.SetNum(Queries.Num());
	if (Queries.Num() == 0) return Answers;
	TArray<FVector4f> Points;
	for (const FRoadMapQuery& Query : Queries) Points.Add(FVector4f(float(Query.Point.X - Origin.X), float(Query.Point.Y - Origin.Y), float(Query.Reach), CSRoadMap_AsFloat(Query.Exclude)));
	TArray<FVector4f> Out;
	ENQUEUE_RENDER_COMMAND(CSRoadMapQueryForTest)([Data = Data, Points, &Out](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadMap.QueryForTest"));
		const uint32 Count = uint32(Points.Num());
		const FRDGBufferRef Results = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), Count * 5u), TEXT("CSRoadMap.QueryOut"));
		FCSRoadMapQueryCS::FParameters* Params = GraphBuilder.AllocParameters<FCSRoadMapQueryCS::FParameters>();
		SetRoadMapParameters(GraphBuilder, &Data.Get(), Data->Origin, Params->RoadMap);
		Params->RoadMapQueryPoints = CSRoadMap_Upload(GraphBuilder, Points, TEXT("CSRoadMap.QueryPoints"));
		Params->RoadMapNumQueries = Count;
		Params->RoadMapQueryOut = GraphBuilder.CreateUAV(Results);
		TShaderMapRef<FCSRoadMapQueryCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadMap.QueryForTest (%u)", Count), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(Count), 64));
		FRHIGPUBufferReadback Back(TEXT("CSRoadMap.QueryReadback"));
		AddEnqueueCopyPass(GraphBuilder, &Back, Results, Count * 5u * sizeof(FVector4f));
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !Back.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		const uint32 Bytes = Count * 5u * sizeof(FVector4f);
		if (const void* Mapped = Back.Lock(Bytes))
		{
			Out.SetNumUninitialized(int32(Count * 5u));
			FMemory::Memcpy(Out.GetData(), Mapped, Bytes);
			Back.Unlock();
		}
	});
	FlushRenderingCommands();
	if (Out.Num() != Queries.Num() * 5) return Answers;
	for (int32 I = 0; I < Queries.Num(); I++)
	{
		const FVector4f& A = Out[I * 5];
		const FVector4f& B = Out[I * 5 + 1];
		const FVector4f& C = Out[I * 5 + 2];
		const FVector4f& D = Out[I * 5 + 3];
		const FVector4f& E = Out[I * 5 + 4];
		FRoadMapAnswer& Answer = Answers[I];
		Answer.Dist = A.X;
		Answer.Foot = FVector(double(A.Y) + Origin.X, double(A.Z) + Origin.Y, double(A.W));
		Answer.Road = CSRoadMap_AsUint(B.X);
		Answer.Part = CSRoadMap_AsUint(B.Y);
		Answer.OnRoad = CSRoadMap_AsUint(B.Z);
		Answer.OnPart = CSRoadMap_AsUint(B.W);
		Answer.SurfaceZ = C.X;
		Answer.Junction = CSRoadMap_AsUint(C.Y);
		Answer.JunctionRoads = int32(CSRoadMap_AsUint(C.Z));
		Answer.JunctionDist = D.X;
		Answer.CornerRight = CSRoadMap_AsUint(D.Y);
		Answer.CornerLeft = CSRoadMap_AsUint(D.Z);
		Answer.IsRoad = CSRoadMap_AsUint(E.X);
		Answer.IsRoadZ = E.Y;
		Answer.RawDist = A.X;
		Answer.RawFoot = FVector3f(A.Y, A.Z, A.W);
		Answer.RawSurfaceZ = C.X;
		Answer.RawIsRoadZ = E.Y;
	}
	return Answers;
}

TArray<FVector4f> FRoadMapGpu::ChordsForTest(TConstArrayView<FUintVector2> Curves) const
{
	TArray<FVector4f> Out;
	if (Curves.Num() == 0) return Out;
	const TArray<FUintVector2> List(Curves.GetData(), Curves.Num());
	const uint32 Rows = uint32(List.Num()) * (RoadMapMaxSteps + 1u);
	const uint32 Bytes = Rows * uint32(sizeof(FVector4f));
	ENQUEUE_RENDER_COMMAND(CSRoadMapChordsForTest)([Data = Data, List, Rows, Bytes, &Out](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadMap.ChordsForTest"));
		const FRDGBufferRef Results = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), Rows), TEXT("CSRoadMap.ChordsOut"));
		FCSRoadMapChordsCS::FParameters* Params = GraphBuilder.AllocParameters<FCSRoadMapChordsCS::FParameters>();
		SetRoadMapParameters(GraphBuilder, &Data.Get(), Data->Origin, Params->RoadMap);
		Params->RoadMapChordCurves = CSRoadMap_Upload(GraphBuilder, List, TEXT("CSRoadMap.ChordCurves"));
		Params->RoadMapNumChordCurves = uint32(List.Num());
		Params->RoadMapChordOut = GraphBuilder.CreateUAV(Results);
		TShaderMapRef<FCSRoadMapChordsCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadMap.ChordsForTest (%d)", List.Num()), Shader, Params, FComputeShaderUtils::GetGroupCount(List.Num(), 64));
		FRHIGPUBufferReadback Back(TEXT("CSRoadMap.ChordsReadback"));
		AddEnqueueCopyPass(GraphBuilder, &Back, Results, Bytes);
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !Back.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const void* Mapped = Back.Lock(Bytes))
		{
			Out.SetNumUninitialized(int32(Rows));
			FMemory::Memcpy(Out.GetData(), Mapped, Bytes);
			Back.Unlock();
		}
	});
	FlushRenderingCommands();
	return Out;
}

TArray<FVector4f> FRoadMapGpu::ReadRoadsForTest() const
{
	TArray<FVector4f> Out;
	ENQUEUE_RENDER_COMMAND(CSRoadMapRoadsForTest)([Data = Data, &Out](FRHICommandListImmediate& RHICmdList)
	{
		if (!Data->Roads.IsValid() || Data->RoadSlots == 0) return;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadMap.RoadsForTest"));
		const FRDGBufferRef Roads = GraphBuilder.RegisterExternalBuffer(Data->Roads);
		const uint32 Bytes = Data->RoadSlots * RoadMapRoadStride * sizeof(FVector4f);
		FRHIGPUBufferReadback Back(TEXT("CSRoadMap.RoadsReadback"));
		AddEnqueueCopyPass(GraphBuilder, &Back, Roads, Bytes);
		GraphBuilder.SetBufferAccessFinal(Roads, ERHIAccess::SRVMask);
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !Back.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const void* Mapped = Back.Lock(Bytes))
		{
			Out.SetNumUninitialized(int32(Bytes / sizeof(FVector4f)));
			FMemory::Memcpy(Out.GetData(), Mapped, Bytes);
			Back.Unlock();
		}
	});
	FlushRenderingCommands();
	return Out;
}

TArray<FVector4f> FRoadMapGpu::ReadNodesForTest() const
{
	TArray<FVector4f> Out;
	ENQUEUE_RENDER_COMMAND(CSRoadMapNodesForTest)([Data = Data, &Out](FRHICommandListImmediate& RHICmdList)
	{
		if (!Data->Nodes.IsValid() || Data->NodeSlots == 0) return;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadMap.NodesForTest"));
		const FRDGBufferRef Nodes = GraphBuilder.RegisterExternalBuffer(Data->Nodes);
		const uint32 Bytes = Data->NodeSlots * RoadMapNodeStride * sizeof(FVector4f);
		FRHIGPUBufferReadback Back(TEXT("CSRoadMap.NodesReadback"));
		AddEnqueueCopyPass(GraphBuilder, &Back, Nodes, Bytes);
		GraphBuilder.SetBufferAccessFinal(Nodes, ERHIAccess::SRVMask);
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !Back.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const void* Mapped = Back.Lock(Bytes))
		{
			Out.SetNumUninitialized(int32(Bytes / sizeof(FVector4f)));
			FMemory::Memcpy(Out.GetData(), Mapped, Bytes);
			Back.Unlock();
		}
	});
	FlushRenderingCommands();
	return Out;
}

FUintVector2 FRoadMapGpu::DropsForTest() const
{
	FUintVector2 Drops(0u, 0u);
	ENQUEUE_RENDER_COMMAND(CSRoadMapDropsForTest)([Data = Data, &Drops](FRHICommandListImmediate& RHICmdList)
	{
		if (!Data->Stats.IsValid()) return;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadMap.DropsForTest"));
		const FRDGBufferRef Stats = GraphBuilder.RegisterExternalBuffer(Data->Stats);
		FRHIGPUBufferReadback Back(TEXT("CSRoadMap.StatsReadback"));
		AddEnqueueCopyPass(GraphBuilder, &Back, Stats, 2u * sizeof(uint32));
		GraphBuilder.SetBufferAccessFinal(Stats, ERHIAccess::SRVMask);
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !Back.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const uint32* Mapped = static_cast<const uint32*>(Back.Lock(2u * sizeof(uint32))))
		{
			Drops = FUintVector2(Mapped[0], Mapped[1]);
			Back.Unlock();
		}
	});
	FlushRenderingCommands();
	return Drops;
}
}
