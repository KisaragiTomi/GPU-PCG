#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFieldActor.h"
#include "CSCityGpuDirty.h"
#include "CSCityGround.h"
#include "CSCityLayout.h"
#include "CSCityPathActor.h"
#include "CSCityStreetActor.h"
#include "CSMeshWrite.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"

namespace
{
// The plot whose box's middle is nearest Middle, and how far it is.
const CSCity::FPolygon* CSCityStreetGpuTests_Nearest(const TArray<CSCity::FPolygon>& Plots, const FVector2D& Middle, double& OutDistance)
{
	const CSCity::FPolygon* Best = nullptr;
	OutDistance = TNumericLimits<double>::Max();
	for (const CSCity::FPolygon& Plot : Plots)
	{
		const double Distance = FVector2D::Distance(FBox2D(Plot).GetCenter(), Middle);
		if (Distance >= OutDistance) continue;
		OutDistance = Distance;
		Best = &Plot;
	}
	return Best;
}

// The most any corner of Plot is from the same corner of Other (none the same in number: a kilometre).
double CSCityStreetGpuTests_Moved(const CSCity::FPolygon& Plot, const CSCity::FPolygon& Other)
{
	if (Plot.Num() != Other.Num()) return 100000.0;
	double Most = 0.0;
	for (int32 I = 0; I < Plot.Num(); I++) Most = FMath::Max(Most, FVector2D::Distance(Plot[I], Other[I]));
	return Most;
}
}

// A street's plots on the GPU (CityEditGpu wave 9 F8; CSCityStreetLotsGpu.h). Laid out once its scan is back (none before) and written
// then, each plot knowing its slot (one side's, in order along the street); an edit is written whatever it finds; laid out again with nothing changed, not written. An overhang painted over a plot (a cell its
// building reads) is written, once; the same again, or a layer its buildings do not read (the heights), is scanned and not written;
// painted far off, not scanned. A path drawn across it: the plots on or near it left out, every plot well clear of it as it was (sited
// after the layout: CSCitySiteGpu.h), written; the path taken away: the plots back. A terrace painted under its west end: none across its
// side, those wholly on it standing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityStreetGpuTest, "PCGPlugins.CSRoadNet.City.StreetGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityStreetGpuTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	// A street of no network along +X, its plots on the right (+Y), 15 m deep.
	ACSCityStreetActor* Street = World->SpawnActor<ACSCityStreetActor>();
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Street->ApplyFabric(ECSCityFabric::StreetWall);
	Street->Vacancy = 0.0f;
	Street->Sides = ECSCityStreetSides::Right;
	Street->StreetWidth = 10.0f;
	Street->MinDepth = 15.0f;
	Street->MaxDepth = 15.0f;
	Street->bOnGround = false;
	CSMeshWrite::LandMeshWrites();
	const int32 WritesMade = Street->WritesForTest();
	Street->Street->SetSplinePoints({ FVector(0.0, 0.0, 0.0), FVector(14000.0, 0.0, 0.0) }, ESplineCoordinateSpace::World);
	Street->Rebuild();
	TestEqual(TEXT("laid out, on its way: not written yet"), Street->WritesForTest(), WritesMade);
	CSMeshWrite::LandMeshWrites();
	const TArray<CSCity::FPolygon> First = Street->PlotCorners();
	const int32 Plots = First.Num();
	if (!TestTrue(FString::Printf(TEXT("laid out: plots (%d)"), Plots), Plots >= 6)) return false;
	TestTrue(TEXT("laid out: written"), Street->WritesForTest() > WritesMade);
	TestTrue(TEXT("laid out: buildings"), Street->NumBuildings >= 6);
	// Each plot's slot, as its line names it ("R3: ..."): every one told, on the right, none twice.
	TSet<FString> Names;
	int32 Untold = 0;
	for (const FString& Line : Street->Plots)
	{
		FString Name;
		FString Rest;
		if (!Line.Split(TEXT(": "), &Name, &Rest) || !Name.StartsWith(TEXT("R")) || !Name.Mid(1).IsNumeric()) Untold++;
		else Names.Add(Name);
	}
	TestEqual(TEXT("laid out: every plot's slot told, on its side"), Untold, 0);
	TestEqual(TEXT("laid out: no slot twice"), Names.Num(), Street->Plots.Num());

	auto Scans = []() { return CSCity::GpuDirtyStatsForTest().Scans; };
	// What a change came to: the scans it started (below 0: not counted), whether it was written (once the scans were back, not before).
	auto Change = [&](const FString& Case, TFunctionRef<void()> Do, int64 WantScans, bool bWantWritten)
	{
		const int64 ScansBefore = Scans();
		const int32 WritesBefore = Street->WritesForTest();
		Do();
		TestEqual(Case + TEXT(", on its way: not written yet"), Street->WritesForTest(), WritesBefore);
		CSMeshWrite::LandMeshWrites();
		if (WantScans >= 0) TestEqual(Case + TEXT(": scans"), Scans() - ScansBefore, WantScans);
		TestEqual(Case + TEXT(": written"), Street->WritesForTest() - WritesBefore, bWantWritten ? 1 : 0);
	};
	Change(TEXT("laid out again, nothing changed"), [&]() { Street->UpdateFromNetwork({}, 0.0); }, 1, false);
	Change(TEXT("an edit, nothing changed"), [&]() { Street->Rebuild(); }, 1, true);
	TestEqual(TEXT("an edit, nothing changed: the same plots"), Street->PlotCorners().Num(), Plots);

	// The field's facade cells over the third plot.
	const FBox2D Over = FBox2D(First[2]).ExpandBy(100.0);
	Change(TEXT("an overhang over a plot"), [&]() { Field->SetOverhangInBox(Over.Min, Over.Max, ECSCityOverhangField::Always); }, 1, true);
	Change(TEXT("the same overhang again"), [&]() { Field->SetOverhangInBox(Over.Min, Over.Max, ECSCityOverhangField::Always); }, 1, false);
	Change(TEXT("the elevation over it"), [&]() { Field->SetElevationInBox(Over.Min, Over.Max, 2.0f); }, 1, false);
	Change(TEXT("painted far off"), [&]() { Field->SetBuildingStyleInBox(FVector2D(40000.0, 40000.0), FVector2D(44000.0, 44000.0), 1); }, 0, false);

	// A path north across its plots at x = 70 m.
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("path"), Path)) return false;
	Path->Width = 3.0f;
	CSMeshWrite::LandMeshWrites();
	Change(TEXT("a path drawn across it"), [&]() { Path->Path->SetSplinePoints({ FVector(7000.0, 400.0, 0.0), FVector(7000.0, 6000.0, 0.0) }, ESplineCoordinateSpace::World); }, -1, true);
	const TArray<CSCity::FPolygon> Pathed = Street->PlotCorners();
	const double Reach = 150.0 + CSCity::LotPathClearance - 1.0;
	int32 NearPath = 0;
	int32 Moved = 0;
	int32 Clear = 0;
	for (const CSCity::FPolygon& Plot : Pathed) NearPath += FBox2D(Plot).Min.X < 7000.0 + Reach && FBox2D(Plot).Max.X > 7000.0 - Reach ? 1 : 0;
	for (const CSCity::FPolygon& Plot : First)
	{
		// Well clear of the path: as it was.
		if (FMath::Abs(FBox2D(Plot).GetCenter().X - 7000.0) < 3000.0) continue;
		Clear++;
		double Distance = 0.0;
		const CSCity::FPolygon* Now = CSCityStreetGpuTests_Nearest(Pathed, FBox2D(Plot).GetCenter(), Distance);
		Moved += !Now || CSCityStreetGpuTests_Moved(Plot, *Now) > 0.5 ? 1 : 0;
	}
	AddInfo(FString::Printf(TEXT("%d plots; %d with the path, %d of the %d well clear of it moved"), Plots, Pathed.Num(), Moved, Clear));
	TestEqual(TEXT("a path drawn across it: no plot on it or within its clearance"), NearPath, 0);
	TestTrue(TEXT("a path drawn across it: a plot or two left out"), Pathed.Num() < Plots && Pathed.Num() >= Plots - 3);
	TestEqual(TEXT("a path drawn across it: the plots well clear of it as they were"), Moved, 0);
	Change(TEXT("the path taken away"), [&]() { Path->Destroy(); }, -1, true);
	TestEqual(TEXT("the path taken away: the plots back"), Street->PlotCorners().Num(), Plots);

	// A terrace (150 cm) over the west of the plots, its side across them at x = 50 m.
	const double Edge = 5000.0;
	Change(TEXT("a terrace painted under its west end"), [&]() { Field->SetTerraceInBox(FVector2D(-2000.0, 300.0), FVector2D(Edge, 6000.0), 150.0f); }, 1, true);
	int32 Across = 0;
	int32 OnTop = 0;
	for (const CSCity::FPolygon& Plot : Street->PlotCorners())
	{
		Across += FBox2D(Plot).Min.X < Edge - 1.0 && FBox2D(Plot).Max.X > Edge + 1.0 ? 1 : 0;
		OnTop += FBox2D(Plot).Max.X <= Edge ? 1 : 0;
	}
	TestEqual(TEXT("a terrace: no plot across its side"), Across, 0);
	TestTrue(TEXT("a terrace: the plots wholly on it stand"), OnTop >= 1);
	return true;
}

#endif
