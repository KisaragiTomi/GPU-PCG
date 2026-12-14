#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/BoxComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Containers/Ticker.h"
#include "CSCityAlleyRegion.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityFacadeResidency.h"
#include "CSCityFarView.h"
#include "CSCityFieldActor.h"
#include "CSCityLotsUnpaintedPin.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSGpuInstancedNaniteComponent.h"
#include "CSMesh.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadNetworkContent.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "Hash/xxhash.h"
#include "Misc/ScopeExit.h"
#include "Rendering/NaniteResources.h"
#include "RenderingThread.h"
#include "StaticMeshResources.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

// CityEditGpu wave 12 N2-N5 (CSCityFarView.h; ACSRoadNetworkActor::TickFarView, UnloadBuildingPage, StartFarViewVisit): a road network's building
// page the residency unloads is drawn as transient Nanite meshes baked from it, until it swaps in again. The scene is City.FacadeResidency*'s:
// alleys over a 240 by 160 m region at the origin, batch buildings in 64 m tiles, a page a tile (City.FarViewSplit: two a side); no ground.
// Each test sets the views itself (CSCity::SetFacadeViewsForTest): no view at all, every page drawn; a view 100 km off, every page unloaded.
// The bakes' memory guard is off (CSCity.FarViewFreeMemory 0), so that a machine short of memory does not hold them; they are waited for with
// the network's ticks, five minutes at most (the same pages baked again come from the DDC). A page that draws nothing is not baked (its bake
// is skipped): the counts are checked against the pages built. Pages waiting for their far view (N3, at most CSCity.FarViewWaitPages) unload
// as it is placed: a test that unloads waits for the bakes, then for the residency again.

namespace
{
// CVars set for a test, each set back as it was when the test ends.
class FCSCityFarViewTests_CVars
{
public:
	~FCSCityFarViewTests_CVars()
	{
		for (int32 Index = Was.Num() - 1; Index >= 0; Index--) Was[Index].Key->Set(*Was[Index].Value, ECVF_SetByCode);
	}

	// False with no such CVar, or one that did not take the value (set from the console before: a higher priority than code's).
	bool Set(const TCHAR* Name, const FString& Value)
	{
		IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(Name);
		if (!Variable) return false;
		if (!Was.ContainsByPredicate([Variable](const TPair<IConsoleVariable*, FString>& One) { return One.Key == Variable; })) Was.Emplace(Variable, Variable->GetString());
		Variable->Set(*Value, ECVF_SetByCode);
		return FMath::IsNearlyEqual(Variable->GetFloat(), FCString::Atof(*Value));
	}

private:
	TArray<TPair<IConsoleVariable*, FString>> Was;
};

// The residency on (pages of a tile, a radius of 100 m and a margin of 20 m, no pool, no limit a tick) and the far view as bFarView says, its
// bakes one at a time with no memory guard, of the default settings (8 pages waiting at most, a budget of 256 MiB, pages split past 3 million
// triangles).
bool CSCityFarViewTests_Set(FAutomationTestBase& Test, FCSCityFarViewTests_CVars& CVars, bool bFarView)
{
	struct FValue
	{
		const TCHAR* Name;
		const TCHAR* Value;
	};
	const FValue Values[] = { { TEXT("CSCity.BuildingPageTiles"), TEXT("1") }, { TEXT("CSCity.FacadeResidency"), TEXT("1") }, { TEXT("CSCity.FacadeResidentRadius"), TEXT("100") },
		{ TEXT("CSCity.FacadeResidentMargin"), TEXT("20") }, { TEXT("CSCity.FacadeResidentPages"), TEXT("0") }, { TEXT("CSCity.FacadeSwapInPages"), TEXT("0") },
		{ TEXT("CSCity.FacadeUnloadPages"), TEXT("0") }, { TEXT("CSCity.FarView"), bFarView ? TEXT("1") : TEXT("0") }, { TEXT("CSCity.FarViewBakes"), TEXT("1") },
		{ TEXT("CSCity.FarViewFreeMemory"), TEXT("0") }, { TEXT("CSCity.FarViewMemoryPerMTris"), TEXT("0") }, { TEXT("CSCity.FarViewFallbackTris"), TEXT("4096") },
		{ TEXT("CSCity.FarViewTrim"), TEXT("0") }, { TEXT("CSCity.FarViewWaitPages"), TEXT("8") }, { TEXT("CSCity.FarViewBudgetMB"), TEXT("256") },
		{ TEXT("CSCity.FarViewSplitTris"), TEXT("3000000") }, { TEXT("CSCity.FarViewCull"), TEXT("1") } };
	bool bAll = true;
	for (const FValue& One : Values) bAll &= Test.TestTrue(One.Name, CVars.Set(One.Name, One.Value));
	return bAll;
}

// A new map with a network of batch buildings in 64 m tiles (no ground, no road bakes, no reslot, which waits on the clock) and alleys laid out
// over a 240 by 160 m region at the origin, not built yet; named alike in every map, so that two maps lay out the same plots. OutRegion: the
// alleys' region. OutField: a city field made first, for the network's buildings to be painted.
ACSRoadNetworkActor* CSCityFarViewTests_Make(FAutomationTestBase& Test, ACSCityAlleyRegion** OutRegion = nullptr, ACSCityFieldActor** OutField = nullptr)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("editor world"), World)) return nullptr;
	auto Named = [](const TCHAR* Name)
	{
		FActorSpawnParameters Parameters;
		Parameters.Name = FName(Name);
		Parameters.NameMode = FActorSpawnParameters::ESpawnActorNameMode::Required_ErrorAndReturnNull;
		return Parameters;
	};
	if (OutField)
	{
		*OutField = World->SpawnActor<ACSCityFieldActor>(Named(TEXT("CSCityFarViewField")));
		if (!Test.TestNotNull(TEXT("city field"), *OutField)) return nullptr;
	}
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(Named(TEXT("CSCityFarViewNetwork")));
	if (!Test.TestNotNull(TEXT("network actor"), Network)) return nullptr;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->BuildingTileSize = 64.0f;
	Network->bBatchBuildings = true;
	// The base over the roads and 50 m round them (the default box of the morning of 2026-12-11: a square about them would lay out 80% more
	// plots, and nine far views of them fill the batch's memory).
	Network->Lots.BaseArea = FBox2D(FVector2D(-170.0, -130.0), FVector2D(170.0, 130.0));
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->Lots.bReslot = false;
	ACSCityAlleyRegion* Region = World->SpawnActor<ACSCityAlleyRegion>(Named(TEXT("CSCityFarViewRegion")));
	if (!Test.TestNotNull(TEXT("alley region"), Region)) return nullptr;
	Region->Bounds->SetBoxExtent(FVector(12000.0, 8000.0, 500.0));
	Region->Generate();
	for (int32 Index = 0; Index < Region->Generated.Num(); Index++) if (ACSRoadSplineActor* Alley = Region->Generated[Index]) Alley->Rename(*FString::Printf(TEXT("CSCityFarViewAlley_%d"), Index), nullptr, REN_DontCreateRedirectors);
	if (OutRegion) *OutRegion = Region;
	return Test.TestTrue(TEXT("alleys laid out"), Region->Generated.Num() > 0) ? Network : nullptr;
}

void CSCityFarViewTests_Look(const ACSRoadNetworkActor* Network, const TArray<FVector2D>& Views)
{
	CSCity::SetFacadeViewsForTest(Network->GetWorld(), &Views);
}

bool CSCityFarViewTests_Busy(const ACSRoadNetworkActor* Network)
{
	return Network->IsBuilding() || Network->IsUpdatePending() || Network->IsPreviewPending() || Network->IsLotsPendingForTest() || CSMeshWrite::MeshWritesInFlight() > 0;
}

// A tick as the editor runs it (the core ticker too: the bakes handed over go on there), then the render thread and the GPU given a moment.
void CSCityFarViewTests_Tick(ACSRoadNetworkActor* Network)
{
	Network->Tick(0.0f);
	FTSTicker::GetCoreTicker().Tick(0.0f);
	FlushRenderingCommands();
	FPlatformProcess::Sleep(0.002f);
}

// Ticks until nothing is on its way and the residency would neither unload nor swap in a page; bResidency (nothing but the residency had
// anything to do): no blocking flush of UCSMesh's meanwhile (neither the residency nor the far view's copies wait for the GPU).
void CSCityFarViewTests_Settled(FAutomationTestBase& Test, const FString& Case, ACSRoadNetworkActor* Network, bool bResidency)
{
	const int64 Before = UCSMesh::GetBlockingFlushCount();
	for (int32 Frame = 0; Frame < 3000; Frame++)
	{
		CSCityFarViewTests_Tick(Network);
		if (!CSCityFarViewTests_Busy(Network) && Network->BuildingResidencyMovesForTest() == FIntPoint::ZeroValue) break;
	}
	Test.TestFalse(Case + TEXT(": still on its way after 3000 ticks"), CSCityFarViewTests_Busy(Network) || Network->BuildingResidencyMovesForTest() != FIntPoint::ZeroValue);
	const int64 Flushes = UCSMesh::GetBlockingFlushCount() - Before;
	if (bResidency) Test.TestEqual(Case + TEXT(": blocking flushes"), Flushes, int64(0));
}

// Ticks until the network's far view draws no page, a hundred at most: a swap-in is seen to land (and its far view taken away) at the
// residency's tick after its last write landed, which may come after the residency has nothing left to do.
void CSCityFarViewTests_Landed(ACSRoadNetworkActor* Network)
{
	for (int32 Frame = 0; Frame < 100; Frame++)
	{
		const CSCity::FFarView* View = CSCity::FFarView::Of(Network);
		if (!View || View->Counts().Drawn == 0) return;
		CSCityFarViewTests_Tick(Network);
	}
}

// Ticks until Done says so, Seconds at most (N7: a bake lands once its cull has drawn its views, a page a tick, seconds of ticks for the tests'
// pages, whose triangles cover far more of the cull's pixels than a city's).
void CSCityFarViewTests_TickUntil(ACSRoadNetworkActor* Network, TFunctionRef<bool()> Done, double Seconds = 120.0)
{
	const double Start = FPlatformTime::Seconds();
	while (!Done() && FPlatformTime::Seconds() - Start < Seconds) CSCityFarViewTests_Tick(Network);
}

// Ticks until the network's far view has no bake on its way, nor one made void, and none is handed over; false (an error) after Seconds.
bool CSCityFarViewTests_Baked(FAutomationTestBase& Test, const FString& Case, ACSRoadNetworkActor* Network, double Seconds = 300.0)
{
	const double Start = FPlatformTime::Seconds();
	while (FPlatformTime::Seconds() - Start < Seconds)
	{
		CSCityFarViewTests_Tick(Network);
		const CSCity::FFarView* View = CSCity::FFarView::Of(Network);
		const CSCity::FFarViewCounts Counts = View ? View->Counts() : CSCity::FFarViewCounts();
		if (Counts.Baking == 0 && Counts.Voided == 0 && CSCity::FFarView::HandedOver() == 0)
		{
			Test.AddInfo(FString::Printf(TEXT("%s: the bakes ended in %.1f s"), *Case, FPlatformTime::Seconds() - Start));
			return true;
		}
	}
	Test.AddError(FString::Printf(TEXT("%s: far view bakes still on their way after %.0f s"), *Case, Seconds));
	return false;
}

// The network's pages, from its tiles: those drawn and those unloaded, by (row, column).
struct FCSCityFarViewTests_Pages
{
	TArray<FIntPoint> Drawn;
	TArray<FIntPoint> Unloaded;
};

FCSCityFarViewTests_Pages CSCityFarViewTests_Pages(const ACSRoadNetworkActor* Network)
{
	FCSCityFarViewTests_Pages Out;
	const TSet<FIntPoint> Unloaded = Network->UnloadedBuildingPagesForTest();
	TSet<FIntPoint> Keys;
	for (const TPair<FIntPoint, uint32>& Tile : Network->BuildingTileSerialsForTest()) Keys.Add(Network->BuildingPageKeyForTest(Tile.Key));
	for (const FIntPoint& Key : Keys) (Unloaded.Contains(Key) ? Out.Unloaded : Out.Drawn).Add(Key);
	auto ByKey = [](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; };
	Out.Drawn.Sort(ByKey);
	Out.Unloaded.Sort(ByKey);
	return Out;
}

// The live components of the network's content whose names start with Prefix, of class T.
template <class T>
TArray<T*> CSCityFarViewTests_Named(const ACSRoadNetworkActor* Network, const TCHAR* Prefix)
{
	TArray<T*> Out;
	for (T* Component : CSRoadTest::Built<T>(Network)) if (IsValid(Component) && Component->GetName().StartsWith(Prefix)) Out.Add(Component);
	return Out;
}

// Where a drawn page stands: its components' origin (the page's middle, where its far view goes) and the world box round what they draw (the
// boxes their GPU sources hold, which their culling goes by: every instance drawn lies within).
struct FCSCityFarViewTests_Place
{
	FVector Origin = FVector::ZeroVector;
	FBox Box = FBox(ForceInit);
};

TMap<FIntPoint, FCSCityFarViewTests_Place> CSCityFarViewTests_Places(const ACSRoadNetworkActor* Network, const TArray<FIntPoint>& Keys)
{
	TMap<FIntPoint, FCSCityFarViewTests_Place> Out;
	for (const FIntPoint& Key : Keys)
	{
		const CSCity::FFacadePage* Page = Network->BuildingPageForTest(Key);
		if (!Page) continue;
		FCSCityFarViewTests_Place& Place = Out.Add(Key);
		bool bFirst = true;
		for (const UCSGpuInstancedMeshComponent* Component : CSCity::FacadePageComponents(*Page))
		{
			if (!IsValid(Component)) continue;
			if (bFirst) Place.Origin = Component->GetComponentLocation();
			bFirst = false;
			const FBox Local = Component->GetInstanceSourceGPU().LocalBounds;
			if (Local.IsValid) Place.Box += Local.TransformBy(Component->GetComponentTransform());
		}
	}
	return Out;
}

// A visible instance's GPU instance data (80 B), as bits.
struct FCSCityFarViewTests_Row
{
	uint32 Words[CS_GPU_INSTANCED_ROW_FLOAT4S * 4] = {};

	bool operator<(const FCSCityFarViewTests_Row& Other) const { return FMemory::Memcmp(Words, Other.Words, sizeof(Words)) < 0; }
	bool operator==(const FCSCityFarViewTests_Row& Other) const { return FMemory::Memcmp(Words, Other.Words, sizeof(Words)) == 0; }
};
static_assert(sizeof(FCSCityFarViewTests_Row) == CS_GPU_INSTANCED_ROW_FLOAT4S * sizeof(FVector4f), "an instance's data is CS_GPU_INSTANCED_ROW_FLOAT4S float4s");

// What a network's pages draw, every write landed: by page, bank, slot and mesh, each family's visible instances (those whose origin's w is
// not below 0), sorted (where a key's run lands in its family depends on the order of the writes); a family with none left out.
using FCSCityFarViewTests_Drawn = TMap<FString, TArray<FCSCityFarViewTests_Row>>;

FCSCityFarViewTests_Drawn CSCityFarViewTests_Read(const ACSRoadNetworkActor* Network)
{
	CSMeshWrite::LandMeshWrites();
	FlushRenderingCommands();
	FCSCityFarViewTests_Drawn Out;
	for (const FIntPoint& Key : CSCityFarViewTests_Pages(Network).Drawn)
	{
		const CSCity::FFacadePage* Page = Network->BuildingPageForTest(Key);
		if (!Page) continue;
		for (const CSCity::FFacadeFamilyForTest& Family : CSCity::FacadePageFamiliesForTest(*Page))
		{
			TArray<FVector4f> Rows;
			if (!IsValid(Family.Component) || !Family.Component->HasInstanceSourceGPU() || !Family.Component->DebugReadInstanceRowsSync(Rows)) continue;
			TArray<FCSCityFarViewTests_Row> Visible;
			for (int32 Row = 0; Row + CS_GPU_INSTANCED_ROW_FLOAT4S <= Rows.Num(); Row += CS_GPU_INSTANCED_ROW_FLOAT4S) if (!(Rows[Row + 3].W < 0.0f)) FMemory::Memcpy(Visible.AddDefaulted_GetRef().Words, &Rows[Row], sizeof(FCSCityFarViewTests_Row));
			if (Visible.Num() == 0) continue;
			const FString Name = FString::Printf(TEXT("page (%d, %d), bank %d, slot %d, %s"), Key.X, Key.Y, Family.Bank, Family.Slot, Family.Mesh ? *Family.Mesh->GetPathName() : TEXT("no mesh"));
			Out.FindOrAdd(Name).Append(MoveTemp(Visible));
		}
	}
	for (TPair<FString, TArray<FCSCityFarViewTests_Row>>& Family : Out) Family.Value.Sort();
	Out.KeySort(TLess<FString>());
	return Out;
}

// Two reads alike as a test: the same families, each with the same instances bit for bit; the first difference and each read's families,
// instances and hash logged with it.
bool CSCityFarViewTests_TestSame(FAutomationTestBase& Test, const FString& What, const FCSCityFarViewTests_Drawn& A, const FCSCityFarViewTests_Drawn& B)
{
	auto Describe = [](const FCSCityFarViewTests_Drawn& Drawn)
	{
		FXxHash64Builder Hash;
		int32 Instances = 0;
		for (const TPair<FString, TArray<FCSCityFarViewTests_Row>>& Family : Drawn)
		{
			Hash.Update(*Family.Key, Family.Key.Len() * sizeof(TCHAR));
			Hash.Update(Family.Value.GetData(), Family.Value.Num() * sizeof(FCSCityFarViewTests_Row));
			Instances += Family.Value.Num();
		}
		return FString::Printf(TEXT("%d families, %d instances, hash %016llx"), Drawn.Num(), Instances, Hash.Finalize().Hash);
	};
	FString First;
	for (const TPair<FString, TArray<FCSCityFarViewTests_Row>>& Family : A)
	{
		const TArray<FCSCityFarViewTests_Row>* Other = B.Find(Family.Key);
		if (!Other) First = FString::Printf(TEXT("%s: %d instances against none"), *Family.Key, Family.Value.Num());
		else if (Other->Num() != Family.Value.Num()) First = FString::Printf(TEXT("%s: %d instances against %d"), *Family.Key, Family.Value.Num(), Other->Num());
		else if (*Other != Family.Value) First = FString::Printf(TEXT("%s: an instance differs"), *Family.Key);
		if (!First.IsEmpty()) break;
	}
	for (const TPair<FString, TArray<FCSCityFarViewTests_Row>>& Family : B) if (First.IsEmpty() && !A.Contains(Family.Key)) First = FString::Printf(TEXT("%s: none against %d instances"), *Family.Key, Family.Value.Num());
	const bool bSame = First.IsEmpty();
	return Test.TestTrue(FString::Printf(TEXT("%s (%s; %s against %s)"), *What, bSame ? TEXT("the same") : *First, *Describe(A), *Describe(B)), bSame);
}

// Built with no view, every page drawn; the view at Away (100 km off): every page unloaded, those that waited for their far view (N3) once it
// was placed. The pages drawn before, where they stood and what they drew.
bool CSCityFarViewTests_BuildAndUnload(FAutomationTestBase& Test, ACSRoadNetworkActor* Network, TArray<FIntPoint>& OutPages, TMap<FIntPoint, FCSCityFarViewTests_Place>* OutPlaces = nullptr,
	FCSCityFarViewTests_Drawn* OutDrawn = nullptr, const FVector2D& Away = FVector2D(1.0e7, 1.0e7))
{
	CSCityFarViewTests_Look(Network, {});
	Network->Rebuild();
	Network->FinishWrites();
	CSCityFarViewTests_Settled(Test, TEXT("drawn"), Network, false);
	Test.TestEqual(TEXT("drawn: error"), Network->LastError, FString());
	const FCSCityFarViewTests_Pages All = CSCityFarViewTests_Pages(Network);
	OutPages = All.Drawn;
	if (!Test.TestTrue(FString::Printf(TEXT("drawn: pages (%d), every one drawn"), All.Drawn.Num()), All.Drawn.Num() > 2 && All.Unloaded.Num() == 0)) return false;
	if (OutPlaces) *OutPlaces = CSCityFarViewTests_Places(Network, All.Drawn);
	if (OutDrawn) *OutDrawn = CSCityFarViewTests_Read(Network);
	CSCityFarViewTests_Look(Network, { Away });
	CSCityFarViewTests_Settled(Test, TEXT("away"), Network, true);
	if (!CSCityFarViewTests_Baked(Test, TEXT("away"), Network)) return false;
	CSCityFarViewTests_Settled(Test, TEXT("away, far views placed"), Network, true);
	const FCSCityFarViewTests_Pages Gone = CSCityFarViewTests_Pages(Network);
	return Test.TestEqual(TEXT("away: pages drawn"), Gone.Drawn.Num(), 0) && Test.TestEqual(TEXT("away: pages unloaded"), Gone.Unloaded.Num(), All.Drawn.Num());
}

// N3-N5. A page's square of the world (cm): BuildingTileSizeInUse metres a tile, Tiles tiles a side.
FBox2D CSCityFarViewTests_Box(const ACSRoadNetworkActor* Network, const FIntPoint& Key, int32 Tiles = 1)
{
	const double Side = double(Network->BuildingTileSizeInUse) * 100.0 * Tiles;
	const FVector2D Min(Key.X * Side, Key.Y * Side);
	return FBox2D(Min, Min + FVector2D(Side));
}

// What a page's far view keeps in video memory (its parts').
int64 CSCityFarViewTests_Bytes(const CSCity::FFarView& View, const FIntPoint& Key)
{
	int64 Bytes = 0;
	for (const CSCity::FFarView::FPartForTest& Part : View.PartsOf(Key)) Bytes += Part.ResidentBytes;
	return Bytes;
}

// Whether a page's far view is of what it is now (its version as the network tells it), and whether it then draws anything.
bool CSCityFarViewTests_Current(const ACSRoadNetworkActor* Network, const CSCity::FFarView& View, const FIntPoint& Key)
{
	return View.IsCurrent(Key, Network->BuildingPageVersionForTest(Key));
}

bool CSCityFarViewTests_CurrentEmpty(const ACSRoadNetworkActor* Network, const CSCity::FFarView& View, const FIntPoint& Key)
{
	return CSCityFarViewTests_Current(Network, View, Key) && View.PartsOf(Key).Num() == 0;
}

// A page's visible instances as a read (CSCityFarViewTests_Read) has them.
int64 CSCityFarViewTests_VisibleOf(const FCSCityFarViewTests_Drawn& Drawn, const FIntPoint& Key)
{
	const FString Prefix = FString::Printf(TEXT("page (%d, %d), "), Key.X, Key.Y);
	int64 Count = 0;
	for (const TPair<FString, TArray<FCSCityFarViewTests_Row>>& Family : Drawn) if (Family.Key.StartsWith(Prefix)) Count += Family.Value.Num();
	return Count;
}

// Pages' own components and their Nanite stand-ins now, every page's or one's: how many there are, and of them all how many are visible, or have
// a scene proxy. None: nothing of them drawn (a visit's page); All: there are some, every one visible.
struct FCSCityFarViewTests_Shown
{
	int32 Components = 0;
	int32 StandIns = 0;
	int32 Visible = 0;
	int32 Proxies = 0;

	bool None() const { return Visible == 0 && Proxies == 0; }
	bool All() const { return Components > 0 && Visible == Components + StandIns; }
};

void CSCityFarViewTests_Count(FCSCityFarViewTests_Shown& Out, const UCSGpuInstancedMeshComponent* Component)
{
	Out.Components++;
	Out.Visible += Component->GetVisibleFlag() ? 1 : 0;
	Out.Proxies += Component->SceneProxy ? 1 : 0;
	const UCSGpuInstancedNaniteComponent* StandIn = Component->GetNaniteComponent();
	if (!StandIn) return;
	Out.StandIns++;
	Out.Visible += StandIn->GetVisibleFlag() ? 1 : 0;
	Out.Proxies += StandIn->SceneProxy ? 1 : 0;
}

FCSCityFarViewTests_Shown CSCityFarViewTests_ShownNow(const ACSRoadNetworkActor* Network)
{
	FCSCityFarViewTests_Shown Out;
	for (const UCSGpuInstancedMeshComponent* Component : CSCityFarViewTests_Named<UCSGpuInstancedMeshComponent>(Network, TEXT("BuildingTile_P"))) CSCityFarViewTests_Count(Out, Component);
	return Out;
}

FCSCityFarViewTests_Shown CSCityFarViewTests_ShownOf(const CSCity::FFacadePage& Page)
{
	FCSCityFarViewTests_Shown Out;
	for (const UCSGpuInstancedMeshComponent* Component : CSCity::FacadePageComponents(Page)) if (IsValid(Component)) CSCityFarViewTests_Count(Out, Component);
	return Out;
}

// Nothing on its way: the network settled, no visit, no bake (none made void, none handed over), no page waiting, and every unloaded page's
// far view of what the page is now; how many unloaded pages' are not.
bool CSCityFarViewTests_AllDone(const ACSRoadNetworkActor* Network, int32* OutStale = nullptr)
{
	const CSCity::FFarView* View = CSCity::FFarView::Of(Network);
	if (!View) return false;
	const CSCity::FFarViewCounts Counts = View->Counts();
	int32 Stale = 0;
	for (const FIntPoint& Key : CSCityFarViewTests_Pages(Network).Unloaded) Stale += CSCityFarViewTests_Current(Network, *View, Key) ? 0 : 1;
	if (OutStale) *OutStale = Stale;
	return !CSCityFarViewTests_Busy(Network) && Network->BuildingResidencyMovesForTest() == FIntPoint::ZeroValue && !Network->FarVisitForTest() && Counts.Baking == 0 && Counts.Voided == 0
		&& Counts.Waiting == 0 && CSCity::FFarView::HandedOver() == 0 && Stale == 0;
}

// Ticks until nothing is on its way (CSCityFarViewTests_AllDone), Each called after every tick; false (an error) after Seconds.
bool CSCityFarViewTests_Finish(FAutomationTestBase& Test, const FString& Case, ACSRoadNetworkActor* Network, TFunctionRef<void()> Each, double Seconds = 300.0)
{
	const double Start = FPlatformTime::Seconds();
	while (FPlatformTime::Seconds() - Start < Seconds)
	{
		CSCityFarViewTests_Tick(Network);
		Each();
		if (!CSCityFarViewTests_AllDone(Network)) continue;
		Test.AddInfo(FString::Printf(TEXT("%s: done in %.1f s"), *Case, FPlatformTime::Seconds() - Start));
		return true;
	}
	int32 Stale = 0;
	CSCityFarViewTests_AllDone(Network, &Stale);
	Test.AddError(FString::Printf(TEXT("%s: still on its way after %.0f s (%d unloaded pages' far views not of what they are)"), *Case, Seconds, Stale));
	return false;
}

// Ticks until neither the network nor its far view has anything on its way (no write, no move, no visit, no bake, no page waiting) for Hold
// seconds on end: a visit the budget refuses is tried again every half second. OutMost: the most the budget counted, over every far view,
// after any tick. False (an error) after Seconds.
bool CSCityFarViewTests_Quiet(FAutomationTestBase& Test, const FString& Case, ACSRoadNetworkActor* Network, int64* OutMost = nullptr, double Hold = 1.5, double Seconds = 300.0)
{
	const double Start = FPlatformTime::Seconds();
	double Since = -1.0;
	if (OutMost) *OutMost = 0;
	while (FPlatformTime::Seconds() - Start < Seconds)
	{
		CSCityFarViewTests_Tick(Network);
		if (OutMost) *OutMost = FMath::Max(*OutMost, CSCity::FFarView::BudgetedBytes());
		const CSCity::FFarView* View = CSCity::FFarView::Of(Network);
		const CSCity::FFarViewCounts Counts = View ? View->Counts() : CSCity::FFarViewCounts();
		const bool bQuiet = !CSCityFarViewTests_Busy(Network) && Network->BuildingResidencyMovesForTest() == FIntPoint::ZeroValue && !Network->FarVisitForTest() && Counts.Baking == 0
			&& Counts.Voided == 0 && Counts.Waiting == 0 && CSCity::FFarView::HandedOver() == 0;
		const double Now = FPlatformTime::Seconds();
		if (!bQuiet) Since = -1.0;
		else if (Since < 0.0) Since = Now;
		if (Since < 0.0 || Now - Since < Hold) continue;
		Test.AddInfo(FString::Printf(TEXT("%s: quiet after %.1f s"), *Case, Now - Start));
		return true;
	}
	Test.AddError(FString::Printf(TEXT("%s: still on its way after %.0f s"), *Case, Seconds));
	return false;
}

// A page's distance from a view, as the residency and the far view weigh it.
double CSCityFarViewTests_Distance(const ACSRoadNetworkActor* Network, const FIntPoint& Key, const FVector2D& View)
{
	const TArray<FVector2D> Views = { View };
	return CSCity::FacadeViewDistance(Views, CSCityFarViewTests_Box(Network, Key));
}

constexpr double CSCityFarViewTests_MiB = 1024.0 * 1024.0;

// N3: pages watched each tick as they wait: drawn by both their own components and their far view, or by neither (a page whose far view is
// of what it is and draws nothing aside).
struct FCSCityFarViewTests_Watch
{
	TArray<FIntPoint> Keys;
	int32 Both = 0;
	int32 Neither = 0;
};

void CSCityFarViewTests_See(const ACSRoadNetworkActor* Network, FCSCityFarViewTests_Watch& Watch)
{
	const CSCity::FFarView* View = CSCity::FFarView::Of(Network);
	for (const FIntPoint& Key : Watch.Keys)
	{
		const CSCity::FFacadePage* Page = Network->BuildingPageForTest(Key);
		const bool bOwn = Page && CSCity::FacadePageComponents(*Page).Num() > 0;
		const bool bFar = View && View->ComponentOf(Key) != nullptr;
		Watch.Both += bOwn && bFar ? 1 : 0;
		Watch.Neither += !bOwn && !bFar && !(View && CSCityFarViewTests_CurrentEmpty(Network, *View, Key)) ? 1 : 0;
	}
}
}

// Every page unloaded with the far view on: each one's bake started as it went (none waited for writes) and built (or skipped, a page that
// draws nothing), and each built drawn in its place: a static mesh component of the network's content (transient, not duplicated, not
// exported; no collision) at the page's origin, unturned, whose mesh is transient, has Nanite data and lies within what the page's components
// drew (give or take a metre); none failed, none of the page's components left.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFarViewUnloadTest, "PCGPlugins.CSRoadNet.City.FarViewUnload",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFarViewUnloadTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	FCSCityFarViewTests_CVars CVars;
	if (!CSCityFarViewTests_Set(*this, CVars, true)) return false;
	ACSRoadNetworkActor* Network = CSCityFarViewTests_Make(*this);
	if (!Network) return false;
	ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(Network->GetWorld(), nullptr); };
	TArray<FIntPoint> Pages;
	TMap<FIntPoint, FCSCityFarViewTests_Place> Places;
	if (!CSCityFarViewTests_BuildAndUnload(*this, Network, Pages, &Places)) return false;
	if (!CSCityFarViewTests_Baked(*this, TEXT("away"), Network)) return false;

	const CSCity::FFarView* View = CSCity::FFarView::Of(Network);
	if (!TestNotNull(TEXT("the network's far view"), View)) return false;
	const CSCity::FFarViewCounts Counts = View->Counts();
	TestEqual(TEXT("pages unloaded, as the far view saw them"), Counts.Unloads, Pages.Num());
	TestEqual(TEXT("bakes started (no page waited for writes)"), Counts.Started, Pages.Num());
	TestEqual(TEXT("pages left unbaked for writes on their way"), Counts.Unsettled, 0);
	TestEqual(TEXT("bakes failed"), Counts.Failed, 0);
	TestEqual(TEXT("bakes built or skipped"), Counts.Built + Counts.Skipped, Pages.Num());
	TestTrue(FString::Printf(TEXT("bakes built (%d of %d pages)"), Counts.Built, Pages.Num()), Counts.Built > 0);
	TestEqual(TEXT("meshes held, one a page built"), Counts.Meshes, Counts.Built);
	TestEqual(TEXT("far views drawn, one a page built"), Counts.Drawn, Counts.Built);
	TestTrue(FString::Printf(TEXT("video memory the meshes keep (%.2f MiB)"), double(Counts.ResidentBytes) / (1024.0 * 1024.0)), Counts.ResidentBytes > 0);
	TestEqual(TEXT("the pages' own components left"), CSCityFarViewTests_Named<UCSGpuInstancedMeshComponent>(Network, TEXT("BuildingTile_P")).Num(), 0);
	TestEqual(TEXT("far view components on the content"), CSCityFarViewTests_Named<UStaticMeshComponent>(Network, TEXT("FarView_P")).Num(), Counts.Built);

	for (const FIntPoint& Key : Pages)
	{
		const FString Case = FString::Printf(TEXT("page (%d, %d)"), Key.X, Key.Y);
		UStaticMesh* Mesh = View->MeshOf(Key);
		UStaticMeshComponent* Component = View->ComponentOf(Key);
		if (!Mesh)
		{
			AddInfo(Case + TEXT(": no far mesh (its bake skipped: nothing drawn)"));
			TestNull(Case + TEXT(": a far view component with no mesh"), Component);
			continue;
		}
		if (!TestNotNull(Case + TEXT(": far view component"), Component)) continue;
		TestTrue(Case + TEXT(": the mesh in the transient package"), Mesh->GetPackage() == GetTransientPackage());
		TestTrue(Case + TEXT(": the mesh has Nanite data"), Mesh->HasValidNaniteData());
		const FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
		const Nanite::FResources* Nanite = RenderData ? RenderData->NaniteResourcesPtr.Get() : nullptr;
		TestTrue(Case + TEXT(": Nanite kept triangles"), Nanite && Nanite->NumInputTriangles > 0);
		TestTrue(Case + TEXT(": the component registered"), Component->IsRegistered());
		TestTrue(Case + TEXT(": the component of the network's content"), Component->GetOwner() == Network->GetContent());
		TestTrue(Case + TEXT(": the component transient, not duplicated, not exported"), Component->HasAllFlags(RF_Transient | RF_DuplicateTransient | RF_TextExportTransient));
		TestEqual(Case + TEXT(": the component's collision"), int32(Component->GetCollisionEnabled()), int32(ECollisionEnabled::NoCollision));
		TestTrue(Case + TEXT(": the component draws the far mesh"), Component->GetStaticMesh() == Mesh);
		const FCSCityFarViewTests_Place* Place = Places.Find(Key);
		if (!TestNotNull(Case + TEXT(": where the page stood"), Place)) continue;
		const FVector At = Component->GetComponentLocation();
		TestTrue(FString::Printf(TEXT("%s: at the page's origin (%s against %s)"), *Case, *At.ToString(), *Place->Origin.ToString()), At.Equals(Place->Origin, 0.01));
		TestTrue(Case + TEXT(": unturned, unscaled"), Component->GetComponentQuat().Equals(FQuat::Identity, 1e-6) && Component->GetComponentScale().Equals(FVector::OneVector, 1e-6));
		const FBox Far = Mesh->GetBoundingBox().TransformBy(Component->GetComponentTransform());
		const FBox Within = Place->Box.ExpandBy(100.0);
		TestTrue(FString::Printf(TEXT("%s: the far mesh (%s) within what the page drew (%s)"), *Case, *Far.ToString(), *Place->Box.ToString()), Far.IsValid && Place->Box.IsValid && Within.IsInside(Far));
	}
	return true;
}

// Every page unloaded and its far view built, then swapped in again (no view): as each page lands its far view's component goes and its mesh
// stays (design U2); the pages' GPU instance data bit for bit what it was. Unloaded again: every page built drawn at once with the mesh it
// kept, no bake started.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFarViewSwapInTest, "PCGPlugins.CSRoadNet.City.FarViewSwapIn",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFarViewSwapInTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	FCSCityFarViewTests_CVars CVars;
	if (!CSCityFarViewTests_Set(*this, CVars, true)) return false;
	ACSRoadNetworkActor* Network = CSCityFarViewTests_Make(*this);
	if (!Network) return false;
	ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(Network->GetWorld(), nullptr); };
	TArray<FIntPoint> Pages;
	FCSCityFarViewTests_Drawn Before;
	if (!CSCityFarViewTests_BuildAndUnload(*this, Network, Pages, nullptr, &Before)) return false;
	if (!CSCityFarViewTests_Baked(*this, TEXT("away"), Network)) return false;
	const CSCity::FFarView* View = CSCity::FFarView::Of(Network);
	if (!TestNotNull(TEXT("the network's far view"), View)) return false;
	const CSCity::FFarViewCounts Baked = View->Counts();
	const int32 Built = Baked.Meshes;
	TestTrue(FString::Printf(TEXT("away: far meshes (%d of %d pages)"), Built, Pages.Num()), Built > 0);
	TestEqual(TEXT("away: far views drawn"), Baked.Drawn, Built);
	TMap<FIntPoint, TWeakObjectPtr<UStaticMesh>> Meshes;
	for (const FIntPoint& Key : Pages) if (UStaticMesh* Mesh = View->MeshOf(Key)) Meshes.Add(Key, Mesh);
	const int32 SwappedBefore = Network->BuildingPagesSwappedIn;

	// No view: every page swaps in.
	CSCityFarViewTests_Look(Network, {});
	CSCityFarViewTests_Settled(*this, TEXT("back"), Network, true);
	CSCityFarViewTests_Landed(Network);
	const FCSCityFarViewTests_Pages Back = CSCityFarViewTests_Pages(Network);
	TestEqual(TEXT("back: pages drawn"), Back.Drawn.Num(), Pages.Num());
	TestEqual(TEXT("back: the pages swapped in, counted"), Network->BuildingPagesSwappedIn - SwappedBefore, Pages.Num());
	if (!TestTrue(TEXT("back: the far view still there"), CSCity::FFarView::Of(Network) == View)) return false;
	const CSCity::FFarViewCounts Landed = View->Counts();
	TestEqual(TEXT("back: far views drawn"), Landed.Drawn, 0);
	TestEqual(TEXT("back: far view components taken away as their pages landed"), Landed.Landings - Baked.Landings, Built);
	TestEqual(TEXT("back: far view components on the content"), CSCityFarViewTests_Named<UStaticMeshComponent>(Network, TEXT("FarView_P")).Num(), 0);
	TestEqual(TEXT("back: meshes kept"), Landed.Meshes, Built);
	int32 Kept = 0;
	for (const TPair<FIntPoint, TWeakObjectPtr<UStaticMesh>>& Pair : Meshes) Kept += Pair.Value.IsValid() && View->MeshOf(Pair.Key) == Pair.Value.Get() ? 1 : 0;
	TestEqual(TEXT("back: each page's mesh the one built"), Kept, Built);
	TestTrue(TEXT("back: the pages' own components"), CSCityFarViewTests_Named<UCSGpuInstancedMeshComponent>(Network, TEXT("BuildingTile_P")).Num() > 0);
	CSCityFarViewTests_TestSame(*this, TEXT("back: every family's instances as before"), CSCityFarViewTests_Read(Network), Before);

	// Unloaded again: drawn at once from the meshes kept.
	CSCityFarViewTests_Look(Network, { FVector2D(1.0e7, 1.0e7) });
	CSCityFarViewTests_Settled(*this, TEXT("away again"), Network, true);
	const CSCity::FFarViewCounts Again = View->Counts();
	TestEqual(TEXT("away again: far views drawn"), Again.Drawn, Built);
	TestEqual(TEXT("away again: drawn at once with their version's mesh"), Again.DrawnAtOnce - Landed.DrawnAtOnce, Built);
	TestEqual(TEXT("away again: drawn with an older mesh"), Again.DrawnStale - Landed.DrawnStale, 0);
	TestEqual(TEXT("away again: bakes started"), Again.Started - Landed.Started, 0);
	TestEqual(TEXT("away again: bakes on their way"), Again.Baking, 0);
	int32 Same = 0;
	for (const TPair<FIntPoint, TWeakObjectPtr<UStaticMesh>>& Pair : Meshes)
	{
		const UStaticMeshComponent* Component = View->ComponentOf(Pair.Key);
		Same += Component && Pair.Value.IsValid() && Component->GetStaticMesh() == Pair.Value.Get() ? 1 : 0;
	}
	TestEqual(TEXT("away again: each page drawn with the mesh it kept"), Same, Built);
	return true;
}

// The far view off (CSCity.FarView 0, the default) changes nothing: in one map with it off and one with it on, built, unloaded (with it on, its
// far views built) and swapped in alike, the pages' components, their GPU instance data and the residency's counts are the same, and in each
// the pages come back as built; with it off no far view is made and the content has no far view component. Then, the pages unloaded again
// with it on, switching it off takes everything away at the next tick: the network's far view goes, with every component it drew, and the
// pages stay unloaded.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFarViewOffTest, "PCGPlugins.CSRoadNet.City.FarViewOff",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFarViewOffTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	struct FRun
	{
		FCSCityFarViewTests_Drawn Drawn;
		FCSCityFarViewTests_Drawn Back;
		int32 Pages = 0;
		int32 Components = 0;
		int32 Unloaded = 0;
		int32 SwappedIn = 0;
		int32 Resident = 0;
	};
	FRun Runs[2];
	for (int32 Index = 0; Index < 2; Index++)
	{
		const bool bFarView = Index == 1;
		const FString Case = bFarView ? TEXT("on") : TEXT("off");
		FCSCityFarViewTests_CVars CVars;
		if (!CSCityFarViewTests_Set(*this, CVars, bFarView)) return false;
		ACSRoadNetworkActor* Network = CSCityFarViewTests_Make(*this);
		if (!Network) return false;
		ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(Network->GetWorld(), nullptr); };
		FRun& Run = Runs[Index];
		const int32 UnloadedBefore = Network->BuildingPagesUnloaded;
		const int32 SwappedBefore = Network->BuildingPagesSwappedIn;
		TArray<FIntPoint> Pages;
		if (!CSCityFarViewTests_BuildAndUnload(*this, Network, Pages, nullptr, &Run.Drawn)) return false;
		int32 Built = 0;
		if (bFarView)
		{
			if (!CSCityFarViewTests_Baked(*this, Case, Network)) return false;
			const CSCity::FFarView* View = CSCity::FFarView::Of(Network);
			if (!TestNotNull(Case + TEXT(": the network's far view"), View)) return false;
			Built = View->Counts().Built;
			TestTrue(FString::Printf(TEXT("%s: far meshes (%d of %d pages)"), *Case, Built, Pages.Num()), Built > 0);
			TestEqual(Case + TEXT(": far views drawn"), CSCityFarViewTests_Named<UStaticMeshComponent>(Network, TEXT("FarView_P")).Num(), Built);
		}
		else
		{
			TestNull(Case + TEXT(": the network's far view"), CSCity::FFarView::Of(Network));
			TestEqual(Case + TEXT(": far view components on the content"), CSCityFarViewTests_Named<UStaticMeshComponent>(Network, TEXT("FarView_P")).Num(), 0);
		}
		CSCityFarViewTests_Look(Network, {});
		CSCityFarViewTests_Settled(*this, Case + TEXT(": back"), Network, true);
		CSCityFarViewTests_Landed(Network);
		Run.Back = CSCityFarViewTests_Read(Network);
		Run.Pages = Pages.Num();
		Run.Components = CSCityFarViewTests_Named<UCSGpuInstancedMeshComponent>(Network, TEXT("BuildingTile_P")).Num();
		Run.Unloaded = Network->BuildingPagesUnloaded - UnloadedBefore;
		Run.SwappedIn = Network->BuildingPagesSwappedIn - SwappedBefore;
		Run.Resident = Network->NumResidentBuildingPages;
		CSCityFarViewTests_TestSame(*this, Case + TEXT(": back, every family's instances as built"), Run.Back, Run.Drawn);
		TestEqual(Case + TEXT(": far view components on the content, back"), CSCityFarViewTests_Named<UStaticMeshComponent>(Network, TEXT("FarView_P")).Num(), 0);
		if (!bFarView)
		{
			TestNull(Case + TEXT(": the network's far view, back"), CSCity::FFarView::Of(Network));
			continue;
		}

		// With it on: unloaded again (drawn at once from the meshes kept), then switched off.
		CSCityFarViewTests_Look(Network, { FVector2D(1.0e7, 1.0e7) });
		CSCityFarViewTests_Settled(*this, TEXT("on: away again"), Network, true);
		TArray<TWeakObjectPtr<UStaticMeshComponent>> Drawn;
		for (UStaticMeshComponent* Component : CSCityFarViewTests_Named<UStaticMeshComponent>(Network, TEXT("FarView_P"))) Drawn.Add(Component);
		TestEqual(TEXT("on: away again: far views drawn"), Drawn.Num(), Built);
		const int32 UnloadedNow = CSCityFarViewTests_Pages(Network).Unloaded.Num();
		TestTrue(TEXT("on: switched off"), CVars.Set(TEXT("CSCity.FarView"), TEXT("0")));
		CSCityFarViewTests_Tick(Network);
		TestNull(TEXT("off now: the network's far view"), CSCity::FFarView::Of(Network));
		int32 Alive = 0;
		for (const TWeakObjectPtr<UStaticMeshComponent>& Component : Drawn) Alive += Component.IsValid() ? 1 : 0;
		TestEqual(TEXT("off now: far view components not destroyed"), Alive, 0);
		TestEqual(TEXT("off now: far view components on the content"), CSCityFarViewTests_Named<UStaticMeshComponent>(Network, TEXT("FarView_P")).Num(), 0);
		TestEqual(TEXT("off now: pages unloaded, as they were"), CSCityFarViewTests_Pages(Network).Unloaded.Num(), UnloadedNow);
	}
	const FRun& Off = Runs[0];
	const FRun& With = Runs[1];
	TestEqual(TEXT("pages"), With.Pages, Off.Pages);
	TestEqual(TEXT("the pages' components, back"), With.Components, Off.Components);
	TestEqual(TEXT("pages unloaded, counted"), With.Unloaded, Off.Unloaded);
	TestEqual(TEXT("pages swapped in, counted"), With.SwappedIn, Off.SwappedIn);
	TestEqual(TEXT("pages resident, counted"), With.Resident, Off.Resident);
	CSCityFarViewTests_TestSame(*this, TEXT("built: every family's instances, on against off"), With.Drawn, Off.Drawn);
	CSCityFarViewTests_TestSame(*this, TEXT("back: every family's instances, on against off"), With.Back, Off.Back);
	return true;
}

// N3: pages wait, drawn, for their far view before they unload (CSCity.FarViewWaitPages 3). The view 100 km off with the bakes held (none may
// begin its description: CSCity.FarViewFreeMemory past any machine's): three pages wait, drawn by their own components with no far view, the
// others unload at once, a bake started for every page (one that draws nothing ends at once). Edited as they wait (another fallback, then the
// one before), each waiting page's bake starts again from its rows, once an edit, the others' left as they are. The bakes let go: each page
// waiting unloads the tick its far view is placed, never drawn twice nor not at all; no visit. Swapped in and unloaded again with another
// fallback: three wait again with no far view, the others draw their older ones meanwhile; short of video memory (MinFreeVideoMemory past the
// card's), the three unload at once with their older far views, each replaced in place as its new one is built.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFarViewWaitTest, "PCGPlugins.CSRoadNet.City.FarViewWait",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFarViewWaitTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	constexpr int32 Wait = 3;
	FCSCityFarViewTests_CVars CVars;
	if (!CSCityFarViewTests_Set(*this, CVars, true)) return false;
	if (!TestTrue(TEXT("three pages wait at most"), CVars.Set(TEXT("CSCity.FarViewWaitPages"), FString::FromInt(Wait)))) return false;
	ACSRoadNetworkActor* Network = CSCityFarViewTests_Make(*this);
	if (!Network) return false;
	ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(Network->GetWorld(), nullptr); };
	const TArray<FVector2D> Away = { FVector2D(1.0e7, 1.0e7) };

	CSCityFarViewTests_Look(Network, {});
	Network->Rebuild();
	Network->FinishWrites();
	CSCityFarViewTests_Settled(*this, TEXT("drawn"), Network, false);
	TestEqual(TEXT("drawn: error"), Network->LastError, FString());
	const TArray<FIntPoint> Pages = CSCityFarViewTests_Pages(Network).Drawn;
	const int32 Num = Pages.Num();
	if (!TestTrue(FString::Printf(TEXT("drawn: pages (%d), more than wait"), Num), Num > Wait)) return false;

	// Away, the bakes held: three pages wait, the others unload at once.
	TestTrue(TEXT("bakes held"), CVars.Set(TEXT("CSCity.FarViewFreeMemory"), TEXT("100000")));
	CSCityFarViewTests_Look(Network, Away);
	CSCityFarViewTests_Settled(*this, TEXT("away"), Network, true);
	const CSCity::FFarView* View = CSCity::FFarView::Of(Network);
	if (!TestNotNull(TEXT("the network's far view"), View)) return false;
	// Their copies landed (and culled), held from their descriptions.
	CSCityFarViewTests_TickUntil(Network, [View]() { return View->Counts().MemoryWaits > 0; });
	const CSCity::FFarViewCounts Held = View->Counts();
	int32 AtOnce = 0;
	for (const FIntPoint& Key : Pages) AtOnce += CSCityFarViewTests_CurrentEmpty(Network, *View, Key) ? 1 : 0;
	const TArray<FIntPoint> Waiting = View->WaitingKeys();
	TestEqual(TEXT("away: pages waiting"), Held.Waiting, Wait);
	TestEqual(TEXT("away: pages that waited"), Held.Waits, Wait);
	TestTrue(FString::Printf(TEXT("away: the others unloaded at once (%d refused a wait, %d drew nothing)"), Held.WaitsRefused, AtOnce),
		Held.Waits + Held.WaitsRefused <= Num && Held.Waits + Held.WaitsRefused + AtOnce >= Num);
	TestEqual(TEXT("away: bakes started, one a page"), Held.Started, Num);
	TestEqual(TEXT("away: bakes on their way (none for a page that draws nothing)"), Held.Baking, Num - AtOnce);
	TestTrue(TEXT("away: the bakes held"), Held.MemoryWaits > 0);
	TestEqual(TEXT("away: far views drawn"), Held.Drawn, 0);
	TestTrue(TEXT("away: the pages drawn are those waiting"), CSCityFarViewTests_Pages(Network).Drawn == Waiting);
	for (const FIntPoint& Key : Waiting)
	{
		const FString Case = FString::Printf(TEXT("away: page (%d, %d), waiting"), Key.X, Key.Y);
		const CSCity::FFacadePage* Page = Network->BuildingPageForTest(Key);
		TestTrue(Case + TEXT(", drawn by its own components"), Page && CSCity::FacadePageComponents(*Page).Num() > 0);
		TestNull(Case + TEXT(", no far view drawn"), View->ComponentOf(Key));
	}

	// Edited as they wait: another fallback (every page's version another), then the one before.
	const TCHAR* Fallbacks[] = { TEXT("2048"), TEXT("4096") };
	for (int32 Edit = 0; Edit < int32(UE_ARRAY_COUNT(Fallbacks)); Edit++)
	{
		const FString Case = FString::Printf(TEXT("edit %d (fallback %s)"), Edit + 1, Fallbacks[Edit]);
		TestTrue(Case, CVars.Set(TEXT("CSCity.FarViewFallbackTris"), Fallbacks[Edit]));
		for (int32 Frame = 0; Frame < 100 && View->Counts().Rebakes < Wait * (Edit + 1); Frame++) CSCityFarViewTests_Tick(Network);
		TestEqual(Case + TEXT(": bakes started again, one a page waiting"), View->Counts().Rebakes, Wait * (Edit + 1));
	}
	for (int32 Frame = 0; Frame < 10; Frame++) CSCityFarViewTests_Tick(Network);
	const CSCity::FFarViewCounts Edited = View->Counts();
	TestEqual(TEXT("edited: bakes started again, no more"), Edited.Rebakes, 2 * Wait);
	TestEqual(TEXT("edited: bakes started"), Edited.Started, Num + 2 * Wait);
	TestEqual(TEXT("edited: bakes made void"), Edited.MadeVoid - Held.MadeVoid, 2 * Wait);
	TestEqual(TEXT("edited: bakes on their way"), Edited.Baking, Num - AtOnce);
	TestTrue(TEXT("edited: the same pages waiting"), View->WaitingKeys() == Waiting);
	TestEqual(TEXT("edited: far views drawn"), Edited.Drawn, 0);
	TestEqual(TEXT("edited: visits (pages waiting)"), Edited.Visits, 0);

	// The bakes let go: each page waiting unloads the tick its far view is placed.
	TestTrue(TEXT("bakes let go"), CVars.Set(TEXT("CSCity.FarViewFreeMemory"), TEXT("0")));
	FCSCityFarViewTests_Watch Watch;
	Watch.Keys = Waiting;
	if (!CSCityFarViewTests_Finish(*this, TEXT("let go"), Network, [&]() { CSCityFarViewTests_See(Network, Watch); })) return false;
	const CSCity::FFarViewCounts Done = View->Counts();
	TestEqual(TEXT("let go: pages waiting"), Done.Waiting, 0);
	TestEqual(TEXT("let go: pages that waited"), Done.Waits, Wait);
	TestEqual(TEXT("let go: pages unloaded with their far view placed"), Done.WaitsDone, Wait);
	TestEqual(TEXT("let go: pages unloaded without it"), Done.WaitsCut, 0);
	TestEqual(TEXT("let go: pages that stayed"), Done.WaitsStopped, 0);
	TestEqual(TEXT("let go: bakes started"), Done.Started, Num + 2 * Wait);
	TestEqual(TEXT("let go: bakes failed"), Done.Failed, 0);
	TestEqual(TEXT("let go: visits"), Done.Visits, 0);
	TestEqual(TEXT("let go: ticks a page waiting was drawn twice (its components and its far view)"), Watch.Both, 0);
	TestEqual(TEXT("let go: ticks a page waiting was not drawn at all"), Watch.Neither, 0);
	const FCSCityFarViewTests_Pages Gone = CSCityFarViewTests_Pages(Network);
	TestTrue(TEXT("let go: every page unloaded"), Gone.Drawn.Num() == 0 && Gone.Unloaded == Pages);
	int32 Parts = 0;
	for (const FIntPoint& Key : Pages) Parts += View->PartsOf(Key).Num();
	TestEqual(TEXT("let go: far views drawn, a part each"), Done.Drawn, Parts);

	// Swapped in (their meshes kept), then unloaded with another fallback, the bakes held: three wait again, the others draw their older far views.
	CSCityFarViewTests_Look(Network, {});
	CSCityFarViewTests_Settled(*this, TEXT("back"), Network, true);
	CSCityFarViewTests_Landed(Network);
	TMap<FIntPoint, TWeakObjectPtr<UStaticMesh>> Older;
	for (const FIntPoint& Key : Pages) if (UStaticMesh* Mesh = View->MeshOf(Key)) Older.Add(Key, Mesh);
	const CSCity::FFarViewCounts Back = View->Counts();
	TestEqual(TEXT("back: far views drawn"), Back.Drawn, 0);
	TestTrue(TEXT("another fallback"), CVars.Set(TEXT("CSCity.FarViewFallbackTris"), TEXT("2048")));
	TestTrue(TEXT("bakes held again"), CVars.Set(TEXT("CSCity.FarViewFreeMemory"), TEXT("100000")));
	CSCityFarViewTests_Look(Network, Away);
	CSCityFarViewTests_Settled(*this, TEXT("away again"), Network, true);
	CSCityFarViewTests_TickUntil(Network, [View, &Back]() { return View->Counts().MemoryWaits > Back.MemoryWaits; });
	const CSCity::FFarViewCounts Again = View->Counts();
	const TArray<FIntPoint> WaitingAgain = View->WaitingKeys();
	int32 WaitingOlder = 0;
	for (const FIntPoint& Key : WaitingAgain) WaitingOlder += Older.Contains(Key) ? 1 : 0;
	TestEqual(TEXT("away again: pages waiting"), Again.Waiting, Wait);
	TestEqual(TEXT("away again: pages that waited"), Again.Waits - Back.Waits, Wait);
	TestEqual(TEXT("away again: pages drawn with an older far view meanwhile, those not waiting"), Again.DrawnStale - Back.DrawnStale, Older.Num() - WaitingOlder);
	TestTrue(TEXT("away again: the bakes held"), Again.MemoryWaits > Back.MemoryWaits);
	TestTrue(TEXT("away again: the pages drawn are those waiting"), CSCityFarViewTests_Pages(Network).Drawn == WaitingAgain);
	for (const FIntPoint& Key : WaitingAgain) TestNull(FString::Printf(TEXT("away again: page (%d, %d), waiting, its older far view not drawn"), Key.X, Key.Y), View->ComponentOf(Key));

	// Short of video memory: the pages waiting unload at once, with their older far views.
	Network->MinFreeVideoMemory = 1 << 30;
	CSCityFarViewTests_Tick(Network);
	const bool bMeasured = Network->FreeVideoMemoryMiB >= 0.0f;
	Network->MinFreeVideoMemory = 0;
	const CSCity::FFarViewCounts Cut = View->Counts();
	if (!bMeasured) AddInfo(TEXT("short of video memory: the card's free memory is not measured here (skipped)"));
	else
	{
		TestEqual(TEXT("short: pages unloaded without their far view"), Cut.WaitsCut - Again.WaitsCut, Wait);
		TestEqual(TEXT("short: pages waiting"), Cut.Waiting, 0);
		TestTrue(TEXT("short: no landed bake began its description"), Cut.VideoMemoryWaits > Again.VideoMemoryWaits);
		TestEqual(TEXT("short: their older far views drawn"), Cut.DrawnStale - Again.DrawnStale, WaitingOlder);
		for (const FIntPoint& Key : WaitingAgain)
		{
			const FString Case = FString::Printf(TEXT("short: page (%d, %d)"), Key.X, Key.Y);
			TestNull(Case + TEXT(", unloaded"), Network->BuildingPageForTest(Key));
			const TWeakObjectPtr<UStaticMesh>* Mesh = Older.Find(Key);
			const UStaticMeshComponent* Component = View->ComponentOf(Key);
			if (Mesh) TestTrue(Case + TEXT(", drawn with its older far view"), Component && Mesh->IsValid() && Component->GetStaticMesh() == Mesh->Get());
		}
	}

	// The bakes let go: each page's new far view in the place of its older one.
	TestTrue(TEXT("bakes let go again"), CVars.Set(TEXT("CSCity.FarViewFreeMemory"), TEXT("0")));
	FCSCityFarViewTests_Watch WatchAgain;
	for (const FIntPoint& Key : WaitingAgain) if (Older.Contains(Key)) WatchAgain.Keys.Add(Key);
	if (!CSCityFarViewTests_Finish(*this, TEXT("let go again"), Network, [&]() { CSCityFarViewTests_See(Network, WatchAgain); })) return false;
	const CSCity::FFarViewCounts End = View->Counts();
	TestEqual(TEXT("let go again: pages waiting"), End.Waiting, 0);
	TestEqual(TEXT("let go again: the pages that waited unloaded, with their far view placed or short of video memory"), (End.WaitsDone - Back.WaitsDone) + (End.WaitsCut - Back.WaitsCut), Wait);
	TestEqual(TEXT("let go again: bakes started, one a page"), End.Started - Back.Started, Num);
	TestEqual(TEXT("let go again: bakes failed"), End.Failed, 0);
	TestEqual(TEXT("let go again: visits"), End.Visits, 0);
	TestEqual(TEXT("let go again: ticks a page that waited was drawn twice"), WatchAgain.Both, 0);
	TestEqual(TEXT("let go again: ticks a page that waited was not drawn at all"), WatchAgain.Neither, 0);
	TestTrue(TEXT("let go again: every page unloaded"), CSCityFarViewTests_Pages(Network).Drawn.Num() == 0);
	return true;
}

// N4: built with the view 100 km off and the far view off (no page written: each unloaded as it is first decided on), then the far view on:
// every page visited, the nearest first, one at a time, written hidden (no component of it visible or with a scene proxy, any tick), its bake
// started as it lands and the page unloaded again; none counted as a swap-in or an unload, no blocking flush; every page's far view of what
// it is, drawn. Then another fallback (every far view older): the pages visited again; the view come down on the first one visited turns its
// visit into a swap-in (its components shown, its older far view drawn until it lands); the other visits' pages hidden as ever.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFarViewVisitTest, "PCGPlugins.CSRoadNet.City.FarViewVisit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFarViewVisitTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	FCSCityFarViewTests_CVars CVars;
	if (!CSCityFarViewTests_Set(*this, CVars, false)) return false;
	ACSRoadNetworkActor* Network = CSCityFarViewTests_Make(*this);
	if (!Network) return false;
	ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(Network->GetWorld(), nullptr); };
	const FVector2D Away(1.0e7, 1.0e7);

	// Built with the view far off: no page written.
	CSCityFarViewTests_Look(Network, { Away });
	Network->Rebuild();
	Network->FinishWrites();
	CSCityFarViewTests_Settled(*this, TEXT("built"), Network, false);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const FCSCityFarViewTests_Pages Built = CSCityFarViewTests_Pages(Network);
	const TArray<FIntPoint> Pages = Built.Unloaded;
	if (!TestTrue(FString::Printf(TEXT("built: pages (%d), none written"), Pages.Num()), Pages.Num() > 2 && Built.Drawn.Num() == 0)) return false;
	TestEqual(TEXT("built: the pages' components"), CSCityFarViewTests_ShownNow(Network).Components, 0);

	// The far view on: every page visited.
	if (!TestTrue(TEXT("far view on"), CVars.Set(TEXT("CSCity.FarView"), TEXT("1")))) return false;
	const int32 SwappedBefore = Network->BuildingPagesSwappedIn;
	const int32 UnloadedBefore = Network->BuildingPagesUnloaded;
	const int64 FlushesBefore = UCSMesh::GetBlockingFlushCount();
	int32 Shown = 0;
	int32 Most = 0;
	TArray<FIntPoint> Order;
	auto Each = [&]()
	{
		const FCSCityFarViewTests_Shown Now = CSCityFarViewTests_ShownNow(Network);
		Most = FMath::Max(Most, Now.Components);
		Shown += Now.None() ? 0 : 1;
		FIntPoint Page;
		if (Network->FarVisitForTest(&Page) && (Order.Num() == 0 || Order.Last() != Page)) Order.Add(Page);
	};
	if (!CSCityFarViewTests_Finish(*this, TEXT("visited"), Network, Each)) return false;
	const CSCity::FFarView* View = CSCity::FFarView::Of(Network);
	if (!TestNotNull(TEXT("the network's far view"), View)) return false;
	const CSCity::FFarViewCounts Visited = View->Counts();
	TestEqual(TEXT("visited: ticks a visit's page was drawn (a component visible, or with a scene proxy)"), Shown, 0);
	TestTrue(FString::Printf(TEXT("visited: the visits' pages had components (at most %d at once)"), Most), Most > 0);
	TestEqual(TEXT("visited: visits, one a page"), Visited.Visits, Pages.Num());
	TestEqual(TEXT("visited: visits landed, their bakes started"), Visited.VisitsBaked, Pages.Num());
	TestEqual(TEXT("visited: visits turned into swap-ins"), Visited.VisitsTurned, 0);
	TestEqual(TEXT("visited: visits given up"), Visited.VisitsDropped, 0);
	TestEqual(TEXT("visited: pages unloaded, as the far view saw them"), Visited.Unloads, 0);
	TestEqual(TEXT("visited: bakes started, one a visit"), Visited.Started, Pages.Num());
	TestEqual(TEXT("visited: bakes built or skipped"), Visited.Built + Visited.Skipped, Pages.Num());
	TestTrue(FString::Printf(TEXT("visited: bakes built (%d)"), Visited.Built), Visited.Built > 0);
	TestEqual(TEXT("visited: bakes failed"), Visited.Failed, 0);
	TestEqual(TEXT("visited: the visits seen"), Order.Num(), Visited.Visits);
	int32 Nearer = 0;
	for (int32 Index = 1; Index < Order.Num(); Index++) Nearer += CSCityFarViewTests_Distance(Network, Order[Index], Away) < CSCityFarViewTests_Distance(Network, Order[Index - 1], Away) - 1.0 ? 1 : 0;
	TestEqual(TEXT("visited: visits nearer than the one before (the nearest go first)"), Nearer, 0);
	TestEqual(TEXT("visited: pages swapped in, counted"), Network->BuildingPagesSwappedIn - SwappedBefore, 0);
	TestEqual(TEXT("visited: pages unloaded, counted"), Network->BuildingPagesUnloaded - UnloadedBefore, 0);
	TestEqual(TEXT("visited: blocking flushes"), UCSMesh::GetBlockingFlushCount() - FlushesBefore, int64(0));
	const FCSCityFarViewTests_Pages After = CSCityFarViewTests_Pages(Network);
	TestTrue(TEXT("visited: every page unloaded again"), After.Drawn.Num() == 0 && After.Unloaded == Pages);
	TestEqual(TEXT("visited: the pages' components left"), CSCityFarViewTests_ShownNow(Network).Components, 0);
	int32 Parts = 0;
	for (const FIntPoint& Key : Pages) Parts += View->PartsOf(Key).Num();
	TestEqual(TEXT("visited: far views drawn, a part each"), Visited.Drawn, Parts);

	// Another fallback: every far view older, each page visited again; the view come down on the first one visited with a far view to draw.
	if (!TestTrue(TEXT("another fallback"), CVars.Set(TEXT("CSCity.FarViewFallbackTris"), TEXT("2048")))) return false;
	FIntPoint First = FIntPoint::ZeroValue;
	bool bVisit = false;
	const double Start = FPlatformTime::Seconds();
	while (!bVisit && FPlatformTime::Seconds() - Start < 30.0)
	{
		CSCityFarViewTests_Tick(Network);
		bVisit = Network->FarVisitForTest(&First) && View->PartsOf(First).Num() > 0;
	}
	if (!TestTrue(TEXT("again: a page with a far view visited"), bVisit)) return false;
	const CSCity::FFarViewCounts Again = View->Counts();
	const CSCity::FFacadePage* Page = Network->BuildingPageForTest(First);
	if (!TestNotNull(TEXT("again: the visit's page"), Page)) return false;
	TestTrue(TEXT("again: the visit's page hidden"), CSCity::FacadePageHidden(*Page));
	TestTrue(TEXT("again: the visit's page not drawn"), CSCityFarViewTests_ShownOf(*Page).None());
	UStaticMeshComponent* OlderComponent = View->ComponentOf(First);
	TestNotNull(TEXT("again: its older far view drawn meanwhile"), OlderComponent);
	const int32 SwappedAt = Network->BuildingPagesSwappedIn;
	CSCityFarViewTests_Look(Network, { CSCityFarViewTests_Box(Network, First).GetCenter() });
	CSCityFarViewTests_Tick(Network);
	TestEqual(TEXT("turned: visits turned into swap-ins"), View->Counts().VisitsTurned - Again.VisitsTurned, 1);
	const CSCity::FFacadePage* Turned = Network->BuildingPageForTest(First);
	TestTrue(TEXT("turned: the page drawn, no longer hidden"), Turned && !CSCity::FacadePageHidden(*Turned));
	TestTrue(TEXT("turned: counted a swap-in"), Network->BuildingPagesSwappedIn - SwappedAt >= 1);
	if (OlderComponent) TestTrue(TEXT("turned: its older far view drawn until it lands"), View->ComponentOf(First) == OlderComponent);
	int32 ShownVisits = 0;
	auto Hidden = [&]()
	{
		FIntPoint Visit;
		if (!Network->FarVisitForTest(&Visit)) return;
		const CSCity::FFacadePage* Of = Network->BuildingPageForTest(Visit);
		ShownVisits += Of && !CSCityFarViewTests_ShownOf(*Of).None() ? 1 : 0;
	};
	if (!CSCityFarViewTests_Finish(*this, TEXT("again"), Network, Hidden)) return false;
	const CSCity::FFarViewCounts End = View->Counts();
	TestEqual(TEXT("again: ticks a visit's page was drawn"), ShownVisits, 0);
	TestEqual(TEXT("again: visits turned into swap-ins"), End.VisitsTurned, 1);
	TestEqual(TEXT("again: visits given up"), End.VisitsDropped, 0);
	TestEqual(TEXT("again: every visit landed and baked, or turned"), End.VisitsBaked + End.VisitsTurned + End.VisitsDropped, End.Visits);
	TestTrue(FString::Printf(TEXT("again: pages visited again (%d)"), End.Visits - Visited.Visits), End.Visits > Visited.Visits);
	TestNull(TEXT("again: the page turned, landed: its far view taken away"), View->ComponentOf(First));
	const CSCity::FFacadePage* Landed = Network->BuildingPageForTest(First);
	TestTrue(TEXT("again: the page turned, landed: its components drawn"), Landed && CSCityFarViewTests_ShownOf(*Landed).All());
	const FCSCityFarViewTests_Pages Near = CSCityFarViewTests_Pages(Network);
	TestTrue(FString::Printf(TEXT("again: pages drawn about the view (%d), the others unloaded (%d)"), Near.Drawn.Num(), Near.Unloaded.Num()), Near.Drawn.Contains(First) && Near.Unloaded.Num() > 0);
	return true;
}

// N4: pages edited while unloaded: an alley taken away and the page that draws the most painted 6 storeys high, the network built again with
// every page unloaded. Each page drawn by its far view keeps its far view's component every tick (a page edited, until its visit's bake is
// built and drawn in it: the same component, a new mesh); the pages not changed keep theirs as they were; a page new is visited too, and a page
// gone takes its far view with it. The visits write their pages hidden (none drawn a tick); no page swaps in or unloads meanwhile.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFarViewStaleTest, "PCGPlugins.CSRoadNet.City.FarViewStale",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFarViewStaleTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	FCSCityFarViewTests_CVars CVars;
	if (!CSCityFarViewTests_Set(*this, CVars, true)) return false;
	ACSCityAlleyRegion* Region = nullptr;
	ACSCityFieldActor* Field = nullptr;
	ACSRoadNetworkActor* Network = CSCityFarViewTests_Make(*this, &Region, &Field);
	if (!Network || !Region || !Field) return false;
	ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(Network->GetWorld(), nullptr); };
	TArray<FIntPoint> Pages;
	FCSCityFarViewTests_Drawn Drawn;
	if (!CSCityFarViewTests_BuildAndUnload(*this, Network, Pages, nullptr, &Drawn)) return false;
	const CSCity::FFarView* View = CSCity::FFarView::Of(Network);
	if (!TestNotNull(TEXT("the network's far view"), View)) return false;

	// Each page's version and far view as it is, and the page that draws the most.
	struct FWas
	{
		uint64 Version = 0;
		TWeakObjectPtr<UStaticMesh> Mesh;
		TWeakObjectPtr<UStaticMeshComponent> Component;
		bool bDrawn = false;
	};
	TMap<FIntPoint, FWas> Was;
	FIntPoint Painted = Pages[0];
	int64 Most = -1;
	for (const FIntPoint& Key : Pages)
	{
		FWas& One = Was.Add(Key);
		One.Version = Network->BuildingPageVersionForTest(Key);
		One.Mesh = View->MeshOf(Key);
		One.Component = View->ComponentOf(Key);
		One.bDrawn = One.Component.IsValid();
		const int64 Visible = CSCityFarViewTests_VisibleOf(Drawn, Key);
		if (Visible <= Most) continue;
		Most = Visible;
		Painted = Key;
	}
	const CSCity::FFarViewCounts Before = View->Counts();
	const int32 SwappedBefore = Network->BuildingPagesSwappedIn;
	const int32 UnloadedBefore = Network->BuildingPagesUnloaded;

	// The edits, every page unloaded.
	const int32 Alley = Region->Generated.Num() / 2;
	ACSRoadSplineActor* Gone = Region->Generated.IsValidIndex(Alley) ? Region->Generated[Alley].Get() : nullptr;
	if (!TestTrue(TEXT("the alley"), IsValid(Gone))) return false;
	Gone->Destroy();
	const FBox2D Box = CSCityFarViewTests_Box(Network, Painted);
	Field->SetBuildingStoreysInBox(Box.Min, Box.Max, 6);
	Field->EnsureCpuCopy();
	AddInfo(FString::Printf(TEXT("alley %d of %d taken away; page (%d, %d), drawing %lld instances, painted 6 storeys high"), Alley, Region->Generated.Num(), Painted.X, Painted.Y, Most));
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("edited: error"), Network->LastError, FString());

	// Every tick until each page's far view is of what it is: no visit's page drawn; each page drawn by its far view still by its component.
	int32 Shown = 0;
	int32 Replaced = 0;
	auto Each = [&]()
	{
		Shown += CSCityFarViewTests_ShownNow(Network).None() ? 0 : 1;
		const TSet<FIntPoint> Unloaded = Network->UnloadedBuildingPagesForTest();
		FIntPoint Visit;
		const bool bVisit = Network->FarVisitForTest(&Visit);
		for (const TPair<FIntPoint, FWas>& One : Was)
		{
			if (!One.Value.bDrawn || (!Unloaded.Contains(One.Key) && !(bVisit && Visit == One.Key))) continue;
			if (CSCityFarViewTests_CurrentEmpty(Network, *View, One.Key)) continue;
			Replaced += View->ComponentOf(One.Key) == One.Value.Component.Get() ? 0 : 1;
		}
	};
	if (!CSCityFarViewTests_Finish(*this, TEXT("edited"), Network, Each)) return false;
	const CSCity::FFarViewCounts After = View->Counts();
	const FCSCityFarViewTests_Pages Now = CSCityFarViewTests_Pages(Network);
	TArray<FIntPoint> Changed;
	TArray<FIntPoint> Same;
	TArray<FIntPoint> Left;
	TArray<FIntPoint> New;
	for (const TPair<FIntPoint, FWas>& One : Was)
	{
		if (!Now.Unloaded.Contains(One.Key)) Left.Add(One.Key);
		else if (Network->BuildingPageVersionForTest(One.Key) != One.Value.Version) Changed.Add(One.Key);
		else Same.Add(One.Key);
	}
	for (const FIntPoint& Key : Now.Unloaded) if (!Was.Contains(Key)) New.Add(Key);
	AddInfo(FString::Printf(TEXT("edited: %d pages changed, %d the same, %d gone, %d new (page (%d, %d), painted, %s)"), Changed.Num(), Same.Num(), Left.Num(), New.Num(), Painted.X, Painted.Y,
		Changed.Contains(Painted) ? TEXT("changed") : TEXT("not changed")));
	TestTrue(TEXT("edited: pages changed"), Changed.Num() > 0);
	TestEqual(TEXT("edited: ticks a visit's page was drawn"), Shown, 0);
	TestEqual(TEXT("edited: ticks a page's far view component was taken away or another before its new one was built"), Replaced, 0);
	TestEqual(TEXT("edited: pages drawn"), Now.Drawn.Num(), 0);
	for (const FIntPoint& Key : Changed)
	{
		const FString Case = FString::Printf(TEXT("edited: page (%d, %d), changed"), Key.X, Key.Y);
		const FWas& One = Was.FindChecked(Key);
		if (View->PartsOf(Key).Num() == 0)
		{
			AddInfo(Case + TEXT(": draws nothing now"));
			continue;
		}
		TestTrue(Case + TEXT(": a new mesh"), View->MeshOf(Key) != nullptr && View->MeshOf(Key) != One.Mesh.Get());
		if (One.bDrawn) TestTrue(Case + TEXT(": drawn by the same component"), View->ComponentOf(Key) != nullptr && View->ComponentOf(Key) == One.Component.Get());
	}
	for (const FIntPoint& Key : Same)
	{
		const FString Case = FString::Printf(TEXT("edited: page (%d, %d), the same"), Key.X, Key.Y);
		const FWas& One = Was.FindChecked(Key);
		TestTrue(Case + TEXT(": its mesh as it was"), View->MeshOf(Key) == One.Mesh.Get());
		TestTrue(Case + TEXT(": its component as it was"), View->ComponentOf(Key) == One.Component.Get());
	}
	for (const FIntPoint& Key : Left)
	{
		const FString Case = FString::Printf(TEXT("edited: page (%d, %d), gone"), Key.X, Key.Y);
		TestFalse(Case + TEXT(": its far view's record"), View->Keys().Contains(Key));
		TestFalse(Case + TEXT(": its far view's component"), Was.FindChecked(Key).Component.IsValid());
	}
	const int32 Visits = After.Visits - Before.Visits;
	TestTrue(FString::Printf(TEXT("edited: visits (%d), one at least a page changed or new"), Visits), Visits >= Changed.Num() + New.Num());
	TestEqual(TEXT("edited: visits landed and baked, or given up (the page drawing nothing)"), (After.VisitsBaked - Before.VisitsBaked) + (After.VisitsDropped - Before.VisitsDropped), Visits);
	TestEqual(TEXT("edited: visits turned into swap-ins"), After.VisitsTurned - Before.VisitsTurned, 0);
	TestEqual(TEXT("edited: pages unloaded, as the far view saw them"), After.Unloads - Before.Unloads, 0);
	TestEqual(TEXT("edited: bakes failed"), After.Failed - Before.Failed, 0);
	TestEqual(TEXT("edited: pages swapped in, counted"), Network->BuildingPagesSwappedIn - SwappedBefore, 0);
	TestEqual(TEXT("edited: pages unloaded, counted"), Network->BuildingPagesUnloaded - UnloadedBefore, 0);
	return true;
}

// N5: the far views' video memory kept within CSCity.FarViewBudgetMB, over every far view (those of maps before, not collected yet, counted as
// they are). Every page unloaded with its far view built, the view 100 km off to the north east. The budget cut to the nearest three pages' far
// views and half the fourth's (or more, short of the four, for the page nearest the other way to fit alone): the others let go, the farthest
// first, the nearest three still drawn; a visit to the fourth refused, again and again. The view as far the other way: the pages nearest it
// visited, farther ones let go for them, until the nearest let go would not fit with every farther one let go; within the budget every tick. The budget back: every far view built again. The view among the pages: those
// near it swap in (their meshes kept), and the budget cut by what those keep and half the least of them: those meshes let go, nothing drawn.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFarViewBudgetTest, "PCGPlugins.CSRoadNet.City.FarViewBudget",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFarViewBudgetTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	FCSCityFarViewTests_CVars CVars;
	if (!CSCityFarViewTests_Set(*this, CVars, true)) return false;
	IConsoleVariable* BudgetMB = IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.FarViewBudgetMB"));
	if (!TestNotNull(TEXT("CSCity.FarViewBudgetMB"), BudgetMB)) return false;
	ACSRoadNetworkActor* Network = CSCityFarViewTests_Make(*this);
	if (!Network) return false;
	ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(Network->GetWorld(), nullptr); };
	const int64 Others = CSCity::FFarView::BudgetedBytes();
	AddInfo(FString::Printf(TEXT("the far views of maps before count %.3f MiB against the budget"), double(Others) / CSCityFarViewTests_MiB));
	// The budget a number of bytes (MiB, as the CVar takes it); what the far view takes it as.
	auto SetBudget = [this, &CVars, BudgetMB](int64 Target)
	{
		TestTrue(TEXT("budget set"), CVars.Set(TEXT("CSCity.FarViewBudgetMB"), FString::Printf(TEXT("%.6f"), double(Target) / CSCityFarViewTests_MiB)));
		return double(BudgetMB->GetFloat()) * CSCityFarViewTests_MiB;
	};
	const FVector2D North(1.0e7, 1.37e7);
	const FVector2D South(-1.0e7, -1.37e7);
	TArray<FIntPoint> Pages;
	if (!CSCityFarViewTests_BuildAndUnload(*this, Network, Pages, nullptr, nullptr, North)) return false;
	const CSCity::FFarView* View = CSCity::FFarView::Of(Network);
	if (!TestNotNull(TEXT("the network's far view"), View)) return false;
	// What each page's far view keeps; the pages with one, nearest the views first.
	TMap<FIntPoint, int64> Bytes;
	TArray<FIntPoint> Built;
	for (const FIntPoint& Key : Pages)
	{
		Bytes.Add(Key, CSCityFarViewTests_Bytes(*View, Key));
		if (Bytes.FindChecked(Key) > 0) Built.Add(Key);
	}
	if (!TestTrue(FString::Printf(TEXT("built: far views (%d), more than four"), Built.Num()), Built.Num() > 4)) return false;
	auto Nearest = [Network, &Built](const FVector2D& From)
	{
		TArray<FIntPoint> Out = Built;
		Out.Sort([Network, &From](const FIntPoint& A, const FIntPoint& B)
		{
			const double DistanceA = CSCityFarViewTests_Distance(Network, A, From);
			const double DistanceB = CSCityFarViewTests_Distance(Network, B, From);
			if (DistanceA != DistanceB) return DistanceA < DistanceB;
			return A.Y != B.Y ? A.Y < B.Y : A.X < B.X;
		});
		return Out;
	};
	auto HeldOf = [View](const TArray<FIntPoint>& Keys)
	{
		TArray<FIntPoint> Out;
		for (const FIntPoint& Key : Keys) if (View->MeshOf(Key)) Out.Add(Key);
		return Out;
	};

	// Cut to the nearest three and half the fourth; with the page nearest the other way larger than that, up to halfway from it to the four
	// (that page's far view then fits alone, if it is not past the four).
	const TArray<FIntPoint> FromNorth = Nearest(North);
	const TArray<FIntPoint> FromSouth = Nearest(South);
	const int64 Three = Bytes.FindChecked(FromNorth[0]) + Bytes.FindChecked(FromNorth[1]) + Bytes.FindChecked(FromNorth[2]);
	const int64 Four = Three + Bytes.FindChecked(FromNorth[3]);
	const int64 SouthFirst = Bytes.FindChecked(FromSouth[0]);
	int64 Room = Three + Bytes.FindChecked(FromNorth[3]) / 2;
	if (SouthFirst > Room && SouthFirst < Four) Room = (SouthFirst + Four) / 2;
	const double Budget = SetBudget(Others + Room);
	int64 Most = 0;
	if (!CSCityFarViewTests_Quiet(*this, TEXT("cut"), Network, &Most)) return false;
	const CSCity::FFarViewCounts Cut = View->Counts();
	TestTrue(FString::Printf(TEXT("cut: within the budget (%.3f MiB held, at most %.3f, of %.3f)"), double(CSCity::FFarView::BudgetedBytes()) / CSCityFarViewTests_MiB, double(Most) / CSCityFarViewTests_MiB,
		Budget / CSCityFarViewTests_MiB), double(CSCity::FFarView::BudgetedBytes()) <= Budget && double(Most) <= Budget);
	TestTrue(TEXT("cut: the nearest three held, the others let go"), HeldOf(FromNorth) == TArray<FIntPoint>({ FromNorth[0], FromNorth[1], FromNorth[2] }));
	TestEqual(TEXT("cut: far views let go"), Cut.Evicted, Built.Num() - 3);
	TestTrue(TEXT("cut: a visit refused for the budget"), Cut.OverBudget > 0);
	TestEqual(TEXT("cut: visits"), Cut.Visits, 0);
	for (int32 Index = 0; Index < 3; Index++) TestNotNull(FString::Printf(TEXT("cut: page (%d, %d), held, drawn"), FromNorth[Index].X, FromNorth[Index].Y), View->ComponentOf(FromNorth[Index]));
	TestEqual(TEXT("cut: far views drawn"), Cut.Drawn, 3);

	// The view as far the other way: the pages nearest it visited, farther ones let go for them.
	CSCityFarViewTests_Look(Network, { South });
	if (!CSCityFarViewTests_Quiet(*this, TEXT("south"), Network, &Most)) return false;
	const CSCity::FFarViewCounts Moved = View->Counts();
	const int64 Global = CSCity::FFarView::BudgetedBytes();
	TestTrue(FString::Printf(TEXT("south: within the budget (%.3f MiB held, at most %.3f, of %.3f)"), double(Global) / CSCityFarViewTests_MiB, double(Most) / CSCityFarViewTests_MiB, Budget / CSCityFarViewTests_MiB),
		double(Global) <= Budget && double(Most) <= Budget);
	if (double(SouthFirst) <= Budget - double(Others))
	{
		TestTrue(FString::Printf(TEXT("south: visits (%d)"), Moved.Visits), Moved.Visits > 0);
		TestEqual(TEXT("south: visits landed and baked"), Moved.VisitsBaked, Moved.Visits);
		TestNotNull(TEXT("south: the nearest page held"), View->MeshOf(FromSouth[0]));
	}
	else
	{
		AddInfo(FString::Printf(TEXT("south: page (%d, %d), the nearest, keeps %.3f MiB, past the budget alone: none visited"), FromSouth[0].X, FromSouth[0].Y, double(SouthFirst) / CSCityFarViewTests_MiB));
		TestEqual(TEXT("south: visits"), Moved.Visits, 0);
	}
	int32 Next = INDEX_NONE;
	for (int32 Index = 0; Index < FromSouth.Num() && Next == INDEX_NONE; Index++) if (!View->MeshOf(FromSouth[Index])) Next = Index;
	if (Next != INDEX_NONE)
	{
		// The nearest let go would not fit, even with every farther far view let go for it.
		int64 Farther = 0;
		for (int32 Index = Next + 1; Index < FromSouth.Num(); Index++) Farther += CSCityFarViewTests_Bytes(*View, FromSouth[Index]);
		const int64 Wanted = Bytes.FindChecked(FromSouth[Next]);
		TestTrue(FString::Printf(TEXT("south: page (%d, %d), the nearest let go, would not fit (%.3f MiB held, %.3f of it farther, %.3f wanted, of %.3f)"), FromSouth[Next].X, FromSouth[Next].Y,
			double(Global) / CSCityFarViewTests_MiB, double(Farther) / CSCityFarViewTests_MiB, double(Wanted) / CSCityFarViewTests_MiB, Budget / CSCityFarViewTests_MiB), double(Global - Farther + Wanted) > Budget);
	}
	for (const FIntPoint& Key : HeldOf(FromSouth)) TestNotNull(FString::Printf(TEXT("south: page (%d, %d), held, drawn"), Key.X, Key.Y), View->ComponentOf(Key));

	// The budget back: every far view built again.
	TestTrue(TEXT("the budget back"), CVars.Set(TEXT("CSCity.FarViewBudgetMB"), TEXT("256")));
	if (!CSCityFarViewTests_Finish(*this, TEXT("back"), Network, []() {})) return false;
	TestEqual(TEXT("back: far views held"), HeldOf(Built).Num(), Built.Num());

	// The view among the pages: those near it swap in, their meshes kept (landed: their far views taken away).
	CSCityFarViewTests_Look(Network, { FVector2D::ZeroVector });
	CSCityFarViewTests_Settled(*this, TEXT("among"), Network, true);
	for (int32 Frame = 0; Frame < 300; Frame++)
	{
		bool bLanded = true;
		for (const FIntPoint& Key : CSCityFarViewTests_Pages(Network).Drawn) bLanded &= View->ComponentOf(Key) == nullptr;
		if (bLanded) break;
		CSCityFarViewTests_Tick(Network);
	}
	const FCSCityFarViewTests_Pages Among = CSCityFarViewTests_Pages(Network);
	TArray<FIntPoint> Kept;
	int64 KeptBytes = 0;
	int64 Least = MAX_int64;
	for (const FIntPoint& Key : Among.Drawn)
	{
		TestNull(FString::Printf(TEXT("among: page (%d, %d), swapped in, its far view not drawn"), Key.X, Key.Y), View->ComponentOf(Key));
		const int64 Held = CSCityFarViewTests_Bytes(*View, Key);
		if (Held <= 0) continue;
		Kept.Add(Key);
		KeptBytes += Held;
		Least = FMath::Min(Least, Held);
	}
	if (!TestTrue(FString::Printf(TEXT("among: pages swapped in with their meshes kept (%d), pages unloaded (%d)"), Kept.Num(), Among.Unloaded.Num()), Kept.Num() > 0 && Among.Unloaded.Num() > 0)) return false;
	TMap<FIntPoint, TWeakObjectPtr<UStaticMeshComponent>> Drawn;
	for (const FIntPoint& Key : Among.Unloaded) if (UStaticMeshComponent* Component = View->ComponentOf(Key)) Drawn.Add(Key, Component);
	const CSCity::FFarViewCounts Swapped = View->Counts();
	const double Less = SetBudget(CSCity::FFarView::BudgetedBytes() - KeptBytes + Least / 2);
	CSCityFarViewTests_Tick(Network);
	const CSCity::FFarViewCounts Kept2 = View->Counts();
	TestEqual(TEXT("cut again: far views let go, the meshes kept for the pages swapped in"), Kept2.Evicted - Swapped.Evicted, Kept.Num());
	for (const FIntPoint& Key : Kept) TestNull(FString::Printf(TEXT("cut again: page (%d, %d), swapped in, its mesh let go"), Key.X, Key.Y), View->MeshOf(Key));
	int32 Left = 0;
	for (const TPair<FIntPoint, TWeakObjectPtr<UStaticMeshComponent>>& One : Drawn) Left += One.Value.IsValid() && View->ComponentOf(One.Key) == One.Value.Get() ? 1 : 0;
	TestEqual(TEXT("cut again: the unloaded pages' far views drawn as they were"), Left, Drawn.Num());
	TestTrue(TEXT("cut again: within the budget"), double(CSCity::FFarView::BudgetedBytes()) <= Less);
	return true;
}

// N5: pages too dense baked in parts (CSCity.FarViewSplitTris 1: every page with any triangle; pages of two tiles a side): a part a building
// tile with instances, by their origins in the page's space (its middle at its components'); each part drawn at the page's origin by a component
// of its own (FarView_P<x>_<y>_C<cx>_<cy>), described with the instances the page drew in its tile; a page with instances in one tile alone
// may be baked whole. Every part built is a mesh held and drawn.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFarViewSplitTest, "PCGPlugins.CSRoadNet.City.FarViewSplit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFarViewSplitTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	FCSCityFarViewTests_CVars CVars;
	if (!CSCityFarViewTests_Set(*this, CVars, true)) return false;
	if (!TestTrue(TEXT("pages of two tiles a side"), CVars.Set(TEXT("CSCity.BuildingPageTiles"), TEXT("2")))) return false;
	if (!TestTrue(TEXT("every page split"), CVars.Set(TEXT("CSCity.FarViewSplitTris"), TEXT("1")))) return false;
	ACSRoadNetworkActor* Network = CSCityFarViewTests_Make(*this);
	if (!Network) return false;
	ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(Network->GetWorld(), nullptr); };
	TArray<FIntPoint> Pages;
	TMap<FIntPoint, FCSCityFarViewTests_Place> Places;
	FCSCityFarViewTests_Drawn Drawn;
	if (!CSCityFarViewTests_BuildAndUnload(*this, Network, Pages, &Places, &Drawn)) return false;
	const CSCity::FFarView* View = CSCity::FFarView::Of(Network);
	if (!TestNotNull(TEXT("the network's far view"), View)) return false;
	constexpr int32 Cells = 2;
	const double CellCm = double(Network->BuildingTileSizeInUse) * 100.0;
	auto Index = [CellCm](float Value) { return FMath::Clamp(FMath::FloorToInt32(double(Value) / CellCm + double(Cells) * 0.5), 0, Cells - 1); };
	int32 Parts = 0;
	int32 Split = 0;
	for (const FIntPoint& Key : Pages)
	{
		const FString Case = FString::Printf(TEXT("page (%d, %d)"), Key.X, Key.Y);
		// Its visible instances a tile, by their origins (a row's fourth float4).
		TMap<FIntPoint, int64> Expected;
		const FString Prefix = FString::Printf(TEXT("page (%d, %d), "), Key.X, Key.Y);
		for (const TPair<FString, TArray<FCSCityFarViewTests_Row>>& Family : Drawn)
		{
			if (!Family.Key.StartsWith(Prefix)) continue;
			for (const FCSCityFarViewTests_Row& Row : Family.Value)
			{
				float X = 0.0f;
				float Y = 0.0f;
				FMemory::Memcpy(&X, &Row.Words[12], sizeof(float));
				FMemory::Memcpy(&Y, &Row.Words[13], sizeof(float));
				Expected.FindOrAdd(FIntPoint(Index(X), Index(Y)))++;
			}
		}
		const TArray<CSCity::FFarView::FPartForTest> Of = View->PartsOf(Key);
		Parts += Of.Num();
		int64 Instances = 0;
		for (const CSCity::FFarView::FPartForTest& Part : Of) Instances += Part.Instances;
		TestEqual(Case + TEXT(": its parts' instances, those it drew"), Instances, CSCityFarViewTests_VisibleOf(Drawn, Key));
		if (Of.Num() == 0) continue;
		const bool bWhole = Of.Num() == 1 && Of[0].Cell == FIntPoint(-1, -1);
		if (Expected.Num() >= 2) TestFalse(FString::Printf(TEXT("%s: instances in %d tiles, baked whole"), *Case, Expected.Num()), bWhole);
		if (bWhole) continue;
		Split++;
		TSet<FIntPoint> Seen;
		for (const CSCity::FFarView::FPartForTest& Part : Of)
		{
			const FString PartCase = FString::Printf(TEXT("%s, part (%d, %d)"), *Case, Part.Cell.X, Part.Cell.Y);
			TestTrue(PartCase + TEXT(": a tile of the page"), Part.Cell.X >= 0 && Part.Cell.X < Cells && Part.Cell.Y >= 0 && Part.Cell.Y < Cells);
			TestFalse(PartCase + TEXT(": one part a tile"), Seen.Contains(Part.Cell));
			Seen.Add(Part.Cell);
			const int64* Want = Expected.Find(Part.Cell);
			TestEqual(PartCase + TEXT(": its instances, those the page drew in its tile"), Part.Instances, Want ? *Want : int64(0));
			if (!TestNotNull(PartCase + TEXT(": its mesh"), Part.Mesh) || !TestNotNull(PartCase + TEXT(": its component"), Part.Component)) continue;
			TestTrue(PartCase + TEXT(": its component named for its tile"), Part.Component->GetName().StartsWith(FString::Printf(TEXT("FarView_P%d_%d_C%d_%d"), Key.X, Key.Y, Part.Cell.X, Part.Cell.Y)));
			TestTrue(PartCase + TEXT(": its component draws its mesh"), Part.Component->GetStaticMesh() == Part.Mesh);
			TestTrue(PartCase + TEXT(": its mesh has Nanite data"), Part.Mesh->HasValidNaniteData());
			const FCSCityFarViewTests_Place* Place = Places.Find(Key);
			if (Place) TestTrue(PartCase + TEXT(": at the page's origin"), Part.Component->GetComponentLocation().Equals(Place->Origin, 0.01));
		}
		for (const TPair<FIntPoint, int64>& Cell : Expected) TestTrue(FString::Printf(TEXT("%s: tile (%d, %d), %lld instances drawn, a part"), *Case, Cell.Key.X, Cell.Key.Y, Cell.Value), Seen.Contains(Cell.Key));
	}
	const CSCity::FFarViewCounts Counts = View->Counts();
	TestTrue(FString::Printf(TEXT("pages baked in parts (%d of %d)"), Split, Pages.Num()), Split > 0);
	TestTrue(FString::Printf(TEXT("bakes split (%d), one a page in parts at least"), Counts.Splits), Counts.Splits >= Split);
	TestEqual(TEXT("bakes failed"), Counts.Failed, 0);
	TestEqual(TEXT("parts built"), Counts.Built, Parts);
	TestEqual(TEXT("meshes held, a part each"), Counts.Meshes, Parts);
	TestEqual(TEXT("far views drawn, a part each"), Counts.Drawn, Parts);
	TestEqual(TEXT("far view components on the content"), CSCityFarViewTests_Named<UStaticMeshComponent>(Network, TEXT("FarView_P")).Num(), Parts);
	return true;
}

#endif
