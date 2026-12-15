// -----------------------------------------------------------------------------
// AComputeShaderMeshGenerator - Landscape 捕获 TU
//
// 从 ComputeShaderMeshGenerator.cpp 拆出的 landscape 高度图/深度/法线捕获实现：
// ConvertLandscapeHeightmapToDepthRDG / CaptureLandscapeHeightmap(+ToDepth/GPU) /
// ConvertLandscapeHeightmapToNormalHeightRDG / RenderLandscapeToNormalHeightRT，
// 以及仅本 TU 使用的 2 个 FLandscape* shader。
// 通用的 mesh->heightmap 光栅化（IndexedMeshToHeightmapRDG）
// 仍在 ComputeShaderMeshGenerator.cpp（被 ShallowWater / LandscapeRoad 复用）。
// -----------------------------------------------------------------------------

#include "ComputeShaderMeshGenerator.h"
#include "MeshGeneratorInternal.h"
#include "CSMesh.h"   // UCSMesh::CountedBlockingFlush —— 阻塞刷新的唯一计数入口

#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GlobalShader.h"
#include "Landscape.h"
#include "LandscapeComponent.h"
#include "LandscapeProxy.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "RHIGPUReadback.h"
#include "ShaderParameterStruct.h"
#include "TextureResource.h"

class FLandscapeG16ToDepthCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FLandscapeG16ToDepthCS);
	SHADER_USE_PARAMETER_STRUCT(FLandscapeG16ToDepthCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture2D<float4>, T_LandscapeRGBA)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_HeightmapFloat)
		SHADER_PARAMETER(float, LHM_CameraHeight)
		SHADER_PARAMETER(float, LHM_LandscapeScaleZ)
		SHADER_PARAMETER(float, LHM_LandscapeOriginZ)
		SHADER_PARAMETER(FIntPoint, LHM_TextureSize)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}
};

IMPLEMENT_GLOBAL_SHADER(FLandscapeG16ToDepthCS, "/Plugin/PCGPlugins/Shaders/Private/StaticMeshPointSampler.usf", "LandscapeG16ToDepthCS", SF_Compute);

class FLandscapeG16ToNormalHeightCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FLandscapeG16ToNormalHeightCS);
	SHADER_USE_PARAMETER_STRUCT(FLandscapeG16ToNormalHeightCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture2D<float4>, T_LandscapeRGBA)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RW_HeightmapFloat)
		SHADER_PARAMETER(float, LHM_LandscapeScaleZ)
		SHADER_PARAMETER(float, LHM_LandscapeOriginZ)
		SHADER_PARAMETER(FIntPoint, LHM_TextureSize)
		SHADER_PARAMETER(FVector2f, LHM_TexelWorldSize)
		SHADER_PARAMETER(uint32, LHM_MergeByMaxZ)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}
};

IMPLEMENT_GLOBAL_SHADER(FLandscapeG16ToNormalHeightCS, "/Plugin/PCGPlugins/Shaders/Private/StaticMeshPointSampler.usf", "LandscapeG16ToNormalHeightCS", SF_Compute);

namespace
{
// 收集世界中所有有效 ALandscape（各捕获入口共用）。
TArray<ALandscape*> CSMeshGenLC_GatherLandscapes(UWorld* World)
{
	TArray<ALandscape*> Landscapes;
	for (TActorIterator<ALandscape> It(World); It; ++It) Landscapes.Add(*It);
	return Landscapes;
}

// ALandscape::RenderHeightmap 的临时 RGBA8 目标（G16 高度打包在 RG 通道，ClearColor 半高）。
UTextureRenderTarget2D* CSMeshGenLC_CreateTempHeightmapRT(int32 SizeX, int32 SizeY)
{
	UTextureRenderTarget2D* TempRT = NewObject<UTextureRenderTarget2D>(GetTransientPackage());
	TempRT->RenderTargetFormat = ETextureRenderTargetFormat::RTF_RGBA8;
	TempRT->bCanCreateUAV = false;
	TempRT->ClearColor = FLinearColor(0.5f, 0, 0, 0);
	TempRT->InitAutoFormat(SizeX, SizeY);
	TempRT->UpdateResourceImmediate(true);
	return TempRT;
}

// Shared body of the landscape captures. Per landscape, in order: RenderHeightmap over WorldCenter +/- Extents into a
// temporary RGBA8 target (skipped on failure), then a render command that registers that target as LandscapeRGBA_RT in
// its own graph, calls Convert with the landscape's Z scale and Z origin, and executes the graph. Returns false without
// flushing when no landscape rendered; otherwise one blocking flush lets every conversion finish reading its temporary
// target before the targets are marked as garbage.
bool CSMeshGenLC_RenderLandscapeHeightmaps(TConstArrayView<ALandscape*> Landscapes, const FVector& WorldCenter, const FBox2D& Extents, const FIntPoint& TexSize,
	const TFunction<void(FRDGBuilder& GraphBuilder, FRDGTextureRef HeightmapRGBA, float LandscapeScaleZ, float LandscapeOriginZ)>& Convert)
{
	const FTransform AreaTransform(FQuat::Identity, WorldCenter, FVector::OneVector);
	TArray<UTextureRenderTarget2D*> TempRTs;

	for (ALandscape* Landscape : Landscapes)
	{
		UTextureRenderTarget2D* TempRT = CSMeshGenLC_CreateTempHeightmapRT(TexSize.X, TexSize.Y);

		if (!Landscape->RenderHeightmap(AreaTransform, Extents, TempRT))
		{
			TempRT->MarkAsGarbage();
			continue;
		}

		const float LandscapeScaleZ = Landscape->GetActorScale3D().Z;
		const float LandscapeOriginZ = Landscape->GetActorLocation().Z;

		FTextureRenderTargetResource* R_RGBA = TempRT->GameThread_GetRenderTargetResource();

		ENQUEUE_RENDER_COMMAND(LandscapeRGBAConvert)(
		[R_RGBA, LandscapeScaleZ, LandscapeOriginZ, Convert](FRHICommandListImmediate& RHICmdList)
		{
			FRDGBuilder GraphBuilder(RHICmdList);
			FRDGTextureRef RDG_RGBA = RegisterExternalTexture(GraphBuilder, R_RGBA->GetRenderTargetTexture(), TEXT("LandscapeRGBA_RT"));
			Convert(GraphBuilder, RDG_RGBA, LandscapeScaleZ, LandscapeOriginZ);
			GraphBuilder.Execute();
		});

		TempRTs.Add(TempRT);
	}

	if (TempRTs.IsEmpty()) return false;

	UCSMesh::CountedBlockingFlush();
	for (UTextureRenderTarget2D* TempRT : TempRTs) TempRT->MarkAsGarbage();
	return true;
}
} // namespace

void AComputeShaderMeshGenerator::ConvertLandscapeHeightmapToDepthRDG(
	FRDGBuilder& GraphBuilder,
	FRDGTextureRef LandscapeG16Texture,
	FRDGTextureRef OutputHeightmap,
	float CameraHeight,
	float LandscapeScaleZ,
	float LandscapeOriginZ)
{
	if (!LandscapeG16Texture || !OutputHeightmap) return;

	FIntPoint TexSize(OutputHeightmap->Desc.Extent.X, OutputHeightmap->Desc.Extent.Y);

	TShaderMapRef<FLandscapeG16ToDepthCS> CS(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	auto* PassParams = GraphBuilder.AllocParameters<FLandscapeG16ToDepthCS::FParameters>();
	PassParams->T_LandscapeRGBA = GraphBuilder.CreateSRV(FRDGTextureSRVDesc(LandscapeG16Texture));
	PassParams->RW_HeightmapFloat = GraphBuilder.CreateUAV(OutputHeightmap);
	PassParams->LHM_CameraHeight = CameraHeight;
	PassParams->LHM_LandscapeScaleZ = LandscapeScaleZ;
	PassParams->LHM_LandscapeOriginZ = LandscapeOriginZ;
	PassParams->LHM_TextureSize = TexSize;

	FIntVector GroupCount(
		FMath::DivideAndRoundUp(TexSize.X, 8),
		FMath::DivideAndRoundUp(TexSize.Y, 8),
		1);
	FComputeShaderUtils::AddPass(
		GraphBuilder,
		RDG_EVENT_NAME("LandscapeG16ToDepth"),
		ERDGPassFlags::Compute,
		CS,
		PassParams,
		GroupCount);
}

bool AComputeShaderMeshGenerator::CaptureLandscapeHeightmap(UTextureRenderTarget2D* OutRT, bool bOutputWorldHeight)
{
	const FBox Box = GetGeneratorBoundsWorldBox();
	if (!Box.IsValid) return false;
	const FVector Center = Box.GetCenter();
	const FVector Extent = Box.GetExtent();
	const float CaptureExtent = FMath::Max(Extent.X, Extent.Y);
	const float CameraHeight = Center.Z + Extent.Z;

	if (OutRT == nullptr)
	{
		UWorld* World = GetWorld();
		if (!World) return false;

		constexpr int32 GridSize = 32;
		const float WorldSize = CaptureExtent * 2.0f;
		const float StepSize = WorldSize / GridSize;

		const float TraceTop    = CameraHeight + 100000.0f;
		const float TraceBottom = Center.Z - Extent.Z - 100000.0f;

		FCollisionQueryParams QueryParams(SCENE_QUERY_STAT(LandscapeHeightDD), false);
		QueryParams.AddIgnoredActor(this);

		int32 HitCount = 0;
		const double TraceStart = FPlatformTime::Seconds();
		for (int32 Y = 0; Y < GridSize; ++Y)
		{
			for (int32 X = 0; X < GridSize; ++X)
			{
				const float WorldX = Center.X - CaptureExtent + (X + 0.5f) * StepSize;
				const float WorldY = Center.Y - CaptureExtent + (Y + 0.5f) * StepSize;

				FHitResult Hit;
				if (World->LineTraceSingleByChannel(Hit,
					FVector(WorldX, WorldY, TraceTop),
					FVector(WorldX, WorldY, TraceBottom),
					ECC_WorldStatic, QueryParams)
					&& Hit.GetActor() && Hit.GetActor()->IsA<ALandscapeProxy>())
				{
					DrawDebugPoint(World, Hit.ImpactPoint + FVector(0,0,10), 8.0f, FColor::Green, false, 15.0f);
					++HitCount;
				}
			}
		}
		const double TraceMs = (FPlatformTime::Seconds() - TraceStart) * 1000.0;
		UE_LOG(LogTemp, Log, TEXT("[CaptureLandscapeHeightmap] DD mode: %d/%d landscape hits, %.2f ms, Center=(%.0f,%.0f,%.0f) Extent=%.0f"),
			HitCount, GridSize * GridSize, TraceMs, Center.X, Center.Y, Center.Z, CaptureExtent);
		return HitCount > 0;
	}

	const bool bResult = bOutputWorldHeight
		? CaptureLandscapeHeightmapGPU(Center, CaptureExtent, OutRT)
		: CaptureLandscapeHeightmapToDepth(Center, CaptureExtent, CameraHeight, OutRT);

	return bResult;
}

bool AComputeShaderMeshGenerator::CaptureLandscapeHeightmapToDepth(
	FVector WorldCenter,
	float CaptureExtent,
	float CameraHeight,
	UTextureRenderTarget2D* OutDepthRT)
{
	if (!OutDepthRT) return false;

	UWorld* World = GetWorld();
	if (!World) return false;

	TArray<ALandscape*> Landscapes = CSMeshGenLC_GatherLandscapes(World);
	if (Landscapes.IsEmpty()) return false;

	const int32 TexSize = OutDepthRT->SizeX;

	// Pre-clear output to very large depth so min-merge works across multiple landscapes.
	// The shader writes min(existing, newDepth), so existing must start high.
	FTextureRenderTargetResource* R_Depth = OutDepthRT->GameThread_GetRenderTargetResource();
	ENQUEUE_RENDER_COMMAND(ClearDepthToMax)(
	[R_Depth](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList);
		FRDGTextureRef RDG = RegisterExternalTexture(
			GraphBuilder, R_Depth->GetRenderTargetTexture(), TEXT("DepthClear"));
		AddClearRenderTargetPass(GraphBuilder, RDG, FLinearColor(1e10f, 0, 0, 1));
		GraphBuilder.Execute();
	});

	FBox2D Extents(FVector2D(-CaptureExtent, -CaptureExtent), FVector2D(CaptureExtent, CaptureExtent));

	return CSMeshGenLC_RenderLandscapeHeightmaps(Landscapes, WorldCenter, Extents, FIntPoint(TexSize, TexSize),
		[R_Depth, CameraHeight](FRDGBuilder& GraphBuilder, FRDGTextureRef RDG_RGBA, float LandscapeScaleZ, float LandscapeOriginZ)
		{
			FRDGTextureRef RDG_Depth = RegisterExternalTexture(GraphBuilder, R_Depth->GetRenderTargetTexture(), TEXT("DepthOutput_RT"));
			ConvertLandscapeHeightmapToDepthRDG(
				GraphBuilder, RDG_RGBA, RDG_Depth,
				CameraHeight, LandscapeScaleZ, LandscapeOriginZ);
		});
}

void AComputeShaderMeshGenerator::ConvertLandscapeHeightmapToNormalHeightRDG(
	FRDGBuilder& GraphBuilder,
	FRDGTextureRef LandscapeG16Texture,
	FRDGTextureRef OutputNormalHeight,
	float LandscapeScaleZ,
	float LandscapeOriginZ,
	FVector2f TexelWorldSize,
	bool bMergeByMaxZ)
{
	if (!LandscapeG16Texture || !OutputNormalHeight) return;

	FIntPoint TexSize(OutputNormalHeight->Desc.Extent.X, OutputNormalHeight->Desc.Extent.Y);

	TShaderMapRef<FLandscapeG16ToNormalHeightCS> CS(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	auto* PassParams = GraphBuilder.AllocParameters<FLandscapeG16ToNormalHeightCS::FParameters>();
	PassParams->T_LandscapeRGBA = GraphBuilder.CreateSRV(FRDGTextureSRVDesc(LandscapeG16Texture));
	PassParams->RW_HeightmapFloat = GraphBuilder.CreateUAV(OutputNormalHeight);
	PassParams->LHM_LandscapeScaleZ = LandscapeScaleZ;
	PassParams->LHM_LandscapeOriginZ = LandscapeOriginZ;
	PassParams->LHM_TextureSize = TexSize;
	PassParams->LHM_TexelWorldSize = TexelWorldSize;
	PassParams->LHM_MergeByMaxZ = bMergeByMaxZ ? 1u : 0u;

	FIntVector GroupCount(
		FMath::DivideAndRoundUp(TexSize.X, 8),
		FMath::DivideAndRoundUp(TexSize.Y, 8),
		1);
	FComputeShaderUtils::AddPass(
		GraphBuilder,
		RDG_EVENT_NAME("LandscapeG16ToNormalHeight"),
		ERDGPassFlags::Compute,
		CS,
		PassParams,
		GroupCount);
}

bool AComputeShaderMeshGenerator::CaptureLandscapeHeightmapGPU(
	FVector WorldCenter,
	float CaptureExtent,
	UTextureRenderTarget2D* OutNormalHeightRT)
{
	if (!OutNormalHeightRT) return false;

	UWorld* World = GetWorld();
	if (!World) return false;

	TArray<ALandscape*> Landscapes = CSMeshGenLC_GatherLandscapes(World);
	if (Landscapes.IsEmpty()) return false;

	const int32 TexSize = OutNormalHeightRT->SizeX;
	const bool bMultipleLandscapes = Landscapes.Num() > 1;

	// Pre-clear output: Normal=(0,0,1) up, Height=-1e10 (very low → any real terrain wins merge)
	FTextureRenderTargetResource* R_Out = OutNormalHeightRT->GameThread_GetRenderTargetResource();
	if (bMultipleLandscapes)
	{
		ENQUEUE_RENDER_COMMAND(ClearNormalHeightToMin)(
		[R_Out](FRHICommandListImmediate& RHICmdList)
		{
			FRDGBuilder GraphBuilder(RHICmdList);
			FRDGTextureRef RDG = RegisterExternalTexture(
				GraphBuilder, R_Out->GetRenderTargetTexture(), TEXT("NHClear"));
			AddClearRenderTargetPass(GraphBuilder, RDG, FLinearColor(0, 0, 1, -1e10f));
			GraphBuilder.Execute();
		});
	}

	FBox2D Extents(FVector2D(-CaptureExtent, -CaptureExtent), FVector2D(CaptureExtent, CaptureExtent));
	const FVector2f CapturedTexelWorldSize(
		(CaptureExtent * 2.0f) / TexSize,
		(CaptureExtent * 2.0f) / TexSize);

	return CSMeshGenLC_RenderLandscapeHeightmaps(Landscapes, WorldCenter, Extents, FIntPoint(TexSize, TexSize),
		[R_Out, CapturedTexelWorldSize, bMultipleLandscapes](FRDGBuilder& GraphBuilder, FRDGTextureRef RDG_RGBA, float LandscapeScaleZ, float LandscapeOriginZ)
		{
			FRDGTextureRef RDG_Out = RegisterExternalTexture(GraphBuilder, R_Out->GetRenderTargetTexture(), TEXT("NormalHeightOutput_RT"));
			ConvertLandscapeHeightmapToNormalHeightRDG(
				GraphBuilder, RDG_RGBA, RDG_Out,
				LandscapeScaleZ, LandscapeOriginZ, CapturedTexelWorldSize, /*bMergeByMaxZ*/ bMultipleLandscapes);
		});
}

bool AComputeShaderMeshGenerator::RenderLandscapeToNormalHeightRT(
	ALandscape* Landscape,
	FVector WorldCenter,
	FVector WorldExtentXY,
	UTextureRenderTarget2D* OutNormalHeightRT)
{
	if (!Landscape || !OutNormalHeightRT) return false;

	const int32 TexSizeX = OutNormalHeightRT->SizeX;
	const int32 TexSizeY = OutNormalHeightRT->SizeY;
	if (TexSizeX < 4 || TexSizeY < 4) return false;

	const float ExtX = FMath::Abs(WorldExtentXY.X);
	const float ExtY = FMath::Abs(WorldExtentXY.Y);
	if (ExtX < 1.0f || ExtY < 1.0f) return false;

	FBox2D Extents(FVector2D(-ExtX, -ExtY), FVector2D(ExtX, ExtY));
	const FVector2f TexelWorldSize(
		(ExtX * 2.0f) / TexSizeX,
		(ExtY * 2.0f) / TexSizeY);

	FTextureRenderTargetResource* R_Out = OutNormalHeightRT->GameThread_GetRenderTargetResource();

	return CSMeshGenLC_RenderLandscapeHeightmaps(TConstArrayView<ALandscape*>(&Landscape, 1), WorldCenter, Extents, FIntPoint(TexSizeX, TexSizeY),
		[R_Out, TexelWorldSize](FRDGBuilder& GraphBuilder, FRDGTextureRef RDG_RGBA, float LandscapeScaleZ, float LandscapeOriginZ)
		{
			FRDGTextureRef RDG_Out = RegisterExternalTexture(GraphBuilder, R_Out->GetRenderTargetTexture(), TEXT("NormalHeight_RT"));
			ConvertLandscapeHeightmapToNormalHeightRDG(
				GraphBuilder, RDG_RGBA, RDG_Out,
				LandscapeScaleZ, LandscapeOriginZ, TexelWorldSize, /*bMergeByMaxZ*/ false);
		});
}
