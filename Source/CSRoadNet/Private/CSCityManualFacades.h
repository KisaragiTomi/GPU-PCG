// The manual buildings' facades (CityLotEdit, 2026-11-27; the plan: CityLotEdit_Plan.md 2.4): the field's manual plot table (CSCityManualLot.h,
// CSCityManualLots.h) put together from each one's kit, as a batch building is (CSCityFacade.h), its components the field actor's (the user's
// ruling of 11-27: 「让属性场actor拥有手动楼 组件」).
//
// Rules
//  - Cold: the world in ManualPageCm squares from the world's origin, a page of several keys each (FFacadePage, bManyKeys), its origin the
//    square's middle; a building is in the page of its box's middle, its key its id (low and high words). So a building edited rewrites the
//    families of its square's page only, and a thousand buildings are a page's few families, not a component a slot each.
//  - Hot: a building being handled (its handle selected or dragged, CSCityLotHandles.h) is drawn by a page of one key of its own whose
//    components follow the handle (bFollowParent; a write that lands while the handle moves on keeps its place relative to it, LandSlot), so
//    that a drag rewrites nothing. Its cold key goes once the hot page has landed; back cold, the hot page goes once its cold key has landed:
//    there is no frame without it either way.
//  - A kit still loading (FindKitBanks): the building is written once it is in.
//  - Residency (CityEditGpu wave 11 U; CSCityFacade.h, "Residency"): a cold page far from every view is unloaded (its components and rows let
//    go; the buildings in it still in PageOfLot) by a core ticker of its own (the field's runs only while something is on its way), and written
//    again from the field's table as the CPU has it (PeekManualLot) once a view comes near, not while a readback of the table is on its way.
//    A building written into an unloaded page meanwhile is only kept there. The pages are weighed and limited as a road network's are (its
//    pool, a few a tick). A hot page is never unloaded (the user has it in hand), nor a cold page a building cooling waits on; a building
//    cooling into a page unloaded, or not decided on yet, has it drawn at once, whatever the tick's limits: its hot page goes only once its
//    cold key has landed.
// Tests: City.ManualFacades, City.FacadeResidencyManual.
#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "UObject/WeakObjectPtr.h"

class ACSCityFieldActor;
class UCSGpuInstancedMeshComponent;
class USceneComponent;
struct FCSCityManualLot;

namespace CSCity
{
class FFacadePage;
struct FFacadeBuilding;

// The side of the squares the cold pages cover (cm): as a road network's automatic building data (CSCityFacade.h; 2 x 256 m tiles).
inline constexpr double ManualPageCm = 51200.0;
// The square a point is in.
FIntPoint ManualPageOf(const FVector2D& World);
// A manual building's building, as its plot says.
FFacadeBuilding ManualBuilding(const FCSCityManualLot& Lot);
// A manual building's key in its page.
FIntPoint ManualFacadeKey(int64 Id);

class FManualFacades
{
public:
	explicit FManualFacades(ACSCityFieldActor& InField);
	~FManualFacades();

	// Game thread. Written (again) where it now stands; hot, into its hot page; into a cold page unloaded, only kept there.
	void Write(const FCSCityManualLot& Lot);
	// Every one held but those of Keep gone (a load, an undo: those kept are written again after their scans).
	void Prune(const TSet<int64>& Keep);
	// Every page's key of it, and its hot page, gone.
	void Remove(int64 Id);
	// Hot (above): drawn by a page of its own following Parent.
	void Heat(const FCSCityManualLot& Lot, USceneComponent* Parent);
	// Back cold, written where it now stands.
	void Cool(const FCSCityManualLot& Lot);
	bool IsHot(int64 Id) const { return Hot.Contains(Id); }
	// The hand-overs waiting for a landing (the field's ticker).
	void Tick();
	bool IsBusy() const;
	// Every page and component let go.
	void ReleaseAll();
	// The kits a write waited for are in: those it waited for written.
	void KitsReady();

	// The field's: a building of its table by id (null: gone), and every component whenever they change (its garbage collection).
	TFunction<const FCSCityManualLot*(int64)> FindLot;
	TFunction<void(TArray<UCSGpuInstancedMeshComponent*>&&)> OnComponents;

	// Tests: the cold page a building is in (false: none), the pages, and whether its hot page is there.
	bool ColdPageOfForTest(int64 Id, FIntPoint& Out) const;
	int32 PagesForTest() const { return Pages.Num(); }
	TSharedPtr<FFacadePage> PageForTest(const FIntPoint& Page) const;
	TSharedPtr<FFacadePage> HotPageForTest(int64 Id) const;
	// Tests: the cold pages unloaded.
	const TSet<FIntPoint>& UnloadedForTest() const { return Unloaded; }

private:
	TWeakObjectPtr<ACSCityFieldActor> Field;
	struct FPage
	{
		TSharedPtr<FFacadePage> Page;
		TArray<UCSGpuInstancedMeshComponent*> Components;
	};
	TMap<FIntPoint, FPage> Pages;
	// The cold page each building is written into.
	TMap<int64, FIntPoint> PageOfLot;
	struct FHot
	{
		TSharedPtr<FFacadePage> Page;
		TArray<UCSGpuInstancedMeshComponent*> Components;
		// Its cold key to go once the hot page has landed; the hot page to go once the cold key has landed.
		bool bDropCold = false;
		bool bCooling = false;
	};
	TMap<int64, FHot> Hot;
	TSet<int64> WaitingForKits;
	// The cold pages unloaded, each with a building in PageOfLot (none of them in Pages); and the ticker that unloads and swaps them in.
	TSet<FIntPoint> Unloaded;
	FTSTicker::FDelegateHandle ResidencyTicker;
	// Written into Into (cold: its key in its page; hot: the hot page's one key); false while its kits load.
	bool WriteInto(const FCSCityManualLot& Lot, FFacadePage& Into, bool bHot);
	FFacadePage& ColdPage(const FIntPoint& Key);
	void DropCold(int64 Id);
	void Publish();
	// Whether a building is in a cold page (PageOfLot).
	bool HasLots(const FIntPoint& Key) const;
	// Whether a cold page no one decided on yet starts resident (with no ticker, always).
	bool StartsResident(const FIntPoint& Key) const;
	// The residency, from the ticker; false once the field is gone (the ticker stops).
	bool TickResidency();
	// A cold page's components destroyed and its rows let go now; kept as unloaded while a building is in it.
	void UnloadPage(const FIntPoint& Key);
	// A cold page made again (if there is none) and each building in it written, those hot aside.
	void SwapInPage(const FIntPoint& Key);
};
}
