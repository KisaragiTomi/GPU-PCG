#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityBuildingActor.h"
#include "CSCityFieldActor.h"
#include "CSCityGpuDirty.h"
#include "CSMeshWrite.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"

// A city building's dirty check on the GPU (CityEditGpu, wave 8 F8; CSCityBuildingPrint.h): the field painted away from it neither scans nor
// writes it; a building style painted over it is scanned once and written once the scan is back (not before, and the write stores nothing
// again); the same painted again, or a layer it does not read (the gap style), is scanned and not written; the overhang layer over it is
// written; moved, it is written where it went, and what is painted there next is weighed against what that write read.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityBuildingDirtyGpuTest, "PCGPlugins.CSRoadNet.City.BuildingDirtyGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityBuildingDirtyGpuTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	ACSCityBuildingActor* Building = World->SpawnActor<ACSCityBuildingActor>(FVector(2000.0, 3000.0, 0.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("city building"), Building)) return false;
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("made: built"), Building->Status, FString());
	TestTrue(TEXT("made: written"), Building->WritesForTest() > 0);
	auto Scans = []() { return CSCity::GpuDirtyStatsForTest().Scans; };
	// The building's box and a little more: a stroke over it.
	auto Over = [Building]()
	{
		FBox2D Box(ForceInit);
		for (const FVector2D& Point : Building->Footprint()) Box += Point;
		return Box.ExpandBy(100.0);
	};
	// What a change of the field comes to: the scans it started, and whether it wrote the building (before the scans were back, and after).
	auto Change = [&](const FString& Case, TFunctionRef<void()> Paint, int64 WantScans, bool bWantWritten)
	{
		const int64 ScansBefore = Scans();
		const int32 WritesBefore = Building->WritesForTest();
		Paint();
		TestEqual(Case + TEXT(", on its way: not written yet"), Building->WritesForTest(), WritesBefore);
		CSMeshWrite::LandMeshWrites();
		TestEqual(Case + TEXT(": scans"), Scans() - ScansBefore, WantScans);
		TestEqual(Case + TEXT(": written"), Building->WritesForTest() - WritesBefore, bWantWritten ? 1 : 0);
	};

	Change(TEXT("painted away from it"), [&]() { Field->SetBuildingStyleInBox(FVector2D(40000.0, 40000.0), FVector2D(44000.0, 44000.0), 1); }, 0, false);
	Change(TEXT("a style over it"), [&]() { Field->SetBuildingStyleInBox(Over().Min, Over().Max, 1); }, 1, true);
	Change(TEXT("the same style over it"), [&]() { Field->SetBuildingStyleInBox(Over().Min, Over().Max, 1); }, 1, false);
	Change(TEXT("the gap style over it"), [&]() { Field->SetGapStyleInBox(Over().Min, Over().Max, ECSCityGapStyle::NightMarket); }, 1, false);
	Change(TEXT("the overhang over it"), [&]() { Field->SetOverhangInBox(Over().Min, Over().Max, ECSCityOverhangField::Always); }, 1, true);

	// Moved: written there and then, with a scan that only stores what the write read.
	const int64 ScansBefore = Scans();
	const int32 WritesBefore = Building->WritesForTest();
	Building->SetActorLocation(FVector(20000.0, -15000.0, 0.0));
	Building->Rebuild();
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("moved: written"), Building->WritesForTest() - WritesBefore, 1);
	TestEqual(TEXT("moved: a scan to store what it read"), Scans() - ScansBefore, int64(1));
	Change(TEXT("moved, the same style where it went"), [&]() { Field->SetBuildingStyleInBox(Over().Min, Over().Max, 0); }, 1, false);
	Change(TEXT("moved, a style where it went"), [&]() { Field->SetBuildingStyleInBox(Over().Min, Over().Max, 2); }, 1, true);
	return true;
}

#endif
