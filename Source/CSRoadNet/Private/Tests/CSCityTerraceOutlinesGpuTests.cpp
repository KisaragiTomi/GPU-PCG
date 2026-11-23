#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Containers/Ticker.h"
#include "CSCityFieldActor.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceGpuTestUtils.h"
#include "CSCityTerraceTiles.h"
#include "CSRoadNetworkActor.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/ScopeExit.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"

// CityEditGpu B4, the GPU version wired in (wave 5 X; CSCityFieldActor.h, CSCityTerraceTilesGpu.h). The field: a box, a triangle whose point
// squaring cuts, a wedge whose straight sides cross two tiles' borders, then two strokes, on tiles of 72 cells (a network's 36 m ground). Its
// cells are painted so that the GPU's rules and the CPU's agree on every one (corners on cells' corners, sides' slopes powers of two, discs
// centred on cells' corners with radii of whole cells), and the offline check (Saved/CityEditGpu_Wave5/X/OfflineCheck, TT_OUTLINES=1) found
// no exact tie in them, squared or not, before and after each stroke.

namespace
{
using namespace CSCity;

// The field's tiles, as kept, against every tile worked out anew the GPU's way (bit for bit), the CPU's per tile (chain for chain within 0.5 cm,
// the same cells moved), and their crossings paired bit for bit: how many differ.
int32 CSCityTerraceOutlinesGpuTests_Check(FAutomationTestBase& Test, const FString& What, const ACSCityFieldActor& Field)
{
	Field.TerraceChains();
	const FTerraceTileCache* Kept = Field.TerraceTilesForTest();
	if (!Kept)
	{
		Test.AddError(What + TEXT(": the field has worked out no terrace tiles"));
		return 1;
	}
	int32 Differ = 0;
	const TMap<FIntPoint, int16> Cells = CSCityTerraceGpuTestUtils::PaintedCells(Field);
	// The GPU's anew: one run of every tile.
	FTerraceTileCache Anew(Kept->GetTileCells());
	FString Error;
	if (!CSCityTerraceGpuTestUtils::WorkOutAnew(Cells, Anew, Error))
	{
		Test.AddError(FString::Printf(TEXT("%s: every tile worked out anew on the GPU: %s"), *What, *Error));
		return 1;
	}
	TSet<FIntPoint> Keys;
	Keys.Append(Kept->Keys());
	Keys.Append(Anew.Keys());
	for (const FIntPoint& Key : Keys)
	{
		const FTerraceTile* A = Kept->Find(Key);
		const FTerraceTile* B = Anew.Find(Key);
		if (A && B && A->Same(*B)) continue;
		if (Differ++ < 4) Test.AddError(FString::Printf(TEXT("%s: terrace tile (%d, %d) kept with %d stretches and %d cells moved, the GPU's anew %d and %d, not bit for bit the same"), *What, Key.X, Key.Y,
			A ? A->Chains.Num() : 0, A ? A->Moved.Num() : 0, B ? B->Chains.Num() : 0, B ? B->Moved.Num() : 0));
	}
	// The CPU's per tile, of the same cells.
	double Worst = 0.0;
	const FTerraceVectorSettings Settings = CSCityTerraceGpuTestUtils::FieldSettings();
	for (const FIntPoint& Key : Keys)
	{
		const FTerraceTile Cpu = VectorizeTerraceTile([&Cells](int32 X, int32 Y) { return CSCityTerraceGpuTestUtils::CellOf(Cells, X, Y); }, Key, Kept->GetTileCells(), Settings);
		const FTerraceTile* Gpu = Kept->Find(Key);
		const FString Difference = CSCityTerraceGpuTestUtils::TileDifference(Gpu ? *Gpu : FTerraceTile(), Cpu, Worst);
		if (Difference.IsEmpty()) continue;
		if (Differ++ < 4) Test.AddError(FString::Printf(TEXT("%s: terrace tile (%d, %d), the field's (the GPU's) against the CPU's: %s"), *What, Key.X, Key.Y, *Difference));
	}
	// A crossing's two ends, the very same point.
	int32 Checked = 0;
	FVector2D First = FVector2D::ZeroVector;
	const int32 Unpaired = CSCityTerraceGpuTestUtils::UnpairedCrossings(*Kept, Checked, First);
	if (Unpaired > 0) Test.AddError(FString::Printf(TEXT("%s: %d of %d crossings have no other end at the very same point, the first at (%.6f, %.6f)"), *What, Unpaired, Checked, First.X, First.Y));
	Differ += Unpaired;
	// TerraceChains: the kept tiles' outlines, the tiles row by row.
	const TArray<FTerraceChain> All = Kept->AllChains();
	const TArray<FTerraceChain>& Chains = Field.TerraceChains();
	bool bSame = All.Num() == Chains.Num();
	for (int32 I = 0; I < All.Num() && bSame; I++) bSame = All[I].Points == Chains[I].Points && All[I].Left == Chains[I].Left && All[I].Right == Chains[I].Right && All[I].bClosed == Chains[I].bClosed;
	if (!bSame)
	{
		Test.AddError(FString::Printf(TEXT("%s: TerraceChains has %d stretches, the kept tiles %d, not the same"), *What, Chains.Num(), All.Num()));
		Differ++;
	}
	Test.AddInfo(FString::Printf(TEXT("%s: %d terrace tiles, %d stretches, %d crossings paired; the farthest point from the CPU's %.4f cm"), *What, Kept->Keys().Num(), Chains.Num(), Checked, Worst));
	return Differ;
}
}

// With CSCity.TerraceTilesGpu on: a new cache is the GPU's (no tile worked out on the CPU); a stroke's outlines are started at its end and land
// with its cells (IsReadbackPending till then), and the frames after it (the map takes them in the field's ticker) and a reader after those work
// no tile out on the CPU and wait for nothing, taking them once; a reader right after a stroke
// waits for the GPU's, never works them out on the CPU; after each, the tiles are every tile worked out anew on the GPU, bit for bit, and the CPU's
// per tile within 0.5 cm, each crossing's two ends one point. With it off: the CPU's, bit for bit as every tile worked out anew there; on again,
// the GPU's again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceOutlinesGpuTest, "PCGPlugins.CSRoadNet.City.TerraceOutlinesGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceOutlinesGpuTest::RunTest(const FString& Parameters)
{
	IConsoleVariable* GpuOutlines = IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.TerraceTilesGpu"));
	if (!TestNotNull(TEXT("CSCity.TerraceTilesGpu"), GpuOutlines)) return false;
	const int32 Was = GpuOutlines->GetInt();
	ON_SCOPE_EXIT { GpuOutlines->Set(Was, ECVF_SetByCode); };
	GpuOutlines->Set(1, ECVF_SetByCode);
	if (!TestTrue(TEXT("the GPU works the outlines out"), ACSCityFieldActor::TerraceOutlinesOnGpu())) return false;

	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	// A network that writes ground, for the tiles' size only (never built here).
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bBatchBuildings = true;
	Network->bBuildGround = true;
	Network->GroundTileSize = 36.0f;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Field->BrushChannel = ECSCityFieldChannel::Terrace;
	TestEqual(TEXT("the tiles' size: the network's ground tiles' (36 m)"), Field->TerraceTileCells(), 72);

	// A box two levels up, a triangle four up whose 28 degree point squaring cuts, a wedge one up whose sides cross the borders x = 108 m and
	// y = 36 m. A new cache: the GPU's, none on the CPU.
	Field->SetTerraceInBox(FVector2D(1000.0, 1000.0), FVector2D(5000.0, 3000.0), 150.0f);
	Field->SetTerraceInPolygon({ FVector2D(6000.0, 6000.0), FVector2D(9200.0, 5200.0), FVector2D(9200.0, 6800.0) }, 300.0f);
	Field->SetTerraceInPolygon({ FVector2D(10000.0, 1000.0), FVector2D(13200.0, 2600.0), FVector2D(10000.0, 4200.0) }, 75.0f);
	{
		const int32 Cpu = TerraceTilesWorkedOnCpu();
		Field->TerraceChains();
		TestEqual(TEXT("a new cache: no tile worked out on the CPU"), TerraceTilesWorkedOnCpu() - Cpu, 0);
	}
	TestEqual(TEXT("painted: the GPU's tiles"), CSCityTerraceOutlinesGpuTests_Check(*this, TEXT("painted"), *Field), 0);

	// A stroke one level up from the box, across its top side and the border x = 36 m, as the brush paints one.
	Field->BrushRadius = 3.0f;
	Field->BrushTerraceLevels = 1;
	Field->BeginTerraceStroke(FVector(2000.0, 2000.0, 0.0));
	for (int32 K = 0; K <= 10; K++) Field->PaintDab(FVector2D(2000.0 + 400.0 * K, 2000.0 + 200.0 * K));
	const uint32 Revision = Field->TerraceOutlineRevision();
	const int32 CpuBefore = TerraceTilesWorkedOnCpu();
	Field->EndPaintStroke();
	TestTrue(TEXT("stroke: its outlines on their way with its cells"), Field->IsReadbackPending());
	// The frames after it as the editor runs them, nothing but the tickers (the render thread flushed between them, as a frame would have it):
	// the field's lands its cells, the writes' its outlines, and the map drawn again once they are back takes them (MapSets: it drew the lines
	// from before them meanwhile). Wave 5 X: so the frame they are taken in is the map's, in the field's ticker (the test took it for the reader's
	// below and failed: "nothing worked out before they are taken", 2 for 1); the reader after the frames takes them only where the map has not.
	// The frame they are taken in waits for nothing and works no tile out on the CPU; neither does any frame after the stroke (flushes in the
	// ticks before that frame told apart, in case another ticker waits); they are taken once.
	{
		int32 Flushes = 0;
		bool bCounting = false;
		const FDelegateHandle Counting = FCoreRenderDelegates::OnFlushRenderingCommandsStart.AddLambda([&Flushes, &bCounting]() { Flushes += bCounting ? 1 : 0; });
		int32 TakeFlushes = 0;
		int32 OtherFlushes = 0;
		double TakeMs = 0.0;
		bool bTakenInTicks = false;
		for (int32 Round = 0; Round < 500 && Field->IsReadbackPending(); Round++)
		{
			const uint32 Before = Field->TerraceOutlineRevision();
			const int32 FlushesBefore = Flushes;
			bCounting = true;
			const double Start = FPlatformTime::Seconds();
			FTSTicker::GetCoreTicker().Tick(0.0f);
			const double Ms = (FPlatformTime::Seconds() - Start) * 1000.0;
			bCounting = false;
			if (Field->TerraceOutlineRevision() != Before)
			{
				bTakenInTicks = true;
				TakeFlushes += Flushes - FlushesBefore;
				TakeMs = Ms;
			}
			else OtherFlushes += Flushes - FlushesBefore;
			FlushRenderingCommands();
			FPlatformProcess::Sleep(0.001f);
		}
		TestFalse(TEXT("stroke: its cells and outlines landed by the tickers"), Field->IsReadbackPending());
		const int32 FlushesBefore = Flushes;
		bCounting = true;
		const double Start = FPlatformTime::Seconds();
		Field->TerraceChains();
		const double ReaderMs = (FPlatformTime::Seconds() - Start) * 1000.0;
		bCounting = false;
		FCoreRenderDelegates::OnFlushRenderingCommandsStart.Remove(Counting);
		const int32 ReaderFlushes = Flushes - FlushesBefore;
		TestEqual(TEXT("stroke: no tile worked out on the CPU, in the frames after it or where its outlines are taken"), TerraceTilesWorkedOnCpu() - CpuBefore, 0);
		TestEqual(FString::Printf(TEXT("stroke: the frame its outlines are taken in (%s) waits for nothing"), bTakenInTicks ? TEXT("the map's, in a tick") : TEXT("the reader's")), TakeFlushes + ReaderFlushes, 0);
		TestEqual(TEXT("stroke: the frames before that wait for nothing"), OtherFlushes, 0);
		TestEqual(TEXT("stroke: worked out once"), int32(Field->TerraceOutlineRevision()), int32(Revision) + 1);
		AddInfo(FString::Printf(TEXT("stroke: its outlines taken %s in %.2f ms; the reader after the ticks %.2f ms"), bTakenInTicks ? TEXT("in a tick (the map's)") : TEXT("by the reader"), bTakenInTicks ? TakeMs : ReaderMs, ReaderMs));
		TArray<FIntPoint> Logged;
		int32 LogCells = 0;
		if (TestTrue(TEXT("stroke: the log says which tiles"), Field->TerraceTilesChangedSince(Revision, Logged, LogCells)))
		{
			// Its dabs reach x 17 to 63 m, y 17 to 43 m: tiles (0, 0) to (1, 1); the ring round them, and the tiles across their crossings.
			int32 Far = 0;
			for (const FIntPoint& Tile : Logged) Far += Tile.X >= -2 && Tile.X <= 3 && Tile.Y >= -2 && Tile.Y <= 3 ? 0 : 1;
			TestEqual(FString::Printf(TEXT("stroke: tiles logged past two tiles from those it touched (of %d)"), Logged.Num()), Far, 0);
			TestTrue(FString::Printf(TEXT("stroke: some logged (%d)"), Logged.Num()), Logged.Num() > 0);
		}
	}
	TestEqual(TEXT("stroke: the GPU's tiles"), CSCityTerraceOutlinesGpuTests_Check(*this, TEXT("stroke"), *Field), 0);
	// The map's lines are the outlines'.
	{
		const TArray<ACSCityFieldActor::FMapLine> Drawn = Field->MapLinesForTest();
		const TArray<ACSCityFieldActor::FMapLine> Made = Field->BuildMapLines();
		bool bSame = Drawn.Num() == Made.Num() && Drawn.Num() > 0;
		for (int32 I = 0; I < Drawn.Num() && bSame; I++) bSame = Drawn[I].A.Equals(Made[I].A, 0.01) && Drawn[I].B.Equals(Made[I].B, 0.01);
		TestTrue(FString::Printf(TEXT("stroke: the map draws the outlines' lines (%d, %d)"), Drawn.Num(), Made.Num()), bSame);
	}

	// A second stroke, across the triangle and the border x = 72 m, read at once: the reader waits for the GPU's outlines, the CPU works none out.
	Field->BrushRadius = 2.5f;
	Field->BrushTerraceLevels = 1;
	Field->BeginTerraceStroke(FVector(7000.0, 4500.0, 0.0));
	for (int32 K = 0; K <= 6; K++) Field->PaintDab(FVector2D(7000.0 + 300.0 * K, 4500.0 + 300.0 * K));
	Field->EndPaintStroke();
	{
		const int32 Cpu = TerraceTilesWorkedOnCpu();
		float Top = 0.0f;
		TestTrue(TEXT("read at once: the stroke's terrace"), Field->TerraceAt(FVector2D(7900.0, 5400.0), Top) && FMath::IsNearlyEqual(Top, 75.0f));
		TestEqual(TEXT("read at once: the GPU's outlines waited for, none worked out on the CPU"), TerraceTilesWorkedOnCpu() - Cpu, 0);
		TestFalse(TEXT("read at once: nothing left on its way"), Field->IsReadbackPending());
	}
	TestEqual(TEXT("read at once: the GPU's tiles"), CSCityTerraceOutlinesGpuTests_Check(*this, TEXT("read at once"), *Field), 0);

	// Wave 5 X: a road network's tick asks IsReadbackPending(World) and waits while it says so (its RunUpdate): asking alone, frame after frame
	// with no ticker run, must land a box's outlines once they are back (Tiles.PreviewOnlyForRoads ticks the network alone, and before
	// LandOutlines its builds and preview waited for good). Then they are the GPU's, taken with no tile worked out on the CPU.
	{
		Field->SetTerraceInBox(FVector2D(15000.0, 1000.0), FVector2D(17000.0, 2500.0), 225.0f);
		const int32 Cpu = TerraceTilesWorkedOnCpu();
		int32 Asked = 0;
		while (Asked < 1000 && ACSCityFieldActor::IsReadbackPending(World))
		{
			Asked++;
			FlushRenderingCommands();
			FPlatformProcess::Sleep(0.001f);
		}
		TestFalse(FString::Printf(TEXT("asked alone: the box's cells and outlines landed with no ticker (%d asks)"), Asked), ACSCityFieldActor::IsReadbackPending(World));
		Field->TerraceChains();
		TestEqual(TEXT("asked alone: no tile worked out on the CPU"), TerraceTilesWorkedOnCpu() - Cpu, 0);
		AddInfo(FString::Printf(TEXT("asked alone: landed after %d asks"), Asked));
	}
	TestEqual(TEXT("asked alone: the GPU's tiles"), CSCityTerraceOutlinesGpuTests_Check(*this, TEXT("asked alone"), *Field), 0);

	// The CPU's behind the CVar: the cache made anew there, bit for bit every tile worked out anew there; on again, the GPU's again.
	{
		GpuOutlines->Set(0, ECVF_SetByCode);
		TestFalse(TEXT("CPU's: the GPU off"), ACSCityFieldActor::TerraceOutlinesOnGpu());
		const int32 Cpu = TerraceTilesWorkedOnCpu();
		Field->TerraceChains();
		TestTrue(TEXT("CPU's: worked out on the CPU"), TerraceTilesWorkedOnCpu() > Cpu);
		const FTerraceTileCache* Kept = Field->TerraceTilesForTest();
		FTerraceTileCache Anew(Kept ? Kept->GetTileCells() : 72);
		FString Error;
		const bool bAnew = Kept && CSCityTerraceGpuTestUtils::WorkOutAnew(CSCityTerraceGpuTestUtils::PaintedCells(*Field), Anew, Error);
		if (TestNotNull(TEXT("CPU's: the tiles"), Kept) && TestTrue(FString::Printf(TEXT("CPU's: every tile worked out anew on the CPU (%s)"), Error.IsEmpty() ? TEXT("done") : *Error), bAnew))
		{
			TSet<FIntPoint> Keys;
			Keys.Append(Kept->Keys());
			Keys.Append(Anew.Keys());
			int32 Differ = 0;
			for (const FIntPoint& Key : Keys) Differ += Kept->Find(Key) && Anew.Find(Key) && Kept->Find(Key)->Same(*Anew.Find(Key)) ? 0 : 1;
			TestEqual(TEXT("CPU's: every tile as worked out anew on the CPU, bit for bit"), Differ, 0);
		}
		GpuOutlines->Set(1, ECVF_SetByCode);
		const int32 CpuOn = TerraceTilesWorkedOnCpu();
		Field->TerraceChains();
		TestEqual(TEXT("on again: no tile worked out on the CPU"), TerraceTilesWorkedOnCpu() - CpuOn, 0);
		TestEqual(TEXT("on again: the GPU's tiles"), CSCityTerraceOutlinesGpuTests_Check(*this, TEXT("on again"), *Field), 0);
	}
	return true;
}

namespace
{
// A field of whole-number rules (the offline check's search, TT_SEARCH): level 1 where y q < p x + r, r = 700 q - 720 p + d, its slanted side
// crossing the tiles' border x = 720 cells near y = 700; a level 2 block x J .. J + 15, y 640 .. 711, whose junction with it leaves the
// crossing's window short of 16 steps. Cells x 660 .. 799, y 640 .. 779.
struct FCSCityTerraceOutlinesGpuTests_Rule
{
	int32 P;
	int32 Q;
	int32 D;
	int32 J;
};
}

// Crossings whose windows are short of 16 steps (CSCityTerraceTilesGpu.h: worked out in each tile's own frame, the shader before wave 5 X left
// a centroid each tile rounded its own way, and in the offline check every field here came out with a crossing's two ends a float's ulp apart):
// with the GPU's outlines every crossing's two ends are one point, bit for bit, and the tiles are every tile worked out anew on the GPU; with the
// CPU's too. (On a GPU whose division rounds otherwise than the offline check's, the old shader might have paired some of these: this guards
// the change, it cannot prove the old one wrong there.)
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceCrossingsPairedTest, "PCGPlugins.CSRoadNet.City.TerraceCrossingsPaired",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceCrossingsPairedTest::RunTest(const FString& Parameters)
{
	IConsoleVariable* GpuOutlines = IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.TerraceTilesGpu"));
	if (!TestNotNull(TEXT("CSCity.TerraceTilesGpu"), GpuOutlines)) return false;
	const int32 Was = GpuOutlines->GetInt();
	ON_SCOPE_EXIT { GpuOutlines->Set(Was, ECVF_SetByCode); };
	GpuOutlines->Set(1, ECVF_SetByCode);
	if (!TestTrue(TEXT("the GPU works the outlines out"), ACSCityFieldActor::TerraceOutlinesOnGpu())) return false;

	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bBatchBuildings = true;
	Network->bBuildGround = true;
	Network->GroundTileSize = 36.0f;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	if (!TestEqual(TEXT("the tiles' size: 72 cells, the offline check's"), Field->TerraceTileCells(), 72)) return false;

	// The offline check's search: each of these left two crossings unpaired with the shader before wave 5 X, none with it, and came out as the
	// CPU's per tile with both.
	const FCSCityTerraceOutlinesGpuTests_Rule Rules[] = {
		{ 1, 2, 0, 726 },
		{ 1, 4, 0, 724 },
		{ 2, 3, 0, 726 },
		{ 2, 3, 1, 726 },
		{ 2, 5, 0, 725 },
		{ 2, 5, 3, 725 },
		{ 2, 5, 4, 725 },
	};
	for (int32 I = 0; I < UE_ARRAY_COUNT(Rules); I++)
	{
		const FCSCityTerraceOutlinesGpuTests_Rule& Rule = Rules[I];
		// Each five tiles further up: a whole number of tiles, so that each tile's frame is the offline check's.
		const FIntPoint First(660, 640 + I * 5 * 72);
		const FIntPoint Size(140, 140);
		TArray<int16> Levels;
		Levels.Init(TerraceNone, Size.X * Size.Y);
		const int64 R = 700ll * Rule.Q - 720ll * Rule.P + Rule.D;
		for (int32 Y = 640; Y < 780; Y++) for (int32 X = 660; X < 800; X++) if (int64(Y) * Rule.Q < int64(Rule.P) * X + R) Levels[(Y - 640) * Size.X + (X - 660)] = 1;
		for (int32 Y = 640; Y < 712; Y++) for (int32 X = Rule.J; X < Rule.J + 16; X++) Levels[(Y - 640) * Size.X + (X - 660)] = 2;
		Field->FillEmptyTerraceCells(First, Size, Levels);
	}
	for (const int32 Gpu : { 1, 0 })
	{
		GpuOutlines->Set(Gpu, ECVF_SetByCode);
		const FString What = Gpu ? TEXT("the GPU's") : TEXT("the CPU's");
		Field->TerraceChains();
		const FTerraceTileCache* Kept = Field->TerraceTilesForTest();
		if (!TestNotNull(What + TEXT(": the tiles"), Kept)) return false;
		int32 Checked = 0;
		FVector2D FirstUnpaired = FVector2D::ZeroVector;
		const int32 Unpaired = CSCityTerraceGpuTestUtils::UnpairedCrossings(*Kept, Checked, FirstUnpaired);
		TestTrue(FString::Printf(TEXT("%s: crossings looked at (%d, %d fields)"), *What, Checked, int32(UE_ARRAY_COUNT(Rules))), Checked >= int32(UE_ARRAY_COUNT(Rules)));
		TestEqual(FString::Printf(TEXT("%s: crossings whose two ends are not one point (the first at (%.6f, %.6f))"), *What, FirstUnpaired.X, FirstUnpaired.Y), Unpaired, 0);
		FTerraceTileCache Anew(Kept->GetTileCells());
		FString Error;
		const bool bAnew = CSCityTerraceGpuTestUtils::WorkOutAnew(CSCityTerraceGpuTestUtils::PaintedCells(*Field), Anew, Error);
		if (!TestTrue(FString::Printf(TEXT("%s: every tile worked out anew (%s)"), *What, Error.IsEmpty() ? TEXT("done") : *Error), bAnew)) continue;
		TSet<FIntPoint> Keys;
		Keys.Append(Kept->Keys());
		Keys.Append(Anew.Keys());
		int32 Differ = 0;
		for (const FIntPoint& Key : Keys) Differ += Kept->Find(Key) && Anew.Find(Key) && Kept->Find(Key)->Same(*Anew.Find(Key)) ? 0 : 1;
		TestEqual(What + TEXT(": every tile as worked out anew, bit for bit"), Differ, 0);
	}
	return true;
}

namespace
{
// Level at the cells whose middles are inside a polygon (cm), as SetTerraceInPolygon paints them.
void CSCityTerraceOutlinesGpuTests_Fill(TMap<FIntPoint, int16>& Cells, const TArray<FVector2D>& Points, int16 Level)
{
	const FBox2D Box(Points);
	for (int32 Y = FMath::FloorToInt32(Box.Min.Y / TerraceCellCm); Y <= FMath::FloorToInt32(Box.Max.Y / TerraceCellCm); Y++)
	{
		for (int32 X = FMath::FloorToInt32(Box.Min.X / TerraceCellCm); X <= FMath::FloorToInt32(Box.Max.X / TerraceCellCm); X++)
		{
			const FVector2D P((X + 0.5) * TerraceCellCm, (Y + 0.5) * TerraceCellCm);
			bool bInside = false;
			for (int32 I = 0, J = Points.Num() - 1; I < Points.Num(); J = I++)
			{
				const FVector2D& A = Points[I];
				const FVector2D& B = Points[J];
				if ((A.Y > P.Y) != (B.Y > P.Y) && P.X < (B.X - A.X) * (P.Y - A.Y) / (B.Y - A.Y) + A.X) bInside = !bInside;
			}
			if (bInside) Cells.Add(FIntPoint(X, Y), Level);
		}
	}
}

// One GPU run of the painted tiles and the ring round them, waited for: what landed (bLanded false: nothing did) and how long it took (ms).
FTerraceTilesGpuResult CSCityTerraceOutlinesGpuTests_Run(const TMap<FIntPoint, int16>& Cells, int32 TileCells, bool& bOutLanded, double& OutMs)
{
	TSet<FIntPoint> Painted;
	for (const TPair<FIntPoint, int16>& Pair : Cells) Painted.Add(TerraceTileOf(Pair.Key, TileCells));
	struct FLanded
	{
		bool bLanded = false;
		FTerraceTilesGpuResult Result;
	};
	const TSharedRef<FLanded> Landed = MakeShared<FLanded>();
	const double Start = FPlatformTime::Seconds();
	const TSharedPtr<FTerraceTilesGpuRun> Run = StartTerraceTilesGpu(TerraceTilesGpuPagesOf(Cells), Painted.Array(), TileCells, FTerraceVectorSettings(), [Landed](FTerraceTilesGpuResult&& Result)
	{
		Landed->Result = MoveTemp(Result);
		Landed->bLanded = true;
	});
	if (Run) Run->Wait();
	OutMs = (FPlatformTime::Seconds() - Start) * 1000.0;
	bOutLanded = Landed->bLanded;
	return MoveTemp(Landed->Result);
}
}

// The work cap (CSCityTerraceTilesGpu.h's WorkCapOf, FitWorkCapOf; wave 5 X, after City.FieldPolygonFillGpu's fill hung the GPU): a field past
// it - stripes of five levels a cell wide over a 72-cell tile (the fill's own pattern), whose squaring goes past the cap's 529,472 rounds on
// one thread - comes back flagged FlagWork, not whole, with the error, within 2 s (Windows' default TDR); the largest fields within it - a
// square turned 30 degrees and a sawtooth of 24 teeth across a 504-cell tile, and (wave 6 X6) a checkerboard of 2-cell blocks of five levels
// over a 72-cell tile, past the cap until Merge kept its ends map (~1 million rounds then, 141,665 since; the offline check) - come back
// whole, unflagged. Each run's time is told (the GPU waited for; a first run makes the passes' pipelines beforehand).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceTilesGpuWorkCapTest, "PCGPlugins.CSRoadNet.City.TerraceTilesGpuWorkCap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceTilesGpuWorkCapTest::RunTest(const FString& Parameters)
{
	AddExpectedError(TEXT("went past its work cap"), EAutomationExpectedErrorFlags::Contains, 1);
	bool bLanded = false;
	double Ms = 0.0;
	{
		TMap<FIntPoint, int16> Cells;
		for (int32 Y = 30; Y < 40; Y++) for (int32 X = 30; X < 40; X++) Cells.Add(FIntPoint(X, Y), 1);
		const FTerraceTilesGpuResult Warm = CSCityTerraceOutlinesGpuTests_Run(Cells, 72, bLanded, Ms);
		TestTrue(TEXT("a box first: whole"), bLanded && Warm.bOk);
		AddInfo(FString::Printf(TEXT("a box first (the pipelines made): %.0f ms"), Ms));
	}
	{
		TMap<FIntPoint, int16> Cells;
		for (int32 Y = 0; Y < 72; Y++) for (int32 X = 0; X < 72; X++) Cells.Add(FIntPoint(X, Y), int16((X + Y) % 5 - 2));
		const FTerraceTilesGpuResult Past = CSCityTerraceOutlinesGpuTests_Run(Cells, 72, bLanded, Ms);
		TestTrue(TEXT("past the cap: landed"), bLanded);
		TestFalse(TEXT("past the cap: not whole"), Past.bOk);
		TestTrue(FString::Printf(TEXT("past the cap: flagged FlagWork (flags %u, %d runs)"), Past.Flags, Past.Runs), (Past.Flags & TerraceTilesGpu::FlagWork) != 0u);
		TestTrue(FString::Printf(TEXT("past the cap: back within 2 s (%.0f ms)"), Ms), Ms < 2000.0);
		AddInfo(FString::Printf(TEXT("past the cap (stripes a cell wide, 72 cells, cap %u): %.0f ms, flags %u, %d runs"), TerraceTilesGpu::WorkCapOf(72), Ms, Past.Flags, Past.Runs));
	}
	{
		TMap<FIntPoint, int16> Cells;
		for (int32 Y = 0; Y < 72; Y++) for (int32 X = 0; X < 72; X++) Cells.Add(FIntPoint(X, Y), int16((X / 2 + Y / 2) % 5 - 2));
		const FTerraceTilesGpuResult Board = CSCityTerraceOutlinesGpuTests_Run(Cells, 72, bLanded, Ms);
		TestTrue(FString::Printf(TEXT("a checkerboard of 2-cell blocks over a 72-cell tile: whole within the cap (flags %u, %d runs)"), Board.Flags, Board.Runs), bLanded && Board.bOk);
		AddInfo(FString::Printf(TEXT("a checkerboard of 2-cell blocks, 72 cells (cap %u): %.0f ms, %d runs"), TerraceTilesGpu::WorkCapOf(72), Ms, Board.Runs));
	}
	const int32 S = 504;
	const double Cm = TerraceCellCm;
	const FVector2D Mid(0.5 * S * Cm, 0.5 * S * Cm);
	{
		TMap<FIntPoint, int16> Cells;
		TArray<FVector2D> Square;
		for (int32 I = 0; I < 4; I++) Square.Add(Mid + FVector2D(0.5 * S * Cm, 0.0).GetRotated(30.0 + 90.0 * I));
		CSCityTerraceOutlinesGpuTests_Fill(Cells, Square, 3);
		const FTerraceTilesGpuResult Turned = CSCityTerraceOutlinesGpuTests_Run(Cells, S, bLanded, Ms);
		TestTrue(FString::Printf(TEXT("a square turned 30 degrees across a 504-cell tile: whole (flags %u, %d runs)"), Turned.Flags, Turned.Runs), bLanded && Turned.bOk);
		AddInfo(FString::Printf(TEXT("a square turned 30 degrees across a 504-cell tile (FitSplit cap %u): %.0f ms, %d runs"), TerraceTilesGpu::FitWorkCapOf(S), Ms, Turned.Runs));
	}
	{
		TMap<FIntPoint, int16> Cells;
		TArray<FVector2D> Saw = { FVector2D(0.05 * S * Cm, 0.3 * S * Cm), FVector2D(0.95 * S * Cm, 0.3 * S * Cm) };
		for (int32 T = 24; T >= 0; T--) Saw.Add(FVector2D((0.05 + 0.9 * T / 24.0) * S * Cm, ((T & 1) ? 0.7 : 0.5) * S * Cm));
		CSCityTerraceOutlinesGpuTests_Fill(Cells, Saw, 1);
		const FTerraceTilesGpuResult Sawtooth = CSCityTerraceOutlinesGpuTests_Run(Cells, S, bLanded, Ms);
		TestTrue(FString::Printf(TEXT("a sawtooth across a 504-cell tile: whole (flags %u, %d runs)"), Sawtooth.Flags, Sawtooth.Runs), bLanded && Sawtooth.bOk);
		AddInfo(FString::Printf(TEXT("a sawtooth of 24 teeth across a 504-cell tile: %.0f ms, %d runs"), Ms, Sawtooth.Runs));
	}
	return true;
}

#endif
