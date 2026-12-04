#pragma once

#include "CoreMinimal.h"
#include "Curves/CurveFloat.h"
#include "Curves/CurveVector.h"
#include "Engine/DataAsset.h"
#include "CSClothCurveSet.generated.h"

class UCSClothSimComponent;
struct FRichCurve;

/**
 * 带锚点的布（UCSClothSimComponent）放开以后按时间走的那几条曲线，集中放在一个资产里、在编辑器里调（用户 2026-11-18「创建一个
 * data set 文件，其中包含一些曲线用于控制动画，最好使用 vector 曲线，然后让效果引用这个文件，我要在引擎中调整」）。
 *
 * 组件的 CurveSet 引用它时，组件自己的绳长 / 刚度 / 收回 / 近约束下限、三种力的曲线与速度、效果时钟、胶断开与圈开口的时刻都换成
 * 这里的（组件上那几项变灰）；改完下一帧就生效，FallSplit 演示到点重播（LoopPeriod）时从头看。曲线在细节面板里双击放大编辑，
 * 也可以「Create External Curve」另存成 CurveVector 资产。
 *
 * 横轴一律是帧：FrameRate 帧一秒，放开那一帧是 ReleaseFrame —— 默认 60 fps、第 30 帧放开，与录像和 geo/FallSplit*.bgeo.sc 的
 * 帧号一致。新建的资产自带 FallSplit 演示那一套（ResetToFallSplitDefaults）。
 */
UCLASS(BlueprintType)
class COMPUTESHADERGENERATOR_API UCSClothCurveSet : public UDataAsset
{
	GENERATED_BODY()

public:
	UCSClothCurveSet();

	/** 横轴：一秒多少帧。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Time", meta = (ClampMin = "1.0"))
	float FrameRate = 60.0f;

	/** 横轴：放开那一刻是第几帧。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Time")
	float ReleaseFrame = 30.0f;

	/**
	 * 绳长（帧 →）。
	 * X：胀开时绳长占全长（组件的 AnchorRestLengthRange）的比例 0–1 —— 圆罩多大、多快胀开就看它。
	 * Y：收回进度 0–1 —— 每一块再按自己的快慢倍数（AnchorReturnSpeedVariation）与形状（ReturnEase）走；1 = 绳收到近约束下限、
	 *    胀缩缩回、刚度到 AnchorReturnStiffness，条带贴回身上。
	 * Z：近约束下限（m）—— 收回段里绳不短于它，下限起作用时绳是双边的：条带被顶在离身体这么远的一层上，走到 0 时贴回身上。
	 * 某一路没有键时：X 一直是 1，Y 一直是 0（不收），Z 不加下限。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Curves", meta = (XAxisName = "帧", YAxisName = "X 绳长 · Y 收回 · Z 下限 m"))
	FRuntimeVectorCurve Rope;

	/** 绳的刚度占组件 AnchorMaxStiffness 的比例 0–1（帧 →；Houdini 的 1 − stiffnesschange）：放开时绳是松的，之后渐渐绷紧。没有键时一直是 1。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Curves", meta = (XAxisName = "帧", YAxisName = "刚度比例"))
	FRuntimeFloatCurve RopeStiffness;

	/**
	 * 逐粒子放开的阈值 0–1（帧 →）：带锚点的粒子要放开顺序（绑定的 AnchorParams.x）≥ 它才自由，还没轮到的贴在身上（组件的 ReleaseSweep）。
	 * RunSplit 是 Houdini AnimetionRunSplit 里那条 1/3 s 从 6 降到 0 的关键帧通道 ÷ 6：从头扫到脚。没有键时全身同一刻放开（FallSplit）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Curves", meta = (XAxisName = "帧", YAxisName = "放开阈值"))
	FRuntimeFloatCurve ReleaseSweep;

	/**
	 * 三种力的强度 0–1（帧 →），各乘 ForceSpeed 的那一路。
	 * X 旋涡：绕身体竖轴的水平旋转（唯一的旋流），离自己的锚点最后 40 cm 里渐弱，回到身上就不转；同时按它去掉场里背离锚点的那份。
	 * Y 往外：沿 rest 法线把条带往外推，只推到绳当前的长度为止。
	 * Z 下沉：竖直向下。
	 * Y、Z 再乘 (1 − 这个粒子的收回进度)。某一路没有键时：X 每一块按自己的收回进度渐入，Y、Z 一直是 1。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Curves", meta = (XAxisName = "帧", YAxisName = "X 旋涡 · Y 往外 · Z 下沉"))
	FRuntimeVectorCurve Forces;

	/** 三种力强度为 1 时的速度（cm/s）：X 旋涡（切向）、Y 往外、Z 下沉。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Curves")
	FVector ForceSpeed = FVector(500.0, 3000.0, 300.0);

	/** 两截条带之间的胶在这两帧之间断开（每条带在区间里随机挑一帧）。绑定没有胶时不起作用。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Timing")
	FVector2D GlueBreakFrames = FVector2D(148.0, 184.0);

	/** 闭合的圈在这一帧先开一个口（绑定没有先断的胶时不起作用）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Timing")
	float RingOpenFrame = 87.0f;

	/**
	 * 效果时钟的走速（实际的帧 → 倍数，同 Houdini Retime 的 By Speed）。有键时上面的曲线与时刻都按它的积分（「效果帧」）取，往外与下沉
	 * 两种力再乘这一刻的走速 —— 像 Retime 一样整体放慢 / 加快某一段；模拟的步长不变。默认没有键：所有曲线的帧就是录像的帧。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Retime", meta = (XAxisName = "帧", YAxisName = "走速"))
	FRuntimeFloatCurve Pace;

	/** Pace 有键时旋涡（Forces 的 X）仍按实际的帧取、速度不乘走速：放慢的那段里照样转。Pace 没有键时没有区别。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Retime")
	bool bVortexRealTime = true;

	/** 放开后的秒数 → 横轴的帧。 */
	float ToFrame(float SecondsSinceRelease) const { return ReleaseFrame + FMath::Max(FrameRate, 1.0f) * SecondsSinceRelease; }

	/** 横轴的帧 → 放开后的秒数。 */
	float ToSeconds(float Frame) const { return (Frame - ReleaseFrame) / FMath::Max(FrameRate, 1.0f); }

	/** 一路曲线：Curve 为 Rope / Forces（Channel 0–2 = X / Y / Z）或 RopeStiffness / ReleaseSweep / Pace（Channel 0）。找不到时 nullptr。 */
	FRichCurve* FindChannel(FName Curve, int32 Channel);
	const FRichCurve* FindChannel(FName Curve, int32 Channel) const;

	/** 脚本用：把一路曲线换成这些键（帧、值、斜率 / 帧），三次插值、手动切线。找不到那一路时返回 false。 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth|Curves")
	bool SetChannelKeys(FName Curve, int32 Channel, const TArray<FVector>& Keys);

	/** 脚本用：一路曲线的键（帧、值、离开时的斜率 / 帧）。 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth|Curves")
	TArray<FVector> GetChannelKeys(FName Curve, int32 Channel) const;

	/** 换回 FallSplit 演示的那一套（新建的资产就是它）。 */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "CS Cloth|Curves")
	void ResetToFallSplitDefaults();

	/** 换成 RunSplit 演示的那一套（第 35 帧放开、从头扫到脚，第 115 帧起拉回；见 CSClothRunSplitActor.h）。 */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "CS Cloth|Curves")
	void ResetToRunSplitDefaults();
};

/** FallSplit 演示的曲线：新建的 UCSClothCurveSet 与 ACSClothSplitActor 给组件的默认值都从这里来（同一套键，资产按帧、组件按秒）。 */
namespace CSClothFallSplitCurves
{
	/** 写进资产（帧）。 */
	COMPUTESHADERGENERATOR_API void Apply(UCSClothCurveSet& Set);

	/** 写进组件自己的曲线（秒）：绳长、刚度、收回、近约束下限、三种力的曲线与速度、胶与开口的时刻；效果时钟与逐粒子放开清空。 */
	COMPUTESHADERGENERATOR_API void Apply(UCSClothSimComponent& Component);
}

/**
 * RunSplit 演示的曲线（Houdini AnimetionRunSplit，24 fps 1001–1098 帧；录像 60 fps，Houdini 1001 帧 = 第 0 帧，录像帧 = (F − 1001) × 2.5）：
 * 第 35–55 帧从头扫到脚放开，第 115–175 帧绳按那条先慢后快的 stiffness 通道起作用，一部分块停在 1.5 m、第 197 帧再收；
 * 旋涡第 85–130 帧渐入。没有用到的几路（绳长节奏、刚度、往外、下沉、效果时钟）清空。
 */
namespace CSClothRunSplitCurves
{
	/** 写进资产（帧，第 35 帧放开）。 */
	COMPUTESHADERGENERATOR_API void Apply(UCSClothCurveSet& Set);

	/** 写进组件自己的曲线（放开后的秒数）。 */
	COMPUTESHADERGENERATOR_API void Apply(UCSClothSimComponent& Component);
}
