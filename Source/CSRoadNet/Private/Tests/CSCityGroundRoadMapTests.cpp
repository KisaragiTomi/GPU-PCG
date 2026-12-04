#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/SplineComponent.h"
#include "Containers/Ticker.h"
#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityGroundKit.h"
#include "CSCityGroundRoads.h"
#include "CSMeshWrite.h"
#include "CSRoadMapCpu.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"

// The ground on a network taking its roads from the road map (CityEditGpu C3, P2; CSCity.GroundRoadMap 1, which these tests set and put back
// until the main session makes it the default): its cut at a junction's small corners, an edit's one write after the map's update, which tiles
// the map's changes have looked at, the height map's fill from the map's mirror, and the rows against the map.

namespace
{
using namespace CSCity;

// A console variable set for a test, as it was after: CSCity.GroundRoadMap 1 for every test here; the terraces' cut by the roads off where a
// test counts the ground's writes (a cut that moves cells has the tiles over them written again, CSCityGround.h).
struct FCSCityGroundRoadMapTests_Switch
{
	IConsoleVariable* Var = nullptr;
	int32 Was = 0;

	FCSCityGroundRoadMapTests_Switch(const TCHAR* Name, int32 Value)
		: Var(IConsoleManager::Get().FindConsoleVariable(Name))
	{
		Was = Var ? Var->GetInt() : 0;
		Set(Value);
	}
	~FCSCityGroundRoadMapTests_Switch()
	{
		Set(Was);
	}
	void Set(int32 Value) const
	{
		if (Var) Var->Set(Value, ECVF_SetByCode);
	}
};

// A network building the ground, no building standing (every plot vacant).
ACSRoadNetworkActor* CSCityGroundRoadMapTests_Network(UWorld* World)
{
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!Network) return nullptr;
	Network->bLocalUpdate = true;
	Network->TileSize = 64.0f;
	Network->bBatchBuildings = true;
	Network->bBuildGround = true;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->Lots.Vacancy = 1.0f;
	return Network;
}

ACSRoadSplineActor* CSCityGroundRoadMapTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FString& Prefab, const TArray<FVector>& Points, bool bCurved = false)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = Prefab;
	Road->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::World);
	for (int32 I = 0; I < Points.Num(); I++) Road->Spline->SetSplinePointType(I, bCurved ? ESplinePointType::Curve : ESplinePointType::Linear, I + 1 == Points.Num());
	return Road;
}

FString CSCityGroundRoadMapTests_Small(const ACSRoadNetworkActor* Network)
{
	const TArray<FString> Prefabs = ACSRoadNetworkActor::RoadPrefabNames(Network);
	return Prefabs.Contains(TEXT("Small Road")) ? TEXT("Small Road") : TEXT("Medium Road");
}

// How far a world point is from the nearest outer edge of the mirror's ground roads (not bridges, viaducts or tunnels), on their exact curves:
// 256 steps, the best refined by thirds (as City.RoadMapGround's); 1e9 past Reach.
double CSCityGroundRoadMapTests_EdgeDist(const CSRoad::FRoadMapMirror& Mirror, const FVector2D& P, double Reach)
{
	using namespace CSRoad;
	double Best = 1e9;
	for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++)
	{
		const FVector4f* Record = RoadMapRecordCpu(Mirror, Slot);
		if (!Record) continue;
		const uint32 Flags = RoadMapFlagsCpu(Record);
		if ((Flags & RoadMapFlag::Valid) == 0u || (Flags & (RoadMapFlag::Elevated | RoadMapFlag::Tunnel)) != 0u) continue;
		const FBox2D Box(FVector2D(Record[1].X, Record[1].Y) + Mirror.Origin, FVector2D(Record[1].Z, Record[1].W) + Mirror.Origin);
		if (!Box.ExpandBy(FMath::Min(Best, Reach)).IsInside(P)) continue;
		for (uint32 Border = 0; Border < RoadMapBorders; Border++)
		{
			if ((Flags & (1u << (RoadMapBorderShift + Border))) == 0u) continue;
			const FRoadMapCpuCurve K = RoadMapCurveCpu(Record, RoadMapBorderCurveCpu(Border));
			const FVector2D C[4] = { FVector2D(K.A.X, K.A.Y) + Mirror.Origin, FVector2D(K.B.X, K.B.Y) + Mirror.Origin, FVector2D(K.C.X, K.C.Y) + Mirror.Origin, FVector2D(K.D.X, K.D.Y) + Mirror.Origin };
			auto PointOn = [&C](double T)
			{
				const double U = 1.0 - T;
				return C[0] * (U * U * U) + C[1] * (3.0 * U * U * T) + C[2] * (3.0 * U * T * T) + C[3] * (T * T * T);
			};
			constexpr int32 N = 256;
			int32 BestK = 0;
			double BestD = 1e30;
			for (int32 Step = 0; Step <= N; Step++)
			{
				const double D = FVector2D::DistSquared(P, PointOn(double(Step) / N));
				if (D >= BestD) continue;
				BestD = D;
				BestK = Step;
			}
			double Lo = FMath::Max(0.0, double(BestK - 1) / N);
			double Hi = FMath::Min(1.0, double(BestK + 1) / N);
			for (int32 Round = 0; Round < 40; Round++)
			{
				const double M1 = Lo + (Hi - Lo) / 3.0;
				const double M2 = Hi - (Hi - Lo) / 3.0;
				if (FVector2D::DistSquared(P, PointOn(M1)) < FVector2D::DistSquared(P, PointOn(M2))) Hi = M2;
				else Lo = M1;
			}
			Best = FMath::Min(Best, FMath::Min(FMath::Sqrt(BestD), FVector2D::Distance(P, PointOn(0.5 * (Lo + Hi)))));
		}
	}
	return Best;
}

// The highest of the drawn tops a point is in (cm), or none: by the pieces' own corners (as City.Ground's).
TOptional<double> CSCityGroundRoadMapTests_TopIn(const FGroundLayout& Layout, const FVector2D& P)
{
	TOptional<double> Top;
	for (int32 I = 0; I + 4 <= Layout.TopCorners.Num(); I += 4)
	{
		bool bLeft = false;
		bool bRight = false;
		for (int32 K = 0; K < 4; K++)
		{
			const FVector2D A(Layout.TopCorners[I + K]);
			const FVector2D B(Layout.TopCorners[I + (K + 1) % 4]);
			const double Length = FVector2D::Distance(A, B);
			if (Length < 0.01) continue;
			const double Side = FVector2D::CrossProduct(B - A, P - A) / Length;
			bLeft |= Side > 0.01;
			bRight |= Side < -0.01;
		}
		if (!(bLeft && bRight)) Top = FMath::Max(Top.Get(TNumericLimits<double>::Lowest()), Layout.TopCorners[I].Z);
	}
	return Top;
}

// The ground tile at a world point as the network wrote it, its layout made again from what it read (false: none written there).
bool CSCityGroundRoadMapTests_Layout(const ACSRoadNetworkActor& Network, const FVector2D& At, FGroundLayout& Out, FIntPoint* OutKey = nullptr)
{
	const UCSCityGroundKit* Kit = Network.GroundKit ? Network.GroundKit.Get() : UCSCityGroundKit::Default();
	const double TileCm = Network.GroundTileCmInUse();
	const FIntPoint Key(FMath::FloorToInt32(At.X / TileCm), FMath::FloorToInt32(At.Y / TileCm));
	FGroundTile Tile;
	if (!Kit || !Network.GroundTileInputsForTest(Key, true, Tile)) return false;
	Out = LayoutGround(GroundKitShape(*Kit), Tile);
	if (OutKey) *OutKey = Key;
	return true;
}

// Where two reads of a tile's rows part, for the log: the info's words that differ; for the quads and the pieces, the floats that differ, by how
// many ulps at most, the first such row (both reads' values), and whether the same rows came in another order.
FString CSCityGroundRoadMapTests_RowsDiff(const FGroundRoadRowsRead& A, const FGroundRoadRowsRead& B)
{
	FString Out;
	for (int32 W = 0; W < int32(GroundRoadInfoWords); W++) if (A.Info[W] != B.Info[W]) Out += FString::Printf(TEXT(" info[%d] %08x/%08x;"), W, A.Info[W], B.Info[W]);
	auto Bits = [](float Value)
	{
		int32 Word = 0;
		FMemory::Memcpy(&Word, &Value, sizeof(Word));
		return Word;
	};
	auto Show = [](const FVector4f& Row) { return FString::Printf(TEXT("%.9g, %.9g, %.9g, %.9g"), Row.X, Row.Y, Row.Z, Row.W); };
	auto Rows = [&Out, &Bits, &Show](const TCHAR* What, const TArray<FVector4f>& X, const TArray<FVector4f>& Y, int32 Group)
	{
		if (X.Num() != Y.Num())
		{
			Out += FString::Printf(TEXT(" %s: %d/%d rows;"), What, X.Num(), Y.Num());
			return;
		}
		int32 Differ = 0;
		int32 First = INDEX_NONE;
		int64 MostUlps = 0;
		for (int32 I = 0; I < X.Num(); I++)
		{
			for (int32 C = 0; C < 4; C++)
			{
				if (Bits(X[I][C]) == Bits(Y[I][C])) continue;
				Differ++;
				if (First == INDEX_NONE) First = I;
				MostUlps = FMath::Max(MostUlps, FMath::Abs(int64(Bits(X[I][C])) - int64(Bits(Y[I][C]))));
			}
		}
		if (Differ == 0) return;
		// The same rows in another order: each group (a quad's 4 rows, a piece's 2) by its bits, sorted.
		auto Sorted = [&Bits, Group](const TArray<FVector4f>& List)
		{
			TArray<TArray<int32>> Groups;
			for (int32 I = 0; I + Group <= List.Num(); I += Group)
			{
				TArray<int32>& One = Groups.AddDefaulted_GetRef();
				for (int32 R = 0; R < Group; R++) for (int32 C = 0; C < 4; C++) One.Add(Bits(List[I + R][C]));
			}
			Groups.Sort([](const TArray<int32>& P, const TArray<int32>& Q)
			{
				for (int32 K = 0; K < FMath::Min(P.Num(), Q.Num()); K++) if (P[K] != Q[K]) return P[K] < Q[K];
				return P.Num() < Q.Num();
			});
			return Groups;
		};
		const bool bPermuted = Sorted(X) == Sorted(Y);
		Out += FString::Printf(TEXT(" %s: %d floats differ, %lld ulps at most, %s; first row %d (%s) (%s);"), What, Differ, MostUlps, bPermuted ? TEXT("the same rows in another order") : TEXT("not a reordering"),
			First, *Show(X[First]), *Show(Y[First]));
	};
	Rows(TEXT("quads"), A.Surfaces, B.Surfaces, 4);
	Rows(TEXT("pieces"), A.Borders, B.Borders, 2);
	return Out;
}

// Ticks as the editor runs them until the build, the plots, the ground's scans and the writes are done, and the preview too with bPreview.
void CSCityGroundRoadMapTests_Tick(ACSRoadNetworkActor* Network, bool bPreview)
{
	for (int32 Frame = 0; Frame < 3000; Frame++)
	{
		const bool bBusy = Network->IsBuilding() || Network->IsUpdatePending() || Network->IsGroundScanPendingForTest() || Network->IsLotsPendingForTest() || CSMeshWrite::MeshWritesInFlight() > 0
			|| (bPreview && Network->IsPreviewPending());
		if (!bBusy) break;
		Network->Tick(0.0f);
		FTSTicker::GetCoreTicker().Tick(0.0f);
		FlushRenderingCommands();
		FPlatformProcess::Sleep(0.002f);
	}
}
}

// The ground's rows on City.RoadMapGround's roads (two T junctions, one of a curved road, a skewed crossing), tile by tile: the GPU's the CPU
// twin's bit for bit; then, at every point of a 2 m grid and of 1 m grids round the junctions, whether a point is on a road by the rows' quads and
// how far the nearest of their outer edges is, against the map's exact curves (within 2.5 cm: the chords are within 2 cm) and the map's own
// query on the GPU (the same chords: within 2.5 cm; the side only within that of an edge).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundRowsMatchMapTest, "PCGPlugins.CSRoadNet.City.GroundRowsMatchMap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundRowsMatchMapTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	const FCSCityGroundRoadMapTests_Switch On(TEXT("CSCity.GroundRoadMap"), 1);
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityGroundRoadMapTests_Network(World);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const FString Small = CSCityGroundRoadMapTests_Small(Network);
	const bool bRoads = CSCityGroundRoadMapTests_Road(World, Network, TEXT("Medium Road"), { FVector(0.0, 0.0, 0.0), FVector(20000.0, 0.0, 0.0) })
		&& CSCityGroundRoadMapTests_Road(World, Network, Small, { FVector(8000.0, 0.0, 0.0), FVector(8000.0, 9000.0, 0.0) })
		&& CSCityGroundRoadMapTests_Road(World, Network, TEXT("Medium Road"), { FVector(13000.0, -8000.0, 0.0), FVector(19000.0, 7000.0, 0.0) })
		&& CSCityGroundRoadMapTests_Road(World, Network, Small, { FVector(1000.0, -8000.0, 0.0), FVector(3000.0, -4500.0, 0.0), FVector(4000.0, 0.0, 0.0) }, true);
	if (!TestTrue(TEXT("roads"), bRoads)) return false;
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("road map"), Map) || !TestTrue(TEXT("its mirror"), Map->CatchUpMirror())) return false;
	const FRoadMapMirror& Mirror = Map->GetMirror();
	// The twin reads the mirror: its records the GPU's, bit for bit (as City.RoadMapSynthetic checks).
	{
		const TArray<FVector4f> Records = Map->ReadRoadsForTest();
		int32 Slots = 0;
		for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++)
		{
			const int32 At = int32(Slot * RoadMapRoadStride);
			if (At + int32(RoadMapRoadStride) > Records.Num() || At + int32(RoadMapRoadStride) > Mirror.Roads.Num()) break;
			Slots += FMemory::Memcmp(&Records[At], &Mirror.Roads[At], RoadMapRoadStride * sizeof(FVector4f)) == 0 ? 0 : 1;
		}
		TestEqual(TEXT("the mirror's records the GPU's"), Slots, 0);
	}

	// Each tile's rows (the GPU's against the twin's), by the tile a point is in.
	const double TileCm = Network->GroundTileCmInUse();
	TMap<FIntPoint, FGroundRoadRowsRead> Rows;
	int32 Twins = 0;
	auto RowsAt = [&](const FVector2D& P) -> const FGroundRoadRowsRead*
	{
		const FIntPoint Key(FMath::FloorToInt32(P.X / TileCm), FMath::FloorToInt32(P.Y / TileCm));
		if (const FGroundRoadRowsRead* Found = Rows.Find(Key)) return Found;
		FGroundRoadRowsRead Gpu;
		FGroundRoadRowsRead Cpu;
		if (!Network->GroundRoadRowsForTest(Key, Gpu, &Cpu)) return nullptr;
		const bool bSame = Gpu.Surfaces.Num() == Cpu.Surfaces.Num() && Gpu.Borders.Num() == Cpu.Borders.Num() && FMemory::Memcmp(Gpu.Info, Cpu.Info, sizeof(Gpu.Info)) == 0
			&& FMemory::Memcmp(Gpu.Surfaces.GetData(), Cpu.Surfaces.GetData(), Gpu.Surfaces.Num() * sizeof(FVector4f)) == 0
			&& FMemory::Memcmp(Gpu.Borders.GetData(), Cpu.Borders.GetData(), Gpu.Borders.Num() * sizeof(FVector4f)) == 0;
		if (!bSame && Twins++ < 4) AddError(FString::Printf(TEXT("tile (%d, %d): the GPU's rows not the CPU twin's (%d/%d quads, %d/%d pieces):%s"), Key.X, Key.Y, Gpu.Surfaces.Num() / 4, Cpu.Surfaces.Num() / 4,
			Gpu.Borders.Num() / 2, Cpu.Borders.Num() / 2, *CSCityGroundRoadMapTests_RowsDiff(Gpu, Cpu)));
		return &Rows.Add(Key, MoveTemp(Gpu));
	};
	auto Middle = [TileCm](const FVector2D& P) { return GroundTileMiddle(FIntPoint(FMath::FloorToInt32(P.X / TileCm), FMath::FloorToInt32(P.Y / TileCm)), TileCm); };

	TArray<FVector2D> Points;
	for (double X = -1000.0; X <= 21000.0; X += 200.0) for (double Y = -9000.0; Y <= 9000.0; Y += 200.0) Points.Add(FVector2D(X + 3.0, Y + 7.0));
	for (const FVector2D& Junction : { FVector2D(4000.0, 0.0), FVector2D(8000.0, 0.0), FVector2D(16200.0, 0.0) })
	{
		for (double X = -2000.0; X <= 2000.0; X += 100.0) for (double Y = -2000.0; Y <= 2000.0; Y += 100.0) Points.Add(Junction + FVector2D(X + 7.0, Y + 3.0));
	}
	TArray<FRoadMapQuery> Queries;
	for (const FVector2D& P : Points)
	{
		FRoadMapQuery Query;
		Query.Point = P;
		Query.Reach = 3000.0;
		Queries.Add(Query);
	}
	const TArray<FRoadMapAnswer> A = Map->QueryForTest(Queries);
	if (!TestEqual(TEXT("answers"), A.Num(), Points.Num())) return false;
	int32 Compared = 0;
	int32 SideOff = 0;
	int32 ExactOff = 0;
	int32 QueryOff = 0;
	double ExactMax = 0.0;
	double QueryMax = 0.0;
	for (int32 I = 0; I < Points.Num(); I++)
	{
		const FVector2D& P = Points[I];
		const FGroundRoadRowsRead* Tile = RowsAt(P);
		if (!Tile) continue;
		const FVector2f Q(P - Middle(P));
		bool bOn = false;
		for (int32 R = 0; R + 4 <= Tile->Surfaces.Num() && !bOn; R += 4)
		{
			const FVector4f* C = &Tile->Surfaces[R];
			float Z = 0.0f;
			bOn = RoadMapInTriangleCpu(Q, FVector3f(C[0]), FVector3f(C[1]), FVector3f(C[2]), Z) || RoadMapInTriangleCpu(Q, FVector3f(C[0]), FVector3f(C[2]), FVector3f(C[3]), Z);
		}
		double Near = 1e9;
		const FVector2D QD(Q);
		for (int32 R = 0; R + 2 <= Tile->Borders.Num(); R += 2)
		{
			const FVector2D B0(Tile->Borders[R].X, Tile->Borders[R].Y);
			const FVector2D B1(Tile->Borders[R + 1].X, Tile->Borders[R + 1].Y);
			Near = FMath::Min(Near, FVector2D::Distance(QD, FMath::ClosestPointOnSegment2D(QD, B0, B1)));
		}
		const double Exact = CSCityGroundRoadMapTests_EdgeDist(Mirror, P, 1500.0);
		const bool bQueryOn = A[I].OnRoad != RoadMapNone;
		const double Query = A[I].Road == RoadMapNone ? 1e9 : FMath::Abs(A[I].Dist);
		if (bOn != bQueryOn && FMath::Min(Near, Exact) > 2.5 && SideOff++ < 8) AddError(FString::Printf(TEXT("(%.0f, %.0f): on a road %d by the rows, %d by the map's query, %.2f cm from an edge"), P.X, P.Y, bOn, bQueryOn, Exact));
		if (Exact > 1000.0) continue;
		Compared++;
		ExactMax = FMath::Max(ExactMax, FMath::Abs(Near - Exact));
		QueryMax = FMath::Max(QueryMax, FMath::Abs(Near - Query));
		if (FMath::Abs(Near - Exact) > 2.5 && ExactOff++ < 8) AddError(FString::Printf(TEXT("(%.0f, %.0f): the rows' nearest outer edge %.2f cm away, the exact curves' %.2f"), P.X, P.Y, Near, Exact));
		if (FMath::Abs(Near - Query) > 2.5 && QueryOff++ < 8) AddError(FString::Printf(TEXT("(%.0f, %.0f): the rows' nearest outer edge %.2f cm away, the map's query's %.2f"), P.X, P.Y, Near, Query));
	}
	AddInfo(FString::Printf(TEXT("%d tiles, %d points, %d within 10 m of an edge: the rows' distance off the exact curves' by %.3f cm at most, off the query's by %.3f"), Rows.Num(), Points.Num(), Compared, ExactMax, QueryMax));
	TestEqual(TEXT("tiles whose GPU rows are not the twin's"), Twins, 0);
	TestEqual(TEXT("points on the other side of an edge than the map's query has them"), SideOff, 0);
	TestEqual(TEXT("points with another distance to the edges than the exact curves give"), ExactOff, 0);
	TestEqual(TEXT("points with another distance to the edges than the map's query gives"), QueryOff, 0);
	return true;
}

// A T of a medium and a small road, the height map filled from the roads and then raised 150 cm all over: round the junction's small corners
// every face of the ground's cut lies on the map's outer edges (each end and middle within 2 cm of the exact curves), the top 3 cm behind each
// and none 3 cm in front of it (on the road).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundCutCornerTest, "PCGPlugins.CSRoadNet.City.GroundCutCorner",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundCutCornerTest::RunTest(const FString& Parameters)
{
	const FCSCityGroundRoadMapTests_Switch On(TEXT("CSCity.GroundRoadMap"), 1);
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
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityGroundRoadMapTests_Network(World);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const FVector2D Junction(8000.0, 0.0);
	const bool bRoads = CSCityGroundRoadMapTests_Road(World, Network, TEXT("Medium Road"), { FVector(0.0, 0.0, 0.0), FVector(16000.0, 0.0, 0.0) })
		&& CSCityGroundRoadMapTests_Road(World, Network, CSCityGroundRoadMapTests_Small(Network), { FVector(Junction, 0.0), FVector(8000.0, 9000.0, 0.0) });
	if (!TestTrue(TEXT("roads"), bRoads)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Network->Rebuild();
	Network->FinishWrites();
	Network->FillGroundHeightMap();
	TestEqual(TEXT("filled: error"), Network->LastError, FString());
	Field->SetTerraceInBox(FVector2D(-4000.0, -6000.0), FVector2D(20000.0, 13000.0), 150.0f);
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("road map"), Map) || !TestTrue(TEXT("its mirror"), Map->CatchUpMirror())) return false;
	// The corners are north of the long road, in the tile north-east of the junction's point.
	FGroundLayout Layout;
	if (!TestTrue(TEXT("the junction's tile written"), CSCityGroundRoadMapTests_Layout(*Network, Junction + FVector2D(200.0, 200.0), Layout))) return false;
	int32 Near = 0;
	int32 Off = 0;
	int32 Sides = 0;
	double Most = 0.0;
	for (const FGroundEdgePiece& Wall : Layout.EdgeWalls)
	{
		const FVector2D Mid = 0.5 * (Wall.A + Wall.B);
		if (FVector2D::Distance(Mid, Junction) > 2500.0) continue;
		Near++;
		for (const FVector2D& P : { Wall.A, Wall.B, Mid })
		{
			const double Dist = CSCityGroundRoadMapTests_EdgeDist(Map->GetMirror(), P, 500.0);
			Most = FMath::Max(Most, Dist);
			if (Dist > 2.05 && Off++ < 8) AddError(FString::Printf(TEXT("a face's point (%.1f, %.1f) %.2f cm off the roads' outer edges"), P.X, P.Y, Dist));
		}
		if (FVector2D::Distance(Wall.A, Wall.B) < 10.0) continue;
		const FVector2D Facing = Wall.Facing.GetSafeNormal();
		const bool bBehind = CSCityGroundRoadMapTests_TopIn(Layout, Mid - Facing * 3.0).IsSet();
		const bool bFront = CSCityGroundRoadMapTests_TopIn(Layout, Mid + Facing * 3.0).IsSet();
		if ((!bBehind || bFront) && Sides++ < 8) AddError(FString::Printf(TEXT("a face at (%.1f, %.1f): a top 3 cm behind it %d, in front of it %d"), Mid.X, Mid.Y, bBehind, bFront));
	}
	AddInfo(FString::Printf(TEXT("%d faces round the junction, their points %.3f cm at most off the exact outer edges"), Near, Most));
	TestTrue(TEXT("faces round the junction"), Near >= 4);
	TestEqual(TEXT("faces' points more than 2 cm off the exact outer edges"), Off, 0);
	TestEqual(TEXT("faces without the top behind them, or with one in front"), Sides, 0);
	return true;
}

// An edit ticked as the editor runs it: the crossing road moved 3 m, the build's road map updated, and the ground written once, after that, with
// the roads as the map has them (tops exactly where the map has no road, faces on its outer edges); the preview made after it writes nothing and
// has nothing looked at; a look at every tile then finds nothing to write (what was written is the map's ground); a build that waits writes once
// too.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundFollowsRoadMapTest, "PCGPlugins.CSRoadNet.City.GroundFollowsRoadMap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundFollowsRoadMapTest::RunTest(const FString& Parameters)
{
	const FCSCityGroundRoadMapTests_Switch On(TEXT("CSCity.GroundRoadMap"), 1);
	const FCSCityGroundRoadMapTests_Switch NoCut(TEXT("CSCity.TerraceRoadCut"), 0);
	const FCSCityGroundRoadMapTests_Switch NoSquare(TEXT("CSCity.TerraceRoadSquare"), 0);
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
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityGroundRoadMapTests_Network(World);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	ACSRoadSplineActor* Cross = nullptr;
	const bool bRoads = CSCityGroundRoadMapTests_Road(World, Network, TEXT("Medium Road"), { FVector(0.0, 0.0, 0.0), FVector(20000.0, 0.0, 0.0) })
		&& (Cross = CSCityGroundRoadMapTests_Road(World, Network, CSCityGroundRoadMapTests_Small(Network), { FVector(10000.0, -8000.0, 0.0), FVector(10000.0, 8000.0, 0.0) })) != nullptr;
	if (!TestTrue(TEXT("roads"), bRoads)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Network->Rebuild();
	Network->FinishWrites();
	Network->FillGroundHeightMap();
	Field->SetTerraceInBox(FVector2D(-4000.0, -12000.0), FVector2D(24000.0, 12000.0), 150.0f);
	Network->Rebuild();
	Network->FinishWrites();
	CSCityGroundRoadMapTests_Tick(Network, true);
	Network->FinishWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("road map"), Map)) return false;

	// The edit, by ticks: no wait for the GPU in the build.
	Network->MarkGroundForTest();
	const uint64 Before = Map->GetSerial();
	Cross->Spline->SetSplinePoints({ FVector(10300.0, -8000.0, 0.0), FVector(10300.0, 8000.0, 0.0) }, ESplineCoordinateSpace::World);
	Network->RequestRebuild();
	CSCityGroundRoadMapTests_Tick(Network, false);
	Network->FinishWrites();
	TestTrue(TEXT("edit: the road map updated"), Map->GetSerial() != Before);
	TestEqual(TEXT("edit: the ground written once"), Network->GroundWritesSinceMarkForTest(), 1);
	TestEqual(TEXT("edit: that write took the map as it is"), Network->GroundSeenRoadMapForTest(), Map->GetSerial());
	TestTrue(TEXT("edit: the map's changes had tiles looked at"), Network->GroundRoadMapTilesSinceMarkForTest().Num() > 0);
	// The crossing's ground: tops off the roads and none on them, as the map's query says (but within 2.5 cm of an edge); faces on its edges.
	FGroundLayout Layout;
	if (TestTrue(TEXT("edit: the crossing's tile written"), CSCityGroundRoadMapTests_Layout(*Network, FVector2D(10300.0, 3000.0), Layout)) && TestTrue(TEXT("edit: its mirror"), Map->CatchUpMirror()))
	{
		TArray<CSRoad::FRoadMapQuery> Queries;
		for (double X = 9000.0; X <= 11600.0; X += 10.0)
		{
			CSRoad::FRoadMapQuery Query;
			Query.Point = FVector2D(X + 1.0, 3000.0);
			Query.Reach = 3000.0;
			Queries.Add(Query);
		}
		const TArray<CSRoad::FRoadMapAnswer> A = Map->QueryForTest(Queries);
		int32 Wrong = 0;
		for (int32 I = 0; I < A.Num() && I < Queries.Num(); I++)
		{
			if (FMath::Abs(A[I].Dist) <= 2.5) continue;
			const bool bRoad = A[I].OnRoad != CSRoad::RoadMapNone;
			const bool bTop = CSCityGroundRoadMapTests_TopIn(Layout, Queries[I].Point).IsSet();
			if (bRoad == bTop && Wrong++ < 8) AddError(FString::Printf(TEXT("edit: (%.0f, 3000) %s the road and %s a top"), Queries[I].Point.X, bRoad ? TEXT("on") : TEXT("off"), bTop ? TEXT("in") : TEXT("not in")));
		}
		TestEqual(TEXT("edit: tops where the map has a road, or none off it"), Wrong, 0);
		int32 Off = 0;
		for (const FGroundEdgePiece& Wall : Layout.EdgeWalls)
		{
			if (FMath::Abs(0.5 * (Wall.A.X + Wall.B.X) - 10300.0) > 1500.0) continue;
			for (const FVector2D& P : { Wall.A, Wall.B }) if (CSCityGroundRoadMapTests_EdgeDist(Map->GetMirror(), P, 500.0) > 2.05 && Off++ < 8) AddError(FString::Printf(TEXT("edit: a face's end (%.1f, %.1f) off the outer edges"), P.X, P.Y));
		}
		TestEqual(TEXT("edit: faces' ends by the moved road more than 2 cm off its outer edges"), Off, 0);
	}

	// The preview, once edits settle: nothing written, nothing looked at.
	const TSet<FIntPoint> Looked = Network->GroundLookedAtSinceMarkForTest();
	const TMap<FIntPoint, uint64> Hashes = Network->GroundHashesForTest();
	CSCityGroundRoadMapTests_Tick(Network, true);
	Network->FinishWrites();
	TestFalse(TEXT("preview: made"), Network->IsPreviewPending());
	TestEqual(TEXT("preview: no tile looked at more"), Network->GroundLookedAtSinceMarkForTest().Num(), Looked.Num());
	TestTrue(TEXT("preview: none written"), Network->GroundHashesForTest().OrderIndependentCompareEqual(Hashes));

	// What was written is the map's ground: a look at every tile writes none.
	Network->ForgetGroundFieldPartsForTest();
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("every tile looked at: all of them"), Network->GroundTilesLookedAtForTest(), Network->NumGroundTiles);
	TestEqual(TEXT("every tile looked at: none written"), Network->GroundTilesRebuilt, 0);

	// A build that waits: once too.
	Network->MarkGroundForTest();
	Cross->Spline->SetSplinePoints({ FVector(10000.0, -8000.0, 0.0), FVector(10000.0, 8000.0, 0.0) }, ESplineCoordinateSpace::World);
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("waiting: the ground written once"), Network->GroundWritesSinceMarkForTest(), 1);
	TestEqual(TEXT("waiting: with the map as it is"), Network->GroundSeenRoadMapForTest(), Map->GetSerial());
	return true;
}

// Which tiles the map's changes have looked at: a road joined to the east end of a long one (whose key changes with its end node) has the tiles
// all along the long road looked at, those whose rows did not change (its west) not written, every one whose rows changed written; a stroke
// of the field off the roads, and a build that changed nothing, have the map look at none; a whole build (the map replaced, every road in
// another slot) has every tile looked at and only those by the road it moved written.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundRoadMapDirtyTest, "PCGPlugins.CSRoadNet.City.GroundRoadMapDirty",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundRoadMapDirtyTest::RunTest(const FString& Parameters)
{
	const FCSCityGroundRoadMapTests_Switch On(TEXT("CSCity.GroundRoadMap"), 1);
	const FCSCityGroundRoadMapTests_Switch NoCut(TEXT("CSCity.TerraceRoadCut"), 0);
	const FCSCityGroundRoadMapTests_Switch NoSquare(TEXT("CSCity.TerraceRoadSquare"), 0);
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
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityGroundRoadMapTests_Network(World);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const FString Small = CSCityGroundRoadMapTests_Small(Network);
	ACSRoadSplineActor* Far = nullptr;
	const bool bRoads = CSCityGroundRoadMapTests_Road(World, Network, TEXT("Medium Road"), { FVector(0.0, 0.0, 0.0), FVector(25600.0, 0.0, 0.0) })
		&& CSCityGroundRoadMapTests_Road(World, Network, Small, { FVector(25600.0, 0.0, 0.0), FVector(25600.0, 8000.0, 0.0) })
		&& (Far = CSCityGroundRoadMapTests_Road(World, Network, Small, { FVector(0.0, 25000.0, 0.0), FVector(12000.0, 25000.0, 0.0) })) != nullptr;
	if (!TestTrue(TEXT("roads"), bRoads)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	auto Build = [&]()
	{
		Network->Rebuild();
		Network->FinishWrites();
	};
	Build();
	Network->FillGroundHeightMap();
	Field->SetTerraceInBox(FVector2D(-3000.0, -6000.0), FVector2D(30000.0, 30000.0), 75.0f);
	Build();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const double TileCm = Network->GroundTileCmInUse();
	auto KeyOf = [TileCm](double X, double Y) { return FIntPoint(FMath::FloorToInt32(X / TileCm), FMath::FloorToInt32(Y / TileCm)); };
	auto AllRows = [&]()
	{
		TMap<FIntPoint, FGroundRoadRowsRead> Out;
		for (const TPair<FIntPoint, uint64>& Pair : Network->GroundHashesForTest())
		{
			FGroundRoadRowsRead One;
			if (Network->GroundRoadRowsForTest(Pair.Key, One)) Out.Add(Pair.Key, MoveTemp(One));
		}
		return Out;
	};
	auto SameRows = [](const FGroundRoadRowsRead& A, const FGroundRoadRowsRead& B)
	{
		return A.Surfaces.Num() == B.Surfaces.Num() && A.Borders.Num() == B.Borders.Num() && FMemory::Memcmp(A.Info, B.Info, sizeof(A.Info)) == 0
			&& FMemory::Memcmp(A.Surfaces.GetData(), B.Surfaces.GetData(), A.Surfaces.Num() * sizeof(FVector4f)) == 0 && FMemory::Memcmp(A.Borders.GetData(), B.Borders.GetData(), A.Borders.Num() * sizeof(FVector4f)) == 0;
	};
	auto Written = [](const TMap<FIntPoint, uint64>& Had, const TMap<FIntPoint, uint64>& Now)
	{
		TSet<FIntPoint> Out;
		for (const TPair<FIntPoint, uint64>& Pair : Now) if (!Had.Contains(Pair.Key) || Had[Pair.Key] != Pair.Value) Out.Add(Pair.Key);
		return Out;
	};

	// A road joined at the long road's east end.
	{
		const TMap<FIntPoint, FGroundRoadRowsRead> RowsBefore = AllRows();
		const TMap<FIntPoint, uint64> HashesBefore = Network->GroundHashesForTest();
		Network->MarkGroundForTest();
		if (!TestNotNull(TEXT("joined: the road"), CSCityGroundRoadMapTests_Road(World, Network, Small, { FVector(25600.0, 0.0, 0.0), FVector(25600.0, -5000.0, 0.0) }))) return false;
		Build();
		const TSet<FIntPoint> Looked = Network->GroundRoadMapTilesSinceMarkForTest();
		const TSet<FIntPoint> Wrote = Written(HashesBefore, Network->GroundHashesForTest());
		const TMap<FIntPoint, FGroundRoadRowsRead> RowsAfter = AllRows();
		int32 Changed = 0;
		int32 Unwritten = 0;
		for (const TPair<FIntPoint, FGroundRoadRowsRead>& Pair : RowsAfter)
		{
			const FGroundRoadRowsRead* Was = RowsBefore.Find(Pair.Key);
			if (Was && SameRows(*Was, Pair.Value)) continue;
			Changed++;
			if (!Wrote.Contains(Pair.Key) && Unwritten++ < 4) AddError(FString::Printf(TEXT("joined: tile (%d, %d)'s rows changed and it was not written"), Pair.Key.X, Pair.Key.Y));
		}
		AddInfo(FString::Printf(TEXT("joined: %d tiles looked at for the map, %d written, %d whose rows changed"), Looked.Num(), Wrote.Num(), Changed));
		const FIntPoint West = KeyOf(1000.0, 1000.0);
		TestTrue(TEXT("joined: the long road's west looked at (its key changed with its end node)"), Looked.Contains(West));
		TestFalse(TEXT("joined: the long road's west not written (its rows the same)"), Wrote.Contains(West));
		TestTrue(TEXT("joined: the east end written"), Wrote.Contains(KeyOf(25600.0 - 100.0, -100.0)) || Wrote.Contains(KeyOf(25600.0 + 100.0, -100.0)));
		TestTrue(TEXT("joined: some rows changed"), Changed > 0);
		TestEqual(TEXT("joined: tiles whose rows changed not written"), Unwritten, 0);
	}

	// The field changed off the roads: the map has nothing looked at.
	Network->MarkGroundForTest();
	Field->SetTerraceInBox(FVector2D(5000.0, 12000.0), FVector2D(6000.0, 13000.0), 225.0f);
	Build();
	TestEqual(TEXT("field: no tile looked at for the map"), Network->GroundRoadMapTilesSinceMarkForTest().Num(), 0);

	// Nothing changed.
	Network->MarkGroundForTest();
	Build();
	TestEqual(TEXT("unchanged: no tile looked at"), Network->GroundTilesLookedAtForTest(), 0);
	TestEqual(TEXT("unchanged: none for the map"), Network->GroundRoadMapTilesSinceMarkForTest().Num(), 0);

	// A whole build moving the far road: the map replaced, every tile looked at, only those by the far road written.
	Network->bLocalUpdate = false;
	Far->Spline->SetSplinePoints({ FVector(0.0, 25600.0, 0.0), FVector(12000.0, 25600.0, 0.0) }, ESplineCoordinateSpace::World);
	const TMap<FIntPoint, uint64> HashesBefore = Network->GroundHashesForTest();
	Build();
	const TSet<FIntPoint> Wrote = Written(HashesBefore, Network->GroundHashesForTest());
	AddInfo(FString::Printf(TEXT("whole build: %d of %d tiles looked at, %d written"), Network->GroundTilesLookedAtForTest(), Network->NumGroundTiles, Wrote.Num()));
	TestEqual(TEXT("whole build: every tile looked at"), Network->GroundTilesLookedAtForTest(), Network->NumGroundTiles);
	int32 Stray = 0;
	for (const FIntPoint& Key : Wrote) Stray += FMath::Abs(double(Key.Y) * TileCm + 0.5 * TileCm - 25300.0) > TileCm + 3000.0 ? 1 : 0;
	TestEqual(TEXT("whole build: none written away from the far road"), Stray, 0);
	return true;
}

// The height map's fill from the road map's mirror: with no ground ever written (Build Ground off), a road rising 5 %: the cells by it painted at
// its height in whole levels, none past the kit's reach; the road moved and the button pressed at once, the cells by where it is now painted (the
// mirror caught up); and with the ground built, the fill from the map against the fill from the ground's shapes (CSCity.GroundRoadMap 0), cell
// for cell: a level apart at most, where any differ (counted).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundFillFromMirrorTest, "PCGPlugins.CSRoadNet.City.GroundFillFromMirror",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundFillFromMirrorTest::RunTest(const FString& Parameters)
{
	const FCSCityGroundRoadMapTests_Switch On(TEXT("CSCity.GroundRoadMap"), 1);
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UCSCityGroundKit* Kit = UCSCityGroundKit::Default();
	if (!Kit)
	{
		AddWarning(TEXT("no ground kit: run Scripts/NightCity/MakeNCSimpleModules.py (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityGroundRoadMapTests_Network(World);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bBuildGround = false;
	ACSRoadSplineActor* Road = CSCityGroundRoadMapTests_Road(World, Network, TEXT("Medium Road"), { FVector(0.0, 0.0, 0.0), FVector(12000.0, 0.0, 600.0) });
	if (!TestNotNull(TEXT("road"), Road)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	float Top = 0.0f;
	const FVector2D Moved(6000.0, 42000.0);
	TestFalse(TEXT("before: nothing painted"), Field->TerraceAt(FVector2D(6000.0, 2000.0), Top));
	Network->FillGroundHeightMap();
	TestEqual(TEXT("filled with no ground written: error"), Network->LastError, FString());
	const double Step = FMath::Max(double(Kit->LevelStep), 10.0);
	const double Expected = FMath::RoundToDouble(300.0 / Step) * Step;
	if (TestTrue(TEXT("filled: by the road"), Field->TerraceAt(FVector2D(6000.0, 2000.0), Top))) TestTrue(FString::Printf(TEXT("filled: at the road's height in whole levels (%.0f, %.0f)"), Top, Expected), FMath::IsNearlyEqual(double(Top), Expected, 0.5));
	TestFalse(TEXT("filled: none past its reach"), Field->TerraceAt(FVector2D(6000.0, 20000.0), Top));
	TestFalse(TEXT("filled: none where the road goes next"), Field->TerraceAt(Moved, Top));

	// Moved, and the button pressed straight after the build: the mirror caught up, the new place's cells painted.
	Road->Spline->SetSplinePoints({ FVector(0.0, 40000.0, 0.0), FVector(12000.0, 40000.0, 600.0) }, ESplineCoordinateSpace::World);
	Network->Rebuild();
	Network->FillGroundHeightMap();
	TestEqual(TEXT("moved: error"), Network->LastError, FString());
	if (TestTrue(TEXT("moved: by where the road is now"), Field->TerraceAt(Moved, Top))) TestTrue(FString::Printf(TEXT("moved: at its height (%.0f, %.0f)"), Top, Expected), FMath::IsNearlyEqual(double(Top), Expected, 0.5));

	// Against the fill from the ground's shapes, the ground built: cell for cell over the road and its reach.
	Network->bBuildGround = true;
	Network->Rebuild();
	Network->FinishWrites();
	const FVector2D Low(-3000.0, 36000.0);
	const FVector2D High(15000.0, 44000.0);
	auto Snapshot = [&]()
	{
		TArray<float> Out;
		for (double Y = Low.Y + 25.0; Y < High.Y; Y += 50.0)
		{
			for (double X = Low.X + 25.0; X < High.X; X += 50.0)
			{
				float Level = 0.0f;
				Out.Add(Field->TerraceAt(FVector2D(X, Y), Level) ? Level : -1.0e9f);
			}
		}
		return Out;
	};
	Field->ClearTerraceInBox(Low - FVector2D(10000.0), High + FVector2D(10000.0));
	Network->FillGroundHeightMap();
	const TArray<float> FromMap = Snapshot();
	Field->ClearTerraceInBox(Low - FVector2D(10000.0), High + FVector2D(10000.0));
	On.Set(0);
	Network->FillGroundHeightMap();
	const TArray<float> FromShapes = Snapshot();
	On.Set(1);
	TestEqual(TEXT("compared: error"), Network->LastError, FString());
	int32 Painted = 0;
	int32 Differ = 0;
	int32 Far = 0;
	for (int32 I = 0; I < FromMap.Num() && I < FromShapes.Num(); I++)
	{
		Painted += FromMap[I] > -1.0e8f ? 1 : 0;
		if (FromMap[I] == FromShapes[I]) continue;
		Differ++;
		if (FromMap[I] < -1.0e8f || FromShapes[I] < -1.0e8f || FMath::Abs(FromMap[I] - FromShapes[I]) > Step + 0.5) Far++;
	}
	AddInfo(FString::Printf(TEXT("compared: %d cells painted from the map, %d of them otherwise than from the ground's shapes"), Painted, Differ));
	TestTrue(TEXT("compared: cells painted"), Painted > 100);
	TestEqual(TEXT("compared: cells more than a level apart, or painted by one fill only"), Far, 0);
	return true;
}

#endif
