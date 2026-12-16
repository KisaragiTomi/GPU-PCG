#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Async/TaskGraphInterfaces.h"
#include "Components/SplineComponent.h"
#include "Containers/Ticker.h"
#include "CSCityFieldActor.h"
#include "CSCityFieldBuildingMaps.h"
#include "CSCityLayout.h"
#include "CSCityGround.h"
#include "CSCityGroundKit.h"
#include "CSMeshWrite.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

// CityEditGpu wave 11 T, steps 4 and 5 (design.md 8.1, 10.6; CSCityGroundEnclosure.h): the ground of a network whose roads are splines, with
// CSCity.GroundEnclosed set by each test (and put back after). Where nothing is painted, the ground the roads close round is level 0 (height 0),
// drawn so and read so (GroundHeightAt, by the CPU's twin), and outside them only the band the outer ring grows outwards (the user's of 12-16);
// painted cells keep their levels, with faces down to 0 round a painted level and none round a painted 0; a side taken out has the ground it
// closed in go once the enclosures' update has landed, put back has it come again as it was, and nothing far off looked at; a loop within a
// loop and a road within one leave nothing between them out; along the roads that close nothing in a band (round at a dead end) is level 0
// too, and past it nothing; with the switch off, no ground where nothing is painted, as before. Step 5: the height map's fill paints every cell
// a loop closes in (on a slope: no pit, its levels within its roads') and those of the bands, and nothing past them.

namespace
{
using namespace CSCity;

// A console variable set for a test, as it was after.
struct FCSCityGroundEnclosedTests_Switch
{
	IConsoleVariable* Var = nullptr;
	int32 Was = 0;

	FCSCityGroundEnclosedTests_Switch(const TCHAR* Name, int32 Value)
		: Var(IConsoleManager::Get().FindConsoleVariable(Name))
	{
		Was = Var ? Var->GetInt() : 0;
		Set(Value);
	}
	~FCSCityGroundEnclosedTests_Switch()
	{
		Set(Was);
	}
	void Set(int32 Value) const
	{
		if (Var) Var->Set(Value, ECVF_SetByCode);
	}
};

// The road library and the ground kit (else skipped, with a warning), a new map and a network on it building the ground, no building standing
// (every plot vacant), its band the default (50 m). False: skipped, or failed.
bool CSCityGroundEnclosedTests_Begin(FAutomationTestBase& Test, UWorld*& OutWorld, ACSRoadNetworkActor*& OutNetwork)
{
	OutWorld = nullptr;
	OutNetwork = nullptr;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		Test.AddWarning(Lib.Error + TEXT(" (skipped)"));
		return false;
	}
	if (!UCSCityGroundKit::Default())
	{
		Test.AddWarning(TEXT("no ground kit: run Scripts/NightCity/MakeNCSimpleModules.py (skipped)"));
		return false;
	}
	OutWorld = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("editor world"), OutWorld)) return false;
	OutNetwork = OutWorld->SpawnActor<ACSRoadNetworkActor>();
	if (!Test.TestNotNull(TEXT("network"), OutNetwork)) return false;
	OutNetwork->bLocalUpdate = true;
	OutNetwork->TileSize = 64.0f;
	OutNetwork->bBatchBuildings = true;
	OutNetwork->Lots.BaseSide = 1050.0f; // the default base box (a square about the roads) only as wide as these roads need
	OutNetwork->bBuildGround = true;
	OutNetwork->MaxTilesPerBatch = 0;
	OutNetwork->MinFreeVideoMemory = 0;
	OutNetwork->Lots.Vacancy = 1.0f;
	return true;
}

// A transient copy of the engine's cube, Nanite on, for a network's batch buildings (no mesh: no plot laid out at all).
UStaticMesh* CSCityGroundEnclosedTests_Cube(const TCHAR* Name)
{
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (!Cube) return nullptr;
	UStaticMesh* Mesh = DuplicateObject<UStaticMesh>(Cube, GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UStaticMesh::StaticClass(), Name));
	FMeshNaniteSettings Settings = Mesh->GetNaniteSettings();
	Settings.bEnabled = true;
	Mesh->SetNaniteSettings(Settings);
	TArray<FText> Errors;
	Mesh->Build(/*bInSilent*/ true, &Errors);
	return Mesh;
}

// A straight road on the network from A to B (world cm), of the small prefab (its outer edges 8 m off its middle; round at a dead end).
ACSRoadSplineActor* CSCityGroundEnclosedTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = ACSRoadNetworkActor::RoadPrefabNames(Network).Contains(TEXT("Small Road")) ? TEXT("Small Road") : TEXT("Medium Road");
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::World);
	for (int32 I = 0; I < 2; I++) Road->Spline->SetSplinePointType(I, ESplinePointType::Linear, I == 1);
	return Road;
}

// Four roads round a square, corner to corner (world cm): its sides along y = Min.Y (at ZLow), x = Min.X + Side, y = Min.Y + Side (at ZHigh)
// and x = Min.X in that order, the two across rising from one to the other; each in OutSides. False if any is missing.
bool CSCityGroundEnclosedTests_Square(UWorld* World, ACSRoadNetworkActor* Network, const FVector2D& Min, double Side, TArray<ACSRoadSplineActor*>* OutSides = nullptr,
	double ZLow = 0.0, double ZHigh = 0.0)
{
	const FVector Corners[4] = { FVector(Min.X, Min.Y, ZLow), FVector(Min.X + Side, Min.Y, ZLow), FVector(Min.X + Side, Min.Y + Side, ZHigh), FVector(Min.X, Min.Y + Side, ZHigh) };
	for (int32 I = 0; I < 4; I++)
	{
		ACSRoadSplineActor* Road = CSCityGroundEnclosedTests_Road(World, Network, Corners[I], Corners[(I + 1) % 4]);
		if (!Road) return false;
		if (OutSides) OutSides->Add(Road);
	}
	return true;
}

// Ticks as the editor runs them, each after what is on its way has landed (FinishWrites), until nothing is: the build, edits settling, the
// plots, the enclosures' updates (whose landing lists the ground anew and writes it: ACSRoadNetworkActor::GroundEnclosureLanded), the ground's
// scans and the writes they start.
void CSCityGroundEnclosedTests_Settle(ACSRoadNetworkActor* Network)
{
	for (int32 Frame = 0; Frame < 3000; Frame++)
	{
		Network->FinishWrites();
		const bool bBusy = Network->IsBuilding() || Network->IsPreviewPending() || Network->IsUpdatePending() || Network->IsLotsPendingForTest()
			|| Network->IsGroundScanPendingForTest() || Network->IsGroundEnclosurePendingForTest() || CSMeshWrite::MeshWritesInFlight() > 0;
		if (!bBusy) return;
		Network->Tick(0.0f);
		FTSTicker::GetCoreTicker().Tick(0.0f);
		FlushRenderingCommands();
		if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		FPlatformProcess::Sleep(0.002f);
	}
}

// A build, landed and settled.
void CSCityGroundEnclosedTests_Build(ACSRoadNetworkActor* Network)
{
	Network->Rebuild();
	CSCityGroundEnclosedTests_Settle(Network);
}

// The ground tile a world point is in.
FIntPoint CSCityGroundEnclosedTests_Key(const ACSRoadNetworkActor& Network, const FVector2D& P)
{
	const double TileCm = Network.GroundTileCmInUse();
	return FIntPoint(FMath::FloorToInt32(P.X / TileCm), FMath::FloorToInt32(P.Y / TileCm));
}

// A ground tile as the network last wrote it, its layout made again from what it read (false: none written there).
bool CSCityGroundEnclosedTests_Layout(const ACSRoadNetworkActor& Network, const FIntPoint& Key, FGroundLayout& Out)
{
	const UCSCityGroundKit* Kit = Network.GroundKit ? Network.GroundKit.Get() : UCSCityGroundKit::Default();
	FGroundTile Tile;
	if (!Kit || !Network.GroundTileInputsForTest(Key, true, Tile)) return false;
	Out = LayoutGround(GroundKitShape(*Kit), Tile);
	return true;
}

// The highest of the drawn tops a point is in (cm), or none: by the pieces' own corners (as City.Ground's).
TOptional<double> CSCityGroundEnclosedTests_TopIn(const FGroundLayout& Layout, const FVector2D& P)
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

// A point (world cm) and the ground there: a top at Top (cm), or none.
struct FCSCityGroundEnclosedTests_Probe
{
	const TCHAR* Name = TEXT("");
	FVector2D At = FVector2D::ZeroVector;
	TOptional<double> Top;
};

FCSCityGroundEnclosedTests_Probe CSCityGroundEnclosedTests_Top(const TCHAR* Name, double X, double Y, double Top)
{
	FCSCityGroundEnclosedTests_Probe Out;
	Out.Name = Name;
	Out.At = FVector2D(X, Y);
	Out.Top = Top;
	return Out;
}

FCSCityGroundEnclosedTests_Probe CSCityGroundEnclosedTests_None(const TCHAR* Name, double X, double Y)
{
	FCSCityGroundEnclosedTests_Probe Out;
	Out.Name = Name;
	Out.At = FVector2D(X, Y);
	return Out;
}

// Each probe against the ground as the network wrote it (its tile's tops; no tile written, no ground) and as GroundHeightAt has it (the field's
// cells, else level 0 where the CPU's twin of the enclosures says, from the road map's mirror, caught up first): the same top either way, or
// none either way. Step: where the test is, for the log.
void CSCityGroundEnclosedTests_Check(FAutomationTestBase& Test, const ACSRoadNetworkActor& Network, const TCHAR* Step, const TArray<FCSCityGroundEnclosedTests_Probe>& Probes)
{
	if (const CSRoad::FRoadMapGpu* Map = Network.GetRoadMap()) Map->CatchUpMirror();
	TMap<FIntPoint, FGroundLayout> Layouts;
	TSet<FIntPoint> Unwritten;
	for (const FCSCityGroundEnclosedTests_Probe& Probe : Probes)
	{
		const FIntPoint Key = CSCityGroundEnclosedTests_Key(Network, Probe.At);
		if (!Layouts.Contains(Key) && !Unwritten.Contains(Key))
		{
			FGroundLayout Made;
			if (CSCityGroundEnclosedTests_Layout(Network, Key, Made)) Layouts.Add(Key, MoveTemp(Made));
			else Unwritten.Add(Key);
		}
		const FGroundLayout* Layout = Layouts.Find(Key);
		const TOptional<double> Drawn = Layout ? CSCityGroundEnclosedTests_TopIn(*Layout, Probe.At) : TOptional<double>();
		double Height = 0.0;
		const bool bHeight = Network.GroundHeightAt(Probe.At, Height);
		const FString Where = FString::Printf(TEXT("%s: %s (%.0f, %.0f)"), Step, Probe.Name, Probe.At.X, Probe.At.Y);
		if (!Probe.Top.IsSet())
		{
			if (Drawn.IsSet()) Test.AddError(FString::Printf(TEXT("%s: a top drawn at %.1f where there is to be no ground"), *Where, Drawn.GetValue()));
			if (bHeight) Test.AddError(FString::Printf(TEXT("%s: GroundHeightAt %.1f where there is to be no ground"), *Where, Height));
			continue;
		}
		const double Top = Probe.Top.GetValue();
		if (!Drawn.IsSet()) Test.AddError(FString::Printf(TEXT("%s: no top drawn%s, not one at %.0f"), *Where, Layout ? TEXT("") : TEXT(" (its tile not written)"), Top));
		else if (!FMath::IsNearlyEqual(Drawn.GetValue(), Top, 2.0)) Test.AddError(FString::Printf(TEXT("%s: the top drawn at %.1f, not %.0f"), *Where, Drawn.GetValue(), Top));
		if (!bHeight) Test.AddError(FString::Printf(TEXT("%s: no ground by GroundHeightAt, not %.0f"), *Where, Top));
		else if (!FMath::IsNearlyEqual(Height, Top, 2.0)) Test.AddError(FString::Printf(TEXT("%s: GroundHeightAt %.1f, not %.0f"), *Where, Height, Top));
	}
}

// The faces of a tile's layout along a square's outline (their middles within 60 cm of it): how many, how long all told, and how many do not
// stand from Low up to High (within 2 cm).
struct FCSCityGroundEnclosedTests_Faces
{
	int32 Count = 0;
	double Length = 0.0;
	int32 Wrong = 0;
};

FCSCityGroundEnclosedTests_Faces CSCityGroundEnclosedTests_FacesAlong(const FGroundLayout& Layout, const FBox2D& Square, double Low, double High)
{
	FCSCityGroundEnclosedTests_Faces Out;
	for (const FGroundEdgePiece& Face : Layout.EdgeWalls)
	{
		const FVector2D Mid = 0.5 * (Face.A + Face.B);
		const FVector2D Clamped(FMath::Clamp(Mid.X, Square.Min.X, Square.Max.X), FMath::Clamp(Mid.Y, Square.Min.Y, Square.Max.Y));
		const double Inside = FMath::Min(FMath::Min(Mid.X - Square.Min.X, Square.Max.X - Mid.X), FMath::Min(Mid.Y - Square.Min.Y, Square.Max.Y - Mid.Y));
		const double ToOutline = Clamped != Mid ? FVector2D::Distance(Mid, Clamped) : Inside;
		if (ToOutline > 60.0) continue;
		Out.Count++;
		Out.Length += FVector2D::Distance(Face.A, Face.B);
		const bool bStands = FMath::IsNearlyEqual(FMath::Max(Face.TopA, Face.TopB), High, 2.0) && FMath::IsNearlyEqual(FMath::Min(Face.BottomA, Face.BottomB), Low, 2.0);
		Out.Wrong += bStands ? 0 : 1;
	}
	return Out;
}

// The boxes listed past the first Outsides (the outsides' rims'): the band roads', one a road the map holds, each its road's box widened by the
// band and a tile's margin, so that a loop's rims' lie along its sides, within 90 m of the square's outline (73 m: 50 m, 15 m and the road's
// half width). How many there are, or -1 if any lies elsewhere or there are not Outsides boxes.
int32 CSCityGroundEnclosedTests_BandBoxes(const TArray<FBox2D>& Boxes, int32 Outsides, const FVector2D& Min, double Side)
{
	constexpr double Strip = 9000.0;
	if (Boxes.Num() < Outsides) return -1;
	for (int32 I = Outsides; I < Boxes.Num(); I++)
	{
		const FBox2D& Box = Boxes[I];
		const bool bAlong = Box.Max.Y <= Min.Y + Strip || Box.Min.Y >= Min.Y + Side - Strip || Box.Max.X <= Min.X + Strip || Box.Min.X >= Min.X + Side - Strip;
		if (!bAlong) return -1;
	}
	return Boxes.Num() - Outsides;
}
}

// Four roads round a square of 256 m, no field, nothing painted: the ground the loop closes in drawn at 0 out to its roads, and outside them in
// their band (the user's of 12-16: a network's outer ring grows one outwards; 50 m past their outer edges, round at the corners), none past it;
// the boxes listed the loop's outside's, then a band box for each road the map holds (a side is more than one), along the sides; every tile
// under them and no other, the middle's written.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundEnclosedDefaultTest, "PCGPlugins.CSRoadNet.City.GroundEnclosedDefault",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundEnclosedDefaultTest::RunTest(const FString& Parameters)
{
	const FCSCityGroundEnclosedTests_Switch Enclosed(TEXT("CSCity.GroundEnclosed"), 1);
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = nullptr;
	if (!CSCityGroundEnclosedTests_Begin(*this, World, Network)) return true;
	constexpr double S = 25600.0;
	if (!TestTrue(TEXT("roads"), CSCityGroundEnclosedTests_Square(World, Network, FVector2D::ZeroVector, S))) return false;
	CSCityGroundEnclosedTests_Build(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestNull(TEXT("no city field"), ACSCityFieldActor::Find(World));
	TestFalse(TEXT("the enclosures: nothing on its way"), Network->IsGroundEnclosurePendingForTest());
	TestTrue(TEXT("the enclosures: an update landed"), Network->GroundEnclosureLandingsForTest() >= 1);
	const TArray<FBox2D> Boxes = Network->GroundEnclosureBoxesForTest();
	const int32 Bands = CSCityGroundEnclosedTests_BandBoxes(Boxes, 1, FVector2D::ZeroVector, S);
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	if (TestNotNull(TEXT("road map"), Map))
	{
		TestEqual(FString::Printf(TEXT("boxes listed: the loop's outside, then one along its sides for each of the %d roads the map holds"), Map->NumRoads()), Bands,
			Map->NumRoads());
	}
	if (Bands >= 4)
	{
		const FBox2D& Loop = Boxes[0];
		const bool bRound = Loop.Min.X < 0.0 && Loop.Min.Y < 0.0 && Loop.Max.X > S && Loop.Max.Y > S && Loop.Min.X > -3000.0 && Loop.Min.Y > -3000.0 && Loop.Max.X < S + 3000.0
			&& Loop.Max.Y < S + 3000.0;
		TestTrue(FString::Printf(TEXT("the loop's box (%.0f, %.0f) - (%.0f, %.0f) round its roads"), Loop.Min.X, Loop.Min.Y, Loop.Max.X, Loop.Max.Y), bRound);
	}
	// The tiles listed: those under the boxes (not those their far edges only touch) and no other; each one written listed.
	const double TileCm = Network->GroundTileCmInUse();
	TSet<FIntPoint> Under;
	for (const FBox2D& Box : Boxes)
	{
		for (int32 Y = FMath::FloorToInt32((Box.Min.Y + 1.0) / TileCm); Y <= FMath::FloorToInt32((Box.Max.Y - 1.0) / TileCm); Y++)
		{
			for (int32 X = FMath::FloorToInt32((Box.Min.X + 1.0) / TileCm); X <= FMath::FloorToInt32((Box.Max.X - 1.0) / TileCm); X++) Under.Add(FIntPoint(X, Y));
		}
	}
	const TSet<FIntPoint> Listed = Network->GroundListedTilesForTest();
	TestTrue(FString::Printf(TEXT("the tiles listed (%d) those under the boxes (%d)"), Listed.Num(), Under.Num()), Listed.Num() == Under.Num() && Listed.Includes(Under));
	const TMap<FIntPoint, uint64> Hashes = Network->GroundHashesForTest();
	int32 Unlisted = 0;
	for (const TPair<FIntPoint, uint64>& Pair : Hashes) Unlisted += Listed.Contains(Pair.Key) ? 0 : 1;
	TestEqual(TEXT("tiles written that are not listed"), Unlisted, 0);
	TestTrue(TEXT("the middle's tile written"), Hashes.Contains(CSCityGroundEnclosedTests_Key(*Network, FVector2D(0.5 * S))));
	AddInfo(FString::Printf(TEXT("%d tiles listed, %d written"), Listed.Num(), Hashes.Num()));
	// 30 m from the roads' middles: 22 m off their outer edges, either side; 80 m: 72 m off them, past the band.
	constexpr double Off = 3000.0;
	constexpr double Past = 8000.0;
	CSCityGroundEnclosedTests_Check(*this, *Network, TEXT("built"), {
		CSCityGroundEnclosedTests_Top(TEXT("the middle"), 0.5 * S, 0.5 * S, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("inside, by the side along y = 0"), 0.5 * S, Off, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("inside, by the side along x = 256 m"), S - Off, 0.5 * S, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("inside, by the side along y = 256 m"), 0.5 * S, S - Off, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("inside, by the side along x = 0"), Off, 0.5 * S, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("inside, by a corner"), Off, Off, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("outside, by the side along y = 0 (its band)"), 0.5 * S, -Off, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("outside, by the side along x = 256 m (its band)"), S + Off, 0.5 * S, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("outside, by the side along y = 256 m (its band)"), 0.5 * S, S + Off, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("outside, by the side along x = 0 (its band)"), -Off, 0.5 * S, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("outside, by a corner (the bands' round)"), -Off, -Off, 0.0),
		CSCityGroundEnclosedTests_None(TEXT("outside, past the band along y = 0"), 0.5 * S, -Past),
		CSCityGroundEnclosedTests_None(TEXT("outside, past the band along x = 256 m"), S + Past, 0.5 * S),
		CSCityGroundEnclosedTests_None(TEXT("outside, past the band along y = 256 m"), 0.5 * S, S + Past),
		CSCityGroundEnclosedTests_None(TEXT("outside, past the band along x = 0"), -Past, 0.5 * S),
		CSCityGroundEnclosedTests_None(TEXT("outside, past the bands by a corner"), -0.75 * Past, -0.75 * Past) });
	return true;
}

// The same loop with a field: a +2 square (150 cm) painted well inside it, in one tile, and a square of 0 in another: the first's top at 150 with
// faces along it all round from 150 down to 0, the default level round it; the second's top at 0 with no face round it (a painted 0 is the
// default's level); outside the loop level 0 in its rims' band, none past it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundEnclosedPaintedTest, "PCGPlugins.CSRoadNet.City.GroundEnclosedPainted",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundEnclosedPaintedTest::RunTest(const FString& Parameters)
{
	const FCSCityGroundEnclosedTests_Switch Enclosed(TEXT("CSCity.GroundEnclosed"), 1);
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = nullptr;
	if (!CSCityGroundEnclosedTests_Begin(*this, World, Network)) return true;
	constexpr double S = 25600.0;
	if (!TestTrue(TEXT("roads"), CSCityGroundEnclosedTests_Square(World, Network, FVector2D::ZeroVector, S))) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	// In the tiles (1, 1) and (2, 2) of 64 m, 70 m and more off the roads.
	const FBox2D Raised(FVector2D(7000.0, 7000.0), FVector2D(12000.0, 12000.0));
	const FBox2D Level(FVector2D(15000.0, 15000.0), FVector2D(19000.0, 19000.0));
	Field->SetTerraceInBox(Raised.Min, Raised.Max, 150.0f);
	Field->SetTerraceInBox(Level.Min, Level.Max, 0.0f);
	CSCityGroundEnclosedTests_Build(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	CSCityGroundEnclosedTests_Check(*this, *Network, TEXT("painted"), {
		CSCityGroundEnclosedTests_Top(TEXT("on the +2 square"), 9500.0, 9500.0, 150.0),
		CSCityGroundEnclosedTests_Top(TEXT("beside it"), 13500.0, 9500.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("below it"), 9500.0, 5500.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("on the square of 0"), 17000.0, 17000.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("beside it"), 20500.0, 17000.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("outside the loop, in its rims' band"), -3000.0, 12800.0, 0.0),
		CSCityGroundEnclosedTests_None(TEXT("outside the loop, past its rims' band"), -8000.0, 12800.0) });
	FGroundLayout RaisedTile;
	if (TestTrue(TEXT("the +2 square's tile written"), CSCityGroundEnclosedTests_Layout(*Network, CSCityGroundEnclosedTests_Key(*Network, Raised.GetCenter()), RaisedTile)))
	{
		const FCSCityGroundEnclosedTests_Faces Round = CSCityGroundEnclosedTests_FacesAlong(RaisedTile, Raised, 0.0, 150.0);
		AddInfo(FString::Printf(TEXT("the +2 square: %d faces along it, %.0f cm of them"), Round.Count, Round.Length));
		TestTrue(TEXT("the +2 square: faces along it all round"), Round.Count >= 4 && Round.Length >= 0.9 * 4.0 * Raised.GetSize().X);
		TestEqual(TEXT("the +2 square: faces along it not standing from 0 up to 150"), Round.Wrong, 0);
	}
	FGroundLayout LevelTile;
	if (TestTrue(TEXT("the square of 0's tile written"), CSCityGroundEnclosedTests_Layout(*Network, CSCityGroundEnclosedTests_Key(*Network, Level.GetCenter()), LevelTile)))
	{
		TestEqual(TEXT("the square of 0: no face along it"), CSCityGroundEnclosedTests_FacesAlong(LevelTile, Level, 0.0, 0.0).Count, 0);
	}
	return true;
}

// A loop of 320 m and a +1 square painted 260 m east of it, one of the loop's sides taken out and then put back. Taken out: once the enclosures'
// update has landed the middle's tile (more than the band from every road left) is no longer listed, its ground gone, the roads left banded
// either side. Put back: the middle's tile written again with the hash it had, the loop's outside with ground in its rims' band only (as by
// the roads left open), the same tiles as before. Neither edit has the painted square's tile (from 256 m past the side along x = 320 m) looked at: the flips reach the
// band past the roads (58 m from their middles) and a tile's margin; the road map's changes, the boxes it logs for the roads taken out, put in
// or rewritten (the side's roads where it meets the one taken out) with their nodes' (60 m and their roads' half width round each), and the
// ground's reach for them (its margin and the widest half width, 65 m): 133 m past the side. No further.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundEnclosedLoopEditTest, "PCGPlugins.CSRoadNet.City.GroundEnclosedLoopEdit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundEnclosedLoopEditTest::RunTest(const FString& Parameters)
{
	const FCSCityGroundEnclosedTests_Switch Enclosed(TEXT("CSCity.GroundEnclosed"), 1);
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = nullptr;
	if (!CSCityGroundEnclosedTests_Begin(*this, World, Network)) return true;
	constexpr double S = 32000.0;
	TArray<ACSRoadSplineActor*> Sides;
	if (!TestTrue(TEXT("roads"), CSCityGroundEnclosedTests_Square(World, Network, FVector2D::ZeroVector, S, &Sides)) || !TestEqual(TEXT("sides"), Sides.Num(), 4)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	const FBox2D Painted(FVector2D(58000.0, 10000.0), FVector2D(59000.0, 11000.0));
	Field->SetTerraceInBox(Painted.Min, Painted.Max, 75.0f);
	CSCityGroundEnclosedTests_Build(Network);
	TestEqual(TEXT("closed: error"), Network->LastError, FString());
	const FIntPoint Middle = CSCityGroundEnclosedTests_Key(*Network, FVector2D(0.5 * S));
	const FIntPoint Far = CSCityGroundEnclosedTests_Key(*Network, Painted.GetCenter());
	// 30 m either side of the side along x = 0 and 80 m out of it (past the band), the middle, the painted square.
	const double Half = 0.5 * S;
	auto Probes = [&Painted, Half](bool bClosed)
	{
		return TArray<FCSCityGroundEnclosedTests_Probe>{
			CSCityGroundEnclosedTests_Top(TEXT("inside, by the side along x = 0"), 3000.0, Half, 0.0),
			CSCityGroundEnclosedTests_Top(TEXT("outside, by it (its band)"), -3000.0, Half, 0.0),
			CSCityGroundEnclosedTests_None(TEXT("outside, past its band"), -8000.0, Half),
			bClosed ? CSCityGroundEnclosedTests_Top(TEXT("the middle"), Half, Half, 0.0) : CSCityGroundEnclosedTests_None(TEXT("the middle"), Half, Half),
			CSCityGroundEnclosedTests_Top(TEXT("the painted square"), Painted.GetCenter().X, Painted.GetCenter().Y, 75.0) };
	};
	CSCityGroundEnclosedTests_Check(*this, *Network, TEXT("closed"), Probes(true));
	const TMap<FIntPoint, uint64> Before = Network->GroundHashesForTest();
	if (!TestTrue(TEXT("closed: the middle's tile written"), Before.Contains(Middle)) || !TestTrue(TEXT("closed: the painted square's tile written"), Before.Contains(Far))) return false;
	// The painted square's tile not looked at since the mark (if it was: whether the road map's changes reached it); how many were, for the log.
	auto FarNotLooked = [this, Network, Far](const TCHAR* Step)
	{
		const TSet<FIntPoint> Looked = Network->GroundLookedAtSinceMarkForTest();
		const TSet<FIntPoint> ForMap = Network->GroundRoadMapTilesSinceMarkForTest();
		AddInfo(FString::Printf(TEXT("%s: %d tiles looked at, %d of them for the road map's changes"), Step, Looked.Num(), ForMap.Num()));
		TestFalse(FString::Printf(TEXT("%s: the painted square's tile not looked at%s"), Step, ForMap.Contains(Far) ? TEXT(" (the road map's changes reached it)") : TEXT("")), Looked.Contains(Far));
	};

	// The side along y = S taken out.
	Network->MarkGroundForTest();
	int32 Landings = Network->GroundEnclosureLandingsForTest();
	Sides[2]->Destroy();
	CSCityGroundEnclosedTests_Build(Network);
	TestEqual(TEXT("opened: error"), Network->LastError, FString());
	TestTrue(TEXT("opened: the enclosures' update landed"), Network->GroundEnclosureLandingsForTest() > Landings);
	TestFalse(TEXT("opened: the middle's tile no longer listed"), Network->GroundListedTilesForTest().Contains(Middle));
	TestFalse(TEXT("opened: the middle's tile gone"), Network->GroundHashesForTest().Contains(Middle));
	CSCityGroundEnclosedTests_Check(*this, *Network, TEXT("opened"), Probes(false));
	FarNotLooked(TEXT("opened"));
	TestTrue(TEXT("opened: the painted square's tile's hash as it was"), Network->GroundHashesForTest().FindRef(Far) == Before.FindRef(Far));

	// Put back.
	Network->MarkGroundForTest();
	Landings = Network->GroundEnclosureLandingsForTest();
	if (!TestNotNull(TEXT("the side put back"), CSCityGroundEnclosedTests_Road(World, Network, FVector(S, S, 0.0), FVector(0.0, S, 0.0)))) return false;
	CSCityGroundEnclosedTests_Build(Network);
	TestEqual(TEXT("closed again: error"), Network->LastError, FString());
	TestTrue(TEXT("closed again: the enclosures' update landed"), Network->GroundEnclosureLandingsForTest() > Landings);
	const TMap<FIntPoint, uint64> After = Network->GroundHashesForTest();
	TestTrue(TEXT("closed again: the middle's tile written"), After.Contains(Middle));
	TestTrue(TEXT("closed again: the middle's tile's hash as it was"), After.FindRef(Middle) == Before.FindRef(Middle));
	CSCityGroundEnclosedTests_Check(*this, *Network, TEXT("closed again"), Probes(true));
	FarNotLooked(TEXT("closed again"));
	TestTrue(TEXT("closed again: the painted square's tile's hash as it was"), After.FindRef(Far) == Before.FindRef(Far));
	// The same tiles as before; how many hashes are not what they were (the plots along the roads may come out otherwise), for the log.
	TSet<FIntPoint> KeysBefore;
	TSet<FIntPoint> KeysAfter;
	Before.GetKeys(KeysBefore);
	After.GetKeys(KeysAfter);
	TestTrue(FString::Printf(TEXT("closed again: the tiles as before (%d, %d before)"), KeysAfter.Num(), KeysBefore.Num()), KeysAfter.Num() == KeysBefore.Num() && KeysAfter.Includes(KeysBefore));
	int32 Otherwise = 0;
	for (const TPair<FIntPoint, uint64>& Pair : After) Otherwise += Before.FindRef(Pair.Key) == Pair.Value ? 0 : 1;
	AddInfo(FString::Printf(TEXT("closed again: %d of %d tiles' hashes not what they were before the edits"), Otherwise, After.Num()));
	return true;
}

// A loop of 256 m round one of 96 m, and a road between them ending short of both: nothing between the loops, in the small one, or either side
// of the road is left out (level 0: the small loop's outside and the road's sides lie in the big loop's), outside the big loop level 0 in its
// rims' band and none past it; the boxes listed the outsides with rims (the road's has none), then the big loop's roads' bands along its sides
// (the small loop's grow none: its outside lies in the big loop).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundEnclosedNestedTest, "PCGPlugins.CSRoadNet.City.GroundEnclosedNested",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundEnclosedNestedTest::RunTest(const FString& Parameters)
{
	const FCSCityGroundEnclosedTests_Switch Enclosed(TEXT("CSCity.GroundEnclosed"), 1);
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = nullptr;
	if (!CSCityGroundEnclosedTests_Begin(*this, World, Network)) return true;
	constexpr double S = 25600.0;
	const bool bRoads = CSCityGroundEnclosedTests_Square(World, Network, FVector2D::ZeroVector, S) && CSCityGroundEnclosedTests_Square(World, Network, FVector2D(8000.0, 8000.0), 9600.0)
		&& CSCityGroundEnclosedTests_Road(World, Network, FVector(4000.0, 21500.0, 0.0), FVector(12000.0, 21500.0, 0.0));
	if (!TestTrue(TEXT("roads"), bRoads)) return false;
	CSCityGroundEnclosedTests_Build(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const int32 Bands = CSCityGroundEnclosedTests_BandBoxes(Network->GroundEnclosureBoxesForTest(), 2, FVector2D::ZeroVector, S);
	TestTrue(FString::Printf(TEXT("boxes listed: the two loops' outsides, then the big loop's roads' bands along its sides (%d)"), Bands), Bands >= 4);
	CSCityGroundEnclosedTests_Check(*this, *Network, TEXT("nested"), {
		CSCityGroundEnclosedTests_Top(TEXT("between the loops, by the small one"), 5000.0, 12800.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("in the small loop"), 12800.0, 12800.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("below the road"), 8000.0, 19500.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("above the road"), 8000.0, 23500.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("past the road's end"), 15000.0, 21500.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("between the loops, far from both"), 21600.0, 21600.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("outside the big loop, by its side along y = 0 (its band)"), 12800.0, -3000.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("outside the big loop, by its side along x = 256 m (its band)"), S + 3000.0, 12800.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("outside the big loop, by its side along y = 256 m (its band)"), 12800.0, S + 3000.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("outside the big loop, by its side along x = 0 (its band)"), -3000.0, 12800.0, 0.0),
		CSCityGroundEnclosedTests_None(TEXT("outside the big loop, past its band along y = 0"), 12800.0, -8000.0),
		CSCityGroundEnclosedTests_None(TEXT("outside the big loop, past its band along x = 0"), -8000.0, 12800.0) });
	return true;
}

// CSCity.GroundEnclosed off, as before the enclosures (CSCityGround.h): a loop, a lone road, and a +2 square painted in the loop: only the
// square's tile listed and written, no ground elsewhere in the loop or by the road, no face along the square (nothing beside it); no enclosure
// made, no box listed.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundEnclosedOffTest, "PCGPlugins.CSRoadNet.City.GroundEnclosedOff",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundEnclosedOffTest::RunTest(const FString& Parameters)
{
	const FCSCityGroundEnclosedTests_Switch Enclosed(TEXT("CSCity.GroundEnclosed"), 0);
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = nullptr;
	if (!CSCityGroundEnclosedTests_Begin(*this, World, Network)) return true;
	constexpr double S = 25600.0;
	const bool bRoads = CSCityGroundEnclosedTests_Square(World, Network, FVector2D::ZeroVector, S)
		&& CSCityGroundEnclosedTests_Road(World, Network, FVector(40000.0, 0.0, 0.0), FVector(50000.0, 0.0, 0.0));
	if (!TestTrue(TEXT("roads"), bRoads)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	// In the tile (0, 0), 22 m and more off the roads' edges.
	const FBox2D Raised(FVector2D(3000.0, 3000.0), FVector2D(6000.0, 6000.0));
	Field->SetTerraceInBox(Raised.Min, Raised.Max, 150.0f);
	CSCityGroundEnclosedTests_Build(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestEqual(TEXT("no enclosure update"), Network->GroundEnclosureLandingsForTest(), 0);
	TestFalse(TEXT("none on its way"), Network->IsGroundEnclosurePendingForTest());
	TestEqual(TEXT("no box listed"), Network->GroundEnclosureBoxesForTest().Num(), 0);
	const FIntPoint Painted = CSCityGroundEnclosedTests_Key(*Network, Raised.GetCenter());
	const TSet<FIntPoint> Listed = Network->GroundListedTilesForTest();
	TestTrue(FString::Printf(TEXT("only the painted tile listed (%d listed)"), Listed.Num()), Listed.Num() == 1 && Listed.Contains(Painted));
	const TMap<FIntPoint, uint64> Hashes = Network->GroundHashesForTest();
	TestTrue(FString::Printf(TEXT("only it written (%d written)"), Hashes.Num()), Hashes.Num() == 1 && Hashes.Contains(Painted));
	CSCityGroundEnclosedTests_Check(*this, *Network, TEXT("off"), {
		CSCityGroundEnclosedTests_Top(TEXT("the +2 square"), 4500.0, 4500.0, 150.0),
		CSCityGroundEnclosedTests_None(TEXT("beside it, in its tile"), 6200.0, 4500.0),
		CSCityGroundEnclosedTests_None(TEXT("beside it, in the next tile"), 9000.0, 4500.0),
		CSCityGroundEnclosedTests_None(TEXT("the loop's middle"), 0.5 * S, 0.5 * S),
		CSCityGroundEnclosedTests_None(TEXT("by the lone road"), 45000.0, 3000.0) });
	FGroundLayout Tile;
	if (TestTrue(TEXT("the painted tile's layout"), CSCityGroundEnclosedTests_Layout(*Network, Painted, Tile)))
	{
		TestEqual(TEXT("no face along the +2 square (nothing beside it)"), CSCityGroundEnclosedTests_FacesAlong(Tile, Raised, 0.0, 150.0).Count, 0);
	}
	return true;
}

// The bands (design.md 10): a lone road; a loop of 128 m with a dead end out of its side along x = 428 m; an open U (80 m wide, its sides 100 m,
// open to +y); a +2 square painted in the lone road's band and a +1 square past it. In every band (both sides of the lone road and of the dead
// end, the U's within it and without) the ground is level 0, round at the dead ends (none in the corner a square end would fill), and past it
// none; outside the loop by its rims level 0 in their band (the user's of 12-16), none past it; the painted squares at their levels. The
// switch then off: no ground where nothing is painted, the squares as they were, no box listed.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundEnclosedBandTest, "PCGPlugins.CSRoadNet.City.GroundEnclosedBand",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundEnclosedBandTest::RunTest(const FString& Parameters)
{
	const FCSCityGroundEnclosedTests_Switch Enclosed(TEXT("CSCity.GroundEnclosed"), 1);
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = nullptr;
	if (!CSCityGroundEnclosedTests_Begin(*this, World, Network)) return true;
	const bool bRoads = CSCityGroundEnclosedTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(10000.0, 0.0, 0.0))
		&& CSCityGroundEnclosedTests_Square(World, Network, FVector2D(30000.0, 0.0), 12800.0)
		&& CSCityGroundEnclosedTests_Road(World, Network, FVector(42800.0, 6400.0, 0.0), FVector(52800.0, 6400.0, 0.0))
		&& CSCityGroundEnclosedTests_Road(World, Network, FVector(80000.0, 10000.0, 0.0), FVector(80000.0, 0.0, 0.0))
		&& CSCityGroundEnclosedTests_Road(World, Network, FVector(80000.0, 0.0, 0.0), FVector(88000.0, 0.0, 0.0))
		&& CSCityGroundEnclosedTests_Road(World, Network, FVector(88000.0, 0.0, 0.0), FVector(88000.0, 10000.0, 0.0));
	if (!TestTrue(TEXT("roads"), bRoads)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Field->SetTerraceInBox(FVector2D(2000.0, 2000.0), FVector2D(4000.0, 4000.0), 150.0f);
	Field->SetTerraceInBox(FVector2D(2000.0, 9000.0), FVector2D(4000.0, 11000.0), 75.0f);
	CSCityGroundEnclosedTests_Build(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	// 30 m off a road's middle: in its band (50 m past its outer edges, 8 m off its middle). 70.7 m off a dead end, 50 m along and 50 m across:
	// within the corner a square end would fill (58 m either way), past the round one.
	const TArray<FCSCityGroundEnclosedTests_Probe> Banded = {
		CSCityGroundEnclosedTests_Top(TEXT("the lone road: in its band, to +y"), 5000.0, 3000.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("the lone road: in its band, to -y"), 5000.0, -3000.0, 0.0),
		CSCityGroundEnclosedTests_None(TEXT("the lone road: past its band"), 5000.0, 8000.0),
		CSCityGroundEnclosedTests_Top(TEXT("the lone road: past its end, in its band"), 13000.0, 0.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("the lone road: by its end, in the round"), 12500.0, 2500.0, 0.0),
		CSCityGroundEnclosedTests_None(TEXT("the lone road: by its end, where a square end would reach"), 15000.0, 5000.0),
		CSCityGroundEnclosedTests_Top(TEXT("the lone road: before its start, in its band"), -3000.0, 0.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("the loop: in it"), 36400.0, 6400.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("the dead end: in its band, to +y"), 47800.0, 9400.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("the dead end: in its band, to -y"), 47800.0, 3400.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("the dead end: past its end, in its band"), 55800.0, 6400.0, 0.0),
		CSCityGroundEnclosedTests_None(TEXT("the dead end: by its end, where a square end would reach"), 57800.0, 11400.0),
		CSCityGroundEnclosedTests_Top(TEXT("the loop: outside it, by its side along y = 0 (its rims' band)"), 36400.0, -3000.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("the loop: outside it, by its side along x = 300 m (its rims' band)"), 27000.0, 6400.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("the loop: outside it, by its side along y = 128 m (its rims' band)"), 36400.0, 15800.0, 0.0),
		CSCityGroundEnclosedTests_None(TEXT("the loop: outside it, past its rims' band along y = 0"), 36400.0, -8000.0),
		CSCityGroundEnclosedTests_None(TEXT("the loop: outside it, past its rims' band along x = 300 m"), 22000.0, 6400.0),
		CSCityGroundEnclosedTests_None(TEXT("the loop: outside it, past its rims' band along y = 128 m"), 36400.0, 20800.0),
		CSCityGroundEnclosedTests_Top(TEXT("the U: in it"), 84000.0, 5000.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("the U: outside it, by a side"), 77000.0, 5000.0, 0.0),
		CSCityGroundEnclosedTests_Top(TEXT("the U: below it"), 84000.0, -3000.0, 0.0),
		CSCityGroundEnclosedTests_None(TEXT("the U: past its band"), 70000.0, 5000.0),
		CSCityGroundEnclosedTests_Top(TEXT("the U: past a side's open end, in its band"), 80000.0, 13000.0, 0.0),
		CSCityGroundEnclosedTests_None(TEXT("the U: past its open ends, where square ends would reach"), 84000.0, 15500.0) };
	const TArray<FCSCityGroundEnclosedTests_Probe> Painted = {
		CSCityGroundEnclosedTests_Top(TEXT("the +2 square in the lone road's band"), 3000.0, 3000.0, 150.0),
		CSCityGroundEnclosedTests_Top(TEXT("the +1 square past it"), 3000.0, 10000.0, 75.0),
		CSCityGroundEnclosedTests_None(TEXT("beside the +1 square"), 6000.0, 10000.0) };
	CSCityGroundEnclosedTests_Check(*this, *Network, TEXT("bands"), Banded);
	CSCityGroundEnclosedTests_Check(*this, *Network, TEXT("bands, painted"), Painted);

	// The switch off: as before.
	Enclosed.Set(0);
	CSCityGroundEnclosedTests_Build(Network);
	TestEqual(TEXT("off: error"), Network->LastError, FString());
	TestEqual(TEXT("off: no box listed"), Network->GroundEnclosureBoxesForTest().Num(), 0);
	TArray<FCSCityGroundEnclosedTests_Probe> Unpainted;
	for (const FCSCityGroundEnclosedTests_Probe& Probe : Banded) Unpainted.Add(CSCityGroundEnclosedTests_None(Probe.Name, Probe.At.X, Probe.At.Y));
	CSCityGroundEnclosedTests_Check(*this, *Network, TEXT("off"), Unpainted);
	CSCityGroundEnclosedTests_Check(*this, *Network, TEXT("off, painted"), Painted);
	return true;
}

// The height map's fill (step 5; ACSRoadNetworkActor::FillGroundHeightMap) on a network that builds its ground, so that every road stands on it
// whatever its height (bOnGround, CSRoadSplineNetwork.h; on one that builds none a road is measured from the plane y = 0, and 8 m over it a
// bridge, which closes nothing in): a loop of 300 m on a slope (its side along y = 0 at 0, the one along y = 300 m at 900 cm, the two across
// rising) and 300 m east of it a lone road with a band of 100 m (wider than the kit's Reach, 60 m). None of the roads a bridge or a tunnel.
// Every cell the loop closes in painted (no pit), at levels within its roads' heights, the middle halfway (its four sides as far, at 0, 900
// and twice 450 there), its low side lower than its high; outside it the cells in its rims' band painted (100 m, past Reach too), none past
// it; by the lone road the cells 80 m off its middle painted at its height (its band), none 130 m off, round at its end.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundEnclosedFillTest, "PCGPlugins.CSRoadNet.City.GroundEnclosedFill",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundEnclosedFillTest::RunTest(const FString& Parameters)
{
	const FCSCityGroundEnclosedTests_Switch Enclosed(TEXT("CSCity.GroundEnclosed"), 1);
	const FCSCityGroundEnclosedTests_Switch NoCut(TEXT("CSCity.TerraceRoadCut"), 0);
	const FCSCityGroundEnclosedTests_Switch NoSquare(TEXT("CSCity.TerraceRoadSquare"), 0);
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = nullptr;
	if (!CSCityGroundEnclosedTests_Begin(*this, World, Network)) return true;
	Network->GroundBandWidth = 100.0f;
	constexpr double S = 30000.0;
	constexpr double High = 900.0;
	const bool bRoads = CSCityGroundEnclosedTests_Square(World, Network, FVector2D::ZeroVector, S, nullptr, 0.0, High)
		&& CSCityGroundEnclosedTests_Road(World, Network, FVector(60000.0, 0.0, 0.0), FVector(70000.0, 0.0, 0.0));
	if (!TestTrue(TEXT("roads"), bRoads)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	CSCityGroundEnclosedTests_Build(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	// The roads as the map has them: none a bridge or a tunnel (which the ground, its enclosures and the fill leave out).
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	if (TestNotNull(TEXT("the road map"), Map) && TestTrue(TEXT("the road map's copy on the CPU"), Map->CatchUpMirror()))
	{
		const CSRoad::FRoadMapMirror& Mirror = Map->GetMirror();
		int32 MapRoads = 0;
		int32 OffGround = 0;
		for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++)
		{
			const uint32 Flags = Mirror.RoadFlags(Slot);
			if ((Flags & CSRoad::RoadMapFlag::Valid) == 0u) continue;
			MapRoads++;
			OffGround += (Flags & (CSRoad::RoadMapFlag::Elevated | CSRoad::RoadMapFlag::Tunnel)) != 0u ? 1 : 0;
		}
		TestTrue(TEXT("the road map: roads in it"), MapRoads > 0);
		TestEqual(FString::Printf(TEXT("the road map: of its %d roads, those a bridge or a tunnel"), MapRoads), OffGround, 0);
	}
	Network->FillGroundHeightMap();
	TestEqual(TEXT("filled: error"), Network->LastError, FString());

	// The loop: every cell 15 m and more in from its sides' middles (a cell's middle every 5 m).
	float Top = 0.0f;
	int32 Cells = 0;
	int32 Unpainted = 0;
	int32 Beyond = 0;
	double LowSum = 0.0;
	double HighSum = 0.0;
	int32 Lows = 0;
	int32 Highs = 0;
	for (double Y = 1525.0; Y < S - 1500.0; Y += 500.0)
	{
		for (double X = 1525.0; X < S - 1500.0; X += 500.0)
		{
			Cells++;
			if (!Field->TerraceAt(FVector2D(X, Y), Top))
			{
				if (Unpainted++ < 8) AddError(FString::Printf(TEXT("the loop: the cell at (%.0f, %.0f) not painted"), X, Y));
				continue;
			}
			if ((Top < -1.0f || Top > float(High) + 1.0f) && Beyond++ < 8) AddError(FString::Printf(TEXT("the loop: the cell at (%.0f, %.0f) at %.0f, past its roads' heights"), X, Y, Top));
			if (Y < 6000.0)
			{
				LowSum += Top;
				Lows++;
			}
			if (Y > S - 6000.0)
			{
				HighSum += Top;
				Highs++;
			}
		}
	}
	AddInfo(FString::Printf(TEXT("the loop: %d cells looked at, %d not painted; %.0f cm on average by its low side, %.0f by its high"), Cells, Unpainted, Lows > 0 ? LowSum / Lows : 0.0,
		Highs > 0 ? HighSum / Highs : 0.0));
	TestEqual(TEXT("the loop: cells not painted (a pit)"), Unpainted, 0);
	TestEqual(TEXT("the loop: cells past its roads' heights"), Beyond, 0);
	TestTrue(TEXT("the loop: lower by its low side than by its high"), Lows > 0 && Highs > 0 && LowSum / Lows < HighSum / Highs);
	if (TestTrue(TEXT("the loop: its middle painted"), Field->TerraceAt(FVector2D(0.5 * S + 25.0), Top)))
	{
		TestTrue(FString::Printf(TEXT("the loop: its middle at %.0f, halfway (450)"), Top), FMath::IsNearlyEqual(double(Top), 0.5 * High, 1.0));
	}

	// Outside the loop and by the lone road: painted or not.
	struct FFillPoint
	{
		const TCHAR* Name;
		FVector2D At;
		bool bPainted;
	};
	const FFillPoint Points[] = {
		{ TEXT("outside the loop, 30 m from its side along x = 0"), FVector2D(-3000.0, 15000.0), true },
		{ TEXT("outside the loop, 30 m from its side along y = 0"), FVector2D(15000.0, -3000.0), true },
		{ TEXT("outside the loop, 30 m from its side along x = 300 m"), FVector2D(33000.0, 15000.0), true },
		{ TEXT("outside the loop, 30 m from its side along y = 300 m"), FVector2D(15000.0, 33000.0), true },
		{ TEXT("outside the loop, 90 m from its side along x = 0 (its rims' band, past Reach)"), FVector2D(-9000.0, 15000.0), true },
		{ TEXT("outside the loop, 90 m from its side along y = 0 (its rims' band, past Reach)"), FVector2D(15000.0, -9000.0), true },
		{ TEXT("outside the loop, 90 m from its side along x = 300 m (its rims' band, past Reach)"), FVector2D(39000.0, 15000.0), true },
		{ TEXT("outside the loop, 90 m from its side along y = 300 m (its rims' band, past Reach)"), FVector2D(15000.0, 39000.0), true },
		{ TEXT("outside the loop, 130 m from its side along x = 0"), FVector2D(-13000.0, 15000.0), false },
		{ TEXT("outside the loop, 130 m from its side along y = 0"), FVector2D(15000.0, -13000.0), false },
		{ TEXT("outside the loop, 130 m from its side along x = 300 m"), FVector2D(43000.0, 15000.0), false },
		{ TEXT("outside the loop, 130 m from its side along y = 300 m"), FVector2D(15000.0, 43000.0), false },
		{ TEXT("the lone road: 80 m off, to +y (its band)"), FVector2D(65000.0, 8000.0), true },
		{ TEXT("the lone road: 80 m off, to -y (its band)"), FVector2D(65000.0, -8000.0), true },
		{ TEXT("the lone road: past its end, past Reach (its band)"), FVector2D(75000.0, 5000.0), true },
		{ TEXT("the lone road: 130 m off, to +y"), FVector2D(65000.0, 13000.0), false },
		{ TEXT("the lone road: 130 m off, to -y"), FVector2D(65000.0, -13000.0), false },
		{ TEXT("the lone road: by its end, where a square end would reach"), FVector2D(80000.0, 10000.0), false } };
	for (const FFillPoint& Point : Points)
	{
		const bool bPainted = Field->TerraceAt(Point.At, Top);
		TestTrue(FString::Printf(TEXT("%s (%.0f, %.0f): %s"), Point.Name, Point.At.X, Point.At.Y, Point.bPainted ? TEXT("painted") : TEXT("not painted")), bPainted == Point.bPainted);
		// By the lone road (at 0): at 0.
		if (bPainted && Point.At.X > 50000.0) TestTrue(FString::Printf(TEXT("%s: at %.0f, the road's height (0)"), Point.Name, Top), FMath::IsNearlyEqual(double(Top), 0.0, 1.0));
	}
	return true;
}

// The fill with a band narrower than the kit's Reach (the user's of 2026-12-16: with CSCity.GroundEnclosed it paints out as far as the band,
// not to Reach): a loop of 128 m and 300 m east of it a lone road of 100 m, the band 30 m (Reach 60 m). The switch on: the loop's middle
// painted, and 20 m off the roads' middles outside the loop (its rims' band), off the lone road and past its end; 50 m off them (past the band,
// within Reach) not. The switch then off and the fill pressed again: those 50 m off painted (within Reach), none 90 m off.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundEnclosedFillBandTest, "PCGPlugins.CSRoadNet.City.GroundEnclosedFillBand",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundEnclosedFillBandTest::RunTest(const FString& Parameters)
{
	const FCSCityGroundEnclosedTests_Switch Enclosed(TEXT("CSCity.GroundEnclosed"), 1);
	const FCSCityGroundEnclosedTests_Switch NoCut(TEXT("CSCity.TerraceRoadCut"), 0);
	const FCSCityGroundEnclosedTests_Switch NoSquare(TEXT("CSCity.TerraceRoadSquare"), 0);
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = nullptr;
	if (!CSCityGroundEnclosedTests_Begin(*this, World, Network)) return true;
	Network->GroundBandWidth = 30.0f;
	constexpr double S = 12800.0;
	const bool bRoads = CSCityGroundEnclosedTests_Square(World, Network, FVector2D::ZeroVector, S)
		&& CSCityGroundEnclosedTests_Road(World, Network, FVector(42800.0, 0.0, 0.0), FVector(52800.0, 0.0, 0.0));
	if (!TestTrue(TEXT("roads"), bRoads)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	CSCityGroundEnclosedTests_Build(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());

	// 20 m off a road's middle: 12 m past its outer edge, in the band; 50 m: 42 m past it, past the band, within Reach; 90 m: past Reach.
	struct FFillPoint
	{
		const TCHAR* Name;
		FVector2D At;
		bool bOn;
		bool bOff;
	};
	const FFillPoint Points[] = {
		{ TEXT("the loop's middle"), FVector2D(0.5 * S), true, true },
		{ TEXT("outside the loop, 20 m from its side along y = 0"), FVector2D(0.5 * S, -2000.0), true, true },
		{ TEXT("outside the loop, 20 m from its side along x = 128 m"), FVector2D(S + 2000.0, 0.5 * S), true, true },
		{ TEXT("outside the loop, 50 m from its side along y = 0"), FVector2D(0.5 * S, -5000.0), false, true },
		{ TEXT("outside the loop, 50 m from its side along x = 128 m"), FVector2D(S + 5000.0, 0.5 * S), false, true },
		{ TEXT("outside the loop, 90 m from its side along y = 0"), FVector2D(0.5 * S, -9000.0), false, false },
		{ TEXT("the lone road: 20 m off, to +y"), FVector2D(47800.0, 2000.0), true, true },
		{ TEXT("the lone road: 20 m off, to -y"), FVector2D(47800.0, -2000.0), true, true },
		{ TEXT("the lone road: 20 m past its end"), FVector2D(54800.0, 0.0), true, true },
		{ TEXT("the lone road: 50 m off, to +y"), FVector2D(47800.0, 5000.0), false, true },
		{ TEXT("the lone road: 50 m off, to -y"), FVector2D(47800.0, -5000.0), false, true },
		{ TEXT("the lone road: 90 m off, to +y"), FVector2D(47800.0, 9000.0), false, false } };
	auto Check = [this, Field, &Points](const TCHAR* Step, bool bOn)
	{
		float Top = 0.0f;
		for (const FFillPoint& Point : Points)
		{
			const bool bWanted = bOn ? Point.bOn : Point.bOff;
			const bool bPainted = Field->TerraceAt(Point.At, Top);
			TestTrue(FString::Printf(TEXT("%s: %s (%.0f, %.0f): %s"), Step, Point.Name, Point.At.X, Point.At.Y, bWanted ? TEXT("painted") : TEXT("not painted")), bPainted == bWanted);
		}
	};
	Network->FillGroundHeightMap();
	TestEqual(TEXT("filled: error"), Network->LastError, FString());
	Check(TEXT("filled"), true);

	// The switch off: within Reach, past the band too.
	Enclosed.Set(0);
	Network->FillGroundHeightMap();
	TestEqual(TEXT("off, filled again: error"), Network->LastError, FString());
	Check(TEXT("off, filled again"), false);
	return true;
}

// CityEditGpu wave 12 (the user's of 2026-12-11: where the base lies painted from the roads there are, for now; ACSRoadNetworkActor::
// PaintBaseFromRoads; since CityEditGpu_Plan.md item 17, the user's ruling of 2026-12-14, it paints where the base is, nothing painted being no
// base), with CSCity.LotsBaseDecoupled 1, CSCity.LotsBasePaintedOnly 1 and CSCity.GroundEnclosed 0 (the enclosures are made whatever it says):
// the loop of 300 m and 300 m east of it a lone road of 100 m, the base's box from (-200, -150) to (800, 450) m (its cells, whole 64 m ones, from
// (-256, -192) to (832, 512) m), a cube to build with (no plot vacant). Before: a cell 20 m south of the loop with its storeys painted, one 20 m
// off the lone road with its density; no base plot (no slot over cells all painted). Every building cell of the base's with nothing painted
// in the loop or in the roads' band (50 m past their outer edges: either side of the lone road, outside the loop by its rims) takes density
// 100: the loop's middle (150 m from its sides), 30 m off the roads, 40 m past the lone road's end; none 62 m south of the loop (within the
// kit's Reach, past the band), 130 m south of it, 150 m west, between the loop and the lone road, 120 m off the lone road, 80 m past its end,
// past the box in its cells, past the base's cells. The two cells painted before keep their words. The base laid out again: plots in
// the loop and by the lone road, every one's middle on a painted cell, none whose middle lies 110 m and more from every road out of the loop.
// Pressed again, it gives nothing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityBaseFromRoadsTest, "PCGPlugins.CSRoadNet.City.BaseFromRoads",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityBaseFromRoadsTest::RunTest(const FString& Parameters)
{
	const FCSCityGroundEnclosedTests_Switch Decoupled(TEXT("CSCity.LotsBaseDecoupled"), 1);
	const FCSCityGroundEnclosedTests_Switch PaintedOnly(TEXT("CSCity.LotsBasePaintedOnly"), 1);
	const FCSCityGroundEnclosedTests_Switch Enclosed(TEXT("CSCity.GroundEnclosed"), 0);
	if (!Decoupled.Var || Decoupled.Var->GetInt() != 1 || !PaintedOnly.Var || PaintedOnly.Var->GetInt() != 1)
	{
		AddWarning(TEXT("CSCity.LotsBaseDecoupled or CSCity.LotsBasePaintedOnly does not hold 1 (skipped)"));
		return true;
	}
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = nullptr;
	if (!CSCityGroundEnclosedTests_Begin(*this, World, Network)) return true;
	// A mesh to build with and no plot vacant: the layout leaves a vacant plot out of the base, and lays out none without a mesh.
	UStaticMesh* House = CSCityGroundEnclosedTests_Cube(TEXT("SM_CSCityBaseFromRoads"));
	if (!TestNotNull(TEXT("a building mesh"), House)) return false;
	Network->BuildingMeshes = { House };
	Network->Lots.Vacancy = 0.0f;
	Network->bBakeNanite = false;
	constexpr double S = 30000.0;
	const bool bRoads = CSCityGroundEnclosedTests_Square(World, Network, FVector2D::ZeroVector, S)
		&& CSCityGroundEnclosedTests_Road(World, Network, FVector(60000.0, 0.0, 0.0), FVector(70000.0, 0.0, 0.0));
	if (!TestTrue(TEXT("roads"), bRoads)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Network->Lots.BaseArea = FBox2D(FVector2D(-200.0, -150.0), FVector2D(800.0, 450.0));
	CSCityGroundEnclosedTests_Build(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());

	// Painted first, within Reach: a cell's storeys, another's density.
	const FVector2D StoreysAt(10000.0, -2000.0);
	const FVector2D DensityAt(66000.0, 2000.0);
	Field->SetBuildingStoreysInBox(StoreysAt, StoreysAt + FVector2D(1.0), 5);
	Field->SetBuildingDensityInBox(DensityAt, DensityAt + FVector2D(1.0), 50.0f);
	Field->EnsureCpuCopy();
	CSCityGroundEnclosedTests_Build(Network);
	auto Word = [Field](const FVector2D& P) { return Field->BuildingCellForTest(FMath::FloorToInt32(P.X / ACSCityFieldActor::CellCm), FMath::FloorToInt32(P.Y / ACSCityFieldActor::CellCm)); };
	const uint32 StoreysWord = Word(StoreysAt);
	const uint32 DensityWord = Word(DensityAt);
	TestTrue(TEXT("painted: the storeys' cell holds them"), StoreysWord != 0u && (StoreysWord & 0xFFu) == 0u);
	TestTrue(TEXT("painted: the density's cell holds it"), (DensityWord & 0xFFu) != 0u && (DensityWord & 0xFFu) != uint32(CSCity::BuildingNoBuild));

	// The plots whose middles lie 110 m and more from every road and out of the loop; those in the loop; those within 40 m of the lone road.
	const FVector2D Ends[5][2] = { { FVector2D(0.0, 0.0), FVector2D(S, 0.0) }, { FVector2D(S, 0.0), FVector2D(S, S) }, { FVector2D(S, S), FVector2D(0.0, S) },
		{ FVector2D(0.0, S), FVector2D(0.0, 0.0) }, { FVector2D(60000.0, 0.0), FVector2D(70000.0, 0.0) } };
	auto RoadDistance = [&Ends](const FVector2D& P, int32 From, int32 To)
	{
		double Best = TNumericLimits<double>::Max();
		for (int32 I = From; I < To; I++)
		{
			const FVector2D AB = Ends[I][1] - Ends[I][0];
			const double T = FMath::Clamp(FVector2D::DotProduct(P - Ends[I][0], AB) / FMath::Max(AB.SizeSquared(), 1.0), 0.0, 1.0);
			Best = FMath::Min(Best, FVector2D::Distance(P, Ends[I][0] + AB * T));
		}
		return Best;
	};
	auto Count = [&](const TArray<CSCity::FLot>& Lots, int32& OutFar, int32& OutLoop, int32& OutLone)
	{
		OutFar = OutLoop = OutLone = 0;
		for (const CSCity::FLot& Lot : Lots)
		{
			const bool bInLoop = Lot.Centre.X > 3000.0 && Lot.Centre.X < S - 3000.0 && Lot.Centre.Y > 3000.0 && Lot.Centre.Y < S - 3000.0;
			OutLoop += bInLoop ? 1 : 0;
			OutLone += RoadDistance(Lot.Centre, 4, 5) < 4000.0 ? 1 : 0;
			const bool bInSquare = Lot.Centre.X > 0.0 && Lot.Centre.X < S && Lot.Centre.Y > 0.0 && Lot.Centre.Y < S;
			OutFar += !bInSquare && RoadDistance(Lot.Centre, 0, 5) >= 11000.0 ? 1 : 0;
		}
	};
	const int32 BaseBefore = Network->BaseLotsForTest().Num();
	AddInfo(FString::Printf(TEXT("before: %d base plots"), BaseBefore));
	TestEqual(TEXT("before: base plots (nothing painted but two cells)"), BaseBefore, 0);
	const int32 RelaidBefore = Network->LotRelayoutsForTest().X;

	Network->PaintBaseFromRoads();
	TestEqual(TEXT("painted: error"), Network->LastError, FString());
	TestTrue(FString::Printf(TEXT("painted: cells given density 100 (%d)"), Network->BaseCellsPainted), Network->BaseCellsPainted > 0);
	Field->EnsureCpuCopy();
	CSCityGroundEnclosedTests_Build(Network);
	struct FProbe
	{
		const TCHAR* Name;
		FVector2D At;
		bool bBuilt;
	};
	const FProbe Probes[] = {
		{ TEXT("the loop's middle"), FVector2D(15000.0, 15000.0), true },
		{ TEXT("30 m south of the loop"), FVector2D(15000.0, -3000.0), true },
		{ TEXT("62 m south of the loop (within Reach, past the band)"), FVector2D(15000.0, -6200.0), false },
		{ TEXT("130 m south of the loop"), FVector2D(15000.0, -13000.0), false },
		{ TEXT("150 m west of the loop"), FVector2D(-15000.0, 10000.0), false },
		{ TEXT("between the loop and the lone road"), FVector2D(45000.0, 15000.0), false },
		{ TEXT("30 m off the lone road"), FVector2D(65000.0, 3000.0), true },
		{ TEXT("120 m off the lone road"), FVector2D(65000.0, 12000.0), false },
		{ TEXT("40 m past the lone road's end"), FVector2D(74000.0, 0.0), true },
		{ TEXT("80 m past the lone road's end"), FVector2D(78000.0, 0.0), false },
		{ TEXT("past the box in its cells, west"), FVector2D(-25000.0, 10000.0), false },
		{ TEXT("past the box in its cells, north"), FVector2D(15000.0, 50000.0), false },
		{ TEXT("past the base's cells, west"), FVector2D(-27000.0, 10000.0), false },
		{ TEXT("past the base's cells, east"), FVector2D(85000.0, 10000.0), false } };
	for (const FProbe& Probe : Probes)
	{
		const uint32 Cell = Word(Probe.At);
		TestEqual(FString::Printf(TEXT("painted: %s (%.0f, %.0f) m"), Probe.Name, Probe.At.X * 0.01, Probe.At.Y * 0.01), Cell, Probe.bBuilt ? 100u : 0u);
	}
	TestEqual(TEXT("painted: the storeys' cell as it was"), Word(StoreysAt), StoreysWord);
	TestEqual(TEXT("painted: the density's cell as it was"), Word(DensityAt), DensityWord);

	int32 FarAfter = 0;
	int32 LoopAfter = 0;
	int32 LoneAfter = 0;
	const TArray<CSCity::FLot> BaseAfter = Network->BaseLotsForTest();
	Count(BaseAfter, FarAfter, LoopAfter, LoneAfter);
	int32 Shown = 0;
	for (const CSCity::FLot& Lot : BaseAfter)
	{
		const bool bInSquare = Lot.Centre.X > 0.0 && Lot.Centre.X < S && Lot.Centre.Y > 0.0 && Lot.Centre.Y < S;
		if (bInSquare || RoadDistance(Lot.Centre, 0, 5) < 11000.0 || Shown++ >= 8) continue;
		const FVector2D FrontMiddle = Lot.Centre + Lot.Front * (Lot.Depth * 0.5 - 200.0);
		AddInfo(FString::Printf(TEXT("after: a far plot %llx at (%.0f, %.0f) m, front (%.2f, %.2f), %.0f by %.0f m; its middle's word %08x, its front's %08x"), Lot.Id, Lot.Centre.X * 0.01,
			Lot.Centre.Y * 0.01, Lot.Front.X, Lot.Front.Y, Lot.Width * 0.01, Lot.Depth * 0.01, Word(Lot.Centre), Word(FrontMiddle)));
	}
	AddInfo(FString::Printf(TEXT("after: %d base plots far from the roads, %d in the loop, %d by the lone road"), FarAfter, LoopAfter, LoneAfter));
	TestTrue(FString::Printf(TEXT("after: the base laid out again (%d times, %d before)"), Network->LotRelayoutsForTest().X, RelaidBefore), Network->LotRelayoutsForTest().X > RelaidBefore);
	TestEqual(TEXT("after: base plots far from the roads"), FarAfter, 0);
	TestTrue(TEXT("after: base plots in the loop"), LoopAfter > 0);
	TestTrue(TEXT("after: base plots by the lone road"), LoneAfter > 0);
	// Every plot over painted cells (its middle's, at least).
	int32 Unpainted = 0;
	for (const CSCity::FLot& Lot : BaseAfter)
	{
		if (Word(Lot.Centre) != 0u) continue;
		if (Unpainted++ < 4) AddInfo(FString::Printf(TEXT("after: plot %llx at (%.0f, %.0f) m over a cell with nothing painted"), Lot.Id, Lot.Centre.X * 0.01, Lot.Centre.Y * 0.01));
	}
	TestEqual(FString::Printf(TEXT("after: base plots whose middle has nothing painted (of %d)"), BaseAfter.Num()), Unpainted, 0);

	// Again: nothing more to give.
	Network->PaintBaseFromRoads();
	TestEqual(TEXT("again: error"), Network->LastError, FString());
	TestEqual(TEXT("again: cells given density 100"), Network->BaseCellsPainted, 0);
	return true;
}

#endif
