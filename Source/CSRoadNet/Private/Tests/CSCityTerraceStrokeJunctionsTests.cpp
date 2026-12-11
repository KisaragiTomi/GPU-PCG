#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityGroundKit.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceGpuTestUtils.h"
#include "CSCityTerraceTiles.h"
#include "CSRoadNetworkActor.h"
#include "Editor.h"
#include "EngineUtils.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "Tests/AutomationEditorCommon.h"

// The stroke the wave 4 measurement made on L_NCCornerTest (CityEditGpu B4, wave 4 W, 11-20): a plateau one level up, 30 m long, across the
// terrace tiles' border at x = 72 m then (its 72 m ground); with the 64 m ground the stroke starts on the border, x = 64 m. Each of its ends
// meets two other levels at a junction squaring cuts square (CSCityTerrace.h). The map
// showed the west one's cut running on past the plateau's outline: that is how the map draws outlines at two heights in perspective
// (CSCityFieldActor.h), not an outline there; the "wall" in the oblique shot was the east end's 75 cm step. This holds every layer at both ends.

namespace
{
using namespace CSCity;

// An open stretch's end: its point, its two levels, and the way it leaves the point.
struct FCSCityTerraceStrokeJunctions_End
{
	FVector2D At;
	int16 Left = TerraceNone;
	int16 Right = TerraceNone;
	FVector2D Way;
};

// The open stretches' ends within Near of At.
TArray<FCSCityTerraceStrokeJunctions_End> CSCityTerraceStrokeJunctions_Ends(const TArray<FTerraceChain>& Chains, const FVector2D& At, double Near)
{
	TArray<FCSCityTerraceStrokeJunctions_End> Out;
	for (const FTerraceChain& Chain : Chains)
	{
		const int32 N = Chain.Points.Num();
		if (Chain.bClosed || N < 2) continue;
		if (FVector2D::Distance(Chain.Points[0], At) <= Near) Out.Add({ Chain.Points[0], Chain.Left, Chain.Right, (Chain.Points[1] - Chain.Points[0]).GetSafeNormal() });
		if (FVector2D::Distance(Chain.Points.Last(), At) <= Near) Out.Add({ Chain.Points.Last(), Chain.Left, Chain.Right, (Chain.Points[N - 2] - Chain.Points.Last()).GetSafeNormal() });
	}
	return Out;
}

// The junction nearest At within Near: a point three stretches' ends or more share, three levels or more round it.
bool CSCityTerraceStrokeJunctions_Find(const TArray<FTerraceChain>& Chains, const FVector2D& At, double Near, FVector2D& OutJunction)
{
	const TArray<FCSCityTerraceStrokeJunctions_End> Ends = CSCityTerraceStrokeJunctions_Ends(Chains, At, Near);
	double Best = TNumericLimits<double>::Max();
	for (const FCSCityTerraceStrokeJunctions_End& End : Ends)
	{
		TSet<int16> Levels;
		int32 Count = 0;
		for (const FCSCityTerraceStrokeJunctions_End& Other : Ends)
		{
			if (FVector2D::Distance(Other.At, End.At) > 0.5) continue;
			Count++;
			Levels.Add(Other.Left);
			Levels.Add(Other.Right);
		}
		const double Distance = FVector2D::Distance(End.At, At);
		if (Count < 3 || Levels.Num() < 3 || Distance >= Best) continue;
		Best = Distance;
		OutJunction = End.At;
	}
	return Best < TNumericLimits<double>::Max();
}

FString CSCityTerraceStrokeJunctions_Say(const TArray<FCSCityTerraceStrokeJunctions_End>& Ends)
{
	FString Out;
	for (const FCSCityTerraceStrokeJunctions_End& End : Ends) Out += FString::Printf(TEXT(" %d|%d towards (%.3f, %.3f)"), End.Left, End.Right, End.Way.X, End.Way.Y);
	return Out;
}

// The open stretches' ends no other end shares (an outline left running into a terrace has one).
TArray<FVector2D> CSCityTerraceStrokeJunctions_Loose(const TArray<FTerraceChain>& Chains)
{
	TArray<FVector2D> Ends;
	for (const FTerraceChain& Chain : Chains)
	{
		if (Chain.bClosed || Chain.Points.Num() < 2) continue;
		Ends.Add(Chain.Points[0]);
		Ends.Add(Chain.Points.Last());
	}
	TArray<FVector2D> Out;
	for (int32 I = 0; I < Ends.Num(); I++)
	{
		bool bShared = false;
		for (int32 J = 0; J < Ends.Num() && !bShared; J++) bShared = J != I && FVector2D::Distance(Ends[I], Ends[J]) <= 0.5;
		if (!bShared) Out.Add(Ends[I]);
	}
	return Out;
}

// A point 75 cm off the middle of an edge, the level the edge has on that side and the one TerraceAt reads there.
struct FCSCityTerraceStrokeJunctions_Side
{
	FVector2D At;
	int16 Want = TerraceNone;
	int16 Has = TerraceNone;
	FVector2D A;
	FVector2D B;
};

// Within 6 m of any of Junctions, both such points of each edge 1 m long or more, where no other edge is nearer.
TArray<FCSCityTerraceStrokeJunctions_Side> CSCityTerraceStrokeJunctions_Sides(const ACSCityFieldActor& Field, const TArray<FTerraceChain>& Chains, const TArray<FVector2D>& Junctions)
{
	TArray<FCSCityTerraceStrokeJunctions_Side> Out;
	for (const FTerraceChain& Chain : Chains)
	{
		const int32 N = Chain.Points.Num();
		for (int32 E = 0; E < (Chain.bClosed ? N : N - 1); E++)
		{
			const FVector2D A = Chain.Points[E];
			const FVector2D B = Chain.Points[(E + 1) % N];
			bool bNear = false;
			for (const FVector2D& Junction : Junctions) bNear |= FVector2D::Distance(FMath::ClosestPointOnSegment2D(Junction, A, B), Junction) <= 600.0;
			if (!bNear || FVector2D::Distance(A, B) < 100.0) continue;
			const FVector2D Along = (B - A).GetSafeNormal();
			const FVector2D LeftOf(-Along.Y, Along.X);
			for (const int32 Side : { 1, -1 })
			{
				const FVector2D P = (A + B) * 0.5 + LeftOf * (75.0 * Side);
				bool bOther = false;
				for (const FTerraceChain& Other : Chains)
				{
					const int32 M = Other.Points.Num();
					for (int32 F = 0; F < (Other.bClosed ? M : M - 1) && !bOther; F++)
					{
						const FVector2D C = Other.Points[F];
						const FVector2D D = Other.Points[(F + 1) % M];
						if (C.Equals(A, 0.01) && D.Equals(B, 0.01)) continue;
						bOther = FVector2D::Distance(FMath::ClosestPointOnSegment2D(P, C, D), P) < 74.0;
					}
				}
				if (bOther) continue;
				FCSCityTerraceStrokeJunctions_Side& One = Out.AddDefaulted_GetRef();
				One.At = P;
				One.Want = Side > 0 ? Chain.Left : Chain.Right;
				One.Has = Field.SquaredTerraceCell(FMath::FloorToInt32(P.X / TerraceCellCm), FMath::FloorToInt32(P.Y / TerraceCellCm));
				One.A = A;
				One.B = B;
			}
		}
	}
	return Out;
}

int32 CSCityTerraceStrokeJunctions_WrongSides(const TArray<FCSCityTerraceStrokeJunctions_Side>& Sides)
{
	int32 Wrong = 0;
	for (const FCSCityTerraceStrokeJunctions_Side& Side : Sides) Wrong += Side.Has != Side.Want ? 1 : 0;
	return Wrong;
}
}

// After the stroke, layer by layer: (1) the terrace tiles kept are every tile worked out anew from the same cells, the field's way (no stale
// tile; the GPU's since CityEditGpu B4 wave 5 X, while CSCity.TerraceTilesGpu is on); (2) at each
// end's junction the tiles' stretches end as the whole map's VectorizeTerraces has them, and no sector round it is sharper than SharpDegrees;
// (3) no outline ends where no other does (an outline left running into a terrace would); (4) the ground's edges are the outlines' edges in
// their order, without a way across either junction; (5) the map's lines, kept a terrace tile at a time, are the lines made afresh from the
// outlines; (6) within 6 m of each junction, 75 cm either side of the middle of each edge 1 m long or more (where no other edge is nearer),
// TerraceAt reads the level the edge has on that side and the ground stands at its top.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceStrokeJunctionsTest, "PCGPlugins.CSRoadNet.City.TerraceStrokeJunctions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceStrokeJunctionsTest::RunTest(const FString& Parameters)
{
	FAutomationEditorCommonUtils::LoadMap(TEXT("/PCGPlugins/CSRoadNet/Houses/NCSimple/L_NCCornerTest"));
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	if (!TestNotNull(TEXT("L_NCCornerTest's world"), World)) return false;
	ACSCityFieldActor* Field = ACSCityFieldActor::Find(World);
	if (!TestNotNull(TEXT("its field"), Field)) return false;
	ACSRoadNetworkActor* Network = nullptr;
	for (ACSRoadNetworkActor* One : TActorRange<ACSRoadNetworkActor>(World)) Network = One;
	if (!TestNotNull(TEXT("its road network"), Network)) return false;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->Lots.BaseSide = 550.0f; // the default base box (a square about the roads) only as wide as these roads need
	Network->Rebuild();
	Network->FinishWrites();
	Field->TerraceChains();

	// The measured stroke (Saved/CityEditGpu_Wave4/Measure/scripts/shot_terrace7.py): from (64, -38) m east, 11 dabs 1.6 m apart, radius 7 m,
	// one level up.
	Field->BrushChannel = ECSCityFieldChannel::Terrace;
	Field->BrushRadius = 7.0f;
	Field->BrushTerraceLevels = 1;
	Field->BeginTerraceStroke(FVector(6400.0, -3800.0, 0.0));
	for (int32 I = 0; I < 11; I++) Field->PaintDab(FVector2D(6400.0 + I * 160.0, -3800.0));
	Field->EndPaintStroke();
	Network->Rebuild();
	Network->FinishWrites();
	const TArray<FTerraceChain> Chains = Field->TerraceChains();
	const FTerraceTileCache* Kept = Field->TerraceTilesForTest();
	if (!TestNotNull(TEXT("the field's terrace tiles"), Kept)) return false;
	FTerraceVectorSettings Settings;
	const IConsoleVariable* Square = IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.TerraceSquareCorners"));
	if (Square && Square->GetInt() == 0) Settings.SharpDegrees = 0.0;
	// The cells the outlines are worked out from: as painted, with the cells the roads' stage moved over them (CityEditGpu wave 7 T7 and wave 8
	// T8, CSCityTerraceCut.h; none while CSCity.TerraceRoadCut and CSCity.TerraceRoadSquare are off).
	const TMap<FIntPoint, int16> Cells = CSCityTerraceGpuTestUtils::PaintedCells(*Field);
	const TFunction<int16(int32, int32)> CellAt = [&Cells](int32 X, int32 Y) { return CSCityTerraceGpuTestUtils::CellOf(Cells, X, Y); };
	TArray<FIntPoint> Painted;
	Cells.GetKeys(Painted);

	// 1. The tiles kept against every tile worked out anew (CityEditGpu B4, wave 5 X: the field's way, the GPU's while its outlines are the GPU's,
	// bit for bit; CSCityTerraceGpuTestUtils.h).
	{
		FTerraceTileCache Fresh(Kept->GetTileCells());
		FString Error;
		if (!CSCityTerraceGpuTestUtils::WorkOutAnew(Cells, Fresh, Error)) AddError(TEXT("every tile worked out anew: ") + Error);
		TSet<FIntPoint> Keys;
		Keys.Append(Kept->Keys());
		Keys.Append(Fresh.Keys());
		int32 Stale = 0;
		for (const FIntPoint& Key : Keys)
		{
			const FTerraceTile* A = Kept->Find(Key);
			const FTerraceTile* B = Fresh.Find(Key);
			if (A && B && A->Same(*B)) continue;
			if (Stale++ < 4) AddError(FString::Printf(TEXT("terrace tile (%d, %d): kept with %d stretches and %d cells moved, worked out anew with %d and %d"), Key.X, Key.Y,
				A ? A->Chains.Num() : 0, A ? A->Moved.Num() : 0, B ? B->Chains.Num() : 0, B ? B->Moved.Num() : 0));
		}
		TestEqual(TEXT("terrace tiles kept that differ from the tile worked out anew"), Stale, 0);
	}

	// 2. The two junctions, west and east (world cm), against the whole map's.
	FTerraceMoved WholeMoved;
	const TArray<FTerraceChain> Whole = VectorizeTerraces(CellAt, Painted, Settings, &WholeMoved);
	const TPair<const TCHAR*, FVector2D> Spots[] = { { TEXT("west"), FVector2D(5820.0, -4155.0) }, { TEXT("east"), FVector2D(8511.0, -4373.0) } };
	TArray<FVector2D> Junctions;
	for (const TPair<const TCHAR*, FVector2D>& Spot : Spots)
	{
		FVector2D Junction;
		if (!CSCityTerraceStrokeJunctions_Find(Chains, Spot.Value, 300.0, Junction))
		{
			AddError(FString::Printf(TEXT("%s end: no junction of three levels within 3 m of (%.0f, %.0f)"), Spot.Key, Spot.Value.X, Spot.Value.Y));
			continue;
		}
		Junctions.Add(Junction);
		const TArray<FCSCityTerraceStrokeJunctions_End> Tiled = CSCityTerraceStrokeJunctions_Ends(Chains, Junction, 0.5);
		const TArray<FCSCityTerraceStrokeJunctions_End> Map = CSCityTerraceStrokeJunctions_Ends(Whole, Junction, 0.5);
		bool bSame = Tiled.Num() == Map.Num();
		for (const FCSCityTerraceStrokeJunctions_End& One : Tiled)
		{
			bool bFound = false;
			for (const FCSCityTerraceStrokeJunctions_End& Other : Map) bFound |= One.Left == Other.Left && One.Right == Other.Right && One.Way.Equals(Other.Way, 0.001);
			bSame &= bFound;
		}
		if (!bSame) AddError(FString::Printf(TEXT("%s end, (%.2f, %.2f): the tiles' stretches end there%s; the whole map's%s"), Spot.Key, Junction.X, Junction.Y,
			*CSCityTerraceStrokeJunctions_Say(Tiled), *CSCityTerraceStrokeJunctions_Say(Map)));
		TArray<double> Angles;
		for (const FCSCityTerraceStrokeJunctions_End& One : Tiled) Angles.Add(FMath::RadiansToDegrees(FMath::Atan2(One.Way.Y, One.Way.X)));
		Angles.Sort();
		double Sharpest = 360.0;
		for (int32 I = 0; I < Angles.Num(); I++) Sharpest = FMath::Min(Sharpest, I + 1 < Angles.Num() ? Angles[I + 1] - Angles[I] : Angles[0] + 360.0 - Angles[I]);
		if (Settings.SharpDegrees > 0.0 && Sharpest < Settings.SharpDegrees - 0.01) AddError(FString::Printf(TEXT("%s end, (%.2f, %.2f): a sector of %.2f degrees round it%s"), Spot.Key,
			Junction.X, Junction.Y, Sharpest, *CSCityTerraceStrokeJunctions_Say(Tiled)));
	}
	TestEqual(TEXT("the plateau's ends' junctions found"), Junctions.Num(), 2);

	// 3. Every open stretch's end is another's too.
	{
		const TArray<FVector2D> Loose = CSCityTerraceStrokeJunctions_Loose(Chains);
		for (int32 I = 0; I < FMath::Min(Loose.Num(), 4); I++) AddError(FString::Printf(TEXT("an outline ends at (%.2f, %.2f), where no other does"), Loose[I].X, Loose[I].Y));
		TestEqual(TEXT("outlines ending where no other does"), Loose.Num(), 0);
	}

	// 4. The ground's edges.
	const FGroundTerraceSource Source = GatherGroundTerraces(World, false);
	{
		int32 Edges = 0;
		int32 Wrong = 0;
		for (const FTerraceChain& Chain : Chains)
		{
			const int32 N = Chain.Points.Num();
			for (int32 E = 0; E < (Chain.bClosed ? N : N - 1); E++)
			{
				const FVector2D A = Chain.Points[E];
				const FVector2D B = Chain.Points[(E + 1) % N];
				const bool bSame = Source.Edges.IsValidIndex(Edges) && Source.Edges[Edges].A.Equals(A, 0.01) && Source.Edges[Edges].B.Equals(B, 0.01)
					&& FMath::IsNearlyEqual(Source.Edges[Edges].Left, Chain.Left != TerraceNone ? Field->TerraceTop(Chain.Left) : 0.0)
					&& FMath::IsNearlyEqual(Source.Edges[Edges].Right, Chain.Right != TerraceNone ? Field->TerraceTop(Chain.Right) : 0.0);
				if (!bSame && Wrong++ < 4) AddError(FString::Printf(TEXT("the ground's edge %d is not the outline's (%.2f, %.2f) - (%.2f, %.2f), %d|%d"), Edges, A.X, A.Y, B.X, B.Y, Chain.Left, Chain.Right));
				Edges++;
			}
		}
		TestEqual(TEXT("the ground's edges, as many as the outlines'"), Source.Edges.Num(), Edges);
		TestEqual(TEXT("the ground's edges that are not the outlines' in their order"), Wrong, 0);
		int32 Ways = 0;
		for (const FGroundTerraceEdge& Edge : Source.Edges)
		{
			for (const FVector2D& Junction : Junctions)
			{
				if (Edge.A.Equals(Junction, 0.5) && !Edge.Prev.IsNearlyZero()) Ways++;
				if (Edge.B.Equals(Junction, 0.5) && !Edge.Next.IsNearlyZero()) Ways++;
			}
		}
		TestEqual(TEXT("the ground's edges with a way across a junction"), Ways, 0);
	}

	// 5. The map's lines.
	{
		const TArray<ACSCityFieldActor::FMapLine> Drawn = Field->MapLinesForTest();
		const TArray<ACSCityFieldActor::FMapLine> Made = Field->BuildMapLines();
		int32 First = 0;
		while (First < Drawn.Num() && First < Made.Num() && Drawn[First].A.Equals(Made[First].A, 0.01) && Drawn[First].B.Equals(Made[First].B, 0.01)) First++;
		if (First < Drawn.Num() || First < Made.Num()) AddError(FString::Printf(TEXT("the map draws %d lines, the outlines make %d; the first that differs %d"), Drawn.Num(), Made.Num(), First));
	}

	// 6. Round the junctions: the cells and the ground either side of the edges.
	const TArray<FCSCityTerraceStrokeJunctions_Side> Sides = CSCityTerraceStrokeJunctions_Sides(*Field, Chains, Junctions);
	{
		int32 Wrong = 0;
		for (const FCSCityTerraceStrokeJunctions_Side& Side : Sides)
		{
			if (Side.Has == Side.Want || Wrong++ >= 4) continue;
			AddError(FString::Printf(TEXT("(%.0f, %.0f), beside the edge (%.2f, %.2f) - (%.2f, %.2f): TerraceAt reads %d, the edge says %d"), Side.At.X, Side.At.Y, Side.A.X, Side.A.Y,
				Side.B.X, Side.B.Y, Side.Has, Side.Want));
		}
		TestEqual(TEXT("cells round the junctions on the wrong side of their edge"), CSCityTerraceStrokeJunctions_WrongSides(Sides), 0);
		TestTrue(FString::Printf(TEXT("cells round the junctions looked at (%d)"), Sides.Num()), Sides.Num() >= 12);
		UCSCityGroundKit* Kit = Network->GroundKit ? Network->GroundKit.Get() : UCSCityGroundKit::Default();
		const double TileCm = double(Network->GroundTileSizeInUse) * 100.0;
		int32 Off = 0;
		for (const FCSCityTerraceStrokeJunctions_Side& Side : Sides)
		{
			if (Side.Want == TerraceNone) continue;
			const FIntPoint Key(FMath::FloorToInt32(Side.At.X / TileCm), FMath::FloorToInt32(Side.At.Y / TileCm));
			FGroundTile Tile;
			if (!Kit || !Network->GroundTileInputsForTest(Key, true, Tile))
			{
				AddError(FString::Printf(TEXT("no ground inputs for tile (%d, %d)"), Key.X, Key.Y));
				break;
			}
			const TArray<double> Heights = GroundHeights(GroundKitShape(*Kit), Tile, { Side.At });
			const double Want = Field->TerraceTop(Side.Want);
			if (Heights.Num() == 1 && FMath::IsNearlyEqual(Heights[0], Want, 1.0)) continue;
			if (Off++ < 4) AddError(FString::Printf(TEXT("the ground at (%.0f, %.0f) stands at %.1f cm, its level's top %.1f"), Side.At.X, Side.At.Y, Heights.Num() == 1 ? Heights[0] : GroundNone, Want));
		}
		TestEqual(TEXT("ground round the junctions off its level's top"), Off, 0);
	}

	// The checks themselves: an outline left running 1 m on inside the plateau, 3 m off the west junction (as the map seemed to show), is
	// caught: both its ends loose, both its sides the plateau's.
	{
		TArray<FTerraceChain> Planted = Chains;
		FTerraceChain& Stray = Planted.AddDefaulted_GetRef();
		Stray.Left = 0;
		Stray.Right = -2;
		Stray.Points = { FVector2D(6000.0, -3900.0), FVector2D(6100.0, -3900.0) };
		TestEqual(TEXT("the checks: a stray outline's loose ends"), CSCityTerraceStrokeJunctions_Loose(Planted).Num(), 2);
		TestEqual(TEXT("the checks: a stray outline's sides on the wrong level"), CSCityTerraceStrokeJunctions_WrongSides(CSCityTerraceStrokeJunctions_Sides(*Field, Planted, Junctions)), 2);
	}
	FString Where;
	for (const FVector2D& Junction : Junctions) Where += FString::Printf(TEXT(" (%.2f, %.2f)"), Junction.X, Junction.Y);
	AddInfo(FString::Printf(TEXT("%d outlines, %d terrace tiles of %d cells; junctions%s; %d points beside edges looked at; the ground's %d edges"), Chains.Num(),
		Kept->Keys().Num(), Kept->GetTileCells(), *Where, Sides.Num(), Source.Edges.Num()));
	return true;
}

#endif
