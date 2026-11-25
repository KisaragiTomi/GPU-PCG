#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/SplineComponent.h"
#include "Containers/Ticker.h"
#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityGroundKit.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceCut.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "Misc/ScopeExit.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"

// CityEditGpu wave 8 T8 (at the top of CSCityFieldActor.h): a road's change has one outline run on the GPU at a time. A change while a run of a
// road's change alone is on its way (or back and not yet taken) starts none; that run is taken as it comes back (the cut as the roads were when
// it started), the cut is then still stale, and the next run takes the roads as they are. A road dragged over a terrace in steps, nothing
// settled between them, comes out as the CPU's twin has the roads as they are; with CSCity.TerraceRoadCut and CSCity.TerraceRoadSquare both off
// a road's change does nothing.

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
	IConsoleVariable* TilesGpu = IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.TerraceTilesGpu"));
	IConsoleVariable* RoadCut = IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.TerraceRoadCut"));
	IConsoleVariable* RoadSquare = IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.TerraceRoadSquare"));
	if (!TestNotNull(TEXT("CSCity.TerraceTilesGpu"), TilesGpu) || !TestNotNull(TEXT("CSCity.TerraceRoadCut"), RoadCut) || !TestNotNull(TEXT("CSCity.TerraceRoadSquare"), RoadSquare)) return false;
	const int32 WasGpu = TilesGpu->GetInt();
	const int32 WasCut = RoadCut->GetInt();
	const int32 WasSquare = RoadSquare->GetInt();
	TilesGpu->Set(1, ECVF_SetByCode);
	RoadCut->Set(1, ECVF_SetByCode);
	RoadSquare->Set(1, ECVF_SetByCode);
	ON_SCOPE_EXIT
	{
		TilesGpu->Set(WasGpu, ECVF_SetByCode);
		RoadCut->Set(WasCut, ECVF_SetByCode);
		RoadSquare->Set(WasSquare, ECVF_SetByCode);
	};
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->TileSize = 64.0f;
	Network->bBatchBuildings = true;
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
	// The field's cut against the CPU's twin of the roads as they are, from the cells as painted.
	auto Same = [&](const TCHAR* What)
	{
		TArray<FGroundSurface> Quads;
		Network->GroundCutQuads(Quads);
		const TFunction<int16(int32, int32)> Painted = Field->TerraceCellReader();
		TArray<FBox2D> Boxes;
		Field->TerracePageBoxes(Boxes);
		TArray<FIntPoint> Pages;
		for (const FBox2D& Box : Boxes) Pages.Add(FIntPoint(FMath::FloorToInt32(Box.Min.X / (TerracePageCells * TerraceCellCm) + 0.5), FMath::FloorToInt32(Box.Min.Y / (TerracePageCells * TerraceCellCm) + 0.5)));
		const FTerraceMoved Cpu = CutTerracesByRoads([&Painted](int32 X, int32 Y) { return Painted(X, Y); }, Pages, Quads, double(Field->TerraceStep), ACSCityFieldActor::TerraceRoadWork());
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
	const FBox2D Box(FVector2D(7000.0, -5000.0), FVector2D(15000.0, 3000.0));
	const int32 Before = int32(Field->OutlineRunsForTest());
	Field->RoadsChanged(Box);
	ACSCityFieldActor::IsReadbackPending(World);
	FlushRenderingCommands();
	TestEqual(TEXT("a road's change: a run started"), int32(Field->OutlineRunsForTest()), Before + 1);
	for (int32 Step = 0; Step < 6; Step++)
	{
		Field->RoadsChanged(Box);
		ACSCityFieldActor::IsReadbackPending(World);
		FlushRenderingCommands();
	}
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
