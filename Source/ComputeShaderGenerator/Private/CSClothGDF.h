#pragma once

// 布碰全局距离场（剥落的布，UCSClothSimComponent::bPeelGlobalDistanceField）。
//
// 布的模拟是组件自己的渲染命令，不在场景渲染里跑，拿不到 View 上的全局距离场。这里注册一个只做这件事的 FX 系统（同 Niagara 的做法）：
// 有布要用时让渲染器每帧把全局距离场建出来（UsesGlobalDistanceField），在 PostRenderOpaque 里把这一帧的距离场参数与纹理按场景缓存下来
// （纹理握引用），布下一帧模拟时按自己的场景取。差一帧，碰地面、墙这种不动的东西看不出来。

#include "CoreMinimal.h"
#include "GlobalDistanceFieldParameters.h"
#include "RHIResources.h"

class FSceneInterface;

/** 一个场景最近一次渲染时的全局距离场（渲染线程独占）。 */
struct FCSClothGDFSnapshot
{
	FGlobalDistanceFieldParameterData Data;
	/** Data 里的纹理是裸指针：握住引用，缓存着的时候不被放掉。 */
	FTextureRHIRef PageAtlas;
	FTextureRHIRef CoverageAtlas;
	FTextureRHIRef PageTable;
	FTextureRHIRef Mip;
	/** 缓存那一帧 View 的 PreViewTranslation：Data 里的坐标都是相对它的 translated world。 */
	FVector PreViewTranslation = FVector::ZeroVector;
};

namespace CSClothGDF
{
	/** 模块启动 / 关闭时注册、注销 FX 系统（之后建的场景才带它）。 */
	void Register();
	void Unregister();

	/** 有布要碰全局距离场（游戏线程，增减成对）：有人用时渲染器每帧建距离场。 */
	void AddUser();
	void RemoveUser();

	/** 渲染线程：这个场景最近一次渲染时缓存的距离场；没有（没渲染过、平台不支持、没人要）时 nullptr。 */
	const FCSClothGDFSnapshot* Find_RenderThread(const FSceneInterface* Scene);

	/** 渲染线程：缓存的距离场 → 着色器参数（纹理没有时换成黑的占位）。 */
	FGlobalDistanceFieldParameters2 MakeShaderParameters(const FCSClothGDFSnapshot& Snapshot);
}
