#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/SplineComponent.h"
#include "Containers/Ticker.h"
#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityGroundKit.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceCut.h"
#include "CSCityTerraceGpuTestUtils.h"
#include "CSCityTerraceTiles.h"
#include "CSCityTerraceTilesGpu.h"
#include "CSRoadMapCpu.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/ScopeExit.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"

#include <random>

// CityEditGpu C3 (CSCityTerraceCut.h): the terraces' cut reading the road networks' road maps. The GPU's stage against the CPU's twin over the
// maps' mirrors, cell for cell; the twin's raster against the map's own queries (GPU and CPU); bridges and tunnels cutting nothing; a road
// dragged a step cut right in that round, and not again once edits settle; the networks' order and gate; a road's change alone waiting for the
// mirrors; what ChangedRoadsBox tells; and the field's bounded runs on random fields.

namespace
{
using namespace CSCity;

// A field of terrace cells (each cell its level), and its roads as two road maps' synthetic roads (the map's frame: world cm less its origin).
struct FCSCityTerraceRoadMapTests_Field
{
	TMap<FIntPoint, int16> Cells;
	TArray<CSRoad::FRoadMapSyntheticRoad> Roads[2];
	FVector2D Origins[2] = { FVector2D::ZeroVector, FVector2D::ZeroVector };
	uint64 NextKey = 1;

	void Paint(int32 X0, int32 Y0, int32 X1, int32 Y1, int16 Level)
	{
		for (int32 Y = Y0; Y < Y1; Y++) for (int32 X = X0; X < X1; X++) Cells.Add(FIntPoint(X, Y), Level);
	}

	// A straight road of map Map from A to B (world cm), its surface ZA at A, ZB at B, HalfWidth either side; its nodes its own.
	CSRoad::FRoadMapSyntheticRoad& Road(int32 Map, const FVector2D& A, const FVector2D& B, double HalfWidth, double ZA, double ZB, uint32 Flags = 0)
	{
		CSRoad::FRoadMapSyntheticRoad& Out = Roads[Map].AddDefaulted_GetRef();
		Out.Key = NextKey++;
		Out.StartNode = 1000000 + Out.Key * 2;
		Out.EndNode = Out.StartNode + 1;
		Out.Start = FVector(A, ZA);
		Out.End = FVector(B, ZB);
		Out.HalfWidth = HalfWidth;
		Out.Flags = Flags;
		return Out;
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
};

// The two maps of a field on the GPU, their roads written and their mirrors caught up.
struct FCSCityTerraceRoadMapTests_Maps
{
	TSharedPtr<CSRoad::FRoadMapGpu> Maps[2];

	bool Make(FAutomationTestBase& Test, const FCSCityTerraceRoadMapTests_Field& Field)
	{
		for (int32 M = 0; M < 2; M++)
		{
			Maps[M] = MakeShared<CSRoad::FRoadMapGpu>(Field.Origins[M]);
			if (Field.Roads[M].Num() > 0) Maps[M]->WriteSyntheticForTest(Field.Roads[M]);
			if (!Test.TestTrue(FString::Printf(TEXT("map %d: the mirror caught up"), M), Maps[M]->CatchUpMirror())) return false;
		}
		return true;
	}

	TArray<FTerraceCutNetIn> Nets(bool bSwapped = false) const
	{
		TArray<FTerraceCutNetIn> Out;
		Out.Add({ TEXT("A"), Maps[0].Get() });
		Out.Add({ TEXT("B"), Maps[1].Get() });
		if (bSwapped) Out.Swap(0, 1);
		return Out;
	}

	TArray<FTerraceCutMap> StageMaps(bool bSwapped = false) const
	{
		TArray<FTerraceCutMap> Out;
		for (const FTerraceCutNetIn& Net : Nets(bSwapped)) Out.Add({ Net.Map->GetData(), Net.Map->GetSerial(), Net.Map->NumRoads() });
		return Out;
	}
};

// The switches the GPU's runs need, set, and put back as they were.
struct FCSCityTerraceRoadMapTests_Switches
{
	TArray<TPair<IConsoleVariable*, int32>> Was;

	bool Set(FAutomationTestBase& Test, int32 Square = 1, int32 Bound = 1)
	{
		const TCHAR* Names[4] = { TEXT("CSCity.TerraceTilesGpu"), TEXT("CSCity.TerraceRoadCut"), TEXT("CSCity.TerraceRoadSquare"), TEXT("CSCity.TerraceRoadCutBound") };
		const int32 Values[4] = { 1, 1, Square, Bound };
		for (int32 I = 0; I < 4; I++)
		{
			IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(Names[I]);
			if (!Test.TestNotNull(Names[I], Variable)) return false;
			Was.Emplace(Variable, Variable->GetInt());
			Variable->Set(Values[I], ECVF_SetByCode);
		}
		return true;
	}

	~FCSCityTerraceRoadMapTests_Switches()
	{
		for (const TPair<IConsoleVariable*, int32>& Pair : Was) Pair.Key->Set(Pair.Value, ECVF_SetByCode);
	}
};

// The tiles over pages (TileCells wide), row by row.
TArray<FIntPoint> CSCityTerraceRoadMapTests_TilesOver(TConstArrayView<FIntPoint> Pages, int32 TileCells)
{
	TSet<FIntPoint> Over;
	for (const FIntPoint& Page : Pages)
	{
		const FIntPoint Low = TerraceTileOf(Page * TerracePageCells, TileCells);
		const FIntPoint High = TerraceTileOf(Page * TerracePageCells + FIntPoint(TerracePageCells - 1, TerracePageCells - 1), TileCells);
		for (int32 Y = Low.Y; Y <= High.Y; Y++) for (int32 X = Low.X; X <= High.X; X++) Over.Add(FIntPoint(X, Y));
	}
	TArray<FIntPoint> Out = Over.Array();
	Out.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	return Out;
}

// A stage on the GPU over Pages of Cells with the road maps Maps (every tile over Pages compared and read back), waited for: what it came
// back with (null: it did not land).
TSharedPtr<FTerraceCutResult> CSCityTerraceRoadMapTests_Stage(const TMap<FIntPoint, int16>& Cells, const TArray<FIntPoint>& Pages, const TArray<FTerraceCutMap>& Maps, uint32 Work, int32 TileCells, int32 ReachLimit)
{
	FTerraceCutStageDesc Desc;
	Desc.Pages = Pages;
	Desc.Maps = Maps;
	Desc.Work = Work;
	Desc.TerraceStep = 75.0;
	Desc.TileCells = TileCells;
	Desc.ReachLimit = ReachLimit;
	const TSharedRef<FTerraceCutTable> Table = MakeShared<FTerraceCutTable>();
	for (const FIntPoint& Key : CSCityTerraceRoadMapTests_TilesOver(Pages, TileCells))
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
	const TArray<FIntPoint> NoTiles;
	const TSharedPtr<FTerraceTilesGpuRun> Run = StartTerraceTilesGpuCut(TerraceTilesGpuPagesOf(Cells), NoTiles, TSet<FIntPoint>(), true, Stage, TileCells, CSCityTerraceGpuTestUtils::FieldSettings(),
		[Landed](FTerraceTilesGpuResult&& Result)
	{
		Landed->Result = MoveTemp(Result);
		Landed->bLanded = true;
	});
	if (Run) Run->Wait();
	return Landed->bLanded ? Landed->Result.Cut : nullptr;
}

// How many cells two cuts differ in (where, and to which level), the first few told.
int32 CSCityTerraceRoadMapTests_Differ(FAutomationTestBase& Test, const FString& What, const FTerraceMoved& Got, const FTerraceMoved& Want)
{
	int32 Differ = 0;
	for (const TPair<FIntPoint, int16>& Pair : Want)
	{
		const int16* Found = Got.Find(Pair.Key);
		if (Found && *Found == Pair.Value) continue;
		if (Differ++ < 3) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) to %d by the twin, %s"), *What, Pair.Key.X, Pair.Key.Y, Pair.Value, Found ? *FString::Printf(TEXT("to %d"), *Found) : TEXT("not moved")));
	}
	for (const TPair<FIntPoint, int16>& Pair : Got)
	{
		if (Want.Contains(Pair.Key)) continue;
		if (Differ++ < 3) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) to %d, not moved by the twin"), *What, Pair.Key.X, Pair.Key.Y, Pair.Value));
	}
	return Differ;
}

int32 CSCityTerraceRoadMapTests_DifferSet(FAutomationTestBase& Test, const FString& What, const TSet<FIntPoint>& Got, const TSet<FIntPoint>& Want)
{
	int32 Differ = 0;
	for (const FIntPoint& Cell : Want) if (!Got.Contains(Cell) && Differ++ < 3) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) moved by the cut in the twin only"), *What, Cell.X, Cell.Y));
	for (const FIntPoint& Cell : Got) if (!Want.Contains(Cell) && Differ++ < 3) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) moved by the cut on the GPU only"), *What, Cell.X, Cell.Y));
	return Differ;
}

// The GPU's stage on a field's maps against the twin over their mirrors: the cells moved and those the cut moved as cut, cell for cell, the
// stage whole and its serials the maps'. How many cells differ; OutMoved the twin's moved cells.
int32 CSCityTerraceRoadMapTests_Compare(FAutomationTestBase& Test, const FString& What, const FCSCityTerraceRoadMapTests_Field& Field, uint32 Work, int32 TileCells, bool bSwapped = false, int32* OutMoved = nullptr)
{
	FCSCityTerraceRoadMapTests_Maps Maps;
	if (!Maps.Make(Test, Field)) return 1;
	const TArray<FIntPoint> Pages = Field.Pages();
	const TSharedPtr<FTerraceCutResult> Gpu = CSCityTerraceRoadMapTests_Stage(Field.Cells, Pages, Maps.StageMaps(bSwapped), Work, TileCells, 0);
	if (!Gpu || !Gpu->bOk)
	{
		Test.AddError(FString::Printf(TEXT("%s: the GPU's stage did not come back whole (flags %u)"), *What, Gpu ? Gpu->Flags : 0u));
		return 1;
	}
	const TArray<FTerraceCutMap> StageMaps = Maps.StageMaps(bSwapped);
	bool bSerials = Gpu->MapSerials.Num() == StageMaps.Num();
	for (int32 M = 0; bSerials && M < StageMaps.Num(); M++) bSerials = Gpu->MapSerials[M] == StageMaps[M].Serial;
	Test.TestTrue(*(What + TEXT(": the serials the stage read are the maps'")), bSerials);
	const TSharedRef<const FTerraceCutRoads> Roads = MakeTerraceCutRoads(Maps.Nets(bSwapped), nullptr);
	FTerraceCutTwinExtra Extra;
	const FTerraceMoved Cpu = CutTerracesByRoads([&Field](int32 X, int32 Y) { return Field.Painted(X, Y); }, Pages, *Roads, 75.0, Work, 0, &Extra);
	FTerraceMoved Got;
	TSet<FIntPoint> GotCut;
	for (const TPair<FIntPoint, FTerraceMoved>& Pair : Gpu->Cells) Got.Append(Pair.Value);
	for (const TPair<FIntPoint, TArray<FIntPoint>>& Pair : Gpu->CutMoved) GotCut.Append(Pair.Value);
	if (OutMoved) *OutMoved = Cpu.Num();
	const int32 Differ = CSCityTerraceRoadMapTests_Differ(Test, What, Got, Cpu) + CSCityTerraceRoadMapTests_DifferSet(Test, What + TEXT(" (as cut)"), GotCut, Extra.CutMoved);
	Test.TestEqual(FString::Printf(TEXT("%s: the GPU's cells, the twin's over the mirrors (%d moved, %d by the cut)"), *What, Cpu.Num(), Extra.CutMoved.Num()), Differ, 0);
	return Differ;
}

// The base: the ground (level 0) over 400 x 400 cells, a terrace two steps up (150 cm) over cells 100 .. 299 each way.
FCSCityTerraceRoadMapTests_Field CSCityTerraceRoadMapTests_Base()
{
	FCSCityTerraceRoadMapTests_Field Field;
	Field.Paint(0, 0, 400, 400, 0);
	Field.Paint(100, 100, 300, 300, 2);
	return Field;
}

// A road along x through the base, its middle on cell row Row, 16 m wide, from world x From to To, at Z.
void CSCityTerraceRoadMapTests_Along(FCSCityTerraceRoadMapTests_Field& Field, int32 Map, int32 Row, double Z = 0.0, uint32 Flags = 0, double From = -1000.0, double To = 25000.0)
{
	Field.Road(Map, FVector2D(From, Row * TerraceCellCm), FVector2D(To, Row * TerraceCellCm), 800.0, Z, Z, Flags);
}

// A field's cut cells, the field's against the twin's over its networks' maps (each mirror caught up) and its cells as painted.
int32 CSCityTerraceRoadMapTests_FieldSame(FAutomationTestBase& Test, const FString& What, ACSCityFieldActor& Field, const TArray<FTerraceCutNetIn>& Nets)
{
	for (const FTerraceCutNetIn& Net : Nets) if (Net.Map) Net.Map->CatchUpMirror();
	const TFunction<int16(int32, int32)> Painted = Field.TerraceCellReader();
	TArray<FBox2D> Boxes;
	Field.TerracePageBoxes(Boxes);
	TArray<FIntPoint> Pages;
	for (const FBox2D& Box : Boxes) Pages.Add(FIntPoint(FMath::FloorToInt32(Box.Min.X / (TerracePageCells * TerraceCellCm) + 0.5), FMath::FloorToInt32(Box.Min.Y / (TerracePageCells * TerraceCellCm) + 0.5)));
	const TSharedRef<const FTerraceCutRoads> Roads = MakeTerraceCutRoads(Nets, nullptr);
	FTerraceCutTwinExtra Extra;
	const FTerraceMoved Want = CutTerracesByRoads([&Painted](int32 X, int32 Y) { return Painted(X, Y); }, Pages, *Roads, double(Field.TerraceStep), ACSCityFieldActor::TerraceRoadWork(), 0, &Extra);
	const int32 Differ = CSCityTerraceRoadMapTests_Differ(Test, What, Field.TerraceCutCellsForTest(), Want) + CSCityTerraceRoadMapTests_DifferSet(Test, What + TEXT(" (as cut)"), Field.TerraceCutMovedForTest(), Extra.CutMoved);
	Test.TestEqual(FString::Printf(TEXT("%s: the field's cut, the twin's over the maps (%d cells, %d by the cut)"), *What, Want.Num(), Extra.CutMoved.Num()), Differ, 0);
	return Differ;
}
}

// The GPU's stage reading road maps against the CPU's twin reading their mirrors, cell for cell (the cells it moves, and those the cut moved as
// cut): a road across the terrace; sloping across it; two roads one over the other at different heights (the lower slot's decides); the same
// with the second in another map, in both orders (the first network's decides); a bridge and a tunnel among ordinary roads; a road whose sides
// lie within a millimetre of the cells' middles; the second map's origin 50 km off; and random fields of levels and straight roads at any angle,
// flat and sloping, some bridges. Tiles of 144 cells and of 72.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadMapTwinTest, "PCGPlugins.CSRoadNet.City.TerraceRoadMapTwin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadMapTwinTest::RunTest(const FString& Parameters)
{
	struct FCase
	{
		FString Name;
		FCSCityTerraceRoadMapTests_Field Field;
		bool bSwapped = false;
	};
	TArray<FCase> Cases;
	{
		FCase& One = Cases.AddDefaulted_GetRef();
		One.Name = TEXT("across");
		One.Field = CSCityTerraceRoadMapTests_Base();
		CSCityTerraceRoadMapTests_Along(One.Field, 0, 220);
	}
	{
		FCase& One = Cases.AddDefaulted_GetRef();
		One.Name = TEXT("sloping");
		One.Field = CSCityTerraceRoadMapTests_Base();
		One.Field.Road(0, FVector2D(-1000.0, 11012.5), FVector2D(25000.0, 9512.5), 612.5, 160.0, -40.0);
	}
	{
		FCase& One = Cases.AddDefaulted_GetRef();
		One.Name = TEXT("one over another");
		One.Field = CSCityTerraceRoadMapTests_Base();
		CSCityTerraceRoadMapTests_Along(One.Field, 0, 220, 150.0);
		CSCityTerraceRoadMapTests_Along(One.Field, 0, 226, 0.0);
	}
	for (const bool bSwapped : { false, true })
	{
		FCase& One = Cases.AddDefaulted_GetRef();
		One.Name = bSwapped ? TEXT("two maps, the second first") : TEXT("two maps");
		One.Field = CSCityTerraceRoadMapTests_Base();
		CSCityTerraceRoadMapTests_Along(One.Field, 0, 220, 150.0);
		CSCityTerraceRoadMapTests_Along(One.Field, 1, 226, 0.0);
		One.bSwapped = bSwapped;
	}
	{
		FCase& One = Cases.AddDefaulted_GetRef();
		One.Name = TEXT("a bridge and a tunnel");
		One.Field = CSCityTerraceRoadMapTests_Base();
		CSCityTerraceRoadMapTests_Along(One.Field, 0, 150, 0.0, CSRoad::RoadMapFlag::Elevated);
		CSCityTerraceRoadMapTests_Along(One.Field, 0, 250, 0.0, CSRoad::RoadMapFlag::Tunnel);
		One.Field.Road(0, FVector2D(10012.5, -1000.0), FVector2D(10012.5, 25000.0), 412.5, 0.0, 0.0);
	}
	{
		// Its sides a hair off the cells' middles: whatever the GPU and the twin decide there, they decide the same.
		FCase& One = Cases.AddDefaulted_GetRef();
		One.Name = TEXT("sides by the middles");
		One.Field = CSCityTerraceRoadMapTests_Base();
		One.Field.Road(0, FVector2D(-1000.0, 11025.0), FVector2D(25000.0, 11025.0), 800.0005, 0.0, 0.0);
	}
	{
		FCase& One = Cases.AddDefaulted_GetRef();
		One.Name = TEXT("the second map's origin 50 km off");
		One.Field = CSCityTerraceRoadMapTests_Base();
		One.Field.Origins[1] = FVector2D(780.0, -783.0) * TerracePageCells * TerraceCellCm;
		CSCityTerraceRoadMapTests_Along(One.Field, 1, 220);
	}
	std::mt19937 Random(20261130u);
	auto Uniform = [&Random](int32 Lo, int32 Hi) { return std::uniform_int_distribution<int32>(Lo, Hi)(Random); };
	for (int32 Seed = 0; Seed < 8; Seed++)
	{
		FCase& One = Cases.AddDefaulted_GetRef();
		One.Name = FString::Printf(TEXT("random %d"), Seed);
		One.Field.Paint(0, 0, 384, 384, 0);
		for (int32 R = 0; R < 8; R++)
		{
			const int32 X0 = Uniform(0, 330);
			const int32 Y0 = Uniform(0, 330);
			One.Field.Paint(X0, Y0, X0 + Uniform(20, 140), Y0 + Uniform(20, 140), int16(Uniform(-2, 4)));
		}
		for (int32 R = 0; R < 5; R++)
		{
			const double Angle = FMath::DegreesToRadians(Uniform(0, 3599) * 0.05 + 0.013);
			const FVector2D Way(FMath::Cos(Angle), FMath::Sin(Angle));
			const FVector2D At(Uniform(40, 344) * 50.0 + 7.7, Uniform(40, 344) * 50.0 + 3.3);
			const double ZA = R % 2 == 0 ? Uniform(-2, 4) * 75.0 + Uniform(0, 1) * 20.0 : Uniform(-200, 300);
			const double ZB = R == 1 ? ZA + Uniform(-150, 150) : ZA;
			One.Field.Road(R % 3 == 2 ? 1 : 0, At - Way * 12000.0, At + Way * 12000.0, Uniform(4, 16) * 50.0 + 3.1, ZA, ZB, R == 4 ? CSRoad::RoadMapFlag::Elevated : 0u);
		}
	}
	int32 Differ = 0;
	int32 Moved = 0;
	for (const int32 TileCells : { 144, 72 })
	{
		for (const FCase& One : Cases)
		{
			int32 Cut = 0;
			Differ += CSCityTerraceRoadMapTests_Compare(*this, FString::Printf(TEXT("%s, tiles of %d cells"), *One.Name, TileCells), One.Field, TerraceCut::WorkAll, TileCells, One.bSwapped, &Cut);
			Moved += Cut;
		}
	}
	AddInfo(FString::Printf(TEXT("%d fields at two tile sizes: %d cells moved in all, %d differences"), Cases.Num(), Moved, Differ));
	TestTrue(TEXT("the fields moved something"), Moved > 0);
	return true;
}

// The twin's raster of the roads (TerraceCutRoadCellsForTest) against the map's own query, RoadMapIsRoad, on the GPU (QueryForTest's IsRoad and
// its raw height) and on the CPU (RoadMapIsRoadCpu), at every cell's middle of four pages: the same cells on a road, bit for bit; the height
// the CPU's query's bit for bit and the GPU's within 0.01 cm (bit for bit on flat roads). A road longer than the grid bins (a box past 2 km)
// is on none of them.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadMapRasterTest, "PCGPlugins.CSRoadNet.City.TerraceRoadMapRaster",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadMapRasterTest::RunTest(const FString& Parameters)
{
	FCSCityTerraceRoadMapTests_Field Field;
	Field.Paint(0, 0, 256, 256, 0);
	Field.Origins[0] = FVector2D(-6400.0, 6400.0);
	Field.Road(0, FVector2D(-500.0, 3012.5), FVector2D(13300.0, 3012.5), 612.5, 0.0, 0.0);
	Field.Road(0, FVector2D(3000.0, -800.0), FVector2D(9000.0, 14000.0), 450.0, 20.0, 180.0);
	Field.Road(0, FVector2D(-400.0, 9000.0), FVector2D(14000.0, 11000.0), 700.0, 75.0, 75.0);
	Field.Road(0, FVector2D(6000.0, 6000.0), FVector2D(7000.0, 12000.0), 300.0, 300.0, 300.0, CSRoad::RoadMapFlag::Elevated);
	// Some 3 km long: its box spans more of the grid's cells than it bins.
	Field.Road(0, FVector2D(-150000.0, 5012.5), FVector2D(150000.0, 5012.5), 500.0, 0.0, 0.0);
	FCSCityTerraceRoadMapTests_Maps Maps;
	if (!Maps.Make(*this, Field)) return false;
	const CSRoad::FRoadMapGpu& Map = *Maps.Maps[0];
	TArray<FTerraceCutNetIn> Nets;
	Nets.Add({ TEXT("A"), &Map });
	const TSharedRef<const FTerraceCutRoads> Roads = MakeTerraceCutRoads(Nets, nullptr);
	TestEqual(TEXT("the long road binned nowhere, counted"), Roads->Nets.Num() > 0 ? Roads->Nets[0].NumUnbinned : -1, 1);
	const TArray<FIntPoint> Pages = { FIntPoint(0, 0), FIntPoint(1, 0), FIntPoint(0, 1), FIntPoint(1, 1) };
	const TMap<FIntPoint, float> Raster = TerraceCutRoadCellsForTest(Pages, *Roads);
	TArray<CSRoad::FRoadMapQuery> Queries;
	TArray<FIntPoint> Cells;
	for (const FIntPoint& Page : Pages)
	{
		for (int32 I = 0; I < TerracePageCells * TerracePageCells; I++)
		{
			const FIntPoint Cell = Page * TerracePageCells + FIntPoint(I % TerracePageCells, I / TerracePageCells);
			CSRoad::FRoadMapQuery& Query = Queries.AddDefaulted_GetRef();
			Query.Point = (FVector2D(Cell) + FVector2D(0.5)) * TerraceCellCm;
			Query.Reach = 100.0;
			Cells.Add(Cell);
		}
	}
	const TArray<CSRoad::FRoadMapAnswer> Answers = Map.QueryForTest(Queries);
	if (!TestEqual(TEXT("answers"), Answers.Num(), Queries.Num())) return false;
	const CSRoad::FRoadMapMirror& Mirror = Map.GetMirror();
	const FVector2f Shift = CSRoad::RoadMapShiftOf(Mirror, FVector2D::ZeroVector);
	int32 OnRoad = 0;
	int32 Wrong = 0;
	for (int32 Q = 0; Q < Cells.Num(); Q++)
	{
		const FIntPoint& Cell = Cells[Q];
		const float* Got = Raster.Find(Cell);
		uint32 CpuRoad = CSRoad::RoadMapNone;
		float CpuZ = 0.0f;
		const FVector2f P((float(Cell.X) + 0.5f) * float(TerraceCellCm), (float(Cell.Y) + 0.5f) * float(TerraceCellCm));
		const bool bCpu = CSRoad::RoadMapIsRoadCpu(Mirror, P, Shift, CSRoad::RoadMapFlag::Elevated | CSRoad::RoadMapFlag::Tunnel, CpuRoad, CpuZ);
		const bool bGpu = Answers[Q].IsRoad != CSRoad::RoadMapNone;
		OnRoad += bGpu ? 1 : 0;
		bool bRight = (Got != nullptr) == bGpu && bCpu == bGpu;
		if (bRight && Got) bRight = *Got == CpuZ && FMath::Abs(*Got - Answers[Q].RawIsRoadZ) <= 0.01f;
		if (bRight) continue;
		if (Wrong++ < 5) AddError(FString::Printf(TEXT("cell (%d, %d): the raster %s, the CPU's query %s, the GPU's %s"), Cell.X, Cell.Y, Got ? *FString::Printf(TEXT("%.6f"), *Got) : TEXT("none"),
			bCpu ? *FString::Printf(TEXT("%.6f"), CpuZ) : TEXT("none"), bGpu ? *FString::Printf(TEXT("%.6f"), Answers[Q].RawIsRoadZ) : TEXT("none")));
	}
	AddInfo(FString::Printf(TEXT("%d cells, %d on a road"), Cells.Num(), OnRoad));
	TestEqual(TEXT("the raster, the map's queries"), Wrong, 0);
	TestTrue(TEXT("some cells on a road"), OnRoad > 1000);
	// The long road is on none of them where it alone lies (its row, west of the others).
	TestFalse(TEXT("the long road: on no cell"), Raster.Contains(FIntPoint(-100, 228)) || Raster.Contains(FIntPoint(10, 228)));
	return true;
}

// Bridges and tunnels cut nothing (the user's ruling of 11-30): a road two steps under the terrace's top right across it cuts it as an ordinary
// road, and nothing as a bridge or as a tunnel, on the GPU and in the twin; a bridge over an ordinary road leaves the cut the ordinary road's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadMapBridgesTest, "PCGPlugins.CSRoadNet.City.TerraceRoadMapBridges",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadMapBridgesTest::RunTest(const FString& Parameters)
{
	int32 Counts[3] = { 0, 0, 0 };
	const uint32 Flags[3] = { 0u, CSRoad::RoadMapFlag::Elevated, CSRoad::RoadMapFlag::Tunnel };
	const TCHAR* Names[3] = { TEXT("ordinary"), TEXT("a bridge"), TEXT("a tunnel") };
	for (int32 K = 0; K < 3; K++)
	{
		FCSCityTerraceRoadMapTests_Field Field = CSCityTerraceRoadMapTests_Base();
		CSCityTerraceRoadMapTests_Along(Field, 0, 220, 0.0, Flags[K]);
		CSCityTerraceRoadMapTests_Compare(*this, Names[K], Field, TerraceCut::WorkAll, 144, false, &Counts[K]);
		FCSCityTerraceRoadMapTests_Maps Maps;
		if (Maps.Make(*this, Field)) TestEqual(FString::Printf(TEXT("%s: cells under a road"), Names[K]), TerraceCutRoadCellsForTest(Field.Pages(), *MakeTerraceCutRoads(Maps.Nets(), nullptr)).Num() > 0, K == 0);
	}
	TestEqual(TEXT("ordinary: the north piece and its rows under the road moved (80 x 200)"), Counts[0], 80 * 200);
	TestEqual(TEXT("a bridge: nothing moved"), Counts[1], 0);
	TestEqual(TEXT("a tunnel: nothing moved"), Counts[2], 0);
	{
		FCSCityTerraceRoadMapTests_Field Field = CSCityTerraceRoadMapTests_Base();
		CSCityTerraceRoadMapTests_Along(Field, 0, 220, 300.0, CSRoad::RoadMapFlag::Elevated);
		CSCityTerraceRoadMapTests_Along(Field, 0, 220, 0.0);
		int32 Under = 0;
		CSCityTerraceRoadMapTests_Compare(*this, TEXT("a bridge over a road"), Field, TerraceCut::WorkAll, 144, false, &Under);
		TestEqual(TEXT("a bridge over a road: the road's cut"), Under, 80 * 200);
	}
	return true;
}

// A road network over a terrace (as City.TerraceRoadCutField), its cut read from its road map: the road moved a step, built once, the cut
// worked out and taken (no time passing, edits not settled, tiles left pending) is the twin's over the map as it is now, the pieces the
// moved road's as built; once edits settle (the pending tiles written) no run more and the same cells.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadMapDragRoundTest, "PCGPlugins.CSRoadNet.City.TerraceRoadMapDragRound",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadMapDragRoundTest::RunTest(const FString& Parameters)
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
	FCSCityTerraceRoadMapTests_Switches Switches;
	if (!Switches.Set(*this)) return false;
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
	const double Across = 2000.0 - Half - 600.0;
	const double Moved = -4000.0 + Half + 600.0;
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!TestNotNull(TEXT("road"), Road)) return false;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = TEXT("Medium Road");
	auto Lay = [&](double Y)
	{
		Road->Spline->SetSplinePoints({ FVector(0.0, Y, 0.0), FVector(24000.0, Y, 0.0) }, ESplineCoordinateSpace::World);
		Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
		Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	};
	Lay(Across);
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
	auto TopAt = [&](double X, double Y)
	{
		float Top = 0.0f;
		return Field->TerraceAt(FVector2D(X, Y), Top) ? double(Top) : -1e9;
	};
	auto Nets = [&]()
	{
		TArray<FTerraceCutNetIn> Out;
		if (const CSRoad::FRoadMapGpu* Map = Network->TerraceCutMap()) Out.Add({ Network->GetPathName(), Map });
		return Out;
	};
	Build();
	Network->FillGroundHeightMap();
	Field->SetTerraceInBox(FVector2D(8000.0, -4000.0), FVector2D(14000.0, 2000.0), 150.0f);
	Settle();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	if (!TestEqual(TEXT("built: a road map that cuts"), Nets().Num(), 1)) return false;
	TestEqual(TEXT("across: the north piece at the ground's level"), TopAt(11000.0, 1700.0), 0.0);
	TestEqual(TEXT("across: the south piece kept"), TopAt(11000.0, -3800.0), 150.0);
	CSCityTerraceRoadMapTests_FieldSame(*this, TEXT("across"), *Field, Nets());

	// A step: built once, a tile a batch (the rest pending), the cut taken at once.
	Network->MaxTilesPerBatch = 1;
	Lay(Moved);
	Build();
	Field->SettleTerracesForTest();
	TestTrue(TEXT("moved: edits not settled yet"), Network->IsPreviewPending());
	if (Network->PendingTiles == 0) AddWarning(TEXT("moved: no road tile left pending (the pending case is not covered)"));
	TestEqual(TEXT("moved: the south piece at the ground's level"), TopAt(11000.0, -3700.0), 0.0);
	TestEqual(TEXT("moved: the north piece kept"), TopAt(11000.0, 1700.0), 150.0);
	CSCityTerraceRoadMapTests_FieldSame(*this, TEXT("moved, this round"), *Field, Nets());
	TestFalse(TEXT("moved: the cut is not stale"), Field->CutStaleForTest());

	// Edits settle, the pending tiles written: no run of the cut more, the same cells.
	const uint32 Runs = Field->OutlineRunsForTest();
	const TMap<FIntPoint, int16> Cut = Field->TerraceCutCellsForTest();
	const double Start = FPlatformTime::Seconds();
	for (int32 Round = 0; Round < 400 && (Network->IsPreviewPending() || Network->PendingTiles > 0 || FPlatformTime::Seconds() - Start < 0.5); Round++)
	{
		FPlatformProcess::Sleep(0.005f);
		Network->Tick(0.0f);
		FTSTicker::GetCoreTicker().Tick(0.0f);
		FlushRenderingCommands();
	}
	Network->FinishWrites();
	Field->SettleTerracesForTest();
	TestFalse(TEXT("settled: edits settled"), Network->IsPreviewPending());
	TestEqual(TEXT("settled: no run of the cut more"), Field->OutlineRunsForTest(), Runs);
	TestTrue(TEXT("settled: the same cells"), Field->TerraceCutCellsForTest().OrderIndependentCompareEqual(Cut));
	CSCityTerraceRoadMapTests_FieldSame(*this, TEXT("settled"), *Field, Nets());
	return true;
}

// The networks that cut, in their order, and the gate: a network's map cuts only with bBatchBuildings and bBuildGround on; two maps' roads
// one above the other, the first's on the terrace's top over the terrace alone (past it, over the ground, it would cut the ground), the
// second's at the ground's level right across it (two steps under its top): the first network's decides where both have a road, so nothing
// is cut; the order swapped, the second's, and the terrace is cut; the field's cut the twin's either way.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadMapNetworksTest, "PCGPlugins.CSRoadNet.City.TerraceRoadMapNetworks",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadMapNetworksTest::RunTest(const FString& Parameters)
{
	FCSCityTerraceRoadMapTests_Switches Switches;
	if (!Switches.Set(*this)) return false;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	{
		ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
		if (!TestNotNull(TEXT("network"), Network)) return false;
		Network->bBatchBuildings = true;
		Network->Lots.BaseSide = 400.0f; // the default base box (a square about the roads) only as wide as these roads need
		Network->bBuildGround = true;
		const CSRoad::FRoadMapGpu* Map = &Network->EnsureRoadMapForTest();
		TestTrue(TEXT("the gate: its map cuts"), Network->TerraceCutMap() == Map);
		Network->bBuildGround = false;
		TestNull(TEXT("the gate: no ground, no cut"), Network->TerraceCutMap());
		Network->bBuildGround = true;
		Network->bBatchBuildings = false;
		TestNull(TEXT("the gate: no batch buildings, no cut"), Network->TerraceCutMap());
		World->DestroyActor(Network);
	}
	FCSCityTerraceRoadMapTests_Field Plan = CSCityTerraceRoadMapTests_Base();
	CSCityTerraceRoadMapTests_Along(Plan, 0, 220, 150.0, 0u, 100.0 * TerraceCellCm, 300.0 * TerraceCellCm);
	CSCityTerraceRoadMapTests_Along(Plan, 1, 220, 0.0);
	FCSCityTerraceRoadMapTests_Maps Maps;
	if (!Maps.Make(*this, Plan)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Field->TerraceTileCellsForTest = 72;
	// Held by the hook (the field's ticker may ask after the test).
	TSharedRef<bool> bSwapped = MakeShared<bool>(false);
	Field->CutMapsForTest = [A = Maps.Maps[0], B = Maps.Maps[1], bSwapped](TArray<FTerraceCutNetIn>& Out)
	{
		Out.Add({ TEXT("A"), A.Get() });
		Out.Add({ TEXT("B"), B.Get() });
		if (*bSwapped) Out.Swap(0, 1);
	};
	Field->SetTerraceInBox(FVector2D(0.0, 0.0), FVector2D(400.0, 400.0) * TerraceCellCm, 0.0f);
	Field->SetTerraceInBox(FVector2D(100.0, 100.0) * TerraceCellCm, FVector2D(300.0, 300.0) * TerraceCellCm, 150.0f);
	Field->TerraceChains();
	Field->SettleTerracesForTest();
	TestEqual(TEXT("the first on the top: nothing cut"), Field->TerraceCutCellsForTest().Num(), 0);
	CSCityTerraceRoadMapTests_FieldSame(*this, TEXT("in order"), *Field, Maps.Nets(false));
	*bSwapped = true;
	Field->RoadsChanged(FBox2D(FVector2D(-1.0e6), FVector2D(1.0e6)));
	Field->SettleTerracesForTest();
	TestTrue(TEXT("the second first: the terrace cut"), Field->TerraceCutCellsForTest().Num() > 0);
	CSCityTerraceRoadMapTests_FieldSame(*this, TEXT("swapped"), *Field, Maps.Nets(true));
	return true;
}

// A road's change alone waits for the road maps' mirrors: written and told with the mirror behind, no run starts and the cut stays stale; the
// mirror caught up, a bounded run starts and is taken, the twin's; with the wait at nothing, a run starts at once over every page; a notice
// with no map changed starts none and leaves the cut fresh.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadMapWaitTest, "PCGPlugins.CSRoadNet.City.TerraceRoadMapWait",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadMapWaitTest::RunTest(const FString& Parameters)
{
	FCSCityTerraceRoadMapTests_Switches Switches;
	if (!Switches.Set(*this)) return false;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	// 12 x 12 pages (bounded stages fit), a terrace in page (9, 2), a road along y across it.
	FCSCityTerraceRoadMapTests_Field Plan;
	Plan.Road(0, FVector2D(61525.0, 12500.0), FVector2D(61525.0, 20500.0), 312.5, 0.0, 0.0);
	FCSCityTerraceRoadMapTests_Maps Maps;
	if (!Maps.Make(*this, Plan)) return false;
	CSRoad::FRoadMapGpu& Map = *Maps.Maps[0];
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Field->TerraceTileCellsForTest = 72;
	Field->CutMapsForTest = [Held = Maps.Maps[0]](TArray<FTerraceCutNetIn>& Out) { Out.Add({ TEXT("A"), Held.Get() }); };
	const double Cm = TerraceCellCm;
	Field->SetTerraceInBox(FVector2D(0.0, 0.0), FVector2D(12.0 * TerracePageCells * Cm), 0.0f);
	Field->SetTerraceInBox(FVector2D(1200.0, 300.0) * Cm, FVector2D(1260.0, 360.0) * Cm, 150.0f);
	Field->TerraceChains();
	Field->SettleTerracesForTest();
	TArray<FTerraceCutNetIn> Nets;
	Nets.Add({ TEXT("A"), &Map });
	CSCityTerraceRoadMapTests_FieldSame(*this, TEXT("painted"), *Field, Nets);
	TestTrue(TEXT("painted: the road cuts the terrace"), Field->TerraceCutCellsForTest().Num() > 0);
	const FBox2D Box(FVector2D(50000.0, 10000.0), FVector2D(70000.0, 25000.0));
	auto Move = [&](double X)
	{
		CSRoad::FRoadMapSyntheticRoad Moved = Plan.Roads[0][0];
		Moved.Start.X = X;
		Moved.End.X = X;
		Map.WriteSyntheticForTest({ Moved });
	};
	// Behind: no run.
	uint32 Runs = Field->OutlineRunsForTest();
	Move(61725.0);
	Field->RoadsChanged(Box);
	ACSCityFieldActor::IsReadbackPending(World);
	TestEqual(TEXT("the mirror behind: no run"), Field->OutlineRunsForTest(), Runs);
	TestTrue(TEXT("the mirror behind: the cut stale"), Field->CutStaleForTest());
	// Caught up: a bounded run.
	const uint32 Bounded = Field->BoundRunsStartedForTest();
	Map.CatchUpMirror();
	ACSCityFieldActor::IsReadbackPending(World);
	TestEqual(TEXT("caught up: a run"), Field->OutlineRunsForTest(), Runs + 1);
	TestEqual(TEXT("caught up: bounded"), Field->BoundRunsStartedForTest(), Bounded + 1);
	Field->SettleTerracesForTest();
	CSCityTerraceRoadMapTests_FieldSame(*this, TEXT("caught up"), *Field, Nets);
	// No wait: at once, over every page.
	Field->RoadRunWaitSecondsForTest = 0.0;
	Runs = Field->OutlineRunsForTest();
	Move(61925.0);
	Field->RoadsChanged(Box);
	ACSCityFieldActor::IsReadbackPending(World);
	TestEqual(TEXT("no wait: a run at once"), Field->OutlineRunsForTest(), Runs + 1);
	TestEqual(TEXT("no wait: over every page"), Field->BoundRunsStartedForTest(), Bounded + 1);
	Field->RoadRunWaitSecondsForTest = -1.0;
	Field->SettleTerracesForTest();
	CSCityTerraceRoadMapTests_FieldSame(*this, TEXT("no wait"), *Field, Nets);
	// A notice with nothing changed: no run.
	Runs = Field->OutlineRunsForTest();
	Field->RoadsChanged(Box);
	ACSCityFieldActor::IsReadbackPending(World);
	TestEqual(TEXT("nothing changed: no run"), Field->OutlineRunsForTest(), Runs);
	TestFalse(TEXT("nothing changed: the cut fresh"), Field->CutStaleForTest());
	return true;
}

// ChangedRoadsBox (CSCityTerraceCut.h): 300 random edits of a map's roads (moved, put in, taken out, made a bridge, written again the same);
// after each the roads made from the last ones (the change log's slots) are those made anew, slot for slot; every cell whose road or height
// differs between before and after lies in the box; a road written again the same, an empty box; the networks in another order, or another
// map, false.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadCutRoadsBoxTest, "PCGPlugins.CSRoadNet.City.TerraceRoadCutRoadsBox",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadCutRoadsBoxTest::RunTest(const FString& Parameters)
{
	std::mt19937 Random(1130u);
	auto Uniform = [&Random](int32 Lo, int32 Hi) { return std::uniform_int_distribution<int32>(Lo, Hi)(Random); };
	FCSCityTerraceRoadMapTests_Field Field;
	auto RandomRoad = [&]()
	{
		const double Angle = FMath::DegreesToRadians(double(Uniform(0, 359)));
		const FVector2D At(Uniform(20, 750) * 50.0 + 7.0, Uniform(20, 750) * 50.0 + 3.0);
		const FVector2D Way = FVector2D(FMath::Cos(Angle), FMath::Sin(Angle)) * Uniform(10, 80) * 50.0;
		CSRoad::FRoadMapSyntheticRoad Road = Field.Road(0, At - Way, At + Way, Uniform(3, 9) * 50.0 + 12.5, Uniform(-2, 3) * 75.0, Uniform(-2, 3) * 75.0);
		Field.Roads[0].Pop();
		return Road;
	};
	TArray<CSRoad::FRoadMapSyntheticRoad> Live;
	for (int32 R = 0; R < 24; R++) Live.Add(RandomRoad());
	const TSharedRef<CSRoad::FRoadMapGpu> Map = MakeShared<CSRoad::FRoadMapGpu>(FVector2D::ZeroVector);
	Map->WriteSyntheticForTest(Live);
	if (!TestTrue(TEXT("the mirror"), Map->CatchUpMirror())) return false;
	TArray<FTerraceCutNetIn> Nets;
	Nets.Add({ TEXT("A"), &Map.Get() });
	TSharedRef<const FTerraceCutRoads> Last = MakeTerraceCutRoads(Nets, nullptr);
	TArray<FIntPoint> Pages;
	for (int32 Y = 0; Y < 6; Y++) for (int32 X = 0; X < 6; X++) Pages.Add(FIntPoint(X, Y));
	TSet<FIntPoint> PageSet;
	PageSet.Append(Pages);
	TMap<FIntPoint, float> LastCells = TerraceCutRoadCellsForTest(Pages, *Last);
	int32 Wrong = 0;
	int32 Same = 0;
	for (int32 Edit = 0; Edit < 300; Edit++)
	{
		const int32 Kind = Uniform(0, 4);
		TArray<CSRoad::FRoadMapSyntheticRoad> Put;
		TArray<uint64> Remove;
		const int32 Pick = Uniform(0, Live.Num() - 1);
		if (Kind == 0 && Live.Num() > 0)
		{
			CSRoad::FRoadMapSyntheticRoad Moved = RandomRoad();
			Moved.Key = Live[Pick].Key;
			Moved.StartNode = Live[Pick].StartNode;
			Moved.EndNode = Live[Pick].EndNode;
			Live[Pick] = Moved;
			Put.Add(Moved);
		}
		else if (Kind == 1 || Live.Num() < 4)
		{
			Live.Add(RandomRoad());
			Put.Add(Live.Last());
		}
		else if (Kind == 2)
		{
			Remove.Add(Live[Pick].Key);
			Live.RemoveAt(Pick);
		}
		else if (Kind == 3)
		{
			Live[Pick].Flags ^= CSRoad::RoadMapFlag::Elevated;
			Put.Add(Live[Pick]);
		}
		else Put.Add(Live[Pick]);
		Map->WriteSyntheticForTest(Put, Remove);
		Map->CatchUpMirror();
		const TSharedRef<const FTerraceCutRoads> Now = MakeTerraceCutRoads(Nets, &Last.Get());
		const TSharedRef<const FTerraceCutRoads> Anew = MakeTerraceCutRoads(Nets, nullptr);
		bool bSlots = Now->Nets.Num() == 1 && Anew->Nets.Num() == 1 && Now->Nets[0].Slots.Num() == Anew->Nets[0].Slots.Num();
		for (int32 Slot = 0; bSlots && Slot < Now->Nets[0].Slots.Num(); Slot++)
		{
			const FTerraceCutRoadRecord* A = Now->Nets[0].Slots[Slot].Get();
			const FTerraceCutRoadRecord* B = Anew->Nets[0].Slots[Slot].Get();
			bSlots = (A == nullptr) == (B == nullptr) && (!A || FMemory::Memcmp(A->Rows, B->Rows, sizeof(A->Rows)) == 0);
		}
		FBox2D Box;
		const bool bTold = ChangedRoadsBox(*Last, *Now, PageSet, Box);
		const TMap<FIntPoint, float> NowCells = TerraceCutRoadCellsForTest(Pages, *Now);
		int32 Outside = 0;
		auto Check = [&](const FIntPoint& Cell)
		{
			const float* A = LastCells.Find(Cell);
			const float* B = NowCells.Find(Cell);
			if ((A == nullptr) == (B == nullptr) && (!A || *A == *B)) return;
			const FVector2D Middle = (FVector2D(Cell) + FVector2D(0.5)) * TerraceCellCm;
			if (!Box.bIsValid || !Box.ExpandBy(1.0).IsInsideOrOn(Middle)) Outside++;
		};
		for (const TPair<FIntPoint, float>& Pair : LastCells) Check(Pair.Key);
		for (const TPair<FIntPoint, float>& Pair : NowCells) Check(Pair.Key);
		if (Kind == 4 && Box.bIsValid && Wrong++ < 3) AddError(FString::Printf(TEXT("edit %d: written again the same, yet a box"), Edit));
		if (Kind == 4) Same++;
		if ((!bSlots || !bTold || Outside > 0) && Wrong++ < 3) AddError(FString::Printf(TEXT("edit %d (kind %d): made from the last %s, told %s, %d cells changed outside the box"), Edit, Kind,
			bSlots ? TEXT("as anew") : TEXT("not as anew"), bTold ? TEXT("yes") : TEXT("no"), Outside));
		Last = Now;
		LastCells = NowCells;
	}
	TestEqual(TEXT("300 edits: made from the last as anew, every cell changed within the box"), Wrong, 0);
	TestTrue(TEXT("some written again the same"), Same > 10);
	{
		const TSharedRef<CSRoad::FRoadMapGpu> Other = MakeShared<CSRoad::FRoadMapGpu>(FVector2D::ZeroVector);
		Other->WriteSyntheticForTest(Live);
		Other->CatchUpMirror();
		TArray<FTerraceCutNetIn> Two = Nets;
		Two.Add({ TEXT("B"), &Other.Get() });
		TArray<FTerraceCutNetIn> Swapped = { Two[1], Two[0] };
		FBox2D Box;
		TestFalse(TEXT("the networks in another order: not told"), ChangedRoadsBox(*MakeTerraceCutRoads(Two, nullptr), *MakeTerraceCutRoads(Swapped, nullptr), PageSet, Box));
		TArray<FTerraceCutNetIn> OtherMap;
		OtherMap.Add({ TEXT("A"), &Other.Get() });
		TestFalse(TEXT("another map: not told"), ChangedRoadsBox(*Last, *MakeTerraceCutRoads(OtherMap, nullptr), PageSet, Box));
	}
	return true;
}

// The field's own runs on the GPU reading a road map (CSCity.TerraceRoadCutBound 1): a random field of 12 x 12 pages, 8 roads, 24 moves, each
// a road's change alone; after each the field's cut (the cells it moves, and those the cut moved as cut) is the twin's over the map's mirror,
// and every 8 moves the tiles it keeps are those worked out anew. Every bounded run started is taken or let go of; at least a quarter of the
// moves bounded and taken (as City.TerraceRoadCutBound has it).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadMapBoundTest, "PCGPlugins.CSRoadNet.City.TerraceRoadMapBound",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadMapBoundTest::RunTest(const FString& Parameters)
{
	FCSCityTerraceRoadMapTests_Switches Switches;
	if (!Switches.Set(*this)) return false;
	std::mt19937 Random(20261126u);
	auto Uniform = [&Random](int32 Lo, int32 Hi) { return std::uniform_int_distribution<int32>(Lo, Hi)(Random); };
	const int32 N = 12 * TerracePageCells;
	const double Cm = TerraceCellCm;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Field->TerraceTileCellsForTest = 72;
	Field->SetTerraceInBox(FVector2D(0.0, 0.0), FVector2D(N * Cm, N * Cm), 0.0f);
	const int16 Levels[5] = { -2, -1, 1, 2, 3 };
	for (int32 T = 0; T < 18; T++)
	{
		const FIntPoint Size(Uniform(20, 140), Uniform(20, 140));
		const FIntPoint Lo(Uniform(24, N - 24 - Size.X), Uniform(24, N - 24 - Size.Y));
		Field->SetTerraceInBox(FVector2D(Lo) * Cm, FVector2D(Lo + Size) * Cm, float(Levels[Uniform(0, 4)]) * Field->TerraceStep);
	}
	// A terrace two steps up with the ground round it, which the first road (below) crosses right through: the roads cut something as painted,
	// whatever the random ones do.
	Field->SetTerraceInBox(FVector2D(640.0) * Cm, FVector2D(880.0) * Cm, 0.0f);
	Field->SetTerraceInBox(FVector2D(700.0) * Cm, FVector2D(820.0) * Cm, 2.0f * Field->TerraceStep);
	// Roads along x, along y and at 45 degrees in turn, their sides a quarter cell off the cells' sides, all at the ground's level but the last
	// (two steps up: it cuts the ground, whose regions are every page).
	FCSCityTerraceRoadMapTests_Field Plan;
	auto Laid = [&](int32 Kind, int32 Across, int32 From, int32 To, int32 HalfCells, double Z)
	{
		const double Mid = Across * Cm + 25.0;
		const double Width = HalfCells * Cm + 12.5;
		CSRoad::FRoadMapSyntheticRoad Out;
		if (Kind == 0) Out = Plan.Road(0, FVector2D(From * Cm, Mid), FVector2D(To * Cm, Mid), Width, Z, Z);
		else if (Kind == 1) Out = Plan.Road(0, FVector2D(Mid, From * Cm), FVector2D(Mid, To * Cm), Width, Z, Z);
		else Out = Plan.Road(0, FVector2D(From * Cm, From * Cm - Mid), FVector2D(To * Cm, To * Cm - Mid), Width * UE_INV_SQRT_2, Z, Z);
		Plan.Roads[0].Pop();
		return Out;
	};
	struct FRoad
	{
		int32 Kind = 0;
		int32 Across = 0;
		int32 From = 0;
		int32 To = 0;
		int32 Half = 0;
		double Z = 0.0;
		uint64 Key = 0;
	};
	TArray<FRoad> Roads;
	for (int32 R = 0; R < 8; R++)
	{
		FRoad& Road = Roads.AddDefaulted_GetRef();
		Road.Kind = R % 3;
		Road.Half = Uniform(3, 8);
		Road.Z = R == 7 ? 150.0 : 0.0;
		const int32 Length = Uniform(60, 120);
		Road.From = Uniform(40, N - 40 - Length);
		Road.To = Road.From + Length;
		Road.Across = Road.Kind == 2 ? Uniform(-N / 4, N / 4) : Uniform(40, N - 40);
	}
	// The first (along x, at the ground's level) right across the terrace above, its ends on the ground round it.
	Roads[0].Across = 760;
	Roads[0].From = 660;
	Roads[0].To = 860;
	Roads[0].Half = 5;
	const TSharedRef<CSRoad::FRoadMapGpu> Map = MakeShared<CSRoad::FRoadMapGpu>(FVector2D::ZeroVector);
	auto Write = [&](FRoad& Road)
	{
		CSRoad::FRoadMapSyntheticRoad One = Laid(Road.Kind, Road.Across, Road.From, Road.To, Road.Half, Road.Z);
		if (Road.Key == 0) Road.Key = One.Key;
		One.Key = Road.Key;
		One.StartNode = 1000000 + Road.Key * 2;
		One.EndNode = One.StartNode + 1;
		Map->WriteSyntheticForTest({ One });
	};
	for (FRoad& Road : Roads) Write(Road);
	Map->CatchUpMirror();
	Field->CutMapsForTest = [Map](TArray<FTerraceCutNetIn>& Out) { Out.Add({ TEXT("A"), &Map.Get() }); };
	Field->TerraceChains();
	Field->SettleTerracesForTest();
	TArray<FTerraceCutNetIn> Nets;
	Nets.Add({ TEXT("A"), &Map.Get() });
	int32 Differ = CSCityTerraceRoadMapTests_FieldSame(*this, TEXT("painted"), *Field, Nets);
	TestTrue(TEXT("painted: the roads cut something"), Field->TerraceCutCellsForTest().Num() > 0);
	int32 Moves = 0;
	for (int32 Move = 0; Move < 24; Move++)
	{
		FRoad& Road = Roads[Uniform(0, Roads.Num() - 1)];
		const FIntPoint Offset(Uniform(-12, 12), Uniform(-12, 12));
		if (Offset == FIntPoint::ZeroValue) continue;
		FRoad Moved = Road;
		if (Moved.Kind == 0)
		{
			Moved.Across += Offset.Y;
			Moved.From += Offset.X;
			Moved.To += Offset.X;
		}
		else if (Moved.Kind == 1)
		{
			Moved.Across += Offset.X;
			Moved.From += Offset.Y;
			Moved.To += Offset.Y;
		}
		else
		{
			Moved.Across += Offset.X - Offset.Y;
			Moved.From += Offset.X;
			Moved.To += Offset.X;
		}
		if (FMath::Min(Moved.From, Moved.To) < 24 || FMath::Max(Moved.From, Moved.To) > N - 24 || (Moved.Kind != 2 && (Moved.Across < 24 || Moved.Across > N - 24))) continue;
		Road = Moved;
		Moves++;
		Write(Road);
		Field->RoadsChanged(FBox2D(FVector2D(0.0), FVector2D(N * Cm)));
		Field->SettleTerracesForTest();
		const FString What = FString::Printf(TEXT("move %d"), Move);
		Differ += CSCityTerraceRoadMapTests_FieldSame(*this, What, *Field, Nets);
		if (Move % 8 != 7) continue;
		const FTerraceTileCache* Kept = Field->TerraceTilesForTest();
		if (!TestNotNull(*(What + TEXT(": the tiles kept")), Kept)) continue;
		FTerraceTileCache Fresh(Kept->GetTileCells());
		FString Error;
		if (!CSCityTerraceGpuTestUtils::WorkOutAnew(CSCityTerraceGpuTestUtils::PaintedCells(*Field), Fresh, Error))
		{
			AddError(FString::Printf(TEXT("%s: worked out anew: %s"), *What, *Error));
			continue;
		}
		TSet<FIntPoint> Keys;
		Keys.Append(Kept->Keys());
		Keys.Append(Fresh.Keys());
		int32 Tiles = 0;
		for (const FIntPoint& Key : Keys)
		{
			const FTerraceTile* A = Kept->Find(Key);
			const FTerraceTile* B = Fresh.Find(Key);
			if ((A && B && A->Same(*B)) || (!A && !B)) continue;
			if (Tiles++ < 3) AddError(FString::Printf(TEXT("%s: terrace tile (%d, %d) kept differs from the one worked out anew"), *What, Key.X, Key.Y));
		}
		TestEqual(*(What + TEXT(": the tiles kept, those worked out anew")), Tiles, 0);
	}
	const int32 Started = int32(Field->BoundRunsStartedForTest());
	const int32 Taken = int32(Field->BoundRunsTakenForTest());
	const int32 Dropped = int32(Field->BoundRunsDroppedForTest());
	AddInfo(FString::Printf(TEXT("%d moves: %d bounded runs started, %d taken, %d let go of; %d differences"), Moves, Started, Taken, Dropped, Differ));
	TestEqual(TEXT("every bounded run started taken or let go of"), Started, Taken + Dropped);
	TestTrue(TEXT("at least a quarter of the moves bounded and taken"), Taken >= 6);
	TestFalse(TEXT("settled: the cut is not stale"), Field->CutStaleForTest());
	return true;
}

#endif
