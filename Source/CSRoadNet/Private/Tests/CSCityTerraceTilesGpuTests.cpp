#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityTerrace.h"
#include "CSCityTerraceTiles.h"
#include "CSCityTerraceTilesGpu.h"
#include "CSMeshWrite.h"

#include <random>

// CityEditGpu B4, the GPU half (CSCityTerraceTilesGpu.h): the tiles worked out on the GPU against the CPU's per-tile version
// (VectorizeTerraceTile), tile for tile and chain for chain: the same chains in the same order, levels, closed or not, group, the same
// number of points, each within 0.5 cm, and the same cells moved to the same levels. The shapes and fields are the offline check's
// (Saved/CityEditGpu_Wave4/T/OfflineCheck), which ran the shader as C++ against the same CPU code: every one here came out the same there.

namespace
{
using namespace CSCity;

// The tests' tiles (72 cells, 36 m: the size their cases were made for; the ground's least is 64) and how far a point may lie from the CPU's
// (cm): a float's rounding where the CPU works in doubles moves a point by a few thousandths of a cm, an exact tie the two would decide apart
// (CSCityTerraceTilesGpu.h) by a cell or more.
constexpr int32 CSCityTerraceTilesGpuTests_TileCells = 72;
constexpr double CSCityTerraceTilesGpuTests_ToleranceCm = 0.5;

// A bitmap of terrace cells, painted as CSCityTerraceTests.cpp paints its shapes.
struct FCSCityTerraceTilesGpuTests_Bitmap
{
	TMap<FIntPoint, int16> Cells;

	void Fill(const TArray<FVector2D>& Polygon, int16 Level)
	{
		const FBox2D Box(Polygon);
		for (int32 Y = FMath::FloorToInt32(Box.Min.Y / TerraceCellCm); Y <= FMath::FloorToInt32(Box.Max.Y / TerraceCellCm); Y++)
		{
			for (int32 X = FMath::FloorToInt32(Box.Min.X / TerraceCellCm); X <= FMath::FloorToInt32(Box.Max.X / TerraceCellCm); X++)
			{
				const FVector2D P((X + 0.5) * TerraceCellCm, (Y + 0.5) * TerraceCellCm);
				bool bInside = false;
				for (int32 I = 0, J = Polygon.Num() - 1; I < Polygon.Num(); J = I++)
				{
					const FVector2D& A = Polygon[I];
					const FVector2D& B = Polygon[J];
					if ((A.Y > P.Y) != (B.Y > P.Y) && P.X < (B.X - A.X) * (P.Y - A.Y) / (B.Y - A.Y) + A.X) bInside = !bInside;
				}
				if (bInside) Cells.Add(FIntPoint(X, Y), Level);
			}
		}
	}

	void Erase(const TArray<FVector2D>& Polygon)
	{
		FCSCityTerraceTilesGpuTests_Bitmap Mask;
		Mask.Fill(Polygon, 0);
		for (const TPair<FIntPoint, int16>& Pair : Mask.Cells) Cells.Remove(Pair.Key);
	}

	// Cells X0 <= x < X1, Y0 <= y < Y1 painted Level (TerraceNone: erased).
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

	int16 At(int32 X, int32 Y) const
	{
		const int16* Found = Cells.Find(FIntPoint(X, Y));
		return Found ? *Found : TerraceNone;
	}

	FCSCityTerraceTilesGpuTests_Bitmap Shifted(const FIntPoint& By) const
	{
		FCSCityTerraceTilesGpuTests_Bitmap Out;
		for (const TPair<FIntPoint, int16>& Pair : Cells) Out.Cells.Add(Pair.Key + By, Pair.Value);
		return Out;
	}

	// The tiles with painted cells.
	TArray<FIntPoint> Tiles() const
	{
		TSet<FIntPoint> Set;
		for (const TPair<FIntPoint, int16>& Pair : Cells) Set.Add(TerraceTileOf(Pair.Key, CSCityTerraceTilesGpuTests_TileCells));
		return Set.Array();
	}
};

struct FCSCityTerraceTilesGpuTests_Shape
{
	FString Label;
	FCSCityTerraceTilesGpuTests_Bitmap Bitmap;
};

TArray<FVector2D> CSCityTerraceTilesGpuTests_Rect(const FVector2D& Centre, double HalfX, double HalfY, double Degrees)
{
	TArray<FVector2D> Out;
	for (const FVector2D& Corner : { FVector2D(-HalfX, -HalfY), FVector2D(HalfX, -HalfY), FVector2D(HalfX, HalfY), FVector2D(-HalfX, HalfY) }) Out.Add(Centre + Corner.GetRotated(Degrees));
	return Out;
}

// V's shapes: those of City.TerraceVector, City.TerraceCorners, City.TerraceTileShapes and City.TerraceTileLocality's field.
TArray<FCSCityTerraceTilesGpuTests_Shape> CSCityTerraceTilesGpuTests_VShapes()
{
	TArray<FCSCityTerraceTilesGpuTests_Shape> Out;
	const double Half = 2000.0 * FMath::Tan(FMath::DegreesToRadians(15.0));
	constexpr int32 N = CSCityTerraceTilesGpuTests_TileCells;
	const double Border = N * TerraceCellCm;
	auto Add = [&Out](const FString& Label) -> FCSCityTerraceTilesGpuTests_Bitmap&
	{
		FCSCityTerraceTilesGpuTests_Shape& Shape = Out.AddDefaulted_GetRef();
		Shape.Label = Label;
		return Shape.Bitmap;
	};
	Add(TEXT("square")).Fill(CSCityTerraceTilesGpuTests_Rect(FVector2D(500.0, 500.0), 500.0, 500.0, 0.0), 3);
	Add(TEXT("rectangle at 30 degrees")).Fill(CSCityTerraceTilesGpuTests_Rect(FVector2D(2000.0, 2000.0), 1000.0, 600.0, 30.0), 3);
	Add(TEXT("rectangle at 17 degrees")).Fill(CSCityTerraceTilesGpuTests_Rect(FVector2D(-3000.0, 1000.0), 900.0, 700.0, 17.0), 3);
	Add(TEXT("long rectangle at 8 degrees")).Fill(CSCityTerraceTilesGpuTests_Rect(FVector2D(0.0, -4000.0), 3000.0, 300.0, 8.0), 3);
	{
		TArray<FVector2D> Circle;
		for (int32 K = 0; K < 64; K++) Circle.Add(FVector2D(800.0, 0.0).GetRotated(K * 360.0 / 64.0));
		Add(TEXT("circle")).Fill(Circle, 2);
	}
	{
		FCSCityTerraceTilesGpuTests_Bitmap& B = Add(TEXT("nested"));
		B.Fill(CSCityTerraceTilesGpuTests_Rect(FVector2D(0.0, 0.0), 1000.0, 1000.0, 0.0), 1);
		B.Fill(CSCityTerraceTilesGpuTests_Rect(FVector2D(0.0, 0.0), 400.0, 400.0, 0.0), 2);
	}
	{
		FCSCityTerraceTilesGpuTests_Bitmap& B = Add(TEXT("side by side"));
		B.Fill(CSCityTerraceTilesGpuTests_Rect(FVector2D(-500.0, 0.0), 500.0, 500.0, 0.0), 1);
		B.Fill(CSCityTerraceTilesGpuTests_Rect(FVector2D(500.0, 0.0), 500.0, 500.0, 0.0), 2);
	}
	{
		FCSCityTerraceTilesGpuTests_Bitmap& B = Add(TEXT("two cells corner to corner"));
		B.Cells.Add(FIntPoint(0, 0), 1);
		B.Cells.Add(FIntPoint(1, 1), 1);
	}
	Add(TEXT("triangle")).Fill({ FVector2D(0.0, 0.0), FVector2D(2000.0, -Half), FVector2D(2000.0, Half) }, 2);
	{
		FCSCityTerraceTilesGpuTests_Bitmap& B = Add(TEXT("notch"));
		B.Fill(CSCityTerraceTilesGpuTests_Rect(FVector2D(1000.0, 1000.0), 1000.0, 1000.0, 0.0), 1);
		const double Notch = 1100.0 * FMath::Tan(FMath::DegreesToRadians(20.0));
		B.Erase({ FVector2D(1000.0, 950.0), FVector2D(1000.0 + Notch, 2050.0), FVector2D(1000.0 - Notch, 2050.0) });
	}
	{
		FCSCityTerraceTilesGpuTests_Bitmap& B = Add(TEXT("three meet"));
		B.Fill(CSCityTerraceTilesGpuTests_Rect(FVector2D(1500.0, 1000.0), 1500.0, 1000.0, 0.0), 1);
		B.Fill({ FVector2D(0.0, 0.0), FVector2D(3000.0, 0.0), FVector2D(3000.0, 1200.0) }, 2);
	}
	{
		FCSCityTerraceTilesGpuTests_Bitmap& B = Add(TEXT("in the way"));
		B.Fill({ FVector2D(0.0, 0.0), FVector2D(2000.0, -Half), FVector2D(2000.0, Half) }, 2);
		B.Fill(CSCityTerraceTilesGpuTests_Rect(FVector2D(400.0, 0.0), 50.0, 50.0, 0.0), 3);
	}
	Add(TEXT("right angles at 30 degrees")).Fill(CSCityTerraceTilesGpuTests_Rect(FVector2D(0.0, 0.0), 1000.0, 600.0, 30.0), 1);
	for (const FIntVector& At : { FIntVector(20, 20, 8), FIntVector(N, 30, 8), FIntVector(N, N, 8), FIntVector(N, 40, 16) })
	{
		FCSCityTerraceTilesGpuTests_Bitmap& B = Add(FString::Printf(TEXT("corner to corner at (%d, %d), %d cells"), At.X, At.Y, At.Z));
		B.Paint(At.X - At.Z, At.Y - At.Z, At.X, At.Y, 1);
		B.Paint(At.X, At.Y, At.X + At.Z, At.Y + At.Z, 1);
	}
	for (const FIntPoint& At : { FIntPoint(30, 30), FIntPoint(N, 40) })
	{
		FCSCityTerraceTilesGpuTests_Bitmap& B = Add(FString::Printf(TEXT("a ring pinched at (%d, %d)"), At.X, At.Y));
		B.Paint(At.X - 20, At.Y - 20, At.X + 10, At.Y + 10, 1);
		B.Paint(At.X - 10, At.Y - 10, At.X, At.Y, TerraceNone);
		B.Paint(At.X, At.Y, At.X + 10, At.Y + 10, TerraceNone);
	}
	{
		FCSCityTerraceTilesGpuTests_Bitmap& B = Add(TEXT("small loops"));
		B.Paint(40, 40, 100, 100, 1);
		B.Paint(50, 50, 51, 51, 2);
		B.Paint(55, 50, 57, 52, 2);
		B.Paint(50, 60, 51, 61, TerraceNone);
		B.Paint(55, 60, 57, 62, TerraceNone);
		B.Paint(N - 1, N - 1, N + 1, N + 1, 2);
		B.Paint(N - 1, 80, N, 81, 2);
		B.Paint(N, 85, N + 1, 86, TerraceNone);
		B.Paint(N - 1, 90, N + 1, 92, TerraceNone);
	}
	{
		FCSCityTerraceTilesGpuTests_Bitmap& B = Add(TEXT("nearly parallel"));
		B.Fill(CSCityTerraceTilesGpuTests_Rect(FVector2D(Border, 1800.0), 3000.0, 75.0, 5.0), 2);
		B.Fill({ FVector2D(1000.0, 2400.0), FVector2D(6400.0, 2400.0), FVector2D(6400.0, 3000.0), FVector2D(1000.0, 3000.0) }, 1);
		const double Rise = 5400.0 * FMath::Tan(FMath::DegreesToRadians(1.0));
		B.Fill({ FVector2D(1000.0, 3100.0), FVector2D(6400.0, 3100.0 + Rise), FVector2D(6400.0, 3700.0), FVector2D(1000.0, 3700.0) }, 3);
	}
	for (const double Degrees : { 0.0, 25.0 })
	{
		FCSCityTerraceTilesGpuTests_Bitmap& B = Add(FString::Printf(TEXT("five squares one in another at %.0f degrees"), Degrees));
		const FVector2D Corner(Border, Border);
		B.Fill(CSCityTerraceTilesGpuTests_Rect(Corner, 1500.0, 1500.0, Degrees), 1);
		B.Erase(CSCityTerraceTilesGpuTests_Rect(Corner, 1100.0, 1100.0, Degrees));
		B.Fill(CSCityTerraceTilesGpuTests_Rect(Corner, 800.0, 800.0, Degrees), 2);
		B.Fill(CSCityTerraceTilesGpuTests_Rect(Corner, 500.0, 500.0, Degrees), 1);
		B.Fill(CSCityTerraceTilesGpuTests_Rect(Corner, 200.0, 200.0, Degrees), 3);
	}
	{
		struct FSpike
		{
			const TCHAR* Label;
			FVector2D Point;
			FVector2D Way;
		};
		const FSpike Spikes[] = {
			{ TEXT("a 30 degree point on a border"), FVector2D(Border, 1500.0), FVector2D(1.0, 0.0) },
			{ TEXT("a 30 degree point 3 m past a border"), FVector2D(Border + 300.0, 1500.0), FVector2D(1.0, 0.0) },
			{ TEXT("a 30 degree point along a border"), FVector2D(1000.0, Border), FVector2D(-1.0, 0.0) },
			{ TEXT("a 30 degree point past a tile's corner"), FVector2D(Border + 100.0, Border + 100.0), FVector2D(1.0, 1.0).GetSafeNormal() },
			{ TEXT("a 30 degree point along a border, its cut past a tile's corner"), FVector2D(Border + 300.0, Border), FVector2D(1.0, 0.0) },
		};
		for (const FSpike& Spike : Spikes)
		{
			FCSCityTerraceTilesGpuTests_Bitmap& B = Add(Spike.Label);
			const FVector2D Side(-Spike.Way.Y, Spike.Way.X);
			B.Fill({ Spike.Point, Spike.Point - Spike.Way * 2000.0 + Side * Half, Spike.Point - Spike.Way * 2000.0 - Side * Half }, 2);
		}
	}
	{
		FCSCityTerraceTilesGpuTests_Bitmap& B = Add(TEXT("a junction on a border"));
		B.Paint(N - 12, 20, N, 40, 3);
		B.Paint(N, 20, N + 12, 30, 1);
		B.Paint(N, 30, N + 12, 40, 2);
	}
	{
		FCSCityTerraceTilesGpuTests_Bitmap& B = Add(TEXT("a 22 degree junction on a border"));
		B.Paint(N - 12, 20, N + 30, 40, 1);
		for (int32 X = N; X < N + 30; X++) for (int32 Y = 20; Y < 40; Y++) if (Y - 20 <= (X - N) * 0.4) B.Cells.Add(FIntPoint(X, Y), 2);
	}
	{
		FCSCityTerraceTilesGpuTests_Bitmap& B = Add(TEXT("City.TerraceTileLocality's field"));
		const FVector2D Middle(5400.0, 5400.0);
		TArray<FVector2D> Disc;
		for (int32 K = 0; K < 96; K++) Disc.Add(Middle + FVector2D(5000.0, 0.0).GetRotated(K * 360.0 / 96.0));
		B.Fill(Disc, 1);
		B.Fill(CSCityTerraceTilesGpuTests_Rect(FVector2D(3600.0, 3600.0), 1500.0, 700.0, 30.0), 2);
		TArray<FVector2D> Dip;
		for (int32 K = 0; K < 48; K++) Dip.Add(FVector2D(7000.0, 4000.0) + FVector2D(900.0, 0.0).GetRotated(K * 7.5));
		B.Fill(Dip, 0);
		B.Fill({ FVector2D(12000.0, 6000.0), FVector2D(14000.0, 6000.0 - Half), FVector2D(14000.0, 6000.0 + Half) }, 3);
	}
	return Out;
}

// A randomly painted field over about three tiles a side: rectangles, discs and wedges of random levels, some erased (the offline check's).
FCSCityTerraceTilesGpuTests_Shape CSCityTerraceTilesGpuTests_RandomField(uint32 Seed)
{
	std::mt19937 Rng(Seed);
	std::uniform_real_distribution<double> U(0.0, 1.0);
	FCSCityTerraceTilesGpuTests_Shape Shape;
	Shape.Label = FString::Printf(TEXT("random field %u"), Seed);
	const double Span = 3.0 * CSCityTerraceTilesGpuTests_TileCells * TerraceCellCm;
	const int32 Count = 4 + int32(U(Rng) * 8);
	for (int32 K = 0; K < Count; K++)
	{
		const double CX = U(Rng) * Span - Span / 3;
		const double CY = U(Rng) * Span - Span / 3;
		const FVector2D Centre(CX, CY);
		const int32 Kind = int32(U(Rng) * 3);
		TArray<FVector2D> Poly;
		if (Kind == 0)
		{
			const double HX = 300.0 + U(Rng) * 1500.0;
			const double HY = 300.0 + U(Rng) * 1200.0;
			const double Turn = U(Rng) * 90.0;
			Poly = CSCityTerraceTilesGpuTests_Rect(Centre, HX, HY, Turn);
		}
		else if (Kind == 1)
		{
			const double R = 300.0 + U(Rng) * 1500.0;
			for (int32 I = 0; I < 48; I++) Poly.Add(Centre + FVector2D(R, 0.0).GetRotated(I * 7.5));
		}
		else
		{
			const double R = 600.0 + U(Rng) * 1500.0;
			const double A0 = U(Rng) * 360.0;
			const double Wide = 15.0 + U(Rng) * 60.0;
			Poly = { Centre, Centre + FVector2D(R, 0.0).GetRotated(A0), Centre + FVector2D(R, 0.0).GetRotated(A0 + Wide) };
		}
		const double Roll = U(Rng);
		if (Roll < 0.15) Shape.Bitmap.Erase(Poly);
		else Shape.Bitmap.Fill(Poly, int16(int32(Roll * 5.0)));
	}
	return Shape;
}

// A GPU run brought on to its landing (CSMeshWrite::LandMeshWrites). False: it never landed.
bool CSCityTerraceTilesGpuTests_Run(const FCSCityTerraceTilesGpuTests_Bitmap& Bitmap, TConstArrayView<FIntPoint> Dirty, const FTerraceVectorSettings& Settings, FTerraceTilesGpuResult& Out, const FTerraceTilesGpuRoom& Room = FTerraceTilesGpuRoom())
{
	const TSharedRef<TOptional<FTerraceTilesGpuResult>> Landed = MakeShared<TOptional<FTerraceTilesGpuResult>>();
	StartTerraceTilesGpu(TerraceTilesGpuPagesOf(Bitmap.Cells), Dirty, CSCityTerraceTilesGpuTests_TileCells, Settings, [Landed](FTerraceTilesGpuResult&& Result) { *Landed = MoveTemp(Result); }, Room);
	for (int32 Round = 0; Round < 20 && !Landed->IsSet(); Round++) CSMeshWrite::LandMeshWrites();
	if (!Landed->IsSet()) return false;
	Out = MoveTemp(Landed->GetValue());
	return true;
}

// The first difference between two sets of tiles (empty: none), naming the shape, the tile, the chain and the point; the farthest point apart
// (cm) into Worst. Tolerance 0: points bit for bit.
FString CSCityTerraceTilesGpuTests_FirstDifference(const FString& Label, const TArray<FIntPoint>& Tiles, const TArray<FTerraceTile>& A, const TArray<FTerraceTile>& B, double ToleranceCm, double& Worst)
{
	if (A.Num() != Tiles.Num() || B.Num() != Tiles.Num()) return FString::Printf(TEXT("%s: %d and %d tiles for %d"), *Label, A.Num(), B.Num(), Tiles.Num());
	for (int32 T = 0; T < Tiles.Num(); T++)
	{
		const FString Tile = FString::Printf(TEXT("%s, tile (%d, %d)"), *Label, Tiles[T].X, Tiles[T].Y);
		const FTerraceTile& P = A[T];
		const FTerraceTile& Q = B[T];
		for (int32 C = 0; C < FMath::Min(P.Chains.Num(), Q.Chains.Num()); C++)
		{
			const FTerraceChain& U = P.Chains[C];
			const FTerraceChain& V = Q.Chains[C];
			if (U.Left != V.Left || U.Right != V.Right || U.bClosed != V.bClosed || U.Loop != V.Loop)
			{
				return FString::Printf(TEXT("%s, chain %d: levels %d|%d, closed %d, group %d vs levels %d|%d, closed %d, group %d"), *Tile, C, U.Left, U.Right, int32(U.bClosed), U.Loop, V.Left, V.Right, int32(V.bClosed), V.Loop);
			}
			if (U.Points.Num() != V.Points.Num()) return FString::Printf(TEXT("%s, chain %d (levels %d|%d): %d vs %d points"), *Tile, C, U.Left, U.Right, U.Points.Num(), V.Points.Num());
			for (int32 I = 0; I < U.Points.Num(); I++)
			{
				const double Apart = FVector2D::Distance(U.Points[I], V.Points[I]);
				Worst = FMath::Max(Worst, Apart);
				if (ToleranceCm > 0.0 ? Apart > ToleranceCm : U.Points[I] != V.Points[I])
				{
					return FString::Printf(TEXT("%s, chain %d, point %d of %d: (%.3f, %.3f) vs (%.3f, %.3f) cm, %.4f cm apart"), *Tile, C, I, U.Points.Num(), U.Points[I].X, U.Points[I].Y, V.Points[I].X, V.Points[I].Y, Apart);
				}
			}
		}
		if (P.Chains.Num() != Q.Chains.Num()) return FString::Printf(TEXT("%s: %d vs %d chains"), *Tile, P.Chains.Num(), Q.Chains.Num());
		for (const TPair<FIntPoint, int16>& Pair : P.Moved)
		{
			const int16* Found = Q.Moved.Find(Pair.Key);
			if (!Found || *Found != Pair.Value) return FString::Printf(TEXT("%s: cell (%d, %d) moved to %d vs %s"), *Tile, Pair.Key.X, Pair.Key.Y, Pair.Value, Found ? *FString::FromInt(*Found) : TEXT("not moved"));
		}
		for (const TPair<FIntPoint, int16>& Pair : Q.Moved) if (!P.Moved.Contains(Pair.Key)) return FString::Printf(TEXT("%s: cell (%d, %d) not moved vs moved to %d"), *Tile, Pair.Key.X, Pair.Key.Y, Pair.Value);
	}
	return FString();
}

// A shape worked out on the GPU and by the CPU per tile (its painted tiles and the ring round them), compared (above).
void CSCityTerraceTilesGpuTests_Check(FAutomationTestBase& Test, const FString& Label, const FCSCityTerraceTilesGpuTests_Bitmap& Bitmap, const FTerraceVectorSettings& Settings, double& Worst)
{
	FTerraceTilesGpuResult Gpu;
	if (!Test.TestTrue(FString::Printf(TEXT("%s: the GPU's run landed"), *Label), CSCityTerraceTilesGpuTests_Run(Bitmap, Bitmap.Tiles(), Settings, Gpu))) return;
	if (!Test.TestTrue(FString::Printf(TEXT("%s: the GPU's run came back whole (flags %u, %d runs)"), *Label, Gpu.Flags, Gpu.Runs), Gpu.bOk)) return;
	TArray<FTerraceTile> Cpu;
	for (const FIntPoint& Tile : Gpu.Tiles) Cpu.Add(VectorizeTerraceTile([&Bitmap](int32 X, int32 Y) { return Bitmap.At(X, Y); }, Tile, CSCityTerraceTilesGpuTests_TileCells, Settings));
	const FString Difference = CSCityTerraceTilesGpuTests_FirstDifference(Label, Gpu.Tiles, Cpu, Gpu.Results, CSCityTerraceTilesGpuTests_ToleranceCm, Worst);
	Test.TestTrue(FString::Printf(TEXT("%s: the GPU's tiles as the CPU's, chain for chain (%s)"), *Label, Difference.IsEmpty() ? TEXT("the same") : *Difference), Difference.IsEmpty());
}
}

// V's shapes (City.TerraceVector's, City.TerraceCorners', City.TerraceTileShapes' and City.TerraceTileLocality's field), squared and not, at the
// world's origin and moved ten tiles off it: the GPU's tiles as the CPU's per tile, chain for chain, each point within 0.5 cm.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceTilesGpuShapesTest, "PCGPlugins.CSRoadNet.City.TerraceTilesGpuShapes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceTilesGpuShapesTest::RunTest(const FString& Parameters)
{
	FTerraceVectorSettings Squared;
	FTerraceVectorSettings Unsquared;
	Unsquared.SharpDegrees = 0.0;
	double Worst = 0.0;
	for (const FCSCityTerraceTilesGpuTests_Shape& Shape : CSCityTerraceTilesGpuTests_VShapes())
	{
		for (const bool bMoved : { false, true })
		{
			const FCSCityTerraceTilesGpuTests_Bitmap Bitmap = bMoved ? Shape.Bitmap.Shifted(FIntPoint(10, 10) * CSCityTerraceTilesGpuTests_TileCells) : Shape.Bitmap;
			const FString Where = bMoved ? TEXT(", ten tiles off") : TEXT("");
			CSCityTerraceTilesGpuTests_Check(*this, FString::Printf(TEXT("%s%s, unsquared"), *Shape.Label, *Where), Bitmap, Unsquared, Worst);
			CSCityTerraceTilesGpuTests_Check(*this, FString::Printf(TEXT("%s%s, squared"), *Shape.Label, *Where), Bitmap, Squared, Worst);
		}
	}
	AddInfo(FString::Printf(TEXT("the farthest point from the CPU's: %.4f cm"), Worst));
	return true;
}

// Randomly painted fields (ten of the offline check's: rectangles, discs and wedges of random levels and holes over about nine tiles), squared and
// not: the GPU's tiles as the CPU's per tile. Seeds whose fields hold an exact tie the two decide apart (CSCityTerraceTilesGpu.h) are not here.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceTilesGpuRandomTest, "PCGPlugins.CSRoadNet.City.TerraceTilesGpuRandom",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceTilesGpuRandomTest::RunTest(const FString& Parameters)
{
	FTerraceVectorSettings Squared;
	FTerraceVectorSettings Unsquared;
	Unsquared.SharpDegrees = 0.0;
	double Worst = 0.0;
	for (const uint32 Seed : { 1001u, 1002u, 1003u, 1004u, 1005u, 1006u, 1007u, 1008u, 1009u, 1011u })
	{
		const FCSCityTerraceTilesGpuTests_Shape Shape = CSCityTerraceTilesGpuTests_RandomField(Seed);
		const FCSCityTerraceTilesGpuTests_Bitmap Bitmap = Shape.Bitmap.Shifted(FIntPoint(10, 10) * CSCityTerraceTilesGpuTests_TileCells);
		CSCityTerraceTilesGpuTests_Check(*this, Shape.Label + TEXT(", unsquared"), Bitmap, Unsquared, Worst);
		CSCityTerraceTilesGpuTests_Check(*this, Shape.Label + TEXT(", squared"), Bitmap, Squared, Worst);
	}
	AddInfo(FString::Printf(TEXT("the farthest point from the CPU's: %.4f cm"), Worst));
	return true;
}

// What no atomic's order may show (CSCityTerraceTilesGpu.h): the same field run twice comes back bit for bit the same; a tile comes back the same
// whatever other tiles run with it (one dirty tile and its ring, against every tile); and a run with too little room, run again with the room
// it said it needed, comes back as one with enough.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceTilesGpuDeterminismTest, "PCGPlugins.CSRoadNet.City.TerraceTilesGpuDeterminism",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceTilesGpuDeterminismTest::RunTest(const FString& Parameters)
{
	const FTerraceVectorSettings Settings;
	FCSCityTerraceTilesGpuTests_Shape Field;
	for (const FCSCityTerraceTilesGpuTests_Shape& Shape : CSCityTerraceTilesGpuTests_VShapes()) if (Shape.Label == TEXT("City.TerraceTileLocality's field")) Field = Shape;
	const FCSCityTerraceTilesGpuTests_Bitmap Bitmap = Field.Bitmap.Shifted(FIntPoint(10, 10) * CSCityTerraceTilesGpuTests_TileCells);
	const TArray<FIntPoint> Painted = Bitmap.Tiles();
	if (!TestTrue(TEXT("the field paints tiles"), Painted.Num() > 0)) return false;
	double Worst = 0.0;

	FTerraceTilesGpuResult First;
	FTerraceTilesGpuResult Second;
	if (!TestTrue(TEXT("twice: both runs landed whole"), CSCityTerraceTilesGpuTests_Run(Bitmap, Painted, Settings, First) && CSCityTerraceTilesGpuTests_Run(Bitmap, Painted, Settings, Second) && First.bOk && Second.bOk)) return false;
	const FString Twice = First.Tiles == Second.Tiles ? CSCityTerraceTilesGpuTests_FirstDifference(TEXT("twice"), First.Tiles, First.Results, Second.Results, 0.0, Worst) : FString(TEXT("twice: other tiles"));
	TestTrue(FString::Printf(TEXT("the same field twice: bit for bit the same (%s)"), Twice.IsEmpty() ? TEXT("the same") : *Twice), Twice.IsEmpty());

	// One dirty tile (the disc's middle) and the ring round it.
	const FIntPoint Dirty = TerraceTileOf(FIntPoint(108, 108) + FIntPoint(10, 10) * CSCityTerraceTilesGpuTests_TileCells, CSCityTerraceTilesGpuTests_TileCells);
	FTerraceTilesGpuResult Some;
	if (TestTrue(TEXT("one dirty tile: the run landed whole"), CSCityTerraceTilesGpuTests_Run(Bitmap, TArray<FIntPoint>({ Dirty }), Settings, Some) && Some.bOk))
	{
		TArray<FTerraceTile> FromAll;
		bool bFound = Some.Tiles.Num() == 9;
		for (const FIntPoint& Tile : Some.Tiles)
		{
			const int32 At = First.Tiles.IndexOfByKey(Tile);
			bFound &= At != INDEX_NONE;
			FromAll.Add(At != INDEX_NONE ? First.Results[At] : FTerraceTile());
		}
		const FString Alone = bFound ? CSCityTerraceTilesGpuTests_FirstDifference(TEXT("one dirty tile"), Some.Tiles, Some.Results, FromAll, 0.0, Worst) : FString(TEXT("not the dirty tile and its ring"));
		TestTrue(FString::Printf(TEXT("one dirty tile and its ring as in a run of every tile (%s)"), Alone.IsEmpty() ? TEXT("the same") : *Alone), Alone.IsEmpty());
	}

	// Too little room: run again until it fits.
	FTerraceTilesGpuRoom Little;
	Little.StepsPerTile = 64;
	Little.Cuts = 16;
	Little.CutCells = 1024;
	Little.OutWordsPerTile = 256;
	FTerraceTilesGpuResult Grown;
	if (TestTrue(TEXT("too little room: the run landed whole"), CSCityTerraceTilesGpuTests_Run(Bitmap, Painted, Settings, Grown, Little) && Grown.bOk))
	{
		TestTrue(FString::Printf(TEXT("too little room: run again (%d runs)"), Grown.Runs), Grown.Runs > 1);
		const FString Room = Grown.Tiles == First.Tiles ? CSCityTerraceTilesGpuTests_FirstDifference(TEXT("too little room"), First.Tiles, First.Results, Grown.Results, 0.0, Worst) : FString(TEXT("other tiles"));
		TestTrue(FString::Printf(TEXT("too little room: as a run with enough (%s)"), Room.IsEmpty() ? TEXT("the same") : *Room), Room.IsEmpty());
	}
	return true;
}

#endif
