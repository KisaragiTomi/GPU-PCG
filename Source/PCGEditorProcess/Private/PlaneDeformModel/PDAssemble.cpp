#include "PlaneDeformModel/PDAssemble.h"

#include "GlobalShader.h"
#include "PlaneDeformModel/PDModelPackage.h"
#include "PlaneDeformModel/PDTerrain.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "ShaderParameterStruct.h"

namespace PlaneDeformModel
{
	BEGIN_SHADER_PARAMETER_STRUCT(FAssembleParameters, )
		SHADER_PARAMETER(FIntVector, Crop)
		SHADER_PARAMETER(FIntVector, Lo)
		SHADER_PARAMETER(FVector3f, Origin)
		SHADER_PARAMETER(float, Voxel)
		SHADER_PARAMETER(FIntPoint, GridSize)
		SHADER_PARAMETER(float, HeightScale)
		SHADER_PARAMETER(float, AltitudeScale)
		SHADER_PARAMETER(uint32, RowCount)
		SHADER_PARAMETER(int32, Axis)
		SHADER_PARAMETER(int32, CellsSize)
		SHADER_PARAMETER(FVector2f, CellsOrigin)
		SHADER_PARAMETER(float, FlowScale)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Columns0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Columns1)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, Cells)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<PDRow>, Rows)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, SurfacePoints)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int2>, SurfaceRange)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FlowPoints)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FlowDirections)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int2>, FlowRange)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float>, Output)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Below)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Barrier)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Reach)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, FlowSum)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Changed)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, SweepArgs)
		RDG_BUFFER_ACCESS(IndirectArgs, ERHIAccess::IndirectArgs)
	END_SHADER_PARAMETER_STRUCT()

#define PD_ASSEMBLE_SHADER(Name, Entry) \
	class Name : public FGlobalShader \
	{ \
		DECLARE_GLOBAL_SHADER(Name); \
		SHADER_USE_PARAMETER_STRUCT(Name, FGlobalShader); \
		using FParameters = FAssembleParameters; \
		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& P) { return IsFeatureLevelSupported(P.Platform, ERHIFeatureLevel::SM6); } \
	}; \
	IMPLEMENT_GLOBAL_SHADER(Name, "/Plugin/PCGPlugins/Shaders/Private/PlaneDeformModel/PDAssemble.usf", Entry, SF_Compute);

	PD_ASSEMBLE_SHADER(FPDTerrainCS, "TerrainCS")
	PD_ASSEMBLE_SHADER(FPDStampCS, "StampCS")
	PD_ASSEMBLE_SHADER(FPDSeedCS, "SeedCS")
	PD_ASSEMBLE_SHADER(FPDSweepArgsCS, "SweepArgsCS")
	PD_ASSEMBLE_SHADER(FPDSweepCS, "SweepCS")
	PD_ASSEMBLE_SHADER(FPDSolidCS, "SolidCS")
	PD_ASSEMBLE_SHADER(FPDFlowCS, "FlowCS")
	PD_ASSEMBLE_SHADER(FPDFlowNormalizeCS, "FlowNormalizeCS")
#undef PD_ASSEMBLE_SHADER

	namespace
	{
		constexpr float FlowScale = 65536.f;
		constexpr float HeightScale = 32.f, AltitudeScale = 500.f;     // level meta height_scale, ds_model.ALTITUDE_SCALE

		template<typename TShader>
		void AddPass(FRDGBuilder& Graph, const TCHAR* Name, const FAssembleParameters& Base, FIntVector Groups, FRDGBufferRef Indirect = nullptr, uint32 Offset = 0)
		{
			TShaderMapRef<TShader> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FAssembleParameters* P = Graph.AllocParameters<FAssembleParameters>();
			*P = Base;
			P->IndirectArgs = Indirect;
			if (Indirect) FComputeShaderUtils::AddPass(Graph, RDG_EVENT_NAME("PlaneDeformModel.%s", Name), ERDGPassFlags::Compute, Shader, P, Indirect, Offset);
			else FComputeShaderUtils::AddPass(Graph, RDG_EVENT_NAME("PlaneDeformModel.%s", Name), ERDGPassFlags::Compute, Shader, P, Groups);
		}
	}

	FRow MakeRow(const FVector3d& Position, const FQuat4d& Rotation, int32 Geo, int32 Class)
	{
		const FMatrix44d M = Rotation.GetNormalized().ToMatrix();
		// FMatrix rows are the images of the basis vectors (row vector convention): column k of the rotation is row k.
		FRow Row;
		Row.R0 = FVector4f(float(M.M[0][0]), float(M.M[1][0]), float(M.M[2][0]), float(Position.X));
		Row.R1 = FVector4f(float(M.M[0][1]), float(M.M[1][1]), float(M.M[2][1]), float(Position.Y));
		Row.R2 = FVector4f(float(M.M[0][2]), float(M.M[1][2]), float(M.M[2][2]), float(Position.Z));
		Row.Info = FIntVector4(Geo, Class, 0, 0);
		return Row;
	}

	FTerrainBuffers UploadTerrain(FRDGBuilder& Graph, const FTileTerrain& Terrain)
	{
		FTerrainBuffers Out;
		Out.Columns0 = CreateStructuredBuffer(Graph, TEXT("PD.Columns0"), Terrain.Columns0);
		Out.Columns1 = CreateStructuredBuffer(Graph, TEXT("PD.Columns1"), Terrain.Columns1);
		Out.Cells = CreateStructuredBuffer(Graph, TEXT("PD.Cells"), Terrain.Cells);
		return Out;
	}

	void AddAssemblePasses(FRDGBuilder& Graph, const FPackage& Package, const FTileTerrain& Terrain, const FTerrainBuffers& TerrainBuffers,
		FRDGBufferRef Rows, uint32 RowCount, const FIntVector& Lo, FRDGBufferRef Output, int32 FillIterations)
	{
		RDG_EVENT_SCOPE(Graph, "PlaneDeformModel.Assemble");
		const FIntVector Crop(FTileTerrain::CropX, FTileTerrain::CropY, FTileTerrain::CropZ);
		const uint32 Voxels = uint32(Crop.X*Crop.Y*Crop.Z);
		const FGpuTables Tables = Package.RegisterTables(Graph);
		FRDGBufferRef Below = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, Voxels), TEXT("PD.Below"));
		FRDGBufferRef Barrier = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, Voxels), TEXT("PD.Barrier"));
		FRDGBufferRef Reach = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, Voxels), TEXT("PD.Reach"));
		FRDGBufferRef FlowSum = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, 7*Voxels), TEXT("PD.FlowSum"));
		FRDGBufferRef Changed = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, 1), TEXT("PD.Changed"));
		FRDGBufferRef Args = Graph.CreateBuffer(FRDGBufferDesc::CreateIndirectDesc<FRHIDispatchIndirectParameters>(3), TEXT("PD.SweepArgs"));
		if (!Rows) Rows = CreateStructuredBuffer(Graph, TEXT("PD.NoRows"), TArray<FRow>{FRow{}});

		FAssembleParameters Base;
		Base.Crop = Crop;
		Base.Lo = Lo;
		Base.Origin = Terrain.Origin;
		Base.Voxel = FTileTerrain::Voxel;
		Base.GridSize = FIntPoint(Terrain.Shape.X, Terrain.Shape.Y);
		Base.HeightScale = HeightScale;
		Base.AltitudeScale = AltitudeScale;
		Base.RowCount = RowCount;
		Base.Axis = 0;
		Base.CellsSize = Terrain.Extent;
		Base.CellsOrigin = FVector2f(-Terrain.Extent*.5f, -Terrain.Extent*.5f);
		Base.FlowScale = FlowScale;
		Base.Columns0 = Graph.CreateSRV(TerrainBuffers.Columns0);
		Base.Columns1 = Graph.CreateSRV(TerrainBuffers.Columns1);
		Base.Cells = Graph.CreateSRV(TerrainBuffers.Cells);
		Base.Rows = Graph.CreateSRV(Rows);
		Base.SurfacePoints = Graph.CreateSRV(Tables.SurfacePoints);
		Base.SurfaceRange = Graph.CreateSRV(Tables.SurfaceRange);
		Base.FlowPoints = Graph.CreateSRV(Tables.FlowPoints);
		Base.FlowDirections = Graph.CreateSRV(Tables.FlowDirections);
		Base.FlowRange = Graph.CreateSRV(Tables.FlowRange);
		Base.Output = Graph.CreateUAV(Output, PF_R32_FLOAT);
		Base.Below = Graph.CreateUAV(Below);
		Base.Barrier = Graph.CreateUAV(Barrier);
		Base.Reach = Graph.CreateUAV(Reach);
		Base.FlowSum = Graph.CreateUAV(FlowSum);
		Base.Changed = Graph.CreateUAV(Changed);
		Base.SweepArgs = Graph.CreateUAV(Args, PF_R32_UINT);

		const FIntVector VoxelGroups(FMath::DivideAndRoundUp(Voxels, 256u), 1, 1), RowGroups(FMath::Max(1u, RowCount), 1, 1);
		AddPass<FPDTerrainCS>(Graph, TEXT("Terrain"), Base, VoxelGroups);
		AddPass<FPDStampCS>(Graph, TEXT("Stamp"), Base, RowGroups);
		AddPass<FPDFlowCS>(Graph, TEXT("Flow"), Base, RowGroups);
		AddPass<FPDFlowNormalizeCS>(Graph, TEXT("FlowNormalize"), Base, VoxelGroups);
		AddPass<FPDSeedCS>(Graph, TEXT("Seed"), Base, VoxelGroups);
		for (int32 Iteration = 0; Iteration < FillIterations; ++Iteration)
		{
			AddPass<FPDSweepArgsCS>(Graph, TEXT("SweepArgs"), Base, FIntVector(1, 1, 1));
			for (int32 Axis = 0; Axis < 3; ++Axis)
			{
				FAssembleParameters Sweep = Base;
				Sweep.Axis = Axis;
				Sweep.SweepArgs = nullptr;            // bound as this pass's indirect arguments instead
				AddPass<FPDSweepCS>(Graph, TEXT("Sweep"), Sweep, FIntVector::ZeroValue, Args, Axis*sizeof(FRHIDispatchIndirectParameters));
			}
		}
		AddPass<FPDSolidCS>(Graph, TEXT("Solid"), Base, VoxelGroups);
	}
}
