#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

// TEMPORARY (CityEditGpu wave 7 T7, 11-22): what the roads' cut moves on a road network over its own filled ground (a steep road, a gentle
// sloped one), to find why the ground tests fail with CSCity.TerraceRoadCut 1. Deleted once understood.

#include "Components/SplineComponent.h"
#include "Containers/Ticker.h"
#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceCut.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "Misc/ScopeExit.h"
#include "Tests/AutomationEditorCommon.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadCutDiagTest, "PCGPlugins.CSRoadNet.Diag.TerraceRoadCutDiag",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadCutDiagTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded) return true;
	IConsoleVariable* RoadCut = IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.TerraceRoadCut"));
	const int32 WasCut = RoadCut->GetInt();
	RoadCut->Set(1, ECVF_SetByCode);
	ON_SCOPE_EXIT { RoadCut->Set(WasCut, ECVF_SetByCode); };
	for (const double Rise : { 2700.0, 600.0 })
	{
		UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
		ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
		Network->bLocalUpdate = true;
		Network->TileSize = 64.0f;
		Network->bBatchBuildings = true;
		Network->bBuildGround = true;
		Network->MaxTilesPerBatch = 0;
		Network->MinFreeVideoMemory = 0;
		Network->Lots.Seed = 3;
		ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
		Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
		Road->Spline->Prefab = TEXT("Medium Road");
		const double Length = Rise > 1000.0 ? 9000.0 : 12000.0;
		Road->Spline->SetSplinePoints({ FVector(0.0, 0.0, 0.0), FVector(Length, 0.0, Rise) }, ESplineCoordinateSpace::World);
		Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
		Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
		Network->Rebuild();
		Network->FinishWrites();
		Network->FillGroundHeightMap();
		Network->Rebuild();
		Network->FinishWrites();
		ACSCityFieldActor* Field = ACSCityFieldActor::Find(World);
		if (!Field) continue;
		Field->SettleTerracesForTest();
		const TMap<FIntPoint, int16> Cut = Field->TerraceCutCellsForTest();
		const TFunction<int16(int32, int32)> Painted = Field->TerraceCellReader();
		TMap<FString, int32> Pairs;
		FIntPoint Lo(MAX_int32, MAX_int32), Hi(MIN_int32, MIN_int32);
		for (const TPair<FIntPoint, int16>& Pair : Cut)
		{
			Pairs.FindOrAdd(FString::Printf(TEXT("%d->%d"), Painted(Pair.Key.X, Pair.Key.Y), Pair.Value))++;
			Lo = Lo.ComponentMin(Pair.Key);
			Hi = Hi.ComponentMax(Pair.Key);
		}
		FString Text;
		for (const TPair<FString, int32>& Pair : Pairs) Text += FString::Printf(TEXT(" %s x%d"), *Pair.Key, Pair.Value);
		TArray<FGroundSurface> Quads;
		Network->GroundCutQuads(Quads);
		FString Q;
		for (int32 I = 0; I < FMath::Min(Quads.Num(), 6); I++) Q += FString::Printf(TEXT(" [(%.0f,%.0f,%.0f) (%.0f,%.0f,%.0f) (%.0f,%.0f,%.0f) (%.0f,%.0f,%.0f)]"), Quads[I].P[0].X, Quads[I].P[0].Y, Quads[I].P[0].Z,
			Quads[I].P[1].X, Quads[I].P[1].Y, Quads[I].P[1].Z, Quads[I].P[2].X, Quads[I].P[2].Y, Quads[I].P[2].Z, Quads[I].P[3].X, Quads[I].P[3].Y, Quads[I].P[3].Z);
		AddInfo(FString::Printf(TEXT("rise %.0f: step %.0f, %d cells cut, cells (%d, %d)..(%d, %d):%s; %d quads:%s"), Rise, Field->TerraceStep, Cut.Num(), Lo.X, Lo.Y, Hi.X, Hi.Y, *Text, Quads.Num(), *Q));
		// The painted levels along y = 0 (under the road) and y = 45 m, every 2.5 m.
		for (const int32 Row : { 0, 90, -90 })
		{
			FString Line;
			for (int32 X = -20; X <= int32(Length / 50.0) + 20; X += 5) Line += FString::Printf(TEXT(" %d"), Painted(X, Row));
			AddInfo(FString::Printf(TEXT("rise %.0f: row %d painted:%s"), Rise, Row, *Line));
			FString CutLine;
			for (int32 X = -20; X <= int32(Length / 50.0) + 20; X += 5)
			{
				const int16* Moved = Cut.Find(FIntPoint(X, Row));
				CutLine += Moved ? FString::Printf(TEXT(" %d"), *Moved) : FString(TEXT(" ."));
			}
			AddInfo(FString::Printf(TEXT("rise %.0f: row %d cut:%s"), Rise, Row, *CutLine));
		}
		// Across the road at a few x: painted, and the road's surface height there (the first quad's).
		for (const int32 Col : { 40, 100, 160 })
		{
			FString Line;
			for (int32 Y = -60; Y <= 60; Y += 4) Line += FString::Printf(TEXT(" %d%s"), Painted(Col, Y), Cut.Contains(FIntPoint(Col, Y)) ? TEXT("*") : TEXT(""));
			AddInfo(FString::Printf(TEXT("rise %.0f: column %d (y -30..30 m):%s"), Rise, Col, *Line));
		}
	}
	return true;
}

#endif
