#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/BoxComponent.h"
#include "Components/SplineComponent.h"
#include "CSCityFieldActor.h"
#include "CSCityGroundKit.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceGpu.h"
#include "CSCityTerraceGpuTestUtils.h"
#include "CSCityTerraceTiles.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Editor.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "ScopedTransaction.h"
#include "Tests/AutomationEditorCommon.h"

// CityEditGpu B4, the wiring (wave 4 W; CSCityFieldActor.h, CSCityTerraceTiles.h): the field's terrace outlines worked out a tile at a time,
// the tiles every write reaches and the ring round them; the log of the tiles that came out different; the ground looking only where they
// reach; and the terraces' last CPU writes (a polygon, the fill from the roads) written on the GPU by their CPU loops' rules.

namespace
{
using namespace CSCity;

// Every tile's outlines and moved cells, as kept now.
TMap<FIntPoint, FTerraceTile> CSCityTerraceWiringTests_Tiles(const ACSCityFieldActor& Field)
{
	TMap<FIntPoint, FTerraceTile> Out;
	Field.TerraceChains();
	if (const FTerraceTileCache* Cache = Field.TerraceTilesForTest()) for (const FIntPoint& Key : Cache->Keys()) Out.Add(Key, *Cache->Find(Key));
	return Out;
}

// The field's terrace tiles as it worked them out a few at a time, against every tile worked out anew from its cells (the same tile size and
// squaring; CityEditGpu B4, wave 5 X: and the same way, the GPU's while the field's outlines are the GPU's, CSCityTerraceGpuTestUtils.h), tile
// for tile, bit for bit, and TerraceChains against the fresh tiles' outlines, row by row: how many differ, the first few told.
int32 CSCityTerraceWiringTests_Differ(FAutomationTestBase& Test, const FString& What, const ACSCityFieldActor& Field)
{
	Field.TerraceChains();
	const FTerraceTileCache* Kept = Field.TerraceTilesForTest();
	if (!Kept)
	{
		Test.AddError(What + TEXT(": the field has worked out no terrace tiles"));
		return 1;
	}
	const int32 Cells = Kept->GetTileCells();
	FTerraceTileCache Fresh(Cells);
	FString Error;
	if (!CSCityTerraceGpuTestUtils::WorkOutAnew(CSCityTerraceGpuTestUtils::PaintedCells(Field), Fresh, Error))
	{
		Test.AddError(FString::Printf(TEXT("%s: every tile worked out anew: %s"), *What, *Error));
		return 1;
	}
	TSet<FIntPoint> Keys;
	Keys.Append(Kept->Keys());
	Keys.Append(Fresh.Keys());
	int32 Differ = 0;
	auto Say = [](const FTerraceTile* Tile)
	{
		return Tile ? FString::Printf(TEXT("%d stretches and %d cells moved"), Tile->Chains.Num(), Tile->Moved.Num()) : FString(TEXT("nothing"));
	};
	for (const FIntPoint& Key : Keys)
	{
		const FTerraceTile* A = Kept->Find(Key);
		const FTerraceTile* B = Fresh.Find(Key);
		if (A && B && A->Same(*B)) continue;
		if (Differ++ < 4) Test.AddError(FString::Printf(TEXT("%s: terrace tile (%d, %d) worked out a few tiles at a time has %s, every tile worked out anew %s"), *What, Key.X, Key.Y, *Say(A), *Say(B)));
	}
	const TArray<FTerraceChain>& Chains = Field.TerraceChains();
	const TArray<FTerraceChain> All = Fresh.AllChains();
	int32 First = 0;
	while (First < Chains.Num() && First < All.Num() && Chains[First].Points == All[First].Points && Chains[First].Left == All[First].Left && Chains[First].Right == All[First].Right && Chains[First].bClosed == All[First].bClosed) First++;
	if (First < Chains.Num() || First < All.Num())
	{
		Test.AddError(FString::Printf(TEXT("%s: TerraceChains has %d stretches, the tiles worked out anew %d; the first that differs %d"), *What, Chains.Num(), All.Num(), First));
		Differ++;
	}
	return Differ;
}

// The tiles in a log within Reach tiles (Chebyshev) of any of Near.
int32 CSCityTerraceWiringTests_Far(const TArray<FIntPoint>& Tiles, const TArray<FIntPoint>& Near, int32 Reach)
{
	int32 Far = 0;
	for (const FIntPoint& Tile : Tiles)
	{
		bool bNear = false;
		for (const FIntPoint& One : Near) bNear |= FMath::Abs(Tile.X - One.X) <= Reach && FMath::Abs(Tile.Y - One.Y) <= Reach;
		Far += bNear ? 0 : 1;
	}
	return Far;
}

// The terrace tiles (Cells wide) a box of world cm reaches.
TArray<FIntPoint> CSCityTerraceWiringTests_TilesOf(const FBox2D& Box, int32 Cells)
{
	const FIntPoint Low = TerraceTileOf(FIntPoint(FMath::FloorToInt32(Box.Min.X / TerraceCellCm), FMath::FloorToInt32(Box.Min.Y / TerraceCellCm)), Cells);
	const FIntPoint High = TerraceTileOf(FIntPoint(FMath::FloorToInt32(Box.Max.X / TerraceCellCm), FMath::FloorToInt32(Box.Max.Y / TerraceCellCm)), Cells);
	TArray<FIntPoint> Out;
	for (int32 Y = Low.Y; Y <= High.Y; Y++) for (int32 X = Low.X; X <= High.X; X++) Out.Add(FIntPoint(X, Y));
	return Out;
}

// The copy of the terraces on the GPU against TerraceAt's cells, every cell of every page in it: how many differ.
int32 CSCityTerraceWiringTests_CopyWrong(FAutomationTestBase& Test, const ACSCityFieldActor& Field, const FString& What)
{
	int32 Wrong = 0;
	for (const TPair<FIntPoint, TArray<int16>>& Pair : ReadTerracesForTest(Field.GpuTerraces()))
	{
		for (int32 Index = 0; Index < TerracePageSize; Index++)
		{
			const FIntPoint Cell = Pair.Key * TerracePageCells + FIntPoint(Index % TerracePageCells, Index / TerracePageCells);
			const int16 Want = Field.SquaredTerraceCell(Cell.X, Cell.Y);
			if (Pair.Value[Index] == Want) continue;
			if (Wrong++ < 4) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) reads %d on the GPU, %d by TerraceAt"), *What, Cell.X, Cell.Y, Pair.Value[Index], Want));
		}
	}
	return Wrong;
}

// SetTerraceInPolygon's CPU loop before (in doubles): whether a cell's middle is inside, and how far it is from the nearest side (cm).
bool CSCityTerraceWiringTests_Inside(const TArray<FVector2D>& Points, int32 X, int32 Y, double& OutNearest)
{
	const FVector2D P((X + 0.5) * TerraceCellCm, (Y + 0.5) * TerraceCellCm);
	bool bInside = false;
	OutNearest = TNumericLimits<double>::Max();
	for (int32 I = 0, J = Points.Num() - 1; I < Points.Num(); J = I++)
	{
		const FVector2D& A = Points[I];
		const FVector2D& B = Points[J];
		if ((A.Y > P.Y) != (B.Y > P.Y) && P.X < (B.X - A.X) * (P.Y - A.Y) / (B.Y - A.Y) + A.X) bInside = !bInside;
		OutNearest = FMath::Min(OutNearest, FVector2D::Distance(P, FMath::ClosestPointOnSegment2D(P, A, B)));
	}
	return bInside;
}
}

// The terrace outlines worked out a tile at a time (CSCityFieldActor.h): after each write - a box, a stroke, a polygon, a box cleared, Erase Box,
// an undo and a redo, a fill from the roads' kind, the squaring switched off and on - the tiles the field keeps are, tile for tile, every tile
// worked out anew from its cells, and TerraceChains is theirs. A write logs only tiles near it (TerraceTilesChangedSince), and the map's lines
// of a tile it did not reach are the very set they were; the squaring switched, the log cannot say. The tiles are the ground's, 64 cells here (a
// network's GroundTileSize of 32 m, the least), so that the writes cross many tiles' borders.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceTilesWiredTest, "PCGPlugins.CSRoadNet.City.TerraceTilesWired",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceTilesWiredTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	// A network that writes ground, for the tiles' size only (never built here).
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 650.0f; // the default base box (a square about the roads) only as wide as these roads need
	Network->bBuildGround = true;
	Network->GroundTileSize = 32.0f;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Field->BrushChannel = ECSCityFieldChannel::Terrace;
	TestEqual(TEXT("the tiles' size: the network's ground tiles' (32 m)"), Field->TerraceTileCells(), 64);

	// Two places far apart: a terrace about the origin, and one 300 m off whose tiles no write below reaches.
	Field->SetTerraceInBox(FVector2D(-2000.0, -1500.0), FVector2D(5200.0, 4100.0), 150.0f);
	Field->SetTerraceInBox(FVector2D(30000.0, 30000.0), FVector2D(34000.0, 33000.0), 225.0f);
	TestEqual(TEXT("two boxes: every tile as worked out anew"), CSCityTerraceWiringTests_Differ(*this, TEXT("two boxes"), *Field), 0);
	const FTerraceTileCache* Cache = Field->TerraceTilesForTest();
	if (!TestNotNull(TEXT("two boxes: the tiles"), Cache)) return false;
	TestEqual(TEXT("two boxes: tiles of 64 cells"), Cache->GetTileCells(), 64);
	const int32 Cells = Cache->GetTileCells();
	const FBox2D FarBox(FVector2D(30000.0, 30000.0), FVector2D(34000.0, 33000.0));
	const TArray<FIntPoint> FarTiles = CSCityTerraceWiringTests_TilesOf(FarBox.ExpandBy(Cells * TerraceCellCm), Cells);
	auto FarSame = [&](const FString& What, const TMap<FIntPoint, FTerraceTile>& Before)
	{
		const TMap<FIntPoint, FTerraceTile> Now = CSCityTerraceWiringTests_Tiles(*Field);
		int32 Differ = 0;
		for (const FIntPoint& Key : FarTiles)
		{
			const FTerraceTile* A = Before.Find(Key);
			const FTerraceTile* B = Now.Find(Key);
			if ((!A && !B) || (A && B && A->Same(*B))) continue;
			if (Differ++ < 4) AddError(FString::Printf(TEXT("%s: terrace tile (%d, %d) 300 m off changed"), *What, Key.X, Key.Y));
		}
		return Differ;
	};

	// Each write: the tiles as worked out anew, the far ones as they were, and the log only near the write (the tiles it reached, the ring
	// round them and the tiles across their crossings: two tiles from what it reached).
	auto Check = [&](const FString& What, TFunctionRef<void()> Write, const FBox2D& Reached)
	{
		Field->TerraceChains();
		const uint32 Since = Field->TerraceOutlineRevision();
		const TMap<FIntPoint, FTerraceTile> Before = CSCityTerraceWiringTests_Tiles(*Field);
		TArray<TSharedPtr<const ACSCityFieldActor::FMapTileSet>> MapTiles;
		TArray<TSharedPtr<const ACSCityFieldActor::FMapLineSet>> LinesBefore;
		Field->MapSets(MapTiles, LinesBefore);
		Write();
		TestEqual(What + TEXT(": every tile as worked out anew"), CSCityTerraceWiringTests_Differ(*this, What, *Field), 0);
		TestTrue(What + TEXT(": the outlines worked out again"), Field->TerraceOutlineRevision() > Since);
		TestEqual(What + TEXT(": the tiles 300 m off as they were"), FarSame(What, Before), 0);
		TArray<FIntPoint> Logged;
		int32 LogCells = 0;
		if (TestTrue(What + TEXT(": the log says which tiles"), Field->TerraceTilesChangedSince(Since, Logged, LogCells)))
		{
			TestEqual(What + TEXT(": the log's tiles' size"), LogCells, Cells);
			const int32 Far = CSCityTerraceWiringTests_Far(Logged, CSCityTerraceWiringTests_TilesOf(Reached, Cells), 2);
			TestEqual(FString::Printf(TEXT("%s: tiles logged past two tiles from what it reached (of %d logged)"), *What, Logged.Num()), Far, 0);
			int32 Unchanged = 0;
			const TMap<FIntPoint, FTerraceTile> After = CSCityTerraceWiringTests_Tiles(*Field);
			for (const TPair<FIntPoint, FTerraceTile>& Pair : After) if (!Before.Contains(Pair.Key) || !Before[Pair.Key].Same(Pair.Value)) Unchanged += Logged.Contains(Pair.Key) ? 0 : 1;
			for (const TPair<FIntPoint, FTerraceTile>& Pair : Before) if (!After.Contains(Pair.Key)) Unchanged += Logged.Contains(Pair.Key) ? 0 : 1;
			TestEqual(What + TEXT(": every tile that came out different logged"), Unchanged, 0);
		}
		// The map's lines a tile at a time: the far tiles' sets the very ones they were.
		TArray<TSharedPtr<const ACSCityFieldActor::FMapLineSet>> LinesAfter;
		Field->MapSets(MapTiles, LinesAfter);
		int32 Remade = 0;
		for (const TSharedPtr<const ACSCityFieldActor::FMapLineSet>& Set : LinesBefore)
		{
			if (!Set || Set->Lines.Num() == 0 || !FarBox.ExpandBy(200.0).IsInside(FVector2D(Set->Lines[0].A))) continue;
			Remade += LinesAfter.Contains(Set) ? 0 : 1;
		}
		TestEqual(What + TEXT(": the far tiles' map lines not made again"), Remade, 0);
		int32 Lines = 0;
		for (const TSharedPtr<const ACSCityFieldActor::FMapLineSet>& Set : LinesAfter) Lines += Set ? Set->Lines.Num() : 0;
		int32 Edges = 0;
		for (const FTerraceChain& Chain : Field->TerraceChains()) Edges += Chain.bClosed ? Chain.Points.Num() : Chain.Points.Num() - 1;
		TestEqual(What + TEXT(": the map's lines, an edge each"), Lines, Edges);
	};

	// A box across tiles' borders.
	Check(TEXT("box"), [&]() { Field->SetTerraceInBox(FVector2D(3000.0, 2000.0), FVector2D(6000.0, 7000.0), 300.0f); }, FBox2D(FVector2D(3000.0, 2000.0), FVector2D(6000.0, 7000.0)));

	// A stroke across a border.
	Check(TEXT("stroke"), [&]()
	{
		Field->BrushRadius = 3.0f;
		Field->BrushTerraceLevels = 1;
		Field->BeginTerraceStroke(FVector(0.0, 1000.0, 0.0));
		for (double X = -1500.0; X <= 2500.0; X += 400.0) Field->PaintDab(FVector2D(X, 1000.0 + X * 0.3));
		Field->EndPaintStroke();
	}, FBox2D(FVector2D(-1800.0, 250.0), FVector2D(2800.0, 2050.0)));

	// A triangle whose sharp point squaring cuts off, its point near a corner of four tiles (32 m, 32 m).
	const TArray<FVector2D> Triangle = { FVector2D(3300.0, 3100.0), FVector2D(7300.0, 2028.0), FVector2D(7300.0, 4172.0) };
	Check(TEXT("triangle"), [&]() { Field->SetTerraceInPolygon(Triangle, 375.0f); }, FBox2D(Triangle));

	// Part of it cleared.
	Check(TEXT("cleared in part"), [&]() { Field->ClearTerraceInBox(FVector2D(-500.0, -500.0), FVector2D(1500.0, 2500.0)); }, FBox2D(FVector2D(-500.0, -500.0), FVector2D(1500.0, 2500.0)));

	// Erase Box.
	Check(TEXT("erase box"), [&]()
	{
		Field->SetActorLocation(FVector(4000.0, 5000.0, 0.0));
		Field->Brush->SetBoxExtent(FVector(800.0, 800.0, 1000.0));
		Field->EraseBox();
	}, FBox2D(FVector2D(3200.0, 4200.0), FVector2D(4800.0, 5800.0)));

	// A fill of the empty cells, as the networks' from the roads: a level a cell over a box, the painted ones kept.
	Check(TEXT("fill"), [&]()
	{
		const FIntPoint First(-80, 100);
		const FIntPoint Size(140, 60);
		TArray<int16> Levels;
		Levels.Init(TerraceNone, Size.X * Size.Y);
		for (int32 Y = 0; Y < Size.Y; Y++) for (int32 X = 0; X < Size.X; X++) if ((X + 2 * Y) % 7 != 0) Levels[Y * Size.X + X] = int16(-1 + (X / 30) % 3);
		Field->FillEmptyTerraceCells(First, Size, Levels);
	}, FBox2D(FVector2D(-80.0, 100.0) * TerraceCellCm, FVector2D(60.0, 160.0) * TerraceCellCm));

	// A stroke undone and done again.
	if (!GEditor) AddWarning(TEXT("No editor: undo not tried."));
	else
	{
		const TMap<FIntPoint, FTerraceTile> Before = CSCityTerraceWiringTests_Tiles(*Field);
		const uint32 Since = Field->TerraceOutlineRevision();
		{
			FScopedTransaction Transaction(NSLOCTEXT("CSCityTerraceWiringTests", "Stroke", "Paint City Field"));
			Field->Modify();
			Field->BrushRadius = 4.0f;
			Field->BrushTerraceLevels = 2;
			Field->BeginTerraceStroke(FVector(1000.0, 4000.0, 0.0));
			for (double Y = 3000.0; Y <= 6000.0; Y += 500.0) Field->PaintDab(FVector2D(1000.0, Y));
			Field->EndPaintStroke();
		}
		TestEqual(TEXT("undo's stroke: every tile as worked out anew"), CSCityTerraceWiringTests_Differ(*this, TEXT("undo's stroke"), *Field), 0);
		if (TestTrue(TEXT("undo: undone"), GEditor->UndoTransaction()))
		{
			TestEqual(TEXT("undo: every tile as worked out anew"), CSCityTerraceWiringTests_Differ(*this, TEXT("undo"), *Field), 0);
			const TMap<FIntPoint, FTerraceTile> Undone = CSCityTerraceWiringTests_Tiles(*Field);
			int32 Differ = Undone.Num() == Before.Num() ? 0 : 1;
			for (const TPair<FIntPoint, FTerraceTile>& Pair : Before) Differ += Undone.Contains(Pair.Key) && Undone[Pair.Key].Same(Pair.Value) ? 0 : 1;
			TestEqual(TEXT("undo: every tile as before the stroke"), Differ, 0);
			TArray<FIntPoint> Logged;
			int32 LogCells = 0;
			TestTrue(TEXT("undo: the log still says which tiles"), Field->TerraceTilesChangedSince(Since, Logged, LogCells));
			TestEqual(TEXT("undo: the far tiles as they were"), FarSame(TEXT("undo"), Before), 0);
		}
		if (TestTrue(TEXT("redo: done again"), GEditor->RedoTransaction())) TestEqual(TEXT("redo: every tile as worked out anew"), CSCityTerraceWiringTests_Differ(*this, TEXT("redo"), *Field), 0);
	}

	// The squaring switched off and on: a new cache each time, which the log cannot say the changes of.
	if (IConsoleVariable* Square = IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.TerraceSquareCorners")))
	{
		const int32 Was = Square->GetInt();
		for (const int32 Value : { 0, Was })
		{
			Field->TerraceChains();
			const uint32 Since = Field->TerraceOutlineRevision();
			Square->Set(Value, ECVF_SetByCode);
			const FString What = FString::Printf(TEXT("squaring %d"), Value);
			TestEqual(What + TEXT(": every tile as worked out anew"), CSCityTerraceWiringTests_Differ(*this, What, *Field), 0);
			TArray<FIntPoint> Logged;
			int32 LogCells = 0;
			TestFalse(What + TEXT(": the log cannot say which tiles"), Field->TerraceTilesChangedSince(Since, Logged, LogCells));
			// Nothing changed since: the log says so.
			const uint32 Now = Field->TerraceOutlineRevision();
			TestTrue(What + TEXT(": nothing since"), Field->TerraceTilesChangedSince(Now, Logged, LogCells) && Logged.Num() == 0);
		}
	}
	return true;
}

// A stroke far from most of a network's ground (CityEditGpu B4's wiring): on a road 500 m long with its ground filled, two terraces 400 m
// apart, a stroke on the first changes no terrace tile's outlines or moved cells past the ring round the tiles it touched (the second's not at
// all) and writes no ground tile past the ring round those it touched; the GPU looked at fewer tiles than there are; a write looking at every
// tile finds nothing more. Then the same for a stroke on the second.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceStrokeLocalTest, "PCGPlugins.CSRoadNet.City.TerraceStrokeLocal",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceStrokeLocalTest::RunTest(const FString& Parameters)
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
	Network->Lots.BaseSide = 650.0f; // the default base box (a square about the roads) only as wide as these roads need
	Network->bBuildGround = true;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->Lots.Vacancy = 1.0f;
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!TestNotNull(TEXT("road"), Road)) return false;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = TEXT("Medium Road");
	Road->Spline->SetSplinePoints({ FVector(0.0, 0.0, 0.0), FVector(50000.0, 0.0, 0.0) }, ESplineCoordinateSpace::World);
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
	// Two terraces by the road, 400 m apart, each across a border of the 64 m tiles (x = 64 m, x = 448 m).
	Field->SetTerraceInBox(FVector2D(3000.0, 1500.0), FVector2D(9000.0, 4500.0), 150.0f);
	Field->SetTerraceInBox(FVector2D(43000.0, 1500.0), FVector2D(46000.0, 4500.0), 225.0f);
	Build();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const int32 Tiles = Network->NumGroundTiles;
	if (!TestTrue(FString::Printf(TEXT("built: ground tiles along the road (%d)"), Tiles), Tiles > 10)) return false;
	const double TileCm = double(Network->GroundTileSizeInUse) * 100.0;
	const int32 Cells = Field->TerraceTileCells();
	TestEqual(TEXT("built: the terrace tiles are the ground's"), double(Cells) * TerraceCellCm, TileCm);

	// A stroke on one of them: what changed against what was, by tile.
	auto Stroke = [&](const FString& What, const FVector2D& From, const FVector2D& To)
	{
		Build();
		const TMap<FIntPoint, FTerraceTile> Before = CSCityTerraceWiringTests_Tiles(*Field);
		const TMap<FIntPoint, uint64> Hashes = Network->GroundHashesForTest();
		const uint32 Since = Field->TerraceOutlineRevision();
		Field->BrushChannel = ECSCityFieldChannel::Terrace;
		Field->BrushRadius = 3.0f;
		Field->BrushTerraceLevels = 1;
		Field->BeginTerraceStroke(FVector(From, 0.0));
		for (int32 Step = 0; Step <= 4; Step++) Field->PaintDab(FMath::Lerp(From, To, Step / 4.0));
		Field->EndPaintStroke();
		Build();
		FBox2D Touched(ForceInit);
		Touched += From;
		Touched += To;
		Touched = Touched.ExpandBy(300.0);
		// The terrace tiles: none changed past the ring round those it touched.
		const TArray<FIntPoint> Reached = CSCityTerraceWiringTests_TilesOf(Touched, Cells);
		const TMap<FIntPoint, FTerraceTile> After = CSCityTerraceWiringTests_Tiles(*Field);
		TSet<FIntPoint> Keys;
		for (const TPair<FIntPoint, FTerraceTile>& Pair : Before) Keys.Add(Pair.Key);
		for (const TPair<FIntPoint, FTerraceTile>& Pair : After) Keys.Add(Pair.Key);
		int32 FarChanged = 0;
		int32 Changed = 0;
		for (const FIntPoint& Key : Keys)
		{
			const FTerraceTile* A = Before.Find(Key);
			const FTerraceTile* B = After.Find(Key);
			if (A && B && A->Same(*B)) continue;
			Changed++;
			if (CSCityTerraceWiringTests_Far({ Key }, Reached, 1) == 0) continue;
			if (FarChanged++ < 4) AddError(FString::Printf(TEXT("%s: terrace tile (%d, %d) changed, past the ring round those the stroke touched"), *What, Key.X, Key.Y));
		}
		TestEqual(What + TEXT(": no terrace tile's outlines changed past the ring round those it touched"), FarChanged, 0);
		TestTrue(FString::Printf(TEXT("%s: some changed (%d)"), *What, Changed), Changed > 0);
		TArray<FIntPoint> Logged;
		int32 LogCells = 0;
		if (TestTrue(What + TEXT(": the log says which tiles"), Field->TerraceTilesChangedSince(Since, Logged, LogCells)))
		{
			TestEqual(FString::Printf(TEXT("%s: tiles logged past two tiles from those it touched (of %d)"), *What, Logged.Num()), CSCityTerraceWiringTests_Far(Logged, Reached, 2), 0);
		}
		// The ground: no tile written past the ring round those it touched; fewer looked at than there are.
		const FIntPoint Low(FMath::FloorToInt32(Touched.Min.X / TileCm), FMath::FloorToInt32(Touched.Min.Y / TileCm));
		const FIntPoint High(FMath::FloorToInt32(Touched.Max.X / TileCm), FMath::FloorToInt32(Touched.Max.Y / TileCm));
		int32 Written = 0;
		int32 FarWritten = 0;
		for (const TPair<FIntPoint, uint64>& Pair : Network->GroundHashesForTest())
		{
			const uint64* Was = Hashes.Find(Pair.Key);
			if (Was && *Was == Pair.Value) continue;
			Written++;
			if (Pair.Key.X >= Low.X - 1 && Pair.Key.X <= High.X + 1 && Pair.Key.Y >= Low.Y - 1 && Pair.Key.Y <= High.Y + 1) continue;
			if (FarWritten++ < 4) AddError(FString::Printf(TEXT("%s: ground tile (%d, %d) written, past the ring round those it touched ((%d, %d) to (%d, %d))"), *What, Pair.Key.X, Pair.Key.Y, Low.X, Low.Y, High.X, High.Y));
		}
		TestEqual(What + TEXT(": no ground tile written past the ring round those it touched"), FarWritten, 0);
		TestTrue(FString::Printf(TEXT("%s: ground written there (%d)"), *What, Written), Written > 0);
		TestEqual(What + TEXT(": nothing written that the GPU did not list"), Network->GroundWrittenUnlistedForTest(), 0);
		AddInfo(FString::Printf(TEXT("%s: %d terrace tiles changed, %d logged; %d of %d ground tiles looked at, %d written"), *What, Changed, Logged.Num(), Network->GroundTilesLookedAtForTest(), Network->NumGroundTiles, Written));
		TestTrue(FString::Printf(TEXT("%s: fewer ground tiles looked at than there are (%d of %d)"), *What, Network->GroundTilesLookedAtForTest(), Network->NumGroundTiles), Network->GroundTilesLookedAtForTest() < Network->NumGroundTiles);
		// Looking at every tile finds nothing more.
		const TMap<FIntPoint, uint64> Seen = Network->GroundHashesForTest();
		Network->ForgetGroundFieldPartsForTest();
		Build();
		TestEqual(What + TEXT(": every tile looked at, nothing more written"), Network->GroundTilesRebuilt, 0);
		int32 Differ = 0;
		for (const TPair<FIntPoint, uint64>& Pair : Network->GroundHashesForTest()) Differ += Seen.FindRef(Pair.Key) == Pair.Value ? 0 : 1;
		TestEqual(What + TEXT(": every tile looked at, the same tile for tile"), Differ, 0);
		return Reached;
	};
	const TArray<FIntPoint> First = Stroke(TEXT("near"), FVector2D(4000.0, 3000.0), FVector2D(6000.0, 3000.0));
	const TArray<FIntPoint> Second = Stroke(TEXT("far"), FVector2D(43800.0, 3000.0), FVector2D(45200.0, 3000.0));
	TestEqual(TEXT("the two strokes' tiles far apart"), CSCityTerraceWiringTests_Far(Second, First, 3), Second.Num());
	return true;
}

// The terraces' last two writes on the CPU now on the GPU (CityEditGpu B4, wave 4 W; CSCityFieldBrush.usf): SetTerraceInPolygon sets the cells
// whose middles are inside, as its CPU loop did in doubles (a cell whose middle is within a float's rounding of a side may come out the other
// way: only those may differ); FillEmptyTerraceCells sets a cell given a level only where it has none, keeps what is painted and what it was
// given none for, and says how many it was given. Both undoable; the copy on the GPU is TerraceAt's after each.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFieldPolygonFillGpuTest, "PCGPlugins.CSRoadNet.City.FieldPolygonFillGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFieldPolygonFillGpuTest::RunTest(const FString& Parameters)
{
	// Wave 5 X: with the GPU's terrace outlines (CSCity.TerraceTilesGpu), the fill's stripes of five levels a cell wide are past what a GPU thread
	// may work out (CSCityTerraceTilesGpu.h's WorkCapOf; they hung the GPU on 11-20): the run that works their tiles out stops at the cap, is
	// dropped with this error, and the CPU works them out (the reads below check the squared cells either way).
	if (ACSCityFieldActor::TerraceOutlinesOnGpu()) AddExpectedError(TEXT("went past its work cap"), EAutomationExpectedErrorFlags::Contains, 0);
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	const FIntPoint First(-140, -60);
	const FIntPoint Size(400, 300);
	auto Read = [&]()
	{
		TArray<int16> Out;
		Out.SetNumUninitialized(Size.X * Size.Y);
		for (int32 Y = 0; Y < Size.Y; Y++) for (int32 X = 0; X < Size.X; X++) Out[Y * Size.X + X] = Field->TerraceCell(First.X + X, First.Y + Y);
		return Out;
	};

	// A polygon: a rectangle turned 30 degrees across pages, a concave one, a triangle over a painted box.
	Field->SetTerraceInBox(FVector2D(1000.0, 1000.0), FVector2D(4000.0, 3000.0), 75.0f);
	struct FPolygon
	{
		const TCHAR* Name;
		TArray<FVector2D> Points;
		float Top;
	};
	TArray<FPolygon> Polygons;
	{
		FPolygon& Turned = Polygons.AddDefaulted_GetRef();
		Turned.Name = TEXT("turned");
		Turned.Top = 225.0f;
		for (const FVector2D& Corner : { FVector2D(-2511.3, -1203.7), FVector2D(2511.3, -1203.7), FVector2D(2511.3, 1203.7), FVector2D(-2511.3, 1203.7) }) Turned.Points.Add(FVector2D(6017.0, 3021.0) + Corner.GetRotated(30.0));
		FPolygon& Concave = Polygons.AddDefaulted_GetRef();
		Concave.Name = TEXT("concave");
		Concave.Top = -150.0f;
		Concave.Points = { FVector2D(-6913.0, -2117.0), FVector2D(-1027.0, -2988.0), FVector2D(-3093.0, 1013.0), FVector2D(-4001.0, -1033.0), FVector2D(-6107.0, 2911.0) };
		FPolygon& Triangle = Polygons.AddDefaulted_GetRef();
		Triangle.Name = TEXT("triangle over a box");
		Triangle.Top = 300.0f;
		Triangle.Points = { FVector2D(2003.0, 1507.0), FVector2D(9011.0, 2513.0), FVector2D(3007.0, 7019.0) };
	}
	for (const FPolygon& Polygon : Polygons)
	{
		TArray<int16> Want = Read();
		const int16 Level = int16(FMath::RoundToInt32(Polygon.Top / 75.0f));
		TArray<bool> NearSide;
		NearSide.Init(false, Want.Num());
		for (int32 Y = 0; Y < Size.Y; Y++)
		{
			for (int32 X = 0; X < Size.X; X++)
			{
				double Nearest = 0.0;
				if (CSCityTerraceWiringTests_Inside(Polygon.Points, First.X + X, First.Y + Y, Nearest)) Want[Y * Size.X + X] = Level;
				// A float's rounding of a few hundred cells, with room (cm).
				NearSide[Y * Size.X + X] = Nearest < 0.05;
			}
		}
		{
			FScopedTransaction Transaction(NSLOCTEXT("CSCityTerraceWiringTests", "Polygon", "Set Terrace In Polygon"));
			Field->SetTerraceInPolygon(Polygon.Points, Polygon.Top);
		}
		TestTrue(FString::Printf(TEXT("%s: on its way from the GPU"), Polygon.Name), Field->IsReadbackPending());
		const TArray<int16> Got = Read();
		int32 Differ = 0;
		int32 OnSide = 0;
		for (int32 I = 0; I < Want.Num(); I++)
		{
			if (Want[I] == Got[I]) continue;
			if (NearSide[I])
			{
				OnSide++;
				continue;
			}
			if (Differ++ < 4) AddError(FString::Printf(TEXT("%s: cell (%d, %d) is %d, the CPU's loop made %d"), Polygon.Name, First.X + I % Size.X, First.Y + I / Size.X, Got[I], Want[I]));
		}
		TestEqual(FString::Printf(TEXT("%s: the CPU's loop's cells, but for a float's rounding on a side"), Polygon.Name), Differ, 0);
		if (OnSide > 0) AddInfo(FString::Printf(TEXT("%s: %d cells within a float's rounding of a side came out the other way"), Polygon.Name, OnSide));
		TestEqual(FString::Printf(TEXT("%s: the copy on the GPU is TerraceAt's"), Polygon.Name), CSCityTerraceWiringTests_CopyWrong(*this, *Field, Polygon.Name), 0);
	}
	// The last undone and done again.
	{
		const TArray<int16> Done = Read();
		if (TestTrue(TEXT("polygon undo: undone"), GEditor->UndoTransaction()))
		{
			const TArray<int16> Undone = Read();
			int32 Back = 0;
			for (int32 I = 0; I < Done.Num(); I++) Back += Undone[I] != Done[I] ? 1 : 0;
			TestTrue(FString::Printf(TEXT("polygon undo: its cells taken back (%d)"), Back), Back > 0);
			TestEqual(TEXT("polygon undo: the copy on the GPU is TerraceAt's"), CSCityTerraceWiringTests_CopyWrong(*this, *Field, TEXT("polygon undo")), 0);
		}
		if (TestTrue(TEXT("polygon redo: done again"), GEditor->RedoTransaction())) TestTrue(TEXT("polygon redo: its cells again"), Read() == Done);
	}

	// The fill: a level for most cells of a box over painted and unpainted cells, none for the rest.
	{
		const FIntPoint FillFirst(-100, -40);
		const FIntPoint FillSize(260, 200);
		TArray<int16> Levels;
		Levels.Init(TerraceNone, FillSize.X * FillSize.Y);
		int32 Given = 0;
		for (int32 Y = 0; Y < FillSize.Y; Y++)
		{
			for (int32 X = 0; X < FillSize.X; X++)
			{
				if ((X * 7 + Y * 3) % 5 == 0) continue;
				Levels[Y * FillSize.X + X] = int16((X + Y) % 5 - 2);
				Given++;
			}
		}
		TArray<int16> Want = Read();
		for (int32 Y = 0; Y < FillSize.Y; Y++)
		{
			for (int32 X = 0; X < FillSize.X; X++)
			{
				const FIntPoint At = FillFirst + FIntPoint(X, Y) - First;
				if (At.X < 0 || At.Y < 0 || At.X >= Size.X || At.Y >= Size.Y) continue;
				int16& Cell = Want[At.Y * Size.X + At.X];
				if (Cell == TerraceNone) Cell = Levels[Y * FillSize.X + X];
			}
		}
		const uint32 Changes = Field->ChangesForTest();
		int32 Set = 0;
		{
			FScopedTransaction Transaction(NSLOCTEXT("CSCityTerraceWiringTests", "Fill", "Fill Ground Height Map"));
			Set = Field->FillEmptyTerraceCells(FillFirst, FillSize, Levels);
		}
		TestEqual(TEXT("fill: how many it was given a level for"), Set, Given);
		TestEqual(TEXT("fill: told once"), int32(Field->ChangesForTest() - Changes), 1);
		const TArray<int16> Got = Read();
		int32 Differ = 0;
		for (int32 I = 0; I < Want.Num(); I++)
		{
			if (Want[I] == Got[I]) continue;
			if (Differ++ < 4) AddError(FString::Printf(TEXT("fill: cell (%d, %d) is %d, its CPU loop made %d"), First.X + I % Size.X, First.Y + I / Size.X, Got[I], Want[I]));
		}
		TestEqual(TEXT("fill: the empty cells given a level have it, the rest as they were"), Differ, 0);
		TestEqual(TEXT("fill: the copy on the GPU is TerraceAt's"), CSCityTerraceWiringTests_CopyWrong(*this, *Field, TEXT("fill")), 0);
		if (TestTrue(TEXT("fill undo: undone"), GEditor->UndoTransaction()))
		{
			const TArray<int16> Undone = Read();
			int32 Kept = 0;
			for (int32 I = 0; I < Undone.Num(); I++) Kept += Undone[I] != Got[I] ? 1 : 0;
			TestTrue(TEXT("fill undo: its cells taken back"), Kept > 0);
		}
		// Nothing given: nothing written, nothing told.
		TArray<int16> None;
		None.Init(TerraceNone, 16);
		const uint32 Quiet = Field->ChangesForTest();
		TestEqual(TEXT("fill of nothing: none set"), Field->FillEmptyTerraceCells(FIntPoint(0, 0), FIntPoint(4, 4), None), 0);
		TestEqual(TEXT("fill of nothing: nothing told"), Field->ChangesForTest(), Quiet);
	}
	return true;
}

#endif
