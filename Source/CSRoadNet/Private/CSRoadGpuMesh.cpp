#include "CSRoadGpuMesh.h"

#include "CSMesh.h"
#include "CSRoadGpuShaders.h"
#include "CSRoadNet.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "RHIGPUReadback.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"

#include <atomic>

static_assert(sizeof(CSRoad::FCompositionVertex) == 10 * sizeof(uint32), "FCompositionVertex must match the HLSL layout");
static_assert(sizeof(CSRoad::CompositionParameters) == 156 * sizeof(float), "CompositionParameters must match the HLSL layout");
static_assert(sizeof(CSRoad::FGpuMeshRange) == 6 * sizeof(uint32) && sizeof(CSRoad::FGpuMeshInstance) == 9 * sizeof(uint32), "FMeshRange / FMeshInstance must match the HLSL layout");
static_assert(sizeof(CSRoad::FGpuRefineTriangle) == 4 * sizeof(uint32), "FRefineTriangle must match the HLSL layout");

namespace CSRoad
{
// CSRoadDeform.ush FJunctionSide.
struct FGpuJunctionSide
{
	float3 Start;
	float3 End;
	uint32 Flags = 0;
};
static_assert(sizeof(FGpuJunctionSide) == 7 * sizeof(uint32), "FJunctionSide must match the HLSL layout");

// CSRoadRefine.ush FRefineNode: a split triangle of the level-by-level refinement.
struct FGpuRefineNode
{
	uint32 Parent = 0;
	uint32 Info = 0;
	uint32 FirstChild = 0;
};
static_assert(sizeof(FGpuRefineNode) == 3 * sizeof(uint32), "FRefineNode must match the HLSL layout");

// A refinement from its count graph to the graphs that draw it (CityEditGpu B8, CSRoadGpuMesh.h).
struct FGpuRefinement
{
	// Made with the input, never changed after.
	uint32 NumRefineInstances = 0;
	uint32 NumRefineItems = 0;
	// Render thread, the count graph (and its recounts): its room in split triangles and its depth passes' grid; what it leaves for the
	// graph that draws first: the trees, the items' counts and offsets, the depths' counts, and the inputs it read (the counted input's,
	// which the inputs drawn from it do not hold).
	uint32 Room = 0;
	uint32 GridGroups = 1;
	TRefCountPtr<FRDGPooledBuffer> Nodes;
	TRefCountPtr<FRDGPooledBuffer> NodeCounts;
	TRefCountPtr<FRDGPooledBuffer> Levels;
	TRefCountPtr<FRDGPooledBuffer> ItemCounts;
	TRefCountPtr<FRDGPooledBuffer> ItemOffsets;
	TRefCountPtr<FRDGPooledBuffer> ItemStarts;
	TRefCountPtr<FRDGPooledBuffer> MeshVertices;
	TRefCountPtr<FRDGPooledBuffer> MeshRanges;
	TRefCountPtr<FRDGPooledBuffer> MeshInstances;
	TRefCountPtr<FRDGPooledBuffer> RefineInstances;
	TRefCountPtr<FRDGPooledBuffer> RefineTriangles;
	// Game thread, ApplyRefinement of the counted input (once its counts landed, before any graph that draws from it is queued): per
	// refine instance its first midpoint and first leaf in the output, and how many there are.
	TArray<FUintVector2> Layout;
	uint32 NumMidpoints = 0;
	uint32 NumLeaves = 0;
	bool bLaidOut = false;
	// Render thread: the output, from the first graph that draws a refined instance of it on.
	TRefCountPtr<FRDGPooledBuffer> Midpoints;
	TRefCountPtr<FRDGPooledBuffer> Leaves;
};

// CityEditGpu B2 (CSRoadGpuMesh.h): the composition meshes a network's tiles draw, on the GPU. Render thread only: the game thread appends
// (FCompositionMeshCache::Resident) and sends what it appended in order (Flush), which the next graph that registers the pool writes in.
struct FGpuCompositionPool
{
	TRefCountPtr<FRDGPooledBuffer> Vertices;
	TRefCountPtr<FRDGPooledBuffer> Indices;
	// A triangle's atlas code, at its first index / 3.
	TRefCountPtr<FRDGPooledBuffer> Atlases;
	TRefCountPtr<FRDGPooledBuffer> RefineTriangles;
	// How many elements each has room for, and how many are written (the triangles' are the indices' / 3).
	uint32 VertexRoom = 0;
	uint32 IndexRoom = 0;
	uint32 TriangleRoom = 0;
	uint32 RefineRoom = 0;
	uint32 NumVertices = 0;
	uint32 NumIndices = 0;
	uint32 NumRefineTriangles = 0;
	// Sent by the game thread, not written yet: in the order they were appended, each where the one before it ended.
	TArray<FCompositionUpload> Pending;
};
}

BEGIN_SHADER_PARAMETER_STRUCT(FCSRoadMeshParameters, )
	SHADER_PARAMETER_STRUCT_INCLUDE(FCSRoadGeometryParameters, Geometry)
	SHADER_PARAMETER(uint32, NumInstances)
	SHADER_PARAMETER(uint32, InstanceGroupsX)
	SHADER_PARAMETER(uint32, OutputMode)
	SHADER_PARAMETER(FMatrix44f, LocalToWorld)
	SHADER_PARAMETER(uint32, VertexCapacity)
	SHADER_PARAMETER(uint32, IndexCapacity)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, DeformParamsRW)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, DeformParams)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<FJunctionSide>, JunctionSidesRW)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, JunctionPartnersRW)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, JunctionPartners)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, RoadOfEntity)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FCompositionVertex>, MeshVertices)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, MeshIndices)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, MeshTriangleMaterials)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FMeshRange>, MeshRanges)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FMeshInstance>, MeshInstances)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float>, RW_Positions)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_Tangents)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float>, RW_TexCoords)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_Colors)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_Indices)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_MaterialIds)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, DebugVertices)
	SHADER_PARAMETER(uint32, NumRefineInstances)
	SHADER_PARAMETER(uint32, RefineGroupsX)
	SHADER_PARAMETER(uint32, RefineMode)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, RefineInstances)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FRefineTriangle>, RefineTriangles)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<FCompositionVertex>, RefinedVerticesRW)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, RefineCountsRW)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint2>, RefineOffsetsRW)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, RefineTotalsRW)
	SHADER_PARAMETER(uint32, RefineRoom)
	SHADER_PARAMETER(uint32, RefineLevel)
	SHADER_PARAMETER(uint32, RefineGridThreads)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<FRefineNode>, RefineNodesRW)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RefineNodeCountsRW)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RefineLevelsRW)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, RefineItemStarts)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint2>, RefineLayout)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, RefinedLeavesRW)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, RefinedLeafOffsets)
	// CityEditGpu B2: the pool's atlas codes to the input's material slots (0: the values are slots).
	SHADER_PARAMETER(uint32, NumAtlasSlots)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AtlasSlots)
END_SHADER_PARAMETER_STRUCT()

#define CSROAD_MESH_SHADER(ShaderClass, EntryPoint) \
	class ShaderClass : public FGlobalShader \
	{ \
	public: \
		using FParameters = FCSRoadMeshParameters; \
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
		} \
	}; \
	IMPLEMENT_GLOBAL_SHADER(ShaderClass, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadMesh.usf", EntryPoint, SF_Compute)

CSROAD_MESH_SHADER(FCSRoadCalculateParametersCS, "CalculateParametersCS");
CSROAD_MESH_SHADER(FCSRoadJunctionMatchCS, "JunctionMatchCS");
CSROAD_MESH_SHADER(FCSRoadRefineCS, "RefineCS");
CSROAD_MESH_SHADER(FCSRoadRefineScanCS, "RefineScanCS");
CSROAD_MESH_SHADER(FCSRoadDeformVerticesCS, "DeformVerticesCS");
CSROAD_MESH_SHADER(FCSRoadWriteIndicesCS, "WriteIndicesCS");
CSROAD_MESH_SHADER(FCSRoadRefineRootCS, "RefineRootCS");
CSROAD_MESH_SHADER(FCSRoadRefineSplitCS, "RefineSplitCS");
CSROAD_MESH_SHADER(FCSRoadRefineGatherCS, "RefineGatherCS");
CSROAD_MESH_SHADER(FCSRoadRefineEmitRootCS, "RefineEmitRootCS");
CSROAD_MESH_SHADER(FCSRoadRefineEmitCS, "RefineEmitCS");

namespace CSRoad
{
namespace
{
// CSRoadRefine.ush: split triangles have depths 0 to RMR_LEVELS - 1; RefineLevelsRW holds a count each and the no-room flag.
constexpr uint32 CSRoadGpuMesh_Levels = 19;
// The count graph's room, in split triangles (24 bytes each: the node and its three counts): from the last count's split triangles per
// base triangle, a quarter more and RoomMinimum, at most RoomEstimate; a count short of room counts again with twice as much, or what it
// asked for and a quarter, up to RoomLimit.
constexpr uint32 CSRoadGpuMesh_RoomMinimum = 4096;
constexpr uint32 CSRoadGpuMesh_RoomEstimate = (128u << 20) / 24u;
constexpr uint32 CSRoadGpuMesh_RoomLimit = (1024u << 20) / 24u;
constexpr uint32 CSRoadGpuMesh_NoRoom = 0x80000000u;
// Split triangles per base triangle of the last count that had the room (any thread: the count graph's landing).
std::atomic<float> GCSRoadGpuMesh_SplitsPerItem { 1.0f };

template<typename ShaderType>
void CSRoadGpuMesh_AddPass(FRDGBuilder& GraphBuilder, const FCSRoadMeshParameters& Common, FIntVector GroupCount, FRDGEventName&& Name)
{
	FCSRoadMeshParameters* Parameters = GraphBuilder.AllocParameters<FCSRoadMeshParameters>();
	*Parameters = Common;
	TShaderMapRef<ShaderType> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, MoveTemp(Name), Shader, Parameters, GroupCount);
}

// A typed view of a stream, or of a one-element stand-in the passes never write (test output).
FRDGBufferUAVRef CSRoadGpuMesh_StreamUAV(FRDGBuilder& GraphBuilder, FRDGBufferRef Buffer, EPixelFormat Format, const TCHAR* StandInName)
{
	if (!Buffer) Buffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1), StandInName);
	return GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Buffer, Format));
}

FIntVector CSRoadGpuMesh_Groups(uint32 Count)
{
	return FIntVector(int32(FMath::Clamp(Count, 1u, 65535u)), int32(FMath::DivideAndRoundUp(FMath::Max(Count, 1u), 65535u)), 1);
}

// A structured buffer the passes fill in full before reading it (no upload).
FRDGBufferRef CSRoadGpuMesh_Buffer(FRDGBuilder& GraphBuilder, uint32 Stride, uint32 Count, const TCHAR* Name)
{
	return GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(Stride, FMath::Max(1u, Count)), Name);
}

// CityEditGpu B2: the composition pool's buffers in a graph.
struct FCSRoadGpuMesh_PoolBuffers
{
	FRDGBufferRef Vertices = nullptr;
	FRDGBufferRef Indices = nullptr;
	FRDGBufferRef Atlases = nullptr;
	FRDGBufferRef RefineTriangles = nullptr;
};

// One of the pool's buffers in this graph with room for Need elements: as it is, or a new one with a quarter more (at least half again what
// it had: the copies stay few) and the Held it held copied in. Converted to external at once, so that a second registration in this graph is
// the same buffer. Nothing held nor needed: a one-element stand-in, not kept.
FRDGBufferRef CSRoadGpuMesh_PoolBuffer(FRDGBuilder& GraphBuilder, TRefCountPtr<FRDGPooledBuffer>& Pooled, uint32& Room, uint32 Held, uint32 Need, uint32 Stride, const TCHAR* Name)
{
	if (Pooled.IsValid() && Need <= Room) return GraphBuilder.RegisterExternalBuffer(Pooled, Name);
	if (!Pooled.IsValid() && Need == 0)
	{
		const FRDGBufferRef StandIn = CSRoadGpuMesh_Buffer(GraphBuilder, Stride, 1u, Name);
		GraphBuilder.QueueBufferUpload(StandIn, GpuDetail::Zero);
		return StandIn;
	}
	const uint32 Grown = uint32(FMath::Min<uint64>(FMath::Max3<uint64>(uint64(Need) + Need / 4u, uint64(Room) + Room / 2u, 1024u), MAX_uint32 / Stride));
	const FRDGBufferRef Buffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(Stride, Grown), Name);
	if (Pooled.IsValid() && Held > 0) AddCopyBufferPass(GraphBuilder, Buffer, 0, GraphBuilder.RegisterExternalBuffer(Pooled, Name), 0, uint64(Held) * Stride);
	Pooled = GraphBuilder.ConvertToExternalBuffer(Buffer);
	Room = Grown;
	return Buffer;
}

// Data into Into from element First on, through an upload of its own.
template<typename T>
void CSRoadGpuMesh_PoolWrite(FRDGBuilder& GraphBuilder, FRDGBufferRef Into, uint32 First, const TArray<T>& Data, const TCHAR* Name)
{
	if (Data.Num() == 0) return;
	const FRDGBufferRef Staged = GpuDetail::Upload(GraphBuilder, Data, Name);
	AddCopyBufferPass(GraphBuilder, Into, uint64(First) * sizeof(T), Staged, 0, uint64(Data.Num()) * sizeof(T));
}

// Render thread: the pool in this graph, what the game thread sent since the last graph written in first.
FCSRoadGpuMesh_PoolBuffers CSRoadGpuMesh_RegisterPool(FRDGBuilder& GraphBuilder, FGpuCompositionPool& Pool)
{
	uint32 Vertices = Pool.NumVertices;
	uint32 Indices = Pool.NumIndices;
	uint32 Refine = Pool.NumRefineTriangles;
	for (const FCompositionUpload& Upload : Pool.Pending)
	{
		Vertices = FMath::Max(Vertices, Upload.FirstVertex + uint32(Upload.Vertices.Num()));
		Indices = FMath::Max(Indices, Upload.FirstIndex + uint32(Upload.Indices.Num()));
		Refine = FMath::Max(Refine, Upload.FirstRefineTriangle + uint32(Upload.RefineTriangles.Num()));
	}
	FCSRoadGpuMesh_PoolBuffers Out;
	Out.Vertices = CSRoadGpuMesh_PoolBuffer(GraphBuilder, Pool.Vertices, Pool.VertexRoom, Pool.NumVertices, Vertices, sizeof(FCompositionVertex), TEXT("CSRoad.PoolVertices"));
	Out.Indices = CSRoadGpuMesh_PoolBuffer(GraphBuilder, Pool.Indices, Pool.IndexRoom, Pool.NumIndices, Indices, sizeof(uint32), TEXT("CSRoad.PoolIndices"));
	Out.Atlases = CSRoadGpuMesh_PoolBuffer(GraphBuilder, Pool.Atlases, Pool.TriangleRoom, Pool.NumIndices / 3u, Indices / 3u, sizeof(uint32), TEXT("CSRoad.PoolAtlases"));
	Out.RefineTriangles = CSRoadGpuMesh_PoolBuffer(GraphBuilder, Pool.RefineTriangles, Pool.RefineRoom, Pool.NumRefineTriangles, Refine, sizeof(FGpuRefineTriangle),
		TEXT("CSRoad.PoolRefineTriangles"));
	for (const FCompositionUpload& Upload : Pool.Pending)
	{
		CSRoadGpuMesh_PoolWrite(GraphBuilder, Out.Vertices, Upload.FirstVertex, Upload.Vertices, TEXT("CSRoad.PoolVerticesUpload"));
		CSRoadGpuMesh_PoolWrite(GraphBuilder, Out.Indices, Upload.FirstIndex, Upload.Indices, TEXT("CSRoad.PoolIndicesUpload"));
		CSRoadGpuMesh_PoolWrite(GraphBuilder, Out.Atlases, Upload.FirstIndex / 3u, Upload.TriangleAtlases, TEXT("CSRoad.PoolAtlasesUpload"));
		CSRoadGpuMesh_PoolWrite(GraphBuilder, Out.RefineTriangles, Upload.FirstRefineTriangle, Upload.RefineTriangles, TEXT("CSRoad.PoolRefineTrianglesUpload"));
	}
	Pool.Pending.Reset();
	Pool.NumVertices = Vertices;
	Pool.NumIndices = Indices;
	Pool.NumRefineTriangles = Refine;
	return Out;
}

uint32 CSRoadGpuMesh_EstimateRoom(uint32 NumItems)
{
	const double PerItem = FMath::Max(0.25, double(GCSRoadGpuMesh_SplitsPerItem.load(std::memory_order_relaxed)));
	return uint32(FMath::Clamp(double(NumItems) * PerItem * 1.25 + double(CSRoadGpuMesh_RoomMinimum), double(CSRoadGpuMesh_RoomMinimum), double(CSRoadGpuMesh_RoomEstimate)));
}

// A depth pass's grid: a thread for every four nodes of the room, 1 to 4096 groups.
uint32 CSRoadGpuMesh_GridGroups(uint32 Room)
{
	return FMath::Clamp(FMath::DivideAndRoundUp(Room, uint32(GpuDetail::GroupSize) * 4u), 1u, 4096u);
}

// RefineScanCS's room word, the same in every total: bit 31 when a split triangle found no room, the rest how many were asked for.
bool CSRoadGpuMesh_RoomRanOut(const TArray<FUintVector4>& Totals)
{
	return Totals.Num() > 0 && (Totals[0].W & CSRoadGpuMesh_NoRoom) != 0;
}

// More room for a count that ran out: false past the limit.
bool CSRoadGpuMesh_GrowRoom(FGpuRefinement& Refinement, const TArray<FUintVector4>& Totals, FString& OutError)
{
	if (Refinement.Room >= CSRoadGpuMesh_RoomLimit)
	{
		OutError = FString::Printf(TEXT("The road node mesh refinement needs room for more than %u split triangles"), CSRoadGpuMesh_RoomLimit);
		return false;
	}
	const uint64 Asked = Totals.Num() > 0 ? uint64(Totals[0].W & ~CSRoadGpuMesh_NoRoom) : 0;
	const uint64 Room = FMath::Max<uint64>(uint64(Refinement.Room) * 2u, Asked + Asked / 4u + CSRoadGpuMesh_RoomMinimum);
	Refinement.Room = uint32(FMath::Min<uint64>(Room, CSRoadGpuMesh_RoomLimit));
	return true;
}

// A count that had the room: its split triangles per base triangle size the next count's.
void CSRoadGpuMesh_NoteSplits(const FGpuRoadMeshInput& Mesh, const TArray<FUintVector4>& Totals)
{
	if (Mesh.bLegacyRefine || !Mesh.Refinement || Mesh.NumRefineItems == 0 || Totals.Num() == 0 || CSRoadGpuMesh_RoomRanOut(Totals)) return;
	GCSRoadGpuMesh_SplitsPerItem.store(float(double(Totals[0].W) / double(Mesh.NumRefineItems)), std::memory_order_relaxed);
}

// The counted input's layout of its refined instances' midpoints and leaves, which the output takes.
void CSRoadGpuMesh_LayOut(FGpuRefinement& Refinement, const FGpuRoadMeshInput& Mesh)
{
	Refinement.Layout.SetNumUninitialized(Mesh.RefineInstances.Num());
	uint64 Leaves = 0;
	for (int32 I = 0; I < Mesh.RefineInstances.Num(); I++)
	{
		const int32 Index = int32(Mesh.RefineInstances[I]);
		Refinement.Layout[I] = FUintVector2(Mesh.Instances[Index].RefinedVertexOffset, Mesh.RefinedLeafOffsets[Index]);
		Leaves += Mesh.Instances[Index].RefinedTriangleCount;
	}
	Refinement.NumMidpoints = Mesh.NumMidpoints;
	Refinement.NumLeaves = uint32(Leaves);
	Refinement.bLaidOut = true;
}

// Render thread: whether a graph can draw from the refinement (written already, or its trees kept and laid out).
bool CSRoadGpuMesh_CanDraw(const FGpuRefinement& Refinement)
{
	return (Refinement.Midpoints.IsValid() && Refinement.Leaves.IsValid()) || (Refinement.bLaidOut && Refinement.Nodes.IsValid());
}

enum class ECSRoadGpuMeshStage
{
	// Parameters, seams and the refinement counts: the first graph of a refined build.
	Counts,
	// Everything, writing the target.
	Build,
};

struct FCSRoadGpuMesh_Outputs
{
	// Seam partner per side (JunctionMatchCS).
	FRDGBufferRef Partners = nullptr;
	// Per refine instance: leaves, midpoints, unconverged, room word (RefineScanCS).
	FRDGBufferRef RefineTotals = nullptr;
};

// The count graph's level-by-level passes into Refinement (Common: the graph's bindings, the per-item buffers in them), and what the
// graph that draws first needs of them extracted.
void CSRoadGpuMesh_AddCountPasses(FRDGBuilder& GraphBuilder, const FCSRoadMeshParameters& Common, const FGpuRoadMeshInput& Mesh, FGpuRefinement& Refinement)
{
	const uint32 NumRefine = uint32(Mesh.RefineInstances.Num());
	if (Refinement.Room == 0) Refinement.Room = Mesh.RefineRoomForTest > 0 ? FMath::Max(Mesh.RefineRoomForTest, 1u) : CSRoadGpuMesh_EstimateRoom(Mesh.NumRefineItems);
	Refinement.GridGroups = CSRoadGpuMesh_GridGroups(Refinement.Room);
	TArray<uint32> ItemStarts;
	ItemStarts.Reserve(int32(NumRefine));
	for (const uint32 Index : Mesh.RefineInstances) ItemStarts.Add(Mesh.Instances[Index].RefineItemOffset);
	// Every node's record and counts are written where it is made: no clear for the room.
	const FRDGBufferRef Nodes = CSRoadGpuMesh_Buffer(GraphBuilder, sizeof(FGpuRefineNode), Refinement.Room, TEXT("CSRoad.RefineNodes"));
	const FRDGBufferRef NodeCounts = CSRoadGpuMesh_Buffer(GraphBuilder, sizeof(uint32), Refinement.Room * 3u, TEXT("CSRoad.RefineNodeCounts"));
	const FRDGBufferRef Starts = GpuDetail::Upload(GraphBuilder, ItemStarts, TEXT("CSRoad.RefineItemStarts"));
	FCSRoadMeshParameters Count = Common;
	Count.RefineRoom = Refinement.Room;
	Count.RefineGridThreads = Refinement.GridGroups * uint32(GpuDetail::GroupSize);
	Count.RefineNodesRW = GraphBuilder.CreateUAV(Nodes);
	Count.RefineNodeCountsRW = GraphBuilder.CreateUAV(NodeCounts);
	Count.RefineItemStarts = GraphBuilder.CreateSRV(Starts);
	const FIntVector Grid(int32(Refinement.GridGroups), 1, 1);
	CSRoadGpuMesh_AddPass<FCSRoadRefineRootCS>(GraphBuilder, Count, CSRoadGpuMesh_Groups(NumRefine), RDG_EVENT_NAME("RefineRoot"));
	for (uint32 Depth = 0; Depth < CSRoadGpuMesh_Levels; Depth++)
	{
		Count.RefineLevel = Depth;
		CSRoadGpuMesh_AddPass<FCSRoadRefineSplitCS>(GraphBuilder, Count, Grid, RDG_EVENT_NAME("RefineSplit %u", Depth));
	}
	for (uint32 Depth = CSRoadGpuMesh_Levels; Depth-- > 0;)
	{
		Count.RefineLevel = Depth;
		CSRoadGpuMesh_AddPass<FCSRoadRefineGatherCS>(GraphBuilder, Count, Grid, RDG_EVENT_NAME("RefineGather %u", Depth));
	}
	CSRoadGpuMesh_AddPass<FCSRoadRefineScanCS>(GraphBuilder, Count, CSRoadGpuMesh_Groups(NumRefine), RDG_EVENT_NAME("RefineScan"));
	// Kept for the graph that draws first, with the counted input's own uploads (those drawn from it hold other ones).
	Refinement.Midpoints.SafeRelease();
	Refinement.Leaves.SafeRelease();
	GraphBuilder.QueueBufferExtraction(Nodes, &Refinement.Nodes);
	GraphBuilder.QueueBufferExtraction(NodeCounts, &Refinement.NodeCounts);
	GraphBuilder.QueueBufferExtraction(Count.RefineLevelsRW->GetParent(), &Refinement.Levels);
	GraphBuilder.QueueBufferExtraction(Count.RefineCountsRW->GetParent(), &Refinement.ItemCounts);
	GraphBuilder.QueueBufferExtraction(Count.RefineOffsetsRW->GetParent(), &Refinement.ItemOffsets);
	GraphBuilder.QueueBufferExtraction(Starts, &Refinement.ItemStarts);
	GraphBuilder.QueueBufferExtraction(Count.MeshVertices->GetParent(), &Refinement.MeshVertices);
	GraphBuilder.QueueBufferExtraction(Count.MeshRanges->GetParent(), &Refinement.MeshRanges);
	GraphBuilder.QueueBufferExtraction(Count.MeshInstances->GetParent(), &Refinement.MeshInstances);
	GraphBuilder.QueueBufferExtraction(Count.RefineInstances->GetParent(), &Refinement.RefineInstances);
	GraphBuilder.QueueBufferExtraction(Count.RefineTriangles->GetParent(), &Refinement.RefineTriangles);
}

// Render thread: the refinement's midpoints and leaves in this graph, written here when no graph has yet (from the kept trees, on this
// graph's parameters: Common's DeformParams). False when it can draw neither.
bool CSRoadGpuMesh_Refined(FRDGBuilder& GraphBuilder, const FCSRoadMeshParameters& Common, FGpuRefinement& Refinement, FRDGBufferRef& OutMidpoints, FRDGBufferRef& OutLeaves)
{
	if (Refinement.Midpoints.IsValid() && Refinement.Leaves.IsValid())
	{
		OutMidpoints = GraphBuilder.RegisterExternalBuffer(Refinement.Midpoints);
		OutLeaves = GraphBuilder.RegisterExternalBuffer(Refinement.Leaves);
		return true;
	}
	if (!CSRoadGpuMesh_CanDraw(Refinement)) return false;
	OutMidpoints = CSRoadGpuMesh_Buffer(GraphBuilder, sizeof(FCompositionVertex), Refinement.NumMidpoints, TEXT("CSRoad.RefinedMidpoints"));
	OutLeaves = CSRoadGpuMesh_Buffer(GraphBuilder, sizeof(FUintVector4), Refinement.NumLeaves, TEXT("CSRoad.RefinedLeaves"));
	FCSRoadMeshParameters Emit = Common;
	Emit.MeshVertices = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Refinement.MeshVertices));
	Emit.MeshRanges = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Refinement.MeshRanges));
	Emit.MeshInstances = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Refinement.MeshInstances));
	Emit.RefineInstances = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Refinement.RefineInstances));
	Emit.RefineTriangles = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Refinement.RefineTriangles));
	Emit.RefineItemStarts = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Refinement.ItemStarts));
	Emit.RefineNodesRW = GraphBuilder.CreateUAV(GraphBuilder.RegisterExternalBuffer(Refinement.Nodes));
	Emit.RefineNodeCountsRW = GraphBuilder.CreateUAV(GraphBuilder.RegisterExternalBuffer(Refinement.NodeCounts));
	Emit.RefineLevelsRW = GraphBuilder.CreateUAV(GraphBuilder.RegisterExternalBuffer(Refinement.Levels));
	Emit.RefineCountsRW = GraphBuilder.CreateUAV(GraphBuilder.RegisterExternalBuffer(Refinement.ItemCounts));
	Emit.RefineOffsetsRW = GraphBuilder.CreateUAV(GraphBuilder.RegisterExternalBuffer(Refinement.ItemOffsets));
	Emit.RefineLayout = GpuDetail::UploadSRV(GraphBuilder, Refinement.Layout, TEXT("CSRoad.RefineLayout"));
	Emit.RefinedVerticesRW = GraphBuilder.CreateUAV(OutMidpoints);
	Emit.RefinedLeavesRW = GraphBuilder.CreateUAV(OutLeaves);
	Emit.NumRefineInstances = Refinement.NumRefineInstances;
	Emit.RefineGroupsX = uint32(CSRoadGpuMesh_Groups(Refinement.NumRefineInstances).X);
	Emit.RefineRoom = Refinement.Room;
	Emit.RefineGridThreads = Refinement.GridGroups * uint32(GpuDetail::GroupSize);
	CSRoadGpuMesh_AddPass<FCSRoadRefineEmitRootCS>(GraphBuilder, Emit, CSRoadGpuMesh_Groups(Refinement.NumRefineInstances), RDG_EVENT_NAME("RefineEmitRoot"));
	const FIntVector Grid(int32(Refinement.GridGroups), 1, 1);
	for (uint32 Depth = 0; Depth < CSRoadGpuMesh_Levels; Depth++)
	{
		Emit.RefineLevel = Depth;
		CSRoadGpuMesh_AddPass<FCSRoadRefineEmitCS>(GraphBuilder, Emit, Grid, RDG_EVENT_NAME("RefineEmit %u", Depth));
	}
	GraphBuilder.QueueBufferExtraction(OutMidpoints, &Refinement.Midpoints);
	GraphBuilder.QueueBufferExtraction(OutLeaves, &Refinement.Leaves);
	// Spent: RefineEmitCS wrote the nodes' offsets over their counts. This graph holds what it registered until it has run.
	Refinement.Nodes.SafeRelease();
	Refinement.NodeCounts.SafeRelease();
	Refinement.Levels.SafeRelease();
	Refinement.ItemCounts.SafeRelease();
	Refinement.ItemOffsets.SafeRelease();
	Refinement.ItemStarts.SafeRelease();
	Refinement.MeshVertices.SafeRelease();
	Refinement.MeshRanges.SafeRelease();
	Refinement.MeshInstances.SafeRelease();
	Refinement.RefineInstances.SafeRelease();
	Refinement.RefineTriangles.SafeRelease();
	return true;
}

FCSRoadGpuMesh_Outputs CSRoadGpuMesh_AddPasses(FRDGBuilder& GraphBuilder, const FGpuGeometryOutput& Geometry, const FGpuRoadMeshInput& Mesh, const FGpuRoadMeshTarget& Target,
	ECSRoadGpuMeshStage Stage)
{
	check(Geometry.Parameters);
	check(Stage == ECSRoadGpuMeshStage::Counts || !Mesh.NeedsRefinementCounts());
	RDG_EVENT_SCOPE(GraphBuilder, "CSRoadMesh");
	const uint32 NumEdges = Geometry.Parameters->NumEdges;
	const uint32 NumInstances = uint32(Mesh.Instances.Num());
	const uint32 NumRefine = uint32(Mesh.RefineInstances.Num());
	const bool bDebug = Target.DebugVertices != nullptr;
	// Level by level, unless the test asks for the depth-first refinement; one the input's refinement cannot draw (none counted the
	// level-by-level way: it should not happen) refines depth first in this graph as before.
	FGpuRefinement* Refinement = Mesh.bLegacyRefine ? nullptr : Mesh.Refinement.Get();
	if (Refinement && NumRefine > 0 && Stage == ECSRoadGpuMeshStage::Build && !CSRoadGpuMesh_CanDraw(*Refinement))
	{
		static bool bWarned = false;
		if (!bWarned) UE_LOG(LogCSRoadNet, Warning, TEXT("A road mesh has refined instances but no level-by-level refinement to draw them from: refined depth first in its graph"));
		bWarned = true;
		Refinement = nullptr;
	}
	const bool bLevels = Refinement && NumRefine > 0;
	const bool bDepthFirst = !Refinement && NumRefine > 0;
	// CompositionParameters per parameter slot, packed as CSRoadDeform.ush RM_PARAM_STRIDE float4s.
	FRDGBufferRef ParametersBuffer = GpuDetail::Zeroed<FVector4f>(GraphBuilder, NumEdges * 3u * 37u, TEXT("CSRoad.DeformParams"));
	// Two sides per parameter slot; the edge slots stay unused (zero: no partner).
	FRDGBufferRef SidesBuffer = GpuDetail::Zeroed<FGpuJunctionSide>(GraphBuilder, NumEdges * 6u, TEXT("CSRoad.JunctionSides"));
	FCSRoadGpuMesh_Outputs Outputs;
	Outputs.Partners = GpuDetail::Zeroed<uint32>(GraphBuilder, NumEdges * 6u, TEXT("CSRoad.JunctionPartners"));
	Outputs.RefineTotals = GpuDetail::Zeroed<FUintVector4>(GraphBuilder, NumRefine, TEXT("CSRoad.RefineTotals"));
	// Per item: the depth-first passes' counts and offsets (as before B8), the level-by-level count's (filled in full: not cleared), or
	// stand-ins where neither runs.
	const bool bItems = bDepthFirst || (bLevels && Stage == ECSRoadGpuMeshStage::Counts);
	const uint32 NumItems = bItems ? Mesh.NumRefineItems : 0u;
	FRDGBufferRef RefineCounts = bDepthFirst ? GpuDetail::Zeroed<FUintVector4>(GraphBuilder, NumItems, TEXT("CSRoad.RefineCounts"))
		: CSRoadGpuMesh_Buffer(GraphBuilder, sizeof(FUintVector4), NumItems, TEXT("CSRoad.RefineCounts"));
	FRDGBufferRef RefineOffsets = bDepthFirst ? GpuDetail::Zeroed<FUintVector2>(GraphBuilder, NumItems, TEXT("CSRoad.RefineOffsets"))
		: CSRoadGpuMesh_Buffer(GraphBuilder, sizeof(FUintVector2), NumItems, TEXT("CSRoad.RefineOffsets"));
	// The depth-first emit's midpoints, in this graph; the level-by-level ones come from the refinement.
	FRDGBufferRef RefinedVertices = CSRoadGpuMesh_Buffer(GraphBuilder, sizeof(FCompositionVertex), bDepthFirst ? Mesh.NumMidpoints : 0u, TEXT("CSRoad.RefinedVertices"));
	// Zero: no level-by-level count ran, RefineScanCS's room word is 0.
	FRDGBufferRef Levels = GpuDetail::Zeroed<uint32>(GraphBuilder, CSRoadGpuMesh_Levels + 1u, TEXT("CSRoad.RefineLevels"));

	FCSRoadMeshParameters Common;
	Common.Geometry = *Geometry.Parameters;
	Common.NumInstances = NumInstances;
	Common.InstanceGroupsX = uint32(CSRoadGpuMesh_Groups(NumInstances).X);
	Common.OutputMode = bDebug ? 1u : 0u;
	Common.LocalToWorld = Target.LocalToWorld;
	Common.VertexCapacity = Target.VertexCapacity;
	Common.IndexCapacity = Target.IndexCapacity;
	Common.DeformParamsRW = GraphBuilder.CreateUAV(ParametersBuffer);
	Common.DeformParams = GraphBuilder.CreateSRV(ParametersBuffer);
	Common.JunctionSidesRW = GraphBuilder.CreateUAV(SidesBuffer);
	Common.JunctionPartnersRW = GraphBuilder.CreateUAV(Outputs.Partners);
	Common.JunctionPartners = GraphBuilder.CreateSRV(Outputs.Partners);
	Common.RoadOfEntity = GpuDetail::UploadSRV(GraphBuilder, Mesh.RoadOfEntity, TEXT("CSRoad.RoadOfEntity"));
	// CityEditGpu B2: an input drawn from the pool reads its compositions there, through the ranges in Meshes; one of its own uploads its copy.
	if (Mesh.Pool)
	{
		const FCSRoadGpuMesh_PoolBuffers Pool = CSRoadGpuMesh_RegisterPool(GraphBuilder, *Mesh.Pool);
		Common.MeshVertices = GraphBuilder.CreateSRV(Pool.Vertices);
		Common.MeshIndices = GraphBuilder.CreateSRV(Pool.Indices);
		Common.MeshTriangleMaterials = GraphBuilder.CreateSRV(Pool.Atlases);
		Common.RefineTriangles = GraphBuilder.CreateSRV(Pool.RefineTriangles);
	}
	else
	{
		Common.MeshVertices = GpuDetail::UploadSRV(GraphBuilder, Mesh.Vertices, TEXT("CSRoad.MeshVertices"));
		Common.MeshIndices = GpuDetail::UploadSRV(GraphBuilder, Mesh.Indices, TEXT("CSRoad.MeshIndices"));
		Common.MeshTriangleMaterials = GpuDetail::UploadSRV(GraphBuilder, Mesh.TriangleMaterials, TEXT("CSRoad.MeshTriangleMaterials"));
		Common.RefineTriangles = GpuDetail::UploadSRV(GraphBuilder, Mesh.RefineTriangles, TEXT("CSRoad.RefineTriangles"));
	}
	Common.NumAtlasSlots = uint32(Mesh.AtlasSlots.Num());
	Common.AtlasSlots = GpuDetail::UploadSRV(GraphBuilder, Mesh.AtlasSlots, TEXT("CSRoad.AtlasSlots"));
	Common.MeshRanges = GpuDetail::UploadSRV(GraphBuilder, Mesh.Meshes, TEXT("CSRoad.MeshRanges"));
	Common.MeshInstances = GpuDetail::UploadSRV(GraphBuilder, Mesh.Instances, TEXT("CSRoad.MeshInstances"));
	Common.RW_Positions = CSRoadGpuMesh_StreamUAV(GraphBuilder, Target.Positions, PF_R32_FLOAT, TEXT("CSRoad.NoPositions"));
	Common.RW_Tangents = CSRoadGpuMesh_StreamUAV(GraphBuilder, Target.Tangents, PF_R32_UINT, TEXT("CSRoad.NoTangents"));
	Common.RW_TexCoords = CSRoadGpuMesh_StreamUAV(GraphBuilder, Target.TexCoords, PF_R32_FLOAT, TEXT("CSRoad.NoTexCoords"));
	Common.RW_Colors = CSRoadGpuMesh_StreamUAV(GraphBuilder, Target.Colors, PF_R32_UINT, TEXT("CSRoad.NoColors"));
	Common.RW_Indices = CSRoadGpuMesh_StreamUAV(GraphBuilder, Target.Indices, PF_R32_UINT, TEXT("CSRoad.NoIndices"));
	Common.RW_MaterialIds = CSRoadGpuMesh_StreamUAV(GraphBuilder, Target.MaterialIds, PF_R32_UINT, TEXT("CSRoad.NoMaterialIds"));
	Common.DebugVertices = GraphBuilder.CreateUAV(bDebug ? Target.DebugVertices : GpuDetail::Zeroed<float>(GraphBuilder, 1, TEXT("CSRoad.NoDebugVertices")));
	Common.NumRefineInstances = NumRefine;
	Common.RefineGroupsX = uint32(CSRoadGpuMesh_Groups(NumRefine).X);
	Common.RefineMode = 0u;
	Common.RefineInstances = GpuDetail::UploadSRV(GraphBuilder, Mesh.RefineInstances, TEXT("CSRoad.RefineInstances"));
	Common.RefinedVerticesRW = GraphBuilder.CreateUAV(RefinedVertices);
	Common.RefineCountsRW = GraphBuilder.CreateUAV(RefineCounts);
	Common.RefineOffsetsRW = GraphBuilder.CreateUAV(RefineOffsets);
	Common.RefineTotalsRW = GraphBuilder.CreateUAV(Outputs.RefineTotals);
	Common.RefineRoom = 0u;
	Common.RefineLevel = 0u;
	Common.RefineGridThreads = uint32(GpuDetail::GroupSize);
	// Stand-ins for what the passes of this graph do not bind (their own copies set the real ones).
	Common.RefineNodesRW = GraphBuilder.CreateUAV(CSRoadGpuMesh_Buffer(GraphBuilder, sizeof(FGpuRefineNode), 1u, TEXT("CSRoad.NoRefineNodes")));
	Common.RefineNodeCountsRW = GraphBuilder.CreateUAV(CSRoadGpuMesh_Buffer(GraphBuilder, sizeof(uint32), 1u, TEXT("CSRoad.NoRefineNodeCounts")));
	Common.RefineLevelsRW = GraphBuilder.CreateUAV(Levels);
	Common.RefineItemStarts = GraphBuilder.CreateSRV(GpuDetail::Zeroed<uint32>(GraphBuilder, 1u, TEXT("CSRoad.NoRefineItemStarts")));
	Common.RefineLayout = GraphBuilder.CreateSRV(GpuDetail::Zeroed<FUintVector2>(GraphBuilder, 1u, TEXT("CSRoad.NoRefineLayout")));
	Common.RefinedLeavesRW = GraphBuilder.CreateUAV(CSRoadGpuMesh_Buffer(GraphBuilder, sizeof(FUintVector4), 1u, TEXT("CSRoad.NoRefinedLeaves")));
	Common.RefinedLeafOffsets = GpuDetail::UploadSRV(GraphBuilder, Mesh.RefinedLeafOffsets, TEXT("CSRoad.RefinedLeafOffsets"));

	if (NumEdges == 0) return Outputs;
	CSRoadGpuMesh_AddPass<FCSRoadCalculateParametersCS>(GraphBuilder, Common, FComputeShaderUtils::GetGroupCount(int32(NumEdges), GpuDetail::GroupSize),
		RDG_EVENT_NAME("CalculateParameters"));
	CSRoadGpuMesh_AddPass<FCSRoadJunctionMatchCS>(GraphBuilder, Common, FComputeShaderUtils::GetGroupCount(int32(NumEdges * 4u), GpuDetail::GroupSize),
		RDG_EVENT_NAME("JunctionMatch"));
	if (Stage == ECSRoadGpuMeshStage::Counts)
	{
		if (bLevels) CSRoadGpuMesh_AddCountPasses(GraphBuilder, Common, Mesh, *Refinement);
		else if (bDepthFirst)
		{
			CSRoadGpuMesh_AddPass<FCSRoadRefineCS>(GraphBuilder, Common, CSRoadGpuMesh_Groups(NumRefine), RDG_EVENT_NAME("RefineCount"));
			CSRoadGpuMesh_AddPass<FCSRoadRefineScanCS>(GraphBuilder, Common, CSRoadGpuMesh_Groups(NumRefine), RDG_EVENT_NAME("RefineScan"));
		}
		return Outputs;
	}
	if (NumInstances == 0) return Outputs;
	FCSRoadMeshParameters Draw = Common;
	if (bLevels)
	{
		// The refinement's midpoints and leaves (written here when this graph draws from it first): the deform reads the midpoints,
		// the index writer copies the leaves.
		FRDGBufferRef Midpoints = nullptr;
		FRDGBufferRef Leaves = nullptr;
		// CSRoadGpuMesh_CanDraw held above.
		if (!CSRoadGpuMesh_Refined(GraphBuilder, Common, *Refinement, Midpoints, Leaves)) return Outputs;
		Draw.RefinedVerticesRW = GraphBuilder.CreateUAV(Midpoints);
		Draw.RefinedLeavesRW = GraphBuilder.CreateUAV(Leaves);
		Draw.RefineMode = 2u;
	}
	else if (bDepthFirst)
	{
		CSRoadGpuMesh_AddPass<FCSRoadRefineCS>(GraphBuilder, Common, CSRoadGpuMesh_Groups(NumRefine), RDG_EVENT_NAME("RefineCount"));
		CSRoadGpuMesh_AddPass<FCSRoadRefineScanCS>(GraphBuilder, Common, CSRoadGpuMesh_Groups(NumRefine), RDG_EVENT_NAME("RefineScan"));
		FCSRoadMeshParameters Emit = Common;
		Emit.RefineMode = 1u;
		CSRoadGpuMesh_AddPass<FCSRoadRefineCS>(GraphBuilder, Emit, CSRoadGpuMesh_Groups(NumRefine), RDG_EVENT_NAME("RefineEmit"));
	}
	CSRoadGpuMesh_AddPass<FCSRoadDeformVerticesCS>(GraphBuilder, Draw, CSRoadGpuMesh_Groups(NumInstances), RDG_EVENT_NAME("DeformVertices"));
	// The tests' output (DebugVertices) has only the refined instances' indices: none to write here when the depth-first emit wrote them.
	if (!bDebug || bLevels) CSRoadGpuMesh_AddPass<FCSRoadWriteIndicesCS>(GraphBuilder, Draw, CSRoadGpuMesh_Groups(NumInstances), RDG_EVENT_NAME("WriteIndices"));
	return Outputs;
}

}

bool RunGraphBlocking(TFunctionRef<TArray<FRDGBufferRef>(FRDGBuilder&)> Record, const TArray<TPair<void*, uint32>>& Targets)
{
	bool bRead = false;
	ENQUEUE_RENDER_COMMAND(CSRoadGpuMeshBlocking)([&Record, &Targets, &bRead](FRHICommandListImmediate& RHICmdList)
	{
		TArray<TUniquePtr<FRHIGPUBufferReadback>> Readbacks;
		{
			FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadGpuMeshBlocking"));
			const TArray<FRDGBufferRef> Buffers = Record(GraphBuilder);
			check(Buffers.Num() == Targets.Num());
			for (int32 I = 0; I < Buffers.Num(); I++)
			{
				Readbacks.Add(MakeUnique<FRHIGPUBufferReadback>(TEXT("CSRoad.Readback")));
				if (Targets[I].Value > 0) AddEnqueueCopyPass(GraphBuilder, Readbacks.Last().Get(), Buffers[I], Targets[I].Value);
			}
			GraphBuilder.Execute();
		}
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		bRead = true;
		for (int32 I = 0; I < Readbacks.Num(); I++)
		{
			if (Targets[I].Value == 0) continue;
			const void* Data = Readbacks[I]->IsReady() ? Readbacks[I]->Lock(Targets[I].Value) : nullptr;
			if (!Data)
			{
				bRead = false;
				continue;
			}
			FMemory::Memcpy(Targets[I].Key, Data, Targets[I].Value);
			Readbacks[I]->Unlock();
		}
	});
	// Counted (UCSMesh::GetBlockingFlushCount), as every wait for the render thread is.
	UCSMesh::CountedBlockingFlush();
	return bRead;
}

const FCompositionMesh& FCompositionMeshCache::Get(FAssets& Assets, const FComposition& Composition)
{
	if (const TUniquePtr<FCompositionMesh>* Known = Meshes.Find(&Composition)) return **Known;
	TUniquePtr<FCompositionMesh>& Mesh = Meshes.Add(&Composition, MakeUnique<FCompositionMesh>());
	GenerateCompositionMesh(Assets, Composition, *Mesh);
	return *Mesh;
}

const TSharedPtr<FGpuCompositionPool>& FCompositionMeshCache::GetPool()
{
	if (!Pool) Pool = MakeShared<FGpuCompositionPool>();
	return Pool;
}

const FResidentComposition& FCompositionMeshCache::Resident(FAssets& Assets, const FComposition& Composition)
{
	if (const TUniquePtr<FResidentComposition>* Known = ResidentOf.Find(&Composition)) return **Known;
	const FCompositionMesh& Mesh = Get(Assets, Composition);
	if (!Pending)
	{
		Pending = MakeUnique<FCompositionUpload>();
		Pending->FirstVertex = NumVertices;
		Pending->FirstIndex = NumIndices;
		Pending->FirstRefineTriangle = NumRefineTriangles;
	}
	FCompositionUpload& Upload = *Pending;
	FResidentComposition& Out = *ResidentOf.Add(&Composition, MakeUnique<FResidentComposition>());
	// As BuildInstances copies a composition into an input of its own: whole triangles; each triangle's material by the material groups in
	// order (the last that covers it), none for one no group covers; a node composition's base triangles group by group in index order, an
	// edge's defining direction that of the first triangle of the group that uses it. A code where that copy has a slot, a node composition's
	// base triangles whether or not a subset refines it.
	FGpuMeshRange& Range = Out.Range;
	Range.VertexOffset = NumVertices;
	Range.VertexCount = uint32(Mesh.Vertices.Num());
	Range.IndexOffset = NumIndices;
	Range.IndexCount = uint32(Mesh.Indices.Num() / 3 * 3);
	Range.RefineOffset = NumRefineTriangles;
	Upload.Vertices.Append(Mesh.Vertices);
	Upload.Indices.Reserve(Upload.Indices.Num() + int32(Range.IndexCount));
	for (int32 I = 0; I < int32(Range.IndexCount); I++) Upload.Indices.Add(uint32(Mesh.Indices[I]));
	const int32 FirstTriangle = Upload.TriangleAtlases.Num();
	Upload.TriangleAtlases.AddUninitialized(int32(Range.IndexCount / 3));
	for (int32 Triangle = FirstTriangle; Triangle < Upload.TriangleAtlases.Num(); Triangle++) Upload.TriangleAtlases[Triangle] = NoAtlas;
	const bool bNode = (Composition.Data.m_Flags.m_General & CompositionFlags_General_Node) != 0;
	const int32 FirstRefine = Upload.RefineTriangles.Num();
	for (const MeshMaterial& Material : Mesh.Materials)
	{
		const uint32* Known = CodeOfAtlas.Find(Material.m_MaterialIndex);
		const uint32 Code = Known ? *Known : CodeOfAtlas.Add(Material.m_MaterialIndex, uint32(CodeOfAtlas.Num()));
		if (!Out.Atlases.Contains(Material.m_MaterialIndex))
		{
			Out.Atlases.Add(Material.m_MaterialIndex);
			Out.Codes.Add(Code);
		}
		const int32 End = FMath::Min(int32(Range.IndexCount), Material.m_StartIndex + Material.m_IndexCount) / 3;
		for (int32 Triangle = Material.m_StartIndex / 3; Triangle < End; Triangle++) Upload.TriangleAtlases[FirstTriangle + Triangle] = Code;
		if (!bNode) continue;
		TMap<uint64, bool> FirstForward;
		for (int32 Triangle = Material.m_StartIndex / 3; Triangle < End; Triangle++)
		{
			FGpuRefineTriangle& Refine = Upload.RefineTriangles.AddDefaulted_GetRef();
			const uint32 Corners[3] = { uint32(Mesh.Indices[Triangle * 3]), uint32(Mesh.Indices[Triangle * 3 + 1]), uint32(Mesh.Indices[Triangle * 3 + 2]) };
			Refine.A = Corners[0];
			Refine.B = Corners[1];
			Refine.C = Corners[2];
			Refine.Flags = Code;
			for (int32 Edge = 0; Edge < 3; Edge++)
			{
				const uint32 U = Corners[Edge];
				const uint32 V = Corners[(Edge + 1) % 3];
				const uint64 Key = (uint64(FMath::Min(U, V)) << 32) | uint64(FMath::Max(U, V));
				const bool bForward = U < V;
				const bool* First = FirstForward.Find(Key);
				if (!First) FirstForward.Add(Key, bForward);
				else if (*First != bForward) Refine.Flags |= 1u << (29 + Edge);
			}
		}
	}
	Range.RefineCount = uint32(Upload.RefineTriangles.Num() - FirstRefine);
	NumVertices += Range.VertexCount;
	NumIndices += Range.IndexCount;
	NumRefineTriangles += Range.RefineCount;
	return Out;
}

void FCompositionMeshCache::Flush()
{
	if (!Pending) return;
	ENQUEUE_RENDER_COMMAND(CSRoadCompositionUpload)([Pool = GetPool(), Upload = MoveTemp(*Pending)](FRHICommandListImmediate&) mutable
	{
		Pool->Pending.Add(MoveTemp(Upload));
	});
	Pending.Reset();
}

bool FGpuRoadMeshInput::Build(const FGraph& Graph, FAssets& Assets, FString& OutError, bool bRefine)
{
	// Edge, start node and end node of every road, in road order (RoadRenderer.BuildSteps).
	TArray<FGpuInstanceRef> All;
	All.Reserve(Graph.Roads.Num() * 3);
	for (int32 Road = 0; Road < Graph.Roads.Num(); Road++) for (int32 Kind = 0; Kind < 3; Kind++) All.Add({ Road, Kind });
	return BuildInstances(Graph, Assets, All, {}, nullptr, OutError, bRefine);
}

bool FGpuRoadMeshInput::BuildSubset(const FGraph& Graph, FAssets& Assets, const TArray<FGpuInstanceRef>& Drawn, const TArray<FGpuInstanceRef>& Context, FCompositionMeshCache* Cache,
	FString& OutError, bool bRefine)
{
	return BuildInstances(Graph, Assets, Drawn, Context, Cache, OutError, bRefine);
}

bool FGpuRoadMeshInput::BuildResident(const FGraph& Graph, FAssets& Assets, const TArray<FGpuInstanceRef>& Drawn, const TArray<FGpuInstanceRef>& Context, FCompositionMeshCache& Cache,
	FString& OutError, bool bRefine)
{
	return BuildInstances(Graph, Assets, Drawn, Context, &Cache, OutError, bRefine, true);
}

bool FGpuRoadMeshInput::BuildInstances(const FGraph& Graph, FAssets& Assets, const TArray<FGpuInstanceRef>& Drawn, const TArray<FGpuInstanceRef>& Context, FCompositionMeshCache* Cache,
	FString& OutError, bool bRefine, bool bResident)
{
	check(Cache || !bResident);
	Vertices.Reset();
	Indices.Reset();
	TriangleMaterials.Reset();
	MaterialSlots.Reset();
	RefineTriangles.Reset();
	RefineInstances.Reset();
	RefinedLeafOffsets.Reset();
	Refinement.Reset();
	Pool.Reset();
	AtlasSlots.Reset();
	NumRefineItems = 0;
	bRefinementApplied = false;
	NumMidpoints = 0;
	NumUnconverged = 0;
	MostUnconvergedInstance = INDEX_NONE;
	MostUnconverged = 0;
	NumRefineRecounts = 0;
	Meshes.SetNumZeroed(Graph.Compositions.Num());
	auto CompositionOf = [&Graph](const FGpuInstanceRef& Ref)
	{
		const Composition& Compositions = Graph.CompositionData[Graph.Roads[Ref.Road].Entity];
		return Ref.Kind == 0 ? Compositions.m_Edge : Ref.Kind == 1 ? Compositions.m_StartNode : Compositions.m_EndNode;
	};
	TBitArray<> Used(false, Graph.Compositions.Num());
	for (const TArray<FGpuInstanceRef>* List : { &Drawn, &Context })
	{
		for (const FGpuInstanceRef& Ref : *List)
		{
			if (!Graph.Roads.IsValidIndex(Ref.Road) || Ref.Kind < 0 || Ref.Kind > 2)
			{
				OutError = FString::Printf(TEXT("No mesh instance %d of road %d"), Ref.Kind, Ref.Road);
				return false;
			}
			Used[CompositionOf(Ref)] = true;
		}
	}
	// The compositions the instances draw, in composition order: it numbers the material slots.
	TMap<int32, int32> SlotOfAtlas;
	// CityEditGpu B2: drawn from the pool, the slot of each of its atlas codes (INDEX_NONE: none here).
	TArray<int32> SlotOfCode;
	for (int32 Index = 1; Index < Graph.Compositions.Num(); Index++)
	{
		if (!Used[Index]) continue;
		if (bResident)
		{
			// Its range in the pool, and its materials numbered as the copy below numbers them: an atlas's slot at its first appearance.
			const FResidentComposition& Resident = Cache->Resident(Assets, *Graph.Compositions[Index]);
			FGpuMeshRange& Range = Meshes[Index];
			Range = Resident.Range;
			if (!bRefine || (Graph.Compositions[Index]->Data.m_Flags.m_General & CompositionFlags_General_Node) == 0) Range.RefineCount = 0;
			for (int32 K = 0; K < Resident.Atlases.Num(); K++)
			{
				const int32 Atlas = Resident.Atlases[K];
				int32* Slot = SlotOfAtlas.Find(Atlas);
				if (!Slot)
				{
					Slot = &SlotOfAtlas.Add(Atlas, MaterialSlots.Num());
					MaterialSlots.Add(Assets.Atlases().IsValidIndex(Atlas) ? Assets.Atlases()[Atlas] : FString());
				}
				const int32 Code = int32(Resident.Codes[K]);
				if (SlotOfCode.Num() <= Code)
				{
					const int32 Grown = SlotOfCode.Num();
					SlotOfCode.SetNumUninitialized(Code + 1);
					for (int32 I = Grown; I < SlotOfCode.Num(); I++) SlotOfCode[I] = INDEX_NONE;
				}
				SlotOfCode[Code] = *Slot;
			}
			continue;
		}
		FCompositionMesh Generated;
		if (!Cache) GenerateCompositionMesh(Assets, *Graph.Compositions[Index], Generated);
		const FCompositionMesh& Mesh = Cache ? Cache->Get(Assets, *Graph.Compositions[Index]) : Generated;
		FGpuMeshRange& Range = Meshes[Index];
		Range.VertexOffset = uint32(Vertices.Num());
		Range.VertexCount = uint32(Mesh.Vertices.Num());
		Range.IndexOffset = uint32(Indices.Num());
		Range.IndexCount = uint32(Mesh.Indices.Num() / 3 * 3);
		Vertices.Append(Mesh.Vertices);
		for (int32 I = 0; I < int32(Range.IndexCount); I++) Indices.Add(uint32(Mesh.Indices[I]));
		const int32 FirstTriangle = TriangleMaterials.AddZeroed(int32(Range.IndexCount / 3));
		const bool bRefined = bRefine && (Graph.Compositions[Index]->Data.m_Flags.m_General & CompositionFlags_General_Node) != 0;
		Range.RefineOffset = uint32(RefineTriangles.Num());
		for (const MeshMaterial& Material : Mesh.Materials)
		{
			int32* Slot = SlotOfAtlas.Find(Material.m_MaterialIndex);
			if (!Slot)
			{
				Slot = &SlotOfAtlas.Add(Material.m_MaterialIndex, MaterialSlots.Num());
				MaterialSlots.Add(Assets.Atlases().IsValidIndex(Material.m_MaterialIndex) ? Assets.Atlases()[Material.m_MaterialIndex] : FString());
			}
			const int32 End = FMath::Min(int32(Range.IndexCount), Material.m_StartIndex + Material.m_IndexCount) / 3;
			for (int32 Triangle = Material.m_StartIndex / 3; Triangle < End; Triangle++) TriangleMaterials[FirstTriangle + Triangle] = uint32(*Slot);
			if (!bRefined) continue;
			// Refine works per material group, triangle by triangle; an edge's defining direction is
			// the one of the first triangle of the group that uses it (the first Midpoint call).
			TMap<uint64, bool> FirstForward;
			for (int32 Triangle = Material.m_StartIndex / 3; Triangle < End; Triangle++)
			{
				FGpuRefineTriangle& Refine = RefineTriangles.AddDefaulted_GetRef();
				const uint32 Corners[3] = { uint32(Mesh.Indices[Triangle * 3]), uint32(Mesh.Indices[Triangle * 3 + 1]), uint32(Mesh.Indices[Triangle * 3 + 2]) };
				Refine.A = Corners[0];
				Refine.B = Corners[1];
				Refine.C = Corners[2];
				Refine.Flags = uint32(*Slot);
				for (int32 Edge = 0; Edge < 3; Edge++)
				{
					const uint32 U = Corners[Edge];
					const uint32 V = Corners[(Edge + 1) % 3];
					const uint64 Key = (uint64(FMath::Min(U, V)) << 32) | uint64(FMath::Max(U, V));
					const bool bForward = U < V;
					const bool* First = FirstForward.Find(Key);
					if (!First) FirstForward.Add(Key, bForward);
					else if (*First != bForward) Refine.Flags |= 1u << (29 + Edge);
				}
			}
		}
		Range.RefineCount = uint32(RefineTriangles.Num()) - Range.RefineOffset;
	}
	// CityEditGpu B2: the codes this input meets to its slots (one at least: a code past them, or an input with no material at all, is slot 0),
	// and what the pool did not hold yet on its way, ahead of the graphs that draw this.
	if (bResident)
	{
		Pool = Cache->GetPool();
		AtlasSlots.SetNumZeroed(FMath::Max(SlotOfCode.Num(), 1));
		for (int32 Code = 0; Code < SlotOfCode.Num(); Code++) AtlasSlots[Code] = SlotOfCode[Code] == INDEX_NONE ? 0u : uint32(SlotOfCode[Code]);
		Cache->Flush();
	}

	RoadOfEntity.Init(-1, Graph.NumEntities());
	for (int32 Road = 0; Road < Graph.Roads.Num(); Road++) RoadOfEntity[Graph.Roads[Road].Entity] = Road;

	// Drawn instances first, so the draw counters cover exactly them; the bounds hold only those.
	InstanceOfSlot.Init(INDEX_NONE, Graph.Roads.Num() * 3);
	Instances.Reset(Drawn.Num() + Context.Num());
	FBox Unity(ForceInit);
	float MaxHalfWidth = 0.0f;
	float MinHeight = 0.0f;
	float MaxHeight = 0.0f;
	TBitArray<> Bounded(false, Graph.Roads.Num());
	for (const TArray<FGpuInstanceRef>* List : { &Drawn, &Context })
	{
		const bool bDrawn = List == &Drawn;
		for (const FGpuInstanceRef& Ref : *List)
		{
			if (InstanceOfSlot[Ref.Slot()] != INDEX_NONE)
			{
				OutError = FString::Printf(TEXT("Mesh instance %d of road %d is listed twice"), Ref.Kind, Ref.Road);
				return false;
			}
			const int32 MeshIndex = CompositionOf(Ref);
			FGpuMeshInstance& Instance = Instances.AddDefaulted_GetRef();
			Instance.Mesh = uint32(MeshIndex);
			Instance.Parameters = uint32(Ref.Slot());
			Instance.JunctionSlot = Ref.Kind == 0 ? FGpuMeshInstance::NoJunction : Instance.Parameters;
			if (Meshes[MeshIndex].RefineCount > 0)
			{
				Instance.RefineItemOffset = NumRefineItems;
				NumRefineItems += Meshes[MeshIndex].RefineCount;
				RefineInstances.Add(uint32(Instances.Num() - 1));
			}
			InstanceOfSlot[Ref.Slot()] = Instances.Num() - 1;
			if (!bDrawn) continue;
			const NetCompositionData& Data = Graph.Compositions[MeshIndex]->Data;
			MaxHalfWidth = FMath::Max(MaxHalfWidth, Data.m_Width * 0.5f);
			MinHeight = FMath::Min(MinHeight, Data.m_HeightRange.min);
			MaxHeight = FMath::Max(MaxHeight, Data.m_HeightRange.max);
			if (Bounded[Ref.Road]) continue;
			Bounded[Ref.Road] = true;
			const Bezier4x3& Curve = Graph.CurveData[Graph.Roads[Ref.Road].Entity].m_Bezier;
			for (const float3& P : { Curve.a, Curve.b, Curve.c, Curve.d }) Unity += FVector(P.x, P.y, P.z);
		}
	}
	NumDrawnInstances = uint32(Drawn.Num());
	// The refinement the count graph fills (level by level), its own: a copy made before keeps the one it had.
	if (RefineInstances.Num() > 0)
	{
		Refinement = MakeShared<FGpuRefinement>();
		Refinement->NumRefineInstances = uint32(RefineInstances.Num());
		Refinement->NumRefineItems = NumRefineItems;
	}
	// Nodes widen past the curves by about a road width; terrain-following vertices may drop to the
	// ground under elevated roads. Refinement only adds points on the same curves.
	Bounds = FBox(ForceInit);
	if (Unity.IsValid)
	{
		const double Margin = double(MaxHalfWidth) * 2.0 + 2.0;
		Unity.Min += FVector(-Margin, double(MinHeight) - 100.0, -Margin);
		Unity.Max += FVector(Margin, double(MaxHeight) + 10.0, Margin);
		Bounds += FVector(Unity.Min.X, -Unity.Min.Z, Unity.Min.Y) * 100.0;
		Bounds += FVector(Unity.Max.X, -Unity.Max.Z, Unity.Max.Y) * 100.0;
	}
	return Layout(OutError);
}

bool FGpuRoadMeshInput::ApplyTotals(const TArray<FUintVector4>& Totals, FString& OutError)
{
	if (Totals.Num() != RefineInstances.Num())
	{
		OutError = FString::Printf(TEXT("%d refinement totals for %d refined instances"), Totals.Num(), RefineInstances.Num());
		return false;
	}
	uint64 Midpoints = 0;
	uint64 Leaves = 0;
	NumUnconverged = 0;
	MostUnconvergedInstance = INDEX_NONE;
	MostUnconverged = 0;
	RefinedLeafOffsets.Init(0u, Instances.Num());
	for (int32 I = 0; I < Totals.Num(); I++)
	{
		FGpuMeshInstance& Instance = Instances[RefineInstances[I]];
		Instance.RefinedTriangleCount = Totals[I].X;
		Instance.RefinedVertexCount = Totals[I].Y;
		Instance.RefinedVertexOffset = uint32(FMath::Min(Midpoints, uint64(MAX_uint32)));
		RefinedLeafOffsets[RefineInstances[I]] = uint32(FMath::Min(Leaves, uint64(MAX_uint32)));
		Midpoints += Totals[I].Y;
		Leaves += Totals[I].X;
		NumUnconverged += Totals[I].Z;
		if (Totals[I].Z <= MostUnconverged) continue;
		MostUnconverged = Totals[I].Z;
		MostUnconvergedInstance = int32(RefineInstances[I]);
	}
	if (Midpoints > uint64(MAX_int32) || Leaves > uint64(MAX_int32))
	{
		OutError = FString::Printf(TEXT("Refinement made %llu midpoints and %llu leaves"), Midpoints, Leaves);
		return false;
	}
	NumMidpoints = uint32(Midpoints);
	bRefinementApplied = true;
	return Layout(OutError);
}

bool FGpuRoadMeshInput::ApplyRefinement(const TArray<FUintVector4>& Totals, FString& OutError)
{
	if (CSRoadGpuMesh_RoomRanOut(Totals))
	{
		OutError = TEXT("The road node mesh refinement counts ran out of room");
		return false;
	}
	if (!ApplyTotals(Totals, OutError)) return false;
	// The refinement its count graph kept is laid out as this input lays out its refined instances.
	if (Refinement && !bLegacyRefine) CSRoadGpuMesh_LayOut(*Refinement, *this);
	return true;
}

bool FGpuRoadMeshInput::ApplyRefinementFrom(const FGpuRoadMeshInput& Counted, FString& OutError)
{
	if (!Counted.bRefinementApplied)
	{
		OutError = TEXT("The counted mesh input has no refinement");
		return false;
	}
	// CityEditGpu B2: the leaves keep the counted input's materials, atlas codes of its pool or slots of its own: this input maps them only when
	// they are codes of its pool.
	if (RefineInstances.Num() > 0 && Pool != Counted.Pool)
	{
		OutError = TEXT("A mesh input and the input its refinement was counted on draw from different composition pools (or one from none)");
		return false;
	}
	TArray<FUintVector4> Totals;
	TArray<int32> Sources;
	Totals.SetNumZeroed(RefineInstances.Num());
	Sources.SetNumUninitialized(RefineInstances.Num());
	for (int32 I = 0; I < RefineInstances.Num(); I++)
	{
		const int32 Slot = int32(Instances[RefineInstances[I]].Parameters);
		const int32 Source = Counted.InstanceOfSlot.IsValidIndex(Slot) ? Counted.InstanceOfSlot[Slot] : INDEX_NONE;
		if (Source == INDEX_NONE)
		{
			OutError = FString::Printf(TEXT("Mesh instance slot %d was not counted"), Slot);
			return false;
		}
		const FGpuMeshInstance& From = Counted.Instances[Source];
		Totals[I] = FUintVector4(From.RefinedTriangleCount, From.RefinedVertexCount, 0u, 0u);
		Sources[I] = Source;
	}
	if (!ApplyTotals(Totals, OutError)) return false;
	bLegacyRefine = bLegacyRefine || Counted.bLegacyRefine;
	// Drawn from Counted's refinement, its midpoints and leaves where Counted laid out each source instance: the round's tiles share one.
	// One that refines depth first does so in each graph, on its own layout.
	if (bLegacyRefine || !Counted.Refinement || !Counted.Refinement->bLaidOut) return true;
	for (int32 I = 0; I < RefineInstances.Num(); I++)
	{
		Instances[RefineInstances[I]].RefinedVertexOffset = Counted.Instances[Sources[I]].RefinedVertexOffset;
		RefinedLeafOffsets[RefineInstances[I]] = Counted.RefinedLeafOffsets[Sources[I]];
	}
	Refinement = Counted.Refinement;
	return true;
}

bool FGpuRoadMeshInput::Layout(FString& OutError)
{
	uint64 VertexCount = 0;
	uint64 IndexCount = 0;
	uint64 DrawnVertexCount = 0;
	uint64 DrawnIndexCount = 0;
	for (int32 I = 0; I < Instances.Num(); I++)
	{
		if (uint32(I) == NumDrawnInstances)
		{
			DrawnVertexCount = VertexCount;
			DrawnIndexCount = IndexCount;
		}
		FGpuMeshInstance& Instance = Instances[I];
		const FGpuMeshRange& Range = Meshes[Instance.Mesh];
		Instance.VertexOffset = uint32(FMath::Min(VertexCount, uint64(MAX_uint32)));
		Instance.IndexOffset = uint32(FMath::Min(IndexCount, uint64(MAX_uint32)));
		VertexCount += uint64(Range.VertexCount) + Instance.RefinedVertexCount;
		IndexCount += Instance.RefinedTriangleCount > 0 ? uint64(Instance.RefinedTriangleCount) * 3u : uint64(Range.IndexCount);
	}
	if (NumDrawnInstances >= uint32(Instances.Num()))
	{
		DrawnVertexCount = VertexCount;
		DrawnIndexCount = IndexCount;
	}
	if (VertexCount > uint64(MAX_int32) || IndexCount > uint64(MAX_int32))
	{
		OutError = FString::Printf(TEXT("The road mesh needs %llu vertices / %llu indices"), VertexCount, IndexCount);
		return false;
	}
	NumVertices = uint32(VertexCount);
	NumIndices = uint32(IndexCount);
	NumDrawnVertices = uint32(DrawnVertexCount);
	NumDrawnIndices = uint32(DrawnIndexCount);
	return true;
}

void AddRoadMeshPasses(FRDGBuilder& GraphBuilder, const FGpuGeometryOutput& Geometry, const FGpuRoadMeshInput& Mesh, const FGpuRoadMeshTarget& Target)
{
	CSRoadGpuMesh_AddPasses(GraphBuilder, Geometry, Mesh, Target, ECSRoadGpuMeshStage::Build);
}

bool RunRefineCountsBlocking(const FGpuGeometryInput& Geometry, FGpuRoadMeshInput& Mesh, FString& OutError, FGpuGeometryResult* OutGeometry, FPooledGeometry* Shared)
{
	const bool bCounts = Mesh.NeedsRefinementCounts();
	if (!bCounts && !OutGeometry) return true;
	// Its own refinement: a copy of the input made before keeps the one it had.
	if (bCounts && Mesh.Refinement)
	{
		const TSharedPtr<FGpuRefinement> Fresh = MakeShared<FGpuRefinement>();
		Fresh->NumRefineInstances = Mesh.Refinement->NumRefineInstances;
		Fresh->NumRefineItems = Mesh.Refinement->NumRefineItems;
		Mesh.Refinement = Fresh;
	}
	TArray<FUintVector4> Totals;
	Totals.SetNumZeroed(Mesh.RefineInstances.Num());
	TArray<TPair<void*, uint32>> Targets;
	if (bCounts) Targets.Add({ Totals.GetData(), uint32(Totals.Num() * sizeof(FUintVector4)) });
	if (OutGeometry)
	{
		const uint32 NumEntities = Geometry.NumEntities;
		OutGeometry->Nodes.Reset();
		OutGeometry->Edges.SetNumZeroed(NumEntities);
		OutGeometry->StartNodes.SetNumZeroed(NumEntities);
		OutGeometry->EndNodes.SetNumZeroed(NumEntities);
		Targets.Add({ OutGeometry->Edges.GetData(), NumEntities * uint32(sizeof(EdgeGeometry)) });
		Targets.Add({ OutGeometry->StartNodes.GetData(), NumEntities * uint32(sizeof(EdgeNodeGeometry)) });
		Targets.Add({ OutGeometry->EndNodes.GetData(), NumEntities * uint32(sizeof(EdgeNodeGeometry)) });
	}
	const bool bRead = RunGraphBlocking([&Geometry, &Mesh, bCounts, OutGeometry, Shared](FRDGBuilder& GraphBuilder)
	{
		const bool bReuse = Shared && Shared->IsValid();
		const FGpuGeometryOutput GeometryOut = bReuse ? Shared->Register(GraphBuilder) : AddGeometryPasses(GraphBuilder, Geometry);
		if (Shared && !bReuse) Shared->Extract(GraphBuilder, GeometryOut);
		TArray<FRDGBufferRef> Buffers;
		if (bCounts) Buffers.Add(CSRoadGpuMesh_AddPasses(GraphBuilder, GeometryOut, Mesh, FGpuRoadMeshTarget(), ECSRoadGpuMeshStage::Counts).RefineTotals);
		if (OutGeometry) Buffers.Append({ GeometryOut.EdgeGeometry, GeometryOut.StartNodeGeometry, GeometryOut.EndNodeGeometry });
		return Buffers;
	}, Targets);
	if (!bRead)
	{
		OutError = TEXT("The GPU refinement count readback did not complete");
		return false;
	}
	// The room ran out: counted again with more, on the geometry the first graph kept (or made again).
	while (bCounts && CSRoadGpuMesh_RoomRanOut(Totals))
	{
		if (!Mesh.Refinement || !CSRoadGpuMesh_GrowRoom(*Mesh.Refinement, Totals, OutError)) return false;
		Mesh.NumRefineRecounts++;
		const bool bRecounted = RunGraphBlocking([&Geometry, &Mesh, Shared](FRDGBuilder& GraphBuilder)
		{
			const FGpuGeometryOutput GeometryOut = Shared && Shared->IsValid() ? Shared->Register(GraphBuilder) : AddGeometryPasses(GraphBuilder, Geometry);
			return TArray<FRDGBufferRef>{ CSRoadGpuMesh_AddPasses(GraphBuilder, GeometryOut, Mesh, FGpuRoadMeshTarget(), ECSRoadGpuMeshStage::Counts).RefineTotals };
		}, { { Totals.GetData(), uint32(Totals.Num() * sizeof(FUintVector4)) } });
		if (!bRecounted)
		{
			OutError = TEXT("The GPU refinement count readback did not complete");
			return false;
		}
	}
	if (bCounts) CSRoadGpuMesh_NoteSplits(Mesh, Totals);
	return !bCounts || Mesh.ApplyRefinement(Totals, OutError);
}

struct FRefineCountsReadback::FShared
{
	FGpuGeometryInput Geometry;
	FGpuRoadMeshInput Mesh;
	TSharedPtr<const void> KeepAlive;
	bool bCounts = false;
	TArray<FUintVector4> Totals;
	FGpuGeometryResult Result;
	FPooledGeometry Kept;
	// CityEditGpu B1 (FRefineCountsExtra): whether the tables come back; the caller's passes, and their copies.
	bool bTables = true;
	TFunction<TArray<FRDGBufferRef>(FRDGBuilder&, const FGpuGeometryOutput&)> AddPasses;
	TArray<TArray<uint32>> Extra;
	// Where each copy lands and its bytes, as RunGraphBlocking's Targets; their readbacks.
	TArray<TPair<void*, uint32>> Targets;
	TArray<FRHIGPUBufferReadback*> Readbacks;
	// 0: on its way, 1: landed, 2: could not be read.
	std::atomic<int32> State { 0 };
	std::atomic<bool> bLooking { false };
	// CityEditGpu B8: the counts again, with more room, on their way (render thread); why it could not be read (State 2).
	FRHIGPUBufferReadback* Recount = nullptr;
	FString Error;

	~FShared()
	{
		if (Recount) Readbacks.Add(Recount);
		if (Readbacks.Num() == 0) return;
		// On the render thread, after any command that still reads them.
		ENQUEUE_RENDER_COMMAND(CSRoadRefineCountsRelease)([Readbacks = MoveTemp(Readbacks)](FRHICommandListImmediate&) { for (FRHIGPUBufferReadback* Readback : Readbacks) delete Readback; });
	}
};

FRefineCountsReadback::FRefineCountsReadback(FGpuGeometryInput&& Geometry, FGpuRoadMeshInput&& Mesh, TSharedPtr<const void> KeepAlive, FRefineCountsExtra&& Extra)
	: Shared(MakeShared<FShared, ESPMode::ThreadSafe>())
{
	FShared& Out = *Shared;
	Out.Geometry = MoveTemp(Geometry);
	Out.Mesh = MoveTemp(Mesh);
	Out.KeepAlive = MoveTemp(KeepAlive);
	Out.bTables = Extra.bTables;
	Out.AddPasses = MoveTemp(Extra.AddPasses);
	// As RunRefineCountsBlocking: the counts, then the edge and node tables (unless left out), then the caller's buffers.
	Out.bCounts = Out.Mesh.NeedsRefinementCounts();
	if (Out.bCounts)
	{
		Out.Totals.SetNumZeroed(Out.Mesh.RefineInstances.Num());
		Out.Targets.Add({ Out.Totals.GetData(), uint32(Out.Totals.Num() * sizeof(FUintVector4)) });
	}
	if (Out.bTables)
	{
		const uint32 NumEntities = Out.Geometry.NumEntities;
		Out.Result.Edges.SetNumZeroed(NumEntities);
		Out.Result.StartNodes.SetNumZeroed(NumEntities);
		Out.Result.EndNodes.SetNumZeroed(NumEntities);
		Out.Targets.Add({ Out.Result.Edges.GetData(), NumEntities * uint32(sizeof(EdgeGeometry)) });
		Out.Targets.Add({ Out.Result.StartNodes.GetData(), NumEntities * uint32(sizeof(EdgeNodeGeometry)) });
		Out.Targets.Add({ Out.Result.EndNodes.GetData(), NumEntities * uint32(sizeof(EdgeNodeGeometry)) });
	}
	// Sized before any target points into them.
	Out.Extra.SetNum(Out.AddPasses ? Extra.Words.Num() : 0);
	for (int32 I = 0; I < Out.Extra.Num(); I++)
	{
		Out.Extra[I].SetNumZeroed(int32(Extra.Words[I]));
		Out.Targets.Add({ Out.Extra[I].GetData(), Extra.Words[I] * uint32(sizeof(uint32)) });
	}
	ENQUEUE_RENDER_COMMAND(CSRoadRefineCountsAsync)([Shared = Shared](FRHICommandListImmediate& RHICmdList)
	{
		FShared& State = *Shared;
		{
			FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadRefineCountsAsync"));
			const FGpuGeometryOutput GeometryOut = AddGeometryPasses(GraphBuilder, State.Geometry);
			State.Kept.Extract(GraphBuilder, GeometryOut);
			TArray<FRDGBufferRef> Buffers;
			if (State.bCounts) Buffers.Add(CSRoadGpuMesh_AddPasses(GraphBuilder, GeometryOut, State.Mesh, FGpuRoadMeshTarget(), ECSRoadGpuMeshStage::Counts).RefineTotals);
			if (State.bTables) Buffers.Append({ GeometryOut.EdgeGeometry, GeometryOut.StartNodeGeometry, GeometryOut.EndNodeGeometry });
			if (State.AddPasses) Buffers.Append(State.AddPasses(GraphBuilder, GeometryOut));
			check(Buffers.Num() == State.Targets.Num());
			for (int32 I = 0; I < Buffers.Num(); I++)
			{
				State.Readbacks.Add(new FRHIGPUBufferReadback(TEXT("CSRoad.RefineCountsReadback")));
				if (State.Targets[I].Value > 0) AddEnqueueCopyPass(GraphBuilder, State.Readbacks.Last(), Buffers[I], State.Targets[I].Value);
			}
			GraphBuilder.Execute();
		}
		// The graph has its own copy of the inputs now; what the caller's passes held goes with them.
		State.KeepAlive.Reset();
		State.AddPasses.Reset();
	});
}

FRefineCountsReadback::~FRefineCountsReadback() = default;

bool FRefineCountsReadback::Poll()
{
	if (Shared->State.load(std::memory_order_acquire) != 0) return true;
	if (Shared->bLooking.exchange(true)) return false;
	ENQUEUE_RENDER_COMMAND(CSRoadRefineCountsPoll)([Shared = Shared](FRHICommandListImmediate& RHICmdList)
	{
		FShared& State = *Shared;
		State.bLooking.store(false);
		if (State.State.load(std::memory_order_relaxed) != 0) return;
		const uint32 TotalBytes = uint32(State.Totals.Num() * sizeof(FUintVector4));
		if (State.Recount)
		{
			// A recount's totals, the rest landed with the first round trip.
			if (!State.Recount->IsReady()) return;
			const void* Data = State.Recount->Lock(TotalBytes);
			if (!Data)
			{
				State.State.store(2, std::memory_order_release);
				return;
			}
			FMemory::Memcpy(State.Totals.GetData(), Data, TotalBytes);
			State.Recount->Unlock();
			delete State.Recount;
			State.Recount = nullptr;
		}
		else
		{
			for (int32 I = 0; I < State.Readbacks.Num(); I++) if (State.Targets[I].Value > 0 && !State.Readbacks[I]->IsReady()) return;
			for (int32 I = 0; I < State.Readbacks.Num(); I++)
			{
				if (State.Targets[I].Value == 0) continue;
				const void* Data = State.Readbacks[I]->Lock(State.Targets[I].Value);
				if (!Data)
				{
					State.State.store(2, std::memory_order_release);
					return;
				}
				FMemory::Memcpy(State.Targets[I].Key, Data, State.Targets[I].Value);
				State.Readbacks[I]->Unlock();
			}
		}
		// The counts ran out of room: counted again with more, on the kept geometry (the terrain it was made from is let go; the tables and
		// the caller's copies have landed), and looked at again by the next Poll.
		if (State.bCounts && CSRoadGpuMesh_RoomRanOut(State.Totals))
		{
			if (!State.Mesh.Refinement || !State.Kept.IsValid() || !CSRoadGpuMesh_GrowRoom(*State.Mesh.Refinement, State.Totals, State.Error))
			{
				State.State.store(2, std::memory_order_release);
				return;
			}
			State.Mesh.NumRefineRecounts++;
			State.Recount = new FRHIGPUBufferReadback(TEXT("CSRoad.RefineRecountReadback"));
			{
				FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadRefineRecount"));
				const FGpuGeometryOutput GeometryOut = State.Kept.Register(GraphBuilder);
				const FRDGBufferRef Totals = CSRoadGpuMesh_AddPasses(GraphBuilder, GeometryOut, State.Mesh, FGpuRoadMeshTarget(), ECSRoadGpuMeshStage::Counts).RefineTotals;
				AddEnqueueCopyPass(GraphBuilder, State.Recount, Totals, TotalBytes);
				GraphBuilder.Execute();
			}
			return;
		}
		if (State.bCounts) CSRoadGpuMesh_NoteSplits(State.Mesh, State.Totals);
		State.State.store(1, std::memory_order_release);
	});
	return false;
}

void FRefineCountsReadback::Wait()
{
	// Each round: the GPU done with everything queued, then a look.
	for (int32 Round = 0; Round < 100 && Shared->State.load(std::memory_order_acquire) == 0; Round++)
	{
		ENQUEUE_RENDER_COMMAND(CSRoadRefineCountsWait)([](FRHICommandListImmediate& RHICmdList) { RHICmdList.SubmitAndBlockUntilGPUIdle(); });
		Poll();
		UCSMesh::CountedBlockingFlush();
	}
}

bool FRefineCountsReadback::Finish(FGpuGeometryInput& OutGeometry, FGpuRoadMeshInput& OutMesh, FGpuGeometryResult& OutResult, FPooledGeometry& OutShared, FString& OutError,
	TArray<TArray<uint32>>* OutExtra)
{
	FShared& State = *Shared;
	const int32 Landed = State.State.load(std::memory_order_acquire);
	// On its way, the render thread may still be reading the inputs: they stay where they are.
	if (Landed == 0)
	{
		OutError = TEXT("The GPU refinement counts were taken before they landed");
		return false;
	}
	OutGeometry = MoveTemp(State.Geometry);
	OutMesh = MoveTemp(State.Mesh);
	OutShared = State.Kept;
	if (Landed != 1)
	{
		OutError = State.Error.IsEmpty() ? FString(TEXT("The GPU refinement count readback did not complete")) : State.Error;
		return false;
	}
	OutResult.Nodes.Reset();
	OutResult.Edges = MoveTemp(State.Result.Edges);
	OutResult.StartNodes = MoveTemp(State.Result.StartNodes);
	OutResult.EndNodes = MoveTemp(State.Result.EndNodes);
	if (OutExtra) *OutExtra = MoveTemp(State.Extra);
	return !State.bCounts || OutMesh.ApplyRefinement(State.Totals, OutError);
}

bool RunDeformBlocking(const FGpuGeometryInput& Geometry, const FGpuRoadMeshInput& Mesh, TArray<float>& OutVertices, TArray<uint32>* OutPartners,
	TArray<uint32>* OutIndices, FString& OutError)
{
	if (Mesh.NumVertices == 0)
	{
		OutError = TEXT("The road mesh has no vertices");
		return false;
	}
	if (Mesh.NeedsRefinementCounts())
	{
		OutError = TEXT("The road mesh has refined instances but no refinement counts (RunRefineCountsBlocking)");
		return false;
	}
	OutVertices.SetNumZeroed(int32(Mesh.NumVertices * 8u));
	TArray<TPair<void*, uint32>> Targets = { { OutVertices.GetData(), Mesh.NumVertices * 8u * uint32(sizeof(float)) } };
	if (OutPartners)
	{
		OutPartners->SetNumZeroed(Mesh.Instances.Num() * 2);
		Targets.Add({ OutPartners->GetData(), uint32(OutPartners->Num() * sizeof(uint32)) });
	}
	if (OutIndices)
	{
		OutIndices->SetNumZeroed(int32(Mesh.NumIndices));
		Targets.Add({ OutIndices->GetData(), Mesh.NumIndices * uint32(sizeof(uint32)) });
	}
	const bool bRead = RunGraphBlocking([&Geometry, &Mesh, OutPartners, OutIndices](FRDGBuilder& GraphBuilder)
	{
		const FGpuGeometryOutput GeometryOut = AddGeometryPasses(GraphBuilder, Geometry);
		FGpuRoadMeshTarget MeshTarget;
		MeshTarget.DebugVertices = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(float), Mesh.NumVertices * 8u), TEXT("CSRoad.DeformedVertices"));
		if (OutIndices)
		{
			MeshTarget.Indices = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), FMath::Max(1u, Mesh.NumIndices)), TEXT("CSRoad.DebugIndices"));
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(MeshTarget.Indices, PF_R32_UINT)), 0u);
			MeshTarget.IndexCapacity = Mesh.NumIndices;
		}
		const FCSRoadGpuMesh_Outputs Outputs = CSRoadGpuMesh_AddPasses(GraphBuilder, GeometryOut, Mesh, MeshTarget, ECSRoadGpuMeshStage::Build);
		TArray<FRDGBufferRef> Buffers = { MeshTarget.DebugVertices };
		if (OutPartners) Buffers.Add(Outputs.Partners);
		if (OutIndices) Buffers.Add(MeshTarget.Indices);
		return Buffers;
	}, Targets);
	if (!bRead) OutError = TEXT("The GPU deform readback did not complete");
	return bRead;
}

bool RunJunctionBlocking(const FGpuGeometryInput& Geometry, const FGpuRoadMeshInput& Mesh, TArray<uint32>& OutPartners, FString& OutError)
{
	// Parameters and seam matching only: an input without instances skips the rest.
	FGpuRoadMeshInput MatchOnly;
	MatchOnly.RoadOfEntity = Mesh.RoadOfEntity;
	OutPartners.SetNumZeroed(Geometry.EdgeList.Num() * 6);
	if (OutPartners.Num() == 0) return true;
	const TArray<TPair<void*, uint32>> Targets = { { OutPartners.GetData(), uint32(OutPartners.Num() * sizeof(uint32)) } };
	const bool bRead = RunGraphBlocking([&Geometry, &MatchOnly](FRDGBuilder& GraphBuilder)
	{
		const FGpuGeometryOutput GeometryOut = AddGeometryPasses(GraphBuilder, Geometry);
		return TArray<FRDGBufferRef>{ CSRoadGpuMesh_AddPasses(GraphBuilder, GeometryOut, MatchOnly, FGpuRoadMeshTarget(), ECSRoadGpuMeshStage::Build).Partners };
	}, Targets);
	if (!bRead) OutError = TEXT("The GPU junction readback did not complete");
	return bRead;
}
}
