#pragma once
#include "CoreMinimal.h"
#include "Engine/StaticMeshActor.h"
#include "MLScatterRock.generated.h"

class AMLScatter;

/** One generated PlaneDeform rock: a StaticMeshActor attached under its AMLScatter and tagged PD_<x>_<y> by tile.
 * Its transform is absolute, so moving the generator (its Bounds) leaves placed rocks where they are. The generator
 * owns it: Generate, Clear Rocks and sculpt rebuilds replace it, and the Landscape raise follows the generator's
 * Placements, not later hand edits of this actor. */
UCLASS(meta=(DisplayName="MLScatter Rock"))
class PCGEDITORPROCESS_API AMLScatterRock : public AStaticMeshActor
{
	GENERATED_BODY()
public:
	AMLScatterRock();
	virtual void PostRegisterAllComponents() override;
	virtual void PostUnregisterAllComponents() override;
	virtual void Destroyed() override;
#if WITH_EDITOR
	virtual void PostEditUndo() override;
#endif
	/** Owner 256 m Landscape-local tile. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="MLScatter") FIntPoint Tile = FIntPoint::ZeroValue;
	/** Library mesh index (0-4); the model's half-size variants are the same mesh at scale 0.5. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="MLScatter") int32 AssetIndex = 0;
	/** Horizontal-distance cap the tile was generated with (0: placed by hand or before the model worker). */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="MLScatter", meta=(Units="m")) float HorizontalDistanceCap = 0;
private:
	friend class AMLScatter;
	void UpdateTileIndex();
	TWeakObjectPtr<AMLScatter> IndexedGenerator;
};
