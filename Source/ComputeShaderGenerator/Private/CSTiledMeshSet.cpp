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
	// Made at build time, never saved or copied: whoever is loaded or duplicated builds its own.
	const FString Name = FString::Printf(TEXT("%s_%d_%d%s"), *Setup.MeshName, Key.X, Key.Y, *Setup.MeshSuffix);
	Tile.Component = NewObject<UCSMeshRenderComponent>(Owner, MakeUniqueObjectName(Owner, UCSMeshRenderComponent::StaticClass(), FName(*Name)), RF_Transient | RF_DuplicateTransient);
	if (USceneComponent* Parent = Setup.Parent.Get()) Tile.Component->SetupAttachment(Parent);
	Tile.Component->bReceivesDecals = Setup.bReceivesDecals;
	// What its bake is drawn by, when it freezes.
	Tile.Component->FrozenName = FString::Printf(TEXT("%s_%d_%d"), *Setup.NaniteName, Key.X, Key.Y);
	Tile.Component->bFrozenFullPrecisionUVs = Setup.bFullPrecisionUVs;
	Tile.Component->RegisterComponent();
	return &Tile;
}

void UCSTiledMeshSet::Remove(const FIntPoint& Key)
{
	FCSMeshTile Tile;
	if (Tiles.RemoveAndCopyValue(Key, Tile)) Tile.Release();
}

void UCSTiledMeshSet::Clear()
{
	for (TPair<FIntPoint, FCSMeshTile>& Pair : Tiles) Pair.Value.Release();
	for (FCSRetiredMeshTile& Old : Retired) Old.Tile.Release();
	Tiles.Reset();
	Retired.Reset();
}

int32 UCSTiledMeshSet::NumFrozen() const
{
	int32 Frozen = 0;
	for (const TPair<FIntPoint, FCSMeshTile>& Pair : Tiles) Frozen += Pair.Value.Component && Pair.Value.Component->IsFrozen() ? 1 : 0;
	return Frozen;
}

int64 UCSTiledMeshSet::GpuBytes() const
{
	int64 Bytes = 0;
	for (const TPair<FIntPoint, FCSMeshTile>& Pair : Tiles) if (Pair.Value.Component) Bytes += Pair.Value.Component->GetGpuBytes();
	for (const FCSRetiredMeshTile& Old : Retired) if (Old.Tile.Component) Bytes += Old.Tile.Component->GetGpuBytes();
	return Bytes;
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
		Old.Tile.Release();
		Retired.RemoveAtSwap(Index);
		Released++;
	}
	return Released;
}
