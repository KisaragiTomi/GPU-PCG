#pragma once

#include "GlobalShader.h"
#include "MaterialShader.h"
#include "ShaderParameterStruct.h"
#include "RenderGraphResources.h"
#include "RenderGraphUtils.h"
#include "RenderGraphBuilder.h"
#include "RenderTargetPool.h"
#include "ComputeShaderGenerateHelper.h"
#include "EngineUtils.h"
#include "GlobalDistanceFieldParameters.h"
#include "CommonRenderResources.h"
#include "Containers/DynamicRHIResourceArray.h"



#define NUM_THREADS_PER_GROUP_DIMENSION_X 32
#define NUM_THREADS_PER_GROUP_DIMENSION_Y 32
#define NUM_THREADS_PER_GROUP_DIMENSION_Z 1

namespace CSHelper
{
	// Sets the THREADGROUPSIZE_X/Y/Z defines the shaders pass to [numthreads].
	inline void SetThreadGroupSizeDefines(FShaderCompilerEnvironment& OutEnvironment, int32 SizeX, int32 SizeY, int32 SizeZ)
	{
		OutEnvironment.SetDefine(TEXT("THREADGROUPSIZE_X"), SizeX);
		OutEnvironment.SetDefine(TEXT("THREADGROUPSIZE_Y"), SizeY);
		OutEnvironment.SetDefine(TEXT("THREADGROUPSIZE_Z"), SizeZ);
	}

	// Looks up one permutation of a global shader whose permutation domain is the single dimension DimensionType.
	template<typename ShaderType, typename DimensionType>
	inline TShaderMapRef<ShaderType> CreateSingleDimensionPermutation(typename DimensionType::Type Permutation)
	{
		typename ShaderType::FPermutationDomain PermutationVector;
		PermutationVector.template Set<DimensionType>(Permutation);
		TShaderMapRef<ShaderType> ComputeShader(GetGlobalShaderMap(GMaxRHIFeatureLevel), PermutationVector);
		return ComputeShader;
	}
}

/// <summary>
///// This class carries our parameter declarations and acts as the bridge between cpp and HLSL.
/// </summary>
///


class COMPUTESHADERGENERATOR_API FConnectivityPixel : public FGlobalShader
{
public:
	enum class EConnectivityStep : uint8
	{
		CP_Init,
		CP_FindIslands,
		CP_Count,
		CP_NormalizeResult,
		CP_DrawTexture,
		MAX
	};
	class FConnectivityPixelStep : SHADER_PERMUTATION_ENUM_CLASS("CONNECTIVITYSTEP", EConnectivityStep);
	using FPermutationDomain = TShaderPermutationDomain<FConnectivityPixelStep>;

	static TShaderMapRef<FConnectivityPixel> CreateConnectivityPermutation(EConnectivityStep Permutation)
	{
		return CSHelper::CreateSingleDimensionPermutation<FConnectivityPixel, FConnectivityPixelStep>(Permutation);
	}
	//Declare this class as a global shader
	DECLARE_GLOBAL_SHADER(FConnectivityPixel);
	//Tells the engine that this shader uses a structure for its parameters
	SHADER_USE_PARAMETER_STRUCT(FConnectivityPixel, FGlobalShader);
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, InputTexture)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_ConnectivityPixel)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_DebugView)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_LabelBufferA)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_LabelBufferB)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_SaveBuffer)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<int32>, RW_LabelCounters)
		SHADER_PARAMETER(int, Channel)
		SHADER_PARAMETER(int, PieceNum)
		// SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_LabelCounters)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_NormalizeCounter)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, RW_ResultBuffer)

		SHADER_PARAMETER_SAMPLER(SamplerState, Sampler)
	END_SHADER_PARAMETER_STRUCT()
public:
	//Called by the engine to determine which permutations to compile for this shader
	CSGEN_SHADER_PERM_ALWAYS()
	//Modifies the compilations environment of the shader
	static inline void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);

		//We're using it here to add some preprocessor defines. That way we don't have to change both C++ and HLSL code 
		// when we change the value for NUM_THREADS_PER_GROUP_DIMENSION
	
		CSHelper::SetThreadGroupSizeDefines(OutEnvironment, NUM_THREADS_PER_GROUP_DIMENSION_X, NUM_THREADS_PER_GROUP_DIMENSION_Y, NUM_THREADS_PER_GROUP_DIMENSION_Z);
		static const TCHAR* ShaderSourceModeDefineName[] =
		{
			TEXT("CONNECTIVITYSTEP_CP_Init"),
			TEXT("CONNECTIVITYSTEP_CP_FindIslands"),
			TEXT("CONNECTIVITYSTEP_CP_Count"),
			TEXT("CONNECTIVITYSTEP_CP_NormalizeResult"),
			TEXT("CONNECTIVITYSTEP_CP_DrawTexture")
		};
		static_assert(UE_ARRAY_COUNT(ShaderSourceModeDefineName) == (uint32)EConnectivityStep::MAX, "Enum doesn't match define table.");
		
		const FPermutationDomain PermutationVector(Parameters.PermutationId);
		const uint32 SourceModeIndex = static_cast<uint32>(PermutationVector.Get<FConnectivityPixelStep>());
		OutEnvironment.SetDefine(ShaderSourceModeDefineName[SourceModeIndex], 1u);
		
	}
};

// IMPLEMENT_GLOBAL_SHADER moved to ComputeShaderBasicFunction.cpp


class COMPUTESHADERGENERATOR_API FBlurTexture : public FGlobalShader
{
public:

	enum class EBlurType : uint8
	{
		BT_BLUR3X3,
		BT_BLUR7X7,
		BT_BLUR9X9,
		BT_BLUR15X15,
		BT_BLURNORMAL3X3,
		BT_BLURNORMAL7X7,
		BT_BLURNORMAL9X9,
		BT_BLURNORMAL15X15,
		MAX
	};
	class FBlurFunctionSet : SHADER_PERMUTATION_ENUM_CLASS("BLURTEXTURE", EBlurType);
	using FPermutationDomain = TShaderPermutationDomain<FBlurFunctionSet>;
	//Declare this class as a global shader
	DECLARE_GLOBAL_SHADER(FBlurTexture);
	//Tells the engine that this shader uses a structure for its parameters
	SHADER_USE_PARAMETER_STRUCT(FBlurTexture, FGlobalShader);
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, T_BlurTexture)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_BlurTexture)
		SHADER_PARAMETER(float, BlurScale)

		SHADER_PARAMETER_SAMPLER(SamplerState, Sampler)
	END_SHADER_PARAMETER_STRUCT()
public:
	//Called by the engine to determine which permutations to compile for this shader
	CSGEN_SHADER_PERM_ALWAYS()
	//Modifies the compilations environment of the shader
	static inline void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);

		//We're using it here to add some preprocessor defines. That way we don't have to change both C++ and HLSL code 
		// when we change the value for NUM_THREADS_PER_GROUP_DIMENSION
	
		CSHelper::SetThreadGroupSizeDefines(OutEnvironment, NUM_THREADS_PER_GROUP_DIMENSION_X, NUM_THREADS_PER_GROUP_DIMENSION_Y, NUM_THREADS_PER_GROUP_DIMENSION_Z);
		static const TCHAR* ShaderSourceModeDefineName[] =
		{
			TEXT("BLURTEXTURE_BT_BLUR3X3"),
			TEXT("BLURTEXTURE_BT_BLUR7X7"),
			TEXT("BLURTEXTURE_BT_BLUR9X9"),
			TEXT("BLURTEXTURE_BT_BLUR15X15"),
			TEXT("BLURTEXTURE_BT_BLURNORMAL3X3"),
			TEXT("BLURTEXTURE_BT_BLURNORMAL7X7"),
			TEXT("BLURTEXTURE_BT_BLURNORMAL9X9"),
			TEXT("BLURTEXTURE_BT_BLURNORMAL15X15"),
		};
		static_assert(UE_ARRAY_COUNT(ShaderSourceModeDefineName) == (uint32)EBlurType::MAX, "Enum doesn't match define table.");
		
		const FPermutationDomain PermutationVector(Parameters.PermutationId);
		const uint32 SourceModeIndex = static_cast<uint32>(PermutationVector.Get<FBlurFunctionSet>());
		OutEnvironment.SetDefine(ShaderSourceModeDefineName[SourceModeIndex], 1u);

		EBlurType BlurType = PermutationVector.Get<FBlurFunctionSet>();
		if (BlurType == EBlurType::BT_BLUR3X3 || BlurType == EBlurType::BT_BLURNORMAL3X3)
		{
			OutEnvironment.SetDefine(TEXT("BT_SHAREFIND"), 1);
		}
		if (BlurType == EBlurType::BT_BLUR7X7 || BlurType == EBlurType::BT_BLURNORMAL7X7)
		{
			OutEnvironment.SetDefine(TEXT("BT_SHAREFIND"), 3);
		}
		if (BlurType == EBlurType::BT_BLUR9X9 || BlurType == EBlurType::BT_BLURNORMAL9X9)
		{
			OutEnvironment.SetDefine(TEXT("BT_SHAREFIND"), 4);
		}
		if (BlurType == EBlurType::BT_BLUR15X15 || BlurType == EBlurType::BT_BLURNORMAL15X15)
		{
			OutEnvironment.SetDefine(TEXT("BT_SHAREFIND"), 7);
		}
	}
};

// IMPLEMENT_GLOBAL_SHADER moved to ComputeShaderBasicFunction.cpp

class COMPUTESHADERGENERATOR_API FUpPixelsMask : public FGlobalShader
{
public:

	//Declare this class as a global shader
	DECLARE_GLOBAL_SHADER(FUpPixelsMask);
	//Tells the engine that this shader uses a structure for its parameters
	SHADER_USE_PARAMETER_STRUCT(FUpPixelsMask, FGlobalShader);
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, T_UpPixel)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_UpPixel)
		SHADER_PARAMETER(float, UpPixelThreshold)
		SHADER_PARAMETER(int, Channel)

		SHADER_PARAMETER_SAMPLER(SamplerState, Sampler)
	END_SHADER_PARAMETER_STRUCT()
public:
	//Called by the engine to determine which permutations to compile for this shader
	CSGEN_SHADER_PERM_ALWAYS()
	//Modifies the compilations environment of the shader
	static inline void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);

		//We're using it here to add some preprocessor defines. That way we don't have to change both C++ and HLSL code 
		// when we change the value for NUM_THREADS_PER_GROUP_DIMENSION
	
		CSHelper::SetThreadGroupSizeDefines(OutEnvironment, NUM_THREADS_PER_GROUP_DIMENSION_X, NUM_THREADS_PER_GROUP_DIMENSION_Y, NUM_THREADS_PER_GROUP_DIMENSION_Z);
		
	}
};

// IMPLEMENT_GLOBAL_SHADER moved to ComputeShaderBasicFunction.cpp

class COMPUTESHADERGENERATOR_API FGeneralFunctionShader : public FGlobalShader
{
public:
	enum class EGeneralShader : uint8
	{
		GTS_ProcessMeshHeightTexture,
		GTS_BuildTextureArray,
		GTS_ConvertHeightDataToTexture,
		GTS_MaskExtendFast,
		GTS_DrawPrimHeight,
		GTS_DrawTexture16,
		MAX
	};
	class FGeneralFunctionSet : SHADER_PERMUTATION_ENUM_CLASS("GeneralFunction", EGeneralShader);
	using FPermutationDomain = TShaderPermutationDomain<FGeneralFunctionSet>;

	static TShaderMapRef<FGeneralFunctionShader> CreateShaderPermutation(EGeneralShader Permutation)
	{
		return CSHelper::CreateSingleDimensionPermutation<FGeneralFunctionShader, FGeneralFunctionSet>(Permutation);
	}
	
	//Declare this class as a global shader
	DECLARE_GLOBAL_SHADER(FGeneralFunctionShader);
	//Tells the engine that this shader uses a structure for its parameters
	SHADER_USE_PARAMETER_STRUCT(FGeneralFunctionShader, FGlobalShader);
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, T_ProcssTexture0)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, T_ProcssTexture1)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray, TA_ProcssTexture0)
	
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_ProcssTexture0)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_ProcssTexture1)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_DebugView)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float4>, RW_TextureArray0)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RWB_Float4_0)
		SHADER_PARAMETER(float, InputData0)
		SHADER_PARAMETER(int32, InputIntData0)
		SHADER_PARAMETER(int32, InputIntData1)
		SHADER_PARAMETER(FVector3f, InputVectorData0)
		SHADER_PARAMETER(FVector3f, InputVectorData1)

		SHADER_PARAMETER_SAMPLER(SamplerState, Sampler)
	END_SHADER_PARAMETER_STRUCT()
public:
	//Called by the engine to determine which permutations to compile for this shader
	CSGEN_SHADER_PERM_ALWAYS()
	//Modifies the compilations environment of the shader
	static inline void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);

		//We're using it here to add some preprocessor defines. That way we don't have to change both C++ and HLSL code 
		// when we change the value for NUM_THREADS_PER_GROUP_DIMENSION
	
		CSHelper::SetThreadGroupSizeDefines(OutEnvironment, NUM_THREADS_PER_GROUP_DIMENSION_X, NUM_THREADS_PER_GROUP_DIMENSION_Y, NUM_THREADS_PER_GROUP_DIMENSION_Z);
		
		static const TCHAR* ShaderSourceModeDefineName[] =
		{
			TEXT("GTS_PROCESSMESHHEIGHTTEXTURE"),
			TEXT("GTS_BUILDTEXTUREARRAY"),
			TEXT("GTS_CONVERTHEIGHTDATATEXTURE"),
			TEXT("GTS_MASKEXTENDFAST"),
			TEXT("GTS_DRAWPRIMHEIGHT"),
			TEXT("GTS_DRAWTEXTURE16")
		};
		static_assert(UE_ARRAY_COUNT(ShaderSourceModeDefineName) == (uint32)EGeneralShader::MAX, "Enum doesn't match define table.");
		
		const FPermutationDomain PermutationVector(Parameters.PermutationId);
		const uint32 SourceModeIndex = static_cast<uint32>(PermutationVector.Get<FGeneralFunctionSet>());
		OutEnvironment.SetDefine(ShaderSourceModeDefineName[SourceModeIndex], 1u);

	}
};

// IMPLEMENT_GLOBAL_SHADER moved to ComputeShaderBasicFunction.cpp


class COMPUTESHADERGENERATOR_API FSampleSpline : public FGlobalShader
{
public:
	enum class ESampleStep : uint8
	{
		SS_SampleSpline,
		MAX
	};
	class FSampleSplineStep : SHADER_PERMUTATION_ENUM_CLASS("GeneralFunction", ESampleStep);
	using FPermutationDomain = TShaderPermutationDomain<FSampleSplineStep>;

	static TShaderMapRef<FSampleSpline> CreateTempShaderPermutation(ESampleStep Permutation)
	{
		return CSHelper::CreateSingleDimensionPermutation<FSampleSpline, FSampleSplineStep>(Permutation);
	}
	
	//Declare this class as a global shader
	DECLARE_GLOBAL_SHADER(FSampleSpline);
	//Tells the engine that this shader uses a structure for its parameters
	SHADER_USE_PARAMETER_STRUCT(FSampleSpline, FGlobalShader);
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, T_ProcssTexture)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_SampleResult_DirMinDistRotate)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_SampleResult_GradientHeight)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_DebugView)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, RW_PointsToSampleBuffer)
	
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<int>, RW_SplinePointCount)
		SHADER_PARAMETER(int32, NumSpline)
		SHADER_PARAMETER(FVector3f, BoundsMin)
		SHADER_PARAMETER(FVector3f, BoundsSize)
		SHADER_PARAMETER_SAMPLER(SamplerState, Sampler)
	END_SHADER_PARAMETER_STRUCT()
public:
	//Called by the engine to determine which permutations to compile for this shader
	CSGEN_SHADER_PERM_ALWAYS()
	//Modifies the compilations environment of the shader
	static inline void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);

		//We're using it here to add some preprocessor defines. That way we don't have to change both C++ and HLSL code 
		// when we change the value for NUM_THREADS_PER_GROUP_DIMENSION
	
		CSHelper::SetThreadGroupSizeDefines(OutEnvironment, NUM_THREADS_PER_GROUP_DIMENSION_X, NUM_THREADS_PER_GROUP_DIMENSION_Y, NUM_THREADS_PER_GROUP_DIMENSION_Z);
		
		static const TCHAR* ShaderSourceModeDefineName[] =
		{
			TEXT("SS_SAMPLESPLINE"),
		};
		static_assert(UE_ARRAY_COUNT(ShaderSourceModeDefineName) == (uint32)ESampleStep::MAX, "Enum doesn't match define table.");
		
		const FPermutationDomain PermutationVector(Parameters.PermutationId);
		const uint32 SourceModeIndex = static_cast<uint32>(PermutationVector.Get<FSampleSplineStep>());
		OutEnvironment.SetDefine(ShaderSourceModeDefineName[SourceModeIndex], 1u);

	}
};

// IMPLEMENT_GLOBAL_SHADER moved to ComputeShaderBasicFunction.cpp


class COMPUTESHADERGENERATOR_API FSmoothSplineEval : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FSmoothSplineEval);
	SHADER_USE_PARAMETER_STRUCT(FSmoothSplineEval, FGlobalShader);
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<float4>, ControlPoints)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, RW_OutPositions)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, RW_OutTangents)
		SHADER_PARAMETER(int32, NumControlPoints)
		SHADER_PARAMETER(int32, NumSamples)
	END_SHADER_PARAMETER_STRUCT()

	CSGEN_SHADER_PERM_ALWAYS()

	static inline void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		CSHelper::SetThreadGroupSizeDefines(OutEnvironment, 64, 1, 1);
	}
};

// IMPLEMENT_GLOBAL_SHADER moved to ComputeShaderBasicFunction.cpp


class COMPUTESHADERGENERATOR_API FGlobalDistanceFieldForCS : public FGlobalShader
{
public:
	enum class ESDFShader : uint8
	{
		GDF_DistanceToNearestSurface,
		GDF_SampleAtPositions,
		MAX
	};
	class FSDFSet : SHADER_PERMUTATION_ENUM_CLASS("GlobalDistanceFieldForCS", ESDFShader);
	using FPermutationDomain = TShaderPermutationDomain<FSDFSet>;

	static TShaderMapRef<FGlobalDistanceFieldForCS> CreateTempShaderPermutation(ESDFShader Permutation)
	{
		return CSHelper::CreateSingleDimensionPermutation<FGlobalDistanceFieldForCS, FSDFSet>(Permutation);
	}
	
	DECLARE_GLOBAL_SHADER(FGlobalDistanceFieldForCS);
	SHADER_USE_PARAMETER_STRUCT(FGlobalDistanceFieldForCS, FGlobalShader);
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, T_ProcssTexture0)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_OutTexture)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_ProcssTexture1)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_DebugView)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_PointsToSampleBuffer0)
		SHADER_PARAMETER(float, InputData0)
		SHADER_PARAMETER(int32, InputIntData0)
		SHADER_PARAMETER(int32, InputIntData1)
		SHADER_PARAMETER_STRUCT_INCLUDE(FGlobalDistanceFieldParameters2, GlobalDistanceFieldParameters)
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_SAMPLER(SamplerState, Sampler)
	END_SHADER_PARAMETER_STRUCT()
public:
	CSGEN_SHADER_PERM_SM5()

	static inline void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);

		CSHelper::SetThreadGroupSizeDefines(OutEnvironment, NUM_THREADS_PER_GROUP_DIMENSION_X, 1, 1);
		OutEnvironment.SetDefine(TEXT("USE_DISTANCEFIELD"), 1);
		
		static const TCHAR* ShaderSourceModeDefineName[] =
		{
			TEXT("GDF_DISTANCETONEARESTSURFACE"),
			TEXT("GDF_SAMPLEATPOSITIONS"),
		};
		static_assert(UE_ARRAY_COUNT(ShaderSourceModeDefineName) == (uint32)ESDFShader::MAX, "Enum doesn't match define table.");
		
		const FPermutationDomain PermutationVector(Parameters.PermutationId);
		const uint32 SourceModeIndex = static_cast<uint32>(PermutationVector.Get<FSDFSet>());
		OutEnvironment.SetDefine(ShaderSourceModeDefineName[SourceModeIndex], 1u);

		ESDFShader FunctionSelect = PermutationVector.Get<FSDFSet>();
		if (FunctionSelect == ESDFShader::GDF_DistanceToNearestSurface) OutEnvironment.SetDefine(TEXT("THREADGROUPSIZE_Y"), NUM_THREADS_PER_GROUP_DIMENSION_Y);
	}
};

// ─── Box GDF -> per-column cavity spans (CSR), fully on GPU ─────────
//
// Six passes share one .usf (VoxelCavitySpan.usf). All but the GDF-fill pass are
// plain buffer compute; the GDF-fill pass needs the View + GlobalDistanceField bindings.

#ifndef VOXEL_CAVITY_SCAN_BLOCK_SIZE
#define VOXEL_CAVITY_SCAN_BLOCK_SIZE 256
#endif

class COMPUTESHADERGENERATOR_API FVoxelCavityGDFFill : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FVoxelCavityGDFFill);
	SHADER_USE_PARAMETER_STRUCT(FVoxelCavityGDFFill, FGlobalShader);
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(FIntVector, VoxelGridSize)
		SHADER_PARAMETER(uint32, ColumnCount)
		SHADER_PARAMETER(FVector3f, VoxelBoxLocalMin)
		SHADER_PARAMETER(FVector3f, VoxelCellSizeLocal)
		SHADER_PARAMETER(FMatrix44f, VoxelBoxToWorld)
		SHADER_PARAMETER(float, OccupancyThreshold)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_Occupancy)
		SHADER_PARAMETER_STRUCT_INCLUDE(FGlobalDistanceFieldParameters2, GlobalDistanceFieldParameters)
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_SAMPLER(SamplerState, Sampler)
	END_SHADER_PARAMETER_STRUCT()

	CSGEN_SHADER_PERM_SM5()
	static inline void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		CSHelper::SetThreadGroupSizeDefines(OutEnvironment, 8, 8, 1);
		OutEnvironment.SetDefine(TEXT("VOXEL_GDF_FILL_OCCUPANCY"), 1);
		OutEnvironment.SetDefine(TEXT("USE_DISTANCEFIELD"), 1);
	}
};

class COMPUTESHADERGENERATOR_API FVoxelCavityCount : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FVoxelCavityCount);
	SHADER_USE_PARAMETER_STRUCT(FVoxelCavityCount, FGlobalShader);
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(FIntVector, VoxelGridSize)
		SHADER_PARAMETER(uint32, ColumnCount)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, B_Occupancy)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_ColumnSpanCount)
	END_SHADER_PARAMETER_STRUCT()

	CSGEN_SHADER_PERM_ALWAYS()
	static inline void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREADGROUPSIZE_X"), 8);
		OutEnvironment.SetDefine(TEXT("THREADGROUPSIZE_Y"), 8);
		OutEnvironment.SetDefine(TEXT("VOXEL_COUNT_CAVITY"), 1);
	}
};

class COMPUTESHADERGENERATOR_API FVoxelCavityScanBlocks : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FVoxelCavityScanBlocks);
	SHADER_USE_PARAMETER_STRUCT(FVoxelCavityScanBlocks, FGlobalShader);
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(FIntVector, VoxelGridSize)
		SHADER_PARAMETER(uint32, ColumnCount)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, B_ColumnSpanCount)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_ColumnSpanStart)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_BlockSums)
	END_SHADER_PARAMETER_STRUCT()

	CSGEN_SHADER_PERM_ALWAYS()
	static inline void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("SCAN_BLOCK_SIZE"), VOXEL_CAVITY_SCAN_BLOCK_SIZE);
		OutEnvironment.SetDefine(TEXT("VOXEL_SCAN_BLOCKS"), 1);
	}
};

class COMPUTESHADERGENERATOR_API FVoxelCavityScanBlockSums : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FVoxelCavityScanBlockSums);
	SHADER_USE_PARAMETER_STRUCT(FVoxelCavityScanBlockSums, FGlobalShader);
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(FIntVector, VoxelGridSize)
		SHADER_PARAMETER(uint32, ColumnCount)
		SHADER_PARAMETER(uint32, NumBlocks)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_BlockSums)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_TotalCount)
	END_SHADER_PARAMETER_STRUCT()

	CSGEN_SHADER_PERM_ALWAYS()
	static inline void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("SCAN_BLOCK_SIZE"), VOXEL_CAVITY_SCAN_BLOCK_SIZE);
		OutEnvironment.SetDefine(TEXT("VOXEL_SCAN_BLOCKSUMS"), 1);
	}
};

class COMPUTESHADERGENERATOR_API FVoxelCavityAddOffsets : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FVoxelCavityAddOffsets);
	SHADER_USE_PARAMETER_STRUCT(FVoxelCavityAddOffsets, FGlobalShader);
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(FIntVector, VoxelGridSize)
		SHADER_PARAMETER(uint32, ColumnCount)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, B_BlockSums)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_ColumnSpanStart)
	END_SHADER_PARAMETER_STRUCT()

	CSGEN_SHADER_PERM_ALWAYS()
	static inline void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("SCAN_BLOCK_SIZE"), VOXEL_CAVITY_SCAN_BLOCK_SIZE);
		OutEnvironment.SetDefine(TEXT("VOXEL_ADD_OFFSETS"), 1);
	}
};

class COMPUTESHADERGENERATOR_API FVoxelCavityEmit : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FVoxelCavityEmit);
	SHADER_USE_PARAMETER_STRUCT(FVoxelCavityEmit, FGlobalShader);
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(FIntVector, VoxelGridSize)
		SHADER_PARAMETER(uint32, ColumnCount)
		SHADER_PARAMETER(uint32, TotalSpanCapacity)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, B_Occupancy)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, B_ColumnSpanStart)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_Spans)
	END_SHADER_PARAMETER_STRUCT()

	CSGEN_SHADER_PERM_ALWAYS()
	static inline void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREADGROUPSIZE_X"), 8);
		OutEnvironment.SetDefine(TEXT("THREADGROUPSIZE_Y"), 8);
		OutEnvironment.SetDefine(TEXT("VOXEL_EMIT_CAVITY"), 1);
	}
};

// IMPLEMENT_GLOBAL_SHADER moved to ComputeShaderBasicFunction.cpp
