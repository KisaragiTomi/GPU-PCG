#include "CSCityFarView.h"

#if WITH_EDITOR
#include "CSCityFacadeResidency.h"
#include "CSCityFarBake.h"
#include "CSMeshBake.h"
#include "CSRoadNet.h"
#include "Components/StaticMeshComponent.h"
#include "Containers/Ticker.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMemory.h"
#include "Hash/xxhash.h"
#include "Misc/CoreDelegates.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "UObject/StrongObjectPtr.h"

namespace
{
TAutoConsoleVariable<int32> CVarCSCityFarView(TEXT("CSCity.FarView"), 1,
	TEXT("1 (the default): a road network's building page the facade residency unloads is drawn as one transient Nanite mesh baked from it, until it swaps in again (CityEditGpu wave 12 N: CSCityFarView.h); 0: none, every far view let go."),
	ECVF_Default);

TAutoConsoleVariable<int32> CVarCSCityFarViewFallbackTris(TEXT("CSCity.FarViewFallbackTris"), 4096,
	TEXT("A far view's own Nanite fallback keeps at most this many triangles (the builder keeps at least 64; below 0: CSMesh.NaniteFallbackError's relative error). Bakes from now on; a mesh of other settings is baked again at its page's next unload."),
	ECVF_Default);

TAutoConsoleVariable<float> CVarCSCityFarViewTrim(TEXT("CSCity.FarViewTrim"), 0.0f,
	TEXT("A far view's Nanite TrimRelativeError (0: nothing trimmed; on Palmsland 0.25, 0.5 and 1 kept 91%, 51% and 25% of the triangles). Bakes from now on, as CSCity.FarViewFallbackTris."),
	ECVF_Default);

TAutoConsoleVariable<int32> CVarCSCityFarViewBakes(TEXT("CSCity.FarViewBakes"), 1,
	TEXT("At most this many far view bakes from their description's start to their source freed at once, over every road network (each takes about 1.3 GB a million triangles at its peak)."),
	ECVF_Default);

TAutoConsoleVariable<float> CVarCSCityFarViewFreeMemory(TEXT("CSCity.FarViewFreeMemory"), 6.0f,
	TEXT("A far view bake begins its description only with at least this much free physical memory over its own estimate (GB)."),
	ECVF_Default);

TAutoConsoleVariable<float> CVarCSCityFarViewMemoryPerMTris(TEXT("CSCity.FarViewMemoryPerMTris"), 1.3f,
	TEXT("A far view bake's memory at its peak, estimated a million of its triangles (GB; Palmsland measured about 1.25)."),
	ECVF_Default);

TAutoConsoleVariable<int32> CVarCSCityFarViewWaitPages(TEXT("CSCity.FarViewWaitPages"), 8,
	TEXT("At most this many building pages wait, drawn, for their far view to be placed before they unload (CityEditGpu wave 12 N3); past it a page unloads at once, its far view drawn once built. 0: none waits."),
	ECVF_Default);

TAutoConsoleVariable<float> CVarCSCityFarViewBudgetMB(TEXT("CSCity.FarViewBudgetMB"), 256.0f,
	TEXT("What the far views keep in video memory, over every road network, at most (MiB; N5): a bake that would not fit lets farther pages' far views go, the farthest first, or does not start. 0: no budget."),
	ECVF_Default);

TAutoConsoleVariable<int32> CVarCSCityFarViewSplitTris(TEXT("CSCity.FarViewSplitTris"), 3000000,
	TEXT("A building page whose far view would have more triangles than this is baked in parts, one a building tile (N5). 0: never split."),
	ECVF_Default);

TAutoConsoleVariable<int32> CVarCSCityFarViewCull(TEXT("CSCity.FarViewCull"), 1,
	TEXT("1: a far view describes and builds only the triangles some far view of its page sees (N7: the plugin's HLOD cull done on the GPU a step a tick, CSCityFarCull.h); 0: all of them. Bakes from now on, as CSCity.FarViewFallbackTris."),
	ECVF_Default);

TAutoConsoleVariable<int32> CVarCSCityFarViewCullDirections(TEXT("CSCity.FarViewCullDirections"), 128,
	TEXT("Directions the cull looks at a page from (orthographic, -15 to 90 degrees of elevation). Bakes from now on, as CSCity.FarViewFallbackTris."),
	ECVF_Default);

TAutoConsoleVariable<int32> CVarCSCityFarViewCullResolution(TEXT("CSCity.FarViewCullResolution"), 2048,
	TEXT("Pixels a side of each of the cull's views of a page (2048: about 0.36 m a pixel on a 512 m page). Bakes from now on, as CSCity.FarViewFallbackTris."),
	ECVF_Default);

TAutoConsoleVariable<int32> CVarCSCityFarViewCullTrisPerTick(TEXT("CSCity.FarViewCullTrisPerTick"), 4000000,
	TEXT("What the cull draws on the GPU a tick at most: rows' triangles in a view's pass (two passes a view)."),
	ECVF_Default);

constexpr double CSCityFarView_GB = 1024.0 * 1024.0 * 1024.0;
constexpr double CSCityFarView_MiB = 1024.0 * 1024.0;
// What a part is estimated to keep with none held to go by (design 2: about 0.5 MB a page of fallback, root pages and hierarchy).
constexpr int64 CSCityFarView_PartEstimate = 512 * 1024;
// How long a scan for a page to visit that found none holds the next one back (s).
constexpr double CSCityFarView_VisitScanPause = 0.5;

double CSCityFarView_MB(int64 Bytes)
{
	return double(Bytes) / (1024.0 * 1024.0);
}

// Every far view there is (game thread).
TArray<CSCity::FFarView*>& CSCityFarView_All()
{
	static TArray<CSCity::FFarView*> All;
	return All;
}

// The bakes far views handed over as they went, ticked to their end here (game thread). Never destroyed with the statics: by then the object
// system their meshes belong to is gone (the engine's exit lets them go before: CSCityFarView_HookExit).
TArray<TUniquePtr<CSCity::FFarBake>>& CSCityFarView_Orphans()
{
	static TArray<TUniquePtr<CSCity::FFarBake>>* Orphans = new TArray<TUniquePtr<CSCity::FFarBake>>();
	return *Orphans;
}

void CSCityFarView_HookExit()
{
	static bool bHooked = false;
	if (bHooked) return;
	bHooked = true;
	// Their workers waited for while the object system is still there.
	FCoreDelegates::OnEnginePreExit.AddLambda([]() { CSCityFarView_Orphans().Reset(); });
}

// A bake handed over: ticked to its end. One that has ended, or with the engine exiting, is destroyed now (its workers, if any, waited for).
void CSCityFarView_Adopt(TUniquePtr<CSCity::FFarBake> Bake)
{
	if (!Bake || Bake->IsFinished() || IsEngineExitRequested()) return;
	CSCityFarView_HookExit();
	CSCityFarView_Orphans().Add(MoveTemp(Bake));
	static bool bTicking = false;
	if (bTicking) return;
	bTicking = true;
	FTSTicker::GetCoreTicker().AddTicker(TEXT("CSCityFarViewHandedOver"), 0.0f, [](float)
	{
		TArray<TUniquePtr<CSCity::FFarBake>>& Left = CSCityFarView_Orphans();
		for (int32 Index = Left.Num() - 1; Index >= 0; Index--)
		{
			Left[Index]->Tick(false);
			if (Left[Index]->IsFinished()) Left.RemoveAt(Index);
		}
		bTicking = Left.Num() > 0;
		return bTicking;
	});
}

// The page's version folded with what its bake is made with: a far mesh of other settings is not current. 0 stays 0 (none known).
uint64 CSCityFarView_Version(uint64 PageVersion, const CSCity::FFarViewSettings& Settings)
{
	if (PageVersion == 0) return 0;
	uint32 TrimBits = 0;
	FMemory::Memcpy(&TrimBits, &Settings.Trim, sizeof(TrimBits));
	// N7: culled or not, and how (what the cull keeps changes with its views).
	const uint64 Cull = Settings.bCull ? (uint64(uint32(Settings.CullDirections)) << 32) | uint64(uint32(Settings.CullResolution)) : 0;
	const uint64 Words[4] = { PageVersion, uint64(uint32(Settings.FallbackTriangles)), uint64(TrimBits), Cull };
	const uint64 Version = FXxHash64::HashBuffer(Words, sizeof(Words)).Hash;
	return Version != 0 ? Version : 1;
}

double CSCityFarView_Since(double From, double To)
{
	return From > 0.0 && To >= From ? To - From : -1.0;
}
}

namespace CSCity
{
FFarViewSettings FFarViewSettings::Now()
{
	FFarViewSettings Out;
	Out.bOn = CVarCSCityFarView.GetValueOnGameThread() != 0 && FFacadeResidency::Now().bOn;
	Out.FallbackTriangles = FMath::Max(CVarCSCityFarViewFallbackTris.GetValueOnGameThread(), -1);
	Out.Trim = FMath::Max(CVarCSCityFarViewTrim.GetValueOnGameThread(), 0.0f);
	Out.Bakes = FMath::Max(CVarCSCityFarViewBakes.GetValueOnGameThread(), 1);
	Out.FreeMemoryBytes = FMath::Max(double(CVarCSCityFarViewFreeMemory.GetValueOnGameThread()), 0.0) * CSCityFarView_GB;
	Out.BytesPerTriangle = FMath::Max(double(CVarCSCityFarViewMemoryPerMTris.GetValueOnGameThread()), 0.0) * CSCityFarView_GB / 1.0e6;
	Out.WaitPages = FMath::Max(CVarCSCityFarViewWaitPages.GetValueOnGameThread(), 0);
	Out.BudgetBytes = FMath::Max(double(CVarCSCityFarViewBudgetMB.GetValueOnGameThread()), 0.0) * CSCityFarView_MiB;
	Out.SplitTriangles = FMath::Max(int64(CVarCSCityFarViewSplitTris.GetValueOnGameThread()), int64(0));
	Out.bCull = CVarCSCityFarViewCull.GetValueOnGameThread() != 0;
	Out.CullDirections = FMath::Clamp(CVarCSCityFarViewCullDirections.GetValueOnGameThread(), 1, 4096);
	Out.CullResolution = FMath::Clamp(CVarCSCityFarViewCullResolution.GetValueOnGameThread(), 64, 8192);
	Out.CullTrianglesPerTick = FMath::Max(int64(CVarCSCityFarViewCullTrisPerTick.GetValueOnGameThread()), int64(1));
	return Out;
}

struct FFarView::FPart
{
	// A far mesh, where it goes, what it keeps in video memory; its cell ((-1, -1): the whole page), the instances and triangles it was
	// described with.
	TStrongObjectPtr<UStaticMesh> Mesh;
	FTransform Space = FTransform::Identity;
	int64 ResidentBytes = 0;
	FIntPoint Cell = FIntPoint(-1, -1);
	int64 Instances = 0;
	int64 Triangles = 0;
	// Drawn while the page is unloaded.
	TWeakObjectPtr<UStaticMeshComponent> Component;
};

struct FFarView::FRecord
{
	// The far view (a part, or a part a cell of a page too dense) and the version it was baked from (0: none; with no part: nothing to draw).
	TArray<FPart> Parts;
	uint64 Version = 0;
	// The bakes on their way (one; a part's each, once split) and the version they bake; the last version whose bake failed, not baked again.
	TArray<TUniquePtr<FFarBake>> Bakes;
	uint64 BakeVersion = 0;
	uint64 FailedVersion = 0;
	// N3: its page waits to unload until its far view is placed; the bakes started since it began to wait. N4: its page is being visited.
	bool bWaiting = false;
	int32 WaitBakes = 0;
	bool bVisiting = false;
	// N5: what its last far view built kept in video memory (kept as it is let go: what it is expected to take again; 0: none built yet).
	int64 LastBytes = 0;
};

FFarView::FFarView(const UObject* InOwner)
	: Owner(InOwner)
	, Name(GetNameSafe(InOwner))
{
	check(IsInGameThread());
	CSCityFarView_All().Add(this);
}

FFarView::~FFarView()
{
	CSCityFarView_All().Remove(this);
	for (TPair<FIntPoint, TUniquePtr<FRecord>>& Pair : Records)
	{
		for (TUniquePtr<FFarBake>& Bake : Pair.Value->Bakes)
		{
			Bake->Void();
			CSCityFarView_Adopt(MoveTemp(Bake));
		}
	}
	for (TUniquePtr<FFarBake>& Bake : Voided) CSCityFarView_Adopt(MoveTemp(Bake));
}

bool FFarView::IsOn()
{
	// Each network's every tick: the switch first, the residency's settings only with it on.
	return CVarCSCityFarView.GetValueOnGameThread() != 0 && FFacadeResidency::Now().bOn;
}

void FFarView::Adopt(const FFarViewContext& Context)
{
	if (!Context.Name.IsEmpty()) Name = Context.Name;
	PageCm = Context.PageCm;
	const TWeakObjectPtr<AActor> Now(Context.Content);
	if (bAdopted && Partition == Context.Partition && Content == Now) return;
	// The far views of pages laid out otherwise, or drawn on another actor: none is right any more (design U4).
	if (bAdopted && Records.Num() > 0) ClearAll(Content == Now ? TEXT("the pages laid out anew") : TEXT("the content's actor is another"));
	bAdopted = true;
	Partition = Context.Partition;
	Content = Now;
}

void FFarView::Tick(const FFarViewContext& Context, TFunctionRef<EFarViewPage(const FIntPoint&)> PageState)
{
	check(IsInGameThread());
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarView_Tick);
	const FFarViewSettings Settings = FFarViewSettings::Now();
	Ticked = Settings;
	for (int32 Index = Voided.Num() - 1; Index >= 0; Index--)
	{
		Voided[Index]->Tick(false);
		if (Voided[Index]->IsFinished()) Voided.RemoveAt(Index);
	}
	Adopt(Context);
	for (auto It = Records.CreateIterator(); It; ++It)
	{
		FRecord& Record = *It.Value();
		const EFarViewPage State = PageState(It.Key());
		if (State == EFarViewPage::Gone)
		{
			Unplace(Record);
			VoidBakes(Record);
			Totals.Dropped++;
			It.RemoveCurrent();
			continue;
		}
		// A page visited is its network's to say (Visiting, Visited, VisitEnded): one it no longer visits is not.
		if (State != EFarViewPage::Visiting) Record.bVisiting = false;
		// Landed: its own components draw it from now on; its meshes stay for its next unload (design U2).
		if (State == EFarViewPage::Resident && Unplace(Record)) Totals.Landings++;
	}
	Advance(Context, PageState, Settings);
	KeepBudget(Context, Settings);
}

FFarView::FRecord& FFarView::RecordOf(const FIntPoint& Key)
{
	TUniquePtr<FRecord>& Slot = Records.FindOrAdd(Key);
	if (!Slot) Slot = MakeUnique<FRecord>();
	return *Slot;
}

EFarViewUnload FFarView::Unloading(const FFarViewContext& Context, const FIntPoint& Key, const FFacadePage& Page, uint64 PageVersion, bool bSettled)
{
	check(IsInGameThread());
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarView_Unloading);
	const FFarViewSettings Settings = FFarViewSettings::Now();
	if (!Settings.bOn) return EFarViewUnload::Now;
	Adopt(Context);
	Totals.Unloads++;
	FRecord& Record = RecordOf(Key);
	Record.bWaiting = false;
	Record.WaitBakes = 0;
	const uint64 Version = CSCityFarView_Version(PageVersion, Settings);
	// Its version's far view drawn now, and nothing else to do (a version with no part: nothing to draw).
	if (Version != 0 && Record.Version == Version)
	{
		if (Record.Parts.Num() == 0) return EFarViewUnload::Now;
		Place(Key, Record);
		Totals.DrawnAtOnce++;
		return EFarViewUnload::Now;
	}
	// One of its version on its way already (unloaded before, swapped in and unloaded again before it was built).
	const bool bOnItsWay = Version != 0 && Record.Bakes.Num() > 0 && Record.BakeVersion == Version;
	const bool bFailed = Version != 0 && Record.FailedVersion == Version;
	// N3: it waits, drawn, until its far view is placed (design Q2): a version that can be baked, room among the pages waiting, video memory to
	// spare. Its bake starts now, or (writes of it on their way: what its rows hold now may be half of them) once they have landed (Waiting).
	const bool bMayWait = Version != 0 && !bFailed && NumWaiting() < Settings.WaitPages && !Context.bVideoMemoryShort;
	bool bTried = false;
	bool bStarted = false;
	if (bMayWait && !bOnItsWay && bSettled)
	{
		bTried = true;
		bStarted = TryBake(Context, Key, Record, Page, Version, Settings);
	}
	if (bMayWait && (bOnItsWay || !bSettled || bStarted))
	{
		Record.bWaiting = true;
		Record.WaitBakes = bStarted ? 1 : 0;
		Totals.Waits++;
		if (!bSettled && !bOnItsWay) Totals.Unsettled++;
		return EFarViewUnload::Wait;
	}
	// Unloaded now, as in N2. Baked as it was tried (nothing to draw: it ended at once) or nothing more to do.
	if (Version != 0 && Record.Version == Version) return EFarViewUnload::Now;
	if (!bMayWait && Version != 0 && !bFailed) Totals.WaitsRefused++;
	// An older far view drawn until the new one is built (design Q4).
	if (Record.Parts.Num() > 0)
	{
		Place(Key, Record);
		Totals.DrawnStale++;
	}
	if (bTried || bOnItsWay || bFailed) return EFarViewUnload::Now;
	if (!bSettled)
	{
		Totals.Unsettled++;
		return EFarViewUnload::Now;
	}
	TryBake(Context, Key, Record, Page, Version, Settings);
	return EFarViewUnload::Now;
}

EFarViewWait FFarView::Waiting(const FFarViewContext& Context, const FIntPoint& Key, const FFacadePage* Page, uint64 PageVersion, bool bSettled, bool bNear)
{
	check(IsInGameThread());
	const FFarViewSettings Settings = FFarViewSettings::Now();
	if (Settings.bOn) Adopt(Context);
	TUniquePtr<FRecord>* Found = Records.Find(Key);
	if (!Found || !(*Found)->bWaiting) return EFarViewWait::Stay;
	FRecord& Record = **Found;
	// Its page went, a view came near (or none is left), the far view switched off: it waits no more, and stays as it is.
	if (!Page || bNear || !Settings.bOn)
	{
		Record.bWaiting = false;
		Totals.WaitsStopped++;
		return EFarViewWait::Stay;
	}
	const uint64 Version = CSCityFarView_Version(PageVersion, Settings);
	// Its far view built: placed, and the page unloaded, in the same tick.
	if (Version != 0 && Record.Version == Version)
	{
		Record.bWaiting = false;
		Place(Key, Record);
		Totals.WaitsDone++;
		return EFarViewWait::Unload;
	}
	// Unloaded now as a page that may not wait is (an older far view drawn meanwhile, a bake on its way left to go on).
	auto Cut = [this, &Key, &Record]()
	{
		Record.bWaiting = false;
		if (Record.Parts.Num() > 0)
		{
			Place(Key, Record);
			Totals.DrawnStale++;
		}
		Totals.WaitsCut++;
		return EFarViewWait::Unload;
	};
	if (Context.bVideoMemoryShort || Version == 0 || Record.FailedVersion == Version) return Cut();
	if (Record.Bakes.Num() > 0 && Record.BakeVersion == Version) return EFarViewWait::Wait;
	// Its writes still on their way: its bake starts once they have landed.
	if (!bSettled) return EFarViewWait::Wait;
	// Edited as it waited (a bake of another version on its way, or built), or its bake not started yet: from its rows as they are now.
	const bool bAgain = Record.Bakes.Num() > 0 || Record.WaitBakes > 0;
	if (!TryBake(Context, Key, Record, *Page, Version, Settings))
	{
		// Baked at once (nothing to draw): unloaded with nothing drawn. Else the budget had no room.
		if (Record.Version == Version)
		{
			Record.bWaiting = false;
			Totals.WaitsDone++;
			return EFarViewWait::Unload;
		}
		return Cut();
	}
	Record.WaitBakes++;
	if (bAgain) Totals.Rebakes++;
	return EFarViewWait::Wait;
}

bool FFarView::IsWaiting(const FIntPoint& Key) const
{
	const TUniquePtr<FRecord>* Found = Records.Find(Key);
	return Found && (*Found)->bWaiting;
}

TArray<FIntPoint> FFarView::WaitingKeys() const
{
	TArray<FIntPoint> Out;
	for (const TPair<FIntPoint, TUniquePtr<FRecord>>& Pair : Records) if (Pair.Value->bWaiting) Out.Add(Pair.Key);
	Out.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	return Out;
}

bool FFarView::MayVisit(const FFarViewContext& Context) const
{
	if (Context.bVideoMemoryShort || FPlatformTime::Seconds() < NextVisitScan) return false;
	for (const TPair<FIntPoint, TUniquePtr<FRecord>>& Pair : Records)
	{
		const FRecord& Record = *Pair.Value;
		if (Record.bWaiting || Record.bVisiting) return false;
		for (const TUniquePtr<FFarBake>& Bake : Record.Bakes) if (Bake->IsLanding()) return false;
	}
	return true;
}

bool FFarView::WantsVisit(const FIntPoint& Key, uint64 PageVersion) const
{
	const uint64 Version = CSCityFarView_Version(PageVersion, Ticked);
	if (Version == 0) return false;
	const TUniquePtr<FRecord>* Found = Records.Find(Key);
	if (!Found) return true;
	const FRecord& Record = **Found;
	if (Record.Version == Version || Record.FailedVersion == Version) return false;
	return !(Record.Bakes.Num() > 0 && Record.BakeVersion == Version);
}

void FFarView::NothingToVisit()
{
	NextVisitScan = FPlatformTime::Seconds() + CSCityFarView_VisitScanPause;
}

bool FFarView::Visiting(const FFarViewContext& Context, const FIntPoint& Key)
{
	check(IsInGameThread());
	const FFarViewSettings Settings = FFarViewSettings::Now();
	if (!Settings.bOn) return false;
	Adopt(Context);
	// Its far view must fit (the farther ones let go for it), or the visit would be for nothing.
	if (!FitBudget(Context, Key, Settings))
	{
		Totals.OverBudget++;
		return false;
	}
	RecordOf(Key).bVisiting = true;
	Totals.Visits++;
	return true;
}

void FFarView::Visited(const FFarViewContext& Context, const FIntPoint& Key, const FFacadePage& Page, uint64 PageVersion)
{
	check(IsInGameThread());
	const FFarViewSettings Settings = FFarViewSettings::Now();
	if (!Settings.bOn) return;
	Adopt(Context);
	FRecord& Record = RecordOf(Key);
	Record.bVisiting = false;
	const uint64 Version = CSCityFarView_Version(PageVersion, Settings);
	// Nothing to bake: a version not known, its far view of it already (edited back meanwhile), one of it on its way, or failed.
	if (Version == 0 || Record.Version == Version || Record.FailedVersion == Version || (Record.Bakes.Num() > 0 && Record.BakeVersion == Version))
	{
		Totals.VisitsDropped++;
		return;
	}
	// A bake of an older version on its way (the page edited after its last visit landed): made void, this one in its place.
	if (Record.Bakes.Num() > 0) Totals.Rebakes++;
	VoidBakes(Record);
	StartBake(Key, Record, Page, Version, Settings);
	Totals.VisitsBaked++;
}

void FFarView::VisitEnded(const FIntPoint& Key, bool bTurned, uint64 NothingVersion)
{
	TUniquePtr<FRecord>* Found = Records.Find(Key);
	if (Found) (*Found)->bVisiting = false;
	if (bTurned) Totals.VisitsTurned++;
	else Totals.VisitsDropped++;
	const uint64 Version = CSCityFarView_Version(NothingVersion, FFarViewSettings::Now());
	if (bTurned || !Found || Version == 0) return;
	// Its page draws nothing at this version (a visit would find it so again): no far view, none on its way.
	FRecord& Record = **Found;
	Unplace(Record);
	Record.Parts.Reset();
	VoidBakes(Record);
	Record.Version = Version;
	Record.FailedVersion = 0;
	Record.LastBytes = 0;
}

void FFarView::StartBake(const FIntPoint& Key, FRecord& Record, const FFacadePage& Page, uint64 Version, const FFarViewSettings& Settings)
{
	FFarBakeSettings BakeSettings;
	BakeSettings.FallbackTriangles = Settings.FallbackTriangles;
	BakeSettings.Trim = Settings.Trim;
	// Families and rows in a fixed order, the description's hash its id: the same page baked again comes from the DDC.
	BakeSettings.bStableId = true;
	BakeSettings.bCull = Settings.bCull;
	BakeSettings.Cull.Directions = Settings.CullDirections;
	BakeSettings.Cull.Resolution = Settings.CullResolution;
	BakeSettings.Cull.TrianglesPerTick = Settings.CullTrianglesPerTick;
	Record.BakeVersion = Version;
	Totals.Started++;
	TUniquePtr<FFarBake>& Bake = Record.Bakes.Add_GetRef(MakeUnique<FFarBake>());
	if (!Bake->Start(Page, BakeSettings, MeshName(Key))) Finish(Key, Record, EFarViewPage::Unloaded);
}

bool FFarView::TryBake(const FFarViewContext& Context, const FIntPoint& Key, FRecord& Record, const FFacadePage& Page, uint64 Version, const FFarViewSettings& Settings)
{
	if (!FitBudget(Context, Key, Settings))
	{
		Totals.OverBudget++;
		return false;
	}
	VoidBakes(Record);
	StartBake(Key, Record, Page, Version, Settings);
	return Record.Bakes.Num() > 0;
}

FString FFarView::MeshName(const FIntPoint& Key) const
{
	// Named for the log's "Built static mesh" lines (a build the DDC did not have).
	return FString::Printf(TEXT("CSCityFarView_%s_P%d_%d"), *Name, Key.X, Key.Y);
}

void FFarView::Advance(const FFarViewContext& Context, TFunctionRef<EFarViewPage(const FIntPoint&)> PageState, const FFarViewSettings& Settings)
{
	TArray<FIntPoint, TInlineAllocator<16>> Ended;
	TArray<TPair<FIntPoint, int32>, TInlineAllocator<16>> Landed;
	// A page's rank for its bakes: pages unloaded (or visited) with nothing drawn first, then pages waiting to unload, then pages unloaded with
	// an older far view drawn, then the rest (one swapped in again has its own components; its bake goes on for its next unload).
	auto RankOf = [&PageState](const FIntPoint& Key, const FRecord& Record)
	{
		const EFarViewPage State = PageState(Key);
		if (State == EFarViewPage::Unloaded || State == EFarViewPage::Visiting) return IsPlaced(Record) ? 2 : 0;
		return Record.bWaiting ? 1 : 3;
	};
	TArray<FVector2D, TInlineAllocator<4>> Views;
	bool bViews = false;
	auto ViewsNow = [&Views, &bViews, &Context]() -> const TArray<FVector2D, TInlineAllocator<4>>&
	{
		if (!bViews && (!Context.Content || !FacadeViews(Context.Content->GetWorld(), Views))) Views.Reset();
		bViews = true;
		return Views;
	};
	// N7: the cull's steps, one bake a tick (a step draws up to CSCity.FarViewCullTrisPerTick on the GPU): the one with views left that the
	// descriptions would take first (by rank, then the nearest the views, as below); the others wait, but for those whose bits are on their way
	// back (polled all the same). Pages landing together (the views moved on, pages unloaded at once) would else each draw a step in one frame.
	const FFarBake* CullNext = nullptr;
	int32 CullRank = MAX_int32;
	double CullDistance = 0.0;
	for (const TPair<FIntPoint, TUniquePtr<FRecord>>& Pair : Records)
	{
		for (const TUniquePtr<FFarBake>& Bake : Pair.Value->Bakes)
		{
			if (!Bake->WantsCullStep()) continue;
			const int32 Rank = RankOf(Pair.Key, *Pair.Value);
			const double Distance = DistanceOf(Pair.Key, ViewsNow());
			if (CullNext && (Rank > CullRank || (Rank == CullRank && Distance >= CullDistance))) continue;
			CullNext = Bake.Get();
			CullRank = Rank;
			CullDistance = Distance;
		}
	}
	for (TPair<FIntPoint, TUniquePtr<FRecord>>& Pair : Records)
	{
		FRecord& Record = *Pair.Value;
		if (Record.Bakes.Num() == 0) continue;
		bool bFailed = false;
		for (const TUniquePtr<FFarBake>& Bake : Record.Bakes)
		{
			Bake->Tick(false, Bake.Get() == CullNext);
			bFailed |= Bake->IsFinished() && Bake->Stage() != FFarBake::EStage::Done && !Bake->IsEmpty();
		}
		// A part failed: its version is not baked, whatever the others make (made void).
		if (bFailed)
		{
			for (int32 Index = Record.Bakes.Num() - 1; Index >= 0; Index--)
			{
				if (Record.Bakes[Index]->IsFinished()) continue;
				VoidBake(MoveTemp(Record.Bakes[Index]));
				Record.Bakes.RemoveAt(Index);
			}
		}
		// N5: a whole page's bake landed with more triangles than CSCity.FarViewSplitTris: baked in parts, one a building tile (a page of one
		// tile: its quarters), from the copies it landed. The whole ends (nothing of it on a worker) and goes.
		const FFarBake* Whole = Record.Bakes.Num() == 1 ? Record.Bakes[0].Get() : nullptr;
		if (Whole && Settings.SplitTriangles > 0 && Whole->Stage() == FFarBake::EStage::Landed && !Whole->IsPart() && Whole->GetStats().LandedTriangles > Settings.SplitTriangles)
		{
			const int32 Cells = Context.PageTiles > 1 ? Context.PageTiles : 2;
			TArray<TUniquePtr<FFarBake>> Parts = Record.Bakes[0]->Split(Cells, PageCm / Cells, MeshName(Pair.Key));
			if (Parts.Num() > 1)
			{
				Record.Bakes = MoveTemp(Parts);
				Totals.Splits++;
			}
		}
		bool bAll = true;
		for (const TUniquePtr<FFarBake>& Bake : Record.Bakes) bAll &= Bake->IsFinished();
		if (bAll)
		{
			Ended.Add(Pair.Key);
			continue;
		}
		for (int32 Index = 0; Index < Record.Bakes.Num(); Index++) if (Record.Bakes[Index]->Stage() == FFarBake::EStage::Landed) Landed.Emplace(Pair.Key, Index);
	}
	for (const FIntPoint& Key : Ended) Finish(Key, *Records.FindChecked(Key), PageState(Key));
	if (Landed.Num() == 0) return;
	if (Context.bUpdating)
	{
		Totals.UpdateWaits++;
		return;
	}
	if (Context.bVideoMemoryShort)
	{
		Totals.VideoMemoryWaits++;
		return;
	}
	// By rank (RankOf), each rank the nearest the views first (by key with none).
	struct FLandedBake
	{
		int32 Rank = 0;
		double Distance = 0.0;
		FIntPoint Key = FIntPoint::ZeroValue;
		int32 Bake = 0;
	};
	TArray<FLandedBake, TInlineAllocator<16>> Order;
	for (const TPair<FIntPoint, int32>& One : Landed) Order.Add({ RankOf(One.Key, *Records.FindChecked(One.Key)), DistanceOf(One.Key, ViewsNow()), One.Key, One.Value });
	Order.Sort([](const FLandedBake& A, const FLandedBake& B)
	{
		if (A.Rank != B.Rank) return A.Rank < B.Rank;
		if (A.Distance != B.Distance) return A.Distance < B.Distance;
		if (A.Key != B.Key) return A.Key.Y != B.Key.Y ? A.Key.Y < B.Key.Y : A.Key.X < B.Key.X;
		return A.Bake < B.Bake;
	});
	for (const FLandedBake& One : Order)
	{
		if (BusyBakes() >= Settings.Bakes) return;
		FFarBake& Bake = *Records.FindChecked(One.Key)->Bakes[One.Bake];
		// Its description's memory and its build's, estimated from what its copies hold, over what is to stay free.
		const double Need = Settings.FreeMemoryBytes + double(Bake.GetStats().LandedTriangles) * Settings.BytesPerTriangle;
		if (double(FPlatformMemory::GetStats().AvailablePhysical) < Need)
		{
			Totals.MemoryWaits++;
			return;
		}
		Bake.Tick(true);
	}
}

void FFarView::Finish(const FIntPoint& Key, FRecord& Record, EFarViewPage State)
{
	// Each part built, or with nothing to draw (its cell, or the whole page, empty); any other end fails the version.
	bool bFailed = false;
	TArray<FPart> Made;
	for (const TUniquePtr<FFarBake>& Bake : Record.Bakes)
	{
		if (Bake->Stage() == FFarBake::EStage::Done && Bake->GetMesh())
		{
			const FFarBakeStats& Stats = Bake->GetStats();
			FPart& Part = Made.AddDefaulted_GetRef();
			Part.Mesh.Reset(Bake->GetMesh());
			Part.Space = Bake->GetSpace();
			Part.ResidentBytes = Stats.ResidentBytes();
			Part.Cell = Bake->GetCell();
			Part.Instances = Stats.Counts.Instances;
			Part.Triangles = Stats.Counts.Triangles;
			Totals.Built++;
		}
		else if (Bake->IsEmpty()) Totals.Skipped++;
		else
		{
			bFailed = true;
			if (Bake->Stage() == FFarBake::EStage::Skipped) Totals.Skipped++;
			else Totals.Failed++;
		}
	}
	// Failed: not baked again; an older far view kept as it was, drawn if it was.
	if (bFailed) Record.FailedVersion = Record.BakeVersion;
	else
	{
		// Drawn if its page is unloaded or visited, or in the place of an older far view still drawn (a page swapping in is not drawn over: it is
		// back in a few frames); a page waiting has it placed as it unloads (Waiting). An older part's component serves the new part of its cell;
		// the others go, the new ones made in the same tick.
		const bool bDrawn = IsPlaced(Record);
		for (FPart& Old : Record.Parts)
		{
			FPart* New = Made.FindByPredicate([&Old](const FPart& Part) { return Part.Cell == Old.Cell && !Part.Component.IsValid(); });
			if (New) New->Component = Old.Component;
			else if (UStaticMeshComponent* Component = Old.Component.Get()) Component->DestroyComponent();
		}
		Record.Parts = MoveTemp(Made);
		Record.Version = Record.BakeVersion;
		Record.FailedVersion = 0;
		Record.LastBytes = 0;
		for (const FPart& Part : Record.Parts) Record.LastBytes += Part.ResidentBytes;
		if (!Record.bWaiting && (bDrawn || State == EFarViewPage::Unloaded || State == EFarViewPage::Visiting)) Place(Key, Record);
		else Unplace(Record);
	}
	for (const TUniquePtr<FFarBake>& Bake : Record.Bakes) LogBake(Key, Record, *Bake);
	Record.Bakes.Reset();
	Record.BakeVersion = 0;
}

void FFarView::LogBake(const FIntPoint& Key, const FRecord& Record, const FFarBake& Bake) const
{
	// A line a bake (a part's each; the keys as the trial's: CSCityFarBakeTrial.cpp), the times from its unload: total_s to its end; whether its
	// page's far view is drawn as it ended, waiting, visited.
	const FFarBakeStats& Stats = Bake.GetStats();
	const FIntPoint Cell = Bake.GetCell();
	FString Line = FString::Printf(TEXT("CSCity.FarView block network=%s page=%d,%d part=%d,%d state=%s why=\"%s\" drawn=%d waiting=%d visiting=%d version=%016llx families=%d instances=%lld hidden=%lld tris=%lld landed_tris=%lld kept_tris=%u"),
		*Name, Key.X, Key.Y, Cell.X, Cell.Y, FFarBake::StageName(Bake.Stage()), *Bake.GetWhy(), IsPlaced(Record) ? 1 : 0, Record.bWaiting ? 1 : 0, Record.bVisiting ? 1 : 0, Record.BakeVersion,
		Stats.Families, Stats.Counts.Instances, Stats.Counts.Hidden, Stats.Counts.Triangles, Stats.LandedTriangles, Stats.KeptTriangles);
	Line += FString::Printf(TEXT(" gather_ms=%.2f readback_s=%.3f wait_s=%.3f describe_wall_s=%.3f describe_ms=%.1f commit_ms=%.1f bulk_mb=%.1f build_call_ms=%.2f worker_build_s=%.3f"),
		Stats.GatherMs, CSCityFarView_Since(Stats.StartSec, Stats.LandedSec), CSCityFarView_Since(Stats.LandedSec, Stats.DescribeSec), CSCityFarView_Since(Stats.DescribeSec, Stats.DescribedSec),
		Stats.ExpandMs, Stats.CommitMs, CSCityFarView_MB(Stats.BulkBytes), Stats.BuildCallMs, CSCityFarView_Since(Stats.BuildSec, Stats.WorkerDoneSec));
	Line += FString::Printf(TEXT(" finish_ms=%.2f finish_by=%s release_ms=%.2f release_worker_ms=%.1f released_s=%.3f total_s=%.3f fallback_tris=%d resident_mb=%.2f mesh=%s"),
		Stats.FinishMs, Stats.FinishMs >= 0.0 ? TEXT("bake") : TEXT("editor"), Stats.ReleaseCallMs, Stats.ReleaseMs, CSCityFarView_Since(Stats.BuiltSec, Stats.ReleasedSec),
		CSCityFarView_Since(Stats.StartSec, FPlatformTime::Seconds()), Stats.FallbackTriangles, CSCityFarView_MB(Stats.ResidentBytes()), Bake.GetMesh() ? *Bake.GetMesh()->GetName() : TEXT("none"));
	// N7: the cull (copied_tris before it, culled_tris the drawn instances' triangles it dropped), and how long a described bake waited for
	// the compiler to hold no other mesh (CSMesh.NaniteBuildsInFlight).
	Line += FString::Printf(TEXT(" culled=%d copied_tris=%lld culled_tris=%lld culled_instances=%lld cull_s=%.3f cull_ticks=%d cull_views=%d cull_layout_ms=%.1f cull_why=\"%s\" build_wait_s=%.3f"),
		Stats.bCulled ? 1 : 0, Stats.CopiedTriangles, Stats.Counts.Culled, Stats.Counts.CulledInstances, CSCityFarView_Since(Stats.CullSec, Stats.CulledSec), Stats.CullTicks, Stats.CullViews,
		Stats.CullLayoutMs, *Stats.CullWhy, CSCityFarView_Since(Stats.DescribedSec, Stats.BuildSec));
	UE_LOG(LogCSRoadNet, Log, TEXT("%s"), *Line);
}

void FFarView::Place(const FIntPoint& Key, FRecord& Record)
{
	AActor* Actor = Content.Get();
	if (!Actor) return;
	bool bMade = false;
	for (FPart& Part : Record.Parts)
	{
		UStaticMesh* Mesh = Part.Mesh.Get();
		if (!Mesh) continue;
		UStaticMeshComponent* Component = Part.Component.Get();
		if (Component && Component->GetOwner() != Actor)
		{
			Component->DestroyComponent();
			Component = nullptr;
		}
		if (Component)
		{
			// Drawn already (an older version's mesh): the new one in its place.
			if (Component->GetStaticMesh() != Mesh) Component->SetStaticMesh(Mesh);
			if (!Component->GetComponentTransform().Equals(Part.Space, 0.01)) Component->SetWorldTransform(Part.Space);
			continue;
		}
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarView_Place);
		// Made here, never saved or copied: not duplicated, and not exported with its owner to the text a copy and paste goes through (the pages'
		// own components are made alike: CSCityFacade.cpp, LandSlot). At the page's origin, as its components were, whatever its actor's root does.
		const FString Base = Part.Cell.X >= 0 ? FString::Printf(TEXT("FarView_P%d_%d_C%d_%d"), Key.X, Key.Y, Part.Cell.X, Part.Cell.Y) : FString::Printf(TEXT("FarView_P%d_%d"), Key.X, Key.Y);
		// The base kept whole (no number): FName reads a trailing "_<digits>" (the tile's or the page's y) as its number, and MakeUniqueObjectName
		// puts its own number in that place.
		const FName ComponentName = MakeUniqueObjectName(Actor, UStaticMeshComponent::StaticClass(), FName(*Base, NAME_NO_NUMBER_INTERNAL));
		Component = NewObject<UStaticMeshComponent>(Actor, ComponentName, RF_Transient | RF_DuplicateTransient | RF_TextExportTransient);
		if (USceneComponent* Root = Actor->GetRootComponent()) Component->SetupAttachment(Root);
		Component->SetMobility(EComponentMobility::Movable);
		Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Component->SetCanEverAffectNavigation(false);
		Component->SetUsingAbsoluteLocation(true);
		Component->SetUsingAbsoluteRotation(true);
		Component->SetUsingAbsoluteScale(true);
		Component->SetWorldTransform(Part.Space);
		Component->SetStaticMesh(Mesh);
		Component->RegisterComponent();
		Part.Component = Component;
		bMade = true;
	}
	// A wide Nanite mesh's root clusters are coarse: the shadows drawn again as its pages stream in (CSMeshBake.h).
	if (bMade) CSMeshBake::RedrawShadowsOnStreaming();
}

bool FFarView::Unplace(FRecord& Record)
{
	bool bAny = false;
	for (FPart& Part : Record.Parts)
	{
		UStaticMeshComponent* Component = Part.Component.Get();
		Part.Component.Reset();
		if (!Component) continue;
		Component->DestroyComponent();
		bAny = true;
	}
	return bAny;
}

bool FFarView::IsPlaced(const FRecord& Record)
{
	for (const FPart& Part : Record.Parts) if (Part.Component.IsValid()) return true;
	return false;
}

void FFarView::VoidBakes(FRecord& Record)
{
	for (TUniquePtr<FFarBake>& Bake : Record.Bakes) VoidBake(MoveTemp(Bake));
	Record.Bakes.Reset();
	Record.BakeVersion = 0;
}

void FFarView::VoidBake(TUniquePtr<FFarBake>&& Bake)
{
	TUniquePtr<FFarBake> Held = MoveTemp(Bake);
	if (!Held) return;
	Held->Void();
	Totals.MadeVoid++;
	// One that has ended has nothing on a worker: it goes now.
	if (!Held->IsFinished()) Voided.Add(MoveTemp(Held));
}

void FFarView::ClearAll(const TCHAR* Why)
{
	check(IsInGameThread());
	if (Records.Num() == 0) return;
	int32 Components = 0;
	int32 Meshes = 0;
	int32 Bakes = 0;
	for (TPair<FIntPoint, TUniquePtr<FRecord>>& Pair : Records)
	{
		FRecord& Record = *Pair.Value;
		for (const FPart& Part : Record.Parts)
		{
			Components += Part.Component.IsValid() ? 1 : 0;
			Meshes += Part.Mesh ? 1 : 0;
		}
		Unplace(Record);
		Record.Parts.Reset();
		Bakes += Record.Bakes.Num();
		VoidBakes(Record);
	}
	Records.Reset();
	Totals.Clears++;
	UE_LOG(LogCSRoadNet, Log, TEXT("CSCity.FarView %s: every far view gone (%s): %d components, %d meshes let go, %d bakes made void"), *Name, Why, Components, Meshes, Bakes);
}

double FFarView::DistanceOf(const FIntPoint& Key, TConstArrayView<FVector2D> Views) const
{
	if (Views.Num() == 0) return 0.0;
	const FVector2D Min(Key.X * PageCm, Key.Y * PageCm);
	return FacadeViewDistance(Views, FBox2D(Min, Min + FVector2D(PageCm)));
}

int64 FFarView::PartEstimate() const
{
	int64 Bytes = 0;
	int64 Parts = 0;
	for (const TPair<FIntPoint, TUniquePtr<FRecord>>& Pair : Records)
	{
		for (const FPart& Part : Pair.Value->Parts)
		{
			if (!Part.Mesh) continue;
			Bytes += Part.ResidentBytes;
			Parts++;
		}
	}
	return Parts > 0 ? FMath::Max(Bytes / Parts, int64(1)) : CSCityFarView_PartEstimate;
}

int64 FFarView::Expected(const FRecord& Record, int64 Estimate)
{
	// What its last far view kept (a page let go for the budget comes back as big), else the estimate a part.
	return Record.LastBytes > 0 ? Record.LastBytes : Estimate * FMath::Max(Record.Bakes.Num(), 1);
}

int64 FFarView::Budgeted(const FRecord& Record, int64 Estimate)
{
	int64 Held = 0;
	for (const FPart& Part : Record.Parts) Held += Part.Mesh ? Part.ResidentBytes : 0;
	// A bake on its way (or a visit's, to come) replaces what is held once built: the larger of the two meanwhile.
	if (Record.Bakes.Num() == 0 && !Record.bVisiting) return Held;
	return FMath::Max(Held, Expected(Record, Estimate));
}

int64 FFarView::BudgetedOwn() const
{
	const int64 Estimate = PartEstimate();
	int64 Bytes = 0;
	for (const TPair<FIntPoint, TUniquePtr<FRecord>>& Pair : Records) Bytes += Budgeted(*Pair.Value, Estimate);
	return Bytes;
}

bool FFarView::FitBudget(const FFarViewContext& Context, const FIntPoint& Key, const FFarViewSettings& Settings)
{
	if (Settings.BudgetBytes <= 0.0) return true;
	const int64 Estimate = PartEstimate();
	// Its record counted as it would be with a bake on its way (as big as its last far view, else a part's estimate: one split later counts its
	// parts once it is).
	int64 Now = 0;
	int64 With = Estimate;
	if (const TUniquePtr<FRecord>* Found = Records.Find(Key))
	{
		const FRecord& Record = **Found;
		Now = Budgeted(Record, Estimate);
		int64 Held = 0;
		for (const FPart& Part : Record.Parts) Held += Part.Mesh ? Part.ResidentBytes : 0;
		With = FMath::Max(Held, Record.LastBytes > 0 ? Record.LastBytes : Estimate);
	}
	const double Over = double(BudgetedBytes() - Now + With) - Settings.BudgetBytes;
	if (Over <= 0.0) return true;
	TArray<FVector2D, TInlineAllocator<4>> Views;
	if (!Context.Content || !FacadeViews(Context.Content->GetWorld(), Views)) return false;
	return LetGo(Over, &Key, Views, Estimate);
}

void FFarView::KeepBudget(const FFarViewContext& Context, const FFarViewSettings& Settings)
{
	if (Settings.BudgetBytes <= 0.0) return;
	const double Over = double(BudgetedBytes()) - Settings.BudgetBytes;
	if (Over <= 0.0) return;
	TArray<FVector2D, TInlineAllocator<4>> Views;
	if (!Context.Content || !FacadeViews(Context.Content->GetWorld(), Views)) Views.Reset();
	LetGo(Over, nullptr, Views, PartEstimate());
}

bool FFarView::LetGo(double Over, const FIntPoint* For, TConstArrayView<FVector2D> Views, int64 Estimate)
{
	// Those kept for a page's next unload first (meshes held, none drawn, none on its way: its page swapped in again), at any distance; then
	// the farthest from the views (those farther than For's page only, with For). Never a page waiting or visited: its far view is what it
	// waits for.
	struct FCandidate
	{
		bool bKept = false;
		double Distance = 0.0;
		FIntPoint Key = FIntPoint::ZeroValue;
		int64 Bytes = 0;
	};
	const double Own = For ? DistanceOf(*For, Views) : 0.0;
	TArray<FCandidate> Candidates;
	double Freed = 0.0;
	for (const TPair<FIntPoint, TUniquePtr<FRecord>>& Pair : Records)
	{
		const FRecord& Record = *Pair.Value;
		if ((For && Pair.Key == *For) || Record.bWaiting || Record.bVisiting) continue;
		const int64 Bytes = Budgeted(Record, Estimate);
		if (Bytes <= 0) continue;
		const bool bKept = Record.Bakes.Num() == 0 && !IsPlaced(Record);
		const double Distance = DistanceOf(Pair.Key, Views);
		if (For && !bKept && Distance <= Own) continue;
		Candidates.Add({ bKept, Distance, Pair.Key, Bytes });
		Freed += double(Bytes);
	}
	if (For && Freed < Over) return false;
	Candidates.Sort([](const FCandidate& A, const FCandidate& B)
	{
		if (A.bKept != B.bKept) return A.bKept;
		if (A.Distance != B.Distance) return A.Distance > B.Distance;
		return A.Key.Y != B.Key.Y ? A.Key.Y > B.Key.Y : A.Key.X > B.Key.X;
	});
	double Left = Over;
	for (const FCandidate& One : Candidates)
	{
		if (Left <= 0.0) break;
		Evict(*Records.FindChecked(One.Key));
		Left -= double(One.Bytes);
	}
	return Left <= 0.0;
}

void FFarView::Evict(FRecord& Record)
{
	Unplace(Record);
	Record.Parts.Reset();
	Record.Version = 0;
	VoidBakes(Record);
	Totals.Evicted++;
}

int32 FFarView::NumBusy() const
{
	int32 Busy = 0;
	for (const TPair<FIntPoint, TUniquePtr<FRecord>>& Pair : Records) for (const TUniquePtr<FFarBake>& Bake : Pair.Value->Bakes) Busy += Bake->IsBusy() ? 1 : 0;
	for (const TUniquePtr<FFarBake>& Bake : Voided) Busy += Bake->IsBusy() ? 1 : 0;
	return Busy;
}

int32 FFarView::NumWaiting() const
{
	int32 Waiting = 0;
	for (const TPair<FIntPoint, TUniquePtr<FRecord>>& Pair : Records) Waiting += Pair.Value->bWaiting ? 1 : 0;
	return Waiting;
}

FFarViewCounts FFarView::Counts() const
{
	FFarViewCounts Out = Totals;
	Out.Records = Records.Num();
	const int64 Estimate = PartEstimate();
	for (const TPair<FIntPoint, TUniquePtr<FRecord>>& Pair : Records)
	{
		const FRecord& Record = *Pair.Value;
		for (const FPart& Part : Record.Parts)
		{
			if (Part.Mesh)
			{
				Out.Meshes++;
				Out.ResidentBytes += Part.ResidentBytes;
			}
			Out.Drawn += Part.Component.IsValid() ? 1 : 0;
		}
		Out.Baking += Record.Bakes.Num();
		Out.Waiting += Record.bWaiting ? 1 : 0;
		Out.Visiting += Record.bVisiting ? 1 : 0;
		Out.CommittedBytes += Budgeted(Record, Estimate);
	}
	Out.Voided = Voided.Num();
	Out.Busy = NumBusy();
	return Out;
}

void FFarView::LogStats(bool bPages) const
{
	const FFarViewCounts C = Counts();
	UE_LOG(LogCSRoadNet, Log, TEXT("CSCity.FarViewStats network=%s records=%d meshes=%d resident_mb=%.2f committed_mb=%.2f drawn=%d baking=%d busy=%d voided=%d waiting=%d visiting=%d unloads=%d at_once=%d stale=%d unsettled=%d started=%d built=%d failed=%d skipped=%d made_void=%d landings=%d dropped=%d clears=%d memory_waits=%d update_waits=%d video_memory_waits=%d"),
		*Name, C.Records, C.Meshes, CSCityFarView_MB(C.ResidentBytes), CSCityFarView_MB(C.CommittedBytes), C.Drawn, C.Baking, C.Busy, C.Voided, C.Waiting, C.Visiting, C.Unloads, C.DrawnAtOnce,
		C.DrawnStale, C.Unsettled, C.Started, C.Built, C.Failed, C.Skipped, C.MadeVoid, C.Landings, C.Dropped, C.Clears, C.MemoryWaits, C.UpdateWaits, C.VideoMemoryWaits);
	UE_LOG(LogCSRoadNet, Log, TEXT("CSCity.FarViewStats network=%s waits=%d waits_done=%d waits_cut=%d waits_stopped=%d waits_refused=%d rebakes=%d visits=%d visits_baked=%d visits_turned=%d visits_dropped=%d evicted=%d over_budget=%d splits=%d"),
		*Name, C.Waits, C.WaitsDone, C.WaitsCut, C.WaitsStopped, C.WaitsRefused, C.Rebakes, C.Visits, C.VisitsBaked, C.VisitsTurned, C.VisitsDropped, C.Evicted, C.OverBudget, C.Splits);
	if (!bPages) return;
	for (const FIntPoint& Key : Keys())
	{
		const FRecord& Record = *Records.FindChecked(Key);
		int64 Resident = 0;
		int32 Drawn = 0;
		for (const FPart& Part : Record.Parts)
		{
			Resident += Part.Mesh ? Part.ResidentBytes : 0;
			Drawn += Part.Component.IsValid() ? 1 : 0;
		}
		FString Stages;
		for (const TUniquePtr<FFarBake>& Bake : Record.Bakes) Stages += FString::Printf(TEXT("%s%s"), Stages.IsEmpty() ? TEXT("") : TEXT(","), FFarBake::StageName(Bake->Stage()));
		UE_LOG(LogCSRoadNet, Log, TEXT("CSCity.FarViewStats page network=%s page=%d,%d parts=%d mesh=%s version=%016llx resident_mb=%.2f drawn=%d waiting=%d visiting=%d bakes=%s bake_version=%016llx failed_version=%016llx"),
			*Name, Key.X, Key.Y, Record.Parts.Num(), Record.Parts.Num() > 0 && Record.Parts[0].Mesh ? *Record.Parts[0].Mesh->GetName() : TEXT("none"), Record.Version, CSCityFarView_MB(Resident), Drawn,
			Record.bWaiting ? 1 : 0, Record.bVisiting ? 1 : 0, Stages.IsEmpty() ? TEXT("none") : *Stages, Record.BakeVersion, Record.FailedVersion);
	}
}

TArray<FIntPoint> FFarView::Keys() const
{
	TArray<FIntPoint> Out;
	Records.GetKeys(Out);
	Out.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	return Out;
}

UStaticMesh* FFarView::MeshOf(const FIntPoint& Key) const
{
	const TUniquePtr<FRecord>* Found = Records.Find(Key);
	return Found && (*Found)->Parts.Num() > 0 ? (*Found)->Parts[0].Mesh.Get() : nullptr;
}

UStaticMeshComponent* FFarView::ComponentOf(const FIntPoint& Key) const
{
	const TUniquePtr<FRecord>* Found = Records.Find(Key);
	return Found && (*Found)->Parts.Num() > 0 ? (*Found)->Parts[0].Component.Get() : nullptr;
}

uint64 FFarView::VersionOf(const FIntPoint& Key) const
{
	const TUniquePtr<FRecord>* Found = Records.Find(Key);
	return Found && (*Found)->Parts.Num() > 0 ? (*Found)->Version : 0;
}

bool FFarView::IsBaking(const FIntPoint& Key) const
{
	const TUniquePtr<FRecord>* Found = Records.Find(Key);
	return Found && (*Found)->Bakes.Num() > 0;
}

bool FFarView::IsCurrent(const FIntPoint& Key, uint64 PageVersion) const
{
	const uint64 Version = CSCityFarView_Version(PageVersion, FFarViewSettings::Now());
	const TUniquePtr<FRecord>* Found = Records.Find(Key);
	return Version != 0 && Found && (*Found)->Version == Version;
}

TArray<FFarView::FPartForTest> FFarView::PartsOf(const FIntPoint& Key) const
{
	TArray<FPartForTest> Out;
	const TUniquePtr<FRecord>* Found = Records.Find(Key);
	if (!Found) return Out;
	for (const FPart& Part : (*Found)->Parts) Out.Add({ Part.Mesh.Get(), Part.Component.Get(), Part.Cell, Part.Instances, Part.Triangles, Part.ResidentBytes });
	return Out;
}

const FFarView* FFarView::Of(const UObject* InOwner)
{
	if (!InOwner) return nullptr;
	for (const FFarView* View : CSCityFarView_All()) if (View->Owner.Get() == InOwner) return View;
	return nullptr;
}

void FFarView::ForEach(TFunctionRef<void(const FFarView&)> Visit)
{
	for (const FFarView* View : CSCityFarView_All()) Visit(*View);
}

int32 FFarView::BusyBakes()
{
	int32 Busy = 0;
	for (const FFarView* View : CSCityFarView_All()) Busy += View->NumBusy();
	for (const TUniquePtr<FFarBake>& Bake : CSCityFarView_Orphans()) Busy += Bake->IsBusy() ? 1 : 0;
	return Busy;
}

int32 FFarView::HandedOver()
{
	return CSCityFarView_Orphans().Num();
}

int64 FFarView::BudgetedBytes()
{
	int64 Bytes = 0;
	for (const FFarView* View : CSCityFarView_All()) Bytes += View->BudgetedOwn();
	return Bytes;
}
}

namespace
{
FAutoConsoleCommand GCSCityFarViewStats(TEXT("CSCity.FarViewStats"),
	TEXT("CSCity.FarViewStats [1]: each road network's far views (CityEditGpu wave 12 N: CSCityFarView.h) logged, a line a network (with 1, a line a page as well), then the bakes over all of them."),
	FConsoleCommandWithArgsDelegate::CreateLambda([](const TArray<FString>& Args)
	{
		const bool bPages = Args.Num() > 0 && FCString::Atoi(*Args[0]) != 0;
		int32 Views = 0;
		CSCity::FFarView::ForEach([&Views, bPages](const CSCity::FFarView& View)
		{
			Views++;
			View.LogStats(bPages);
		});
		UE_LOG(LogCSRoadNet, Log, TEXT("CSCity.FarViewStats total far_views=%d on=%d busy=%d handed_over=%d"), Views, CSCity::FFarView::IsOn() ? 1 : 0, CSCity::FFarView::BusyBakes(),
			CSCity::FFarView::HandedOver());
	}));
}
#endif
