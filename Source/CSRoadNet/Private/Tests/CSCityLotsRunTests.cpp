// CityEditGpu wave 9 L8: the plots' layout on the GPU (CSCityLotsLayoutGpu.h's run of its own, StartLotsLayoutRun: the network's layout with
// no terrain) and what it keeps to: clear of the roads, the reserved plots and each other, the same for the same inputs, an edit far off
// leaving the plots where they were, and the inputs within reach of a window (CSCity::AnchorReach and the like) enough to lay out every plot
// centred in it. These held of the CPU's layout (CSCity::LayoutLots) before it went; the GPU's floats place a plot to about 0.01 cm.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityLayout.h"
#include "CSCityLotsLayoutGpu.h"
#include "CSMeshWrite.h"

namespace
{
// What two plots laid out from other inputs may lie apart by and still count as the same (cm): the GPU's floats, relative to an origin
// both runs share.
constexpr double CSCityLotsRunTests_Float = 0.01;

double CSCityLotsRunTests_Distance(const CSCity::FPolygon& Polygon, const FVector2D& P)
{
	if (CSCity::Contains(Polygon, P)) return 0.0;
	double Best = TNumericLimits<double>::Max();
	for (int32 I = 0; I < Polygon.Num(); I++) Best = FMath::Min(Best, FVector2D::Distance(P, FMath::ClosestPointOnSegment2D(P, Polygon[I], Polygon[(I + 1) % Polygon.Num()])));
	return Best;
}

CSCity::FPolygon CSCityLotsRunTests_Box(const FVector2D& Centre, const FVector2D& Extent, double Degrees = 0.0)
{
	TArray<FVector2D> Corners;
	for (const FVector2D& Sign : { FVector2D(-1.0, -1.0), FVector2D(1.0, -1.0), FVector2D(1.0, 1.0), FVector2D(-1.0, 1.0) }) Corners.Add(Centre + (Extent * Sign).GetRotated(Degrees));
	return CSCity::ConvexHull(Corners);
}

// A straight street (cm), sampled every 8 m.
CSCity::FRoadLine CSCityLotsRunTests_Street(uint64 Id, const FVector& A, const FVector& B, double HalfWidth)
{
	CSCity::FRoadLine Line;
	Line.Id = Id;
	Line.HalfWidth = HalfWidth;
	const int32 Steps = FMath::Max(1, FMath::CeilToInt32(FVector::Distance(A, B) / 800.0));
	for (int32 S = 0; S <= Steps; S++) Line.Points.Add(FMath::Lerp(A, B, double(S) / Steps));
	return Line;
}

// Plots laid out along Anchors, kept off Roads and Reserved, on the GPU, waited for; by id. Its origin is the first anchor's.
TArray<CSCity::FLot> CSCityLotsRunTests_LayOut(const TArray<CSCity::FRoadLine>& Anchors, const TArray<CSCity::FRoadLine>& Roads, const TArray<CSCity::FPolygon>& Reserved,
	const CSCity::FLotSettings& Settings)
{
	TArray<CSCity::FLot> Out;
	CSCity::StartLotsLayoutRun(Anchors, Roads, Reserved, Settings, 0.0, CSCity::FLotsLayoutPlace(), [&Out](TArray<CSCity::FLot>&& Lots, const CSCity::FLotsLayoutStats&) { Out = MoveTemp(Lots); });
	CSMeshWrite::LandMeshWrites();
	return Out;
}

// The same plots bit for bit: ids, corners, bases and heights.
bool CSCityLotsRunTests_Same(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B)
{
	if (A.Num() != B.Num()) return false;
	for (int32 I = 0; I < A.Num(); I++) if (A[I].Id != B[I].Id || A[I].Corners != B[I].Corners || A[I].Base != B[I].Base || A[I].Height != B[I].Height) return false;
	return true;
}

// One plot as another to the GPU's floats (CSCityLotsRunTests_Float): its id and as many corners, each that near, its base and height too.
bool CSCityLotsRunTests_Near(const CSCity::FLot& A, const CSCity::FLot& B)
{
	if (A.Id != B.Id || A.Corners.Num() != B.Corners.Num()) return false;
	for (int32 I = 0; I < A.Corners.Num(); I++) if (FVector2D::Distance(A.Corners[I], B.Corners[I]) > CSCityLotsRunTests_Float) return false;
	return FMath::Abs(A.Base - B.Base) <= CSCityLotsRunTests_Float && FMath::Abs(A.Height - B.Height) <= CSCityLotsRunTests_Float;
}
}

// Plots along two crossing streets: clear of the streets (by half the setback), of a reserved plot and of each other, and the same for the
// same inputs. A street added 150 m away takes plots along itself but leaves every plot more than 50 m from it where it was; taken away
// again, the first layout is back.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsTest, "PCGPlugins.CSRoadNet.City.Lots",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsTest::RunTest(const FString& Parameters)
{
	const TArray<CSCity::FRoadLine> Streets = {
		CSCityLotsRunTests_Street(1, FVector(-20000.0, 0.0, 0.0), FVector(20000.0, 0.0, 0.0), 400.0),
		CSCityLotsRunTests_Street(2, FVector(0.0, -20000.0, 0.0), FVector(500.0, 20000.0, 0.0), 600.0) };
	const TArray<CSCity::FPolygon> Reserved = { CSCityLotsRunTests_Box(FVector2D(6000.0, 2500.0), FVector2D(1500.0, 1500.0), 20.0) };
	CSCity::FLotSettings Settings;
	const TArray<CSCity::FLot> Lots = CSCityLotsRunTests_LayOut(Streets, Streets, Reserved, Settings);
	TestTrue(TEXT("plots taken"), Lots.Num() >= 40);

	int32 OnStreet = 0;
	int32 OnReserved = 0;
	int32 Overlapping = 0;
	for (int32 I = 0; I < Lots.Num(); I++)
	{
		for (const CSCity::FRoadLine& Street : Streets) for (const FVector& P : Street.Points) OnStreet += CSCityLotsRunTests_Distance(Lots[I].Corners, FVector2D(P)) < Street.HalfWidth + Settings.Setback * 0.5 - 1.0 ? 1 : 0;
		OnReserved += CSCity::Overlap(Lots[I].Corners, Reserved[0]) ? 1 : 0;
		for (int32 J = I + 1; J < Lots.Num(); J++) Overlapping += CSCity::Overlap(Lots[I].Corners, Lots[J].Corners) ? 1 : 0;
	}
	TestEqual(TEXT("plots within half the setback of a street"), OnStreet, 0);
	TestEqual(TEXT("plots on the reserved plot"), OnReserved, 0);
	TestEqual(TEXT("plots overlapping each other"), Overlapping, 0);
	TestTrue(TEXT("the same inputs give the same plots"), CSCityLotsRunTests_Same(Lots, CSCityLotsRunTests_LayOut(Streets, Streets, Reserved, Settings)));

	// The street added last, so that both runs share their first anchor's origin.
	TArray<CSCity::FRoadLine> More = Streets;
	More.Add(CSCityLotsRunTests_Street(3, FVector(-20000.0, 15000.0, 0.0), FVector(20000.0, 15000.0, 0.0), 600.0));
	const TArray<CSCity::FLot> After = CSCityLotsRunTests_LayOut(More, More, Reserved, Settings);
	TMap<uint64, const CSCity::FLot*> ById;
	for (const CSCity::FLot& Lot : After) ById.Add(Lot.Id, &Lot);
	auto Near = [](const CSCity::FLot& Lot)
	{
		for (const FVector2D& Corner : Lot.Corners) if (FMath::Abs(Corner.Y - 15000.0) < 5000.0) return true;
		return false;
	};
	int32 Kept = 0;
	int32 Changed = 0;
	for (const CSCity::FLot& Lot : Lots)
	{
		if (Near(Lot)) continue;
		const CSCity::FLot* Same = ById.FindRef(Lot.Id);
		if (Same && CSCityLotsRunTests_Near(*Same, Lot)) Kept++;
		else Changed++;
	}
	TSet<uint64> Before;
	for (const CSCity::FLot& Lot : Lots) Before.Add(Lot.Id);
	int32 Appeared = 0;
	int32 AlongNew = 0;
	for (const CSCity::FLot& Lot : After)
	{
		if (Before.Contains(Lot.Id)) continue;
		if (Near(Lot)) AlongNew++;
		else Appeared++;
	}
	TestTrue(TEXT("street added: plots away from it kept"), Kept > 20);
	TestEqual(TEXT("street added: plots away from it changed or gone"), Changed, 0);
	TestEqual(TEXT("street added: plots away from it appeared"), Appeared, 0);
	TestTrue(TEXT("street added: plots along it"), AlongNew > 10);
	TestTrue(TEXT("street taken away: the first plots are back"), CSCityLotsRunTests_Same(Lots, CSCityLotsRunTests_LayOut(Streets, Streets, Reserved, Settings)));
	return true;
}

// An 80 m block closed in by four streets. Filled, its plots run back halfway across the block and cover far more of it than plots of their
// own depth. Cut north to south by a 3 m lane whose plots stand half a metre from it, it has plots along both sides of the lane facing it, and
// the street plots run back halfway to the lane's. Either way every plot keeps half a road's setback from every road and a Gap from every other
// plot (a centimetre and the GPU's floats spared, as the layout keeps them), and the same inputs give the same plots.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsFillTest, "PCGPlugins.CSRoadNet.City.LotsFill",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsFillTest::RunTest(const FString& Parameters)
{
	TArray<CSCity::FRoadLine> Streets = {
		CSCityLotsRunTests_Street(1, FVector(-4000.0, 0.0, 0.0), FVector(12000.0, 0.0, 0.0), 400.0),
		CSCityLotsRunTests_Street(2, FVector(-4000.0, 8000.0, 0.0), FVector(12000.0, 8000.0, 0.0), 400.0),
		CSCityLotsRunTests_Street(3, FVector(0.0, -4000.0, 0.0), FVector(0.0, 12000.0, 0.0), 400.0),
		CSCityLotsRunTests_Street(4, FVector(8000.0, -4000.0, 0.0), FVector(8000.0, 12000.0, 0.0), 400.0) };
	TArray<CSCity::FRoadLine> WithLane = Streets;
	WithLane.Add(CSCityLotsRunTests_Street(5, FVector(4000.0, 0.0, 0.0), FVector(4000.0, 8000.0, 0.0), 150.0));
	WithLane.Last().Setback = 50.0;
	CSCity::FLotSettings Settings;
	const FBox2D Block(FVector2D(0.0, 0.0), FVector2D(8000.0, 8000.0));

	auto Distance = [](const CSCity::FPolygon& A, const CSCity::FPolygon& B)
	{
		if (CSCity::Overlap(A, B)) return 0.0;
		double Best = TNumericLimits<double>::Max();
		for (const CSCity::FPolygon* From : { &A, &B }) for (const FVector2D& P : *From) Best = FMath::Min(Best, CSCityLotsRunTests_Distance(From == &A ? B : A, P));
		return Best;
	};
	auto Area = [](const CSCity::FPolygon& Polygon)
	{
		double Twice = 0.0;
		for (int32 I = 0; I < Polygon.Num(); I++) Twice += Polygon[I].X * Polygon[(I + 1) % Polygon.Num()].Y - Polygon[(I + 1) % Polygon.Num()].X * Polygon[I].Y;
		return Twice * 0.5;
	};
	auto Covered = [&Block, &Area](const TArray<CSCity::FLot>& Lots)
	{
		double Sum = 0.0;
		for (const CSCity::FLot& Lot : Lots) if (Block.IsInside(Lot.Centre)) Sum += Area(Lot.Corners);
		return Sum / Block.GetArea();
	};
	// Clear of the roads and of each other.
	auto Spaced = [&](const FString& Case, const TArray<CSCity::FRoadLine>& Roads, const TArray<CSCity::FLot>& Lots)
	{
		int32 OnRoad = 0;
		int32 TooNear = 0;
		for (int32 I = 0; I < Lots.Num(); I++)
		{
			for (const CSCity::FRoadLine& Road : Roads)
			{
				const double Keep = Road.HalfWidth + (Road.Setback >= 0.0 ? Road.Setback : Settings.Setback) * 0.5 - 1.0;
				for (const FVector& P : Road.Points) OnRoad += CSCityLotsRunTests_Distance(Lots[I].Corners, FVector2D(P)) < Keep ? 1 : 0;
			}
			for (int32 J = I + 1; J < Lots.Num(); J++) TooNear += Distance(Lots[I].Corners, Lots[J].Corners) < Settings.Gap - 1.0 - CSCityLotsRunTests_Float ? 1 : 0;
		}
		TestEqual(Case + TEXT(": plots within half a road's setback of it"), OnRoad, 0);
		TestEqual(Case + TEXT(": plots nearer each other than a Gap"), TooNear, 0);
	};

	// The block alone.
	const TArray<CSCity::FLot> Filled = CSCityLotsRunTests_LayOut(Streets, Streets, {}, Settings);
	TestTrue(TEXT("block: the same inputs give the same plots"), CSCityLotsRunTests_Same(Filled, CSCityLotsRunTests_LayOut(Streets, Streets, {}, Settings)));
	Spaced(TEXT("block"), Streets, Filled);
	double Middle = 0.0;
	for (const CSCity::FLot& Lot : Filled) if (Block.IsInside(Lot.Centre) && FMath::Abs(Lot.Front.Y + 1.0) < 1e-6) for (const FVector2D& Corner : Lot.Corners) Middle = FMath::Max(Middle, Corner.Y);
	// Towards the middle of the block, where the four streets' ground meets (40 m), half a Gap short of the diagonals; unfilled plots reach
	// 25 m at most.
	TestTrue(FString::Printf(TEXT("block: south street plots run back near the middle (to %.0f cm)"), Middle), Middle > 3500.0 && Middle <= 3901.0);
	Settings.bFill = false;
	const TArray<CSCity::FLot> Unfilled = CSCityLotsRunTests_LayOut(Streets, Streets, {}, Settings);
	Settings.bFill = true;
	AddInfo(FString::Printf(TEXT("block: %.0f%% covered filled, %.0f%% not"), Covered(Filled) * 100.0, Covered(Unfilled) * 100.0));
	TestTrue(TEXT("block: filled plots cover far more of it"), Covered(Filled) > Covered(Unfilled) + 0.1);

	// The block with the lane.
	const TArray<CSCity::FLot> Lots = CSCityLotsRunTests_LayOut(WithLane, WithLane, {}, Settings);
	Spaced(TEXT("lane"), WithLane, Lots);
	int32 AlongLane = 0;
	double Deepest = 0.0;
	for (const CSCity::FLot& Lot : Lots)
	{
		if (!Block.IsInside(Lot.Centre)) continue;
		// A lane plot: its front on the lane, half a metre from its edge, facing it.
		const FVector2D FrontMiddle = Lot.Centre + Lot.Front * (Lot.Depth * 0.5);
		if (FMath::Abs(FMath::Abs(FrontMiddle.X - 4000.0) - 200.0) < 1.0 && FMath::Abs(Lot.Front.Y) < 1e-6) AlongLane++;
		// How far a west street plot (west of the lane, facing west) runs back towards the lane.
		if (Lot.Centre.X < 4000.0 && FMath::Abs(Lot.Front.X + 1.0) < 1e-6) for (const FVector2D& Corner : Lot.Corners) Deepest = FMath::Max(Deepest, Corner.X);
	}
	AddInfo(FString::Printf(TEXT("lane: %d plots along it, %.0f%% of the block covered"), AlongLane, Covered(Lots) * 100.0));
	TestTrue(TEXT("lane: plots along both sides of it"), AlongLane >= 6);
	// Halfway between the west street's plot fronts (7 m) and the lane's (38 m), half a Gap short.
	TestTrue(FString::Printf(TEXT("lane: west street plots run back halfway to the lane's (to %.0f cm)"), Deepest), Deepest > 2100.0 && Deepest <= 2151.0);
	return true;
}

// A street grid with a diagonal, wide and narrow streets and reserved plots, laid out whole, then only from the inputs within reach
// (CSCity::AnchorReach and the like) of each of several windows: every plot centred in a window comes out the same, its id, corners, base
// and height (to the GPU's floats: each window's anchors are led by the grid's first street, whose plots lie far off where it is out of reach,
// so that both runs share an origin).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsWindowsTest, "PCGPlugins.CSRoadNet.City.LotsWindows",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsWindowsTest::RunTest(const FString& Parameters)
{
	TArray<CSCity::FRoadLine> Streets;
	for (int32 I = 0; I < 5; I++) Streets.Add(CSCityLotsRunTests_Street(10 + I, FVector(-30000.0, -24000.0 + I * 12000.0, 0.0), FVector(30000.0, -24000.0 + I * 12000.0 + 800.0 * I, 0.0), I == 2 ? 700.0 : 400.0));
	for (int32 I = 0; I < 5; I++) Streets.Add(CSCityLotsRunTests_Street(20 + I, FVector(-24000.0 + I * 12000.0, -30000.0, 0.0), FVector(-24000.0 + I * 12000.0 - 600.0 * I, 30000.0, 0.0), 400.0));
	Streets.Add(CSCityLotsRunTests_Street(30, FVector(-30000.0, -30000.0, 0.0), FVector(30000.0, 26000.0, 0.0), 600.0));
	const TArray<CSCity::FPolygon> Reserved = {
		CSCityLotsRunTests_Box(FVector2D(6000.0, 6000.0), FVector2D(2500.0, 1500.0), 15.0),
		CSCityLotsRunTests_Box(FVector2D(-13000.0, -5000.0), FVector2D(1800.0, 1800.0), 40.0),
		CSCityLotsRunTests_Box(FVector2D(18000.0, -17000.0), FVector2D(3000.0, 1200.0)) };
	CSCity::FLotSettings Settings;
	const TArray<CSCity::FLot> Whole = CSCityLotsRunTests_LayOut(Streets, Streets, Reserved, Settings);
	TestTrue(TEXT("plots laid out"), Whole.Num() > 200);

	auto Bounds = [](const CSCity::FRoadLine& Line)
	{
		FBox2D Box(ForceInit);
		for (const FVector& P : Line.Points) Box += FVector2D(P);
		return Box;
	};
	const FBox2D Windows[] = {
		FBox2D(FVector2D(-6000.0, -6000.0), FVector2D(6000.0, 6000.0)),
		FBox2D(FVector2D(2000.0, 3000.0), FVector2D(9000.0, 9000.0)),
		FBox2D(FVector2D(-30000.0, -30000.0), FVector2D(-18000.0, -20000.0)),
		FBox2D(FVector2D(11000.0, -23000.0), FVector2D(25000.0, -11000.0)),
		FBox2D(FVector2D(-1000.0, -26000.0), FVector2D(1000.0, 26000.0)) };
	for (int32 W = 0; W < UE_ARRAY_COUNT(Windows); W++)
	{
		const FBox2D& Window = Windows[W];
		TArray<CSCity::FRoadLine> Anchors;
		TArray<CSCity::FRoadLine> Roads;
		TArray<CSCity::FPolygon> Plots;
		for (const CSCity::FRoadLine& Street : Streets)
		{
			if (Bounds(Street).ExpandBy(CSCity::AnchorReach(Settings, Street.HalfWidth)).Intersect(Window)) Anchors.Add(Street);
			if (Bounds(Street).ExpandBy(CSCity::RoadReach(Settings, Street.HalfWidth)).Intersect(Window)) Roads.Add(Street);
		}
		for (const CSCity::FPolygon& Plot : Reserved) if (FBox2D(Plot).ExpandBy(CSCity::ReservedReach(Settings)).Intersect(Window)) Plots.Add(Plot);
		const int32 Reached = Anchors.Num();
		if (Anchors.Num() == 0 || Anchors[0].Id != Streets[0].Id) Anchors.Insert(Streets[0], 0);
		const TArray<CSCity::FLot> Local = CSCityLotsRunTests_LayOut(Anchors, Roads, Plots, Settings);
		TMap<uint64, const CSCity::FLot*> LocalById;
		for (const CSCity::FLot& Lot : Local) if (Window.IsInside(Lot.Centre)) LocalById.Add(Lot.Id, &Lot);
		int32 Inside = 0;
		int32 Different = 0;
		for (const CSCity::FLot& Lot : Whole)
		{
			if (!Window.IsInside(Lot.Centre)) continue;
			Inside++;
			const CSCity::FLot* Mine = LocalById.FindRef(Lot.Id);
			Different += Mine && CSCityLotsRunTests_Near(*Mine, Lot) ? 0 : 1;
		}
		const FString Case = FString::Printf(TEXT("window %d"), W);
		TestTrue(Case + TEXT(": plots in it"), Inside > 0);
		TestEqual(Case + TEXT(": plots the window lays out differently"), Different, 0);
		TestEqual(Case + TEXT(": plots only the window lays out"), LocalById.Num(), Inside);
		AddInfo(FString::Printf(TEXT("%s: %d plots from %d of %d streets' anchors, %d of their roads and %d of %d reserved plots"), *Case, Inside, Reached, Streets.Num(), Roads.Num(), Plots.Num(),
			Reserved.Num()));
	}
	return true;
}

#endif
