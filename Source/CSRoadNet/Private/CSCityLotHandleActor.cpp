#include "CSCityLotHandleActor.h"

#include "Components/StaticMeshComponent.h"
#include "CSCityFieldActor.h"
#include "CSCityManualLot.h"
#include "CSRoadNet.h"
#include "CSRoadNetworkActor.h"
#include "Engine/World.h"
#include "EngineUtils.h"

#define LOCTEXT_NAMESPACE "CSCityLotHandle"

#if WITH_EDITOR
namespace
{
// Whether Name is one of the panel's values (its ViewEdit), and that value of Handle's into Into if given.
bool CSCityLotHandle_TakePanelValue(const ACSCityLotHandleActor& Handle, FName Name, FCSCityManualLotLook* Into)
{
	FCSCityManualLotLook Unused;
	FCSCityManualLotLook& Look = Into ? *Into : Unused;
	if (Name == GET_MEMBER_NAME_CHECKED(ACSCityLotHandleActor, Kit)) Look.Kit = Handle.Kit;
	else if (Name == GET_MEMBER_NAME_CHECKED(ACSCityLotHandleActor, StyleKits)) Look.StyleKits = Handle.StyleKits;
	else if (Name == GET_MEMBER_NAME_CHECKED(ACSCityLotHandleActor, Height)) Look.Height = double(Handle.Height) * 100.0;
	else if (Name == GET_MEMBER_NAME_CHECKED(ACSCityLotHandleActor, Setback)) Look.Setback = double(Handle.Setback) * 100.0;
	else if (Name == GET_MEMBER_NAME_CHECKED(ACSCityLotHandleActor, MassShape)) Look.Shape = Handle.MassShape;
	else if (Name == GET_MEMBER_NAME_CHECKED(ACSCityLotHandleActor, MassStack)) Look.Stack = Handle.MassStack;
	else if (Name == GET_MEMBER_NAME_CHECKED(ACSCityLotHandleActor, MassOverhang)) Look.Overhang = Handle.MassOverhang;
	else if (Name == GET_MEMBER_NAME_CHECKED(ACSCityLotHandleActor, CornerStyle)) Look.CornerStyle = Handle.CornerStyle;
	else return false;
	return true;
}
}
#endif

ACSCityLotHandleActor::ACSCityLotHandleActor()
{
	PrimaryActorTick.bCanEverTick = false;
	USceneComponent* Root = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
	// A root left Static cannot be moved by the gizmo or followed (the house handles' note).
	Root->SetMobility(EComponentMobility::Movable);
	RootComponent = Root;
	Marker = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("Marker"));
	Marker->SetupAttachment(Root);
	Marker->SetMobility(EComponentMobility::Movable);
	Marker->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Marker->SetGenerateOverlapEvents(false);
	Marker->SetCastShadow(false);
	Marker->SetHiddenInGame(true);
	Marker->bIsEditorOnly = true;
	Marker->SetRelativeScale3D(FVector(2.5));
	SetActorEnableCollision(false);
	bIsEditorOnlyActor = true;
}

AActor* ACSCityLotHandleActor::KeyOwner(AActor* Field) const
{
	return bManual ? Field : Network.Get();
}

void ACSCityLotHandleActor::PlaceAt(const FVector& Location)
{
	if (bDragging) return;
	if (!GetActorLocation().Equals(Location, 0.5)) SetActorLocation(Location);
	LastConsumed = GetActorLocation();
}

void ACSCityLotHandleActor::SetHot(bool bInHot)
{
	if (!bManual) bInHot = false;
	if (bInHot == bHot) return;
	ACSCityFieldActor* Field = ACSCityFieldActor::Find(GetWorld());
	if (!Field)
	{
		bHot = false;
		return;
	}
	bHot = bInHot;
	if (bHot) Field->HeatManualLot(ManualId, GetRootComponent());
	else Field->CoolManualLot(ManualId);
}

void ACSCityLotHandleActor::Assign(bool bInManual, int64 InManualId, ACSRoadNetworkActor* InNetwork, uint64 InLotId)
{
	SetHot(false);
	bManual = bInManual;
	ManualId = bInManual ? InManualId : 0;
	Network = bInManual ? nullptr : InNetwork;
	LotId = bInManual ? 0 : InLotId;
	FormerNetwork = nullptr;
	FormerLotId = 0;
	bLookRead = false;
}

bool ACSCityLotHandleActor::Convert(const FVector& Step, const FCSCityManualLotLook* InLook)
{
	ACSRoadNetworkActor* From = Network.Get();
	FCSCityManualLot Lot;
	if (!From || !From->ManualLotOf(LotId, Lot)) return false;
	ACSCityFieldActor* Field = ACSCityFieldActor::FindOrMake(GetWorld());
	if (!Field) return false;
	// Put in where the drag has taken it already (its first step: it still stands over its plot, which the batch layer, derived there the
	// frame after, gives way to), drawn by a page following this handle from the first; set in its panel, of the look set there.
	Lot.Translate(Step);
	if (InLook) InLook->ApplyTo(Lot);
	const int64 Id = Field->AddManualLot(Lot, GetRootComponent());
	if (Id == 0) return false;
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: batch plot %llu of %s is manual building %lld now"), *GetName(), LotId, *From->GetName(), Id);
	const uint64 Plot = LotId;
	bManual = true;
	ManualId = Id;
	Network = nullptr;
	LotId = 0;
	FormerNetwork = From;
	FormerLotId = Plot;
	bHot = true;
	bLookRead = false;
	return true;
}

void ACSCityLotHandleActor::RefreshPanel(ACSCityFieldActor* Field)
{
	if (IsSelected())
	{
		ReadLook(Field);
		return;
	}
	bLookRead = false;
}

void ACSCityLotHandleActor::ShowLook(const FCSCityManualLotLook& InLook)
{
	Kit = InLook.Kit;
	StyleKits = InLook.StyleKits;
	Height = float(InLook.Height / 100.0);
	Setback = float(InLook.Setback / 100.0);
	MassShape = InLook.Shape;
	MassStack = InLook.Stack;
	MassOverhang = InLook.Overhang;
	CornerStyle = InLook.CornerStyle;
}

void ACSCityLotHandleActor::ReadLook(ACSCityFieldActor* Field)
{
	if (bManual)
	{
		if (const FCSCityManualLot* Held = Field ? Field->PeekManualLot(ManualId) : nullptr)
		{
			ShowLook(FCSCityManualLotLook::Of(*Held));
			const TCHAR* Came = Held->Origin == ECSCityManualLotOrigin::Placed ? TEXT("placed by hand") : TEXT("moved from a batch plot");
			Status = FString::Printf(TEXT("Manual building %lld, %s%s"), ManualId, Came, Field->IsManualLotBuilt(ManualId) ? TEXT("") : TEXT(": not built here (over a path, or across a terrace's side)"));
			return;
		}
		// Its manual building undone away: the batch plot's handle again if it came from one (its plot stands again once its network has derived
		// there), else nothing to show.
		ACSRoadNetworkActor* Former = FormerNetwork.Get();
		if (!Former || FormerLotId == 0)
		{
			Status = FString::Printf(TEXT("Manual building %lld is not in the table any more"), ManualId);
			return;
		}
		Assign(false, 0, Former, FormerLotId);
	}
	if (bLookRead) return;
	ACSRoadNetworkActor* From = Network.Get();
	FCSCityManualLot Lot;
	// Not standing (yet: an undo its network has not derived since): looked for again next time.
	if (!From || !From->ManualLotOf(LotId, Lot))
	{
		Status = FString::Printf(TEXT("Batch plot %llu is not standing"), LotId);
		return;
	}
	ShowLook(FCSCityManualLotLook::Of(Lot));
	Status = FString::Printf(TEXT("Batch plot %llu of %s: a change here makes it a manual building where it stands"), LotId, *From->GetActorNameOrLabel());
	bLookRead = true;
}

bool ACSCityLotHandleActor::LookNow(FCSCityManualLotLook& Out) const
{
	FCSCityManualLot Lot;
	if (bManual)
	{
		const ACSCityFieldActor* Field = ACSCityFieldActor::Find(GetWorld());
		const FCSCityManualLot* Held = Field ? Field->PeekManualLot(ManualId) : nullptr;
		if (!Held) return false;
		Out = FCSCityManualLotLook::Of(*Held);
		return true;
	}
	const ACSRoadNetworkActor* From = Network.Get();
	if (!From || !From->ManualLotOf(LotId, Lot)) return false;
	Out = FCSCityManualLotLook::Of(Lot);
	return true;
}

bool ACSCityLotHandleActor::SetLook(const FCSCityManualLotLook& InLook, bool bFinished)
{
	bool bSet = false;
	// A batch plot's: into the table where it stands, of this look (as a drag's first step, with no step).
	if (!bManual) bSet = Convert(FVector::ZeroVector, &InLook);
	else if (ACSCityFieldActor* Field = ACSCityFieldActor::Find(GetWorld())) bSet = Field->SetManualLook(ManualId, InLook, bFinished);
	// The panel shows what its building has now: what was set, or (not set) what stands.
	bLookRead = false;
	ReadLook(ACSCityFieldActor::Find(GetWorld()));
	if (!bSet) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: nothing took the panel's change (%s)"), *GetName(), *Status);
	return bSet;
}

#if WITH_EDITOR
void ACSCityLotHandleActor::PostEditMove(bool bFinished)
{
	Super::PostEditMove(bFinished);
	// It only moves: a turn or a scale put back.
	if (!GetActorQuat().Equals(FQuat::Identity, 1e-6)) SetActorRotation(FQuat::Identity);
	if (!GetActorScale3D().Equals(FVector::OneVector, 1e-6)) SetActorScale3D(FVector::OneVector);
	const FVector Now = GetActorLocation();
	const FVector Step = Now - LastConsumed;
	LastConsumed = Now;
	if (!Step.IsNearlyZero(0.01))
	{
		const bool bFirst = !bDragging;
		bDragging = true;
		if (!bManual)
		{
			// A batch plot's first step: into the field's table, the step with it.
			if (bFirst && !Convert(Step)) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: batch plot %llu is not standing any more; nothing moved"), *GetName(), LotId);
		}
		else if (ACSCityFieldActor* Field = ACSCityFieldActor::Find(GetWorld()))
		{
			Field->MoveManualLot(ManualId, Step);
		}
	}
	if (!bFinished) return;
	bDragging = false;
	if (!bManual) return;
	if (ACSCityFieldActor* Field = ACSCityFieldActor::Find(GetWorld())) Field->EndManualEdit();
}

void ACSCityLotHandleActor::PostEditChangeProperty(FPropertyChangedEvent& Event)
{
	Super::PostEditChangeProperty(Event);
	// Only the panel's values (the rest of it is the scan's and its drag's): the one that changed is set on its building's look as it is now
	// (several handles selected: that value on each).
	const FName Name = Event.GetMemberPropertyName();
	if (!CSCityLotHandle_TakePanelValue(*this, Name, nullptr)) return;
	FCSCityManualLotLook Now;
	if (!LookNow(Now))
	{
		ReadLook(ACSCityFieldActor::Find(GetWorld()));
		return;
	}
	CSCityLotHandle_TakePanelValue(*this, Name, &Now);
	// A slider's steps: the table and the facade follow each one; what stands round a setback is told at the last.
	SetLook(Now, (Event.ChangeType & EPropertyChangeType::Interactive) == 0);
}

bool ACSCityLotHandleActor::CanDeleteSelectedActor(FText& OutReason) const
{
	OutReason = LOCTEXT("NoDelete", "A plot's handle only moves its plot.");
	return false;
}
#endif

#undef LOCTEXT_NAMESPACE
