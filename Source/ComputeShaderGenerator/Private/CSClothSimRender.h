#pragma once

#include "CoreMinimal.h"
#include "CSClothSim.h"
#include "RenderGraphResources.h"

#include <atomic>

class FRHIGPUBufferReadback;
struct FCSMeshResident;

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
	TRefCountPtr<FRDGPooledBuffer> TriangleParticles;
	TRefCountPtr<FRDGPooledBuffer> CornerToParticle;
	TRefCountPtr<FRDGPooledBuffer> RestTangents;
	TRefCountPtr<FRDGPooledBuffer> Status;

	/** 锚点与场（CSClothBandSplit.h）：没有锚点时是 1 个元素的占位，shader 靠 bAnchors = 0 不去读。 */
	TRefCountPtr<FRDGPooledBuffer> AnchorParams;
	TRefCountPtr<FRDGPooledBuffer> FieldDirs;
	TRefCountPtr<FRDGPooledBuffer> AnchorTargets;
	TRefCountPtr<FRDGPooledBuffer> PrevAnchorTargets;
	bool bHasAnchors = false;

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

	/** 渲染线程上实际跑完的帧数（含被拒之外的所有帧），测试用它确认命令确实执行过。 */
	std::atomic<uint32> FramesSimulated{ 0 };

	~FCSClothGpuState();
};

using FCSClothGpuStateRef = TSharedPtr<FCSClothGpuState, ESPMode::ThreadSafe>;

/** 一帧的全部参数：游戏线程打包好、按值进渲染命令。 */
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
	/** 旋涡的全局强度 [0, 1]，所有粒子一起；< 0 = 每一块按自己的收回进度渐入（UCSClothSimComponent::ReturnVortexRamp）。 */
	float ReturnVortexWeight = -1.0f;
	/** 下沉场：场里竖直向下的速度（cm/s，已乘 UCSClothSimComponent::SinkRamp 的强度），0 = 不加。 */
	float SinkSpeed = 0.0f;
	/** 近约束段（UCSClothSimComponent::AnchorNearLength 等）：本帧绳长下限（cm，0 = 不加）、下限起作用时往外推的比例、
	 *  上限 = 下限的几倍（0 = 不限）、下限起作用的粒子照旧受的旋流速度（cm/s）。 */
	float AnchorNearLength = 0.0f;
	float AnchorNearPush = 0.0f;
	float AnchorNearCeiling = 0.0f;
	float NearSwirlSpeed = 0.0f;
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
	/** 本帧末每粒子的锚点（sim 空间）。长度必须 = 粒子数，否则本帧不更新。 */
	TArray<FVector4f> AnchorTargets;
};

namespace CSClothRender
{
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
}
