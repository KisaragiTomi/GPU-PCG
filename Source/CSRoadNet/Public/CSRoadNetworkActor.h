// A Cities: Skylines II road network built in UE: compositions on the CPU, then the GeometrySystem
// jobs, the composition parameters, RoadLab's junction seams and node refinement and the mesh
// deformation on the GPU, straight into a UCSMesh; the lane markings and crosswalks (RoadLab's
// decals) are instanced mesh decals laid along their curves (CSRoadDecalInstances.h). The roads are
// spline roads (ACSRoadSplineActor); a snapshot file lends its terrain, and its roads can be
// converted into spline roads (UCSRoadNetTools).
//
// The actor is the network's manager: its settings, operations and stats. What it builds goes into an
// ACSRoadNetworkContent of its own, so selecting it stays quick however big the network is.
//
// Built in tiles (bLocalUpdate), what it draws is kept by tile in three tables of its own, each with a tile size of
// its own that can change while the network stands: the road surface (RoadTiles: a tile's mesh, its Nanite bake, its
// decals), the ground's meshes (GroundMeshes) with what stands on the ground (GroundTiles), and the batch buildings
// (BuildingTiles, instances only). The first two are UCSTiledMeshSets of ComputeShaderGenerator (CSTiledMeshSet.h), which
// hold and retire tiles; a tile is a UCSMeshRenderComponent, the one class that decides whether a mesh is on screen as its
// GPU mesh or as its Nanite bake (Tiny Glade's houses use the same). Which tiles an edit dirties stays each one's own
// business (CSRoadTiles.h for the roads, a hash a tile for the buildings; for the ground, fingerprints on the GPU, its ground's and its
// props', the latter all a prop stroke changes: PropsChanged; CityEditGpu G3, CSCityGround.h). There is no manager above the network actors.
//
// Its parent, ACSGpuMeshActor (CSGpuMeshActor.h), is that of every actor whose meshes switch between GPU meshes and Nanite
// as they are edited (Tiny Glade's too): it holds the dirty flag (RequestRebuild is its RequestUpdate, run as RunUpdate once a
// tick at most), bBakeNanite, and the pacing of the tiles' freezing (GetFreezableComponents: the tiles, when building in tiles).
//
// Two rebuilds (CityEditGpu wave 8 L8; the user's choice of 2026-11-23): Rebuild() builds what changed, now, and leaves the batch buildings'
// base as it is (what C++, Python and the tests call); the details panel's Rebuild button (RebuildAndRelayout) also lays the base out again
// from the roads there are then, so a road drawn since gets plots of its own (CSCityLotsGpu.h). A stroke of the field's building maps (density,
// size, facing) is neither: the base is laid out again only where it changed, on the GPU, from the roads it was laid out from, with as many
// rows as it had (FLotsGpu::Reslot).
#pragma once

#include "CoreMinimal.h"
#include "CSCityAirBlockSettings.h"
#include "CSCityLotHintSettings.h"
#include "CSGpuMeshActor.h"
#include "Engine/EngineTypes.h"
#include "CSRoadNetworkActor.generated.h"

class ACSCityBuildingActor;
struct FCSCityManualLot;
class ACSRoadNetworkContent;
class ALandscape;
class UCSRoadTerrainRenderer;
class UCSRoadSplineComponent;
class ULevel;
class UCSGpuInstancedMeshComponent;
class UCSMesh;
class UCSMeshRenderComponent;
class UCSTiledMeshSet;
class UMaterialInterface;
class UMaterialInstanceDynamic;
class UInstancedStaticMeshComponent;
class UStaticMesh;
class UStaticMeshComponent;
struct FCSRoadNetworkPreview;
struct FCSRoadNetworkActor_SplineCache;
struct FCSRoadBuildingInputs;
struct FCSRoadNetworkActor_TileJob;
struct FCSRoadNetworkActor_WholeJob;
struct FCSRoadNetworkActor_PreviewJob;
struct FCSRoadGroundCache;
struct FCSMeshTile;
// CityEditGpu G2
struct FCSRoadGroundInputs;
// CityEditGpu G3
struct FCSRoadGroundDirty;
struct FCSRoadGroundWrite;
struct FCSRoadGroundPending;
namespace CSRoad
{
class FAssets;
class FDecalFitReadback;
// CityEditGpu wave 5 D:
class FDecalPool;
struct FDecalRoundEntry;
struct FDecalTile;
struct FGpuDecalInput;
struct FGpuRoadMeshInput;
struct FPooledGeometry;
// The road map (CSRoadMapGpu.h).
class FRoadMapGpu;
struct FRoadSpec;
struct FSavedNetwork;
struct FSavedNode;
struct FSplineRoad;
struct FSplineNetworkDiff;
class FGraph;
// The traffic's lane table on the GPU (CSRoadLanesGpu.h).
struct FLaneUpdate;
class FTileState;
struct FGpuGeometryInput;
struct FGpuGeometryResult;
struct FSavedTerrain;
}
namespace CSCity
{
struct FAirLot;
struct FLot;
struct FLotPiece;
struct FLotState;
class FFacadeGpu;
// CityEditGpu A5
struct FFacadeKitTables;
// CityEditGpu G2
struct FGroundTile;
// CityEditGpu G3
struct FGpuDirtyResult;
struct FGroundRoadUpdateStats;
// CityEditGpu wave 8 L8
class FLotsGpu;
// CityEditGpu C3 (P2)
struct FGroundRoadRowsRead;
// CityEditGpu wave 11 T
class FGroundEnclosureGpu;
// CityEditGpu wave 11 U
class FFacadePage;
struct FFacadeResidencyPlan;
// CityEditGpu wave 12 N2
class FFarView;
struct FFarViewContext;
// CityEditGpu item 15
class FFacadeShapePool;
struct FFacadeShapesOut;
struct FGroundLot;
// CityEditGpu wave 13 C13
struct FLotsLayoutRoadMap;
}
class UCSCityFacadeKit;
class UCSCityGroundKit;
// CityEditGpu wave 8 H8: the plot hints (CSCityLotHints.h).
namespace CSCity
{
class FLotHints;
class FLotsGpu;
}

USTRUCT()
struct FCSRoadSplineSettings
{
	GENERATED_BODY()

	/** Longer segments are split (0: never). */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "0", Units = "m"))
	float MaxSegmentLength = 96.0f;

	/** Segments whose heading changes by more are split (0: never). */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "0", ClampMax = "180", Units = "deg"))
	float MaxSegmentTurn = 30.0f;

	/** Segments whose ends are closer are merged into their neighbour where the point between them is a plain bend of
	 *  one spline; splits never go below it. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "0", Units = "m"))
	float MinSegmentLength = 8.0f;

	/** Spline points or compatible end-of-lane ports this close share a node. Lane ports preserve the separate
	 *  centreline anchors of roads of different widths. A road ending this close to another also joins it. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "0.01", Units = "m"))
	float SnapDistance = 1.0f;

	/** Roads crossing at most this far apart in height meet in a junction; farther, one passes over the other. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "0", Units = "m"))
	float JunctionHeight = 2.0f;

	/** Alleys are cut back this far from a main road's edge, past their own half width. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "0", Units = "m"))
	float AlleyClearance = 1.0f;
};

/** How the batch buildings take the plots along the roads. */
USTRUCT()
struct FCSCityLotSettings
{
	GENERATED_BODY()

	/** Along the road per plot, of which Gap stays free between neighbours. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "4", Units = "m"))
	float Frontage = 16.0f;

	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "0", Units = "m"))
	float Gap = 2.0f;

	/** From the road's edge to the plot, for roads that set none of their own (a custom road's "plots" in
	 *  Data/CustomRoads.json). Plots keep half of a road's setback from it. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "0", Units = "m"))
	float Setback = 3.0f;

	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "2", Units = "m"))
	float MinDepth = 10.0f;

	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "2", Units = "m"))
	float MaxDepth = 18.0f;

	/** Plots in a block the roads close in run back until FillDepth or whatever stops them sooner: halfway to the plots of
	 *  another road, a Gap short, a road or a reserved plot; their backs slant to meet corners. Plots with nothing within
	 *  FillDepth take MinDepth..MaxDepth, and a filled plot shallower than half MinDepth is left out. Off: every plot
	 *  takes MinDepth..MaxDepth and one in the way of a road or another plot is left out. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road")
	bool bFillBlocks = true;

	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "2", Units = "m", EditCondition = "bFillBlocks"))
	float FillDepth = 40.0f;

	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "1", Units = "m"))
	float MinHeight = 6.0f;

	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "1", Units = "m"))
	float MaxHeight = 24.0f;

	/** A plot narrower or shallower than this has no building: no slivers left at corners and between others. 0: no limit. A size painted with
	 *  the city field makes no plot narrower than this, 4 m or three of the widest bay of the network's kits, nor shallower unless it was drawn
	 *  so (SizeCap). */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "0", Units = "m"))
	float MinWidth = 10.0f;

	/** How many plots are left empty, drawn from their ids: the ground they leave is free for the ground props. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "0", ClampMax = "1"))
	float Vacancy = 0.0f;

	/** The widest plot the city field's building size map can paint along a road (48 m: the user's choice of 2026-12-07); a wider size painted is
	 *  taken as this. The narrowest is the least plot and a Gap, the least plot MinWidth, 4 m and three of the widest bay of the network's kit and
	 *  style kits at least (no bays with building meshes), so that a plot painted the narrowest still has three bays along its front whatever
	 *  style it takes; a size scales a plot's depth down to no less than the least plot either. Every road has room for as many plots as the
	 *  narrowest fits, fixed when the plots are laid out (the Rebuild button), so painting never adds rows. Wider plots reach further: edits near
	 *  them derive more plots again. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "4", Units = "m"))
	float SizeCap = 48.0f;

	UPROPERTY(EditAnywhere, Category = "CS2 Road")
	int32 Seed = 1;

	/** Once a road edit settles, the plots along the roads that changed are laid out again from the roads as they are now (CityEditGpu wave 9):
	 *  a road drawn gets plots of its own, one moved or reshaped is laid out along where it now is, one taken away loses its plots; the plots
	 *  along every other road stay as they were laid out. Off: only the Rebuild button lays the plots out again. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road")
	bool bReslot = true;

	/** With CSCity.LotsBaseDecoupled 0 only (CityEditGpu wave 9): plots over the blocks' interiors too, rows of them back to back along a
	 *  direction field, within InteriorReach of the roads there are when the plots are laid out (the Rebuild button). Roads and the plots along
	 *  the roads cut them (a Gap from those); they never face a road. Decoupled (the default), the base is such rows over Base Area whatever
	 *  this says: Interior Depth and Field Angle lay it out, Interior Reach and Interior Slant are not read (CSCityLotsGpu.h). So those two and
	 *  the waves below follow this tick box in the details panel, and Interior Depth and Field Angle do not. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road")
	bool bInterior = false;

	/** An interior plot's depth, the base's too (decoupled): the field's lines are 2 x (InteriorDepth + Gap) apart, a row of plots either side
	 *  of each; the facing layer's (CSCity.LotsFacingField 1, the default) InteriorDepth + Gap apart, a row on one side. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "2", Units = "m"))
	float InteriorDepth = 18.0f;

	/** Coupled, with bInterior: how far from the roads the interior plots are laid out. 0: over the terrain snapshot's playable area (without
	 *  one, the box round the roads). Decoupled: over Base Area instead. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "0", Units = "m", EditCondition = "bInterior"))
	float InteriorReach = 150.0f;

	/** The direction the interior plots follow, the base's too (decoupled): the field's (0 along +X). With CSCity.LotsFacingField 1, the
	 *  default, the plots face the way the building maps' facing is painted, and Field Angle + 90 where it is not. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (Units = "Degrees"))
	float FieldAngle = 0.0f;

	/** With CSCity.LotsFacingField 0 only: the field's parallel gentle waves, how far they swing either way (0: straight). */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "0", Units = "m", EditCondition = "bInterior"))
	float FieldWave = 40.0f;

	/** With CSCity.LotsFacingField 0 only: how long a swing of the field's waves is. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "1", Units = "m", EditCondition = "bInterior"))
	float FieldWavelength = 800.0f;

	/** Coupled, with bInterior: the steepest the back of an interior plot a road cut may slant (rise over run). 0: rectangles only, no corner
	 *  under 90 degrees. Decoupled: rectangles only. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "0", ClampMax = "1.5", EditCondition = "bInterior"))
	float InteriorSlant = 0.0f;

	/** The side of the default base box (Base Area below), a square: about 10 MiB of plots on the GPU a square kilometre. Set here, a box in
	 *  Base Area over an area is made a square of this side about its middle. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ClampMin = "50", Units = "m"))
	float BaseSide = 2000.0f;

	/** With CSCity.LotsBaseDecoupled 1 (CityEditGpu wave 12 D2): where the plots' base fills the land, roads or none (the interior plots along
	 *  the direction field above, whatever bInterior says; the roads only cut them). A box in the network's own x and y (m, the actor's
	 *  transform places it); Is Valid ticked with no area: no base (the plots along the roads as they were). Not valid, the level's first road
	 *  network is given its default box at its first build with a road and keeps it (saved with the level; neither a road edit nor Rebuild
	 *  after moves it, untick Is Valid to have it given again): a square of Base Side about its roads' middle (the middle of the 2nd to 98th
	 *  percentile of their control points each way, so that a few roads running far out of town move it but little), rounded to 10 m, moved
	 *  into the terrain snapshot's playable area if there is one (cut to it where the area is narrower). Another network lays none out, with a
	 *  warning. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road")
	FBox2D BaseArea = FBox2D(ForceInit);
};

/** The ground of one tile, written on the GPU (CSCityGround.h): what stands on it, as instances. Its mesh is the tile of the same key in the
 *  network's ground mesh set. */
USTRUCT()
struct FCSCityGroundTile
{
	GENERATED_BODY()

	/** A component per slot of the ground kit with anything in it. */
	UPROPERTY(Transient)
	TArray<TObjectPtr<UCSGpuInstancedMeshComponent>> Ground;

	TSharedPtr<CSCity::FFacadeGpu> Gpu;

	// What went into it: equal hashes, same ground (CityEditGpu G3: its ground's fingerprint on the GPU when the scan that had it written ran).
	uint64 Hash = 0;

	/** Its ground props (CSCityGroundPropsWrite.h): a component a prop of the kit's set that has any standing in the tile. */
	UPROPERTY(Transient)
	TArray<TObjectPtr<UCSGpuInstancedMeshComponent>> Props;

	TSharedPtr<CSCity::FFacadeGpu> PropGpu;

	// What its props were written from: its ground's, the set's, and the field's prop cells and building styles over the tile and the props'
	// margin round it (0: none written). CityEditGpu G3: its props' fingerprint on the GPU, as the scan that had them written found it.
	uint64 PropHash = 0;
};

/** The batch buildings of one tile: instances only, no mesh of their own. With a kit, its modules are its runs in its page's components
 *  (BuildingPages, CSCityFacade.h: CityEditGpu C7). */
USTRUCT()
struct FCSCityBuildingTile
{
	GENERATED_BODY()

	/** With BuildingMeshes: one component for each mesh standing in the tile (its page holds them too, so that they retire with it). */
	UPROPERTY(Transient)
	TArray<TObjectPtr<UCSGpuInstancedMeshComponent>> Instances;

	// What its buildings came out as: equal hashes, same buildings.
	uint64 Hash = 0;
	int32 Buildings = 0;
	// Air blocks over the street whose middle lies in it (written with its buildings).
	int32 AirBlocks = 0;
	// CityEditGpu item 15: its plots' ground floors in the network's pool (BuildingShapes): ShapeCount of them, those of its plots a write takes
	// (CSCity::FacadeTakes) in their order from ShapeFirst, in a room of ShapeRoom (a power of two; 0: none held); bShapes, written there with
	// its plots (by its kit's modules: never with whole meshes, nor without a kit).
	uint32 ShapeFirst = 0;
	uint32 ShapeRoom = 0;
	uint32 ShapeCount = 0;
	bool bShapes = false;
};

UCLASS()
class CSROADNET_API ACSRoadNetworkActor : public ACSGpuMeshActor
{
	GENERATED_BODY()

public:
	ACSRoadNetworkActor();
	virtual ~ACSRoadNetworkActor() override;
	/** Declared here so UHT does not define it in the .gen.cpp: that constructor destroys the TUniquePtr members on
	 *  unwind, and FTileState / FCSRoadNetworkPreview are incomplete there unless the unity blob happens to define them
	 *  first (C4150 once the blob order changes). Defined in the .cpp next to the destructor. */
	ACSRoadNetworkActor(FVTableHelper& Helper);

	/** Road snapshot (format cs2-road-network-v1), its heightmaps beside it; a relative path starts in the plugin's
	 *  Data/CS2Road, e.g. Palmsland/network.json. It lends its terrain; UCSRoadNetTools turns its roads into
	 *  spline roads and its terrain into a Landscape. The roads built are the spline roads: ACSRoadSplineActors hanging
	 *  under this actor (or, when it is the level's only network, every one in the level) and spline components on it. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (FilePathFilter = "json"))
	FFilePath NetworkFile;

	/** prefabs.json, raw-prefabs.json and pieces.bin. Empty: the plugin's Data/CS2Road/Prefabs, or <CS2ROADLAB>/Assets/CS2
	 *  when that environment variable names a CitiesSkylines-Road2-C# checkout. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road")
	FDirectoryPath AssetDirectory;

	/** Clamp terrain-following vertices to the snapshot's heightmaps. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road")
	bool bUseTerrain = true;

	/** Build when the actor is loaded or duplicated (the resident mesh is never saved). */
	UPROPERTY(EditAnywhere, Category = "CS2 Road")
	bool bBuildOnLoad = true;

	/** Searched for M_CS2_<NN>_<BaseColor> materials (Scripts/ImportCS2Roads.py). */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (ContentDir))
	FDirectoryPath MaterialFolder;

	/** Used for atlases with no material in MaterialFolder; null draws the engine default. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road")
	TObjectPtr<UMaterialInterface> FallbackMaterial;

	/** Lane markings, tire tracks and crosswalks: RoadLab's decals, drawn as instanced mesh decals with DecalMaterial
	 *  and the albedo and tint of each surface's M_CS2 material. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road")
	bool bBuildMarkings = true;

	/** Lays a unit strip along a lane decal's curve (Scripts/CS2Road/MakeRoadDecalMaterial.py). */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (EditCondition = "bBuildMarkings"))
	TSoftObjectPtr<UMaterialInterface> DecalMaterial;

	/** Lays a unit grid on the surface along a junction connector's or crosswalk's curve, at the heights found for it. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road", meta = (EditCondition = "bBuildMarkings"))
	TSoftObjectPtr<UMaterialInterface> FittedDecalMaterial;

	/** Draw the roads in square tiles of TileSize and, after an edit, rebuild only the tiles whose roads came out
	 *  different, or meet such a road (or a removed one) at a node. The graph and the GPU geometry still cover
	 *  the whole network, which is what tells the changed roads apart; refinement, deformation, decals and the
	 *  mesh writes run for the rebuilt tiles only. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Local Update")
	bool bLocalUpdate = false;

	/** A road belongs to the tile its curve's middle lies in. The tiles are squares of the world from its origin, along its x and y
	 *  (CSCityGrid.h), TileSize wide taken to 32 m times a power of two, the nearest (TileSizeInUse), however the network lies. Changed at
	 *  any time: the tiles of the old size stay drawn until those of the new size over them are written, a batch a tick (the ground's
	 *  tiles follow it unless given a size of their own, GroundTileSize; the batch buildings' have theirs, BuildingTileSize). Small tiles:
	 *  an edit rewrites less, more components and bakes. Large: the reverse. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Local Update", meta = (ClampMin = "32", Units = "m", EditCondition = "bLocalUpdate"))
	float TileSize = 256.0f;

	/** Road tiles, and batch building tiles, a rebuild writes at most (0: no limit). The rest wait for the next ticks, a
	 *  batch a tick, the tiles the latest edit changed first. Everything a rebuild writes goes up in one frame, and the
	 *  upload memory and pooled buffers it takes come back only after the frame: the limit bounds them. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Local Update", meta = (ClampMin = "0"))
	int32 MaxTilesPerBatch = 16;

	// bBakeNanite (the parent's, on by default here): each road tile, and each ground tile's mesh, baked into a Nanite mesh once
	// it has stood, when the network builds in tiles.

	/** Video memory the GPU meshes of the road tiles not yet baked may hold (MiB): past it, tiles wait to be built until bakes
	 *  free theirs. Counts their streams as the pools hand them out and their ray tracing BLAS. 0: no limit. Nothing is
	 *  baked while a mouse button is held (an edit dragged, a slider, the camera flown), so a long drag can fill it: the
	 *  tiles then wait for the button to come up. Bakes go nearest the camera first. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Local Update", meta = (ClampMin = "0", DisplayName = "GPU Mesh Budget (MiB)", EditCondition = "bLocalUpdate && bBakeNanite"))
	int32 GpuMeshBudget = 200;

	/** While the GPU has less video memory than this left (MiB, as its driver budgets this process, other programs' use
	 *  included), the network stops updating as edits come: no tile, road or building, is written, and nothing fails;
	 *  they wait, nearest the camera first, until memory comes back (bakes, which free it, go on). 0: never. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Local Update", meta = (ClampMin = "0", DisplayName = "Min Free Video Memory (MiB)", EditCondition = "bLocalUpdate"))
	int32 MinFreeVideoMemory = 512;

	/** After an edit, convert only the splines around the ones that changed into the network, taking the rest as the last
	 *  conversion left it; the network comes out as converting every spline makes it. Other prefab data, settings or
	 *  terrain, splines without an id of their own, or a change reaching half the splines convert them all. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Local Update")
	bool bIncrementalSplines = true;

	/** Convert every spline as well after each conversion around a change, and compare: a difference is logged with the
	 *  first value that differs, and the whole conversion used. Slow; for checking. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Local Update", meta = (EditCondition = "bIncrementalSplines"))
	bool bVerifyIncremental = false;

	/** How wide the road tiles are (m): TileSize to 32 m times a power of two. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats", meta = (Units = "m"))
	float TileSizeInUse = 0.0f;

	/** Tiles with roads. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumTiles = 0;

	/** Tiles drawn from their Nanite bake. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumNaniteTiles = 0;

	/** Road, building and ground tiles of an old tile size still drawn, until the tiles of the size as it is now are written over them. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumOldTiles = 0;

	/** What the road tiles' GPU meshes hold now, as GpuMeshBudget counts it (MiB). */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats", meta = (DisplayName = "GPU Mesh MiB"))
	float GpuMeshMiB = 0.0f;

	/** Video memory left when the network last looked (MiB; -1: unknown). Below MinFreeVideoMemory it waits. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats", meta = (DisplayName = "Free Video Memory MiB"))
	float FreeVideoMemoryMiB = -1.0f;

	/** The last update stopped for want of video memory (MinFreeVideoMemory, or the GPU mesh refusing to grow). */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	bool bWaitingForVideoMemory = false;

	/** Tiles the last rebuild wrote or removed. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 TilesRebuilt = 0;

	/** Of the tiles the last rebuild wrote or removed, those edits dirtied (the others were left by earlier batches). A
	 *  rebuild an edit made writes only those. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 EditedTilesRebuilt = 0;

	/** Road and building tiles left for the next batches. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 PendingTiles = 0;

	/** Roads drawn in the tiles the last rebuild wrote. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 RoadsRebuilt = 0;

	/** Roads the last rebuild in tiles built as a graph through the GPU geometry: those near what changed and near the
	 *  tiles it wrote (every road the first time, or after a change of settings). */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 RoadsGraphed = 0;

	/** Buildings on the batch plots (put together from BuildingKit, or BuildingMeshes), clear of the roads, of each other, of the paths and the
	 *  terraces' edges and of the plots ACSCityBuildingActors reserve. The plots are laid out and kept on the GPU (CSCityLotsGpu.h): by
	 *  default a base of rows over Lots.BaseArea where the city field's building maps are painted, facing the way they are painted, which the
	 *  roads only cut (the user's rulings of 2026-12-08 and 12-14); and a street layer along the roads, a plot fronting its road only where
	 *  the road is within 3 m of the ground it stands on. An edit derives again only the plots near it, and a plot's id, which draws its
	 *  looks, is its middle's (2026-12-07): one that does not move keeps its building. Drawn in tiles of BuildingTileSize; the GPU finds the
	 *  tiles whose buildings changed and only those are written again. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Buildings")
	bool bBatchBuildings = false;

	/** The batch buildings' tiles: a building belongs to the tile its plot's middle lies in. Squares of the world as the roads' are, this wide
	 *  taken to 32 m times a power of two, the nearest (BuildingTileSizeInUse); 256 m whatever the roads' tiles (the user's ruling of
	 *  2026-11-27: the buildings at 256 m for now); 0: as wide as the roads'. The facade pages hold CSCity.BuildingPageTiles of them a
	 *  side. Changed at any time, as TileSize. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Buildings", meta = (ClampMin = "0", Units = "m", EditCondition = "bBatchBuildings"))
	float BuildingTileSize = 256.0f;

	/** How wide the batch buildings' tiles are (m): BuildingTileSize, or TileSize, to 32 m times a power of two. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats", meta = (Units = "m"))
	float BuildingTileSizeInUse = 0.0f;

	UPROPERTY(EditAnywhere, Category = "CS2 Road|Buildings", meta = (EditCondition = "bBatchBuildings"))
	FCSCityLotSettings Lots;

	/** What the buildings are put together from: on each plot's Width by Depth rectangle, its walls, windows, door, corners,
	 *  parapet and roof tiles in bays and whole storeys (CSCityFacade.h), the front towards the road, the windows drawn from
	 *  the plot's id. A compute pass writes them as GPU instances (UCSGpuInstancedMeshComponent, per tile and slot): the
	 *  buildings make no mesh of their own. Empty: UCSCityFacadeKit::Default. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Buildings", meta = (EditCondition = "bBatchBuildings"))
	TObjectPtr<UCSCityFacadeKit> BuildingKit;

	/** The kits the city field's building styles name (ACSCityFieldActor, BuildingStyle channel): style 1 the first. Each building, and
	 *  each air block, takes the style most of the cells along its walls have (ties to the lower number) and is all that one kit;
	 *  unpainted cells, and styles past the list, leave it BuildingKit. A null entry is BuildingKit. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Buildings", meta = (EditCondition = "bBatchBuildings"))
	TArray<TObjectPtr<UCSCityFacadeKit>> StyleKits;

	/** Whole buildings in place of BuildingKit's: on each plot one of these, drawn from its id, as a GPU instance.
	 *  It faces the plot's road, with its front on the plot's near edge, shrunk as a whole until it fits and never grown,
	 *  so the plot's height does not apply. Empty: BuildingKit. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Buildings", meta = (EditCondition = "bBatchBuildings"))
	TArray<TObjectPtr<UStaticMesh>> BuildingMeshes;

	/** Which way the BuildingMeshes' fronts face in their own space, from +X towards +Y. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Buildings", meta = (EditCondition = "bBatchBuildings", Units = "deg"))
	float BuildingMeshFrontYaw = 90.0f;

	/** Boxes over the streets along the plotted roads (CSCityAirLots.h), put together from the kits as the buildings are; with a kit only. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Buildings", meta = (EditCondition = "bBatchBuildings"))
	FCSCityAirBlockSettings AirBlocks;

#if WITH_EDITORONLY_DATA
	/** Editor only (CSCityLotHints.h): near the mouse, an outline box over each batch plot, fading where it lies behind what is drawn. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Buildings", meta = (DisplayName = "Plot Hints", EditCondition = "bBatchBuildings"))
	FCSCityLotHintSettings LotHints;
#endif

	/** Ground wherever the city field's height map (its terraces, ACSCityFieldActor) is painted, and nothing else bears on its height
	 *  (CSCityGround.h): cut at the roads' surfaces, walled where its levels step and where it stands off a road's edge, written on the
	 *  GPU in squares of the world about GroundTileSize wide; the free ground between the buildings has the ground kit's props where the field's
	 *  prop layers ask (CSCityGroundProps.h). Nothing painted, no ground: Fill Ground Height Map paints the map once from the roads. With
	 *  CSCity.GroundEnclosed (on by default), unpainted ground the network's roads close in, and a band along every side of its roads that is not
	 *  closed in (GroundBandWidth), is level 0 (height 0; CSCityGroundEnclosure.h). It has no collision; its mesh is the GPU's alone until it is
	 *  baked (bBakeNanite). */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Ground", meta = (EditCondition = "bBatchBuildings"))
	bool bBuildGround = false;

	/** How far out the ground reaches from every side of a road that is not closed in (either side of a road that closes nothing in: a dead end,
	 *  an open block, a lone road; the outer side of the network's outer ring), from the road's outer edge (m; round at a dead end); unpainted
	 *  ground there reads as level 0 (CSCityGroundEnclosure.h), and Fill Ground Height Map paints no further out. 0: no band. 50 m keeps the
	 *  deepest plots on the ground (3 m setback and 40 m FillDepth, and some): make it wider for deeper plots. Only with CSCity.GroundEnclosed. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Ground", meta = (ClampMin = "0", ClampMax = "200", UIMin = "0", UIMax = "200", Units = "m", EditCondition = "bBuildGround"))
	float GroundBandWidth = 50.0f;

	/** Empty: UCSCityGroundKit::Default. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Ground", meta = (EditCondition = "bBuildGround"))
	TObjectPtr<UCSCityGroundKit> GroundKit;

	/** The ground's tiles, squares of the world from its origin: this taken to 32 m times a power of two, the nearest (CSCityGrid.h; its passes
	 *  work in 32 m cells; GroundTileSizeInUse says what it comes to). 0: from the roads' TileSize. Changed at any time, as TileSize. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Ground", meta = (ClampMin = "0", Units = "m", EditCondition = "bBuildGround"))
	float GroundTileSize = 0.0f;

	/** How wide the ground's tiles are (m): GroundTileSize, or TileSize, taken to 32 m times a power of two. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats", meta = (Units = "m"))
	float GroundTileSizeInUse = 0.0f;

	/** Ground tiles the last rebuild wrote or removed. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 GroundTilesRebuilt = 0;

	/** Ground tiles whose props the last write wrote or let go (a prop stroke's write, PropsChanged, writes nothing else). */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 GroundPropTilesRebuilt = 0;

	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumGroundTiles = 0;

	/** Ground tiles whose mesh is drawn from its Nanite bake. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumNaniteGroundTiles = 0;

	/** What the ground tiles' GPU meshes hold now (MiB): not counted against GpuMeshBudget; it comes back as they bake. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats", meta = (DisplayName = "Ground GPU Mesh MiB"))
	float GroundGpuMeshMiB = 0.0f;

	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumBuildings = 0;

	/** Air blocks over the streets (AirBlocks). */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumAirBlocks = 0;

	/** Building tiles the last rebuild wrote or removed. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 BuildingTilesRebuilt = 0;

	/** Building tiles whose plots the last rebuild laid out again: those near what changed, or all of them after the
	 *  layout's settings changed. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 BuildingTilesLaidOut = 0;

	/** CityEditGpu wave 11 U: the building tiles' pages drawn now, and those unloaded for lying far from every editor viewport (their buildings
	 *  kept on the CPU only, written again as a view comes near: CSCity.FacadeResidency). NumBuildings counts both. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumResidentBuildingPages = 0;

	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumUnloadedBuildingPages = 0;

	/** Building pages unloaded, and swapped in again, since the network was loaded (an undo that touches the network leaves them be). */
	UPROPERTY(VisibleAnywhere, Transient, NonTransactional, Category = "CS2 Road|Stats")
	int32 BuildingPagesUnloaded = 0;

	UPROPERTY(VisibleAnywhere, Transient, NonTransactional, Category = "CS2 Road|Stats")
	int32 BuildingPagesSwappedIn = 0;

	/** The building cells the last Paint Base From Roads painted to be built (density 100; those with nothing painted). */
	UPROPERTY(VisibleAnywhere, Transient, NonTransactional, Category = "CS2 Road|Stats")
	int32 BaseCellsPainted = 0;

	/** Show and animate passenger cars, simulated and drawn on the GPU (on by default: CityEditGpu C4, the game thread does no work a car).
	 *  Switching this off pauses the preview without rebuilding roads. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, BlueprintSetter = SetShowTraffic, Category = "CS2 Road|Traffic", meta = (DisplayName = "Show Traffic"))
	bool bShowTraffic = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS2 Road|Traffic", meta = (ClampMin = "0", ClampMax = "4096"))
	int32 TrafficVehicleCount = 256;

	/** Upper speed limit for the preview; junction connectors also impose a turn speed. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS2 Road|Traffic", meta = (ClampMin = "0", ClampMax = "198", Units = "km/h"))
	float TrafficSpeed = 50.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS2 Road|Traffic", meta = (ClampMin = "0.5", ClampMax = "20", Units = "m"))
	float TrafficGap = 2.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS2 Road|Traffic")
	int32 TrafficSeed = 12345;

	/** Preview signal phases for nodes marked with traffic lights. Conflict reservations always apply. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS2 Road|Traffic")
	bool bTrafficSignals = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS2 Road|Traffic")
	bool bTrafficInEditor = true;

	/** Optional +X-forward vehicle mesh, fitted to 4.2 x 1.8 x 1.5 m. Empty uses a simple body/cabin proxy (SM_TrafficBox). Give it Nanite: without,
	 *  the instanced component builds a mesh of its own for it when the traffic first shows, waiting twice for the render thread. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Traffic")
	TObjectPtr<UStaticMesh> TrafficVehicleMesh;

	UPROPERTY(EditAnywhere, Category = "CS2 Road|Traffic")
	TObjectPtr<UMaterialInterface> TrafficMaterial;

	// CityEditGpu C4: the cars' bodies and cabins, drawn from the GPU (CSRoadTrafficGpu.h) by two instanced components the traffic makes on the
	// network itself, not on its content (whose instanced components the tests take for buildings and ground); never saved, copied, selected
	// or outlined.
	UPROPERTY(Transient, DuplicateTransient, NonTransactional, TextExportTransient)
	TObjectPtr<UCSGpuInstancedMeshComponent> TrafficBodies;

	UPROPERTY(Transient, DuplicateTransient, NonTransactional, TextExportTransient)
	TObjectPtr<UCSGpuInstancedMeshComponent> TrafficCabins;

	UPROPERTY(EditAnywhere, Category = "CS2 Road|Bridge", meta = (DisplayName = "Build Bridge Piers"))
	bool bBuildBridgePiers = true;

	UPROPERTY(EditAnywhere, Category = "CS2 Road|Bridge", meta = (ClampMin = "8", ClampMax = "100", Units = "m"))
	float BridgePierSpacing = 30.0f;

	UPROPERTY(EditAnywhere, Category = "CS2 Road|Bridge", meta = (ClampMin = "1", Units = "m"))
	float BridgePierMinHeight = 3.0f;

	UPROPERTY(EditAnywhere, Category = "CS2 Road|Bridge", meta = (ClampMin = "0.5", ClampMax = "5", Units = "m"))
	float BridgePierWidth = 1.5f;

	/** Optional visible-world ground trace, falling back to snapshot terrain or local Z=0. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Bridge")
	bool bTraceBridgeGround = true;

	UPROPERTY(EditAnywhere, Category = "CS2 Road|Bridge")
	TObjectPtr<UMaterialInterface> BridgePierMaterial;

	/** Traces the ground under every bridge pier again and lays them out again on it (a landscape sculpted or a mesh placed under a bridge
	 *  since), from the road map's mirror at once. */
	UFUNCTION(CallInEditor, Category = "CS2 Road|Bridge", meta = (DisplayName = "Reground Bridge Piers"))
	void RegroundBridgePiers();

	/** Shape the level's Landscape to the ground roads (bridges, viaducts and tunnels apart) through an edit layer of
	 *  its own, "CS2 Roads": the ground under a road goes to its surface, stays flat TerrainMargin past its edge, then
	 *  blends back into the terrain over TerrainShoulder. The layer follows the network's road map, edit by edit
	 *  (CSRoadTerrainLayer.h). Off, the layer goes and the terrain is as it was. Editor only. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Terrain")
	bool bShapeTerrain = false;

	/** How far the ground under the roads goes to them: 0 not at all, 1 all the way. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Terrain", meta = (ClampMin = "0", ClampMax = "1", EditCondition = "bShapeTerrain"))
	float TerrainInfluence = 1.0f;

	/** The ground under a road this far from its surface (below it when negative). */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Terrain", meta = (Units = "cm", EditCondition = "bShapeTerrain"))
	float TerrainHeightOffset = -30.0f;

	/** How far past a road's edge (its sidewalks included) the ground stays flat. With TerrainShoulder at most 128 m (the road map's reach). */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Terrain", meta = (ClampMin = "0", ClampMax = "12800", Units = "cm", EditCondition = "bShapeTerrain"))
	float TerrainMargin = 100.0f;

	/** Over how far beyond the flat part the ground blends back into the terrain. With TerrainMargin at most 128 m (the road map's reach). */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Terrain", meta = (ClampMin = "0", ClampMax = "12800", Units = "cm", EditCondition = "bShapeTerrain"))
	float TerrainShoulder = 800.0f;

	/** Cars driving, as the GPU last told (read back once a second, without waiting). */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumTrafficVehicles = 0;

	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumTrafficLanes = 0;

	/** The existing lane builder does not yet connect roundabouts. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 UnsupportedTrafficRoundabouts = 0;

	// CityEditGpu C4
	/** The traffic's game-thread time a frame (ms) over the last second it ran: counting the steps due and handing them to the render thread
	 *  (Insights: CSRoadTraffic_Tick; CSRoad.Traffic.Log 1 logs it once a second). */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	float TrafficGameThreadMs = 0.0f;

	// CityEditGpu C4
	/** Fixed steps (1/30 s) the traffic has run since it last started afresh. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 TrafficSteps = 0;

	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumBridgePiers = 0;

	/** Candidate spans with insufficient height or no safe foundation position. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 SkippedBridgePiers = 0;

	/** Roads of the road map the terrain layer reads (bridges and tunnels among them, which it leaves out). */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 TerrainRoads = 0;

	UFUNCTION(BlueprintCallable, BlueprintSetter, Category = "CS2 Road|Traffic")
	void SetShowTraffic(bool bShow);

	UFUNCTION(CallInEditor, BlueprintCallable, Category = "CS2 Road|Traffic")
	void ResetTraffic();

	// CityEditGpu C4. Tests: the traffic's counters read back from the GPU (blocking): cars driving, cars that left the network, lane changes;
	// the fixed steps since it last started afresh; and what the game thread handed the render thread so far (commands, bytes: a step hands
	// none). False before the traffic has started.
	bool TrafficStatsForTest(int32& OutAlive, int32& OutCompleted, int32& OutTransitions, int64& OutSteps, int64& OutCommands, int64& OutBytes) const;
	// CityEditGpu C4. Tests: the traffic, its lane table and the bridge piers (CSRoadNetworkPreview.h; named for the whole network's preview
	// they were kept in); null until a build or the bridge piers make it.
	const FCSRoadNetworkPreview* PreviewForTest() const { return Preview.Get(); }

	/** The prefab of spline components that are not UCSRoadSplineComponents. */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Splines", meta = (GetOptions = "GetRoadPrefabOptions"))
	FString DefaultSplinePrefab = TEXT("Small Road");

	/** Traffic drives on the left (UCSRoadNetTools::ConvertToSplines takes it from the snapshot). */
	UPROPERTY(EditAnywhere, Category = "CS2 Road|Splines")
	bool bLeftHandTraffic = false;

	UPROPERTY(EditAnywhere, Category = "CS2 Road|Splines")
	FCSRoadSplineSettings SplineSettings;

	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumRoads = 0;

	/** Spline roads the last build took, the garages' driveways among them. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumSplines = 0;

	/** The city buildings' garages the last build found (ACSCityBuildingActor::bHasGarage), and those joined to a main road,
	 *  by a driveway or opening onto it, straight or through small roads; each building's GarageStatus says why one is not. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumGarages = 0;

	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumJoinedGarages = 0;

	/** The city streets (ACSCityStreetActor) the last build laid out with its roads, and of those how many it counts rebuilt: with a build
	 *  that waits, those that wrote their buildings again (the GPU found them changed); else every one whose layout it started, counted
	 *  before anything is back. CityEditGpu wave 13 C13: laid out once the build's road map is written (RoadMapReadyForStreets: their layouts
	 *  read the roads off the map on the GPU); until then StreetsRebuilt is 0. A build that only writes tiles still waiting leaves the streets
	 *  alone and counts none rebuilt. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumStreets = 0;

	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 StreetsRebuilt = 0;

	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumVertices = 0;

	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumTriangles = 0;

	/** Decal instances drawn: a decal takes one per CSRoad::DecalStripRows rows. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	int32 NumMarkingInstances = 0;

	/** Whole rebuild, game thread: file loads, compositions, GPU passes and the flush. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	float BuildMilliseconds = 0.0f;

	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	TArray<FString> MissingAtlases;

	/** Decal surfaces with no material in MaterialFolder (drawn with FallbackMaterial). */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	TArray<FString> MissingMarkingSurfaces;

	/** Why the last rebuild failed. When only the decals failed (say, too little VRAM), the roads are still built. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	FString LastError;

	/** Builds what changed, now (C++, Python and tests: the build an edit asks for, waited for). The batch buildings' base stays as it is: a road
	 *  drawn since has no plots of its own (RebuildAndRelayout gives it some); where the field's building maps were painted it is laid out again
	 *  there, from the roads it was laid out from (as many plots' rows as before). */
	UFUNCTION(BlueprintCallable, Category = "CS2 Road")
	void Rebuild();

	/** Rebuild, laying the batch buildings' plots out again from the roads, building maps and lot settings there are now: a road drawn since the
	 *  last layout gets plots of its own, and the roads there are now are the base's from then on (take one away and the plots stay where they
	 *  are, none coming forward onto the land it leaves, until the edit settles and the street layer is laid out again, Lots' Reslot, or this
	 *  button is pressed: the old layout never comes back); as many plots' rows as the roads there are now have room for. The details panel's
	 *  Rebuild button. */
	UFUNCTION(CallInEditor, Category = "CS2 Road", meta = (DisplayName = "Rebuild"))
	void RebuildAndRelayout();

	/** Paints the city field's height map (its terraces) once from the roads, where nothing is painted yet, at the roads' height there plus what
	 *  the field's elevation channel raises or lowers, to the nearest of the kit's levels (CSCityGround.h): with CSCity.GroundEnclosed (on by
	 *  default) the cells the ground takes as level 0 and no others, every cell the roads close in and every cell of a band (GroundBandWidth),
	 *  however far from a road (the nearest roads found within 2 km); without it every cell within the ground kit's Reach of a road. What is
	 *  painted stays; from then on the ground is the map's alone. Makes a field if the level has none. Needs only the road map (any build of the
	 *  roads), whose bridges and tunnels it leaves out. */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "CS2 Road|Ground")
	void FillGroundHeightMap();

	/** For now (CityEditGpu wave 12, the user's of 2026-12-11; CityEditGpu_Plan.md item 17: where the base lies is painted, the user's ruling of
	 *  2026-12-14: nothing painted, no base): paints, once, where the base lies from the roads there are. Over the cells the base is laid out
	 *  over (its box, Lots.BaseArea, rounded out to whole 64 m cells), every building cell with nothing painted on any of the four maps that lies
	 *  in an area the roads close in or in a band (GroundBandWidth; where Fill Ground Height Map paints the ground with CSCity.GroundEnclosed,
	 *  the enclosures made whatever it says) takes density 100 (built, as wide as with nothing painted before); the cells past them are left
	 *  unpainted (no base), what is painted stays. The base is laid out again there; nothing follows the roads after: a road moved later leaves
	 *  the cells as they are. Undoable; saved with the level. Makes a field if the level has none. */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "CS2 Road|Lots")
	void PaintBaseFromRoads();

	// UCSRoadNetTools' conversions (there, the details panel stays free of them), editor only: false or null with
	// LastError set.
	bool ConvertToSplines();
	AActor* ConvertTerrainToLandscape(UMaterialInterface* Material);

	// Rebuilds on the next tick, rediscovering inputs (settings, explicit rebuilds and sources without change notifications).
	void RequestRebuild();
	// A known spline changed or left this network. Coalesced by component, without rediscovering other splines.
	void SplineChanged(const UCSRoadSplineComponent* Spline, bool bRemoved = false);
	// What the field, a path or a terrace says over a world box has changed (ACSCityFieldActor::GroundChanged): the batch buildings and
	// the ground there are laid out and written again, the streets under it with the build; nothing for a network with neither.
	void FieldChanged(const FBox2D& Box);
	// CityLotEdit: the field's manual buildings changed over a world box (one came, went or moved there: ACSCityFieldActor::ManualLotsChanged): the
	// batch plots there are derived again (they read the table on the GPU and give way to it), the ground there written again, the streets under
	// it laid out again with the build. Nothing is laid out again from the building maps (a field's box is: FieldChanged).
	void ManualLotsChanged(const FBox2D& Box);
	// What the field's prop layers say over a world box has changed: the props of the ground tiles written already that read cells there
	// are written again, there and then, and nothing else (no rebuild, so no plot layout, and no ground). Tiles not written yet, or
	// a tile size changed since, wait for the next build, which compares every tile's prop hash.
	void PropsChanged(const FBox2D& Box);
	// Tests: each ground tile's prop hash.
	TMap<FIntPoint, uint64> GroundPropHashes() const;
	// The ground's height at a world point: the height map's (CSCityGround.h), for the field's brush; with CSCity.GroundEnclosed, where it has
	// none, 0 where the roads close the point in or a band takes it, by the CPU's twin of the enclosures from the road map's mirror as it is (no
	// wait: CSCityGroundEnclosure.h). False where the network makes no ground (bBuildGround off) or there is none.
	bool GroundHeightAt(const FVector2D& World, double& OutHeight) const;

	/** What the network has built, in an actor of its own (null before its first build). */
	UFUNCTION(BlueprintPure, Category = "CS2 Road")
	ACSRoadNetworkContent* GetContent() const { return Content; }

	// The renderer of the landscape edit layer LayerGuid, when the network shapes the terrain through it.
	UCSRoadTerrainRenderer* TerrainRendererOf(const FGuid& LayerGuid) const;
	// The terrain layer following the road map (CSRoadTerrainLayer.h). Tests: whether it has more to ask of the landscape or to land.
	bool IsTerrainPending() const;
	// Where the terrain layer changed the ground's heights and collision since the last take (world cm boxes; bOutAll: anywhere), for what
	// stands on it (the bridge piers' ForgetGround). False with nothing.
	bool TakeTerrainGroundChanges(TArray<FBox2D>& OutWorldBoxes, bool& bOutAll);
	// Tests: the snapshot the terrain layer's departure rule keeps to (null: the build's, PreviewTerrain).
	void SetTerrainSnapshotForTest(const TSharedPtr<const CSRoad::FSavedNetwork>& Snapshot) { TerrainSnapshotForTest = Snapshot; }

	// Tests: waits until every mesh write on its way has run and every decal fit has landed, and
	// draws them.
	void FinishWrites();
	// Tests: whether a build waits for the GPU between ticks (Tick ends it).
	bool IsBuilding() const;
	// Tests: whether a road changed (or the lane table was left out of step) and edits have not settled yet, or the lane resync's round trip is
	// on its way (CSRoadNetworkPreview.h). Named for the whole network's preview, made again once edits settled until CityEditGpu C3 P7.
	bool IsPreviewPending() const;
	// Tests: whether the bridge piers that follow the road map (CSRoadNetworkPreview.h) are still to be laid out for the map and the settings as
	// they are now (edits settling, or the map's mirror behind).
	bool IsBridgePiersPending() const;
	// Tests: TileLots written into one building tile as a build writes them, with no roads and no prefab data.
	void WriteBuildingTileForTest(const FIntPoint& Key, const TArray<CSCity::FLot>& TileLots);
	// CityEditGpu C7. Tests: what changes when a building tile is written (its page's landed writes of it, its whole-mesh components and
	// what they packed), by tile; its page's key; the pages (and those of a layout before, still drawn); a tile's buildings taken away as a
	// build takes them.
	TMap<FIntPoint, uint32> BuildingTileSerialsForTest() const;
	FIntPoint BuildingPageKeyForTest(const FIntPoint& Tile) const;
	int32 BuildingPagesForTest(int32* OutRetired = nullptr) const;
	void RemoveBuildingTileForTest(const FIntPoint& Key);
	// CityEditGpu wave 11 U. Tests: the building pages unloaded (by key); a page drawn now (null: none there, or unloaded); how many pages the
	// residency would unload and swap in at the next tick, as the views and the settings are now (both 0: it has settled).
	TSet<FIntPoint> UnloadedBuildingPagesForTest() const { return UnloadedBuildingPages; }
	const CSCity::FFacadePage* BuildingPageForTest(const FIntPoint& PageKey) const;
	FIntPoint BuildingResidencyMovesForTest() const;
#if WITH_EDITOR
	// CityEditGpu wave 12 N3, N4. Tests: a page's version as its far view is told it; whether a far view's visit is on its way, and its page.
	uint64 BuildingPageVersionForTest(const FIntPoint& PageKey) const { return BuildingPageVersion(PageKey); }
	bool FarVisitForTest(FIntPoint* OutPage = nullptr) const
	{
		if (OutPage) *OutPage = FarVisitPage;
		return bFarVisit;
	}
#endif
	// Tests: the spline roads (the garages' driveways after the drawn ones) and the network the last build in tiles made
	// of them; null before one.
	const TArray<CSRoad::FSplineRoad>* SplinesForTest() const { return LastSplines.Get(); }
	const CSRoad::FSavedNetwork* RoadsForTest() const { return PreviewRoads.Get(); }
	const TArray<CSRoad::FSplineRoad>& GatherSplinesForTest();
	// CityEditGpu wave 4 R: B1, the road tiles' dirty detection on the GPU (CSRoadTileFingerprint.h). Tests: what the last build in tiles did:
	// the tiles it had the GPU look at, those the list the GPU sent back named changed (by row, then column; none without a detection), the
	// GPU round trips it waited for, and the ticks it waited (none for a build that waits).
	int32 RoadTilesScannedForTest() const;
	TArray<FIntPoint> RoadDirtyTilesForTest() const;
	int32 RoadRoundTripsForTest() const;
	int32 RoadWaitTicksForTest() const;
	// Last gather: components visited, components read, full discovery (0/1).
	FIntVector SplineGatherCountsForTest() const;
	// Cached input count, inputs refreshed this build, inputs selected through dirty tiles.
	FIntVector BuildingInputCountsForTest() const;
	// The road map (CSRoadMapGpu.h): the network's roads as they are now, their junctions and the grid of both, kept on the GPU (with a
	// mirror on the CPU) for whatever has to ask where the roads are (CSRoadMap.ush); null until a build has written roads.
	const CSRoad::FRoadMapGpu* GetRoadMap() const { return RoadMap.Get(); }
	// Tests: the road map, made if there is none yet (to write synthetic roads into: FRoadMapGpu::WriteSyntheticForTest).
	CSRoad::FRoadMapGpu& EnsureRoadMapForTest() { return EnsureRoadMap(); }
	// CityEditGpu wave 13 C13 (Saved/CityEditGpu_Wave13/S/C13/design.md): the roads the city streets lay their plots out among
	// (CSCityLotsLayoutGpu.h's FLotsLayoutRoadMap): the road map with the network's prefabs' tables as they were when it was last made ready for
	// the streets (RoadMapReadyForStreets), which their layouts and air blocks read on the GPU; null until a build has written the map.
	TSharedPtr<const CSCity::FLotsLayoutRoadMap> PlotRoads() const { return StreetRoads; }
	// CityEditGpu wave 13 C13. Tests: the streets' tables made again from the road map as it is now (synthetic roads make nothing ready:
	// FRoadMapGpu::WriteSyntheticForTest); whether the streets wait for the road map; a spline's roads given no plots along them, or plots again
	// (as a garage's driveway has none: what the next build gathers of that spline changes in that alone).
	void RefillPlotRoadsForTest();
	bool IsStreetsAwaitingRoadMapForTest() const { return bStreetsAwaitRoadMap; }
	void SetSplinePlotsForTest(const UCSRoadSplineComponent* Component, bool bPlots);
	// CityEditGpu C3 P7. Tests: how many times the lane table was written whole once edits settled (CSRoadNetworkPreview.h: StartLaneResync);
	// the table marked out of step, as an update it refused leaves it (CSRoadLanesGpu.h).
	int32 LaneResyncsForTest() const { return LaneResyncs; }
	void BreakLaneTableForTest();
	// CityEditGpu A1, G3. Tests: each ground tile's hash (its ground's fingerprint on the GPU as the scan that had it written found it); how
	// many tiles the last write (not of props only) had the GPU look at (its scan's candidates); and the next write's scan made to look at every
	// tile (the fingerprints on the GPU kept).
	TMap<FIntPoint, uint64> GroundHashesForTest() const;
	int32 GroundTilesLookedAtForTest() const;
	void ForgetGroundFieldPartsForTest();
	// CityEditGpu G2. Tests: a ground tile's inputs as the last write took them, its slices of the sets kept on the GPU (bResident;
	// CSCityGroundResident.h), or as the write gathered them on the CPU before (the plots, the outlines' edges and the paths round it), with the
	// same cells and either way the road map's rows (CSCityGroundRoads.h): what the GPU's are compared with. False for a tile it wrote no ground
	// for. And how many times each kind of those inputs (CSCity::EGroundInput) was uploaded.
	bool GroundTileInputsForTest(const FIntPoint& Key, bool bResident, CSCity::FGroundTile& Out) const;
	TArray<int32> GroundInputUploadsForTest() const;
	// CityEditGpu item 15. Tests: the plots' ground floors the network's pool holds (CSCityLotShape.ush; a plot's place there is its
	// FGroundLot::Shape), read back once the GPU is idle; none without a pool.
	TArray<FUintVector4> BuildingShapesForTest() const;
	// CityEditGpu G3. Tests: the tiles the last scan of a write not of props only found the ground of changed; the ground tiles written that no
	// list from the GPU named (never any); whether a scan is on its way.
	TArray<FIntPoint> GroundDirtyTilesForTest() const;
	int32 GroundWrittenUnlistedForTest() const;
	bool IsGroundScanPendingForTest() const;

	// CityEditGpu wave 6 G6:
	// Tests (the ground's inputs kept by owner, CSCityGroundResident.h): what the last update that changed a kind of them did (Kind: a
	// CSCity::EGroundInput, any of the three); a mark, from which the updates of each kind are summed (GroundSetTotalsForTest: Kept the updates
	// that changed it, the rest summed, OutTouched the tiles they touched) and the tiles the scans of writes not of props only looked at are
	// gathered; each tile's index entries of a kind as the GPU wrote them against the CPU's tests (read back: waits for the GPU).
	CSCity::FGroundRoadUpdateStats GroundSetStatsForTest(int32 Kind) const;
	void MarkGroundForTest();
	CSCity::FGroundRoadUpdateStats GroundSetTotalsForTest(int32 Kind, TSet<FIntPoint>* OutTouched = nullptr) const;
	TSet<FIntPoint> GroundLookedAtSinceMarkForTest() const;
	bool GroundIndexForTest(int32 Kind, TMap<FIntPoint, TArray<uint32>>& OutCpu, TMap<FIntPoint, TArray<uint32>>& OutGpu) const;
	// End of CityEditGpu wave 6 G6.
	// CityEditGpu C3 (P2; CSCityGroundRoads.h). Tests: a ground tile's road rows as its write makes them from the road map, the GPU's (read back:
	// waits for it) and, with OutCpu, the CPU twin's from the map's mirror (caught up first); false without a map. Wave 11 T: with the
	// enclosures the writes bind, the twin's own made from the same mirror.
	// The tiles the map's changes had the scans of writes not of props only look at since MarkGroundForTest, and how many such writes there were;
	// the map's serial the last such write took its changes up to (0: none).
	bool GroundRoadRowsForTest(const FIntPoint& Key, CSCity::FGroundRoadRowsRead& OutGpu, CSCity::FGroundRoadRowsRead* OutCpu = nullptr) const;
	TSet<FIntPoint> GroundRoadMapTilesSinceMarkForTest() const;
	int32 GroundWritesSinceMarkForTest() const;
	uint64 GroundSeenRoadMapForTest() const;
	// CityEditGpu wave 11 T. Tests: the boxes the ground is listed over besides the painted pages (world cm: each outside's rims, each band road's
	// widened by the band and GroundTileMargin; CSCityGroundEnclosure.h), as the enclosures' last update landed told them; how many of their
	// updates have landed; the tiles the last write listed (painted, or under those boxes); whether an update is on its way or its landing has
	// not been taken yet.
	TArray<FBox2D> GroundEnclosureBoxesForTest() const;
	int32 GroundEnclosureLandingsForTest() const;
	TSet<FIntPoint> GroundListedTilesForTest() const;
	bool IsGroundEnclosurePendingForTest() const;

	// CityEditGpu wave 4 W:
	// The ground's tiles' width as the network writes them (cm; GroundTileSize, or TileSize, taken to 32 m times a power of two), which the field's
	// terrace tiles take theirs from (ACSCityFieldActor::TerraceTileCells, CSCityTerraceTiles.h).
	double GroundTileCmInUse() const { return GroundTileCm(); }

	// CityEditGpu C3 (CSCityTerraceCut.h): the road map the terraces are cut by; null where the network cuts none (no ground written by batch
	// buildings: bBatchBuildings or bBuildGround off; being destroyed; no map yet).
	const CSRoad::FRoadMapGpu* TerraceCutMap() const;
	// CityEditGpu C3: whatever the terraces' cut reads of this network changed since it was last told (its map's serial, or whether it cuts)
	// told to the fields (ACSCityFieldActor::RoadsChanged: the boxes its map logged since, or everything). At every tick's end, every build's
	// end and as it goes, and from a field's settle for tests.
	void TellTerraceCut();

	// The road prefabs of the network's asset directory (the default one without a network).
	static TArray<FString> RoadPrefabNames(const ACSRoadNetworkActor* Network);
	// A road prefab's width there (cm), 0 for none of that name.
	static double RoadWidth(const ACSRoadNetworkActor* Network, const FString& Prefab);
	// One world-space snap marker per physical driving lane at each open end.
	// Optional point indices identify each port's owning spline endpoint, even when endpoints are close together.
	static TArray<FVector> LaneSnapPoints(const UCSRoadSplineComponent* Spline, TArray<int32>* PointIndices = nullptr);
	// The level's network if it has exactly one, which also takes the level's spline roads that hang
	// under no network.
	static ACSRoadNetworkActor* LevelSplineNetwork(const ULevel* Level);
	// The network an actor of the layout (a spline road, a building, an alley region) belongs to: the
	// network it hangs under, else its level's only network.
	static ACSRoadNetworkActor* NetworkOf(const AActor* Actor);
	// The ids the network gives what it builds, from names below the level (no package or world), so the same in every session and in
	// PIE: a spline road's (CSRoad::FSplineRoad::Id; a street names the road it follows by it, its plots' group) and a building's
	// driveway (CSCity::FGarage::Id; the building's lot keeps it to find its driveway).
	static uint64 SplineId(const UActorComponent& Spline);
	static uint64 GarageId(const AActor& Building);

	UFUNCTION()
	TArray<FString> GetRoadPrefabOptions() const;

	virtual void PostRegisterAllComponents() override;
	virtual void Destroyed() override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	virtual void PostEditMove(bool bFinished) override;
#endif

	/** CityEditGpu A5: the last build left the batch buildings as they stood, for meshes its kits' attachments need are still loading; it
	 *  builds again once they are in. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "CS2 Road|Stats")
	bool bWaitingForKitMeshes = false;

protected:
	//~ ACSGpuMeshActor
	// Each tick: the content shown as the network is, tiles of old sizes let go, decal heights landed, a build waiting for the GPU
	// moved on, what waits for edits to settle (EditsSettled), traffic moved. Always ticks.
	virtual bool TickWork(float DeltaSeconds) override;
	// A rebuild asked for: one build a tick at most, none while one waits for the GPU or video memory is short, and tiles left pending
	// only when the budget has room for the next one.
	virtual bool RunUpdate() override;
	// The tiles, road and ground, the old sizes' too, when the network builds in tiles: a whole build's mesh is rewritten whole on
	// every edit and never baked.
	virtual void GetFreezableComponents(TArray<UCSMeshRenderComponent*>& OutComponents) const override;
	// Of them, those that can freeze, as the tile sets keep them (UCSTiledMeshSet::GetFreezing): a tick walks those, not every tile.
	virtual void GetFreezing(TArray<UCSMeshRenderComponent*>& OutComponents) const override;
	virtual bool HasFreezing() const override;

private:
	// Everything built, in an actor of its own (ACSRoadNetworkContent). Kept out of undo and copies: it is
	// rebuilt rather than restored.
	UPROPERTY(Transient, DuplicateTransient, NonTransactional)
	TObjectPtr<ACSRoadNetworkContent> Content;
	// The content, spawned when first asked for (null on a template or without a world).
	ACSRoadNetworkContent* EnsureContent();
	// The content gone, and with it everything the network remembers of what it built: the next build makes it
	// all again.
	void DestroyContent();
	// The content shown or hidden as the network is.
	void SyncContentVisibility();

	// The landscape edit layer the network shapes the terrain through (bShapeTerrain); a copy makes its own.
	UPROPERTY(DuplicateTransient)
	FGuid TerrainLayerGuid;

	UPROPERTY(Transient, DuplicateTransient, NonTransactional)
	TObjectPtr<UCSRoadTerrainRenderer> TerrainRenderer;

	// Every tick (CSRoadTerrainLayer.h): the terrain layer as the settings ask (editor worlds), its renderer handed the road map, the settings
	// and the snapshot; gone when bShapeTerrain is off.
	void TickTerrain();
	void RemoveTerrainLayer();
	// The layer on the level's first Landscape, made if missing, and its renderer (null: no landscape, or the layer could not be made).
	ALandscape* EnsureTerrainLayer();
	// The landscape the layer is on, as last found; one that would not take the layer (not asked again).
	TWeakObjectPtr<ALandscape> TerrainLandscape;
	TWeakObjectPtr<ALandscape> TerrainLayerRefusedBy;
	// The ground the layer changed and nothing has taken yet (TakeTerrainGroundChanges).
	TArray<FBox2D> TerrainGroundChanges;
	bool bTerrainGroundAll = false;
	TSharedPtr<const CSRoad::FSavedNetwork> TerrainSnapshotForTest;

	// The unit meshes the decal instances draw, and DecalMaterial or FittedDecalMaterial per decal
	// surface (keyed "<surface>" and "<surface>|fitted").
	UPROPERTY(Transient)
	TObjectPtr<UStaticMesh> DecalStrip;

	// By columns.
	UPROPERTY(Transient)
	TMap<int32, TObjectPtr<UStaticMesh>> DecalGrids;

	// The whole build's decals waiting for their round (the content's MarkingDecals), as a tile's DecalFits.
	TArray<TSharedPtr<CSRoad::FDecalFitReadback>> MarkingFits;

	UPROPERTY(Transient)
	TMap<FString, TObjectPtr<UMaterialInstanceDynamic>> DecalSurfaces;

	// A build went on this tick (one waiting for the GPU): no other starts until the next (RunUpdate).
	bool bBuildTicked = false;
	TArray<FBox2D> FieldBoxes;
	// CityLotEdit: the boxes the field's manual buildings changed over since the last build (ManualLotsChanged): derived again, never laid out.
	TArray<FBox2D> ManualBoxes;
	TUniquePtr<FCSRoadNetworkPreview> Preview;
	void TickPreview(float DeltaSeconds);
	void RenderTraffic();
	// CityEditGpu C3 P5: the traffic's lane table on the GPU updated as builds land, the cars on it carried over, its counts landed at once by a
	// build that waits (CSRoadNetworkPreview.h).
	void UpdateTrafficLanes(CSRoad::FLaneUpdate&& Update, bool bWait);
	// CityEditGpu C3 P6: the bridge piers that follow the road map, laid out once edits settle (CSRoadNetworkPreview.h).
	void TickBridgePiers();

	// CityEditGpu C3 P7: a road changed, or the lane table was left out of step, since edits last settled (CSRoadNetworkPreview.h): edits
	// settling looks at the lane table then (StartLaneResync). Named for the whole network's preview it marked stale until P7 took the preview
	// out, as PreviewRoads and PreviewTerrain are for what the preview was made from, and PreviewJob for its round trip.
	bool bPreviewStale = false;
	double LastBuildSeconds = 0.0;
	// The roads and nodes as last built, and the snapshot lending the terrain (null: none).
	TSharedPtr<const CSRoad::FSavedNetwork> PreviewRoads;
	TSharedPtr<const CSRoad::FSavedNetwork> PreviewTerrain;
	// Edits settled: no build on or asked for, and none for CSRoad::EditsSettleSeconds (CSRoadTiles.h). The lane resync, the street plots'
	// reslot, the road tiles left empty, the terrain layer's whole merges and deferred collision, and the bridge piers wait for it.
	bool EditsSettled() const;
	// Once edits settle, the lane table, if an update left it out of step, written whole from the network as last built: its graph and GPU
	// geometry made again, the tables left out (StartLaneResync), the round trip in PreviewJob, landed by TickLaneResync. A build that starts
	// first drops it (RunBuild). LaneResyncs: those whole writes, for the tests.
	TUniquePtr<FCSRoadNetworkActor_PreviewJob> PreviewJob;
	void StartLaneResync();
	void TickLaneResync();
	int32 LaneResyncs = 0;

	// The road surface in tiles (CSTiledMeshSet.h), by (column, row) of the world, RoadTileCm a tile (world cm): a tile's
	// component, which draws its mesh as a GPU mesh or frozen into Nanite, and its decals as the tile's companions. Kept out of undo and copies: the tiles are rebuilt outside
	// transactions, so a restored set would name components gone since.
	UPROPERTY(Transient, DuplicateTransient, NonTransactional)
	TObjectPtr<UCSTiledMeshSet> RoadTiles;

	// The ground's meshes, a tile each, by GroundTiles' keys (the instances that stand on the ground stay there).
	UPROPERTY(Transient, DuplicateTransient, NonTransactional)
	TObjectPtr<UCSTiledMeshSet> GroundMeshes;

	// Both sets made, drawing into the content as it is now (EnsureContent).
	void EnsureTileSets();
	// The tiles of old tile sizes let go where those of the size as it is now are written over them: the road tiles', the
	// ground's, the buildings'. Sets NumOldTiles.
	void ReleaseOldTiles();
	// How wide the roads', the buildings' and the ground's tiles are (cm): 32 m times a power of two each (CSCityGrid.h).
	double RoadTileCm() const;
	double BuildingTileCm() const;
	double GroundTileCm() const;

	TUniquePtr<CSRoad::FTileState> TileState;
	// The road map (CSRoadMapGpu.h): updated when a build in tiles' detection lands (AdvanceTiles), replaced by a build of everything and by a
	// whole build (FinishWholeBuild), cleared with the content; made on first use, its origin the actor's place in whole 64 m pages.
	TSharedPtr<CSRoad::FRoadMapGpu> RoadMap;
	CSRoad::FRoadMapGpu& EnsureRoadMap();
	// CityEditGpu C3: the map's serial the terraces' cut was last told of (TellTerraceCut; 0: none, or the network cut none then).
	uint64 TerraceCutTold = 0;
	// What the road tiles are made from besides the roads, as the last build in tiles found it: until a build is committed with it
	// (FTileState::Matches), every tile counts as still to be written.
	uint64 RoadSignature = 0;

	// The rebuild asked for only finishes pending tiles (no edit since): it waits until the budget has
	// room for the next tile (NextTileBytes, as the last build found it), and builds from the last
	// build's spline network (LastSplines, PreviewRoads) without gathering the splines again.
	bool bPendingOnly = false;
	bool bReuseNetwork = false;
	int64 NextTileBytes = 0;
	TSharedPtr<const TArray<CSRoad::FSplineRoad>> LastSplines;
	// NumNaniteTiles and GpuMeshMiB as the tiles stand.
	void UpdateBakeStats();
	// What the road tiles' GPU meshes hold as GpuMeshBudget counts it (UCSMeshRenderComponent::GetGpuBytes), old sizes' tiles included.
	int64 GpuMeshBytes() const;
	// What a tile of Roads roads will hold: as its last build (Known), else TrianglesPerRoad a road.
	static int64 EstimateTileBytes(const FCSMeshTile* Known, int32 Roads, double TrianglesPerRoad);
	// GpuMeshBudget in bytes; MAX_int64 when it does not apply.
	int64 GpuMeshBudgetBytes() const;
	// Whether writing Bytes more would leave less video memory than MinFreeVideoMemory: FreeVideoMemoryMiB, read again
	// at most every quarter second, less what tiles took since (VideoMemoryTaken). False when unknown or not applying.
	bool VideoMemoryShort(int64 Bytes);
	double VideoMemorySeconds = -1.0;
	int64 VideoMemoryTaken = 0;

	// Where one road mesh goes, and what it took. With Decals (over the road mesh input), the same
	// graph finds the heights their connectors and crosswalks lie at: Fit, unless the decals have none.
	struct FMeshTargets
	{
		// Draws the mesh, and keeps it (UCSMeshRenderComponent's latest mesh): the content's for a whole build, a tile's.
		UCSMeshRenderComponent* Road = nullptr;
		const CSRoad::FGpuDecalInput* Decals = nullptr;
		// The mesh input and Decals held for an edit that does not wait for the render thread
		// (EditMeshAsync), which keeps them until it has run. Unset: the edit waits (EditMeshSync).
		TSharedPtr<const CSRoad::FGpuRoadMeshInput> SharedMesh;
		TSharedPtr<const CSRoad::FGpuDecalInput> SharedDecals;
		TSharedPtr<CSRoad::FDecalFitReadback> Fit;
		double AllocationMs = 0.0;
		double RoadMs = 0.0;
		// The GPU mesh refused to grow for want of video memory: nothing of the mesh was changed.
		bool bRefused = false;
		// Written without waiting: on its way, drawn by its component once it has landed. Else it was written there and then.
		bool bQueued = false;
	};

	FString ResolveAssetDirectory() const;
	FString ResolveNetworkFile() const;
	// The spline roads this network builds, in its space (Unity metres). A road spline that has not
	// changed since the last time (SplineCache) is taken as read then.
	TSharedPtr<TArray<CSRoad::FSplineRoad>> GatherSplines();
	TUniquePtr<FCSRoadNetworkActor_SplineCache> SplineCache;
	// The city buildings' garages joined to the main roads among Splines (or, none in reach, to small roads): a driveway
	// spline for each that needs one, after the drawn ones (CSCityGarage). Sets NumGarages, NumJoinedGarages and the
	// buildings' GarageStatus; those on small roads count once CheckGarageReach finds the way on to a main road.
	void AddGarageRoads(TArray<CSRoad::FSplineRoad>& Splines, CSRoad::FAssets& Assets);
	// A garage joined to a small road, waiting for the network: its building, and the spline its way starts on (the
	// driveway's, or the small road's when it opens onto it).
	struct FGarageOnSmallRoad
	{
		TWeakObjectPtr<ACSCityBuildingActor> Building;
		// CityLotEdit: or a manual building's (its id; its status in ManualGarageStatus).
		int64 ManualId = 0;
		uint64 Start = 0;
	};
	TArray<FGarageOnSmallRoad> GaragesOnSmallRoads;
	// CityLotEdit: what became of the garages of the field's manual buildings this network joins (CSCityManualLot.h's GarageNetwork), by id, as
	// a building placed by hand's GarageStatus says it.
	TMap<int64, FString> ManualGarageStatus;
public:
	// Tests: a manual building's garage status (empty: none).
	FString ManualGarageStatusForTest(int64 Id) const { return ManualGarageStatus.FindRef(Id); }
private:
	// For each of those, whether the network built from Splines leads from it to a main road; counts it joined and says
	// which road in its GarageStatus, or that none.
	void CheckGarageReach(const TArray<CSRoad::FSplineRoad>& Splines, const TArray<CSRoad::FRoadSpec>& Roads);
	// Rebuild's work. bWait: every GPU round trip waited for. Else (Tick) a build waits for the GPU a tick
	// at a time (TileJob, WholeJob) and writes its meshes without waiting for the render thread.
	void RunBuild(bool bWait);
	// What a build that ended leaves: its error, the stats, the next build its pending tiles ask for.
	void EndBuild(bool bBuilt, const FString& Error, double Milliseconds);
	bool BuildRoads(bool bWait, FString& OutError);
	// BuildRoads in tiles, from sub-graphs of the roads near what changed (CSRoadTiles.h): Job's stages
	// run until it ends (false on error) or, not waiting, until it waits for the GPU.
	bool AdvanceTiles(FCSRoadNetworkActor_TileJob& Job, FString& OutError);
	// The build in tiles waiting for the GPU between ticks.
	TUniquePtr<FCSRoadNetworkActor_TileJob> TileJob;
	// A whole build (not in tiles) once its refinement counts and geometry have landed: the road map, the lane table, the mesh and the decals.
	bool FinishWholeBuild(FCSRoadNetworkActor_WholeJob& Job, FString& OutError);
	// The whole build waiting for the GPU between ticks.
	TUniquePtr<FCSRoadNetworkActor_WholeJob> WholeJob;
	// Records the road mesh into the target, on the build's geometry when SharedGeometry holds it (else the graph
	// runs it again): with SharedMesh without waiting (UCSMeshRenderComponent::WriteAsync, which draws it once it has
	// landed), else allocating and editing it there and then.
	bool WriteMeshes(const CSRoad::FGpuGeometryInput& Geometry, const CSRoad::FPooledGeometry& SharedGeometry, const CSRoad::FGpuRoadMeshInput& MeshInput,
		const TMap<FString, UMaterialInterface*>& ByBaseColor, const CSRoad::FAssets& Assets, FMeshTargets& Targets, FString& OutError);
	// CityEditGpu B3: decals written with the road mesh (Fit, WriteMeshes', null when the decals have no fitted grid) wait in Fits for the
	// round that draws them into their tile's rows of the decal pool (TickAllDecalFits; CSRoadDecalInstances.h).
	void DrawDecals(const CSRoad::FGpuDecalInput& Decals, const TSharedPtr<CSRoad::FDecalFitReadback>& Fit, TArray<TSharedPtr<CSRoad::FDecalFitReadback>>& Fits);
	// The latest of Fits into the round, Tile's (those before it go); false when none waits.
	bool TickDecalFits(TArray<TSharedPtr<CSRoad::FDecalFitReadback>>& Fits, TSharedPtr<CSRoad::FDecalTile>& Tile, TArray<CSRoad::FDecalRoundEntry>& Round);
	// Draws every tile's latest decals, and the whole build's, in one round (FDecalPool::Flush): a GPU graph after the road meshes' that fits
	// and writes them all; hides what tiles gave up when nothing waits. Each tick, and FinishWrites.
	void TickAllDecalFits();
	// Runs the mesh writes still on their way to the end (their game-thread ends included): every network's and
	// city building's (CSMeshWrite::LandMeshWrites).
	void LandWrites();
	// DecalMaterial and FittedDecalMaterial with the albedo and tint of each of the decals' surfaces'
	// M_CS2 materials, made now for when the decals draw (MissingMarkingSurfaces: those without). CityEditGpu B3: before a tile's road mesh
	// is written, it also gives Decals the place its graph leaves the receivers in for the round (FGpuDecalInput::Gathered).
	void ResolveDecalMaterials(CSRoad::FGpuDecalInput& Decals, const TMap<FString, UMaterialInterface*>& ByBaseColor, const CSRoad::FAssets& Assets);
	// As resolved for a surface; null when it could not be.
	UMaterialInterface* DecalSurfaceMaterial(const FString& Surface, bool bFitted) const;
	// A tile's (or the whole build's) decals gone: its rows handed back to the pool, hidden with the next round (the name is from when they
	// were components of their own).
	static void DestroyComponents(TSharedPtr<CSRoad::FDecalTile>& Tile);

	// CityEditGpu wave 5 D: the decals on the GPU (B3, CSRoadDecalInstances.h).
public:
	// Tests: every decal instance drawn, read back from the GPU (waits for it): its material's path, renderer priority, origin and size
	// (world cm) and its floats (CSRoadDecalInstances.h DecalData); and the decal pool's components and the pages it has made.
	struct FDecalForTest
	{
		FString Material;
		int32 Priority = 0;
		FVector Origin = FVector::ZeroVector;
		FVector Size = FVector::ZeroVector;
		TArray<float> Data;
	};
	TArray<FDecalForTest> DecalInstancesForTest();
	int32 DecalComponentsForTest() const;
	int32 DecalPagesMadeForTest() const;
	const TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>& DecalComponents() const { return MarkingComponents; }
private:
	// The decal pool (the content's: made again with it) and its components, made on the network itself, not on its content (whose
	// instanced components the tests take for buildings and ground), as the traffic's; never saved, copied, selected or outlined.
	TSharedPtr<CSRoad::FDecalPool> DecalPool;
	UPROPERTY(Transient, DuplicateTransient, NonTransactional, TextExportTransient)
	TArray<TObjectPtr<UCSGpuInstancedMeshComponent>> MarkingComponents;
	// The pool for the content as it is (made, or made again for new content); null without content.
	CSRoad::FDecalPool* EnsureDecalPool();
	// The pool and its components gone (markings off, nothing drawn).
	void ResetDecalPool();
	// End of CityEditGpu wave 5 D.
	// The tile and the component its road mesh is drawn by (as a GPU mesh, or frozen), made when it first gets roads.
	FCSMeshTile& EnsureTile(const FIntPoint& Key);
	void RemoveTile(const FIntPoint& Key);
	// Every tile gone and forgotten (building whole again, or the settings changed under them).
	void ClearTiles();
	// What the tiles' meshes depend on besides the roads.
	uint64 TileSignature(bool bLeftHand) const;
	// Where the camera is (CameraLocation) in tiles TileCm wide of the world (fractional): the tiles waiting to be written go nearest
	// it first.
	bool TileFocus(double TileCm, FVector2D& OutFocus) const;

	// By (column, row) of the world, BuildingTileCm a tile.
	UPROPERTY(Transient, NonTransactional)
	TMap<FIntPoint, FCSCityBuildingTile> BuildingTiles;
	// CityEditGpu item 15 (2026-12-14): the plots' ground floors as the building tiles' writes draw them (CSCityFacade.h's FFacadeShapePool),
	// which the ground props keep off and face; each tile's room in it (FCSCityBuildingTile::ShapeFirst), handed out by size, a power of two
	// (BuildingShapesFree: the rooms let go, by size; BuildingShapesEnd: past the last handed out). Plain members: kept out of undo, copies
	// and saves (a copy writes its tiles anew).
	TSharedPtr<CSCity::FFacadeShapePool, ESPMode::ThreadSafe> BuildingShapes;
	TArray<TArray<uint32>> BuildingShapesFree;
	uint32 BuildingShapesEnd = 0;
	// A tile's plots' ground floors to be written with them (bModules: by its kit's modules): its room held, another taken as they need (let
	// go: none to write), and the ground told to look again round them (AddGroundChange).
	CSCity::FFacadeShapesOut HoldBuildingShapes(FCSCityBuildingTile& Tile, const TArray<const CSCity::FLot*>& TileLots, bool bModules);
	void FreeBuildingShapes(FCSCityBuildingTile& Tile);
	// Every room let go, and the pool (the tiles gone with them).
	void ResetBuildingShapes();
	// An unloaded page's tile (nothing of it drawn): its plots' ground floors written all the same, as its page's write would draw them.
	void WriteBuildingTileShapes(const FIntPoint& Key, FCSCityBuildingTile& Tile, const TArray<const CSCity::FLot*>& TileLots,
		TConstArrayView<TSharedRef<const CSCity::FFacadeKitTables>> Kits, bool bMeshes);
	// What a building tile's plots are to the ground: CSCity::GroundLot each, with its ground floor's place where the tile has them written.
	void GroundLotsOf(const FIntPoint& Key, TConstArrayView<CSCity::FLot> TileLots, TArray<CSCity::FGroundLot>& Out) const;
	// What a building page's rows are relative to: its middle (world, unturned), at the network's height (BuildingPageFor).
	FVector BuildingPageOrigin(const FIntPoint& PageKey, double TileCm) const;
	// The size BuildingTiles are of (cm; 0: none yet).
	double BuildingTilesCm = 0.0;

	// CityEditGpu C7: the building tiles' pages (CSCityFacade.h), BuildingPageTilesInUse x BuildingPageTilesInUse tiles each, a set's tile
	// a page (its Host the page, its Companions the page's components and the whole-mesh instances of its tiles). The page size is
	// CSCity.BuildingPageTiles as the tiles were last laid out anew (2: 512 m squares of the world with the tiles at their 256 m); a page of
	// a layout before stays drawn until the new pages over it have landed (ReleaseOldTiles). A page keeps the world origin it was made with,
	// its middle: the network moved, its tiles are written again (the layout's signature holds the placement) relative to it, as floats
	// (about 0.06 cm off with the network 10 km away: CSCityFacade.h). Kept out of undo and copies, as RoadTiles.
	UPROPERTY(Transient, DuplicateTransient, NonTransactional)
	TObjectPtr<UCSTiledMeshSet> BuildingPages;
	int32 BuildingPageTilesInUse = 0;
	// The tiles laid out anew for TileCm: every page there is retires, and the page size is taken from the CVar.
	void SyncBuildingPages(double TileCm);
	// The page a building tile is in, and its key; null without content. While there is no page (nor one retired), the set is made and the
	// page size taken as SyncBuildingPages does.
	FCSMeshTile* BuildingPageFor(const FIntPoint& Tile, FIntPoint* OutPageKey = nullptr);
	// A page's companions: its components and its tiles' whole-mesh instances.
	void SyncPageCompanions(const FIntPoint& PageKey);
	// A tile's buildings gone: its whole-mesh instances destroyed, its runs taken out of its page (the page goes with its last).
	void DestroyBuildingTile(const FIntPoint& Key, FCSCityBuildingTile& Tile);
	// The set made and the page size taken (SyncBuildingPages) while there is no page, none retired and none unloaded.
	void EnsureBuildingPages(double TileCm);

	// CityEditGpu wave 11 U (CSCityFacade.h, "Residency"): the pages unloaded, by key (of BuildingPageTilesInUse, as the set's): nothing of them
	// drawn or held on the GPU, their tiles kept on the CPU only (WritePendingBuildingTiles) until they swap in. Being in the set is what makes
	// a page unloaded; only a swap-in takes it out (or the pages laid out anew, or the content gone). And the swap-ins not landed yet, with the
	// frame each was decided in (logged as they land: the swap-in's latency). Plain members: kept out of undo, copies and saves.
	TSet<FIntPoint> UnloadedBuildingPages;
	TMap<FIntPoint, uint64> SwappingInPages;
	// A page's square of the world (cm).
	FBox2D BuildingPageBox(const FIntPoint& PageKey) const;
	// What the residency would do now (CSCity::PlanFacadeResidency): the pages drawn and those unloaded that still have tiles, weighed by how
	// far they lie from the views; with none (or the residency off, or whole meshes), every unloaded page comes back.
	CSCity::FFacadeResidencyPlan PlanBuildingResidency() const;
	// Each tick: the plan carried out (pages swap in only once the plots have settled), the unloaded pages' pending tiles kept on the CPU and
	// those swapped in written, a batch at most.
	void TickBuildingResidency();
	// A page's components destroyed and its rows let go now; its tiles kept on the CPU only from then on. CityEditGpu wave 12 N3: with the far
	// view on, it may wait for its far view instead (FFarView::Unloading), and goes later (TickFarView).
	void UnloadBuildingPage(const FIntPoint& PageKey);
	// What UnloadBuildingPage does once a page goes: its components destroyed, its rows let go, the page unloaded (bCounted: counted in
	// BuildingPagesUnloaded; a far view's visit given back is not).
	void ReleaseBuildingPage(const FIntPoint& PageKey, bool bCounted);
	// An unloaded page's tiles pending again, to be written from the plots as they stand (no scan: all of them), each keeping its fingerprint.
	bool SwapInBuildingPage(const FIntPoint& PageKey);
	// CityEditGpu wave 12 N3, N4: whether the plan leaves a drawn page out (one waiting for its far view, the page a far view's visit writes).
	bool BuildingPageHeldBack(const FIntPoint& PageKey) const;
#if WITH_EDITOR
	// CityEditGpu wave 12 N2 (CSCityFarView.h): the unloaded pages' far views, made while CSCity.FarView is on; null otherwise, and the residency
	// then does what it did before. A plain member: kept out of undo, copies and saves.
	TUniquePtr<CSCity::FFarView> FarView;
	// Each tick, after the swap-ins that landed and before the residency's moves: made, told how the pages stand, or let go with everything it
	// made (CSCity.FarView 0, the residency off: a visit given up first). N3, N4: then the visit followed, and the pages waiting for their far
	// views asked about, those that may go released; how many.
	int32 TickFarView();
	// What the far view is told of the network: its content, the pages' size and partition, whether it is updating or short of video memory.
	CSCity::FFarViewContext FarViewContext();
	// What lays the pages out: their size and the network's placement (a key stands for another square once it changes).
	uint64 BuildingPagePartition() const;
	// A page's version: what its building tiles came out as (each one's Hash, kept up while it is unloaded), in a fixed order; 0 when a tile's is
	// not known (a scan whose list could not be read).
	uint64 BuildingPageVersion(const FIntPoint& PageKey) const;
	// N3, N4. Whether a page has nothing of it on its way (none of its writes, none of its tiles pending); whether a view is within the
	// residency's radius of it (or none at all, or the residency would not unload: every page drawn then); whether any of its tiles has
	// buildings.
	bool BuildingPageSettled(const FIntPoint& PageKey) const;
	bool BuildingPageNear(const FIntPoint& PageKey) const;
	bool BuildingPageHasTiles(const FIntPoint& PageKey) const;
	// N4 (CSCityFarView.h, visits): the nearest unloaded page whose far view is not of what it is now written hidden, when the network is idle
	// (its plots settled, nothing pending or swapping in, nothing the residency does this tick) and the far view lets one start; then followed
	// each tick (FollowFarViewVisit) until it lands (baked, unloaded again), a view comes near (its swap-in from then on), or it goes. The page,
	// and the partition it was started in. Plain members.
	bool StartFarViewVisit();
	void FollowFarViewVisit(const CSCity::FFarViewContext& Context);
	bool bFarVisit = false;
	FIntPoint FarVisitPage = FIntPoint::ZeroValue;
	uint64 FarVisitPartition = 0;
#endif

	// By the ground's own (column, row): GroundTileCm squares of the world.
	UPROPERTY(Transient, NonTransactional)
	TMap<FIntPoint, FCSCityGroundTile> GroundTiles;

	// The ground tiles the last write left for later, and whether that list is of the tile size as it is now (else every tile is
	// still to be written).
	TSet<FIntPoint> PendingGroundTiles;
	bool bGroundTilesListed = false;

	// Building tiles whose buildings changed but were left for a later batch.
	int32 PendingBuildingTiles = 0;

	// What the batch buildings' tiles hold now and still have to write (the CPU's plots, made from what the GPU gave back), and the inputs
	// they are made from.
	TUniquePtr<CSCity::FLotState> LotState;
	TUniquePtr<FCSRoadBuildingInputs> BuildingInputs;

	// CityEditGpu wave 4 L: the batch buildings' plots on the GPU (CityEditGpu C1, scheme one; CSCityLotsGpu.h has the rules): the base laid
	// out on the GPU (wave 8 L8), the plots near an edit derived again on the GPU, the building tiles its fingerprints find changed written from
	// what came back.
	struct FLotsGpuState;
	TUniquePtr<FLotsGpuState> LotsGpu;
	// Set while BuildBatchBuildings runs: what lands then is its to finish (no ground written, no build asked for, from the landing).
	bool bLotsBuilding = false;
	// CityEditGpu wave 8 L8: the next build lays the base out again from what the network has then (RebuildAndRelayout).
	bool bRelayoutLots = false;
	// A layout, a derive or a scan landed (game thread): the layouts, derives and scans whose halves are back taken in the order they were
	// started (a new base's rows listed, every plot of it derived and every tile looked at), the plots that came back put in, the tiles found
	// changed written (a batch at most). StateId: the state they were started for.
	void LandLots(uint32 StateId);
	// A derive of the base's rows Rows and a scan of the building tiles Scanned, started with the latest build's inputs, landing on LandLots
	// in the order they were started; bBase: the derive of every plot of a new base (its tiles count as written once it lands). bObstacles:
	// what changed of the obstacles goes up even with nothing to derive or scan.
	void StartLotsWork(TArray<int32>&& Rows, bool bBase, TSet<FIntPoint>&& Scanned, bool bObstacles);
	// Every plot of a new base whose rows are back, derived, and every base tile's neighbourhood, every building tile and every pending one
	// looked at; bEveryRow: every row, those with no plot too (their pieces go: a relayout's rows read back whole, FLotsGpu::Relist).
	void StartBaseDerive(bool bEveryRow = false);
	// CityEditGpu wave 8 L8: the base laid out again where the building maps changed (the boxes kept for it, FLotsGpu::Reslot), once its rows
	// are back and no relayout is on its way; landing on LandLots, which derives the rows that changed again. CityEditGpu wave 9 L8: StartReslot
	// (once edits settle, Lots.bReslot) lays out again the street plots of the anchors that came and went since, the boxes kept with them.
	void StartRelayout();
	void StartReslot();
	void StartLotsRelayout(bool bReslot);
	// A batch of the tiles found changed and not written yet, nearest the camera first, written from the plots as they came back and the air
	// blocks the scan laid out for them (CityEditGpu C2). Returns how many are left.
	int32 WritePendingBuildingTiles();
	// The ground, once no building tile is left to write and no plots are on their way (it goes by what stands).
	void WriteGroundAfterLots();
	// CityEditGpu C3 (P2; CSCityGround.h): a build that may change the roads holds the ground's write back until its road
	// map is updated (AwaitRoadMapForGround as it starts its buildings; RoadMapReadyForGround once the map is updated, a whole build's or a
	// batch's, and as any build ends), so that an edit writes the ground once, with the roads as they are; bGroundDeferred: one was held back.
	bool bGroundAwaitsRoadMap = false;
	bool bGroundDeferred = false;
	void AwaitRoadMapForGround();
	void RoadMapReadyForGround();
	// CityEditGpu P8 (CSCityLotsGpu.h, what the CPU does per edit): a build that may change the roads starts its plots'
	// derives and building dirty tile scans once its road map is written (AwaitRoadMapForLots as it starts its buildings; RoadMapReadyForLots
	// where the map is written: a batch's update, a whole build's replace, the splines making no road), so that the buildings follow the roads
	// as the map has them and an edit scans once (the user, 2026-12-03: the buildings wait for the roads, no second scan after the map). What
	// starts meanwhile is held in LotsGpu and started as one, landed there if the build letting it go waits (bWait); a build that fails before
	// its map leaves the wait to the next one that writes it. While it waits no reslot starts and the ground is not written.
	bool bLotsAwaitRoadMap = false;
	void AwaitRoadMapForLots(const CSRoad::FSplineNetworkDiff* Diff);
	void RoadMapReadyForLots(bool bWait);
	// CityEditGpu wave 13 C13 (Saved/CityEditGpu_Wave13/S/C13/design.md 4.4, 4.5): the city streets read their roads off the road map (PlotRoads),
	// so a build that may change the roads lays them out once its map is written: UpdateStreets marks them waiting as the build starts its
	// buildings (every build but one that only writes what is still pending, whatever changed: a whole build replaces the map, flags and all, and
	// one in tiles always comes to its batch stage); RoadMapReadyForStreets, where the map is written (before RoadMapReadyForLots: the batch
	// buildings keep out of the streets' plots), makes the streets' tables again from the map and lays every street out (LayOutStreets); with
	// bWait their layouts are back before it returns and, when one wrote and there are batch buildings, those are laid out again with the build's
	// splines and network (Splines, Network: the reserved plots that changed are what is new to them), its held work joining what waits for the
	// map. A build that fails before its map leaves the wait to the next one that writes it. A street's own edits never wait (they read the map
	// as it is); one made while a build waits is laid out again when the map is ready. StreetRoads: what PlotRoads gives.
	bool bStreetsAwaitRoadMap = false;
	TSharedPtr<const CSCity::FLotsLayoutRoadMap> StreetRoads;
	void RoadMapReadyForStreets(bool bWait, const TArray<CSRoad::FSplineRoad>* Splines, const TSharedPtr<const CSRoad::FSavedNetwork>& Network, CSRoad::FAssets& Assets,
		const CSRoad::FSavedTerrain* Terrain);
	// The streets' tables made again from the road map as it is now (PlotRoads; null with no map).
	void RefillStreetRoads(CSRoad::FAssets& Assets);
	// Every street of this network laid out again in name order with the roads as PlotRoads has them (with bWait, back before it returns),
	// NumStreets and StreetsRebuilt counted.
	void LayOutStreets(bool bWait);
public:
	// CityEditGpu wave 4 L. Tests: every plot standing in the building tiles (as written, by id); the base as the GPU holds it (read back: waits
	// for the GPU); how many times the base was laid out; the base plots the last build derived again; whether plots or tiles are still to land.
	TArray<CSCity::FLot> LotsForTest() const;
	TArray<CSCity::FLot> BaseLotsForTest() const;
	int32 LotBasesForTest() const;
	int32 LotsDerivedForTest() const;
	bool IsLotsPendingForTest() const;
	// CityEditGpu wave 8 L8. Tests: how many times this base was laid out again where the building maps changed, the rows those times changed in
	// all, and the candidate plots this base's layout and relayouts left out at the layout's limits (none in a sound layout).
	FIntVector LotRelayoutsForTest() const;
	// CityEditGpu wave 9 L8. Tests: the interior layer's plots (CSCityLotsInterior.h), by id: as the base has them (read back: waits for the
	// GPU), or as they came back from the derives (their pieces). The street layer's reslots there were, whether one is to come (anchors came or
	// went since), and one now as a settled edit starts it, landed.
	TArray<CSCity::FLot> InteriorLotsForTest(bool bBase) const;
	int32 LotReslotsForTest() const;
	bool IsReslotPendingForTest() const;
	void ReslotLotsForTest();
	// CityEditGpu P8. Tests: (1 while the plots wait for the road map, the rows held, the tiles held); (the derives and scans started, the holds
	// let go); the road map's serial when the last one started (0: none); every base plot derived again and every tile looked at, landed, with
	// BuildingTilesRebuilt counted from 0 (a tile written then is one an edit missed).
	FIntVector LotsHeldForTest() const;
	FIntPoint LotsStartsForTest() const;
	uint64 LotsStartSerialForTest() const;
	void RederiveAllLotsForTest();
	// CityEditGpu P8 step 2. Tests: the prefabs' clearances the plots read the road map with (CSCityLotsGpu.h's FLotsRoadSource, by the map's
	// prefab id); the plots the derives kept as the base has them, too many roads round them (a prefab past the table among them), since the
	// plots' state was made.
	TArray<FVector4f> LotsClearanceForTest() const;
	int32 LotsOverflowsForTest() const;
	// CityEditGpu wave 8 L8: the batch buildings' plots on the GPU as they are now (CSCityLotsGpu.h: the rows, the current set, the base tiles'
	// bounds), for what reads them on the GPU (wave 8 H8's outlines); null with none (no batch buildings, no content). A new base is a new one.
	const CSCity::FLotsGpu* CurrentLotsGpu() const;
	// CityLotEdit (CSCityLotHandles.h): a batch plot standing now (its id, as the current set and the tiles written have it) as a manual building
	// (CSCityManualLot.h), with the look this network gives it: its plot, its building's box and seat, its seed (its id's), this network's kit and
	// style kits. False: no plot of that id stands (or it is an air block's).
	bool ManualLotOf(uint64 LotId, FCSCityManualLot& Out) const;
	// CityEditGpu C2. Tests: every air block in the building tiles (as written, by id); those the last scan with air blocks listed.
	TArray<CSCity::FAirLot> AirLotsForTest() const;
	int32 AirListedForTest() const;
	// CityBitmapLayout_Plan.md step 1. Tests: every row's pieces as the derives last gave them back (its row, in the rows' order; a row's in
	// their order; City.LotCells compares a row's before and after).
	TArray<TPair<int32, CSCity::FLotPiece>> LotPiecesForTest() const;
	// CityBitmapLayout_Plan.md step 1. Tests: the plots' drawn shapes (CSCityLotCells.h): the pool replaced by Words and base rows PlotRows
	// given the shapes at Refs (CSCity::FLotsGpu::AttachCellsForTest; a derive after reads them); the pool as the GPU holds it (read back:
	// waits for the GPU). Nothing, and none, with no plots on the GPU.
	void AttachLotCellsForTest(TArray<uint32>&& Words, TConstArrayView<int32> PlotRows, TConstArrayView<uint32> Refs);
	TArray<uint32> LotCellsForTest() const;
private:

	// The batch buildings along the roads as built (Roads, the network's space). The plots face the segments of Splines. CityEditGpu wave 4 L:
	// the base is laid out when there is none or what it is made from changed; otherwise the plots within reach of what changed are derived
	// again on the GPU, and the tiles whose fingerprints changed written when that lands.
	void BuildBatchBuildings(const TArray<CSRoad::FSplineRoad>& Splines, const TSharedPtr<const CSRoad::FSavedNetwork>& Network, CSRoad::FAssets& Assets, const CSRoad::FSavedTerrain* Terrain, const CSRoad::FSplineNetworkDiff* Diff);
	// The city streets that are this network's, counted (NumStreets; StreetsRebuilt 0) and marked to wait for the road map this build writes
	// (CityEditGpu wave 13 C13: they are laid out there, RoadMapReadyForStreets, before the batch buildings that keep out of them take the
	// reserved plots that changed; with none, only their tables are made again there).
	void UpdateStreets();
	void ClearBuildingTiles();
	void ClearGroundTiles();
	// What a prop stroke's write takes again of the last ground write (PropsChanged): the blocks the city keeps, the tile size.
	TSharedPtr<FCSRoadGroundCache> GroundCache;
	// Brings the ground's tiles up to date with the roads, the plots and the field (CityEditGpu G3: whether a tile changed is the GPU's to
	// say): makes its inputs on the GPU what they now are, removes the tiles no longer on the map, starts a scan of the tiles the changes may
	// have reached (GroundScanLanded writes those it finds changed) and writes, a batch at most, nearest the camera first, those earlier scans
	// found changed. Returns how many are left for a later build (not those a scan on its way looks at again). A tile's props are written
	// with its ground, and on their own where only what they read changed (the prop layers, the building styles, the kit's prop set).
	// PropsOnly: the props of the tiles written already that read cells in that box, and nothing else: no ground, none removed
	// (PropsChanged). The camera (nearest first) is asked when the writes go (CameraLocation).
	int32 WriteGroundTiles(const TArray<TArray<FVector2D>>& Reserved, const FBox2D* PropsOnly = nullptr);
	// BuildingMeshes that are set.
	TArray<UStaticMesh*> ResolveBuildingMeshes() const;
	// BuildingKit, else the default one.
	UCSCityFacadeKit* ResolveBuildingKit() const;
	// The tile's components as TileLots stand: instances of Meshes, one a plot, or without any, the modules of Kits (the kit's tables, then a
	// style kit's a bank, CSCity::FindKitBanks; none: no kit) on their way: drawn once the GPU write has landed.
	void WriteBuildingTile(const FIntPoint& Key, FCSCityBuildingTile& Tile, const TArray<const CSCity::FLot*>& TileLots, const TArray<const CSCity::FAirLot*>& TileAir,
		TConstArrayView<TSharedRef<const CSCity::FFacadeKitTables>> Kits, const TArray<UStaticMesh*>& Meshes);
	// StyleKits as WriteFacade takes them.
	TArray<const UCSCityFacadeKit*> ResolveStyleKits() const;

	// CityEditGpu A1: the boxes of what changed in the field, a terrace or a path since the last ground write (FieldChanged), whose tiles that
	// write's scan looks at (WriteGroundTiles). They go with the ground. CityEditGpu item 15: and round the plots of the building tiles written
	// (HoldBuildingShapes).
	TArray<FBox2D> GroundFieldBoxes;
	// One more of them: a great many (a long wait for the ground: its building tiles pending) as one round them all.
	void AddGroundChange(const FBox2D& Box);

	// CityEditGpu G2: the ground's inputs kept on the GPU (CSCityGroundResident.h), each changed only where what it is made from changed (by
	// owner: CityEditGpu G3, wave 6 G6), which every ground tile written takes its slices of (WriteGroundTiles). They go with the ground.
	TUniquePtr<FCSRoadGroundInputs> GroundInputs;

	// CityEditGpu G3: the ground's dirty detection on the GPU (CSCityGpuDirty.h, CSCityGroundFingerprint.h): each tile's last fingerprints in
	// a table there, the scans on their way, the tiles found changed and not written yet. It goes with the ground.
	TUniquePtr<FCSRoadGroundDirty> GroundDirty;
	// A scan's list landed (game thread): the tiles it found changed, still on the map, are written (a batch at most; the rest by the next
	// build), with Write, what the write that started it took. DirtyId: the dirty state it was started for.
	void GroundScanLanded(CSCity::FGpuDirtyResult&& Result, const TSharedRef<FCSRoadGroundWrite>& Write, uint32 DirtyId, bool bPropsOnly);
	// CityEditGpu wave 11 T: a watch on the enclosures' updates (CSCityGroundEnclosure.h) until those enqueued are back, a GPU write like any other
	// (FinishWrites waits for it). Its landing (game thread) takes them: the boxes they tell the ground is listed over, the flips' widened by the
	// band into GroundFieldBoxes, and the ground written again when either changed. DirtyId, Enclosure: what it was started for.
	void WatchGroundEnclosure();
	void GroundEnclosureLanded(uint32 DirtyId, const CSCity::FGroundEnclosureGpu* Enclosure);
	// The tiles found changed (PendingGroundTiles) that no scan on its way looks at again: written with Write, nearest the camera first, a
	// batch at most of those whose ground changed (none of those with bPropsOnly). How many are left for later.
	int32 WriteGroundPending(const FCSRoadGroundWrite& Write, bool bPropsOnly);
	// One tile written as What says (its ground, its props), from Write.
	void WriteGroundTile(const FIntPoint& Key, const FCSRoadGroundPending& What, const FCSRoadGroundWrite& Write);

	// CityEditGpu wave 8 H8: the editor's plot hints (CSCityLotHints.h): an outline box over each batch plot near the mouse, drawn by one instanced
	// component made on the network itself (never saved, copied or undone), its rows written on the GPU from the plots' current set whenever
	// plots land (UpdateLotHints, from LandLots: fitted to a whole layout at its first landing, the hints' one wait), the mouse and the settings
	// written into its custom primitive data each tick (TickLotHints, from TickWork, which also lets it go when there is nothing to show).
#if WITH_EDITORONLY_DATA
	UPROPERTY(Transient, DuplicateTransient, NonTransactional, TextExportTransient)
	TObjectPtr<UCSGpuInstancedMeshComponent> LotHintComponent;
	TSharedPtr<CSCity::FLotHints> LotHintState;
#endif
#if WITH_EDITOR
	void UpdateLotHints(const CSCity::FLotsGpu* Lots);
	void TickLotHints(const CSCity::FLotsGpu* Lots);
public:
	// Tests: the hints' component (null: none); a cursor taken in place of the mouse's (bValid false: the mouse's again); how many times the
	// cursor was written into it and rows handed to it (each handover a wait); the boxes its rows hold; the hints' state (null: none), with the
	// pick past the cap: where it measured from, its writes and their last report (CSCityLotHints.h).
	UCSGpuInstancedMeshComponent* LotHintsForTest() const;
	void SetLotHintCursorForTest(bool bValid, const FVector& Camera = FVector::ZeroVector, const FVector& Ray = FVector(0.0, 0.0, -1.0));
	int32 LotHintCursorWritesForTest() const;
	int32 LotHintHandoversForTest() const;
	int32 LotHintCapacityForTest() const;
	const CSCity::FLotHints* LotHintStateForTest() const;
#endif
};
