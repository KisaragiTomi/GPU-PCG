#include "CSCityGround.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityFieldActor.h"
#include "CSCityGpuWrite.h"
#include "CSCityGroundGpuInputs.h"
#include "CSCityGroundResident.h"
#include "CSCityPathActor.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceGpu.h"
#include "CSCityTerraceTiles.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSMesh.h"
#include "CSMeshOps.h"
#include "CSRoadNet.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/StaticMesh.h"
#include "Materials/Material.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/Actor.h"
#include "GlobalShader.h"
#include "Hash/xxhash.h"
#include "MaterialDomain.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

UCSCityGroundKit* UCSCityGroundKit::Default()
{
	return LoadObject<UCSCityGroundKit>(nullptr, TEXT("/PCGPlugins/CSRoadNet/Houses/NCSimple/DA_NCSimple_Ground.DA_NCSimple_Ground"));
}

class FCSCityGroundCountCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundCountCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundCountCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityGroundCommon, Common)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, GroundCounts)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("GROUND_PASS"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundCountCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGround.usf", "GroundCellCS", SF_Compute);

// The same counting, a thread per edge of the map's levels, per piece of the roads' outer edges, per piece of path and per stair listed.
class FCSCityGroundEdgeCountCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundEdgeCountCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundEdgeCountCS, FGlobalShader);
	using FParameters = FCSCityGroundCountCS::FParameters;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("GROUND_PASS"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundEdgeCountCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGround.usf", "GroundEdgeCS", SF_Compute);

class FCSCityGroundWriteCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundWriteCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundWriteCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityGroundCommon, Common)
		SHADER_PARAMETER(FUintVector4, GroundCapacityA)
		SHADER_PARAMETER(FUintVector4, GroundCapacityB)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, GroundRows0)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, GroundRows1)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, GroundRows2)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, GroundRows3)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, GroundRows4)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, GroundRows5)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, GroundCounter0)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, GroundCounter1)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, GroundCounter2)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, GroundCounter3)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, GroundCounter4)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, GroundCounter5)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, GroundEdges)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, GroundEdgeCounter)
		SHADER_PARAMETER(uint32, GroundEdgeWallCap)
		SHADER_PARAMETER(uint32, GroundEdgeSurfaceCap)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("GROUND_PASS"), 2);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundWriteCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGround.usf", "GroundCellCS", SF_Compute);

class FCSCityGroundEdgeWriteCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundEdgeWriteCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundEdgeWriteCS, FGlobalShader);
	using FParameters = FCSCityGroundWriteCS::FParameters;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("GROUND_PASS"), 2);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundEdgeWriteCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGround.usf", "GroundEdgeCS", SF_Compute);

class FCSCityGroundQueryCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundQueryCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundQueryCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityGroundCommon, Common)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, GroundQueryPoints)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, GroundQueryHeights)
		SHADER_PARAMETER(uint32, GroundNumQuery)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("GROUND_PASS"), 3);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundQueryCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGround.usf", "GroundQueryCS", SF_Compute);

// The ground's mesh from the pieces the write listed, one layer, its pieces joined at their vertices (CSCityGround.h): five passes on
// the same parameters, each its own copy of them (AddPass clears what its shader does not read).
BEGIN_SHADER_PARAMETER_STRUCT(FCSCityGroundMeshParams, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, MeshEdges)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, MeshEdgeCounter)
	SHADER_PARAMETER(uint32, MeshWallCap)
	SHADER_PARAMETER(uint32, MeshSurfaceCap)
	SHADER_PARAMETER(FVector4f, MeshOrigin)
	SHADER_PARAMETER(FVector4f, MeshBins)
	SHADER_PARAMETER(uint32, MeshVertexCapacity)
	SHADER_PARAMETER(uint32, MeshIndexCapacity)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, MeshCorners)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, MeshNext)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, MeshHead)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, MeshRep)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, MeshVertexOf)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float>, MeshPositions)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, MeshTangents)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float>, MeshTexCoords)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, MeshColors)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, MeshIndices)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, MeshMaterialIds)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, MeshCounters)
END_SHADER_PARAMETER_STRUCT()

#define CSCITYGROUND_MESH_SHADER(Class, Entry) \
	class Class : public FGlobalShader \
	{ \
	public: \
		DECLARE_GLOBAL_SHADER(Class); \
		SHADER_USE_PARAMETER_STRUCT(Class, FGlobalShader); \
		using FParameters = FCSCityGroundMeshParams; \
		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); } \
		static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment) \
		{ \
			FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment); \
			OutEnvironment.SetDefine(TEXT("GROUND_PASS"), 5); \
		} \
	}; \
	IMPLEMENT_GLOBAL_SHADER(Class, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGround.usf", Entry, SF_Compute);

CSCITYGROUND_MESH_SHADER(FCSCityGroundMeshLinkCS, "GroundMeshLinkCS")
CSCITYGROUND_MESH_SHADER(FCSCityGroundMeshWeldCS, "GroundMeshWeldCS")
CSCITYGROUND_MESH_SHADER(FCSCityGroundMeshVertexCS, "GroundMeshVertexCS")
CSCITYGROUND_MESH_SHADER(FCSCityGroundMeshEmitCS, "GroundMeshEmitCS")
CSCITYGROUND_MESH_SHADER(FCSCityGroundMeshFinishCS, "GroundMeshFinishCS")
#undef CSCITYGROUND_MESH_SHADER

// The stairs: a thread per piece of path, listing where the ground steps along it, before the cells and edges read the list.
class FCSCityGroundStairCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundStairCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundStairCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityGroundCommon, Common)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, GroundStairsOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, GroundStairCountOut)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("GROUND_PASS"), 4);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundStairCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGround.usf", "GroundStairCS", SF_Compute);

// CityEditGpu G3: the stairs listed, put in the order of the pieces of path and samples they were found at (Common's stairs are the list as
// listed, GroundStairsOut the list in order), so that both runs and every write cut the cells the same way.
class FCSCityGroundStairSortCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundStairSortCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundStairSortCS, FGlobalShader);
	using FParameters = FCSCityGroundStairCS::FParameters;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("GROUND_PASS"), 4);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundStairSortCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGround.usf", "GroundStairSortCS", SF_Compute);

namespace CSCity
{
namespace
{
const FCSCityFacadeModule& CSCityGround_Module(const UCSCityGroundKit& Kit, int32 Slot)
{
	switch (EGroundSlot(Slot))
	{
	case EGroundSlot::Planter2: return Kit.Planter2;
	case EGroundSlot::CartShop: return Kit.CartShop;
	case EGroundSlot::CartShop2: return Kit.CartShop2;
	case EGroundSlot::Stair: return Kit.Stair;
	case EGroundSlot::Path: return Kit.Path;
	default: return Kit.Planter;
	}
}

FBox CSCityGround_Turned(const FBox& Box, int32 Turns)
{
	FBox Out(ForceInit);
	for (const FVector& Corner : { Box.Min, Box.Max, FVector(Box.Min.X, Box.Max.Y, Box.Min.Z), FVector(Box.Max.X, Box.Min.Y, Box.Max.Z) })
	{
		FVector P = Corner;
		for (int32 T = 0; T < (Turns & 3); T++) P = FVector(-P.Y, P.X, P.Z);
		Out += P;
	}
	return Out;
}

// Whether a segment passes through a box: a long diagonal edge's bounds take in tiles it comes nowhere near.
bool CSCityGround_SegmentInBox(const FVector2D& A, const FVector2D& B, const FBox2D& Box)
{
	double T0 = 0.0;
	double T1 = 1.0;
	const FVector2D D = B - A;
	for (int32 Axis = 0; Axis < 2; Axis++)
	{
		const double Lo = Box.Min[Axis] - A[Axis];
		const double Hi = Box.Max[Axis] - A[Axis];
		if (FMath::Abs(D[Axis]) < 1e-9)
		{
			if (Lo > 0.0 || Hi < 0.0) return false;
			continue;
		}
		const double Ta = Lo / D[Axis];
		const double Tb = Hi / D[Axis];
		T0 = FMath::Max(T0, FMath::Min(Ta, Tb));
		T1 = FMath::Min(T1, FMath::Max(Ta, Tb));
		if (T0 > T1) return false;
	}
	return true;
}

// As the shader's EDGE_FLOAT4S: a piece of the mesh as the write lists it.
constexpr uint32 CSCityGround_EdgeFloat4s = 3;
// The mesh's material slots: the faces, the tops (the shader's MESH_*).
constexpr int32 CSCityGround_MeshSlots = 2;
// The mesh's bins (GroundMeshLinkCS): this wide, over the tile and this far past it (a stair's well may reach out of its tile).
constexpr double CSCityGround_MeshBinCm = 50.0;
constexpr double CSCityGround_MeshBinMargin = 1600.0;

// The mesh's room for a write of Walls faces and Surfaces pieces of the tops (CSCityGround.h). Vertices: one a corner (four a piece),
// one in a piece's middle, and one for each vertex of another kind on a piece's side, at most a corner's worth again. Triangles: a piece's
// corners and the vertices on its sides, each of the mesh's vertices on three sides at most.
uint32 CSCityGround_MeshVertices(uint32 Walls, uint32 Surfaces) { return 9u * (Walls + Surfaces) + 3u; }
uint32 CSCityGround_MeshIndices(uint32 Walls, uint32 Surfaces) { return 3u * 16u * (Walls + Surfaces) + 3u; }

// Where the mesh's passes write: a mesh's streams (CSCityGround_RecordMesh), or a test's buffers (MeshGround).
struct FGroundMeshTargets
{
	FRDGBufferRef Positions = nullptr;
	FRDGBufferRef Tangents = nullptr;
	FRDGBufferRef TexCoords = nullptr;
	FRDGBufferRef Colors = nullptr;
	FRDGBufferRef Indices = nullptr;
	FRDGBufferRef MaterialIds = nullptr;
	FRDGBufferRef Counters = nullptr;
	uint32 VertexCapacity = 0;
	uint32 IndexCapacity = 0;
	bool IsValid() const { return Positions && Tangents && TexCoords && Colors && Indices && MaterialIds && Counters; }
};

// The ground's mesh made from the pieces a write listed (Walls faces, then Surfaces pieces of the tops, relative to Origin, over a tile TileSize
// wide): one layer, its pieces joined at their vertices (CSCityGround.h; the shader's GROUND_PASS_MESH). Its counts go in Targets'.
void CSCityGround_AddMeshPasses(FRDGBuilder& GraphBuilder, FRDGBufferRef Edges, FRDGBufferRef EdgeCounter, uint32 Walls, uint32 Surfaces, const FVector& Origin, double TileSize,
	const FGroundMeshTargets& Targets)
{
	const uint32 Pieces = FMath::Max(Walls + Surfaces, 1u);
	const uint32 Corners = 4u * Pieces;
	const double Half = TileSize * 0.5 + CSCityGround_MeshBinMargin;
	const uint32 Side = uint32(FMath::Max(FMath::CeilToInt32(2.0 * Half / CSCityGround_MeshBinCm), 1));
	FRDGBufferRef Head = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Side * Side), TEXT("CSCityGround.MeshHead"));
	FCSCityGroundMeshParams Shared;
	Shared.MeshEdges = GraphBuilder.CreateSRV(Edges);
	Shared.MeshEdgeCounter = GraphBuilder.CreateSRV(EdgeCounter);
	Shared.MeshWallCap = Walls;
	Shared.MeshSurfaceCap = Surfaces;
	Shared.MeshOrigin = FVector4f(FVector3f(Origin), 0.0f);
	Shared.MeshBins = FVector4f(float(-Half), float(-Half), float(CSCityGround_MeshBinCm), float(Side));
	Shared.MeshVertexCapacity = Targets.VertexCapacity;
	Shared.MeshIndexCapacity = Targets.IndexCapacity;
	Shared.MeshCorners = GraphBuilder.CreateUAV(GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), Corners), TEXT("CSCityGround.MeshCorners")));
	Shared.MeshNext = GraphBuilder.CreateUAV(GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Corners), TEXT("CSCityGround.MeshNext")));
	Shared.MeshHead = GraphBuilder.CreateUAV(Head);
	Shared.MeshRep = GraphBuilder.CreateUAV(GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Corners), TEXT("CSCityGround.MeshRep")));
	Shared.MeshVertexOf = GraphBuilder.CreateUAV(GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Corners), TEXT("CSCityGround.MeshVertexOf")));
	Shared.MeshPositions = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Targets.Positions, PF_R32_FLOAT));
	Shared.MeshTangents = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Targets.Tangents, PF_R32_UINT));
	Shared.MeshTexCoords = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Targets.TexCoords, PF_R32_FLOAT));
	Shared.MeshColors = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Targets.Colors, PF_R32_UINT));
	Shared.MeshIndices = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Targets.Indices, PF_R32_UINT));
	Shared.MeshMaterialIds = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Targets.MaterialIds, PF_R32_UINT));
	Shared.MeshCounters = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Targets.Counters, PF_R32_UINT));
	// Every bin's list empty; nothing written yet.
	AddClearUAVPass(GraphBuilder, Shared.MeshHead, 0xFFFFFFFFu);
	AddClearUAVPass(GraphBuilder, Shared.MeshCounters, 0u);
	auto Pass = [&GraphBuilder, &Shared](auto Shader, const TCHAR* Name, FIntVector Groups)
	{
		FCSCityGroundMeshParams* Params = GraphBuilder.AllocParameters<FCSCityGroundMeshParams>();
		*Params = Shared;
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGround.%s", Name), Shader, Params, Groups);
	};
	FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GMaxRHIFeatureLevel);
	const FIntVector ByCorner = FComputeShaderUtils::GetGroupCount(int32(Corners), 64);
	const FIntVector ByPiece = FComputeShaderUtils::GetGroupCount(int32(Pieces), 64);
	Pass(TShaderMapRef<FCSCityGroundMeshLinkCS>(ShaderMap), TEXT("MeshLink"), ByCorner);
	Pass(TShaderMapRef<FCSCityGroundMeshWeldCS>(ShaderMap), TEXT("MeshWeld"), ByCorner);
	Pass(TShaderMapRef<FCSCityGroundMeshVertexCS>(ShaderMap), TEXT("MeshVertex"), ByCorner);
	Pass(TShaderMapRef<FCSCityGroundMeshEmitCS>(ShaderMap), TEXT("MeshEmit"), ByPiece);
	Pass(TShaderMapRef<FCSCityGroundMeshFinishCS>(ShaderMap), TEXT("MeshFinish"), FIntVector(1, 1, 1));
}

// The ground's mesh written into Context from the pieces a write listed, then sorted by material; whether it was. How many vertices and
// triangles it has the GPU decides: known once read (CSCityGround.h).
bool CSCityGround_RecordMesh(FCSMeshEditContext& Context, const TRefCountPtr<FRDGPooledBuffer>& Edges, const TRefCountPtr<FRDGPooledBuffer>& Counter, uint32 Walls, uint32 Surfaces,
	const FVector& Origin, double TileSize, const FBox& Bounds, uint32 Vertices, uint32 Indices)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GroundRecordMesh);
	FGroundMeshTargets Targets;
	Targets.Positions = Context.Positions();
	Targets.Tangents = Context.Tangents();
	Targets.TexCoords = Context.TexCoords();
	Targets.Colors = Context.Colors();
	Targets.Indices = Context.Indices();
	Targets.MaterialIds = Context.MaterialIds();
	Targets.Counters = Context.Counters();
	Targets.VertexCapacity = Vertices;
	Targets.IndexCapacity = Indices;
	if (!Targets.IsValid() || !Edges || !Counter) return false;
	FRDGBuilder& GraphBuilder = Context.GraphBuilder;
	CSCityGround_AddMeshPasses(GraphBuilder, GraphBuilder.RegisterExternalBuffer(Edges, TEXT("CSCityGround.MeshEdges")), GraphBuilder.RegisterExternalBuffer(Counter, TEXT("CSCityGround.MeshEdgeCounter")),
		Walls, Surfaces, Origin, TileSize, Targets);
	// The arg sets a section each, from the material ids: published once it has landed.
	if (!UCSMeshOps::AddMaterialSectionPasses(Context, CSCityGround_MeshSlots)) return false;
	Context.InvalidateKnownCounts();
	Context.SetWorldBounds(Bounds);
	return true;
}

// One write of a tile, from the game thread to the render thread and back.
struct FGroundJob : public FGpuWrite, public FGroundGpuInputs
{
	bool bReadRows = false;

	FRHIGPUBufferReadback* CountsReadback = nullptr;
	FRHIGPUBufferReadback* RowsReadback[GroundSlots] = {};
	uint32 Counts[GroundCounts] = {};
	TArray<FVector4f> Rows[GroundSlots];
	FFacadeGpu::FSlot Landed[GroundSlots];
	// The edges' pieces as the write listed them, for the mesh made of them once it has landed; with bReadRows, read back too.
	TRefCountPtr<FRDGPooledBuffer> Edges;
	TRefCountPtr<FRDGPooledBuffer> EdgeCounter;
	FRHIGPUBufferReadback* EdgesReadback = nullptr;
	FRHIGPUBufferReadback* EdgeCounterReadback = nullptr;
	TArray<FVector4f> EdgeRows;
	uint32 EdgeWritten[2] = {};

	TWeakObjectPtr<AActor> Owner;
	TWeakObjectPtr<USceneComponent> Parent;
	FString Name;
	FBox Bounds = FBox(ForceInit);
	TWeakObjectPtr<UStaticMesh> Meshes[GroundSlots];
	FFacadeComponents Components;
	FGroundMeshSink MeshSink;
	TWeakObjectPtr<UMaterialInterface> EdgeMaterials[CSCityGround_MeshSlots];

	virtual ~FGroundJob() override
	{
		TArray<FRHIGPUBufferReadback*> Readbacks;
		if (CountsReadback) Readbacks.Add(CountsReadback);
		for (FRHIGPUBufferReadback* Readback : RowsReadback) if (Readback) Readbacks.Add(Readback);
		for (FRHIGPUBufferReadback* Readback : { EdgesReadback, EdgeCounterReadback }) if (Readback) Readbacks.Add(Readback);
		if (Readbacks.Num() == 0) return;
		ENQUEUE_RENDER_COMMAND(CSCityGroundReadbacks)([Readbacks = MoveTemp(Readbacks)](FRHICommandListImmediate&) { for (FRHIGPUBufferReadback* Readback : Readbacks) delete Readback; });
	}

	uint32 Walls() const { return Counts[GroundSlots]; }
	uint32 Surfaces() const { return Counts[GroundSlots + 1]; }
	uint32 NumEdgePieces() const { return Walls() + Surfaces(); }

	// Lists the stairs along the paths, and has Common read the list: before its passes, each time, so that both runs see the same. CityEditGpu
	// G3: then put in order (GroundStairSortCS), the order the cells' cuts take them in.
	void ListStairs(FRDGBuilder& GraphBuilder, FCSCityGroundCommon& Common) const
	{
		if (NumPaths() == 0) return;
		FRDGBufferRef Stairs = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), CSCityGround_StairCapacity * CSCityGround_StairFloat4s), TEXT("CSCityGround.Stairs"));
		FRDGBufferRef Count = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1), TEXT("CSCityGround.StairCount"));
		FRDGBufferUAVRef CountUAV = GraphBuilder.CreateUAV(Count);
		AddClearUAVPass(GraphBuilder, CountUAV, 0u);
		// Its own copy, with no list to read while it writes one.
		FCSCityGroundStairCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGroundStairCS::FParameters>();
		Params->Common = Common;
		Params->GroundStairsOut = GraphBuilder.CreateUAV(Stairs);
		Params->GroundStairCountOut = CountUAV;
		TShaderMapRef<FCSCityGroundStairCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGround.Stairs"), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(NumPaths()), 64));
		// In order: a copy of its own again, reading the list as listed and writing it in order.
		FRDGBufferRef Sorted = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), CSCityGround_StairCapacity * CSCityGround_StairFloat4s), TEXT("CSCityGround.StairsInOrder"));
		FCSCityGroundStairSortCS::FParameters* SortParams = GraphBuilder.AllocParameters<FCSCityGroundStairSortCS::FParameters>();
		SortParams->Common = Common;
		SortParams->Common.GroundStairs = GraphBuilder.CreateSRV(Stairs);
		SortParams->Common.GroundStairCount = GraphBuilder.CreateSRV(Count);
		SortParams->Common.GroundStairsOn = 1u;
		SortParams->GroundStairsOut = GraphBuilder.CreateUAV(Sorted);
		TShaderMapRef<FCSCityGroundStairSortCS> SortShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGround.StairsInOrder"), SortShader, SortParams, FComputeShaderUtils::GetGroupCount(int32(CSCityGround_StairCapacity), 64));
		Common.GroundStairs = GraphBuilder.CreateSRV(Sorted);
		Common.GroundStairCount = GraphBuilder.CreateSRV(Count);
		Common.GroundStairsOn = 1u;
	}

	void RunCount(FRHICommandListImmediate& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GroundRunCount);
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityGround.Count"));
		FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), GroundCounts);
		Desc.Usage |= EBufferUsageFlags::SourceCopy;
		FRDGBufferRef Buffer = GraphBuilder.CreateBuffer(Desc, TEXT("CSCityGround.Counts"));
		FRDGBufferUAVRef UAV = GraphBuilder.CreateUAV(Buffer);
		AddClearUAVPass(GraphBuilder, UAV, 0u);
		FCSCityGroundCountCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGroundCountCS::FParameters>();
		FillCommon(GraphBuilder, Params->Common);
		ListStairs(GraphBuilder, Params->Common);
		Params->GroundCounts = UAV;
		// AddPass clears what its shader does not read, so each pass gets its own copy.
		FCSCityGroundCountCS::FParameters* EdgeParams = GraphBuilder.AllocParameters<FCSCityGroundCountCS::FParameters>();
		*EdgeParams = *Params;
		TShaderMapRef<FCSCityGroundCountCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGround.Count"), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(Threads()), 64));
		if (EdgeThreads() > 0)
		{
			TShaderMapRef<FCSCityGroundEdgeCountCS> EdgeShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGround.CountEdges"), EdgeShader, EdgeParams, FComputeShaderUtils::GetGroupCount(int32(EdgeThreads()), 64));
		}
		CountsReadback = new FRHIGPUBufferReadback(TEXT("CSCityGround.CountsReadback"));
		AddEnqueueCopyPass(GraphBuilder, CountsReadback, Buffer, sizeof(uint32) * GroundCounts);
		GraphBuilder.Execute();
	}

	void RunWrite(FRHICommandListImmediate& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GroundRunWrite);
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityGround.Write"));
		FRDGBufferRef RowBuffers[GroundSlots] = {};
		FRDGBufferRef CounterBuffers[GroundSlots] = {};
		FRDGBufferRef SpareRows = nullptr;
		FRDGBufferRef SpareCounter = nullptr;
		FRDGBufferRef EdgeBuffer = nullptr;
		FRDGBufferRef EdgeCounterBuffer = nullptr;
		const uint32 NumEdges = NumEdgePieces();
		bool bAny = NumEdges > 0;
		for (int32 Slot = 0; Slot < GroundSlots; Slot++)
		{
			FFacadeGpu::FSlot& One = Gpu->Slots[Slot];
			GrowSlot(One, Counts[Slot]);
			if (Counts[Slot] == 0)
			{
				// A slot with nothing in it binds a scratch pair: nothing is written there.
				if (!SpareRows)
				{
					SpareRows = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(FVector4f), CS_GPU_INSTANCED_ROW_FLOAT4S), TEXT("CSCityGround.SpareRows"));
					SpareCounter = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1), TEXT("CSCityGround.SpareCounter"));
					AddClearUAVFloatPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(SpareRows, PF_A32B32G32R32F)), 0.0f);
					AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(SpareCounter, PF_R32_UINT)), 0u);
				}
				RowBuffers[Slot] = SpareRows;
				CounterBuffers[Slot] = SpareCounter;
				continue;
			}
			bAny = true;
			RowBuffers[Slot] = GraphBuilder.RegisterExternalBuffer(One.Rows, TEXT("CSCityGround.Rows"));
			CounterBuffers[Slot] = GraphBuilder.RegisterExternalBuffer(One.Counter, TEXT("CSCityGround.Counter"));
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(CounterBuffers[Slot], PF_R32_UINT)), 0u);
		}
		if (bAny)
		{
			FCSCityGroundWriteCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGroundWriteCS::FParameters>();
			FillCommon(GraphBuilder, Params->Common);
			ListStairs(GraphBuilder, Params->Common);
			const FFacadeGpu::FSlot* S = Gpu->Slots;
			Params->GroundCapacityA = FUintVector4(S[0].Capacity, S[1].Capacity, S[2].Capacity, S[3].Capacity);
			Params->GroundCapacityB = FUintVector4(S[4].Capacity, S[5].Capacity, 0u, 0u);
			// The edges' pieces: walls from the start, cells' tops after them.
			FRDGBufferDesc EdgeDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), FMath::Max(NumEdges, 1u) * CSCityGround_EdgeFloat4s);
			FRDGBufferDesc EdgeCounterDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 2);
			if (bReadRows)
			{
				EdgeDesc.Usage |= EBufferUsageFlags::SourceCopy;
				EdgeCounterDesc.Usage |= EBufferUsageFlags::SourceCopy;
			}
			EdgeBuffer = GraphBuilder.CreateBuffer(EdgeDesc, TEXT("CSCityGround.Edges"));
			EdgeCounterBuffer = GraphBuilder.CreateBuffer(EdgeCounterDesc, TEXT("CSCityGround.EdgeCounter"));
			FRDGBufferUAVRef EdgeCounterUAV = GraphBuilder.CreateUAV(EdgeCounterBuffer);
			AddClearUAVPass(GraphBuilder, EdgeCounterUAV, 0u);
			Params->GroundEdges = GraphBuilder.CreateUAV(EdgeBuffer);
			Params->GroundEdgeCounter = EdgeCounterUAV;
			Params->GroundEdgeWallCap = Walls();
			Params->GroundEdgeSurfaceCap = Surfaces();
			FRDGBufferUAVRef* RowUAVs[GroundSlots] = { &Params->GroundRows0, &Params->GroundRows1, &Params->GroundRows2, &Params->GroundRows3, &Params->GroundRows4, &Params->GroundRows5 };
			FRDGBufferUAVRef* CounterUAVs[GroundSlots] = { &Params->GroundCounter0, &Params->GroundCounter1, &Params->GroundCounter2, &Params->GroundCounter3, &Params->GroundCounter4, &Params->GroundCounter5 };
			for (int32 Slot = 0; Slot < GroundSlots; Slot++)
			{
				*RowUAVs[Slot] = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(RowBuffers[Slot], PF_A32B32G32R32F));
				*CounterUAVs[Slot] = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(CounterBuffers[Slot], PF_R32_UINT));
			}
			FCSCityGroundWriteCS::FParameters* EdgeParams = GraphBuilder.AllocParameters<FCSCityGroundWriteCS::FParameters>();
			*EdgeParams = *Params;
			TShaderMapRef<FCSCityGroundWriteCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGround.Write"), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(Threads()), 64));
			if (EdgeThreads() > 0)
			{
				TShaderMapRef<FCSCityGroundEdgeWriteCS> EdgeShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGround.WriteEdges"), EdgeShader, EdgeParams, FComputeShaderUtils::GetGroupCount(int32(EdgeThreads()), 64));
			}
		}
		for (int32 Slot = 0; Slot < GroundSlots; Slot++)
		{
			if (Counts[Slot] == 0) continue;
			if (bReadRows)
			{
				RowsReadback[Slot] = new FRHIGPUBufferReadback(TEXT("CSCityGround.RowsReadback"));
				AddEnqueueCopyPass(GraphBuilder, RowsReadback[Slot], RowBuffers[Slot], Counts[Slot] * CS_GPU_INSTANCED_ROW_FLOAT4S * sizeof(FVector4f));
			}
			GraphBuilder.SetBufferAccessFinal(RowBuffers[Slot], ERHIAccess::SRVMask);
			GraphBuilder.SetBufferAccessFinal(CounterBuffers[Slot], ERHIAccess::SRVMask);
		}
		if (EdgeBuffer && NumEdges > 0)
		{
			GraphBuilder.QueueBufferExtraction(EdgeBuffer, &Edges, ERHIAccess::SRVMask);
			GraphBuilder.QueueBufferExtraction(EdgeCounterBuffer, &EdgeCounter, ERHIAccess::SRVMask);
			if (bReadRows)
			{
				EdgesReadback = new FRHIGPUBufferReadback(TEXT("CSCityGround.EdgesReadback"));
				AddEnqueueCopyPass(GraphBuilder, EdgesReadback, EdgeBuffer, NumEdges * CSCityGround_EdgeFloat4s * sizeof(FVector4f));
				EdgeCounterReadback = new FRHIGPUBufferReadback(TEXT("CSCityGround.EdgeCounterReadback"));
				AddEnqueueCopyPass(GraphBuilder, EdgeCounterReadback, EdgeCounterBuffer, 2 * sizeof(uint32));
			}
		}
		GraphBuilder.Execute();
		for (int32 Slot = 0; Slot < GroundSlots; Slot++) Landed[Slot] = Gpu->Slots[Slot];
	}

	virtual void Look(FRHICommandListImmediate& RHICmdList) override
	{
		if (State.load(std::memory_order_relaxed) != 0 || !CountsReadback || !CountsReadback->IsReady()) return;
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GroundLook);
		const void* Data = CountsReadback->Lock(sizeof(uint32) * GroundCounts);
		if (!Data)
		{
			State.store(2, std::memory_order_release);
			return;
		}
		FMemory::Memcpy(Counts, Data, sizeof(uint32) * GroundCounts);
		CountsReadback->Unlock();
		if (Serial != Gpu->Latest.load(std::memory_order_acquire))
		{
			State.store(2, std::memory_order_release);
			return;
		}
		RunWrite(RHICmdList);
		State.store(1, std::memory_order_release);
	}

	virtual void Land() override
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GroundLand);
		if (Serial != Gpu->Latest.load(std::memory_order_acquire)) return;
		AActor* Target = Owner.Get();
		TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>* Held = Components ? Components() : nullptr;
		if (!IsValid(Target) || !Held) return;
		Held->SetNum(GroundSlots);
		for (int32 Slot = 0; Slot < GroundSlots; Slot++) LandSlot(*Target, Parent.Get(), Name, /*bFollowParent*/ false, Origin, Bounds, Meshes[Slot].Get(), Counts[Slot], Landed[Slot], (*Held)[Slot]);
		LandEdges();
	}

	// The ground's mesh, written from the pieces listed into wherever the tile keeps it (MeshSink), which draws it once it has landed. None
	// listed: the tile has no mesh.
	void LandEdges()
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GroundLandEdges);
		if (!MeshSink.Write || !MeshSink.Clear) return;
		const uint32 NumWalls = Walls();
		const uint32 NumSurfaces = Surfaces();
		if (NumWalls + NumSurfaces == 0 || !Edges || !EdgeCounter)
		{
			MeshSink.Clear();
			return;
		}
		TArray<TObjectPtr<UMaterialInterface>> Materials;
		for (int32 Slot = 0; Slot < CSCityGround_MeshSlots; Slot++)
		{
			UMaterialInterface* Material = EdgeMaterials[Slot].Get();
			Materials.Add(Material ? Material : UMaterial::GetDefaultMaterial(MD_Surface));
		}
		const uint32 Vertices = CSCityGround_MeshVertices(NumWalls, NumSurfaces);
		const uint32 Indices = CSCityGround_MeshIndices(NumWalls, NumSurfaces);
		const double Size = double(TileSize);
		const TSharedRef<bool> bRecorded = MakeShared<bool>(false);
		// A UCSMesh's "world" bounds are its component's: CalcBounds turns them by the component's transform, so relative to Origin as the
		// pieces are (in the world they were culled wherever a tile is far from the world's origin).
		const FBox MeshBounds = Bounds;
		const bool bQueued = MeshSink.Write(Origin, Materials, Vertices, Indices, CSCityGround_MeshSlots,
			[Edges = Edges, EdgeCounter = EdgeCounter, NumWalls, NumSurfaces, Origin = Origin, Size, MeshBounds, Vertices, Indices, bRecorded](FCSMeshEditContext& Context)
			{
				*bRecorded = CSCityGround_RecordMesh(Context, Edges, EdgeCounter, NumWalls, NumSurfaces, Origin, Size, MeshBounds, Vertices, Indices);
			},
			[bRecorded, Name = Name](UCSMesh* Written)
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GroundEdgesShown);
				// The sections before the mesh is drawn: its component makes one proxy for both.
				if (Written && *bRecorded) UCSMeshOps::PublishMaterialSections(Written);
				if (Written && !*bRecorded) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: the ground's edges' mesh has no streams to write"), *Name);
			});
		if (!bQueued) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: no room for the ground's edges' mesh (%u vertices)"), *Name, Vertices);
	}
};
}

FGroundKitShape GroundKitShape(const UCSCityGroundKit& Kit)
{
	FGroundKitShape Shape;
	for (int32 Slot = 0; Slot < GroundSlots; Slot++)
	{
		const FCSCityFacadeModule& Module = CSCityGround_Module(Kit, Slot);
		const FBox Box = Module.Mesh ? Module.Mesh->GetBoundingBox() : FBox(ForceInit);
		if (!Box.IsValid) continue;
		Shape.bHas[Slot] = true;
		Shape.Turns[Slot] = Module.QuarterTurns & 3;
		Shape.Bounds[Slot] = CSCityGround_Turned(Box, Shape.Turns[Slot]);
	}
	Shape.Reach = FMath::Max(double(Kit.Reach), 0.0) * 100.0;
	Shape.BuildingClearance = FMath::Max(double(Kit.BuildingClearance), 0.0) * 100.0;
	Shape.RoadClearance = FMath::Max(double(Kit.RoadClearance), 0.0) * 100.0;
	Shape.MaxPropSlope = FMath::Clamp(double(Kit.MaxPropSlope), 0.0, 1.0);
	Shape.AutoPlanterChance = FMath::Clamp(double(Kit.AutoPlanterChance), 0.0, 1.0);
	Shape.PlanterChance = FMath::Clamp(double(Kit.PlanterChance), 0.0, 1.0);
	Shape.CartChance = FMath::Clamp(double(Kit.CartChance), 0.0, 1.0);
	Shape.StairRise = FMath::Max(double(Kit.StairRise), 1.0);
	Shape.LevelStep = FMath::Max(double(Kit.LevelStep), 10.0);
	Shape.StepSlope = FMath::Clamp(double(Kit.StepSlope), 0.0, 1.0);
	Shape.LevelSpacing = FMath::Max(double(Kit.LevelSpacing), 0.0) * 100.0;
	return Shape;
}

uint64 GroundKitHash(const UCSCityGroundKit& Kit)
{
	const FGroundKitShape Shape = GroundKitShape(Kit);
	FXxHash64Builder Hash;
	for (int32 Slot = 0; Slot < GroundSlots; Slot++)
	{
		const UStaticMesh* Mesh = Shape.bHas[Slot] ? CSCityGround_Module(Kit, Slot).Mesh.Get() : nullptr;
		Hash.Update(&Mesh, sizeof(Mesh));
		Hash.Update(&Shape.Turns[Slot], sizeof(int32));
		// Not the FBox whole: what pads it is anything.
		if (Shape.bHas[Slot]) for (const FVector& Corner : { Shape.Bounds[Slot].Min, Shape.Bounds[Slot].Max }) Hash.Update(&Corner, sizeof(Corner));
	}
	// LevelStep, StepSlope and LevelSpacing only bear on the height map's fill, not on the ground drawn from the map.
	for (const double Value : { Shape.Reach, Shape.BuildingClearance, Shape.RoadClearance, Shape.MaxPropSlope, Shape.AutoPlanterChance, Shape.PlanterChance, Shape.CartChance, Shape.StairRise }) Hash.Update(&Value, sizeof(Value));
	// The mesh's materials: a tile takes them when it is written.
	for (const UMaterialInterface* Material : { Kit.FaceMaterial.Get(), Kit.TopMaterial.Get() }) Hash.Update(&Material, sizeof(Material));
	return Hash.Finalize().Hash;
}

FGroundLot GroundLot(const FLot& Lot)
{
	FGroundLot Out;
	Out.Centre = Lot.Centre;
	Out.Front = Lot.Front;
	Out.HalfWidth = Lot.Width * 0.5;
	Out.HalfDepth = Lot.Depth * 0.5;
	return Out;
}

void GroundSurfacesOfPieces(TConstArrayView<FGroundRoad> Pieces, TArray<FGroundSurface>& OutSurfaces, TArray<FGroundBorder>& OutBorders)
{
	// Whether another piece starts or ends within a centimetre of P: the road goes on from there.
	auto GoesOn = [&Pieces](int32 Self, const FVector& P)
	{
		for (int32 Other = 0; Other < Pieces.Num(); Other++)
		{
			if (Other == Self) continue;
			if (FVector2D::DistSquared(FVector2D(Pieces[Other].A), FVector2D(P)) < 1.0 || FVector2D::DistSquared(FVector2D(Pieces[Other].B), FVector2D(P)) < 1.0) return true;
		}
		return false;
	};
	for (int32 Index = 0; Index < Pieces.Num(); Index++)
	{
		const FGroundRoad& Piece = Pieces[Index];
		const FVector2D Dir = (FVector2D(Piece.B) - FVector2D(Piece.A)).GetSafeNormal();
		if (Dir.IsNearlyZero() || Piece.HalfWidth <= 0.0) continue;
		const FVector Side = FVector(-Dir.Y, Dir.X, 0.0) * Piece.HalfWidth;
		FGroundSurface& Surface = OutSurfaces.AddDefaulted_GetRef();
		Surface.P[0] = Piece.A + Side;
		Surface.P[1] = Piece.A - Side;
		Surface.P[2] = Piece.B - Side;
		Surface.P[3] = Piece.B + Side;
		OutBorders.Add({ Surface.P[0], Surface.P[3] });
		OutBorders.Add({ Surface.P[1], Surface.P[2] });
		if (!GoesOn(Index, Piece.A)) OutBorders.Add({ Surface.P[0], Surface.P[1] });
		if (!GoesOn(Index, Piece.B)) OutBorders.Add({ Surface.P[3], Surface.P[2] });
	}
}

namespace
{
// CityEditGpu B4 (wave 4 W): an outline across a terrace tile's border is a stretch in each tile, ending where it crosses (CSCityTerraceTiles.h).
// At such an end the edge before or after it is the other stretch's: the one that starts (ends) at that very point, parting the same two
// levels, where exactly one ends and one starts there (more, or another pair of levels, is a junction or a contact, whose ways stay zero, as
// at the whole map's junctions). CityEditGpu wave 6 G6: the ends of the chains given at each point (the whole map's, or a terrace tile's and the
// eight round it), how many, the one ending there and the one starting there (MAX_int32: more than one).
class FCSCityGround_ChainEnds
{
public:
	explicit FCSCityGround_ChainEnds(TConstArrayView<const FTerraceChain*> InChains)
		: Chains(InChains)
	{
		for (int32 C = 0; C < Chains.Num(); C++)
		{
			const FTerraceChain& Chain = *Chains[C];
			if (Chain.bClosed || Chain.Points.Num() < 2) continue;
			FEnds& Start = EndsAt.FindOrAdd(Chain.Points[0]);
			Start.Starting = Start.Starting == INDEX_NONE ? C : MAX_int32;
			Start.Count++;
			FEnds& End = EndsAt.FindOrAdd(Chain.Points.Last());
			End.Ending = End.Ending == INDEX_NONE ? C : MAX_int32;
			End.Count++;
		}
	}

	// The stretch going on from Chain's end at P (bEnd) or coming into its start there: one only, of its two levels; else none.
	const FTerraceChain* Partner(const FTerraceChain& Chain, const FVector2D& P, bool bEnd) const
	{
		const FEnds* Ends = EndsAt.Find(P);
		if (!Ends || Ends->Count != 2) return nullptr;
		const int32 Other = bEnd ? Ends->Starting : Ends->Ending;
		if (Other == INDEX_NONE || Other == MAX_int32) return nullptr;
		const FTerraceChain& With = *Chains[Other];
		return With.Left == Chain.Left && With.Right == Chain.Right ? &With : nullptr;
	}

private:
	struct FEnds
	{
		int32 Ending = INDEX_NONE;
		int32 Starting = INDEX_NONE;
		int32 Count = 0;
	};
	TConstArrayView<const FTerraceChain*> Chains;
	TMap<FVector2D, FEnds> EndsAt;
};

// A chain's edges added to Out, each with the directions of the edges either side of it on its outline (at a crossing, the other stretch's) and
// what lies either side of it.
void CSCityGround_ChainEdges(const FTerraceChain& Chain, const FCSCityGround_ChainEnds& Ends, const ACSCityFieldActor& Field, TArray<FGroundTerraceEdge>& Out)
{
	const int32 Count = Chain.Points.Num();
	const int32 Edges = Chain.bClosed ? Count : Count - 1;
	auto DirOf = [&Chain, Count](int32 Edge) { return (Chain.Points[(Edge + 1) % Count] - Chain.Points[Edge % Count]).GetSafeNormal(); };
	const FTerraceChain* Before = !Chain.bClosed && Count >= 2 ? Ends.Partner(Chain, Chain.Points[0], false) : nullptr;
	const FTerraceChain* After = !Chain.bClosed && Count >= 2 ? Ends.Partner(Chain, Chain.Points.Last(), true) : nullptr;
	for (int32 E = 0; E < Edges; E++)
	{
		FGroundTerraceEdge& Edge = Out.AddDefaulted_GetRef();
		Edge.A = Chain.Points[E];
		Edge.B = Chain.Points[(E + 1) % Count];
		if (Chain.bClosed || E > 0) Edge.Prev = DirOf((E + Edges - 1) % Edges);
		else if (Before) Edge.Prev = (Before->Points.Last() - Before->Points[Before->Points.Num() - 2]).GetSafeNormal();
		if (Chain.bClosed || E + 1 < Edges) Edge.Next = DirOf((E + 1) % Edges);
		else if (After) Edge.Next = (After->Points[1] - After->Points[0]).GetSafeNormal();
		Edge.bLeft = Chain.Left != TerraceNone;
		Edge.bRight = Chain.Right != TerraceNone;
		Edge.Left = Edge.bLeft ? Field.TerraceTop(Chain.Left) : 0.0;
		Edge.Right = Edge.bRight ? Field.TerraceTop(Chain.Right) : 0.0;
	}
}
}

FGroundTerraceSource GatherGroundTerraces(const UWorld* World, bool bCells)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GatherGroundTerraces);
	FGroundTerraceSource Out;
	if (!World) return Out;
	if (const ACSCityFieldActor* Field = ACSCityFieldActor::Find(World); Field && Field->HasTerraces())
	{
		Out.Field = Field;
		Out.TerraceStep = Field->TerraceStep;
		// Every edge, each with the directions of the edges either side of it on its outline, in the outlines' order (the terrace tiles row by
		// row, ACSCityFieldActor::TerraceChains), so that an edit moves only the changed tiles' edges in it; the ways across a crossing from the
		// whole map's ends (the ground's resident edges take them from a tile's and the eight round it: GroundTerraceTileEdges).
		const TArray<FTerraceChain>& Chains = Field->TerraceChains();
		TArray<const FTerraceChain*> All;
		All.Reserve(Chains.Num());
		for (const FTerraceChain& Chain : Chains) All.Add(&Chain);
		const FCSCityGround_ChainEnds Ends(All);
		for (const FTerraceChain& Chain : Chains) CSCityGround_ChainEdges(Chain, Ends, *Field, Out.Edges);
		if (bCells) Out.Terraces = Field->GpuTerraces();
	}
	// The paths as ACSCityPathActor::Bounds and Pieces have them, each spline sampled once. CityEditGpu wave 6 G6: in the order of their keys.
	TArray<const ACSCityPathActor*> Paths;
	for (const ACSCityPathActor* Path : TActorRange<ACSCityPathActor>(const_cast<UWorld*>(World))) if (IsValid(Path)) Paths.Add(Path);
	Paths.Sort([](const ACSCityPathActor& A, const ACSCityPathActor& B) { return GroundPathKey(A) < GroundPathKey(B); });
	for (const ACSCityPathActor* Path : Paths)
	{
		FGroundTerraceSource::FPath& One = Out.Paths.AddDefaulted_GetRef();
		GroundPathPieces(*Path, One.Pieces);
		for (const FGroundPath& Piece : One.Pieces)
		{
			One.Bounds += Piece.A;
			One.Bounds += Piece.B;
		}
		if (One.Bounds.bIsValid) One.Bounds = One.Bounds.ExpandBy(double(Path->Width) * 50.0);
	}
	return Out;
}

void GroundTerraceTileEdges(const ACSCityFieldActor& Field, const FTerraceTileCache& Tiles, const FIntPoint& Tile, TArray<FGroundTerraceEdge>& Out)
{
	Out.Reset();
	const FTerraceTile* Own = Tiles.Find(Tile);
	if (!Own || Own->Chains.Num() == 0) return;
	// The ends that can pair with the tile's own: theirs and those of the eight round it.
	TArray<const FTerraceChain*> Round;
	for (int32 Y = -1; Y <= 1; Y++)
	{
		for (int32 X = -1; X <= 1; X++)
		{
			const FTerraceTile* Near = Tiles.Find(Tile + FIntPoint(X, Y));
			if (Near) for (const FTerraceChain& Chain : Near->Chains) Round.Add(&Chain);
		}
	}
	const FCSCityGround_ChainEnds Ends(Round);
	for (const FTerraceChain& Chain : Own->Chains) CSCityGround_ChainEdges(Chain, Ends, Field, Out);
}

void GroundPathPieces(const ACSCityPathActor& Path, TArray<FGroundPath>& Out)
{
	Out.Reset();
	const double HalfWidth = double(Path.Width) * 50.0;
	for (const TPair<FVector2D, FVector2D>& Piece : Path.Pieces())
	{
		FGroundPath& Part = Out.AddDefaulted_GetRef();
		Part.A = Piece.Key;
		Part.B = Piece.Value;
		Part.HalfWidth = HalfWidth;
	}
}

uint64 GroundPathKey(const ACSCityPathActor& Path)
{
	return uint64(Path.GetUniqueID());
}

void GroundTerracesAndPaths(const FGroundTerraceSource& Source, const FBox2D& Box, FGroundTile& Tile, bool bWindow)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GroundTerracesAndPaths);
	Tile.TerraceEdges.Reset();
	if (bWindow) Tile.TerraceWindow = FGroundTerraceWindow();
	Tile.Terraces.Reset();
	Tile.Paths.Reset();
	if (!Box.bIsValid) return;
	if (Source.Field)
	{
		Tile.TerraceStep = Source.TerraceStep;
		// The edges near it, in their order.
		for (const FGroundTerraceEdge& Edge : Source.Edges) if (CSCityGround_SegmentInBox(Edge.A, Edge.B, Box)) Tile.TerraceEdges.Add(Edge);
		Tile.Terraces = Source.Terraces;
		// CityEditGpu G3: every cell over the box, as the passes read them (none where none is painted) and as the network's tiles take them
		// (GroundTileWindow); their range is not known here (no bounds wanted of a tile written for a test).
		if (bWindow)
		{
			FGroundTerraceWindow& Window = Tile.TerraceWindow;
			Window = FGroundTerraceWindow();
			Window.First = FIntPoint(FMath::FloorToInt32(Box.Min.X / TerraceCellCm), FMath::FloorToInt32(Box.Min.Y / TerraceCellCm));
			const FIntPoint Last(FMath::FloorToInt32(Box.Max.X / TerraceCellCm), FMath::FloorToInt32(Box.Max.Y / TerraceCellCm));
			Window.Size = Last - Window.First + FIntPoint(1, 1);
		}
	}
	for (const FGroundTerraceSource::FPath& Path : Source.Paths)
	{
		if (!Path.Bounds.Intersect(Box)) continue;
		for (const FGroundPath& Piece : Path.Pieces)
		{
			FBox2D Around(ForceInit);
			Around += Piece.A;
			Around += Piece.B;
			if (Around.ExpandBy(Piece.HalfWidth).Intersect(Box)) Tile.Paths.Add(Piece);
		}
	}
}

void GroundTerracesAndPaths(const UWorld* World, const FBox2D& Box, FGroundTile& Tile)
{
	GroundTerracesAndPaths(GatherGroundTerraces(World), Box, Tile);
}

// CityEditGpu G2: the edges' test as GroundTerracesAndPaths makes it, for the resident edges' index (CSCityGroundResident.h).
bool GroundSegmentReachesBox(const FVector2D& A, const FVector2D& B, const FBox2D& Box)
{
	return CSCityGround_SegmentInBox(A, B, Box);
}

void GroundTerraceRange(const FGroundTile& Tile, double& InOutLow, double& InOutHigh)
{
	const FGroundTerraceWindow& Window = Tile.TerraceWindow;
	if (!Window.HasCells() || Window.Low == TerraceNone) return;
	const double A = double(Window.Low) * Tile.TerraceStep;
	const double B = double(Window.High) * Tile.TerraceStep;
	InOutLow = FMath::Min3(InOutLow, A, B);
	InOutHigh = FMath::Max3(InOutHigh, A, B);
}

FLotObstacles GroundLotObstacles(const UWorld* World)
{
	FLotObstacles Out;
	if (!World) return Out;
	if (const ACSCityFieldActor* Field = ACSCityFieldActor::Find(World); Field && Field->HasTerraces()) Out.Field = Field;
	for (const ACSCityPathActor* Path : TActorRange<ACSCityPathActor>(const_cast<UWorld*>(World)))
	{
		if (!IsValid(Path)) continue;
		for (const TPair<FVector2D, FVector2D>& Piece : Path->Pieces())
		{
			FGroundPath& One = Out.Paths.AddDefaulted_GetRef();
			One.A = Piece.Key;
			One.B = Piece.Value;
			One.HalfWidth = double(Path->Width) * 50.0;
		}
	}
	return Out;
}

namespace
{
// How near two segments come (0 where they cross).
double CSCityGround_SegmentGap(const FVector2D& A, const FVector2D& B, const FVector2D& C, const FVector2D& D)
{
	auto Side = [](const FVector2D& P, const FVector2D& Q, const FVector2D& R) { return FVector2D::CrossProduct(Q - P, R - P); };
	const double S1 = Side(A, B, C);
	const double S2 = Side(A, B, D);
	const double S3 = Side(C, D, A);
	const double S4 = Side(C, D, B);
	if (((S1 > 0.0) != (S2 > 0.0)) && ((S3 > 0.0) != (S4 > 0.0))) return 0.0;
	return FMath::Min(FMath::Min(FVector2D::Distance(A, FMath::ClosestPointOnSegment2D(A, C, D)), FVector2D::Distance(B, FMath::ClosestPointOnSegment2D(B, C, D))),
		FMath::Min(FVector2D::Distance(C, FMath::ClosestPointOnSegment2D(C, A, B)), FVector2D::Distance(D, FMath::ClosestPointOnSegment2D(D, A, B))));
}
}

ELotSite LotSite(const FLot& Lot, const FLotObstacles& Obstacles, double& OutTop)
{
	OutTop = 0.0;
	// What stands there stands in the Width by Depth rectangle on its front, not the whole plot (a filled plot's slanted back runs on
	// further): that is what may not touch a path or straddle a terrace's side.
	const FVector2D Front = Lot.Front.GetSafeNormal();
	const FVector2D HalfX = FVector2D(Front.Y, -Front.X) * (Lot.Width * 0.5);
	const FVector2D HalfY = Front * (Lot.Depth * 0.5);
	if (Lot.Width <= 0.0 || Lot.Depth <= 0.0) return ELotSite::Ground;
	return FootprintSite({ Lot.Centre - HalfX - HalfY, Lot.Centre + HalfX - HalfY, Lot.Centre + HalfX + HalfY, Lot.Centre - HalfX + HalfY }, Obstacles, OutTop);
}

ELotSite FootprintSite(const FPolygon& Footprint, const FLotObstacles& Obstacles, double& OutTop)
{
	OutTop = 0.0;
	const int32 Count = Footprint.Num();
	if (Count < 3) return ELotSite::Ground;
	const FBox2D Box(Footprint);
	FVector2D Middle = FVector2D::ZeroVector;
	for (const FVector2D& Corner : Footprint) Middle += Corner / double(Count);
	// A path across it, or near enough to be built over.
	for (const FGroundPath& Path : Obstacles.Paths)
	{
		const double Reach = Path.HalfWidth + LotPathClearance;
		FBox2D Around(ForceInit);
		Around += Path.A;
		Around += Path.B;
		if (!Around.ExpandBy(Reach).Intersect(Box)) continue;
		if (Contains(Footprint, Path.A) || Contains(Footprint, Path.B)) return ELotSite::None;
		for (int32 I = 0; I < Count; I++) if (CSCityGround_SegmentGap(Path.A, Path.B, Footprint[I], Footprint[(I + 1) % Count]) < Reach) return ELotSite::None;
	}
	// The terrace under its corners (a little in from them) and its middle: one top under all of them, or none under any.
	const ACSCityFieldActor* Field = Obstacles.Field.Get();
	if (!Field) return ELotSite::Ground;
	int32 On = 0;
	float First = 0.0f;
	for (int32 I = 0; I <= Count; I++)
	{
		const FVector2D P = I < Count ? Footprint[I] + (Middle - Footprint[I]).GetSafeNormal() * 30.0 : Middle;
		float Top = 0.0f;
		if (!Field->TerraceAt(P, Top)) continue;
		if (On > 0 && Top != First) return ELotSite::None;
		First = Top;
		On++;
	}
	if (On == 0) return ELotSite::Ground;
	if (On <= Count) return ELotSite::None;
	OutTop = double(First);
	return ELotSite::Terrace;
}

bool SiteLot(FLot& Lot, const FLotObstacles& Obstacles, bool bPlinth, bool& bOutSeated)
{
	bOutSeated = false;
	if (Obstacles.IsEmpty()) return true;
	double Top = 0.0;
	const ELotSite Site = LotSite(Lot, Obstacles, Top);
	if (Site != ELotSite::Terrace) return Site == ELotSite::Ground;
	Lot.FrontHeightStart = Top;
	Lot.FrontHeightEnd = Top;
	if (bPlinth) SeatLot(Lot, Top, [Top](const FVector2D&) { return Top; });
	else Lot.Base = Top - 50.0;
	bOutSeated = true;
	return true;
}

void WriteGround(AActor& Owner, USceneComponent* Parent, const FString& Name, const UCSCityGroundKit& Kit, const FGroundTile& Tile, FFacadeComponents Components, FGroundMeshSink Mesh,
	TSharedPtr<FFacadeGpu>& Gpu)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_WriteGround);
	if (!Gpu) Gpu = MakeShared<FFacadeGpu>();
	const FGroundKitShape Shape = GroundKitShape(Kit);
	const TSharedRef<FGroundJob> Job = MakeShared<FGroundJob>();
	CSCityGround_Inputs(Shape, Tile, *Job);
	if (const ACSCityFieldActor* Field = ACSCityFieldActor::Find(Owner.GetWorld())) Job->Field = Field->GpuField();
	Job->Gpu = Gpu;
	Job->Serial = Gpu->Latest.fetch_add(1, std::memory_order_acq_rel) + 1u;
	Job->Owner = &Owner;
	Job->Parent = Parent;
	Job->Name = Name;
	Job->Components = MoveTemp(Components);
	Job->MeshSink = MoveTemp(Mesh);
	for (int32 Slot = 0; Slot < GroundSlots; Slot++) if (Shape.bHas[Slot]) Job->Meshes[Slot] = CSCityGround_Module(Kit, Slot).Mesh.Get();
	// The mesh's materials, in its slots (the shader's MESH_*): the faces, the tops.
	Job->EdgeMaterials[0] = Kit.FaceMaterial.Get();
	Job->EdgeMaterials[1] = Kit.TopMaterial.Get();
	// As high and low as the map's levels round it go, and the roads' edges, which the walls along them reach to; what stands on the ground
	// and the walls' feet are within 6 m of that.
	double Low = TNumericLimits<double>::Max();
	double High = TNumericLimits<double>::Lowest();
	GroundTerraceRange(Tile, Low, High);
	for (const FGroundBorder& Border : Tile.Borders)
	{
		Low = FMath::Min3(Low, Border.A.Z, Border.B.Z);
		High = FMath::Max3(High, Border.A.Z, Border.B.Z);
	}
	// CityEditGpu G2: the borders kept on the GPU, their range over the tile kept with their index.
	double BorderLow = 0.0;
	double BorderHigh = 0.0;
	if (Tile.Inputs && Tile.Inputs->BorderHeights(Tile.InputsKey, BorderLow, BorderHigh))
	{
		Low = FMath::Min(Low, BorderLow);
		High = FMath::Max(High, BorderHigh);
	}
	if (Low > High)
	{
		Low = 0.0;
		High = 0.0;
	}
	const double Half = Tile.Size * 0.5 + 200.0;
	Job->Bounds = FBox(FVector(-Half, -Half, Low - 600.0), FVector(Half, Half, High + 600.0));
	ENQUEUE_RENDER_COMMAND(CSCityGroundCount)([Job](FRHICommandListImmediate& RHICmdList) { Job->RunCount(RHICmdList); });
	AddGpuWrite(Job);
}

FGroundLayout LayoutGround(const FGroundKitShape& Kit, const FGroundTile& Tile, const TSharedPtr<FFacadeFieldGpu>& Field)
{
	FGroundLayout Out;
	const TSharedRef<FGroundJob> Job = MakeShared<FGroundJob>();
	CSCityGround_Inputs(Kit, Tile, *Job);
	Job->Field = Field;
	Job->Gpu = MakeShared<FFacadeGpu>();
	Job->Serial = 1;
	Job->Gpu->Latest = 1;
	Job->bReadRows = true;
	ENQUEUE_RENDER_COMMAND(CSCityGroundLayout)([Job](FRHICommandListImmediate& RHICmdList)
	{
		Job->RunCount(RHICmdList);
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && Job->State.load() == 0; Round++)
		{
			Job->Look(RHICmdList);
			if (Job->State.load() == 0) FPlatformProcess::Sleep(0.001f);
		}
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Slot = 0; Slot < GroundSlots; Slot++)
		{
			FRHIGPUBufferReadback* Readback = Job->RowsReadback[Slot];
			if (!Readback) continue;
			for (int32 Round = 0; Round < 1000 && !Readback->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
			const uint32 Rows = Job->Counts[Slot] * CS_GPU_INSTANCED_ROW_FLOAT4S;
			if (const void* Data = Readback->Lock(Rows * sizeof(FVector4f)))
			{
				Job->Rows[Slot].SetNumUninitialized(int32(Rows));
				FMemory::Memcpy(Job->Rows[Slot].GetData(), Data, Rows * sizeof(FVector4f));
				Readback->Unlock();
			}
		}
		if (FRHIGPUBufferReadback* Readback = Job->EdgesReadback)
		{
			for (int32 Round = 0; Round < 1000 && !Readback->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
			const uint32 Rows = Job->NumEdgePieces() * CSCityGround_EdgeFloat4s;
			if (const void* Data = Readback->Lock(Rows * sizeof(FVector4f)))
			{
				Job->EdgeRows.SetNumUninitialized(int32(Rows));
				FMemory::Memcpy(Job->EdgeRows.GetData(), Data, Rows * sizeof(FVector4f));
				Readback->Unlock();
			}
		}
		if (FRHIGPUBufferReadback* Readback = Job->EdgeCounterReadback)
		{
			for (int32 Round = 0; Round < 1000 && !Readback->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
			if (const void* Data = Readback->Lock(2 * sizeof(uint32)))
			{
				FMemory::Memcpy(Job->EdgeWritten, Data, 2 * sizeof(uint32));
				Readback->Unlock();
			}
		}
	});
	FlushRenderingCommands();
	for (int32 Slot = 0; Slot < GroundSlots; Slot++)
	{
		Out.Counts[Slot] = Job->Counts[Slot];
		const TArray<FVector4f>& Rows = Job->Rows[Slot];
		const FBox& Bounds = Kit.Bounds[Slot];
		for (int32 Row = 0; Row + CS_GPU_INSTANCED_ROW_FLOAT4S <= Rows.Num(); Row += CS_GPU_INSTANCED_ROW_FLOAT4S)
		{
			const FVector X(Rows[Row]), Y(Rows[Row + 1]), Z(Rows[Row + 2]), O(Rows[Row + 3]);
			FBox Box(ForceInit);
			for (int32 Corner = 0; Corner < 8; Corner++)
			{
				const FVector M((Corner & 1) ? Bounds.Max.X : Bounds.Min.X, (Corner & 2) ? Bounds.Max.Y : Bounds.Min.Y, (Corner & 4) ? Bounds.Max.Z : Bounds.Min.Z);
				Box += X * M.X + Y * M.Y + Z * M.Z + O + Job->Origin;
			}
			Out.Boxes[Slot].Add(Box);
			Out.Frames[Slot].Add(FMatrix(X, Y, Z, O + Job->Origin));
		}
	}
	// The mesh's pieces as the write listed them, in the world: the faces, then each piece of the tops by its four corners.
	const FVector2D Middle(Job->Origin);
	const uint32 Listed = uint32(Job->EdgeRows.Num()) / CSCityGround_EdgeFloat4s;
	const uint32 NumWalls = FMath::Min(Job->EdgeWritten[0], Job->Walls());
	for (uint32 Index = 0; Index < NumWalls && Index < Listed; Index++)
	{
		const FVector4f* Row = &Job->EdgeRows[int32(Index * CSCityGround_EdgeFloat4s)];
		FGroundEdgePiece& Wall = Out.EdgeWalls.AddDefaulted_GetRef();
		Wall.A = FVector2D(Row[0].X, Row[0].Y) + Middle;
		Wall.B = FVector2D(Row[0].Z, Row[0].W) + Middle;
		Wall.TopA = Row[1].X;
		Wall.TopB = Row[1].Y;
		Wall.BottomA = Row[1].Z;
		Wall.BottomB = Row[1].W;
		Wall.Facing = FVector2D(Row[2].X, Row[2].Y).GetSafeNormal();
	}
	const uint32 NumSurfaces = FMath::Min(Job->EdgeWritten[1], Job->Surfaces());
	for (uint32 Index = 0; Index < NumSurfaces && Job->Walls() + Index < Listed; Index++)
	{
		const FVector4f* Row = &Job->EdgeRows[int32((Job->Walls() + Index) * CSCityGround_EdgeFloat4s)];
		const FVector Corner[4] = { FVector(FVector2D(Row[0].X, Row[0].Y) + Middle, Row[2].X), FVector(FVector2D(Row[0].Z, Row[0].W) + Middle, Row[2].Y),
			FVector(FVector2D(Row[1].X, Row[1].Y) + Middle, Row[2].Z), FVector(FVector2D(Row[1].Z, Row[1].W) + Middle, Row[2].W) };
		Out.TopCorners.Append(Corner, 4);
	}
	return Out;
}

FGroundMeshData MeshGround(const FGroundKitShape& Kit, const FGroundTile& Tile, const TSharedPtr<FFacadeFieldGpu>& Field)
{
	FGroundMeshData Out;
	const TSharedRef<FGroundJob> Job = MakeShared<FGroundJob>();
	CSCityGround_Inputs(Kit, Tile, *Job);
	Job->Field = Field;
	Job->Gpu = MakeShared<FFacadeGpu>();
	Job->Serial = 1;
	Job->Gpu->Latest = 1;
	ENQUEUE_RENDER_COMMAND(CSCityGroundMeshForTest)([Job, &Out](FRHICommandListImmediate& RHICmdList)
	{
		Job->RunCount(RHICmdList);
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && Job->State.load() == 0; Round++)
		{
			Job->Look(RHICmdList);
			if (Job->State.load() == 0) FPlatformProcess::Sleep(0.001f);
		}
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		if (Job->State.load() != 1 || !Job->Edges || !Job->EdgeCounter) return;
		const uint32 Walls = Job->Walls();
		const uint32 Surfaces = Job->Surfaces();
		const uint32 Vertices = CSCityGround_MeshVertices(Walls, Surfaces);
		const uint32 Indices = CSCityGround_MeshIndices(Walls, Surfaces);
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityGround.MeshForTest"));
		auto Stream = [&GraphBuilder](uint32 Count, const TCHAR* Name)
		{
			FRDGBufferDesc Desc = FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), FMath::Max(Count, 1u));
			Desc.Usage |= EBufferUsageFlags::SourceCopy;
			return GraphBuilder.CreateBuffer(Desc, Name);
		};
		FGroundMeshTargets Targets;
		Targets.Positions = Stream(Vertices * 3u, TEXT("CSCityGround.TestPositions"));
		Targets.Tangents = Stream(Vertices * 2u, TEXT("CSCityGround.TestTangents"));
		Targets.TexCoords = Stream(Vertices * 2u, TEXT("CSCityGround.TestTexCoords"));
		Targets.Colors = Stream(Vertices, TEXT("CSCityGround.TestColors"));
		Targets.Indices = Stream(Indices, TEXT("CSCityGround.TestIndices"));
		Targets.MaterialIds = Stream(Indices / 3u, TEXT("CSCityGround.TestMaterialIds"));
		Targets.Counters = Stream(2u, TEXT("CSCityGround.TestCounters"));
		Targets.VertexCapacity = Vertices;
		Targets.IndexCapacity = Indices;
		CSCityGround_AddMeshPasses(GraphBuilder, GraphBuilder.RegisterExternalBuffer(Job->Edges, TEXT("CSCityGround.MeshEdges")), GraphBuilder.RegisterExternalBuffer(Job->EdgeCounter, TEXT("CSCityGround.MeshEdgeCounter")),
			Walls, Surfaces, Job->Origin, double(Job->TileSize), Targets);
		FRHIGPUBufferReadback PositionsBack(TEXT("CSCityGround.TestPositionsReadback"));
		FRHIGPUBufferReadback TangentsBack(TEXT("CSCityGround.TestTangentsReadback"));
		FRHIGPUBufferReadback IndicesBack(TEXT("CSCityGround.TestIndicesReadback"));
		FRHIGPUBufferReadback MaterialsBack(TEXT("CSCityGround.TestMaterialIdsReadback"));
		FRHIGPUBufferReadback CountersBack(TEXT("CSCityGround.TestCountersReadback"));
		AddEnqueueCopyPass(GraphBuilder, &PositionsBack, Targets.Positions, Vertices * 3u * sizeof(float));
		AddEnqueueCopyPass(GraphBuilder, &TangentsBack, Targets.Tangents, Vertices * 2u * sizeof(uint32));
		AddEnqueueCopyPass(GraphBuilder, &IndicesBack, Targets.Indices, Indices * sizeof(uint32));
		AddEnqueueCopyPass(GraphBuilder, &MaterialsBack, Targets.MaterialIds, (Indices / 3u) * sizeof(uint32));
		AddEnqueueCopyPass(GraphBuilder, &CountersBack, Targets.Counters, 2u * sizeof(uint32));
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (FRHIGPUBufferReadback* Back : { &PositionsBack, &TangentsBack, &IndicesBack, &MaterialsBack, &CountersBack }) for (int32 Round = 0; Round < 1000 && !Back->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		uint32 Counts[2] = {};
		if (const void* Data = CountersBack.Lock(2u * sizeof(uint32)))
		{
			FMemory::Memcpy(Counts, Data, 2u * sizeof(uint32));
			CountersBack.Unlock();
		}
		const uint32 NumVertices = FMath::Min(Counts[0], Vertices);
		const uint32 NumIndices = FMath::Min(Counts[1], Indices) / 3u * 3u;
		if (const float* Data = static_cast<const float*>(PositionsBack.Lock(Vertices * 3u * sizeof(float))))
		{
			for (uint32 V = 0; V < NumVertices; V++) Out.Positions.Add(FVector3f(Data[V * 3u], Data[V * 3u + 1u], Data[V * 3u + 2u]) + FVector3f(Job->Origin));
			PositionsBack.Unlock();
		}
		if (const uint32* Data = static_cast<const uint32*>(TangentsBack.Lock(Vertices * 2u * sizeof(uint32))))
		{
			// As the shader's PackSnorm8888: x in the lowest byte.
			auto Unpack = [](uint32 Packed) { return FVector3f(float(int8(Packed & 0xFF)), float(int8((Packed >> 8) & 0xFF)), float(int8((Packed >> 16) & 0xFF))) / 127.0f; };
			for (uint32 V = 0; V < NumVertices; V++) Out.Normals.Add(Unpack(Data[V * 2u + 1u]));
			TangentsBack.Unlock();
		}
		if (const uint32* Data = static_cast<const uint32*>(IndicesBack.Lock(Indices * sizeof(uint32))))
		{
			Out.Indices.Append(Data, int32(NumIndices));
			IndicesBack.Unlock();
		}
		if (const uint32* Data = static_cast<const uint32*>(MaterialsBack.Lock((Indices / 3u) * sizeof(uint32))))
		{
			Out.Materials.Append(Data, int32(NumIndices / 3u));
			MaterialsBack.Unlock();
		}
	});
	FlushRenderingCommands();
	return Out;
}

TArray<double> GroundHeights(const FGroundKitShape& Kit, const FGroundTile& Tile, const TArray<FVector2D>& Points, const TSharedPtr<FFacadeFieldGpu>& Field)
{
	TArray<double> Out;
	if (Points.Num() == 0) return Out;
	const TSharedRef<FGroundJob> Job = MakeShared<FGroundJob>();
	CSCityGround_Inputs(Kit, Tile, *Job);
	Job->Field = Field;
	TArray<FVector4f> Query;
	for (const FVector2D& P : Points) Query.Add(FVector4f(float(P.X - Job->Origin.X), float(P.Y - Job->Origin.Y), 0.0f, 0.0f));
	TArray<float> Heights;
	ENQUEUE_RENDER_COMMAND(CSCityGroundQuery)([Job, Query = MoveTemp(Query), &Heights](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityGround.Query"));
		FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(float), uint32(Query.Num()));
		Desc.Usage |= EBufferUsageFlags::SourceCopy;
		FRDGBufferRef Buffer = GraphBuilder.CreateBuffer(Desc, TEXT("CSCityGround.QueryHeights"));
		FCSCityGroundQueryCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGroundQueryCS::FParameters>();
		Job->FillCommon(GraphBuilder, Params->Common);
		Params->GroundQueryPoints = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Query, TEXT("CSCityGround.QueryPoints"), false, true).SRV;
		Params->GroundQueryHeights = GraphBuilder.CreateUAV(Buffer);
		Params->GroundNumQuery = uint32(Query.Num());
		TShaderMapRef<FCSCityGroundQueryCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGround.Query"), Shader, Params, FComputeShaderUtils::GetGroupCount(Query.Num(), 64));
		FRHIGPUBufferReadback Readback(TEXT("CSCityGround.QueryReadback"));
		AddEnqueueCopyPass(GraphBuilder, &Readback, Buffer, sizeof(float) * Query.Num());
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !Readback.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const void* Data = Readback.Lock(sizeof(float) * Query.Num()))
		{
			Heights.SetNumUninitialized(Query.Num());
			FMemory::Memcpy(Heights.GetData(), Data, sizeof(float) * Query.Num());
			Readback.Unlock();
		}
	});
	FlushRenderingCommands();
	for (const float Height : Heights) Out.Add(double(Height));
	return Out;
}
}
