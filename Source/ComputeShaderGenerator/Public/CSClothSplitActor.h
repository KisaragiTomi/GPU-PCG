#pragma once

#include "CoreMinimal.h"
#include "CSClothBandSplit.h"
#include "Engine/AssetUserData.h"
#include "GameFramework/Actor.h"
#include "CSClothSplitActor.generated.h"

class FSkeletalMeshLODRenderData;
class FSkinWeightVertexBuffer;
class UAnimationAsset;
class UCSClothSimComponent;
class UCSMesh;
class UCSMeshRenderComponent;
class UMaterialInterface;
class USkeletalMesh;
class USkeletalMeshComponent;
class UStaticMesh;

/**
 * 切好的布挂在 StaticMesh 上的那份 primuv 绑定（ACSClothSplitActor::BakeSplitToAsset 写，运行时读）。
 *
 * 每个数组按「烘焙顶点号」排：StaticMesh 构建会合并、重排顶点，烘焙时把顶点号写进第 VertexIdChannel 条 UV
 * （全精度 float，整数精确），运行时按每个渲染顶点的这条 UV 取回自己那一项。
 */
UCLASS()
class COMPUTESHADERGENERATOR_API UCSClothSplitBakeData : public UAssetUserData
{
	GENERATED_BODY()

public:
	/** 绑定所对的骨骼网格：锚点是它 LOD 0 的渲染顶点号，换了网格就对不上（运行时按顶点数核对）。 */
	UPROPERTY(VisibleAnywhere, Category = "CS Cloth Split")
	TSoftObjectPtr<USkeletalMesh> SourceMesh;

	UPROPERTY(VisibleAnywhere, Category = "CS Cloth Split")
	int32 SourceNumVertices = 0;

	/** 烘焙时的动画与时刻：切分做在这个姿态上。 */
	UPROPERTY(VisibleAnywhere, Category = "CS Cloth Split")
	TSoftObjectPtr<UAnimationAsset> Animation;

	UPROPERTY(VisibleAnywhere, Category = "CS Cloth Split", meta = (Units = "s"))
	float StartTime = 0.0f;

	/** 切分前的重网格边长；0 = 没重网格，直接切的 LOD 0。 */
	UPROPERTY(VisibleAnywhere, Category = "CS Cloth Split", meta = (Units = "cm"))
	float RemeshEdgeLength = 0.0f;

	UPROPERTY(VisibleAnywhere, Category = "CS Cloth Split")
	FCSClothBandSplitSettings Split;

	UPROPERTY(VisibleAnywhere, Category = "CS Cloth Split")
	int32 NumBands = 0;

	UPROPERTY(VisibleAnywhere, Category = "CS Cloth Split")
	int32 NumPieces = 0;

	/** 存烘焙顶点号的 UV 通道。 */
	UPROPERTY(VisibleAnywhere, Category = "CS Cloth Split")
	int32 VertexIdChannel = 1;

	// 每烘焙顶点一项，含义同 FCSClothVertexBinding。
	UPROPERTY()
	TArray<uint32> WeldKeys;

	UPROPERTY()
	TArray<FIntVector> AnchorSources;

	UPROPERTY()
	TArray<FVector3f> AnchorWeights;

	UPROPERTY()
	TArray<FVector4f> AnchorParams;

	UPROPERTY()
	TArray<FVector3f> SwirlDirs;

	/** 沿条带的坐标，含义同 FCSClothVertexBinding::StripCoords。2026-11-11 之前烘的没有它（收回时整段一起收），要重烘。 */
	UPROPERTY()
	TArray<float> StripCoords;

	/** 胶（两截之间的切口顶点对），存的是烘焙顶点号；含义同 FCSClothVertexBinding::GluePairs。 */
	UPROPERTY()
	TArray<FIntPoint> GluePairs;

	/** 与 GluePairs 一一对应，含义同 FCSClothVertexBinding::GlueEarly。2026-11-11 之前烘的没有它（圈不先开口），要重烘。 */
	UPROPERTY()
	TArray<uint8> GlueEarly;
};

class ACSClothSplitActor;

/**
 * 演示 actor 定动画时间的那一半（ACSClothSplitActor::DriveHeldPose 停住 / 起身的时刻），排在 Body 自己的 tick 之前：
 * Body 自己那次（工作线程上的）求值就是这一刻的姿势，actor 的 tick 里不必再在游戏线程上同步重求一遍（r.CSCloth.PreDrivePose）。
 */
USTRUCT()
struct FCSClothSplitPoseTickFunction : public FTickFunction
{
	GENERATED_BODY()

	ACSClothSplitActor* Target = nullptr;

	virtual void ExecuteTick(float DeltaTime, ELevelTick TickType, ENamedThreads::Type CurrentThread, const FGraphEventRef& MyCompletionGraphEvent) override;
	virtual FString DiagnosticMessage() override;
	virtual FName DiagnosticContext(bool bDetailed) override;
};

template <>
struct TStructOpsTypeTraits<FCSClothSplitPoseTickFunction> : public TStructOpsTypeTraitsBase2<FCSClothSplitPoseTickFunction>
{
	enum { WithCopy = false };
};

namespace CSClothSkinning
{
/**
 * 一个 LOD 的 CPU 蒙皮位置（组件空间）：USkinnedMeshComponent::ComputeSkinnedPositions 的并行版，逐顶点算式相同
 * （权重为 0 的骨骼跳过）。引擎那份逐顶点单线程，4.6 万顶点的角色每帧 ~4.8 ms（2026-10-28 实测）。
 * RefToLocals 来自 USkinnedMeshComponent::CacheRefToLocalMatrices。
 */
COMPUTESHADERGENERATOR_API void ComputeSkinnedPositions(const FSkeletalMeshLODRenderData& LODData, const FSkinWeightVertexBuffer& Weights,
	TConstArrayView<FMatrix44f> RefToLocals, TArray<FVector3f>& OutPositions);
}

/**
 * 骨骼网格角色碎成布条：Houdini 场景 AnimationFallSplit 的 UE 移植（CSClothBandSplit.h）。
 *
 * Body 播一段动画；重建时取它此刻的蒙皮姿态，按到起点的测地距离切成一圈圈条带（CSClothBandSplit），上传成布。
 * Body 随后藏起来但接着播 —— 它只用来每帧算锚点；布在放开之前硬跟着锚点走，看上去就是那个角色在动。
 * 放开（布料组件的 ReleaseDelay）之后条带带着动画速度 × 5 甩出去，旋流场、噪声风、按曲线收放的绳把它们留在身边。
 *
 * 编辑器视口里也跑（不进 PIE）；LoopPeriod > 0 时到点 Replay() 重播一次（沿用切好的条带，不重建）。
 * 重网格 + 切分可以事先烘成 StaticMesh（BakeSplit）：设了 BakedSplit，运行时只读它和它的 primuv 绑定。
 * ⚠️ 蒙皮位置在 CPU 上算（CSClothSkinning::ComputeSkinnedPositions）：编辑器里骨骼网格的 CPU 数据常在；
 * cook 出去的包要在骨骼网格的 LOD 0 上勾 Allow CPU Access，否则重建失败并写日志。
 */
UCLASS(meta = (PrioritizeCategories = "CS Cloth Split"))
class COMPUTESHADERGENERATOR_API ACSClothSplitActor : public AActor
{
	GENERATED_BODY()

public:
	ACSClothSplitActor();

	/** 被切开的角色：在这里设骨骼网格。藏起来以后仍每帧求姿态（锚点要用）。 */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "CS Cloth Split")
	TObjectPtr<USkeletalMeshComponent> Body;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "CS Cloth Split")
	TObjectPtr<UCSMeshRenderComponent> RenderComponent;

	/** 布料：放开时间、绳的两条曲线、旋流与风都在它身上（默认值是 Houdini 场景的参数）。 */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "CS Cloth Split")
	TObjectPtr<UCSClothSimComponent> ClothComponent;

	/** 单节点模式播放的动画。为空则用 Body 现有的姿态。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split")
	TObjectPtr<UAnimationAsset> Animation;

	/** 从动画的第几秒起播：切分在这一刻的姿态上做。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split", meta = (ClampMin = "0.0", Units = "s"))
	float StartTime = 0.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split", meta = (ClampMin = "0.0"))
	float PlayRate = 1.0f;

	/** 动画循环播（RunSplit 的原地跑步）。关着时播到末尾停住。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split")
	bool bLoopAnimation = false;

	/**
	 * 锚点在 GPU 上蒙皮（2026-11-19）：setup 时把 LOD 0 的 rest 顶点与骨骼权重交给布料组件一次，之后每帧只交骨骼矩阵（几 KB）。
	 * 关掉走原来的路：每帧在 CPU 上蒙皮 4.6 万个 LOD 0 顶点、布料组件收成锚点再上传 0.5 MB（游戏线程约多 1 ms）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split")
	bool bGpuAnchorSkinning = true;

	/** > 0：每隔这么多秒 Replay() 一次（编辑器里反复看效果）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split", meta = (ClampMin = "0.0", Units = "s"))
	float LoopPeriod = 6.0f;

	/**
	 * 放开以后身体不再自己往下播：先接着播到 HoldPoseTime（蹲着的那一刻）停住，一直不动，等布料的收回段（AnchorReturn）
	 * 开始，再按收回的进度从 HoldPoseTime 播到 StandUpEndTime 站起来。Houdini 里这个爆开效果的角色就是这样：先蹲下、
	 * 一直不动、收缩时才站起来（用户 2026-11-11）。关掉时动画照常往下播，条带会被站起来的身体带着动。
	 * 起身从哪一刻开始、播多快见 StandUpStartTime / StandUpAtReturnEnd；只用起身那一段（不播前面的动作）见 bStartOnHoldPose。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Animation")
	bool bHoldPoseUntilReturn = true;

	/** 停住的那一刻（动画时间，秒）。< 0 = 就停在放开那一刻的姿势上。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Animation", meta = (Units = "s", EditCondition = "bHoldPoseUntilReturn"))
	float HoldPoseTime = -1.0f;

	/** 收回段走完时动画到哪一刻（站直了，秒）。< 0 = 动画的末尾。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Animation", meta = (Units = "s", EditCondition = "bHoldPoseUntilReturn"))
	float StandUpEndTime = -1.0f;

	/**
	 * 动画直接从 HoldPoseTime（开始起身的那一刻）起播，放开之前就停在那里，不播前面那段动作（切分仍在 StartTime 的姿态上做）。
	 * Houdini 里这个效果只用了起身那一段（用户 2026-11-12）：角色蹲着放开、一直不动，收缩时才起身。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Animation", meta = (EditCondition = "bHoldPoseUntilReturn"))
	bool bStartOnHoldPose = false;

	/** 起身从放开后的第几秒开始，按时间匀速播（速度见 StandUpSeconds / StandUpAtReturnEnd）。< 0 = 跟着收回段（AnchorReturn）的进度站起来，收回段走完时站直。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Animation", meta = (Units = "s", EditCondition = "bHoldPoseUntilReturn"))
	float StandUpStartTime = -1.0f;

	/**
	 * StandUpStartTime ≥ 0 时：收回段走完（布料组件 AnchorReturn 曲线的最后一个键）那一刻，起身（HoldPoseTime → StandUpEndTime）
	 * 恰好播到几成 —— 播放速度按它定，之后同一速度播到站直。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Animation", meta = (ClampMin = "0.01", ClampMax = "1.0", EditCondition = "bHoldPoseUntilReturn"))
	float StandUpAtReturnEnd = 1.0f;

	/**
	 * StandUpStartTime ≥ 0 时：起身（HoldPoseTime → StandUpEndTime）在世界时间里播多少秒。> 0 时按它定速度，与收回段无关
	 * —— 改布料收回的节奏不会带动角色；≤ 0 时按 StandUpAtReturnEnd 跟收回段的末尾对齐。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Animation", meta = (Units = "s", EditCondition = "bHoldPoseUntilReturn"))
	float StandUpSeconds = -1.0f;

	/** 条带的材质。为空用 Body 的第 0 号材质。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split")
	TObjectPtr<UMaterialInterface> Material;

	/** 切分参数。起点写在本 actor 的局部空间里；为空时从头顶切起。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split")
	FCSClothBandSplitSettings Split;

	/** 切分前先把 Body 重网格成这个边长的均匀三角（Houdini remesh2：1 cm）。≤ 0 = 不重网格，直接切 LOD 0。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split", meta = (ClampMin = "0.0", Units = "cm"))
	float RemeshEdgeLength = 1.0f;

	/**
	 * 切好的布：BakeSplit 烘出来的 StaticMesh（带 UCSClothSplitBakeData）。设了就直接用它：运行时不重网格、不切分，
	 * 只按烘好的 primuv 绑定把每个顶点挂到 Body 的蒙皮三角上（Houdini：attribinterpolate 按 sourceprim / sourceprimuv）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split")
	TObjectPtr<UStaticMesh> BakedSplit;

	/**
	 * 合并碎片（只对 BakedSplit 的 Shatter 碎片，读进来时做）：这个比例的块（按带锚点的块数）沿各自的长轴串起来，最多 PieceMergeChain 块
	 * 一条 —— 同一个焊接键（切口焊上，连成一片布）、同一个块随机数（绳长、收回快慢、晚到按一块算）。0 = 不合并（烘焙结果原样用）。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Merge", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float PieceMergeFraction = 0.0f;

	/** 一条长布最多串几块，见 PieceMergeFraction。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Merge", meta = (ClampMin = "2", UIMax = "12"))
	int32 PieceMergeChain = 4;

	/** 挑哪些块起头的随机种子，见 PieceMergeFraction。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split|Merge")
	int32 PieceMergeSeed = 1;

#if WITH_EDITORONLY_DATA
	/** BakeSplit 的资产路径；为空 = /Game/ClothSplit/SM_<骨骼网格名>_Split。 */
	UPROPERTY(EditAnywhere, Category = "CS Cloth Split")
	FString BakeAssetPath;
#endif

	/** 过本 actor 原点的水平地面（Houdini 的 ground plane 在角色脚底 y = 0）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Split")
	bool bGroundPlane = true;

	/**
	 * 重建：动画回到 StartTime，重新切分、重新 setup，回到放开之前。5 万粒子的演示要占游戏线程 ~280 ms
	 * （2026-10-28 实测）；只想再放一遍用 Replay()。
	 */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "CS Cloth Split")
	void Restart();

	/**
	 * 重播：Body 回到 StartTime，布回到 setup 时的 rest 姿态、重新进入跟随阶段。沿用切好的条带与约束 ——
	 * 起始姿态每次都一样，不必重新切分、重新 setup。还没建过或布已停摆时退回 Restart()。
	 */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "CS Cloth Split")
	void Replay();

#if WITH_EDITOR
	/** 在 StartTime 的姿态上重网格、切分，烘到 BakeAssetPath（标脏、不存盘），并设成 BakedSplit。 */
	UFUNCTION(CallInEditor, Category = "CS Cloth Split")
	void BakeSplit();

	/** 同 BakeSplit，路径与是否存盘由调用方定（脚本）。AssetPath 为空时用默认路径。失败返回 nullptr。 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth Split")
	UStaticMesh* BakeSplitToAsset(const FString& AssetPath, bool bSaveToDisk);

	/** 烘进调用方给的 StaticMesh（可以是 transient 的，测试用），并设成 BakedSplit。 */
	UFUNCTION(BlueprintCallable, Category = "CS Cloth Split")
	bool BakeSplitInto(UStaticMesh* StaticMesh);
#endif

	UFUNCTION(BlueprintPure, Category = "CS Cloth Split")
	int32 GetNumPieces() const { return NumPieces; }

	UFUNCTION(BlueprintPure, Category = "CS Cloth Split")
	int32 GetNumBands() const { return NumBands; }

	/** 上次读烘焙碎片时并进长布的块数与并成的条数（PieceMergeFraction）。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth Split|Merge")
	int32 GetNumMergedPieces() const { return NumMergedPieces; }

	UFUNCTION(BlueprintPure, Category = "CS Cloth Split|Merge")
	int32 GetNumMergedChains() const { return NumMergedChains; }

	UFUNCTION(BlueprintPure, Category = "CS Cloth Split")
	UCSMesh* GetClothMesh() const { return ClothMesh; }

	/** 有多少帧的姿势直接用了 Body 自己那次求值、没在 tick 里重求（r.CSCloth.PreDrivePose；测试用它确认这条路走到了）。 */
	int32 GetReusedPoseCount() const { return NumReusedPoses; }

	//~ AActor interface
	virtual void OnConstruction(const FTransform& Transform) override;
	virtual void PostRegisterAllComponents() override;
	virtual void BeginPlay() override;
	virtual void Tick(float DeltaSeconds) override;
	virtual bool ShouldTickIfViewportsOnly() const override { return true; }
	virtual void RegisterActorTickFunctions(bool bRegister) override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	virtual void PostEditUndo() override;
#endif

protected:
	/** 锚点（Body 的蒙皮位置）换到世界用的变换：默认就是 Body 的组件变换。子类可以让锚点在世界里另外挪（RunSplit 往前跑）。 */
	virtual FTransform GetAnchorTransform() const;

	/** 自上次 Restart / Replay 以来的秒数。 */
	double GetTimeSinceRestart() const { return TimeSinceRestart; }

private:
	/** 没有 GPU 的场合（cook / commandlet / -NullRHI）不建：本插件的全局 shader 在那里不存在。 */
	bool CanBuild() const;

	/** Body 回到 StartTime 的姿态，当场求一次骨骼（编辑器里还没 tick 过、刚换了动画都要这一步）。 */
	void PoseBodyAtStart();

	/** LOD 0 的蒙皮位置（Body 的组件空间）。没有 CPU 数据时返回 false。 */
	bool ComputeBodyPositions(TArray<FVector3f>& OutPositions);

	/** 当前姿态的世界空间快照（位置、蒙皮后的切线基、UV、顶点色、按材质分段的三角）。 */
	bool CaptureBody(FCSGpuMeshCPUData& OutSnapshot);

	/** 把本帧的锚点源交给布料组件：GPU 蒙皮时只交骨骼矩阵，否则交 CPU 蒙皮好的位置。 */
	void PushAnchors();

	/** bGpuAnchorSkinning：把 LOD 0 的 rest 顶点与骨骼权重交给布料组件（setup 之后一次）。没有 CPU 数据时返回 false。 */
	bool SendAnchorSkinning();

	/**
	 * bHoldPoseUntilReturn：放开以后由本 actor 定动画时间（停住 / 按收回进度站起来），当场求一次骨骼。这一帧 Body 自己 tick 之前
	 * 已经定好同一个时刻（PreDriveHeldPose）、Body 也已在这一刻求过值时，不再重求。
	 */
	void DriveHeldPose();

	/**
	 * 这一帧 DriveHeldPose 要把动画停在哪一刻（读的是上一帧末的放开状态）。false = 这一帧不定：放开前没设 HoldPoseTime 时 Body 自己播；
	 * bAllowCapture = false 时，放开后头一帧要记 Body 自己播到的时刻（ReleaseAnimTime），那要等 Body 这一帧 tick 完才知道，也返回 false。
	 */
	bool ComputeHeldPoseTime(bool bAllowCapture, float& OutTime);

	friend struct FCSClothSplitPoseTickFunction;
	/** PoseTickFunction（Body 的 tick 之前）：把这一帧的动画时间先交给 Body，由它自己那次 tick 求出姿势。 */
	void PreDriveHeldPose();

	/** 现场切：抓 Body 快照 → 重网格（RemeshEdgeLength > 0）→ 切分 → primuv 绑回 LOD 0。网格在世界空间。 */
	bool BuildSplit(FCSGpuMeshCPUData& OutMesh, FCSClothVertexBinding& OutBinding);

	/** 从 BakedSplit 取网格（Body 组件空间 → 世界）与绑定；不是本 Body 的烘焙结果、没有 CPU 数据时返回 false 并写日志。 */
	bool LoadBakedSplit(FCSGpuMeshCPUData& OutMesh, FCSClothVertexBinding& OutBinding);

#if WITH_EDITOR
	/** 切好的网格写进 StaticMesh：Body 组件空间、UV1 = 烘焙顶点号、挂上 UCSClothSplitBakeData。 */
	bool WriteBakedSplit(UStaticMesh* StaticMesh, const FCSGpuMeshCPUData& Mesh, const FCSClothVertexBinding& Binding);
#endif

	UPROPERTY(Transient)
	TObjectPtr<UCSMesh> ClothMesh;

	bool bRebuildPending = true;
	bool bWarnedNoCpuData = false;
	double TimeSinceRestart = 0.0;
	/** 放开那一帧的动画时间；还没放开时 < 0。 */
	float ReleaseAnimTime = -1.0f;
	int32 NumPieces = 0;
	int32 NumBands = 0;
	int32 NumMergedPieces = 0;
	int32 NumMergedChains = 0;
	TArray<FMatrix44f> CachedRefToLocals;
	TArray<FVector3f> SkinnedPositions;

	/** TG_PrePhysics，排在 Body 之前（Body 依赖它，见 PostRegisterAllComponents）。 */
	FCSClothSplitPoseTickFunction PoseTickFunction;
	/** PreDriveHeldPose 定时间的那一帧（GFrameCounter，没定为 MAX）、那一刻、那时 Body 的骨骼版本号（之后变了 = Body 这一帧求过值）。 */
	uint64 PreDrivenFrame = MAX_uint64;
	float PreDrivenTime = 0.0f;
	uint32 PreDrivenRevision = 0;
	int32 NumReusedPoses = 0;
};
