#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/SplineComponent.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadNetworkFile.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTerrainLayer.h"
#include "CSRoadTerrainTestUtils.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "Landscape.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"

// The terrain layer following the road map (CSRoad.TerrainRoadMap 1, CSRoadTerrainLayer.h): a junction's corners flat along its real outer
// edges, bridges and tunnels left out, the lowest of overlapping roads whatever their slots, a road moved back making the ground it made, the
// snapshot's 4 m rule taken at the road's point, the ground following an edit while tiles still wait, and one ask at a time, the collision
// once edits settle, and where the ground changed handed on.

namespace
{
using namespace CSRoadTerrainTests;

// A console variable set for a test, as it was after it.
struct FCSRoadTerrainMapTests_CVar
{
	IConsoleVariable* Variable = nullptr;
	FString Was;

	FCSRoadTerrainMapTests_CVar(const TCHAR* Name, const TCHAR* Value)
		: Variable(IConsoleManager::Get().FindConsoleVariable(Name))
	{
		if (!Variable) return;
		Was = Variable->GetString();
		Variable->Set(Value, ECVF_SetByConsole);
	}
	~FCSRoadTerrainMapTests_CVar()
	{
		if (Variable) Variable->Set(*Was, ECVF_SetByConsole);
	}
};

// The ground of the tests' landscapes, flat: 1 m below z 0 (2 m for the built roads').
constexpr uint16 CSRoadTerrainMapTests_Low = 32768 - 128;
constexpr uint16 CSRoadTerrainMapTests_Lower = 32768 - 256;

// A network that never builds, shaping the terrain: its roads are written straight into its road map (FRoadMapGpu::WriteSyntheticForTest).
// Not built on load from before its components register: they do inside the spawn, deferred or not, and PostRegisterAllComponents would
// ask for the build there, whose splines make no road and so a map of none (CSRoadNetworkActor.cpp's BuildRoads).
ACSRoadNetworkActor* CSRoadTerrainMapTests_Synthetic(FAutomationTestBase& Test, UWorld* World)
{
	FActorSpawnParameters Params;
	Params.bDeferConstruction = true;
	Params.CustomPreSpawnInitalization = [](AActor* Actor) { CastChecked<ACSRoadNetworkActor>(Actor)->bBuildOnLoad = false; };
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(ACSRoadNetworkActor::StaticClass(), FTransform::Identity, Params);
	if (!Test.TestNotNull(TEXT("network"), Network)) return nullptr;
	Network->bShapeTerrain = true;
	Network->bShowTraffic = false;
	Network->MinFreeVideoMemory = 0;
	Network->FinishSpawning(FTransform::Identity);
	return Network;
}

// A network building in tiles from its spline roads, shaping the terrain; no build until asked.
ACSRoadNetworkActor* CSRoadTerrainMapTests_Tiles(FAutomationTestBase& Test, UWorld* World, float TileSize)
{
	ACSRoadNetworkActor* Network = World->SpawnActorDeferred<ACSRoadNetworkActor>(ACSRoadNetworkActor::StaticClass(), FTransform::Identity);
	if (!Test.TestNotNull(TEXT("network"), Network)) return nullptr;
	Network->bBuildOnLoad = false;
	Network->bLocalUpdate = true;
	Network->TileSize = TileSize;
	Network->MaxTilesPerBatch = 0;
	Network->bBakeNanite = false;
	Network->bBuildMarkings = false;
	Network->MinFreeVideoMemory = 0;
	Network->bShowTraffic = false;
	Network->bShapeTerrain = true;
	Network->FinishSpawning(FTransform::Identity);
	return Network;
}

ACSRoadSplineActor* CSRoadTerrainMapTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = TEXT("Medium Road");
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::World);
	for (int32 I = 0; I < 2; I++) Road->Spline->SetSplinePointType(I, ESplinePointType::Linear, I == 1);
	return Road;
}

void CSRoadTerrainMapTests_Move(ACSRoadNetworkActor* Network, ACSRoadSplineActor* Road, const FVector& A, const FVector& B)
{
	Road->Spline->SetLocationAtSplinePoint(0, A, ESplineCoordinateSpace::World);
	Road->Spline->SetLocationAtSplinePoint(1, B, ESplineCoordinateSpace::World);
	Network->RequestRebuild();
}

// A straight road of the map (world cm, z its surface's), its own two nodes.
CSRoad::FRoadMapSyntheticRoad CSRoadTerrainMapTests_Straight(uint64 Key, const FVector& Start, const FVector& End, double HalfWidth = 400.0, uint32 Flags = 0u)
{
	CSRoad::FRoadMapSyntheticRoad Road;
	Road.Key = Key;
	Road.StartNode = Key * 16u + 1u;
	Road.EndNode = Key * 16u + 2u;
	Road.Start = Start;
	Road.End = End;
	Road.HalfWidth = HalfWidth;
	Road.Flags = Flags;
	return Road;
}

// The settings the network hands its terrain layer (ACSRoadNetworkActor::TickTerrain).
CSRoad::FTerrainLayerSettings CSRoadTerrainMapTests_Settings(const ACSRoadNetworkActor& Network)
{
	CSRoad::FTerrainLayerSettings Settings;
	Settings.Influence = FMath::Clamp(Network.TerrainInfluence, 0.0f, 1.0f);
	Settings.HeightOffset = Network.TerrainHeightOffset;
	Settings.Margin = FMath::Clamp(Network.TerrainMargin, 0.0f, CSRoad::TerrainMaxReach);
	Settings.Shoulder = FMath::Clamp(Network.TerrainShoulder, 0.0f, CSRoad::TerrainMaxReach - Settings.Margin);
	return Settings;
}

// The vertices' heights of a landscape, looked up by world place (cm).
struct FCSRoadTerrainMapTests_Ground
{
	TArray<uint16> Heights;
	int32 Side = 0;
	const ALandscape* Landscape = nullptr;

	explicit FCSRoadTerrainMapTests_Ground(ALandscape& InLandscape)
		: Landscape(&InLandscape)
	{
		Heights = VertexHeights(InLandscape, Side);
	}
	int32 At(double X, double Y) const
	{
		const FIntPoint V = VertexOf(*Landscape, X, Y);
		return V.X >= 0 && V.Y >= 0 && V.X < Side && V.Y < Side ? int32(Heights[V.Y * Side + V.X]) : -1;
	}
};

// Along a straight ground road on the x axis (its half width, its surface at z 0) between From and To (cm), the vertices out to Reach past
// its edges: each pressed as RoadMapCS presses it (bPressed), or as it was. How many are not, and the first.
int32 CSRoadTerrainMapTests_Strip(const FCSRoadTerrainMapTests_Ground& Ground, const ACSRoadNetworkActor& Network, double From, double To, double Y0, double HalfWidth, int32 Base, bool bPressed,
	FString& OutFirst)
{
	const CSRoad::FTerrainLayerSettings Settings = CSRoadTerrainMapTests_Settings(Network);
	int32 Wrong = 0;
	for (double X = From; X <= To; X += 100.0)
	{
		for (double Y = Y0 - 1500.0; Y <= Y0 + 1500.0; Y += 100.0)
		{
			const double D = FMath::Abs(Y - Y0) - HalfWidth;
			const int32 Expected = bPressed ? Pressed(*Ground.Landscape, Base, 0.0, Settings.HeightOffset, ShoulderCoverage(D, Settings.Margin, Settings.Shoulder) * Settings.Influence) : Base;
			const int32 Got = Ground.At(X, Y);
			if (FMath::Abs(Got - Expected) <= 1) continue;
			if (Wrong++ == 0) OutFirst = FString::Printf(TEXT("(%.0f, %.0f): %d, not %d"), X, Y, Got, Expected);
		}
	}
	return Wrong;
}
}

// Bridges and tunnels leave the ground alone: a ground road pressed as its edges say (flat on it and over the margin, the shoulder falling
// off), an elevated road crossing over it and a tunnel crossing under the ground, both on the ground's own height away from it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTerrainMapBridgesTest, "PCGPlugins.CSRoadNet.TerrainLayer.MapBridges",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTerrainMapBridgesTest::RunTest(const FString& Parameters)
{
	const FCSRoadTerrainMapTests_CVar RoadMap(TEXT("CSRoad.TerrainRoadMap"), TEXT("1"));
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ALandscape* Landscape = MakeLandscape(*this, World, 2, 63, [](int32, int32) { return CSRoadTerrainMapTests_Low; });
	ACSRoadNetworkActor* Network = Landscape ? CSRoadTerrainMapTests_Synthetic(*this, World) : nullptr;
	if (!Network) return false;
	CSRoad::FRoadMapGpu& Map = Network->EnsureRoadMapForTest();
	Map.WriteSyntheticForTest({ CSRoadTerrainMapTests_Straight(1, FVector(-11000.0, 0.0, 0.0), FVector(11000.0, 0.0, 0.0)),
		CSRoadTerrainMapTests_Straight(2, FVector(5000.0, -11000.0, 800.0), FVector(5000.0, 11000.0, 800.0), 500.0, CSRoad::RoadMapFlag::Elevated),
		CSRoadTerrainMapTests_Straight(3, FVector(-5000.0, -11000.0, -800.0), FVector(-5000.0, 11000.0, -800.0), 500.0, CSRoad::RoadMapFlag::Tunnel) });
	TestTrue(TEXT("settled"), Settle(*Network, *Landscape));
	TestEqual(TEXT("roads the layer reads"), Network->TerrainRoads, 3);
	const FCSRoadTerrainMapTests_Ground Ground(*Landscape);
	FString First;
	const int32 Wrong = CSRoadTerrainMapTests_Strip(Ground, *Network, -9000.0, 9000.0, 0.0, 400.0, CSRoadTerrainMapTests_Low, true, First);
	TestEqual(FString::Printf(TEXT("the ground road: pressed as its edges say (first wrong %s)"), *First), Wrong, 0);
	int32 Under = 0;
	for (double Y = 2000.0; Y <= 10000.0; Y += 100.0) for (const double X : { -5000.0, 5000.0 }) Under += Ground.At(X, Y) == CSRoadTerrainMapTests_Low ? 0 : 1;
	TestEqual(TEXT("under the bridge and over the tunnel: the ground as it was"), Under, 0);
	const int32 Flat = Pressed(*Landscape, CSRoadTerrainMapTests_Low, 0.0, Network->TerrainHeightOffset, 1.0);
	TestEqual(TEXT("where the bridge crosses the ground road: the ground road's"), Ground.At(5000.0, 0.0), Flat);
	if (UCSRoadTerrainRenderer* Renderer = RendererOf(*Network, *Landscape))
	{
		const FUintVector2 Stats = Renderer->ReadStatsForTest();
		TestTrue(FString::Printf(TEXT("the pass's counters: %u texels past a budget, %u not finite"), Stats.X, Stats.Y), Stats.X == 0u && Stats.Y == 0u);
	}
	return true;
}

// Overlapping roads: the ground under them at the lowest, whatever slots the map gave them. Two ground roads cross, one at z 0 and one 1.5 m
// up; written low first into one network's map, then high first into another's (the slots the other way round), the landscape comes out the
// same byte for byte.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTerrainMapLowestTest, "PCGPlugins.CSRoadNet.TerrainLayer.MapLowest",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTerrainMapLowestTest::RunTest(const FString& Parameters)
{
	const FCSRoadTerrainMapTests_CVar RoadMap(TEXT("CSRoad.TerrainRoadMap"), TEXT("1"));
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ALandscape* Landscape = MakeLandscape(*this, World, 2, 63, [](int32, int32) { return CSRoadTerrainMapTests_Low; });
	if (!Landscape) return false;
	const CSRoad::FRoadMapSyntheticRoad Low = CSRoadTerrainMapTests_Straight(1, FVector(-11000.0, 0.0, 0.0), FVector(11000.0, 0.0, 0.0));
	const CSRoad::FRoadMapSyntheticRoad High = CSRoadTerrainMapTests_Straight(2, FVector(0.0, -11000.0, 150.0), FVector(0.0, 11000.0, 150.0));

	ACSRoadNetworkActor* First = CSRoadTerrainMapTests_Synthetic(*this, World);
	if (!First) return false;
	CSRoad::FRoadMapGpu& FirstMap = First->EnsureRoadMapForTest();
	FirstMap.WriteSyntheticForTest({ Low });
	FirstMap.WriteSyntheticForTest({ High });
	TestTrue(TEXT("low first: settled"), Settle(*First, *Landscape));
	const FHeights LowFirst = Read(*Landscape);
	const FIntPoint FirstSlots(FirstMap.SlotOf(Low.Key), FirstMap.SlotOf(High.Key));
	{
		const FCSRoadTerrainMapTests_Ground Ground(*Landscape);
		const double Offset = First->TerrainHeightOffset;
		TestEqual(TEXT("low first: where both are, the low one's"), Ground.At(0.0, 0.0), Pressed(*Landscape, CSRoadTerrainMapTests_Low, 0.0, Offset, 1.0));
		TestEqual(TEXT("low first: on both and inside the high one's edge, the low one's"), Ground.At(200.0, 300.0), Pressed(*Landscape, CSRoadTerrainMapTests_Low, 0.0, Offset, 1.0));
		TestEqual(TEXT("low first: in both margins, the low one's edge"), Ground.At(-450.0, 450.0), Pressed(*Landscape, CSRoadTerrainMapTests_Low, 0.0, Offset, 1.0));
		TestEqual(TEXT("low first: on the high one alone, its"), Ground.At(0.0, 5000.0), Pressed(*Landscape, CSRoadTerrainMapTests_Low, 150.0, Offset, 1.0));
	}
	// The first network's layer gone, the ground under it as it was.
	First->bShapeTerrain = false;
	TestTrue(TEXT("the first layer gone: settled"), Settle(*First, *Landscape));

	ACSRoadNetworkActor* Second = CSRoadTerrainMapTests_Synthetic(*this, World);
	if (!Second) return false;
	CSRoad::FRoadMapGpu& SecondMap = Second->EnsureRoadMapForTest();
	SecondMap.WriteSyntheticForTest({ High });
	SecondMap.WriteSyntheticForTest({ Low });
	TestTrue(TEXT("high first: settled"), Settle(*Second, *Landscape));
	const FIntPoint SecondSlots(SecondMap.SlotOf(Low.Key), SecondMap.SlotOf(High.Key));
	TestTrue(FString::Printf(TEXT("the slots the other way round (low %d, high %d; then low %d, high %d)"), FirstSlots.X, FirstSlots.Y, SecondSlots.X, SecondSlots.Y),
		FirstSlots.X != SecondSlots.X && FirstSlots.Y != SecondSlots.Y);
	TestEqual(TEXT("high first: the ground low first made, byte for byte"), Diff(LowFirst, Read(*Landscape)), FString());
	return true;
}

// A road moved and moved back makes the ground it made, byte for byte, whatever slot it gets back (a road off the landscape takes slots
// meanwhile); each step merging only the components it reaches comes out as a merge of every component.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTerrainMapMoveBackTest, "PCGPlugins.CSRoadNet.TerrainLayer.MapMoveBack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTerrainMapMoveBackTest::RunTest(const FString& Parameters)
{
	const FCSRoadTerrainMapTests_CVar RoadMap(TEXT("CSRoad.TerrainRoadMap"), TEXT("1"));
	const FCSRoadTerrainMapTests_CVar FullMerge(TEXT("CSRoad.TerrainFullMerge"), TEXT("0"));
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	// 4 x 4 components of 126 m: a road in the corner reaches two of them.
	ALandscape* Landscape = MakeLandscape(*this, World, 4, 63, [](int32 X, int32 Y) { return uint16(32768 - 128 + FMath::RoundToInt32(64.0 * FMath::Sin(X * 0.05) * FMath::Cos(Y * 0.04))); });
	ACSRoadNetworkActor* Network = Landscape ? CSRoadTerrainMapTests_Synthetic(*this, World) : nullptr;
	if (!Network) return false;
	CSRoad::FRoadMapGpu& Map = Network->EnsureRoadMapForTest();
	const CSRoad::FRoadMapSyntheticRoad Road = CSRoadTerrainMapTests_Straight(1, FVector(-23000.0, -21000.0, 50.0), FVector(-17000.0, -21000.0, 50.0));
	const CSRoad::FRoadMapSyntheticRoad Moved = CSRoadTerrainMapTests_Straight(2, FVector(-20000.0, -21000.0, 50.0), FVector(-14000.0, -21000.0, 50.0));
	const CSRoad::FRoadMapSyntheticRoad Far = CSRoadTerrainMapTests_Straight(9, FVector(60000.0, 60000.0, 0.0), FVector(61000.0, 60000.0, 0.0));
	UCSRoadTerrainRenderer* Renderer = nullptr;
	auto Step = [&](TConstArrayView<CSRoad::FRoadMapSyntheticRoad> Put, TConstArrayView<uint64> Remove, const TCHAR* What)
	{
		Map.WriteSyntheticForTest(Put, Remove);
		TestTrue(FString::Printf(TEXT("%s: settled"), What), Settle(*Network, *Landscape));
		if (!Renderer) Renderer = RendererOf(*Network, *Landscape);
		return Read(*Landscape);
	};
	const FHeights Built = Step({ Road }, {}, TEXT("built"));
	const int32 BuiltSlot = Map.SlotOf(Road.Key);
	if (!TestNotNull(TEXT("the layer's renderer"), Renderer)) return false;

	Renderer->ResetAsksForTest();
	const FHeights Partial = Step({ Moved }, { Road.Key }, TEXT("moved"));
	TestFalse(TEXT("moved: the ground changed"), Diff(Built, Partial).IsEmpty());
	TestTrue(FString::Printf(TEXT("moved: some components, not every one (%d of %d)"), Renderer->ComponentsAskedForTest(), Renderer->GetLandscapeComponents()),
		!Renderer->WholeAskedForTest() && Renderer->ComponentsAskedForTest() > 0 && Renderer->ComponentsAskedForTest() < Renderer->GetLandscapeComponents());
	TestEqual(TEXT("a road off the landscape: the ground as it was"), Diff(Partial, Step({ Far }, {}, TEXT("off the landscape"))), FString());
	TestEqual(TEXT("back: the ground as built, byte for byte"), Diff(Built, Step({ Road }, { Moved.Key }, TEXT("back"))), FString());
	AddInfo(FString::Printf(TEXT("the road's slot built %d, back %d"), BuiltSlot, Map.SlotOf(Road.Key)));

	// The same moves, every component merged each time.
	IConsoleManager::Get().FindConsoleVariable(TEXT("CSRoad.TerrainFullMerge"))->Set(1, ECVF_SetByConsole);
	Renderer->ResetAsksForTest();
	TestEqual(TEXT("moved, every component: as merged in part, byte for byte"), Diff(Partial, Step({ Moved }, { Road.Key }, TEXT("moved, every component"))), FString());
	TestTrue(TEXT("moved, every component: asked so"), Renderer->WholeAskedForTest());
	TestEqual(TEXT("back, every component: the ground as built, byte for byte"), Diff(Built, Step({ Road }, { Moved.Key }, TEXT("back, every component"))), FString());
	return true;
}

// The snapshot's 4 m rule, taken at the road's point: a ground road at z 0 across a snapshot 0 m high west of x 0 and 10 m high east of it
// presses the landscape on the west only; without the snapshot, all along.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTerrainMapDepartureTest, "PCGPlugins.CSRoadNet.TerrainLayer.MapDeparture",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTerrainMapDepartureTest::RunTest(const FString& Parameters)
{
	const FCSRoadTerrainMapTests_CVar RoadMap(TEXT("CSRoad.TerrainRoadMap"), TEXT("1"));
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ALandscape* Landscape = MakeLandscape(*this, World, 2, 63, [](int32, int32) { return CSRoadTerrainMapTests_Low; });
	ACSRoadNetworkActor* Network = Landscape ? CSRoadTerrainMapTests_Synthetic(*this, World) : nullptr;
	if (!Network) return false;
	// The network at the origin: Unity x = world x / 100, Unity z = -world y / 100 (m). Heights 0 m west of x 0, 10 m east, in samples of 40 m
	// from -10 m.
	const TSharedRef<CSRoad::FSavedNetwork> Snapshot = MakeShared<CSRoad::FSavedNetwork>();
	auto Fill = [](CSRoad::FSavedTerrain::FMap& Out, int32 Side, float Offset, float Size)
	{
		Out.Width = Side;
		Out.Height = Side;
		Out.Offset = CSRoad::float2(Offset, Offset);
		Out.Size = CSRoad::float2(Size, Size);
		Out.Data.SetNum(Side * Side);
		for (int32 Y = 0; Y < Side; Y++)
		{
			for (int32 X = 0; X < Side; X++)
			{
				const double UnityX = Offset + (X + 0.5) * Size / Side;
				const double Height = UnityX < 0.0 ? 0.0 : 10.0;
				Out.Data[Y * Side + X] = uint16(FMath::Clamp(FMath::RoundToInt32((Height + 10.0) / 40.0 * 65535.0), 0, 65535));
			}
		}
	};
	Fill(Snapshot->Terrain.Playable, 64, -200.0f, 400.0f);
	Fill(Snapshot->Terrain.World, 32, -1000.0f, 2000.0f);
	Snapshot->Terrain.HeightScaleOffset = CSRoad::float2(40.0f, -10.0f);
	Snapshot->Terrain.Serial = 0;
	Network->SetTerrainSnapshotForTest(Snapshot);
	Network->EnsureRoadMapForTest().WriteSyntheticForTest({ CSRoadTerrainMapTests_Straight(1, FVector(-11000.0, 0.0, 0.0), FVector(11000.0, 0.0, 0.0)) });
	TestTrue(TEXT("with the snapshot: settled"), Settle(*Network, *Landscape));
	{
		const FCSRoadTerrainMapTests_Ground Ground(*Landscape);
		FString First;
		TestEqual(TEXT("with the snapshot, west: pressed"), CSRoadTerrainMapTests_Strip(Ground, *Network, -9000.0, -1000.0, 0.0, 400.0, CSRoadTerrainMapTests_Low, true, First), 0);
		if (!First.IsEmpty()) AddInfo(TEXT("west: first wrong ") + First);
		First.Reset();
		TestEqual(TEXT("with the snapshot, east (10 m off it): the ground as it was"), CSRoadTerrainMapTests_Strip(Ground, *Network, 1000.0, 9000.0, 0.0, 400.0, CSRoadTerrainMapTests_Low, false, First), 0);
		if (!First.IsEmpty()) AddInfo(TEXT("east: first wrong ") + First);
	}
	// Without it (the network has built none, so none at all): once that has held a moment, every component merged, the whole road pressed.
	Network->SetTerrainSnapshotForTest(nullptr);
	TestTrue(TEXT("without the snapshot: settled"), Settle(*Network, *Landscape));
	{
		const FCSRoadTerrainMapTests_Ground Ground(*Landscape);
		FString First;
		TestEqual(TEXT("without the snapshot: pressed all along"), CSRoadTerrainMapTests_Strip(Ground, *Network, -9000.0, 9000.0, 0.0, 400.0, CSRoadTerrainMapTests_Low, true, First), 0);
		if (!First.IsEmpty()) AddInfo(TEXT("all along: first wrong ") + First);
	}
	return true;
}

// Along the real outer edges, as the road map tells where they are: every vertex of a landscape crossed by two built roads flat out to the
// margin past them, as it was past the shoulder, in between there. Two Medium Roads crossing square make a junction whose corners are all but
// sharp (its shares' outer curves there are under half a metre long, so the margin's vertices off them are nearest the stretches' edges),
// and round ends of their own radius (12 m, their shares' outer curves): those vertices are counted to be there.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTerrainMapCornersTest, "PCGPlugins.CSRoadNet.TerrainLayer.MapCorners",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTerrainMapCornersTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	const FCSRoadTerrainMapTests_CVar RoadMap(TEXT("CSRoad.TerrainRoadMap"), TEXT("1"));
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ALandscape* Landscape = MakeLandscape(*this, World, 2, 63, [](int32, int32) { return CSRoadTerrainMapTests_Lower; });
	ACSRoadNetworkActor* Network = Landscape ? CSRoadTerrainMapTests_Tiles(*this, World, 256.0f) : nullptr;
	if (!Network) return false;
	// A wider margin than the default: a band of vertices (1 m apart) along the curbs.
	Network->TerrainMargin = 300.0f;
	const bool bRoads = CSRoadTerrainMapTests_Road(World, Network, FVector(-10000.0, 0.0, 0.0), FVector(10000.0, 0.0, 0.0)) != nullptr
		&& CSRoadTerrainMapTests_Road(World, Network, FVector(0.0, -10000.0, 0.0), FVector(0.0, 10000.0, 0.0)) != nullptr;
	if (!TestTrue(TEXT("roads"), bRoads)) return false;
	Network->Rebuild();
	TestTrue(TEXT("settled"), Settle(*Network, *Landscape));
	TestEqual(TEXT("error"), Network->LastError, FString());
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("road map"), Map)) return false;
	const CSRoad::FTerrainLayerSettings Settings = CSRoadTerrainMapTests_Settings(*Network);
	const FCSRoadTerrainMapTests_Ground Ground(*Landscape);
	const int32 Flat = Ground.At(0.0, 0.0);
	TestTrue(FString::Printf(TEXT("the junction's middle: pressed to its surface (%d, z 0 is %d)"), Flat, Pressed(*Landscape, CSRoadTerrainMapTests_Lower, 0.0, Settings.HeightOffset, 1.0)),
		FMath::Abs(Flat - Pressed(*Landscape, CSRoadTerrainMapTests_Lower, 0.0, Settings.HeightOffset, 1.0)) <= 3);
	// Every vertex of the landscape, asked of the map: how far it is from the outer edges and whose part they are.
	TArray<CSRoad::FRoadMapQuery> Queries;
	TArray<FVector2D> Places;
	for (int32 Y = 0; Y < Ground.Side; Y++)
	{
		for (int32 X = 0; X < Ground.Side; X++)
		{
			CSRoad::FRoadMapQuery Query;
			Query.Point = VertexAt(*Landscape, X, Y);
			Query.Reach = double(Settings.Margin) + double(Settings.Shoulder);
			Query.Exclude = CSRoad::RoadMapFlag::Elevated | CSRoad::RoadMapFlag::Tunnel;
			Queries.Add(Query);
			Places.Add(Query.Point);
		}
	}
	const TArray<CSRoad::FRoadMapAnswer> Answers = Map->QueryForTest(Queries);
	if (!TestEqual(TEXT("answers"), Answers.Num(), Queries.Num())) return false;
	int32 WrongFlat = 0;
	int32 WrongPast = 0;
	int32 WrongBetween = 0;
	// The margin's vertices (off the roads) by the part of their road whose outer edge they are nearest: its stretch, its start's share, its end's.
	int32 MarginByPart[3] = { 0, 0, 0 };
	FString First;
	for (int32 I = 0; I < Answers.Num(); I++)
	{
		const double D = Answers[I].Dist;
		const int32 Got = Ground.At(Places[I].X, Places[I].Y);
		const FString Where = FString::Printf(TEXT("(%.0f, %.0f) %.1f cm from the edge: %d"), Places[I].X, Places[I].Y, D, Got);
		if (D <= Settings.Margin - 5.0)
		{
			// On a road or within the margin: flat, round the roads' ends and the junction's corners too.
			if (D > 0.0) MarginByPart[FMath::Min(Answers[I].Part, 2u)]++;
			if (FMath::Abs(Got - Flat) <= 2) continue;
			if (WrongFlat++ == 0 && First.IsEmpty()) First = TEXT("flat ") + Where;
		}
		else if (D >= Settings.Margin + Settings.Shoulder + 5.0)
		{
			if (Got == CSRoadTerrainMapTests_Lower) continue;
			if (WrongPast++ == 0 && First.IsEmpty()) First = TEXT("past ") + Where;
		}
		else if (Got < CSRoadTerrainMapTests_Lower || Got > Flat + 2)
		{
			if (WrongBetween++ == 0 && First.IsEmpty()) First = TEXT("shoulder ") + Where;
		}
	}
	TestEqual(FString::Printf(TEXT("on the roads and within the margin: flat (first wrong %s)"), *First), WrongFlat, 0);
	TestEqual(TEXT("past the shoulder: the ground as it was"), WrongPast, 0);
	TestEqual(TEXT("in the shoulder: between the two"), WrongBetween, 0);
	AddInfo(FString::Printf(TEXT("the margin's vertices nearest a stretch's edge %d, a share's outer curve %d (start) and %d (end)"), MarginByPart[0], MarginByPart[1], MarginByPart[2]));
	TestTrue(FString::Printf(TEXT("vertices within the margin of the shares' outer curves (%d)"), MarginByPart[1] + MarginByPart[2]), MarginByPart[1] + MarginByPart[2] >= 20);
	// Off the junction's north-east corner, 1 and 2 m past both edges (12 m from the centre lines): flat; 4 m past them, in the shoulder.
	TestTrue(FString::Printf(TEXT("the junction's corner, 1 m out: flat (%d)"), Ground.At(1300.0, 1300.0)), FMath::Abs(Ground.At(1300.0, 1300.0) - Flat) <= 2);
	TestTrue(FString::Printf(TEXT("the junction's corner, 2 m out: flat (%d)"), Ground.At(1400.0, 1400.0)), FMath::Abs(Ground.At(1400.0, 1400.0) - Flat) <= 2);
	TestTrue(FString::Printf(TEXT("the junction's corner, 4 m out: in the shoulder (%d)"), Ground.At(1600.0, 1600.0)), Ground.At(1600.0, 1600.0) > CSRoadTerrainMapTests_Lower && Ground.At(1600.0, 1600.0) < Flat - 2);
	return true;
}

// Tiles still pending do not hold the ground up: one tile a batch, a road moved, and as soon as its build has put the road into the map the
// landscape merges where it went and where it was, the other tiles still waiting.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTerrainMapFollowsPendingTest, "PCGPlugins.CSRoadNet.TerrainLayer.MapFollowsPending",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTerrainMapFollowsPendingTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	const FCSRoadTerrainMapTests_CVar RoadMap(TEXT("CSRoad.TerrainRoadMap"), TEXT("1"));
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ALandscape* Landscape = MakeLandscape(*this, World, 2, 63, [](int32, int32) { return CSRoadTerrainMapTests_Lower; });
	ACSRoadNetworkActor* Network = Landscape ? CSRoadTerrainMapTests_Tiles(*this, World, 64.0f) : nullptr;
	if (!Network) return false;
	ACSRoadSplineActor* Along = CSRoadTerrainMapTests_Road(World, Network, FVector(-11000.0, -4000.0, 0.0), FVector(11000.0, -4000.0, 0.0));
	ACSRoadSplineActor* Across = CSRoadTerrainMapTests_Road(World, Network, FVector(-6000.0, -11000.0, 0.0), FVector(-6000.0, 11000.0, 0.0));
	if (!TestNotNull(TEXT("roads"), Along) || !TestNotNull(TEXT("roads"), Across)) return false;
	Network->Rebuild();
	TestTrue(TEXT("built: settled"), Settle(*Network, *Landscape));
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	UCSRoadTerrainRenderer* Renderer = RendererOf(*Network, *Landscape);
	if (!TestNotNull(TEXT("road map"), Map) || !TestNotNull(TEXT("the layer's renderer"), Renderer)) return false;
	const int32 Flat = Pressed(*Landscape, CSRoadTerrainMapTests_Lower, 0.0, Network->TerrainHeightOffset, 1.0);
	TestTrue(TEXT("built: the crossing road pressed"), FMath::Abs(FCSRoadTerrainMapTests_Ground(*Landscape).At(-6000.0, 5000.0) - Flat) <= 3);

	// One tile a batch: the edit's tiles are written over many builds.
	Network->MaxTilesPerBatch = 1;
	const CSRoad::FRoadMapSerial Before = Map->GetSerial();
	const int32 AsksBefore = Renderer->GetAsks();
	CSRoadTerrainMapTests_Move(Network, Across, FVector(6000.0, -11000.0, 0.0), FVector(6000.0, 11000.0, 0.0));
	for (int32 Frame = 0; Frame < 3000 && !(Map->GetSerial() != Before && Renderer->GetAsks() > AsksBefore); Frame++)
	{
		Network->Tick(0.0f);
		FlushRenderingCommands();
		FPlatformProcess::Sleep(0.001f);
	}
	TestTrue(TEXT("moved: the map updated and the landscape asked"), Map->GetSerial() != Before && Renderer->GetAsks() > AsksBefore);
	// Its build ended (one tile written), the landscape not updated meanwhile.
	for (int32 Frame = 0; Frame < 3000 && Network->IsBuilding(); Frame++)
	{
		Network->Tick(0.0f);
		FlushRenderingCommands();
		FPlatformProcess::Sleep(0.001f);
	}
	TestTrue(FString::Printf(TEXT("moved: tiles still pending (%d)"), Network->PendingTiles), Network->PendingTiles > 0);
	// The landscape's merges landed, the network not ticked again: the tiles still wait.
	TestTrue(TEXT("moved: the landscape's merge landed"), CSRoad::LandLandscapeEdits(*Landscape));
	const FCSRoadTerrainMapTests_Ground Ground(*Landscape);
	TestTrue(FString::Printf(TEXT("moved, tiles pending: pressed where the road is now (%d)"), Ground.At(6000.0, 5000.0)), FMath::Abs(Ground.At(6000.0, 5000.0) - Flat) <= 3);
	TestEqual(TEXT("moved, tiles pending: the ground as it was where the road was"), Ground.At(-6000.0, 5000.0), int32(CSRoadTerrainMapTests_Lower));
	TestTrue(TEXT("finally: settled"), Settle(*Network, *Landscape));
	return true;
}

// One ask at a time, the collision once edits settle, where the ground changed handed on: a road dragged 5 m a frame for 10 frames, the
// landscape landing its merges every other frame. The asks follow the drag but never while the landscape is busy; until edits settle the
// collision is the old ground's, after it the new; the ground changes cover where the road was and where it went; and the heightmaps come out
// as a merge of every component.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTerrainMapThrottleTest, "PCGPlugins.CSRoadNet.TerrainLayer.MapThrottle",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTerrainMapThrottleTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	const FCSRoadTerrainMapTests_CVar RoadMap(TEXT("CSRoad.TerrainRoadMap"), TEXT("1"));
	const FCSRoadTerrainMapTests_CVar Defer(TEXT("CSRoad.TerrainDeferCollision"), TEXT("1"));
	const FCSRoadTerrainMapTests_CVar Interval(TEXT("CSRoad.TerrainMergeInterval"), TEXT("0"));
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ALandscape* Landscape = MakeLandscape(*this, World, 2, 63, [](int32, int32) { return CSRoadTerrainMapTests_Lower; });
	ACSRoadNetworkActor* Network = Landscape ? CSRoadTerrainMapTests_Tiles(*this, World, 128.0f) : nullptr;
	if (!Network) return false;
	ACSRoadSplineActor* Along = CSRoadTerrainMapTests_Road(World, Network, FVector(-11000.0, -4000.0, 0.0), FVector(11000.0, -4000.0, 0.0));
	ACSRoadSplineActor* Mover = CSRoadTerrainMapTests_Road(World, Network, FVector(-6000.0, -11000.0, 0.0), FVector(-6000.0, 11000.0, 0.0));
	if (!TestNotNull(TEXT("roads"), Along) || !TestNotNull(TEXT("roads"), Mover)) return false;
	Network->Rebuild();
	TestTrue(TEXT("built: settled"), Settle(*Network, *Landscape));
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	UCSRoadTerrainRenderer* Renderer = RendererOf(*Network, *Landscape);
	if (!TestNotNull(TEXT("road map"), Map) || !TestNotNull(TEXT("the layer's renderer"), Renderer)) return false;
	TArray<FBox2D> Ignored;
	bool bIgnored = false;
	Network->TakeTerrainGroundChanges(Ignored, bIgnored);
	const FVector Probe(-1000.0, 5000.0, 0.0);
	const TOptional<float> CollisionBefore = Landscape->GetHeightAtLocation(Probe);
	TestTrue(TEXT("built: the collision where the road goes, the ground's (-2 m)"), CollisionBefore.IsSet() && FMath::Abs(CollisionBefore.GetValue() + 200.0f) <= 3.0f);

	// The drag: the landscape busy every other frame (its readbacks on their way, as in the editor). A frame counts the ticks the landscape
	// was not busy at.
	const int32 AsksBefore = Renderer->GetAsks();
	int32 IdleTicks = 0;
	double LastTick = 0.0;
	auto Frame = [&](bool bLand)
	{
		IdleTicks += Landscape->IsUpToDate() ? 1 : 0;
		Network->Tick(0.0f);
		LastTick = FPlatformTime::Seconds();
		FlushRenderingCommands();
		if (bLand && !Landscape->IsUpToDate()) Landscape->ForceUpdateLayersContent();
		FPlatformProcess::Sleep(0.001f);
	};
	int32 Index = 0;
	for (int32 Step = 1; Step <= 10; Step++)
	{
		CSRoadTerrainMapTests_Move(Network, Mover, FVector(-6000.0 + 500.0 * Step, -11000.0, 0.0), FVector(-6000.0 + 500.0 * Step, 11000.0, 0.0));
		Frame(Index++ % 2 == 1);
	}
	for (int32 Wait = 0; Wait < 3000 && (Network->IsBuilding() || Network->IsUpdatePending()); Wait++) Frame(Index++ % 2 == 1);
	const double Built = FPlatformTime::Seconds();
	// Every change of the map asked (the landscape landing every frame now), edits not settled yet.
	const CSRoad::FTerrainLayerSettings Settings = CSRoadTerrainMapTests_Settings(*Network);
	for (int32 Wait = 0; Wait < 50 && !Renderer->Draws(Map->GetSerial(), Settings); Wait++) Frame(true);
	const int32 Asks = Renderer->GetAsks() - AsksBefore;
	TestTrue(FString::Printf(TEXT("drag: asks follow it (%d)"), Asks), Asks > 0);
	TestTrue(FString::Printf(TEXT("drag: never while the landscape was busy (%d asks, %d ticks it was not)"), Asks, IdleTicks), Asks <= IdleTicks);
	TestTrue(TEXT("drag: everything asked"), Renderer->Draws(Map->GetSerial(), Settings));
	TestTrue(TEXT("drag: the landscape's merges landed"), CSRoad::LandLandscapeEdits(*Landscape));
	const int32 Flat = Pressed(*Landscape, CSRoadTerrainMapTests_Lower, 0.0, Network->TerrainHeightOffset, 1.0);
	TestTrue(TEXT("drag: pressed where the road went"), FMath::Abs(FCSRoadTerrainMapTests_Ground(*Landscape).At(Probe.X, Probe.Y) - Flat) <= 3);
	// Edits settle 0.3 s after the last build ended (the network's tick asks for the collision then): ticked no later, none was asked.
	if (LastTick - Built < 0.25)
	{
		const TOptional<float> CollisionDragged = Landscape->GetHeightAtLocation(Probe);
		TestTrue(TEXT("drag, not settled: the collision still the old ground's"), CollisionDragged.IsSet() && FMath::Abs(CollisionDragged.GetValue() + 200.0f) <= 3.0f);
	}
	else AddWarning(TEXT("the drag's last ticks came 0.25 s or more after its last build: edits may have settled, the old collision not checked"));

	TestTrue(TEXT("settled"), Settle(*Network, *Landscape));
	const TOptional<float> CollisionSettled = Landscape->GetHeightAtLocation(Probe);
	TestTrue(TEXT("settled: the collision the new ground's (-30 cm)"), CollisionSettled.IsSet() && FMath::Abs(CollisionSettled.GetValue() - Network->TerrainHeightOffset) <= 3.0f);
	TArray<FBox2D> Changed;
	bool bAll = false;
	TestTrue(TEXT("settled: the ground's changes handed on"), Network->TakeTerrainGroundChanges(Changed, bAll));
	auto Covered = [&Changed, bAll](double X, double Y) { return bAll || Changed.ContainsByPredicate([X, Y](const FBox2D& Box) { return Box.IsInside(FVector2D(X, Y)); }); };
	TestTrue(TEXT("settled: the changes cover where the road went"), Covered(Probe.X, Probe.Y));
	TestTrue(TEXT("settled: and where it was"), Covered(-6000.0, 5000.0));
	TestFalse(TEXT("settled: only where the road went and was"), bAll);
	const FHeights Merged = Read(*Landscape);
	Landscape->RequestLayersContentUpdateForceAll(ELandscapeLayerUpdateMode::Update_All);
	TestTrue(TEXT("every component: landed"), CSRoad::LandLandscapeEdits(*Landscape));
	TestEqual(TEXT("the heightmaps as a merge of every component makes them, byte for byte"), Diff(Merged, Read(*Landscape)), FString());
	return true;
}

#endif
