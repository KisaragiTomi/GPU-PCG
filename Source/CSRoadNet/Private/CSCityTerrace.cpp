#include "CSCityTerrace.h"
#include "CSCityTerraceTiles.h"

namespace CSCity
{
namespace
{
// One side of a cell where the level changes, along the cells' corners: the greater level on its left.
struct FTerraceStep
{
	FIntPoint From;
	FIntPoint To;
	int16 Left = TerraceNone;
	int16 Right = TerraceNone;
	bool bUsed = false;
};

// A straight line: a point on it and its direction.
struct FTerraceLine
{
	FVector2D Point = FVector2D::ZeroVector;
	FVector2D Dir = FVector2D::UnitX();
};

// CityEditGpu wave 6 X6: exact ties decided the way exact arithmetic takes them, as the GPU does (TT_TIE): a fit exactly Tolerance
// off its line (a symmetric bump along an axis) went either way by the last bit of the doubles.
constexpr double CSCityTerrace_Tie = 1e-9;

double CSCityTerrace_Cross(const FVector2D& A, const FVector2D& B)
{
	return A.X * B.Y - A.Y * B.X;
}

// The line through points by least squares across it (not along y), and how far the farthest of them is from it.
FTerraceLine CSCityTerrace_Fit(TConstArrayView<FVector2D> Points, double* OutWorst = nullptr)
{
	FTerraceLine Line;
	FVector2D Centre = FVector2D::ZeroVector;
	for (const FVector2D& P : Points) Centre += P;
	Centre /= double(FMath::Max(Points.Num(), 1));
	double Sxx = 0.0, Syy = 0.0, Sxy = 0.0;
	for (const FVector2D& P : Points)
	{
		const FVector2D D = P - Centre;
		Sxx += D.X * D.X;
		Syy += D.Y * D.Y;
		Sxy += D.X * D.Y;
	}
	const double Angle = 0.5 * FMath::Atan2(2.0 * Sxy, Sxx - Syy);
	Line.Point = Centre;
	Line.Dir = FVector2D(FMath::Cos(Angle), FMath::Sin(Angle));
	// Along the points' own order.
	if (Points.Num() >= 2 && (Points.Last() - Points[0]).Dot(Line.Dir) < 0.0) Line.Dir = -Line.Dir;
	if (OutWorst)
	{
		double Worst = 0.0;
		for (const FVector2D& P : Points) Worst = FMath::Max(Worst, FMath::Abs(CSCityTerrace_Cross(Line.Dir, P - Centre)));
		*OutWorst = Worst;
	}
	return Line;
}

double CSCityTerrace_AngleOf(const FVector2D& Dir)
{
	// 0 .. 180: a line's direction either way.
	double Degrees = FMath::RadiansToDegrees(FMath::Atan2(Dir.Y, Dir.X));
	while (Degrees < 0.0) Degrees += 180.0;
	while (Degrees >= 180.0) Degrees -= 180.0;
	return Degrees;
}

double CSCityTerrace_AngleBetween(double A, double B, double Period)
{
	const double D = FMath::Fmod(FMath::Abs(A - B), Period);
	return FMath::Min(D, Period - D);
}

// Where two lines cross; false when nearly parallel.
bool CSCityTerrace_Intersect(const FTerraceLine& A, const FTerraceLine& B, FVector2D& Out)
{
	const double Denominator = CSCityTerrace_Cross(A.Dir, B.Dir);
	if (FMath::Abs(Denominator) < FMath::Sin(FMath::DegreesToRadians(3.0))) return false;
	const double T = CSCityTerrace_Cross(B.Point - A.Point, B.Dir) / Denominator;
	Out = A.Point + A.Dir * T;
	return true;
}

FVector2D CSCityTerrace_Project(const FTerraceLine& Line, const FVector2D& P)
{
	return Line.Point + Line.Dir * (P - Line.Point).Dot(Line.Dir);
}

// Where two neighbouring lines meet: where they cross, unless that is far from where they were split (they are nearly
// parallel): then halfway between the split point on each.
FVector2D CSCityTerrace_Corner(const FTerraceLine& A, const FTerraceLine& B, const FVector2D& Split)
{
	FVector2D Cross;
	if (CSCityTerrace_Intersect(A, B, Cross) && FVector2D::Distance(Cross, Split) < 3.0) return Cross;
	return 0.5 * (CSCityTerrace_Project(A, Split) + CSCityTerrace_Project(B, Split));
}

// The main direction of a group's edges (0 .. 90 degrees), weighted by length.
double CSCityTerrace_MainDirection(const TArray<TPair<double, double>>& AnglesAndLengths)
{
	double Bins[90] = {};
	for (const TPair<double, double>& Pair : AnglesAndLengths) Bins[FMath::Clamp(int32(FMath::Fmod(Pair.Key, 90.0)), 0, 89)] += Pair.Value;
	int32 Best = 0;
	double BestWeight = -1.0;
	for (int32 Bin = 0; Bin < 90; Bin++)
	{
		double Weight = 0.0;
		for (int32 D = -2; D <= 2; D++) Weight += Bins[(Bin + D + 90) % 90];
		if (Weight > BestWeight)
		{
			BestWeight = Weight;
			Best = Bin;
		}
	}
	// The mean of the angles near the peak, as offsets from it so that 89 and 1 average to 0.
	double Sum = 0.0;
	double Weight = 0.0;
	for (const TPair<double, double>& Pair : AnglesAndLengths)
	{
		const double Folded = FMath::Fmod(Pair.Key, 90.0);
		double Offset = Folded - (Best + 0.5);
		if (Offset > 45.0) Offset -= 90.0;
		if (Offset < -45.0) Offset += 90.0;
		if (FMath::Abs(Offset) > 3.0) continue;
		Sum += Offset * Pair.Value;
		Weight += Pair.Value;
	}
	return Weight > 0.0 ? Best + 0.5 + Sum / Weight : Best + 0.5;
}

// One stretch being fitted. Q: the middles of its staircase's sides, and an open stretch's exact ends first and last. Runs
// of Q, one per line, follow one another without sharing a point: run S is Q[Starts[S] .. RunEnd(S)). Round a closed
// stretch the indices go on past its end (taken modulo its count), and the first run may start before 0.
struct FTerraceFit
{
	TArray<FVector2D> Q;
	TArray<int32> Starts;
	TArray<FTerraceLine> Lines;
	bool bClosed = false;
	int32 Chain = 0;

	const FVector2D& At(int32 I) const
	{
		const int32 N = Q.Num();
		return Q[((I % N) + N) % N];
	}
	int32 RunEnd(int32 S) const
	{
		if (S + 1 < Starts.Num()) return Starts[S + 1];
		return bClosed ? Starts[0] + Q.Num() : Q.Num();
	}
};

// A run's line, how far its points are off it squared and summed, and the farthest.
struct FTerraceRun
{
	FTerraceLine Line;
	double Squares = 0.0;
	double Worst = 0.0;
};

FTerraceRun CSCityTerrace_FitRun(const FTerraceFit& Fit, int32 From, int32 To)
{
	TArray<FVector2D, TInlineAllocator<128>> Points;
	for (int32 I = From; I < To; I++) Points.Add(Fit.At(I));
	FTerraceRun Out;
	Out.Line = CSCityTerrace_Fit(Points, &Out.Worst);
	for (const FVector2D& P : Points) Out.Squares += FMath::Square(CSCityTerrace_Cross(Out.Line.Dir, P - Out.Line.Point));
	return Out;
}

// The stretch split greedily into runs from Start, each as long as its points stay within Tolerance of their own best line.
void CSCityTerrace_Split(FTerraceFit& Fit, int32 Start, double Tolerance)
{
	const int32 End = Start + Fit.Q.Num();
	Fit.Starts.Reset();
	int32 I = Start;
	while (I < End)
	{
		int32 J = FMath::Min(I + 2, End);
		while (J < End && CSCityTerrace_FitRun(Fit, I, J + 1).Worst <= Tolerance + CSCityTerrace_Tie) J++;
		// A single point left over goes with this run.
		if (End - J == 1) J = End;
		Fit.Starts.Add(I);
		I = J;
	}
	// A loop is three edges at least: one as small as a cell or two comes back as a square.
	if (Fit.bClosed && Fit.Starts.Num() < 3)
	{
		const int32 N = Fit.Q.Num();
		Fit.Starts.Reset();
		for (int32 S = 0; S < 4; S++) Fit.Starts.Add(Start + S * N / 4);
	}
}

// Each place one run gives way to the next moved a few points either way to where the two fit their lines best: the greedy
// split leaves a corner's first point or two on the wrong side.
void CSCityTerrace_Refine(FTerraceFit& Fit)
{
	const int32 K = Fit.Starts.Num();
	if (K < 2) return;
	for (int32 Pass = 0; Pass < 8; Pass++)
	{
		bool bMoved = false;
		for (int32 B = Fit.bClosed ? 0 : 1; B < K; B++)
		{
			const int32 BeforeStart = B == 0 ? Fit.Starts[K - 1] - Fit.Q.Num() : Fit.Starts[B - 1];
			const int32 AfterEnd = Fit.RunEnd(B);
			const int32 Here = Fit.Starts[B];
			double Best = CSCityTerrace_FitRun(Fit, BeforeStart, Here).Squares + CSCityTerrace_FitRun(Fit, Here, AfterEnd).Squares;
			int32 BestAt = Here;
			for (int32 D = -3; D <= 3; D++)
			{
				const int32 At = Here + D;
				if (D == 0 || At - BeforeStart < 2 || AfterEnd - At < 2) continue;
				const double Cost = CSCityTerrace_FitRun(Fit, BeforeStart, At).Squares + CSCityTerrace_FitRun(Fit, At, AfterEnd).Squares;
				if (Cost >= Best - 1e-9) continue;
				Best = Cost;
				BestAt = At;
			}
			if (BestAt == Here) continue;
			Fit.Starts[B] = BestAt;
			bMoved = true;
		}
		if (!bMoved) break;
	}
}

void CSCityTerrace_FitLines(FTerraceFit& Fit)
{
	Fit.Lines.Reset();
	for (int32 S = 0; S < Fit.Starts.Num(); S++) Fit.Lines.Add(CSCityTerrace_FitRun(Fit, Fit.Starts[S], Fit.RunEnd(S)).Line);
}

// Where run S starts, between its first point and the one before.
FVector2D CSCityTerrace_SplitPoint(const FTerraceFit& Fit, int32 S)
{
	return 0.5 * (Fit.At(Fit.Starts[S] - 1) + Fit.At(Fit.Starts[S]));
}

// ---------------------------------------------------------------------------------------------------------------------
// Sharp corners cut square (CSCityTerrace.h), in cells.
// ---------------------------------------------------------------------------------------------------------------------

// The angle between two directions (degrees, 0 .. 180).
double CSCityTerrace_Between(const FVector2D& U, const FVector2D& W)
{
	return FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(U.Dot(W), -1.0, 1.0)));
}

// Short edges up to this long in all (cells), between two long sides and turning all one way, are a spike's blunt point
// (CSCityTerrace.h).
constexpr double CSCityTerrace_BluntPoint = 3.0;

// Where the blunt point ending at corner K of a stretch starts: the first corner from which short edges (BluntPoint in all) lead to
// K, with a long side before it and after K. K where there is none. Round a loop it may run on past the start (bRound); else not
// past FirstCorner.
int32 CSCityTerrace_BluntFrom(const TArray<FVector2D>& P, int32 K, int32 FirstCorner, bool bRound)
{
	const int32 N = P.Num();
	if (FVector2D::Distance(P[K], P[(K + 1) % N]) < CSCityTerrace_BluntPoint) return K;
	double Short = 0.0;
	int32 J = K;
	for (int32 Steps = 0; Steps < N; Steps++)
	{
		const int32 Prev = (J + N - 1) % N;
		const double Edge = FVector2D::Distance(P[Prev], P[J]);
		if (Edge >= CSCityTerrace_BluntPoint) return J;
		Short += Edge;
		if (Short > CSCityTerrace_BluntPoint || (!bRound && J <= FirstCorner)) return K;
		J = Prev;
	}
	return K;
}

// The corner a stretch makes from J round to K (K itself, or a blunt point; BluntFrom): the angle between its sides, whether it turns
// left (the angle under 180 then on its left), and where its sides meet. False where it is no corner: a side of no length, a straight
// line, its turns not all one way, or a blunt point's sides not meeting past it.
bool CSCityTerrace_CornerFrom(const TArray<FVector2D>& P, int32 J, int32 K, double& OutDegrees, bool& bOutLeft, FVector2D& OutApex)
{
	const int32 N = P.Num();
	const FVector2D ToBefore = P[(J + N - 1) % N] - P[J];
	const FVector2D ToAfter = P[(K + 1) % N] - P[K];
	if (ToBefore.SizeSquared() < 1e-12 || ToAfter.SizeSquared() < 1e-12) return false;
	const FVector2D UBefore = ToBefore / ToBefore.Size();
	const FVector2D UAfter = ToAfter / ToAfter.Size();
	double Turn = 0.0;
	for (int32 V = J, Steps = 0; Steps < N; V = (V + 1) % N, Steps++)
	{
		const double Here = CSCityTerrace_Cross(P[V] - P[(V + N - 1) % N], P[(V + 1) % N] - P[V]);
		if (Here * Turn < 0.0) return false;
		if (Here != 0.0) Turn = Here;
		if (V == K) break;
	}
	if (Turn == 0.0) return false;
	OutDegrees = CSCityTerrace_Between(UBefore, UAfter);
	bOutLeft = Turn > 0.0;
	OutApex = P[J];
	if (J == K) return true;
	return CSCityTerrace_Intersect(FTerraceLine{ P[J], UBefore }, FTerraceLine{ P[K], UAfter }, OutApex) && (OutApex - P[J]).Dot(UBefore) <= 1e-6 && (OutApex - P[K]).Dot(UAfter) <= 1e-6;
}

// One end of an open stretch, where it meets others: which stretch and which end, the way it leaves the point and how far to its next
// point, and the levels counterclockwise and clockwise of it there.
struct FTerraceEnd
{
	int32 Chain = 0;
	bool bStart = true;
	FVector2D Dir = FVector2D::UnitX();
	double Length = 0.0;
	double Angle = 0.0;
	int16 Ccw = TerraceNone;
	int16 Cw = TerraceNone;
};

// A stretch's end as it is now. False with no length to it.
bool CSCityTerrace_EndOf(const TArray<FTerraceChain>& Chains, int32 C, bool bStart, FTerraceEnd& Out)
{
	const FTerraceChain& Chain = Chains[C];
	const int32 N = Chain.Points.Num();
	if (Chain.bClosed || N < 2) return false;
	const FVector2D Along = bStart ? Chain.Points[1] - Chain.Points[0] : Chain.Points[N - 2] - Chain.Points[N - 1];
	Out.Length = Along.Size();
	if (Out.Length < 1e-9) return false;
	Out.Chain = C;
	Out.bStart = bStart;
	Out.Dir = Along / Out.Length;
	Out.Angle = FMath::Atan2(Out.Dir.Y, Out.Dir.X);
	// Leaving the point along it: a stretch that starts there has its left counterclockwise, one that ends there its right.
	Out.Ccw = bStart ? Chain.Left : Chain.Right;
	Out.Cw = bStart ? Chain.Right : Chain.Left;
	return true;
}

// The open stretches' ends by the point they end at, each point's counterclockwise.
TMap<FVector2D, TArray<FTerraceEnd>> CSCityTerrace_Ends(const TArray<FTerraceChain>& Chains)
{
	TMap<FVector2D, TArray<FTerraceEnd>> Out;
	for (int32 C = 0; C < Chains.Num(); C++)
	{
		for (const bool bStart : { true, false })
		{
			FTerraceEnd End;
			if (CSCityTerrace_EndOf(Chains, C, bStart, End)) Out.FindOrAdd(bStart ? Chains[C].Points[0] : Chains[C].Points.Last()).Add(End);
		}
	}
	for (TPair<FVector2D, TArray<FTerraceEnd>>& Pair : Out) Pair.Value.Sort([](const FTerraceEnd& A, const FTerraceEnd& B) { return A.Angle < B.Angle; });
	return Out;
}

// The angle counterclockwise from one end round to the next (degrees, over 0, up to 360).
double CSCityTerrace_Sector(const FTerraceEnd& From, const FTerraceEnd& To)
{
	double Degrees = FMath::RadiansToDegrees(To.Angle - From.Angle);
	while (Degrees <= 1e-9) Degrees += 360.0;
	while (Degrees > 360.0) Degrees -= 360.0;
	return Degrees;
}

// Whether P is in the triangle A B C or on a side of it (either way round).
bool CSCityTerrace_InTriangle(const FVector2D& P, const FVector2D& A, const FVector2D& B, const FVector2D& C)
{
	const double D1 = CSCityTerrace_Cross(B - A, P - A);
	const double D2 = CSCityTerrace_Cross(C - B, P - B);
	const double D3 = CSCityTerrace_Cross(A - C, P - C);
	return !((D1 < 0.0 || D2 < 0.0 || D3 < 0.0) && (D1 > 0.0 || D2 > 0.0 || D3 > 0.0));
}

// Whether two segments cross, not just touch.
bool CSCityTerrace_Crosses(const FVector2D& P, const FVector2D& Q, const FVector2D& A, const FVector2D& B)
{
	const double D1 = CSCityTerrace_Cross(Q - P, A - P);
	const double D2 = CSCityTerrace_Cross(Q - P, B - P);
	const double D3 = CSCityTerrace_Cross(B - A, P - A);
	const double D4 = CSCityTerrace_Cross(B - A, Q - A);
	return D1 * D2 < 0.0 && D3 * D4 < 0.0;
}

double CSCityTerrace_ToSegment(const FVector2D& P, const FVector2D& A, const FVector2D& B)
{
	const FVector2D D = B - A;
	const double T = FMath::Clamp((P - A).Dot(D) / FMath::Max(D.SizeSquared(), 1e-12), 0.0, 1.0);
	return FVector2D::Distance(P, A + D * T);
}

// Each corner of the outlines sharper than Degrees on either side: where it is (the corner, a blunt point's last corner, or the point
// stretches meet at) and how sharp.
void CSCityTerrace_ForEachSharp(const TArray<FTerraceChain>& Chains, double Degrees, TFunctionRef<void(const FVector2D&, double)> Visit)
{
	for (const FTerraceChain& Chain : Chains)
	{
		const TArray<FVector2D>& P = Chain.Points;
		const int32 N = P.Num();
		if (N < 3) continue;
		const int32 FirstCorner = Chain.bClosed ? 0 : 1;
		const int32 LastCorner = Chain.bClosed ? N - 1 : N - 2;
		// Blunt points first, each one corner; then the corners not in one.
		TArray<bool> InPoint;
		InPoint.Init(false, N);
		double Angle = 180.0;
		bool bLeft = false;
		FVector2D Apex;
		for (int32 K = FirstCorner; K <= LastCorner; K++)
		{
			const int32 J = CSCityTerrace_BluntFrom(P, K, FirstCorner, Chain.bClosed);
			if (J == K || !CSCityTerrace_CornerFrom(P, J, K, Angle, bLeft, Apex) || Angle >= Degrees) continue;
			Visit(P[K], Angle);
			for (int32 V = J, Steps = 0; Steps < N; V = (V + 1) % N, Steps++)
			{
				InPoint[V] = true;
				if (V == K) break;
			}
		}
		for (int32 K = FirstCorner; K <= LastCorner; K++) if (!InPoint[K] && CSCityTerrace_CornerFrom(P, K, K, Angle, bLeft, Apex) && Angle < Degrees) Visit(P[K], Angle);
	}
	for (const TPair<FVector2D, TArray<FTerraceEnd>>& Pair : CSCityTerrace_Ends(Chains))
	{
		const TArray<FTerraceEnd>& Ends = Pair.Value;
		if (Ends.Num() < 2) continue;
		for (int32 K = 0; K < Ends.Num(); K++)
		{
			const double Sector = CSCityTerrace_Sector(Ends[K], Ends[(K + 1) % Ends.Num()]);
			if (Sector < Degrees) Visit(Pair.Key, Sector);
		}
	}
}

// Cuts the outlines' sharp corners square and moves the cells under what it cuts off (CSCityTerrace.h). In cells.
struct FTerraceSquarer
{
	// What a cut leaves of a side it stops short of, at the most: the corner at the side's far end needs room for its own cut.
	static constexpr double MinPiece = 1.0;
	// How far past an edge the cells' staircase may reach (the fit's tolerance and half a cell): cells of a spike there that a cut leaves
	// with no edge near enough to decide for them are moved as well.
	static constexpr double Reach = 1.5;
	// A spike narrower than this is not one but an edge going back on itself.
	static constexpr double LeastDegrees = 0.5;
	// A loop less than this across, round a cell or two, is a speck the fill left: its fit collapses to a point with sharp corners.
	static constexpr double Speck = 1.5;

	TArray<FTerraceChain>& Chains;
	TFunctionRef<int16(int32, int32)> CellAt;
	const FTerraceVectorSettings& Settings;
	FTerraceMoved& Moved;
	// Each stretch's bounds, or more.
	TArray<FBox2D> Boxes;
	// Why a sharp corner was last left (Settings.OnLeftSharp), by where it is; and why Cut last found nowhere.
	TMap<FVector2D, const TCHAR*> Why;
	mutable const TCHAR* CutWhy = TEXT("");
	// A tile's (CSCityTerraceTiles.h; all unset for the whole map): what lies past it, only ever in the way (Clear); the points where stretches
	// meet that stay as they are (no cut there, KeepJunction; no joining there, KeepMerge); and loops broken at one point (both ends at it)
	// dropped as specks too.
	const TArray<FTerraceChain>* Obstacles = nullptr;
	TArray<FBox2D> ObstacleBoxes;
	TFunction<bool(const FVector2D&)> KeepJunction;
	TFunction<bool(const FVector2D&)> KeepMerge;
	bool bPinnedLoops = false;

	// A side of a spike from its apex: which way it goes, how far the spike's point reaches along it (D) and how much further it goes (L),
	// its far end, and whether the corner there may be taken into a cut, the cut then ending at it: where it is a corner of a stretch, not
	// where stretches meet. A cut stops short of a far end it may not take, leaving the corner there room for its own (half the side at
	// the most).
	struct FSide
	{
		FVector2D Dir = FVector2D::UnitX();
		double D = 0.0;
		double L = 0.0;
		FVector2D End = FVector2D::ZeroVector;
		bool bTakeEnd = false;

		double Most() const { return D + L - (bTakeEnd ? 0.0 : FMath::Min(MinPiece, 0.5 * L)); }
	};

	FTerraceSquarer(TArray<FTerraceChain>& InChains, TFunctionRef<int16(int32, int32)> InCellAt, const FTerraceVectorSettings& InSettings, FTerraceMoved& InMoved)
		: Chains(InChains), CellAt(InCellAt), Settings(InSettings), Moved(InMoved)
	{
	}

	int16 Level(int32 X, int32 Y) const
	{
		const int16* Found = Moved.Find(FIntPoint(X, Y));
		return Found ? *Found : CellAt(X, Y);
	}

	void Bound()
	{
		Boxes.Reset();
		for (const FTerraceChain& Chain : Chains) Boxes.Add(Chain.Points.Num() > 0 ? FBox2D(Chain.Points) : FBox2D(ForceInit));
		if (!Obstacles || ObstacleBoxes.Num() == Obstacles->Num()) return;
		ObstacleBoxes.Reset();
		for (const FTerraceChain& Chain : *Obstacles) ObstacleBoxes.Add(Chain.Points.Num() > 0 ? FBox2D(Chain.Points) : FBox2D(ForceInit));
	}

	// Whether no edge but the corner's own (Own: stretch, edge) comes into the triangle A B C. Edges from A, the corner, leave it the other way;
	// so do those from B or C where the cut ends at a corner it takes.
	bool Clear(const FVector2D& A, const FVector2D& B, const FVector2D& C, TFunctionRef<bool(int32, int32)> Own) const
	{
		FBox2D Box(ForceInit);
		Box += A;
		Box += B;
		Box += C;
		for (int32 K = 0; K < Chains.Num(); K++)
		{
			if (!Boxes[K].bIsValid || !Boxes[K].Intersect(Box)) continue;
			const TArray<FVector2D>& Points = Chains[K].Points;
			const int32 Edges = Chains[K].bClosed ? Points.Num() : Points.Num() - 1;
			for (int32 E = 0; E < Edges; E++)
			{
				const FVector2D& From = Points[E];
				const FVector2D& To = Points[(E + 1) % Points.Num()];
				if (Own(K, E) || From == A || To == A || From == B || To == B || From == C || To == C) continue;
				if (CSCityTerrace_InTriangle(From, A, B, C) || CSCityTerrace_InTriangle(To, A, B, C)) return false;
				if (CSCityTerrace_Crosses(From, To, A, B) || CSCityTerrace_Crosses(From, To, B, C) || CSCityTerrace_Crosses(From, To, C, A)) return false;
			}
		}
		if (!Obstacles) return true;
		for (int32 K = 0; K < Obstacles->Num(); K++)
		{
			if (!ObstacleBoxes[K].bIsValid || !ObstacleBoxes[K].Intersect(Box)) continue;
			const TArray<FVector2D>& Points = (*Obstacles)[K].Points;
			for (int32 E = 0; E + 1 < Points.Num(); E++)
			{
				const FVector2D& From = Points[E];
				const FVector2D& To = Points[E + 1];
				if (From == A || To == A || From == B || To == B || From == C || To == C) continue;
				if (CSCityTerrace_InTriangle(From, A, B, C) || CSCityTerrace_InTriangle(To, A, B, C)) return false;
				if (CSCityTerrace_Crosses(From, To, A, B) || CSCityTerrace_Crosses(From, To, B, C) || CSCityTerrace_Crosses(From, To, C, A)) return false;
			}
		}
		return true;
	}

	// Where a spike at Apex is cut: square to its side Base, Degrees from its Other side; SquareWidth across, but past what its point
	// reaches along each, no further than they let it (FSide::Most) or than MaxSquareCut, and short of any other edge. bOutTookBase / Other:
	// the cut ends at that side's far end, which it takes. False: nowhere.
	bool Cut(const FVector2D& Apex, const FSide& Base, const FSide& Other, double Degrees, TFunctionRef<bool(int32, int32)> Own, FVector2D& OutBase, FVector2D& OutOther, bool& bOutTookBase, bool& bOutTookOther) const
	{
		const double Radians = FMath::DegreesToRadians(Degrees);
		const double Cos = FMath::Cos(Radians);
		const double Least = FMath::Max(Base.D, Other.D * Cos);
		const double Most = FMath::Min3(Base.Most(), Other.Most() * Cos, Settings.MaxSquareCut);
		CutWhy = Most < Base.Most() && Most < Other.Most() * Cos ? TEXT("its point past MaxSquareCut") : TEXT("its sides too short past its point");
		if (Most < Least || Most <= 1e-3) return false;
		CutWhy = TEXT("another outline in the way");
		double Along = FMath::Clamp(Settings.SquareWidth * Cos / FMath::Sin(Radians), FMath::Max(Least, 1e-3), Most);
		for (int32 Try = 0; Try < 6; Try++)
		{
			bOutTookBase = Base.bTakeEnd && Along >= Base.D + Base.L - 1e-6;
			bOutTookOther = Other.bTakeEnd && Along / Cos >= Other.D + Other.L - 1e-6;
			OutBase = bOutTookBase ? Base.End : Apex + Base.Dir * Along;
			OutOther = bOutTookOther ? Other.End : Apex + Other.Dir * (Along / Cos);
			if (Clear(Apex, OutBase, OutOther, Own)) return true;
			const double Nearer = FMath::Max(Least, Along * 0.5);
			if (Nearer >= Along - 1e-6 || Nearer <= 1e-3) return false;
			Along = Nearer;
		}
		return false;
	}

	// The cells under a piece cut off a spike (its point Apex, the cut from F1 to F2): those of the spike's level go to Tip; those its
	// staircase reached past one of its sides with go to the level beyond that side (Beyond1 past Apex-F1, Beyond2 past Apex-F2).
	void Move(const FVector2D& Apex, const FVector2D& F1, int16 Beyond1, const FVector2D& F2, int16 Beyond2, int16 Spike, int16 Tip)
	{
		FBox2D Box(ForceInit);
		Box += Apex;
		Box += F1;
		Box += F2;
		Box = Box.ExpandBy(Reach);
		// Across the cut towards the point: what lies on the spike's side of it stays.
		FVector2D Towards(F1.Y - F2.Y, F2.X - F1.X);
		if (Towards.Dot(Apex - F1) < 0.0) Towards = -Towards;
		for (int32 Y = FMath::FloorToInt32(Box.Min.Y); Y <= FMath::FloorToInt32(Box.Max.Y); Y++)
		{
			for (int32 X = FMath::FloorToInt32(Box.Min.X); X <= FMath::FloorToInt32(Box.Max.X); X++)
			{
				const FVector2D Centre(X + 0.5, Y + 0.5);
				if (Towards.Dot(Centre - F1) < 0.0 || Level(X, Y) != Spike) continue;
				if (CSCityTerrace_InTriangle(Centre, Apex, F1, F2))
				{
					Moved.Add(FIntPoint(X, Y), Tip);
					continue;
				}
				const double To1 = CSCityTerrace_ToSegment(Centre, Apex, F1);
				const double To2 = CSCityTerrace_ToSegment(Centre, Apex, F2);
				if (FMath::Min(To1, To2) <= Reach) Moved.Add(FIntPoint(X, Y), To1 <= To2 ? Beyond1 : Beyond2);
			}
		}
	}

	// Specks taken away: each loop under Speck across goes, and the cells it went round to the level round it.
	void DropSpecks()
	{
		for (FTerraceChain& Chain : Chains)
		{
			const bool bPinned = bPinnedLoops && !Chain.bClosed && Chain.Points.Num() > 2 && Chain.Points[0] == Chain.Points.Last();
			if ((!Chain.bClosed && !bPinned) || Chain.Points.Num() == 0) continue;
			const FBox2D Box(Chain.Points);
			if (Box.GetSize().GetMax() >= Speck) continue;
			// What it goes round as painted (another speck beside it may have moved that cell already).
			const FVector2D Centre = Box.GetCenter();
			const int16 Inside = CellAt(FMath::FloorToInt32(Centre.X), FMath::FloorToInt32(Centre.Y));
			if (Inside != Chain.Left && Inside != Chain.Right) continue;
			const int16 Outside = Inside == Chain.Left ? Chain.Right : Chain.Left;
			const FIntPoint From(FMath::FloorToInt32(Box.Min.X - 1.0), FMath::FloorToInt32(Box.Min.Y - 1.0));
			const FIntPoint To(FMath::FloorToInt32(Box.Max.X + 1.0), FMath::FloorToInt32(Box.Max.Y + 1.0));
			for (int32 Y = From.Y; Y <= To.Y; Y++) for (int32 X = From.X; X <= To.X; X++) if (Level(X, Y) == Inside) Moved.Add(FIntPoint(X, Y), Outside);
			Chain.Points.Reset();
		}
	}

	// A loop whose last edge is short started again after its longest, so that no blunt point runs on past its end.
	void StartAfterLongEdge(int32 C)
	{
		TArray<FVector2D>& P = Chains[C].Points;
		const int32 N = P.Num();
		if (N < 3 || FVector2D::Distance(P[N - 1], P[0]) >= CSCityTerrace_BluntPoint) return;
		int32 Longest = 0;
		for (int32 E = 1; E < N; E++) if (FVector2D::DistSquared(P[E], P[(E + 1) % N]) > FVector2D::DistSquared(P[Longest], P[(Longest + 1) % N])) Longest = E;
		TArray<FVector2D> Turned;
		Turned.Reserve(N);
		for (int32 I = 0; I < N; I++) Turned.Add(P[(Longest + 1 + I) % N]);
		P = MoveTemp(Turned);
	}

	// A stretch's corner cut square if it is sharp: the corner K, or a blunt point from J to K (BluntFrom), where its long sides would
	// meet. The spike is of the level on the side it turns to; the other takes the piece cut off.
	bool SquareCorner(int32 C, int32 J, int32 K, FVector2D* OutBefore = nullptr, FVector2D* OutAfter = nullptr)
	{
		FTerraceChain& Chain = Chains[C];
		const TArray<FVector2D>& P = Chain.Points;
		const int32 N = P.Num();
		double Degrees = 180.0;
		bool bLeft = false;
		FVector2D Apex;
		if (!CSCityTerrace_CornerFrom(P, J, K, Degrees, bLeft, Apex) || Degrees >= Settings.SharpDegrees) return false;
		if (Degrees < LeastDegrees)
		{
			Why.Add(P[K], TEXT("an edge going back on itself"));
			return false;
		}
		const int32 Before = (J + N - 1) % N;
		const int32 After = (K + 1) % N;
		const int16 Spike = bLeft ? Chain.Left : Chain.Right;
		const int16 Tip = bLeft ? Chain.Right : Chain.Left;
		// Its sides, from the apex; a far end may be taken where it is a corner of the stretch, not its end.
		FSide SBefore;
		SBefore.D = FVector2D::Distance(Apex, P[J]);
		SBefore.L = FVector2D::Distance(P[J], P[Before]);
		SBefore.Dir = (P[Before] - P[J]) / SBefore.L;
		SBefore.End = P[Before];
		SBefore.bTakeEnd = Chain.bClosed || Before > 0;
		FSide SAfter;
		SAfter.D = FVector2D::Distance(Apex, P[K]);
		SAfter.L = FVector2D::Distance(P[K], P[After]);
		SAfter.Dir = (P[After] - P[K]) / SAfter.L;
		SAfter.End = P[After];
		SAfter.bTakeEnd = Chain.bClosed || After < N - 1;
		// Square to the longer side, else to the shorter. Its own edges: from the side before to the side after.
		bool bBaseBefore = SBefore.L >= SAfter.L;
		const int32 Span = (K - Before + N) % N;
		auto Own = [C, Before, Span, N](int32 Other, int32 E) { return Other == C && (E - Before + N) % N <= Span; };
		FVector2D OnBase, OnOther;
		bool bTookBase = false;
		bool bTookOther = false;
		bool bCut = Cut(Apex, bBaseBefore ? SBefore : SAfter, bBaseBefore ? SAfter : SBefore, Degrees, Own, OnBase, OnOther, bTookBase, bTookOther);
		if (!bCut)
		{
			bBaseBefore = !bBaseBefore;
			bCut = Cut(Apex, bBaseBefore ? SBefore : SAfter, bBaseBefore ? SAfter : SBefore, Degrees, Own, OnBase, OnOther, bTookBase, bTookOther);
		}
		if (!bCut)
		{
			Why.Add(P[K], CutWhy);
			return false;
		}
		const FVector2D OnBefore = bBaseBefore ? OnBase : OnOther;
		const FVector2D OnAfter = bBaseBefore ? OnOther : OnBase;
		const bool bTookBefore = bBaseBefore ? bTookBase : bTookOther;
		const bool bTookAfter = bBaseBefore ? bTookOther : bTookBase;
		// A loop keeps three corners, a stretch its two ends.
		if (N - (K - J + 1) + (bTookBefore ? 0 : 1) + (bTookAfter ? 0 : 1) < (Chain.bClosed ? 3 : 2))
		{
			Why.Add(P[K], TEXT("cutting it would leave too little of its outline"));
			return false;
		}
		Move(Apex, OnBefore, Tip, OnAfter, Tip, Spike, Tip);
		Chain.Points.RemoveAt(J, K - J + 1);
		if (!bTookAfter) Chain.Points.Insert(OnAfter, J);
		if (!bTookBefore) Chain.Points.Insert(OnBefore, J);
		if (OutBefore) *OutBefore = OnBefore;
		if (OutAfter) *OutAfter = OnAfter;
		return true;
	}

	// Where stretches end at J: of the sharp angles between two of them, the sharpest that can be cut square. The piece cut off goes to the
	// level beyond the side it is not square to, which then meets the level beyond the other along what is left of that side between J and
	// the cut.
	bool SquareJunction(const FVector2D& J, const TArray<FTerraceEnd>& Known)
	{
		// The ends as they are now: squaring elsewhere may have shortened them.
		TArray<FTerraceEnd, TInlineAllocator<6>> Ends;
		for (const FTerraceEnd& End : Known)
		{
			const TArray<FVector2D>& Points = Chains[End.Chain].Points;
			FTerraceEnd Now;
			if (Points.Num() < 2 || (End.bStart ? Points[0] : Points.Last()) != J || !CSCityTerrace_EndOf(Chains, End.Chain, End.bStart, Now)) return false;
			Ends.Add(Now);
		}
		const int32 Count = Ends.Num();
		if (Count < 2) return false;
		TArray<TPair<double, int32>, TInlineAllocator<6>> Sharp;
		for (int32 K = 0; K < Count; K++)
		{
			const FTerraceEnd& Next = Ends[(K + 1) % Count];
			const double Sector = CSCityTerrace_Sector(Ends[K], Next);
			if (Sector >= Settings.SharpDegrees) continue;
			// The same level between them seen from each: else it is no one level's corner.
			if (Sector < LeastDegrees || Ends[K].Ccw != Next.Cw)
			{
				Why.Add(J, Sector < LeastDegrees ? TEXT("two stretches leaving the same way") : TEXT("no one level between the two stretches"));
				continue;
			}
			Sharp.Emplace(Sector, K);
		}
		Sharp.Sort([](const TPair<double, int32>& A, const TPair<double, int32>& B) { return A.Key < B.Key; });
		for (const TPair<double, int32>& Pair : Sharp) if (SquareSector(J, Ends[Pair.Value], Ends[(Pair.Value + 1) % Count], Pair.Key)) return true;
		return false;
	}

	// The angle at J from the end First counterclockwise round to Second (Degrees, sharp) cut square, if it can be.
	bool SquareSector(const FVector2D& J, const FTerraceEnd First, const FTerraceEnd Second, double Degrees)
	{
		const int16 Spike = First.Ccw;
		// Square to the longer side, unless only the level beyond the other is painted: the piece goes to that one.
		bool bBaseFirst = First.Length >= Second.Length;
		if ((First.Cw == TerraceNone) != (Second.Ccw == TerraceNone)) bBaseFirst = Second.Ccw != TerraceNone;
		const FTerraceEnd& Base = bBaseFirst ? First : Second;
		const FTerraceEnd& Other = bBaseFirst ? Second : First;
		const int16 BeyondBase = bBaseFirst ? First.Cw : Second.Ccw;
		const int16 Tip = bBaseFirst ? Second.Ccw : First.Cw;
		const int32 BaseEdge = Base.bStart ? 0 : Chains[Base.Chain].Points.Num() - 2;
		const int32 OtherEdge = Other.bStart ? 0 : Chains[Other.Chain].Points.Num() - 2;
		auto Own = [&Base, &Other, BaseEdge, OtherEdge](int32 K, int32 E) { return (K == Base.Chain && E == BaseEdge) || (K == Other.Chain && E == OtherEdge); };
		// The two ends' first edges as the spike's sides. Their far corners are not taken: the point where the stretches meet would move onto
		// a corner, where the side going on turns, and the angles there would no longer be the cut's right ones.
		auto SideOf = [this](const FTerraceEnd& End)
		{
			const TArray<FVector2D>& Points = Chains[End.Chain].Points;
			FSide Side;
			Side.Dir = End.Dir;
			Side.L = End.Length;
			Side.End = End.bStart ? Points[1] : Points[Points.Num() - 2];
			return Side;
		};
		FVector2D OnBase, OnOther;
		bool bTookBase = false;
		bool bTookOther = false;
		if (!Cut(J, SideOf(Base), SideOf(Other), Degrees, Own, OnBase, OnOther, bTookBase, bTookOther))
		{
			Why.Add(J, CutWhy);
			return false;
		}
		Move(J, OnBase, BeyondBase, OnOther, Tip, Spike, Tip);
		// The base now starts at the cut, or at the corner the cut took; the other side goes along the cut first.
		{
			TArray<FVector2D>& Points = Chains[Base.Chain].Points;
			if (!bTookBase) (Base.bStart ? Points[0] : Points.Last()) = OnBase;
			else if (Base.bStart) Points.RemoveAt(0);
			else Points.Pop();
		}
		{
			TArray<FVector2D>& Points = Chains[Other.Chain].Points;
			if (Other.bStart)
			{
				Points[0] = bTookOther ? OnBase : OnOther;
				if (!bTookOther) Points.Insert(OnBase, 0);
			}
			else
			{
				Points.Last() = bTookOther ? OnBase : OnOther;
				if (!bTookOther) Points.Add(OnBase);
			}
			Boxes[Other.Chain] += OnBase;
		}
		// What is left of the base's side, from J to the cut, now parts the level beyond it from the piece: a stretch of its own.
		if (BeyondBase != Tip)
		{
			// Walking from J along the base, the piece lies counterclockwise of it when the base was the first.
			const int16 OnLeft = bBaseFirst ? Tip : BeyondBase;
			const int16 OnRight = bBaseFirst ? BeyondBase : Tip;
			FTerraceChain Between;
			Between.Loop = Chains[Base.Chain].Loop;
			Between.Points = OnLeft > OnRight ? TArray<FVector2D>({ J, OnBase }) : TArray<FVector2D>({ OnBase, J });
			Between.Left = FMath::Max(OnLeft, OnRight);
			Between.Right = FMath::Min(OnLeft, OnRight);
			Boxes.Add(FBox2D(Between.Points));
			Chains.Add(MoveTemp(Between));
		}
		return true;
	}

	// Where only two stretches end, parting the same two levels, the one goes on as the other; a stretch whose own two ends meet so, a loop.
	void Merge()
	{
		for (bool bMerged = true; bMerged;)
		{
			bMerged = false;
			for (const TPair<FVector2D, TArray<FTerraceEnd>>& Pair : CSCityTerrace_Ends(Chains))
			{
				const TArray<FTerraceEnd>& Ends = Pair.Value;
				if (Ends.Num() != 2 || Ends[0].bStart == Ends[1].bStart || (KeepMerge && KeepMerge(Pair.Key))) continue;
				const FTerraceEnd& In = Ends[0].bStart ? Ends[1] : Ends[0];
				const FTerraceEnd& Out = Ends[0].bStart ? Ends[0] : Ends[1];
				FTerraceChain& Into = Chains[In.Chain];
				if (In.Chain == Out.Chain)
				{
					if (Into.Points.Num() < 4) continue;
					Into.Points.Pop();
					Into.bClosed = true;
				}
				else
				{
					FTerraceChain& From = Chains[Out.Chain];
					if (Into.Left != From.Left || Into.Right != From.Right) continue;
					Into.Points.Append(From.Points.GetData() + 1, From.Points.Num() - 1);
					Boxes[In.Chain] += Boxes[Out.Chain];
					From.Points.Reset();
				}
				bMerged = true;
				break;
			}
		}
	}

	void Run()
	{
		if (Settings.SharpDegrees <= 0.0) return;
		DropSpecks();
		for (int32 Sweep = 0; Sweep < 32; Sweep++)
		{
			bool bAny = false;
			Bound();
			// Within each stretch, from its last corner back, so that squaring one moves none of those still to come; a blunt point at once.
			for (int32 C = 0; C < Chains.Num(); C++)
			{
				if (Chains[C].Points.Num() < 3) continue;
				if (Chains[C].bClosed) StartAfterLongEdge(C);
				const int32 N = Chains[C].Points.Num();
				const int32 FirstCorner = Chains[C].bClosed ? 0 : 1;
				for (int32 K = Chains[C].bClosed ? N - 1 : N - 2; K >= FirstCorner; K--)
				{
					const int32 J = CSCityTerrace_BluntFrom(Chains[C].Points, K, FirstCorner, false);
					if (J < K && SquareCorner(C, J, K))
					{
						bAny = true;
						K = J;
						continue;
					}
					bAny |= SquareCorner(C, K, K);
				}
			}
			// Where stretches meet: the sharpest at each point that can be cut.
			for (const TPair<FVector2D, TArray<FTerraceEnd>>& Pair : CSCityTerrace_Ends(Chains)) if (!KeepJunction || !KeepJunction(Pair.Key)) bAny |= SquareJunction(Pair.Key, Pair.Value);
			Merge();
			if (!bAny) break;
		}
		Chains.RemoveAll([](const FTerraceChain& Chain) { return Chain.Points.Num() == 0; });
		if (!Settings.OnLeftSharp) return;
		CSCityTerrace_ForEachSharp(Chains, Settings.SharpDegrees, [this](const FVector2D& At, double Degrees)
		{
			const TCHAR* const* Found = Why.Find(At);
			Settings.OnLeftSharp(At * TerraceCellCm, Degrees, Found ? *Found : TEXT("never tried"));
		});
	}
};
}

TArray<FTerraceChain> VectorizeTerraces(TFunctionRef<int16(int32, int32)> CellAt, const TArray<FIntPoint>& Cells, const FTerraceVectorSettings& Settings, FTerraceMoved* OutMoved)
{
	// 1. The sides where the level changes, each from the greater side only, the greater on its left. The cells row by row
	// whatever order they come in, so that what is far off, painted or not, changes nothing of an outline here: not where its
	// loop starts, not its place among the others.
	TArray<FIntPoint> Sorted = Cells;
	Sorted.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	TArray<FTerraceStep> Steps;
	for (const FIntPoint& C : Sorted)
	{
		const int16 V = CellAt(C.X, C.Y);
		if (V == TerraceNone) continue;
		auto Side = [&](int32 NX, int32 NY, const FIntPoint& From, const FIntPoint& To)
		{
			const int16 N = CellAt(NX, NY);
			if (N >= V) return;
			FTerraceStep& Step = Steps.AddDefaulted_GetRef();
			Step.From = From;
			Step.To = To;
			Step.Left = V;
			Step.Right = N;
		};
		Side(C.X + 1, C.Y, FIntPoint(C.X + 1, C.Y), FIntPoint(C.X + 1, C.Y + 1));
		Side(C.X - 1, C.Y, FIntPoint(C.X, C.Y + 1), FIntPoint(C.X, C.Y));
		Side(C.X, C.Y + 1, FIntPoint(C.X + 1, C.Y + 1), FIntPoint(C.X, C.Y + 1));
		Side(C.X, C.Y - 1, FIntPoint(C.X, C.Y), FIntPoint(C.X + 1, C.Y));
	}
	TMultiMap<FIntPoint, int32> Leaving;
	for (int32 I = 0; I < Steps.Num(); I++) Leaving.Add(Steps[I].From, I);

	// 2. Where three or more levels meet a stretch has to end: the corners whose sides do not all part the same two. (The
	// sides are taken from the greater level only, so at such a corner as many may arrive as leave in no balance at all.)
	auto PairOf = [](const FTerraceStep& Step) { return (uint32(uint16(Step.Left)) << 16) | uint32(uint16(Step.Right)); };
	TMap<FIntPoint, uint32> PairAt;
	TSet<FIntPoint> Junctions;
	for (const FTerraceStep& Step : Steps)
	{
		for (const FIntPoint& V : { Step.From, Step.To })
		{
			const uint32* Found = PairAt.Find(V);
			if (!Found) PairAt.Add(V, PairOf(Step));
			else if (*Found != PairOf(Step)) Junctions.Add(V);
		}
	}

	// 3. Stretches: from each of those corners along sides parting the same two levels until the next; what is left, loops.
	// Where a stretch could go on more than one way, the sharpest turn left, so that cells touching only at a corner stay apart.
	auto WayOn = [&](int32 Current, int32 Start) -> int32
	{
		const FTerraceStep& Here = Steps[Current];
		if (Junctions.Contains(Here.To)) return INDEX_NONE;
		const FIntPoint In = Here.To - Here.From;
		int32 Best = INDEX_NONE;
		int32 BestRank = MAX_int32;
		TArray<int32, TInlineAllocator<4>> Ways;
		Leaving.MultiFind(Here.To, Ways);
		for (const int32 Way : Ways)
		{
			const FTerraceStep& Next = Steps[Way];
			if ((Next.bUsed && Way != Start) || PairOf(Next) != PairOf(Here)) continue;
			const FIntPoint Out = Next.To - Next.From;
			const int32 Turn = In.X * Out.Y - In.Y * Out.X;
			const int32 Rank = Turn > 0 ? 0 : Turn == 0 ? 1 : 2;
			if (Rank >= BestRank) continue;
			BestRank = Rank;
			Best = Way;
		}
		return Best;
	};
	TArray<TArray<int32>> Stretches;
	TArray<bool> Closed;
	auto Trace = [&](int32 Start)
	{
		TArray<int32>& Stretch = Stretches.AddDefaulted_GetRef();
		int32 Current = Start;
		while (Stretch.Num() == 0 || (Current != INDEX_NONE && Current != Start))
		{
			Steps[Current].bUsed = true;
			Stretch.Add(Current);
			Current = WayOn(Current, Start);
		}
		Closed.Add(Current == Start);
	};
	for (int32 Start = 0; Start < Steps.Num(); Start++) if (!Steps[Start].bUsed && Junctions.Contains(Steps[Start].From)) Trace(Start);
	for (int32 Start = 0; Start < Steps.Num(); Start++) if (!Steps[Start].bUsed) Trace(Start);

	TArray<FTerraceChain> Chains;
	TArray<FTerraceFit> Fits;
	for (int32 L = 0; L < Stretches.Num(); L++)
	{
		const TArray<int32>& Stretch = Stretches[L];
		FTerraceChain& Chain = Chains.AddDefaulted_GetRef();
		Chain.Left = Steps[Stretch[0]].Left;
		Chain.Right = Steps[Stretch[0]].Right;
		Chain.bClosed = Closed[L];
		FTerraceFit& Fit = Fits.AddDefaulted_GetRef();
		Fit.bClosed = Closed[L];
		Fit.Chain = L;
		if (!Fit.bClosed) Fit.Q.Add(FVector2D(Steps[Stretch[0]].From));
		for (const int32 S : Stretch) Fit.Q.Add(0.5 * FVector2D(Steps[S].From + Steps[S].To));
		if (!Fit.bClosed) Fit.Q.Add(FVector2D(Steps[Stretch.Last()].To));
	}

	// Stretches meeting at a corner are one group, whose edges share their directions.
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
		TMap<FIntPoint, int32> ChainAt;
		for (int32 L = 0; L < Chains.Num(); L++)
		{
			if (Closed[L]) continue;
			for (const FIntPoint& V : { Steps[Stretches[L][0]].From, Steps[Stretches[L].Last()].To })
			{
				if (const int32* Other = ChainAt.Find(V)) Parent[Root(L)] = Root(*Other);
				else ChainAt.Add(V, L);
			}
		}
		for (int32 L = 0; L < Chains.Num(); L++) Chains[L].Loop = Root(L);
	}

	// 4. Each stretch split into straight runs, the places they meet moved to where they fit best. A loop starts where it
	// turns most, so that a straight side is seldom cut in two by where the loop happened to begin.
	for (FTerraceFit& Fit : Fits)
	{
		int32 Start = 0;
		if (Fit.bClosed)
		{
			const int32 N = Fit.Q.Num();
			double Sharpest = -1.0;
			const int32 Reach = FMath::Min(3, FMath::Max(N / 4, 1));
			for (int32 I = 0; I < N; I++)
			{
				const FVector2D In = (Fit.At(I) - Fit.At(I - Reach)).GetSafeNormal();
				const FVector2D Out = (Fit.At(I + Reach) - Fit.At(I)).GetSafeNormal();
				const double Turn = 1.0 - In.Dot(Out);
				if (Turn <= Sharpest + 1e-9) continue;
				Sharpest = Turn;
				Start = I;
			}
		}
		CSCityTerrace_Split(Fit, Start, Settings.Tolerance);
		CSCityTerrace_Refine(Fit);
		CSCityTerrace_FitLines(Fit);
	}

	// 5. Directions: onto the world's axes or the group's main direction, square or along, when close enough.
	TMap<int32, double> MainDirection;
	{
		TMap<int32, TArray<TPair<double, double>>> ByGroup;
		for (const FTerraceFit& Fit : Fits)
		{
			for (int32 S = 0; S < Fit.Lines.Num(); S++)
			{
				const double Length = FVector2D::Distance(Fit.At(Fit.Starts[S]), Fit.At(Fit.RunEnd(S) - 1));
				ByGroup.FindOrAdd(Chains[Fit.Chain].Loop).Add(TPair<double, double>(CSCityTerrace_AngleOf(Fit.Lines[S].Dir), Length));
			}
		}
		for (const TPair<int32, TArray<TPair<double, double>>>& Pair : ByGroup) MainDirection.Add(Pair.Key, CSCityTerrace_MainDirection(Pair.Value));
	}
	auto Snap = [&](FTerraceLine& Line, int32 Group)
	{
		const double Angle = CSCityTerrace_AngleOf(Line.Dir);
		const double Main = MainDirection.FindRef(Group);
		double Best = Settings.SnapDegrees;
		double Target = -1.0;
		for (const double Candidate : { 0.0, 90.0, Main, Main + 90.0 })
		{
			const double Off = CSCityTerrace_AngleBetween(Angle, Candidate, 180.0);
			if (Off > Best) continue;
			Best = Off;
			Target = Candidate;
		}
		if (Target < 0.0) return;
		const double Radians = FMath::DegreesToRadians(Target);
		FVector2D Dir(FMath::Cos(Radians), FMath::Sin(Radians));
		if (Dir.Dot(Line.Dir) < 0.0) Dir = -Dir;
		Line.Dir = Dir;
	};
	for (FTerraceFit& Fit : Fits) for (FTerraceLine& Line : Fit.Lines) Snap(Line, Chains[Fit.Chain].Loop);

	// 6. Neighbours nearly the same direction whose points fit one line within the tolerance become one; round a loop, its
	// last and first too. A loop keeps three.
	for (FTerraceFit& Fit : Fits)
	{
		const int32 Group = Chains[Fit.Chain].Loop;
		bool bMerged = true;
		while (bMerged)
		{
			bMerged = false;
			const int32 K = Fit.Lines.Num();
			if (K < (Fit.bClosed ? 4 : 2)) break;
			for (int32 S = 0; S < (Fit.bClosed ? K : K - 1) && !bMerged; S++)
			{
				const int32 Next = (S + 1) % K;
				if (CSCityTerrace_AngleBetween(CSCityTerrace_AngleOf(Fit.Lines[S].Dir), CSCityTerrace_AngleOf(Fit.Lines[Next].Dir), 180.0) > Settings.MergeDegrees) continue;
				const int32 From = Fit.Starts[S];
				const int32 To = Next == 0 ? Fit.RunEnd(0) + Fit.Q.Num() : Fit.RunEnd(Next);
				FTerraceRun Joined = CSCityTerrace_FitRun(Fit, From, To);
				if (Joined.Worst > Settings.Tolerance + CSCityTerrace_Tie) continue;
				Snap(Joined.Line, Group);
				if (Next == 0)
				{
					// The last run goes on round into the first: the first now starts where the last did.
					Fit.Starts[0] = From - Fit.Q.Num();
					Fit.Lines[0] = Joined.Line;
					Fit.Starts.RemoveAt(S);
					Fit.Lines.RemoveAt(S);
				}
				else
				{
					Fit.Lines[S] = Joined.Line;
					Fit.Starts.RemoveAt(Next);
					Fit.Lines.RemoveAt(Next);
				}
				bMerged = true;
			}
		}
	}

	// 7. Corners where neighbouring lines meet; then edges too short go.
	for (FTerraceFit& Fit : Fits)
	{
		FTerraceChain& Chain = Chains[Fit.Chain];
		const int32 K = Fit.Lines.Num();
		TArray<FVector2D> Points;
		if (Fit.bClosed)
		{
			for (int32 S = 0; S < K; S++) Points.Add(CSCityTerrace_Corner(Fit.Lines[(S + K - 1) % K], Fit.Lines[S], CSCityTerrace_SplitPoint(Fit, S)));
			bool bDropped = true;
			while (bDropped && Points.Num() > 3)
			{
				bDropped = false;
				for (int32 S = 0; S < Points.Num(); S++)
				{
					const int32 Next = (S + 1) % Points.Num();
					if (FVector2D::Distance(Points[S], Points[Next]) >= Settings.MinEdge - CSCityTerrace_Tie) continue;
					// The short edge's line goes: its neighbours meet instead.
					const int32 Count = Points.Num();
					const FTerraceLine& Before = Fit.Lines[(S + Count - 1) % Count];
					const FTerraceLine& After = Fit.Lines[Next];
					const FVector2D Middle = 0.5 * (Points[S] + Points[Next]);
					// Points[I] is where line I starts: the next line now starts where the two meet.
					const FVector2D Corner = CSCityTerrace_Corner(Before, After, Middle);
					if (Next == 0)
					{
						Points[0] = Corner;
						Points.RemoveAt(S);
					}
					else
					{
						Points[S] = Corner;
						Points.RemoveAt(Next);
					}
					Fit.Lines.RemoveAt(S);
					bDropped = true;
					break;
				}
			}
		}
		else
		{
			Points.Add(Fit.Q[0]);
			for (int32 S = 1; S < K; S++) Points.Add(CSCityTerrace_Corner(Fit.Lines[S - 1], Fit.Lines[S], CSCityTerrace_SplitPoint(Fit, S)));
			Points.Add(Fit.Q.Last());
			// The ends stay where they are: other stretches meet them there.
			for (int32 S = 1; S + 1 < Points.Num();)
			{
				if (FVector2D::Distance(Points[S], Points[S + 1]) < Settings.MinEdge || FVector2D::Distance(Points[S - 1], Points[S]) < Settings.MinEdge) Points.RemoveAt(S);
				else S++;
			}
		}
		Chain.Points = MoveTemp(Points);
	}

	// 8. Corners sharper than a right angle cut square, the cells under what is cut off moved to match.
	FTerraceMoved Moved;
	FTerraceSquarer(Chains, CellAt, Settings, Moved).Run();
	if (OutMoved) *OutMoved = MoveTemp(Moved);

	// 9. In world cm.
	for (FTerraceChain& Chain : Chains) for (FVector2D& P : Chain.Points) P *= TerraceCellCm;
	return Chains;
}

int32 CountSharpTerraceCorners(const TArray<FTerraceChain>& Chains, double Degrees)
{
	int32 Count = 0;
	CSCityTerrace_ForEachSharp(Chains, Degrees, [&Count](const FVector2D&, double) { Count++; });
	return Count;
}

// ---------------------------------------------------------------------------------------------------------------------
// What the tiles take (CSCityTerraceTiles.h). VectorizeTerraces above keeps its own copy of steps 4 to 7, so that its output stays bit for bit
// what it was while it is the reference.
// ---------------------------------------------------------------------------------------------------------------------
namespace TerraceDetail
{
FVector2D FitLine(TConstArrayView<FVector2D> Points, FVector2D& OutDir, double& OutWorst)
{
	const FTerraceLine Line = CSCityTerrace_Fit(Points, &OutWorst);
	OutDir = Line.Dir;
	return Line.Point;
}

void FitStretches(TArray<FTerraceChain>& Chains, const TArray<TArray<FVector2D>>& Qs, const FTerraceVectorSettings& Settings, TConstArrayView<uint8> Through)
{
	// 4. Each split into straight runs from its start; a loop from where it turns most.
	TArray<FTerraceFit> Fits;
	Fits.SetNum(Chains.Num());
	for (int32 L = 0; L < Chains.Num(); L++)
	{
		FTerraceFit& Fit = Fits[L];
		Fit.Q = Qs[L];
		Fit.bClosed = Chains[L].bClosed;
		Fit.Chain = L;
		int32 Start = 0;
		if (Fit.bClosed)
		{
			const int32 N = Fit.Q.Num();
			double Sharpest = -1.0;
			const int32 Reach = FMath::Min(3, FMath::Max(N / 4, 1));
			for (int32 I = 0; I < N; I++)
			{
				const FVector2D In = (Fit.At(I) - Fit.At(I - Reach)).GetSafeNormal();
				const FVector2D Out = (Fit.At(I + Reach) - Fit.At(I)).GetSafeNormal();
				const double Turn = 1.0 - In.Dot(Out);
				if (Turn <= Sharpest + 1e-9) continue;
				Sharpest = Turn;
				Start = I;
			}
		}
		CSCityTerrace_Split(Fit, Start, Settings.Tolerance);
		// A stretch ending at a crossing (Through) whose end the split put in with the run before it though off that run's line (the point left
		// over): a run of its own with the point before it, so that the stretch does not cut across to reach its end.
		const uint8 Crossings = L < Through.Num() ? Through[L] : 0;
		if (!Fit.bClosed && (Crossings & 2) && Fit.Starts.Num() > 0 && Fit.Q.Num() - Fit.Starts.Last() >= 4)
		{
			const int32 End = Fit.Q.Num();
			const FTerraceRun Before = CSCityTerrace_FitRun(Fit, Fit.Starts.Last(), End - 1);
			if (FMath::Abs(CSCityTerrace_Cross(Before.Line.Dir, Fit.Q[End - 1] - Before.Line.Point)) > Settings.Tolerance + CSCityTerrace_Tie) Fit.Starts.Add(End - 2);
		}
		CSCityTerrace_Refine(Fit);
		CSCityTerrace_FitLines(Fit);
	}

	// 5. Directions onto the axes or the group's main direction.
	TMap<int32, double> MainDirection;
	{
		TMap<int32, TArray<TPair<double, double>>> ByGroup;
		for (const FTerraceFit& Fit : Fits)
		{
			for (int32 S = 0; S < Fit.Lines.Num(); S++) ByGroup.FindOrAdd(Chains[Fit.Chain].Loop).Add(TPair<double, double>(CSCityTerrace_AngleOf(Fit.Lines[S].Dir), FVector2D::Distance(Fit.At(Fit.Starts[S]), Fit.At(Fit.RunEnd(S) - 1))));
		}
		for (const TPair<int32, TArray<TPair<double, double>>>& Pair : ByGroup) MainDirection.Add(Pair.Key, CSCityTerrace_MainDirection(Pair.Value));
	}
	auto Snap = [&](FTerraceLine& Line, int32 Group)
	{
		const double Angle = CSCityTerrace_AngleOf(Line.Dir);
		const double Main = MainDirection.FindRef(Group);
		double Best = Settings.SnapDegrees;
		double Target = -1.0;
		for (const double Candidate : { 0.0, 90.0, Main, Main + 90.0 })
		{
			const double Off = CSCityTerrace_AngleBetween(Angle, Candidate, 180.0);
			if (Off > Best) continue;
			Best = Off;
			Target = Candidate;
		}
		if (Target < 0.0) return;
		const double Radians = FMath::DegreesToRadians(Target);
		FVector2D Dir(FMath::Cos(Radians), FMath::Sin(Radians));
		if (Dir.Dot(Line.Dir) < 0.0) Dir = -Dir;
		Line.Dir = Dir;
	};
	for (FTerraceFit& Fit : Fits) for (FTerraceLine& Line : Fit.Lines) Snap(Line, Chains[Fit.Chain].Loop);

	// 6. Neighbours nearly in line whose points fit one line become one; a loop keeps three.
	for (FTerraceFit& Fit : Fits)
	{
		const int32 Group = Chains[Fit.Chain].Loop;
		for (bool bMerged = true; bMerged;)
		{
			bMerged = false;
			const int32 K = Fit.Lines.Num();
			if (K < (Fit.bClosed ? 4 : 2)) break;
			for (int32 S = 0; S < (Fit.bClosed ? K : K - 1) && !bMerged; S++)
			{
				const int32 Next = (S + 1) % K;
				if (CSCityTerrace_AngleBetween(CSCityTerrace_AngleOf(Fit.Lines[S].Dir), CSCityTerrace_AngleOf(Fit.Lines[Next].Dir), 180.0) > Settings.MergeDegrees) continue;
				const int32 From = Fit.Starts[S];
				const int32 To = Next == 0 ? Fit.RunEnd(0) + Fit.Q.Num() : Fit.RunEnd(Next);
				FTerraceRun Joined = CSCityTerrace_FitRun(Fit, From, To);
				if (Joined.Worst > Settings.Tolerance + CSCityTerrace_Tie) continue;
				Snap(Joined.Line, Group);
				if (Next == 0)
				{
					Fit.Starts[0] = From - Fit.Q.Num();
					Fit.Lines[0] = Joined.Line;
					Fit.Starts.RemoveAt(S);
					Fit.Lines.RemoveAt(S);
				}
				else
				{
					Fit.Lines[S] = Joined.Line;
					Fit.Starts.RemoveAt(Next);
					Fit.Lines.RemoveAt(Next);
				}
				bMerged = true;
			}
		}
	}

	// 7. Corners where neighbouring lines meet; edges too short go; an open stretch's ends stay. An end Through says (1 its start, 2 its end): its
	// line moved to go through it, its direction kept, so that the corner next to it keeps its angle.
	for (FTerraceFit& Fit : Fits)
	{
		const int32 K = Fit.Lines.Num();
		const uint8 Ends = Fit.Chain < Through.Num() && !Fit.bClosed && K > 1 ? Through[Fit.Chain] : 0;
		if (Ends & 1) Fit.Lines[0].Point = Fit.Q[0];
		if (Ends & 2) Fit.Lines.Last().Point = Fit.Q.Last();
		TArray<FVector2D> Points;
		if (Fit.bClosed)
		{
			for (int32 S = 0; S < K; S++) Points.Add(CSCityTerrace_Corner(Fit.Lines[(S + K - 1) % K], Fit.Lines[S], CSCityTerrace_SplitPoint(Fit, S)));
			for (bool bDropped = true; bDropped && Points.Num() > 3;)
			{
				bDropped = false;
				for (int32 S = 0; S < Points.Num(); S++)
				{
					const int32 Next = (S + 1) % Points.Num();
					if (FVector2D::Distance(Points[S], Points[Next]) >= Settings.MinEdge - CSCityTerrace_Tie) continue;
					const int32 Count = Points.Num();
					const FVector2D Corner = CSCityTerrace_Corner(Fit.Lines[(S + Count - 1) % Count], Fit.Lines[Next], 0.5 * (Points[S] + Points[Next]));
					if (Next == 0)
					{
						Points[0] = Corner;
						Points.RemoveAt(S);
					}
					else
					{
						Points[S] = Corner;
						Points.RemoveAt(Next);
					}
					Fit.Lines.RemoveAt(S);
					bDropped = true;
					break;
				}
			}
		}
		else
		{
			Points.Add(Fit.Q[0]);
			for (int32 S = 1; S < K; S++) Points.Add(CSCityTerrace_Corner(Fit.Lines[S - 1], Fit.Lines[S], CSCityTerrace_SplitPoint(Fit, S)));
			Points.Add(Fit.Q.Last());
			// A short edge to an end Through says stays: it lies on the line moved through that end.
			for (int32 S = 1; S + 1 < Points.Num();)
			{
				const bool bShortAfter = FVector2D::Distance(Points[S], Points[S + 1]) < Settings.MinEdge - CSCityTerrace_Tie && !(S + 2 == Points.Num() && (Ends & 2));
				const bool bShortBefore = FVector2D::Distance(Points[S - 1], Points[S]) < Settings.MinEdge - CSCityTerrace_Tie && !(S == 1 && (Ends & 1));
				if (bShortAfter || bShortBefore) Points.RemoveAt(S);
				else S++;
			}
		}
		Chains[Fit.Chain].Points = MoveTemp(Points);
	}
}

void SquareStretches(TArray<FTerraceChain>& Chains, TFunctionRef<int16(int32, int32)> CellAt, const FTerraceVectorSettings& Settings, FTerraceMoved& Moved,
	const TArray<FTerraceChain>& Obstacles, TFunction<bool(const FVector2D&)> KeepJunction, TFunction<bool(const FVector2D&)> KeepMerge)
{
	FTerraceSquarer Squarer(Chains, CellAt, Settings, Moved);
	Squarer.Obstacles = &Obstacles;
	Squarer.KeepJunction = MoveTemp(KeepJunction);
	Squarer.KeepMerge = MoveTemp(KeepMerge);
	Squarer.bPinnedLoops = true;
	Squarer.Run();
}

bool CutCornerAt(TArray<FVector2D>& Points, int32 At, int16 Left, int16 Right, TFunctionRef<int16(int32, int32)> CellAt, const FTerraceVectorSettings& Settings,
	const TArray<FTerraceChain>& Obstacles, FTerraceMoved& Moved, FVector2D& OutBefore, FVector2D& OutAfter)
{
	const int32 N = Points.Num();
	if (Settings.SharpDegrees <= 0.0 || At < 1 || At > N - 2) return false;
	TArray<FTerraceChain> Chains;
	FTerraceChain& Chain = Chains.AddDefaulted_GetRef();
	Chain.Points = Points;
	Chain.Left = Left;
	Chain.Right = Right;
	FTerraceSquarer Squarer(Chains, CellAt, Settings, Moved);
	Squarer.Obstacles = &Obstacles;
	Squarer.Bound();
	// As Run tries a stretch's corners: from the last back, a blunt point first; here only those through At.
	for (int32 K = FMath::Min(At + 3, N - 2); K >= At; K--)
	{
		const int32 J = CSCityTerrace_BluntFrom(Chains[0].Points, K, 1, false);
		bool bCut = J < K && J <= At && Squarer.SquareCorner(0, J, K, &OutBefore, &OutAfter);
		if (!bCut && K == At) bCut = Squarer.SquareCorner(0, K, K, &OutBefore, &OutAfter);
		if (!bCut) continue;
		Points = MoveTemp(Chains[0].Points);
		return true;
	}
	return false;
}

bool CutJunctionAt(TArray<FTerraceChain>& Sides, const FVector2D& At, TFunctionRef<int16(int32, int32)> CellAt, const FTerraceVectorSettings& Settings,
	const TArray<FTerraceChain>& Obstacles, FTerraceMoved& Moved)
{
	if (Settings.SharpDegrees <= 0.0) return false;
	FTerraceSquarer Squarer(Sides, CellAt, Settings, Moved);
	Squarer.Obstacles = &Obstacles;
	Squarer.Bound();
	const TMap<FVector2D, TArray<FTerraceEnd>> Ends = CSCityTerrace_Ends(Sides);
	const TArray<FTerraceEnd>* Here = Ends.Find(At);
	return Here && Squarer.SquareJunction(At, *Here);
}

void MergeStretches(TArray<FTerraceChain>& Chains)
{
	const FTerraceVectorSettings Settings;
	FTerraceMoved Moved;
	auto None = [](int32, int32) { return TerraceNone; };
	FTerraceSquarer Squarer(Chains, None, Settings, Moved);
	Squarer.Bound();
	Squarer.Merge();
	Chains.RemoveAll([](const FTerraceChain& Chain) { return Chain.Points.Num() == 0; });
}

void ForEachSharp(const TArray<FTerraceChain>& Chains, double Degrees, TFunctionRef<void(const FVector2D&, double)> Visit)
{
	CSCityTerrace_ForEachSharp(Chains, Degrees, Visit);
}
}
}
