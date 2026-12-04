#pragma once
#include "CoreMinimal.h"
#include "Engine/DataAsset.h"
#include "Engine/EngineTypes.h"
#include "MLScatterSettings.generated.h"

class UStaticMesh;

/** Shared PlaneDeform configuration. Actors expose only this asset reference, their Bounds and progress. */
UCLASS(BlueprintType, meta=(DisplayName="MLScatter Settings"))
class PCGEDITORPROCESS_API UMLScatterSettings : public UDataAsset
{
	GENERATED_BODY()
public:
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter") TArray<TObjectPtr<UStaticMesh>> RockMeshes;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Terrain", meta=(ClampMin="-1", ClampMax="1")) float EditLayerAlpha = 1;
	/** Rule cap on the mean horizontal distance from steep terrain to the rock surfaces covering it. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Model", meta=(ClampMin="2", ClampMax="8", Units="m")) float HorizontalDistanceCap = 4;
	/** Optional post-policy GPU adjustment and redundant-rock pruning. Off to evaluate the trained policy directly. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Model") bool bRefineWithGpu = false;
	/** Terrain read around each tile as context; new rocks anchor only inside the tile. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Model", meta=(ClampMin="0", ClampMax="128", Units="m")) float ContextMargin = 64;
	/** Base sampling seed; each tile adds its own key. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Model") int32 Seed = 0;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Cleanup", meta=(ClampMin="1", ClampMax="89", Units="deg")) float SteepSlope = 60;
	// Native GPU candidate search settings, unused since generation moved to the model (2026-11-08).
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Legacy GPU Search", meta=(ClampMin="0", ClampMax="30", Units="deg")) float MaxNormalAngle = 7.5f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Legacy GPU Search", meta=(ClampMin="0", ClampMax="30", Units="deg")) float MaxTwist = 7.5f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Legacy GPU Search", meta=(ClampMin="0.5", Units="deg")) float RotationStep = 3.75f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Legacy GPU Search", meta=(ClampMin="0", ClampMax="16")) int32 UndergroundLayers = 8;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Legacy GPU Search", meta=(ClampMin="0", Units="m")) float MaxMeanDeformation = 3;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Legacy GPU Search", meta=(ClampMin="0")) float RaisePenalty = .05f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Legacy GPU Search", meta=(ClampMin="0")) float DistancePenalty = 1;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Legacy GPU Search", meta=(ClampMin="0", ClampMax="1")) float FlowPenalty = .5f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Legacy GPU Search", meta=(ClampMin="1", ClampMax="1024")) int32 MaxRocksPerTile = 64;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Legacy GPU Search", meta=(ClampMin="1", ClampMax="4")) int32 MaxConcurrentTiles = 2;
	/** GPU work groups per editor tick for Clean Overlaps. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Scheduling", meta=(ClampMin="1", ClampMax="8192")) int32 CandidateGroupsPerTick = 512;
	/** Generate the tile nearest the level viewport camera next. One tile runs at a time, because each tile's job
	 * carries its finished neighbours as fixed context. Off: queue order. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Scheduling") bool bPrioritizeViewport = true;
	/** Rebuild generated tiles inside Bounds after sculpting under them. Missing tiles wait for Generate. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Scheduling") bool bAutoRegenerate = true;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Terrain", meta=(ClampMin="0", ClampMax="1")) float RaiseReductionStrength = 1;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Terrain", meta=(ClampMin="10", ClampMax="50", Units="deg")) float FeatherSlope = 35;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Terrain", meta=(ClampMin="0", Units="m")) float PreserveRaise = .25f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Terrain", meta=(ClampMin="0.25", Units="m")) float FullDecayHeight = 3;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Terrain", meta=(ClampMin="0.1", Units="m")) float OpeningRadius = 6;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Terrain", meta=(ClampMin="1", ClampMax="256")) int32 ReductionIterations = 64;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Terrain", meta=(ClampMin="0", ClampMax="8", Units="m")) float SmoothingRadius = 3;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Terrain", meta=(ClampMin="0", ClampMax="1")) float SmoothingStrength = .65f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Terrain", meta=(ClampMin="0", ClampMax="64")) int32 SmoothingIterations = 16;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Cleanup", meta=(ClampMin="0", ClampMax="1")) float MinCollisionOverlap = .70f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Cleanup", meta=(ClampMin="0", ClampMax="1")) float MinTerrainRepeat = .85f;
	/** Maximum number of rock actors spawned across all tiles in one editor tick, as a tile's result is published. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Scheduling", meta=(ClampMin="1", ClampMax="1024")) int32 ResultsPerUpdate = 1;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Scheduling", meta=(ClampMin="0", ClampMax="2", Units="s")) float ResultUpdateInterval = 0;
	/** UObject height reads stay on the editor thread, split into bounded component batches. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter|Scheduling", meta=(ClampMin="0.5", ClampMax="8", Units="ms")) float SnapshotBudgetMs = 2;
};
