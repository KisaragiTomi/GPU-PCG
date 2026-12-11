#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/SplineComponent.h"
#include "Containers/Ticker.h"
#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityGroundKit.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceCut.h"
#include "CSCityTerraceGpu.h"
#include "CSCityTerraceGpuTestUtils.h"
#include "CSCityTerraceTiles.h"
#include "CSCityTerraceTilesGpu.h"
#include "CSMeshWrite.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "Tests/AutomationEditorCommon.h"

#include <random>

// CityEditGpu wave 7 T7 (CSCityTerrace.h's rulings, CSCityTerraceCut.h): terraces cut by roads, the largest piece kept. The CPU's twin on
// shapes whose answer is known cell for cell; the GPU's stage against it, and the tiles worked out from the cut copy against the CPU's from the
// cells as cut; and a road network over a terrace: a road across it, moved so that the pieces swap, taken away, and ending inside it, with
// the GPU's path and the CPU's alike and the ground written again only where the GPU said.
// CityEditGpu C3: the roads that cut are road maps'. A shape's roads are straight synthetic roads (CSRoad::FRoadMapSyntheticRoad) whose corners
// are those of the quads they stand for; the twin reads their records made on the CPU, or the mirror of a map of their own, which the GPU's
// stage reads.

namespace
{
using namespace CSCity;

// A field of terrace cells and the roads over it, straight synthetic roads (world cm; their map's origin the world's).
struct FCSCityTerraceRoadCutTests_Field
{
	TMap<FIntPoint, int16> Cells;
	TArray<CSRoad::FRoadMapSyntheticRoad> Roads;

	// Cells X0 <= x < X1, Y0 <= y < Y1 painted Level (TerraceNone: none).
	void Paint(int32 X0, int32 Y0, int32 X1, int32 Y1, int16 Level)
	{
		for (int32 Y = Y0; Y < Y1; Y++)
		{
			for (int32 X = X0; X < X1; X++)
			{
				if (Level == TerraceNone) Cells.Remove(FIntPoint(X, Y));
				else Cells.Add(FIntPoint(X, Y), Level);
			}
		}
	}

	// A flat strip of road from A to B (world cm), HalfWidth either side, its surface at Z (its corners A and B each HalfWidth to either side);
	// its nodes its own.
	void Road(const FVector2D& A, const FVector2D& B, double HalfWidth, double Z)
	{
		CSRoad::FRoadMapSyntheticRoad& Out = Roads.AddDefaulted_GetRef();
		Out.Key = uint64(Roads.Num());
		Out.StartNode = 1000000 + Out.Key * 2;
		Out.EndNode = Out.StartNode + 1;
		Out.Start = FVector(A, Z);
		Out.End = FVector(B, Z);
		Out.HalfWidth = HalfWidth;
	}

	int16 Painted(int32 X, int32 Y) const
	{
		const int16* Found = Cells.Find(FIntPoint(X, Y));
		return Found ? *Found : TerraceNone;
	}

	TArray<FIntPoint> Pages() const
	{
		TSet<FIntPoint> Out;
		for (const TPair<FIntPoint, int16>& Pair : Cells) Out.Add(FIntPoint(Pair.Key.X >> 7, Pair.Key.Y >> 7));
		return Out.Array();
	}

	// The roads as a run takes them: one network's, their records made on the CPU, each road's slot its index.
	TSharedRef<const FTerraceCutRoads> CutRoads() const
	{
		TArray<TArray<FVector4f>> Records;
		for (const CSRoad::FRoadMapSyntheticRoad& One : Roads) Records.Add(CSRoad::RoadMapSyntheticRecordForTest(One, FVector2D::ZeroVector));
		const TSharedRef<FTerraceCutRoads> Out = MakeShared<FTerraceCutRoads>();
		AddTerraceCutRoadsForTest(*Out, TEXT("A"), FVector2D::ZeroVector, CSRoad::FRoadMapSerial(1) << 32, Records);
		return Out;
	}

	FTerraceMoved Cut(double Step = 75.0) const
	{
		return CutTerracesByRoads([this](int32 X, int32 Y) { return Painted(X, Y); }, Pages(), *CutRoads(), Step);
	}

	// The roads written to a road map of their own (its origin the world's), its mirror caught up (null: it did not catch up).
	TSharedPtr<CSRoad::FRoadMapGpu> Map() const
	{
		const TSharedRef<CSRoad::FRoadMapGpu> Out = MakeShared<CSRoad::FRoadMapGpu>(FVector2D::ZeroVector);
		if (Roads.Num() > 0) Out->WriteSyntheticForTest(Roads);
		if (!Out->CatchUpMirror()) return nullptr;
		return Out;
	}
};

// The switches Set sets, each put back as it was.
struct FCSCityTerraceRoadCutTests_Switches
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

	~FCSCityTerraceRoadCutTests_Switches()
	{
		for (int32 I = Was.Num() - 1; I >= 0; I--) Was[I].Key->Set(Was[I].Value, ECVF_SetByCode);
	}
};

// The cells of a rectangle the cut moved to Level (TerraceNone: none), and how many it left as painted.
void CSCityTerraceRoadCutTests_Expect(FAutomationTestBase& Test, const FString& What, const FTerraceMoved& Moved, int32 X0, int32 Y0, int32 X1, int32 Y1, bool bMoved, int16 Level = 0)
{
	int32 Wrong = 0;
	for (int32 Y = Y0; Y < Y1; Y++)
	{
		for (int32 X = X0; X < X1; X++)
		{
			const int16* Found = Moved.Find(FIntPoint(X, Y));
			const bool bRight = bMoved ? (Found && *Found == Level) : !Found;
			if (bRight) continue;
			if (Wrong++ < 3) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) %s, wanted %s"), *What, X, Y, Found ? *FString::Printf(TEXT("moved to %d"), *Found) : TEXT("as painted"),
				bMoved ? *FString::Printf(TEXT("moved to %d"), Level) : TEXT("as painted")));
		}
	}
	Test.TestEqual(FString::Printf(TEXT("%s: cells (%d..%d, %d..%d) as wanted"), *What, X0, X1 - 1, Y0, Y1 - 1), Wrong, 0);
}

// The base of the CPU's shapes: the ground at level 0 over 400 x 400 cells (pages 0..3 each way), a terrace two steps up (150 cm) over cells
// 100..299 each way.
FCSCityTerraceRoadCutTests_Field CSCityTerraceRoadCutTests_Base()
{
	FCSCityTerraceRoadCutTests_Field Field;
	Field.Paint(0, 0, 400, 400, 0);
	Field.Paint(100, 100, 300, 300, 2);
	return Field;
}

// A road along x through the base, its middle at cell row Row (its 32 rows of cells Row - 16 .. Row + 15), from world x From to To, at Z.
void CSCityTerraceRoadCutTests_Along(FCSCityTerraceRoadCutTests_Field& Field, int32 Row, double From = -1000.0, double To = 25000.0, double Z = 0.0)
{
	Field.Road(FVector2D(From, Row * TerraceCellCm), FVector2D(To, Row * TerraceCellCm), 800.0, Z);
}

// The tiles over a field's pages (Cells wide), row by row.
TArray<FIntPoint> CSCityTerraceRoadCutTests_TilesOver(const TArray<FIntPoint>& Pages, int32 Cells)
{
	TSet<FIntPoint> Over;
	for (const FIntPoint& Page : Pages)
	{
		const FIntPoint Low = TerraceTileOf(Page * TerracePageCells, Cells);
		const FIntPoint High = TerraceTileOf(Page * TerracePageCells + FIntPoint(TerracePageCells - 1, TerracePageCells - 1), Cells);
		for (int32 Y = Low.Y; Y <= High.Y; Y++) for (int32 X = Low.X; X <= High.X; X++) Over.Add(FIntPoint(X, Y));
	}
	TArray<FIntPoint> Out = Over.Array();
	Out.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	return Out;
}

// A run's landing, kept whenever it comes.
struct FCSCityTerraceRoadCutTests_Landed
{
	bool bLanded = false;
	FTerraceTilesGpuResult Result;
};

// The GPU's outlines of Cells as they are painted (no stage), the tiles Tiles, waited for: what landed (false: it did not land).
bool CSCityTerraceRoadCutTests_Plain(const TMap<FIntPoint, int16>& Cells, const TArray<FIntPoint>& Tiles, int32 TileCells, FTerraceTilesGpuResult& Out)
{
	const TSharedRef<FCSCityTerraceRoadCutTests_Landed> Landed = MakeShared<FCSCityTerraceRoadCutTests_Landed>();
	const TSharedPtr<FTerraceTilesGpuRun> Run = StartTerraceTilesGpuExact(TerraceTilesGpuPagesOf(Cells), TerraceTilesGpu::RunTiles(Tiles), TileCells, CSCityTerraceGpuTestUtils::FieldSettings(),
		[Landed](FTerraceTilesGpuResult&& Result)
	{
		Landed->Result = MoveTemp(Result);
		Landed->bLanded = true;
	});
	if (Run) Run->Wait();
	if (!Landed->bLanded) return false;
	Out = MoveTemp(Landed->Result);
	return true;
}

// A field's cut on the GPU, a run of every tile over its pages and the ring round them with a stage at its head (every tile read back) reading
// the road map Map, told it is at Serial (0: the map's own) and bounded by ReachLimit (0: not bounded), waited for: what landed (false: it did
// not land).
bool CSCityTerraceRoadCutTests_Gpu(const FCSCityTerraceRoadCutTests_Field& Field, const CSRoad::FRoadMapGpu& Map, int32 TileCells, FTerraceTilesGpuResult& Out, CSRoad::FRoadMapSerial Serial = 0, int32 ReachLimit = 0)
{
	const TArray<FIntPoint> Pages = Field.Pages();
	FTerraceCutStageDesc Desc;
	Desc.Pages = Pages;
	Desc.Maps.Add({ Map.GetData(), Serial != 0 ? Serial : Map.GetSerial(), Map.NumRoads() });
	Desc.TerraceStep = 75.0;
	Desc.TileCells = TileCells;
	Desc.ReachLimit = ReachLimit;
	const TSharedRef<FTerraceCutTable> Table = MakeShared<FTerraceCutTable>();
	const TArray<FIntPoint> Over = CSCityTerraceRoadCutTests_TilesOver(Pages, TileCells);
	for (const FIntPoint& Key : Over)
	{
		bool bFresh = true;
		const int32 Slot = Table->Acquire(Key, bFresh);
		Desc.Candidates.Add({ Key, Slot, bFresh, true });
	}
	Desc.Table = Table->Gpu;
	Desc.TableSlots = uint32(Table->Capacity());
	const TSharedPtr<FTerraceCutStage> Stage = MakeShared<FTerraceCutStage>(MoveTemp(Desc));
	struct FLanded
	{
		bool bLanded = false;
		FTerraceTilesGpuResult Result;
	};
	const TSharedRef<FLanded> Landed = MakeShared<FLanded>();
	const TSharedPtr<FTerraceTilesGpuRun> Run = StartTerraceTilesGpuCut(TerraceTilesGpuPagesOf(Field.Cells), TerraceTilesGpu::RunTiles(Over), TSet<FIntPoint>(), true, Stage, TileCells,
		CSCityTerraceGpuTestUtils::FieldSettings(), [Landed](FTerraceTilesGpuResult&& Result)
	{
		Landed->Result = MoveTemp(Result);
		Landed->bLanded = true;
	});
	if (Run) Run->Wait();
	if (!Landed->bLanded) return false;
	Out = MoveTemp(Landed->Result);
	return true;
}

// The GPU's cut (its stage reading the field's roads from a map of their own) against the CPU's twin over that map's mirror, cell for cell, and
// the tiles worked out from the cut copy against the GPU's from the cells as cut painted (no stage), bit for bit: how many differ (the first
// few told). The tiles against the CPU's per-tile version of the cells as cut too: where they differ while the cut copy's are the painted
// run's, the vectorizers differ, not the cut: told as a warning, counted into OutVectorized.
int32 CSCityTerraceRoadCutTests_Compare(FAutomationTestBase& Test, const FString& What, const FCSCityTerraceRoadCutTests_Field& Field, int32 TileCells, int32* OutMoved = nullptr, int32* OutVectorized = nullptr)
{
	const TSharedPtr<CSRoad::FRoadMapGpu> Map = Field.Map();
	if (!Map)
	{
		Test.AddError(FString::Printf(TEXT("%s: the road map's mirror did not catch up"), *What));
		return 1;
	}
	FTerraceTilesGpuResult Gpu;
	if (!CSCityTerraceRoadCutTests_Gpu(Field, *Map, TileCells, Gpu) || !Gpu.bOk || !Gpu.bCut || !Gpu.Cut || !Gpu.Cut->bOk)
	{
		Test.AddError(FString::Printf(TEXT("%s: the GPU's run did not come back whole (flags %u, cut flags %u)"), *What, Gpu.Flags, Gpu.Cut ? Gpu.Cut->Flags : 0u));
		return 1;
	}
	TArray<FTerraceCutNetIn> Nets;
	Nets.Add({ TEXT("A"), Map.Get() });
	const FTerraceMoved Cpu = CutTerracesByRoads([&Field](int32 X, int32 Y) { return Field.Painted(X, Y); }, Field.Pages(), *MakeTerraceCutRoads(Nets, nullptr), 75.0);
	FTerraceMoved Got;
	for (const TPair<FIntPoint, FTerraceMoved>& Pair : Gpu.Cut->Cells) Got.Append(Pair.Value);
	if (OutMoved) *OutMoved = Cpu.Num();
	int32 Differ = 0;
	for (const TPair<FIntPoint, int16>& Pair : Cpu)
	{
		const int16* Found = Got.Find(Pair.Key);
		if (Found && *Found == Pair.Value) continue;
		if (Differ++ < 3) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) cut to %d on the CPU, %s on the GPU"), *What, Pair.Key.X, Pair.Key.Y, Pair.Value, Found ? *FString::FromInt(*Found) : TEXT("not moved")));
	}
	for (const TPair<FIntPoint, int16>& Pair : Got)
	{
		if (Cpu.Contains(Pair.Key)) continue;
		if (Differ++ < 3) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) cut to %d on the GPU, not on the CPU"), *What, Pair.Key.X, Pair.Key.Y, Pair.Value));
	}
	// The outlines: the GPU's from the cells as cut painted as they are (a run with no stage, the same tiles), which the run's from the cut copy
	// are bit for bit where the copy is the cells as cut; and the CPU's per-tile version from them.
	TMap<FIntPoint, int16> Cut = Field.Cells;
	for (const TPair<FIntPoint, int16>& Pair : Cpu)
	{
		if (Pair.Value == TerraceNone) Cut.Remove(Pair.Key);
		else Cut.Add(Pair.Key, Pair.Value);
	}
	FTerraceTilesGpuResult Plain;
	if (!CSCityTerraceRoadCutTests_Plain(Cut, CSCityTerraceRoadCutTests_TilesOver(Field.Pages(), TileCells), TileCells, Plain) || !Plain.bOk)
	{
		Test.AddError(FString::Printf(TEXT("%s: the GPU's run of the cells as cut did not come back whole (flags %u)"), *What, Plain.Flags));
		return Differ + 1;
	}
	TMap<FIntPoint, const FTerraceTile*> PlainTiles;
	for (int32 I = 0; I < FMath::Min(Plain.Tiles.Num(), Plain.Results.Num()); I++) PlainTiles.Add(Plain.Tiles[I], &Plain.Results[I]);
	FTerraceTileCache Reference(TileCells);
	TArray<FIntPoint> Some;
	for (const TPair<FIntPoint, int16>& Pair : Cut) Some.Add(Pair.Key);
	Reference.RecomputeAll([&Cut](int32 X, int32 Y) { return CSCityTerraceGpuTestUtils::CellOf(Cut, X, Y); }, Some, CSCityTerraceGpuTestUtils::FieldSettings());
	const FTerraceTile Empty;
	int32 Copy = 0;
	int32 Tiles = 0;
	for (int32 I = 0; I < FMath::Min(Gpu.Tiles.Num(), Gpu.Results.Num()); I++)
	{
		const FIntPoint& Key = Gpu.Tiles[I];
		const FTerraceTile* const* Painted = PlainTiles.Find(Key);
		double Worst = 0.0;
		const FString Whole = CSCityTerraceGpuTestUtils::TileDifference(Gpu.Results[I], Painted ? **Painted : Empty, Worst);
		if (!Whole.IsEmpty() || Worst > 0.0)
		{
			if (Copy++ < 3) Test.AddError(FString::Printf(TEXT("%s: tile (%d, %d) from the cut copy against the GPU's from the cells as cut painted: %s"), *What, Key.X, Key.Y,
				Whole.IsEmpty() ? *FString::Printf(TEXT("%.4f cm apart"), Worst) : *Whole));
			continue;
		}
		const FTerraceTile* Want = Reference.Find(Key);
		Worst = 0.0;
		const FString Why = CSCityTerraceGpuTestUtils::TileDifference(Gpu.Results[I], Want ? *Want : Empty, Worst);
		if (Why.IsEmpty()) continue;
		// The GPU's outlines of these cells against the CPU's, the cut aside: the cut copy is them bit for bit, and the run of them painted
		// differs from the CPU's the same way. Told, not failed: the two vectorizers' own difference (11-22: squaring's moves where a cut at 45
		// degrees leaves sharp corners, 7 of 8 tiles gone with CSCity.TerraceSquareCorners 0; one point 0.63 cm off, past the 0.5 cm tolerance).
		if (Tiles++ < 3) Test.AddWarning(FString::Printf(TEXT("%s: tile (%d, %d), the GPU's outlines of the cells as cut (as the GPU's of them painted) against the CPU's: %s"), *What, Key.X, Key.Y, *Why));
	}
	Test.TestEqual(FString::Printf(TEXT("%s: the GPU's cut cells, the CPU's"), *What), Differ, 0);
	Test.TestEqual(FString::Printf(TEXT("%s: the tiles worked out from the cut copy, the GPU's from the cells as cut painted (bit for bit)"), *What), Copy, 0);
	if (OutVectorized) *OutVectorized += Tiles;
	return Differ + Copy;
}
}

// The CPU's twin (CutTerracesByRoads) on the base: a road across the terrace two steps over it (its surface at 0, 150 cm under the top) leaves
// a piece of 104 rows south and one of 64 north: the north goes to the ground round it (level 0), with the road's rows nearer it (cell rows
// 220..235, the nearer by rows: the edge the cut makes under the road), the south and the rest of the road's rows as painted. The road moved
// south so that the pieces swap; taken away; ending inside the terrace (the pieces joined round its end); running on the terrace's top (no cut);
// on the ground at its level (the filled ground never split); across the middle (equal pieces: the first, south, kept); ringed (a piece with no
// side but the road's: kept); a piece with only none round it but a little of a painted level (to that level), with a level on more sides than
// another (the most); a terrace standing on a dropped piece (as painted, the piece to the level round it).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadCutTest, "PCGPlugins.CSRoadNet.City.TerraceRoadCut",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityTerraceRoadCutTest::RunTest(const FString& Parameters)
{
	TestEqual(TEXT("the rise: half a step"), TerraceCutRise(75.0), 37.5);
	{
		FCSCityTerraceRoadCutTests_Field Field = CSCityTerraceRoadCutTests_Base();
		CSCityTerraceRoadCutTests_Along(Field, 220);
		const FTerraceMoved Moved = Field.Cut();
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("across: the north piece"), Moved, 100, 236, 300, 300, true, 0);
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("across: the road's rows nearer the north"), Moved, 100, 220, 300, 236, true, 0);
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("across: the road's rows nearer the south"), Moved, 100, 204, 300, 220, false);
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("across: the south piece"), Moved, 100, 100, 300, 204, false);
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("across: the ground under the road"), Moved, 0, 204, 100, 236, false);
		TestEqual(TEXT("across: cells moved"), Moved.Num(), 80 * 200);
	}
	{
		FCSCityTerraceRoadCutTests_Field Field = CSCityTerraceRoadCutTests_Base();
		CSCityTerraceRoadCutTests_Along(Field, 160);
		const FTerraceMoved Moved = Field.Cut();
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("swapped: the south piece"), Moved, 100, 100, 300, 144, true, 0);
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("swapped: the north piece"), Moved, 100, 176, 300, 300, false);
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("swapped: the road's rows nearer the south"), Moved, 100, 144, 300, 160, true, 0);
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("swapped: the road's rows nearer the north"), Moved, 100, 160, 300, 176, false);
	}
	{
		const FCSCityTerraceRoadCutTests_Field Field = CSCityTerraceRoadCutTests_Base();
		TestEqual(TEXT("no road: nothing moved"), Field.Cut().Num(), 0);
	}
	{
		FCSCityTerraceRoadCutTests_Field Field = CSCityTerraceRoadCutTests_Base();
		CSCityTerraceRoadCutTests_Along(Field, 220, -1000.0, 10000.0);
		TestEqual(TEXT("ending inside: nothing moved (the pieces joined round its end)"), Field.Cut().Num(), 0);
	}
	{
		FCSCityTerraceRoadCutTests_Field Field = CSCityTerraceRoadCutTests_Base();
		CSCityTerraceRoadCutTests_Along(Field, 220, 5000.0, 15000.0, 150.0);
		TestEqual(TEXT("on the terrace's top: nothing moved"), Field.Cut().Num(), 0);
		FCSCityTerraceRoadCutTests_Field Near = CSCityTerraceRoadCutTests_Base();
		CSCityTerraceRoadCutTests_Along(Near, 220, 5000.0, 15000.0, 150.0 - 37.0);
		TestEqual(TEXT("37 cm under the top: nothing moved"), Near.Cut().Num(), 0);
		FCSCityTerraceRoadCutTests_Field Off = CSCityTerraceRoadCutTests_Base();
		CSCityTerraceRoadCutTests_Along(Off, 220, 5000.0, 15000.0, 150.0 - 38.0);
		TestTrue(TEXT("38 cm under the top: cut"), Off.Cut().Num() > 0);
	}
	{
		// The ground alone, a road across all of it on its top (20 cm up, as a road's surface over the ground the fill painted under it).
		FCSCityTerraceRoadCutTests_Field Field;
		Field.Paint(0, 0, 400, 400, 0);
		CSCityTerraceRoadCutTests_Along(Field, 220, -1000.0, 25000.0, 20.0);
		TestEqual(TEXT("the ground at the road's level: nothing moved"), Field.Cut().Num(), 0);
	}
	{
		FCSCityTerraceRoadCutTests_Field Field = CSCityTerraceRoadCutTests_Base();
		CSCityTerraceRoadCutTests_Along(Field, 200);
		const FTerraceMoved Moved = Field.Cut();
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("equal pieces: the south (its first cell first) kept"), Moved, 100, 100, 300, 200, false);
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("equal pieces: the north dropped"), Moved, 100, 200, 300, 300, true, 0);
	}
	{
		// A ring of road round cells 180..219 each way (its band 10 cells wide): the island inside has no side but the road's.
		FCSCityTerraceRoadCutTests_Field Field = CSCityTerraceRoadCutTests_Base();
		Field.Road(FVector2D(8500.0, 8750.0), FVector2D(11500.0, 8750.0), 250.0, 0.0);
		Field.Road(FVector2D(8500.0, 11250.0), FVector2D(11500.0, 11250.0), 250.0, 0.0);
		Field.Road(FVector2D(8750.0, 9000.0), FVector2D(8750.0, 11000.0), 250.0, 0.0);
		Field.Road(FVector2D(11250.0, 9000.0), FVector2D(11250.0, 11000.0), 250.0, 0.0);
		TestEqual(TEXT("ringed: nothing moved"), Field.Cut().Num(), 0);
	}
	{
		// The terrace with the ground on its south side only; a road near its north edge leaves 14 rows north, with none round them but 14
		// sides of a strip of ground on their west.
		FCSCityTerraceRoadCutTests_Field Field;
		Field.Paint(100, 0, 300, 100, 0);
		Field.Paint(100, 100, 300, 300, 2);
		CSCityTerraceRoadCutTests_Along(Field, 270, 4000.0, 16000.0);
		const FTerraceMoved None = Field.Cut();
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("none round it: the north piece to none"), None, 100, 286, 300, 300, true, TerraceNone);
		Field.Paint(90, 286, 100, 300, 0);
		const FTerraceMoved Painted = Field.Cut();
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("a painted level before none"), Painted, 100, 286, 300, 300, true, 0);
		Field.Paint(90, 300, 310, 310, 4);
		const FTerraceMoved Most = Field.Cut();
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("the level most sides face"), Most, 100, 286, 300, 300, true, 4);
	}
	{
		FCSCityTerraceRoadCutTests_Field Field = CSCityTerraceRoadCutTests_Base();
		Field.Paint(180, 260, 220, 280, 6);
		CSCityTerraceRoadCutTests_Along(Field, 220);
		const FTerraceMoved Moved = Field.Cut();
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("a terrace on the dropped piece: as painted"), Moved, 180, 260, 220, 280, false);
		CSCityTerraceRoadCutTests_Expect(*this, TEXT("a terrace on the dropped piece: the piece round it to the ground"), Moved, 100, 236, 180, 300, true, 0);
	}
	return true;
}

// The GPU's stage (CSCityTerraceCut.h) against the CPU's twin, cell for cell, on City.TerraceRoadCut's shapes and on random fields (levels in
// rectangles over the ground, flat roads along the axes and at 45 degrees, some on a level's top, some off it, their sides never through a
// cell's middle), with the tiles a run works out from the cut copy against the CPU's per-tile version from the cells as cut; at tiles of 144
// cells and of 72 (L_NCCornerTest's and the ground's least while its cells were 36 m). And a bounded stage told another serial of its road map
// than the one it reads (CityEditGpu C3): not whole (FlagStale: the field's next run goes over every page); the same stage not bounded: whole,
// and the serial it read the map's own.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadCutGpuTest, "PCGPlugins.CSRoadNet.City.TerraceRoadCutGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadCutGpuTest::RunTest(const FString& Parameters)
{
	TArray<TPair<FString, FCSCityTerraceRoadCutTests_Field>> Fields;
	{
		FCSCityTerraceRoadCutTests_Field Field = CSCityTerraceRoadCutTests_Base();
		CSCityTerraceRoadCutTests_Along(Field, 220);
		Fields.Emplace(TEXT("across"), Field);
	}
	{
		FCSCityTerraceRoadCutTests_Field Field = CSCityTerraceRoadCutTests_Base();
		CSCityTerraceRoadCutTests_Along(Field, 200);
		Fields.Emplace(TEXT("equal pieces"), Field);
	}
	{
		FCSCityTerraceRoadCutTests_Field Field = CSCityTerraceRoadCutTests_Base();
		Field.Paint(180, 260, 220, 280, 6);
		CSCityTerraceRoadCutTests_Along(Field, 160);
		Fields.Emplace(TEXT("swapped, a terrace on the dropped piece"), Field);
	}
	{
		FCSCityTerraceRoadCutTests_Field Field;
		Field.Paint(100, 0, 300, 100, 0);
		Field.Paint(100, 100, 300, 300, 2);
		Field.Paint(90, 286, 100, 300, 0);
		Field.Paint(90, 300, 310, 310, 4);
		CSCityTerraceRoadCutTests_Along(Field, 270, 4000.0, 16000.0);
		Fields.Emplace(TEXT("the level most sides face"), Field);
	}
	std::mt19937 Random(20261122u);
	auto Uniform = [&Random](int32 Lo, int32 Hi) { return std::uniform_int_distribution<int32>(Lo, Hi)(Random); };
	for (int32 Seed = 0; Seed < 12; Seed++)
	{
		FCSCityTerraceRoadCutTests_Field Field;
		Field.Paint(0, 0, 384, 384, 0);
		for (int32 R = 0; R < 8; R++)
		{
			const int32 X0 = Uniform(0, 330);
			const int32 Y0 = Uniform(0, 330);
			Field.Paint(X0, Y0, X0 + Uniform(8, 120), Y0 + Uniform(8, 120), int16(Uniform(-2, 4)));
		}
		for (int32 R = 0; R < 5; R++)
		{
			// The sides along the axes on a quarter cell (12.5 cm off the cells' sides), at 45 degrees through no middle either.
			const double Z = R % 2 == 0 ? Uniform(-2, 4) * 75.0 + Uniform(0, 1) * 20.0 : Uniform(-200, 300);
			const double Half = Uniform(4, 20) * 50.0 + 12.5;
			const double Across = (Uniform(20, 360) * 50.0) + 25.0;
			if (R < 3)
			{
				const bool bAlongX = Uniform(0, 1) == 0;
				const FVector2D A = bAlongX ? FVector2D(-500.0, Across) : FVector2D(Across, -500.0);
				const FVector2D B = bAlongX ? FVector2D(Uniform(100, 400) * 50.0, Across) : FVector2D(Across, Uniform(100, 400) * 50.0);
				Field.Road(A, B, Half, Z);
			}
			else
			{
				const double C = Uniform(-200, 200) * 50.0 + 25.0;
				Field.Road(FVector2D(0.0, -C), FVector2D(19200.0, 19200.0 - C), Half * UE_SQRT_2 * 0.5, Z);
			}
		}
		Fields.Emplace(FString::Printf(TEXT("random %d"), Seed), Field);
	}
	int32 Differ = 0;
	int32 Moved = 0;
	int32 Vectorized = 0;
	for (const int32 TileCells : { 144, 72 })
	{
		for (const TPair<FString, FCSCityTerraceRoadCutTests_Field>& Pair : Fields)
		{
			int32 Cut = 0;
			Differ += CSCityTerraceRoadCutTests_Compare(*this, FString::Printf(TEXT("%s, tiles of %d cells"), *Pair.Key, TileCells), Pair.Value, TileCells, &Cut, &Vectorized);
			Moved += Cut;
		}
	}
	AddInfo(FString::Printf(TEXT("%d fields at two tile sizes: %d cells cut in all, %d differences; %d tiles whose GPU outlines of the cells as cut differ from the CPU's (the vectorizers', not the cut's)"),
		Fields.Num(), Moved, Differ, Vectorized));
	TestTrue(TEXT("the fields cut something"), Moved > 0);
	{
		// The road across the terrace, its map at its first update: a stage bounded (TerraceCut::BoundReach) and told the map's serial before
		// that (the one a field's bounded run would have been laid out with, the map written since) is not whole, FlagStale among its flags,
		// whatever else a bounded stage flags (a bounded run's next goes over every page); the same stage not bounded is whole, and the serial it
		// read is the map's own.
		FCSCityTerraceRoadCutTests_Field Field = CSCityTerraceRoadCutTests_Base();
		CSCityTerraceRoadCutTests_Along(Field, 220);
		const TSharedPtr<CSRoad::FRoadMapGpu> Map = Field.Map();
		if (TestNotNull(TEXT("another serial: the map's mirror caught up"), Map.Get()))
		{
			const CSRoad::FRoadMapSerial Serial = Map->GetSerial();
			FTerraceTilesGpuResult Bounded;
			TestTrue(TEXT("another serial, bounded: landed"), CSCityTerraceRoadCutTests_Gpu(Field, *Map, 144, Bounded, Serial - 1, TerraceCut::BoundReach));
			TestFalse(TEXT("another serial, bounded: not whole"), Bounded.bOk);
			TestTrue(TEXT("another serial, bounded: FlagStale"), Bounded.Cut && (Bounded.Cut->Flags & TerraceCut::FlagStale) != 0u);
			FTerraceTilesGpuResult Whole;
			TestTrue(TEXT("another serial, not bounded: landed"), CSCityTerraceRoadCutTests_Gpu(Field, *Map, 144, Whole, Serial - 1, 0));
			TestTrue(TEXT("another serial, not bounded: whole"), Whole.bOk && Whole.Cut && Whole.Cut->bOk);
			TestTrue(TEXT("another serial, not bounded: the serial it read the map's own"), Whole.Cut && Whole.Cut->MapSerials.Num() == 1 && Whole.Cut->MapSerials[0] == Serial);
		}
	}
	return true;
}

// A road network over a terrace (the ground filled from its road at level 0, a terrace two steps up across it, 150 cm over the road): the road
// across the terrace off its middle drops the smaller piece to the ground's level and keeps the larger (TerraceAt, and the ground's copy of the
// cells on the GPU, CSCityTerraceWiringTests.cpp's check); moved so that the sizes swap, the kept piece swaps (the road moved cuts as built:
// CityEditGpu C3, the network's road map holds each road as its build made it, from the build that moved it on); taken away (another road far
// off kept), the terrace is whole; ending inside the terrace, its pieces are one. At each the GPU's cut is the CPU's twin's from the network's
// road map (its mirror caught up; cell for cell) and the tiles worked out anew from the cells as cut are the field's; the GPU's path and the
// CPU's (CSCity.TerraceTilesGpu 0) come out the same; and the ground tiles the GPU looked at after the road's move lie within the reach of the
// road, as it was and is, and the terrace, none written that the GPU did not list.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadCutFieldTest, "PCGPlugins.CSRoadNet.City.TerraceRoadCutField",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadCutFieldTest::RunTest(const FString& Parameters)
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
	FCSCityTerraceRoadCutTests_Switches Switches;
	IConsoleVariable* TilesGpu = Switches.Set(*this, TEXT("CSCity.TerraceTilesGpu"), 1);
	if (!TilesGpu || !Switches.Set(*this, TEXT("CSCity.TerraceRoadCut"), 1)) return false;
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
	const double Half = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Medium Road")) * 0.5;
	if (!TestTrue(TEXT("the road's width"), Half > 300.0 && Half < 2000.0)) return false;
	// The terrace: x 8000..14000, y -4000..2000 (cm). Across: the road's middle where it leaves 6 m of the terrace north of it; moved: 6 m south.
	const double Across = 2000.0 - Half - 600.0;
	const double Moved = -4000.0 + Half + 600.0;
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!TestNotNull(TEXT("road"), Road)) return false;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = TEXT("Medium Road");
	auto Lay = [&](double Y, double ToX)
	{
		Road->Spline->SetSplinePoints({ FVector(0.0, Y, 0.0), FVector(ToX, Y, 0.0) }, ESplineCoordinateSpace::World);
		Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
		Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	};
	Lay(Across, 24000.0);
	// A road 140 m north of the terrace, at the level of the ground filled round it (it cuts nothing), so that the network keeps a road once the
	// one across is taken away and the cut goes as an edit takes a road away (with none left the splines make no road, a build of nothing
	// that clears what follows the roads: CSRoadNetworkActor.cpp's BuildRoads).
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
	// A build, the cut it calls for waited for and taken, what it changed told (the field's ticker), and a build again: the network as the
	// editor has it once the edit has settled.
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
	// The terrace, two steps up.
	Field->SetTerraceInBox(FVector2D(8000.0, -4000.0), FVector2D(14000.0, 2000.0), 150.0f);
	Settle();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	if (!TestTrue(TEXT("built: ground tiles"), Network->NumGroundTiles > 1)) return false;
	auto TopAt = [&](double X, double Y)
	{
		float Top = 0.0f;
		return Field->TerraceAt(FVector2D(X, Y), Top) ? double(Top) : -1e9;
	};
	// The GPU's cut against the CPU's twin from the network's road map (its mirror caught up) and the field's cells as painted; the tiles the
	// field keeps against every tile worked out anew from the cells as cut; the ground's copy against TerraceAt.
	auto Same = [&](const TCHAR* What)
	{
		TArray<FTerraceCutNetIn> Nets;
		if (const CSRoad::FRoadMapGpu* Map = Network->TerraceCutMap()) Nets.Add({ Network->GetPathName(), Map });
		TestEqual(FString::Printf(TEXT("%s: the network's road map cuts"), What), Nets.Num(), 1);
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
		TestEqual(FString::Printf(TEXT("%s: the field's cut, the CPU's twin's (%d cells)"), What, Cpu.Num()), Differ, 0);
		FTerraceTileCache Fresh(Field->TerraceTilesForTest() ? Field->TerraceTilesForTest()->GetTileCells() : Field->TerraceTileCells());
		FString Error;
		if (!CSCityTerraceGpuTestUtils::WorkOutAnew(CSCityTerraceGpuTestUtils::PaintedCells(*Field), Fresh, Error)) AddError(FString::Printf(TEXT("%s: worked out anew: %s"), What, *Error));
		int32 Tiles = 0;
		if (const FTerraceTileCache* Kept = Field->TerraceTilesForTest())
		{
			TSet<FIntPoint> Keys;
			Keys.Append(Kept->Keys());
			Keys.Append(Fresh.Keys());
			for (const FIntPoint& Key : Keys)
			{
				const FTerraceTile* A = Kept->Find(Key);
				const FTerraceTile* B = Fresh.Find(Key);
				if (A && B && A->Same(*B)) continue;
				if (!A && !B) continue;
				if (Tiles++ < 3) AddError(FString::Printf(TEXT("%s: terrace tile (%d, %d) kept differs from the one worked out anew from the cells as cut"), What, Key.X, Key.Y));
			}
		}
		TestEqual(FString::Printf(TEXT("%s: the tiles kept, those worked out anew from the cells as cut"), What), Tiles, 0);
		int32 Copy = 0;
		for (const TPair<FIntPoint, TArray<int16>>& Pair : ReadTerracesForTest(Field->GpuTerraces()))
		{
			for (int32 Index = 0; Index < TerracePageSize; Index++)
			{
				const FIntPoint Cell = Pair.Key * TerracePageCells + FIntPoint(Index % TerracePageCells, Index / TerracePageCells);
				const int16 Want = Field->SquaredTerraceCell(Cell.X, Cell.Y);
				if (Pair.Value[Index] == Want) continue;
				if (Copy++ < 3) AddError(FString::Printf(TEXT("%s: cell (%d, %d) reads %d in the ground's copy, %d by TerraceAt"), What, Cell.X, Cell.Y, Pair.Value[Index], Want));
			}
		}
		TestEqual(FString::Printf(TEXT("%s: the ground's copy, TerraceAt"), What), Copy, 0);
	};

	// Across: the north piece (6 m) the smaller, to the ground's level; the south kept.
	TestEqual(TEXT("across: the north piece at the ground's level"), TopAt(11000.0, 1700.0), 0.0);
	TestEqual(TEXT("across: the south piece kept"), TopAt(11000.0, -3800.0), 150.0);
	TestEqual(TEXT("across: the ground off the terrace"), TopAt(6000.0, 1700.0), 0.0);
	Same(TEXT("across"));
	{
		// The GPU's path against the CPU's: the CPU's worked out anew (the cache made anew with the switch), the same outlines and cells.
		const TArray<FTerraceChain> GpuChains = Field->TerraceChains();
		const TMap<FIntPoint, int16> GpuCut = Field->TerraceCutCellsForTest();
		TilesGpu->Set(0, ECVF_SetByCode);
		const TArray<FTerraceChain> CpuChains = Field->TerraceChains();
		const TMap<FIntPoint, int16> CpuCut = Field->TerraceCutCellsForTest();
		int32 Chains = GpuChains.Num() == CpuChains.Num() ? 0 : 1;
		for (int32 C = 0; C < FMath::Min(GpuChains.Num(), CpuChains.Num()); C++)
		{
			const FTerraceChain& A = GpuChains[C];
			const FTerraceChain& B = CpuChains[C];
			bool bSame = A.Left == B.Left && A.Right == B.Right && A.bClosed == B.bClosed && A.Points.Num() == B.Points.Num();
			for (int32 I = 0; bSame && I < A.Points.Num(); I++) bSame = FVector2D::Distance(A.Points[I], B.Points[I]) <= CSCityTerraceGpuTestUtils::ToleranceCm;
			if (!bSame && Chains++ < 3) AddError(FString::Printf(TEXT("GPU against CPU: stretch %d differs"), C));
		}
		TestEqual(TEXT("GPU against CPU: the outlines"), Chains, 0);
		int32 Cells = GpuCut.Num() == CpuCut.Num() ? 0 : 1;
		for (const TPair<FIntPoint, int16>& Pair : GpuCut)
		{
			const int16* Found = CpuCut.Find(Pair.Key);
			if (!Found || *Found != Pair.Value) Cells++;
		}
		TestEqual(FString::Printf(TEXT("GPU against CPU: the cut cells (%d)"), GpuCut.Num()), Cells, 0);
		TestTrue(TEXT("GPU against CPU: something cut"), GpuCut.Num() > 0);
		TestEqual(TEXT("the CPU's path: the north piece at the ground's level"), TopAt(11000.0, 1700.0), 0.0);
		TilesGpu->Set(1, ECVF_SetByCode);
		Field->TerraceChains();
	}
	// The switches made the field's tiles anew, twice: the next ground write looks at every tile (the field cannot say which changed). Settled
	// before the mark, so that what the road's move looks at is its own.
	Settle();

	// Moved south: the south piece (6 m) now the smaller, the north kept; the ground the GPU looked at within reach.
	Network->MarkGroundForTest();
	Lay(Moved, 24000.0);
	Settle();
	TestEqual(TEXT("moved: the south piece at the ground's level"), TopAt(11000.0, -3700.0), 0.0);
	TestEqual(TEXT("moved: the north piece kept"), TopAt(11000.0, 1700.0), 150.0);
	TestEqual(TEXT("moved: none written that the GPU did not list"), Network->GroundWrittenUnlistedForTest(), 0);
	{
		const double TileCm = double(Network->GroundTileSizeInUse) * 100.0;
		const FBox2D Reach = FBox2D(FVector2D(-Half, Moved - Half), FVector2D(24000.0 + Half, Across + Half)).ExpandBy(CSCity::GroundTileMargin + 2.0 * TileCm);
		const FBox2D Terrace = FBox2D(FVector2D(8000.0, -4000.0), FVector2D(14000.0, 2000.0)).ExpandBy(CSCity::GroundTileMargin + TileCm);
		int32 Far = 0;
		const TSet<FIntPoint> Looked = Network->GroundLookedAtSinceMarkForTest();
		for (const FIntPoint& Key : Looked)
		{
			const FBox2D Box(FVector2D(Key) * TileCm, FVector2D(Key + FIntPoint(1, 1)) * TileCm);
			if (!Box.Intersect(Reach) && !Box.Intersect(Terrace) && Far++ < 3) AddError(FString::Printf(TEXT("moved: ground tile (%d, %d) looked at, far from the road and the terrace"), Key.X, Key.Y));
		}
		TestEqual(TEXT("moved: the ground tiles looked at, near the road and the terrace"), Far, 0);
		AddInfo(FString::Printf(TEXT("moved: %d of %d ground tiles looked at again"), Looked.Num(), Network->NumGroundTiles));
	}
	Same(TEXT("moved"));

	// Ending inside the terrace (x 11000): the pieces joined round its end.
	Lay(Across, 11000.0);
	Settle();
	TestEqual(TEXT("ending inside: the north part kept"), TopAt(12500.0, 1700.0), 150.0);
	TestEqual(TEXT("ending inside: the south part kept"), TopAt(12500.0, -3800.0), 150.0);
	TestEqual(TEXT("ending inside: nothing cut"), Field->TerraceCutCellsForTest().Num(), 0);
	Same(TEXT("ending inside"));

	// Across again, then taken away: whole again.
	Lay(Across, 24000.0);
	Settle();
	TestEqual(TEXT("across again: the north piece at the ground's level"), TopAt(11000.0, 1700.0), 0.0);
	World->DestroyActor(Road);
	Settle();
	TestEqual(TEXT("taken away: the north piece back"), TopAt(11000.0, 1700.0), 150.0);
	TestEqual(TEXT("taken away: the south piece"), TopAt(11000.0, -3800.0), 150.0);
	TestEqual(TEXT("taken away: nothing cut"), Field->TerraceCutCellsForTest().Num(), 0);
	Same(TEXT("taken away"));
	return true;
}

#endif
