#include "CSFleshSimComponent.h"

#include "CSFleshLayout.ush"   // CS_FLESH_STATUS_*
#include "CSFleshSimRender.h"
#include "CSGpuMemoryBudget.h"
#include "CSMesh.h"
#include "CSMeshOps.h"
#include "CSMeshRenderComponent.h"

#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "RenderingThread.h"
#include "RHIGlobals.h"           // GUsingNullRHI
#include "UObject/UnrealType.h"   // FPropertyChangedEvent

UCSFleshSimComponent::UCSFleshSimComponent()
{
	PrimaryComponentTick.bCanEverTick = true;
	PrimaryComponentTick.bStartWithTickEnabled = true;
	PrimaryComponentTick.TickGroup = TG_PostPhysics;
	bTickInEditor = true;
}

bool UCSFleshSimComponent::IsSimulationReady() const
{
	return GpuState.IsValid() && OutputMesh != nullptr;
}

int32 UCSFleshSimComponent::GetSimulatedFrameCount() const
{
	return GpuState.IsValid() ? int32(GpuState->FramesSimulated.load(std::memory_order_relaxed)) : 0;
}

uint32 UCSFleshSimComponent::GetStatusCount(int32 Index) const
{
	if (!GpuState.IsValid() || Index < 0 || Index >= CS_FLESH_STATUS_UINTS) return 0;
	return GpuState->StatusCounts[Index].load(std::memory_order_relaxed);
}

int32 UCSFleshSimComponent::GetLastFramePasses() const
{
	return GpuState.IsValid() ? int32(GpuState->LastFramePasses.load(std::memory_order_relaxed)) : 0;
}

double UCSFleshSimComponent::GetLastFrameRenderThreadMs() const
{
	return GpuState.IsValid() ? double(GpuState->LastFrameRenderThreadMicroseconds.load(std::memory_order_relaxed)) * 1e-3 : 0.0;
}

bool UCSFleshSimComponent::SetupSync()
{
	ReleaseSimulation();
	bHalted = false;

	if (Bodies.IsEmpty())
	{
		UE_LOG(LogCSFlesh, Warning, TEXT("[CSFlesh] %s: setup skipped, no bodies."), *GetPathName());
		return false;
	}
	if (GUsingNullRHI)
	{
		UE_LOG(LogCSFlesh, Warning, TEXT("[CSFlesh] %s: setup skipped, the compute shaders do not exist under -NullRHI."), *GetPathName());
		return false;
	}

	const AActor* Owner = GetOwner();
	FCSFleshSetupOptions Options;
	Options.Bodies = Bodies;
	Options.HostTransform = Owner ? Owner->GetActorTransform() : FTransform::Identity;
	// sim 原点取宿主位置：肉块都在宿主附近，float 的分辨率留给它们
	SimOrigin = Owner ? Owner->GetActorLocation() : FVector::ZeroVector;
	Options.SimOrigin = SimOrigin;
	Options.Regions = Regions;
	Options.RegionBlendWidth = RegionBlendWidth;
	SetupHostTransform = Options.HostTransform;

	FCSFleshSetupData Data;
	if (!CSFleshSetup::BuildSetupData(Options, Data) || !Data.IsValid()) return false;

	// 显存预检：与布料同一口径（探测失败不是拒绝的理由）
	const int64 RequiredBytes = Data.GetGpuBytes();
	const CSGpuMemoryBudget::FMemorySnapshot Memory = CSGpuMemoryBudget::QueryMemorySnapshot();
	const int64 Available = Memory.AvailableVideoMemory > 0 ? Memory.AvailableVideoMemory : Memory.TotalVideoMemory;
	if (Available > 0 && RequiredBytes > int64(double(Available) * 0.7))
	{
		UE_LOG(LogCSFlesh, Warning, TEXT("[CSFlesh] %s: setup refused, %.1f MiB of simulation buffers exceed the VRAM budget (%.1f MiB free)."),
			*GetPathName(), double(RequiredBytes) / (1024.0 * 1024.0), double(Available) / (1024.0 * 1024.0));
		return false;
	}

	if (!OutputMesh) OutputMesh = UCSMeshOps::AllocateGpuMesh(this, 3, 3);
	if (!OutputMesh || !UCSMeshOps::CopyFromMeshSnapshot(OutputMesh, Data.RenderSnapshot))
	{
		UE_LOG(LogCSFlesh, Warning, TEXT("[CSFlesh] %s: setup failed, the surface mesh did not upload."), *GetPathName());
		return false;
	}
	FCSMeshResident* Resident = OutputMesh->GetResidentPtr();
	if (!Resident || !Resident->IsAllocated())
	{
		UE_LOG(LogCSFlesh, Warning, TEXT("[CSFlesh] %s: setup failed, the surface mesh has no GPU allocation."), *GetPathName());
		return false;
	}

	FCSFleshGpuStateRef NewState = MakeShared<FCSFleshGpuState, ESPMode::ThreadSafe>();
	FCSMeshResidentRef ResidentRef = OutputMesh->GetResident();
	ENQUEUE_RENDER_COMMAND(CSFleshSetup)(
		[NewState, ResidentRef, Data](FRHICommandListImmediate& RHICmdList)
		{
			CSFleshRender::InitState_RenderThread(RHICmdList, *NewState, Data, *ResidentRef);
		});

	// 包围盒一次性放大到肉块够得着的范围；这次同步编辑排在 setup 命令之后，它的 flush 也是 setup 完成的栅栏
	FBox Bounds(FVector(Data.RestBounds.Min) + SimOrigin, FVector(Data.RestBounds.Max) + SimOrigin);
	Bounds = Bounds.ExpandBy(FMath::Max(double(BoundsMargin), 10.0));
	if (bGround) Bounds.Min.Z = FMath::Min(Bounds.Min.Z, double(GroundHeight) - 10.0);
	const int32 VertexCount = Data.RenderSnapshot.Positions.Num();
	const int32 IndexCount = Data.RenderSnapshot.Indices.Num();
	OutputMesh->EditMeshSync([Bounds, VertexCount, IndexCount](FCSMeshEditContext& Context)
	{
		Context.SetWorldBounds(Bounds);
		Context.SetKnownCounts(VertexCount, IndexCount);
	});

	ExpectedGeneration = OutputMesh->GetGeneration();
	ExpectedAllocationGeneration = Resident->AllocationGeneration;
	GpuState = MoveTemp(NewState);
	SetupData = MoveTemp(Data);
	SetupData.RenderSnapshot.Reset();   // 已经进了网格，留着只占内存

	// 局部模拟的初始状态：区域按 bStartAwake / bRestAwake 醒或睡（不过渡），动画恒等，没有抓手
	RegionStates.SetNum(SetupData.NumRegions);
	for (int32 R = 0; R < RegionStates.Num(); ++R)
	{
		FRegionState& State = RegionStates[R];
		State = FRegionState();
		State.bManualAwake = R == 0 ? bRestAwake : (Regions.IsValidIndex(R - 1) && Regions[R - 1].bStartAwake);
		State.Weight = State.FrameStart = State.FrameEnd = State.Target = State.RampFrom = State.bManualAwake ? 1.0f : 0.0f;
	}
	LocalSimSeconds = 0.0;
	AnimStart.Init(FTransform::Identity, SetupData.NumBodies);
	AnimEnd.Init(FTransform::Identity, SetupData.NumBodies);
	CapsulesStart.Reset();
	CapsulesEnd.Reset();

	// 画这张网格的渲染组件：每帧变形而变换不动，VSM 的缓存页不会自己失效 —— 标 Always（同布料）
	if (AActor* Host = GetOwner())
	{
		TInlineComponentArray<UCSMeshRenderComponent*> RenderComponents(Host);
		for (UCSMeshRenderComponent* Render : RenderComponents)
		{
			if (Render->GetGpuMesh() != OutputMesh || Render->ShadowCacheInvalidationBehavior == EShadowCacheInvalidationBehavior::Always) continue;
			Render->ShadowCacheInvalidationBehavior = EShadowCacheInvalidationBehavior::Always;
			Render->MarkRenderStateDirty();
		}
	}

	double TotalMass = 0.0;
	for (const double BodyMass : SetupData.BodyMasses) TotalMass += BodyMass;
	UE_LOG(LogCSFlesh, Log, TEXT("[CSFlesh] %s: %d bodies, %d particles, %d tets, %d surface triangles, %d colors, %.2f kg, %.2f MiB."),
		*GetPathName(), SetupData.NumBodies, SetupData.NumParticles, SetupData.Tets.Num(), SetupData.SurfTris.Num(),
		SetupData.ColorRanges.Num(), TotalMass, double(RequiredBytes) / (1024.0 * 1024.0));
	return true;
}

FCSFleshFrameParams UCSFleshSimComponent::BuildFrameParams(float FrameDt) const
{
	FCSFleshFrameParams Params;
	Params.Substeps = FMath::Clamp(Substeps, 1, 64);
	Params.Iterations = FMath::Clamp(Iterations, 1, 32);
	Params.SubstepDt = FMath::Max(FrameDt, 1e-5f) / float(Params.Substeps);
	Params.bSymmetricSweeps = bSymmetricSweeps;
	Params.bSyncSnapshotPerColor = bSyncSnapshotPerColor;
	Params.bConserveMomentum = bConserveMomentum;
	Params.DetectEvery = FMath::Clamp(DetectEvery, 1, 8);
	Params.Gravity = FVector3f(Gravity);
	Params.MaxSpeed = FMath::Max(MaxSpeed, 1.0f);

	// 解析平面：sim 原点就是宿主位置，墙以它为中心
	Params.Planes.Reset();
	if (bGround) Params.Planes.Add(FVector4f(0.0f, 0.0f, 1.0f, float(double(GroundHeight) - SimOrigin.Z)));
	if (bWalls)
	{
		const float HX = float(FMath::Max(WallHalfExtent.X, 1.0));
		const float HY = float(FMath::Max(WallHalfExtent.Y, 1.0));
		Params.Planes.Add(FVector4f(1.0f, 0.0f, 0.0f, -HX));    // x ≥ −HX
		Params.Planes.Add(FVector4f(-1.0f, 0.0f, 0.0f, -HX));   // x ≤ HX
		Params.Planes.Add(FVector4f(0.0f, 1.0f, 0.0f, -HY));
		Params.Planes.Add(FVector4f(0.0f, -1.0f, 0.0f, -HY));
	}
	Params.GroundStiffness = FMath::Max(GroundStiffness, 0.0f);
	Params.GroundFriction = FMath::Max(GroundFriction, 0.0f);

	Params.bContacts = bContacts;
	Params.bTruncate = bTruncate;
	Params.ContactRadius = FMath::Max(ContactRadius, 0.01f);
	Params.ContactStiffness = FMath::Max(ContactStiffness, 0.0f);
	Params.Friction = FMath::Max(Friction, 0.0f);
	Params.FrictionVelocity = FMath::Max(FrictionVelocity, 0.01f);
	Params.QueryRadius = FMath::Max(QueryRadius, Params.ContactRadius * 2.0f);
	Params.BoundScale = FMath::Clamp(BoundScale, 0.05f, 0.49f);

	// 材料每帧从 Bodies 现算：改刚度 / 阻尼不用重建（行数对不上 —— 块数或形状改过 —— 时退回 setup 时的那份）
	if (Bodies.Num() == SetupData.NumBodies)
	{
		for (const FCSFleshBodySpec& Spec : Bodies) CSFleshSetup::AppendMaterialRows(Spec, Params.Materials);
	}
	if (Params.Materials.Num() != SetupData.Materials.Num()) Params.Materials = SetupData.Materials;
	Params.SimOrigin = FVector3f(SimOrigin);

	// 局部模拟：每个区域本帧的 (帧首, 帧末) 权重（AdvanceRegionWeights 写好的）
	if (bLocalSimulation)
	{
		for (const FRegionState& State : RegionStates) Params.RegionWeights.Add(FVector2f(State.FrameStart, State.FrameEnd));
	}
	Params.DriveAwakeFrequency = FMath::Max(DriveAwakeFrequency, 0.01f);
	Params.DriveSleepFrequency = FMath::Max(DriveSleepFrequency, 0.1f);
	Params.DriveAwakeDampingRatio = FMath::Clamp(DriveAwakeDampingRatio, 0.0f, 1.0f);

	// 动画：每块肉帧首、帧末两份 sim → sim 仿射
	for (int32 B = 0; B < SetupData.NumBodies; ++B)
	{
		FVector4f Rows[3];
		CSFleshSetup::AnimRows(AnimStart.IsValidIndex(B) ? AnimStart[B] : FTransform::Identity, SimOrigin, Rows);
		Params.BodyAnim.Append(Rows, 3);
		CSFleshSetup::AnimRows(AnimEnd.IsValidIndex(B) ? AnimEnd[B] : FTransform::Identity, SimOrigin, Rows);
		Params.BodyAnim.Append(Rows, 3);
	}

	// 抓手：帧首、帧末两组（个数变过就不插值）
	const bool bInterpolate = CapsulesStart.Num() == CapsulesEnd.Num();
	for (int32 C = 0; C < CapsulesEnd.Num(); ++C)
	{
		const FCSFleshCapsule& End = CapsulesEnd[C];
		const FCSFleshCapsule& Start = bInterpolate ? CapsulesStart[C] : End;
		Params.Capsules.Add(FVector4f(FVector3f(Start.A - SimOrigin), FMath::Max(Start.Radius, 0.01f)));
		Params.Capsules.Add(FVector4f(FVector3f(Start.B - SimOrigin), 0.0f));
		Params.Capsules.Add(FVector4f(FVector3f(End.A - SimOrigin), FMath::Max(End.Radius, 0.01f)));
		Params.Capsules.Add(FVector4f(FVector3f(End.B - SimOrigin), 0.0f));
	}
	Params.CapsuleStiffness = FMath::Max(CapsuleStiffness, 0.0f);
	Params.CapsuleFriction = FMath::Max(CapsuleFriction, 0.0f);
	return Params;
}

int32 UCSFleshSimComponent::FindRegion(FName Region) const
{
	if (RegionStates.IsEmpty()) return INDEX_NONE;
	if (Region.IsNone()) return 0;
	const int32 Count = FMath::Min(Regions.Num(), RegionStates.Num() - 1);
	for (int32 R = 0; R < Count; ++R)
	{
		if (Regions[R].Name == Region) return R + 1;
	}
	return INDEX_NONE;
}

bool UCSFleshSimComponent::SetRegionAwake(FName Region, bool bAwake, bool bInstant)
{
	const int32 Index = FindRegion(Region);
	if (Index == INDEX_NONE) return false;
	FRegionState& State = RegionStates[Index];
	State.bManualAwake = bAwake;
	State.bInstantNext |= bInstant;
	return true;
}

float UCSFleshSimComponent::GetRegionWeight(FName Region) const
{
	const int32 Index = FindRegion(Region);
	return Index == INDEX_NONE ? -1.0f : RegionStates[Index].Weight;
}

void UCSFleshSimComponent::SetBodyAnimation(int32 Body, const FTransform& RestToCurrent)
{
	if (AnimEnd.IsValidIndex(Body)) AnimEnd[Body] = RestToCurrent;
}

void UCSFleshSimComponent::SetGrabCapsules(const TArray<FCSFleshCapsule>& Capsules)
{
	// 个数变了：帧首也取这一组（新出现的胶囊不从别处插值过来）
	if (Capsules.Num() != CapsulesEnd.Num()) CapsulesStart = Capsules;
	CapsulesEnd = Capsules;
}

void UCSFleshSimComponent::AdvanceRegionWeights(float FrameDt)
{
	LocalSimSeconds += double(FrameDt);

	// 抓手按第 0 块肉的动画换回 rest 姿态、再换进 setup 时的宿主局部空间，跟区域盒子比（区域按 rest 位置划分）
	TArray<FBox, TInlineAllocator<CS_FLESH_MAX_CAPSULES>> CapsuleBoxes;
	if (bAutoWakeNearGrabbers)
	{
		const FTransform ToRest = (AnimEnd.IsValidIndex(0) ? AnimEnd[0] : FTransform::Identity).Inverse();
		for (const FCSFleshCapsule& Capsule : CapsulesEnd)
		{
			FBox Box(ForceInit);
			Box += SetupHostTransform.InverseTransformPosition(ToRest.TransformPosition(Capsule.A));
			Box += SetupHostTransform.InverseTransformPosition(ToRest.TransformPosition(Capsule.B));
			CapsuleBoxes.Add(Box.ExpandBy(double(Capsule.Radius) + double(AutoWakeMargin)));
		}
	}

	for (int32 R = 0; R < RegionStates.Num(); ++R)
	{
		FRegionState& State = RegionStates[R];
		State.FrameStart = State.Weight;
		if (R > 0 && Regions.IsValidIndex(R - 1))
		{
			bool bNear = false;
			for (const FBox& Box : CapsuleBoxes) bNear |= Box.Intersect(Regions[R - 1].Box);
			if (bNear) State.LastNearSeconds = LocalSimSeconds;
			State.bAutoAwake = bAutoWakeNearGrabbers && LocalSimSeconds - State.LastNearSeconds <= double(AutoSleepDelay);
		}

		// 目标变了（或要求一帧切完）：从当前权重重新起一段过渡，时长按要走的距离折算
		const float Target = (State.bManualAwake || State.bAutoAwake) ? 1.0f : 0.0f;
		if (Target != State.Target || State.bInstantNext)
		{
			State.Target = Target;
			State.RampFrom = State.Weight;
			State.RampElapsed = 0.0f;
			const float Span = FMath::Abs(Target - State.Weight);
			State.RampDuration = State.bInstantNext ? 0.0f : Span * FMath::Max(Target > State.Weight ? WakeRampTime : SleepRampTime, 0.0f);
			State.bInstantNext = false;
		}
		State.RampElapsed += FrameDt;
		if (State.RampDuration <= 0.0f || State.RampElapsed >= State.RampDuration)
		{
			State.Weight = State.Target;
		}
		else
		{
			// smootherstep：起止两端的一、二阶导都是 0
			const float X = State.RampElapsed / State.RampDuration;
			const float S = X * X * X * (X * (X * 6.0f - 15.0f) + 10.0f);
			State.Weight = State.RampFrom + (State.Target - State.RampFrom) * S;
		}
		State.FrameEnd = State.Weight;
	}
}

void UCSFleshSimComponent::CommitFrameInputs()
{
	AnimStart = AnimEnd;
	CapsulesStart = CapsulesEnd;
}

void UCSFleshSimComponent::Halt(const FString& Reason)
{
	if (bHalted) return;
	bHalted = true;
	UE_LOG(LogCSFlesh, Warning, TEXT("[CSFlesh] %s: halted, %s"), *GetPathName(), *Reason);
}

bool UCSFleshSimComponent::StepSimulation(float DeltaTime)
{
	if (!IsSimulationReady() || bHalted) return false;

	const FCSMeshResident* Resident = OutputMesh->GetResidentPtr();
	if (!Resident || !Resident->IsAllocated())
	{
		Halt(TEXT("the output mesh lost its GPU allocation."));
		return false;
	}
	if (Resident->AllocationGeneration != ExpectedAllocationGeneration)
	{
		Halt(TEXT("the output mesh was reallocated since setup."));
		return false;
	}
	if (Resident->Generation != ExpectedGeneration)
	{
		Halt(TEXT("the output mesh was edited since setup (an operator ran on it)."));
		return false;
	}
	const uint32 NonFinite = GpuState->StatusCounts[CS_FLESH_STATUS_NONFINITE].load(std::memory_order_relaxed);
	if (NonFinite > 0)
	{
		Halt(FString::Printf(TEXT("%u surface vertices went non-finite (the simulation exploded); they kept the last good pose."), NonFinite));
		return false;
	}

	const float FrameDt = FMath::Min(DeltaTime, FMath::Max(MaxFrameDt, 0.001f));
	if (!(FrameDt > 0.0f)) return false;

	AdvanceRegionWeights(FrameDt);
	FCSFleshFrameParams Params = BuildFrameParams(FrameDt);
	CommitFrameInputs();
	ENQUEUE_RENDER_COMMAND(CSFleshSimulate)(
		[State = GpuState, ResidentRef = OutputMesh->GetResident(), Params = MoveTemp(Params)](FRHICommandListImmediate& RHICmdList)
		{
			CSFleshRender::SimulateFrame_RenderThread(RHICmdList, *State, Params, *ResidentRef);
		});
	return true;
}

bool UCSFleshSimComponent::ResetToRest()
{
	return ResetToState(SetupData.RestPositions, SetupData.InitialVelocities);
}

bool UCSFleshSimComponent::ResetToState(const TArray<FVector4f>& SimPositions, const TArray<FVector4f>& Velocities)
{
	if (!IsSimulationReady() || SimPositions.Num() != SetupData.NumParticles || Velocities.Num() != SetupData.NumParticles) return false;
	for (std::atomic<uint32>& Count : GpuState->StatusCounts) Count.store(0, std::memory_order_relaxed);
	bHalted = false;
	ENQUEUE_RENDER_COMMAND(CSFleshReset)(
		[State = GpuState, ResidentRef = OutputMesh->GetResident(), SimPositions, Velocities, Origin = FVector3f(SimOrigin)](FRHICommandListImmediate& RHICmdList)
		{
			CSFleshRender::ResetState_RenderThread(RHICmdList, *State, SimPositions, Velocities, *ResidentRef, Origin);
		});
	return true;
}

void UCSFleshSimComponent::ReleaseSimulation()
{
	if (GpuState.IsValid())
	{
		// 最后一份引用交给渲染线程放：回读对象只能在那边删（排在已入队的帧命令之后）
		ENQUEUE_RENDER_COMMAND(CSFleshRelease)(
			[State = MoveTemp(GpuState)](FRHICommandListImmediate&) mutable
			{
				State.Reset();
			});
	}
	GpuState.Reset();
	SetupData = FCSFleshSetupData();
	RegionStates.Reset();
	AnimStart.Reset();
	AnimEnd.Reset();
	CapsulesStart.Reset();
	CapsulesEnd.Reset();
}

bool UCSFleshSimComponent::ReadbackPositionsSync(TArray<FVector4f>& OutSimPositions) const
{
	return GpuState.IsValid() && CSFleshRender::ReadbackParticleBufferSync(GpuState, &FCSFleshGpuState::Positions, OutSimPositions);
}

bool UCSFleshSimComponent::ReadbackVelocitiesSync(TArray<FVector4f>& OutVelocities) const
{
	return GpuState.IsValid() && CSFleshRender::ReadbackParticleBufferSync(GpuState, &FCSFleshGpuState::Velocities, OutVelocities);
}

void UCSFleshSimComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
	if (!bSimulate) return;
	const UWorld* World = GetWorld();
	if (!World || (!World->IsGameWorld() && !bSimulateInEditor)) return;
	StepSimulation(DeltaTime);
}

void UCSFleshSimComponent::OnComponentDestroyed(bool bDestroyingHierarchy)
{
	ReleaseSimulation();
	Super::OnComponentDestroyed(bDestroyingHierarchy);
}

void UCSFleshSimComponent::BeginDestroy()
{
	ReleaseSimulation();
	Super::BeginDestroy();
}

#if WITH_EDITOR
void UCSFleshSimComponent::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	// 只有 setup 用掉的属性要重建；刚度、阻尼、接触参数每帧上传，下一帧就生效
	const FName Changed = PropertyChangedEvent.MemberProperty ? PropertyChangedEvent.MemberProperty->GetFName() : NAME_None;
	const bool bSetupProperty = Changed == GET_MEMBER_NAME_CHECKED(UCSFleshSimComponent, Bodies)
		|| Changed == GET_MEMBER_NAME_CHECKED(UCSFleshSimComponent, BoundsMargin)
		|| Changed == GET_MEMBER_NAME_CHECKED(UCSFleshSimComponent, Regions)
		|| Changed == GET_MEMBER_NAME_CHECKED(UCSFleshSimComponent, RegionBlendWidth);
	if (bSetupProperty && IsSimulationReady()) SetupSync();
}
#endif
