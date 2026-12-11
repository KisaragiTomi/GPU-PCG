#include "CSCityManualFacades.h"

#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityFacadeResidency.h"
#include "CSCityFieldActor.h"
#include "CSCityManualLot.h"
#include "CSGpuInstancedMeshComponent.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

namespace
{
// A cold page's square of the world (cm).
FBox2D CSCityManualFacades_Box(const FIntPoint& Key)
{
	const FVector2D Min(double(Key.X) * CSCity::ManualPageCm, double(Key.Y) * CSCity::ManualPageCm);
	return FBox2D(Min, Min + FVector2D(CSCity::ManualPageCm));
}
}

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

FManualFacades::FManualFacades(ACSCityFieldActor& InField) : Field(&InField)
{
	ResidencyTicker = AddFacadeResidencyTicker(InField.GetWorld(), InField.GetName(), [this]() { return TickResidency(); });
}

FManualFacades::~FManualFacades()
{
	FTSTicker::RemoveTicker(ResidencyTicker);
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
	// Out of an unloaded page: nothing drawn to take out; the page forgotten with its last building.
	if (Unloaded.Contains(Was))
	{
		if (!HasLots(Was)) Unloaded.Remove(Was);
		return;
	}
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
	if (!Pages.Contains(Key))
	{
		// A page unloaded, or one no one decided on yet: a building cooling has it drawn now (its hot page goes only once its cold key has
		// landed); any other is only kept there if the page is unloaded or starts so, and written when it swaps in.
		if (Hot.Contains(Lot.Id)) SwapInPage(Key);
		else if (Unloaded.Contains(Key) || !StartsResident(Key))
		{
			Unloaded.Add(Key);
			WaitingForKits.Remove(Lot.Id);
			PageOfLot.Add(Lot.Id, Key);
			return;
		}
	}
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
	Unloaded.Reset();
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

bool FManualFacades::HasLots(const FIntPoint& Key) const
{
	for (const TPair<int64, FIntPoint>& Pair : PageOfLot) if (Pair.Value == Key) return true;
	return false;
}

bool FManualFacades::StartsResident(const FIntPoint& Key) const
{
	const ACSCityFieldActor* Owner = Field.Get();
	const FFacadeResidency Settings = FFacadeResidency::Now();
	TArray<FVector2D, TInlineAllocator<4>> Views;
	if (!ResidencyTicker.IsValid() || !Owner || !Settings.bOn || !FacadeViews(Owner->GetWorld(), Views)) return true;
	return FacadePageStartsResident(Settings, FacadeViewDistance(Views, CSCityManualFacades_Box(Key)), Pages.Num());
}

bool FManualFacades::TickResidency()
{
	const ACSCityFieldActor* Owner = Field.Get();
	if (!Owner) return false;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FacadeResidency);
	const FFacadeResidency Settings = FFacadeResidency::Now();
	TArray<FVector2D, TInlineAllocator<4>> Views;
	const bool bViews = Settings.bOn && FacadeViews(Owner->GetWorld(), Views);
	if (!bViews && Unloaded.Num() == 0) return true;
	// The cold pages drawn and those unloaded, as a road network weighs its own (the hot pages are not among them).
	TArray<FFacadeResidencyPage> Weighed;
	for (const TPair<FIntPoint, FPage>& Pair : Pages) Weighed.Add({ Pair.Key, bViews ? FacadeViewDistance(Views, CSCityManualFacades_Box(Pair.Key)) : 0.0, true });
	for (const FIntPoint& Key : Unloaded) Weighed.Add({ Key, bViews ? FacadeViewDistance(Views, CSCityManualFacades_Box(Key)) : 0.0, false });
	const FFacadeResidencyPlan Plan = PlanFacadeResidency(Settings, bViews, Weighed);
	// A page a building cooling waits on stays: its hot page goes once its cold key there has landed (Tick).
	TSet<FIntPoint> Waited;
	for (const TPair<int64, FHot>& Pair : Hot) if (const FIntPoint* Cold = Pair.Value.bCooling ? PageOfLot.Find(Pair.Key) : nullptr) Waited.Add(*Cold);
	for (const FIntPoint& Key : Plan.Unload) if (!Waited.Contains(Key)) UnloadPage(Key);
	// Swapped in from the table as the CPU has it: not while a readback is on its way to change it.
	if (Plan.SwapIn.Num() > 0 && !Owner->IsReadbackPending()) for (const FIntPoint& Key : Plan.SwapIn) SwapInPage(Key);
	return true;
}

void FManualFacades::UnloadPage(const FIntPoint& Key)
{
	FPage* Page = Pages.Find(Key);
	if (!Page) return;
	// Its components destroyed and its rows let go now: a write of it on its way lands on nothing.
	ReleaseFacadePage(Page->Page);
	Pages.Remove(Key);
	// Kept while a building is in it (one only waiting for its kits is written where it then stands once they are in, KitsReady).
	if (HasLots(Key)) Unloaded.Add(Key);
	Publish();
}

void FManualFacades::SwapInPage(const FIntPoint& Key)
{
	Unloaded.Remove(Key);
	const ACSCityFieldActor* Owner = Field.Get();
	// Those hot aside: their hot pages draw them, and a cold write of theirs is their own (Cool).
	TArray<int64> Ids;
	for (const TPair<int64, FIntPoint>& Pair : PageOfLot) if (Pair.Value == Key && !Hot.Contains(Pair.Key)) Ids.Add(Pair.Key);
	Ids.Sort();
	// The page made now, even if none of them can be written yet (a kit loading: written once it is in): it is drawn from here on.
	FFacadePage& Into = ColdPage(Key);
	// Where the table has each on the CPU, with no wait: what a readback brings back later is scanned and written again.
	for (const int64 Id : Ids) if (const FCSCityManualLot* Lot = Owner ? Owner->PeekManualLot(Id) : nullptr) WriteInto(*Lot, Into, /*bHot*/ false);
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
