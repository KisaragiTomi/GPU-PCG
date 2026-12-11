// CityEditGpu wave 11 U: which facade pages an owner keeps drawn (resident) and which it unloads, by how far they lie from the editor's views
// (CSCityFacade.h, "Residency", has the rules). Each owner keeps its own pages and its own pool, and asks these each tick: there is no manager
// above the owners, nor a budget across them (CityEditGpu_Plan.md 4.1).
#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"

class UWorld;

namespace CSCity
{
// The residency's settings as the CVars have them now (game thread).
struct FFacadeResidency
{
	// CSCity.FacadeResidency: off, every page is resident (those unloaded swap back in, a few a tick).
	bool bOn = true;
	// A page within RadiusCm of a view swaps in; one farther than RadiusCm + MarginCm from every view is unloaded (horizontal distances, cm).
	double RadiusCm = 100000.0;
	double MarginCm = 25600.0;
	// The pool: at most this many pages an owner keeps resident (0 or less: no cap).
	int32 Pages = 48;
	// At most this many pages an owner swaps in, and unloads, a tick (0 or less: no limit).
	int32 SwapInPages = 1;
	int32 UnloadPages = 1;

	static FFacadeResidency Now();
};

// Where World is looked at from (world XY, cm): an override set for it (SetFacadeViewsForTest, CSCity.FacadeViewAt); else, in an editor world
// (not in a commandlet, not while automation tests run, which would follow wherever the editor's camera is), every perspective level viewport
// on it. False with none: then every page is resident (PIE and game worlds have none).
bool FacadeViews(const UWorld* World, TArray<FVector2D, TInlineAllocator<4>>& OutViews);
// The horizontal distance from the nearest view to a box (cm; 0 inside it).
double FacadeViewDistance(TConstArrayView<FVector2D> Views, const FBox2D& Box);
// Tests and measurements: World's views from now on, whatever its viewports show (null: none set, the viewports again; empty: no views at all).
// Game thread.
void SetFacadeViewsForTest(const UWorld* World, const TArray<FVector2D>* Views);

// A page as an owner's plan weighs it: its key, how far it lies from the views, whether it is drawn now.
struct FFacadeResidencyPage
{
	FIntPoint Key = FIntPoint::ZeroValue;
	double Distance = 0.0;
	bool bResident = false;
};
// What an owner does this tick: the resident pages it unloads (farthest first), and the unloaded ones it swaps in (nearest first).
struct FFacadeResidencyPlan
{
	TArray<FIntPoint> Unload;
	TArray<FIntPoint> SwapIn;
};
// With views: the resident pages past RadiusCm + MarginCm go, and the farthest past the pool; the unloaded ones within RadiusCm come, nearest
// first, while the pool has room after this tick's unloads, a resident page giving its place to one nearer by more than MarginCm. Without
// (bViews false: no views, the residency off): nothing goes, and the unloaded pages come back by key, the pool aside. Each list within its
// limit a tick.
FFacadeResidencyPlan PlanFacadeResidency(const FFacadeResidency& Settings, bool bViews, TConstArrayView<FFacadeResidencyPage> Pages);
// Whether a page no one decided on yet (the first time one of its keys is to be written) starts resident: within RadiusCm of a view, and the
// pool, Resident pages full, not full. Else it starts unloaded.
bool FacadePageStartsResident(const FFacadeResidency& Settings, double Distance, int32 Resident);

// How often (s) the owners no road network ticks ask: a building placed by hand, a street, a city field's manual buildings.
inline constexpr double FacadeResidencyPeriod = 0.25;
// The core ticker of such an owner, in an editor world (not in a commandlet): Tick every FacadeResidencyPeriod seconds of the ticker's time,
// from a phase drawn from Name, so that owners made in the same frame do not all ask in the same frame (a view come near swaps them in over a
// period, not in one frame); it stops once Tick returns false. Elsewhere none (an invalid handle): an owner with no ticker keeps its pages
// resident.
FTSTicker::FDelegateHandle AddFacadeResidencyTicker(const UWorld* World, const FString& Name, TFunction<bool()> Tick);
// Whether an owner of one page (a building placed by hand, a street) keeps it unloaded, Box (world XY, cm) round what it draws: with views
// and the residency on, past RadiusCm + MarginCm from every view; unloaded already, or deciding on its page for the first time (bUnloaded),
// past RadiusCm. Never with no views, the residency off or an invalid Box.
bool FacadeOneUnloaded(const UWorld* World, const FBox2D& Box, bool bUnloaded);
}
