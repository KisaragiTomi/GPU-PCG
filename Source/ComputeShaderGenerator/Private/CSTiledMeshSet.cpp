#include "CSTiledMeshSet.h"

#include "Components/ActorComponent.h"
#include "Components/SceneComponent.h"
#include "CSMeshRenderComponent.h"
#include "GameFramework/Actor.h"

void FCSMeshTile::Release()
{
	// The mesh's component frees its meshes and its bake as it goes (UCSMeshRenderComponent::OnComponentDestroyed).
	if (Component) Component->DestroyComponent();
	for (UActorComponent* Companion : Companions) if (Companion) Companion->DestroyComponent();
	Component = nullptr;
	Companions.Reset();
	Host.Reset();
}

void UCSTiledMeshSet::Configure(FCSTiledMeshSetup InSetup)
{
	Setup = MoveTemp(InSetup);
}

bool UCSTiledMeshSet::SetGrid(const FCSTileGrid& InGrid)
{
	if (InGrid == Grid) return false;
	// Every tile there is belongs to the grid as it was: it stays drawn where it is until the new grid's tiles over
	// it have been written (ReleaseCovered). One still drawn from its GPU mesh goes on to freeze meanwhile, so that
	// what it holds of the budget comes back.
	for (TPair<FIntPoint, FCSMeshTile>& Pair : Tiles)
	{
		if (Pair.Value.IsEmpty()) continue;
		// Counted from now on as an old grid's: its budget still, no longer among the frozen of the grid as it is.
		if (FCounted* Record = Pair.Value.Component ? Counted.Find(Pair.Value.Component.Get()) : nullptr; Record && Record->bCurrent)
		{
			FrozenCount -= Record->bFrozen ? 1 : 0;
			Record->bCurrent = false;
		}
		FCSRetiredMeshTile& Old = Retired.AddDefaulted_GetRef();
		Old.Bounds = Grid.BoundsOf(Pair.Key);
		Old.Key = Pair.Key;
		Old.Tile = MoveTemp(Pair.Value);
	}
	Tiles.Reset();
	for (FCSRetiredMeshTile& Old : Retired) Old.Cursor = 0;
	Grid = InGrid;
	return true;
}

FCSMeshTile* UCSTiledMeshSet::Ensure(const FIntPoint& Key)
{
	AActor* Owner = Setup.Owner.Get();
	if (!Owner) return nullptr;
	FCSMeshTile& Tile = Tiles.FindOrAdd(Key);
	if (Tile.Component && IsValid(Tile.Component)) return &Tile;
	Untrack(Tile.Component);
	// Made at build time, never saved or copied: whoever is loaded or duplicated builds its own.
	const FString Name = FString::Printf(TEXT("%s_%d_%d%s"), *Setup.MeshName, Key.X, Key.Y, *Setup.MeshSuffix);
	Tile.Component = NewObject<UCSMeshRenderComponent>(Owner, MakeUniqueObjectName(Owner, UCSMeshRenderComponent::StaticClass(), FName(*Name)), RF_Transient | RF_DuplicateTransient);
	if (USceneComponent* Parent = Setup.Parent.Get()) Tile.Component->SetupAttachment(Parent);
	Tile.Component->bReceivesDecals = Setup.bReceivesDecals;
	// What its bake is drawn by, when it freezes.
	Tile.Component->FrozenName = FString::Printf(TEXT("%s_%d_%d"), *Setup.NaniteName, Key.X, Key.Y);
	Tile.Component->bFrozenFullPrecisionUVs = Setup.bFullPrecisionUVs;
	Tile.Component->RegisterComponent();
	Track(Tile.Component, true);
	return &Tile;
}

void UCSTiledMeshSet::Remove(const FIntPoint& Key)
{
	FCSMeshTile Tile;
	if (!Tiles.RemoveAndCopyValue(Key, Tile)) return;
	Untrack(Tile.Component);
	Tile.Release();
}

void UCSTiledMeshSet::Clear()
{
	for (TPair<FIntPoint, FCSMeshTile>& Pair : Tiles)
	{
		Untrack(Pair.Value.Component);
		Pair.Value.Release();
	}
	for (FCSRetiredMeshTile& Old : Retired)
	{
		Untrack(Old.Tile.Component);
		Old.Tile.Release();
	}
	Tiles.Reset();
	Retired.Reset();
}

void UCSTiledMeshSet::Track(UCSMeshRenderComponent* Component, bool bCurrent)
{
	if (!Component || Counted.Contains(Component)) return;
	FCounted& Record = Counted.Add(Component);
	Record.bCurrent = bCurrent;
	Component->OnFormChanged.AddUObject(this, &UCSTiledMeshSet::Recount);
	Recount(Component);
}

void UCSTiledMeshSet::Untrack(UCSMeshRenderComponent* Component)
{
	if (!Component) return;
	FCounted Record;
	if (!Counted.RemoveAndCopyValue(Component, Record)) return;
	FrozenCount -= Record.bCurrent && Record.bFrozen ? 1 : 0;
	HeldBytes -= Record.Bytes;
	if (Record.bFreezing) Freezing.Remove(Component);
	Component->OnFormChanged.RemoveAll(this);
}

void UCSTiledMeshSet::Recount(UCSMeshRenderComponent* Component)
{
	FCounted* Record = Component ? Counted.Find(Component) : nullptr;
	if (!Record) return;
	// Destroyed under the set (its actor torn down): counted no more.
	if (!IsValid(Component) || Component->IsBeingDestroyed())
	{
		Untrack(Component);
		return;
	}
	const bool bFrozen = Component->IsFrozen();
	const bool bFreezing = Component->CanFreeze();
	const int64 Bytes = Component->GetGpuBytes();
	if (Record->bCurrent) FrozenCount += (bFrozen ? 1 : 0) - (Record->bFrozen ? 1 : 0);
	HeldBytes += Bytes - Record->Bytes;
	const bool bBegan = bFreezing && !Record->bFreezing;
	if (bBegan) Freezing.Add(Component);
	else if (!bFreezing && Record->bFreezing) Freezing.Remove(Component);
	Record->bFrozen = bFrozen;
	Record->bFreezing = bFreezing;
	Record->Bytes = Bytes;
	// Told last: what it calls sees the counts as they are.
	if (bBegan && Setup.OnFreezing) Setup.OnFreezing();
}

void UCSTiledMeshSet::GetFreezing(TArray<UCSMeshRenderComponent*>& OutComponents) const
{
	for (const TObjectKey<UCSMeshRenderComponent>& Key : Freezing) if (UCSMeshRenderComponent* Component = Key.ResolveObjectPtr()) OutComponents.Add(Component);
}

bool UCSTiledMeshSet::CheckCountsForTest(FString& OutDifference) const
{
	int32 Frozen = 0;
	int64 Bytes = 0;
	int32 Walked = 0;
	int32 Untracked = 0;
	TSet<const UCSMeshRenderComponent*> CanFreeze;
	auto Walk = [&](const UCSMeshRenderComponent* Component, bool bCurrent)
	{
		// One destroyed under the set counts no more (Recount).
		if (!IsValid(Component) || Component->IsBeingDestroyed()) return;
		Walked++;
		Frozen += bCurrent && Component->IsFrozen() ? 1 : 0;
		Bytes += Component->GetGpuBytes();
		if (Component->CanFreeze()) CanFreeze.Add(Component);
		Untracked += Counted.Contains(Component) ? 0 : 1;
	};
	for (const TPair<FIntPoint, FCSMeshTile>& Pair : Tiles) Walk(Pair.Value.Component, true);
	for (const FCSRetiredMeshTile& Old : Retired) Walk(Old.Tile.Component, false);
	TSet<const UCSMeshRenderComponent*> Kept;
	for (const TObjectKey<UCSMeshRenderComponent>& Key : Freezing) if (const UCSMeshRenderComponent* Component = Key.ResolveObjectPtr()) Kept.Add(Component);
	OutDifference.Reset();
	if (Frozen != FrozenCount) OutDifference += FString::Printf(TEXT("%d frozen, %d counted; "), Frozen, FrozenCount);
	if (Bytes != HeldBytes) OutDifference += FString::Printf(TEXT("%lld bytes, %lld counted; "), Bytes, HeldBytes);
	if (CanFreeze.Num() != Kept.Num() || CanFreeze.Difference(Kept).Num() > 0) OutDifference += FString::Printf(TEXT("%d can freeze, %d kept waiting (%d of them can); "), CanFreeze.Num(), Kept.Num(), CanFreeze.Intersect(Kept).Num());
	if (Kept.Num() != Freezing.Num()) OutDifference += FString::Printf(TEXT("%d kept waiting are gone; "), Freezing.Num() - Kept.Num());
	if (Untracked > 0 || Walked != Counted.Num()) OutDifference += FString::Printf(TEXT("%d components, %d counted, %d of those not; "), Walked, Counted.Num(), Untracked);
	return OutDifference.IsEmpty();
}

void UCSTiledMeshSet::GetComponents(TArray<UCSMeshRenderComponent*>& OutComponents) const
{
	for (const TPair<FIntPoint, FCSMeshTile>& Pair : Tiles) if (Pair.Value.Component) OutComponents.Add(Pair.Value.Component);
	for (const FCSRetiredMeshTile& Old : Retired) if (Old.Tile.Component) OutComponents.Add(Old.Tile.Component);
}

int32 UCSTiledMeshSet::ReleaseCovered()
{
	int32 Released = 0;
	for (int32 Index = Retired.Num() - 1; Index >= 0; Index--)
	{
		FCSRetiredMeshTile& Old = Retired[Index];
		// A cell is settled once its own tile is written and landed (or it has nothing to draw): from then on something of the
		// grid as it is now is drawn there, whatever is written later.
		const bool bCovered = Grid.Covers(Old.Bounds, Old.Cursor, [this](const FIntPoint& Key)
		{
			const FCSMeshTile* Tile = Tiles.Find(Key);
			return !(Tile && Tile->Component && Tile->Component->IsWriteInFlight()) && !(Setup.IsPending && Setup.IsPending(Key));
		});
		if (!bCovered) continue;
		Untrack(Old.Tile.Component);
		Old.Tile.Release();
		Retired.RemoveAtSwap(Index);
		Released++;
	}
	return Released;
}
