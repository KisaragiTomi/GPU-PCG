#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/SplineComponent.h"
#include "CSCityGround.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Tests/AutomationEditorCommon.h"

// The road map (CSRoadMapGpu.h): what its queries find round a crossing of two straight roads, built whole and in tiles, after one road
// is moved and after it is taken away (nothing of what went may stay in the map).

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadMapTest, "PCGPlugins.CSRoadNet.City.RoadMap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadMapTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	auto AddRoad = [&](const FVector& A, const FVector& B)
	{
		ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
		if (!Road) return Road;
		Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
		Road->Spline->Prefab = TEXT("Medium Road");
		Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::World);
		Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
		Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
		return Road;
	};
	ACSRoadSplineActor* Along = AddRoad(FVector(0.0, 0.0, 0.0), FVector(20000.0, 0.0, 0.0));
	ACSRoadSplineActor* Across = AddRoad(FVector(10000.0, -8000.0, 0.0), FVector(10000.0, 8000.0, 0.0));
	if (!TestNotNull(TEXT("roads"), Along) || !TestNotNull(TEXT("roads"), Across)) return false;
	const double Half = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Medium Road")) * 0.5;
	if (!TestTrue(TEXT("a medium road's width"), Half > 100.0)) return false;

	auto Query = [](double X, double Y, double Reach)
	{
		FRoadMapQuery Out;
		Out.Point = FVector2D(X, Y);
		Out.Reach = Reach;
		return Out;
	};
	auto Slot = [](uint32 Ref) { return Ref == RoadMapNone ? RoadMapNone : (Ref & ~RoadMapNodeEnd); };
	// The map as a build left it: every road in it, nothing dropped from the grid.
	auto Held = [&](const FString& Case) -> const FRoadMapGpu*
	{
		const FRoadMapGpu* Map = Network->GetRoadMap();
		if (!TestNotNull(Case + TEXT(": road map"), Map)) return nullptr;
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		TestEqual(Case + TEXT(": the map's roads"), Map->NumRoads(), Network->NumRoads);
		const FUintVector2 Drops = Map->DropsForTest();
		TestEqual(Case + TEXT(": items past the grid's room"), int32(Drops.X), 0);
		TestEqual(Case + TEXT(": boxes too big for the grid"), int32(Drops.Y), 0);
		return Map;
	};
	// The crossing at (X, 0): what the queries find on the first road, beside it, in the crossing's north-east corner, in its middle and on
	// its east and north arms.
	auto Crossing = [&](const FString& Case, double X)
	{
		const FRoadMapGpu* Map = Held(Case);
		if (!Map) return;
		constexpr double Off = 300.0;
		constexpr double Corner = 800.0;
		const TArray<FRoadMapAnswer> A = Map->QueryForTest({
			Query(3000.0, 0.0, 3000.0),
			Query(3000.0, Half + Off, 3000.0),
			Query(3000.0, -Half - Off, 3000.0),
			Query(X + Half + Corner, Half + Corner, 5000.0),
			Query(X, 0.0, 3000.0),
			Query(X + 3000.0, 0.0, 3000.0),
			Query(X, 3000.0, 3000.0) });
		if (!TestEqual(Case + TEXT(": answers"), A.Num(), 7)) return;
		TestTrue(Case + TEXT(": on the first road"), A[0].OnRoad != RoadMapNone);
		TestTrue(Case + FString::Printf(TEXT(": on the first road, its edge %.2f cm away (half its width: %.2f)"), -A[0].Dist, Half), FMath::IsNearlyEqual(A[0].Dist, -Half, 5.0));
		TestTrue(Case + FString::Printf(TEXT(": on the first road, its surface at %.2f cm"), A[0].SurfaceZ), FMath::Abs(A[0].SurfaceZ) < 60.0);
		for (int32 I = 1; I <= 2; I++)
		{
			const FString Side = Case + (I == 1 ? TEXT(": north of the first road") : TEXT(": south of the first road"));
			const double EdgeY = I == 1 ? Half : -Half;
			TestTrue(Side + TEXT(": off the roads"), A[I].OnRoad == RoadMapNone);
			TestTrue(Side + FString::Printf(TEXT(": %.2f cm from its edge (%.0f)"), A[I].Dist, Off), FMath::IsNearlyEqual(A[I].Dist, Off, 3.0));
			TestTrue(Side + FString::Printf(TEXT(": the edge's nearest point (%.2f, %.2f)"), A[I].Foot.X, A[I].Foot.Y), FMath::Abs(A[I].Foot.Y - EdgeY) < 3.0 && FMath::Abs(A[I].Foot.X - 3000.0) < 5.0);
			TestTrue(Side + TEXT(": the edge is the first road's"), A[I].Road == A[0].OnRoad);
		}
		TestTrue(Case + TEXT(": the corner: off the roads"), A[3].OnRoad == RoadMapNone && A[3].Dist > 0.0);
		TestTrue(Case + TEXT(": the corner: a junction nearest"), A[3].Junction != RoadMapNone);
		TestEqual(Case + TEXT(": the corner: the junction's roads"), A[3].JunctionRoads, 4);
		const double ToMiddle = FVector2D(Half + Corner, Half + Corner).Size();
		TestTrue(Case + FString::Printf(TEXT(": the corner: %.1f cm from the junction (%.1f)"), A[3].JunctionDist, ToMiddle), FMath::IsNearlyEqual(A[3].JunctionDist, ToMiddle, 5.0));
		TestTrue(Case + TEXT(": the east arm is on the right"), A[5].OnRoad != RoadMapNone && Slot(A[3].CornerRight) == A[5].OnRoad);
		TestTrue(Case + TEXT(": the north arm is on the left"), A[6].OnRoad != RoadMapNone && Slot(A[3].CornerLeft) == A[6].OnRoad);
		TestTrue(Case + TEXT(": the middle: on a road"), A[4].OnRoad != RoadMapNone);
		TestTrue(Case + FString::Printf(TEXT(": the middle: the same junction, %.2f cm away"), A[4].JunctionDist), A[4].Junction == A[3].Junction && A[4].JunctionDist < 5.0);
		AddInfo(FString::Printf(TEXT("%s: %d roads, %d nodes in the map, %u updates; half width %.1f cm"), *Case, Map->NumRoads(), Map->NumNodes(), Map->NumUpdates(), Half));
	};

	// Whole, then in tiles (a build of everything: the map replaced, its serial on).
	Network->bLocalUpdate = false;
	Network->Rebuild();
	Network->FinishWrites();
	Crossing(TEXT("whole"), 10000.0);
	const FRoadMapSerial WholeSerial = Network->GetRoadMap() ? Network->GetRoadMap()->GetSerial() : 0;
	Network->bLocalUpdate = true;
	Network->Rebuild();
	Network->FinishWrites();
	Crossing(TEXT("tiles"), 10000.0);
	if (const FRoadMapGpu* Map = Network->GetRoadMap()) TestTrue(TEXT("tiles: the map updated again"), Map->GetSerial() > WholeSerial && Map->ChangesSince(WholeSerial).bAll);

	// The second road 40 m east: the crossing with it; nothing of it where it was.
	Across->Spline->SetLocationAtSplinePoint(0, FVector(14000.0, -8000.0, 0.0), ESplineCoordinateSpace::World);
	Across->Spline->SetLocationAtSplinePoint(1, FVector(14000.0, 8000.0, 0.0), ESplineCoordinateSpace::World);
	CSRoadTest::TickBuild(Network);
	Network->FinishWrites();
	Crossing(TEXT("moved"), 14000.0);
	if (const FRoadMapGpu* Map = Network->GetRoadMap())
	{
		const TArray<FRoadMapAnswer> A = Map->QueryForTest({ Query(10000.0, 3000.0, 1500.0), Query(10000.0, 0.0, 1500.0) });
		if (TestEqual(TEXT("moved: answers"), A.Num(), 2))
		{
			TestTrue(TEXT("moved: where the north arm was, no road"), A[0].OnRoad == RoadMapNone && A[0].Dist > 0.0);
			TestTrue(TEXT("moved: where the crossing was, the first road"), A[1].OnRoad != RoadMapNone);
			TestTrue(TEXT("moved: where the crossing was, no junction"), A[1].Junction == RoadMapNone);
		}
	}

	// The second road gone: no junction anywhere.
	Across->Destroy();
	CSRoadTest::TickBuild(Network);
	Network->FinishWrites();
	if (const FRoadMapGpu* Map = Held(TEXT("removed")))
	{
		const TArray<FRoadMapAnswer> A = Map->QueryForTest({ Query(14000.0, 3000.0, 3000.0), Query(14000.0, 0.0, 3000.0) });
		if (TestEqual(TEXT("removed: answers"), A.Num(), 2))
		{
			TestTrue(TEXT("removed: where the north arm was, no road"), A[0].OnRoad == RoadMapNone && A[0].Dist > 0.0);
			TestTrue(TEXT("removed: on the first road"), A[1].OnRoad != RoadMapNone);
			TestTrue(TEXT("removed: no junction"), A[0].Junction == RoadMapNone && A[1].Junction == RoadMapNone);
		}
	}
	return true;
}

// On two T junctions (one of a curved road), a skewed crossing and the roads between, at every point of a 2 m grid over them and of 0.5 m
// grids round the junctions:
//  - against the map's own curves (read back, taken on the CPU at 256 steps and refined): whether the point is on a road and how far the
//    nearest outer edge is, within 2.5 cm (the shader's chords are within 2 cm of the curves). A point off the roads on the GPU and on them
//    here is wrong wherever it is but within that of an outer edge, so a crack between two strips that share a curve shows.
//  - against the ground's take on the roads (UpdateGroundShapes: the same strips and edges, a metre a sample, merged within 2 cm of straight):
//    the same, within 7 cm (a metre's chord of a 3 m corner arc stands off it by 4 cm), the CPU's quads allowed their own cracks.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadMapGroundTest, "PCGPlugins.CSRoadNet.City.RoadMapGround",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadMapGroundTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->bBuildGround = true;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	const TArray<FString> Prefabs = ACSRoadNetworkActor::RoadPrefabNames(Network);
	const FString Small = Prefabs.Contains(TEXT("Small Road")) ? TEXT("Small Road") : TEXT("Medium Road");
	auto AddRoad = [&](const FString& Prefab, const TArray<FVector>& Points, bool bCurved)
	{
		ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
		if (!Road) return Road;
		Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
		Road->Spline->Prefab = Prefab;
		Road->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::World);
		for (int32 I = 0; I < Points.Num(); I++) Road->Spline->SetSplinePointType(I, bCurved ? ESplinePointType::Curve : ESplinePointType::Linear, I + 1 == Points.Num());
		return Road;
	};
	const bool bRoads = AddRoad(TEXT("Medium Road"), { FVector(0.0, 0.0, 0.0), FVector(20000.0, 0.0, 0.0) }, false)
		&& AddRoad(Small, { FVector(8000.0, 0.0, 0.0), FVector(8000.0, 9000.0, 0.0) }, false)
		// A skewed crossing (straight: a curved spline crossing another is not made a junction), and a curved road ending on the first.
		&& AddRoad(TEXT("Medium Road"), { FVector(13000.0, -8000.0, 0.0), FVector(19000.0, 7000.0, 0.0) }, false)
		&& AddRoad(Small, { FVector(1000.0, -8000.0, 0.0), FVector(3000.0, -4500.0, 0.0), FVector(4000.0, 0.0, 0.0) }, true);
	if (!TestTrue(TEXT("roads"), bRoads)) return false;
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("road map"), Map)) return false;
	TestEqual(TEXT("the map's roads"), Map->NumRoads(), Network->NumRoads);
	TArray<CSCity::FGroundSurface> Surfaces;
	TArray<CSCity::FGroundBorder> Borders;
	if (!TestTrue(TEXT("the ground's road shapes"), Network->GroundShapesForTest(Surfaces, Borders)) || !TestTrue(TEXT("some"), Surfaces.Num() > 0 && Borders.Num() > 0)) return false;

	TArray<FVector2D> Points;
	for (double X = -1000.0; X <= 21000.0; X += 200.0) for (double Y = -9000.0; Y <= 9000.0; Y += 200.0) Points.Add(FVector2D(X, Y));
	for (const FVector2D& Junction : { FVector2D(4000.0, 0.0), FVector2D(8000.0, 0.0), FVector2D(16200.0, 0.0) })
	{
		for (double X = -3000.0; X <= 3000.0; X += 50.0) for (double Y = -3000.0; Y <= 3000.0; Y += 50.0) Points.Add(Junction + FVector2D(X + 7.0, Y + 3.0));
	}
	// As GroundInTriangle (CSCityGroundQuery.ush), in doubles.
	auto InTriangle = [](const FVector2D& P, const FVector& A, const FVector& B, const FVector& C)
	{
		const FVector2D V0(B.X - A.X, B.Y - A.Y);
		const FVector2D V1(C.X - A.X, C.Y - A.Y);
		const FVector2D V2(P.X - A.X, P.Y - A.Y);
		const double Den = V0.X * V1.Y - V1.X * V0.Y;
		if (FMath::Abs(Den) < 1e-2) return false;
		const double U = (V2.X * V1.Y - V1.X * V2.Y) / Den;
		const double V = (V0.X * V2.Y - V2.X * V0.Y) / Den;
		return U >= -1e-5 && V >= -1e-5 && U + V <= 1.0 + 1e-5;
	};
	auto OnRoad = [&](const FVector2D& P)
	{
		for (const CSCity::FGroundSurface& S : Surfaces) if (InTriangle(P, S.P[0], S.P[1], S.P[2]) || InTriangle(P, S.P[0], S.P[2], S.P[3])) return true;
		return false;
	};
	auto EdgeDist = [&](const FVector2D& P)
	{
		double Best = 1e9;
		for (const CSCity::FGroundBorder& B : Borders) Best = FMath::Min(Best, FVector2D::Distance(P, FMath::ClosestPointOnSegment2D(P, FVector2D(B.A), FVector2D(B.B))));
		return Best;
	};
	constexpr double Reach = 3000.0;
	TArray<FRoadMapQuery> Queries;
	for (const FVector2D& P : Points)
	{
		FRoadMapQuery Query;
		Query.Point = P;
		Query.Reach = Reach;
		Queries.Add(Query);
	}
	const TArray<FRoadMapAnswer> A = Map->QueryForTest(Queries);
	if (!TestEqual(TEXT("answers"), A.Num(), Points.Num())) return false;

	// The map's own curves as the GPU holds them (world cm), and the exact answers from them: the nearest outer edge (256 steps, the best
	// refined by thirds) and whether a point is on a strip (256 steps a strip, every strip at the same: no cracks of its own).
	struct FExactCurve
	{
		FVector2D P[4];
		FBox2D Box = FBox2D(ForceInit);
	};
	struct FExactRoad
	{
		uint32 Flags = 0;
		FBox2D Box = FBox2D(ForceInit);
		FExactCurve Curves[15];
	};
	TArray<FExactRoad> Exact;
	{
		const TArray<FVector4f> Records = Map->ReadRoadsForTest();
		const FVector2D Origin = Map->GetOrigin();
		for (int32 Slot = 0; (Slot + 1) * int32(RoadMapRoadStride) <= Records.Num(); Slot++)
		{
			const FVector4f* R = &Records[Slot * RoadMapRoadStride];
			uint32 Flags;
			FMemory::Memcpy(&Flags, &R[0].X, 4);
			if ((Flags & RoadMapFlag::Valid) == 0) continue;
			FExactRoad& Road = Exact.AddDefaulted_GetRef();
			Road.Flags = Flags;
			Road.Box = FBox2D(FVector2D(R[1].X, R[1].Y) + Origin, FVector2D(R[1].Z, R[1].W) + Origin);
			for (int32 K = 0; K < 15; K++)
			{
				const FVector4f& A0 = R[3 + K * 3];
				const FVector4f& A1 = R[4 + K * 3];
				const FVector4f& A2 = R[5 + K * 3];
				FExactCurve& C = Road.Curves[K];
				C.P[0] = FVector2D(A0.X, A0.Y) + Origin;
				C.P[1] = FVector2D(A0.W, A1.X) + Origin;
				C.P[2] = FVector2D(A1.Z, A1.W) + Origin;
				C.P[3] = FVector2D(A2.Y, A2.Z) + Origin;
				for (const FVector2D& Q : C.P) C.Box += Q;
			}
		}
	}
	static const int32 StripCurves[12][2] = { { 1, 2 }, { 3, 4 }, { 5, 6 }, { 7, 8 }, { 6, 9 }, { 9, 7 }, { 6, 7 }, { 10, 11 }, { 12, 13 }, { 11, 14 }, { 14, 12 }, { 11, 12 } };
	static const int32 BorderCurves[8] = { 1, 2, 3, 4, 5, 8, 10, 13 };
	auto Within = [](const FBox2D& Box, const FVector2D& P, double Margin) { return P.X >= Box.Min.X - Margin && P.Y >= Box.Min.Y - Margin && P.X <= Box.Max.X + Margin && P.Y <= Box.Max.Y + Margin; };
	auto PointOn = [](const FExactCurve& C, double T)
	{
		const double U = 1.0 - T;
		return C.P[0] * (U * U * U) + C.P[1] * (3.0 * U * U * T) + C.P[2] * (3.0 * U * T * T) + C.P[3] * (T * T * T);
	};
	auto ExactEdge = [&](const FVector2D& P)
	{
		double Best = 1e9;
		for (const FExactRoad& Road : Exact)
		{
			if (!Within(Road.Box, P, FMath::Min(Best, Reach))) continue;
			for (int32 B = 0; B < 8; B++)
			{
				if (((Road.Flags >> (20 + B)) & 1u) == 0u) continue;
				const FExactCurve& C = Road.Curves[BorderCurves[B]];
				if (!Within(C.Box, P, FMath::Min(Best, Reach))) continue;
				constexpr int32 N = 256;
				int32 BestK = 0;
				double BestD = 1e30;
				for (int32 K = 0; K <= N; K++)
				{
					const double D = FVector2D::DistSquared(P, PointOn(C, double(K) / N));
					if (D < BestD)
					{
						BestD = D;
						BestK = K;
					}
				}
				double Lo = FMath::Max(0.0, double(BestK - 1) / N);
				double Hi = FMath::Min(1.0, double(BestK + 1) / N);
				for (int32 Round = 0; Round < 40; Round++)
				{
					const double M1 = Lo + (Hi - Lo) / 3.0;
					const double M2 = Hi - (Hi - Lo) / 3.0;
					if (FVector2D::DistSquared(P, PointOn(C, M1)) < FVector2D::DistSquared(P, PointOn(C, M2))) Hi = M2;
					else Lo = M1;
				}
				Best = FMath::Min(Best, FMath::Min(FMath::Sqrt(BestD), FVector2D::Distance(P, PointOn(C, 0.5 * (Lo + Hi)))));
			}
		}
		return Best;
	};
	auto InTriangle2 = [&InTriangle](const FVector2D& P, const FVector2D& A2, const FVector2D& B2, const FVector2D& C2) { return InTriangle(P, FVector(A2, 0.0), FVector(B2, 0.0), FVector(C2, 0.0)); };
	auto ExactOn = [&](const FVector2D& P)
	{
		for (const FExactRoad& Road : Exact)
		{
			if (!Within(Road.Box, P, 0.0)) continue;
			for (int32 S = 0; S < 12; S++)
			{
				if (((Road.Flags >> (8 + S)) & 1u) == 0u) continue;
				const FExactCurve& L = Road.Curves[StripCurves[S][0]];
				const FExactCurve& R = Road.Curves[StripCurves[S][1]];
				FBox2D Box = L.Box;
				Box += R.Box;
				if (!Within(Box, P, 0.0)) continue;
				constexpr int32 N = 256;
				FVector2D L0 = L.P[0];
				FVector2D R0 = R.P[0];
				for (int32 K = 1; K <= N; K++)
				{
					const FVector2D L1 = PointOn(L, double(K) / N);
					const FVector2D R1 = PointOn(R, double(K) / N);
					if (InTriangle2(P, L0, R0, R1) || InTriangle2(P, L0, R1, L1)) return true;
					L0 = L1;
					R0 = R1;
				}
			}
		}
		return false;
	};
	// How near a point is to any edge of the ground's quads (their own seams, where their chords may leave cracks).
	auto GroundSeam = [&](const FVector2D& P)
	{
		double Best = 1e9;
		for (const CSCity::FGroundSurface& S : Surfaces)
		{
			for (int32 K = 0; K < 4; K++) Best = FMath::Min(Best, FVector2D::Distance(P, FMath::ClosestPointOnSegment2D(P, FVector2D(S.P[K]), FVector2D(S.P[(K + 1) % 4]))));
		}
		return Best;
	};

	int32 On = 0;
	int32 Compared = 0;
	int32 ExactSide = 0;
	int32 ExactDist = 0;
	int32 GroundSide = 0;
	int32 GroundDist = 0;
	double ExactMax = 0.0;
	double GroundMax = 0.0;
	TArray<FString> Odd;
	for (int32 I = 0; I < Points.Num(); I++)
	{
		const FVector2D& P = Points[I];
		const bool bGpuOn = A[I].OnRoad != RoadMapNone;
		const double Gpu = A[I].Road == RoadMapNone ? 1e9 : FMath::Abs(A[I].Dist);
		const double ExactNear = ExactEdge(P);
		const bool bExactOn = ExactOn(P);
		const double GroundNear = EdgeDist(P);
		const bool bGroundOn = OnRoad(P);
		On += bExactOn ? 1 : 0;
		bool bOdd = false;
		if (bExactOn != bGpuOn && ExactNear > 2.5)
		{
			bOdd = true;
			if (ExactSide++ < 8) AddError(FString::Printf(TEXT("(%.0f, %.0f): on a road %d by the map's curves, %d on the GPU, %.2f cm from an outer edge"), P.X, P.Y, bExactOn, bGpuOn, ExactNear));
		}
		if (ExactNear < Reach - 100.0)
		{
			Compared++;
			const double Error = FMath::Abs(Gpu - ExactNear);
			ExactMax = FMath::Max(ExactMax, Error);
			if (Error > 2.5)
			{
				bOdd = true;
				if (ExactDist++ < 8) AddError(FString::Printf(TEXT("(%.0f, %.0f): the nearest outer edge %.2f cm away by the map's curves, %.2f on the GPU"), P.X, P.Y, ExactNear, Gpu));
			}
		}
		// The ground's quads on and the GPU off: wrong but at an outer edge. The other way: the ground's own cracks, along its quads' seams.
		const bool bGroundWrong = bGroundOn != bGpuOn && GroundNear > 7.0 && (bGroundOn || GroundSeam(P) > 7.0);
		if (bGroundWrong)
		{
			bOdd = true;
			if (GroundSide++ < 8) AddError(FString::Printf(TEXT("(%.0f, %.0f): on a road %d by the ground's quads, %d on the GPU, %.2f cm from an outer edge"), P.X, P.Y, bGroundOn, bGpuOn, GroundNear));
		}
		if (GroundNear < Reach - 100.0)
		{
			const double Error = FMath::Abs(Gpu - GroundNear);
			GroundMax = FMath::Max(GroundMax, Error);
			if (Error > 7.0)
			{
				bOdd = true;
				if (GroundDist++ < 8) AddError(FString::Printf(TEXT("(%.0f, %.0f): the nearest outer edge %.2f cm away by the ground's edges, %.2f on the GPU"), P.X, P.Y, GroundNear, Gpu));
			}
		}
		if (bOdd) Odd.Add(FString::Printf(TEXT("point,%.2f,%.2f,%d,%d,%d,%.2f,%.2f,%.2f,%d"), P.X, P.Y, bExactOn, bGroundOn, bGpuOn, ExactNear, GroundNear, Gpu, int32(A[I].OnRoad)));
	}
	TestEqual(TEXT("points on the other side of a road's edge than the map's curves have them"), ExactSide, 0);
	TestEqual(TEXT("points with another distance to the roads' edges than the map's curves give"), ExactDist, 0);
	TestEqual(TEXT("points on the other side of a road's edge than the ground's quads have them"), GroundSide, 0);
	TestEqual(TEXT("points with another distance to the roads' edges than the ground's edges give"), GroundDist, 0);
	// What went wrong, for a look: the ground's quads and edges, the map's curves (world cm) and the points that differ.
	if (Odd.Num() > 0)
	{
		FString Dump;
		for (const CSCity::FGroundSurface& S : Surfaces) Dump += FString::Printf(TEXT("quad,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f\n"), S.P[0].X, S.P[0].Y, S.P[1].X, S.P[1].Y, S.P[2].X, S.P[2].Y, S.P[3].X, S.P[3].Y);
		for (const CSCity::FGroundBorder& B : Borders) Dump += FString::Printf(TEXT("border,%.2f,%.2f,%.2f,%.2f\n"), B.A.X, B.A.Y, B.B.X, B.B.Y);
		for (int32 R = 0; R < Exact.Num(); R++)
		{
			Dump += FString::Printf(TEXT("road,%d,%u"), R, Exact[R].Flags);
			for (const FExactCurve& C : Exact[R].Curves) for (const FVector2D& Q : C.P) Dump += FString::Printf(TEXT(",%.2f,%.2f"), Q.X, Q.Y);
			Dump += TEXT("\n");
		}
		for (const FString& Line : Odd) Dump += Line + TEXT("\n");
		const FString Path = FPaths::ProjectSavedDir() / TEXT("CSRoadMap/RoadMapGround.csv");
		FFileHelper::SaveStringToFile(Dump, *Path);
		AddInfo(FString::Printf(TEXT("dumped to %s"), *FPaths::ConvertRelativePathToFull(Path)));
	}
	TestTrue(TEXT("some points on roads"), On > 1000);
	AddInfo(FString::Printf(TEXT("%d points, %d on roads, %d within reach of an edge: largest difference %.2f cm from the map's curves, %.2f from the ground's edges; %d surface quads and %d edge pieces on the CPU; %d roads, %d nodes in the map"),
		Points.Num(), On, Compared, ExactMax, GroundMax, Surfaces.Num(), Borders.Num(), Map->NumRoads(), Map->NumNodes()));

	// The T (the small road ending on the first: three roads), the skewed crossing (four, where the line from (130, -80) m to (190, 70) m
	// meets y = 0) and the curved road's T.
	const TArray<FRoadMapAnswer> J = Map->QueryForTest({ FRoadMapQuery{ FVector2D(8000.0, 0.0), 1500.0 }, FRoadMapQuery{ FVector2D(16200.0, 0.0), 1500.0 }, FRoadMapQuery{ FVector2D(4000.0, 0.0), 1500.0 } });
	if (TestEqual(TEXT("junction answers"), J.Num(), 3))
	{
		TestEqual(TEXT("the T: its roads"), J[0].JunctionRoads, 3);
		TestTrue(TEXT("the T: where the roads meet"), J[0].JunctionDist < 5.0);
		TestEqual(TEXT("the crossing: its roads"), J[1].JunctionRoads, 4);
		TestTrue(TEXT("the crossing: where the roads meet"), J[1].JunctionDist < 5.0);
		TestEqual(TEXT("the curved road's T: its roads"), J[2].JunctionRoads, 3);
		TestTrue(TEXT("the curved road's T: where the roads meet"), J[2].JunctionDist < 5.0);
		AddInfo(FString::Printf(TEXT("the junctions %.1f, %.1f and %.1f cm from where the roads meet"), J[0].JunctionDist, J[1].JunctionDist, J[2].JunctionDist));
	}
	const FUintVector2 Drops = Map->DropsForTest();
	TestEqual(TEXT("items past the grid's room"), int32(Drops.X), 0);
	TestEqual(TEXT("boxes too big for the grid"), int32(Drops.Y), 0);
	return true;
}

#endif
