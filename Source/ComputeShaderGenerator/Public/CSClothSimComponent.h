#pragma once

#include "CoreMinimal.h"
#include "CSClothSim.h"
#include "Components/ActorComponent.h"
#include "Curves/CurveFloat.h"
#include "CSClothSimComponent.generated.h"

class UCSClothCurveSet;
class UCSMesh;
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

	/** setup 之后多少秒放开。< 0 = 不自动放开，等 Release()。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors", meta = (Units = "s"))
	float ReleaseDelay = 0.5f;

	/** 放开那一刻：速度 = 锚点速度 × 它 × 条带半段的正负号（Houdini：trail 算的动画速度 × 5，curvev < 0.5 的那一半取反）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth|Anchors")
	float ReleaseVelocityScale = 5.0f;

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

	/** 立刻放开（不等 ReleaseDelay）。只对带锚点的布有意义。 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth")
	void Release();

	UFUNCTION(BlueprintPure, Category = "CS Cloth")
	bool HasAnchors() const { return bAnchored; }

	UFUNCTION(BlueprintPure, Category = "CS Cloth")
	bool IsReleased() const { return bReleased; }

	UFUNCTION(BlueprintPure, Category = "CS Cloth")
	float GetTimeSinceRelease() const { return bReleased ? float(SimulatedTime - ReleaseTime) : 0.0f; }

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

	bool bAnchored = false;
	bool bReleased = false;
	bool bReleaseRequested = false;
	double ReleaseTime = 0.0;
	/** 放开后的效果时间（EffectSpeed 的积分），放开那一帧清零。 */
	double EffectSinceRelease = 0.0;
};
