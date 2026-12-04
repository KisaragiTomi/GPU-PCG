#pragma once

// -----------------------------------------------------------------------------
// 设计边界与状态（原 Docs/GpuClothSim_Plan.md，2026-11-12 并入此处后删除）：
//  - 定位是「固定拓扑的每帧形变器」：运行期只改位置与法线，计数在 setup 时 CPU 已知。求解器自写 XPBD（Chaos 布料没有 GPU 路径）。
//  - sim 状态不进 UCSMesh 流集合，由 UCSClothSimComponent 自持（FCSClothGpuState），每帧经 FCSMeshRenderThreadEdit 借图写回；
//    运行循环零回读零阻塞（HangingCloth 断言 120 帧 GetBlockingFlushCount 增量 0）；CopyToStaticMesh 读的就是被模拟的流。
//  - 已做：P0、P1，另提前做了 tether 与约束上色（GS 默认，另有 Jacobi）；风、解析碰撞体、顶点色钉点、钉点跟宿主。没做：P2 场景碰撞
//    （LBVH 还是 GDF 未定）、自碰撞、多实例批处理（沉降姊妹篇 GpuRigidSettle_Plan.md 先落地批处理）。
//  - 已知限制：顶点工厂没有上一帧位置（TAA/TSR 拖影）；光追 BLAS 停在 rest 姿态；连不到钉点的布按 rest 尺寸放宽包围盒；
//    每帧约 substep × (颜色数 + 2) + 3 次派发（L_ClothDemo 四块 48² 的布每帧 492 次、GPU 1.25 ms）；每块布每帧自己一张图，
//    并进少数几个 RDG pass 以后渲染线程建图仍要 0.47 ms（逐次派发的参数绑定 + 每张图的固定开销）；定点累加器的比例与上限在 CSClothLayout.ush。
//  - 结果逐位不变、少做事的开关（ClothSplit.FrameSavingsMatch / SplitActorSavingsMatch 两边逐粒子比；0 = 原来的做法）。
//    GPU：r.CSCloth.FuseAnchors（绳并进预测）、PrepareRest（开着胀缩时有效原长每帧算一次）、SkipDeadLambdas（Iterations = 1 不写 λ）、
//    SkipBrokenGlue（胶全断后不派发胶）、CollapseFollow（全局跟随帧只派发一次 Predict）、SkipHidden（画这张网格的渲染组件全藏着时
//    不交 GPU，时钟照走）。CPU：MergePasses（渲染线程：相邻不冲突的派发并进一个 RDG pass、view 每帧一份）、AnchorBoundsTable（游戏线程：
//    锚点包围盒抽样读紧凑表、骨骼不变时沿用）、PreDrivePose（ACSClothSplitActor：动画时间在 Body 自己 tick 之前定，不再同步重求姿势）。
//    r.CSCloth.ABTestPeriod N 让值为 1 的开关每 N 帧整体翻一次（0 恒关、2 恒开；交错 A/B，Scripts/RunClothABCapture.ps1）；计时看
//    `stat CSCloth`、`stat gpu` 的 CSCloth、csvprofile 的 CSCloth/*（含 RecordFrame / ExecuteGraph / SplitDrivePose / StepSkinBones 细分）。
//    实测见 Docs/HoudiniFallSplit_Port.md「性能」。
//  - 测试 PCGPlugins.ComputeShaderGenerator.ClothSim.* / ClothSplit.*（真 RHI，-NullRHI 下 compute shader 不存在）；
//    真编辑器检查 Scripts/RunClothEditorModeCheck.ps1。
// -----------------------------------------------------------------------------

#include "CoreMinimal.h"
#include "CSClothSim.generated.h"

class AActor;
struct FCSGpuMeshCPUData;

COMPUTESHADERGENERATOR_API DECLARE_LOG_CATEGORY_EXTERN(LogCSCloth, Log, All);

// -----------------------------------------------------------------------------
// GPU 布料：XPBD 常驻算子逐帧驱动 UCSMesh 形变（CSClothSim.h）。
//
// 本头文件是与 RHI 无关的那一半：编辑面板上的数据类型，以及 setup 的 CPU 半程（焊接 → 粒子表 →
// 约束 → 质量 / 钉点 / tether）。运行期的 GPU 状态与 pass 在 Private/CSClothSimRender.h，
// 宿主是 UCSClothSimComponent（CSClothSimComponent.h）。拆开的理由是测试：拓扑与约束的正确性
// 不需要 GPU 就能断言，而 GPU 测试必须真 RHI（-NullRHI 下本插件的 compute shader 不存在）。
// -----------------------------------------------------------------------------

/** 解析碰撞体的形状（D4 的 analytic 层）。 */
UENUM(BlueprintType)
enum class ECSClothColliderType : uint8
{
	Sphere,
	Capsule,
	/** 无限大半空间：Center 是平面上一点，Axis 是朝外的法线，布料被推回法线一侧。 */
	Plane,
};

/**
 * 一个解析碰撞体。每帧在游戏线程按 FollowActor 的当前变换解析成 sim 空间形状上传，
 * substep 之间在上一帧与本帧之间插值 —— 快速移动的碰撞体因此不会一帧之内整个穿过布料。
 */
USTRUCT(BlueprintType)
struct COMPUTESHADERGENERATOR_API FCSClothCollider
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth")
	ECSClothColliderType Type = ECSClothColliderType::Sphere;

	/** 球心 / 胶囊中点 / 平面上一点。FollowActor 为空时是世界坐标，否则是它的局部坐标。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth")
	FVector Center = FVector::ZeroVector;

	/** 胶囊的轴向 / 平面的朝外法线（与 Center 同一空间，内部会单位化）。球不用它。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth")
	FVector Axis = FVector::UpVector;

	/** 球 / 胶囊半径（cm）。会按 FollowActor 的最大缩放分量放大。平面不用它。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth", meta = (ClampMin = "0.0"))
	float Radius = 50.0f;

	/** 胶囊：两端球心之间距离的一半（cm）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth", meta = (ClampMin = "0.0"))
	float HalfHeight = 50.0f;

	/** 形状跟着这个 actor 走（编辑器里拖它，布料当场响应）。为空 = 世界空间里固定不动。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth")
	TObjectPtr<AActor> FollowActor = nullptr;
};

/**
 * 钉盒：落在盒内的粒子 InvMass = 0，按运动学跟随。
 *
 * 盒子写在**宿主 actor 的局部空间**里（布料是在那里摆的，世界盒子拖一下 actor 就对不上了）。
 * 钉住的粒子跟谁走由 AttachActor 决定：空 = 宿主 actor 自己（旗杆随 actor 动，旗面自由摆）；
 * 否则跟这个 actor 自 setup 以来的相对运动（两个人各攥一角的那种）。
 */
USTRUCT(BlueprintType)
struct COMPUTESHADERGENERATOR_API FCSClothPinBox
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth")
	FBox Box = FBox(FVector(-10.0), FVector(10.0));

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth")
	TObjectPtr<AActor> AttachActor = nullptr;
};

/** 约束怎么解。 */
UENUM(BlueprintType)
enum class ECSClothConstraintSolver : uint8
{
	/** 上色的 Gauss-Seidel：同色约束不共享粒子，一种颜色一次派发、按顺序解。收敛好，派发次数 = 颜色数 × substep。 */
	ColoredGaussSeidel,
	/** 全部约束一次并行：修正原子累加、每个粒子取平均。每次迭代只两次派发，但收敛慢得多，布更软、更容易被拉长。 */
	Jacobi,
};

/** 收回段先拽条带的哪一端（值与 CSClothLayout.ush 的 CS_CLOTH_TOW_* 一致）。 */
UENUM(BlueprintType)
enum class ECSClothReturnTowEnd : uint8
{
	/** 旋流上游的那一端：尾巴顺着旋流甩在后面，绕身体卷成螺旋。 */
	SwirlUpstream = 0,
	/** 外端（切成两截时是原来条带的两头）。 */
	OuterEnd = 1,
	/** 另一端：切成两截时是切口，两截从断开的地方先被拽回去。 */
	Cut = 2,
};

/** 每一块收回进度的形状（值与 CSClothLayout.ush 的 CS_CLOTH_EASE_* 一致）。 */
UENUM(BlueprintType)
enum class ECSClothReturnEase : uint8
{
	/** smoothstep：起步和到家都缓，中段最快 —— 收得慢的块要到全局进度过半才最快。 */
	SmoothStep = 0,
	/** 1 − (1 − x)³：一开始就最快，越近家越慢、到家时速度为 0。起步的那一下要靠收回曲线自己从 0 斜率起（否则每块一帧起速）。 */
	EaseOut = 1,
	/** 不过形状：收回曲线（× 这一块的快慢倍数）本身就是进度。曲线已经是想要的形状时用（RunSplit 照搬 Houdini 那条先慢后快的通道）。 */
	Linear = 2,
};

/** 顶点色钉点（P1）：哪个通道当钉点遮罩。 */
UENUM(BlueprintType)
enum class ECSClothPinColorChannel : uint8
{
	None,
	Red,
	Green,
	Blue,
	Alpha,
};

// -----------------------------------------------------------------------------
// setup 的 CPU 半程（D5 第 2~4 步）
// -----------------------------------------------------------------------------

/**
 * 每渲染顶点的外部绑定（可选）：宿主在 setup 前交给组件，setup 按焊接结果归到粒子上（每粒子取它焊接簇里第一个顶点的值）。
 *
 * 带状分块（CSClothBandSplit.h）的产物走这里：切口两侧的顶点位置相同，不带焊接键就会被焊回一块；锚点与场方向
 * 是 AnimationFallSplit 的模拟要的逐点数据（CSClothBandSplit.h）。非空的数组长度必须等于渲染顶点数，
 * 否则整份绑定作废（写日志，按没有绑定 setup）。
 */
struct COMPUTESHADERGENERATOR_API FCSClothVertexBinding
{
	/** 焊接键：只有键相同（且位置在容差内）的渲染顶点才并成一个粒子。空 = 不限制。 */
	TArray<uint32> WeldKeys;

	/**
	 * 锚点 = 宿主每帧交来的源位置（UCSClothSimComponent::SetAnchorSourcePositions）里至多 3 个点的加权和：
	 * 下标（INDEX_NONE = 不用这一项）与权重。宿主不交源位置时，锚点按宿主 actor 的刚体运动跟着 rest 位置走。
	 * 空 = 整块布没有锚点。
	 */
	TArray<FIntVector> AnchorSources;
	TArray<FVector3f> AnchorWeights;

	/** (High, RandomU, ReleaseSign, 0)：归一化高度 [0, 1]、[0, 1) 的随机数（在绳长区间里挑长度）、放开时速度的正负号。 */
	TArray<FVector4f> AnchorParams;

	/** 场的方向（单位向量，世界空间、setup 时刻）。带状分块给的是「沿条带」的旋流方向。空 = 没有场。 */
	TArray<FVector3f> SwirlDirs;

	/**
	 * 沿条带的坐标，打包成 ±(1 + S)：S ∈ [0, 1] 是这一段条带上从「外端」到另一端的位置（切成两截时另一端是切口），
	 * 正号 = 旋流从外端流向另一端（外端在上游）。收回时按它决定先拽哪一端（组件的 ReturnTowEnd / ReturnTowDelay）。
	 * 空 = 没有条带坐标，整段一起收。
	 */
	TArray<float> StripCoords;

	/**
	 * 胶：渲染顶点对（不是逐顶点数组，不受长度规则约束）。每对的两个顶点焊接键不同、各成粒子，setup 在它们之间
	 * 加一条长度 0 的胶约束，放开后到断开时刻（组件的 GlueBreakTimeRange）就松开 —— 条带由此断成两截。
	 */
	TArray<FIntPoint> GluePairs;

	/**
	 * 与 GluePairs 一一对应：1 = 这一对在放开后 GlueRingOpenTime 就断（闭合的圈上挑出来的那条切口，圈从这里先开口），
	 * 0 = 按 GlueBreakTimeRange 断。空 = 全部按 GlueBreakTimeRange。
	 */
	TArray<uint8> GlueEarly;

	bool HasAnchors() const { return AnchorParams.Num() > 0; }
};

struct COMPUTESHADERGENERATOR_API FCSClothSetupOptions
{
	/** 焊接容差（cm）：相距在它以内的渲染顶点并成一个粒子。UV 缝 / 硬边两侧的副本逐位相等，
	 *  默认值只为吃掉浮点噪声；调大会把本来分开的两片布缝到一起。 */
	float WeldTolerance = 0.01f;

	/** 面密度 kg/m²。质量按相邻三角面积的 1/3 归到粒子上（棉布约 0.15~0.3）。 */
	float ArealDensity = 0.2f;

	/** sim 空间原点（世界坐标）。粒子位置一律存成相对它的偏移：大世界坐标下 float 的分辨率
	 *  会吃进约束的边长里（1e5 cm 处 ulp ≈ 0.008 cm，对 2 cm 的边是 0.4% 的抖动）。 */
	FVector SimOrigin = FVector::ZeroVector;

	/** 已解析到世界空间的钉盒。Group 是钉组号，0 = 宿主 actor。 */
	struct FPinBox
	{
		FBox WorldBox = FBox(ForceInit);
		uint32 Group = 0;
	};
	TArray<FPinBox> PinBoxes;

	/** 顶点色钉点：该通道 ≥ PinColorThreshold 的渲染顶点所在的粒子钉到组 0。 */
	ECSClothPinColorChannel PinColorChannel = ECSClothPinColorChannel::None;
	float PinColorThreshold = 0.5f;

	/** 钉组总数（≥ 1）。BuildFromSnapshot 按它确定每组统计量的长度。 */
	int32 NumPinGroups = 1;

	/** 长程 tether（long range attachment）：每个能沿网格连到钉点的自由粒子一条，
	 *  上限 = 到最近钉点的测地距离 × TetherScale。抗下垂的廉价手段，只在拉长时起作用。 */
	bool bBuildTethers = true;
	float TetherScale = 1.02f;

	/** 每渲染顶点的外部绑定，见 FCSClothVertexBinding。nullptr = 没有。 */
	const FCSClothVertexBinding* Binding = nullptr;
};

/**
 * 建好的拓扑与约束，即将原样上传的那份（D1 的约束域与映射域）。
 *
 * 约束统一成一种记录：uint4 (A, B, asuint(RestLength), Type)，三类都是距离约束。存放顺序是**颜色序**
 * （见 ColorRanges），不是类型序 —— 按类型筛请看 .W。
 */
struct COMPUTESHADERGENERATOR_API FCSClothSetupData
{
	int32 NumParticles = 0;
	int32 NumRenderVertices = 0;

	/** 每粒子 sim 空间 rest 位置，w = InvMass（0 = 钉住）。 */
	TArray<FVector4f> RestPositions;

	/** 每粒子钉组号；CS_CLOTH_FREE_PARTICLE = 自由。 */
	TArray<uint32> PinGroups;

	/** 每渲染顶点 → 粒子（D1 的 CornerToParticle；写回 pass 按它 scatter）。 */
	TArray<uint32> CornerToParticle;

	/** 每三角 3 个粒子号。焊接后退化的三角、以及与前面某个三角同一组粒子的重复三角（双面网格的
	 *  背面）已剔除：背面若参与法线累加，正反两面的面法线正好互相抵消，粒子法线归零。 */
	TArray<uint32> TriangleParticles;

	/** (A, B, asuint(RestLength), Type)，按颜色连续存放。 */
	TArray<FUintVector4> Constraints;
	int32 NumStretch = 0;
	int32 NumBend = 0;
	/** 胶约束数（绑定的 GluePairs 去重后），存放在弯曲之后、tether 之前，自成一组颜色、最后求解。 */
	int32 NumGlue = 0;
	int32 NumTether = 0;

	/**
	 * 胶的颜色在 ColorRanges 里的 [GlueColorBegin, GlueColorEnd)，没有胶时两者相等。Jacobi 模式在平均求解之后
	 * 再按这几种颜色逐色解一遍胶：胶的伙伴在同一个位置，平均进去会被拉伸的修正冲淡，断开前就裂开几厘米。
	 */
	int32 GlueColorBegin = 0;
	int32 GlueColorEnd = 0;

	/**
	 * Gauss-Seidel 上色：每种颜色一段 [X = Offset, Y = Count)，按求解顺序排（拉伸 + 弯曲的颜色在前，tether 其次，胶的在最后）。
	 *
	 * 同一种颜色里的约束两两不共享可动粒子，一次派发内每条约束直接改写两端位置，没有竞争。计划 D3 原先选的是
	 * Jacobi + 定点原子累加（上色列在 P4），2026-10-26 实测不过 P0 的验收：每个粒子的修正要除以挂在它身上的
	 * 约束数（拉伸 6 + 弯曲 6 + tether 1），拉伸一个 substep 只修回约 1/9，21² 的悬挂布最大边长误差 12.8%、
	 * 181² 的超过 100%。上色后的实测见 CSClothSim.h 的「实施状态」（21² 布最大 3.25%）。
	 */
	TArray<FIntPoint> ColorRanges;

	/** 每钉组：组内钉住粒子的 rest 包围盒（sim 空间），以及挂在这一组上的自由粒子离它最远能到多远（cm）。
	 *  包围盒 = 各组「钉住部分 × 当前组变换，再外扩 Reach」的并 —— 布料再怎么摆也出不了这个范围。 */
	TArray<FBox3f> PinGroupRestBounds;
	TArray<float> PinGroupReach;

	/** 连不到任何钉点的粒子（整片自由落体的布，或与钉点不连通的碎片）的 rest 包围盒。 */
	FBox3f UnanchoredRestBounds = FBox3f(ForceInit);

	FBox3f RestBounds = FBox3f(ForceInit);
	double TotalMassKg = 0.0;
	int32 NumPinned = 0;

	/**
	 * 锚点与场（只有带锚点的绑定才填，否则全空、GPU 侧只建占位 buffer）。每粒子：
	 * AnchorParams = (High, RandomU, ReleaseSign, 有锚点 ? 1 + 所在那一块的随机数 [0, 1) : 0)；FieldDirs = (场方向, 条带坐标)，
	 * 场方向是 sim 空间单位向量（没有场时为零），条带坐标即 FCSClothVertexBinding::StripCoords 的 ±(1 + S)（没有时为 0）；
	 * AnchorSources / AnchorWeights 只在 CPU 上用（组件每帧按它们把源位置收成每粒子的锚点）。
	 */
	TArray<FVector4f> AnchorParams;
	TArray<FVector4f> FieldDirs;

	/** 场绕竖轴（Z）的转向：rest 场方向在「绕粒子质心竖轴的切向」上的投影之和的正负（+1 = 从上往下看逆时针）。收回段的旋涡沿用它。 */
	float VortexSense = 1.0f;
	TArray<FIntVector> AnchorSources;
	TArray<FVector3f> AnchorWeights;
	/**
	 * 剥落时块内的先后（CSClothPeel.ush）：每粒子在所在那一块（三角 / 胶连通的粒子）里沿长轴离先松开那端多远 [0, 1]。长轴取块里
	 * 相距最远的两点（从质心找最远点 A、再找离 A 最远的 B）；哪一端先松开按块号哈希挑。不带锚点的粒子为 0。有锚点时逐粒子。
	 */
	TArray<float> PeelCoords;
	int32 NumAnchored = 0;

	bool HasAnchors() const { return NumAnchored > 0 && AnchorParams.Num() == NumParticles; }

	bool IsValid() const { return NumParticles > 0 && TriangleParticles.Num() >= 3; }

	/** 上传后常驻的显存（字节），供预算预检。与 CSClothSimRender.cpp 的分配式同步。 */
	int64 GetGpuBytes() const;
};

namespace CSClothSetup
{
	/**
	 * 从回读快照建粒子、约束与映射。快照必须是逐顶点属性（UCSMesh::ReadbackMeshSync 的产出，
	 * SourceSpace = World）；逐角点快照被拒。失败返回 false 并写日志，OutData 不可用。
	 */
	COMPUTESHADERGENERATOR_API bool BuildFromSnapshot(
		const FCSGpuMeshCPUData& Snapshot, const FCSClothSetupOptions& Options, FCSClothSetupData& OutData);

	/**
	 * 位置焊接（网格哈希，格宽 = 容差，查 27 个邻格）：相距在 Tolerance 以内、且焊接键相同（Keys 为 nullptr 则不看键）
	 * 的顶点并成一簇。OutCornerToParticle：每顶点 → 簇号；OutParticleSource：每簇取哪个顶点的位置。setup 与带状分块共用。
	 */
	COMPUTESHADERGENERATOR_API void WeldPositions(const TArray<FVector3f>& Positions, float Tolerance, const TArray<uint32>* Keys,
		TArray<uint32>& OutCornerToParticle, TArray<int32>& OutParticleSource);

	/**
	 * 一块规则网格布（XY 平面、法线 +Z、中心在原点，再整体乘 Transform），写成可以直接
	 * UCSMeshOps::CopyFromMeshSnapshot 上传的快照。程序化布料与测试共用。
	 *
	 * bDoubleSided 追加一份翻转绕序、法线朝 −Z 的背面：引擎默认材质是单面的，没有背面的布从背后看是透明的。
	 * 背面与正面焊到同一批粒子上，setup 会把它们从约束与法线累加里剔掉（见 TriangleParticles）。
	 */
	COMPUTESHADERGENERATOR_API void BuildGridSnapshot(
		const FVector2D& Size, const FIntPoint& Quads, const FTransform& Transform, bool bDoubleSided,
		FCSGpuMeshCPUData& OutSnapshot);
}
