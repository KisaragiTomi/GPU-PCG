// CityEditGpu wave 12 N2-N5: a road network's far views (Saved/CityEditGpu_Wave12/N/design.md, 4.2, 4.3). A building page the facade residency
// unloads (wave 11 U: CSCity::FFacadeResidency; CSCityFacade.h, "Residency") is drawn as transient Nanite static meshes baked from it
// (CSCity::FFarBake, CSCityFarBake.h: one, or one a building tile of a page too dense), in its place, until it swaps in again. Behind
// CSCity.FarView, on by default: at 0 its network makes none and calls nothing here, and unloads and swaps in as it did before. Editor only;
// nothing of it is saved, copied or undone.
//
// A record a page, by its key (the network's: BuildingPageTilesInUse building tiles a side), all plain members of the far view:
//  - its parts (a far mesh each, where it goes: the page's origin, unturned; what it keeps in video memory) and the version they were baked
//    from. A version is what the page's building tiles came out as (each one's Hash, which the network's scans keep up while it is unloaded),
//    folded with the bake's settings (CSCity.FarViewFallbackTris, CSCity.FarViewTrim); 0 is none known (a tile whose scan could not be read):
//    never current, never waited for, never visited. A version baked with no part is a page that draws nothing;
//  - each part's component while the page is unloaded: a static mesh component of the network's content actor (RF_Transient,
//    RF_DuplicateTransient, RF_TextExportTransient), at the page's origin, no collision, no navigation;
//  - the bakes on their way (one, or a part's each) and the version they bake; the last version whose bake failed, not baked again;
//  - whether its page waits to unload (N3), or is being visited (N4).
// What a page's moves do:
//  - Unloading (its components and their rows still there): its version's far view drawn, and the page unloaded at once. Else (N3, design Q2)
//    its bake starts (the rows' copies queued on the render thread before anything else of the page) and the page waits, drawn as it is, until
//    the tick its far view is placed (Waiting: the network unloads it then); no older far view is drawn meanwhile. A page with writes of it on
//    their way waits for them before its bake starts (its copies could hold half of them). It does not wait, and unloads at once as in N2 (an
//    older far view drawn meanwhile, its bake started all the same if it can be), with CSCity.FarViewWaitPages waiting already, its network short
//    of video memory (VideoMemoryShort), a version not known or whose bake failed, or the budget full. While it waits: edited (another version),
//    its bake is made void and started again from its rows as they are then; short of video memory, or its bake failed, it unloads at once; a
//    view come within the residency's radius (or none left), it waits no more and stays. The pages waiting are not in the residency's plan.
//  - Swapping in: its far view stays drawn until the page has landed (every tile written); the tick it has, its components go and its meshes
//    stay (an unload of the same version draws them at once: design U2).
//  - Unloaded, its far view not of its version (none: never written since the level opened, as a page undecided past the radius starts; an
//    older one: edited while unloaded): it is visited (N4, design Q3, Q4), the nearest first, one at a time, with its network idle and nothing
//    waiting, copying or landed: the network writes it as a swap-in would, its components made hidden (CSCity::SetFacadePageHidden: never
//    drawn, not even the frame they are made), and the tick it has landed its bake starts and it is unloaded again. An older far view stays
//    drawn throughout and is replaced the tick the new one is built. A view come near turns the visit into a swap-in (its components shown).
//  - Neither unloaded, swapping in, visited nor drawn (its tiles went: the buildings cleared, the content gone, the page empty): its record
//    goes, meshes and all.
// Everything goes (components destroyed, meshes let go, bakes on their way made void) with CSCity.FarView 0 or CSCity.FacadeResidency 0 (the
// network then lets its far view go, and gives a visit up: its page unloaded again), with the pages' partition changed (their size, the
// network's placement) or the content's actor another, and with the network. A kit or a style changed is not in the partition: it is in every
// tile's fingerprint, so the far views are then of older versions, each visited and baked again. A bake made void is not destroyed then
// (FFarBake's destructor waits for its workers: seconds while it describes): it goes on to its end in a list of its own, its build left out if
// it has not begun, and its mesh is thrown away; a far view that goes hands its list over to a ticker of the module's.
// Pacing (design 4.2, U3): copies are never held back (an unload must queue them). From a description's start to its source freed, at most
// CSCity.FarViewBakes at once, over every network and every bake made void; none begins while its network updates or is short of video memory,
// nor with less free physical memory than CSCity.FarViewFreeMemory plus CSCity.FarViewMemoryPerMTris a million of its triangles. Of the landed
// bakes, those of pages unloaded with nothing drawn begin first, then those of pages waiting, then of pages unloaded with an older far view,
// then the rest (a page swapped in again goes on baking for its next unload), each lot the nearest the views first.
// Budget (N5, design Q5, U3): what the far meshes keep in video memory (FFarBakeStats::ResidentBytes), over every network, bakes on their way
// and visits counted at what they are expected to keep (their page's last far view's, else the average part held, else 0.5 MiB), stays
// within CSCity.FarViewBudgetMB: a bake or a visit that would not fit lets go the meshes kept for swapped-in pages, then the far views of
// pages farther than its own, the farthest first, and does not start if that is not enough (a page unloading then goes at once, with what it
// had drawn before if anything); built past it (an estimate short), the farthest go. A page let go wants a visit again, which starts only once
// it fits (the view moved). Their meshes leave video memory at the next garbage collection.
// Too dense (N5, design 4.3): a page whose landed copies hold more than CSCity.FarViewSplitTris triangles is baked in parts, one a building
// tile (a page of one tile: its quarters), by their instances' origins (FFarBake::Split).
// Each bake that ends logs a line ("CSCity.FarView block ..."); CSCity.FarViewStats logs each far view.
// Tests: City.FarViewUnload, City.FarViewSwapIn, City.FarViewOff, City.FarViewWait, City.FarViewStale, City.FarViewVisit, City.FarViewBudget,
// City.FarViewSplit.
#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR
#include "Templates/Function.h"
#include "UObject/WeakObjectPtr.h"

class AActor;
class UStaticMesh;
class UStaticMeshComponent;

namespace CSCity
{
class FFacadePage;
class FFarBake;

// How a page stands with its network now.
enum class EFarViewPage : uint8
{
	// No such page any more (none of its tiles has buildings).
	Gone,
	// Unloaded: its far view drawn.
	Unloaded,
	// Swapping in, not landed yet: its far view still drawn.
	SwappingIn,
	// Drawn, landed (or waiting to unload: N3).
	Resident,
	// Visited (N4): written hidden, to be baked and unloaded again; its far view still drawn.
	Visiting,
};

// What a page about to unload does (Unloading's answer).
enum class EFarViewUnload : uint8
{
	// Unloaded now.
	Now,
	// Kept as it is, drawn, until Waiting says it may go (N3).
	Wait,
};

// What a page waiting to unload does now (Waiting's answer, N3).
enum class EFarViewWait : uint8
{
	// Waits on, drawn.
	Wait,
	// Unloaded now, this tick: its far view placed already (or none coming).
	Unload,
	// Waits no more, and stays drawn: a view came near, it went, the far view was switched off.
	Stay,
};

// What a network tells its far view.
struct FFarViewContext
{
	// The actor its pages' components belong to: the far views' go there too. Null: no content.
	AActor* Content = nullptr;
	// The pages: squares of the world from its origin, PageCm a side (where a page lies from the views), PageTiles building tiles a side (a
	// page too dense is baked a tile a part: N5).
	double PageCm = 0.0;
	int32 PageTiles = 1;
	// The pages' partition (their size, the network's placement): changed, every far view goes.
	uint64 Partition = 0;
	// The network building, updating, or with tiles left to write: no bake begins its description, no visit starts.
	bool bUpdating = false;
	// The network short of video memory (VideoMemoryShort, its MinFreeVideoMemory): no page waits, no visit starts, no bake begins its
	// description (design 4.2).
	bool bVideoMemoryShort = false;
	// The network's name (the meshes', the log's).
	FString Name;
};

// The settings as the CVars have them now (game thread).
struct FFarViewSettings
{
	// CSCity.FarView, and the residency on.
	bool bOn = false;
	// CSCity.FarViewFallbackTris, CSCity.FarViewTrim (FFarBakeSettings').
	int32 FallbackTriangles = 4096;
	float Trim = 0.0f;
	// CSCity.FarViewBakes.
	int32 Bakes = 1;
	// CSCity.FarViewFreeMemory (bytes), CSCity.FarViewMemoryPerMTris (bytes a triangle).
	double FreeMemoryBytes = 0.0;
	double BytesPerTriangle = 0.0;
	// CSCity.FarViewWaitPages (N3): at most this many pages wait for their far view to unload (0: none waits).
	int32 WaitPages = 8;
	// CSCity.FarViewBudgetMB (N5, in bytes; 0: no budget), CSCity.FarViewSplitTris (N5; 0: never split).
	double BudgetBytes = 0.0;
	int64 SplitTriangles = 0;
	// CSCity.FarViewCull, CSCity.FarViewCullDirections, CSCity.FarViewCullResolution, CSCity.FarViewCullTrisPerTick (N7: FFarCullSettings').
	bool bCull = true;
	int32 CullDirections = 128;
	int32 CullResolution = 2048;
	int64 CullTrianglesPerTick = 4000000;

	static FFarViewSettings Now();
};

// What a far view holds and did (CSCity.FarViewStats, tests).
struct FFarViewCounts
{
	// Now: records, meshes held (a part each) and the video memory they keep (FFarBakeStats::ResidentBytes), components drawn, bakes on their way
	// (a part's each; those from a description's start to their source freed among them, the made-void ones' too), bakes made void still going,
	// pages waiting to unload (N3), pages being visited (N4); what the budget counts of this far view (N5: its meshes, its bakes on their way at
	// their estimate).
	int32 Records = 0;
	int32 Meshes = 0;
	int64 ResidentBytes = 0;
	int32 Drawn = 0;
	int32 Baking = 0;
	int32 Busy = 0;
	int32 Voided = 0;
	int32 Waiting = 0;
	int32 Visiting = 0;
	int64 CommittedBytes = 0;
	// Since it was made: pages unloaded; of them, drawn at once with a mesh of their version, with an older one, not baked for writes on their
	// way; bakes started, built, failed, skipped (too many triangles, or nothing drawn), made void; components taken away as their pages
	// landed; records gone with their pages; clears; ticks a landed bake waited for memory, for its network to settle, or for video memory.
	int32 Unloads = 0;
	int32 DrawnAtOnce = 0;
	int32 DrawnStale = 0;
	int32 Unsettled = 0;
	int32 Started = 0;
	int32 Built = 0;
	int32 Failed = 0;
	int32 Skipped = 0;
	int32 MadeVoid = 0;
	int32 Landings = 0;
	int32 Dropped = 0;
	int32 Clears = 0;
	int32 MemoryWaits = 0;
	int32 UpdateWaits = 0;
	int32 VideoMemoryWaits = 0;
	// N3: pages that waited; of them, unloaded with their far view placed, unloaded without it (short of video memory; its bake failed, or did
	// not fit the budget), that stayed (a view came near; the switch); pages unloaded at once that could have waited (CSCity.FarViewWaitPages
	// waiting already, or short of video memory); bakes started again for a page edited as it waited or before its visit's bake was built.
	int32 Waits = 0;
	int32 WaitsDone = 0;
	int32 WaitsCut = 0;
	int32 WaitsStopped = 0;
	int32 WaitsRefused = 0;
	int32 Rebakes = 0;
	// N4: visits started; of them, landed with their bake started, turned into swap-ins, given up (the page gone or nothing written, the switch).
	int32 Visits = 0;
	int32 VisitsBaked = 0;
	int32 VisitsTurned = 0;
	int32 VisitsDropped = 0;
	// N5: far views let go for the budget; bakes and visits not started for it; bakes split into parts.
	int32 Evicted = 0;
	int32 OverBudget = 0;
	int32 Splits = 0;
};

class FFarView
{
public:
	// InOwner: the network (CSCity.FarViewStats and tests find a far view by it).
	explicit FFarView(const UObject* InOwner);
	// Unlisted. Bakes on their way made void and handed over to the module's ticker (waiting for their workers here would hold the game
	// thread), the meshes let go. No component is touched (the owner may be going with the garbage): ClearAll first, with the world there.
	~FFarView();
	FFarView(const FFarView&) = delete;
	FFarView& operator=(const FFarView&) = delete;

	// Whether far views are made now (FFarViewSettings::bOn).
	static bool IsOn();

	// Game thread, a tick, before the residency's moves and after the swap-ins that landed: the bakes made void on; everything gone if the
	// partition or the content changed; each record as its page stands (PageState); bakes on, a landed one too dense split, the landed ones
	// beginning as the pacing lets them; the budget kept.
	void Tick(const FFarViewContext& Context, TFunctionRef<EFarViewPage(const FIntPoint&)> PageState);
	// Game thread: Key's page to be unloaded, its components and their rows still there. PageVersion: what its tiles came out as (0: not
	// known). bSettled: nothing of the page on its way. Wait (N3): the network keeps it as it is and asks Waiting each tick.
	EFarViewUnload Unloading(const FFarViewContext& Context, const FIntPoint& Key, const FFacadePage& Page, uint64 PageVersion, bool bSettled);
	// N3, game thread, each tick after Tick, for each page waiting (WaitingKeys): its page (null: gone), version and whether it is settled, and
	// whether a view is near it (within the residency's radius, or none at all). Unload: the network unloads it now, in this tick.
	EFarViewWait Waiting(const FFarViewContext& Context, const FIntPoint& Key, const FFacadePage* Page, uint64 PageVersion, bool bSettled, bool bNear);
	bool IsWaiting(const FIntPoint& Key) const;
	TArray<FIntPoint> WaitingKeys() const;
	// N4, game thread. Whether a visit may start now: nothing waiting or visited, no bake copying or landed (a visit's own would queue behind
	// them), video memory to spare, and not within half a second of a scan that found nothing to visit (NothingToVisit).
	bool MayVisit(const FFarViewContext& Context) const;
	// Whether an unloaded page wants a visit: a version known (with the settings of the last Tick), its far view not of it, no bake of it on its
	// way, its bake not failed.
	bool WantsVisit(const FIntPoint& Key, uint64 PageVersion) const;
	void NothingToVisit();
	// Key's visit starts (the network writes its page hidden): false, none starts, when its far view would not fit the budget (no farther one
	// to let go).
	bool Visiting(const FFarViewContext& Context, const FIntPoint& Key);
	// Key's visit landed (every tile of it written): its bake started, the rows' copies queued before the network releases the page, this tick.
	void Visited(const FFarViewContext& Context, const FIntPoint& Key, const FFacadePage& Page, uint64 PageVersion);
	// Key's visit ended otherwise: bTurned, turned into a swap-in (a view came near); else given up, and with NothingVersion (not 0: the page's
	// version) its page found to draw nothing at it (it went as its tiles were written): its far view then of nothing (an older one let go), and
	// it is not visited again until it changes.
	void VisitEnded(const FIntPoint& Key, bool bTurned, uint64 NothingVersion = 0);
	// Game thread: every component destroyed, every mesh let go, every bake on its way made void (it goes on in the list).
	void ClearAll(const TCHAR* Why);

	FFarViewCounts Counts() const;
	const FString& GetName() const { return Name; }
	// Its line for CSCity.FarViewStats, and with bPages one a record.
	void LogStats(bool bPages) const;
	// Tests: the pages it has a record of; a page's first part's mesh and component (null: none), the version its parts were baked from (0:
	// none), whether a bake of it is on its way, whether its far view is of a page version (the settings as they are now folded in); its parts.
	TArray<FIntPoint> Keys() const;
	UStaticMesh* MeshOf(const FIntPoint& Key) const;
	UStaticMeshComponent* ComponentOf(const FIntPoint& Key) const;
	uint64 VersionOf(const FIntPoint& Key) const;
	bool IsBaking(const FIntPoint& Key) const;
	bool IsCurrent(const FIntPoint& Key, uint64 PageVersion) const;
	struct FPartForTest
	{
		UStaticMesh* Mesh = nullptr;
		UStaticMeshComponent* Component = nullptr;
		// Its cell, (-1, -1) for a whole page's; the instances and triangles its description had; what it keeps in video memory.
		FIntPoint Cell = FIntPoint(-1, -1);
		int64 Instances = 0;
		int64 Triangles = 0;
		int64 ResidentBytes = 0;
	};
	TArray<FPartForTest> PartsOf(const FIntPoint& Key) const;

	// The far view of an owner (null: none), and each one there is.
	static const FFarView* Of(const UObject* Owner);
	static void ForEach(TFunctionRef<void(const FFarView&)> Visit);
	// Bakes from a description's start to their source freed, over every far view and the bakes handed over; the bakes handed over still going.
	static int32 BusyBakes();
	static int32 HandedOver();
	// N5: what the budget counts over every far view (their meshes, their bakes on their way at their estimate).
	static int64 BudgetedBytes();

private:
	struct FPart;
	struct FRecord;

	// The content and the partition taken; anything held of others first goes.
	void Adopt(const FFarViewContext& Context);
	FRecord& RecordOf(const FIntPoint& Key);
	// A bake of Key's page started, its rows' copies queued (its record's bakes none before). One that ends at once (nothing to bake) is taken in
	// then: the page draws nothing.
	void StartBake(const FIntPoint& Key, FRecord& Record, const FFacadePage& Page, uint64 Version, const FFarViewSettings& Settings);
	// The same if the budget has room for it (farther far views let go: FitBudget); whether a bake is on its way after.
	bool TryBake(const FFarViewContext& Context, const FIntPoint& Key, FRecord& Record, const FFacadePage& Page, uint64 Version, const FFarViewSettings& Settings);
	// Each bake on as far as it goes (a part's failure makes the others void; a landed page too dense split); a record whose bakes all ended
	// taken in; then the landed ones begin as the pacing lets them (by rank, then the nearest the views).
	void Advance(const FFarViewContext& Context, TFunctionRef<EFarViewPage(const FIntPoint&)> PageState, const FFarViewSettings& Settings);
	// A record whose bakes all ended: their meshes its parts (State Unloaded or Visiting, or an older far view drawn: drawn; a page waiting:
	// not yet), or its version marked failed (an older far view kept as it was); each logged.
	void Finish(const FIntPoint& Key, FRecord& Record, EFarViewPage State);
	void LogBake(const FIntPoint& Key, const FRecord& Record, const FFarBake& Bake) const;
	// The record's parts drawn on the content's actor (their components made, or given their meshes).
	void Place(const FIntPoint& Key, FRecord& Record);
	// The record's components destroyed; whether it had any. Whether any is drawn.
	static bool Unplace(FRecord& Record);
	static bool IsPlaced(const FRecord& Record);
	// The record's bakes made void (VoidBake).
	void VoidBakes(FRecord& Record);
	// A bake whose result is not wanted: made void, and kept in Voided until it ends.
	void VoidBake(TUniquePtr<FFarBake>&& Bake);
	// N5. What a part is estimated to keep before it is built (the average part held, else 0.5 MiB); what a record's next far view is expected
	// to keep (its last one's, else the estimate a bake); what a record counts against the budget (its parts; with bakes on their way or a visit
	// to come, at least what it is expected to keep); what this far view counts.
	int64 PartEstimate() const;
	static int64 Expected(const FRecord& Record, int64 Estimate);
	static int64 Budgeted(const FRecord& Record, int64 Estimate);
	int64 BudgetedOwn() const;
	// Room in the budget for a bake of Key's page (its record counted as it would be with one on its way): the far views of farther pages let
	// go, the farthest first, when that is enough; false (nothing let go) when not.
	bool FitBudget(const FFarViewContext& Context, const FIntPoint& Key, const FFarViewSettings& Settings);
	// Past the budget (built past an estimate, the budget lowered): the farthest far views let go until within it.
	void KeepBudget(const FFarViewContext& Context, const FFarViewSettings& Settings);
	// Over bytes let go of this far view's records: those kept for a swapped-in page's next unload first, then the farthest (with For: only
	// those farther than For's page, and none at all unless that is enough). Whether that was enough.
	bool LetGo(double Over, const FIntPoint* For, TConstArrayView<FVector2D> Views, int64 Estimate);
	// A record's far view let go for the budget: its components, meshes and bakes; its version none (a visit wants it again).
	void Evict(FRecord& Record);
	double DistanceOf(const FIntPoint& Key, TConstArrayView<FVector2D> Views) const;
	int32 NumBusy() const;
	int32 NumWaiting() const;
	FString MeshName(const FIntPoint& Key) const;

	TWeakObjectPtr<const UObject> Owner;
	FString Name;
	// The content and the partition as taken (bAdopted: once taken).
	TWeakObjectPtr<AActor> Content;
	uint64 Partition = 0;
	double PageCm = 0.0;
	bool bAdopted = false;
	TMap<FIntPoint, TUniquePtr<FRecord>> Records;
	TArray<TUniquePtr<FFarBake>> Voided;
	FFarViewCounts Totals;
	// The settings as the last Tick had them (WantsVisit's), and when a scan for a visit may come again (NothingToVisit).
	FFarViewSettings Ticked;
	double NextVisitScan = 0.0;
};
}
#endif
