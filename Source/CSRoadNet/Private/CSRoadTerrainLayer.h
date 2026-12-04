// The road network's hold on the terrain: a procedural edit layer of the level's Landscape ("CS2 Roads") that
// takes the ground under the ground roads to their surface, a shoulder blending it into the terrain around
// (Shaders/Private/CSRoad/CSRoadTerrain.usf). Bridges, viaducts and tunnels leave the ground alone.
//
// Rules (CityEditGpu C3, 2026-11-30; CSRoad.TerrainRoadMap 1, which becomes the default once measured):
//  - What it draws is the network's road map (CSRoadMapGpu.h), asked texel by texel on the GPU (RoadMapCS). A texel on a road's surface, or
//    within TerrainMargin of a road's outer edge, is flat at the lowest of those surfaces and edge points; past that it takes the nearest outer
//    edge's height (the lower at a tie), falling off to nothing over TerrainShoulder. Every choice is a minimum over the roads in reach, never
//    a slot's order or the grid's, so a road moved back makes the ground it made before, byte for byte, whatever slots the map gave it.
//    Bridges, viaducts and tunnels (ROADMAP_ELEVATED | ROADMAP_TUNNEL) are left out.
//  - A road point (the texel itself on a surface, the edge point in the margin and the shoulder) more than 4 m of the snapshot's above or
//    below the snapshot's terrain there leaves that texel alone: ramps CS2 does not call elevated. The road's point, not the texel's ground
//    (the user, 11-30), so that a shoulder up a slope is not cut off where the slope passes 4 m. Without a snapshot, none does.
//  - Margin + Shoulder is at most the road map's reach, 128 m (TerrainMaxReach): the properties' ClampMax, and clamped again (with a warning,
//    once) where they are read.
//  - A texel's place comes from its landscape vertex and the landscape's transform alone, so a component merges alike in any batch.
//  - The network's tick (ACSRoadNetworkActor::TickTerrain) follows the map's change log (FRoadMapGpu::ChangesSince): the components within
//    reach of where records changed (the boxes widened by Margin + Shoulder, a component's quads by one for the normals of its border) merge
//    again as soon as the landscape has landed the last ask: one ask at a time, CSRoad.TerrainMergeInterval ms apart at least. Tiles still
//    pending do not hold it up (the user, 11-30).
//  - A change of everything (a build of everything, every build of a whole network, other settings, another snapshot, the map gone) waits
//    until edits settle (no build on or asked for, none for 0.3 s; settings and a snapshot hold 0.3 s first) and merges every component; a
//    layer not drawn before merges every component at once, once the map holds a road. CSRoad.TerrainFullMerge 1 merges every component every
//    time (what the partial merge is checked against).
//  - While edits go on, the merges leave collision, navigation and foliage as they were (CSRoad.TerrainDeferCollision 1; the user, 11-30:
//    they followed only settled edits before too); once edits settle, the components merged meanwhile merge again with them. Where the
//    ground's heights and collision changed is handed on (ACSRoadNetworkActor::TakeTerrainGroundChanges: the bridge piers' ForgetGround).
//  - The terrain under the layer stays as it was, so turning the layer off (or deleting it) puts it back.
//  - The network's stat TerrainRoads counts the map's roads the layer reads (the user, 11-30: in place of TerrainPieces, the footprint's
//    ~4 m pieces, which goes with the footprint).
//
// Until then (CSRoad.TerrainRoadMap 0): each time the network builds the whole network's preview (its first build, then whenever edits
// settle) it hands the renderer the roads' footprint (MakeTerrainFootprint: ~4 m pieces of their centre lines, MainCS). When the footprint
// changed, the landscape merges again (on the GPU) the components within reach of the pieces in only one of the old and new footprints: a
// texel takes only its own merged height and the pieces whose reach covers it, so the others would come out as they are. A layer the
// renderer has not drawn before (a new one, or the first build after a load) and other settings merge every component, as does
// CSRoad.TerrainFullMerge 1 always.
#pragma once

#include "CoreMinimal.h"
#include "CSRoadMapGpu.h"
#include "LandscapeEditLayer.h"
#include "LandscapeEditLayerRenderer.h"
#include "LandscapeEditTypes.h"
#include "RenderGraphResources.h"
#include "CSRoadTerrainLayer.generated.h"

class ALandscape;
class ULandscapeComponent;
class UTexture2D;

namespace CSRoad
{
class FGraph;
struct FGpuGeometryResult;
struct FSavedNetwork;
struct FSavedTerrain;

// The ground roads' centre lines in short pieces of world space, and where to find them.
struct FTerrainFootprint
{
	// Per piece: its ends in the ground plane (cm: A.xy, B.xy), their heights (cm), and the half width it holds the
	// ground flat over (cm: the road's, sidewalks included, and the margin).
	TArray<FVector4f> Ends;
	TArray<FVector4f> Heights;
	// The pieces whose reach (half width and shoulder) may cover a square of the ground plane: square S (row-major
	// from GridOrigin) holds CellPieces[CellStart[S] .. CellStart[S + 1]).
	FVector2f GridOrigin = FVector2f::ZeroVector;
	float CellSize = 1600.0f;
	FIntPoint GridSize = FIntPoint(1, 1);
	TArray<uint32> CellStart;
	TArray<uint32> CellPieces;
	// The world ground plane the pieces reach.
	FBox2D Bounds = FBox2D(ForceInit);
	float Shoulder = 0.0f;
	// Of the pieces and the shoulder: equal hashes, the same ground.
	uint64 Hash = 0;
};

// The footprint of the ground roads of a built graph, from its GPU geometry (network space, Unity metres; Terrain:
// the snapshot's ground, or null), placed by NetworkToWorld. Margin: how far past a road's edge the ground stays
// flat; Shoulder: how far beyond it blends back (cm).
TSharedRef<const FTerrainFootprint> MakeTerrainFootprint(const FGraph& Graph, const FGpuGeometryResult& Geometry, const FSavedTerrain* Terrain, const FTransform& NetworkToWorld, float Margin,
	float Shoulder);

// Where the ground drawn can differ between two footprints of one shoulder (null: no pieces): the reach of each piece
// in only one of them, as the box the grid files it by (world cm). Pieces compare by their ends and heights (what the
// shader reads of them), bit for bit, wherever they stand in the lists.
void ChangedTerrainReach(const FTerrainFootprint* Before, const FTerrainFootprint* After, TArray<FBox2D>& OutBoxes);

// The terrain layer's settings as the network has them (CS2 Road|Terrain), Margin + Shoulder within TerrainMaxReach.
struct FTerrainLayerSettings
{
	float Influence = 1.0f;
	float HeightOffset = 0.0f;
	float Margin = 100.0f;
	float Shoulder = 800.0f;

	bool operator==(const FTerrainLayerSettings& Other) const = default;
};

// The most a road reaches into the terrain past its outer edge, Margin + Shoulder (cm): the road map's queries reach 4 cells, 128 m.
inline constexpr float TerrainMaxReach = 12800.0f;

// Whether the terrain layer follows the road map (CSRoad.TerrainRoadMap 1) rather than the whole preview's footprint.
bool TerrainLayerReadsRoadMap();

// Box (world cm) into Boxes, merged with every one it meets until it meets none; past 256 boxes, Boxes become their union.
void AddTerrainBox(TArray<FBox2D>& Boxes, FBox2D Box);

#if WITH_EDITOR
// Runs the landscape's edit layer updates until nothing is asked of it and every readback has landed in its heightmaps
// (true), or gives up after a few rounds (false).
bool LandLandscapeEdits(ALandscape& Landscape);
// Each heightmap of the landscape's components once, in the order of their first component's place (so a landscape
// is visited alike every time), every mip as merged and read back into its source.
void ForEachLandscapeHeightmap(ALandscape& Landscape, TFunctionRef<void(const UTexture2D& Heightmap, int32 Mip, const TArray64<uint8>& Data)> Visit);
#endif
}

/** A landscape edit layer drawn by a road network: the ground taken to its ground roads' surface. */
UCLASS(meta = (DisplayName = "CS2 Roads"))
class UCSRoadTerrainLayer : public ULandscapeEditLayerProcedural
{
	GENERATED_BODY()

public:
	// ULandscapeEditLayerProcedural leaves these pure virtual.
	virtual bool SupportsMultiple() const override { return true; }
	virtual bool SupportsTargetType(ELandscapeToolTargetType InType) const override { return InType == ELandscapeToolTargetType::Heightmap; }
	virtual bool NeedsPersistentTextures() const override { return false; }
	virtual FString GetDefaultName() const override { return TEXT("CS2 Roads"); }

#if WITH_EDITOR
	// The renderer of the network owning this layer.
	virtual TArray<UE::Landscape::EditLayers::FEditLayerRendererState> GetEditLayerRendererStates(const UE::Landscape::EditLayers::FMergeContext* InMergeContext) override;
#endif
};

/** What draws a network's terrain layer in the merge: the road map (Follow), or the preview's footprint, uploaded to the GPU once each (Set). */
UCLASS(Transient)
class UCSRoadTerrainRenderer : public UObject, public ILandscapeEditLayerRenderer
{
	GENERATED_BODY()

public:
	// CSRoad.TerrainRoadMap 0. The footprint drawn from now on (null: nothing), and how, as the layer InLayerGuid of InLandscape. Uploads it
	// when it is another one, and when the ground drawn changes asks the landscape to merge again what the change reaches (the file's head).
	void Set(const TSharedPtr<const CSRoad::FTerrainFootprint>& InFootprint, ALandscape* InLandscape, const FGuid& InLayerGuid, float InInfluence, float InHeightOffset);
	// Whether it draws that ground (the footprint by its hash) as asked already: the landscape need not merge again.
	bool Draws(const CSRoad::FTerrainFootprint* InFootprint, float InInfluence, float InHeightOffset) const
	{
		return !bFollowing && Footprint.IsValid() == (InFootprint != nullptr) && (!InFootprint || Footprint->Hash == InFootprint->Hash) && Influence == InInfluence && HeightOffset == InHeightOffset;
	}
	// The hash of the footprint it draws (0: none).
	uint64 GetFootprintHash() const { return Footprint ? Footprint->Hash : 0; }

	// CSRoad.TerrainRoadMap 1, game thread, every tick of the owning network (the file's head): draws InMap's ground roads (null: none) with
	// InSettings, keeping to InSnapshot's terrain (null: no departure rule), placed by InNetworkToWorld, as the layer InLayerGuid of
	// InLandscape, and asks the landscape to merge again what changed since its last ask. bSettled: no build on or asked for, none for 0.3 s.
	void Follow(const TSharedPtr<CSRoad::FRoadMapGpu>& InMap, const TSharedPtr<const CSRoad::FSavedNetwork>& InSnapshot, const FTransform& InNetworkToWorld,
		const CSRoad::FTerrainLayerSettings& InSettings, ALandscape& InLandscape, const FGuid& InLayerGuid, bool bSettled);
	// Following the map: nothing left to ask, nothing waiting for its collision or landing, the landscape up to date. Always when not.
	bool IsTerrainUpToDate() const;
	// Where the ground's heights and collision changed since the last take (world cm, merged into OutBoxes; bOutAll: anywhere). False with none.
	bool TakeGroundChanges(TArray<FBox2D>& OutBoxes, bool& bOutAll);
	// Whether it draws the map at InSerial with InSettings, asked of the landscape already.
	bool Draws(CSRoad::FRoadMapSerial InSerial, const CSRoad::FTerrainLayerSettings& InSettings) const;
	// The map's serial its asks have taken in (0: none).
	CSRoad::FRoadMapSerial GetSerial() const { return Seen; }
	// The asks it made of the landscape, and of them those of every component.
	int32 GetAsks() const { return Asks; }
	int32 GetWholeAsks() const { return WholeAsks; }
	// Tests: the components asked to merge again since ResetAsksForTest, and whether every one was; the shader's counters (texels past a
	// budget, texels left alone for a place or height not finite), read back waiting for the GPU.
	void ResetAsksForTest();
	int32 ComponentsAskedForTest() const;
	bool WholeAskedForTest() const { return bWholeAskedForTest; }
	FUintVector2 ReadStatsForTest() const;

	// The last merge it asked for: the landscape components it covered (all of them in a whole merge) of those the
	// landscape had.
	int32 GetMergedComponents() const { return MergedComponents; }
	int32 GetLandscapeComponents() const { return LandscapeComponents; }
	bool WasWholeMerge() const { return bWholeMerge; }

#if WITH_EDITOR
	virtual FString GetEditLayerRendererDebugName() const override { return TEXT("CS2 Roads"); }
	virtual void GetRendererStateInfo(const UE::Landscape::EditLayers::FMergeContext* InMergeContext, UE::Landscape::EditLayers::FEditLayerTargetTypeState& OutSupportedTargetTypeState,
		UE::Landscape::EditLayers::FEditLayerTargetTypeState& OutEnabledTargetTypeState, TArray<UE::Landscape::EditLayers::FTargetLayerGroup>& OutTargetLayerGroups) const override;
	virtual TArray<UE::Landscape::EditLayers::FEditLayerRenderItem> GetRenderItems(const UE::Landscape::EditLayers::FMergeContext* InMergeContext) const override;
	virtual UE::Landscape::EditLayers::ERenderFlags GetRenderFlags(const UE::Landscape::EditLayers::FMergeContext* InMergeContext) const override;
	virtual bool RenderLayer(UE::Landscape::EditLayers::FRenderParams& RenderParams, UE::Landscape::FRDGBuilderRecorder& RDGBuilderRecorder) override;
#endif

private:
	TSharedPtr<const CSRoad::FTerrainFootprint> Footprint;
	TWeakObjectPtr<ALandscape> Landscape;
	float Influence = 1.0f;
	float HeightOffset = 0.0f;
	// The layer it draws as (none before the first Set or Follow: what the landscape holds is not known to be its drawing).
	FGuid LayerGuid;
	int32 MergedComponents = 0;
	int32 LandscapeComponents = 0;
	bool bWholeMerge = false;

	// Following the road map (Follow), not drawing a footprint (Set).
	bool bFollowing = false;
	TWeakPtr<CSRoad::FRoadMapGpu> Map;
	TSharedPtr<const CSRoad::FSavedNetwork> Snapshot;
	FTransform NetworkToWorld;
	// The settings drawn, the map's serial taken in, the one the last partial ask took in (for the log); a whole ask made since it began
	// following as this layer.
	CSRoad::FTerrainLayerSettings Settings;
	CSRoad::FRoadMapSerial Seen = 0;
	CSRoad::FRoadMapSerial AskedSeen = 0;
	bool bDrawn = false;
	// Settings or a snapshot asked for and not drawn yet, and since when (0: none).
	CSRoad::FTerrainLayerSettings WantedSettings;
	TSharedPtr<const CSRoad::FSavedNetwork> WantedSnapshot;
	double WantedSince = 0.0;
	// To ask: every component, or those these boxes reach (world cm, widened by Margin + Shoulder).
	bool bPendingAll = false;
	TArray<FBox2D> Pending;
	// Asked without their collision: those components and the boxes, for the ask once edits settle.
	TSet<TWeakObjectPtr<ULandscapeComponent>> AwaitingCollision;
	TArray<FBox2D> AwaitingBoxes;
	// Asked with their collision, landing until the landscape has nothing left to do; then landed, until taken.
	bool bLanding = false;
	bool bLandingAll = false;
	TArray<FBox2D> Landing;
	bool bLandedAll = false;
	TArray<FBox2D> Landed;
	double LastAskSeconds = 0.0;
	int32 Asks = 0;
	int32 WholeAsks = 0;
	TSet<TWeakObjectPtr<ULandscapeComponent>> AskedForTest;
	bool bWholeAskedForTest = false;

#if WITH_EDITOR
	// Asks InLandscape to merge again where the ground drawn changes from Before to After: every component when bWhole
	// (or CSRoad.TerrainFullMerge is on), else those within reach of a piece in only one of them.
	void RequestMerge(ALandscape& InLandscape, const CSRoad::FTerrainFootprint* Before, const CSRoad::FTerrainFootprint* After, bool bWhole);
	// Following the map: every component (with collision and clients); the components within reach of Boxes, with their collision or
	// without it (then asked again once edits settle); the components merged without it, with it.
	void AskWhole(ALandscape& InLandscape, const TCHAR* Why);
	void AskComponents(ALandscape& InLandscape, const TArray<FBox2D>& Boxes, bool bCollision);
	void AskCollision(ALandscape& InLandscape);
	// The road map's pass (RoadMapCS) for a render area.
	bool RenderRoadMap(UE::Landscape::EditLayers::FRenderParams& RenderParams, UE::Landscape::FRDGBuilderRecorder& RDGBuilderRecorder);
#endif

	// The footprint's buffers, filled on the render thread by the upload Set enqueues; the merge's passes, enqueued
	// after it, register them.
	struct FGpu
	{
		TRefCountPtr<FRDGPooledBuffer> Ends;
		TRefCountPtr<FRDGPooledBuffer> Heights;
		TRefCountPtr<FRDGPooledBuffer> CellStart;
		TRefCountPtr<FRDGPooledBuffer> CellPieces;
	};
	TSharedPtr<FGpu, ESPMode::ThreadSafe> Gpu;
	// The road map pass's counters (TerrainStats: texels past a budget, texels not finite), made on the render thread the first time.
	struct FMapGpu
	{
		TRefCountPtr<FRDGPooledBuffer> Stats;
	};
	TSharedRef<FMapGpu, ESPMode::ThreadSafe> MapGpu = MakeShared<FMapGpu, ESPMode::ThreadSafe>();
};
