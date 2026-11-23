#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "CSFleshSim.h"
#include "CSFleshSimComponent.generated.h"

class UCSMesh;
struct FCSFleshGpuState;

/**
 * GPU 肉块的求解宿主（Docs/GpuFleshSim_Survey.md「推荐方案」）：Bodies 里的全部肉块拼成一个全局域，
 * 肉块之间的接触就是域内的自接触，加肉块不加派发。
 *
 * SetupSync 一次性在 CPU 上建四面体网格、上色、建邻接，上传；之后每帧（TickComponent 或手动 StepSimulation）
 * 录一张 RDG 图跑完全部 substep，图尾把表面写回 OutputMesh 的常驻流。画面由绑同一个 UCSMesh 的
 * UCSMeshRenderComponent 负责（ACSFleshActor 已经接好）。正常运行路径零阻塞；回读只给测试与诊断用。
 */
UCLASS(ClassGroup = Physics, meta = (BlueprintSpawnableComponent))
class COMPUTESHADERGENERATOR_API UCSFleshSimComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	UCSFleshSimComponent();

	/** 全部肉块（形状、分辨率、位置、材料）。改了要重新 SetupSync。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh")
	TArray<FCSFleshBodySpec> Bodies;

	// --- 求解 ------------------------------------------------------------------------

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Solver")
	bool bSimulate = true;

	/** 编辑器（非 PIE）里也跑。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Solver")
	bool bSimulateInEditor = false;

	/** 每帧的 substep 数：VBD 的稳定与接触的「不穿」都靠小步长，8 是 60 fps 下的起点。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Solver", meta = (ClampMin = "1", ClampMax = "64", UIMax = "16"))
	int32 Substeps = 8;

	/** 每个 substep 的迭代数（每次迭代 = 全部颜色各一次派发）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Solver", meta = (ClampMin = "1", ClampMax = "32", UIMax = "8"))
	int32 Iterations = 2;

	/** 一帧最多推进多少秒（卡顿时不一步跨太远）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Solver", meta = (ClampMin = "0.001", ClampMax = "0.1", Units = "s"))
	float MaxFrameDt = 1.0f / 30.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Solver", meta = (Units = "CentimetersPerSecondSquared"))
	FVector Gravity = FVector(0.0, 0.0, -980.0);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Solver", AdvancedDisplay, meta = (ClampMin = "1.0", Units = "CentimetersPerSecond"))
	float MaxSpeed = 1000.0f;

	/** 颜色顺序逐次迭代前后交替（对称 Gauss-Seidel）：固定顺序会让叠在一起的肉块沿一个方向慢慢滑开。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Solver", AdvancedDisplay)
	bool bSymmetricSweeps = true;

	/** 每解完一种颜色就同步接触快照（异色接触对变成 Gauss-Seidel），每次迭代多 C 个拷贝派发。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Solver", AdvancedDisplay)
	bool bSyncSnapshotPerColor = false;

	/** 每个 substep 把每块肉的动量 / 角动量补到允许的冲量给的值，去掉没收敛的内力生出的假动量与假力矩（见 FCSFleshFrameParams::bConserveMomentum）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Solver", AdvancedDisplay)
	bool bConserveMomentum = true;

	// --- 地面 ------------------------------------------------------------------------

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Ground")
	bool bGround = true;

	/** 地面高度（世界 Z，cm）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Ground", meta = (Units = "cm"))
	float GroundHeight = 0.0f;

	/** 四面竖墙围成的箱子（以宿主为中心，XY 半宽见 WallHalfExtent），「落箱成堆」用。墙不画，要看得见自己摆网格。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Ground")
	bool bWalls = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Ground", meta = (EditCondition = "bWalls", ClampMin = "1.0", Units = "cm"))
	FVector2D WallHalfExtent = FVector2D(30.0, 30.0);

	/** 地面与墙的惩罚刚度（N/m）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Ground", meta = (ClampMin = "0.0"))
	float GroundStiffness = 4000.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Ground", meta = (ClampMin = "0.0", UIMax = "2.0"))
	float GroundFriction = 0.5f;

	// --- 肉体之间的接触 ----------------------------------------------------------------

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Contact")
	bool bContacts = true;

	/** 接触厚度（cm）：两块肉的表面距离小于它就开始互推。地面也用它。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Contact", meta = (ClampMin = "0.05", UIMax = "3.0", Units = "cm"))
	float ContactRadius = 0.5f;

	/** 每对接触的惩罚刚度（N/m）。太软会压得很深，太硬要更多迭代。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Contact", meta = (ClampMin = "0.0"))
	float ContactStiffness = 2000.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Contact", meta = (ClampMin = "0.0", UIMax = "2.0"))
	float Friction = 0.3f;

	/** 静摩擦到动摩擦的过渡速度（cm/s）：越小越像真的静摩擦，切向也越硬、越难收敛。地面与肉体之间共用。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Contact", AdvancedDisplay, meta = (ClampMin = "0.01", UIMax = "20.0", Units = "CentimetersPerSecond"))
	float FrictionVelocity = 1.0f;

	/** 检测半径（cm），也是宽相的格边长。孤立顶点每次检测之间最多走 BoundScale × 它，所以它限着自由飞行的速度。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Contact", AdvancedDisplay, meta = (ClampMin = "0.5", UIMax = "20.0", Units = "cm"))
	float QueryRadius = 4.0f;

	/** 位移上界 = BoundScale × 到最近的别人的图元的距离；< 0.5 时两次检测之间保证不穿。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Contact", AdvancedDisplay, meta = (ClampMin = "0.05", ClampMax = "0.49"))
	float BoundScale = 0.4f;

	/** 关掉截断（只看惩罚力能不能挡住）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Contact", AdvancedDisplay)
	bool bTruncate = true;

	/** 每几个 substep 检测一次。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Contact", AdvancedDisplay, meta = (ClampMin = "1", ClampMax = "8"))
	int32 DetectEvery = 1;

	/** 画面包围盒在 rest 包围盒外扩多少（cm）：肉块飞出这个范围会被视锥剔掉。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh", AdvancedDisplay, meta = (ClampMin = "0.0", Units = "cm"))
	float BoundsMargin = 300.0f;

	// --- 局部模拟 ----------------------------------------------------------------------
	//
	// 粒子按 rest 位置分进区域（Regions 的盒子，宿主局部空间；盒外的是区域 0「其余部分」）。睡着的区域不解，粒子摆在
	// 动画位置上、带着动画速度；醒着的区域照常解，外加一根拉回弹簧拉向动画。醒睡之间按 smootherstep 过渡，弹簧刚度
	// 随权重 w 连续变化且 w → 0 时趋于无穷，所以醒来、睡下的那一刻位置与速度都是连续的（Docs/GpuFleshSim_Impl.md「局部模拟」）。

	/** 区域（宿主局部空间，setup 时的姿态）。改了要重新 SetupSync。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Local Simulation")
	TArray<FCSFleshRegion> Regions;

	/** 开局部模拟：只解醒着的区域。关掉 = 全部醒着、没有拉回弹簧（骨头照样跟动画走）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Local Simulation")
	bool bLocalSimulation = false;

	/** 区域 0（不在任何盒子里的部分）开局时醒着吗。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Local Simulation")
	bool bRestAwake = false;

	/** 区域盒外的过渡带宽（cm）：带内的粒子按距离混合两个区域的权重。改了要重新 SetupSync。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Local Simulation", meta = (ClampMin = "0.1", UIMax = "20.0", Units = "cm"))
	float RegionBlendWidth = 4.0f;

	/** 醒来、睡下的过渡时长（秒），权重按 smootherstep 走；中途反悔从当前权重接着走。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Local Simulation", meta = (ClampMin = "0.0", UIMax = "2.0", Units = "s"))
	float WakeRampTime = 0.25f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Local Simulation", meta = (ClampMin = "0.0", UIMax = "2.0", Units = "s"))
	float SleepRampTime = 0.5f;

	/** 全醒时拉回弹簧的固有频率（Hz）：肉围着动画姿态晃的快慢。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Local Simulation", meta = (ClampMin = "0.01", UIMax = "10.0"))
	float DriveAwakeFrequency = 1.5f;

	/** 权重趋于 0 时的基准频率（Hz），实际还要除以 √w。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Local Simulation", AdvancedDisplay, meta = (ClampMin = "0.1", UIMax = "200.0"))
	float DriveSleepFrequency = 40.0f;

	/** 全醒时拉回弹簧的阻尼比（睡下的一端是 1）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Local Simulation", AdvancedDisplay, meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float DriveAwakeDampingRatio = 0.1f;

	/** 抓手胶囊进到区域盒外 AutoWakeMargin 以内就叫醒这个区域，离开 AutoSleepDelay 秒后让它睡（手动叫醒的不受影响）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Local Simulation")
	bool bAutoWakeNearGrabbers = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Local Simulation", meta = (EditCondition = "bAutoWakeNearGrabbers", ClampMin = "0.0", Units = "cm"))
	float AutoWakeMargin = 8.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Local Simulation", meta = (EditCondition = "bAutoWakeNearGrabbers", ClampMin = "0.0", Units = "s"))
	float AutoSleepDelay = 0.5f;

	// --- 抓手 --------------------------------------------------------------------------

	/** 抓手胶囊的惩罚刚度（N/m）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Grab", meta = (ClampMin = "0.0"))
	float CapsuleStiffness = 6000.0f;

	/** 抓手胶囊的摩擦系数：抓得住、提得起来靠它。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Grab", meta = (ClampMin = "0.0", UIMax = "2.0"))
	float CapsuleFriction = 0.8f;

	// --- 生命周期 ----------------------------------------------------------------------

	/** 建四面体网格、上传、建输出网格。失败（无肉块、尺寸非法、显存不够）返回 false。 */
	UFUNCTION(BlueprintCallable, Category = "CS Flesh")
	bool SetupSync();

	/** 摆回 rest 姿态与起始速度。 */
	UFUNCTION(BlueprintCallable, Category = "CS Flesh")
	bool ResetToRest();

	/** 摆到给定状态（sim 空间，逐粒子 float4，w 分别是 InvMass 与加速度比；长度必须 = 粒子数）。 */
	bool ResetToState(const TArray<FVector4f>& SimPositions, const TArray<FVector4f>& Velocities);

	/** 推进一帧（DeltaTime 按 MaxFrameDt 截断）。没 setup 或停摆时返回 false。 */
	UFUNCTION(BlueprintCallable, Category = "CS Flesh")
	bool StepSimulation(float DeltaTime);

	UFUNCTION(BlueprintCallable, Category = "CS Flesh")
	void ReleaseSimulation();

	/**
	 * 叫醒 / 让一个区域睡（按 FCSFleshRegion::Name；NAME_None = 区域 0「其余部分」）。权重按 WakeRampTime / SleepRampTime
	 * 过渡；bInstant = 一帧切完（对照用，会跳）。找不到区域返回 false。
	 */
	UFUNCTION(BlueprintCallable, Category = "CS Flesh|Local Simulation")
	bool SetRegionAwake(FName Region, bool bAwake, bool bInstant = false);

	/** 区域在上一帧帧末的醒睡权重 [0, 1]；找不到返回 −1。 */
	UFUNCTION(BlueprintPure, Category = "CS Flesh|Local Simulation")
	float GetRegionWeight(FName Region) const;

	/**
	 * 一块肉的动画：RestToCurrent 把 rest 姿态（setup 时）的世界坐标映到当前姿态。下一帧的帧末取它，帧首取上一帧的，
	 * substep 之间插值。骨头（运动学点）与睡着的粒子摆在这里，醒着的粒子被拉回弹簧拉向这里。
	 */
	UFUNCTION(BlueprintCallable, Category = "CS Flesh|Local Simulation")
	void SetBodyAnimation(int32 Body, const FTransform& RestToCurrent);

	/** 抓手：世界空间的一组胶囊，作为下一帧的帧末；帧首是上一帧交的那组（个数变了就不插值，从这一组开始）。 */
	UFUNCTION(BlueprintCallable, Category = "CS Flesh|Grab")
	void SetGrabCapsules(const TArray<FCSFleshCapsule>& Capsules);

	UFUNCTION(BlueprintPure, Category = "CS Flesh")
	UCSMesh* GetOutputMesh() const { return OutputMesh; }

	UFUNCTION(BlueprintPure, Category = "CS Flesh")
	bool IsSimulationReady() const;

	UFUNCTION(BlueprintPure, Category = "CS Flesh")
	bool IsHalted() const { return bHalted; }

	UFUNCTION(BlueprintPure, Category = "CS Flesh")
	int32 GetSimulatedFrameCount() const;

	/** setup 的 CPU 产物（rest 位置、四面体、表面 …），测试与诊断用。 */
	const FCSFleshSetupData& GetSetupData() const { return SetupData; }
	FVector GetSimOrigin() const { return SimOrigin; }

	/** 本组件下一帧会交给 GPU 的参数（FrameDt 已截断）。 */
	FCSFleshFrameParams BuildFrameParams(float FrameDt) const;

	/** 读回粒子位置 / 速度（sim 空间）。测试 / 诊断专用：阻塞。 */
	bool ReadbackPositionsSync(TArray<FVector4f>& OutSimPositions) const;
	bool ReadbackVelocitiesSync(TArray<FVector4f>& OutVelocities) const;

	/** 最近一次落地的状态回读（CS_FLESH_STATUS_* 下标）。 */
	uint32 GetStatusCount(int32 Index) const;
	/** 上一帧录进图的 pass 数。 */
	int32 GetLastFramePasses() const;
	/** 上一帧在渲染线程上录图 + 执行的耗时（毫秒，不含 GPU）。 */
	double GetLastFrameRenderThreadMs() const;

	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;
	virtual void OnComponentDestroyed(bool bDestroyingHierarchy) override;
	virtual void BeginDestroy() override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

private:
	void Halt(const FString& Reason);
	/** 区域号（0 = 其余部分）；找不到返回 INDEX_NONE。 */
	int32 FindRegion(FName Region) const;
	/** 推进一帧的醒睡权重（自动叫醒 → 目标 → smootherstep），记下帧首、帧末。 */
	void AdvanceRegionWeights(float FrameDt);
	/** 本帧用完的输入挪成下一帧的帧首。 */
	void CommitFrameInputs();

	UPROPERTY(Transient)
	TObjectPtr<UCSMesh> OutputMesh;

	TSharedPtr<FCSFleshGpuState, ESPMode::ThreadSafe> GpuState;
	FCSFleshSetupData SetupData;
	FVector SimOrigin = FVector::ZeroVector;
	/** setup 时的宿主变换（区域盒子在它的局部空间里）。 */
	FTransform SetupHostTransform = FTransform::Identity;
	uint32 ExpectedGeneration = 0;
	uint32 ExpectedAllocationGeneration = 0;
	bool bHalted = false;

	/** 每个区域（0 = 其余部分）的醒睡过渡状态。 */
	struct FRegionState
	{
		float Weight = 0.0f;         // 上一帧帧末
		float FrameStart = 0.0f;     // 本帧帧首 / 帧末（AdvanceRegionWeights 写）
		float FrameEnd = 0.0f;
		float Target = 0.0f;
		float RampFrom = 0.0f;
		float RampDuration = 0.0f;
		float RampElapsed = 0.0f;
		bool bManualAwake = false;
		bool bAutoAwake = false;
		bool bInstantNext = false;   // 下一次目标变化一帧切完
		double LastNearSeconds = -1e30;
	};
	TArray<FRegionState> RegionStates;
	double LocalSimSeconds = 0.0;

	/** 每块肉的动画：帧首（上一帧交的）与帧末（这一帧要用的）。 */
	TArray<FTransform> AnimStart;
	TArray<FTransform> AnimEnd;
	/** 抓手胶囊：帧首与帧末（世界空间）。 */
	TArray<FCSFleshCapsule> CapsulesStart;
	TArray<FCSFleshCapsule> CapsulesEnd;
};
