#include "CSCityFacadeResidency.h"

#include "CSRoadNet.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "UObject/WeakObjectPtrTemplates.h"
#if WITH_EDITOR
#include "Editor.h"
#include "EditorViewportClient.h"
#include "LevelEditorViewport.h"
#endif

namespace
{
TAutoConsoleVariable<int32> CVarCSCityFacadeResidency(TEXT("CSCity.FacadeResidency"), 1,
	TEXT("1: facade pages far from every editor viewport are unloaded and swapped in again as a view comes near (CityEditGpu wave 11 U); 0: every page resident, those unloaded swapped back in a few a tick."),
	ECVF_Default);

TAutoConsoleVariable<float> CVarCSCityFacadeResidentRadius(TEXT("CSCity.FacadeResidentRadius"), 1000.0f,
	TEXT("A facade page within this horizontal distance of an editor viewport is resident (m)."),
	ECVF_Default);

TAutoConsoleVariable<float> CVarCSCityFacadeResidentMargin(TEXT("CSCity.FacadeResidentMargin"), 256.0f,
	TEXT("A resident facade page is unloaded only once it lies this much past CSCity.FacadeResidentRadius from every viewport, and gives its place in a full pool only to a page nearer by this much (m)."),
	ECVF_Default);

TAutoConsoleVariable<int32> CVarCSCityFacadeResidentPages(TEXT("CSCity.FacadeResidentPages"), 48,
	TEXT("At most this many facade pages each owner of several (a road network, a city field) keeps resident, the farthest unloaded first (0: no cap)."),
	ECVF_Default);

TAutoConsoleVariable<int32> CVarCSCityFacadeSwapInPages(TEXT("CSCity.FacadeSwapInPages"), 1,
	TEXT("At most this many facade pages an owner swaps in a tick, the nearest first (0: no limit)."),
	ECVF_Default);

TAutoConsoleVariable<int32> CVarCSCityFacadeUnloadPages(TEXT("CSCity.FacadeUnloadPages"), 1,
	TEXT("At most this many facade pages an owner unloads a tick, the farthest first (0: no limit)."),
	ECVF_Default);

// The views set for a world (SetFacadeViewsForTest), by world.
TMap<TWeakObjectPtr<const UWorld>, TArray<FVector2D>>& CSCityFacadeResidency_Overrides()
{
	static TMap<TWeakObjectPtr<const UWorld>, TArray<FVector2D>> Overrides;
	return Overrides;
}

// CSCity.FacadeViewAt: the editor world looked at from one point, so that a measurement need not move a viewport.
FAutoConsoleCommandWithWorldAndArgs GCSCityFacadeViewAt(TEXT("CSCity.FacadeViewAt"),
	TEXT("CSCity.FacadeViewAt <x m> <y m>: the facade residency of the editor world (CityEditGpu wave 11 U) takes one view there, whatever its viewports show; with no arguments, its viewports again."),
	FConsoleCommandWithWorldAndArgsDelegate::CreateLambda([](const TArray<FString>& Args, UWorld* World)
	{
#if WITH_EDITOR
		if ((!World || World->WorldType != EWorldType::Editor) && GEditor) World = GEditor->GetEditorWorldContext().World();
#endif
		if (!World) return;
		if (Args.Num() < 2)
		{
			CSCity::SetFacadeViewsForTest(World, nullptr);
			UE_LOG(LogCSRoadNet, Log, TEXT("CSCity.FacadeViewAt: %s looked at from its viewports again"), *World->GetName());
			return;
		}
		const TArray<FVector2D> One = { FVector2D(FCString::Atod(*Args[0]), FCString::Atod(*Args[1])) * 100.0 };
		CSCity::SetFacadeViewsForTest(World, &One);
		UE_LOG(LogCSRoadNet, Log, TEXT("CSCity.FacadeViewAt: %s looked at from (%.1f, %.1f) m only"), *World->GetName(), One[0].X * 0.01, One[0].Y * 0.01);
	}));
}

namespace CSCity
{
FFacadeResidency FFacadeResidency::Now()
{
	FFacadeResidency Out;
	Out.bOn = CVarCSCityFacadeResidency.GetValueOnGameThread() != 0;
	Out.RadiusCm = FMath::Max(double(CVarCSCityFacadeResidentRadius.GetValueOnGameThread()), 0.0) * 100.0;
	Out.MarginCm = FMath::Max(double(CVarCSCityFacadeResidentMargin.GetValueOnGameThread()), 0.0) * 100.0;
	Out.Pages = CVarCSCityFacadeResidentPages.GetValueOnGameThread();
	Out.SwapInPages = CVarCSCityFacadeSwapInPages.GetValueOnGameThread();
	Out.UnloadPages = CVarCSCityFacadeUnloadPages.GetValueOnGameThread();
	return Out;
}

bool FacadeViews(const UWorld* World, TArray<FVector2D, TInlineAllocator<4>>& OutViews)
{
	OutViews.Reset();
	if (!World) return false;
	if (const TArray<FVector2D>* Set = CSCityFacadeResidency_Overrides().Find(World))
	{
		OutViews.Append(*Set);
		return OutViews.Num() > 0;
	}
	if (GIsAutomationTesting) return false;
#if WITH_EDITOR
	if (!GIsEditor || !GEditor || IsRunningCommandlet() || World->WorldType != EWorldType::Editor) return false;
	// An orthographic viewport's location says nothing of what it shows near.
	for (FLevelEditorViewportClient* Client : GEditor->GetLevelViewportClients())
	{
		if (!Client || Client->GetWorld() != World || !Client->IsPerspective()) continue;
		const FVector At = Client->GetViewLocation();
		OutViews.Add(FVector2D(At.X, At.Y));
	}
#endif
	return OutViews.Num() > 0;
}

double FacadeViewDistance(TConstArrayView<FVector2D> Views, const FBox2D& Box)
{
	double Nearest = TNumericLimits<double>::Max();
	for (const FVector2D& View : Views) Nearest = FMath::Min(Nearest, FMath::Sqrt(Box.ComputeSquaredDistanceToPoint(View)));
	return Nearest;
}

void SetFacadeViewsForTest(const UWorld* World, const TArray<FVector2D>* Views)
{
	TMap<TWeakObjectPtr<const UWorld>, TArray<FVector2D>>& Overrides = CSCityFacadeResidency_Overrides();
	// Those of worlds gone, forgotten.
	for (auto It = Overrides.CreateIterator(); It; ++It) if (!It.Key().IsValid()) It.RemoveCurrent();
	if (!World) return;
	if (Views) Overrides.Add(World, *Views);
	else Overrides.Remove(World);
}

FFacadeResidencyPlan PlanFacadeResidency(const FFacadeResidency& Settings, bool bViews, TConstArrayView<FFacadeResidencyPage> Pages)
{
	FFacadeResidencyPlan Plan;
	auto ByKey = [](const FFacadeResidencyPage& A, const FFacadeResidencyPage& B) { return A.Key.Y != B.Key.Y ? A.Key.Y < B.Key.Y : A.Key.X < B.Key.X; };
	TArray<FFacadeResidencyPage> Resident;
	TArray<FFacadeResidencyPage> Unloaded;
	for (const FFacadeResidencyPage& Page : Pages) (Page.bResident ? Resident : Unloaded).Add(Page);
	const int32 SwapMax = Settings.SwapInPages > 0 ? Settings.SwapInPages : MAX_int32;
	const int32 UnloadMax = Settings.UnloadPages > 0 ? Settings.UnloadPages : MAX_int32;
	if (!bViews)
	{
		Unloaded.Sort(ByKey);
		for (int32 Index = 0; Index < Unloaded.Num() && Plan.SwapIn.Num() < SwapMax; Index++) Plan.SwapIn.Add(Unloaded[Index].Key);
		return Plan;
	}
	Resident.Sort([&ByKey](const FFacadeResidencyPage& A, const FFacadeResidencyPage& B) { return A.Distance != B.Distance ? A.Distance > B.Distance : ByKey(A, B); });
	Unloaded.Sort([&ByKey](const FFacadeResidencyPage& A, const FFacadeResidencyPage& B) { return A.Distance != B.Distance ? A.Distance < B.Distance : ByKey(A, B); });
	const int64 Cap = Settings.Pages > 0 ? int64(Settings.Pages) : int64(MAX_int32);
	const double Keep = Settings.RadiusCm + Settings.MarginCm;
	// The resident pages that go, from the far end: those past R + margin, then any past the pool.
	int32 Going = 0;
	while (Going < Resident.Num() && (Resident[Going].Distance > Keep || int64(Resident.Num() - Going) > Cap)) Going++;
	// The unloaded ones within R that come, nearest first: while the pool has room, or in the place of the farthest resident page left, if
	// that lies farther by more than the margin (no swapping back and forth between pages about as far).
	int32 Coming = 0;
	for (const FFacadeResidencyPage& Page : Unloaded)
	{
		if (Page.Distance > Settings.RadiusCm) break;
		const bool bRoom = int64(Resident.Num() - Going + Coming) < Cap;
		const bool bInPlace = !bRoom && Going < Resident.Num() && Page.Distance + Settings.MarginCm < Resident[Going].Distance;
		if (!bRoom && !bInPlace) break;
		if (bInPlace) Going++;
		Coming++;
	}
	for (int32 Index = 0; Index < Going && Plan.Unload.Num() < UnloadMax; Index++) Plan.Unload.Add(Resident[Index].Key);
	// Those that come take the room this tick's unloads leave (the rest wait for theirs).
	const int64 Room = Cap - int64(Resident.Num() - Plan.Unload.Num());
	for (int32 Index = 0; Index < Coming && Plan.SwapIn.Num() < SwapMax && int64(Plan.SwapIn.Num()) < Room; Index++) Plan.SwapIn.Add(Unloaded[Index].Key);
	return Plan;
}

bool FacadePageStartsResident(const FFacadeResidency& Settings, double Distance, int32 Resident)
{
	return Distance <= Settings.RadiusCm && (Settings.Pages <= 0 || Resident < Settings.Pages);
}

FTSTicker::FDelegateHandle AddFacadeResidencyTicker(const UWorld* World, const FString& Name, TFunction<bool()> Tick)
{
	if (!World || World->WorldType != EWorldType::Editor || IsRunningCommandlet() || !Tick) return FTSTicker::FDelegateHandle();
	// Run every frame, it asks once a period has gone by since it last did; the first time once what is left of the period past its phase has.
	double Waited = FacadeResidencyPeriod * double(GetTypeHash(Name) % 1024u) / 1024.0;
	return FTSTicker::GetCoreTicker().AddTicker(TEXT("CSCityFacadeResidency"), 0.0f, [Ask = MoveTemp(Tick), Waited](float DeltaTime) mutable
	{
		Waited += DeltaTime;
		if (Waited < FacadeResidencyPeriod) return true;
		Waited = 0.0;
		return Ask();
	});
}

bool FacadeOneUnloaded(const UWorld* World, const FBox2D& Box, bool bUnloaded)
{
	const FFacadeResidency Settings = FFacadeResidency::Now();
	TArray<FVector2D, TInlineAllocator<4>> Views;
	if (!Settings.bOn || !Box.bIsValid || !FacadeViews(World, Views)) return false;
	return FacadeViewDistance(Views, Box) > Settings.RadiusCm + (bUnloaded ? 0.0 : Settings.MarginCm);
}
}
