#pragma once

#include "CoreMinimal.h"
#include "CSClothSplitActor.h"
#include "Curves/CurveFloat.h"
#include "CSClothRunSplitActor.generated.h"

class UCSClothFlowArrowsComponent;
class UMaterialInstanceDynamic;
class UPointLightComponent;

/**
 * 跑动中的角色碎成碎片、被身后的风卷走、再被拉回身上：Houdini 场景 AnimetionRunSplit 的 UE 移植（Docs/HoudiniRunSplit_Port.md）。
 *
 * 沿用 ACSClothSplitActor 那一套（Body 播动画、切好的布按 primuv 挂在蒙皮三角上、GPU XPBD 布料），只换配置：
 *   - 切法：一批带起伏的斜面把身体切成大块（FCSClothBandSplitSettings::Mode = Shatter），绑定给从头到脚的放开顺序。
 *   - 动画：原地循环跑；锚点（隐藏的 Body）按 RunVelocity 在世界里往前挪，布在世界空间里，放开以后落在身后。
 *     碎开那一下锚点按 RunLift / RunLean 往上跳、往前倾（参考里是起跳前扑，跑步动画里没有这一下），碎片带着这股速度斜着甩出去；
 *     之后按 RunPace 停一会儿（参考拉回的靶子在 1024–1047 帧停着），拉回段再接着跑；拉回段末尾 RunLean 再往前倾成冲刺的姿势。
 *   - 放开：第 35 帧起 1/3 s 里从头扫到脚（布料组件的 ReleaseSweep），还没轮到的贴在身上；放开时带着身体的速度。
 *   - 场：跑动尾流（WakeGain）+ 旋度噪声的扰动（FieldTurbulence）代替 Houdini 里由身体驱动、自带扰动的烟雾；
 *     拉回段绕身体竖轴、往上托的旋涡（ReturnVortexSpeed / ReturnVortexLift）代替螺旋线的曲线力，一直开到最后。
 *   - 外观：GlowRamp 按时间把材质从灰色素模烧成金色、拼回时发白再回到灰色；BodyRevealTime 起换成原身体（RevealBody）。
 *   - 拉回：第 115 帧起，绳按 Houdini 那条先慢后快的 stiffness 通道起作用，块内离身体近的那头、offsetnoise 小的块先拽（ReturnTowDelay
 *     0.5 + 条带坐标），绳只往短里收、每步最多收 5 /s × 差 + 250 cm/s（ReturnReelRate / ReturnReelSpeed，比 Houdini 的每帧 10% + 5 cm 快，
 *     碎片离身体远），六成的块先停在 1.5 m、第 197 帧再收。
 * 帧号都是录像帧（60 fps，Houdini 1001 帧 = 第 0 帧，录像帧 = (F − 1001) × 2.5）；曲线在 CSClothCurveSet.cpp 的 RunSplit 键表。
 */
UCLASS(meta = (PrioritizeCategories = "CS Cloth Split"))
class COMPUTESHADERGENERATOR_API ACSClothRunSplitActor : public ACSClothSplitActor
{
	GENERATED_BODY()

public:
	ACSClothRunSplitActor();

	/**
	 * 往前跑的速度（本 actor 的局部空间，cm/s）：锚点（隐藏的 Body）按它 × 重播以来的时间在世界里平移，动画只是原地跑。
	 * 0 = 原地。Houdini 那边身体约 2.4–5 m/s（渲染相机头一秒跟了 5 m；拉回的靶子是 30 帧前的身体再往前挪 3 m）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Run", meta = (Units = "CentimetersPerSecond"))
	FVector RunVelocity = FVector(400.0, 0.0, 0.0);

	/**
	 * 跑速的倍数，按重播以来的时间（秒）：锚点挪的距离 = RunVelocity × ∫ 倍数 dt。空曲线 = 一直是 1。
	 * Houdini 拉回的靶子 DynaPosRetime 在 1024–1047 帧停在「1017 帧的身体 + 3 m」不动、1047 帧起再跟着跑：碎开以后跑者看不见，
	 * 让锚点在这段停一下，碎片云不被甩在几米外，收回段的旋涡也绕着碎片云附近转（参考 1037–1061 帧带子前端卷成浪）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Run")
	FRuntimeFloatCurve RunPace;

	/**
	 * 起跳：锚点按重播以来的时间（秒）往上抬这么多（cm，本 actor 的上方）。空曲线 = 不抬。
	 * Houdini 那边角色在 1013 帧蹲下、1016 帧起跳前扑、1019 帧整个人在空中拉成一条斜线（参考视频），碎片带着身体的速度往前上方甩出；
	 * 这边的跑步动画只是平跑，于是让锚点自己跳：放开时粒子带着锚点的速度（ReleaseVelocityScale），尾流也跟着往上走。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Run")
	FRuntimeFloatCurve RunLift;

	/**
	 * 起跳时往前倾（度，正 = 头往跑动方向倒）：锚点绕脚底（Body 的原点）、垂直于跑动方向的水平轴转。空曲线 = 不倾。
	 * 参考 1016–1019 帧身体斜成 30–60°，先放开的头部那几块落在前上方，碎片拉成一条从脚往头斜上去的长条。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Run", meta = (Units = "Degrees"))
	FRuntimeFloatCurve RunLean;

	/** 此刻锚点相对 Body 挪了多远（世界空间，cm）：往前跑的 RunVelocity × ∫ RunPace，加上起跳的 RunLift。录像的机位跟着它走。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth Split|Run")
	FVector GetRunOffset() const;

	/**
	 * 碎片照亮地面的那盏灯（GlowLight）的强度（cd）按重播以来的时间走这条曲线；空曲线 = 不亮。
	 * 参考（Mantra 渲染）里发光的碎片把地面照出一片暖光：起跳前后（1013–1028 帧）与拼回时（1076–1091 帧）最亮；
	 * UE 里自发光不照亮别的东西，这里补一盏点光，放在跑者此刻的位置往上 GlowLightHeight。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Run")
	FRuntimeFloatCurve GlowLightRamp;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Run", meta = (Units = "cm"))
	float GlowLightHeight = 80.0f;

	/** 见 GlowLightRamp：颜色、衰减半径、软阴影在组件上改；强度、位置、开关每帧由本 actor 设。 */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "CS Cloth Split|Run")
	TObjectPtr<UPointLightComponent> GlowLight;

	/**
	 * 碎片材质里的标量参数 GlowParameter 按重播以来的时间（秒）走这条曲线：Houdini 渲染里跑着的身体是灰色素模，碎开前烧成金色，
	 * 拼回时一闪白光再变回灰色（CharOrigMaterial / CharSplitMatOfFix 两层溶解的替身：这里只有一层布，整块一起变）。
	 * 空曲线 = 不动材质；Material 要有这个参数（演示的 M_RunSplitFragments：0 = 灰色素模，1 以上 = 金色自发光的倍数）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Run")
	FRuntimeFloatCurve GlowRamp;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Run")
	FName GlowParameter = TEXT("Glow");

	/**
	 * 重播以来这么多秒以后换成原身体（RevealBody：灰色素模，跟着跑者走）、藏起布。Houdini 拼回后原身体按噪声重新显出来
	 * （CharOrigMaterial，1087–1096 帧），碎片那一层同时隐去；这边只有一层布，等碎片收拢、发白结束（GlowRamp 回到 0）时整个换。
	 * < 0 = 不换。重播时换回布。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Run", meta = (Units = "s"))
	float BodyRevealTime = 3.83f;

	/** 拼回后显示的原身体：与 Body 同一个骨骼网格、照抄 Body 的姿势（leader pose），放在跑者此刻的位置，材质用 GlowRamp 驱动的实例。 */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "CS Cloth Split|Run")
	TObjectPtr<USkeletalMeshComponent> RevealBody;

	/**
	 * 场里的空气往哪流：身体周围一格一格的箭头（实例化网格），朝流向、长度跟速度走，取的是 ClothComponent 每帧交给 GPU 的场。
	 * 只是看、不改模拟；只在编辑器视口里画（游戏里隐藏）。网格大小、间距、画哪几项在组件上改，不想看就关掉它的 Visible。
	 */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "CS Cloth Split|Run")
	TObjectPtr<UCSClothFlowArrowsComponent> FlowArrows;

	virtual void Tick(float DeltaSeconds) override;

protected:
	virtual FTransform GetAnchorTransform() const override;

private:
	/** GlowRamp 驱动的 Material 实例，渲染组件画布用它。 */
	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> GlowMaterial;

	/** GetRunOffset 里 ∫ RunPace 每次都从 0 积到此刻，而 GetAnchorTransform 一帧要调好几次：同一时刻只积一次。 */
	mutable double CachedRunPaceTime = -1.0;
	mutable double CachedRunPaceIntegral = 0.0;

	/**
	 * 布料组件开着流体（bFluidField）时，按这一轮要跑过的路（Body 的位置 + RunVelocity × ∫ RunPace，0 → LoopPeriod）设流体的域：
	 * 前后左右各外扩 2.5 m，底面是地面（Body 的高度），往上 4.5 m。actor 挪了、循环长度变了才重算。
	 */
	void UpdateFluidDomain();
	FTransform FluidDomainTransform = FTransform::Identity;
	float FluidDomainLoop = -1.0f;
};
