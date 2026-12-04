#pragma once

#include "CoreMinimal.h"
#include "Curves/CurveFloat.h"
#include "Engine/DataAsset.h"
#include "CSClothForceCurves.generated.h"

/**
 * 每一种力、每一种拉力随时间怎么变，一种一条浮点曲线，放在一个资产里在编辑器里调（用户 2026-11-28「创建 dataset 文件将力的变化作为
 * 曲线，每一种力或者拉力一个浮点曲线」；同日「所有的曲线优化锚点，使用最少的锚点表达曲线，只留下 svg 中展示的曲线即可」—— 只留
 * Saved/RunSplitLoop 那张力的时间线 SVG 上画的那几道：放开、尾流烟的源、绕身体的螺旋烟、螺旋线直接推碎片、噪声风、收回进度、停层、
 * 布料自己的约束）。布料组件的 ForceCurves 引用它时，每帧按「重播以来第几帧」取各条曲线的值：
 *
 * - 倍数（尾流以外的流体、粒子曲线力、风、布）：乘到组件上那个力的基础值上，1 = 不变、0 = 关掉；曲线没有键时当 1。
 * - 绝对值（Release、RopeReturn、RopeHold）：有键时代替曲线资产（CurveSet）或组件自己的那条；没有键时照旧用那边的。
 * - 代替（WakeSource）：有键时代替尾流层自己的 SourceScale。
 *
 * 横轴是帧（FrameRate 帧一秒），0 = 布料重建（actor 重播）那一刻。RunSplit 演示：60 fps，第 k 帧 = Houdini 1001 + k / 2.5 帧，
 * 第 35 帧放开、第 115 帧拉回段开始、第 197.5 帧 return —— 与对照视频底下标的「UE 第 k 帧」是同一个数。
 * 键都是最少的：平的倍数一个键；其余三次插值、手动切线（曲线编辑器里拖切线手柄就是改快慢）。
 */
UCLASS(BlueprintType)
class COMPUTESHADERGENERATOR_API UCSClothForceCurves : public UDataAsset
{
	GENERATED_BODY()

public:
	UCSClothForceCurves();

	/** 横轴的帧率（帧 / 秒）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Timeline", meta = (ClampMin = "1.0"))
	float FrameRate = 60.0f;

	/** 放开（绝对值）：阈值从 1 扫到 0，放开顺序 ≥ 阈值的粒子离开身体（从头扫到脚；Houdini 1015–1023 帧阈值 6 → 0）。
	 *  有键时代替曲线资产 / 组件的 ReleaseSweep。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Release")
	FRuntimeFloatCurve Release;

	/** 尾流烟的源（流体第 0 层，Houdini pyrosolver4）：跑动的身体往烟里叠的速度，倍数 × 这一层的 SourceRate。有键时代替这一层的
	 *  SourceScale（Houdini 1023 → 1028 帧 = 第 55 → 67.5 帧从 1 退到 0）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air")
	FRuntimeFloatCurve WakeSource;

	/** 绕身体的螺旋烟（流体第 1 层，Houdini pyrosolver5，第 85 帧起）：倍数 × 这一层的源与沿两条螺旋线的曲线力（gascurveforce1）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air")
	FRuntimeFloatCurve Swirl;

	/** 螺旋线直接推碎片（popcurveforce1，跟随 4.2 / 吸入 3.6 / 绕转 2.4 m/s）：倍数 × ParticleCurveForce.Scale。Houdini 里它只在拉回段的
	 *  解算器里接着（1047 帧 = 第 115 帧起），碎开段那个没接上。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air")
	FRuntimeFloatCurve ParticleCurveForce;

	/** 噪声风（popwind，0.37 m/s）：倍数 × WindTurbulence 与 WindVelocity。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air")
	FRuntimeFloatCurve Wind;

	/** 收回进度（绝对值 0–1，Houdini stiffness 通道 ÷ 2）：每根绳的进度 = saturate((它 − 0.5·条带坐标) / 0.5)，进度决定绳长往目标收、
	 *  刚度往 AnchorReturnStiffness 走。有键时代替曲线资产 Rope 的 Y 那一路 / 组件的 AnchorReturn。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rope")
	FRuntimeFloatCurve RopeReturn;

	/** 停层距离（绝对值，cm）：一部分块（AnchorNearFraction）的绳先停在离身体这么远（双边，短绳也推出来），曲线走到 0 时才收回身上
	 *  （Houdini offsetnoise < 0.5 的块 1.5 m，return 后每帧收 10% + 5 cm）。有键时代替曲线资产 Rope 的 Z / 组件的 AnchorNearLength。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rope")
	FRuntimeFloatCurve RopeHold;

	/** 布料自己的约束：拉伸与弯曲刚度一起的倍数（StretchCompliance、BendCompliance ÷ 它）。大于 1 更不容易被扯长。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Cloth")
	FRuntimeFloatCurve Cloth;

	/** 重写成 RunSplit 演示的那一套（键数最少）：放开第 35 → 55 帧 1 → 0（两个键，两头快中间慢），尾流源第 55 → 67.5 帧退到 0，
	 *  粒子曲线力第 115 帧起，收回进度、停层距离各五个键照 Houdini，其余倍数一个键的 1（见 Docs/HoudiniRunSplit_Port.md）。 */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "Timeline")
	void ResetToRunSplitDefaults();

	/** 曲线有没有键。 */
	static bool HasKeys(const FRuntimeFloatCurve& Curve);

	/** 第 Frame 帧的值；没有键时返回 Default。 */
	static float Eval(const FRuntimeFloatCurve& Curve, float Frame, float Default);

	/** 秒 → 曲线横轴的帧。 */
	float ToFrame(double Seconds) const { return float(Seconds * double(FMath::Max(FrameRate, 1.0f))); }
};
