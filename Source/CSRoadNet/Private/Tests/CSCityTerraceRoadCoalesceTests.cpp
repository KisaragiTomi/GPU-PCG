#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/SplineComponent.h"
#include "Containers/Ticker.h"
#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityGroundKit.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceCut.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"

// CityEditGpu wave 8 T8 (at the top of CSCityFieldActor.h): a road's change has one outline run on the GPU at a time. A change while a run of a
// road's change alone is on its way (or back and not yet taken) starts none; that run is taken as it comes back (the cut as the roads were when
// it started), the cut is then still stale, and the next run takes the roads as they are. A road dragged over a terrace in steps, nothing
// settled between them, comes out as the CPU's twin has the roads as they are; with CSCity.TerraceRoadCut and CSCity.TerraceRoadSquare both off
// a road's change does nothing.
// CityEditGpu C3: the roads that cut are road maps', the network's and after it one of the test's own, whose one road lies flush with the ground
// along the far road (it cuts nothing). A notice with no map changed starts no run, so each change while a run is on its way moves that road
// (its mirror caught up: a road's change alone waits for it); the twin reads the maps' mirrors.

namespace
{
// The switches Set sets, each put back as it was.
struct FCSCityTerraceRoadCoalesceTests_Switches
{
	TArray<TPair<IConsoleVariable*, int32>> Was;

	// The switch Name set to Value (null, told as an error: no such switch).
	IConsoleVariable* Set(FAutomationTestBase& Test, const TCHAR* Name, int32 Value)
	{
		IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(Name);
		if (Test.TestNotNull(Name, Variable)) Keep(Variable, Value);
		return Variable;
	}

	void Keep(IConsoleVariable* Variable, int32 Value)
	{
		Was.Emplace(Variable, Variable->GetInt());
		Variable->Set(Value, ECVF_SetByCode);
	}

	~FCSCityTerraceRoadCoalesceTests_Switches()
	{
		for (int32 I = Was.Num() - 1; I >= 0; I--) Was[I].Key->Set(Was[I].Value, ECVF_SetByCode);
	}
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadCoalesceTest, "PCGPlugins.CSRoadNet.City.TerraceRoadCoalesce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadCoalesceTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	if (!UCSCityGroundKit::Default())
	{
		AddWarning(TEXT("no ground kit: run Scripts/NightCity/MakeNCSimpleModules.py (skipped)"));
		return true;
	}
	FCSCityTerraceRoadCoalesceTests_Switches Switches;
	IConsoleVariable* TilesGpu = Switches.Set(*this, TEXT("CSCity.TerraceTilesGpu"), 1);
	IConsoleVariable* RoadCut = Switches.Set(*this, TEXT("CSCity.TerraceRoadCut"), 1);
	IConsoleVariable* RoadSquare = Switches.Set(*this, TEXT("CSCity.TerraceRoadSquare"), 1);
	if (!TilesGpu || !RoadCut || !RoadSquare) return false;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->TileSize = 64.0f;
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 400.0f; // the default base box (a square about the roads) only as wide as these roads need
	Network->bBuildGround = true;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->Lots.Vacancy = 1.0f;
	// A road at a slant across the terrace (x 8000..14000, y -4000..2000 cm, two steps up), so that it cuts it and squares its edges; dragged
	// south a step at a time.
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!TestNotNull(TEXT("road"), Road)) return false;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = TEXT("Medium Road");
	auto Lay = [&](double Y0, double Y1)
	{
		Road->Spline->SetSplinePoints({ FVector(0.0, Y0, 0.0), FVector(24000.0, Y1, 0.0) }, ESplineCoordinateSpace::World);
		Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
		Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	};
	Lay(-4500.0, 2500.0);
	// A road 140 m north at the ground's level (it cuts nothing), as City.TerraceRoadCutField has it.
	ACSRoadSplineActor* FarRoad = World->SpawnActor<ACSRoadSplineActor>();
	if (!TestNotNull(TEXT("the far road"), FarRoad)) return false;
	FarRoad->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	FarRoad->Spline->Prefab = TEXT("Medium Road");
	FarRoad->Spline->SetSplinePoints({ FVector(0.0, 16000.0, 0.0), FVector(24000.0, 16000.0, 0.0) }, ESplineCoordinateSpace::World);
	FarRoad->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	FarRoad->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	// CityEditGpu C3: the roads that cut, the network's road map's and after them those of a map of the test's own (both held by the hook: the
	// field's ticker may ask after the test), whose one road lies flush with the ground along the far road, under it (the far road decides where
	// both have one): moving it is a road's change alone with no build, and cuts nothing.
	const TSharedRef<CSRoad::FRoadMapGpu> Extra = MakeShared<CSRoad::FRoadMapGpu>(FVector2D::ZeroVector);
	const TWeakObjectPtr<ACSRoadNetworkActor> Held = Network;
	Field->CutMapsForTest = [Held, Extra](TArray<FTerraceCutNetIn>& Out)
	{
		if (const ACSRoadNetworkActor* Owner = Held.Get()) Out.Add({ Owner->GetPathName(), Owner->TerraceCutMap() });
		Out.Add({ TEXT("Extra"), &Extra.Get() });
	};
	// The extra road at step Step: along y 16000 from x 4000 + 100 Step to 8000 + 100 Step cm, 2 m wide, at the ground's level (its key and
	// nodes the same each time, so its slot too); written, and whether its mirror caught up.
	auto PutFlat = [&](int32 Step)
	{
		CSRoad::FRoadMapSyntheticRoad Flat;
		Flat.Key = 1;
		Flat.StartNode = 1000002;
		Flat.EndNode = 1000003;
		Flat.Start = FVector(4000.0 + 100.0 * Step, 16000.0, 0.0);
		Flat.End = FVector(8000.0 + 100.0 * Step, 16000.0, 0.0);
		Flat.HalfWidth = 100.0;
		Extra->WriteSyntheticForTest({ Flat });
		return Extra->CatchUpMirror();
	};
	if (!TestTrue(TEXT("the extra road: its mirror caught up"), PutFlat(0))) return false;
	auto Build = [&]()
	{
		Network->Rebuild();
		Network->FinishWrites();
	};
	auto Settle = [&]()
	{
		Build();
		for (int32 Round = 0; Round < 4; Round++)
		{
			Field->SettleTerracesForTest();
			FTSTicker::GetCoreTicker().Tick(0.0f);
			Build();
			if (!ACSCityFieldActor::IsReadbackPending(World)) break;
		}
		Field->SettleTerracesForTest();
	};
	Build();
	Network->FillGroundHeightMap();
	Field->SetTerraceInBox(FVector2D(8000.0, -4000.0), FVector2D(14000.0, 2000.0), 150.0f);
	Settle();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	if (!TestTrue(TEXT("built: ground tiles"), Network->NumGroundTiles > 1)) return false;
	// The field's cut against the CPU's twin of the roads as they are, from the cells as painted. CityEditGpu C3: the roads as built, from the
	// road maps the field cuts with (the network's, then the extra one; their mirrors caught up).
	auto Same = [&](const TCHAR* What)
	{
		TArray<FTerraceCutNetIn> Nets;
		if (const CSRoad::FRoadMapGpu* Map = Network->TerraceCutMap()) Nets.Add({ Network->GetPathName(), Map });
		TestEqual(FString::Printf(TEXT("%s: the network's road map cuts"), What), Nets.Num(), 1);
		Nets.Add({ TEXT("Extra"), &Extra.Get() });
		for (const FTerraceCutNetIn& Net : Nets) Net.Map->CatchUpMirror();
		const TFunction<int16(int32, int32)> Painted = Field->TerraceCellReader();
		TArray<FBox2D> Boxes;
		Field->TerracePageBoxes(Boxes);
		TArray<FIntPoint> Pages;
		for (const FBox2D& Box : Boxes) Pages.Add(FIntPoint(FMath::FloorToInt32(Box.Min.X / (TerracePageCells * TerraceCellCm) + 0.5), FMath::FloorToInt32(Box.Min.Y / (TerracePageCells * TerraceCellCm) + 0.5)));
		const FTerraceMoved Cpu = CutTerracesByRoads([&Painted](int32 X, int32 Y) { return Painted(X, Y); }, Pages, *MakeTerraceCutRoads(Nets, nullptr), double(Field->TerraceStep), ACSCityFieldActor::TerraceRoadWork());
		const TMap<FIntPoint, int16> Got = Field->TerraceCutCellsForTest();
		int32 Differ = Cpu.Num() == Got.Num() ? 0 : 1;
		for (const TPair<FIntPoint, int16>& Pair : Cpu)
		{
			const int16* Found = Got.Find(Pair.Key);
			if (Found && *Found == Pair.Value) continue;
			if (Differ++ < 3) AddError(FString::Printf(TEXT("%s: cell (%d, %d) cut to %d by the CPU's twin, %s in the field"), What, Pair.Key.X, Pair.Key.Y, Pair.Value, Found ? *FString::FromInt(*Found) : TEXT("not moved")));
		}
		TestEqual(FString::Printf(TEXT("%s: the field's cut, the CPU's twin's (%d cells, %d in the field)"), What, Cpu.Num(), Got.Num()), Differ, 0);
		return Cpu.Num();
	};
	TestTrue(TEXT("settled: the road cuts the terrace"), Same(TEXT("settled")) > 0);
	TestFalse(TEXT("settled: the cut is not stale"), Field->CutStaleForTest());

	// One run at a time: a road's change starts a run of its own; six more while it is on its way, or back and not taken, start none.
	// CityEditGpu C3: each a move of the extra road (a notice with no map changed starts no run), the field told the box it moves in.
	const FBox2D Box(FVector2D(7000.0, -5000.0), FVector2D(15000.0, 3000.0));
	const FBox2D Along(FVector2D(3000.0, 15000.0), FVector2D(10000.0, 17000.0));
	auto Nudge = [&](int32 Step)
	{
		TestTrue(FString::Printf(TEXT("the extra road moved (%d): its mirror caught up"), Step), PutFlat(Step));
		Field->RoadsChanged(Along);
		ACSCityFieldActor::IsReadbackPending(World);
		FlushRenderingCommands();
	};
	const int32 Before = int32(Field->OutlineRunsForTest());
	Nudge(1);
	TestEqual(TEXT("a road's change: a run started"), int32(Field->OutlineRunsForTest()), Before + 1);
	for (int32 Step = 0; Step < 6; Step++) Nudge(Step + 2);
	TestEqual(TEXT("six changes while it is on its way: no run started"), int32(Field->OutlineRunsForTest()), Before + 1);
	TestTrue(TEXT("six changes while it is on its way: the cut stale"), Field->CutStaleForTest());
	// Taken, then one run more with the roads as they are, and the cut no longer stale.
	Field->SettleTerracesForTest();
	TestEqual(TEXT("taken: one run more"), int32(Field->OutlineRunsForTest()), Before + 2);
	TestFalse(TEXT("taken: the cut is not stale"), Field->CutStaleForTest());
	TestFalse(TEXT("taken: no road's run on its way"), Field->RoadRunOnItsWayForTest());
	Same(TEXT("taken"));

	// A drag: the road moved south in steps, a build each (its write tells the field), nothing settled between them; then settled.
	for (int32 Step = 1; Step <= 6; Step++)
	{
		Lay(-4500.0 - 150.0 * Step, 2500.0 - 400.0 * Step);
		Build();
		ACSCityFieldActor::IsReadbackPending(World);
		FlushRenderingCommands();
	}
	Settle();
	Same(TEXT("dragged"));
	TestFalse(TEXT("dragged: the cut is not stale"), Field->CutStaleForTest());

	// Both switches off: the cut goes (the cache made anew), and a road's change after it does nothing.
	RoadCut->Set(0, ECVF_SetByCode);
	RoadSquare->Set(0, ECVF_SetByCode);
	Settle();
	TestEqual(TEXT("switches off: nothing cut"), Field->TerraceCutCellsForTest().Num(), 0);
	const int32 Off = int32(Field->OutlineRunsForTest());
	Field->RoadsChanged(Box);
	ACSCityFieldActor::IsReadbackPending(World);
	FlushRenderingCommands();
	TestFalse(TEXT("switches off: a road's change leaves the cut as it is"), Field->CutStaleForTest());
	TestEqual(TEXT("switches off: a road's change starts no run"), int32(Field->OutlineRunsForTest()), Off);
	return true;
}

#endif
