#pragma once

#include "CoreMinimal.h"
#include "Curves/CurveFloat.h"
#include "CSClothFluid.generated.h"

/**
 * 螺旋线曲线力：绕一根竖轴的几条螺旋线，离线 MaxRadius 以内的速度往一个目标速度收（风式：每步收 1 − exp(−AirResist·dt)）。
 * 目标速度 = Scale ×（Follow × 沿线方向 + Suction × 指向线的方向 + Orbit × 绕线方向），各乘沿线的渐变。
 *
 * Houdini AnimetionRunSplit：`CurveVel1` 是一条 1.84 m 的竖线经 `KALOU_rotationcurves`（每点把 up 绕线转 24 × t 弧度、
 * 沿它推出 0.903 m）扭成的螺旋，另一条转 182°，放在靶子身体质心的地面投影上。体积里用它的是 pyrosolver5 的 `gascurveforce1`
 * （全局 18.7 m/s、半径 1 m、阻力 1），直接推碎片的是 vellumsolver14 的 `popcurveforce1`（跟随 4.2、吸入 3.6、绕转 2.4 m/s，
 * 半径 0.811 m、阻力 1.9）。见 Docs/HoudiniRunSplit_Port.md「速度场」。
 */
USTRUCT(BlueprintType)
struct COMPUTESHADERGENERATOR_API FCSClothHelixForce
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	bool bEnabled = false;

	/** 目标速度的总尺度（cm/s）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (Units = "CentimetersPerSecond"))
	float Scale = 100.0f;

	/** 沿螺旋线切向（从底往顶）的分量倍数。Houdini 的 gascurveforce / popcurveforce 都沿 −N 推（N = 往顶的切向），照搬时取负。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	float Follow = 1.0f;

	/** 往螺旋线吸的分量倍数。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	float Suction = 1.0f;

	/** 绕螺旋线转的分量倍数，方向 = cross(沿线方向, 指向线的方向)（叉乘按数值算；UE 是左手系，照搬 Houdini 右手系里的叉乘要取负）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	float Orbit = 1.0f;

	/** 离螺旋线多远以内起作用（cm）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "1.0", Units = "cm"))
	float MaxRadius = 100.0f;

	/** 往目标速度收的快慢（1/s）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.0"))
	float AirResist = 1.0f;

	/** 螺旋的半径（cm）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.0", Units = "cm"))
	float HelixRadius = 90.3f;

	/** 螺旋从地面往上多高（cm）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "1.0", Units = "cm"))
	float HelixHeight = 184.0f;

	/** 从底到顶绕竖轴转的总角度（弧度）。正 = 从 +X 往 +Y 转，UE 左手系里从上往下看是顺时针；Houdini 里正角度（从上往下看逆时针）照搬时取负。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	float HelixTwist = 24.0f;

	/** 几条螺旋线（1–4），相邻两条差 HelixPhaseStep 度。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "1", ClampMax = "4"))
	int32 HelixCount = 2;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	float HelixPhaseStep = 182.0f;

	/**
	 * 跟随分量按离线距离 ÷ 影响半径的渐变（Houdini Follow Force Falloff From Curve）：线上是它，到 FollowRampEnd 升到 1，再线性落到
	 * 影响半径处的 0。默认（1、0）= 从线上的 1 线性落到 0。吸入分量的渐变固定是 0 → 1（线上 0、影响半径处 1）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float FollowRampStart = 1.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float FollowRampEnd = 0.0f;

	/** 绕转分量按离线距离 ÷ 影响半径的渐变：从线上的 0 升到这里的 1，再线性落到影响半径处的 0；0 = 从线上的 1 线性落到 0。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float OrbitRampEnd = 0.0f;

	/** 沿线过了这个位置以后整份力渐弱，到顶端为 0；1 = 不渐弱。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float LengthFadeStart = 1.0f;

	/** 螺旋线沿线过了这个位置以后半径收回竖轴（smoothstep，顶端半径 0）；1 = 不收口。Houdini AnimetionRunSplit：posoffset 渐变 0.818 以上落到 0。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float HelixCloseStart = 1.0f;

	/** 影响半径在底端是 MaxRadius 的几倍，沿线线性长到顶端的 1（Houdini Scale Radius Along Length）；1 = 处处一样粗。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float ReachAtBase = 1.0f;
};

/**
 * 一层 GPU 流体（只算速度的烟，Houdini Pyro 的那份 vel）：身体（布的锚点）的速度每秒按 SourceRate 次叠进场，加扰动、湍流、
 * 螺旋线曲线力，自平流，压力投影（四周开放、底面封闭）。几层的速度相加交给布（UCSClothSimComponent::bFluidField）。
 */
USTRUCT(BlueprintType)
struct COMPUTESHADERGENERATOR_API FCSClothFluidLayer
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	bool bEnabled = true;

	/** 重播以后多少秒开始算（之前这一层速度为 0）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.0", Units = "s"))
	float StartTime = 0.0f;

	/** 开始那一刻拿上一层此刻的速度当初值（Houdini pyrosolver5 起始帧把 PyroVel1 喂进去，switch5）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	bool bInitFromPreviousLayer = false;

	/** 身体速度源的强度，横轴是重播以来的秒数；没有键时一直是 1。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	FRuntimeFloatCurve SourceScale;

	/** 每秒把身体速度叠进场多少份。Houdini 的体积源是 add、按时间步归一化：每帧（24 fps）叠一份身体速度 → 24。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.0"))
	float SourceRate = 24.0f;

	/** 扰动（Gas Disturb）：每块一个随机方向的加速度（cm/s²），块大小（cm），方向每隔 DisturbancePulse 秒换一次（中间平滑过渡）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.0"))
	float Disturbance = 0.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "1.0", Units = "cm"))
	float DisturbanceBlockSize = 50.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.01", Units = "s"))
	float DisturbancePulse = 0.2f;

	/** 扰动只加在有「烟」（身体扫过、跟着流走的密度）的地方（Houdini 默认的控制场 density）；false = 处处都加。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	bool bDisturbanceUsesDensity = false;

	/** 湍流（Gas Turbulence）：旋度噪声的加速度（cm/s²）、旋涡大小（cm）、随时间变化的快慢（秒一个周期）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.0"))
	float Turbulence = 0.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "1.0", Units = "cm"))
	float TurbulenceSwirlSize = 100.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.01", Units = "s"))
	float TurbulencePulse = 0.5f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	bool bTurbulenceUsesDensity = false;

	/** 速度每秒衰减的比例（1/s），0 = 不耗散（Houdini 两次烟雾都关了耗散）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.0"))
	float Dissipation = 0.0f;

	/** 体积里的螺旋线曲线力（Houdini pyrosolver5 的 gascurveforce1）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	FCSClothHelixForce CurveForce;
};
