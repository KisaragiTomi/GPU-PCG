#include "CSClothSimComponent.h"

#include "CSClothAirField.h"      // 场的可视化（UCSClothFlowArrowsComponent）用的那份参数
#include "CSClothCurveSet.h"
#include "CSClothForceCurves.h"
#include "CSClothGDF.h"
#include "CSClothSimRender.h"
#include "CSGpuMemoryBudget.h"
#include "CSGpuMeshTypes.h"
#include "CSClothLayout.ush"   // CS_CLOTH_*（与 CSClothSim.usf 同一份）
#include "CSMesh.h"
#include "CSMeshRenderComponent.h"

#include "Async/ParallelFor.h"
#include "BoneWeights.h"          // UE::AnimationCore::InvMaxRawBoneWeightFloat
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "TextureResource.h"      // FTextureRenderTargetResource
#include "GameFramework/Actor.h"
#include "HAL/IConsoleManager.h"
#include "Misc/FileHelper.h"
#include "RenderingThread.h"
#include "UObject/UnrealType.h"   // FPropertyChangedEvent

static_assert(uint32(ECSClothReturnTowEnd::SwirlUpstream) == CS_CLOTH_TOW_SWIRL_UPSTREAM
	&& uint32(ECSClothReturnTowEnd::OuterEnd) == CS_CLOTH_TOW_OUTER && uint32(ECSClothReturnTowEnd::Cut) == CS_CLOTH_TOW_CUT,
	"ECSClothReturnTowEnd must match CS_CLOTH_TOW_* in CSClothLayout.ush");
static_assert(uint32(ECSClothReturnEase::SmoothStep) == CS_CLOTH_EASE_SMOOTHSTEP && uint32(ECSClothReturnEase::EaseOut) == CS_CLOTH_EASE_OUT
	&& uint32(ECSClothReturnEase::Linear) == CS_CLOTH_EASE_LINEAR, "ECSClothReturnEase must match CS_CLOTH_EASE_* in CSClothLayout.ush");

namespace
{
// Unity/jumbo 构建共享 TU：file-local 名字一律带 CSCloth_ 前缀。

/** 力的曲线资产（ForceCurves）在 Time（重播以来的秒数）这一刻的值：没有资产、或这条曲线没有键时返回 Default。 */
float CSCloth_Force(const UCSClothForceCurves* Curves, FRuntimeFloatCurve UCSClothForceCurves::* Curve, double Time, float Default = 1.0f)
{
	return Curves ? UCSClothForceCurves::Eval(Curves->*Curve, Curves->ToFrame(Time), Default) : Default;
}

/** 力的曲线资产里这条曲线有没有键（绝对值的那几条有键时才代替原来的来源）。 */
bool CSCloth_HasForce(const UCSClothForceCurves* Curves, FRuntimeFloatCurve UCSClothForceCurves::* Curve)
{
	return Curves && UCSClothForceCurves::HasKeys(Curves->*Curve);
}

/**
 * 晚到的块挑哪些（UCSClothSimComponent::ReturnLateFraction）：块随机数（AnchorParams.w − 1）的位做 PCG 哈希，[0, 1)。
 * 与 CSClothSim.usf 的 CSCloth_LateHash 逐位相同：CPU 按它给块排序、定阈值，GPU 按它认出哪块晚到。
 */
float CSCloth_LateHash01(float PieceRandom)
{
	uint32 Bits = 0;
	FMemory::Memcpy(&Bits, &PieceRandom, sizeof(Bits));
	const uint32 State = (Bits ^ 0x68E31DA4u) * 747796405u + 2891336453u;
	uint32 Word = ((State >> ((State >> 28u) + 4u)) ^ State) * 277803737u;
	Word = (Word >> 22u) ^ Word;
	return float(Word >> 8u) * (1.0f / 16777216.0f);
}

/** 收回时间表（晚到的块）有几项：最多推迟量分成 32 段，线性插值。 */
constexpr int32 CSCloth_ReturnTimelineEntries = 33;

/** 粒子在 sim 空间里跟着一个世界变换的变化走：x' = O' ∘ D ∘ O（O = 平移到 SimOrigin）。 */
FMatrix CSCloth_SimSpaceDelta(const FTransform& From, const FTransform& To, const FVector& SimOrigin)
{
	const FMatrix WorldDelta = From.ToInverseMatrixWithScale() * To.ToMatrixWithScale();
	return FTranslationMatrix(SimOrigin) * WorldDelta * FTranslationMatrix(-SimOrigin);
}

/** UE 的 FMatrix 是行向量约定（p' = p·M，平移在第 3 行）；shader 要的是列向量的三行 (R | t)。 */
void CSCloth_AppendRows(const FMatrix& M, TArray<FVector4f>& OutRows)
{
	for (int32 Row = 0; Row < 3; ++Row)
		OutRows.Add(FVector4f(float(M.M[0][Row]), float(M.M[1][Row]), float(M.M[2][Row]), float(M.M[3][Row])));
}

void CSCloth_RowsFromMatrix(const FMatrix& M, FVector4f (&OutRows)[3])
{
	for (int32 Row = 0; Row < 3; ++Row)
		OutRows[Row] = FVector4f(float(M.M[0][Row]), float(M.M[1][Row]), float(M.M[2][Row]), float(M.M[3][Row]));
}

/** 这些属性在 setup 时就用掉了，改了要重新 setup。 */
bool CSCloth_IsSetupProperty(FName Name)
{
	static const FName Names[] = {
		GET_MEMBER_NAME_CHECKED(UCSClothSimComponent, ArealDensity),
		GET_MEMBER_NAME_CHECKED(UCSClothSimComponent, bUseTethers),
		GET_MEMBER_NAME_CHECKED(UCSClothSimComponent, TetherScale),
		GET_MEMBER_NAME_CHECKED(UCSClothSimComponent, WeldTolerance),
		GET_MEMBER_NAME_CHECKED(UCSClothSimComponent, PinBoxes),
		GET_MEMBER_NAME_CHECKED(UCSClothSimComponent, PinColorChannel),
		GET_MEMBER_NAME_CHECKED(UCSClothSimComponent, PinColorThreshold),
	};
	for (const FName& Candidate : Names) if (Candidate == Name) return true;
	return false;
}

/** GPU 蒙皮锚点时 CPU 为包围盒每隔几个粒子蒙一个。 */
constexpr int32 CSCloth_AnchorSampleStride = 16;

TAutoConsoleVariable<int32> CVarCSClothAnchorBoundsTable(
	TEXT("r.CSCloth.AnchorBoundsTable"),
	1,
	TEXT("1 = GPU 蒙皮锚点时，包围盒抽样读预先排好的紧凑表（每个样本的源顶点与非零影响连续存放），骨骼矩阵与变换逐位没变时沿用上一次的结果；")
	TEXT("0 = 逐样本到整张蒙皮数据里取（对照用）。两边是同一个蒙皮函数，结果逐位相同。"),
	ECVF_Default);

TAutoConsoleVariable<int32> CVarCSClothSkipHidden(
	TEXT("r.CSCloth.SkipHidden"),
	1,
	TEXT("1 = 宿主上画这张网格的渲染组件全都藏着时（RunSplit 换回原身体以后），时钟、放开、曲线照常走，但不往 GPU 交这一帧；")
	TEXT("0 = 照算（对照用）。"),
	ECVF_Default);

/** 宿主上有没有一个画 Mesh 的渲染组件此刻会被画出来。宿主上一个都没有时算「看得见」：别处借这张网格显示的，这里管不着。 */
bool CSCloth_IsMeshShown(const AActor* Owner, const UCSMesh* Mesh)
{
	if (!Owner || !Mesh) return true;
	TInlineComponentArray<UCSMeshRenderComponent*> RenderComponents(Owner);
	bool bAnyDrawsMesh = false;
	for (const UCSMeshRenderComponent* Render : RenderComponents)
	{
		if (!Render || Render->GetGpuMesh() != Mesh) continue;
		if (Render->ShouldRender()) return true;
		bAnyDrawsMesh = true;
	}
	return !bAnyDrawsMesh;
}

/** 等间隔的采样点（第 i 个在 i × Step 秒）连成折线。 */
template <int32 N>
void CSCloth_AddLinearKeys(FRichCurve& Curve, const float (&Values)[N], float Step)
{
	for (int32 Index = 0; Index < N; ++Index)
	{
		const FKeyHandle Key = Curve.AddKey(Step * float(Index), Values[Index]);
		Curve.SetKeyInterpMode(Key, RCIM_Linear);
	}
}

/** Start 之前 0、End 之后 1，中间是 smoothstep（开头慢、中段快、到点轻轻停住），折线采样 16 段。 */
void CSCloth_AddSmoothStepKeys(FRichCurve& Curve, float Start, float End)
{
	constexpr int32 Segments = 16;
	for (int32 Index = 0; Index <= Segments; ++Index)
	{
		const float U = float(Index) / float(Segments);
		const FKeyHandle Key = Curve.AddKey(FMath::Lerp(Start, End, U), U * U * (3.0f - 2.0f * U));
		Curve.SetKeyInterpMode(Key, RCIM_Linear);
	}
}
}

UCSClothSimComponent::UCSClothSimComponent()
{
	PrimaryComponentTick.bCanEverTick = true;
	PrimaryComponentTick.bStartWithTickEnabled = true;
	// 物理之后：宿主、AttachActor、碰撞体的本帧变换都已经定了。渲染命令仍排在本帧场景渲染之前，当帧生效。
	PrimaryComponentTick.TickGroup = TG_PostPhysics;
	bTickInEditor = true;

	// 锚点曲线的默认值 = AnimationFallSplit19.hip 里 vellumsolver4 的 sopsolver1/attribwrangle2（组 stretch = 绳）那两条 bezier 通道，
	// 由 Houdini 自己求值（hou.Parm.evalAtFrame）每 2 帧取一点、连成折线（25 fps，模拟起点 1004 帧 = 0 秒）。
	// 不要再按关键帧的斜率重建成三次曲线：Houdini 的 bezier 还带把手长度（accel），只抄斜率时 restlengthchange 在
	// 1.32~2.04 s 之间冲到 1.95，绳长按 saturate(High + 1 − 它) 几乎全收到 0，条带被拽回身上又甩出去（2026-11-10 实测）。
	// 之后两版把场景改成 60 fps 时关键帧按秒保留、被挪到了 2401 帧以后，落在镜头范围外 —— 那两版里这套绳实际是失效的。
	static const float StiffnessFadeKeys[] = {
		1.0f, 1.0f, 0.9937f, 0.9756f, 0.947f, 0.909f, 0.8629f, 0.8098f, 0.751f, 0.6877f, 0.621f, 0.5522f,
		0.4826f, 0.4132f, 0.3453f, 0.2802f, 0.2189f, 0.1628f, 0.1131f, 0.0709f, 0.0374f, 0.0139f, 0.0016f, 0.0f };
	static const float ReelInKeys[] = {
		0.0f, 0.0073f, 0.0279f, 0.0605f, 0.1033f, 0.1548f, 0.2134f, 0.2774f, 0.3454f, 0.4157f, 0.4868f, 0.557f, 0.6247f, 0.6884f,
		0.7465f, 0.7973f, 0.8394f, 0.8721f, 0.9003f, 0.9251f, 0.9463f, 0.964f, 0.9782f, 0.9889f, 0.996f, 0.9996f, 1.0f };
	CSCloth_AddLinearKeys(*AnchorStiffnessFade.GetRichCurve(), StiffnessFadeKeys, 2.0f / 25.0f);
	CSCloth_AddLinearKeys(*AnchorReelIn.GetRichCurve(), ReelInKeys, 2.0f / 25.0f);

	// 收回段（这边加的，Houdini 那条通道里没有）：1.6 → 3.4 s 平滑地从 0 走到 1，条带一起往身上收、越收拉力越大，
	// 整个人重新拼回来 —— 用户要的「拉力逐渐增强，让布料回到人物身上」（2026-11-10，时间按 Houdini 视频里圆罩停留的长短定）。
	CSCloth_AddSmoothStepKeys(*AnchorReturn.GetRichCurve(), 1.6f, 3.4f);
}

void UCSClothSimComponent::SetVertexBinding(const FCSClothVertexBinding& InBinding)
{
	Binding = InBinding;
	bHasBinding = true;
}

void UCSClothSimComponent::ClearVertexBinding()
{
	Binding = FCSClothVertexBinding();
	bHasBinding = false;
}

void UCSClothSimComponent::SetAnchorSourcePositions(TConstArrayView<FVector3f> Positions, const FTransform& ToWorld)
{
	PendingAnchorSources.Reset(Positions.Num());
	PendingAnchorSources.Append(Positions.GetData(), Positions.Num());
	PendingAnchorToWorld = ToWorld;
	bPendingAnchors = true;
}

void UCSClothSimComponent::SetAnchorSkinning(TArray<FVector3f> RefPositions, TArray<uint32> Influences, int32 InfluencesPerVertex,
	TArray<FVector3f> RefNormals)
{
	if (InfluencesPerVertex <= 0 || RefPositions.IsEmpty() || Influences.Num() != RefPositions.Num() * InfluencesPerVertex)
	{
		ClearAnchorSkinning();
		return;
	}
	SkinRefNormals = RefNormals.Num() == RefPositions.Num() ? MoveTemp(RefNormals) : TArray<FVector3f>();
	SkinRefPositions = MoveTemp(RefPositions);
	SkinInfluences = MoveTemp(Influences);
	SkinInfluencesPerVertex = InfluencesPerVertex;
	bSkinUploadPending = true;
	// A replacement rest pose needs fresh voxel stamps even for particles that arrived previously.
	bArrivalMaskClearPending = true;
	InvalidateAnchorSampling();
}

void UCSClothSimComponent::ClearAnchorSkinning()
{
	SkinRefPositions.Reset();
	SkinRefNormals.Reset();
	SkinInfluences.Reset();
	SkinInfluencesPerVertex = 0;
	bSkinUploadPending = false;
	PendingBones.Reset();
	bPendingBones = false;
	InvalidateAnchorSampling();
}

void UCSClothSimComponent::SetAnchorBones(TConstArrayView<FMatrix44f> RefToLocals, const FTransform& ToWorld)
{
	PendingBones.Reset(RefToLocals.Num());
	PendingBones.Append(RefToLocals.GetData(), RefToLocals.Num());
	PendingBonesToWorld = ToWorld;
	bPendingBones = true;
}

FORCENOINLINE bool UCSClothSimComponent::SkinAnchorSources(const FAnchorSkinSource* Sources, int32 NumSources, const uint32* Influences,
	TConstArrayView<FMatrix44f> Bones, FVector3f& OutLocal)
{
	// 同 CSClothSkinning::ComputeSkinnedPositions：每个源 Σ RefToLocal[骨骼]·p × 权重（原始权重为 0 的跳过），再按绑定权重插值。
	FVector3f Local = FVector3f::ZeroVector;
	float WeightSum = 0.0f;
	for (int32 K = 0; K < NumSources; ++K)
	{
		const FAnchorSkinSource& Source = Sources[K];
		FVector3f Skinned = FVector3f::ZeroVector;
		for (uint32 Influence = 0; Influence < Source.NumInfluences; ++Influence)
		{
			const uint32 Packed = Influences[Source.FirstInfluence + Influence];
			const uint32 Raw = Packed >> 16;
			const int32 Bone = int32(Packed & 0xFFFFu);
			if (Raw == 0 || !Bones.IsValidIndex(Bone)) continue;
			Skinned += Bones[Bone].TransformPosition(Source.Ref) * (float(Raw) * UE::AnimationCore::InvMaxRawBoneWeightFloat);
		}
		Local += Skinned * Source.Weight;
		WeightSum += Source.Weight;
	}
	if (!(WeightSum > UE_KINDA_SMALL_NUMBER)) return false;
	OutLocal = Local / WeightSum;
	return true;
}

bool UCSClothSimComponent::SkinAnchorCpu(int32 Particle, TConstArrayView<FMatrix44f> Bones, FVector3f& OutLocal) const
{
	// 源号不在蒙皮数据里的那一路不算（不进权重和），同 SkinAnchorsCS。
	const FIntVector Sources = ParticleAnchorSources[Particle];
	const FVector3f Weights = ParticleAnchorWeights[Particle];
	FAnchorSkinSource Valid[3];
	int32 NumValid = 0;
	for (int32 K = 0; K < 3; ++K)
	{
		if (!SkinRefPositions.IsValidIndex(Sources[K])) continue;
		FAnchorSkinSource& Source = Valid[NumValid++];
		Source.Ref = SkinRefPositions[Sources[K]];
		Source.Weight = Weights[K];
		Source.FirstInfluence = uint32(Sources[K] * SkinInfluencesPerVertex);
		Source.NumInfluences = uint32(SkinInfluencesPerVertex);
	}
	return SkinAnchorSources(Valid, NumValid, SkinInfluences.GetData(), Bones, OutLocal);
}

void UCSClothSimComponent::BuildAnchorSampleTable()
{
	bAnchorSampleTableDirty = false;
	AnchorSampleSources.Reset();
	AnchorSampleRanges.Reset();
	AnchorSampleInfluences.Reset();
	const int32 NumParticles = RestPositionsCopy.Num();
	if (!HasAnchorSkinning() || ParticleAnchorSources.Num() != NumParticles || ParticleAnchorWeights.Num() != NumParticles) return;
	// 与 SkinAnchorCpu 取同样的源、同样的顺序；原始权重为 0 的影响在 SkinAnchorSources 里本来就跳过，表里不存。
	const int32 NumSamples = FMath::DivideAndRoundUp(NumParticles, CSCloth_AnchorSampleStride);
	AnchorSampleRanges.SetNumUninitialized(NumSamples);
	AnchorSampleSources.Reserve(NumSamples * 3);
	AnchorSampleInfluences.Reserve(NumSamples * 3 * FMath::Min(SkinInfluencesPerVertex, 4));
	for (int32 Sample = 0; Sample < NumSamples; ++Sample)
	{
		const int32 Particle = Sample * CSCloth_AnchorSampleStride;
		const FIntVector Sources = ParticleAnchorSources[Particle];
		const FVector3f Weights = ParticleAnchorWeights[Particle];
		const uint32 First = uint32(AnchorSampleSources.Num());
		for (int32 K = 0; K < 3; ++K)
		{
			if (!SkinRefPositions.IsValidIndex(Sources[K])) continue;
			FAnchorSkinSource& Source = AnchorSampleSources.AddDefaulted_GetRef();
			Source.Ref = SkinRefPositions[Sources[K]];
			Source.Weight = Weights[K];
			Source.FirstInfluence = uint32(AnchorSampleInfluences.Num());
			const int32 Base = Sources[K] * SkinInfluencesPerVertex;
			for (int32 Influence = 0; Influence < SkinInfluencesPerVertex; ++Influence)
			{
				const uint32 Packed = SkinInfluences[Base + Influence];
				if ((Packed >> 16) != 0) AnchorSampleInfluences.Add(Packed);
			}
			Source.NumInfluences = uint32(AnchorSampleInfluences.Num()) - Source.FirstInfluence;
		}
		AnchorSampleRanges[Sample] = FUintVector2(First, uint32(AnchorSampleSources.Num()) - First);
	}
}

void UCSClothSimComponent::Release()
{
	if (bAnchored && !bReleased) bReleaseRequested = true;
}

void UCSClothSimComponent::SetTargetMesh(UCSMesh* InMesh)
{
	if (InMesh == TargetMesh) return;
	ReleaseSimulation();
	TargetMesh = InMesh;
}

void UCSClothSimComponent::SetExtraPinBoxes(const TArray<FCSClothPinBox>& InPinBoxes)
{
	ExtraPinBoxes = InPinBoxes;
}

bool UCSClothSimComponent::IsSimulationReady() const
{
	return GpuState.IsValid() && TargetMesh != nullptr;
}

int32 UCSClothSimComponent::GetSimulatedFrameCount() const
{
	return GpuState.IsValid() ? int32(GpuState->FramesSimulated.load(std::memory_order_relaxed)) : 0;
}

int32 UCSClothSimComponent::GetLastFrameDispatchCount() const
{
	return GpuState.IsValid() ? int32(GpuState->LastFrameDispatches.load(std::memory_order_relaxed)) : 0;
}

FTransform UCSClothSimComponent::ResolvePinGroupTransform(const FPinGroup& Group) const
{
	if (const AActor* Actor = Group.Actor.Get()) return Actor->GetActorTransform();
	// 宿主（或 AttachActor）没了：钉点停在最后一次的位置，而不是弹回 setup 时的原点。
	return Group.PrevTransform;
}

bool UCSClothSimComponent::BuildSetupOptions(FCSClothSetupOptions& OutOptions)
{
	const AActor* Owner = GetOwner();
	const FTransform HostTransform = Owner ? Owner->GetActorTransform() : FTransform::Identity;

	OutOptions = FCSClothSetupOptions();
	OutOptions.WeldTolerance = FMath::Max(WeldTolerance, 1e-4f);
	OutOptions.ArealDensity = FMath::Max(ArealDensity, 1e-3f);
	OutOptions.bBuildTethers = bUseTethers;
	OutOptions.TetherScale = FMath::Clamp(TetherScale, 1.0f, 2.0f);
	OutOptions.PinColorChannel = PinColorChannel;
	OutOptions.PinColorThreshold = PinColorThreshold;

	// sim 原点取宿主位置：宿主附近的布最多，float 的分辨率留给它们。
	const FBox MeshBounds = TargetMesh ? TargetMesh->GetWorldBoundsApprox() : FBox(ForceInit);
	SimOrigin = Owner ? HostTransform.GetLocation() : (MeshBounds.IsValid ? MeshBounds.GetCenter() : FVector::ZeroVector);
	OutOptions.SimOrigin = SimOrigin;

	// 钉组 0 = 宿主；每个带 AttachActor 的钉盒按 actor 去重各占一组。
	PinGroups.Reset();
	FPinGroup& HostGroup = PinGroups.AddDefaulted_GetRef();
	HostGroup.Actor = const_cast<AActor*>(Owner);
	HostGroup.SetupTransform = HostTransform;
	HostGroup.PrevTransform = HostTransform;

	auto AddPinBox = [this, &OutOptions, &HostTransform](const FCSClothPinBox& Pin)
	{
		if (!Pin.Box.IsValid) return;
		uint32 Group = 0;
		if (AActor* Attach = Pin.AttachActor.Get())
		{
			int32 Found = PinGroups.IndexOfByPredicate([Attach](const FPinGroup& G) { return G.Actor.Get() == Attach; });
			if (Found == INDEX_NONE)
			{
				FPinGroup& NewGroup = PinGroups.AddDefaulted_GetRef();
				NewGroup.Actor = Attach;
				NewGroup.SetupTransform = Attach->GetActorTransform();
				NewGroup.PrevTransform = NewGroup.SetupTransform;
				Found = PinGroups.Num() - 1;
			}
			Group = uint32(Found);
		}
		FCSClothSetupOptions::FPinBox& Out = OutOptions.PinBoxes.AddDefaulted_GetRef();
		Out.WorldBox = Pin.Box.TransformBy(HostTransform);
		Out.Group = Group;
	};
	for (const FCSClothPinBox& Pin : PinBoxes) AddPinBox(Pin);
	for (const FCSClothPinBox& Pin : ExtraPinBoxes) AddPinBox(Pin);

	OutOptions.NumPinGroups = PinGroups.Num();
	OutOptions.Binding = bHasBinding ? &Binding : nullptr;
	return true;
}

bool UCSClothSimComponent::SetupFromMeshSync()
{
	return SetupFromMesh(nullptr);
}

bool UCSClothSimComponent::SetupFromMesh(const FCSGpuMeshCPUData* UploadedSnapshot)
{
	ReleaseSimulation();
	bHalted = false;

	if (!TargetMesh)
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSCloth] %s: setup skipped, no target mesh."), *GetPathName());
		return false;
	}
	FCSMeshResident* Resident = TargetMesh->GetResidentPtr();
	if (!Resident || !Resident->IsAllocated())
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSCloth] %s: setup skipped, the target mesh has no GPU allocation."), *GetPathName());
		return false;
	}

	FCSClothSetupOptions Options;
	BuildSetupOptions(Options);

	// A per-corner upload can expand vertices. Pin colors are quantized by the upload, too.
	// Only reuse CPU positions and indices when they describe the resident solver input exactly.
	const bool bUseUpload = UploadedSnapshot && UploadedSnapshot->AttrLayout == FCSGpuMeshCPUData::EAttrLayout::PerVertex
		&& PinColorChannel == ECSClothPinColorChannel::None && Resident->KnownVertexCount == UploadedSnapshot->Positions.Num()
		&& Resident->KnownIndexCount == UploadedSnapshot->Indices.Num();
	FCSGpuMeshCPUData Readback;
	if (!bUseUpload && !TargetMesh->ReadbackMeshSync(Readback))
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSCloth] %s: setup failed, the mesh could not be read back."), *GetPathName());
		return false;
	}

	const FCSGpuMeshCPUData& Snapshot = bUseUpload ? *UploadedSnapshot : Readback;
	FCSClothSetupData Data;
	if (!CSClothSetup::BuildFromSnapshot(Snapshot, Options, Data) || !Data.IsValid()) return false;

	// 显存预检：与 UCSMesh::ConfirmGpuMemoryBudget 同一口径（探测失败不是拒绝的理由）。
	const int64 RequiredBytes = Data.GetGpuBytes();
	const CSGpuMemoryBudget::FMemorySnapshot Memory = CSGpuMemoryBudget::QueryMemorySnapshot();
	const int64 Available = Memory.AvailableVideoMemory > 0 ? Memory.AvailableVideoMemory : Memory.TotalVideoMemory;
	if (Available > 0 && RequiredBytes > int64(double(Available) * 0.7))
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSCloth] %s: setup refused, %.1f MiB of simulation buffers exceed the VRAM budget (%.1f MiB free)."),
			*GetPathName(), double(RequiredBytes) / (1024.0 * 1024.0), double(Available) / (1024.0 * 1024.0));
		return false;
	}

	SetupStats.NumParticles = Data.NumParticles;
	SetupStats.NumStretch = Data.NumStretch;
	SetupStats.NumBend = Data.NumBend;
	SetupStats.NumGlue = Data.NumGlue;
	SetupStats.NumTether = Data.NumTether;
	SetupStats.NumPinned = Data.NumPinned;
	SetupStats.NumAnchored = Data.NumAnchored;
	SetupStats.TotalMassKg = Data.TotalMassKg;
	PinGroupRestBounds = Data.PinGroupRestBounds;
	PinGroupReach = Data.PinGroupReach;
	UnanchoredRestBounds = Data.UnanchoredRestBounds;
	RestPositionsCopy = Data.RestPositions;
	TriangleParticlesCopy = Data.TriangleParticles;
	GlueRecordsCopy.Reset(Data.NumGlue);
	for (int32 K = Data.GlueColorBegin; K < Data.GlueColorEnd; ++K)
	{
		const FIntPoint Range = Data.ColorRanges[K];
		for (int32 C = Range.X; C < Range.X + Range.Y; ++C)
		{
			const FUintVector4& Record = Data.Constraints[C];
			GlueRecordsCopy.Add(FUintVector4(Record.X, Record.Y, Record.Z, uint32(K)));
		}
	}
	RestBoundsSim = Data.RestBounds;
	PrevColliderShapes.Reset();
	SimulatedTime = 0.0;

	bAnchored = Data.HasAnchors();
	VortexSense = Data.VortexSense;
	ParticleAnchorSources = Data.AnchorSources;
	ParticleAnchorWeights = Data.AnchorWeights;
	InvalidateAnchorSampling();
	bExternalAnchors = false;
	bReleased = false;
	bReleaseRequested = false;
	ReleaseTime = 0.0;
	EffectSinceRelease = 0.0;
	ReturnTriggerTime = -1.0;
	PeelStartTime = -1.0;
	ReleasePeelGDF();
	// 晚到的块：每块（同一个块随机数）一项，按晚到哈希从大到小排，阈值每帧按 ReturnLateFraction 现找（FindLatePieces）。
	// 块随机数取 GPU 看到的同一个值：AnchorParams.w − 1（w = 1 + 块随机数，减 1 是精确的）。
	LatePieces.Reset();
	LatePieceParticles = 0;
	if (bAnchored)
	{
		TMap<float, int32> PieceParticles;
		for (const FVector4f& Anchor : Data.AnchorParams)
		{
			if (Anchor.W < 0.5f) continue;
			++PieceParticles.FindOrAdd(FMath::Clamp(Anchor.W - 1.0f, 0.0f, 1.0f));
		}
		LatePieces.Reserve(PieceParticles.Num());
		for (const TPair<float, int32>& Piece : PieceParticles)
		{
			LatePieces.Add({ CSCloth_LateHash01(Piece.Key), Piece.Value });
			LatePieceParticles += Piece.Value;
		}
		LatePieces.Sort([](const FLatePiece& A, const FLatePiece& B) { return A.Hash > B.Hash; });
	}
	WakeTrail.Reset();
	ReleasedAnchorBounds = FBox(ForceInit);
	bFluidResetPending = true;

	FCSClothGpuStateRef NewState = MakeShared<FCSClothGpuState, ESPMode::ThreadSafe>();
	FCSMeshResidentRef ResidentRef = TargetMesh->GetResident();
	ENQUEUE_RENDER_COMMAND(CSClothSetup)(
		[NewState, ResidentRef, Data = MoveTemp(Data)](FRHICommandListImmediate& RHICmdList)
		{
			CSClothRender::InitState_RenderThread(RHICmdList, *NewState, Data, *ResidentRef);
		});

	TArray<FTransform> GroupTransforms;
	for (const FPinGroup& Group : PinGroups) GroupTransforms.Add(Group.SetupTransform);
	const FBox ReachBounds = ComputeReachBounds(GroupTransforms);
	if (bUseUpload)
	{
		// The upload published exact counts and rest bounds. The first simulation command is
		// ordered after GPU initialization, so growing those bounds can use the normal async path.
		PublishedBounds = FBox(ForceInit);
		MaybePublishBounds(ReachBounds);
	}
	else
	{
		const FBox Inflated = ReachBounds.ExpandBy(FMath::Max(ReachBounds.GetExtent().GetMax() * 0.25, 10.0));
		const int32 VertexCount = Snapshot.Positions.Num();
		const int32 IndexCount = Snapshot.Indices.Num();
		TargetMesh->EditMeshSync([Inflated, VertexCount, IndexCount](FCSMeshEditContext& Context)
		{
			Context.SetWorldBounds(Inflated);
			Context.SetKnownCounts(VertexCount, IndexCount);
		});
		PublishedBounds = Inflated;
	}

	ExpectedGeneration = TargetMesh->GetGeneration();
	ExpectedAllocationGeneration = Resident->AllocationGeneration;
	GpuState = MoveTemp(NewState);
	// 新的 GPU 状态里还没有蒙皮数据：下一帧重传。
	bSkinUploadPending = HasAnchorSkinning();

	// 画这张网格的渲染组件：布每帧变形而变换不动，VSM 的缓存页按变换失效、不会自己发现 —— 标 Always，
	// 否则影子停在 rest 姿态上。只管同一个宿主上的组件；别处借这张网格显示的，由那边自己标。
	if (AActor* Owner = GetOwner())
	{
		TInlineComponentArray<UCSMeshRenderComponent*> RenderComponents(Owner);
		for (UCSMeshRenderComponent* Render : RenderComponents)
		{
			if (Render->GetGpuMesh() != TargetMesh
				|| Render->ShadowCacheInvalidationBehavior == EShadowCacheInvalidationBehavior::Always) continue;
			Render->ShadowCacheInvalidationBehavior = EShadowCacheInvalidationBehavior::Always;
			Render->MarkRenderStateDirty();
		}
	}

	UE_LOG(LogCSCloth, Log, TEXT("[CSCloth] %s: %d particles (%d pinned, %d anchored), %d stretch / %d bend / %d glue / %d tether constraints, %.3f kg, %.2f MiB."),
		*GetPathName(), SetupStats.NumParticles, SetupStats.NumPinned, SetupStats.NumAnchored, SetupStats.NumStretch, SetupStats.NumBend,
		SetupStats.NumGlue, SetupStats.NumTether, SetupStats.TotalMassKg, double(RequiredBytes) / (1024.0 * 1024.0));
	return true;
}

bool UCSClothSimComponent::ResetToRestPose()
{
	if (!IsSimulationReady() || PinGroups.Num() == 0) return false;
	if (!ValidateTargetMesh()) return false;

	// rest 形状跟着宿主当前的变换摆：宿主自 setup 以来挪过的话，布回到「挂在宿主现在位置上」的 rest 姿态，
	// 而不是 setup 时的老地方（那样下一帧钉点会被拽回宿主身边）。
	const FTransform HostNow = ResolvePinGroupTransform(PinGroups[0]);
	const FMatrix HostDelta = CSCloth_SimSpaceDelta(PinGroups[0].SetupTransform, HostNow, SimOrigin);
	TArray<FVector4f> Positions = RestPositionsCopy;
	for (FVector4f& P : Positions)
	{
		const FVector Moved = HostDelta.TransformPosition(FVector(P.X, P.Y, P.Z));
		P = FVector4f(float(Moved.X), float(Moved.Y), float(Moved.Z), P.W);
	}
	for (FPinGroup& Group : PinGroups) Group.PrevTransform = ResolvePinGroupTransform(Group);
	PrevColliderShapes.Reset();

	// 带锚点的布：重置 = 从头再放一次（回到跟随阶段，放开计时归零）。
	if (bAnchored)
	{
		SimulatedTime = 0.0;
		bReleased = false;
		bReleaseRequested = false;
		ReleaseTime = 0.0;
		EffectSinceRelease = 0.0;
		ReturnTriggerTime = -1.0;
		PeelStartTime = -1.0;
		ReleasePeelGDF();
	}
	// 尾流的轨迹按 SimulatedTime 记，身体也回到了起点：旧轨迹作废。
	WakeTrail.Reset();
	ReleasedAnchorBounds = FBox(ForceInit);
	// 流体同样从头来（重播：域按宿主这一轮重设，格子清零）。
	bFluidResetPending = true;

	FCSClothGpuStateRef State = GpuState;
	FCSMeshResidentRef ResidentRef = TargetMesh->GetResident();
	const FVector3f Origin(SimOrigin);
	ENQUEUE_RENDER_COMMAND(CSClothReset)(
		[State, ResidentRef, Origin, Positions = MoveTemp(Positions)](FRHICommandListImmediate& RHICmdList)
		{
			CSClothRender::ResetToPositions_RenderThread(RHICmdList, *State, Positions, *ResidentRef, Origin);
		});
	return true;
}

void UCSClothSimComponent::Halt(const FString& Reason)
{
	if (bHalted) return;
	bHalted = true;
	UE_LOG(LogCSCloth, Warning, TEXT("[CSCloth] %s halted: %s Call SetupFromMeshSync to resume."), *GetPathName(), *Reason);
}

bool UCSClothSimComponent::ValidateTargetMesh()
{
	if (!TargetMesh)
	{
		Halt(TEXT("the target mesh is gone."));
		return false;
	}
	const FCSMeshResident* Resident = TargetMesh->GetResidentPtr();
	if (!Resident || !Resident->IsAllocated())
	{
		Halt(TEXT("the target mesh lost its GPU allocation."));
		return false;
	}
	if (Resident->AllocationGeneration != ExpectedAllocationGeneration)
	{
		Halt(TEXT("the target mesh was reallocated since setup, so the constraints no longer describe its buffers."));
		return false;
	}
	if (Resident->Generation != ExpectedGeneration)
	{
		Halt(TEXT("the target mesh was edited since setup (an operator ran on it), so the constraints no longer describe its geometry."));
		return false;
	}
	return true;
}

void UCSClothSimComponent::AppendColliderShape(const FCSClothCollider& Collider, TArray<FVector4f>& OutShape) const
{
	const AActor* Follow = Collider.FollowActor.Get();
	const FTransform Transform = Follow ? Follow->GetActorTransform() : FTransform::Identity;
	const float Scale = float(Transform.GetMaximumAxisScale());
	const FVector Center = Transform.TransformPosition(Collider.Center) - SimOrigin;
	const FVector Axis = Transform.TransformVectorNoScale(Collider.Axis).GetSafeNormal(UE_SMALL_NUMBER, FVector::UpVector);

	switch (Collider.Type)
	{
	case ECSClothColliderType::Capsule:
	{
		const FVector Half = Axis * double(FMath::Max(Collider.HalfHeight, 0.0f) * Scale);
		const FVector A = Center - Half;
		const FVector B = Center + Half;
		OutShape.Add(FVector4f(float(A.X), float(A.Y), float(A.Z), FMath::Max(Collider.Radius, 0.0f) * Scale));
		OutShape.Add(FVector4f(float(B.X), float(B.Y), float(B.Z), float(CS_CLOTH_COLLIDER_CAPSULE)));
		break;
	}
	case ECSClothColliderType::Plane:
		OutShape.Add(FVector4f(float(Axis.X), float(Axis.Y), float(Axis.Z), float(FVector::DotProduct(Axis, Center))));
		OutShape.Add(FVector4f(0.0f, 0.0f, 0.0f, float(CS_CLOTH_COLLIDER_PLANE)));
		break;
	default:
		OutShape.Add(FVector4f(float(Center.X), float(Center.Y), float(Center.Z), FMath::Max(Collider.Radius, 0.0f) * Scale));
		OutShape.Add(FVector4f(0.0f, 0.0f, 0.0f, float(CS_CLOTH_COLLIDER_SPHERE)));
		break;
	}
}

FBox UCSClothSimComponent::ComputeReachBounds(const TArray<FTransform>& GroupTransforms) const
{
	// 每组：钉住部分 × 当前组变换，外扩挂在这组上的自由粒子能被拉到的最远距离。
	// 连不到钉点的部分（自由落体的布）没有上限可言，按 rest 尺寸放宽 —— 掉出这个范围会被剔除，
	// 那种用法要么加地面碰撞体，要么周期性重新 setup。
	FBox Result(ForceInit);
	for (int32 Group = 0; Group < PinGroupRestBounds.Num() && Group < GroupTransforms.Num() && Group < PinGroups.Num(); ++Group)
	{
		if (!PinGroupRestBounds[Group].IsValid) continue;
		const FMatrix Delta = CSCloth_SimSpaceDelta(PinGroups[Group].SetupTransform, GroupTransforms[Group], SimOrigin);
		const FBox Pinned = FBox(PinGroupRestBounds[Group]).TransformBy(Delta);
		Result += Pinned.ExpandBy(double(PinGroupReach.IsValidIndex(Group) ? PinGroupReach[Group] : 0.0f)).ShiftBy(SimOrigin);
	}
	if (UnanchoredRestBounds.IsValid)
	{
		const FBox Free(UnanchoredRestBounds);
		const FMatrix HostDelta = GroupTransforms.Num() > 0 && PinGroups.Num() > 0
			? CSCloth_SimSpaceDelta(PinGroups[0].SetupTransform, GroupTransforms[0], SimOrigin) : FMatrix::Identity;
		Result += Free.TransformBy(HostDelta).ExpandBy(Free.GetExtent().GetMax() * 2.0 + 200.0).ShiftBy(SimOrigin);
	}
	if (!Result.IsValid && RestBoundsSim.IsValid) Result = FBox(RestBoundsSim).ShiftBy(SimOrigin);
	return Result.ExpandBy(double(CollisionThickness) + 1.0);
}

void UCSClothSimComponent::MaybePublishBounds(const FBox& ReachBounds)
{
	if (!ReachBounds.IsValid || !TargetMesh) return;
	// 还装得下、也没有大出太多（体积 8 倍以内）就不动：包围盒变了要走一次网格编辑，不该每帧都来。
	if (PublishedBounds.IsValid && PublishedBounds.IsInside(ReachBounds)
		&& PublishedBounds.GetVolume() < 8.0 * FMath::Max(ReachBounds.GetVolume(), 1.0)) return;
	if (TargetMesh->IsEditInFlight()) return;   // 别人的异步编辑在途：下一帧再来

	const FBox Inflated = ReachBounds.ExpandBy(FMath::Max(ReachBounds.GetExtent().GetMax() * 0.25, 10.0));
	TWeakObjectPtr<UCSClothSimComponent> WeakThis(this);
	TWeakObjectPtr<UCSMesh> WeakMesh(TargetMesh);
	// 异步编辑：不阻塞，包围盒在完成回调那一跳的游戏线程上落地（与 Generation 同一跳，所以本组件
	// 在回调里把期望的 Generation 跟上，不会把自己的这次编辑误判成「网格被别人改了」）。
	const bool bAccepted = TargetMesh->EditMeshAsync(
		[Inflated](FCSMeshEditContext& Context) { Context.SetWorldBounds(Inflated); },
		[WeakThis, WeakMesh](bool bMeshAlive)
		{
			UCSClothSimComponent* This = WeakThis.Get();
			UCSMesh* Mesh = WeakMesh.Get();
			if (!This || !Mesh || !bMeshAlive || This->TargetMesh != Mesh) return;
			This->ExpectedGeneration = Mesh->GetGeneration();
		});
	if (bAccepted) PublishedBounds = Inflated;
}

void UCSClothSimComponent::UpdateWake(const FVector& Center, float HalfHeight, float FrameDt, FCSClothFrameParams& Params)
{
	// 轨迹点的速度：中心这一帧的位移，按 80 ms 的时间常数平滑 —— 包围盒随四肢摆动一帧一跳，直接差分时尾流跟着抖。
	// 一帧挪得比 TeleportDistance 还远（重播把身体放回起点）当瞬移：旧轨迹作废。
	FWakeSample Sample;
	Sample.Time = SimulatedTime;
	Sample.Center = Center;
	Sample.HalfHeight = FMath::Max(HalfHeight, 0.0f);
	if (WakeTrail.Num() > 0)
	{
		const FWakeSample& Last = WakeTrail.Last();
		const double Dt = SimulatedTime - Last.Time;
		const FVector Step = Center - Last.Center;
		if (Dt > 1e-6 && (TeleportDistance <= 0.0f || Step.Size() <= double(TeleportDistance)))
		{
			const double Blend = 1.0 - FMath::Exp(-Dt / 0.08);
			Sample.Velocity = FMath::Lerp(Last.Velocity, Step / Dt, Blend);
		}
		else
		{
			WakeTrail.Reset();
		}
	}
	WakeTrail.Add(Sample);
	const double History = FMath::Max(double(WakeHistory), 0.05);
	int32 Expired = 0;
	while (Expired < WakeTrail.Num() - 1 && SimulatedTime - WakeTrail[Expired].Time > History) ++Expired;
	if (Expired > 0) WakeTrail.RemoveAt(0, Expired, EAllowShrinking::No);

	Params.WakeGain = FMath::Max(WakeGain, 0.0f);
	Params.WakeRadius = FMath::Max(WakeRadius, 1.0f);
	Params.WakeDecay = FMath::Max(WakeDecay, 0.0f);
	if (!bReleased || !(Params.WakeGain > 0.0f) || WakeTrail.Num() < 2 || !(FrameDt > 0.0f)) return;
	// 均匀取至多 CS_CLOTH_MAX_WAKE_SAMPLES 个，最新的那个一定在里面。
	const int32 Num = WakeTrail.Num();
	const int32 Count = FMath::Min(Num, int32(CS_CLOTH_MAX_WAKE_SAMPLES));
	Params.WakeSamples.Reserve(Count * 2);
	for (int32 K = 0; K < Count; ++K)
	{
		const int32 Index = Num - 1 - int32(int64(K) * int64(Num - 1) / int64(FMath::Max(Count - 1, 1)));
		const FWakeSample& Point = WakeTrail[Index];
		const FVector Sim = Point.Center - SimOrigin;
		Params.WakeSamples.Add(FVector4f(float(Sim.X), float(Sim.Y), float(Sim.Z), float(SimulatedTime - Point.Time)));
		Params.WakeSamples.Add(FVector4f(FVector3f(Point.Velocity), Point.HalfHeight));
	}
}

void UCSClothSimComponent::UpdateFluid(float FrameDt, FCSClothFrameParams& Params)
{
	const int32 NumLayers = FMath::Min(FluidLayers.Num(), 2);
	Params.bFluidField = bFluidField && bAnchored;
	if (!Params.bFluidField || NumLayers == 0)
	{
		// 关着（或没有层）：再开时从头来。场在 shader 里仍按 bFluidField 取流体（没有层时是 0）。
		bFluidResetPending = true;
		return;
	}
	if (bFluidResetPending)
	{
		// 这一轮的域：宿主给的（RunSplit 按这一轮跑过的路），否则围着锚点、四周外扩，底面落在锚点最低处（地面）。
		FBox Domain = FluidDomain;
		if (!Domain.IsValid)
		{
			if (!LastAnchorWorldBounds.IsValid) return;
			const FBox Body = LastAnchorWorldBounds;
			const double Margin = FMath::Max(double(FluidDomainMargin), 0.0);
			Domain = FBox(FVector(Body.Min.X - Margin, Body.Min.Y - Margin, Body.Min.Z), FVector(Body.Max.X + Margin, Body.Max.Y + Margin, Body.Max.Z + Margin));
		}
		const FVector Size = Domain.GetSize();
		auto CountFor = [&Size](double Voxel)
		{
			return FIntVector(FMath::Max(1, FMath::CeilToInt32(Size.X / Voxel)), FMath::Max(1, FMath::CeilToInt32(Size.Y / Voxel)),
				FMath::Max(1, FMath::CeilToInt32(Size.Z / Voxel)));
		};
		double Voxel = FMath::Max(double(FluidVoxelSize), 2.0);
		FIntVector Dims = CountFor(Voxel);
		// 格子太多时放大体素（一层至多 FluidMaxCells 格，每边至多 512 格）。
		while (int64(Dims.X) * int64(Dims.Y) * int64(Dims.Z) > int64(FMath::Max(FluidMaxCells, 4096)) || Dims.GetMax() > 512)
		{
			Voxel *= 1.1;
			Dims = CountFor(Voxel);
		}
		FluidVoxelActive = float(Voxel);
		FluidDims = Dims;
		FluidDomainActive = FBox(Domain.Min, Domain.Min + FVector(Dims) * Voxel);
		FluidTime = 0.0;
		FluidLayerStarted[0] = FluidLayerStarted[1] = false;
		bFluidResetPending = false;
		Params.bFluidReset = true;
	}
	// 域跟着宿主走（bFluidDomainFollow）：按整格挪，流体那边把上一帧的速度与压力错开这么多格读，格子里的空气留在世界里。
	// 刚重建的格子是空的，不用错开。
	Params.FluidShift = FIntVector::ZeroValue;
	if (bFluidDomainFollow && FluidVoxelActive > 0.0f)
	{
		const FVector Size = FluidDomainActive.GetSize();
		const FVector WantMin(FluidDomainFollowPoint.X - 0.5 * Size.X, FluidDomainFollowPoint.Y - 0.5 * Size.Y, FluidDomainFollowPoint.Z);
		const FVector Cells = (WantMin - FluidDomainActive.Min) / double(FluidVoxelActive);
		const FIntVector Shift(FMath::RoundToInt32(Cells.X), FMath::RoundToInt32(Cells.Y), FMath::RoundToInt32(Cells.Z));
		if (Shift != FIntVector::ZeroValue)
		{
			const FVector Move = FVector(Shift) * double(FluidVoxelActive);
			FluidDomainActive = FBox(FluidDomainActive.Min + Move, FluidDomainActive.Max + Move);
			if (!Params.bFluidReset) Params.FluidShift = Shift;
		}
	}
	Params.bFluid = true;
	Params.FluidDims = FluidDims;
	Params.FluidOrigin = FVector3f(FluidDomainActive.Min - SimOrigin);
	Params.FluidSourceVerticalScale = FMath::Clamp(FluidSourceVerticalScale, 0.0f, 1.0f);
	Params.FluidVoxel = FluidVoxelActive;
	Params.FluidDt = FrameDt;
	Params.FluidIterations = FMath::Clamp(FluidPressureIterations, 1, 200);

	// 螺旋线的竖轴过锚点包围盒的中心，脚下是域的底面（Houdini：靶子身体质心的地面投影）。
	const FVector Center = LastAnchorWorldBounds.IsValid ? LastAnchorWorldBounds.GetCenter() : FluidDomainActive.GetCenter();
	const FVector3f HelixBase(FVector(Center.X, Center.Y, FluidDomainActive.Min.Z) - SimOrigin);
	auto MakeHelix = [&HelixBase](const FCSClothHelixForce& Force)
	{
		FCSClothHelixFrame Helix;
		Helix.bEnabled = Force.bEnabled && Force.Scale != 0.0f;
		Helix.Base = HelixBase;
		Helix.Scale = Force.Scale;
		Helix.Follow = Force.Follow;
		Helix.Suction = Force.Suction;
		Helix.Orbit = Force.Orbit;
		Helix.MaxRadius = FMath::Max(Force.MaxRadius, 1.0f);
		Helix.AirResist = FMath::Max(Force.AirResist, 0.0f);
		Helix.Radius = FMath::Max(Force.HelixRadius, 0.0f);
		Helix.Height = FMath::Max(Force.HelixHeight, 1.0f);
		Helix.Twist = Force.HelixTwist;
		Helix.Count = FMath::Clamp(Force.HelixCount, 1, 4);
		Helix.PhaseStep = FMath::DegreesToRadians(Force.HelixPhaseStep);
		Helix.FollowRampStart = FMath::Clamp(Force.FollowRampStart, 0.0f, 1.0f);
		Helix.FollowRampEnd = FMath::Clamp(Force.FollowRampEnd, 0.0f, 1.0f);
		Helix.OrbitRampEnd = FMath::Clamp(Force.OrbitRampEnd, 0.0f, 1.0f);
		Helix.LengthFadeStart = FMath::Clamp(Force.LengthFadeStart, 0.0f, 1.0f);
		Helix.CloseStart = FMath::Clamp(Force.HelixCloseStart, 0.0f, 1.0f);
		Helix.ReachAtBase = FMath::Clamp(Force.ReachAtBase, 0.0f, 1.0f);
		return Helix;
	};

	const float Time = float(FluidTime);
	// 各层的起始按收回时钟（bHoldReturnUntilTriggered）挪：宿主喊得早时绕身体的那层跟着收回段一起提前开始，滞空久时等着。
	// 关着时收回时钟就是 SimulatedTime，这里与 FluidTime 相同。
	const float LayerTime = float(FluidTime + (StepReturnClock - SimulatedTime));
	for (int32 Layer = 0; Layer < NumLayers; ++Layer)
	{
		const FCSClothFluidLayer& Settings = FluidLayers[Layer];
		FCSClothFluidLayerFrame& Frame = Params.FluidLayers[Layer];
		Frame.bActive = Settings.bEnabled && (LayerTime >= Settings.StartTime || FluidLayerStarted[Layer]);
		if (!Frame.bActive) continue;
		Frame.bReset = !FluidLayerStarted[Layer];
		FluidLayerStarted[Layer] = true;
		Frame.bInitFromPrevious = Settings.bInitFromPreviousLayer;
		// 力的曲线资产（ForceCurves）：第 0 层（尾流）的源有键时代替这一层的 SourceScale；第 1 层（绕身体的螺旋烟）的源与螺旋线曲线力
		// 都乘 Swirl（收回段的，按收回时钟取）。
		const FRichCurve* ScaleCurve = Settings.SourceScale.GetRichCurveConst();
		const bool bWakeCurve = Layer == 0 && CSCloth_HasForce(ForceCurves, &UCSClothForceCurves::WakeSource);
		const float SwirlForce = Layer == 1 ? FMath::Max(CSCloth_Force(ForceCurves, &UCSClothForceCurves::Swirl, StepReturnClock), 0.0f) : 1.0f;
		const float SourceScale = bWakeCurve ? CSCloth_Force(ForceCurves, &UCSClothForceCurves::WakeSource, SimulatedTime)
			: ((ScaleCurve && ScaleCurve->GetNumKeys() > 0) ? ScaleCurve->Eval(Time) : 1.0f) * SwirlForce;
		Frame.SourceAmount = FMath::Max(SourceScale, 0.0f) * FMath::Max(Settings.SourceRate, 0.0f) * FrameDt;
		Frame.Disturbance = FMath::Max(Settings.Disturbance, 0.0f);
		Frame.DisturbanceBlock = FMath::Max(Settings.DisturbanceBlockSize, 1.0f);
		// 段号取模：长时间运行也不让 float 的精度耗在时间上。
		Frame.DisturbanceTime = float(FMath::Fmod(FluidTime / double(FMath::Max(Settings.DisturbancePulse, 0.01f)), 4096.0));
		Frame.bDisturbanceUsesDensity = Settings.bDisturbanceUsesDensity;
		Frame.Turbulence = FMath::Max(Settings.Turbulence, 0.0f);
		Frame.TurbulenceFrequency = 1.0f / FMath::Max(Settings.TurbulenceSwirlSize, 1.0f);
		const float Phase = float(FMath::Fmod(FluidTime / double(FMath::Max(Settings.TurbulencePulse, 0.01f)), 256.0));
		Frame.TurbulenceOffset = FVector3f(Phase * 0.37f + 17.0f * float(Layer), Phase * 0.61f, Phase);
		Frame.bTurbulenceUsesDensity = Settings.bTurbulenceUsesDensity;
		Frame.DissipationFactor = FMath::Exp(-FMath::Max(Settings.Dissipation, 0.0f) * FrameDt);
		Frame.Curve = MakeHelix(Settings.CurveForce);
		if (Layer == 1)
		{
			Frame.Curve.Scale *= SwirlForce;
			Frame.Curve.bEnabled = Frame.Curve.bEnabled && Frame.Curve.Scale != 0.0f;
		}
	}
	Params.ParticleCurve = MakeHelix(ParticleCurveForce);
	Params.ParticleCurve.Scale *= CSCloth_Force(ForceCurves, &UCSClothForceCurves::ParticleCurveForce, StepReturnClock);
	Params.ParticleCurve.bEnabled = Params.ParticleCurve.bEnabled && Params.ParticleCurve.Scale != 0.0f;
	FluidTime += FrameDt;
}

bool UCSClothSimComponent::DebugReadbackFluid(int32 Layer, TArray<FVector4f>& OutCells, FIntVector& OutDims, FBox& OutWorldDomain) const
{
	OutWorldDomain = FBox(ForceInit);
	if (!GpuState.IsValid() || !CSClothRender::ReadbackFluidSync(GpuState, Layer, OutCells, OutDims)) return false;
	OutWorldDomain = FluidDomainActive;
	return true;
}

bool UCSClothSimComponent::DebugWriteFluidToFile(int32 Layer, const FString& FilePath) const
{
	TArray<FVector4f> Cells;
	FIntVector Dims;
	FBox Domain;
	if (!DebugReadbackFluid(Layer, Cells, Dims, Domain)) return false;
	TArray<float> Packed;
	Packed.Reserve(7 + Cells.Num() * 4);
	Packed.Add(float(Dims.X));
	Packed.Add(float(Dims.Y));
	Packed.Add(float(Dims.Z));
	Packed.Add(float(Domain.Min.X));
	Packed.Add(float(Domain.Min.Y));
	Packed.Add(float(Domain.Min.Z));
	Packed.Add(FluidVoxelActive);
	for (const FVector4f& Cell : Cells)
	{
		Packed.Add(Cell.X);
		Packed.Add(Cell.Y);
		Packed.Add(Cell.Z);
		Packed.Add(Cell.W);
	}
	const TArrayView64<const uint8> Bytes(reinterpret_cast<const uint8*>(Packed.GetData()), int64(Packed.Num()) * int64(sizeof(float)));
	return FFileHelper::SaveArrayToFile(Bytes, *FilePath);
}

bool UCSClothSimComponent::StepSimulation(float DeltaTime)
{
	SCOPE_CYCLE_COUNTER(STAT_CSCloth_StepSimulation);
	CSV_SCOPED_TIMING_STAT(CSCloth, StepSimulation);
	if (!IsSimulationReady() || bHalted || PinGroups.Num() == 0) return false;
	if (!ValidateTargetMesh()) return false;

	const uint32 NonFinite = GpuState->NonFiniteParticles.load(std::memory_order_relaxed);
	if (NonFinite > 0)
	{
		Halt(FString::Printf(TEXT("%u particles went non-finite (the simulation exploded); their vertices kept the last good pose."), NonFinite));
		return false;
	}

	const float FrameDt = FMath::Min(DeltaTime * FMath::Max(TimeScale, 0.0f), FMath::Max(MaxDeltaTime, 0.001f));
	if (!(FrameDt > 0.0f)) return false;

	FCSClothFrameParams Params;
	// 剥落时可以少解几遍（PeelSubsteps）：松开的布更容易被拉长。
	Params.Substeps = FMath::Clamp((PeelStartTime >= 0.0 && PeelSubsteps > 0) ? PeelSubsteps : Substeps, 1, 32);
	Params.Iterations = FMath::Clamp(Iterations, 1, 8);
	Params.bJacobi = Solver == ECSClothConstraintSolver::Jacobi;
	Params.JacobiRelaxation = FMath::Clamp(JacobiRelaxation, 0.1f, 2.0f);
	Params.SubstepDt = FrameDt / float(Params.Substeps);
	Params.DampingFactor = FMath::Exp(-FMath::Max(Damping, 0.0f) * Params.SubstepDt);
	Params.MaxSpeed = FMath::Max(MaxSpeed, 1.0f);
	Params.Gravity = FVector3f(Gravity);

	SimulatedTime += FrameDt;
	// 收回时钟（bHoldReturnUntilTriggered）：收回段那几条力的曲线与流体各层的起始按它取；关着时就是 SimulatedTime。
	StepReturnClock = ComputeReturnClock();
	// csvprofile 里按效果时间分段看耗时（跟随 / 放开 / 胶断开以后 / 藏起来以后）；同屏几块布时记的是最后 tick 的那块。
	CSV_CUSTOM_STAT(CSCloth, SimulatedTime, float(SimulatedTime), ECsvCustomStatOp::Set);
	// 力的曲线资产（ForceCurves）：噪声风、布的刚度（拉伸与弯曲一起）按倍数改（横轴是重播以来的帧）。
	const float WindForce = FMath::Max(CSCloth_Force(ForceCurves, &UCSClothForceCurves::Wind, SimulatedTime), 0.0f);
	Params.WindVelocity = FVector3f(WindVelocity * double(WindForce));
	Params.WindTurbulence = FMath::Max(WindTurbulence, 0.0f) * WindForce;
	Params.bWind = !Params.WindVelocity.IsNearlyZero() || Params.WindTurbulence > 0.0f;
	Params.WindNoiseFrequency = 1.0f / FMath::Max(WindTurbulenceScale, 1.0f);
	// 噪声的置换表 256 一周期：相位取模，长时间运行也不会把 float 的精度耗在相位上。
	const float Phase = float(FMath::Fmod(SimulatedTime * double(FMath::Max(WindTurbulenceSpeed, 0.0f)), 256.0));
	Params.WindNoiseOffset = FVector3f(Phase, Phase * 0.61f, Phase * 0.37f);
	// 场里的扰动（放开前不起作用：没放开的粒子不进场的那一支）。相位同上取模，方向与风的错开，两份噪声不同步。
	Params.FieldTurbulence = FMath::Max(FieldTurbulence, 0.0f);
	Params.FieldNoiseFrequency = 1.0f / FMath::Max(FieldTurbulenceScale, 1.0f);
	const float FieldPhase = float(FMath::Fmod(SimulatedTime * double(FMath::Max(FieldTurbulenceSpeed, 0.0f)), 256.0));
	Params.FieldNoiseOffset = FVector3f(FieldPhase * 0.53f, FieldPhase * 0.29f, FieldPhase);
	Params.WindNormalDrag = FMath::Max(WindNormalDrag, 0.0f);
	Params.WindTangentialDrag = FMath::Max(WindTangentialDrag, 0.0f);

	// 剥落（StartPeel）：世界重力乘 PeelGravityScale、换成剥落那一下挑的风加噪声扰动（贴着的布有绳拽着，只有剥落的布跟着落、跟着飘）；
	// 剥落了的粒子碰全局距离场。顶点色与贴着的布往外挪由 bWritePeelColors 管，剥之前也写（材质一直按它）。
	const UWorld* PeelWorld = GetWorld();
	if (PeelStartTime >= 0.0)
	{
		const double WorldGravityZ = PeelWorld ? double(PeelWorld->GetGravityZ()) : -980.0;
		Params.Gravity = FVector3f(0.0f, 0.0f, float(WorldGravityZ * double(FMath::Max(PeelGravityScale, 0.0f))));
		Params.WindVelocity = FVector3f(PeelWind);
		Params.WindTurbulence = FMath::Max(PeelWindTurbulence, 0.0f);
		Params.bWind = !Params.WindVelocity.IsNearlyZero() || Params.WindTurbulence > 0.0f;
		// 低频风场：一团 PeelWindScale、相位按 PeelWindGustSpeed 慢慢走，起点每次剥随机 —— 整片布被同一阵风往一边拽。
		Params.WindNoiseFrequency = 1.0f / FMath::Max(PeelWindScale, 10.0f);
		const float GustPhase = float(FMath::Fmod((SimulatedTime - PeelStartTime) * double(FMath::Max(PeelWindGustSpeed, 0.0f)), 256.0));
		Params.WindNoiseOffset = PeelWindSeed + FVector3f(GustPhase, GustPhase * 0.61f, GustPhase * 0.37f);
		// 布兜风的阻力换成剥落的那一份：飞行时的布按 Houdini 的 POP 风只有 0.17/s，剥落的布几乎吹不动。
		Params.WindNormalDrag = FMath::Max(PeelWindNormalDrag, 0.0f);
		Params.WindTangentialDrag = FMath::Max(PeelWindTangentialDrag, 0.0f);
	}
	Params.PeelElapsed = PeelStartTime >= 0.0 ? float(SimulatedTime - PeelStartTime) : -1.0f;
	Params.PeelPuffTime = FMath::Max(PeelPuffTime, 0.0f);
	Params.PeelPuffDistance = FMath::Max(PeelPuffDistance, 0.0f);
	Params.PeelPuffNoiseFrequency = FMath::Max(PeelPuffNoiseFrequency, 0.0f);
	// 锚点处的法线只在剥着、要鼓的时候顺带蒙（SkinAnchorsCS），平时不多算。
	Params.bAnchorNormals = PeelStartTime >= 0.0 && Params.PeelPuffDistance > 0.0f && SkinRefNormals.Num() == SkinRefPositions.Num()
		&& SkinRefNormals.Num() > 0;
	Params.PeelDuration = FMath::Max(PeelDuration, 0.0f);
	Params.PeelSpreadTime = FMath::Max(PeelSpreadTime, 0.0f);
	Params.PeelFadeTime = FMath::Max(PeelFadeTime, 0.01f);
	Params.PeelFastFadeFraction = FMath::Clamp(PeelFastFadeFraction, 0.0f, 1.0f);
	Params.PeelFastFadeScale = FMath::Clamp(PeelFastFadeScale, 0.01f, 1.0f);
	Params.bPeelColors = bWritePeelColors;
	Params.PeelSurfaceOffset = FMath::Max(PeelSurfaceOffset, 0.0f);
	Params.GDFScene = (PeelStartTime >= 0.0 && bPeelGDFUser && PeelWorld) ? PeelWorld->Scene : nullptr;
	Params.GDFThickness = FMath::Max(PeelCollisionThickness, 0.0f);
	Params.GDFFriction = FMath::Clamp(Friction, 0.0f, 1.0f);

	const float ClothForce = FMath::Max(CSCloth_Force(ForceCurves, &UCSClothForceCurves::Cloth, SimulatedTime), 1e-3f);
	Params.StretchCompliance = FMath::Max(StretchCompliance, 0.0f) / ClothForce;
	// 剥落时松开了的布可以被拉长（还贴着的都是运动学的，不受影响）。
	if (PeelStartTime >= 0.0 && PeelStretchCompliance > 0.0f) Params.StretchCompliance = PeelStretchCompliance;
	Params.CompressionCompliance = FMath::Max(CompressionCompliance, 0.0f);
	Params.BendCompliance = FMath::Max(BendCompliance, 0.0f) / ClothForce;
	if (PeelStartTime >= 0.0 && PeelBendCompliance > 0.0f) Params.BendCompliance = PeelBendCompliance;
	Params.TetherCompliance = 0.0f;
	Params.MaxCorrection = FMath::Clamp(MaxCorrection, 0.1f, 100.0f);
	Params.CollisionThickness = FMath::Max(CollisionThickness, 0.0f);
	Params.Friction = FMath::Clamp(Friction, 0.0f, 1.0f);
	Params.SimOrigin = FVector3f(SimOrigin);

	// --- 钉组：上一帧与本帧的 sim 空间变换（相对 setup）
	TArray<FTransform> Now;
	Now.Reserve(PinGroups.Num());
	for (const FPinGroup& Group : PinGroups) Now.Add(ResolvePinGroupTransform(Group));

	const double HostStep = FVector::Dist(PinGroups[0].PrevTransform.GetLocation(), Now[0].GetLocation());
	if (TeleportDistance > 0.0f && HostStep > double(TeleportDistance))
	{
		// 瞬移：自由粒子随宿主刚体搬过去（速度一起转），钉组不在这一帧里扫过中间的路。
		Params.bTeleport = true;
		CSCloth_RowsFromMatrix(CSCloth_SimSpaceDelta(PinGroups[0].PrevTransform, Now[0], SimOrigin), Params.TeleportRows);
		for (int32 Group = 0; Group < PinGroups.Num(); ++Group) PinGroups[Group].PrevTransform = Now[Group];
		PrevColliderShapes.Reset();
	}

	Params.PinTransforms.Reserve(PinGroups.Num() * CS_CLOTH_PIN_GROUP_FLOAT4S);
	for (int32 Group = 0; Group < PinGroups.Num(); ++Group)
	{
		CSCloth_AppendRows(CSCloth_SimSpaceDelta(PinGroups[Group].SetupTransform, PinGroups[Group].PrevTransform, SimOrigin), Params.PinTransforms);
		CSCloth_AppendRows(CSCloth_SimSpaceDelta(PinGroups[Group].SetupTransform, Now[Group], SimOrigin), Params.PinTransforms);
	}

	// --- 碰撞体：上一帧形状 + 本帧形状（数量变了就从本帧形状起步，不在两个不相干的形状之间插值）
	TArray<FVector4f> Shapes;
	Shapes.Reserve(Colliders.Num() * 2);
	for (const FCSClothCollider& Collider : Colliders) AppendColliderShape(Collider, Shapes);
	if (PrevColliderShapes.Num() != Shapes.Num()) PrevColliderShapes = Shapes;
	Params.Colliders.Reserve(Colliders.Num() * CS_CLOTH_COLLIDER_FLOAT4S);
	for (int32 Collider = 0; Collider < Colliders.Num(); ++Collider)
	{
		Params.Colliders.Add(PrevColliderShapes[Collider * 2 + 0]);
		Params.Colliders.Add(PrevColliderShapes[Collider * 2 + 1]);
		Params.Colliders.Add(Shapes[Collider * 2 + 0]);
		Params.Colliders.Add(Shapes[Collider * 2 + 1]);
	}
	PrevColliderShapes = MoveTemp(Shapes);

	// --- 锚点、放开与场（带锚点的布）
	if (bAnchored)
	{
		if (!bReleased && (bReleaseRequested || (ReleaseDelay >= 0.0f && SimulatedTime >= double(ReleaseDelay))))
		{
			bReleased = true;
			bReleaseRequested = false;
			ReleaseTime = SimulatedTime;
			Params.ReleaseState = CS_CLOTH_RELEASE_KICK;
		}
		else
		{
			Params.ReleaseState = bReleased ? CS_CLOTH_RELEASE_FREE : CS_CLOTH_RELEASE_FOLLOW;
		}
		Params.ReleaseKick = ReleaseVelocityScale;

		// 曲线资产（CurveSet）：引用时下面按时间走的曲线、三种力的速度、效果时钟、胶与开口的时刻都从它取，横轴是帧（At 换算）；
		// 否则用组件自己的（横轴是秒）。
		const UCSClothCurveSet* Curves = CurveSet;
		const auto At = [Curves](float Seconds) { return Curves ? Curves->ToFrame(Seconds) : Seconds; };

		// 效果时钟（EffectSpeed，同 Houdini Retime 的 By Speed）：放开后的曲线与时刻都按效果时间取 —— EffectSpeed 对实际时间的
		// 积分（梯形）；场速度再乘这一刻的走速。模拟的步长不动。没有键时效果时间就是实际时间，与原来逐位相同。
		const float RealSince = float(SimulatedTime - ReleaseTime);
		const FRichCurve* PaceCurve = Curves ? Curves->Pace.GetRichCurveConst() : EffectSpeed.GetRichCurveConst();
		const bool bEffectClock = PaceCurve->GetNumKeys() > 0;
		float FieldPace = 1.0f;
		if (bEffectClock && bReleased)
		{
			FieldPace = FMath::Max(PaceCurve->Eval(At(RealSince), 1.0f), 0.0f);
			if (Params.ReleaseState == CS_CLOTH_RELEASE_KICK)
			{
				EffectSinceRelease = 0.0;
			}
			else
			{
				const float PrevPace = FMath::Max(PaceCurve->Eval(At(RealSince - FrameDt), 1.0f), 0.0f);
				EffectSinceRelease += double(FrameDt) * 0.5 * double(PrevPace + FieldPace);
			}
		}
		// Houdini sopsolver 的两行：stiffness = lerp(1000, 0, stiffnesschange)，restlength = lerp(0, noise, clamp(high + 1 − restlengthchange))。
		// 资产里存的是刚度比例（1 − stiffnesschange），没有键时一直是 1；组件的 AnchorStiffnessFade 没有键时绳没有刚度。
		const float Since = (bEffectClock && bReleased) ? float(EffectSinceRelease) : RealSince;
		const FRichCurve* StiffnessCurve = Curves ? Curves->RopeStiffness.GetRichCurveConst() : AnchorStiffnessFade.GetRichCurveConst();
		const float Fade = Curves
			? (StiffnessCurve->GetNumKeys() > 0 ? 1.0f - FMath::Clamp(StiffnessCurve->Eval(At(Since), 1.0f), 0.0f, 1.0f) : 0.0f)
			: FMath::Clamp(StiffnessCurve->Eval(Since, 1.0f), 0.0f, 1.0f);
		// 收回段（AnchorReturn）：这里只交全局进度；每一块在 shader 里按自己的快慢倍数走（AnchorReturnSpeedVariation），
		// 绳长、布的胀缩、旋流都 × (1 − 这一块的进度)，刚度从基础值往 AnchorReturnStiffness 走、再乘这一块的倍数
		// （AnchorStrengthVariation）—— 越收拉力越大，有的条带更硬、先收回。场的阻力不动，条带贴回身上时不会弹。
		// 力的曲线资产（ForceCurves）的拉回进度有键时代替这里（横轴是重播以来的帧，按收回时钟取：bHoldReturnUntilTriggered 时
		// 等宿主喊开始，否则就是实际时间）。
		const FRichCurve* ReturnCurve = Curves ? Curves->Rope.GetRichCurveConst(1) : AnchorReturn.GetRichCurveConst();
		const float Return = FMath::Clamp(CSCloth_HasForce(ForceCurves, &UCSClothForceCurves::RopeReturn)
			? CSCloth_Force(ForceCurves, &UCSClothForceCurves::RopeReturn, StepReturnClock, 0.0f) : ReturnCurve->Eval(At(Since), 0.0f), 0.0f, 1.0f);
		Params.AnchorStiffness = FMath::Max(AnchorMaxStiffness, 0.0f) * (1.0f - Fade);
		Params.AnchorReturnStiffness = FMath::Max(AnchorReturnStiffness, 0.0f);
		Params.AnchorReturn = Return;
		Params.AnchorStrengthSpread = FMath::Max(AnchorStrengthVariation, 1.0f);
		Params.AnchorReturnSpeedSpread = FMath::Max(AnchorReturnSpeedVariation, 1.0f);
		Params.AnchorReturnEase = uint32(ReturnEase);
		Params.ReturnTowDelay = FMath::Clamp(ReturnTowDelay, 0.0f, 0.95f);
		Params.ReturnTowEnd = uint32(ReturnTowEnd);
		Params.TimeSinceRelease = bReleased ? FMath::Max(Since, 0.0f) : 0.0f;
		const FVector2D GlueBreak = Curves
			? FVector2D(Curves->ToSeconds(float(Curves->GlueBreakFrames.X)), Curves->ToSeconds(float(Curves->GlueBreakFrames.Y)))
			: GlueBreakTimeRange;
		Params.GlueBreakMin = float(FMath::Min(GlueBreak.X, GlueBreak.Y));
		Params.GlueBreakMax = float(FMath::Max(GlueBreak.X, GlueBreak.Y));
		Params.GlueRingOpenTime = FMath::Max(Curves ? Curves->ToSeconds(Curves->RingOpenFrame) : GlueRingOpenTime, 0.0f);
		Params.RingOpenStretchKeep = FMath::Clamp(RingOpenStretchKeep, 0.0f, 1.0f);
		Params.bAnchorConstraints = bReleased && (Params.AnchorStiffness > UE_KINDA_SMALL_NUMBER
			|| (Return > 0.0f && Params.AnchorReturnStiffness > UE_KINDA_SMALL_NUMBER));
		// 绳长的节奏（AnchorLengthRamp）：没有键时一放开就是全长。
		const FRichCurve* LengthRamp = Curves ? Curves->Rope.GetRichCurveConst(0) : AnchorLengthRamp.GetRichCurveConst();
		const float LengthScale = LengthRamp->GetNumKeys() > 0 ? FMath::Clamp(LengthRamp->Eval(At(Since), 1.0f), 0.0f, 1.0f) : 1.0f;
		Params.AnchorLengthMin = float(FMath::Max(FMath::Min(AnchorRestLengthRange.X, AnchorRestLengthRange.Y), 0.0)) * LengthScale;
		Params.AnchorLengthMax = float(FMath::Max(FMath::Max(AnchorRestLengthRange.X, AnchorRestLengthRange.Y), 0.0)) * LengthScale;
		Params.AnchorReelIn = AnchorReelIn.GetRichCurveConst()->Eval(Since, 0.0f);
		Params.FieldSwirlSpeed = SwirlSpeed * FieldPace;
		// 往外那一份场（OutwardSpeed × OutwardRamp）：没有键时强度一直是 1；放开前不加。
		const FRichCurve* OutwardCurve = Curves ? Curves->Forces.GetRichCurveConst(1) : OutwardRamp.GetRichCurveConst();
		const float OutwardWeight = OutwardCurve->GetNumKeys() > 0 ? FMath::Clamp(OutwardCurve->Eval(At(Since), 0.0f), 0.0f, 1.0f) : 1.0f;
		const float OutwardMax = Curves ? float(Curves->ForceSpeed.Y) : OutwardSpeed;
		Params.FieldOutwardSpeed = bReleased ? FMath::Max(OutwardMax, 0.0f) * OutwardWeight * FieldPace : 0.0f;
		Params.FieldBlend = (bReleased && FieldDrag > 0.0f) ? 1.0f - FMath::Exp(-FieldDrag * Params.SubstepDt) : 0.0f;
		// Houdini attribwrangle3：布自己的边长按同一条 restlengthchange 胀缩（倍数在 shader 里逐约束算）。
		const float ScaleMin = float(FMath::Max(FMath::Min(ClothRestScaleRange.X, ClothRestScaleRange.Y), 0.01));
		const float ScaleMax = float(FMath::Max(FMath::Max(ClothRestScaleRange.X, ClothRestScaleRange.Y), 0.01));
		Params.bClothRestScale = bReleased && (ScaleMin != 1.0f || ScaleMax != 1.0f);
		Params.ClothRestScaleMin = ScaleMin;
		Params.ClothRestScaleMax = ScaleMax;
		Params.ClothRestScaleBlend = ClothRestScaleRampTime > 0.0f ? FMath::Clamp(Since / ClothRestScaleRampTime, 0.0f, 1.0f) : 1.0f;

		// GPU 蒙皮锚点（SetAnchorSkinning + SetAnchorBones）：每帧只交骨骼矩阵，锚点在 GPU 上蒙皮（SkinAnchorsCS），代替下面的
		// CPU 收集与 0.5 MB 上传。CPU 只为包围盒每 16 个粒子蒙一个（旋涡的轴过它的中心、发布的网格包围盒按它外扩）；打开诊断留底
		// （DebugWriteAnchorsToFile）时另外全量算一份，包围盒照旧只用抽样，录像与平时的结果一样。
		const bool bSkinning = HasAnchorSkinning() && ParticleAnchorSources.Num() == RestPositionsCopy.Num();
		if (bSkinning && bSkinUploadPending)
		{
			TSharedPtr<FCSClothAnchorSkinUpload, ESPMode::ThreadSafe> Upload = MakeShared<FCSClothAnchorSkinUpload, ESPMode::ThreadSafe>();
			Upload->Positions.Reserve(SkinRefPositions.Num());
			for (const FVector3f& Position : SkinRefPositions) Upload->Positions.Add(FVector4f(Position, 0.0f));
			Upload->Normals.Reserve(SkinRefNormals.Num());
			for (const FVector3f& Normal : SkinRefNormals) Upload->Normals.Add(FVector4f(Normal, 0.0f));
			Upload->Influences = SkinInfluences;
			Upload->InfluencesPerVertex = uint32(SkinInfluencesPerVertex);
			const int32 NumParticles = RestPositionsCopy.Num();
			Upload->Sources.SetNumUninitialized(NumParticles);
			Upload->Weights.SetNumUninitialized(NumParticles);
			const auto SourceIndex = [this](int32 Index) { return SkinRefPositions.IsValidIndex(Index) ? uint32(Index) : 0xFFFFFFFFu; };
			for (int32 Particle = 0; Particle < NumParticles; ++Particle)
			{
				const FIntVector Sources = ParticleAnchorSources[Particle];
				const FVector3f Weights = ParticleAnchorWeights[Particle];
				Upload->Sources[Particle] = FUintVector4(SourceIndex(Sources.X), SourceIndex(Sources.Y), SourceIndex(Sources.Z), 0u);
				Upload->Weights[Particle] = FVector4f(Weights.X, Weights.Y, Weights.Z, 0.0f);
			}
			Params.SkinUpload = Upload;
			bSkinUploadPending = false;
		}
		if (bSkinning && bPendingBones)
		{
			CSV_SCOPED_TIMING_STAT(CSCloth, StepSkinBones);
			bExternalAnchors = true;
			Params.bSkinAnchors = true;
			Params.SkinBones.SetNumUninitialized(PendingBones.Num() * 3);
			for (int32 Bone = 0; Bone < PendingBones.Num(); ++Bone)
			{
				const FMatrix44f& M = PendingBones[Bone];
				for (int32 Row = 0; Row < 3; ++Row) Params.SkinBones[Bone * 3 + Row] = FVector4f(M.M[0][Row], M.M[1][Row], M.M[2][Row], M.M[3][Row]);
			}
			FMatrix ToSim = PendingBonesToWorld.ToMatrixWithScale();
			ToSim.M[3][0] -= SimOrigin.X;
			ToSim.M[3][1] -= SimOrigin.Y;
			ToSim.M[3][2] -= SimOrigin.Z;
			for (int32 Row = 0; Row < 3; ++Row)
			{
				Params.AnchorToSim[Row] = FVector4f(float(ToSim.M[0][Row]), float(ToSim.M[1][Row]), float(ToSim.M[2][Row]), float(ToSim.M[3][Row]));
			}
			// 包围盒抽样分块并行（每块自己的包围盒最后取并集，与顺序无关）：串行时游戏线程每帧多 0.2 ms 左右（2026-11-19 实测）。
			// r.CSCloth.AnchorBoundsTable：骨骼矩阵与变换跟上一次逐位相同就沿用上一次的结果（同样的输入、同一个函数）；否则读紧凑表。
			const int32 NumParticles = RestPositionsCopy.Num();
			const int32 SamplesPerChunk = 256;
			const int32 NumSamples = FMath::DivideAndRoundUp(NumParticles, CSCloth_AnchorSampleStride);
			const bool bTable = CSClothRender::SavingsOn(CVarCSClothAnchorBoundsTable.GetValueOnGameThread());
			if (bTable && bAnchorSampleTableDirty) BuildAnchorSampleTable();
			const bool bUseTable = bTable && AnchorSampleRanges.Num() == NumSamples;
			const bool bSameInputs = bTable && bAnchorBoundsCached && AnchorBoundsBones.Num() == PendingBones.Num()
				&& FMemory::Memcmp(AnchorBoundsBones.GetData(), PendingBones.GetData(), PendingBones.Num() * sizeof(FMatrix44f)) == 0
				&& FMemory::Memcmp(&AnchorBoundsToWorld, &PendingBonesToWorld, sizeof(FTransform)) == 0;
			FBox AnchorBounds(ForceInit);
			if (bSameInputs)
			{
				AnchorBounds = AnchorBoundsResult;
				++NumReusedAnchorBounds;
			}
			else
			{
				CSV_SCOPED_TIMING_STAT(CSCloth, StepAnchorBounds);
				const int32 NumChunks = FMath::DivideAndRoundUp(NumSamples, SamplesPerChunk);
				TArray<FBox, TInlineAllocator<32>> ChunkBounds;
				ChunkBounds.Init(FBox(ForceInit), NumChunks);
				ParallelFor(TEXT("CSCloth.SkinAnchorBounds"), NumChunks, 1, [this, &ChunkBounds, NumSamples, SamplesPerChunk, bUseTable](int32 Chunk)
				{
					FBox& Bounds = ChunkBounds[Chunk];
					const int32 End = FMath::Min((Chunk + 1) * SamplesPerChunk, NumSamples);
					for (int32 Sample = Chunk * SamplesPerChunk; Sample < End; ++Sample)
					{
						FVector3f Local;
						bool bSkinned = false;
						if (bUseTable)
						{
							const FUintVector2 Range = AnchorSampleRanges[Sample];
							bSkinned = SkinAnchorSources(AnchorSampleSources.GetData() + Range.X, int32(Range.Y), AnchorSampleInfluences.GetData(),
								PendingBones, Local);
						}
						else
						{
							bSkinned = SkinAnchorCpu(Sample * CSCloth_AnchorSampleStride, PendingBones, Local);
						}
						if (bSkinned) Bounds += PendingBonesToWorld.TransformPosition(FVector(Local));
					}
				});
				for (const FBox& Bounds : ChunkBounds) AnchorBounds += Bounds;
				AnchorBoundsBones = PendingBones;
				AnchorBoundsToWorld = PendingBonesToWorld;
				AnchorBoundsResult = AnchorBounds;
				bAnchorBoundsCached = true;
			}
			if (AnchorBounds.IsValid) LastAnchorWorldBounds = AnchorBounds;
			if (bDebugCaptureAnchors)
			{
				DebugAnchorTargets.SetNumUninitialized(NumParticles);
				ParallelFor(TEXT("CSCloth.DebugSkinAnchors"), NumParticles, 1024, [this](int32 Particle)
				{
					FVector3f Local;
					if (SkinAnchorCpu(Particle, PendingBones, Local))
					{
						const FVector Sim = PendingBonesToWorld.TransformPosition(FVector(Local)) - SimOrigin;
						DebugAnchorTargets[Particle] = FVector4f(float(Sim.X), float(Sim.Y), float(Sim.Z), 0.0f);
					}
					else
					{
						const FVector4f& Rest = RestPositionsCopy[Particle];
						DebugAnchorTargets[Particle] = FVector4f(Rest.X, Rest.Y, Rest.Z, 0.0f);
					}
				});
			}
			bPendingBones = false;
			bPendingAnchors = false;   // 同一帧两条路都交了时以 GPU 蒙皮为准
		}

		// 宿主交了源位置：按每粒子的源与权重收成锚点（double 变换到 sim 空间，大世界坐标下不丢精度）。
		// 5 万粒子单线程 ~0.6 ms（2026-10-28 实测）：分块并行，每块自己的包围盒最后取并集（与顺序无关，结果不变）。
		if (bPendingAnchors && ParticleAnchorSources.Num() == RestPositionsCopy.Num())
		{
			bExternalAnchors = true;
			const int32 NumParticles = RestPositionsCopy.Num();
			constexpr int32 ChunkSize = 2048;
			const int32 NumChunks = FMath::DivideAndRoundUp(NumParticles, ChunkSize);
			TArray<FBox> ChunkBounds;
			ChunkBounds.Init(FBox(ForceInit), NumChunks);
			Params.AnchorTargets.SetNumUninitialized(NumParticles);
			ParallelFor(TEXT("CSCloth.GatherAnchors"), NumChunks, 1, [this, &Params, &ChunkBounds, NumParticles](int32 Chunk)
			{
				FBox& Bounds = ChunkBounds[Chunk];
				const int32 End = FMath::Min((Chunk + 1) * ChunkSize, NumParticles);
				for (int32 Particle = Chunk * ChunkSize; Particle < End; ++Particle)
				{
					const FIntVector Sources = ParticleAnchorSources[Particle];
					const FVector3f Weights = ParticleAnchorWeights[Particle];
					FVector3f Local = FVector3f::ZeroVector;
					float WeightSum = 0.0f;
					for (int32 K = 0; K < 3; ++K)
					{
						if (!PendingAnchorSources.IsValidIndex(Sources[K])) continue;
						Local += PendingAnchorSources[Sources[K]] * Weights[K];
						WeightSum += Weights[K];
					}
					if (WeightSum > UE_KINDA_SMALL_NUMBER)
					{
						const FVector World = PendingAnchorToWorld.TransformPosition(FVector(Local / WeightSum));
						Bounds += World;
						const FVector Sim = World - SimOrigin;
						Params.AnchorTargets[Particle] = FVector4f(float(Sim.X), float(Sim.Y), float(Sim.Z), 0.0f);
					}
					else
					{
						// 没有源的粒子（钉住的那些）：锚点停在 rest 位置，反正它们不读锚点。
						const FVector4f& Rest = RestPositionsCopy[Particle];
						Params.AnchorTargets[Particle] = FVector4f(Rest.X, Rest.Y, Rest.Z, 0.0f);
					}
				}
			});
			FBox AnchorBounds(ForceInit);
			for (const FBox& Bounds : ChunkBounds) AnchorBounds += Bounds;
			if (AnchorBounds.IsValid) LastAnchorWorldBounds = AnchorBounds;
			if (bDebugCaptureAnchors) DebugAnchorTargets = Params.AnchorTargets;
			bPendingAnchors = false;
		}
		Params.bExternalAnchors = bExternalAnchors;
		Params.ArrivalDistance = FMath::Max(ArrivalDistance, 0.0f);
		// 到位遮罩：从喊收回起，回到身上的布在锚点的参考姿态位置写进遮罩（GPU 蒙皮锚点才有参考姿态的源顶点）。
		EnsureArrivalMask();
		if (ArrivalMask)
		{
			Params.ArrivalMaskResource = ArrivalMask->GameThread_GetRenderTargetResource();
			Params.bClearArrivalMask = bArrivalMaskClearPending;
			bArrivalMaskClearPending = false;
			Params.bWriteArrivalMask = IsReturnTriggered();
			Params.ArrivalMaskOrigin = ArrivalMaskOrigin;
			Params.ArrivalMaskInvVoxel = ArrivalMaskInvVoxel;
			Params.ArrivalMaskDims = ArrivalMaskDims;
			Params.ArrivalMaskCols = ArrivalMaskCols;
		}

		// 收回段的旋涡绕竖轴转：轴过锚点包围盒的中心（动画角色），没有外部锚点时过宿主原点。
		const FVector VortexCenter = (bExternalAnchors && LastAnchorWorldBounds.IsValid) ? LastAnchorWorldBounds.GetCenter() : Now[0].GetLocation();
		Params.VortexCenter = FVector3f(VortexCenter - SimOrigin);
		Params.VortexSense = VortexSense;

		// 逐粒子放开（ReleaseSweep；资产里是 ReleaseSweep 那一路，横轴是帧）：没有键时 < 0，全身同一刻放开。放开前全局跟随，不看它。
		// 力的曲线资产（ForceCurves）的放开曲线有键时代替这里。
		const FRichCurve* SweepCurve = Curves ? Curves->ReleaseSweep.GetRichCurveConst() : ReleaseSweep.GetRichCurveConst();
		if (bReleased && ReleaseThresholdOverride >= 0.f)
		{
			Params.ReleaseThreshold = FMath::Clamp(ReleaseThresholdOverride, 0.f, 1.f);
		}
		else if (CSCloth_HasForce(ForceCurves, &UCSClothForceCurves::Release))
		{
			Params.ReleaseThreshold = bReleased ? FMath::Clamp(CSCloth_Force(ForceCurves, &UCSClothForceCurves::Release, SimulatedTime, 0.0f), 0.0f, 1.0f) : -1.0f;
		}
		else
		{
			Params.ReleaseThreshold = (bReleased && SweepCurve->GetNumKeys() > 0)
				? FMath::Clamp(SweepCurve->Eval(At(Since), 0.0f), 0.0f, 1.0f) : -1.0f;
		}
		Params.AnchorNearFraction = FMath::Clamp(AnchorNearFraction, 0.0f, 1.0f);
		Params.ReturnReelRate = FMath::Max(ReturnReelRate, 0.0f);
		Params.ReturnReelSpeed = FMath::Max(ReturnReelSpeed, 0.0f);

		// 跑动尾流：身体中心（外部锚点时是锚点包围盒的中心，否则是 rest 包围盒的中心跟着宿主走）每帧记一个轨迹点。
		const bool bBodyBounds = bExternalAnchors && LastAnchorWorldBounds.IsValid;
		const FVector RestCenterWorld = SimOrigin + FVector(RestBoundsSim.GetCenter());
		const FVector BodyCenter = bBodyBounds ? LastAnchorWorldBounds.GetCenter()
			: Now[0].TransformPosition(PinGroups[0].SetupTransform.InverseTransformPosition(RestCenterWorld));
		const float BodyHalfHeight = bBodyBounds ? float(LastAnchorWorldBounds.GetExtent().Z) : 0.5f * (RestBoundsSim.Max.Z - RestBoundsSim.Min.Z);
		UpdateWake(BodyCenter, BodyHalfHeight, FrameDt, Params);
		// GPU 流体（bFluidField）：域、各层的源与外力；场从此取流体的速度，下面那套程序化的场在 shader 里不编进来。
		UpdateFluid(FrameDt, Params);
		// 收回段跟着身体走（ReturnCarry）：身体此刻的速度就是尾流轨迹最新那个点的（按 80 ms 平滑过的）速度；放开前不加。
		Params.ReturnCarryVelocity = (bReleased && ReturnCarry > 0.0f && WakeTrail.Num() > 0)
			? FVector3f(WakeTrail.Last().Velocity * double(ReturnCarry)) : FVector3f::ZeroVector;
		// 旋涡（bReturnVortexRealTime 时按实际时间、不乘效果时钟的走速）。
		const bool bVortexRealTime = Curves ? Curves->bVortexRealTime : bReturnVortexRealTime;
		const float VortexMax = Curves ? float(Curves->ForceSpeed.X) : ReturnVortexSpeed;
		Params.ReturnVortexSpeed = FMath::Max(VortexMax, 0.0f) * (bVortexRealTime ? 1.0f : FieldPace);
		Params.ReturnVortexLift = ReturnVortexLift * (bVortexRealTime ? 1.0f : FieldPace);
		// 旋涡的全局强度（ReturnVortexRamp）：没有键时 < 0，shader 按每一块的收回进度渐入。
		const FRichCurve* VortexRamp = Curves ? Curves->Forces.GetRichCurveConst(0) : ReturnVortexRamp.GetRichCurveConst();
		Params.ReturnVortexWeight = (bReleased && VortexRamp->GetNumKeys() > 0)
			? FMath::Clamp(VortexRamp->Eval(At(bVortexRealTime ? RealSince : Since), 0.0f), 0.0f, 1.0f) : -1.0f;
		// 下沉场（SinkSpeed × SinkRamp）：没有键时强度一直是 1；放开前不加。
		const FRichCurve* SinkCurve = Curves ? Curves->Forces.GetRichCurveConst(2) : SinkRamp.GetRichCurveConst();
		const float SinkWeight = SinkCurve->GetNumKeys() > 0
			? FMath::Clamp(SinkCurve->Eval(At(Since), 0.0f), 0.0f, 1.0f) : 1.0f;
		const float SinkMax = Curves ? float(Curves->ForceSpeed.Z) : SinkSpeed;
		Params.SinkSpeed = bReleased ? FMath::Max(SinkMax, 0.0f) * SinkWeight * FieldPace : 0.0f;
		// 近约束段（AnchorNearLength；资产里是 m）：没有键时不加；放开前不加。
		const FRichCurve* NearLengthCurve = Curves ? Curves->Rope.GetRichCurveConst(2) : AnchorNearLength.GetRichCurveConst();
		const float NearLengthUnit = Curves ? 100.0f : 1.0f;
		// 力的曲线资产（ForceCurves）的停层距离（cm）有键时代替这里（按收回时钟取，同拉回进度）。
		const bool bHoldCurve = CSCloth_HasForce(ForceCurves, &UCSClothForceCurves::RopeHold);
		if (bHoldCurve)
		{
			Params.AnchorNearLength = bReleased ? FMath::Max(CSCloth_Force(ForceCurves, &UCSClothForceCurves::RopeHold, StepReturnClock, 0.0f), 0.0f) : 0.0f;
		}
		else
		{
			Params.AnchorNearLength = (bReleased && NearLengthCurve->GetNumKeys() > 0)
				? FMath::Max(NearLengthCurve->Eval(At(Since), 0.0f) * NearLengthUnit, 0.0f) : 0.0f;
		}
		Params.bAnchorNearExact = bAnchorNearExact;
		Params.AnchorNearPush = FMath::Clamp(AnchorNearPush, 0.0f, 1.0f);
		Params.AnchorNearCeiling = FMath::Max(AnchorNearCeiling, 0.0f);
		Params.NearSwirlSpeed = FMath::Max(NearSwirlSpeed, 0.0f) * FieldPace;

		// 晚到的块（ReturnLateFraction）：收回时钟往前每 ReturnLateMaxDelay / 32 秒取一次拉回进度与停层距离，第 0 项就是本帧的值；
		// 晚到的块在 shader 里按自己的推迟量插值（CSCloth_PieceTimeline）。只认力的曲线资产给的拉回进度。
		float LateThreshold = 2.0f;
		float LateMaxHash = 2.0f;
		if (bReleased && ReturnLateMaxDelay > 0.0f && CSCloth_HasForce(ForceCurves, &UCSClothForceCurves::RopeReturn)
			&& FindLatePieces(LateThreshold, LateMaxHash) > 0)
		{
			const double Step = double(ReturnLateMaxDelay) / double(CSCloth_ReturnTimelineEntries - 1);
			Params.ReturnTimeline.SetNumUninitialized(CSCloth_ReturnTimelineEntries);
			Params.ReturnTimeline[0] = FVector4f(Return, Params.AnchorNearLength, 0.0f, 0.0f);
			for (int32 Entry = 1; Entry < CSCloth_ReturnTimelineEntries; ++Entry)
			{
				const double Clock = StepReturnClock - Step * double(Entry);
				const float EntryReturn = FMath::Clamp(CSCloth_Force(ForceCurves, &UCSClothForceCurves::RopeReturn, Clock, 0.0f), 0.0f, 1.0f);
				const float EntryHold = bHoldCurve ? FMath::Max(CSCloth_Force(ForceCurves, &UCSClothForceCurves::RopeHold, Clock, 0.0f), 0.0f)
					: Params.AnchorNearLength;
				Params.ReturnTimeline[Entry] = FVector4f(EntryReturn, EntryHold, 0.0f, 0.0f);
			}
			Params.ReturnLateStep = float(Step);
			Params.ReturnLateThreshold = LateThreshold;
			Params.ReturnLateInvRange = 1.0f / FMath::Max(LateMaxHash - LateThreshold, 1e-6f);
			Params.ReturnLateMaxDelay = ReturnLateMaxDelay;
			Params.ReturnLateShape = FMath::Max(ReturnLateShape, 1.0f);
		}

		// 世界里静止的空气与牵引（暗影飞跃）：放开以后才有。喊了收回以后 HostCarryReturnBlend 秒里所有的布渐渐都跟着宿主走。
		Params.bStillWorldAir = bStillWorldAir && bReleased;
		Params.HostVelocity = FVector3f(HostVelocity);
		Params.HostCarryInner = FMath::Max(float(HostCarryRadius.X), 0.0f);
		Params.HostCarryOuter = FMath::Max(float(HostCarryRadius.Y), Params.HostCarryInner + 1.0f);
		Params.HostCarryFloor = ReturnTriggerTime < 0.0 ? 0.0f
			: (HostCarryReturnBlend > 0.0f ? FMath::Clamp(float((SimulatedTime - ReturnTriggerTime) / double(HostCarryReturnBlend)), 0.0f, 1.0f) : 1.0f);
		Params.LeashSpeed = bReleased ? FMath::Max(LeashSpeed, 0.0f) : 0.0f;
		Params.LeashStart = FMath::Max(float(LeashRange.X), 0.0f);
		Params.LeashInvRange = 1.0f / FMath::Max(float(LeashRange.Y) - Params.LeashStart, 1.0f);
		Params.LeashJitter = FMath::Max(LeashJitter, 0.0f);
	}

	// 场的可视化（UCSClothFlowArrowsComponent 盯着这个组件时）：记下这一帧交给 GPU 的场参数，箭头在 CPU 上按同一套算式取流向。
	// 流体（bFluidField）在 GPU 上，CPU 这份算式算不出来：箭头不画。
	CSClothAirField::Record(this, bAnchored && bReleased && Params.FieldBlend > 0.0f && !Params.bFluidField, SimOrigin,
		(bExternalAnchors && LastAnchorWorldBounds.IsValid) ? LastAnchorWorldBounds : FBox(ForceInit), Params);

	// 宿主上画这张网格的渲染组件全都藏着（RunSplit 拼回后换成原身体）：上面的时钟、放开、曲线、钉组变换照常往前走，谁读组件的
	// 时间都不受影响，只是这一帧不交给 GPU。放开那一下、瞬移、蒙皮数据的一次性上传只在这一帧有，照交。藏着期间布停在原处，
	// 再显示出来时从那里接着算（重播会先复位）。r.CSCloth.SkipHidden 0 = 照算。
	const bool bSkipGpu = CSClothRender::SavingsOn(CVarCSClothSkipHidden.GetValueOnGameThread())
		&& Params.ReleaseState != CS_CLOTH_RELEASE_KICK && !Params.bTeleport && !Params.SkinUpload.IsValid()
		&& !CSCloth_IsMeshShown(GetOwner(), TargetMesh);
	// 交错 A/B（r.CSCloth.ABTestPeriod）：这一帧参加 A/B 的开关（值为 1 的那些）是开还是关，csvprofile 按它分组。
	if (CSClothRender::IsABTestActive())
	{
		CSV_CUSTOM_STAT(CSCloth, ABSavings, CSClothRender::SavingsOn(1) ? 1 : 0, ECsvCustomStatOp::Set);
	}
	if (bSkipGpu)
	{
		INC_DWORD_STAT(STAT_CSCloth_HiddenSkips);
	}
	else
	{
		CSV_SCOPED_TIMING_STAT(CSCloth, StepEnqueue);
		FCSClothGpuStateRef State = GpuState;
		FCSMeshResidentRef ResidentRef = TargetMesh->GetResident();
		ENQUEUE_RENDER_COMMAND(CSClothSimulate)(
			[State, ResidentRef, Params = MoveTemp(Params)](FRHICommandListImmediate& RHICmdList)
			{
				CSClothRender::SimulateFrame_RenderThread(RHICmdList, *State, Params, *ResidentRef);
			});
	}

	for (int32 Group = 0; Group < PinGroups.Num(); ++Group) PinGroups[Group].PrevTransform = Now[Group];
	CSV_SCOPED_TIMING_STAT(CSCloth, StepPublishBounds);
	if (bAnchored && bExternalAnchors && LastAnchorWorldBounds.IsValid)
	{
		// 外部锚点（动画角色）：包围盒 = 锚点的包围盒，放开后外扩绳长再加自由阶段能飞出去的余量。放开以后身体可能跑开（RunSplit），
		// 布落在它跑过的路上：罩住放开以来锚点包围盒的并。
		const double Reach = bReleased ? FMath::Max(AnchorRestLengthRange.X, AnchorRestLengthRange.Y) + 300.0 : 20.0;
		if (bReleased) ReleasedAnchorBounds += LastAnchorWorldBounds;
		else ReleasedAnchorBounds = FBox(ForceInit);
		MaybePublishBounds((bReleased ? ReleasedAnchorBounds : LastAnchorWorldBounds).ExpandBy(Reach));
	}
	else
	{
		MaybePublishBounds(ComputeReachBounds(Now));
	}
	return true;
}

void UCSClothSimComponent::ReleaseSimulation()
{
	CSClothAirField::Forget(this);
	if (GpuState.IsValid())
	{
		// 最后一份引用交给渲染线程放：状态里的回读对象只能在那边删（排在已入队的帧命令之后）。
		ENQUEUE_RENDER_COMMAND(CSClothRelease)(
			[State = MoveTemp(GpuState)](FRHICommandListImmediate&) mutable
			{
				State.Reset();
			});
	}
	GpuState.Reset();
	SetupStats = FSetupStats();
	PinGroups.Reset();
	PinGroupRestBounds.Reset();
	PinGroupReach.Reset();
	RestPositionsCopy.Reset();
	TriangleParticlesCopy.Reset();
	PrevColliderShapes.Reset();
	ParticleAnchorSources.Reset();
	ParticleAnchorWeights.Reset();
	InvalidateAnchorSampling();
	LastAnchorWorldBounds = FBox(ForceInit);
	bAnchored = false;
	bReleased = false;
	bReleaseRequested = false;
	bExternalAnchors = false;
}

bool UCSClothSimComponent::ReadbackParticlesSync(TArray<FVector4f>& OutWorldPositions) const
{
	if (!GpuState.IsValid() || !CSClothRender::ReadbackParticlesSync(GpuState, OutWorldPositions)) return false;
	for (FVector4f& P : OutWorldPositions)
	{
		const FVector World = FVector(P.X, P.Y, P.Z) + SimOrigin;
		P = FVector4f(float(World.X), float(World.Y), float(World.Z), P.W);
	}
	return true;
}

bool UCSClothSimComponent::DebugWriteParticlesToFile(const FString& FilePath) const
{
	TArray<FVector4f> Particles;
	if (!ReadbackParticlesSync(Particles)) return false;
	TArray<float> Packed;
	Packed.SetNumUninitialized(Particles.Num() * 3);
	for (int32 Index = 0; Index < Particles.Num(); ++Index)
	{
		Packed[Index * 3 + 0] = Particles[Index].X;
		Packed[Index * 3 + 1] = Particles[Index].Y;
		Packed[Index * 3 + 2] = Particles[Index].Z;
	}
	const TArrayView64<const uint8> Bytes(reinterpret_cast<const uint8*>(Packed.GetData()), int64(Packed.Num()) * int64(sizeof(float)));
	return FFileHelper::SaveArrayToFile(Bytes, *FilePath);
}

bool UCSClothSimComponent::DebugWriteAnchorsToFile(const FString& FilePath)
{
	bDebugCaptureAnchors = true;
	if (DebugAnchorTargets.Num() != RestPositionsCopy.Num() || DebugAnchorTargets.IsEmpty()) return false;
	TArray<float> Packed;
	Packed.SetNumUninitialized(DebugAnchorTargets.Num() * 3);
	for (int32 Index = 0; Index < DebugAnchorTargets.Num(); ++Index)
	{
		const FVector World = FVector(DebugAnchorTargets[Index].X, DebugAnchorTargets[Index].Y, DebugAnchorTargets[Index].Z) + SimOrigin;
		Packed[Index * 3 + 0] = float(World.X);
		Packed[Index * 3 + 1] = float(World.Y);
		Packed[Index * 3 + 2] = float(World.Z);
	}
	const TArrayView64<const uint8> Bytes(reinterpret_cast<const uint8*>(Packed.GetData()), int64(Packed.Num()) * int64(sizeof(float)));
	return FFileHelper::SaveArrayToFile(Bytes, *FilePath);
}

bool UCSClothSimComponent::DebugWriteParticleParamsToFile(const FString& FilePath) const
{
	TArray<FVector4f> AnchorParams;
	TArray<FVector4f> FieldDirs;
	if (!GpuState.IsValid() || !CSClothRender::ReadbackAnchorDataSync(GpuState, AnchorParams, FieldDirs)) return false;
	TArray<FVector4f> Packed;
	Packed.SetNumUninitialized(AnchorParams.Num() * 2);
	for (int32 Index = 0; Index < AnchorParams.Num(); ++Index)
	{
		Packed[Index * 2 + 0] = AnchorParams[Index];
		Packed[Index * 2 + 1] = FieldDirs[Index];
	}
	const TArrayView64<const uint8> Bytes(reinterpret_cast<const uint8*>(Packed.GetData()), int64(Packed.Num()) * int64(sizeof(FVector4f)));
	return FFileHelper::SaveArrayToFile(Bytes, *FilePath);
}

namespace
{
const FRuntimeFloatCurve* CSClothSimComponent_FindCurve(const UCSClothSimComponent* Component, FName CurveName)
{
	const FStructProperty* Property = CastField<FStructProperty>(UCSClothSimComponent::StaticClass()->FindPropertyByName(CurveName));
	if (!Property || Property->Struct != FRuntimeFloatCurve::StaticStruct()) return nullptr;
	return Property->ContainerPtrToValuePtr<FRuntimeFloatCurve>(Component);
}
}

bool UCSClothSimComponent::DebugSetCurveKeys(FName CurveName, const TArray<FVector2D>& Keys)
{
	FRuntimeFloatCurve* Curve = const_cast<FRuntimeFloatCurve*>(CSClothSimComponent_FindCurve(this, CurveName));
	if (!Curve) return false;
	FRichCurve* Rich = Curve->GetRichCurve();
	Rich->Reset();
	for (const FVector2D& Key : Keys)
	{
		Rich->SetKeyInterpMode(Rich->AddKey(float(Key.X), float(Key.Y)), RCIM_Linear);
	}
	return true;
}

TArray<FVector2D> UCSClothSimComponent::DebugGetCurveKeys(FName CurveName) const
{
	TArray<FVector2D> Keys;
	if (const FRuntimeFloatCurve* Curve = CSClothSimComponent_FindCurve(this, CurveName))
	{
		for (auto It = Curve->GetRichCurveConst()->GetKeyIterator(); It; ++It)
		{
			Keys.Add(FVector2D(It->Time, It->Value));
		}
	}
	return Keys;
}

bool UCSClothSimComponent::DebugWriteGlueToFile(const FString& FilePath) const
{
	const TArrayView64<const uint8> Bytes(reinterpret_cast<const uint8*>(GlueRecordsCopy.GetData()),
		int64(GlueRecordsCopy.Num()) * int64(sizeof(FUintVector4)));
	return FFileHelper::SaveArrayToFile(Bytes, *FilePath);
}

float UCSClothSimComponent::GetEffectTimeSinceRelease() const
{
	if (!bReleased) return 0.0f;
	const FRichCurve* Pace = CurveSet ? CurveSet->Pace.GetRichCurveConst() : EffectSpeed.GetRichCurveConst();
	return Pace->GetNumKeys() > 0 ? float(EffectSinceRelease) : float(SimulatedTime - ReleaseTime);
}

void UCSClothSimComponent::TriggerReturn()
{
	// 记下这一刻：下一步起收回时钟 = 收回段开始 + (SimulatedTime − 它)。到位遮罩从这一刻起重新累积（起跳时布本来就在身上，不算）。
	if (ReturnTriggerTime < 0.0)
	{
		ReturnTriggerTime = SimulatedTime;
		bArrivalMaskClearPending = true;
	}
}

void UCSClothSimComponent::EnsureArrivalMask()
{
	if (!bWriteArrivalMask || SkinRefPositions.IsEmpty() || ArrivalMask) return;
	// 参考姿态（骨骼网格 LOD 0 的 rest 顶点）的包围盒外扩两个体素；每边最多约 250 个体素、整张图不超过 4096²，超了就放大体素。
	FBox3f Bounds(ForceInit);
	for (const FVector3f& Position : SkinRefPositions) Bounds += Position;
	const FVector3f Size = Bounds.GetSize();
	float Voxel = FMath::Max(FMath::Max(ArrivalMaskVoxelSize, 0.5f), FMath::Max3(Size.X, Size.Y, Size.Z) / 250.0f);
	FIntVector Dims;
	int32 Cols = 1;
	int32 Rows = 1;
	for (int32 Attempt = 0; Attempt < 16; ++Attempt)
	{
		Dims = FIntVector(FMath::CeilToInt(Size.X / Voxel) + 4, FMath::CeilToInt(Size.Y / Voxel) + 4, FMath::CeilToInt(Size.Z / Voxel) + 4);
		// Z 切片排成接近正方形的一张图。
		Cols = FMath::Clamp(FMath::RoundToInt(FMath::Sqrt(float(Dims.Z) * float(Dims.Y) / float(Dims.X))), 1, Dims.Z);
		Rows = FMath::DivideAndRoundUp(Dims.Z, Cols);
		if (Dims.X * Cols <= 4096 && Dims.Y * Rows <= 4096) break;
		Voxel *= 1.25f;
	}
	ArrivalMaskOrigin = Bounds.Min - FVector3f(2.0f * Voxel);
	ArrivalMaskInvVoxel = 1.0f / Voxel;
	ArrivalMaskDims = Dims;
	ArrivalMaskCols = Cols;
	UTextureRenderTarget2D* Target = NewObject<UTextureRenderTarget2D>(this, NAME_None, RF_Transient);
	Target->RenderTargetFormat = RTF_R8;
	Target->bCanCreateUAV = true;
	Target->bAutoGenerateMips = false;
	Target->ClearColor = FLinearColor::Black;
	Target->AddressX = TA_Clamp;
	Target->AddressY = TA_Clamp;
	Target->InitAutoFormat(Dims.X * Cols, Dims.Y * Rows);
	Target->UpdateResourceImmediate(true);
	ArrivalMask = Target;
	bArrivalMaskClearPending = true;
	UE_LOG(LogCSCloth, Log, TEXT("[CSCloth] %s: arrival mask %d x %d x %d voxels of %.2f cm in a %d x %d target."), *GetPathName(),
		Dims.X, Dims.Y, Dims.Z, Voxel, Dims.X * Cols, Dims.Y * Rows);
}

bool UCSClothSimComponent::GetArrivalMaskParameters(FLinearColor& OutOrigin, FLinearColor& OutLayout) const
{
	OutOrigin = FLinearColor(ArrivalMaskOrigin.X, ArrivalMaskOrigin.Y, ArrivalMaskOrigin.Z, ArrivalMaskInvVoxel);
	OutLayout = FLinearColor(float(ArrivalMaskDims.X), float(ArrivalMaskDims.Y), float(ArrivalMaskDims.Z), float(ArrivalMaskCols));
	return ArrivalMask != nullptr;
}

double UCSClothSimComponent::ComputeReturnClock() const
{
	if (!bHoldReturnUntilTriggered) return SimulatedTime;
	const double Start = double(GetReturnStartTime());
	if (ReturnTriggerTime >= 0.0) return Start + FMath::Max(SimulatedTime - ReturnTriggerTime, 0.0);
	// 还没喊：停在收回段开始前半帧（曲线横轴的半帧）—— 阶跃的 ParticleCurveForce 在开始那一帧才跳到 1。
	const double Half = ForceCurves ? 0.5 / double(FMath::Max(ForceCurves->FrameRate, 1.0f)) : 0.0;
	return FMath::Min(SimulatedTime, FMath::Max(Start - Half, 0.0));
}

float UCSClothSimComponent::GetReturnStartTime() const
{
	const FRichCurve* Rich = ForceCurves ? ForceCurves->RopeReturn.GetRichCurveConst() : nullptr;
	if (!Rich || Rich->GetNumKeys() == 0) return 0.0f;
	return Rich->GetFirstKey().Time / FMath::Max(ForceCurves->FrameRate, 1.0f);
}

float UCSClothSimComponent::GetReturnEndTime() const
{
	float End = GetReturnStartTime();
	if (ForceCurves)
	{
		const float Fps = FMath::Max(ForceCurves->FrameRate, 1.0f);
		for (const FRuntimeFloatCurve* Curve : { &ForceCurves->RopeReturn, &ForceCurves->RopeHold })
		{
			const FRichCurve* Rich = Curve->GetRichCurveConst();
			if (Rich && Rich->GetNumKeys() > 0) End = FMath::Max(End, Rich->GetLastKey().Time / Fps);
		}
	}
	float LateFraction = 0.0f;
	if (GetLatePieceCount(LateFraction) > 0) End += FMath::Max(ReturnLateMaxDelay, 0.0f);
	return End;
}

int32 UCSClothSimComponent::FindLatePieces(float& OutThreshold, float& OutMaxHash, int32* OutParticles) const
{
	OutThreshold = 2.0f;
	OutMaxHash = 2.0f;
	if (OutParticles) *OutParticles = 0;
	const float Fraction = FMath::Clamp(ReturnLateFraction, 0.0f, 1.0f);
	if (!(Fraction > 0.0f) || LatePieces.Num() == 0 || LatePieceParticles <= 0) return 0;
	// 从哈希最大的块往下数，粒子数凑到比例为止（多一块、少一块取离比例近的那个）。
	const double Target = double(Fraction) * double(LatePieceParticles);
	int32 Count = 0;
	int64 Sum = 0;
	while (Count < LatePieces.Num() && double(Sum) < Target)
	{
		const int64 Next = Sum + LatePieces[Count].Particles;
		if (double(Next) > Target && Target - double(Sum) < double(Next) - Target) break;
		Sum = Next;
		++Count;
	}
	if (Count == 0) return 0;
	// 哈希大于阈值的块晚到：阈值取第一块不晚到的哈希（全部都晚到时取 −1）。哈希相同的几块（几乎不会有）一起算进或一起算出。
	OutMaxHash = LatePieces[0].Hash;
	OutThreshold = Count < LatePieces.Num() ? LatePieces[Count].Hash : -1.0f;
	int32 Late = 0;
	int32 Particles = 0;
	for (const FLatePiece& Piece : LatePieces)
	{
		if (!(Piece.Hash > OutThreshold)) break;
		++Late;
		Particles += Piece.Particles;
	}
	if (OutParticles) *OutParticles = Particles;
	return OutMaxHash > OutThreshold ? Late : 0;
}

int32 UCSClothSimComponent::GetLatePieceCount(float& OutParticleFraction) const
{
	float Threshold, MaxHash;
	int32 Particles = 0;
	const int32 Late = FindLatePieces(Threshold, MaxHash, &Particles);
	OutParticleFraction = LatePieceParticles > 0 ? float(double(Particles) / double(LatePieceParticles)) : 0.0f;
	return Late;
}

void UCSClothSimComponent::StartPeel()
{
	if (PeelStartTime >= 0.0 || !bAnchored) return;
	PeelStartTime = SimulatedTime;
	if (PeelPuffDistance > 0.0f && SkinRefNormals.Num() != SkinRefPositions.Num())
	{
		UE_LOG(LogCSCloth, Log, TEXT("[CSCloth] %s: peel puff needs the skinned rest normals (SetAnchorSkinning RefNormals); the cloth will not puff out."),
			*GetPathName());
	}
	// 风往哪边吹每次随机（略微往上托一点，飘得开）。
	const double Yaw = FMath::FRandRange(0.0, 2.0 * UE_DOUBLE_PI);
	PeelWind = FVector(FMath::Cos(Yaw), FMath::Sin(Yaw), 0.15) * double(FMath::Max(PeelWindSpeed, 0.0f))
		+ FVector(0.0, 0.0, double(FMath::Max(PeelWindLift, 0.0f)));
	PeelWindSeed = FVector3f(FMath::FRandRange(0.0f, 100.0f), FMath::FRandRange(0.0f, 100.0f), FMath::FRandRange(0.0f, 100.0f));
	if (bPeelGlobalDistanceField && !bPeelGDFUser)
	{
		CSClothGDF::AddUser();
		bPeelGDFUser = true;
	}
}

void UCSClothSimComponent::ReleasePeelGDF()
{
	if (!bPeelGDFUser) return;
	CSClothGDF::RemoveUser();
	bPeelGDFUser = false;
}

float UCSClothSimComponent::GetArrivedFraction() const
{
	if (!GpuState.IsValid() || !(ArrivalDistance > 0.0f)) return -1.0f;
	// 先读总数（acquire）再读到位数：渲染线程是先存到位数、再 release 存总数。
	const uint32 Anchored = GpuState->AnchoredCorners.load(std::memory_order_acquire);
	const uint32 Arrived = GpuState->ArrivedCorners.load(std::memory_order_relaxed);
	return Anchored > 0 ? FMath::Clamp(float(double(Arrived) / double(Anchored)), 0.0f, 1.0f) : -1.0f;
}

bool UCSClothSimComponent::GetClothOffsetFromAnchors(FVector& OutOffset) const
{
	OutOffset = FVector::ZeroVector;
	if (!GpuState.IsValid() || !(ArrivalDistance > 0.0f)) return false;
	// 先读样本数（acquire）再读三个和：渲染线程是先存和、再 release 存样本数。
	const uint32 Samples = GpuState->OffsetSamples.load(std::memory_order_acquire);
	if (Samples == 0) return false;
	const double Scale = 1.0 / (double(CS_CLOTH_OFFSET_SCALE) * double(Samples));
	OutOffset = FVector(double(GpuState->OffsetSumX.load(std::memory_order_relaxed)), double(GpuState->OffsetSumY.load(std::memory_order_relaxed)),
		double(GpuState->OffsetSumZ.load(std::memory_order_relaxed))) * Scale;
	return true;
}

bool UCSClothSimComponent::DebugWriteTrianglesToFile(const FString& FilePath) const
{
	if (TriangleParticlesCopy.Num() == 0) return false;
	const TArrayView64<const uint8> Bytes(reinterpret_cast<const uint8*>(TriangleParticlesCopy.GetData()),
		int64(TriangleParticlesCopy.Num()) * int64(sizeof(uint32)));
	return FFileHelper::SaveArrayToFile(Bytes, *FilePath);
}

void UCSClothSimComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
	if (!bSimulate) return;
	const UWorld* World = GetWorld();
	if (!World || (!World->IsGameWorld() && !bSimulateInEditor)) return;
	// 暂停（CSCloth.Pause / Step / PauseAt）：这一帧不步进，布与流体停在原处、照样画；单步时步长换成固定的 1/60 s。
	if (!CSClothPause::Advance(DeltaTime)) return;
	StepSimulation(DeltaTime);
	// 剥完、碎完了：不再要全局距离场（布本身留着，由宿主决定什么时候拆）。
	if (bPeelGDFUser && IsPeelFinished()) ReleasePeelGDF();
}

void UCSClothSimComponent::OnComponentDestroyed(bool bDestroyingHierarchy)
{
	ReleasePeelGDF();
	ReleaseSimulation();
	Super::OnComponentDestroyed(bDestroyingHierarchy);
}

void UCSClothSimComponent::BeginDestroy()
{
	ReleasePeelGDF();
	ReleaseSimulation();
	Super::BeginDestroy();
}

#if WITH_EDITOR
void UCSClothSimComponent::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	// 只有 setup 用掉的属性需要重建；柔度、风、碰撞体这些每帧上传，下一帧就生效，布不会被重置。
	const FName Changed = PropertyChangedEvent.MemberProperty ? PropertyChangedEvent.MemberProperty->GetFName() : NAME_None;
	if (!CSCloth_IsSetupProperty(Changed) || !TargetMesh) return;

	// setup 以网格此刻的姿态为 rest：先把网格摆回 rest，再重建，免得把摆到一半的形状当成新的 rest。
	if (IsSimulationReady() && !bHalted) ResetToRestPose();
	SetupFromMeshSync();
}

void UCSClothSimComponent::PostEditUndo()
{
	Super::PostEditUndo();
	// 只在已经跑起来时重建：还没 setup 的组件（宿主 actor 的首帧 tick 会建）不该被撤销抢先 setup。
	if (!IsSimulationReady()) return;
	if (!bHalted) ResetToRestPose();
	SetupFromMeshSync();
}
#endif
