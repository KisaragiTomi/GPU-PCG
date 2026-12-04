// Meshes by tile: something big (a city's road surface, its ground) drawn as one mesh a square of a grid, so that
// an edit rewrites only the squares it touches, and each is frozen into a Nanite mesh once it stands. A tile is a
// UCSMeshRenderComponent, which is what draws its mesh in either form and decides which (CSMeshRenderComponent.h,
// "Two forms of one mesh"); its actor (ACSGpuMeshActor) paces their freezing; the set holds the tiles and their grid,
// makes and names their components, counts what their GPU meshes hold, and, when the grid's cell size changes, keeps
// the old tiles drawn until the new ones over them have been written.
//
// What is dirty, and what goes into a tile, stays with the host: it writes the tiles it wants written, and tells the
// set which are still to come (FCSTiledMeshSetup::IsPending). There is no manager above the sets: each host owns its
// own (an ACSRoadNetworkActor has one for its road surface and one for its ground).
#pragma once

// ---------------------------------------------------------------------------------------------------------------------
// Notes (2026-11-12, the tiled dirty plan's steps 4-5; its open items are now in CityEditGpu_Plan.md at the plugin's root, 4.2):
//  - The grid is a plane of the host's own (the road network: its ground plane in metres; the city ground: the world in
//    cm). Each set has its own cell size, so road, building and ground tiles are sized apart, and a size may change at
//    any time: SetGrid retires every tile there is (it keeps drawing what it drew, and goes on to its bake if it was a
//    GPU mesh, so that what it holds of the budget comes back); the host then writes the tiles of the new grid as its
//    backlog allows, and ReleaseCovered lets an old tile go once every new cell over it is settled: not pending for the
//    host, and no write of its tile on its way. So nothing blinks, and the result is what building from scratch at the new
//    size gives. Two grids' tiles draw the same things for a while where they overlap.
//  - A tile's content is tied to its cell by the host's own rule (a road belongs to the cell its middle lies in, the
//    ground is cut at the cells' edges); the set only needs that whatever an old tile drew is drawn by the tiles of the
//    cells over its square.
//  - Small cells: less rewritten an edit, more components and bakes. Large: the reverse, and Nanite's root clusters over
//    a wide mesh are coarse (CSMeshBake::RedrawShadowsOnStreaming). Baking several cells into one mesh (a bake group)
//    is not done.
//  - Budgets are the host's: GpuBytes counts every GPU mesh the set holds, old grids' tiles included; a host with
//    several sets adds them up.
//  - Counts follow changes, not tiles (CityEditGpu wave 9 F8, 2026-11-26: Palmsland's 5.8k tiles of 32 m had the road network's tick walk
//    them several times a frame, 1 ms): NumFrozen, GpuBytes and the components that wait to freeze (GetFreezing) are kept as each tile's
//    component tells (UCSMeshRenderComponent::OnFormChanged), and read without a walk. So a tile's component is the set's to make (Ensure)
//    and to let go (Remove, Clear, ReleaseCovered); one destroyed under it (its actor torn down) counts no more. CheckCountsForTest weighs
//    the counts against a walk.
// ---------------------------------------------------------------------------------------------------------------------

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "UObject/ObjectKey.h"
#include "CSTiledMeshSet.generated.h"

class AActor;
class UActorComponent;
class UCSMeshRenderComponent;
class USceneComponent;

/** A grid of square cells over a plane; the plane and its unit are the host's. */
struct FCSTileGrid
{
	FVector2D Origin = FVector2D::ZeroVector;
	double Cell = 25600.0;

	FIntPoint KeyOf(const FVector2D& Point) const { return FIntPoint(FMath::FloorToInt32((Point.X - Origin.X) / Cell), FMath::FloorToInt32((Point.Y - Origin.Y) / Cell)); }
	FBox2D BoundsOf(const FIntPoint& Key) const
	{
		const FVector2D Min = Origin + FVector2D(Key.X, Key.Y) * Cell;
		return FBox2D(Min, Min + FVector2D(Cell));
	}
	// The cells a box reaches into, both ends included.
	FIntRect KeysTouching(const FBox2D& Box) const { return FIntRect(KeyOf(Box.Min), KeyOf(Box.Max)); }
	bool operator==(const FCSTileGrid& Other) const { return Origin == Other.Origin && Cell == Other.Cell; }
	// Whether every cell over Box (not those its edges only touch) is settled, asked in rows from the Cursor-th on. Cursor ends
	// at the first that is not, where the next call takes up: a cell settled once is not asked again.
	bool Covers(const FBox2D& Box, int32& Cursor, TFunctionRef<bool(const FIntPoint&)> Settled) const
	{
		const FIntRect Over = KeysTouching(Box.ExpandBy(-Box.GetSize().X * 1e-6));
		const int32 Columns = Over.Max.X - Over.Min.X + 1;
		const int32 Count = Columns * (Over.Max.Y - Over.Min.Y + 1);
		for (; Cursor < Count; Cursor++) if (!Settled(FIntPoint(Over.Min.X + Cursor % Columns, Over.Min.Y + Cursor / Columns))) return false;
		return true;
	}

	// Whether cell A is dealt with before cell B of the same standing: the one nearer Focus first (the camera, in
	// cells of the same grid, fractional; null: none), then by row and column.
	static bool Before(const FIntPoint& A, const FIntPoint& B, const FVector2D* Focus)
	{
		if (Focus)
		{
			const double DistanceA = FVector2D::DistSquared(FVector2D(A.X + 0.5, A.Y + 0.5), *Focus);
			const double DistanceB = FVector2D::DistSquared(FVector2D(B.X + 0.5, B.Y + 0.5), *Focus);
			if (DistanceA != DistanceB) return DistanceA < DistanceB;
		}
		return A.Y != B.Y ? A.Y < B.Y : A.X < B.X;
	}
};

/** How a set makes its tiles' components, and what it asks of its host. */
struct FCSTiledMeshSetup
{
	// The actor the components are made in, and what they are attached to.
	TWeakObjectPtr<AActor> Owner;
	TWeakObjectPtr<USceneComponent> Parent;
	// A tile's GPU mesh component is <MeshName>_<x>_<y><MeshSuffix>, its bake's <NaniteName>_<x>_<y>, made unique: where a
	// name ends in the row, the engine puts a number of its own there, and only the column can be told from the name.
	FString MeshName = TEXT("Tile");
	FString MeshSuffix;
	FString NaniteName = TEXT("NaniteTile");
	bool bReceivesDecals = false;
	// The bakes' fallback meshes keep 32-bit UVs (CSMeshBake::NewNaniteMesh).
	bool bFullPrecisionUVs = false;
	// Whether the tile of a cell of the grid as it is now is still to be written or removed (the host's backlog):
	// while it is, the old grids' tiles over it stay. Unset: the host has no backlog.
	TFunction<bool(const FIntPoint&)> IsPending;
	// A tile's component began to wait to freeze (CanFreeze): the host's tick is wanted (ACSGpuMeshActor::WakeForFreeze). Unset: none.
	TFunction<void()> OnFreezing;
};

/** One tile: the component that draws its mesh, and what goes with it. */
USTRUCT()
struct COMPUTESHADERGENERATOR_API FCSMeshTile
{
	GENERATED_BODY()

	/** Draws the tile's mesh, as a GPU mesh or frozen; made when the tile first gets one and kept for as long as the tile is. */
	UPROPERTY(Transient)
	TObjectPtr<UCSMeshRenderComponent> Component;

	/** Whatever else is drawn with the mesh and goes when the tile does (a road tile's decal components). */
	UPROPERTY(Transient)
	TArray<TObjectPtr<UActorComponent>> Companions;

	// Whatever else the host keeps of the tile (it knows the type): goes when the tile does.
	TSharedPtr<void> Host;

	// Nothing drawn and nothing held.
	bool IsEmpty() const { return !Component && Companions.Num() == 0; }
	// Its components destroyed (the mesh's frees its meshes and its bake) and everything let go.
	void Release();
};

/** A tile of a grid the set no longer has, still drawn. */
USTRUCT()
struct FCSRetiredMeshTile
{
	GENERATED_BODY()

	UPROPERTY(Transient)
	FCSMeshTile Tile;

	// The square it covers in the grid's plane, and its key there (for names and logs).
	FBox2D Bounds = FBox2D(ForceInit);
	FIntPoint Key = FIntPoint::ZeroValue;
	// How many of the cells over it were found settled so far (ReleaseCovered).
	int32 Cursor = 0;
};

UCLASS(Transient)
class COMPUTESHADERGENERATOR_API UCSTiledMeshSet : public UObject
{
	GENERATED_BODY()

public:
	void Configure(FCSTiledMeshSetup InSetup);

	const FCSTileGrid& GetGrid() const { return Grid; }
	// The grid from now on. A different one retires every tile there is: each stays drawn until ReleaseCovered finds
	// the new grid's tiles over it written. Returns whether it differed.
	bool SetGrid(const FCSTileGrid& InGrid);

	// The tiles of the grid as it is now.
	TMap<FIntPoint, FCSMeshTile>& GetTiles() { return Tiles; }
	const TMap<FIntPoint, FCSMeshTile>& GetTiles() const { return Tiles; }
	FCSMeshTile* Find(const FIntPoint& Key) { return Tiles.Find(Key); }
	const FCSMeshTile* Find(const FIntPoint& Key) const { return Tiles.Find(Key); }
	FCSMeshTile& FindOrAdd(const FIntPoint& Key) { return Tiles.FindOrAdd(Key); }
	// The tile with the component that draws its mesh, both made if not there; null without an owner.
	FCSMeshTile* Ensure(const FIntPoint& Key);
	void Remove(const FIntPoint& Key);
	// Every tile gone, the old grids' too.
	void Clear();

	int32 Num() const { return Tiles.Num(); }
	// Tiles of old grids still drawn.
	int32 NumRetired() const { return Retired.Num(); }
	// Tiles of the grid as it is now drawn from their bakes.
	int32 NumFrozen() const { return FrozenCount; }
	// What every GPU mesh the set holds takes as a budget counts it (UCSMeshRenderComponent::GetGpuBytes), the old grids'
	// tiles included.
	int64 GpuBytes() const { return HeldBytes; }
	// The tiles' components that hold a GPU mesh TickFreeze could freeze (UCSMeshRenderComponent::CanFreeze), the old grids'
	// included: what the host's freezing ticks (ACSGpuMeshActor::GetFreezing), and how many there are.
	void GetFreezing(TArray<UCSMeshRenderComponent*>& OutComponents) const;
	int32 NumFreezing() const { return Freezing.Num(); }
	// Tests: whether the counts and the components waiting to freeze are what a walk over every tile finds now (else what differs).
	bool CheckCountsForTest(FString& OutDifference) const;

	// Every tile's component, the old grids' included (the actor freezes those too: frozen, they give back what they hold
	// of the budget until they go).
	void GetComponents(TArray<UCSMeshRenderComponent*>& OutComponents) const;
	// Lets go of the old grids' tiles over which every tile of the grid as it is now is settled. Returns how many went.
	// The host calls it when writes may have landed or its backlog moved (its tick, the end of a build): the set never
	// does on its own.
	int32 ReleaseCovered();

private:
	// What a tile's component last told of itself (OnFormChanged), and whether its tile is of the grid as it is now.
	struct FCounted
	{
		bool bCurrent = true;
		bool bFrozen = false;
		bool bFreezing = false;
		int64 Bytes = 0;
	};

	// A tile's component counted from now on (bCurrent: a tile of the grid as it is now), and no longer (before it goes).
	void Track(UCSMeshRenderComponent* Component, bool bCurrent);
	void Untrack(UCSMeshRenderComponent* Component);
	// What it tells of itself now, against what it told last.
	void Recount(UCSMeshRenderComponent* Component);

	UPROPERTY(Transient)
	TMap<FIntPoint, FCSMeshTile> Tiles;

	UPROPERTY(Transient)
	TArray<FCSRetiredMeshTile> Retired;

	FCSTiledMeshSetup Setup;
	FCSTileGrid Grid;
	TMap<TObjectKey<UCSMeshRenderComponent>, FCounted> Counted;
	TSet<TObjectKey<UCSMeshRenderComponent>> Freezing;
	int32 FrozenCount = 0;
	int64 HeldBytes = 0;
};
