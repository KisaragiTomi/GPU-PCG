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
// Tests: City.ManualFacades.
#pragma once

#include "CoreMinimal.h"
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

	// Game thread. Written (again) where it now stands; hot, into its hot page.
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
	// Written into Into (cold: its key in its page; hot: the hot page's one key); false while its kits load.
	bool WriteInto(const FCSCityManualLot& Lot, FFacadePage& Into, bool bHot);
	FFacadePage& ColdPage(const FIntPoint& Key);
	void DropCold(int64 Id);
	void Publish();
};
}
