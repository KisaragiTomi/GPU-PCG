#include "CSRoadTiles.h"

#include "CSRoadSplineNetwork.h"
#include "CSTiledMeshSet.h"
#include "Hash/xxhash.h"

namespace CSRoad
{
namespace
{
// CityEditGpu wave 5 S: how far below a cell's edge a road's middle still belongs to the cell above it (cm; CSRoadTiles.h).
constexpr double CSRoadTiles_EdgeMargin = 50.0;

struct FCSRoadTiles_Hash
{
	FXxHash64Builder Builder;

	template<typename T>
	void Add(const T& Value) { Builder.Update(&Value, sizeof(T)); }
	void Add(const FString& Text)
	{
		Add(Text.Len());
		Builder.Update(*Text, Text.Len() * sizeof(TCHAR));
	}
	uint64 Get() const { return Builder.Finalize().Hash; }
};

// What a saved node asks for.
void CSRoadTiles_AddNode(FCSRoadTiles_Hash& Hash, const FSavedNode& Node)
{
	Hash.Add(Node.Prefab);
	Hash.Add(Node.Position);
	Hash.Add(Node.Rotation);
	Hash.Add(Node.bHasElevation);
	if (Node.bHasElevation) Hash.Add(Node.Elevation);
	Hash.Add(Node.Upgrade);
	Hash.Add(Node.bOutside);
}

// A node by position: a saved node's as it is; a spec's end without one as FGraph::PositionNode
// merges them, to the centimetre.
uint64 CSRoadTiles_NodeKey(const FSavedNode* Saved, float3 End)
{
	FCSRoadTiles_Hash Hash;
	Hash.Add(Saved != nullptr);
	if (Saved) Hash.Add(Saved->Position);
	else Hash.Add(FIntVector(RoundToInt(End.x * 100.0f), RoundToInt(End.y * 100.0f), RoundToInt(End.z * 100.0f)));
	return Hash.Get();
}

FTileRoad CSRoadTiles_Road(const FRoadSpec& Spec, const TArray<FSavedNode>& Nodes, const FTileFrame& Frame)
{
	FTileRoad Out;
	const bool bSaved = Spec.bHasSource && Nodes.IsValidIndex(Spec.SourceStart) && Nodes.IsValidIndex(Spec.SourceEnd);
	const FSavedNode* Start = bSaved ? &Nodes[Spec.SourceStart] : nullptr;
	const FSavedNode* End = bSaved ? &Nodes[Spec.SourceEnd] : nullptr;
	FCSRoadTiles_Hash Asked;
	Asked.Add(Spec.Prefab);
	Asked.Add(Spec.Curve);
	Asked.Add(Spec.Upgrade);
	Asked.Add(Spec.bHasSource);
	Asked.Add(Spec.bHasElevation);
	if (Spec.bHasElevation) Asked.Add(Spec.Elevation);
	for (const FSavedNode* Node : { Start, End }) if (Node) CSRoadTiles_AddNode(Asked, *Node);
	Out.Key = Asked.Get();
	// The cell its middle lies in, the cells' edges taken EdgeMargin below where they lie (CityEditGpu wave 5 S, CSRoadTiles.h): a road drawn
	// along an edge stays in the cell on its positive side however an edit's conversion wobbles its curve, up to that.
	const float3 Middle = MathUtils::Position(Spec.Curve, 0.5f);
	Out.Tile = Frame.TileOf(FVector(Middle.x, Middle.y, Middle.z), CSRoadTiles_EdgeMargin);
	Out.StartNode = CSRoadTiles_NodeKey(Start, Spec.Curve.a);
	Out.EndNode = CSRoadTiles_NodeKey(End, Spec.Curve.d);
	Out.SavedStart = bSaved ? Spec.SourceStart : INDEX_NONE;
	Out.SavedEnd = bSaved ? Spec.SourceEnd : INDEX_NONE;
	return Out;
}
}

FIntPoint FTileFrame::TileOf(const FVector& UnityMetres, double EdgeCm) const
{
	// Unity x, y up, z: the network's x, its -y, its z, in metres (as the network's other ways into the world).
	const FVector World = NetworkToWorld.TransformPosition(FVector(UnityMetres.X * 100.0, -UnityMetres.Z * 100.0, UnityMetres.Y * 100.0));
	const double Cm = FMath::Max(TileCm, 1.0);
	return FIntPoint(FMath::FloorToInt32((World.X + EdgeCm) / Cm), FMath::FloorToInt32((World.Y + EdgeCm) / Cm));
}

void FTileNetwork::Build(const TArray<FRoadSpec>& Specs, const TArray<FSavedNode>& Nodes, const FTileFrame& InFrame)
{
	Roads.Reset();
	AtNode.Reset();
	AtSavedNode.Reset();
	AtTile.Reset();
	ByKey.Reset();
	ChangedRoads.Reset();
	PreviousRoads.Reset();
	bIncremental = false;
	bRepeatedKeys = false;
	Frame = InFrame;
	KeysBuilt = Specs.Num();
	Roads.SetNum(Specs.Num());
	TMap<uint64, int32> Repeats;
	for (int32 Index = 0; Index < Specs.Num(); Index++)
	{
		FTileRoad& Out = Roads[Index];
		Out = CSRoadTiles_Road(Specs[Index], Nodes, Frame);
		// The same road twice (drawn on top of itself) still needs two keys.
		int32& Seen = Repeats.FindOrAdd(Out.Key);
		if (Seen++ > 0)
		{
			bRepeatedKeys = true;
			FCSRoadTiles_Hash Repeat;
			Repeat.Add(Out.Key);
			Repeat.Add(Seen);
			Out.Key = Repeat.Get();
		}
		this->Index(Index);
	}
}

void FTileNetwork::Index(int32 Road)
{
	const FTileRoad& Here = Roads[Road];
	ByKey.Add(Here.Key, Road);
	AtTile.FindOrAdd(Here.Tile).Add(Road);
	AtNode.FindOrAdd(Here.StartNode).Add(Road);
	if (Here.EndNode != Here.StartNode) AtNode.FindOrAdd(Here.EndNode).Add(Road);
	if (Here.SavedStart != INDEX_NONE) AtSavedNode.FindOrAdd(Here.SavedStart).Add(Road);
	if (Here.SavedEnd != INDEX_NONE && Here.SavedEnd != Here.SavedStart) AtSavedNode.FindOrAdd(Here.SavedEnd).Add(Road);
}

void FTileNetwork::Unindex(int32 Road)
{
	const FTileRoad& Here = Roads[Road];
	auto Remove = [Road](auto& Map, const auto& Key)
	{
		if (TArray<int32>* At = Map.Find(Key))
		{
			At->RemoveSingleSwap(Road, EAllowShrinking::No);
			if (At->IsEmpty()) Map.Remove(Key);
		}
	};
	ByKey.Remove(Here.Key);
	Remove(AtTile, Here.Tile);
	Remove(AtNode, Here.StartNode);
	if (Here.EndNode != Here.StartNode) Remove(AtNode, Here.EndNode);
	if (Here.SavedStart != INDEX_NONE) Remove(AtSavedNode, Here.SavedStart);
	if (Here.SavedEnd != INDEX_NONE && Here.SavedEnd != Here.SavedStart) Remove(AtSavedNode, Here.SavedEnd);
}

bool FTileNetwork::Patch(const TArray<FRoadSpec>& Specs, const TArray<FSavedNode>& Nodes, const FTileFrame& InFrame, const FSplineNetworkDiff& Diff)
{
	if (!Diff.bValid || !Diff.bStableSlots || Roads.Num() != Specs.Num() || !(Frame == InFrame) || bRepeatedKeys) return false;
	TSet<int32> Changed;
	for (const int32 Road : Diff.AddedRoads) Changed.Add(Road);
	for (const int32 Road : Diff.RemovedRoads) Changed.Add(Road);
	// A node's metadata is part of every incident road's key, even if no curve changed.
	for (const TArray<int32>* List : { &Diff.AddedNodes, &Diff.RemovedNodes }) for (const int32 Node : *List) if (const TArray<int32>* At = AtSavedNode.Find(Node)) for (const int32 Road : *At) Changed.Add(Road);
	TArray<int32> Order = Changed.Array();
	Order.Sort();
	TArray<FTileRoad> Made;
	TSet<uint64> NewKeys;
	for (const int32 Road : Order)
	{
		if (!Specs.IsValidIndex(Road)) return false;
		FTileRoad Next = CSRoadTiles_Road(Specs[Road], Nodes, Frame);
		const int32* Existing = ByKey.Find(Next.Key);
		// Repeated content needs the full occurrence numbering. Check before mutating the index.
		if (NewKeys.Contains(Next.Key) || (Existing && !Changed.Contains(*Existing))) return false;
		NewKeys.Add(Next.Key);
		Made.Add(Next);
	}
	ChangedRoads = MoveTemp(Order);
	PreviousRoads.Reset(ChangedRoads.Num());
	for (const int32 Road : ChangedRoads)
	{
		PreviousRoads.Add(Roads[Road]);
		Unindex(Road);
	}
	for (int32 I = 0; I < ChangedRoads.Num(); I++)
	{
		Roads[ChangedRoads[I]] = Made[I];
		Index(ChangedRoads[I]);
	}
	KeysBuilt = ChangedRoads.Num();
	bIncremental = true;
	return true;
}

TArray<int32> FTileNetwork::InTiles(const TSet<FIntPoint>& Tiles) const
{
	TArray<int32> Out;
	for (const FIntPoint& Tile : Tiles) if (const TArray<int32>* Found = AtTile.Find(Tile)) Out.Append(*Found);
	Out.Sort();
	return Out;
}

void FTileNetwork::AllTiles(TSet<FIntPoint>& Out) const
{
	for (const auto& Pair : AtTile) Out.Add(Pair.Key);
}

TArray<int32> FTileNetwork::Around(const TArray<int32>& From, const TSet<uint64>& Nodes, int32 Rings) const
{
	TSet<int32> Taken;
	TArray<int32> Frontier;
	for (const int32 Road : From)
	{
		if (Taken.Contains(Road)) continue;
		Taken.Add(Road);
		Frontier.Add(Road);
	}
	for (int32 Ring = 0; Ring < Rings; Ring++)
	{
		TArray<int32> Next;
		auto Take = [&Taken, &Next](const TArray<int32>* Others)
		{
			if (!Others) return;
			for (const int32 Other : *Others)
			{
				if (Taken.Contains(Other)) continue;
				Taken.Add(Other);
				Next.Add(Other);
			}
		};
		for (const int32 Road : Frontier)
		{
			const FTileRoad& Here = Roads[Road];
			Take(AtNode.Find(Here.StartNode));
			Take(AtNode.Find(Here.EndNode));
		}
		// The roads at the given nodes are one ring from them.
		if (Ring == 0)
		{
			for (const uint64 Node : Nodes) Take(AtNode.Find(Node));
		}
		Frontier = MoveTemp(Next);
	}
	TArray<int32> Out = Taken.Array();
	Out.Sort();
	return Out;
}

void FTileState::Prepare(const TSharedPtr<const FSavedNetwork>& Snapshot, const FSplineNetworkDiff* Diff, const FTileFrame& Frame, FTileNetwork& Out)
{
	Out = MoveTemp(Indexed);
	const TSharedPtr<const FSavedNetwork> Before = IndexedSnapshot.Pin();
	FSplineNetworkDiff Unchanged;
	Unchanged.bValid = true;
	Unchanged.bStableSlots = true;
	const bool bSame = Before && Before == Snapshot;
	const bool bDelta = Before && Diff && Diff->bValid && Diff->bStableSlots && Diff->BaseSnapshot.Pin() == Before;
	if ((!bSame && !bDelta) || !Out.Patch(Snapshot->Roads, Snapshot->Nodes, Frame, bSame ? Unchanged : *Diff)) Out.Build(Snapshot->Roads, Snapshot->Nodes, Frame);
	IndexedSnapshot.Reset();
}

void FTileState::KeepNetwork(FTileNetwork&& Network, const TSharedPtr<const FSavedNetwork>& Snapshot)
{
	Indexed = MoveTemp(Network);
	IndexedSnapshot = Snapshot;
}

TArray<int32> FTileState::Affected(const FTileNetwork& Network) const
{
	TArray<int32> Changed;
	auto Came = [&](int32 Road) { if (!Last.Contains(Network.Roads[Road].Key)) Changed.Add(Road); };
	if (Network.bIncremental) for (const int32 Road : Network.ChangedRoads) Came(Road);
	else for (int32 Road = 0; Road < Network.Roads.Num(); Road++) Came(Road);
	// A road that went is gone from the network: the roads at its nodes are the ones a ring from it.
	TSet<uint64> Nodes;
	auto Gone = [&](const FTileRoad& Road)
	{
		if (Network.ContainsKey(Road.Key)) return;
		Nodes.Add(Road.StartNode);
		Nodes.Add(Road.EndNode);
	};
	if (Network.bIncremental) for (const FTileRoad& Road : Network.PreviousRoads) Gone(Road);
	else for (const auto& Pair : Last) Gone(Pair.Value);
	return Network.Around(Changed, Nodes, 2);
}

TSet<FIntPoint> FTileState::TilesGone(const FTileNetwork& Network) const
{
	TSet<FIntPoint> Out;
	auto Gone = [&](const FTileRoad& Road) { if (!Network.ContainsKey(Road.Key)) Out.Add(Road.Tile); };
	if (Network.bIncremental) for (const FTileRoad& Road : Network.PreviousRoads) Gone(Road);
	else for (const auto& Pair : Last) Gone(Pair.Value);
	return Out;
}

TArray<FIntPoint> FTileState::Candidates(const FTileNetwork& Network, const TArray<int32>& Affected) const
{
	TSet<FIntPoint> Reach = TilesGone(Network);
	for (const int32 Road : Network.Around(Affected, {}, 1)) Reach.Add(Network.Roads[Road].Tile);
	TArray<FIntPoint> Out = Reach.Array();
	Out.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	return Out;
}

TMap<FIntPoint, TArray<int32>> FTileState::Dirty(const FTileNetwork& Network, const TSet<FIntPoint>& Changed, bool bEverything, const TArray<FIntPoint>& Existing,
	int32& OutEdited, int32& OutFresh, const FVector2D* Focus) const
{
	// What the GPU found changed (a road at a node of their roads came out different, appeared or went away: CityEditGpu B1), and the
	// tiles of the roads that went, which have one less to draw. The roads that are not affected come out as before.
	TSet<FIntPoint> Fresh = Changed;
	auto Gone = [&](const FTileRoad& Road) { if (!Network.ContainsKey(Road.Key)) Fresh.Add(Road.Tile); };
	if (Network.bIncremental) for (const FTileRoad& Road : Network.PreviousRoads) Gone(Road);
	else for (const auto& Pair : Last) Gone(Pair.Value);
	if (bEverything)
	{
		Fresh.Append(Existing);
		Network.AllTiles(Fresh);
	}

	// Every road of a tile to rebuild is drawn again. What this edit changed goes before what earlier
	// edits left, and those before the rest of the backlog, so a drag keeps up however much is pending;
	// within each, the tiles nearest the camera come first.
	auto Rank = [this, &Fresh, bEverything](const FIntPoint& Tile) { return Fresh.Contains(Tile) ? 0 : !bEverything && Edited.Contains(Tile) ? 1 : 2; };
	TMap<FIntPoint, TArray<int32>> Out;
	for (const FIntPoint& Tile : Fresh) Out.Add(Tile);
	for (const FIntPoint& Tile : Pending) Out.Add(Tile);
	Out.KeySort([&Rank, Focus](const FIntPoint& A, const FIntPoint& B)
	{
		const int32 RankA = Rank(A);
		const int32 RankB = Rank(B);
		if (RankA != RankB) return RankA < RankB;
		return FCSTileGrid::Before(A, B, Focus);
	});
	OutFresh = bEverything ? 0 : Fresh.Num();
	OutEdited = 0;
	if (!bEverything) for (const TPair<FIntPoint, TArray<int32>>& Pair : Out) OutEdited += Rank(Pair.Key) < 2 ? 1 : 0;
	for (auto& Pair : Out) if (const TArray<int32>* Drawn = Network.InTile(Pair.Key))
	{
		Pair.Value = *Drawn;
		Pair.Value.Sort();
	}
	return Out;
}

void FTileState::Commit(const FTileNetwork& Network, uint64 Signature, const TMap<FIntPoint, TArray<int32>>& Dirty, int32 NumEdited, const TArray<FIntPoint>& Written)
{
	if (Network.bIncremental)
	{
		// All the old keys out before the new ones go in: changed slots may exchange their content keys.
		for (const FTileRoad& Road : Network.PreviousRoads) Last.Remove(Road.Key);
		for (const int32 Road : Network.ChangedRoads) Last.Add(Network.Roads[Road].Key, Network.Roads[Road]);
	}
	else
	{
		Last.Reset();
		Last.Reserve(Network.Roads.Num());
		for (const FTileRoad& Road : Network.Roads) Last.Add(Road.Key, Road);
	}
	// The tiles not written keep whatever they drew before: rebuilt by a later batch even though the
	// roads they hold now compare equal (the GPU's table holds their fingerprints as now).
	Pending.Reset();
	Edited.Reset();
	int32 Index = 0;
	for (const TPair<FIntPoint, TArray<int32>>& Pair : Dirty)
	{
		Pending.Add(Pair.Key);
		if (Index++ < NumEdited) Edited.Add(Pair.Key);
	}
	for (const FIntPoint& Tile : Written)
	{
		Pending.Remove(Tile);
		Edited.Remove(Tile);
	}
	LastSignature = Signature;
	bValid = true;
}

void FTileState::Reset()
{
	Indexed = FTileNetwork();
	IndexedSnapshot.Reset();
	Last.Reset();
	Pending.Reset();
	Edited.Reset();
	LastSignature = 0;
	bValid = false;
	ForgetFingerprints();
	LastScanned = 0;
	LastFound.Reset();
	LastRoundTrips = 0;
	LastWaitTicks = 0;
	Parked.Reset();
}

void FTileState::ForgetFingerprints()
{
	// Every slot let go: a tile given one again is fresh, whatever the GPU's table still holds there.
	Fingerprints.Reset();
	Unstored.Reset();
}

void TileInstances(const FGraph& Graph, const TArray<int32>& RoadOfEntity, const TArray<int32>& Roads, TArray<FGpuInstanceRef>& OutDrawn, TArray<FGpuInstanceRef>* OutContext)
{
	OutDrawn.Reset(Roads.Num() * 3);
	TBitArray<> InTile(false, Graph.Roads.Num());
	for (const int32 Road : Roads)
	{
		InTile[Road] = true;
		for (int32 Kind = 0; Kind < 3; Kind++) OutDrawn.Add({ Road, Kind });
	}
	if (!OutContext) return;
	OutContext->Reset();
	// RoadRenderer fills a node's projection from every road there: the edge's triangles near the
	// node and the node instance's.
	TSet<int32> Slots;
	for (const int32 Road : Roads)
	{
		const Edge& RoadEdge = Graph.EdgeData[Graph.Roads[Road].Entity];
		for (const int32 Node : { RoadEdge.m_Start, RoadEdge.m_End })
		{
			for (const int32 Other : Graph.ConnectedEdges[Node])
			{
				const int32 OtherRoad = RoadOfEntity.IsValidIndex(Other) ? RoadOfEntity[Other] : INDEX_NONE;
				if (OtherRoad == INDEX_NONE || InTile[OtherRoad]) continue;
				const Edge& OtherEdge = Graph.EdgeData[Other];
				Slots.Add(OtherRoad * 3);
				if (OtherEdge.m_Start == Node) Slots.Add(OtherRoad * 3 + 1);
				if (OtherEdge.m_End == Node) Slots.Add(OtherRoad * 3 + 2);
			}
		}
	}
	TArray<int32> Sorted = Slots.Array();
	Sorted.Sort();
	OutContext->Reserve(Sorted.Num());
	for (const int32 Slot : Sorted) OutContext->Add({ Slot / 3, Slot % 3 });
}
}
