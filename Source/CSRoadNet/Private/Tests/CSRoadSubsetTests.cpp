#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSMeshRenderComponent.h"
#include "CSCityGrid.h"
#include "CSRoadGpuGeometry.h"
#include "CSRoadGpuMesh.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadNetworkFile.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "CSRoadTiles.h"
#include "Engine/World.h"
#include "HAL/PlatformProcess.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "Tests/AutomationEditorCommon.h"

// CityEditGpu wave 5 S: the road tiles' subsets drawn from the composition pool on the GPU (B2, CSRoadGpuMesh.h), and the tiles' components
// through a drag across tile borders (CSRoadTiles.h).

namespace
{
// A spline road under the network (points in its space, cm).
ACSRoadSplineActor* CSRoadSubsetTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const TArray<FVector>& Points, const FString& Prefab, bool bAlley = false)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = Prefab;
	if (bAlley) Road->Spline->Tier = ECSRoadTier::Alley;
	Road->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::Local);
	return Road;
}

// The six streams a road mesh writes, each as 32-bit words: positions (3 a vertex), tangents (2), texture coordinates (2), colours (1),
// indices, material ids (1 a triangle).
static const TCHAR* CSRoadSubsetTests_StreamNames[6] = { TEXT("position"), TEXT("tangent"), TEXT("uv"), TEXT("colour"), TEXT("index"), TEXT("material id") };

// Mesh drawn on its graph's geometry into streams of its own size, cleared first (blocking), and read back.
bool CSRoadSubsetTests_Draw(const CSRoad::FGpuGeometryInput& Geometry, const CSRoad::FGpuRoadMeshInput& Mesh, TArray<uint32> (&OutStreams)[6], FString& OutError)
{
	const uint32 V = Mesh.NumVertices;
	const uint32 I = Mesh.NumIndices;
	const uint32 Counts[6] = { V * 3u, V * 2u, V * 2u, V, I, I / 3u };
	TArray<TPair<void*, uint32>> Targets;
	for (int32 S = 0; S < 6; S++)
	{
		OutStreams[S].SetNumZeroed(int32(FMath::Max(Counts[S], 1u)));
		Targets.Add({ OutStreams[S].GetData(), uint32(OutStreams[S].Num()) * uint32(sizeof(uint32)) });
	}
	const bool bRead = CSRoad::RunGraphBlocking([&](FRDGBuilder& GraphBuilder)
	{
		const CSRoad::FGpuGeometryOutput GeometryOut = CSRoad::AddGeometryPasses(GraphBuilder, Geometry);
		TArray<FRDGBufferRef> Buffers;
		for (int32 S = 0; S < 6; S++)
		{
			const FRDGBufferRef Buffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), FMath::Max(Counts[S], 1u)), TEXT("CSRoadSubsetTests.Stream"));
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Buffer, PF_R32_UINT)), 0u);
			Buffers.Add(Buffer);
		}
		CSRoad::FGpuRoadMeshTarget Target;
		Target.Positions = Buffers[0];
		Target.Tangents = Buffers[1];
		Target.TexCoords = Buffers[2];
		Target.Colors = Buffers[3];
		Target.Indices = Buffers[4];
		Target.MaterialIds = Buffers[5];
		Target.VertexCapacity = V;
		Target.IndexCapacity = I;
		CSRoad::AddRoadMeshPasses(GraphBuilder, GeometryOut, Mesh, Target);
		return Buffers;
	}, Targets);
	if (!bRead) OutError = TEXT("the streams did not come back from the GPU");
	return bRead;
}

// How many layout entries differ between the input drawn from the pool and the one of its own: the counts, the slots, the bounds, every
// instance's composition, parameters, offsets and refined sizes, and the sizes of the compositions they draw; the first few logged.
int32 CSRoadSubsetTests_LayoutDifferences(FAutomationTestBase& Test, const FString& Label, const CSRoad::FGpuRoadMeshInput& Mine, const CSRoad::FGpuRoadMeshInput& Theirs)
{
	int32 Differences = 0;
	auto Note = [&](const FString& What)
	{
		if (Differences++ < 4) Test.AddInfo(FString::Printf(TEXT("%s: %s"), *Label, *What));
	};
	if (Mine.NumVertices != Theirs.NumVertices || Mine.NumIndices != Theirs.NumIndices) Note(FString::Printf(TEXT("%u vertices and %u indices, BuildSubset %u and %u"), Mine.NumVertices, Mine.NumIndices, Theirs.NumVertices, Theirs.NumIndices));
	if (Mine.NumDrawnInstances != Theirs.NumDrawnInstances || Mine.NumDrawnVertices != Theirs.NumDrawnVertices || Mine.NumDrawnIndices != Theirs.NumDrawnIndices)
	{
		Note(FString::Printf(TEXT("draws %u instances, %u vertices, %u indices; BuildSubset %u, %u, %u"), Mine.NumDrawnInstances, Mine.NumDrawnVertices, Mine.NumDrawnIndices,
			Theirs.NumDrawnInstances, Theirs.NumDrawnVertices, Theirs.NumDrawnIndices));
	}
	if (Mine.MaterialSlots != Theirs.MaterialSlots) Note(FString::Printf(TEXT("material slots [%s], BuildSubset [%s]"), *FString::Join(Mine.MaterialSlots, TEXT(", ")), *FString::Join(Theirs.MaterialSlots, TEXT(", "))));
	if (!(Mine.Bounds == Theirs.Bounds)) Note(FString::Printf(TEXT("bounds %s, BuildSubset %s"), *Mine.Bounds.ToString(), *Theirs.Bounds.ToString()));
	if (Mine.RefineInstances != Theirs.RefineInstances || Mine.NumRefineItems != Theirs.NumRefineItems) Note(FString::Printf(TEXT("%d refined instances, %u items; BuildSubset %d, %u"), Mine.RefineInstances.Num(),
		Mine.NumRefineItems, Theirs.RefineInstances.Num(), Theirs.NumRefineItems));
	if (Mine.Instances.Num() != Theirs.Instances.Num())
	{
		Note(FString::Printf(TEXT("%d instances, BuildSubset %d"), Mine.Instances.Num(), Theirs.Instances.Num()));
		return Differences;
	}
	for (int32 Index = 0; Index < Mine.Instances.Num(); Index++)
	{
		const CSRoad::FGpuMeshInstance& A = Mine.Instances[Index];
		const CSRoad::FGpuMeshInstance& B = Theirs.Instances[Index];
		const bool bSame = A.Mesh == B.Mesh && A.Parameters == B.Parameters && A.VertexOffset == B.VertexOffset && A.IndexOffset == B.IndexOffset && A.JunctionSlot == B.JunctionSlot
			&& A.RefineItemOffset == B.RefineItemOffset && A.RefinedVertexCount == B.RefinedVertexCount && A.RefinedTriangleCount == B.RefinedTriangleCount;
		if (!bSame)
		{
			Note(FString::Printf(TEXT("instance %d (composition %u, parameters %u): vertices at %u, indices at %u, %u midpoints, %u leaves; BuildSubset composition %u, parameters %u, at %u and %u, %u and %u"),
				Index, A.Mesh, A.Parameters, A.VertexOffset, A.IndexOffset, A.RefinedVertexCount, A.RefinedTriangleCount, B.Mesh, B.Parameters, B.VertexOffset, B.IndexOffset,
				B.RefinedVertexCount, B.RefinedTriangleCount));
			continue;
		}
		if (!Mine.Meshes.IsValidIndex(int32(A.Mesh)) || !Theirs.Meshes.IsValidIndex(int32(B.Mesh))) continue;
		const CSRoad::FGpuMeshRange& RangeA = Mine.Meshes[A.Mesh];
		const CSRoad::FGpuMeshRange& RangeB = Theirs.Meshes[B.Mesh];
		if (RangeA.VertexCount != RangeB.VertexCount || RangeA.IndexCount != RangeB.IndexCount || RangeA.RefineCount != RangeB.RefineCount)
		{
			Note(FString::Printf(TEXT("composition %u: %u vertices, %u indices, %u base triangles; BuildSubset %u, %u, %u"), A.Mesh, RangeA.VertexCount, RangeA.IndexCount, RangeA.RefineCount,
				RangeB.VertexCount, RangeB.IndexCount, RangeB.RefineCount));
		}
	}
	return Differences;
}

// How many words differ, stream by stream, between two drawings of inputs with the same layout; the first few logged.
int32 CSRoadSubsetTests_StreamDifferences(FAutomationTestBase& Test, const FString& Label, const TArray<uint32> (&Mine)[6], const TArray<uint32> (&Theirs)[6])
{
	int32 Differences = 0;
	for (int32 S = 0; S < 6; S++)
	{
		if (Mine[S].Num() != Theirs[S].Num())
		{
			Test.AddInfo(FString::Printf(TEXT("%s: %d %s words, BuildSubset %d"), *Label, Mine[S].Num(), CSRoadSubsetTests_StreamNames[S], Theirs[S].Num()));
			Differences++;
			continue;
		}
		for (int32 W = 0; W < Mine[S].Num(); W++)
		{
			if (Mine[S][W] == Theirs[S][W]) continue;
			if (Differences++ < 4) Test.AddInfo(FString::Printf(TEXT("%s: %s word %d is 0x%08x, BuildSubset 0x%08x"), *Label, CSRoadSubsetTests_StreamNames[S], W, Mine[S][W], Theirs[S][W]));
		}
	}
	return Differences;
}

// The road tile components by name, each with its tile's key (FrozenName, NaniteTile_<x>_<y>: the name is renumbered by the engine).
TMap<FString, UCSMeshRenderComponent*> CSRoadSubsetTests_TileComponents(const ACSRoadNetworkActor* Network)
{
	TMap<FString, UCSMeshRenderComponent*> Out;
	for (UCSMeshRenderComponent* Component : CSRoadTest::Built<UCSMeshRenderComponent>(Network)) if (Component->GetName().StartsWith(TEXT("RoadTile"))) Out.Add(Component->GetName(), Component);
	return Out;
}

// The components of Before that are gone or not the same object any more (destroyed), and those of After that Before did not have (made);
// as text, each with its tile.
FString CSRoadSubsetTests_Churn(const TMap<FString, UCSMeshRenderComponent*>& Before, const TMap<FString, UCSMeshRenderComponent*>& After, int32& OutGone, int32& OutMade)
{
	OutGone = 0;
	OutMade = 0;
	FString Text;
	for (const TPair<FString, UCSMeshRenderComponent*>& Pair : Before)
	{
		if (After.FindRef(Pair.Key) == Pair.Value) continue;
		OutGone++;
		Text += FString::Printf(TEXT(" gone %s (%s);"), *Pair.Key, IsValid(Pair.Value) ? *Pair.Value->FrozenName : TEXT("destroyed"));
	}
	for (const TPair<FString, UCSMeshRenderComponent*>& Pair : After)
	{
		if (Before.FindRef(Pair.Key) == Pair.Value) continue;
		OutMade++;
		Text += FString::Printf(TEXT(" made %s (%s);"), *Pair.Key, *Pair.Value->FrozenName);
	}
	return Text.IsEmpty() ? FString(TEXT(" none")) : Text;
}
}

// CityEditGpu B2 (CSRoadGpuMesh.h): every road tile's subset drawn from the network's composition pool on the GPU (BuildResident, its
// refinement shared from one count over every tile's instances, as a round's tiles share their sub-graph's) against the subset BuildSubset
// copies on the CPU, counted on its own (the slots its own): the same layout (instances, offsets, slots, bounds) and the same six streams
// word for word, vertices, indices and material ids. On a grid of small roads, a medium road, a gravel road and an alley the medium road
// cuts; then a point moved, a road added, a road removed, and nothing changed. The pool holds each composition the graphs drew once, and
// takes nothing up when nothing changed.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesResidentSubsetsTest, "PCGPlugins.CSRoadNet.Tiles.ResidentSubsets",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesResidentSubsetsTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(12000.0, -8000.0, 0.0), FRotator(0.0, 10.0, 0.0));
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	// Whatever else holds video memory on the machine.
	Network->MinFreeVideoMemory = 0;
	Network->SetShowTraffic(false);
	for (const double Y : { -6000.0, 3000.0 }) CSRoadSubsetTests_Road(World, Network, { FVector(-16000.0, Y, 0.0), FVector(16000.0, Y, 0.0) }, TEXT("Small Road"));
	ACSRoadSplineActor* Medium = CSRoadSubsetTests_Road(World, Network, { FVector(-5000.0, -12000.0, 0.0), FVector(-5000.0, 12000.0, 0.0) }, TEXT("Medium Road"));
	ACSRoadSplineActor* Gravel = CSRoadSubsetTests_Road(World, Network, { FVector(7000.0, -12000.0, 0.0), FVector(7000.0, 0.0, 0.0), FVector(9000.0, 12000.0, 0.0) }, TEXT("Gravel Road"));
	CSRoadSubsetTests_Road(World, Network, { FVector(-14000.0, 9000.0, 0.0), FVector(4000.0, 9000.0, 0.0) }, TEXT("Alley"), true);

	// One pool for every edit, as a network keeps it.
	CSRoad::FCompositionMeshCache Cache;
	TSet<const CSRoad::FComposition*> Seen;
	auto Compare = [&](const FString& Case)
	{
		Network->Rebuild();
		TestEqual(Case + TEXT(": build error"), Network->LastError, FString());
		const CSRoad::FSavedNetwork* Built = Network->RoadsForTest();
		if (!TestNotNull(Case + TEXT(": the network as built"), Built)) return;
		// The network's road tiles: squares of the world (CSRoadTiles.h), as it takes them.
		const CSRoad::FTileFrame TileFrame(Network->GetActorTransform(), CSCity::GridTileCm(double(Network->TileSize) * 100.0));
		CSRoad::FGraph Graph;
		Graph.bLeftHandTraffic = Built->bLeftHandTraffic;
		CSRoad::FGpuGeometryInput Geometry;
		FString Error;
		if (!Graph.Build(Lib.Assets, Built->Roads, Built->Nodes, Error) || !Geometry.Build(Graph, Lib.Assets, nullptr, Error))
		{
			AddError(FString::Printf(TEXT("%s: the graph: %s"), *Case, *Error));
			return;
		}
		CSRoad::FTileNetwork Tiles;
		Tiles.Build(Built->Roads, Built->Nodes, TileFrame);
		TArray<int32> RoadOfEntity;
		RoadOfEntity.Init(INDEX_NONE, Graph.NumEntities());
		TArray<int32> RoadOfSpec;
		RoadOfSpec.Init(INDEX_NONE, Built->Roads.Num());
		for (int32 Road = 0; Road < Graph.Roads.Num(); Road++)
		{
			RoadOfEntity[Graph.Roads[Road].Entity] = Road;
			RoadOfSpec[Graph.Roads[Road].SpecIndex] = Road;
			for (const CSRoad::FComposition* Composition : { Graph.Roads[Road].EdgeComposition, Graph.Roads[Road].StartComposition, Graph.Roads[Road].EndComposition }) if (Composition) Seen.Add(Composition);
		}
		// Every tile's instances as a build lists them (markings on: with the receivers round its roads' nodes), and all of them.
		struct FTile
		{
			FIntPoint Key;
			TArray<CSRoad::FGpuInstanceRef> Drawn;
			TArray<CSRoad::FGpuInstanceRef> Context;
		};
		TArray<FTile> TileList;
		TArray<CSRoad::FGpuInstanceRef> All;
		TSet<int32> Listed;
		TSet<FIntPoint> Keys;
		Tiles.AllTiles(Keys);
		for (const FIntPoint& Key : Keys)
		{
			TArray<int32> Roads;
			if (const TArray<int32>* Specs = Tiles.InTile(Key)) for (const int32 Spec : *Specs) if (RoadOfSpec.IsValidIndex(Spec) && RoadOfSpec[Spec] != INDEX_NONE) Roads.Add(RoadOfSpec[Spec]);
			if (Roads.Num() == 0) continue;
			Roads.Sort();
			FTile& Tile = TileList.AddDefaulted_GetRef();
			Tile.Key = Key;
			CSRoad::TileInstances(Graph, RoadOfEntity, Roads, Tile.Drawn, &Tile.Context);
			for (const TArray<CSRoad::FGpuInstanceRef>* List : { &Tile.Drawn, &Tile.Context })
			{
				for (const CSRoad::FGpuInstanceRef& Ref : *List)
				{
					bool bListed = false;
					Listed.Add(Ref.Slot(), &bListed);
					if (!bListed) All.Add(Ref);
				}
			}
		}
		TestTrue(Case + TEXT(": several tiles"), TileList.Num() >= 4);
		// The round's count, drawn from the pool.
		CSRoad::FGpuRoadMeshInput Counted;
		if (!Counted.BuildResident(Graph, Lib.Assets, All, {}, Cache, Error) || !CSRoad::RunRefineCountsBlocking(Geometry, Counted, Error))
		{
			AddError(FString::Printf(TEXT("%s: the count drawn from the pool: %s"), *Case, *Error));
			return;
		}
		TestEqual(Case + TEXT(": the count's composition data stays on the GPU (no vertices, indices, materials or base triangles of its own)"),
			Counted.Vertices.Num() + Counted.Indices.Num() + Counted.TriangleMaterials.Num() + Counted.RefineTriangles.Num(), 0);
		int32 Compared = 0;
		int32 Renumbered = 0;
		int32 Refined = 0;
		for (const FTile& Tile : TileList)
		{
			const FString Label = FString::Printf(TEXT("%s, tile (%d, %d)"), *Case, Tile.Key.X, Tile.Key.Y);
			CSRoad::FGpuRoadMeshInput Old;
			CSRoad::FGpuRoadMeshInput New;
			if (!Old.BuildSubset(Graph, Lib.Assets, Tile.Drawn, Tile.Context, Error) || !CSRoad::RunRefineCountsBlocking(Geometry, Old, Error))
			{
				AddError(FString::Printf(TEXT("%s: BuildSubset counted on its own: %s"), *Label, *Error));
				continue;
			}
			if (!New.BuildResident(Graph, Lib.Assets, Tile.Drawn, Tile.Context, Cache, Error) || !New.ApplyRefinementFrom(Counted, Error))
			{
				AddError(FString::Printf(TEXT("%s: drawn from the pool: %s"), *Label, *Error));
				continue;
			}
			TestTrue(Label + TEXT(": drawn from the pool, and from the round's count"), New.IsResident() && (New.RefineInstances.Num() == 0 || New.Refinement == Counted.Refinement));
			TestEqual(Label + TEXT(": no composition data of its own"), New.Vertices.Num() + New.Indices.Num() + New.TriangleMaterials.Num() + New.RefineTriangles.Num(), 0);
			TestEqual(Label + TEXT(": layout entries that differ from BuildSubset's"), CSRoadSubsetTests_LayoutDifferences(*this, Label, New, Old), 0);
			TArray<uint32> NewStreams[6];
			TArray<uint32> OldStreams[6];
			if (!CSRoadSubsetTests_Draw(Geometry, New, NewStreams, Error) || !CSRoadSubsetTests_Draw(Geometry, Old, OldStreams, Error))
			{
				AddError(FString::Printf(TEXT("%s: drawn: %s"), *Label, *Error));
				continue;
			}
			TestEqual(Label + TEXT(": stream words that differ from BuildSubset's (positions, tangents, uvs, colours, indices, material ids)"), CSRoadSubsetTests_StreamDifferences(*this, Label, NewStreams, OldStreams), 0);
			Compared++;
			Renumbered += New.MaterialSlots != Counted.MaterialSlots ? 1 : 0;
			Refined += New.RefineInstances.Num() > 0 ? 1 : 0;
		}
		TestEqual(Case + TEXT(": tiles compared"), Compared, TileList.Num());
		TestEqual(Case + TEXT(": compositions in the pool, each the graphs drew, once"), Cache.NumResident(), Seen.Num());
		AddInfo(FString::Printf(TEXT("%s: %d tiles compared (%d with refined node meshes, %d numbering their material slots unlike the count); the pool holds %d compositions, %u vertices, %u indices, %u base triangles"),
			*Case, Compared, Refined, Renumbered, Cache.NumResident(), Cache.ResidentSizes().X, Cache.ResidentSizes().Y, Cache.ResidentSizes().Z));
	};

	Compare(TEXT("placed"));
	Medium->Spline->SetLocationAtSplinePoint(1, FVector(-5000.0 + 300.0, 12000.0, 0.0), ESplineCoordinateSpace::Local);
	Compare(TEXT("point moved"));
	CSRoadSubsetTests_Road(World, Network, { FVector(-15000.0, -11000.0, 0.0), FVector(14000.0, 10000.0, 0.0) }, TEXT("Small Road"));
	Compare(TEXT("road added"));
	Gravel->Destroy();
	Compare(TEXT("road removed"));
	// Nothing changed: every composition is there already, nothing more goes up.
	const int32 Before = Cache.NumResident();
	const FUintVector3 SizesBefore = Cache.ResidentSizes();
	Compare(TEXT("unchanged"));
	TestEqual(TEXT("unchanged: compositions taken up"), Cache.NumResident() - Before, 0);
	TestTrue(TEXT("unchanged: nothing more uploaded"), Cache.ResidentSizes() == SizesBefore);
	return true;
}

// CityEditGpu wave 5 S (CSRoadTiles.h): no road tile component is destroyed or made anew while a road is dragged.
//  - The rule: the cells' edges are taken half a metre below where they lie, so a road along an edge stays on its positive side however its
//    curve wobbles (a micrometre either side of the edge, 40 cm short of it), and 60 cm short of it is on the other side.
//  - L_RoadTierMini's case, made small: alleys along y = 0 and 80 m in 64 m tiles, the one at y = 0 on the tiles' edge, and the tiles
//    (0, 0) and (2, 0) holding nothing but its parts; a main road crossing both, its north end dragged 25 cm at a time for 30 steps, as
//    the 11-20 measurement dragged C Crossing. Every step: the same components, the same tile count, and those two tiles still hold roads.
//  - A road whose middle crosses a tile border, dragged back and forth over it six times: after the first crossing (which needs the new
//    tile's component) no component goes and none is made, the tile it left kept empty; once edits settle, the empty one goes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesBorderDragTest, "PCGPlugins.CSRoadNet.Tiles.BorderDrag",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesBorderDragTest::RunTest(const FString& Parameters)
{
	// The rule, on roads 20 m long whose middles lie at or by the world edges y = 0, y = 64 m and x = 0 of 64 m cells (a network at the world's
	// origin: the tiles are the world's, and the network's z is the world's -y).
	{
		using namespace CSRoad;
		struct FCase
		{
			float X;
			float Z;
			FIntPoint Tile;
		};
		const FCase Cases[] = {
			{ 30.0f, 0.0f, FIntPoint(0, 0) }, { 30.0f, 1e-6f, FIntPoint(0, 0) }, { 30.0f, -1e-6f, FIntPoint(0, 0) }, { 30.0f, 0.4f, FIntPoint(0, 0) },
			{ 30.0f, 0.6f, FIntPoint(0, -1) }, { 30.0f, -63.6f, FIntPoint(0, 1) }, { 30.0f, -63.4f, FIntPoint(0, 0) }, { -0.4f, -30.0f, FIntPoint(0, 0) },
			{ -0.6f, -30.0f, FIntPoint(-1, 0) },
		};
		TArray<FRoadSpec> Specs;
		for (const FCase& Case : Cases)
		{
			FRoadSpec& Spec = Specs.AddDefaulted_GetRef();
			Spec.Prefab = TEXT("Small Road");
			const float3 A(Case.X - 10.0f, 0.0f, Case.Z);
			const float3 D(Case.X + 10.0f, 0.0f, Case.Z);
			Spec.Curve = Bezier4x3(A, math::lerp(A, D, 1.0f / 3.0f), math::lerp(A, D, 2.0f / 3.0f), D);
		}
		FTileNetwork Rule;
		Rule.Build(Specs, TArray<FSavedNode>(), FTileFrame(FTransform::Identity, 6400.0));
		for (int32 I = 0; I < int32(UE_ARRAY_COUNT(Cases)); I++)
		{
			const FIntPoint Tile = Rule.Roads.IsValidIndex(I) ? Rule.Roads[I].Tile : FIntPoint(MAX_int32, MAX_int32);
			TestTrue(FString::Printf(TEXT("the rule: a road whose middle is at x %.6f m, z %.6f m is in tile (%d, %d), should be in (%d, %d)"), Cases[I].X, Cases[I].Z, Tile.X, Tile.Y,
				Cases[I].Tile.X, Cases[I].Tile.Y), Tile == Cases[I].Tile);
		}
	}

	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	// At the origin, unturned: the network's plane is the world's, its tiles' edges on the alleys as drawn.
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector::ZeroVector, FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->MinFreeVideoMemory = 0;
	Network->SetShowTraffic(false);
	for (const double Y : { 0.0, 8000.0 }) CSRoadSubsetTests_Road(World, Network, { FVector(-4000.0, Y, 0.0), FVector(16000.0, Y, 0.0) }, TEXT("Alley"), true);
	for (const double X : { 0.0, 8000.0, 16000.0 }) CSRoadSubsetTests_Road(World, Network, { FVector(X, 0.0, 0.0), FVector(X, 8000.0, 0.0) }, TEXT("Small Road"), true);
	CSRoadSubsetTests_Road(World, Network, { FVector(-4000.0, -4000.0, 0.0), FVector(-4000.0, 0.0, 0.0), FVector(-4000.0, 8000.0, 0.0), FVector(-4000.0, 12000.0, 0.0) }, TEXT("Medium Road"));
	ACSRoadSplineActor* Crossing = CSRoadSubsetTests_Road(World, Network, { FVector(12000.0, -4000.0, 0.0), FVector(12000.0, 12000.0, 0.0) }, TEXT("Medium Road"));
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const int32 Tiles = Network->NumTiles;
	TestTrue(TEXT("built: several tiles"), Tiles >= 6);
	// The tiles the alley on the edge holds alone, as the network's tiles take it now.
	auto HoldRoads = [&](const FIntPoint& Key)
	{
		const CSRoad::FSavedNetwork* Built = Network->RoadsForTest();
		if (!Built) return false;
		CSRoad::FTileNetwork Index;
		Index.Build(Built->Roads, Built->Nodes, CSRoad::FTileFrame(Network->GetActorTransform(), CSCity::GridTileCm(double(Network->TileSize) * 100.0)));
		return Index.InTile(Key) != nullptr;
	};
	const FIntPoint EdgeTiles[2] = { FIntPoint(0, 0), FIntPoint(2, 0) };
	for (const FIntPoint& Key : EdgeTiles) TestTrue(FString::Printf(TEXT("built: tile (%d, %d) holds the edge alley's parts"), Key.X, Key.Y), HoldRoads(Key));

	TMap<FString, UCSMeshRenderComponent*> Before = CSRoadSubsetTests_TileComponents(Network);
	int32 Churned = 0;
	for (int32 Step = 1; Step <= 30; Step++)
	{
		Crossing->Spline->SetLocationAtSplinePoint(1, FVector(12000.0 - 25.0 * Step, 12000.0, 0.0), ESplineCoordinateSpace::Local);
		CSRoadTest::TickBuild(Network);
		const TMap<FString, UCSMeshRenderComponent*> After = CSRoadSubsetTests_TileComponents(Network);
		int32 Gone = 0;
		int32 Made = 0;
		const FString Churn = CSRoadSubsetTests_Churn(Before, After, Gone, Made);
		if (Gone + Made > 0 && Churned++ < 3) AddError(FString::Printf(TEXT("edge alley, the crossing dragged %.2f m: tile components destroyed or made:%s"), 0.25 * Step, *Churn));
		if (Network->NumTiles != Tiles && Churned++ < 3) AddError(FString::Printf(TEXT("edge alley, the crossing dragged %.2f m: %d tiles, %d before the drag"), 0.25 * Step, Network->NumTiles, Tiles));
		for (const FIntPoint& Key : EdgeTiles) if (!HoldRoads(Key) && Churned++ < 3) AddError(FString::Printf(TEXT("edge alley, the crossing dragged %.2f m: tile (%d, %d) lost the edge alley's parts"), 0.25 * Step, Key.X, Key.Y));
		TestEqual(FString::Printf(TEXT("edge alley, dragged %.2f m: error"), 0.25 * Step), Network->LastError, FString());
	}
	TestEqual(TEXT("edge alley: steps that destroyed or made tile components, changed the tile count or emptied an edge tile"), Churned, 0);

	// A road on its own, its middle dragged over the edge x = 64 m and back: (40, 300) to (100, 300) puts it at x = 70 m, to (80, 300) at 60 m.
	ACSRoadSplineActor* Lone = CSRoadSubsetTests_Road(World, Network, { FVector(4000.0, 30000.0, 0.0), FVector(8000.0, 30000.0, 0.0) }, TEXT("Small Road"));
	CSRoadTest::TickBuild(Network);
	TestEqual(TEXT("lone road added: error"), Network->LastError, FString());
	const int32 WithLone = Network->NumTiles;
	TMap<FString, UCSMeshRenderComponent*> Crossed = CSRoadSubsetTests_TileComponents(Network);
	for (int32 Step = 1; Step <= 6; Step++)
	{
		Lone->Spline->SetLocationAtSplinePoint(1, FVector(Step % 2 ? 10000.0 : 8000.0, 30000.0, 0.0), ESplineCoordinateSpace::Local);
		CSRoadTest::TickBuild(Network);
		TestEqual(FString::Printf(TEXT("lone road, step %d: error"), Step), Network->LastError, FString());
		TestEqual(FString::Printf(TEXT("lone road, step %d: tiles that draw"), Step), Network->NumTiles, WithLone);
		const TMap<FString, UCSMeshRenderComponent*> Now = CSRoadSubsetTests_TileComponents(Network);
		int32 Gone = 0;
		int32 Made = 0;
		const FString Churn = CSRoadSubsetTests_Churn(Crossed, Now, Gone, Made);
		if (Step == 1)
		{
			// The first crossing: the new tile's component made, none destroyed (the tile it left kept, empty).
			TestEqual(FString::Printf(TEXT("lone road, first crossing (middle at x 70 m): tile components destroyed:%s"), *Churn), Gone, 0);
			TestEqual(FString::Printf(TEXT("lone road, first crossing (middle at x 70 m): tile components made (the tile it crossed into):%s"), *Churn), Made, 1);
			Crossed = Now;
			continue;
		}
		TestEqual(FString::Printf(TEXT("lone road, step %d (middle at x %d m): tile components destroyed or made since the first crossing:%s"), Step, Step % 2 ? 70 : 60, *Churn), Gone + Made, 0);
	}
	const int32 Kept = Crossed.Num();
	// Edits settled (no build for longer than CSRoad::EditsSettleSeconds): the tile left empty goes with its component.
	FPlatformProcess::Sleep(0.35f);
	Network->Tick(0.0f);
	const TMap<FString, UCSMeshRenderComponent*> Settled = CSRoadSubsetTests_TileComponents(Network);
	TestEqual(TEXT("lone road, settled: the tile left empty went, its component with it"), Settled.Num(), Kept - 1);
	int32 Empty = 0;
	for (const TPair<FString, UCSMeshRenderComponent*>& Pair : Settled) Empty += Pair.Value->GetGpuMesh() ? 0 : 1;
	TestEqual(TEXT("lone road, settled: tile components that draw nothing"), Empty, 0);
	return true;
}

#endif
