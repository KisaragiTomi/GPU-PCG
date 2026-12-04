#pragma once

#include "CoreMinimal.h"
#include "CSClothSim.h"
#include "ProfilingDebugging/CsvProfiler.h"
#include "RenderGraphResources.h"
#include "Stats/Stats.h"

#include <atomic>

class FRHIGPUBufferReadback;
class FSceneInterface;
class FTextureRenderTargetResource;
struct FCSMeshResident;

// -----------------------------------------------------------------------------
// 计时：`stat CSCloth`（游戏线程 / 渲染线程的耗时与每帧派发数）、csvprofile 的 CSCloth 类，GPU 侧是 `stat gpu` 里的 "CS Cloth"
// （DECLARE_GPU_STAT 在 CSClothSimRender.cpp）。逐 pass 仍看 ProfileGPU（每个 pass 都有 RDG 事件名）。
// -----------------------------------------------------------------------------
DECLARE_STATS_GROUP(TEXT("CS Cloth"), STATGROUP_CSCloth, STATCAT_Advanced);
DECLARE_CYCLE_STAT_EXTERN(TEXT("Component StepSimulation (GT)"), STAT_CSCloth_StepSimulation, STATGROUP_CSCloth, );
DECLARE_CYCLE_STAT_EXTERN(TEXT("Split actor Tick (GT)"), STAT_CSCloth_SplitActorTick, STATGROUP_CSCloth, );
DECLARE_CYCLE_STAT_EXTERN(TEXT("SimulateFrame graph (RT)"), STAT_CSCloth_SimulateFrame, STATGROUP_CSCloth, );
DECLARE_DWORD_COUNTER_STAT_EXTERN(TEXT("Compute dispatches"), STAT_CSCloth_Dispatches, STATGROUP_CSCloth, );
DECLARE_DWORD_COUNTER_STAT_EXTERN(TEXT("Frames skipped (hidden)"), STAT_CSCloth_HiddenSkips, STATGROUP_CSCloth, );
CSV_DECLARE_CATEGORY_EXTERN(CSCloth);

/**
 * 布料的 GPU 状态（D1 的 FCSClothState）：组件自持的一套 pooled buffer，**不进 UCSMesh 的流集合**。
 *
 * 不做成 AuxVertex 流挂进网格的理由见计划 D1：粒子数 ≠ 渲染顶点数，速度 buffer 不该被
 * CopyToStaticMesh 看见；网格保持「任何算子可跑」，布料侧靠 Generation 检测失配停摆。
 *
 * 线程：buffer 引用在 setup 的渲染命令里写、之后只在渲染线程读；尺寸在构造时定死。
 * 回读对象只能在渲染线程碰（Lock 走 immediate command list），所以最后一份引用必须在渲染线程放掉 ——
 * 组件的释放路径把引用交给一条渲染命令，见 UCSClothSimComponent::ReleaseSimulation。
 */
struct FCSClothGpuState
{
	uint32 NumParticles = 0;
	uint32 NumConstraints = 0;
	uint32 NumTriangles = 0;
	uint32 NumRenderVertices = 0;
	uint32 NumPinGroups = 1;

	TRefCountPtr<FRDGPooledBuffer> Positions;
	TRefCountPtr<FRDGPooledBuffer> PrevPositions;
	TRefCountPtr<FRDGPooledBuffer> RestPositions;
	TRefCountPtr<FRDGPooledBuffer> PinGroups;
	TRefCountPtr<FRDGPooledBuffer> NormalAccum;
	TRefCountPtr<FRDGPooledBuffer> ParticleNormals;
	TRefCountPtr<FRDGPooledBuffer> RestNormals;
	TRefCountPtr<FRDGPooledBuffer> Constraints;
	TRefCountPtr<FRDGPooledBuffer> Lambdas;
	/** 每条约束在圈开口那一刻被拉到原长的几倍（RingOpenStretchKeep > 0 时由求解 pass 记一次），0 = 还没记；setup 与重置时清零。 */
	TRefCountPtr<FRDGPooledBuffer> RestCapture;
	/** Jacobi 的位移累加器：4 int / 粒子（定点 xyz + 约束数），两次使用之间恒为零。 */
	TRefCountPtr<FRDGPooledBuffer> DeltaAccum;
	/** 这一帧的有效原长（1 float / 约束，PrepareRestCS 每帧写一次，r.CSCloth.PrepareRest）。没有锚点时不会胀缩，是 1 个元素的占位。 */
	TRefCountPtr<FRDGPooledBuffer> PreparedRest;
	TRefCountPtr<FRDGPooledBuffer> TriangleParticles;
	TRefCountPtr<FRDGPooledBuffer> CornerToParticle;
	TRefCountPtr<FRDGPooledBuffer> RestTangents;
	TRefCountPtr<FRDGPooledBuffer> Status;

	/** 锚点与场（CSClothBandSplit.h）：没有锚点时是 1 个元素的占位，shader 靠 bAnchors = 0 不去读。 */
	TRefCountPtr<FRDGPooledBuffer> AnchorParams;
	TRefCountPtr<FRDGPooledBuffer> FieldDirs;
	TRefCountPtr<FRDGPooledBuffer> AnchorTargets;
	TRefCountPtr<FRDGPooledBuffer> PrevAnchorTargets;
	/** 剥落的块内先后（1 float / 粒子，FCSClothSetupData::PeelCoords）与锚点处身体的法线（float4 / 粒子，GPU 蒙皮锚点时 SkinAnchorsCS 写）。
	 *  没有锚点时都是 1 个元素的占位。 */
	TRefCountPtr<FRDGPooledBuffer> PeelCoords;
	TRefCountPtr<FRDGPooledBuffer> AnchorNormals;
	/** 收回段回到过身上的粒子（1 uint / 粒子，ArrivalMaskCS 写、PredictCS 读：从此钉在锚点上到剥落）。没有锚点时 1 个元素的占位。 */
	TRefCountPtr<FRDGPooledBuffer> ArrivalLatch;
	bool bHasAnchors = false;
	/** 每个自由粒子都挂着锚点（带状分块的产物都是）：全局跟随帧里没有谁要积分，整帧可以收拢成一次 Predict（r.CSCloth.CollapseFollow）。 */
	bool bAllFreeAnchored = false;

	/**
	 * GPU 蒙皮锚点（UCSClothSimComponent::SetAnchorSkinning）：骨骼网格 LOD 0 的 rest 顶点、逐顶点骨骼影响、每粒子的三个源顶点
	 * 与权重。第一次交（FCSClothFrameParams::SkinUpload）时建，之后每帧只传骨骼矩阵。没交过时为空。
	 */
	TRefCountPtr<FRDGPooledBuffer> SkinPositions;
	/** rest 顶点法线（交了才有，剥落前的鼓起要锚点处的法线时用）。 */
	TRefCountPtr<FRDGPooledBuffer> SkinNormals;
	TRefCountPtr<FRDGPooledBuffer> SkinInfluences;
	TRefCountPtr<FRDGPooledBuffer> AnchorSkinSources;
	TRefCountPtr<FRDGPooledBuffer> AnchorSkinWeights;
	uint32 SkinVertices = 0;
	uint32 SkinInfluencesPerVertex = 0;

	/**
	 * GPU 流体（UCSClothSimComponent::bFluidField）：每层两张速度（xyz cm/s + 密度）来回倒、一张压力（下一帧的初值）。
	 * FluidCurrent 是本帧末速度在哪一张；格数变了或要求重置时重建并清零。渲染线程独占。
	 */
	TRefCountPtr<FRDGPooledBuffer> FluidVelocity[2][2];
	TRefCountPtr<FRDGPooledBuffer> FluidPressure[2];
	int32 FluidCurrent[2] = { 0, 0 };
	FIntVector FluidDims = FIntVector::ZeroValue;
	bool FluidLayerValid[2] = { false, false };

	bool IsInitialized() const { return Positions.IsValid() && Status.IsValid(); }

	// --- 渲染线程独占 ---------------------------------------------------------------

	/** 每种颜色在 Constraints 里的 [Offset, Count)，按求解顺序（FCSClothSetupData::ColorRanges 的拷贝）。 */
	TArray<FIntPoint> ColorRanges;

	/** 胶的颜色在 ColorRanges 里的 [Begin, End)（FCSClothSetupData::GlueColorBegin/End 的拷贝），Jacobi 模式另解一遍。 */
	int32 GlueColorBegin = 0;
	int32 GlueColorEnd = 0;

	/** 上一个 substep 的步长：帧长变化时速度 = 位移 / 上一步的步长。0 = 还没跑过。 */
	float LastSubstepDt = 0.0f;

	/** 状态 buffer 的非阻塞回读，在途时为非空。 */
	FRHIGPUBufferReadback* StatusReadback = nullptr;

	// --- 跨线程读数（渲染线程写、游戏线程读）------------------------------------------

	/** 最近一次落地的回读里，写回时遇到的非有限粒子数。> 0 就是炸了。 */
	std::atomic<uint32> NonFiniteParticles{ 0 };

	/**
	 * 最近一次落地的回读里数到位的那一帧（FCSClothFrameParams::ArrivalDistance > 0 时）：带锚点的渲染顶点数、其中离锚点不到
	 * ArrivalDistance 的。没数过时都是 0。写的一方先存到位数、再 release 存总数。
	 */
	std::atomic<uint32> AnchoredCorners{ 0 };
	std::atomic<uint32> ArrivedCorners{ 0 };

	/**
	 * 同一份回读里抽样的带锚点渲染顶点离锚点的偏移：样本数与 xyz 之和（定点，× CS_CLOTH_OFFSET_SCALE）。写的一方先存三个和、再 release
	 * 存样本数（读的一方先 acquire 读样本数）。没数过时都是 0。
	 */
	std::atomic<uint32> OffsetSamples{ 0 };
	std::atomic<int32> OffsetSumX{ 0 };
	std::atomic<int32> OffsetSumY{ 0 };
	std::atomic<int32> OffsetSumZ{ 0 };

	/** 渲染线程上实际跑完的帧数（含被拒之外的所有帧），测试用它确认命令确实执行过。 */
	std::atomic<uint32> FramesSimulated{ 0 };

	/** 最近一帧模拟录了多少次 compute 派发（不含拷贝 / 清零），测试用它确认省派发的几条路确实走到了。 */
	std::atomic<uint32> LastFrameDispatches{ 0 };

	~FCSClothGpuState();
};

using FCSClothGpuStateRef = TSharedPtr<FCSClothGpuState, ESPMode::ThreadSafe>;

/** 一帧的全部参数：游戏线程打包好、按值进渲染命令。 */
/** GPU 蒙皮锚点要一次传上去的数据（UCSClothSimComponent::SetAnchorSkinning）。 */
struct FCSClothAnchorSkinUpload
{
	/** 骨骼网格 LOD 0 的 rest 顶点（参考姿态，组件空间之前）。 */
	TArray<FVector4f> Positions;
	/** 同样多的 rest 顶点法线（TangentZ）；空 = 没有（锚点处没有法线，剥落前不鼓）。 */
	TArray<FVector4f> Normals;
	/** InfluencesPerVertex 个 / 顶点：网格骨骼号 | 原始权重（0–65535）<< 16，0 = 空位。 */
	TArray<uint32> Influences;
	uint32 InfluencesPerVertex = 0;
	/** 每粒子三个源顶点号（绑定里的 AnchorSources，没有的源是 0xFFFFFFFF）与权重。 */
	TArray<FUintVector4> Sources;
	TArray<FVector4f> Weights;
};

/** 螺旋线曲线力的一帧参数（FCSClothHelixForce 换到 sim 空间；阻力按各自的步长在 shader 里换成收敛比例）。 */
struct FCSClothHelixFrame
{
	bool bEnabled = false;
	/** 竖轴与地面的交点（sim 空间）。 */
	FVector3f Base = FVector3f::ZeroVector;
	float Scale = 0.0f;
	float Follow = 1.0f;
	float Suction = 1.0f;
	float Orbit = 1.0f;
	float MaxRadius = 100.0f;
	float AirResist = 1.0f;
	float Radius = 90.3f;
	float Height = 184.0f;
	float Twist = 24.0f;
	int32 Count = 2;
	/** 相邻两条螺旋线差的角度（弧度）。 */
	float PhaseStep = 0.0f;
	float FollowRampStart = 1.0f;
	float FollowRampEnd = 0.0f;
	float OrbitRampEnd = 0.0f;
	float LengthFadeStart = 1.0f;
	/** 螺旋线收口的起点（沿线位置，1 = 不收口）、影响半径在底端的倍数。 */
	float CloseStart = 1.0f;
	float ReachAtBase = 1.0f;
};

/** 一层流体的一帧参数（FCSClothFluidLayer 按本帧的时间与步长算好）。 */
struct FCSClothFluidLayerFrame
{
	bool bActive = false;
	/** 这一层这一帧才开始（或刚重置）：先清零，bInitFromPrevious 时再拿上一层此刻的速度。 */
	bool bReset = false;
	bool bInitFromPrevious = false;
	/** 本帧把身体速度叠进去的份数（SourceScale × SourceRate × dt）。 */
	float SourceAmount = 0.0f;
	/** 扰动：加速度（cm/s²）、块大小（cm）、时间 / 脉冲长度（整数部分是第几段，小数部分是段内的位置）。 */
	float Disturbance = 0.0f;
	float DisturbanceBlock = 50.0f;
	float DisturbanceTime = 0.0f;
	bool bDisturbanceUsesDensity = false;
	/** 湍流：加速度（cm/s²）、噪声频率（1/cm）与随时间平移的相位。 */
	float Turbulence = 0.0f;
	float TurbulenceFrequency = 0.01f;
	FVector3f TurbulenceOffset = FVector3f::ZeroVector;
	bool bTurbulenceUsesDensity = false;
	/** 本帧的速度衰减倍数 exp(−Dissipation·dt)。 */
	float DissipationFactor = 1.0f;
	FCSClothHelixFrame Curve;
};

struct FCSClothFrameParams
{
	int32 Substeps = 8;
	int32 Iterations = 1;
	float SubstepDt = 1.0f / 480.0f;

	/** true = 约束用 Jacobi（全部一次 + 每粒子取平均），false = 上色的 Gauss-Seidel。 */
	bool bJacobi = false;
	float JacobiRelaxation = 1.5f;

	float DampingFactor = 1.0f;
	float MaxSpeed = 5000.0f;
	FVector3f Gravity = FVector3f(0.0f, 0.0f, -980.0f);

	bool bWind = false;
	FVector3f WindVelocity = FVector3f::ZeroVector;
	float WindTurbulence = 0.0f;
	FVector3f WindNoiseOffset = FVector3f::ZeroVector;
	float WindNoiseFrequency = 0.01f;
	float WindNormalDrag = 2.0f;
	float WindTangentialDrag = 0.1f;

	float StretchCompliance = 0.0f;
	float CompressionCompliance = 0.0f;
	float BendCompliance = 0.0f;
	float TetherCompliance = 0.0f;
	float MaxCorrection = 20.0f;

	float CollisionThickness = 1.0f;
	float Friction = 0.2f;
	/** CS_CLOTH_COLLIDER_FLOAT4S 个 float4 / 碰撞体（上一帧形状 + 本帧形状）。 */
	TArray<FVector4f> Colliders;

	/** CS_CLOTH_PIN_GROUP_FLOAT4S 个 float4 / 钉组（上一帧 3x4 + 本帧 3x4）。长度必须 = 钉组数 × 6。 */
	TArray<FVector4f> PinTransforms;

	bool bTeleport = false;
	FVector4f TeleportRows[3] = { FVector4f(1, 0, 0, 0), FVector4f(0, 1, 0, 0), FVector4f(0, 0, 1, 0) };

	/** sim 空间原点（世界坐标，float）。写回时加回去。 */
	FVector3f SimOrigin = FVector3f::ZeroVector;

	// --- 锚点、放开与场（只对带锚点的布起作用） ---------------------------------------
	/** CS_CLOTH_RELEASE_*。KICK 只作用在这一帧的第一个 substep，之后的 substep 按 FREE 走。 */
	int32 ReleaseState = 2;
	float ReleaseKick = 1.0f;
	/** 绳的刚度 > 0 才解锚点约束（Houdini：刚度 0 = 绳完全不起作用）。 */
	bool bAnchorConstraints = false;
	/** 绳当前的基础刚度（N/m）；收回段里往 AnchorReturnStiffness 走，再乘每块的倍数（都在 shader 里逐粒子算）。 */
	float AnchorStiffness = 0.0f;
	float AnchorReturnStiffness = 0.0f;
	/** 收回段的全局进度 [0, 1]：每块按自己的快慢倍数走，绳长、布的胀缩、旋流都 × (1 − 这一块的进度)。 */
	float AnchorReturn = 0.0f;
	float AnchorStrengthSpread = 1.0f;
	float AnchorReturnSpeedSpread = 1.0f;
	/** 每一块收回进度的形状（CS_CLOTH_EASE_*，见 UCSClothSimComponent::ReturnEase）。 */
	uint32 AnchorReturnEase = 0;
	/** 收回段沿条带延后的比例与先拽哪一端（CS_CLOTH_TOW_*），见 UCSClothSimComponent::ReturnTowDelay。 */
	float ReturnTowDelay = 0.0f;
	uint32 ReturnTowEnd = 0;
	/** 收回段的旋涡：竖轴过的点（sim 空间）、转向（±1）、切向速度（cm/s，0 = 不加）。 */
	FVector3f VortexCenter = FVector3f::ZeroVector;
	float VortexSense = 1.0f;
	float ReturnVortexSpeed = 0.0f;
	/** 旋涡的竖直分量（cm/s，向上为正），与切向一起按 ReturnVortexWeight / 每块的进度渐入。 */
	float ReturnVortexLift = 0.0f;
	/** 旋涡的全局强度 [0, 1]，所有粒子一起；< 0 = 每一块按自己的收回进度渐入（UCSClothSimComponent::ReturnVortexRamp）。 */
	float ReturnVortexWeight = -1.0f;
	/** 下沉场：场里竖直向下的速度（cm/s，已乘 UCSClothSimComponent::SinkRamp 的强度），0 = 不加。 */
	float SinkSpeed = 0.0f;
	/** 近约束段（UCSClothSimComponent::AnchorNearLength 等）：本帧绳长下限（cm，0 = 不加）、下限起作用时往外推的比例、
	 *  上限 = 下限的几倍（0 = 不限）、下限起作用的粒子照旧受的旋流速度（cm/s）。 */
	float AnchorNearLength = 0.0f;
	float AnchorNearPush = 0.0f;
	float AnchorNearCeiling = 0.0f;
	/** 停层的块正好落在下限那一层（短绳也往外推，UCSClothSimComponent::bAnchorNearExact）。 */
	bool bAnchorNearExact = false;
	float NearSwirlSpeed = 0.0f;
	/** 近约束段只对块随机数 < 它的块起作用（UCSClothSimComponent::AnchorNearFraction），1 = 全部。 */
	float AnchorNearFraction = 1.0f;
	/** 收回段收绳的上限（UCSClothSimComponent::ReturnReelRate / ReturnReelSpeed）：1/s 与 cm/s，都是 0 时不限。 */
	float ReturnReelRate = 0.0f;
	float ReturnReelSpeed = 0.0f;
	/** 晚到的块（UCSClothSimComponent::ReturnLateFraction）：收回时钟往前 k × ReturnLateStep 秒时的 (收回进度, 停层距离 cm, 0, 0)，
	 *  第 0 项就是本帧的 AnchorReturn / AnchorNearLength。空 = 没有晚到的块。只有锚点绳与预测（CSCloth_SolveAnchor、PredictCS）读它。 */
	TArray<FVector4f> ReturnTimeline;
	float ReturnLateStep = 0.0f;
	/** 块的晚到哈希大于它才晚到；r = (哈希 − 它) × ReturnLateInvRange，推迟 = ReturnLateMaxDelay × r^ReturnLateShape。 */
	float ReturnLateThreshold = 2.0f;
	float ReturnLateInvRange = 0.0f;
	float ReturnLateMaxDelay = 0.0f;
	float ReturnLateShape = 1.0f;
	/** 世界里静止的空气（UCSClothSimComponent::bStillWorldAir）：模拟坐标系在世界里的速度，空气跟着身体走的范围（cm），所有粒子
	 *  至少跟着走的比例（喊了收回以后渐到 1）。 */
	bool bStillWorldAir = false;
	FVector3f HostVelocity = FVector3f::ZeroVector;
	float HostCarryInner = 0.0f;
	float HostCarryOuter = 1.0f;
	float HostCarryFloor = 0.0f;
	/** 牵引（UCSClothSimComponent::LeashRange / LeashSpeed）：起点（cm）、1 / 渐强的距离（1/cm）、最大速度（cm/s，0 = 不加）。 */
	float LeashStart = 0.0f;
	float LeashInvRange = 0.0f;
	float LeashSpeed = 0.0f;
	/** 每一块的牵引距离随机平移的幅度（UCSClothSimComponent::LeashJitter，±cm）。 */
	float LeashJitter = 0.0f;
	/** 逐粒子放开的阈值（UCSClothSimComponent::ReleaseSweep）：< 0 = 全身同一刻放开。 */
	float ReleaseThreshold = -1.0f;
	/** 跑动尾流（UCSClothSimComponent::WakeGain）：2 个 float4 / 采样（轨迹点 sim 空间 + 年龄、身体速度 + 半高），空 = 不加。 */
	TArray<FVector4f> WakeSamples;
	float WakeRadius = 35.0f;
	float WakeDecay = 1.0f;
	float WakeGain = 0.0f;
	/** 收回段跟着身体走（UCSClothSimComponent::ReturnCarry）：身体此刻的速度 × ReturnCarry（cm/s），按每个粒子的收回进度叠进场。 */
	FVector3f ReturnCarryVelocity = FVector3f::ZeroVector;
	/** 场里的扰动（UCSClothSimComponent::FieldTurbulence）：旋度噪声的幅度（cm/s，0 = 不加）、频率（1/cm）与随时间平移的相位。 */
	float FieldTurbulence = 0.0f;
	float FieldNoiseFrequency = 0.02f;
	FVector3f FieldNoiseOffset = FVector3f::ZeroVector;
	/** 放开后的秒数（没放开为 0）与胶的断开时刻区间：胶约束到 lerp(Min, Max, 条带的比例) 就松开。 */
	float TimeSinceRelease = 0.0f;
	float GlueBreakMin = 1.2f;
	float GlueBreakMax = 1.8f;
	/** 闭合的圈上先断的那条切口的断开时刻（放开后的秒数）。 */
	float GlueRingOpenTime = 0.45f;
	/** 那一刻布被拉长的部分留下多少当原长 [0, 1]，0 = 不记（见 UCSClothSimComponent::RingOpenStretchKeep）。 */
	float RingOpenStretchKeep = 0.0f;
	float AnchorLengthMin = 0.0f;
	float AnchorLengthMax = 0.0f;
	float AnchorReelIn = 0.0f;
	float FieldSwirlSpeed = 0.0f;
	float FieldOutwardSpeed = 0.0f;
	/** 每 substep 往场速度收敛的比例，0 = 没有场。 */
	float FieldBlend = 0.0f;
	/** 布的边长胀缩（Houdini attribwrangle3）：倍数 = lerp(1, [Min, Max] 里的随机数, saturate(High + 1 − AnchorReelIn) × Blend)。 */
	bool bClothRestScale = false;
	float ClothRestScaleMin = 1.0f;
	float ClothRestScaleMax = 1.0f;
	float ClothRestScaleBlend = 0.0f;

	/** true = 锚点取宿主逐帧交的位置（AnchorTargets 非空时本帧更新；空时锚点停在上一次的位置）；false = rest × 宿主变换。 */
	bool bExternalAnchors = false;
	/** > 0：写回时数离本帧末的锚点不到它（cm）的带锚点顶点（UCSClothSimComponent::ArrivalDistance）；只在 bExternalAnchors 时数。 */
	float ArrivalDistance = 0.0f;

	/**
	 * 剥落（UCSClothSimComponent::StartPeel）：开始剥以来的秒数，< 0 = 没在剥。时间表见 CSClothPeel.ush：PeelPuffTime 里谁都不松开、
	 * 沿身体法线往外鼓 PeelPuffDistance（cm，噪声频率 PeelPuffNoiseFrequency 1/cm；bAnchorNormals = 要锚点法线，只有 GPU 蒙皮锚点
	 * 交了法线时有）；之后每一块在 PeelDuration 里随机挑一刻，从一端在 PeelSpreadTime 里松开到另一端。每个粒子剥落以后 PeelFadeTime 里
	 * 碎完（写进顶点色）。bPeelColors：写回时把剥落写进顶点色、还贴着的布往外挪 PeelSurfaceOffset（cm）。
	 */
	float PeelElapsed = -1.0f;
	float PeelPuffTime = 0.0f;
	float PeelPuffDistance = 0.0f;
	float PeelPuffNoiseFrequency = 0.05f;
	bool bAnchorNormals = false;
	float PeelDuration = 1.0f;
	float PeelSpreadTime = 0.0f;
	float PeelFadeTime = 1.0f;
	/** 碎得快的块（UCSClothSimComponent::PeelFastFadeFraction / PeelFastFadeScale）：按块随机挑的比例、它们碎完的时间是 PeelFadeTime 的几倍。 */
	float PeelFastFadeFraction = 0.0f;
	float PeelFastFadeScale = 1.0f;
	bool bPeelColors = false;
	float PeelSurfaceOffset = 0.0f;
	/** 剥落的布碰全局距离场：哪个场景（渲染线程按它找 CSClothGDF 缓存的那份；nullptr = 不碰）、厚度、摩擦、一次最多推多少（cm）。 */
	const FSceneInterface* GDFScene = nullptr;
	float GDFThickness = 2.0f;
	float GDFFriction = 0.3f;
	float GDFMaxPush = 20.0f;
	/**
	 * 到位遮罩（UCSClothSimComponent::bWriteArrivalMask）：渲染目标的资源（R8，可 UAV；渲染线程上取它的 RHI 贴图，空 = 不写；组件持有
	 * 渲染目标，资源的释放排在这一帧的渲染命令之后）、要不要先清零、这一帧写不写、体素 0 的最小角（骨骼网格参考姿态空间，cm）、
	 * 1 / 体素边长、体素数、2D 图一行放几片 Z 切片。
	 */
	FTextureRenderTargetResource* ArrivalMaskResource = nullptr;
	bool bClearArrivalMask = false;
	bool bWriteArrivalMask = false;
	FVector3f ArrivalMaskOrigin = FVector3f::ZeroVector;
	float ArrivalMaskInvVoxel = 0.5f;
	FIntVector ArrivalMaskDims = FIntVector::ZeroValue;
	int32 ArrivalMaskCols = 0;
	/** 本帧末每粒子的锚点（sim 空间）。长度必须 = 粒子数，否则本帧不更新。 */
	TArray<FVector4f> AnchorTargets;

	/** GPU 蒙皮锚点的一次性上传（setup 之后第一帧，或刚交了新的蒙皮数据）：非空时渲染线程建 FCSClothGpuState 的 Skin* buffer。 */
	TSharedPtr<const FCSClothAnchorSkinUpload, ESPMode::ThreadSafe> SkinUpload;
	/** true = 本帧在 GPU 上蒙皮锚点（代替 AnchorTargets 的上传）。SkinBones 是每根骨骼 3 行（RefToLocal 的转置 3×4），
	 *  AnchorToSim 是骨骼网格组件空间 → sim 空间的 3 行。 */
	bool bSkinAnchors = false;
	TArray<FVector4f> SkinBones;
	FVector4f AnchorToSim[3] = { FVector4f(1, 0, 0, 0), FVector4f(0, 1, 0, 0), FVector4f(0, 0, 1, 0) };

	// --- GPU 流体（UCSClothSimComponent::bFluidField） -------------------------------------
	/** 这一帧算流体（帧首、锚点更新之后、第一个 substep 之前）；bFluidField 时 Predict 采样它代替程序化的场。 */
	bool bFluid = false;
	bool bFluidField = false;
	/** 域或格数变了、或刚重置：全部层清零重来。 */
	bool bFluidReset = false;
	FIntVector FluidDims = FIntVector::ZeroValue;
	/** 格子的最小角（sim 空间）与体素边长（cm）。 */
	FVector3f FluidOrigin = FVector3f::ZeroVector;
	float FluidVoxel = 10.0f;
	/** 域这一帧挪了几格（UCSClothSimComponent::bFluidDomainFollow）：上一帧的速度与压力错开这么多格读，出界的是静止的空气。 */
	FIntVector FluidShift = FIntVector::ZeroValue;
	/** 锚点速度撒进流体时竖直分量的倍数（UCSClothSimComponent::FluidSourceVerticalScale）。 */
	float FluidSourceVerticalScale = 1.0f;
	/** 这一帧的时长（s），流体每帧走一步。 */
	float FluidDt = 0.0f;
	int32 FluidIterations = 40;
	FCSClothFluidLayerFrame FluidLayers[2];
	/** 直接推粒子的螺旋线曲线力（bFluidField 时）。 */
	FCSClothHelixFrame ParticleCurve;
};

namespace CSClothRender
{
	/**
	 * 一个「结果不变、少做事」的开关此刻开不开：r.CSCloth.ABTestPeriod > 0 时全部开关按帧号整体交替（交错 A/B），否则看它自己的值。
	 * 游戏线程与渲染线程都能调，对同一帧给出同一个答案。
	 */
	bool SavingsOn(int32 SwitchValue);
	bool IsABTestActive();

	/**
	 * setup 的 GPU 半程：建全部 pooled buffer 并上传 CPU 建好的数据，从网格的切线流原样拷一份
	 * rest 切线基，再用运行期同一套法线 pass 算出 rest 粒子法线 —— 同一套 pass、同一组输入、
	 * 整数原子累加与顺序无关，所以 rest 姿态下写回的旋转严格是恒等。渲染线程。
	 */
	void InitState_RenderThread(FRHICommandListImmediate& RHICmdList, FCSClothGpuState& State,
		const FCSClothSetupData& Data, FCSMeshResident& Resident);

	/** 一帧：自建一张图跑完全部 substep，图尾借 FCSMeshRenderThreadEdit 写回网格流，执行。渲染线程。 */
	void SimulateFrame_RenderThread(FRHICommandListImmediate& RHICmdList, FCSClothGpuState& State,
		const FCSClothFrameParams& Params, FCSMeshResident& Resident);

	/** 把粒子摆到给定位置（sim 空间，w = InvMass）、速度清零，并当场写回网格流。渲染线程。 */
	void ResetToPositions_RenderThread(FRHICommandListImmediate& RHICmdList, FCSClothGpuState& State,
		const TArray<FVector4f>& Positions, FCSMeshResident& Resident, const FVector3f& SimOrigin);

	/**
	 * 把粒子位置（sim 空间）读回 CPU。**测试 / 诊断专用**：游戏线程，阻塞，并计入
	 * UCSMesh::GetBlockingFlushCount。正常运行路径一次都不许走它。
	 */
	bool ReadbackParticlesSync(const FCSClothGpuStateRef& State, TArray<FVector4f>& OutPositions);

	/** 同上，读任意一个逐粒子 float4 的常驻 buffer（比粒子数短的占位 buffer 读不出来，返回 false）。 */
	bool ReadbackParticleBufferSync(const FCSClothGpuStateRef& State, TRefCountPtr<FRDGPooledBuffer> FCSClothGpuState::* Buffer,
		TArray<FVector4f>& OutValues);

	/** 同上，读锚点参数与场方向（含条带坐标）两份逐粒子数据；没有锚点时返回 false。 */
	bool ReadbackAnchorDataSync(const FCSClothGpuStateRef& State, TArray<FVector4f>& OutAnchorParams, TArray<FVector4f>& OutFieldDirs);

	/** 同上，读第 Layer 层流体此刻的格子（速度 xyz cm/s + 密度，x 最快）；这一层还没算过时返回 false。 */
	bool ReadbackFluidSync(const FCSClothGpuStateRef& State, int32 Layer, TArray<FVector4f>& OutCells, FIntVector& OutDims);
}

/**
 * 演示的暂停 / 单步（控制台命令 CSCloth.Pause、CSCloth.Step、CSCloth.PauseAt，实现在 CSClothSplitActor.cpp）。
 * 编辑器视口里一直播的演示没有 PIE 那样的暂停键：暂停时 UCSClothSimComponent 不步进（布与流体停在这一帧，照样画），
 * ACSClothSplitActor 的时间轴、Body 的动画也停；镜头照常能动。同一引擎帧里所有 actor / 组件拿到同一个答案（按 GFrameCounter 记），
 * actor 的时间轴与布料不会错开一帧。状态只在内存里，不进关卡、不进撤销。游戏线程。
 */
namespace CSClothPause
{
	/** 这一帧该不该往前走。没暂停时原样返回 true、不改步长；暂停时返回 false；单步的那一帧、等着「停在第 N 帧」的时候返回 true，
	 *  步长换成固定的 1/60 s（同录像）。 */
	bool Advance(float& InOutDeltaSeconds);

	/** 暂停系统在不在管时间（暂停中、单步、等着停在某一帧）：这时 Body 的动画不自己 tick，由 actor 按同一步长推。 */
	bool IsEngaged();

	/** 这一帧是不是 CSCloth.PauseAt 要的重播帧：所有 ACSClothSplitActor 在这一帧从头重播，谁都不往前走。 */
	bool IsReplayFrame();

	/** actor 的时间轴这一帧从 Before 走到 After（秒）以后调：越过 CSCloth.PauseAt 给的那一帧就暂停（下一引擎帧起生效）；
	 *  暂停中在视口上写出停在第几帧。 */
	void NotifyTimeline(const UObject* Owner, double Before, double After);
}
