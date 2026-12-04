#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityBuildingActor.h"
#include "CSCityFieldActor.h"
#include "CSCityGpuDirty.h"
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

#endif
