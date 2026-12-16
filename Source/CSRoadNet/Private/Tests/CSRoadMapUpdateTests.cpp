#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/SplineComponent.h"
#include "CSMeshRenderComponent.h"
#include "CSRoadGraph.h"
#include "CSRoadMapCpu.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadNetworkFile.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "HAL/PlatformProcess.h"
#include "Math/RandomStream.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"

// The road map as the current network (CityEditGpu C3, CSRoadMapGpu.h): written when a build's detection lands whatever tiles stay pending,
// replaced by a build of everything and a whole build, its change log, its mirror on the CPU, synthetic roads, and the CPU's twin of its
// queries.

namespace
{
ACSRoadNetworkActor* CSRoadMapUpdateTests_Network(FAutomationTestBase& Test, UWorld*& OutWorld, float TileSize)
{
	OutWorld = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("editor world"), OutWorld)) return nullptr;
	ACSRoadNetworkActor* Network = OutWorld->SpawnActor<ACSRoadNetworkActor>();
	if (!Test.TestNotNull(TEXT("network"), Network)) return nullptr;
	Network->TileSize = TileSize;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->bLocalUpdate = true;
	return Network;
}

ACSRoadSplineActor* CSRoadMapUpdateTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const TArray<FVector>& Points, const FString& Prefab = TEXT("Medium Road"), bool bCurved = false)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return Road;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = Prefab;
	Road->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::World);
	for (int32 I = 0; I < Points.Num(); I++) Road->Spline->SetSplinePointType(I, bCurved ? ESplinePointType::Curve : ESplinePointType::Linear, I + 1 == Points.Num());
	return Road;
}

void CSRoadMapUpdateTests_Move(ACSRoadSplineActor* Road, const FVector& A, const FVector& B)
{
	Road->Spline->SetLocationAtSplinePoint(0, A, ESplineCoordinateSpace::World);
	Road->Spline->SetLocationAtSplinePoint(1, B, ESplineCoordinateSpace::World);
}

CSRoad::FRoadMapQuery CSRoadMapUpdateTests_Query(double X, double Y, double Reach = 3000.0, uint32 Exclude = CSRoad::RoadMapFlag::Elevated | CSRoad::RoadMapFlag::Tunnel)
{
	CSRoad::FRoadMapQuery Out;
	Out.Point = FVector2D(X, Y);
	Out.Reach = Reach;
	Out.Exclude = Exclude;
	return Out;
}

// The mirror caught up and, bit for bit, the GPU's records; its keys those the map gives the slots.
bool CSRoadMapUpdateTests_MirrorIsGpu(FAutomationTestBase& Test, const CSRoad::FRoadMapGpu& Map, const FString& Case)
{
	if (!Test.TestTrue(Case + TEXT(": the mirror caught up"), Map.CatchUpMirror())) return false;
	const CSRoad::FRoadMapMirror& Mirror = Map.GetMirror();
	Test.TestEqual(Case + TEXT(": the mirror's serial"), Mirror.Serial, Map.GetSerial());
	const TArray<FVector4f> Roads = Map.ReadRoadsForTest();
	const TArray<FVector4f> Nodes = Map.ReadNodesForTest();
	bool bSame = Test.TestEqual(Case + TEXT(": road rows"), Mirror.Roads.Num(), Roads.Num()) && Test.TestEqual(Case + TEXT(": node rows"), Mirror.Nodes.Num(), Nodes.Num());
	if (bSame) bSame = Test.TestTrue(Case + TEXT(": the roads' records bit for bit"), FMemory::Memcmp(Mirror.Roads.GetData(), Roads.GetData(), Roads.Num() * sizeof(FVector4f)) == 0)
		&& Test.TestTrue(Case + TEXT(": the nodes' records bit for bit"), FMemory::Memcmp(Mirror.Nodes.GetData(), Nodes.GetData(), Nodes.Num() * sizeof(FVector4f)) == 0);
	int32 WrongKeys = 0;
	for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++)
	{
		if ((Mirror.RoadFlags(Slot) & CSRoad::RoadMapFlag::Valid) == 0u) continue;
		WrongKeys += Map.SlotOf(Mirror.RoadKeys[int32(Slot)]) == int32(Slot) ? 0 : 1;
	}
	Test.TestEqual(Case + TEXT(": slots whose key the map gives another slot"), WrongKeys, 0);
	return bSame;
}

// A record's rows all zero.
bool CSRoadMapUpdateTests_Zero(const TArray<FVector4f>& Rows, uint32 Slot, uint32 Stride)
{
	if (int64(Slot + 1) * Stride > Rows.Num()) return true;
	for (uint32 Row = 0; Row < Stride; Row++) if (Rows[int32(Slot * Stride + Row)] != FVector4f::Zero()) return false;
	return true;
}

CSRoad::FRoadMapMirror CSRoadMapUpdateTests_Snapshot(const CSRoad::FRoadMapGpu& Map)
{
	Map.CatchUpMirror();
	return Map.GetMirror();
}

uint32 CSRoadMapUpdateTests_Bits(float Value)
{
	uint32 Out;
	FMemory::Memcpy(&Out, &Value, sizeof(Out));
	return Out;
}

// What the network draws of its roads: its road tiles' components (CSTiledMeshSet's "RoadTile_X_Y" on its content), whether a whole build's
// mesh holds one, and its decal instances (drawn by the round DecalInstancesForTest has first).
struct FCSRoadMapUpdateTests_Drawn
{
	int32 Tiles = 0;
	bool bWholeMesh = false;
	int32 Decals = 0;
};

FCSRoadMapUpdateTests_Drawn CSRoadMapUpdateTests_Drawn(ACSRoadNetworkActor* Network)
{
	FCSRoadMapUpdateTests_Drawn Out;
	Network->FinishWrites();
	for (const UCSMeshRenderComponent* Component : CSRoadTest::Built<UCSMeshRenderComponent>(Network)) Out.Tiles += IsValid(Component) && Component->GetName().StartsWith(TEXT("RoadTile")) ? 1 : 0;
	const ACSRoadNetworkContent* Content = Network->GetContent();
	Out.bWholeMesh = Content && Content->RoadMesh && Content->RoadMesh->GetGpuMesh() != nullptr;
	Out.Decals = Network->DecalInstancesForTest().Num();
	return Out;
}
}

// A road moved while the tiles are written one a batch: once its build has run (one tile written, the rest pending), the map holds the
// road where it is now and nothing where it was; the builds that write the backlog after it leave the map as it is.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadMapPendingTest, "PCGPlugins.CSRoadNet.City.RoadMapPending",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadMapPendingTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = CSRoadMapUpdateTests_Network(*this, World, 64.0f);
	if (!Network) return false;
	ACSRoadSplineActor* Along = CSRoadMapUpdateTests_Road(World, Network, { FVector(0.0, 0.0, 0.0), FVector(32000.0, 0.0, 0.0) });
	ACSRoadSplineActor* Across = CSRoadMapUpdateTests_Road(World, Network, { FVector(10000.0, -8000.0, 0.0), FVector(10000.0, 8000.0, 0.0) });
	if (!TestNotNull(TEXT("roads"), Along) || !TestNotNull(TEXT("roads"), Across)) return false;
	Network->Rebuild();
	Network->FinishWrites();
	const FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("road map"), Map)) return false;
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestEqual(TEXT("built: no tile pending"), Network->PendingTiles, 0);

	// One tile a batch: the edit dirties the tiles where the crossing was and where it is now, and more.
	Network->MaxTilesPerBatch = 1;
	const FRoadMapSerial Before = Map->GetSerial();
	CSRoadMapUpdateTests_Move(Across, FVector(26000.0, -8000.0, 0.0), FVector(26000.0, 8000.0, 0.0));
	CSRoadTest::TickBuild(Network);
	TestEqual(TEXT("moved: error"), Network->LastError, FString());
	TestTrue(FString::Printf(TEXT("moved: one tile written (%d), others pending (%d)"), Network->TilesRebuilt, Network->PendingTiles), Network->TilesRebuilt <= 1 && Network->PendingTiles > 0);
	TestEqual(TEXT("moved: one update of the map"), uint32(Map->GetSerial() - Before), 1u);
	const TArray<FRoadMapAnswer> A = Map->QueryForTest({ CSRoadMapUpdateTests_Query(26000.0, 3000.0), CSRoadMapUpdateTests_Query(26000.0, 0.0, 1500.0),
		CSRoadMapUpdateTests_Query(10000.0, 3000.0, 1500.0), CSRoadMapUpdateTests_Query(10000.0, 0.0, 1500.0) });
	if (TestEqual(TEXT("moved: answers"), A.Num(), 4))
	{
		TestTrue(TEXT("moved, tiles pending: the north arm where it is now"), A[0].OnRoad != RoadMapNone);
		TestTrue(TEXT("moved, tiles pending: the crossing where it is now"), A[1].Junction != RoadMapNone && A[1].JunctionRoads == 4);
		TestTrue(TEXT("moved, tiles pending: nothing where the north arm was"), A[2].OnRoad == RoadMapNone);
		TestTrue(TEXT("moved, tiles pending: no junction where the crossing was"), A[3].Junction == RoadMapNone);
	}
	// The backlog: tiles written, the map as it was.
	const FRoadMapSerial Moved = Map->GetSerial();
	for (int32 Batch = 0; Batch < 100 && Network->PendingTiles > 0; Batch++) CSRoadTest::TickBuild(Network);
	TestEqual(TEXT("backlog: tiles left pending"), Network->PendingTiles, 0);
	TestEqual(TEXT("backlog: the map untouched"), Map->GetSerial(), Moved);
	CSRoadMapUpdateTests_MirrorIsGpu(*this, *Map, TEXT("backlog"));
	return true;
}

// Another tile size: a build of everything, one tile a batch. Right after its first batch, every road is in the map in the slot it had, its
// record bit for bit as before (the roads' geometry has nothing of the tiles); the change is everything.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadMapTileSizeTest, "PCGPlugins.CSRoadNet.City.RoadMapTileSize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadMapTileSizeTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = CSRoadMapUpdateTests_Network(*this, World, 128.0f);
	if (!Network) return false;
	for (int32 I = 0; I < 3; I++)
	{
		const double At = 6000.0 + I * 12000.0;
		const bool bRoads = CSRoadMapUpdateTests_Road(World, Network, { FVector(0.0, At, 0.0), FVector(30000.0, At, 0.0) }) != nullptr
			&& CSRoadMapUpdateTests_Road(World, Network, { FVector(At, 0.0, 0.0), FVector(At, 30000.0, 0.0) }) != nullptr;
		if (!TestTrue(TEXT("roads"), bRoads)) return false;
	}
	Network->Rebuild();
	Network->FinishWrites();
	const FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("road map"), Map)) return false;
	const int32 Roads = Map->NumRoads();
	TestTrue(TEXT("placed: roads in the map"), Roads > 6);
	const FRoadMapMirror Before = CSRoadMapUpdateTests_Snapshot(*Map);
	const FRoadMapSerial Serial = Map->GetSerial();

	Network->MaxTilesPerBatch = 1;
	Network->TileSize = 64.0f;
	Network->Rebuild();
	TestEqual(TEXT("resized: error"), Network->LastError, FString());
	TestTrue(FString::Printf(TEXT("resized: tiles pending (%d)"), Network->PendingTiles), Network->PendingTiles > 0);
	TestEqual(TEXT("resized: roads in the map"), Map->NumRoads(), Roads);
	TestTrue(TEXT("resized: the change is everything"), Map->ChangesSince(Serial).bAll);
	CSRoadMapUpdateTests_MirrorIsGpu(*this, *Map, TEXT("resized"));
	const FRoadMapMirror& After = Map->GetMirror();
	if (TestEqual(TEXT("resized: road slots"), After.RoadSlots, Before.RoadSlots) && TestEqual(TEXT("resized: node slots"), After.NodeSlots, Before.NodeSlots))
	{
		TestTrue(TEXT("resized: the roads' records and slots as before, bit for bit"), FMemory::Memcmp(After.Roads.GetData(), Before.Roads.GetData(), Before.Roads.Num() * sizeof(FVector4f)) == 0);
		TestTrue(TEXT("resized: the nodes' records and slots as before, bit for bit"), FMemory::Memcmp(After.Nodes.GetData(), Before.Nodes.GetData(), Before.Nodes.Num() * sizeof(FVector4f)) == 0);
		TestTrue(TEXT("resized: the keys as before"), After.RoadKeys == Before.RoadKeys && After.NodeKeys == Before.NodeKeys);
	}
	return true;
}

// The mirror, bit for bit the GPU's records after a whole build, a build of everything in tiles, a road moved and a road taken away; and
// IsMirrorAt as it catches up.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadMapMirrorTest, "PCGPlugins.CSRoadNet.City.RoadMapMirror",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadMapMirrorTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = CSRoadMapUpdateTests_Network(*this, World, 64.0f);
	if (!Network) return false;
	CSRoadMapUpdateTests_Road(World, Network, { FVector(0.0, 0.0, 0.0), FVector(20000.0, 0.0, 0.0) });
	ACSRoadSplineActor* Across = CSRoadMapUpdateTests_Road(World, Network, { FVector(10000.0, -8000.0, 0.0), FVector(10000.0, 8000.0, 0.0) });
	ACSRoadSplineActor* Spur = CSRoadMapUpdateTests_Road(World, Network, { FVector(4000.0, 0.0, 0.0), FVector(4000.0, 7000.0, 0.0) }, TEXT("Small Road"));
	if (!TestNotNull(TEXT("roads"), Across) || !TestNotNull(TEXT("roads"), Spur)) return false;

	Network->bLocalUpdate = false;
	Network->Rebuild();
	const FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("road map"), Map)) return false;
	CSRoadMapUpdateTests_MirrorIsGpu(*this, *Map, TEXT("whole"));
	Network->bLocalUpdate = true;
	Network->Rebuild();
	Network->FinishWrites();
	CSRoadMapUpdateTests_MirrorIsGpu(*this, *Map, TEXT("tiles"));
	// Not waited for: behind until it lands, never ahead.
	CSRoadMapUpdateTests_Move(Across, FVector(13000.0, -8000.0, 0.0), FVector(13000.0, 8000.0, 0.0));
	CSRoadTest::TickBuild(Network);
	const FRoadMapSerial Moved = Map->GetSerial();
	const bool bAt = Map->IsMirrorAt(Moved);
	const FRoadMapSerial Seen = Map->GetMirror().Serial;
	TestTrue(TEXT("moved: the mirror never ahead of the map, and at its serial once IsMirrorAt says so"), Seen <= Moved && (!bAt || Seen == Moved));
	CSRoadMapUpdateTests_MirrorIsGpu(*this, *Map, TEXT("moved"));
	TestTrue(TEXT("moved: caught up"), Map->IsMirrorAt(Moved) && Map->IsMirrorAt(0));
	Spur->Destroy();
	CSRoadTest::TickBuild(Network);
	CSRoadMapUpdateTests_MirrorIsGpu(*this, *Map, TEXT("taken away"));
	TestEqual(TEXT("the change log's boxes held every record that landed"), Map->LooseMissesForTest(), 0);
	return true;
}

// The change log: one serial an update, none for a build that changes no road; every record that changed (bit for bit) within a box logged
// since; a history overflowed, a serial of no map, of another map or from before a Replace or a Reset: everything.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadMapChangesTest, "PCGPlugins.CSRoadNet.City.RoadMapChanges",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadMapChangesTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = CSRoadMapUpdateTests_Network(*this, World, 64.0f);
	if (!Network) return false;
	CSRoadMapUpdateTests_Road(World, Network, { FVector(0.0, 0.0, 0.0), FVector(30000.0, 0.0, 0.0) });
	ACSRoadSplineActor* Across = CSRoadMapUpdateTests_Road(World, Network, { FVector(10000.0, -8000.0, 0.0), FVector(10000.0, 8000.0, 0.0) });
	CSRoadMapUpdateTests_Road(World, Network, { FVector(22000.0, 0.0, 0.0), FVector(22000.0, 9000.0, 0.0) }, TEXT("Small Road"));
	if (!TestNotNull(TEXT("roads"), Across)) return false;
	Network->Rebuild();
	Network->FinishWrites();
	const FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("road map"), Map)) return false;

	// Every record that differs, its box before and after within a box logged.
	auto Covered = [&](const FString& Case, const FRoadMapMirror& Was, const FRoadMapMirror& Now, const FRoadMapChanges& Changes)
	{
		TestFalse(Case + TEXT(": not everything"), Changes.bAll);
		auto Within = [&Changes](const FBox2D& Box)
		{
			if (!Box.bIsValid) return true;
			for (const FBox2D& Logged : Changes.Boxes) if (Box.Min.X >= Logged.Min.X && Box.Min.Y >= Logged.Min.Y && Box.Max.X <= Logged.Max.X && Box.Max.Y <= Logged.Max.Y) return true;
			return false;
		};
		int32 Changed = 0;
		int32 Outside = 0;
		const uint32 RoadSlots = FMath::Max(Was.RoadSlots, Now.RoadSlots);
		for (uint32 Slot = 0; Slot < RoadSlots; Slot++)
		{
			const bool bWas = Slot < Was.RoadSlots;
			const bool bNow = Slot < Now.RoadSlots;
			const bool bSame = bWas && bNow && FMemory::Memcmp(&Was.Roads[int32(Slot * RoadMapRoadStride)], &Now.Roads[int32(Slot * RoadMapRoadStride)], RoadMapRoadStride * sizeof(FVector4f)) == 0;
			if (bSame) continue;
			Changed++;
			if (bWas && (Was.RoadFlags(Slot) & RoadMapFlag::Valid) != 0u && !Within(Was.RoadBox(Slot))) Outside++;
			if (bNow && (Now.RoadFlags(Slot) & RoadMapFlag::Valid) != 0u && !Within(Now.RoadBox(Slot))) Outside++;
		}
		const uint32 NodeSlots = FMath::Max(Was.NodeSlots, Now.NodeSlots);
		for (uint32 Slot = 0; Slot < NodeSlots; Slot++)
		{
			const bool bWas = Slot < Was.NodeSlots;
			const bool bNow = Slot < Now.NodeSlots;
			const bool bSame = bWas && bNow && FMemory::Memcmp(&Was.Nodes[int32(Slot * RoadMapNodeStride)], &Now.Nodes[int32(Slot * RoadMapNodeStride)], RoadMapNodeStride * sizeof(FVector4f)) == 0;
			if (bSame) continue;
			Changed++;
			auto NodeBox = [](const FRoadMapMirror& M, uint32 S) { const FVector At = M.NodeAt(S); return FBox2D(FVector2D(At) - FVector2D(M.NodeReach(S)), FVector2D(At) + FVector2D(M.NodeReach(S))); };
			if (bWas && Was.NodeRoadCount(Slot) > 0 && !Within(NodeBox(Was, Slot))) Outside++;
			if (bNow && Now.NodeRoadCount(Slot) > 0 && !Within(NodeBox(Now, Slot))) Outside++;
		}
		TestTrue(Case + TEXT(": some records changed"), Changed > 0);
		TestEqual(Case + FString::Printf(TEXT(": records changed (%d) outside every box logged (%d boxes)"), Changed, Changes.Boxes.Num()), Outside, 0);
	};

	const FRoadMapMirror Placed = CSRoadMapUpdateTests_Snapshot(*Map);
	const FRoadMapSerial S0 = Map->GetSerial();
	CSRoadMapUpdateTests_Move(Across, FVector(12500.0, -8000.0, 0.0), FVector(12500.0, 8000.0, 0.0));
	CSRoadTest::TickBuild(Network);
	TestEqual(TEXT("moved: one serial"), uint32(Map->GetSerial() - S0), 1u);
	Covered(TEXT("moved"), Placed, CSRoadMapUpdateTests_Snapshot(*Map), Map->ChangesSince(S0));
	const FRoadMapChanges None = Map->ChangesSince(Map->GetSerial());
	TestTrue(TEXT("seen now: nothing"), !None.bAll && None.Boxes.Num() == 0 && None.Serial == Map->GetSerial());
	// A build that changes no road: no update.
	const FRoadMapSerial S1 = Map->GetSerial();
	Network->RequestRebuild();
	CSRoadTest::TickBuild(Network);
	TestEqual(TEXT("no road changed: no update"), Map->GetSerial(), S1);
	TestTrue(TEXT("never seen: everything"), Map->ChangesSince(0).bAll);
	TestEqual(TEXT("the change log's boxes held every record that landed"), Map->LooseMissesForTest(), 0);

	// The log's bounds, on a map of its own: eight updates kept.
	FRoadMapGpu Own(FVector2D(0.0, 0.0));
	Own.SetHistoryLimitsForTest(8, 64);
	auto Road = [](double X)
	{
		FRoadMapSyntheticRoad Out;
		Out.Key = 1;
		Out.StartNode = 11;
		Out.EndNode = 12;
		Out.Start = FVector(X, 0.0, 0.0);
		Out.End = FVector(X, 10000.0, 0.0);
		return Out;
	};
	Own.WriteSyntheticForTest({ Road(0.0) });
	const FRoadMapSerial First = Own.GetSerial();
	for (int32 I = 1; I <= 20; I++) Own.WriteSyntheticForTest({ Road(I * 20000.0) });
	TestTrue(TEXT("overflowed: everything"), Own.ChangesSince(First).bAll);
	const FRoadMapChanges Recent = Own.ChangesSince(Own.GetSerial() - 3);
	TestFalse(TEXT("the last three: not everything"), Recent.bAll);
	FBox2D Logged(ForceInit);
	for (const FBox2D& Box : Recent.Boxes) Logged += Box;
	TestTrue(TEXT("the last three: where the road was and is"), Logged.bIsValid && Logged.IsInside(FVector2D(17.5 * 20000.0, 5000.0)) && Logged.IsInside(FVector2D(20.0 * 20000.0 + 1.0, 5000.0)) && !Logged.IsInside(FVector2D(10.0 * 20000.0, 5000.0)));
	TestTrue(TEXT("another map's serial: everything"), Own.ChangesSince(Map->GetSerial()).bAll && Map->ChangesSince(Own.GetSerial()).bAll);
	const FRoadMapSerial BeforeReplace = Own.GetSerial();
	Own.Replace({}, nullptr, FTransform::Identity);
	TestTrue(TEXT("replaced: everything"), Own.ChangesSince(BeforeReplace).bAll);
	TestEqual(TEXT("replaced with nothing: no road"), Own.NumRoads(), 0);
	const FRoadMapSerial BeforeReset = Own.GetSerial();
	Own.Reset();
	TestTrue(TEXT("reset: everything"), Own.ChangesSince(BeforeReset).bAll);
	TestTrue(TEXT("the map of its own: the mirror caught up"), Own.CatchUpMirror());
	return true;
}

// Roads taken away leave nothing: an isolated road (no detection round trip: its tiles hold no road now), the branch of a T, then every road.
// Each slot let go is zero in every row on the GPU and in the mirror; nothing is found where they were; with every road gone, no road tile
// or decal is drawn either.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadMapRemoveTest, "PCGPlugins.CSRoadNet.City.RoadMapRemove",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadMapRemoveTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = CSRoadMapUpdateTests_Network(*this, World, 64.0f);
	if (!Network) return false;
	ACSRoadSplineActor* Main = CSRoadMapUpdateTests_Road(World, Network, { FVector(0.0, 0.0, 0.0), FVector(20000.0, 0.0, 0.0) });
	ACSRoadSplineActor* Branch = CSRoadMapUpdateTests_Road(World, Network, { FVector(10000.0, 0.0, 0.0), FVector(10000.0, 8000.0, 0.0) });
	ACSRoadSplineActor* Alone = CSRoadMapUpdateTests_Road(World, Network, { FVector(0.0, 30000.0, 0.0), FVector(6000.0, 30000.0, 0.0) });
	if (!TestNotNull(TEXT("roads"), Main) || !TestNotNull(TEXT("roads"), Branch) || !TestNotNull(TEXT("roads"), Alone)) return false;
	Network->Rebuild();
	Network->FinishWrites();
	const FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("road map"), Map)) return false;
	CSRoadMapUpdateTests_MirrorIsGpu(*this, *Map, TEXT("placed"));

	// The slots taken away between two states: zero on the GPU and in the mirror.
	auto Gone = [&](const FString& Case, const FRoadMapMirror& Was)
	{
		CSRoadMapUpdateTests_MirrorIsGpu(*this, *Map, Case);
		const FRoadMapMirror& Now = Map->GetMirror();
		const TArray<FVector4f> Roads = Map->ReadRoadsForTest();
		const TArray<FVector4f> Nodes = Map->ReadNodesForTest();
		int32 Freed = 0;
		int32 Left = 0;
		for (uint32 Slot = 0; Slot < Was.RoadSlots; Slot++)
		{
			if ((Was.RoadFlags(Slot) & RoadMapFlag::Valid) == 0u || Map->SlotOf(Was.RoadKeys[int32(Slot)]) != INDEX_NONE) continue;
			// Its key gone, its slot given to nothing else: every row zero.
			if ((Now.RoadFlags(Slot) & RoadMapFlag::Valid) != 0u) continue;
			Freed++;
			Left += CSRoadMapUpdateTests_Zero(Roads, Slot, RoadMapRoadStride) && CSRoadMapUpdateTests_Zero(Now.Roads, Slot, RoadMapRoadStride) ? 0 : 1;
		}
		for (uint32 Slot = 0; Slot < Was.NodeSlots; Slot++)
		{
			if (Was.NodeRoadCount(Slot) == 0 || Map->NodeSlotOf(Was.NodeKeys[int32(Slot)]) != INDEX_NONE || Now.NodeRoadCount(Slot) > 0) continue;
			Freed++;
			Left += CSRoadMapUpdateTests_Zero(Nodes, Slot, RoadMapNodeStride) && CSRoadMapUpdateTests_Zero(Now.Nodes, Slot, RoadMapNodeStride) ? 0 : 1;
		}
		TestTrue(Case + TEXT(": slots let go"), Freed > 0);
		TestEqual(Case + TEXT(": slots let go with something left in them"), Left, 0);
		const FUintVector2 Drops = Map->DropsForTest();
		TestTrue(Case + TEXT(": nothing dropped from the grid"), Drops.X == 0u && Drops.Y == 0u);
	};

	FRoadMapMirror Was = CSRoadMapUpdateTests_Snapshot(*Map);
	const int32 Before = Map->NumRoads();
	Alone->Destroy();
	CSRoadTest::TickBuild(Network);
	TestEqual(TEXT("alone: error"), Network->LastError, FString());
	TestTrue(TEXT("alone: fewer roads"), Map->NumRoads() < Before);
	Gone(TEXT("alone"), Was);
	TArray<FRoadMapAnswer> A = Map->QueryForTest({ CSRoadMapUpdateTests_Query(3000.0, 30000.0, 2000.0) });
	if (TestEqual(TEXT("alone: answers"), A.Num(), 1)) TestTrue(TEXT("alone: nothing where it was"), A[0].OnRoad == RoadMapNone && A[0].Road == RoadMapNone);

	Was = CSRoadMapUpdateTests_Snapshot(*Map);
	Branch->Destroy();
	CSRoadTest::TickBuild(Network);
	Gone(TEXT("branch"), Was);
	A = Map->QueryForTest({ CSRoadMapUpdateTests_Query(10000.0, 4000.0, 1500.0), CSRoadMapUpdateTests_Query(10000.0, 0.0, 1500.0) });
	if (TestEqual(TEXT("branch: answers"), A.Num(), 2))
	{
		TestTrue(TEXT("branch: nothing where it was"), A[0].OnRoad == RoadMapNone);
		TestTrue(TEXT("branch: the main road, no junction"), A[1].OnRoad != RoadMapNone && A[1].Junction == RoadMapNone);
	}

	const FCSRoadMapUpdateTests_Drawn Standing = CSRoadMapUpdateTests_Drawn(Network);
	TestTrue(FString::Printf(TEXT("the main road: its tiles drawn (%d, %d decals)"), Standing.Tiles, Standing.Decals), Standing.Tiles > 0);
	Main->Destroy();
	CSRoadTest::TickBuild(Network);
	AddInfo(FString::Printf(TEXT("every road taken away: \"%s\""), *Network->LastError));
	TestEqual(TEXT("none left: roads"), Map->NumRoads(), 0);
	TestEqual(TEXT("none left: nodes"), Map->NumNodes(), 0);
	// Nothing drawn of the roads either, as the map has it: no road tile, no decal, the counts with them.
	const FCSRoadMapUpdateTests_Drawn Cleared = CSRoadMapUpdateTests_Drawn(Network);
	TestTrue(FString::Printf(TEXT("none left: nothing drawn of the roads (%d road tiles, %d decals; counted: %d tiles, %d roads, %d decal instances)"), Cleared.Tiles, Cleared.Decals,
		Network->NumTiles, Network->NumRoads, Network->NumMarkingInstances), Cleared.Tiles == 0 && Cleared.Decals == 0 && !Cleared.bWholeMesh && Network->NumTiles == 0 && Network->NumRoads == 0
		&& Network->NumMarkingInstances == 0);
	if (TestTrue(TEXT("none left: the mirror caught up"), Map->CatchUpMirror()))
	{
		const FRoadMapMirror& Now = Map->GetMirror();
		const TArray<FVector4f> Roads = Map->ReadRoadsForTest();
		int32 Left = 0;
		for (uint32 Slot = 0; Slot < Now.RoadSlots; Slot++) Left += CSRoadMapUpdateTests_Zero(Roads, Slot, RoadMapRoadStride) && CSRoadMapUpdateTests_Zero(Now.Roads, Slot, RoadMapRoadStride) ? 0 : 1;
		TestEqual(TEXT("none left: slots with something left"), Left, 0);
	}
	return true;
}

// Synthetic roads on a map of their own: a T of three straight roads (one node key in common), an elevated road across; what the queries
// find; one road taken out; the mirror bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadMapSyntheticTest, "PCGPlugins.CSRoadNet.City.RoadMapSynthetic",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadMapSyntheticTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	FRoadMapGpu Map(FVector2D(-6400.0, 0.0));
	auto Road = [](uint64 Key, uint64 StartNode, uint64 EndNode, const FVector& Start, const FVector& End, uint32 Flags = 0u)
	{
		FRoadMapSyntheticRoad Out;
		Out.Key = Key;
		Out.StartNode = StartNode;
		Out.EndNode = EndNode;
		Out.Start = Start;
		Out.End = End;
		Out.HalfWidth = 300.0;
		Out.Flags = Flags;
		return Out;
	};
	const FRoadMapSerial Before = Map.GetSerial();
	Map.WriteSyntheticForTest({ Road(1, 101, 102, FVector(0.0, 0.0, 0.0), FVector(10000.0, 0.0, 0.0)), Road(2, 102, 103, FVector(10000.0, 0.0, 0.0), FVector(20000.0, 0.0, 0.0)),
		Road(3, 102, 104, FVector(10000.0, 0.0, 0.0), FVector(10000.0, 8000.0, 0.0)), Road(4, 105, 106, FVector(15000.0, -5000.0, 500.0), FVector(15000.0, 5000.0, 500.0), RoadMapFlag::Elevated) });
	TestEqual(TEXT("one update"), uint32(Map.GetSerial() - Before), 1u);
	TestEqual(TEXT("roads"), Map.NumRoads(), 4);
	TestEqual(TEXT("nodes"), Map.NumNodes(), 6);
	const TArray<FRoadMapAnswer> A = Map.QueryForTest({ CSRoadMapUpdateTests_Query(5000.0, 0.0), CSRoadMapUpdateTests_Query(5000.0, 500.0), CSRoadMapUpdateTests_Query(10000.0, 4000.0),
		CSRoadMapUpdateTests_Query(10400.0, 400.0, 1500.0), CSRoadMapUpdateTests_Query(15000.0, 3000.0, 100.0), CSRoadMapUpdateTests_Query(15000.0, 3000.0, 100.0, 0u) });
	if (TestEqual(TEXT("answers"), A.Num(), 6))
	{
		TestTrue(FString::Printf(TEXT("on the first road, its edge %.3f cm away"), A[0].Dist), A[0].OnRoad == uint32(Map.SlotOf(1)) && FMath::IsNearlyEqual(A[0].Dist, -300.0, 0.05) && FMath::Abs(A[0].SurfaceZ) < 0.01);
		TestTrue(FString::Printf(TEXT("beside it: off, its edge %.3f cm away"), A[1].Dist), A[1].OnRoad == RoadMapNone && FMath::IsNearlyEqual(A[1].Dist, 200.0, 0.05) && A[1].Road == uint32(Map.SlotOf(1)));
		TestTrue(TEXT("on the branch"), A[2].OnRoad == uint32(Map.SlotOf(3)));
		TestTrue(FString::Printf(TEXT("the T: a junction of %d roads"), A[3].JunctionRoads), A[3].Junction == uint32(Map.NodeSlotOf(102)) && A[3].JunctionRoads == 3);
		TestTrue(TEXT("the elevated road: left out by default"), A[4].OnRoad == RoadMapNone);
		TestTrue(FString::Printf(TEXT("the elevated road: found when asked, at %.2f cm"), A[5].SurfaceZ), A[5].OnRoad == uint32(Map.SlotOf(4)) && FMath::IsNearlyEqual(A[5].SurfaceZ, 500.0, 0.01));
	}
	CSRoadMapUpdateTests_MirrorIsGpu(*this, Map, TEXT("written"));
	// The record the CPU makes for a road is the one the map holds (RoadMapSyntheticRecordForTest), and the walk over its surface the CPU's
	// twins share (RoadMapSurfaceCpu) has a point of the road in a triangle and one beside it in none.
	{
		const FRoadMapMirror& Mirror = Map.GetMirror();
		const uint32 Slot = uint32(Map.SlotOf(1));
		const FVector4f* Record = RoadMapRecordCpu(Mirror, Slot);
		const TArray<FVector4f> Made = RoadMapSyntheticRecordForTest(Road(1, 101, 102, FVector(0.0, 0.0, 0.0), FVector(10000.0, 0.0, 0.0)), Map.GetOrigin(),
			uint32(Map.NodeSlotOf(101)), uint32(Map.NodeSlotOf(102)), Map.PrefabId(TEXT("Synthetic")));
		TestTrue(TEXT("the synthetic record, bit for bit the map's"), Record && Made.Num() == int32(RoadMapRoadStride) && FMemory::Memcmp(Made.GetData(), Record, RoadMapRoadStride * sizeof(FVector4f)) == 0);
		auto Inside = [Record](const FVector2f& P)
		{
			bool bIn = false;
			RoadMapSurfaceCpu(Record, [](uint32, const FVector2f&, const FVector2f&) { return true; }, [&P, &bIn](const FVector3f& A, const FVector3f& B, const FVector3f& C)
			{
				float Z;
				bIn = RoadMapInTriangleCpu(P, A, B, C, Z);
				return !bIn;
			});
			return bIn;
		};
		const FVector2f On(float(5000.0 - Map.GetOrigin().X), float(0.0 - Map.GetOrigin().Y));
		const FVector2f Beside(float(5000.0 - Map.GetOrigin().X), float(500.0 - Map.GetOrigin().Y));
		TestTrue(TEXT("the surface's walk: on the road, in a triangle; beside it, in none"), Record && Inside(On) && !Inside(Beside));
	}
	Map.WriteSyntheticForTest({}, { 3 });
	TestEqual(TEXT("branch taken out: roads"), Map.NumRoads(), 3);
	const TArray<FRoadMapAnswer> B = Map.QueryForTest({ CSRoadMapUpdateTests_Query(10000.0, 4000.0), CSRoadMapUpdateTests_Query(10400.0, 400.0, 1500.0) });
	if (TestEqual(TEXT("branch taken out: answers"), B.Num(), 2))
	{
		TestTrue(TEXT("branch taken out: nothing where it was"), B[0].OnRoad == RoadMapNone);
		TestTrue(TEXT("branch taken out: no junction"), B[1].Junction == RoadMapNone);
	}
	CSRoadMapUpdateTests_MirrorIsGpu(*this, Map, TEXT("taken out"));
	const FUintVector2 Drops = Map.DropsForTest();
	TestTrue(TEXT("nothing dropped from the grid"), Drops.X == 0u && Drops.Y == 0u);
	TestEqual(TEXT("the change log's boxes held every record"), Map.LooseMissesForTest(), 0);
	return true;
}

// A synthetic road where a network built a straight one, of its half width: the same answers on a 0.5 m grid along its middle (away from
// its ends, where the built road's end nodes are), within a centimetre.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadMapSyntheticBuildTest, "PCGPlugins.CSRoadNet.City.RoadMapSyntheticMatchesBuild",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadMapSyntheticBuildTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = CSRoadMapUpdateTests_Network(*this, World, 64.0f);
	if (!Network) return false;
	if (!TestNotNull(TEXT("road"), CSRoadMapUpdateTests_Road(World, Network, { FVector(0.0, 0.0, 0.0), FVector(20000.0, 0.0, 0.0) }))) return false;
	Network->Rebuild();
	Network->FinishWrites();
	const FRoadMapGpu* Built = Network->GetRoadMap();
	if (!TestNotNull(TEXT("road map"), Built) || !TestTrue(TEXT("mirror"), Built->CatchUpMirror())) return false;
	const FRoadMapMirror& Mirror = Built->GetMirror();
	uint32 Slot = RoadMapNone;
	for (uint32 S = 0; S < Mirror.RoadSlots; S++) if ((Mirror.RoadFlags(S) & RoadMapFlag::Valid) != 0u) Slot = S;
	if (!TestTrue(TEXT("a road in the map"), Slot != RoadMapNone)) return false;
	FRoadMapGpu Synthetic(Built->GetOrigin());
	FRoadMapSyntheticRoad Road;
	Road.Key = 1;
	Road.StartNode = 1;
	Road.EndNode = 2;
	Road.Start = FVector(0.0, 0.0, 0.0);
	Road.End = FVector(20000.0, 0.0, 0.0);
	Road.HalfWidth = Mirror.RoadHalfWidth(Slot);
	Synthetic.WriteSyntheticForTest({ Road });
	TArray<FRoadMapQuery> Queries;
	for (double X = 4000.0; X <= 16000.0; X += 500.0) for (double Y = -2000.0; Y <= 2000.0; Y += 50.0) Queries.Add(CSRoadMapUpdateTests_Query(X, Y + 3.0));
	const TArray<FRoadMapAnswer> FromBuild = Built->QueryForTest(Queries);
	const TArray<FRoadMapAnswer> FromSynthetic = Synthetic.QueryForTest(Queries);
	if (!TestEqual(TEXT("answers"), FromBuild.Num(), Queries.Num()) || !TestEqual(TEXT("answers"), FromSynthetic.Num(), Queries.Num())) return false;
	int32 Side = 0;
	int32 Dist = 0;
	double Most = 0.0;
	for (int32 I = 0; I < Queries.Num(); I++)
	{
		const double Error = FMath::Abs(FromBuild[I].Dist - FromSynthetic[I].Dist);
		Most = FMath::Max(Most, Error);
		const bool bEdge = FMath::Abs(FromBuild[I].Dist) < 1.0;
		if ((FromBuild[I].OnRoad != RoadMapNone) != (FromSynthetic[I].OnRoad != RoadMapNone) && !bEdge && Side++ < 4) AddError(FString::Printf(TEXT("(%.0f, %.0f): on a road %d built, %d synthetic"), Queries[I].Point.X, Queries[I].Point.Y, FromBuild[I].OnRoad != RoadMapNone, FromSynthetic[I].OnRoad != RoadMapNone));
		if (Error > 1.0 && Dist++ < 4) AddError(FString::Printf(TEXT("(%.0f, %.0f): the edge %.2f cm away built, %.2f synthetic"), Queries[I].Point.X, Queries[I].Point.Y, FromBuild[I].Dist, FromSynthetic[I].Dist));
	}
	AddInfo(FString::Printf(TEXT("%d points; half width %.1f cm; the largest difference %.3f cm"), Queries.Num(), Road.HalfWidth, Most));
	return true;
}

// A whole build (bLocalUpdate off) replaces the map at every build: the change is everything, the content the network's; a build in tiles
// after it replaces it again; a network left with no road empties it, and lets go of the whole mesh and its decals.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadMapWholeTest, "PCGPlugins.CSRoadNet.City.RoadMapWhole",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadMapWholeTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = CSRoadMapUpdateTests_Network(*this, World, 64.0f);
	if (!Network) return false;
	Network->bLocalUpdate = false;
	ACSRoadSplineActor* Along = CSRoadMapUpdateTests_Road(World, Network, { FVector(0.0, 0.0, 0.0), FVector(20000.0, 0.0, 0.0) });
	ACSRoadSplineActor* Across = CSRoadMapUpdateTests_Road(World, Network, { FVector(10000.0, -8000.0, 0.0), FVector(10000.0, 8000.0, 0.0) });
	if (!TestNotNull(TEXT("roads"), Along) || !TestNotNull(TEXT("roads"), Across)) return false;
	Network->Rebuild();
	const FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("road map"), Map)) return false;
	TestEqual(TEXT("whole: the map's roads"), Map->NumRoads(), Network->NumRoads);
	CSRoadMapUpdateTests_MirrorIsGpu(*this, *Map, TEXT("whole"));
	const FRoadMapSerial S0 = Map->GetSerial();
	CSRoadMapUpdateTests_Move(Across, FVector(14000.0, -8000.0, 0.0), FVector(14000.0, 8000.0, 0.0));
	Network->Rebuild();
	TestTrue(TEXT("whole, moved: everything"), Map->ChangesSince(S0).bAll);
	TArray<FRoadMapAnswer> A = Map->QueryForTest({ CSRoadMapUpdateTests_Query(14000.0, 3000.0), CSRoadMapUpdateTests_Query(10000.0, 3000.0, 1500.0) });
	if (TestEqual(TEXT("whole, moved: answers"), A.Num(), 2)) TestTrue(TEXT("whole, moved: where it is, not where it was"), A[0].OnRoad != RoadMapNone && A[1].OnRoad == RoadMapNone);
	CSRoadMapUpdateTests_MirrorIsGpu(*this, *Map, TEXT("whole, moved"));
	const FRoadMapSerial S1 = Map->GetSerial();
	Network->bLocalUpdate = true;
	Network->Rebuild();
	Network->FinishWrites();
	TestTrue(TEXT("tiles after whole: everything"), Map->ChangesSince(S1).bAll);
	TestEqual(TEXT("tiles after whole: the map's roads"), Map->NumRoads(), Network->NumRoads);
	CSRoadMapUpdateTests_MirrorIsGpu(*this, *Map, TEXT("tiles after whole"));
	// Whole again (the tiles go), then every road taken away: the map empty, and nothing drawn of the roads (the whole mesh let go, its decals
	// with it).
	Network->bLocalUpdate = false;
	Network->Rebuild();
	const FCSRoadMapUpdateTests_Drawn Standing = CSRoadMapUpdateTests_Drawn(Network);
	TestTrue(FString::Printf(TEXT("whole again: its mesh drawn, no road tile (%d), %d decals"), Standing.Tiles, Standing.Decals), Standing.bWholeMesh && Standing.Tiles == 0);
	Along->Destroy();
	Across->Destroy();
	Network->Rebuild();
	AddInfo(FString::Printf(TEXT("whole, every road taken away: \"%s\""), *Network->LastError));
	TestEqual(TEXT("whole, no road: the map empty"), Map->NumRoads(), 0);
	const FCSRoadMapUpdateTests_Drawn Cleared = CSRoadMapUpdateTests_Drawn(Network);
	TestTrue(FString::Printf(TEXT("whole, no road: nothing drawn of the roads (the mesh %s, %d road tiles, %d decals; counted: %d roads, %d decal instances)"),
		Cleared.bWholeMesh ? TEXT("held") : TEXT("let go"), Cleared.Tiles, Cleared.Decals, Network->NumRoads, Network->NumMarkingInstances),
		!Cleared.bWholeMesh && Cleared.Tiles == 0 && Cleared.Decals == 0 && Network->NumRoads == 0 && Network->NumMarkingInstances == 0);
	CSRoadMapUpdateTests_MirrorIsGpu(*this, *Map, TEXT("whole, no road"));
	return true;
}

// A build dropped after it updated the map (Rebuild while it waits for its drawing sub-graph) and its edit undone: the next build takes its
// changes from what the map holds (its roads were committed with the map), so the road is back where it was and nothing is left where the
// dropped build had put it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadMapRebuildMidJobTest, "PCGPlugins.CSRoadNet.City.RoadMapRebuildMidJob",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadMapRebuildMidJobTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = CSRoadMapUpdateTests_Network(*this, World, 64.0f);
	if (!Network) return false;
	CSRoadMapUpdateTests_Road(World, Network, { FVector(-30000.0, 0.0, 0.0), FVector(-10000.0, 0.0, 0.0) });
	ACSRoadSplineActor* West = CSRoadMapUpdateTests_Road(World, Network, { FVector(-20000.0, -8000.0, 0.0), FVector(-20000.0, 8000.0, 0.0) });
	CSRoadMapUpdateTests_Road(World, Network, { FVector(10000.0, 0.0, 0.0), FVector(30000.0, 0.0, 0.0) });
	ACSRoadSplineActor* East = CSRoadMapUpdateTests_Road(World, Network, { FVector(20000.0, -8000.0, 0.0), FVector(20000.0, 8000.0, 0.0) });
	if (!TestNotNull(TEXT("roads"), West) || !TestNotNull(TEXT("roads"), East)) return false;
	Network->Rebuild();
	Network->FinishWrites();
	const FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("road map"), Map)) return false;

	// The west's edit leaves tiles pending (one a batch), an edit's: the next build's batch takes them, which its detection sub-graph (the
	// east's) does not hold, so it waits for a drawing sub-graph of its own.
	Network->MaxTilesPerBatch = 1;
	CSRoadMapUpdateTests_Move(West, FVector(-16000.0, -8000.0, 0.0), FVector(-16000.0, 8000.0, 0.0));
	CSRoadTest::TickBuild(Network);
	TestTrue(TEXT("west: tiles pending"), Network->PendingTiles > 0);
	Network->MaxTilesPerBatch = 0;
	const FRoadMapSerial Before = Map->GetSerial();
	CSRoadMapUpdateTests_Move(East, FVector(24000.0, -8000.0, 0.0), FVector(24000.0, 8000.0, 0.0));
	Network->Tick(0.0f);
	for (int32 Frame = 0; Frame < 2000 && Map->GetSerial() == Before && Network->IsBuilding(); Frame++)
	{
		FlushRenderingCommands();
		FPlatformProcess::Sleep(0.001f);
		Network->Tick(0.0f);
	}
	TestTrue(TEXT("east: the map took the edit"), Map->GetSerial() != Before);
	// The tick that updated the map went on to the drawing sub-graph's round trip, whose first look never finds it landed.
	if (!TestTrue(TEXT("east: the build still waits for its drawing sub-graph (else the dropped build is not exercised)"), Network->IsBuilding())) return false;
	// Undone, then a build that waits: the one on its way is dropped.
	CSRoadMapUpdateTests_Move(East, FVector(20000.0, -8000.0, 0.0), FVector(20000.0, 8000.0, 0.0));
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("undone: error"), Network->LastError, FString());
	const TArray<FRoadMapAnswer> A = Map->QueryForTest({ CSRoadMapUpdateTests_Query(24000.0, 3000.0, 1500.0), CSRoadMapUpdateTests_Query(20000.0, 3000.0),
		CSRoadMapUpdateTests_Query(20000.0, 0.0, 1500.0), CSRoadMapUpdateTests_Query(24000.0, 0.0, 1500.0) });
	if (TestEqual(TEXT("undone: answers"), A.Num(), 4))
	{
		TestTrue(TEXT("undone: nothing where the dropped build had put the road"), A[0].OnRoad == RoadMapNone);
		TestTrue(TEXT("undone: the road where it is"), A[1].OnRoad != RoadMapNone);
		TestTrue(TEXT("undone: the crossing where it is"), A[2].Junction != RoadMapNone && A[2].JunctionRoads == 4);
		TestTrue(TEXT("undone: no junction where the dropped build had one"), A[3].Junction == RoadMapNone);
	}
	TestEqual(TEXT("undone: the map's roads"), Map->NumRoads(), Network->NumRoads);
	CSRoadMapUpdateTests_MirrorIsGpu(*this, *Map, TEXT("undone"));
	return true;
}

// The CPU's twin of the queries (RoadMapAtCpu, RoadMapIsRoadCpu over the mirror) against the GPU's at random points and points within 5 cm of
// the roads' outer edges, on two T junctions (one of a curved road), a skewed crossing and the roads between. Bit for bit: whether a point is
// on a road, on whose and on which part (RoadMapAt's OnRoad, OnPart; RoadMapIsRoad's road). Within a tolerance (a division and a square
// root apart): the distance to the nearest outer edge and its foot 0.05 cm, the surface's height 0.01 cm; the nearest edge's road the same
// unless the two distances tie within that.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadMapCpuParityTest, "PCGPlugins.CSRoadNet.City.RoadMapCpuParity",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadMapCpuParityTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = CSRoadMapUpdateTests_Network(*this, World, 64.0f);
	if (!Network) return false;
	const TArray<FString> Prefabs = ACSRoadNetworkActor::RoadPrefabNames(Network);
	const FString Small = Prefabs.Contains(TEXT("Small Road")) ? TEXT("Small Road") : TEXT("Medium Road");
	const bool bRoads = CSRoadMapUpdateTests_Road(World, Network, { FVector(0.0, 0.0, 0.0), FVector(20000.0, 0.0, 0.0) }) != nullptr
		&& CSRoadMapUpdateTests_Road(World, Network, { FVector(8000.0, 0.0, 0.0), FVector(8000.0, 9000.0, 0.0) }, Small) != nullptr
		&& CSRoadMapUpdateTests_Road(World, Network, { FVector(13000.0, -8000.0, 0.0), FVector(19000.0, 7000.0, 0.0) }) != nullptr
		&& CSRoadMapUpdateTests_Road(World, Network, { FVector(1000.0, -8000.0, 0.0), FVector(3000.0, -4500.0, 0.0), FVector(4000.0, 0.0, 0.0) }, Small, true) != nullptr;
	if (!TestTrue(TEXT("roads"), bRoads)) return false;
	Network->Rebuild();
	Network->FinishWrites();
	const FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("road map"), Map) || !TestTrue(TEXT("the mirror caught up"), Map->CatchUpMirror())) return false;
	const FRoadMapMirror& Mirror = Map->GetMirror();
	const FVector2D Origin = Map->GetOrigin();
	// The chords' table: 1 / N as the nearest float, every N; a curve's chords end on its ends.
	int32 Table = 0;
	for (uint32 N = 1; N <= RoadMapMaxSteps; N++) Table += RoadMapStepTCpu(1u, N) == 1.0f / float(N) ? 0 : 1;
	TestEqual(TEXT("1 / N in the chords' table"), Table, 0);
	if (Mirror.RoadSlots > 0)
	{
		const FRoadMapCpuCurve K = RoadMapCurveCpu(RoadMapRecordCpu(Mirror, 0u), 0u);
		const uint32 Steps = RoadMapStepsCpu(K);
		TestTrue(TEXT("the chords' ends are the curve's"), Steps >= 1u && RoadMapChordPointCpu(K, 0u, Steps) == K.A && RoadMapChordPointCpu(K, Steps, Steps) == K.D);
	}
	// Every curve of every road, its steps and every point of its chords as the GPU takes them, bit for bit (RoadMapKeep: no fused product).
	{
		TArray<FUintVector2> Curves;
		for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++)
		{
			if ((Mirror.RoadFlags(Slot) & RoadMapFlag::Valid) == 0u) continue;
			for (uint32 K = 0; K < 15u; K++) Curves.Add(FUintVector2(Slot, K));
		}
		const TArray<FVector4f> Chords = Map->ChordsForTest(Curves);
		if (TestEqual(TEXT("chords: rows"), Chords.Num(), Curves.Num() * int32(RoadMapMaxSteps + 1u)))
		{
			int32 StepsWrong = 0;
			int32 PointsWrong = 0;
			int32 Points = 0;
			int32 Inner = 0;
			for (int32 I = 0; I < Curves.Num(); I++)
			{
				const FRoadMapCpuCurve K = RoadMapCurveCpu(RoadMapRecordCpu(Mirror, Curves[I].X), Curves[I].Y);
				const uint32 Steps = RoadMapStepsCpu(K);
				const FVector4f* Rows = &Chords[I * int32(RoadMapMaxSteps + 1u)];
				uint32 GpuSteps;
				FMemory::Memcpy(&GpuSteps, &Rows[0].W, sizeof(GpuSteps));
				if (GpuSteps != Steps)
				{
					if (StepsWrong++ < 4) AddError(FString::Printf(TEXT("road %u curve %u: %u steps on the CPU, %u on the GPU"), Curves[I].X, Curves[I].Y, Steps, GpuSteps));
					continue;
				}
				for (uint32 S = 0; S <= Steps; S++)
				{
					const FVector3f Cpu = RoadMapChordPointCpu(K, S, Steps);
					const FVector3f Gpu(Rows[S].X, Rows[S].Y, Rows[S].Z);
					Points++;
					Inner += S > 0u && S < Steps ? 1 : 0;
					if (FMemory::Memcmp(&Cpu, &Gpu, sizeof(FVector3f)) == 0) continue;
					if (PointsWrong++ < 4) AddError(FString::Printf(TEXT("road %u curve %u point %u of %u: (%.9g, %.9g, %.9g) on the CPU, (%.9g, %.9g, %.9g) on the GPU"), Curves[I].X, Curves[I].Y, S, Steps,
						Cpu.X, Cpu.Y, Cpu.Z, Gpu.X, Gpu.Y, Gpu.Z));
				}
			}
			TestEqual(TEXT("bit for bit: curves whose steps differ"), StepsWrong, 0);
			TestEqual(TEXT("bit for bit: chord points that differ"), PointsWrong, 0);
			TestTrue(TEXT("chords: points between the ends"), Inner > 100);
			AddInfo(FString::Printf(TEXT("%d curves, %d chord points (%d between their ends) compared bit for bit"), Curves.Num(), Points, Inner));
		}
	}

	// Random points, and points along every outer edge within 5 cm of it either way.
	FRandomStream Random(1130);
	TArray<FVector2D> Points;
	for (int32 I = 0; I < 4000; I++) Points.Add(FVector2D(Random.FRandRange(-1000.0, 21000.0), Random.FRandRange(-9000.0, 9000.0)));
	for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++)
	{
		const uint32 Flags = Mirror.RoadFlags(Slot);
		if ((Flags & RoadMapFlag::Valid) == 0u) continue;
		static const uint32 BorderCurves[8] = { 1, 2, 3, 4, 5, 8, 10, 13 };
		for (int32 B = 0; B < 8; B++)
		{
			if ((Flags & (1u << (RoadMapBorderShift + uint32(B)))) == 0u) continue;
			FVector C[4];
			Mirror.RoadCurve(Slot, BorderCurves[B], C);
			for (int32 K = 0; K < 60; K++)
			{
				const double T = Random.FRand();
				const double U = 1.0 - T;
				const FVector P = C[0] * (U * U * U) + C[1] * (3.0 * U * U * T) + C[2] * (3.0 * U * T * T) + C[3] * (T * T * T);
				const FVector D = (C[1] - C[0]) * (3.0 * U * U) + (C[2] - C[1]) * (6.0 * U * T) + (C[3] - C[2]) * (3.0 * T * T);
				const FVector2D Normal = FVector2D(-D.Y, D.X).GetSafeNormal();
				Points.Add(FVector2D(P) + Normal * Random.FRandRange(-5.0, 5.0));
			}
		}
	}
	TArray<FRoadMapQuery> Queries;
	for (const FVector2D& P : Points) Queries.Add(CSRoadMapUpdateTests_Query(P.X, P.Y));
	const TArray<FRoadMapAnswer> Gpu = Map->QueryForTest(Queries);
	if (!TestEqual(TEXT("answers"), Gpu.Num(), Queries.Num())) return false;

	constexpr double Tolerance = 0.05;
	constexpr double HeightTolerance = 0.01;
	int32 OnWrong = 0;
	int32 IsRoadWrong = 0;
	int32 DistWrong = 0;
	int32 FootWrong = 0;
	int32 HeightWrong = 0;
	int32 RoadWrong = 0;
	int32 Ties = 0;
	int32 On = 0;
	double DistMost = 0.0;
	double FootMost = 0.0;
	double HeightMost = 0.0;
	const FVector2f Shift(0.0f, 0.0f);
	for (int32 I = 0; I < Queries.Num(); I++)
	{
		const FRoadMapQuery& Q = Queries[I];
		const FVector2f P(float(Q.Point.X - Origin.X), float(Q.Point.Y - Origin.Y));
		const FRoadMapCpuHit Cpu = RoadMapAtCpu(Mirror, P, Shift, float(Q.Reach), Q.Exclude);
		uint32 CpuIsRoad;
		float CpuIsRoadZ;
		RoadMapIsRoadCpu(Mirror, P, Shift, Q.Exclude, CpuIsRoad, CpuIsRoadZ);
		const FRoadMapAnswer& G = Gpu[I];
		On += G.OnRoad != RoadMapNone ? 1 : 0;
		if (Cpu.OnRoad != G.OnRoad || (G.OnRoad != RoadMapNone && Cpu.OnPart != G.OnPart))
		{
			if (OnWrong++ < 8) AddError(FString::Printf(TEXT("(%.3f, %.3f): on road %d part %u on the CPU, %d part %u on the GPU; %.4f cm from an outer edge"), Q.Point.X, Q.Point.Y, int32(Cpu.OnRoad), Cpu.OnPart, int32(G.OnRoad), G.OnPart, G.RawDist));
		}
		if (CpuIsRoad != G.IsRoad && IsRoadWrong++ < 8) AddError(FString::Printf(TEXT("(%.3f, %.3f): RoadMapIsRoad %d on the CPU, %d on the GPU"), Q.Point.X, Q.Point.Y, int32(CpuIsRoad), int32(G.IsRoad)));
		const double DistError = FMath::Abs(double(Cpu.Dist) - double(G.RawDist));
		DistMost = FMath::Max(DistMost, DistError);
		if (DistError > Tolerance && DistWrong++ < 8) AddError(FString::Printf(TEXT("(%.3f, %.3f): the edge %.4f cm away on the CPU, %.4f on the GPU"), Q.Point.X, Q.Point.Y, Cpu.Dist, G.RawDist));
		if (Cpu.Road != G.Road)
		{
			// The same distance from two roads' edges: either is the nearest.
			if (DistError <= Tolerance) Ties++;
			else if (RoadWrong++ < 8) AddError(FString::Printf(TEXT("(%.3f, %.3f): the nearest edge road %d on the CPU, %d on the GPU"), Q.Point.X, Q.Point.Y, int32(Cpu.Road), int32(G.Road)));
		}
		else if (G.Road != RoadMapNone)
		{
			const double FootError = FMath::Max3(FMath::Abs(double(Cpu.Foot.X) - G.RawFoot.X), FMath::Abs(double(Cpu.Foot.Y) - G.RawFoot.Y), FMath::Abs(double(Cpu.Foot.Z) - G.RawFoot.Z));
			FootMost = FMath::Max(FootMost, FootError);
			if (FootError > Tolerance && FootWrong++ < 8) AddError(FString::Printf(TEXT("(%.3f, %.3f): the foot %.4f cm off the GPU's"), Q.Point.X, Q.Point.Y, FootError));
		}
		if (G.OnRoad != RoadMapNone && Cpu.OnRoad == G.OnRoad)
		{
			const double HeightError = FMath::Abs(double(Cpu.SurfaceZ) - double(G.RawSurfaceZ));
			HeightMost = FMath::Max(HeightMost, HeightError);
			if (HeightError > HeightTolerance && HeightWrong++ < 8) AddError(FString::Printf(TEXT("(%.3f, %.3f): the surface at %.4f cm on the CPU, %.4f on the GPU"), Q.Point.X, Q.Point.Y, Cpu.SurfaceZ, G.RawSurfaceZ));
		}
		if (G.IsRoad != RoadMapNone && CpuIsRoad == G.IsRoad)
		{
			const double HeightError = FMath::Abs(double(CpuIsRoadZ) - double(G.RawIsRoadZ));
			HeightMost = FMath::Max(HeightMost, HeightError);
			if (HeightError > HeightTolerance && HeightWrong++ < 8) AddError(FString::Printf(TEXT("(%.3f, %.3f): RoadMapIsRoad's surface at %.4f cm on the CPU, %.4f on the GPU"), Q.Point.X, Q.Point.Y, CpuIsRoadZ, G.RawIsRoadZ));
		}
	}
	TestEqual(TEXT("bit for bit: points on another road or part on the CPU than on the GPU"), OnWrong, 0);
	TestEqual(TEXT("bit for bit: points RoadMapIsRoad has on another road"), IsRoadWrong, 0);
	TestEqual(TEXT("within 0.05 cm: distances"), DistWrong, 0);
	TestEqual(TEXT("within 0.05 cm: feet"), FootWrong, 0);
	TestEqual(TEXT("within 0.01 cm: heights"), HeightWrong, 0);
	TestEqual(TEXT("the nearest edge's road but at a tie"), RoadWrong, 0);
	TestTrue(TEXT("some points on roads"), On > 500);
	const FUintVector2 Drops = Map->DropsForTest();
	TestTrue(TEXT("nothing dropped from the grid"), Drops.X == 0u && Drops.Y == 0u);
	AddInfo(FString::Printf(TEXT("%d points, %d on roads; the largest differences: distance %.5f cm, foot %.5f cm, height %.5f cm; %d nearest-edge ties"), Queries.Num(), On, DistMost, FootMost, HeightMost, Ties));
	return true;
}

// The queries' limits (GPU rules 5 and 6, P4's review 11-30), on a map of its own: points and reaches not a number, infinite, below zero or
// far past any map. On the GPU (it must not hang: no cell loop may wrap) and on the CPU, every such query finds nothing and the two agree
// (but RoadMapIsRoad, which takes no reach, finds the road under a point whose reach alone is wrong; a huge reach looks at 9 cells from its
// low corner, far from any road); roads written far out (1e12 cm, 1e16 cm: past the cells' limit) and one whose start is not a
// number bin without trouble (the one not a number nowhere), and the update that wrote them logs everything; a query after them all still
// finds the road it is on, as on the CPU; the mirror, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadMapQueryLimitsTest, "PCGPlugins.CSRoadNet.City.RoadMapQueryLimits",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadMapQueryLimitsTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	auto Bits = [](uint32 Value)
	{
		float Out;
		FMemory::Memcpy(&Out, &Value, sizeof(Out));
		return Out;
	};
	const float NaN = Bits(0x7FC00000u);
	const float Inf = Bits(0x7F800000u);
	FRoadMapGpu Map(FVector2D(0.0, 0.0));
	auto Road = [](uint64 Key, const FVector& Start, const FVector& End)
	{
		FRoadMapSyntheticRoad Out;
		Out.Key = Key;
		Out.StartNode = Key * 10u;
		Out.EndNode = Key * 10u + 1u;
		Out.Start = Start;
		Out.End = End;
		return Out;
	};
	Map.WriteSyntheticForTest({ Road(1, FVector(0.0, 0.0, 0.0), FVector(10000.0, 0.0, 0.0)), Road(2, FVector(1.0e12, 0.0, 0.0), FVector(1.0e12 + 10000.0, 0.0, 0.0)),
		Road(3, FVector(1.0e16, 0.0, 0.0), FVector(1.0e16 + 10000.0, 0.0, 0.0)), Road(4, FVector(double(NaN), 0.0, 0.0), FVector(10000.0, 5000.0, 0.0)) });
	TestTrue(TEXT("written: the change is everything (a record not finite)"), Map.ChangesSince(Map.GetSerial() - 1).bAll);

	// What a case must find: nothing; nothing within its reach, yet RoadMapIsRoad (which takes no reach) the road its point is on; whatever, the
	// same on both (by a far road, whose edges float has collapsed onto points); the road.
	enum class EFinds : uint8 { Nothing, NothingNear, Same, Road };
	struct FCase
	{
		double X;
		double Y;
		double Reach;
		EFinds Finds;
		const TCHAR* What;
	};
	const FCase Cases[] =
	{
		{ double(NaN), 0.0, 3000.0, EFinds::Nothing, TEXT("x not a number") },
		{ 5000.0, double(NaN), 3000.0, EFinds::Nothing, TEXT("y not a number") },
		{ double(Inf), 0.0, 3000.0, EFinds::Nothing, TEXT("x infinite") },
		{ -double(Inf), 0.0, 3000.0, EFinds::Nothing, TEXT("x minus infinite") },
		{ 0.0, double(Inf), 3000.0, EFinds::Nothing, TEXT("y infinite") },
		{ 1.0e39, 0.0, 3000.0, EFinds::Nothing, TEXT("x past a float") },
		{ 1.0e30, 0.0, 3000.0, EFinds::Nothing, TEXT("x 1e30") },
		{ -1.0e30, 1.0e30, 3000.0, EFinds::Nothing, TEXT("x -1e30, y 1e30") },
		{ 3.0e38, -3.0e38, 3000.0, EFinds::Nothing, TEXT("x 3e38, y -3e38") },
		{ 1.0e12 + 5000.0, 0.0, 3000.0, EFinds::Same, TEXT("by the road at 1e12") },
		{ 1.0e16 + 5000.0, 0.0, 3000.0, EFinds::Same, TEXT("by the road at 1e16") },
		{ 5000.0, 0.0, double(NaN), EFinds::NothingNear, TEXT("reach not a number") },
		{ 5000.0, 0.0, double(Inf), EFinds::NothingNear, TEXT("reach infinite") },
		{ 5000.0, 0.0, -1.0, EFinds::NothingNear, TEXT("reach below zero") },
		{ 5000.0, 0.0, 1.0e30, EFinds::NothingNear, TEXT("reach 1e30") },
		{ 5000.0, 0.0, 3.0e38, EFinds::NothingNear, TEXT("reach 3e38") },
		{ 5000.0, 0.0, 3000.0, EFinds::Road, TEXT("on the road") },
	};
	TArray<FRoadMapQuery> Queries;
	for (const FCase& Case : Cases) Queries.Add(CSRoadMapUpdateTests_Query(Case.X, Case.Y, Case.Reach));
	const TArray<FRoadMapAnswer> Gpu = Map.QueryForTest(Queries);
	if (!TestEqual(TEXT("answers"), Gpu.Num(), Queries.Num())) return false;
	if (!TestTrue(TEXT("the mirror caught up"), Map.CatchUpMirror())) return false;
	const FRoadMapMirror& Mirror = Map.GetMirror();
	const FVector2D Origin = Map.GetOrigin();
	for (int32 I = 0; I < Queries.Num(); I++)
	{
		const FString What = Cases[I].What;
		const FRoadMapQuery& Q = Queries[I];
		const FVector2f P(float(Q.Point.X - Origin.X), float(Q.Point.Y - Origin.Y));
		const FRoadMapCpuHit Cpu = RoadMapAtCpu(Mirror, P, FVector2f(0.0f, 0.0f), float(Q.Reach), Q.Exclude);
		uint32 CpuIsRoad;
		float CpuIsRoadZ;
		RoadMapIsRoadCpu(Mirror, P, FVector2f(0.0f, 0.0f), Q.Exclude, CpuIsRoad, CpuIsRoadZ);
		const FRoadMapAnswer& G = Gpu[I];
		TestTrue(What + TEXT(": the CPU's road, part and RoadMapIsRoad as the GPU's"), Cpu.OnRoad == G.OnRoad && Cpu.OnPart == G.OnPart && Cpu.Road == G.Road && CpuIsRoad == G.IsRoad);
		if (Cases[I].Finds == EFinds::Nothing || Cases[I].Finds == EFinds::NothingNear)
		{
			// RoadMapIsRoad has no reach: a point on road 1 is on it whatever the reach asked of the others.
			const bool bNear = Cases[I].Finds == EFinds::NothingNear;
			const uint32 IsRoad = bNear ? uint32(Map.SlotOf(1)) : RoadMapNone;
			const FString Found = bNear ? TEXT(": nothing within reach, RoadMapIsRoad the road it is on,") : TEXT(": nothing");
			TestTrue(What + Found + TEXT(" found on the GPU"), G.OnRoad == RoadMapNone && G.Road == RoadMapNone && G.IsRoad == IsRoad && G.Junction == RoadMapNone && G.RawDist == 1.0e9f);
			TestTrue(What + Found + TEXT(" found on the CPU"), Cpu.OnRoad == RoadMapNone && Cpu.Road == RoadMapNone && CpuIsRoad == IsRoad && Cpu.Dist == 1.0e9f);
		}
		else
		{
			if (Cases[I].Finds == EFinds::Road) TestTrue(What + TEXT(": found on the GPU"), G.OnRoad == uint32(Map.SlotOf(1)) && G.IsRoad == G.OnRoad);
			TestTrue(What + FString::Printf(TEXT(": the distance %.4f cm on the CPU, %.4f on the GPU"), Cpu.Dist, G.RawDist), FMath::Abs(double(Cpu.Dist) - double(G.RawDist)) <= 0.05);
		}
	}
	CSRoadMapUpdateTests_MirrorIsGpu(*this, Map, TEXT("limits"));
	const FUintVector2 Drops = Map.DropsForTest();
	AddInfo(FString::Printf(TEXT("items past the grid's room %u, boxes binned nowhere %u (the road not a number and its node)"), Drops.X, Drops.Y));
	TestEqual(TEXT("items past the grid's room"), int32(Drops.X), 0);
	TestTrue(TEXT("the record not finite binned nowhere"), Drops.Y >= 1u);
	return true;
}

// The deck's bottom in every road's record (RoadMapDeckRow; the bridge piers read it): built in tiles and whole, each road's is its own edge
// composition's FMath::Min(-0.35f, m_HeightRange.min), bit for bit as CSRoadBridgePiers::Deck takes it from a build's composition; the row's
// y, z its spline's id (CityEditGpu P8 step 3: the spec the graph built the road from, FRoadSpec::Spline; the three splines' three), w the steps
// the city streets' layouts sample its centre curve in (CityEditGpu wave 13 C13: CSRoadNetworkActor_SampleSteps of the graph's curve, about 2 m
// apart along its control polygon in the build's metres, 1 to 256).
// A crossing of a medium and a small road and a road with a stretch 10 m up (elevated: twice CS2's elevation limit of 4 m on both sides,
// CSRoadComposition.cpp), each record matched to the road of the whole network's graph with its centre curve. A synthetic road keeps the
// bottom and the spline it is given.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadMapDeckTest, "PCGPlugins.CSRoadNet.City.RoadMapDeck",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadMapDeckTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = nullptr;
	ACSRoadNetworkActor* Network = CSRoadMapUpdateTests_Network(*this, World, 64.0f);
	if (!Network) return false;
	CSRoadMapUpdateTests_Road(World, Network, { FVector(0.0, 0.0, 0.0), FVector(30000.0, 0.0, 0.0) });
	CSRoadMapUpdateTests_Road(World, Network, { FVector(10000.0, -8000.0, 0.0), FVector(10000.0, 8000.0, 0.0) }, TEXT("Small Road"));
	ACSRoadSplineActor* Raised = CSRoadMapUpdateTests_Road(World, Network, { FVector(0.0, 20000.0, 0.0), FVector(10000.0, 20000.0, 0.0), FVector(20000.0, 20000.0, 0.0),
		FVector(30000.0, 20000.0, 0.0) });
	if (!TestNotNull(TEXT("roads"), Raised)) return false;
	UCSRoadSplineMetadata* Meta = Raised->Spline->RoadMetadata.Get();
	if (!TestTrue(TEXT("the raised road's points"), Meta && Meta->Points.Num() == 4)) return false;
	Meta->Points[1].bSegmentElevation = true;
	Meta->Points[1].SegmentElevation = FVector2D(10.0, 10.0);
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("tiles: error"), Network->LastError, FString());
	const FRoadMapGpu* Map = Network->GetRoadMap();
	const FSavedNetwork* Built = Network->RoadsForTest();
	if (!TestNotNull(TEXT("road map"), Map) || !TestNotNull(TEXT("the network built"), Built)) return false;
	FGraph Graph;
	FString Error;
	if (!Graph.Build(Lib.Assets, Built->Roads, Built->Nodes, Error))
	{
		AddError(TEXT("the whole network's graph: ") + Error);
		return false;
	}

	// Every road in the map against the graph's road of its centre curve (the network at the world's origin, unturned: x, -z, y times 100).
	auto Decks = [&](const FString& Case)
	{
		CSRoadMapUpdateTests_MirrorIsGpu(*this, *Map, Case);
		const FRoadMapMirror& Mirror = Map->GetMirror();
		int32 Held = 0;
		int32 Unmatched = 0;
		int32 Differ = 0;
		int32 Elevated = 0;
		TSet<uint32> Bottoms;
		TSet<uint64> Groups;
		for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++)
		{
			const uint32 Flags = Mirror.RoadFlags(Slot);
			if ((Flags & RoadMapFlag::Valid) == 0u) continue;
			Held++;
			FVector Centre[4];
			Mirror.RoadCurve(Slot, 0u, Centre);
			const FRoadInstance* Match = nullptr;
			for (const FRoadInstance& Instance : Graph.Roads)
			{
				const Bezier4x3& K = Graph.CurveData[Instance.Entity].m_Bezier;
				const FVector A(double(K.a.x) * 100.0, double(K.a.z) * -100.0, double(K.a.y) * 100.0);
				const FVector D(double(K.d.x) * 100.0, double(K.d.z) * -100.0, double(K.d.y) * 100.0);
				if (FVector::Dist(A, Centre[0]) < 1.0 && FVector::Dist(D, Centre[3]) < 1.0) Match = &Instance;
			}
			if (!Match || !Match->EdgeComposition)
			{
				if (Unmatched++ < 4) AddError(FString::Printf(TEXT("%s: slot %u: no road of the graph with its centre curve"), *Case, Slot));
				continue;
			}
			Elevated += (Flags & RoadMapFlag::Elevated) != 0u ? 1 : 0;
			const float Expected = FMath::Min(-0.35f, Match->EdgeComposition->Data.m_HeightRange.min);
			const uint64 Group = Built->Roads.IsValidIndex(Match->SpecIndex) ? Built->Roads[Match->SpecIndex].Spline : 0u;
			Groups.Add(Group);
			const FVector4f& Row = Mirror.Roads[int32(Slot * RoadMapRoadStride + RoadMapDeckRow)];
			Bottoms.Add(CSRoadMapUpdateTests_Bits(Row.X));
			const Bezier4x3& MatchCurve = Graph.CurveData[Match->Entity].m_Bezier;
			const FVector3d P[4] = { FVector3d(MatchCurve.a.x, MatchCurve.a.y, MatchCurve.a.z), FVector3d(MatchCurve.b.x, MatchCurve.b.y, MatchCurve.b.z),
				FVector3d(MatchCurve.c.x, MatchCurve.c.y, MatchCurve.c.z), FVector3d(MatchCurve.d.x, MatchCurve.d.y, MatchCurve.d.z) };
			const int32 Steps = FMath::Clamp(FMath::CeilToInt32((FVector3d::Distance(P[0], P[1]) + FVector3d::Distance(P[1], P[2]) + FVector3d::Distance(P[2], P[3])) / 2.0), 1, 256);
			const bool bSame = CSRoadMapUpdateTests_Bits(Row.X) == CSRoadMapUpdateTests_Bits(Expected) && Group != 0u && Mirror.RoadGroup(Slot) == Group
				&& CSRoadMapUpdateTests_Bits(Row.W) == CSRoadMapUpdateTests_Bits(float(Steps)) && CSRoadMapUpdateTests_Bits(Mirror.RoadDeckBottom(Slot)) == CSRoadMapUpdateTests_Bits(Expected);
			if (!bSame && Differ++ < 4) AddError(FString::Printf(TEXT("%s: slot %u: its deck's row (%.6f, %08x, %08x, %08x), its composition's bottom %.6f m, its spline %016llx"), *Case, Slot, Row.X,
				CSRoadMapUpdateTests_Bits(Row.Y), CSRoadMapUpdateTests_Bits(Row.Z), CSRoadMapUpdateTests_Bits(Row.W), Expected, Group));
		}
		TestEqual(Case + TEXT(": roads in the map"), Held, Map->NumRoads());
		TestEqual(Case + TEXT(": records matching no road of the graph"), Unmatched, 0);
		TestEqual(Case + TEXT(": decks' rows not their compositions' bottoms and their splines, bit for bit"), Differ, 0);
		TestEqual(Case + TEXT(": splines among the records"), Groups.Num(), 3);
		TestTrue(Case + TEXT(": an elevated road among them"), Elevated > 0);
		AddInfo(FString::Printf(TEXT("%s: %d roads, %d elevated, %d bottoms between them"), *Case, Held, Elevated, Bottoms.Num()));
	};
	Decks(TEXT("tiles"));
	Network->bLocalUpdate = false;
	Network->Rebuild();
	TestEqual(TEXT("whole: error"), Network->LastError, FString());
	Decks(TEXT("whole"));

	// Synthetic roads: the bottom given, else -0.35 m (the least any deck has); the spline given (its high half a float's NaN), else none.
	FRoadMapGpu Own(FVector2D(0.0, 0.0));
	FRoadMapSyntheticRoad Low;
	Low.Key = 1;
	Low.StartNode = 1;
	Low.EndNode = 2;
	Low.End = FVector(10000.0, 0.0, 0.0);
	FRoadMapSyntheticRoad Deep = Low;
	Deep.Key = 2;
	Deep.StartNode = 3;
	Deep.EndNode = 4;
	Deep.Start = FVector(0.0, 5000.0, 800.0);
	Deep.End = FVector(10000.0, 5000.0, 800.0);
	Deep.Flags = RoadMapFlag::Elevated;
	Deep.DeckBottom = -2.5f;
	Deep.Group = 0xFFC0000112345678ull;
	Own.WriteSyntheticForTest({ Low, Deep });
	CSRoadMapUpdateTests_MirrorIsGpu(*this, Own, TEXT("synthetic"));
	const FRoadMapMirror& OwnMirror = Own.GetMirror();
	TestTrue(TEXT("synthetic: the bottoms given"), OwnMirror.RoadDeckBottom(uint32(Own.SlotOf(1))) == -0.35f && OwnMirror.RoadDeckBottom(uint32(Own.SlotOf(2))) == -2.5f);
	TestTrue(TEXT("synthetic: the splines given"), OwnMirror.RoadGroup(uint32(Own.SlotOf(1))) == 0u && OwnMirror.RoadGroup(uint32(Own.SlotOf(2))) == Deep.Group);
	return true;
}

// CityEditGpu P8 step 3: Retag (CSRoadMapGpu.h) on synthetic roads of a map of their own, A an alley and B a road with plots, each of its
// spline. Tags as the map holds them (another flag than alley and plots in one, which Retag leaves out): no update. A given plots for alley
// and another spline (both its halves a float's NaN, as a spline's id may be), B as it is, a key the map does not hold: one update, its change
// no box and not everything; the keys in their slots; A's record its flags' two bits and its deck row's y, z changed, every other float of it
// and all of B's bit for bit as written; the mirror the GPU's, every record within the boxes its update logged. Tagged back: both records as
// written, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadMapRetagTest, "PCGPlugins.CSRoadNet.City.RoadMapRetag",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadMapRetagTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	FRoadMapGpu Map(FVector2D(-6400.0, 0.0));
	FRoadMapSyntheticRoad A;
	A.Key = 1;
	A.StartNode = 101;
	A.EndNode = 102;
	A.End = FVector(10000.0, 0.0, 0.0);
	A.Flags = RoadMapFlag::Alley;
	A.Group = 0x0000000500000007ull;
	FRoadMapSyntheticRoad B = A;
	B.Key = 2;
	B.StartNode = 102;
	B.EndNode = 103;
	B.Start = FVector(10000.0, 0.0, 0.0);
	B.End = FVector(10000.0, 8000.0, 0.0);
	B.Flags = RoadMapFlag::Plots;
	B.Group = 0x1234567890ABCDEFull;
	Map.WriteSyntheticForTest({ A, B });
	if (!CSRoadMapUpdateTests_MirrorIsGpu(*this, Map, TEXT("written"))) return false;
	const FRoadMapMirror Written = Map.GetMirror();
	const int32 SlotA = Map.SlotOf(1);
	const int32 SlotB = Map.SlotOf(2);
	if (!TestTrue(TEXT("written: both roads"), SlotA != INDEX_NONE && SlotB != INDEX_NONE && Map.NumRoads() == 2)) return false;
	TestTrue(TEXT("written: the splines given"), Written.RoadGroup(uint32(SlotA)) == A.Group && Written.RoadGroup(uint32(SlotB)) == B.Group);
	auto Tag = [](uint64 Key, uint32 Flags, uint64 Group)
	{
		FRoadMapTag Out;
		Out.Key = Key;
		Out.Flags = Flags;
		Out.Group = Group;
		return Out;
	};
	// Every float of the two records but those a retag of A writes, bit for bit as written.
	auto Others = [&](const FRoadMapMirror& Now)
	{
		int32 Differ = 0;
		if (Now.Roads.Num() != Written.Roads.Num()) return -1;
		for (const int32 Slot : { SlotA, SlotB })
		{
			for (uint32 Row = 0; Row < RoadMapRoadStride; Row++)
			{
				const FVector4f& Was = Written.Roads[int32(uint32(Slot) * RoadMapRoadStride + Row)];
				const FVector4f& Is = Now.Roads[int32(uint32(Slot) * RoadMapRoadStride + Row)];
				for (int32 C = 0; C < 4; C++)
				{
					const bool bTagged = Slot == SlotA && ((Row == 0u && C == 0) || (Row == RoadMapDeckRow && (C == 1 || C == 2)));
					if (!bTagged) Differ += CSRoadMapUpdateTests_Bits(Was[C]) == CSRoadMapUpdateTests_Bits(Is[C]) ? 0 : 1;
				}
			}
		}
		return Differ;
	};

	const FRoadMapSerial Held = Map.GetSerial();
	Map.Retag({ Tag(1, RoadMapFlag::Alley, A.Group), Tag(2, RoadMapFlag::Plots | RoadMapFlag::Elevated, B.Group) });
	TestEqual(TEXT("as held: no update"), Map.GetSerial(), Held);

	const uint64 Other = 0x7FC00003FFC00002ull;
	Map.Retag({ Tag(1, RoadMapFlag::Plots, Other), Tag(2, RoadMapFlag::Plots, B.Group), Tag(77, RoadMapFlag::Alley, 5u) });
	TestEqual(TEXT("retagged: one update"), uint32(Map.GetSerial() - Held), 1u);
	const FRoadMapChanges Changes = Map.ChangesSince(Held);
	TestTrue(FString::Printf(TEXT("retagged: its change no box (%d), not everything"), Changes.Boxes.Num()), !Changes.bAll && Changes.Boxes.Num() == 0 && Changes.Serial == Map.GetSerial());
	TestTrue(TEXT("retagged: the keys in their slots, the key not held left out"), Map.SlotOf(1) == SlotA && Map.SlotOf(2) == SlotB && Map.SlotOf(77) == INDEX_NONE && Map.NumRoads() == 2);
	if (!CSRoadMapUpdateTests_MirrorIsGpu(*this, Map, TEXT("retagged"))) return false;
	const FRoadMapMirror& Tagged = Map.GetMirror();
	const uint32 FlagsA = Written.RoadFlags(uint32(SlotA));
	TestEqual(TEXT("retagged: A's flags, plots for alley and the rest as they were"), Tagged.RoadFlags(uint32(SlotA)), (FlagsA & ~RoadMapFlag::Alley) | RoadMapFlag::Plots);
	TestEqual(TEXT("retagged: A's spline"), Tagged.RoadGroup(uint32(SlotA)), Other);
	TestEqual(TEXT("retagged: every other float of the records as written"), Others(Tagged), 0);
	TestEqual(TEXT("retagged: the change log's boxes held every record"), Map.LooseMissesForTest(), 0);

	Map.Retag({ Tag(1, RoadMapFlag::Alley, A.Group) });
	TestEqual(TEXT("tagged back: one update"), uint32(Map.GetSerial() - Held), 2u);
	if (!CSRoadMapUpdateTests_MirrorIsGpu(*this, Map, TEXT("tagged back"))) return false;
	const FRoadMapMirror& Back = Map.GetMirror();
	const bool bBack = Back.Roads.Num() == Written.Roads.Num() && FMemory::Memcmp(Back.Roads.GetData(), Written.Roads.GetData(), Written.Roads.Num() * sizeof(FVector4f)) == 0;
	TestTrue(TEXT("tagged back: the records as written, bit for bit"), bBack);
	return true;
}

#endif
