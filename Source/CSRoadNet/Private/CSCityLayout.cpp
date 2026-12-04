#include "CSCityLayout.h"

namespace CSCity
{
namespace
{
// splitmix64: what every choice of the layout is drawn from, so the same inputs give the same city.
uint64 CSCityLayout_Mix(uint64 X)
{
	X += 0x9E3779B97F4A7C15ull;
	X = (X ^ (X >> 30)) * 0xBF58476D1CE4E5B9ull;
	X = (X ^ (X >> 27)) * 0x94D049BB133111EBull;
	return X ^ (X >> 31);
}

// [0, 1)
double CSCityLayout_Unit(uint64 X) { return double(CSCityLayout_Mix(X) >> 11) * (1.0 / 9007199254740992.0); }

double CSCityLayout_Cross(const FVector2D& A, const FVector2D& B) { return A.X * B.Y - A.Y * B.X; }

FBox2D CSCityLayout_Box(const FPolygon& Polygon)
{
	FBox2D Box(ForceInit);
	for (const FVector2D& P : Polygon) Box += P;
	return Box;
}

// The extent of a polygon along Axis (unit).
FVector2D CSCityLayout_Project(const FPolygon& Polygon, const FVector2D& Axis)
{
	FVector2D Range(TNumericLimits<double>::Max(), TNumericLimits<double>::Lowest());
	for (const FVector2D& P : Polygon)
	{
		const double D = P.Dot(Axis);
		Range.X = FMath::Min(Range.X, D);
		Range.Y = FMath::Max(Range.Y, D);
	}
	return Range;
}

// The convex polygon cut by the line through Point along Direction: the part to its left (Side > 0)
// or right.
FPolygon CSCityLayout_Half(const FPolygon& Polygon, const FVector2D& Point, const FVector2D& Direction, double Side)
{
	FPolygon Out;
	for (int32 I = 0; I < Polygon.Num(); I++)
	{
		const FVector2D A = Polygon[I];
		const FVector2D B = Polygon[(I + 1) % Polygon.Num()];
		const double DA = CSCityLayout_Cross(Direction, A - Point) * Side;
		const double DB = CSCityLayout_Cross(Direction, B - Point) * Side;
		if (DA >= 0.0) Out.Add(A);
		if ((DA >= 0.0) != (DB >= 0.0)) Out.Add(A + (B - A) * (DA / (DA - DB)));
	}
	return Out;
}

// The smallest box around a polygon whose side lies along one of its edges: (long extent, short
// extent) and the long axis (unit).
void CSCityLayout_Extents(const FPolygon& Polygon, double& OutLong, double& OutShort, FVector2D& OutAxis)
{
	double BestArea = TNumericLimits<double>::Max();
	OutLong = OutShort = 0.0;
	OutAxis = FVector2D(1.0, 0.0);
	for (int32 I = 0; I < Polygon.Num(); I++)
	{
		const FVector2D Edge = Polygon[(I + 1) % Polygon.Num()] - Polygon[I];
		if (Edge.SizeSquared() < 1e-6) continue;
		const FVector2D Along = Edge.GetSafeNormal();
		const FVector2D Across(-Along.Y, Along.X);
		const FVector2D A = CSCityLayout_Project(Polygon, Along);
		const FVector2D B = CSCityLayout_Project(Polygon, Across);
		const double LengthA = A.Y - A.X;
		const double LengthB = B.Y - B.X;
		if (LengthA * LengthB >= BestArea) continue;
		BestArea = LengthA * LengthB;
		OutLong = FMath::Max(LengthA, LengthB);
		OutShort = FMath::Min(LengthA, LengthB);
		OutAxis = LengthA >= LengthB ? Along : Across;
	}
}

// The deepest a plot can be.
double CSCityLayout_Deepest(const FLotSettings& Settings)
{
	return FMath::Max3(Settings.MinDepth, Settings.MaxDepth, Settings.bFill ? Settings.FillDepth : 0.0);
}

// The infinite line through Point along Direction, inside the convex polygon.
bool CSCityLayout_Chord(const FPolygon& Polygon, const FVector2D& Point, const FVector2D& Direction, FVector2D& OutA, FVector2D& OutB)
{
	double T0 = TNumericLimits<double>::Lowest();
	double T1 = TNumericLimits<double>::Max();
	for (int32 I = 0; I < Polygon.Num(); I++)
	{
		const FVector2D A = Polygon[I];
		const FVector2D Edge = Polygon[(I + 1) % Polygon.Num()] - A;
		// Inside is to the left of every edge: cross(Edge, X - A) >= 0.
		const double Start = CSCityLayout_Cross(Edge, Point - A);
		const double Rate = CSCityLayout_Cross(Edge, Direction);
		if (FMath::Abs(Rate) < 1e-12)
		{
			if (Start < 0.0) return false;
			continue;
		}
		const double T = -Start / Rate;
		if (Rate > 0.0) T0 = FMath::Max(T0, T);
		else T1 = FMath::Min(T1, T);
	}
	if (T1 - T0 < 1e-6) return false;
	OutA = Point + Direction * T0;
	OutB = Point + Direction * T1;
	return true;
}
}

FPolygon ConvexHull(TArray<FVector2D> Points)
{
	Points.Sort([](const FVector2D& A, const FVector2D& B) { return A.X != B.X ? A.X < B.X : A.Y < B.Y; });
	TArray<FVector2D> Unique;
	for (const FVector2D& P : Points) if (Unique.IsEmpty() || FVector2D::DistSquared(Unique.Last(), P) > 1e-6) Unique.Add(P);
	if (Unique.Num() < 3) return Unique;
	// Andrew's monotone chain: lower hull, then upper hull, keeping left turns only.
	FPolygon Hull;
	Hull.SetNum(Unique.Num() * 2);
	int32 K = 0;
	auto Turn = [](const FVector2D& O, const FVector2D& A, const FVector2D& B) { return CSCityLayout_Cross(A - O, B - O); };
	for (int32 I = 0; I < Unique.Num(); I++)
	{
		while (K >= 2 && Turn(Hull[K - 2], Hull[K - 1], Unique[I]) <= 0.0) K--;
		Hull[K++] = Unique[I];
	}
	for (int32 I = Unique.Num() - 2, Lower = K + 1; I >= 0; I--)
	{
		while (K >= Lower && Turn(Hull[K - 2], Hull[K - 1], Unique[I]) <= 0.0) K--;
		Hull[K++] = Unique[I];
	}
	Hull.SetNum(K - 1);
	return Hull;
}

FPolygon Grow(const FPolygon& Polygon, double Distance)
{
	if (Polygon.Num() < 3 || Distance == 0.0) return Polygon;
	const int32 Count = Polygon.Num();
	FPolygon Out;
	Out.Reserve(Count);
	for (int32 I = 0; I < Count; I++)
	{
		// Corner I joins edge I-1 (into it) and edge I (out of it), both pushed outward (to the right
		// of a counter-clockwise edge).
		const FVector2D In = (Polygon[I] - Polygon[(I + Count - 1) % Count]).GetSafeNormal();
		const FVector2D On = (Polygon[(I + 1) % Count] - Polygon[I]).GetSafeNormal();
		const FVector2D NormalIn(In.Y, -In.X);
		const FVector2D NormalOn(On.Y, -On.X);
		const FVector2D Mitre = (NormalIn + NormalOn).GetSafeNormal();
		const double Cos = FMath::Max(Mitre.Dot(NormalOn), 0.25);
		Out.Add(Polygon[I] + Mitre * (Distance / Cos));
	}
	return Out;
}

bool Contains(const FPolygon& Polygon, const FVector2D& Point)
{
	if (Polygon.Num() < 3) return false;
	for (int32 I = 0; I < Polygon.Num(); I++) if (CSCityLayout_Cross(Polygon[(I + 1) % Polygon.Num()] - Polygon[I], Point - Polygon[I]) < 0.0) return false;
	return true;
}

bool Overlap(const FPolygon& A, const FPolygon& B)
{
	if (A.Num() < 2 || B.Num() < 2) return false;
	for (const FPolygon* Polygon : { &A, &B })
	{
		for (int32 I = 0; I < Polygon->Num(); I++)
		{
			const FVector2D Edge = (*Polygon)[(I + 1) % Polygon->Num()] - (*Polygon)[I];
			if (Edge.SizeSquared() < 1e-12) continue;
			const FVector2D Axis = FVector2D(-Edge.Y, Edge.X).GetSafeNormal();
			const FVector2D RangeA = CSCityLayout_Project(A, Axis);
			const FVector2D RangeB = CSCityLayout_Project(B, Axis);
			// Touching is not overlapping.
			if (RangeA.Y <= RangeB.X + 1e-3 || RangeB.Y <= RangeA.X + 1e-3) return false;
		}
	}
	return true;
}

bool SegmentHits(const FPolygon& Polygon, const FVector2D& A, const FVector2D& B)
{
	return Overlap(Polygon, { A, B });
}

TArray<TPair<FVector2D, FVector2D>> SegmentOutside(const FPolygon& Polygon, const FVector2D& A, const FVector2D& B)
{
	TArray<TPair<FVector2D, FVector2D>> Out;
	FVector2D In0;
	FVector2D In1;
	const FVector2D Direction = B - A;
	if (Polygon.Num() < 3 || Direction.SizeSquared() < 1e-12 || !CSCityLayout_Chord(Polygon, A, Direction, In0, In1))
	{
		Out.Add({ A, B });
		return Out;
	}
	// The chord's parameters along AB (Direction is not unit: 0 at A, 1 at B).
	const double T0 = FMath::Clamp((In0 - A).Dot(Direction) / Direction.SizeSquared(), 0.0, 1.0);
	const double T1 = FMath::Clamp((In1 - A).Dot(Direction) / Direction.SizeSquared(), 0.0, 1.0);
	if (T1 - T0 < 1e-9)
	{
		Out.Add({ A, B });
		return Out;
	}
	if (T0 > 1e-6) Out.Add({ A, A + Direction * T0 });
	if (T1 < 1.0 - 1e-6) Out.Add({ A + Direction * T1, B });
	return Out;
}

TArray<FAlley> LayoutAlleys(const FPolygon& Region, const TArray<FPolygon>& Reserved, const FAlleyLayoutSettings& Settings)
{
	TArray<FAlley> Out;
	if (Region.Num() < 3) return Out;
	TArray<FPolygon> Kept;
	for (const FPolygon& Plot : Reserved) if (Plot.Num() >= 3) Kept.Add(Grow(Plot, Settings.Clearance));
	auto Clear = [&Kept](const FVector2D& A, const FVector2D& B)
	{
		for (const FPolygon& Plot : Kept) if (SegmentHits(Plot, A, B)) return false;
		return true;
	};

	// Round the edge, the stretches past the reserved plots.
	if (Settings.bBoundary)
	{
		for (int32 I = 0; I < Region.Num(); I++)
		{
			TArray<TPair<FVector2D, FVector2D>> Parts = { { Region[I], Region[(I + 1) % Region.Num()] } };
			for (const FPolygon& Plot : Kept)
			{
				TArray<TPair<FVector2D, FVector2D>> Left;
				for (const TPair<FVector2D, FVector2D>& Part : Parts) Left.Append(SegmentOutside(Plot, Part.Key, Part.Value));
				Parts = MoveTemp(Left);
			}
			for (const TPair<FVector2D, FVector2D>& Part : Parts) if (FVector2D::Distance(Part.Key, Part.Value) > Settings.MinBlockSize * 0.25) Out.Add({ Part.Key, Part.Value });
		}
	}

	// Blocks by their path from the region (1: the region, 2N / 2N+1: N's halves): the path, not the
	// order blocks are visited in, draws each block's split.
	struct FBlock
	{
		FPolygon Polygon;
		uint64 Path = 1;
		int32 Depth = 0;
	};
	TArray<FBlock> Stack;
	Stack.Add({ Region, 1, 0 });
	const uint64 Seed = CSCityLayout_Mix(uint64(uint32(Settings.Seed)));
	while (Stack.Num() > 0)
	{
		const FBlock Block = Stack.Pop();
		double Long = 0.0;
		double Short = 0.0;
		FVector2D Axis;
		CSCityLayout_Extents(Block.Polygon, Long, Short, Axis);
		if (Long <= Settings.BlockSize || Block.Depth >= 20) continue;
		const FVector2D Range = CSCityLayout_Project(Block.Polygon, Axis);
		const FVector2D Across(-Axis.Y, Axis.X);
		const double Shift = (CSCityLayout_Unit(Seed ^ CSCityLayout_Mix(Block.Path * 4 + 1)) * 2.0 - 1.0) * Settings.Jitter;
		const double Turn = FMath::DegreesToRadians((CSCityLayout_Unit(Seed ^ CSCityLayout_Mix(Block.Path * 4 + 2)) * 2.0 - 1.0) * Settings.TurnJitter);
		const FVector2D Direction = Across * FMath::Cos(Turn) + Axis * FMath::Sin(Turn);
		// The jittered middle first, then further out, until a split clears the plots and leaves
		// both halves wide enough; with none, the block stays whole.
		for (const double Place : { 0.5 + Shift, 0.5 - Shift, 0.4, 0.6, 0.3, 0.7 })
		{
			// A point on the long axis at Place, through the middle of the block's width.
			const FVector2D Middle = CSCityLayout_Box(Block.Polygon).GetCenter();
			const FVector2D Point = Middle + Axis * (Range.X + (Range.Y - Range.X) * Place - Middle.Dot(Axis));
			FVector2D A;
			FVector2D B;
			if (!CSCityLayout_Chord(Block.Polygon, Point, Direction, A, B) || !Clear(A, B)) continue;
			const FPolygon Left = CSCityLayout_Half(Block.Polygon, Point, Direction, 1.0);
			const FPolygon Right = CSCityLayout_Half(Block.Polygon, Point, Direction, -1.0);
			double LongLeft = 0.0;
			double ShortLeft = 0.0;
			double LongRight = 0.0;
			double ShortRight = 0.0;
			FVector2D Unused;
			CSCityLayout_Extents(Left, LongLeft, ShortLeft, Unused);
			CSCityLayout_Extents(Right, LongRight, ShortRight, Unused);
			if (FMath::Min(ShortLeft, ShortRight) < Settings.MinBlockSize) continue;
			Out.Add({ A, B });
			Stack.Add({ Right, Block.Path * 2 + 1, Block.Depth + 1 });
			Stack.Add({ Left, Block.Path * 2, Block.Depth + 1 });
			break;
		}
	}
	return Out;
}

TArray<FAlley> CutAlleys(const TArray<FAlley>& Alleys, const TArray<FRoadLine>& Roads, double Reach, double Height, double HeightTolerance, double MinLength)
{
	// The roads' segments at about the alleys' height, by the 10 m cells within their reach (and a metre
	// more, for the ends found just outside it).
	struct FRoadSegment
	{
		FVector2D A;
		FVector2D B;
		double Limit = 0.0;
	};
	constexpr double Cell = 1000.0;
	TArray<FRoadSegment> Segments;
	TMap<FIntPoint, TArray<int32>> Grid;
	auto CellOf = [](const FVector2D& P) { return FIntPoint(FMath::FloorToInt32(P.X / Cell), FMath::FloorToInt32(P.Y / Cell)); };
	for (const FRoadLine& Road : Roads)
	{
		for (int32 I = 0; I + 1 < Road.Points.Num(); I++)
		{
			if (FMath::Abs(Road.Points[I].Z - Height) > HeightTolerance || FMath::Abs(Road.Points[I + 1].Z - Height) > HeightTolerance) continue;
			const FRoadSegment Segment{ FVector2D(Road.Points[I]), FVector2D(Road.Points[I + 1]), Road.HalfWidth + Reach };
			const FVector2D Margin(Segment.Limit + 100.0);
			const FIntPoint Min = CellOf(FVector2D::Min(Segment.A, Segment.B) - Margin);
			const FIntPoint Max = CellOf(FVector2D::Max(Segment.A, Segment.B) + Margin);
			for (int32 Y = Min.Y; Y <= Max.Y; Y++) for (int32 X = Min.X; X <= Max.X; X++) Grid.FindOrAdd(FIntPoint(X, Y)).Add(Segments.Num());
			Segments.Add(Segment);
		}
	}
	// The segment nearest to P relative to its limit: that ratio, the nearest point of its centre line, its
	// direction and the side P lies on.
	struct FOnRoad
	{
		double Ratio = TNumericLimits<double>::Max();
		FVector2D Point = FVector2D::ZeroVector;
		FVector2D Direction = FVector2D::ZeroVector;
		double Side = 0.0;
	};
	auto Nearest = [&Segments, &Grid, &CellOf](const FVector2D& P)
	{
		FOnRoad Best;
		const TArray<int32>* Near = Grid.Find(CellOf(P));
		if (!Near) return Best;
		for (const int32 Index : *Near)
		{
			const FRoadSegment& Segment = Segments[Index];
			const FVector2D On = FMath::ClosestPointOnSegment2D(P, Segment.A, Segment.B);
			const double Ratio = FVector2D::Distance(P, On) / Segment.Limit;
			if (Ratio >= Best.Ratio) continue;
			Best.Ratio = Ratio;
			Best.Point = On;
			Best.Direction = (Segment.B - Segment.A).GetSafeNormal();
			Best.Side = CSCityLayout_Cross(Segment.B - Segment.A, P - Segment.A) >= 0.0 ? 1.0 : -1.0;
		}
		return Best;
	};

	TArray<FAlley> Out;
	const double Flat = FMath::Cos(FMath::DegreesToRadians(30.0));
	for (const FAlley& Alley : Alleys)
	{
		auto At = [&Alley](double T) { return FMath::Lerp(Alley.A, Alley.B, T); };
		auto Covered = [&](double T) { return Nearest(At(T)).Ratio <= 1.0; };
		// Samples about every half metre; where the cover starts and ends, to a few millimetres.
		const int32 Count = FMath::Clamp(FMath::CeilToInt32(FVector2D::Distance(Alley.A, Alley.B) / 50.0), 1, 1 << 16);
		TArray<bool> Inside;
		for (int32 K = 0; K <= Count; K++) Inside.Add(Covered(double(K) / Count));
		if (!Inside.Contains(true))
		{
			Out.Add(Alley);
			continue;
		}
		auto Edge = [&Covered](double Outside, double In)
		{
			for (int32 Step = 0; Step < 20; Step++)
			{
				const double Middle = (Outside + In) * 0.5;
				if (Covered(Middle)) In = Middle;
				else Outside = Middle;
			}
			return Outside;
		};
		// The pieces between the covered stretches: their ends (T) and where those go.
		struct FEnd
		{
			double T = 0.0;
			FVector2D Point = FVector2D::ZeroVector;
			FOnRoad Road;
			bool bCut = false;
		};
		TArray<TPair<FEnd, FEnd>> Pieces;
		FEnd From{ 0.0, Alley.A };
		bool bOpen = !Inside[0];
		for (int32 K = 1; K <= Count; K++)
		{
			if (Inside[K] == Inside[K - 1]) continue;
			const double T0 = double(K - 1) / Count;
			const double T1 = double(K) / Count;
			if (Inside[K])
			{
				// Cover starts: the piece so far ends here.
				const double T = Edge(T0, T1);
				Pieces.Add({ From, FEnd{ T, At(T), Nearest(At(T)), true } });
				bOpen = false;
				continue;
			}
			const double T = Edge(T1, T0);
			From = FEnd{ T, At(T), Nearest(At(T)), true };
			bOpen = true;
		}
		if (bOpen) Pieces.Add({ From, FEnd{ 1.0, Alley.B } });
		// A stretch crossing a road straight over: both pieces beside it meet the road at its closest point.
		for (int32 P = 0; P + 1 < Pieces.Num(); P++)
		{
			FEnd& Before = Pieces[P].Value;
			FEnd& After = Pieces[P + 1].Key;
			if (Before.Road.Side * After.Road.Side >= 0.0) continue;
			FOnRoad Closest;
			double Distance = TNumericLimits<double>::Max();
			for (int32 Step = 0; Step <= 64; Step++)
			{
				const FVector2D Q = At(FMath::Lerp(Before.T, After.T, Step / 64.0));
				const FOnRoad On = Nearest(Q);
				if (On.Ratio <= 1.0 && FVector2D::Distance(Q, On.Point) < Distance)
				{
					Distance = FVector2D::Distance(Q, On.Point);
					Closest = On;
				}
			}
			if (Distance == TNumericLimits<double>::Max()) continue;
			Before.Road = Closest;
			After.Road = Closest;
		}
		// Cut ends onto the road's centre line, unless the piece would meet it flatter than 30 degrees.
		for (TPair<FEnd, FEnd>& Piece : Pieces)
		{
			FVector2D Start = Piece.Key.Point;
			FVector2D End = Piece.Value.Point;
			if (Piece.Key.bCut && FMath::Abs((End - Piece.Key.Road.Point).GetSafeNormal().Dot(Piece.Key.Road.Direction)) < Flat) Start = Piece.Key.Road.Point;
			if (Piece.Value.bCut && FMath::Abs((Piece.Value.Road.Point - Start).GetSafeNormal().Dot(Piece.Value.Road.Direction)) < Flat) End = Piece.Value.Road.Point;
			if (FVector2D::Distance(Start, End) >= MinLength) Out.Add({ Start, End });
		}
	}
	return Out;
}

uint64 LotId(uint64 AnchorId, int32 Slot, bool bRight)
{
	return CSCityLayout_Mix(AnchorId ^ CSCityLayout_Mix(uint64(Slot) * 2 + (bRight ? 1 : 0)));
}

double LotStrip(const FLotSettings& Settings)
{
	// With bFill a slot is under one and a half Frontage.
	const double Width = (Settings.bFill ? 1.5 : 1.0) * Settings.Frontage - Settings.Gap;
	return FMath::Sqrt(Width * Width + FMath::Square(CSCityLayout_Deepest(Settings)));
}

// A plot and its centre lie in its strip. A road point bears on the plots whose strip lies within its half width,
// setback, the deepest a plot can be and a Gap (the ground it claims or keeps clear, and whether a plot finds anything
// within FillDepth); a reserved plot on those whose strip comes within half a Gap of it (mitred: twice that); an anchor
// line has its plots' strips within its half width, setback and that depth. A plot gives way only to plots whose strips
// come within a Gap of its own (mitred: four), so whatever bears on a plot bears on those too, a strip further on. The
// extra metre absorbs rounding.
double AnchorReach(const FLotSettings& Settings, double HalfWidth, double Setback)
{
	return HalfWidth + (Setback >= 0.0 ? Setback : Settings.Setback) + CSCityLayout_Deepest(Settings) + LotStrip(Settings) + 4.0 * Settings.Gap + 100.0;
}

double RoadReach(const FLotSettings& Settings, double HalfWidth, double Setback)
{
	return HalfWidth + (Setback >= 0.0 ? Setback : Settings.Setback) + CSCityLayout_Deepest(Settings) + Settings.Gap + 2.0 * LotStrip(Settings) + 4.0 * Settings.Gap + 100.0;
}

double ReservedReach(const FLotSettings& Settings)
{
	return 2.0 * LotStrip(Settings) + 6.0 * Settings.Gap + 100.0;
}

bool LotVacant(const FLot& Lot, int32 Seed, double Vacancy)
{
	return Vacancy > 0.0 && CSCityLayout_Unit(Lot.Id ^ uint64(uint32(Seed)) ^ 0x7ull) < Vacancy;
}

double LotRoadHeight(const FLot& Lot, const FVector2D& Point)
{
	const FVector2D Front = Lot.Front.GetSafeNormal();
	const FVector2D AlongX(Front.Y, -Front.X);
	const double X = (Point - Lot.Centre).Dot(AlongX);
	return Lot.Width > 0.0 ? FMath::Lerp(Lot.FrontHeightStart, Lot.FrontHeightEnd, X / Lot.Width + 0.5) : 0.5 * (Lot.FrontHeightStart + Lot.FrontHeightEnd);
}

void SeatLot(FLot& Lot, double Base, TFunctionRef<double(const FVector2D&)> Ground)
{
	Lot.Base = Base;
	const FVector2D Front = Lot.Front.GetSafeNormal();
	const FVector2D HalfX = FVector2D(Front.Y, -Front.X) * (Lot.Width * 0.5);
	const FVector2D HalfY = Front * (Lot.Depth * 0.5);
	const double FrontLeft = Base - Ground(Lot.Centre - HalfX + HalfY);
	const double FrontRight = Base - Ground(Lot.Centre + HalfX + HalfY);
	const double BackLeft = Base - Ground(Lot.Centre - HalfX - HalfY);
	const double BackRight = Base - Ground(Lot.Centre + HalfX - HalfY);
	Lot.Drop = 0.25 * (FrontLeft + FrontRight + BackLeft + BackRight);
	Lot.DropX = Lot.Width > 0.0 ? 0.5 * (FrontRight + BackRight - FrontLeft - BackLeft) / Lot.Width : 0.0;
	Lot.DropY = Lot.Depth > 0.0 ? 0.5 * (FrontLeft + FrontRight - BackLeft - BackRight) / Lot.Depth : 0.0;
}

FBlock LotBlock(const FLot& Lot)
{
	FBlock Block;
	Block.Base = FVector(Lot.Centre, Lot.Base);
	Block.Front = Lot.Front;
	Block.Width = Lot.Width;
	Block.Depth = Lot.Depth;
	Block.Height = Lot.Height;
	return Block;
}

FBlock HullBlock(const FPolygon& Footprint, double Base, double Height)
{
	FBlock Best;
	Best.Base = FVector(0.0, 0.0, Base);
	Best.Height = Height;
	if (Footprint.Num() < 3) return Best;
	double BestArea = TNumericLimits<double>::Max();
	for (int32 I = 0; I < Footprint.Num(); I++)
	{
		const FVector2D Along = (Footprint[(I + 1) % Footprint.Num()] - Footprint[I]).GetSafeNormal();
		if (Along.IsNearlyZero()) continue;
		// Counter-clockwise from above: out of the side is to its right.
		const FVector2D Out(Along.Y, -Along.X);
		FVector2D Min(TNumericLimits<double>::Max());
		FVector2D Max(TNumericLimits<double>::Lowest());
		for (const FVector2D& P : Footprint)
		{
			const FVector2D Local(P.Dot(Along), P.Dot(Out));
			Min = Min.ComponentMin(Local);
			Max = Max.ComponentMax(Local);
		}
		const FVector2D Size = Max - Min;
		if (Size.X * Size.Y >= BestArea) continue;
		BestArea = Size.X * Size.Y;
		const FVector2D Middle = (Min + Max) * 0.5;
		Best.Base = FVector(Along * Middle.X + Out * Middle.Y, Base);
		Best.Front = Out;
		Best.Width = Size.X;
		Best.Depth = Size.Y;
	}
	return Best;
}

int32 LotMesh(const FLot& Lot, int32 Seed, int32 Count)
{
	if (Count <= 0) return INDEX_NONE;
	return int32(CSCityLayout_Mix(Lot.Id ^ CSCityLayout_Mix(uint64(uint32(Seed)) + 0x5EEDull) ^ 6) % uint64(Count));
}

FTransform LotInstance(const FLot& Lot, const FBox& Bounds, double FrontYaw)
{
	// The mesh's size along its front and across it, a box turned by any FrontYaw.
	const FVector2D MeshFront = FVector2D(1.0, 0.0).GetRotated(FrontYaw);
	const FVector Size = Bounds.GetSize();
	const double MeshDepth = FMath::Abs(MeshFront.X) * Size.X + FMath::Abs(MeshFront.Y) * Size.Y;
	const double MeshWidth = FMath::Abs(MeshFront.Y) * Size.X + FMath::Abs(MeshFront.X) * Size.Y;
	const double Scale = FMath::Min3(1.0, Lot.Width / FMath::Max(MeshWidth, 1.0), Lot.Depth / FMath::Max(MeshDepth, 1.0));
	const FRotator Rotation(0.0, FMath::RadiansToDegrees(FMath::Atan2(Lot.Front.Y, Lot.Front.X)) - FrontYaw, 0.0);
	// The middle of the mesh's box, half the mesh behind the plot's near edge.
	const FVector2D Middle = Lot.Centre + Lot.Front * ((Lot.Depth - MeshDepth * Scale) * 0.5);
	const FVector Local = FVector(Bounds.GetCenter().X, Bounds.GetCenter().Y, Bounds.Min.Z) * Scale;
	return FTransform(Rotation, FVector(Middle, Lot.Base) - Rotation.RotateVector(Local), FVector(Scale));
}
}
