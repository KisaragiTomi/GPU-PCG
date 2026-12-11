// CityEditGpu wave 12 N: the far bake's test bench (CSCity::FFarBake, CSCityFarBake.h; the design is Saved/CityEditGpu_Wave12/N/design.md): the
// one way to bake a few pages alone and measure a cold build or a DDC hit, until the far view's own flow is measured instead (N7 removes it).
// Nothing runs it unless asked at the console, and only in the editor.
//
// CSCity.FarBakeTrial <count> bakes the <count> resident pages of the editor world's road networks nearest its views (CSCity::FacadeViews: the
// perspective level viewports, or CSCity.FacadeViewAt) each as an unloaded page's far view is baked (FFarBake: its rows read back, described
// and committed on a worker, built by the editor's static mesh compiler, its source freed on a worker); with swap=1 each is drawn in place of its
// page (its components hidden) until CSCity.FarBakeTrialClear. Each page's phases, the process's private memory at its peak and what its Nanite
// resources hold go to the log, a line a page ("CSCity.FarBakeTrial block ..."); the bake's game thread parts are trace scopes (CSCity_FarBake_*),
// the trial's own CSCity_FarBakeTrial_*, each page a trace region (N_<tag>_b<i>, from its readback to its source freed) and the run one
// (N_<tag>). Nothing is saved or put in a package.
//
//   CSCity.FarBakeTrial <count> [tag=<name>] [concurrent=1] [ddc=0] [fallback=4096] [trim=0] [maxtris=8000000] [swap=1]
//     concurrent  pages from their description's start to their source freed at once (each holds its description's memory and the build's)
//     ddc         1: a stable id (families and rows in a fixed order, the description's hash its id) as the far view has, so that the same page
//                 baked again comes from the DDC; 0: a new id each time (a cold build, what a page never seen costs)
//     fallback    the far mesh's own Nanite fallback at most this many triangles (0: the builder's least, 64); below 0: built to
//                 CSMesh.NaniteFallbackError's relative error, as the road tiles' bakes are
//     trim        Nanite's TrimRelativeError: no cluster finer than this error is kept (1% of the square root of the page's surface times
//                 it: 0.25 is about 2 m on a 512 m page); the line's kept_tris says what it kept
//     maxtris     a page that would have more triangles is skipped (its description alone takes GBs)
//     swap        1: each bake drawn in place of its page until CSCity.FarBakeTrialClear; 0: kept, not drawn
//   CSCity.FarBakeTrialClear   the bakes drawn taken away, the pages' components shown again, the meshes let go
//   CSCity.FarBakeTrialLeft    (status) pages of the trial running not finished yet; 0 when none runs
#include "CoreMinimal.h"

#if WITH_EDITOR
#include "CSCityFacade.h"
#include "CSCityFacadeResidency.h"
#include "CSCityFarBake.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSMeshBake.h"
#include "CSRoadNet.h"
#include "CSRoadNetworkActor.h"
#include "CSTiledMeshSet.h"
#include "Components/StaticMeshComponent.h"
#include "Containers/Ticker.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMemory.h"
#include "Misc/CoreDelegates.h"
#include "ProfilingDebugging/CountersTrace.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "ProfilingDebugging/MiscTrace.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

namespace
{
TAutoConsoleVariable<int32> CVarCSCityFarBakeTrialLeft(TEXT("CSCity.FarBakeTrialLeft"), 0,
	TEXT("Status, set by CSCity.FarBakeTrial (CityEditGpu wave 12 N): the pages of the trial running not finished yet; 0 when none runs."),
	ECVF_Default);

// The process's private memory as the trial samples it a tick (with -trace=counters).
TRACE_DECLARE_MEMORY_COUNTER(CSCityFarBakeTrialPrivate, TEXT("CSCity/FarBakeTrial/Private"));

double CSCityFarBake_MB(int64 Bytes)
{
	return double(Bytes) / (1024.0 * 1024.0);
}

int64 CSCityFarBake_Private()
{
	return int64(FPlatformMemory::GetStats().UsedVirtual);
}

struct FCSCityFarBakeOptions
{
	FString Tag;
	int32 Count = 4;
	int32 Concurrent = 1;
	// The trial measures cold builds unless asked (ddc=1); the far view's own bakes have a stable id.
	bool bStableId = false;
	int32 FallbackTriangles = CSCity::FFarBakeSettings().FallbackTriangles;
	float Trim = 0.0f;
	int64 MaxTriangles = 8000000;
	bool bSwap = true;

	CSCity::FFarBakeSettings Settings() const
	{
		CSCity::FFarBakeSettings Out;
		Out.FallbackTriangles = FallbackTriangles;
		Out.Trim = Trim;
		Out.bStableId = bStableId;
		Out.MaxTriangles = MaxTriangles;
		return Out;
	}

	FString Describe() const
	{
		return FString::Printf(TEXT("concurrent=%d ddc=%d fallback=%d trim=%g maxtris=%lld swap=%d"), Concurrent, bStableId ? 1 : 0, FallbackTriangles, Trim, MaxTriangles,
			bSwap ? 1 : 0);
	}
};

// A page being baked, and what the trial keeps of it.
struct FCSCityFarBakeBlock
{
	int32 Index = 0;
	FIntPoint Key = FIntPoint::ZeroValue;
	FString Network;
	double DistanceCm = 0.0;
	CSCity::FFarBake Bake;
	FString Region;
	// When it ended (FPlatformTime::Seconds), and the game thread's ms putting it in its page's place.
	double DoneSec = 0.0;
	double SwapMs = 0.0;
	// Held (and drawn, with swap=1) once built; logged once finished; its description and its build begun (each bookmarked once).
	bool bPlaced = false;
	bool bLogged = false;
	bool bDescribed = false;
	bool bBuilding = false;
	// The process's private memory as the page began its description, and its peak until its build's end.
	int64 BasePrivate = 0;
	int64 PeakPrivate = 0;
};

// What the runs left drawn or held, until CSCity.FarBakeTrialClear.
struct FCSCityFarBakePlaced
{
	TWeakObjectPtr<UStaticMeshComponent> Component;
	TArray<TWeakObjectPtr<UCSGpuInstancedMeshComponent>> Hidden;
	TStrongObjectPtr<UStaticMesh> Mesh;
};

struct FCSCityFarBakeRun
{
	TWeakObjectPtr<UWorld> World;
	FCSCityFarBakeOptions Options;
	FString Region;
	TArray<TUniquePtr<FCSCityFarBakeBlock>> Blocks;
	double StartSec = 0.0;
	int64 BasePrivate = 0;
	int64 PeakPrivate = 0;
	FDelegateHandle PostActorTick;
};

TUniquePtr<FCSCityFarBakeRun>& CSCityFarBake_Run()
{
	static TUniquePtr<FCSCityFarBakeRun> Run;
	return Run;
}

TArray<FCSCityFarBakePlaced>& CSCityFarBake_Placed()
{
	static TArray<FCSCityFarBakePlaced> Placed;
	return Placed;
}

int32& CSCityFarBake_Runs()
{
	static int32 Runs = 0;
	return Runs;
}

void CSCityFarBake_SetLeft(int32 Left)
{
	CVarCSCityFarBakeTrialLeft.AsVariable()->Set(Left, ECVF_SetByCode);
}

// The strong pointers go before the object system does (statics are destroyed after it).
void CSCityFarBake_HookExit()
{
	static bool bHooked = false;
	if (bHooked) return;
	bHooked = true;
	FCoreDelegates::OnEnginePreExit.AddLambda([]()
	{
		if (TUniquePtr<FCSCityFarBakeRun>& Run = CSCityFarBake_Run(); Run.IsValid()) FWorldDelegates::OnWorldPostActorTick.Remove(Run->PostActorTick);
		CSCityFarBake_Run().Reset();
		CSCityFarBake_Placed().Reset();
	});
}

// A road network's building pages (CSRoadNetworkActor.h: BuildingPages), read by reflection: the set is the network's own.
const UCSTiledMeshSet* CSCityFarBake_Pages(const ACSRoadNetworkActor& Network)
{
	const FObjectPropertyBase* Property = FindFProperty<FObjectPropertyBase>(ACSRoadNetworkActor::StaticClass(), TEXT("BuildingPages"));
	return Property ? Cast<UCSTiledMeshSet>(Property->GetObjectPropertyValue_InContainer(&Network)) : nullptr;
}

// A page's line. The keys are the prototype's (n_farbake_report.py reads them; commit_on is always worker now, release_ms the game thread's
// launch of the release), and kept_tris (what Nanite kept after trim), release_worker_ms, released_s (built to freed), fallback_pct (the
// fallback's share of the triangles asked; below 0 a relative error), resident_mb (FFarBakeStats::ResidentBytes).
FString CSCityFarBake_Line(const FCSCityFarBakeRun& Run, const FCSCityFarBakeBlock& Block)
{
	const CSCity::FFarBake& Bake = Block.Bake;
	const CSCity::FFarBakeStats& Stats = Bake.GetStats();
	auto Since = [](double From, double To) { return From > 0.0 && To >= From ? To - From : -1.0; };
	FString Line = FString::Printf(TEXT("CSCity.FarBakeTrial block tag=%s i=%d page=%d,%d network=%s dist_m=%.0f state=%s why=\"%s\" families=%d skipped_families=%d materials=%d"),
		*Run.Options.Tag, Block.Index, Block.Key.X, Block.Key.Y, *Block.Network, Block.DistanceCm * 0.01, CSCity::FFarBake::StageName(Bake.Stage()), *Bake.GetWhy(),
		Stats.Families, Stats.FamiliesSkipped, Stats.Materials);
	Line += FString::Printf(TEXT(" instances=%lld hidden=%lld tris=%lld verts=%lld kept_tris=%u"), Stats.Counts.Instances, Stats.Counts.Hidden, Stats.Counts.Triangles,
		Stats.Counts.Vertices, Stats.KeptTriangles);
	Line += FString::Printf(TEXT(" gather_ms=%.2f readback_s=%.3f wait_s=%.3f describe_ms=%.1f describe_wall_s=%.3f commit_ms=%.1f commit_on=worker drop_ms=%.1f bulk_mb=%.1f"),
		Stats.GatherMs, Since(Stats.StartSec, Stats.LandedSec), Since(Stats.LandedSec, Stats.DescribeSec), Stats.ExpandMs, Since(Stats.DescribeSec, Stats.DescribedSec), Stats.CommitMs,
		Stats.DropMs, CSCityFarBake_MB(Stats.BulkBytes));
	Line += FString::Printf(TEXT(" build_call_ms=%.2f worker_build_s=%.3f finish_ms=%.2f finish_by=%s release_ms=%.2f release_worker_ms=%.1f released_s=%.3f swap_ms=%.2f total_s=%.3f"),
		Stats.BuildCallMs, Since(Stats.BuildSec, Stats.WorkerDoneSec), Stats.FinishMs, Stats.FinishMs >= 0.0 ? TEXT("bake") : TEXT("editor"), Stats.ReleaseCallMs, Stats.ReleaseMs,
		Since(Stats.BuiltSec, Stats.ReleasedSec), Block.SwapMs, Since(Stats.StartSec, Block.DoneSec));
	Line += FString::Printf(TEXT(" base_private_mb=%.0f peak_private_mb=%.0f"), CSCityFarBake_MB(Block.BasePrivate), CSCityFarBake_MB(Block.PeakPrivate));
	Line += FString::Printf(TEXT(" clusters=%u root_pages=%u root_gpu_mb=%.2f root_ram_mb=%.2f stream_pages=%d stream_mb=%.2f stream_ram_mb=%.2f stream_in=%s"),
		Stats.Clusters, Stats.RootPages, CSCityFarBake_MB(Stats.RootGpuBytes), CSCityFarBake_MB(Stats.RootBytes), Stats.StreamingPages, CSCityFarBake_MB(Stats.StreamableBytes),
		CSCityFarBake_MB(Stats.StreamableInMemory), Stats.StreamableInMemory > 0 ? TEXT("ram") : (Stats.bStreamingInDdc ? TEXT("ddc") : TEXT("none")));
	Line += FString::Printf(TEXT(" hierarchy_kb=%.1f fallback_pct=%.3f fallback_tris=%d fallback_mb=%.2f resident_mb=%.2f mesh=%s"), double(Stats.HierarchyBytes) / 1024.0,
		Stats.FallbackPercent < 0.0f ? -1.0 : double(Stats.FallbackPercent) * 100.0, Stats.FallbackTriangles, CSCityFarBake_MB(Stats.FallbackBytes),
		CSCityFarBake_MB(Stats.ResidentBytes()), Bake.GetMesh() ? *Bake.GetMesh()->GetName() : TEXT("none"));
	return Line;
}

// A bookmark of a page's step (a function of its own: the macro is an if of its own).
void CSCityFarBake_Bookmark(const FCSCityFarBakeRun& Run, const FCSCityFarBakeBlock& Block, const TCHAR* What)
{
	TRACE_BOOKMARK(TEXT("N %s b%d %s"), *Run.Options.Tag, Block.Index, What);
}

// A finished page: its line logged, its region ended.
void CSCityFarBake_Log(FCSCityFarBakeRun& Run, FCSCityFarBakeBlock& Block)
{
	Block.bLogged = true;
	Block.DoneSec = FPlatformTime::Seconds();
	UE_LOG(LogCSRoadNet, Log, TEXT("%s"), *CSCityFarBake_Line(Run, Block));
	TRACE_END_REGION(*Block.Region);
	CSCityFarBake_Bookmark(Run, Block, CSCity::FFarBake::StageName(Block.Bake.Stage()));
}

// The bake in place of its page: a component of the page's owner, its families hidden.
void CSCityFarBake_Swap(FCSCityFarBakeBlock& Block, FCSCityFarBakePlaced& Placed)
{
	AActor* Owner = Block.Bake.GetOwner();
	if (!Owner) return;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarBakeTrial_Swap);
	const double Start = FPlatformTime::Seconds();
	// The name kept whole (no number), as the far view's (CSCityFarView.cpp, Place).
	const FName Name = MakeUniqueObjectName(Owner, UStaticMeshComponent::StaticClass(), FName(*FString::Printf(TEXT("FarBakeTrial_P%d_%d"), Block.Key.X, Block.Key.Y), NAME_NO_NUMBER_INTERNAL));
	UStaticMeshComponent* Component = NewObject<UStaticMeshComponent>(Owner, Name, RF_Transient | RF_DuplicateTransient | RF_TextExportTransient);
	Component->SetMobility(EComponentMobility::Movable);
	Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Component->SetCanEverAffectNavigation(false);
	Component->SetUsingAbsoluteLocation(true);
	Component->SetUsingAbsoluteRotation(true);
	Component->SetUsingAbsoluteScale(true);
	Component->SetWorldTransform(Block.Bake.GetSpace());
	Component->SetStaticMesh(Block.Bake.GetMesh());
	Component->RegisterComponent();
	CSMeshBake::RedrawShadowsOnStreaming();
	for (const TWeakObjectPtr<UCSGpuInstancedMeshComponent>& Weak : Block.Bake.GetPageComponents())
	{
		UCSGpuInstancedMeshComponent* Family = Weak.Get();
		if (!Family || !Family->IsVisible()) continue;
		Family->SetVisibility(false);
		Placed.Hidden.Add(Family);
	}
	Placed.Component = Component;
	Block.SwapMs = (FPlatformTime::Seconds() - Start) * 1000.0;
}

// A built page, its source freed: held until CSCity.FarBakeTrialClear, drawn in its page's place with swap=1.
void CSCityFarBake_Place(FCSCityFarBakeRun& Run, FCSCityFarBakeBlock& Block)
{
	Block.bPlaced = true;
	FCSCityFarBakePlaced& Placed = CSCityFarBake_Placed().AddDefaulted_GetRef();
	Placed.Mesh.Reset(Block.Bake.GetMesh());
	if (Run.Options.bSwap) CSCityFarBake_Swap(Block, Placed);
}

void CSCityFarBake_EndRun()
{
	TUniquePtr<FCSCityFarBakeRun>& RunPtr = CSCityFarBake_Run();
	if (!RunPtr.IsValid()) return;
	FCSCityFarBakeRun& Run = *RunPtr;
	FWorldDelegates::OnWorldPostActorTick.Remove(Run.PostActorTick);
	int32 Done = 0;
	int32 Failed = 0;
	int32 Skipped = 0;
	for (const TUniquePtr<FCSCityFarBakeBlock>& Block : Run.Blocks)
	{
		const CSCity::FFarBake::EStage Stage = Block->Bake.Stage();
		if (Stage == CSCity::FFarBake::EStage::Done) Done++;
		else if (Stage == CSCity::FFarBake::EStage::Skipped) Skipped++;
		else Failed++;
	}
	UE_LOG(LogCSRoadNet, Log, TEXT("CSCity.FarBakeTrial run tag=%s blocks=%d done=%d failed=%d skipped=%d seconds=%.2f base_private_mb=%.0f peak_private_mb=%.0f placed=%d %s"),
		*Run.Options.Tag, Run.Blocks.Num(), Done, Failed, Skipped, FPlatformTime::Seconds() - Run.StartSec, CSCityFarBake_MB(Run.BasePrivate), CSCityFarBake_MB(Run.PeakPrivate),
		CSCityFarBake_Placed().Num(), *Run.Options.Describe());
	TRACE_END_REGION(*Run.Region);
	RunPtr.Reset();
	CSCityFarBake_SetLeft(0);
}

// A tick of the run (the core ticker: it goes on with the editor in the background). False once it has ended.
bool CSCityFarBake_Tick()
{
	TUniquePtr<FCSCityFarBakeRun>& RunPtr = CSCityFarBake_Run();
	if (!RunPtr.IsValid()) return false;
	FCSCityFarBakeRun& Run = *RunPtr;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarBakeTrial_Tick);
	const int64 Private = CSCityFarBake_Private();
	TRACE_COUNTER_SET(CSCityFarBakeTrialPrivate, Private);
	Run.PeakPrivate = FMath::Max(Run.PeakPrivate, Private);
	const bool bWorld = Run.World.IsValid();
	// The pages from their description's start to their source freed (FFarBake::IsBusy), counted again as each moves. N1 counted a page only
	// when it had landed a tick before it began: two pages whose copies landed in the same tick both began (Copying to Describing in one Tick),
	// and a page's build was not counted to its end.
	int32 Busy = 0;
	for (const TUniquePtr<FCSCityFarBakeBlock>& Block : Run.Blocks) if (Block->Bake.IsBusy()) Busy++;
	int32 Left = 0;
	for (TUniquePtr<FCSCityFarBakeBlock>& BlockPtr : Run.Blocks)
	{
		FCSCityFarBakeBlock& Block = *BlockPtr;
		CSCity::FFarBake& Bake = Block.Bake;
		if (Block.bLogged) continue;
		if (Bake.IsBusy()) Block.PeakPrivate = FMath::Max(Block.PeakPrivate, Private);
		// The world gone: what has not begun its description ends, the rest goes on to its end.
		if (!bWorld) Bake.Abandon(TEXT("the world went"));
		const bool bWasBusy = Bake.IsBusy();
		Bake.Tick(Busy < FMath::Max(Run.Options.Concurrent, 1));
		Busy += int32(Bake.IsBusy()) - int32(bWasBusy);
		const CSCity::FFarBakeStats& Stats = Bake.GetStats();
		if (!Block.bDescribed && Stats.DescribeSec > 0.0)
		{
			// Its description began: the memory it takes from here.
			Block.bDescribed = true;
			Block.BasePrivate = Private;
			Block.PeakPrivate = Private;
			CSCityFarBake_Bookmark(Run, Block, TEXT("describe"));
		}
		if (!Block.bBuilding && Stats.BuildSec > 0.0)
		{
			Block.bBuilding = true;
			CSCityFarBake_Bookmark(Run, Block, TEXT("build"));
		}
		// Drawn once its source is freed (the release's worker has the mesh's source models until then).
		if (Bake.Stage() == CSCity::FFarBake::EStage::Done && !Block.bPlaced) CSCityFarBake_Place(Run, Block);
		if (Bake.IsFinished()) CSCityFarBake_Log(Run, Block);
		else Left++;
	}
	CSCityFarBake_SetLeft(Left);
	if (Left > 0) return true;
	CSCityFarBake_EndRun();
	return false;
}

void CSCityFarBake_Start(const TArray<FString>& Args, UWorld* World)
{
	if ((!World || World->WorldType != EWorldType::Editor) && GEditor) World = GEditor->GetEditorWorldContext().World();
	if (!World) return;
	if (CSCityFarBake_Run().IsValid())
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("CSCity.FarBakeTrial: a trial is running (tag %s); wait for CSCity.FarBakeTrialLeft 0"), *CSCityFarBake_Run()->Options.Tag);
		return;
	}
	CSCityFarBake_HookExit();
	FCSCityFarBakeOptions Options;
	Options.Tag = FString::Printf(TEXT("t%d"), ++CSCityFarBake_Runs());
	for (int32 Index = 0; Index < Args.Num(); Index++)
	{
		FString Name;
		FString Value;
		if (!Args[Index].Split(TEXT("="), &Name, &Value))
		{
			if (Index == 0) Options.Count = FMath::Max(FCString::Atoi(*Args[Index]), 1);
			continue;
		}
		Name = Name.ToLower();
		if (Name == TEXT("tag")) Options.Tag = FString(Value).Replace(TEXT(" "), TEXT("_"));
		else if (Name == TEXT("concurrent")) Options.Concurrent = FMath::Max(FCString::Atoi(*Value), 1);
		else if (Name == TEXT("ddc")) Options.bStableId = FCString::Atoi(*Value) != 0;
		else if (Name == TEXT("fallback")) Options.FallbackTriangles = FMath::Max(FCString::Atoi(*Value), -1);
		else if (Name == TEXT("trim")) Options.Trim = FMath::Max(FCString::Atof(*Value), 0.0f);
		else if (Name == TEXT("maxtris")) Options.MaxTriangles = FMath::Max(FCString::Atoi64(*Value), int64(1));
		else if (Name == TEXT("swap")) Options.bSwap = FCString::Atoi(*Value) != 0;
		// gtcommit, drop, cards and minsize were measured and settled (N/design.md): the bake commits on its worker, drops the description, builds
		// no Lumen cards and leaves no instance out.
		else UE_LOG(LogCSRoadNet, Warning, TEXT("CSCity.FarBakeTrial: unknown option %s"), *Args[Index]);
	}
	TArray<FVector2D, TInlineAllocator<4>> Views;
	if (!CSCity::FacadeViews(World, Views))
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("CSCity.FarBakeTrial: %s has no view to measure from (a perspective level viewport, or CSCity.FacadeViewAt)"), *World->GetName());
		return;
	}

	// The resident pages written and settled, nearest the views first.
	struct FCandidate
	{
		const ACSRoadNetworkActor* Network = nullptr;
		FIntPoint Key = FIntPoint::ZeroValue;
		const CSCity::FFacadePage* Page = nullptr;
		double Distance = 0.0;
	};
	TArray<FCandidate> Candidates;
	int32 Pending = 0;
	int32 Unloaded = 0;
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarBakeTrial_Pick);
		for (TActorIterator<ACSRoadNetworkActor> It(World); It; ++It)
		{
			const ACSRoadNetworkActor* Network = *It;
			const UCSTiledMeshSet* Pages = CSCityFarBake_Pages(*Network);
			if (!Pages) continue;
			const TSet<FIntPoint> UnloadedKeys = Network->UnloadedBuildingPagesForTest();
			for (const TPair<FIntPoint, FCSMeshTile>& Pair : Pages->GetTiles())
			{
				if (UnloadedKeys.Contains(Pair.Key))
				{
					Unloaded++;
					continue;
				}
				const CSCity::FFacadePage* Page = Network->BuildingPageForTest(Pair.Key);
				if (!Page) continue;
				if (CSCity::FacadePagePending(*Page))
				{
					Pending++;
					continue;
				}
				FBox Box(ForceInit);
				for (const UCSGpuInstancedMeshComponent* Component : CSCity::FacadePageComponents(*Page)) if (IsValid(Component)) Box += Component->Bounds.GetBox();
				if (!Box.IsValid) continue;
				const FBox2D Box2D(FVector2D(Box.Min.X, Box.Min.Y), FVector2D(Box.Max.X, Box.Max.Y));
				Candidates.Add({ Network, Pair.Key, Page, CSCity::FacadeViewDistance(Views, Box2D) });
			}
		}
	}
	Candidates.Sort([](const FCandidate& A, const FCandidate& B) { return A.Distance != B.Distance ? A.Distance < B.Distance : (A.Key.Y != B.Key.Y ? A.Key.Y < B.Key.Y : A.Key.X < B.Key.X); });
	if (Candidates.Num() == 0)
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("CSCity.FarBakeTrial: no resident page settled in %s (pending %d, unloaded %d)"), *World->GetName(), Pending, Unloaded);
		return;
	}

	TUniquePtr<FCSCityFarBakeRun>& RunPtr = CSCityFarBake_Run();
	RunPtr = MakeUnique<FCSCityFarBakeRun>();
	FCSCityFarBakeRun& Run = *RunPtr;
	Run.World = World;
	Run.Options = Options;
	Run.Region = TEXT("N_") + Options.Tag;
	Run.StartSec = FPlatformTime::Seconds();
	Run.BasePrivate = CSCityFarBake_Private();
	Run.PeakPrivate = Run.BasePrivate;
	TRACE_BEGIN_REGION(*Run.Region);
	UE_LOG(LogCSRoadNet, Log, TEXT("CSCity.FarBakeTrial start tag=%s count=%d candidates=%d pending_pages=%d unloaded_pages=%d views=%d view_m=%.0f,%.0f %s"), *Options.Tag,
		FMath::Min(Options.Count, Candidates.Num()), Candidates.Num(), Pending, Unloaded, Views.Num(), Views[0].X * 0.01, Views[0].Y * 0.01, *Options.Describe());
	const CSCity::FFarBakeSettings Settings = Options.Settings();
	for (int32 Index = 0; Index < FMath::Min(Options.Count, Candidates.Num()); Index++)
	{
		const FCandidate& Candidate = Candidates[Index];
		TUniquePtr<FCSCityFarBakeBlock>& BlockPtr = Run.Blocks.Add_GetRef(MakeUnique<FCSCityFarBakeBlock>());
		FCSCityFarBakeBlock& Block = *BlockPtr;
		Block.Index = Index;
		Block.Key = Candidate.Key;
		Block.Network = Candidate.Network->GetActorNameOrLabel();
		Block.DistanceCm = Candidate.Distance;
		Block.Region = FString::Printf(TEXT("N_%s_b%d"), *Options.Tag, Index);
		TRACE_BEGIN_REGION(*Block.Region);
		// Named for the log's "Built static mesh" lines (a build the DDC did not have).
		const FString Name = FString::Printf(TEXT("CSCityFarBake_%s_P%d_%d"), *Options.Tag, Block.Key.X, Block.Key.Y);
		if (!Block.Bake.Start(*Candidate.Page, Settings, Name)) CSCityFarBake_Log(Run, Block);
	}
	// The build's end may come in the editor world's tick, before the compiler's own pass of the frame (FEngineLoop::Tick).
	Run.PostActorTick = FWorldDelegates::OnWorldPostActorTick.AddLambda([](UWorld* TickWorld, ELevelTick, float)
	{
		TUniquePtr<FCSCityFarBakeRun>& Current = CSCityFarBake_Run();
		if (!Current.IsValid() || Current->World.Get() != TickWorld) return;
		for (TUniquePtr<FCSCityFarBakeBlock>& Block : Current->Blocks) Block->Bake.TryFinish();
	});
	int32 Left = 0;
	for (const TUniquePtr<FCSCityFarBakeBlock>& Block : Run.Blocks) if (!Block->Bake.IsFinished()) Left++;
	CSCityFarBake_SetLeft(Left);
	if (Left == 0)
	{
		CSCityFarBake_EndRun();
		return;
	}
	FTSTicker::GetCoreTicker().AddTicker(TEXT("CSCityFarBakeTrial"), 0.0f, [](float) { return CSCityFarBake_Tick(); });
}

void CSCityFarBake_Clear()
{
	if (CSCityFarBake_Run().IsValid())
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("CSCity.FarBakeTrialClear: a trial is running; clear once CSCity.FarBakeTrialLeft is 0"));
		return;
	}
	TArray<FCSCityFarBakePlaced>& Placed = CSCityFarBake_Placed();
	int32 Components = 0;
	int32 Shown = 0;
	for (FCSCityFarBakePlaced& One : Placed)
	{
		if (UStaticMeshComponent* Component = One.Component.Get())
		{
			Component->DestroyComponent();
			Components++;
		}
		for (const TWeakObjectPtr<UCSGpuInstancedMeshComponent>& Weak : One.Hidden)
		{
			UCSGpuInstancedMeshComponent* Family = Weak.Get();
			if (!Family) continue;
			Family->SetVisibility(true);
			Shown++;
		}
	}
	UE_LOG(LogCSRoadNet, Log, TEXT("CSCity.FarBakeTrialClear: %d meshes let go, %d components taken away, %d page components shown again"), Placed.Num(), Components, Shown);
	Placed.Reset();
}

FAutoConsoleCommandWithWorldAndArgs GCSCityFarBakeTrial(TEXT("CSCity.FarBakeTrial"),
	TEXT("CSCity.FarBakeTrial <count> [tag=<name>] [concurrent=1] [ddc=0] [fallback=4096] [trim=0] [maxtris=8000000] [swap=1]: CityEditGpu wave 12 N's test bench, the ")
	TEXT("<count> resident building pages nearest the editor world's views each baked as a far view is (CSCity::FFarBake), its phases logged ")
	TEXT("(CSCityFarBakeTrial.cpp has the options)."),
	FConsoleCommandWithWorldAndArgsDelegate::CreateLambda([](const TArray<FString>& Args, UWorld* World) { CSCityFarBake_Start(Args, World); }));

FAutoConsoleCommand GCSCityFarBakeTrialClear(TEXT("CSCity.FarBakeTrialClear"),
	TEXT("CSCity.FarBakeTrialClear: the far bake trial's meshes taken away and let go, the pages they stood for shown again."),
	FConsoleCommandDelegate::CreateLambda([]() { CSCityFarBake_Clear(); }));
}
#endif
