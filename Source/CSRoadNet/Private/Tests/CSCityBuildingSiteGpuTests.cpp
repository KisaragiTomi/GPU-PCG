#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityBuildingActor.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityFieldActor.h"
#include "CSCityGpuDirty.h"
#include "CSCityGround.h"
#include "CSCityManualLot.h"
#include "CSCityPathActor.h"
#include "CSMeshWrite.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"

// Where a building placed by hand stands, decided on the GPU (CityEditGpu wave 9 F8; CSCityBuildingPrint.h): it is written only once a scan
// of it is back, never before; across a terrace's side or over a path it is not built and its Status says so; wholly on the terrace it is
// built; two edits before the scans are back write once; a terrace's side painted under it lets it go, by the stroke alone; a terrace
// painted wholly under it (built either way), or a stroke away from it, writes nothing; a path drawn across it lets it go.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityBuildingSiteGpuTest, "PCGPlugins.CSRoadNet.City.BuildingSiteGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityBuildingSiteGpuTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	// A terrace (150 cm) over x -20 .. 50 m, y 3 .. 60 m; a path 3 m wide along x = 100 m.
	const double Edge = 5000.0;
	Field->SetTerraceInBox(FVector2D(-2000.0, 300.0), FVector2D(Edge, 6000.0), 150.0f);
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("path"), Path)) return false;
	Path->Width = 3.0f;
	Path->Path->SetSplinePoints({ FVector(10000.0, 400.0, 0.0), FVector(10000.0, 6000.0, 0.0) }, ESplineCoordinateSpace::World);
	CSMeshWrite::LandMeshWrites();

	auto Scans = []() { return CSCity::GpuDirtyStatsForTest().Scans; };
	// A 20 x 14 m outline round its location.
	ACSCityBuildingActor* Building = World->SpawnActor<ACSCityBuildingActor>(FVector(Edge, 4500.0, 0.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("building"), Building)) return false;
	TestEqual(TEXT("across the terrace's side, on its way: not written"), Building->WritesForTest(), 0);
	CSMeshWrite::LandMeshWrites();
	TestFalse(TEXT("across the terrace's side: not built"), Building->Status.IsEmpty());
	TestEqual(TEXT("across the terrace's side: nothing written"), Building->WritesForTest(), 0);

	// An edit: scanned, and written (or let go) where it went once the scan is back.
	auto Move = [&](const TCHAR* Case, const FVector& To, bool bWantBuilt)
	{
		const int32 WritesBefore = Building->WritesForTest();
		const FString StatusBefore = Building->Status;
		const int64 ScansBefore = Scans();
		Building->SetActorLocation(To);
		Building->Rebuild();
		TestEqual(FString(Case) + TEXT(", on its way: not written yet"), Building->WritesForTest(), WritesBefore);
		TestEqual(FString(Case) + TEXT(", on its way: as it was"), Building->Status, StatusBefore);
		CSMeshWrite::LandMeshWrites();
		TestEqual(FString(Case) + TEXT(": a scan"), Scans() - ScansBefore, int64(1));
		TestEqual(FString::Printf(TEXT("%s: %s (%s)"), Case, bWantBuilt ? TEXT("built") : TEXT("not built"), *Building->Status), Building->Status.IsEmpty(), bWantBuilt);
		TestEqual(FString(Case) + TEXT(": written"), Building->WritesForTest() - WritesBefore, bWantBuilt ? 1 : 0);
	};
	Move(TEXT("over the path"), FVector(10000.0, 4500.0, 0.0), false);
	Move(TEXT("wholly on the terrace"), FVector(2000.0, 4500.0, 150.0), true);
	Move(TEXT("on the terrace, moved along it"), FVector(-500.0, 4500.0, 150.0), true);

	// Two edits before the scans are back: the first's scan is let go, the second's writes.
	{
		const int32 WritesBefore = Building->WritesForTest();
		Building->SetActorLocation(FVector(1000.0, 4500.0, 150.0));
		Building->Rebuild();
		Building->SetActorLocation(FVector(2000.0, 4500.0, 150.0));
		Building->Rebuild();
		CSMeshWrite::LandMeshWrites();
		TestEqual(TEXT("two edits: written once"), Building->WritesForTest() - WritesBefore, 1);
		TestTrue(TEXT("two edits: built"), Building->Status.IsEmpty());
	}

	// What the field, the paths and the terraces do over it: the scans the change started, whether it was written, whether it stands.
	auto Change = [&](const FString& Case, TFunctionRef<void()> Do, int64 WantScans, bool bWantWritten, bool bWantBuilt)
	{
		const int64 ScansBefore = Scans();
		const int32 WritesBefore = Building->WritesForTest();
		Do();
		TestEqual(Case + TEXT(", on its way: not written yet"), Building->WritesForTest(), WritesBefore);
		CSMeshWrite::LandMeshWrites();
		if (WantScans >= 0) TestEqual(Case + TEXT(": scans"), Scans() - ScansBefore, WantScans);
		TestEqual(Case + TEXT(": written"), Building->WritesForTest() - WritesBefore, bWantWritten ? 1 : 0);
		TestEqual(FString::Printf(TEXT("%s: %s (%s)"), *Case, bWantBuilt ? TEXT("built") : TEXT("not built"), *Building->Status), Building->Status.IsEmpty(), bWantBuilt);
	};
	Change(TEXT("a terrace painted away from it"), [&]() { Field->SetTerraceInBox(FVector2D(40000.0, 40000.0), FVector2D(44000.0, 44000.0), 150.0f); }, 0, false, true);
	// Level 0 under its east half: across a side now.
	Change(TEXT("a terrace's side painted under it"), [&]() { Field->SetTerraceInBox(FVector2D(2000.0, 3000.0), FVector2D(Edge, 6000.0), 0.0f); }, 1, false, false);
	Change(TEXT("its terrace whole again"), [&]() { Field->SetTerraceInBox(FVector2D(-2000.0, 300.0), FVector2D(Edge, 6000.0), 150.0f); }, 1, true, true);

	// On the ground, then a terrace painted wholly under it: built either way, so nothing to write.
	Move(TEXT("on the ground"), FVector(20000.0, 4500.0, 0.0), true);
	Change(TEXT("a terrace painted wholly under it"), [&]() { Field->SetTerraceInBox(FVector2D(18000.0, 3000.0), FVector2D(22000.0, 6000.0), 150.0f); }, 1, false, true);

	// A path drawn across it: let go (the path's spawn and its points each tell what is about it).
	ACSCityPathActor* Across = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("second path"), Across)) return false;
	Across->Width = 2.0f;
	Change(TEXT("a path drawn across it"), [&]() { Across->Path->SetSplinePoints({ FVector(17000.0, 4500.0, 0.0), FVector(23000.0, 4500.0, 0.0) }, ESplineCoordinateSpace::World); }, -1, false, false);
	return true;
}

// A building placed by hand widened to its kit's least size (CityEditGpu wave 12 W2) keeps the paths off its outline as drawn, not off its
// widened box (the user's 2026-12-11: 「手放楼放大后压到小路时 让它压上去就行」), and its widened box still off a terrace's side (11-18): a 3 x 4 m
// outline of the round kit (its least size about 9.6 m) beside a path, its box over it: built; its outline over the path: not built, its Status
// saying how; its box across a terrace's side, its outline wholly on the terrace: not built; wholly on the terrace: built. Taken in as a manual
// building it keeps its outline as drawn, which moves with it: beside the path built, its box alone there not, moved over the path not.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityBuildingSiteWidenedTest, "PCGPlugins.CSRoadNet.City.BuildingSiteWidened",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityBuildingSiteWidenedTest::RunTest(const FString& Parameters)
{
	UCSCityFacadeKit* Kit = LoadObject<UCSCityFacadeKit>(nullptr, TEXT("/PCGPlugins/CSRoadNet/Houses/NCSimple/DA_NCSimple_Round.DA_NCSimple_Round"));
	if (!TestNotNull(TEXT("the round kit (MakeNCSimpleModules.py)"), Kit)) return false;
	// Its tables now, so that the building finds them; the cases below take its box at least 8 m a side round a 3 x 4 m outline.
	const double Least = CSCity::KitTablesNow(*Kit)->LeastSize(ECSCityCornerStyle::Auto);
	AddInfo(FString::Printf(TEXT("the round kit: its least size %.2f cm"), Least));
	if (!TestTrue(TEXT("its least size past 8 m"), Least > 800.0)) return false;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	// A terrace (150 cm) over x -20 .. 50 m, y 3 .. 60 m; a path 3 m wide along x = 100 m, kept off by its half width and clearance.
	const double Side = 5000.0;
	Field->SetTerraceInBox(FVector2D(-2000.0, 300.0), FVector2D(Side, 6000.0), 150.0f);
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("path"), Path)) return false;
	Path->Width = 3.0f;
	Path->Path->SetSplinePoints({ FVector(10000.0, 400.0, 0.0), FVector(10000.0, 6000.0, 0.0) }, ESplineCoordinateSpace::World);
	const double Reach = 150.0 + CSCity::LotPathClearance;
	CSMeshWrite::LandMeshWrites();

	ACSCityBuildingActor* Building = World->SpawnActor<ACSCityBuildingActor>(FVector(20000.0, 3000.0, 0.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("building"), Building)) return false;
	Building->Kit = Kit;
	Building->Outline->SetSplinePoints({ FVector(-150.0, -200.0, 0.0), FVector(150.0, -200.0, 0.0), FVector(150.0, 200.0, 0.0), FVector(-150.0, 200.0, 0.0) }, ESplineCoordinateSpace::Local);
	auto Place = [&](const TCHAR* Case, const FVector& At, bool bWantBuilt)
	{
		Building->SetActorLocation(At);
		Building->Rebuild();
		CSMeshWrite::LandMeshWrites();
		TestEqual(FString::Printf(TEXT("%s: %s (%s)"), Case, bWantBuilt ? TEXT("built") : TEXT("not built"), *Building->Status), Building->Status.IsEmpty(), bWantBuilt);
	};
	auto Bounds = [&]()
	{
		FBox2D Out(ForceInit);
		for (const FVector2D& Point : Building->Footprint()) Out += Point;
		return Out;
	};

	// Beside the path: its outline 50 cm past the path's clearance, its widened box over the path.
	const FVector Beside(10000.0 + Reach + 200.0, 3000.0, 0.0);
	Place(TEXT("its box over the path, its outline clear of it"), Beside, true);
	TestTrue(FString::Printf(TEXT("beside the path: its box over the path (from x %.0f cm)"), Bounds().Min.X), Bounds().Min.X < 10000.0);
	TestTrue(TEXT("beside the path: written"), Building->WritesForTest() > 0);
	Place(TEXT("its outline over the path"), FVector(10000.0, 3000.0, 0.0), false);
	TestTrue(FString::Printf(TEXT("its outline over the path: its Status says how (%s)"), *Building->Status), Building->Status.Contains(TEXT("as drawn")));
	// On the terrace, its box across the side by 150 cm, its outline wholly on it.
	const double AcrossX = Side + 150.0 - Least * 0.5;
	TestTrue(FString::Printf(TEXT("across the side: its outline 1 m inside it at least (to x %.0f cm)"), AcrossX + 150.0), AcrossX + 150.0 < Side - 100.0);
	Place(TEXT("its box across the terrace's side, its outline on it"), FVector(AcrossX, 3000.0, 150.0), false);
	Place(TEXT("wholly on the terrace"), FVector(1000.0, 3000.0, 150.0), true);

	// Taken in beside the path: its outline as drawn kept, about its box's middle.
	Place(TEXT("beside the path again"), Beside, true);
	FCSCityManualLot Lot;
	if (!TestTrue(TEXT("a manual building of it"), Building->MakeManualLot(Lot))) return false;
	TestEqual(TEXT("taken in: its outline as drawn kept"), Lot.Drawn.Num(), 4);
	FCSCityManualLot Boxed = Lot;
	Boxed.Drawn.Reset();
	Boxed.Translate(FVector(0.0, 2000.0, 0.0));
	const int64 Id = Field->AddManualLot(Lot);
	const int64 BoxedId = Field->AddManualLot(Boxed);
	CSMeshWrite::LandMeshWrites();
	TestTrue(TEXT("taken in beside the path: built"), Field->IsManualLotBuilt(Id));
	TestFalse(TEXT("its box alone beside the path: not built"), Field->IsManualLotBuilt(BoxedId));
	// Moved 4 m: its outline as drawn goes with it, over the path (FindManualLot lands the move's read-back, as the other manual tests have it).
	Field->MoveManualLot(Id, FVector(-400.0, 0.0, 0.0));
	Field->EndManualEdit();
	Field->FindManualLot(Id);
	CSMeshWrite::LandMeshWrites();
	const FCSCityManualLot* Moved = Field->FindManualLot(Id);
	if (!TestNotNull(TEXT("moved: still held"), Moved)) return false;
	FBox2D Drawn(ForceInit);
	for (const FVector2D& Corner : Moved->Drawn) Drawn += Moved->Centre + Corner;
	TestTrue(FString::Printf(TEXT("moved: its outline as drawn with it (x %.0f .. %.0f cm)"), Drawn.Min.X, Drawn.Max.X), Drawn.bIsValid && FMath::IsNearlyEqual(Drawn.Min.X, Beside.X - 550.0, 1.0));
	TestFalse(TEXT("taken in, moved over the path: not built"), Field->IsManualLotBuilt(Id));
	return true;
}

#endif
