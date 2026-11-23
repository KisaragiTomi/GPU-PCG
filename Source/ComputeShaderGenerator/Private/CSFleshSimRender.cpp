#include "CSFleshSimRender.h"

#include "CSFleshLayout.ush"   // CS_FLESH_*（与 CSFleshSim.usf 同一份）
#include "CSMesh.h"

#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "RHIGPUReadback.h"
#include "ShaderParameterStruct.h"

// -----------------------------------------------------------------------------
// Shaders (Shaders/Private/CSFleshSim.usf)
// -----------------------------------------------------------------------------

namespace
{
// Unity/jumbo 构建共享 TU：file-local 名字一律带 CSFlesh_ 前缀。
constexpr uint32 CSFlesh_GroupSize = 64;
}

#define CSFLESH_SHADER_BODY(ShaderClass) \
	DECLARE_GLOBAL_SHADER(ShaderClass); \
	SHADER_USE_PARAMETER_STRUCT(ShaderClass, FGlobalShader); \
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) \
	{ \
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); \
	} \
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment) \
	{ \
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment); \
		OutEnvironment.SetDefine(TEXT("THREADGROUPSIZE_X"), CSFlesh_GroupSize); \
	}

class FCSFleshBinTrianglesCS : public FGlobalShader
{
	CSFLESH_SHADER_BODY(FCSFleshBinTrianglesCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Positions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, SurfTris)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RW_GridCounts)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RW_GridEntries)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RW_Status)
		SHADER_PARAMETER(uint32, NumSurfTris)
		SHADER_PARAMETER(uint32, NumBuckets)
		SHADER_PARAMETER(float, InvCellSize)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSFleshDetectCS : public FGlobalShader
{
	CSFLESH_SHADER_BODY(FCSFleshDetectCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Positions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint2>, SurfVerts)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, SurfTris)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, GridCounts)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, GridEntries)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RW_VTCounts)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RW_VTList)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RW_TVCounts)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RW_TVList)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RW_MinDistBits)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RW_Status)
		SHADER_PARAMETER(uint32, NumSurfVerts)
		SHADER_PARAMETER(uint32, NumBuckets)
		SHADER_PARAMETER(float, InvCellSize)
		SHADER_PARAMETER(float, QueryRadius)
		SHADER_PARAMETER(float, RecordRadius)
		SHADER_PARAMETER(float, CornerRadius)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSFleshSortTVCS : public FGlobalShader
{
	CSFLESH_SHADER_BODY(FCSFleshSortTVCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, TVCounts)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RW_TVList)
		SHADER_PARAMETER(uint32, NumSurfTris)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSFleshBoundsCS : public FGlobalShader
{
	CSFLESH_SHADER_BODY(FCSFleshBoundsCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Positions)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RW_MinDistBits)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_DetectPositions)
		SHADER_PARAMETER(uint32, NumParticles)
		SHADER_PARAMETER(float, QueryRadius)
		SHADER_PARAMETER(float, BoundScale)
		SHADER_PARAMETER(float, MinBound)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSFleshPredictCS : public FGlobalShader
{
	CSFLESH_SHADER_BODY(FCSFleshPredictCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_Positions)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_PrevPositions)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_InertiaTargets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Velocities)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, DetectPositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ParticleBody)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RestPositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, BodyAnim)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ParticleRegions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float2>, RegionWeights)
		SHADER_PARAMETER(uint32, NumParticles)
		SHADER_PARAMETER(float, SubstepDt)
		SHADER_PARAMETER(FVector3f, Gravity)
		SHADER_PARAMETER(uint32, bTruncate)
		SHADER_PARAMETER(float, AnimAlpha1)
		SHADER_PARAMETER(uint32, bDrive)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSFleshSolveCS : public FGlobalShader
{
	CSFLESH_SHADER_BODY(FCSFleshSolveCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_Positions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PrevPositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, InertiaTargets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, DetectPositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, ContactSnapshot)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ParticleSurfSlot)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, Tets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, TetRest)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, VertexTetOffsets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, VertexTetEntries)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Materials)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, SurfTris)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, VertexTriOffsets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, VertexTriEntries)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, VTCounts)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, VTList)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, TVCounts)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, TVList)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_AllowedForces)
		SHADER_PARAMETER(FVector3f, Gravity)
		SHADER_PARAMETER(uint32, bRecordAllowed)
		SHADER_PARAMETER(uint32, ColorOffset)
		SHADER_PARAMETER(uint32, ColorCount)
		SHADER_PARAMETER(float, InvSubstepDt)
		SHADER_PARAMETER(float, InvSubstepDtSq)
		SHADER_PARAMETER(uint32, bTruncate)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Planes)
		SHADER_PARAMETER(uint32, NumPlanes)
		SHADER_PARAMETER(float, GroundStiffness)
		SHADER_PARAMETER(float, GroundFriction)
		SHADER_PARAMETER(uint32, bContacts)
		SHADER_PARAMETER(float, ContactRadius)
		SHADER_PARAMETER(float, ContactStiffness)
		SHADER_PARAMETER(float, Friction)
		SHADER_PARAMETER(float, FrictionEpsilon)
		SHADER_PARAMETER(float, MaxPenetration)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ParticleBody)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RestPositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, BodyAnim)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ParticleRegions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float2>, RegionWeights)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Capsules)
		SHADER_PARAMETER(uint32, NumCapsules)
		SHADER_PARAMETER(FVector3f, CapsuleBoundsMin)
		SHADER_PARAMETER(FVector3f, CapsuleBoundsMax)
		SHADER_PARAMETER(float, CapsuleStiffness)
		SHADER_PARAMETER(float, CapsuleFriction)
		SHADER_PARAMETER(float, AnimAlpha0)
		SHADER_PARAMETER(float, AnimAlpha1)
		SHADER_PARAMETER(uint32, bDrive)
		SHADER_PARAMETER(float, DriveLogOmegaSleep)
		SHADER_PARAMETER(float, DriveLogOmegaAwake)
		SHADER_PARAMETER(float, DriveAwakeDampingRatio)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSFleshMomentumReduceCS : public FGlobalShader
{
	CSFLESH_SHADER_BODY(FCSFleshMomentumReduceCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Positions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PrevPositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Velocities)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AllowedForces)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, BodyParticleOffsets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, BodyParticles)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, BodyFlags)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_BodyCorrections)
		SHADER_PARAMETER(float, SubstepDt)
		SHADER_PARAMETER(float, InvSubstepDt)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSFleshUpdateVelocityCS : public FGlobalShader
{
	CSFLESH_SHADER_BODY(FCSFleshUpdateVelocityCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Positions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PrevPositions)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_Velocities)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ParticleBody)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, BodyCorrections)
		SHADER_PARAMETER(uint32, bConserveMomentum)
		SHADER_PARAMETER(uint32, NumParticles)
		SHADER_PARAMETER(float, InvSubstepDt)
		SHADER_PARAMETER(FVector3f, Gravity)
		SHADER_PARAMETER(float, MaxSpeed)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSFleshAccumulateNormalsCS : public FGlobalShader
{
	CSFLESH_SHADER_BODY(FCSFleshAccumulateNormalsCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Positions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, EmbedIndices)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, EmbedWeights)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, RenderTriangles)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, RW_NormalAccum)
		SHADER_PARAMETER(uint32, NumRenderTriangles)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSFleshFinalizeNormalsCS : public FGlobalShader
{
	CSFLESH_SHADER_BODY(FCSFleshFinalizeNormalsCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, RW_NormalAccum)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_RenderNormals)
		SHADER_PARAMETER(uint32, NumRenderVertices)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSFleshWriteBackCS : public FGlobalShader
{
	CSFLESH_SHADER_BODY(FCSFleshWriteBackCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Positions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, EmbedIndices)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, EmbedWeights)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RenderNormals)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RestNormals)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, RestTangents)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float>, RW_MeshPositions)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_MeshTangents)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RW_Status)
		SHADER_PARAMETER(FVector3f, SimOrigin)
		SHADER_PARAMETER(uint32, NumRenderVertices)
	END_SHADER_PARAMETER_STRUCT()
};

#undef CSFLESH_SHADER_BODY

IMPLEMENT_GLOBAL_SHADER(FCSFleshBinTrianglesCS, "/Plugin/PCGPlugins/Shaders/Private/CSFleshSim.usf", "BinTrianglesCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSFleshDetectCS, "/Plugin/PCGPlugins/Shaders/Private/CSFleshSim.usf", "DetectCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSFleshSortTVCS, "/Plugin/PCGPlugins/Shaders/Private/CSFleshSim.usf", "SortTVCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSFleshBoundsCS, "/Plugin/PCGPlugins/Shaders/Private/CSFleshSim.usf", "BoundsCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSFleshPredictCS, "/Plugin/PCGPlugins/Shaders/Private/CSFleshSim.usf", "PredictCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSFleshSolveCS, "/Plugin/PCGPlugins/Shaders/Private/CSFleshSim.usf", "SolveCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSFleshMomentumReduceCS, "/Plugin/PCGPlugins/Shaders/Private/CSFleshSim.usf", "MomentumReduceCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSFleshUpdateVelocityCS, "/Plugin/PCGPlugins/Shaders/Private/CSFleshSim.usf", "UpdateVelocityCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSFleshAccumulateNormalsCS, "/Plugin/PCGPlugins/Shaders/Private/CSFleshSim.usf", "AccumulateNormalsCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSFleshFinalizeNormalsCS, "/Plugin/PCGPlugins/Shaders/Private/CSFleshSim.usf", "FinalizeNormalsCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSFleshWriteBackCS, "/Plugin/PCGPlugins/Shaders/Private/CSFleshSim.usf", "WriteBackCS", SF_Compute);

// -----------------------------------------------------------------------------
// Pass helpers
// -----------------------------------------------------------------------------

namespace
{
FGlobalShaderMap* CSFlesh_ShaderMap()
{
	return GetGlobalShaderMap(GMaxRHIFeatureLevel);
}

FIntVector CSFlesh_Groups(uint32 Count)
{
	return FComputeShaderUtils::GetGroupCountWrapped(int32(FMath::Max(Count, 1u)), int32(CSFlesh_GroupSize));
}

/** 空数组也建 1 个元素的 buffer（shader 参数必须绑上，计数为 0 时 shader 不去读）。 */
template <typename T>
FRDGBufferRef CSFlesh_Upload(FRDGBuilder& GraphBuilder, const TCHAR* Name, const TArray<T>& Data)
{
	if (Data.IsEmpty())
	{
		const TArray<T> Placeholder = { T() };
		return CreateStructuredBuffer(GraphBuilder, Name, Placeholder);
	}
	return CreateStructuredBuffer(GraphBuilder, Name, Data);
}

FRDGBufferRef CSFlesh_CreateUint(FRDGBuilder& GraphBuilder, const TCHAR* Name, uint32 Count)
{
	return GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), FMath::Max(Count, 1u)), Name);
}

/** 一帧里注册进图的全部 sim buffer。 */
struct FCSFleshGraphBuffers
{
	FRDGBufferRef RestPositions = nullptr;
	FRDGBufferRef ParticleRegions = nullptr;
	FRDGBufferRef BodyFlags = nullptr;
	FRDGBufferRef Positions = nullptr;
	FRDGBufferRef PrevPositions = nullptr;
	FRDGBufferRef InertiaTargets = nullptr;
	FRDGBufferRef Velocities = nullptr;
	FRDGBufferRef DetectPositions = nullptr;
	FRDGBufferRef ContactSnapshot = nullptr;
	FRDGBufferRef MinDistBits = nullptr;
	FRDGBufferRef ParticleSurfSlot = nullptr;
	FRDGBufferRef ParticleBody = nullptr;
	FRDGBufferRef BodyParticleOffsets = nullptr;
	FRDGBufferRef BodyParticles = nullptr;
	FRDGBufferRef AllowedForces = nullptr;
	FRDGBufferRef BodyCorrections = nullptr;
	FRDGBufferRef Tets = nullptr;
	FRDGBufferRef TetRest = nullptr;
	FRDGBufferRef VertexTetOffsets = nullptr;
	FRDGBufferRef VertexTetEntries = nullptr;
	FRDGBufferRef SurfVerts = nullptr;
	FRDGBufferRef SurfTris = nullptr;
	FRDGBufferRef VertexTriOffsets = nullptr;
	FRDGBufferRef VertexTriEntries = nullptr;
	FRDGBufferRef GridCounts = nullptr;
	FRDGBufferRef GridEntries = nullptr;
	FRDGBufferRef VTCounts = nullptr;
	FRDGBufferRef VTList = nullptr;
	FRDGBufferRef TVCounts = nullptr;
	FRDGBufferRef TVList = nullptr;
	FRDGBufferRef Status = nullptr;
	FRDGBufferRef EmbedIndices = nullptr;
	FRDGBufferRef EmbedWeights = nullptr;
	FRDGBufferRef RenderTriangles = nullptr;
	FRDGBufferRef NormalAccum = nullptr;
	FRDGBufferRef RenderNormals = nullptr;
	FRDGBufferRef RestNormals = nullptr;
	FRDGBufferRef RestTangents = nullptr;
};

FCSFleshGraphBuffers CSFlesh_Register(FRDGBuilder& GraphBuilder, const FCSFleshGpuState& State)
{
	FCSFleshGraphBuffers B;
	B.RestPositions = GraphBuilder.RegisterExternalBuffer(State.RestPositions, TEXT("CSFlesh.RestPositions"));
	B.ParticleRegions = GraphBuilder.RegisterExternalBuffer(State.ParticleRegions, TEXT("CSFlesh.ParticleRegions"));
	B.BodyFlags = GraphBuilder.RegisterExternalBuffer(State.BodyFlags, TEXT("CSFlesh.BodyFlags"));
	B.Positions = GraphBuilder.RegisterExternalBuffer(State.Positions, TEXT("CSFlesh.Positions"));
	B.PrevPositions = GraphBuilder.RegisterExternalBuffer(State.PrevPositions, TEXT("CSFlesh.PrevPositions"));
	B.InertiaTargets = GraphBuilder.RegisterExternalBuffer(State.InertiaTargets, TEXT("CSFlesh.InertiaTargets"));
	B.Velocities = GraphBuilder.RegisterExternalBuffer(State.Velocities, TEXT("CSFlesh.Velocities"));
	B.DetectPositions = GraphBuilder.RegisterExternalBuffer(State.DetectPositions, TEXT("CSFlesh.DetectPositions"));
	B.ContactSnapshot = GraphBuilder.RegisterExternalBuffer(State.ContactSnapshot, TEXT("CSFlesh.ContactSnapshot"));
	B.MinDistBits = GraphBuilder.RegisterExternalBuffer(State.MinDistBits, TEXT("CSFlesh.MinDistBits"));
	B.ParticleSurfSlot = GraphBuilder.RegisterExternalBuffer(State.ParticleSurfSlot, TEXT("CSFlesh.ParticleSurfSlot"));
	B.ParticleBody = GraphBuilder.RegisterExternalBuffer(State.ParticleBody, TEXT("CSFlesh.ParticleBody"));
	B.BodyParticleOffsets = GraphBuilder.RegisterExternalBuffer(State.BodyParticleOffsets, TEXT("CSFlesh.BodyParticleOffsets"));
	B.BodyParticles = GraphBuilder.RegisterExternalBuffer(State.BodyParticles, TEXT("CSFlesh.BodyParticles"));
	B.AllowedForces = GraphBuilder.RegisterExternalBuffer(State.AllowedForces, TEXT("CSFlesh.AllowedForces"));
	B.BodyCorrections = GraphBuilder.RegisterExternalBuffer(State.BodyCorrections, TEXT("CSFlesh.BodyCorrections"));
	B.Tets = GraphBuilder.RegisterExternalBuffer(State.Tets, TEXT("CSFlesh.Tets"));
	B.TetRest = GraphBuilder.RegisterExternalBuffer(State.TetRest, TEXT("CSFlesh.TetRest"));
	B.VertexTetOffsets = GraphBuilder.RegisterExternalBuffer(State.VertexTetOffsets, TEXT("CSFlesh.VertexTetOffsets"));
	B.VertexTetEntries = GraphBuilder.RegisterExternalBuffer(State.VertexTetEntries, TEXT("CSFlesh.VertexTetEntries"));
	B.SurfVerts = GraphBuilder.RegisterExternalBuffer(State.SurfVerts, TEXT("CSFlesh.SurfVerts"));
	B.SurfTris = GraphBuilder.RegisterExternalBuffer(State.SurfTris, TEXT("CSFlesh.SurfTris"));
	B.VertexTriOffsets = GraphBuilder.RegisterExternalBuffer(State.VertexTriOffsets, TEXT("CSFlesh.VertexTriOffsets"));
	B.VertexTriEntries = GraphBuilder.RegisterExternalBuffer(State.VertexTriEntries, TEXT("CSFlesh.VertexTriEntries"));
	B.GridCounts = GraphBuilder.RegisterExternalBuffer(State.GridCounts, TEXT("CSFlesh.GridCounts"));
	B.GridEntries = GraphBuilder.RegisterExternalBuffer(State.GridEntries, TEXT("CSFlesh.GridEntries"));
	B.VTCounts = GraphBuilder.RegisterExternalBuffer(State.VTCounts, TEXT("CSFlesh.VTCounts"));
	B.VTList = GraphBuilder.RegisterExternalBuffer(State.VTList, TEXT("CSFlesh.VTList"));
	B.TVCounts = GraphBuilder.RegisterExternalBuffer(State.TVCounts, TEXT("CSFlesh.TVCounts"));
	B.TVList = GraphBuilder.RegisterExternalBuffer(State.TVList, TEXT("CSFlesh.TVList"));
	B.Status = GraphBuilder.RegisterExternalBuffer(State.Status, TEXT("CSFlesh.Status"));
	B.EmbedIndices = GraphBuilder.RegisterExternalBuffer(State.EmbedIndices, TEXT("CSFlesh.EmbedIndices"));
	B.EmbedWeights = GraphBuilder.RegisterExternalBuffer(State.EmbedWeights, TEXT("CSFlesh.EmbedWeights"));
	B.RenderTriangles = GraphBuilder.RegisterExternalBuffer(State.RenderTriangles, TEXT("CSFlesh.RenderTriangles"));
	B.NormalAccum = GraphBuilder.RegisterExternalBuffer(State.NormalAccum, TEXT("CSFlesh.NormalAccum"));
	B.RenderNormals = GraphBuilder.RegisterExternalBuffer(State.RenderNormals, TEXT("CSFlesh.RenderNormals"));
	B.RestNormals = GraphBuilder.RegisterExternalBuffer(State.RestNormals, TEXT("CSFlesh.RestNormals"));
	B.RestTangents = GraphBuilder.RegisterExternalBuffer(State.RestTangents, TEXT("CSFlesh.RestTangents"));
	return B;
}

/** 两条法线 pass：渲染三角 → 定点累加，渲染顶点 → 归一化并清零累加器。setup 与每帧共用。 */
void CSFlesh_AddNormalPasses(FRDGBuilder& GraphBuilder, const FCSFleshGraphBuffers& B, const FCSFleshGpuState& State)
{
	FGlobalShaderMap* ShaderMap = CSFlesh_ShaderMap();
	{
		FCSFleshAccumulateNormalsCS::FParameters* P = GraphBuilder.AllocParameters<FCSFleshAccumulateNormalsCS::FParameters>();
		P->Positions = GraphBuilder.CreateSRV(B.Positions);
		P->EmbedIndices = GraphBuilder.CreateSRV(B.EmbedIndices);
		P->EmbedWeights = GraphBuilder.CreateSRV(B.EmbedWeights);
		P->RenderTriangles = GraphBuilder.CreateSRV(B.RenderTriangles);
		P->RW_NormalAccum = GraphBuilder.CreateUAV(B.NormalAccum);
		P->NumRenderTriangles = State.NumRenderTriangles;
		TShaderMapRef<FCSFleshAccumulateNormalsCS> Shader(ShaderMap);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSFlesh.AccumulateNormals"), Shader, P, CSFlesh_Groups(State.NumRenderTriangles));
	}
	{
		FCSFleshFinalizeNormalsCS::FParameters* P = GraphBuilder.AllocParameters<FCSFleshFinalizeNormalsCS::FParameters>();
		P->RW_NormalAccum = GraphBuilder.CreateUAV(B.NormalAccum);
		P->RW_RenderNormals = GraphBuilder.CreateUAV(B.RenderNormals);
		P->NumRenderVertices = State.NumRenderVertices;
		TShaderMapRef<FCSFleshFinalizeNormalsCS> Shader(ShaderMap);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSFlesh.FinalizeNormals"), Shader, P, CSFlesh_Groups(State.NumRenderVertices));
	}
}

/** 只登记网格的 Position 与 TangentBasis 两条流。 */
uint64 CSFlesh_MeshStreamMask(const FCSMeshResident& Resident)
{
	const int32 PositionIndex = Resident.FindStreamIndex(ECSGpuStreamRole::Position);
	const int32 TangentIndex = Resident.FindStreamIndex(ECSGpuStreamRole::TangentBasis);
	if (PositionIndex == INDEX_NONE || TangentIndex == INDEX_NONE) return 0;
	uint64 Mask = 0;
	if (PositionIndex < 64) Mask |= 1ull << PositionIndex;
	if (TangentIndex < 64) Mask |= 1ull << TangentIndex;
	return Mask;
}

/** 一帧的尾巴：法线 → 写回网格流 → 非阻塞状态回读。模拟帧与重置共用。 */
uint32 CSFlesh_AddWriteBackPasses(FRDGBuilder& GraphBuilder, FCSFleshGpuState& State, const FCSFleshGraphBuffers& B,
	FCSMeshResident& Resident, const FVector3f& SimOrigin)
{
	CSFlesh_AddNormalPasses(GraphBuilder, B, State);
	uint32 Passes = 2;

	if (State.NumRenderVertices <= Resident.VertexCapacity)
	{
		FCSMeshRenderThreadEdit Edit(GraphBuilder, Resident, CSFlesh_MeshStreamMask(Resident));
		FRDGBufferRef MeshPositions = Edit->Positions();
		FRDGBufferRef MeshTangents = Edit->Tangents();
		if (MeshPositions && MeshTangents)
		{
			FCSFleshWriteBackCS::FParameters* P = GraphBuilder.AllocParameters<FCSFleshWriteBackCS::FParameters>();
			P->Positions = GraphBuilder.CreateSRV(B.Positions);
			P->EmbedIndices = GraphBuilder.CreateSRV(B.EmbedIndices);
			P->EmbedWeights = GraphBuilder.CreateSRV(B.EmbedWeights);
			P->RenderNormals = GraphBuilder.CreateSRV(B.RenderNormals);
			P->RestNormals = GraphBuilder.CreateSRV(B.RestNormals);
			P->RestTangents = GraphBuilder.CreateSRV(B.RestTangents);
			P->RW_MeshPositions = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(MeshPositions, PF_R32_FLOAT));
			P->RW_MeshTangents = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(MeshTangents, PF_R32_UINT));
			P->RW_Status = GraphBuilder.CreateUAV(B.Status);
			P->SimOrigin = SimOrigin;
			P->NumRenderVertices = State.NumRenderVertices;
			TShaderMapRef<FCSFleshWriteBackCS> Shader(CSFlesh_ShaderMap());
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSFlesh.WriteBack"), Shader, P, CSFlesh_Groups(State.NumRenderVertices));
			++Passes;
		}
	}

	// 非阻塞的状态回读：上一份还在途就跳过这一帧
	if (!State.StatusReadback)
	{
		State.StatusReadback = new FRHIGPUBufferReadback(TEXT("CSFlesh.StatusReadback"));
		AddEnqueueCopyPass(GraphBuilder, State.StatusReadback, B.Status, sizeof(uint32) * CS_FLESH_STATUS_UINTS);
	}
	return Passes;
}

/** 把落地的状态回读收进原子量；没落地就下一帧再看。 */
void CSFlesh_PollStatus(FCSFleshGpuState& State)
{
	if (!State.StatusReadback || !State.StatusReadback->IsReady()) return;
	if (const uint32* Values = static_cast<const uint32*>(State.StatusReadback->Lock(sizeof(uint32) * CS_FLESH_STATUS_UINTS)))
	{
		for (int32 K = 0; K < CS_FLESH_STATUS_UINTS; ++K) State.StatusCounts[K].store(Values[K], std::memory_order_relaxed);
		State.StatusReadback->Unlock();
	}
	delete State.StatusReadback;
	State.StatusReadback = nullptr;
}

/** 检测：清格与 TV 计数 → 落格 → 查最近 → TV 排序 → 上界。在 x_t 上做。 */
uint32 CSFlesh_AddDetectionPasses(FRDGBuilder& GraphBuilder, const FCSFleshGraphBuffers& B, const FCSFleshGpuState& State,
	const FCSFleshFrameParams& Params)
{
	FGlobalShaderMap* ShaderMap = CSFlesh_ShaderMap();
	const float CellSize = FMath::Max(Params.QueryRadius, 0.1f);
	const float QueryRadius = CellSize;   // 格边长 ≥ 检测半径，27 格就够

	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.GridCounts), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.TVCounts), 0u);
	{
		FCSFleshBinTrianglesCS::FParameters* P = GraphBuilder.AllocParameters<FCSFleshBinTrianglesCS::FParameters>();
		P->Positions = GraphBuilder.CreateSRV(B.Positions);
		P->SurfTris = GraphBuilder.CreateSRV(B.SurfTris);
		P->RW_GridCounts = GraphBuilder.CreateUAV(B.GridCounts);
		P->RW_GridEntries = GraphBuilder.CreateUAV(B.GridEntries);
		P->RW_Status = GraphBuilder.CreateUAV(B.Status);
		P->NumSurfTris = State.NumSurfTris;
		P->NumBuckets = State.NumBuckets;
		P->InvCellSize = 1.0f / CellSize;
		TShaderMapRef<FCSFleshBinTrianglesCS> Shader(ShaderMap);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSFlesh.BinTriangles"), Shader, P, CSFlesh_Groups(State.NumSurfTris));
	}
	{
		FCSFleshDetectCS::FParameters* P = GraphBuilder.AllocParameters<FCSFleshDetectCS::FParameters>();
		P->Positions = GraphBuilder.CreateSRV(B.Positions);
		P->SurfVerts = GraphBuilder.CreateSRV(B.SurfVerts);
		P->SurfTris = GraphBuilder.CreateSRV(B.SurfTris);
		P->GridCounts = GraphBuilder.CreateSRV(B.GridCounts);
		P->GridEntries = GraphBuilder.CreateSRV(B.GridEntries);
		P->RW_VTCounts = GraphBuilder.CreateUAV(B.VTCounts);
		P->RW_VTList = GraphBuilder.CreateUAV(B.VTList);
		P->RW_TVCounts = GraphBuilder.CreateUAV(B.TVCounts);
		P->RW_TVList = GraphBuilder.CreateUAV(B.TVList);
		P->RW_MinDistBits = GraphBuilder.CreateUAV(B.MinDistBits);
		P->RW_Status = GraphBuilder.CreateUAV(B.Status);
		P->NumSurfVerts = State.NumSurfVerts;
		P->NumBuckets = State.NumBuckets;
		P->InvCellSize = 1.0f / CellSize;
		P->QueryRadius = QueryRadius;
		P->RecordRadius = Params.GetRecordRadius();
		// 距离 > γ·r_q/(1 − γ) 的点-三角对靠孤立上界就不会穿，不必收紧三角三个角的上界（见 DetectCS）
		const float Gamma = FMath::Clamp(Params.BoundScale, 0.01f, 0.49f);
		P->CornerRadius = FMath::Min(QueryRadius, Gamma * QueryRadius / (1.0f - Gamma));
		TShaderMapRef<FCSFleshDetectCS> Shader(ShaderMap);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSFlesh.Detect"), Shader, P, CSFlesh_Groups(State.NumSurfVerts));
	}
	{
		FCSFleshSortTVCS::FParameters* P = GraphBuilder.AllocParameters<FCSFleshSortTVCS::FParameters>();
		P->TVCounts = GraphBuilder.CreateSRV(B.TVCounts);
		P->RW_TVList = GraphBuilder.CreateUAV(B.TVList);
		P->NumSurfTris = State.NumSurfTris;
		TShaderMapRef<FCSFleshSortTVCS> Shader(ShaderMap);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSFlesh.SortTV"), Shader, P, CSFlesh_Groups(State.NumSurfTris));
	}
	{
		FCSFleshBoundsCS::FParameters* P = GraphBuilder.AllocParameters<FCSFleshBoundsCS::FParameters>();
		P->Positions = GraphBuilder.CreateSRV(B.Positions);
		P->RW_MinDistBits = GraphBuilder.CreateUAV(B.MinDistBits);
		P->RW_DetectPositions = GraphBuilder.CreateUAV(B.DetectPositions);
		P->NumParticles = State.NumParticles;
		P->QueryRadius = QueryRadius;
		P->BoundScale = FMath::Clamp(Params.BoundScale, 0.01f, 0.49f);
		P->MinBound = FMath::Max(Params.MinBound, 0.0f);
		TShaderMapRef<FCSFleshBoundsCS> Shader(ShaderMap);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSFlesh.Bounds"), Shader, P, CSFlesh_Groups(State.NumParticles));
	}
	return 6;
}
}

FCSFleshGpuState::~FCSFleshGpuState()
{
	// 回读对象只能在渲染线程删（同布料）
	if (StatusReadback && IsInRenderingThread()) delete StatusReadback;
	StatusReadback = nullptr;
}

namespace CSFleshRender
{
void InitState_RenderThread(FRHICommandListImmediate& RHICmdList, FCSFleshGpuState& State, const FCSFleshSetupData& Data, FCSMeshResident& Resident)
{
	check(IsInRenderingThread());

	State.NumParticles = uint32(Data.NumParticles);
	State.NumTets = uint32(Data.Tets.Num());
	State.NumSurfVerts = uint32(Data.SurfVerts.Num());
	State.NumSurfTris = uint32(Data.SurfTris.Num());
	State.NumRenderVertices = uint32(Data.NumRenderVertices);
	State.NumRenderTriangles = uint32(Data.RenderTriangles.Num() / 3);
	State.NumBodies = uint32(Data.NumBodies);
	State.NumRegions = uint32(FMath::Clamp(Data.NumRegions, 1, CS_FLESH_MAX_REGIONS));
	State.MaxSurfaceEdge = 0.0f;
	for (const FUintVector4& Tri : Data.SurfTris)
	{
		const FVector3f A(Data.RestPositions[Tri.X]);
		const FVector3f B(Data.RestPositions[Tri.Y]);
		const FVector3f C(Data.RestPositions[Tri.Z]);
		State.MaxSurfaceEdge = FMath::Max(State.MaxSurfaceEdge, FMath::Max3(FVector3f::Dist(A, B), FVector3f::Dist(B, C), FVector3f::Dist(C, A)));
	}
	// 桶数取表面三角数的 4 倍：溢出主要来自接触区格子本身挤（8 倍桶数照样溢出），靠 CS_FLESH_BUCKET_SLOTS 兜
	State.NumBuckets = FMath::RoundUpToPowerOfTwo(FMath::Max(State.NumSurfTris * 4u, 4096u));
	State.ColorRanges = Data.ColorRanges;
	for (std::atomic<uint32>& Count : State.StatusCounts) Count.store(0, std::memory_order_relaxed);

	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSFlesh.Setup"));
	const uint32 N = FMath::Max(State.NumParticles, 1u);
	const uint32 R = FMath::Max(State.NumRenderVertices, 1u);

	FCSFleshGraphBuffers B;
	B.RestPositions = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.RestPositions"), Data.RestPositions);
	{
		TArray<uint32> Regions = Data.ParticleRegions;
		if (Regions.Num() != Data.NumParticles) Regions.Init(0u, Data.NumParticles);
		B.ParticleRegions = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.ParticleRegions"), Regions);
		TArray<uint32> Flags = Data.BodyFlags;
		if (Flags.Num() != Data.NumBodies) Flags.Init(0u, Data.NumBodies);
		B.BodyFlags = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.BodyFlags"), Flags);
	}
	B.Positions = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.Positions"), Data.RestPositions);
	B.PrevPositions = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.PrevPositions"), Data.RestPositions);
	B.InertiaTargets = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.InertiaTargets"), Data.RestPositions);
	B.Velocities = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.Velocities"), Data.InitialVelocities);
	B.DetectPositions = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.DetectPositions"), Data.RestPositions);
	B.ContactSnapshot = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.ContactSnapshot"), Data.RestPositions);
	B.MinDistBits = CSFlesh_CreateUint(GraphBuilder, TEXT("CSFlesh.MinDistBits"), N);
	B.ParticleSurfSlot = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.ParticleSurfSlot"), Data.ParticleSurfSlot);
	B.ParticleBody = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.ParticleBody"), Data.ParticleBody);
	B.BodyParticleOffsets = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.BodyParticleOffsets"), Data.BodyParticleOffsets);
	B.BodyParticles = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.BodyParticles"), Data.BodyParticles);
	B.AllowedForces = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), N), TEXT("CSFlesh.AllowedForces"));
	B.BodyCorrections = GraphBuilder.CreateBuffer(
		FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), FMath::Max(State.NumBodies, 1u) * 3), TEXT("CSFlesh.BodyCorrections"));

	B.Tets = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.Tets"), Data.Tets);
	B.TetRest = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.TetRest"), Data.TetRest);
	B.VertexTetOffsets = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.VertexTetOffsets"), Data.VertexTetOffsets);
	B.VertexTetEntries = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.VertexTetEntries"), Data.VertexTetEntries);

	B.SurfVerts = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.SurfVerts"), Data.SurfVerts);
	B.SurfTris = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.SurfTris"), Data.SurfTris);
	B.VertexTriOffsets = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.VertexTriOffsets"), Data.VertexTriOffsets);
	B.VertexTriEntries = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.VertexTriEntries"), Data.VertexTriEntries);
	B.GridCounts = CSFlesh_CreateUint(GraphBuilder, TEXT("CSFlesh.GridCounts"), State.NumBuckets);
	B.GridEntries = CSFlesh_CreateUint(GraphBuilder, TEXT("CSFlesh.GridEntries"), State.NumBuckets * CS_FLESH_BUCKET_SLOTS);
	B.VTCounts = CSFlesh_CreateUint(GraphBuilder, TEXT("CSFlesh.VTCounts"), State.NumSurfVerts);
	B.VTList = CSFlesh_CreateUint(GraphBuilder, TEXT("CSFlesh.VTList"), State.NumSurfVerts * CS_FLESH_MAX_VT);
	B.TVCounts = CSFlesh_CreateUint(GraphBuilder, TEXT("CSFlesh.TVCounts"), State.NumSurfTris);
	B.TVList = CSFlesh_CreateUint(GraphBuilder, TEXT("CSFlesh.TVList"), State.NumSurfTris * CS_FLESH_MAX_TV);
	B.Status = CSFlesh_CreateUint(GraphBuilder, TEXT("CSFlesh.Status"), CS_FLESH_STATUS_UINTS);

	B.EmbedIndices = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.EmbedIndices"), Data.EmbedIndices);
	B.EmbedWeights = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.EmbedWeights"), Data.EmbedWeights);
	B.RenderTriangles = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.RenderTriangles"), Data.RenderTriangles);
	B.NormalAccum = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(int32), R * 3), TEXT("CSFlesh.NormalAccum"));
	TArray<FVector4f> UpNormals;
	UpNormals.Init(FVector4f(0.0f, 0.0f, 1.0f, 0.0f), int32(R));
	B.RenderNormals = CreateStructuredBuffer(GraphBuilder, TEXT("CSFlesh.RenderNormals"), UpNormals);
	B.RestNormals = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), R), TEXT("CSFlesh.RestNormals"));
	B.RestTangents = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), R * 2), TEXT("CSFlesh.RestTangents"));

	// 计数器与累加器的不变式：两次使用之间恒为零 / FLT_MAX（读完即复位）
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.MinDistBits), uint32(CS_FLESH_FLT_MAX_BITS));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.GridCounts), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.VTCounts), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.TVCounts), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.Status), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.NormalAccum), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.AllowedForces), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.BodyCorrections), 0u);

	// rest 切线基 = 网格切线流此刻的原样拷贝（含副切线符号）
	{
		FCSMeshRenderThreadEdit Edit(GraphBuilder, Resident, CSFlesh_MeshStreamMask(Resident));
		FRDGBufferRef MeshTangents = Edit->Tangents();
		const uint64 Bytes = uint64(State.NumRenderVertices) * 2u * sizeof(uint32);
		if (MeshTangents && Bytes > 0 && Bytes <= MeshTangents->Desc.GetSize())
		{
			AddCopyBufferPass(GraphBuilder, B.RestTangents, 0, MeshTangents, 0, Bytes);
		}
		else
		{
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.RestTangents), 0u);
		}
	}

	// rest 法线用运行期同一套 pass 算：rest 姿态下写回的旋转严格是恒等
	CSFlesh_AddNormalPasses(GraphBuilder, B, State);
	AddCopyBufferPass(GraphBuilder, B.RestNormals, B.RenderNormals);

	State.RestPositions = GraphBuilder.ConvertToExternalBuffer(B.RestPositions);
	State.ParticleRegions = GraphBuilder.ConvertToExternalBuffer(B.ParticleRegions);
	State.BodyFlags = GraphBuilder.ConvertToExternalBuffer(B.BodyFlags);
	State.Positions = GraphBuilder.ConvertToExternalBuffer(B.Positions);
	State.PrevPositions = GraphBuilder.ConvertToExternalBuffer(B.PrevPositions);
	State.InertiaTargets = GraphBuilder.ConvertToExternalBuffer(B.InertiaTargets);
	State.Velocities = GraphBuilder.ConvertToExternalBuffer(B.Velocities);
	State.DetectPositions = GraphBuilder.ConvertToExternalBuffer(B.DetectPositions);
	State.ContactSnapshot = GraphBuilder.ConvertToExternalBuffer(B.ContactSnapshot);
	State.MinDistBits = GraphBuilder.ConvertToExternalBuffer(B.MinDistBits);
	State.ParticleSurfSlot = GraphBuilder.ConvertToExternalBuffer(B.ParticleSurfSlot);
	State.ParticleBody = GraphBuilder.ConvertToExternalBuffer(B.ParticleBody);
	State.BodyParticleOffsets = GraphBuilder.ConvertToExternalBuffer(B.BodyParticleOffsets);
	State.BodyParticles = GraphBuilder.ConvertToExternalBuffer(B.BodyParticles);
	State.AllowedForces = GraphBuilder.ConvertToExternalBuffer(B.AllowedForces);
	State.BodyCorrections = GraphBuilder.ConvertToExternalBuffer(B.BodyCorrections);
	State.Tets = GraphBuilder.ConvertToExternalBuffer(B.Tets);
	State.TetRest = GraphBuilder.ConvertToExternalBuffer(B.TetRest);
	State.VertexTetOffsets = GraphBuilder.ConvertToExternalBuffer(B.VertexTetOffsets);
	State.VertexTetEntries = GraphBuilder.ConvertToExternalBuffer(B.VertexTetEntries);
	State.SurfVerts = GraphBuilder.ConvertToExternalBuffer(B.SurfVerts);
	State.SurfTris = GraphBuilder.ConvertToExternalBuffer(B.SurfTris);
	State.VertexTriOffsets = GraphBuilder.ConvertToExternalBuffer(B.VertexTriOffsets);
	State.VertexTriEntries = GraphBuilder.ConvertToExternalBuffer(B.VertexTriEntries);
	State.GridCounts = GraphBuilder.ConvertToExternalBuffer(B.GridCounts);
	State.GridEntries = GraphBuilder.ConvertToExternalBuffer(B.GridEntries);
	State.VTCounts = GraphBuilder.ConvertToExternalBuffer(B.VTCounts);
	State.VTList = GraphBuilder.ConvertToExternalBuffer(B.VTList);
	State.TVCounts = GraphBuilder.ConvertToExternalBuffer(B.TVCounts);
	State.TVList = GraphBuilder.ConvertToExternalBuffer(B.TVList);
	State.Status = GraphBuilder.ConvertToExternalBuffer(B.Status);
	State.EmbedIndices = GraphBuilder.ConvertToExternalBuffer(B.EmbedIndices);
	State.EmbedWeights = GraphBuilder.ConvertToExternalBuffer(B.EmbedWeights);
	State.RenderTriangles = GraphBuilder.ConvertToExternalBuffer(B.RenderTriangles);
	State.NormalAccum = GraphBuilder.ConvertToExternalBuffer(B.NormalAccum);
	State.RenderNormals = GraphBuilder.ConvertToExternalBuffer(B.RenderNormals);
	State.RestNormals = GraphBuilder.ConvertToExternalBuffer(B.RestNormals);
	State.RestTangents = GraphBuilder.ConvertToExternalBuffer(B.RestTangents);

	GraphBuilder.Execute();
}

void SimulateFrame_RenderThread(FRHICommandListImmediate& RHICmdList, FCSFleshGpuState& State, const FCSFleshFrameParams& Params, FCSMeshResident& Resident)
{
	check(IsInRenderingThread());
	if (!State.IsInitialized() || State.NumParticles == 0 || Params.Materials.Num() < int32(State.NumBodies)) return;

	CSFlesh_PollStatus(State);
	const double StartSeconds = FPlatformTime::Seconds();

	const int32 Substeps = FMath::Clamp(Params.Substeps, 1, 64);
	const int32 Iterations = FMath::Clamp(Params.Iterations, 1, 32);
	const int32 DetectEvery = FMath::Clamp(Params.DetectEvery, 1, 64);
	const float Dt = FMath::Max(Params.SubstepDt, 1e-6f);
	// 接触只在肉体之间：一块肉的时候不检测、不截断
	const bool bContacts = Params.bContacts && State.NumBodies > 1 && State.NumSurfTris > 0;
	const bool bTruncate = bContacts && Params.bTruncate;
	const bool bConserveMomentum = Params.bConserveMomentum && State.NumBodies > 0;
	// 解析平面：法线单位化，超出 CS_FLESH_MAX_PLANES 的丢掉
	TArray<FVector4f> PlaneRows;
	for (const FVector4f& Plane : Params.Planes)
	{
		if (PlaneRows.Num() >= CS_FLESH_MAX_PLANES) break;
		const FVector3f Normal(Plane.X, Plane.Y, Plane.Z);
		const float Length = Normal.Length();
		if (Length > UE_SMALL_NUMBER) PlaneRows.Add(FVector4f(Normal / Length, Plane.W / Length));
	}
	const float FrictionEpsilon = FMath::Max(Params.FrictionVelocity, 1e-3f) * Dt;

	// 动画：每块肉帧首、帧末两份 3×4 仿射；没给（或给的不够）的块按恒等补齐
	TArray<FVector4f> AnimRows = Params.BodyAnim;
	{
		const int32 Wanted = int32(State.NumBodies) * CS_FLESH_BODY_ANIM_FLOAT4S;
		const FVector4f Identity[CS_FLESH_BODY_ANIM_FLOAT4S] = {
			FVector4f(1.0f, 0.0f, 0.0f, 0.0f), FVector4f(0.0f, 1.0f, 0.0f, 0.0f), FVector4f(0.0f, 0.0f, 1.0f, 0.0f),
			FVector4f(1.0f, 0.0f, 0.0f, 0.0f), FVector4f(0.0f, 1.0f, 0.0f, 0.0f), FVector4f(0.0f, 0.0f, 1.0f, 0.0f) };
		AnimRows.SetNum(FMath::Min(AnimRows.Num(), Wanted) / CS_FLESH_BODY_ANIM_FLOAT4S * CS_FLESH_BODY_ANIM_FLOAT4S);
		while (AnimRows.Num() < Wanted) AnimRows.Append(Identity, CS_FLESH_BODY_ANIM_FLOAT4S);
	}
	// 醒睡：给了权重才开（缺的区域按全醒补齐）；没给就全部醒着、没有拉回弹簧
	const bool bDrive = !Params.RegionWeights.IsEmpty();
	TArray<FVector2f> RegionRows = Params.RegionWeights;
	RegionRows.SetNum(FMath::Min(RegionRows.Num(), int32(State.NumRegions)));
	while (RegionRows.Num() < int32(State.NumRegions)) RegionRows.Add(FVector2f(1.0f, 1.0f));
	for (FVector2f& Row : RegionRows) Row = FVector2f(FMath::Clamp(Row.X, 0.0f, 1.0f), FMath::Clamp(Row.Y, 0.0f, 1.0f));
	// 抓手胶囊：超出上限的丢掉
	TArray<FVector4f> CapsuleRows = Params.Capsules;
	CapsuleRows.SetNum(FMath::Min(CapsuleRows.Num(), CS_FLESH_MAX_CAPSULES * CS_FLESH_CAPSULE_FLOAT4S) / CS_FLESH_CAPSULE_FLOAT4S * CS_FLESH_CAPSULE_FLOAT4S);
	const uint32 NumCapsules = uint32(CapsuleRows.Num() / CS_FLESH_CAPSULE_FLOAT4S);
	// 整只手（帧首、帧末两份端点）的包围盒，外扩最大半径 + 两倍最长 rest 表面边（相邻三角上的采样点离粒子不会比它远，
	// 三角拉长一倍以内）：盒外的粒子跳过胶囊接触（法线、逐胶囊、逐三角都不做）
	const float CapsuleReach = 2.0f * State.MaxSurfaceEdge;
	FVector3f CapsuleBoundsMin(0.0f);
	FVector3f CapsuleBoundsMax(-1.0f);
	if (NumCapsules > 0u)
	{
		FBox3f Box(ForceInit);
		float MaxRadius = 0.0f;
		for (uint32 C = 0; C < NumCapsules; ++C)
		{
			for (int32 K = 0; K < CS_FLESH_CAPSULE_FLOAT4S; ++K)
			{
				const FVector4f& Row = CapsuleRows[C * CS_FLESH_CAPSULE_FLOAT4S + K];
				Box += FVector3f(Row.X, Row.Y, Row.Z);
			}
			MaxRadius = FMath::Max3(MaxRadius, CapsuleRows[C * CS_FLESH_CAPSULE_FLOAT4S + 0].W, CapsuleRows[C * CS_FLESH_CAPSULE_FLOAT4S + 2].W);
		}
		Box = Box.ExpandBy(MaxRadius + CapsuleReach);
		CapsuleBoundsMin = Box.Min;
		CapsuleBoundsMax = Box.Max;
	}
	const float LogOmegaSleep = FMath::Loge(UE_TWO_PI * FMath::Max(Params.DriveSleepFrequency, 0.01f));
	const float LogOmegaAwake = FMath::Loge(UE_TWO_PI * FMath::Max(Params.DriveAwakeFrequency, 0.01f));
	// 动量校正与拉回弹簧不兼容：睡着的粒子不解、弹簧是外力，按块守恒动量会把动画的拉力抵掉
	const bool bCorrectMomentum = bConserveMomentum && !bDrive;

	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSFlesh.Simulate"));
	FGlobalShaderMap* ShaderMap = CSFlesh_ShaderMap();
	const FCSFleshGraphBuffers B = CSFlesh_Register(GraphBuilder, State);
	FRDGBufferRef Materials = CreateStructuredBuffer(GraphBuilder, TEXT("CSFlesh.Materials"), Params.Materials);
	FRDGBufferRef Planes = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.Planes"), PlaneRows);
	FRDGBufferRef BodyAnim = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.BodyAnim"), AnimRows);
	FRDGBufferRef RegionWeights = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.RegionWeights"), RegionRows);
	FRDGBufferRef Capsules = CSFlesh_Upload(GraphBuilder, TEXT("CSFlesh.Capsules"), CapsuleRows);

	// 状态按帧计：本帧的溢出 + 写回时的非有限顶点
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.Status), 0u);

	uint32 Passes = 0;
	for (int32 Substep = 0; Substep < Substeps; ++Substep)
	{
		// 本 substep 在帧内的起止位置：动画、醒睡权重、胶囊都按它在帧首与帧末之间插值
		const float Alpha0 = float(Substep) / float(Substeps);
		const float Alpha1 = float(Substep + 1) / float(Substeps);
		if (bContacts && Substep % DetectEvery == 0)
		{
			Passes += CSFlesh_AddDetectionPasses(GraphBuilder, B, State, Params);
		}

		{
			FCSFleshPredictCS::FParameters* P = GraphBuilder.AllocParameters<FCSFleshPredictCS::FParameters>();
			P->RW_Positions = GraphBuilder.CreateUAV(B.Positions);
			P->RW_PrevPositions = GraphBuilder.CreateUAV(B.PrevPositions);
			P->RW_InertiaTargets = GraphBuilder.CreateUAV(B.InertiaTargets);
			P->Velocities = GraphBuilder.CreateSRV(B.Velocities);
			P->DetectPositions = GraphBuilder.CreateSRV(B.DetectPositions);
			P->ParticleBody = GraphBuilder.CreateSRV(B.ParticleBody);
			P->RestPositions = GraphBuilder.CreateSRV(B.RestPositions);
			P->BodyAnim = GraphBuilder.CreateSRV(BodyAnim);
			P->ParticleRegions = GraphBuilder.CreateSRV(B.ParticleRegions);
			P->RegionWeights = GraphBuilder.CreateSRV(RegionWeights);
			P->NumParticles = State.NumParticles;
			P->SubstepDt = Dt;
			P->Gravity = Params.Gravity;
			P->bTruncate = bTruncate ? 1u : 0u;
			P->AnimAlpha1 = Alpha1;
			P->bDrive = bDrive ? 1u : 0u;
			TShaderMapRef<FCSFleshPredictCS> Shader(ShaderMap);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSFlesh.Predict"), Shader, P, CSFlesh_Groups(State.NumParticles));
			++Passes;
		}

		// 接触对里「别人的」那一侧读快照，每次迭代开始时拍一次：接触耦合是迭代内 Jacobi，读的是派发前的值（逐位确定）。
		// （试过每解完一种颜色就同步这种颜色、把异色接触变成 Gauss-Seidel：派发数 179 → 267，动量漂移 0.66 → 0.67，
		// 没有收益 —— 漂移的根子在弹性求解没收敛，见动量校正。2026-11-12 Diagnostics.CollisionSweep。）
		for (int32 Iteration = 0; Iteration < Iterations; ++Iteration)
		{
			if (bContacts)
			{
				AddCopyBufferPass(GraphBuilder, B.ContactSnapshot, B.Positions);
				++Passes;
			}
			// 一种颜色一次派发：颜色之间按顺序依赖（同一个 UAV 的写后读，RDG 自己插屏障），颜色之内无冲突。
			// 对称时奇数次迭代倒着走（迭代号跨 substep 连续计，Iterations = 1 时也是一步正一步反）。
			const bool bReverse = Params.bSymmetricSweeps && ((Substep * Iterations + Iteration) & 1) != 0;
			const int32 NumColors = State.ColorRanges.Num();
			for (int32 Step = 0; Step < NumColors; ++Step)
			{
				const FIntPoint& Color = State.ColorRanges[bReverse ? NumColors - 1 - Step : Step];
				if (Color.Y <= 0) continue;
				FCSFleshSolveCS::FParameters* P = GraphBuilder.AllocParameters<FCSFleshSolveCS::FParameters>();
				P->RW_Positions = GraphBuilder.CreateUAV(B.Positions);
				P->PrevPositions = GraphBuilder.CreateSRV(B.PrevPositions);
				P->InertiaTargets = GraphBuilder.CreateSRV(B.InertiaTargets);
				P->DetectPositions = GraphBuilder.CreateSRV(B.DetectPositions);
				P->ContactSnapshot = GraphBuilder.CreateSRV(B.ContactSnapshot);
				P->ParticleSurfSlot = GraphBuilder.CreateSRV(B.ParticleSurfSlot);
				P->Tets = GraphBuilder.CreateSRV(B.Tets);
				P->TetRest = GraphBuilder.CreateSRV(B.TetRest);
				P->VertexTetOffsets = GraphBuilder.CreateSRV(B.VertexTetOffsets);
				P->VertexTetEntries = GraphBuilder.CreateSRV(B.VertexTetEntries);
				P->Materials = GraphBuilder.CreateSRV(Materials);
				P->SurfTris = GraphBuilder.CreateSRV(B.SurfTris);
				P->VertexTriOffsets = GraphBuilder.CreateSRV(B.VertexTriOffsets);
				P->VertexTriEntries = GraphBuilder.CreateSRV(B.VertexTriEntries);
				P->VTCounts = GraphBuilder.CreateSRV(B.VTCounts);
				P->VTList = GraphBuilder.CreateSRV(B.VTList);
				P->TVCounts = GraphBuilder.CreateSRV(B.TVCounts);
				P->TVList = GraphBuilder.CreateSRV(B.TVList);
				P->RW_AllowedForces = GraphBuilder.CreateUAV(B.AllowedForces);
				P->Gravity = Params.Gravity;
				P->bRecordAllowed = (bCorrectMomentum && Iteration == Iterations - 1) ? 1u : 0u;
				P->ColorOffset = uint32(Color.X);
				P->ColorCount = uint32(Color.Y);
				P->InvSubstepDt = 1.0f / Dt;
				P->InvSubstepDtSq = 1.0f / (Dt * Dt);
				P->bTruncate = bTruncate ? 1u : 0u;
				P->Planes = GraphBuilder.CreateSRV(Planes);
				P->NumPlanes = uint32(PlaneRows.Num());
				P->GroundStiffness = FMath::Max(Params.GroundStiffness, 0.0f);
				P->GroundFriction = FMath::Max(Params.GroundFriction, 0.0f);
				P->bContacts = bContacts ? 1u : 0u;
				P->ContactRadius = FMath::Max(Params.ContactRadius, 1e-3f);
				P->ContactStiffness = FMath::Max(Params.ContactStiffness, 0.0f);
				P->Friction = FMath::Max(Params.Friction, 0.0f);
				P->FrictionEpsilon = FrictionEpsilon;
				P->MaxPenetration = FMath::Max(Params.MaxPenetration, 0.0f);
				P->ParticleBody = GraphBuilder.CreateSRV(B.ParticleBody);
				P->RestPositions = GraphBuilder.CreateSRV(B.RestPositions);
				P->BodyAnim = GraphBuilder.CreateSRV(BodyAnim);
				P->ParticleRegions = GraphBuilder.CreateSRV(B.ParticleRegions);
				P->RegionWeights = GraphBuilder.CreateSRV(RegionWeights);
				P->Capsules = GraphBuilder.CreateSRV(Capsules);
				P->NumCapsules = NumCapsules;
				P->CapsuleBoundsMin = CapsuleBoundsMin;
				P->CapsuleBoundsMax = CapsuleBoundsMax;
				P->CapsuleStiffness = FMath::Max(Params.CapsuleStiffness, 0.0f);
				P->CapsuleFriction = FMath::Max(Params.CapsuleFriction, 0.0f);
				P->AnimAlpha0 = Alpha0;
				P->AnimAlpha1 = Alpha1;
				P->bDrive = bDrive ? 1u : 0u;
				P->DriveLogOmegaSleep = LogOmegaSleep;
				P->DriveLogOmegaAwake = LogOmegaAwake;
				P->DriveAwakeDampingRatio = FMath::Clamp(Params.DriveAwakeDampingRatio, 0.0f, 1.0f);
				TShaderMapRef<FCSFleshSolveCS> Shader(ShaderMap);
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSFlesh.Solve"), Shader, P, CSFlesh_Groups(uint32(Color.Y)));
				++Passes;
				if (bContacts && Params.bSyncSnapshotPerColor)
				{
					const uint64 Offset = uint64(Color.X) * sizeof(FVector4f);
					AddCopyBufferPass(GraphBuilder, B.ContactSnapshot, Offset, B.Positions, Offset, uint64(Color.Y) * sizeof(FVector4f));
					++Passes;
				}
			}
		}

		// 动量校正：每块肉一个线程组，用 SolveCS 最后一次迭代写出的「允许的力」归约出目标动量 / 角动量，
		// UpdateVelocity 把速度补过去（见 CSFleshSim.usf「动量校正」）
		if (bCorrectMomentum)
		{
			{
				FCSFleshMomentumReduceCS::FParameters* P = GraphBuilder.AllocParameters<FCSFleshMomentumReduceCS::FParameters>();
				P->Positions = GraphBuilder.CreateSRV(B.Positions);
				P->PrevPositions = GraphBuilder.CreateSRV(B.PrevPositions);
				P->Velocities = GraphBuilder.CreateSRV(B.Velocities);
				P->AllowedForces = GraphBuilder.CreateSRV(B.AllowedForces);
				P->BodyParticleOffsets = GraphBuilder.CreateSRV(B.BodyParticleOffsets);
				P->BodyParticles = GraphBuilder.CreateSRV(B.BodyParticles);
				P->BodyFlags = GraphBuilder.CreateSRV(B.BodyFlags);
				P->RW_BodyCorrections = GraphBuilder.CreateUAV(B.BodyCorrections);
				P->SubstepDt = Dt;
				P->InvSubstepDt = 1.0f / Dt;
				TShaderMapRef<FCSFleshMomentumReduceCS> Shader(ShaderMap);
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSFlesh.MomentumReduce"), Shader, P, FIntVector(int32(State.NumBodies), 1, 1));
			}
			Passes += 1;
		}

		{
			FCSFleshUpdateVelocityCS::FParameters* P = GraphBuilder.AllocParameters<FCSFleshUpdateVelocityCS::FParameters>();
			P->Positions = GraphBuilder.CreateSRV(B.Positions);
			P->PrevPositions = GraphBuilder.CreateSRV(B.PrevPositions);
			P->RW_Velocities = GraphBuilder.CreateUAV(B.Velocities);
			P->ParticleBody = GraphBuilder.CreateSRV(B.ParticleBody);
			P->BodyCorrections = GraphBuilder.CreateSRV(B.BodyCorrections);
			P->bConserveMomentum = bCorrectMomentum ? 1u : 0u;
			P->NumParticles = State.NumParticles;
			P->InvSubstepDt = 1.0f / Dt;
			P->Gravity = Params.Gravity;
			P->MaxSpeed = FMath::Max(Params.MaxSpeed, 1.0f);
			TShaderMapRef<FCSFleshUpdateVelocityCS> Shader(ShaderMap);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSFlesh.UpdateVelocity"), Shader, P, CSFlesh_Groups(State.NumParticles));
			++Passes;
		}
	}

	Passes += CSFlesh_AddWriteBackPasses(GraphBuilder, State, B, Resident, Params.SimOrigin);
	GraphBuilder.Execute();
	State.LastFramePasses.store(Passes, std::memory_order_relaxed);
	State.LastFrameRenderThreadMicroseconds.store(uint32((FPlatformTime::Seconds() - StartSeconds) * 1e6), std::memory_order_relaxed);
	State.FramesSimulated.fetch_add(1, std::memory_order_relaxed);
}

void ResetState_RenderThread(FRHICommandListImmediate& RHICmdList, FCSFleshGpuState& State, const TArray<FVector4f>& Positions,
	const TArray<FVector4f>& Velocities, FCSMeshResident& Resident, const FVector3f& SimOrigin)
{
	check(IsInRenderingThread());
	if (!State.IsInitialized() || Positions.Num() != int32(State.NumParticles) || Velocities.Num() != int32(State.NumParticles)) return;

	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSFlesh.Reset"));
	const FCSFleshGraphBuffers B = CSFlesh_Register(GraphBuilder, State);
	FRDGBufferRef UploadPositions = CreateStructuredBuffer(GraphBuilder, TEXT("CSFlesh.ResetPositions"), Positions);
	FRDGBufferRef UploadVelocities = CreateStructuredBuffer(GraphBuilder, TEXT("CSFlesh.ResetVelocities"), Velocities);
	AddCopyBufferPass(GraphBuilder, B.Positions, UploadPositions);
	AddCopyBufferPass(GraphBuilder, B.PrevPositions, UploadPositions);
	AddCopyBufferPass(GraphBuilder, B.InertiaTargets, UploadPositions);
	AddCopyBufferPass(GraphBuilder, B.DetectPositions, UploadPositions);
	AddCopyBufferPass(GraphBuilder, B.ContactSnapshot, UploadPositions);
	AddCopyBufferPass(GraphBuilder, B.Velocities, UploadVelocities);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.MinDistBits), uint32(CS_FLESH_FLT_MAX_BITS));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.VTCounts), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.TVCounts), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.Status), 0u);
	CSFlesh_AddWriteBackPasses(GraphBuilder, State, B, Resident, SimOrigin);
	GraphBuilder.Execute();
}

bool ReadbackParticleBufferSync(const FCSFleshGpuStateRef& State, TRefCountPtr<FRDGPooledBuffer> FCSFleshGpuState::* Buffer, TArray<FVector4f>& OutValues)
{
	OutValues.Reset();
	if (!IsInGameThread() || !State.IsValid()) return false;

	const uint32 NumParticles = State->NumParticles;
	if (NumParticles == 0) return false;
	const uint32 Bytes = NumParticles * sizeof(FVector4f);

	FRHIGPUBufferReadback* Readback = new FRHIGPUBufferReadback(TEXT("CSFlesh.ParticleReadback"));
	ENQUEUE_RENDER_COMMAND(CSFleshEnqueueParticleReadback)(
		[State, Readback, Bytes, Buffer](FRHICommandListImmediate& RHICmdList)
		{
			const TRefCountPtr<FRDGPooledBuffer>& Source = (*State).*Buffer;
			if (!Source.IsValid() || Source->GetSize() < Bytes) return;
			FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSFlesh.ReadbackParticles"));
			AddEnqueueCopyPass(GraphBuilder, Readback, GraphBuilder.RegisterExternalBuffer(Source), Bytes);
			GraphBuilder.Execute();
		});
	UCSMesh::CountedBlockingFlush();

	bool bRead = false;
	ENQUEUE_RENDER_COMMAND(CSFleshConsumeParticleReadback)(
		[Readback, Bytes, NumParticles, &OutValues, &bRead](FRHICommandListImmediate& RHICmdList)
		{
			if (!Readback->IsReady()) RHICmdList.SubmitAndBlockUntilGPUIdle();
			if (Readback->IsReady() && Readback->GetGPUSizeBytes() >= uint64(Bytes))
			{
				if (const FVector4f* Data = static_cast<const FVector4f*>(Readback->Lock(Bytes)))
				{
					OutValues.Append(Data, int32(NumParticles));
					Readback->Unlock();
					bRead = true;
				}
			}
			delete Readback;
		});
	UCSMesh::CountedBlockingFlush();
	return bRead;
}
}
