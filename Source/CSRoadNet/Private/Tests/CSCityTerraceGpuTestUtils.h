// What the terrace tests share since the field's outlines are the GPU's (CityEditGpu B4, wave 5 X; CSCityFieldActor.h): the field's tiles worked
// out anew the way the field works them out (on the GPU while ACSCityFieldActor::TerraceOutlinesOnGpu, else on the CPU), so that a test of the
// wiring compares like with like, bit for bit; and the checks between the GPU's tiles and the CPU's (CSCityTerraceTilesGpu.h: chain for chain,
// each point within 0.5 cm, the same cells moved) and between a crossing's two ends.
#pragma once

#include "CoreMinimal.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFieldActor.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceTiles.h"
#include "CSCityTerraceTilesGpu.h"
#include "HAL/IConsoleManager.h"

namespace CSCityTerraceGpuTestUtils
{
using namespace CSCity;

// How far a point of the GPU's may lie from the CPU's (cm): CSCityTerraceTilesGpu.h.
inline constexpr double ToleranceCm = 0.5;

// The squaring the field works with now (CSCity.TerraceSquareCorners).
inline FTerraceVectorSettings FieldSettings()
{
	FTerraceVectorSettings Out;
	const IConsoleVariable* Square = IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.TerraceSquareCorners"));
	if (Square && Square->GetInt() == 0) Out.SharpDegrees = 0.0;
	return Out;
}

// Every painted cell of the field as its CPU's copy has it (caught up with the GPU first). CityEditGpu wave 7 T7: as its outlines are worked out
// from: the cells the roads' cut moved over them (CSCityTerraceCut.h; ACSCityFieldActor::TerraceCutCellsForTest), so that the tiles worked out
// anew from these read what the field's read.
inline TMap<FIntPoint, int16> PaintedCells(const ACSCityFieldActor& Field)
{
	TMap<FIntPoint, int16> Out;
	TArray<FBox2D> Pages;
	Field.TerracePageBoxes(Pages);
	const TFunction<int16(int32, int32)> CellAt = Field.TerraceCellReader();
	for (const FBox2D& Page : Pages)
	{
		const FIntPoint First(FMath::FloorToInt32(Page.Min.X / TerraceCellCm + 0.5), FMath::FloorToInt32(Page.Min.Y / TerraceCellCm + 0.5));
		for (int32 Y = 0; Y < TerracePageCells; Y++)
		{
			for (int32 X = 0; X < TerracePageCells; X++)
			{
				const int16 Level = CellAt(First.X + X, First.Y + Y);
				if (Level != TerraceNone) Out.Add(First + FIntPoint(X, Y), Level);
			}
		}
	}
	for (const TPair<FIntPoint, int16>& Pair : Field.TerraceCutCellsForTest())
	{
		if (Pair.Value == TerraceNone) Out.Remove(Pair.Key);
		else Out.Add(Pair.Key, Pair.Value);
	}
	return Out;
}

inline int16 CellOf(const TMap<FIntPoint, int16>& Cells, int32 X, int32 Y)
{
	const int16* Found = Cells.Find(FIntPoint(X, Y));
	return Found ? *Found : TerraceNone;
}

// Every tile with a painted cell and the ring round them worked out anew from Cells, Out's tiles' size, the field's way: on the GPU while its
// outlines are the GPU's (one run, the GPU waited for), else on the CPU (RecomputeAll). False, OutError saying why, if the GPU's did not land
// whole.
inline bool WorkOutAnew(const TMap<FIntPoint, int16>& Cells, FTerraceTileCache& Out, FString& OutError)
{
	const int32 TileCells = Out.GetTileCells();
	TSet<FIntPoint> Painted;
	for (const TPair<FIntPoint, int16>& Pair : Cells) Painted.Add(TerraceTileOf(Pair.Key, TileCells));
	if (!ACSCityFieldActor::TerraceOutlinesOnGpu())
	{
		TArray<FIntPoint> Some;
		for (const FIntPoint& Tile : Painted) Some.Add(Tile * TileCells);
		Out.RecomputeAll([&Cells](int32 X, int32 Y) { return CellOf(Cells, X, Y); }, Some, FieldSettings());
		return true;
	}
	// Kept by the run's landing, whenever it comes.
	struct FLanded
	{
		bool bLanded = false;
		FTerraceTilesGpuResult Result;
	};
	const TSharedRef<FLanded> Landed = MakeShared<FLanded>();
	const TSharedPtr<FTerraceTilesGpuRun> Run = StartTerraceTilesGpu(TerraceTilesGpuPagesOf(Cells), Painted.Array(), TileCells, FieldSettings(), [Landed](FTerraceTilesGpuResult&& Result)
	{
		Landed->Result = MoveTemp(Result);
		Landed->bLanded = true;
	});
	if (Run) Run->Wait();
	if (!Landed->bLanded || !Landed->Result.bOk)
	{
		OutError = FString::Printf(TEXT("the GPU's run of %d painted tiles %s (flags %u, %d runs)"), Painted.Num(), Landed->bLanded ? TEXT("did not come back whole") : TEXT("never landed"), Landed->Result.Flags, Landed->Result.Runs);
		return false;
	}
	Out.Land(Landed->Result.Tiles, MoveTemp(Landed->Result.Results));
	return true;
}

// The first difference between a tile of the GPU's (A) and the CPU's (B): chain for chain the same levels, closed or not, group and number of
// points, each point within ToleranceCm, the same cells moved to the same levels; empty where none. Worst: the farthest point apart (cm).
inline FString TileDifference(const FTerraceTile& A, const FTerraceTile& B, double& Worst)
{
	for (int32 C = 0; C < FMath::Min(A.Chains.Num(), B.Chains.Num()); C++)
	{
		const FTerraceChain& U = A.Chains[C];
		const FTerraceChain& V = B.Chains[C];
		if (U.Left != V.Left || U.Right != V.Right || U.bClosed != V.bClosed || U.Loop != V.Loop || U.Points.Num() != V.Points.Num())
		{
			return FString::Printf(TEXT("chain %d: levels %d|%d, closed %d, group %d, %d points against levels %d|%d, closed %d, group %d, %d points"), C, U.Left, U.Right, int32(U.bClosed), U.Loop,
				U.Points.Num(), V.Left, V.Right, int32(V.bClosed), V.Loop, V.Points.Num());
		}
		for (int32 I = 0; I < U.Points.Num(); I++)
		{
			const double Apart = FVector2D::Distance(U.Points[I], V.Points[I]);
			Worst = FMath::Max(Worst, Apart);
			if (Apart > ToleranceCm) return FString::Printf(TEXT("chain %d, point %d: (%.3f, %.3f) against (%.3f, %.3f) cm, %.4f cm apart"), C, I, U.Points[I].X, U.Points[I].Y, V.Points[I].X, V.Points[I].Y, Apart);
		}
	}
	if (A.Chains.Num() != B.Chains.Num()) return FString::Printf(TEXT("%d stretches against %d"), A.Chains.Num(), B.Chains.Num());
	for (const TPair<FIntPoint, int16>& Pair : A.Moved)
	{
		const int16* Found = B.Moved.Find(Pair.Key);
		if (!Found || *Found != Pair.Value) return FString::Printf(TEXT("cell (%d, %d) moved to %d against %s"), Pair.Key.X, Pair.Key.Y, Pair.Value, Found ? *FString::FromInt(*Found) : TEXT("not moved"));
	}
	for (const TPair<FIntPoint, int16>& Pair : B.Moved) if (!A.Moved.Contains(Pair.Key)) return FString::Printf(TEXT("cell (%d, %d) not moved against moved to %d"), Pair.Key.X, Pair.Key.Y, Pair.Value);
	return FString();
}

// Every open stretch's end on a tile's border that is not a cells' corner (a crossing, worked out from the steps round it by both tiles across
// it) that is not shared bit for bit by exactly one other end: the other tile's stretch going on, parting the same two levels, one ending there
// and one starting (as the ground's GatherGroundTerraces pairs them). Three ends or more at a point are a junction, not looked at. OutChecked:
// how many were looked at; OutFirst: where the first unpaired one is.
inline int32 UnpairedCrossings(const FTerraceTileCache& Tiles, int32& OutChecked, FVector2D& OutFirst)
{
	struct FEnd
	{
		FVector2D At;
		int16 Left;
		int16 Right;
		bool bStart;
		FIntPoint Tile;
	};
	TArray<FEnd> Ends;
	for (const FIntPoint& Key : Tiles.Keys())
	{
		for (const FTerraceChain& Chain : Tiles.Find(Key)->Chains)
		{
			if (Chain.bClosed || Chain.Points.Num() < 2) continue;
			Ends.Add({ Chain.Points[0], Chain.Left, Chain.Right, true, Key });
			Ends.Add({ Chain.Points.Last(), Chain.Left, Chain.Right, false, Key });
		}
	}
	TMap<FVector2D, TArray<int32>> At;
	for (int32 I = 0; I < Ends.Num(); I++) At.FindOrAdd(Ends[I].At).Add(I);
	const double Border = double(Tiles.GetTileCells()) * TerraceCellCm;
	auto On = [](double V, double Step) { return FMath::Fmod(V, Step) == 0.0; };
	OutChecked = 0;
	int32 Unpaired = 0;
	for (int32 I = 0; I < Ends.Num(); I++)
	{
		const FEnd& End = Ends[I];
		if (!On(End.At.X, Border) && !On(End.At.Y, Border)) continue;
		if (On(End.At.X, TerraceCellCm) && On(End.At.Y, TerraceCellCm)) continue;
		const TArray<int32>& Same = At.FindChecked(End.At);
		if (Same.Num() >= 3) continue;
		OutChecked++;
		bool bPaired = false;
		if (Same.Num() == 2)
		{
			const FEnd& Other = Ends[Same[0] == I ? Same[1] : Same[0]];
			bPaired = Other.Tile != End.Tile && Other.Left == End.Left && Other.Right == End.Right && Other.bStart != End.bStart;
		}
		if (bPaired) continue;
		if (Unpaired++ == 0) OutFirst = End.At;
	}
	return Unpaired;
}
}

#endif
