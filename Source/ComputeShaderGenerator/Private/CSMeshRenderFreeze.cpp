// UCSMeshRenderComponent's two forms: the GPU mesh while it is edited, a Nanite bake once it stands
// (CSMeshRenderComponent.h, "Two forms of one mesh").
#include "CSMeshRenderComponent.h"

#include "Components/StaticMeshComponent.h"
#include "CSGpuMeshTypes.h"
#include "CSMesh.h"
#include "CSMeshBake.h"
#include "CSMeshWrite.h"
#include "Engine/StaticMesh.h"
#include "GameFramework/Actor.h"
#include "HAL/PlatformTime.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialInterface.h"
#include "Misc/ScopeExit.h"

namespace
{
// The pools hand buffers out in 64 KiB granules (rhi.DumpResourceMemory).
constexpr int64 CSMeshRenderFreeze_Granule = 64 << 10;
// A ray tracing BLAS takes about 31 bytes a triangle (measured on the Palmsland road tiles).
constexpr int64 CSMeshRenderFreeze_BlasBytesPerTriangle = 31;

// What a mesh's streams take at its capacities, from what the game thread knows of them (a new mesh's buffers are
// made on the render thread, unfenced).
int64 CSMeshRenderFreeze_StreamBytes(const UCSMesh* Mesh)
{
	const FCSMeshResident* Resident = Mesh ? Mesh->GetResidentPtr() : nullptr;
	if (!Resident || Resident->VertexCapacity == 0) return 0;
	int64 Bytes = 0;
	for (const FCSMeshResident::FStream& Stream : Resident->Streams)
	{
		const int64 Units = CSGpuMeshStreams::UnitsForCountSource(Stream.Desc.CountSource, Resident->VertexCapacity, Resident->IndexCapacity);
		Bytes += Align(FMath::Max<int64>(Units * Stream.Desc.ElementsPerUnit * Stream.Desc.BytesPerElement, 1), CSMeshRenderFreeze_Granule);
	}
	return Bytes;
}
}

int64 UCSMeshRenderComponent::EstimateGpuBytes(uint32 Vertices, uint32 Indices)
{
	// The standard streams: positions, tangents, one UV set, colours, indices, material ids, draw args, counters.
	int64 Bytes = 0;
	for (const int64 Stream : { int64(Vertices) * 12, int64(Vertices) * 8, int64(Vertices) * 8, int64(Vertices) * 4, int64(Indices) * 4, int64(Indices / 3) * 4, int64(1), int64(1) }) Bytes += Align(Stream, CSMeshRenderFreeze_Granule);
	return Bytes + int64(Indices / 3) * CSMeshRenderFreeze_BlasBytesPerTriangle;
}

int64 UCSMeshRenderComponent::GetGpuBytes() const
{
	// Its own meshes: the one drawn and a newer one on its way to take its place. A mesh it only shows for someone else
	// is that one's to count.
	const UCSMesh* Shown = GpuMesh && GpuMesh->GetOuter() == this ? GpuMesh.Get() : nullptr;
	const UCSMesh* Latest = LatestMesh && LatestMesh->GetOuter() == this ? LatestMesh.Get() : nullptr;
	int64 Bytes = CSMeshRenderFreeze_StreamBytes(Shown);
	if (Latest != Shown) Bytes += CSMeshRenderFreeze_StreamBytes(Latest);
	if (Bytes == 0) return 0;
	// And the BLAS of what it draws, as many triangles as that mesh has room for.
	const UCSMesh* Sized = Shown && Shown->GetVertexCapacity() > 0 ? Shown : Latest;
	return Bytes + int64(Sized ? Sized->GetIndexCapacity() / 3 : 0) * CSMeshRenderFreeze_BlasBytesPerTriangle;
}

CSMeshWrite::EResult UCSMeshRenderComponent::WriteAsync(const TArray<TObjectPtr<UMaterialInterface>>& Materials, uint32 Vertices, uint32 Indices, int32 NumSlots,
	TFunction<void(FCSMeshEditContext&)> Edit, TFunction<void(UCSMesh*)> BeforeShown, bool bSupersede)
{
	// A write still on its way is left to land: superseding, this one goes into a new mesh; else it is refused as busy.
	TObjectPtr<UCSMesh> Into = LatestMesh;
	if (bSupersede && Into && Into->IsEditInFlight()) Into = nullptr;
	const CSMeshWrite::EResult Result = CSMeshWrite::WriteMeshAsync(*this, Into, Materials, Vertices, Indices, NumSlots, MoveTemp(Edit),
		[Self = TWeakObjectPtr<UCSMeshRenderComponent>(this), BeforeShown = MoveTemp(BeforeShown)](UCSMesh* Landed)
		{
			if (BeforeShown) BeforeShown(Landed);
			if (UCSMeshRenderComponent* This = Self.Get()) This->Land(Landed);
			else if (Landed) Landed->ReleaseDeferred();
		});
	if (Result != CSMeshWrite::EResult::Queued) return Result;
	LatestMesh = Into;
	WritesInFlight++;
	NotifyForm();
	return Result;
}

void UCSMeshRenderComponent::Land(UCSMesh* Landed)
{
	WritesInFlight = FMath::Max(WritesInFlight - 1, 0);
	// The latest mesh on screen if it is the one that landed or has landed since; binding it is what tells the
	// component its content moved on (NoteBound).
	CSMeshWrite::ShowLatest(this, LatestMesh, Landed);
	NotifyForm();
}

bool UCSMeshRenderComponent::IsWriteInFlight() const
{
	return WritesInFlight > 0 || (GpuMesh && GpuMesh->IsEditInFlight()) || (LatestMesh && LatestMesh->IsEditInFlight());
}

bool UCSMeshRenderComponent::IsFrozen() const
{
	return !GpuMesh && !LatestMesh && FrozenComponent && IsValid(FrozenComponent) && FrozenComponent->GetStaticMesh() != nullptr;
}

bool UCSMeshRenderComponent::CanFreeze() const
{
	return GpuMesh && GpuMesh->GetOuter() == this && !bFreezeFailed && (IsWriteInFlight() || !GpuMesh->IsEmpty());
}

void UCSMeshRenderComponent::ContentArrived()
{
	// What was being baked is no longer what the mesh holds, and the wait to freeze begins again.
	ContentSeconds = FPlatformTime::Seconds();
	bFreezeFailed = false;
	Freeze.Reset();
	FreezeTarget = nullptr;
	// Something to draw: the bake of what it was goes. A mesh still empty (room made for a write on its way) leaves the bake
	// drawn until that write lands; a host that wants nothing drawn unbinds.
	if (GpuMesh && !GpuMesh->IsEmpty() && FrozenComponent && FrozenComponent->GetStaticMesh()) FrozenComponent->SetStaticMesh(nullptr);
}

void UCSMeshRenderComponent::NoteBound()
{
	SeenGeneration = GpuMesh ? GpuMesh->GetGeneration() : 0;
	if (GpuMesh)
	{
		ContentArrived();
		return;
	}
	// Unbound by its host: nothing of the mesh is drawn any more, its bake neither. Freezing unbinds too, and keeps it.
	if (bFreezing) return;
	Freeze.Reset();
	FreezeTarget = nullptr;
	if (FrozenComponent && FrozenComponent->GetStaticMesh()) FrozenComponent->SetStaticMesh(nullptr);
}

void UCSMeshRenderComponent::NoteChanged()
{
	if (!GpuMesh || GpuMesh->GetGeneration() == SeenGeneration) return;
	SeenGeneration = GpuMesh->GetGeneration();
	// An edit landed in the bound mesh, or it was given room (a release moves the generation too, and is neither).
	const FCSMeshResident* Resident = GpuMesh->GetResidentPtr();
	if (Resident && Resident->IsAllocated()) ContentArrived();
}

void UCSMeshRenderComponent::ReleaseContent()
{
	UCSMesh* Shown = GpuMesh;
	UCSMesh* Latest = LatestMesh;
	// As a host's unbinding: both forms go.
	SetGpuMesh(nullptr);
	if (Shown && Shown->GetOuter() == this) Shown->ReleaseDeferred();
	// A newer one written for it goes too, now if it has landed (else when it does: Land finds it passed over).
	if (Latest && Latest != Shown && Latest->GetOuter() == this) Latest->ReleaseDeferred();
	LatestMesh = nullptr;
	NotifyForm();
}

void UCSMeshRenderComponent::NotifyForm()
{
	// Not at exit, where everything goes in no particular order and nothing is counted any more.
	if (!GExitPurge) OnFormChanged.Broadcast(this);
}

void UCSMeshRenderComponent::DestroyFrozen()
{
	Freeze.Reset();
	FreezeTarget = nullptr;
	if (FrozenComponent) FrozenComponent->DestroyComponent();
	FrozenComponent = nullptr;
}

void UCSMeshRenderComponent::MoveFrozen(const FTransform& Delta)
{
	if (IsFrozen()) FrozenComponent->SetWorldTransform(FrozenComponent->GetComponentTransform() * Delta);
}

void UCSMeshRenderComponent::SetFrozenMaterials(const TArray<TObjectPtr<UMaterialInterface>>& SlotMaterials)
{
	if (!FrozenComponent || !FrozenComponent->GetStaticMesh()) return;
	UMaterialInterface* const Default = UMaterial::GetDefaultMaterial(MD_Surface);
	for (int32 Slot = 0; Slot < FrozenComponent->GetNumMaterials(); Slot++)
	{
		// As the GPU mesh draws: a section each in its slot's material, or, with no sections, all of it in MeshMaterial.
		UMaterialInterface* Material = bFrozenBySections ? (SlotMaterials.IsValidIndex(Slot) ? SlotMaterials[Slot].Get() : nullptr) : MeshMaterial.Get();
		FrozenComponent->SetMaterial(Slot, Material ? Material : Default);
	}
}

void UCSMeshRenderComponent::OnVisibilityChanged()
{
	Super::OnVisibilityChanged();
	if (FrozenComponent) FrozenComponent->SetVisibility(GetVisibleFlag());
}

void UCSMeshRenderComponent::OnHiddenInGameChanged()
{
	Super::OnHiddenInGameChanged();
	if (FrozenComponent) FrozenComponent->SetHiddenInGame(bHiddenInGame);
}

ECSMeshFreeze UCSMeshRenderComponent::TickFreeze(const FCSMeshFreezeTick& Tick)
{
#if WITH_EDITOR
	UCSMesh* Mesh = GpuMesh;
	// Only a mesh of its own freezes: one it shows for someone else is that one's to keep.
	if (!Mesh || Mesh->GetOuter() != this || bFreezeFailed) return ECSMeshFreeze::Idle;
	if (IsWriteInFlight())
	{
		// What is being baked is about to be replaced.
		Freeze.Reset();
		FreezeTarget = nullptr;
		return ECSMeshFreeze::Waiting;
	}
	const FCSMeshResident* Resident = Mesh->GetResidentPtr();
	if (!Resident || !Resident->IsAllocated() || Mesh->IsEmpty()) return ECSMeshFreeze::Idle;
	AActor* Owner = GetOwner();
	if (!Freeze)
	{
		// Once the mesh has stood a moment (an edit dragged across it rewrites it every tick).
		if (Tick.Now - ContentSeconds < Tick.SettleSeconds || FPlatformTime::Seconds() > Tick.Deadline || !Owner) return ECSMeshFreeze::Waiting;
		// As the GPU mesh draws: a section each in its slot's material, or, with no sections, all of it in MeshMaterial.
		bFrozenBySections = Resident->Sections.Num() > 0;
		TArray<UMaterialInterface*> Materials;
		for (int32 Slot = 0; Slot < FMath::Max(Mesh->Materials.Num(), 1); Slot++) Materials.Add(bFrozenBySections && Mesh->Materials.IsValidIndex(Slot) ? Mesh->Materials[Slot].Get() : bFrozenBySections ? nullptr : MeshMaterial.Get());
		FreezeTarget = CSMeshBake::NewNaniteMesh(Tick.Outer ? Tick.Outer : Owner, Materials, bFrozenFullPrecisionUVs);
		Freeze = MakeShared<FCSMeshBake>();
		// How much the mesh draws is read from its own counters: the same for one whose size the GPU decided.
		if (Freeze->Start(*Mesh, INDEX_NONE, INDEX_NONE, FreezeTarget)) return ECSMeshFreeze::Baking;
		Freeze.Reset();
		FreezeTarget = nullptr;
		bFreezeFailed = true;
		NotifyForm();
		return ECSMeshFreeze::Failed;
	}
	const FCSMeshBake::EStage Stage = Freeze->Tick(FPlatformTime::Seconds() < Tick.Deadline);
	if (Stage == FCSMeshBake::EStage::Failed)
	{
		Freeze.Reset();
		FreezeTarget = nullptr;
		bFreezeFailed = true;
		NotifyForm();
		return ECSMeshFreeze::Failed;
	}
	if (Stage != FCSMeshBake::EStage::Done || FPlatformTime::Seconds() > Tick.Deadline || !Owner) return ECSMeshFreeze::Baking;

	// The bake in place of the GPU mesh, drawn by a component of this one's own.
	if (!FrozenComponent || !IsValid(FrozenComponent))
	{
		// Made when first needed, never saved or copied.
		const FString Name = FrozenName.IsEmpty() ? GetName() + TEXT("_Nanite") : FrozenName;
		FrozenComponent = NewObject<UStaticMeshComponent>(Owner, MakeUniqueObjectName(Owner, UStaticMeshComponent::StaticClass(), FName(*Name)), RF_Transient | RF_DuplicateTransient);
		FrozenComponent->SetupAttachment(this);
		FrozenComponent->SetMobility(EComponentMobility::Movable);
		FrozenComponent->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		FrozenComponent->SetCanEverAffectNavigation(false);
		FrozenComponent->RegisterComponent();
	}
	// Drawn as this component is.
	FrozenComponent->SetCastShadow(CastShadow);
	FrozenComponent->bReceivesDecals = bReceivesDecals;
	FrozenComponent->SetVisibility(GetVisibleFlag());
	FrozenComponent->SetHiddenInGame(bHiddenInGame);
	CSMeshBake::RedrawShadowsOnStreaming();
	// The bake's space sits in the GPU mesh's, which is this component's.
	FrozenComponent->SetRelativeTransform(FTransform(Freeze->Origin()));
	FrozenComponent->SetStaticMesh(FreezeTarget);
	Freeze.Reset();
	FreezeTarget = nullptr;
	// The GPU mesh goes, its VRAM now rather than at the next GC: unbound (removing the primitive drops whatever the renderer
	// cached of it) and freed. The next write binds one again, and the bake stays drawn until that has landed.
	{
		TGuardValue<bool> Freezing(bFreezing, true);
		SetGpuMesh(nullptr);
	}
	Mesh->ReleaseDeferred();
	if (LatestMesh && LatestMesh != Mesh && LatestMesh->GetOuter() == this) LatestMesh->ReleaseDeferred();
	LatestMesh = nullptr;
	NotifyForm();
	return ECSMeshFreeze::Frozen;
#else
	return ECSMeshFreeze::Idle;
#endif
}
