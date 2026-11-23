#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Async/TaskGraphInterfaces.h"
#include "Components/SplineComponent.h"
#include "Containers/Ticker.h"
#include "CSCityFieldActor.h"
#include "CSCityGpuDirty.h"
#include "CSCityGround.h"
#include "CSCityGroundFingerprint.h"
#include "CSCityGroundKit.h"
#include "CSCityGroundResident.h"
#include "CSCityPathActor.h"
#include "CSCityTerraceGpu.h"
#include "CSMesh.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"

// CityEditGpu G3 (CSCityGpuDirty.h, CSCityGroundFingerprint.h): which ground tiles are written is the GPU's to say. After each edit the tiles
// the GPU listed as changed are exactly those whose inputs (what their passes read, read back here) changed; every tile written was listed;
// the CPU hashed nothing.

namespace
{
using namespace CSCity;

// What a ground tile's passes read, taken apart: its inputs' rows as the GPU packs them, the terrace cells of its window, the field's gap bits
// within GroundFieldReach of it (as its fingerprint takes them).
struct FCSCityGroundDirtyTests_Read
{
	TArray<FVector4f> Rows[GroundInputKinds];
	TArray<int16> Cells;
	TArray<uint8> Gaps;

	bool Same(const FCSCityGroundDirtyTests_Read& Other) const
	{
		for (int32 Kind = 0; Kind < GroundInputKinds; Kind++)
		{
			if (Rows[Kind].Num() != Other.Rows[Kind].Num()) return false;
			if (Rows[Kind].Num() > 0 && FMemory::Memcmp(Rows[Kind].GetData(), Other.Rows[Kind].GetData(), Rows[Kind].Num() * sizeof(FVector4f)) != 0) return false;
		}
		return Cells == Other.Cells && Gaps == Other.Gaps;
	}
};

TMap<FIntPoint, FCSCityGroundDirtyTests_Read> CSCityGroundDirtyTests_ReadAll(const ACSRoadNetworkActor& Network, const ACSCityFieldActor& Field)
{
	TMap<FIntPoint, FCSCityGroundDirtyTests_Read> Out;
	const double TileCm = double(Network.GroundTileSizeInUse) * 100.0;
	TMap<FIntPoint, TArray<int16>> Pages;
	bool bPages = false;
	for (const TPair<FIntPoint, uint64>& Pair : Network.GroundHashesForTest())
	{
		FGroundTile Tile;
		if (!Network.GroundTileInputsForTest(Pair.Key, true, Tile)) continue;
		if (!bPages)
		{
			Pages = ReadTerracesForTest(Tile.Terraces);
			bPages = true;
		}
		FCSCityGroundDirtyTests_Read& One = Out.Add(Pair.Key);
		const FGroundPackedInputs Packed = PackGroundInputsForTest(Tile);
		for (int32 Kind = 0; Kind < GroundInputKinds; Kind++) One.Rows[Kind] = Packed.Rows[Kind];
		const FGroundTerraceWindow& Window = Tile.TerraceWindow;
		for (int32 Y = 0; Y < Window.Size.Y; Y++)
		{
			for (int32 X = 0; X < Window.Size.X; X++)
			{
				const FIntPoint Cell = Window.First + FIntPoint(X, Y);
				const TArray<int16>* Page = Pages.Find(FIntPoint(Cell.X >> 7, Cell.Y >> 7));
				One.Cells.Add(Page ? (*Page)[(Cell.Y & 127) * 128 + (Cell.X & 127)] : TerraceNone);
			}
		}
		const FVector2D Min = FVector2D(Pair.Key) * TileCm;
		const FIntPoint First(FMath::FloorToInt32((Min.X - GroundFieldReach) / ACSCityFieldActor::CellCm), FMath::FloorToInt32((Min.Y - GroundFieldReach) / ACSCityFieldActor::CellCm));
		const FIntPoint Last(FMath::FloorToInt32((Min.X + TileCm + GroundFieldReach) / ACSCityFieldActor::CellCm), FMath::FloorToInt32((Min.Y + TileCm + GroundFieldReach) / ACSCityFieldActor::CellCm));
		for (int32 Y = First.Y; Y <= Last.Y; Y++) for (int32 X = First.X; X <= Last.X; X++) One.Gaps.Add(uint8((Field.FieldByteForTest(X, Y, 0) >> 5) & 3));
	}
	return Out;
}
}

// On a network with two roads crossing and one on its own, the height map filled from them, a terrace and a path: after a terrace stroke, the
// path moved, the road on its own moved, the gap style painted (by ticks, as the editor runs: nothing waits) and a bite out of a long terrace's
// end (CityEditGpu B4's wiring: the GPU looks only at the ground tiles the terrace tiles that came out different reach, so a tile whose inputs
// changed and that was not looked at would show here), the tiles the GPU found changed are exactly those whose inputs changed, every tile written
// was on its list (none decided on the CPU), and a scan went to the GPU and came back for each.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundDirtyGpuTest, "PCGPlugins.CSRoadNet.City.GroundDirtyGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundDirtyGpuTest::RunTest(const FString& Parameters)
{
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
	auto AddRoad = [&](const FVector& A, const FVector& B)
	{
		ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
		if (!Road) return Road;
		Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
		Road->Spline->Prefab = TEXT("Medium Road");
		Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::World);
		Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
		Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
		return Road;
	};
	ACSRoadSplineActor* Along = AddRoad(FVector(0.0, 0.0, 0.0), FVector(25000.0, 0.0, 0.0));
	ACSRoadSplineActor* Across = AddRoad(FVector(9000.0, -7000.0, 0.0), FVector(11000.0, 9000.0, 0.0));
	// One on its own, far from the others (moving a road that crosses another moves the junction, and the other road with it).
	ACSRoadSplineActor* Spur = AddRoad(FVector(0.0, 20000.0, 0.0), FVector(9000.0, 20000.0, 0.0));
	if (!TestNotNull(TEXT("roads"), Along) || !TestNotNull(TEXT("roads"), Across) || !TestNotNull(TEXT("roads"), Spur)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	auto Build = [&]()
	{
		Network->Rebuild();
		Network->FinishWrites();
	};
	Build();
	Network->FillGroundHeightMap();
	Field->SetTerraceInBox(FVector2D(2000.0, 1500.0), FVector2D(7000.0, 4500.0), 225.0f);
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("path"), Path)) return false;
	Path->Width = 3.0f;
	Path->Path->SetSplinePoints({ FVector(4500.0, 900.0, 0.0), FVector(4500.0, 3600.0, 0.0) }, ESplineCoordinateSpace::World);
	Build();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	if (!TestTrue(TEXT("built: ground tiles"), Network->NumGroundTiles > 4)) return false;
	TestEqual(TEXT("built: nothing written that the GPU did not list"), Network->GroundWrittenUnlistedForTest(), 0);
	const double TileCm = double(Network->GroundTileSizeInUse) * 100.0;

	// An edit, then the GPU's list against the tiles whose inputs changed. Far: a box the list's tiles are counted off.
	auto Check = [&](const TCHAR* What, TFunctionRef<void()> Edit, const FBox2D* Near = nullptr)
	{
		const TMap<FIntPoint, FCSCityGroundDirtyTests_Read> Before = CSCityGroundDirtyTests_ReadAll(*Network, *Field);
		const FGpuDirtyStats Started = GpuDirtyStatsForTest();
		Edit();
		const FGpuDirtyStats Done = GpuDirtyStatsForTest();
		TestFalse(FString::Printf(TEXT("%s: no scan left on its way"), What), Network->IsGroundScanPendingForTest());
		TestTrue(FString::Printf(TEXT("%s: a scan went to the GPU and came back"), What), Done.Scans > Started.Scans && Done.Landed - Started.Landed >= Done.Scans - Started.Scans);
		TestEqual(FString::Printf(TEXT("%s: error"), What), Network->LastError, FString());
		const TMap<FIntPoint, FCSCityGroundDirtyTests_Read> After = CSCityGroundDirtyTests_ReadAll(*Network, *Field);
		TSet<FIntPoint> Changed;
		for (const TPair<FIntPoint, FCSCityGroundDirtyTests_Read>& Pair : After)
		{
			const FCSCityGroundDirtyTests_Read* Was = Before.Find(Pair.Key);
			if (!Was || !Was->Same(Pair.Value)) Changed.Add(Pair.Key);
		}
		TSet<FIntPoint> Listed;
		for (const FIntPoint& Key : Network->GroundDirtyTilesForTest()) Listed.Add(Key);
		int32 Wrong = 0;
		for (const FIntPoint& Key : Changed) if (!Listed.Contains(Key) && Wrong++ < 4) AddError(FString::Printf(TEXT("%s: tile (%d, %d) changed, not listed by the GPU"), What, Key.X, Key.Y));
		for (const FIntPoint& Key : Listed) if (!Changed.Contains(Key) && Wrong++ < 4) AddError(FString::Printf(TEXT("%s: tile (%d, %d) listed by the GPU, its inputs as they were"), What, Key.X, Key.Y));
		TestEqual(FString::Printf(TEXT("%s: the GPU's list, the tiles whose inputs changed"), What), Wrong, 0);
		TestTrue(FString::Printf(TEXT("%s: something changed"), What), Changed.Num() > 0);
		TestTrue(FString::Printf(TEXT("%s: not every tile"), What), Changed.Num() < After.Num());
		TestEqual(FString::Printf(TEXT("%s: nothing written that the GPU did not list"), What), Network->GroundWrittenUnlistedForTest(), 0);
		int32 Removed = 0;
		for (const TPair<FIntPoint, FCSCityGroundDirtyTests_Read>& Pair : Before) Removed += After.Contains(Pair.Key) ? 0 : 1;
		TestEqual(FString::Printf(TEXT("%s: written, the listed tiles (and those gone)"), What), Network->GroundTilesRebuilt, Listed.Num() + Removed);
		int32 Far = 0;
		if (Near) for (const FIntPoint& Key : Listed) Far += FBox2D(FVector2D(Key) * TileCm, FVector2D(Key + FIntPoint(1, 1)) * TileCm).Intersect(*Near) ? 0 : 1;
		AddInfo(FString::Printf(TEXT("%s: %d of %d tiles looked at on the GPU, %d changed and written, %d far from the edit"), What, Network->GroundTilesLookedAtForTest(), After.Num(), Listed.Num(), Far));
	};

	// A terrace stroke by the first road: the tiles near it looked at (the edges were made again, CityEditGpu B4), the few it changed written.
	Check(TEXT("stroke"), [&]()
	{
		Field->BrushChannel = ECSCityFieldChannel::Terrace;
		Field->BrushRadius = 4.0f;
		Field->BrushTerraceLevels = 2;
		Field->BeginTerraceStroke(FVector(4000.0, -2500.0, 0.0));
		for (double X = 3000.0; X <= 6000.0; X += 500.0) Field->PaintDab(FVector2D(X, -2500.0));
		Field->EndPaintStroke();
		Build();
	});

	// The path moved along the terrace.
	Check(TEXT("path"), [&]()
	{
		Path->Path->SetSplinePoints({ FVector(5500.0, 900.0, 0.0), FVector(5500.0, 3600.0, 0.0) }, ESplineCoordinateSpace::World);
		Build();
	});

	// The road on its own moved: the tiles it reached before and after.
	Check(TEXT("road"), [&]()
	{
		Spur->Spline->SetSplinePoints({ FVector(0.0, 20000.0, 0.0), FVector(9000.0, 21500.0, 0.0) }, ESplineCoordinateSpace::World);
		Build();
	});

	// The moved road is drawn as built once the preview is made again (edits settling): that, and the scan it brings, done before the next
	// check, whose list (GroundDirtyTilesForTest) is the last scan's only.
	for (int32 Frame = 0; Frame < 3000 && (Network->IsBuilding() || Network->IsPreviewPending() || Network->IsUpdatePending() || Network->IsGroundScanPendingForTest() || CSMeshWrite::MeshWritesInFlight() > 0); Frame++)
	{
		Network->Tick(0.0f);
		FTSTicker::GetCoreTicker().Tick(0.0f);
		FlushRenderingCommands();
		if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		FPlatformProcess::Sleep(0.002f);
	}
	Network->FinishWrites();

	// The gap style, built by ticks as the editor runs them: not one wait for the GPU on the way.
	Check(TEXT("gap style, by ticks"), [&]()
	{
		const int64 Before = UCSMesh::GetBlockingFlushCount();
		Field->SetGapStyleInBox(FVector2D(1000.0, -2300.0), FVector2D(1800.0, -1500.0), ECSCityGapStyle::NightMarket);
		Network->RequestRebuild();
		for (int32 Frame = 0; Frame < 3000; Frame++)
		{
			Network->Tick(0.0f);
			FTSTicker::GetCoreTicker().Tick(0.0f);
			if (!Network->IsBuilding() && !Network->IsUpdatePending() && !Network->IsGroundScanPendingForTest() && CSMeshWrite::MeshWritesInFlight() == 0) break;
			FlushRenderingCommands();
			if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			FPlatformProcess::Sleep(0.002f);
		}
		TestEqual(TEXT("gap style, by ticks: no waits"), UCSMesh::GetBlockingFlushCount() - Before, int64(0));
		Network->FinishWrites();
	});

	// A long slanted terrace far along the first road, then a bite out of its near end: worked out whole (before B4's wiring) its edges moved far
	// from the bite; a terrace tile at a time only the tiles round the bite change, and the GPU finds what moved among the tiles they reach.
	Field->SetTerraceInPolygon({ FVector2D(14000.0, 2000.0), FVector2D(24000.0, 5200.0), FVector2D(24000.0, 6400.0), FVector2D(14000.0, 3200.0) }, 150.0f);
	Build();
	const FBox2D Bite(FVector2D(14000.0, 1500.0), FVector2D(16000.0, 3800.0));
	Check(TEXT("a bite far from most of its edges"), [&]()
	{
		Field->BrushChannel = ECSCityFieldChannel::Terrace;
		Field->BrushRadius = 3.0f;
		Field->BrushTerraceLevels = 0;
		Field->BeginTerraceStroke(FVector(14800.0, 2600.0, 0.0));
		Field->PaintDab(FVector2D(14800.0, 2600.0));
		Field->EndPaintStroke();
		Build();
	}, &Bite);

	// Nothing changed: no tile looked at, none written.
	Build();
	TestEqual(TEXT("unchanged: no tile looked at"), Network->GroundTilesLookedAtForTest(), 0);
	TestEqual(TEXT("unchanged: none written"), Network->GroundTilesRebuilt, 0);
	return true;
}

#endif
