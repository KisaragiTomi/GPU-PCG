#include "CSRoadDecalInstances.h"

#include "Algo/BinarySearch.h"
#include "Components/SceneComponent.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSMesh.h"
#include "CSRoadGpuDecals.h"
#include "CSRoadGpuMesh.h"
#include "CSRoadGpuShaders.h"
#include "CSRoadNet.h"
#include "Engine/StaticMesh.h"
#include "GameFramework/Actor.h"
#include "Materials/MaterialInterface.h"
#include "MeshDescription.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "StaticMeshAttributes.h"

namespace CSRoad
{
namespace
{
// Rows a new page has at least (strips, fitted grids), and at most unless one run needs more.
constexpr uint32 DecalPool_MinStripRows = 4096;
constexpr uint32 DecalPool_MinFittedRows = 2048;
constexpr uint32 DecalPool_MaxRows = 1u << 18;
constexpr uint32 DecalPool_RowAlign = 256;
}

// A page's buffers: pooled on the render thread by the command that makes the page, read on the game thread after the wait that follows it.
struct FDecalPageBuffers
{
	TRefCountPtr<FRDGPooledBuffer> Rows[DecalVariants];
	TRefCountPtr<FRDGPooledBuffer> CustomData;
	TRefCountPtr<FRDGPooledBuffer> Counter;
};

struct FDecalPool::FGroup
{
	FString Surface;
	int32 Priority = 0;
	bool bFitted = false;
	// As its components draw it.
	TWeakObjectPtr<UMaterialInterface> Material;
	TArray<int32> Pages;
	uint64 Capacity = 0;
};

struct FDecalPool::FPage
{
	int32 Group = INDEX_NONE;
	uint32 Capacity = 0;
	int32 NumVariants = 1;
	uint32 Stride = 0;
	// Free runs of rows (first, count), by first; the live runs' boxes by first row: their union is the components' bounds.
	TArray<FUintVector2> Free;
	TMap<uint32, FBox> Live;
	FBox Bounds = FBox(ForceInit);
	bool bBoundsDirty = false;
	// Runs handed back since the last round (first, count), and this round's pieces (its item, piece).
	TArray<FUintVector2> Hide;
	TArray<FUintVector2> Pieces;
	TSharedPtr<FDecalPageBuffers, ESPMode::ThreadSafe> Buffers;
	TArray<TWeakObjectPtr<UCSGpuInstancedMeshComponent>> Components;
};

namespace
{
// What a round leaves to the render thread: its items (every write's, their receivers, slots and heights moved to where the round has them),
// where each write's receivers and heights come from, and each page's rows to hide and pieces to write.
struct FDecalPool_Round
{
	FGpuDecalInput Decals;
	FDecalPlacement Placement;
	struct FSource
	{
		TSharedPtr<FDecalFitReadback> Write;
		uint32 SlotBase = 0;
		uint32 SegmentBase = 0;
		uint32 HeightBase = 0;
	};
	TArray<FSource> Sources;
	struct FPageWork
	{
		TSharedPtr<FDecalPageBuffers, ESPMode::ThreadSafe> Buffers;
		int32 NumVariants = 1;
		uint32 Stride = 0;
		TArray<uint32> Hide;
		TArray<FUintVector2> Pieces;
	};
	TArray<FPageWork> Pages;
};

// The round's graph: the writes' receivers together (the write's own when there is one), one fit for every item, the heights a write fitted
// itself put over the fit's (no fit when none gathered any), then every page's hidden rows and pieces; the pages' buffers left for drawing.
void DecalPool_Record(FRDGBuilder& GraphBuilder, const FDecalPool_Round& Round)
{
	RDG_EVENT_SCOPE(GraphBuilder, "CSRoadDecalRound");
	const FGpuDecalInput& Decals = Round.Decals;
	FRDGBufferRef Heights = nullptr;
	bool bGathered = false;
	for (const FDecalPool_Round::FSource& Source : Round.Sources) bGathered |= Source.Write && Source.Write->Decals.Gathered.IsValid() && Source.Write->Decals.Segments.Num() > 0;
	// Nothing gathered (a whole build's write, fitted in its own graph): no receivers, no fit, its heights below.
	if (Decals.NumFitHeights > 0 && !bGathered)
	{
		Heights = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(float), Decals.NumFitHeights), TEXT("CSRoad.DecalFitHeights"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Heights), 0x7FC00000u);
	}
	else if (Decals.NumFitHeights > 0)
	{
		FGpuDecalReceivers Receivers;
		const FDecalPool_Round::FSource* Only = Round.Sources.Num() == 1 ? &Round.Sources[0] : nullptr;
		const FDecalGathered* OnlyGathered = Only && Only->Write ? Only->Write->Decals.Gathered.Get() : nullptr;
		if (OnlyGathered && OnlyGathered->Corners && OnlyGathered->SegmentCounts && OnlyGathered->ChunkBoxes)
		{
			Receivers.Corners = GraphBuilder.RegisterExternalBuffer(OnlyGathered->Corners);
			Receivers.SegmentCounts = GraphBuilder.RegisterExternalBuffer(OnlyGathered->SegmentCounts);
			Receivers.ChunkBoxes = GraphBuilder.RegisterExternalBuffer(OnlyGathered->ChunkBoxes);
		}
		else
		{
			const uint32 Chunks = Decals.NumReceiverChunks();
			Receivers.Corners = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector3f), FMath::Max(1u, Decals.NumReceiverSlots * 3u)), TEXT("CSRoad.RoundReceiverCorners"));
			Receivers.SegmentCounts = GpuDetail::Zeroed<uint32>(GraphBuilder, uint32(Decals.Segments.Num()), TEXT("CSRoad.RoundSegmentCounts"));
			Receivers.ChunkBoxes = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), FMath::Max(1u, Chunks)), TEXT("CSRoad.RoundReceiverChunkBoxes"));
			bool bCopied = false;
			for (const FDecalPool_Round::FSource& Source : Round.Sources)
			{
				if (!Source.Write) continue;
				const FGpuDecalInput& Written = Source.Write->Decals;
				const FDecalGathered* Gathered = Written.Gathered.Get();
				// A graph that never ran leaves nothing: its segments count none, and its grids land nowhere.
				if (!Gathered || !Gathered->Corners || !Gathered->SegmentCounts || !Gathered->ChunkBoxes || Written.Segments.Num() == 0) continue;
				AddCopyBufferPass(GraphBuilder, Receivers.Corners, uint64(Source.SlotBase) * 3u * sizeof(FVector3f), GraphBuilder.RegisterExternalBuffer(Gathered->Corners), 0,
					uint64(Written.NumReceiverSlots) * 3u * sizeof(FVector3f));
				AddCopyBufferPass(GraphBuilder, Receivers.SegmentCounts, uint64(Source.SegmentBase) * sizeof(uint32), GraphBuilder.RegisterExternalBuffer(Gathered->SegmentCounts), 0,
					uint64(Written.Segments.Num()) * sizeof(uint32));
				AddCopyBufferPass(GraphBuilder, Receivers.ChunkBoxes, uint64(Source.SlotBase / FGpuDecalInput::ReceiverChunk) * sizeof(FVector4f), GraphBuilder.RegisterExternalBuffer(Gathered->ChunkBoxes), 0,
					uint64(Written.NumReceiverChunks()) * sizeof(FVector4f));
				bCopied = true;
			}
			// Nothing gathered at all: what the fit binds is still written once.
			if (!bCopied)
			{
				GraphBuilder.QueueBufferUpload(Receivers.Corners, GpuDetail::Zero);
				GraphBuilder.QueueBufferUpload(Receivers.ChunkBoxes, GpuDetail::Zero);
			}
		}
		Heights = AddDecalFitPasses(GraphBuilder, Decals, Receivers);
	}
	// A write whose graph fitted its decals itself (a decal input without Gathered): its heights, not the round's.
	if (Heights)
	{
		for (const FDecalPool_Round::FSource& Source : Round.Sources)
		{
			if (!Source.Write || !Source.Write->Heights || Source.Write->Decals.NumFitHeights == 0) continue;
			AddCopyBufferPass(GraphBuilder, Heights, uint64(Source.HeightBase) * sizeof(float), GraphBuilder.RegisterExternalBuffer(Source.Write->Heights), 0,
				uint64(Source.Write->Decals.NumFitHeights) * sizeof(float));
		}
	}
	TArray<FDecalPageTarget> Targets;
	TArray<FRDGBufferRef> Written;
	for (const FDecalPool_Round::FPageWork& Work : Round.Pages)
	{
		if (!Work.Buffers || !Work.Buffers->CustomData) continue;
		FDecalPageTarget& Target = Targets.AddDefaulted_GetRef();
		Target.NumVariants = Work.NumVariants;
		Target.CustomDataStride = Work.Stride;
		for (int32 Variant = 0; Variant < Work.NumVariants; Variant++)
		{
			Target.Rows[Variant] = GraphBuilder.RegisterExternalBuffer(Work.Buffers->Rows[Variant]);
			Written.Add(Target.Rows[Variant]);
		}
		Target.CustomData = GraphBuilder.RegisterExternalBuffer(Work.Buffers->CustomData);
		Written.Add(Target.CustomData);
		Target.Hide = Work.Hide;
		Target.Pieces = Work.Pieces;
	}
	AddDecalInstancePasses(GraphBuilder, Decals, Heights, Round.Placement, Targets);
	// The instanced components read them through views of their own, outside the graph.
	for (FRDGBufferRef Buffer : Written) GraphBuilder.SetBufferAccessFinal(Buffer, ERHIAccess::SRVMask);
}

// A run of a write's items in one group, and the box its instances stay in, without the heights they land at: the items' curves' hull (it
// holds a crosswalk's straight footprint and every piece's own hull), widened by the widest half width and lift and a centimetre (world cm,
// as DecalWriteCS widens a piece's box); fitted grids' also 2 m up and down, as far as TryProject lands a point, and their lift.
struct FDecalPool_RunPlan
{
	int32 Group = INDEX_NONE;
	uint32 Count = 0;
	TArray<int32> Items;
	// The network's space (Unity m).
	FVector3f Min = FVector3f(UE_BIG_NUMBER);
	FVector3f Max = FVector3f(-UE_BIG_NUMBER);
	float Reach = 0.0f;
	float Lift = 0.0f;
	bool bFitted = false;

	void Add(const FGpuDecalItem& Item, bool bItemFitted)
	{
		for (const float3& P : { Item.Curve.a, Item.Curve.b, Item.Curve.c, Item.Curve.d })
		{
			Min = FVector3f(FMath::Min(Min.X, P.x), FMath::Min(Min.Y, P.y), FMath::Min(Min.Z, P.z));
			Max = FVector3f(FMath::Max(Max.X, P.x), FMath::Max(Max.Y, P.y), FMath::Max(Max.Z, P.z));
		}
		Reach = FMath::Max(Reach, Item.Width * 0.5f + Item.Lift);
		Lift = FMath::Max(Lift, Item.Lift);
		bFitted |= bItemFitted;
	}

	FBox Bounds(const FTransform& NetworkToWorld) const
	{
		FBox Box(ForceInit);
		if (Min.X > Max.X) return Box;
		for (int32 Corner = 0; Corner < 8; Corner++)
		{
			const float3 P((Corner & 1) ? Max.X : Min.X, (Corner & 2) ? Max.Y : Min.Y, (Corner & 4) ? Max.Z : Min.Z);
			Box += NetworkToWorld.TransformPosition(DecalToUnreal(P));
		}
		const double Scale = NetworkToWorld.GetScale3D().GetAbsMax();
		Box = Box.ExpandBy(double(Reach) * 100.0 * Scale + 1.0);
		if (bFitted) Box = Box.ExpandBy(FVector(0.0, 0.0, 200.0 * FMath::Abs(NetworkToWorld.GetScale3D().Z) + double(Lift) * 100.0 * Scale + 1.0));
		return Box;
	}
};

int32 DecalPool_Pieces(const FGpuDecalItem& Item)
{
	return FMath::DivideAndRoundUp(FMath::Max(int32(Item.Rows), 1), DecalStripRows);
}
}

int32 DecalVariant(int32 Columns)
{
	for (int32 Variant = 0; Variant < DecalVariants; Variant++) if (DecalFitColumnChoices[Variant] == Columns) return Variant;
	return INDEX_NONE;
}

int32 DecalPriority(const FGpuDecalItem& Item)
{
	return FMath::RoundToInt32((Item.Lift - 0.018f) / 0.0003f);
}

FVector DecalToUnreal(const float3& V)
{
	return FVector(V.x, -V.z, V.y) * 100.0;
}

FDecalTile::~FDecalTile()
{
	if (const TSharedPtr<FDecalPool> Pinned = Pool.Pin()) Pinned->Release(*this);
}

FDecalPool::FDecalPool(const AActor* InOwner)
	: Owner(InOwner)
{
}

FDecalPool::~FDecalPool() = default;

bool FDecalPool::IsFor(const AActor* InOwner) const
{
	return InOwner && Owner.Get() == InOwner;
}

int32 FDecalPool::GroupOf(const FString& Surface, int32 Priority, bool bFitted)
{
	const FString Key = FString::Printf(TEXT("%s|%d|%d"), *Surface, Priority, bFitted ? 1 : 0);
	if (const int32* Known = GroupKeys.Find(Key)) return *Known;
	const int32 Index = Groups.Add(MakeUnique<FGroup>());
	FGroup& Group = *Groups[Index];
	Group.Surface = Surface;
	Group.Priority = Priority;
	Group.bFitted = bFitted;
	GroupKeys.Add(Key, Index);
	return Index;
}

void FDecalPool::FreeRows(FPage& Page, uint32 First, uint32 Count)
{
	if (Count == 0) return;
	const int32 At = Algo::LowerBoundBy(Page.Free, First, [](const FUintVector2& Run) { return Run.X; });
	Page.Free.Insert(FUintVector2(First, Count), At);
	if (At + 1 < Page.Free.Num() && Page.Free[At].X + Page.Free[At].Y == Page.Free[At + 1].X)
	{
		Page.Free[At].Y += Page.Free[At + 1].Y;
		Page.Free.RemoveAt(At + 1);
	}
	if (At > 0 && Page.Free[At - 1].X + Page.Free[At - 1].Y == Page.Free[At].X)
	{
		Page.Free[At - 1].Y += Page.Free[At].Y;
		Page.Free.RemoveAt(At);
	}
}

void FDecalPool::Release(FDecalTile& Tile)
{
	for (const FDecalTile::FRun& Run : Tile.Runs)
	{
		if (!Pages.IsValidIndex(Run.Page) || !Pages[Run.Page]) continue;
		FPage& Page = *Pages[Run.Page];
		Page.Live.Remove(Run.First);
		Page.bBoundsDirty = true;
		FreeRows(Page, Run.First, Run.Count);
		Page.Hide.Add(FUintVector2(Run.First, Run.Count));
	}
	Tile.Runs.Reset();
}

bool FDecalPool::TakeRows(int32 GroupIndex, uint32 Count, const FDecalPoolHost& Host, int32& OutPage, uint32& OutFirst)
{
	FGroup& Group = *Groups[GroupIndex];
	for (const int32 PageIndex : Group.Pages)
	{
		FPage& Page = *Pages[PageIndex];
		for (int32 Index = 0; Index < Page.Free.Num(); Index++)
		{
			FUintVector2& Run = Page.Free[Index];
			if (Run.Y < Count) continue;
			OutPage = PageIndex;
			OutFirst = Run.X;
			Run.X += Count;
			Run.Y -= Count;
			if (Run.Y == 0) Page.Free.RemoveAt(Index);
			return true;
		}
	}
	// A page of its own: as much again as the group holds (so that its pages stay few), half as much again as the run, MinRows.
	const uint64 MinRows = Group.bFitted ? DecalPool_MinFittedRows : DecalPool_MinStripRows;
	const uint64 Wanted = FMath::Max3<uint64>(MinRows, uint64(Count) + Count / 2u, Group.Capacity);
	const uint64 Rows = Count > DecalPool_MaxRows ? uint64(Count) : FMath::Min<uint64>(Wanted, DecalPool_MaxRows);
	const uint64 Capacity = Align(Rows, uint64(DecalPool_RowAlign));
	// The row buffers' floats must index in 32 bits.
	if (Capacity * 5u * 4u > uint64(MAX_uint32) || Capacity * uint64(DecalFittedFloats) > uint64(MAX_uint32)) return false;
	const int32 PageIndex = Pages.Add(MakeUnique<FPage>());
	FPage& Page = *Pages[PageIndex];
	Page.Group = GroupIndex;
	Page.Capacity = uint32(Capacity);
	Page.NumVariants = Group.bFitted ? DecalVariants : 1;
	Page.Stride = uint32(Group.bFitted ? DecalFittedFloats : DecalData::Count);
	if (Page.Capacity > Count) Page.Free.Add(FUintVector2(Count, Page.Capacity - Count));
	Group.Pages.Add(PageIndex);
	Group.Capacity += Capacity;
	NewPages.Add(PageIndex);
	OutPage = PageIndex;
	OutFirst = 0;
	return true;
}

void FDecalPool::Flush(TArrayView<FDecalRoundEntry> Entries, const FDecalPoolHost& Host)
{
	check(IsInGameThread());
	const TSharedRef<FDecalPool_Round, ESPMode::ThreadSafe> Round = MakeShared<FDecalPool_Round, ESPMode::ThreadSafe>();
	FGpuDecalInput& Decals = Round->Decals;
	TArray<uint32> RowOfItem;
	for (FDecalRoundEntry& Entry : Entries)
	{
		Entry.Instances = 0;
		if (!Entry.Write || !Entry.Tile) continue;
		// A tile's runs are handed back (hidden below unless written again); a tile of a pool gone holds nothing here.
		TSharedPtr<FDecalTile>& Tile = *Entry.Tile;
		if (!Tile || Tile->Pool.Pin().Get() != this)
		{
			Tile = MakeShared<FDecalTile>();
			Tile->Pool = AsShared();
		}
		else Release(*Tile);

		// Its receivers, segments, nodes and heights where the round has them: slots a chunk apart, as the receivers' chunk boxes go. A write
		// that gathered none (a whole build: its graph fitted its decals, FDecalFitReadback::Enqueue) takes no slot: its nodes have no
		// segment here, and its heights are copied over what the round's fit leaves there.
		const FGpuDecalInput& Written = Entry.Write->Decals;
		const bool bGathered = Written.Gathered.IsValid();
		FDecalPool_Round::FSource& Source = Round->Sources.AddDefaulted_GetRef();
		Source.Write = Entry.Write;
		Source.SlotBase = Align(Decals.NumReceiverSlots, FGpuDecalInput::ReceiverChunk);
		Source.SegmentBase = uint32(Decals.Segments.Num());
		Source.HeightBase = Decals.NumFitHeights;
		const uint32 NodeBase = uint32(Decals.ReceiverSegments.Num());
		if (bGathered)
		{
			for (FGpuReceiverSegment Segment : Written.Segments)
			{
				Segment.Offset += Source.SlotBase;
				Decals.Segments.Add(Segment);
			}
			for (const FUintVector2& Node : Written.ReceiverSegments) Decals.ReceiverSegments.Add(FUintVector2(Node.X + Source.SegmentBase, Node.Y));
			Decals.NumReceiverSlots = Source.SlotBase + Written.NumReceiverSlots;
		}
		else for (int32 Node = 0; Node < Written.ReceiverSegments.Num(); Node++) Decals.ReceiverSegments.Add(FUintVector2(0u, 0u));
		Decals.ReceiverNodes.Append(Written.ReceiverNodes);
		Decals.NumFitHeights += Written.NumFitHeights;
		Decals.bForceFallback |= Written.bForceFallback;

		// Its items, a run of rows per group, in item order; each run's reach in the network's space (its items' curves' hull, the widest
		// half width and lift, a fitted grid's height range), turned into the world's once (DecalPool_RunBounds).
		TArray<FDecalPool_RunPlan> Plan;
		TMap<int32, int32> PlanOfGroup;
		TMap<FIntVector, int32> PlanOfSlot;
		FIntVector LastKey(INDEX_NONE, 0, INDEX_NONE);
		int32 LastPlan = INDEX_NONE;
		for (const FGpuDecalItem& Original : Written.Items)
		{
			FGpuDecalItem Item = Original;
			const bool bFitted = Item.Kind != uint32(EDecalKind::Strip);
			if (bFitted)
			{
				Item.Receiver += NodeBase;
				Item.VertexOffset += Source.HeightBase;
			}
			const int32 RoundItem = Decals.Items.Add(Item);
			RowOfItem.Add(0u);
			const int32 Priority = DecalPriority(Item);
			const FIntVector Key(int32(Item.MaterialSlot), Priority, bFitted ? 1 : 0);
			// Items come in runs of one surface (a lane's curves, a node's connectors): the last one's plan, else a look-up.
			if (Key != LastKey)
			{
				LastKey = Key;
				if (const int32* Known = PlanOfSlot.Find(Key)) LastPlan = *Known;
				else
				{
					// A surface without its material is not drawn, as before.
					const FString Surface = Written.MaterialSlots.IsValidIndex(int32(Item.MaterialSlot)) ? Written.MaterialSlots[Item.MaterialSlot] : FString();
					UMaterialInterface* Material = Surface.IsEmpty() || !Host.Material ? nullptr : Host.Material(Surface, bFitted);
					LastPlan = INDEX_NONE;
					if (Material)
					{
						const int32 Group = GroupOf(Surface, Priority, bFitted);
						// Its components draw what the actor resolved last.
						if (Groups[Group]->Material.Get() != Material)
						{
							Groups[Group]->Material = Material;
							for (const int32 PageIndex : Groups[Group]->Pages) for (const TWeakObjectPtr<UCSGpuInstancedMeshComponent>& Component : Pages[PageIndex]->Components) if (Component.IsValid()) Component->SetInstanceMaterial(Material);
						}
						int32& PlanIndex = PlanOfGroup.FindOrAdd(Group, INDEX_NONE);
						if (PlanIndex == INDEX_NONE)
						{
							PlanIndex = Plan.Num();
							Plan.AddDefaulted_GetRef().Group = Group;
						}
						LastPlan = PlanIndex;
					}
					PlanOfSlot.Add(Key, LastPlan);
				}
			}
			if (LastPlan == INDEX_NONE) continue;
			FDecalPool_RunPlan& Run = Plan[LastPlan];
			Run.Items.Add(RoundItem);
			Run.Count += uint32(DecalPool_Pieces(Item));
			Run.Add(Item, bFitted);
		}
		for (const FDecalPool_RunPlan& Run : Plan)
		{
			int32 PageIndex = INDEX_NONE;
			uint32 First = 0;
			if (Run.Count == 0 || !TakeRows(Run.Group, Run.Count, Host, PageIndex, First))
			{
				if (Run.Count > 0) UE_LOG(LogCSRoadNet, Warning, TEXT("Road decals: no page could take %u instances of %s; they are left out"), Run.Count, *Groups[Run.Group]->Surface);
				continue;
			}
			FPage& Page = *Pages[PageIndex];
			uint32 Row = First;
			for (const int32 RoundItem : Run.Items)
			{
				RowOfItem[RoundItem] = Row;
				const int32 Pieces = DecalPool_Pieces(Decals.Items[RoundItem]);
				for (int32 Piece = 0; Piece < Pieces; Piece++) Page.Pieces.Add(FUintVector2(uint32(RoundItem), uint32(Piece)));
				Row += uint32(Pieces);
			}
			Tile->Runs.Add({ PageIndex, First, Run.Count });
			Page.Live.Add(First, Run.Bounds(Host.NetworkToWorld));
			Page.bBoundsDirty = true;
			Entry.Instances += int32(Run.Count);
		}
	}
	Round->Placement.Make(Decals, Host.NetworkToWorld);
	Round->Placement.Rows = MoveTemp(RowOfItem);

	// Pages made this round: their buffers (one wait for all of them), then their components, whose first source waits again.
	if (NewPages.Num() > 0)
	{
		struct FMake
		{
			TSharedPtr<FDecalPageBuffers, ESPMode::ThreadSafe> Buffers;
			uint32 Capacity = 0;
			int32 NumVariants = 1;
			uint32 Stride = 0;
		};
		TArray<FMake> Makes;
		for (const int32 PageIndex : NewPages)
		{
			FPage& Page = *Pages[PageIndex];
			Page.Buffers = MakeShared<FDecalPageBuffers, ESPMode::ThreadSafe>();
			Makes.Add({ Page.Buffers, Page.Capacity, Page.NumVariants, Page.Stride });
		}
		ENQUEUE_RENDER_COMMAND(CSRoadDecalPages)([Makes = MoveTemp(Makes)](FRHICommandListImmediate& RHICmdList)
		{
			FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadDecalPages"));
			for (const FMake& Make : Makes)
			{
				// Every row hidden, no custom data, the counter at the capacity: the cull looks at every row and skips the hidden.
				for (int32 Variant = 0; Variant < Make.NumVariants; Variant++)
				{
					FRDGBufferDesc RowsDesc = FRDGBufferDesc::CreateBufferDesc(sizeof(FVector4f), Make.Capacity * 5u);
					RowsDesc.Usage |= EBufferUsageFlags::SourceCopy;
					const FRDGBufferRef Rows = GraphBuilder.CreateBuffer(RowsDesc, TEXT("CSRoad.DecalRows"));
					AddClearUAVFloatPass(GraphBuilder, GraphBuilder.CreateUAV(Rows, PF_A32B32G32R32F), -1.0f);
					GraphBuilder.QueueBufferExtraction(Rows, &Make.Buffers->Rows[Variant], ERHIAccess::SRVMask);
				}
				FRDGBufferDesc DataDesc = FRDGBufferDesc::CreateBufferDesc(sizeof(float), Make.Capacity * Make.Stride);
				DataDesc.Usage |= EBufferUsageFlags::SourceCopy;
				const FRDGBufferRef Data = GraphBuilder.CreateBuffer(DataDesc, TEXT("CSRoad.DecalData"));
				AddClearUAVFloatPass(GraphBuilder, GraphBuilder.CreateUAV(Data, PF_R32_FLOAT), 0.0f);
				GraphBuilder.QueueBufferExtraction(Data, &Make.Buffers->CustomData, ERHIAccess::SRVMask);
				FRDGBufferDesc CounterDesc = FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1);
				CounterDesc.Usage |= EBufferUsageFlags::SourceCopy;
				const FRDGBufferRef Counter = GraphBuilder.CreateBuffer(CounterDesc, TEXT("CSRoad.DecalCounter"));
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Counter, PF_R32_UINT), Make.Capacity);
				GraphBuilder.QueueBufferExtraction(Counter, &Make.Buffers->Counter, ERHIAccess::SRVMask);
			}
			GraphBuilder.Execute();
		});
		UCSMesh::CountedBlockingFlush();
	}

	// Bounds: the union of the live runs' boxes (runs handed back between rounds, by tiles that went, count too); a change hands the same
	// source over with them (no wait). New pages' components are made with them.
	for (int32 PageIndex = 0; PageIndex < Pages.Num(); PageIndex++)
	{
		FPage& Page = *Pages[PageIndex];
		if (!Page.bBoundsDirty) continue;
		Page.bBoundsDirty = false;
		FBox Union(ForceInit);
		for (const TPair<uint32, FBox>& Live : Page.Live) Union += Live.Value;
		// Nothing left: the box it had (every row hidden).
		if (!Union.IsValid || Union.Equals(Page.Bounds)) continue;
		Page.Bounds = Union;
		if (NewPages.Contains(PageIndex)) continue;
		for (int32 Variant = 0; Variant < Page.Components.Num(); Variant++)
		{
			UCSGpuInstancedMeshComponent* Component = Page.Components[Variant].Get();
			if (!Component || !Page.Buffers) continue;
			FCSGpuInstanceSourceGPU Source = Component->GetInstanceSourceGPU();
			Source.LocalBounds = Page.Bounds;
			Component->SetInstanceSourceGPU(Source);
		}
	}
	for (const int32 PageIndex : NewPages)
	{
		FPage& Page = *Pages[PageIndex];
		const FGroup& Group = *Groups[Page.Group];
		if (!Page.Buffers || !Page.Buffers->CustomData || !Page.Buffers->Counter)
		{
			UE_LOG(LogCSRoadNet, Warning, TEXT("Road decals: a page of %s got no buffers; its decals are not drawn"), *Group.Surface);
			continue;
		}
		for (int32 Variant = 0; Variant < Page.NumVariants; Variant++)
		{
			UStaticMesh* Unit = Host.UnitMesh ? Host.UnitMesh(Group.bFitted ? DecalFitColumnChoices[Variant] : 0) : nullptr;
			if (!Unit || !Host.Owner) continue;
			// Made at build time, never saved, copied, selected or outlined; world space (an absolute identity transform).
			FString Surface = Group.Surface;
			for (TCHAR& Char : Surface) if (!FChar::IsAlnum(Char)) Char = TEXT('_');
			const FString Columns = Group.bFitted ? FString::Printf(TEXT("_%dcol"), DecalFitColumnChoices[Variant]) : FString();
			const FName Name = MakeUniqueObjectName(Host.Owner, UCSGpuInstancedMeshComponent::StaticClass(), *FString::Printf(TEXT("Marking_%s_%d%s"), *Surface, Group.Priority, *Columns));
			UCSGpuInstancedMeshComponent* Component = NewObject<UCSGpuInstancedMeshComponent>(Host.Owner, Name, RF_Transient | RF_DuplicateTransient | RF_TextExportTransient);
			if (Host.Parent) Component->SetupAttachment(Host.Parent);
			Component->SetUsingAbsoluteLocation(true);
			Component->SetUsingAbsoluteRotation(true);
			Component->SetUsingAbsoluteScale(true);
			Component->SetRelativeTransform(FTransform::Identity);
			Component->SetMobility(EComponentMobility::Movable);
			Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			Component->SetCanEverAffectNavigation(false);
			Component->SetCastShadow(false);
			Component->SetReceivesDecals(false);
			Component->bSelectable = false;
			Component->bVisibleInRayTracing = false;
			Component->bAffectDynamicIndirectLighting = false;
			Component->bAffectDistanceFieldLighting = false;
			// RoadDecals' renderer priority: mesh decals sort by it.
			Component->SetTranslucentSortPriority(Group.Priority);
			Component->SetBaseMesh(Unit);
			Component->InstanceMaterial = Group.Material.Get();
			FCSGpuInstanceSourceGPU Source;
			Source.PackedInstances = Page.Buffers->Rows[Variant];
			Source.Counter = Page.Buffers->Counter;
			Source.CustomData = Page.Buffers->CustomData;
			Source.Capacity = Page.Capacity;
			Source.LocalBounds = Page.Bounds.IsValid ? Page.Bounds : FBox(FVector(-100.0), FVector(100.0));
			// The classic path culls the rows every frame: nothing to tell it.
			Source.bNotifiesChanges = false;
#ifdef CS_GPU_INSTANCE_SOURCE_CUSTOM_DATA_FLOATS
			Source.CustomDataFloats = Page.Stride;
#else
			static bool bWarned = false;
			if (!bWarned) UE_LOG(LogCSRoadNet, Warning, TEXT("Road decals: UCSGpuInstancedMeshComponent reads %d custom data floats an instance (Saved/CityEditGpu_Wave5/D/Patches/ComputeShaderGenerator_CustomDataFloats.patch not applied): the decals are drawn wrong"), int32(CS_GPU_INSTANCED_CUSTOM_DATA_FLOATS));
			bWarned = true;
#endif
			Component->SetInstanceSourceGPU(Source);
			Component->RegisterComponent();
			if (Host.Components) Host.Components->Add(Component);
			Page.Components.Add(Component);
		}
		Made++;
	}
	NewPages.Reset();

	// The round's work: the rows handed back hidden, then every piece written.
	for (const TUniquePtr<FPage>& Held : Pages)
	{
		FPage& Page = *Held;
		if (Page.Hide.Num() == 0 && Page.Pieces.Num() == 0) continue;
		if (!Page.Buffers)
		{
			Page.Hide.Reset();
			Page.Pieces.Reset();
			continue;
		}
		FDecalPool_Round::FPageWork& Work = Round->Pages.AddDefaulted_GetRef();
		Work.Buffers = Page.Buffers;
		Work.NumVariants = Page.NumVariants;
		Work.Stride = Page.Stride;
		for (const FUintVector2& Run : Page.Hide) for (uint32 Row = 0; Row < Run.Y; Row++) Work.Hide.Add(Run.X + Row);
		Work.Pieces = MoveTemp(Page.Pieces);
		Page.Hide.Reset();
		Page.Pieces.Reset();
	}
	if (Round->Pages.Num() == 0) return;
	ENQUEUE_RENDER_COMMAND(CSRoadDecalRound)([Round](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadDecalRound"));
		DecalPool_Record(GraphBuilder, *Round);
		GraphBuilder.Execute();
	});
}

void FDecalPool::FlushHides()
{
	bool bAny = false;
	for (const TUniquePtr<FPage>& Page : Pages) bAny |= Page->Hide.Num() > 0;
	if (!bAny) return;
	// A round of no writes: what it does is hide.
	Flush(TArrayView<FDecalRoundEntry>(), FDecalPoolHost());
}

bool FDecalPool::IsEmpty() const
{
	for (const TUniquePtr<FPage>& Page : Pages) if (Page->Live.Num() > 0) return false;
	return true;
}

int32 FDecalPool::NumComponents() const
{
	int32 Count = 0;
	for (const TUniquePtr<FPage>& Page : Pages) for (const TWeakObjectPtr<UCSGpuInstancedMeshComponent>& Component : Page->Components) Count += Component.IsValid() ? 1 : 0;
	return Count;
}

void DestroyDecalComponent(UCSGpuInstancedMeshComponent* Component)
{
	if (!Component) return;
	// Its proxy goes first, then its GPU mesh's buffers after it on the render thread: DestroyComponent then finds nothing allocated, which
	// it would release with a flush (UCSGpuInstancedMeshComponent::OnComponentDestroyed). An async edit of the mesh in flight refuses the
	// handover, and that release waits as before.
	UCSMesh* Mesh = Component->GetGpuMesh();
	if (Component->IsRegistered()) Component->UnregisterComponent();
	if (Mesh) Mesh->ReleaseDeferred();
	Component->DestroyComponent();
}

void FDecalPool::DestroyComponents(TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>* Components)
{
	for (const TUniquePtr<FPage>& Page : Pages)
	{
		for (const TWeakObjectPtr<UCSGpuInstancedMeshComponent>& Weak : Page->Components)
		{
			UCSGpuInstancedMeshComponent* Component = Weak.Get();
			if (!Component) continue;
			if (Components) Components->Remove(Component);
			DestroyDecalComponent(Component);
		}
	}
	Pages.Reset();
	Groups.Reset();
	GroupKeys.Reset();
	NewPages.Reset();
}

bool FDecalPool::ReadForTest(TArray<FDrawn>& Out)
{
	Out.Reset();
	// What tiles gave up, hidden first.
	FlushHides();
	for (const TUniquePtr<FPage>& Held : Pages)
	{
		const FPage& Page = *Held;
		if (!Page.Buffers || !Page.Buffers->CustomData) continue;
		const FGroup& Group = *Groups[Page.Group];
		TArray<FVector4f> Rows[DecalVariants];
		TArray<float> Data;
		TArray<TPair<void*, uint32>> Targets;
		for (int32 Variant = 0; Variant < Page.NumVariants; Variant++)
		{
			Rows[Variant].SetNumZeroed(int32(Page.Capacity) * 5);
			Targets.Add({ Rows[Variant].GetData(), uint32(Rows[Variant].Num() * sizeof(FVector4f)) });
		}
		Data.SetNumZeroed(int32(Page.Capacity * Page.Stride));
		Targets.Add({ Data.GetData(), uint32(Data.Num() * sizeof(float)) });
		const TSharedPtr<FDecalPageBuffers, ESPMode::ThreadSafe> Buffers = Page.Buffers;
		const int32 NumVariants = Page.NumVariants;
		if (!RunGraphBlocking([&Buffers, NumVariants](FRDGBuilder& GraphBuilder)
			{
				TArray<FRDGBufferRef> Read;
				for (int32 Variant = 0; Variant < NumVariants; Variant++) Read.Add(GraphBuilder.RegisterExternalBuffer(Buffers->Rows[Variant]));
				Read.Add(GraphBuilder.RegisterExternalBuffer(Buffers->CustomData));
				for (FRDGBufferRef Buffer : Read) GraphBuilder.SetBufferAccessFinal(Buffer, ERHIAccess::SRVMask);
				return Read;
			}, Targets)) return false;
		const UMaterialInterface* Material = Page.Components.Num() > 0 && Page.Components[0].IsValid() ? Page.Components[0]->InstanceMaterial.Get() : Group.Material.Get();
		for (uint32 Row = 0; Row < Page.Capacity; Row++)
		{
			for (int32 Variant = 0; Variant < Page.NumVariants; Variant++)
			{
				const FVector4f* At = Rows[Variant].GetData() + Row * 5u;
				if (At[3].W < 0.0f) continue;
				FDrawn& Drawn = Out.AddDefaulted_GetRef();
				Drawn.Material = Material;
				Drawn.Priority = Group.Priority;
				Drawn.Origin = FVector(At[3].X, At[3].Y, At[3].Z);
				Drawn.Size = FVector(At[0].X, At[1].Y, At[2].Z);
				const int32 Floats = Group.bFitted ? DecalData::FittedCount(DecalFitColumnChoices[Variant]) : DecalData::Count;
				Drawn.Data.Append(Data.GetData() + Row * Page.Stride, Floats);
			}
		}
	}
	return true;
}

namespace
{
// DecalStripRows rows of Columns + 1 points: x along, y across, z = y (the unit box bounds it); UV0
// (across, along).
UStaticMesh* DecalInstances_UnitMesh(UObject* Outer, int32 Columns)
{
	FMeshDescription Description;
	FStaticMeshAttributes Attributes(Description);
	Attributes.Register();
	TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
	TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
	TVertexInstanceAttributesRef<FVector3f> Tangents = Attributes.GetVertexInstanceTangents();
	TVertexInstanceAttributesRef<float> Signs = Attributes.GetVertexInstanceBinormalSigns();
	TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
	UVs.SetNumChannels(1);
	const FPolygonGroupID Group = Description.CreatePolygonGroup();
	Attributes.GetPolygonGroupMaterialSlotNames()[Group] = TEXT("Decal");
	TArray<FVertexInstanceID> Corners;
	for (int32 Row = 0; Row <= DecalStripRows; Row++)
	{
		for (int32 Column = 0; Column <= Columns; Column++)
		{
			const float Along = float(Row) / float(DecalStripRows);
			const float Across = float(Column) / float(Columns);
			const FVertexID Vertex = Description.CreateVertex();
			Positions[Vertex] = FVector3f(Along, Across, Across);
			const FVertexInstanceID Corner = Description.CreateVertexInstance(Vertex);
			Normals[Corner] = FVector3f(0.0f, 0.0f, 1.0f);
			Tangents[Corner] = FVector3f(1.0f, 0.0f, 0.0f);
			Signs[Corner] = 1.0f;
			UVs.Set(Corner, 0, FVector2f(Across, Along));
			Corners.Add(Corner);
		}
	}
	for (int32 Row = 0; Row < DecalStripRows; Row++)
	{
		for (int32 Column = 0; Column < Columns; Column++)
		{
			const int32 I = Row * (Columns + 1) + Column;
			const int32 Next = I + Columns + 1;
			Description.CreateTriangle(Group, { Corners[I], Corners[Next], Corners[I + 1] });
			Description.CreateTriangle(Group, { Corners[I + 1], Corners[Next], Corners[Next + 1] });
		}
	}
	UStaticMesh* Mesh = NewObject<UStaticMesh>(Outer, NAME_None, RF_Transient);
	Mesh->GetStaticMaterials().Add(FStaticMaterial(nullptr, TEXT("Decal"), TEXT("Decal")));
	UStaticMesh::FBuildMeshDescriptionsParams Params;
	Params.bFastBuild = true;
	Params.bCommitMeshDescription = false;
	Params.bMarkPackageDirty = false;
	Params.bBuildSimpleCollision = false;
	Mesh->BuildFromMeshDescriptions({ &Description }, Params);
	return Mesh;
}
}

UStaticMesh* MakeDecalStripMesh(UObject* Outer)
{
	return DecalInstances_UnitMesh(Outer, 1);
}

UStaticMesh* MakeDecalGridMesh(UObject* Outer, int32 Columns)
{
	return DecalInstances_UnitMesh(Outer, Columns);
}
}
