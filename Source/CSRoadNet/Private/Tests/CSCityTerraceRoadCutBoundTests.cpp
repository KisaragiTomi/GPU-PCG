#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceCut.h"
#include "CSCityTerraceGpuTestUtils.h"
#include "CSCityTerraceTiles.h"
#include "CSCityTerraceTilesGpu.h"
#include "CSRoadMapGpu.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "Misc/ScopeExit.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/UnrealType.h"

#include <random>

// CityEditGpu wave 9 T8 (CSCityTerraceCut.h's "Bounded"): a road's change alone works the roads' stage out over the pages round what changed,
// cell for cell as over every page. The CPU's twin so bounded, merged into the cut as it was, against the twin over every page, 24 roads moved
// on a random field; the field's own runs on the GPU against the twin over every page, 24 moves, its tiles against tiles worked out anew; the
// cases that work over every page instead (a region past the layout with a piece dropped, a cut past the reach, too many pages, the roads in
// another order, another step); and the stage's raster 50 km from the origin against the twin's, and against the same field at the origin.
// CityEditGpu C3: the roads that cut are road maps'. A field's roads are straight synthetic roads (CSRoad::FRoadMapSyntheticRoad) whose corners
// are those of the quads they stand for; what changed is ChangedRoadsBox's between the roads before and after (on the CPU their records made on
// the CPU, a road moved its slot made again as a map's update makes it; on the GPU maps of the tests' own and their mirrors), and the roads in
// another order are the networks in another order.

namespace
{
using namespace CSCity;

// A synthetic road given the key Key, its nodes its own.
CSRoad::FRoadMapSyntheticRoad CSCityTerraceRoadCutBoundTests_Keyed(CSRoad::FRoadMapSyntheticRoad Road, uint64 Key)
{
	Road.Key = Key;
	Road.StartNode = 1000000 + Key * 2;
	Road.EndNode = Road.StartNode + 1;
	return Road;
}

// A synthetic road's box (world cm): its corners'.
FBox2D CSCityTerraceRoadCutBoundTests_BoxOf(const CSRoad::FRoadMapSyntheticRoad& Road)
{
	const FVector2D A(Road.Start);
	const FVector2D B(Road.End);
	const FVector2D Side = FVector2D(A.Y - B.Y, B.X - A.X).GetSafeNormal() * Road.HalfWidth;
	FBox2D Out(ForceInit);
	Out += A - Side;
	Out += A + Side;
	Out += B - Side;
	Out += B + Side;
	return Out;
}

// Roads as one network's road map would hold them (its origin the world's), put into Out as the network Who whose map is at Serial: their
// records made on the CPU, each one's slot its index.
void CSCityTerraceRoadCutBoundTests_AddNet(FTerraceCutRoads& Out, const FString& Who, CSRoad::FRoadMapSerial Serial, TConstArrayView<CSRoad::FRoadMapSyntheticRoad> Roads)
{
	TArray<TArray<FVector4f>> Records;
	for (const CSRoad::FRoadMapSyntheticRoad& Road : Roads) Records.Add(CSRoad::RoadMapSyntheticRecordForTest(Road, FVector2D::ZeroVector));
	AddTerraceCutRoadsForTest(Out, Who, FVector2D::ZeroVector, Serial, Records);
}

// A straight flat road of a random field, laid so that no cell's middle lies on its sides or its ends (the GPU and the twin then take the same
// cells whatever their arithmetic): along x (Kind 0) or y (1), its middle on a row (column) of the cells' middles and its sides a quarter cell
// off the cells' sides; or at 45 degrees (2), y = x - C with C a half cell off the middles' diagonals, its ends on x + y a half cell off theirs.
struct FCSCityTerraceRoadCutBoundTests_Road
{
	int32 Kind = 0;
	// Along x its middle row, along y its middle column (the middle a cell's middle); at 45 degrees C = Across x 50 + 25 cm.
	int32 Across = 0;
	// Its ends (cells): x along x and at 45 degrees, y along y.
	int32 From = 0;
	int32 To = 0;
	// Its half width: Half x 50 + 12.5 cm.
	int32 Half = 0;
	double Z = 0.0;

	// The road as a straight synthetic road (world cm), its key Key: its middle from its one end to the other, Half x 50 + 12.5 cm either side;
	// at 45 degrees its middle on y = x - C from x = From x 50 to To x 50, its sides y - x = -C -+ Half x 50 + 12.5 (so its half width that
	// over the square root of two): the corners of the quad it stands for.
	CSRoad::FRoadMapSyntheticRoad Synthetic(uint64 Key) const
	{
		const double Cm = TerraceCellCm;
		const double Width = Half * Cm + 12.5;
		const double Mid = Across * Cm + 25.0;
		const double A = From * Cm;
		const double B = To * Cm;
		CSRoad::FRoadMapSyntheticRoad Out;
		Out.HalfWidth = Width;
		if (Kind == 0)
		{
			Out.Start = FVector(A, Mid, Z);
			Out.End = FVector(B, Mid, Z);
		}
		else if (Kind == 1)
		{
			Out.Start = FVector(Mid, A, Z);
			Out.End = FVector(Mid, B, Z);
		}
		else
		{
			Out.Start = FVector(A, A - Mid, Z);
			Out.End = FVector(B, B - Mid, Z);
			Out.HalfWidth = Width * UE_INV_SQRT_2;
		}
		return CSCityTerraceRoadCutBoundTests_Keyed(Out, Key);
	}

	FBox2D Box() const
	{
		return CSCityTerraceRoadCutBoundTests_BoxOf(Synthetic(0));
	}

	// The same road Offset cells over.
	FCSCityTerraceRoadCutBoundTests_Road Moved(const FIntPoint& Offset) const
	{
		FCSCityTerraceRoadCutBoundTests_Road Out = *this;
		if (Kind == 0)
		{
			Out.Across += Offset.Y;
			Out.From += Offset.X;
			Out.To += Offset.X;
		}
		else if (Kind == 1)
		{
			Out.Across += Offset.X;
			Out.From += Offset.Y;
			Out.To += Offset.Y;
		}
		else
		{
			Out.Across += Offset.X - Offset.Y;
			Out.From += Offset.X;
			Out.To += Offset.X;
		}
		return Out;
	}
};

// A field: the ground (level 0) over Cells x Cells cells from the origin, terraces over it (cells Lo to Hi, Hi not in), roads.
struct FCSCityTerraceRoadCutBoundTests_Plan
{
	struct FTerrace
	{
		FIntPoint Lo = FIntPoint::ZeroValue;
		FIntPoint Hi = FIntPoint::ZeroValue;
		int16 Level = 0;
	};
	int32 Cells = 0;
	TArray<FTerrace> Terraces;
	TArray<FCSCityTerraceRoadCutBoundTests_Road> Roads;
	// Roads besides those, after them (straight synthetic roads, world cm; their keys Synthetic's).
	TArray<CSRoad::FRoadMapSyntheticRoad> Extra;

	// The roads as straight synthetic roads, as asked: the roads' (road I's key I + 1), then Extra's (J's key 1001 + J).
	TArray<CSRoad::FRoadMapSyntheticRoad> Synthetic(bool bRoads = true, bool bExtra = true) const
	{
		TArray<CSRoad::FRoadMapSyntheticRoad> Out;
		if (bRoads) for (int32 I = 0; I < Roads.Num(); I++) Out.Add(Roads[I].Synthetic(uint64(I) + 1));
		if (bExtra) for (int32 J = 0; J < Extra.Num(); J++) Out.Add(CSCityTerraceRoadCutBoundTests_Keyed(Extra[J], uint64(J) + 1001));
		return Out;
	}

	// The roads as a run takes them of one network's road map at Serial: Synthetic's records made on the CPU, each one's slot its index.
	TSharedRef<FTerraceCutRoads> CutRoads(CSRoad::FRoadMapSerial Serial = CSRoad::FRoadMapSerial(1) << 32) const
	{
		const TSharedRef<FTerraceCutRoads> Out = MakeShared<FTerraceCutRoads>();
		CSCityTerraceRoadCutBoundTests_AddNet(*Out, TEXT("A"), Serial, Synthetic());
		return Out;
	}

	// The cells as painted, row by row.
	TArray<int16> Paint() const
	{
		TArray<int16> Out;
		Out.Init(0, Cells * Cells);
		for (const FTerrace& Terrace : Terraces)
		{
			for (int32 Y = FMath::Max(Terrace.Lo.Y, 0); Y < FMath::Min(Terrace.Hi.Y, Cells); Y++)
			{
				for (int32 X = FMath::Max(Terrace.Lo.X, 0); X < FMath::Min(Terrace.Hi.X, Cells); X++) Out[Y * Cells + X] = Terrace.Level;
			}
		}
		return Out;
	}

	TArray<FIntPoint> Pages() const
	{
		TArray<FIntPoint> Out;
		const int32 Side = FMath::DivideAndRoundUp(Cells, TerracePageCells);
		for (int32 Y = 0; Y < Side; Y++) for (int32 X = 0; X < Side; X++) Out.Add(FIntPoint(X, Y));
		return Out;
	}

	// Whether a road keeps Margin cells off the field's sides.
	bool Inside(const FCSCityTerraceRoadCutBoundTests_Road& Road, int32 Margin) const
	{
		const FBox2D Box = Road.Box();
		const double Lo = Margin * TerraceCellCm;
		const double Hi = (Cells - Margin) * TerraceCellCm;
		return Box.Min.X >= Lo && Box.Min.Y >= Lo && Box.Max.X <= Hi && Box.Max.Y <= Hi;
	}
};

// The roads Old (one network's) after an update of its map that wrote Road alone, into slot Slot: that slot's record made again (empty where
// the road cuts nothing), the other slots' shared, the serial the next.
TSharedRef<const FTerraceCutRoads> CSCityTerraceRoadCutBoundTests_Rewrite(const FTerraceCutRoads& Old, int32 Slot, const CSRoad::FRoadMapSyntheticRoad& Road)
{
	const TSharedRef<FTerraceCutRoads> Out = MakeShared<FTerraceCutRoads>(Old);
	FTerraceCutRoadsNet& Net = Out->Nets[0];
	FTerraceCutRoads One;
	CSCityTerraceRoadCutBoundTests_AddNet(One, Net.Who, Net.Serial, { Road });
	if (Net.Slots.Num() <= Slot) Net.Slots.SetNum(Slot + 1);
	Net.Slots[Slot] = One.Nets[0].Slots[0];
	Net.Serial++;
	Net.NumRoads = 0;
	for (const TSharedPtr<const FTerraceCutRoadRecord>& Record : Net.Slots) Net.NumRoads += Record ? 1 : 0;
	return Out;
}

// A plan's roads (Synthetic) written to a road map of their own whose origin is Origin (world cm, a page's corner), its mirror caught up (null:
// it did not catch up).
TSharedPtr<CSRoad::FRoadMapGpu> CSCityTerraceRoadCutBoundTests_Map(const FCSCityTerraceRoadCutBoundTests_Plan& Plan, const FVector2D& Origin = FVector2D::ZeroVector)
{
	const TSharedRef<CSRoad::FRoadMapGpu> Out = MakeShared<CSRoad::FRoadMapGpu>(Origin);
	const TArray<CSRoad::FRoadMapSyntheticRoad> Roads = Plan.Synthetic();
	if (Roads.Num() > 0) Out->WriteSyntheticForTest(Roads);
	if (!Out->CatchUpMirror()) return nullptr;
	return Out;
}

// A road map's roads as a run takes them from its mirror (one network's, "A").
TSharedRef<const FTerraceCutRoads> CSCityTerraceRoadCutBoundTests_Mirror(const CSRoad::FRoadMapGpu& Map)
{
	TArray<FTerraceCutNetIn> Nets;
	Nets.Add({ TEXT("A"), &Map });
	return MakeTerraceCutRoads(Nets, nullptr);
}

int32 CSCityTerraceRoadCutBoundTests_Uniform(std::mt19937& Random, int32 Lo, int32 Hi)
{
	return std::uniform_int_distribution<int32>(Lo, Hi)(Random);
}

// A random field of Pages x Pages pages: NumTerraces terraces (levels -2 to 3, never the ground's), NumRoads roads of Long cells at the most
// (along x, along y, at 45 degrees in turn), all at the ground's level (they cut the terraces they cross, never the ground) but the last, at a
// terrace's top two steps up (it cuts the ground: its level's regions are every page, so it works over every page).
FCSCityTerraceRoadCutBoundTests_Plan CSCityTerraceRoadCutBoundTests_Random(uint32 Seed, int32 Pages, int32 NumTerraces, int32 NumRoads, int32 Long)
{
	std::mt19937 Random(Seed);
	FCSCityTerraceRoadCutBoundTests_Plan Plan;
	Plan.Cells = Pages * TerracePageCells;
	const int32 N = Plan.Cells;
	const int16 Levels[5] = { -2, -1, 1, 2, 3 };
	for (int32 T = 0; T < NumTerraces; T++)
	{
		FCSCityTerraceRoadCutBoundTests_Plan::FTerrace& Terrace = Plan.Terraces.AddDefaulted_GetRef();
		const FIntPoint Size(CSCityTerraceRoadCutBoundTests_Uniform(Random, 20, 140), CSCityTerraceRoadCutBoundTests_Uniform(Random, 20, 140));
		Terrace.Lo = FIntPoint(CSCityTerraceRoadCutBoundTests_Uniform(Random, 24, N - 24 - Size.X), CSCityTerraceRoadCutBoundTests_Uniform(Random, 24, N - 24 - Size.Y));
		Terrace.Hi = Terrace.Lo + Size;
		Terrace.Level = Levels[CSCityTerraceRoadCutBoundTests_Uniform(Random, 0, 4)];
	}
	for (int32 R = 0; R < NumRoads; R++)
	{
		for (int32 Try = 0; Try < 64; Try++)
		{
			FCSCityTerraceRoadCutBoundTests_Road Road;
			Road.Kind = R % 3;
			Road.Half = CSCityTerraceRoadCutBoundTests_Uniform(Random, 3, 8);
			Road.Z = R == NumRoads - 1 ? 150.0 : 0.0;
			const int32 Length = CSCityTerraceRoadCutBoundTests_Uniform(Random, Long / 2, Long);
			Road.From = CSCityTerraceRoadCutBoundTests_Uniform(Random, 24, N - 24 - Length);
			Road.To = Road.From + Length;
			Road.Across = Road.Kind == 2 ? CSCityTerraceRoadCutBoundTests_Uniform(Random, -N / 2, N / 2) : CSCityTerraceRoadCutBoundTests_Uniform(Random, 24, N - 24);
			if (!Plan.Inside(Road, 16)) continue;
			Plan.Roads.Add(Road);
			break;
		}
	}
	return Plan;
}

// A road of the plan moved up to 12 cells each way, kept 16 cells off the field's sides; false where none of a few tries does.
bool CSCityTerraceRoadCutBoundTests_Move(FCSCityTerraceRoadCutBoundTests_Plan& Plan, int32 Road, std::mt19937& Random)
{
	for (int32 Try = 0; Try < 32; Try++)
	{
		const FIntPoint Offset(CSCityTerraceRoadCutBoundTests_Uniform(Random, -12, 12), CSCityTerraceRoadCutBoundTests_Uniform(Random, -12, 12));
		if (Offset == FIntPoint::ZeroValue) continue;
		const FCSCityTerraceRoadCutBoundTests_Road Moved = Plan.Roads[Road].Moved(Offset);
		if (!Plan.Inside(Moved, 16)) continue;
		Plan.Roads[Road] = Moved;
		return true;
	}
	return false;
}

// The tiles over pages (TileCells wide), row by row.
TArray<FIntPoint> CSCityTerraceRoadCutBoundTests_TilesOver(TConstArrayView<FIntPoint> Pages, int32 TileCells)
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

// How many cells two cuts differ in (where, and to which level), the first few told.
int32 CSCityTerraceRoadCutBoundTests_Differ(FAutomationTestBase& Test, const FString& What, const FTerraceMoved& Got, const FTerraceMoved& Want)
{
	int32 Differ = 0;
	for (const TPair<FIntPoint, int16>& Pair : Want)
	{
		const int16* Found = Got.Find(Pair.Key);
		if (Found && *Found == Pair.Value) continue;
		if (Differ++ < 3) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) to %d over every page, %s"), *What, Pair.Key.X, Pair.Key.Y, Pair.Value, Found ? *FString::Printf(TEXT("to %d"), *Found) : TEXT("not moved")));
	}
	for (const TPair<FIntPoint, int16>& Pair : Got)
	{
		if (Want.Contains(Pair.Key)) continue;
		if (Differ++ < 3) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) to %d, not moved over every page"), *What, Pair.Key.X, Pair.Key.Y, Pair.Value));
	}
	return Differ;
}

// The same of the cells the cut moved as cut.
int32 CSCityTerraceRoadCutBoundTests_DifferCut(FAutomationTestBase& Test, const FString& What, const TSet<FIntPoint>& Got, const TSet<FIntPoint>& Want)
{
	int32 Differ = 0;
	for (const FIntPoint& Cell : Want)
	{
		if (Got.Contains(Cell)) continue;
		if (Differ++ < 3) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) moved by the cut over every page, not here"), *What, Cell.X, Cell.Y));
	}
	for (const FIntPoint& Cell : Got)
	{
		if (Want.Contains(Cell)) continue;
		if (Differ++ < 3) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) moved by the cut here, not over every page"), *What, Cell.X, Cell.Y));
	}
	return Differ;
}

// A stage on the GPU over Pages of Cells (every cell painted; its painted copy all of them) reading the road map Map, with ReachLimit, every
// tile over Pages compared and read back, waited for: what it came back with (null: it did not land).
TSharedPtr<FTerraceCutResult> CSCityTerraceRoadCutBoundTests_Stage(const TMap<FIntPoint, int16>& Cells, const TArray<FIntPoint>& Pages, const CSRoad::FRoadMapGpu& Map, int32 TileCells, int32 ReachLimit)
{
	FTerraceCutStageDesc Desc;
	Desc.Pages = Pages;
	Desc.Maps.Add({ Map.GetData(), Map.GetSerial(), Map.NumRoads() });
	Desc.TerraceStep = 75.0;
	Desc.TileCells = TileCells;
	Desc.ReachLimit = ReachLimit;
	const TSharedRef<FTerraceCutTable> Table = MakeShared<FTerraceCutTable>();
	for (const FIntPoint& Key : CSCityTerraceRoadCutBoundTests_TilesOver(Pages, TileCells))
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

// A stage's cells: those it moved, and those the cut moved as cut.
void CSCityTerraceRoadCutBoundTests_Cells(const FTerraceCutResult& Result, FTerraceMoved& OutMoved, TSet<FIntPoint>& OutCut)
{
	for (const TPair<FIntPoint, FTerraceMoved>& Pair : Result.Cells) OutMoved.Append(Pair.Value);
	for (const TPair<FIntPoint, TArray<FIntPoint>>& Pair : Result.CutMoved) OutCut.Append(Pair.Value);
}

// A plan's cells as a map (Offset cells over), every cell painted.
TMap<FIntPoint, int16> CSCityTerraceRoadCutBoundTests_CellMap(const FCSCityTerraceRoadCutBoundTests_Plan& Plan, const FIntPoint& Offset)
{
	const TArray<int16> Painted = Plan.Paint();
	TMap<FIntPoint, int16> Out;
	Out.Reserve(Painted.Num());
	for (int32 Y = 0; Y < Plan.Cells; Y++) for (int32 X = 0; X < Plan.Cells; X++) Out.Add(Offset + FIntPoint(X, Y), Painted[Y * Plan.Cells + X]);
	return Out;
}

// The switches the tests turn on (and put back): the GPU's outlines, the cut, road squaring, the bound.
struct FCSCityTerraceRoadCutBoundTests_Switches
{
	TArray<TPair<IConsoleVariable*, int32>> Was;

	bool Set(FAutomationTestBase& Test, int32 Bound)
	{
		const TCHAR* Names[4] = { TEXT("CSCity.TerraceTilesGpu"), TEXT("CSCity.TerraceRoadCut"), TEXT("CSCity.TerraceRoadSquare"), TEXT("CSCity.TerraceRoadCutBound") };
		for (int32 I = 0; I < 4; I++)
		{
			IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(Names[I]);
			if (!Test.TestNotNull(Names[I], Variable)) return false;
			Keep(Variable, I == 3 ? Bound : 1);
		}
		return true;
	}

	void Keep(IConsoleVariable* Variable, int32 Value)
	{
		Was.Emplace(Variable, Variable->GetInt());
		Variable->Set(Value, ECVF_SetByCode);
	}

	~FCSCityTerraceRoadCutBoundTests_Switches()
	{
		for (int32 I = Was.Num() - 1; I >= 0; I--) Was[I].Key->Set(Was[I].Value, ECVF_SetByCode);
	}
};

// A field painted with a plan, its roads given by the test (CityEditGpu C3: two road maps of the rig's own, the plan's roads in the first, "A",
// its Extra in the second, "B", in that order or the other: CutMapsForTest, read whenever the field asks), its terrace tiles 72 cells wide
// (small, the ground's least while its cells were 36 m: a field as small as a test's still has pages enough round a road to bound it); and the
// twin over every page against it.
struct FCSCityTerraceRoadCutBoundTests_Rig
{
	ACSCityFieldActor* Field = nullptr;
	// The maps and their order, held by the hook too (the field's ticker may ask after the test); what each holds, as last written.
	TSharedPtr<CSRoad::FRoadMapGpu> Maps[2];
	TSharedRef<bool> bSwapped = MakeShared<bool>(false);
	TArray<CSRoad::FRoadMapSyntheticRoad> Held[2];

	bool Make(FAutomationTestBase& Test, const FCSCityTerraceRoadCutBoundTests_Plan& Plan)
	{
		UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
		if (!Test.TestNotNull(TEXT("editor world"), World)) return false;
		Field = World->SpawnActor<ACSCityFieldActor>();
		if (!Test.TestNotNull(TEXT("field"), Field)) return false;
		Field->TerraceStep = 75.0f;
		Field->TerraceTileCellsForTest = 72;
		for (int32 M = 0; M < 2; M++) Maps[M] = MakeShared<CSRoad::FRoadMapGpu>(FVector2D::ZeroVector);
		Write(Plan);
		if (!Test.TestTrue(TEXT("the maps' mirrors caught up"), Maps[0]->CatchUpMirror() && Maps[1]->CatchUpMirror())) return false;
		Field->CutMapsForTest = [A = Maps[0], B = Maps[1], Order = bSwapped](TArray<FTerraceCutNetIn>& Out)
		{
			Out.Add({ TEXT("A"), A.Get() });
			Out.Add({ TEXT("B"), B.Get() });
			if (*Order) Out.Swap(0, 1);
		};
		const double Cm = TerraceCellCm;
		Field->SetTerraceInBox(FVector2D(0.0, 0.0), FVector2D(Plan.Cells * Cm, Plan.Cells * Cm), 0.0f);
		for (const FCSCityTerraceRoadCutBoundTests_Plan::FTerrace& Terrace : Plan.Terraces) Field->SetTerraceInBox(FVector2D(Terrace.Lo) * Cm, FVector2D(Terrace.Hi) * Cm, float(Terrace.Level) * Field->TerraceStep);
		Field->TerraceChains();
		Field->SettleTerracesForTest();
		return true;
	}

	// The plan's roads written to the maps (its roads to the first, its Extra to the second): each not as last written, by its key (so in the
	// slot it had). The box of those as they were and are (not valid: none written).
	FBox2D Write(const FCSCityTerraceRoadCutBoundTests_Plan& Plan)
	{
		FBox2D Box(ForceInit);
		for (int32 M = 0; M < 2; M++)
		{
			TArray<CSRoad::FRoadMapSyntheticRoad> Put;
			for (const CSRoad::FRoadMapSyntheticRoad& Road : Plan.Synthetic(M == 0, M == 1))
			{
				CSRoad::FRoadMapSyntheticRoad* Was = Held[M].FindByPredicate([&Road](const CSRoad::FRoadMapSyntheticRoad& One) { return One.Key == Road.Key; });
				if (Was && Was->Start == Road.Start && Was->End == Road.End && Was->HalfWidth == Road.HalfWidth && Was->Flags == Road.Flags) continue;
				if (Was) Box += CSCityTerraceRoadCutBoundTests_BoxOf(*Was);
				Box += CSCityTerraceRoadCutBoundTests_BoxOf(Road);
				if (Was) *Was = Road;
				else Held[M].Add(Road);
				Put.Add(Road);
			}
			if (Put.Num() > 0) Maps[M]->WriteSyntheticForTest(Put);
		}
		return Box;
	}

	// The plan's roads now: written (above), the field told (the box of the roads written, as they were and are), and what that calls for
	// waited for and taken (the settle catches the maps' mirrors up first).
	void Lay(const FCSCityTerraceRoadCutBoundTests_Plan& Plan)
	{
		const FBox2D Box = Write(Plan);
		Field->RoadsChanged(Box);
		Field->SettleTerracesForTest();
	}

	// The maps in the other order: the field told (everywhere), and what that calls for waited for and taken.
	void Swap()
	{
		*bSwapped = !*bSwapped;
		Field->RoadsChanged(FBox2D(FVector2D(-1.0e6), FVector2D(1.0e6)));
		Field->SettleTerracesForTest();
	}

	// The networks the field cuts by, in its order.
	TArray<FTerraceCutNetIn> CutNets() const
	{
		TArray<FTerraceCutNetIn> Out;
		Out.Add({ TEXT("A"), Maps[0].Get() });
		Out.Add({ TEXT("B"), Maps[1].Get() });
		if (*bSwapped) Out.Swap(0, 1);
		return Out;
	}

	// The field's cut (the cells it moves, and those the cut moved as cut) against the twin's over every page of its cells as painted, with its
	// roads (the maps' mirrors, caught up) and step: how many cells differ.
	int32 Same(FAutomationTestBase& Test, const FString& What) const
	{
		const TArray<FTerraceCutNetIn> Nets = CutNets();
		for (const FTerraceCutNetIn& Net : Nets) Net.Map->CatchUpMirror();
		const TFunction<int16(int32, int32)> Painted = Field->TerraceCellReader();
		TArray<FBox2D> Boxes;
		Field->TerracePageBoxes(Boxes);
		TArray<FIntPoint> Pages;
		for (const FBox2D& Box : Boxes) Pages.Add(FIntPoint(FMath::FloorToInt32(Box.Min.X / (TerracePageCells * TerraceCellCm) + 0.5), FMath::FloorToInt32(Box.Min.Y / (TerracePageCells * TerraceCellCm) + 0.5)));
		FTerraceCutTwinExtra Extra;
		const FTerraceMoved Want = CutTerracesByRoads([&Painted](int32 X, int32 Y) { return Painted(X, Y); }, Pages, *MakeTerraceCutRoads(Nets, nullptr), double(Field->TerraceStep), ACSCityFieldActor::TerraceRoadWork(), 0, &Extra);
		const FTerraceMoved Got = Field->TerraceCutCellsForTest();
		const TSet<FIntPoint> GotCut = Field->TerraceCutMovedForTest();
		const int32 Differ = CSCityTerraceRoadCutBoundTests_Differ(Test, What, Got, Want) + CSCityTerraceRoadCutBoundTests_DifferCut(Test, What + TEXT(" (as cut)"), GotCut, Extra.CutMoved);
		Test.TestEqual(FString::Printf(TEXT("%s: the field's cut, the twin's over every page (%d cells moved, %d by the cut)"), *What, Want.Num(), Extra.CutMoved.Num()), Differ, 0);
		// The cells the ground reads off the painted, made again a page at a time where they can have changed, as made all at once.
		const bool bSquared = Field->SquaredCellsWholeForTest();
		Test.TestTrue(FString::Printf(TEXT("%s: the cells the ground reads off the painted, as made all at once"), *What), bSquared);
		return Differ + (bSquared ? 0 : 1);
	}

	// The field's tiles against every tile worked out anew from its cells as cut: how many differ.
	int32 Tiles(FAutomationTestBase& Test, const FString& What) const
	{
		const FTerraceTileCache* Kept = Field->TerraceTilesForTest();
		if (!Test.TestNotNull(*(What + TEXT(": the tiles kept")), Kept)) return 1;
		FTerraceTileCache Fresh(Kept->GetTileCells());
		FString Error;
		if (!CSCityTerraceGpuTestUtils::WorkOutAnew(CSCityTerraceGpuTestUtils::PaintedCells(*Field), Fresh, Error))
		{
			Test.AddError(FString::Printf(TEXT("%s: worked out anew: %s"), *What, *Error));
			return 1;
		}
		TSet<FIntPoint> Keys;
		Keys.Append(Kept->Keys());
		Keys.Append(Fresh.Keys());
		int32 Differ = 0;
		for (const FIntPoint& Key : Keys)
		{
			const FTerraceTile* A = Kept->Find(Key);
			const FTerraceTile* B = Fresh.Find(Key);
			if ((A && B && A->Same(*B)) || (!A && !B)) continue;
			if (Differ++ < 3) Test.AddError(FString::Printf(TEXT("%s: terrace tile (%d, %d) kept differs from the one worked out anew"), *What, Key.X, Key.Y));
		}
		Test.TestEqual(FString::Printf(TEXT("%s: the tiles kept, those worked out anew (%d)"), *What, Keys.Num()), Differ, 0);
		return Differ;
	}
};

// The road of the fallbacks' strip (a strip a level up across a whole field of Cells cells a side): along the strip's middle (its middle on cell
// row Row, Half x 50 + 12.5 cm either side), the full width and past it, sloping from the strip's top (75 cm) at its west end to two steps under
// it at its east: on the strip's top (touched) in the west quarter, a wall to it east of that. Over every page the stretch under it is touched somewhere and
// is not cut; a layout of the east pages alone holds a part of it touched nowhere, which cuts the strip there into two pieces, one dropped, of a
// region that goes on past the layout: FlagEdge. A straight synthetic road (its key the plan's).
CSRoad::FRoadMapSyntheticRoad CSCityTerraceRoadCutBoundTests_SlopedRoad(int32 Cells, int32 Row, int32 Half)
{
	const double Cm = TerraceCellCm;
	const double Mid = Row * Cm + 25.0;
	CSRoad::FRoadMapSyntheticRoad Out;
	Out.Start = FVector(-500.0, Mid, 75.0);
	Out.End = FVector(Cells * Cm + 500.0, Mid, -75.0);
	Out.HalfWidth = Half * Cm + 12.5;
	return Out;
}
}

// The CPU's twin bounded (BoundTerraceCut's layout, the twin over its pages with the reach to keep to) and merged into the cut as it was (the
// tiles compared the bounded twin's, the others as they were), against the twin over every page, cell for cell and the cells the cut moved as
// cut, 24 roads moved on a random field of 8 x 8 pages. Its terrace tiles 32 cells wide and the reach 24 (any tiles' size and reach bound the
// same way; these make a layout of a few pages, so that a field this small is bounded most moves). At least a quarter of the moves bounded.
// CityEditGpu C3: after each move the roads the last with the moved road's slot made again, what changed ChangedRoadsBox's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadCutBoundTwinTest, "PCGPlugins.CSRoadNet.City.TerraceRoadCutBoundTwin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityTerraceRoadCutBoundTwinTest::RunTest(const FString& Parameters)
{
	constexpr int32 TileCells = 32;
	constexpr int32 Reach = 24;
	FCSCityTerraceRoadCutBoundTests_Plan Plan = CSCityTerraceRoadCutBoundTests_Random(20261125u, 8, 14, 7, 90);
	const int32 N = Plan.Cells;
	const TArray<int16> Painted = Plan.Paint();
	auto CellAt = [&Painted, N](int32 X, int32 Y) { return X >= 0 && Y >= 0 && X < N && Y < N ? Painted[Y * N + X] : TerraceNone; };
	const TArray<FIntPoint> Pool = Plan.Pages();
	TSet<FIntPoint> PoolSet;
	PoolSet.Append(Pool);
	TSharedRef<const FTerraceCutRoads> Roads = Plan.CutRoads();
	FTerraceCutTwinExtra Was;
	FTerraceMoved WasMoved = CutTerracesByRoads(CellAt, Pool, *Roads, 75.0, TerraceCut::WorkAll, 0, &Was);
	TestEqual(TEXT("over every page: nothing flagged"), int32(Was.Flags), 0);
	TestTrue(TEXT("the roads cut something"), WasMoved.Num() > 0);
	std::mt19937 Random(1125u);
	int32 Bounded = 0;
	int32 Flagged = 0;
	int32 Differ = 0;
	int32 Pages = 0;
	double WholeSeconds = 0.0;
	double BoundSeconds = 0.0;
	TMap<FString, int32> Whole;
	for (int32 Move = 0; Move < 24; Move++)
	{
		const FString What = FString::Printf(TEXT("move %d"), Move);
		const int32 Moving = CSCityTerraceRoadCutBoundTests_Uniform(Random, 0, Plan.Roads.Num() - 1);
		if (!CSCityTerraceRoadCutBoundTests_Move(Plan, Moving, Random)) continue;
		const TSharedRef<const FTerraceCutRoads> Now = CSCityTerraceRoadCutBoundTests_Rewrite(*Roads, Moving, Plan.Roads[Moving].Synthetic(uint64(Moving) + 1));
		FTerraceCutTwinExtra NowExtra;
		double Start = FPlatformTime::Seconds();
		const FTerraceMoved NowMoved = CutTerracesByRoads(CellAt, Pool, *Now, 75.0, TerraceCut::WorkAll, 0, &NowExtra);
		WholeSeconds += FPlatformTime::Seconds() - Start;
		TestEqual(*(What + TEXT(": over every page, nothing flagged")), int32(NowExtra.Flags), 0);
		FTerraceCutBoundIn In;
		TArray<FIntPoint> ChangedSlots;
		TestTrue(*(What + TEXT(": what changed told")), ChangedRoadsBox(*Roads, *Now, PoolSet, In.Changed, &ChangedSlots) && In.Changed.bIsValid);
		In.Pages = Pool;
		In.OldRoads = &Roads.Get();
		In.NewRoads = &Now.Get();
		In.ChangedSlots = ChangedSlots;
		In.TerraceStep = 75.0;
		In.TileCells = TileCells;
		In.Reach = Reach;
		// The levels as painted of each page's cells the cut moved, as it was.
		TMap<FIntPoint, TArray<int16>> CutLevels;
		for (const FIntPoint& Cell : Was.CutMoved) CutLevels.FindOrAdd(FIntPoint(Cell.X >> 7, Cell.Y >> 7)).AddUnique(CellAt(Cell.X, Cell.Y));
		FTerraceCutBound Bound;
		FString Why;
		Start = FPlatformTime::Seconds();
		const bool bBound = BoundTerraceCut(CellAt, [&CutLevels](const FIntPoint& Page, TArray<int16>& Out) { if (const TArray<int16>* Found = CutLevels.Find(Page)) Out.Append(*Found); }, In, Bound, &Why);
		if (!bBound) Whole.FindOrAdd(Why)++;
		if (bBound)
		{
			FTerraceCutTwinExtra BoundExtra;
			const FTerraceMoved BoundMoved = CutTerracesByRoads(CellAt, Bound.Pages, *Now, 75.0, TerraceCut::WorkAll, Reach, &BoundExtra);
			BoundSeconds += FPlatformTime::Seconds() - Start;
			TestTrue(*(What + TEXT(": the layout within the budget")), Bound.Pages.Num() <= FMath::FloorToInt32(Pool.Num() * TerraceCut::BoundMostShare));
			if ((BoundExtra.Flags & (TerraceCut::FlagEdge | TerraceCut::FlagReach)) != 0u)
			{
				Flagged++;
				Whole.FindOrAdd(FString::Printf(TEXT("flagged %u"), BoundExtra.Flags))++;
			}
			else
			{
				// The tiles compared the bounded twin's, the others as they were.
				Bounded++;
				Pages += Bound.Pages.Num();
				TSet<FIntPoint> Compared;
				Compared.Append(Bound.Tiles);
				FTerraceMoved Merged;
				for (const TPair<FIntPoint, int16>& Pair : WasMoved) if (!Compared.Contains(TerraceTileOf(Pair.Key, TileCells))) Merged.Add(Pair.Key, Pair.Value);
				for (const TPair<FIntPoint, int16>& Pair : BoundMoved) if (Compared.Contains(TerraceTileOf(Pair.Key, TileCells))) Merged.Add(Pair.Key, Pair.Value);
				TSet<FIntPoint> MergedCut;
				for (const FIntPoint& Cell : Was.CutMoved) if (!Compared.Contains(TerraceTileOf(Cell, TileCells))) MergedCut.Add(Cell);
				for (const FIntPoint& Cell : BoundExtra.CutMoved) if (Compared.Contains(TerraceTileOf(Cell, TileCells))) MergedCut.Add(Cell);
				Differ += CSCityTerraceRoadCutBoundTests_Differ(*this, What, Merged, NowMoved);
				Differ += CSCityTerraceRoadCutBoundTests_DifferCut(*this, What + TEXT(" (as cut)"), MergedCut, NowExtra.CutMoved);
			}
		}
		Roads = Now;
		Was = MoveTemp(NowExtra);
		WasMoved = NowMoved;
	}
	FString Reasons;
	for (const TPair<FString, int32>& Pair : Whole) Reasons += FString::Printf(TEXT(" %s: %d;"), *Pair.Key, Pair.Value);
	AddInfo(FString::Printf(TEXT("%d moves bounded (%.1f pages of %d each, on average), %d flagged, over every page:%s the twin over every page %.2f s in all, bounded %.2f s"), Bounded,
		Bounded > 0 ? double(Pages) / Bounded : 0.0, Pool.Num(), Flagged, *Reasons, WholeSeconds, BoundSeconds));
	TestEqual(TEXT("the bounded twin merged, the twin over every page"), Differ, 0);
	TestTrue(TEXT("at least a quarter of the moves bounded"), Bounded >= 6);
	return true;
}

// The bound gives up early only where it would anyway (CSCityTerraceCut.h's "Bounded"; the measurement of 11-25): random fields of four sizes and
// tiles' sizes (6 x 6 pages and tiles of 144 cells, L_NCCornerTest's while its ground was 72 m; 8 x 8 and 72; 9 x 9 and 32 with a reach of 24;
// 12 x 12 and 72), 12 roads
// moved on each, the bound worked out with its early giving up and without: wherever the whole attempt takes a layout, the same layout (pages,
// tiles, levels, closings); wherever it gives up early, the whole attempt gives up too. Somewhere it gives up early, and somewhere it takes one.
// And TerraceCutBoundFits (whether any page's margins fit at all): never false where a layout is taken; false at 6 x 6 pages and tiles of 144
// cells, true at 12 x 12 and 72.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadCutBoundEarlyTest, "PCGPlugins.CSRoadNet.City.TerraceRoadCutBoundEarly",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityTerraceRoadCutBoundEarlyTest::RunTest(const FString& Parameters)
{
	struct FCase
	{
		int32 Pages = 0;
		int32 TileCells = 72;
		int32 Reach = 48;
	};
	const FCase Cases[4] = { { 6, 144, 48 }, { 8, 72, 48 }, { 9, 32, 24 }, { 12, 72, 48 } };
	int32 Early = 0;
	int32 Taken = 0;
	int32 Wrong = 0;
	bool Fits[4] = { false, false, false, false };
	for (int32 C = 0; C < 4; C++)
	{
		const FCase& Case = Cases[C];
		FCSCityTerraceRoadCutBoundTests_Plan Plan = CSCityTerraceRoadCutBoundTests_Random(20261126u + uint32(C), Case.Pages, 10 + Case.Pages, 7, 90);
		const int32 N = Plan.Cells;
		const TArray<int16> Painted = Plan.Paint();
		auto CellAt = [&Painted, N](int32 X, int32 Y) { return X >= 0 && Y >= 0 && X < N && Y < N ? Painted[Y * N + X] : TerraceNone; };
		const TArray<FIntPoint> Pool = Plan.Pages();
		TSet<FIntPoint> PoolSet;
		PoolSet.Append(Pool);
		TSharedRef<const FTerraceCutRoads> Roads = Plan.CutRoads();
		// The levels as painted of the cells the cut moved, as it was at first: the same to both attempts (whatever they are, giving up early is
		// only where the whole attempt gives up).
		FTerraceCutTwinExtra Extra;
		CutTerracesByRoads(CellAt, Pool, *Roads, 75.0, TerraceCut::WorkAll, 0, &Extra);
		TMap<FIntPoint, TArray<int16>> CutLevels;
		for (const FIntPoint& Cell : Extra.CutMoved) CutLevels.FindOrAdd(FIntPoint(Cell.X >> 7, Cell.Y >> 7)).AddUnique(CellAt(Cell.X, Cell.Y));
		auto Levels = [&CutLevels](const FIntPoint& Page, TArray<int16>& Out) { if (const TArray<int16>* Found = CutLevels.Find(Page)) Out.Append(*Found); };
		// Whether any page's margins fit at all (the field asks nothing more where none does): never false where a layout is taken.
		const bool bFits = TerraceCutBoundFits(Pool, Case.TileCells, Case.Reach);
		Fits[C] = bFits;
		std::mt19937 Random(1126u + uint32(C));
		int32 CaseEarly = 0;
		int32 CaseTaken = 0;
		for (int32 Move = 0; Move < 12; Move++)
		{
			const int32 Moving = CSCityTerraceRoadCutBoundTests_Uniform(Random, 0, Plan.Roads.Num() - 1);
			if (!CSCityTerraceRoadCutBoundTests_Move(Plan, Moving, Random)) continue;
			const TSharedRef<const FTerraceCutRoads> Now = CSCityTerraceRoadCutBoundTests_Rewrite(*Roads, Moving, Plan.Roads[Moving].Synthetic(uint64(Moving) + 1));
			const FString What = FString::Printf(TEXT("%d x %d pages, tiles of %d cells, move %d"), Case.Pages, Case.Pages, Case.TileCells, Move);
			FTerraceCutBoundIn In;
			In.Pages = Pool;
			In.OldRoads = &Roads.Get();
			In.NewRoads = &Now.Get();
			In.TileCells = Case.TileCells;
			In.Reach = Case.Reach;
			TArray<FIntPoint> ChangedSlots;
			ChangedRoadsBox(*Roads, *Now, PoolSet, In.Changed, &ChangedSlots);
			In.ChangedSlots = ChangedSlots;
			FTerraceCutBound WithEarly;
			FTerraceCutBound Whole;
			FString WhyEarly;
			FString WhyWhole;
			const bool bEarly = BoundTerraceCut(CellAt, Levels, In, WithEarly, &WhyEarly);
			In.bEarly = false;
			const bool bWhole = BoundTerraceCut(CellAt, Levels, In, Whole, &WhyWhole);
			if ((bWhole || bEarly) && !bFits)
			{
				if (Wrong < 3) AddError(FString::Printf(TEXT("%s: a layout taken where no page's margins were said to fit"), *What));
				Wrong++;
			}
			if (bWhole)
			{
				CaseTaken++;
				const bool bSame = bEarly && WithEarly.Pages == Whole.Pages && WithEarly.Tiles == Whole.Tiles && WithEarly.Levels == Whole.Levels && WithEarly.Closed == Whole.Closed;
				if (!bSame && Wrong++ < 3) AddError(FString::Printf(TEXT("%s: the whole attempt took %d pages, with the early giving up %s"), *What, Whole.Pages.Num(), bEarly ? TEXT("another layout") : *FString::Printf(TEXT("it gave up (%s)"), *WhyEarly)));
			}
			else if (bEarly)
			{
				if (Wrong < 3) AddError(FString::Printf(TEXT("%s: with the early giving up it took %d pages, the whole attempt gave up (%s)"), *What, WithEarly.Pages.Num(), *WhyWhole));
				Wrong++;
			}
			else if (WhyEarly != WhyWhole) CaseEarly++;
			Roads = Now;
		}
		Early += CaseEarly;
		Taken += CaseTaken;
		AddInfo(FString::Printf(TEXT("%d x %d pages, tiles of %d cells, reach %d: %d moves took a layout, %d gave up early; a page's margins fit: %s"), Case.Pages, Case.Pages, Case.TileCells, Case.Reach, CaseTaken, CaseEarly,
			bFits ? TEXT("yes") : TEXT("no")));
	}
	TestEqual(TEXT("given up early only where the whole attempt gives up, and the same layout where it takes one"), Wrong, 0);
	TestTrue(TEXT("given up early somewhere"), Early > 0);
	TestTrue(TEXT("a layout taken somewhere"), Taken > 0);
	// L_NCCornerTest's size while its ground was 72 m: no page's margins fit; 12 x 12 pages and tiles of 72 cells: they do.
	TestFalse(TEXT("6 x 6 pages, tiles of 144 cells: no page's margins fit"), Fits[0]);
	TestTrue(TEXT("12 x 12 pages, tiles of 72 cells: a page's margins fit"), Fits[3]);
	return true;
}

// The field's own runs on the GPU (CSCity.TerraceRoadCutBound 1): a random field of 12 x 12 pages, 24 roads moved, each a road's change alone;
// after each the field's cut (the cells it moves, and those the cut moved as cut) is the twin's over every page, cell for cell, and every 8 moves
// the tiles it keeps are those worked out anew from its cells as cut. Every bounded run started is taken or let go of (and then the next is over
// every page); at least a quarter of the moves bounded and taken. CityEditGpu C3: the roads a road map's, each move written to it alone.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadCutBoundTest, "PCGPlugins.CSRoadNet.City.TerraceRoadCutBound",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadCutBoundTest::RunTest(const FString& Parameters)
{
	FCSCityTerraceRoadCutBoundTests_Switches Switches;
	if (!Switches.Set(*this, 1)) return false;
	FCSCityTerraceRoadCutBoundTests_Plan Plan = CSCityTerraceRoadCutBoundTests_Random(20261126u, 12, 18, 8, 120);
	FCSCityTerraceRoadCutBoundTests_Rig Rig;
	if (!Rig.Make(*this, Plan)) return false;
	int32 Differ = Rig.Same(*this, TEXT("painted"));
	TestTrue(TEXT("painted: the roads cut something"), Rig.Field->TerraceCutCellsForTest().Num() > 0);
	std::mt19937 Random(1126u);
	int32 Moves = 0;
	for (int32 Move = 0; Move < 24; Move++)
	{
		if (!CSCityTerraceRoadCutBoundTests_Move(Plan, CSCityTerraceRoadCutBoundTests_Uniform(Random, 0, Plan.Roads.Num() - 1), Random)) continue;
		Moves++;
		Rig.Lay(Plan);
		const FString What = FString::Printf(TEXT("move %d"), Move);
		Differ += Rig.Same(*this, What);
		if (Move % 8 == 7) Differ += Rig.Tiles(*this, What);
	}
	const int32 Started = int32(Rig.Field->BoundRunsStartedForTest());
	const int32 Taken = int32(Rig.Field->BoundRunsTakenForTest());
	const int32 Dropped = int32(Rig.Field->BoundRunsDroppedForTest());
	AddInfo(FString::Printf(TEXT("%d moves: %d bounded runs started, %d taken, %d let go of (the next over every page); %d differences"), Moves, Started, Taken, Dropped, Differ));
	TestEqual(TEXT("every bounded run started taken or let go of"), Started, Taken + Dropped);
	TestTrue(TEXT("at least a quarter of the moves bounded and taken"), Taken >= 6);
	TestFalse(TEXT("settled: the cut is not stale"), Rig.Field->CutStaleForTest());
	return true;
}

// What works over every page instead. On the CPU: ChangedRoadsBox (nothing changed, written again the same, a road moved, two slots swapped,
// one made a bridge; the networks in another order, another map: no box tells); BoundTerraceCut with no change and with a level's regions past
// the budget; the twin over a layout of the strip field's east pages (FlagEdge) and over a squared crossing with a reach of 2 cells (FlagReach),
// and neither over every page (each field's roads a road map of its own, the twin its mirror's). On the GPU: the stage flags the same. The
// field: a road moved round a terrace, bounded and taken; with the strip's road too (bounded or not, as the budget has it), and then moved
// again, bounded and let go of (FlagEdge), the next over every page; another step, and the networks in another order (its two road maps
// swapped), over every page; each the twin's over every page.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadCutBoundFallbackTest, "PCGPlugins.CSRoadNet.City.TerraceRoadCutBoundFallback",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadCutBoundFallbackTest::RunTest(const FString& Parameters)
{
	FCSCityTerraceRoadCutBoundTests_Switches Switches;
	const double Cm = TerraceCellCm;
	// ChangedRoadsBox (CityEditGpu C3): the roads as a network's map holds them, their records made on the CPU (a road's slot its place in the
	// list), over 4 x 4 pages.
	{
		FCSCityTerraceRoadCutBoundTests_Road A;
		A.Kind = 0;
		A.Across = 100;
		A.From = 20;
		A.To = 200;
		A.Half = 5;
		FCSCityTerraceRoadCutBoundTests_Road B = A;
		B.Kind = 1;
		B.Across = 300;
		TSet<FIntPoint> Pages;
		for (int32 Y = 0; Y < 4; Y++) for (int32 X = 0; X < 4; X++) Pages.Add(FIntPoint(X, Y));
		const CSRoad::FRoadMapSyntheticRoad RoadA = A.Synthetic(1);
		const CSRoad::FRoadMapSyntheticRoad RoadB = B.Synthetic(2);
		const CSRoad::FRoadMapSerial Serial = CSRoad::FRoadMapSerial(7) << 32;
		FTerraceCutRoads Old;
		CSCityTerraceRoadCutBoundTests_AddNet(Old, TEXT("A"), Serial + 1, { RoadA, RoadB });
		FBox2D Box;
		TArray<FIntPoint> Slots;
		TestTrue(TEXT("the same: told"), ChangedRoadsBox(Old, Old, Pages, Box, &Slots));
		TestTrue(TEXT("the same: nothing changed"), !Box.bIsValid && Slots.Num() == 0);
		FTerraceCutRoads Again;
		CSCityTerraceRoadCutBoundTests_AddNet(Again, TEXT("A"), Serial + 2, { RoadA, RoadB });
		TestTrue(TEXT("written again the same: told"), ChangedRoadsBox(Old, Again, Pages, Box, &Slots));
		TestTrue(TEXT("written again the same: nothing changed"), !Box.bIsValid && Slots.Num() == 0);
		const FCSCityTerraceRoadCutBoundTests_Road Moved = A.Moved(FIntPoint(3, 7));
		FTerraceCutRoads OneMoved;
		CSCityTerraceRoadCutBoundTests_AddNet(OneMoved, TEXT("A"), Serial + 2, { Moved.Synthetic(1), RoadB });
		TestTrue(TEXT("one moved: told"), ChangedRoadsBox(Old, OneMoved, Pages, Box, &Slots));
		TestTrue(TEXT("one moved: its box as it was and is"), Box.bIsValid && Box.IsInsideOrOn(A.Box().Min) && Box.IsInsideOrOn(A.Box().Max) && Box.IsInsideOrOn(Moved.Box().Min) && Box.IsInsideOrOn(Moved.Box().Max) && !Box.IsInsideOrOn(B.Box().GetCenter()));
		TestTrue(TEXT("one moved: its slot"), Slots.Num() == 1 && Slots[0] == FIntPoint(0, 0));
		FTerraceCutRoads Swapped;
		CSCityTerraceRoadCutBoundTests_AddNet(Swapped, TEXT("A"), Serial + 2, { RoadB, RoadA });
		TestTrue(TEXT("two slots swapped: told"), ChangedRoadsBox(Old, Swapped, Pages, Box, &Slots));
		TestTrue(TEXT("two slots swapped: both boxes"), Box.bIsValid && Box.IsInsideOrOn(A.Box().Min) && Box.IsInsideOrOn(A.Box().Max) && Box.IsInsideOrOn(B.Box().Min) && Box.IsInsideOrOn(B.Box().Max) && Slots.Num() == 2);
		CSRoad::FRoadMapSyntheticRoad Bridge = RoadA;
		Bridge.Flags = CSRoad::RoadMapFlag::Elevated;
		FTerraceCutRoads Raised;
		CSCityTerraceRoadCutBoundTests_AddNet(Raised, TEXT("A"), Serial + 2, { Bridge, RoadB });
		TestTrue(TEXT("one made a bridge: told"), ChangedRoadsBox(Old, Raised, Pages, Box, &Slots));
		TestTrue(TEXT("one made a bridge: it cuts nothing, its box as it was"), Raised.Nets[0].NumRoads == 1 && Box.bIsValid && Box.IsInsideOrOn(A.Box().Min) && Box.IsInsideOrOn(A.Box().Max) && !Box.IsInsideOrOn(B.Box().GetCenter()) && Slots.Num() == 1);
		FTerraceCutRoads Two;
		CSCityTerraceRoadCutBoundTests_AddNet(Two, TEXT("A"), Serial + 1, { RoadA });
		CSCityTerraceRoadCutBoundTests_AddNet(Two, TEXT("B"), (CSRoad::FRoadMapSerial(8) << 32) + 1, { RoadB });
		FTerraceCutRoads TwoSwapped;
		TwoSwapped.Nets.Add(Two.Nets[1]);
		TwoSwapped.Nets.Add(Two.Nets[0]);
		TestFalse(TEXT("the networks in another order: no box tells"), ChangedRoadsBox(Two, TwoSwapped, Pages, Box));
		FTerraceCutRoads OtherMap;
		CSCityTerraceRoadCutBoundTests_AddNet(OtherMap, TEXT("A"), (CSRoad::FRoadMapSerial(9) << 32) + 1, { RoadA, RoadB });
		TestFalse(TEXT("another map: no box tells"), ChangedRoadsBox(Old, OtherMap, Pages, Box));
	}
	// BoundTerraceCut: nothing changed; a level whose regions hold more pages than the budget (a terrace over 7 x 7 of 8 x 8 pages, a road across
	// it at the ground's level).
	{
		FCSCityTerraceRoadCutBoundTests_Plan Plan;
		Plan.Cells = 8 * TerracePageCells;
		Plan.Terraces.Add({ FIntPoint(40, 40), FIntPoint(980, 980), 2 });
		FCSCityTerraceRoadCutBoundTests_Road Road;
		Road.Kind = 0;
		Road.Across = 500;
		Road.From = 300;
		Road.To = 700;
		Road.Half = 6;
		Plan.Roads.Add(Road);
		const TArray<int16> Painted = Plan.Paint();
		const int32 N = Plan.Cells;
		auto CellAt = [&Painted, N](int32 X, int32 Y) { return X >= 0 && Y >= 0 && X < N && Y < N ? Painted[Y * N + X] : TerraceNone; };
		auto None = [](const FIntPoint&, TArray<int16>&) {};
		// The roads kept here while the bound looks at them (FTerraceCutBoundIn holds pointers and views).
		const TSharedRef<const FTerraceCutRoads> OldRoads = Plan.CutRoads();
		Plan.Roads[0] = Road.Moved(FIntPoint(0, 5));
		const TSharedRef<const FTerraceCutRoads> NewRoads = CSCityTerraceRoadCutBoundTests_Rewrite(*OldRoads, 0, Plan.Roads[0].Synthetic(1));
		FTerraceCutBoundIn In;
		In.Pages = Plan.Pages();
		In.OldRoads = &OldRoads.Get();
		In.NewRoads = &NewRoads.Get();
		FTerraceCutBound Bound;
		FString Why;
		TestFalse(TEXT("no box: every page"), BoundTerraceCut(CellAt, None, In, Bound, &Why));
		TSet<FIntPoint> PageSet;
		PageSet.Append(In.Pages);
		TArray<FIntPoint> ChangedSlots;
		ChangedRoadsBox(*OldRoads, *NewRoads, PageSet, In.Changed, &ChangedSlots);
		In.ChangedSlots = ChangedSlots;
		// Given up early (the seeds' margins alone hold more than three quarters of the pool), and without that where the terrace's level is closed.
		TestFalse(TEXT("past the budget: every page"), BoundTerraceCut(CellAt, None, In, Bound, &Why));
		TestTrue(FString::Printf(TEXT("past the budget: why (%s)"), *Why), Why.Contains(TEXT("too many pages")));
		In.bEarly = false;
		TestFalse(TEXT("a level's regions past the budget: every page"), BoundTerraceCut(CellAt, None, In, Bound, &Why));
		TestTrue(FString::Printf(TEXT("a level's regions past the budget: why (%s)"), *Why), Why.Contains(TEXT("regions to close")));
	}
	// The flags: FlagEdge over the strip field's east pages; FlagReach with a reach of 2 cells over a crossing squaring takes; neither over every
	// page; the GPU's stage as the twin.
	{
		// The strip field: 4 x 4 pages, the strip (level 1) over rows 150 to 229, its road along row 190 (rows 176 to 204); the layout the east
		// half's 8 pages.
		FCSCityTerraceRoadCutBoundTests_Plan Strip;
		Strip.Cells = 4 * TerracePageCells;
		Strip.Terraces.Add({ FIntPoint(0, 150), FIntPoint(Strip.Cells, 230), 1 });
		Strip.Extra.Add(CSCityTerraceRoadCutBoundTests_SlopedRoad(Strip.Cells, 190, 14));
		// The crossing: City.TerraceRoadSquare's "with the cut" (4 x 4 pages, a terrace two steps up over cells 160 to 351, a road 10 m wide at the
		// ground's level right across it from its west side to its east, 30 degrees north of east): the cut drops one piece, and squaring takes
		// the kept piece's acute crossing (60 degrees; that test logs it at (8152, 10671) cm), its cut's box some ten cells round its corner. A
		// road across two sides that meet (as this test had it first) leaves the kept piece's corners at the road obtuse and the dropped piece's
		// acute, the ground's once cut: nothing squared, nothing to flag.
		FCSCityTerraceRoadCutBoundTests_Plan Cross;
		Cross.Cells = 4 * TerracePageCells;
		Cross.Terraces.Add({ FIntPoint(160, 160), FIntPoint(352, 352), 2 });
		{
			const FVector2D At(160.0 * TerraceCellCm + 3.1, 200.0 * TerraceCellCm + 7.3);
			const FVector2D Way(FMath::Cos(FMath::DegreesToRadians(30.0)), 0.5);
			CSRoad::FRoadMapSyntheticRoad& Road = Cross.Extra.AddDefaulted_GetRef();
			Road.Start = FVector(At - Way * 4000.0, 0.0);
			Road.End = FVector(At + Way * 12000.0, 0.0);
			Road.HalfWidth = 500.0;
		}
		// Each field's roads a road map of its own: the GPU's stage reads it, the twin its mirror.
		const TSharedPtr<CSRoad::FRoadMapGpu> StripRoadMap = CSCityTerraceRoadCutBoundTests_Map(Strip);
		const TSharedPtr<CSRoad::FRoadMapGpu> CrossRoadMap = CSCityTerraceRoadCutBoundTests_Map(Cross);
		if (!TestTrue(TEXT("the strip's and the crossing's maps: their mirrors caught up"), StripRoadMap.IsValid() && CrossRoadMap.IsValid())) return false;
		const TSharedRef<const FTerraceCutRoads> StripRoads = CSCityTerraceRoadCutBoundTests_Mirror(*StripRoadMap);
		const TSharedRef<const FTerraceCutRoads> CrossRoads = CSCityTerraceRoadCutBoundTests_Mirror(*CrossRoadMap);
		const TArray<int16> StripCells = Strip.Paint();
		const int32 SN = Strip.Cells;
		auto StripAt = [&StripCells, SN](int32 X, int32 Y) { return X >= 0 && Y >= 0 && X < SN && Y < SN ? StripCells[Y * SN + X] : TerraceNone; };
		const TArray<FIntPoint> StripPages = Strip.Pages();
		TArray<FIntPoint> East;
		for (int32 Y = 0; Y < 4; Y++) for (int32 X = 2; X < 4; X++) East.Add(FIntPoint(X, Y));
		FTerraceCutTwinExtra WholeExtra;
		const FTerraceMoved WholeMoved = CutTerracesByRoads(StripAt, StripPages, *StripRoads, 75.0, TerraceCut::WorkAll, TerraceCut::BoundReach, &WholeExtra);
		TestEqual(TEXT("the strip over every page: nothing flagged"), int32(WholeExtra.Flags), 0);
		TestEqual(TEXT("the strip over every page: the strip not cut (its road touches it in the west)"), WholeMoved.Num(), 0);
		FTerraceCutTwinExtra EastExtra;
		CutTerracesByRoads(StripAt, East, *StripRoads, 75.0, TerraceCut::WorkAll, TerraceCut::BoundReach, &EastExtra);
		TestTrue(TEXT("the strip over its east pages: FlagEdge"), (EastExtra.Flags & TerraceCut::FlagEdge) != 0u);
		const TArray<int16> CrossCells = Cross.Paint();
		const int32 CN = Cross.Cells;
		auto CrossAt = [&CrossCells, CN](int32 X, int32 Y) { return X >= 0 && Y >= 0 && X < CN && Y < CN ? CrossCells[Y * CN + X] : TerraceNone; };
		FTerraceCutTwinExtra FarExtra;
		const FTerraceMoved CrossMoved = CutTerracesByRoads(CrossAt, Cross.Pages(), *CrossRoads, 75.0, TerraceCut::WorkAll, TerraceCut::BoundReach, &FarExtra);
		TestEqual(TEXT("the crossing with the reach: nothing flagged"), int32(FarExtra.Flags), 0);
		// Squared: cells moved that the cut did not move.
		int32 Squared = 0;
		for (const TPair<FIntPoint, int16>& Pair : CrossMoved) if (!FarExtra.CutMoved.Contains(Pair.Key)) Squared++;
		TestTrue(FString::Printf(TEXT("the crossing: cut (%d cells) and squared (%d more)"), FarExtra.CutMoved.Num(), Squared), FarExtra.CutMoved.Num() > 0 && Squared > 0);
		FTerraceCutTwinExtra NearExtra;
		CutTerracesByRoads(CrossAt, Cross.Pages(), *CrossRoads, 75.0, TerraceCut::WorkAll, 2, &NearExtra);
		TestTrue(TEXT("the crossing with a reach of 2 cells: FlagReach"), (NearExtra.Flags & TerraceCut::FlagReach) != 0u);
		// The GPU's stage, the same.
		const TMap<FIntPoint, int16> StripMap = CSCityTerraceRoadCutBoundTests_CellMap(Strip, FIntPoint::ZeroValue);
		const TSharedPtr<FTerraceCutResult> StripWhole = CSCityTerraceRoadCutBoundTests_Stage(StripMap, StripPages, *StripRoadMap, 72, TerraceCut::BoundReach);
		const TSharedPtr<FTerraceCutResult> StripEast = CSCityTerraceRoadCutBoundTests_Stage(StripMap, East, *StripRoadMap, 72, TerraceCut::BoundReach);
		TestTrue(TEXT("the GPU, the strip over every page: whole, nothing flagged"), StripWhole && StripWhole->bOk && StripWhole->Flags == 0u);
		TestTrue(TEXT("the GPU, the strip over its east pages: not whole, FlagEdge"), StripEast && !StripEast->bOk && StripEast->Flags == EastExtra.Flags);
		const TMap<FIntPoint, int16> CrossMap = CSCityTerraceRoadCutBoundTests_CellMap(Cross, FIntPoint::ZeroValue);
		const TSharedPtr<FTerraceCutResult> CrossFar = CSCityTerraceRoadCutBoundTests_Stage(CrossMap, Cross.Pages(), *CrossRoadMap, 72, TerraceCut::BoundReach);
		const TSharedPtr<FTerraceCutResult> CrossNear = CSCityTerraceRoadCutBoundTests_Stage(CrossMap, Cross.Pages(), *CrossRoadMap, 72, 2);
		TestTrue(TEXT("the GPU, the crossing with the reach: whole, nothing flagged"), CrossFar && CrossFar->bOk && CrossFar->Flags == 0u);
		TestTrue(TEXT("the GPU, the crossing with a reach of 2 cells: not whole, FlagReach"), CrossNear && !CrossNear->bOk && (CrossNear->Flags & TerraceCut::FlagReach) != 0u && CrossNear->Flags == NearExtra.Flags);
		if (CrossFar && CrossFar->bOk)
		{
			FTerraceMoved Got;
			TSet<FIntPoint> GotCut;
			CSCityTerraceRoadCutBoundTests_Cells(*CrossFar, Got, GotCut);
			TestEqual(TEXT("the GPU, the crossing: the twin's cells"), CSCityTerraceRoadCutBoundTests_Differ(*this, TEXT("the crossing"), Got, CrossMoved), 0);
			TestEqual(TEXT("the GPU, the crossing: the twin's cells as cut"), CSCityTerraceRoadCutBoundTests_DifferCut(*this, TEXT("the crossing"), GotCut, FarExtra.CutMoved), 0);
		}
	}
	// The field: 12 x 12 pages, a terrace two steps up over cells 1200 to 1259 and 300 to 359 (page 9, 2) and a road along y across it at the
	// ground's level, moved; the strip (level 1, rows 600 to 679, every column) and its sloping road along row 640, the full width.
	if (!Switches.Set(*this, 1)) return false;
	FCSCityTerraceRoadCutBoundTests_Plan Plan;
	Plan.Cells = 12 * TerracePageCells;
	Plan.Terraces.Add({ FIntPoint(1200, 300), FIntPoint(1260, 360), 2 });
	Plan.Terraces.Add({ FIntPoint(0, 600), FIntPoint(Plan.Cells, 680), 1 });
	FCSCityTerraceRoadCutBoundTests_Road Road;
	Road.Kind = 1;
	Road.Across = 1230;
	Road.From = 250;
	Road.To = 410;
	Road.Half = 6;
	Plan.Roads.Add(Road);
	FCSCityTerraceRoadCutBoundTests_Rig Rig;
	if (!Rig.Make(*this, Plan)) return false;
	Rig.Same(*this, TEXT("painted"));
	ACSCityFieldActor& Field = *Rig.Field;
	// The bounded runs started, taken and let go of since Before, against what is wanted.
	auto Counts = [&Field]() { return FIntVector(int32(Field.BoundRunsStartedForTest()), int32(Field.BoundRunsTakenForTest()), int32(Field.BoundRunsDroppedForTest())); };
	auto Expect = [this, &Counts](const TCHAR* What, const FIntVector& Before, const FIntVector& Want)
	{
		const FIntVector Got = Counts() - Before;
		TestTrue(FString::Printf(TEXT("%s: bounded runs started, taken, let go of %s (wanted %s)"), What, *Got.ToString(), *Want.ToString()), Got == Want);
	};
	// The road moved: bounded (the terrace's page and the pages round it) and taken.
	FIntVector Before = Counts();
	Plan.Roads[0] = Plan.Roads[0].Moved(FIntPoint(3, 0));
	Rig.Lay(Plan);
	Expect(TEXT("moved"), Before, FIntVector(1, 1, 0));
	Rig.Same(*this, TEXT("moved"));
	// The strip's road laid (the second map's): the strip's level closed the full width (bounded or not as the budget has it: its pages and the
	// margins hold some three quarters of the field's), the cut the twin's either way.
	Before = Counts();
	Plan.Extra.Add(CSCityTerraceRoadCutBoundTests_SlopedRoad(Plan.Cells, 640, 14));
	Rig.Lay(Plan);
	const FIntVector Laid = Counts() - Before;
	TestEqual(TEXT("the strip's road laid: every bounded run taken or let go of"), Laid.X, Laid.Y + Laid.Z);
	Rig.Same(*this, TEXT("the strip's road laid"));
	// The road moved again: bounded, the layout holding the strip's east part (cut there, a piece dropped of a region that goes on past it):
	// FlagEdge, let go of, the next over every page.
	Before = Counts();
	Plan.Roads[0] = Plan.Roads[0].Moved(FIntPoint(3, 0));
	Rig.Lay(Plan);
	Expect(TEXT("moved by the strip"), Before, FIntVector(1, 0, 1));
	Rig.Same(*this, TEXT("moved by the strip"));
	TestFalse(TEXT("moved by the strip: the cut is not stale"), Field.CutStaleForTest());
	// Another step: the cut was not worked out with it: over every page; and back.
	if (FProperty* Step = FindFProperty<FProperty>(ACSCityFieldActor::StaticClass(), GET_MEMBER_NAME_CHECKED(ACSCityFieldActor, TerraceStep)))
	{
		Before = Counts();
		Field.TerraceStep = 80.0f;
		FPropertyChangedEvent Event(Step);
		Field.PostEditChangeProperty(Event);
		Field.SettleTerracesForTest();
		Expect(TEXT("another step"), Before, FIntVector(0, 0, 0));
		Rig.Same(*this, TEXT("another step"));
		Before = Counts();
		Field.TerraceStep = 75.0f;
		Field.PostEditChangeProperty(Event);
		Field.SettleTerracesForTest();
		Expect(TEXT("the step back"), Before, FIntVector(0, 0, 0));
		Rig.Same(*this, TEXT("the step back"));
	}
	else AddError(TEXT("no TerraceStep property"));
	// The networks in another order (the two road maps swapped): over every page.
	Before = Counts();
	Rig.Swap();
	Expect(TEXT("in another order"), Before, FIntVector(0, 0, 0));
	Rig.Same(*this, TEXT("in another order"));
	// A box written across the strip's road (a write's run, which merges what it read back as a road's change does): its cut and the cells the
	// ground reads (Same: made a page at a time, as made all at once).
	Field.SetTerraceInBox(FVector2D(900.0 * Cm, 610.0 * Cm), FVector2D(1000.0 * Cm, 700.0 * Cm), 3.0f * Field.TerraceStep);
	Rig.Same(*this, TEXT("a box written"));
	return true;
}

// The roads' raster in the world, 50 km from the origin (pages 780 to 782 east, -783 to -781 north): the GPU's stage against the twin over every
// page and over a layout of four of its pages (the cells moved, those the cut moved as cut, the flags), and the twin's cut there against the same
// field at the origin, moved over (cell for cell: CityEditGpu C3, the far field's roads a road map whose origin is on its first page, in whose
// frame they are the near field's to the bit).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadCutFarOriginTest, "PCGPlugins.CSRoadNet.City.TerraceRoadCutFarOrigin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadCutFarOriginTest::RunTest(const FString& Parameters)
{
	// At the origin: 3 x 3 pages, a terrace two steps up (in the four pages of the layout below, whole) and one a step down (in the last row and
	// column of pages, past them), roads along x and y and at 45 degrees across them.
	FCSCityTerraceRoadCutBoundTests_Plan Near;
	Near.Cells = 3 * TerracePageCells;
	Near.Terraces.Add({ FIntPoint(60, 70), FIntPoint(250, 230), 2 });
	Near.Terraces.Add({ FIntPoint(270, 270), FIntPoint(370, 370), -1 });
	auto Lay = [](int32 Kind, int32 Across, int32 From, int32 To, int32 Half)
	{
		FCSCityTerraceRoadCutBoundTests_Road Road;
		Road.Kind = Kind;
		Road.Across = Across;
		Road.From = From;
		Road.To = To;
		Road.Half = Half;
		return Road;
	};
	Near.Roads.Add(Lay(0, 150, 20, 360, 5));
	Near.Roads.Add(Lay(1, 120, 30, 300, 4));
	Near.Roads.Add(Lay(2, 10, 40, 340, 6));
	Near.Roads.Add(Lay(2, -60, 30, 260, 3));
	const FIntPoint Pages(780, -783);
	const FIntPoint Offset = Pages * TerracePageCells;
	FCSCityTerraceRoadCutBoundTests_Plan Far = Near;
	for (FCSCityTerraceRoadCutBoundTests_Road& Road : Far.Roads) Road = Road.Moved(Offset);
	// Each field's roads a road map of its own, the far one's origin on its first page.
	const TSharedPtr<CSRoad::FRoadMapGpu> NearRoadMap = CSCityTerraceRoadCutBoundTests_Map(Near);
	const TSharedPtr<CSRoad::FRoadMapGpu> FarRoadMap = CSCityTerraceRoadCutBoundTests_Map(Far, FVector2D(Offset) * TerraceCellCm);
	if (!TestTrue(TEXT("the maps: their mirrors caught up"), NearRoadMap.IsValid() && FarRoadMap.IsValid())) return false;
	const TSharedRef<const FTerraceCutRoads> NearRoads = CSCityTerraceRoadCutBoundTests_Mirror(*NearRoadMap);
	const TSharedRef<const FTerraceCutRoads> FarRoads = CSCityTerraceRoadCutBoundTests_Mirror(*FarRoadMap);
	const TArray<int16> Painted = Near.Paint();
	const int32 N = Near.Cells;
	auto NearAt = [&Painted, N](int32 X, int32 Y) { return X >= 0 && Y >= 0 && X < N && Y < N ? Painted[Y * N + X] : TerraceNone; };
	auto FarAt = [&NearAt, Offset](int32 X, int32 Y) { return NearAt(X - Offset.X, Y - Offset.Y); };
	TArray<FIntPoint> FarPages;
	for (const FIntPoint& Page : Near.Pages()) FarPages.Add(Page + Pages);
	FTerraceCutTwinExtra NearExtra;
	const FTerraceMoved NearMoved = CutTerracesByRoads(NearAt, Near.Pages(), *NearRoads, 75.0, TerraceCut::WorkAll, 0, &NearExtra);
	FTerraceCutTwinExtra FarExtra;
	const FTerraceMoved FarMoved = CutTerracesByRoads(FarAt, FarPages, *FarRoads, 75.0, TerraceCut::WorkAll, 0, &FarExtra);
	TestTrue(TEXT("at the origin: cut and squared"), NearMoved.Num() > 0);
	FTerraceMoved Over;
	for (const TPair<FIntPoint, int16>& Pair : NearMoved) Over.Add(Pair.Key + Offset, Pair.Value);
	TSet<FIntPoint> OverCut;
	for (const FIntPoint& Cell : NearExtra.CutMoved) OverCut.Add(Cell + Offset);
	TestEqual(TEXT("50 km off: the twin's cut, the same field's at the origin moved over"), CSCityTerraceRoadCutBoundTests_Differ(*this, TEXT("50 km off, against the origin"), FarMoved, Over), 0);
	TestEqual(TEXT("50 km off: the twin's cells as cut, the same field's at the origin moved over"), CSCityTerraceRoadCutBoundTests_DifferCut(*this, TEXT("50 km off, against the origin"), FarExtra.CutMoved, OverCut), 0);
	const TMap<FIntPoint, int16> FarMap = CSCityTerraceRoadCutBoundTests_CellMap(Near, Offset);
	for (const int32 TileCells : { 144, 72 })
	{
		const FString What = FString::Printf(TEXT("50 km off, tiles of %d cells"), TileCells);
		const TSharedPtr<FTerraceCutResult> Whole = CSCityTerraceRoadCutBoundTests_Stage(FarMap, FarPages, *FarRoadMap, TileCells, 0);
		if (!TestTrue(*(What + TEXT(": the GPU's stage over every page whole")), Whole && Whole->bOk)) continue;
		FTerraceMoved Got;
		TSet<FIntPoint> GotCut;
		CSCityTerraceRoadCutBoundTests_Cells(*Whole, Got, GotCut);
		TestEqual(*(What + TEXT(": the GPU's cut, the twin's")), CSCityTerraceRoadCutBoundTests_Differ(*this, What, Got, FarMoved), 0);
		TestEqual(*(What + TEXT(": the GPU's cells as cut, the twin's")), CSCityTerraceRoadCutBoundTests_DifferCut(*this, What, GotCut, FarExtra.CutMoved), 0);
	}
	// A layout of four of the pages (the terrace two steps up's), the reach kept to: the GPU's stage as the twin over the same pages, flags too.
	const TArray<FIntPoint> Four = { Pages, Pages + FIntPoint(1, 0), Pages + FIntPoint(0, 1), Pages + FIntPoint(1, 1) };
	FTerraceCutTwinExtra FourExtra;
	const FTerraceMoved FourMoved = CutTerracesByRoads(FarAt, Four, *FarRoads, 75.0, TerraceCut::WorkAll, TerraceCut::BoundReach, &FourExtra);
	const TSharedPtr<FTerraceCutResult> Bounded = CSCityTerraceRoadCutBoundTests_Stage(FarMap, Four, *FarRoadMap, 72, TerraceCut::BoundReach);
	if (TestTrue(TEXT("50 km off, four pages: the GPU's stage landed"), Bounded.IsValid()))
	{
		TestEqual(TEXT("50 km off, four pages: the GPU's flags, the twin's"), int32(Bounded->Flags), int32(FourExtra.Flags));
		if (Bounded->bOk)
		{
			FTerraceMoved Got;
			TSet<FIntPoint> GotCut;
			CSCityTerraceRoadCutBoundTests_Cells(*Bounded, Got, GotCut);
			TestEqual(TEXT("50 km off, four pages: the GPU's cut, the twin's"), CSCityTerraceRoadCutBoundTests_Differ(*this, TEXT("50 km off, four pages"), Got, FourMoved), 0);
			TestEqual(TEXT("50 km off, four pages: the GPU's cells as cut, the twin's"), CSCityTerraceRoadCutBoundTests_DifferCut(*this, TEXT("50 km off, four pages"), GotCut, FourExtra.CutMoved), 0);
		}
		AddInfo(FString::Printf(TEXT("50 km off: %d cells moved over every page, %d by the cut; over four pages %d (flags %u)"), FarMoved.Num(), FarExtra.CutMoved.Num(), FourMoved.Num(), FourExtra.Flags));
	}
	return true;
}

#endif
