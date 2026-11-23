#include "CSRoadMapGpu.h"

#include "ComputeShaderGenerateHelper.h"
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

#undef CSROADMAP_SHADER

namespace CSRoad
{
namespace
{
// A whole build's roads go in one tile of their own.
const FIntPoint CSRoadMap_WholeTile(MIN_int32, MIN_int32);
// How far a node's junction may reach past the widest of its roads, as the CPU counts the grid's room (cm).
constexpr double CSRoadMap_NodeMargin = 6000.0;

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
	const int64 X = FMath::FloorToInt64(Max.X / RoadMapCellCm) - FMath::FloorToInt64(Min.X / RoadMapCellCm) + 2;
	const int64 Y = FMath::FloorToInt64(Max.Y / RoadMapCellCm) - FMath::FloorToInt64(Min.Y / RoadMapCellCm) + 2;
	return FMath::Clamp<int64>(X * Y, 1, 1 << 20);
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
	uint32 RoadSlots = 0;
	uint32 NodeSlots = 0;
	uint32 GridCapacity = 1;
	FVector4f ToMap[3] = { FVector4f::Zero(), FVector4f::Zero(), FVector4f::Zero() };
	float WidthScale = 100.0f;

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

		// What went, marked empty.
		if (Clears.Num() > 0)
		{
			FCSRoadMapClearCS::FParameters* Params = GraphBuilder.AllocParameters<FCSRoadMapClearCS::FParameters>();
			Params->RoadMapClears = CSRoadMap_Upload(GraphBuilder, Clears, TEXT("CSRoadMap.Clears"));
			Params->RoadMapNumClears = uint32(Clears.Num());
			Params->RoadMapRoadsRW = GraphBuilder.CreateUAV(Roads);
			Params->RoadMapNodesRW = GraphBuilder.CreateUAV(Nodes);
			TShaderMapRef<FCSRoadMapClearCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadMap.Clear (%d)", Clears.Num()), Shader, Params, FComputeShaderUtils::GetGroupCount(Clears.Num(), 64));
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
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadMap.Write (%u)", Count), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(Count), 64));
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
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadMap.Nodes (%u)", Count), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(Count), 64));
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
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadMap.GridCount"), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(Items), 64));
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
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadMap.GridFill"), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(Items), 64));
		}
		else AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(GridItems), 0u);
		GraphBuilder.QueueBufferExtraction(Offsets, &D.GridOffsets);
		GraphBuilder.QueueBufferExtraction(GridItems, &D.GridItems);
		GraphBuilder.QueueBufferExtraction(Stats, &D.Stats);
		GraphBuilder.Execute();
		D.RoadSlots = RoadSlots;
		D.NodeSlots = NodeSlots;
		D.GridCapacity = Capacity;
		D.Updates++;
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
// The map (game thread).
// ---------------------------------------------------------------------------------------------------------------------

struct FRoadMapGpu::FPending
{
	bool bClear = false;
	// A write a slot (2 rows: CSRoadMap.usf's RoadMapWrites), the later in place of the earlier.
	TMap<int32, TPair<FUintVector4, FUintVector4>> Writes;
	// Slots let go and not given again in this update.
	TSet<int32> FreedRoads;
	TSet<int32> FreedNodes;
	// Nodes whose roads came, went or were written again.
	TSet<uint64> Touched;
};

FRoadMapGpu::FRoadMapGpu(const FVector2D& InOrigin)
	: Origin(InOrigin)
	, Data(MakeShared<FRoadMapGpuData>())
{
	Data->Origin = Origin;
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
	FreeRoadSlots.Add(Entry.Slot);
	Pending.FreedRoads.Add(Entry.Slot);
	Pending.Writes.Remove(Entry.Slot);
	GridCells -= Entry.Cells;
	for (const uint64 NodeKey : { Entry.StartNode, Entry.EndNode })
	{
		if (FNodeEntry* Node = Nodes.Find(NodeKey)) Node->Roads.Remove(Key);
		Pending.Touched.Add(NodeKey);
	}
}

void FRoadMapGpu::PutIn(const FRoadMapRoad& Road, const FIntPoint& Tile, FPending& Pending)
{
	FRoadEntry* Entry = Roads.Find(Road.Key);
	if (!Entry)
	{
		Entry = &Roads.Add(Road.Key);
		Entry->Slot = FreeRoadSlots.Num() > 0 ? FreeRoadSlots.Pop(EAllowShrinking::No) : RoadHighWater++;
		Pending.FreedRoads.Remove(Entry->Slot);
		Entry->StartNode = Road.StartNode;
		Entry->EndNode = Road.EndNode;
	}
	else if (Entry->Tile != Tile)
	{
		// Drawn by another tile now: the one that drew it no longer lists it.
		if (TArray<uint64>* Was = TileRoads.Find(Entry->Tile))
		{
			Was->Remove(Road.Key);
			if (Was->Num() == 0) TileRoads.Remove(Entry->Tile);
		}
	}
	Entry->Tile = Tile;
	GridCells -= Entry->Cells;
	Entry->Cells = CSRoadMap_Cells(Road.Reach, Origin);
	GridCells += Entry->Cells;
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
		Node->Roads.AddUnique(Road.Key);
		Node->At = End == 0 ? Road.StartAt : Road.EndAt;
		Node->Reach = FMath::Max(Node->Reach, CSRoadMap_NodeMargin + Road.HalfWidth);
		NodeSlotsOf[End] = Node->Slot;
		Pending.Touched.Add(NodeKey);
	}
	Pending.Writes.Add(Entry->Slot, TPair<FUintVector4, FUintVector4>(
		FUintVector4(uint32(Entry->Slot), uint32(Road.Entity), Road.Flags & (RoadMapFlag::Alley | RoadMapFlag::Plots), Road.Prefab),
		FUintVector4(uint32(NodeSlotsOf[0]), uint32(NodeSlotsOf[1]), 0u, 0u)));
}

void FRoadMapGpu::WriteTiles(TConstArrayView<TPair<FIntPoint, TArray<FRoadMapRoad>>> Tiles, const FPooledGeometry& Geometry, const FTransform& NetworkToWorld, double InTileCm)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_RoadMapWriteTiles);
	FPending Pending;
	// Another tile size (or a whole build before): what the tiles were has no meaning now.
	if (TileCm != InTileCm || TileRoads.Contains(CSRoadMap_WholeTile))
	{
		if (Roads.Num() > 0 || Nodes.Num() > 0) Reset();
		TileCm = InTileCm;
	}
	for (const TPair<FIntPoint, TArray<FRoadMapRoad>>& Tile : Tiles)
	{
		TSet<uint64> Now;
		for (const FRoadMapRoad& Road : Tile.Value) Now.Add(Road.Key);
		if (const TArray<uint64>* Listed = TileRoads.Find(Tile.Key))
		{
			const TArray<uint64> Was = *Listed;
			for (const uint64 Key : Was)
			{
				const FRoadEntry* Entry = Roads.Find(Key);
				if (!Now.Contains(Key) && Entry && Entry->Tile == Tile.Key) TakeOut(Key, Pending);
			}
		}
		for (const FRoadMapRoad& Road : Tile.Value) PutIn(Road, Tile.Key, Pending);
		if (Tile.Value.Num() == 0) TileRoads.Remove(Tile.Key);
		else
		{
			TArray<uint64>& Keys = TileRoads.FindOrAdd(Tile.Key);
			Keys = Now.Array();
			Keys.Sort();
		}
	}
	Submit(MoveTemp(Pending), &Geometry, NetworkToWorld);
}

void FRoadMapGpu::WriteAll(TArray<FRoadMapRoad>&& InRoads, const FPooledGeometry& Geometry, const FTransform& NetworkToWorld)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_RoadMapWriteAll);
	if (Roads.Num() > 0 || Nodes.Num() > 0 || TileRoads.Num() > 0) Reset();
	TileCm = 0.0;
	FPending Pending;
	for (const FRoadMapRoad& Road : InRoads) PutIn(Road, CSRoadMap_WholeTile, Pending);
	TArray<uint64>& Keys = TileRoads.Add(CSRoadMap_WholeTile);
	for (const FRoadMapRoad& Road : InRoads) Keys.Add(Road.Key);
	Submit(MoveTemp(Pending), &Geometry, NetworkToWorld);
}

void FRoadMapGpu::RemoveTiles(TConstArrayView<FIntPoint> Tiles)
{
	FPending Pending;
	bool bAny = false;
	for (const FIntPoint& Tile : Tiles)
	{
		TArray<uint64> Was;
		if (!TileRoads.RemoveAndCopyValue(Tile, Was)) continue;
		for (const uint64 Key : Was) TakeOut(Key, Pending);
		bAny = true;
	}
	if (bAny) Submit(MoveTemp(Pending), nullptr, FTransform::Identity);
}

void FRoadMapGpu::DropTiles()
{
	TArray<FIntPoint> Tiles;
	TileRoads.GetKeys(Tiles);
	Tiles.Remove(CSRoadMap_WholeTile);
	if (Tiles.Num() > 0) RemoveTiles(Tiles);
}

void FRoadMapGpu::Reset()
{
	Roads.Reset();
	Nodes.Reset();
	TileRoads.Reset();
	FreeRoadSlots.Reset();
	FreeNodeSlots.Reset();
	RoadHighWater = 0;
	NodeHighWater = 0;
	GridCells = 0;
	TileCm = 0.0;
	FPending Pending;
	Pending.bClear = true;
	Submit(MoveTemp(Pending), nullptr, FTransform::Identity);
}

void FRoadMapGpu::Submit(FPending&& Pending, const FPooledGeometry* Geometry, const FTransform& NetworkToWorld)
{
	FCSRoadMap_Update Update;
	Update.Data = Data;
	Update.Origin = Origin;
	Update.bClear = Pending.bClear;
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
		Node->Cells = CSRoadMap_Cells(FBox2D(Node->At - FVector2D(Node->Reach), Node->At + FVector2D(Node->Reach)), Origin);
		GridCells += Node->Cells;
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
	for (const int32 Slot : FreedRoads) Update.Clears.Add(uint32(Slot));
	TArray<int32> FreedNodes = Pending.FreedNodes.Array();
	FreedNodes.Sort();
	for (const int32 Slot : FreedNodes) Update.Clears.Add(uint32(Slot) | RoadMapItemNode);
	TArray<int32> Written;
	Pending.Writes.GetKeys(Written);
	Written.Sort();
	for (const int32 Slot : Written)
	{
		const TPair<FUintVector4, FUintVector4>& Rows = Pending.Writes.FindChecked(Slot);
		Update.Writes.Add(Rows.Key);
		Update.Writes.Add(Rows.Value);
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
	Updates++;
	ENQUEUE_RENDER_COMMAND(CSRoadMapUpdate)([Update = MoveTemp(Update)](FRHICommandListImmediate& RHICmdList) mutable { Update.Run(RHICmdList); });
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
		const FRDGBufferRef Results = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), Count * 4u), TEXT("CSRoadMap.QueryOut"));
		FCSRoadMapQueryCS::FParameters* Params = GraphBuilder.AllocParameters<FCSRoadMapQueryCS::FParameters>();
		SetRoadMapParameters(GraphBuilder, &Data.Get(), Data->Origin, Params->RoadMap);
		Params->RoadMapQueryPoints = CSRoadMap_Upload(GraphBuilder, Points, TEXT("CSRoadMap.QueryPoints"));
		Params->RoadMapNumQueries = Count;
		Params->RoadMapQueryOut = GraphBuilder.CreateUAV(Results);
		TShaderMapRef<FCSRoadMapQueryCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadMap.QueryForTest (%u)", Count), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(Count), 64));
		FRHIGPUBufferReadback Back(TEXT("CSRoadMap.QueryReadback"));
		AddEnqueueCopyPass(GraphBuilder, &Back, Results, Count * 4u * sizeof(FVector4f));
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !Back.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		const uint32 Bytes = Count * 4u * sizeof(FVector4f);
		if (const void* Mapped = Back.Lock(Bytes))
		{
			Out.SetNumUninitialized(int32(Count * 4u));
			FMemory::Memcpy(Out.GetData(), Mapped, Bytes);
			Back.Unlock();
		}
	});
	FlushRenderingCommands();
	if (Out.Num() != Queries.Num() * 4) return Answers;
	for (int32 I = 0; I < Queries.Num(); I++)
	{
		const FVector4f& A = Out[I * 4];
		const FVector4f& B = Out[I * 4 + 1];
		const FVector4f& C = Out[I * 4 + 2];
		const FVector4f& D = Out[I * 4 + 3];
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
	}
	return Answers;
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
