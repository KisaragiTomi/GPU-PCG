#include "CSCityLotEditActor.h"

#include "CSCityBuildingActor.h"
#include "CSCityManualLot.h"
#include "Components/BillboardComponent.h"
#include "Components/StaticMeshComponent.h"
#include "CSCityFieldActor.h"
#include "CSCityLotHandleActor.h"
#include "CSCityLotHandles.h"
#include "CSCityLotsGpu.h"
#include "CSCityManualLots.h"
#include "CSRoadNet.h"
#include "CSRoadNetworkActor.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#if WITH_EDITOR
#include "Editor.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Notifications/NotificationManager.h"
#include "LevelEditorViewport.h"
#include "ScopedTransaction.h"
#include "Widgets/Notifications/SNotificationList.h"
#endif

namespace
{
// The handles' look: the engine's sphere, in a colour of their own.
const TCHAR* CSCityLotEdit_MarkerMesh = TEXT("/Engine/BasicShapes/Sphere.Sphere");
const TCHAR* CSCityLotEdit_MarkerMaterial = TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial");

// The field of World without catching its copy up (a frame's look; whatever reads the manual buildings on the CPU lands them itself).
ACSCityFieldActor* CSCityLotEdit_Field(UWorld* World)
{
	if (!World) return nullptr;
	for (TActorIterator<ACSCityFieldActor> It(World); It; ++It) if (IsValid(*It)) return *It;
	return nullptr;
}
}

ACSCityLotEditActor::ACSCityLotEditActor()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = true;
	USceneComponent* Root = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
	RootComponent = Root;
#if WITH_EDITORONLY_DATA
	if (UBillboardComponent* Sprite = CreateEditorOnlyDefaultSubobject<UBillboardComponent>(TEXT("Sprite"))) Sprite->SetupAttachment(Root);
#endif
	bIsEditorOnlyActor = true;
}

ACSCityLotEditActor* ACSCityLotEditActor::Active(const UWorld* World, bool bWarn)
{
	if (!World) return nullptr;
	ACSCityLotEditActor* First = nullptr;
	int32 Count = 0;
	for (TActorIterator<ACSCityLotEditActor> It(World); It; ++It)
	{
		if (!IsValid(*It) || It->IsTemplate()) continue;
		if (!First) First = *It;
		Count++;
	}
	if (bWarn && Count > 1) Warn(World, FText::FromString(FString::Printf(TEXT("%d BP_CityLotEdit in the level: only the first (%s) works; delete the others."), Count, *First->GetActorNameOrLabel())));
	return First;
}

void ACSCityLotEditActor::Warn(const UWorld* World, const FText& Text)
{
	UE_LOG(LogCSRoadNet, Warning, TEXT("%s"), *Text.ToString());
#if WITH_EDITOR
	if (!World || World->IsGameWorld() || !FSlateApplication::IsInitialized()) return;
	FNotificationInfo Info(Text);
	Info.ExpireDuration = 6.0f;
	FSlateNotificationManager::Get().AddNotification(Info);
#endif
}

bool ACSCityLotEditActor::CheckFirst(bool bAlways)
{
	const UWorld* World = GetWorld();
	ACSCityLotEditActor* First = Active(World);
	if (First == this)
	{
		bToldNotFirst = false;
		return true;
	}
	if (bAlways || !bToldNotFirst)
	{
		Warn(World, FText::FromString(FString::Printf(TEXT("%s does nothing: only the level's first BP_CityLotEdit (%s) works; delete this one."), *GetActorNameOrLabel(), First ? *First->GetActorNameOrLabel() : TEXT("none"))));
		bToldNotFirst = true;
	}
	return false;
}

void ACSCityLotEditActor::ToggleLotHandles()
{
	SetLotHandlesShown(!bShowHandles);
}

void ACSCityLotEditActor::SetLotHandlesShown(bool bShown)
{
	// Only the level's first works; another's buttons do nothing but say so.
	if (GetWorld() && !GetWorld()->IsGameWorld() && !CheckFirst(/*bAlways*/ true)) return;
	bShowHandles = bShown;
	if (!bShowHandles) ReleaseHandles();
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: plot handles %s"), *GetName(), bShowHandles ? TEXT("shown") : TEXT("hidden"));
}

void ACSCityLotEditActor::CollectBuildingActors()
{
	UWorld* World = GetWorld();
	if (!World || World->IsGameWorld() || !CheckFirst(/*bAlways*/ true)) return;
	TArray<ACSCityBuildingActor*> Buildings;
	for (ACSCityBuildingActor* Building : TActorRange<ACSCityBuildingActor>(World)) if (IsValid(Building)) Buildings.Add(Building);
	TakeIn(Buildings);
}

int32 ACSCityLotEditActor::TakeIn(const TArray<ACSCityBuildingActor*>& Buildings)
{
	UWorld* World = GetWorld();
	if (!World || World->IsGameWorld() || !CheckFirst(/*bAlways*/ true)) return 0;
	TArray<ACSCityBuildingActor*> Taking;
	for (ACSCityBuildingActor* Building : Buildings) if (IsValid(Building) && Building->GetWorld() == World) Taking.Add(Building);
	if (Taking.IsEmpty()) return 0;
#if WITH_EDITOR
	const FScopedTransaction Transaction(FText::FromString(TEXT("Take buildings into the GPU table")));
#endif
	ACSCityFieldActor* Field = ACSCityFieldActor::FindOrMake(World);
	if (!Field) return 0;
	int32 Taken = 0;
	for (ACSCityBuildingActor* Building : Taking)
	{
		FCSCityManualLot Lot;
		if (!Building->MakeManualLot(Lot) || Field->AddManualLot(Lot) == 0)
		{
			UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s has no footprint; left as it is"), *GetName(), *Building->GetActorNameOrLabel());
			continue;
		}
		Building->Modify();
#if WITH_EDITOR
		World->EditorDestroyActor(Building, /*bShouldModifyLevel*/ true);
#else
		Building->Destroy();
#endif
		Taken++;
	}
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: %d building(s) placed by hand taken into the GPU table"), *GetName(), Taken);
	return Taken;
}

int32 ACSCityLotEditActor::NumLotHandles() const
{
	return HandlesForTest().Num();
}

TArray<ACSCityLotHandleActor*> ACSCityLotEditActor::HandlesForTest() const
{
	TArray<ACSCityLotHandleActor*> Out;
#if WITH_EDITOR
	for (ACSCityLotHandleActor* Handle : Handles) if (IsValid(Handle) && !Handle->IsTemporarilyHiddenInEditor()) Out.Add(Handle);
#endif
	return Out;
}

void ACSCityLotEditActor::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (!ViewForTest.IsSet()) Step();
}

void ACSCityLotEditActor::Step()
{
#if WITH_EDITOR
	// CityEditGpu wave 12 D5: the handles' game thread a frame (the scan landed and asked again, the handles moved), by name in a trace.
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotHandlesStep);
	UWorld* World = GetWorld();
	if (!World || World->IsGameWorld() || IsTemplate()) return;
	// Only the level's first works (one a level): another shows nothing and says so once, at its first tick (placed, or its level loaded).
	if (!CheckFirst(/*bAlways*/ false) || !bShowHandles)
	{
		if (Handles.Num() > 0) ReleaseHandles();
		Scan.Reset();
		return;
	}
	if (!Scan) Scan = MakeShared<CSCity::FLotHandleScan>();
	TArray<CSCity::FLotHandleRecord> Records;
	if (Scan->TakeLanded(Records)) Apply(Records);
	UpdateHot();
	FVector Camera;
	FVector Direction;
	if (!View(Camera, Direction)) return;
	ACSCityFieldActor* Field = CSCityLotEdit_Field(World);
	const FVector2D Focus = FocusOf(Camera, Direction, Field);
	// Every source of plots: each road network's current set, the field's manual buildings.
	TArray<CSCity::FLotHandleSource> Sources;
	for (ACSRoadNetworkActor* Network : TActorRange<ACSRoadNetworkActor>(World))
	{
		const CSCity::FLotsGpu* Plots = IsValid(Network) ? Network->CurrentLotsGpu() : nullptr;
		if (!Plots) continue;
		CSCity::FLotHandleSource& Source = Sources.AddDefaulted_GetRef();
		Source.Plots = Plots->CurrentSet();
		Source.Pieces = uint32(Plots->NumRows()) * uint32(CSCity::LotPieces);
		Source.Owner = Network;
		Source.Version = (uint64(Plots->BaseSerial()) << 32) | uint64(Plots->CurrentSerial());
	}
	if (Field)
	{
		if (const TSharedPtr<CSCity::FManualLotsGpu> Manual = Field->ManualLotsGpu())
		{
			CSCity::FLotHandleSource& Source = Sources.AddDefaulted_GetRef();
			Source.Manual = Manual->Rt;
			Source.Slots = uint32(Manual->NumSlots());
			Source.Owner = Field;
			Source.Version = Manual->Serial();
		}
	}
	// Twice as many as are shown: the nearest are kept after the sort.
	Scan->Scan(MoveTemp(Sources), Camera, Focus, double(CameraReach) * 100.0, double(FocusReach) * 100.0, FMath::Clamp(MostHandles * 2, 1, 4096));
#endif
}

bool ACSCityLotEditActor::View(FVector& OutCamera, FVector& OutDirection) const
{
	if (ViewForTest.IsSet())
	{
		OutCamera = ViewForTest->Key;
		OutDirection = ViewForTest->Value.GetSafeNormal();
		return !OutDirection.IsNearlyZero();
	}
#if WITH_EDITOR
	const UWorld* World = GetWorld();
	FLevelEditorViewportClient* Client = GCurrentLevelEditingViewportClient;
	if (!Client || Client->GetWorld() != World || !Client->IsPerspective())
	{
		Client = nullptr;
		if (GEditor) for (FLevelEditorViewportClient* Each : GEditor->GetLevelViewportClients()) if (Each && Each->GetWorld() == World && Each->IsPerspective()) Client = Client ? Client : Each;
	}
	if (!Client) return false;
	OutCamera = Client->GetViewLocation();
	OutDirection = Client->GetViewRotation().Vector();
	return true;
#else
	return false;
#endif
}

FVector2D ACSCityLotEditActor::FocusOf(const FVector& Camera, const FVector& Direction, const ACSCityFieldActor* Field) const
{
	// Looking level or up: a reach ahead.
	if (Direction.Z > -0.01) return FVector2D(Camera + Direction * (double(FocusReach) * 100.0));
	// The ground is the field's terraces (none painted: 0): the ray down to a height, that height looked up where it lands, again.
	double Ground = 0.0;
	FVector2D At(Camera);
	for (int32 Pass = 0; Pass < 3; Pass++)
	{
		const double T = (Ground - Camera.Z) / Direction.Z;
		if (T < 0.0) break;
		At = FVector2D(Camera + Direction * T);
		double Height = 0.0;
		if (!Field || !Field->GroundHeightAt(At, Height) || FMath::IsNearlyEqual(Height, Ground, 1.0)) break;
		Ground = Height;
	}
	return At;
}

ACSCityLotHandleActor* ACSCityLotEditActor::MakeHandle()
{
	UWorld* World = GetWorld();
	if (!World) return nullptr;
	FActorSpawnParameters Params;
	Params.ObjectFlags = RF_Transient;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	Params.Owner = this;
#if WITH_EDITOR
	Params.bHideFromSceneOutliner = true;
#endif
	ACSCityLotHandleActor* Handle = World->SpawnActor<ACSCityLotHandleActor>(GetActorLocation(), FRotator::ZeroRotator, Params);
	if (!Handle) return nullptr;
	if (UStaticMesh* Mesh = LoadObject<UStaticMesh>(nullptr, CSCityLotEdit_MarkerMesh, nullptr, LOAD_NoWarn | LOAD_Quiet)) Handle->Marker->SetStaticMesh(Mesh);
	if (UMaterialInterface* Base = LoadObject<UMaterialInterface>(nullptr, CSCityLotEdit_MarkerMaterial, nullptr, LOAD_NoWarn | LOAD_Quiet))
	{
		UMaterialInstanceDynamic* Tint = UMaterialInstanceDynamic::Create(Base, Handle);
		Tint->SetVectorParameterValue(TEXT("Color"), FLinearColor(1.0f, 0.45f, 0.05f));
		Handle->Marker->SetMaterial(0, Tint);
	}
#if WITH_EDITOR
	Handle->SetActorLabel(TEXT("LotHandle"));
#endif
	Handles.Add(Handle);
	return Handle;
}

void ACSCityLotEditActor::Apply(const TArray<CSCity::FLotHandleRecord>& Records)
{
#if WITH_EDITOR
	Handles.RemoveAll([](const TObjectPtr<ACSCityLotHandleActor>& Handle) { return !IsValid(Handle); });
	// The handles by what they stand over.
	ACSCityFieldActor* Field = CSCityLotEdit_Field(GetWorld());
	TMap<TPair<const AActor*, uint64>, int32> ByKey;
	for (int32 H = 0; H < Handles.Num(); H++) if (const AActor* Over = Handles[H]->KeyOwner(Field)) ByKey.Add({ Over, Handles[H]->KeyId() }, H);
	TArray<bool> Kept;
	Kept.Init(false, Handles.Num());
	TArray<const CSCity::FLotHandleRecord*> Fresh;
	int32 Taken = 0;
	const double Lift = double(HandleLift) * 100.0;
	for (const CSCity::FLotHandleRecord& Record : Records)
	{
		if (Taken >= MostHandles) break;
		const AActor* Over = Record.Owner.Get();
		if (!Over) continue;
		Taken++;
		const int32* Found = ByKey.Find({ Over, Record.Id });
		if (!Found)
		{
			Fresh.Add(&Record);
			continue;
		}
		ACSCityLotHandleActor* Handle = Handles[*Found];
		Kept[*Found] = true;
		const FVector Place = Record.Top + FVector(0.0, 0.0, Lift);
		if (Handle->IsDragged() || Handle->GetActorLocation().Equals(Place, 1.0)) continue;
		// Its roof only rose or fell (its height set in its panel) while a page following it draws its building: it stays, else the building
		// would move with it; it goes over the roof once that page has gone (let go, its cold write landed).
		const bool bFollowed = Handle->bManual && Field && Field->IsManualLotHot(Handle->ManualId);
		if (bFollowed && FVector2D(Handle->GetActorLocation()).Equals(FVector2D(Place), 1.0)) continue;
		// Moved elsewhere (an undo): a hot one goes cold first, its page follows the handle.
		const bool bHot = Handle->IsHot();
		if (bHot) Handle->SetHot(false);
		Handle->PlaceAt(Place);
		if (bHot) Handle->SetHot(true);
	}
	// Selected or dragged: kept as they stand, wherever the scan says the plots are.
	for (int32 H = 0; H < Handles.Num(); H++) if (!Kept[H] && (Handles[H]->IsSelected() || Handles[H]->IsDragged())) Kept[H] = true;
	int32 Next = 0;
	for (const CSCity::FLotHandleRecord* Record : Fresh)
	{
		while (Next < Handles.Num() && Kept[Next]) Next++;
		ACSCityLotHandleActor* Handle = nullptr;
		if (Next < Handles.Num())
		{
			Handle = Handles[Next];
			Kept[Next] = true;
		}
		else if ((Handle = MakeHandle()) != nullptr) Kept.Add(true);
		if (!Handle) break;
		Handle->Assign(Record->bManual, int64(Record->Id), Cast<ACSRoadNetworkActor>(Record->Owner.Get()), Record->Id);
		Handle->SetIsTemporarilyHiddenInEditor(false);
		Handle->PlaceAt(Record->Top + FVector(0.0, 0.0, Lift));
	}
	// The rest hidden, kept for later.
	for (int32 H = 0; H < Handles.Num(); H++)
	{
		if (Kept[H]) continue;
		Handles[H]->Assign(false, 0, nullptr, 0);
		Handles[H]->SetIsTemporarilyHiddenInEditor(true);
	}
#endif
}

void ACSCityLotEditActor::UpdateHot()
{
#if WITH_EDITOR
	ACSCityFieldActor* Field = CSCityLotEdit_Field(GetWorld());
	for (ACSCityLotHandleActor* Handle : Handles)
	{
		if (!IsValid(Handle)) continue;
		// Its panel first (a manual building undone away turns it back into its batch plot's handle), then hot while it is handled.
		Handle->RefreshPanel(Field);
		Handle->SetHot(Handle->bManual && (Handle->IsSelected() || Handle->IsDragged()));
	}
#endif
}

void ACSCityLotEditActor::ReleaseHandles()
{
	for (ACSCityLotHandleActor* Handle : Handles)
	{
		if (!IsValid(Handle)) continue;
		Handle->SetHot(false);
		Handle->Destroy();
	}
	Handles.Reset();
}

void ACSCityLotEditActor::Destroyed()
{
	ReleaseHandles();
	Scan.Reset();
	Super::Destroyed();
}

void ACSCityLotEditActor::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	ReleaseHandles();
	Scan.Reset();
	Super::EndPlay(EndPlayReason);
}
