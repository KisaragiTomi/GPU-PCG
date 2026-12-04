#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSRoadGpuGeometry.h"
#include "CSRoadNetworkFile.h"
#include "CSRoadTestUtils.h"
#include "CSRoadTiles.h"
#include "Misc/Paths.h"

using namespace CSRoad;

// How far a road's compositions and GPU geometry reach through the graph. Palmsland's roads are built
// again from sub-graphs, a sampled road with every road within H rings of it (sharing a node), the
// snapshot's order kept, and compared
// with the whole network built at once (without terrain, an input of each road alone). For each H it
// logs how many sampled roads come out bit for bit the same: the three compositions, the edge
// geometry, both edge-node geometries and the node geometry at both ends. Fails if a road is still off
// at the largest H.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadSubgraphReachTest, "PCGPlugins.CSRoadNet.Subgraph.Reach",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadSubgraphReachTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	const FString Path = CSRoadTest::PalmslandNetwork();
	if (!Lib.bLoaded || !FPaths::FileExists(Path))
	{
		AddWarning(TEXT("Palmsland network missing (skipped)"));
		return true;
	}
	FSavedNetwork Network;
	FString Error;
	if (!Network.Load(Path, &Lib.Assets, false, Error))
	{
		AddError(Error);
		return false;
	}
	const TArray<FRoadSpec>& Specs = Network.Roads;

	struct FBuilt
	{
		FGraph Graph;
		FGpuGeometryResult Geometry;
		// Graph.Roads index per snapshot road (INDEX_NONE: not in this build).
		TArray<int32> RoadOfSpec;
	};
	auto Build = [&](const TArray<int32>& Taken, FBuilt& Out)
	{
		TArray<FRoadSpec> Part;
		for (const int32 Spec : Taken) Part.Add(Specs[Spec]);
		Out.Graph.bLeftHandTraffic = Network.bLeftHandTraffic;
		FGpuGeometryInput Input;
		if (!Out.Graph.Build(Lib.Assets, Part, Network.Nodes, Error) || !Input.Build(Out.Graph, Lib.Assets, nullptr, Error) || !RunGeometryBlocking(Input, Out.Geometry, Error)) return false;
		Out.RoadOfSpec.Init(INDEX_NONE, Specs.Num());
		for (int32 Road = 0; Road < Out.Graph.Roads.Num(); Road++) Out.RoadOfSpec[Taken[Out.Graph.Roads[Road].SpecIndex]] = Road;
		return true;
	};
	auto Bytes = [](const auto& A, const auto& B) { return FMemory::Memcmp(&A, &B, sizeof(A)) == 0; };
	auto Same = [&Bytes](const FBuilt& A, const FBuilt& B, int32 Spec)
	{
		const int32 RoadA = A.RoadOfSpec[Spec];
		const int32 RoadB = B.RoadOfSpec[Spec];
		if (RoadA == INDEX_NONE || RoadB == INDEX_NONE) return false;
		const FRoadInstance& InA = A.Graph.Roads[RoadA];
		const FRoadInstance& InB = B.Graph.Roads[RoadB];
		if (InA.EdgeComposition != InB.EdgeComposition || InA.StartComposition != InB.StartComposition || InA.EndComposition != InB.EndComposition) return false;
		const int32 EntityA = InA.Entity;
		const int32 EntityB = InB.Entity;
		const Edge& EdgeA = A.Graph.EdgeData[EntityA];
		const Edge& EdgeB = B.Graph.EdgeData[EntityB];
		return Bytes(A.Geometry.Edges[EntityA], B.Geometry.Edges[EntityB]) && Bytes(A.Geometry.StartNodes[EntityA], B.Geometry.StartNodes[EntityB])
			&& Bytes(A.Geometry.EndNodes[EntityA], B.Geometry.EndNodes[EntityB]) && Bytes(A.Geometry.Nodes[EdgeA.m_Start], B.Geometry.Nodes[EdgeB.m_Start])
			&& Bytes(A.Geometry.Nodes[EdgeA.m_End], B.Geometry.Nodes[EdgeB.m_End]);
	};

	TArray<int32> Everything;
	for (int32 Spec = 0; Spec < Specs.Num(); Spec++) Everything.Add(Spec);
	FBuilt Whole;
	if (!TestTrue(TEXT("the whole network builds"), Build(Everything, Whole))) return false;

	// Neighbours: roads sharing a node.
	TArray<TArray<int32>> AtNode;
	AtNode.SetNum(Network.Nodes.Num());
	for (int32 Spec = 0; Spec < Specs.Num(); Spec++) for (const int32 Node : { Specs[Spec].SourceStart, Specs[Spec].SourceEnd }) AtNode[Node].Add(Spec);
	auto Within = [&](int32 Seed, int32 Rings)
	{
		TSet<int32> Taken = { Seed };
		TArray<int32> Frontier = { Seed };
		for (int32 Ring = 0; Ring < Rings; Ring++)
		{
			TArray<int32> Next;
			auto Reach = [&](const TArray<int32>& Others)
			{
				for (const int32 Other : Others)
				{
					bool bTaken = false;
					Taken.Add(Other, &bTaken);
					if (!bTaken) Next.Add(Other);
				}
			};
			for (const int32 Spec : Frontier)
			{
				for (const int32 Node : { Specs[Spec].SourceStart, Specs[Spec].SourceEnd }) Reach(AtNode[Node]);
			}
			Frontier = MoveTemp(Next);
		}
		TArray<int32> Out = Taken.Array();
		Out.Sort();
		return Out;
	};

	constexpr int32 MaxRings = 4;
	constexpr int32 Samples = 192;
	TArray<int32> ExactAt;
	ExactAt.Init(0, MaxRings + 1);
	int32 Needed = 0;
	int32 Missed = 0;
	for (int32 Sample = 0; Sample < Samples; Sample++)
	{
		const int32 Seed = int32(int64(Sample) * Specs.Num() / Samples);
		int32 First = INDEX_NONE;
		for (int32 Rings = 1; Rings <= MaxRings; Rings++)
		{
			FBuilt Part;
			if (!TestTrue(FString::Printf(TEXT("road %d, %d rings: builds"), Seed, Rings), Build(Within(Seed, Rings), Part))) return false;
			const bool bSame = Same(Whole, Part, Seed);
			if (bSame) ExactAt[Rings]++;
			if (bSame && First == INDEX_NONE) First = Rings;
			if (!bSame) First = INDEX_NONE;
		}
		if (First == INDEX_NONE) Missed++;
		else Needed = FMath::Max(Needed, First);
	}
	for (int32 Rings = 1; Rings <= MaxRings; Rings++) AddInfo(FString::Printf(TEXT("%d rings: %d of %d sampled roads exact"), Rings, ExactAt[Rings], Samples));
	AddInfo(FString::Printf(TEXT("rings needed (from then on exact): %d; never exact within %d: %d"), Needed, MaxRings, Missed));
	TestEqual(TEXT("sampled roads still off at the largest sub-graph"), Missed, 0);
	return true;
}

// Every road of Palmsland, its terrain included, built again in the sub-graph a tiled rebuild draws a
// 256 m tile from: the tile's roads and two rings more (FTileNetwork::Around). Each comes out as in the
// whole network, bit for bit: its edge geometry, both edge-node geometries and its three compositions,
// what the tiles' fingerprints on the GPU take of it (CityEditGpu B1, CSRoadTileFingerprint.h). A road
// that does not is built again alone with more and more rings.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadSubgraphTilesTest, "PCGPlugins.CSRoadNet.Subgraph.Tiles",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadSubgraphTilesTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	const FString Path = CSRoadTest::PalmslandNetwork();
	if (!Lib.bLoaded || !FPaths::FileExists(Path))
	{
		AddWarning(TEXT("Palmsland network missing (skipped)"));
		return true;
	}
	FSavedNetwork Network;
	FString Error;
	if (!Network.Load(Path, &Lib.Assets, true, Error))
	{
		AddError(Error);
		return false;
	}
	const TArray<FRoadSpec>& Specs = Network.Roads;
	const FSavedTerrain* Terrain = Network.Terrain.IsValid() ? &Network.Terrain : nullptr;
	FTileNetwork Tiles;
	Tiles.Build(Specs, Network.Nodes, FTileFrame(FTransform::Identity, 25600.0));

	// What a snapshot road comes out as.
	struct FOutput
	{
		EdgeGeometry Edge;
		EdgeNodeGeometry Start;
		EdgeNodeGeometry End;
		const FComposition* Compositions[3] = {};
	};
	auto Same = [](const FOutput* A, const FOutput* B)
	{
		if (!A || !B) return false;
		for (int32 Kind = 0; Kind < 3; Kind++) if (A->Compositions[Kind] != B->Compositions[Kind]) return false;
		return FMemory::Memcmp(&A->Edge, &B->Edge, sizeof(A->Edge)) == 0 && FMemory::Memcmp(&A->Start, &B->Start, sizeof(A->Start)) == 0 && FMemory::Memcmp(&A->End, &B->End, sizeof(A->End)) == 0;
	};
	// What the snapshot roads of Only (null: all) that a build of Taken holds come out as there.
	auto Build = [&](const TArray<int32>& Taken, const TArray<int32>* Only, TMap<int32, FOutput>& Out)
	{
		TArray<FRoadSpec> Part;
		for (const int32 Spec : Taken) Part.Add(Specs[Spec]);
		FGraph Graph;
		Graph.bLeftHandTraffic = Network.bLeftHandTraffic;
		FGpuGeometryInput Input;
		FGpuGeometryResult Geometry;
		if (!Graph.Build(Lib.Assets, Part, Network.Nodes, Error) || !Input.Build(Graph, Lib.Assets, Terrain, Error) || !RunGeometryBlocking(Input, Geometry, Error)) return false;
		TSet<int32> Wanted;
		if (Only) Wanted.Append(*Only);
		Out.Reset();
		for (int32 Road = 0; Road < Graph.Roads.Num(); Road++)
		{
			const FRoadInstance& Instance = Graph.Roads[Road];
			const int32 Spec = Taken[Instance.SpecIndex];
			if (Only && !Wanted.Contains(Spec)) continue;
			FOutput& Made = Out.Add(Spec);
			Made.Edge = Geometry.Edges[Instance.Entity];
			Made.Start = Geometry.StartNodes[Instance.Entity];
			Made.End = Geometry.EndNodes[Instance.Entity];
			Made.Compositions[0] = Instance.EdgeComposition;
			Made.Compositions[1] = Instance.StartComposition;
			Made.Compositions[2] = Instance.EndComposition;
		}
		return true;
	};
	TArray<int32> Everything;
	for (int32 Spec = 0; Spec < Specs.Num(); Spec++) Everything.Add(Spec);
	TMap<int32, FOutput> Whole;
	if (!TestTrue(TEXT("the whole network builds"), Build(Everything, nullptr, Whole))) return false;

	TMap<FIntPoint, TArray<int32>> ByTile;
	for (int32 Spec = 0; Spec < Specs.Num(); Spec++) ByTile.FindOrAdd(Tiles.Roads[Spec].Tile).Add(Spec);
	TArray<int32> Off;
	int32 Largest = 0;
	for (const TPair<FIntPoint, TArray<int32>>& Pair : ByTile)
	{
		const TArray<int32> Taken = Tiles.Around(Pair.Value, {}, 2);
		Largest = FMath::Max(Largest, Taken.Num());
		TMap<int32, FOutput> Part;
		if (!TestTrue(FString::Printf(TEXT("tile %d,%d builds"), Pair.Key.X, Pair.Key.Y), Build(Taken, &Pair.Value, Part))) return false;
		for (const int32 Spec : Pair.Value) if (!Same(Part.Find(Spec), Whole.Find(Spec))) Off.Add(Spec);
	}
	AddInfo(FString::Printf(TEXT("%d tiles, sub-graphs of up to %d roads: %d of %d roads off"), ByTile.Num(), Largest, Off.Num(), Specs.Num()));
	for (int32 I = 0; I < FMath::Min(Off.Num(), 12); I++)
	{
		const int32 Spec = Off[I];
		int32 Exact = INDEX_NONE;
		for (int32 Rings = 1; Rings <= 8 && Exact == INDEX_NONE; Rings++)
		{
			TMap<int32, FOutput> Part;
			const TArray<int32> Only = { Spec };
			if (!Build(Tiles.Around({ Spec }, {}, Rings), &Only, Part)) return false;
			if (Same(Part.Find(Spec), Whole.Find(Spec))) Exact = Rings;
		}
		const FRoadSpec& Road = Specs[Spec];
		AddInfo(FString::Printf(TEXT("road %d (tile %d,%d; nodes %d, %d): exact alone from %d rings"), Spec, Tiles.Roads[Spec].Tile.X, Tiles.Roads[Spec].Tile.Y, Road.SourceStart,
			Road.SourceEnd, Exact));
	}
	TestEqual(TEXT("roads off in their tile's sub-graph"), Off.Num(), 0);
	return true;
}

// Source indices can be far apart without making the local graph allocate a full-source map.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadSubgraphSparseSourcesTest, "PCGPlugins.CSRoadNet.Subgraph.SparseSources",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadSubgraphSparseSourcesTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!TestTrue(TEXT("prefab library loaded"), Lib.bLoaded)) return false;
	FSavedNetwork Network;
	FString Error;
	if (!TestTrue(TEXT("network loaded"), Network.Load(CSRoadTest::PalmslandNetwork(), &Lib.Assets, false, Error))) return false;
	TArray<FSavedNode> Nodes;
	TArray<FRoadSpec> Specs;
	TMap<int32, int32> SourceOf;
	for (int32 I = 0; I < 4; I++)
	{
		FRoadSpec Road = Network.Roads[I];
		for (int32* End : { &Road.SourceStart, &Road.SourceEnd })
		{
			int32* Known = SourceOf.Find(*End);
			if (!Known) Known = &SourceOf.Add(*End, Nodes.Add(Network.Nodes[*End]));
			*End = *Known;
		}
		Specs.Add(Road);
	}
	FGraph Compact;
	if (!TestTrue(TEXT("compact graph"), Compact.Build(Lib.Assets, Specs, Nodes, Error))) return false;
	TArray<FSavedNode> SparseNodes;
	SparseNodes.SetNum(100000);
	for (int32 I = 0; I < Nodes.Num(); I++) SparseNodes[7 + I * 10000] = Nodes[I];
	for (FRoadSpec& Road : Specs)
	{
		Road.SourceStart = 7 + Road.SourceStart * 10000;
		Road.SourceEnd = 7 + Road.SourceEnd * 10000;
	}
	FGraph Sparse;
	if (!TestTrue(TEXT("sparse source graph"), Sparse.Build(Lib.Assets, Specs, SparseNodes, Error))) return false;
	TestEqual(TEXT("map contains only referenced saved nodes"), Sparse.NumSavedNodes(), Nodes.Num());
	TestEqual(TEXT("entity count independent of source index gaps"), Sparse.NumEntities(), Compact.NumEntities());
	TestTrue(TEXT("entity membership"), Sparse.Mask == Compact.Mask);
	for (const int32 Node : Sparse.Nodes)
	{
		TestEqual(TEXT("node X"), Sparse.NodeData[Node].m_Position.x, Compact.NodeData[Node].m_Position.x);
		TestEqual(TEXT("node Y"), Sparse.NodeData[Node].m_Position.y, Compact.NodeData[Node].m_Position.y);
		TestEqual(TEXT("node Z"), Sparse.NodeData[Node].m_Position.z, Compact.NodeData[Node].m_Position.z);
		TestTrue(TEXT("node adjacency"), Sparse.ConnectedEdges[Node] == Compact.ConnectedEdges[Node]);
	}
	for (int32 I = 0; I < Sparse.Roads.Num(); I++)
	{
		const int32 Entity = Sparse.Roads[I].Entity;
		TestEqual(TEXT("edge start"), Sparse.EdgeData[Entity].m_Start, Compact.EdgeData[Entity].m_Start);
		TestEqual(TEXT("edge end"), Sparse.EdgeData[Entity].m_End, Compact.EdgeData[Entity].m_End);
		TestTrue(TEXT("edge composition"), Sparse.Roads[I].EdgeComposition == Compact.Roads[I].EdgeComposition);
	}
	return true;
}

#endif
