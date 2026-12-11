#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/BoxComponent.h"
#include "Components/SplineComponent.h"
#include "CSCityFieldActor.h"
#include "CSCityGroundKit.h"
#include "CSCityPathActor.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "Tests/AutomationEditorCommon.h"

// The first batch of CityEditGpu_Plan.md (3.1): what a field edit no longer reads again. A1: the terrace cells kept on the GPU are TerraceAt's;
// a ground write that looks again only where the changes reach writes what one looking at every tile would. A2: a terrace stroke on the map
// works the outlines out once, at its end. A4: Erase Box tells of its layers once.

namespace
{
using namespace CSCity;

bool CSCityEditGpuTests_SameLine(const ACSCityFieldActor::FMapLine& A, const ACSCityFieldActor::FMapLine& B)
{
	return A.A.Equals(B.A, 0.01) && A.B.Equals(B.B, 0.01) && A.Color == B.Color;
}

// The 64 m terrace page a point is in.
FIntPoint CSCityEditGpuTests_Page(const FVector2D& P)
{
	const double Page = TerraceCellCm * TerracePageCells;
	return FIntPoint(FMath::FloorToInt32(P.X / Page), FMath::FloorToInt32(P.Y / Page));
}
}

// A1: the field's terrace cells on the GPU are TerraceAt's cell for cell, over every page painted and the pages round them: a page all one
// level, pages with cells of their own, the cells a squared corner moved. A stroke writes again only the pages it changed, into slots of their
// own (a copy held from before reads what it did), and more pages than the pool has room for go into a new one (the copy before still reads
// the old). (TerraceWindowSummary, which summed a tile's window up on the CPU, is gone, and its checks with it: CityEditGpu G3, G4.)
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceResidentTest, "PCGPlugins.CSRoadNet.City.TerraceResident",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceResidentTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	TestFalse(TEXT("nothing painted: no copy"), Field->GpuTerraces().IsValid());

	// Every cell of the pages read back, of those painted and of the pages round them, against TerraceAt's (SquaredTerraceCell).
	auto Wrong = [&](const FString& What, const TSharedPtr<FTerraceFieldGpu>& Copy)
	{
		const TMap<FIntPoint, TArray<int16>> Read = ReadTerracesForTest(Copy);
		TSet<FIntPoint> Pages;
		for (const TPair<FIntPoint, TArray<int16>>& Pair : Read) Pages.Add(Pair.Key);
		TArray<FBox2D> Painted;
		Field->TerracePageBoxes(Painted);
		for (const FBox2D& Box : Painted)
		{
			const FIntPoint Key = CSCityEditGpuTests_Page(Box.GetCenter());
			for (int32 Y = -1; Y <= 1; Y++) for (int32 X = -1; X <= 1; X++) Pages.Add(Key + FIntPoint(X, Y));
		}
		int32 Count = 0;
		for (const FIntPoint& Key : Pages)
		{
			const TArray<int16>* Cells = Read.Find(Key);
			for (int32 Y = 0; Y < TerracePageCells; Y++)
			{
				for (int32 X = 0; X < TerracePageCells; X++)
				{
					const FIntPoint Cell = Key * TerracePageCells + FIntPoint(X, Y);
					const int16 Want = Field->SquaredTerraceCell(Cell.X, Cell.Y);
					const int16 Got = Cells ? (*Cells)[Y * TerracePageCells + X] : TerraceNone;
					if (Want == Got) continue;
					if (Count++ < 4) AddError(FString::Printf(TEXT("%s: cell (%d, %d) reads %d on the GPU, %d by TerraceAt"), *What, Cell.X, Cell.Y, Got, Want));
				}
			}
		}
		AddInfo(FString::Printf(TEXT("%s: %d pages read back, %d looked at"), *What, Read.Num(), Pages.Num()));
		return Count;
	};

	// A page all one level, a page with a square on it, and a triangle whose sharp point squaring cuts off.
	Field->SetTerraceInBox(FVector2D(0.0, 0.0), FVector2D(6400.0, 6400.0), 300.0f);
	Field->SetTerraceInBox(FVector2D(7000.0, 1000.0), FVector2D(9000.0, 3000.0), 150.0f);
	Field->SetTerraceInPolygon({ FVector2D(-6000.0, 1000.0), FVector2D(-3000.0, 196.0), FVector2D(-3000.0, 1804.0) }, 450.0f);
	const TSharedPtr<FTerraceFieldGpu> First = Field->GpuTerraces();
	if (!TestTrue(TEXT("painted: a copy"), First.IsValid())) return false;
	TestEqual(TEXT("painted: the copy is TerraceAt's"), Wrong(TEXT("painted"), First), 0);
	TestTrue(TEXT("painted: the same copy while nothing changes"), Field->GpuTerraces() == First);
	const CSCity::FTerraceResident* Resident = Field->TerraceResidentForTest();
	if (!TestNotNull(TEXT("painted: kept"), Resident)) return false;
	const TMap<FIntPoint, TArray<int16>> FirstRead = ReadTerracesForTest(First);

	// A stroke on the page all one level: that page written again, into a slot of its own; the copy before reads what it did.
	Field->BrushChannel = ECSCityFieldChannel::Terrace;
	Field->BrushRadius = 3.0f;
	Field->BrushTerraceLevels = 1;
	Field->BeginTerraceStroke(FVector(3200.0, 3200.0, 0.0));
	for (double X = 2000.0; X <= 4400.0; X += 400.0) Field->PaintDab(FVector2D(X, 3200.0));
	Field->EndPaintStroke();
	const TSharedPtr<FTerraceFieldGpu> Second = Field->GpuTerraces();
	TestTrue(TEXT("stroke: a new copy"), Second.IsValid() && Second != First);
	TestEqual(TEXT("stroke: the copy is TerraceAt's"), Wrong(TEXT("stroke"), Second), 0);
	const TMap<FIntPoint, TArray<int16>> SecondRead = ReadTerracesForTest(Second);
	AddInfo(FString::Printf(TEXT("stroke: %d pages written, a new pool %d, %d slots"), Resident->LastWritten, Resident->bLastNewPool ? 1 : 0, Resident->Capacity));
	TestTrue(TEXT("stroke: only the pages it changed written"), Resident->LastWritten >= 1 && Resident->LastWritten < FirstRead.Num());
	TestFalse(TEXT("stroke: into the same pool"), Resident->bLastNewPool);
	// A copy reads back as it was read when it was made.
	auto AsRead = [](const TSharedPtr<FTerraceFieldGpu>& Copy, const TMap<FIntPoint, TArray<int16>>& Before)
	{
		const TMap<FIntPoint, TArray<int16>> Again = ReadTerracesForTest(Copy);
		bool bSame = Again.Num() == Before.Num();
		for (const TPair<FIntPoint, TArray<int16>>& Pair : Before) bSame &= Again.Contains(Pair.Key) && Again[Pair.Key] == Pair.Value;
		return bSame;
	};
	TestTrue(TEXT("stroke: the copy before still reads what it read"), AsRead(First, FirstRead));

	// More pages than the pool has room for: a new pool, and the copy before still on the old one.
	for (int32 I = 0; I < 24; I++) Field->SetTerraceInBox(FVector2D(I * 6400.0 + 1000.0, 20000.0), FVector2D(I * 6400.0 + 2000.0, 21000.0), 75.0f * float(1 + I % 3));
	const TSharedPtr<FTerraceFieldGpu> Third = Field->GpuTerraces();
	TestTrue(TEXT("many pages: a new pool"), Resident->bLastNewPool);
	TestEqual(TEXT("many pages: the copy is TerraceAt's"), Wrong(TEXT("many pages"), Third), 0);
	TestTrue(TEXT("many pages: the copy before still reads what it read"), AsRead(Second, SecondRead));

	// Cleared in part, in a box across pages.
	Field->ClearTerraceInBox(FVector2D(5000.0, -500.0), FVector2D(8000.0, 2500.0));
	TestEqual(TEXT("cleared in part: the copy is TerraceAt's"), Wrong(TEXT("cleared in part"), Field->GpuTerraces()), 0);

	Field->ClearField();
	TestFalse(TEXT("cleared: no copy"), Field->GpuTerraces().IsValid());
	return true;
}

// A1: on a network, a ground write that looks again only at the tiles the changes since reach (the field's, a path's; since CityEditGpu B4's
// wiring, those the terrace tiles that came out different reach when the outlines were worked out again) comes to what one that looks at every
// tile again comes to, tile by tile: after each edit the network is built, then built again having forgotten what it found, and that writes
// nothing and keeps every tile's hash. Edits: a terrace stroke (which rewrites only the ground tiles it touched and the ring round them: the
// outlines are worked out a terrace tile at a time; on L_NCCornerTest one stroke wrote 39 of 58 before), a corner style (a layer the ground does
// not read: the tiles it reaches looked at, none written), a path, a terrace far
// off, Erase Box, a triangle whose point squaring cuts off, the squaring switched off and on (which only the outlines' revision tells of,
// TerraceOutlineRevision; every tile looked at), another terrace step.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundIncrementalTest, "PCGPlugins.CSRoadNet.City.GroundIncremental",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundIncrementalTest::RunTest(const FString& Parameters)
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
	Network->Lots.BaseSide = 350.0f; // the default base box (a square about the roads) only as wide as these roads need
	Network->bBuildGround = true;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->Lots.Vacancy = 1.0f;
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!TestNotNull(TEXT("road"), Road)) return false;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = TEXT("Medium Road");
	Road->Spline->SetSplinePoints({ FVector(0.0, 0.0, 0.0), FVector(18000.0, 0.0, 0.0) }, ESplineCoordinateSpace::World);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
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
	Build();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const int32 Tiles = Network->NumGroundTiles;
	if (!TestTrue(TEXT("built: ground tiles"), Tiles > 1)) return false;
	Build();
	TestEqual(TEXT("unchanged: no tile looked at again"), Network->GroundTilesLookedAtForTest(), 0);
	TestEqual(TEXT("unchanged: none written"), Network->GroundTilesRebuilt, 0);

	// The write after an edit, then one looking at every tile: nothing more to write, the same tile for tile. How many the first looked at
	// (CityEditGpu G3: had the GPU look at), and how many it wrote (OutWritten); which it wrote (OutTiles: those whose hash it changed, or new).
	auto Compare = [&](const TCHAR* What, int32* OutWritten = nullptr, TArray<FIntPoint>* OutTiles = nullptr)
	{
		const TMap<FIntPoint, uint64> Had = Network->GroundHashesForTest();
		Build();
		const int32 Looked = Network->GroundTilesLookedAtForTest();
		const int32 Written = Network->GroundTilesRebuilt;
		const TMap<FIntPoint, uint64> Seen = Network->GroundHashesForTest();
		if (OutTiles)
		{
			OutTiles->Reset();
			for (const TPair<FIntPoint, uint64>& Pair : Seen) if (Had.FindRef(Pair.Key) != Pair.Value || !Had.Contains(Pair.Key)) OutTiles->Add(Pair.Key);
		}
		Network->ForgetGroundFieldPartsForTest();
		Build();
		TestEqual(FString::Printf(TEXT("%s: all of them looked at again"), What), Network->GroundTilesLookedAtForTest(), Network->NumGroundTiles);
		TestEqual(FString::Printf(TEXT("%s: nothing more written"), What), Network->GroundTilesRebuilt, 0);
		const TMap<FIntPoint, uint64> Full = Network->GroundHashesForTest();
		int32 Differ = Seen.Num() == Full.Num() ? 0 : FMath::Abs(Seen.Num() - Full.Num());
		for (const TPair<FIntPoint, uint64>& Pair : Seen)
		{
			const uint64* Other = Full.Find(Pair.Key);
			if (Other && *Other == Pair.Value) continue;
			if (Differ++ < 4) AddError(FString::Printf(TEXT("%s: tile (%d, %d) differs from a full look"), What, Pair.Key.X, Pair.Key.Y));
		}
		TestEqual(FString::Printf(TEXT("%s: the same tiles, tile for tile"), What), Differ, 0);
		AddInfo(FString::Printf(TEXT("%s: %d of %d ground tiles looked at again, %d written"), What, Looked, Network->NumGroundTiles, Written));
		if (OutWritten) *OutWritten = Written;
		return Looked;
	};

	// A stroke by the road.
	Field->BrushChannel = ECSCityFieldChannel::Terrace;
	Field->BrushRadius = 4.0f;
	Field->BrushTerraceLevels = 2;
	Field->BeginTerraceStroke(FVector(6000.0, 2500.0, 0.0));
	for (double X = 5000.0; X <= 7000.0; X += 500.0) Field->PaintDab(FVector2D(X, 2500.0));
	Field->EndPaintStroke();
	// CityEditGpu B4 (wave 4 W): the outlines are worked out a terrace tile at a time, so the stroke changes the edges of the tiles it touched and
	// the ring round them only, and the GPU looks at the ground tiles those reach: it writes only the ground tiles the stroke touched and the
	// ring round them (11-18, the outlines worked out whole: 39 of 58 on L_NCCornerTest).
	int32 Written = 0;
	TArray<FIntPoint> StrokeTiles;
	Compare(TEXT("stroke"), &Written, &StrokeTiles);
	TestTrue(TEXT("stroke: not every tile written"), Written < Tiles);
	{
		const double TileCm = double(Network->GroundTileSizeInUse) * 100.0;
		// The dabs' cells (radius 4 m round x 50..70 m, y 25 m), and the ground tiles they are in.
		const FBox2D Touched(FVector2D(5000.0 - 400.0, 2500.0 - 400.0), FVector2D(7000.0 + 400.0, 2500.0 + 400.0));
		const FIntPoint Low(FMath::FloorToInt32(Touched.Min.X / TileCm), FMath::FloorToInt32(Touched.Min.Y / TileCm));
		const FIntPoint High(FMath::FloorToInt32(Touched.Max.X / TileCm), FMath::FloorToInt32(Touched.Max.Y / TileCm));
		int32 Off = 0;
		for (const FIntPoint& Key : StrokeTiles)
		{
			if (Key.X >= Low.X - 1 && Key.X <= High.X + 1 && Key.Y >= Low.Y - 1 && Key.Y <= High.Y + 1) continue;
			if (Off++ < 4) AddError(FString::Printf(TEXT("stroke: ground tile (%d, %d) written, past the ring round the tiles it touched ((%d, %d) to (%d, %d))"), Key.X, Key.Y, Low.X, Low.Y, High.X, High.Y));
		}
		TestEqual(TEXT("stroke: only the ground tiles it touched and the ring round them written"), Off, 0);
		TestTrue(FString::Printf(TEXT("stroke: something written (%d tiles)"), StrokeTiles.Num()), StrokeTiles.Num() > 0);
	}

	// A corner style over a small box.
	Field->SetCornerStyleInBox(FVector2D(1000.0, 1500.0), FVector2D(1800.0, 2300.0), ECSCityCornerStyle::Chamfer);
	TestTrue(TEXT("corner style: not every tile looked at"), Compare(TEXT("corner style")) < Tiles);

	// A path onto the stroke's terrace.
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("path"), Path)) return false;
	Path->Width = 3.0f;
	Path->Path->SetSplinePoints({ FVector(6000.0, 900.0, 0.0), FVector(6000.0, 3600.0, 0.0) }, ESplineCoordinateSpace::World);
	TestTrue(TEXT("path: not every tile looked at"), Compare(TEXT("path")) < Tiles);

	// A terrace far along the road.
	Field->SetTerraceInBox(FVector2D(16000.0, -4300.0), FVector2D(17500.0, -1700.0), -75.0f);
	Compare(TEXT("far terrace"), &Written);
	TestTrue(TEXT("far terrace: not every tile written"), Written < Tiles);

	// Erase Box over part of the stroke.
	Field->SetActorLocation(FVector(6500.0, 2500.0, 0.0));
	Field->Brush->SetBoxExtent(FVector(600.0, 600.0, 1000.0));
	Field->EraseBox();
	Compare(TEXT("erase box"));

	// A triangle whose sharp point squaring cuts off, the cells under it moved.
	Field->SetTerraceInPolygon({ FVector2D(9000.0, 3000.0), FVector2D(12000.0, 2196.0), FVector2D(12000.0, 3804.0) }, 300.0f);
	Compare(TEXT("triangle"));

	// The squaring switched off and on again: nothing painted changes, only the outlines and the cells squaring moved, which nothing but the
	// outlines' revision (TerraceOutlineRevision) tells the network of.
	if (IConsoleVariable* Square = IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.TerraceSquareCorners")))
	{
		const int32 Was = Square->GetInt();
		Square->Set(0, ECVF_SetByCode);
		Compare(TEXT("squaring off"));
		Square->Set(Was, ECVF_SetByCode);
		Compare(TEXT("squaring on"));
	}

	// Another terrace step: every tile.
	Field->TerraceStep = 50.0f;
	TestEqual(TEXT("another step: every tile looked at"), Compare(TEXT("another step")), Network->NumGroundTiles);
	return true;
}

// A2: a terrace stroke on the map: no dab works the outlines out again. Its end works them out once, and the map shows them as BuildMapLines
// has them. (CityEditGpu G4: what the map shows during the stroke is drawn from the pages on the GPU, City.FieldMapPreview.)
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceStrokeMapTest, "PCGPlugins.CSRoadNet.City.TerraceStrokeMap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityTerraceStrokeMapTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Field->BrushChannel = ECSCityFieldChannel::Terrace;
	Field->SetTerraceInBox(FVector2D(0.0, 0.0), FVector2D(6400.0, 6400.0), 300.0f);
	Field->SetTerraceInBox(FVector2D(13000.0, 1000.0), FVector2D(15000.0, 3000.0), 150.0f);
	const TArray<ACSCityFieldActor::FMapLine> Before = Field->MapLinesForTest();
	TestEqual(TEXT("before: the map's outlines are BuildMapLines'"), Before.Num(), Field->BuildMapLines().Num());
	TestTrue(TEXT("before: two squares' outlines"), Before.Num() >= 8);
	const int32 Worked = int32(Field->TerraceOutlineRevision());

	Field->BrushRadius = 3.0f;
	Field->BrushTerraceLevels = 1;
	Field->BeginTerraceStroke(FVector(3200.0, 3200.0, 0.0));
	for (double X = 2000.0; X <= 4400.0; X += 400.0) Field->PaintDab(FVector2D(X, 3200.0));
	TestEqual(TEXT("dabs: the outlines not worked out"), int32(Field->TerraceOutlineRevision()), Worked);

	Field->EndPaintStroke();
	// CityEditGpu G4: what the stroke wrote comes back after its end; the outlines are worked out once it is back and the map reads them.
	const TArray<ACSCityFieldActor::FMapLine> After = Field->MapLinesForTest();
	TestEqual(TEXT("its end: worked out once"), int32(Field->TerraceOutlineRevision()), Worked + 1);
	const TArray<ACSCityFieldActor::FMapLine> Outlines = Field->BuildMapLines();
	bool bSame = After.Num() == Outlines.Num();
	for (int32 I = 0; I < After.Num() && bSame; I++) bSame = CSCityEditGpuTests_SameLine(After[I], Outlines[I]);
	TestTrue(TEXT("its end: the map's outlines are BuildMapLines'"), bSame);
	TestTrue(TEXT("its end: more outlines than before"), After.Num() > Before.Num());
	TestEqual(TEXT("its end: no more working out"), int32(Field->TerraceOutlineRevision()), Worked + 1);
	return true;
}

// A4: Erase Box takes every layer off the cells of the box and tells whatever stands there once, its props on their own path.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFieldEraseOnceTest, "PCGPlugins.CSRoadNet.City.FieldEraseOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityFieldEraseOnceTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	const FVector2D Min(1000.0, 1000.0);
	const FVector2D Max(5000.0, 5000.0);
	const FVector2D At(3000.0, 3000.0);
	Field->SetCornerStyleInBox(Min, Max, ECSCityCornerStyle::Chamfer);
	Field->SetElevationInBox(Min, Max, 2.0f);
	Field->SetBuildingStyleInBox(Min, Max, 2);
	Field->SetTerraceInBox(Min, Max, 150.0f);
	Field->SetPropTypeInBox(Min, Max, 1);
	float Top = 0.0f;
	TestTrue(TEXT("painted: a terrace"), Field->TerraceAt(At, Top));
	TestEqual(TEXT("painted: a prop type"), Field->PropTypeAt(At), 1);

	Field->SetActorLocation(FVector(At, 0.0));
	Field->Brush->SetBoxExtent(FVector(3000.0, 3000.0, 1000.0));
	const uint32 Changes = Field->ChangesForTest();
	Field->EraseBox();
	TestEqual(TEXT("erased: told once"), int32(Field->ChangesForTest() - Changes), 1);
	TestEqual(TEXT("erased: the corner style"), Field->CornerStyleAt(At), ECSCityCornerStyle::Auto);
	TestEqual(TEXT("erased: the height"), Field->ElevationAt(At), 0.0f);
	TestEqual(TEXT("erased: the building style"), Field->BuildingStyleAt(At), 0);
	TestFalse(TEXT("erased: the terrace"), Field->TerraceAt(At, Top));
	TestEqual(TEXT("erased: the prop type"), Field->PropTypeAt(At), -1);
	TestEqual(TEXT("erased: no pages"), Field->NumPages + Field->NumTerracePages + Field->NumPropPages, 0);

	// One layer's edit is told once, as before.
	const uint32 Again = Field->ChangesForTest();
	Field->SetCornerStyleInBox(Min, Max, ECSCityCornerStyle::Round);
	TestEqual(TEXT("one layer: told once"), int32(Field->ChangesForTest() - Again), 1);
	return true;
}

#endif
