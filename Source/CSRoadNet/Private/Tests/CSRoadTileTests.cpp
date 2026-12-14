#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "AssetCompilingManager.h"
#include "Async/TaskGraphInterfaces.h"
#include "CSCityBuildingActor.h"
#include "CSCityFieldActor.h"
#include "CSCityGrid.h"
#include "CSCityGround.h"
#include "CSCityLotsUnpaintedPin.h"
#include "CSCityPathActor.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSMesh.h"
#include "CSMeshRenderComponent.h"
#include "CSMeshWrite.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadNetworkPreview.h"
#include "CSRoadSplineActor.h"
#include "CSRoadSplineNetwork.h"
#include "CSRoadTestUtils.h"
#include "CSRoadTiles.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/IConsoleManager.h"
#include "Materials/MaterialInterface.h"
#include "Rendering/NaniteResources.h"
#include "RenderingThread.h"
#include "RHICommandList.h"
#include "StaticMeshResources.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/UnrealType.h"

namespace
{
// The drawn triangles of a mesh, each as its three corners (0.1 mm) and its material, counted; the
// box of its vertices, and how many triangles have two corners in one place.
void CSRoadTileTests_Triangles(const UCSMesh* Mesh, TMap<FString, int32>& Out, int32& OutCount, FBox* OutBounds = nullptr, int32* OutDegenerate = nullptr)
{
	FCSGpuMeshCPUData Data;
	if (!Mesh || !Mesh->ReadbackMeshSync(Data)) return;
	if (OutBounds) for (const FVector3f& P : Data.Positions) *OutBounds += FVector(P);
	for (int32 Triangle = 0; Triangle + 2 < Data.Indices.Num() / 3 * 3; Triangle += 3)
	{
		TArray<FString, TInlineAllocator<3>> Corners;
		for (int32 Corner = 0; Corner < 3; Corner++)
		{
			const int32 Index = int32(Data.Indices[Triangle + Corner]);
			if (!Data.Positions.IsValidIndex(Index))
			{
				Corners.Add(TEXT("none"));
				continue;
			}
			const FVector3f& P = Data.Positions[Index];
			Corners.Add(P.ContainsNaN() ? FString(TEXT("nan")) : FString::Printf(TEXT("%lld,%lld,%lld"), FMath::RoundToInt64(P.X * 10.0f), FMath::RoundToInt64(P.Y * 10.0f), FMath::RoundToInt64(P.Z * 10.0f)));
		}
		if (OutDegenerate && (Corners[0] == Corners[1] || Corners[1] == Corners[2] || Corners[0] == Corners[2])) (*OutDegenerate)++;
		// The winding stays; only where the corner list starts differs.
		int32 First = 0;
		for (int32 Corner = 1; Corner < 3; Corner++) if (Corners[Corner] < Corners[First]) First = Corner;
		const int32 Slot = Data.TriangleMaterialSlots.IsValidIndex(Triangle / 3) ? Data.TriangleMaterialSlots[Triangle / 3] : 0;
		const UMaterialInterface* Material = Mesh->Materials.IsValidIndex(Slot) ? Mesh->Materials[Slot].Get() : nullptr;
		Out.FindOrAdd(FString::Printf(TEXT("%s|%s|%s|%s"), *Corners[First], *Corners[(First + 1) % 3], *Corners[(First + 2) % 3], Material ? *Material->GetPathName() : TEXT("none")))++;
		OutCount++;
	}
}

// Each decal instance as its transform (0.1 mm), data, material and priority, counted. CityEditGpu B3: the instances the GPU wrote into the
// network's decal pool, read back (ACSRoadNetworkActor::DecalInstancesForTest).
void CSRoadTileTests_Decals(ACSRoadNetworkActor* Network, TMap<FString, int32>& Out, int32& OutCount)
{
	for (const ACSRoadNetworkActor::FDecalForTest& Decal : Network->DecalInstancesForTest())
	{
		const FVector& L = Decal.Origin;
		const FVector& S = Decal.Size;
		FString Key = FString::Printf(TEXT("%s|%d|%lld,%lld,%lld|%lld,%lld,%lld|"), *Decal.Material, Decal.Priority,
			FMath::RoundToInt64(L.X * 10.0), FMath::RoundToInt64(L.Y * 10.0), FMath::RoundToInt64(L.Z * 10.0), FMath::RoundToInt64(S.X * 10.0), FMath::RoundToInt64(S.Y * 10.0), FMath::RoundToInt64(S.Z * 10.0));
		for (const float Value : Decal.Data) Key += FString::Printf(TEXT("%.4f,"), Value);
		Out.FindOrAdd(Key)++;
		OutCount++;
	}
}

struct FCSRoadTileTests_Output
{
	TMap<FString, int32> Roads;
	TMap<FString, int32> Markings;
	int32 RoadTriangles = 0;
	int32 MarkingInstances = 0;
	FBox RoadBounds = FBox(ForceInit);
	int32 RoadDegenerate = 0;
};

// What the network draws: its whole-build mesh and decals, or every tile's, once their round has drawn them.
FCSRoadTileTests_Output CSRoadTileTests_Read(ACSRoadNetworkActor* Network)
{
	Network->FinishWrites();
	FCSRoadTileTests_Output Out;
	TArray<UCSMeshRenderComponent*> Components = CSRoadTest::Built<UCSMeshRenderComponent>(Network);
	for (const UCSMeshRenderComponent* Component : Components)
	{
		if (!Component->IsVisible() || !Component->GetGpuMesh() || Component->GetName().StartsWith(TEXT("BuildingTile"))) continue;
		CSRoadTileTests_Triangles(Component->GetGpuMesh(), Out.Roads, Out.RoadTriangles, &Out.RoadBounds, &Out.RoadDegenerate);
	}
	CSRoadTileTests_Decals(Network, Out.Markings, Out.MarkingInstances);
	return Out;
}

// Differing triangles of two counted sets, the first few logged.
int32 CSRoadTileTests_Differences(FAutomationTestBase& Test, const FString& Label, const TMap<FString, int32>& Mine, const TMap<FString, int32>& Theirs)
{
	int32 Differences = 0;
	auto Count = [&](const TMap<FString, int32>& A, const TMap<FString, int32>& B, const TCHAR* Side)
	{
		for (const TPair<FString, int32>& Pair : A)
		{
			const int32 Other = B.FindRef(Pair.Key);
			if (Pair.Value <= Other) continue;
			if (Differences < 3) Test.AddInfo(FString::Printf(TEXT("%s: %d more of %s %s"), *Label, Pair.Value - Other, *Pair.Key, Side));
			Differences += Pair.Value - Other;
		}
	};
	Count(Mine, Theirs, TEXT("in tiles"));
	Count(Theirs, Mine, TEXT("in the whole build"));
	return Differences;
}

ACSRoadSplineActor* CSRoadTileTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const TArray<FVector>& Points, const FString& Prefab)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = Prefab;
	Road->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::Local);
	return Road;
}

// Three streets east to west crossed by four north to south, one of them a medium road (cm).
TArray<ACSRoadSplineActor*> CSRoadTileTests_Grid(UWorld* World, ACSRoadNetworkActor* Network)
{
	TArray<ACSRoadSplineActor*> Roads;
	for (const double Y : { -9000.0, 0.0, 9000.0 }) Roads.Add(CSRoadTileTests_Road(World, Network, { FVector(-21000.0, Y, 0.0), FVector(21000.0, Y, 0.0) }, TEXT("Small Road")));
	for (const double X : { -18000.0, -6000.0, 6000.0, 18000.0 }) Roads.Add(CSRoadTileTests_Road(World, Network, { FVector(X, -16000.0, 0.0), FVector(X, 0.0, 0.0), FVector(X + 1500.0, 16000.0, 0.0) }, X == 6000.0 ? TEXT("Medium Road") : TEXT("Small Road")));
	return Roads;
}

// The tiles draw exactly the road triangles and the decal instances of the whole build.
void CSRoadTileTests_Compare(FAutomationTestBase& Test, const FString& Case, const FCSRoadTileTests_Output& Tiled, const FCSRoadTileTests_Output& Whole)
{
	Test.TestTrue(Case + TEXT(": the whole build has roads"), Whole.RoadTriangles > 0);
	Test.TestTrue(Case + TEXT(": the whole build has decals"), Whole.MarkingInstances > 0);
	Test.TestEqual(Case + TEXT(": road triangles"), Tiled.RoadTriangles, Whole.RoadTriangles);
	Test.TestEqual(Case + TEXT(": decal instances"), Tiled.MarkingInstances, Whole.MarkingInstances);
	Test.TestEqual(Case + TEXT(": road triangles that differ"), CSRoadTileTests_Differences(Test, Case + TEXT(" roads"), Tiled.Roads, Whole.Roads), 0);
	Test.TestEqual(Case + TEXT(": decal instances that differ"), CSRoadTileTests_Differences(Test, Case + TEXT(" decals"), Tiled.Markings, Whole.Markings), 0);
}
}

// A network of crossing streets drawn whole and in tiles: the tiles together draw exactly the road
// triangles and the decal instances of the whole build; an edit rebuilds only the tiles at the roads
// it changed and leaves the meshes of the others alone, and what that leaves equals a whole build of
// the edited network; a removed road takes its tile's triangles with it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesActorTest, "PCGPlugins.CSRoadNet.Tiles.Actor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesActorTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(40000.0, -20000.0, 0.0), FRotator(0.0, 15.0, 0.0));
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 128.0f;
	// Every tile in one rebuild (Tiles.Batches covers the batches).
	Network->MaxTilesPerBatch = 0;
	// Whatever else holds video memory on the machine (another editor open): the tiles are written regardless.
	Network->MinFreeVideoMemory = 0;
	const TArray<ACSRoadSplineActor*> Roads = CSRoadTileTests_Grid(World, Network);

	auto Build = [&](bool bTiles)
	{
		Network->bLocalUpdate = bTiles;
		Network->Rebuild();
		TestEqual(FString::Printf(TEXT("%s build: error"), bTiles ? TEXT("tiled") : TEXT("whole")), Network->LastError, FString());
		return CSRoadTileTests_Read(Network);
	};
	auto Compare = [this](const FString& Case, const FCSRoadTileTests_Output& Tiled, const FCSRoadTileTests_Output& Whole) { CSRoadTileTests_Compare(*this, Case, Tiled, Whole); };
	// The tiles' mesh generations, once the edits a tick sent on their way have run.
	auto Generations = [&]()
	{
		Network->FinishWrites();
		TMap<FString, uint32> Out;
		TArray<UCSMeshRenderComponent*> Components = CSRoadTest::Built<UCSMeshRenderComponent>(Network);
		// A mesh written anew in place of the last one (no room in it) changed too, whatever its generation.
		for (const UCSMeshRenderComponent* Component : Components) if (Component->GetName().StartsWith(TEXT("RoadTile")) && Component->GetGpuMesh()) Out.Add(Component->GetName(), HashCombine(GetTypeHash(Component->GetGpuMesh()), Component->GetGpuMesh()->GetGeneration()));
		return Out;
	};

	// Drawn whole, then in tiles.
	const FCSRoadTileTests_Output Whole = Build(false);
	const FCSRoadTileTests_Output Tiled = Build(true);
	TestTrue(TEXT("several tiles"), Network->NumTiles >= 6);
	TestEqual(TEXT("the first tiled build writes every tile"), Network->TilesRebuilt, Network->NumTiles);
	TestEqual(TEXT("the first tiled build draws every road"), Network->RoadsRebuilt, Network->NumRoads);
	Compare(TEXT("placed"), Tiled, Whole);
	AddInfo(FString::Printf(TEXT("%d roads in %d tiles: %d road triangles and %d decal instances"), Network->NumRoads, Network->NumTiles, Tiled.RoadTriangles, Tiled.MarkingInstances));

	// Nothing changed: nothing rebuilt.
	const TMap<FString, uint32> Before = Generations();
	Network->Rebuild();
	TestEqual(TEXT("unchanged: tiles rebuilt"), Network->TilesRebuilt, 0);
	TestTrue(TEXT("unchanged: meshes untouched"), Generations().OrderIndependentCompareEqual(Before));

	// The north end of the easternmost street moves: the tiles around it rebuild, the others keep their meshes.
	ACSRoadSplineActor* East = Roads.Last();
	East->Spline->SetLocationAtSplinePoint(2, FVector(18000.0 + 4000.0, 15000.0, 0.0), ESplineCoordinateSpace::Local);
	CSRoadTest::TickBuild(Network);
	TestEqual(TEXT("edited: error"), Network->LastError, FString());
	const int32 Rebuilt = Network->TilesRebuilt;
	TestTrue(TEXT("edited: some tiles rebuilt"), Rebuilt > 0);
	TestTrue(TEXT("edited: not every tile rebuilt"), Rebuilt < Network->NumTiles);
	const TMap<FString, uint32> After = Generations();
	int32 Changed = 0;
	for (const TPair<FString, uint32>& Pair : Before) Changed += After.FindRef(Pair.Key) != Pair.Value ? 1 : 0;
	TestTrue(TEXT("edited: some meshes changed"), Changed > 0);
	TestTrue(TEXT("edited: only rebuilt tiles changed their meshes"), Changed <= Rebuilt);
	AddInfo(FString::Printf(TEXT("edit: %d of %d tiles rebuilt (%d roads)"), Rebuilt, Network->NumTiles, Network->RoadsRebuilt));
	const FCSRoadTileTests_Output Edited = CSRoadTileTests_Read(Network);
	Compare(TEXT("edited"), Edited, Build(false));

	// A street removed: its tiles lose its triangles, what is left equals a whole build without it.
	Build(true);
	Roads[0]->Destroy();
	CSRoadTest::TickBuild(Network);
	TestEqual(TEXT("removed: error"), Network->LastError, FString());
	TestTrue(TEXT("removed: not every tile rebuilt"), Network->TilesRebuilt < Network->NumTiles);
	const FCSRoadTileTests_Output Removed = CSRoadTileTests_Read(Network);
	Compare(TEXT("removed"), Removed, Build(false));
	return true;
}

// A network far wider than a sub-graph's reach: ten streets east to west crossed by ten north to
// south, one a medium road. Edits drawn in tiles from sub-graphs come out as a whole build draws them:
// a short spur added at the north-west corner (sub-graphs well short of the network, and the tiles of a
// street far east keep their meshes), the westernmost street's north end moved
// (the whole street tilts), a street removed, a diagonal road added. Once edits settle, the traffic's
// lane count is the lane table's as the edits' own updates wrote it: nothing is made again for the whole network then
// (CityEditGpu C3 P7).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesSubgraphTest, "PCGPlugins.CSRoadNet.Tiles.Subgraph",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesSubgraphTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(5000.0, -8000.0, 0.0), FRotator(0.0, 7.0, 0.0));
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 128.0f;
	Network->MaxTilesPerBatch = 0;
	// Whatever else holds video memory on the machine (another editor open): the tiles are written regardless.
	Network->MinFreeVideoMemory = 0;
	TArray<ACSRoadSplineActor*> EastWest;
	TArray<ACSRoadSplineActor*> NorthSouth;
	for (int32 I = 0; I < 10; I++)
	{
		const double Y = -27000.0 + I * 6000.0;
		EastWest.Add(CSRoadTileTests_Road(World, Network, { FVector(-30000.0, Y, 0.0), FVector(30000.0, Y, 0.0) }, I == 4 ? TEXT("Medium Road") : TEXT("Small Road")));
	}
	for (int32 I = 0; I < 10; I++)
	{
		const double X = -27000.0 + I * 6000.0;
		NorthSouth.Add(CSRoadTileTests_Road(World, Network, { FVector(X, -30000.0, 0.0), FVector(X, 30000.0, 0.0) }, TEXT("Small Road")));
	}
	// The street at x = 270 m is the column of tiles x = 2, far from the north-west corner.

	auto Build = [&](bool bTiles)
	{
		Network->bLocalUpdate = bTiles;
		Network->Rebuild();
		TestEqual(FString::Printf(TEXT("%s build: error"), bTiles ? TEXT("tiled") : TEXT("whole")), Network->LastError, FString());
		return CSRoadTileTests_Read(Network);
	};
	// The mesh generations of a column of road tiles, once the edits a tick sent on their way have run.
	auto Column = [&](int32 X)
	{
		Network->FinishWrites();
		TMap<FString, uint32> Out;
		TArray<UCSMeshRenderComponent*> Components = CSRoadTest::Built<UCSMeshRenderComponent>(Network);
		const FString Prefix = FString::Printf(TEXT("RoadTile_%d_"), X);
		for (const UCSMeshRenderComponent* Component : Components) if (Component->GetName().StartsWith(Prefix) && Component->GetGpuMesh()) Out.Add(Component->GetName(), HashCombine(GetTypeHash(Component->GetGpuMesh()), Component->GetGpuMesh()->GetGeneration()));
		return Out;
	};
	const FCSRoadTileTests_Output Whole = Build(false);
	const FCSRoadTileTests_Output Tiled = Build(true);
	TestEqual(TEXT("first tiled build: every road graphed"), Network->RoadsGraphed, Network->NumRoads);
	CSRoadTileTests_Compare(*this, TEXT("placed"), Tiled, Whole);
	AddInfo(FString::Printf(TEXT("%d roads in %d tiles"), Network->NumRoads, Network->NumTiles));

	// Each edit drawn in tiles, then the whole network built again to compare, then back to tiles.
	// bSmall: the edit keeps to the north-west corner.
	auto Edit = [&](const FString& Case, TFunctionRef<void()> Change, bool bSmall)
	{
		const TMap<FString, uint32> Far = Column(2);
		Change();
		CSRoadTest::TickBuild(Network);
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		const int32 Graphed = Network->RoadsGraphed;
		const int32 Roads = Network->NumRoads;
		TestTrue(Case + TEXT(": some tiles rebuilt"), Network->TilesRebuilt > 0 && Network->TilesRebuilt < Network->NumTiles);
		if (bSmall)
		{
			TestTrue(Case + TEXT(": sub-graphs together short of the network"), Graphed < Roads);
			TestTrue(Case + TEXT(": the far street's tiles"), Far.Num() > 0);
			TestTrue(Case + TEXT(": the far street's tiles keep their meshes"), Column(2).OrderIndependentCompareEqual(Far));
		}
		AddInfo(FString::Printf(TEXT("%s: %d of %d tiles rebuilt, %d roads graphed of %d"), *Case, Network->TilesRebuilt, Network->NumTiles, Graphed, Roads));
		const FCSRoadTileTests_Output Edited = CSRoadTileTests_Read(Network);
		// Edits settled (the lane table written whole first if it was out of step: its GPU geometry a frame or two later, longer
		// while the GPU is busy: bakes, another editor). Waited for by the clock, not by frames.
		FPlatformProcess::Sleep(0.35f);
		Network->Tick(0.0f);
		for (const double Until = FPlatformTime::Seconds() + 20.0; Network->IsPreviewPending() && FPlatformTime::Seconds() < Until;)
		{
			FlushRenderingCommands();
			FPlatformProcess::Sleep(0.002f);
			Network->Tick(0.0f);
		}
		TestFalse(Case + TEXT(": edits settled"), Network->IsPreviewPending());
		// The network's lane count as the table's counts land (TickPreview), a few frames after the edit's own update. Edits settling makes
		// nothing for a table in step (CityEditGpu C3 P7), so the wait above can end in its first tick.
		const FCSRoadNetworkPreview* Preview = Network->PreviewForTest();
		const int32 Driveable = Preview ? Preview->Lanes.ReadStatsForTest().Driveable : 0;
		for (int32 Frame = 0; Frame < 60 && Network->NumTrafficLanes != Driveable; Frame++)
		{
			FlushRenderingCommands();
			FPlatformProcess::Sleep(0.002f);
			Network->Tick(0.0f);
		}
		const int32 Lanes = Network->NumTrafficLanes;
		CSRoadTileTests_Compare(*this, Case, Edited, Build(false));
		TestEqual(Case + TEXT(": traffic lanes once edits settle"), Lanes, Network->NumTrafficLanes);
		Build(true);
	};
	Edit(TEXT("spur added"), [&]() { CSRoadTileTests_Road(World, Network, { FVector(-27000.0, 30000.0, 0.0), FVector(-27000.0, 34000.0, 0.0) }, TEXT("Small Road")); }, true);
	Edit(TEXT("north end moved"), [&]() { NorthSouth[0]->Spline->SetLocationAtSplinePoint(1, FVector(-27000.0 + 2000.0, 30000.0, 0.0), ESplineCoordinateSpace::Local); }, false);
	Edit(TEXT("street removed"), [&]() { EastWest[8]->Destroy(); }, false);
	Edit(TEXT("diagonal added"), [&]() { CSRoadTileTests_Road(World, Network, { FVector(9000.0, -30000.0, 0.0), FVector(30000.0, -9000.0, 0.0) }, TEXT("Small Road")); }, false);
	return true;
}

// The same network two tiles a batch: a rebuild writes two tiles and leaves the rest pending, the
// next ticks write them, and then the tiles draw what a whole build draws. A new tile size dirties
// every tile; a road moved one batch into that backlog is written by its build alone, before the
// backlog, and still comes out as a whole build draws it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesBatchesTest, "PCGPlugins.CSRoadNet.Tiles.Batches",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesBatchesTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(-30000.0, 12000.0, 0.0), FRotator(0.0, -20.0, 0.0));
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 128.0f;
	Network->MaxTilesPerBatch = 2;
	// Whatever else holds video memory on the machine (another editor open): the tiles are written regardless.
	Network->MinFreeVideoMemory = 0;
	const TArray<ACSRoadSplineActor*> Roads = CSRoadTileTests_Grid(World, Network);

	auto Whole = [&]()
	{
		Network->bLocalUpdate = false;
		Network->Rebuild();
		TestEqual(TEXT("whole build: error"), Network->LastError, FString());
		return CSRoadTileTests_Read(Network);
	};
	// Ticks until nothing is pending, as the editor does; returns the number of batches.
	auto Finish = [&](const FString& Case)
	{
		int32 Batches = 1;
		int32 Largest = Network->TilesRebuilt;
		for (; Network->PendingTiles > 0 && Batches < 100; Batches++)
		{
			CSRoadTest::TickBuild(Network);
			Largest = FMath::Max(Largest, Network->TilesRebuilt);
		}
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		TestEqual(Case + TEXT(": tiles left pending"), Network->PendingTiles, 0);
		TestTrue(Case + TEXT(": two tiles a batch at most"), Largest <= 2);
		return Batches;
	};

	const FCSRoadTileTests_Output Reference = Whole();
	Network->bLocalUpdate = true;
	Network->Rebuild();
	TestEqual(TEXT("first batch: tiles written"), Network->TilesRebuilt, 2);
	TestTrue(TEXT("first batch: tiles left pending"), Network->PendingTiles > 0);
	const int32 Batches = Finish(TEXT("placed"));
	TestTrue(TEXT("placed: several batches"), Batches >= 3);
	AddInfo(FString::Printf(TEXT("%d tiles in %d batches"), Network->NumTiles, Batches));
	CSRoadTileTests_Compare(*this, TEXT("placed"), CSRoadTileTests_Read(Network), Reference);

	// A new tile size (64 m: sizes are taken to 32 m times a power of two, so 96 m would still be 128 m): the old tiles go and the new
	// ones come, a batch at a time; one batch in, the easternmost street's north end moves.
	Network->TileSize = 64.0f;
	Network->Rebuild();
	TestTrue(TEXT("resized: tiles left pending"), Network->PendingTiles > 0);
	Network->FinishWrites();
	Roads.Last()->Spline->SetLocationAtSplinePoint(2, FVector(18000.0 + 4000.0, 15000.0, 0.0), ESplineCoordinateSpace::Local);
	// The edit's build writes only tiles the edit dirtied; the backlog waits for the builds after it.
	CSRoadTest::TickBuild(Network);
	TestTrue(TEXT("edited in the backlog: the edit's build writes only its tiles"), Network->TilesRebuilt > 0 && Network->EditedTilesRebuilt == Network->TilesRebuilt);
	AddInfo(FString::Printf(TEXT("edited in the backlog: %d tiles written, %d pending"), Network->TilesRebuilt, Network->PendingTiles));
	Finish(TEXT("resized and edited"));
	const FCSRoadTileTests_Output Edited = CSRoadTileTests_Read(Network);
	CSRoadTileTests_Compare(*this, TEXT("resized and edited"), Edited, Whole());
	return true;
}

// A new tile size while the network stands, two tiles a batch: the tiles of the old size stay drawn until those of the
// new size over them are written, so after every batch everything a whole build draws is still drawn (some of it twice,
// where tiles of both sizes lie); once the backlog is done the old tiles are gone and the tiles draw exactly what a whole
// build draws. Smaller tiles, then larger ones.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesResizeTest, "PCGPlugins.CSRoadNet.Tiles.Resize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesResizeTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(-30000.0, 12000.0, 0.0), FRotator(0.0, -20.0, 0.0));
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 128.0f;
	Network->MaxTilesPerBatch = 2;
	// Whatever else holds video memory on the machine (another editor open): the tiles are written regardless.
	Network->MinFreeVideoMemory = 0;
	Network->bBakeNanite = false;
	CSRoadTileTests_Grid(World, Network);

	Network->bLocalUpdate = false;
	Network->Rebuild();
	TestEqual(TEXT("whole build: error"), Network->LastError, FString());
	const FCSRoadTileTests_Output Reference = CSRoadTileTests_Read(Network);
	// What the reference draws and the tiles, between them, do not.
	auto Missing = [](const TMap<FString, int32>& Drawn, const TMap<FString, int32>& Wanted)
	{
		int32 Count = 0;
		for (const TPair<FString, int32>& Pair : Wanted) Count += FMath::Max(Pair.Value - Drawn.FindRef(Pair.Key), 0);
		return Count;
	};
	// Ticks until nothing is pending, as the editor does, looking at what is drawn after each batch; returns the batches.
	// bStanding: the network stood whole before, so nothing may go missing on the way.
	auto Finish = [&](const FString& Case, bool bStanding)
	{
		int32 Batches = 1;
		int32 Holes = 0;
		int32 MostOld = Network->NumOldTiles;
		for (; Batches < 200; Batches++)
		{
			const FCSRoadTileTests_Output Drawn = CSRoadTileTests_Read(Network);
			Holes += Missing(Drawn.Roads, Reference.Roads) + Missing(Drawn.Markings, Reference.Markings);
			if (Network->PendingTiles == 0) break;
			CSRoadTest::TickBuild(Network);
			MostOld = FMath::Max(MostOld, Network->NumOldTiles);
		}
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		TestEqual(Case + TEXT(": tiles left pending"), Network->PendingTiles, 0);
		if (bStanding) TestEqual(Case + TEXT(": road triangles and decals of the whole build not drawn after some batch"), Holes, 0);
		TestEqual(Case + TEXT(": old tiles left once the backlog is done"), Network->NumOldTiles, 0);
		CSRoadTileTests_Compare(*this, Case, CSRoadTileTests_Read(Network), Reference);
		AddInfo(FString::Printf(TEXT("%s: %d tiles in %d batches, %d old tiles at most meanwhile"), *Case, Network->NumTiles, Batches, MostOld));
		return Batches;
	};

	Network->bLocalUpdate = true;
	Network->Rebuild();
	Finish(TEXT("placed"), false);
	const int32 Placed = Network->NumTiles;
	TestTrue(TEXT("placed: several tiles"), Placed >= 6);

	// Half as wide: every old tile is still there after the first batch, which wrote two of the new ones.
	Network->TileSize = 64.0f;
	Network->Rebuild();
	TestEqual(TEXT("smaller, first batch: tiles written"), Network->TilesRebuilt, 2);
	TestTrue(TEXT("smaller, first batch: the others pending"), Network->PendingTiles > 0);
	// (One whose roads all lie in the two tiles just written may have gone already.)
	TestTrue(FString::Printf(TEXT("smaller, first batch: the old tiles kept, %d of %d"), Network->NumOldTiles, Placed), Network->NumOldTiles > 0 && Network->NumOldTiles >= Placed - 2);
	TestTrue(TEXT("smaller: several batches"), Finish(TEXT("smaller"), true) >= 4);
	const int32 Smaller = Network->NumTiles;
	TestTrue(TEXT("smaller: more tiles"), Smaller > Placed);

	// Four times as wide.
	Network->TileSize = 256.0f;
	Network->Rebuild();
	TestTrue(TEXT("larger, first batch: old tiles kept"), Network->NumOldTiles > 0);
	Finish(TEXT("larger"), true);
	TestTrue(TEXT("larger: fewer tiles"), Network->NumTiles < Placed);
	return true;
}

namespace
{
// Runs what the editor's frames would for a network baking its tiles: its tick, the render thread
// (the bakes' readbacks) and the static mesh compiler, until Done holds or Seconds pass.
bool CSRoadTileTests_Drive(ACSRoadNetworkActor* Network, double Seconds, TFunctionRef<bool()> Done)
{
	const double End = FPlatformTime::Seconds() + Seconds;
	while (FPlatformTime::Seconds() < End)
	{
		Network->Tick(0.0f);
		if (Done()) return true;
		FlushRenderingCommands();
		FAssetCompilingManager::Get().ProcessAsyncTasks(false);
		FPlatformProcess::Sleep(0.01f);
	}
	return Done();
}

// Road tiles drawn from a GPU mesh.
int32 CSRoadTileTests_GpuTiles(ACSRoadNetworkActor* Network)
{
	TArray<UCSMeshRenderComponent*> Components = CSRoadTest::Built<UCSMeshRenderComponent>(Network);
	int32 Count = 0;
	for (const UCSMeshRenderComponent* Component : Components) Count += Component->GetName().StartsWith(TEXT("RoadTile")) && Component->GetGpuMesh() ? 1 : 0;
	return Count;
}

// The tiles' Nanite components with a mesh: the triangles their Nanite data was built from, the union
// of their bounds, and how many have no Nanite data.
int32 CSRoadTileTests_Baked(ACSRoadNetworkActor* Network, int32& OutTriangles, FBox& OutBounds, int32& OutInvalid)
{
	int32 Baked = 0;
	OutTriangles = 0;
	OutInvalid = 0;
	OutBounds = FBox(ForceInit);
	TArray<UStaticMeshComponent*> Components = CSRoadTest::Built<UStaticMeshComponent>(Network);
	for (const UStaticMeshComponent* Component : Components)
	{
		if (!Component->GetName().StartsWith(TEXT("NaniteTile")) || !Component->GetStaticMesh()) continue;
		UStaticMesh* Mesh = Component->GetStaticMesh();
		Baked++;
		OutInvalid += Mesh->HasValidNaniteData() ? 0 : 1;
		if (Mesh->GetRenderData() && Mesh->GetRenderData()->NaniteResourcesPtr.IsValid()) OutTriangles += int32(Mesh->GetRenderData()->NaniteResourcesPtr->NumInputTriangles);
		OutBounds += Component->Bounds.GetBox();
	}
	return Baked;
}
}

// The crossing streets in tiles, each baked into a Nanite mesh once it stands: every tile ends up
// drawn from its bake with its GPU mesh freed, the bakes holding the triangles the GPU meshes drew
// over the same box. An edit draws the tiles it rewrites from GPU meshes again and the others keep
// their bakes, until the new bakes come in. With a budget below two tiles' GPU meshes, the tiles are
// written one or two at a time, each batch waiting for the last one's bakes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesNaniteTest, "PCGPlugins.CSRoadNet.Tiles.Nanite",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesNaniteTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(40000.0, -20000.0, 0.0), FRotator(0.0, 15.0, 0.0));
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 128.0f;
	Network->MaxTilesPerBatch = 0;
	// Whatever else holds video memory on the machine (another editor open): the tiles are written regardless.
	Network->MinFreeVideoMemory = 0;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = true;
	const TArray<ACSRoadSplineActor*> Roads = CSRoadTileTests_Grid(World, Network);

	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const FCSRoadTileTests_Output Drawn = CSRoadTileTests_Read(Network);
	const int32 NumTiles = Network->NumTiles;
	TestTrue(TEXT("built: GPU meshes before the bakes"), Network->NumNaniteTiles == 0 && Drawn.RoadTriangles > 0 && CSRoadTileTests_GpuTiles(Network) == NumTiles);

	auto AllBaked = [&]() { return Network->NumTiles > 0 && Network->PendingTiles == 0 && Network->NumNaniteTiles == Network->NumTiles; };
	TestTrue(TEXT("baked within a minute"), CSRoadTileTests_Drive(Network, 60.0, AllBaked));
	int32 Triangles = 0;
	int32 Invalid = 0;
	FBox Bounds;
	TestEqual(TEXT("baked: Nanite tiles"), CSRoadTileTests_Baked(Network, Triangles, Bounds, Invalid), NumTiles);
	TestEqual(TEXT("baked: every bake holds Nanite data"), Invalid, 0);
	TestEqual(TEXT("baked: GPU meshes freed"), CSRoadTileTests_GpuTiles(Network), 0);
	TestEqual(TEXT("baked: what the budget counts"), Network->GpuMeshMiB, 0.0f);
	// The static mesh build drops triangles with two corners in one place.
	TestTrue(TEXT("baked: the GPU meshes' triangles, less degenerate ones"), Triangles <= Drawn.RoadTriangles && Triangles >= Drawn.RoadTriangles - Drawn.RoadDegenerate);
	TestTrue(TEXT("baked: over the GPU meshes' vertices"), Bounds.Min.Equals(Drawn.RoadBounds.Min, 1.0) && Bounds.Max.Equals(Drawn.RoadBounds.Max, 1.0));
	TestEqual(TEXT("baked: the decals stay"), CSRoadTileTests_Read(Network).MarkingInstances, Drawn.MarkingInstances);
	// Shadow pages drawn from a bake's root clusters are drawn again once finer ones stream in, unless
	// an ini or the console said otherwise.
	const IConsoleVariable* Redraw = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Nanite.VSMInvalidateOnLODDelta"));
	TestTrue(TEXT("baked: shadows redrawn as the bakes stream in"), Redraw && (Redraw->GetInt() != 0 || (Redraw->GetFlags() & ECVF_SetByMask) > ECVF_SetByProjectSetting));
	AddInfo(FString::Printf(TEXT("%d tiles baked: %d triangles of the GPU meshes' %d (%d with two corners within 0.1 mm)"), NumTiles, Triangles, Drawn.RoadTriangles, Drawn.RoadDegenerate));

	// An edit: the tiles it rewrites draw GPU meshes again, the others keep their bakes.
	Roads.Last()->Spline->SetLocationAtSplinePoint(2, FVector(18000.0 + 4000.0, 15000.0, 0.0), ESplineCoordinateSpace::Local);
	CSRoadTest::TickBuild(Network);
	TestEqual(TEXT("edited: error"), Network->LastError, FString());
	const int32 Rebuilt = Network->TilesRebuilt;
	TestTrue(TEXT("edited: some tiles rebuilt"), Rebuilt > 0 && Rebuilt < NumTiles);
	TestEqual(TEXT("edited: GPU meshes for the rebuilt tiles"), CSRoadTileTests_GpuTiles(Network), Rebuilt);
	TestEqual(TEXT("edited: the others keep their bakes"), Network->NumNaniteTiles, Network->NumTiles - Rebuilt);
	TestTrue(TEXT("edited: baked again"), CSRoadTileTests_Drive(Network, 60.0, AllBaked));
	TestEqual(TEXT("edited: GPU meshes freed"), CSRoadTileTests_GpuTiles(Network), 0);

	// A budget below two tiles: a batch at a time, each waiting for the last one's bakes (a new size, 64 m: 96 m would still be 128 m).
	Network->GpuMeshBudget = 1;
	Network->TileSize = 64.0f;
	Network->Rebuild();
	TestEqual(TEXT("budget: error"), Network->LastError, FString());
	TestTrue(TEXT("budget: the others pending"), Network->PendingTiles > 0);
	// The tiles of the old size, baked, stay drawn until those of the new size are written over them.
	TestTrue(TEXT("budget: the old tiles' bakes kept meanwhile"), Network->NumOldTiles > 0 && CSRoadTileTests_Baked(Network, Triangles, Bounds, Invalid) >= Network->NumOldTiles);
	int32 MostAtOnce = CSRoadTileTests_GpuTiles(Network);
	float Peak = Network->GpuMeshMiB;
	TestTrue(TEXT("budget: baked"), CSRoadTileTests_Drive(Network, 120.0, [&]()
	{
		MostAtOnce = FMath::Max(MostAtOnce, CSRoadTileTests_GpuTiles(Network));
		Peak = FMath::Max(Peak, Network->GpuMeshMiB);
		return AllBaked();
	}));
	TestTrue(TEXT("budget: at most two GPU meshes at once"), MostAtOnce <= 2);
	TestEqual(TEXT("budget: no old tiles left"), Network->NumOldTiles, 0);
	TestEqual(TEXT("budget: a bake a tile, the old ones' gone"), CSRoadTileTests_Baked(Network, Triangles, Bounds, Invalid), Network->NumTiles);
	AddInfo(FString::Printf(TEXT("budget of 1 MiB: %d tiles, at most %d GPU meshes at once, peaking at %.2f MiB"), Network->NumTiles, MostAtOnce, Peak));
	return true;
}

// While a mouse button is held, as Slate has it (a drag in the viewport, a slider), no tile bakes however long its GPU
// mesh has stood; let go, they all do.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesNaniteHeldTest, "PCGPlugins.CSRoadNet.Tiles.NaniteHeld",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesNaniteHeldTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	if (!FSlateApplication::IsInitialized())
	{
		AddWarning(TEXT("No Slate application (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 128.0f;
	Network->MaxTilesPerBatch = 0;
	// Whatever else holds video memory on the machine (another editor open): the tiles are written regardless.
	Network->MinFreeVideoMemory = 0;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = true;
	CSRoadTileTests_Grid(World, Network);
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestTrue(TEXT("built: tiles"), Network->NumTiles > 0);

	// The left button down, off every window, as Slate records it.
	FSlateApplication& Slate = FSlateApplication::Get();
	const TSet<FKey> Held = { EKeys::LeftMouseButton };
	const FVector2D Away(-100000.0, -100000.0);
	Slate.ProcessMouseButtonDownEvent(nullptr, FPointerEvent(0, Away, Away, Held, EKeys::LeftMouseButton, 0.0f, FModifierKeysState()));
	TestTrue(TEXT("held: Slate has the button down"), Slate.GetPressedMouseButtons().Contains(EKeys::LeftMouseButton));
	CSRoadTileTests_Drive(Network, 3.0, [&]() { return Network->NumNaniteTiles > 0; });
	TestEqual(TEXT("held three seconds: tiles baked"), Network->NumNaniteTiles, 0);
	Slate.ProcessMouseButtonUpEvent(FPointerEvent(0, Away, Away, TSet<FKey>(), EKeys::LeftMouseButton, 0.0f, FModifierKeysState()));
	TestTrue(TEXT("let go: baked within a minute"), CSRoadTileTests_Drive(Network, 60.0, [&]() { return Network->NumTiles > 0 && Network->NumNaniteTiles == Network->NumTiles; }));
	return true;
}

// The network's tick never waits for the render thread or the GPU (no flush through UCSMesh::CountedBlockingFlush, which
// the network's blocking helpers go through too): edits drawn in tiles, with batch buildings and a city building, and
// whole; meshes written in place and into new ones (a road added grows its tiles' meshes), a whole build's refinement
// counts, what edits settling sets off. What they draw is what a build that waits draws; the buildings are
// the default module's instances through Nanite, with no mesh of their own.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesNoWaitTest, "PCGPlugins.CSRoadNet.Tiles.NoWait",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesNoWaitTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(40000.0, -20000.0, 0.0), FRotator(0.0, 15.0, 0.0));
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 128.0f;
	Network->MaxTilesPerBatch = 0;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	// Whatever else holds video memory on the machine.
	Network->MinFreeVideoMemory = 0;
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 600.0f; // the default base box (a square about the roads) only as wide as these roads need
	const TArray<ACSRoadSplineActor*> Roads = CSRoadTileTests_Grid(World, Network);
	ACSCityBuildingActor* Special = World->SpawnActor<ACSCityBuildingActor>(Network->GetActorTransform().TransformPosition(FVector(-12000.0, 4500.0, 0.0)), Network->GetActorRotation());
	if (!TestNotNull(TEXT("city building"), Special)) return false;
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestTrue(TEXT("built: batch buildings"), Network->NumBuildings > 0);

	// Frames as the editor runs them: the network's tick, then the render thread and the game thread's tasks (the GPU
	// round trips and the writes landing), until nothing is left to build, write or settle. Returns the ticks' waits.
	int32 Frames = 0;
	auto Drive = [&]()
	{
		int64 Waits = 0;
		for (Frames = 0; Frames < 3000; Frames++)
		{
			const int64 Before = UCSMesh::GetBlockingFlushCount();
			Network->Tick(0.0f);
			Waits += UCSMesh::GetBlockingFlushCount() - Before;
			if (!Network->IsBuilding() && !Network->IsPreviewPending() && Network->PendingTiles == 0 && CSMeshWrite::MeshWritesInFlight() == 0) break;
			FlushRenderingCommands();
			if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			FPlatformProcess::Sleep(0.002f);
		}
		return Waits;
	};
	// What a whole build that waits draws; then the network as it was, built again waiting.
	auto Waited = [&]()
	{
		const bool bTiles = Network->bLocalUpdate;
		Network->bLocalUpdate = false;
		Network->Rebuild();
		const FCSRoadTileTests_Output Out = CSRoadTileTests_Read(Network);
		Network->bLocalUpdate = bTiles;
		Network->Rebuild();
		Network->FinishWrites();
		return Out;
	};
	// The meshes the network draws, by component.
	auto Meshes = [&]()
	{
		TMap<FString, const UCSMesh*> Out;
		for (const UCSMeshRenderComponent* Component : CSRoadTest::Built<UCSMeshRenderComponent>(Network)) Out.Add(Component->GetName(), Component->GetGpuMesh());
		return Out;
	};
	auto Edit = [&](const FString& Case, TFunctionRef<void()> Change)
	{
		const TMap<FString, const UCSMesh*> Before = Meshes();
		const int64 BeforeEdit = UCSMesh::GetBlockingFlushCount();
		Change();
		TestEqual(Case + TEXT(": waits in the edit"), UCSMesh::GetBlockingFlushCount() - BeforeEdit, int64(0));
		TestEqual(Case + TEXT(": waits in the ticks"), Drive(), int64(0));
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		TestFalse(Case + TEXT(": edits settled"), Network->IsPreviewPending());
		// The buildings: instances through Nanite, no mesh of their own.
		int32 Drawn = 0;
		int32 Buildings = 0;
		int32 Replaced = 0;
		for (const UCSGpuInstancedMeshComponent* Component : CSRoadTest::Built<UCSGpuInstancedMeshComponent>(Network))
		{
			if (!Component->GetName().StartsWith(TEXT("BuildingTile"))) continue;
			Buildings++;
			Drawn += (Component->GetInstanceCount() > 0 || Component->HasInstanceSourceGPU()) && Component->IsNaniteRenderPath() ? 1 : 0;
		}
		for (const TPair<FString, const UCSMesh*>& Pair : Meshes()) Replaced += Before.Contains(Pair.Key) && Before[Pair.Key] && Pair.Value && Before[Pair.Key] != Pair.Value ? 1 : 0;
		TestTrue(Case + TEXT(": building tiles drawn"), Buildings > 0 && Drawn == Buildings);
		int32 BuildingMeshes = 0;
		for (const TPair<FString, const UCSMesh*>& Pair : Meshes()) BuildingMeshes += Pair.Key.StartsWith(TEXT("BuildingTile")) ? 1 : 0;
		TestEqual(Case + TEXT(": building meshes"), BuildingMeshes, 0);
		AddInfo(FString::Printf(TEXT("%s: %d frames, %d tiles rebuilt, %d building tiles, %d meshes written anew in place of the last"), *Case, Frames, Network->TilesRebuilt, Buildings, Replaced));
		const FCSRoadTileTests_Output Ticked = CSRoadTileTests_Read(Network);
		CSRoadTileTests_Compare(*this, Case, Ticked, Waited());
		return Replaced;
	};

	Edit(TEXT("street end moved"), [&]() { Roads.Last()->Spline->SetLocationAtSplinePoint(2, FVector(18000.0 + 4000.0, 15000.0, 0.0), ESplineCoordinateSpace::Local); });
	const int32 Grown = Edit(TEXT("road added"), [&]() { CSRoadTileTests_Road(World, Network, { FVector(-21000.0, -4000.0, 0.0), FVector(21000.0, 4500.0, 0.0) }, TEXT("Medium Road")); });
	TestTrue(TEXT("road added: tiles grown into new meshes"), Grown > 0);
	const FVector Place = Network->GetActorTransform().TransformPosition(FVector(-11000.0, -4500.0, 0.0));
	Edit(TEXT("city building moved"), [&]()
	{
		Special->SetActorLocation(Place);
		Special->Rebuild();
	});
	int32 SpecialSlots = 0;
	int32 SpecialThere = 0;
	for (const UCSGpuInstancedMeshComponent* Component : Special->Facade)
	{
		if (!Component || !Component->HasInstanceSourceGPU()) continue;
		SpecialSlots++;
		SpecialThere += FVector::Dist2D(Component->GetComponentLocation(), Place) < 2000.0 ? 1 : 0;
	}
	TestTrue(TEXT("city building moved: drawn where it went"), SpecialSlots > 0 && SpecialThere == SpecialSlots);

	Network->bLocalUpdate = false;
	Network->Rebuild();
	Network->FinishWrites();
	Edit(TEXT("whole: street end moved back"), [&]() { Roads.Last()->Spline->SetLocationAtSplinePoint(2, FVector(18000.0 + 1500.0, 16000.0, 0.0), ESplineCoordinateSpace::Local); });
	return true;
}

// The road tiles' meshes as a road is added and then dragged a few metres at a time, without waiting (CityEditGpu A9, CSMeshWrite.h;
// markings off, so that a tile's mesh holds what it draws and no more): a tile's mesh is made anew only when a write no longer fits it
// (more vertices, indices or material slots than it has room for), and then with room to grow (UCSMesh::ReserveCount); every other
// write goes into it in place, so that over the drag each tile's mesh is made anew at most once. No tick waits for the render thread;
// once the drag stops the tiles draw what a whole build draws.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesDragRoomTest, "PCGPlugins.CSRoadNet.Tiles.DragRoom",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesDragRoomTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(40000.0, -20000.0, 0.0), FRotator(0.0, 15.0, 0.0));
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 128.0f;
	Network->MaxTilesPerBatch = 0;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->bBuildMarkings = false;
	// Whatever else holds video memory on the machine.
	Network->MinFreeVideoMemory = 0;
	CSRoadTileTests_Grid(World, Network);
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());

	// Each road tile's mesh as it stands: the mesh, its room, and what it draws (read back, outside the ticks).
	struct FTileMesh
	{
		const UCSMesh* Mesh = nullptr;
		uint32 Generation = 0;
		int32 VertexRoom = 0;
		int32 IndexRoom = 0;
		int32 Slots = 0;
		uint32 Vertices = 0;
		uint32 Indices = 0;
	};
	auto Look = [&]()
	{
		TMap<FString, FTileMesh> Out;
		for (UCSMeshRenderComponent* Component : CSRoadTest::Built<UCSMeshRenderComponent>(Network))
		{
			UCSMesh* Mesh = Component->GetName().StartsWith(TEXT("RoadTile")) ? Component->GetGpuMesh() : nullptr;
			if (!Mesh) continue;
			FTileMesh& Tile = Out.Add(Component->GetName());
			Tile.Mesh = Mesh;
			Tile.Generation = Mesh->GetGeneration();
			Tile.VertexRoom = Mesh->GetVertexCapacity();
			Tile.IndexRoom = Mesh->GetIndexCapacity();
			Tile.Slots = Mesh->GetIndirectDrawCount();
			Mesh->GetCountsSync(Tile.Vertices, Tile.Indices);
		}
		return Out;
	};
	// Frames as the editor runs them until the edit's tiles have landed (edits settling is not waited for): the network's tick, then the
	// render thread and the game thread's tasks. Returns the ticks' waits.
	auto Drive = [&]()
	{
		int64 Waits = 0;
		for (int32 Frame = 0; Frame < 3000; Frame++)
		{
			const int64 Before = UCSMesh::GetBlockingFlushCount();
			Network->Tick(0.0f);
			Waits += UCSMesh::GetBlockingFlushCount() - Before;
			if (!Network->IsBuilding() && !Network->IsUpdatePending() && Network->PendingTiles == 0 && CSMeshWrite::MeshWritesInFlight() == 0) break;
			FlushRenderingCommands();
			if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			FPlatformProcess::Sleep(0.002f);
		}
		return Waits;
	};
	// An edit, driven until it has landed; how many tiles' meshes were made anew, and how many written in place.
	TMap<FString, int32> MadeAnew;
	auto Edit = [&](const FString& Case, TFunctionRef<void()> Change, int32& OutAnew, int32& OutInPlace)
	{
		const TMap<FString, FTileMesh> Before = Look();
		Change();
		TestEqual(Case + TEXT(": waits in the ticks"), Drive(), int64(0));
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		OutAnew = 0;
		OutInPlace = 0;
		int32 Wrong = 0;
		for (const TPair<FString, FTileMesh>& Pair : Look())
		{
			const FTileMesh& Now = Pair.Value;
			const FTileMesh* Was = Before.Find(Pair.Key);
			// A tile's first mesh: made to measure.
			if (!Was)
			{
				Wrong += Now.VertexRoom == FMath::Max(int32(Now.Vertices), 3) ? 0 : 1;
				continue;
			}
			const bool bOutgrown = int32(Now.Vertices) > Was->VertexRoom || int32(Now.Indices) > Was->IndexRoom || Now.Slots > Was->Slots;
			if (Now.Mesh == Was->Mesh)
			{
				// Kept: it had the room.
				Wrong += bOutgrown ? 1 : 0;
				OutInPlace += Now.Generation != Was->Generation ? 1 : 0;
				continue;
			}
			// Made anew: only for want of room, and with room to grow.
			OutAnew++;
			MadeAnew.FindOrAdd(Pair.Key)++;
			const bool bRoom = Now.VertexRoom == UCSMesh::ReserveCount(int32(Now.Vertices)) && Now.IndexRoom == (UCSMesh::ReserveCount(int32(Now.Indices)) + 2) / 3 * 3;
			if (!bOutgrown || !bRoom) AddInfo(FString::Printf(TEXT("%s: %s made anew, room %d / %d for %u / %u, had %d / %d"), *Case, *Pair.Key, Now.VertexRoom, Now.IndexRoom, Now.Vertices, Now.Indices, Was->VertexRoom, Was->IndexRoom));
			Wrong += bOutgrown && bRoom ? 0 : 1;
		}
		TestEqual(Case + TEXT(": meshes made anew without need, or without room to grow, or kept though outgrown"), Wrong, 0);
		AddInfo(FString::Printf(TEXT("%s: %d tiles rebuilt, %d meshes made anew, %d written in place"), *Case, Network->TilesRebuilt, OutAnew, OutInPlace));
	};

	// A road across the grid, meeting its streets: the tiles it crosses outgrow their meshes, which were made to measure.
	ACSRoadSplineActor* Added = nullptr;
	int32 Anew = 0;
	int32 InPlace = 0;
	Edit(TEXT("road added"), [&]() { Added = CSRoadTileTests_Road(World, Network, { FVector(-21000.0, -4000.0, 0.0), FVector(21000.0, 4500.0, 0.0) }, TEXT("Small Road")); }, Anew, InPlace);
	TestTrue(TEXT("road added: tiles outgrew their meshes"), Anew > 0);
	if (!TestNotNull(TEXT("road added"), Added)) return false;
	// Its east end dragged north, 3 m a step.
	int32 DraggedInPlace = 0;
	for (int32 Step = 1; Step <= 4; Step++)
	{
		Edit(FString::Printf(TEXT("dragged %d m"), 3 * Step), [&]() { Added->Spline->SetLocationAtSplinePoint(1, FVector(21000.0, 4500.0 + 300.0 * Step, 0.0), ESplineCoordinateSpace::Local); }, Anew, InPlace);
		DraggedInPlace += InPlace;
	}
	TestTrue(TEXT("dragged: tiles written in place"), DraggedInPlace > 0);
	int32 Twice = 0;
	for (const TPair<FString, int32>& Pair : MadeAnew) Twice += Pair.Value > 1 ? 1 : 0;
	TestEqual(TEXT("added and dragged: tiles whose mesh was made anew more than once"), Twice, 0);

	// What the tiles draw is a whole build's, the room past it drawing nothing.
	const FCSRoadTileTests_Output Tiled = CSRoadTileTests_Read(Network);
	Network->bLocalUpdate = false;
	Network->Rebuild();
	TestEqual(TEXT("whole build: error"), Network->LastError, FString());
	const FCSRoadTileTests_Output Whole = CSRoadTileTests_Read(Network);
	TestTrue(TEXT("dragged: the whole build has roads"), Whole.RoadTriangles > 0);
	TestEqual(TEXT("dragged: road triangles"), Tiled.RoadTriangles, Whole.RoadTriangles);
	TestEqual(TEXT("dragged: road triangles that differ"), CSRoadTileTests_Differences(*this, TEXT("dragged roads"), Tiled.Roads, Whole.Roads), 0);
	return true;
}

// Builds and edits settling take nothing for the ground (the ground reads the road map, CSCityGroundRoads.h): a build that has every road, and
// edits settling after an edit, with the ground off or on, leave no ground scan on their way and write no ground, and the traffic lanes are made
// all the same. (The ground is written with the batch buildings only, off here.) Named for the whole network's preview, which took nothing for
// the ground either until CityEditGpu C3 P7 took it out (CSRoadNetworkPreview.h).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesPreviewGroundOffTest, "PCGPlugins.CSRoadNet.Tiles.PreviewGroundOff",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesPreviewGroundOffTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(40000.0, -20000.0, 0.0), FRotator(0.0, 15.0, 0.0));
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 128.0f;
	Network->MaxTilesPerBatch = 0;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->bBuildGround = false;
	// Whatever else holds video memory on the machine.
	Network->MinFreeVideoMemory = 0;
	const TArray<ACSRoadSplineActor*> Roads = CSRoadTileTests_Grid(World, Network);
	// Nothing of the ground since the mark: no scan on its way, none written, no ground tile.
	auto NoGround = [&](const FString& Case)
	{
		TestFalse(Case + TEXT(": no ground scan on its way"), Network->IsGroundScanPendingForTest());
		TestEqual(Case + TEXT(": no ground written"), Network->GroundWritesSinceMarkForTest(), 0);
		TestEqual(Case + TEXT(": no ground tile"), Network->NumGroundTiles, 0);
	};

	// The first build has every road: it writes the lane table whole there and then, and nothing waits for edits to settle.
	Network->MarkGroundForTest();
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestFalse(TEXT("built: nothing waits for edits to settle"), Network->IsPreviewPending());
	TestTrue(TEXT("built: traffic lanes"), Network->NumTrafficLanes > 0);
	NoGround(TEXT("built, ground off"));

	// Frames as the editor runs them, until the build an edit asked for is done (bPreview: and edits settled too; named for the preview made
	// then until CityEditGpu C3 P7).
	auto Settle = [&](const FString& Case, bool bPreview)
	{
		for (int32 Frame = 0; Frame < 3000; Frame++)
		{
			Network->Tick(0.0f);
			if (!Network->IsBuilding() && !Network->IsUpdatePending() && (!bPreview || !Network->IsPreviewPending()) && Network->PendingTiles == 0 && CSMeshWrite::MeshWritesInFlight() == 0) break;
			FlushRenderingCommands();
			if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			FPlatformProcess::Sleep(0.002f);
		}
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
	};
	// An edit (the last road's third point to X, the network's cm): its build, then the ground marked, then edits settling: the traffic lanes
	// there, and nothing of the ground.
	auto Edit = [&](const FString& Case, double X)
	{
		Roads.Last()->Spline->SetLocationAtSplinePoint(2, FVector(X, 15000.0, 0.0), ESplineCoordinateSpace::Local);
		Settle(Case, false);
		Network->MarkGroundForTest();
		Settle(Case, true);
		TestFalse(Case + TEXT(": edits settled"), Network->IsPreviewPending());
		TestTrue(Case + TEXT(": traffic lanes"), Network->NumTrafficLanes > 0);
		NoGround(Case);
	};
	Edit(TEXT("edited, ground off"), 18000.0 + 4000.0);
	Network->bBuildGround = true;
	Edit(TEXT("edited, ground on"), 18000.0);
	Network->bBuildGround = false;
	Edit(TEXT("edited, ground off again"), 18000.0 + 4000.0);
	return true;
}

// Every road taken away (CityEditGpu C3; BuildRoads's Unconverted, CSRoadNetworkActor.cpp): the splines make no road, a build of nothing that
// succeeds, and what follows the roads goes as after an edit that took the last of them away: no road in the map, no road tile; no traffic
// lane once edits settle, no preview roads kept; the batch buildings derived again with no road to cut them (a road drawn after their base
// cut them, taken away with the rest). The base has nothing to do with the roads (the network's default base box, a square about the roads it had at
// its first build, which it keeps: CityEditGpu wave 12 D, the user's ruling of 2026-12-11): once this edit settles every base plot stands as
// the base has it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesNoRoadLeftTest, "PCGPlugins.CSRoadNet.Tiles.NoRoadLeft",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesNoRoadLeftTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(40000.0, -20000.0, 0.0), FRotator(0.0, 15.0, 0.0));
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 128.0f;
	Network->MaxTilesPerBatch = 0;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->bBuildGround = true;
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 600.0f; // the default base box (a square about the roads) only as wide as these roads need
	// Whatever else holds video memory on the machine.
	Network->MinFreeVideoMemory = 0;
	TArray<ACSRoadSplineActor*> Roads = CSRoadTileTests_Grid(World, Network);

	// Frames as the editor runs them, until the build an edit asked for is done, its plots back, and edits have settled;
	// then the traffic's lane count landed (counted on the GPU a few frames later).
	auto Settle = [&](int32 Lanes)
	{
		for (int32 Frame = 0; Frame < 3000; Frame++)
		{
			Network->Tick(0.0f);
			if (!Network->IsBuilding() && !Network->IsUpdatePending() && !Network->IsPreviewPending() && Network->PendingTiles == 0 && !Network->IsLotsPendingForTest()
				&& CSMeshWrite::MeshWritesInFlight() == 0) break;
			FlushRenderingCommands();
			if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			FPlatformProcess::Sleep(0.002f);
		}
		for (int32 Frame = 0; Frame < 120 && (Lanes == 0) != (Network->NumTrafficLanes == 0); Frame++)
		{
			Network->Tick(0.0f);
			FlushRenderingCommands();
			FPlatformProcess::Sleep(0.002f);
		}
	};
	auto Sorted = [&]()
	{
		TArray<FVector3f> Vertices = CSRoadTest::BuildingCorners(Network);
		Vertices.Sort([](const FVector3f& A, const FVector3f& B) { return A.X != B.X ? A.X < B.X : A.Y != B.Y ? A.Y < B.Y : A.Z < B.Z; });
		return Vertices;
	};

	Network->Rebuild();
	Settle(1);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<FVector3f> Base = Sorted();
	TestTrue(TEXT("built: batch buildings"), Base.Num() > 0);
	TestTrue(TEXT("built: traffic lanes"), Network->NumTrafficLanes > 0);

	// A road drawn after the base: it cuts the plots it crosses, and once the edit settles has plots of its own.
	Roads.Add(CSRoadTileTests_Road(World, Network, { FVector(-21000.0, -4500.0, 0.0), FVector(21000.0, 4500.0, 0.0) }, TEXT("Small Road")));
	Settle(1);
	TestEqual(TEXT("crossed: error"), Network->LastError, FString());
	Network->ReslotLotsForTest();
	Settle(1);
	const TArray<FVector3f> Cut = Sorted();
	TestTrue(TEXT("crossed: the buildings cut"), Cut != Base);

	for (ACSRoadSplineActor* Road : Roads) Road->Destroy();
	Settle(0);
	TestEqual(TEXT("none left: error"), Network->LastError, FString());
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	TestTrue(TEXT("none left: the road map holds none"), Map && Map->NumRoads() == 0);
	TestTrue(FString::Printf(TEXT("none left: no road tile (%d tiles, %d roads)"), Network->NumTiles, Network->NumRoads), Network->NumTiles == 0 && Network->NumRoads == 0);
	TestEqual(TEXT("none left: traffic lanes"), Network->NumTrafficLanes, 0);
	TestTrue(TEXT("none left: no preview roads kept"), !Network->RoadsForTest() || Network->RoadsForTest()->Roads.Num() == 0);
	// Derived again with no road to cut them (or, the edit settled while this waited, gone already).
	TestTrue(TEXT("none left: the buildings derived again"), Sorted() != Cut);
	Network->ReslotLotsForTest();
	Settle(0);
	TestEqual(TEXT("settled: error"), Network->LastError, FString());
	TestTrue(TEXT("settled: the default base box kept"), Network->Lots.BaseArea.bIsValid);
	const int32 BasePlots = Network->BaseLotsForTest().Num();
	TestTrue(FString::Printf(TEXT("settled: base plots (%d)"), BasePlots), BasePlots > 0);
	TestEqual(TEXT("settled: every base plot standing"), Network->LotsForTest().Num(), BasePlots);
	TestTrue(TEXT("settled: batch buildings"), Sorted().Num() > 0);
	return true;
}

// Edits settling does whole-network work only for a lane table out of step (CSRoadNetworkPreview.h). A field stroke, a terrace, and a path drawn
// and then moved each have the network build (its buildings laid out and its ground written again over the box), and none has it wait for edits
// to settle; a road moved does, and its lane table, written as the edit landed, is not written again then; a pier setting with the roads as they
// were has it wait for nothing either (the piers take it once edits settle, TickBridgePiers). A terrain setting builds nothing and has it wait
// for nothing: the terrain layer takes the setting itself once it has held a moment (TickTerrain). Named for the whole network's preview, which
// was made again only for what it read until CityEditGpu C3 P7 took it out.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesPreviewOnlyForRoadsTest, "PCGPlugins.CSRoadNet.Tiles.PreviewOnlyForRoads",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesPreviewOnlyForRoadsTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(40000.0, -20000.0, 0.0), FRotator(0.0, 15.0, 0.0));
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 128.0f;
	Network->MaxTilesPerBatch = 0;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	// What reads the field, the terraces and the paths: the batch buildings and the ground.
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 600.0f; // the default base box (a square about the roads) only as wide as these roads need
	Network->bBuildGround = true;
	// Whatever else holds video memory on the machine.
	Network->MinFreeVideoMemory = 0;
	const TArray<ACSRoadSplineActor*> Roads = CSRoadTileTests_Grid(World, Network);
	Network->Rebuild();
	Network->FinishWrites();
	// The ground where the roads are, so that the edits below have ground tiles to write again.
	Network->FillGroundHeightMap();
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestTrue(TEXT("built: batch buildings"), Network->NumBuildings > 0);
	TestTrue(TEXT("built: ground tiles"), Network->NumGroundTiles > 0);

	// Frames as the editor runs them, until the build an edit asked for is done and nothing is left to write or settle: whether a build was
	// asked for or ran on the way, and whether edits settling was waited for (bPreviewAsked, named for the preview asked for then until
	// CityEditGpu C3 P7).
	struct FSettled
	{
		bool bBuilt = false;
		bool bPreviewAsked = false;
	};
	auto Settle = [&](const FString& Case)
	{
		FSettled Out;
		for (int32 Frame = 0; Frame < 3000; Frame++)
		{
			Out.bBuilt |= Network->IsUpdatePending() || Network->IsBuilding();
			Network->Tick(0.0f);
			Out.bBuilt |= Network->IsBuilding();
			Out.bPreviewAsked |= Network->IsPreviewPending();
			if (!Network->IsBuilding() && !Network->IsUpdatePending() && !Network->IsPreviewPending() && Network->PendingTiles == 0 && CSMeshWrite::MeshWritesInFlight() == 0) break;
			FlushRenderingCommands();
			if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			FPlatformProcess::Sleep(0.002f);
		}
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		TestFalse(Case + TEXT(": settled"), Network->IsBuilding() || Network->IsUpdatePending() || Network->IsPreviewPending());
		return Out;
	};
	Settle(TEXT("built"));
	TestTrue(TEXT("built: the lane table in step"), Network->PreviewForTest() && !Network->PreviewForTest()->Lanes.NeedsReplaceAll());
	TestTrue(TEXT("built: traffic lanes"), Network->NumTrafficLanes > 0);

	// A change only the buildings and the ground read: the network builds, and nothing waits for edits to settle.
	auto Kept = [&](const FString& Case, TFunctionRef<void()> Change)
	{
		const int32 Before = Network->LaneResyncsForTest();
		Change();
		const FSettled Settled = Settle(Case);
		TestTrue(Case + TEXT(": the network built"), Settled.bBuilt);
		TestFalse(Case + TEXT(": settle asked for"), Settled.bPreviewAsked);
		TestEqual(Case + TEXT(": the lane table written whole once edits settled"), Network->LaneResyncsForTest(), Before);
	};
	// A block of the grid, by the medium road (world cm).
	const FVector2D Block(Network->GetActorTransform().TransformPosition(FVector(0.0, 4500.0, 0.0)));
	Kept(TEXT("field stroke"), [&]() { Field->SetOverhangInBox(Block - FVector2D(2000.0), Block + FVector2D(2000.0), ECSCityOverhangField::Always); });
	Kept(TEXT("terrace"), [&]() { Field->SetTerraceInBox(Block - FVector2D(1500.0), Block + FVector2D(1500.0), 150.0f); });
	ACSCityPathActor* Path = nullptr;
	Kept(TEXT("path drawn"), [&]()
	{
		Path = World->SpawnActor<ACSCityPathActor>();
		if (Path) Path->Path->SetSplinePoints({ FVector(Block.X - 3000.0, Block.Y, 0.0), FVector(Block.X + 3000.0, Block.Y, 0.0) }, ESplineCoordinateSpace::World);
	});
	if (!TestNotNull(TEXT("path"), Path)) return false;
	Kept(TEXT("path moved"), [&]() { Path->Path->SetLocationAtSplinePoint(1, FVector(Block.X + 3000.0, Block.Y + 1500.0, 0.0), ESplineCoordinateSpace::World); });

	// A road moved: the network waits for edits to settle, and the lane table, written by the edit's own update as it landed and in step, is not
	// written whole then (Made: named for the preview made again then until CityEditGpu C3 P7).
	auto Made = [&](const FString& Case, TFunctionRef<void()> Change)
	{
		const int32 Resyncs = Network->LaneResyncsForTest();
		const uint32 Serial = Network->PreviewForTest() ? Network->PreviewForTest()->Lanes.GetSerial() : 0u;
		Change();
		const FSettled Settled = Settle(Case);
		TestTrue(Case + TEXT(": settle asked for"), Settled.bPreviewAsked);
		TestEqual(Case + TEXT(": the lane table written whole once edits settled"), Network->LaneResyncsForTest(), Resyncs);
		TestTrue(Case + TEXT(": the lane table written by the edit, in step"), Network->PreviewForTest() && Network->PreviewForTest()->Lanes.GetSerial() > Serial && !Network->PreviewForTest()->Lanes.NeedsReplaceAll());
		TestTrue(Case + TEXT(": traffic lanes"), Network->NumTrafficLanes > 0);
	};
	Made(TEXT("road moved"), [&]() { Roads.Last()->Spline->SetLocationAtSplinePoint(2, FVector(18000.0 + 4000.0, 15000.0, 0.0), ESplineCoordinateSpace::Local); });
	// A pier setting, the roads as they were: the piers that follow the road map take it once edits settle (TickBridgePiers), and nothing else
	// waits for edits to settle.
	auto PierSpacing = [&]()
	{
		Network->BridgePierSpacing += 5.0f;
		Network->RequestRebuild();
	};
	Kept(TEXT("pier spacing, roads as they were"), PierSpacing);
	// A terrain setting changed as the details panel changes it, the roads as they were: nothing builds, and nothing waits for edits to settle;
	// the terrain layer takes the setting itself once it has held a moment (TickTerrain).
	const int32 ResyncsBeforeTerrain = Network->LaneResyncsForTest();
	Network->TerrainHeightOffset -= 10.0f;
	FPropertyChangedEvent TerrainChanged(FindFProperty<FProperty>(ACSRoadNetworkActor::StaticClass(), GET_MEMBER_NAME_CHECKED(ACSRoadNetworkActor, TerrainHeightOffset)), EPropertyChangeType::ValueSet);
	Network->PostEditChangeProperty(TerrainChanged);
	const FSettled TerrainSettled = Settle(TEXT("terrain setting, roads as they were"));
	TestFalse(TEXT("terrain setting, roads as they were: the network built"), TerrainSettled.bBuilt);
	TestFalse(TEXT("terrain setting, roads as they were: settle asked for"), TerrainSettled.bPreviewAsked);
	TestEqual(TEXT("terrain setting, roads as they were: the lane table written whole once edits settled"), Network->LaneResyncsForTest(), ResyncsBeforeTerrain);
	return true;
}

// Compare the notified path to full content reconciliation, including old tiles and pending work.
// Growing the untouched network must not grow the number of road keys rebuilt by a local edit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesInputDeltaTest, "PCGPlugins.CSRoadNet.Tiles.InputDelta",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadTilesInputDeltaTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	for (const int32 Size : { 128, 4096 })
	{
		TSharedPtr<FSavedNetwork> Current = MakeShared<FSavedNetwork>();
		for (int32 N = 0; N <= Size; N++)
		{
			FSavedNode& Node = Current->Nodes.AddDefaulted_GetRef();
			Node.Position = float3(float(N * 100), 0.0f, 0.0f);
		}
		auto Curve = [](FSavedNetwork& Network, int32 R)
		{
			FRoadSpec& Road = Network.Roads[R];
			const float3 A = Network.Nodes[Road.SourceStart].Position;
			const float3 D = Network.Nodes[Road.SourceEnd].Position;
			Road.Curve = Bezier4x3(A, math::lerp(A, D, 1.0f / 3.0f), math::lerp(A, D, 2.0f / 3.0f), D);
		};
		for (int32 R = 0; R < Size; R++)
		{
			FRoadSpec& Road = Current->Roads.AddDefaulted_GetRef();
			Road.Prefab = TEXT("Small Road");
			Road.bHasSource = true;
			Road.SourceStart = R;
			Road.SourceEnd = R + 1;
			Curve(*Current, R);
		}
		FTileState Incremental;
		FTileState Reference;
		// 256 m tiles of a network at the world's origin.
		const FTileFrame Frame(FTransform::Identity, 25600.0);
		auto Step = [&](const TCHAR* Label, const FSplineNetworkDiff* Diff, bool bPatched, int32 Keys)
		{
			FTileNetwork Local;
			FTileNetwork Full;
			Incremental.Prepare(Current, Diff, Frame, Local);
			Full.Build(Current->Roads, Current->Nodes, Frame);
			TestEqual(FString(Label) + TEXT(": index path"), Local.bIncremental, bPatched);
			TestEqual(FString(Label) + TEXT(": keys rebuilt"), Local.KeysBuilt, Keys);
			for (int32 R = 0; R < Full.Roads.Num(); R++)
			{
				const FTileRoad& A = Local.Roads[R];
				const FTileRoad& B = Full.Roads[R];
				if (!TestTrue(FString(Label) + TEXT(": road record"), A.Key == B.Key && A.Tile == B.Tile && A.StartNode == B.StartNode && A.EndNode == B.EndNode)) return;
			}
			const TArray<int32> Affected = Incremental.Affected(Local);
			const TArray<int32> Expected = Reference.Affected(Full);
			if (!TestTrue(FString(Label) + TEXT(": affected roads"), Affected == Expected)) return;
			const TSet<FIntPoint> Gone = Incremental.TilesGone(Local);
			const TSet<FIntPoint> ExpectedGone = Reference.TilesGone(Full);
			TestTrue(FString(Label) + TEXT(": old tiles"), Gone.Num() == ExpectedGone.Num() && Gone.Includes(ExpectedGone));
			// The tiles the GPU looks at (CityEditGpu B1): those of the roads within a ring of the affected ones, and those of the roads that went.
			const TArray<FIntPoint> Candidates = Incremental.Candidates(Local, Affected);
			const TArray<FIntPoint> ExpectedCandidates = Reference.Candidates(Full, Expected);
			TestTrue(FString::Printf(TEXT("%s: candidate tiles (%d, the full index %d)"), Label, Candidates.Num(), ExpectedCandidates.Num()), Candidates == ExpectedCandidates);
			TSet<FIntPoint> Reach;
			Reach.Append(Candidates);
			TArray<int32> Scanned;
			for (int32 R = 0; R < Full.Roads.Num(); R++) if (Reach.Contains(Full.Roads[R].Tile)) Scanned.Add(R);
			TestTrue(FString(Label) + TEXT(": indexed tiles"), Local.InTiles(Reach) == Scanned);
			// A stand-in for the GPU's list: every candidate found changed. The fingerprints themselves are covered by Tiles.DirtyGpu, the
			// meshes by Tiles.Actor / Subgraph / Batches / NoWait.
			int32 Edited = 0, Fresh = 0, ExpectedEdited = 0, ExpectedFresh = 0;
			const auto Dirty = Incremental.Dirty(Local, Reach, false, {}, Edited, Fresh);
			const auto ExpectedDirty = Reference.Dirty(Full, Reach, false, {}, ExpectedEdited, ExpectedFresh);
			TestTrue(FString(Label) + TEXT(": dirty tiles and their roads"), Dirty.OrderIndependentCompareEqual(ExpectedDirty));
			TestEqual(FString(Label) + TEXT(": fresh tiles"), Fresh, ExpectedFresh);
			TestEqual(FString(Label) + TEXT(": edited tiles"), Edited, ExpectedEdited);
			TArray<FIntPoint> Written;
			if (!Dirty.IsEmpty()) Written.Add(Dirty.begin()->Key);
			Incremental.Commit(Local, 1, Dirty, Edited, Written);
			Reference.Commit(Full, 1, ExpectedDirty, ExpectedEdited, Written);
			TestEqual(FString(Label) + TEXT(": backlog"), Incremental.NumPending(), Reference.NumPending());
			Incremental.KeepNetwork(MoveTemp(Local), Current);
		};
		Step(TEXT("initial"), nullptr, false, Size);
		for (int32 Move = 0; Move < 8; Move++)
		{
			const TSharedPtr<FSavedNetwork> Before = Current;
			Current = MakeShared<FSavedNetwork>(*Before);
			FSplineNetworkDiff Diff;
			Diff.bValid = true;
			Diff.bStableSlots = true;
			Diff.BaseSnapshot = Before;
			Diff.AddedNodes = { 64 };
			Diff.RemovedNodes = { 64 };
			if (Move % 3 == 2) Current->Nodes[64].bOutside = !Current->Nodes[64].bOutside;
			else
			{
				Current->Nodes[64].Position.z = Move % 2 ? 0.0f : 800.0f;
				Curve(*Current, 63);
				Curve(*Current, 64);
				Diff.AddedRoads = { 63, 64 };
				Diff.RemovedRoads = { 63, 64 };
			}
			Step(TEXT("drag / node metadata"), &Diff, true, 2);
		}
		Step(TEXT("pending tiles, same snapshot"), nullptr, true, 0);
		// A cancelled async job must not leave an index that pretends its inputs were committed.
		FTileNetwork Cancelled;
		Incremental.Prepare(Current, nullptr, Frame, Cancelled);
		Step(TEXT("cancelled job"), nullptr, false, Size);
		{
			const TSharedPtr<FSavedNetwork> Before = Current;
			Current = MakeShared<FSavedNetwork>(*Before);
			Swap(Current->Roads[63], Current->Roads[64]);
			FSplineNetworkDiff Diff;
			Diff.bValid = Diff.bStableSlots = true;
			Diff.BaseSnapshot = Before;
			Diff.AddedRoads = Diff.RemovedRoads = { 63, 64 };
			Step(TEXT("content keys exchanged"), &Diff, true, 2);
		}
		{
			const TSharedPtr<FSavedNetwork> Before = Current;
			Current = MakeShared<FSavedNetwork>(*Before);
			Current->Roads[3] = Current->Roads[4];
			FSplineNetworkDiff Diff;
			Diff.bValid = Diff.bStableSlots = true;
			Diff.BaseSnapshot = Before;
			Diff.AddedRoads = Diff.RemovedRoads = { 3 };
			Step(TEXT("duplicate content fallback"), &Diff, false, Size);
		}
		{
			const TSharedPtr<FSavedNetwork> Before = Current;
			Current = MakeShared<FSavedNetwork>(*Before);
			Current->Roads.RemoveAt(3);
			FSplineNetworkDiff Diff;
			Diff.bValid = true;
			Diff.BaseSnapshot = Before;
			Diff.RemovedRoads = { 3 };
			Step(TEXT("structural removal"), &Diff, false, Size - 1);
		}
		{
			const TSharedPtr<FSavedNetwork> Before = Current;
			Current = MakeShared<FSavedNetwork>(*Before);
			Current->Nodes[80].bOutside = !Current->Nodes[80].bOutside;
			FSplineNetworkDiff Diff;
			Diff.bValid = Diff.bStableSlots = true;
			// A delta against any other snapshot must not silently miss this edit.
			const TSharedPtr<FSavedNetwork> WrongBase = MakeShared<FSavedNetwork>();
			Diff.BaseSnapshot = WrongBase;
			Step(TEXT("mismatched delta base"), &Diff, false, Size - 1);
		}
	}
	return true;
}

namespace
{
// The road tiles an edit changes, as the CPU found them before CityEditGpu B1 moved the comparison onto the GPU: every road's output (its
// edge geometry, both edge-node geometries and its three compositions, bit for bit) from a whole build of the network before and after, by
// road key (CSRoad::FTileNetwork); the tiles of the roads at a node of a road whose output changed or that came, or of a road that went, and
// the tiles the roads that went were in. False, with Error, when a build fails.
bool CSRoadTileTests_OutputsChanged(const CSRoad::FSavedNetwork& Before, const CSRoad::FSavedNetwork& After, const CSRoad::FTileFrame& Frame, TSet<FIntPoint>& Out, FString& Error)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	struct FBuilt
	{
		CSRoad::FTileNetwork Tiles;
		TMap<uint64, TArray<uint8>> Outputs;
	};
	auto Build = [&](const CSRoad::FSavedNetwork& Network, FBuilt& Built)
	{
		Built.Tiles.Build(Network.Roads, Network.Nodes, Frame);
		CSRoad::FGraph Graph;
		Graph.bLeftHandTraffic = Network.bLeftHandTraffic;
		CSRoad::FGpuGeometryInput Input;
		CSRoad::FGpuGeometryResult Geometry;
		if (!Graph.Build(Lib.Assets, Network.Roads, Network.Nodes, Error) || !Input.Build(Graph, Lib.Assets, nullptr, Error) || !CSRoad::RunGeometryBlocking(Input, Geometry, Error)) return false;
		for (const CSRoad::FRoadInstance& Instance : Graph.Roads)
		{
			TArray<uint8>& Bytes = Built.Outputs.Add(Built.Tiles.Roads[Instance.SpecIndex].Key);
			auto Append = [&Bytes](const auto& Value) { Bytes.Append(reinterpret_cast<const uint8*>(&Value), int32(sizeof(Value))); };
			Append(Geometry.Edges[Instance.Entity]);
			Append(Geometry.StartNodes[Instance.Entity]);
			Append(Geometry.EndNodes[Instance.Entity]);
			Append(Instance.EdgeComposition);
			Append(Instance.StartComposition);
			Append(Instance.EndComposition);
		}
		return true;
	};
	FBuilt Old;
	FBuilt New;
	if (!Build(Before, Old) || !Build(After, New)) return false;
	TSet<uint64> Nodes;
	for (const CSRoad::FTileRoad& Road : New.Tiles.Roads)
	{
		const TArray<uint8>* Was = Old.Outputs.Find(Road.Key);
		const TArray<uint8>* Now = New.Outputs.Find(Road.Key);
		if (Was && Now && *Was == *Now) continue;
		Nodes.Add(Road.StartNode);
		Nodes.Add(Road.EndNode);
	}
	Out.Reset();
	for (const CSRoad::FTileRoad& Road : Old.Tiles.Roads)
	{
		if (New.Tiles.ContainsKey(Road.Key)) continue;
		Nodes.Add(Road.StartNode);
		Nodes.Add(Road.EndNode);
		Out.Add(Road.Tile);
	}
	for (const uint64 Node : Nodes) if (const TArray<int32>* At = New.Tiles.At(Node)) for (const int32 Road : *At) Out.Add(New.Tiles.Roads[Road].Tile);
	return true;
}

// Tiles as text: " (x, y)" each, by row then column.
FString CSRoadTileTests_Keys(TArray<FIntPoint> Keys)
{
	Keys.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	FString Text;
	for (const FIntPoint& Key : Keys) Text += FString::Printf(TEXT(" (%d, %d)"), Key.X, Key.Y);
	return Text.IsEmpty() ? FString(TEXT(" none")) : Text;
}
}

// CityEditGpu B1 (CSRoadTileFingerprint.h): after an edit, the tiles the GPU's list names are those whose roads' outputs changed, as the CPU
// found them before (CSRoadTileTests_OutputsChanged), no more and no fewer; exactly those are written, and the other tiles keep their meshes.
// A road moved, one removed, one added, one's prefab changed; then nothing, and no tile is looked at. The first build looks at every tile and
// names every one (all fresh). The splines convert whole (bIncrementalSplines off), so that the network's sub-graphs take their roads in the
// order the whole builds here do (ties in the geometry go by that order).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesDirtyGpuTest, "PCGPlugins.CSRoadNet.Tiles.DirtyGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesDirtyGpuTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(40000.0, -20000.0, 0.0), FRotator(0.0, 15.0, 0.0));
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 128.0f;
	Network->MaxTilesPerBatch = 0;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->bIncrementalSplines = false;
	// Whatever else holds video memory on the machine.
	Network->MinFreeVideoMemory = 0;
	const TArray<ACSRoadSplineActor*> Roads = CSRoadTileTests_Grid(World, Network);
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestTrue(FString::Printf(TEXT("built: every tile looked at on the GPU (%d looked at, %d tiles)"), Network->RoadTilesScannedForTest(), Network->NumTiles),
		Network->NumTiles > 0 && Network->RoadTilesScannedForTest() >= Network->NumTiles);
	TestEqual(TEXT("built: every tile looked at named (fresh)"), Network->RoadDirtyTilesForTest().Num(), Network->RoadTilesScannedForTest());

	// Each road tile's mesh by its tile, once the edits a tick sent on their way have run. Keyed by the name its bake is drawn by
	// (FrozenName, NaniteTile_<x>_<y>): the component's own name is made unique by the engine, which renumbers the row (RoadTile_0_1 can be
	// tile (0, 0), RoadTile_0_-1_0 tile (0, -1); CSTiledMeshSet.h).
	auto Meshes = [&]()
	{
		Network->FinishWrites();
		TMap<FString, uint32> Out;
		for (const UCSMeshRenderComponent* Component : CSRoadTest::Built<UCSMeshRenderComponent>(Network))
		{
			if (Component->GetName().StartsWith(TEXT("RoadTile")) && Component->GetGpuMesh()) Out.Add(Component->FrozenName, HashCombine(GetTypeHash(Component->GetGpuMesh()), Component->GetGpuMesh()->GetGeneration()));
		}
		return Out;
	};
	// The network's road tiles: squares of the world (CSRoadTiles.h), as it takes them.
	const CSRoad::FTileFrame TileFrame(Network->GetActorTransform(), CSCity::GridTileCm(double(Network->TileSize) * 100.0));
	auto Edit = [&](const FString& Case, TFunctionRef<void()> Change)
	{
		const CSRoad::FSavedNetwork* Was = Network->RoadsForTest();
		if (!TestNotNull(Case + TEXT(": the network as built before"), Was)) return;
		const CSRoad::FSavedNetwork Before = *Was;
		const TMap<FString, uint32> MeshesBefore = Meshes();
		Change();
		CSRoadTest::TickBuild(Network);
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		const CSRoad::FSavedNetwork* After = Network->RoadsForTest();
		if (!TestNotNull(Case + TEXT(": the network as built after"), After)) return;
		TSet<FIntPoint> Expected;
		FString Error;
		const bool bCompared = CSRoadTileTests_OutputsChanged(Before, *After, TileFrame, Expected, Error);
		if (!TestTrue(FString::Printf(TEXT("%s: the whole networks before and after built (%s)"), *Case, *Error), bCompared)) return;
		TSet<FIntPoint> Named;
		Named.Append(Network->RoadDirtyTilesForTest());
		const TArray<FIntPoint> Extra = Named.Difference(Expected).Array();
		const TArray<FIntPoint> Missed = Expected.Difference(Named).Array();
		TestTrue(Case + TEXT(": some tiles' roads came out different"), Expected.Num() > 0);
		TestEqual(FString::Printf(TEXT("%s: tiles the GPU named whose roads came out as before:%s"), *Case, *CSRoadTileTests_Keys(Extra)), Extra.Num(), 0);
		TestEqual(FString::Printf(TEXT("%s: tiles whose roads came out different that the GPU did not name:%s"), *Case, *CSRoadTileTests_Keys(Missed)), Missed.Num(), 0);
		TestTrue(FString::Printf(TEXT("%s: the GPU named only tiles it looked at (%d looked at, %d named)"), *Case, Network->RoadTilesScannedForTest(), Named.Num()),
			Network->RoadTilesScannedForTest() >= Named.Num());
		TestEqual(FString::Printf(TEXT("%s: tiles written (those changed:%s)"), *Case, *CSRoadTileTests_Keys(Expected.Array())), Network->TilesRebuilt, Expected.Num());
		// The tiles not named keep their meshes.
		TSet<FString> NamedComponents;
		for (const FIntPoint& Key : Expected) NamedComponents.Add(FString::Printf(TEXT("NaniteTile_%d_%d"), Key.X, Key.Y));
		const TMap<FString, uint32> MeshesAfter = Meshes();
		TArray<FString> Touched;
		for (const TPair<FString, uint32>& Pair : MeshesBefore) if (!NamedComponents.Contains(Pair.Key) && MeshesAfter.FindRef(Pair.Key) != Pair.Value) Touched.Add(Pair.Key);
		TestEqual(FString::Printf(TEXT("%s: tiles not named whose meshes changed or went: %s"), *Case, *FString::Join(Touched, TEXT(", "))), Touched.Num(), 0);
		AddInfo(FString::Printf(TEXT("%s: %d tiles looked at on the GPU, %d named and written of %d:%s"), *Case, Network->RoadTilesScannedForTest(), Named.Num(), Network->NumTiles,
			*CSRoadTileTests_Keys(Named.Array())));
	};

	Edit(TEXT("road moved"), [&]() { Roads.Last()->Spline->SetLocationAtSplinePoint(2, FVector(18000.0 + 4000.0, 15000.0, 0.0), ESplineCoordinateSpace::Local); });
	Edit(TEXT("road removed"), [&]() { Roads[1]->Destroy(); });
	Edit(TEXT("road added"), [&]() { CSRoadTileTests_Road(World, Network, { FVector(-21000.0, -4000.0, 0.0), FVector(21000.0, 4500.0, 0.0) }, TEXT("Small Road")); });
	Edit(TEXT("prefab changed"), [&]()
	{
		Roads[3]->Spline->Prefab = TEXT("Medium Road");
		Roads[3]->Spline->NotifyNetwork();
	});

	// Nothing changed: no tile looked at, none named, none written.
	Network->Rebuild();
	TestEqual(TEXT("unchanged: error"), Network->LastError, FString());
	TestEqual(TEXT("unchanged: tiles looked at on the GPU"), Network->RoadTilesScannedForTest(), 0);
	TestEqual(TEXT("unchanged: tiles named"), Network->RoadDirtyTilesForTest().Num(), 0);
	TestEqual(TEXT("unchanged: tiles written"), Network->TilesRebuilt, 0);
	return true;
}

// CityEditGpu B1: the GPU's list of the tiles an edit changed comes back in the round trip the tile writes waited for before (the sub-graph's
// geometry and refinement counts), so an edit's tiles are written in the tick that round trip lands: no later than a bare round trip of the
// network (FRefineCountsReadback, polled a tick at a time as a build is) lands in the same frames, one GPU round trip, no wait in the ticks;
// and they have landed by the next tick. With markings (the edge and node tables come back too, for the CPU's decals) and without (the counts
// and the list alone). Between ticks the render thread and the GPU are let finish (waited for), so that every run counts the same ticks.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesDetectTicksTest, "PCGPlugins.CSRoadNet.Tiles.DetectTicks",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesDetectTicksTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(40000.0, -20000.0, 0.0), FRotator(0.0, 15.0, 0.0));
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 128.0f;
	Network->MaxTilesPerBatch = 0;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	// Whatever else holds video memory on the machine.
	Network->MinFreeVideoMemory = 0;
	// Only the road tiles write: no cars.
	Network->SetShowTraffic(false);
	const TArray<ACSRoadSplineActor*> Roads = CSRoadTileTests_Grid(World, Network);
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());

	// Between two of the editor's frames: the render thread done with what the tick queued and the GPU with what that sent it, then the game
	// thread's tasks (a write's landing among them).
	auto Between = []()
	{
		ENQUEUE_RENDER_COMMAND(CSRoadTileTestsIdle)([](FRHICommandListImmediate& RHICmdList) { RHICmdList.SubmitAndBlockUntilGPUIdle(); });
		FlushRenderingCommands();
		if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
	};
	// A bare round trip of the network as built (the whole graph's geometry, its tables back): the tick it has landed in, made at tick 0 and
	// polled once a tick from then on, as a build in tiles polls its own (the first time right after starting it).
	auto Bare = [&]()
	{
		const CSRoad::FSavedNetwork* Built = Network->RoadsForTest();
		CSRoad::FGraph Graph;
		CSRoad::FGpuGeometryInput Input;
		FString Error;
		if (!Built || !Graph.Build(Lib.Assets, Built->Roads, Built->Nodes, Error) || !Input.Build(Graph, Lib.Assets, nullptr, Error))
		{
			AddError(FString::Printf(TEXT("the bare round trip's graph: %s"), *Error));
			return int32(INDEX_NONE);
		}
		CSRoad::FRefineCountsReadback Trip(MoveTemp(Input), CSRoad::FGpuRoadMeshInput(), nullptr);
		if (Trip.Poll()) return int32(0);
		for (int32 Tick = 1; Tick < 100; Tick++)
		{
			Between();
			if (Trip.Poll()) return Tick;
		}
		return int32(INDEX_NONE);
	};
	auto Measure = [&](const FString& Case, TFunctionRef<void()> Change)
	{
		const int32 Baseline = Bare();
		const int64 WaitsBefore = UCSMesh::GetBlockingFlushCount();
		Change();
		// Tick 0: the edit's build starts, its round trip on its way.
		Network->Tick(0.0f);
		TestTrue(Case + TEXT(": the edit's build waits for the GPU"), Network->IsBuilding());
		int32 Queued = INDEX_NONE;
		int32 Landed = INDEX_NONE;
		for (int32 Tick = 1; Tick < 100 && Landed == INDEX_NONE; Tick++)
		{
			Between();
			if (Queued != INDEX_NONE)
			{
				if (CSMeshWrite::MeshWritesInFlight() == 0) Landed = Tick;
				continue;
			}
			Network->Tick(0.0f);
			if (!Network->IsBuilding()) Queued = Tick;
		}
		const int64 Waits = UCSMesh::GetBlockingFlushCount() - WaitsBefore;
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		TestTrue(Case + TEXT(": tiles written"), Network->TilesRebuilt > 0);
		TestEqual(Case + TEXT(": GPU round trips the edit's build waited for"), Network->RoadRoundTripsForTest(), 1);
		TestTrue(FString::Printf(TEXT("%s: the tiles written %d ticks after the edit; a bare round trip of the network lands in %d"), *Case, Queued, Baseline),
			Queued != INDEX_NONE && Baseline != INDEX_NONE && Queued <= Baseline);
		// Polled once a tick from the edit's own (each of those a tick waited), and written in the tick the round trip landed.
		TestEqual(FString::Printf(TEXT("%s: ticks the build waited for its round trip, against the tick its tiles were written in"), *Case), Network->RoadWaitTicksForTest(), Queued);
		TestTrue(FString::Printf(TEXT("%s: the tiles landed %d ticks after the edit, %d after they were written"), *Case, Landed, Landed - Queued), Landed != INDEX_NONE && Landed <= Queued + 1);
		TestEqual(Case + TEXT(": waits in the ticks"), Waits, int64(0));
		AddInfo(FString::Printf(TEXT("%s: %d tiles written %d ticks after the edit and landed after %d; a bare round trip lands in %d"), *Case, Network->TilesRebuilt, Queued, Landed, Baseline));
		Network->FinishWrites();
	};

	Measure(TEXT("markings, street end moved"), [&]() { Roads.Last()->Spline->SetLocationAtSplinePoint(2, FVector(18000.0 + 4000.0, 15000.0, 0.0), ESplineCoordinateSpace::Local); });
	Network->bBuildMarkings = false;
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("markings off: error"), Network->LastError, FString());
	// CityEditGpu B3: with markings off the decal pool lets its components go at the network's next tick (TickAllDecalFits), without a wait:
	// each one's GPU mesh goes to the render thread after its proxy (CSRoad::DestroyDecalComponent), not with a flush apiece (9 on this grid).
	const int64 WaitsBeforeRelease = UCSMesh::GetBlockingFlushCount();
	Network->Tick(0.0f);
	TestEqual(TEXT("markings off: waits in the tick the decal pool goes in"), UCSMesh::GetBlockingFlushCount() - WaitsBeforeRelease, int64(0));
	TestEqual(TEXT("markings off: the decal pool's components gone"), Network->DecalComponentsForTest(), 0);
	Measure(TEXT("no markings, street end moved back"), [&]() { Roads.Last()->Spline->SetLocationAtSplinePoint(2, FVector(18000.0 + 1500.0, 16000.0, 0.0), ESplineCoordinateSpace::Local); });
	return true;
}

#endif
