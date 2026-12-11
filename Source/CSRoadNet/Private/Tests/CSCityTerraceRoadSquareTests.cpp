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
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "Tests/AutomationEditorCommon.h"

#include <random>

// CityEditGpu wave 8 T8, B4 (3) (the user's ruling of 2026-11-23; CSCityTerraceCut.h has the rule): a level's edge cut by a road at a slant squared
// at the road. The CPU's twin on a terrace crossed by straight roads at 30, 45, 60 and 80 degrees to its side and by a curved one (each crossing
// whose acute side stands off the road by a wall comes out square to the road's edge, one flush with the road keeps its angle), at right angles
// (nothing moved), and with the cut; the GPU's stage against it, cell for cell, on those and on random fields; and a road network over a terrace,
// the GPU's path and the CPU's alike, the squaring gone with the road and with CSCity.TerraceRoadSquare 0.
// CityEditGpu C3: the roads that cut are road maps'. A shape's roads are straight synthetic roads (CSRoad::FRoadMapSyntheticRoad), a curved one
// a straight one every 2 degrees; the twin reads their records made on the CPU, or the mirror of a map of their own, which the GPU's stage
// reads.

namespace
{
using namespace CSCity;

// A side of a road's surface where the ground meets it (world cm): from A to B, and the way out of the road.
struct FCSCityTerraceRoadSquareTests_Edge
{
	FVector2D A = FVector2D::ZeroVector;
	FVector2D B = FVector2D::ZeroVector;
	FVector2D Out = FVector2D::ZeroVector;
};

// A field of terrace cells, the roads over it (straight synthetic roads, world cm; their map's origin the world's), their sides and their
// surface's height.
struct FCSCityTerraceRoadSquareTests_Field
{
	TMap<FIntPoint, int16> Cells;
	TArray<CSRoad::FRoadMapSyntheticRoad> Roads;
	TArray<FCSCityTerraceRoadSquareTests_Edge> Edges;
	double RoadZ = 0.0;

	// Cells X0 <= x < X1, Y0 <= y < Y1 painted Level.
	void Paint(int32 X0, int32 Y0, int32 X1, int32 Y1, int16 Level)
	{
		for (int32 Y = Y0; Y < Y1; Y++) for (int32 X = X0; X < X1; X++) Cells.Add(FIntPoint(X, Y), Level);
	}

	// A straight synthetic road from A to B, HalfWidth either side, its surface at Z (its corners A and B each HalfWidth to either side); its nodes
	// its own. Its sides not told.
	void Piece(const FVector2D& A, const FVector2D& B, double HalfWidth, double Z)
	{
		CSRoad::FRoadMapSyntheticRoad& Out = Roads.AddDefaulted_GetRef();
		Out.Key = uint64(Roads.Num());
		Out.StartNode = 1000000 + Out.Key * 2;
		Out.EndNode = Out.StartNode + 1;
		Out.Start = FVector(A, Z);
		Out.End = FVector(B, Z);
		Out.HalfWidth = HalfWidth;
	}

	// A flat strip of road from A to B, HalfWidth either side, its surface at Z.
	void Road(const FVector2D& A, const FVector2D& B, double HalfWidth, double Z)
	{
		const FVector2D Along = (B - A).GetSafeNormal();
		const FVector2D Side(-Along.Y, Along.X);
		Piece(A, B, HalfWidth, Z);
		Edges.Add({ A - Side * HalfWidth, B - Side * HalfWidth, -Side });
		Edges.Add({ A + Side * HalfWidth, B + Side * HalfWidth, Side });
		RoadZ = Z;
	}

	// A flat road along an arc round Centre, Radius to its middle, from angle From to To (degrees): a straight road every 2 degrees (the chord of
	// the middle from step to step), run on at either end by HalfWidth tan 1 degree along itself (a synthetic road has no junction's share, so it
	// ends square to itself: so run on, the outer side leaves no gap between one step and the next and the inner side overlaps). Its sides the
	// arc's chords at Radius less and more HalfWidth, from step to step.
	void Arc(const FVector2D& Centre, double Radius, double From, double To, double HalfWidth, double Z)
	{
		const int32 Steps = FMath::Max(1, FMath::CeilToInt32(FMath::Abs(To - From) / 2.0));
		auto At = [&](int32 K, double R)
		{
			const double A = FMath::DegreesToRadians(From + (To - From) * double(K) / double(Steps));
			return Centre + FVector2D(FMath::Cos(A), FMath::Sin(A)) * R;
		};
		const double On = HalfWidth * FMath::Tan(FMath::DegreesToRadians(1.0));
		for (int32 K = 0; K < Steps; K++)
		{
			const FVector2D Way = (At(K + 1, Radius) - At(K, Radius)).GetSafeNormal();
			Piece(At(K, Radius) - Way * On, At(K + 1, Radius) + Way * On, HalfWidth, Z);
			const FVector2D Outward = ((At(K, Radius) + At(K + 1, Radius)) * 0.5 - Centre).GetSafeNormal();
			Edges.Add({ At(K, Radius - HalfWidth), At(K + 1, Radius - HalfWidth), -Outward });
			Edges.Add({ At(K, Radius + HalfWidth), At(K + 1, Radius + HalfWidth), Outward });
		}
		RoadZ = Z;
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

	FTerraceMoved Run(uint32 Work) const
	{
		return CutTerracesByRoads([this](int32 X, int32 Y) { return Painted(X, Y); }, Pages(), *CutRoads(), 75.0, Work);
	}

	// The roads written to a road map of their own (its origin the world's), its mirror caught up (null: it did not catch up).
	TSharedPtr<CSRoad::FRoadMapGpu> Map() const
	{
		const TSharedRef<CSRoad::FRoadMapGpu> Out = MakeShared<CSRoad::FRoadMapGpu>(FVector2D::ZeroVector);
		if (Roads.Num() > 0) Out->WriteSyntheticForTest(Roads);
		if (!Out->CatchUpMirror()) return nullptr;
		return Out;
	}

	// The cells as Moved leaves them.
	TMap<FIntPoint, int16> After(const FTerraceMoved& Moved) const
	{
		TMap<FIntPoint, int16> Out = Cells;
		for (const TPair<FIntPoint, int16>& Pair : Moved)
		{
			if (Pair.Value == TerraceNone) Out.Remove(Pair.Key);
			else Out.Add(Pair.Key, Pair.Value);
		}
		return Out;
	}
};

// The switches Set sets, each put back as it was.
struct FCSCityTerraceRoadSquareTests_Switches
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

	~FCSCityTerraceRoadSquareTests_Switches()
	{
		for (int32 I = Was.Num() - 1; I >= 0; I--) Was[I].Key->Set(Was[I].Value, ECVF_SetByCode);
	}
};

// The base: the ground at level 0 over 512 x 512 cells (pages 0..3 each way), a terrace two steps up (150 cm) over cells Lo..Hi - 1 each way.
constexpr int32 CSCityTerraceRoadSquareTests_Lo = 160;
constexpr int32 CSCityTerraceRoadSquareTests_Hi = 352;

FCSCityTerraceRoadSquareTests_Field CSCityTerraceRoadSquareTests_Base()
{
	FCSCityTerraceRoadSquareTests_Field Field;
	Field.Paint(0, 0, 512, 512, 0);
	Field.Paint(CSCityTerraceRoadSquareTests_Lo, CSCityTerraceRoadSquareTests_Lo, CSCityTerraceRoadSquareTests_Hi, CSCityTerraceRoadSquareTests_Hi, 2);
	return Field;
}

// A flat road 10 m wide, its surface at Z, across the terrace's west side at cell row 256, Degrees off the side (its way into the terrace Degrees
// from north), 40 m either side of the side, a little off the cells' corners.
void CSCityTerraceRoadSquareTests_Across(FCSCityTerraceRoadSquareTests_Field& Field, double Degrees, double Z = 0.0)
{
	const double A = FMath::DegreesToRadians(Degrees);
	const FVector2D Way(FMath::Sin(A), FMath::Cos(A));
	const FVector2D At(CSCityTerraceRoadSquareTests_Lo * TerraceCellCm + 3.1, 256.0 * TerraceCellCm + 7.3);
	Field.Road(At - Way * 4000.0, At + Way * 4000.0, 500.0, Z);
}

// Where the terrace's outline (2 against 0) crosses a road's side: the acute angle between the outline's edge there and the road's side (degrees),
// as the cells are outlined now (per tile, stitched, as the field's) and as painted (the square's side), and whether the acute side as painted is
// the terrace's or the ground's and whether the road stands off it by a wall (half a step or more off its top): what squaring cuts.
struct FCSCityTerraceRoadSquareTests_Crossing
{
	FVector2D At = FVector2D::ZeroVector;
	double Degrees = 0.0;
	double PaintedDegrees = 0.0;
	bool bTerraceAcute = false;
	bool bWall = false;
};

double CSCityTerraceRoadSquareTests_Cross(const FVector2D& A, const FVector2D& B)
{
	return A.X * B.Y - A.Y * B.X;
}

TArray<FCSCityTerraceRoadSquareTests_Crossing> CSCityTerraceRoadSquareTests_Crossings(const FCSCityTerraceRoadSquareTests_Field& Field, const TMap<FIntPoint, int16>& Cells)
{
	TArray<FCSCityTerraceRoadSquareTests_Crossing> Out;
	FTerraceTileCache Tiles(144);
	TArray<FIntPoint> Some;
	Cells.GetKeys(Some);
	Tiles.RecomputeAll([&Cells](int32 X, int32 Y) { return CSCityTerraceGpuTestUtils::CellOf(Cells, X, Y); }, Some, FTerraceVectorSettings());
	const TArray<FTerraceChain> Chains = StitchTerraceChains(Tiles.AllChains());
	const double Lo = CSCityTerraceRoadSquareTests_Lo * TerraceCellCm;
	const double Hi = CSCityTerraceRoadSquareTests_Hi * TerraceCellCm;
	for (const FTerraceChain& Chain : Chains)
	{
		if (Chain.Left != 2 || Chain.Right != 0) continue;
		const int32 Count = Chain.Points.Num();
		const int32 Segments = Chain.bClosed ? Count : Count - 1;
		for (int32 I = 0; I < Segments; I++)
		{
			const FVector2D P = Chain.Points[I];
			const FVector2D R = Chain.Points[(I + 1) % Count] - P;
			for (const FCSCityTerraceRoadSquareTests_Edge& Edge : Field.Edges)
			{
				const FVector2D E = Edge.B - Edge.A;
				const double Den = CSCityTerraceRoadSquareTests_Cross(R, E);
				if (FMath::Abs(Den) < 1e-9) continue;
				const double T = CSCityTerraceRoadSquareTests_Cross(Edge.A - P, E) / Den;
				const double S = CSCityTerraceRoadSquareTests_Cross(Edge.A - P, R) / Den;
				if (T < 0.0 || T > 1.0 || S < 0.0 || S > 1.0) continue;
				FCSCityTerraceRoadSquareTests_Crossing& One = Out.AddDefaulted_GetRef();
				One.At = P + R * T;
				const FVector2D Along = E.GetSafeNormal();
				One.Degrees = FMath::RadiansToDegrees(FMath::Acos(FMath::Min(1.0, FMath::Abs(FVector2D::DotProduct(R.GetSafeNormal(), Along)))));
				// The square's side nearest the crossing: its way, and the way into the square.
				const double ToSide[4] = { FMath::Abs(One.At.X - Lo), FMath::Abs(One.At.X - Hi), FMath::Abs(One.At.Y - Lo), FMath::Abs(One.At.Y - Hi) };
				int32 Nearest = 0;
				for (int32 K = 1; K < 4; K++) if (ToSide[K] < ToSide[Nearest]) Nearest = K;
				const FVector2D Into = Nearest == 0 ? FVector2D(1.0, 0.0) : (Nearest == 1 ? FVector2D(-1.0, 0.0) : (Nearest == 2 ? FVector2D(0.0, 1.0) : FVector2D(0.0, -1.0)));
				FVector2D SideOut(-Into.Y, Into.X);
				if (FVector2D::DotProduct(SideOut, Edge.Out) < 0.0) SideOut = -SideOut;
				const FVector2D RoadIn = FVector2D::DotProduct(Along, Into) >= 0.0 ? Along : -Along;
				const double Sector = FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(FVector2D::DotProduct(SideOut, RoadIn), -1.0, 1.0)));
				One.PaintedDegrees = FMath::Min(Sector, 180.0 - Sector);
				One.bTerraceAcute = Sector < 90.0;
				const double AcuteTop = One.bTerraceAcute ? 150.0 : 0.0;
				One.bWall = FMath::Abs(Field.RoadZ - AcuteTop) >= TerraceCutRise(75.0);
			}
		}
	}
	return Out;
}

// Every crossing as squaring leaves it where its acute side as painted is sharper than RoadSquareDegrees and stands off the road by a wall: square
// to the road (Square degrees or more: an edge fitted to the cells, square to the road's edge fitted round where the edge met it) where it was
// painted 75 degrees or less to the road; nearer square than that, at least halfway from as painted to square (CSCityTerraceCut.h: the fit of the
// cells takes the cut's first cells into the edge before it, the more the nearer square). Else as painted (within 3 degrees). How many were
// squared.
int32 CSCityTerraceRoadSquareTests_Check(FAutomationTestBase& Test, const FString& What, const FCSCityTerraceRoadSquareTests_Field& Field, const TMap<FIntPoint, int16>& Cells, double Square = 87.0)
{
	int32 Squared = 0;
	const TArray<FCSCityTerraceRoadSquareTests_Crossing> Crossings = CSCityTerraceRoadSquareTests_Crossings(Field, Cells);
	FString Told;
	for (const FCSCityTerraceRoadSquareTests_Crossing& One : Crossings)
	{
		const bool bSquare = One.bWall && One.PaintedDegrees < TerraceCut::RoadSquareDegrees;
		Told += FString::Printf(TEXT(" (%.0f, %.0f): %.2f as painted %.2f%s%s;"), One.At.X, One.At.Y, One.Degrees, One.PaintedDegrees, One.bTerraceAcute ? TEXT(", the terrace's") : TEXT(", the ground's"),
			bSquare ? TEXT(", squared") : TEXT(""));
		if (bSquare)
		{
			Squared++;
			const double Wanted = One.PaintedDegrees <= 75.0 ? Square : One.PaintedDegrees + 0.5 * (90.0 - One.PaintedDegrees);
			if (One.Degrees < Wanted) Test.AddError(FString::Printf(TEXT("%s: the crossing at (%.0f, %.0f) is %.2f degrees to the road, wanted %.2f or more (as painted %.2f)"), *What, One.At.X, One.At.Y,
				One.Degrees, Wanted, One.PaintedDegrees));
		}
		else if (FMath::Abs(One.Degrees - One.PaintedDegrees) > 3.0)
		{
			Test.AddError(FString::Printf(TEXT("%s: the crossing at (%.0f, %.0f) is %.2f degrees to the road, wanted as painted (%.2f)"), *What, One.At.X, One.At.Y, One.Degrees, One.PaintedDegrees));
		}
	}
	Test.AddInfo(FString::Printf(TEXT("%s: %d crossings:%s"), *What, Crossings.Num(), *Told));
	return Squared;
}

// The tiles over a field's pages (Cells wide), row by row.
TArray<FIntPoint> CSCityTerraceRoadSquareTests_TilesOver(const TArray<FIntPoint>& Pages, int32 Cells)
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
struct FCSCityTerraceRoadSquareTests_Landed
{
	bool bLanded = false;
	FTerraceTilesGpuResult Result;
};

// The GPU's outlines of Cells as they are painted (no stage), the tiles Tiles, waited for.
bool CSCityTerraceRoadSquareTests_Plain(const TMap<FIntPoint, int16>& Cells, const TArray<FIntPoint>& Tiles, int32 TileCells, FTerraceTilesGpuResult& Out)
{
	const TSharedRef<FCSCityTerraceRoadSquareTests_Landed> Landed = MakeShared<FCSCityTerraceRoadSquareTests_Landed>();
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

// A field's stage (Work) on the GPU reading the road map Map, at the head of a run of every tile over its pages and the ring round them, every
// tile read back, waited for.
bool CSCityTerraceRoadSquareTests_Gpu(const FCSCityTerraceRoadSquareTests_Field& Field, const CSRoad::FRoadMapGpu& Map, uint32 Work, int32 TileCells, FTerraceTilesGpuResult& Out)
{
	const TArray<FIntPoint> Pages = Field.Pages();
	FTerraceCutStageDesc Desc;
	Desc.Pages = Pages;
	Desc.Maps.Add({ Map.GetData(), Map.GetSerial(), Map.NumRoads() });
	Desc.Work = Work;
	Desc.TerraceStep = 75.0;
	Desc.TileCells = TileCells;
	const TSharedRef<FTerraceCutTable> Table = MakeShared<FTerraceCutTable>();
	const TArray<FIntPoint> Over = CSCityTerraceRoadSquareTests_TilesOver(Pages, TileCells);
	for (const FIntPoint& Key : Over)
	{
		bool bFresh = true;
		const int32 Slot = Table->Acquire(Key, bFresh);
		Desc.Candidates.Add({ Key, Slot, bFresh, true });
	}
	Desc.Table = Table->Gpu;
	Desc.TableSlots = uint32(Table->Capacity());
	const TSharedPtr<FTerraceCutStage> Stage = MakeShared<FTerraceCutStage>(MoveTemp(Desc));
	const TSharedRef<FCSCityTerraceRoadSquareTests_Landed> Landed = MakeShared<FCSCityTerraceRoadSquareTests_Landed>();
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

// The GPU's cells (its stage reading the field's roads from a map of their own) against the CPU's twin's over that map's mirror, cell for cell,
// and the tiles worked out from the cut copy against the GPU's from the cells as cut painted, bit for bit: how many differ (the first few told).
// OutMoved: the cells the CPU's moved.
int32 CSCityTerraceRoadSquareTests_Compare(FAutomationTestBase& Test, const FString& What, const FCSCityTerraceRoadSquareTests_Field& Field, uint32 Work, int32 TileCells, int32* OutMoved = nullptr)
{
	const TSharedPtr<CSRoad::FRoadMapGpu> Map = Field.Map();
	if (!Map)
	{
		Test.AddError(FString::Printf(TEXT("%s: the road map's mirror did not catch up"), *What));
		return 1;
	}
	FTerraceTilesGpuResult Gpu;
	if (!CSCityTerraceRoadSquareTests_Gpu(Field, *Map, Work, TileCells, Gpu) || !Gpu.bOk || !Gpu.bCut || !Gpu.Cut || !Gpu.Cut->bOk)
	{
		Test.AddError(FString::Printf(TEXT("%s: the GPU's run did not come back whole (flags %u, cut flags %u)"), *What, Gpu.Flags, Gpu.Cut ? Gpu.Cut->Flags : 0u));
		return 1;
	}
	TArray<FTerraceCutNetIn> Nets;
	Nets.Add({ TEXT("A"), Map.Get() });
	const FTerraceMoved Cpu = CutTerracesByRoads([&Field](int32 X, int32 Y) { return Field.Painted(X, Y); }, Field.Pages(), *MakeTerraceCutRoads(Nets, nullptr), 75.0, Work);
	FTerraceMoved Got;
	for (const TPair<FIntPoint, FTerraceMoved>& Pair : Gpu.Cut->Cells) Got.Append(Pair.Value);
	if (OutMoved) *OutMoved = Cpu.Num();
	int32 Differ = 0;
	for (const TPair<FIntPoint, int16>& Pair : Cpu)
	{
		const int16* Found = Got.Find(Pair.Key);
		if (Found && *Found == Pair.Value) continue;
		if (Differ++ < 3) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) to %d on the CPU, %s on the GPU"), *What, Pair.Key.X, Pair.Key.Y, Pair.Value, Found ? *FString::FromInt(*Found) : TEXT("not moved")));
	}
	for (const TPair<FIntPoint, int16>& Pair : Got)
	{
		if (Cpu.Contains(Pair.Key)) continue;
		if (Differ++ < 3) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) to %d on the GPU, not on the CPU"), *What, Pair.Key.X, Pair.Key.Y, Pair.Value));
	}
	FTerraceTilesGpuResult Plain;
	if (!CSCityTerraceRoadSquareTests_Plain(Field.After(Cpu), CSCityTerraceRoadSquareTests_TilesOver(Field.Pages(), TileCells), TileCells, Plain) || !Plain.bOk)
	{
		Test.AddError(FString::Printf(TEXT("%s: the GPU's run of the cells as cut did not come back whole (flags %u)"), *What, Plain.Flags));
		return Differ + 1;
	}
	TMap<FIntPoint, const FTerraceTile*> PlainTiles;
	for (int32 I = 0; I < FMath::Min(Plain.Tiles.Num(), Plain.Results.Num()); I++) PlainTiles.Add(Plain.Tiles[I], &Plain.Results[I]);
	const FTerraceTile Empty;
	int32 Copy = 0;
	for (int32 I = 0; I < FMath::Min(Gpu.Tiles.Num(), Gpu.Results.Num()); I++)
	{
		const FTerraceTile* const* Painted = PlainTiles.Find(Gpu.Tiles[I]);
		double Worst = 0.0;
		const FString Why = CSCityTerraceGpuTestUtils::TileDifference(Gpu.Results[I], Painted ? **Painted : Empty, Worst);
		if (Why.IsEmpty() && Worst <= 0.0) continue;
		if (Copy++ < 3) Test.AddError(FString::Printf(TEXT("%s: tile (%d, %d) from the cut copy against the GPU's from the cells as cut painted: %s"), *What, Gpu.Tiles[I].X, Gpu.Tiles[I].Y,
			Why.IsEmpty() ? *FString::Printf(TEXT("%.4f cm apart"), Worst) : *Why));
	}
	Test.TestEqual(FString::Printf(TEXT("%s: the GPU's cells, the CPU's"), *What), Differ, 0);
	Test.TestEqual(FString::Printf(TEXT("%s: the tiles from the cut copy, the GPU's from the cells as cut painted"), *What), Copy, 0);
	return Differ + Copy;
}
}

// The CPU's twin (CutTerracesByRoads, squaring alone) on the base crossed at 30, 45, 60 and 80 degrees to its west side by a road at the ground's
// level: the crossing where the terrace has the acute side (its top a wall over the road) comes out square to the road, the other (the ground's
// acute side, flush with the road) as painted; the same road on the terrace's top: the ground's side squared instead (the road a wall over it), the
// terrace's left. At right angles: nothing moved. A curved road. Squaring after the cut: a road right across the terrace at 30 degrees, its north
// piece dropped, the kept piece's acute crossing squared.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadSquareTest, "PCGPlugins.CSRoadNet.City.TerraceRoadSquare",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityTerraceRoadSquareTest::RunTest(const FString& Parameters)
{
	TestEqual(TEXT("the angle: 87 degrees"), TerraceCut::RoadSquareDegrees, 87.0);
	for (const double Degrees : { 30.0, 45.0, 60.0, 80.0 })
	{
		FCSCityTerraceRoadSquareTests_Field Field = CSCityTerraceRoadSquareTests_Base();
		CSCityTerraceRoadSquareTests_Across(Field, Degrees);
		const FTerraceMoved Moved = Field.Run(TerraceCut::WorkSquare);
		const FString What = FString::Printf(TEXT("%.0f degrees"), Degrees);
		int32 Wrong = 0;
		for (const TPair<FIntPoint, int16>& Pair : Moved) Wrong += Pair.Value == 0 && Field.Painted(Pair.Key.X, Pair.Key.Y) == 2 ? 0 : 1;
		TestEqual(FString::Printf(TEXT("%s: only the terrace's cells moved, to the ground's level (%d moved)"), *What, Moved.Num()), Wrong, 0);
		TestTrue(FString::Printf(TEXT("%s: squared"), *What), CSCityTerraceRoadSquareTests_Check(*this, What, Field, Field.After(Moved)) > 0);
	}
	{
		FCSCityTerraceRoadSquareTests_Field Field = CSCityTerraceRoadSquareTests_Base();
		CSCityTerraceRoadSquareTests_Across(Field, 45.0, 150.0);
		const FTerraceMoved Moved = Field.Run(TerraceCut::WorkSquare);
		int32 Wrong = 0;
		for (const TPair<FIntPoint, int16>& Pair : Moved) Wrong += Pair.Value == 2 && Field.Painted(Pair.Key.X, Pair.Key.Y) == 0 ? 0 : 1;
		TestEqual(FString::Printf(TEXT("on the terrace's top: only the ground's cells moved, to the terrace's level (%d moved)"), Moved.Num()), Wrong, 0);
		TestTrue(TEXT("on the terrace's top: squared"), CSCityTerraceRoadSquareTests_Check(*this, TEXT("on the terrace's top"), Field, Field.After(Moved)) > 0);
	}
	{
		FCSCityTerraceRoadSquareTests_Field Field = CSCityTerraceRoadSquareTests_Base();
		Field.Road(FVector2D(5000.0, 256.0 * TerraceCellCm + 7.3), FVector2D(13000.0, 256.0 * TerraceCellCm + 7.3), 500.0, 0.0);
		TestEqual(TEXT("at right angles: nothing moved"), Field.Run(TerraceCut::WorkSquare).Num(), 0);
	}
	{
		// An arc round (20 m, 190 m) of 75 m, from 60 degrees south of east to 25: across the west side at about 37 degrees. Where the squared
		// edge crosses the road's side the road has turned from where the edge met it (some 8 cells on, 2.8 degrees at 81 m): square within 6.
		FCSCityTerraceRoadSquareTests_Field Field = CSCityTerraceRoadSquareTests_Base();
		Field.Arc(FVector2D(2000.0 + 3.1, 19000.0 + 7.3), 7500.0, -60.0, -25.0, 600.0, 0.0);
		const FTerraceMoved Moved = Field.Run(TerraceCut::WorkSquare);
		TestTrue(TEXT("curved: squared"), CSCityTerraceRoadSquareTests_Check(*this, TEXT("curved"), Field, Field.After(Moved), 84.0) > 0);
	}
	{
		// Right across the terrace from its west side to its east at 30 degrees north of east, south of its middle: the cut drops the north piece
		// (the smaller), and squaring then takes the kept south piece's acute crossing (at the east side, 60 degrees).
		FCSCityTerraceRoadSquareTests_Field Field = CSCityTerraceRoadSquareTests_Base();
		const FVector2D At(CSCityTerraceRoadSquareTests_Lo * TerraceCellCm + 3.1, 200.0 * TerraceCellCm + 7.3);
		const FVector2D Way(FMath::Cos(FMath::DegreesToRadians(30.0)), 0.5);
		Field.Road(At - Way * 4000.0, At + Way * 12000.0, 500.0, 0.0);
		const FTerraceMoved Cut = Field.Run(TerraceCut::WorkCut);
		const FTerraceMoved All = Field.Run(TerraceCut::WorkAll);
		TestTrue(TEXT("with the cut: the cut moved cells"), Cut.Num() > 0);
		TestTrue(TEXT("with the cut: squaring moved more"), All.Num() > Cut.Num());
		TestTrue(TEXT("with the cut: squared"), CSCityTerraceRoadSquareTests_Check(*this, TEXT("with the cut"), Field, Field.After(All)) > 0);
	}
	return true;
}

// The GPU's stage (CSCityTerraceCut.h) against the CPU's twin, cell for cell, with squaring: City.TerraceRoadSquare's fields (squaring alone, and with
// the cut) and random fields (levels in rectangles over the ground, straight roads at any angle and curved ones, at a level's top or off it), the
// tiles a run works out from the cut copy against the GPU's from the cells as cut; at tiles of 144 cells and of 72 (L_NCCornerTest's and the
// ground's least while its cells were 36 m).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadSquareGpuTest, "PCGPlugins.CSRoadNet.City.TerraceRoadSquareGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadSquareGpuTest::RunTest(const FString& Parameters)
{
	struct FCase
	{
		FString Name;
		FCSCityTerraceRoadSquareTests_Field Field;
		uint32 Work = TerraceCut::WorkAll;
	};
	TArray<FCase> Cases;
	for (const double Degrees : { 30.0, 45.0, 60.0, 80.0 })
	{
		FCase& One = Cases.AddDefaulted_GetRef();
		One.Name = FString::Printf(TEXT("%.0f degrees"), Degrees);
		One.Field = CSCityTerraceRoadSquareTests_Base();
		CSCityTerraceRoadSquareTests_Across(One.Field, Degrees);
		One.Work = TerraceCut::WorkSquare;
	}
	{
		FCase& One = Cases.AddDefaulted_GetRef();
		One.Name = TEXT("curved");
		One.Field = CSCityTerraceRoadSquareTests_Base();
		One.Field.Arc(FVector2D(2000.0 + 3.1, 19000.0 + 7.3), 7500.0, -60.0, -25.0, 600.0, 0.0);
		One.Work = TerraceCut::WorkSquare;
	}
	{
		FCase& One = Cases.AddDefaulted_GetRef();
		One.Name = TEXT("with the cut");
		One.Field = CSCityTerraceRoadSquareTests_Base();
		const FVector2D At(CSCityTerraceRoadSquareTests_Lo * TerraceCellCm + 3.1, 200.0 * TerraceCellCm + 7.3);
		const FVector2D Way(FMath::Cos(FMath::DegreesToRadians(30.0)), 0.5);
		One.Field.Road(At - Way * 4000.0, At + Way * 12000.0, 500.0, 0.0);
	}
	std::mt19937 Random(20261123u);
	auto Uniform = [&Random](int32 Lo, int32 Hi) { return std::uniform_int_distribution<int32>(Lo, Hi)(Random); };
	for (int32 Seed = 0; Seed < 10; Seed++)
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
		for (int32 R = 0; R < 4; R++)
		{
			const double Z = R % 2 == 0 ? Uniform(-2, 4) * 75.0 + Uniform(0, 1) * 20.0 : Uniform(-200, 300);
			const double Half = Uniform(4, 16) * 50.0 + 3.1;
			if (R < 3)
			{
				const double A = FMath::DegreesToRadians(Uniform(0, 3599) * 0.05 + 0.013);
				const FVector2D Way(FMath::Cos(A), FMath::Sin(A));
				const FVector2D At(Uniform(40, 344) * 50.0 + 7.7, Uniform(40, 344) * 50.0 + 3.3);
				One.Field.Road(At - Way * 25000.0, At + Way * 25000.0, Half, Z);
			}
			else
			{
				const double From = Uniform(0, 359);
				One.Field.Arc(FVector2D(Uniform(0, 384) * 50.0 + 1.9, Uniform(0, 384) * 50.0 + 4.1), Uniform(40, 120) * 100.0 + 3.7, From, From + Uniform(40, 120), Half, Z);
			}
		}
	}
	int32 Differ = 0;
	int32 Moved = 0;
	for (const int32 TileCells : { 144, 72 })
	{
		for (const FCase& One : Cases)
		{
			int32 Cut = 0;
			Differ += CSCityTerraceRoadSquareTests_Compare(*this, FString::Printf(TEXT("%s, tiles of %d cells"), *One.Name, TileCells), One.Field, One.Work, TileCells, &Cut);
			Moved += Cut;
		}
	}
	AddInfo(FString::Printf(TEXT("%d fields at two tile sizes: %d cells moved in all, %d differences"), Cases.Num(), Moved, Differ));
	TestTrue(TEXT("the fields moved something"), Moved > 0);
	return true;
}

// A road network over a terrace (the ground filled from its road at level 0, the terrace two steps up), a road at 30 degrees across the terrace's
// west side, CSCity.TerraceRoadSquare on (the cut off): the terrace's acute tip at the road's north side goes to the ground's level (TerraceAt),
// the obtuse side at its south side stays; the field's cells the CPU's twin's from the network's road map (its mirror caught up; CityEditGpu
// C3), its tiles those worked out anew, the ground's copy TerraceAt; the GPU's path and the CPU's (CSCity.TerraceTilesGpu 0) the same; the road
// taken away (another kept far off): the tip back; CSCity.TerraceRoadSquare 0: as painted.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceRoadSquareFieldTest, "PCGPlugins.CSRoadNet.City.TerraceRoadSquareField",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceRoadSquareFieldTest::RunTest(const FString& Parameters)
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
	FCSCityTerraceRoadSquareTests_Switches Switches;
	IConsoleVariable* TilesGpu = Switches.Set(*this, TEXT("CSCity.TerraceTilesGpu"), 1);
	IConsoleVariable* RoadCut = Switches.Set(*this, TEXT("CSCity.TerraceRoadCut"), 0);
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
	const double Half = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Medium Road")) * 0.5;
	if (!TestTrue(TEXT("the road's width"), Half > 300.0 && Half < 2000.0)) return false;
	// The terrace: x 8000..14000, y -4000..2000 (cm). The road through (8000, -1000) at 30 degrees north of east, from x 0 to 12000 (ending inside
	// the terrace, so that no cut would drop anything either).
	const double Slope = FMath::Tan(FMath::DegreesToRadians(30.0));
	const FVector2D Through(8000.0, -1000.0);
	auto YAt = [&](double X) { return Through.Y + (X - Through.X) * Slope; };
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!TestNotNull(TEXT("road"), Road)) return false;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = TEXT("Medium Road");
	Road->Spline->SetSplinePoints({ FVector(0.0, YAt(0.0), 0.0), FVector(12000.0, YAt(12000.0), 0.0) }, ESplineCoordinateSpace::World);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	// A road far north at the ground's level (it squares nothing), so that the network keeps a road once the one across is taken away.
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
	auto TopAt = [&](const FVector2D& At)
	{
		float Top = 0.0f;
		return Field->TerraceAt(At, Top) ? double(Top) : -1e9;
	};
	// The north side's crossing with the terrace's west side, and the tip there squaring cuts off (the terrace's 60 degrees between the side going
	// north and the road going east): its middle; the terrace by the south side's crossing (its 120 degrees).
	const double Rise = Half / FMath::Cos(FMath::DegreesToRadians(30.0));
	const FVector2D North(8000.0, YAt(8000.0) + Rise);
	const FVector2D Tip = North + FVector2D(50.0, 144.0);
	const FVector2D South = FVector2D(8000.0, YAt(8000.0) - Rise) + FVector2D(150.0, -150.0);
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
			if (Differ++ < 3) AddError(FString::Printf(TEXT("%s: cell (%d, %d) to %d by the CPU's twin, %s in the field"), What, Pair.Key.X, Pair.Key.Y, Pair.Value, Found ? *FString::FromInt(*Found) : TEXT("not moved")));
		}
		TestEqual(FString::Printf(TEXT("%s: the field's cells, the CPU's twin's (%d cells)"), What, Cpu.Num()), Differ, 0);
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
				if ((A && B && A->Same(*B)) || (!A && !B)) continue;
				if (Tiles++ < 3) AddError(FString::Printf(TEXT("%s: terrace tile (%d, %d) kept differs from the one worked out anew"), What, Key.X, Key.Y));
			}
		}
		TestEqual(FString::Printf(TEXT("%s: the tiles kept, those worked out anew"), What), Tiles, 0);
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

	TestEqual(TEXT("squared: the tip at the ground's level"), TopAt(Tip), 0.0);
	TestEqual(TEXT("squared: the terrace by the south side's crossing kept"), TopAt(South), 150.0);
	TestTrue(TEXT("squared: cells moved"), Field->TerraceCutCellsForTest().Num() > 0);
	Same(TEXT("squared"));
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
		TestEqual(FString::Printf(TEXT("GPU against CPU: the cells (%d)"), GpuCut.Num()), Cells, 0);
		TestEqual(TEXT("the CPU's path: the tip at the ground's level"), TopAt(Tip), 0.0);
		TilesGpu->Set(1, ECVF_SetByCode);
		Field->TerraceChains();
	}
	Settle();

	// Squaring off: as painted.
	RoadSquare->Set(0, ECVF_SetByCode);
	Settle();
	TestEqual(TEXT("squaring off: the tip as painted"), TopAt(Tip), 150.0);
	TestEqual(TEXT("squaring off: nothing moved"), Field->TerraceCutCellsForTest().Num(), 0);
	RoadSquare->Set(1, ECVF_SetByCode);
	Settle();
	TestEqual(TEXT("squaring on again: the tip at the ground's level"), TopAt(Tip), 0.0);

	// The road taken away: the tip back.
	World->DestroyActor(Road);
	Settle();
	TestEqual(TEXT("taken away: the tip back"), TopAt(Tip), 150.0);
	TestEqual(TEXT("taken away: nothing moved"), Field->TerraceCutCellsForTest().Num(), 0);
	Same(TEXT("taken away"));
	return true;
}

#endif
