#include "CSCityManualFacades.h"

#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityFieldActor.h"
#include "CSCityManualLot.h"
#include "CSGpuInstancedMeshComponent.h"

namespace CSCity
{
FIntPoint ManualPageOf(const FVector2D& World)
{
	return FIntPoint(FMath::FloorToInt32(World.X / ManualPageCm), FMath::FloorToInt32(World.Y / ManualPageCm));
}

FFacadeBuilding ManualBuilding(const FCSCityManualLot& Lot)
{
	FFacadeBuilding Building;
	Building.Block.Base = FVector(Lot.Centre, Lot.Base);
	Building.Block.Front = Lot.Front.IsNearlyZero() ? FVector2D::UnitX() : Lot.Front.GetSafeNormal();
	Building.Block.Width = Lot.Width;
	Building.Block.Depth = Lot.Depth;
	Building.Block.Height = Lot.Height;
	Building.Seed = Lot.Seed;
	Building.DoorAt = Lot.DoorAt;
	Building.Shape = Lot.Shape;
	Building.Stack = Lot.Stack;
	Building.Overhang = Lot.Overhang;
	Building.bLockMassing = Lot.bLockMassing;
	Building.CornerStyle = Lot.CornerStyle;
	Building.Drop = Lot.Drop;
	Building.DropX = Lot.DropX;
	Building.DropY = Lot.DropY;
	Building.FrontRoom = Lot.FrontRoom;
	return Building;
}

FIntPoint ManualFacadeKey(int64 Id)
{
	const uint64 Bits = uint64(Id);
	return FIntPoint(int32(uint32(Bits & 0xffffffffull)), int32(uint32(Bits >> 32)));
}

FManualFacades::FManualFacades(ACSCityFieldActor& InField) : Field(&InField) {}

FManualFacades::~FManualFacades()
{
	ReleaseAll();
}

FFacadePage& FManualFacades::ColdPage(const FIntPoint& Key)
{
	FPage& Held = Pages.FindOrAdd(Key);
	if (!Held.Page)
	{
		ACSCityFieldActor* Owner = Field.Get();
		FFacadePageSetup Setup;
		Setup.Owner = Owner;
		Setup.Parent = Owner ? Owner->GetRootComponent() : nullptr;
		Setup.Name = FString::Printf(TEXT("Manual_%d_%d"), Key.X, Key.Y);
		Setup.bManyKeys = true;
		Setup.Origin = FVector((double(Key.X) + 0.5) * ManualPageCm, (double(Key.Y) + 0.5) * ManualPageCm, 0.0);
		Setup.OnComponents = [this, Key](TConstArrayView<UCSGpuInstancedMeshComponent*> Components)
		{
			if (FPage* Page = Pages.Find(Key)) Page->Components = TArray<UCSGpuInstancedMeshComponent*>(Components);
			Publish();
		};
		Held.Page = MakeFacadePage(MoveTemp(Setup));
	}
	return *Held.Page;
}

bool FManualFacades::WriteInto(const FCSCityManualLot& Lot, FFacadePage& Into, bool bHot)
{
	ACSCityFieldActor* Owner = Field.Get();
	if (!Owner) return false;
	UCSCityFacadeKit* Kit = Lot.Kit ? Lot.Kit.Get() : UCSCityFacadeKit::Default();
	if (!Kit) return false;
	TArray<const UCSCityFacadeKit*> Styles;
	for (const TObjectPtr<UCSCityFacadeKit>& Style : Lot.StyleKits) Styles.Add(Style.Get());
	TArray<TSharedRef<const FFacadeKitTables>> Banks;
	// One waiter for every building (a later ask takes the earlier's place): what waited is written once they are in.
	if (!FindKitBanks(*Kit, Styles, Banks, Owner, [Weak = TWeakObjectPtr<ACSCityFieldActor>(Owner)]()
	{
		if (ACSCityFieldActor* Ready = Weak.Get()) Ready->ManualKitsReady();
	}))
	{
		WaitingForKits.Add(Lot.Id);
		return false;
	}
	WaitingForKits.Remove(Lot.Id);
	const FFacadeBuilding Building = ManualBuilding(Lot);
	// Several keys: rows about the page's origin (the Origin given is not read); one key: about the building's base.
	WriteFacade(Into, bHot ? FIntPoint::ZeroValue : ManualFacadeKey(Lot.Id), Building.Block.Base, MakeArrayView(Banks), MakeArrayView(&Building, 1));
	return true;
}

void FManualFacades::DropCold(int64 Id)
{
	FIntPoint Was;
	if (!PageOfLot.RemoveAndCopyValue(Id, Was)) return;
	FPage* Page = Pages.Find(Was);
	if (!Page || !Page->Page) return;
	RemoveFacadeKey(*Page->Page, ManualFacadeKey(Id));
	if (FacadePageKeys(*Page->Page) > 0) return;
	// Its last one: the page goes (its components went with RemoveFacadeKey).
	ReleaseFacadePage(Page->Page);
	Pages.Remove(Was);
	Publish();
}

void FManualFacades::Write(const FCSCityManualLot& Lot)
{
	if (Lot.Id == 0) return;
	if (FHot* Held = Hot.Find(Lot.Id); Held && !Held->bCooling)
	{
		if (Held->Page) WriteInto(Lot, *Held->Page, /*bHot*/ true);
		return;
	}
	const FIntPoint Key = ManualPageOf(Lot.Centre);
	// Moved to another square: out of the page it was in.
	if (const FIntPoint* Was = PageOfLot.Find(Lot.Id); Was && *Was != Key) DropCold(Lot.Id);
	if (!WriteInto(Lot, ColdPage(Key), /*bHot*/ false)) return;
	PageOfLot.Add(Lot.Id, Key);
}

void FManualFacades::Prune(const TSet<int64>& Keep)
{
	TSet<int64> Held;
	for (const TPair<int64, FIntPoint>& Pair : PageOfLot) Held.Add(Pair.Key);
	for (const TPair<int64, FHot>& Pair : Hot) Held.Add(Pair.Key);
	for (const int64 Id : WaitingForKits) Held.Add(Id);
	for (const int64 Id : Held) if (!Keep.Contains(Id)) Remove(Id);
}

void FManualFacades::Remove(int64 Id)
{
	WaitingForKits.Remove(Id);
	DropCold(Id);
	FHot Held;
	if (Hot.RemoveAndCopyValue(Id, Held)) ReleaseFacadePage(Held.Page);
	Publish();
}

void FManualFacades::Heat(const FCSCityManualLot& Lot, USceneComponent* Parent)
{
	ACSCityFieldActor* Owner = Field.Get();
	if (!Owner || Lot.Id == 0 || !Parent) return;
	FHot& Held = Hot.FindOrAdd(Lot.Id);
	// Hot again before it had cooled: the cold write on its way stays, the hot page draws it meanwhile.
	Held.bCooling = false;
	if (!Held.Page)
	{
		FFacadePageSetup Setup;
		Setup.Owner = Owner;
		Setup.Parent = Parent;
		Setup.Name = FString::Printf(TEXT("ManualHot_%lld"), Lot.Id);
		Setup.bFollowParent = true;
		const int64 Id = Lot.Id;
		Setup.OnComponents = [this, Id](TConstArrayView<UCSGpuInstancedMeshComponent*> Components)
		{
			if (FHot* Found = Hot.Find(Id)) Found->Components = TArray<UCSGpuInstancedMeshComponent*>(Components);
			Publish();
		};
		Held.Page = MakeFacadePage(MoveTemp(Setup));
	}
	Held.bDropCold = PageOfLot.Contains(Lot.Id);
	WriteInto(Lot, *Held.Page, /*bHot*/ true);
}

void FManualFacades::Cool(const FCSCityManualLot& Lot)
{
	FHot* Held = Hot.Find(Lot.Id);
	if (!Held)
	{
		Write(Lot);
		return;
	}
	Held->bCooling = true;
	Held->bDropCold = false;
	Write(Lot);
	// A kit still loading: no cold write on its way to wait for; the hot page stays until it is in.
}

void FManualFacades::Tick()
{
	TArray<int64> Done;
	for (TPair<int64, FHot>& Pair : Hot)
	{
		FHot& Held = Pair.Value;
		if (!Held.Page) continue;
		const bool bHotIn = FacadeKeyState(*Held.Page, FIntPoint::ZeroValue) == EFacadeKeyState::Written;
		if (!Held.bCooling && Held.bDropCold && bHotIn)
		{
			Held.bDropCold = false;
			DropCold(Pair.Key);
		}
		if (!Held.bCooling) continue;
		const FIntPoint* Cold = PageOfLot.Find(Pair.Key);
		const FPage* Page = Cold ? Pages.Find(*Cold) : nullptr;
		if (!Page || !Page->Page || FacadeKeyState(*Page->Page, ManualFacadeKey(Pair.Key)) != EFacadeKeyState::Written) continue;
		Done.Add(Pair.Key);
	}
	for (const int64 Id : Done)
	{
		FHot Held;
		if (Hot.RemoveAndCopyValue(Id, Held)) ReleaseFacadePage(Held.Page);
	}
	if (Done.Num() > 0) Publish();
}

bool FManualFacades::IsBusy() const
{
	if (Hot.Num() > 0 || WaitingForKits.Num() > 0) return true;
	for (const TPair<FIntPoint, FPage>& Pair : Pages) if (Pair.Value.Page && FacadePagePending(*Pair.Value.Page)) return true;
	return false;
}

void FManualFacades::ReleaseAll()
{
	for (TPair<FIntPoint, FPage>& Pair : Pages) ReleaseFacadePage(Pair.Value.Page);
	Pages.Reset();
	for (TPair<int64, FHot>& Pair : Hot) ReleaseFacadePage(Pair.Value.Page);
	Hot.Reset();
	PageOfLot.Reset();
	WaitingForKits.Reset();
	Publish();
}

void FManualFacades::KitsReady()
{
	if (!FindLot) return;
	const TArray<int64> Waiting = WaitingForKits.Array();
	WaitingForKits.Reset();
	for (const int64 Id : Waiting) if (const FCSCityManualLot* Lot = FindLot(Id)) Write(*Lot);
}

void FManualFacades::Publish()
{
	if (!OnComponents) return;
	TArray<UCSGpuInstancedMeshComponent*> All;
	for (const TPair<FIntPoint, FPage>& Pair : Pages) All.Append(Pair.Value.Components);
	for (const TPair<int64, FHot>& Pair : Hot) All.Append(Pair.Value.Components);
	OnComponents(MoveTemp(All));
}

bool FManualFacades::ColdPageOfForTest(int64 Id, FIntPoint& Out) const
{
	const FIntPoint* Found = PageOfLot.Find(Id);
	if (!Found) return false;
	Out = *Found;
	return true;
}

TSharedPtr<FFacadePage> FManualFacades::PageForTest(const FIntPoint& Page) const
{
	const FPage* Found = Pages.Find(Page);
	return Found ? Found->Page : nullptr;
}

TSharedPtr<FFacadePage> FManualFacades::HotPageForTest(int64 Id) const
{
	const FHot* Found = Hot.Find(Id);
	return Found ? Found->Page : nullptr;
}
}
