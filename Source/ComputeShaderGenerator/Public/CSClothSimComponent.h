#pragma once

#include "CoreMinimal.h"
#include "CSClothSim.h"
#include "CSClothFluid.h"
#include "Components/ActorComponent.h"
#include "Curves/CurveFloat.h"
#include "CSClothSimComponent.generated.h"

class UCSClothCurveSet;
class UCSClothForceCurves;
class UCSMesh;
class UTextureRenderTarget2D;
struct FCSClothFrameParams;
struct FCSClothGpuState;

/**
 * GPU 布料的宿主（计划 D2）：一个固定拓扑的逐帧形变器，不是通用物理引擎。
 *
 * 绑一个 UCSMesh（SetTargetMesh），SetupFromMeshSync 一次性回读 → 焊接 → 建约束 → 上传；之后每帧
 * 游戏线程收集 dt / 钉组变换 / 碰撞体 / 风 → 一条渲染命令 → 渲染线程自建一张图跑完全部 substep →
 * 图尾借 FCSMeshRenderThreadEdit 把位置与切线基写回网格的常驻流。运行循环零回读、零阻塞。
 *
 * 画面由绑同一个 UCSMesh 的 UCSMeshRenderComponent 负责：每帧只有 buffer 内容在变、身份不变，
 * 代理零重建；UCSMeshOps::CopyToStaticMesh 读的就是被模拟的流，随时能把当前姿态冻成资产。
 *
 * 失配停摆：网格在 setup 之后被别人编辑过（Generation 动了）或重新分配过（AllocationGeneration 动了），
 * 约束就不再描述这份几何 —— 停摆并写日志，等下一次 SetupFromMeshSync。写回时撞见非有限粒子同样停摆。
 *
 * 用法见 ACSClothActor（CSClothActor.h）：它把源网格 / 程序化网格布、渲染组件和本组件接在一起。
 */
UCLASS(ClassGroup = Physics, meta = (BlueprintSpawnableComponent))
class COMPUTESHADERGENERATOR_API UCSClothSimComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	UCSClothSimComponent();

	// -------------------------------------------------------------------------
	// 运行
	// -------------------------------------------------------------------------

	/** 每帧自动步进。关掉后只有 StepSimulation 会推进。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Solver")
	bool bSimulate = true;

	/** 编辑器视口里（不进 PIE）也跑。视口不是实时模式时编辑器 world 不 tick，布料就停在那一帧。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Solver")
	bool bSimulateInEditor = true;

	/** small-steps XPBD 的 substep 数：比加迭代更划算的收敛手段。8 够 3 cm 以上的格距；格距 1~2 cm 的细布
	 *  要 16~32 才拉得住（2026-10-26 实测 181² 悬挂布：8 / 16 / 32 → 平均边长误差 4.4% / 3.1% / 1.1%）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Solver", meta = (ClampMin = "1", ClampMax = "32", UIMax = "16"))
	int32 Substeps = 8;

	/** 每个 substep 的约束迭代数。>1 时 XPBD 的 λ 跨迭代累积。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Solver", meta = (ClampMin = "1", ClampMax = "8"))
	int32 Iterations = 1;

	/** 约束的解法。改了下一帧生效，不用重新 setup。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Solver")
	ECSClothConstraintSolver Solver = ECSClothConstraintSolver::ColoredGaussSeidel;

	/** Jacobi：每个粒子的平均修正再乘它（SOR 的 ω）。1 = 纯平均，最稳；往 2 走收敛快，太大会抖。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Solver",
		meta = (ClampMin = "0.1", ClampMax = "2.0", EditCondition = "Solver == ECSClothConstraintSolver::Jacobi"))
	float JacobiRelaxation = 1.5f;

	/** 一帧最多模拟多少秒。卡顿帧不会让布料一步跨太远而炸开，代价是卡顿时布料变慢。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Solver", meta = (ClampMin = "0.001", ClampMax = "0.1", Units = "s"))
	float MaxDeltaTime = 1.0f / 30.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Solver", meta = (ClampMin = "0.0", ClampMax = "4.0"))
	float TimeScale = 1.0f;

	/** 单条约束单次修正、每个端点的位移上限（cm）：炸开时的保险丝。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Solver", AdvancedDisplay, meta = (ClampMin = "0.1", ClampMax = "100.0", Units = "cm"))
	float MaxCorrection = 20.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Solver", AdvancedDisplay, meta = (ClampMin = "1.0", Units = "CentimetersPerSecond"))
	float MaxSpeed = 5000.0f;

	/** 钉组（宿主或 AttachActor）一帧移动超过这个距离按瞬移处理：整块布刚体搬过去，不被拽着甩。0 = 从不。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Solver", AdvancedDisplay, meta = (ClampMin = "0.0", Units = "cm"))
	float TeleportDistance = 500.0f;

	// -------------------------------------------------------------------------
	// 材质（柔度 = 1 / 刚度，单位 s²/kg，即 1/(N/m)；0 = 尽可能不可伸长）
	// -------------------------------------------------------------------------

	/** 面密度 kg/m²。改它要重新 setup（质量在 setup 时算好上传）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Material", meta = (ClampMin = "0.001", ClampMax = "10.0"))
	float ArealDensity = 0.2f;

	/** 边被拉长时的柔度。布几乎不可伸长，默认 0。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Material", meta = (ClampMin = "0.0", UIMax = "0.1"))
	float StretchCompliance = 0.0f;

	/** 边被压短时的柔度。比拉伸软得多，布受压起皱而不是像橡皮一样顶回去。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Material", meta = (ClampMin = "0.0", UIMax = "1.0"))
	float CompressionCompliance = 0.01f;

	/** 弯曲（跨边距离约束）的柔度：越大越软、越垂。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Material", meta = (ClampMin = "0.0", UIMax = "20.0"))
	float BendCompliance = 1.0f;

	/** 线性阻尼（1/s）：每秒速度衰减到 exp(-Damping)。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Material", meta = (ClampMin = "0.0", UIMax = "10.0"))
	float Damping = 0.2f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Material", meta = (Units = "CentimetersPerSecondSquared"))
	FVector Gravity = FVector(0.0, 0.0, -980.0);

	/** 长程 tether：每个自由粒子拴到最近钉点，长度上限 = 测地距离 × TetherScale。抗下垂；改它要重新 setup。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Material")
	bool bUseTethers = true;

	/** tether 的松弛量。细网格（格距 ≤ 2 cm）上它几乎就是整块布能被拉长的比例：2026-10-26 实测 181² 的悬挂布，
	 *  1.1 时平均边长误差 4.4%、1.02 时 2.9%；1.0 反而更差（tether 与边长约束顶牛）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Material", meta = (EditCondition = "bUseTethers", ClampMin = "1.0", ClampMax = "2.0"))
	float TetherScale = 1.02f;

	/** 焊接容差（cm）：相距在它以内的渲染顶点并成一个粒子。改它要重新 setup。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Material", AdvancedDisplay, meta = (ClampMin = "0.0001", Units = "cm"))
	float WeldTolerance = 0.01f;

	// -------------------------------------------------------------------------
	// 风（P1）
	// -------------------------------------------------------------------------

	/** 平均风速（世界空间 cm/s）。零风速且零湍流时整套风力不算。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Wind", meta = (Units = "CentimetersPerSecond"))
	FVector WindVelocity = FVector::ZeroVector;

	/** 湍流幅度（cm/s）：Perlin 噪声叠在平均风速上。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Wind", meta = (ClampMin = "0.0", Units = "CentimetersPerSecond"))
	float WindTurbulence = 0.0f;

	/** 湍流的空间尺度（cm）：噪声每这么远变化一个周期。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Wind", meta = (ClampMin = "1.0", Units = "cm"))
	float WindTurbulenceScale = 200.0f;

	/** 湍流随时间变化的快慢（周期 / 秒）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Wind", meta = (ClampMin = "0.0"))
	float WindTurbulenceSpeed = 0.5f;

	/** 相对风速沿布面法线的分量往风速收敛的速率（1/s）：布面兜风的强弱。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Wind", meta = (ClampMin = "0.0"))
	float WindNormalDrag = 2.0f;

	/** 切向分量的收敛速率（1/s）：擦着风的那部分，远小于法向。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Wind", meta = (ClampMin = "0.0"))
	float WindTangentialDrag = 0.1f;

	// -------------------------------------------------------------------------
	// 锚点与放开（只对带锚点绑定的布起作用，见 SetVertexBinding；CSClothBandSplit.h）
	//
	// 移植自 AnimationFallSplit 的 vellum stitch：每个布点与一个跟着动画走的锚点之间一条双边距离约束，
	// 绳长与刚度每帧按两条曲线改写。放开之前粒子硬跟着锚点走（整块布就是动画角色的样子）。
	// -------------------------------------------------------------------------

	/**
	 * 曲线资产（UCSClothCurveSet，横轴是帧）：引用时，放开后按时间走的那几项都从它取 —— 绳长（AnchorLengthRamp）、刚度
	 * （AnchorStiffnessFade）、收回（AnchorReturn）、近约束下限（AnchorNearLength）、旋涡 / 往外 / 下沉的曲线与速度、效果时钟
	 * （EffectSpeed、bReturnVortexRealTime）、胶断开与圈开口的时刻；组件上的这几项变灰、不起作用。改资产下一帧就生效。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors")
	TObjectPtr<UCSClothCurveSet> CurveSet;

	/**
	 * 力的曲线资产（UCSClothForceCurves，横轴是重播以来的帧）：放开、尾流烟的源、绕身体的螺旋烟、粒子的螺旋线曲线力、噪声风、
	 * 拉回进度、停层距离、布的刚度，一种一条浮点曲线（同 Saved/RunSplitLoop 力的时间线 SVG 的那几道）。倍数的没有键时当 1；
	 * 放开、拉回进度、停层距离有键时代替 CurveSet / 组件自己的那条。改资产下一帧就生效。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors")
	TObjectPtr<UCSClothForceCurves> ForceCurves;

	/** setup 之后多少秒放开。< 0 = 不自动放开，等 Release()。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (Units = "s"))
	float ReleaseDelay = 0.5f;

	/** Optional gameplay-clock sweep, 1 (held) to 0 (all pieces free). Negative uses the authored simulation curves. */
	UPROPERTY(Transient, BlueprintReadOnly, Category = "CS Cloth|Anchors")
	float ReleaseThresholdOverride = -1.f;

	/** 放开那一刻：速度 = 锚点速度 × 它 × 条带半段的正负号（Houdini：trail 算的动画速度 × 5，curvev < 0.5 的那一半取反）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors")
	float ReleaseVelocityScale = 5.0f;

	/**
	 * 逐粒子放开：放开后的秒数 → 阈值 [0, 1]。带锚点的粒子要放开顺序（绑定的 AnchorParams.x，起伏斜面切块时给的是从头到脚的顺序）≥ 它
	 * 才自由；还没轮到的照旧硬跟着锚点走，并且是运动学的 —— 布的约束只挪已经放开的那一边，碎片从放开的那头被扯走。刚轮到的那一步
	 * 带着锚点的速度（× ReleaseVelocityScale）离开。Houdini AnimetionRunSplit：high 大于一条 1/3 s 里从 6 降到 0 的关键帧通道的点才放开，
	 * 从头扫到脚。没有键 = 全身同一刻放开（FallSplit）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (EditCondition = "CurveSet == nullptr"))
	FRuntimeFloatCurve ReleaseSweep;

	/**
	 * 绳的最大刚度（N/m）。刚度 = 它 × (1 − AnchorStiffnessFade(t))（Houdini sopsolver：lerp(1000, 0, stiffnesschange)）。
	 * 默认 0.3，不是 Houdini 的 1000：粒子约 1e-5 kg，1000 在两边都是硬约束，一绷上条带就被瞬间拽到 2 m 那层壳上（拉力太猛）；
	 * 0.3 配合 FieldDrag，条带约 0.5 s 才胀到那层壳上（2026-11-10 按 Houdini 渲染对比选定）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (ClampMin = "0.0"))
	float AnchorMaxStiffness = 0.3f;

	/** Houdini 的 stiffnesschange：放开后的秒数 → [0, 1]，1 = 绳完全松（刚度 0）。默认是 AnimationFallSplit19.hip 里绳那个
	 *  wrangle 的通道，由 Houdini 求值后采样（25 fps，以模拟起点 1004 帧为 0 秒）：0.08 s 起慢慢绷紧，到 1.84 s 达到最大刚度。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (EditCondition = "CurveSet == nullptr"))
	FRuntimeFloatCurve AnchorStiffnessFade;

	/** Houdini 的 restlengthchange：放开后的秒数 → [0, 1]，单调。绳长 = 随机长度 × clamp(High + 1 − 它, 0, 1)：0 时全长；
	 *  1 时只有最高处（High = 1）保持全长，越往下越短，脚下收回到 0。布的胀缩（ClothRestScaleRange）也跟着它走。默认同上，0 → 2.08 s。
	 *  这是 wrangle 的字面；hip 里 high 是点属性、按图元跑的 wrangle 读到 0，Houdini 实际是所有绳一起收到 0（见 AnchorNearLength）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors")
	FRuntimeFloatCurve AnchorReelIn;

	/** 每个粒子的绳长在这个区间里按它的随机数取（Houdini restlengthnoise：1.9~2 m）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors")
	FVector2D AnchorRestLengthRange = FVector2D(190.0, 200.0);

	/**
	 * 放开后的秒数 → 绳长的倍数 [0, 1]：圆罩胀开的节奏。布是被绳顶出去的，绳一放开就是全长时，粒子按绳的刚度一路加速冲到
	 * 绳长上、一下停住；给绳长一条先快后慢的曲线，粒子追上它以后跟着它走，到最大值时慢下来（用户 2026-11-12「不要改它的强度，
	 * 而是让它到达最大值的时候变慢」）。不改刚度。没有键 = 一放开就是全长（Houdini 的 restlengthchange 在开头就是这样）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (EditCondition = "CurveSet == nullptr"))
	FRuntimeFloatCurve AnchorLengthRamp;

	/**
	 * 放开后布自己的边长（拉伸与弯曲）也胀缩（Houdini sopsolver1/attribwrangle3，组 clothstretch，同一份 restlengthnoise）：
	 * 倍数 = lerp(1, 这个区间里每条约束的随机数, saturate(High + 1 − AnchorReelIn))。默认 1.9~2：条带一放开就胀到约两倍大，
	 * 收绳时从低处往上缩回原长 —— Houdini 渲染里开局那一下「膨胀」就是它。(1, 1) = 关掉。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors")
	FVector2D ClothRestScaleRange = FVector2D(1.9, 2.0);

	/** 胀大在放开后多少秒内渐入。Houdini 里没有这一项：那边一放开就是两倍，渲染时用顶点位置插值把这一跳遮住了。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (ClampMin = "0.0", Units = "s"))
	float ClothRestScaleRampTime = 0.3f;

	/**
	 * 效果的走速：放开后的实际秒数 → 倍数（同 Houdini Retime SOP 的 By Speed）。放开后按时间走的曲线与时刻（绳长、刚度渐强、
	 * 收回、近约束段、胀缩渐入、胶断开、圈开口、往外的场、旋涡与下沉的坡）都按效果时间取 —— 它对实际时间的积分；场速度（旋流、
	 * 往外、收回旋涡、下沉、近约束旋流）再乘这一刻的倍数，条带跟着慢下来。模拟的步长不变，物理不变速（用户 2026-11-17「按照当前
	 * Houdini retime 的节奏改一版」，此前说过不要变速参与 GPU 模拟）。没有键时效果时间就是实际时间。角色动画不跟它。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (EditCondition = "CurveSet == nullptr"))
	FRuntimeFloatCurve EffectSpeed;

	/** 放开后的效果时间（秒，EffectSpeed 积分出来的；没有键时等于实际时间）。还没放开时为 0。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth")
	float GetEffectTimeSinceRelease() const;

	/**
	 * 收回段：放开后的秒数 → [0, 1]（这边加的，Houdini 的通道里没有）。0 = 不收；1 = 绳长走到近约束段的下限（没有下限时归零）、
	 * 布的胀缩缩回、旋流停下、绳的刚度到 AnchorReturnStiffness —— 条带一起往身上收，越收拉力越大，最后整个人拼回来。
	 * 默认 1.6 → 3.4 s 平滑走完。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (EditCondition = "CurveSet == nullptr"))
	FRuntimeFloatCurve AnchorReturn;

	/**
	 * 收回段走完时绳的刚度（N/m）：刚度从当时的值往它插值。默认 30：条带贴在身上，不被旋流带着滑。多出来的这份刚度只拉、
	 * 修正不变成速度；往外推的始终是胀开时那根绳（基础刚度，按收回进度渐出）与近约束段 —— 推力跟着变硬时，条带在只拉不推
	 * 切换完之前被顶在绳长上，切换完一下子往里掉（2026-11-16）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (ClampMin = "0.0"))
	float AnchorReturnStiffness = 30.0f;

	/** 每一块（一段条带）绳的刚度倍数在 [1, 它] 里随机取：一部分条带被绳拉得更紧，胀得更快、收得更硬。1 = 全都一样。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (ClampMin = "1.0", UIMax = "10.0"))
	float AnchorStrengthVariation = 8.0f;

	/**
	 * 每一块收回的快慢倍数在 [1, 它] 里取，与刚度倍数用同一个随机数（硬的那些也收得快）：倍数 2 的块在 AnchorReturn
	 * 走到一半时就已经贴回身上。1 = 一起收。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (ClampMin = "1.0", UIMax = "4.0"))
	float AnchorReturnSpeedVariation = 3.0f;

	/**
	 * 每一块收回进度的形状（全局进度 × 这一块的快慢倍数之后再过它）。SmoothStep（默认）起步和到家都缓：收得慢的块是圆罩最外那层，
	 * 要到全局进度过半才收得最快，收缩像是开始一阵以后才加速。EaseOut = 1 − (1 − x)³：每一块一开始就收得最快、越近家越慢，
	 * 到家时速度仍为 0（用户 2026-11-16「我希望加速从刚开始收缩的时候就产生」）；这时 AnchorReturn 曲线要自己从 0 斜率起步，
	 * 否则所有块在起点一帧起速。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors")
	ECSClothReturnEase ReturnEase = ECSClothReturnEase::SmoothStep;

	/**
	 * 收回时沿条带从「被拽的那一端」往另一端延后的比例（绑定带条带坐标时才起作用，见 FCSClothVertexBinding::StripCoords）：
	 * 每个粒子的收回进度 = saturate((这一块的进度 − 它 × T) / (1 − 它))，T 是沿条带离被拽那端的位置 [0, 1]。被拽的那端在这一块
	 * 走到 1 − 它时已经收完，另一端等走到它才开始；中间这段先被布拖着走。被拽的那端边收边被收回段的旋涡（ReturnVortexSpeed）
	 * 带着绕身体转，后面的部分顺着它的路跟进来，卷成螺旋（用户 2026-11-10「往回拽的时候只有一边受到牵引，牵引成螺旋形态」，
	 * 当时取 0.6）。0 = 整段一起收 —— 默认值：用户 2026-11-13「先把只有布料一边牵引的修改改回去，保持原来的做法减少干扰」。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (ClampMin = "0.0", ClampMax = "0.95"))
	float ReturnTowDelay = 0.0f;

	/** 收回时先拽条带的哪一端，见 ECSClothReturnTowEnd。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors")
	ECSClothReturnTowEnd ReturnTowEnd = ECSClothReturnTowEnd::SwirlUpstream;

	/**
	 * 收回段里的旋涡：场换成绕身体竖轴（锚点包围盒中心）的水平切向，切向速度处处是它，转向与放开时的旋流一致。
	 * 按这一块的进度在前 1/8 里渐入，离自己的锚点最后 40 cm 里渐弱（回到身上就不转）。粒子边收边转，走的是螺旋。
	 * 绑定给的场是逐粒子固定的方向（rest 时刻的旋流），条带飞出去以后不再绕着身体转，没有它收回时只会径直拖进来。0 = 不加。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (EditCondition = "CurveSet == nullptr", ClampMin = "0.0", Units = "CentimetersPerSecond"))
	float ReturnVortexSpeed = 500.0f;

	/**
	 * 旋涡的竖直分量（向上为正）：与切向一起渐入、离锚点最后 40 cm 里一起渐弱，粒子边绕边往上走。Houdini AnimetionRunSplit 的
	 * CurveVel1 是绕身体竖轴的两条螺旋线，停在 1.5 m 那一层的块被托到层的上半、在头顶堆成罩子。不受曲线集的 ForceSpeed 管。0 = 不加。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (UIMin = "-300.0", UIMax = "300.0", Units = "CentimetersPerSecond"))
	float ReturnVortexLift = 0.0f;

	/**
	 * 放开后的秒数 → 收回段旋涡的强度 [0, 1]，所有布料一起：有键时旋涡按它渐入、对每个粒子都起作用（还没开始收的那段也被带着转），
	 * 场里背离锚点的那一份同样按它去掉（用户 2026-11-12「收缩漩涡场一开始就存在，只是一开始为 0，在 90 帧到 100 帧之间变到 1」）。
	 * 没有键 = 每一块按自己的收回进度在前 1/8 里渐入。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (EditCondition = "CurveSet == nullptr"))
	FRuntimeFloatCurve ReturnVortexRamp;

	/**
	 * 收回段旋涡不跟效果时钟（EffectSpeed）：ReturnVortexRamp 按放开后的实际秒数取，旋涡速度不乘效果时钟的走速 —— 效果放慢的那段里
	 * 旋涡照样转、照样按自己的曲线变强（用户 2026-11-17「旋转场初始就存在，只是比较弱只有 20%，在 60 帧时开始变强 108 帧时最强」，
	 * 帧号是效果放慢后的录像帧）。关着时旋涡和其他曲线一样按效果时钟走。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (EditCondition = "CurveSet == nullptr"))
	bool bReturnVortexRealTime = false;

	/**
	 * 下沉场：场里加一份竖直向下的速度（cm/s），按 SinkRamp 的强度、再乘 (1 − 这个粒子的收回进度)。圆罩被整体往下带，
	 * 下半截落到地面上、沿地面铺开 —— 近似原片第 12 → 21 帧的下沉（用户 2026-11-13「加下沉场」）。Houdini 那边多半是 BackVel
	 * 里条带驱动的烟雾：被胀开的条带推出去、碰到封闭的底面贴地散开；烟雾缓存不在盘上，这边用一份竖直速度近似。0 = 不加。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (EditCondition = "CurveSet == nullptr", ClampMin = "0.0", Units = "CentimetersPerSecond"))
	float SinkSpeed = 0.0f;

	/** 放开后的秒数 → 下沉场的强度 [0, 1]。没有键 = 一直是 1。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (EditCondition = "CurveSet == nullptr"))
	FRuntimeFloatCurve SinkRamp;

	/**
	 * 近约束段：放开后的秒数 → 绳长的下限（cm，不超过这根绳的全长）。收回段里每个粒子的绳长不短于它；下限起作用时绳是双边的
	 * （AnchorNearPush），条带被顶在离身体这么远的一层上，被场推着在层里爬，下限走到 0 时才贴回身上。
	 * Houdini 那边就是这样收的：sopsolver1 读的 high 是点属性，按图元跑的 wrangle 读到 0，所有绳一起按
	 * restlengthnoise × (1 − restlengthchange) 收，原片第 43 帧还剩约 18 cm、刚度约 900（硬），第 68 帧收到 0
	 * （用户 2026-11-15「还原原视频 43 帧左右的身体近处效果」「我记得 Houdini 那边我做了近约束效果」）。没有键 = 不加。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (EditCondition = "CurveSet == nullptr"))
	FRuntimeFloatCurve AnchorNearLength;

	/**
	 * 下限起作用时绳往外推的比例 [0, 1]：1 = 双边（Houdini 的 stitch，按绳的全刚度推），0 = 仍只拉不推。收回段的绳长离下限
	 * 不到下限的 1/4 时渐入，落到下限上时到 1。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float AnchorNearPush = 1.0f;

	/**
	 * 近约束段的绳长上限 = 它 × 下限（AnchorNearLength 有值时；0 = 不限）：收得慢的块（AnchorReturnSpeedVariation）也跟着下限
	 * 一起收进来，不在身体那一层成形时还飘在一两米外 —— Houdini 那边所有绳一起收，原片第 43 帧没有落在外面的条带。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (ClampMin = "0.0"))
	float AnchorNearCeiling = 0.0f;

	/**
	 * 近约束段只对一部分块起作用：块随机数 < 它的块（约这个比例）收到下限那一层就停在那里，其余的直接收回身上。1 = 全部（FallSplit）。
	 * Houdini AnimetionRunSplit：offsetnoise < 0.5 的块先停在离身体 1.5 m，return 打开后才收到 0；这边按块随机数挑，不跟收回的先后挂钩。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float AnchorNearFraction = 1.0f;

	/**
	 * 停层的块正好落在 AnchorNearLength 那一层：绳长比它短的块也往外推到这一层（Houdini AnimetionRunSplit 的 restlengthtar 从每块的
	 * 随机绳长走到 1.5 m）。关着时下限不超过这一块自己的绳长（FallSplit）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors")
	bool bAnchorNearExact = false;

	/**
	 * 收回段收绳的上限：每秒最多收掉「此刻离锚点的距离 − 绳长」的这个比例（1/s），另加 ReturnReelSpeed 的匀速。绳只往短里收，落在几米外的
	 * 布按这个速度被拽回来，不会一开收就被硬绳一下子拽过去。Houdini AnimetionRunSplit 的 stitch 每帧（24 fps）收 10% 的差 + 5 cm，
	 * 即 −ln 0.9 × 24 ≈ 2.53 /s 与 120 cm/s。两项都是 0 = 不限（FallSplit）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (ClampMin = "0.0", UIMax = "10.0"))
	float ReturnReelRate = 0.0f;

	/** 收绳上限另加的匀速部分，见 ReturnReelRate。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (ClampMin = "0.0", Units = "CentimetersPerSecond"))
	float ReturnReelSpeed = 0.0f;

	// -------------------------------------------------------------------------
	// 宿主喊收回、晚到的块（暗影飞跃：落点与滞空时间都不固定，角色落地那一刻才开始收）
	// -------------------------------------------------------------------------

	/**
	 * 收回段等宿主喊开始（TriggerReturn）：力的曲线资产（ForceCurves）里收回段那几条 —— 收回进度 RopeReturn、停层距离 RopeHold、
	 * 粒子的螺旋线曲线力 ParticleCurveForce、绕身体的螺旋烟 Swirl，连同流体各层的起始时刻 —— 改按「收回时钟」取：喊之前它跟着重播以来的
	 * 时间走，走到收回段开始（RopeReturn 的第一个键）前半帧就停住；喊了以后从收回段开始那一帧接着走（喊得早就直接跳过去）。
	 * 放开、尾流烟的源、噪声风、布的刚度照旧按重播以来的时间。关着时收回时钟就是重播以来的时间（原来的做法）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Return")
	bool bHoldReturnUntilTriggered = false;

	/**
	 * 晚到的块：按粒子数这么大比例的布，整段收回（收回进度与停层距离）往后推；推迟 = ReturnLateMaxDelay × r^ReturnLateShape，
	 * r 按块在 (0, 1] 里均匀排开 —— 推得越久的块越少，推迟最多的那一块正好 ReturnLateMaxDelay，其余的块照原来的时间收。
	 * 挑哪些块按块随机数的另一个哈希，与停层挑块（AnchorNearFraction）无关。只对力的曲线资产的 RopeReturn（有键时）起作用；
	 * 布自己的胀缩（ClothRestScaleRange）仍按全局进度。0 = 都不推。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Return", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float ReturnLateFraction = 0.0f;

	/** 晚到的块最多推迟多久，见 ReturnLateFraction。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Return", meta = (ClampMin = "0.0", UIMax = "3.0", Units = "s"))
	float ReturnLateMaxDelay = 1.0f;

	/** 晚到的块推迟量的形状：推迟 ∝ r^它，越大推得久的块越少。1 = 在 (0, 最大推迟] 里均匀。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Return", meta = (ClampMin = "1.0", UIMax = "6.0"))
	float ReturnLateShape = 2.5f;

	/**
	 * 到位的距离：带锚点的布离本帧末的锚点不到它就算回到了身上（GetArrivedFraction）。只在宿主交锚点（SetAnchorBones /
	 * SetAnchorSourcePositions）时数，写回网格时顺带数、几帧后读回来。0 = 不数。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Return", meta = (ClampMin = "0.0", UIMax = "30.0", Units = "cm"))
	float ArrivalDistance = 0.0f;

	/**
	 * 到位遮罩：回到身上（ArrivalDistance 以内）的布在锚点的参考姿态位置（骨骼网格 LOD 0 的 rest 顶点按绑定权重插值）写进一张遮罩 ——
	 * 参考姿态空间的体素（ArrivalMaskVoxelSize），按 Z 切片平铺成一张 2D 渲染目标（GetArrivalMask）。喊收回（TriggerReturn）时清零、
	 * 之后一直累积。宿主的身体材质按 Pre-Skinned Local Position 采它（GetArrivalMaskParameters），身体只在布回到的地方显出来。
	 * 要 GPU 蒙皮锚点（SetAnchorSkinning）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Return")
	bool bWriteArrivalMask = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Return", meta = (ClampMin = "0.5", UIMax = "5.0", Units = "cm"))
	float ArrivalMaskVoxelSize = 2.0f;

	// -------------------------------------------------------------------------
	// 剥落（StartPeel）：收回以后贴在身上的布先整体往外鼓一下，再一块块从一端揭起来，变回普通的布落下来、碎掉（CSClothPeel.ush）

	/**
	 * 开始剥以后先鼓起多久（秒）：这段时间里谁都不松开，贴着的布沿身体的法线往外鼓 PeelPuffDistance（噪声定每处鼓多少，PredictCS）。
	 * 身体的法线要宿主交蒙皮的 rest 法线（SetAnchorSkinning 的 RefNormals），没有时不鼓、照样等这么久。默认 0 = 不鼓、一开始就松开。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0", Units = "s"))
	float PeelPuffTime = 0.0f;

	/** 鼓起最多往外多少（cm）：每处按噪声取 25%–100%，再带 30% 的切向错动。0 = 不鼓。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0", UIMax = "15.0", Units = "cm"))
	float PeelPuffDistance = 0.0f;

	/** 鼓起的噪声频率（1/cm，按 rest 位置取）：0.05 = 一团大约 20 cm。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0", UIMax = "0.2"))
	float PeelPuffNoiseFrequency = 0.05f;

	/** 鼓完以后各块开始松开的时刻在这么长里随机散开（秒）：块与块之间随机间隔着进入模拟、脱落。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0", Units = "s"))
	float PeelDuration = 1.2f;

	/** 一块从开始松开的那端扩到另一端用多久（秒）：没轮到的那头还贴在身上，像撕胶带（setup 时按块的长轴排的先后，FCSClothSetupData::PeelCoords）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0", Units = "s"))
	float PeelSpreadTime = 0.4f;

	/** 每个粒子松开以后多久碎完（bWritePeelColors：顶点色 A 从 1 降到 0，材质按它一格格碎掉）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.01", Units = "s"))
	float PeelFadeTime = 1.0f;

	/**
	 * 碎得快的块：按块随机挑出这么大比例的块（块随机数再哈希一次），它们松开以后只用 PeelFadeTime × PeelFastFadeScale 就碎完，其余的
	 * 照 PeelFadeTime（全部碎完的时刻仍按 PeelFadeTime 算，IsPeelFinished）。0 = 每块一样。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float PeelFastFadeFraction = 0.0f;

	/** 碎得快的那些块碎完的时间是 PeelFadeTime 的几倍，见 PeelFastFadeFraction。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.01", ClampMax = "1.0"))
	float PeelFastFadeScale = 1.0f;

	/** 剥着的时候的重力：世界重力乘它（贴着的布有绳拽着）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0"))
	float PeelGravityScale = 0.5f;

	/** 剥着的时候的风：水平方向在 StartPeel 时随机挑，这么快（cm/s），再加 PeelWindTurbulence 的噪声扰动。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0", Units = "CentimetersPerSecond"))
	float PeelWindSpeed = 120.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0", Units = "CentimetersPerSecond"))
	float PeelWindTurbulence = 250.0f;

	/** 剥着的时候风里往上的那一份（cm/s，加在随机方向的底风上）：剥落的布被风托着往上飘。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0", Units = "CentimetersPerSecond"))
	float PeelWindLift = 0.0f;

	/**
	 * 剥着的时候风的噪声多大一团（cm）、变得多快（1/s，噪声相位每秒走多少）：低频风场 = 一团比人大得多、几秒才变一次 —— 整片布被同一阵风
	 * 往一个方向拽，而不是各处乱抖。噪声的起点 StartPeel 时随机挑，每次剥都是不同的几阵风。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "10.0", Units = "cm"))
	float PeelWindScale = 900.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0"))
	float PeelWindGustSpeed = 0.4f;

	/** 剥着的时候布兜风的阻力（1/s，代替 WindNormalDrag / WindTangentialDrag）：相对风速沿法线 / 切向往风速收敛的速率。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0"))
	float PeelWindNormalDrag = 3.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0"))
	float PeelWindTangentialDrag = 0.5f;

	/**
	 * 剥着的时候的拉伸柔度（代替 StretchCompliance；0 = 照旧）。剥落时还贴着的粒子都是运动学的，只有松开了的布受它影响：一头还粘在身上、
	 * 另一头被风和惯性拽走时布被拉长（XPBD：伸长 ≈ 柔度 × 张力，s²/kg）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0"))
	float PeelStretchCompliance = 0.0f;

	/** 剥着的时候的弯曲柔度（代替 BendCompliance；0 = 照旧）。这边的弯曲是跨边的距离约束，也抗拉：要拉长得明显，它也得一起放软。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0"))
	float PeelBendCompliance = 0.0f;

	/** 剥着的时候每帧的 substep 数（代替 Substeps；0 = 照旧）：少解几遍约束，松开的布更容易被拉长。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0", ClampMax = "32"))
	int32 PeelSubsteps = 0;

	/** 剥落了的布碰全局距离场（场景里不动的东西：地面、墙、高台），离表面不到 PeelCollisionThickness 就推出去。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel")
	bool bPeelGlobalDistanceField = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0", Units = "cm"))
	float PeelCollisionThickness = 2.0f;

	/**
	 * 写回网格时把剥落写进顶点色：(1, 还贴着 ? 1 : 0, 1, 剩下的比例)，材质按它碎掉；还贴着的布沿法线往外挪 PeelSurfaceOffset，
	 * 盖住底下的身体、不和它打架。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel")
	bool bWritePeelColors = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Peel", meta = (ClampMin = "0.0", UIMax = "3.0", Units = "cm"))
	float PeelSurfaceOffset = 0.5f;

	// -------------------------------------------------------------------------
	// 宿主在世界里走（暗影飞跃：布在起跳那一刻的坐标系里算，整团跟着角色平移显示）
	// -------------------------------------------------------------------------

	/**
	 * 世界里静止的空气：模拟坐标系被宿主带着以 HostVelocity 在世界里走，静止的空气在这个坐标系里是 −HostVelocity 的风。离锚点（身体）
	 * HostCarryRadius.X 以内的布被身体带着走（原来整团跟着角色），HostCarryRadius.Y 以外的留在世界里、落在身后，中间 smoothstep；
	 * 已经开始收回的粒子、以及喊了收回以后（HostCarryReturnBlend）的所有粒子照旧跟着走。在场里起作用（要 FieldDrag > 0）。
	 * 关着 = 整团跟着走（原来的做法）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Host")
	bool bStillWorldAir = false;

	/** 模拟坐标系此刻在世界里的速度（cm/s；sim 空间与世界只差一个平移，方向相同）。每帧由宿主设，见 bStillWorldAir。 */
	UPROPERTY(Transient, BlueprintReadWrite, Category = "CS Cloth|Host", meta = (Units = "CentimetersPerSecond"))
	FVector HostVelocity = FVector::ZeroVector;

	/** 空气跟着身体走的范围（cm，离这个粒子的锚点）：X 以内全跟，Y 以外是世界里静止的空气，见 bStillWorldAir。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Host", meta = (EditCondition = "bStillWorldAir"))
	FVector2D HostCarryRadius = FVector2D(200.0, 400.0);

	/** 喊了收回（TriggerReturn）以后，这么多秒里所有的布渐渐都被身体带着走（收回段同原来：整团跟着角色）。0 = 一喊就全跟。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Host", meta = (EditCondition = "bStillWorldAir", ClampMin = "0.0", Units = "s"))
	float HostCarryReturnBlend = 0.3f;

	/**
	 * 牵引：离锚点（身体）超过 LeashRange.X 的布被往锚点拽，拽的速度（叠在空气上）从 0 线性涨到 LeashRange.Y 处的 LeashSpeed，再远也是
	 * LeashSpeed。在场里起作用（要 FieldDrag > 0），放开以后才有。LeashSpeed 为 0 = 不加。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Host")
	FVector2D LeashRange = FVector2D(500.0, 1000.0);

	/** 牵引的最大速度，见 LeashRange。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Host", meta = (ClampMin = "0.0", Units = "CentimetersPerSecond"))
	float LeashSpeed = 0.0f;

	/**
	 * 每一块的牵引距离不一样：LeashRange 的起点与拉满处一起按块随机平移 ±它（cm；块随机数再哈希一次，和收回快慢、剥落先后都不相关）。
	 * 0 = 每块一样。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Host", meta = (ClampMin = "0.0", Units = "cm"))
	float LeashJitter = 0.0f;

	/**
	 * 近约束段的旋流（cm/s）：下限起作用的粒子照旧被 rest 时刻的旋流推（Houdini 的 BackVel 一直没停，表面附近约 5 m/s），
	 * 不去掉背离锚点的那份 —— 绳在这一段是双边的，条带被顶在那一层上、被它推着爬。0 = 不加。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (ClampMin = "0.0", Units = "CentimetersPerSecond"))
	float NearSwirlSpeed = 0.0f;

	/**
	 * 胶的断开时刻（放开后的秒数）：绑定带胶（FCSClothVertexBinding::GluePairs，带状分块开了 bSplitHalves）时，
	 * 每条带在这个区间里随机挑一个时刻断成两截，之后两截各走各的（各自的刚度、收回快慢）。没有胶时不起作用。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (EditCondition = "CurveSet == nullptr", Units = "s"))
	FVector2D GlueBreakTimeRange = FVector2D(1.2, 1.8);

	/**
	 * 闭合的圈先开口的时刻（放开后的秒数）：带状分块给每个闭合的圈挑了一条切口（FCSClothVertexBinding::GlueEarly），
	 * 它在这一刻断，圈变成开口的条带，不再像橡皮筋一样往回收；另一条切口照旧按 GlueBreakTimeRange 断成两截。
	 * 默认取圆罩胀到最大的时候（示例关卡放开后约 0.45 s，用户 2026-11-11「扩散到最大值后断开，每一个圈都需要有一个断口」）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (EditCondition = "CurveSet == nullptr", ClampMin = "0.0", Units = "s"))
	float GlueRingOpenTime = 0.45f;

	/**
	 * 到 GlueRingOpenTime 那一刻，布被拉长的部分留下多少当新的原长（拉伸与弯曲约束各记一次，只留伸长、不留压缩；
	 * 收回段按进度缩回原长）。0 = 不留：布被胀缩与绳拉到十几倍长，之后像橡皮筋一样往回收，圈开口时两端每帧弹开几十厘米；
	 * 1 = 全部留下：那一刻的形状就是布的新原长，不弹也不回收。没有圈要开口的布同样起作用（用户 2026-11-11）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float RingOpenStretchKeep = 0.0f;

	/** 放开后的旋流速度：粒子被拽向「绑定给的场方向 × 它」（Houdini BackVel 的表面项 cross(N, up)，rasterize 前乘了 5 m/s）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (Units = "CentimetersPerSecond"))
	float SwirlSpeed = 500.0f;

	/**
	 * 放开后场里沿 rest 法线往外的速度（cm/s），按 OutwardRamp 的强度、再乘 (1 − 这个粒子的收回进度)；只推到这根绳当前的长度
	 * 为止（离绳长不到 20 cm 时渐弱，到了就停），圆罩多大、多快到顶仍由绳长（AnchorLengthRamp）定。胀开时绳几乎没有刚度
	 * （Houdini 的 stiffnesschange 从 1 起），光靠旋流时条带放开后十来帧只是贴着身体滑；Houdini 那边把条带甩出去的是 BackVel
	 * 里沿法线出去、再弯过的流线（×5），这一项是它的替身（用户 2026-11-16「前几帧要快一些，观察原视频 2–9 帧调整速率」）。
	 * 0 = 不加。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (EditCondition = "CurveSet == nullptr", ClampMin = "0.0", Units = "CentimetersPerSecond"))
	float OutwardSpeed = 0.0f;

	/** 往外那一份场（OutwardSpeed）的强度：放开后的秒数 → [0, 1]。没有键时一直是 1。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (EditCondition = "CurveSet == nullptr"))
	FRuntimeFloatCurve OutwardRamp;

	/**
	 * 速度往场速度收敛的速率（1/s）。0 = 关掉场。Houdini 的 popadvectbyvolumes 当风用、airresist = 1，但 Vellum 积分外力时把
	 * airresist 除以粒子质量（约 1e-5 kg，ocl/sim/pbd_util.cl 的 integrateForces），等于每一步都把速度换成场速度 —— 条带没有
	 * 惯性，绳与布的修正攒不成速度，所以不抖。默认 300（每帧收敛约 99%）近似它；调小了条带会带着惯性甩、绳一拉就回弹。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (ClampMin = "0.0"))
	float FieldDrag = 300.0f;

	/**
	 * 跑动尾流：身体（锚点包围盒的中心）最近 WakeHistory 秒的轨迹上，空气被身体带着走 —— 场速度 = 各轨迹点那一刻的身体速度 × 它
	 * × 高斯（到那一刻身体竖向线段的距离，WakeRadius）× exp(−年龄 × WakeDecay)。Houdini AnimetionRunSplit 用跑动的身体驱动烟雾、碎片
	 * 按烟雾的速度走（popadvectbyvolumes，velblend 0.954），这是它的程序化替身：刚放开的碎片被带着往前，之后慢下来落在身后。
	 * 放开后起作用，这个粒子收回时跟着停；身体不动时为零。0 = 不加。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (ClampMin = "0.0", UIMax = "1.5"))
	float WakeGain = 0.0f;

	/** 尾流离身体竖向线段的高斯半径。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (ClampMin = "1.0", Units = "cm"))
	float WakeRadius = 35.0f;

	/** 尾流随年龄衰减的速率（1/s）：1.5 = 约 0.67 s 衰减到 1/e。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (ClampMin = "0.0"))
	float WakeDecay = 1.5f;

	/** 记多长的轨迹：在这段里均匀取至多 32 个采样交给 GPU。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (ClampMin = "0.05", UIMax = "3.0", Units = "s"))
	float WakeHistory = 1.5f;

	/**
	 * 收回段跟着身体走：粒子按自己的收回进度在场里叠上身体（锚点包围盒的中心，同尾流那条轨迹）此刻的速度 × 它。
	 * Houdini AnimetionRunSplit 拉回段的第二次烟雾（PyroVel2）由跑动的靶子驱动，靶子周围的空气跟着它走，碎片边被绳收、边跟着跑；
	 * 只有绳时，收回段的绳只往短里收（ReturnReelRate / ReturnReelSpeed），身体跑得比收绳快时碎片一直拖在身后
	 * （2026-11-20：324 cm/s 时拖在身后约 80 cm，拼不回身上）。放在去掉背离分量之后。0 = 不加。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (ClampMin = "0.0", UIMax = "1.5"))
	float ReturnCarry = 0.0f;

	/**
	 * 场里的扰动：一个随时间缓慢变化的旋度噪声速度场（无散 —— 只卷、只剪切拉长，不往一处聚），叠进场速度。Houdini AnimetionRunSplit
	 * 的碎片跟着烟雾的速度走，那团烟雾自带扰动（pyrosolver4：disturbance 2.5、块 0.549 m），碎片因此被扯成一条条丝、卷成涡；
	 * 只有平滑的跑动尾流时碎片整团跟着身体走。放开后起作用，这个粒子收回时跟着停。0 = 不加。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (ClampMin = "0.0", UIMax = "500.0", Units = "CentimetersPerSecond"))
	float FieldTurbulence = 0.0f;

	/** 扰动的尺度（噪声一格多大）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (ClampMin = "1.0", Units = "cm"))
	float FieldTurbulenceScale = 55.0f;

	/** 扰动随时间变化的快慢（噪声空间里每秒平移多少格）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Field", meta = (ClampMin = "0.0", UIMax = "3.0"))
	float FieldTurbulenceSpeed = 0.5f;

	// -------------------------------------------------------------------------
	// 流体（代替上面那套程序化的场）
	// -------------------------------------------------------------------------

	/**
	 * 场 = GPU 流体：FluidLayers 几层速度的和（放开后的粒子每 substep 往它收 FieldDrag），代替程序化的那几份
	 * （旋流、往外、下沉、跑动尾流、扰动、收回段的旋涡与升力、跟着身体走、近约束段的旋流）—— 开着时它们都不加。
	 * 另加 ParticleCurveForce（直接推粒子的螺旋线曲线力）。Houdini AnimetionRunSplit 的碎片就是跟着两次烟雾的速度走。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	bool bFluidField = false;

	/** 流体的几层（至多 2 层），速度相加。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	TArray<FCSClothFluidLayer> FluidLayers;

	/** 体素边长（cm）。域按它分格；格子太多（> FluidMaxCells）时自动放大。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "2.0", Units = "cm"))
	float FluidVoxelSize = 10.0f;

	/** 一层流体至多多少格。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "4096"))
	int32 FluidMaxCells = 2000000;

	/** 流体的域（世界空间，底面是封闭的地面，其余各面开放）。无效时在每次重置后的第一帧围着锚点的包围盒、四周外扩 FluidDomainMargin，
	 *  底面落在锚点最低处。宿主可以每轮重设（RunSplit 按这一轮跑过的路）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	FBox FluidDomain = FBox(ForceInit);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.0", Units = "cm"))
	float FluidDomainMargin = 250.0f;

	/**
	 * 流体的域跟着宿主走（FluidDomainFollowPoint）：水平居中在那一点上，底面（封闭的地面）放在它的高度。按整格挪，格子里的空气
	 * 留在世界里 —— 挪出域的丢掉，新进来的是静止的空气。布在世界里模拟、身体会跑出起跳那片域时用（暗影飞跃）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	bool bFluidDomainFollow = false;

	/** 见 bFluidDomainFollow：世界空间，宿主每帧设（X、Y = 域的水平中心，Z = 地面高度）。 */
	UPROPERTY(Transient, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	FVector FluidDomainFollowPoint = FVector::ZeroVector;

	/** 锚点（身体）的速度撒进流体时，竖直分量乘它：身体往上冲时，空气不跟着往上吹那么多。1 = 照原样。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float FluidSourceVerticalScale = 1.0f;

	/** 压力投影的 Jacobi 迭代次数（用上一帧的压力当初值）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid", meta = (ClampMin = "1", ClampMax = "200"))
	int32 FluidPressureIterations = 40;

	/** 直接推粒子的螺旋线曲线力（Houdini vellumsolver14 的 popcurveforce1），bFluidField 时在往场收之后加。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Fluid")
	FCSClothHelixForce ParticleCurveForce;

	// -------------------------------------------------------------------------
	// 钉点（钉盒是 P0，顶点色遮罩是 P1；改了都要重新 setup）
	// -------------------------------------------------------------------------

	/** 钉盒，写在宿主 actor 的局部空间里。见 FCSClothPinBox。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Pins")
	TArray<FCSClothPinBox> PinBoxes;

	/** 顶点色的哪个通道当钉点遮罩（≥ PinColorThreshold 即钉住，跟宿主走）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Pins")
	ECSClothPinColorChannel PinColorChannel = ECSClothPinColorChannel::None;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Pins", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float PinColorThreshold = 0.5f;

	// -------------------------------------------------------------------------
	// 碰撞（D4 的 analytic 层；运行期随时可改，每帧上传）
	// -------------------------------------------------------------------------

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Collision")
	TArray<FCSClothCollider> Colliders;

	/** 布面与碰撞体之间保持的厚度（cm）：小了会被渲染的深度精度咬穿。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Collision", meta = (ClampMin = "0.0", Units = "cm"))
	float CollisionThickness = 1.0f;

	/** 0 = 光滑，1 = 贴上就不滑。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Collision", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float Friction = 0.2f;

	// -------------------------------------------------------------------------
	// Blueprint API
	// -------------------------------------------------------------------------

	/** 绑定要模拟的网格。换网格会停掉当前模拟，要重新 SetupFromMeshSync。 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth")
	void SetTargetMesh(UCSMesh* InMesh);

	UFUNCTION(BlueprintPure, Category = "CS Cloth")
	UCSMesh* GetTargetMesh() const { return TargetMesh; }

	/**
	 * setup（D5）：回读网格 → 焊接 → 建约束 → 上传，再把网格的包围盒放大到布料够得着的范围。
	 * 网格此刻的姿态就是 rest 姿态。阻塞（一次回读 + 一次同步编辑），别每帧调。
	 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth")
	bool SetupFromMeshSync();

	/** A split actor can supply the CPU snapshot it just uploaded to its target mesh. */
	bool SetupFromMesh(const FCSGpuMeshCPUData* UploadedSnapshot);

	/**
	 * 回到 rest 姿态（跟着宿主当前的变换摆）、速度清零，并当场写回网格。不重建约束，不阻塞。
	 * 带锚点的布同时回到跟随阶段：放开计时归零，锚点回到 rest。
	 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth")
	bool ResetToRestPose();

	/** 宿主追加的钉盒（与 PinBoxes 同一语义，不进存档、不上面板）：ACSClothActor 的网格布预设钉边走这里。
	 *  下一次 SetupFromMeshSync 生效。 */
	void SetExtraPinBoxes(const TArray<FCSClothPinBox>& InPinBoxes);

	/** 每渲染顶点的绑定（焊接键、锚点、场方向；见 FCSClothVertexBinding），必须与目标网格的顶点一一对应。
	 *  下一次 SetupFromMeshSync 生效。带状分块的宿主（ACSClothSplitActor）走这里。 */
	void SetVertexBinding(const FCSClothVertexBinding& InBinding);
	void ClearVertexBinding();

	/**
	 * 锚点源的位置（下标对应绑定里的 AnchorSources），每帧在本组件 tick 之前交：Positions 在 ToWorld 的空间里
	 * （骨骼网格交组件空间的蒙皮位置 + 组件变换）。从没交过的布，锚点按宿主 actor 的刚体运动跟着 rest 位置走。
	 */
	void SetAnchorSourcePositions(TConstArrayView<FVector3f> Positions, const FTransform& ToWorld);

	/**
	 * GPU 蒙皮锚点：骨骼网格 LOD 0 的 rest 顶点与逐顶点骨骼影响（下标对应绑定里的 AnchorSources），InfluencesPerVertex 个一组，
	 * 每个 = 网格骨骼号 | 原始权重（0–65535）<< 16，0 = 空位。交过以后每帧用 SetAnchorBones 只交骨骼矩阵：锚点在 GPU 上蒙皮，
	 * 不再在 CPU 上蒙皮整个 LOD 0、每帧上传 0.5 MB 锚点（2026-11-19：游戏线程每帧省约 1 ms）。setup 之后自动重传。
	 * RefNormals（可选，与 RefPositions 一样多）：rest 顶点法线，剥落前沿身体法线往外鼓（PeelPuffDistance）要它；空 = 不鼓。
	 */
	void SetAnchorSkinning(TArray<FVector3f> RefPositions, TArray<uint32> Influences, int32 InfluencesPerVertex,
		TArray<FVector3f> RefNormals = TArray<FVector3f>());
	void ClearAnchorSkinning();
	bool HasAnchorSkinning() const { return SkinInfluencesPerVertex > 0 && SkinRefPositions.Num() > 0; }

	/** 本帧的骨骼矩阵（USkinnedMeshComponent::CacheRefToLocalMatrices）与骨骼网格组件到世界的变换，每帧在本组件 tick 之前交。 */
	void SetAnchorBones(TConstArrayView<FMatrix44f> RefToLocals, const FTransform& ToWorld);

	/** 立刻放开（不等 ReleaseDelay）。只对带锚点的布有意义。 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth")
	void Release();

	UFUNCTION(BlueprintPure, Category = "CS Cloth")
	bool HasAnchors() const { return bAnchored; }

	UFUNCTION(BlueprintPure, Category = "CS Cloth")
	bool IsReleased() const { return bReleased; }

	UFUNCTION(BlueprintPure, Category = "CS Cloth")
	float GetTimeSinceRelease() const { return bReleased ? float(SimulatedTime - ReleaseTime) : 0.0f; }

	/** 开始收回（见 bHoldReturnUntilTriggered）：收回时钟从收回段开始那一帧接着走。重复调用不起作用；setup / 复位后清掉。 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth|Return")
	void TriggerReturn();

	UFUNCTION(BlueprintPure, Category = "CS Cloth|Return")
	bool IsReturnTriggered() const { return ReturnTriggerTime >= 0.0; }

	/** 收回时钟（秒，力的曲线资产的横轴 ÷ 帧率），见 bHoldReturnUntilTriggered；关着时等于重播以来的时间。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth|Return")
	float GetReturnClock() const { return float(ComputeReturnClock()); }

	/** 收回段在力的曲线资产上开始的时刻（秒）：RopeReturn 的第一个键；没有资产或没有键时 0。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth|Return")
	float GetReturnStartTime() const;

	/** 收回段收完的时刻（秒，收回时钟）：RopeReturn、RopeHold 最后一个键里晚的那个；有晚到的块时再加 ReturnLateMaxDelay。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth|Return")
	float GetReturnEndTime() const;

	/** setup 以来带锚点的块数。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth|Return")
	int32 GetPieceCount() const { return LatePieces.Num(); }

	/** 此刻的 ReturnLateFraction 下晚到的块数，与它们占的粒子比例。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth|Return")
	int32 GetLatePieceCount(float& OutParticleFraction) const;

	/**
	 * 回到身上的布的比例 [0, 1]（按渲染顶点数，≈ 面积）：离锚点不到 ArrivalDistance 的带锚点顶点 / 全部带锚点顶点。GPU 上写回时数、
	 * 非阻塞读回，比此刻晚几帧。还没数到（ArrivalDistance = 0、没有外部锚点、刚 setup 完）时 −1。
	 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth|Return")
	float GetArrivedFraction() const;

	/**
	 * 布离身体的平均偏移（世界轴向，cm）：带锚点的渲染顶点每 16 个抽一个，离本帧末锚点的偏移取平均。与 GetArrivedFraction 同一份
	 * 非阻塞回读、同样的前提（ArrivalDistance > 0、宿主交锚点），晚几帧。还没数到时返回 false、OutOffset 为 0。
	 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth|Return")
	bool GetClothOffsetFromAnchors(FVector& OutOffset) const;

	/** 到位遮罩（bWriteArrivalMask）的渲染目标：R8，按 Z 切片平铺的参考姿态体素；还没建（没有蒙皮数据或没开）时为空。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth|Return")
	UTextureRenderTarget2D* GetArrivalMask() const { return ArrivalMask; }

	/**
	 * 材质采到位遮罩用的参数：OutOrigin = (体素 0 的最小角 xyz（骨骼网格参考姿态空间，cm）, 1 / 体素边长)，OutLayout = (体素数 xyz,
	 * 一行几片 Z 切片)。还没有遮罩时返回 false。
	 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth|Return")
	bool GetArrivalMaskParameters(FLinearColor& OutOrigin, FLinearColor& OutLayout) const;

	/** 开始剥落（带锚点的布）：先鼓起 PeelPuffTime，再一块块（PeelDuration 里随机散开）从一端揭起来。重复调用不起作用；setup / 复位后清掉。 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth|Peel")
	void StartPeel();

	UFUNCTION(BlueprintPure, Category = "CS Cloth|Peel")
	bool IsPeeling() const { return PeelStartTime >= 0.0; }

	/** 开始剥以来的秒数；没在剥时 −1。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth|Peel")
	float GetPeelElapsed() const { return PeelStartTime >= 0.0 ? float(SimulatedTime - PeelStartTime) : -1.0f; }

	/** 最后一个粒子松开的时刻（开始剥以后的秒数）：鼓起 + 各块散开 + 一块揭完。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth|Peel")
	float GetPeelReleaseEnd() const { return FMath::Max(PeelPuffTime, 0.0f) + FMath::Max(PeelDuration, 0.0f) + FMath::Max(PeelSpreadTime, 0.0f); }

	/** 全部松开并碎完了（开始剥以后 GetPeelReleaseEnd + PeelFadeTime）。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth|Peel")
	bool IsPeelFinished() const { return PeelStartTime >= 0.0 && GetPeelElapsed() >= GetPeelReleaseEnd() + PeelFadeTime; }

	/** 最近一次收成的锚点的世界包围盒（模拟坐标系里；还没有锚点时无效）。 */
	FBox GetAnchorWorldBounds() const { return LastAnchorWorldBounds; }

	/** 手动推进一帧（bSimulate 关掉时由调用方驱动；测试也走这里）。不阻塞。 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth")
	bool StepSimulation(float DeltaTime);

	/** 放掉 GPU 状态。网格保持最后一帧的姿态。 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth")
	void ReleaseSimulation();

	UFUNCTION(BlueprintPure, Category = "CS Cloth")
	bool IsSimulationReady() const;

	/** 因网格失配或数值爆炸而停摆。SetupFromMeshSync 会清掉它。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth")
	bool IsHalted() const { return bHalted; }

	UFUNCTION(BlueprintPure, Category = "CS Cloth")
	int32 GetParticleCount() const { return SetupStats.NumParticles; }

	UFUNCTION(BlueprintPure, Category = "CS Cloth")
	int32 GetConstraintCount() const { return SetupStats.NumStretch + SetupStats.NumBend + SetupStats.NumGlue + SetupStats.NumTether; }

	/** 自上次 setup 以来渲染线程上实际跑完的帧数。编辑器里它不涨，多半是没有一个视口开着 Realtime：
	 *  编辑器 world 那时按 LEVELTICK_TimeOnly 走，任何 actor / 组件都不 tick。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth")
	int32 GetSimulatedFrameCount() const;

	/** 最近一帧模拟录了多少次 compute 派发（不含拷贝 / 清零）。诊断与测试用：确认 r.CSCloth.* 那几条省派发的路确实走到了。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth")
	int32 GetLastFrameDispatchCount() const;

	/** 锚点包围盒抽样有多少帧直接沿用了上一次的结果（骨骼矩阵与变换逐位没变，r.CSCloth.AnchorBoundsTable）。测试用。 */
	int32 GetReusedAnchorBoundsCount() const { return NumReusedAnchorBounds; }

	/** setup 产物的统计（粒子数、各类约束数、钉住数、总质量）。 */
	struct FSetupStats
	{
		int32 NumParticles = 0;
		int32 NumStretch = 0;
		int32 NumBend = 0;
		int32 NumGlue = 0;
		int32 NumTether = 0;
		int32 NumPinned = 0;
		int32 NumAnchored = 0;
		double TotalMassKg = 0.0;
	};
	const FSetupStats& GetSetupStats() const { return SetupStats; }

	/** 粒子位置读回（世界空间，w = InvMass）。**测试 / 诊断专用**：阻塞。 */
	bool ReadbackParticlesSync(TArray<FVector4f>& OutWorldPositions) const;

	/**
	 * 把当前粒子位置（世界空间，cm）写成小端 float32 的 xyz 三元组文件，给编辑器脚本逐帧录轨迹、离线量抖动与形状。
	 * **诊断专用**：每次都阻塞地回读一遍 GPU（同 ReadbackParticlesSync），正常运行路径不许调。
	 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth|Debug")
	bool DebugWriteParticlesToFile(const FString& FilePath) const;

	/**
	 * 把 setup 时的胶约束写成小端 uint32 的四元组文件：(粒子 A, 粒子 B, 断开比例的 float 位, 所在颜色号)，按求解顺序。
	 * 粒子号与 DebugWriteParticlesToFile 的顺序一致。**诊断专用**，不读 GPU；没有胶时写空文件。
	 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth|Debug")
	bool DebugWriteGlueToFile(const FString& FilePath) const;

	/**
	 * 把 setup 时的三角写成小端 uint32 的三元组文件：每三角 3 个粒子号（焊接后退化的、双面网格背面的已剔除），粒子号与
	 * DebugWriteParticlesToFile 的顺序一致 —— 配上逐帧的粒子位置就是能导进 DCC 的网格序列。**诊断专用**，不读 GPU。
	 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth|Debug")
	bool DebugWriteTrianglesToFile(const FString& FilePath) const;

	/**
	 * 把最近一帧的锚点（世界空间，cm）写成 float32 的 xyz 三元组文件，粒子号同 DebugWriteParticlesToFile，用来离线量
	 * 「离自己的锚点是远了还是近了」。第一次调用只打开逐帧留底（返回 false），之后每帧多一次锚点数组拷贝。**诊断专用**。
	 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth|Debug")
	bool DebugWriteAnchorsToFile(const FString& FilePath);

	/**
	 * 把每个粒子的锚点参数与场方向写成 float32 文件，每粒子 8 个数：AnchorParams (High, RandomU, ReleaseSign, 1 + 块随机数)
	 * 与 FieldDirs (场方向 xyz, 条带坐标 ±(1 + S))，粒子号同 DebugWriteParticlesToFile。阻塞地回读 GPU，**诊断专用**；没有锚点时返回 false。
	 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth|Debug")
	bool DebugWriteParticleParamsToFile(const FString& FilePath) const;

	/**
	 * 把名为 CurveName 的曲线属性（FRuntimeFloatCurve，如 AnchorReturn、ReturnVortexRamp、AnchorLengthRamp）换成这些键
	 * （X = 时间，Y = 值），线性插值。曲线的键 Python 摸不到，录制脚本靠它在同一个编辑器里换着试节奏。**诊断专用**；
	 * 找不到这条曲线时返回 false。下一帧起生效，不用 Restart。
	 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth|Debug")
	bool DebugSetCurveKeys(FName CurveName, const TArray<FVector2D>& Keys);

	/** DebugSetCurveKeys 的反向：这条曲线现在的键（时间, 值）；找不到时为空。 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth|Debug")
	TArray<FVector2D> DebugGetCurveKeys(FName CurveName) const;

	/**
	 * 读回第 Layer 层流体此刻的格子：每格 (速度 xyz cm/s, 密度)，x 最快、z 最慢；OutDims 是格数，OutWorldDomain 是域（世界）。
	 * 阻塞地回读 GPU，**测试 / 诊断专用**；这一层还没算过时返回 false。
	 */
	bool DebugReadbackFluid(int32 Layer, TArray<FVector4f>& OutCells, FIntVector& OutDims, FBox& OutWorldDomain) const;

	/** 把第 Layer 层流体的格子写成 float32 文件：头 7 个数是格数 (x, y, z)、域的最小角（世界 cm）与体素边长，之后每格 4 个数。**诊断专用**。 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth|Debug")
	bool DebugWriteFluidToFile(int32 Layer, const FString& FilePath) const;

	//~ UActorComponent interface
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;
	/** 只在销毁时放 GPU 状态，不在 OnUnregister：编辑器里改任何一个属性都会把组件注销再注册一遍
	 *  （UActorComponent::PreEditChange 的 FComponentReregisterContext），在那里放掉等于每拖一下滑条布就重来。 */
	virtual void OnComponentDestroyed(bool bDestroyingHierarchy) override;
	virtual void BeginDestroy() override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	/** 撤销可能改回了 setup 用掉的属性，而撤销不走 PostEditChangeProperty：摆回 rest 后重新 setup。 */
	virtual void PostEditUndo() override;
#endif

private:
	/** 一个钉组的跟随目标：组 0 是宿主 actor，其余是钉盒的 AttachActor。 */
	struct FPinGroup
	{
		TWeakObjectPtr<AActor> Actor;
		FTransform SetupTransform = FTransform::Identity;
		FTransform PrevTransform = FTransform::Identity;
	};

	bool BuildSetupOptions(FCSClothSetupOptions& OutOptions);
	void Halt(const FString& Reason);
	bool ValidateTargetMesh();

	/** 解析钉组的当前世界变换（actor 没了就停在上一次的位置）。 */
	FTransform ResolvePinGroupTransform(const FPinGroup& Group) const;

	/** 当前钉组变换下布料够得着的世界包围盒；网格发布的包围盒装不下它时重新发布（非阻塞）。 */
	FBox ComputeReachBounds(const TArray<FTransform>& GroupTransforms) const;
	void MaybePublishBounds(const FBox& ReachBounds);

	void AppendColliderShape(const FCSClothCollider& Collider, TArray<FVector4f>& OutShape) const;

	UPROPERTY(Transient)
	TObjectPtr<UCSMesh> TargetMesh;

	TSharedPtr<FCSClothGpuState, ESPMode::ThreadSafe> GpuState;

	/** setup 时缓存的网格身份；对不上就停摆。 */
	uint32 ExpectedGeneration = 0;
	uint32 ExpectedAllocationGeneration = 0;

	/** sim 空间原点（世界坐标，double）。 */
	FVector SimOrigin = FVector::ZeroVector;

	TArray<FPinGroup> PinGroups;

	/** SetExtraPinBoxes 给的钉盒。 */
	TArray<FCSClothPinBox> ExtraPinBoxes;

	/** 每个钉组：钉住部分的 rest 包围盒（sim 空间）与可达半径；setup 产物的拷贝，包围盒更新用。 */
	TArray<FBox3f> PinGroupRestBounds;
	TArray<float> PinGroupReach;
	FBox3f UnanchoredRestBounds = FBox3f(ForceInit);
	FBox3f RestBoundsSim = FBox3f(ForceInit);

	/** 最近一次发布给网格的包围盒（世界）。 */
	FBox PublishedBounds = FBox(ForceInit);

	/** 上一帧碰撞体的 sim 空间形状（2 个 float4 / 个），插值的起点。数量变了就从本帧形状起步。 */
	TArray<FVector4f> PrevColliderShapes;

	/** setup 时的 CPU 数据里重置要用的那一份（rest 粒子）。 */
	TArray<FVector4f> RestPositionsCopy;

	/** setup 时的胶约束 (A, B, 断开比例的位, 颜色号)，只给 DebugWriteGlueToFile 用。 */
	TArray<FUintVector4> GlueRecordsCopy;

	/** setup 时每三角的 3 个粒子号（FCSClothSetupData::TriangleParticles），只给 DebugWriteTrianglesToFile 用。 */
	TArray<uint32> TriangleParticlesCopy;

	/** setup 时算出的场绕竖轴的转向（FCSClothSetupData::VortexSense），收回段的旋涡沿用。 */
	float VortexSense = 1.0f;

	/** DebugWriteAnchorsToFile 打开之后，每帧锚点（sim 空间）的留底。 */
	TArray<FVector4f> DebugAnchorTargets;
	bool bDebugCaptureAnchors = false;

	FSetupStats SetupStats;
	double SimulatedTime = 0.0;
	bool bHalted = false;

	/** TriggerReturn 那一刻的 SimulatedTime；< 0 = 还没喊。 */
	double ReturnTriggerTime = -1.0;
	/** StartPeel 那一刻的 SimulatedTime（< 0 = 没在剥）、那一下挑的风、是不是登记了要用全局距离场（CSClothGDF::AddUser）。 */
	double PeelStartTime = -1.0;
	FVector PeelWind = FVector::ZeroVector;
	/** 这一次剥落的风噪声起点（StartPeel 时随机挑）。 */
	FVector3f PeelWindSeed = FVector3f::ZeroVector;
	bool bPeelGDFUser = false;
	/** 不再要全局距离场了（剥完、复位、销毁）：撤掉登记。 */
	void ReleasePeelGDF();
	/** 这一帧 StepSimulation 算好的收回时钟（UpdateFluid 也用它）。 */
	double StepReturnClock = 0.0;
	double ComputeReturnClock() const;

	/** 晚到的块（ReturnLateFraction）：setup 时每块一项（块随机数的另一个哈希，与 shader 的 CSCloth_LateHash 同一式；这块的粒子数），
	 *  按哈希从大到小排。阈值每帧按此刻的比例现找，比例改了下一帧就生效。 */
	struct FLatePiece
	{
		float Hash = 0.0f;
		int32 Particles = 0;
	};
	TArray<FLatePiece> LatePieces;
	int32 LatePieceParticles = 0;
	/** 按此刻的 ReturnLateFraction 挑晚到的块：返回块数；哈希大于 OutThreshold 的块晚到，OutMaxHash 是最晚那块的哈希。 */
	int32 FindLatePieces(float& OutThreshold, float& OutMaxHash, int32* OutParticles = nullptr) const;

	/** SetVertexBinding 给的绑定（bHasBinding 时有效）。 */
	FCSClothVertexBinding Binding;
	bool bHasBinding = false;

	/** setup 产物：每粒子的锚点源与权重（CPU 上把源位置收成每粒子锚点用）。 */
	TArray<FIntVector> ParticleAnchorSources;
	TArray<FVector3f> ParticleAnchorWeights;

	/** SetAnchorSourcePositions 交来、还没用掉的一份。 */
	TArray<FVector3f> PendingAnchorSources;
	FTransform PendingAnchorToWorld = FTransform::Identity;
	bool bPendingAnchors = false;
	/** setup 以来宿主交过源位置：锚点从此按外部位置走（哪一帧没交就停在上一次）。 */
	bool bExternalAnchors = false;
	/** 最近一次收成的锚点的世界包围盒（外部锚点时用它发布网格包围盒）。 */
	FBox LastAnchorWorldBounds = FBox(ForceInit);
	/** 放开以来锚点包围盒的并：身体跑开以后布落在身后，发布的网格包围盒要罩住整段路。 */
	FBox ReleasedAnchorBounds = FBox(ForceInit);

	/** 跑动尾流（WakeGain）：身体中心的轨迹，按时间先后，只留 WakeHistory 秒。 */
	struct FWakeSample
	{
		double Time = 0.0;
		FVector Center = FVector::ZeroVector;
		FVector Velocity = FVector::ZeroVector;
		float HalfHeight = 0.0f;
	};
	TArray<FWakeSample> WakeTrail;
	/** 记一个轨迹点，并在 Params 里填本帧交给 GPU 的尾流采样（WakeGain > 0、放开后）。 */
	void UpdateWake(const FVector& Center, float HalfHeight, float FrameDt, FCSClothFrameParams& Params);

	/** 流体（bFluidField）：重置以来的秒数、这一轮用的域（世界）与格数、各层是否已经开始、下一帧要不要把格子清零重来。 */
	double FluidTime = 0.0;
	FBox FluidDomainActive = FBox(ForceInit);
	FIntVector FluidDims = FIntVector::ZeroValue;
	float FluidVoxelActive = 0.0f;
	bool FluidLayerStarted[2] = { false, false };
	bool bFluidResetPending = true;
	/** 填本帧的流体参数（域、各层的源、扰动、湍流、曲线力）。 */
	void UpdateFluid(float FrameDt, FCSClothFrameParams& Params);

	/** SetAnchorSkinning 交来的蒙皮数据（CPU 留一份：setup 后重传，包围盒抽样与诊断也用它）。 */
	TArray<FVector3f> SkinRefPositions;
	/** 与 SkinRefPositions 一样多的 rest 顶点法线；空 = 没交。 */
	TArray<FVector3f> SkinRefNormals;

	/** 到位遮罩（bWriteArrivalMask）：渲染目标、体素 0 的最小角、1 / 体素边长、体素数、一行几片、下一帧要不要先清零。EnsureArrivalMask 建。 */
	UPROPERTY(Transient)
	TObjectPtr<UTextureRenderTarget2D> ArrivalMask;
	FVector3f ArrivalMaskOrigin = FVector3f::ZeroVector;
	float ArrivalMaskInvVoxel = 0.5f;
	FIntVector ArrivalMaskDims = FIntVector::ZeroValue;
	int32 ArrivalMaskCols = 0;
	bool bArrivalMaskClearPending = false;
	void EnsureArrivalMask();
	TArray<uint32> SkinInfluences;
	int32 SkinInfluencesPerVertex = 0;
	bool bSkinUploadPending = false;
	/** SetAnchorBones 交来、还没用掉的一份。 */
	TArray<FMatrix44f> PendingBones;
	FTransform PendingBonesToWorld = FTransform::Identity;
	bool bPendingBones = false;

	/** 锚点的一个源顶点：rest 位置、绑定权重、它的影响在某个打包影响数组里的 [FirstInfluence, + NumInfluences)。 */
	struct FAnchorSkinSource
	{
		FVector3f Ref = FVector3f::ZeroVector;
		float Weight = 0.0f;
		uint32 FirstInfluence = 0;
		uint32 NumInfluences = 0;
	};
	/**
	 * CPU 上蒙皮一个锚点（组件空间），同 GPU 的 SkinAnchorsCS：每个源 Σ RefToLocal[骨骼]·p × 权重（按影响的存放顺序），再按绑定权重
	 * 插值；没有源时返回 false。包围盒抽样的两条路（紧凑表 / 逐粒子）与诊断留底都走这一个不内联的函数，同样的输入逐位同样的结果。
	 */
	static bool SkinAnchorSources(const FAnchorSkinSource* Sources, int32 NumSources, const uint32* Influences,
		TConstArrayView<FMatrix44f> Bones, FVector3f& OutLocal);
	/** 每粒子的锚点（组件空间），源与影响直接从 ParticleAnchorSources / SkinInfluences 取；没有源时返回 false。 */
	bool SkinAnchorCpu(int32 Particle, TConstArrayView<FMatrix44f> Bones, FVector3f& OutLocal) const;

	/**
	 * 包围盒抽样的紧凑表（r.CSCloth.AnchorBoundsTable）：每 16 个粒子一个样本，样本的有效源（rest 位置、权重、原始权重非零的影响）
	 * 按样本顺序连续存放，代替逐样本跳着读 4.6 万顶点的 SkinRefPositions / SkinInfluences。蒙皮数据或 setup 变了就重建。
	 */
	TArray<FAnchorSkinSource> AnchorSampleSources;
	/** 每个样本在 AnchorSampleSources 里的 (First, Num)，Num = 有效源数（0–3）。 */
	TArray<FUintVector2> AnchorSampleRanges;
	TArray<uint32> AnchorSampleInfluences;
	bool bAnchorSampleTableDirty = true;
	void BuildAnchorSampleTable();
	/** 上一次抽样的输入（骨骼矩阵、到世界的变换）与结果：输入逐位相同（姿势停住的那几秒）就直接沿用。 */
	TArray<FMatrix44f> AnchorBoundsBones;
	FTransform AnchorBoundsToWorld = FTransform::Identity;
	FBox AnchorBoundsResult = FBox(ForceInit);
	bool bAnchorBoundsCached = false;
	int32 NumReusedAnchorBounds = 0;
	/** 蒙皮数据、绑定或粒子变了：紧凑表重建，沿用的抽样结果作废。 */
	void InvalidateAnchorSampling()
	{
		bAnchorSampleTableDirty = true;
		bAnchorBoundsCached = false;
	}

	bool bAnchored = false;
	bool bReleased = false;
	bool bReleaseRequested = false;
	double ReleaseTime = 0.0;
	/** 放开后的效果时间（EffectSpeed 的积分），放开那一帧清零。 */
	double EffectSinceRelease = 0.0;
};
