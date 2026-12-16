// CityEditGpu wave 13 S (CityEditGpu_Plan.md 6.11; CSCityStreetLotsGpu.h, Maps): a city street reads the field's building maps' storeys and
// no-build under each plot built on, after the plot's Overrides and before the street's own draws; never their density 1..100 %, size or
// facing, so its plots never move. CSCity.StreetBuildingMaps is set to 1 by code for each test and put back after (one set with a higher
// priority, as the console's, skips the test with a warning). The scene but in the network's test is City.StreetGpu's, longer: a street of no
// network along +X from 0 to 200 m, its plots on the right (+Y), 15 m deep (the street wall's 15 m slots, no gap), a field, no vacancy, no
// ground traced; and a second street 1 km north, named after the first, which a layout after the first (LayoutAfter: every street after it by
// name, however far) would lay out again. A plot's cells are the 4 m cells whose middles lie a metre or more inside its box (none within a
// float's rounding of its sides), painted by boxes that cover those cells and no other; the cells nearer its sides are left unpainted, which
// the count leaves out (CSCityLotsStoreys.ush).
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFieldActor.h"
#include "CSCityGpuDirty.h"
#include "CSCityLayout.h"
#include "CSCityLotsUnpaintedPin.h"
#include "CSCityStreetActor.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Editor.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "ScopedTransaction.h"
#include "Tests/AutomationEditorCommon.h"

namespace
{
// CSCity.StreetBuildingMaps set by code for a test's scope, put back after.
class FCSCityStreetMapsTests_Pin
{
public:
	FCSCityStreetMapsTests_Pin()
		: Var(IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.StreetBuildingMaps")))
	{
		if (Var) Was = Var->GetInt();
	}
	~FCSCityStreetMapsTests_Pin()
	{
		if (Var) Var->Set(Was, ECVF_SetByCode);
	}
	FCSCityStreetMapsTests_Pin(const FCSCityStreetMapsTests_Pin&) = delete;
	FCSCityStreetMapsTests_Pin& operator=(const FCSCityStreetMapsTests_Pin&) = delete;

	// Sets it; whether it is there (else an error) and holds Value (else a warning: one set with a higher priority stays). False: skipped.
	bool Set(FAutomationTestBase& Test, int32 Value) const
	{
		if (!Var)
		{
			Test.AddError(TEXT("CSCity.StreetBuildingMaps is missing"));
			return false;
		}
		Var->Set(Value, ECVF_SetByCode);
		if (Var->GetInt() == Value) return true;
		Test.AddWarning(FString::Printf(TEXT("CSCity.StreetBuildingMaps does not hold %d (set with a higher priority): skipped"), Value));
		return false;
	}

private:
	IConsoleVariable* Var = nullptr;
	int32 Was = 1;
};

// A plot's cells (world 4 m cells, First to Last both in): those whose middles lie a metre or more inside its box.
struct FCSCityStreetMapsTests_Cells
{
	FIntPoint First = FIntPoint::ZeroValue;
	FIntPoint Last = FIntPoint(-1, -1);
	int32 Columns() const { return Last.X - First.X + 1; }
	int32 Rows() const { return Last.Y - First.Y + 1; }
};

FCSCityStreetMapsTests_Cells CSCityStreetMapsTests_CellsOf(const FBox2D& Box)
{
	const double Cell = ACSCityFieldActor::CellCm;
	const double Margin = 100.0;
	FCSCityStreetMapsTests_Cells Out;
	Out.First = FIntPoint(FMath::CeilToInt32((Box.Min.X + Margin) / Cell - 0.5), FMath::CeilToInt32((Box.Min.Y + Margin) / Cell - 0.5));
	Out.Last = FIntPoint(FMath::FloorToInt32((Box.Max.X - Margin) / Cell - 0.5), FMath::FloorToInt32((Box.Max.Y - Margin) / Cell - 0.5));
	return Out;
}

// The box (world cm) that covers the cells First to Last and no other (the field's box dab takes the cells its corners lie in).
FBox2D CSCityStreetMapsTests_Box(const FIntPoint& First, const FIntPoint& Last)
{
	const double Cell = ACSCityFieldActor::CellCm;
	return FBox2D(FVector2D(First) * Cell + FVector2D(1.0), FVector2D(Last) * Cell + FVector2D(Cell - 1.0));
}

// A Plots line with Say in place of its storeys or "open" ("R3: 7 storeys, 15.6 x 15.0 m" and "12 storeys (painted)": "R3: 12 storeys
// (painted), 15.6 x 15.0 m"); empty when it is not such a line.
FString CSCityStreetMapsTests_Say(const FString& Line, const TCHAR* Say)
{
	FString Name;
	FString Rest;
	FString Head;
	FString Size;
	if (!Line.Split(TEXT(": "), &Name, &Rest) || !Rest.Split(TEXT(", "), &Head, &Size)) return FString();
	return FString::Printf(TEXT("%s: %s, %s"), *Name, Say, *Size);
}

// The scene (at the top of this file), its street's plots as first laid out: each one's box (in PlotCorners' order, which the Plots lines
// share), their order west to east, their lines and corners, its buildings.
struct FCSCityStreetMapsTests_Scene
{
	UWorld* World = nullptr;
	ACSCityFieldActor* Field = nullptr;
	ACSCityStreetActor* Street = nullptr;
	ACSCityStreetActor* Far = nullptr;
	TArray<FBox2D> Boxes;
	TArray<int32> West;
	TArray<FString> Lines;
	TArray<CSCity::FPolygon> Corners;
	int32 Buildings = 0;
	// Every plot's box, and a cell round it.
	FBox2D All = FBox2D(ForceInit);
};

bool CSCityStreetMapsTests_Make(FAutomationTestBase& Test, FCSCityStreetMapsTests_Scene& Out)
{
	Out.World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("editor world"), Out.World)) return false;
	Out.Field = Out.World->SpawnActor<ACSCityFieldActor>();
	if (!Test.TestNotNull(TEXT("field"), Out.Field)) return false;
	Out.Field->TerraceStep = 75.0f;
	auto Make = [&Out](const TCHAR* Name, double Y)
	{
		FActorSpawnParameters Params;
		Params.Name = FName(Name);
		ACSCityStreetActor* Street = Out.World->SpawnActor<ACSCityStreetActor>(Params);
		if (!Street) return Street;
		Street->ApplyFabric(ECSCityFabric::StreetWall);
		Street->Vacancy = 0.0f;
		Street->Sides = ECSCityStreetSides::Right;
		Street->StreetWidth = 10.0f;
		Street->MinDepth = 15.0f;
		Street->MaxDepth = 15.0f;
		Street->bOnGround = false;
		Street->Street->SetSplinePoints({ FVector(0.0, Y, 0.0), FVector(20000.0, Y, 0.0) }, ESplineCoordinateSpace::World);
		Street->Rebuild();
		return Street;
	};
	Out.Street = Make(TEXT("CSCityStreetMapsTests_A"), 0.0);
	Out.Far = Make(TEXT("CSCityStreetMapsTests_B"), 100000.0);
	if (!Test.TestNotNull(TEXT("street"), Out.Street) || !Test.TestNotNull(TEXT("far street"), Out.Far)) return false;
	CSMeshWrite::LandMeshWrites();
	Test.TestTrue(TEXT("the far street after the street by name"), Out.Far->GetPathName() > Out.Street->GetPathName());
	Out.Corners = Out.Street->PlotCorners();
	Out.Lines = Out.Street->Plots;
	Out.Buildings = Out.Street->NumBuildings;
	if (!Test.TestTrue(FString::Printf(TEXT("laid out: plots (%d)"), Out.Corners.Num()), Out.Corners.Num() >= 8)) return false;
	if (!Test.TestEqual(TEXT("laid out: a line a plot"), Out.Lines.Num(), Out.Corners.Num())) return false;
	Test.TestEqual(TEXT("laid out: every plot built"), Out.Buildings, Out.Corners.Num());
	int32 Told = 0;
	for (const FString& Line : Out.Lines) Told += Line.Contains(TEXT("(painted)")) || Line.Contains(TEXT("(no-build)")) || CSCityStreetMapsTests_Say(Line, TEXT("")).IsEmpty() ? 1 : 0;
	Test.TestEqual(TEXT("laid out: nothing painted, every line as before"), Told, 0);
	for (int32 I = 0; I < Out.Corners.Num(); I++)
	{
		Out.Boxes.Add(FBox2D(Out.Corners[I]));
		Out.West.Add(I);
		Out.All += Out.Boxes.Last();
	}
	Out.All = Out.All.ExpandBy(ACSCityFieldActor::CellCm);
	Out.West.Sort([&Out](int32 A, int32 B) { return Out.Boxes[A].GetCenter().X < Out.Boxes[B].GetCenter().X; });
	return true;
}

// What a change came to: the scans it started (below 0: not counted), how many times the street was written; the far street never written.
void CSCityStreetMapsTests_Change(FAutomationTestBase& Test, const FCSCityStreetMapsTests_Scene& Scene, const FString& Case, TFunctionRef<void()> Do, int64 WantScans, int32 WantWrites)
{
	const int64 ScansBefore = CSCity::GpuDirtyStatsForTest().Scans;
	const int32 WritesBefore = Scene.Street->WritesForTest();
	const int32 FarBefore = Scene.Far->WritesForTest();
	Do();
	CSMeshWrite::LandMeshWrites();
	if (WantScans >= 0) Test.TestEqual(Case + TEXT(": scans"), CSCity::GpuDirtyStatsForTest().Scans - ScansBefore, WantScans);
	Test.TestEqual(Case + TEXT(": written"), Scene.Street->WritesForTest() - WritesBefore, WantWrites);
	Test.TestEqual(Case + TEXT(": the far street not written"), Scene.Far->WritesForTest() - FarBefore, 0);
}

// Every line of the street's plots as Want has it, and every plot's corners as at first, bit for bit.
void CSCityStreetMapsTests_Expect(FAutomationTestBase& Test, const FCSCityStreetMapsTests_Scene& Scene, const FString& Case, const TArray<FString>& Want)
{
	const ACSCityStreetActor& Street = *Scene.Street;
	Test.TestEqual(Case + TEXT(": lines"), Street.Plots.Num(), Want.Num());
	int32 Wrong = 0;
	for (int32 I = 0; I < FMath::Min(Street.Plots.Num(), Want.Num()); I++)
	{
		if (Street.Plots[I] == Want[I]) continue;
		if (Wrong++ < 4) Test.AddError(FString::Printf(TEXT("%s: \"%s\", wanted \"%s\""), *Case, *Street.Plots[I], *Want[I]));
	}
	Test.TestEqual(Case + TEXT(": lines not as wanted"), Wrong, 0);
	Test.TestTrue(Case + TEXT(": every plot where it was, bit for bit"), Street.PlotCorners() == Scene.Corners);
}
}

// Storeys painted over a plot's cells: the plot takes them (told as painted), by the batch plots' rule (the count painted most; of two as
// often the smaller), not held to MaxStoreys; every other plot bit for bit, none moved; written once, nothing after the street laid out
// again (one scan: the far street's would be a second); the same verdict painted again (a column of another count, still the fewer) scanned,
// not written. Undone and redone bit for bit; erased, every plot as at first.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityStreetMapsStoreysTest, "PCGPlugins.CSRoadNet.City.StreetMapsStoreys",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityStreetMapsStoreysTest::RunTest(const FString& Parameters)
{
	const FCSCityStreetMapsTests_Pin Pin;
	if (!Pin.Set(*this, 1)) return true;
	FCSCityStreetMapsTests_Scene Scene;
	if (!CSCityStreetMapsTests_Make(*this, Scene)) return false;
	ACSCityFieldActor* Field = Scene.Field;
	ACSCityStreetActor* Street = Scene.Street;
	const TArray<int32>& West = Scene.West;
	TArray<FString> Want = Scene.Lines;

	// Twelve over the second to fourth plots from the west (one box over their cells).
	{
		const FCSCityStreetMapsTests_Cells From = CSCityStreetMapsTests_CellsOf(Scene.Boxes[West[1]]);
		const FCSCityStreetMapsTests_Cells To = CSCityStreetMapsTests_CellsOf(Scene.Boxes[West[3]]);
		const FBox2D Box = CSCityStreetMapsTests_Box(FIntPoint(From.First.X, FMath::Max(From.First.Y, To.First.Y)), FIntPoint(To.Last.X, FMath::Min(From.Last.Y, To.Last.Y)));
		CSCityStreetMapsTests_Change(*this, Scene, TEXT("twelve over three plots"), [&]() { Field->SetBuildingStoreysInBox(Box.Min, Box.Max, 12); }, 1, 1);
		for (int32 K = 1; K <= 3; K++) Want[West[K]] = CSCityStreetMapsTests_Say(Want[West[K]], TEXT("12 storeys (painted)"));
		CSCityStreetMapsTests_Expect(*this, Scene, TEXT("twelve over three plots"), Want);
		TestEqual(TEXT("twelve over three plots: buildings"), Street->NumBuildings, Scene.Buildings);
	}

	// As often: the sixth plot's west half five, its east half two (an odd middle column left unpainted): the smaller, two.
	{
		const FCSCityStreetMapsTests_Cells Tie = CSCityStreetMapsTests_CellsOf(Scene.Boxes[West[5]]);
		if (!TestTrue(FString::Printf(TEXT("as often: columns (%d)"), Tie.Columns()), Tie.Columns() >= 2 && Tie.Rows() >= 1)) return false;
		const int32 Half = Tie.Columns() / 2;
		const FBox2D Five = CSCityStreetMapsTests_Box(Tie.First, FIntPoint(Tie.First.X + Half - 1, Tie.Last.Y));
		const FBox2D Two = CSCityStreetMapsTests_Box(FIntPoint(Tie.Last.X - Half + 1, Tie.First.Y), Tie.Last);
		CSCityStreetMapsTests_Change(*this, Scene, TEXT("as often: five"), [&]() { Field->SetBuildingStoreysInBox(Five.Min, Five.Max, 5); }, 1, 1);
		CSCityStreetMapsTests_Change(*this, Scene, TEXT("as often: two"), [&]() { Field->SetBuildingStoreysInBox(Two.Min, Two.Max, 2); }, 1, 1);
		Want[West[5]] = CSCityStreetMapsTests_Say(Want[West[5]], TEXT("2 storeys (painted)"));
		CSCityStreetMapsTests_Expect(*this, Scene, TEXT("as often"), Want);
	}

	// Most: the seventh plot's cells five, then its east column two: still five, so scanned and not written.
	{
		const FCSCityStreetMapsTests_Cells Most = CSCityStreetMapsTests_CellsOf(Scene.Boxes[West[6]]);
		if (!TestTrue(FString::Printf(TEXT("most: columns (%d)"), Most.Columns()), Most.Columns() >= 3 && Most.Rows() >= 1)) return false;
		const FBox2D Five = CSCityStreetMapsTests_Box(Most.First, Most.Last);
		const FBox2D Two = CSCityStreetMapsTests_Box(FIntPoint(Most.Last.X, Most.First.Y), Most.Last);
		CSCityStreetMapsTests_Change(*this, Scene, TEXT("most: five"), [&]() { Field->SetBuildingStoreysInBox(Five.Min, Five.Max, 5); }, 1, 1);
		CSCityStreetMapsTests_Change(*this, Scene, TEXT("most: two at its east"), [&]() { Field->SetBuildingStoreysInBox(Two.Min, Two.Max, 2); }, 1, 0);
		Want[West[6]] = CSCityStreetMapsTests_Say(Want[West[6]], TEXT("5 storeys (painted)"));
		CSCityStreetMapsTests_Expect(*this, Scene, TEXT("most"), Want);
	}

	// MaxStoreys 8 (an edit: laid out again): the drawn plots held to it, the painted ones not.
	const int32 MaxWas = Street->MaxStoreys;
	Street->MaxStoreys = 8;
	CSCityStreetMapsTests_Change(*this, Scene, TEXT("max eight"), [&]() { Street->Rebuild(); }, -1, 1);
	int32 Over = 0;
	for (int32 I = 0; I < Street->Plots.Num() && I < Want.Num(); I++)
	{
		if (Want[I].Contains(TEXT("(painted)"))) continue;
		FString Name;
		FString Rest;
		if (Street->Plots[I].Split(TEXT(": "), &Name, &Rest) && FCString::Atoi(*Rest) <= 8 && !Rest.Contains(TEXT("(painted)"))) continue;
		if (Over++ < 4) AddError(FString::Printf(TEXT("max eight: \"%s\" (was \"%s\")"), *Street->Plots[I], *Want[I]));
	}
	TestEqual(TEXT("max eight: drawn plots over eight storeys"), Over, 0);
	for (int32 I = 0; I < Street->Plots.Num() && I < Want.Num(); I++) if (!Want[I].Contains(TEXT("(painted)"))) Want[I] = Street->Plots[I];
	CSCityStreetMapsTests_Expect(*this, Scene, TEXT("max eight: the painted plots as painted"), Want);

	// Ten over the eighth plot, in a transaction: ten, over MaxStoreys.
	const TArray<FString> BeforeTen = Want;
	const FCSCityStreetMapsTests_Cells Tenth = CSCityStreetMapsTests_CellsOf(Scene.Boxes[West[7]]);
	const FBox2D Ten = CSCityStreetMapsTests_Box(Tenth.First, Tenth.Last);
	CSCityStreetMapsTests_Change(*this, Scene, TEXT("ten"), [&]()
	{
		Field->EnsureCpuCopy();
		const FScopedTransaction Transaction(NSLOCTEXT("CSCityStreetMapsTests", "Paint", "Paint City Field"));
		Field->SetBuildingStoreysInBox(Ten.Min, Ten.Max, 10);
	}, 1, 1);
	Want[West[7]] = CSCityStreetMapsTests_Say(Want[West[7]], TEXT("10 storeys (painted)"));
	CSCityStreetMapsTests_Expect(*this, Scene, TEXT("ten"), Want);
	const TArray<FString> AfterTen = Want;
	if (!GEditor) AddWarning(TEXT("No editor: undo and redo not tried"));
	else
	{
		// The field's undo tells every street (a box over all of it): the far one scanned too, never written.
		CSCityStreetMapsTests_Change(*this, Scene, TEXT("undone"), [&]()
		{
			Field->EnsureCpuCopy();
			TestTrue(TEXT("undone: undone"), GEditor->UndoTransaction());
		}, -1, 1);
		CSCityStreetMapsTests_Expect(*this, Scene, TEXT("undone: as before the ten"), BeforeTen);
		CSCityStreetMapsTests_Change(*this, Scene, TEXT("redone"), [&]()
		{
			Field->EnsureCpuCopy();
			TestTrue(TEXT("redone: redone"), GEditor->RedoTransaction());
		}, -1, 1);
		CSCityStreetMapsTests_Expect(*this, Scene, TEXT("redone: ten again"), AfterTen);
	}

	// MaxStoreys back, every storey erased: every plot as at first, bit for bit.
	Street->MaxStoreys = MaxWas;
	CSCityStreetMapsTests_Change(*this, Scene, TEXT("max back"), [&]() { Street->Rebuild(); }, -1, 1);
	CSCityStreetMapsTests_Change(*this, Scene, TEXT("erased"), [&]() { Field->SetBuildingStoreysInBox(Scene.All.Min, Scene.All.Max, 0); }, 1, 1);
	CSCityStreetMapsTests_Expect(*this, Scene, TEXT("erased"), Scene.Lines);
	TestEqual(TEXT("erased: buildings"), Street->NumBuildings, Scene.Buildings);
	return true;
}

// No-build painted over one cell of a plot: it stands open (told so), a building fewer, every plot where it was and the ground the street
// keeps as it was; written once, nothing after the street laid out again. Erased: as at first. Density 100 (what the field's base button
// paints) over every plot: scanned, not written.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityStreetMapsNoBuildTest, "PCGPlugins.CSRoadNet.City.StreetMapsNoBuild",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityStreetMapsNoBuildTest::RunTest(const FString& Parameters)
{
	const FCSCityStreetMapsTests_Pin Pin;
	if (!Pin.Set(*this, 1)) return true;
	FCSCityStreetMapsTests_Scene Scene;
	if (!CSCityStreetMapsTests_Make(*this, Scene)) return false;
	ACSCityFieldActor* Field = Scene.Field;
	ACSCityStreetActor* Street = Scene.Street;
	const TArray<TArray<FVector2D>> Kept = Street->Reservations();
	const FCSCityStreetMapsTests_Cells Third = CSCityStreetMapsTests_CellsOf(Scene.Boxes[Scene.West[2]]);
	const FBox2D Corner = CSCityStreetMapsTests_Box(Third.First, Third.First);
	CSCityStreetMapsTests_Change(*this, Scene, TEXT("no-build"), [&]() { Field->SetBuildingDensityInBox(Corner.Min, Corner.Max, -1.0f); }, 1, 1);
	TArray<FString> Want = Scene.Lines;
	Want[Scene.West[2]] = CSCityStreetMapsTests_Say(Want[Scene.West[2]], TEXT("open (no-build)"));
	CSCityStreetMapsTests_Expect(*this, Scene, TEXT("no-build"), Want);
	TestEqual(TEXT("no-build: a building fewer"), Street->NumBuildings, Scene.Buildings - 1);
	TestTrue(TEXT("no-build: the ground it keeps as it was"), Street->Reservations() == Kept);

	CSCityStreetMapsTests_Change(*this, Scene, TEXT("erased"), [&]() { Field->SetBuildingDensityInBox(Corner.Min, Corner.Max, 0.0f); }, 1, 1);
	CSCityStreetMapsTests_Expect(*this, Scene, TEXT("erased"), Scene.Lines);
	TestEqual(TEXT("erased: buildings"), Street->NumBuildings, Scene.Buildings);

	CSCityStreetMapsTests_Change(*this, Scene, TEXT("density 100"), [&]() { Field->SetBuildingDensityInBox(Scene.All.Min, Scene.All.Max, 100.0f); }, 1, 0);
	CSCityStreetMapsTests_Expect(*this, Scene, TEXT("density 100"), Scene.Lines);
	return true;
}

// A plot's row of Overrides before the maps, the maps before the draws: the second plot's row of three storeys keeps three under twelve
// painted; the third's empty row keeps it open (untold); the fourth's row (not empty, no storeys) keeps it built under no-build, with the
// twelve painted; the fifth (no row) takes the twelve; the sixth (no row) stands open under no-build.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityStreetMapsOverridesTest, "PCGPlugins.CSRoadNet.City.StreetMapsOverrides",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityStreetMapsOverridesTest::RunTest(const FString& Parameters)
{
	const FCSCityStreetMapsTests_Pin Pin;
	if (!Pin.Set(*this, 1)) return true;
	FCSCityStreetMapsTests_Scene Scene;
	if (!CSCityStreetMapsTests_Make(*this, Scene)) return false;
	ACSCityFieldActor* Field = Scene.Field;
	ACSCityStreetActor* Street = Scene.Street;
	const TArray<int32>& West = Scene.West;
	// The k-th plot from the west's slot, from its line's name ("R3").
	auto SlotOf = [&](int32 K)
	{
		FString Name;
		FString Rest;
		return Scene.Lines[West[K]].Split(TEXT(": "), &Name, &Rest) && Name.StartsWith(TEXT("R")) ? FCString::Atoi(*Name.Mid(1)) : INDEX_NONE;
	};
	auto AddRow = [&](int32 K) -> FCSCityStreetLot&
	{
		FCSCityStreetLot& Row = Street->Overrides.AddDefaulted_GetRef();
		Row.Side = ECSCityStreetSide::Right;
		Row.Slot = SlotOf(K);
		TestTrue(FString::Printf(TEXT("the plot %d from the west has a slot"), K), Row.Slot != INDEX_NONE);
		return Row;
	};
	AddRow(1).Storeys = 3;
	AddRow(2).bEmpty = true;
	AddRow(3);
	CSCityStreetMapsTests_Change(*this, Scene, TEXT("overrides"), [&]() { Street->Rebuild(); }, -1, 1);
	TArray<FString> Want = Street->Plots;
	TestEqual(TEXT("overrides: three storeys set"), Want.IsValidIndex(West[1]) ? Want[West[1]] : FString(), CSCityStreetMapsTests_Say(Scene.Lines[West[1]], TEXT("3 storeys")));
	TestEqual(TEXT("overrides: open set"), Want.IsValidIndex(West[2]) ? Want[West[2]] : FString(), CSCityStreetMapsTests_Say(Scene.Lines[West[2]], TEXT("open")));

	// Twelve over the second to fifth plots; no-build over a cell of the fourth's and of the sixth's.
	const FCSCityStreetMapsTests_Cells From = CSCityStreetMapsTests_CellsOf(Scene.Boxes[West[1]]);
	const FCSCityStreetMapsTests_Cells To = CSCityStreetMapsTests_CellsOf(Scene.Boxes[West[4]]);
	const FBox2D Twelve = CSCityStreetMapsTests_Box(FIntPoint(From.First.X, FMath::Max(From.First.Y, To.First.Y)), FIntPoint(To.Last.X, FMath::Min(From.Last.Y, To.Last.Y)));
	CSCityStreetMapsTests_Change(*this, Scene, TEXT("twelve"), [&]() { Field->SetBuildingStoreysInBox(Twelve.Min, Twelve.Max, 12); }, 1, 1);
	const FIntPoint Fourth = CSCityStreetMapsTests_CellsOf(Scene.Boxes[West[3]]).First;
	const FIntPoint Sixth = CSCityStreetMapsTests_CellsOf(Scene.Boxes[West[5]]).First;
	const FBox2D NoFourth = CSCityStreetMapsTests_Box(Fourth, Fourth);
	const FBox2D NoSixth = CSCityStreetMapsTests_Box(Sixth, Sixth);
	// The fourth's verdict changes (it is what the scan prints), though its row keeps it as it was: written all the same.
	CSCityStreetMapsTests_Change(*this, Scene, TEXT("no-build under a row"), [&]() { Field->SetBuildingDensityInBox(NoFourth.Min, NoFourth.Max, -1.0f); }, 1, 1);
	CSCityStreetMapsTests_Change(*this, Scene, TEXT("no-build under none"), [&]() { Field->SetBuildingDensityInBox(NoSixth.Min, NoSixth.Max, -1.0f); }, 1, 1);
	Want[West[3]] = CSCityStreetMapsTests_Say(Want[West[3]], TEXT("12 storeys (painted)"));
	Want[West[4]] = CSCityStreetMapsTests_Say(Want[West[4]], TEXT("12 storeys (painted)"));
	Want[West[5]] = CSCityStreetMapsTests_Say(Want[West[5]], TEXT("open (no-build)"));
	CSCityStreetMapsTests_Expect(*this, Scene, TEXT("rows, then the maps"), Want);
	TestEqual(TEXT("rows, then the maps: buildings"), Street->NumBuildings, Scene.Buildings - 2);
	return true;
}

// What the streets do not read: density 60, size 30 m and facing 45 over every plot are scanned, not written. CSCity.StreetBuildingMaps 0:
// storeys painted over every plot scanned, not written; back to 1 and laid out again (an edit), every plot takes them. Painted far off: not
// scanned.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityStreetMapsIgnoredTest, "PCGPlugins.CSRoadNet.City.StreetMapsIgnored",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityStreetMapsIgnoredTest::RunTest(const FString& Parameters)
{
	const FCSCityStreetMapsTests_Pin Pin;
	if (!Pin.Set(*this, 1)) return true;
	FCSCityStreetMapsTests_Scene Scene;
	if (!CSCityStreetMapsTests_Make(*this, Scene)) return false;
	ACSCityFieldActor* Field = Scene.Field;
	ACSCityStreetActor* Street = Scene.Street;
	const FBox2D& All = Scene.All;
	CSCityStreetMapsTests_Change(*this, Scene, TEXT("density 60"), [&]() { Field->SetBuildingDensityInBox(All.Min, All.Max, 60.0f); }, 1, 0);
	CSCityStreetMapsTests_Change(*this, Scene, TEXT("size 30 m"), [&]() { Field->SetBuildingSizeInBox(All.Min, All.Max, 30.0f); }, 1, 0);
	CSCityStreetMapsTests_Change(*this, Scene, TEXT("facing 45"), [&]() { Field->SetBuildingFacingInBox(All.Min, All.Max, 45.0f); }, 1, 0);
	CSCityStreetMapsTests_Expect(*this, Scene, TEXT("density, size, facing"), Scene.Lines);

	if (!Pin.Set(*this, 0)) return true;
	CSCityStreetMapsTests_Change(*this, Scene, TEXT("switch 0: twelve"), [&]() { Field->SetBuildingStoreysInBox(All.Min, All.Max, 12); }, 1, 0);
	CSCityStreetMapsTests_Expect(*this, Scene, TEXT("switch 0: twelve"), Scene.Lines);
	if (!Pin.Set(*this, 1)) return true;
	CSCityStreetMapsTests_Change(*this, Scene, TEXT("switch 1, laid out again"), [&]() { Street->Rebuild(); }, -1, 1);
	TArray<FString> Want;
	for (const FString& Line : Scene.Lines) Want.Add(CSCityStreetMapsTests_Say(Line, TEXT("12 storeys (painted)")));
	CSCityStreetMapsTests_Expect(*this, Scene, TEXT("switch 1, laid out again"), Want);

	CSCityStreetMapsTests_Change(*this, Scene, TEXT("painted far off"), [&]() { Field->SetBuildingStoreysInBox(FVector2D(40000.0, 40000.0), FVector2D(44000.0, 44000.0), 7); }, 0, 0);
	return true;
}

// A street hung under a road of a network: storeys painted over its plots' cells (none of the batch plots') reach it with the network's next
// build, every plot of it twelve storeys and where it was; the network's batch plots as they were, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityStreetMapsNetworkTest, "PCGPlugins.CSRoadNet.City.StreetMapsNetwork",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityStreetMapsNetworkTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	const FCSCityStreetMapsTests_Pin Pin;
	if (!Pin.Set(*this, 1)) return true;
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
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->TileSize = 128.0f;
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 350.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	ACSRoadSplineActor* Main = World->SpawnActor<ACSRoadSplineActor>();
	if (!TestNotNull(TEXT("road"), Main)) return false;
	Main->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Main->Spline->Prefab = TEXT("Medium Road");
	Main->Spline->SetSplinePoints({ FVector(-10000.0, 0.0, 0.0), FVector(10000.0, 0.0, 0.0) }, ESplineCoordinateSpace::Local);
	ACSCityStreetActor* Street = World->SpawnActor<ACSCityStreetActor>();
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Street->AttachToActor(Main, FAttachmentTransformRules::KeepRelativeTransform);
	Street->ApplyFabric(ECSCityFabric::MidMixed);
	Street->Vacancy = 0.0f;
	Street->bOnGround = false;
	Street->FollowFrom = 50.0f;
	Street->FollowTo = 150.0f;
	Street->Rebuild();
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestEqual(TEXT("built: one street"), Network->NumStreets, 1);
	const TArray<FString> Lines = Street->Plots;
	const TArray<CSCity::FPolygon> Corners = Street->PlotCorners();
	const TArray<CSCity::FLot> Batch = Network->LotsForTest();
	if (!TestTrue(FString::Printf(TEXT("built: the street's buildings (%d)"), Street->NumBuildings), Street->NumBuildings >= 6 && Street->NumBuildings == Corners.Num())) return false;
	TestTrue(FString::Printf(TEXT("built: batch plots (%d)"), Batch.Num()), Batch.Num() > 0);

	// Twelve over each of the street's plots' cells, a box a plot.
	for (const CSCity::FPolygon& Plot : Corners)
	{
		const FCSCityStreetMapsTests_Cells Cells = CSCityStreetMapsTests_CellsOf(FBox2D(Plot));
		if (Cells.Columns() < 1 || Cells.Rows() < 1) continue;
		const FBox2D Box = CSCityStreetMapsTests_Box(Cells.First, Cells.Last);
		Field->SetBuildingStoreysInBox(Box.Min, Box.Max, 12);
	}
	Field->EnsureCpuCopy();
	Network->Rebuild();
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("painted: error"), Network->LastError, FString());
	TestEqual(TEXT("painted: the street laid out with the build and written"), Network->StreetsRebuilt, 1);
	int32 Wrong = 0;
	for (int32 I = 0; I < Lines.Num(); I++)
	{
		const FString Want = CSCityStreetMapsTests_Say(Lines[I], TEXT("12 storeys (painted)"));
		const FString Now = Street->Plots.IsValidIndex(I) ? Street->Plots[I] : FString();
		if (Now != Want && Wrong++ < 4) AddError(FString::Printf(TEXT("painted: \"%s\", wanted \"%s\""), *Now, *Want));
	}
	TestEqual(TEXT("painted: the street's lines"), Street->Plots.Num(), Lines.Num());
	TestEqual(TEXT("painted: the street's plots not twelve storeys"), Wrong, 0);
	TestTrue(TEXT("painted: the street's plots where they were, bit for bit"), Street->PlotCorners() == Corners);
	const TArray<CSCity::FLot> BatchNow = Network->LotsForTest();
	TestEqual(TEXT("painted: as many batch plots"), BatchNow.Num(), Batch.Num());
	int32 Changed = 0;
	for (const CSCity::FLot& Was : Batch)
	{
		const CSCity::FLot* Now = BatchNow.FindByPredicate([&Was](const CSCity::FLot& One) { return One.Id == Was.Id; });
		if (Now && Now->Corners == Was.Corners && Now->Base == Was.Base && Now->Height == Was.Height) continue;
		if (Changed++ < 4) AddError(FString::Printf(TEXT("painted: batch plot %llx at (%.0f, %.0f) %s"), Was.Id, Was.Centre.X, Was.Centre.Y, Now ? TEXT("changed") : TEXT("gone")));
	}
	TestEqual(TEXT("painted: batch plots changed"), Changed, 0);
	return true;
}

#endif
