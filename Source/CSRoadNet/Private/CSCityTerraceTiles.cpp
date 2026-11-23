#include "CSCityTerraceTiles.h"
#include "Async/ParallelFor.h"

#include <atomic>

namespace CSCity
{
namespace
{
// CityEditGpu B4 (wave 5 X): the tiles VectorizeTerraceTile has worked out (TerraceTilesWorkedOnCpu).
std::atomic<int32> GCSCityTerraceTiles_WorkedOnCpu { 0 };

// The steps round a crossing a line is fitted through to find where it crosses the border (CSCityTerraceTiles.h): each way at most, at least.
constexpr int32 CSCityTerraceTiles_Window = 8;
constexpr int32 CSCityTerraceTiles_LeastWindow = 4;
// How far off the border (degrees) a boundary must be to cross it on its own line, and how far along the border from the cells' corner (cells).
constexpr double CSCityTerraceTiles_LeastCrossing = 20.0;
constexpr double CSCityTerraceTiles_Slide = 0.49;
// Sharp points cut across tiles' borders (CSCityTerraceTiles_SharpCuts): how far (steps) the turn at a step is measured each way, and the least
// turn (degrees) a point is looked at for; how many steps off its tip its sides are fitted from, and how many each at the most; how far from its
// tip step (cells) its sides may meet; how far off a border (cells) the cut's ends are kept where a little wider or narrower does that; and how
// far from a tile's own cells (cells) the points whose cuts may move what it reads are looked for.
constexpr int32 CSCityTerraceTiles_TurnWindow = 6;
constexpr double CSCityTerraceTiles_LeastTurn = 70.0;
constexpr int32 CSCityTerraceTiles_SpikeSkip = 3;
constexpr int32 CSCityTerraceTiles_SpikeSide = 24;
constexpr double CSCityTerraceTiles_SpikeApex = 4.0;
// A point cut in the cells is this much sharper (degrees) than SharpDegrees at least: a near right angle whose sides' fit says a little under one
// is left to the tile's own squaring, whose cut changes its outline exactly, not its cells.
constexpr double CSCityTerraceTiles_SpikeSlack = 3.0;
// The least points a side (a boundary from a junction) is fitted to for a cut in the cells: a short side's fit takes in the first point round
// its far corner and leans a few degrees (an 8 cell square's right angle comes out 86 degrees).
constexpr int32 CSCityTerraceTiles_SpikeLeast = 8;
constexpr double CSCityTerraceTiles_SpikeOffBorder = 3.0;
constexpr int32 CSCityTerraceTiles_SpikeFar = 38;
// Another tile's cell side whose middle is this near one of a tile's crossings (cells) is the tile's own outline going on, not in its way.
constexpr double CSCityTerraceTiles_GoingOn = 2.0;

int32 CSCityTerraceTiles_FloorDiv(int32 A, int32 B)
{
	return A >= 0 ? A / B : -((-A + B - 1) / B);
}

// A cell side where the level changes, the greater level on its left (CSCityTerrace.cpp's FTerraceStep), as it lies.
struct FTileStep
{
	FIntPoint From = FIntPoint::ZeroValue;
	FIntPoint To = FIntPoint::ZeroValue;
	int16 Left = TerraceNone;
	int16 Right = TerraceNone;

	bool operator==(const FTileStep& Other) const { return From == Other.From && To == Other.To; }
	FVector2D Middle() const { return 0.5 * FVector2D(From + To); }
	// The cell on its left, of the greater level: the tile it belongs to is that cell's.
	FIntPoint Cell() const
	{
		if (From.X == To.X) return FIntPoint(To.Y > From.Y ? From.X - 1 : From.X, FMath::Min(From.Y, To.Y));
		return FIntPoint(FMath::Min(From.X, To.X), To.X > From.X ? From.Y : From.Y - 1);
	}
};
using FTileSteps = TArray<FTileStep, TInlineAllocator<4>>;

// The cells a tile is made from (CSCityTerraceTiles.h): as painted, but a speck as the level round it. Kept for a square of Size cells from Min,
// read through CellAt further out.
class FTileCells
{
public:
	FTileCells(TFunctionRef<int16(int32, int32)> InCellAt, const FIntPoint& InMin, int32 InSize)
		: CellAt(InCellAt), Min(InMin), Size(InSize)
	{
		const int32 Row = Size + 2;
		Painted.SetNumUninitialized(Row * Row);
		for (int32 Y = 0; Y < Row; Y++)
		{
			for (int32 X = 0; X < Row; X++) Painted[Y * Row + X] = CellAt(Min.X - 1 + X, Min.Y - 1 + Y);
		}
		Levels.SetNumUninitialized(Size * Size);
		for (int32 Y = 0; Y < Size; Y++)
		{
			for (int32 X = 0; X < Size; X++)
			{
				const int16* Here = &Painted[(Y + 1) * Row + X + 1];
				const int16 Around[8] = { Here[-Row - 1], Here[-Row], Here[-Row + 1], Here[-1], Here[1], Here[Row - 1], Here[Row], Here[Row + 1] };
				Levels[Y * Size + X] = Despeckle(*Here, Around);
			}
		}
	}

	// Cells a cut moved (CSCityTerraceTiles_SharpCuts) read as their level now from here on.
	void Override(const TMap<FIntPoint, int16>& Moved)
	{
		for (const TPair<FIntPoint, int16>& Pair : Moved)
		{
			const int32 LX = Pair.Key.X - Min.X;
			const int32 LY = Pair.Key.Y - Min.Y;
			if (LX >= 0 && LY >= 0 && LX < Size && LY < Size) Levels[LY * Size + LX] = Pair.Value;
			else Outside.Add(Pair.Key, Pair.Value);
		}
	}

	// A cell as the outlines are made from it.
	int16 operator()(int32 X, int32 Y) const
	{
		const int32 LX = X - Min.X;
		const int32 LY = Y - Min.Y;
		if (LX >= 0 && LY >= 0 && LX < Size && LY < Size) return Levels[LY * Size + LX];
		if (const int16* Found = Outside.Find(FIntPoint(X, Y))) return *Found;
		const int16 Around[8] = { CellAt(X - 1, Y - 1), CellAt(X, Y - 1), CellAt(X + 1, Y - 1), CellAt(X - 1, Y), CellAt(X + 1, Y), CellAt(X - 1, Y + 1), CellAt(X, Y + 1), CellAt(X + 1, Y + 1) };
		return Despeckle(CellAt(X, Y), Around);
	}

	int16 AsPainted(int32 X, int32 Y) const
	{
		const int32 Row = Size + 2;
		const int32 LX = X - Min.X + 1;
		const int32 LY = Y - Min.Y + 1;
		return LX >= 0 && LY >= 0 && LX < Row && LY < Row ? Painted[LY * Row + LX] : CellAt(X, Y);
	}

private:
	TFunctionRef<int16(int32, int32)> CellAt;
	FIntPoint Min;
	int32 Size = 0;
	TArray<int16> Painted;
	TArray<int16> Levels;
	TMap<FIntPoint, int16> Outside;

	// A cell whose eight neighbours are all one other level is that level.
	static int16 Despeckle(int16 Here, const int16 (&Around)[8])
	{
		for (int32 K = 1; K < 8; K++) if (Around[K] != Around[0]) return Here;
		return Around[0];
	}
};

// What meets at a cell corner: two levels or one (Plain), three or more (Junction), two corner to corner (Contact).
enum class ETileCorner : uint8 { Plain, Junction, Contact };

ETileCorner CSCityTerraceTiles_Kind(const FTileCells& Cells, const FIntPoint& P)
{
	const int16 C[4] = { Cells(P.X - 1, P.Y - 1), Cells(P.X, P.Y - 1), Cells(P.X - 1, P.Y), Cells(P.X, P.Y) };
	int32 Levels = 1;
	for (int32 I = 1; I < 4; I++)
	{
		bool bNew = true;
		for (int32 J = 0; J < I; J++) bNew &= C[J] != C[I];
		Levels += bNew ? 1 : 0;
	}
	if (Levels >= 3) return ETileCorner::Junction;
	// South-west as north-east and south-east as north-west, the two different.
	return Levels == 2 && C[0] == C[3] && C[1] == C[2] ? ETileCorner::Contact : ETileCorner::Plain;
}

// The steps into corner P and out of it.
void CSCityTerraceTiles_StepsAt(const FTileCells& Cells, const FIntPoint& P, FTileSteps& In, FTileSteps& Out)
{
	const int16 SW = Cells(P.X - 1, P.Y - 1);
	const int16 SE = Cells(P.X, P.Y - 1);
	const int16 NW = Cells(P.X - 1, P.Y);
	const int16 NE = Cells(P.X, P.Y);
	// The side from P to Q, A on its left going that way and B on its right: out of P if A is the greater, into it if B is.
	auto Side = [&](const FIntPoint& Q, int16 A, int16 B)
	{
		if (A > B) Out.Add(FTileStep{ P, Q, A, B });
		else if (B > A) In.Add(FTileStep{ Q, P, B, A });
	};
	Side(P + FIntPoint(0, 1), NW, NE);
	Side(P + FIntPoint(0, -1), SE, SW);
	Side(P + FIntPoint(1, 0), NE, SE);
	Side(P + FIntPoint(-1, 0), SW, NW);
}

// The step after S and the one before it: through a plain corner, where there is just one; with bContacts through a contact too, the way the
// whole map's tracing goes there (turning left: the greater level's cells kept apart). Never through a junction.
bool CSCityTerraceTiles_Next(const FTileCells& Cells, const FTileStep& S, FTileStep& OutNext, bool bContacts = false)
{
	const ETileCorner Kind = CSCityTerraceTiles_Kind(Cells, S.To);
	if (Kind == ETileCorner::Junction || (Kind == ETileCorner::Contact && !bContacts)) return false;
	FTileSteps In, Out;
	CSCityTerraceTiles_StepsAt(Cells, S.To, In, Out);
	const FIntPoint Way = S.To - S.From;
	for (const FTileStep& Step : Out)
	{
		const FIntPoint Then = Step.To - Step.From;
		if (Out.Num() != 1 && Way.X * Then.Y - Way.Y * Then.X <= 0) continue;
		OutNext = Step;
		return true;
	}
	return false;
}

bool CSCityTerraceTiles_Prev(const FTileCells& Cells, const FTileStep& S, FTileStep& OutPrev, bool bContacts = false)
{
	const ETileCorner Kind = CSCityTerraceTiles_Kind(Cells, S.From);
	if (Kind == ETileCorner::Junction || (Kind == ETileCorner::Contact && !bContacts)) return false;
	FTileSteps In, Out;
	CSCityTerraceTiles_StepsAt(Cells, S.From, In, Out);
	const FIntPoint Way = S.To - S.From;
	for (const FTileStep& Step : In)
	{
		const FIntPoint Before = Step.To - Step.From;
		if (In.Num() != 1 && Before.X * Way.Y - Before.Y * Way.X <= 0) continue;
		OutPrev = Step;
		return true;
	}
	return false;
}

// The steps of the cells of a rectangle (Max not in it), each cell's sides where the level falls, in the order VectorizeTerraces finds them.
void CSCityTerraceTiles_Sides(const FTileCells& Cells, const FIntRect& Rect, TFunctionRef<void(const FTileStep&)> Visit)
{
	for (int32 Y = Rect.Min.Y; Y < Rect.Max.Y; Y++)
	{
		for (int32 X = Rect.Min.X; X < Rect.Max.X; X++)
		{
			const int16 V = Cells(X, Y);
			if (V == TerraceNone) continue;
			auto Side = [&](int32 NX, int32 NY, const FIntPoint& From, const FIntPoint& To)
			{
				const int16 N = Cells(NX, NY);
				if (N < V) Visit(FTileStep{ From, To, V, N });
			};
			Side(X + 1, Y, FIntPoint(X + 1, Y), FIntPoint(X + 1, Y + 1));
			Side(X - 1, Y, FIntPoint(X, Y + 1), FIntPoint(X, Y));
			Side(X, Y + 1, FIntPoint(X + 1, Y + 1), FIntPoint(X, Y + 1));
			Side(X, Y - 1, FIntPoint(X, Y), FIntPoint(X + 1, Y));
		}
	}
}

// A step as a stretch of two points, in the way of cuts (the squarer's Obstacles).
void CSCityTerraceTiles_AddSide(TArray<FTerraceChain>& Out, const FTileStep& Step)
{
	FTerraceChain& Chain = Out.AddDefaulted_GetRef();
	Chain.Points = { FVector2D(Step.From), FVector2D(Step.To) };
	Chain.Left = Step.Left;
	Chain.Right = Step.Right;
}

// Where a boundary crosses from one tile to the next (CSCityTerraceTiles.h): the cells' corner P, the step into it (the first tile's) and out of
// it (the next tile's), and X, where both tiles end their stretches; bStraight: X on the boundary's own line. The same from either tile.
struct FTileCrossing
{
	FIntPoint P = FIntPoint::ZeroValue;
	FTileStep In;
	FTileStep Out;
	FVector2D X = FVector2D::ZeroVector;
	bool bStraight = false;
};

FTileCrossing CSCityTerraceTiles_Cross(const FTileCells& Cells, int32 S, const FTileStep& In, const FTileStep& Out, double Tolerance)
{
	FTileCrossing C;
	C.P = In.To;
	C.In = In;
	C.Out = Out;
	C.X = FVector2D(C.P);
	const FIntPoint A = TerraceTileOf(In.Cell(), S);
	const FIntPoint B = TerraceTileOf(Out.Cell(), S);
	// Through a tile's corner into the tile diagonal to it: that corner.
	if ((A.X != B.X) == (A.Y != B.Y)) return C;
	const bool bAcrossX = A.X != B.X;
	const int32 Line = (bAcrossX ? FMath::Max(A.X, B.X) : FMath::Max(A.Y, B.Y)) * S;
	if ((bAcrossX ? C.P.X : C.P.Y) != Line) return C;
	// The boundary round it each way, to where it ends or would meet the other way.
	TArray<FTileStep, TInlineAllocator<CSCityTerraceTiles_Window>> Before;
	TArray<FTileStep, TInlineAllocator<CSCityTerraceTiles_Window>> After;
	for (FTileStep Step = In; Before.Num() < CSCityTerraceTiles_Window;)
	{
		Before.Add(Step);
		FTileStep Prior;
		if (!CSCityTerraceTiles_Prev(Cells, Step, Prior) || Prior == Out) break;
		Step = Prior;
	}
	for (FTileStep Step = Out; After.Num() < CSCityTerraceTiles_Window && !Before.Contains(Step);)
	{
		After.Add(Step);
		FTileStep Later;
		if (!CSCityTerraceTiles_Next(Cells, Step, Later)) break;
		Step = Later;
	}
	if (Before.Num() < CSCityTerraceTiles_LeastWindow || After.Num() < CSCityTerraceTiles_LeastWindow) return C;
	TArray<FVector2D, TInlineAllocator<2 * CSCityTerraceTiles_Window>> Points;
	for (int32 I = Before.Num() - 1; I >= 0; I--) Points.Add(Before[I].Middle());
	for (const FTileStep& Step : After) Points.Add(Step.Middle());
	FVector2D Dir;
	double Worst = 0.0;
	const FVector2D Middle = TerraceDetail::FitLine(Points, Dir, Worst);
	const double Across = bAcrossX ? Dir.X : Dir.Y;
	if (Worst > Tolerance + 1e-9 || FMath::Abs(Across) < FMath::Sin(FMath::DegreesToRadians(CSCityTerraceTiles_LeastCrossing))) return C;
	const double T = (double(Line) - (bAcrossX ? Middle.X : Middle.Y)) / Across;
	const double Along = bAcrossX ? Middle.Y + Dir.Y * T : Middle.X + Dir.X * T;
	const double Corner = bAcrossX ? double(C.P.Y) : double(C.P.X);
	const double Lo = double((bAcrossX ? A.Y : A.X) * S);
	const double Slid = FMath::Clamp(Along, FMath::Max(Corner - CSCityTerraceTiles_Slide, Lo), FMath::Min(Corner + CSCityTerraceTiles_Slide, Lo + S));
	C.X = bAcrossX ? FVector2D(double(Line), Slid) : FVector2D(Slid, double(Line));
	C.bStraight = true;
	return C;
}

// The outline's turn at a step (degrees): between where it comes from TurnWindow steps back and where it goes TurnWindow steps on; 0 where it
// ends within 3 steps either way.
double CSCityTerraceTiles_Turn(const FTileCells& Cells, const FTileStep& Here)
{
	FTileStep Back = Here;
	FTileStep Ahead = Here;
	FTileStep Step;
	int32 Backs = 0;
	int32 Aheads = 0;
	for (; Backs < CSCityTerraceTiles_TurnWindow && CSCityTerraceTiles_Prev(Cells, Back, Step, true) && !(Step == Here); Backs++) Back = Step;
	for (; Aheads < CSCityTerraceTiles_TurnWindow && CSCityTerraceTiles_Next(Cells, Ahead, Step, true) && !(Step == Here); Aheads++) Ahead = Step;
	if (Backs < 3 || Aheads < 3) return 0.0;
	const FVector2D In = (Here.Middle() - Back.Middle()).GetSafeNormal();
	const FVector2D Out = (Ahead.Middle() - Here.Middle()).GetSafeNormal();
	return FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(In.Dot(Out), -1.0, 1.0)));
}

// Whether a step is on a single cell's outline (its loop, turning left through contacts, closes within 4 steps): a speck the squaring drops before
// it cuts anything, so never in a cut's way.
bool CSCityTerraceTiles_OnSpeck(const FTileCells& Cells, const FTileStep& Step)
{
	FTileStep Here = Step;
	for (int32 K = 0; K < 4; K++)
	{
		FTileStep Then;
		if (!CSCityTerraceTiles_Next(Cells, Here, Then, true)) return false;
		if (Then == Step) return true;
		Here = Then;
	}
	return false;
}

// The order sharp points are taken in: by their steps' corners.
bool CSCityTerraceTiles_Before(const FTileStep& A, const FTileStep& B)
{
	if (A.From.X != B.From.X) return A.From.X < B.From.X;
	if (A.From.Y != B.From.Y) return A.From.Y < B.From.Y;
	if (A.To.X != B.To.X) return A.To.X < B.To.X;
	return A.To.Y < B.To.Y;
}

// A sharp point of an outline (Tip: the step it turns most at) cut square from the cells round it where its cut reaches past a tile's border
// (CSCityTerraceTiles.h): the cells the cut moves, each its level now. False where it is no sharp point, cannot be cut, or lies all in its tip's
// tile (the cells it moves, and the steps its sides were fitted to): that tile's own squaring cuts it from its own outline.
bool CSCityTerraceTiles_CutPoint(const FTileCells& Cells, int32 S, const FTileStep& Tip, const FTerraceVectorSettings& Settings, FTerraceMoved& OutMoved)
{
	// Its two sides, each from SpikeSkip steps off its tip on as far as its steps stay within Tolerance of one line (SpikeSide steps at the most).
	TArray<FTileStep> Walked = { Tip };
	FVector2D Middle[2];
	FVector2D Dir[2];
	FVector2D Far[2];
	for (int32 Side = 0; Side < 2; Side++)
	{
		TArray<FVector2D> Line;
		FTileStep Step = Tip;
		for (int32 K = 1; K <= CSCityTerraceTiles_SpikeSkip + CSCityTerraceTiles_SpikeSide; K++)
		{
			FTileStep Then;
			if (!(Side == 0 ? CSCityTerraceTiles_Prev(Cells, Step, Then, true) : CSCityTerraceTiles_Next(Cells, Step, Then, true)) || Walked.Contains(Then)) break;
			Step = Then;
			Walked.Add(Step);
			if (K <= CSCityTerraceTiles_SpikeSkip) continue;
			Line.Add(Step.Middle());
			if (Line.Num() < 4) continue;
			FVector2D Way;
			double Worst = 0.0;
			TerraceDetail::FitLine(Line, Way, Worst);
			if (Worst <= Settings.Tolerance + 1e-9) continue;
			Line.Pop();
			break;
		}
		if (Line.Num() < CSCityTerraceTiles_SpikeLeast) return false;
		double Worst = 0.0;
		// Its direction away from the tip, the order of its points.
		Middle[Side] = TerraceDetail::FitLine(Line, Dir[Side], Worst);
		Far[Side] = Line.Last();
	}
	// Where they meet, near its tip, and the angle between them.
	const double Den = Dir[0].X * Dir[1].Y - Dir[0].Y * Dir[1].X;
	if (FMath::Abs(Den) < 1e-6) return false;
	const FVector2D Delta = Middle[1] - Middle[0];
	const FVector2D Apex = Middle[0] + Dir[0] * ((Delta.X * Dir[1].Y - Delta.Y * Dir[1].X) / Den);
	const double Degrees = FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(Dir[0].Dot(Dir[1]), -1.0, 1.0)));
	const double ReachBefore = (Far[0] - Apex).Dot(Dir[0]);
	const double ReachAfter = (Far[1] - Apex).Dot(Dir[1]);
	if (Degrees >= Settings.SharpDegrees - CSCityTerraceTiles_SpikeSlack || FVector2D::Distance(Apex, Tip.Middle()) > CSCityTerraceTiles_SpikeApex || ReachBefore <= 1.0 || ReachAfter <= 1.0) return false;
	// As a corner of a stretch: from the side it comes along, through its point, on along the other side.
	const TArray<FVector2D> Corner = { Apex + Dir[0] * ReachBefore, Apex, Apex + Dir[1] * ReachAfter };
	// In its way: every other cell side round it.
	TSet<TPair<FIntPoint, FIntPoint>> Fitted;
	for (const FTileStep& Step : Walked) Fitted.Add(TPair<FIntPoint, FIntPoint>(Step.From, Step.To));
	const int32 Radius = FMath::Min(FMath::CeilToInt32(Settings.MaxSquareCut * 1.1) + 2, S - 2);
	const FIntPoint Around(FMath::FloorToInt32(Apex.X), FMath::FloorToInt32(Apex.Y));
	TArray<FTerraceChain> Others;
	CSCityTerraceTiles_Sides(Cells, FIntRect(Around - FIntPoint(Radius, Radius), Around + FIntPoint(Radius + 1, Radius + 1)), [&](const FTileStep& Step)
	{
		if (!Fitted.Contains(TPair<FIntPoint, FIntPoint>(Step.From, Step.To)) && !CSCityTerraceTiles_OnSpeck(Cells, Step)) CSCityTerraceTiles_AddSide(Others, Step);
	});
	auto CellsAt = [&Cells](int32 X, int32 Y) { return Cells(X, Y); };
	// How far a point is from the nearest tile border (cells).
	auto OffBorder = [S](const FVector2D& P)
	{
		const double X = P.X - FMath::FloorToDouble(P.X / S) * S;
		const double Y = P.Y - FMath::FloorToDouble(P.Y / S) * S;
		return FMath::Min(FMath::Min(X, S - X), FMath::Min(Y, S - Y));
	};
	// Cut as the whole map cuts one; then, where an end of the cut lies within SpikeOffBorder of a border, a little wider or narrower if that
	// keeps both ends off it (so that the corners the cut makes lie within one tile's outline), else as it was.
	const FIntPoint Home = TerraceTileOf(Tip.Cell(), S);
	FTerraceVectorSettings Trial = Settings;
	bool bFirst = true;
	for (const double Width : { 1.0, 1.15, 0.87, 1.3, 0.75 })
	{
		Trial.SquareWidth = Settings.SquareWidth * Width;
		TArray<FVector2D> Points = Corner;
		FTerraceMoved Moved;
		FVector2D Before;
		FVector2D After;
		const bool bCut = TerraceDetail::CutCornerAt(Points, 1, Tip.Left, Tip.Right, CellsAt, Trial, Others, Moved, Before, After);
		if (bFirst)
		{
			if (!bCut) return false;
			bool bHome = true;
			for (const TPair<FIntPoint, int16>& Pair : Moved) bHome &= TerraceTileOf(Pair.Key, S) == Home;
			for (const FTileStep& Step : Walked) bHome &= TerraceTileOf(Step.Cell(), S) == Home;
			if (bHome) return false;
			OutMoved = Moved;
			bFirst = false;
		}
		if (!bCut || OffBorder(Before) < CSCityTerraceTiles_SpikeOffBorder || OffBorder(After) < CSCityTerraceTiles_SpikeOffBorder) continue;
		OutMoved = MoveTemp(Moved);
		return true;
	}
	return true;
}

// A junction (cell corner J, three levels or more round it) whose sharpest sector is cut square from the cells round it where the cut reaches past
// a tile's border: each boundary from it fitted on from its first step as far as its steps stay within Tolerance of one line (SpikeSide steps at
// the most, 3 at least), turned about J, and the whole map's junction squaring (SquareJunction) run on those, its sectors SpikeSlack sharper than
// SharpDegrees at least; the cells it moves, each its level now. False where none is cut, or the cells it moves and the steps fitted all lie in one
// tile (that tile's own squaring cuts it).
bool CSCityTerraceTiles_CutJunction(const FTileCells& Cells, int32 S, const FIntPoint& J, const FTerraceVectorSettings& Settings, FTerraceMoved& OutMoved)
{
	FTileSteps In, Out;
	CSCityTerraceTiles_StepsAt(Cells, J, In, Out);
	const FVector2D At(J);
	TArray<FTerraceChain> Sides;
	TArray<FTileStep> Walked;
	auto Fit = [&](const FTileStep& First, bool bOut)
	{
		TArray<FVector2D> Line = { First.Middle() };
		Walked.Add(First);
		FTileStep Step = First;
		for (int32 K = 0; K < CSCityTerraceTiles_SpikeSide; K++)
		{
			FTileStep Then;
			if (!(bOut ? CSCityTerraceTiles_Next(Cells, Step, Then, true) : CSCityTerraceTiles_Prev(Cells, Step, Then, true)) || Walked.Contains(Then)) break;
			Step = Then;
			Walked.Add(Step);
			Line.Add(Step.Middle());
			if (Line.Num() < 4) continue;
			FVector2D Way;
			double Worst = 0.0;
			TerraceDetail::FitLine(Line, Way, Worst);
			if (Worst <= Settings.Tolerance + 1e-9) continue;
			Line.Pop();
			break;
		}
		if (Line.Num() < CSCityTerraceTiles_SpikeLeast) return false;
		FVector2D Dir;
		double Worst = 0.0;
		TerraceDetail::FitLine(Line, Dir, Worst);
		if (Dir.Dot(Line.Last() - At) < 0.0) Dir = -Dir;
		const double Reach = (Line.Last() - At).Dot(Dir);
		if (Reach <= 1.0) return false;
		FTerraceChain& Side = Sides.AddDefaulted_GetRef();
		Side.Left = First.Left;
		Side.Right = First.Right;
		Side.Points = bOut ? TArray<FVector2D>({ At, At + Dir * Reach }) : TArray<FVector2D>({ At + Dir * Reach, At });
		return true;
	};
	for (const FTileStep& Step : Out) if (!Fit(Step, true)) return false;
	for (const FTileStep& Step : In) if (!Fit(Step, false)) return false;
	TSet<TPair<FIntPoint, FIntPoint>> Fitted;
	for (const FTileStep& Step : Walked) Fitted.Add(TPair<FIntPoint, FIntPoint>(Step.From, Step.To));
	const int32 Radius = FMath::Min(FMath::CeilToInt32(Settings.MaxSquareCut * 1.1) + 2, S - 2);
	TArray<FTerraceChain> Others;
	CSCityTerraceTiles_Sides(Cells, FIntRect(J - FIntPoint(Radius, Radius), J + FIntPoint(Radius, Radius)), [&](const FTileStep& Step)
	{
		if (!Fitted.Contains(TPair<FIntPoint, FIntPoint>(Step.From, Step.To)) && !CSCityTerraceTiles_OnSpeck(Cells, Step)) CSCityTerraceTiles_AddSide(Others, Step);
	});
	auto CellsAt = [&Cells](int32 X, int32 Y) { return Cells(X, Y); };
	FTerraceVectorSettings Trial = Settings;
	Trial.SharpDegrees = Settings.SharpDegrees - CSCityTerraceTiles_SpikeSlack;
	FTerraceMoved Moved;
	if (!TerraceDetail::CutJunctionAt(Sides, At, CellsAt, Trial, Others, Moved)) return false;
	const FIntPoint Home = TerraceTileOf(Walked[0].Cell(), S);
	bool bHome = true;
	for (const TPair<FIntPoint, int16>& Pair : Moved) bHome &= TerraceTileOf(Pair.Key, S) == Home;
	for (const FTileStep& Step : Walked) bHome &= TerraceTileOf(Step.Cell(), S) == Home;
	if (bHome) return false;
	OutMoved = MoveTemp(Moved);
	return true;
}

// The cells moved by cutting the sharp points near a tile whose cut reaches past a tile's border (CutPoint), the same from every tile that sees
// one: each point a step within SpikeFar of the tile's cells at which its outline turns LeastTurn or more and most within 2 x TurnWindow steps
// either way (of two alike, the lesser step), cut in the order of their steps, a later cut's cells over an earlier's. Read from the cells round
// the tile as painted (not as cut).
void CSCityTerraceTiles_SharpCuts(const FTileCells& Cells, int32 S, const FIntRect& Own, const FTerraceVectorSettings& Settings, TMap<FIntPoint, int16>& OutCells)
{
	if (Settings.SharpDegrees <= 0.0) return;
	TMap<TPair<FIntPoint, FIntPoint>, double> Turns;
	auto TurnAt = [&Turns, &Cells](const FTileStep& Step)
	{
		const TPair<FIntPoint, FIntPoint> Key(Step.From, Step.To);
		if (const double* Found = Turns.Find(Key)) return *Found;
		return Turns.Add(Key, CSCityTerraceTiles_Turn(Cells, Step));
	};
	const int32 Far = FMath::Min(CSCityTerraceTiles_SpikeFar, S / 2);
	TArray<FTileStep> Points;
	CSCityTerraceTiles_Sides(Cells, FIntRect(Own.Min - FIntPoint(Far, Far), Own.Max + FIntPoint(Far, Far)), [&](const FTileStep& Step)
	{
		const double Turn = TurnAt(Step);
		if (Turn < CSCityTerraceTiles_LeastTurn) return;
		for (int32 Way = 0; Way < 2; Way++)
		{
			FTileStep Other = Step;
			for (int32 K = 0; K < 2 * CSCityTerraceTiles_TurnWindow; K++)
			{
				FTileStep Then;
				if (!(Way == 0 ? CSCityTerraceTiles_Prev(Cells, Other, Then, true) : CSCityTerraceTiles_Next(Cells, Other, Then, true)) || Then == Step) break;
				Other = Then;
				const double Near = TurnAt(Other);
				if (Near > Turn || (Near == Turn && CSCityTerraceTiles_Before(Other, Step))) return;
			}
		}
		Points.Add(Step);
	});
	Points.Sort([](const FTileStep& A, const FTileStep& B) { return CSCityTerraceTiles_Before(A, B); });
	for (const FTileStep& Point : Points)
	{
		FTerraceMoved Moved;
		if (!CSCityTerraceTiles_CutPoint(Cells, S, Point, Settings, Moved)) continue;
		for (const TPair<FIntPoint, int16>& Pair : Moved) OutCells.Add(Pair.Key, Pair.Value);
	}
	// Then the junctions within Far of it, row by row (CutJunction).
	for (int32 Y = Own.Min.Y - Far; Y <= Own.Max.Y + Far; Y++)
	{
		for (int32 X = Own.Min.X - Far; X <= Own.Max.X + Far; X++)
		{
			FTerraceMoved Moved;
			if (CSCityTerraceTiles_Kind(Cells, FIntPoint(X, Y)) != ETileCorner::Junction || !CSCityTerraceTiles_CutJunction(Cells, S, FIntPoint(X, Y), Settings, Moved)) continue;
			for (const TPair<FIntPoint, int16>& Pair : Moved) OutCells.Add(Pair.Key, Pair.Value);
		}
	}
}
}

bool FTerraceTile::Same(const FTerraceTile& Other) const
{
	if (Chains.Num() != Other.Chains.Num() || Moved.Num() != Other.Moved.Num()) return false;
	for (int32 I = 0; I < Chains.Num(); I++)
	{
		const FTerraceChain& A = Chains[I];
		const FTerraceChain& B = Other.Chains[I];
		if (A.Left != B.Left || A.Right != B.Right || A.bClosed != B.bClosed || A.Loop != B.Loop || A.Points != B.Points) return false;
	}
	for (const TPair<FIntPoint, int16>& Pair : Moved)
	{
		const int16* Found = Other.Moved.Find(Pair.Key);
		if (!Found || *Found != Pair.Value) return false;
	}
	return true;
}

FIntPoint TerraceTileOf(const FIntPoint& Cell, int32 TileCells)
{
	return FIntPoint(CSCityTerraceTiles_FloorDiv(Cell.X, TileCells), CSCityTerraceTiles_FloorDiv(Cell.Y, TileCells));
}

FBox2D TerraceTileBox(const FIntPoint& Tile, int32 TileCells)
{
	const FVector2D Min = FVector2D(Tile * TileCells) * TerraceCellCm;
	return FBox2D(Min, Min + FVector2D(TileCells * TerraceCellCm));
}

int32 TerraceTilesWorkedOnCpu()
{
	return GCSCityTerraceTiles_WorkedOnCpu.load(std::memory_order_relaxed);
}

FTerraceTile VectorizeTerraceTile(TFunctionRef<int16(int32, int32)> CellAt, const FIntPoint& Tile, int32 TileCells, const FTerraceVectorSettings& Settings)
{
	GCSCityTerraceTiles_WorkedOnCpu.fetch_add(1, std::memory_order_relaxed);
	FTerraceTile Result;
	const int32 S = FMath::Max(TileCells, 16);
	const FIntRect Own(Tile * S, Tile * S + FIntPoint(S, S));
	// The other tiles' cell sides in the way of its own cuts, this far round it; its cells kept for all it reads (the eight tiles round it).
	const int32 Margin = FMath::Clamp(FMath::CeilToInt32(Settings.MaxSquareCut * 1.5) + 8, 8, S - 2);
	FTileCells Cells(CellAt, Own.Min - FIntPoint(S - 2, S - 2), S + 2 * (S - 2));
	auto Mine = [&Own](const FIntPoint& Cell) { return Cell.X >= Own.Min.X && Cell.Y >= Own.Min.Y && Cell.X < Own.Max.X && Cell.Y < Own.Max.Y; };
	FTerraceMoved Moved;

	// 0. Sharp points whose cut reaches past a tile's border cut in the cells first, alike in every tile they reach; its own cells they move are
	// its result.
	{
		TMap<FIntPoint, int16> Cut;
		CSCityTerraceTiles_SharpCuts(Cells, S, Own, Settings, Cut);
		Cells.Override(Cut);
		for (const TPair<FIntPoint, int16>& Pair : Cut) if (Mine(Pair.Key)) Moved.Add(Pair.Key, Pair.Value);
	}

	// 1. Its steps: its cells' sides where the level falls.
	TArray<FTileStep> Steps;
	CSCityTerraceTiles_Sides(Cells, Own, [&Steps](const FTileStep& Step) { Steps.Add(Step); });
	if (Steps.Num() > 0)
	{
		// 2. Each step's next where that is the tile's too; a stretch starts at any other (after a junction, a contact or a crossing).
		TMap<FIntPoint, int32> ByFrom;
		ByFrom.Reserve(Steps.Num());
		for (int32 I = 0; I < Steps.Num(); I++) ByFrom.Add(Steps[I].From, I);
		TArray<int32> Next;
		Next.Init(INDEX_NONE, Steps.Num());
		TArray<bool> bAfter;
		bAfter.Init(false, Steps.Num());
		for (int32 I = 0; I < Steps.Num(); I++)
		{
			FTileStep Then;
			if (!CSCityTerraceTiles_Next(Cells, Steps[I], Then) || !Mine(Then.Cell())) continue;
			const int32* Found = ByFrom.Find(Then.From);
			if (!Found || !(Steps[*Found] == Then)) continue;
			Next[I] = *Found;
			bAfter[*Found] = true;
		}

		// 3. Stretches: from each start along the next steps; what is left, loops.
		struct FStretch
		{
			TArray<int32> Steps;
			bool bClosed = false;
		};
		TArray<FStretch> Stretches;
		TArray<bool> bUsed;
		bUsed.Init(false, Steps.Num());
		auto Trace = [&](int32 Start)
		{
			FStretch& Stretch = Stretches.AddDefaulted_GetRef();
			int32 Current = Start;
			while (Current != INDEX_NONE && !bUsed[Current])
			{
				bUsed[Current] = true;
				Stretch.Steps.Add(Current);
				Current = Next[Current];
			}
			Stretch.bClosed = Current == Start;
		};
		for (int32 I = 0; I < Steps.Num(); I++) if (!bAfter[I]) Trace(I);
		for (int32 I = 0; I < Steps.Num(); I++) if (!bUsed[I]) Trace(I);

		// 4. Each stretch's points: an open one's ends at the junction or contact it meets, or where it crosses the tile's border.
		TArray<FTerraceChain> Chains;
		TArray<TArray<FVector2D>> Qs;
		TArray<FTileCrossing> Crossings;
		// Each stretch's crossings at its start and end (INDEX_NONE: none).
		TArray<FIntPoint> CrossingsOf;
		for (const FStretch& Stretch : Stretches)
		{
			const FTileStep& Head = Steps[Stretch.Steps[0]];
			const FTileStep& Tail = Steps[Stretch.Steps.Last()];
			FTerraceChain& Chain = Chains.AddDefaulted_GetRef();
			Chain.Left = Head.Left;
			Chain.Right = Head.Right;
			Chain.bClosed = Stretch.bClosed;
			TArray<FVector2D>& Q = Qs.AddDefaulted_GetRef();
			FIntPoint& Ends = CrossingsOf.Add_GetRef(FIntPoint(INDEX_NONE, INDEX_NONE));
			FTileStep Other;
			if (!Stretch.bClosed)
			{
				if (CSCityTerraceTiles_Prev(Cells, Head, Other))
				{
					Ends.X = Crossings.Add(CSCityTerraceTiles_Cross(Cells, S, Other, Head, Settings.Tolerance));
					Q.Add(Crossings[Ends.X].X);
				}
				else Q.Add(FVector2D(Head.From));
			}
			for (const int32 I : Stretch.Steps) Q.Add(Steps[I].Middle());
			if (!Stretch.bClosed)
			{
				if (CSCityTerraceTiles_Next(Cells, Tail, Other))
				{
					Ends.Y = Crossings.Add(CSCityTerraceTiles_Cross(Cells, S, Tail, Other, Settings.Tolerance));
					Q.Add(Crossings[Ends.Y].X);
				}
				else Q.Add(FVector2D(Tail.To));
			}
		}

		// 5. Groups, whose edges share their directions: the tile's stretches that meet.
		{
			TArray<int32> Parent;
			for (int32 L = 0; L < Chains.Num(); L++) Parent.Add(L);
			auto Root = [&Parent](int32 I)
			{
				while (Parent[I] != I)
				{
					Parent[I] = Parent[Parent[I]];
					I = Parent[I];
				}
				return I;
			};
			TMap<FVector2D, int32> EndAt;
			for (int32 L = 0; L < Chains.Num(); L++)
			{
				if (Chains[L].bClosed) continue;
				for (const FVector2D& End : { Qs[L][0], Qs[L].Last() })
				{
					if (const int32* Other = EndAt.Find(End)) Parent[Root(L)] = Root(*Other);
					else EndAt.Add(End, L);
				}
			}
			for (int32 L = 0; L < Chains.Num(); L++) Chains[L].Loop = Root(L);
		}

		// 6. Fitted, each by itself, its lines at its crossings going through them.
		TArray<uint8> Through;
		for (const FIntPoint& Ends : CrossingsOf) Through.Add(uint8((Ends.X != INDEX_NONE ? 1 : 0) | (Ends.Y != INDEX_NONE ? 2 : 0)));
		TerraceDetail::FitStretches(Chains, Qs, Settings, Through);
		// A piece a few cells across turning half round or more (a small loop a border or a contact broke) that its fit left with under three
		// edges, all within Tolerance of its steps: its cells' own corners instead, so that it does not fold flat.
		for (int32 L = 0; L < Chains.Num(); L++)
		{
			const TArray<int32>& Path = Stretches[L].Steps;
			if (Chains[L].bClosed || Chains[L].Points.Num() > 3) continue;
			FBox2D Box(ForceInit);
			int32 Turns = 0;
			for (int32 K = 0; K < Path.Num(); K++)
			{
				const FTileStep& Step = Steps[Path[K]];
				Box += FVector2D(Step.From);
				Box += FVector2D(Step.To);
				if (K == 0) continue;
				const FIntPoint In = Steps[Path[K - 1]].To - Steps[Path[K - 1]].From;
				const FIntPoint Out = Step.To - Step.From;
				Turns += FMath::Sign(In.X * Out.Y - In.Y * Out.X);
			}
			if (FMath::Abs(Turns) < 2 || Box.GetSize().GetMax() > 3.0) continue;
			TArray<FVector2D> Corners = { Qs[L][0] };
			for (int32 K = 1; K < Path.Num(); K++) if (Steps[Path[K - 1]].To - Steps[Path[K - 1]].From != Steps[Path[K]].To - Steps[Path[K]].From) Corners.Add(FVector2D(Steps[Path[K]].From));
			Corners.Add(Qs[L].Last());
			Chains[L].Points = MoveTemp(Corners);
		}

		// 7. Its own sharp corners, against the other tiles' cell sides round it (not those going on from its crossings); its border and the
		// contacts kept as they are.
		TArray<FTerraceChain> Others;
		{
			TArray<FVector2D> Near;
			for (const FTileCrossing& Crossing : Crossings) Near.Add(Crossing.X);
			const FIntRect Round(Own.Min - FIntPoint(Margin, Margin), Own.Max + FIntPoint(Margin, Margin));
			CSCityTerraceTiles_Sides(Cells, Round, [&](const FTileStep& Step)
			{
				if (Mine(Step.Cell())) return;
				for (const FVector2D& X : Near) if (FVector2D::DistSquared(X, Step.Middle()) <= FMath::Square(CSCityTerraceTiles_GoingOn)) return;
				CSCityTerraceTiles_AddSide(Others, Step);
			});
		}
		auto CellsAt = [&Cells](int32 X, int32 Y) { return Cells(X, Y); };
		TSet<FVector2D> Shared;
		for (const FTileCrossing& Crossing : Crossings) Shared.Add(Crossing.X);
		// Where another tile's stretch may end too: a point on its border that is a crossing's, not a cells' corner (a cut's), or a cells' corner
		// with a step of another tile's at it. A junction on its border all of whose steps are its own is its alone.
		auto Kept = [&Cells, &Shared, &Mine, Own](const FVector2D& P)
		{
			if (P.X != Own.Min.X && P.X != Own.Max.X && P.Y != Own.Min.Y && P.Y != Own.Max.Y) return false;
			const FIntPoint Corner(FMath::FloorToInt32(P.X), FMath::FloorToInt32(P.Y));
			if (Shared.Contains(P) || FVector2D(Corner) != P) return true;
			FTileSteps In, Out;
			CSCityTerraceTiles_StepsAt(Cells, Corner, In, Out);
			for (const FTileStep& Step : In) if (!Mine(Step.Cell())) return true;
			for (const FTileStep& Step : Out) if (!Mine(Step.Cell())) return true;
			return false;
		};
		auto KeepJunction = [&Cells, Kept](const FVector2D& P)
		{
			const FIntPoint Corner(FMath::FloorToInt32(P.X), FMath::FloorToInt32(P.Y));
			return Kept(P) || (FVector2D(Corner) == P && CSCityTerraceTiles_Kind(Cells, Corner) == ETileCorner::Contact);
		};
		TerraceDetail::SquareStretches(Chains, CellsAt, Settings, Moved, Others, KeepJunction, Kept);

		// 8. In world cm.
		for (FTerraceChain& Chain : Chains) for (FVector2D& P : Chain.Points) P *= TerraceCellCm;
		Result.Chains = MoveTemp(Chains);
	}

	// Its specks: its own cells read as the level round them, unless a cut moved them already.
	for (int32 Y = Own.Min.Y; Y < Own.Max.Y; Y++)
	{
		for (int32 X = Own.Min.X; X < Own.Max.X; X++)
		{
			const int16 Level = Cells(X, Y);
			if (Level != Cells.AsPainted(X, Y) && !Moved.Contains(FIntPoint(X, Y))) Moved.Add(FIntPoint(X, Y), Level);
		}
	}
	Result.Moved = MoveTemp(Moved);
	return Result;
}

void FTerraceTileCache::Recompute(TFunctionRef<int16(int32, int32)> CellAt, TConstArrayView<FIntPoint> Dirty, const FTerraceVectorSettings& Settings, TArray<FIntPoint>* OutChanged)
{
	TSet<FIntPoint> Round;
	for (const FIntPoint& Tile : Dirty)
	{
		for (int32 Y = -1; Y <= 1; Y++)
		{
			for (int32 X = -1; X <= 1; X++) Round.Add(Tile + FIntPoint(X, Y));
		}
	}
	Work(CellAt, Round.Array(), Settings, OutChanged);
}

void FTerraceTileCache::RecomputeAll(TFunctionRef<int16(int32, int32)> CellAt, TConstArrayView<FIntPoint> Cells, const FTerraceVectorSettings& Settings, TArray<FIntPoint>* OutChanged)
{
	TSet<FIntPoint> Painted;
	for (const FIntPoint& Cell : Cells) Painted.Add(TerraceTileOf(Cell, TileCells));
	TSet<FIntPoint> Round;
	for (const FIntPoint& Tile : Painted)
	{
		for (int32 Y = -1; Y <= 1; Y++)
		{
			for (int32 X = -1; X <= 1; X++) Round.Add(Tile + FIntPoint(X, Y));
		}
	}
	// Those kept from before that nothing painted reaches any more come out empty and go.
	for (const TPair<FIntPoint, FTerraceTile>& Pair : Tiles) Round.Add(Pair.Key);
	Work(CellAt, Round.Array(), Settings, OutChanged);
}

void FTerraceTileCache::Land(TConstArrayView<FIntPoint> Keys, TArray<FTerraceTile>&& Results, TArray<FIntPoint>* OutChanged)
{
	// Row by row, as Work goes (OutChanged in that order); a key given twice, its last.
	TArray<int32> Order;
	for (int32 I = 0; I < FMath::Min(Keys.Num(), Results.Num()); I++) Order.Add(I);
	Order.Sort([&Keys](int32 A, int32 B) { return Keys[A].Y != Keys[B].Y ? Keys[A].Y < Keys[B].Y : (Keys[A].X != Keys[B].X ? Keys[A].X < Keys[B].X : A < B); });
	for (int32 K = 0; K < Order.Num(); K++)
	{
		const int32 I = Order[K];
		if (K + 1 < Order.Num() && Keys[Order[K + 1]] == Keys[I]) continue;
		const FTerraceTile* Was = Tiles.Find(Keys[I]);
		const bool bSame = Was ? Was->Same(Results[I]) : Results[I].IsEmpty();
		if (!bSame && OutChanged) OutChanged->Add(Keys[I]);
		if (Results[I].IsEmpty()) Tiles.Remove(Keys[I]);
		else Tiles.Add(Keys[I], MoveTemp(Results[I]));
	}
	Results.Reset();
}

void FTerraceTileCache::Work(TFunctionRef<int16(int32, int32)> CellAt, TArray<FIntPoint> InKeys, const FTerraceVectorSettings& Settings, TArray<FIntPoint>* OutChanged)
{
	InKeys.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	TArray<FTerraceTile> Results;
	Results.SetNum(InKeys.Num());
	const int32 Size = TileCells;
	// Each tile reads cells and writes its own result only (CSCityTerraceTiles.h); what tells of corners left sharp is the caller's, on one thread.
	ParallelFor(InKeys.Num(), [&](int32 I) { Results[I] = VectorizeTerraceTile(CellAt, InKeys[I], Size, Settings); }, Settings.OnLeftSharp ? EParallelForFlags::ForceSingleThread : EParallelForFlags::None);
	for (int32 I = 0; I < InKeys.Num(); I++)
	{
		const FTerraceTile* Was = Tiles.Find(InKeys[I]);
		const bool bSame = Was ? Was->Same(Results[I]) : Results[I].IsEmpty();
		if (!bSame && OutChanged) OutChanged->Add(InKeys[I]);
		if (Results[I].IsEmpty()) Tiles.Remove(InKeys[I]);
		else Tiles.Add(InKeys[I], MoveTemp(Results[I]));
	}
}

TArray<FIntPoint> FTerraceTileCache::Keys() const
{
	TArray<FIntPoint> Out;
	Tiles.GetKeys(Out);
	Out.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	return Out;
}

TArray<FTerraceChain> FTerraceTileCache::AllChains() const
{
	TArray<FTerraceChain> Out;
	for (const FIntPoint& Key : Keys()) Out.Append(Tiles[Key].Chains);
	return Out;
}

FTerraceMoved FTerraceTileCache::AllMoved() const
{
	FTerraceMoved Out;
	for (const FIntPoint& Key : Keys()) for (const TPair<FIntPoint, int16>& Pair : Tiles[Key].Moved) Out.Add(Pair.Key, Pair.Value);
	return Out;
}

TArray<FTerraceChain> StitchTerraceChains(const TArray<FTerraceChain>& Chains)
{
	TArray<FTerraceChain> Out = Chains;
	TerraceDetail::MergeStretches(Out);
	return Out;
}

int32 CountSharpTerraceCornersTiled(const TArray<FTerraceChain>& Chains, double Degrees)
{
	const TArray<FTerraceChain> Joined = StitchTerraceChains(Chains);
	// The ends at each point: how many, and whether all part the same two levels (four or more so: a contact).
	struct FEnds
	{
		int32 Count = 0;
		int16 Left = TerraceNone;
		int16 Right = TerraceNone;
		bool bOnePair = true;
	};
	TMap<FVector2D, FEnds> Ends;
	for (const FTerraceChain& Chain : Joined)
	{
		if (Chain.bClosed || Chain.Points.Num() < 2) continue;
		for (const FVector2D& End : { Chain.Points[0], Chain.Points.Last() })
		{
			FEnds& At = Ends.FindOrAdd(End);
			At.bOnePair &= At.Count == 0 || (At.Left == Chain.Left && At.Right == Chain.Right);
			At.Left = Chain.Left;
			At.Right = Chain.Right;
			At.Count++;
		}
	}
	int32 Count = 0;
	TerraceDetail::ForEachSharp(Joined, Degrees, [&Ends, &Count](const FVector2D& At, double)
	{
		const FEnds* Found = Ends.Find(At);
		if (!Found || Found->Count < 4 || !Found->bOnePair) Count++;
	});
	return Count;
}
}
