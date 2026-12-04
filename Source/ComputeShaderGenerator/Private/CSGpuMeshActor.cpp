#include "CSGpuMeshActor.h"

#include "Algo/Sort.h"
#include "Camera/PlayerCameraManager.h"
#include "CSMesh.h"
#include "CSMeshRenderComponent.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#if WITH_EDITOR
#include "Editor.h"
#include "Framework/Application/SlateApplication.h"
#include "LevelEditorViewport.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogCSGpuMeshActor, Log, All);

namespace
{
TAutoConsoleVariable<int32> CVarCSMeshFreezeLog(TEXT("CSMesh.FreezeLog"), 0,
	TEXT("1: actors with GPU meshes (ACSGpuMeshActor: road networks, Tiny Glade houses and walls) log each step of baking a mesh into Nanite that takes over 2 ms of the game thread."));
}

ACSGpuMeshActor::ACSGpuMeshActor()
{
	// Ticks only while it has something to do: an update asked for, a mesh to freeze, or work of the derived actor's own
	// (TickWork). Asking for an update or writing a mesh turns it on.
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = false;
}

// -----------------------------------------------------------------------------
// Dirty: marked now, updated once later
// -----------------------------------------------------------------------------

void ACSGpuMeshActor::RequestUpdate()
{
	if (!AcceptsUpdates()) return;
	// However many times this comes in a frame, it is one flag and one update.
	bUpdatePending = true;
	SetActorTickEnabled(true);
#if WITH_EDITOR
	// An editor viewport that is not realtime, or Slate throttling a drag, skips actor ticks altogether: a one-shot core ticker
	// runs the update then, for the actors that ask for it.
	const UWorld* World = GetWorld();
	if (bUpdateWithoutActorTick && World && !World->IsGameWorld() && !UpdateTicker.IsValid())
	{
		UpdateTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateWeakLambda(this, [this](float)
		{
			UpdateTicker.Reset();
			FlushPendingUpdate();
			return false;
		}));
	}
#endif
}

void ACSGpuMeshActor::FlushPendingUpdate() const
{
	// const_cast: what runs is the update already owed, after which everything the actor shows is as if it had run when it
	// was asked for, which is what const promises. The getters of what an update makes are const (BlueprintPure), and run it
	// first.
	if (bUpdatePending && !IsUpdateRunning()) const_cast<ACSGpuMeshActor*>(this)->RunPendingUpdate();
}

void ACSGpuMeshActor::RunPendingUpdate()
{
	TGuardValue<bool> Guard(bUpdating, true);
	// Cleared before, not after: a request made while the update runs is for the next one.
	bUpdatePending = false;
	if (RunUpdate()) return;
	// Not now (a build still waiting for the GPU, too little video memory, ...): asked again next tick.
	bUpdatePending = true;
	SetActorTickEnabled(true);
}

void ACSGpuMeshActor::CancelUpdateTicker()
{
#if WITH_EDITOR
	if (UpdateTicker.IsValid()) FTSTicker::RemoveTicker(UpdateTicker);
	UpdateTicker.Reset();
#endif
}

// -----------------------------------------------------------------------------
// Two forms of its meshes
// -----------------------------------------------------------------------------

bool ACSGpuMeshActor::IsMeshDrawn(const UCSMeshRenderComponent* Component, const UCSMesh* Mesh) const
{
	const FCSMeshResident* Resident = Mesh ? Mesh->GetResidentPtr() : nullptr;
	// Frozen counts while freezing is on: switched off, the next update writes the GPU mesh back.
	return (Resident && Resident->IsAllocated()) || (bBakeNanite && Component && Component->IsFrozen());
}

int32 ACSGpuMeshActor::GetFrozenMeshCount() const
{
	TArray<UCSMeshRenderComponent*> Components;
	GetFreezableComponents(Components);
	int32 Frozen = 0;
	for (const UCSMeshRenderComponent* Component : Components) Frozen += Component && Component->IsFrozen() ? 1 : 0;
	return Frozen;
}

void ACSGpuMeshActor::GetFreezing(TArray<UCSMeshRenderComponent*>& OutComponents) const
{
	TArray<UCSMeshRenderComponent*> Components;
	GetFreezableComponents(Components);
	for (UCSMeshRenderComponent* Component : Components) if (Component && Component->CanFreeze()) OutComponents.Add(Component);
}

bool ACSGpuMeshActor::HasFreezing() const
{
	TArray<UCSMeshRenderComponent*> Components;
	GetFreezableComponents(Components);
	for (const UCSMeshRenderComponent* Component : Components) if (Component && Component->CanFreeze()) return true;
	return false;
}

bool ACSGpuMeshActor::WantsFreezeTick() const
{
	return bBakeNanite && HasFreezing();
}

void ACSGpuMeshActor::WakeForFreeze()
{
	if (!IsTemplate() && WantsFreezeTick()) SetActorTickEnabled(true);
}

bool ACSGpuMeshActor::TickFreeze()
{
#if WITH_EDITOR
	if (!bBakeNanite) return false;
	TArray<UCSMeshRenderComponent*> Components;
	GetFreezing(Components);
	// Asked again: what an actor keeps of them may lag a mesh's own change of mind (an edit of a bound mesh in place, seen as it lands).
	Components.RemoveAll([](const UCSMeshRenderComponent* Component) { return !Component || !Component->CanFreeze(); });
	if (Components.Num() == 0) return false;
	// Nothing bakes while a mouse button is held (an edit dragged, a slider, the camera flown): a drag rewrites its meshes again
	// and again, and putting a bake on screen would hitch it.
	if (FSlateApplication::IsInitialized() && FSlateApplication::Get().GetPressedMouseButtons().Num() > 0) return true;
	// The nearest the camera first.
	FVector Camera;
	if (CameraLocation(Camera)) Algo::Sort(Components, [&Camera](const UCSMeshRenderComponent* A, const UCSMeshRenderComponent* B) { return FVector::DistSquared(A->Bounds.Origin, Camera) < FVector::DistSquared(B->Bounds.Origin, Camera); });
	FCSMeshFreezeTick Tick;
	Tick.Outer = this;
	Tick.Now = FPlatformTime::Seconds();
	Tick.SettleSeconds = FreezeSettleSeconds;
	Tick.Deadline = Tick.Now + FreezeBudgetSeconds;
	const bool bLog = CVarCSMeshFreezeLog.GetValueOnGameThread() != 0;
	bool bWaiting = false;
	for (UCSMeshRenderComponent* Component : Components)
	{
		const double Start = FPlatformTime::Seconds();
		const ECSMeshFreeze Result = Component->TickFreeze(Tick);
		if (Result == ECSMeshFreeze::Failed) UE_LOG(LogCSGpuMeshActor, Warning, TEXT("%s: %s could not be baked into a Nanite mesh; it keeps its GPU mesh until written again"), *GetName(), *Component->GetName());
		const double Milliseconds = (FPlatformTime::Seconds() - Start) * 1000.0;
		if (bLog && Milliseconds > 2.0) UE_LOG(LogCSGpuMeshActor, Log, TEXT("%s: %s freeze step took %.1f ms (%s)"), *GetName(), *Component->GetName(), Milliseconds,
			Result == ECSMeshFreeze::Frozen ? TEXT("frozen") : Result == ECSMeshFreeze::Baking ? TEXT("baking") : TEXT("waiting"));
		bWaiting |= Result == ECSMeshFreeze::Waiting || Result == ECSMeshFreeze::Baking;
	}
	return bWaiting;
#else
	return false;
#endif
}

// -----------------------------------------------------------------------------
// AActor
// -----------------------------------------------------------------------------

void ACSGpuMeshActor::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	const double Start = FPlatformTime::Seconds();
	const bool bFreezing = TickFreeze();
	LastFreezeSeconds = FPlatformTime::Seconds() - Start;
	const bool bWorking = TickWork(DeltaSeconds);
	// Off before the update runs, not after: a request it brings on, or one it cannot answer yet, turns it back on for the next
	// tick. The other way round, that request would sit until something else woke the actor.
	SetActorTickEnabled(bFreezing || bWorking);
	FlushPendingUpdate();
	// What the update wrote is to be frozen in turn.
	WakeForFreeze();
}

bool ACSGpuMeshActor::CameraLocation(FVector& OutCamera) const
{
	const UWorld* World = GetWorld();
	if (!World) return false;
	TOptional<FVector> Camera;
#if WITH_EDITOR
	if (GEditor && World->WorldType == EWorldType::Editor)
	{
		// The viewport last worked in when it looks at this world in perspective, else any that does.
		auto Looks = [World](const FLevelEditorViewportClient* Client) { return Client && Client->IsPerspective() && Client->GetWorld() == World; };
		const FLevelEditorViewportClient* Client = Looks(GCurrentLevelEditingViewportClient) ? GCurrentLevelEditingViewportClient : nullptr;
		for (const FLevelEditorViewportClient* Other : GEditor->GetLevelViewportClients()) if (!Client && Looks(Other)) Client = Other;
		if (Client) Camera = Client->GetViewLocation();
	}
#endif
	const APlayerController* Player = Camera ? nullptr : World->GetFirstPlayerController();
	if (Player && Player->PlayerCameraManager) Camera = Player->PlayerCameraManager->GetCameraLocation();
	if (!Camera) return false;
	OutCamera = *Camera;
	return true;
}

void ACSGpuMeshActor::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	CancelUpdateTicker();
	Super::EndPlay(EndPlayReason);
}

void ACSGpuMeshActor::Destroyed()
{
	// The only one of the two an editor world sends (it never began play).
	CancelUpdateTicker();
	Super::Destroyed();
}
