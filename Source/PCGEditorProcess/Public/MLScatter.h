#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "CSLandscapeEditLayerBase.h"
#include "MLScatterSettings.h"
#include "MLScatter.generated.h"

class UStaticMeshComponent;
class AMLScatterRock;
struct FCSPlaneDeformSession;
class ALandscapeProxy;
class FLandscapeProxyComponentDataChangedParams;
class FTransactionObjectEvent;
struct FTransactionContext;
enum class ETransactionStateEventType : uint8;
class ULandscapeComponent;

USTRUCT(BlueprintType)
struct FMLScatterPlacement
{
	GENERATED_BODY()
	// Transient sequence used by the spatial index. Array order is preserved on local removals.
	uint64 SpatialId = 0;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter") int32 AssetIndex = 0;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="MLScatter") FTransform Transform;
	/** Stable 256 m Landscape-local tile owner; old 64 m owners migrate on load. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="MLScatter") FIntPoint Tile = FIntPoint(MIN_int32,MIN_int32);
	/** Horizontal-distance cap of the model run that placed this rock (0: imported, by hand or legacy search). */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="MLScatter", meta=(Units="m")) float HorizontalDistanceCap = 0;
};

/** Already generated convex XY region of an unfinished bounds extension, in world centimetres. */
USTRUCT()
struct FMLScatterRetainedArea
{
	GENERATED_BODY()
	UPROPERTY() TArray<FVector2D> Vertices;
	/** World XY support of changed height samples that still need local placement. */
	UPROPERTY() TArray<FBox2D> SculptRegions;
	bool Contains(const FVector2D& Point) const;
	bool Allows(const FTransform& Pose, const FBox& LocalMeshBounds) const;
};

/** PlaneDeform rocks from the AutoregressiveSceneGen model inside a box, and a procedural Landscape edit layer.
 * Generate fills every 256 m Landscape tile that overlaps GeneratorBounds, one tile at a time, nearest the camera
 * first: the exported model runs natively (PlaneDeformModel: NNE DirectML policy, rule-guided rollout on RDG) on the
 * tile's height field plus a context margin, with already placed neighbours held fixed. Each rock becomes an AMLScatterRock StaticMeshActor
 * attached under this actor (tag PD_<x>_<y>) and only rocks inside the box are kept. The result follows the box: a
 * Generate after moving or resizing it removes rocks outside, keeps rocks in the overlap and fills newly covered ground.
 * Unloaded World Partition proxies under the box are pinned while a Generate request reads them. */
UCLASS(meta=(DisplayName="MLScatter"), HideCategories=("LandscapeEditLayer", "CS Mesh Generator", "CS Mesh"))
class PCGEDITORPROCESS_API AMLScatter : public ACSLandscapeEditLayerBase
{
	GENERATED_BODY()
public:
	AMLScatter();
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="MLScatter") TObjectPtr<UMLScatterSettings> Configuration;
	/** Full horizontal size of GeneratorBounds in metres, including component scale. Auto Regenerate queues changed bounds on later ticks. */
	UPROPERTY(Transient, EditAnywhere, Category="ViewEdit", meta=(DisplayName="生成范围尺寸", Units="m", ClampMin="1", UIMin="1", Delta="16")) FVector2D GenerationSizeMeters = FVector2D(256,256);
	const UMLScatterSettings& GetSettings() const;
	/** One-time conversion of serialized legacy actor fields into a saved DataAsset. */
	UFUNCTION(BlueprintCallable, Category="MLScatter") void CopyLegacyConfiguration(UMLScatterSettings* Target) const;
	virtual ~AMLScatter() override;
	/** World-space poses; serialized independently of transient GPU buffers. */
	UPROPERTY(BlueprintReadOnly, Category="MLScatter") TArray<FMLScatterPlacement> Placements;
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="MLScatter|Search", meta=(Units="m")) float TileSize = 256;
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="MLScatter|Scheduling") int32 ActiveTiles = 0;
	/** Conservative global reservation, including jobs awaiting GPU retirement and EditLayer scratch. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="MLScatter|Scheduling", meta=(Units="MB")) float ReservedGpuMB = 0;
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="MLScatter|Scheduling", meta=(Units="MB")) float PeakGpuMB = 0;
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="MLScatter") FString Status;
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="MLScatter") bool bIsGenerating = false;
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="MLScatter") int32 PublishedRocks = 0;
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="MLScatter") int32 CompletedTiles = 0;
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="MLScatter") int32 TotalTiles = 0;
	/** Generates the tiles inside Bounds that have no result for the current box; resumes after Cancel. */
	UFUNCTION(BlueprintCallable, CallInEditor, Category="MLScatter") void Generate();
	UFUNCTION(BlueprintCallable, CallInEditor, Category="MLScatter") bool FitGenerationBoundsToLandscape();
	/** Rebuilds every tile inside Bounds, replacing their rocks. */
	UFUNCTION(BlueprintCallable, CallInEditor, Category="MLScatter") void Regenerate();
	/** Manually rebuild the box with the geometric teacher. Subsequent automatic edits use the ML policy. */
	UFUNCTION(BlueprintCallable, CallInEditor, Category="MLScatter", meta=(DisplayName="Generate Teacher Layout")) void GenerateTeacherLayout();
	UFUNCTION(BlueprintCallable, CallInEditor, Category="MLScatter") void Cancel();
	UFUNCTION(BlueprintCallable, CallInEditor, Category="MLScatter") void RefreshRocks();
	UFUNCTION(BlueprintCallable, CallInEditor, Category="MLScatter") void ClearRocks();
	/** Live rocks overlapping this 32 m Landscape-local cell, including rocks owned by neighbouring model tiles. */
	UFUNCTION(BlueprintPure, Category="MLScatter") TArray<AMLScatterRock*> GetRocksInDirtyTile(FIntPoint Cell);
	UFUNCTION(BlueprintCallable, CallInEditor, Category="MLScatter") void CleanOverlaps();
	/** Imports an unmodified row-major float32 heightfield (world cm) as a native Landscape.
	 * Size must be ComponentQuads*N+1 on each axis (63 or 127 quads); origin is the first XY sample. */
	/** Automation tests only: >= 0 replaces the model with three fixed rocks per tile (x = -96, 0, 96 m on the centre row,
	 *  the last at half size), ready after this many seconds. */
	float TestStubSeconds = -1;
	UFUNCTION(BlueprintCallable, Category="MLScatter")
	ALandscape* CreateLandscapeFromHeightfield(const FString& Float32File, FIntPoint Size, FVector Origin, float SpacingCm = 100, int32 ComponentQuads = 63);
	virtual void Tick(float DeltaSeconds) override;
	virtual bool ShouldTickIfViewportsOnly() const override { return true; }
	virtual void PostActorCreated() override;
	virtual void PostLoad() override;
	virtual void PostRegisterAllComponents() override;
	virtual void Destroyed() override;
	virtual void BeginDestroy() override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& Event) override;
	virtual void PostEditUndo() override;
	virtual bool RenderLayer(UE::Landscape::EditLayers::FRenderParams& Params, UE::Landscape::FRDGBuilderRecorder& Recorder) override;
	virtual TArray<UE::Landscape::EditLayers::FEditLayerRenderItem> GetRenderItems(const UE::Landscape::EditLayers::FMergeContext* Context) const override;
#endif
private:
	friend struct FCSPlaneDeformTestAccess;
	friend class AMLScatterRock;
	TOptional<FVector2D> RockGridOrigin;
	TMap<FIntPoint,TSet<TWeakObjectPtr<AMLScatterRock>>> RocksByDirtyTile;
	TMap<TWeakObjectPtr<AMLScatterRock>,FIntRect> CellsByRock;
	// Persisted placements can exist independently of streamed rock actors.
	TMap<FIntPoint,TSet<uint64>> PlacementCells;
	TMap<FIntPoint,TSet<uint64>> PlacementsByOwner;
	TOptional<FVector2D> PlacementGridOrigin;
	uint64 NextPlacementId=0;
	int32 IndexedPlacements=0;
	double MaxPlacementScale=0;
	void EnsurePlacementIndex();
	void AddToPlacementIndex(FMLScatterPlacement& Placement);
	FIntRect PlacementCellRange(const FMLScatterPlacement& Placement) const;
	TArray<int32> FindPlacements(const TSet<FIntPoint>& Cells) const;
	TArray<int32> FindPlacements(const FIntRect& Cells) const;
	TArray<int32> PlacementRows(const TSet<uint64>& Ids) const;
	void RemoveIndexedPlacements(const TArray<int32>& Rows);
	void EnsureRockIndex();
	void IndexRock(AMLScatterRock* Rock);
	void UnindexRock(AMLScatterRock* Rock);
	/** Legacy: rocks used to be StaticMesh components on this actor; RefreshRocks replaces them with rock actors. */
	UPROPERTY() TArray<TObjectPtr<UStaticMeshComponent>> RockComponents;
	/** GeneratorBounds as of the last Generate (zero extent: none yet); a changed box rebuilds the tiles it clips. */
	UPROPERTY() FTransform GeneratedBoundsTransform;
	UPROPERTY() FVector GeneratedBoundsExtent = FVector::ZeroVector;
	UPROPERTY() TArray<TObjectPtr<UStaticMesh>> RockMeshes;
	/** Tiles whose generation finished; automatic generation skips them until a sculpt invalidates them. */
	UPROPERTY() TArray<FIntPoint> GeneratedTiles;
	UPROPERTY() TMap<FIntPoint,FMLScatterRetainedArea> RetainedTileAreas;
	// Zero is deliberately the default for packages saved before the 256 m layout; 2 tracks GeneratedTiles.
	UPROPERTY() int32 TileLayoutVersion = 0;
	// Read legacy map settings for migration into a configuration asset; never exposed on the actor.
	UPROPERTY() float SteepSlope = 60;
	UPROPERTY() float MaxNormalAngle = 7.5f;
	UPROPERTY() float MaxTwist = 7.5f;
	UPROPERTY() float RotationStep = 3.75f;
	UPROPERTY() int32 UndergroundLayers = 8;
	UPROPERTY() float MaxMeanDeformation = 3;
	UPROPERTY() float RaisePenalty = .05f;
	UPROPERTY() float DistancePenalty = 1;
	UPROPERTY() float FlowPenalty = .5f;
	UPROPERTY() int32 MaxRocksPerTile = 64;
	UPROPERTY() int32 CandidateGroupsPerTick = 64;
	UPROPERTY() bool bPrioritizeViewport = true;
	UPROPERTY() int32 MaxConcurrentTiles = 2;
	UPROPERTY() bool bAutoRegenerate = true;
	UPROPERTY() float RaiseReductionStrength = 1;
	UPROPERTY() float FeatherSlope = 35;
	UPROPERTY() float PreserveRaise = .25f;
	UPROPERTY() float FullDecayHeight = 3;
	UPROPERTY() float OpeningRadius = 6;
	UPROPERTY() int32 ReductionIterations = 64;
	UPROPERTY() float SmoothingRadius = 3;
	UPROPERTY() float SmoothingStrength = .65f;
	UPROPERTY() int32 SmoothingIterations = 16;
	UPROPERTY() float MinCollisionOverlap = .70f;
	UPROPERTY() float MinTerrainRepeat = .85f;
	void UpgradeTileLayout();
	TSharedPtr<FCSPlaneDeformSession, ESPMode::ThreadSafe> Session;
	void SetStatus(const FString& Message);
	/** Stops in-flight work without pausing automatic generation (Cancel also pauses it). */
	void StopWork();
	void FinishCleanup();
	void AdvanceTeacherCleanup();
	bool InitializeTiles(bool bIncremental = false);
	void AdvanceInitialization(double BudgetSeconds);
	void PublishResults(struct FCSPlaneDeformTileWork& Work, int32& Budget);
	TArray<AMLScatterRock*> GetRocks() const;
	void SpawnRocks(TConstArrayView<FMLScatterPlacement> Added);
	/** Matches attached rock actors to Placements: keeps exact matches, spawns missing ones, destroys the rest. */
	void ReconcileRocks();
	void RemoveTileRocks(FIntPoint Key);
	/** World XY footprint of a 256 m Landscape-local tile. */
	FBox2D TileRect(FIntPoint Key) const;
	/** Inside GeneratorBounds in its own XY (height is ignored); the second form tests a stored box. */
	bool InBounds(const FVector& World) const;
	static bool InBox(const FTransform& Box, const FVector& Extent, const FVector& World);
	bool TileInBounds(FIntPoint Key) const;
	bool SameBounds() const;
	/** Builds the tile's 1 m window and fixed neighbours and starts its model rollout on a background task. */
	bool StartTile(struct FCSPlaneDeformTileWork& Work, FString& Error);
	/** After the task: the new rocks inside the tile core and Bounds become the tile's result. */
	bool FinishTile(struct FCSPlaneDeformTileWork& Work, FString& Error);
	void ClearTile(FIntPoint Key);
	void ClipTileToBounds(FIntPoint Key, const FTransform& PreviousBox, const FVector& PreviousExtent);
	void AppendResult(FCSPlaneDeformTileWork& Work, FMLScatterPlacement Placement);
	void DrainResults(FCSPlaneDeformTileWork& Work);
	void SyncGenerationSize();
	/** Tracks actor/component edits without starting model work in an editor property callback. */
	bool CheckBoundsChanges();
	void RefreshLoadedLandscape();
	void BindLandscapeNotifications();
	void LandscapeChanged(ALandscapeProxy* Proxy, const FLandscapeProxyComponentDataChangedParams& Change);
	void SculptObjectModified(UObject* Object);
	void SculptObjectTransacted(UObject* Object, const FTransactionObjectEvent& Event);
	void SculptTransactionChanged(const FTransactionContext& Context, ETransactionStateEventType Event);
	void UnbindLandscapeNotifications();
	void CheckLandscapeChanges();
	void QueueTile(int32 Index,bool bTeacher=false);
	void MarkRockTerrainDirty(const FMLScatterPlacement& Placement);
	void UpdateTileLandscape(const TSet<FIntPoint>& DirtyCells);
	/** Pins this Landscape's unloaded proxies under GeneratorBounds, widened by a tile and the context margin. */
	void PinBoundsLandscape();
	FVector ViewLocation() const;
	FDelegateHandle LandscapeChangedHandle;
	FDelegateHandle SculptModifiedHandle, SculptTransactedHandle;
	FDelegateHandle SculptTransactionHandle;
	FGuid SculptTransactionId;
	bool bSculptEnded = false;
	TSet<TWeakObjectPtr<UObject>> DeferredSculptObjects;
	TSet<TWeakObjectPtr<ULandscapeComponent>> DeferredLayerComponents;
	FTSTicker::FDelegateHandle EditorTickerHandle;
	bool bRestorePending = true;
	TOptional<FTransform> InitialRelativeBox;
	bool bFitAfterPlacement=false;
	void FitInitialBoxToLandscape(ALandscape* Landscape);
	FTransform ObservedBoundsTransform;
	FVector ObservedBoundsExtent = FVector::ZeroVector;
	double BoundsChangeTime = 0;
	bool bObservedBounds = false, bBoundsChangePending = false;
	// Set by Cancel/Clear Rocks: sculpt rebuilds wait for Generate, a configuration edit or a reload.
	bool bAutoPaused = false;
};
