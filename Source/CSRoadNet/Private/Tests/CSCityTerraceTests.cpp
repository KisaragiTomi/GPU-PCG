#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityTerrace.h"
#include "CSCityTerraceTiles.h"

namespace
{
using namespace CSCity;

// A bitmap of terrace cells: every cell whose middle lies in a polygon (cm) gets Level, over what is there.
struct FCSCityTerraceTests_Bitmap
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

	// Every cell whose middle lies in a polygon (cm) left with no terrace.
	void Erase(const TArray<FVector2D>& Polygon)
	{
		FCSCityTerraceTests_Bitmap Mask;
		Mask.Fill(Polygon, 0);
		for (const TPair<FIntPoint, int16>& Pair : Mask.Cells) Cells.Remove(Pair.Key);
	}

	int16 At(int32 X, int32 Y) const
	{
		const int16* Found = Cells.Find(FIntPoint(X, Y));
		return Found ? *Found : TerraceNone;
	}

	TArray<FTerraceChain> Vectorize(FTerraceMoved* OutMoved = nullptr, const FTerraceVectorSettings& Settings = FTerraceVectorSettings()) const
	{
		TArray<FIntPoint> Keys;
		Cells.GetKeys(Keys);
		return VectorizeTerraces([this](int32 X, int32 Y) { return At(X, Y); }, Keys, Settings, OutMoved);
	}
};

// The level of the cell under a point (cm) as the ground has it: as painted unless squaring a corner moved it.
int16 CSCityTerraceTests_Squared(const FCSCityTerraceTests_Bitmap& Bitmap, const FTerraceMoved& Moved, const FVector2D& P)
{
	const FIntPoint Cell(FMath::FloorToInt32(P.X / TerraceCellCm), FMath::FloorToInt32(P.Y / TerraceCellCm));
	const int16* Found = Moved.Find(Cell);
	return Found ? *Found : Bitmap.At(Cell.X, Cell.Y);
}

// The outlines' level beside a point (cm) by the side of the edge nearest it, and how far that is; false when the nearest point of the
// outlines is a corner (where one side alone does not say).
bool CSCityTerraceTests_Side(const TArray<FTerraceChain>& Chains, const FVector2D& P, int16& OutLevel, double& OutDistance)
{
	OutDistance = TNumericLimits<double>::Max();
	bool bAlong = false;
	for (const FTerraceChain& Chain : Chains)
	{
		const int32 N = Chain.Points.Num();
		for (int32 E = 0; E < (Chain.bClosed ? N : N - 1); E++)
		{
			const FVector2D& A = Chain.Points[E];
			const FVector2D D = Chain.Points[(E + 1) % N] - A;
			const double T = (P - A).Dot(D) / FMath::Max(D.SizeSquared(), 1e-9);
			const double Distance = FVector2D::Distance(P, A + D * FMath::Clamp(T, 0.0, 1.0));
			if (Distance >= OutDistance) continue;
			OutDistance = Distance;
			bAlong = T > 0.0 && T < 1.0;
			OutLevel = D.X * (P.Y - A.Y) - D.Y * (P.X - A.X) >= 0.0 ? Chain.Left : Chain.Right;
		}
	}
	return bAlong;
}

// How many points of a 25 cm grid over a box (cm), further than the ground lets an edge decide (75 cm, CSCityGround.usf) from the
// outlines and beside an edge, read a cell of another level than the outlines put there.
int32 CSCityTerraceTests_Disagree(const FCSCityTerraceTests_Bitmap& Bitmap, const TArray<FTerraceChain>& Chains, const FTerraceMoved& Moved, const FBox2D& Box)
{
	int32 Wrong = 0;
	for (double Y = Box.Min.Y + 12.5; Y < Box.Max.Y; Y += 25.0)
	{
		for (double X = Box.Min.X + 12.5; X < Box.Max.X; X += 25.0)
		{
			int16 Level = TerraceNone;
			double Distance = 0.0;
			if (CSCityTerraceTests_Side(Chains, FVector2D(X, Y), Level, Distance) && Distance > 80.0 && CSCityTerraceTests_Squared(Bitmap, Moved, FVector2D(X, Y)) != Level) Wrong++;
		}
	}
	return Wrong;
}

TArray<FVector2D> CSCityTerraceTests_Rect(const FVector2D& Centre, double HalfX, double HalfY, double Degrees)
{
	TArray<FVector2D> Out;
	for (const FVector2D& Corner : { FVector2D(-HalfX, -HalfY), FVector2D(HalfX, -HalfY), FVector2D(HalfX, HalfY), FVector2D(-HalfX, HalfY) }) Out.Add(Centre + Corner.GetRotated(Degrees));
	return Out;
}

double CSCityTerraceTests_Angle(const FVector2D& Dir)
{
	double Degrees = FMath::RadiansToDegrees(FMath::Atan2(Dir.Y, Dir.X));
	while (Degrees < 0.0) Degrees += 180.0;
	while (Degrees >= 180.0) Degrees -= 180.0;
	return Degrees;
}

double CSCityTerraceTests_Off(double A, double B)
{
	const double D = FMath::Fmod(FMath::Abs(A - B), 180.0);
	return FMath::Min(D, 180.0 - D);
}
}

// The cells' staircase turned into straight edges (CSCityGround.h): a square, a rectangle at 30 and at 17 degrees and a long thin one at 8
// degrees each come back as four corners where they were drawn, their sides at the angles they were drawn at; a circle stays a many-sided
// round; one terrace inside another is two loops; two levels side by side meet along one straight edge; cells touching at a corner stay apart.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceVectorTest, "PCGPlugins.CSRoadNet.City.TerraceVector",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityTerraceVectorTest::RunTest(const FString& Parameters)
{
	// A rectangle drawn at an angle: one loop, four corners each within 30 cm of where it was, its sides within a degree of the drawing's.
	auto Rectangle = [this](const TCHAR* Label, const FVector2D& Centre, double HalfX, double HalfY, double Degrees)
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		const TArray<FVector2D> Drawn = CSCityTerraceTests_Rect(Centre, HalfX, HalfY, Degrees);
		Bitmap.Fill(Drawn, 3);
		const TArray<FTerraceChain> Chains = Bitmap.Vectorize();
		if (!TestEqual(FString::Printf(TEXT("%s: one loop"), Label), Chains.Num(), 1)) return;
		const FTerraceChain& Chain = Chains[0];
		TestTrue(FString::Printf(TEXT("%s: closed"), Label), Chain.bClosed);
		TestTrue(FString::Printf(TEXT("%s: the terrace on the left"), Label), Chain.Left == 3 && Chain.Right == TerraceNone);
		if (!TestEqual(FString::Printf(TEXT("%s: four corners"), Label), Chain.Points.Num(), 4)) return;
		double Worst = 0.0;
		for (const FVector2D& Corner : Drawn)
		{
			double Best = TNumericLimits<double>::Max();
			for (const FVector2D& P : Chain.Points) Best = FMath::Min(Best, FVector2D::Distance(P, Corner));
			Worst = FMath::Max(Worst, Best);
		}
		TestTrue(FString::Printf(TEXT("%s: corners within 30 cm (%.1f)"), Label, Worst), Worst < 30.0);
		double WorstAngle = 0.0;
		for (int32 I = 0; I < 4; I++)
		{
			const double Angle = CSCityTerraceTests_Angle(Chain.Points[(I + 1) % 4] - Chain.Points[I]);
			WorstAngle = FMath::Max(WorstAngle, FMath::Min(CSCityTerraceTests_Off(Angle, Degrees), CSCityTerraceTests_Off(Angle, Degrees + 90.0)));
		}
		TestTrue(FString::Printf(TEXT("%s: sides within a degree (%.2f)"), Label, WorstAngle), WorstAngle < 1.0);
	};
	Rectangle(TEXT("square"), FVector2D(500.0, 500.0), 500.0, 500.0, 0.0);
	Rectangle(TEXT("30 degrees"), FVector2D(2000.0, 2000.0), 1000.0, 600.0, 30.0);
	Rectangle(TEXT("17 degrees"), FVector2D(-3000.0, 1000.0), 900.0, 700.0, 17.0);
	Rectangle(TEXT("8 degrees, long"), FVector2D(0.0, -4000.0), 3000.0, 300.0, 8.0);

	// An axis-aligned square: the corners exactly on the cells' corners.
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(500.0, 500.0), 500.0, 500.0, 0.0), 1);
		const TArray<FTerraceChain> Chains = Bitmap.Vectorize();
		bool bExact = Chains.Num() == 1 && Chains[0].Points.Num() == 4;
		if (bExact)
		{
			for (const FVector2D& P : Chains[0].Points)
			{
				bool bOne = false;
				for (const FVector2D& Corner : { FVector2D(0.0, 0.0), FVector2D(1000.0, 0.0), FVector2D(1000.0, 1000.0), FVector2D(0.0, 1000.0) }) bOne |= FVector2D::Distance(P, Corner) < 1.0;
				bExact &= bOne;
			}
		}
		TestTrue(TEXT("square: corners on the cells' corners"), bExact);
	}

	// A circle 16 m across: round, not a few sides (each edge takes as much of it as stays within the tolerance of one line:
	// about a tenth); every corner on it.
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		TArray<FVector2D> Circle;
		for (int32 K = 0; K < 64; K++) Circle.Add(FVector2D(800.0, 0.0).GetRotated(K * 360.0 / 64.0));
		Bitmap.Fill(Circle, 2);
		const TArray<FTerraceChain> Chains = Bitmap.Vectorize();
		if (TestEqual(TEXT("circle: one loop"), Chains.Num(), 1))
		{
			TestTrue(FString::Printf(TEXT("circle: many corners (%d)"), Chains[0].Points.Num()), Chains[0].Points.Num() >= 8);
			double Worst = 0.0;
			for (const FVector2D& P : Chains[0].Points) Worst = FMath::Max(Worst, FMath::Abs(P.Size() - 800.0));
			TestTrue(FString::Printf(TEXT("circle: corners within 40 cm of it (%.1f)"), Worst), Worst < 40.0);
		}
	}

	// One inside another: two loops, the inner between its level and the outer's.
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(0.0, 0.0), 1000.0, 1000.0, 0.0), 1);
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(0.0, 0.0), 400.0, 400.0, 0.0), 2);
		const TArray<FTerraceChain> Chains = Bitmap.Vectorize();
		if (TestEqual(TEXT("nested: two loops"), Chains.Num(), 2))
		{
			int32 Outer = 0;
			int32 Inner = 0;
			for (const FTerraceChain& Chain : Chains)
			{
				Outer += Chain.bClosed && Chain.Left == 1 && Chain.Right == TerraceNone && Chain.Points.Num() == 4 ? 1 : 0;
				Inner += Chain.bClosed && Chain.Left == 2 && Chain.Right == 1 && Chain.Points.Num() == 4 ? 1 : 0;
			}
			TestTrue(TEXT("nested: the outer between 1 and none, the inner between 2 and 1"), Outer == 1 && Inner == 1);
		}
	}

	// Side by side: the two levels meet along one straight edge, the stretches end where three things meet.
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(-500.0, 0.0), 500.0, 500.0, 0.0), 1);
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(500.0, 0.0), 500.0, 500.0, 0.0), 2);
		const TArray<FTerraceChain> Chains = Bitmap.Vectorize();
		int32 Between = 0;
		int32 Open = 0;
		for (const FTerraceChain& Chain : Chains)
		{
			Open += Chain.bClosed ? 0 : 1;
			if (Chain.Left == 2 && Chain.Right == 1)
			{
				Between++;
				TestEqual(TEXT("side by side: the shared edge is straight"), Chain.Points.Num(), 2);
				if (Chain.Points.Num() == 2) TestTrue(TEXT("side by side: along x = 0"), FMath::Abs(Chain.Points[0].X) < 1.0 && FMath::Abs(Chain.Points[1].X) < 1.0);
			}
		}
		TestEqual(TEXT("side by side: one shared edge"), Between, 1);
		TestEqual(TEXT("side by side: every stretch ends where they meet"), Open, Chains.Num());
	}

	// Touching only at a corner: two loops (as fitted: squared, a single cell is a speck and goes; CSCityTerrace.h).
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		Bitmap.Cells.Add(FIntPoint(0, 0), 1);
		Bitmap.Cells.Add(FIntPoint(1, 1), 1);
		FTerraceVectorSettings Unsquared;
		Unsquared.SharpDegrees = 0.0;
		TestEqual(TEXT("corner to corner: apart"), Bitmap.Vectorize(nullptr, Unsquared).Num(), 2);
		FTerraceMoved Moved;
		TestEqual(TEXT("corner to corner, squared: specks, gone"), Bitmap.Vectorize(&Moved).Num(), 0);
		TestTrue(TEXT("corner to corner, squared: their cells read as no terrace"), Moved.FindRef(FIntPoint(0, 0)) == TerraceNone && Moved.FindRef(FIntPoint(1, 1)) == TerraceNone);
	}
	return true;
}

// No corner under a right angle (CSCityTerrace.h): a 30 degree point is cut off square to a side where it is 3 m across, its piece
// given to what is beside it; a narrow notch is filled in to where it is 3 m wide; where three levels meet at a slant, the sharp
// ones are cut too, their pieces given to a painted level; a terrace standing in a point's way stays as it is and the cut stops
// short of it. Squared corners stay square; right angles are left alone; and further than an edge decides from (75 cm), the cells
// read as what the outlines say. Without squaring, all of these would have sharp corners.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceCornerTest, "PCGPlugins.CSRoadNet.City.TerraceCorners",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityTerraceCornerTest::RunTest(const FString& Parameters)
{
	FTerraceVectorSettings Unsquared;
	Unsquared.SharpDegrees = 0.0;
	// Sharp as painted, none sharp once squared, and the cells agreeing with the outlines.
	auto Check = [this, &Unsquared](const TCHAR* Label, const FCSCityTerraceTests_Bitmap& Bitmap, const FBox2D& Box, TArray<FTerraceChain>& OutChains, FTerraceMoved& OutMoved)
	{
		const int32 AsPainted = CountSharpTerraceCorners(Bitmap.Vectorize(nullptr, Unsquared));
		OutChains = Bitmap.Vectorize(&OutMoved);
		const int32 AsBuilt = CountSharpTerraceCorners(OutChains);
		TestTrue(FString::Printf(TEXT("%s: sharp as painted, none once squared (%d, %d)"), Label, AsPainted, AsBuilt), AsPainted > 0 && AsBuilt == 0);
		const int32 Wrong = CSCityTerraceTests_Disagree(Bitmap, OutChains, OutMoved, Box);
		TestEqual(FString::Printf(TEXT("%s: cells away from the edges as the outlines say (%d moved)"), Label, OutMoved.Num()), Wrong, 0);
	};

	// A triangle with a 30 degree point (its other corners 75): the point cut off where it is 3 m across, about 5 m in.
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		const double Half = 2000.0 * FMath::Tan(FMath::DegreesToRadians(15.0));
		Bitmap.Fill({ FVector2D(0.0, 0.0), FVector2D(2000.0, -Half), FVector2D(2000.0, Half) }, 2);
		TArray<FTerraceChain> Chains;
		FTerraceMoved Moved;
		Check(TEXT("triangle"), Bitmap, FBox2D(FVector2D(-300.0, -900.0), FVector2D(2300.0, 900.0)), Chains, Moved);
		double Nearest = TNumericLimits<double>::Max();
		for (const FTerraceChain& Chain : Chains) for (const FVector2D& P : Chain.Points) Nearest = FMath::Min(Nearest, P.Size());
		TestTrue(FString::Printf(TEXT("triangle: its point cut off about 5 m in (%.0f cm)"), Nearest), Nearest > 400.0 && Nearest < 700.0);
		TestEqual(TEXT("triangle: what was its point is no terrace"), CSCityTerraceTests_Squared(Bitmap, Moved, FVector2D(150.0, 10.0)), TerraceNone);
		TestEqual(TEXT("triangle: the rest stays"), CSCityTerraceTests_Squared(Bitmap, Moved, FVector2D(1500.0, 0.0)), int16(2));
		// The cut square to a side: one of the corners it makes a right angle.
		bool bRight = false;
		for (const FTerraceChain& Chain : Chains)
		{
			const int32 N = Chain.Points.Num();
			for (int32 I = 0; I < N; I++)
			{
				const FVector2D In = (Chain.Points[I] - Chain.Points[(I + N - 1) % N]).GetSafeNormal();
				const FVector2D Out = (Chain.Points[(I + 1) % N] - Chain.Points[I]).GetSafeNormal();
				bRight |= FMath::Abs(In.Dot(Out)) < 1e-6;
			}
		}
		TestTrue(TEXT("triangle: cut square to a side"), bRight);
	}

	// A notch 40 degrees wide into a square terrace: filled in from its point to where it is 3 m wide.
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(1000.0, 1000.0), 1000.0, 1000.0, 0.0), 1);
		const double Half = 1100.0 * FMath::Tan(FMath::DegreesToRadians(20.0));
		Bitmap.Erase({ FVector2D(1000.0, 950.0), FVector2D(1000.0 + Half, 2050.0), FVector2D(1000.0 - Half, 2050.0) });
		TArray<FTerraceChain> Chains;
		FTerraceMoved Moved;
		Check(TEXT("notch"), Bitmap, FBox2D(FVector2D(-300.0, -300.0), FVector2D(2300.0, 2300.0)), Chains, Moved);
		TestEqual(TEXT("notch: its point filled in"), CSCityTerraceTests_Squared(Bitmap, Moved, FVector2D(1010.0, 1100.0)), int16(1));
		TestEqual(TEXT("notch: open where it is wide"), CSCityTerraceTests_Squared(Bitmap, Moved, FVector2D(1000.0, 1950.0)), TerraceNone);
	}

	// Two levels in a rectangle, parted by a diagonal at 22 degrees to its long sides: where the diagonal meets the outside, the
	// sharp corners between the levels and the outside are cut too, never giving a piece to no terrace where a level would do.
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(1500.0, 1000.0), 1500.0, 1000.0, 0.0), 1);
		Bitmap.Fill({ FVector2D(0.0, 0.0), FVector2D(3000.0, 0.0), FVector2D(3000.0, 1200.0) }, 2);
		TArray<FTerraceChain> Chains;
		FTerraceMoved Moved;
		Check(TEXT("three meet"), Bitmap, FBox2D(FVector2D(-300.0, -300.0), FVector2D(3300.0, 2300.0)), Chains, Moved);
		int32 ToNone = 0;
		for (const TPair<FIntPoint, int16>& Pair : Moved) ToNone += Pair.Value == TerraceNone && Bitmap.At(Pair.Key.X, Pair.Key.Y) != TerraceNone ? 1 : 0;
		TestEqual(TEXT("three meet: nothing painted given to no terrace"), ToNone, 0);
	}

	// A small terrace standing near a 30 degree point (1 m square, 3.5 m from it): it stays, a loop of its own between its level and
	// the point's, and the cut stops short of it.
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		const double Half = 2000.0 * FMath::Tan(FMath::DegreesToRadians(15.0));
		Bitmap.Fill({ FVector2D(0.0, 0.0), FVector2D(2000.0, -Half), FVector2D(2000.0, Half) }, 2);
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(400.0, 0.0), 50.0, 50.0, 0.0), 3);
		TArray<FTerraceChain> Chains;
		FTerraceMoved Moved;
		Check(TEXT("in the way"), Bitmap, FBox2D(FVector2D(-300.0, -900.0), FVector2D(2300.0, 900.0)), Chains, Moved);
		int32 Islands = 0;
		for (const FTerraceChain& Chain : Chains) Islands += Chain.bClosed && Chain.Left == 3 && Chain.Right == 2 ? 1 : 0;
		TestEqual(TEXT("in the way: the small terrace still one loop on the point's level"), Islands, 1);
		TestEqual(TEXT("in the way: still there"), CSCityTerraceTests_Squared(Bitmap, Moved, FVector2D(410.0, 10.0)), int16(3));
		TestEqual(TEXT("in the way: the point's level round it"), CSCityTerraceTests_Squared(Bitmap, Moved, FVector2D(410.0, 80.0)), int16(2));
	}

	// Right angles and what is already square: left alone.
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(0.0, 0.0), 1000.0, 600.0, 30.0), 1);
		FTerraceMoved Moved;
		const TArray<FTerraceChain> Chains = Bitmap.Vectorize(&Moved);
		TestTrue(FString::Printf(TEXT("square: four corners, nothing moved (%d, %d)"), Chains.Num() > 0 ? Chains[0].Points.Num() : 0, Moved.Num()), Chains.Num() == 1 && Chains[0].Points.Num() == 4 && Moved.Num() == 0);
	}
	return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// The outlines a tile at a time (CSCityTerraceTiles.h).
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
// The tests' tiles: 72 cells (36 m), the size their cases were made for (the ground's least is 64 cells, 32 m, since its cells went to 32 m).
constexpr int32 CSCityTerraceTests_TileCells = 72;

bool CSCityTerraceTests_RowOrder(const FIntPoint& A, const FIntPoint& B)
{
	return A.Y != B.Y ? A.Y < B.Y : A.X < B.X;
}

// Every tile a bitmap paints worked out.
void CSCityTerraceTests_AllTiles(const FCSCityTerraceTests_Bitmap& Bitmap, FTerraceTileCache& Cache, const FTerraceVectorSettings& Settings = FTerraceVectorSettings())
{
	TArray<FIntPoint> Keys;
	Bitmap.Cells.GetKeys(Keys);
	Cache.RecomputeAll([&Bitmap](int32 X, int32 Y) { return Bitmap.At(X, Y); }, Keys, Settings);
}

// Cells X0 <= x < X1, Y0 <= y < Y1 painted Level (TerraceNone: erased).
void CSCityTerraceTests_Paint(FCSCityTerraceTests_Bitmap& Bitmap, int32 X0, int32 Y0, int32 X1, int32 Y1, int16 Level)
{
	for (int32 Y = Y0; Y < Y1; Y++)
	{
		for (int32 X = X0; X < X1; X++)
		{
			if (Level == TerraceNone) Bitmap.Cells.Remove(FIntPoint(X, Y));
			else Bitmap.Cells.Add(FIntPoint(X, Y), Level);
		}
	}
}

// The first tile (row by row) whose outlines or moved cells differ between two sets of tiles, and the first stretch and point that do: empty
// where none does. Only: the tiles compared (null: all).
FString CSCityTerraceTests_FirstDifference(const FTerraceTileCache& A, const FTerraceTileCache& B, const TSet<FIntPoint>* Only = nullptr)
{
	TSet<FIntPoint> Keys;
	Keys.Append(A.Keys());
	Keys.Append(B.Keys());
	TArray<FIntPoint> Sorted = Keys.Array();
	Sorted.Sort([](const FIntPoint& U, const FIntPoint& V) { return CSCityTerraceTests_RowOrder(U, V); });
	const FTerraceTile Empty = FTerraceTile();
	for (const FIntPoint& Key : Sorted)
	{
		const FTerraceTile& P = A.Find(Key) ? *A.Find(Key) : Empty;
		const FTerraceTile& Q = B.Find(Key) ? *B.Find(Key) : Empty;
		if ((Only && !Only->Contains(Key)) || P.Same(Q)) continue;
		const FString Tile = FString::Printf(TEXT("tile (%d, %d)"), Key.X, Key.Y);
		for (int32 C = 0; C < FMath::Min(P.Chains.Num(), Q.Chains.Num()); C++)
		{
			const FTerraceChain& U = P.Chains[C];
			const FTerraceChain& V = Q.Chains[C];
			if (U.Left != V.Left || U.Right != V.Right || U.bClosed != V.bClosed || U.Loop != V.Loop) return FString::Printf(TEXT("%s, stretch %d: levels %d|%d vs %d|%d"), *Tile, C, U.Left, U.Right, V.Left, V.Right);
			for (int32 I = 0; I < FMath::Min(U.Points.Num(), V.Points.Num()); I++)
			{
				if (U.Points[I] != V.Points[I]) return FString::Printf(TEXT("%s, stretch %d, point %d: (%.2f, %.2f) vs (%.2f, %.2f)"), *Tile, C, I, U.Points[I].X, U.Points[I].Y, V.Points[I].X, V.Points[I].Y);
			}
			if (U.Points.Num() != V.Points.Num()) return FString::Printf(TEXT("%s, stretch %d: %d vs %d points"), *Tile, C, U.Points.Num(), V.Points.Num());
		}
		if (P.Chains.Num() != Q.Chains.Num()) return FString::Printf(TEXT("%s: %d vs %d stretches"), *Tile, P.Chains.Num(), Q.Chains.Num());
		return FString::Printf(TEXT("%s: the cells moved differ (%d vs %d)"), *Tile, P.Moved.Num(), Q.Moved.Num());
	}
	return FString();
}

// Whether an outline parting Left from Right goes on into another tile than Tile within 1.5 cells of a point (cells), by the cells as the tiles
// have them (Moved over the painted): a side between two cells of those levels whose greater cell is another tile's.
bool CSCityTerraceTests_GoesOn(const FCSCityTerraceTests_Bitmap& Bitmap, const FTerraceMoved& Moved, const FIntPoint& Tile, int16 Left, int16 Right, const FVector2D& At)
{
	auto Level = [&Bitmap, &Moved](int32 X, int32 Y)
	{
		const int16* Found = Moved.Find(FIntPoint(X, Y));
		return Found ? *Found : Bitmap.At(X, Y);
	};
	for (int32 Y = FMath::FloorToInt32(At.Y) - 2; Y <= FMath::FloorToInt32(At.Y) + 2; Y++)
	{
		for (int32 X = FMath::FloorToInt32(At.X) - 2; X <= FMath::FloorToInt32(At.X) + 2; X++)
		{
			// The cell's sides to its right and above.
			for (const FIntPoint& Next : { FIntPoint(X + 1, Y), FIntPoint(X, Y + 1) })
			{
				const int16 Here = Level(X, Y);
				const int16 There = Level(Next.X, Next.Y);
				if (FMath::Max(Here, There) != Left || FMath::Min(Here, There) != Right || Here == There) continue;
				const FVector2D Middle = Next.X != X ? FVector2D(X + 1.0, Y + 0.5) : FVector2D(X + 0.5, Y + 1.0);
				if (TerraceTileOf(Here > There ? FIntPoint(X, Y) : Next, CSCityTerraceTests_TileCells) != Tile && FVector2D::Distance(Middle, At) <= 1.5) return true;
			}
		}
	}
	return false;
}

// The ends of stretches on their tile's border where the outline goes on into another tile (CSCityTerraceTests_GoesOn) but no stretch of that tile
// meets them: one ending at exactly that point where the other starts, parting the same two levels. A cells' corner where three levels meet, or
// two corner to corner, or where the outline goes on in the same tile (a junction a cut moved along the border), may be alone. How many, and the
// first.
int32 CSCityTerraceTests_LoneEnds(const FTerraceTileCache& Cache, const FCSCityTerraceTests_Bitmap& Bitmap, FString& OutFirst)
{
	const FTerraceMoved Moved = Cache.AllMoved();
	struct FEnd
	{
		FIntPoint Tile;
		int16 Left;
		int16 Right;
		bool bStart;
	};
	TMultiMap<FVector2D, FEnd> Ends;
	for (const FIntPoint& Key : Cache.Keys())
	{
		for (const FTerraceChain& Chain : Cache.Find(Key)->Chains)
		{
			if (Chain.bClosed || Chain.Points.Num() < 2) continue;
			Ends.Add(Chain.Points[0], FEnd{ Key, Chain.Left, Chain.Right, true });
			Ends.Add(Chain.Points.Last(), FEnd{ Key, Chain.Left, Chain.Right, false });
		}
	}
	int32 Lone = 0;
	OutFirst = TEXT("none");
	for (const TPair<FVector2D, FEnd>& Pair : Ends)
	{
		const FVector2D& P = Pair.Key;
		const FEnd& End = Pair.Value;
		const FBox2D Box = TerraceTileBox(End.Tile, CSCityTerraceTests_TileCells);
		if (P.X != Box.Min.X && P.X != Box.Max.X && P.Y != Box.Min.Y && P.Y != Box.Max.Y) continue;
		const FVector2D Cell = P / TerraceCellCm;
		const FIntPoint Corner(FMath::RoundToInt32(Cell.X), FMath::RoundToInt32(Cell.Y));
		if (FVector2D(Corner) == Cell)
		{
			const int16 C[4] = { Bitmap.At(Corner.X - 1, Corner.Y - 1), Bitmap.At(Corner.X, Corner.Y - 1), Bitmap.At(Corner.X - 1, Corner.Y), Bitmap.At(Corner.X, Corner.Y) };
			TSet<int16> Levels;
			for (const int16 Level : C) Levels.Add(Level);
			if (Levels.Num() >= 3 || (Levels.Num() == 2 && C[0] == C[3] && C[1] == C[2])) continue;
		}
		TArray<FEnd> Here;
		Ends.MultiFind(P, Here);
		bool bMet = false;
		for (const FEnd& Other : Here) bMet |= Other.Tile != End.Tile && Other.Left == End.Left && Other.Right == End.Right && Other.bStart != End.bStart;
		if (bMet || !CSCityTerraceTests_GoesOn(Bitmap, Moved, End.Tile, End.Left, End.Right, Cell)) continue;
		if (Lone++ == 0) OutFirst = FString::Printf(TEXT("tile (%d, %d), a stretch's %s at (%.2f, %.2f), levels %d|%d"), End.Tile.X, End.Tile.Y, End.bStart ? TEXT("start") : TEXT("end"), P.X, P.Y, End.Left, End.Right);
	}
	return Lone;
}

// Pairs of edges of the outlines that cross, not just touch (a stretch's own two too): how many, and the first.
int32 CSCityTerraceTests_Crossings(const TArray<FTerraceChain>& Chains, FString& OutFirst)
{
	TArray<TPair<FVector2D, FVector2D>> Edges;
	for (const FTerraceChain& Chain : Chains)
	{
		const int32 N = Chain.Points.Num();
		for (int32 E = 0; E < (Chain.bClosed ? N : N - 1); E++) Edges.Emplace(Chain.Points[E], Chain.Points[(E + 1) % N]);
	}
	auto Cross = [](const FVector2D& A, const FVector2D& B) { return A.X * B.Y - A.Y * B.X; };
	int32 Count = 0;
	OutFirst = TEXT("none");
	for (int32 I = 0; I < Edges.Num(); I++)
	{
		const FVector2D& P = Edges[I].Key;
		const FVector2D& Q = Edges[I].Value;
		for (int32 J = I + 1; J < Edges.Num(); J++)
		{
			const FVector2D& A = Edges[J].Key;
			const FVector2D& B = Edges[J].Value;
			if (FMath::Max(A.X, B.X) < FMath::Min(P.X, Q.X) || FMath::Min(A.X, B.X) > FMath::Max(P.X, Q.X) || FMath::Max(A.Y, B.Y) < FMath::Min(P.Y, Q.Y) || FMath::Min(A.Y, B.Y) > FMath::Max(P.Y, Q.Y)) continue;
			if (Cross(Q - P, A - P) * Cross(Q - P, B - P) >= 0.0 || Cross(B - A, P - A) * Cross(B - A, Q - A) >= 0.0) continue;
			if (Count++ == 0) OutFirst = FString::Printf(TEXT("(%.1f, %.1f)-(%.1f, %.1f) and (%.1f, %.1f)-(%.1f, %.1f)"), P.X, P.Y, Q.X, Q.Y, A.X, A.Y, B.X, B.Y);
		}
	}
	return Count;
}

// What every tiling keeps, every tile of a bitmap worked out (CSCityTerraceTiles.h): each stretch end on a border met across it, no edge
// crossing another, away from the edges (where the ground reads the cells) the cells reading as the outlines say, and with bSquare no corner
// under a right angle (else how many are left is told).
void CSCityTerraceTests_CheckTiles(FAutomationTestBase& Test, const FString& Label, const FCSCityTerraceTests_Bitmap& Bitmap, FTerraceTileCache& OutCache, bool bSquare = true)
{
	CSCityTerraceTests_AllTiles(Bitmap, OutCache);
	const TArray<FTerraceChain> Chains = OutCache.AllChains();
	const FTerraceMoved Moved = OutCache.AllMoved();
	FString First;
	const int32 Lone = CSCityTerraceTests_LoneEnds(OutCache, Bitmap, First);
	Test.TestEqual(FString::Printf(TEXT("%s: every stretch end on a tile's border met across it (first alone: %s)"), *Label, *First), Lone, 0);
	const int32 Crossing = CSCityTerraceTests_Crossings(Chains, First);
	Test.TestEqual(FString::Printf(TEXT("%s: no edge crosses another (first: %s)"), *Label, *First), Crossing, 0);
	FBox2D Box(ForceInit);
	for (const TPair<FIntPoint, int16>& Pair : Bitmap.Cells) Box += FVector2D(Pair.Key) * TerraceCellCm;
	if (Box.bIsValid) Test.TestEqual(FString::Printf(TEXT("%s: away from the edges the cells read as the outlines say (%d moved)"), *Label, Moved.Num()), CSCityTerraceTests_Disagree(Bitmap, Chains, Moved, Box.ExpandBy(300.0)), 0);
	const int32 Sharp = CountSharpTerraceCornersTiled(Chains);
	if (bSquare) Test.TestEqual(FString::Printf(TEXT("%s: no corner under a right angle"), *Label), Sharp, 0);
	else Test.AddInfo(FString::Printf(TEXT("%s: %d corners left under a right angle"), *Label, Sharp));
}

// The loops the tiles' outlines make, stitched across their crossings.
int32 CSCityTerraceTests_Loops(const FTerraceTileCache& Cache)
{
	int32 Loops = 0;
	for (const FTerraceChain& Chain : StitchTerraceChains(Cache.AllChains())) Loops += Chain.bClosed ? 1 : 0;
	return Loops;
}

double CSCityTerraceTests_Nearest(const TArray<FTerraceChain>& Chains, const FVector2D& To)
{
	double Nearest = TNumericLimits<double>::Max();
	for (const FTerraceChain& Chain : Chains) for (const FVector2D& P : Chain.Points) Nearest = FMath::Min(Nearest, FVector2D::Distance(P, To));
	return Nearest;
}
}

// The outlines a tile at a time (CSCityTerraceTiles.h): after an edit, the tiles it touched and the ring round them worked out again come out
// stretch for stretch as every tile worked out again; every tile further off comes out as it did before the edit; what came out different lies
// in the ring; and the tiles keep what every tiling keeps (CSCityTerraceTests_CheckTiles). The whole map's outlines move corners far off for the
// same bite, which is told.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceTileLocalityTest, "PCGPlugins.CSRoadNet.City.TerraceTileLocality",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityTerraceTileLocalityTest::RunTest(const FString& Parameters)
{
	constexpr int32 Size = CSCityTerraceTests_TileCells;
	// A disc 100 m across over nine tiles; on it a rectangle at 30 degrees over a tile's corner and a round dip a level below it across two
	// borders; off it a 30 degree point.
	const FVector2D Middle(5400.0, 5400.0);
	FCSCityTerraceTests_Bitmap Before;
	{
		TArray<FVector2D> Disc;
		for (int32 K = 0; K < 96; K++) Disc.Add(Middle + FVector2D(5000.0, 0.0).GetRotated(K * 360.0 / 96.0));
		Before.Fill(Disc, 1);
		Before.Fill(CSCityTerraceTests_Rect(FVector2D(3600.0, 3600.0), 1500.0, 700.0, 30.0), 2);
		TArray<FVector2D> Dip;
		for (int32 K = 0; K < 48; K++) Dip.Add(FVector2D(7000.0, 4000.0) + FVector2D(900.0, 0.0).GetRotated(K * 7.5));
		Before.Fill(Dip, 0);
		const double Half = 2000.0 * FMath::Tan(FMath::DegreesToRadians(15.0));
		Before.Fill({ FVector2D(12000.0, 6000.0), FVector2D(14000.0, 6000.0 - Half), FVector2D(14000.0, 6000.0 + Half) }, 3);
	}
	// Each edit: a box (cm) whose cells are painted a level (TerraceNone: erased).
	struct FEdit
	{
		const TCHAR* Label;
		FBox2D Box;
		int16 Level;
	};
	const FVector2D Bite = Middle + FVector2D(5000.0, 0.0).GetRotated(30.0);
	const FEdit Edits[] = {
		{ TEXT("a 4 m bite out of the disc's edge"), FBox2D(Bite - FVector2D(200.0, 200.0), Bite + FVector2D(200.0, 200.0)), TerraceNone },
		{ TEXT("a 2 m square of another level over a tile's corner"), FBox2D(FVector2D(7100.0, 7100.0), FVector2D(7300.0, 7300.0)), 4 },
		{ TEXT("the rectangle's level painted out across a border"), FBox2D(FVector2D(3400.0, 4300.0), FVector2D(3800.0, 4700.0)), 2 },
	};
	{
		FTerraceTileCache Checked(Size);
		CSCityTerraceTests_CheckTiles(*this, TEXT("before the edits"), Before, Checked);
	}
	for (const FEdit& Edit : Edits)
	{
		FTerraceTileCache Cache(Size);
		CSCityTerraceTests_AllTiles(Before, Cache);
		const FTerraceTileCache Was = Cache;
		FCSCityTerraceTests_Bitmap After = Before;
		TArray<FIntPoint> Dirty;
		for (int32 Y = FMath::FloorToInt32(Edit.Box.Min.Y / TerraceCellCm); Y < FMath::FloorToInt32(Edit.Box.Max.Y / TerraceCellCm); Y++)
		{
			for (int32 X = FMath::FloorToInt32(Edit.Box.Min.X / TerraceCellCm); X < FMath::FloorToInt32(Edit.Box.Max.X / TerraceCellCm); X++)
			{
				CSCityTerraceTests_Paint(After, X, Y, X + 1, Y + 1, Edit.Level);
				Dirty.AddUnique(TerraceTileOf(FIntPoint(X, Y), Size));
			}
		}
		TArray<FIntPoint> Changed;
		Cache.Recompute([&After](int32 X, int32 Y) { return After.At(X, Y); }, Dirty, FTerraceVectorSettings(), &Changed);
		FTerraceTileCache Full(Size);
		CSCityTerraceTests_AllTiles(After, Full);
		const FString Difference = CSCityTerraceTests_FirstDifference(Cache, Full);
		TestTrue(FString::Printf(TEXT("%s: the tiles it touched and the ring round them worked out again, as every tile worked out again (%s)"), Edit.Label, Difference.IsEmpty() ? TEXT("the same") : *Difference), Difference.IsEmpty());
		TSet<FIntPoint> Ring;
		for (const FIntPoint& Tile : Dirty) for (int32 Y = -1; Y <= 1; Y++) for (int32 X = -1; X <= 1; X++) Ring.Add(Tile + FIntPoint(X, Y));
		TSet<FIntPoint> Far;
		for (const FIntPoint& Key : Was.Keys()) if (!Ring.Contains(Key)) Far.Add(Key);
		for (const FIntPoint& Key : Full.Keys()) if (!Ring.Contains(Key)) Far.Add(Key);
		const FString Further = CSCityTerraceTests_FirstDifference(Was, Full, &Far);
		TestTrue(FString::Printf(TEXT("%s: every tile further off as before it (%s)"), Edit.Label, Further.IsEmpty() ? TEXT("the same") : *Further), Further.IsEmpty());
		int32 Outside = 0;
		for (const FIntPoint& Tile : Changed) Outside += Ring.Contains(Tile) ? 0 : 1;
		TestTrue(FString::Printf(TEXT("%s: what came out different lies in the ring (%d tiles, %d out of it)"), Edit.Label, Changed.Num(), Outside), Changed.Num() > 0 && Outside == 0);
		FTerraceTileCache Checked(Size);
		CSCityTerraceTests_CheckTiles(*this, FString::Printf(TEXT("after %s"), Edit.Label), After, Checked);
		AddInfo(FString::Printf(TEXT("%s: %d tiles worked out again, %d came out different"), Edit.Label, Ring.Num(), Changed.Num()));
		if (&Edit != &Edits[0]) continue;
		// The whole map's, for the same bite: its corners that moved, and how far off the farthest is.
		TSet<FVector2D> Corners;
		for (const FTerraceChain& Chain : Before.Vectorize()) for (const FVector2D& P : Chain.Points) Corners.Add(P);
		int32 Moved = 0;
		double Farthest = 0.0;
		for (const FTerraceChain& Chain : After.Vectorize())
		{
			for (const FVector2D& P : Chain.Points)
			{
				if (Corners.Contains(P)) continue;
				Moved++;
				Farthest = FMath::Max(Farthest, FVector2D::Distance(P, Bite));
			}
		}
		AddInfo(FString::Printf(TEXT("%s, the whole map's outlines: %d corners moved, the farthest %.0f m from it"), Edit.Label, Moved, Farthest / 100.0));
	}
	return true;
}

// Shapes that may break the tiles' outlines (the user, 2026-11-19: "for example two squares touching at only one corner"), each checked for
// what every tiling keeps (CSCityTerraceTests_CheckTiles): two squares corner to corner (a contact) inside a tile, on a border and on a tile's
// corner, each square one stretch from the contact round to it; a ring pinched to one corner; single cells and blocks of four painted on a level
// and cut out of it, inside a tile and over borders (a single cell goes; the rest stitch into loops); lines nearly parallel; squares one in
// another five deep over a tile's corner, upright and at 25 degrees (five loops); a 30 degree point on a border, 3 m past one, along one, 1 m past a
// tile's corner, and along a border with its cut past a tile's corner, each cut where it is 3 m across as the whole map cuts it; a junction on a
// border that two tiles' stretches meet at. How the whole map's outlines pass a contact is told.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceTileShapesTest, "PCGPlugins.CSRoadNet.City.TerraceTileShapes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityTerraceTileShapesTest::RunTest(const FString& Parameters)
{
	constexpr int32 N = CSCityTerraceTests_TileCells;
	const double Border = N * TerraceCellCm;
	FTerraceVectorSettings Unsquared;
	Unsquared.SharpDegrees = 0.0;

	// (Contact x, y, the squares' size: 8 cells, and 16 on a border, whose sides are long enough for a cut across the border to look at them.)
	for (const FIntVector& At : { FIntVector(20, 20, 8), FIntVector(N, 30, 8), FIntVector(N, N, 8), FIntVector(N, 40, 16) })
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		CSCityTerraceTests_Paint(Bitmap, At.X - At.Z, At.Y - At.Z, At.X, At.Y, 1);
		CSCityTerraceTests_Paint(Bitmap, At.X, At.Y, At.X + At.Z, At.Y + At.Z, 1);
		const FString Label = FString::Printf(TEXT("corner to corner at (%d, %d), %d cells"), At.X, At.Y, At.Z);
		FTerraceTileCache Cache(N);
		CSCityTerraceTests_CheckTiles(*this, Label, Bitmap, Cache);
		const FVector2D Contact = FVector2D(At.X, At.Y) * TerraceCellCm;
		int32 Closing = 0;
		for (const FTerraceChain& Chain : Cache.AllChains()) Closing += !Chain.bClosed && Chain.Points.Num() >= 4 && Chain.Points[0] == Contact && Chain.Points.Last() == Contact ? 1 : 0;
		TestEqual(FString::Printf(TEXT("%s: each square one stretch from the contact round to it"), *Label), Closing, 2);
		FString First;
		const TArray<FTerraceChain> Whole = Bitmap.Vectorize(nullptr, Unsquared);
		const int32 Crossing = CSCityTerraceTests_Crossings(Whole, First);
		AddInfo(FString::Printf(TEXT("%s, the whole map's outlines unsquared: %d loops, their nearest corner %.1f cm from the contact, %d edges crossing"), *Label, Whole.Num(), CSCityTerraceTests_Nearest(Whole, Contact), Crossing));
	}

	for (const FIntPoint& At : { FIntPoint(30, 30), FIntPoint(N, 40) })
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		CSCityTerraceTests_Paint(Bitmap, At.X - 20, At.Y - 20, At.X + 10, At.Y + 10, 1);
		CSCityTerraceTests_Paint(Bitmap, At.X - 10, At.Y - 10, At.X, At.Y, TerraceNone);
		CSCityTerraceTests_Paint(Bitmap, At.X, At.Y, At.X + 10, At.Y + 10, TerraceNone);
		FTerraceTileCache Cache(N);
		CSCityTerraceTests_CheckTiles(*this, FString::Printf(TEXT("a ring pinched to its corner at (%d, %d)"), At.X, At.Y), Bitmap, Cache);
	}

	{
		FCSCityTerraceTests_Bitmap Bitmap;
		CSCityTerraceTests_Paint(Bitmap, 40, 40, 100, 100, 1);
		CSCityTerraceTests_Paint(Bitmap, 50, 50, 51, 51, 2);
		CSCityTerraceTests_Paint(Bitmap, 55, 50, 57, 52, 2);
		CSCityTerraceTests_Paint(Bitmap, 50, 60, 51, 61, TerraceNone);
		CSCityTerraceTests_Paint(Bitmap, 55, 60, 57, 62, TerraceNone);
		CSCityTerraceTests_Paint(Bitmap, N - 1, N - 1, N + 1, N + 1, 2);
		CSCityTerraceTests_Paint(Bitmap, N - 1, 80, N, 81, 2);
		CSCityTerraceTests_Paint(Bitmap, N, 85, N + 1, 86, TerraceNone);
		CSCityTerraceTests_Paint(Bitmap, N - 1, 90, N + 1, 92, TerraceNone);
		FTerraceTileCache Cache(N);
		CSCityTerraceTests_CheckTiles(*this, TEXT("small loops"), Bitmap, Cache);
		const FTerraceMoved Moved = Cache.AllMoved();
		for (const FIntPoint& Cell : { FIntPoint(50, 50), FIntPoint(50, 60), FIntPoint(N - 1, 80), FIntPoint(N, 85) })
		{
			TestEqual(FString::Printf(TEXT("small loops: the single cell (%d, %d) reads as the level round it"), Cell.X, Cell.Y), CSCityTerraceTests_Squared(Bitmap, Moved, (FVector2D(Cell) + 0.5) * TerraceCellCm), int16(1));
		}
		TestEqual(TEXT("small loops: the level's edge and the four blocks of four, stitched, five loops"), CSCityTerraceTests_Loops(Cache), 5);
	}

	{
		FCSCityTerraceTests_Bitmap Bitmap;
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(Border, 1800.0), 3000.0, 75.0, 5.0), 2);
		Bitmap.Fill({ FVector2D(1000.0, 2400.0), FVector2D(6400.0, 2400.0), FVector2D(6400.0, 3000.0), FVector2D(1000.0, 3000.0) }, 1);
		const double Rise = 5400.0 * FMath::Tan(FMath::DegreesToRadians(1.0));
		Bitmap.Fill({ FVector2D(1000.0, 3100.0), FVector2D(6400.0, 3100.0 + Rise), FVector2D(6400.0, 3700.0), FVector2D(1000.0, 3700.0) }, 3);
		FTerraceTileCache Cache(N);
		CSCityTerraceTests_CheckTiles(*this, TEXT("nearly parallel"), Bitmap, Cache);
	}

	for (const double Degrees : { 0.0, 25.0 })
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		const FVector2D Corner(Border, Border);
		Bitmap.Fill(CSCityTerraceTests_Rect(Corner, 1500.0, 1500.0, Degrees), 1);
		Bitmap.Erase(CSCityTerraceTests_Rect(Corner, 1100.0, 1100.0, Degrees));
		Bitmap.Fill(CSCityTerraceTests_Rect(Corner, 800.0, 800.0, Degrees), 2);
		Bitmap.Fill(CSCityTerraceTests_Rect(Corner, 500.0, 500.0, Degrees), 1);
		Bitmap.Fill(CSCityTerraceTests_Rect(Corner, 200.0, 200.0, Degrees), 3);
		const FString Label = FString::Printf(TEXT("five squares one in another at %.0f degrees"), Degrees);
		FTerraceTileCache Cache(N);
		CSCityTerraceTests_CheckTiles(*this, Label, Bitmap, Cache);
		TestEqual(FString::Printf(TEXT("%s: stitched, five loops"), *Label), CSCityTerraceTests_Loops(Cache), 5);
	}

	{
		const double Half = 2000.0 * FMath::Tan(FMath::DegreesToRadians(15.0));
		struct FSpike
		{
			const TCHAR* Label;
			FVector2D Point;
			FVector2D Way;
		};
		const FSpike Spikes[] = {
			{ TEXT("a 30 degree point on a border, all on one side"), FVector2D(Border, 1500.0), FVector2D(1.0, 0.0) },
			{ TEXT("a 30 degree point 3 m past a border"), FVector2D(Border + 300.0, 1500.0), FVector2D(1.0, 0.0) },
			{ TEXT("a 30 degree point along a border, on both sides"), FVector2D(1000.0, Border), FVector2D(-1.0, 0.0) },
			{ TEXT("a 30 degree point 1 m past a tile's corner, at 45 degrees"), FVector2D(Border + 100.0, Border + 100.0), FVector2D(1.0, 1.0).GetSafeNormal() },
			{ TEXT("a 30 degree point along a border, its cut past a tile's corner"), FVector2D(Border + 300.0, Border), FVector2D(1.0, 0.0) },
		};
		for (const FSpike& Spike : Spikes)
		{
			FCSCityTerraceTests_Bitmap Bitmap;
			const FVector2D Side(-Spike.Way.Y, Spike.Way.X);
			Bitmap.Fill({ Spike.Point, Spike.Point - Spike.Way * 2000.0 + Side * Half, Spike.Point - Spike.Way * 2000.0 - Side * Half }, 2);
			FTerraceTileCache Cache(N);
			CSCityTerraceTests_CheckTiles(*this, Spike.Label, Bitmap, Cache);
			// Cut where it is 3 m across, as the whole map cuts it (about 5.6 m from its point), whatever borders it lies over.
			const double Cut = CSCityTerraceTests_Nearest(Cache.AllChains(), Spike.Point);
			const double Whole = CSCityTerraceTests_Nearest(Bitmap.Vectorize(), Spike.Point);
			TestTrue(FString::Printf(TEXT("%s: cut about 5 m from its point, 3 m across (%.0f cm; the whole map %.0f)"), Spike.Label, Cut, Whole), Cut > 400.0 && Cut < 700.0);
		}
	}

	{
		FCSCityTerraceTests_Bitmap Bitmap;
		CSCityTerraceTests_Paint(Bitmap, N - 12, 20, N, 40, 3);
		CSCityTerraceTests_Paint(Bitmap, N, 20, N + 12, 30, 1);
		CSCityTerraceTests_Paint(Bitmap, N, 30, N + 12, 40, 2);
		FTerraceTileCache Cache(N);
		CSCityTerraceTests_CheckTiles(*this, TEXT("a junction on a border"), Bitmap, Cache);
		const FVector2D Junction = FVector2D(N, 30) * TerraceCellCm;
		int32 Tiles = 0;
		for (const FIntPoint& Key : Cache.Keys())
		{
			bool bHere = false;
			for (const FTerraceChain& Chain : Cache.Find(Key)->Chains) bHere |= !Chain.bClosed && (Chain.Points[0] == Junction || Chain.Points.Last() == Junction);
			Tiles += bHere ? 1 : 0;
		}
		TestEqual(TEXT("a junction on a border: both tiles' stretches end at it"), Tiles, 2);
	}

	// A junction on a border, both tiles' steps at it, with a 22 degree sector (a wedge of another level along a terrace's edge): cut as the
	// whole map cuts one, where it is 3 m across.
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		CSCityTerraceTests_Paint(Bitmap, N - 12, 20, N + 30, 40, 1);
		for (int32 X = N; X < N + 30; X++) for (int32 Y = 20; Y < 40; Y++) if (Y - 20 <= (X - N) * 0.4) Bitmap.Cells.Add(FIntPoint(X, Y), 2);
		FTerraceTileCache Cache(N);
		CSCityTerraceTests_CheckTiles(*this, TEXT("a 22 degree junction on a border"), Bitmap, Cache);
		// Its point, 2.5 m from the junction, given to the level beside it (the whole map cuts it about 7.5 m in, where it is 3 m across); 12 m
		// in, the wedge as painted.
		const FTerraceMoved Moved = Cache.AllMoved();
		TestTrue(TEXT("a 22 degree junction on a border: the wedge's point cut off"), CSCityTerraceTests_Squared(Bitmap, Moved, FVector2D(N + 5.5, 20.5) * TerraceCellCm) != 2);
		TestEqual(TEXT("a 22 degree junction on a border: the wedge further in as painted"), CSCityTerraceTests_Squared(Bitmap, Moved, FVector2D(N + 25.5, 21.5) * TerraceCellCm), int16(2));
	}
	return true;
}

// The whole map's tests' shapes (City.TerraceVector, City.TerraceCorners) worked out a tile at a time, their middles at the world's origin so
// that most lie over tiles' borders and corners: no corner under a right angle and the cells agreeing with the outlines (CheckTiles); the
// triangle's point (along a border) cut off about 5 m in; a terrace in the way of a cut still one loop; right angles left alone, nothing moved,
// and where a straight side crosses a border, nearly no bend; a circle many-sided; side by side, one straight edge between the two levels.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceTileCornersTest, "PCGPlugins.CSRoadNet.City.TerraceTileCorners",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityTerraceTileCornersTest::RunTest(const FString& Parameters)
{
	constexpr int32 N = CSCityTerraceTests_TileCells;
	const double Half = 2000.0 * FMath::Tan(FMath::DegreesToRadians(15.0));
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		Bitmap.Fill({ FVector2D(0.0, 0.0), FVector2D(2000.0, -Half), FVector2D(2000.0, Half) }, 2);
		FTerraceTileCache Cache(N);
		CSCityTerraceTests_CheckTiles(*this, TEXT("triangle"), Bitmap, Cache);
		const double Nearest = CSCityTerraceTests_Nearest(Cache.AllChains(), FVector2D::ZeroVector);
		TestTrue(FString::Printf(TEXT("triangle: its point cut off about 5 m in (%.0f cm)"), Nearest), Nearest > 400.0 && Nearest < 700.0);
		TestEqual(TEXT("triangle: what was its point is no terrace"), CSCityTerraceTests_Squared(Bitmap, Cache.AllMoved(), FVector2D(150.0, 10.0)), TerraceNone);
	}
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(1000.0, 1000.0), 1000.0, 1000.0, 0.0), 1);
		const double Notch = 1100.0 * FMath::Tan(FMath::DegreesToRadians(20.0));
		Bitmap.Erase({ FVector2D(1000.0, 950.0), FVector2D(1000.0 + Notch, 2050.0), FVector2D(1000.0 - Notch, 2050.0) });
		FTerraceTileCache Cache(N);
		CSCityTerraceTests_CheckTiles(*this, TEXT("notch"), Bitmap, Cache);
		TestEqual(TEXT("notch: its point filled in"), CSCityTerraceTests_Squared(Bitmap, Cache.AllMoved(), FVector2D(1010.0, 1100.0)), int16(1));
	}
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(1500.0, 1000.0), 1500.0, 1000.0, 0.0), 1);
		Bitmap.Fill({ FVector2D(0.0, 0.0), FVector2D(3000.0, 0.0), FVector2D(3000.0, 1200.0) }, 2);
		FTerraceTileCache Cache(N);
		CSCityTerraceTests_CheckTiles(*this, TEXT("three meet"), Bitmap, Cache);
		int32 ToNone = 0;
		for (const TPair<FIntPoint, int16>& Pair : Cache.AllMoved()) ToNone += Pair.Value == TerraceNone && Bitmap.At(Pair.Key.X, Pair.Key.Y) != TerraceNone ? 1 : 0;
		TestEqual(TEXT("three meet: nothing painted given to no terrace"), ToNone, 0);
	}
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		Bitmap.Fill({ FVector2D(0.0, 0.0), FVector2D(2000.0, -Half), FVector2D(2000.0, Half) }, 2);
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(400.0, 0.0), 50.0, 50.0, 0.0), 3);
		FTerraceTileCache Cache(N);
		CSCityTerraceTests_CheckTiles(*this, TEXT("in the way"), Bitmap, Cache);
		int32 Islands = 0;
		for (const FTerraceChain& Chain : StitchTerraceChains(Cache.AllChains())) Islands += Chain.bClosed && Chain.Left == 3 && Chain.Right == 2 ? 1 : 0;
		TestEqual(TEXT("in the way: the small terrace still one loop on the point's level"), Islands, 1);
	}
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(0.0, 0.0), 1000.0, 600.0, 30.0), 1);
		FTerraceTileCache Cache(N);
		CSCityTerraceTests_CheckTiles(*this, TEXT("rectangle at 30 degrees"), Bitmap, Cache);
		const TArray<FTerraceChain> Loops = StitchTerraceChains(Cache.AllChains());
		double Worst = 0.0;
		for (const FTerraceChain& Chain : Loops)
		{
			const int32 Count = Chain.Points.Num();
			for (int32 I = 0; I < Count; I++)
			{
				const FVector2D In = (Chain.Points[I] - Chain.Points[(I + Count - 1) % Count]).GetSafeNormal();
				const FVector2D Out = (Chain.Points[(I + 1) % Count] - Chain.Points[I]).GetSafeNormal();
				const double Turn = FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(In.Dot(Out), -1.0, 1.0)));
				Worst = FMath::Max(Worst, FMath::Min(Turn, FMath::Abs(Turn - 90.0)));
			}
		}
		TestTrue(FString::Printf(TEXT("rectangle at 30 degrees: one loop, nothing moved (%d, %d)"), Loops.Num(), Cache.AllMoved().Num()), Loops.Num() == 1 && Loops[0].bClosed && Cache.AllMoved().Num() == 0);
		TestTrue(FString::Printf(TEXT("rectangle at 30 degrees: square corners, nearly no bend where its sides cross borders (%.2f degrees)"), Worst), Worst < 1.5);
	}
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		TArray<FVector2D> Circle;
		for (int32 K = 0; K < 64; K++) Circle.Add(FVector2D(800.0, 0.0).GetRotated(K * 360.0 / 64.0));
		Bitmap.Fill(Circle, 2);
		FTerraceTileCache Cache(N);
		CSCityTerraceTests_CheckTiles(*this, TEXT("circle"), Bitmap, Cache);
		const TArray<FTerraceChain> Loops = StitchTerraceChains(Cache.AllChains());
		TestTrue(FString::Printf(TEXT("circle: one loop of many corners (%d, %d)"), Loops.Num(), Loops.Num() > 0 ? Loops[0].Points.Num() : 0), Loops.Num() == 1 && Loops[0].Points.Num() >= 8);
	}
	{
		FCSCityTerraceTests_Bitmap Bitmap;
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(-500.0, 0.0), 500.0, 500.0, 0.0), 1);
		Bitmap.Fill(CSCityTerraceTests_Rect(FVector2D(500.0, 0.0), 500.0, 500.0, 0.0), 2);
		FTerraceTileCache Cache(N);
		CSCityTerraceTests_CheckTiles(*this, TEXT("side by side"), Bitmap, Cache);
		int32 Between = 0;
		bool bStraight = true;
		for (const FTerraceChain& Chain : StitchTerraceChains(Cache.AllChains()))
		{
			if (Chain.Left != 2 || Chain.Right != 1) continue;
			Between++;
			for (const FVector2D& P : Chain.Points) bStraight &= FMath::Abs(P.X) < 1.0;
		}
		TestTrue(FString::Printf(TEXT("side by side: one straight edge between the two along x = 0 (%d)"), Between), Between == 1 && bStraight);
	}
	return true;
}

#endif
