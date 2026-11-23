#include "CSClothSimComponent.h"

#include "CSClothCurveSet.h"
#include "CSClothSimRender.h"
#include "CSGpuMemoryBudget.h"
#include "CSGpuMeshTypes.h"
#include "CSClothLayout.ush"   // CS_CLOTH_*（与 CSClothSim.usf 同一份）
#include "CSMesh.h"
#include "CSMeshRenderComponent.h"

#include "Async/ParallelFor.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Misc/FileHelper.h"
#include "RenderingThread.h"
#include "UObject/UnrealType.h"   // FPropertyChangedEvent

static_assert(uint32(ECSClothReturnTowEnd::SwirlUpstream) == CS_CLOTH_TOW_SWIRL_UPSTREAM
	&& uint32(ECSClothReturnTowEnd::OuterEnd) == CS_CLOTH_TOW_OUTER && uint32(ECSClothReturnTowEnd::Cut) == CS_CLOTH_TOW_CUT,
	"ECSClothReturnTowEnd must match CS_CLOTH_TOW_* in CSClothLayout.ush");

namespace
{
// Unity/jumbo 构建共享 TU：file-local 名字一律带 CSCloth_ 前缀。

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

	FCSGpuMeshCPUData Snapshot;
	if (!TargetMesh->ReadbackMeshSync(Snapshot))
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSCloth] %s: setup failed, the mesh could not be read back."), *GetPathName());
		return false;
	}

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
	bExternalAnchors = false;
	bReleased = false;
	bReleaseRequested = false;
	ReleaseTime = 0.0;
	EffectSinceRelease = 0.0;

	FCSClothGpuStateRef NewState = MakeShared<FCSClothGpuState, ESPMode::ThreadSafe>();
	FCSMeshResidentRef ResidentRef = TargetMesh->GetResident();
	ENQUEUE_RENDER_COMMAND(CSClothSetup)(
		[NewState, ResidentRef, Data = MoveTemp(Data)](FRHICommandListImmediate& RHICmdList)
		{
			CSClothRender::InitState_RenderThread(RHICmdList, *NewState, Data, *ResidentRef);
		});

	// 包围盒一次性放大到布料够得着的范围（D2 的 Bounds）；同一次同步编辑也把精确计数写上。
	// 这次编辑排在上面那条 setup 命令之后，它的 flush 同时就是 setup 完成的栅栏。
	TArray<FTransform> GroupTransforms;
	for (const FPinGroup& Group : PinGroups) GroupTransforms.Add(Group.SetupTransform);
	const FBox ReachBounds = ComputeReachBounds(GroupTransforms);
	const FBox Inflated = ReachBounds.ExpandBy(FMath::Max(ReachBounds.GetExtent().GetMax() * 0.25, 10.0));
	const int32 VertexCount = Snapshot.Positions.Num();
	const int32 IndexCount = Snapshot.Indices.Num();
	TargetMesh->EditMeshSync([Inflated, VertexCount, IndexCount](FCSMeshEditContext& Context)
	{
		Context.SetWorldBounds(Inflated);
		Context.SetKnownCounts(VertexCount, IndexCount);
	});
	PublishedBounds = Inflated;

	ExpectedGeneration = TargetMesh->GetGeneration();
	ExpectedAllocationGeneration = Resident->AllocationGeneration;
	GpuState = MoveTemp(NewState);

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
	}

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

bool UCSClothSimComponent::StepSimulation(float DeltaTime)
{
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
	Params.Substeps = FMath::Clamp(Substeps, 1, 32);
	Params.Iterations = FMath::Clamp(Iterations, 1, 8);
	Params.bJacobi = Solver == ECSClothConstraintSolver::Jacobi;
	Params.JacobiRelaxation = FMath::Clamp(JacobiRelaxation, 0.1f, 2.0f);
	Params.SubstepDt = FrameDt / float(Params.Substeps);
	Params.DampingFactor = FMath::Exp(-FMath::Max(Damping, 0.0f) * Params.SubstepDt);
	Params.MaxSpeed = FMath::Max(MaxSpeed, 1.0f);
	Params.Gravity = FVector3f(Gravity);

	SimulatedTime += FrameDt;
	Params.bWind = !WindVelocity.IsNearlyZero() || WindTurbulence > 0.0f;
	Params.WindVelocity = FVector3f(WindVelocity);
	Params.WindTurbulence = FMath::Max(WindTurbulence, 0.0f);
	Params.WindNoiseFrequency = 1.0f / FMath::Max(WindTurbulenceScale, 1.0f);
	// 噪声的置换表 256 一周期：相位取模，长时间运行也不会把 float 的精度耗在相位上。
	const float Phase = float(FMath::Fmod(SimulatedTime * double(FMath::Max(WindTurbulenceSpeed, 0.0f)), 256.0));
	Params.WindNoiseOffset = FVector3f(Phase, Phase * 0.61f, Phase * 0.37f);
	Params.WindNormalDrag = FMath::Max(WindNormalDrag, 0.0f);
	Params.WindTangentialDrag = FMath::Max(WindTangentialDrag, 0.0f);

	Params.StretchCompliance = FMath::Max(StretchCompliance, 0.0f);
	Params.CompressionCompliance = FMath::Max(CompressionCompliance, 0.0f);
	Params.BendCompliance = FMath::Max(BendCompliance, 0.0f);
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
		const FRichCurve* ReturnCurve = Curves ? Curves->Rope.GetRichCurveConst(1) : AnchorReturn.GetRichCurveConst();
		const float Return = FMath::Clamp(ReturnCurve->Eval(At(Since), 0.0f), 0.0f, 1.0f);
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

		// 收回段的旋涡绕竖轴转：轴过锚点包围盒的中心（动画角色），没有外部锚点时过宿主原点。
		const FVector VortexCenter = (bExternalAnchors && LastAnchorWorldBounds.IsValid) ? LastAnchorWorldBounds.GetCenter() : Now[0].GetLocation();
		Params.VortexCenter = FVector3f(VortexCenter - SimOrigin);
		Params.VortexSense = VortexSense;
		// 旋涡（bReturnVortexRealTime 时按实际时间、不乘效果时钟的走速）。
		const bool bVortexRealTime = Curves ? Curves->bVortexRealTime : bReturnVortexRealTime;
		const float VortexMax = Curves ? float(Curves->ForceSpeed.X) : ReturnVortexSpeed;
		Params.ReturnVortexSpeed = FMath::Max(VortexMax, 0.0f) * (bVortexRealTime ? 1.0f : FieldPace);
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
		Params.AnchorNearLength = (bReleased && NearLengthCurve->GetNumKeys() > 0)
			? FMath::Max(NearLengthCurve->Eval(At(Since), 0.0f) * NearLengthUnit, 0.0f) : 0.0f;
		Params.AnchorNearPush = FMath::Clamp(AnchorNearPush, 0.0f, 1.0f);
		Params.AnchorNearCeiling = FMath::Max(AnchorNearCeiling, 0.0f);
		Params.NearSwirlSpeed = FMath::Max(NearSwirlSpeed, 0.0f) * FieldPace;
	}

	FCSClothGpuStateRef State = GpuState;
	FCSMeshResidentRef ResidentRef = TargetMesh->GetResident();
	ENQUEUE_RENDER_COMMAND(CSClothSimulate)(
		[State, ResidentRef, Params = MoveTemp(Params)](FRHICommandListImmediate& RHICmdList)
		{
			CSClothRender::SimulateFrame_RenderThread(RHICmdList, *State, Params, *ResidentRef);
		});

	for (int32 Group = 0; Group < PinGroups.Num(); ++Group) PinGroups[Group].PrevTransform = Now[Group];
	if (bAnchored && bExternalAnchors && LastAnchorWorldBounds.IsValid)
	{
		// 外部锚点（动画角色）：包围盒 = 锚点的包围盒，放开后外扩绳长再加自由阶段能飞出去的余量。
		const double Reach = bReleased ? FMath::Max(AnchorRestLengthRange.X, AnchorRestLengthRange.Y) + 300.0 : 20.0;
		MaybePublishBounds(LastAnchorWorldBounds.ExpandBy(Reach));
	}
	else
	{
		MaybePublishBounds(ComputeReachBounds(Now));
	}
	return true;
}

void UCSClothSimComponent::ReleaseSimulation()
{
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
	StepSimulation(DeltaTime);
}

void UCSClothSimComponent::OnComponentDestroyed(bool bDestroyingHierarchy)
{
	ReleaseSimulation();
	Super::OnComponentDestroyed(bDestroyingHierarchy);
}

void UCSClothSimComponent::BeginDestroy()
{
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
