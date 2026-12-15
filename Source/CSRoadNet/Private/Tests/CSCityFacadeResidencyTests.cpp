#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/BoxComponent.h"
#include "Containers/Ticker.h"
#include "CSCityAlleyRegion.h"
#include "CSCityBuildingActor.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityFacadeResidency.h"
#include "CSCityFieldActor.h"
#include "CSCityLayout.h"
#include "CSCityLotsUnpaintedPin.h"
#include "CSCityManualFacades.h"
#include "CSCityManualLot.h"
#include "CSCityStreetActor.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSGpuInstancedNaniteComponent.h"
#include "CSMesh.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Hash/xxhash.h"
#include "HAL/IConsoleManager.h"
#include "Misc/ScopeExit.h"
#include "RenderGraphResources.h"
#include "RenderingThread.h"
#include "ScopedTransaction.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

// CityEditGpu wave 11 U (CSCityFacadeResidency.h; ACSRoadNetworkActor::TickBuildingResidency): a road network's building pages far from every
// view are unloaded (nothing of them left on the GPU, their tiles kept on the CPU) and swapped in again, written from the plots as they are
// then, as a view comes near. Each test sets the views itself (CSCity::SetFacadeViewsForTest): automation looks through no viewport. The scene
// is City.FacadePageRetire's: alleys over a 240 by 160 m region at the origin, batch buildings in 64 m tiles, a page a tile unless a test says
// otherwise; a view 150 m west or east of its middle sees the near half of it within a radius of 100 m. The ground is off (it needs a painted
// terrace): that it is not held back shows as no plot on its way (WriteGroundAfterLots). Without reslots (Lots.bReslot, which waits on the
// clock), so that two maps of the same scene, edited alike, lay out the same plots. City.FacadeResidencyManual, the last, has a scene of its
// own: the owners no road network ticks (a building placed by hand, a street, a city field's buildings).

namespace
{
// CVars set for a test, each set back as it was when the test ends.
class FCSCityFacadeResidencyTests_CVars
{
public:
	~FCSCityFacadeResidencyTests_CVars()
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

// The residency on for a test: pages PageTiles building tiles a side, the radius and the margin (m), the pool (0: none), and at most how many
// pages a tick swaps in and unloads (0: no limit). The far view off (on by default): these watch the residency alone, unloads at once, no bake
// (CSCityFarViewTests.cpp has the two together).
bool CSCityFacadeResidencyTests_Set(FAutomationTestBase& Test, FCSCityFacadeResidencyTests_CVars& CVars, double RadiusM, double MarginM, int32 Pages, int32 SwapIn, int32 Unload,
	int32 PageTiles = 1)
{
	struct FValue
	{
		const TCHAR* Name;
		FString Value;
	};
	const FValue Values[] = { { TEXT("CSCity.BuildingPageTiles"), FString::FromInt(PageTiles) }, { TEXT("CSCity.FacadeResidency"), TEXT("1") },
		{ TEXT("CSCity.FacadeResidentRadius"), FString::SanitizeFloat(RadiusM) }, { TEXT("CSCity.FacadeResidentMargin"), FString::SanitizeFloat(MarginM) },
		{ TEXT("CSCity.FacadeResidentPages"), FString::FromInt(Pages) }, { TEXT("CSCity.FacadeSwapInPages"), FString::FromInt(SwapIn) },
		{ TEXT("CSCity.FacadeUnloadPages"), FString::FromInt(Unload) }, { TEXT("CSCity.FarView"), TEXT("0") } };
	bool bAll = true;
	for (const FValue& One : Values) bAll &= Test.TestTrue(One.Name, CVars.Set(One.Name, One.Value));
	return bAll;
}

// A map, and what a test builds in it.
struct FCSCityFacadeResidencyTests_Scene
{
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = nullptr;
	ACSCityAlleyRegion* Region = nullptr;
	ACSCityFieldActor* Field = nullptr;
};

// A new map: a network of batch buildings in 64 m tiles (no ground, no Nanite bakes, no reslot, which waits on the clock) and alleys laid out
// over a 240 by 160 m region at the origin, not built yet; bField, a city field too. Its actors and alleys are named alike in every map, so
// that two maps lay out the same plots (a plot's id is its spline's path).
bool CSCityFacadeResidencyTests_Make(FAutomationTestBase& Test, FCSCityFacadeResidencyTests_Scene& Out, bool bField = false)
{
	Out = FCSCityFacadeResidencyTests_Scene();
	Out.World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("editor world"), Out.World)) return false;
	auto Named = [](const TCHAR* Name)
	{
		FActorSpawnParameters Parameters;
		Parameters.Name = FName(Name);
		Parameters.NameMode = FActorSpawnParameters::ESpawnActorNameMode::Required_ErrorAndReturnNull;
		return Parameters;
	};
	if (bField)
	{
		Out.Field = Out.World->SpawnActor<ACSCityFieldActor>(Named(TEXT("CSCityFacadeResidencyField")));
		if (!Test.TestNotNull(TEXT("city field"), Out.Field)) return false;
	}
	ACSRoadNetworkActor* Network = Out.World->SpawnActor<ACSRoadNetworkActor>(Named(TEXT("CSCityFacadeResidencyNetwork")));
	if (!Test.TestNotNull(TEXT("network actor"), Network)) return false;
	Out.Network = Network;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->BuildingTileSize = 64.0f;
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 400.0f; // the default base box (a square about the roads) only as wide as these roads need
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->Lots.bReslot = false;
	Out.Region = Out.World->SpawnActor<ACSCityAlleyRegion>(Named(TEXT("CSCityFacadeResidencyRegion")));
	if (!Test.TestNotNull(TEXT("alley region"), Out.Region)) return false;
	Out.Region->Bounds->SetBoxExtent(FVector(12000.0, 8000.0, 500.0));
	Out.Region->Generate();
	for (int32 Index = 0; Index < Out.Region->Generated.Num(); Index++) if (ACSRoadSplineActor* Alley = Out.Region->Generated[Index]) Alley->Rename(*FString::Printf(TEXT("CSCityFacadeResidencyAlley_%d"), Index), nullptr, REN_DontCreateRedirectors);
	return Test.TestTrue(TEXT("alleys laid out"), Out.Region->Generated.Num() > 0);
}

// Where the network's world is looked at from, from now on (an empty list: from nowhere).
void CSCityFacadeResidencyTests_Look(const ACSRoadNetworkActor* Network, const TArray<FVector2D>& Views)
{
	CSCity::SetFacadeViewsForTest(Network->GetWorld(), &Views);
}

// Whether a build, an update asked for, a road edit not settled yet, the plots or the writes are still on their way.
bool CSCityFacadeResidencyTests_Busy(const ACSRoadNetworkActor* Network)
{
	return Network->IsBuilding() || Network->IsUpdatePending() || Network->IsPreviewPending() || Network->IsLotsPendingForTest() || CSMeshWrite::MeshWritesInFlight() > 0;
}

// A tick as the editor runs it, then the render thread and the GPU given a moment (a flush of the test's own: UCSMesh does not count it).
void CSCityFacadeResidencyTests_Tick(ACSRoadNetworkActor* Network)
{
	Network->Tick(0.0f);
	FTSTicker::GetCoreTicker().Tick(0.0f);
	FlushRenderingCommands();
	FPlatformProcess::Sleep(0.002f);
}

// Ticks (once at least) until nothing is on its way and the residency would neither unload nor swap in a page as the views stand; returns the
// blocking flushes UCSMesh counted meanwhile.
int64 CSCityFacadeResidencyTests_Settle(ACSRoadNetworkActor* Network)
{
	const int64 Before = UCSMesh::GetBlockingFlushCount();
	for (int32 Frame = 0; Frame < 3000; Frame++)
	{
		CSCityFacadeResidencyTests_Tick(Network);
		if (!CSCityFacadeResidencyTests_Busy(Network) && Network->BuildingResidencyMovesForTest() == FIntPoint::ZeroValue) break;
	}
	return UCSMesh::GetBlockingFlushCount() - Before;
}

// Settle as a step of a test: settled; bResidency (nothing but the residency had anything to do), no blocking flush meanwhile: pages unload
// and swap in with no wait for the render thread or the GPU.
void CSCityFacadeResidencyTests_Settled(FAutomationTestBase& Test, const FString& Case, ACSRoadNetworkActor* Network, bool bResidency)
{
	const int64 Flushes = CSCityFacadeResidencyTests_Settle(Network);
	Test.TestFalse(Case + TEXT(": still on its way after 3000 ticks"), CSCityFacadeResidencyTests_Busy(Network) || Network->BuildingResidencyMovesForTest() != FIntPoint::ZeroValue);
	if (bResidency) Test.TestEqual(Case + TEXT(": blocking flushes"), Flushes, int64(0));
	else if (Flushes > 0) Test.AddInfo(FString::Printf(TEXT("%s: %lld blocking flushes (a build's)"), *Case, Flushes));
}

// A page's square of the world (cm), Side cm a side.
FBox2D CSCityFacadeResidencyTests_Box(const FIntPoint& Key, double Side)
{
	const FVector2D Min(Key.X * Side, Key.Y * Side);
	return FBox2D(Min, Min + FVector2D(Side));
}

// The live components of the network's building pages; with Key, of that page alone (BuildingTile_P<x>_<y>_<bank>_<slot>).
int32 CSCityFacadeResidencyTests_Components(const ACSRoadNetworkActor* Network, const FIntPoint* Key = nullptr)
{
	const FString Prefix = Key ? FString::Printf(TEXT("BuildingTile_P%d_%d_"), Key->X, Key->Y) : FString(TEXT("BuildingTile_P"));
	int32 Out = 0;
	for (const UCSGpuInstancedMeshComponent* Component : CSRoadTest::Built<UCSGpuInstancedMeshComponent>(Network)) Out += IsValid(Component) && Component->GetName().StartsWith(Prefix) ? 1 : 0;
	return Out;
}

// The network's pages, from its tiles: those drawn and those unloaded, each by (row, column).
struct FCSCityFacadeResidencyTests_Pages
{
	TArray<FIntPoint> Drawn;
	TArray<FIntPoint> Unloaded;
};

// The pages, checked against what the network keeps of them: a page drawn has its page, an unloaded one has neither a page nor a component, the
// set holds the pages drawn and nothing else, and every page listed unloaded has tiles (a tick forgets those that have none).
FCSCityFacadeResidencyTests_Pages CSCityFacadeResidencyTests_Pages(FAutomationTestBase& Test, const FString& Case, const ACSRoadNetworkActor* Network)
{
	FCSCityFacadeResidencyTests_Pages Out;
	const TSet<FIntPoint> Unloaded = Network->UnloadedBuildingPagesForTest();
	TSet<FIntPoint> Keys;
	for (const TPair<FIntPoint, uint32>& Tile : Network->BuildingTileSerialsForTest()) Keys.Add(Network->BuildingPageKeyForTest(Tile.Key));
	for (const FIntPoint& Key : Keys) (Unloaded.Contains(Key) ? Out.Unloaded : Out.Drawn).Add(Key);
	auto ByKey = [](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; };
	Out.Drawn.Sort(ByKey);
	Out.Unloaded.Sort(ByKey);
	int32 Wrong = 0;
	for (const FIntPoint& Key : Out.Drawn) Wrong += Network->BuildingPageForTest(Key) ? 0 : 1;
	for (const FIntPoint& Key : Out.Unloaded) Wrong += Network->BuildingPageForTest(Key) || CSCityFacadeResidencyTests_Components(Network, &Key) > 0 ? 1 : 0;
	Test.TestEqual(Case + TEXT(": pages drawn with no page, or unloaded with a page or components"), Wrong, 0);
	Test.TestEqual(Case + TEXT(": the pages the set holds"), Network->BuildingPagesForTest(), Out.Drawn.Num());
	Test.TestEqual(Case + TEXT(": the pages listed unloaded"), Unloaded.Num(), Out.Unloaded.Num());
	return Out;
}

// The pages as the residency leaves them with no pool, the views as they stand: no page within the radius unloaded and none past the radius
// and the margin drawn; nothing left to write and no plot on its way (what the ground waits for, WriteGroundAfterLots).
void CSCityFacadeResidencyTests_Check(FAutomationTestBase& Test, const FString& Case, const ACSRoadNetworkActor* Network, const FCSCityFacadeResidencyTests_Pages& Pages,
	const TArray<FVector2D>& Views, double Side, double RadiusCm, double MarginCm)
{
	int32 Near = 0;
	int32 Far = 0;
	for (const FIntPoint& Key : Pages.Unloaded) Near += CSCity::FacadeViewDistance(Views, CSCityFacadeResidencyTests_Box(Key, Side)) <= RadiusCm ? 1 : 0;
	for (const FIntPoint& Key : Pages.Drawn) Far += CSCity::FacadeViewDistance(Views, CSCityFacadeResidencyTests_Box(Key, Side)) > RadiusCm + MarginCm ? 1 : 0;
	Test.TestEqual(Case + TEXT(": pages within the radius unloaded"), Near, 0);
	Test.TestEqual(Case + TEXT(": pages past the radius and the margin drawn"), Far, 0);
	Test.TestEqual(Case + TEXT(": tiles left to write"), Network->PendingTiles, 0);
	Test.TestFalse(Case + TEXT(": plots on their way"), Network->IsLotsPendingForTest());
}

// Whether no page drawn lies farther from the views than a page unloaded, give or take MarginCm; the farthest drawn and the nearest unloaded
// in OutWhy.
bool CSCityFacadeResidencyTests_Nearest(const FCSCityFacadeResidencyTests_Pages& Pages, const TArray<FVector2D>& Views, double Side, double MarginCm, FString& OutWhy)
{
	double Farthest = 0.0;
	double Nearest = TNumericLimits<double>::Max();
	for (const FIntPoint& Key : Pages.Drawn) Farthest = FMath::Max(Farthest, CSCity::FacadeViewDistance(Views, CSCityFacadeResidencyTests_Box(Key, Side)));
	for (const FIntPoint& Key : Pages.Unloaded) Nearest = FMath::Min(Nearest, CSCity::FacadeViewDistance(Views, CSCityFacadeResidencyTests_Box(Key, Side)));
	OutWhy = FString::Printf(TEXT("the farthest drawn %.1f m off, the nearest unloaded %.1f m"), Farthest * 0.01, Nearest * 0.01);
	return Farthest <= Nearest + MarginCm;
}

// A visible instance's GPU instance data (80 B), as bits.
struct FCSCityFacadeResidencyTests_Row
{
	uint32 Words[CS_GPU_INSTANCED_ROW_FLOAT4S * 4] = {};

	bool operator<(const FCSCityFacadeResidencyTests_Row& Other) const { return FMemory::Memcmp(Words, Other.Words, sizeof(Words)) < 0; }
	bool operator==(const FCSCityFacadeResidencyTests_Row& Other) const { return FMemory::Memcmp(Words, Other.Words, sizeof(Words)) == 0; }
};
static_assert(sizeof(FCSCityFacadeResidencyTests_Row) == CS_GPU_INSTANCED_ROW_FLOAT4S * sizeof(FVector4f), "an instance's data is CS_GPU_INSTANCED_ROW_FLOAT4S float4s");

// What a network's pages draw, every write landed: by page, bank, slot and mesh, each family's visible instances (those whose origin's w is
// not below 0), sorted; a family with none left out. Sorted, since where a key's run lands in its family, and in what order its rows are
// written, depend on the order of the writes (the residency's design, 7).
using FCSCityFacadeResidencyTests_Drawn = TMap<FString, TArray<FCSCityFacadeResidencyTests_Row>>;

// A component's visible instances (none if it draws none, or is gone), read back now.
TArray<FCSCityFacadeResidencyTests_Row> CSCityFacadeResidencyTests_Visible(const UCSGpuInstancedMeshComponent* Component)
{
	TArray<FCSCityFacadeResidencyTests_Row> Visible;
	TArray<FVector4f> Rows;
	if (!IsValid(Component) || !Component->HasInstanceSourceGPU() || !Component->DebugReadInstanceRowsSync(Rows)) return Visible;
	for (int32 Row = 0; Row + CS_GPU_INSTANCED_ROW_FLOAT4S <= Rows.Num(); Row += CS_GPU_INSTANCED_ROW_FLOAT4S) if (!(Rows[Row + 3].W < 0.0f)) FMemory::Memcpy(Visible.AddDefaulted_GetRef().Words, &Rows[Row], sizeof(FCSCityFacadeResidencyTests_Row));
	return Visible;
}

// A page's families into a read, by page, bank, slot and mesh.
void CSCityFacadeResidencyTests_ReadPage(const FIntPoint& Key, const CSCity::FFacadePage& Page, FCSCityFacadeResidencyTests_Drawn& Out)
{
	for (const CSCity::FFacadeFamilyForTest& Family : CSCity::FacadePageFamiliesForTest(Page))
	{
		TArray<FCSCityFacadeResidencyTests_Row> Visible = CSCityFacadeResidencyTests_Visible(Family.Component);
		if (Visible.Num() == 0) continue;
		const FString Name = FString::Printf(TEXT("page (%d, %d), bank %d, slot %d, %s"), Key.X, Key.Y, Family.Bank, Family.Slot, Family.Mesh ? *Family.Mesh->GetPathName() : TEXT("no mesh"));
		Out.FindOrAdd(Name).Append(MoveTemp(Visible));
	}
}

// A read sorted: each family's instances, and the families by name.
FCSCityFacadeResidencyTests_Drawn CSCityFacadeResidencyTests_Sorted(FCSCityFacadeResidencyTests_Drawn&& Drawn)
{
	for (TPair<FString, TArray<FCSCityFacadeResidencyTests_Row>>& Family : Drawn) Family.Value.Sort();
	Drawn.KeySort(TLess<FString>());
	return MoveTemp(Drawn);
}

FCSCityFacadeResidencyTests_Drawn CSCityFacadeResidencyTests_Read(const ACSRoadNetworkActor* Network)
{
	CSMeshWrite::LandMeshWrites();
	FlushRenderingCommands();
	FCSCityFacadeResidencyTests_Drawn Out;
	TSet<FIntPoint> Keys;
	for (const TPair<FIntPoint, uint32>& Tile : Network->BuildingTileSerialsForTest()) Keys.Add(Network->BuildingPageKeyForTest(Tile.Key));
	for (const FIntPoint& Key : Keys) if (const CSCity::FFacadePage* Page = Network->BuildingPageForTest(Key)) CSCityFacadeResidencyTests_ReadPage(Key, *Page, Out);
	return CSCityFacadeResidencyTests_Sorted(MoveTemp(Out));
}

// One page's families of a read.
FCSCityFacadeResidencyTests_Drawn CSCityFacadeResidencyTests_OfPage(const FCSCityFacadeResidencyTests_Drawn& Drawn, const FIntPoint& Key)
{
	const FString Prefix = FString::Printf(TEXT("page (%d, %d),"), Key.X, Key.Y);
	FCSCityFacadeResidencyTests_Drawn Out;
	for (const TPair<FString, TArray<FCSCityFacadeResidencyTests_Row>>& Family : Drawn) if (Family.Key.StartsWith(Prefix)) Out.Add(Family.Key, Family.Value);
	return Out;
}

// Two reads alike as a test (bWant), or not: the same families, each with the same instances bit for bit; the first difference logged with it,
// and each read's families, instances and hash.
bool CSCityFacadeResidencyTests_TestSame(FAutomationTestBase& Test, const FString& What, const FCSCityFacadeResidencyTests_Drawn& A, const FCSCityFacadeResidencyTests_Drawn& B,
	bool bWant = true)
{
	auto Describe = [](const FCSCityFacadeResidencyTests_Drawn& Drawn)
	{
		FXxHash64Builder Hash;
		int32 Instances = 0;
		for (const TPair<FString, TArray<FCSCityFacadeResidencyTests_Row>>& Family : Drawn)
		{
			Hash.Update(*Family.Key, Family.Key.Len() * sizeof(TCHAR));
			Hash.Update(Family.Value.GetData(), Family.Value.Num() * sizeof(FCSCityFacadeResidencyTests_Row));
			Instances += Family.Value.Num();
		}
		return FString::Printf(TEXT("%d families, %d instances, hash %016llx"), Drawn.Num(), Instances, Hash.Finalize().Hash);
	};
	FString First;
	for (const TPair<FString, TArray<FCSCityFacadeResidencyTests_Row>>& Family : A)
	{
		const TArray<FCSCityFacadeResidencyTests_Row>* Other = B.Find(Family.Key);
		int32 Differs = INDEX_NONE;
		if (Other && Other->Num() == Family.Value.Num()) for (int32 Index = 0; Index < Family.Value.Num() && Differs == INDEX_NONE; Index++) if (!(Family.Value[Index] == (*Other)[Index])) Differs = Index;
		if (!Other) First = FString::Printf(TEXT("%s: %d instances against none"), *Family.Key, Family.Value.Num());
		else if (Other->Num() != Family.Value.Num()) First = FString::Printf(TEXT("%s: %d instances against %d"), *Family.Key, Family.Value.Num(), Other->Num());
		else if (Differs != INDEX_NONE) First = FString::Printf(TEXT("%s: instance %d of %d differs"), *Family.Key, Differs, Family.Value.Num());
		if (!First.IsEmpty()) break;
	}
	for (const TPair<FString, TArray<FCSCityFacadeResidencyTests_Row>>& Family : B) if (First.IsEmpty() && !A.Contains(Family.Key)) First = FString::Printf(TEXT("%s: none against %d instances"), *Family.Key, Family.Value.Num());
	const bool bSame = First.IsEmpty();
	return Test.TestTrue(FString::Printf(TEXT("%s (%s; %s against %s)"), *What, bSame ? TEXT("the same") : *First, *Describe(A), *Describe(B)), bSame == bWant);
}

// Whether two lists of plots (LotsForTest's, by id) are alike, every field bit for bit; the first that differs in OutWhy.
bool CSCityFacadeResidencyTests_SameLots(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, FString& OutWhy)
{
	OutWhy.Reset();
	if (A.Num() != B.Num()) OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
	for (int32 Index = 0; Index < A.Num() && OutWhy.IsEmpty(); Index++)
	{
		const CSCity::FLot& L = A[Index];
		const CSCity::FLot& R = B[Index];
		const bool bSame = L.Id == R.Id && L.Corners == R.Corners && L.Centre == R.Centre && L.Front == R.Front && L.Width == R.Width && L.Depth == R.Depth && L.Base == R.Base
			&& L.Height == R.Height && L.FrontHeightStart == R.FrontHeightStart && L.FrontHeightEnd == R.FrontHeightEnd && L.FrontRoom == R.FrontRoom && L.Drop == R.Drop && L.DropX == R.DropX
			&& L.DropY == R.DropY;
		if (!bSame) OutWhy = FString::Printf(TEXT("plot %llx at (%.1f, %.1f) against plot %llx at (%.1f, %.1f)"), L.Id, L.Centre.X, L.Centre.Y, R.Id, R.Centre.X, R.Centre.Y);
	}
	return OutWhy.IsEmpty();
}

// The same as a test (bWant), or not; the first difference logged with it.
bool CSCityFacadeResidencyTests_TestSameLots(FAutomationTestBase& Test, const FString& What, const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, bool bWant = true)
{
	FString Why;
	const bool bSame = CSCityFacadeResidencyTests_SameLots(A, B, Why);
	return Test.TestTrue(FString::Printf(TEXT("%s (%d plots against %d: %s)"), *What, A.Num(), B.Num(), bSame ? TEXT("the same") : *Why), bSame == bWant);
}
}

// Built with a view 150 m west of the region's middle (a radius of 100 m): the pages within the radius drawn, those farther never written (no
// page, no component, none counted unloaded), the buildings and plots those of a build with no view. The view 100 km off: every page drawn
// unloaded with no blocking flush, its components destroyed, their Nanite stand-ins unregistered and fed no more (the rows' references
// logged); the buildings and plots the same still, nothing left to write and no plot on its way.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeResidencyUnloadTest, "PCGPlugins.CSRoadNet.City.FacadeResidencyUnload",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeResidencyUnloadTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	FCSCityFacadeResidencyTests_CVars CVars;
	if (!CSCityFacadeResidencyTests_Set(*this, CVars, 100.0, 20.0, 0, 0, 0)) return false;
	FCSCityFacadeResidencyTests_Scene Scene;
	if (!CSCityFacadeResidencyTests_Make(*this, Scene)) return false;
	ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(Scene.World, nullptr); };
	ACSRoadNetworkActor* Network = Scene.Network;
	const TArray<FVector2D> None;
	const TArray<FVector2D> West = { FVector2D(-15000.0, 0.0) };
	const TArray<FVector2D> Away = { FVector2D(1.0e7, 1.0e7) };

	// With no view: every page drawn.
	CSCityFacadeResidencyTests_Look(Network, None);
	Network->Rebuild();
	Network->FinishWrites();
	CSCityFacadeResidencyTests_Settled(*this, TEXT("no view"), Network, false);
	TestEqual(TEXT("no view: error"), Network->LastError, FString());
	const int32 Buildings = Network->NumBuildings;
	const TArray<CSCity::FLot> Lots = Network->LotsForTest();
	const FCSCityFacadeResidencyTests_Pages All = CSCityFacadeResidencyTests_Pages(*this, TEXT("no view"), Network);
	TestTrue(FString::Printf(TEXT("no view: buildings (%d)"), Buildings), Buildings > 0);
	TestTrue(FString::Printf(TEXT("no view: pages (%d), every one drawn"), All.Drawn.Num()), All.Drawn.Num() > 2 && All.Unloaded.Num() == 0);

	// Laid out again with the view west of the middle.
	Network->bBatchBuildings = false;
	Network->Rebuild();
	TestEqual(TEXT("switched off: pages"), Network->BuildingPagesForTest(), 0);
	CSCityFacadeResidencyTests_Look(Network, West);
	const int32 UnloadedBefore = Network->BuildingPagesUnloaded;
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 400.0f; // the default base box (a square about the roads) only as wide as these roads need
	Network->Rebuild();
	Network->FinishWrites();
	CSCityFacadeResidencyTests_Settled(*this, TEXT("west"), Network, false);
	TestEqual(TEXT("west: error"), Network->LastError, FString());
	const double Side = double(Network->BuildingTileSizeInUse) * 100.0;
	const FCSCityFacadeResidencyTests_Pages Near = CSCityFacadeResidencyTests_Pages(*this, TEXT("west"), Network);
	TestTrue(FString::Printf(TEXT("west: pages drawn (%d) and never written (%d)"), Near.Drawn.Num(), Near.Unloaded.Num()), Near.Drawn.Num() > 0 && Near.Unloaded.Num() > 0);
	TestEqual(TEXT("west: as many pages"), Near.Drawn.Num() + Near.Unloaded.Num(), All.Drawn.Num());
	CSCityFacadeResidencyTests_Check(*this, TEXT("west"), Network, Near, West, Side, 10000.0, 2000.0);
	TestEqual(TEXT("west: pages unloaded (those far off were never drawn)"), Network->BuildingPagesUnloaded - UnloadedBefore, 0);
	TestEqual(TEXT("west: the same buildings"), Network->NumBuildings, Buildings);
	CSCityFacadeResidencyTests_TestSameLots(*this, TEXT("west: the same plots"), Network->LotsForTest(), Lots);
	TestEqual(TEXT("west: pages drawn, counted"), Network->NumResidentBuildingPages, Near.Drawn.Num());
	TestEqual(TEXT("west: pages unloaded, counted"), Network->NumUnloadedBuildingPages, Near.Unloaded.Num());

	// What the pages drawn hold, to look at once they are gone: their components, the components' Nanite stand-ins, the rows they draw.
	TArray<TWeakObjectPtr<UCSGpuInstancedMeshComponent>> Components;
	TArray<TWeakObjectPtr<UCSGpuInstancedNaniteComponent>> StandIns;
	TArray<TRefCountPtr<FRDGPooledBuffer>> Rows;
	for (const FIntPoint& Key : Near.Drawn)
	{
		const CSCity::FFacadePage* Page = Network->BuildingPageForTest(Key);
		if (!Page) continue;
		for (UCSGpuInstancedMeshComponent* Component : CSCity::FacadePageComponents(*Page))
		{
			if (!IsValid(Component)) continue;
			Components.Add(Component);
			if (UCSGpuInstancedNaniteComponent* StandIn = Component->GetNaniteComponent()) StandIns.Add(StandIn);
			if (Component->HasInstanceSourceGPU() && Component->GetInstanceSourceGPU().PackedInstances.IsValid()) Rows.AddUnique(Component->GetInstanceSourceGPU().PackedInstances);
		}
	}
	AddInfo(FString::Printf(TEXT("west: %d components drawn (%d with a Nanite stand-in), %d rows buffers"), Components.Num(), StandIns.Num(), Rows.Num()));
	TestTrue(TEXT("west: components"), Components.Num() > 0);

	// The view 100 km off: every page unloaded.
	CSCityFacadeResidencyTests_Look(Network, Away);
	CSCityFacadeResidencyTests_Settled(*this, TEXT("away"), Network, true);
	const FCSCityFacadeResidencyTests_Pages Gone = CSCityFacadeResidencyTests_Pages(*this, TEXT("away"), Network);
	TestEqual(TEXT("away: pages drawn"), Gone.Drawn.Num(), 0);
	TestEqual(TEXT("away: pages unloaded"), Gone.Unloaded.Num(), All.Drawn.Num());
	TestEqual(TEXT("away: the pages unloaded, counted"), Network->BuildingPagesUnloaded - UnloadedBefore, Near.Drawn.Num());
	TestEqual(TEXT("away: building components left"), CSCityFacadeResidencyTests_Components(Network), 0);
	int32 Alive = 0;
	for (const TWeakObjectPtr<UCSGpuInstancedMeshComponent>& Component : Components) Alive += Component.IsValid() ? 1 : 0;
	TestEqual(TEXT("away: components not destroyed"), Alive, 0);
	int32 Fed = 0;
	for (const TWeakObjectPtr<UCSGpuInstancedNaniteComponent>& Weak : StandIns)
	{
		const UCSGpuInstancedNaniteComponent* StandIn = Weak.Get(/*bEvenIfGarbage*/ true);
		Fed += StandIn && (StandIn->IsRegistered() || StandIn->IsFeedingGpuSource()) ? 1 : 0;
	}
	TestEqual(TEXT("away: stand-ins still registered or fed"), Fed, 0);
	// The rows' last references: the pool's and this test's (logged only: when the pool lets a buffer go is the RDG's business).
	FlushRenderingCommands();
	uint32 Most = 0;
	for (const TRefCountPtr<FRDGPooledBuffer>& Buffer : Rows) Most = FMath::Max(Most, Buffer->GetRefCount());
	AddInfo(FString::Printf(TEXT("away: %d rows buffers, at most %u references each (the pool's and this test's: 2)"), Rows.Num(), Most));
	TestEqual(TEXT("away: the same buildings"), Network->NumBuildings, Buildings);
	CSCityFacadeResidencyTests_TestSameLots(*this, TEXT("away: the same plots"), Network->LotsForTest(), Lots);
	CSCityFacadeResidencyTests_Check(*this, TEXT("away"), Network, Gone, Away, Side, 10000.0, 2000.0);
	TestEqual(TEXT("away: pages drawn, counted"), Network->NumResidentBuildingPages, 0);
	TestEqual(TEXT("away: pages unloaded, counted"), Network->NumUnloadedBuildingPages, All.Drawn.Num());
	return true;
}

// Every page drawn, then unloaded (the view 100 km off), then swapped in again (no view; no limit a tick), with no blocking flush either way:
// each family's visible instances bit for bit what they were (the residency's design, 7), as many components, every page counted swapped in.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeResidencySwapInTest, "PCGPlugins.CSRoadNet.City.FacadeResidencySwapIn",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeResidencySwapInTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	FCSCityFacadeResidencyTests_CVars CVars;
	if (!CSCityFacadeResidencyTests_Set(*this, CVars, 100.0, 20.0, 0, 0, 0)) return false;
	FCSCityFacadeResidencyTests_Scene Scene;
	if (!CSCityFacadeResidencyTests_Make(*this, Scene)) return false;
	ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(Scene.World, nullptr); };
	ACSRoadNetworkActor* Network = Scene.Network;
	const TArray<FVector2D> None;
	const TArray<FVector2D> Away = { FVector2D(1.0e7, 1.0e7) };

	CSCityFacadeResidencyTests_Look(Network, None);
	Network->Rebuild();
	Network->FinishWrites();
	CSCityFacadeResidencyTests_Settled(*this, TEXT("drawn"), Network, false);
	TestEqual(TEXT("drawn: error"), Network->LastError, FString());
	const FCSCityFacadeResidencyTests_Pages All = CSCityFacadeResidencyTests_Pages(*this, TEXT("drawn"), Network);
	TestTrue(FString::Printf(TEXT("drawn: pages (%d), every one drawn"), All.Drawn.Num()), All.Drawn.Num() > 2 && All.Unloaded.Num() == 0);
	const FCSCityFacadeResidencyTests_Drawn Before = CSCityFacadeResidencyTests_Read(Network);
	const int32 Components = CSCityFacadeResidencyTests_Components(Network);
	TestTrue(FString::Printf(TEXT("drawn: families (%d) and components (%d)"), Before.Num(), Components), Before.Num() > 0 && Components > 0);
	const int32 SwappedBefore = Network->BuildingPagesSwappedIn;

	CSCityFacadeResidencyTests_Look(Network, Away);
	CSCityFacadeResidencyTests_Settled(*this, TEXT("away"), Network, true);
	TestEqual(TEXT("away: pages drawn"), CSCityFacadeResidencyTests_Pages(*this, TEXT("away"), Network).Drawn.Num(), 0);
	TestEqual(TEXT("away: building components"), CSCityFacadeResidencyTests_Components(Network), 0);

	CSCityFacadeResidencyTests_Look(Network, None);
	CSCityFacadeResidencyTests_Settled(*this, TEXT("back"), Network, true);
	const FCSCityFacadeResidencyTests_Pages Back = CSCityFacadeResidencyTests_Pages(*this, TEXT("back"), Network);
	TestEqual(TEXT("back: pages drawn"), Back.Drawn.Num(), All.Drawn.Num());
	TestEqual(TEXT("back: the pages swapped in, counted"), Network->BuildingPagesSwappedIn - SwappedBefore, All.Drawn.Num());
	CSCityFacadeResidencyTests_TestSame(*this, TEXT("back: every family's instances as before"), CSCityFacadeResidencyTests_Read(Network), Before);
	TestEqual(TEXT("back: as many components"), CSCityFacadeResidencyTests_Components(Network), Components);
	return true;
}

// A pool of 3 pages, a radius over the whole region, a page swapped in and one unloaded a tick at most. Built with a view west of the region:
// the 3 pages nearest it drawn (give or take the margin, should the plots come back in more than one batch). The view moved east of it: each
// tick unloads the farthest page drawn and swaps in the nearest unloaded, one of each at most and never more than 3 drawn, until the 3 nearest
// the view are drawn (give or take the margin); no blocking flush meanwhile.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeResidencyPoolTest, "PCGPlugins.CSRoadNet.City.FacadeResidencyPool",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeResidencyPoolTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	FCSCityFacadeResidencyTests_CVars CVars;
	if (!CSCityFacadeResidencyTests_Set(*this, CVars, 10000.0, 10.0, 3, 1, 1)) return false;
	FCSCityFacadeResidencyTests_Scene Scene;
	if (!CSCityFacadeResidencyTests_Make(*this, Scene)) return false;
	ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(Scene.World, nullptr); };
	ACSRoadNetworkActor* Network = Scene.Network;
	const TArray<FVector2D> West = { FVector2D(-15000.0, 0.0) };
	const TArray<FVector2D> East = { FVector2D(15000.0, 0.0) };

	CSCityFacadeResidencyTests_Look(Network, West);
	Network->Rebuild();
	Network->FinishWrites();
	CSCityFacadeResidencyTests_Settled(*this, TEXT("west"), Network, false);
	TestEqual(TEXT("west: error"), Network->LastError, FString());
	const double Side = double(Network->BuildingTileSizeInUse) * 100.0;
	const FCSCityFacadeResidencyTests_Pages First = CSCityFacadeResidencyTests_Pages(*this, TEXT("west"), Network);
	TestEqual(TEXT("west: pages drawn"), First.Drawn.Num(), 3);
	TestTrue(FString::Printf(TEXT("west: pages unloaded (%d)"), First.Unloaded.Num()), First.Unloaded.Num() >= 3);
	FString Why;
	const bool bWestNearest = CSCityFacadeResidencyTests_Nearest(First, West, Side, 1000.0, Why);
	TestTrue(FString::Printf(TEXT("west: the 3 nearest drawn, give or take the margin (%s)"), *Why), bWestNearest);

	// East of the region: a page out and a page in a tick, watched tick by tick.
	CSCityFacadeResidencyTests_Look(Network, East);
	auto FromEast = [&East, Side](const FIntPoint& Key) { return CSCity::FacadeViewDistance(East, CSCityFacadeResidencyTests_Box(Key, Side)); };
	const int64 FlushesBefore = UCSMesh::GetBlockingFlushCount();
	FCSCityFacadeResidencyTests_Pages Now = First;
	int32 Ticks = 0;
	int32 Swaps = 0;
	int32 Over = 0;
	int32 Wrong = 0;
	for (; Ticks < 100 && Network->BuildingResidencyMovesForTest() != FIntPoint::ZeroValue; Ticks++)
	{
		double Farthest = 0.0;
		double Nearest = TNumericLimits<double>::Max();
		for (const FIntPoint& Key : Now.Drawn) Farthest = FMath::Max(Farthest, FromEast(Key));
		for (const FIntPoint& Key : Now.Unloaded) Nearest = FMath::Min(Nearest, FromEast(Key));
		CSCityFacadeResidencyTests_Tick(Network);
		const FCSCityFacadeResidencyTests_Pages Next = CSCityFacadeResidencyTests_Pages(*this, FString::Printf(TEXT("east, tick %d"), Ticks), Network);
		TArray<FIntPoint> Gone;
		TArray<FIntPoint> Came;
		for (const FIntPoint& Key : Now.Drawn) if (!Next.Drawn.Contains(Key)) Gone.Add(Key);
		for (const FIntPoint& Key : Next.Drawn) if (!Now.Drawn.Contains(Key)) Came.Add(Key);
		Over += Next.Drawn.Num() > 3 || Gone.Num() > 1 || Came.Num() > 1 ? 1 : 0;
		Wrong += Gone.Num() == 1 && FromEast(Gone[0]) != Farthest ? 1 : 0;
		Wrong += Came.Num() == 1 && FromEast(Came[0]) != Nearest ? 1 : 0;
		Swaps += Came.Num();
		Now = Next;
	}
	CSCityFacadeResidencyTests_Settle(Network);
	TestEqual(TEXT("east: blocking flushes"), UCSMesh::GetBlockingFlushCount() - FlushesBefore, int64(0));
	TestTrue(TEXT("east: settled"), Network->BuildingResidencyMovesForTest() == FIntPoint::ZeroValue && !CSCityFacadeResidencyTests_Busy(Network));
	AddInfo(FString::Printf(TEXT("east: %d pages swapped in over %d ticks"), Swaps, Ticks));
	TestTrue(TEXT("east: pages swapped in"), Swaps > 0);
	TestEqual(TEXT("east: ticks with more than 3 pages drawn, or more than a page in or out"), Over, 0);
	TestEqual(TEXT("east: ticks that unloaded other than the farthest page drawn, or swapped in other than the nearest unloaded"), Wrong, 0);
	const FCSCityFacadeResidencyTests_Pages Last = CSCityFacadeResidencyTests_Pages(*this, TEXT("east"), Network);
	TestEqual(TEXT("east: pages drawn"), Last.Drawn.Num(), 3);
	const bool bEastNearest = CSCityFacadeResidencyTests_Nearest(Last, East, Side, 1000.0, Why);
	TestTrue(FString::Printf(TEXT("east: the 3 nearest drawn, give or take the margin (%s)"), *Why), bEastNearest);
	return true;
}

// The residency on with no view: none set (FacadeViews follows no viewport while automation runs) and an empty list alike leave every page
// drawn. Pages unloaded come back once there is no view, a page a tick (CSCity.FacadeSwapInPages 1) in order of (row, column), and so they do
// with the residency switched off; no blocking flush meanwhile.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeResidencyNoViewsTest, "PCGPlugins.CSRoadNet.City.FacadeResidencyNoViews",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeResidencyNoViewsTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	FCSCityFacadeResidencyTests_CVars CVars;
	if (!CSCityFacadeResidencyTests_Set(*this, CVars, 100.0, 20.0, 0, 1, 0)) return false;
	FCSCityFacadeResidencyTests_Scene Scene;
	if (!CSCityFacadeResidencyTests_Make(*this, Scene)) return false;
	ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(Scene.World, nullptr); };
	ACSRoadNetworkActor* Network = Scene.Network;
	const TArray<FVector2D> None;
	const TArray<FVector2D> Away = { FVector2D(1.0e7, 1.0e7) };
	TArray<FVector2D, TInlineAllocator<4>> Views;

	CSCity::SetFacadeViewsForTest(Scene.World, nullptr);
	TestFalse(TEXT("none set: views"), CSCity::FacadeViews(Scene.World, Views));
	Network->Rebuild();
	Network->FinishWrites();
	CSCityFacadeResidencyTests_Settled(*this, TEXT("none set"), Network, false);
	TestEqual(TEXT("none set: error"), Network->LastError, FString());
	const FCSCityFacadeResidencyTests_Pages All = CSCityFacadeResidencyTests_Pages(*this, TEXT("none set"), Network);
	TestTrue(FString::Printf(TEXT("none set: pages (%d), every one drawn"), All.Drawn.Num()), All.Drawn.Num() > 2 && All.Unloaded.Num() == 0);
	CSCityFacadeResidencyTests_Look(Network, None);
	TestFalse(TEXT("empty: views"), CSCity::FacadeViews(Scene.World, Views));
	CSCityFacadeResidencyTests_Settled(*this, TEXT("empty"), Network, true);
	TestEqual(TEXT("empty: pages drawn"), CSCityFacadeResidencyTests_Pages(*this, TEXT("empty"), Network).Drawn.Num(), All.Drawn.Num());

	// Every page unloaded and back, a page a tick: the next by (row, column) each time.
	auto ComeBack = [&](const FString& Case)
	{
		const int64 Before = UCSMesh::GetBlockingFlushCount();
		FCSCityFacadeResidencyTests_Pages Now = CSCityFacadeResidencyTests_Pages(*this, Case, Network);
		TestEqual(Case + TEXT(": pages drawn before"), Now.Drawn.Num(), 0);
		int32 Ticks = 0;
		int32 Wrong = 0;
		for (; Ticks < 1000 && Now.Unloaded.Num() > 0; Ticks++)
		{
			const FIntPoint Next = Now.Unloaded[0];
			CSCityFacadeResidencyTests_Tick(Network);
			const FCSCityFacadeResidencyTests_Pages After = CSCityFacadeResidencyTests_Pages(*this, FString::Printf(TEXT("%s, tick %d"), *Case, Ticks), Network);
			Wrong += After.Drawn.Num() == Now.Drawn.Num() + 1 && After.Drawn.Contains(Next) ? 0 : 1;
			Now = After;
		}
		CSCityFacadeResidencyTests_Settle(Network);
		TestEqual(Case + TEXT(": ticks it took"), Ticks, All.Drawn.Num());
		TestEqual(Case + TEXT(": ticks that did not swap in the next page by (row, column) alone"), Wrong, 0);
		TestEqual(Case + TEXT(": pages drawn at last"), CSCityFacadeResidencyTests_Pages(*this, Case + TEXT(", at last"), Network).Drawn.Num(), All.Drawn.Num());
		TestEqual(Case + TEXT(": blocking flushes"), UCSMesh::GetBlockingFlushCount() - Before, int64(0));
	};
	CSCityFacadeResidencyTests_Look(Network, Away);
	CSCityFacadeResidencyTests_Settled(*this, TEXT("away"), Network, true);
	CSCityFacadeResidencyTests_Look(Network, None);
	ComeBack(TEXT("no view"));
	CSCityFacadeResidencyTests_Look(Network, Away);
	CSCityFacadeResidencyTests_Settled(*this, TEXT("away again"), Network, true);
	TestTrue(TEXT("CSCity.FacadeResidency"), CVars.Set(TEXT("CSCity.FacadeResidency"), TEXT("0")));
	ComeBack(TEXT("switched off"));
	return true;
}

// Edits while every page is unloaded, against a map of the same scene that made them with every page drawn (no view): an alley taken away, the
// second building style and 6 storeys painted over the page with the most plots. Swapped in: every family's visible instances bit for bit
// that map's, its plots and buildings too. Before that, an alley taken away in a transaction and the transaction undone while unloaded (the
// undo restores the network's own properties too: it is in the transaction as the alley's parent): the plots as built, and swapped in, what
// was drawn before. No blocking flush as the pages unload or swap in.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeResidencyEditsTest, "PCGPlugins.CSRoadNet.City.FacadeResidencyEdits",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeResidencyEditsTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UCSCityFacadeKit* Kit = UCSCityFacadeKit::Default();
	if (!TestNotNull(TEXT("default kit"), Kit)) return false;
	// The second style's kit: the default's modules, every window on the front and none on the sides or the back (City.StreetAirStyles'); held
	// across the two maps.
	const TStrongObjectPtr<UCSCityFacadeKit> SecondKit(DuplicateObject<UCSCityFacadeKit>(Kit, GetTransientPackage()));
	SecondKit->WindowChance = 1.0f;
	SecondKit->SideWindowChance = 0.0f;
	SecondKit->BackWindowChance = 0.0f;
	FCSCityFacadeResidencyTests_CVars CVars;
	if (!CSCityFacadeResidencyTests_Set(*this, CVars, 100.0, 20.0, 0, 0, 0)) return false;
	const TArray<FVector2D> None;
	const TArray<FVector2D> Away = { FVector2D(1.0e7, 1.0e7) };
	// A map of the scene with a field, built with no view; its network takes the second kit for style 1.
	auto BuildScene = [this, &SecondKit, &None](FCSCityFacadeResidencyTests_Scene& Out)
	{
		if (!CSCityFacadeResidencyTests_Make(*this, Out, /*bField*/ true)) return false;
		Out.Network->StyleKits = { SecondKit.Get() };
		CSCityFacadeResidencyTests_Look(Out.Network, None);
		Out.Network->Rebuild();
		Out.Network->FinishWrites();
		CSCityFacadeResidencyTests_Settled(*this, TEXT("built"), Out.Network, false);
		return TestEqual(TEXT("built: error"), Out.Network->LastError, FString());
	};
	// The strokes: the second style and 6 storeys over a square.
	auto PaintPage = [](const FCSCityFacadeResidencyTests_Scene& In, const FBox2D& Box)
	{
		In.Field->SetBuildingStyleInBox(Box.Min, Box.Max, 1);
		In.Field->SetBuildingStoreysInBox(Box.Min, Box.Max, 6);
		In.Field->EnsureCpuCopy();
	};

	// The map that makes the edits with every page drawn: what it draws before and after them.
	FCSCityFacadeResidencyTests_Drawn Built;
	FCSCityFacadeResidencyTests_Drawn Edited;
	TArray<CSCity::FLot> BuiltLots;
	TArray<CSCity::FLot> EditedLots;
	int32 EditedBuildings = 0;
	FIntPoint Painted = FIntPoint::ZeroValue;
	double Side = 0.0;
	int32 Alley = INDEX_NONE;
	{
		FCSCityFacadeResidencyTests_Scene Reference;
		if (!BuildScene(Reference)) return false;
		ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(Reference.World, nullptr); };
		Built = CSCityFacadeResidencyTests_Read(Reference.Network);
		BuiltLots = Reference.Network->LotsForTest();
		Side = double(Reference.Network->BuildingTileSizeInUse) * 100.0;
		// The page with the most plots (by their middles), and the alley in the middle of the region's list.
		TMap<FIntPoint, int32> Plots;
		for (const CSCity::FLot& Lot : BuiltLots) Plots.FindOrAdd(FIntPoint(FMath::FloorToInt32(Lot.Centre.X / Side), FMath::FloorToInt32(Lot.Centre.Y / Side)))++;
		int32 Most = 0;
		for (const TPair<FIntPoint, int32>& Page : Plots)
		{
			if (Page.Value <= Most) continue;
			Most = Page.Value;
			Painted = Page.Key;
		}
		Alley = Reference.Region->Generated.Num() / 2;
		AddInfo(FString::Printf(TEXT("reference: %d plots, the most (%d) in page (%d, %d); alley %d of %d taken away"), BuiltLots.Num(), Most, Painted.X, Painted.Y, Alley, Reference.Region->Generated.Num()));
		if (!TestTrue(TEXT("reference: the alley"), IsValid(Reference.Region->Generated[Alley]))) return false;
		Reference.Region->Generated[Alley]->Destroy();
		PaintPage(Reference, CSCityFacadeResidencyTests_Box(Painted, Side));
		Reference.Network->Rebuild();
		Reference.Network->FinishWrites();
		CSCityFacadeResidencyTests_Settled(*this, TEXT("reference, edited"), Reference.Network, false);
		TestEqual(TEXT("reference, edited: error"), Reference.Network->LastError, FString());
		Edited = CSCityFacadeResidencyTests_Read(Reference.Network);
		EditedLots = Reference.Network->LotsForTest();
		EditedBuildings = Reference.Network->NumBuildings;
		CSCityFacadeResidencyTests_TestSameLots(*this, TEXT("reference, edited: the plots changed"), EditedLots, BuiltLots, false);
		CSCityFacadeResidencyTests_TestSame(*this, TEXT("reference, edited: the page painted drawn otherwise"), CSCityFacadeResidencyTests_OfPage(Edited, Painted), CSCityFacadeResidencyTests_OfPage(Built, Painted), false);
	}

	// The same scene in a map of its own, the edits made while every page is unloaded.
	FCSCityFacadeResidencyTests_Scene Scene;
	if (!BuildScene(Scene)) return false;
	ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(Scene.World, nullptr); };
	ACSRoadNetworkActor* Network = Scene.Network;
	const FCSCityFacadeResidencyTests_Drawn Before = CSCityFacadeResidencyTests_Read(Network);
	CSCityFacadeResidencyTests_TestSame(*this, TEXT("built: drawn as the other map"), Before, Built);
	CSCityFacadeResidencyTests_TestSameLots(*this, TEXT("built: the other map's plots"), Network->LotsForTest(), BuiltLots);
	const int32 NumPages = CSCityFacadeResidencyTests_Pages(*this, TEXT("built"), Network).Drawn.Num();
	CSCityFacadeResidencyTests_Look(Network, Away);
	CSCityFacadeResidencyTests_Settled(*this, TEXT("away"), Network, true);
	TestEqual(TEXT("away: pages drawn"), CSCityFacadeResidencyTests_Pages(*this, TEXT("away"), Network).Drawn.Num(), 0);

	// The alley taken away in a transaction, and the transaction undone, while unloaded.
	ACSRoadSplineActor* Gone = Scene.Region->Generated.IsValidIndex(Alley) ? Scene.Region->Generated[Alley].Get() : nullptr;
	if (!TestTrue(TEXT("the alley"), IsValid(Gone))) return false;
	{
		const FScopedTransaction Transaction(NSLOCTEXT("CSCityFacadeResidencyTests", "DeleteAlley", "Delete Alley"));
		Gone->Modify();
		Scene.World->EditorDestroyActor(Gone, /*bShouldModifyLevel*/ true);
	}
	CSCityFacadeResidencyTests_Settled(*this, TEXT("deleted"), Network, false);
	// Logged only: without reslots the street layer keeps the base's anchors, the alley's own plots among them, and an obstacle gone changes
	// only what it cut (CSCityLotsGpu.h, NoteRoad).
	FString Why;
	const bool bDeletedSame = CSCityFacadeResidencyTests_SameLots(Network->LotsForTest(), BuiltLots, Why);
	AddInfo(FString::Printf(TEXT("deleted: the plots %s"), bDeletedSame ? TEXT("as built") : *FString::Printf(TEXT("changed (%s)"), *Why)));
	TestEqual(TEXT("deleted: pages drawn"), CSCityFacadeResidencyTests_Pages(*this, TEXT("deleted"), Network).Drawn.Num(), 0);
	TestTrue(TEXT("undo: undone"), GEditor->UndoTransaction());
	TestTrue(TEXT("undo: the alley back"), IsValid(Gone));
	CSCityFacadeResidencyTests_Settled(*this, TEXT("undone"), Network, false);
	CSCityFacadeResidencyTests_TestSameLots(*this, TEXT("undone: the plots as built"), Network->LotsForTest(), BuiltLots);
	TestEqual(TEXT("undone: pages drawn"), CSCityFacadeResidencyTests_Pages(*this, TEXT("undone"), Network).Drawn.Num(), 0);
	CSCityFacadeResidencyTests_Look(Network, None);
	CSCityFacadeResidencyTests_Settled(*this, TEXT("undone, swapped in"), Network, true);
	TestEqual(TEXT("undone, swapped in: pages drawn"), CSCityFacadeResidencyTests_Pages(*this, TEXT("undone, swapped in"), Network).Drawn.Num(), NumPages);
	CSCityFacadeResidencyTests_TestSame(*this, TEXT("undone, swapped in: drawn as built"), CSCityFacadeResidencyTests_Read(Network), Before);

	// Away again, and the edits made.
	CSCityFacadeResidencyTests_Look(Network, Away);
	CSCityFacadeResidencyTests_Settled(*this, TEXT("away again"), Network, true);
	Gone->Destroy();
	PaintPage(Scene, CSCityFacadeResidencyTests_Box(Painted, Side));
	Network->Rebuild();
	Network->FinishWrites();
	CSCityFacadeResidencyTests_Settled(*this, TEXT("edited"), Network, false);
	TestEqual(TEXT("edited: error"), Network->LastError, FString());
	TestEqual(TEXT("edited: pages drawn"), CSCityFacadeResidencyTests_Pages(*this, TEXT("edited"), Network).Drawn.Num(), 0);
	CSCityFacadeResidencyTests_TestSameLots(*this, TEXT("edited: the plots the other map made"), Network->LotsForTest(), EditedLots);
	TestEqual(TEXT("edited: the buildings the other map made"), Network->NumBuildings, EditedBuildings);
	CSCityFacadeResidencyTests_Look(Network, None);
	CSCityFacadeResidencyTests_Settled(*this, TEXT("edited, swapped in"), Network, true);
	const FCSCityFacadeResidencyTests_Drawn After = CSCityFacadeResidencyTests_Read(Network);
	CSCityFacadeResidencyTests_TestSame(*this, TEXT("edited, swapped in: drawn as the other map drew the edits"), After, Edited);
	CSCityFacadeResidencyTests_TestSame(*this, TEXT("edited, swapped in: the page painted drawn otherwise than before"), CSCityFacadeResidencyTests_OfPage(After, Painted), CSCityFacadeResidencyTests_OfPage(Before, Painted), false);
	return true;
}

// Pages of two 64 m tiles a side, some drawn and some unloaded (a view west of the region, a radius of 100 m); the tiles made 32 m and a page
// a tile with some unloaded. Settled: no page of the old size left, the same buildings, every tile on its own page, no page within the radius
// unloaded and none past the radius and the margin drawn, nothing left to write. The view moved east: pages swap in at the new size as ever,
// with no blocking flush.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeResidencyTileSizeTest, "PCGPlugins.CSRoadNet.City.FacadeResidencyTileSize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeResidencyTileSizeTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	FCSCityFacadeResidencyTests_CVars CVars;
	if (!CSCityFacadeResidencyTests_Set(*this, CVars, 100.0, 20.0, 0, 0, 0, /*PageTiles*/ 2)) return false;
	FCSCityFacadeResidencyTests_Scene Scene;
	if (!CSCityFacadeResidencyTests_Make(*this, Scene)) return false;
	ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(Scene.World, nullptr); };
	ACSRoadNetworkActor* Network = Scene.Network;
	const TArray<FVector2D> West = { FVector2D(-15000.0, 0.0) };
	const TArray<FVector2D> East = { FVector2D(15000.0, 0.0) };

	CSCityFacadeResidencyTests_Look(Network, West);
	Network->Rebuild();
	Network->FinishWrites();
	CSCityFacadeResidencyTests_Settled(*this, TEXT("64 m"), Network, false);
	TestEqual(TEXT("64 m: error"), Network->LastError, FString());
	const FCSCityFacadeResidencyTests_Pages Big = CSCityFacadeResidencyTests_Pages(*this, TEXT("64 m"), Network);
	TestTrue(FString::Printf(TEXT("64 m: pages drawn (%d) and unloaded (%d)"), Big.Drawn.Num(), Big.Unloaded.Num()), Big.Drawn.Num() > 0 && Big.Unloaded.Num() > 0);
	CSCityFacadeResidencyTests_Check(*this, TEXT("64 m"), Network, Big, West, 2.0 * double(Network->BuildingTileSizeInUse) * 100.0, 10000.0, 2000.0);
	const int32 Buildings = Network->NumBuildings;

	// 32 m tiles, a page each, by a tick's build.
	TestTrue(TEXT("CSCity.BuildingPageTiles"), CVars.Set(TEXT("CSCity.BuildingPageTiles"), TEXT("1")));
	Network->BuildingTileSize = 32.0f;
	Network->RequestRebuild();
	CSRoadTest::TickBuild(Network);
	Network->FinishWrites();
	CSCityFacadeResidencyTests_Settled(*this, TEXT("32 m"), Network, false);
	// The old pages go as the pages over them settle, once what landed is looked at (ReleaseOldTiles).
	Network->FinishWrites();
	TestEqual(TEXT("32 m: error"), Network->LastError, FString());
	TestEqual(TEXT("32 m: tiles in use"), Network->BuildingTileSizeInUse, 32.0f);
	int32 Retired = 0;
	Network->BuildingPagesForTest(&Retired);
	TestEqual(TEXT("32 m: pages of the old size left"), Retired, 0);
	TestEqual(TEXT("32 m: the same buildings"), Network->NumBuildings, Buildings);
	const double Side = double(Network->BuildingTileSizeInUse) * 100.0;
	const FCSCityFacadeResidencyTests_Pages Small = CSCityFacadeResidencyTests_Pages(*this, TEXT("32 m"), Network);
	TestTrue(FString::Printf(TEXT("32 m: pages drawn (%d) and unloaded (%d)"), Small.Drawn.Num(), Small.Unloaded.Num()), Small.Drawn.Num() > 0 && Small.Unloaded.Num() > 0);
	CSCityFacadeResidencyTests_Check(*this, TEXT("32 m"), Network, Small, West, Side, 10000.0, 2000.0);
	int32 Misplaced = 0;
	for (const TPair<FIntPoint, uint32>& Tile : Network->BuildingTileSerialsForTest()) Misplaced += Network->BuildingPageKeyForTest(Tile.Key) == Tile.Key ? 0 : 1;
	TestEqual(TEXT("32 m: tiles off their own page"), Misplaced, 0);

	// East of the region: pages swap in at the new size.
	const int32 SwappedBefore = Network->BuildingPagesSwappedIn;
	CSCityFacadeResidencyTests_Look(Network, East);
	CSCityFacadeResidencyTests_Settled(*this, TEXT("east"), Network, true);
	const FCSCityFacadeResidencyTests_Pages Moved = CSCityFacadeResidencyTests_Pages(*this, TEXT("east"), Network);
	TestTrue(FString::Printf(TEXT("east: pages drawn (%d) and unloaded (%d)"), Moved.Drawn.Num(), Moved.Unloaded.Num()), Moved.Drawn.Num() > 0 && Moved.Unloaded.Num() > 0);
	CSCityFacadeResidencyTests_Check(*this, TEXT("east"), Network, Moved, East, Side, 10000.0, 2000.0);
	const int32 Swapped = Network->BuildingPagesSwappedIn - SwappedBefore;
	TestTrue(FString::Printf(TEXT("east: pages swapped in (%d)"), Swapped), Swapped > 0);
	TestEqual(TEXT("east: the same buildings"), Network->NumBuildings, Buildings);
	return true;
}

namespace
{
// A frame for the owners no road network ticks, as the editor runs it: the core ticker on by a residency period and a little (their tickers
// ask, the GPU writes land), then the render thread and the GPU given a moment (a flush of the test's own: UCSMesh does not count it).
void CSCityFacadeResidencyTests_TickManual()
{
	FTSTicker::GetCoreTicker().Tick(float(CSCity::FacadeResidencyPeriod) + 0.01f);
	FlushRenderingCommands();
	FPlatformProcess::Sleep(0.002f);
}

// Such frames until no write is on its way and Done says so (3000 at most): false if that never came. The blocking flushes UCSMesh counted
// meanwhile in OutFlushes.
bool CSCityFacadeResidencyTests_SettleManual(TFunctionRef<bool()> Done, int64& OutFlushes)
{
	const int64 Before = UCSMesh::GetBlockingFlushCount();
	bool bDone = false;
	for (int32 Frame = 0; Frame < 3000 && !bDone; Frame++)
	{
		CSCityFacadeResidencyTests_TickManual();
		bDone = CSMeshWrite::MeshWritesInFlight() == 0 && Done();
	}
	OutFlushes = UCSMesh::GetBlockingFlushCount() - Before;
	return bDone;
}

// A city field's building of 20 by 14 m whose footprint's middle is at Middle, facing +Y, on the ground (as City.ManualFacades's).
FCSCityManualLot CSCityFacadeResidencyTests_Lot(const FVector2D& Middle, uint32 Seed)
{
	FCSCityManualLot Lot;
	Lot.Origin = ECSCityManualLotOrigin::Placed;
	Lot.Seed = Seed;
	const FVector2D Hx(1000.0, 0.0);
	const FVector2D Hy(0.0, 700.0);
	Lot.Corners = { Middle - Hx - Hy, Middle + Hx - Hy, Middle + Hx + Hy, Middle - Hx + Hy };
	Lot.Centre = Middle;
	Lot.Front = FVector2D(0.0, 1.0);
	Lot.Width = 2000.0;
	Lot.Depth = 1400.0;
	Lot.Height = 1500.0;
	return Lot;
}

// What a building placed by hand or a street draws, every write landed: its Facade's families (a bank's slot each), by index.
FCSCityFacadeResidencyTests_Drawn CSCityFacadeResidencyTests_ReadFacade(const TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>& Facade)
{
	CSMeshWrite::LandMeshWrites();
	FlushRenderingCommands();
	FCSCityFacadeResidencyTests_Drawn Out;
	for (int32 Family = 0; Family < Facade.Num(); Family++)
	{
		TArray<FCSCityFacadeResidencyTests_Row> Visible = CSCityFacadeResidencyTests_Visible(Facade[Family]);
		if (Visible.Num() > 0) Out.Add(FString::Printf(TEXT("family %d"), Family), MoveTemp(Visible));
	}
	return CSCityFacadeResidencyTests_Sorted(MoveTemp(Out));
}

// What a city field's cold pages draw, every write landed: by page, bank, slot and mesh.
FCSCityFacadeResidencyTests_Drawn CSCityFacadeResidencyTests_ReadManual(const CSCity::FManualFacades& Facades, TConstArrayView<FIntPoint> Keys)
{
	CSMeshWrite::LandMeshWrites();
	FlushRenderingCommands();
	FCSCityFacadeResidencyTests_Drawn Out;
	for (const FIntPoint& Key : Keys) if (const TSharedPtr<CSCity::FFacadePage> Page = Facades.PageForTest(Key)) CSCityFacadeResidencyTests_ReadPage(Key, *Page, Out);
	return CSCityFacadeResidencyTests_Sorted(MoveTemp(Out));
}

// An actor's live GPU instanced components whose names start with Prefix (a page's components are named after it: Facade, Manual...).
int32 CSCityFacadeResidencyTests_Named(const AActor* Actor, const TCHAR* Prefix)
{
	TArray<UCSGpuInstancedMeshComponent*> Components;
	Actor->GetComponents<UCSGpuInstancedMeshComponent>(Components);
	int32 Out = 0;
	for (const UCSGpuInstancedMeshComponent* Component : Components) Out += IsValid(Component) && Component->GetName().StartsWith(Prefix) ? 1 : 0;
	return Out;
}

// The live components an owner's array holds.
int32 CSCityFacadeResidencyTests_Held(const TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>& Facade)
{
	int32 Out = 0;
	for (const UCSGpuInstancedMeshComponent* Component : Facade) Out += IsValid(Component) ? 1 : 0;
	return Out;
}
}

// The owners no road network ticks (CSCityFacade.h, "Residency"): a building placed by hand, a street and a city field's buildings, each asking
// from a core ticker of its own (run here a residency period a frame). Built with a view near them, all drawn. The view 100 km off: each
// unloaded with no blocking flush, its components destroyed and its array empty. Unloaded, each edited in a transaction and the edit undone
// (the building moved, the street emptied, a field building moved into the next page, another taken out of it): laid out and scanned as
// ever, nothing drawn, the field's pages kept unloaded while a building is in them and decided on again when one comes into an empty one. The
// view back: each drawn again with no blocking flush, bit for bit as before. A field building's hot page (a handle's) stays with the view
// off, and the building cooled back into its unloaded page has that drawn at once; with no view at all, every page comes back.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeResidencyManualTest, "PCGPlugins.CSRoadNet.City.FacadeResidencyManual",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeResidencyManualTest::RunTest(const FString& Parameters)
{
	if (!TestNotNull(TEXT("the default kit (Scripts/CS2Road/MakeFacadeKit.py)"), UCSCityFacadeKit::Default()) || !TestNotNull(TEXT("editor"), GEditor)) return false;
	FCSCityFacadeResidencyTests_CVars CVars;
	// A radius of 1 km round the view near them, no pool, no limit a tick.
	if (!CSCityFacadeResidencyTests_Set(*this, CVars, 1000.0, 200.0, 0, 0, 0)) return false;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ON_SCOPE_EXIT { CSCity::SetFacadeViewsForTest(World, nullptr); };
	const TArray<FVector2D> Near = { FVector2D(5000.0, 0.0) };
	const TArray<FVector2D> Away = { FVector2D(1.0e7, 1.0e7) };
	CSCity::SetFacadeViewsForTest(World, &Near);

	// The field first (the writes read it); a building 200 m south of the view, a street 200 m north; the field's buildings A and B in the
	// page at the origin, C in the next one east (512 m squares).
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	ACSCityBuildingActor* Building = World->SpawnActor<ACSCityBuildingActor>(FVector(2000.0, -20000.0, 0.0), FRotator::ZeroRotator);
	ACSCityStreetActor* Street = World->SpawnActor<ACSCityStreetActor>();
	if (!TestNotNull(TEXT("field"), Field) || !TestNotNull(TEXT("building"), Building) || !TestNotNull(TEXT("street"), Street)) return false;
	Street->ApplyFabric(ECSCityFabric::StreetWall);
	Street->Sides = ECSCityStreetSides::Right;
	Street->StreetWidth = 10.0f;
	Street->bOnGround = false;
	Street->Street->SetSplinePoints({ FVector(0.0, 20000.0, 0.0), FVector(12000.0, 20000.0, 0.0) }, ESplineCoordinateSpace::World);
	Street->Rebuild();
	const FIntPoint Origin(0, 0);
	const FIntPoint East(1, 0);
	const TArray<FIntPoint> Squares = { Origin, East };
	const int64 A = Field->AddManualLot(CSCityFacadeResidencyTests_Lot(FVector2D(5000.0, 3000.0), 7));
	const int64 B = Field->AddManualLot(CSCityFacadeResidencyTests_Lot(FVector2D(9000.0, 3000.0), 8));
	const int64 C = Field->AddManualLot(CSCityFacadeResidencyTests_Lot(FVector2D(60000.0, 3000.0), 9));
	CSMeshWrite::LandMeshWrites();
	const CSCity::FManualFacades* Facades = Field->ManualFacadesForTest();
	if (!TestNotNull(TEXT("the field's facades"), Facades)) return false;
	const int32 StreetBuildings = Street->NumBuildings;
	TestFalse(TEXT("near: the building drawn"), Building->IsFacadeUnloadedForTest());
	TestFalse(TEXT("near: the street drawn"), Street->IsFacadeUnloadedForTest());
	TestTrue(FString::Printf(TEXT("near: the street's buildings (%d)"), StreetBuildings), StreetBuildings > 0);
	TestEqual(TEXT("near: the field's pages drawn"), Facades->PagesForTest(), 2);
	TestEqual(TEXT("near: the field's pages unloaded"), Facades->UnloadedForTest().Num(), 0);
	const FCSCityFacadeResidencyTests_Drawn BuildingWas = CSCityFacadeResidencyTests_ReadFacade(Building->Facade);
	const FCSCityFacadeResidencyTests_Drawn StreetWas = CSCityFacadeResidencyTests_ReadFacade(Street->Facade);
	const FCSCityFacadeResidencyTests_Drawn FieldWas = CSCityFacadeResidencyTests_ReadManual(*Facades, Squares);
	TestTrue(TEXT("near: the building draws"), BuildingWas.Num() > 0);
	TestTrue(TEXT("near: the street draws"), StreetWas.Num() > 0);
	TestTrue(TEXT("near: the field draws in both pages"), CSCityFacadeResidencyTests_OfPage(FieldWas, Origin).Num() > 0 && CSCityFacadeResidencyTests_OfPage(FieldWas, East).Num() > 0);
	TArray<TWeakObjectPtr<UCSGpuInstancedMeshComponent>> Made;
	for (const AActor* Actor : TArray<const AActor*>{ Field, Building, Street })
	{
		TArray<UCSGpuInstancedMeshComponent*> Components;
		Actor->GetComponents<UCSGpuInstancedMeshComponent>(Components);
		for (UCSGpuInstancedMeshComponent* Component : Components) if (IsValid(Component)) Made.Add(Component);
	}
	auto Drawn = [&]()
	{
		return CSCityFacadeResidencyTests_Named(Field, TEXT("Manual")) + CSCityFacadeResidencyTests_Named(Building, TEXT("Facade")) + CSCityFacadeResidencyTests_Named(Street, TEXT("Facade"))
			+ CSCityFacadeResidencyTests_Held(Building->Facade) + CSCityFacadeResidencyTests_Held(Street->Facade);
	};
	TestTrue(FString::Printf(TEXT("near: components (%d)"), Made.Num()), Made.Num() > 0 && Drawn() > 0);

	// The view 100 km off: each unloaded.
	CSCity::SetFacadeViewsForTest(World, &Away);
	int64 Flushes = 0;
	const bool bUnloaded = CSCityFacadeResidencyTests_SettleManual([&]() { return Building->IsFacadeUnloadedForTest() && Street->IsFacadeUnloadedForTest() && Facades->PagesForTest() == 0; }, Flushes);
	TestTrue(TEXT("away: each unloaded"), bUnloaded);
	TestEqual(TEXT("away: blocking flushes"), Flushes, int64(0));
	TestEqual(TEXT("away: the field's pages unloaded"), Facades->UnloadedForTest().Num(), 2);
	int32 Left = 0;
	for (const TWeakObjectPtr<UCSGpuInstancedMeshComponent>& Component : Made) Left += Component.IsValid() ? 1 : 0;
	TestEqual(TEXT("away: components left"), Left, 0);
	TestEqual(TEXT("away: drawn"), Drawn(), 0);

	// Unloaded, the building moved and the street emptied, each in a transaction; then both undone.
	const int32 BuildingWrites = Building->WritesForTest();
	{
		const FScopedTransaction Transaction(FText::FromString(TEXT("Move the building")));
		Building->Modify();
		Building->SetActorLocation(FVector(4000.0, -20000.0, 0.0));
		Building->Rebuild();
	}
	{
		const FScopedTransaction Transaction(FText::FromString(TEXT("Empty the street")));
		Street->Modify();
		Street->Vacancy = 1.0f;
		Street->Rebuild();
	}
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("edited unloaded: the street laid out again (every plot open)"), Street->NumBuildings, 0);
	TestEqual(TEXT("edited unloaded: the building not written"), Building->WritesForTest(), BuildingWrites);
	TestEqual(TEXT("edited unloaded: drawn"), Drawn(), 0);
	TestTrue(TEXT("street's edit undone"), GEditor->UndoTransaction());
	TestTrue(TEXT("building's move undone"), GEditor->UndoTransaction());
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("undone unloaded: the street's buildings"), Street->NumBuildings, StreetBuildings);
	TestTrue(TEXT("undone unloaded: the building where it was"), Building->GetActorLocation().Equals(FVector(2000.0, -20000.0, 0.0)));
	TestTrue(TEXT("undone unloaded: both still unloaded"), Building->IsFacadeUnloadedForTest() && Street->IsFacadeUnloadedForTest());
	TestEqual(TEXT("undone unloaded: drawn"), Drawn(), 0);

	// A moved into the page east and the move undone; C, the page east's only building, taken out and put back.
	FIntPoint Page;
	{
		const FScopedTransaction Transaction(FText::FromString(TEXT("Move a field building")));
		Field->MoveManualLot(A, FVector(50000.0, 0.0, 0.0));
		Field->EndManualEdit();
	}
	Field->FindManualLot(A);
	CSMeshWrite::LandMeshWrites();
	TestTrue(TEXT("A moved: kept in the page east"), Facades->ColdPageOfForTest(A, Page) && Page == East);
	TestTrue(TEXT("A moved: both pages still unloaded (B still in the one at the origin)"), Facades->UnloadedForTest().Contains(Origin) && Facades->UnloadedForTest().Contains(East));
	TestTrue(TEXT("A's move undone"), GEditor->UndoTransaction());
	CSMeshWrite::LandMeshWrites();
	TestTrue(TEXT("A's move undone: kept in the page at the origin"), Facades->ColdPageOfForTest(A, Page) && Page == Origin);
	{
		const FScopedTransaction Transaction(FText::FromString(TEXT("Take a field building out")));
		Field->RemoveManualLot(C);
	}
	CSMeshWrite::LandMeshWrites();
	TestFalse(TEXT("C out: the page east forgotten with its last building"), Facades->UnloadedForTest().Contains(East));
	TestTrue(TEXT("C's removal undone"), GEditor->UndoTransaction());
	CSMeshWrite::LandMeshWrites();
	TestTrue(TEXT("C back: kept in the page east, decided on again (unloaded)"), Facades->ColdPageOfForTest(C, Page) && Page == East && Facades->UnloadedForTest().Contains(East));
	TestEqual(TEXT("field edited unloaded: pages drawn"), Facades->PagesForTest(), 0);
	TestEqual(TEXT("field edited unloaded: drawn"), Drawn(), 0);
	// What the undos started (the field's runs among it) landed, the view away still: what the next step counts is the residency's.
	TestTrue(TEXT("field edited unloaded: settled"), CSCityFacadeResidencyTests_SettleManual([&]() { return !Field->IsReadbackPending(); }, Flushes));
	TestEqual(TEXT("field edited unloaded, settled: pages drawn"), Facades->PagesForTest(), 0);

	// The view back: each drawn again as it was.
	CSCity::SetFacadeViewsForTest(World, &Near);
	const bool bBack = CSCityFacadeResidencyTests_SettleManual([&]() { return !Building->IsFacadeUnloadedForTest() && !Street->IsFacadeUnloadedForTest() && Facades->UnloadedForTest().Num() == 0; }, Flushes);
	TestTrue(TEXT("near again: each drawn"), bBack);
	TestEqual(TEXT("near again: blocking flushes"), Flushes, int64(0));
	TestEqual(TEXT("near again: the field's pages drawn"), Facades->PagesForTest(), 2);
	CSCityFacadeResidencyTests_TestSame(*this, TEXT("near again: the building as before"), CSCityFacadeResidencyTests_ReadFacade(Building->Facade), BuildingWas);
	CSCityFacadeResidencyTests_TestSame(*this, TEXT("near again: the street as before"), CSCityFacadeResidencyTests_ReadFacade(Street->Facade), StreetWas);
	CSCityFacadeResidencyTests_TestSame(*this, TEXT("near again: the field as before"), CSCityFacadeResidencyTests_ReadManual(*Facades, Squares), FieldWas);

	// A handled (its hot page, following a handle): its cold key gone once that has landed; the view away: the cold pages unloaded, the hot one
	// not.
	USceneComponent* Handle = NewObject<USceneComponent>(Field, TEXT("FacadeResidencyManualHandle"));
	Handle->SetupAttachment(Field->GetRootComponent());
	Handle->RegisterComponent();
	Handle->SetWorldLocation(FVector(5000.0, 3000.0, 1500.0));
	Field->HeatManualLot(A, Handle);
	CSMeshWrite::LandMeshWrites();
	CSCityFacadeResidencyTests_TickManual();
	const TSharedPtr<CSCity::FFacadePage> Hot = Facades->HotPageForTest(A);
	TestTrue(TEXT("hot: its page written"), Hot && CSCity::FacadeKeyState(*Hot, FIntPoint::ZeroValue) == CSCity::EFacadeKeyState::Written);
	TestFalse(TEXT("hot: out of its cold page"), Facades->ColdPageOfForTest(A, Page));
	TArray<TWeakObjectPtr<UCSGpuInstancedMeshComponent>> HotComponents;
	if (Hot) for (UCSGpuInstancedMeshComponent* Component : CSCity::FacadePageComponents(*Hot)) HotComponents.Add(Component);
	TestTrue(TEXT("hot: components"), HotComponents.Num() > 0);
	CSCity::SetFacadeViewsForTest(World, &Away);
	TestTrue(TEXT("hot, away: settled"), CSCityFacadeResidencyTests_SettleManual([&]() { return Facades->PagesForTest() == 0; }, Flushes));
	TestEqual(TEXT("hot, away: the cold pages unloaded"), Facades->UnloadedForTest().Num(), 2);
	TestTrue(TEXT("hot, away: its page still there"), Facades->HotPageForTest(A) == Hot);
	int32 HotLeft = 0;
	for (const TWeakObjectPtr<UCSGpuInstancedMeshComponent>& Component : HotComponents) HotLeft += Component.IsValid() ? 1 : 0;
	TestEqual(TEXT("hot, away: its components still there"), HotLeft, HotComponents.Num());

	// Cooled where it is, into the unloaded page at the origin: that page drawn at once (the view away still), with B; the hot page gone once
	// A's cold key there has landed, and the page unloaded again once nothing waits on it.
	Field->CoolManualLot(A);
	CSMeshWrite::LandMeshWrites();
	const TSharedPtr<CSCity::FFacadePage> Cold = Facades->PageForTest(Origin);
	TestTrue(TEXT("cooled: the page at the origin drawn at once"), Cold.IsValid() && !Facades->UnloadedForTest().Contains(Origin));
	TestTrue(TEXT("cooled: A's key written there"), Cold && CSCity::FacadeKeyState(*Cold, CSCity::ManualFacadeKey(A)) == CSCity::EFacadeKeyState::Written);
	TestTrue(TEXT("cooled: B's too"), Cold && CSCity::FacadeKeyState(*Cold, CSCity::ManualFacadeKey(B)) == CSCity::EFacadeKeyState::Written);
	TestTrue(TEXT("cooled: the page east still unloaded"), Facades->UnloadedForTest().Contains(East));
	const bool bCooled = CSCityFacadeResidencyTests_SettleManual([&]() { return !Facades->HotPageForTest(A).IsValid() && Facades->PagesForTest() == 0; }, Flushes);
	TestTrue(TEXT("cooled: the hot page gone, then the page at the origin unloaded again"), bCooled);

	// No view at all (as automation has): every page back.
	CSCity::SetFacadeViewsForTest(World, nullptr);
	const bool bAll = CSCityFacadeResidencyTests_SettleManual([&]() { return !Building->IsFacadeUnloadedForTest() && !Street->IsFacadeUnloadedForTest() && Facades->UnloadedForTest().Num() == 0; }, Flushes);
	TestTrue(TEXT("no view: each drawn again"), bAll);
	TestEqual(TEXT("no view: the field's pages drawn"), Facades->PagesForTest(), 2);
	return true;
}

#endif
