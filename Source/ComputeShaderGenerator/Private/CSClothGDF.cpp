#include "CSClothGDF.h"

#include "FXRenderingUtils.h"
#include "FXSystem.h"
#include "GlobalRenderResources.h"
#include "RenderGraphBuilder.h"
#include "RenderingThread.h"
#include "RenderUtils.h"
#include "RHIStaticStates.h"
#include "SceneInterface.h"
#include "SceneView.h"

#include <atomic>

namespace
{
// Unity/jumbo 构建共享 TU：file-local 名字一律带 CSClothGDF_ 前缀。
const FName CSClothGDF_SystemName(TEXT("CSClothGlobalDistanceField"));

/** 要碰全局距离场的布有几块（游戏线程增减，渲染线程读）。 */
std::atomic<int32> CSClothGDF_Users{ 0 };

/** 每个场景最近一次渲染时的距离场。渲染线程独占（FX 系统的回调与布的模拟命令都在渲染线程上）。 */
TMap<const FSceneInterface*, FCSClothGDFSnapshot>& CSClothGDF_Snapshots()
{
	static TMap<const FSceneInterface*, FCSClothGDFSnapshot> Snapshots;
	return Snapshots;
}

/** 场景没了：它的缓存也清掉（在渲染线程上清）。 */
void CSClothGDF_ForgetScene(const FSceneInterface* OwnScene)
{
	if (IsInRenderingThread())
	{
		CSClothGDF_Snapshots().Remove(OwnScene);
		return;
	}
	ENQUEUE_RENDER_COMMAND(CSClothGDFForgetScene)([OwnScene](FRHICommandListImmediate&)
	{
		CSClothGDF_Snapshots().Remove(OwnScene);
	});
}

/**
 * 只做一件事的 FX 系统：有布要用时让渲染器建全局距离场，每次渲染完不透明物体把这一帧的距离场按场景缓存下来。其余回调都不干活。
 * 每个场景一份（FFXSystemInterface::Create 给每个新场景建自定义的 FX 系统），按场景记，场景没了跟着清掉。
 */
class FCSClothGDFSystem final : public FFXSystemInterface
{
public:
	virtual ~FCSClothGDFSystem() override
	{
		// FX 系统在渲染线程上销毁；万一不是，就把清缓存的事交给渲染线程。
		CSClothGDF_ForgetScene(GetSceneInterface());
	}

	virtual FFXSystemInterface* GetInterface(const FName& InName) override { return InName == CSClothGDF_SystemName ? this : nullptr; }
	virtual void Tick(UWorld* World, float DeltaSeconds) override {}
#if WITH_EDITOR
	virtual void Suspend() override {}
	virtual void Resume() override {}
#endif
	virtual void DrawDebug(FCanvas* Canvas) override {}
	virtual void AddVectorField(UVectorFieldComponent* VectorFieldComponent) override {}
	virtual void RemoveVectorField(UVectorFieldComponent* VectorFieldComponent) override {}
	virtual void UpdateVectorField(UVectorFieldComponent* VectorFieldComponent) override {}
	virtual void PreInitViews(FRDGBuilder& GraphBuilder, bool bAllowGPUParticleUpdate, const TArrayView<const FSceneViewFamily*>& ViewFamilies,
		const FSceneViewFamily* CurrentFamily) override {}
	virtual void PostInitViews(FRDGBuilder& GraphBuilder, TConstStridedView<FSceneView> Views, bool bAllowGPUParticleUpdate) override {}
	virtual bool UsesGlobalDistanceField() const override { return CSClothGDF_Users.load(std::memory_order_relaxed) > 0; }
	virtual bool UsesDepthBuffer() const override { return false; }
	virtual bool RequiresEarlyViewUniformBuffer() const override { return false; }
	virtual bool RequiresRayTracingScene() const override { return false; }
	virtual void PreRender(FRDGBuilder& GraphBuilder, TConstStridedView<FSceneView> Views, FSceneUniformBuffer& SceneUniformBuffer,
		bool bAllowGPUParticleUpdate) override {}
	virtual FGPUSortManager* GetGPUSortManager() const override { return nullptr; }

	virtual void PostRenderOpaque(FRDGBuilder& GraphBuilder, TConstStridedView<FSceneView> Views, FSceneUniformBuffer& SceneUniformBuffer,
		bool bAllowGPUParticleUpdate) override
	{
		const FSceneInterface* OwnScene = GetSceneInterface();
		if (!OwnScene || Views.Num() == 0 || CSClothGDF_Users.load(std::memory_order_relaxed) <= 0) return;
		const FGlobalDistanceFieldParameterData* Data = UE::FXRenderingUtils::GetGlobalDistanceFieldParameterData(Views);
		if (!Data || Data->NumGlobalSDFClipmaps <= 0 || !(Data->GlobalDFResolution > 0.0f) || !Data->PageAtlasTexture || !Data->PageTableTexture)
		{
			CSClothGDF_Snapshots().Remove(OwnScene);
			return;
		}
		// 游戏视口有 view state：距离场的图集常驻在它上面、逐帧增量更新，握着引用下一帧接着用（同 Niagara 冲刷模拟时缓存的那份）。
		FCSClothGDFSnapshot& Snapshot = CSClothGDF_Snapshots().FindOrAdd(OwnScene);
		Snapshot.Data = *Data;
		Snapshot.PageAtlas = Data->PageAtlasTexture;
		Snapshot.CoverageAtlas = Data->CoverageAtlasTexture;
		Snapshot.PageTable = Data->PageTableTexture;
		Snapshot.Mip = Data->MipTexture;
		Snapshot.PreViewTranslation = Views[0].ViewMatrices.GetPreViewTranslation();
	}
};
}

namespace CSClothGDF
{
void Register()
{
	FFXSystemInterface::RegisterCustomFXSystem(CSClothGDF_SystemName, FCreateCustomFXSystemDelegate::CreateLambda(
		[](ERHIFeatureLevel::Type InFeatureLevel, EShaderPlatform InShaderPlatform, FGPUSortManager* InGPUSortManager) -> FFXSystemInterface*
		{
			return DoesPlatformSupportDistanceFields(InShaderPlatform) ? new FCSClothGDFSystem() : nullptr;
		}));
}

void Unregister()
{
	FFXSystemInterface::UnregisterCustomFXSystem(CSClothGDF_SystemName);
}

void AddUser()
{
	CSClothGDF_Users.fetch_add(1, std::memory_order_relaxed);
}

void RemoveUser()
{
	CSClothGDF_Users.fetch_sub(1, std::memory_order_relaxed);
}

const FCSClothGDFSnapshot* Find_RenderThread(const FSceneInterface* Scene)
{
	check(IsInRenderingThread());
	return Scene ? CSClothGDF_Snapshots().Find(Scene) : nullptr;
}

FGlobalDistanceFieldParameters2 MakeShaderParameters(const FCSClothGDFSnapshot& Snapshot)
{
	FGlobalDistanceFieldParameters2 Parameters = SetupGlobalDistanceFieldParameters_Minimal(Snapshot.Data);
	Parameters.GlobalDistanceFieldCoverageAtlasTexture = Snapshot.CoverageAtlas.IsValid()
		? Snapshot.CoverageAtlas.GetReference() : GBlackVolumeTexture->TextureRHI.GetReference();
	Parameters.GlobalDistanceFieldInvCoverageAtlasSize = FVector3f(Snapshot.Data.InvCoverageAtlasSize);
	Parameters.GlobalDistanceFieldCoverageAtlasTextureSampler = TStaticSamplerState<SF_Trilinear, AM_Wrap, AM_Wrap, AM_Wrap>::GetRHI();
	Parameters.GlobalDistanceFieldPageAtlasTextureSampler = TStaticSamplerState<SF_Trilinear, AM_Wrap, AM_Wrap, AM_Wrap>::GetRHI();
	Parameters.GlobalDistanceFieldMipTextureSampler = TStaticSamplerState<SF_Trilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
	return Parameters;
}
}
