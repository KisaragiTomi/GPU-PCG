// CityEditGpu P8, step 1 (CSCityLotsGpu.h, what the CPU does per edit): with CSCity.LotsRoadMap 1 a build that may change the roads starts the
// batch buildings' derive and building dirty tile scan once its road map is written, what came meanwhile merged into them; with it 0 as before.
// A street of plots on both sides along +X at y = 0, 160 m long (as CSCityLotsGpuTests.cpp's), its base laid out alone, and roads drawn after
// it (no plots of their own) moved across its plots. Each test sets the variable for each of its passes and puts it back as it was.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Containers/Ticker.h"
#include "CSCityFieldActor.h"
#include "CSCityLayout.h"
#include "CSMeshWrite.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
constexpr double CSCityLotsRoadMapTests_Length = 16000.0;

// CSCity.LotsRoadMap set for a pass (it is read as each build starts), put back as it was when the test ends.
struct FCSCityLotsRoadMapTests_Switch
{
	IConsoleVariable* Var = nullptr;
	int32 Was = 0;

	explicit FCSCityLotsRoadMapTests_Switch(int32 Value)
		: Var(IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.LotsRoadMap")))
	{
		Was = Var ? Var->GetInt() : 0;
		Set(Value);
	}
	~FCSCityLotsRoadMapTests_Switch()
	{
		Set(Was);
	}
	void Set(int32 Value) const
	{
		if (Var) Var->Set(Value, ECVF_SetByCode);
	}
};

// The engine's cube with Nanite on (as CSCityLotsGpuTests'), so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityLotsRoadMapTests_Cube(const TCHAR* Name)
{
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (!Cube) return nullptr;
	UStaticMesh* Mesh = DuplicateObject<UStaticMesh>(Cube, GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UStaticMesh::StaticClass(), Name));
	FMeshNaniteSettings Settings = Mesh->GetNaniteSettings();
	Settings.bEnabled = true;
	Mesh->SetNaniteSettings(Settings);
	TArray<FText> Errors;
	Mesh->Build(/*bInSilent*/ true, &Errors);
	return Mesh;
}

// A network of batch buildings in tiles, as CSCityLotsGpuTests' (plots at least 4 m wide and deep, none left empty, 3 m back from their roads;
// the street's alone, no interior layer; the base as laid out, no reslot), with no ground.
ACSRoadNetworkActor* CSCityLotsRoadMapTests_Network(UWorld* World, UStaticMesh* House)
{
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!Network) return nullptr;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->bBatchBuildings = true;
	Network->bBuildGround = false;
	Network->Lots.MinWidth = 4.0f;
	Network->Lots.Vacancy = 0.0f;
	Network->Lots.bInterior = false;
	Network->Lots.bReslot = false;
	Network->Lots.Setback = 3.0f;
	if (House) Network->BuildingMeshes = { House };
	return Network;
}

// A straight small road under the network (its space is the world's) from A to B.
ACSRoadSplineActor* CSCityLotsRoadMapTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = TEXT("Small Road");
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::Local);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	return Road;
}

void CSCityLotsRoadMapTests_Move(ACSRoadSplineActor* Road, const FVector& A, const FVector& B)
{
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::Local);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
}

// Every field of two plots bit for bit; what differs first, for the message.
bool CSCityLotsRoadMapTests_SameLot(const CSCity::FLot& A, const CSCity::FLot& B, FString& OutWhy)
{
	auto Field = [&OutWhy, &A](const TCHAR* Name, bool bSame)
	{
		if (!bSame && OutWhy.IsEmpty()) OutWhy = FString::Printf(TEXT("plot %llx: %s differs"), A.Id, Name);
		return bSame;
	};
	return Field(TEXT("id"), A.Id == B.Id) && Field(TEXT("corners"), A.Corners == B.Corners) && Field(TEXT("centre"), A.Centre == B.Centre) && Field(TEXT("front"), A.Front == B.Front)
		&& Field(TEXT("width"), A.Width == B.Width) && Field(TEXT("depth"), A.Depth == B.Depth) && Field(TEXT("base"), A.Base == B.Base) && Field(TEXT("height"), A.Height == B.Height)
		&& Field(TEXT("front heights"), A.FrontHeightStart == B.FrontHeightStart && A.FrontHeightEnd == B.FrontHeightEnd) && Field(TEXT("front room"), A.FrontRoom == B.FrontRoom)
		&& Field(TEXT("drop"), A.Drop == B.Drop && A.DropX == B.DropX && A.DropY == B.DropY);
}

// Two sets of plots (each by id) the same bit for bit; the first difference in OutWhy.
bool CSCityLotsRoadMapTests_Same(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, FString& OutWhy)
{
	OutWhy.Reset();
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++) if (!CSCityLotsRoadMapTests_SameLot(A[I], B[I], OutWhy)) return false;
	return true;
}

// The network's road map's serial (0: none yet).
uint64 CSCityLotsRoadMapTests_Serial(const ACSRoadNetworkActor* Network)
{
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	return Map ? Map->GetSerial() : 0;
}

// Whether a build, an update asked for, the plots (those held for the road map too) or the writes are still on their way.
bool CSCityLotsRoadMapTests_Busy(const ACSRoadNetworkActor* Network)
{
	return Network->IsBuilding() || Network->IsUpdatePending() || Network->IsGroundScanPendingForTest() || Network->IsLotsPendingForTest() || CSMeshWrite::MeshWritesInFlight() > 0;
}

// A tick as the editor runs it, then the render thread and the GPU given a moment.
void CSCityLotsRoadMapTests_TickOnce(ACSRoadNetworkActor* Network)
{
	Network->Tick(0.0f);
	FTSTicker::GetCoreTicker().Tick(0.0f);
	FlushRenderingCommands();
	FPlatformProcess::Sleep(0.002f);
}

// Ticks until nothing is on its way.
void CSCityLotsRoadMapTests_Settle(ACSRoadNetworkActor* Network)
{
	for (int32 Frame = 0; Frame < 3000 && CSCityLotsRoadMapTests_Busy(Network); Frame++) CSCityLotsRoadMapTests_TickOnce(Network);
}
}

// The plots wait for their road map (CSCity.LotsRoadMap 1), each edit made first with it 0 for what it should come to:
//  - a road moved across the north plots, ticked as the editor runs it (in tiles): as its build waits for the GPU the plots' rows and tiles are
//    held and nothing starts; nothing starts in a tick the road map is not written; in the tick it is, the held work starts, let go, with the
//    map as it then is; once in all; the plots as with it 0, bit for bit;
//  - moved again, and Rebuild() while that build waits for the GPU (it drops it): the held work goes with the new build's, one derive and scan
//    after its map, landed when Rebuild() returns; the plots as with it 0;
//  - a style stroke (no road changed): its build comes to its batch stage within the tick it runs, and the plots' work starts there;
//  - whole builds: a road moved is held until the build's geometry is back and the map replaced, the plots as with it 0; a style stroke is not
//    held: its work starts as the build lays the buildings out;
//  - every spline taken away while a move waits for the GPU, then Rebuild(): the splines make no road, the map is emptied, and the work the
//    dropped build held starts after that, with no road in the plots' way (every plot the base's).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsWaitForRoadMapTest, "PCGPlugins.CSRoadNet.City.LotsWaitForRoadMap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsWaitForRoadMapTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsRoadMapTests_Switch Wait(0);
	if (!TestNotNull(TEXT("CSCity.LotsRoadMap"), Wait.Var)) return false;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsRoadMapTests_Network(World, CSCityLotsRoadMapTests_Cube(TEXT("SM_CSCityLotsWaitForRoadMap")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	ACSRoadSplineActor* Street = CSCityLotsRoadMapTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsRoadMapTests_Length, 0.0, 0.0));
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Network->Rebuild();
	TestEqual(TEXT("base: error"), Network->LastError, FString());
	// The road moved about, drawn after the base far off (no plots of its own, none near it); a slant across the north plots short of the street
	// (City.LotsGpuBaseBack's) and a north-south road across them.
	const FVector FarA(-20000.0, 20000.0, 0.0);
	const FVector FarB(-20000.0, 26000.0, 0.0);
	const FVector OneA(4000.0, 1300.0, 0.0);
	const FVector OneB(12000.0, 3000.0, 0.0);
	const FVector TwoA(5000.0, 1300.0, 0.0);
	const FVector TwoB(5000.0, 6000.0, 0.0);
	ACSRoadSplineActor* Across = CSCityLotsRoadMapTests_Road(World, Network, FarA, FarB);
	if (!TestNotNull(TEXT("road across"), Across)) return false;
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Built = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: the street's plots (%d)"), Built.Num()), Built.Num() >= 16);
	FString Why;
	bool bSame = false;

	// The road back far off: every plot the base's again.
	auto Back = [&](const FString& Case)
	{
		CSCityLotsRoadMapTests_Move(Across, FarA, FarB);
		Network->Rebuild();
		CSCityLotsRoadMapTests_Settle(Network);
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		bSame = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), Built, Why);
		TestTrue(FString::Printf(TEXT("%s: every plot the base's again (%s)"), *Case, *Why), bSame);
	};
	// A move asked for as the editor asks for it, ticked until its build starts (which then waits for the GPU).
	auto StartMove = [&](const FVector& A, const FVector& B)
	{
		CSCityLotsRoadMapTests_Move(Across, A, B);
		Network->RequestRebuild();
		for (int32 Frame = 0; Frame < 100 && !Network->IsBuilding(); Frame++) CSCityLotsRoadMapTests_TickOnce(Network);
	};
	// An edit asked for, ticked as the editor runs it until it has landed, with it 1: as its build waits for the GPU the plots wait for the road
	// map, their rows and tiles held; nothing starts in a tick the map is not written; in the tick it is (once), the held work starts, let go,
	// with the map as it then is; one start in all, nothing held after.
	auto Follow = [&](const FString& Case)
	{
		const FIntPoint Was = Network->LotsStartsForTest();
		uint64 Serial = CSCityLotsRoadMapTests_Serial(Network);
		bool bWaited = false;
		int32 Written = INDEX_NONE;
		int32 Frame = 0;
		for (; Frame < 3000 && CSCityLotsRoadMapTests_Busy(Network); Frame++)
		{
			const FIntPoint Before = Network->LotsStartsForTest();
			CSCityLotsRoadMapTests_TickOnce(Network);
			const FIntPoint After = Network->LotsStartsForTest();
			const uint64 SerialNow = CSCityLotsRoadMapTests_Serial(Network);
			if (!bWaited && Network->IsBuilding())
			{
				bWaited = true;
				const FIntVector Held = Network->LotsHeldForTest();
				TestEqual(Case + TEXT(": as its build waits for the GPU, the plots wait for the road map"), Held.X, 1);
				TestTrue(FString::Printf(TEXT("%s: rows (%d) and tiles (%d) held"), *Case, Held.Y, Held.Z), Held.Y > 0 && Held.Z > 0);
			}
			if (SerialNow == Serial)
			{
				if (After.X != Before.X) AddError(FString::Printf(TEXT("%s: started in tick %d, the road map not written"), *Case, Frame));
				continue;
			}
			Serial = SerialNow;
			if (Written != INDEX_NONE) AddError(FString::Printf(TEXT("%s: the road map written again in tick %d (first in tick %d)"), *Case, Frame, Written));
			Written = Frame;
			TestEqual(Case + TEXT(": started in the tick the road map was written"), After.X, Before.X + 1);
			TestEqual(Case + TEXT(": let go in that tick"), After.Y, Before.Y + 1);
			TestEqual(Case + TEXT(": with the road map as it then is"), Network->LotsStartSerialForTest(), SerialNow);
		}
		TestTrue(Case + TEXT(": its build waited for the GPU"), bWaited);
		TestTrue(Case + TEXT(": the road map written"), Written != INDEX_NONE);
		TestFalse(Case + TEXT(": landed"), CSCityLotsRoadMapTests_Busy(Network));
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		const FIntPoint Now = Network->LotsStartsForTest();
		TestEqual(Case + TEXT(": one derive and scan started"), Now.X, Was.X + 1);
		TestEqual(Case + TEXT(": let go once"), Now.Y, Was.Y + 1);
		TestTrue(Case + TEXT(": nothing held"), Network->LotsHeldForTest() == FIntVector::ZeroValue);
		AddInfo(FString::Printf(TEXT("%s: the road map written in tick %d, landed after %d"), *Case, Written, Frame));
	};

	// With it 0: what each edit comes to.
	CSCityLotsRoadMapTests_Move(Across, OneA, OneB);
	Network->RequestRebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("0, moved across: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> One = Network->LotsForTest();
	TestFalse(TEXT("0, moved across: the plots it crosses are cut"), CSCityLotsRoadMapTests_Same(One, Built, Why));
	StartMove(TwoA, TwoB);
	TestTrue(TEXT("0, moved again: its build waits for the GPU"), Network->IsBuilding());
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("0, moved again, Rebuild(): error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Two = Network->LotsForTest();
	TestFalse(TEXT("0, moved again, Rebuild(): other plots cut"), CSCityLotsRoadMapTests_Same(Two, One, Why));
	Back(TEXT("0, back"));

	// With it 1: the road moved across the plots, ticked.
	Wait.Set(1);
	CSCityLotsRoadMapTests_Move(Across, OneA, OneB);
	Network->RequestRebuild();
	Follow(TEXT("1, moved across"));
	bSame = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), One, Why);
	TestTrue(FString::Printf(TEXT("1, moved across: the plots as with it 0 (%s)"), *Why), bSame);
	// Moved again, and Rebuild() while that build waits for the GPU.
	{
		const FIntPoint Was = Network->LotsStartsForTest();
		StartMove(TwoA, TwoB);
		const FIntVector Held = Network->LotsHeldForTest();
		TestTrue(TEXT("1, moved again: its build waits for the GPU"), Network->IsBuilding());
		TestEqual(TEXT("1, moved again: the plots wait for the road map"), Held.X, 1);
		TestTrue(FString::Printf(TEXT("1, moved again: rows (%d) and tiles (%d) held"), Held.Y, Held.Z), Held.Y > 0 && Held.Z > 0);
		TestEqual(TEXT("1, moved again: nothing started"), Network->LotsStartsForTest().X, Was.X);
		Network->Rebuild();
		TestEqual(TEXT("1, moved again, Rebuild(): error"), Network->LastError, FString());
		TestTrue(TEXT("1, moved again, Rebuild(): nothing held"), Network->LotsHeldForTest() == FIntVector::ZeroValue);
		TestFalse(TEXT("1, moved again, Rebuild(): landed as it returns"), Network->IsLotsPendingForTest());
		const FIntPoint Now = Network->LotsStartsForTest();
		TestEqual(TEXT("1, moved again, Rebuild(): one derive and scan for both builds"), Now.X, Was.X + 1);
		TestEqual(TEXT("1, moved again, Rebuild(): let go once"), Now.Y, Was.Y + 1);
		TestEqual(TEXT("1, moved again, Rebuild(): with the road map as it is"), Network->LotsStartSerialForTest(), CSCityLotsRoadMapTests_Serial(Network));
		CSCityLotsRoadMapTests_Settle(Network);
		TestEqual(TEXT("1, moved again, Rebuild(): nothing started after"), Network->LotsStartsForTest().X, Was.X + 1);
		bSame = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), Two, Why);
		TestTrue(FString::Printf(TEXT("1, moved again, Rebuild(): the plots as with it 0 (%s)"), *Why), bSame);
	}
	Back(TEXT("1, back"));
	// A style stroke changes no road: its build comes to its batch stage in the tick it runs (no round trip), and the plots' work starts there.
	{
		Field->SetBuildingStyleInBox(FVector2D(3000.0, 500.0), FVector2D(9000.0, 3000.0), 1);
		Field->EnsureCpuCopy();
		const FIntPoint Was = Network->LotsStartsForTest();
		const uint64 Serial = CSCityLotsRoadMapTests_Serial(Network);
		Network->RequestRebuild();
		for (int32 Frame = 0; Frame < 100 && Network->IsUpdatePending(); Frame++) CSCityLotsRoadMapTests_TickOnce(Network);
		TestFalse(TEXT("1, style: its build ran"), Network->IsUpdatePending());
		const FIntPoint Now = Network->LotsStartsForTest();
		TestEqual(TEXT("1, style: started in the tick its build ran"), Now.X, Was.X + 1);
		TestEqual(TEXT("1, style: let go in it"), Now.Y, Was.Y + 1);
		TestEqual(TEXT("1, style: nothing waits"), Network->LotsHeldForTest().X, 0);
		TestEqual(TEXT("1, style: the road map as it was"), CSCityLotsRoadMapTests_Serial(Network), Serial);
		CSCityLotsRoadMapTests_Settle(Network);
		TestEqual(TEXT("1, style: error"), Network->LastError, FString());
		TestEqual(TEXT("1, style: started once"), Network->LotsStartsForTest().X, Was.X + 1);
		TestTrue(TEXT("1, style: the tiles under it written again"), Network->BuildingTilesRebuilt > 0);
		bSame = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), Built, Why);
		TestTrue(FString::Printf(TEXT("1, style: every plot as it was (%s)"), *Why), bSame);
	}

	// Whole builds (bLocalUpdate off): the move with it 0 for what it comes to, then with it 1.
	Network->bLocalUpdate = false;
	Wait.Set(0);
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("whole: error"), Network->LastError, FString());
	CSCityLotsRoadMapTests_Move(Across, OneA, OneB);
	Network->RequestRebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("whole, 0, moved across: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> WholeOne = Network->LotsForTest();
	Back(TEXT("whole, 0, back"));
	Wait.Set(1);
	CSCityLotsRoadMapTests_Move(Across, OneA, OneB);
	Network->RequestRebuild();
	Follow(TEXT("whole, 1, moved across"));
	bSame = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), WholeOne, Why);
	TestTrue(FString::Printf(TEXT("whole, 1, moved across: the plots as with it 0 (%s)"), *Why), bSame);
	// A style stroke: no road came or went, so the build does not wait for the map: the plots' work starts as it lays the buildings out, while
	// it still waits for its geometry.
	{
		Field->SetBuildingStyleInBox(FVector2D(3000.0, -3000.0), FVector2D(9000.0, -500.0), 1);
		Field->EnsureCpuCopy();
		const FIntPoint Was = Network->LotsStartsForTest();
		Network->RequestRebuild();
		for (int32 Frame = 0; Frame < 100 && Network->IsUpdatePending(); Frame++) CSCityLotsRoadMapTests_TickOnce(Network);
		TestTrue(TEXT("whole, 1, style: its build waits for its geometry"), Network->IsBuilding());
		TestEqual(TEXT("whole, 1, style: the plots do not wait for the road map"), Network->LotsHeldForTest().X, 0);
		const FIntPoint Now = Network->LotsStartsForTest();
		TestEqual(TEXT("whole, 1, style: started as its build laid the buildings out"), Now.X, Was.X + 1);
		TestEqual(TEXT("whole, 1, style: nothing let go"), Now.Y, Was.Y);
		CSCityLotsRoadMapTests_Settle(Network);
		TestEqual(TEXT("whole, 1, style: error"), Network->LastError, FString());
		TestEqual(TEXT("whole, 1, style: started once"), Network->LotsStartsForTest().X, Was.X + 1);
		bSame = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), WholeOne, Why);
		TestTrue(FString::Printf(TEXT("whole, 1, style: every plot as it was (%s)"), *Why), bSame);
	}
	Back(TEXT("whole, 1, back"));
	Network->bLocalUpdate = true;
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("tiles again: error"), Network->LastError, FString());

	// Every spline taken away while a move waits for the GPU, then Rebuild(): the dropped build left the plots waiting; the splines make no road,
	// so the map is emptied, and the held work starts after that, nothing in the plots' way.
	{
		const FIntPoint Was = Network->LotsStartsForTest();
		StartMove(OneA, OneB);
		TestEqual(TEXT("no road: the move before it waits for the road map"), Network->LotsHeldForTest().X, 1);
		Across->Destroy();
		Street->Destroy();
		Network->Rebuild();
		TestEqual(TEXT("no road: error"), Network->LastError, FString());
		const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
		if (TestNotNull(TEXT("no road: road map"), Map)) TestEqual(TEXT("no road: the road map holds none"), Map->NumRoads(), 0);
		TestTrue(TEXT("no road: nothing held"), Network->LotsHeldForTest() == FIntVector::ZeroValue);
		TestFalse(TEXT("no road: landed as Rebuild() returns"), Network->IsLotsPendingForTest());
		const FIntPoint Now = Network->LotsStartsForTest();
		TestEqual(TEXT("no road: one derive and scan"), Now.X, Was.X + 1);
		TestEqual(TEXT("no road: let go once"), Now.Y, Was.Y + 1);
		TestEqual(TEXT("no road: after the map was emptied"), Network->LotsStartSerialForTest(), CSCityLotsRoadMapTests_Serial(Network));
		CSCityLotsRoadMapTests_Settle(Network);
		bSame = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), Built, Why);
		TestTrue(FString::Printf(TEXT("no road: nothing in the plots' way, every plot the base's (%s)"), *Why), bSame);
	}
	return true;
}

// Every edit's scan finds every building tile the edit changes, with CSCity.LotsRoadMap 0 and then 1 in one world: after each of a road drawn
// far off, dragged across the street's north plots, a road joined to the street's middle from the south (the street's edges change), the first
// road's prefab made a medium road and then a custom road with a plot setback of its own ("Alley 2m", Data/CustomRoads.json), the joined road
// and the first one taken away, each ticked as the editor runs it: every base plot derived again and every tile looked at writes none (a tile
// written then is one the edit's scan missed). Then every plot is the base's again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsMapCoverageTest, "PCGPlugins.CSRoadNet.City.LotsMapCoverage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsMapCoverageTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsRoadMapTests_Switch Wait(0);
	if (!TestNotNull(TEXT("CSCity.LotsRoadMap"), Wait.Var)) return false;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsRoadMapTests_Network(World, CSCityLotsRoadMapTests_Cube(TEXT("SM_CSCityLotsMapCoverage")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	if (!TestNotNull(TEXT("street"), CSCityLotsRoadMapTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsRoadMapTests_Length, 0.0, 0.0)))) return false;
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("base: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Built = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("base: the street's plots (%d)"), Built.Num()), Built.Num() >= 16);
	const bool bCustom = ACSRoadNetworkActor::RoadPrefabNames(Network).Contains(TEXT("Alley 2m"));
	if (!bCustom) AddWarning(TEXT("no \"Alley 2m\" among the prefabs (Data/CustomRoads.json): a road's own plot setback not covered"));
	for (const int32 Value : { 0, 1 })
	{
		Wait.Set(Value);
		const FString Pass = FString::Printf(TEXT("CSCity.LotsRoadMap %d"), Value);
		// The edit made, asked for and ticked until it has landed; then every base plot derived again and every tile looked at.
		auto Covered = [&](const TCHAR* Case)
		{
			const FString What = Pass + TEXT(", ") + Case;
			Network->RequestRebuild();
			CSCityLotsRoadMapTests_Settle(Network);
			TestEqual(What + TEXT(": error"), Network->LastError, FString());
			TestFalse(What + TEXT(": landed"), CSCityLotsRoadMapTests_Busy(Network));
			TestTrue(What + TEXT(": nothing held"), Network->LotsHeldForTest() == FIntVector::ZeroValue);
			Network->RederiveAllLotsForTest();
			CSCityLotsRoadMapTests_Settle(Network);
			TestEqual(What + TEXT(": every plot derived again and every tile looked at: none written"), Network->BuildingTilesRebuilt, 0);
		};
		ACSRoadSplineActor* Across = CSCityLotsRoadMapTests_Road(World, Network, FVector(-20000.0, 20000.0, 0.0), FVector(-20000.0, 26000.0, 0.0));
		if (!TestNotNull(TEXT("road across"), Across)) return false;
		Covered(TEXT("a road drawn far off"));
		// Across the north plots, 20 m and more from the street's middle: clear of the street as a medium road too.
		CSCityLotsRoadMapTests_Move(Across, FVector(4000.0, 2000.0, 0.0), FVector(12000.0, 3400.0, 0.0));
		Covered(TEXT("dragged across the north plots"));
		FString Why;
		TestFalse(Pass + TEXT(", dragged across the north plots: the plots it crosses are cut"), CSCityLotsRoadMapTests_Same(Network->LotsForTest(), Built, Why));
		ACSRoadSplineActor* Tee = CSCityLotsRoadMapTests_Road(World, Network, FVector(8000.0, -9000.0, 0.0), FVector(8000.0, 0.0, 0.0));
		if (!TestNotNull(TEXT("joined road"), Tee)) return false;
		Covered(TEXT("a road joined to the street's middle"));
		Across->Spline->Prefab = TEXT("Medium Road");
		Across->Spline->NotifyNetwork();
		Covered(TEXT("its prefab a medium road"));
		if (bCustom)
		{
			Across->Spline->Prefab = TEXT("Alley 2m");
			Across->Spline->NotifyNetwork();
			Covered(TEXT("its prefab a custom road with a plot setback of its own"));
		}
		Tee->Destroy();
		Covered(TEXT("the joined road taken away"));
		Across->Destroy();
		Covered(TEXT("the road across taken away"));
		const bool bBack = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), Built, Why);
		TestTrue(FString::Printf(TEXT("%s: every plot the base's again (%s)"), *Pass, *Why), bBack);
	}
	return true;
}

#endif
