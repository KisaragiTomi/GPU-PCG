#include "CSClothSimRender.h"

#include "CSClothGDF.h"
#include "CSClothLayout.ush"   // CS_CLOTH_*（与 CSClothSim.usf 同一份）
#include "CSMesh.h"

#include "CoreGlobals.h"          // GFrameCounter / GFrameCounterRenderThread（r.CSCloth.ABTestPeriod）
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "HAL/IConsoleManager.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "RenderUtils.h"          // DoesPlatformSupportDistanceFields
#include "RHIGPUReadback.h"
#include "RHIStaticStates.h"
#include "RenderTargetPool.h"     // CreateRenderTarget：到位遮罩的渲染目标登记进图
#include "ShaderParameterStruct.h"
#include "TextureResource.h"      // FTextureRenderTargetResource

// -----------------------------------------------------------------------------
// Shaders (Shaders/Private/CSClothSim.usf)
// -----------------------------------------------------------------------------

namespace
{
// Unity/jumbo 构建共享 TU：file-local 名字一律带 CSCloth_ 前缀。
constexpr uint32 CSCloth_GroupSize = 64;

TAutoConsoleVariable<int32> CVarCSClothFuseAnchors(
	TEXT("r.CSCloth.FuseAnchors"),
	1,
	TEXT("1 = 锚点绳合并进预测那次派发（每个 substep 少一次派发与屏障，结果相同）；0 = 绳单独一次派发（对照用）。"),
	ECVF_RenderThreadSafe);

// 下面四个开关都是「结果不变、少做事」，0 = 原来的做法（对照用）。测试 ClothSplit.FrameSavingsMatch 两边各跑一遍逐帧比。
TAutoConsoleVariable<int32> CVarCSClothPrepareRest(
	TEXT("r.CSCloth.PrepareRest"),
	1,
	TEXT("1 = 开着布的胀缩时，约束的有效原长每帧算一次（PrepareRestCS），全部 substep 共用；0 = 每个 substep 每条约束现算（对照用）。"),
	ECVF_RenderThreadSafe);

TAutoConsoleVariable<int32> CVarCSClothSkipDeadLambdas(
	TEXT("r.CSCloth.SkipDeadLambdas"),
	1,
	TEXT("1 = Iterations = 1 时不写 λ（每个 substep 都从 0 起，写了没人读）；0 = 照写（对照用）。"),
	ECVF_RenderThreadSafe);

TAutoConsoleVariable<int32> CVarCSClothSkipBrokenGlue(
	TEXT("r.CSCloth.SkipBrokenGlue"),
	1,
	TEXT("1 = 胶全部断开以后（放开后过了 max(GlueBreakMax, GlueRingOpenTime)）不再派发胶的颜色；0 = 照派（对照用）。"),
	ECVF_RenderThreadSafe);

TAutoConsoleVariable<int32> CVarCSClothCollapseFollow(
	TEXT("r.CSCloth.CollapseFollow"),
	1,
	TEXT("1 = 放开前的跟随帧（每个自由粒子都挂着锚点时）整帧只派发一次 Predict，直接写出第 S−1 步与第 S 步末的位置；0 = 逐 substep 派发（对照用）。"),
	ECVF_RenderThreadSafe);

// csvprofile 的 -csvABTest 在插件加载之前就解析 CVar，找不到上面这几个：交错 A/B 走这里。
TAutoConsoleVariable<int32> CVarCSClothABTestPeriod(
	TEXT("r.CSCloth.ABTestPeriod"),
	0,
	TEXT("> 0：每隔这么多帧把「结果不变、少做事」的开关（GPU：PrepareRest / SkipDeadLambdas / SkipBrokenGlue / CollapseFollow / SkipHidden；")
	TEXT("CPU：MergePasses / AnchorBoundsTable / PreDrivePose）里值为 1 的整体翻一次（帧号 / 它为奇数时开），值为 0 的恒关、≥ 2 的恒开；")
	TEXT("csvprofile 的 CSCloth/ABSavings 记着这一帧是开（1）还是关（0），交错 A/B 用。0 = 各开关按自己的值。"),
	ECVF_RenderThreadSafe);

// 胶的断开时刻按 lerp(GlueBreakMin, GlueBreakMax, 比例) 现算，比例 → 1 时 float 舍入可能比 GlueBreakMax 多一点点：
// 判「全部断开」时多等这么一点（秒），晚一帧停派胶也只是照旧多派一帧。
constexpr float CSCloth_GlueBreakMargin = 1.0e-3f;
}

DEFINE_STAT(STAT_CSCloth_StepSimulation);
DEFINE_STAT(STAT_CSCloth_SplitActorTick);
DEFINE_STAT(STAT_CSCloth_SimulateFrame);
DEFINE_STAT(STAT_CSCloth_Dispatches);
DEFINE_STAT(STAT_CSCloth_HiddenSkips);
CSV_DEFINE_CATEGORY(CSCloth, true);
DECLARE_GPU_STAT_NAMED(CSCloth, TEXT("CS Cloth"));

#define CSCLOTH_SHADER_BODY(ShaderClass) \
	DECLARE_GLOBAL_SHADER(ShaderClass); \
	SHADER_USE_PARAMETER_STRUCT(ShaderClass, FGlobalShader); \
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) \
	{ \
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); \
	} \
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment) \
	{ \
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment); \
		OutEnvironment.SetDefine(TEXT("THREADGROUPSIZE_X"), CSCloth_GroupSize); \
	}

/** PredictCS 的场取 GPU 流体（CS_CLOTH_FLUID_FIELD，UCSClothSimComponent::bFluidField）还是程序化的那一套。 */
class FCSClothFluidFieldDim : SHADER_PERMUTATION_BOOL("CS_CLOTH_FLUID_FIELD");

/** 剥落的时间表（CSClothPeel.ush）：读 CSCloth_PeelAge 的 pass（预测、锚点绳、写回、碰距离场）都带同一份，CSCloth_SetPeel 填。 */
BEGIN_SHADER_PARAMETER_STRUCT(FCSClothPeelParameters, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PeelCoords)
	SHADER_PARAMETER(float, PeelElapsed)
	SHADER_PARAMETER(float, PeelPuffTime)
	SHADER_PARAMETER(float, PeelDuration)
	SHADER_PARAMETER(float, PeelSpreadTime)
END_SHADER_PARAMETER_STRUCT()

class FCSClothPredictCS : public FGlobalShader
{
	CSCLOTH_SHADER_BODY(FCSClothPredictCS)
	using FPermutationDomain = TShaderPermutationDomain<FCSClothFluidFieldDim>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		// 排列 1（GPU 流体）：两层速度、格子与直接推粒子的螺旋线曲线力。排列 0 用不到，录制时被清掉。
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FluidVelocity0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FluidVelocity1)
		SHADER_PARAMETER(uint32, FluidLayerMask)
		SHADER_PARAMETER(FUintVector3, FluidDims)
		SHADER_PARAMETER(FVector3f, FluidOrigin)
		SHADER_PARAMETER(float, FluidInvVoxel)
		SHADER_PARAMETER(uint32, bPHelix)
		SHADER_PARAMETER(FVector3f, PHelixBase)
		SHADER_PARAMETER(float, PHelixScale)
		SHADER_PARAMETER(FVector3f, PHelixComponents)
		SHADER_PARAMETER(float, PHelixMaxRadius)
		SHADER_PARAMETER(float, PHelixAirResist)
		SHADER_PARAMETER(FVector4f, PHelixShape)
		SHADER_PARAMETER(uint32, PHelixCount)
		SHADER_PARAMETER(FVector4f, PHelixRamps)
		SHADER_PARAMETER(FVector4f, PHelixShape2)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_Positions)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_PrevPositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RestPositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, PinGroups)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, ParticleNormals)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RestNormals)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PinTransforms)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorParams)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FieldDirs)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorTargets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PrevAnchorTargets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, WakeSamples)
		SHADER_PARAMETER(uint32, NumParticles)
		SHADER_PARAMETER(float, SubstepDt)
		SHADER_PARAMETER(float, InvPrevSubstepDt)
		SHADER_PARAMETER(float, SubstepAlpha)
		SHADER_PARAMETER(float, FollowPrevAlpha)   // ≥ 0：收拢的跟随帧（r.CSCloth.CollapseFollow）
		SHADER_PARAMETER(float, DampingFactor)
		SHADER_PARAMETER(FVector3f, Gravity)
		SHADER_PARAMETER(float, MaxSpeed)
		SHADER_PARAMETER(FVector3f, WindVelocity)
		SHADER_PARAMETER(float, WindTurbulence)
		SHADER_PARAMETER(FVector3f, WindNoiseOffset)
		SHADER_PARAMETER(float, WindNoiseFrequency)
		SHADER_PARAMETER(float, WindNormalDrag)
		SHADER_PARAMETER(float, WindTangentialDrag)
		SHADER_PARAMETER(uint32, bWind)
		SHADER_PARAMETER(uint32, bTeleport)
		SHADER_PARAMETER(FVector4f, TeleportRow0)
		SHADER_PARAMETER(FVector4f, TeleportRow1)
		SHADER_PARAMETER(FVector4f, TeleportRow2)
		SHADER_PARAMETER(uint32, bAnchors)
		SHADER_PARAMETER(uint32, bExternalAnchors)
		SHADER_PARAMETER(uint32, ReleaseState)
		SHADER_PARAMETER(float, ReleaseKick)
		SHADER_PARAMETER(float, FieldSwirlSpeed)
		SHADER_PARAMETER(float, FieldOutwardSpeed)
		SHADER_PARAMETER(float, FieldBlend)
		SHADER_PARAMETER(float, AnchorReturn)
		SHADER_PARAMETER(float, AnchorReturnSpeedSpread)
		SHADER_PARAMETER(uint32, AnchorReturnEase)
		SHADER_PARAMETER(float, ReturnTowDelay)
		SHADER_PARAMETER(uint32, ReturnTowEnd)
		SHADER_PARAMETER(FVector3f, VortexCenter)
		SHADER_PARAMETER(float, VortexSense)
		SHADER_PARAMETER(float, ReturnVortexSpeed)
		SHADER_PARAMETER(float, ReturnVortexLift)
		SHADER_PARAMETER(float, ReturnVortexWeight)
		SHADER_PARAMETER(float, SinkSpeed)
		SHADER_PARAMETER(float, AnchorLengthMin)      // 近约束段：算绳长下限起没起作用
		SHADER_PARAMETER(float, AnchorLengthMax)
		SHADER_PARAMETER(float, AnchorReelIn)
		SHADER_PARAMETER(float, AnchorNearLength)
		SHADER_PARAMETER(float, AnchorNearCeiling)
		SHADER_PARAMETER(float, NearSwirlSpeed)
		SHADER_PARAMETER(float, AnchorNearFraction)
		// 逐粒子放开（RunSplit：按放开顺序从头扫到脚）与跑动尾流。
		SHADER_PARAMETER(float, ReleaseThreshold)
		SHADER_PARAMETER(uint32, NumWakeSamples)
		SHADER_PARAMETER(float, InvWakeRadiusSq)
		SHADER_PARAMETER(float, WakeDecay)
		SHADER_PARAMETER(float, WakeGain)
		SHADER_PARAMETER(FVector3f, ReturnCarryVelocity)
		SHADER_PARAMETER(float, FieldTurbulence)
		SHADER_PARAMETER(float, FieldNoiseFrequency)
		SHADER_PARAMETER(FVector3f, FieldNoiseOffset)
		// 锚点绳合并进预测（bFuseAnchors = 1）：预测完就地解这一个粒子的绳，省掉每个 substep 单独那次 SolveAnchors 派发。
		SHADER_PARAMETER(uint32, bFuseAnchors)
		SHADER_PARAMETER(float, InvSubstepDtSq)
		SHADER_PARAMETER(float, MaxCorrection)
		SHADER_PARAMETER(float, AnchorStiffness)
		SHADER_PARAMETER(float, AnchorReturnStiffness)
		SHADER_PARAMETER(float, AnchorStrengthSpread)
		SHADER_PARAMETER(float, AnchorNearPush)
		SHADER_PARAMETER(uint32, bAnchorNearExact)
		SHADER_PARAMETER(float, ReturnReelRate)
		SHADER_PARAMETER(float, ReturnReelSpeed)
		// 晚到的块（UCSClothSimComponent::ReturnLateFraction）：每块的收回进度与停层距离按推迟后的收回时钟取。
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, ReturnTimeline)
		SHADER_PARAMETER(uint32, NumReturnTimeline)
		SHADER_PARAMETER(float, ReturnLateStep)
		SHADER_PARAMETER(float, ReturnLateThreshold)
		SHADER_PARAMETER(float, ReturnLateInvRange)
		SHADER_PARAMETER(float, ReturnLateMaxDelay)
		SHADER_PARAMETER(float, ReturnLateShape)
		// 世界里静止的空气与牵引（UCSClothSimComponent::bStillWorldAir、LeashSpeed）。
		SHADER_PARAMETER(uint32, bStillWorldAir)
		SHADER_PARAMETER(FVector3f, HostVelocity)
		SHADER_PARAMETER(float, HostCarryInner)
		SHADER_PARAMETER(float, HostCarryOuter)
		SHADER_PARAMETER(float, HostCarryFloor)
		SHADER_PARAMETER(float, LeashStart)
		SHADER_PARAMETER(float, LeashInvRange)
		SHADER_PARAMETER(float, LeashSpeed)
		SHADER_PARAMETER(float, LeashJitter)
		// 剥落（UCSClothSimComponent::StartPeel）：还没松开的钉在「锚点 + 沿身体法线的鼓起」上，松开了的不跟锚点、不进场、不解绳。
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSClothPeelParameters, Peel)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorNormals)
		SHADER_PARAMETER(uint32, bAnchorNormals)
		SHADER_PARAMETER(float, PeelPuffDistance)
		SHADER_PARAMETER(float, PeelPuffNoiseFrequency)
		// 收回段回到过身上的粒子钉在锚点上（ArrivalMaskCS 写）。
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ArrivalLatch)
		SHADER_PARAMETER(uint32, bArrivalLatch)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSClothSolveAnchorsCS : public FGlobalShader
{
	CSCLOTH_SHADER_BODY(FCSClothSolveAnchorsCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_Positions)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_PrevPositions)   // 收回段的绳修正连上一步位置一起挪
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RestPositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, ParticleNormals)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PinTransforms)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorParams)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FieldDirs)   // w = 条带坐标（收回时先拽哪一端）
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorTargets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PrevAnchorTargets)
		SHADER_PARAMETER(uint32, NumParticles)
		SHADER_PARAMETER(float, SubstepAlpha)
		SHADER_PARAMETER(float, InvSubstepDtSq)
		SHADER_PARAMETER(float, MaxCorrection)
		SHADER_PARAMETER(uint32, bExternalAnchors)
		SHADER_PARAMETER(float, AnchorStiffness)
		SHADER_PARAMETER(float, AnchorReturnStiffness)
		SHADER_PARAMETER(float, AnchorReturn)
		SHADER_PARAMETER(float, AnchorStrengthSpread)
		SHADER_PARAMETER(float, AnchorReturnSpeedSpread)
		SHADER_PARAMETER(uint32, AnchorReturnEase)
		SHADER_PARAMETER(float, ReturnTowDelay)
		SHADER_PARAMETER(uint32, ReturnTowEnd)
		SHADER_PARAMETER(float, AnchorLengthMin)
		SHADER_PARAMETER(float, AnchorLengthMax)
		SHADER_PARAMETER(float, AnchorReelIn)
		SHADER_PARAMETER(float, AnchorNearLength)
		SHADER_PARAMETER(float, AnchorNearPush)
		SHADER_PARAMETER(uint32, bAnchorNearExact)
		SHADER_PARAMETER(float, AnchorNearCeiling)
		SHADER_PARAMETER(float, AnchorNearFraction)
		SHADER_PARAMETER(float, SubstepDt)          // 收绳上限按这一步的步长算
		SHADER_PARAMETER(float, ReturnReelRate)
		SHADER_PARAMETER(float, ReturnReelSpeed)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, ReturnTimeline)   // 晚到的块，同 PredictCS
		SHADER_PARAMETER(uint32, NumReturnTimeline)
		SHADER_PARAMETER(float, ReturnLateStep)
		SHADER_PARAMETER(float, ReturnLateThreshold)
		SHADER_PARAMETER(float, ReturnLateInvRange)
		SHADER_PARAMETER(float, ReturnLateMaxDelay)
		SHADER_PARAMETER(float, ReturnLateShape)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSClothPeelParameters, Peel)   // 剥落了的粒子没有绳，同 PredictCS
	END_SHADER_PARAMETER_STRUCT()
};

class FCSClothSkinAnchorsCS : public FGlobalShader
{
	CSCLOTH_SHADER_BODY(FCSClothSkinAnchorsCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_AnchorTargets)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_AnchorNormals)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, SkinNormals)
		SHADER_PARAMETER(uint32, bSkinNormals)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RestPositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, SkinPositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, SkinInfluences)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AnchorSkinSources)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorSkinWeights)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, SkinBones)
		SHADER_PARAMETER(FVector4f, AnchorToSim0)
		SHADER_PARAMETER(FVector4f, AnchorToSim1)
		SHADER_PARAMETER(FVector4f, AnchorToSim2)
		SHADER_PARAMETER(uint32, NumParticles)
		SHADER_PARAMETER(uint32, SkinVertices)
		SHADER_PARAMETER(uint32, SkinInfluencesPerVertex)
		SHADER_PARAMETER(uint32, SkinBoneCount)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSClothSolveColorCS : public FGlobalShader
{
	CSCLOTH_SHADER_BODY(FCSClothSolveColorCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_Positions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, Constraints)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, RW_Lambdas)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, RW_RestCapture)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PreparedRest)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorParams)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FieldDirs)
		SHADER_PARAMETER(uint32, ColorOffset)
		SHADER_PARAMETER(uint32, ColorCount)
		SHADER_PARAMETER(float, InvSubstepDtSq)
		SHADER_PARAMETER(float, StretchCompliance)
		SHADER_PARAMETER(float, CompressionCompliance)
		SHADER_PARAMETER(float, BendCompliance)
		SHADER_PARAMETER(float, TetherCompliance)
		SHADER_PARAMETER(float, MaxCorrection)
		SHADER_PARAMETER(uint32, bFirstIteration)
		SHADER_PARAMETER(uint32, bWriteLambdas)
		SHADER_PARAMETER(uint32, bPreparedRest)
		SHADER_PARAMETER(uint32, bClothRestScale)
		SHADER_PARAMETER(float, ClothRestScaleMin)
		SHADER_PARAMETER(float, ClothRestScaleMax)
		SHADER_PARAMETER(float, ClothRestScaleBlend)
		SHADER_PARAMETER(float, AnchorReelIn)
		SHADER_PARAMETER(float, AnchorReturn)
		SHADER_PARAMETER(float, AnchorReturnSpeedSpread)
		SHADER_PARAMETER(uint32, AnchorReturnEase)
		SHADER_PARAMETER(float, ReturnTowDelay)
		SHADER_PARAMETER(uint32, ReturnTowEnd)
		SHADER_PARAMETER(float, TimeSinceRelease)
		SHADER_PARAMETER(float, GlueBreakMin)
		SHADER_PARAMETER(float, GlueBreakMax)
		SHADER_PARAMETER(float, GlueRingOpenTime)
		SHADER_PARAMETER(float, RingOpenStretchKeep)
	END_SHADER_PARAMETER_STRUCT()
};

/** SolveJacobiCS / CollideCS 读位置走 UAV 还是 SRV（CS_CLOTH_POSITIONS_UAV，r.CSCloth.MergePasses 开着时走 UAV）。 */
class FCSClothPositionsUAVDim : SHADER_PERMUTATION_BOOL("CS_CLOTH_POSITIONS_UAV");

class FCSClothSolveJacobiCS : public FGlobalShader
{
	CSCLOTH_SHADER_BODY(FCSClothSolveJacobiCS)
	using FPermutationDomain = TShaderPermutationDomain<FCSClothPositionsUAVDim>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Positions)        // 排列 0
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_Positions)   // 排列 1，只读（见 SolveJacobiCS）
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, Constraints)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, RW_Lambdas)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, RW_RestCapture)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, RW_DeltaAccum)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PreparedRest)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorParams)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FieldDirs)
		SHADER_PARAMETER(uint32, NumConstraints)
		SHADER_PARAMETER(float, InvSubstepDtSq)
		SHADER_PARAMETER(float, StretchCompliance)
		SHADER_PARAMETER(float, CompressionCompliance)
		SHADER_PARAMETER(float, BendCompliance)
		SHADER_PARAMETER(float, TetherCompliance)
		SHADER_PARAMETER(float, MaxCorrection)
		SHADER_PARAMETER(uint32, bFirstIteration)
		SHADER_PARAMETER(uint32, bWriteLambdas)
		SHADER_PARAMETER(uint32, bPreparedRest)
		SHADER_PARAMETER(uint32, bClothRestScale)
		SHADER_PARAMETER(float, ClothRestScaleMin)
		SHADER_PARAMETER(float, ClothRestScaleMax)
		SHADER_PARAMETER(float, ClothRestScaleBlend)
		SHADER_PARAMETER(float, AnchorReelIn)
		SHADER_PARAMETER(float, AnchorReturn)
		SHADER_PARAMETER(float, AnchorReturnSpeedSpread)
		SHADER_PARAMETER(uint32, AnchorReturnEase)
		SHADER_PARAMETER(float, ReturnTowDelay)
		SHADER_PARAMETER(uint32, ReturnTowEnd)
		SHADER_PARAMETER(float, TimeSinceRelease)
		SHADER_PARAMETER(float, GlueBreakMin)
		SHADER_PARAMETER(float, GlueBreakMax)
		SHADER_PARAMETER(float, GlueRingOpenTime)
		SHADER_PARAMETER(float, RingOpenStretchKeep)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSClothApplyJacobiCS : public FGlobalShader
{
	CSCLOTH_SHADER_BODY(FCSClothApplyJacobiCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_Positions)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, RW_DeltaAccum)
		SHADER_PARAMETER(uint32, NumParticles)
		SHADER_PARAMETER(float, JacobiRelaxation)
	END_SHADER_PARAMETER_STRUCT()
};

/** 每帧一次的有效原长（r.CSCloth.PrepareRest）：参数就是 CSCloth_RestScale 读的那些，与求解 pass 同一份取值。 */
class FCSClothPrepareRestCS : public FGlobalShader
{
	CSCLOTH_SHADER_BODY(FCSClothPrepareRestCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, Constraints)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, RW_PreparedRest)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, RW_RestCapture)   // CSCloth_RestScale 引用它；RingOpenStretchKeep 恒为 0，不读
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorParams)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FieldDirs)
		SHADER_PARAMETER(uint32, NumConstraints)
		SHADER_PARAMETER(uint32, bClothRestScale)
		SHADER_PARAMETER(float, ClothRestScaleMin)
		SHADER_PARAMETER(float, ClothRestScaleMax)
		SHADER_PARAMETER(float, ClothRestScaleBlend)
		SHADER_PARAMETER(float, AnchorReelIn)
		SHADER_PARAMETER(float, AnchorReturn)
		SHADER_PARAMETER(float, AnchorReturnSpeedSpread)
		SHADER_PARAMETER(uint32, AnchorReturnEase)
		SHADER_PARAMETER(float, ReturnTowDelay)
		SHADER_PARAMETER(uint32, ReturnTowEnd)
		SHADER_PARAMETER(float, RingOpenStretchKeep)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSClothCollideCS : public FGlobalShader
{
	CSCLOTH_SHADER_BODY(FCSClothCollideCS)
	using FPermutationDomain = TShaderPermutationDomain<FCSClothPositionsUAVDim>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_Positions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PrevPositions)        // 排列 0
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_PrevPositions)   // 排列 1，只读（见 CollideCS）
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Colliders)
		SHADER_PARAMETER(uint32, NumParticles)
		SHADER_PARAMETER(uint32, NumColliders)
		SHADER_PARAMETER(float, SubstepAlpha)
		SHADER_PARAMETER(float, CollisionThickness)
		SHADER_PARAMETER(float, Friction)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSClothAccumulateNormalsCS : public FGlobalShader
{
	CSCLOTH_SHADER_BODY(FCSClothAccumulateNormalsCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Positions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, TriangleParticles)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, RW_NormalAccum)
		SHADER_PARAMETER(uint32, NumTriangles)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSClothFinalizeNormalsCS : public FGlobalShader
{
	CSCLOTH_SHADER_BODY(FCSClothFinalizeNormalsCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, RW_NormalAccum)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_ParticleNormals)
		SHADER_PARAMETER(uint32, NumParticles)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSClothSkinBackCS : public FGlobalShader
{
	CSCLOTH_SHADER_BODY(FCSClothSkinBackCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Positions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, CornerToParticle)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, ParticleNormals)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RestNormals)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, RestTangents)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float>, RW_MeshPositions)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_MeshTangents)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RW_Status)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorParams)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorTargets)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RW_MeshColors)
		SHADER_PARAMETER(FVector3f, SimOrigin)
		SHADER_PARAMETER(uint32, NumRenderVertices)
		SHADER_PARAMETER(float, ArrivalDistanceSq)
		SHADER_PARAMETER(uint32, bCountArrival)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSClothPeelParameters, Peel)
		SHADER_PARAMETER(float, PeelFadeTime)
		SHADER_PARAMETER(float, PeelFastFadeFraction)
		SHADER_PARAMETER(float, PeelFastFadeScale)
		SHADER_PARAMETER(uint32, bPeelColors)
		SHADER_PARAMETER(float, PeelSurfaceOffset)
	END_SHADER_PARAMETER_STRUCT()
};

/** 到位遮罩（UCSClothSimComponent::bWriteArrivalMask）：回到身上的粒子在锚点的参考姿态位置写 1，体素按 Z 切片平铺成 2D 图。 */
class FCSClothArrivalMaskCS : public FGlobalShader
{
	CSCLOTH_SHADER_BODY(FCSClothArrivalMaskCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Positions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorParams)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorTargets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, SkinPositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AnchorSkinSources)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorSkinWeights)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float>, RW_ArrivalMask)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RW_ArrivalLatch)
		SHADER_PARAMETER(uint32, NumParticles)
		SHADER_PARAMETER(uint32, SkinVertices)
		SHADER_PARAMETER(float, ArrivalDistanceSq)
		SHADER_PARAMETER(FVector3f, ArrivalMaskOrigin)
		SHADER_PARAMETER(float, ArrivalMaskInvVoxel)
		SHADER_PARAMETER(FUintVector3, ArrivalMaskDims)
		SHADER_PARAMETER(uint32, ArrivalMaskCols)
	END_SHADER_PARAMETER_STRUCT()
};

/**
 * 剥落的布碰全局距离场（CSClothGDF.usf）：不在场景渲染里跑、没有 View，距离场的纹理与参数直接绑（CSClothGDF 缓存的上一帧那份）；
 * 没有静态采样器的平台上全局采样器也自己绑。只在支持距离场的平台上编。
 */
class FCSClothCollideGDFCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FCSClothCollideGDFCS);
	SHADER_USE_PARAMETER_STRUCT(FCSClothCollideGDFCS, FGlobalShader);

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5) && DoesPlatformSupportDistanceFields(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREADGROUPSIZE_X"), CSCloth_GroupSize);
	}

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FGlobalDistanceFieldParameters2, GlobalDistanceFieldParameters)
		SHADER_PARAMETER_SAMPLER(SamplerState, CSClothGDF_PointWrappedSampler)
		SHADER_PARAMETER_SAMPLER(SamplerState, CSClothGDF_PointClampedSampler)
		SHADER_PARAMETER_SAMPLER(SamplerState, CSClothGDF_BilinearWrappedSampler)
		SHADER_PARAMETER_SAMPLER(SamplerState, CSClothGDF_BilinearClampedSampler)
		SHADER_PARAMETER_SAMPLER(SamplerState, CSClothGDF_TrilinearWrappedSampler)
		SHADER_PARAMETER_SAMPLER(SamplerState, CSClothGDF_TrilinearClampedSampler)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_Positions)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_PrevPositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorParams)
		SHADER_PARAMETER(uint32, NumParticles)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSClothPeelParameters, Peel)
		SHADER_PARAMETER(float, GDFThickness)
		SHADER_PARAMETER(float, GDFFriction)
		SHADER_PARAMETER(float, GDFMaxPush)
		SHADER_PARAMETER(FVector3f, GDFTranslatedOffset)
	END_SHADER_PARAMETER_STRUCT()
};

#undef CSCLOTH_SHADER_BODY

// --- GPU 流体（UCSClothSimComponent::bFluidField，每帧在第一个 substep 之前）-------------------------
/** 流体 pass 共用的格子参数。 */
BEGIN_SHADER_PARAMETER_STRUCT(FCSClothFluidGridParameters, )
	SHADER_PARAMETER(FUintVector3, FluidDims)
	SHADER_PARAMETER(FVector3f, FluidOrigin)
	SHADER_PARAMETER(float, FluidVoxel)
	SHADER_PARAMETER(float, FluidInvVoxel)
	SHADER_PARAMETER(float, FluidDt)
END_SHADER_PARAMETER_STRUCT()

#define CSCLOTH_FLUID_SHADER_BODY(ShaderClass) \
	DECLARE_GLOBAL_SHADER(ShaderClass); \
	SHADER_USE_PARAMETER_STRUCT(ShaderClass, FGlobalShader); \
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) \
	{ \
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); \
	} \
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment) \
	{ \
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment); \
		OutEnvironment.SetDefine(TEXT("THREADGROUPSIZE_X"), CSCloth_GroupSize); \
	}

/** 锚点这一帧的速度撒进格子（1 线程 / 粒子）。 */
class FCSClothFluidSplatCS : public FGlobalShader
{
	CSCLOTH_FLUID_SHADER_BODY(FCSClothFluidSplatCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSClothFluidGridParameters, Grid)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, RW_FluidAccum)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RestPositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PinTransforms)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorParams)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AnchorTargets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PrevAnchorTargets)
		SHADER_PARAMETER(uint32, NumParticles)
		SHADER_PARAMETER(uint32, bExternalAnchors)
		SHADER_PARAMETER(float, FluidInvFrameDt)
		SHADER_PARAMETER(float, FluidSourceVerticalScale)
	END_SHADER_PARAMETER_STRUCT()
};

/** 叠源、扰动、湍流、体积里的螺旋线曲线力、耗散（1 线程 / 格）。 */
class FCSClothFluidSourceCS : public FGlobalShader
{
	CSCLOTH_FLUID_SHADER_BODY(FCSClothFluidSourceCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSClothFluidGridParameters, Grid)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FluidIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_FluidOut)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, FluidAccum)
		SHADER_PARAMETER(FIntVector, FluidShift)
		SHADER_PARAMETER(float, FluidSourceAmount)
		SHADER_PARAMETER(float, FluidDisturbance)
		SHADER_PARAMETER(float, FluidDisturbanceBlock)
		SHADER_PARAMETER(float, FluidDisturbanceTime)
		SHADER_PARAMETER(uint32, bFluidDisturbanceDensity)
		SHADER_PARAMETER(float, FluidTurbulence)
		SHADER_PARAMETER(float, FluidTurbulenceFrequency)
		SHADER_PARAMETER(FVector3f, FluidTurbulenceOffset)
		SHADER_PARAMETER(uint32, bFluidTurbulenceDensity)
		SHADER_PARAMETER(float, FluidDissipation)
		SHADER_PARAMETER(uint32, bHelix)
		SHADER_PARAMETER(FVector3f, HelixBase)
		SHADER_PARAMETER(float, HelixScale)
		SHADER_PARAMETER(FVector3f, HelixComponents)
		SHADER_PARAMETER(float, HelixMaxRadius)
		SHADER_PARAMETER(float, HelixAirResist)
		SHADER_PARAMETER(FVector4f, HelixShape)
		SHADER_PARAMETER(uint32, HelixCount)
		SHADER_PARAMETER(FVector4f, HelixRamps)
		SHADER_PARAMETER(FVector4f, HelixShape2)
	END_SHADER_PARAMETER_STRUCT()
};

/** 自平流、散度、投影、读回：只读一份速度、写一份（1 线程 / 格）。 */
class FCSClothFluidAdvectCS : public FGlobalShader
{
	CSCLOTH_FLUID_SHADER_BODY(FCSClothFluidAdvectCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSClothFluidGridParameters, Grid)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FluidIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_FluidOut)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSClothFluidDivergenceCS : public FGlobalShader
{
	CSCLOTH_FLUID_SHADER_BODY(FCSClothFluidDivergenceCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSClothFluidGridParameters, Grid)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FluidIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, RW_FluidDivergence)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSClothFluidJacobiCS : public FGlobalShader
{
	CSCLOTH_FLUID_SHADER_BODY(FCSClothFluidJacobiCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSClothFluidGridParameters, Grid)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, FluidPressureIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, FluidDivergence)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, RW_FluidPressure)
		SHADER_PARAMETER(FIntVector, FluidPressureShift)
	END_SHADER_PARAMETER_STRUCT()
};

class FCSClothFluidProjectCS : public FGlobalShader
{
	CSCLOTH_FLUID_SHADER_BODY(FCSClothFluidProjectCS)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSClothFluidGridParameters, Grid)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FluidIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, FluidPressureIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, RW_FluidOut)
	END_SHADER_PARAMETER_STRUCT()
};

IMPLEMENT_GLOBAL_SHADER(FCSClothPredictCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "PredictCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothFluidSplatCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "FluidSplatCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothFluidSourceCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "FluidSourceCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothFluidAdvectCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "FluidAdvectCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothFluidDivergenceCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "FluidDivergenceCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothFluidJacobiCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "FluidJacobiCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothFluidProjectCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "FluidProjectCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothSkinAnchorsCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "SkinAnchorsCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothSolveColorCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "SolveColorCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothSolveJacobiCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "SolveJacobiCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothApplyJacobiCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "ApplyJacobiCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothPrepareRestCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "PrepareRestCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothSolveAnchorsCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "SolveAnchorsCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothCollideCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "CollideCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothCollideGDFCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothGDF.usf", "CollideGlobalDFCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothAccumulateNormalsCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "AccumulateNormalsCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothFinalizeNormalsCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "FinalizeNormalsCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothSkinBackCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "SkinBackCS", SF_Compute);
IMPLEMENT_GLOBAL_SHADER(FCSClothArrivalMaskCS, "/Plugin/PCGPlugins/Shaders/Private/CSClothSim.usf", "ArrivalMaskCS", SF_Compute);

// -----------------------------------------------------------------------------
// Pass helpers
// -----------------------------------------------------------------------------

/** 合并的 compute pass（r.CSCloth.MergePasses）：里面每次派发绑的全部 view。RDG 按它们跟踪访问态、建 RHI view，pass 里的派发直接用。 */
// 子步循环最多用到 15 个 SRV（GPU 流体时的预测，含剥落的块内先后与锚点法线）、5 个 UAV；表越短，RDG 逐个参数过一遍越省。
// 装不下时 Batcher 自己另起一个 pass。
static constexpr int32 CSCloth_MaxBatchSRVs = 20;
static constexpr int32 CSCloth_MaxBatchUAVs = 8;
BEGIN_SHADER_PARAMETER_STRUCT(FCSClothBatchPassParameters, )
	SHADER_PARAMETER_RDG_BUFFER_SRV_ARRAY(StructuredBuffer<float4>, SRVs, [CSCloth_MaxBatchSRVs])
	SHADER_PARAMETER_RDG_BUFFER_UAV_ARRAY(RWStructuredBuffer<float4>, UAVs, [CSCloth_MaxBatchUAVs])
END_SHADER_PARAMETER_STRUCT()

namespace
{
FGlobalShaderMap* CSCloth_ShaderMap()
{
	return GetGlobalShaderMap(GMaxRHIFeatureLevel);
}

FIntVector CSCloth_Groups(uint32 Count)
{
	return FComputeShaderUtils::GetGroupCountWrapped(int32(FMath::Max(Count, 1u)), int32(CSCloth_GroupSize));
}

TAutoConsoleVariable<int32> CVarCSClothMergePasses(
	TEXT("r.CSCloth.MergePasses"),
	1,
	TEXT("1 = 一帧里相邻、互不冲突（没有同一个 buffer 这边读 SRV、那边写 UAV）的 compute 派发录进同一个 RDG pass：pass 里按原顺序派发，")
	TEXT("每次派发后对它绑的 UAV 插 UAV 屏障（就是 RDG 在相邻 pass 之间插的那些），每个 buffer 每帧只建一份 view，渲染线程省掉逐 pass 的")
	TEXT("建图开销；0 = 每次派发一个 RDG pass、每次现建 view（对照用；ProfileGPU 里要看逐个派发的名字时也用它）。两边同一批 shader、")
	TEXT("同样的顺序与屏障，结果逐位相同。"),
	ECVF_RenderThreadSafe);

/** 每个 buffer 每帧一份 SRV / UAV（bShare = false 时照旧每次现建，对照用）。 */
class FCSClothViewCache
{
public:
	FCSClothViewCache(FRDGBuilder& InGraphBuilder, bool bInShare) : GraphBuilder(InGraphBuilder), bShare(bInShare) {}

	FRDGBufferSRVRef SRV(FRDGBufferRef Buffer)
	{
		if (!bShare) return GraphBuilder.CreateSRV(Buffer);
		for (const TPair<FRDGBufferRef, FRDGBufferSRVRef>& Pair : SRVs) if (Pair.Key == Buffer) return Pair.Value;
		const FRDGBufferSRVRef View = GraphBuilder.CreateSRV(Buffer);
		SRVs.Emplace(Buffer, View);
		return View;
	}

	FRDGBufferUAVRef UAV(FRDGBufferRef Buffer)
	{
		if (!bShare) return GraphBuilder.CreateUAV(Buffer);
		for (const TPair<FRDGBufferRef, FRDGBufferUAVRef>& Pair : UAVs) if (Pair.Key == Buffer) return Pair.Value;
		const FRDGBufferUAVRef View = GraphBuilder.CreateUAV(Buffer);
		UAVs.Emplace(Buffer, View);
		return View;
	}

private:
	FRDGBuilder& GraphBuilder;
	const bool bShare;
	TArray<TPair<FRDGBufferRef, FRDGBufferSRVRef>, TInlineAllocator<24>> SRVs;
	TArray<TPair<FRDGBufferRef, FRDGBufferUAVRef>, TInlineAllocator<12>> UAVs;
};

/**
 * compute 派发的录制（r.CSCloth.MergePasses）：合并时相邻的派发攒进同一个 RDG pass，直到下一次派发与攒着的冲突（同一个 buffer
 * 一边是 SRV、一边是 UAV，RDG 在一个 pass 里给不了两种访问态）或装不下，就先收尾、另起一个。pass 的 lambda 里按录制的顺序派发，
 * 每次派发之后对它绑的 UAV 插 UAV→UAV 屏障 —— 与每次派发单独一个 RDG pass 时 RDG 在相邻 pass 之间插的屏障相同（D3D12 的
 * UAV 屏障本来就是整条队列的），最后一次之后的交给 RDG。不合并时就是 FComputeShaderUtils::AddPass。
 * ⚠️ 往图里加别的 pass（拷贝、清零、借图写回）之前要先 Flush：RDG 按加入的顺序执行，攒着的派发要排在它们前面。
 */
class FCSClothPassBatcher
{
public:
	static constexpr int32 MaxDispatchUAVs = 6;

	FCSClothPassBatcher(FRDGBuilder& InGraphBuilder, bool bInMerge) : GraphBuilder(InGraphBuilder), bMerge(bInMerge) {}
	// 收尾必须由调用方在对的位置做（见类注释），这里只抓漏掉的。
	~FCSClothPassBatcher() { ensureMsgf(!Entries || Entries->IsEmpty(), TEXT("FCSClothPassBatcher destroyed with unflushed dispatches.")); }

	bool IsMerging() const { return bMerge; }

	template <typename TShaderClass>
	void Add(FRDGEventName&& Name, const TShaderRef<TShaderClass>& Shader, typename TShaderClass::FParameters* Parameters, FIntVector Groups)
	{
		if (!bMerge)
		{
			FComputeShaderUtils::AddPass(GraphBuilder, MoveTemp(Name), Shader, Parameters, Groups);
			return;
		}
		const FShaderParametersMetadata* Metadata = TShaderClass::FParameters::FTypeInfo::GetStructMetadata();
		FComputeShaderUtils::ValidateGroupCount(Groups);
		// 同 FComputeShaderUtils::AddPass：shader 没用到的资源从参数里清掉，RDG 不为它们排访问态。
		ClearUnusedGraphResources(Shader, Metadata, Parameters);

		FEntry Entry;
		Entry.Dispatch = &DispatchEntry<TShaderClass>;
		Entry.Shader = Shader;
		Entry.Metadata = Metadata;
		Entry.Parameters = Parameters;
		Entry.Groups = Groups;
		TArray<FRDGBufferSRVRef, TInlineAllocator<16>> EntrySRVs;
		bool bBatchable = true;
		FRDGParameterStruct(Parameters, Metadata).Enumerate([&](FRDGParameter Parameter)
		{
			switch (Parameter.GetType())
			{
			case UBMT_RDG_BUFFER_SRV:
				if (FRDGBufferSRVRef View = Parameter.GetAsBufferSRV()) EntrySRVs.Add(View);
				break;
			case UBMT_RDG_BUFFER_UAV:
				if (FRDGBufferUAVRef View = Parameter.GetAsBufferUAV())
				{
					if (Entry.NumUAVs < MaxDispatchUAVs) Entry.UAVs[Entry.NumUAVs++] = View;
					else bBatchable = false;
				}
				break;
			default:
				// 贴图、uniform buffer 之类本插件的派发不用；万一有，这一次照旧单独一个 pass。
				if (Parameter.IsResource() && Parameter.GetAsResource()) bBatchable = false;
				break;
			}
		});
		if (!bBatchable || EntrySRVs.Num() > CSCloth_MaxBatchSRVs)
		{
			Flush();
			FComputeShaderUtils::AddPass(GraphBuilder, MoveTemp(Name), Shader, Parameters, Groups);
			return;
		}
		if (!Fits(EntrySRVs, Entry)) Flush();
		for (FRDGBufferSRVRef View : EntrySRVs) if (!BatchSRVs.Contains(View)) BatchSRVs.Add(View);
		for (int32 Index = 0; Index < Entry.NumUAVs; ++Index) if (!BatchUAVs.Contains(Entry.UAVs[Index])) BatchUAVs.Add(Entry.UAVs[Index]);
		if (!Entries) Entries = GraphBuilder.AllocObject<TArray<FEntry, FRDGArrayAllocator>>();
		if (Entries->IsEmpty()) FirstName = MoveTemp(Name);
		Entries->Add(Entry);
	}

	/** 攒着的派发收成一个 RDG pass。 */
	void Flush()
	{
		if (!Entries || Entries->IsEmpty()) return;
		if (Entries->Num() == 1)
		{
			// 只攒到一次：用它自己的参数表、自己的名字，同 FComputeShaderUtils::AddPass（合并的大参数表这时只是多出来的开销）。
			const FEntry Entry = (*Entries)[0];
			GraphBuilder.AddPass(MoveTemp(FirstName), Entry.Metadata, Entry.Parameters, ERDGPassFlags::Compute,
				[Entry](FRDGAsyncTask, FRHIComputeCommandList& RHICmdList)
				{
					Entry.Dispatch(RHICmdList, Entry);
				});
			Entries->Reset();
			BatchSRVs.Reset();
			BatchUAVs.Reset();
			return;
		}
		FCSClothBatchPassParameters* PassParameters = GraphBuilder.AllocParameters<FCSClothBatchPassParameters>();
		for (int32 Index = 0; Index < CSCloth_MaxBatchSRVs; ++Index) PassParameters->SRVs[Index] = BatchSRVs.IsValidIndex(Index) ? BatchSRVs[Index] : nullptr;
		for (int32 Index = 0; Index < CSCloth_MaxBatchUAVs; ++Index) PassParameters->UAVs[Index] = BatchUAVs.IsValidIndex(Index) ? BatchUAVs[Index] : nullptr;
		const TArray<FEntry, FRDGArrayAllocator>* Batch = Entries;
		GraphBuilder.AddPass(RDG_EVENT_NAME("CSCloth.Batch"), PassParameters, ERDGPassFlags::Compute,
			[Batch](FRDGAsyncTask, FRHIComputeCommandList& RHICmdList)
			{
				const int32 Num = Batch->Num();
				for (int32 Index = 0; Index < Num; ++Index)
				{
					const FEntry& Entry = (*Batch)[Index];
					Entry.Dispatch(RHICmdList, Entry);
					if (Index + 1 == Num || Entry.NumUAVs == 0) continue;
					FRHITransitionInfo Barriers[MaxDispatchUAVs];
					for (int32 View = 0; View < Entry.NumUAVs; ++View)
					{
						Barriers[View] = FRHITransitionInfo(Entry.UAVs[View]->GetRHI(), ERHIAccess::UAVCompute, ERHIAccess::UAVCompute);
					}
					RHICmdList.Transition(MakeArrayView(Barriers, Entry.NumUAVs));
				}
			});
		Entries = nullptr;
		BatchSRVs.Reset();
		BatchUAVs.Reset();
	}

private:
	struct FEntry
	{
		void (*Dispatch)(FRHIComputeCommandList&, const FEntry&) = nullptr;
		TShaderRef<FShader> Shader;
		const FShaderParametersMetadata* Metadata = nullptr;
		const void* Parameters = nullptr;
		FIntVector Groups = FIntVector::ZeroValue;
		FRDGBufferUAVRef UAVs[MaxDispatchUAVs] = {};
		int32 NumUAVs = 0;
	};

	template <typename TShaderClass>
	static void DispatchEntry(FRHIComputeCommandList& RHICmdList, const FEntry& Entry)
	{
		FComputeShaderUtils::Dispatch(RHICmdList, TShaderRef<TShaderClass>::Cast(Entry.Shader), Entry.Metadata,
			*static_cast<const typename TShaderClass::FParameters*>(Entry.Parameters), Entry.Groups);
	}

	/** 这一次派发能不能并进攒着的：同一个 buffer 不能一边 SRV 一边 UAV，并进去以后（已有的 view 不重复算）不超过 pass 参数的上限。 */
	bool Fits(TConstArrayView<FRDGBufferSRVRef> EntrySRVs, const FEntry& Entry) const
	{
		int32 NewSRVs = 0;
		for (FRDGBufferSRVRef View : EntrySRVs)
		{
			for (FRDGBufferUAVRef Other : BatchUAVs) if (Other->GetParent() == View->GetParent()) return false;
			NewSRVs += BatchSRVs.Contains(View) ? 0 : 1;
		}
		int32 NewUAVs = 0;
		for (int32 Index = 0; Index < Entry.NumUAVs; ++Index)
		{
			for (FRDGBufferSRVRef Other : BatchSRVs) if (Other->GetParent() == Entry.UAVs[Index]->GetParent()) return false;
			NewUAVs += BatchUAVs.Contains(Entry.UAVs[Index]) ? 0 : 1;
		}
		return BatchSRVs.Num() + NewSRVs <= CSCloth_MaxBatchSRVs && BatchUAVs.Num() + NewUAVs <= CSCloth_MaxBatchUAVs;
	}

	FRDGBuilder& GraphBuilder;
	const bool bMerge;
	TArray<FEntry, FRDGArrayAllocator>* Entries = nullptr;
	/** 攒着的第一次派发的名字：只攒到这一次时 pass 用它。 */
	FRDGEventName FirstName;
	TArray<FRDGBufferSRVRef, TInlineAllocator<CSCloth_MaxBatchSRVs>> BatchSRVs;
	TArray<FRDGBufferUAVRef, TInlineAllocator<CSCloth_MaxBatchUAVs>> BatchUAVs;
};

/** 一帧里注册进图的全部 sim buffer。 */
struct FCSClothGraphBuffers
{
	FRDGBufferRef Positions = nullptr;
	FRDGBufferRef PrevPositions = nullptr;
	FRDGBufferRef RestPositions = nullptr;
	FRDGBufferRef PinGroups = nullptr;
	FRDGBufferRef NormalAccum = nullptr;
	FRDGBufferRef ParticleNormals = nullptr;
	FRDGBufferRef RestNormals = nullptr;
	FRDGBufferRef Constraints = nullptr;
	FRDGBufferRef Lambdas = nullptr;
	FRDGBufferRef RestCapture = nullptr;
	FRDGBufferRef DeltaAccum = nullptr;
	FRDGBufferRef PreparedRest = nullptr;
	FRDGBufferRef TriangleParticles = nullptr;
	FRDGBufferRef CornerToParticle = nullptr;
	FRDGBufferRef RestTangents = nullptr;
	FRDGBufferRef Status = nullptr;
	FRDGBufferRef AnchorParams = nullptr;
	FRDGBufferRef FieldDirs = nullptr;
	FRDGBufferRef AnchorTargets = nullptr;
	FRDGBufferRef PrevAnchorTargets = nullptr;
	FRDGBufferRef PeelCoords = nullptr;
	FRDGBufferRef AnchorNormals = nullptr;
	FRDGBufferRef ArrivalLatch = nullptr;
};

/** 剥落的时间表填进 shader 参数；Frame 为空（重置）或没有锚点时按「没在剥」。 */
void CSCloth_SetPeel(FCSClothPeelParameters& Out, FCSClothViewCache& Views, const FCSClothGraphBuffers& B, const FCSClothFrameParams* Frame,
	bool bAnchors)
{
	Out.PeelCoords = Views.SRV(B.PeelCoords);
	Out.PeelElapsed = (Frame && bAnchors) ? Frame->PeelElapsed : -1.0f;
	Out.PeelPuffTime = Frame ? FMath::Max(Frame->PeelPuffTime, 0.0f) : 0.0f;
	Out.PeelDuration = Frame ? FMath::Max(Frame->PeelDuration, 0.0f) : 0.0f;
	Out.PeelSpreadTime = Frame ? FMath::Max(Frame->PeelSpreadTime, 0.0f) : 0.0f;
}

FCSClothGraphBuffers CSCloth_Register(FRDGBuilder& GraphBuilder, const FCSClothGpuState& State)
{
	// sim 自持的 buffer 只在本插件的 compute pass 之间流转，跨图的访问态交给 RDG 默认收尾（SRVMask）：
	// 每帧重新登记、按需转成 UAV / SRV，没有图外的消费者会撞见它们（风险一节「sim 自有 buffer 的访问态」）。
	FCSClothGraphBuffers B;
	B.Positions = GraphBuilder.RegisterExternalBuffer(State.Positions, TEXT("CSCloth.Positions"));
	B.PrevPositions = GraphBuilder.RegisterExternalBuffer(State.PrevPositions, TEXT("CSCloth.PrevPositions"));
	B.RestPositions = GraphBuilder.RegisterExternalBuffer(State.RestPositions, TEXT("CSCloth.RestPositions"));
	B.PinGroups = GraphBuilder.RegisterExternalBuffer(State.PinGroups, TEXT("CSCloth.PinGroups"));
	B.NormalAccum = GraphBuilder.RegisterExternalBuffer(State.NormalAccum, TEXT("CSCloth.NormalAccum"));
	B.ParticleNormals = GraphBuilder.RegisterExternalBuffer(State.ParticleNormals, TEXT("CSCloth.ParticleNormals"));
	B.RestNormals = GraphBuilder.RegisterExternalBuffer(State.RestNormals, TEXT("CSCloth.RestNormals"));
	B.Constraints = GraphBuilder.RegisterExternalBuffer(State.Constraints, TEXT("CSCloth.Constraints"));
	B.Lambdas = GraphBuilder.RegisterExternalBuffer(State.Lambdas, TEXT("CSCloth.Lambdas"));
	B.RestCapture = GraphBuilder.RegisterExternalBuffer(State.RestCapture, TEXT("CSCloth.RestCapture"));
	B.DeltaAccum = GraphBuilder.RegisterExternalBuffer(State.DeltaAccum, TEXT("CSCloth.DeltaAccum"));
	B.PreparedRest = GraphBuilder.RegisterExternalBuffer(State.PreparedRest, TEXT("CSCloth.PreparedRest"));
	B.TriangleParticles = GraphBuilder.RegisterExternalBuffer(State.TriangleParticles, TEXT("CSCloth.TriangleParticles"));
	B.CornerToParticle = GraphBuilder.RegisterExternalBuffer(State.CornerToParticle, TEXT("CSCloth.CornerToParticle"));
	B.RestTangents = GraphBuilder.RegisterExternalBuffer(State.RestTangents, TEXT("CSCloth.RestTangents"));
	B.Status = GraphBuilder.RegisterExternalBuffer(State.Status, TEXT("CSCloth.Status"));
	B.AnchorParams = GraphBuilder.RegisterExternalBuffer(State.AnchorParams, TEXT("CSCloth.AnchorParams"));
	B.FieldDirs = GraphBuilder.RegisterExternalBuffer(State.FieldDirs, TEXT("CSCloth.FieldDirs"));
	B.AnchorTargets = GraphBuilder.RegisterExternalBuffer(State.AnchorTargets, TEXT("CSCloth.AnchorTargets"));
	B.PrevAnchorTargets = GraphBuilder.RegisterExternalBuffer(State.PrevAnchorTargets, TEXT("CSCloth.PrevAnchorTargets"));
	B.PeelCoords = GraphBuilder.RegisterExternalBuffer(State.PeelCoords, TEXT("CSCloth.PeelCoords"));
	B.AnchorNormals = GraphBuilder.RegisterExternalBuffer(State.AnchorNormals, TEXT("CSCloth.AnchorNormals"));
	B.ArrivalLatch = GraphBuilder.RegisterExternalBuffer(State.ArrivalLatch, TEXT("CSCloth.ArrivalLatch"));
	return B;
}

/** 两条法线 pass：三角 → 定点累加，粒子 → 归一化写 ParticleNormals 并清零累加器。setup 与每帧共用。返回派发数。 */
uint32 CSCloth_AddNormalPasses(FRDGBuilder& GraphBuilder, FCSClothPassBatcher& Batcher, FCSClothViewCache& Views,
	const FCSClothGraphBuffers& B, uint32 NumTriangles, uint32 NumParticles)
{
	FGlobalShaderMap* ShaderMap = CSCloth_ShaderMap();
	{
		FCSClothAccumulateNormalsCS::FParameters* Params = GraphBuilder.AllocParameters<FCSClothAccumulateNormalsCS::FParameters>();
		Params->Positions = Views.SRV(B.Positions);
		Params->TriangleParticles = Views.SRV(B.TriangleParticles);
		Params->RW_NormalAccum = Views.UAV(B.NormalAccum);
		Params->NumTriangles = NumTriangles;
		TShaderMapRef<FCSClothAccumulateNormalsCS> Shader(ShaderMap);
		Batcher.Add(RDG_EVENT_NAME("CSCloth.AccumulateNormals"), Shader, Params, CSCloth_Groups(NumTriangles));
	}
	{
		FCSClothFinalizeNormalsCS::FParameters* Params = GraphBuilder.AllocParameters<FCSClothFinalizeNormalsCS::FParameters>();
		Params->RW_NormalAccum = Views.UAV(B.NormalAccum);
		Params->RW_ParticleNormals = Views.UAV(B.ParticleNormals);
		Params->NumParticles = NumParticles;
		TShaderMapRef<FCSClothFinalizeNormalsCS> Shader(ShaderMap);
		Batcher.Add(RDG_EVENT_NAME("CSCloth.FinalizeNormals"), Shader, Params, CSCloth_Groups(NumParticles));
	}
	return 2;
}

/** 只登记网格的 Position 与 TangentBasis 两条流（每帧的借图编辑不必为十几条不碰的流建图）；bColors 时再加上 Color（剥落写顶点色）。 */
uint64 CSCloth_MeshStreamMask(const FCSMeshResident& Resident, bool bColors = false)
{
	const int32 PositionIndex = Resident.FindStreamIndex(ECSGpuStreamRole::Position);
	const int32 TangentIndex = Resident.FindStreamIndex(ECSGpuStreamRole::TangentBasis);
	if (PositionIndex == INDEX_NONE || TangentIndex == INDEX_NONE) return 0;
	// 下标 ≥ 64 的流恒登记（见 FCSMeshEditContext 的构造函数），掩码里不用管它们。
	uint64 Mask = 0;
	if (PositionIndex < 64) Mask |= 1ull << PositionIndex;
	if (TangentIndex < 64) Mask |= 1ull << TangentIndex;
	const int32 ColorIndex = bColors ? Resident.FindStreamIndex(ECSGpuStreamRole::Color) : INDEX_NONE;
	if (ColorIndex != INDEX_NONE && ColorIndex < 64) Mask |= 1ull << ColorIndex;
	return Mask;
}

/**
 * 一帧的尾巴：法线 → 写回网格流 → 非阻塞状态回读。模拟帧与重置共用。
 *
 * 写回借 FCSMeshRenderThreadEdit 只登记 Position / TangentBasis 两条流，作用域结束时恢复它们的常态访问
 * 状态。不 bump Generation、不广播 —— 每帧只有 buffer 内容在变，渲染叶子照常画同一批 buffer（计划 D2）。返回派发数。
 * Frame（模拟帧有、重置没有）：外部锚点时按 ArrivalDistance 顺带数带锚点的顶点里有多少离本帧末的锚点不到它（状态 [1] / [2]，
 * UCSClothSimComponent::GetArrivedFraction）；bPeelColors 时把剥落写进顶点色、还贴着的布沿法线往外挪 PeelSurfaceOffset。
 */
uint32 CSCloth_AddWriteBackPasses(FRDGBuilder& GraphBuilder, FCSClothPassBatcher& Batcher, FCSClothViewCache& Views,
	FCSClothGpuState& State, const FCSClothGraphBuffers& B, FCSMeshResident& Resident, const FVector3f& SimOrigin,
	const FCSClothFrameParams* Frame = nullptr)
{
	uint32 NumDispatches = CSCloth_AddNormalPasses(GraphBuilder, Batcher, Views, B, State.NumTriangles, State.NumParticles);
	// 下面是清零、借图写回与回读：攒着的派发先进图。
	Batcher.Flush();

	// 状态在写回前清零：RW_Status[0] 数的是「这一帧」写回时撞见的非有限粒子。
	AddClearUAVPass(GraphBuilder, Views.UAV(B.Status), 0u);

	// 到位只按宿主交的锚点数（rest 跟宿主走的锚点没有「到位」可言）。
	const float ArrivalDistance = (Frame && Frame->bExternalAnchors) ? Frame->ArrivalDistance : 0.0f;
	const bool bPeelColors = Frame && Frame->bPeelColors && State.bHasAnchors;
	if (State.NumRenderVertices <= Resident.VertexCapacity)
	{
		FCSMeshRenderThreadEdit Edit(GraphBuilder, Resident, CSCloth_MeshStreamMask(Resident, bPeelColors));
		FRDGBufferRef MeshPositions = Edit->Positions();
		FRDGBufferRef MeshTangents = Edit->Tangents();
		FRDGBufferRef MeshColors = bPeelColors ? Edit->Colors() : nullptr;
		if (MeshPositions && MeshTangents)
		{
			FCSClothSkinBackCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothSkinBackCS::FParameters>();
			P->Positions = Views.SRV(B.Positions);
			P->CornerToParticle = Views.SRV(B.CornerToParticle);
			P->ParticleNormals = Views.SRV(B.ParticleNormals);
			P->RestNormals = Views.SRV(B.RestNormals);
			P->RestTangents = Views.SRV(B.RestTangents);
			P->RW_MeshPositions = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(MeshPositions, PF_R32_FLOAT));
			P->RW_MeshTangents = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(MeshTangents, PF_R32_UINT));
			P->RW_Status = Views.UAV(B.Status);
			P->AnchorParams = Views.SRV(B.AnchorParams);
			P->AnchorTargets = Views.SRV(B.AnchorTargets);
			P->SimOrigin = SimOrigin;
			P->NumRenderVertices = State.NumRenderVertices;
			const bool bCount = State.bHasAnchors && ArrivalDistance > 0.0f;
			P->ArrivalDistanceSq = bCount ? ArrivalDistance * ArrivalDistance : 0.0f;
			P->bCountArrival = bCount ? 1u : 0u;
			// 顶点色流（剥落）：没有这条流或不写时绑一个一格的占位（shader 的分支里引用着它）。
			FRDGBufferRef Colors = MeshColors ? MeshColors
				: GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1), TEXT("CSCloth.NoPeelColors"));
			P->RW_MeshColors = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Colors, PF_R32_UINT));
			P->bPeelColors = MeshColors ? 1u : 0u;
			CSCloth_SetPeel(P->Peel, Views, B, Frame, State.bHasAnchors);
			P->PeelFadeTime = Frame ? FMath::Max(Frame->PeelFadeTime, 1e-3f) : 1.0f;
			P->PeelFastFadeFraction = Frame ? FMath::Clamp(Frame->PeelFastFadeFraction, 0.0f, 1.0f) : 0.0f;
			P->PeelFastFadeScale = Frame ? FMath::Clamp(Frame->PeelFastFadeScale, 0.01f, 1.0f) : 1.0f;
			P->PeelSurfaceOffset = Frame ? FMath::Max(Frame->PeelSurfaceOffset, 0.0f) : 0.0f;
			TShaderMapRef<FCSClothSkinBackCS> Shader(CSCloth_ShaderMap());
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCloth.SkinBack"), Shader, P, CSCloth_Groups(State.NumRenderVertices));
			++NumDispatches;
		}
	}

	// 非阻塞的状态回读：上一份还在途就跳过这一帧（NaN 不会自己消失，下一份照样能看见）。
	if (!State.StatusReadback)
	{
		State.StatusReadback = new FRHIGPUBufferReadback(TEXT("CSCloth.StatusReadback"));
		AddEnqueueCopyPass(GraphBuilder, State.StatusReadback, B.Status, sizeof(uint32) * CS_CLOTH_STATUS_UINTS);
	}
	return NumDispatches;
}

/** 把落地的状态回读收进原子量；没落地就什么都不做（下一帧再看）。 */
void CSCloth_PollStatus(FCSClothGpuState& State)
{
	if (!State.StatusReadback || !State.StatusReadback->IsReady()) return;
	if (const uint32* Values = static_cast<const uint32*>(State.StatusReadback->Lock(sizeof(uint32) * CS_CLOTH_STATUS_UINTS)))
	{
		State.NonFiniteParticles.store(Values[0], std::memory_order_relaxed);
		// 两个数在同一份回读里：先存到位的、再存总数（读的一方先读总数），比例不会拿到两帧拼起来的一对。
		State.ArrivedCorners.store(Values[CS_CLOTH_STATUS_ARRIVED], std::memory_order_relaxed);
		State.AnchoredCorners.store(Values[CS_CLOTH_STATUS_ANCHORED], std::memory_order_release);
		// 布离身体的平均偏移：shader 按 int 补码加进 uint，原样按 int 读回。
		State.OffsetSumX.store(int32(Values[CS_CLOTH_STATUS_OFFSET_X + 0]), std::memory_order_relaxed);
		State.OffsetSumY.store(int32(Values[CS_CLOTH_STATUS_OFFSET_X + 1]), std::memory_order_relaxed);
		State.OffsetSumZ.store(int32(Values[CS_CLOTH_STATUS_OFFSET_X + 2]), std::memory_order_relaxed);
		State.OffsetSamples.store(Values[CS_CLOTH_STATUS_OFFSET_COUNT], std::memory_order_release);
		State.StatusReadback->Unlock();
	}
	delete State.StatusReadback;
	State.StatusReadback = nullptr;
}
}

FCSClothGpuState::~FCSClothGpuState()
{
	// 回读对象只能在渲染线程删：组件的释放路径保证最后一份引用在渲染命令里放掉。
	// 万一走到别的线程（引擎关闭期间的强制回收），宁可漏掉这几十字节也不在错误的线程上碰 RHI。
	if (StatusReadback && IsInRenderingThread()) delete StatusReadback;
	StatusReadback = nullptr;
}

namespace CSClothRender
{
bool SavingsOn(int32 SwitchValue)
{
	const bool bRenderThread = IsInRenderingThread();
	const int32 Period = bRenderThread ? CVarCSClothABTestPeriod.GetValueOnRenderThread() : CVarCSClothABTestPeriod.GetValueOnGameThread();
	// 交错 A/B 只翻值为 1 的开关：0 恒关，≥ 2 恒开（不参加这一次 A/B，只量其余几个时用）。
	if (Period <= 0 || SwitchValue != 1) return SwitchValue != 0;
	// 渲染线程执行第 N 帧的命令时 GFrameCounterRenderThread 就是游戏线程入队时的 GFrameCounter：两边对同一帧给出同一个答案。
	const uint64 Frame = bRenderThread ? GFrameCounterRenderThread : GFrameCounter;
	return ((Frame / uint64(Period)) & 1ull) != 0;
}

bool IsABTestActive()
{
	return (IsInRenderingThread() ? CVarCSClothABTestPeriod.GetValueOnRenderThread() : CVarCSClothABTestPeriod.GetValueOnGameThread()) > 0;
}

void InitState_RenderThread(FRHICommandListImmediate& RHICmdList, FCSClothGpuState& State,
	const FCSClothSetupData& Data, FCSMeshResident& Resident)
{
	check(IsInRenderingThread());

	State.NumParticles = uint32(Data.NumParticles);
	State.NumConstraints = uint32(Data.Constraints.Num());
	State.NumTriangles = uint32(Data.TriangleParticles.Num() / 3);
	State.NumRenderVertices = uint32(Data.NumRenderVertices);
	State.NumPinGroups = uint32(FMath::Max(Data.PinGroupReach.Num(), 1));
	State.ColorRanges = Data.ColorRanges;
	State.GlueColorBegin = FMath::Clamp(Data.GlueColorBegin, 0, Data.ColorRanges.Num());
	State.GlueColorEnd = FMath::Clamp(Data.GlueColorEnd, State.GlueColorBegin, Data.ColorRanges.Num());
	State.LastSubstepDt = 0.0f;
	State.NonFiniteParticles.store(0, std::memory_order_relaxed);
	State.AnchoredCorners.store(0, std::memory_order_relaxed);
	State.ArrivedCorners.store(0, std::memory_order_relaxed);
	State.OffsetSamples.store(0, std::memory_order_relaxed);
	State.OffsetSumX.store(0, std::memory_order_relaxed);
	State.OffsetSumY.store(0, std::memory_order_relaxed);
	State.OffsetSumZ.store(0, std::memory_order_relaxed);

	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCloth.Setup"));
	const uint32 N = FMath::Max(State.NumParticles, 1u);

	FCSClothGraphBuffers B;
	B.Positions = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.Positions"), Data.RestPositions);
	B.PrevPositions = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.PrevPositions"), Data.RestPositions);
	B.RestPositions = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.RestPositions"), Data.RestPositions);
	B.PinGroups = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.PinGroups"), Data.PinGroups);
	B.Constraints = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.Constraints"), Data.Constraints);
	B.TriangleParticles = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.TriangleParticles"), Data.TriangleParticles);
	B.CornerToParticle = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.CornerToParticle"), Data.CornerToParticle);

	// 粒子法线先填 +Z：法线 pass 只覆盖累加出非零和的粒子，其余（不属于任何三角的孤立粒子）留着这个兜底。
	TArray<FVector4f> UpNormals;
	UpNormals.Init(FVector4f(0.0f, 0.0f, 1.0f, 0.0f), int32(N));
	B.ParticleNormals = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.ParticleNormals"), UpNormals);
	B.RestNormals = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), N), TEXT("CSCloth.RestNormals"));

	B.NormalAccum = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(int32), N * 3), TEXT("CSCloth.NormalAccum"));
	B.Lambdas = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(float), FMath::Max(State.NumConstraints, 1u)), TEXT("CSCloth.Lambdas"));
	B.RestCapture = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(float), FMath::Max(State.NumConstraints, 1u)), TEXT("CSCloth.RestCapture"));
	B.DeltaAccum = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(int32), N * 4), TEXT("CSCloth.DeltaAccum"));
	B.Status = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CS_CLOTH_STATUS_UINTS), TEXT("CSCloth.Status"));
	B.RestTangents = GraphBuilder.CreateBuffer(
		FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), FMath::Max(State.NumRenderVertices, 1u) * 2), TEXT("CSCloth.RestTangents"));

	// 锚点与场：没有锚点时建 1 个元素的占位 —— shader 参数必须绑上，bAnchors = 0 时 shader 不去读。
	State.bHasAnchors = Data.HasAnchors();
	State.bAllFreeAnchored = State.bHasAnchors && Data.NumAnchored == Data.NumParticles - Data.NumPinned;
	// 有效原长只在胀缩时用（胀缩只作用在带锚点的布上），没有锚点时同样只建占位。
	B.PreparedRest = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(float),
		State.bHasAnchors ? FMath::Max(State.NumConstraints, 1u) : 1u), TEXT("CSCloth.PreparedRest"));
	if (State.bHasAnchors)
	{
		B.AnchorParams = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.AnchorParams"), Data.AnchorParams);
		B.FieldDirs = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.FieldDirs"), Data.FieldDirs);
		// 锚点起点 = rest 位置：宿主第一次交位置之前，跟随阶段原地不动。
		B.AnchorTargets = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.AnchorTargets"), Data.RestPositions);
		B.PrevAnchorTargets = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.PrevAnchorTargets"), Data.RestPositions);
		// 块内先后：setup 没算（数量对不上）时全是 0 —— 整块同一刻松开。法线在第一次蒙皮带法线时才写，先清零（= 不鼓）。
		TArray<float> PeelCoords = Data.PeelCoords;
		if (PeelCoords.Num() != int32(N)) PeelCoords.Init(0.0f, int32(N));
		B.PeelCoords = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.PeelCoords"), PeelCoords);
		TArray<FVector4f> ZeroNormals;
		ZeroNormals.Init(FVector4f(0.0f, 0.0f, 0.0f, 0.0f), int32(N));
		B.AnchorNormals = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.AnchorNormals"), ZeroNormals);
		TArray<uint32> ZeroLatch;
		ZeroLatch.Init(0u, int32(N));
		B.ArrivalLatch = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.ArrivalLatch"), ZeroLatch);
	}
	else
	{
		const TArray<FVector4f> Placeholder = { FVector4f(0.0f, 0.0f, 0.0f, 0.0f) };
		B.AnchorParams = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.AnchorParams"), Placeholder);
		B.FieldDirs = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.FieldDirs"), Placeholder);
		B.AnchorTargets = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.AnchorTargets"), Placeholder);
		B.PrevAnchorTargets = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.PrevAnchorTargets"), Placeholder);
		const TArray<float> PeelPlaceholder = { 0.0f };
		B.PeelCoords = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.PeelCoords"), PeelPlaceholder);
		B.AnchorNormals = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.AnchorNormals"), Placeholder);
		const TArray<uint32> LatchPlaceholder = { 0u };
		B.ArrivalLatch = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.ArrivalLatch"), LatchPlaceholder);
	}

	// 法线与 Jacobi 两个累加器的不变式都是「两次使用之间恒为零」：读完即清（Finalize / ApplyJacobi），起点在这里清。
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.NormalAccum), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.DeltaAccum), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.Lambdas), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.RestCapture), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.PreparedRest), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.Status), 0u);

	// rest 切线基 = 网格切线流此刻的原样拷贝（含副切线符号；CPU 快照解包时把符号丢了，所以不从那边来）。
	{
		FCSMeshRenderThreadEdit Edit(GraphBuilder, Resident, CSCloth_MeshStreamMask(Resident));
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

	{
		// setup 一次性：照旧每次派发一个 pass。
		FCSClothViewCache Views(GraphBuilder, false);
		FCSClothPassBatcher Batcher(GraphBuilder, false);
		CSCloth_AddNormalPasses(GraphBuilder, Batcher, Views, B, State.NumTriangles, State.NumParticles);
	}
	AddCopyBufferPass(GraphBuilder, B.RestNormals, B.ParticleNormals);

	State.Positions = GraphBuilder.ConvertToExternalBuffer(B.Positions);
	State.PrevPositions = GraphBuilder.ConvertToExternalBuffer(B.PrevPositions);
	State.RestPositions = GraphBuilder.ConvertToExternalBuffer(B.RestPositions);
	State.PinGroups = GraphBuilder.ConvertToExternalBuffer(B.PinGroups);
	State.NormalAccum = GraphBuilder.ConvertToExternalBuffer(B.NormalAccum);
	State.ParticleNormals = GraphBuilder.ConvertToExternalBuffer(B.ParticleNormals);
	State.RestNormals = GraphBuilder.ConvertToExternalBuffer(B.RestNormals);
	State.Constraints = GraphBuilder.ConvertToExternalBuffer(B.Constraints);
	State.Lambdas = GraphBuilder.ConvertToExternalBuffer(B.Lambdas);
	State.RestCapture = GraphBuilder.ConvertToExternalBuffer(B.RestCapture);
	State.DeltaAccum = GraphBuilder.ConvertToExternalBuffer(B.DeltaAccum);
	State.PreparedRest = GraphBuilder.ConvertToExternalBuffer(B.PreparedRest);
	State.TriangleParticles = GraphBuilder.ConvertToExternalBuffer(B.TriangleParticles);
	State.CornerToParticle = GraphBuilder.ConvertToExternalBuffer(B.CornerToParticle);
	State.RestTangents = GraphBuilder.ConvertToExternalBuffer(B.RestTangents);
	State.Status = GraphBuilder.ConvertToExternalBuffer(B.Status);
	State.AnchorParams = GraphBuilder.ConvertToExternalBuffer(B.AnchorParams);
	State.FieldDirs = GraphBuilder.ConvertToExternalBuffer(B.FieldDirs);
	State.AnchorTargets = GraphBuilder.ConvertToExternalBuffer(B.AnchorTargets);
	State.PrevAnchorTargets = GraphBuilder.ConvertToExternalBuffer(B.PrevAnchorTargets);
	State.PeelCoords = GraphBuilder.ConvertToExternalBuffer(B.PeelCoords);
	State.AnchorNormals = GraphBuilder.ConvertToExternalBuffer(B.AnchorNormals);
	State.ArrivalLatch = GraphBuilder.ConvertToExternalBuffer(B.ArrivalLatch);

	GraphBuilder.Execute();
}

/** 螺旋线曲线力的一帧参数填进 shader 参数（体积里的 Helix* 与推粒子的 PHelix* 同一套）。 */
static void CSCloth_SetHelix(const FCSClothHelixFrame& Helix, uint32& bOut, FVector3f& Base, float& Scale, FVector3f& Components,
	float& MaxRadius, float& AirResist, FVector4f& Shape, uint32& Count, FVector4f& Ramps, FVector4f& Shape2)
{
	bOut = Helix.bEnabled ? 1u : 0u;
	Base = Helix.Base;
	Scale = Helix.Scale;
	Components = FVector3f(Helix.Follow, Helix.Suction, Helix.Orbit);
	MaxRadius = FMath::Max(Helix.MaxRadius, 1.0f);
	AirResist = FMath::Max(Helix.AirResist, 0.0f);
	Shape = FVector4f(Helix.Radius, FMath::Max(Helix.Height, 1.0f), Helix.Twist, Helix.PhaseStep);
	Count = uint32(FMath::Clamp(Helix.Count, 1, 4));
	Ramps = FVector4f(Helix.FollowRampStart, Helix.FollowRampEnd, Helix.OrbitRampEnd, Helix.LengthFadeStart);
	Shape2 = FVector4f(FMath::Clamp(Helix.CloseStart, 0.0f, 1.0f), FMath::Clamp(Helix.ReachAtBase, 0.0f, 1.0f), 0.0f, 0.0f);
}

/**
 * 一帧的 GPU 流体（UCSClothSimComponent::bFluidField）：锚点更新之后、第一个 substep 之前，每层一步 —— 撒源 → 叠源与外力 → 平流 →
 * 散度 → Jacobi × N（用上一帧的压力当初值）→ 投影。OutVelocity 是各层本帧末的速度（PredictCS 采样），OutLayerMask 的位标出哪几层有。
 * ⚠️ 调用前 Batcher 要先 Flush（这里的 pass 都直接加进图）。
 */
static void CSCloth_RecordFluid(FRDGBuilder& GraphBuilder, FCSClothGpuState& State, const FCSClothFrameParams& Params,
	const FCSClothGraphBuffers& B, FRDGBufferRef PinTransforms, FCSClothViewCache& Views, FRDGBufferRef OutVelocity[2],
	uint32& OutLayerMask, uint32& NumDispatches)
{
	FGlobalShaderMap* ShaderMap = CSCloth_ShaderMap();
	const FIntVector Dims = Params.FluidDims;
	const uint32 NumCells = uint32(Dims.X) * uint32(Dims.Y) * uint32(Dims.Z);
	const bool bRebuild = Params.bFluidReset || State.FluidDims != Dims || !State.FluidVelocity[0][0].IsValid();
	FRDGBufferRef Velocity[2][2];
	FRDGBufferRef Pressure[2];
	for (int32 Layer = 0; Layer < 2; ++Layer)
	{
		for (int32 Index = 0; Index < 2; ++Index)
		{
			if (bRebuild)
			{
				Velocity[Layer][Index] = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), NumCells), TEXT("CSCloth.FluidVelocity"));
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Velocity[Layer][Index]), 0u);
			}
			else
			{
				Velocity[Layer][Index] = GraphBuilder.RegisterExternalBuffer(State.FluidVelocity[Layer][Index]);
			}
		}
		if (bRebuild)
		{
			Pressure[Layer] = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(float), NumCells), TEXT("CSCloth.FluidPressure"));
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Pressure[Layer]), 0u);
		}
		else
		{
			Pressure[Layer] = GraphBuilder.RegisterExternalBuffer(State.FluidPressure[Layer]);
		}
	}
	if (bRebuild)
	{
		State.FluidDims = Dims;
		for (int32 Layer = 0; Layer < 2; ++Layer)
		{
			State.FluidCurrent[Layer] = 0;
			State.FluidLayerValid[Layer] = false;
		}
	}

	FCSClothFluidGridParameters Grid;
	Grid.FluidDims = FUintVector3(uint32(Dims.X), uint32(Dims.Y), uint32(Dims.Z));
	Grid.FluidOrigin = Params.FluidOrigin;
	Grid.FluidVoxel = Params.FluidVoxel;
	Grid.FluidInvVoxel = 1.0f / FMath::Max(Params.FluidVoxel, 1e-3f);
	Grid.FluidDt = Params.FluidDt;
	const FIntVector CellGroups = FComputeShaderUtils::GetGroupCount(Dims, FIntVector(4, 4, 4));
	// Jacobi 来回倒偶数次，最后一次写回常驻的那一份（下一帧的初值）。
	const int32 Iterations = FMath::Max(2, (FMath::Clamp(Params.FluidIterations, 1, 200) + 1) & ~1);

	for (int32 Layer = 0; Layer < 2; ++Layer)
	{
		const FCSClothFluidLayerFrame& L = Params.FluidLayers[Layer];
		if (!L.bActive) continue;
		RDG_EVENT_SCOPE(GraphBuilder, "CSCloth.Fluid%d", Layer);
		int32& Current = State.FluidCurrent[Layer];
		if (L.bReset)
		{
			if (!bRebuild)
			{
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Velocity[Layer][0]), 0u);
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Velocity[Layer][1]), 0u);
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Pressure[Layer]), 0u);
			}
			Current = 0;
			// 开始那一刻拿上一层此刻的速度当初值（Houdini pyrosolver5 起始帧喂进 PyroVel1）：上一层这一帧已经走完。
			if (L.bInitFromPrevious && Layer > 0 && Params.FluidLayers[Layer - 1].bActive)
			{
				AddCopyBufferPass(GraphBuilder, Velocity[Layer][0], Velocity[Layer - 1][State.FluidCurrent[Layer - 1]]);
			}
		}
		const int32 Next = 1 - Current;
		// 域挪了（bFluidDomainFollow）：这一层上一帧的速度与压力错开读。这一帧刚清零 / 刚拿上一层当初值的不用。
		const FIntVector Shift = (bRebuild || L.bReset) ? FIntVector::ZeroValue : Params.FluidShift;

		FRDGBufferRef Accum = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(int32), NumCells * 4u), TEXT("CSCloth.FluidAccum"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Accum), 0u);
		if (L.SourceAmount > 0.0f && Params.FluidDt > 0.0f)
		{
			FCSClothFluidSplatCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothFluidSplatCS::FParameters>();
			P->Grid = Grid;
			P->RW_FluidAccum = GraphBuilder.CreateUAV(Accum);
			P->RestPositions = Views.SRV(B.RestPositions);
			P->PinTransforms = Views.SRV(PinTransforms);
			P->AnchorParams = Views.SRV(B.AnchorParams);
			P->AnchorTargets = Views.SRV(B.AnchorTargets);
			P->PrevAnchorTargets = Views.SRV(B.PrevAnchorTargets);
			P->NumParticles = State.NumParticles;
			P->bExternalAnchors = Params.bExternalAnchors ? 1u : 0u;
			P->FluidInvFrameDt = 1.0f / Params.FluidDt;
			P->FluidSourceVerticalScale = Params.FluidSourceVerticalScale;
			TShaderMapRef<FCSClothFluidSplatCS> Shader(ShaderMap);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCloth.FluidSplat"), Shader, P, CSCloth_Groups(State.NumParticles));
			++NumDispatches;
		}
		{
			FCSClothFluidSourceCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothFluidSourceCS::FParameters>();
			P->Grid = Grid;
			P->FluidIn = GraphBuilder.CreateSRV(Velocity[Layer][Current]);
			P->RW_FluidOut = GraphBuilder.CreateUAV(Velocity[Layer][Next]);
			P->FluidAccum = GraphBuilder.CreateSRV(Accum);
			P->FluidShift = Shift;
			P->FluidSourceAmount = L.SourceAmount;
			P->FluidDisturbance = L.Disturbance;
			P->FluidDisturbanceBlock = FMath::Max(L.DisturbanceBlock, 1.0f);
			P->FluidDisturbanceTime = L.DisturbanceTime;
			P->bFluidDisturbanceDensity = L.bDisturbanceUsesDensity ? 1u : 0u;
			P->FluidTurbulence = L.Turbulence;
			P->FluidTurbulenceFrequency = L.TurbulenceFrequency;
			P->FluidTurbulenceOffset = L.TurbulenceOffset;
			P->bFluidTurbulenceDensity = L.bTurbulenceUsesDensity ? 1u : 0u;
			P->FluidDissipation = L.DissipationFactor;
			CSCloth_SetHelix(L.Curve, P->bHelix, P->HelixBase, P->HelixScale, P->HelixComponents,
				P->HelixMaxRadius, P->HelixAirResist, P->HelixShape, P->HelixCount, P->HelixRamps, P->HelixShape2);
			TShaderMapRef<FCSClothFluidSourceCS> Shader(ShaderMap);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCloth.FluidSource"), Shader, P, CellGroups);
			++NumDispatches;
		}
		{
			FCSClothFluidAdvectCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothFluidAdvectCS::FParameters>();
			P->Grid = Grid;
			P->FluidIn = GraphBuilder.CreateSRV(Velocity[Layer][Next]);
			P->RW_FluidOut = GraphBuilder.CreateUAV(Velocity[Layer][Current]);
			TShaderMapRef<FCSClothFluidAdvectCS> Shader(ShaderMap);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCloth.FluidAdvect"), Shader, P, CellGroups);
			++NumDispatches;
		}
		FRDGBufferRef Divergence = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(float), NumCells), TEXT("CSCloth.FluidDivergence"));
		{
			FCSClothFluidDivergenceCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothFluidDivergenceCS::FParameters>();
			P->Grid = Grid;
			P->FluidIn = GraphBuilder.CreateSRV(Velocity[Layer][Current]);
			P->RW_FluidDivergence = GraphBuilder.CreateUAV(Divergence);
			TShaderMapRef<FCSClothFluidDivergenceCS> Shader(ShaderMap);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCloth.FluidDivergence"), Shader, P, CellGroups);
			++NumDispatches;
		}
		FRDGBufferRef PressureTemp = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(float), NumCells), TEXT("CSCloth.FluidPressureTemp"));
		const FRDGBufferSRVRef DivergenceSRV = GraphBuilder.CreateSRV(Divergence);
		for (int32 Iteration = 0; Iteration < Iterations; ++Iteration)
		{
			const bool bEven = (Iteration & 1) == 0;
			FCSClothFluidJacobiCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothFluidJacobiCS::FParameters>();
			P->Grid = Grid;
			P->FluidPressureIn = GraphBuilder.CreateSRV(bEven ? Pressure[Layer] : PressureTemp);
			P->FluidDivergence = DivergenceSRV;
			P->RW_FluidPressure = GraphBuilder.CreateUAV(bEven ? PressureTemp : Pressure[Layer]);
			// 第一次读的是上一帧的压力（当初值）：域挪了就错开读。
			P->FluidPressureShift = Iteration == 0 ? Shift : FIntVector::ZeroValue;
			TShaderMapRef<FCSClothFluidJacobiCS> Shader(ShaderMap);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCloth.FluidJacobi"), Shader, P, CellGroups);
			++NumDispatches;
		}
		{
			FCSClothFluidProjectCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothFluidProjectCS::FParameters>();
			P->Grid = Grid;
			P->FluidIn = GraphBuilder.CreateSRV(Velocity[Layer][Current]);
			P->FluidPressureIn = GraphBuilder.CreateSRV(Pressure[Layer]);
			P->RW_FluidOut = GraphBuilder.CreateUAV(Velocity[Layer][Next]);
			TShaderMapRef<FCSClothFluidProjectCS> Shader(ShaderMap);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCloth.FluidProject"), Shader, P, CellGroups);
			++NumDispatches;
		}
		Current = Next;
		OutVelocity[Layer] = Velocity[Layer][Current];
		OutLayerMask |= 1u << Layer;
		State.FluidLayerValid[Layer] = true;
	}

	if (bRebuild)
	{
		for (int32 Layer = 0; Layer < 2; ++Layer)
		{
			for (int32 Index = 0; Index < 2; ++Index) State.FluidVelocity[Layer][Index] = GraphBuilder.ConvertToExternalBuffer(Velocity[Layer][Index]);
			State.FluidPressure[Layer] = GraphBuilder.ConvertToExternalBuffer(Pressure[Layer]);
		}
	}
}

/**
 * 一帧的全部 pass（SimulateFrame_RenderThread 的录制部分），返回 compute 派发数。GPU 统计（`stat gpu` / csvprofile 的
 * GPU/CSCloth）的事件作用域随本函数结束：新 GPU profiler 要求它在 GraphBuilder.Execute() 之前关上。
 */
static uint32 CSCloth_RecordFrame(FRDGBuilder& GraphBuilder, FCSClothGpuState& State, const FCSClothFrameParams& Params,
	FCSMeshResident& Resident)
{
	RDG_EVENT_SCOPE_STAT(GraphBuilder, CSCloth, "CSCloth");
	const int32 Substeps = FMath::Clamp(Params.Substeps, 1, 64);
	const int32 Iterations = FMath::Clamp(Params.Iterations, 1, 16);
	const float Dt = FMath::Max(Params.SubstepDt, 1e-6f);
	const float PrevDt = State.LastSubstepDt > 0.0f ? State.LastSubstepDt : Dt;
	FGlobalShaderMap* ShaderMap = CSCloth_ShaderMap();
	const FCSClothGraphBuffers B = CSCloth_Register(GraphBuilder, State);
	uint32 NumDispatches = 0;
	// r.CSCloth.MergePasses：下面的 compute 派发经 Batcher 录（相邻不冲突的并进一个 RDG pass），view 每帧每个 buffer 一份。
	// 拷贝 / 清零 / 借图写回这类别的 pass 加进图之前都先 Batcher.Flush()。
	const bool bMergePasses = CSClothRender::SavingsOn(CVarCSClothMergePasses.GetValueOnRenderThread());
	FCSClothViewCache Views(GraphBuilder, bMergePasses);
	FCSClothPassBatcher Batcher(GraphBuilder, bMergePasses);

	FRDGBufferRef PinTransforms = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.PinTransforms"), Params.PinTransforms);
	const uint32 NumColliders = uint32(Params.Colliders.Num() / CS_CLOTH_COLLIDER_FLOAT4S);
	FRDGBufferRef Colliders = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.Colliders"), Params.Colliders);

	// 锚点：外部位置每帧先把本帧的推成上一帧的，有新位置再写进来 —— 宿主这一帧没交，锚点就原地不动，
	// 而不是在两帧前与上一帧的位置之间再插值一遍。
	const bool bAnchors = State.bHasAnchors;
	// GPU 蒙皮锚点：第一次交来的数据建成常驻 buffer（setup 换了新状态时组件会再交一次）。
	if (Params.SkinUpload.IsValid() && bAnchors)
	{
		const FCSClothAnchorSkinUpload& Upload = *Params.SkinUpload;
		if (Upload.Sources.Num() == int32(State.NumParticles) && Upload.Weights.Num() == int32(State.NumParticles)
			&& Upload.Positions.Num() > 0 && Upload.InfluencesPerVertex > 0
			&& Upload.Influences.Num() == Upload.Positions.Num() * int32(Upload.InfluencesPerVertex))
		{
			State.SkinPositions = GraphBuilder.ConvertToExternalBuffer(CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.SkinPositions"), Upload.Positions));
			State.SkinNormals.SafeRelease();
			if (Upload.Normals.Num() == Upload.Positions.Num())
			{
				State.SkinNormals = GraphBuilder.ConvertToExternalBuffer(CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.SkinNormals"), Upload.Normals));
			}
			State.SkinInfluences = GraphBuilder.ConvertToExternalBuffer(CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.SkinInfluences"), Upload.Influences));
			State.AnchorSkinSources = GraphBuilder.ConvertToExternalBuffer(CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.AnchorSkinSources"), Upload.Sources));
			State.AnchorSkinWeights = GraphBuilder.ConvertToExternalBuffer(CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.AnchorSkinWeights"), Upload.Weights));
			State.SkinVertices = uint32(Upload.Positions.Num());
			State.SkinInfluencesPerVertex = Upload.InfluencesPerVertex;
		}
	}
	// 剥落前的鼓起要锚点处身体的法线：只有 GPU 蒙皮锚点、交过 rest 法线时这一帧顺带蒙出来。
	bool bAnchorNormals = false;
	if (bAnchors && Params.bExternalAnchors)
	{
		Batcher.Flush();
		AddCopyBufferPass(GraphBuilder, B.PrevAnchorTargets, B.AnchorTargets);
		if (Params.bSkinAnchors && State.SkinPositions.IsValid() && Params.SkinBones.Num() >= 3)
		{
			// 每帧只传骨骼矩阵（几 KB），锚点在这一次派发里蒙皮出来，代替 CPU 蒙皮 + 0.5 MB 的锚点上传。
			FCSClothSkinAnchorsCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothSkinAnchorsCS::FParameters>();
			P->RW_AnchorTargets = Views.UAV(B.AnchorTargets);
			bAnchorNormals = Params.bAnchorNormals && State.SkinNormals.IsValid();
			P->RW_AnchorNormals = Views.UAV(B.AnchorNormals);
			P->SkinNormals = Views.SRV(bAnchorNormals ? GraphBuilder.RegisterExternalBuffer(State.SkinNormals)
				: GraphBuilder.RegisterExternalBuffer(State.SkinPositions));
			P->bSkinNormals = bAnchorNormals ? 1u : 0u;
			P->RestPositions = Views.SRV(B.RestPositions);
			P->SkinPositions = Views.SRV(GraphBuilder.RegisterExternalBuffer(State.SkinPositions));
			P->SkinInfluences = Views.SRV(GraphBuilder.RegisterExternalBuffer(State.SkinInfluences));
			P->AnchorSkinSources = Views.SRV(GraphBuilder.RegisterExternalBuffer(State.AnchorSkinSources));
			P->AnchorSkinWeights = Views.SRV(GraphBuilder.RegisterExternalBuffer(State.AnchorSkinWeights));
			P->SkinBones = Views.SRV(CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.SkinBones"), Params.SkinBones));
			P->AnchorToSim0 = Params.AnchorToSim[0];
			P->AnchorToSim1 = Params.AnchorToSim[1];
			P->AnchorToSim2 = Params.AnchorToSim[2];
			P->NumParticles = State.NumParticles;
			P->SkinVertices = State.SkinVertices;
			P->SkinInfluencesPerVertex = State.SkinInfluencesPerVertex;
			P->SkinBoneCount = uint32(Params.SkinBones.Num() / 3);
			TShaderMapRef<FCSClothSkinAnchorsCS> Shader(ShaderMap);
			Batcher.Add(RDG_EVENT_NAME("CSCloth.SkinAnchors"), Shader, P, CSCloth_Groups(State.NumParticles));
			++NumDispatches;
		}
		else if (Params.AnchorTargets.Num() == int32(State.NumParticles))
		{
			FRDGBufferRef Upload = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.AnchorUpload"), Params.AnchorTargets);
			Batcher.Flush();
			AddCopyBufferPass(GraphBuilder, B.AnchorTargets, Upload);
		}
	}
	// 到位遮罩与「回到身上就钉住」：GPU 蒙皮锚点（有参考姿态的源顶点）、宿主开了遮罩时才有。遮罩与钉住的标记都在喊收回时清零
	//（标记在这一帧的预测之前清），之后 ArrivalMaskCS 每帧末写、PredictCS 下一帧读。
	FRHITexture* ArrivalMaskRHI = Params.ArrivalMaskResource ? Params.ArrivalMaskResource->GetRenderTargetTexture() : nullptr;
	const bool bArrivalPass = bAnchors && ArrivalMaskRHI && Params.ArrivalDistance > 0.0f && State.SkinPositions.IsValid()
		&& State.AnchorSkinSources.IsValid() && State.AnchorSkinWeights.IsValid()
		&& Params.ArrivalMaskDims.GetMin() > 0 && Params.ArrivalMaskCols > 0;
	const bool bArrivalLatch = bArrivalPass && Params.bWriteArrivalMask;
	if (bArrivalPass && Params.bClearArrivalMask)
	{
		Batcher.Flush();
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.ArrivalLatch), 0u);
	}
	// 放开前整块布只是跟着锚点走：约束与碰撞都不解，写回的正好是锚点的形状（动画角色的样子）。
	const bool bFollow = bAnchors && Params.ReleaseState == CS_CLOTH_RELEASE_FOLLOW;
	// 放开后布的边长按 restlengthchange 胀缩（CSClothBandSplit.h「布的胀缩」）；跟随阶段与无锚点的布不碰 AnchorParams。
	const bool bClothRestScale = bAnchors && !bFollow && Params.bClothRestScale;
	// 圈开口时留下拉长（RestCapture）：同样只对放开后的带锚点布。
	const float RingOpenStretchKeep = (bAnchors && !bFollow) ? FMath::Clamp(Params.RingOpenStretchKeep, 0.0f, 1.0f) : 0.0f;

	// 锚点绳：放开之后、刚度 > 0 时解。默认合并进预测那次派发（r.CSCloth.FuseAnchors），结果与单独派发相同。
	const bool bSolveAnchors = bAnchors && !bFollow && Params.bAnchorConstraints;
	const bool bFuseAnchors = bSolveAnchors && CVarCSClothFuseAnchors.GetValueOnRenderThread() != 0;

	// 跑动尾流（UCSClothSimComponent::WakeGain）：每帧几百字节。没有采样时绑 1 个采样大小的占位、NumWakeSamples = 0。
	const uint32 NumWakeSamples = bAnchors ? uint32(FMath::Min(Params.WakeSamples.Num() / 2, CS_CLOTH_MAX_WAKE_SAMPLES)) : 0u;
	FRDGBufferRef WakeSamples = NumWakeSamples > 0
		? CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.WakeSamples"), Params.WakeSamples)
		: CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.WakeSamples"), TArray<FVector4f>{ FVector4f(0.0f), FVector4f(0.0f) });

	// 晚到的块（UCSClothSimComponent::ReturnLateFraction）：几百字节的时间表。没有时绑 1 个元素的占位、NumReturnTimeline = 0。
	const uint32 NumReturnTimeline = bAnchors ? uint32(Params.ReturnTimeline.Num()) : 0u;
	FRDGBufferRef ReturnTimeline = NumReturnTimeline > 0
		? CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.ReturnTimeline"), Params.ReturnTimeline)
		: CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.ReturnTimeline"), TArray<FVector4f>{ FVector4f(0.0f) });
	const auto SetReturnTimeline = [&](auto* P)
	{
		P->ReturnTimeline = Views.SRV(ReturnTimeline);
		P->NumReturnTimeline = NumReturnTimeline;
		P->ReturnLateStep = Params.ReturnLateStep;
		P->ReturnLateThreshold = Params.ReturnLateThreshold;
		P->ReturnLateInvRange = Params.ReturnLateInvRange;
		P->ReturnLateMaxDelay = Params.ReturnLateMaxDelay;
		P->ReturnLateShape = Params.ReturnLateShape;
	};

	// GPU 流体（UCSClothSimComponent::bFluidField）：锚点这一帧已经更新，每层走一步；之后每个 substep 的 Predict 采样它的速度。
	// 还没开始的层不绑（LayerMask 的位为 0，绑 1 个元素的占位）。
	FRDGBufferRef FluidVelocity[2] = { nullptr, nullptr };
	uint32 FluidLayerMask = 0;
	const bool bFluidField = bAnchors && Params.bFluidField;
	if (bAnchors && Params.bFluid && Params.FluidDims.X > 0 && Params.FluidDims.Y > 0 && Params.FluidDims.Z > 0)
	{
		Batcher.Flush();
		CSCloth_RecordFluid(GraphBuilder, State, Params, B, PinTransforms, Views, FluidVelocity, FluidLayerMask, NumDispatches);
	}
	FRDGBufferRef FluidPlaceholder = (bFluidField && (!FluidVelocity[0] || !FluidVelocity[1]))
		? CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.FluidPlaceholder"), TArray<FVector4f>{ FVector4f(0.0f) }) : nullptr;

	// 下面四条都是「结果不变、少做事」，各有一个 CVar（0 = 原来的做法，对照用；测试 ClothSplit.FrameSavingsMatch 两边逐帧比）。
	// r.CSCloth.ABTestPeriod > 0 时四个一起按帧号交替（与游戏线程上的 SkipHidden 同一个帧号，见 CSClothRender::SavingsOn）。
	// 有效原长每帧一次：开着胀缩、又不记圈开口的拉长时（记的是 substep 中途的边长，搬不到帧首）。胀缩关着时 CSCloth_RestScale 第一行就返回 1，没什么可省。
	const bool bPreparedRest = bClothRestScale && !(RingOpenStretchKeep > 0.0f) && State.NumConstraints > 0
		&& CSClothRender::SavingsOn(CVarCSClothPrepareRest.GetValueOnRenderThread());
	// λ 只在同一个 substep 的后几次迭代里读回来：只迭代一次时写了没人读。
	const bool bWriteLambdas = Iterations > 1 || !CSClothRender::SavingsOn(CVarCSClothSkipDeadLambdas.GetValueOnRenderThread());
	// 胶全部断开以后：每条胶的断开时刻都不晚于 max(GlueBreakMax, GlueRingOpenTime)，再派发胶的颜色也只是挨个早退。
	const bool bGlueBroken = State.GlueColorEnd > State.GlueColorBegin && bAnchors && !bFollow
		&& Params.TimeSinceRelease >= FMath::Max(Params.GlueBreakMax, Params.GlueRingOpenTime) + CSCloth_GlueBreakMargin
		&& CSClothRender::SavingsOn(CVarCSClothSkipBrokenGlue.GetValueOnRenderThread());
	// 放开前的全局跟随：自由粒子硬跟锚点、钉住的跟钉组，约束与碰撞都不解，第 s 步的结果只取决于 Alpha —— 整帧收拢成一次
	// Predict，直接写出第 S 步末（Alpha = 1）与第 S−1 步末（上一步位置）的位置，与逐步派发同一条 lerp、同一个 Alpha。
	// 有不挂锚点的自由粒子（要积分重力）时不收拢。
	const bool bCollapseFollow = bFollow && State.bAllFreeAnchored && Substeps > 1
		&& CSClothRender::SavingsOn(CVarCSClothCollapseFollow.GetValueOnRenderThread());
	const int32 PredictSteps = bCollapseFollow ? 1 : Substeps;

	if (bPreparedRest)
	{
		FCSClothPrepareRestCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothPrepareRestCS::FParameters>();
		P->Constraints = Views.SRV(B.Constraints);
		P->RW_PreparedRest = Views.UAV(B.PreparedRest);
		P->RW_RestCapture = Views.UAV(B.RestCapture);
		P->AnchorParams = Views.SRV(B.AnchorParams);
		P->FieldDirs = Views.SRV(B.FieldDirs);
		P->NumConstraints = State.NumConstraints;
		// 与下面求解 pass 同一份取值（bClothRestScale 此时为真、RingOpenStretchKeep 为 0）。
		P->bClothRestScale = 1u;
		P->ClothRestScaleMin = Params.ClothRestScaleMin;
		P->ClothRestScaleMax = Params.ClothRestScaleMax;
		P->ClothRestScaleBlend = Params.ClothRestScaleBlend;
		P->AnchorReelIn = Params.AnchorReelIn;
		P->AnchorReturn = Params.AnchorReturn;
		P->AnchorReturnSpeedSpread = Params.AnchorReturnSpeedSpread;
		P->AnchorReturnEase = Params.AnchorReturnEase;
		P->ReturnTowDelay = Params.ReturnTowDelay;
		P->ReturnTowEnd = Params.ReturnTowEnd;
		P->RingOpenStretchKeep = RingOpenStretchKeep;
		TShaderMapRef<FCSClothPrepareRestCS> Shader(ShaderMap);
		Batcher.Add(RDG_EVENT_NAME("CSCloth.PrepareRest"), Shader, P, CSCloth_Groups(State.NumConstraints));
		++NumDispatches;
	}

	// 剥落的布碰全局距离场：这个场景上一帧渲染时缓存的那份（CSClothGDF）。没在剥、没缓存到、平台不支持时不碰。
	const FCSClothGDFSnapshot* GDF = (bAnchors && Params.GDFScene && Params.PeelElapsed >= 0.0f && DoesPlatformSupportDistanceFields(GMaxRHIShaderPlatform))
		? CSClothGDF::Find_RenderThread(Params.GDFScene) : nullptr;
	FGlobalDistanceFieldParameters2 GDFParameters;
	FVector3f GDFTranslatedOffset = FVector3f::ZeroVector;
	if (GDF)
	{
		GDFParameters = CSClothGDF::MakeShaderParameters(*GDF);
		GDFTranslatedOffset = FVector3f(FVector(Params.SimOrigin) + GDF->PreViewTranslation);
		static bool bLoggedGDF = false;
		if (!bLoggedGDF)
		{
			bLoggedGDF = true;
			UE_LOG(LogCSCloth, Log, TEXT("[CSCloth] peeled cloth collides with the global distance field: %d clipmaps, resolution %.0f, clipmap 0 extent %.0f cm."),
				GDF->Data.NumGlobalSDFClipmaps, GDF->Data.GlobalDFResolution, GDF->Data.TranslatedCenterAndExtent[0].W);
		}
	}
	else if (bAnchors && Params.GDFScene && Params.PeelElapsed >= 0.0f)
	{
		// 开始剥的头一帧总是这样（FX 系统从有人要的那一帧起才缓存）；一直这样才是距离场没开。
		static bool bLoggedNoGDF = false;
		if (!bLoggedNoGDF)
		{
			bLoggedNoGDF = true;
			UE_LOG(LogCSCloth, Log, TEXT("[CSCloth] peeled cloth wants the global distance field but none is cached for its scene yet (first peel frame, or distance fields off)."));
		}
	}

	for (int32 Substep = 0; Substep < PredictSteps; ++Substep)
	{
		// 收拢时这一次就是最后一步（Alpha = S/S = 1，与逐步派发时最后一步的值相同）。
		const float Alpha = bCollapseFollow ? 1.0f : float(Substep + 1) / float(Substeps);
		{
			FCSClothPredictCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothPredictCS::FParameters>();
			P->RW_Positions = Views.UAV(B.Positions);
			P->RW_PrevPositions = Views.UAV(B.PrevPositions);
			P->RestPositions = Views.SRV(B.RestPositions);
			P->PinGroups = Views.SRV(B.PinGroups);
			P->ParticleNormals = Views.SRV(B.ParticleNormals);
			P->RestNormals = Views.SRV(B.RestNormals);
			P->PinTransforms = Views.SRV(PinTransforms);
			P->AnchorParams = Views.SRV(B.AnchorParams);
			P->FieldDirs = Views.SRV(B.FieldDirs);
			P->AnchorTargets = Views.SRV(B.AnchorTargets);
			P->PrevAnchorTargets = Views.SRV(B.PrevAnchorTargets);
			P->bAnchors = bAnchors ? 1u : 0u;
			P->bExternalAnchors = Params.bExternalAnchors ? 1u : 0u;
			// 放开的那一下只给这一帧的第一个 substep，其余 substep 已经是放开之后了。
			P->ReleaseState = uint32((Substep > 0 && Params.ReleaseState == CS_CLOTH_RELEASE_KICK) ? CS_CLOTH_RELEASE_FREE : Params.ReleaseState);
			P->ReleaseKick = Params.ReleaseKick;
			P->FieldSwirlSpeed = Params.FieldSwirlSpeed;
			P->FieldOutwardSpeed = Params.FieldOutwardSpeed;
			P->FieldBlend = Params.FieldBlend;
			P->AnchorReturn = Params.AnchorReturn;
			P->AnchorReturnSpeedSpread = Params.AnchorReturnSpeedSpread;
			P->AnchorReturnEase = Params.AnchorReturnEase;
			P->ReturnTowDelay = Params.ReturnTowDelay;
			P->ReturnTowEnd = Params.ReturnTowEnd;
			P->VortexCenter = Params.VortexCenter;
			P->VortexSense = Params.VortexSense;
			P->ReturnVortexSpeed = Params.ReturnVortexSpeed;
			P->ReturnVortexLift = Params.ReturnVortexLift;
			P->ReturnVortexWeight = Params.ReturnVortexWeight;
			P->SinkSpeed = Params.SinkSpeed;
			P->AnchorLengthMin = Params.AnchorLengthMin;
			P->AnchorLengthMax = Params.AnchorLengthMax;
			P->AnchorReelIn = Params.AnchorReelIn;
			P->AnchorNearLength = Params.AnchorNearLength;
			P->AnchorNearCeiling = Params.AnchorNearCeiling;
			P->NearSwirlSpeed = Params.NearSwirlSpeed;
			P->AnchorNearFraction = Params.AnchorNearFraction;
			P->ReleaseThreshold = Params.ReleaseThreshold;
			P->WakeSamples = Views.SRV(WakeSamples);
			P->NumWakeSamples = NumWakeSamples;
			P->InvWakeRadiusSq = 1.0f / FMath::Square(FMath::Max(Params.WakeRadius, 1.0f));
			P->WakeDecay = FMath::Max(Params.WakeDecay, 0.0f);
			P->WakeGain = Params.WakeGain;
			P->ReturnCarryVelocity = bAnchors ? Params.ReturnCarryVelocity : FVector3f::ZeroVector;
			P->FieldTurbulence = bAnchors ? FMath::Max(Params.FieldTurbulence, 0.0f) : 0.0f;
			P->FieldNoiseFrequency = Params.FieldNoiseFrequency;
			P->FieldNoiseOffset = Params.FieldNoiseOffset;
			P->ReturnReelRate = Params.ReturnReelRate;
			P->ReturnReelSpeed = Params.ReturnReelSpeed;
			P->NumParticles = State.NumParticles;
			P->SubstepDt = Dt;
			P->InvPrevSubstepDt = 1.0f / (Substep == 0 ? PrevDt : Dt);
			P->SubstepAlpha = Alpha;
			// 第 S−1 步末的 Alpha，与逐步派发时那一步的算式相同：float((S − 2) + 1) / float(S)。
			P->FollowPrevAlpha = bCollapseFollow ? float(Substeps - 1) / float(Substeps) : -1.0f;
			P->DampingFactor = Params.DampingFactor;
			P->Gravity = Params.Gravity;
			P->MaxSpeed = Params.MaxSpeed;
			P->WindVelocity = Params.WindVelocity;
			P->WindTurbulence = Params.WindTurbulence;
			P->WindNoiseOffset = Params.WindNoiseOffset;
			P->WindNoiseFrequency = Params.WindNoiseFrequency;
			P->WindNormalDrag = Params.WindNormalDrag;
			P->WindTangentialDrag = Params.WindTangentialDrag;
			P->bWind = Params.bWind ? 1u : 0u;
			// 瞬移只在一帧的第一个 substep 做一次：之后的 substep 已经在新位置上了。
			P->bTeleport = (Params.bTeleport && Substep == 0) ? 1u : 0u;
			P->TeleportRow0 = Params.TeleportRows[0];
			P->TeleportRow1 = Params.TeleportRows[1];
			P->TeleportRow2 = Params.TeleportRows[2];
			P->bFuseAnchors = bFuseAnchors ? 1u : 0u;
			P->InvSubstepDtSq = 1.0f / (Dt * Dt);
			P->MaxCorrection = Params.MaxCorrection;
			P->AnchorStiffness = Params.AnchorStiffness;
			P->AnchorReturnStiffness = Params.AnchorReturnStiffness;
			P->AnchorStrengthSpread = Params.AnchorStrengthSpread;
			P->AnchorNearPush = Params.AnchorNearPush;
			P->bAnchorNearExact = Params.bAnchorNearExact ? 1u : 0u;
			SetReturnTimeline(P);
			P->bStillWorldAir = (bAnchors && Params.bStillWorldAir) ? 1u : 0u;
			P->HostVelocity = Params.HostVelocity;
			P->HostCarryInner = Params.HostCarryInner;
			P->HostCarryOuter = FMath::Max(Params.HostCarryOuter, Params.HostCarryInner + 1.0f);
			P->HostCarryFloor = FMath::Clamp(Params.HostCarryFloor, 0.0f, 1.0f);
			P->LeashStart = Params.LeashStart;
			P->LeashInvRange = Params.LeashInvRange;
			P->LeashSpeed = bAnchors ? FMath::Max(Params.LeashSpeed, 0.0f) : 0.0f;
			P->LeashJitter = FMath::Max(Params.LeashJitter, 0.0f);
			CSCloth_SetPeel(P->Peel, Views, B, &Params, bAnchors);
			P->AnchorNormals = Views.SRV(B.AnchorNormals);
			P->bAnchorNormals = bAnchorNormals ? 1u : 0u;
			P->PeelPuffDistance = FMath::Max(Params.PeelPuffDistance, 0.0f);
			P->PeelPuffNoiseFrequency = FMath::Max(Params.PeelPuffNoiseFrequency, 0.0f);
			P->ArrivalLatch = Views.SRV(B.ArrivalLatch);
			P->bArrivalLatch = bArrivalLatch ? 1u : 0u;
			if (bFluidField)
			{
				P->FluidVelocity0 = Views.SRV(FluidVelocity[0] ? FluidVelocity[0] : FluidPlaceholder);
				P->FluidVelocity1 = Views.SRV(FluidVelocity[1] ? FluidVelocity[1] : FluidPlaceholder);
				P->FluidLayerMask = FluidLayerMask;
				P->FluidDims = FUintVector3(uint32(FMath::Max(Params.FluidDims.X, 0)), uint32(FMath::Max(Params.FluidDims.Y, 0)), uint32(FMath::Max(Params.FluidDims.Z, 0)));
				P->FluidOrigin = Params.FluidOrigin;
				P->FluidInvVoxel = 1.0f / FMath::Max(Params.FluidVoxel, 1e-3f);
				CSCloth_SetHelix(Params.ParticleCurve, P->bPHelix, P->PHelixBase, P->PHelixScale, P->PHelixComponents,
					P->PHelixMaxRadius, P->PHelixAirResist, P->PHelixShape, P->PHelixCount, P->PHelixRamps, P->PHelixShape2);
			}
			FCSClothPredictCS::FPermutationDomain Permutation;
			Permutation.Set<FCSClothFluidFieldDim>(bFluidField);
			TShaderMapRef<FCSClothPredictCS> Shader(ShaderMap, Permutation);
			Batcher.Add(RDG_EVENT_NAME("CSCloth.Predict"), Shader, P, CSCloth_Groups(State.NumParticles));
			++NumDispatches;
		}

		// 锚点绳：放开之后、刚度 > 0 时。排在布自己的约束**之前**：这么小的粒子质量下绳与拉伸都近乎硬约束，
		// 单次迭代的 Gauss-Seidel 谁最后解谁说了算 —— 绳排最后时每个 substep 都把粒子硬拽到绳长的球壳上，
		// 条带被拉碎成锯齿（2026-10-28 实测）。这里让布最后解，
		// 绳就像一股把整条带往外拽的力，条带保持连续。
		if (bSolveAnchors && !bFuseAnchors)
		{
			FCSClothSolveAnchorsCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothSolveAnchorsCS::FParameters>();
			P->RW_Positions = Views.UAV(B.Positions);
			P->RW_PrevPositions = Views.UAV(B.PrevPositions);
			P->RestPositions = Views.SRV(B.RestPositions);
			P->ParticleNormals = Views.SRV(B.ParticleNormals);
			P->PinTransforms = Views.SRV(PinTransforms);
			P->AnchorParams = Views.SRV(B.AnchorParams);
			P->FieldDirs = Views.SRV(B.FieldDirs);
			P->AnchorTargets = Views.SRV(B.AnchorTargets);
			P->PrevAnchorTargets = Views.SRV(B.PrevAnchorTargets);
			P->NumParticles = State.NumParticles;
			P->SubstepAlpha = Alpha;
			P->InvSubstepDtSq = 1.0f / (Dt * Dt);
			P->MaxCorrection = Params.MaxCorrection;
			P->bExternalAnchors = Params.bExternalAnchors ? 1u : 0u;
			P->AnchorStiffness = Params.AnchorStiffness;
			P->AnchorReturnStiffness = Params.AnchorReturnStiffness;
			P->AnchorReturn = Params.AnchorReturn;
			P->AnchorStrengthSpread = Params.AnchorStrengthSpread;
			P->AnchorReturnSpeedSpread = Params.AnchorReturnSpeedSpread;
			P->AnchorReturnEase = Params.AnchorReturnEase;
			P->ReturnTowDelay = Params.ReturnTowDelay;
			P->ReturnTowEnd = Params.ReturnTowEnd;
			P->AnchorLengthMin = Params.AnchorLengthMin;
			P->AnchorLengthMax = Params.AnchorLengthMax;
			P->AnchorReelIn = Params.AnchorReelIn;
			P->AnchorNearLength = Params.AnchorNearLength;
			P->AnchorNearPush = Params.AnchorNearPush;
			P->bAnchorNearExact = Params.bAnchorNearExact ? 1u : 0u;
			P->AnchorNearCeiling = Params.AnchorNearCeiling;
			P->AnchorNearFraction = Params.AnchorNearFraction;
			P->SubstepDt = Dt;
			P->ReturnReelRate = Params.ReturnReelRate;
			P->ReturnReelSpeed = Params.ReturnReelSpeed;
			CSCloth_SetPeel(P->Peel, Views, B, &Params, bAnchors);
			SetReturnTimeline(P);
			TShaderMapRef<FCSClothSolveAnchorsCS> Shader(ShaderMap);
			Batcher.Add(RDG_EVENT_NAME("CSCloth.SolveAnchors"), Shader, P, CSCloth_Groups(State.NumParticles));
			++NumDispatches;
		}

		// 一种颜色一次派发：上色的 Gauss-Seidel 全部颜色都走它，Jacobi 模式下只有胶走它。
		auto AddSolveColorPass = [&](const FIntPoint& Color, int32 Iteration)
		{
			if (Color.Y <= 0) return;
			FCSClothSolveColorCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothSolveColorCS::FParameters>();
			P->RW_Positions = Views.UAV(B.Positions);
			P->Constraints = Views.SRV(B.Constraints);
			P->RW_Lambdas = Views.UAV(B.Lambdas);
			P->RW_RestCapture = Views.UAV(B.RestCapture);
			P->PreparedRest = Views.SRV(B.PreparedRest);
			P->ColorOffset = uint32(Color.X);
			P->ColorCount = uint32(Color.Y);
			P->InvSubstepDtSq = 1.0f / (Dt * Dt);
			P->StretchCompliance = Params.StretchCompliance;
			P->CompressionCompliance = Params.CompressionCompliance;
			P->BendCompliance = Params.BendCompliance;
			P->TetherCompliance = Params.TetherCompliance;
			P->MaxCorrection = Params.MaxCorrection;
			P->bFirstIteration = Iteration == 0 ? 1u : 0u;
			P->bWriteLambdas = bWriteLambdas ? 1u : 0u;
			P->bPreparedRest = bPreparedRest ? 1u : 0u;
			P->AnchorParams = Views.SRV(B.AnchorParams);
			P->FieldDirs = Views.SRV(B.FieldDirs);
			P->bClothRestScale = bClothRestScale ? 1u : 0u;
			P->ClothRestScaleMin = Params.ClothRestScaleMin;
			P->ClothRestScaleMax = Params.ClothRestScaleMax;
			P->ClothRestScaleBlend = Params.ClothRestScaleBlend;
			P->AnchorReelIn = Params.AnchorReelIn;
			P->AnchorReturn = Params.AnchorReturn;
			P->AnchorReturnSpeedSpread = Params.AnchorReturnSpeedSpread;
			P->AnchorReturnEase = Params.AnchorReturnEase;
			P->ReturnTowDelay = Params.ReturnTowDelay;
			P->ReturnTowEnd = Params.ReturnTowEnd;
			P->TimeSinceRelease = Params.TimeSinceRelease;
			P->GlueBreakMin = Params.GlueBreakMin;
			P->GlueBreakMax = Params.GlueBreakMax;
			P->GlueRingOpenTime = Params.GlueRingOpenTime;
			P->RingOpenStretchKeep = RingOpenStretchKeep;
			TShaderMapRef<FCSClothSolveColorCS> Shader(ShaderMap);
			Batcher.Add(RDG_EVENT_NAME("CSCloth.SolveColor"), Shader, P, CSCloth_Groups(uint32(Color.Y)));
			++NumDispatches;
		};
		const auto IsSkippedGlueColor = [&State, bGlueBroken](int32 K)
		{
			return bGlueBroken && K >= State.GlueColorBegin && K < State.GlueColorEnd;
		};

		// 上色的 Gauss-Seidel：颜色之间按顺序依赖（RDG 按同一个 UAV 的写后读排序，并插 UAV 屏障），
		// 颜色之内无冲突。λ 每个 substep 从第一次迭代起算。
		for (int32 Iteration = 0; Iteration < (bFollow ? 0 : Iterations); ++Iteration)
		{
			if (Params.bJacobi && State.NumConstraints > 0)
			{
				// Jacobi：全部约束一次派发（只读派发前的位置）+ 每粒子取平均写回，两次派发，不随颜色数增长。
				{
					FCSClothSolveJacobiCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothSolveJacobiCS::FParameters>();
					if (bMergePasses) P->RW_Positions = Views.UAV(B.Positions);
					else P->Positions = Views.SRV(B.Positions);
					P->Constraints = Views.SRV(B.Constraints);
					P->RW_Lambdas = Views.UAV(B.Lambdas);
					P->RW_RestCapture = Views.UAV(B.RestCapture);
					P->RW_DeltaAccum = Views.UAV(B.DeltaAccum);
					P->PreparedRest = Views.SRV(B.PreparedRest);
					P->NumConstraints = State.NumConstraints;
					P->InvSubstepDtSq = 1.0f / (Dt * Dt);
					P->StretchCompliance = Params.StretchCompliance;
					P->CompressionCompliance = Params.CompressionCompliance;
					P->BendCompliance = Params.BendCompliance;
					P->TetherCompliance = Params.TetherCompliance;
					P->MaxCorrection = Params.MaxCorrection;
					P->bFirstIteration = Iteration == 0 ? 1u : 0u;
					P->bWriteLambdas = bWriteLambdas ? 1u : 0u;
					P->bPreparedRest = bPreparedRest ? 1u : 0u;
					P->AnchorParams = Views.SRV(B.AnchorParams);
					P->FieldDirs = Views.SRV(B.FieldDirs);
					P->bClothRestScale = bClothRestScale ? 1u : 0u;
					P->ClothRestScaleMin = Params.ClothRestScaleMin;
					P->ClothRestScaleMax = Params.ClothRestScaleMax;
					P->ClothRestScaleBlend = Params.ClothRestScaleBlend;
					P->AnchorReelIn = Params.AnchorReelIn;
					P->AnchorReturn = Params.AnchorReturn;
					P->AnchorReturnSpeedSpread = Params.AnchorReturnSpeedSpread;
					P->AnchorReturnEase = Params.AnchorReturnEase;
					P->ReturnTowDelay = Params.ReturnTowDelay;
					P->ReturnTowEnd = Params.ReturnTowEnd;
					P->TimeSinceRelease = Params.TimeSinceRelease;
					P->GlueBreakMin = Params.GlueBreakMin;
					P->GlueBreakMax = Params.GlueBreakMax;
					P->GlueRingOpenTime = Params.GlueRingOpenTime;
					P->RingOpenStretchKeep = RingOpenStretchKeep;
					FCSClothSolveJacobiCS::FPermutationDomain Permutation;
					Permutation.Set<FCSClothPositionsUAVDim>(bMergePasses);
					TShaderMapRef<FCSClothSolveJacobiCS> Shader(ShaderMap, Permutation);
					Batcher.Add(RDG_EVENT_NAME("CSCloth.SolveJacobi"), Shader, P, CSCloth_Groups(State.NumConstraints));
					++NumDispatches;
				}
				{
					FCSClothApplyJacobiCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothApplyJacobiCS::FParameters>();
					P->RW_Positions = Views.UAV(B.Positions);
					P->RW_DeltaAccum = Views.UAV(B.DeltaAccum);
					P->NumParticles = State.NumParticles;
					P->JacobiRelaxation = Params.JacobiRelaxation;
					TShaderMapRef<FCSClothApplyJacobiCS> Shader(ShaderMap);
					Batcher.Add(RDG_EVENT_NAME("CSCloth.ApplyJacobi"), Shader, P, CSCloth_Groups(State.NumParticles));
					++NumDispatches;
				}
				// 胶不进平均（SolveJacobiCS 跳过它）：切口上的粒子还挂着拉伸、弯曲，平均之后胶只剩几分之一的修正，
				// 断开前就裂开几厘米。平均写回之后逐色解一遍胶，把两截按回同一个位置。
				for (int32 K = State.GlueColorBegin; K < State.GlueColorEnd; ++K)
				{
					if (!IsSkippedGlueColor(K)) AddSolveColorPass(State.ColorRanges[K], Iteration);
				}
				continue;
			}
			for (int32 K = 0; K < State.ColorRanges.Num(); ++K)
			{
				if (!IsSkippedGlueColor(K)) AddSolveColorPass(State.ColorRanges[K], Iteration);
			}
		}

		if (NumColliders > 0 && !bFollow)
		{
			FCSClothCollideCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothCollideCS::FParameters>();
			P->RW_Positions = Views.UAV(B.Positions);
			if (bMergePasses) P->RW_PrevPositions = Views.UAV(B.PrevPositions);
			else P->PrevPositions = Views.SRV(B.PrevPositions);
			P->Colliders = Views.SRV(Colliders);
			P->NumParticles = State.NumParticles;
			P->NumColliders = NumColliders;
			P->SubstepAlpha = Alpha;
			P->CollisionThickness = Params.CollisionThickness;
			P->Friction = Params.Friction;
			FCSClothCollideCS::FPermutationDomain Permutation;
			Permutation.Set<FCSClothPositionsUAVDim>(bMergePasses);
			TShaderMapRef<FCSClothCollideCS> Shader(ShaderMap, Permutation);
			Batcher.Add(RDG_EVENT_NAME("CSCloth.Collide"), Shader, P, CSCloth_Groups(State.NumParticles));
			++NumDispatches;
		}

		// 剥落了的粒子碰全局距离场（解析碰撞之后，同一个 substep）：地面、墙、高台这些不动的东西。
		if (GDF && !bFollow)
		{
			Batcher.Flush();
			FCSClothCollideGDFCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothCollideGDFCS::FParameters>();
			P->GlobalDistanceFieldParameters = GDFParameters;
			P->CSClothGDF_PointWrappedSampler = TStaticSamplerState<SF_Point, AM_Wrap, AM_Wrap, AM_Wrap>::GetRHI();
			P->CSClothGDF_PointClampedSampler = TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
			P->CSClothGDF_BilinearWrappedSampler = TStaticSamplerState<SF_Bilinear, AM_Wrap, AM_Wrap, AM_Wrap>::GetRHI();
			P->CSClothGDF_BilinearClampedSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
			P->CSClothGDF_TrilinearWrappedSampler = TStaticSamplerState<SF_Trilinear, AM_Wrap, AM_Wrap, AM_Wrap>::GetRHI();
			P->CSClothGDF_TrilinearClampedSampler = TStaticSamplerState<SF_Trilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
			P->RW_Positions = Views.UAV(B.Positions);
			P->RW_PrevPositions = Views.UAV(B.PrevPositions);
			P->AnchorParams = Views.SRV(B.AnchorParams);
			P->NumParticles = State.NumParticles;
			CSCloth_SetPeel(P->Peel, Views, B, &Params, bAnchors);
			P->GDFThickness = FMath::Max(Params.GDFThickness, 0.0f);
			P->GDFFriction = FMath::Clamp(Params.GDFFriction, 0.0f, 1.0f);
			P->GDFMaxPush = FMath::Max(Params.GDFMaxPush, 0.1f);
			P->GDFTranslatedOffset = GDFTranslatedOffset;
			TShaderMapRef<FCSClothCollideGDFCS> Shader(ShaderMap);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCloth.CollideGlobalDF"), Shader, P, CSCloth_Groups(State.NumParticles));
			++NumDispatches;
		}
	}
	State.LastSubstepDt = Dt;

	// 到位遮罩：这一帧末回到身上的粒子在锚点的参考姿态位置写 1，并标记成钉住（下一帧起不再模拟）。要求清零时先清。
	if (bArrivalPass)
	{
		Batcher.Flush();
		FRDGTextureRef MaskTexture = GraphBuilder.RegisterExternalTexture(CreateRenderTarget(ArrivalMaskRHI, TEXT("CSCloth.ArrivalMask")));
		FRDGTextureUAVRef MaskUAV = GraphBuilder.CreateUAV(MaskTexture);
		if (Params.bClearArrivalMask) AddClearUAVPass(GraphBuilder, MaskUAV, FLinearColor::Transparent);
		if (Params.bWriteArrivalMask)
		{
			FCSClothArrivalMaskCS::FParameters* P = GraphBuilder.AllocParameters<FCSClothArrivalMaskCS::FParameters>();
			P->Positions = Views.SRV(B.Positions);
			P->AnchorParams = Views.SRV(B.AnchorParams);
			P->AnchorTargets = Views.SRV(B.AnchorTargets);
			P->SkinPositions = Views.SRV(GraphBuilder.RegisterExternalBuffer(State.SkinPositions));
			P->AnchorSkinSources = Views.SRV(GraphBuilder.RegisterExternalBuffer(State.AnchorSkinSources));
			P->AnchorSkinWeights = Views.SRV(GraphBuilder.RegisterExternalBuffer(State.AnchorSkinWeights));
			P->RW_ArrivalMask = MaskUAV;
			P->RW_ArrivalLatch = GraphBuilder.CreateUAV(B.ArrivalLatch);
			P->NumParticles = State.NumParticles;
			P->SkinVertices = State.SkinVertices;
			P->ArrivalDistanceSq = Params.ArrivalDistance * Params.ArrivalDistance;
			P->ArrivalMaskOrigin = Params.ArrivalMaskOrigin;
			P->ArrivalMaskInvVoxel = Params.ArrivalMaskInvVoxel;
			P->ArrivalMaskDims = FUintVector3(uint32(Params.ArrivalMaskDims.X), uint32(Params.ArrivalMaskDims.Y), uint32(Params.ArrivalMaskDims.Z));
			P->ArrivalMaskCols = uint32(Params.ArrivalMaskCols);
			TShaderMapRef<FCSClothArrivalMaskCS> Shader(ShaderMap);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCloth.ArrivalMask"), Shader, P, CSCloth_Groups(State.NumParticles));
			++NumDispatches;
		}
	}

	// 法线两次派发跟在子步后面录（与最后一段不冲突时并进同一个 pass），写回之前收尾。到位只按宿主交的锚点数（rest 跟宿主走的
	// 锚点没有「到位」可言）。
	NumDispatches += CSCloth_AddWriteBackPasses(GraphBuilder, Batcher, Views, State, B, Resident, Params.SimOrigin, &Params);
	return NumDispatches;
}

void SimulateFrame_RenderThread(FRHICommandListImmediate& RHICmdList, FCSClothGpuState& State,
	const FCSClothFrameParams& Params, FCSMeshResident& Resident)
{
	check(IsInRenderingThread());
	if (!State.IsInitialized() || State.NumParticles == 0) return;
	SCOPE_CYCLE_COUNTER(STAT_CSCloth_SimulateFrame);
	CSV_SCOPED_TIMING_STAT(CSCloth, SimulateFrame);

	// 上一帧的状态回读落地了就收下（非阻塞：没落地就下一帧再看）。
	CSCloth_PollStatus(State);
	if (Params.PinTransforms.Num() < int32(State.NumPinGroups) * CS_CLOTH_PIN_GROUP_FLOAT4S) return;

	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCloth.Simulate"));
	uint32 NumDispatches = 0;
	{
		CSV_SCOPED_TIMING_STAT(CSCloth, RecordFrame);
		NumDispatches = CSCloth_RecordFrame(GraphBuilder, State, Params, Resident);
	}
	{
		CSV_SCOPED_TIMING_STAT(CSCloth, ExecuteGraph);
		GraphBuilder.Execute();
	}
	State.FramesSimulated.fetch_add(1, std::memory_order_relaxed);
	State.LastFrameDispatches.store(NumDispatches, std::memory_order_relaxed);
	INC_DWORD_STAT_BY(STAT_CSCloth_Dispatches, NumDispatches);
	CSV_CUSTOM_STAT(CSCloth, Dispatches, int32(NumDispatches), ECsvCustomStatOp::Accumulate);
}

void ResetToPositions_RenderThread(FRHICommandListImmediate& RHICmdList, FCSClothGpuState& State,
	const TArray<FVector4f>& Positions, FCSMeshResident& Resident, const FVector3f& SimOrigin)
{
	check(IsInRenderingThread());
	if (!State.IsInitialized() || Positions.Num() != int32(State.NumParticles)) return;

	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCloth.Reset"));
	const FCSClothGraphBuffers B = CSCloth_Register(GraphBuilder, State);
	FRDGBufferRef Upload = CreateStructuredBuffer(GraphBuilder, TEXT("CSCloth.ResetPositions"), Positions);
	AddCopyBufferPass(GraphBuilder, B.Positions, Upload);
	AddCopyBufferPass(GraphBuilder, B.PrevPositions, Upload);
	if (State.bHasAnchors)
	{
		// 锚点也回到 rest，与刚 setup 完一样：重置后第一帧不从上一轮末尾的锚点插值过来。
		AddCopyBufferPass(GraphBuilder, B.AnchorTargets, Upload);
		AddCopyBufferPass(GraphBuilder, B.PrevAnchorTargets, Upload);
	}
	// 圈开口时记下的拉长作废：重置 = 从头再放一次，到时候重新记。
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(B.RestCapture), 0u);
	// 法线、写回与每帧同一条尾巴：网格当场回到 rest 姿态，不必等下一帧模拟（暂停时也一样）。
	{
		FCSClothViewCache Views(GraphBuilder, false);
		FCSClothPassBatcher Batcher(GraphBuilder, false);
		CSCloth_AddWriteBackPasses(GraphBuilder, Batcher, Views, State, B, Resident, SimOrigin);
	}
	GraphBuilder.Execute();

	// 速度从零开始：下一帧第一个 substep 的「上一步步长」取它自己的步长。
	State.LastSubstepDt = 0.0f;
}

bool ReadbackParticlesSync(const FCSClothGpuStateRef& State, TArray<FVector4f>& OutPositions)
{
	return ReadbackParticleBufferSync(State, &FCSClothGpuState::Positions, OutPositions);
}

bool ReadbackAnchorDataSync(const FCSClothGpuStateRef& State, TArray<FVector4f>& OutAnchorParams, TArray<FVector4f>& OutFieldDirs)
{
	OutAnchorParams.Reset();
	OutFieldDirs.Reset();
	if (!State.IsValid() || !State->bHasAnchors) return false;
	return ReadbackParticleBufferSync(State, &FCSClothGpuState::AnchorParams, OutAnchorParams)
		&& ReadbackParticleBufferSync(State, &FCSClothGpuState::FieldDirs, OutFieldDirs);
}

bool ReadbackParticleBufferSync(const FCSClothGpuStateRef& State, TRefCountPtr<FRDGPooledBuffer> FCSClothGpuState::* Buffer,
	TArray<FVector4f>& OutValues)
{
	OutValues.Reset();
	if (!IsInGameThread() || !State.IsValid()) return false;

	const uint32 NumParticles = State->NumParticles;
	if (NumParticles == 0) return false;
	const uint32 Bytes = NumParticles * sizeof(FVector4f);

	FRHIGPUBufferReadback* Readback = new FRHIGPUBufferReadback(TEXT("CSCloth.ParticleReadback"));
	ENQUEUE_RENDER_COMMAND(CSClothEnqueueParticleReadback)(
		[State, Readback, Bytes, Buffer](FRHICommandListImmediate& RHICmdList)
		{
			const TRefCountPtr<FRDGPooledBuffer>& Source = (*State).*Buffer;
			if (!Source.IsValid() || Source->GetSize() < Bytes) return;   // 没有锚点时 AnchorParams / FieldDirs 只是 1 个元素的占位
			FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCloth.ReadbackParticles"));
			AddEnqueueCopyPass(GraphBuilder, Readback, GraphBuilder.RegisterExternalBuffer(Source), Bytes);
			GraphBuilder.Execute();
		});
	UCSMesh::CountedBlockingFlush();

	bool bRead = false;
	ENQUEUE_RENDER_COMMAND(CSClothConsumeParticleReadback)(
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

bool ReadbackFluidSync(const FCSClothGpuStateRef& State, int32 Layer, TArray<FVector4f>& OutCells, FIntVector& OutDims)
{
	OutCells.Reset();
	OutDims = FIntVector::ZeroValue;
	if (!IsInGameThread() || !State.IsValid() || Layer < 0 || Layer > 1) return false;

	// 格数在渲染线程上：录制拷贝时一起带回来。
	FRHIGPUBufferReadback* Readback = new FRHIGPUBufferReadback(TEXT("CSCloth.FluidReadback"));
	FIntVector Dims = FIntVector::ZeroValue;
	ENQUEUE_RENDER_COMMAND(CSClothEnqueueFluidReadback)(
		[State, Layer, Readback, &Dims](FRHICommandListImmediate& RHICmdList)
		{
			const TRefCountPtr<FRDGPooledBuffer>& Source = State->FluidVelocity[Layer][State->FluidCurrent[Layer]];
			if (!State->FluidLayerValid[Layer] || !Source.IsValid()) return;
			const FIntVector LayerDims = State->FluidDims;
			const uint32 Bytes = uint32(LayerDims.X) * uint32(LayerDims.Y) * uint32(LayerDims.Z) * sizeof(FVector4f);
			if (Bytes == 0 || Source->GetSize() < Bytes) return;
			FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCloth.ReadbackFluid"));
			AddEnqueueCopyPass(GraphBuilder, Readback, GraphBuilder.RegisterExternalBuffer(Source), Bytes);
			GraphBuilder.Execute();
			Dims = LayerDims;
		});
	UCSMesh::CountedBlockingFlush();

	bool bRead = false;
	ENQUEUE_RENDER_COMMAND(CSClothConsumeFluidReadback)(
		[Readback, &Dims, &OutCells, &bRead](FRHICommandListImmediate& RHICmdList)
		{
			const int64 NumCells = int64(Dims.X) * int64(Dims.Y) * int64(Dims.Z);
			const uint32 Bytes = uint32(NumCells * int64(sizeof(FVector4f)));
			if (NumCells > 0)
			{
				if (!Readback->IsReady()) RHICmdList.SubmitAndBlockUntilGPUIdle();
				if (Readback->IsReady() && Readback->GetGPUSizeBytes() >= uint64(Bytes))
				{
					if (const FVector4f* Data = static_cast<const FVector4f*>(Readback->Lock(Bytes)))
					{
						OutCells.Append(Data, int32(NumCells));
						Readback->Unlock();
						bRead = true;
					}
				}
			}
			delete Readback;
		});
	UCSMesh::CountedBlockingFlush();
	if (bRead) OutDims = Dims;
	return bRead;
}
}
