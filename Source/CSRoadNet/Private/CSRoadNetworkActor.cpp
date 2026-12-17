#include "CSRoadNetworkActor.h"

#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "CSCityAirLots.h"
#include "CSCityAirLotsGpu.h"
#include "CSCityBuildingActor.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
// CityEditGpu wave 11 U
#include "CSCityFacadeResidency.h"
// CityEditGpu wave 12 N2
#include "CSCityFarView.h"
#include "Async/ParallelFor.h"
#include "CSCityFieldActor.h"
// CityEditGpu wave 12 (PaintBaseFromRoads)
#include "CSCityFieldBuildingMaps.h"
#include "CSCityGpuWrite.h"
#include "CSCityGrid.h"
#include "CSCityGround.h"
#include "CSCityGroundPropsWrite.h"
#include "CSCityGroundResident.h"
// CityEditGpu C3 (P2)
#include "CSCityGroundRoads.h"
// CityEditGpu wave 11 T
#include "CSCityGroundEnclosure.h"
// CityEditGpu G3
#include "CSCityGpuDirty.h"
#include "CSCityGroundFingerprint.h"
#include "CSCityFieldProps.h"
#include "CSCityTerraceGpu.h"
#include "CSCityTerrace.h"
#include "CSCityGarage.h"
#include "CSCityLayout.h"
// CityEditGpu wave 4 L
#include "CSCityLotsGpu.h"
#include "CSCityLotsInterior.h"
#include "CSCityStreetActor.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSGpuMemoryBudget.h"
#include "CSGpuMeshTypes.h"
#include "CSMesh.h"
#include "CSMeshOps.h"
#include "CSMeshRenderComponent.h"
#include "CSRoadDecalInstances.h"
#include "CSRoadGpuDecals.h"
#include "CSRoadGpuMesh.h"
#include "CSRoadMapGpu.h"
#include "CSMeshWrite.h"
#include "CSRoadNet.h"
#include "CSRoadNetworkContent.h"
#include "CSRoadNetworkFile.h"
#include "CSRoadNetworkPreview.h"
#include "CSRoadSplineActor.h"
#include "CSRoadSplineNetwork.h"
#include "CSRoadTerrainLayer.h"
#include "CSRoadTiles.h"
// CityEditGpu wave 4 R
#include "CSRoadTileFingerprint.h"
#include "CSTiledMeshSet.h"
#include "Components/SplineComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "EngineUtils.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformTime.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Hash/xxhash.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "DynamicRHI.h"
#include "HAL/IConsoleManager.h"
#include "RenderingThread.h"
#include "RenderTimer.h"
#include "RHICommandList.h"
#if WITH_EDITOR
#include "Editor.h"
#include "Landscape.h"
#include "LandscapeInfo.h"
#include "ScopedTransaction.h"
#endif

// What a prop stroke's write takes again of the last ground write (PropsChanged), and the tests' gathering (GroundTileInputsForTest): the blocks
// the city keeps, and the tile size it was made with.
struct FCSRoadGroundCache
{
	TArray<TArray<FVector2D>> Reserved;
	double TileCm = 0.0;
};

// CityEditGpu G2: the ground's inputs kept on the GPU (CSCityGroundResident.h), and the sets the last write took.
struct FCSRoadGroundInputs
{
	CSCity::FGroundInputsResident Resident;
	TSharedPtr<const CSCity::FGroundInputsSnapshot> Written;
};

// CityEditGpu G3: what a write of ground tiles takes, as the write that started the scan found it (WriteGroundTiles): the kit, the props' set,
// the inputs kept on the GPU, the field's terraces and their copy on the GPU, the tile size. The scan hashed the same copies.
struct FCSRoadGroundWrite
{
	TWeakObjectPtr<UCSCityGroundKit> Kit;
	CSCity::FGroundPropTable PropTable;
	bool bProps = false;
	TSharedPtr<const CSCity::FGroundInputsSnapshot> Inputs;
	TWeakObjectPtr<const ACSCityFieldActor> Terraced;
	double TerraceStep = 75.0;
	TSharedPtr<CSCity::FTerraceFieldGpu> Terraces;
	double TileCm = 0.0;
	// CityEditGpu C3 (P2): the ground's roads, the road map's data (null: none yet; CSCityGroundRoads.h), and the room the tiles' rows start
	// with, told what they found.
	TSharedPtr<const CSRoad::FRoadMapGpuData> RoadMap;
	TSharedPtr<CSCity::FGroundRoadRoom> RoadRoom;
	// CityEditGpu wave 11 T: the network's enclosures the rows bind (FCSRoadGroundDirty::Enclosure; null: none).
	TSharedPtr<CSCity::FGroundEnclosureGpu, ESPMode::ThreadSafe> Enclosure;
	// CityEditGpu item 15: the network's plots' ground floors (ACSRoadNetworkActor::BuildingShapes; null: none), which the props read.
	TSharedPtr<CSCity::FFacadeShapePool, ESPMode::ThreadSafe> LotShapes;
};

// CityEditGpu G3: a ground tile a scan found changed and not written yet: its ground, its props; its window's lowest and highest levels (its
// bounds); the fingerprints it was found with, which the tile is told by once written (GroundHashesForTest, GroundPropHashes).
struct FCSRoadGroundPending
{
	bool bGround = false;
	bool bProps = false;
	int16 Low = CSCity::TerraceNone;
	int16 High = CSCity::TerraceNone;
	uint64 GroundPrint = 0;
	uint64 PropPrint = 0;
};

// CityEditGpu G3: the ground's dirty detection on the GPU (CSCityGpuDirty.h, CSCityGroundFingerprint.h; WriteGroundTiles): each tile's last
// fingerprints (its ground and its props) in a table on the GPU, the tiles the scans on their way look at, those found changed and not written
// yet, and what the last scan was made with (the seeds, the field, the tile size).
struct FCSRoadGroundDirty
{
	FCSRoadGroundDirty() : Id(++Made), Table(CSCity::GroundLanes, TEXT("CSCityGround.Fingerprints")) {}

	// Told from any other a network had: a scan started for another lands on nothing.
	const uint32 Id;
	CSCity::FGpuDirtyTable Table;
	// Each tile the scans on their way look at, and how many of them do.
	TMap<FIntPoint, int32> Scanning;
	// The tiles found changed, not written yet (PendingGroundTiles holds their keys).
	TMap<FIntPoint, FCSRoadGroundPending> Pending;
	// The tiles there are, as the last write listed them: where the height map is painted, and (CityEditGpu wave 11 T) under the boxes of the
	// enclosures and bands (EnclosureBoxes).
	TSet<FIntPoint> Listed;
	// The next scan looks at every tile: none yet, or told to (ForgetGroundFieldPartsForTest), or a prop stroke's write saw the edges or the
	// plots made again; and the tiles the roads changed in that such a write saw.
	bool bAll = true;
	TSet<FIntPoint> Deferred;
	uint64 GroundSeed = 0;
	uint64 PropSeed = 0;
	TWeakObjectPtr<const ACSCityFieldActor> Field;
	double TileCm = 0.0;
	// What the last write took, for what is written after it without a scan.
	TSharedPtr<FCSRoadGroundWrite> Write;
	// Tests: the candidates of the last scan a write not of props only started; the tiles the last such scan found the ground of changed; the
	// ground tiles written that no list from the GPU named (none ever should be).
	int32 Looked = 0;
	TArray<FIntPoint> LastDirty;
	int32 WrittenUnlisted = 0;
	// CityEditGpu wave 6 G6. Tests: every tile the scans of writes not of props only looked at since MarkGroundForTest.
	TSet<FIntPoint> LookedSinceMark;
	// CityEditGpu C3 (P2): the road map's serial the last write not of props only took its changes up to (0: none: every tile); the room the
	// tiles' road rows start with, raised as their writes find more (CSCityGroundRoads.h). Tests: the tiles the map's changes had the scans look
	// at since MarkGroundForTest.
	CSRoad::FRoadMapSerial SeenRoadMap = 0;
	TSharedRef<CSCity::FGroundRoadRoom> RoadRoom = MakeShared<CSCity::FGroundRoadRoom>();
	TSet<FIntPoint> RoadMapTilesSinceMark;
	// CityEditGpu wave 11 T: the network's enclosures (CSCityGroundEnclosure.h), with CSCity.GroundEnclosed on and a road map; made for the
	// band asked for (GroundBandWidth), made again when it changes; gone with the ground.
	TSharedPtr<CSCity::FGroundEnclosureGpu, ESPMode::ThreadSafe> Enclosure;
	// Their updates (WriteGroundTiles, GroundEnclosureLanded): the road map's serial the last one enqueued was made from; the boxes the ground is
	// listed over besides the painted pages, as the last landed told them (world cm: each outside's rims, each band road's widened by the band
	// and GroundTileMargin); the watch's owner (a GPU write's: one on its way at the most) and how many have landed (an enclosure's first tells
	// no flips: the write that made it had every tile looked at, its seed another).
	CSRoad::FRoadMapSerial EnclosureQueued = 0;
	TArray<FBox2D> EnclosureBoxes;
	TSharedRef<CSCity::FFacadeGpu> EnclosureWatch = MakeShared<CSCity::FFacadeGpu>();
	int32 EnclosureLandings = 0;
	// Their CPU twin for GroundHeightAt (CSCityGroundEnclosure.h), from the road map's mirror at TwinSerial, and the rows of the tile last asked
	// about (TwinKey, TwinTileCm; 0: none) as its write makes them (CSCityGroundRoads.h).
	TUniquePtr<CSCity::FGroundEnclosureCpu> Twin;
	CSRoad::FRoadMapSerial TwinSerial = 0;
	FIntPoint TwinKey = FIntPoint::ZeroValue;
	double TwinTileCm = 0.0;
	CSCity::FGroundRoadRowsRead TwinRows;
	// Tests: the writes not of props only since MarkGroundForTest.
	int32 WritesSinceMark = 0;

	static inline uint32 Made = 0;
};

// Persistent building inputs. Content keys cancel remove/add pairs for unchanged curves, while
// reference counts preserve coincident inputs. Tiles select their inputs without scanning the city.
struct FCSRoadBuildingInputs
{
	enum class EInput : uint8 { Anchor, Road, Reserved };
	struct FInput
	{
		EInput Kind = EInput::Road;
		uint64 Key = 0;
		FIntRect Tiles;
		FVector3d Curve[4];
		double HalfWidth = 0.0;
		double Setback = 0.0;
		double Frontage = -1.0;
		uint64 LineId = 0;
		uint64 Group = 0;
		bool bZoned = true;
		CSCity::FPolygon Plot;
		// A reserved plot's: a street's (in the base) or a building's placed by hand (cut only, never in the base; CSCityLotsGpu.h).
		CSCity::ELotsReserved ReservedKind = CSCity::ELotsReserved::Street;
		CSCity::FRoadLine Line;
		int32 References = 0;
	};
	TMap<uint64, FInput> Inputs;
	TMap<FIntPoint, TSet<uint64>> ByTile;
	TMap<uint64, TArray<uint64>> Anchors;
	TSet<uint64> NoPlots;
	TArray<uint64> Reservations;
	TSharedPtr<const CSRoad::FSavedNetwork> Network;
	int32 Refreshed = 0;
	int32 Selected = 0;
};

FIntVector ACSRoadNetworkActor::BuildingInputCountsForTest() const
{
	return BuildingInputs ? FIntVector(BuildingInputs->Inputs.Num(), BuildingInputs->Refreshed, BuildingInputs->Selected) : FIntVector::ZeroValue;
}

// CityEditGpu wave 4 L: the batch buildings' plots on the GPU as the network keeps them (CSCityLotsGpu.h): the base's buffers and obstacles
// (Plots), the building tiles' fingerprints on the GPU (Table), what came back of each base plot and the tiles its pieces are in, the derives and
// scans on their way (landing in the order they were started), the tiles found changed and not written yet with their fingerprints, and what the
// writes take (the latest build's). It goes with the batch buildings and with the content.
struct ACSRoadNetworkActor::FLotsGpuState
{
	FLotsGpuState() : Id(++Made), Table(CSCity::LotsLanes, TEXT("CSCityLots.Fingerprints")) {}

	// A derive and the scan started with it, each half filled in as it lands; or a new base's layout (CityEditGpu wave 8 L8: bLayout, its rows'
	// tiles in LaidOut, no scan), or part of it laid out again (LaidOut.bPartial) or its rows read back whole (FLotsGpu::Relist).
	struct FJoin
	{
		TSharedPtr<CSCity::FLotsGpu> Plots;
		bool bBase = false;
		bool bLayout = false;
		bool bRelist = false;
		bool bAir = false;
		bool bPieces = false;
		bool bDirty = false;
		CSCity::FLotsDerived Pieces;
		CSCity::FLotsLaidOut LaidOut;
		CSCity::FGpuDirtyResult Dirty;
	};
	// What derives and scans are started with: the latest build's (a new base's derive of every plot starts when its layout lands, not in a build).
	struct FIssue
	{
		TSharedPtr<CSCity::FTerraceFieldGpu> Terraces;
		double TerraceStep = 75.0;
		TSharedPtr<CSCity::FBuildingMapsGpu> BuildingMaps;
		double StoreyHeight = 400.0;
		TSharedPtr<CSCity::FFacadeFieldGpu> Field;
		CSCity::FLotsTileFrame Frame;
		CSCity::FLotsGpuSettings GpuSettings;
		// The widest a plot can be along its road (the frontage, or the building maps' widest size; cm).
		double Widest = 0.0;
		// CityEditGpu wave 12 D1 (CSCityLotsGpu.h, Seat): whether the derives seat their pieces, and how far past a box the road map logged the
		// plots it bears on lie (cm, as far as past what changed in a build: its DeriveReach).
		bool bSeat = false;
		double DeriveReach = 0.0;
	};

	// Told from any other a network had: what lands for another lands on nothing.
	const uint32 Id;
	CSCity::FGpuDirtyTable Table;
	TSharedPtr<CSCity::FLotsGpu> Plots;
	// What the base was laid out from (BuildBatchBuildings' signature), whether there is one, whether its plots are back; whether its layout is
	// on its way (until its rows land nothing is derived: every plot is, then, with what changed meanwhile).
	uint64 BaseKey = 0;
	bool bBase = false;
	bool bBaseLanded = false;
	bool bLayingOut = false;
	// CityEditGpu wave 8 L8: where the building maps changed and the base is not laid out again yet (world boxes: those of the builds while its
	// layout or a relayout is on its way, StartRelayout); whether a relayout is on its way; whether the base or a relayout read building maps
	// (with none ever, a field box lays nothing out again); tests: relayouts landed, the rows they changed in all, candidates left out at limits.
	TArray<FBox2D> RelayoutBoxes;
	bool bRelayingOut = false;
	bool bMapsLaid = false;
	int32 Relayouts = 0;
	int32 RelaidRows = 0;
	int32 LayoutDropped = 0;
	FIssue Issue;
	uint64 WriteSeed = 0;
	// CityEditGpu wave 8 L8: the kit's storey the plots' heights were derived with (the building maps' storeys times it).
	double StoreyHeight = 0.0;
	// CityBitmapLayout_Plan.md step 2: where a write of the plots' buildings finds their drawn shapes (FLot::Cells): the plots' pool, in the
	// storey their heights were derived with (none: no plots, every building put together as ever).
	CSCity::FFacadeCellsIn Cells() const
	{
		return Plots ? Plots->CellsSource(StoreyHeight > 0.0 ? StoreyHeight : Issue.StoreyHeight) : CSCity::FFacadeCellsIn();
	}
	// CityEditGpu wave 12 D1: whether the plots were derived seated (CSCity.LotsSeatInDerive as the last build had it); the road map's serial
	// the last seated derive started at (its change log since then: StartLotsWork).
	bool bSeated = false;
	uint64 SeatSeen = 0;
	// CityEditGpu wave 12 D2 (CSCityLotsGpu.h, Decoupled): the ground the derives seat on (the snapshot's terrain, the kit's plinth, kept while
	// they are the same) and its key (0: not decoupled); another derives every base plot again.
	CSCity::FLotsLayoutPlace SeatGround;
	uint64 GroundKey = 0;
	TArray<TArray<CSCity::FLotPiece, TInlineAllocator<CSCity::LotPieces>>> Current;
	TMap<FIntPoint, TArray<int32>> ByTile;
	TArray<TSharedRef<FJoin>> Joins;
	TMap<FIntPoint, uint64> Pending;
	TArray<TSharedRef<const CSCity::FFacadeKitTables>> KitBanks;
	bool bAir = false;
	CSCity::FAirLotSettings AirSettings;
	// CityEditGpu C2 (CSCityAirLotsGpu.h): the anchors on the GPU while there are air blocks; the blocks a scan listed for a tile it found changed,
	// until the tile is written; those each tile was written with.
	TUniquePtr<CSCity::FAirAnchorTable> AirTable;
	TMap<FIntPoint, TArray<CSCity::FAirLot>> PendingAir;
	TMap<FIntPoint, TArray<CSCity::FAirLot>> TileAir;
	// Tests: the blocks the last scan with them listed (in every tile it looked at).
	int32 AirListed = 0;
	FTransform NetworkToWorld = FTransform::Identity;
	double TileCm = 0.0;
	TArray<CSCity::FPolygon> Reserved;
	// CityEditGpu wave 9 L8: how many base tiles round a street plot's the interior plots its pieces can cut lie (CSRoadNetworkActor_InteriorRing).
	int32 InteriorRing = 0;
	// CityEditGpu wave 12 D6a-3 (CSCityLotsGpu.h, Projected): whether the base is projected (decoupled with CSCity.LotsProjectToRoads and a base
	// over an area, as the last build had them: it has no street layer); and how many base tiles round those whose rows a change derives again
	// lie the rows derived again after them: projected, those whose stage 2 reads a record that may have changed (FLotsGpu::ProjectRing), else
	// the interior plots the street plots derived again cut (InteriorRing).
	bool bProjected = false;
	int32 DeriveRing() const { return bProjected && Plots ? Plots->ProjectRing() : InteriorRing; }
	// CityEditGpu wave 9 L8: what the street layer is laid out again from at its next reslot (StartLotsRelayout): the anchors that came and went
	// since (by input key).
	TSet<uint64> ReslotCame;
	TSet<uint64> ReslotGone;
	// Tests and the log: bases laid out, base plots the last build derived again, plots kept as the base had them for too many obstacles;
	// CityEditGpu wave 9 L8: the street layer's reslots.
	int32 BaseLayouts = 0;
	int32 Reslots = 0;
	int32 LastDerived = 0;
	int32 Overflows = 0;
	// CityEditGpu P8: the derives and scans that came while the plots wait for the road map (bLotsAwaitRoadMap), merged
	// into one: their rows and tiles (each once, in the order they came), whether a derive of every plot of the base and changed obstacles are
	// among them; bWork: something to start (RoadMapReadyForLots starts it). Step 2: a new base's layout that reads the map (its base pass and
	// R0), made and not started, and its join (in Joins already).
	struct FHeld
	{
		TSet<int32> Rows;
		TSet<FIntPoint> Scanned;
		bool bBase = false;
		bool bObstacles = false;
		bool bWork = false;
		TFunction<void()> StartLayOut;
		TSharedPtr<FJoin> LayOutJoin;
		bool IsEmpty() const { return !bWork && !StartLayOut; }
	};
	FHeld Held;
	// What is held let go, never started: a new base (its rows another base's; the new one's derive of every plot comes when its layout lands),
	// the content gone. A layout never started has its join taken out of Joins: nothing would land it, and every join after it would wait.
	void DropHeld()
	{
		if (Held.LayOutJoin) Joins.Remove(Held.LayOutJoin.ToSharedRef());
		Held = FHeld();
	}
	// CityEditGpu P8 step 2: the prefabs' clearances the base's plots read the road map with (FLotsRoadSource, by the map's prefab id). Within
	// a base it only grows: an entry that changed lays the base out afresh (BuildBatchBuildings).
	TArray<FVector4f> Clearance;
	// CityEditGpu P8: the network snapshot whose every road's prefab has its id in the map PrefabsMap (BuildBatchBuildings): a build of it again
	// gives none, a build patched on it (its diff's stable slots) those of the roads that came. Held, so that the snapshot pool never writes
	// another network into it meanwhile (CSRoadSplineNetwork.cpp, BuildSnapshot: only a spare no one else holds).
	TSharedPtr<const CSRoad::FSavedNetwork> PrefabsOf;
	TWeakPtr<CSRoad::FRoadMapGpu> PrefabsMap;
	// Tests: the derives and scans started, the holds let go, the road map's serial when the last one started (0: none, or no map then).
	int32 Starts = 0;
	int32 Releases = 0;
	uint64 StartSerial = 0;

	static inline uint32 Made = 0;
};

namespace
{
TAutoConsoleVariable<int32> CVarCSRoadBakeLog(TEXT("CSRoad.BakeLog"), 0,
	TEXT("1: road networks log the game-thread time their tick spends past 2 ms (rebuilds and Nanite bakes, by step), and once a second the frame's game, render, RHI and GPU times."));

// What a road tile keeps beside the component that draws its mesh (FCSMeshTile::Host): its decals, which are generated with its mesh
// and go with it, and what the stats and the budget's estimates count.
struct FCSRoadNetworkActor_Tile
{
	// CityEditGpu B3: the decals as rows of the network's decal pool (CSRoadDecalInstances.h), handed back when the tile goes (its old
	// size's too) or is written again.
	TSharedPtr<CSRoad::FDecalTile> Decals;
	// The decals of each write since the last drawn ones, oldest first, waiting for their round (TickAllDecalFits): the latest draws, those
	// before it go.
	TArray<TSharedPtr<CSRoad::FDecalFitReadback>> DecalFits;
	int32 Roads = 0;
	// What its mesh draws, as last written.
	int32 Vertices = 0;
	int32 Triangles = 0;
	int32 DecalInstances = 0;
};

FCSRoadNetworkActor_Tile& CSRoadNetworkActor_TileOf(FCSMeshTile& Tile)
{
	if (!Tile.Host) Tile.Host = MakeShared<FCSRoadNetworkActor_Tile>();
	return *static_cast<FCSRoadNetworkActor_Tile*>(Tile.Host.Get());
}

// Null for a tile nothing was kept of yet.
const FCSRoadNetworkActor_Tile* CSRoadNetworkActor_TileOf(const FCSMeshTile& Tile)
{
	return static_cast<const FCSRoadNetworkActor_Tile*>(Tile.Host.Get());
}

// CityEditGpu C7: how many building tiles a side a page of the network's building tiles holds (CSCityFacade.h), taken when the tiles are laid
// out anew (a tile size that changed, the content made again) or the network has no page: only then is every tile written again, which is
// what lets the pages of the size before go. Every landing of a tile rewrites the GPU-Scene of, and invalidates the virtual shadow maps of,
// every instance of its page's families that it touched, so a large page costs a landing more and a small one more components. With the
// building tiles at their 256 m a page is 512 m square of the world (the user, 2026-11-27: kept as it is for now).
TAutoConsoleVariable<int32> CVarCSCityBuildingPageTiles(TEXT("CSCity.BuildingPageTiles"), 2,
	TEXT("How many building tiles a side a network's facade page holds (CityEditGpu C7): its components are one a bank, slot and mesh of the page. Taken when the building tiles are next laid out anew (a tile size changed, the content made again) or the network has no page."),
	ECVF_Default);

// A page's key: the page Tile is in (pages of Tiles x Tiles).
FIntPoint CSRoadNetworkActor_PageOf(const FIntPoint& Tile, int32 Tiles)
{
	return FIntPoint(FMath::FloorToInt32(double(Tile.X) / Tiles), FMath::FloorToInt32(double(Tile.Y) / Tiles));
}

// The facade page a set's tile holds (its Host), if any.
CSCity::FFacadePage* CSRoadNetworkActor_Page(const FCSMeshTile& Tile)
{
	return static_cast<CSCity::FFacadePage*>(Tile.Host.Get());
}

// CityEditGpu wave 11 U: Each(tile key) for every building tile of a page (pages of Tiles x Tiles tiles).
template <typename FEach>
void CSRoadNetworkActor_PageTiles(const FIntPoint& PageKey, int32 Tiles, FEach&& Each)
{
	for (int32 Y = 0; Y < Tiles; Y++) for (int32 X = 0; X < Tiles; X++) Each(FIntPoint(PageKey.X * Tiles + X, PageKey.Y * Tiles + Y));
}

// Where the refinement warning points: the node whose mesh left the most leaves unconverged (world cm).
FString CSRoadNetworkActor_Unconverged(const CSRoad::FGraph& Graph, const CSRoad::FGpuRoadMeshInput& Input, const FTransform& NetworkToWorld)
{
	if (!Input.Instances.IsValidIndex(Input.MostUnconvergedInstance)) return FString();
	const int32 Slot = int32(Input.Instances[Input.MostUnconvergedInstance].Parameters);
	const auto& Ends = Graph.EdgeData[Graph.Roads[Slot / 3].Entity];
	const auto& Position = Graph.NodeData[Slot % 3 == 1 ? Ends.m_Start : Ends.m_End].m_Position;
	const FVector World = NetworkToWorld.TransformPosition(FVector(Position.x, -Position.z, Position.y) * 100.0);
	return FString::Printf(TEXT(", %u of them at the node at %s"), Input.MostUnconverged, *World.ToCompactString());
}

// The prefab data is large (pieces.bin is ~120 MB) and never changes: loaded once per directory
// and shared by every network actor. FAssets keeps pointers into the byte arrays. The plugin's
// custom roads (Data/CustomRoads.json, made from the prefabs' roads) join every directory's.
struct FCSRoadNetworkActor_Library
{
	TArray<uint8> Prefabs;
	TArray<uint8> Raw;
	TArray64<uint8> Pieces;
	TArray<uint8> CustomRoads;
	CSRoad::FAssets Assets;
};

TSharedPtr<FCSRoadNetworkActor_Library> CSRoadNetworkActor_Library(const FString& Directory, FString& OutError)
{
	static TMap<FString, TSharedPtr<FCSRoadNetworkActor_Library>> Cache;
	const FString Key = FPaths::ConvertRelativePathToFull(Directory);
	if (const TSharedPtr<FCSRoadNetworkActor_Library>* Found = Cache.Find(Key)) return *Found;
	TSharedPtr<FCSRoadNetworkActor_Library> Library = MakeShared<FCSRoadNetworkActor_Library>();
	if (!FFileHelper::LoadFileToArray(Library->Prefabs, *FPaths::Combine(Key, TEXT("prefabs.json")))
		|| !FFileHelper::LoadFileToArray(Library->Raw, *FPaths::Combine(Key, TEXT("raw-prefabs.json")))
		|| !FFileHelper::LoadFileToArray(Library->Pieces, *FPaths::Combine(Key, TEXT("pieces.bin"))))
	{
		OutError = FString::Printf(TEXT("prefabs.json, raw-prefabs.json or pieces.bin missing in %s"), *Key);
		return nullptr;
	}
	FFileHelper::LoadFileToArray(Library->CustomRoads, *FPaths::Combine(FPaths::GetPath(CSRoadDataDir()), TEXT("CustomRoads.json")), FILEREAD_Silent);
	if (!Library->Assets.Load(Library->Prefabs, Library->Raw, &Library->Pieces, OutError, &Library->CustomRoads)) return nullptr;
	Cache.Add(Key, Library);
	UE_LOG(LogCSRoadNet, Log, TEXT("CS2 road prefabs loaded from %s"), *Key);
	return Library;
}

// The snapshot at Path, read again only when the file changes. One at a time: terrains are large.
TSharedPtr<const CSRoad::FSavedNetwork> CSRoadNetworkActor_Network(const FString& Path, CSRoad::FAssets& Assets, bool bTerrain, FString& OutError)
{
	struct FCached
	{
		FString Key;
		FDateTime Stamp;
		TSharedPtr<const CSRoad::FSavedNetwork> Network;
	};
	static FCached Cached;
	const FString Full = FPaths::ConvertRelativePathToFull(Path);
	const FString Key = FString::Printf(TEXT("%s|%d|%p"), *Full, bTerrain ? 1 : 0, &Assets);
	const FDateTime Stamp = IFileManager::Get().GetTimeStamp(*Full);
	if (Cached.Network && Cached.Key == Key && Cached.Stamp == Stamp) return Cached.Network;
	TSharedPtr<CSRoad::FSavedNetwork> Network = MakeShared<CSRoad::FSavedNetwork>();
	if (!Network->Load(Full, &Assets, bTerrain, OutError)) return nullptr;
	Cached = { Key, Stamp, Network };
	return Network;
}

// CityEditGpu wave 12 D (the user's rulings of 2026-12-11: a road network has a base box by default, of a set size): the box the level's first
// network is given when Lots.BaseArea is not set (its own x and y, m), worked out once from the roads it has then and kept, so that no road
// edit after moves it (the base has nothing to do with the roads: the user's words of 2026-12-08). A square of Side (m) about its roads' middle:
// the middle of their control points from the 2nd to the 98th percentile each way (as Palmsland's city box of 2026-12-09: a few roads running
// far out of town move it but little), rounded to 10 m. With a terrain snapshot whose playable area the square is over any of: moved into the
// area, cut to it on an axis the area is narrower on (a square with none of it in there stays as it is: roads off the snapshot's map). With no
// road, not valid (given at the first build with one).
FBox2D CSRoadNetworkActor_DefaultBaseArea(const CSRoad::FSavedNetwork& Network, const CSRoad::FSavedTerrain* Terrain, double Side)
{
	TArray<double> Xs;
	TArray<double> Ys;
	Xs.Reserve(Network.Roads.Num() * 4);
	Ys.Reserve(Network.Roads.Num() * 4);
	for (const CSRoad::FRoadSpec& Road : Network.Roads)
	{
		for (const CSRoad::float3& Control : { Road.Curve.a, Road.Curve.b, Road.Curve.c, Road.Curve.d })
		{
			Xs.Add(double(Control.x));
			Ys.Add(-double(Control.z));
		}
	}
	if (Xs.Num() == 0) return FBox2D(ForceInit);
	Xs.Sort();
	Ys.Sort();
	const int32 Last = Xs.Num() - 1;
	const int32 Low = FMath::FloorToInt32(0.02 * double(Last));
	const int32 High = FMath::CeilToInt32(0.98 * double(Last));
	constexpr double Step = 10.0;
	const FVector2D Middle = FVector2D(FMath::RoundToDouble((Xs[Low] + Xs[High]) * 0.5 / Step), FMath::RoundToDouble((Ys[Low] + Ys[High]) * 0.5 / Step)) * Step;
	const double Half = FMath::Max(Side, Step) * 0.5;
	FBox2D Box(Middle - FVector2D(Half), Middle + FVector2D(Half));
	if (!Terrain) return Box;
	// The playable area's corners (Unity metres: x the network's x, z against its y).
	const CSRoad::FSavedTerrain::FMap& Area = Terrain->Playable;
	const FBox2D Playable(FVector2D(Area.Offset.x, -(Area.Offset.y + Area.Size.y)), FVector2D(Area.Offset.x + Area.Size.x, -Area.Offset.y));
	if (!Box.Intersect(Playable)) return Box;
	for (int32 Axis = 0; Axis < 2; Axis++)
	{
		const double Lo = Playable.Min[Axis];
		const double Hi = Playable.Max[Axis];
		if (Hi - Lo <= 2.0 * Half)
		{
			Box.Min[Axis] = Lo;
			Box.Max[Axis] = Hi;
			continue;
		}
		const double Shift = FMath::Max(Lo - Box.Min[Axis], 0.0) + FMath::Min(Hi - Box.Max[Axis], 0.0);
		Box.Min[Axis] += Shift;
		Box.Max[Axis] += Shift;
	}
	return Box;
}

// Lots.BaseArea (the network's own x and y, m, either corner first) through the network's transform: the base's box in the world (cm). Not
// valid when the box is not set or has no area (no base): what the layout and PaintBaseFromRoads take.
FBox2D CSRoadNetworkActor_BaseBoxWorld(const FBox2D& Area, const FTransform& NetworkToWorld)
{
	FBox2D Out(ForceInit);
	FBox2D Set(ForceInit);
	Set += Area.Min;
	Set += Area.Max;
	if (!Area.bIsValid || Set.Max.X <= Set.Min.X || Set.Max.Y <= Set.Min.Y) return Out;
	for (const FVector2D& At : { Set.Min, FVector2D(Set.Max.X, Set.Min.Y), Set.Max, FVector2D(Set.Min.X, Set.Max.Y) }) Out += FVector2D(NetworkToWorld.TransformPosition(FVector(At.X * 100.0, At.Y * 100.0, 0.0)));
	return Out;
}

// CityEditGpu wave 9 L8 (CSCityLotsGpu.h): the interior layer's rows of the base tiles within Ring of Tiles, but for Done's (whose rows are all
// derived already), into OutRows: the street plots derived again in Tiles cut them as they now stand, so they are derived again after them
// (projected, CityEditGpu wave 12 D6a-3: their stage 2 reads the records of the plots derived again in Tiles; FLotsGpuState::DeriveRing).
// Each tile with one into OutTiles.
void CSRoadNetworkActor_InteriorRing(const CSCity::FLotsGpu& Plots, const TSet<FIntPoint>& Tiles, const TSet<FIntPoint>& Done, int32 Ring, TSet<int32>& OutRows,
	TSet<FIntPoint>& OutTiles)
{
	const int32 Interior = Plots.NumInteriorRows();
	if (Interior == 0 || Ring < 0) return;
	TSet<FIntPoint> Seen;
	TArray<int32> Here;
	for (const FIntPoint& Tile : Tiles)
	{
		for (int32 Y = -Ring; Y <= Ring; Y++)
		{
			for (int32 X = -Ring; X <= Ring; X++)
			{
				const FIntPoint Near = Tile + FIntPoint(X, Y);
				bool bSeen = false;
				Seen.Add(Near, &bSeen);
				if (bSeen || Done.Contains(Near)) continue;
				Here.Reset();
				Plots.BaseLotsIn(Near, Here);
				bool bAny = false;
				for (const int32 Row : Here)
				{
					if (Row >= Interior) continue;
					OutRows.Add(Row);
					bAny = true;
				}
				if (bAny) OutTiles.Add(Near);
			}
		}
	}
}

// A cubic Bezier of the network's space as world points about 2 m apart (CSRoadNetworkActor_Sample, below).
void CSRoadNetworkActor_Sample(const FTransform& NetworkToWorld, const FVector3d (&Curve)[4], TArray<FVector>& Out);

// CityEditGpu wave 4 L: a road input's line (world cm) as the plots take it, sampled once and kept with the input.
const CSCity::FRoadLine& CSRoadNetworkActor_LotLine(const FTransform& NetworkToWorld, FCSRoadBuildingInputs::FInput& Input)
{
	CSCity::FRoadLine& Line = Input.Line;
	if (Line.Points.Num() == 0)
	{
		Line.Id = Input.LineId;
		Line.Group = Input.Group;
		Line.HalfWidth = Input.HalfWidth;
		Line.Setback = Input.Setback;
		Line.Frontage = Input.Frontage;
		Line.bZoned = Input.bZoned;
		CSRoadNetworkActor_Sample(NetworkToWorld, Input.Curve, Line.Points);
	}
	return Line;
}

// A cubic Bezier of the network's space as world points about 2 m apart.
// How many even steps of its parameter a curve (network metres) is sampled at: about 2 m apart along its control polygon.
int32 CSRoadNetworkActor_SampleSteps(const FVector3d (&Curve)[4])
{
	return FMath::Clamp(FMath::CeilToInt32((FVector3d::Distance(Curve[0], Curve[1]) + FVector3d::Distance(Curve[1], Curve[2]) + FVector3d::Distance(Curve[2], Curve[3])) / 2.0), 1, 256);
}

void CSRoadNetworkActor_Sample(const FTransform& NetworkToWorld, const FVector3d (&Curve)[4], TArray<FVector>& Out)
{
	const FVector3d& A = Curve[0];
	const FVector3d& B = Curve[1];
	const FVector3d& C = Curve[2];
	const FVector3d& D = Curve[3];
	const int32 Steps = CSRoadNetworkActor_SampleSteps(Curve);
	for (int32 S = 0; S <= Steps; S++)
	{
		const double T = double(S) / Steps;
		const double U = 1.0 - T;
		Out.Add(NetworkToWorld.TransformPosition(CSRoadNetworkActor_ToUnreal(A * (U * U * U) + B * (3.0 * U * U * T) + C * (3.0 * U * T * T) + D * (T * T * T))));
	}
}

// Whether a road has plots along it: CS2 zones along it (with zone blocks: not highways, not bridges), or it is a custom
// road asking for plots.
bool CSRoadNetworkActor_Zoned(CSRoad::FAssets& Assets, const FString& Prefab)
{
	return Assets.HasRoad(Prefab) && ((Assets.Road(Prefab).m_Flags & CSRoad::RoadFlags_EnableZoning) != 0 || Assets.Plots(Prefab));
}

// A custom road's own setback (Data/CustomRoads.json "plots"), else Default (cm).
double CSRoadNetworkActor_PlotSetback(CSRoad::FAssets& Assets, const FString& Prefab, double Default)
{
	const CSRoad::FAssets::FPlots* Custom = Assets.Plots(Prefab);
	return Custom && Custom->Setback >= 0.0 ? Custom->Setback * 100.0 : Default;
}

// CityEditGpu wave 13 C13 (design 4.4): the tables the road map's roads are read with, by the map's prefab id, for every name it has an id for,
// the batch buildings' and the city streets' made in one place. Clearance, the plots' (CSCityLotsGpu.h's FLotsRoadSource, CityEditGpu P8 step
// 2): x half the prefab's default width and half its plot setback, y half that setback, z half its width, w 1 for a name the prefab data lacks;
// the most of their x in OutReachMax. Layout, the streets' (CSCityLotsLayoutGpu.h's FLotsLayoutRoadMap, given one): x half its width, y its
// plot setback, z 1 where it has plots along it (CSRoadNetworkActor_Zoned), w 1 for a name the prefab data lacks. Setback: the network's (cm),
// a custom road's own taking its place.
void CSRoadNetworkActor_FillRoadTables(const CSRoad::FRoadMapGpu& Map, CSRoad::FAssets& Assets, double Setback, TArray<FVector4f>& OutClearance, TArray<FVector4f>* OutLayout,
	float& OutReachMax)
{
	const int32 Ids = int32(Map.NumPrefabs());
	OutClearance.SetNumZeroed(Ids);
	if (OutLayout) OutLayout->SetNumZeroed(Ids);
	OutReachMax = 0.0f;
	for (int32 Id = 0; Id < Ids; Id++)
	{
		const FString Name = Map.PrefabName(uint32(Id));
		FVector4f& Clear = OutClearance[Id];
		if (!Assets.HasRoad(Name))
		{
			Clear.W = 1.0f;
			if (OutLayout) (*OutLayout)[Id].W = 1.0f;
			continue;
		}
		const double Half = double(Assets.Geometry(Name).m_DefaultWidth) * 50.0;
		const double Back = CSRoadNetworkActor_PlotSetback(Assets, Name, Setback);
		Clear = FVector4f(float(Half + Back * 0.5), float(Back * 0.5), float(Half), 0.0f);
		OutReachMax = FMath::Max(OutReachMax, Clear.X);
		if (OutLayout) (*OutLayout)[Id] = FVector4f(float(Half), float(Back), CSRoadNetworkActor_Zoned(Assets, Name) ? 1.0f : 0.0f, 0.0f);
	}
}

// CityEditGpu wave 13 C13 (design 8, the user's question): a build whose splines make no road empties the road map; true, the streets follow it
// there and then (a, what the design recommends: their plots no longer give way to the roads that went, as the batch buildings' and the ground
// do not); false, they stay as they are until their next layout, which reads the emptied map (b).
constexpr bool CSRoadNetworkActor_StreetsFollowNoRoad = true;

CSRoad::CompositionFlags CSRoadNetworkActor_Flags(const FIntVector& V) { return CSRoad::MakeFlags(static_cast<uint32>(V.X), static_cast<uint32>(V.Y), static_cast<uint32>(V.Z)); }
FIntVector CSRoadNetworkActor_Flags(const CSRoad::CompositionFlags& F) { return FIntVector(static_cast<int32>(F.m_General), static_cast<int32>(F.m_Left), static_cast<int32>(F.m_Right)); }

// M_CS2_<NN>_<BaseColor> materials (Scripts/ImportCS2Roads.py) by base-colour texture name. Kept
// from one rebuild to the next until an asset is added, removed or renamed (looking them up took
// ~10 ms a rebuild).
TMap<FString, UMaterialInterface*> CSRoadNetworkActor_Materials(const FString& Folder)
{
	TMap<FString, UMaterialInterface*> Result;
	if (Folder.IsEmpty()) return Result;
	IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
	static TMap<FString, TMap<FString, TWeakObjectPtr<UMaterialInterface>>> Known;
	static bool bWatching = false;
	if (!bWatching)
	{
		bWatching = true;
		Registry.OnAssetsAdded().AddLambda([](TConstArrayView<FAssetData>) { Known.Reset(); });
		Registry.OnAssetsRemoved().AddLambda([](TConstArrayView<FAssetData>) { Known.Reset(); });
		Registry.OnAssetRenamed().AddLambda([](const FAssetData&, const FString&) { Known.Reset(); });
	}
	if (const TMap<FString, TWeakObjectPtr<UMaterialInterface>>* Kept = Known.Find(Folder))
	{
		bool bAll = true;
		for (const TPair<FString, TWeakObjectPtr<UMaterialInterface>>& Pair : *Kept)
		{
			if (UMaterialInterface* Material = Pair.Value.Get()) Result.Add(Pair.Key, Material);
			else bAll = false;
		}
		if (bAll) return Result;
		Result.Reset();
	}
	// Scanned from disk once a session (the scan took ~10 ms a rebuild); the registry follows what is
	// added there after.
	static TSet<FString> Scanned;
	bool bScanned = false;
	Scanned.Add(Folder, &bScanned);
	if (!bScanned) Registry.ScanPathsSynchronous({ Folder }, false);
	TArray<FAssetData> Assets;
	Registry.GetAssetsByPath(FName(*Folder), Assets, true);
	for (const FAssetData& Asset : Assets)
	{
		FString Name = Asset.AssetName.ToString();
		if (!Name.RemoveFromStart(TEXT("M_CS2_"))) continue;
		int32 Separator = INDEX_NONE;
		if (Name.FindChar(TEXT('_'), Separator)) Name.RightChopInline(Separator + 1);
		if (UMaterialInterface* Material = Cast<UMaterialInterface>(Asset.GetAsset())) Result.Add(Name, Material);
	}
	TMap<FString, TWeakObjectPtr<UMaterialInterface>>& Kept = Known.Add(Folder);
	for (const TPair<FString, UMaterialInterface*>& Pair : Result) Kept.Add(Pair.Key, Pair.Value);
	return Result;
}

// Some of a network's roads (spec indices, in spec order) built on their own: the graph, its GPU
// geometry read back (only for the CPU's lanes and decals: FCSRoadNetworkActor_RoundTrip), and the geometry
// kept for the build's later graphs; with it, in the same GPU round trip, the refinement of the instances
// of some of its roads (Counted) and (CityEditGpu B1) the GPU's detection of the tiles that changed (Scan).
// The road map's flags of a spline's roads (CSRoadMapGpu.h).
uint32 CSRoadNetworkActor_SplineFlags(const CSRoad::FSplineRoad& Spline)
{
	return (Spline.bAlley ? CSRoad::RoadMapFlag::Alley : 0u) | (Spline.bPlots ? CSRoad::RoadMapFlag::Plots : 0u);
}

// A road of Graph as the road map takes it (CSRoadMapGpu.h): its entity, flags, prefab, half width, where its nodes are and a box its outline
// lies within (its curve's control points, its half width and 40 m round them), world cm. Its key, its nodes' keys and its spline (Group) are
// the caller's. False for a road with no composition (the ground leaves those out too).
bool CSRoadNetworkActor_MapRoad(const CSRoad::FGraph& Graph, int32 Road, const FTransform& NetworkToWorld, uint32 Flags, CSRoad::FRoadMapGpu& Map, CSRoad::FRoadMapRoad& Out)
{
	const CSRoad::FRoadInstance& Instance = Graph.Roads[Road];
	if (!Instance.EdgeComposition || !Graph.CurveData.IsValidIndex(Instance.Entity) || !Graph.EdgeData.IsValidIndex(Instance.Entity)) return false;
	auto World = [&NetworkToWorld](const CSRoad::float3& P) { return NetworkToWorld.TransformPosition(CSRoadNetworkActor_ToUnreal(FVector3d(P.x, P.y, P.z))); };
	Out.Entity = Instance.Entity;
	Out.Flags = Flags;
	Out.Prefab = Map.PrefabId(Instance.Prefab);
	Out.HalfWidth = double(Instance.EdgeComposition->Data.m_Width) * 50.0 * NetworkToWorld.GetScale3D().GetAbsMax();
	const CSRoad::Bezier4x3& Curve = Graph.CurveData[Instance.Entity].m_Bezier;
	FBox2D Box(ForceInit);
	for (const CSRoad::float3& P : { Curve.a, Curve.b, Curve.c, Curve.d }) Box += FVector2D(World(P));
	Out.Reach = Box.ExpandBy(Out.HalfWidth + CSRoad::RoadMapRoadMargin);
	// CityEditGpu wave 13 C13: the steps the streets' points of it are made at (CSRoadNetworkActor_SampleSteps, of its curve in the network's
	// space as the CPU sampled it for them until then), which their layout reads off the map (CSCityLotsLayout.usf's LayoutMapSteps).
	const FVector3d Controls[4] = { FVector3d(Curve.a.x, Curve.a.y, Curve.a.z), FVector3d(Curve.b.x, Curve.b.y, Curve.b.z), FVector3d(Curve.c.x, Curve.c.y, Curve.c.z),
		FVector3d(Curve.d.x, Curve.d.y, Curve.d.z) };
	Out.Steps = uint32(CSRoadNetworkActor_SampleSteps(Controls));
	const CSRoad::Edge& Ends = Graph.EdgeData[Instance.Entity];
	if (Graph.NodeData.IsValidIndex(Ends.m_Start)) Out.StartAt = FVector2D(World(Graph.NodeData[Ends.m_Start].m_Position));
	if (Graph.NodeData.IsValidIndex(Ends.m_End)) Out.EndAt = FVector2D(World(Graph.NodeData[Ends.m_End].m_Position));
	return true;
}

struct FCSRoadNetworkActor_Subgraph
{
	TArray<int32> Specs;
	// Only specs present in this subgraph, mapped to their graph road indices.
	TMap<int32, int32> RoadOfSpec;
	CSRoad::FGraph Graph;
	CSRoad::FGpuGeometryInput Input;
	CSRoad::FGpuGeometryResult Result;
	CSRoad::FPooledGeometry Shared;
	CSRoad::FGpuRoadMeshInput Counted;
	bool bCounted = false;
	// The GPU round trip on its way, holding Input and Counted until it lands
	// (CSRoadNetworkActor_LandSubgraph).
	TUniquePtr<CSRoad::FRefineCountsReadback> Readback;
	// CityEditGpu B1: the detection that rode it (CSRoadTileFingerprint.h); its list read once it has landed.
	TSharedPtr<CSRoad::FTileScan> Scan;

	bool Holds(const TArray<int32>& Roads) const
	{
		for (const int32 Road : Roads) if (!RoadOfSpec.Contains(Road)) return false;
		return true;
	}

	// Whether Counted has the refinement of every instance of Refs (Graph's roads).
	bool Counts(const TArray<CSRoad::FGpuInstanceRef>& Refs) const
	{
		if (!bCounted) return false;
		for (const CSRoad::FGpuInstanceRef& Ref : Refs) if (!Counted.InstanceOfSlot.IsValidIndex(Ref.Slot()) || Counted.InstanceOfSlot[Ref.Slot()] == INDEX_NONE) return false;
		return true;
	}
};

const TArray<CSRoad::FRoadSpec>& CSRoadNetworkActor_OrderedRoads(const TArray<CSRoad::FRoadSpec>& Specs, const CSRoad::FSplineNetworkCache* Slots, TArray<CSRoad::FRoadSpec>& Storage)
{
	if (!Slots) return Specs;
	TArray<int32> Order;
	Order.Reserve(Specs.Num());
	for (int32 R = 0; R < Specs.Num(); R++) Order.Add(R);
	if (!Slots->OrderRoads(Specs, Order)) return Specs;
	Storage.Reserve(Order.Num());
	for (const int32 R : Order) Storage.Add(Specs[R]);
	return Storage;
}

// CityEditGpu B1: what a sub-graph's round trip brings back besides the counts (CSRoadTileFingerprint.h). bTables: the edge and node tables,
// which only the decals and their CPU lanes read (markings on). With State: the detection of Candidates, tiles of Tiles, against State's
// fingerprints; Seed, the signature.
struct FCSRoadNetworkActor_RoundTrip
{
	bool bTables = true;
	CSRoad::FTileState* State = nullptr;
	const CSRoad::FTileNetwork* Tiles = nullptr;
	const TArray<FIntPoint>* Candidates = nullptr;
	uint64 Seed = 0;
};

// CountSpecs (optional, specs among Taken): the roads whose instances' refinement comes back with the
// geometry. The GPU round trip is left on its way (Out.Readback); KeepTerrain holds Terrain until it
// is recorded. Trip: what else it brings back.
bool CSRoadNetworkActor_BuildSubgraph(CSRoad::FAssets& Assets, const TArray<CSRoad::FRoadSpec>& Specs, const TArray<CSRoad::FSavedNode>& Nodes, bool bLeftHand,
	const CSRoad::FSavedTerrain* Terrain, TSharedPtr<const void> KeepTerrain, TArray<int32> Taken, FCSRoadNetworkActor_Subgraph& Out, FString& OutError,
	const TArray<int32>* CountSpecs, CSRoad::FCompositionMeshCache& Compositions, const CSRoad::FSplineNetworkCache* Slots, const FCSRoadNetworkActor_RoundTrip& Trip)
{
	const bool bOrderedSlots = Slots && Slots->OrderRoads(Specs, Taken);
	Out.Specs = MoveTemp(Taken);
	Out.Graph.bLeftHandTraffic = bLeftHand;
	bool bBuilt = false;
	if (!bOrderedSlots && Out.Specs.Num() == Specs.Num()) bBuilt = Out.Graph.Build(Assets, Specs, Nodes, OutError);
	else
	{
		TArray<CSRoad::FRoadSpec> Part;
		Part.Reserve(Out.Specs.Num());
		for (const int32 Spec : Out.Specs) Part.Add(Specs[Spec]);
		bBuilt = Out.Graph.Build(Assets, Part, Nodes, OutError);
	}
	if (!bBuilt || !Out.Input.Build(Out.Graph, Assets, Terrain, OutError)) return false;
	Out.RoadOfSpec.Reserve(Out.Graph.Roads.Num());
	for (int32 Road = 0; Road < Out.Graph.Roads.Num(); Road++) Out.RoadOfSpec.Add(Out.Specs[Out.Graph.Roads[Road].SpecIndex], Road);
	CSRoad::FGpuRoadMeshInput Counting;
	if (CountSpecs)
	{
		TArray<CSRoad::FGpuInstanceRef> Refs;
		for (const int32 Spec : *CountSpecs) if (const int32* Road = Out.RoadOfSpec.Find(Spec)) for (int32 Kind = 0; Kind < 3; Kind++) Refs.Add({ *Road, Kind });
		// CityEditGpu wave 5 S (B2): counted on the network's composition pool, which the tiles drawn from this count draw from too.
		if (!Counting.BuildResident(Out.Graph, Assets, Refs, {}, Compositions, OutError)) return false;
	}
	Out.bCounted = CountSpecs != nullptr;
	// CityEditGpu B1: the candidates' fingerprints in the same graph, from its geometry.
	if (Trip.State && Trip.Tiles && Trip.Candidates && Trip.Candidates->Num() > 0) Out.Scan = CSRoad::MakeTileScan(*Trip.State, *Trip.Tiles, Out.Graph, Out.RoadOfSpec, *Trip.Candidates, Trip.Seed);
	Out.Readback = CSRoad::StartTileRoundTrip(MoveTemp(Out.Input), MoveTemp(Counting), MoveTemp(KeepTerrain), Trip.bTables, Out.Scan, Trip.State ? &Trip.State->Fingerprints : nullptr);
	return true;
}

// Once Out.Readback has landed: Input back, the geometry kept (and read back, when asked for), Counted refined, the detection's list read.
bool CSRoadNetworkActor_LandSubgraph(FCSRoadNetworkActor_Subgraph& Out, FString& OutError)
{
	const TUniquePtr<CSRoad::FRefineCountsReadback> Readback = MoveTemp(Out.Readback);
	CSRoad::FGpuRoadMeshInput Counting;
	if (!CSRoad::FinishTileRoundTrip(*Readback, Out.Input, Counting, Out.Result, Out.Shared, OutError, Out.Scan.Get())) return false;
	if (Out.bCounted) Out.Counted = MoveTemp(Counting);
	return true;
}

// The road mesh into an edit of its target: on Shared's geometry when it holds it (else Geometry's
// passes run again); with Decals, the heights their connectors and crosswalks lie at (into Fit); then
// the material sections, sorted into NumSlots arg sets and published with the edit, a section for each
// of NumSections material slots (as UCSMeshOps::PublishMaterialSections would once it had landed), so that
// a tile written in place keeps its proxy (FCSMeshEditContext::SetSections; CityEditGpu A9).
void CSRoadNetworkActor_RecordRoadMesh(FCSMeshEditContext& Context, const CSRoad::FGpuGeometryInput* Geometry, const CSRoad::FPooledGeometry& Shared, const CSRoad::FGpuRoadMeshInput& Mesh,
	const CSRoad::FGpuDecalInput* Decals, const TSharedPtr<CSRoad::FDecalFitReadback>& Fit, const FMatrix44f& LocalToWorld, const FMatrix44f& WorldToLocal, const FBox& WorldBounds,
	int32 NumSlots, int32 NumSections)
{
	check(Context.HasStandardStreams());
	FRDGBuilder& GraphBuilder = Context.GraphBuilder;
	const CSRoad::FGpuGeometryOutput GeometryOut = Shared.IsValid() ? Shared.Register(GraphBuilder) : CSRoad::AddGeometryPasses(GraphBuilder, *Geometry);
	CSRoad::FGpuRoadMeshTarget Target;
	Target.Positions = Context.Positions();
	Target.Tangents = Context.Tangents();
	Target.TexCoords = Context.TexCoords();
	Target.Colors = Context.Colors();
	Target.Indices = Context.Indices();
	Target.MaterialIds = Context.MaterialIds();
	Target.VertexCapacity = Context.Resident.VertexCapacity;
	Target.IndexCapacity = Context.Resident.IndexCapacity;
	Target.LocalToWorld = LocalToWorld;
	CSRoad::AddRoadMeshPasses(GraphBuilder, GeometryOut, Mesh, Target);
	UCSMeshOps::AddSetCountersPass(Context, Mesh.NumDrawnVertices, Mesh.NumDrawnIndices);
	Context.SetWorldBounds(WorldBounds);
	if (Decals)
	{
		CSRoad::FGpuRoadStreams Road;
		Road.Positions = Context.Positions();
		Road.Tangents = Context.Tangents();
		Road.Indices = Context.Indices();
		Road.WorldToLocal = WorldToLocal;
		const CSRoad::FGpuDecalReceivers Receivers = CSRoad::AddDecalReceiverPasses(GraphBuilder, Mesh, *Decals, Road);
		Fit->Enqueue(GraphBuilder, CSRoad::AddDecalFitPasses(GraphBuilder, Mesh, *Decals, Road, Receivers), Decals->NumFitHeights);
	}
	if (UCSMeshOps::AddMaterialSectionPasses(Context, NumSlots))
	{
		TArray<FCSMeshSection> Sections;
		for (int32 Slot = 0; Slot < NumSections; Slot++) Sections.AddDefaulted_GetRef().MaterialIndex = Slot;
		Context.SetSections(Sections);
	}
}
}

// What GatherSplines read of each road spline, and what it read it from: the spline's revision and
// settings, its placement and the network's, and the names its Id comes from. An edit that reaches
// the network without a notice (points set without UpdateSpline, metadata set without
// PostEditChangeProperty) is not seen until the spline's next notice.
struct FCSRoadNetworkActor_SplineCache
{
	struct FEntry
	{
		uint32 Revision = 0;
		int32 NumPoints = 0;
		bool bClosed = false;
		FString Prefab;
		ECSRoadTier Tier = ECSRoadTier::Main;
		bool bAdjust = true;
		FIntVector Upgrade = FIntVector::ZeroValue;
		FTransform ComponentToWorld;
		FTransform NetworkToWorld;
		FName ComponentName;
		FName OwnerName;
		int32 Index = INDEX_NONE;

		bool Matches(const UCSRoadSplineComponent& Spline, const FTransform& InComponentToWorld, const FTransform& InNetworkToWorld) const
		{
			return Revision == Spline.Revision && NumPoints == Spline.GetNumberOfSplinePoints() && bClosed == Spline.IsClosedLoop() && Prefab == Spline.Prefab && Tier == Spline.Tier
				&& bAdjust == Spline.bAdjustSegments && Upgrade == Spline.Upgrade && ComponentToWorld.Equals(InComponentToWorld, 0.0) && NetworkToWorld.Equals(InNetworkToWorld, 0.0)
				&& ComponentName == Spline.GetFName() && OwnerName == (Spline.GetOwner() ? Spline.GetOwner()->GetFName() : NAME_None);
		}
	};
	TMap<TObjectKey<USplineComponent>, FEntry> Entries;
	TMap<TObjectKey<USplineComponent>, bool> Pending;
	TArray<TObjectKey<USplineComponent>> Sources;
	// Game-thread inputs, updated only between builds. GPU/preview jobs own the derived network, never this array.
	TSharedPtr<TArray<CSRoad::FSplineRoad>> Roads = MakeShared<TArray<CSRoad::FSplineRoad>>();
	FTransform Placement;
	bool bDiscover = true;
	bool bDiscovered = false;
	int32 Visited = 0;
	int32 Read = 0;
#if WITH_EDITOR
	TOptional<bool> OverlayLeftHandTraffic;
	FString OverlayAssetDirectory;
#endif
	// The last gathering: finding the spline components, and how many were taken as read.
	double FindMs = 0.0;
	int32 Hits = 0;
	// The network the splines made, for the next build to convert only around the ones that changed.
	CSRoad::FSplineNetworkCache Network;
	CSRoad::FSplineInputDelta InputDelta;
};

// A build in tiles (ACSRoadNetworkActor::AdvanceTiles): what it builds from, and what it has built so
// far, kept on the actor (TileJob) while it waits for the GPU between ticks.
struct FCSRoadNetworkActor_TileJob
{
	// What it builds from, held while it waits: the prefab data, the spline network, the snapshot
	// lending the terrain (null: none).
	TSharedPtr<FCSRoadNetworkActor_Library> Library;
	TSharedPtr<const CSRoad::FSavedNetwork> Network;
	TSharedPtr<const CSRoad::FSavedNetwork> Snapshot;
	TMap<FString, UMaterialInterface*> ByBaseColor;
	bool bMarkings = false;
	// Every GPU round trip waited for (Rebuild); else the job waits a tick at a time and writes the
	// tiles without waiting for the render thread (Tick).
	bool bWait = true;
	// The splines the network was made from, and the road map's flags of each (by FSplineRoad::Id, made when the map is first written or
	// retagged).
	TSharedPtr<const TArray<CSRoad::FSplineRoad>> Splines;
	TMap<uint64, uint32> SplineFlags;

	// Detect: the tiles that may have changed, and a sub-graph round them whose round trip has the GPU say which did (CityEditGpu B1).
	// Batch: the tiles to write now, and a sub-graph for them unless the detection's holds them. Write: the tiles.
	enum class EStage : uint8 { Detect, Batch, Write, Done };
	EStage Stage = EStage::Detect;
	uint64 Signature = 0;
	bool bEverything = false;
	CSRoad::FTileNetwork Tiles;
	// Supplied only during the initial AdvanceTiles call; detection consumes it before yielding.
	const CSRoad::FSplineNetworkDiff* NetworkDiff = nullptr;
	TArray<int32> Everything;
	TArray<int32> Affected;
	// CityEditGpu (preview only for roads): a road came, went or asks for something else since the last build, or everything is built again.
	// What the road map, the lane table and the bridge piers take an update for (AdvanceTiles), and, but for a build of everything, what has
	// edits settling look at the lane table (bPreviewStale); a build that only lays out and writes again what the field, the terraces, the paths
	// or reserved plots changed has none of it.
	bool bRoadsChanged = false;
	FCSRoadNetworkActor_Subgraph Detected;
	// CityEditGpu B1: the tiles the GPU found changed (Detected's list), and the GPU round trips the job started.
	TSet<FIntPoint> Found;
	int32 RoundTrips = 0;
	TMap<FIntPoint, TArray<int32>> Dirty;
	// Of the dirty tiles, the first Edited are an edit's, Fresh of them this build's (FTileState::Dirty).
	int32 Edited = 0;
	int32 Fresh = 0;
	TArray<FIntPoint> Written;
	TArray<int32> Batch;
	int64 Budget = MAX_int64;
	FCSRoadNetworkActor_Subgraph Drawing;
	// Detected, or Drawing when it was needed.
	FCSRoadNetworkActor_Subgraph* Graphed = nullptr;
	// Drawing was made again to count the whole batch, which its first sub-graph had not.
	bool bRecounted = false;

	// Game-thread time: before the tiles (OtherMs), in them (GameMs), and per stage, where waiting for
	// the GPU (WaitMs, bWait) is not counted; ticks waiting for it (not bWait).
	double OtherMs = 0.0;
	double GameMs = 0.0;
	double NetMs = 0.0;
	double DetectMs = 0.0;
	double DirtyMs = 0.0;
	double GraphMs = 0.0;
	double WaitMs = 0.0;
	int32 Frames = 0;

	const CSRoad::FSavedTerrain* Terrain() const { return Snapshot && Snapshot->Terrain.IsValid() ? &Snapshot->Terrain : nullptr; }
	FCSRoadNetworkActor_Subgraph* Waiting() { return Detected.Readback ? &Detected : Drawing.Readback ? &Drawing : nullptr; }
};

// A whole build (not in tiles) from its graph on: the GPU round trip of its refinement counts and geometry, waited for
// (Rebuild) or left on its way for Tick to finish once it has landed (WholeJob).
struct FCSRoadNetworkActor_WholeJob
{
	// What it builds from, held while it waits: the prefab data (the graph points into it), the snapshot lending the
	// terrain (null: none).
	TSharedPtr<FCSRoadNetworkActor_Library> Library;
	TSharedPtr<const CSRoad::FSavedNetwork> Snapshot;
	// CityEditGpu wave 13 C13: the splines and the network it was made from, for the batch buildings laid out again after the streets once its
	// map is written (RoadMapReadyForStreets, in a build that waits).
	TSharedPtr<const TArray<CSRoad::FSplineRoad>> Splines;
	TSharedPtr<const CSRoad::FSavedNetwork> Network;
	TMap<FString, UMaterialInterface*> ByBaseColor;
	bool bMarkings = false;
	bool bWait = true;
	CSRoad::FGraph Graph;
	// The road map's flags and spline of each of Graph's roads (from its spline: alley, plots; its id).
	TArray<uint32> RoadMapFlags;
	TArray<uint64> RoadMapGroups;
	// CityEditGpu C3 P5: the keys of Graph's roads for the traffic's lane table on the GPU (CSRoadLanesGpu.h).
	TArray<CSRoad::FLaneRoadKeys> LaneKeys;
	// Holds the geometry and mesh inputs until it has landed.
	TUniquePtr<CSRoad::FRefineCountsReadback> Readback;

	// Game-thread time before the round trip (GameMs, and by step), and the ticks it waited.
	double GameMs = 0.0;
	double LibraryMs = 0.0;
	double NetworkMs = 0.0;
	double GraphMs = 0.0;
	double InputMs = 0.0;
	double MeshMs = 0.0;
	// Waiting for the round trip (bWait).
	double WaitMs = 0.0;
	int32 Frames = 0;

	const CSRoad::FSavedTerrain* Terrain() const { return Snapshot && Snapshot->Terrain.IsValid() ? &Snapshot->Terrain : nullptr; }
};

// The lane resync's GPU round trip (StartLaneResync, CityEditGpu C3 P7): the whole network's geometry, its tables left out, on its way; the lane
// table is written whole from it once it has landed (TickLaneResync). Named for the whole network's preview, whose round trip it was until P7
// took the preview out.
struct FCSRoadNetworkActor_PreviewJob
{
	TSharedPtr<FCSRoadNetworkActor_Library> Library;
	TSharedPtr<const CSRoad::FSavedNetwork> Snapshot;
	CSRoad::FGraph Graph;
	// CityEditGpu C3 P5: the keys of Graph's roads when the traffic's lane table on the GPU is to be written whole from it (CSRoadNetworkPreview.h).
	TArray<CSRoad::FLaneRoadKeys> LaneKeys;
	TUniquePtr<CSRoad::FRefineCountsReadback> Readback;
	double GameMs = 0.0;
	double StartSeconds = 0.0;

	const CSRoad::FSavedTerrain* Terrain() const { return Snapshot && Snapshot->Terrain.IsValid() ? &Snapshot->Terrain : nullptr; }
};

ACSRoadNetworkActor::ACSRoadNetworkActor()
{
	// Ticks all along (TickWork): to carry out rebuilds that spline roads asked for, move traffic, and keep the content shown as
	// the network is.
	PrimaryActorTick.bStartWithTickEnabled = true;
	bBakeNanite = true;
	SetRootComponent(CreateDefaultSubobject<USceneComponent>(TEXT("Root")));
	MaterialFolder.Path = TEXT("/PCGPlugins/CS2Roads/Materials");
	DecalMaterial = TSoftObjectPtr<UMaterialInterface>(FSoftObjectPath(TEXT("/PCGPlugins/CSRoadNet/M_RoadDecal.M_RoadDecal")));
	FittedDecalMaterial = TSoftObjectPtr<UMaterialInterface>(FSoftObjectPath(TEXT("/PCGPlugins/CSRoadNet/M_RoadDecalFitted.M_RoadDecalFitted")));
}

ACSRoadNetworkActor::~ACSRoadNetworkActor() = default;

ACSRoadNetworkActor::ACSRoadNetworkActor(FVTableHelper& Helper)
	: Super(Helper)
{
}

FString ACSRoadNetworkActor::ResolveAssetDirectory() const
{
	if (!AssetDirectory.Path.IsEmpty()) return AssetDirectory.Path;
	const FString Lab = FPlatformMisc::GetEnvironmentVariable(TEXT("CS2ROADLAB"));
	return Lab.IsEmpty() ? FPaths::Combine(CSRoadDataDir(), TEXT("Prefabs")) : FPaths::Combine(Lab, TEXT("Assets"), TEXT("CS2"));
}

FString ACSRoadNetworkActor::ResolveNetworkFile() const
{
	const FString& Path = NetworkFile.FilePath;
	return Path.IsEmpty() || !FPaths::IsRelative(Path) ? Path : FPaths::Combine(CSRoadDataDir(), Path);
}

void ACSRoadNetworkActor::PostRegisterAllComponents()
{
	Super::PostRegisterAllComponents();
	// Unattached sources belong to their level's sole network; adding another changes that ownership.
	if (!IsTemplate()) if (UWorld* World = GetWorld()) for (ACSRoadNetworkActor* Other : TActorRange<ACSRoadNetworkActor>(World)) if (Other != this && Other->GetLevel() == GetLevel()) Other->RequestRebuild();
	// Levels saved before the content had its own actor hold the network's RoadMesh: loaded, it hangs on as a
	// component of nothing. It goes (unsaved, the level is not dirtied; the next save leaves it out).
	TInlineComponentArray<UCSMeshRenderComponent*> Stale(this);
	for (UCSMeshRenderComponent* Component : Stale) Component->DestroyComponent();
	// The content is transient: a loaded or duplicated network has none until it builds.
	if (!bBuildOnLoad || IsTemplate() || !GetWorld()) return;
	if (Content || (RoadTiles && RoadTiles->Num() > 0)) return;
	// Spline roads may register after this actor: build once they all have.
	RequestRebuild();
}

void ACSRoadNetworkActor::Destroyed()
{
	if (UWorld* World = GetWorld()) for (ACSRoadNetworkActor* Other : TActorRange<ACSRoadNetworkActor>(World)) if (Other != this && Other->GetLevel() == GetLevel() && !Other->IsActorBeingDestroyed()) Other->RequestRebuild();
	// CityEditGpu C3: its road map cuts no terrace any more (being destroyed, it cuts none: ACSCityFieldActor::RoadsChanged).
	TellTerraceCut();
	RemoveTerrainLayer();
	DestroyContent();
	Super::Destroyed();
}

UCSRoadTerrainRenderer* ACSRoadNetworkActor::TerrainRendererOf(const FGuid& LayerGuid) const
{
	return bShapeTerrain && TerrainLayerGuid.IsValid() && TerrainLayerGuid == LayerGuid ? TerrainRenderer.Get() : nullptr;
}

ALandscape* ACSRoadNetworkActor::EnsureTerrainLayer()
{
#if WITH_EDITOR
	ALandscape* Landscape = TerrainLandscape.Get();
	if (!Landscape || Landscape->GetWorld() != GetWorld())
	{
		TActorIterator<ALandscape> Found(GetWorld());
		Landscape = Found ? *Found : nullptr;
		TerrainLandscape = Landscape;
	}
	if (!Landscape) return nullptr;
	if (!TerrainLayerGuid.IsValid() || Landscape->GetLayerIndex(TerrainLayerGuid) == INDEX_NONE)
	{
		// A landscape that would not take the layer is not asked again (TickTerrain asks every tick).
		if (TerrainLayerRefusedBy == Landscape) return nullptr;
		// On top of the landscape's other layers: the roads have the last word on the ground under them.
		const int32 Index = Landscape->CreateLayer(FName(TEXT("CS2 Roads")), UCSRoadTerrainLayer::StaticClass());
		const FLandscapeLayer* Layer = Index != INDEX_NONE ? Landscape->GetLayerConst(Index) : nullptr;
		if (!Layer || !Layer->EditLayer)
		{
			UE_LOG(LogCSRoadNet, Warning, TEXT("%s: could not add the CS2 Roads edit layer to %s"), *GetName(), *Landscape->GetName());
			TerrainLayerRefusedBy = Landscape;
			return nullptr;
		}
		TerrainLayerGuid = Layer->EditLayer->GetGuid();
		MarkPackageDirty();
	}
	if (!TerrainRenderer) TerrainRenderer = NewObject<UCSRoadTerrainRenderer>(this, NAME_None, RF_Transient);
	return Landscape;
#else
	return nullptr;
#endif
}

void ACSRoadNetworkActor::TickTerrain()
{
#if WITH_EDITOR
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_TickTerrain);
	UWorld* World = GetWorld();
	if (!World || World->WorldType != EWorldType::Editor || IsTemplate()) return;
	if (!bShapeTerrain)
	{
		if (TerrainLayerGuid.IsValid() || TerrainRenderer) RemoveTerrainLayer();
		return;
	}
	ALandscape* Landscape = EnsureTerrainLayer();
	if (!Landscape) return;
	// Margin + Shoulder within the road map's reach: the properties' ClampMax keeps each to it, not their sum.
	CSRoad::FTerrainLayerSettings Settings;
	Settings.Influence = FMath::Clamp(TerrainInfluence, 0.0f, 1.0f);
	Settings.HeightOffset = TerrainHeightOffset;
	Settings.Margin = FMath::Clamp(TerrainMargin, 0.0f, CSRoad::TerrainMaxReach);
	Settings.Shoulder = FMath::Clamp(TerrainShoulder, 0.0f, CSRoad::TerrainMaxReach - Settings.Margin);
	if (Settings.Margin != TerrainMargin || Settings.Shoulder != TerrainShoulder)
	{
		static bool bWarned = false;
		if (!bWarned) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: Terrain Margin and Terrain Shoulder reach %.0f cm together, past the road map's %.0f cm: the terrain layer takes %.0f and %.0f cm"), *GetName(),
			TerrainMargin + TerrainShoulder, CSRoad::TerrainMaxReach, Settings.Margin, Settings.Shoulder);
		bWarned = true;
	}
	// Edits settled (EditsSettled).
	const bool bSettled = EditsSettled();
	TerrainRenderer->Follow(RoadMap, TerrainSnapshotForTest ? TerrainSnapshotForTest : PreviewTerrain, GetActorTransform(), Settings, *Landscape, TerrainLayerGuid, bSettled);
	TerrainRoads = RoadMap ? RoadMap->NumRoads() : 0;
	TerrainRenderer->TakeGroundChanges(TerrainGroundChanges, bTerrainGroundAll);
#endif
}

bool ACSRoadNetworkActor::IsTerrainPending() const
{
	return bShapeTerrain && TerrainRenderer && !TerrainRenderer->IsTerrainUpToDate();
}

bool ACSRoadNetworkActor::TakeTerrainGroundChanges(TArray<FBox2D>& OutWorldBoxes, bool& bOutAll)
{
	if (TerrainRenderer) TerrainRenderer->TakeGroundChanges(TerrainGroundChanges, bTerrainGroundAll);
	const bool bAny = bTerrainGroundAll || TerrainGroundChanges.Num() > 0;
	OutWorldBoxes = MoveTemp(TerrainGroundChanges);
	bOutAll = bTerrainGroundAll;
	TerrainGroundChanges.Reset();
	bTerrainGroundAll = false;
	return bAny;
}

void ACSRoadNetworkActor::RemoveTerrainLayer()
{
#if WITH_EDITOR
	TerrainRenderer = nullptr;
	TerrainRoads = 0;
	if (!TerrainLayerGuid.IsValid() || !GetWorld()) return;
	for (ALandscape* Landscape : TActorRange<ALandscape>(GetWorld()))
	{
		const int32 Index = Landscape->GetLayerIndex(TerrainLayerGuid);
		if (Index != INDEX_NONE) Landscape->DeleteLayer(Index);
	}
	TerrainLayerGuid.Invalidate();
	// The ground under the layer as it was, wherever the layer drew.
	TerrainGroundChanges.Reset();
	bTerrainGroundAll = true;
	MarkPackageDirty();
#endif
}

ACSRoadNetworkContent* ACSRoadNetworkActor::EnsureContent()
{
	if (Content)
	{
		if (!RoadTiles || !GroundMeshes) EnsureTileSets();
		return Content;
	}
	UWorld* World = GetWorld();
	if (!World || IsTemplate()) return nullptr;
	FActorSpawnParameters Parameters;
	Parameters.OverrideLevel = GetLevel();
	Parameters.Owner = this;
	Parameters.ObjectFlags = RF_Transient | RF_DuplicateTransient;
	Parameters.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	Parameters.bHideFromSceneOutliner = true;
	Content = World->SpawnActor<ACSRoadNetworkContent>(ACSRoadNetworkContent::StaticClass(), GetActorTransform(), Parameters);
	if (!Content) return nullptr;
	// The preview's instances lie in the network's space; the content goes where the network goes.
	Content->AttachToActor(this, FAttachmentTransformRules::SnapToTargetIncludingScale);
#if WITH_EDITOR
	Content->SetActorLabel(GetActorLabel() + TEXT(" Content"), false);
#endif
	EnsureTileSets();
	SyncContentVisibility();
	return Content;
}

void ACSRoadNetworkActor::EnsureTileSets()
{
	if (!RoadTiles) RoadTiles = NewObject<UCSTiledMeshSet>(this, NAME_None, RF_Transient);
	if (!GroundMeshes) GroundMeshes = NewObject<UCSTiledMeshSet>(this, NAME_None, RF_Transient);
	const TWeakObjectPtr<ACSRoadNetworkActor> Self(this);
	FCSTiledMeshSetup Roads;
	Roads.Owner = Content;
	Roads.Parent = Content ? Content->GetRootComponent() : nullptr;
	Roads.MeshName = TEXT("RoadTile");
	Roads.NaniteName = TEXT("NaniteTile");
	Roads.bReceivesDecals = true;
	// Until a build has been committed with what the tiles are made from now (their size among it), every tile is still to be
	// written; then those the builds left for later.
	Roads.IsPending = [Self](const FIntPoint& Key)
	{
		const ACSRoadNetworkActor* This = Self.Get();
		return This && (!This->TileState || !This->TileState->Matches(This->RoadSignature) || This->TileState->IsPending(Key));
	};
	// A tile that begins to wait to freeze wants the network's tick (WakeForFreeze): a write from outside an update does not turn it on.
	auto Wake = [Self]()
	{
		if (ACSRoadNetworkActor* This = Self.Get()) This->WakeForFreeze();
	};
	Roads.OnFreezing = Wake;
	RoadTiles->Configure(MoveTemp(Roads));
	FCSTiledMeshSetup Ground;
	Ground.Owner = Content;
	Ground.Parent = Content ? Content->GetRootComponent() : nullptr;
	Ground.MeshName = TEXT("GroundTile");
	Ground.MeshSuffix = TEXT("_Edges");
	Ground.NaniteName = TEXT("GroundNanite");
	// Textured by the world, a metre a unit.
	Ground.bFullPrecisionUVs = true;
	Ground.IsPending = [Self](const FIntPoint& Key)
	{
		const ACSRoadNetworkActor* This = Self.Get();
		if (!This) return false;
		if (!This->bGroundTilesListed || This->PendingGroundTiles.Contains(Key)) return true;
		// CityEditGpu G3: a scan on its way looks at it: whether it is to be written is not known yet.
		if (This->GroundDirty && This->GroundDirty->Scanning.Contains(Key)) return true;
		// A tile's mesh is written when its instances land, and its props with them: until then it is still to come.
		const FCSCityGroundTile* Tile = This->GroundTiles.Find(Key);
		return Tile && ((Tile->Gpu && Tile->Gpu->InFlight > 0) || (Tile->PropGpu && Tile->PropGpu->InFlight > 0));
	};
	Ground.OnFreezing = Wake;
	GroundMeshes->Configure(MoveTemp(Ground));
}

void ACSRoadNetworkActor::DestroyContent()
{
	TileJob.Reset();
	WholeJob.Reset();
	PreviewJob.Reset();
	LandWrites();
	if (RoadTiles) RoadTiles->Clear();
	if (GroundMeshes) GroundMeshes->Clear();
	if (BuildingPages) BuildingPages->Clear();
	BuildingTiles.Reset();
	ResetBuildingShapes();
	BuildingTilesCm = 0.0;
	UnloadedBuildingPages.Reset();
	SwappingInPages.Reset();
#if WITH_EDITOR
	// CityEditGpu wave 12 N2: the far views go now, their meshes let go (their components go with the content's actor below; their bakes on
	// their way are handed over, to go on elsewhere to their end). N4: a visit's page went with the pages.
	FarView.Reset();
	bFarVisit = false;
#endif
	GroundTiles.Reset();
	PendingGroundTiles.Reset();
	bGroundTilesListed = false;
	GroundCache.Reset();
	if (TileState) TileState->Reset();
	if (RoadMap) RoadMap->Reset();
	LotState.Reset();
	// CityEditGpu P8: nothing waits for the road map any more; what was held for it goes (the next base is laid out afresh).
	bLotsAwaitRoadMap = false;
	if (LotsGpu) LotsGpu->DropHeld();
	// CityEditGpu wave 13 C13: nor do the streets; their next layouts read no road until a build has written the map again.
	bStreetsAwaitRoadMap = false;
	StreetRoads.Reset();
	MarkingFits.Reset();
	// CityEditGpu C3 P6: the piers that follow the road map let go (their component goes with the content).
	if (Preview) Preview->Piers.Reset(nullptr);
	// CityEditGpu C3 P5: the traffic's lane table on the GPU let go with the network.
	if (Preview)
	{
		Preview->Lanes.Reset();
		Preview->Traffic.RetireLanes();
	}
	NumBridgePiers = SkippedBridgePiers = 0;
	if (Content) Content->Destroy();
	Content = nullptr;
	NumTiles = NumNaniteTiles = NumBuildings = NumAirBlocks = NumGroundTiles = NumNaniteGroundTiles = NumOldTiles = 0;
}

void ACSRoadNetworkActor::SyncContentVisibility()
{
	if (!Content) return;
	if (Content->IsHidden() != IsHidden()) Content->SetActorHiddenInGame(IsHidden());
#if WITH_EDITOR
	if (Content->IsTemporarilyHiddenInEditor() != IsTemporarilyHiddenInEditor()) Content->SetIsTemporarilyHiddenInEditor(IsTemporarilyHiddenInEditor());
#endif
}

void ACSRoadNetworkActor::RequestRebuild()
{
	if (SplineCache) SplineCache->bDiscover = true;
	bPendingOnly = false;
	RequestUpdate();
}

void ACSRoadNetworkActor::SplineChanged(const UCSRoadSplineComponent* Spline, bool bRemoved)
{
	if (!Spline || IsActorBeingDestroyed()) return;
	for (const AActor* Parent = Spline->GetOwner(); Parent && Parent != this; Parent = Parent->GetAttachParentActor()) if (Parent->IsA<ACSRoadNetworkContent>()) bRemoved = true;
	if (!SplineCache) SplineCache = MakeUnique<FCSRoadNetworkActor_SplineCache>();
	SplineCache->Pending.Add(Spline, bRemoved);
	bPendingOnly = false;
	RequestUpdate();
}

void ACSRoadNetworkActor::FieldChanged(const FBox2D& Box)
{
	// What reads the field, the paths and the terraces: the batch buildings and the ground over the box (laid out and written again,
	// BuildBatchBuildings, which takes the boxes in), and the streets under it, laid out again with the build. A network with neither
	// has nothing to do.
	auto HasStreets = [this]()
	{
		for (ACSCityStreetActor* Street : TActorRange<ACSCityStreetActor>(GetWorld())) if (NetworkOf(Street) == this) return true;
		return false;
	};
	if (!bBatchBuildings && !HasStreets()) return;
	if (bBatchBuildings) FieldBoxes.Add(Box);
	// CityEditGpu A1: the ground tiles the box reaches look again at what bears on them (WriteGroundTiles); a great many boxes (a long
	// wait for the ground: its building tiles pending) as one round them all.
	if (bBatchBuildings && bBuildGround && Box.bIsValid) AddGroundChange(Box);
	RequestRebuild();
}

TMap<FIntPoint, uint64> ACSRoadNetworkActor::GroundHashesForTest() const
{
	TMap<FIntPoint, uint64> Out;
	for (const TPair<FIntPoint, FCSCityGroundTile>& Pair : GroundTiles) Out.Add(Pair.Key, Pair.Value.Hash);
	return Out;
}

int32 ACSRoadNetworkActor::GroundTilesLookedAtForTest() const
{
	return GroundDirty ? GroundDirty->Looked : 0;
}

void ACSRoadNetworkActor::ForgetGroundFieldPartsForTest()
{
	// CityEditGpu G3: the next write's scan looks at every tile (the fingerprints on the GPU are kept: what changed since is written).
	if (GroundDirty) GroundDirty->bAll = true;
}

void ACSRoadNetworkActor::PropsChanged(const FBox2D& Box)
{
	// Only the props of the ground tiles written already, there and then: no rebuild, so no plot layout and no ground. Before the ground
	// is listed, or with a tile size changed since, the next build writes them, comparing every tile's prop hash.
	if (!bBuildGround || !Box.bIsValid || !GroundCache || !bGroundTilesListed || GroundCache->TileCm != GroundTileCm()) return;
	// Held: the write makes the cache anew, and the inputs it is made from must outlive that.
	const TSharedPtr<const FCSRoadGroundCache> Last = GroundCache;
	WriteGroundTiles(Last->Reserved, &Box);
}

TMap<FIntPoint, uint64> ACSRoadNetworkActor::GroundPropHashes() const
{
	TMap<FIntPoint, uint64> Out;
	for (const TPair<FIntPoint, FCSCityGroundTile>& Pair : GroundTiles) Out.Add(Pair.Key, Pair.Value.PropHash);
	return Out;
}

bool ACSRoadNetworkActor::TickWork(float DeltaSeconds)
{
	const double Start = FPlatformTime::Seconds();
	SyncContentVisibility();
	// What landed since covers tiles of old sizes; the stats as the bakes (the parent's freezing, just before) left the tiles.
	ReleaseOldTiles();
	UpdateBakeStats();
	TickAllDecalFits();
	// One build a tick: a build that goes on this tick, even one that ends, is this tick's (RunUpdate starts none).
	bBuildTicked = TileJob.IsValid() || WholeJob.IsValid();
	if (TileJob)
	{
		// A build in tiles waiting for the GPU goes on once its round trip has landed.
		FString Error;
		const bool bBuilt = AdvanceTiles(*TileJob, Error);
		if (!bBuilt || TileJob->Stage == FCSRoadNetworkActor_TileJob::EStage::Done)
		{
			const double Milliseconds = TileJob->OtherMs + TileJob->GameMs;
			TileJob.Reset();
			EndBuild(bBuilt, Error, Milliseconds);
		}
	}
	else if (WholeJob)
	{
		// A whole build waiting for the GPU goes on once its round trip has landed.
		if (WholeJob->Readback->Poll())
		{
			const double FinishStart = FPlatformTime::Seconds();
			const TUniquePtr<FCSRoadNetworkActor_WholeJob> Job = MoveTemp(WholeJob);
			FString Error;
			const bool bBuilt = FinishWholeBuild(*Job, Error);
			EndBuild(bBuilt, Error, Job->GameMs + (FPlatformTime::Seconds() - FinishStart) * 1000.0);
		}
		else WholeJob->Frames++;
	}
	// Edits have settled after a road changed (bPreviewStale): the lane table on the GPU, if an update it refused left it out of step, written
	// whole from the network as last built (StartLaneResync, CSRoadNetworkPreview.h); nothing else is made for the whole network.
	else if (bPreviewStale && !PreviewJob && EditsSettled()) StartLaneResync();
	// CityEditGpu wave 9 L8: edits have settled: the street plots of the roads that changed laid out again (CSCityLotsGpu.h).
	if (EditsSettled()) StartReslot();
	TickLaneResync();
	// CityEditGpu C3 P4: the terrain layer after the road map's update of this tick (CSRoadTerrainLayer.h).
	TickTerrain();
	// CityEditGpu C3 P6: the bridge piers that follow the road map, once edits settle, after the ground the terrain layer changed this tick.
	TickBridgePiers();
	// CityEditGpu wave 11 U: the building pages far from every view unloaded, those a view came near swapped in (CSCityFacade.h, Residency).
	TickBuildingResidency();
	if (CVarCSRoadBakeLog.GetValueOnGameThread() != 0)
	{
		const double TickMs = (FPlatformTime::Seconds() - Start) * 1000.0 + LastFreezeSeconds * 1000.0;
		if (TickMs > 2.0) UE_LOG(LogCSRoadNet, Log, TEXT("%s: tick %.1f ms (bakes %.1f ms)"), *GetName(), TickMs, LastFreezeSeconds * 1000.0);
		static double LastFrameLog = 0.0;
		if (Start - LastFrameLog > 1.0)
		{
			LastFrameLog = Start;
			UE_LOG(LogCSRoadNet, Log, TEXT("%s: frame: game %.1f ms, render %.1f ms, RHI %.1f ms, GPU %.1f ms; %d tiles, %d pending, %d baked, GPU meshes %.1f MiB"), *GetName(),
				FPlatformTime::ToMilliseconds(GGameThreadTime), FPlatformTime::ToMilliseconds(GRenderThreadTime), FPlatformTime::ToMilliseconds(GRHIThreadTime), FPlatformTime::ToMilliseconds(RHIGetGPUFrameCycles(0)),
				NumTiles, PendingTiles, NumNaniteTiles, GpuMeshMiB);
		}
	}
	TickPreview(DeltaSeconds);
#if WITH_EDITOR
	// CityEditGpu wave 8 H8: the plot hints' cursor and settings written, the hints let go when there is nothing to show (CSCityLotHints.h).
	TickLotHints(CurrentLotsGpu());
#endif
	// CityEditGpu C3: what this tick's build did to the road map (or the network's gate) told to the terraces' cut, the tick it happened.
	TellTerraceCut();
	return true;
}

bool ACSRoadNetworkActor::RunUpdate()
{
	if (bBuildTicked || TileJob || WholeJob) return false;
	// CityEditGpu G1: not while a field stroke is on or what it wrote on the GPU is still on its way back: what the build reads of the field
	// would wait for it (ACSCityFieldActor::IsReadbackPending, which lands what is back).
	if (ACSCityFieldActor::IsReadbackPending(GetWorld())) return false;
	// A whole build waits while the last one's mesh edit is on its way: writing behind it would wait for it.
	if (!bLocalUpdate && Content && Content->RoadMesh && Content->RoadMesh->IsWriteInFlight()) return false;
	// Edits and tiles alike wait while video memory is short.
	if (VideoMemoryShort(bPendingOnly ? NextTileBytes : 0))
	{
		bWaitingForVideoMemory = true;
		return false;
	}
	// Tiles left pending wait until bakes free room in the budget for the next one.
	const int64 Held = bPendingOnly ? GpuMeshBytes() : 0;
	if (bPendingOnly && Held > 0 && Held + NextTileBytes > GpuMeshBudgetBytes()) return false;
	bReuseNetwork = bPendingOnly;
	RunBuild(false);
	bReuseNetwork = false;
	return true;
}

void ACSRoadNetworkActor::GetFreezableComponents(TArray<UCSMeshRenderComponent*>& OutComponents) const
{
	if (!bLocalUpdate || !Content) return;
	if (RoadTiles) RoadTiles->GetComponents(OutComponents);
	if (GroundMeshes) GroundMeshes->GetComponents(OutComponents);
}

void ACSRoadNetworkActor::GetFreezing(TArray<UCSMeshRenderComponent*>& OutComponents) const
{
	if (!bLocalUpdate || !Content) return;
	if (RoadTiles) RoadTiles->GetFreezing(OutComponents);
	if (GroundMeshes) GroundMeshes->GetFreezing(OutComponents);
}

bool ACSRoadNetworkActor::HasFreezing() const
{
	return bLocalUpdate && Content && ((RoadTiles && RoadTiles->NumFreezing() > 0) || (GroundMeshes && GroundMeshes->NumFreezing() > 0));
}

TArray<FString> ACSRoadNetworkActor::RoadPrefabNames(const ACSRoadNetworkActor* Network)
{
	FString Error;
	const ACSRoadNetworkActor* From = Network ? Network : GetDefault<ACSRoadNetworkActor>();
	const TSharedPtr<FCSRoadNetworkActor_Library> Library = CSRoadNetworkActor_Library(From->ResolveAssetDirectory(), Error);
	TArray<FString> Names;
	if (Library) Names = Library->Assets.RoadNames();
	Names.Sort();
	return Names;
}

double ACSRoadNetworkActor::RoadWidth(const ACSRoadNetworkActor* Network, const FString& Prefab)
{
	FString Error;
	const ACSRoadNetworkActor* From = Network ? Network : GetDefault<ACSRoadNetworkActor>();
	const TSharedPtr<FCSRoadNetworkActor_Library> Library = CSRoadNetworkActor_Library(From->ResolveAssetDirectory(), Error);
	return Library && Library->Assets.HasRoad(Prefab) ? double(Library->Assets.Geometry(Prefab).m_DefaultWidth) * 100.0 : 0.0;
}

TArray<FString> ACSRoadNetworkActor::GetRoadPrefabOptions() const
{
	return RoadPrefabNames(this);
}

TArray<FVector> ACSRoadNetworkActor::LaneSnapPoints(const UCSRoadSplineComponent* Spline, TArray<int32>* PointIndices)
{
	TArray<FVector> Points;
	if (PointIndices) PointIndices->Reset();
	if (!Spline || Spline->IsClosedLoop() || Spline->GetNumberOfSplinePoints() < 2) return Points;
	const ACSRoadNetworkActor* Network = Spline->FindNetwork();
	const ACSRoadNetworkActor* From = Network ? Network : GetDefault<ACSRoadNetworkActor>();
	FString Error;
	const TSharedPtr<FCSRoadNetworkActor_Library> Library = CSRoadNetworkActor_Library(From->ResolveAssetDirectory(), Error);
	if (!Library) return Points;
	const FTransform NetworkToWorld = Network ? Network->GetActorTransform() : FTransform::Identity;
	CSRoad::FSplineRoad Road;
	Road.Prefab = Spline->Prefab;
	Road.Upgrade = CSRoadNetworkActor_Flags(Spline->Upgrade);
	for (int32 I = 0; I < Spline->GetNumberOfSplinePoints(); I++)
	{
		Road.Points.Add(CSRoadNetworkActor_ToUnity(NetworkToWorld.InverseTransformPosition(Spline->GetLocationAtSplinePoint(I, ESplineCoordinateSpace::World))));
		Road.Arrive.Add(CSRoadNetworkActor_ToUnity(NetworkToWorld.InverseTransformVector(Spline->GetArriveTangentAtSplinePoint(I, ESplineCoordinateSpace::World))));
		Road.Leave.Add(CSRoadNetworkActor_ToUnity(NetworkToWorld.InverseTransformVector(Spline->GetLeaveTangentAtSplinePoint(I, ESplineCoordinateSpace::World))));
		const ESplinePointType::Type Type = Spline->GetSplinePointType(I);
		Road.Linear.Add(Type == ESplinePointType::Linear || Type == ESplinePointType::Constant);
	}
	for (const CSRoad::FSplineLanePort& Port : CSRoad::BuildSplineLanePorts(Library->Assets, Road, From->bLeftHandTraffic))
	{
		Points.Add(NetworkToWorld.TransformPosition(CSRoadNetworkActor_ToUnreal(Port.Position)));
		if (PointIndices) PointIndices->Add(Port.Point);
	}
	return Points;
}

ACSRoadNetworkActor* ACSRoadNetworkActor::LevelSplineNetwork(const ULevel* Level)
{
	UWorld* World = Level ? Level->GetWorld() : nullptr;
	if (!World) return nullptr;
	ACSRoadNetworkActor* Found = nullptr;
	for (ACSRoadNetworkActor* Network : TActorRange<ACSRoadNetworkActor>(World))
	{
		if (Network->GetLevel() != Level) continue;
		if (Found) return nullptr;
		Found = Network;
	}
	return Found;
}

ACSRoadNetworkActor* ACSRoadNetworkActor::NetworkOf(const AActor* Actor)
{
	for (AActor* It = const_cast<AActor*>(Actor); It; It = It->GetAttachParentActor()) if (ACSRoadNetworkActor* Network = Cast<ACSRoadNetworkActor>(It)) return Network;
	return Actor ? LevelSplineNetwork(Actor->GetLevel()) : nullptr;
}

uint64 ACSRoadNetworkActor::SplineId(const UActorComponent& Spline)
{
	// Its actor's and its own name.
	const FString Identity = Spline.GetPathName(Spline.GetOwner() ? Spline.GetOwner()->GetOuter() : nullptr);
	return FXxHash64::HashBuffer(*Identity, Identity.Len() * sizeof(TCHAR)).Hash;
}

uint64 ACSRoadNetworkActor::GarageId(const AActor& Building)
{
	const FString Identity = Building.GetPathName(Building.GetOuter()) + TEXT(".Garage");
	return FXxHash64::HashBuffer(*Identity, Identity.Len() * sizeof(TCHAR)).Hash;
}

TSharedPtr<TArray<CSRoad::FSplineRoad>> ACSRoadNetworkActor::GatherSplines()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_GatherSplines);
	const double Start = FPlatformTime::Seconds();
	if (!SplineCache) SplineCache = MakeUnique<FCSRoadNetworkActor_SplineCache>();
	FCSRoadNetworkActor_SplineCache& Cache = *SplineCache;
	const FTransform NetworkToWorld = GetActorTransform();
	Cache.bDiscovered = Cache.bDiscover || !Cache.Placement.Equals(NetworkToWorld, 0.0);
	Cache.Visited = 0;
	Cache.Read = 0;
	// Consume only notices already delivered; notices arriving during gathering belong to the next build.
	TMap<TObjectKey<USplineComponent>, bool> Pending = MoveTemp(Cache.Pending);
	if (Cache.bDiscovered)
	{
		Pending.Reset();
		TArray<USplineComponent*> Components;
		GetComponents<USplineComponent>(Components);
		if (UWorld* World = GetWorld()) for (ACSRoadSplineActor* Road : TActorRange<ACSRoadSplineActor>(World)) if (Road->Spline && Road->Spline->FindNetwork() == this) Components.Add(Road->Spline.Get());
		TSet<AActor*> Seen;
		TArray<AActor*> Below;
		ForEachAttachedActors([&Below](AActor* Child) { Below.Add(Child); return true; });
		while (Below.Num() > 0)
		{
			AActor* Actor = Below.Pop(EAllowShrinking::No);
			bool bSeen = false;
			Seen.Add(Actor, &bSeen);
			// Generated meshes are outputs, never spline sources. Do not even walk their component trees.
			if (bSeen || Actor->IsA<ACSRoadNetworkContent>()) continue;
			Actor->ForEachAttachedActors([&Below](AActor* Child) { Below.Add(Child); return true; });
			if (Actor->IsA<ACSRoadSplineActor>() || Actor->IsA<ACSCityBuildingActor>() || Actor->IsA<ACSCityStreetActor>()) continue;
			TArray<USplineComponent*> Own;
			Actor->GetComponents<USplineComponent>(Own);
			Components.Append(Own);
		}
		TSet<TObjectKey<USplineComponent>> Present;
		for (USplineComponent* Component : Components)
		{
			Present.Add(Component);
			Pending.Add(Component, false);
		}
		for (const TPair<TObjectKey<USplineComponent>, FCSRoadNetworkActor_SplineCache::FEntry>& Pair : Cache.Entries) if (!Present.Contains(Pair.Key)) Pending.Add(Pair.Key, true);
		Cache.bDiscover = false;
		Cache.Placement = NetworkToWorld;
#if WITH_EDITOR
		const FString OverlayDirectory = ResolveAssetDirectory();
		if (!Cache.OverlayLeftHandTraffic.IsSet() || Cache.OverlayLeftHandTraffic.GetValue() != bLeftHandTraffic || Cache.OverlayAssetDirectory != OverlayDirectory)
		{
			for (USplineComponent* Component : Components) if (Component->IsA<UCSRoadSplineComponent>()) Component->MarkRenderStateDirty();
			Cache.OverlayLeftHandTraffic = bLeftHandTraffic;
			Cache.OverlayAssetDirectory = OverlayDirectory;
		}
#endif
	}
	Cache.FindMs = (FPlatformTime::Seconds() - Start) * 1000.0;
	TArray<CSRoad::FSplineRoad>& Splines = *Cache.Roads;
	// Garage driveways are derived and appended after the sources each build.
	for (int32 I = Cache.Sources.Num(); I < Splines.Num(); I++) Cache.InputDelta.Remove(Splines[I].Id);
	Splines.SetNum(Cache.Sources.Num(), EAllowShrinking::No);
	auto Remove = [&Cache, &Splines](const TObjectKey<USplineComponent>& Key)
	{
		const FCSRoadNetworkActor_SplineCache::FEntry* Found = Cache.Entries.Find(Key);
		if (!Found) return;
		const int32 Index = Found->Index;
		Cache.InputDelta.Remove(Splines[Index].Id);
		Cache.Sources.RemoveAtSwap(Index, 1, EAllowShrinking::No);
		Splines.RemoveAtSwap(Index, 1, EAllowShrinking::No);
		Cache.Entries.Remove(Key);
		if (Cache.Sources.IsValidIndex(Index))
		{
			Cache.Entries.FindChecked(Cache.Sources[Index]).Index = Index;
			Cache.InputDelta.Update(Splines[Index].Id, Index);
		}
	};
	for (const TPair<TObjectKey<USplineComponent>, bool>& Pair : Pending)
	{
		const USplineComponent* Component = Pair.Key.ResolveObjectPtr();
		const UCSRoadSplineComponent* Road = Cast<UCSRoadSplineComponent>(Component);
		if (Pair.Value || !IsValid(Component) || !Component->IsRegistered() || (Component->GetOwner() && Component->GetOwner()->IsActorBeingDestroyed()) || (Road && Road->FindNetwork() != this))
		{
			Remove(Pair.Key);
			continue;
		}
		Cache.Visited++;
		const int32 Count = Component->GetNumberOfSplinePoints();
		if (Count < 2)
		{
			Remove(Pair.Key);
			continue;
		}
		const FTransform ComponentToWorld = Component->GetComponentTransform();
		FCSRoadNetworkActor_SplineCache::FEntry& Entry = Cache.Entries.FindOrAdd(Pair.Key);
		if (Entry.Index != INDEX_NONE && Road && Entry.Matches(*Road, ComponentToWorld, NetworkToWorld)) continue;
		if (Entry.Index == INDEX_NONE)
		{
			Entry.Index = Cache.Sources.Add(Pair.Key);
			Splines.AddDefaulted();
		}
		auto Position = [&](const FVector& Local) { return CSRoadNetworkActor_ToUnity(NetworkToWorld.InverseTransformPosition(ComponentToWorld.TransformPosition(Local))); };
		auto Direction = [&](const FVector& Local) { return CSRoadNetworkActor_ToUnity(NetworkToWorld.InverseTransformVector(ComponentToWorld.TransformVector(Local))); };
		CSRoad::FSplineRoad& Out = Splines[Entry.Index];
		if (Out.Id != 0) Cache.InputDelta.Remove(Out.Id);
		Out = CSRoad::FSplineRoad();
		Cache.Read++;
		Out.Name = Component->GetOwner() ? Component->GetOwner()->GetActorNameOrLabel() : Component->GetName();
		Out.Id = SplineId(*Component);
		Cache.InputDelta.Update(Out.Id, Entry.Index);
		Out.Prefab = Road ? Road->Prefab : DefaultSplinePrefab;
		Out.Upgrade = Road ? CSRoadNetworkActor_Flags(Road->Upgrade) : CSRoad::CompositionFlags{};
		Out.bAdjust = Road ? Road->bAdjustSegments : true;
		Out.bAlley = Road && Road->Tier == ECSRoadTier::Alley;
		Out.bClosed = Component->IsClosedLoop();
		for (int32 I = 0; I < Count; I++)
		{
			Out.Points.Add(Position(Component->GetLocationAtSplinePoint(I, ESplineCoordinateSpace::Local)));
			Out.Arrive.Add(Direction(Component->GetArriveTangentAtSplinePoint(I, ESplineCoordinateSpace::Local)));
			Out.Leave.Add(Direction(Component->GetLeaveTangentAtSplinePoint(I, ESplineCoordinateSpace::Local)));
			const ESplinePointType::Type Type = Component->GetSplinePointType(I);
			Out.Linear.Add(Type == ESplinePointType::Linear || Type == ESplinePointType::Constant);
			CSRoad::FSplinePointData& Data = Out.Data.AddDefaulted_GetRef();
			if (!Road || !Road->RoadMetadata || !Road->RoadMetadata->Points.IsValidIndex(I)) continue;
			const FCSRoadSplinePoint& Point = Road->RoadMetadata->Points[I];
			Data.NodeOffset = Direction(Point.NodeOffset);
			Data.NodePrefab = Point.NodePrefab;
			Data.bNodeElevation = Point.bNodeElevation;
			Data.NodeElevation = CSRoad::float2(static_cast<float>(Point.NodeElevation.X), static_cast<float>(Point.NodeElevation.Y));
			Data.NodeUpgrade = CSRoadNetworkActor_Flags(Point.NodeUpgrade);
			Data.bSegmentElevation = Point.bSegmentElevation;
			Data.SegmentElevation = CSRoad::float2(static_cast<float>(Point.SegmentElevation.X), static_cast<float>(Point.SegmentElevation.Y));
			Data.bOutside = Point.bOutsideConnection;
		}
		if (!Road) continue;
		Entry.Revision = Road->Revision;
		Entry.NumPoints = Count;
		Entry.bClosed = Out.bClosed;
		Entry.Prefab = Road->Prefab;
		Entry.Tier = Road->Tier;
		Entry.bAdjust = Road->bAdjustSegments;
		Entry.Upgrade = Road->Upgrade;
		Entry.ComponentToWorld = ComponentToWorld;
		Entry.NetworkToWorld = NetworkToWorld;
		Entry.ComponentName = Component->GetFName();
		Entry.OwnerName = Component->GetOwner() ? Component->GetOwner()->GetFName() : NAME_None;
	}
	Cache.Hits = Cache.Sources.Num() - Cache.Read;
	return Cache.Roads;
}

const TArray<CSRoad::FSplineRoad>& ACSRoadNetworkActor::GatherSplinesForTest()
{
	return *GatherSplines();
}

FIntVector ACSRoadNetworkActor::SplineGatherCountsForTest() const
{
	return SplineCache ? FIntVector(SplineCache->Visited, SplineCache->Read, SplineCache->bDiscovered ? 1 : 0) : FIntVector::ZeroValue;
}

void ACSRoadNetworkActor::AddGarageRoads(TArray<CSRoad::FSplineRoad>& Splines, CSRoad::FAssets& Assets)
{
	NumGarages = 0;
	NumJoinedGarages = 0;
	GaragesOnSmallRoads.Reset();
	ManualGarageStatus.Reset();
	UWorld* World = GetWorld();
	if (!World) return;
	const FTransform NetworkToWorld = GetActorTransform();
	auto ToNetwork = [&NetworkToWorld](const FVector& Point) { return CSRoadNetworkActor_ToUnity(NetworkToWorld.InverseTransformPosition(Point)); };
	// Every building's footprint is in the way of the driveways.
	TArray<ACSCityBuildingActor*> Buildings;
	TArray<CSCity::FObstacle> Obstacles;
	for (ACSCityBuildingActor* Building : TActorRange<ACSCityBuildingActor>(World))
	{
		if (NetworkOf(Building) != this) continue;
		CSCity::FObstacle& Obstacle = Obstacles.AddDefaulted_GetRef();
		Obstacle.Name = Building->GetActorNameOrLabel();
		for (const FVector2D& Corner : Building->Footprint())
		{
			const FVector3d Point = ToNetwork(FVector(Corner, Building->GetActorLocation().Z));
			Obstacle.Outline.Add(FVector2d(Point.X, Point.Z));
		}
		Buildings.Add(Building);
	}
	// CityLotEdit: and the field's manual buildings, each in the way; those with a garage this network joins (the network of the building placed
	// by hand they were taken in from) get a driveway as such a building does.
	// Each with its obstacle's index (what its own driveway may start inside).
	TArray<TPair<const FCSCityManualLot*, int32>> ManualGarages;
	if (const ACSCityFieldActor* Field = ACSCityFieldActor::Find(World))
	{
		for (const FCSCityManualLot& Lot : Field->GetManualLots())
		{
			if (Lot.Corners.Num() < 3) continue;
			const int32 Own = Obstacles.Num();
			CSCity::FObstacle& Obstacle = Obstacles.AddDefaulted_GetRef();
			Obstacle.Name = FString::Printf(TEXT("Manual building %lld"), Lot.Id);
			for (const FVector2D& Corner : Lot.Corners)
			{
				const FVector3d Point = ToNetwork(FVector(Corner, Lot.Base));
				Obstacle.Outline.Add(FVector2d(Point.X, Point.Z));
			}
			if (Lot.bHasGarage && Lot.GarageNetwork.Get() == this) ManualGarages.Emplace(&Lot, Own);
		}
	}
	TArray<CSRoad::FSplineRoad> Driveways;
	for (int32 B = 0; B < Buildings.Num(); B++)
	{
		ACSCityBuildingActor* Building = Buildings[B];
		Building->GarageStatus.Reset();
		FVector Door;
		FVector Facing;
		if (!Building->GarageDoor(Door, Facing)) continue;
		NumGarages++;
		CSCity::FGarage Garage;
		Garage.Name = Building->GetActorNameOrLabel() + TEXT(" driveway");
		Garage.Id = GarageId(*Building);
		Garage.Prefab = Building->GarageRoad;
		Garage.Door = ToNetwork(Door);
		const FVector3d Ahead = ToNetwork(Door + Facing * 100.0) - Garage.Door;
		Garage.Facing = FVector2d(Ahead.X, Ahead.Z).GetSafeNormal();
		Garage.Reach = Building->GarageReach;
		Garage.Clearance = SplineSettings.AlleyClearance;
		Garage.Own = B;
		CSRoad::FSplineRoad Driveway;
		const CSRoad::FSplineRoad* Target = nullptr;
		if (!CSCity::Driveway(Garage, Splines, Obstacles, Assets, Driveway, Building->GarageStatus, &Target)) continue;
		// On a small road it counts once the network shows the way on to a main road (CheckGarageReach).
		if (Target->bAlley) GaragesOnSmallRoads.Add({ Building, 0, Driveway.Points.Num() > 0 ? Garage.Id : Target->Id });
		else NumJoinedGarages++;
		if (Driveway.Points.Num() > 0) Driveways.Add(MoveTemp(Driveway));
	}
	// CityLotEdit: the manual buildings' garages, after them (their obstacles index after the buildings placed by hand).
	for (const TPair<const FCSCityManualLot*, int32>& Manual : ManualGarages)
	{
		const FCSCityManualLot& Lot = *Manual.Key;
		FString& Status = ManualGarageStatus.Add(Lot.Id);
		FVector Door;
		FVector Facing;
		if (!Lot.GarageDoor(Door, Facing)) continue;
		NumGarages++;
		CSCity::FGarage Garage;
		Garage.Name = FString::Printf(TEXT("Manual building %lld driveway"), Lot.Id);
		// The id it had as a building placed by hand (else one of its own): the same driveway road.
		Garage.Id = Lot.GarageId != 0 ? Lot.GarageId : (uint64(Lot.Id) * 0x9E3779B97F4A7C15ull) ^ 0x6761726167650000ull;
		Garage.Prefab = Lot.GarageRoad;
		Garage.Door = ToNetwork(Door);
		const FVector3d Ahead = ToNetwork(Door + Facing * 100.0) - Garage.Door;
		Garage.Facing = FVector2d(Ahead.X, Ahead.Z).GetSafeNormal();
		Garage.Reach = Lot.GarageReach;
		Garage.Clearance = SplineSettings.AlleyClearance;
		Garage.Own = Manual.Value;
		CSRoad::FSplineRoad Driveway;
		const CSRoad::FSplineRoad* Target = nullptr;
		if (!CSCity::Driveway(Garage, Splines, Obstacles, Assets, Driveway, Status, &Target)) continue;
		if (Target->bAlley) GaragesOnSmallRoads.Add({ nullptr, Lot.Id, Driveway.Points.Num() > 0 ? Garage.Id : Target->Id });
		else NumJoinedGarages++;
		if (Driveway.Points.Num() > 0) Driveways.Add(MoveTemp(Driveway));
	}
	Splines.Append(MoveTemp(Driveways));
}

void ACSRoadNetworkActor::CheckGarageReach(const TArray<CSRoad::FSplineRoad>& Splines, const TArray<CSRoad::FRoadSpec>& Roads)
{
	if (GaragesOnSmallRoads.IsEmpty()) return;
	TMap<uint64, const CSRoad::FSplineRoad*> ById;
	for (const CSRoad::FSplineRoad& Spline : Splines) ById.Add(Spline.Id, &Spline);
	// The edges at each node.
	TMultiMap<int32, int32> AtNode;
	for (int32 R = 0; R < Roads.Num(); R++)
	{
		AtNode.Add(Roads[R].SourceStart, R);
		AtNode.Add(Roads[R].SourceEnd, R);
	}
	for (const FGarageOnSmallRoad& Garage : GaragesOnSmallRoads)
	{
		// A building placed by hand's status, or (CityLotEdit) a manual building's.
		ACSCityBuildingActor* Building = Garage.Building.Get();
		FString* Status = Building ? &Building->GarageStatus : Garage.ManualId != 0 ? ManualGarageStatus.Find(Garage.ManualId) : nullptr;
		if (!Status) continue;
		// Breadth first from the edges of the spline the way starts on, to the nearest edge of a main road.
		TArray<int32> Queue;
		for (int32 R = 0; R < Roads.Num(); R++) if (Roads[R].Spline == Garage.Start) Queue.Add(R);
		TSet<int32> Seen(Queue);
		const CSRoad::FSplineRoad* Reached = nullptr;
		for (int32 Q = 0; Q < Queue.Num(); Q++)
		{
			const CSRoad::FRoadSpec& Road = Roads[Queue[Q]];
			const CSRoad::FSplineRoad* const* Spline = ById.Find(Road.Spline);
			if (Spline && !(*Spline)->bAlley)
			{
				Reached = *Spline;
				break;
			}
			for (const int32 Node : { Road.SourceStart, Road.SourceEnd })
			{
				for (auto It = AtNode.CreateConstKeyIterator(Node); It; ++It)
				{
					bool bSeen = false;
					Seen.Add(It.Value(), &bSeen);
					if (!bSeen) Queue.Add(It.Value());
				}
			}
		}
		if (Reached)
		{
			NumJoinedGarages++;
			*Status += FString::Printf(TEXT("; on to %s"), *Reached->Name);
		}
		else *Status += TEXT("; it leads to no main road");
	}
}

bool ACSRoadNetworkActor::ConvertToSplines()
{
#if WITH_EDITOR
	UWorld* World = GetWorld();
	if (!World) return false;
	FString Error;
	const TSharedPtr<FCSRoadNetworkActor_Library> Library = CSRoadNetworkActor_Library(ResolveAssetDirectory(), Error);
	const TSharedPtr<const CSRoad::FSavedNetwork> Network = Library ? CSRoadNetworkActor_Network(ResolveNetworkFile(), Library->Assets, false, Error) : nullptr;
	if (!Network)
	{
		LastError = Error;
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s"), *GetName(), *Error);
		return false;
	}
	for (ACSRoadSplineActor* Road : TActorRange<ACSRoadSplineActor>(World))
	{
		if (Road->GetAttachParentActor() != this) continue;
		LastError = TEXT("Spline roads already hang under this network; delete them before converting again");
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s"), *GetName(), *LastError);
		return false;
	}
	TArray<CSRoad::FSplineRoad> Splines;
	CSRoad::ChainNetwork(Network->Nodes, Network->Roads, Splines);

	const FScopedTransaction Transaction(NSLOCTEXT("CSRoadNet", "ConvertToSplines", "Convert Road Network to Splines"));
	Modify();
	FActorSpawnParameters Parameters;
	Parameters.OverrideLevel = GetLevel();
	for (const CSRoad::FSplineRoad& Road : Splines)
	{
		ACSRoadSplineActor* Actor = World->SpawnActor<ACSRoadSplineActor>(ACSRoadSplineActor::StaticClass(), FTransform::Identity, Parameters);
		if (!Actor || !Actor->Spline) continue;
		// The actor sits on the road's first point; its points are relative to it.
		const FVector First = CSRoadNetworkActor_ToUnreal(Road.Points[0]);
		Actor->AttachToActor(this, FAttachmentTransformRules::KeepRelativeTransform);
		Actor->SetActorRelativeTransform(FTransform(First));
		Actor->SetActorLabel(Road.Name);
		UCSRoadSplineComponent* Spline = Actor->Spline;
		Spline->Prefab = Road.Prefab;
		Spline->Upgrade = CSRoadNetworkActor_Flags(Road.Upgrade);
		Spline->bAdjustSegments = Road.bAdjust;
		Spline->ClearSplinePoints(false);
		for (int32 I = 0; I < Road.Points.Num(); I++) Spline->AddSplinePoint(CSRoadNetworkActor_ToUnreal(Road.Points[I]) - First, ESplineCoordinateSpace::Local, false);
		for (int32 I = 0; I < Road.Points.Num(); I++) Spline->SetTangentsAtSplinePoint(I, CSRoadNetworkActor_ToUnreal(Road.Arrive[I]), CSRoadNetworkActor_ToUnreal(Road.Leave[I]), ESplineCoordinateSpace::Local, false);
		Spline->SetClosedLoop(Road.bClosed, false);
		Spline->UpdateSpline();
		TArray<FCSRoadSplinePoint>& Points = Spline->RoadMetadata->Points;
		Points.SetNum(Road.Points.Num());
		for (int32 I = 0; I < Road.Points.Num(); I++)
		{
			const CSRoad::FSplinePointData& Data = Road.Data[I];
			Points[I].NodeOffset = CSRoadNetworkActor_ToUnreal(Data.NodeOffset);
			Points[I].NodePrefab = Data.NodePrefab;
			Points[I].bNodeElevation = Data.bNodeElevation;
			Points[I].NodeElevation = FVector2D(Data.NodeElevation.x, Data.NodeElevation.y);
			Points[I].NodeUpgrade = CSRoadNetworkActor_Flags(Data.NodeUpgrade);
			Points[I].bSegmentElevation = Data.bSegmentElevation;
			Points[I].SegmentElevation = FVector2D(Data.SegmentElevation.x, Data.SegmentElevation.y);
			Points[I].bOutsideConnection = Data.bOutside;
		}
	}
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: %d edges of %s converted to %d spline roads"), *GetName(), Network->Roads.Num(), *ResolveNetworkFile(), Splines.Num());
	bLeftHandTraffic = Network->bLeftHandTraffic;
	Rebuild();
	return true;
#else
	return false;
#endif
}

AActor* ACSRoadNetworkActor::ConvertTerrainToLandscape(UMaterialInterface* Material)
{
#if WITH_EDITOR
	UWorld* World = GetWorld();
	if (!World) return nullptr;
	FString Error;
	const TSharedPtr<FCSRoadNetworkActor_Library> Library = CSRoadNetworkActor_Library(ResolveAssetDirectory(), Error);
	const TSharedPtr<const CSRoad::FSavedNetwork> Snapshot = Library ? CSRoadNetworkActor_Network(ResolveNetworkFile(), Library->Assets, true, Error) : nullptr;
	if (Snapshot && !Snapshot->Terrain.IsValid()) Error = TEXT("The snapshot has no terrain");
	else if (Snapshot && TActorIterator<ALandscapeProxy>(World)) Error = TEXT("The level has a landscape already; delete it before converting again");
	if (!Snapshot || !Error.IsEmpty())
	{
		LastError = Error;
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s"), *GetName(), *Error);
		return nullptr;
	}
	// A vertex per texel of the playable map, as many whole components as it holds, cropped evenly; the rows
	// run the other way (Unity z is UE -Y).
	const CSRoad::FSavedTerrain& Terrain = Snapshot->Terrain;
	const CSRoad::FSavedTerrain::FMap& Map = Terrain.Playable;
	constexpr int32 QuadsPerSection = 127;
	constexpr int32 Sections = 2;
	const int32 Components = (FMath::Min(Map.Width, Map.Height) - 1) / (QuadsPerSection * Sections);
	if (Components < 1)
	{
		LastError = TEXT("The snapshot's terrain map is too small for a landscape component");
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s"), *GetName(), *LastError);
		return nullptr;
	}
	const int32 Size = Components * QuadsPerSection * Sections + 1;
	const int32 I0 = (Map.Width - Size) / 2;
	const int32 J0 = (Map.Height - Size) / 2;
	TArray<uint16> Heights;
	Heights.SetNumUninitialized(Size * Size);
	for (int32 Y = 0; Y < Size; Y++) FMemory::Memcpy(&Heights[Y * Size], &Map.Data[(J0 + Size - 1 - Y) * Map.Width + I0], Size * sizeof(uint16));
	// The texels' centres in the network's space as UE cm. A landscape height unit is Scale.Z / 128 cm from
	// 32768, a map's HeightScaleOffset.x / 65535 m from 0; half a metre lower.
	const double TexelX = double(Map.Size.x) / Map.Width;
	const double TexelZ = double(Map.Size.y) / Map.Height;
	const double Unit = double(Terrain.HeightScaleOffset.x) / 65535.0 * 100.0;
	const FVector Location((Map.Offset.x + (I0 + 0.5) * TexelX) * 100.0, -(Map.Offset.y + (J0 + Size - 0.5) * TexelZ) * 100.0, double(Terrain.HeightScaleOffset.y) * 100.0 + 32768.0 * Unit - 50.0);
	const FTransform Placement = FTransform(FQuat::Identity, Location, FVector(TexelX * 100.0, TexelZ * 100.0, Unit * 128.0)) * GetActorTransform();

	const FScopedTransaction Transaction(NSLOCTEXT("CSRoadNet", "ConvertTerrainToLandscape", "Convert Road Network Terrain to Landscape"));
	FActorSpawnParameters Parameters;
	Parameters.OverrideLevel = GetLevel();
	ALandscape* Landscape = World->SpawnActor<ALandscape>(ALandscape::StaticClass(), FTransform(Placement.GetRotation(), Placement.GetLocation()), Parameters);
	if (!Landscape) return nullptr;
	Landscape->LandscapeMaterial = Material ? Material : LoadObject<UMaterialInterface>(nullptr, TEXT("/PCGPlugins/CSRoadNet/M_SplineRoadDemoGround.M_SplineRoadDemoGround"));
	Landscape->SetActorRelativeScale3D(Placement.GetScale3D());
	// As the landscape editor does: a lighting LOD that keeps Lightmass in bounds.
	Landscape->StaticLightingLOD = FMath::DivideAndRoundUp(FMath::CeilLogTwo((Size * Size) / (2048 * 2048) + 1), uint32(2));
	TMap<FGuid, TArray<uint16>> HeightData;
	HeightData.Add(FGuid(), MoveTemp(Heights));
	TMap<FGuid, TArray<FLandscapeImportLayerInfo>> LayerData;
	LayerData.Add(FGuid());
	Landscape->Import(FGuid::NewGuid(), 0, 0, Size - 1, Size - 1, Sections, QuadsPerSection, HeightData, TEXT(""), LayerData, ELandscapeImportAlphamapType::Additive, TArrayView<const FLandscapeLayer>());
	if (ULandscapeInfo* Info = Landscape->GetLandscapeInfo()) Info->UpdateLayerInfoMap(Landscape);
	Landscape->SetActorLabel(GetActorLabel() + TEXT(" Terrain"));
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: the terrain of %s as a %d x %d landscape (%d x %d components), %.1f m a quad"), *GetName(), *ResolveNetworkFile(), Size, Size, Components, Components, TexelX);
	return Landscape;
#else
	return nullptr;
#endif
}

#if WITH_EDITOR
void ACSRoadNetworkActor::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	const FProperty* Property = PropertyChangedEvent.MemberProperty;
	if (Property && Property->GetMetaData(TEXT("Category")) == TEXT("CS2 Road|Traffic"))
	{
		// Visibility and simulation settings do not invalidate the road's GPU buffers. CityEditGpu C4: the signals and running in the editor
		// are TickPreview's, followed every frame; the rest starts the traffic afresh.
		const FName TrafficProperty = PropertyChangedEvent.GetPropertyName();
		if (TrafficProperty == GET_MEMBER_NAME_CHECKED(ACSRoadNetworkActor, bShowTraffic)) SetShowTraffic(bShowTraffic);
		else if (TrafficProperty != GET_MEMBER_NAME_CHECKED(ACSRoadNetworkActor, bTrafficSignals) && TrafficProperty != GET_MEMBER_NAME_CHECKED(ACSRoadNetworkActor, bTrafficInEditor)) ResetTraffic();
		return;
	}
	// The terrain layer takes its settings itself once they have held a moment (TickTerrain, CSRoadTerrainLayer.h); the roads stay as they are.
	if (Property && Property->GetMetaData(TEXT("Category")) == TEXT("CS2 Road|Terrain")) return;
	if (Property && Property->GetMetaData(TEXT("Category")) == TEXT("CS2 Road|Bridge"))
	{
		// CityEditGpu C3 P6: the piers that follow the road map take their settings once edits settle (TickBridgePiers; a slider dragged
		// settles first), the material at once; nothing to build.
		if (Content && Content->BridgePiers) Content->BridgePiers->SetMaterial(0, BridgePierMaterial);
		LastBuildSeconds = FPlatformTime::Seconds();
		return;
	}
	// CityEditGpu wave 12 D (the user's ruling of 2026-12-11: the default base box of a set size): Lots.BaseSide set, a box in Lots.BaseArea
	// over an area made a square of that side about its middle (a box not valid is given one of that side at the build; one of no area, no
	// base, stays). Once the value is set: a slider dragged has the base laid out again once, as it is let go, not every frame. In the
	// property's transaction: undone with it.
	const bool bLots = Property && Property->GetFName() == GET_MEMBER_NAME_CHECKED(ACSRoadNetworkActor, Lots);
	const bool bSideSet = bLots && PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(FCSCityLotSettings, BaseSide)
		&& PropertyChangedEvent.ChangeType != EPropertyChangeType::Interactive;
	if (bSideSet && Lots.BaseArea.bIsValid)
	{
		FBox2D Set(ForceInit);
		Set += Lots.BaseArea.Min;
		Set += Lots.BaseArea.Max;
		const FVector2D Half(FMath::Max(double(Lots.BaseSide), 10.0) * 0.5);
		if (Set.Max.X > Set.Min.X && Set.Max.Y > Set.Min.Y) Lots.BaseArea = FBox2D(Set.GetCenter() - Half, Set.GetCenter() + Half);
	}
	// A slider dragged in the details panel changes a property many times a frame: the network builds
	// once on the next tick.
	RequestRebuild();
}

void ACSRoadNetworkActor::PostEditMove(bool bFinished)
{
	Super::PostEditMove(bFinished);
	// The resident streams are world space, so the geometry follows the actor only by rebuilding, on
	// every tick while it is dragged.
	RequestRebuild();
}
#endif

void ACSRoadNetworkActor::Rebuild()
{
	if (SplineCache) SplineCache->bDiscover = true;
	// A build waiting for the GPU gives way: it has written nothing yet.
	TileJob.Reset();
	WholeJob.Reset();
	RunBuild(true);
}

void ACSRoadNetworkActor::RebuildAndRelayout()
{
	// CityEditGpu wave 8 L8 (CSCityLotsGpu.h): the base from the roads there are now, then the build.
	bRelayoutLots = true;
	Rebuild();
}

bool ACSRoadNetworkActor::IsBuilding() const
{
	return TileJob.IsValid() || WholeJob.IsValid();
}

bool ACSRoadNetworkActor::IsPreviewPending() const
{
	return bPreviewStale || PreviewJob.IsValid();
}

bool ACSRoadNetworkActor::EditsSettled() const
{
	return !TileJob && !WholeJob && !IsUpdatePending() && FPlatformTime::Seconds() - LastBuildSeconds > CSRoad::EditsSettleSeconds;
}

void ACSRoadNetworkActor::RunBuild(bool bWait)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_RunBuild);
	const double StartTime = FPlatformTime::Seconds();
	// What spline roads asked for until now is in this build. A lane resync on its way is of the network before it, and goes: the network waits
	// for edits to settle again (a build that changes no road would not have it wait), when the table, if still out of step, is written whole
	// from the network then (CSRoadNetworkPreview.h).
	ConsumeUpdateRequest();
	bWaitingForVideoMemory = false;
	if (PreviewJob) bPreviewStale = true;
	PreviewJob.Reset();
	FString Error;
	const bool bBuilt = BuildRoads(bWait, Error);
	const double Milliseconds = (FPlatformTime::Seconds() - StartTime) * 1000.0;
	// Left waiting for the GPU: Tick ends it.
	if (bBuilt && TileJob)
	{
		TileJob->OtherMs = Milliseconds - TileJob->GameMs;
		return;
	}
	if (bBuilt && WholeJob)
	{
		WholeJob->GameMs = Milliseconds;
		return;
	}
	EndBuild(bBuilt, Error, Milliseconds);
}

void ACSRoadNetworkActor::EndBuild(bool bBuilt, const FString& Error, double Milliseconds)
{
	RoadMapReadyForGround();
	if (bBuilt) LastError.Reset();
	else
	{
		LastError = Error;
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s"), *GetName(), *Error);
	}
	// CityEditGpu wave 5 S: when this build ended, before ReleaseOldTiles, which keeps the tiles it left empty until edits settle.
	LastBuildSeconds = FPlatformTime::Seconds();
	ReleaseOldTiles();
	UpdateBakeStats();
	PendingTiles = (TileState ? TileState->NumPending() : 0) + PendingBuildingTiles;
	// The sign of it otherwise is a build that writes none of its tiles and leaves them all pending.
	if (bWaitingForVideoMemory) UE_LOG(LogCSRoadNet, Log, TEXT("%s: stopped for want of video memory: %.0f MiB free, %d wanted (Min Free Video Memory); %d tiles wait"), *GetName(), FreeVideoMemoryMiB, MinFreeVideoMemory, PendingTiles);
	// The tiles past the batch go on the next ticks, until none are left or a build fails. An edit made
	// while the build waited for the GPU has asked for a whole build already.
	if (!IsUpdatePending())
	{
		bPendingOnly = PendingTiles > 0 && LastError.IsEmpty();
		if (bPendingOnly) RequestUpdate();
	}
	BuildMilliseconds = float(Milliseconds);
	// CityEditGpu C3: what the build did to the road map told to the terraces' cut (a build that waited ticks nothing in between).
	TellTerraceCut();
}

// CityEditGpu C3 P7 (CSRoadNetworkPreview.h): edits settled with the traffic's lane table on the GPU out of step (an update it refused): the
// whole network as last built made into a graph and GPU geometry again, its tables left out; TickLaneResync writes the table whole once the
// geometry has landed. In step, nothing is made. The round trip is PreviewJob's: a build that starts drops it, and edits settling looks at the
// table again (RunBuild).
void ACSRoadNetworkActor::StartLaneResync()
{
	bPreviewStale = false;
	PreviewJob.Reset();
	if (!Preview || !Preview->Lanes.NeedsReplaceAll() || !PreviewRoads || PreviewRoads->Roads.Num() == 0) return;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_LaneResync);
	const double StartTime = FPlatformTime::Seconds();
	FString Error;
	TUniquePtr<FCSRoadNetworkActor_PreviewJob> Job = MakeUnique<FCSRoadNetworkActor_PreviewJob>();
	Job->Library = CSRoadNetworkActor_Library(ResolveAssetDirectory(), Error);
	Job->Snapshot = PreviewTerrain && PreviewTerrain->Terrain.IsValid() ? PreviewTerrain : nullptr;
	Job->Graph.bLeftHandTraffic = PreviewRoads->bLeftHandTraffic;
	CSRoad::FGpuGeometryInput Geometry;
	TArray<CSRoad::FRoadSpec> OrderedStorage;
	const TArray<CSRoad::FRoadSpec>& Ordered = CSRoadNetworkActor_OrderedRoads(PreviewRoads->Roads, SplineCache ? &SplineCache->Network : nullptr, OrderedStorage);
	if (!Job->Library || !Job->Graph.Build(Job->Library->Assets, Ordered, PreviewRoads->Nodes, Error) || !Geometry.Build(Job->Graph, Job->Library->Assets, Job->Terrain(), Error))
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: the traffic lane table could not be written whole: %s"), *GetName(), *Error);
		return;
	}
	// Its roads keyed as the builds in tiles key them (CSRoadNetworkPreview.h).
	CSRoad::FTileNetwork Keyed;
	Keyed.Build(Ordered, PreviewRoads->Nodes, CSRoad::FTileFrame());
	Job->LaneKeys = CSRoad::LaneKeys(Job->Graph, {}, Keyed);
	// The geometry comes back from the GPU a frame or two later (TickLaneResync), without the edge and node tables: nothing here reads them.
	CSRoad::FRefineCountsExtra NoTables;
	NoTables.bTables = false;
	Job->Readback = MakeUnique<CSRoad::FRefineCountsReadback>(MoveTemp(Geometry), CSRoad::FGpuRoadMeshInput(), Job->Snapshot, MoveTemp(NoTables));
	Job->StartSeconds = StartTime;
	Job->GameMs = (FPlatformTime::Seconds() - StartTime) * 1000.0;
	PreviewJob = MoveTemp(Job);
}

void ACSRoadNetworkActor::TickLaneResync()
{
	if (!PreviewJob || !PreviewJob->Readback->Poll()) return;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_LaneResyncLand);
	const double StartTime = FPlatformTime::Seconds();
	const TUniquePtr<FCSRoadNetworkActor_PreviewJob> Job = MoveTemp(PreviewJob);
	FString Error;
	CSRoad::FGpuGeometryInput Geometry;
	CSRoad::FGpuRoadMeshInput NoInstances;
	CSRoad::FGpuGeometryResult NoTables;
	CSRoad::FPooledGeometry Kept;
	if (!Job->Readback->Finish(Geometry, NoInstances, NoTables, Kept, Error))
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: the traffic lane table could not be written whole: %s"), *GetName(), *Error);
		return;
	}
	if (!Preview || !Preview->Lanes.NeedsReplaceAll()) return;
	CSRoad::FLaneUpdate Update;
	Update.Graph = &Job->Graph;
	Update.Geometry = Kept;
	Update.Keys = MoveTemp(Job->LaneKeys);
	Update.bReplaceAll = true;
	UpdateTrafficLanes(MoveTemp(Update), false);
	LaneResyncs++;
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: traffic lane table written whole once edits settled (it was out of step): %d roads; %.0f ms (graph %.0f ms, then the GPU geometry %.0f ms later)"), *GetName(),
		Job->Graph.Roads.Num(), Job->GameMs + (FPlatformTime::Seconds() - StartTime) * 1000.0, Job->GameMs, (StartTime - Job->StartSeconds) * 1000.0);
}

bool ACSRoadNetworkActor::BuildRoads(bool bWait, FString& OutError)
{
	if (!EnsureContent())
	{
		OutError = TEXT("No world to build in");
		return false;
	}
	double LapStart = FPlatformTime::Seconds();
	auto Lap = [&LapStart]()
	{
		const double Now = FPlatformTime::Seconds();
		const double Milliseconds = (Now - LapStart) * 1000.0;
		LapStart = Now;
		return Milliseconds;
	};
	TSharedPtr<FCSRoadNetworkActor_Library> Library = CSRoadNetworkActor_Library(ResolveAssetDirectory(), OutError);
	if (!Library) return false;
	const double LibraryMs = Lap();
	// The snapshot lends its terrain.
	TSharedPtr<const CSRoad::FSavedNetwork> Snapshot;
	if (bUseTerrain && !NetworkFile.FilePath.IsEmpty())
	{
		Snapshot = CSRoadNetworkActor_Network(ResolveNetworkFile(), Library->Assets, true, OutError);
		if (!Snapshot) return false;
	}
	const CSRoad::FSavedTerrain* Terrain = Snapshot && Snapshot->Terrain.IsValid() ? &Snapshot->Terrain : nullptr;
	// The spline roads and their network. A rebuild that only writes pending tiles (nothing changed
	// since the last one) takes the last build's as they are.
	TSharedPtr<const TArray<CSRoad::FSplineRoad>> Splines;
	TSharedPtr<const CSRoad::FSavedNetwork> Network;
	const CSRoad::FSplineNetworkDiff* BuildingDiff = nullptr;
	if (bReuseNetwork && LastSplines && PreviewRoads)
	{
		Splines = LastSplines;
		Network = PreviewRoads;
	}
	else
	{
		TSharedPtr<TArray<CSRoad::FSplineRoad>> Gathered = GatherSplines();
		AddGarageRoads(*Gathered, Library->Assets);
		for (int32 I = SplineCache->Sources.Num(); I < Gathered->Num(); I++) SplineCache->InputDelta.Update((*Gathered)[I].Id, I);
		const double GatherMs = Lap();
		TSharedPtr<CSRoad::FSavedNetwork> Built = MakeShared<CSRoad::FSavedNetwork>();
		CSRoad::FSplineNetworkSettings Settings;
		Settings.MaxEdgeLength = SplineSettings.MaxSegmentLength;
		Settings.MaxEdgeTurn = FMath::DegreesToRadians(static_cast<double>(SplineSettings.MaxSegmentTurn));
		Settings.MinEdgeLength = SplineSettings.MinSegmentLength;
		Settings.SnapDistance = SplineSettings.SnapDistance;
		Settings.JunctionHeight = SplineSettings.JunctionHeight;
		Settings.bLeftHandTraffic = bLeftHandTraffic;
		Settings.AlleyClearance = SplineSettings.AlleyClearance;
		// The network's own ground follows its roads: none is a bridge over it (unless its spline says so).
		Settings.bOnGround = bBuildGround && !Terrain;
		CSRoad::FSplineNetworkStats Stats;
		CSRoad::FSplineNetworkCache& Cache = SplineCache->Network;
		if (!bIncrementalSplines) Cache.Reset();
		// CityEditGpu C3 (CSRoadMapGpu.h): splines that make no road (none left, or none that makes one: CSRoadSplineNetwork_Assemble's error)
		// make a network of no road, in either mode: a build of nothing, which succeeds and starts no job. The road map holds none, and nothing
		// the last build drew stays, as the map has it: the road tiles with their decals and the roads they committed (ClearTiles: the next
		// build in tiles is one of everything), a whole build's mesh and decals. What else follows the roads goes as after an edit that took the
		// last of them away: the batch buildings (their roads gone from the plots on the GPU and the plots derived again; with Lots.bReslot the
		// street plots of every road laid out again once edits settle: none) with the ground after them; the lane table on the GPU, written
		// whole and empty; the bridge piers, laid out whole from the emptied map once edits settle; the terrain layer, following the emptied
		// map. CityEditGpu wave 13 C13 (design 8): the streets read their roads off the emptied map; with CSRoadNetworkActor_StreetsFollowNoRoad
		// (a) they are laid out again here, before the batch buildings (which keep out of their plots: with bWait, those as they come back now),
		// else (b) they stay as they are until their next layout. No network is kept for the next build to take again: one that only writes what
		// is left pending gathers the splines again, and comes here. Any other error fails the build and leaves all as it was.
		auto Unconverted = [this, &Gathered, &OutError, &Library, Terrain, bWait]()
		{
			if (Gathered->Num() > 0 && OutError != TEXT("The splines make no road")) return false;
			UE_LOG(LogCSRoadNet, Log, TEXT("%s: %d splines make no road: the network has none"), *GetName(), Gathered->Num());
			OutError.Reset();
			SplineCache->InputDelta.Reset();
			NumSplines = Gathered->Num();
			if (RoadMap && RoadMap->NumRoads() > 0) RoadMap->Reset();
			ClearTiles();
			if (Content && Content->RoadMesh) Content->RoadMesh->ReleaseContent();
			MarkingFits.Reset();
			if (Content) DestroyComponents(Content->MarkingDecals);
			NumRoads = 0;
			NumMarkingInstances = 0;
			// The map this build writes is the emptied one: nothing waits for another (one a build dropped before its map left waiting included).
			bStreetsAwaitRoadMap = false;
			if constexpr (CSRoadNetworkActor_StreetsFollowNoRoad)
			{
				RefillStreetRoads(Library->Assets);
				LayOutStreets(bWait);
			}
			// CityEditGpu wave 12 D2 (CSCityLotsGpu.h, Decoupled): decoupled, the base is laid out with no road too.
			if (bBatchBuildings && (LotsGpu || CSCity::LotsBaseDecoupled()))
			{
				BuildBatchBuildings(TArray<CSRoad::FSplineRoad>(), MakeShared<CSRoad::FSavedNetwork>(), Library->Assets, Terrain, nullptr);
				if (bWait) LandWrites();
			}
			RoadMapReadyForLots(bWait);
			PreviewJob.Reset();
			bPreviewStale = false;
			PreviewRoads.Reset();
			LastSplines.Reset();
			CSRoad::FLaneUpdate Update;
			Update.bReplaceAll = true;
			UpdateTrafficLanes(MoveTemp(Update), bWait);
			if (Preview) Preview->bPiersWhole = true;
			return true;
		};
		if (bIncrementalSplines)
		{
			if (!Cache.BuildSnapshot(Library->Assets, *Gathered, Settings, Terrain, Built, Stats, OutError, bVerifyIncremental, &SplineCache->InputDelta)) return Unconverted();
		}
		else if (!CSRoad::BuildSplineNetwork(Library->Assets, *Gathered, Settings, Terrain, Built->Nodes, Built->Roads, Stats, OutError)) return Unconverted();
		SplineCache->InputDelta.Reset();
		CheckGarageReach(*Gathered, Built->Roads);
		if (bIncrementalSplines) BuildingDiff = &Cache.Diff;
		Built->bLeftHandTraffic = bLeftHandTraffic;
		// Converting only around the splines that changed, the counts are of the splines converted.
		FString Around;
		if (!Stats.bWhole && Stats.Changed == 0) Around = TEXT("; no spline changed");
		else if (!Stats.bWhole) Around = FString::Printf(TEXT("; %d converted around %d changed in %d rounds (finding them %.3f ms, putting the edges in %.3f ms)"), Stats.Converted, Stats.Changed, Stats.Rounds, Stats.DiffMs, Stats.MergeMs);
		else if (Stats.Changed > 0) Around = FString::Printf(TEXT("; all converted, %d changed (%.1f ms finding them and trying %d rounds)"), Stats.Changed, Stats.DiffMs, Stats.Rounds);
		if (Cache.Diff.bValid) Around += FString::Printf(TEXT(", %d edges and %d nodes came, %d and %d went"), Cache.Diff.AddedRoads.Num(), Cache.Diff.AddedNodes.Num(), Cache.Diff.RemovedRoads.Num(), Cache.Diff.RemovedNodes.Num());
		Around += FString::Printf(TEXT("; %d spline components visited, %d read, %s discovery"), SplineCache->Visited, SplineCache->Read, SplineCache->bDiscovered ? TEXT("full") : TEXT("no"));
		Around += FString::Printf(TEXT("; %d spline inputs compared (%s), %d spatial candidates"), Stats.ComparedSplines, Stats.bInputDelta ? TEXT("notified") : TEXT("reconciled"), Stats.QueriedSplines);
		Around += FString::Printf(TEXT("; %d cached edge candidates, %d boundary edges"), Stats.QueriedEdges, Stats.BoundaryEdges);
		Around += FString::Printf(TEXT("; %s slots: %d roads, %d nodes written; %d snapshot records copied"), Stats.bPatchedSlots ? TEXT("patched") : TEXT("assembled"), Stats.WrittenRoads, Stats.WrittenNodes, Stats.CopiedSnapshotRecords);
		UE_LOG(LogCSRoadNet, Log, TEXT("%s: %d splines make %d nodes and %d edges; %d alley stretches cut under main roads, %d junctions joined, %d segments split, %d merged, %d too short left out; gathering %.1f ms (finding them %.1f ms, %d as read before), ordering %.1f ms, alleys %.1f ms, nodes %.1f ms, roads ending on roads %.1f ms, crossings %.1f ms, merging and splitting %.1f ms, snapshot form %.1f ms%s"),
			*GetName(), Gathered->Num(), Built->Nodes.Num(), Built->Roads.Num(), Stats.AlleyCuts, Stats.Junctions, Stats.Splits, Stats.Merges, Stats.Dropped,
			GatherMs, SplineCache->FindMs, SplineCache->Hits, Stats.SortMs, Stats.AlleyMs, Stats.NodeMs, Stats.JoinMs, Stats.CrossMs, Stats.ShapeMs, Stats.OutputMs, *Around);
		Splines = Gathered;
		Network = Built;
	}
	NumSplines = Splines->Num();
	const TArray<CSRoad::FSavedNode>& Nodes = Network->Nodes;
	const TArray<CSRoad::FRoadSpec>& Specs = Network->Roads;
	const bool bLeftHand = Network->bLeftHandTraffic;
	const double NetworkMs = Lap();
	// The buildings need only the roads' curves: they stand even if the road meshes fail below. They
	// log their own time. The streets (CityEditGpu wave 13 C13) read their roads off the road map: here they are only marked to wait for the
	// map this build writes, where they are laid out (RoadMapReadyForStreets); the batch buildings, which keep out of their plots, take them as
	// they stand, and in a build that waits again once they are laid out. A build that only writes tiles still waiting (bReuseNetwork: nothing
	// changed since the last) leaves the streets as they are: what they read cannot have changed.
	if (bReuseNetwork) StreetsRebuilt = 0;
	else UpdateStreets();
	AwaitRoadMapForGround();
	AwaitRoadMapForLots(BuildingDiff);
	if (bBatchBuildings) BuildBatchBuildings(*Splines, Network, Library->Assets, Terrain, BuildingDiff);
	else ClearBuildingTiles();
	// A build that waits has its buildings drawn when it returns (their modules are written on the GPU).
	if (bWait && bBatchBuildings) LandWrites();
	(void)Lap();
	const bool bMarkings = bBuildMarkings;
	// One material slot per atlas (decal surface); MeshTriangleMaterials indexes these.
	const TMap<FString, UMaterialInterface*> ByBaseColor = CSRoadNetworkActor_Materials(MaterialFolder.Path);
	MissingAtlases.Reset();
	MissingMarkingSurfaces.Reset();
	NumMarkingInstances = 0;
	const double MaterialMs = Lap();
	// The snapshot lending the terrain, in either mode: what the lane resync's geometry and the bridge piers' ground are made on, and what the
	// terrain layer's departure rule keeps to (CSRoadTerrainLayer.h).
	PreviewTerrain = Terrain ? Snapshot : nullptr;
	if (bLocalUpdate)
	{
		TUniquePtr<FCSRoadNetworkActor_TileJob> Job = MakeUnique<FCSRoadNetworkActor_TileJob>();
		Job->Library = Library;
		Job->Network = Network;
		Job->Splines = Splines;
		Job->NetworkDiff = BuildingDiff;
		Job->Snapshot = Terrain ? Snapshot : nullptr;
		Job->ByBaseColor = ByBaseColor;
		Job->bMarkings = bMarkings;
		Job->bWait = bWait;
		const bool bBuilt = AdvanceTiles(*Job, OutError);
		// Waiting for the GPU: Tick goes on with it.
		if (bBuilt && Job->Stage != FCSRoadNetworkActor_TileJob::EStage::Done) TileJob = MoveTemp(Job);
		// What the lane resync is made from once edits settle, and what a build that only writes pending tiles takes again (bReuseNetwork).
		PreviewRoads = Network;
		LastSplines = Splines;
		UE_LOG(LogCSRoadNet, Log, TEXT("%s: prefab data %.0f ms, splines %.3f ms, materials %.1f ms, tiles %.0f ms"), *GetName(), LibraryMs, NetworkMs, MaterialMs, Lap());
		return bBuilt;
	}
	ClearTiles();
	PreviewRoads.Reset();
	LastSplines.Reset();
	bPreviewStale = false;
	TUniquePtr<FCSRoadNetworkActor_WholeJob> Job = MakeUnique<FCSRoadNetworkActor_WholeJob>();
	Job->Library = Library;
	Job->Snapshot = Terrain ? Snapshot : nullptr;
	Job->Splines = Splines;
	Job->Network = Network;
	Job->ByBaseColor = ByBaseColor;
	Job->bMarkings = bMarkings;
	Job->bWait = bWait;
	Job->LibraryMs = LibraryMs;
	Job->NetworkMs = NetworkMs;
	Job->Graph.bLeftHandTraffic = bLeftHand;
	TArray<CSRoad::FRoadSpec> OrderedStorage;
	const TArray<CSRoad::FRoadSpec>& Ordered = CSRoadNetworkActor_OrderedRoads(Specs, SplineCache ? &SplineCache->Network : nullptr, OrderedStorage);
	if (!Job->Graph.Build(Library->Assets, Ordered, Nodes, OutError)) return false;
	// The road map's flags and spline of each road, from its spline (CSRoadMapGpu.h).
	{
		TMap<uint64, uint32> SplineFlags;
		for (const CSRoad::FSplineRoad& Spline : *Splines) SplineFlags.Add(Spline.Id, CSRoadNetworkActor_SplineFlags(Spline));
		Job->RoadMapFlags.Reserve(Job->Graph.Roads.Num());
		Job->RoadMapGroups.Reserve(Job->Graph.Roads.Num());
		for (const CSRoad::FRoadInstance& Road : Job->Graph.Roads)
		{
			const bool bSpec = Ordered.IsValidIndex(Road.SpecIndex);
			const uint32* Flags = bSpec ? SplineFlags.Find(Ordered[Road.SpecIndex].Spline) : nullptr;
			Job->RoadMapFlags.Add(Flags ? *Flags : 0u);
			Job->RoadMapGroups.Add(bSpec ? Ordered[Road.SpecIndex].Spline : 0u);
		}
	}
	// CityEditGpu C3 P5: the keys the traffic's lane table on the GPU writes the roads under, as the builds in tiles key them.
	{
		CSRoad::FTileNetwork Keyed;
		Keyed.Build(Ordered, Nodes, CSRoad::FTileFrame());
		Job->LaneKeys = CSRoad::LaneKeys(Job->Graph, {}, Keyed);
	}
	Job->GraphMs = Lap();
	CSRoad::FGpuGeometryInput Geometry;
	if (!Geometry.Build(Job->Graph, Library->Assets, Terrain, OutError)) return false;
	Job->InputMs = Lap();
	CSRoad::FGpuRoadMeshInput MeshInput;
	if (!MeshInput.Build(Job->Graph, Library->Assets, OutError)) return false;
	Job->MeshMs = Lap();
	// First graph: the refined node meshes' size is decided on the GPU, and with markings on the decal setup and the decals' lanes run on the
	// CPU from the GPU geometry, its edge and node tables read back for them (only then). The geometry is kept for the mesh graph, the road map
	// and the lane table. Rebuild waits for it here; else Tick finishes the build once it has landed.
	CSRoad::FRefineCountsExtra Tables;
	Tables.bTables = bMarkings;
	Job->Readback = MakeUnique<CSRoad::FRefineCountsReadback>(MoveTemp(Geometry), MoveTemp(MeshInput), Job->Snapshot, MoveTemp(Tables));
	if (!bWait)
	{
		WholeJob = MoveTemp(Job);
		return true;
	}
	Job->Readback->Wait();
	Job->WaitMs = Lap();
	return FinishWholeBuild(*Job, OutError);
}

bool ACSRoadNetworkActor::FinishWholeBuild(FCSRoadNetworkActor_WholeJob& Job, FString& OutError)
{
	double LapStart = FPlatformTime::Seconds();
	auto Lap = [&LapStart]()
	{
		const double Now = FPlatformTime::Seconds();
		const double Milliseconds = (Now - LapStart) * 1000.0;
		LapStart = Now;
		return Milliseconds;
	};
	if (!EnsureContent())
	{
		OutError = TEXT("No world to build in");
		return false;
	}
	CSRoad::FAssets& Assets = Job.Library->Assets;
	const CSRoad::FGraph& Graph = Job.Graph;
	const bool bMarkings = Job.bMarkings;
	// Shared: an edit that does not wait keeps them until it has run.
	const TSharedRef<CSRoad::FGpuRoadMeshInput> SharedMesh = MakeShared<CSRoad::FGpuRoadMeshInput>();
	const TSharedRef<CSRoad::FGpuDecalInput> SharedDecals = MakeShared<CSRoad::FGpuDecalInput>();
	CSRoad::FGpuRoadMeshInput& MeshInput = *SharedMesh;
	CSRoad::FGpuDecalInput& Decals = *SharedDecals;
	CSRoad::FGpuGeometryInput Geometry;
	CSRoad::FGpuGeometryResult GeometryResult;
	CSRoad::FPooledGeometry SharedGeometry;
	const TUniquePtr<CSRoad::FRefineCountsReadback> Readback = MoveTemp(Job.Readback);
	if (!Readback->Finish(Geometry, MeshInput, GeometryResult, SharedGeometry, OutError)) return false;
	if (MeshInput.NumUnconverged > 0) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %u node mesh triangles did not converge in 20 refinement passes%s"), *GetName(), MeshInput.NumUnconverged, *CSRoadNetworkActor_Unconverged(Graph, MeshInput, GetActorTransform()));
	const double RefineMs = Lap();
	// The road map (CSRoadMapGpu.h): the whole network as soon as its geometry has landed, whatever the meshes do next (a network with no
	// road surface empties it); its roads keyed by their index, its nodes by their entities.
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_RoadMapWhole);
		CSRoad::FRoadMapGpu& Map = EnsureRoadMap();
		const FTransform NetworkToWorld = GetActorTransform();
		TArray<CSRoad::FRoadMapRoad> MapRoads;
		MapRoads.Reserve(Graph.Roads.Num());
		for (int32 R = 0; R < Graph.Roads.Num(); R++)
		{
			CSRoad::FRoadMapRoad Road;
			if (!CSRoadNetworkActor_MapRoad(Graph, R, NetworkToWorld, Job.RoadMapFlags.IsValidIndex(R) ? Job.RoadMapFlags[R] : 0u, Map, Road)) continue;
			const CSRoad::Edge& Ends = Graph.EdgeData[Graph.Roads[R].Entity];
			Road.Key = uint64(R) + 1u;
			Road.StartNode = uint64(uint32(Ends.m_Start));
			Road.EndNode = uint64(uint32(Ends.m_End));
			Road.Group = Job.RoadMapGroups.IsValidIndex(R) ? Job.RoadMapGroups[R] : 0u;
			MapRoads.Add(MoveTemp(Road));
		}
		if (SharedGeometry.IsValid()) Map.Replace(MapRoads, &SharedGeometry, NetworkToWorld);
		else Map.Reset();
	}
	// CityEditGpu C3 P6: the map replaced: the piers that follow it are laid out whole once edits settle (TickBridgePiers).
	if (Preview) Preview->bPiersWhole = true;
	// CityEditGpu C3 P5: the traffic's lane table on the GPU written whole from the same graph and geometry.
	{
		CSRoad::FLaneUpdate Update;
		if (SharedGeometry.IsValid() && Graph.Roads.Num() > 0)
		{
			Update.Graph = &Graph;
			Update.Geometry = SharedGeometry;
			Update.Keys = MoveTemp(Job.LaneKeys);
		}
		Update.bReplaceAll = true;
		UpdateTrafficLanes(MoveTemp(Update), Job.bWait);
	}
	// CityEditGpu wave 13 C13: the streets first, laid out with the map as replaced; the batch buildings keep out of their plots.
	RoadMapReadyForStreets(Job.bWait, Job.Splines.Get(), Job.Network, Assets, Job.Terrain());
	RoadMapReadyForLots(Job.bWait);
	RoadMapReadyForGround();
	(void)Lap();
	// The materials as they stand now, for a job that waited ticks for the GPU.
	if (Job.Frames > 0) Job.ByBaseColor = CSRoadNetworkActor_Materials(MaterialFolder.Path);
	if (bMarkings && !Decals.Build(Graph, Assets, GeometryResult, MeshInput, OutError)) return false;
	const double DecalSetupMs = Lap();
	if (MeshInput.NumVertices == 0 || MeshInput.NumIndices == 0)
	{
		OutError = TEXT("The network has no road surface");
		return false;
	}

	FMeshTargets Targets;
	Targets.Road = Content->RoadMesh;
	if (!Job.bWait) Targets.SharedMesh = SharedMesh;
	if (bMarkings)
	{
		ResolveDecalMaterials(Decals, Job.ByBaseColor, Assets);
		Targets.Decals = &Decals;
		if (!Job.bWait) Targets.SharedDecals = SharedDecals;
	}
	// A write that waits lands those still on their way first, whose state would land after its own.
	if (Job.bWait) LandWrites();
	if (!WriteMeshes(Geometry, SharedGeometry, MeshInput, Job.ByBaseColor, Assets, Targets, OutError)) return false;
	(void)Lap();
	if (bMarkings)
	{
		DrawDecals(Decals, Targets.Fit, MarkingFits);
		// CityEditGpu B3: drawn now, in one round after the road mesh's graph (else the next tick draws them).
		TickAllDecalFits();
	}
	else
	{
		MarkingFits.Reset();
		DestroyComponents(Content->MarkingDecals);
	}
	const double DecalMs = Lap();
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: %d roads, %u vertices, %u triangles, %d compositions, %d decals (%d lanes, %d instances); prefab data %.0f ms, splines %.0f ms, graph and compositions %.0f ms, geometry input %.0f ms, composition meshes %.0f ms, refinement counts %.0f ms (%d ticks waiting for them), lanes and decal setup %.0f ms, allocation %.0f ms, road GPU build %.0f ms, decals %.0f ms"),
		*GetName(), Graph.Roads.Num(), MeshInput.NumVertices, MeshInput.NumIndices / 3, Graph.Compositions.Num() - 1, Decals.Items.Num(), Decals.Lanes.Lanes.Num(), NumMarkingInstances,
		Job.LibraryMs, Job.NetworkMs, Job.GraphMs, Job.InputMs, Job.MeshMs, Job.WaitMs + RefineMs, Job.Frames, DecalSetupMs, Targets.AllocationMs, Targets.RoadMs, DecalMs);

	NumRoads = Graph.Roads.Num();
	NumVertices = int32(MeshInput.NumVertices);
	NumTriangles = int32(MeshInput.NumIndices / 3);
	return true;
}

// CityEditGpu wave 4 R (B1): what the last build in tiles did, for the tests (CSRoadTileFingerprint.h).
int32 ACSRoadNetworkActor::RoadTilesScannedForTest() const
{
	return TileState ? TileState->LastScanned : 0;
}

TArray<FIntPoint> ACSRoadNetworkActor::RoadDirtyTilesForTest() const
{
	return TileState ? TileState->LastFound : TArray<FIntPoint>();
}

int32 ACSRoadNetworkActor::RoadRoundTripsForTest() const
{
	return TileState ? TileState->LastRoundTrips : 0;
}

int32 ACSRoadNetworkActor::RoadWaitTicksForTest() const
{
	return TileState ? TileState->LastWaitTicks : 0;
}

bool ACSRoadNetworkActor::AdvanceTiles(FCSRoadNetworkActor_TileJob& Job, FString& OutError)
{
	using EStage = FCSRoadNetworkActor_TileJob::EStage;
	const double Start = FPlatformTime::Seconds();
	double LapStart = Start;
	auto Lap = [&LapStart]()
	{
		const double Now = FPlatformTime::Seconds();
		const double Milliseconds = (Now - LapStart) * 1000.0;
		LapStart = Now;
		return Milliseconds;
	};
	ON_SCOPE_EXIT { Job.GameMs += (FPlatformTime::Seconds() - Start) * 1000.0; };
	if (!TileState) TileState = MakeUnique<CSRoad::FTileState>();
	auto Fail = [this]()
	{
		TileState->Reset();
		return false;
	};
	CSRoad::FAssets& Assets = Job.Library->Assets;
	const TArray<CSRoad::FRoadSpec>& Specs = Job.Network->Roads;
	const TArray<CSRoad::FSavedNode>& Nodes = Job.Network->Nodes;
	const bool bLeftHand = Job.Network->bLeftHandTraffic;
	const CSRoad::FSavedTerrain* Terrain = Job.Terrain();
	while (Job.Stage != EStage::Done)
	{
		// A sub-graph's GPU round trip on its way: landed, or (not waiting) the job waits for a later tick.
		if (FCSRoadNetworkActor_Subgraph* Waiting = Job.Waiting())
		{
			double& StageMs = Waiting == &Job.Detected ? Job.DetectMs : Job.GraphMs;
			if (Job.bWait)
			{
				StageMs += Lap();
				Waiting->Readback->Wait();
				Job.WaitMs += Lap();
			}
			else if (!Waiting->Readback->Poll())
			{
				Job.Frames++;
				return true;
			}
			if (!CSRoadNetworkActor_LandSubgraph(*Waiting, OutError)) return Fail();
			StageMs += Lap();
		}

		if (Job.Stage == EStage::Detect)
		{
			// The mesh of a whole build gives way to the tiles, its VRAM now rather than at the next GC: a
			// network the size of Palmsland holds over half a gigabyte that the tiles are about to ask for again.
			if (Content->RoadMesh) Content->RoadMesh->ReleaseContent();
			MarkingFits.Reset();
			DestroyComponents(Content->MarkingDecals);

			Job.Signature = TileSignature(bLeftHand);
			RoadSignature = Job.Signature;
			// A tile size that changed: the tiles there are stay drawn until those of the new size over them are written
			// (ReleaseOldTiles); the tiles to write are all of the new size's.
			// The grid: squares of the world from its origin (CSCityGrid.h), in cm.
			const double RoadCm = RoadTileCm();
			TileSizeInUse = float(RoadCm * 0.01);
			FCSTileGrid Grid;
			Grid.Cell = RoadCm;
			if (RoadTiles->SetGrid(Grid) && RoadTiles->NumRetired() > 0) UE_LOG(LogCSRoadNet, Log, TEXT("%s: road tiles of %.0f m from now on; %d tiles of other sizes stay drawn until those over them are written"), *GetName(), TileSizeInUse, RoadTiles->NumRetired());
			Job.bEverything = !TileState->Matches(Job.Signature);
			TileState->Prepare(Job.Network, Job.NetworkDiff, CSRoad::FTileFrame(GetActorTransform(), RoadCm), Job.Tiles);
			Job.NetworkDiff = nullptr;
			if (Job.bEverything) for (int32 Road = 0; Road < Specs.Num(); Road++) Job.Everything.Add(Road);
			// The roads whose output may differ from the last build's, built with two rings more: they come out
			// as in the whole network (Subgraph.Reach). Every road the first time, or after a change of settings.
			Job.Affected = Job.bEverything ? Job.Everything : TileState->Affected(Job.Tiles);
			// None affected and none gone: every road's key (its prefab, curve, data and both nodes' data) is as the last build had
			// it, so the road map, the lane table and the piers have nothing to follow, and nothing waits for edits to settle.
			Job.bRoadsChanged = Job.bEverything || Job.Affected.Num() > 0 || TileState->TilesGone(Job.Tiles).Num() > 0;
			Job.NetMs = Lap();
			// CityEditGpu B1: the tiles whose meshes may differ, which the GPU compares (CSRoadTileFingerprint.h): every tile when everything is
			// built again (the fingerprints forgotten first), else those of the roads within a ring of an affected road and of the roads that went.
			TArray<FIntPoint> Candidates;
			if (Job.bEverything)
			{
				TileState->ForgetFingerprints();
				TArray<FIntPoint> Existing;
				RoadTiles->GetTiles().GetKeys(Existing);
				TSet<FIntPoint> All;
				All.Append(Existing);
				Job.Tiles.AllTiles(All);
				Candidates = All.Array();
			}
			else Candidates = TileState->Candidates(Job.Tiles, Job.Affected);
			// After an edit the sub-graph serves the drawing too, and comes back with the refinement counts and the GPU's list of the tiles
			// that changed: one GPU round trip instead of three. It holds the candidates' roads and three rings more (the drawing's reach, two
			// of them the detection's), and counts the instances of their roads and of the roads at their nodes (what those tiles write).
			// Every road the first time, or after a change of settings.
			TArray<int32> Taken = Job.Everything;
			TArray<int32> Counting;
			if (!Job.bEverything)
			{
				TSet<FIntPoint> Reach;
				Reach.Append(Candidates);
				const TArray<int32> InReach = Job.Tiles.InTiles(Reach);
				Taken = Job.Tiles.Around(InReach, {}, 3);
				Counting = Job.Tiles.Around(InReach, {}, 1);
			}
			if (Taken.Num() > 0)
			{
				FCSRoadNetworkActor_RoundTrip Trip;
				Trip.bTables = Job.bMarkings;
				Trip.State = TileState.Get();
				Trip.Tiles = &Job.Tiles;
				Trip.Candidates = &Candidates;
				Trip.Seed = Job.Signature;
				if (!CSRoadNetworkActor_BuildSubgraph(Assets, Specs, Nodes, bLeftHand, Terrain, Job.Snapshot, MoveTemp(Taken), Job.Detected, OutError,
					Job.bEverything ? nullptr : &Counting, TileState->Compositions, SplineCache ? &SplineCache->Network : nullptr, Trip)) return Fail();
				Job.RoundTrips++;
			}
			Job.DetectMs += Lap();
			Job.Stage = EStage::Batch;
			continue;
		}

		if (Job.Stage == EStage::Batch)
		{
			// CityEditGpu B1: the tiles the GPU found changed, its list read back with the counts (CSRoadTileFingerprint.h).
			if (const CSRoad::FTileScan* Scan = Job.Detected.Scan.Get()) Job.Found = Scan->ChangedTiles();
			// CityEditGpu C3 (CSRoadMapGpu.h): the road map is the network as it is now, whatever tiles stay pending: the affected roads written
			// from the detection's sub-graph (each comes out there as in the whole network), the roads that went taken out. A build that only
			// takes roads away has no sub-graph, and needs none; a build of everything replaces the map.
			if (Job.bRoadsChanged)
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_RoadMapUpdate);
				CSRoad::FRoadMapGpu& Map = EnsureRoadMap();
				const FTransform NetworkToWorld = GetActorTransform();
				const CSRoad::FPooledGeometry* Geometry = Job.Detected.Shared.IsValid() ? &Job.Detected.Shared : nullptr;
				if (Job.SplineFlags.Num() == 0 && Job.Splines) for (const CSRoad::FSplineRoad& Spline : *Job.Splines) Job.SplineFlags.Add(Spline.Id, CSRoadNetworkActor_SplineFlags(Spline));
				TArray<CSRoad::FRoadMapRoad> Put;
				TArray<uint64> Remove;
				Put.Reserve(Job.Affected.Num());
				for (const int32 Spec : Job.Affected)
				{
					if (!Job.Tiles.Roads.IsValidIndex(Spec) || !Specs.IsValidIndex(Spec)) continue;
					const CSRoad::FTileRoad& Keys = Job.Tiles.Roads[Spec];
					const int32* Road = Job.Detected.RoadOfSpec.Find(Spec);
					const uint32* Flags = Job.SplineFlags.Find(Specs[Spec].Spline);
					CSRoad::FRoadMapRoad Out;
					// Not drawn (no composition; or not in the sub-graph, which none should be): not in the map either.
					if (!Geometry || !Road || !CSRoadNetworkActor_MapRoad(Job.Detected.Graph, *Road, NetworkToWorld, Flags ? *Flags : 0u, Map, Out))
					{
						Remove.Add(Keys.Key);
						continue;
					}
					Out.Key = Keys.Key;
					Out.StartNode = Keys.StartNode;
					Out.EndNode = Keys.EndNode;
					Out.Group = Specs[Spec].Spline;
					Put.Add(MoveTemp(Out));
				}
				if (Job.bEverything) Map.Replace(Put, Geometry, NetworkToWorld);
				else
				{
					// The roads that went: those the tile network's patch replaced (the map holds what the last build committed); with no patch,
					// every key the map holds that the network has not.
					if (Job.Tiles.bIncremental)
					{
						for (const CSRoad::FTileRoad& Was : Job.Tiles.PreviousRoads) if (!Job.Tiles.ContainsKey(Was.Key)) Remove.Add(Was.Key);
					}
					else Map.ForEachKey([&Job, &Remove](uint64 Key) { if (!Job.Tiles.ContainsKey(Key)) Remove.Add(Key); });
					Map.Update(Put, Remove, Geometry, NetworkToWorld);
				}
			}
			// CityEditGpu P8 step 3 (CSRoadMapGpu.h, Retag): a road's key leaves out its spline, so a spline whose id, bAlley or bPlots changed
			// alone wrote no road above: every road of the network retagged where its flags or spline differ from what the map holds (those just
			// put already match), before the plots and the air blocks may read the map. A build of everything replaced it, which wrote them all.
			if (!Job.bEverything && RoadMap.IsValid() && Job.Splines)
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_RoadMapRetag);
				if (Job.SplineFlags.Num() == 0) for (const CSRoad::FSplineRoad& Spline : *Job.Splines) Job.SplineFlags.Add(Spline.Id, CSRoadNetworkActor_SplineFlags(Spline));
				const int32 Count = FMath::Min(Specs.Num(), Job.Tiles.Roads.Num());
				TArray<CSRoad::FRoadMapTag> RoadTags;
				RoadTags.Reserve(Count);
				for (int32 Spec = 0; Spec < Count; Spec++)
				{
					const uint64 Spline = Specs[Spec].Spline;
					const uint32* Flags = Job.SplineFlags.Find(Spline);
					CSRoad::FRoadMapTag& Tag = RoadTags.AddDefaulted_GetRef();
					Tag.Key = Job.Tiles.Roads[Spec].Key;
					Tag.Flags = Flags ? *Flags : 0u;
					Tag.Group = Spline;
				}
				RoadMap->Retag(RoadTags);
			}
			Job.DetectMs += Lap();
			// CityEditGpu wave 13 C13: the streets first, laid out with the map as updated; the batch buildings keep out of their plots.
			RoadMapReadyForStreets(Job.bWait, Job.Splines.Get(), Job.Network, Job.Library->Assets, Job.Terrain());
			RoadMapReadyForLots(Job.bWait);
			RoadMapReadyForGround();
			TArray<FIntPoint> Existing;
			if (Job.bEverything) RoadTiles->GetTiles().GetKeys(Existing);
			FVector2D Focus;
			const bool bFocus = TileFocus(RoadTileCm(), Focus);
			Job.Dirty = TileState->Dirty(Job.Tiles, Job.Found, Job.bEverything, Existing, Job.Edited, Job.Fresh, bFocus ? &Focus : nullptr);
			// The roads committed with the map, the dirty tiles pending until they are written (committed again with them, below): a build
			// dropped from here on (Rebuild while it waits for the GPU) leaves the next one to take its changes from what the map holds.
			TileState->Commit(Job.Tiles, Job.Signature, Job.Dirty, Job.Edited, TArray<FIntPoint>());
			// CityEditGpu C3 P6 (CSRoadNetworkPreview.h): the bridge piers that follow the road map note the roads this build put into it or took
			// out of it, by key, for once edits settle (TickBridgePiers): every affected road's, and those of the roads that went (the tile
			// network's patch's; with no patch, those the piers hold that the network has not). A build of everything replaced it: laid out whole.
			if (Job.bRoadsChanged && Preview)
			{
				if (Job.bEverything) Preview->bPiersWhole = true;
				else if (Preview->Piers.IsValid())
				{
					TArray<uint64> NotedRoads;
					TArray<uint64> NotedGone;
					NotedRoads.Reserve(Job.Affected.Num());
					for (const int32 Spec : Job.Affected) if (Job.Tiles.Roads.IsValidIndex(Spec)) NotedRoads.Add(Job.Tiles.Roads[Spec].Key);
					if (Job.Tiles.bIncremental)
					{
						for (const CSRoad::FTileRoad& Was : Job.Tiles.PreviousRoads) if (!Job.Tiles.ContainsKey(Was.Key)) NotedGone.Add(Was.Key);
					}
					else for (const uint64 Key : Preview->Piers.GetLayout().Keys()) if (!Job.Tiles.ContainsKey(Key)) NotedGone.Add(Key);
					Preview->Piers.Note(NotedRoads, NotedGone);
				}
			}
			// CityEditGpu C3 P5 (CSRoadNetworkPreview.h): the traffic's lane table on the GPU follows the network as the road map does, whatever
			// tiles stay pending: the affected roads' lanes written from the detection's sub-graph (their nodes' connectors whole), the roads
			// gone taken out by the table's own keys; a build of everything writes it whole. The cars on it are carried over.
			if (Job.bRoadsChanged)
			{
				CSRoad::FLaneUpdate Update;
				if (Job.Detected.Shared.IsValid())
				{
					Update.Graph = &Job.Detected.Graph;
					Update.Geometry = Job.Detected.Shared;
					Update.Keys = CSRoad::LaneKeys(Job.Detected.Graph, Job.Detected.Specs, Job.Tiles);
					for (const int32 Spec : Job.Affected) if (const int32* Road = Job.Detected.RoadOfSpec.Find(Spec)) Update.Write.Add(*Road);
				}
				Update.bReplaceAll = Job.bEverything;
				Update.Network = &Job.Tiles;
				UpdateTrafficLanes(MoveTemp(Update), Job.bWait);
			}
			// One batch of the tiles to rebuild, the ones edits dirtied first; the rest stay pending. A build an
			// edit made writes only edits' tiles, so the backlog does not hold it up; the builds after it take the
			// backlog. While tiles bake into Nanite, the batch takes what the GPU mesh budget has room for (a tile
			// drawn now gives back what its GPU mesh holds), and one tile regardless while no GPU mesh holds any.
			const int32 Candidates = Job.Fresh > 0 ? Job.Edited : Job.Dirty.Num();
			Job.Budget = GpuMeshBudgetBytes();
			NextTileBytes = 0;
			int64 Held = Job.Budget < MAX_int64 ? GpuMeshBytes() : 0;
			double TrianglesPerRoad = 2350.0;
			if (Job.Budget < MAX_int64)
			{
				int64 Triangles = 0;
				int64 Drawn = 0;
				for (const TPair<FIntPoint, FCSMeshTile>& Pair : RoadTiles->GetTiles())
				{
					const FCSRoadNetworkActor_Tile* Kept = CSRoadNetworkActor_TileOf(Pair.Value);
					Triangles += Kept ? Kept->Triangles : 0;
					Drawn += Kept ? Kept->Roads : 0;
				}
				if (Drawn > 0) TrianglesPerRoad = double(Triangles) / double(Drawn);
			}
			int32 Index = 0;
			for (const TPair<FIntPoint, TArray<int32>>& Pair : Job.Dirty)
			{
				if (Index++ >= Candidates || (MaxTilesPerBatch > 0 && Job.Written.Num() >= MaxTilesPerBatch)) break;
				// A tile whose mesh's last edit is still on its way waits for a later batch: writing it now would
				// wait for that edit.
				const FCSMeshTile* Known = RoadTiles->Find(Pair.Key);
				if (!Job.bWait && Known && Known->Component && Known->Component->IsWriteInFlight()) continue;
				if (Job.Budget < MAX_int64 && Pair.Value.Num() > 0)
				{
					const int64 Change = EstimateTileBytes(Known, Pair.Value.Num(), TrianglesPerRoad) - (Known && Known->Component ? Known->Component->GetGpuBytes() : 0);
					NextTileBytes = Change;
					if (Held > 0 && Held + Change > Job.Budget) break;
					Held += Change;
				}
				Job.Written.Add(Pair.Key);
				Job.Batch.Append(Pair.Value);
			}
			Job.Batch.Sort();
			Job.DirtyMs = Lap();
			if (UE_LOG_ACTIVE(LogCSRoadNet, Verbose))
			{
				FString Keys;
				for (const FIntPoint& Tile : Job.Written) Keys += FString::Printf(TEXT(" (%d, %d)"), Tile.X, Tile.Y);
				UE_LOG(LogCSRoadNet, Verbose, TEXT("%s: writing%s (%d roads)"), *GetName(), *Keys, Job.Batch.Num());
			}
			// What the batch draws, the roads at its roads' nodes (their lanes meet the batch's connectors) and
			// two rings more: in a sub-graph of those, the batch and its neighbours come out as in the whole
			// network. The detection's sub-graph serves when it holds them all.
			Job.Graphed = &Job.Detected;
			if (Job.Batch.Num() > 0)
			{
				const TArray<int32> Needed = Job.bEverything ? Job.Everything : Job.Tiles.Around(Job.Batch, {}, 3);
				if (!Job.Detected.Holds(Needed))
				{
					const TArray<int32> Counting = Job.Tiles.Around(Job.Batch, {}, 1);
					FCSRoadNetworkActor_RoundTrip Trip;
					Trip.bTables = Job.bMarkings;
					if (!CSRoadNetworkActor_BuildSubgraph(Assets, Specs, Nodes, bLeftHand, Terrain, Job.Snapshot, Needed, Job.Drawing, OutError, &Counting, TileState->Compositions, SplineCache ? &SplineCache->Network : nullptr, Trip)) return Fail();
					Job.RoundTrips++;
					Job.Graphed = &Job.Drawing;
				}
			}
			Job.GraphMs += Lap();
			Job.Stage = EStage::Write;
			continue;
		}

		// The materials as they stand now, for a job that waited ticks for the GPU.
		if (Job.Frames > 0) Job.ByBaseColor = CSRoadNetworkActor_Materials(MaterialFolder.Path);
		const TMap<FString, UMaterialInterface*>& ByBaseColor = Job.ByBaseColor;
		const bool bMarkings = Job.bMarkings;
		const FCSRoadNetworkActor_Subgraph* Graphed = Job.Graphed;
		const CSRoad::FGraph& Graph = Graphed->Graph;
		CSRoad::FRoadLanes Lanes;
		// The decals' lanes (markings on).
		if (Job.Batch.Num() > 0 && bMarkings) Lanes.Build(Graph, Assets, Graphed->Result);
		const double LanesMs = Lap();

		// What each tile of the batch writes; every refined instance among them is counted in one graph.
		TArray<int32> RoadOfEntity;
		RoadOfEntity.Init(INDEX_NONE, Graph.NumEntities());
		for (int32 Road = 0; Road < Graph.Roads.Num(); Road++) RoadOfEntity[Graph.Roads[Road].Entity] = Road;
		struct FWork
		{
			FIntPoint Key = FIntPoint::ZeroValue;
			// The tile's roads in the sub-graph, in its (the specs') order.
			TArray<int32> Roads;
			TArray<CSRoad::FGpuInstanceRef> Drawn;
			// Written, not drawn: the receivers of its connectors and crosswalks from the other roads there.
			TArray<CSRoad::FGpuInstanceRef> Context;
		};
		TArray<FWork> Work;
		TArray<CSRoad::FGpuInstanceRef> All;
		TSet<int32> Listed;
		for (const FIntPoint& Key : Job.Written)
		{
			FWork& Item = Work.AddDefaulted_GetRef();
			Item.Key = Key;
			for (const int32 Road : Job.Dirty.FindChecked(Key)) Item.Roads.Add(Graphed->RoadOfSpec[Road]);
			if (Item.Roads.Num() == 0) continue;
			CSRoad::TileInstances(Graph, RoadOfEntity, Item.Roads, Item.Drawn, bMarkings ? &Item.Context : nullptr);
			for (const TArray<CSRoad::FGpuInstanceRef>* List : { &Item.Drawn, &Item.Context })
			{
				for (const CSRoad::FGpuInstanceRef& Ref : *List)
				{
					bool bListed = false;
					Listed.Add(Ref.Slot(), &bListed);
					if (!bListed) All.Add(Ref);
				}
			}
		}
		// Counted with the sub-graph. A batch past what it counted (rare) has the sub-graph made again counting all of it, a
		// GPU round trip more that the job waits a tick at a time for; a job that waits counts it here.
		CSRoad::FGpuRoadMeshInput Recounted;
		const CSRoad::FGpuRoadMeshInput* Counted = &Recounted;
		if (Graphed->Counts(All)) Counted = &Graphed->Counted;
		else if (All.Num() > 0 && !Job.bWait && !Job.bRecounted)
		{
			TArray<int32> Counting;
			for (const CSRoad::FGpuInstanceRef& Ref : All) Counting.AddUnique(Graphed->Specs[Graph.Roads[Ref.Road].SpecIndex]);
			FCSRoadNetworkActor_Subgraph Again;
			FCSRoadNetworkActor_RoundTrip Trip;
			Trip.bTables = Job.bMarkings;
			if (!CSRoadNetworkActor_BuildSubgraph(Assets, Specs, Nodes, bLeftHand, Terrain, Job.Snapshot, Graphed->Specs, Again, OutError, &Counting, TileState->Compositions, SplineCache ? &SplineCache->Network : nullptr, Trip)) return Fail();
			Job.RoundTrips++;
			Job.Drawing = MoveTemp(Again);
			Job.Graphed = &Job.Drawing;
			Job.bRecounted = true;
			Job.GraphMs += Lap();
			continue;
		}
		else if (All.Num() > 0 && (!Recounted.BuildResident(Graph, Assets, All, {}, TileState->Compositions, OutError) || !CSRoad::RunRefineCountsBlocking(Graphed->Input, Recounted, OutError, nullptr, &Job.Graphed->Shared))) return Fail();
		if (Counted->NumUnconverged > 0) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %u node mesh triangles did not converge in 20 refinement passes%s"), *GetName(), Counted->NumUnconverged, *CSRoadNetworkActor_Unconverged(Graph, *Counted, GetActorTransform()));
		const double CountMs = Lap();

		// Each tile: the roads in it drawn, and their decals. A tile whose GPU mesh, its size now known, does
		// not fit the budget while another GPU mesh holds some, or would leave too little video memory, stops the
		// batch: it and the rest stay pending. Writes that wait land the edits still on their way first, whose
		// state would land after theirs.
		if (Job.bWait) LandWrites();
		int32 Done = 0;
		// Of the tiles' time, allocating and editing their GPU meshes (with Rebuild, waiting for the render thread).
		double EditMs = 0.0;
		for (const FWork& Item : Work)
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_WriteRoadTile);
			// Shared: an edit that does not wait keeps them until it has run.
			const TSharedRef<CSRoad::FGpuRoadMeshInput> SharedMesh = MakeShared<CSRoad::FGpuRoadMeshInput>();
			const TSharedRef<CSRoad::FGpuDecalInput> SharedDecals = MakeShared<CSRoad::FGpuDecalInput>();
			CSRoad::FGpuRoadMeshInput& MeshInput = *SharedMesh;
			CSRoad::FGpuDecalInput& Decals = *SharedDecals;
			// CityEditGpu wave 5 S (B2): the tile's instances drawn from the network's composition pool on the GPU, by range (CSRoadGpuMesh.h).
			if (Item.Drawn.Num() > 0 && (!MeshInput.BuildResident(Graph, Assets, Item.Drawn, Item.Context, TileState->Compositions, OutError) || !MeshInput.ApplyRefinementFrom(*Counted, OutError))) return Fail();
			if (MeshInput.NumDrawnIndices == 0)
			{
				// CityEditGpu wave 5 S: a tile an edit's build leaves without roads keeps its component, drawing nothing (its GPU mesh, its bake and
				// its decals let go), while edits go on: a road that comes back over the border draws in it again, instead of in a component made
				// anew. ReleaseOldTiles lets it go once edits settle. A build of everything, or one that waits, removes it (CSRoadTiles.h).
				FCSMeshTile* Emptied = Job.bWait || Job.bEverything ? nullptr : RoadTiles->Find(Item.Key);
				if (Emptied && Emptied->Component)
				{
					Emptied->Component->ReleaseContent();
					FCSRoadNetworkActor_Tile& Kept = CSRoadNetworkActor_TileOf(*Emptied);
					Kept.DecalFits.Reset();
					DestroyComponents(Kept.Decals);
					Kept.Roads = 0;
					Kept.Vertices = 0;
					Kept.Triangles = 0;
					Kept.DecalInstances = 0;
					TileState->Parked.Add(Item.Key);
				}
				else
				{
					RemoveTile(Item.Key);
					TileState->Parked.Remove(Item.Key);
				}
				Done++;
				continue;
			}
			const FCSMeshTile* Known = RoadTiles->Find(Item.Key);
			const bool bKnown = Known != nullptr;
			const int64 Held = Known && Known->Component ? Known->Component->GetGpuBytes() : 0;
			const int64 Bytes = UCSMeshRenderComponent::EstimateGpuBytes(MeshInput.NumVertices, MeshInput.NumIndices);
			if (Job.Budget < MAX_int64)
			{
				const int64 Others = GpuMeshBytes() - Held;
				NextTileBytes = Bytes;
				if (Others > 0 && Others + NextTileBytes > Job.Budget) break;
			}
			// Short of video memory: this tile and the rest wait as they are.
			if (VideoMemoryShort(Bytes - Held))
			{
				bWaitingForVideoMemory = true;
				break;
			}
			TBitArray<> Keep(false, Graph.Roads.Num());
			for (const int32 Road : Item.Roads) Keep[Road] = true;
			CSRoad::FDecalScope Scope;
			Scope.Lanes = &Lanes;
			Scope.Keep = &Keep;
			if (bMarkings && !Decals.Build(Graph, Assets, Graphed->Result, MeshInput, OutError, &Scope)) return Fail();
			FCSMeshTile& Tile = EnsureTile(Item.Key);
			FMeshTargets Targets;
			// The tile's component draws the mesh once the write has landed, in place of the last one or of its bake.
			Targets.Road = Tile.Component;
			if (!Job.bWait) Targets.SharedMesh = SharedMesh;
			if (bMarkings)
			{
				ResolveDecalMaterials(Decals, ByBaseColor, Assets);
				Targets.Decals = &Decals;
				if (!Job.bWait) Targets.SharedDecals = SharedDecals;
			}
			if (!WriteMeshes(Graphed->Input, Graphed->Shared, MeshInput, ByBaseColor, Assets, Targets, OutError))
			{
				if (!Targets.bRefused) return Fail();
				// The GPU mesh found too little video memory to grow: the tile stays as it was (one just made for it goes
				// again), pending with the rest.
				if (!bKnown) RemoveTile(Item.Key);
				OutError.Reset();
				bWaitingForVideoMemory = true;
				break;
			}
			VideoMemoryTaken += FMath::Max<int64>(Bytes - Held, 0);
			EditMs += Targets.AllocationMs + Targets.RoadMs;
			// A new GPU mesh: whatever was baked or baking is of the old one, and goes once this one is drawn, which is its
			// component's business (when the write lands; now, written waiting).
			FCSRoadNetworkActor_Tile& Kept = CSRoadNetworkActor_TileOf(Tile);
			Kept.Roads = Item.Roads.Num();
			Kept.Vertices = int32(MeshInput.NumDrawnVertices);
			Kept.Triangles = int32(MeshInput.NumDrawnIndices / 3);
			// CityEditGpu wave 5 S: a tile kept empty that draws again.
			TileState->Parked.Remove(Item.Key);
			if (bMarkings)
			{
				DrawDecals(Decals, Targets.Fit, Kept.DecalFits);
				if (Kept.DecalFits.Num() > 0) TileState->DecalFits.Add(Item.Key);
			}
			else
			{
				Kept.DecalFits.Reset();
				DestroyComponents(Kept.Decals);
				Kept.DecalInstances = 0;
			}
			Done++;
		}
		Job.Written.SetNum(Done);
		Work.SetNum(Done);
		// CityEditGpu B3: the written tiles' decals drawn now, in one round after their road meshes' graphs (else the next tick draws them).
		if (bMarkings && Done > 0) TickAllDecalFits();
		TileState->Commit(Job.Tiles, Job.Signature, Job.Dirty, Job.Edited, Job.Written);
		// CityEditGpu B1: what the GPU found goes into its table now that the build is committed; what the job did, for the tests.
		CSRoad::CommitTileScan(*TileState, Job.Detected.Scan.Get(), Job.Dirty);
		TileState->LastScanned = Job.Detected.Scan ? Job.Detected.Scan->Candidates.Num() : 0;
		TileState->LastFound = Job.Found.Array();
		TileState->LastFound.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
		TileState->LastRoundTrips = Job.RoundTrips;
		TileState->LastWaitTicks = Job.Frames;
		const double TileMs = Lap();

		NumRoads = Specs.Num();
		// CityEditGpu wave 5 S: the tiles that draw; those kept empty through edits are not counted.
		NumTiles = 0;
		TilesRebuilt = Work.Num();
		EditedTilesRebuilt = 0;
		{
			int32 Index = 0;
			for (const TPair<FIntPoint, TArray<int32>>& Pair : Job.Dirty)
			{
				if (Index++ >= Job.Edited) break;
				if (Job.Written.Contains(Pair.Key)) EditedTilesRebuilt++;
			}
		}
		RoadsRebuilt = Job.Batch.Num();
		RoadsGraphed = Job.Detected.Graph.Roads.Num() + (Graphed == &Job.Drawing ? Job.Drawing.Graph.Roads.Num() : 0);
		NumVertices = 0;
		NumTriangles = 0;
		NumMarkingInstances = 0;
		for (const TPair<FIntPoint, FCSMeshTile>& Pair : RoadTiles->GetTiles())
		{
			const FCSRoadNetworkActor_Tile* Kept = CSRoadNetworkActor_TileOf(Pair.Value);
			NumTiles += Kept && Kept->Roads > 0 ? 1 : 0;
			NumVertices += Kept ? Kept->Vertices : 0;
			NumTriangles += Kept ? Kept->Triangles : 0;
			NumMarkingInstances += Kept ? Kept->DecalInstances : 0;
		}
		// A build of everything wrote the lane table whole as its detection landed (above): nothing waits for edits to settle. Else a road that
		// came, went or asks for something else has the network wait for them (CSRoadNetworkPreview.h); field, terrace, path or reserved-plot
		// boxes alone do not, and a wait already asked for stays.
		if (Job.bEverything) bPreviewStale = false;
		else if (Job.bRoadsChanged) bPreviewStale = true;
		// Where the tiles written are, when they are few.
		FString At;
		if (Job.Written.Num() <= 8) for (const FIntPoint& Tile : Job.Written) At += FString::Printf(TEXT(" (%d, %d)"), Tile.X, Tile.Y);
		// CityEditGpu wave 5 S (B2): what the composition pool holds on the GPU (vertices 40 bytes, indices and triangle atlases 4, base triangles 16).
		const FUintVector3 Pooled = TileState->Compositions.ResidentSizes();
		const double PoolMiB = (double(Pooled.X) * 40.0 + double(Pooled.Y) * 4.0 + double(Pooled.Y / 3u) * 4.0 + double(Pooled.Z) * 16.0) / double(1 << 20);
		UE_LOG(LogCSRoadNet, Log, TEXT("%s: %d roads in %d tiles, %d tiles (%d roads) rebuilt%s (%d of them edits' tiles, %d dirtied by this one), %d pending; %d roads graphed (%d affected); %d tiles looked at on the GPU, %d found changed, %d GPU round trips; road keys and reach %.3f ms, detection %.3f ms, dirty tiles %.3f ms, drawing graph %.1f ms, lanes %.1f ms, refinement counts %.1f ms, tile meshes %.1f ms (GPU mesh edits %.1f ms); waiting for the GPU %.1f ms or %d ticks; tile inputs %s: %d/%d road keys; graph maps %d roads, %d nodes; composition pool %d compositions, %.1f MiB; %d tiles kept empty"),
			*GetName(), NumRoads, NumTiles, TilesRebuilt, RoadsRebuilt, *At, EditedTilesRebuilt, Job.Fresh, TileState->NumPending(), RoadsGraphed, Job.Affected.Num(), TileState->LastScanned, Job.Found.Num(), Job.RoundTrips, Job.NetMs, Job.DetectMs, Job.DirtyMs, Job.GraphMs, LanesMs,
			CountMs, TileMs, EditMs, Job.WaitMs, Job.Frames, Job.Tiles.bIncremental ? TEXT("patched") : TEXT("rebuilt"), Job.Tiles.KeysBuilt, Specs.Num(),
			Job.Detected.RoadOfSpec.Num() + Job.Drawing.RoadOfSpec.Num(), Job.Detected.Graph.NumSavedNodes() + Job.Drawing.Graph.NumSavedNodes(), TileState->Compositions.NumResident(), PoolMiB,
			TileState->Parked.Num());
		TileState->KeepNetwork(MoveTemp(Job.Tiles), Job.Network);
		Job.Stage = EStage::Done;
	}
	return true;
}

bool ACSRoadNetworkActor::WriteMeshes(const CSRoad::FGpuGeometryInput& Geometry, const CSRoad::FPooledGeometry& SharedGeometry, const CSRoad::FGpuRoadMeshInput& MeshInput,
	const TMap<FString, UMaterialInterface*>& ByBaseColor, const CSRoad::FAssets& Assets, FMeshTargets& Targets, FString& OutError)
{
	double LapStart = FPlatformTime::Seconds();
	auto Lap = [&LapStart]()
	{
		const double Now = FPlatformTime::Seconds();
		const double Milliseconds = (Now - LapStart) * 1000.0;
		LapStart = Now;
		return Milliseconds;
	};
	// One material slot per atlas; MeshTriangleMaterials indexes these.
	TArray<TObjectPtr<UMaterialInterface>> Materials;
	for (const FString& Atlas : MeshInput.MaterialSlots)
	{
		UMaterialInterface* const* Found = ByBaseColor.Find(Assets.AtlasBaseColor(Atlas));
		if (!Found) MissingAtlases.AddUnique(Atlas);
		Materials.Add(Found ? *Found : FallbackMaterial.Get());
	}

	UCSMeshRenderComponent* RoadComponent = Targets.Road;
	RoadComponent->MeshMaterial = Materials.Num() > 0 ? Materials[0].Get() : FallbackMaterial.Get();
	const int32 NumSlots = FMath::Max(1, Materials.Num());

	// One graph: the road surface; the heights its connectors and crosswalks lie at, from its triangles
	// by their place in the index stream; then its material sections, which reorder them.
	const FTransform ActorToWorld = GetActorTransform();
	const FMatrix44f LocalToWorld(ActorToWorld.ToMatrixWithScale());
	const FMatrix44f WorldToLocal(ActorToWorld.ToInverseMatrixWithScale());
	const FBox WorldBounds = MeshInput.Bounds.TransformBy(ActorToWorld);
	const CSRoad::FGpuDecalInput* Decals = Targets.Decals && Targets.Decals->NumFitHeights > 0 ? Targets.Decals : nullptr;
	TSharedPtr<CSRoad::FDecalFitReadback> Fit;
	if (Decals) Fit = MakeShared<CSRoad::FDecalFitReadback>();
	Targets.Fit = Fit;
	// Without waiting: the edit holds what it reads; once it has run, its sections (published with it) and its mesh are drawn.
	// A mesh without the room is written into a new one that the render thread allocates with the edit, with room to grow, and
	// that takes its place then (UCSMeshRenderComponent::WriteAsync, CSMeshWrite.h): no flush for the room either.
	const TSharedPtr<const CSRoad::FGpuDecalInput> SharedDecals = Decals ? Targets.SharedDecals : nullptr;
	const int32 NumSections = Materials.Num();
	if (Targets.SharedMesh && (!Decals || SharedDecals) && SharedGeometry.IsValid())
	{
		const CSMeshWrite::EResult Write = RoadComponent->WriteAsync(Materials, MeshInput.NumVertices, MeshInput.NumIndices, NumSlots,
			[Shared = SharedGeometry, Mesh = Targets.SharedMesh, SharedDecals, Fit, LocalToWorld, WorldToLocal, WorldBounds, NumSlots, NumSections](FCSMeshEditContext& Context)
			{
				CSRoadNetworkActor_RecordRoadMesh(Context, nullptr, Shared, *Mesh, SharedDecals.Get(), Fit, LocalToWorld, WorldToLocal, WorldBounds, NumSlots, NumSections);
			});
		Targets.RoadMs = Lap();
		Targets.bQueued = Write == CSMeshWrite::EResult::Queued;
		if (Targets.bQueued) return true;
		if (Write == CSMeshWrite::EResult::Refused)
		{
			Targets.bRefused = true;
			OutError = FString::Printf(TEXT("Could not allocate %u vertices / %u indices"), MeshInput.NumVertices, MeshInput.NumIndices);
		}
		else OutError = TEXT("The road mesh's last write is still on its way");
		return false;
	}

	// Waiting (Rebuild): the room, then the edit, drawn at once. The mesh is the component's latest, as one written
	// without waiting is.
	TObjectPtr<UCSMesh>& RoadObject = RoadComponent->GetLatestMesh();
	if (!RoadObject || RoadObject->GetOuter() != RoadComponent) RoadObject = NewObject<UCSMesh>(RoadComponent);
	// The arg sets of a mesh not yet allocated are only declared, and its allocation makes them: one flush, not two.
	const FCSMeshResident* Resident = RoadObject->GetResidentPtr();
	if (!Resident || !Resident->IsAllocated()) RoadObject->EnsureIndirectDrawCapacitySync(NumSlots);
	// The room first: a mesh refused it (its video memory check) keeps what it drew, materials and all.
	if (!RoadObject->EnsureCapacitySync(int32(MeshInput.NumVertices), int32(MeshInput.NumIndices)))
	{
		Targets.bRefused = true;
		OutError = FString::Printf(TEXT("Could not allocate %u vertices / %u indices"), MeshInput.NumVertices, MeshInput.NumIndices);
		return false;
	}
	RoadObject->Materials = Materials;
	RoadObject->NotifyMaterialsChanged();
	RoadObject->EnsureIndirectDrawCapacitySync(NumSlots);
	// One written without waiting may be drawn in its place, or be about to: it goes.
	UCSMesh* Shown = RoadComponent->GetGpuMesh();
	RoadComponent->SetGpuMesh(RoadObject);
	if (Shown && Shown != RoadObject && Shown->GetOuter() == RoadComponent) Shown->ReleaseDeferred();
	Targets.AllocationMs = Lap();
	const bool bEdited = RoadObject->EditMeshSync([&](FCSMeshEditContext& Context)
	{
		CSRoadNetworkActor_RecordRoadMesh(Context, &Geometry, SharedGeometry, MeshInput, Decals, Fit, LocalToWorld, WorldToLocal, WorldBounds, NumSlots, NumSections);
	});
	if (!bEdited)
	{
		OutError = TEXT("The road mesh refused the edit");
		return false;
	}
	Targets.RoadMs = Lap();
	return true;
}

void ACSRoadNetworkActor::DrawDecals(const CSRoad::FGpuDecalInput& Decals, const TSharedPtr<CSRoad::FDecalFitReadback>& Fit, TArray<TSharedPtr<CSRoad::FDecalFitReadback>>& Fits)
{
	// CityEditGpu B3: the decals wait for their round (the next tick's TickAllDecalFits, or FinishWrites), which fits and writes them on the
	// GPU with every other tile's; until then the decals drawn before stay. Decals without a fitted grid had no Fit of WriteMeshes': one of
	// their own.
	const TSharedPtr<CSRoad::FDecalFitReadback> Write = Fit ? Fit : MakeShared<CSRoad::FDecalFitReadback>();
	Write->Take(Decals);
	Fits.Add(Write);
}

bool ACSRoadNetworkActor::TickDecalFits(TArray<TSharedPtr<CSRoad::FDecalFitReadback>>& Fits, TSharedPtr<CSRoad::FDecalTile>& Tile, TArray<CSRoad::FDecalRoundEntry>& Round)
{
	if (Fits.Num() == 0) return false;
	CSRoad::FDecalRoundEntry& Entry = Round.AddDefaulted_GetRef();
	Entry.Write = Fits.Last();
	Entry.Tile = &Tile;
	Fits.Reset();
	return true;
}

void ACSRoadNetworkActor::TickAllDecalFits()
{
	// Every tile's latest decals, and the whole build's, in one round; where each one's count goes.
	TArray<CSRoad::FDecalRoundEntry> Round;
	TArray<int32*> Counts;
	if (RoadTiles && TileState)
	{
		// The tiles whose writes left decals to fit (FTileState::DecalFits), not every tile.
		for (const FIntPoint& Key : TileState->DecalFits)
		{
			FCSMeshTile* Tile = RoadTiles->Find(Key);
			if (!Tile || !Tile->Host) continue;
			FCSRoadNetworkActor_Tile& Kept = CSRoadNetworkActor_TileOf(*Tile);
			if (TickDecalFits(Kept.DecalFits, Kept.Decals, Round)) Counts.Add(&Kept.DecalInstances);
		}
		TileState->DecalFits.Reset();
	}
	const int32 Tiles = Round.Num();
	if (Content && TickDecalFits(MarkingFits, Content->MarkingDecals, Round)) Counts.Add(&NumMarkingInstances);
	MarkingFits.Reset();
	CSRoad::FDecalPool* Pool = Round.Num() > 0 || DecalPool ? EnsureDecalPool() : nullptr;
	if (!Pool) return;
	if (Round.Num() == 0)
	{
		// Nothing written: what tiles gave up since, hidden; the pool gone once markings are off and nothing is drawn.
		Pool->FlushHides();
		if (!bBuildMarkings && Pool->IsEmpty()) ResetDecalPool();
		return;
	}
	CSRoad::FDecalPoolHost Host;
	Host.Owner = this;
	Host.Parent = GetRootComponent();
	Host.Components = &MarkingComponents;
	Host.Material = [this](const FString& Surface, bool bFitted) { return DecalSurfaceMaterial(Surface, bFitted); };
	Host.UnitMesh = [this](int32 Columns) -> UStaticMesh*
	{
		if (Columns <= 0)
		{
			if (!DecalStrip) DecalStrip = CSRoad::MakeDecalStripMesh(this);
			return DecalStrip.Get();
		}
		TObjectPtr<UStaticMesh>& Grid = DecalGrids.FindOrAdd(Columns);
		if (!Grid) Grid = CSRoad::MakeDecalGridMesh(this, Columns);
		return Grid.Get();
	};
	Host.NetworkToWorld = GetActorTransform();
	Pool->Flush(Round, Host);
	for (int32 Index = 0; Index < Round.Num(); Index++) *Counts[Index] = Round[Index].Instances;
	if (Tiles == 0) return;
	NumMarkingInstances = 0;
	for (const TPair<FIntPoint, FCSMeshTile>& Pair : RoadTiles->GetTiles()) if (const FCSRoadNetworkActor_Tile* Kept = CSRoadNetworkActor_TileOf(Pair.Value)) NumMarkingInstances += Kept->DecalInstances;
}

CSRoad::FDecalPool* ACSRoadNetworkActor::EnsureDecalPool()
{
	// The pool is the content's: content made anew starts it anew (the rows of the old went with what it built).
	if (DecalPool && !DecalPool->IsFor(Content)) ResetDecalPool();
	if (!DecalPool && Content) DecalPool = MakeShared<CSRoad::FDecalPool>(Content);
	return DecalPool.Get();
}

void ACSRoadNetworkActor::ResetDecalPool()
{
	// Without a wait (CSRoad::DestroyDecalComponent).
	if (DecalPool) DecalPool->DestroyComponents(&MarkingComponents);
	DecalPool.Reset();
	// Any the pool lost track of.
	for (UCSGpuInstancedMeshComponent* Component : MarkingComponents) CSRoad::DestroyDecalComponent(Component);
	MarkingComponents.Reset();
}

TArray<ACSRoadNetworkActor::FDecalForTest> ACSRoadNetworkActor::DecalInstancesForTest()
{
	TArray<FDecalForTest> Out;
	// What waits for its round, drawn first.
	TickAllDecalFits();
	TArray<CSRoad::FDecalPool::FDrawn> Drawn;
	if (!DecalPool || !DecalPool->ReadForTest(Drawn)) return Out;
	for (CSRoad::FDecalPool::FDrawn& One : Drawn)
	{
		FDecalForTest& Decal = Out.AddDefaulted_GetRef();
		Decal.Material = One.Material ? One.Material->GetPathName() : FString(TEXT("none"));
		Decal.Priority = One.Priority;
		Decal.Origin = One.Origin;
		Decal.Size = One.Size;
		Decal.Data = MoveTemp(One.Data);
	}
	return Out;
}

int32 ACSRoadNetworkActor::DecalComponentsForTest() const
{
	return DecalPool ? DecalPool->NumComponents() : 0;
}

int32 ACSRoadNetworkActor::DecalPagesMadeForTest() const
{
	return DecalPool ? DecalPool->PagesMade() : 0;
}

void ACSRoadNetworkActor::LandWrites()
{
	CSMeshWrite::LandMeshWrites();
}

void ACSRoadNetworkActor::FinishWrites()
{
	LandWrites();
	auto Pending = [this]()
	{
		if (MarkingFits.Num() > 0) return true;
		if (!RoadTiles || !TileState) return false;
		// The tiles whose writes left decals to fit (FTileState::DecalFits), not every tile.
		for (const FIntPoint& Key : TileState->DecalFits)
		{
			const FCSMeshTile* Tile = RoadTiles->Find(Key);
			const FCSRoadNetworkActor_Tile* Kept = Tile ? CSRoadNetworkActor_TileOf(*Tile) : nullptr;
			if (Kept && Kept->DecalFits.Num() > 0) return true;
		}
		return false;
	};
	// Each round: the GPU done with every copy, a look at each, then what landed drawn.
	for (int32 Round = 0; Round < 100 && Pending(); Round++)
	{
		ENQUEUE_RENDER_COMMAND(CSRoadFinishWrites)([](FRHICommandListImmediate& RHICmdList) { RHICmdList.BlockUntilGPUIdle(); });
		UCSMesh::CountedBlockingFlush();
		TickAllDecalFits();
		UCSMesh::CountedBlockingFlush();
		TickAllDecalFits();
	}
	// What landed may have covered tiles of an old size.
	ReleaseOldTiles();
}

void ACSRoadNetworkActor::ResolveDecalMaterials(CSRoad::FGpuDecalInput& Decals, const TMap<FString, UMaterialInterface*>& ByBaseColor, const CSRoad::FAssets& Assets)
{
	// CityEditGpu B3: a tile's road mesh graph, recorded after this, gathers the receivers (their corners) into this for the round, which fits
	// the decals of every tile written with it. A whole build's fits them in its own graph (its receivers are the whole network's: corners would
	// take nine times their memory), and the round takes its heights.
	if (bLocalUpdate) Decals.Gathered = MakeShared<CSRoad::FDecalGathered>();
	// What each surface draws: strips (1), fitted grids (2).
	TArray<uint8> Kinds;
	Kinds.SetNumZeroed(Decals.MaterialSlots.Num());
	for (const CSRoad::FGpuDecalItem& Item : Decals.Items) if (Kinds.IsValidIndex(int32(Item.MaterialSlot))) Kinds[Item.MaterialSlot] |= Item.Kind == uint32(CSRoad::EDecalKind::Strip) ? 1 : 2;
	for (int32 Slot = 0; Slot < Decals.MaterialSlots.Num(); Slot++)
	{
		const FString& Surface = Decals.MaterialSlots[Slot];
		for (const bool bFitted : { false, true })
		{
			if ((Kinds[Slot] & (bFitted ? 2 : 1)) == 0) continue;
			const TSoftObjectPtr<UMaterialInterface>& Master = bFitted ? FittedDecalMaterial : DecalMaterial;
			UMaterialInterface* Parent = Master.LoadSynchronous();
			const FString Key = bFitted ? Surface + TEXT("|fitted") : Surface;
			if (const TObjectPtr<UMaterialInstanceDynamic>* Known = DecalSurfaces.Find(Key); Known && *Known && (*Known)->Parent == Parent) continue;
			DecalSurfaces.Remove(Key);
			UMaterialInterface* const* Look = ByBaseColor.Find(Assets.SurfaceBaseColor(Surface));
			if (!Parent) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: no decal material %s (Scripts/CS2Road/MakeRoadDecalMaterial.py makes it)"), *GetName(), *Master.ToString());
			if (!Look || !Parent)
			{
				MissingMarkingSurfaces.AddUnique(Surface);
				continue;
			}
			// The M_CS2 decal material's look (Scripts/ImportCS2Roads.py): its albedo texture and tint.
			UMaterialInstanceDynamic* Instance = UMaterialInstanceDynamic::Create(Parent, this);
			UTexture* Albedo = nullptr;
			if ((*Look)->GetTextureParameterValue(FHashedMaterialParameterInfo(TEXT("albedo")), Albedo) && Albedo) Instance->SetTextureParameterValue(TEXT("albedo"), Albedo);
			FLinearColor Tint = FLinearColor::White;
			if ((*Look)->GetVectorParameterValue(FHashedMaterialParameterInfo(TEXT("Tint")), Tint)) Instance->SetVectorParameterValue(TEXT("Tint"), Tint);
			DecalSurfaces.Add(Key, Instance);
		}
	}
}

UMaterialInterface* ACSRoadNetworkActor::DecalSurfaceMaterial(const FString& Surface, bool bFitted) const
{
	const TObjectPtr<UMaterialInstanceDynamic>* Known = DecalSurfaces.Find(bFitted ? Surface + TEXT("|fitted") : Surface);
	return Known ? Known->Get() : nullptr;
}

void ACSRoadNetworkActor::DestroyComponents(TSharedPtr<CSRoad::FDecalTile>& Tile)
{
	// Its rows back to the pool (FDecalTile's destructor), hidden with the next round.
	Tile.Reset();
}

void ACSRoadNetworkActor::UpdateBakeStats()
{
	NumNaniteTiles = RoadTiles ? RoadTiles->NumFrozen() : 0;
	GpuMeshMiB = float(double(GpuMeshBytes()) / double(1 << 20));
	NumNaniteGroundTiles = GroundMeshes ? GroundMeshes->NumFrozen() : 0;
	GroundGpuMeshMiB = GroundMeshes ? float(double(GroundMeshes->GpuBytes()) / double(1 << 20)) : 0.0f;
}

int64 ACSRoadNetworkActor::GpuMeshBytes() const
{
	return RoadTiles ? RoadTiles->GpuBytes() : 0;
}

int64 ACSRoadNetworkActor::GpuMeshBudgetBytes() const
{
#if WITH_EDITOR
	if (bLocalUpdate && bBakeNanite && GpuMeshBudget > 0) return int64(GpuMeshBudget) << 20;
#endif
	return MAX_int64;
}

void ACSRoadNetworkActor::ReleaseOldTiles()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_ReleaseOldTiles);
	int32 Old = 0;
	if (RoadTiles)
	{
		RoadTiles->ReleaseCovered();
		Old += RoadTiles->NumRetired();
	}
	// CityEditGpu wave 5 S: the road tiles edits left without roads kept their components while edits went on (AdvanceTiles); once edits have
	// settled (EditsSettled) those still empty go, their components with them.
	if (RoadTiles && TileState && TileState->Parked.Num() > 0 && EditsSettled())
	{
		for (const FIntPoint& Key : TileState->Parked)
		{
			const FCSMeshTile* Tile = RoadTiles->Find(Key);
			const FCSRoadNetworkActor_Tile* Kept = Tile ? CSRoadNetworkActor_TileOf(*Tile) : nullptr;
			if (Kept && Kept->Roads == 0 && !(Tile->Component && Tile->Component->IsWriteInFlight())) RoadTiles->Remove(Key);
		}
		TileState->Parked.Reset();
	}
	if (GroundMeshes)
	{
		GroundMeshes->ReleaseCovered();
		Old += GroundMeshes->NumRetired();
	}
	// The buildings' pages (CityEditGpu C7): an old one goes once the layout has none of the new pages' tiles over it pending and none of
	// their writes is on its way (the set's IsPending).
	if (BuildingPages)
	{
		BuildingPages->ReleaseCovered();
		Old += BuildingPages->NumRetired();
	}
	NumOldTiles = Old;
}

double ACSRoadNetworkActor::RoadTileCm() const
{
	return CSCity::GridTileCm(double(TileSize) * 100.0);
}

double ACSRoadNetworkActor::BuildingTileCm() const
{
	// 0: as the roads' tiles.
	return BuildingTileSize > 0.0f ? CSCity::GridTileCm(double(BuildingTileSize) * 100.0) : RoadTileCm();
}

double ACSRoadNetworkActor::GroundTileCm() const
{
	return CSCity::GroundTileCm(double(GroundTileSize > 0.0f ? GroundTileSize : TileSize) * 100.0);
}

bool ACSRoadNetworkActor::VideoMemoryShort(int64 Bytes)
{
	if (!bLocalUpdate || MinFreeVideoMemory <= 0) return false;
	// The driver's budget for this process less what it uses (a DXGI query): measured or not at all.
	const double Now = FPlatformTime::Seconds();
	if (VideoMemorySeconds < 0.0 || Now - VideoMemorySeconds > 0.25)
	{
		VideoMemorySeconds = Now;
		VideoMemoryTaken = 0;
		const CSGpuMemoryBudget::FMemorySnapshot Snapshot = CSGpuMemoryBudget::QueryMemorySnapshot();
		FreeVideoMemoryMiB = Snapshot.bAvailableIsMeasured ? float(double(Snapshot.AvailableVideoMemory) / double(1 << 20)) : -1.0f;
	}
	if (FreeVideoMemoryMiB < 0.0f) return false;
	return double(FreeVideoMemoryMiB) - double(VideoMemoryTaken + FMath::Max<int64>(Bytes, 0)) / double(1 << 20) < double(MinFreeVideoMemory);
}

int64 ACSRoadNetworkActor::EstimateTileBytes(const FCSMeshTile* Known, int32 Roads, double TrianglesPerRoad)
{
	// As its last build, else the tiles' average per road; road meshes have about 1.1 vertices a triangle.
	const FCSRoadNetworkActor_Tile* Kept = Known ? CSRoadNetworkActor_TileOf(*Known) : nullptr;
	if (Kept && Kept->Triangles > 0) return UCSMeshRenderComponent::EstimateGpuBytes(uint32(Kept->Vertices), uint32(Kept->Triangles) * 3u);
	const double Triangles = double(Roads) * TrianglesPerRoad;
	return UCSMeshRenderComponent::EstimateGpuBytes(uint32(Triangles * 1.1), uint32(Triangles) * 3u);
}

FCSMeshTile& ACSRoadNetworkActor::EnsureTile(const FIntPoint& Key)
{
	// Its component is made at build time, never saved or copied: a loaded or duplicated network builds its own.
	return *RoadTiles->Ensure(Key);
}

void ACSRoadNetworkActor::RemoveTile(const FIntPoint& Key)
{
	// Its mesh, its bake and its decals with it.
	if (RoadTiles) RoadTiles->Remove(Key);
}

CSRoad::FRoadMapGpu& ACSRoadNetworkActor::EnsureRoadMap()
{
	if (!RoadMap)
	{
		// A whole number of 64 m pages, as the plots' and the field's frames (CSRoadMapGpu.h).
		const FVector Location = GetActorLocation();
		RoadMap = MakeShared<CSRoad::FRoadMapGpu>(FVector2D(FMath::FloorToDouble(Location.X / 6400.0) * 6400.0, FMath::FloorToDouble(Location.Y / 6400.0) * 6400.0));
	}
	return *RoadMap;
}

void ACSRoadNetworkActor::ClearTiles()
{
	if (RoadTiles) RoadTiles->Clear();
	// The road map (CSRoadMapGpu.h) is no tile's: it holds the network as last built until the whole build lands and replaces it.
	if (TileState) TileState->Reset();
	NumTiles = 0;
	TilesRebuilt = 0;
	EditedTilesRebuilt = 0;
	RoadsRebuilt = 0;
}

uint64 ACSRoadNetworkActor::TileSignature(bool bLeftHand) const
{
	FXxHash64Builder Hash;
	auto Add = [&Hash](const auto& Value) { Hash.Update(&Value, sizeof(Value)); };
	const double RoadCm = RoadTileCm();
	Add(RoadCm);
	Add(bLeftHand);
	Add(bBuildMarkings);
	Add(bBakeNanite);
	const FMatrix Placement = GetActorTransform().ToMatrixWithScale();
	Add(Placement);
	const UMaterialInterface* Fallback = FallbackMaterial.Get();
	Add(Fallback);
	const FString Folders = MaterialFolder.Path + TEXT("|") + ResolveAssetDirectory() + TEXT("|") + DecalMaterial.ToString() + TEXT("|") + FittedDecalMaterial.ToString();
	Hash.Update(*Folders, Folders.Len() * sizeof(TCHAR));
	return Hash.Finalize().Hash;
}

bool ACSRoadNetworkActor::TileFocus(double TileCm, FVector2D& OutFocus) const
{
	FVector Camera;
	if (TileCm <= 0.0 || !CameraLocation(Camera)) return false;
	// The tiles' frame: squares of the world from its origin (CSCityGrid.h), TileCm to a tile.
	OutFocus = FVector2D(Camera.X / TileCm, Camera.Y / TileCm);
	return true;
}

void ACSRoadNetworkActor::BuildBatchBuildings(const TArray<CSRoad::FSplineRoad>& Splines, const TSharedPtr<const CSRoad::FSavedNetwork>& Network, CSRoad::FAssets& Assets, const CSRoad::FSavedTerrain* Terrain, const CSRoad::FSplineNetworkDiff* Diff)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_BuildBatchBuildings);
	const double StartTime = FPlatformTime::Seconds();
	const FTransform NetworkToWorld = GetActorTransform();
	const double TileCm = BuildingTileCm();
	BuildingTileSizeInUse = float(TileCm * 0.01);
	CSCity::FLotSettings Settings;
	Settings.Frontage = double(Lots.Frontage) * 100.0;
	Settings.Gap = double(Lots.Gap) * 100.0;
	Settings.Setback = double(Lots.Setback) * 100.0;
	Settings.MinDepth = double(Lots.MinDepth) * 100.0;
	Settings.MaxDepth = double(FMath::Max(Lots.MinDepth, Lots.MaxDepth)) * 100.0;
	Settings.MinHeight = double(Lots.MinHeight) * 100.0;
	Settings.MaxHeight = double(FMath::Max(Lots.MinHeight, Lots.MaxHeight)) * 100.0;
	Settings.bFill = Lots.bFillBlocks;
	Settings.FillDepth = double(Lots.FillDepth) * 100.0;
	Settings.MinSize = double(FMath::Max(Lots.MinWidth, 0.0f)) * 100.0;
	Settings.Seed = Lots.Seed;
	// CityEditGpu wave 8 L8: the widest a plot can be along its road (the building maps' sizes up to SizeCap; CSCityLotsLayoutGpu.h) in what
	// reaches it: for the reaches only, a frontage whose strip is that wide (CSCity::LotStrip).
	const double SizeCapCm = double(FMath::Max(Lots.SizeCap, 0.0f)) * 100.0;
	CSCity::FLotSettings Reaching = Settings;
	Reaching.Frontage = FMath::Max(Settings.Frontage, SizeCapCm / (Settings.bFill ? 1.5 : 1.0));
	UCSCityFacadeKit* Kit = ResolveBuildingKit();
	const TArray<UStaticMesh*> Meshes = ResolveBuildingMeshes();
	if (!Kit && Meshes.Num() == 0) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: no building kit (and the default one is missing): the plots stay empty"), *GetName());
	// The kits' tables, the kit's and then a style kit's a bank, worked out once and kept (CityEditGpu A5). While a mesh their attachments
	// need is still loading, the batch buildings stand as they are and this build takes nothing in: once it is in, the network builds again
	// (its inputs then read afresh, Cache.Network being behind).
	const TArray<const UCSCityFacadeKit*> Styles = ResolveStyleKits();
	TArray<TSharedRef<const CSCity::FFacadeKitTables>> KitBanks;
	bWaitingForKitMeshes = Kit && !CSCity::FindKitBanks(*Kit, Styles, KitBanks, this, [Self = TWeakObjectPtr<ACSRoadNetworkActor>(this)]()
	{
		if (ACSRoadNetworkActor* Waiting = Self.Get()) Waiting->RequestRebuild();
	});
	if (bWaitingForKitMeshes)
	{
		PendingBuildingTiles = 0;
		BuildingTilesRebuilt = 0;
		BuildingTilesLaidOut = 0;
		UE_LOG(LogCSRoadNet, Log, TEXT("%s: the batch buildings wait for meshes their kits' attachments need, still loading"), *GetName());
		return;
	}
	const uint64 KitHash = Kit ? KitBanks[0]->Hash : 0;
	// The style kits the field's building styles name, and the air blocks over the streets (with a kit only).
	uint64 StylesHash = 0;
	for (int32 Style = 0; Style < Styles.Num(); Style++)
	{
		// A bank's tables (a null style is the kit's); past the field's last style, none is written with it.
		const uint64 Values[] = { StylesHash, KitBanks.IsValidIndex(Style + 1) ? KitBanks[Style + 1]->Hash : Styles[Style] ? CSCity::KitHash(*Styles[Style]) : KitHash };
		StylesHash = FXxHash64::HashBuffer(Values, sizeof(Values)).Hash;
	}
	const bool bAir = AirBlocks.bEnabled && Kit && Meshes.Num() == 0;
	// CityEditGpu wave 12 W2 (the user's ruling of 2026-12-10: a building too narrow is held to a least width, an air block's too): the air
	// blocks at least as many bays each way as the widest least size of the banks' own corners asks (CSCity::FacadeLeastSize), as a street's
	// (CSCityStreetActor.cpp's Relayout).
	double AirLeast = 0.0;
	for (const TSharedRef<const CSCity::FFacadeKitTables>& Bank : KitBanks) AirLeast = FMath::Max(AirLeast, Bank->LeastSize(ECSCityCornerStyle::Auto));
	const CSCity::FAirLotSettings AirSettings = CSCity::AirLotSettings(AirBlocks, Settings.Setback, UCSCityFacadeKit::StoreyCm(Kit), AirLeast);
	// CityEditGpu wave 4 L: the content gone (DestroyContent drops the lot state): the plots on the GPU go with it and the base is laid out anew.
	if (!LotState)
	{
		LotState = MakeUnique<CSCity::FLotState>();
		LotsGpu.Reset();
	}
	CSCity::FLotState& State = *LotState;
	if (!LotsGpu) LotsGpu = MakeUnique<FLotsGpuState>();
	FLotsGpuState& OnGpu = *LotsGpu;
	// A tile size that changed: the tiles there are stay drawn until those of the new size over them are written (ReleaseOldTiles). The
	// layout starts over by itself: its signature holds the size. The tiles' fingerprints are of the old size's keys: they go, with what was
	// pending.
	if (BuildingTilesCm != TileCm)
	{
		OnGpu.Table.Reset();
		OnGpu.Pending.Reset();
		OnGpu.PendingAir.Reset();
		OnGpu.TileAir.Reset();
		// CityEditGpu C7: what the tiles drew stays with their pages, which retire whole. CityEditGpu wave 11 U: the unloaded pages' keys are of
		// the size before; the new pages are decided on as their tiles are first written (the old ones far off go as soon as that scan lands).
		BuildingTiles.Reset();
		ResetBuildingShapes();
		BuildingTilesCm = TileCm;
		UnloadedBuildingPages.Reset();
		SwappingInPages.Reset();
		SyncBuildingPages(TileCm);
	}

	// CityEditGpu wave 4 L (CSCityLotsGpu.h): what the base is laid out from; when it changes, the base is laid out again. A kit with a plinth
	// seats its plots on the road along their fronts.
	const bool bPlinth = Meshes.Num() == 0 && Kit && Kit->Plinth.Mesh;
	// CityEditGpu wave 11 L (the user's ruling of 2026-12-07): the least plot a size painted makes, MinWidth, 4 m and three of the widest bay of
	// the kits the plots can be built with (the network's kit and its style kits, a null style being the kit; none with meshes), so that a plot
	// painted the narrowest has three bays along its front whatever style is painted on it: its slot no narrower than it and a Gap, its depth
	// scaled down to no less than it.
	double SizeFloor = FMath::Max(Settings.MinSize, 400.0);
	if (Meshes.Num() == 0 && Kit)
	{
		double Bay = FMath::Max(double(Kit->BayWidth), 50.0);
		for (const UCSCityFacadeKit* Style : Styles) if (Style) Bay = FMath::Max(Bay, double(Style->BayWidth));
		SizeFloor = FMath::Max(SizeFloor, 3.0 * Bay);
	}
	// CityEditGpu wave 12 D2 (CSCityLotsGpu.h, Decoupled): the base is the interior layer over its area (world cm; not valid: no base):
	// Lots.BaseArea (valid; the network's own x and y, m, either corner first; of no area: none) through the network's transform. Not set, the
	// level's first network (the first in actor order, as ACSCityLotEditActor::Active takes the first manager) is given its default box, none
	// another.
	const bool bDecoupled = CSCity::LotsBaseDecoupled();
	FBox2D BaseArea(ForceInit);
	bool bFirstNetwork = true;
	if (bDecoupled)
	{
		if (UWorld* World = GetWorld())
		{
			for (TActorIterator<ACSRoadNetworkActor> It(World); It; ++It)
			{
				if (!IsValid(*It) || It->IsTemplate()) continue;
				bFirstNetwork = *It == this;
				break;
			}
		}
		// CityEditGpu wave 12 D (the user's rulings of 2026-12-11): the default box, a square of Lots.BaseSide about the roads it has now
		// (CSRoadNetworkActor_DefaultBaseArea), set in Lots.BaseArea and kept: saved with the level, neither a road edit nor Rebuild after moves
		// it (the base laid out again only when the box is changed; unticking Is Valid has it given again about the roads there are then). With
		// no road, none yet.
		if (!Lots.BaseArea.bIsValid && bFirstNetwork)
		{
			const FBox2D Default = CSRoadNetworkActor_DefaultBaseArea(*Network, Terrain, double(Lots.BaseSide));
			if (Default.bIsValid)
			{
				Lots.BaseArea = Default;
				UE_LOG(LogCSRoadNet, Log, TEXT("%s: no Lots.BaseArea set: given the default base box, a %.0f m square about its roads' middle: (%.0f, %.0f)-(%.0f, %.0f) m"), *GetName(), Lots.BaseSide, Default.Min.X, Default.Min.Y, Default.Max.X, Default.Max.Y);
				if (GIsEditor && GetWorld() && !GetWorld()->IsGameWorld()) MarkPackageDirty();
			}
		}
		BaseArea = CSRoadNetworkActor_BaseBoxWorld(Lots.BaseArea, NetworkToWorld);
	}
	// CityEditGpu wave 12 D6a-3 (CSCityLotsGpu.h, Projected): decoupled with CSCity.LotsProjectToRoads and a base over an area, the derives cut or
	// push the base's plots near a road to its setback line and there is no street layer: no anchor laid out (none made for a road whose prefab
	// does not zone), no room for anchors to come, no reslot, no street row hidden. With no area (a box of no area; another network than the
	// level's first with none set; the first with neither a road nor a snapshot) there is no base to project: the street layer stays, as
	// decoupled alone has it, so that the switches' defaults leave no network without its plots.
	const bool bProjected = bDecoupled && CSCity::LotsProjectToRoads() && BaseArea.bIsValid;
	FXxHash64Builder SignatureHash;
	auto Sign = [&SignatureHash](const auto& Value) { SignatureHash.Update(&Value, sizeof(Value)); };
	for (const double Value : { Settings.Frontage, Settings.Gap, Settings.Setback, Settings.MinDepth, Settings.MaxDepth, Settings.MinHeight, Settings.MaxHeight, Settings.FillDepth, Settings.MinSize, TileCm }) Sign(Value);
	Sign(Lots.Vacancy);
	Sign(SizeCapCm);
	Sign(SizeFloor);
	Sign(Settings.bFill);
	Sign(Settings.Seed);
	// CityEditGpu wave 12 D2: decoupled, neither the plinth nor the terrain lays the base out (the derives seat it, and derive every plot again
	// when they change: FLotsGpuState::GroundKey); the road assets still do, as the street layer is laid out with them.
	if (!bDecoupled) Sign(bPlinth);
	const FMatrix Placement = NetworkToWorld.ToMatrixWithScale();
	Sign(Placement);
	const uint64 TerrainSerial = Terrain ? Terrain->Serial : 0;
	if (!bDecoupled) Sign(TerrainSerial);
	const CSRoad::FAssets* AssetSource = &Assets;
	Sign(AssetSource);
	// CityEditGpu wave 12 D2: decoupled, the interior layer as it is laid out then (its region the base's area, its backs never slanted).
	if (bDecoupled)
	{
		Sign(bDecoupled);
		Sign(BaseArea.bIsValid);
		Sign(BaseArea.Min);
		Sign(BaseArea.Max);
		for (const float Value : { Lots.InteriorDepth, Lots.FieldAngle, Lots.FieldWave, Lots.FieldWavelength }) Sign(Value);
		// CityEditGpu wave 12 D6a-3: projected, without the street layer (flipped, laid out afresh as Decoupled is; off, the signature as before).
		if (bProjected) Sign(bProjected);
	}
	// CityEditGpu wave 9 L8: the interior layer (CSCityLotsInterior.h), when it is on.
	else if (Lots.bInterior)
	{
		Sign(Lots.bInterior);
		for (const float Value : { Lots.InteriorDepth, Lots.InteriorReach, Lots.FieldAngle, Lots.FieldWave, Lots.FieldWavelength, Lots.InteriorSlant }) Sign(Value);
	}
	// CityEditGpu wave 12 D3 (CSCityLotsGpu.h, Facing): the interior layer laid out as the facing layer, when there is one.
	const bool bFacing = CSCity::LotsFacingField() && (bDecoupled ? BaseArea.bIsValid : Lots.bInterior);
	if (bFacing) Sign(bFacing);
	// CityEditGpu_Plan.md item 17 (CSCityLotsGpu.h, PaintedOnly; the user's ruling of 2026-12-14): decoupled, the facing layer lays the base
	// only over the cells the building maps paint, and the derives push no plot over a cell with nothing painted (CSCity.LotsBasePaintedOnly).
	const bool bPaintedOnly = bDecoupled && bFacing && CSCity::LotsBasePaintedOnly();
	if (bPaintedOnly) Sign(bPaintedOnly);
	const uint64 Signature = SignatureHash.Finalize().Hash;
	// What the tiles are written from besides their plots, in the GPU's fingerprints as their seed: a kit, a style kit or a mesh changed writes
	// every tile again, the plots as they are.
	FXxHash64Builder SeedHash;
	auto Seed = [&SeedHash](const auto& Value) { SeedHash.Update(&Value, sizeof(Value)); };
	Seed(KitHash);
	Seed(StylesHash);
	Seed(bAir);
	if (bAir)
	{
		const CSCity::FAirLotSettings& A = AirSettings;
		for (const double Value : { A.Frontage, A.Gap, A.Chance, A.CentreGap, A.Embed, A.JunctionMargin, A.Bay, A.Storey }) Seed(Value);
		for (const int32 Value : { A.MinBays, A.MaxBays, A.MinDepthBays, A.MaxDepthBays, A.MinStoreys, A.MaxStoreys, A.MinFirstStorey, A.MaxFirstStorey, A.Seed }) Seed(Value);
	}
	for (const UStaticMesh* House : Meshes) Seed(House);
	Seed(BuildingMeshFrontYaw);
	Seed(Lots.Seed);
	const uint64 WriteSeed = SeedHash.Finalize().Hash;
	auto HalfWidth = [&Assets](const FString& Prefab) { return double(Assets.Geometry(Prefab).m_DefaultWidth) * 50.0; };
	// A custom road's own setback and frontage (Data/CustomRoads.json "plots"), else the network's.
	auto SetbackOf = [&Assets, &Settings](const FString& Prefab) { return CSRoadNetworkActor_PlotSetback(Assets, Prefab, Settings.Setback); };
	// CityEditGpu P8 step 2 (CSCityLotsGpu.h's FLotsRoadSource): each prefab's clearance by the road map's id, from its width and setback as
	// the plots' inputs take them, for every name the map has an id for (CSRoadNetworkActor_FillRoadTables, which makes the city streets' too:
	// CityEditGpu wave 13 C13). Every prefab of the network is given its id first (the map keeps a
	// name's id for its life), so that the roads this build writes into the map are in the table: those of the roads that came alone when the
	// network is patched on the one the last build gave ids for, none when it is that one again (FLotsGpuState::PrefabsOf; every road's was a
	// find each, Palmsland ~6 k of them, 0.5-0.7 ms a build). An entry the base has that changed (a prefab's data changed in place: the inputs
	// keep a road's width and setback until refreshed) lays the base out afresh, every input refreshed; one that came is added.
	CSCity::FLotsRoadSource RoadSource;
	bool bClearanceChanged = false;
	CSRoad::FRoadMapGpu& Map = EnsureRoadMap();
	if (!OnGpu.PrefabsMap.HasSameObject(&Map) || OnGpu.PrefabsOf != Network)
	{
		const bool bPatched = OnGpu.PrefabsMap.HasSameObject(&Map) && OnGpu.PrefabsOf && Diff && Diff->bValid && Diff->bStableSlots
			&& Diff->BaseSnapshot.HasSameObject(OnGpu.PrefabsOf.Get());
		if (bPatched) for (const int32 Road : Diff->AddedRoads) if (Network->Roads.IsValidIndex(Road)) Map.PrefabId(Network->Roads[Road].Prefab);
		if (!bPatched) for (const CSRoad::FRoadSpec& Road : Network->Roads) Map.PrefabId(Road.Prefab);
		OnGpu.PrefabsOf = Network;
		OnGpu.PrefabsMap = RoadMap;
	}
	RoadSource.Map = Map.GetData();
	CSRoadNetworkActor_FillRoadTables(Map, Assets, Settings.Setback, RoadSource.Clearance, nullptr, RoadSource.ReachMax);
	for (int32 Id = 0; Id < FMath::Min(RoadSource.Clearance.Num(), OnGpu.Clearance.Num()); Id++) if (RoadSource.Clearance[Id] != OnGpu.Clearance[Id]) bClearanceChanged = true;
	OnGpu.Clearance = RoadSource.Clearance;
	// CityEditGpu wave 8 L8: the Rebuild button lays it out again from what there is now. CityEditGpu P8 step 2: so does a prefab's clearance that
	// changed (above), and a build that comes while a new base's layout waits for the road map (that layout never starts: the map it would read
	// may not hold the roads it was packed from).
	const bool bFull = !OnGpu.bBase || OnGpu.BaseKey != Signature || bRelayoutLots || bClearanceChanged || bool(OnGpu.Held.StartLayOut);
	bRelayoutLots = false;
	const TArray<CSRoad::FRoadSpec>& Roads = Network->Roads;
	if (!BuildingInputs || bFull) BuildingInputs = MakeUnique<FCSRoadBuildingInputs>();
	FCSRoadBuildingInputs& Cache = *BuildingInputs;
	Cache.Refreshed = 0;
	Cache.Selected = 0;
	const bool bSameNetwork = Cache.Network == Network;
	bool bRefreshInputs = bFull || (!bSameNetwork && (!Diff || !Diff->bValid || !Diff->bSplineChangesValid || Cache.Network != PreviewRoads));
	// Plot-only changes do not alter road geometry. Refresh their zoning too, using the full input
	// reconciliation on this uncommon settings edit; ordinary point edits use the road delta.
	if (!bRefreshInputs && !bSameNetwork) for (const int32 I : Diff->ChangedSplines) if (Cache.NoPlots.Contains(Splines[I].Id) == Splines[I].bPlots) bRefreshInputs = true;

	auto FrontageOf = [&Assets](const FString& Prefab)
	{
		const CSRoad::FAssets::FPlots* Custom = Assets.Plots(Prefab);
		return Custom && Custom->Frontage > 0.0 ? Custom->Frontage * 100.0 : -1.0;
	};
	auto Combine = [](uint64 A, uint64 B)
	{
		const uint64 Values[] = { A, B };
		return FXxHash64::HashBuffer(Values, sizeof(Values)).Hash;
	};
	auto Point = [](const CSRoad::float3& P) { return FVector3d(P.x, P.y, P.z); };
	// The building tiles: squares of the world from its origin, TileCm wide (CSCityGrid.h; the GPU's are FLotsTileFrame's, the same).
	auto TileOf = [TileCm](const FVector2D& World) { return FIntPoint(FMath::FloorToInt32(World.X / TileCm), FMath::FloorToInt32(World.Y / TileCm)); };
	// The tiles (inclusive) holding every point within Reach of a world box.
	auto TilesOf = [&TileOf](const FBox2D& Box, double Reach)
	{
		const FBox2D Grown = Box.ExpandBy(Reach);
		FIntRect Tiles(TileOf(Grown.Min), TileOf(Grown.Min));
		for (const FVector2D& Corner : { FVector2D(Grown.Max.X, Grown.Min.Y), Grown.Max, FVector2D(Grown.Min.X, Grown.Max.Y) })
		{
			const FIntPoint Tile = TileOf(Corner);
			Tiles.Min = Tiles.Min.ComponentMin(Tile);
			Tiles.Max = Tiles.Max.ComponentMax(Tile);
		}
		return Tiles;
	};

	using EInput = FCSRoadBuildingInputs::EInput;
	using FInput = FCSRoadBuildingInputs::FInput;
	TMap<uint64, int32> Changes;
	TMap<uint64, FInput> Updates;
	TArray<CSCity::FPolygon> Plots;
	TArray<CSCity::ELotsReserved> PlotKinds;
	auto AddInput = [&](FInput Input)
	{
		const uint64 Key = Input.Key;
		Changes.FindOrAdd(Key)++;
		Updates.Add(Key, MoveTemp(Input));
		return Key;
	};
	auto MakeCurve = [&](EInput Kind, uint64 LineId, uint64 Group, const FString& Prefab, bool bZoned, const FVector3d& A, const FVector3d& B, const FVector3d& C, const FVector3d& D)
	{
		Cache.Refreshed++;
		FInput Input;
		Input.Kind = Kind;
		Input.LineId = LineId;
		Input.Group = Group;
		Input.HalfWidth = HalfWidth(Prefab);
		Input.Setback = SetbackOf(Prefab);
		Input.Frontage = FrontageOf(Prefab);
		Input.bZoned = bZoned;
		Input.Curve[0] = A;
		Input.Curve[1] = B;
		Input.Curve[2] = C;
		Input.Curve[3] = D;
		FXxHash64Builder Hash;
		Hash.Update(&Kind, sizeof(Kind));
		Hash.Update(&LineId, sizeof(LineId));
		Hash.Update(&Group, sizeof(Group));
		Hash.Update(*Prefab, Prefab.Len() * sizeof(TCHAR));
		Hash.Update(&Input.HalfWidth, sizeof(Input.HalfWidth));
		Hash.Update(&Input.Setback, sizeof(Input.Setback));
		Hash.Update(&Input.Frontage, sizeof(Input.Frontage));
		Hash.Update(&bZoned, sizeof(bZoned));
		Hash.Update(Input.Curve, sizeof(Input.Curve));
		Input.Key = Hash.Finalize().Hash;
		FBox2D Box(ForceInit);
		for (const FVector3d& Control : Input.Curve) Box += FVector2D(NetworkToWorld.TransformPosition(CSRoadNetworkActor_ToUnreal(Control)));
		Input.Tiles = TilesOf(Box, Kind == EInput::Anchor ? CSCity::AnchorReach(Reaching, Input.HalfWidth, Input.Setback) : CSCity::RoadReach(Reaching, Input.HalfWidth, Input.Setback));
		return Input;
	};
	TMap<FString, bool> Zoning;
	auto Zoned = [&Assets, &Zoning](const FString& Prefab)
	{
		if (const bool* Known = Zoning.Find(Prefab)) return *Known;
		return Zoning.Add(Prefab, CSRoadNetworkActor_Zoned(Assets, Prefab));
	};
	// CityEditGpu wave 12 D2b (CSCityLotsGpu.h, Decoupled; the user's ruling of 2026-12-08: the plots near a road all attach to it): decoupled,
	// every road but a garage's driveway has plots along it whatever its prefab zones (highways and bridges too), and claims its side as such.
	auto MakeRoad = [&](const CSRoad::FRoadSpec& Road)
	{
		return MakeCurve(EInput::Road, 0, Road.Spline, Road.Prefab, !Cache.NoPlots.Contains(Road.Spline) && (bDecoupled || Zoned(Road.Prefab)), Point(Road.Curve.a), Point(Road.Curve.b),
			Point(Road.Curve.c), Point(Road.Curve.d));
	};
	auto RemoveAnchors = [&](uint64 Id)
	{
		TArray<uint64> Gone;
		if (Cache.Anchors.RemoveAndCopyValue(Id, Gone)) for (const uint64 Key : Gone) Changes.FindOrAdd(Key)--;
		Cache.NoPlots.Remove(Id);
	};
	// An anchor's bZoned: its prefab zones. Decoupled (D2b), one that does not still has plots along it, but no air blocks over it (PutAnchor).
	// Projected (CityEditGpu wave 12 D6a-3), no street layer: only the air blocks' anchors, the zoned ones.
	auto AddAnchors = [&](const CSRoad::FSplineRoad& Spline)
	{
		if (!Spline.bPlots) Cache.NoPlots.Add(Spline.Id);
		const bool bZoned = Zoned(Spline.Prefab);
		if (!Spline.bPlots || (!bZoned && (!bDecoupled || bProjected))) return;
		TArray<uint64>& Keys = Cache.Anchors.FindOrAdd(Spline.Id);
		const int32 Count = Spline.Points.Num();
		for (int32 I = 0; I < (Spline.bClosed ? Count : Count - 1); I++)
		{
			const CSRoad::FCSRoadSplineNetwork_Curve Curve = CSRoad::CSRoadSplineNetwork_Segment(Spline, I);
			Keys.Add(AddInput(MakeCurve(EInput::Anchor, Combine(Spline.Id, uint64(I)), Spline.Id, Spline.Prefab, bZoned, Curve.A, Curve.B, Curve.C, Curve.D)));
		}
	};
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_UpdateBuildingInputs);
		if (bRefreshInputs)
		{
			for (const auto& Pair : Cache.Inputs) Changes.Add(Pair.Key, -Pair.Value.References);
			Cache.Anchors.Reset();
			Cache.NoPlots.Reset();
			Cache.Reservations.Reset();
			for (const CSRoad::FSplineRoad& Spline : Splines) AddAnchors(Spline);
			for (const CSRoad::FRoadSpec& Road : Roads) AddInput(MakeRoad(Road));
		}
		else if (!bSameNetwork)
		{
			// Removed indices belong to the network consumed by this cache, never to the new array.
			for (const int32 I : Diff->RemovedRoads) Changes.FindOrAdd(MakeRoad(Cache.Network->Roads[I]).Key)--;
			for (const uint64 Id : Diff->RemovedSplines) RemoveAnchors(Id);
			for (const int32 I : Diff->ChangedSplines)
			{
				RemoveAnchors(Splines[I].Id);
				AddAnchors(Splines[I]);
			}
			for (const int32 I : Diff->AddedRoads) AddInput(MakeRoad(Roads[I]));
		}
		// Reservations can change independently of road conversion (special buildings and city streets).
		// Reconcile this separate, small set without invalidating the road/anchor cache.
		for (const uint64 Key : Cache.Reservations) Changes.FindOrAdd(Key)--;
		Cache.Reservations.Reset();
		auto AddReserved = [&](CSCity::FPolygon Plot, CSCity::ELotsReserved Kind)
		{
			if (Plot.Num() < 3) return;
			Cache.Refreshed++;
			FInput Input;
			Input.Kind = EInput::Reserved;
			Input.ReservedKind = Kind;
			FXxHash64Builder Hash;
			Hash.Update(&Input.Kind, sizeof(Input.Kind));
			Hash.Update(&Kind, sizeof(Kind));
			Hash.Update(Plot.GetData(), Plot.Num() * sizeof(FVector2D));
			Input.Key = Hash.Finalize().Hash;
			Input.Tiles = TilesOf(FBox2D(Plot), CSCity::ReservedReach(Reaching));
			Input.Plot = Plot;
			Cache.Reservations.Add(AddInput(MoveTemp(Input)));
			Plots.Add(MoveTemp(Plot));
			PlotKinds.Add(Kind);
		};
		if (UWorld* World = GetWorld())
		{
			// What the network's plots keep off, gathered by network (NetworkOf): its buildings placed by hand and the ground its streets keep;
			// the field's buildings placed by hand come in on the GPU (FLotsGpu::SetManual). A street and an alley region gather by level for
			// their own layouts, each what it must keep off: a street the plots of the streets before it (ACSCityStreetActor::Relayout), an
			// alley region the ground the streets keep, within its box (ACSCityAlleyRegion::Generate).
			// CityEditGpu wave 8 L8: a building placed by hand only cuts the plots (never in the base, never faced: CSCityLotsGpu.h); a street's
			// reserved plots are in the base as before. CityEditGpu wave 12 D2: decoupled, a street's as a building's placed by hand (the user's
			// answer 9: avoided in the derive only).
			const CSCity::ELotsReserved StreetKind = bDecoupled ? CSCity::ELotsReserved::Building : CSCity::ELotsReserved::Street;
			for (ACSCityBuildingActor* Building : TActorRange<ACSCityBuildingActor>(World)) if (NetworkOf(Building) == this) AddReserved(Building->Reservation(), CSCity::ELotsReserved::Building);
			for (ACSCityStreetActor* Street : TActorRange<ACSCityStreetActor>(World)) if (NetworkOf(Street) == this) for (const CSCity::FPolygon& Kept : Street->Reservations()) AddReserved(Kept, StreetKind);
		}
	}
	// CityEditGpu wave 4 L: the roads and reserved plots that came and went (what the plots on the GPU are cut by), with the boxes round them;
	// C2: the anchors that came and went (what the air blocks hang along).
	TArray<uint64> RoadsGone;
	TArray<uint64> RoadsCame;
	TArray<uint64> AnchorsGone;
	TArray<uint64> AnchorsCame;
	bool bReservedChanged = false;
	TArray<FBox2D> ChangedBoxes;
	auto Changed = [&](const FInput& Input, bool bCame)
	{
		FBox2D Box(ForceInit);
		if (Input.Kind == EInput::Reserved)
		{
			bReservedChanged = true;
			Box = FBox2D(Input.Plot);
		}
		else
		{
			if (Input.Kind == EInput::Anchor) (bCame ? AnchorsCame : AnchorsGone).Add(Input.Key);
			if (Input.Kind != EInput::Road) return;
			(bCame ? RoadsCame : RoadsGone).Add(Input.Key);
			for (const FVector3d& Control : Input.Curve) Box += FVector2D(NetworkToWorld.TransformPosition(CSRoadNetworkActor_ToUnreal(Control)));
			Box = Box.ExpandBy(Input.HalfWidth + Input.Setback);
		}
		ChangedBoxes.Add(Box);
	};
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_IndexBuildingInputs);
		for (const auto& Change : Changes)
		{
			if (Change.Value == 0) continue;
			FInput* Old = Cache.Inputs.Find(Change.Key);
			const int32 Count = (Old ? Old->References : 0) + Change.Value;
			check(Count >= 0);
			if (Old)
			{
				Old->References = Count;
				if (Count > 0) continue;
				Changed(*Old, false);
				for (int32 Y = Old->Tiles.Min.Y; Y <= Old->Tiles.Max.Y; Y++) for (int32 X = Old->Tiles.Min.X; X <= Old->Tiles.Max.X; X++)
				{
					const FIntPoint Tile(X, Y);
					TSet<uint64>& Keys = Cache.ByTile.FindChecked(Tile);
					Keys.Remove(Change.Key);
					if (Keys.Num() == 0) Cache.ByTile.Remove(Tile);
				}
				Cache.Inputs.Remove(Change.Key);
			}
			else if (Count > 0)
			{
				FInput& Input = Cache.Inputs.Add(Change.Key, MoveTemp(Updates.FindChecked(Change.Key)));
				Input.References = Count;
				Changed(Input, true);
				for (int32 Y = Input.Tiles.Min.Y; Y <= Input.Tiles.Max.Y; Y++) for (int32 X = Input.Tiles.Min.X; X <= Input.Tiles.Max.X; X++) Cache.ByTile.FindOrAdd(FIntPoint(X, Y)).Add(Change.Key);
			}
		}
	}
	Cache.Network = Network;

	// CityEditGpu wave 4 L (CSCityLotsGpu.h): the plots on the GPU. A road's line, sampled once and kept with its input.
	auto LineOf = [&NetworkToWorld](FInput& Input) -> const CSCity::FRoadLine& { return CSRoadNetworkActor_LotLine(NetworkToWorld, Input); };
	// How deep a plot can be; how far past what changed the plots it bears on lie (DeriveReach, below); and the frame the GPU puts the plots into
	// tiles by.
	const double Deepest = FMath::Max3(Settings.MinDepth, Settings.MaxDepth, Settings.bFill ? Settings.FillDepth : 0.0);
	CSCity::FLotsTileFrame Frame;
	{
		const FVector Location = NetworkToWorld.GetLocation();
		Frame.Place(FVector2D(FMath::RoundToDouble(Location.X / CSCity::GridPageCm) * CSCity::GridPageCm, FMath::RoundToDouble(Location.Y / CSCity::GridPageCm) * CSCity::GridPageCm), TileCm);
		Frame.Radius = FMath::Max(1, FMath::CeilToInt32((CSCity::LotStrip(Reaching) + Deepest) / TileCm));
	}
	CSCity::FLotsGpuSettings GpuSettings;
	// CityEditGpu wave 12 D2: decoupled, no piece narrower or shallower than the least plot a size paints (the user's answer 8: three of the
	// widest bay at least).
	const double LeastSize = bDecoupled ? SizeFloor : Settings.MinSize;
	GpuSettings.MinWidth = FMath::Max(LeastSize, 400.0);
	GpuSettings.MinDepth = FMath::Max(LeastSize, FMath::Max(200.0, Settings.MinDepth * 0.5));
	GpuSettings.Gap = Settings.Gap;
	GpuSettings.Deepest = Deepest;
	GpuSettings.FrontReach = Deepest + Settings.Setback + 300.0;
	GpuSettings.SlantWidth = Settings.Frontage - Settings.Gap;
	GpuSettings.bPlinth = bPlinth;
	// CityEditGpu wave 9 L8: an interior plot looks a Gap and a setback in front of it (so that a road just in front of it keeps its setback),
	// and its backs cut no steeper than Lots.InteriorSlant (decoupled, CityEditGpu wave 12 D2: never slanted, the user's answer 8).
	GpuSettings.InteriorReach = Settings.Gap + Settings.Setback;
	GpuSettings.InteriorSlant = bDecoupled ? 0.0 : double(FMath::Clamp(Lots.InteriorSlant, 0.0f, 1.5f));
	GpuSettings.Widest = Reaching.Frontage * (Settings.bFill ? 1.5 : 1.0);
	// CityEditGpu wave 12 D6a-3 (CSCityLotsGpu.h, Projected): how far an edge is pushed on to a setback line at most (R: a Gap and the least depth
	// of a piece, the user's answer 1), and the widest an interior plot's diagonal can be: as deep as the interior layer's plots, as wide as one
	// unpainted fills (one and a half frontages: the interior layer always fills) or one a size paints (SizeCap, the least plot's slot at least).
	GpuSettings.ProjectReach = Settings.Gap + GpuSettings.MinDepth;
	GpuSettings.InteriorDiagonal = FMath::Sqrt(FMath::Square(double(FMath::Max(Lots.InteriorDepth, 2.0f)) * 100.0) + FMath::Square(FMath::Max3(1.5 * Settings.Frontage, SizeCapCm,
		SizeFloor + Settings.Gap + 1.0)));
	// How far past what changed the plots it bears on lie: a plot's strip runs that deep and a setback in front of it, its middle half its
	// diagonal off; projected, R further (what a plot looks at for its cuts and pushes reaches R further round it).
	const double DeriveReach = Settings.Setback + Deepest + CSCity::LotStrip(Reaching) + 300.0 + (bProjected ? GpuSettings.ProjectReach : 0.0);
	// The interior plots a street plot's pieces can cut lie this many base tiles round its own: as far as a piece lands from its base tile, then
	// an interior plot's diagonal, a Gap and its reach in front.
	const double InteriorExtent = FMath::Sqrt(FMath::Square(double(FMath::Max(Lots.InteriorDepth, 2.0f)) * 100.0) + FMath::Square(GpuSettings.Widest)) + Settings.Gap + GpuSettings.InteriorReach;
	OnGpu.InteriorRing = Frame.Radius + FMath::Max(1, FMath::CeilToInt32(InteriorExtent / TileCm));
	// The paths and terraces the plots are sited against (on the GPU), the field whose cells the tiles' fingerprints read.
	const CSCity::FLotObstacles Obstacles = CSCity::GroundLotObstacles(GetWorld());
	const ACSCityFieldActor* Field = ACSCityFieldActor::Find(GetWorld());
	const ACSCityFieldActor* Terraced = Field && Field->HasTerraces() ? Field : nullptr;
	const TSharedPtr<CSCity::FTerraceFieldGpu> TerraceCells = Terraced ? Terraced->GpuTerraces() : TSharedPtr<CSCity::FTerraceFieldGpu>();
	const double TerraceStep = Terraced ? double(Terraced->TerraceStep) : 75.0;
	// CityEditGpu wave 8 L8: the building maps the derive takes the plots' storeys from, and the kit's storey (CSCityLotsGpu.h). The CPU never reads
	// the maps: it hands their copy to the GPU.
	const TSharedPtr<CSCity::FBuildingMapsGpu> BuildingMaps = Field ? Field->GpuBuildingMaps() : TSharedPtr<CSCity::FBuildingMapsGpu>();
	// CityLotEdit: the field's manual buildings, which the derives and the air blocks read on the GPU as reserved plots of buildings placed by hand
	// (CSCityLotsGpu.h's SetManual); what changed of them comes as the boxes the field tells (FieldChanged).
	const TSharedPtr<CSCity::FManualLotsGpu> ManualLots = Field ? Field->ManualLotsGpu() : TSharedPtr<CSCity::FManualLotsGpu>();
	const double StoreyHeight = UCSCityFacadeKit::StoreyCm(Kit);
	// The base tiles whose plots are derived again: those within reach of a road or reserved plot that came or went, or of a box the field, a
	// terrace or a path changed in.
	TSet<FIntPoint> DeriveTiles;
	auto MarkDerive = [&DeriveTiles, &TilesOf, DeriveReach](const FBox2D& Box)
	{
		if (!Box.bIsValid) return;
		const FIntRect Tiles = TilesOf(Box, DeriveReach);
		for (int32 Y = Tiles.Min.Y; Y <= Tiles.Max.Y; Y++) for (int32 X = Tiles.Min.X; X <= Tiles.Max.X; X++) DeriveTiles.Add(FIntPoint(X, Y));
	};
	for (const FBox2D& Box : ChangedBoxes) MarkDerive(Box);
	for (const FBox2D& Box : FieldBoxes) MarkDerive(Box);
	// CityLotEdit: where the field's manual buildings came, went or moved (derived again, as a reserved plot that came or went is).
	for (const FBox2D& Box : ManualBoxes) MarkDerive(Box);
	ManualBoxes.Reset();
	// CityEditGpu wave 8 L8: where the building maps may have changed (any of the field's boxes: it does not say which layer), the base is laid
	// out there again (StartRelayout, at the end of this build); a new base reads the maps as they are. With no building maps ever, there is
	// nothing to lay out again. A great many boxes as one round them all.
	if (bFull)
	{
		OnGpu.RelayoutBoxes.Reset();
		OnGpu.bRelayingOut = false;
		OnGpu.bMapsLaid = BuildingMaps.IsValid();
	}
	else if (BuildingMaps || OnGpu.bMapsLaid)
	{
		for (const FBox2D& Box : FieldBoxes) if (Box.bIsValid) OnGpu.RelayoutBoxes.Add(Box);
		if (OnGpu.RelayoutBoxes.Num() > 64)
		{
			FBox2D All(ForceInit);
			for (const FBox2D& One : OnGpu.RelayoutBoxes) All += One;
			OnGpu.RelayoutBoxes = { All };
		}
	}
	FieldBoxes.Reset();
	TArray<CSCity::FRoadLine> Anchors;
	TArray<CSCity::FRoadLine> Lines;
	TArray<CSCity::FPolygon> Reserved;
	// What the derives and scans of this build, and of a base landing after it, are started with (StartLotsWork).
	OnGpu.Issue.Terraces = TerraceCells;
	OnGpu.Issue.TerraceStep = TerraceStep;
	OnGpu.Issue.BuildingMaps = BuildingMaps;
	OnGpu.Issue.StoreyHeight = StoreyHeight;
	OnGpu.Issue.Field = Field ? Field->GpuField() : TSharedPtr<CSCity::FFacadeFieldGpu>();
	OnGpu.Issue.Frame = Frame;
	OnGpu.Issue.GpuSettings = GpuSettings;
	OnGpu.Issue.Widest = Reaching.Frontage * (Settings.bFill ? 1.5 : 1.0);
	// The ground a layout or the derives stand the plots on: the snapshot's terrain (held till the GPU has read it; a copy of the terrain if it is
	// not the snapshot's), else the network's plane; with the kit's plinth or none.
	auto PlaceOn = [&](bool bOnTerrain, bool bWithPlinth)
	{
		CSCity::FLotsLayoutPlace Place;
		Place.NetworkToWorld = NetworkToWorld;
		Place.bPlinth = bWithPlinth;
		if (!bOnTerrain || !Terrain) return Place;
		FString Unused;
		const TSharedPtr<const CSRoad::FSavedNetwork> Snapshot = CSRoadNetworkActor_Network(ResolveNetworkFile(), Assets, true, Unused);
		if (Snapshot && &Snapshot->Terrain == Terrain)
		{
			Place.Terrain = Terrain;
			Place.KeepTerrain = Snapshot;
		}
		else
		{
			const TSharedRef<CSRoad::FSavedTerrain> Copy = MakeShared<CSRoad::FSavedTerrain>(*Terrain);
			Place.Terrain = &Copy.Get();
			Place.KeepTerrain = Copy;
		}
		return Place;
	};
	// CityEditGpu wave 12 D1 (CSCityLotsGpu.h, Seat); decoupled (CityEditGpu wave 12 D2), always.
	const bool bSeat = CSCity::LotsSeatInDerive() || bDecoupled;
	OnGpu.Issue.bSeat = bSeat;
	OnGpu.Issue.DeriveReach = DeriveReach;
	// CityEditGpu wave 12 D6a-3: flipped, the signature lays the base out afresh in this build (its street layer gone or back).
	OnGpu.bProjected = bProjected;
	// CityEditGpu wave 12 D2: decoupled, the ground the derives seat on as it is now (the snapshot's terrain, the kit's plinth), kept while its
	// key is the same (0: not decoupled); another derives every base plot again, nothing laid out.
	uint64 GroundKey = 0;
	if (bDecoupled)
	{
		const bool bTerrain = Terrain != nullptr;
		FXxHash64Builder GroundHash;
		GroundHash.Update(&TerrainSerial, sizeof(TerrainSerial));
		GroundHash.Update(&bTerrain, sizeof(bTerrain));
		GroundHash.Update(&bPlinth, sizeof(bPlinth));
		GroundHash.Update(&Placement, sizeof(Placement));
		GroundKey = GroundHash.Finalize().Hash | 1ull;
	}
	const bool bGroundChanged = OnGpu.GroundKey != GroundKey;
	if (bGroundChanged) OnGpu.SeatGround = bDecoupled ? PlaceOn(true, bPlinth) : CSCity::FLotsLayoutPlace();
	// What lands while this runs is written by it (BuildingTilesRebuilt counts this build's writes, whenever they land).
	bLotsBuilding = true;
	BuildingTilesRebuilt = 0;
	int32 Derived = 0;
	TArray<int32> DeriveLots;
	bool bObstacles = false;
	// The building tiles whose fingerprints the scan looks at: those a derived base tile's pieces can land in (Frame.Radius round it).
	TSet<FIntPoint> Scanned;
	const int32 Radius = Frame.Radius;
	auto ScanAround = [&Scanned, Radius](const FIntPoint& Tile) { for (int32 Y = -Radius; Y <= Radius; Y++) for (int32 X = -Radius; X <= Radius; X++) Scanned.Add(Tile + FIntPoint(X, Y)); };
	auto ScanAll = [&]()
	{
		TArray<FIntPoint> BaseTiles;
		OnGpu.Plots->BaseTiles(BaseTiles);
		for (const FIntPoint& Tile : BaseTiles) ScanAround(Tile);
		for (const TPair<FIntPoint, FCSCityBuildingTile>& Pair : BuildingTiles) Scanned.Add(Pair.Key);
		for (const TPair<FIntPoint, uint64>& Pair : OnGpu.Pending) Scanned.Add(Pair.Key);
		return BaseTiles.Num();
	};
	if (bFull)
	{
		// The base (CSCityLotsGpu.h): every input, in key order, laid out on the GPU (CSCityLotsLayoutGpu.h) with the plots on the terrain, the
		// vacant ones none. When its rows land (LandLots), every plot of it is derived and every tile looked at; nothing before.
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LayOutLotBase);
		TArray<uint64> Keys;
		Cache.Inputs.GetKeys(Keys);
		Keys.Sort();
		Cache.Selected = Keys.Num();
		// The base tiles the anchors reach (their inputs' tiles take their plots' strips in): what the rows are listed by. Each anchor's input key,
		// as the street layer is laid out again from (CityEditGpu wave 9 L8, FLotsGpu::SetStreetTable).
		FIntRect TileRect(MAX_int32, MAX_int32, MIN_int32, MIN_int32);
		TArray<uint64> AnchorKeys;
		for (const uint64 Key : Keys)
		{
			FInput& Input = Cache.Inputs.FindChecked(Key);
			if (Input.Kind == EInput::Reserved)
			{
				// A street's only: the base never changes with a building placed by hand (CityEditGpu wave 8 L8).
				if (Input.ReservedKind == CSCity::ELotsReserved::Street) for (int32 I = 0; I < Input.References; I++) Reserved.Add(Input.Plot);
				continue;
			}
			// CityEditGpu wave 12 D6a-3: projected, no street layer: no anchor laid out (the street table empty, SetStreetTable).
			if (Input.Kind == EInput::Anchor && bProjected) continue;
			const CSCity::FRoadLine& Line = LineOf(Input);
			for (int32 I = 0; I < Input.References; I++) (Input.Kind == EInput::Anchor ? Anchors : Lines).Add(Line);
			if (Input.Kind != EInput::Anchor) continue;
			for (int32 I = 0; I < Input.References; I++) AnchorKeys.Add(Key);
			TileRect.Min = TileRect.Min.ComponentMin(Input.Tiles.Min);
			TileRect.Max = TileRect.Max.ComponentMax(Input.Tiles.Max);
		}
		// CityEditGpu wave 12 D2: decoupled with no anchor, the interior layer's tiles alone (below).
		if (TileRect.Min.X > TileRect.Max.X && !bDecoupled) TileRect = FIntRect(0, 0, 0, 0);
		// The terrain's maps go up with the layout: the snapshot they came from, held till then (PlaceOn). CityEditGpu wave 12 D2: decoupled, the
		// network's plane with no plinth (the derives seat every plot: no street plot is left out by the layout's own 3 m rule).
		const CSCity::FLotsLayoutPlace LayoutPlace = PlaceOn(!bDecoupled, !bDecoupled && bPlinth);
		if (bDecoupled && !BaseArea.bIsValid)
		{
			// The user's answer 1: another network than the level's first lays out a base only over a box of its own (UE_LOG is a block: no else).
			const bool bWarnArea = !bFirstNetwork && !Lots.BaseArea.bIsValid;
			if (bWarnArea) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: not the level's first road network and no Lots.BaseArea set: no plot base laid out over the interiors (CSCity.LotsBaseDecoupled 1)"), *GetName());
			if (!bWarnArea) UE_LOG(LogCSRoadNet, Log, TEXT("%s: no plot base laid out over the interiors (%s)"), *GetName(), Lots.BaseArea.bIsValid ? TEXT("Lots.BaseArea has no area") : TEXT("no road to give a default Lots.BaseArea about yet"));
		}
		// Room for the slots the building maps' sizes can make: none narrower than the least plot a size makes (SizeFloor) and a Gap (and a
		// centimetre, so that a plot of the least size keeps it through a float's rounding), none wider than SizeCap.
		TArray<CSCity::FLotsAnchorPlace> Places;
		const double SlotRoom = SizeFloor + Settings.Gap + 1.0;
		const TSharedRef<CSCity::FLotsLayoutInputs> Layout = CSCity::PackLotsLayout(Anchors, Lines, Reserved, Settings, double(Lots.Vacancy), LayoutPlace, Frame.Origin,
			SlotRoom, SizeCapCm, &Places);
		// CityEditGpu wave 9 L8: room past the anchors laid out for those a reslot gives rows to (half as many again, 2048 at least). CityEditGpu
		// wave 12 D2: decoupled, the street layer always is laid out again once edits settle. CityEditGpu wave 12 D6a-3: projected, never (no
		// street row: the base's rows the interior layer's alone).
		const uint32 PackedAddresses = Layout->NumAddresses;
		if (!bProjected && (Lots.bReslot || bDecoupled)) Layout->NumAddresses = FMath::Min(PackedAddresses + FMath::Max(PackedAddresses / 2u, 2048u), CSCity::LotsMaxAddresses);
		Layout->TileFrame = Frame.GpuFrame();
		Layout->TileOrigin = Frame.GpuOrigin();
		// CityEditGpu wave 11 L (the user's ruling of 2026-12-07): the plots' ids from their slots' middles, as every reslot after keeps them; a
		// size painted leaves a plot no shallower than the least plot (and a centimetre) unless it was drawn so.
		Layout->bCentreIds = true;
		Layout->DepthFloor = float(SizeFloor + 1.0);
		// CityEditGpu wave 9 L8 (CSCityLotsInterior.h): the interior layer, along the direction field over the region round the roads there are
		// now (Lots.InteriorReach; 0: the snapshot's playable area, or the box round the roads), its rows before the street layer's. CityEditGpu
		// wave 12 D2: decoupled, the base proper: over the base's area, whatever Lots.bInterior says (none: no interior layer).
		TSharedPtr<CSCity::FLotsLayoutInputs> Interior;
		if (bDecoupled ? BaseArea.bIsValid : Lots.bInterior)
		{
			const double InteriorDepth = double(FMath::Max(Lots.InteriorDepth, 2.0f)) * 100.0;
			const TSharedRef<const CSCity::ICSCityInteriorField> InteriorField = MakeShared<CSCity::FWaveInteriorField>(double(Lots.FieldAngle),
				double(FMath::Max(Lots.FieldWave, 0.0f)) * 100.0, double(FMath::Max(Lots.FieldWavelength, 1.0f)) * 100.0, 2.0 * (InteriorDepth + Settings.Gap), Settings.Seed);
			CSCity::FInteriorRegion Region;
			if (bDecoupled) Region = CSCity::InteriorRegionOver(FBox2D(BaseArea.Min - Frame.Origin, BaseArea.Max - Frame.Origin));
			else if (Lots.InteriorReach > 0.0f) Region = CSCity::InteriorRegionAround(Lines, Frame.Origin, double(Lots.InteriorReach) * 100.0);
			else
			{
				// The playable area's corners (Unity metres: x the network's x, z against its y), or the roads' points.
				FBox2D Area(ForceInit);
				if (LayoutPlace.Terrain)
				{
					const CSRoad::FSavedTerrain& Saved = *LayoutPlace.Terrain;
					const double X0 = Saved.Playable.Offset.x;
					const double Z0 = Saved.Playable.Offset.y;
					const double X1 = X0 + Saved.Playable.Size.x;
					const double Z1 = Z0 + Saved.Playable.Size.y;
					for (const FVector2D& Corner : { FVector2D(X0, Z0), FVector2D(X1, Z0), FVector2D(X1, Z1), FVector2D(X0, Z1) }) Area += FVector2D(NetworkToWorld.TransformPosition(FVector(Corner.X * 100.0, -Corner.Y * 100.0, 0.0))) - Frame.Origin;
				}
				else for (const CSCity::FRoadLine& Line : Lines) for (const FVector& LinePoint : Line.Points) Area += FVector2D(LinePoint) - Frame.Origin;
				Region = CSCity::InteriorRegionOver(Area);
			}
			// CityEditGpu wave 12 D3: or the facing layer's (CSCityLotsGpu.h, Facing), along the facing map over the same region.
			if (bFacing) Interior = CSCity::PackFacingInteriorLayout(double(Lots.FieldAngle), Region, Settings, InteriorDepth, double(Lots.Vacancy), LayoutPlace, Frame.Origin, SlotRoom, SizeCapCm,
				bPaintedOnly);
			else Interior = CSCity::PackInteriorLayout(InteriorField, Region, Settings, InteriorDepth, double(Lots.Vacancy), LayoutPlace, Frame.Origin, SlotRoom, SizeCapCm);
			Interior->TileFrame = Layout->TileFrame;
			Interior->TileOrigin = Layout->TileOrigin;
			Interior->bCentreIds = Layout->bCentreIds;
			Interior->DepthFloor = Layout->DepthFloor;
			const FBox2D Bounds = Region.Bounds();
			if (Interior->NumAddresses > 0 && Bounds.bIsValid)
			{
				const FIntRect Tiles = TilesOf(FBox2D(Bounds.Min + Frame.Origin, Bounds.Max + Frame.Origin), 0.0);
				TileRect.Min = TileRect.Min.ComponentMin(Tiles.Min);
				TileRect.Max = TileRect.Max.ComponentMax(Tiles.Max);
			}
		}
		if (TileRect.Min.X > TileRect.Max.X) TileRect = FIntRect(0, 0, 0, 0);
		// CityEditGpu P8: what was held for the road map is of the base before (its rows that base's): it goes. The new one's plots are all
		// derived, its tiles looked at, once its layout lands (StartBaseDerive).
		OnGpu.DropHeld();
		// A new one on the GPU: the road map it reads, every road's box noted and every reserved plot put, then the layout and its base pass
		// (each plot's columns kept).
		OnGpu.Plots = MakeShared<CSCity::FLotsGpu>(Frame, GpuSettings);
		OnGpu.Plots->SetRoadSource(MoveTemp(RoadSource));
		for (const uint64 Key : Keys)
		{
			FInput& Input = Cache.Inputs.FindChecked(Key);
			if (Input.Kind != EInput::Road) continue;
			OnGpu.Plots->NoteRoad(Key, LineOf(Input).Points);
		}
		OnGpu.Plots->SetReserved(Plots, PlotKinds);
		OnGpu.Plots->SetManual(ManualLots);
		const TSharedRef<FLotsGpuState::FJoin> Laid = MakeShared<FLotsGpuState::FJoin>();
		Laid->Plots = OnGpu.Plots;
		Laid->bLayout = true;
		Laid->bDirty = true;
		OnGpu.Joins.Add(Laid);
		const TWeakObjectPtr<ACSRoadNetworkActor> Self(this);
		const uint32 StateId = OnGpu.Id;
		// CityEditGpu P8 step 2: the base reads the road map: it starts once the map has this build's roads (RoadMapReadyForLots).
		const bool bHoldLayOut = bLotsAwaitRoadMap;
		TFunction<void()> StartLayOut;
		OnGpu.Plots->LayOut(Layout, Interior, TileRect, BuildingMaps, [Self, StateId, Laid](CSCity::FLotsLaidOut&& Result)
		{
			Laid->LaidOut = MoveTemp(Result);
			Laid->bPieces = true;
			if (ACSRoadNetworkActor* This = Self.Get()) This->LandLots(StateId);
		}, bHoldLayOut ? &StartLayOut : nullptr);
		if (bHoldLayOut)
		{
			OnGpu.Held.StartLayOut = MoveTemp(StartLayOut);
			OnGpu.Held.LayOutJoin = Laid;
		}
		OnGpu.Plots->SetStreetTable(AnchorKeys, Anchors, Places, PackedAddresses, Settings, double(Lots.Vacancy), LayoutPlace, SlotRoom, SizeCapCm);
		OnGpu.ReslotCame.Reset();
		OnGpu.ReslotGone.Reset();
		OnGpu.bLayingOut = true;
		OnGpu.Current.Reset();
		OnGpu.Current.SetNum(OnGpu.Plots->NumRows());
		OnGpu.ByTile.Reset();
		OnGpu.bBase = true;
		OnGpu.bBaseLanded = false;
		OnGpu.BaseKey = Signature;
		OnGpu.BaseLayouts++;
		OnGpu.Relayouts = 0;
		OnGpu.RelaidRows = 0;
		OnGpu.LayoutDropped = 0;
		State.bValid = false;
		State.Signature = Signature;
	}
	else
	{
		// What came and went of the roads (their boxes) and the reserved plots, put on the GPU; the base plots within reach of it, derived again.
		// CityEditGpu P8 step 2: the road map and the prefabs' table this build's work reads its roads from.
		OnGpu.Plots->SetRoadSource(MoveTemp(RoadSource));
		for (const uint64 Key : RoadsGone) OnGpu.Plots->RemoveRoad(Key);
		for (const uint64 Key : RoadsCame)
		{
			FInput* Input = Cache.Inputs.Find(Key);
			if (!Input) continue;
			OnGpu.Plots->NoteRoad(Key, LineOf(*Input).Points);
		}
		if (bReservedChanged) OnGpu.Plots->SetReserved(Plots, PlotKinds);
		OnGpu.Plots->SetManual(ManualLots);
		Cache.Selected = RoadsGone.Num() + RoadsCame.Num() + (bReservedChanged ? Plots.Num() : 0);
		// CityEditGpu wave 9 L8: what the street layer is laid out again from at its next reslot: the anchors that came and went since (one that
		// went and came back, or came and went, none). Without reslots, the anchors stay the base's. CityEditGpu wave 12 D2: decoupled, always.
		// CityEditGpu wave 12 D6a-3: projected, never (no street layer: the anchors there are, the air blocks').
		if (!bProjected && (Lots.bReslot || bDecoupled))
		{
			for (const uint64 Key : AnchorsGone) if (OnGpu.ReslotCame.Remove(Key) == 0) OnGpu.ReslotGone.Add(Key);
			for (const uint64 Key : AnchorsCame) if (OnGpu.ReslotGone.Remove(Key) == 0) OnGpu.ReslotCame.Add(Key);
		}
		bObstacles = RoadsGone.Num() + RoadsCame.Num() > 0 || bReservedChanged;
		// CityEditGpu wave 8 L8: the base's rows not back yet: what changed goes up with the derive of every plot that starts when they land.
		if (OnGpu.bLayingOut) bObstacles = false;
		// A storey of another size, or the seat switched (CityEditGpu wave 12 D1), or the ground the derives seat on changed (decoupled, CityEditGpu
		// wave 12 D2): every plot's height is another, every base plot derived again.
		else if (OnGpu.StoreyHeight != StoreyHeight || OnGpu.bSeated != bSeat || bGroundChanged)
		{
			DeriveLots = OnGpu.Plots->BaseLots();
			Derived = ScanAll();
		}
		else
		{
			TArray<FIntPoint> Tiles = DeriveTiles.Array();
			Tiles.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
			for (const FIntPoint& Tile : Tiles)
			{
				const int32 Before = DeriveLots.Num();
				OnGpu.Plots->BaseLotsIn(Tile, DeriveLots);
				if (DeriveLots.Num() == Before) continue;
				Derived++;
				ScanAround(Tile);
			}
			// CityEditGpu wave 9 L8: and the interior layer's rows round them (the street plots' pieces derived again cut them as they now stand;
			// projected, CityEditGpu wave 12 D6a-3, those whose stage 2 reads their records: DeriveRing).
			TSet<int32> Ring;
			TSet<FIntPoint> RingTiles;
			CSRoadNetworkActor_InteriorRing(*OnGpu.Plots, DeriveTiles, DeriveTiles, OnGpu.DeriveRing(), Ring, RingTiles);
			DeriveLots.Append(Ring.Array());
			for (const FIntPoint& Tile : RingTiles) ScanAround(Tile);
		}
		// The writes' seed changed (a kit, a style kit, a mesh): every tile's fingerprint is looked at again.
		if (OnGpu.WriteSeed != WriteSeed && !OnGpu.bLayingOut) ScanAll();
	}
	OnGpu.Plots->SetPaths(Obstacles.Paths);
	// CityEditGpu wave 12 D2 (CSCityLotsGpu.h, Decoupled): the ground the derives from now on seat on, and the street rows they hide: those of
	// the anchors gone since the street layer was last laid out (a road dragged off: the base under them shows once it has left them).
	// CityEditGpu wave 12 D6a-3: projected, none hidden (no street row; a base laid out afresh hides none); the derives project as this build has it.
	OnGpu.Plots->SetDecoupled(bDecoupled, OnGpu.SeatGround, bProjected, bPaintedOnly);
	if (bDecoupled && !bProjected) OnGpu.Plots->SetHidden(OnGpu.ReslotGone.Array());
	// CityEditGpu C2 (CSCityAirLotsGpu.h): with air blocks, the anchors on the GPU, each by its input key: a table of its own with a new base or
	// frame (every anchor put), else what came and went. Only the zoned roads' (CityEditGpu wave 12 D2b: decoupled, the others' anchors are
	// for the street layer alone).
	if (!bAir) OnGpu.AirTable.Reset();
	else
	{
		auto PutAnchor = [&](uint64 Key)
		{
			const FInput* Input = Cache.Inputs.Find(Key);
			if (!Input || Input->Kind != EInput::Anchor || !Input->bZoned) return;
			CSCity::FAirAnchorCurve Anchor;
			Anchor.Id = Input->LineId;
			Anchor.Group = Input->Group;
			for (int32 I = 0; I < 4; I++) Anchor.Curve[I] = NetworkToWorld.TransformPosition(CSRoadNetworkActor_ToUnreal(Input->Curve[I]));
			Anchor.Steps = CSRoadNetworkActor_SampleSteps(Input->Curve);
			Anchor.HalfWidth = Input->HalfWidth;
			Anchor.Setback = Input->Setback;
			OnGpu.AirTable->Put(Key, Anchor);
		};
		if (!OnGpu.AirTable || bFull || OnGpu.AirTable->GetOrigin() != Frame.Origin)
		{
			OnGpu.AirTable = MakeUnique<CSCity::FAirAnchorTable>(Frame.Origin);
			TArray<uint64> Keys;
			Cache.Inputs.GetKeys(Keys);
			Keys.Sort();
			for (const uint64 Key : Keys) PutAnchor(Key);
		}
		else
		{
			for (const uint64 Key : AnchorsGone) OnGpu.AirTable->Remove(Key);
			for (const uint64 Key : AnchorsCame) PutAnchor(Key);
		}
	}
	// What the writes take when the plots land: the latest build's.
	OnGpu.WriteSeed = WriteSeed;
	OnGpu.StoreyHeight = StoreyHeight;
	OnGpu.bSeated = bSeat;
	OnGpu.GroundKey = GroundKey;
	OnGpu.KitBanks = KitBanks;
	OnGpu.bAir = bAir;
	OnGpu.AirSettings = AirSettings;
	OnGpu.NetworkToWorld = NetworkToWorld;
	OnGpu.TileCm = TileCm;
	OnGpu.Reserved = Plots;
	// The derive and the scan, each landing on LandLots, which takes them in the order they were started (a new base's: when its rows land).
	// CityEditGpu wave 8 L8: the base laid out again where the building maps changed goes first (the derive then reads the rows it rewrote);
	// the rows it changes are derived again when it lands.
	if (!bFull) StartRelayout();
	if (bFull || OnGpu.bLayingOut) OnGpu.LastDerived = 0;
	else StartLotsWork(MoveTemp(DeriveLots), false, MoveTemp(Scanned), bObstacles);

	BuildingTilesLaidOut = Derived;

	// What landings before left pending, written now from the plots as they came back (a batch at most); then the ground, which goes by what
	// stands: once no building tile is left to write and no plots are on their way.
	WritePendingBuildingTiles();
	bLotsBuilding = false;
	GroundTilesRebuilt = 0;
	if (!bBuildGround) ClearGroundTiles();
	else WriteGroundAfterLots();
	// CityEditGpu P8: what waits for the road map, and the prefabs the plots read its roads with.
	FString MapNote;
	if (bLotsAwaitRoadMap) MapNote += FString::Printf(TEXT("; waiting for the road map: %d rows, %d tiles%s held"), OnGpu.Held.Rows.Num(), OnGpu.Held.Scanned.Num(), OnGpu.Held.StartLayOut ? TEXT(" and the layout") : TEXT(""));
	MapNote += FString::Printf(TEXT("; roads from the road map (%d prefabs)"), OnGpu.Clearance.Num());
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: %d batch buildings in %d tiles around %d reserved plots; %d base plots%s, %d of them in %d tiles derived again on the GPU (%d roads came, %d went), %d tiles written, %d pending, %d derives on their way; %.2f ms; %d inputs refreshed%s%s"),
		*GetName(), NumBuildings, BuildingTiles.Num(), Plots.Num(), OnGpu.Plots ? OnGpu.Plots->NumBaseLots() : 0, bFull ? TEXT(" (laid out afresh on the GPU, on its way)") : TEXT(""), OnGpu.LastDerived, Derived, RoadsCame.Num(), RoadsGone.Num(),
		BuildingTilesRebuilt, PendingBuildingTiles, OnGpu.Joins.Num(), (FPlatformTime::Seconds() - StartTime) * 1000.0, Cache.Refreshed, bRefreshInputs ? TEXT(" (full input refresh)") : TEXT(" (delta)"), *MapNote);
}

void ACSRoadNetworkActor::LandLots(uint32 StateId)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LandLots);
	if (!LotsGpu || LotsGpu->Id != StateId || !LotState) return;
	FLotsGpuState& OnGpu = *LotsGpu;
	bool bAny = false;
	bool bStartBase = false;
	bool bRelisted = false;
	bool bRelist = false;
	// CityEditGpu wave 8 L8: the rows a relayout changed, derived again; the tiles round where they were and are, looked at; those of the street
	// layer's (CityEditGpu wave 9 L8: the interior rows round them are derived again after them; projected, CityEditGpu wave 12 D6a-3, those of
	// every row it changed, whose records the rows round them read: FLotsGpuState::DeriveRing).
	TArray<int32> Relaid;
	TSet<FIntPoint> RelaidScanned;
	TSet<FIntPoint> RelaidStreet;
	// In the order they were started, each once both its halves are back.
	while (OnGpu.Joins.Num() > 0 && OnGpu.Joins[0]->bPieces && OnGpu.Joins[0]->bDirty)
	{
		const TSharedRef<FLotsGpuState::FJoin> Join = OnGpu.Joins[0];
		OnGpu.Joins.RemoveAt(0);
		bAny = true;
		// A new base's rows (CityEditGpu wave 8 L8, CSCityLotsGpu.h): listed by tile, then every plot of it derived and every tile looked at. Part of
		// it laid out again (the building maps): the rows that changed moved between base tiles, then derived again (a list that ran out of room:
		// every row read back, Relist, and every row derived).
		if (Join->bLayout)
		{
			if (!OnGpu.Plots || Join->Plots != OnGpu.Plots) continue;
			const CSCity::FLotsLaidOut& Laid = Join->LaidOut;
			const CSCity::FLotsLayoutStats& Stats = Laid.Stats;
			OnGpu.LayoutDropped += int32(Stats.Dropped());
			if (Stats.Dropped() > 0)
			{
				UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %u left out at the layout's limits (road segments %u, front stretches %u (the most a candidate listed %u), reserved plots %u, rivals %u, grid %u, cells %u, packing %u; CSCityLotsLayoutGpu.h)"),
					*GetName(), Stats.Dropped(), Stats.Get(CSCity::ELotsLayoutStat::Segments), Stats.Get(CSCity::ELotsLayoutStat::Taken), Stats.Get(CSCity::ELotsLayoutStat::MostTaken),
					Stats.Get(CSCity::ELotsLayoutStat::Kept), Stats.Get(CSCity::ELotsLayoutStat::Before), Stats.Get(CSCity::ELotsLayoutStat::Grid), Stats.Get(CSCity::ELotsLayoutStat::Cells),
					Stats.Get(CSCity::ELotsLayoutStat::Cut));
			}
			// CityEditGpu wave 12 D7: the most front stretches a candidate listed (of 1024, CSCityLotsLayoutGpu.h's limits), to check a city's roads by;
			// a layout afresh logged, a relayout's verbose.
			if (!Laid.bPartial) UE_LOG(LogCSRoadNet, Log, TEXT("%s: the base laid out, %u plots; the most front stretches a candidate listed %u of 1024"), *GetName(), Stats.Get(CSCity::ELotsLayoutStat::Plots), Stats.Get(CSCity::ELotsLayoutStat::MostTaken));
			if (Laid.bPartial) UE_LOG(LogCSRoadNet, Verbose, TEXT("%s: the base laid out again, %u rows changed; the most front stretches a candidate listed %u of 1024"), *GetName(), Stats.Get(CSCity::ELotsLayoutStat::Changed), Stats.Get(CSCity::ELotsLayoutStat::MostTaken));
			if (Laid.bPartial)
			{
				OnGpu.bRelayingOut = false;
				if (Laid.bOverflow || !Laid.bRead)
				{
					UE_LOG(LogCSRoadNet, Warning, TEXT("%s: the building maps changed %u plots' rows, more than the list had room for (or it was not read back): every row read back"), *GetName(),
						Stats.Get(CSCity::ELotsLayoutStat::Changed));
					bRelist = true;
					continue;
				}
				const int32 Radius = OnGpu.Plots->GetFrame().Radius;
				auto Around = [&RelaidScanned, Radius](const FIntPoint& Tile) { for (int32 Y = -Radius; Y <= Radius; Y++) for (int32 X = -Radius; X <= Radius; X++) RelaidScanned.Add(Tile + FIntPoint(X, Y)); };
				const int32 Interior = OnGpu.Plots->NumInteriorRows();
				const bool bRoundEvery = OnGpu.bProjected;
				auto Changed = [&](int32 Row)
				{
					FIntPoint Was;
					if (OnGpu.Plots->BaseTileOf(Row, Was))
					{
						Around(Was);
						if (Row >= Interior || bRoundEvery) RelaidStreet.Add(Was);
					}
					Relaid.Add(Row);
				};
				for (const int32 Row : Laid.Gone) Changed(Row);
				for (const TPair<int32, FIntPoint>& Row : Laid.Rows)
				{
					Changed(Row.Key);
					Around(Row.Value);
					if (Row.Key >= Interior || bRoundEvery) RelaidStreet.Add(Row.Value);
				}
				if (OnGpu.Plots->LandLayout(Laid))
				{
					OnGpu.Relayouts++;
					OnGpu.RelaidRows += Laid.Rows.Num() + Laid.Gone.Num();
				}
				continue;
			}
			// A new base's rows, or every row of this one read back.
			bRelisted |= Join->bRelist;
			OnGpu.Plots->LandLayout(Laid);
			OnGpu.bLayingOut = false;
			OnGpu.bRelayingOut = false;
			bStartBase = true;
			continue;
		}
		// Of the base as it is now: what came back replaces what was held of those base plots, a piece in the tile the GPU says.
		const bool bCurrent = Join->Plots == OnGpu.Plots && Join->Pieces.BaseSerial == (OnGpu.Plots ? OnGpu.Plots->BaseSerial() : 0u);
		if (bCurrent && Join->Pieces.bRead)
		{
			const CSCity::FLotsDerived& Came = Join->Pieces;
			for (int32 I = 0; I < Came.Lots.Num() && I < Came.Pieces.Num(); I++)
			{
				const int32 Lot = Came.Lots[I];
				if (!OnGpu.Current.IsValidIndex(Lot)) continue;
				for (const CSCity::FLotPiece& Was : OnGpu.Current[Lot])
				{
					TArray<int32>* There = OnGpu.ByTile.Find(Was.Tile);
					if (!There) continue;
					There->Remove(Lot);
					if (There->Num() == 0) OnGpu.ByTile.Remove(Was.Tile);
				}
				OnGpu.Current[Lot] = Came.Pieces[I];
				for (const CSCity::FLotPiece& Now : OnGpu.Current[Lot]) OnGpu.ByTile.FindOrAdd(Now.Tile).AddUnique(Lot);
			}
			OnGpu.Overflows += Came.Overflows;
			if (Came.Overflows > 0) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %d plots have more than %d roads and reserved plots round them: kept as the base has them, uncut"), *GetName(), Came.Overflows, CSCity::LotsMaxObstacles);
		}
		if (bCurrent && Join->bBase)
		{
			OnGpu.bBaseLanded = true;
			LotState->bValid = true;
			LotState->bProjected = OnGpu.bProjected;
		}
		// The tiles the GPU found changed (all it looked at when its list could not be read), each with the air blocks the scan laid out for it
		// (CityEditGpu C2; their list not read: written with those it had). A scan of a table reset since (a tile size gone) names tiles of no size
		// there is now: nothing.
		const CSCity::FGpuDirtyResult& Dirty = Join->Dirty;
		if (Dirty.Generation != OnGpu.Table.Generation()) continue;
		if (Dirty.bRead) for (const CSCity::FGpuDirtyEntry& Entry : Dirty.Dirty) if (Dirty.Candidates.IsValidIndex(Entry.Candidate)) OnGpu.Pending.Add(Dirty.Candidates[Entry.Candidate].Key, Entry.Fingerprints[0] ^ (Entry.Fingerprints[1] * 0x9E3779B97F4A7C15ull));
		if (!Dirty.bRead) for (const CSCity::FGpuDirtyCandidate& Candidate : Dirty.Candidates) if (!OnGpu.Pending.Contains(Candidate.Key)) OnGpu.Pending.Add(Candidate.Key, 0);
		if (!Join->bAir || !Dirty.bRead || !Dirty.bExtraRead || !Join->Plots) continue;
		TArray<TArray<CSCity::FAirLot>> ByCandidate;
		ByCandidate.SetNum(Dirty.Candidates.Num());
		CSCity::FAirLotsStats Stats;
		CSCity::ReadAirLots(Dirty.Extra.GetData(), uint32(Dirty.Extra.Num()), Join->Plots->GetFrame().Origin, [&ByCandidate](int32 Candidate, CSCity::FAirLot&& Air)
		{
			if (ByCandidate.IsValidIndex(Candidate)) ByCandidate[Candidate].Add(MoveTemp(Air));
		}, Stats);
		for (const CSCity::FGpuDirtyEntry& Entry : Dirty.Dirty)
		{
			if (!ByCandidate.IsValidIndex(Entry.Candidate)) continue;
			TArray<CSCity::FAirLot>& Air = ByCandidate[Entry.Candidate];
			Air.Sort([](const CSCity::FAirLot& A, const CSCity::FAirLot& B) { return A.Id < B.Id; });
			OnGpu.PendingAir.Add(Dirty.Candidates[Entry.Candidate].Key, MoveTemp(Air));
		}
		OnGpu.AirListed = Stats.Listed;
		if (Stats.OverCapacity + Stats.OverList + Stats.GridOver[0] + Stats.GridOver[1] + Stats.GridOver[2] > 0)
		{
			UE_LOG(LogCSRoadNet, Warning, TEXT("%s: air blocks past their buffers: %u past the blocks', %u past the list's, grid items left out %u / %u / %u (some blocks may be missing or overlap)"), *GetName(),
				Stats.OverCapacity, Stats.OverList, Stats.GridOver[0], Stats.GridOver[1], Stats.GridOver[2]);
		}
	}
	// A new base whose rows came: every plot of it derived, every tile looked at (CityEditGpu wave 8 L8); every row read back again: every row
	// derived (those left with no plot lose their pieces). The rows a relayout changed: derived again, the tiles round them looked at. Then what
	// the building maps changed meanwhile laid out again, or every row read back after a relayout whose list ran out of room.
	if (bStartBase) StartBaseDerive(bRelisted || Relaid.Num() > 0);
	else if (Relaid.Num() > 0 && OnGpu.Plots)
	{
		// CityEditGpu wave 9 L8: with the interior layer, its rows round the street rows that changed derived again after them, the tiles round
		// them looked at (projected, CityEditGpu wave 12 D6a-3: round every row that changed, as far as DeriveRing).
		if (OnGpu.Plots->NumInteriorRows() > 0)
		{
			TSet<int32> Rows;
			Rows.Append(Relaid);
			TSet<FIntPoint> RingTiles;
			CSRoadNetworkActor_InteriorRing(*OnGpu.Plots, RelaidStreet, TSet<FIntPoint>(), OnGpu.DeriveRing(), Rows, RingTiles);
			const int32 Radius = OnGpu.Plots->GetFrame().Radius;
			for (const FIntPoint& Tile : RingTiles) for (int32 Y = -Radius; Y <= Radius; Y++) for (int32 X = -Radius; X <= Radius; X++) RelaidScanned.Add(Tile + FIntPoint(X, Y));
			Relaid = Rows.Array();
		}
		StartLotsWork(MoveTemp(Relaid), false, MoveTemp(RelaidScanned), false);
	}
	if (bRelist && OnGpu.Plots)
	{
		const TSharedRef<FLotsGpuState::FJoin> Listed = MakeShared<FLotsGpuState::FJoin>();
		Listed->Plots = OnGpu.Plots;
		Listed->bLayout = true;
		Listed->bRelist = true;
		Listed->bDirty = true;
		OnGpu.Joins.Add(Listed);
		OnGpu.bRelayingOut = true;
		const TWeakObjectPtr<ACSRoadNetworkActor> Self(this);
		OnGpu.Plots->Relist([Self, StateId, Listed](CSCity::FLotsLaidOut&& Result)
		{
			Listed->LaidOut = MoveTemp(Result);
			Listed->bPieces = true;
			if (ACSRoadNetworkActor* This = Self.Get()) This->LandLots(StateId);
		});
	}
	else StartRelayout();
	if (!bAny) return;
	WritePendingBuildingTiles();
#if WITH_EDITOR
	// CityEditGpu wave 8 H8: the plot hints written again from the plots as they now stand on the GPU (a render command); a whole layout's
	// first landing fits them to it (CSCityLotHints.h).
	UpdateLotHints(CurrentLotsGpu());
#endif
	// Landed between builds: the stats as a build's end leaves them, a build asked for what is left, else the ground.
	if (bLotsBuilding) return;
	PendingTiles = (TileState ? TileState->NumPending() : 0) + PendingBuildingTiles;
	if (bBuildGround) WriteGroundAfterLots();
	PendingTiles = (TileState ? TileState->NumPending() : 0) + PendingBuildingTiles;
	if (PendingBuildingTiles > 0 && !IsUpdatePending())
	{
		bPendingOnly = true;
		RequestUpdate();
	}
	ReleaseOldTiles();
}

void ACSRoadNetworkActor::StartLotsWork(TArray<int32>&& Rows, bool bBase, TSet<FIntPoint>&& Scanned, bool bObstacles)
{
	if (!LotsGpu || !LotsGpu->Plots) return;
	FLotsGpuState& OnGpu = *LotsGpu;
	const FLotsGpuState::FIssue& Issue = OnGpu.Issue;
	OnGpu.LastDerived = Rows.Num();
	if (Rows.Num() == 0 && !bObstacles && Scanned.Num() == 0) return;
	// CityEditGpu P8: while the plots wait for the road map, held, merged with whatever else comes meanwhile, and started
	// as one once the map is written (RoadMapReadyForLots).
	if (bLotsAwaitRoadMap)
	{
		FLotsGpuState::FHeld& Held = OnGpu.Held;
		Held.Rows.Append(Rows);
		Held.Scanned.Append(Scanned);
		Held.bBase |= bBase;
		Held.bObstacles |= bObstacles;
		Held.bWork = true;
		return;
	}
	// CityEditGpu wave 12 D1 (CSCityLotsGpu.h, Seat): seated, a plot stands on the roads it faces, so the base plots round where the road map
	// changed since the last derive started (its change log's boxes, as far round as a build's own changes reach) are derived again too, the
	// interior rows round them with them, the tiles round them looked at: a junction's surface reshaped with no road's key changed. Every one
	// where the map cannot say. A derive of every plot only takes the map's serial.
	if (Issue.bSeat && RoadMap)
	{
		const CSRoad::FRoadMapChanges Changes = RoadMap->ChangesSince(OnGpu.SeatSeen);
		OnGpu.SeatSeen = Changes.Serial;
		if (!bBase && (Changes.bAll || Changes.Boxes.Num() > 0))
		{
			const int32 Radius = Issue.Frame.Radius;
			auto Around = [&Scanned, Radius](const FIntPoint& Tile) { for (int32 Y = -Radius; Y <= Radius; Y++) for (int32 X = -Radius; X <= Radius; X++) Scanned.Add(Tile + FIntPoint(X, Y)); };
			TArray<FIntPoint> BaseTiles;
			OnGpu.Plots->BaseTiles(BaseTiles);
			TSet<int32> Seated;
			Seated.Append(Rows);
			if (Changes.bAll)
			{
				Seated.Append(OnGpu.Plots->BaseLots());
				for (const FIntPoint& Tile : BaseTiles) Around(Tile);
				for (const TPair<FIntPoint, FCSCityBuildingTile>& Pair : BuildingTiles) Scanned.Add(Pair.Key);
				for (const TPair<FIntPoint, uint64>& Pair : OnGpu.Pending) Scanned.Add(Pair.Key);
			}
			else
			{
				// The base tiles within reach of a box, by whichever is fewer to go through: the box's tiles or the base's.
				const TSet<FIntPoint> Listed(BaseTiles);
				TSet<FIntPoint> Tiles;
				for (const FBox2D& Box : Changes.Boxes)
				{
					if (!Box.bIsValid) continue;
					const FBox2D Grown = Box.ExpandBy(Issue.DeriveReach);
					const FIntPoint Min = Issue.Frame.TileOf(Grown.Min);
					const FIntPoint Max = Issue.Frame.TileOf(Grown.Max);
					const int64 Area = int64(Max.X - Min.X + 1) * int64(Max.Y - Min.Y + 1);
					if (Area > int64(Listed.Num()))
					{
						for (const FIntPoint& Tile : Listed) if (Tile.X >= Min.X && Tile.X <= Max.X && Tile.Y >= Min.Y && Tile.Y <= Max.Y) Tiles.Add(Tile);
						continue;
					}
					for (int32 Y = Min.Y; Y <= Max.Y; Y++) for (int32 X = Min.X; X <= Max.X; X++) if (Listed.Contains(FIntPoint(X, Y))) Tiles.Add(FIntPoint(X, Y));
				}
				TArray<int32> Here;
				for (const FIntPoint& Tile : Tiles)
				{
					Here.Reset();
					OnGpu.Plots->BaseLotsIn(Tile, Here);
					Seated.Append(Here);
					Around(Tile);
				}
				TSet<int32> Ring;
				TSet<FIntPoint> RingTiles;
				CSRoadNetworkActor_InteriorRing(*OnGpu.Plots, Tiles, Tiles, OnGpu.DeriveRing(), Ring, RingTiles);
				Seated.Append(Ring);
				for (const FIntPoint& Tile : RingTiles) Around(Tile);
			}
			Rows = Seated.Array();
			OnGpu.LastDerived = Rows.Num();
		}
	}
	OnGpu.Starts++;
	OnGpu.StartSerial = RoadMap ? RoadMap->GetSerial() : 0;
	const TSharedRef<FLotsGpuState::FJoin> Join = MakeShared<FLotsGpuState::FJoin>();
	Join->Plots = OnGpu.Plots;
	Join->bBase = bBase;
	OnGpu.Joins.Add(Join);
	const TWeakObjectPtr<ACSRoadNetworkActor> Self(this);
	const uint32 StateId = OnGpu.Id;
	// The base pass ran with the layout (CSCityLotsGpu.h): every derive is of the plots as they are now.
	OnGpu.Plots->Derive(MoveTemp(Rows), false, Issue.Terraces, Issue.TerraceStep, Issue.BuildingMaps, Issue.StoreyHeight, Issue.bSeat, [Self, StateId, Join](CSCity::FLotsDerived&& Result)
	{
		Join->Pieces = MoveTemp(Result);
		Join->bPieces = true;
		if (ACSRoadNetworkActor* This = Self.Get()) This->LandLots(StateId);
	});
	TArray<FIntPoint> Keys = Scanned.Array();
	Keys.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	CSCity::FGpuDirtyScanDesc Desc;
	Desc.Candidates.Reserve(Keys.Num());
	for (const FIntPoint& Key : Keys)
	{
		bool bFresh = false;
		const int32 Slot = OnGpu.Table.Acquire(Key, bFresh);
		Desc.Candidates.Add({ Key, Slot, bFresh });
	}
	Desc.LaneMask = (1u << uint32(CSCity::LotsLanes)) - 1u;
	const CSCity::FLotsPrintInputs In = OnGpu.Plots->PrintInputs(Issue.Field, OnGpu.WriteSeed, OnGpu.WriteSeed ^ 0x9E3779B97F4A7C15ull);
	// CityEditGpu C2: the air blocks of the tiles scanned, laid out in the scan before their fingerprints: the anchors reaching them (their
	// inputs' tiles), each once, in key order; what is in the way the plots as derived and the reserved plots as the plots keep from them.
	TSharedPtr<CSCity::FAirLotsPlan> AirPlan;
	if (OnGpu.bAir && OnGpu.AirTable && Keys.Num() > 0)
	{
		AirPlan = MakeShared<CSCity::FAirLotsPlan>();
		AirPlan->Settings = OnGpu.AirSettings;
		AirPlan->SetTileFrame(Issue.Frame);
		AirPlan->Anchors = OnGpu.AirTable->GetData();
		AirPlan->Writes = OnGpu.AirTable->TakeWrites();
		TSet<uint64> Reaching;
		if (BuildingInputs) for (const FIntPoint& Key : Keys) if (const TSet<uint64>* There = BuildingInputs->ByTile.Find(Key)) for (const uint64 InputKey : *There) if (OnGpu.AirTable->Has(InputKey)) Reaching.Add(InputKey);
		TArray<uint64> Listed = Reaching.Array();
		Listed.Sort();
		for (const uint64 InputKey : Listed) AirPlan->AddAnchor(*OnGpu.AirTable, InputKey);
		// A piece is no wider either way than a plot's frontage (or the widest the building maps make it) and its deepest together: the grid cells
		// it takes at most.
		const int32 Axis = int32((FMath::Max(Issue.GpuSettings.SlantWidth + Issue.GpuSettings.Gap, Issue.Widest) + Issue.GpuSettings.Deepest) / CSCity::LotsGridCellCm) + 2;
		AirPlan->PieceCells = Axis * Axis;
		AirPlan->SetPolygonRows(In.Reserved);
	}
	Join->bAir = AirPlan.IsValid();
	Desc.AddPass = [In, AirPlan](FRDGBuilder& GraphBuilder, TConstArrayView<CSCity::FGpuDirtyCandidate> Candidates, const CSCity::FGpuDirtyPassBuffers& Buffers)
	{
		if (AirPlan) CSCity::AddLotsAirPasses(GraphBuilder, In, *AirPlan, Candidates, Buffers);
		CSCity::AddLotsPrintPass(GraphBuilder, In, Candidates, Buffers);
	};
	Desc.Landed = [Self, StateId, Join](CSCity::FGpuDirtyResult&& Result)
	{
		Join->Dirty = MoveTemp(Result);
		Join->bDirty = true;
		if (ACSRoadNetworkActor* This = Self.Get()) This->LandLots(StateId);
	};
	CSCity::StartGpuDirtyScan(OnGpu.Table, MoveTemp(Desc));
}

void ACSRoadNetworkActor::StartBaseDerive(bool bEveryRow)
{
	if (!LotsGpu || !LotsGpu->Plots) return;
	FLotsGpuState& OnGpu = *LotsGpu;
	// Every base tile's neighbourhood (as far as a piece lands from its base tile), every tile written and every one pending.
	TSet<FIntPoint> Scanned;
	TArray<FIntPoint> BaseTiles;
	OnGpu.Plots->BaseTiles(BaseTiles);
	const int32 Radius = OnGpu.Plots->GetFrame().Radius;
	for (const FIntPoint& Tile : BaseTiles) for (int32 Y = -Radius; Y <= Radius; Y++) for (int32 X = -Radius; X <= Radius; X++) Scanned.Add(Tile + FIntPoint(X, Y));
	for (const TPair<FIntPoint, FCSCityBuildingTile>& Pair : BuildingTiles) Scanned.Add(Pair.Key);
	for (const TPair<FIntPoint, uint64>& Pair : OnGpu.Pending) Scanned.Add(Pair.Key);
	BuildingTilesLaidOut = BaseTiles.Num();
	TArray<int32> Rows;
	if (bEveryRow)
	{
		Rows.SetNumUninitialized(OnGpu.Plots->NumRows());
		for (int32 Row = 0; Row < Rows.Num(); Row++) Rows[Row] = Row;
	}
	else Rows = OnGpu.Plots->BaseLots();
	StartLotsWork(MoveTemp(Rows), true, MoveTemp(Scanned), true);
}

void ACSRoadNetworkActor::StartRelayout()
{
	StartLotsRelayout(false);
}

void ACSRoadNetworkActor::StartReslot()
{
	// CityEditGpu P8: not while the plots wait for the road map: a reslot packs the street layer from the roads as they are and keeps them as
	// R0. Edits settled, TickWork asks again.
	if (bLotsAwaitRoadMap) return;
	// CityEditGpu wave 12 D2: decoupled, the street layer always is laid out again once edits settle. CityEditGpu wave 12 D6a-3: projected,
	// never (no street layer).
	if (!(Lots.bReslot || CSCity::LotsBaseDecoupled()) || !LotsGpu || LotsGpu->bProjected || (LotsGpu->ReslotCame.Num() == 0 && LotsGpu->ReslotGone.Num() == 0)) return;
	StartLotsRelayout(true);
}

void ACSRoadNetworkActor::StartLotsRelayout(bool bReslot)
{
	if (!LotsGpu || !LotsGpu->Plots || !BuildingInputs) return;
	FLotsGpuState& OnGpu = *LotsGpu;
	if (OnGpu.bLayingOut || OnGpu.bRelayingOut) return;
	const bool bAnchors = bReslot && OnGpu.ReslotCame.Num() + OnGpu.ReslotGone.Num() > 0;
	if (!bAnchors && OnGpu.RelayoutBoxes.Num() == 0) return;
	// A reslot packs the street layer afresh from its inputs as they are now, in key order: every road (a line a reference), the streets'
	// reserved plots, the lines of the anchors that came. Laid out again where the building maps changed, it is laid out from what was packed
	// last (the derive and the base pass keep the plots' columns among the roads as they are now).
	using EInput = FCSRoadBuildingInputs::EInput;
	TArray<CSCity::FRoadLine> Roads;
	TArray<CSCity::FPolygon> Reserved;
	TArray<uint64> CameKeys;
	TArray<CSCity::FRoadLine> CameLines;
	if (bAnchors)
	{
		const FTransform NetworkToWorld = GetActorTransform();
		TArray<uint64> Keys;
		BuildingInputs->Inputs.GetKeys(Keys);
		Keys.Sort();
		for (const uint64 Key : Keys)
		{
			FCSRoadBuildingInputs::FInput& Input = BuildingInputs->Inputs.FindChecked(Key);
			if (Input.Kind == EInput::Reserved)
			{
				if (Input.ReservedKind == CSCity::ELotsReserved::Street) for (int32 I = 0; I < Input.References; I++) Reserved.Add(Input.Plot);
				continue;
			}
			if (Input.Kind == EInput::Road)
			{
				const CSCity::FRoadLine& Line = CSRoadNetworkActor_LotLine(NetworkToWorld, Input);
				for (int32 I = 0; I < Input.References; I++) Roads.Add(Line);
				continue;
			}
			if (!OnGpu.ReslotCame.Contains(Key)) continue;
			const CSCity::FRoadLine& Line = CSRoadNetworkActor_LotLine(NetworkToWorld, Input);
			for (int32 I = 0; I < Input.References; I++)
			{
				CameKeys.Add(Key);
				CameLines.Add(Line);
			}
		}
	}
	TArray<uint64> Gone;
	if (bAnchors) Gone = OnGpu.ReslotGone.Array();
	const TSharedRef<FLotsGpuState::FJoin> Laid = MakeShared<FLotsGpuState::FJoin>();
	Laid->Plots = OnGpu.Plots;
	Laid->bLayout = true;
	Laid->bDirty = true;
	const TWeakObjectPtr<ACSRoadNetworkActor> Self(this);
	const uint32 StateId = OnGpu.Id;
	bool bNoRoom = false;
	// The latest build's building maps (the boxes came with it or before it); nothing to lay out again (no rows), nothing started.
	if (!OnGpu.Plots->Reslot(CameKeys, CameLines, Gone, bAnchors ? &Roads : nullptr, bAnchors ? &Reserved : nullptr, OnGpu.RelayoutBoxes, OnGpu.Issue.BuildingMaps,
		[Self, StateId, Laid](CSCity::FLotsLaidOut&& Result)
	{
		Laid->LaidOut = MoveTemp(Result);
		Laid->bPieces = true;
		if (ACSRoadNetworkActor* This = Self.Get()) This->LandLots(StateId);
	}, bNoRoom))
	{
		// Nothing laid out again: the boxes go. No room left for the anchors that came: the base laid out afresh from the roads there are now,
		// with the next build.
		OnGpu.RelayoutBoxes.Reset();
		if (bNoRoom)
		{
			UE_LOG(LogCSRoadNet, Log, TEXT("%s: no room left for %d plots' anchors that came: the batch buildings' base laid out afresh"), *GetName(), CameLines.Num());
			bRelayoutLots = true;
			RequestRebuild();
		}
		return;
	}
	OnGpu.RelayoutBoxes.Reset();
	if (bAnchors)
	{
		OnGpu.ReslotCame.Reset();
		OnGpu.ReslotGone.Reset();
		OnGpu.Reslots++;
		// CityEditGpu wave 12 D2: the rows of the anchors gone are emptied by this pass, which every derive from now on runs after: none hidden.
		OnGpu.Plots->SetHidden(TConstArrayView<uint64>());
	}
	OnGpu.Joins.Add(Laid);
	OnGpu.bRelayingOut = true;
	if (OnGpu.Issue.BuildingMaps) OnGpu.bMapsLaid = true;
}

const CSCity::FLotsGpu* ACSRoadNetworkActor::CurrentLotsGpu() const
{
	return LotsGpu && LotsGpu->Plots ? LotsGpu->Plots.Get() : nullptr;
}

int32 ACSRoadNetworkActor::WritePendingBuildingTiles()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_WritePendingBuildingTiles);
	if (!LotsGpu || !LotState) return 0;
	FLotsGpuState& OnGpu = *LotsGpu;
	CSCity::FLotState& State = *LotState;
	auto Finish = [&]()
	{
		State.Pending.Reset();
		for (const TPair<FIntPoint, uint64>& Pair : OnGpu.Pending) State.Pending.Add(Pair.Key);
		PendingBuildingTiles = OnGpu.Pending.Num();
		return PendingBuildingTiles;
	};
	// Until the base's plots are back there is nothing to write them from.
	if (!OnGpu.bBaseLanded || OnGpu.Pending.Num() == 0 || !EnsureContent()) return Finish();
	FVector2D Focus;
	const FVector2D* Near = TileFocus(OnGpu.TileCm, Focus) ? &Focus : nullptr;
	TArray<FIntPoint> Order;
	OnGpu.Pending.GetKeys(Order);
	Order.Sort([Near](const FIntPoint& A, const FIntPoint& B) { return FCSTileGrid::Before(A, B, Near); });
	const TArray<UStaticMesh*> Meshes = ResolveBuildingMeshes();
	// CityEditGpu wave 11 U (CSCityFacade.h, Residency): with a kit's modules and views, a page no one decided on yet (none drawn, not unloaded)
	// is decided as its tiles first come to be written, nearest the views first: resident within the radius while the pool has room, else
	// unloaded. The unloaded pages' tiles are kept on the CPU only, all of them now (no batch, no video memory).
	EnsureBuildingPages(BuildingTilesCm > 0.0 ? BuildingTilesCm : BuildingTileCm());
	const int32 PageTiles = FMath::Max(BuildingPageTilesInUse, 1);
	const CSCity::FFacadeResidency Residency = CSCity::FFacadeResidency::Now();
	TArray<FVector2D, TInlineAllocator<4>> Views;
	if (Residency.bOn && Meshes.Num() == 0 && BuildingPages && CSCity::FacadeViews(GetWorld(), Views))
	{
		TSet<FIntPoint> Seen;
		TArray<TPair<double, FIntPoint>> Undecided;
		for (const FIntPoint& Key : Order)
		{
			const FIntPoint PageKey = CSRoadNetworkActor_PageOf(Key, PageTiles);
			bool bSeen = false;
			Seen.Add(PageKey, &bSeen);
			if (!bSeen && !UnloadedBuildingPages.Contains(PageKey) && !BuildingPages->Find(PageKey)) Undecided.Emplace(CSCity::FacadeViewDistance(Views, BuildingPageBox(PageKey)), PageKey);
		}
		Undecided.Sort([](const TPair<double, FIntPoint>& A, const TPair<double, FIntPoint>& B) { return A.Key != B.Key ? A.Key < B.Key : FCSTileGrid::Before(A.Value, B.Value, nullptr); });
		int32 Resident = BuildingPages->Num();
		for (const TPair<double, FIntPoint>& Page : Undecided)
		{
			if (CSCity::FacadePageStartsResident(Residency, Page.Key, Resident)) Resident++;
			else UnloadedBuildingPages.Add(Page.Value);
		}
	}
	TArray<FIntPoint> Kept;
	if (UnloadedBuildingPages.Num() > 0)
	{
		auto IsKept = [this, PageTiles](const FIntPoint& Key) { return UnloadedBuildingPages.Contains(CSRoadNetworkActor_PageOf(Key, PageTiles)); };
		Kept = Order.FilterByPredicate(IsKept);
		Order.RemoveAll(IsKept);
	}
	TArray<FIntPoint> Batch;
	for (const FIntPoint& Key : Order)
	{
		if (MaxTilesPerBatch > 0 && Batch.Num() >= MaxTilesPerBatch) break;
		// Short of video memory: the tiles wait as they are.
		if (VideoMemoryShort(0))
		{
			bWaitingForVideoMemory = true;
			break;
		}
		Batch.Add(Key);
	}
	// The tiles taken now: the batch's, written; then the unloaded pages', kept.
	TArray<FIntPoint> Taken = MoveTemp(Batch);
	const int32 ToWrite = Taken.Num();
	Taken.Append(Kept);
	// Each tile's plots, made again from what came back (the CPU's interaction data, CSCityLotsGpu.h), by id.
	TMap<FIntPoint, TArray<CSCity::FLot>> Standing;
	for (const FIntPoint& Key : Taken)
	{
		TArray<CSCity::FLot>& Here = Standing.Add(Key);
		if (const TArray<int32>* There = OnGpu.ByTile.Find(Key)) for (const int32 Lot : *There) for (const CSCity::FLotPiece& Piece : OnGpu.Current[Lot]) if (Piece.Tile == Key) Here.Add(Piece.Lot);
		Here.Sort([](const CSCity::FLot& A, const CSCity::FLot& B) { return A.Id < B.Id; });
	}
	// The air blocks over the streets (CityEditGpu C2): those the scan that found the tile changed laid out for it on the GPU, else (its list not
	// read) those it was written with.
	TMap<FIntPoint, TArray<CSCity::FAirLot>> Air;
	if (OnGpu.bAir)
	{
		for (const FIntPoint& Key : Taken)
		{
			TArray<CSCity::FAirLot> Here;
			if (!OnGpu.PendingAir.RemoveAndCopyValue(Key, Here)) if (const TArray<CSCity::FAirLot>* Was = OnGpu.TileAir.Find(Key)) Here = *Was;
			if (Here.Num() > 0) Air.Add(Key, MoveTemp(Here));
		}
	}
	int32 Written = 0;
	int32 Removed = 0;
	for (int32 Index = 0; Index < Taken.Num(); Index++)
	{
		const FIntPoint& Key = Taken[Index];
		uint64 Print = 0;
		OnGpu.Pending.RemoveAndCopyValue(Key, Print);
		const TArray<CSCity::FLot>& Here = Standing.FindChecked(Key);
		const TArray<CSCity::FAirLot>* HereAir = Air.Find(Key);
		if (Here.Num() == 0 && !HereAir)
		{
			State.TileLots.Remove(Key);
			OnGpu.TileAir.Remove(Key);
			FCSCityBuildingTile Gone;
			if (!BuildingTiles.RemoveAndCopyValue(Key, Gone)) continue;
			DestroyBuildingTile(Key, Gone);
			Removed++;
			continue;
		}
		if (Here.Num() == 0) State.TileLots.Remove(Key);
		else State.TileLots.Add(Key, Here);
		FCSCityBuildingTile& Tile = BuildingTiles.FindOrAdd(Key);
		// An unloaded page's tile stands on the CPU as a written one would, nothing of it drawn: its page writes it as it swaps in. CityEditGpu
		// item 15: its plots' ground floors are written all the same, for the ground props round it.
		TArray<const CSCity::FLot*> Pointers;
		Pointers.Reserve(Here.Num());
		for (const CSCity::FLot& Lot : Here) Pointers.Add(&Lot);
		if (Index < ToWrite)
		{
			TArray<const CSCity::FAirLot*> AirPointers;
			if (HereAir) for (const CSCity::FAirLot& One : *HereAir) AirPointers.Add(&One);
			WriteBuildingTile(Key, Tile, Pointers, AirPointers, OnGpu.KitBanks, Meshes);
		}
		else WriteBuildingTileShapes(Key, Tile, Pointers, OnGpu.KitBanks, Meshes.Num() > 0);
		Tile.Hash = Print;
		Tile.Buildings = Here.Num();
		Tile.AirBlocks = Meshes.Num() == 0 && HereAir ? HereAir->Num() : 0;
		if (HereAir) OnGpu.TileAir.Add(Key, *HereAir);
		else OnGpu.TileAir.Remove(Key);
		Written++;
	}
	BuildingTilesRebuilt += Written + Removed;
	NumBuildings = 0;
	NumAirBlocks = 0;
	for (const TPair<FIntPoint, FCSCityBuildingTile>& Pair : BuildingTiles)
	{
		NumBuildings += Pair.Value.Buildings;
		NumAirBlocks += Pair.Value.AirBlocks;
	}
	return Finish();
}

void ACSRoadNetworkActor::WriteGroundAfterLots()
{
	if (!LotsGpu || !bBuildGround) return;
	// CityEditGpu C3 (P2): a build that may change the roads writes the ground once its road map is (RoadMapReadyForGround).
	if (bGroundAwaitsRoadMap)
	{
		bGroundDeferred = true;
		return;
	}
	FLotsGpuState& OnGpu = *LotsGpu;
	// CityEditGpu P8: plots held for the road map are on their way too (RoadMapReadyForLots starts them, LandLots writes the ground after them).
	if (OnGpu.Joins.Num() > 0 || OnGpu.Pending.Num() > 0 || !OnGpu.Held.IsEmpty()) return;
	PendingBuildingTiles += WriteGroundTiles(OnGpu.Reserved);
}

void ACSRoadNetworkActor::AwaitRoadMapForGround()
{
	bGroundAwaitsRoadMap = bBuildGround && bBatchBuildings;
}

void ACSRoadNetworkActor::RoadMapReadyForGround()
{
	bGroundAwaitsRoadMap = false;
	if (!bGroundDeferred) return;
	bGroundDeferred = false;
	// Held back meanwhile: written now, or once the plots on their way land (LandLots).
	WriteGroundAfterLots();
}

void ACSRoadNetworkActor::AwaitRoadMapForLots(const CSRoad::FSplineNetworkDiff* Diff)
{
	if (!bBatchBuildings) return;
	// A whole build writes its map once its geometry is back: it waits only when its roads may have changed (with none come or gone and no
	// spline changed or gone, the plots' roads are what the map has). A spline whose bPlots, bAlley or id alone changed comes or takes no road,
	// but what the map holds of its roads (their flags, their spline: the plots' facing reads PLOTS) is the replace's (CityEditGpu wave 13,
	// C13 design 7.12). A build in tiles always: one that changes no road comes to its batch stage within this call, with no round trip. Set,
	// never cleared here: one left by a build that failed before its map is let go by the next that writes it.
	if (!bLocalUpdate && Diff && Diff->bValid && Diff->AddedRoads.Num() + Diff->RemovedRoads.Num() == 0 && Diff->bSplineChangesValid
		&& Diff->ChangedSplines.Num() + Diff->RemovedSplines.Num() == 0) return;
	bLotsAwaitRoadMap = true;
}

void ACSRoadNetworkActor::RoadMapReadyForLots(bool bWait)
{
	if (!bLotsAwaitRoadMap) return;
	bLotsAwaitRoadMap = false;
	if (!LotsGpu) return;
	FLotsGpuState& OnGpu = *LotsGpu;
	OnGpu.Releases++;
	// Taken, not dropped: a held layout's join stays in Joins (it lands now).
	FLotsGpuState::FHeld Held = MoveTemp(OnGpu.Held);
	OnGpu.Held = FLotsGpuState::FHeld();
	if (Held.IsEmpty()) return;
	// CityEditGpu P8 step 2: a new base's layout first (its base pass and R0 read the map as it is now, render commands keeping their order);
	// whatever was held with it is derived after it, of that base.
	if (Held.StartLayOut) Held.StartLayOut();
	// One derive and one scan, with what the latest build set (the base as it is now, its obstacles, its Issue): the plots as they come out of
	// that, whichever build's rows they were.
	if (Held.bWork) StartLotsWork(Held.Rows.Array(), Held.bBase, MoveTemp(Held.Scanned), Held.bObstacles);
	// The build letting them go waits: its buildings drawn when it returns.
	if (bWait) LandWrites();
}

void ACSRoadNetworkActor::RoadMapReadyForStreets(bool bWait, const TArray<CSRoad::FSplineRoad>* Splines, const TSharedPtr<const CSRoad::FSavedNetwork>& Network, CSRoad::FAssets& Assets,
	const CSRoad::FSavedTerrain* Terrain)
{
	if (!bStreetsAwaitRoadMap) return;
	bStreetsAwaitRoadMap = false;
	RefillStreetRoads(Assets);
	LayOutStreets(bWait);
	// Design 4.5 (q1): in a build that waits, the batch buildings took the streets' reserved plots as they stood before these layouts. One
	// that wrote may have changed them: the batch buildings are laid out again from the same splines and network, every other input as it was
	// (only the reserved plots that changed are new to them), what they start joining what waits for the map (let go next: RoadMapReadyForLots;
	// a whole build that changed no road and no spline does not wait, so that is a derive and scan of their own). It logs as any build does.
	// The building tiles' counts are then those of both. The same network as the call before: only the reserved plots are taken in again (no
	// diff read).
	if (!bWait || !bBatchBuildings || StreetsRebuilt == 0 || !Splines || !Network) return;
	const int32 Rebuilt = BuildingTilesRebuilt;
	const int32 LaidOut = BuildingTilesLaidOut;
	BuildBatchBuildings(*Splines, Network, Assets, Terrain, nullptr);
	BuildingTilesRebuilt += Rebuilt;
	BuildingTilesLaidOut += LaidOut;
	// Not held (nothing waits for the map): landed here, a build that waits drawing its buildings before it returns; held, RoadMapReadyForLots
	// lands them as it lets them go.
	if (!bLotsAwaitRoadMap) LandWrites();
}

void ACSRoadNetworkActor::RefillStreetRoads(CSRoad::FAssets& Assets)
{
	if (!RoadMap)
	{
		StreetRoads.Reset();
		return;
	}
	// The map itself is shared, not copied: a layout reads it as the GPU has it when its pass runs (the tables keep a name's id: the map never
	// gives one away).
	const TSharedRef<CSCity::FLotsLayoutRoadMap> Roads = MakeShared<CSCity::FLotsLayoutRoadMap>();
	Roads->Map = RoadMap->GetData();
	float ReachMax = 0.0f;
	CSRoadNetworkActor_FillRoadTables(*RoadMap, Assets, double(Lots.Setback) * 100.0, Roads->Clearance, &Roads->Prefabs, ReachMax);
	StreetRoads = Roads;
}

void ACSRoadNetworkActor::LayOutStreets(bool bWait)
{
	NumStreets = 0;
	StreetsRebuilt = 0;
	UWorld* World = GetWorld();
	if (!World) return;
	TArray<ACSCityStreetActor*> Streets;
	for (ACSCityStreetActor* Street : TActorRange<ACSCityStreetActor>(World)) if (NetworkOf(Street) == this) Streets.Add(Street);
	NumStreets = Streets.Num();
	if (Streets.Num() == 0) return;
	const double StartTime = FPlatformTime::Seconds();
	// Those after another (by name) give way to its plots: listed again here, not kept from the build's start, so that streets that came or went
	// meanwhile are as they now are.
	Streets.Sort([](const ACSCityStreetActor& A, const ACSCityStreetActor& B) { return A.GetPathName() < B.GetPathName(); });
	for (ACSCityStreetActor* Street : Streets) if (Street->UpdateFromNetwork(bWait)) StreetsRebuilt++;
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: %d city streets laid out with the roads, %d rebuilt; %.1f ms"), *GetName(), NumStreets, StreetsRebuilt, (FPlatformTime::Seconds() - StartTime) * 1000.0);
}

void ACSRoadNetworkActor::RefillPlotRoadsForTest()
{
	FString Error;
	const TSharedPtr<FCSRoadNetworkActor_Library> Library = CSRoadNetworkActor_Library(ResolveAssetDirectory(), Error);
	if (Library) RefillStreetRoads(Library->Assets);
}

void ACSRoadNetworkActor::SetSplinePlotsForTest(const UCSRoadSplineComponent* Component, bool bPlots)
{
	if (!SplineCache || !Component) return;
	const FCSRoadNetworkActor_SplineCache::FEntry* Entry = SplineCache->Entries.Find(TObjectKey<USplineComponent>(Component));
	if (!Entry || !SplineCache->Roads->IsValidIndex(Entry->Index)) return;
	// As gathered (kept until the spline changes): the next build reads it so, and finds it changed (its input delta).
	CSRoad::FSplineRoad& Road = (*SplineCache->Roads)[Entry->Index];
	Road.bPlots = bPlots;
	SplineCache->InputDelta.Update(Road.Id, Entry->Index);
}

FIntVector ACSRoadNetworkActor::LotsHeldForTest() const
{
	const int32 Waiting = bLotsAwaitRoadMap ? 1 : 0;
	if (!LotsGpu) return FIntVector(Waiting, 0, 0);
	return FIntVector(Waiting, LotsGpu->Held.Rows.Num(), LotsGpu->Held.Scanned.Num());
}

FIntPoint ACSRoadNetworkActor::LotsStartsForTest() const
{
	return LotsGpu ? FIntPoint(LotsGpu->Starts, LotsGpu->Releases) : FIntPoint::ZeroValue;
}

uint64 ACSRoadNetworkActor::LotsStartSerialForTest() const
{
	return LotsGpu ? LotsGpu->StartSerial : 0;
}

TArray<FVector4f> ACSRoadNetworkActor::LotsClearanceForTest() const
{
	return LotsGpu ? LotsGpu->Clearance : TArray<FVector4f>();
}

int32 ACSRoadNetworkActor::LotsOverflowsForTest() const
{
	return LotsGpu ? LotsGpu->Overflows : 0;
}

void ACSRoadNetworkActor::RederiveAllLotsForTest()
{
	if (!LotsGpu || !LotsGpu->Plots) return;
	FLotsGpuState& OnGpu = *LotsGpu;
	// The tiles StartBaseDerive looks at: every base tile's neighbourhood, every tile written and every one pending.
	TSet<FIntPoint> Scanned;
	TArray<FIntPoint> BaseTiles;
	OnGpu.Plots->BaseTiles(BaseTiles);
	const int32 Radius = OnGpu.Plots->GetFrame().Radius;
	for (const FIntPoint& Tile : BaseTiles) for (int32 Y = -Radius; Y <= Radius; Y++) for (int32 X = -Radius; X <= Radius; X++) Scanned.Add(Tile + FIntPoint(X, Y));
	for (const TPair<FIntPoint, FCSCityBuildingTile>& Pair : BuildingTiles) Scanned.Add(Pair.Key);
	for (const TPair<FIntPoint, uint64>& Pair : OnGpu.Pending) Scanned.Add(Pair.Key);
	BuildingTilesRebuilt = 0;
	StartLotsWork(OnGpu.Plots->BaseLots(), false, MoveTemp(Scanned), false);
	LandWrites();
}

TArray<CSCity::FLot> ACSRoadNetworkActor::LotsForTest() const
{
	TArray<CSCity::FLot> Out;
	if (LotState) for (const TPair<FIntPoint, TArray<CSCity::FLot>>& Pair : LotState->TileLots) Out.Append(Pair.Value);
	Out.Sort([](const CSCity::FLot& A, const CSCity::FLot& B) { return A.Id < B.Id; });
	return Out;
}

TArray<CSCity::FLot> ACSRoadNetworkActor::BaseLotsForTest() const
{
	return LotsGpu && LotsGpu->Plots ? LotsGpu->Plots->ReadBaseForTest() : TArray<CSCity::FLot>();
}

int32 ACSRoadNetworkActor::LotBasesForTest() const
{
	return LotsGpu ? LotsGpu->BaseLayouts : 0;
}

int32 ACSRoadNetworkActor::LotsDerivedForTest() const
{
	return LotsGpu ? LotsGpu->LastDerived : 0;
}

bool ACSRoadNetworkActor::IsLotsPendingForTest() const
{
	return LotsGpu && (LotsGpu->Joins.Num() > 0 || LotsGpu->Pending.Num() > 0 || LotsGpu->RelayoutBoxes.Num() > 0 || !LotsGpu->Held.IsEmpty());
}

FIntVector ACSRoadNetworkActor::LotRelayoutsForTest() const
{
	return LotsGpu ? FIntVector(LotsGpu->Relayouts, LotsGpu->RelaidRows, LotsGpu->LayoutDropped) : FIntVector::ZeroValue;
}

int32 ACSRoadNetworkActor::LotReslotsForTest() const
{
	return LotsGpu ? LotsGpu->Reslots : 0;
}

bool ACSRoadNetworkActor::IsReslotPendingForTest() const
{
	return LotsGpu && LotsGpu->ReslotCame.Num() + LotsGpu->ReslotGone.Num() > 0;
}

void ACSRoadNetworkActor::ReslotLotsForTest()
{
	StartReslot();
	LandWrites();
}

TArray<CSCity::FLot> ACSRoadNetworkActor::InteriorLotsForTest(bool bBase) const
{
	TArray<CSCity::FLot> Out;
	if (!LotsGpu || !LotsGpu->Plots) return Out;
	// The interior layer's rows are the base's first (CSCityLotsGpu.h).
	const int32 Rows = LotsGpu->Plots->NumInteriorRows();
	if (Rows == 0) return Out;
	if (bBase) return LotsGpu->Plots->ReadBaseForTest(Rows);
	for (int32 Row = 0; Row < FMath::Min(Rows, LotsGpu->Current.Num()); Row++) for (const CSCity::FLotPiece& Piece : LotsGpu->Current[Row]) Out.Add(Piece.Lot);
	Out.Sort([](const CSCity::FLot& A, const CSCity::FLot& B) { return A.Id < B.Id; });
	return Out;
}

TArray<TPair<int32, CSCity::FLotPiece>> ACSRoadNetworkActor::LotPiecesForTest() const
{
	TArray<TPair<int32, CSCity::FLotPiece>> Out;
	if (!LotsGpu) return Out;
	for (int32 Row = 0; Row < LotsGpu->Current.Num(); Row++) for (const CSCity::FLotPiece& Piece : LotsGpu->Current[Row]) Out.Emplace(Row, Piece);
	return Out;
}

void ACSRoadNetworkActor::AttachLotCellsForTest(TArray<uint32>&& Words, TConstArrayView<int32> PlotRows, TConstArrayView<uint32> Refs)
{
	if (LotsGpu && LotsGpu->Plots) LotsGpu->Plots->AttachCellsForTest(MoveTemp(Words), PlotRows, Refs);
}

TArray<uint32> ACSRoadNetworkActor::LotCellsForTest() const
{
	return LotsGpu && LotsGpu->Plots ? LotsGpu->Plots->ReadCellsForTest() : TArray<uint32>();
}

TArray<CSCity::FAirLot> ACSRoadNetworkActor::AirLotsForTest() const
{
	TArray<CSCity::FAirLot> Out;
	if (LotsGpu) for (const TPair<FIntPoint, TArray<CSCity::FAirLot>>& Pair : LotsGpu->TileAir) Out.Append(Pair.Value);
	Out.Sort([](const CSCity::FAirLot& A, const CSCity::FAirLot& B) { return A.Id < B.Id; });
	return Out;
}

int32 ACSRoadNetworkActor::AirListedForTest() const
{
	return LotsGpu ? LotsGpu->AirListed : 0;
}

TArray<UStaticMesh*> ACSRoadNetworkActor::ResolveBuildingMeshes() const
{
	TArray<UStaticMesh*> Meshes;
	for (UStaticMesh* House : BuildingMeshes) if (House) Meshes.AddUnique(House);
	return Meshes;
}

UCSCityFacadeKit* ACSRoadNetworkActor::ResolveBuildingKit() const
{
	return UCSCityFacadeKit::Resolve(BuildingKit);
}

TArray<const UCSCityFacadeKit*> ACSRoadNetworkActor::ResolveStyleKits() const
{
	TArray<const UCSCityFacadeKit*> Out;
	for (const TObjectPtr<UCSCityFacadeKit>& Style : StyleKits) Out.Add(Style.Get());
	return Out;
}

void ACSRoadNetworkActor::WriteBuildingTile(const FIntPoint& Key, FCSCityBuildingTile& Tile, const TArray<const CSCity::FLot*>& TileLots, const TArray<const CSCity::FAirLot*>& TileAir,
	TConstArrayView<TSharedRef<const CSCity::FFacadeKitTables>> Kits, const TArray<UStaticMesh*>& Meshes)
{
	// CityEditGpu C7: the tile's page keeps what it draws.
	FIntPoint PageKey;
	FCSMeshTile* Page = BuildingPageFor(Key, &PageKey);
	CSCity::FFacadePage* Held = Page ? CSRoadNetworkActor_Page(*Page) : nullptr;
	// CityEditGpu item 15: nothing written, no ground floors either (its plots are their rectangles to the ground props).
	if (!Held)
	{
		FreeBuildingShapes(Tile);
		return;
	}
	if (Meshes.Num() == 0)
	{
		// The kit's modules: the tile's runs in its page's components, written on the GPU relative to the page's middle.
		const bool bHadInstances = Tile.Instances.Num() > 0;
		for (UCSGpuInstancedMeshComponent* Existing : Tile.Instances) if (Existing) Existing->DestroyComponent();
		Tile.Instances.Reset();
		TArray<CSCity::FFacadeBuilding> Buildings;
		Buildings.Reserve(TileLots.Num() + TileAir.Num());
		for (const CSCity::FLot* Lot : TileLots) Buildings.Add(CSCity::LotBuilding(*Lot));
		for (const CSCity::FAirLot* One : TileAir) Buildings.Add(CSCity::AirBuilding(*One));
		// The kits' tables as the build found them (CityEditGpu A5); none, the tile's runs go. CityEditGpu item 15: its plots' ground floors
		// with them (its plots come first in Buildings).
		const CSCity::FFacadeShapesOut Shapes = HoldBuildingShapes(Tile, TileLots, Kits.Num() > 0);
		if (Kits.Num() > 0) CSCity::WriteFacade(*Held, Key, FVector::ZeroVector, Kits, Buildings, nullptr, Shapes, LotsGpu ? LotsGpu->Cells() : CSCity::FFacadeCellsIn());
		else CSCity::RemoveFacadeKey(*Held, Key);
		if (bHadInstances) SyncPageCompanions(PageKey);
		// Nothing drawn and nothing on its way: the page goes.
		if (Page->Companions.Num() == 0 && CSCity::FacadePageKeys(*Held) == 0) BuildingPages->Remove(PageKey);
		return;
	}
	// Whole meshes, one a plot: components of the tile's own, which its page keeps too (so that they retire with it). CityEditGpu item 15: a
	// whole mesh has no ground floor the network knows: its plot is its rectangle to the ground props.
	FreeBuildingShapes(Tile);
	CSCity::RemoveFacadeKey(*Held, Key);
	const FString Name = FString::Printf(TEXT("BuildingTile_%d_%d"), Key.X, Key.Y);
	TArray<TArray<FTransform>> ByMesh;
	ByMesh.SetNum(Meshes.Num());
	for (const CSCity::FLot* Lot : TileLots)
	{
		const int32 Index = CSCity::LotMesh(*Lot, Lots.Seed, Meshes.Num());
		ByMesh[Index].Add(CSCity::LotInstance(*Lot, Meshes[Index]->GetBoundingBox(), BuildingMeshFrontYaw));
	}
	const TArray<UStaticMesh*>& Used = Meshes;
	TArray<TObjectPtr<UCSGpuInstancedMeshComponent>> Kept;
	for (int32 M = 0; M < Used.Num(); M++)
	{
		if (ByMesh[M].Num() == 0) continue;
		UCSGpuInstancedMeshComponent* Component = nullptr;
		for (UCSGpuInstancedMeshComponent* Existing : Tile.Instances) if (Existing && Existing->BaseMesh == Used[M]) Component = Existing;
		if (!Component)
		{
			// As the road tiles: made at build time, never saved or copied, world space with an absolute transform.
			Component = NewObject<UCSGpuInstancedMeshComponent>(Content, MakeUniqueObjectName(Content, UCSGpuInstancedMeshComponent::StaticClass(), FName(*Name)), RF_Transient | RF_DuplicateTransient);
			Component->SetupAttachment(Content->GetRootComponent());
			Component->SetUsingAbsoluteLocation(true);
			Component->SetUsingAbsoluteRotation(true);
			Component->SetUsingAbsoluteScale(true);
			Component->RegisterComponent();
			Component->SetBaseMesh(Used[M]);
		}
		Component->SetInstances(ByMesh[M]);
		Kept.Add(Component);
	}
	for (UCSGpuInstancedMeshComponent* Existing : Tile.Instances) if (Existing && !Kept.Contains(Existing)) Existing->DestroyComponent();
	Tile.Instances = MoveTemp(Kept);
	SyncPageCompanions(PageKey);
	if (Page->Companions.Num() == 0 && CSCity::FacadePageKeys(*Held) == 0) BuildingPages->Remove(PageKey);
}

void ACSRoadNetworkActor::WriteBuildingTileForTest(const FIntPoint& Key, const TArray<CSCity::FLot>& TileLots)
{
	if (!EnsureContent()) return;
	TArray<const CSCity::FLot*> Pointers;
	for (const CSCity::FLot& Lot : TileLots) Pointers.Add(&Lot);
	if (BuildingTilesCm <= 0.0) BuildingTilesCm = BuildingTileCm();
	FCSCityBuildingTile& Tile = BuildingTiles.FindOrAdd(Key);
	// The kits' tables, waiting for any load (a test's).
	TArray<TSharedRef<const CSCity::FFacadeKitTables>> Kits;
	if (const UCSCityFacadeKit* Kit = ResolveBuildingKit())
	{
		Kits.Add(CSCity::KitTablesNow(*Kit));
		const TArray<const UCSCityFacadeKit*> Styles = ResolveStyleKits();
		for (int32 Style = 0; Style < FMath::Min(Styles.Num(), ACSCityFieldActor::MaxBuildingStyle); Style++) Kits.Add(Styles[Style] ? CSCity::KitTablesNow(*Styles[Style]) : Kits[0]);
	}
	WriteBuildingTile(Key, Tile, Pointers, {}, Kits, ResolveBuildingMeshes());
	Tile.Buildings = Pointers.Num();
}

void ACSRoadNetworkActor::RemoveBuildingTileForTest(const FIntPoint& Key)
{
	FCSCityBuildingTile Gone;
	if (BuildingTiles.RemoveAndCopyValue(Key, Gone)) DestroyBuildingTile(Key, Gone);
}

TMap<FIntPoint, uint32> ACSRoadNetworkActor::BuildingTileSerialsForTest() const
{
	TMap<FIntPoint, uint32> Out;
	for (const TPair<FIntPoint, FCSCityBuildingTile>& Pair : BuildingTiles)
	{
		uint32 Serial = 0;
		for (const UCSGpuInstancedMeshComponent* Component : Pair.Value.Instances) if (Component) Serial = HashCombine(Serial, HashCombine(GetTypeHash(Component), uint32(Component->GetInstancePackSerial())));
		const FCSMeshTile* Page = BuildingPages && BuildingPageTilesInUse > 0 ? BuildingPages->Find(CSRoadNetworkActor_PageOf(Pair.Key, BuildingPageTilesInUse)) : nullptr;
		if (const CSCity::FFacadePage* Held = Page ? CSRoadNetworkActor_Page(*Page) : nullptr) Serial = HashCombine(Serial, CSCity::FacadeKeyLandings(*Held, Pair.Key));
		Out.Add(Pair.Key, Serial);
	}
	return Out;
}

FIntPoint ACSRoadNetworkActor::BuildingPageKeyForTest(const FIntPoint& Tile) const
{
	return CSRoadNetworkActor_PageOf(Tile, FMath::Max(BuildingPageTilesInUse, 1));
}

int32 ACSRoadNetworkActor::BuildingPagesForTest(int32* OutRetired) const
{
	if (OutRetired) *OutRetired = BuildingPages ? BuildingPages->NumRetired() : 0;
	return BuildingPages ? BuildingPages->Num() : 0;
}

void ACSRoadNetworkActor::SyncBuildingPages(double TileCm)
{
	if (!BuildingPages)
	{
		BuildingPages = NewObject<UCSTiledMeshSet>(this, NAME_None, RF_Transient);
		// The pages make no components of their own through the set (CSCityFacade.cpp's LandSlot does): it only holds them, and lets a page of a
		// layout before go once every page over it is settled: none of its tiles pending in the layout (the layout starting over: all of them)
		// and none of its writes on its way.
		FCSTiledMeshSetup Setup;
		Setup.IsPending = [Self = TWeakObjectPtr<ACSRoadNetworkActor>(this)](const FIntPoint& PageKey)
		{
			const ACSRoadNetworkActor* This = Self.Get();
			if (!This) return false;
			if (!This->LotState || !This->LotState->bValid) return true;
			const int32 Tiles = FMath::Max(This->BuildingPageTilesInUse, 1);
			for (int32 Y = 0; Y < Tiles; Y++) for (int32 X = 0; X < Tiles; X++) if (This->LotState->Pending.Contains(FIntPoint(PageKey.X * Tiles + X, PageKey.Y * Tiles + Y))) return true;
			const FCSMeshTile* Page = This->BuildingPages ? This->BuildingPages->Find(PageKey) : nullptr;
			const CSCity::FFacadePage* Held = Page ? CSRoadNetworkActor_Page(*Page) : nullptr;
			return Held && CSCity::FacadePagePending(*Held);
		};
		BuildingPages->Configure(MoveTemp(Setup));
	}
	// What lands of the pages there are from now on is left alone: they draw what they drew until the pages over them are settled.
	for (TPair<FIntPoint, FCSMeshTile>& Pair : BuildingPages->GetTiles()) if (CSCity::FFacadePage* Held = CSRoadNetworkActor_Page(Pair.Value)) CSCity::RetireFacadePage(*Held);
	BuildingPageTilesInUse = FMath::Max(CVarCSCityBuildingPageTiles.GetValueOnGameThread(), 1);
	// Every page retires, whether or not the grid is another (its tiles' keys are of the layout before): through a grid of no size first.
	FCSTileGrid None;
	None.Cell = -1.0;
	FCSTileGrid Grid;
	Grid.Cell = TileCm * BuildingPageTilesInUse;
	BuildingPages->SetGrid(None);
	BuildingPages->SetGrid(Grid);
	if (BuildingPages->NumRetired() > 0) UE_LOG(LogCSRoadNet, Log, TEXT("%s: building pages of %d x %.0f m tiles from now on; %d pages laid out before stay drawn until those over them are written"), *GetName(), BuildingPageTilesInUse, TileCm * 0.01, BuildingPages->NumRetired());
}

FCSMeshTile* ACSRoadNetworkActor::BuildingPageFor(const FIntPoint& Tile, FIntPoint* OutPageKey)
{
	if (!Content) return nullptr;
	const double TileCm = BuildingTilesCm > 0.0 ? BuildingTilesCm : BuildingTileCm();
	EnsureBuildingPages(TileCm);
	const int32 Tiles = BuildingPageTilesInUse;
	const FIntPoint PageKey = CSRoadNetworkActor_PageOf(Tile, Tiles);
	if (OutPageKey) *OutPageKey = PageKey;
	FCSMeshTile& Page = BuildingPages->FindOrAdd(PageKey);
	if (Page.Host) return &Page;
	// Its components stay at its middle (world, unturned; at the network's height), every tile's rows relative to it.
	CSCity::FFacadePageSetup Setup;
	Setup.Owner = Content;
	Setup.Parent = Content->GetRootComponent();
	Setup.Name = FString::Printf(TEXT("BuildingTile_P%d_%d"), PageKey.X, PageKey.Y);
	Setup.bManyKeys = true;
	Setup.Origin = BuildingPageOrigin(PageKey, TileCm);
	Setup.OnComponents = [Self = TWeakObjectPtr<ACSRoadNetworkActor>(this), PageKey](TConstArrayView<UCSGpuInstancedMeshComponent*>)
	{
		if (ACSRoadNetworkActor* Network = Self.Get()) Network->SyncPageCompanions(PageKey);
	};
	Page.Host = CSCity::MakeFacadePage(MoveTemp(Setup));
#if WITH_EDITOR
	// CityEditGpu wave 12 N4: a visit's page made again (it went as a tile of it was written) is hidden as the visit made it.
	CSCity::FFacadePage* Made = CSRoadNetworkActor_Page(Page);
	if (Made && bFarVisit && PageKey == FarVisitPage) CSCity::SetFacadePageHidden(*Made, true);
#endif
	return &Page;
}

void ACSRoadNetworkActor::SyncPageCompanions(const FIntPoint& PageKey)
{
	FCSMeshTile* Page = BuildingPages ? BuildingPages->Find(PageKey) : nullptr;
	if (!Page) return;
	Page->Companions.Reset();
	if (const CSCity::FFacadePage* Held = CSRoadNetworkActor_Page(*Page)) for (UCSGpuInstancedMeshComponent* Component : CSCity::FacadePageComponents(*Held)) Page->Companions.Add(Component);
	const int32 Tiles = FMath::Max(BuildingPageTilesInUse, 1);
	for (int32 Y = 0; Y < Tiles; Y++)
	{
		for (int32 X = 0; X < Tiles; X++)
		{
			const FCSCityBuildingTile* Tile = BuildingTiles.Find(FIntPoint(PageKey.X * Tiles + X, PageKey.Y * Tiles + Y));
			if (Tile) for (UCSGpuInstancedMeshComponent* Component : Tile->Instances) if (Component) Page->Companions.Add(Component);
		}
	}
}

void ACSRoadNetworkActor::DestroyBuildingTile(const FIntPoint& Key, FCSCityBuildingTile& Tile)
{
	FreeBuildingShapes(Tile);
	for (UCSGpuInstancedMeshComponent* Component : Tile.Instances) if (Component) Component->DestroyComponent();
	Tile.Instances.Reset();
	if (!BuildingPages || BuildingPageTilesInUse <= 0) return;
	const FIntPoint PageKey = CSRoadNetworkActor_PageOf(Key, BuildingPageTilesInUse);
	FCSMeshTile* Page = BuildingPages->Find(PageKey);
	if (!Page) return;
	// Its runs closed up on the GPU (its page's last tile: the page's components go now).
	CSCity::FFacadePage* Held = CSRoadNetworkActor_Page(*Page);
	if (Held) CSCity::RemoveFacadeKey(*Held, Key);
	SyncPageCompanions(PageKey);
	if (Page->Companions.Num() == 0 && (!Held || CSCity::FacadePageKeys(*Held) == 0)) BuildingPages->Remove(PageKey);
}

void ACSRoadNetworkActor::EnsureBuildingPages(double TileCm)
{
	// No page, none retired: the page size can be taken (nothing laid out by another is left to cover). CityEditGpu wave 11 U: nor any unloaded,
	// whose keys are of the size there is.
	if (!BuildingPages || BuildingPageTilesInUse <= 0 || (BuildingPages->Num() == 0 && BuildingPages->NumRetired() == 0 && UnloadedBuildingPages.Num() == 0)) SyncBuildingPages(TileCm);
}

FVector ACSRoadNetworkActor::BuildingPageOrigin(const FIntPoint& PageKey, double TileCm) const
{
	const int32 Tiles = FMath::Max(BuildingPageTilesInUse, 1);
	return FVector((PageKey.X + 0.5) * Tiles * TileCm, (PageKey.Y + 0.5) * Tiles * TileCm, GetActorLocation().Z);
}

// CityEditGpu item 15 (2026-12-14): the plots' ground floors (CSCityFacade.h's FFacadeShapePool, CSCityLotShape.ush), which the ground props keep
// off and face instead of the plots' rectangles. Rules:
//  - A building tile written by its kit's modules writes its plots' ground floors with them: its prepare pass puts each into the tile's room
//    of the network's pool, the plots a write takes in their order (CSCity::FacadeTakes). A tile of an unloaded page, which nothing draws, has
//    only that pass run (WriteBuildingTileShapes), from what its page would be written relative to (BuildingPageOrigin), so that both give the
//    same. Whole meshes, or no kit: none, every plot its rectangle.
//  - The ground takes each plot's place in the pool with it (GroundLotsOf: FGroundLot::Shape), and its base (FGroundLot::Base, which the
//    height under an overhang is measured from); only the props read what is there. A room is a power of two (16 at least), kept while the
//    tile's plots fit it and are not under a quarter of it, let go with the tile.
//  - The writes and the ground's passes go in order on the render thread, so a ground write after a tile's has its ground floors (the ground
//    waits for the building tiles: WriteGroundAfterLots).
//  - A tile written makes the ground look again round its plots (GroundLotReach past them: AddGroundChange): the props' fingerprint hashes
//    each plot's ground floor (CSCityGroundFingerprint.h), so only where one stands otherwise (a style or corner style painted under it) are
//    the props written again; the ground's fingerprint never takes them in, so its mesh is not.
//  - CityBitmapLayout_Plan.md step 2: a drawn plot's ground floor has masks besides (CSCityFacade.h's FacadeShapeMaskRows rows), after the
//    tile's ground floors in its room, the drawn plots' in their order.
CSCity::FFacadeShapesOut ACSRoadNetworkActor::HoldBuildingShapes(FCSCityBuildingTile& Tile, const TArray<const CSCity::FLot*>& TileLots, bool bModules)
{
	uint32 Count = 0;
	uint32 Drawn = 0;
	FBox2D Round(ForceInit);
	for (const CSCity::FLot* Lot : TileLots)
	{
		if (!bModules || !CSCity::FacadeTakes(CSCity::LotBlock(*Lot))) continue;
		Count++;
		if (Lot->Cells != 0u) Drawn++;
		const FVector2D Front = Lot->Front.GetSafeNormal();
		const FVector2D Half(0.5 * Lot->Width, 0.5 * Lot->Depth);
		const FVector2D Extent(Half.X * FMath::Abs(Front.Y) + Half.Y * FMath::Abs(Front.X), Half.X * FMath::Abs(Front.X) + Half.Y * FMath::Abs(Front.Y));
		Round += FBox2D(Lot->Centre - Extent, Lot->Centre + Extent);
	}
	if (Count == 0)
	{
		FreeBuildingShapes(Tile);
		return CSCity::FFacadeShapesOut();
	}
	const uint32 Need = Count + Drawn * CSCity::FacadeShapeMaskRows;
	const uint32 Room = FMath::RoundUpToPowerOfTwo(FMath::Max(Need, 16u));
	if (Tile.ShapeRoom < Need || Tile.ShapeRoom > Room * 4u)
	{
		FreeBuildingShapes(Tile);
		const int32 Size = int32(FMath::FloorLog2(Room));
		if (BuildingShapesFree.Num() <= Size) BuildingShapesFree.SetNum(Size + 1);
		if (BuildingShapesFree[Size].Num() > 0) Tile.ShapeFirst = BuildingShapesFree[Size].Pop(EAllowShrinking::No);
		else
		{
			Tile.ShapeFirst = BuildingShapesEnd;
			BuildingShapesEnd += Room;
		}
		Tile.ShapeRoom = Room;
	}
	if (!BuildingShapes) BuildingShapes = MakeShared<CSCity::FFacadeShapePool, ESPMode::ThreadSafe>();
	Tile.ShapeCount = Count;
	Tile.bShapes = true;
	if (bBuildGround) AddGroundChange(Round.ExpandBy(CSCity::GroundLotReach));
	CSCity::FFacadeShapesOut Out;
	Out.Pool = BuildingShapes;
	Out.First = Tile.ShapeFirst;
	Out.Count = Count;
	Out.Drawn = Drawn;
	return Out;
}

void ACSRoadNetworkActor::FreeBuildingShapes(FCSCityBuildingTile& Tile)
{
	if (Tile.ShapeRoom > 0u)
	{
		const int32 Size = int32(FMath::FloorLog2(Tile.ShapeRoom));
		if (BuildingShapesFree.Num() <= Size) BuildingShapesFree.SetNum(Size + 1);
		BuildingShapesFree[Size].Add(Tile.ShapeFirst);
	}
	Tile.ShapeFirst = 0u;
	Tile.ShapeRoom = 0u;
	Tile.ShapeCount = 0u;
	Tile.bShapes = false;
}

void ACSRoadNetworkActor::ResetBuildingShapes()
{
	for (TPair<FIntPoint, FCSCityBuildingTile>& Pair : BuildingTiles)
	{
		Pair.Value.ShapeFirst = 0u;
		Pair.Value.ShapeRoom = 0u;
		Pair.Value.ShapeCount = 0u;
		Pair.Value.bShapes = false;
	}
	BuildingShapes.Reset();
	BuildingShapesFree.Reset();
	BuildingShapesEnd = 0u;
}

void ACSRoadNetworkActor::WriteBuildingTileShapes(const FIntPoint& Key, FCSCityBuildingTile& Tile, const TArray<const CSCity::FLot*>& TileLots,
	TConstArrayView<TSharedRef<const CSCity::FFacadeKitTables>> Kits, bool bMeshes)
{
	const CSCity::FFacadeShapesOut Shapes = HoldBuildingShapes(Tile, TileLots, Kits.Num() > 0 && !bMeshes);
	if (Shapes.Count == 0u) return;
	TArray<CSCity::FFacadeBuilding> Buildings;
	Buildings.Reserve(TileLots.Num());
	for (const CSCity::FLot* Lot : TileLots) Buildings.Add(CSCity::LotBuilding(*Lot));
	const double TileCm = BuildingTilesCm > 0.0 ? BuildingTilesCm : BuildingTileCm();
	CSCity::WriteFacadeShapes(GetWorld(), BuildingPageOrigin(CSRoadNetworkActor_PageOf(Key, FMath::Max(BuildingPageTilesInUse, 1)), TileCm), Kits, Buildings, Shapes,
		LotsGpu ? LotsGpu->Cells() : CSCity::FFacadeCellsIn());
}

void ACSRoadNetworkActor::GroundLotsOf(const FIntPoint& Key, TConstArrayView<CSCity::FLot> TileLots, TArray<CSCity::FGroundLot>& Out) const
{
	// The places only where the tile's ground floors were written from these plots: as many taken as it wrote.
	const FCSCityBuildingTile* Tile = BuildingTiles.Find(Key);
	uint32 Taken = 0;
	if (Tile && Tile->bShapes) for (const CSCity::FLot& Lot : TileLots) if (CSCity::FacadeTakes(CSCity::LotBlock(Lot))) Taken++;
	const bool bShapes = Tile && Tile->bShapes && Taken == Tile->ShapeCount;
	int64 Next = bShapes ? int64(Tile->ShapeFirst) : 0;
	Out.Reserve(Out.Num() + TileLots.Num());
	for (const CSCity::FLot& Lot : TileLots)
	{
		CSCity::FGroundLot& One = Out.Add_GetRef(CSCity::GroundLot(Lot));
		if (bShapes && CSCity::FacadeTakes(CSCity::LotBlock(Lot))) One.Shape = Next++;
	}
}

void ACSRoadNetworkActor::AddGroundChange(const FBox2D& Box)
{
	if (!Box.bIsValid) return;
	GroundFieldBoxes.Add(Box);
	if (GroundFieldBoxes.Num() <= 64) return;
	FBox2D All(ForceInit);
	for (const FBox2D& One : GroundFieldBoxes) All += One;
	GroundFieldBoxes = { All };
}

FBox2D ACSRoadNetworkActor::BuildingPageBox(const FIntPoint& PageKey) const
{
	// Squares of the world from its origin (CSRoadNetworkActor_PageOf), BuildingPageTilesInUse tiles a side.
	const double Side = FMath::Max(BuildingPageTilesInUse, 1) * (BuildingTilesCm > 0.0 ? BuildingTilesCm : BuildingTileCm());
	const FVector2D Min(PageKey.X * Side, PageKey.Y * Side);
	return FBox2D(Min, Min + FVector2D(Side));
}

CSCity::FFacadeResidencyPlan ACSRoadNetworkActor::PlanBuildingResidency() const
{
	if (!BuildingPages || BuildingPageTilesInUse <= 0) return CSCity::FFacadeResidencyPlan();
	const CSCity::FFacadeResidency Settings = CSCity::FFacadeResidency::Now();
	// Whole meshes (no kit's modules in pages) stay resident, as do the pages of a world no one looks at.
	TArray<FVector2D, TInlineAllocator<4>> Views;
	const bool bViews = Settings.bOn && ResolveBuildingMeshes().Num() == 0 && CSCity::FacadeViews(GetWorld(), Views);
	if (!bViews && UnloadedBuildingPages.Num() == 0) return CSCity::FFacadeResidencyPlan();
	TArray<CSCity::FFacadeResidencyPage> Pages;
	auto Weigh = [&](const FIntPoint& Key, bool bResident) { Pages.Add({ Key, bViews ? CSCity::FacadeViewDistance(Views, BuildingPageBox(Key)) : 0.0, bResident }); };
	// CityEditGpu wave 12 N3, N4: a page waiting for its far view, and a visit's page, are the far view's until they go (TickFarView).
	for (const TPair<FIntPoint, FCSMeshTile>& Pair : BuildingPages->GetTiles()) if (!BuildingPageHeldBack(Pair.Key)) Weigh(Pair.Key, true);
	// An unloaded page whose tiles all went has nothing to come back with (TickBuildingResidency forgets it).
	for (const FIntPoint& Key : UnloadedBuildingPages)
	{
		bool bTiles = false;
		CSRoadNetworkActor_PageTiles(Key, BuildingPageTilesInUse, [&](const FIntPoint& Tile) { bTiles |= BuildingTiles.Contains(Tile); });
		if (bTiles) Weigh(Key, false);
	}
	return CSCity::PlanFacadeResidency(Settings, bViews, Pages);
}

void ACSRoadNetworkActor::TickBuildingResidency()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FacadeResidency);
	ON_SCOPE_EXIT
	{
		NumResidentBuildingPages = BuildingPages ? BuildingPages->Num() : 0;
		NumUnloadedBuildingPages = UnloadedBuildingPages.Num();
	};
	const int32 Tiles = FMath::Max(BuildingPageTilesInUse, 1);
	// The swap-ins whose pages have every tile written and landed, logged with the frames they took (CSCity.FacadeResidency's measurements).
	for (auto It = SwappingInPages.CreateIterator(); It; ++It)
	{
		bool bWaiting = false;
		CSRoadNetworkActor_PageTiles(It.Key(), Tiles, [&](const FIntPoint& Tile) { bWaiting |= LotsGpu && LotsGpu->Pending.Contains(Tile); });
		const FCSMeshTile* Page = BuildingPages ? BuildingPages->Find(It.Key()) : nullptr;
		const CSCity::FFacadePage* Held = Page ? CSRoadNetworkActor_Page(*Page) : nullptr;
		if (bWaiting || (Held && CSCity::FacadePagePending(*Held))) continue;
		UE_LOG(LogCSRoadNet, Verbose, TEXT("%s: building page (%d, %d) swapped in, drawn %llu frames after it was asked for"), *GetName(), It.Key().X, It.Key().Y, uint64(GFrameCounter) - It.Value());
		It.RemoveCurrent();
	}
#if WITH_EDITOR
	// CityEditGpu wave 12 N2 (CSCityFarView.h): the far views after this tick's landings (a page landed now has its far view taken away), before
	// this tick's moves (a page unloaded below has its far view drawn, or its bake started, as it goes); with the plots gone too. N3: the pages
	// whose far views were placed now go now.
	const int32 FarReleased = TickFarView();
#else
	const int32 FarReleased = 0;
#endif
	if (!LotsGpu || !LotState) return;
	for (auto It = UnloadedBuildingPages.CreateIterator(); It; ++It)
	{
		bool bTiles = false;
		CSRoadNetworkActor_PageTiles(*It, Tiles, [&](const FIntPoint& Tile) { bTiles |= BuildingTiles.Contains(Tile); });
		if (!bTiles) It.RemoveCurrent();
	}
	const CSCity::FFacadeResidencyPlan Plan = PlanBuildingResidency();
	// N4: with nothing else to do, a far view's visit (its page's tiles pending again, to be written hidden below).
	bool bVisit = false;
#if WITH_EDITOR
	if (Plan.Unload.Num() == 0 && Plan.SwapIn.Num() == 0) bVisit = StartFarViewVisit();
#endif
	if (Plan.Unload.Num() == 0 && Plan.SwapIn.Num() == 0 && !bVisit && FarReleased == 0) return;
	for (const FIntPoint& Key : Plan.Unload) UnloadBuildingPage(Key);
	// Pages come back only once the plots have settled (the base landed, no derive or scan on its way, nothing held for the road map): what they
	// are written from is then what the last scan, after the road map, left (the buildings wait for the roads).
	const FLotsGpuState& OnGpu = *LotsGpu;
	int32 SwappedIn = 0;
	if (OnGpu.bBaseLanded && OnGpu.Joins.Num() == 0 && OnGpu.Held.IsEmpty() && !bLotsAwaitRoadMap) for (const FIntPoint& Key : Plan.SwapIn) SwappedIn += SwapInBuildingPage(Key) ? 1 : 0;
	if (Plan.Unload.Num() == 0 && SwappedIn == 0 && !bVisit && FarReleased == 0) return;
	// The unloaded pages' tiles still pending kept on the CPU, the swapped-in ones written (a batch at most); what is left, a build asks for.
	WritePendingBuildingTiles();
	PendingTiles = (TileState ? TileState->NumPending() : 0) + PendingBuildingTiles;
	if (PendingBuildingTiles > 0 && !IsUpdatePending())
	{
		bPendingOnly = true;
		RequestUpdate();
	}
}

void ACSRoadNetworkActor::UnloadBuildingPage(const FIntPoint& PageKey)
{
	FCSMeshTile* Page = BuildingPages ? BuildingPages->Find(PageKey) : nullptr;
	if (!Page) return;
#if WITH_EDITOR
	// CityEditGpu wave 12 N2, N3 (CSCityFarView.h): its far view drawn, or its bake started, first: the bake's copies of its rows are queued on
	// the render thread before the release's commands. A page with writes of it on their way is not baked yet (the copies could hold half of
	// them). Waiting: it stays as it is, drawn, until TickFarView lets it go.
	const CSCity::FFacadePage* Held = CSRoadNetworkActor_Page(*Page);
	if (FarView && Held && FarView->Unloading(FarViewContext(), PageKey, *Held, BuildingPageVersion(PageKey), BuildingPageSettled(PageKey)) == CSCity::EFarViewUnload::Wait) return;
#endif
	ReleaseBuildingPage(PageKey, true);
}

void ACSRoadNetworkActor::ReleaseBuildingPage(const FIntPoint& PageKey, bool bCounted)
{
	FCSMeshTile* Page = BuildingPages ? BuildingPages->Find(PageKey) : nullptr;
	if (!Page) return;
	// Its tiles' whole-mesh instances, if any, go with it.
	CSRoadNetworkActor_PageTiles(PageKey, FMath::Max(BuildingPageTilesInUse, 1), [this](const FIntPoint& Key)
	{
		FCSCityBuildingTile* Tile = BuildingTiles.Find(Key);
		if (!Tile) return;
		for (UCSGpuInstancedMeshComponent* Component : Tile->Instances) if (Component) Component->DestroyComponent();
		Tile->Instances.Reset();
	});
	// Its components destroyed and its rows let go now: a write of it on its way lands on nothing, whoever else may still hold the page.
	if (CSCity::FFacadePage* Held = CSRoadNetworkActor_Page(*Page)) CSCity::ReleaseFacadePage(*Held);
	BuildingPages->Remove(PageKey);
	UnloadedBuildingPages.Add(PageKey);
	SwappingInPages.Remove(PageKey);
	if (bCounted) BuildingPagesUnloaded++;
}

bool ACSRoadNetworkActor::BuildingPageHeldBack(const FIntPoint& PageKey) const
{
#if WITH_EDITOR
	return (bFarVisit && PageKey == FarVisitPage) || (FarView && FarView->IsWaiting(PageKey));
#else
	return false;
#endif
}

bool ACSRoadNetworkActor::SwapInBuildingPage(const FIntPoint& PageKey)
{
	if (!LotsGpu || UnloadedBuildingPages.Remove(PageKey) == 0) return false;
	FLotsGpuState& OnGpu = *LotsGpu;
	CSRoadNetworkActor_PageTiles(PageKey, FMath::Max(BuildingPageTilesInUse, 1), [this, &OnGpu](const FIntPoint& Key)
	{
		const FCSCityBuildingTile* Tile = BuildingTiles.Find(Key);
		if (Tile && !OnGpu.Pending.Contains(Key)) OnGpu.Pending.Add(Key, Tile->Hash);
	});
	SwappingInPages.Add(PageKey, GFrameCounter);
	BuildingPagesSwappedIn++;
	UE_LOG(LogCSRoadNet, Verbose, TEXT("%s: building page (%d, %d) swapping in (frame %llu)"), *GetName(), PageKey.X, PageKey.Y, uint64(GFrameCounter));
	return true;
}

#if WITH_EDITOR
int32 ACSRoadNetworkActor::TickFarView()
{
	if (!CSCity::FFarView::IsOn())
	{
		// Off, or the residency off: a visit given up (its page unloaded again, as it was before), then everything the far view made goes now, and
		// so does it (its bakes on their way go on elsewhere to their end). The pages waiting stay drawn: the plan has them again.
		if (bFarVisit)
		{
			bFarVisit = false;
			if (FarVisitPartition == BuildingPagePartition())
			{
				if (BuildingPages && BuildingPages->Find(FarVisitPage)) ReleaseBuildingPage(FarVisitPage, false);
				else if (BuildingPageHasTiles(FarVisitPage)) UnloadedBuildingPages.Add(FarVisitPage);
			}
		}
		if (!FarView) return 0;
		FarView->ClearAll(TEXT("switched off"));
		FarView.Reset();
		return 0;
	}
	if (!FarView) FarView = MakeUnique<CSCity::FFarView>(this);
	const CSCity::FFarViewContext Context = FarViewContext();
	const int32 Tiles = FMath::Max(BuildingPageTilesInUse, 1);
	FarView->Tick(Context, [this, Tiles](const FIntPoint& Key)
	{
		// The page a visit writes (N4), whatever else it is.
		if (bFarVisit && Key == FarVisitPage) return CSCity::EFarViewPage::Visiting;
		// An unloaded page whose tiles all went is gone (TickBuildingResidency forgets it after this), as are the pages of buildings cleared or of
		// a content gone.
		if (UnloadedBuildingPages.Contains(Key))
		{
			bool bTiles = false;
			CSRoadNetworkActor_PageTiles(Key, Tiles, [&](const FIntPoint& Tile) { bTiles |= BuildingTiles.Contains(Tile); });
			return bTiles ? CSCity::EFarViewPage::Unloaded : CSCity::EFarViewPage::Gone;
		}
		if (SwappingInPages.Contains(Key)) return CSCity::EFarViewPage::SwappingIn;
		return BuildingPages && BuildingPages->Find(Key) ? CSCity::EFarViewPage::Resident : CSCity::EFarViewPage::Gone;
	});
	FollowFarViewVisit(Context);
	// N3: each page waiting for its far view (none with CSCity.FarViewWaitPages 0) asked how it stands: released the tick its far view is placed,
	// or as it may wait no more (short of video memory, its bake failed or not let start by the budget); left drawn as a view comes near.
	int32 Released = 0;
	for (const FIntPoint& Key : FarView->WaitingKeys())
	{
		const FCSMeshTile* Page = BuildingPages ? BuildingPages->Find(Key) : nullptr;
		const CSCity::FFacadePage* Held = Page ? CSRoadNetworkActor_Page(*Page) : nullptr;
		const CSCity::EFarViewWait Now = FarView->Waiting(Context, Key, Held, BuildingPageVersion(Key), Held && BuildingPageSettled(Key), BuildingPageNear(Key));
		if (Now != CSCity::EFarViewWait::Unload) continue;
		ReleaseBuildingPage(Key, true);
		Released++;
	}
	return Released;
}

void ACSRoadNetworkActor::FollowFarViewVisit(const CSCity::FFarViewContext& Context)
{
	if (!bFarVisit || !FarView) return;
	const FIntPoint Key = FarVisitPage;
	// The pages laid out anew (their size, the network's placement): the key is of the layout before, whose pages went or retire.
	if (Context.Partition != FarVisitPartition)
	{
		bFarVisit = false;
		FarView->VisitEnded(Key, false);
		return;
	}
	FCSMeshTile* Page = BuildingPages ? BuildingPages->Find(Key) : nullptr;
	CSCity::FFacadePage* Held = Page ? CSRoadNetworkActor_Page(*Page) : nullptr;
	if (!Held)
	{
		// Gone (its buildings cleared, or none of its tiles drawing anything): unloaded again if it still has tiles. Every tile of it written, it
		// draws nothing: its far view is of nothing (not visited again until it changes); tiles of it still to come, it is visited again.
		bFarVisit = false;
		const bool bTiles = BuildingPageHasTiles(Key);
		if (bTiles) UnloadedBuildingPages.Add(Key);
		FarView->VisitEnded(Key, false, bTiles && BuildingPageSettled(Key) ? BuildingPageVersion(Key) : 0);
		return;
	}
	// A view came near: the visit is its swap-in from now on (its components shown; its far view drawn until it lands).
	if (BuildingPageNear(Key))
	{
		bFarVisit = false;
		CSCity::SetFacadePageHidden(*Held, false);
		SwappingInPages.Add(Key, GFrameCounter);
		BuildingPagesSwappedIn++;
		FarView->VisitEnded(Key, true);
		UE_LOG(LogCSRoadNet, Verbose, TEXT("%s: building page (%d, %d) visited for its far view swaps in (frame %llu)"), *GetName(), Key.X, Key.Y, uint64(GFrameCounter));
		return;
	}
	// Its tiles still to be written, or its writes on their way (short of video memory, they wait as they are).
	if (!BuildingPageSettled(Key)) return;
	// Landed: its bake started (its rows' copies queued before the release's commands; a page with none to copy ends drawing nothing), and the
	// page unloaded again, uncounted.
	bFarVisit = false;
	FarView->Visited(Context, Key, *Held, BuildingPageVersion(Key));
	ReleaseBuildingPage(Key, false);
}

bool ACSRoadNetworkActor::StartFarViewVisit()
{
	if (!FarView || bFarVisit || !LotsGpu || !LotState || UnloadedBuildingPages.Num() == 0) return false;
	const FLotsGpuState& OnGpu = *LotsGpu;
	// As a swap-in waits: the plots settled (the base landed, no join on its way, nothing held for the road map); and nothing else to write.
	if (!OnGpu.bBaseLanded || OnGpu.Joins.Num() > 0 || !OnGpu.Held.IsEmpty() || bLotsAwaitRoadMap || OnGpu.Pending.Num() > 0 || SwappingInPages.Num() > 0) return false;
	const CSCity::FFarViewContext Context = FarViewContext();
	if (!Context.Content || Context.bUpdating || !FarView->MayVisit(Context)) return false;
	TArray<FVector2D, TInlineAllocator<4>> Views;
	if (ResolveBuildingMeshes().Num() > 0 || !CSCity::FacadeViews(GetWorld(), Views)) return false;
	// The unloaded pages whose far view is not of what they are now (none yet: never written since the level opened; an older one: edited
	// while unloaded), the nearest first.
	TArray<TPair<double, FIntPoint>> Wanted;
	for (const FIntPoint& Key : UnloadedBuildingPages) if (BuildingPageHasTiles(Key) && FarView->WantsVisit(Key, BuildingPageVersion(Key))) Wanted.Emplace(CSCity::FacadeViewDistance(Views, BuildingPageBox(Key)), Key);
	if (Wanted.Num() == 0)
	{
		FarView->NothingToVisit();
		return false;
	}
	Wanted.Sort([](const TPair<double, FIntPoint>& A, const TPair<double, FIntPoint>& B) { return A.Key != B.Key ? A.Key < B.Key : FCSTileGrid::Before(A.Value, B.Value, nullptr); });
	const FIntPoint Key = Wanted[0].Value;
	// Its far view would not fit the budget (nor then would a farther one's): none for a while.
	if (!FarView->Visiting(Context, Key))
	{
		FarView->NothingToVisit();
		return false;
	}
	// Its page made first, as a page drawn (while it is still unloaded: the set keeps its page size), its components to come hidden; then it is
	// no longer unloaded, and its tiles are pending again, each keeping its fingerprint (as a swap-in's), written below with the batch.
	const int32 Tiles = FMath::Max(BuildingPageTilesInUse, 1);
	FCSMeshTile* Page = BuildingPageFor(FIntPoint(Key.X * Tiles, Key.Y * Tiles));
	CSCity::FFacadePage* Held = Page ? CSRoadNetworkActor_Page(*Page) : nullptr;
	if (!Held)
	{
		FarView->VisitEnded(Key, false);
		return false;
	}
	CSCity::SetFacadePageHidden(*Held, true);
	UnloadedBuildingPages.Remove(Key);
	FLotsGpuState& Writes = *LotsGpu;
	CSRoadNetworkActor_PageTiles(Key, Tiles, [this, &Writes](const FIntPoint& One)
	{
		const FCSCityBuildingTile* Tile = BuildingTiles.Find(One);
		if (Tile && !Writes.Pending.Contains(One)) Writes.Pending.Add(One, Tile->Hash);
	});
	bFarVisit = true;
	FarVisitPage = Key;
	FarVisitPartition = Context.Partition;
	UE_LOG(LogCSRoadNet, Verbose, TEXT("%s: building page (%d, %d) visited for its far view, %.0f m from the views (frame %llu)"), *GetName(), Key.X, Key.Y, Wanted[0].Key * 0.01, uint64(GFrameCounter));
	return true;
}

CSCity::FFarViewContext ACSRoadNetworkActor::FarViewContext()
{
	CSCity::FFarViewContext Out;
	Out.Content = Content.Get();
	Out.Name = GetName();
	Out.PageTiles = FMath::Max(BuildingPageTilesInUse, 1);
	Out.PageCm = Out.PageTiles * (BuildingTilesCm > 0.0 ? BuildingTilesCm : BuildingTileCm());
	Out.Partition = BuildingPagePartition();
	Out.bUpdating = IsBuilding() || IsUpdatePending() || IsPreviewPending() || PendingBuildingTiles > 0;
	// The network's own guard (MinFreeVideoMemory; never with it 0 or without local updates).
	Out.bVideoMemoryShort = VideoMemoryShort(0);
	return Out;
}

uint64 ACSRoadNetworkActor::BuildingPagePartition() const
{
	// What a page's key stands for: the pages' size, and the network's placement (the pages' origins are at its height; moved, its tiles are
	// laid out again). A kit or a style changed is not in it: the writes' seed is in the tiles' fingerprints, so the far views are then of older
	// versions (design U4: the keys still hold).
	const int32 Tiles = FMath::Max(BuildingPageTilesInUse, 1);
	const double PageCm = Tiles * (BuildingTilesCm > 0.0 ? BuildingTilesCm : BuildingTileCm());
	FXxHash64Builder Hash;
	Hash.Update(&Tiles, sizeof(Tiles));
	Hash.Update(&PageCm, sizeof(PageCm));
	const FTransform& Placement = GetActorTransform();
	const FVector Location = Placement.GetLocation();
	const FQuat Rotation = Placement.GetRotation();
	const FVector Scale = Placement.GetScale3D();
	Hash.Update(&Location, sizeof(Location));
	Hash.Update(&Rotation, sizeof(Rotation));
	Hash.Update(&Scale, sizeof(Scale));
	return Hash.Finalize().Hash;
}

bool ACSRoadNetworkActor::BuildingPageSettled(const FIntPoint& PageKey) const
{
	const FCSMeshTile* Page = BuildingPages ? BuildingPages->Find(PageKey) : nullptr;
	const CSCity::FFacadePage* Held = Page ? CSRoadNetworkActor_Page(*Page) : nullptr;
	bool bPending = Held && CSCity::FacadePagePending(*Held);
	CSRoadNetworkActor_PageTiles(PageKey, FMath::Max(BuildingPageTilesInUse, 1), [&](const FIntPoint& Tile) { bPending |= LotsGpu && LotsGpu->Pending.Contains(Tile); });
	return !bPending;
}

bool ACSRoadNetworkActor::BuildingPageNear(const FIntPoint& PageKey) const
{
	// As the plan weighs it (PlanBuildingResidency): with no views, the residency off or whole meshes, every page is drawn.
	const CSCity::FFacadeResidency Settings = CSCity::FFacadeResidency::Now();
	TArray<FVector2D, TInlineAllocator<4>> Views;
	if (!Settings.bOn || ResolveBuildingMeshes().Num() > 0 || !CSCity::FacadeViews(GetWorld(), Views)) return true;
	return CSCity::FacadeViewDistance(Views, BuildingPageBox(PageKey)) <= Settings.RadiusCm;
}

bool ACSRoadNetworkActor::BuildingPageHasTiles(const FIntPoint& PageKey) const
{
	bool bTiles = false;
	CSRoadNetworkActor_PageTiles(PageKey, FMath::Max(BuildingPageTilesInUse, 1), [&](const FIntPoint& Tile) { bTiles |= BuildingTiles.Contains(Tile); });
	return bTiles;
}

uint64 ACSRoadNetworkActor::BuildingPageVersion(const FIntPoint& PageKey) const
{
	FXxHash64Builder Hash;
	bool bKnown = true;
	CSRoadNetworkActor_PageTiles(PageKey, FMath::Max(BuildingPageTilesInUse, 1), [&](const FIntPoint& Key)
	{
		const FCSCityBuildingTile* Tile = BuildingTiles.Find(Key);
		// A tile written from a scan whose list could not be read has no fingerprint (0).
		bKnown &= !Tile || Tile->Hash != 0;
		const uint64 Words[3] = { uint64(uint32(Key.X)) | (uint64(uint32(Key.Y)) << 32), Tile ? 1ull : 0ull, Tile ? Tile->Hash : 0ull };
		Hash.Update(Words, sizeof(Words));
	});
	const uint64 Version = Hash.Finalize().Hash;
	return bKnown ? (Version != 0 ? Version : 1) : 0;
}
#endif

const CSCity::FFacadePage* ACSRoadNetworkActor::BuildingPageForTest(const FIntPoint& PageKey) const
{
	const FCSMeshTile* Page = BuildingPages ? BuildingPages->Find(PageKey) : nullptr;
	return Page ? CSRoadNetworkActor_Page(*Page) : nullptr;
}

FIntPoint ACSRoadNetworkActor::BuildingResidencyMovesForTest() const
{
	const CSCity::FFacadeResidencyPlan Plan = PlanBuildingResidency();
	return FIntPoint(Plan.Unload.Num(), Plan.SwapIn.Num());
}

void ACSRoadNetworkActor::UpdateStreets()
{
	NumStreets = 0;
	StreetsRebuilt = 0;
	UWorld* World = GetWorld();
	if (!World) return;
	for (ACSCityStreetActor* Street : TActorRange<ACSCityStreetActor>(World)) if (NetworkOf(Street) == this) NumStreets++;
	// CityEditGpu wave 13 C13: laid out once this build's road map is written (RoadMapReadyForStreets), whatever changed: a whole build replaces
	// the map, one in tiles always comes to its batch stage, and the roads' flags (a spline's bPlots) are the map's only once it is written.
	// With no street too: the streets' tables (PlotRoads) are then made again from the map, so that one made after has a prefab the build
	// brought in its tables.
	bStreetsAwaitRoadMap = true;
}

namespace
{
// CityEditGpu A1: whether any of the boxes reaches a box (a centimetre round it).
bool CSRoadNetworkActor_Reaches(const FBox2D& Box, const TArray<FBox2D>& Boxes)
{
	const FBox2D Round = Box.ExpandBy(1.0);
	for (const FBox2D& One : Boxes) if (One.bIsValid && One.Intersect(Round)) return true;
	return false;
}

// The ground tiles a box reaches with Reach round it, TileCm a tile (WriteGroundTiles).
FIntRect CSRoadNetworkActor_TilesAround(const FBox2D& Box, double Reach, double TileCm)
{
	return FIntRect(FMath::FloorToInt32((Box.Min.X - Reach) / TileCm), FMath::FloorToInt32((Box.Min.Y - Reach) / TileCm), FMath::FloorToInt32((Box.Max.X + Reach) / TileCm), FMath::FloorToInt32((Box.Max.Y + Reach) / TileCm));
}

// A ground tile's square of the world, TileCm a tile.
FBox2D CSRoadNetworkActor_GroundTileBox(const FIntPoint& Key, double TileCm)
{
	const FVector2D Min(Key.X * TileCm, Key.Y * TileCm);
	return FBox2D(Min, Min + FVector2D(TileCm));
}

uint64 CSRoadNetworkActor_Bits(double Value)
{
	uint64 Out = 0;
	FMemory::Memcpy(&Out, &Value, sizeof(Out));
	return Out;
}

// CityEditGpu wave 6 G6: a block the city keeps (a building placed by hand, a street's) as the ground takes it, a plot: the box round it.
CSCity::FGroundLot CSRoadNetworkActor_ReservedLot(const TArray<FVector2D>& Plot)
{
	const CSCity::FBlock Block = CSCity::HullBlock(Plot, 0.0, 1.0);
	CSCity::FGroundLot Lot;
	Lot.Centre = FVector2D(Block.Base);
	Lot.Front = Block.Front;
	Lot.HalfWidth = Block.Width * 0.5;
	Lot.HalfDepth = Block.Depth * 0.5;
	return Lot;
}

// CityEditGpu wave 11 T: the band a network's enclosures are made for (cm; CSCityGroundEnclosure.h), from GroundBandWidth (m), as the GPU's takes it.
float CSRoadNetworkActor_BandCm(float BandWidth)
{
	return FMath::IsFinite(BandWidth) ? FMath::Clamp(BandWidth * 100.0f, 0.0f, CSCity::GroundEnclosureBandMax) : 0.0f;
}

// CityEditGpu wave 11 T: two lists of boxes the same, box for box.
bool CSRoadNetworkActor_SameBoxes(const TArray<FBox2D>& A, const TArray<FBox2D>& B)
{
	if (A.Num() != B.Num()) return false;
	for (int32 I = 0; I < A.Num(); I++) if (A[I].bIsValid != B[I].bIsValid || A[I].Min != B[I].Min || A[I].Max != B[I].Max) return false;
	return true;
}

// CityEditGpu wave 11 T: a watch on a network's enclosures (ACSRoadNetworkActor::WatchGroundEnclosure), a GPU write that writes nothing: it lands
// once every update enqueued before its look is back and read (FGroundEnclosureGpu::LookLanded), and hands over to the network.
struct FCSRoadNetworkActor_EnclosureWatch : public CSCity::FGpuWrite
{
	TSharedPtr<CSCity::FGroundEnclosureGpu, ESPMode::ThreadSafe> Enclosure;
	TFunction<void()> OnLanded;

	virtual void Look(FRHICommandListImmediate&) override
	{
		if (State.load(std::memory_order_acquire) == 0 && (!Enclosure || Enclosure->LookLanded())) State.store(1, std::memory_order_release);
	}

	virtual void Land() override
	{
		if (OnLanded) OnLanded();
	}
};
}

void ACSRoadNetworkActor::ClearGroundTiles()
{
	for (TPair<FIntPoint, FCSCityGroundTile>& Pair : GroundTiles) CSCity::ReleaseFacade(Pair.Value.Ground, Pair.Value.Gpu);
	for (TPair<FIntPoint, FCSCityGroundTile>& Pair : GroundTiles) CSCity::ReleaseFacade(Pair.Value.Props, Pair.Value.PropGpu);
	GroundTiles.Reset();
	// Their meshes, and whatever tiles of an old size were still drawn.
	if (GroundMeshes) GroundMeshes->Clear();
	PendingGroundTiles.Reset();
	bGroundTilesListed = false;
	GroundCache.Reset();
	NumGroundTiles = 0;
	GroundTilesRebuilt = 0;
	GroundPropTilesRebuilt = 0;
	GroundFieldBoxes.Reset();
	// CityEditGpu G2, G3: the next write makes its inputs on the GPU anew and looks at every tile; a scan on its way lands on nothing.
	GroundInputs.Reset();
	GroundDirty.Reset();
	// CityEditGpu C3 (P2): no write held back for the road map.
	bGroundAwaitsRoadMap = false;
	bGroundDeferred = false;
}

const CSRoad::FRoadMapGpu* ACSRoadNetworkActor::TerraceCutMap() const
{
	// CityEditGpu C3 (CSRoadNetworkActor.h): its ground written for batch buildings; not while it goes.
	if (!bBatchBuildings || !bBuildGround || IsActorBeingDestroyed() || IsTemplate()) return nullptr;
	return RoadMap.Get();
}

void ACSRoadNetworkActor::TellTerraceCut()
{
	const CSRoad::FRoadMapGpu* Map = TerraceCutMap();
	const uint64 Now = Map ? Map->GetSerial() : 0u;
	if (Now == TerraceCutTold) return;
	// What the map logged since the serial last told; everything where that cannot be said (none told, a map no longer cut by, another map).
	FBox2D Box(ForceInit);
	const CSRoad::FRoadMapChanges Changes = Map && TerraceCutTold != 0u ? Map->ChangesSince(TerraceCutTold) : CSRoad::FRoadMapChanges();
	if (!Map || TerraceCutTold == 0u || Changes.bAll) Box = FBox2D(FVector2D(-1.0e12), FVector2D(1.0e12));
	else for (const FBox2D& One : Changes.Boxes) Box += One;
	TerraceCutTold = Now;
	if (Box.bIsValid) ACSCityFieldActor::RoadsChanged(GetWorld(), Box);
}

int32 ACSRoadNetworkActor::WriteGroundTiles(const TArray<TArray<FVector2D>>& Reserved, const FBox2D* PropsOnly)
{
	UCSCityGroundKit* Kit = GroundKit ? GroundKit.Get() : UCSCityGroundKit::Default();
	if (!Kit)
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: no ground kit (and the default one is missing): no ground"), *GetName());
		ClearGroundTiles();
		return 0;
	}
	if (!LotState || !EnsureContent()) return 0;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_WriteGroundTiles);
	const double StartTime = FPlatformTime::Seconds();
	const uint64 KitHash = CSCity::GroundKitHash(*Kit);
	// The ground props (CSCityGroundProps.h): the set's table once a write, its hash in it, and how far past a tile the field's cells that
	// its props read lie (the props' margin and a cell, for the four cells a candidate's density and dirt come from).
	const CSCity::FGroundPropTable PropTable = Kit->Props ? CSCity::GroundPropTable(*Kit->Props) : CSCity::FGroundPropTable();
	const bool bProps = PropTable.Props.Num() > 0;
	const double PropReach = bProps ? CSCity::GroundPropMargin(PropTable) + CSCity::PropCellCm : 0.0;
	const double TileCm = GroundTileCm();
	GroundTileSizeInUse = float(TileCm * 0.01);
	// A tile size that changed: the tiles there are stay drawn, what stands on them with their meshes, until those of the new size over them
	// are written (ReleaseOldTiles); every tile of the new size is still to be written.
	FCSTileGrid Grid;
	Grid.Cell = TileCm;
	if (!(GroundMeshes->GetGrid() == Grid))
	{
		for (TPair<FIntPoint, FCSCityGroundTile>& Pair : GroundTiles)
		{
			FCSMeshTile& Old = GroundMeshes->FindOrAdd(Pair.Key);
			for (UCSGpuInstancedMeshComponent* Component : Pair.Value.Ground) if (Component) Old.Companions.Add(Component);
			for (UCSGpuInstancedMeshComponent* Component : Pair.Value.Props) if (Component) Old.Companions.Add(Component);
			// A write of it still on its way comes to nothing; what its components draw stays theirs.
			CSCity::ReleaseFacadeGpu(Pair.Value.Gpu);
			CSCity::ReleaseFacadeGpu(Pair.Value.PropGpu);
		}
		GroundTiles.Reset();
		GroundMeshes->SetGrid(Grid);
		bGroundTilesListed = false;
	}
	auto TilesAround = [TileCm](const FBox2D& Box, double Reach) { return CSRoadNetworkActor_TilesAround(Box, Reach, TileCm); };

	// The ground is the field's height map and nothing else (CSCityGround.h): a tile wherever a page of it has anything painted. Nothing
	// painted, no ground (FillGroundHeightMap paints it once from the roads), but (CityEditGpu wave 11 T, CSCity.GroundEnclosed) under the
	// enclosures' and the bands' boxes (Listed, below).
	const ACSCityFieldActor* Field = ACSCityFieldActor::Find(GetWorld());
	TSet<FIntPoint> Painted;
	{
		TArray<FBox2D> Pages;
		if (Field) Field->TerracePageBoxes(Pages);
		for (const FBox2D& Page : Pages)
		{
			// Not the tile its far edges only touch.
			const FIntRect Covered = TilesAround(Page, -1.0);
			for (int32 Y = Covered.Min.Y; Y <= Covered.Max.Y; Y++) for (int32 X = Covered.Min.X; X <= Covered.Max.X; X++) Painted.Add(FIntPoint(X, Y));
		}
	}
	// What stands, by building tile, and what the city buildings and streets keep: a plot bears on what is within CSCity::GroundLotReach of it (the
	// tiles a plot is taken by: CSCity::GroundLotTiles).
	const double LotReach = CSCity::GroundLotReach;
	TMap<FIntPoint, TArray<CSCity::FGroundLot>> LotsByTile;
	LotsByTile.Reserve(LotState->TileLots.Num());
	for (const TPair<FIntPoint, TArray<CSCity::FLot>>& Pair : LotState->TileLots) GroundLotsOf(Pair.Key, Pair.Value, LotsByTile.Add(Pair.Key));
	// CityLotEdit: and what the field's manual buildings keep (its CPU's copy: a network builds only once their moves are back, IsReadbackPending).
	TArray<TArray<FVector2D>> ReservedAll = Reserved;
	if (Field) Field->ManualReservations(ReservedAll);
	TArray<CSCity::FGroundLot> ReservedLots;
	ReservedLots.Reserve(ReservedAll.Num());
	for (const TArray<FVector2D>& Plot : ReservedAll) ReservedLots.Add(CSRoadNetworkActor_ReservedLot(Plot));

	// CityEditGpu G2, G3: what the tiles' passes read besides the cells and the roads (the road map's rows, made as a tile is written:
	// CSCityGroundRoads.h), kept on the GPU (CSCityGroundResident.h), each changed where what it is made from changed. CityEditGpu wave 6 G6:
	// the plots by building tile (the reserved blocks one more), the paths by path, the edges by terrace tile (those the field says came out
	// different). What changed says which tiles the scan looks at: the tiles whose runs an update made again (no longer every tile when the
	// plots changed, which every build that laid any plot out again had them do); for the edges also the tiles the terrace tiles that came out
	// different reach, for the cells they moved (CityEditGpu B4, wave 4 W), every tile only when the field cannot say which (a new cache of its
	// tiles, another step); the field's and the paths' boxes come with FieldChanged, the road map's changes below. RoadTilesChanged holds them
	// all: the tiles the scan looks at, or a prop stroke's write leaves to the next.
	if (!GroundInputs) GroundInputs = MakeUnique<FCSRoadGroundInputs>();
	FCSRoadGroundInputs& OnGpu = *GroundInputs;
	bool bEvery = false;
	TSet<FIntPoint> RoadTilesChanged;
	OnGpu.Resident.UpdatePaths(GetWorld(), TileCm, &RoadTilesChanged);
	bool bEdgesEvery = false;
	if (OnGpu.Resident.UpdateTerraceEdges(Field, TileCm, &RoadTilesChanged, &bEdgesEvery)) bEvery |= bEdgesEvery;
	OnGpu.Resident.UpdateLots(LotsByTile, ReservedLots, LotReach, TileCm, &RoadTilesChanged);
	const TSharedRef<const CSCity::FGroundInputsSnapshot> Inputs = OnGpu.Resident.Snapshot();
	OnGpu.Written = Inputs;
	// The field's terraces (CSCityGround.h): their step, and the field's copy of their cells.
	const ACSCityFieldActor* Terraced = Field && Field->HasTerraces() ? Field : nullptr;
	const double TerraceStep = Terraced ? double(Terraced->TerraceStep) : CSCity::FGroundTile().TerraceStep;
	const TSharedPtr<CSCity::FTerraceFieldGpu> Cells = Terraced ? Terraced->GpuTerraces() : TSharedPtr<CSCity::FTerraceFieldGpu>();

	// What a prop stroke's write takes again, kept until the next write.
	{
		TSharedPtr<FCSRoadGroundCache> Cache = MakeShared<FCSRoadGroundCache>();
		Cache->Reserved = ReservedAll;
		Cache->TileCm = TileCm;
		GroundCache = Cache;
	}

	// CityEditGpu G3: the ground's dirty detection on the GPU (FCSRoadGroundDirty). What holds for every tile (the seeds: the kit, the tile size,
	// the terraces' step; the props' set), and what the writes this write schedules are made from.
	if (!GroundDirty) GroundDirty = MakeUnique<FCSRoadGroundDirty>();
	FCSRoadGroundDirty& Dirty = *GroundDirty;
	if (Dirty.TileCm != TileCm)
	{
		Dirty.Table.Reset();
		Dirty.Scanning.Reset();
		Dirty.Pending.Reset();
		PendingGroundTiles.Reset();
		Dirty.bAll = true;
		Dirty.TileCm = TileCm;
	}
	// CityEditGpu wave 11 T: the network's enclosures (CSCityGroundEnclosure.h), with CSCity.GroundEnclosed on and a road map: made for the band
	// asked for, made again when that changes; off, none (the rows as before). One made or gone starts over: no boxes, nothing landed.
	{
		const float BandCm = CSRoadNetworkActor_BandCm(GroundBandWidth);
		TSharedPtr<CSCity::FGroundEnclosureGpu, ESPMode::ThreadSafe> Enclosure = Dirty.Enclosure;
		if (!CSCity::GroundEnclosedOn() || !RoadMap) Enclosure.Reset();
		else if (!Enclosure || Enclosure->GetBand() != BandCm) Enclosure = MakeShared<CSCity::FGroundEnclosureGpu, ESPMode::ThreadSafe>(BandCm);
		if (Enclosure != Dirty.Enclosure)
		{
			Dirty.Enclosure = Enclosure;
			Dirty.EnclosureQueued = 0;
			Dirty.EnclosureBoxes.Reset();
			Dirty.EnclosureLandings = 0;
		}
	}
	// Brought up to the road map as it is now, in a graph of its own ahead of this write's (whose passes then find it there), and watched until
	// it is back (GroundEnclosureLanded: the tiles its boxes list, the ground its flips reach looked at again).
	if (Dirty.Enclosure && Dirty.EnclosureQueued != RoadMap->GetSerial())
	{
		Dirty.EnclosureQueued = RoadMap->GetSerial();
		Dirty.Enclosure->Enqueue(RoadMap->GetData());
	}
	if (Dirty.Enclosure && Dirty.EnclosureWatch->InFlight == 0 && Dirty.Enclosure->HasPending()) WatchGroundEnclosure();
	// CityEditGpu C3 (P2): and the rule the road rows are made by (CSCityGroundRoads.h). Wave 11 T: and, with the enclosures, their band (every
	// tile looked at again when they come, go or change it; none: the seed as before).
	const uint64 GroundValues[] = { KitHash, CSRoadNetworkActor_Bits(TileCm), CSRoadNetworkActor_Bits(Terraced ? TerraceStep : 0.0), Terraced ? 1ull : 0ull, CSCity::GroundRoadRowsRule };
	uint64 GroundSeed = FXxHash64::HashBuffer(GroundValues, sizeof(GroundValues)).Hash;
	if (Dirty.Enclosure)
	{
		const uint64 EnclosedValues[] = { GroundSeed, CSRoadNetworkActor_Bits(double(Dirty.Enclosure->GetBand())) };
		GroundSeed = FXxHash64::HashBuffer(EnclosedValues, sizeof(EnclosedValues)).Hash;
	}
	const uint64 PropValues[] = { PropTable.Hash, bProps ? 1ull : 0ull, CSRoadNetworkActor_Bits(PropReach) };
	const uint64 PropSeed = FXxHash64::HashBuffer(PropValues, sizeof(PropValues)).Hash;
	const TSharedRef<FCSRoadGroundWrite> Write = MakeShared<FCSRoadGroundWrite>();
	Write->Kit = Kit;
	Write->PropTable = PropTable;
	Write->bProps = bProps;
	Write->Inputs = Inputs;
	Write->Terraced = Terraced;
	Write->TerraceStep = TerraceStep;
	Write->Terraces = Cells;
	Write->TileCm = TileCm;
	Write->RoadMap = RoadMap ? TSharedPtr<const CSRoad::FRoadMapGpuData>(RoadMap->GetData()) : TSharedPtr<const CSRoad::FRoadMapGpuData>();
	Write->RoadRoom = Dirty.RoadRoom;
	Write->Enclosure = Dirty.Enclosure;
	// CityEditGpu item 15: the plots' ground floors, for the props.
	Write->LotShapes = BuildingShapes;
	Dirty.Write = Write;
	// CityEditGpu wave 11 T: the tiles listed: where the map is painted, and under the boxes of the enclosures and the bands as their last update
	// landed told them (none without the enclosures: the painted tiles alone, as before).
	TSet<FIntPoint> Listed = Painted;
	for (const FBox2D& Box : Dirty.EnclosureBoxes)
	{
		if (!Box.bIsValid) continue;
		const FIntRect Covered = TilesAround(Box, -1.0);
		for (int32 Y = Covered.Min.Y; Y <= Covered.Max.Y; Y++) for (int32 X = Covered.Min.X; X <= Covered.Max.X; X++) Listed.Add(FIntPoint(X, Y));
	}
	Dirty.Listed = Listed;

	// The tiles the scan looks at. A prop stroke's: the tiles written whose props read cells in its box. Otherwise every tile when what holds for
	// every tile, the field, the edges or the plots changed (or nothing was scanned yet), else those the changes since reach: the field's, a
	// terrace's and a path's boxes (FieldChanged), the tiles the roads changed in; and every tile never written (its slot let go first, so that
	// the scan finds it changed whatever the table held there).
	TArray<FIntPoint> Candidates;
	if (PropsOnly)
	{
		if (bProps) for (const TPair<FIntPoint, FCSCityGroundTile>& Pair : GroundTiles) if (Listed.Contains(Pair.Key) && CSRoadNetworkActor_GroundTileBox(Pair.Key, TileCm).ExpandBy(PropReach).Intersect(*PropsOnly)) Candidates.Add(Pair.Key);
		// What changed of the ground meanwhile is the next write's.
		Dirty.bAll |= bEvery;
		Dirty.Deferred.Append(RoadTilesChanged);
	}
	else
	{
		RoadTilesChanged.Append(Dirty.Deferred);
		Dirty.Deferred.Reset();
		// CityEditGpu C3 (P2): the tiles the road map's updates since the last such write reach (the boxes it logged, round the margin and the
		// widest half width the rows take); every tile when it cannot say (Replace, Reset, its log outrun, none seen, another map). No map yet:
		// nothing to say until there is one (then every tile).
		bool bMapEvery = false;
		if (RoadMap)
		{
			const CSRoad::FRoadMapChanges MapChanges = RoadMap->ChangesSince(Dirty.SeenRoadMap);
			Dirty.SeenRoadMap = MapChanges.Serial;
			bMapEvery = MapChanges.bAll;
			TSet<FIntPoint> MapTiles;
			for (const FBox2D& Box : MapChanges.Boxes)
			{
				// The listed tiles in it (Max inclusive, as TilesAround gives it), by whichever is fewer to go through.
				const FIntRect Reached = TilesAround(Box, CSCity::GroundTileMargin + CSCity::GroundRoadHalfWidthMax);
				auto Within = [&Reached](const FIntPoint& Key) { return Key.X >= Reached.Min.X && Key.X <= Reached.Max.X && Key.Y >= Reached.Min.Y && Key.Y <= Reached.Max.Y; };
				const int64 Area = int64(Reached.Max.X - Reached.Min.X + 1) * int64(Reached.Max.Y - Reached.Min.Y + 1);
				if (Area > int64(Listed.Num()))
				{
					for (const FIntPoint& Key : Listed) if (Within(Key)) MapTiles.Add(Key);
					continue;
				}
				for (int32 Y = Reached.Min.Y; Y <= Reached.Max.Y; Y++) for (int32 X = Reached.Min.X; X <= Reached.Max.X; X++) if (Listed.Contains(FIntPoint(X, Y))) MapTiles.Add(FIntPoint(X, Y));
			}
			RoadTilesChanged.Append(MapTiles);
			Dirty.RoadMapTilesSinceMark.Append(MapTiles);
		}
		const TArray<FBox2D> Changes = MoveTemp(GroundFieldBoxes);
		GroundFieldBoxes.Reset();
		const bool bAll = Dirty.bAll || bEvery || bMapEvery || Dirty.GroundSeed != GroundSeed || Dirty.PropSeed != PropSeed || Dirty.Field.Get() != Field;
		// What a tile reads reaches its margin past it, its props' further.
		const double Reach = FMath::Max(CSCity::GroundTileMargin, PropReach);
		for (const FIntPoint& Key : Listed)
		{
			const bool bNever = !GroundTiles.Contains(Key) && !PendingGroundTiles.Contains(Key) && !Dirty.Scanning.Contains(Key);
			if (bNever) Dirty.Table.Release(Key);
			if (bAll || bNever || RoadTilesChanged.Contains(Key) || CSRoadNetworkActor_Reaches(CSRoadNetworkActor_GroundTileBox(Key, TileCm).ExpandBy(Reach), Changes)) Candidates.Add(Key);
		}
		Dirty.bAll = false;
		Dirty.GroundSeed = GroundSeed;
		Dirty.PropSeed = PropSeed;
		Dirty.Field = Field;
		Dirty.Looked = Candidates.Num();
		// CityEditGpu wave 6 G6. Tests: every tile looked at since MarkGroundForTest.
		Dirty.LookedSinceMark.Append(Candidates);
		Dirty.WritesSinceMark++;
	}

	// Gone: the tiles no longer listed.
	int32 Removed = 0;
	for (auto It = GroundTiles.CreateIterator(); It && !PropsOnly; ++It)
	{
		if (Listed.Contains(It.Key())) continue;
		CSCity::ReleaseFacade(It.Value().Ground, It.Value().Gpu);
		CSCity::ReleaseFacade(It.Value().Props, It.Value().PropGpu);
		GroundMeshes->Remove(It.Key());
		Dirty.Table.Release(It.Key());
		It.RemoveCurrent();
		Removed++;
	}
	for (auto It = PendingGroundTiles.CreateIterator(); It; ++It)
	{
		if (Listed.Contains(*It)) continue;
		Dirty.Pending.Remove(*It);
		It.RemoveCurrent();
	}
	bGroundTilesListed = true;

	// The scan (CSCityGpuDirty.h): the candidates' fingerprints on the GPU, from the copies this write took; its list lands with the city's GPU
	// writes (GroundScanLanded), which write what changed.
	if (Candidates.Num() > 0)
	{
		CSCity::FGpuDirtyScanDesc Desc;
		Desc.Candidates.Reserve(Candidates.Num());
		for (const FIntPoint& Key : Candidates)
		{
			bool bFresh = false;
			const int32 Slot = Dirty.Table.Acquire(Key, bFresh);
			Desc.Candidates.Add({ Key, Slot, bFresh });
			Dirty.Scanning.FindOrAdd(Key)++;
		}
		Desc.LaneMask = PropsOnly ? 1u << uint32(CSCity::EGroundLane::Props) : (1u << uint32(CSCity::GroundLanes)) - 1u;
		CSCity::FGroundFingerprintInputs In;
		In.TileCm = TileCm;
		In.Inputs = Inputs;
		In.Terraces = Cells;
		In.Field = Field ? Field->GpuField() : TSharedPtr<CSCity::FFacadeFieldGpu>();
		In.PropField = Field ? Field->PropField() : TSharedPtr<CSCity::FPropFieldGpu>();
		In.PropReach = PropReach;
		In.GroundSeed = GroundSeed;
		In.PropSeed = PropSeed;
		// CityEditGpu C3 (P2): the roads as the writes take them, from the map. Wave 11 T: with the enclosures they bind.
		In.RoadMap = Write->RoadMap;
		In.Enclosure = Write->Enclosure;
		In.LotShapes = Write->LotShapes;
		Desc.AddPass = [In](FRDGBuilder& GraphBuilder, TConstArrayView<CSCity::FGpuDirtyCandidate> Scanned, const CSCity::FGpuDirtyPassBuffers& Buffers)
		{
			CSCity::AddGroundFingerprintPass(GraphBuilder, In, Scanned, Buffers);
		};
		Desc.Landed = [Self = TWeakObjectPtr<ACSRoadNetworkActor>(this), Write, Id = Dirty.Id, bPropsOnly = PropsOnly != nullptr](CSCity::FGpuDirtyResult&& Result)
		{
			if (ACSRoadNetworkActor* This = Self.Get()) This->GroundScanLanded(MoveTemp(Result), Write, Id, bPropsOnly);
		};
		CSCity::StartGpuDirtyScan(Dirty.Table, MoveTemp(Desc));
	}

	// What the scans before found changed and none on its way looks at again: written now, nearest the camera first, a batch at most.
	GroundTilesRebuilt = PropsOnly ? 0 : Removed;
	GroundPropTilesRebuilt = 0;
	const int32 Pending = WriteGroundPending(*Write, PropsOnly != nullptr);
	const FString Enclosed = Listed.Num() > Painted.Num() ? FString::Printf(TEXT(" and %d more under the enclosures and bands"), Listed.Num() - Painted.Num()) : FString();
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: %d ground tiles of %.0f m where the height map is painted%s, %d looked at again on the GPU, %d written, %d with props written%s, %d pending; %.1f ms"), *GetName(), Painted.Num(), TileCm * 0.01,
		*Enclosed, Candidates.Num(), GroundTilesRebuilt, GroundPropTilesRebuilt, PropsOnly ? TEXT(" (a prop stroke's)") : TEXT(""), Pending, (FPlatformTime::Seconds() - StartTime) * 1000.0);
	return Pending;
}

void ACSRoadNetworkActor::GroundScanLanded(CSCity::FGpuDirtyResult&& Result, const TSharedRef<FCSRoadGroundWrite>& Write, uint32 DirtyId, bool bPropsOnly)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GroundScanLanded);
	if (!GroundDirty || GroundDirty->Id != DirtyId) return;
	FCSRoadGroundDirty& Dirty = *GroundDirty;
	for (const CSCity::FGpuDirtyCandidate& Candidate : Result.Candidates)
	{
		int32* Count = Dirty.Scanning.Find(Candidate.Key);
		if (Count && --*Count <= 0) Dirty.Scanning.Remove(Candidate.Key);
	}
	if (Result.Generation != Dirty.Table.Generation() || !bBuildGround) return;
	// What changed: the tiles still listed, to be written (their props with their ground: the props' fingerprints take the ground's in).
	if (!bPropsOnly) Dirty.LastDirty.Reset();
	const uint32 GroundLane = 1u << uint32(CSCity::EGroundLane::Ground);
	const uint32 PropLane = 1u << uint32(CSCity::EGroundLane::Props);
	int32 Found = 0;
	for (const CSCity::FGpuDirtyEntry& Entry : Result.Dirty)
	{
		if (!Result.Candidates.IsValidIndex(Entry.Candidate)) continue;
		const FIntPoint Key = Result.Candidates[Entry.Candidate].Key;
		if (!Dirty.Listed.Contains(Key))
		{
			if (!GroundTiles.Contains(Key)) Dirty.Table.Release(Key);
			continue;
		}
		const bool bGround = !bPropsOnly && (Entry.Mask & GroundLane) != 0;
		const bool bProps = (Entry.Mask & PropLane) != 0;
		if (!bGround && !bProps) continue;
		FCSRoadGroundPending& What = Dirty.Pending.FindOrAdd(Key);
		What.bGround |= bGround;
		What.bProps |= bProps;
		What.Low = int16(int32(Entry.Payload.X));
		What.High = int16(int32(Entry.Payload.Y));
		if (bGround) What.GroundPrint = Entry.Fingerprints[int32(CSCity::EGroundLane::Ground)];
		if (bProps) What.PropPrint = Entry.Fingerprints[int32(CSCity::EGroundLane::Props)];
		PendingGroundTiles.Add(Key);
		if (bGround) Dirty.LastDirty.Add(Key);
		Found++;
	}
	const int32 GroundBefore = GroundTilesRebuilt;
	const int32 PropsBefore = GroundPropTilesRebuilt;
	const int32 Pending = WriteGroundPending(*Write, bPropsOnly);
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: the GPU found %d of %d ground tiles changed%s; %d written, %d with props, %d pending"), *GetName(), Found, Result.Candidates.Num(), Result.bRead ? TEXT("") : TEXT(" (not read back: all taken)"),
		GroundTilesRebuilt - GroundBefore, GroundPropTilesRebuilt - PropsBefore, Pending);
	// The rest the next build writes.
	if (Pending > 0 && !IsUpdatePending())
	{
		bPendingOnly = true;
		RequestUpdate();
	}
}

void ACSRoadNetworkActor::WatchGroundEnclosure()
{
	if (!GroundDirty || !GroundDirty->Enclosure) return;
	FCSRoadGroundDirty& Dirty = *GroundDirty;
	const TSharedRef<FCSRoadNetworkActor_EnclosureWatch> Watch = MakeShared<FCSRoadNetworkActor_EnclosureWatch>();
	Watch->Gpu = Dirty.EnclosureWatch;
	Watch->Enclosure = Dirty.Enclosure;
	// Told apart by its address alone: the watch holds it till it has landed.
	Watch->OnLanded = [Self = TWeakObjectPtr<ACSRoadNetworkActor>(this), Id = Dirty.Id, Enclosure = Dirty.Enclosure.Get()]()
	{
		if (ACSRoadNetworkActor* This = Self.Get()) This->GroundEnclosureLanded(Id, Enclosure);
	};
	CSCity::AddGpuWrite(Watch);
}

void ACSRoadNetworkActor::GroundEnclosureLanded(uint32 DirtyId, const CSCity::FGroundEnclosureGpu* Enclosure)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GroundEnclosureLanded);
	if (!GroundDirty || GroundDirty->Id != DirtyId) return;
	FCSRoadGroundDirty& Dirty = *GroundDirty;
	// Made again or gone since: the one there is now, if any, watched instead (no watch was started for it while this one was on its way).
	if (Dirty.Enclosure.Get() != Enclosure)
	{
		if (Dirty.Enclosure && Dirty.EnclosureWatch->InFlight == 0 && Dirty.Enclosure->HasPending()) WatchGroundEnclosure();
		return;
	}
	// What came back, in order. One not read, or a first after others (reads lost, another map), says nothing of what changed: every tile is
	// looked at. An enclosure's first is none of that: the write that made it had every tile looked at (its seed another), what came of its
	// first update bound.
	const TArray<CSCity::FGroundEnclosureLanded> Landed = Dirty.Enclosure->TakeLanded(false);
	if (Landed.Num() == 0)
	{
		if (Dirty.EnclosureWatch->InFlight == 0 && Dirty.Enclosure->HasPending()) WatchGroundEnclosure();
		return;
	}
	bool bAll = false;
	FBox2D Flips(ForceInit);
	const CSCity::FGroundEnclosureLanded* Last = nullptr;
	for (const CSCity::FGroundEnclosureLanded& One : Landed)
	{
		const bool bExpected = One.bFirst && Dirty.EnclosureLandings == 0;
		if (!One.bRead || (One.bFirst && !bExpected)) bAll = true;
		Dirty.EnclosureLandings++;
		if (!One.bRead) continue;
		if (!bExpected && One.Flips.bIsValid) Flips += One.Flips;
		Last = &One;
	}
	// The boxes the ground is listed over, as the last one read tells them (none read: those there were): each outside's rims (where the
	// enclosures lie; every rim in one box past the most the block holds), and with a band each band road's, widened by it and by the margin a
	// tile reads past itself.
	TArray<FBox2D> Boxes = Dirty.EnclosureBoxes;
	const double Band = double(Dirty.Enclosure->GetBand());
	if (Last)
	{
		Boxes.Reset();
		const bool bFacesPast = Last->Stats[CSCity::GroundEnclosureStat::FacesPast] > 0u;
		if (bFacesPast && Last->Rimmed.bIsValid) Boxes.Add(Last->Rimmed);
		if (!bFacesPast) Boxes.Append(Last->Faces);
		const bool bBandsPast = Last->Stats[CSCity::GroundEnclosureStat::BandsPast] > 0u;
		const double Widen = Band + CSCity::GroundTileMargin;
		if (Band > 0.0 && bBandsPast && Last->Banded.bIsValid) Boxes.Add(Last->Banded.ExpandBy(Widen));
		if (Band > 0.0 && !bBandsPast) for (const FBox2D& Box : Last->Bands) Boxes.Add(Box.ExpandBy(Widen));
	}
	const bool bBoxes = !CSRoadNetworkActor_SameBoxes(Boxes, Dirty.EnclosureBoxes);
	Dirty.EnclosureBoxes = MoveTemp(Boxes);
	Dirty.bAll |= bAll;
	// The flips, widened by the band, are looked at again by the next write (as the field's changes are: FieldChanged); a great many boxes as
	// one round them all.
	const bool bFlips = Flips.bIsValid && bBatchBuildings && bBuildGround;
	if (bFlips) AddGroundChange(Flips.ExpandBy(Band));
	// Those come since: watched in turn.
	if (Dirty.EnclosureWatch->InFlight == 0 && Dirty.Enclosure->HasPending()) WatchGroundEnclosure();
	const FString FlipsNote = bFlips ? FString::Printf(TEXT(", flips over (%.0f, %.0f) - (%.0f, %.0f)"), Flips.Min.X, Flips.Min.Y, Flips.Max.X, Flips.Max.Y) : FString();
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: %d enclosure updates landed (%d in all): %d boxes the ground is listed over%s%s%s"), *GetName(), Landed.Num(), Dirty.EnclosureLandings, Dirty.EnclosureBoxes.Num(),
		bBoxes ? TEXT(", changed") : TEXT(""), *FlipsNote, bAll ? TEXT(", every tile to be looked at") : TEXT(""));
	if (!bBoxes && !bFlips && !bAll) return;
	// The ground written again: now, or by the build on its way, which writes it at its end.
	if (bLotsBuilding || !bBuildGround) return;
	WriteGroundAfterLots();
	PendingTiles = (TileState ? TileState->NumPending() : 0) + PendingBuildingTiles;
	if (PendingBuildingTiles > 0 && !IsUpdatePending())
	{
		bPendingOnly = true;
		RequestUpdate();
	}
}

int32 ACSRoadNetworkActor::WriteGroundPending(const FCSRoadGroundWrite& Write, bool bPropsOnly)
{
	if (!GroundDirty || PendingGroundTiles.Num() == 0) return 0;
	FCSRoadGroundDirty& Dirty = *GroundDirty;
	// Those a scan on its way looks at wait for it (its landing writes them).
	TArray<FIntPoint> Keys;
	for (const FIntPoint& Key : PendingGroundTiles) if (!Dirty.Scanning.Contains(Key)) Keys.Add(Key);
	// Not while what the field's brush wrote on the GPU is still on its way back to it: a write would wait for that (as RunUpdate does).
	if (Keys.Num() == 0 || ACSCityFieldActor::IsReadbackPending(GetWorld())) return Keys.Num();
	FVector Camera;
	const bool bCamera = CameraLocation(Camera);
	const FVector2D Focus = bCamera ? FVector2D(Camera) / Write.TileCm : FVector2D::ZeroVector;
	const FVector2D* Nearest = bCamera ? &Focus : nullptr;
	Keys.Sort([Nearest](const FIntPoint& A, const FIntPoint& B) { return FCSTileGrid::Before(A, B, Nearest); });
	int32 Written = 0;
	for (const FIntPoint& Key : Keys)
	{
		const FCSRoadGroundPending* Found = Dirty.Pending.Find(Key);
		FCSRoadGroundPending What;
		if (Found) What = *Found;
		else
		{
			What.bGround = true;
			What.bProps = true;
		}
		if (bPropsOnly && What.bGround) continue;
		if (What.bGround && MaxTilesPerBatch > 0 && Written >= MaxTilesPerBatch) continue;
		// Short of video memory: the tile waits as it is.
		if (What.bGround && VideoMemoryShort(0))
		{
			bWaitingForVideoMemory = true;
			continue;
		}
		WriteGroundTile(Key, What, Write);
		if (!Found && What.bGround) Dirty.WrittenUnlisted++;
		PendingGroundTiles.Remove(Key);
		Dirty.Pending.Remove(Key);
		if (What.bGround)
		{
			Written++;
			GroundTilesRebuilt++;
		}
		if (What.bProps) GroundPropTilesRebuilt++;
	}
	NumGroundTiles = GroundTiles.Num();
	// Left for later: those no scan on its way looks at.
	int32 Left = 0;
	for (const FIntPoint& Key : PendingGroundTiles) Left += Dirty.Scanning.Contains(Key) ? 0 : 1;
	return Left;
}

void ACSRoadNetworkActor::WriteGroundTile(const FIntPoint& Key, const FCSRoadGroundPending& What, const FCSRoadGroundWrite& Write)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GroundTileWrite);
	UCSCityGroundKit* Kit = Write.Kit.Get();
	if (!Kit || !Content) return;
	// Where its mesh goes once its pieces are listed: the tile of its key in the ground's mesh set, found again when that happens.
	CSCity::FGroundMeshSink Sink;
	Sink.Write = [Self = TWeakObjectPtr<ACSRoadNetworkActor>(this), Key](const FVector& Origin, const TArray<TObjectPtr<UMaterialInterface>>& Materials, uint32 Vertices, uint32 Indices, int32 NumSlots,
		TFunction<void(FCSMeshEditContext&)> Edit, TFunction<void(UCSMesh*)> Written)
	{
		ACSRoadNetworkActor* This = Self.Get();
		FCSMeshTile* Tile = This && This->GroundMeshes && This->GroundTiles.Contains(Key) ? This->GroundMeshes->Ensure(Key) : nullptr;
		if (!Tile) return false;
		UCSMeshRenderComponent* Component = Tile->Component;
		// Its pieces are relative to the tile's middle.
		if (!Component->GetComponentLocation().Equals(Origin, 0.01) || !Component->GetComponentQuat().Equals(FQuat::Identity, 1e-6)) Component->SetWorldLocationAndRotation(Origin, FQuat::Identity);
		Component->MeshMaterial = Materials.Num() > 0 ? Materials[0].Get() : nullptr;
		// Drawn by the component once it has landed, in place of the last one or of its bake; a write still on its way is
		// left to land, and this goes into a new mesh. How much of it there is is the GPU's to say.
		return Component->WriteAsync(Materials, Vertices, Indices, NumSlots, MoveTemp(Edit), MoveTemp(Written), /*bSupersede*/ true) == CSMeshWrite::EResult::Queued;
	};
	Sink.Clear = [Self = TWeakObjectPtr<ACSRoadNetworkActor>(this), Key]()
	{
		if (ACSRoadNetworkActor* This = Self.Get(); This && This->GroundMeshes) This->GroundMeshes->Remove(Key);
	};
	// What its passes read: its slices of the inputs kept on the GPU, and the terrace cells of its window, every one (CSCityGroundFingerprint.h),
	// their range as the scan found it (for its bounds).
	CSCity::FGroundTile Input;
	Input.Min = FVector2D(Key.X * Write.TileCm, Key.Y * Write.TileCm);
	Input.Size = Write.TileCm;
	if (Write.Terraced.IsValid())
	{
		Input.TerraceStep = Write.TerraceStep;
		Input.Terraces = Write.Terraces;
		CSCity::GroundTileWindow(Key, Write.TileCm, Input.TerraceWindow.First, Input.TerraceWindow.Size);
		Input.TerraceWindow.Low = What.Low;
		Input.TerraceWindow.High = What.High;
	}
	Input.Inputs = Write.Inputs;
	Input.InputsKey = Key;
	// CityEditGpu C3 (P2): its roads made from the road map when it is written, with the room the network's writes found they need.
	Input.RoadMap = Write.RoadMap;
	Input.RoadRoom = Write.RoadRoom ? Write.RoadRoom->Get() : FUintVector2(0u, 0u);
	Input.RoadRoomSink = Write.RoadRoom;
	// CityEditGpu wave 11 T: and the enclosures the scan hashed them with. CityEditGpu item 15: and the plots' ground floors, for its props.
	Input.Enclosure = Write.Enclosure;
	Input.LotShapes = Write.LotShapes;
	FCSCityGroundTile& Tile = GroundTiles.FindOrAdd(Key);
	if (What.bGround)
	{
		// Found again by its key when it lands: the tiles' map may have moved it.
		CSCity::WriteGround(*Content, Content->GetRootComponent(), FString::Printf(TEXT("GroundTile_%d_%d"), Key.X, Key.Y), *Kit, Input, [Self = TWeakObjectPtr<ACSRoadNetworkActor>(this), Key]() -> TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>*
		{
			FCSCityGroundTile* Found = Self.IsValid() ? Self->GroundTiles.Find(Key) : nullptr;
			return Found ? &Found->Ground : nullptr;
		}, MoveTemp(Sink), Tile.Gpu);
		Tile.Hash = What.GroundPrint;
	}
	if (What.bProps)
	{
		// A job of their own (CSCityGroundPropsWrite.h), on the same inputs; without a set, none.
		if (Write.bProps)
		{
			CSCity::WriteGroundProps(*Content, Content->GetRootComponent(), FString::Printf(TEXT("GroundProps_%d_%d"), Key.X, Key.Y), Write.PropTable, Input, [Self = TWeakObjectPtr<ACSRoadNetworkActor>(this), Key]() -> TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>*
			{
				FCSCityGroundTile* Found = Self.IsValid() ? Self->GroundTiles.Find(Key) : nullptr;
				return Found ? &Found->Props : nullptr;
			}, Tile.PropGpu);
		}
		else CSCity::ReleaseFacade(Tile.Props, Tile.PropGpu);
		Tile.PropHash = What.PropPrint;
	}
}

bool ACSRoadNetworkActor::GroundTileInputsForTest(const FIntPoint& Key, bool bResident, CSCity::FGroundTile& Out) const
{
	Out = CSCity::FGroundTile();
	if (!GroundCache || !GroundInputs || !GroundInputs->Written || !GroundTiles.Contains(Key)) return false;
	const FCSRoadGroundCache& Cache = *GroundCache;
	const double TileCm = Cache.TileCm;
	const FVector2D Min(Key.X * TileCm, Key.Y * TileCm);
	const FBox2D Over(Min, Min + FVector2D(TileCm));
	const FBox2D Round = Over.ExpandBy(CSCity::GroundTileMargin);
	// CityEditGpu C3 (P2): the roads either way the road map's rows (CSCityGroundRoads.h), from the map the last write took (wave 11 T: with
	// its enclosures).
	ON_SCOPE_EXIT
	{
		if (!GroundDirty || !GroundDirty->Write) return;
		Out.RoadMap = GroundDirty->Write->RoadMap;
		Out.Enclosure = GroundDirty->Write->Enclosure;
	};
	if (bResident)
	{
		// As the last write took it (WriteGroundTiles): the cells' window round it, and its slices of the sets kept on the GPU.
		const ACSCityFieldActor* Field = ACSCityFieldActor::Find(GetWorld());
		const ACSCityFieldActor* Terraced = Field && Field->HasTerraces() ? Field : nullptr;
		Out.Min = Min;
		Out.Size = TileCm;
		if (Terraced)
		{
			Out.TerraceStep = double(Terraced->TerraceStep);
			Out.Terraces = Terraced->GpuTerraces();
			CSCity::GroundTileWindow(Key, TileCm, Out.TerraceWindow.First, Out.TerraceWindow.Size);
		}
		Out.Inputs = GroundInputs->Written;
		Out.InputsKey = Key;
		return true;
	}
	// As the write gathered it before CityEditGpu G2: the outlines' edges, the cells and the paths round it (GroundTerracesAndPaths); the plots
	// round it, in the order of what stands (by building tile, row by row: CityEditGpu wave 6 G6) and then what the city keeps.
	CSCity::GroundTerracesAndPaths(CSCity::GatherGroundTerraces(GetWorld()), Round, Out);
	Out.Min = Min;
	Out.Size = TileCm;
	auto Takes = [&Key](const FIntRect& Rect) { return Key.X >= Rect.Min.X && Key.X <= Rect.Max.X && Key.Y >= Rect.Min.Y && Key.Y <= Rect.Max.Y; };
	// CityEditGpu wave 6 G6: the plots by building tile, the tiles row by row (as the plots' set keeps them), then what the city keeps.
	const double LotReach = CSCity::GroundLotReach;
	auto AddLot = [&](const CSCity::FGroundLot& Lot)
	{
		if (Takes(CSCity::GroundLotTiles(Lot, LotReach, TileCm))) Out.Lots.Add(Lot);
	};
	if (LotState)
	{
		TArray<FIntPoint> Tiles;
		LotState->TileLots.GetKeys(Tiles);
		Tiles.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
		TArray<CSCity::FGroundLot> Ground;
		for (const FIntPoint& Tile : Tiles)
		{
			Ground.Reset();
			GroundLotsOf(Tile, LotState->TileLots[Tile], Ground);
			for (const CSCity::FGroundLot& Lot : Ground) AddLot(Lot);
		}
	}
	for (const TArray<FVector2D>& Plot : Cache.Reserved) AddLot(CSRoadNetworkActor_ReservedLot(Plot));
	return true;
}

TArray<FUintVector4> ACSRoadNetworkActor::BuildingShapesForTest() const
{
	return BuildingShapes ? BuildingShapes->ReadForTest() : TArray<FUintVector4>();
}

TArray<int32> ACSRoadNetworkActor::GroundInputUploadsForTest() const
{
	TArray<int32> Out;
	Out.Init(0, CSCity::GroundInputKinds);
	if (GroundInputs) for (int32 Kind = 0; Kind < CSCity::GroundInputKinds; Kind++) Out[Kind] = GroundInputs->Resident.Uploads[Kind];
	return Out;
}

TArray<FIntPoint> ACSRoadNetworkActor::GroundDirtyTilesForTest() const
{
	return GroundDirty ? GroundDirty->LastDirty : TArray<FIntPoint>();
}

int32 ACSRoadNetworkActor::GroundWrittenUnlistedForTest() const
{
	return GroundDirty ? GroundDirty->WrittenUnlisted : 0;
}

bool ACSRoadNetworkActor::IsGroundScanPendingForTest() const
{
	return GroundDirty && GroundDirty->Scanning.Num() > 0;
}

CSCity::FGroundRoadUpdateStats ACSRoadNetworkActor::GroundSetStatsForTest(int32 Kind) const
{
	return GroundInputs && Kind >= 0 && Kind < CSCity::GroundInputKinds ? GroundInputs->Resident.Stats[Kind] : CSCity::FGroundRoadUpdateStats();
}

void ACSRoadNetworkActor::MarkGroundForTest()
{
	if (GroundInputs) GroundInputs->Resident.MarkForTest();
	if (!GroundDirty) return;
	GroundDirty->LookedSinceMark.Reset();
	GroundDirty->RoadMapTilesSinceMark.Reset();
	GroundDirty->WritesSinceMark = 0;
}

int32 ACSRoadNetworkActor::GroundWritesSinceMarkForTest() const
{
	return GroundDirty ? GroundDirty->WritesSinceMark : 0;
}

bool ACSRoadNetworkActor::GroundRoadRowsForTest(const FIntPoint& Key, CSCity::FGroundRoadRowsRead& OutGpu, CSCity::FGroundRoadRowsRead* OutCpu) const
{
	OutGpu = CSCity::FGroundRoadRowsRead();
	if (OutCpu) *OutCpu = CSCity::FGroundRoadRowsRead();
	if (!RoadMap) return false;
	// As the tile's write takes them (WriteGroundTile, FGroundGpuInputs::MakeRoadRows): its middle, its size.
	const double TileCm = GroundTileCm();
	const FVector2D Middle = CSCity::GroundTileMiddle(Key, TileCm);
	// CityEditGpu wave 11 T: with the enclosures the writes bind (none: as before); the twin's made from the same mirror.
	TSharedPtr<CSCity::FGroundEnclosureGpu, ESPMode::ThreadSafe> Enclosure;
	if (GroundDirty) Enclosure = GroundDirty->Enclosure;
	OutGpu = CSCity::ReadGroundRoadRowsForTest(RoadMap->GetData(), Middle, TileCm, FUintVector2(CSCity::GroundRoadRowsMax, CSCity::GroundRoadRowsMax), Enclosure);
	if (!OutCpu || !RoadMap->CatchUpMirror()) return true;
	CSCity::FGroundEnclosureCpu Twin;
	if (Enclosure)
	{
		Twin.Band = Enclosure->GetBand();
		Twin.Build(RoadMap->GetMirror());
	}
	*OutCpu = CSCity::GroundRoadRowsCpu(RoadMap->GetMirror(), Middle, TileCm, Enclosure ? &Twin : nullptr);
	return true;
}

TSet<FIntPoint> ACSRoadNetworkActor::GroundRoadMapTilesSinceMarkForTest() const
{
	return GroundDirty ? GroundDirty->RoadMapTilesSinceMark : TSet<FIntPoint>();
}

uint64 ACSRoadNetworkActor::GroundSeenRoadMapForTest() const
{
	return GroundDirty ? GroundDirty->SeenRoadMap : 0u;
}

TArray<FBox2D> ACSRoadNetworkActor::GroundEnclosureBoxesForTest() const
{
	return GroundDirty ? GroundDirty->EnclosureBoxes : TArray<FBox2D>();
}

int32 ACSRoadNetworkActor::GroundEnclosureLandingsForTest() const
{
	return GroundDirty ? GroundDirty->EnclosureLandings : 0;
}

TSet<FIntPoint> ACSRoadNetworkActor::GroundListedTilesForTest() const
{
	return GroundDirty ? GroundDirty->Listed : TSet<FIntPoint>();
}

bool ACSRoadNetworkActor::IsGroundEnclosurePendingForTest() const
{
	return GroundDirty && GroundDirty->Enclosure && (GroundDirty->Enclosure->HasPending() || GroundDirty->EnclosureWatch->InFlight > 0);
}

CSCity::FGroundRoadUpdateStats ACSRoadNetworkActor::GroundSetTotalsForTest(int32 Kind, TSet<FIntPoint>* OutTouched) const
{
	const bool bKind = GroundInputs && Kind >= 0 && Kind < CSCity::GroundInputKinds;
	if (OutTouched) *OutTouched = bKind ? GroundInputs->Resident.TotalTouched[Kind] : TSet<FIntPoint>();
	return bKind ? GroundInputs->Resident.Totals[Kind] : CSCity::FGroundRoadUpdateStats();
}

TSet<FIntPoint> ACSRoadNetworkActor::GroundLookedAtSinceMarkForTest() const
{
	return GroundDirty ? GroundDirty->LookedSinceMark : TSet<FIntPoint>();
}

bool ACSRoadNetworkActor::GroundIndexForTest(int32 Kind, TMap<FIntPoint, TArray<uint32>>& OutCpu, TMap<FIntPoint, TArray<uint32>>& OutGpu) const
{
	OutCpu.Reset();
	OutGpu.Reset();
	if (!GroundInputs || Kind < 0 || Kind >= CSCity::GroundInputKinds) return false;
	return GroundInputs->Resident.IndexForTest(CSCity::EGroundInput(Kind), OutCpu, OutGpu);
}

bool ACSRoadNetworkActor::GroundHeightAt(const FVector2D& World, double& OutHeight) const
{
	// The ground is the height map (CSCityGround.h): its level there, where it has one.
	if (!bBuildGround) return false;
	const ACSCityFieldActor* Field = ACSCityFieldActor::Find(GetWorld());
	float Top = 0.0f;
	if (Field && Field->TerraceAt(World, Top))
	{
		OutHeight = double(Top);
		return true;
	}
	// CityEditGpu wave 11 T: else level 0 where the enclosures the writes bind take it, as the point's tile's rows say (GroundRowsDefaultAt): the
	// CPU's twin from the road map's mirror as it is (no wait; nothing caught up yet, none), made again when the mirror moves on, the rows of
	// the tile last asked about kept.
	if (!GroundDirty || !GroundDirty->Enclosure || !RoadMap) return false;
	FCSRoadGroundDirty& Dirty = *GroundDirty;
	const CSRoad::FRoadMapMirror& Mirror = RoadMap->GetMirror();
	if (Mirror.Serial == 0u) return false;
	const float Band = Dirty.Enclosure->GetBand();
	if (!Dirty.Twin || Dirty.TwinSerial != Mirror.Serial || Dirty.Twin->Band != Band)
	{
		Dirty.Twin = MakeUnique<CSCity::FGroundEnclosureCpu>();
		Dirty.Twin->Band = Band;
		Dirty.Twin->Build(Mirror);
		Dirty.TwinSerial = Mirror.Serial;
		Dirty.TwinTileCm = 0.0;
	}
	const double TileCm = GroundTileCm();
	const FIntPoint Key(FMath::FloorToInt32(World.X / TileCm), FMath::FloorToInt32(World.Y / TileCm));
	const FVector2D Middle = CSCity::GroundTileMiddle(Key, TileCm);
	if (Dirty.TwinTileCm != TileCm || Dirty.TwinKey != Key)
	{
		Dirty.TwinRows = CSCity::GroundRoadRowsCpu(Mirror, Middle, TileCm, Dirty.Twin.Get());
		Dirty.TwinKey = Key;
		Dirty.TwinTileCm = TileCm;
	}
	if (!CSCity::GroundRowsDefaultAt(Dirty.TwinRows, FVector2f(World - Middle), float(TileCm))) return false;
	OutHeight = 0.0;
	return true;
}

namespace
{
// The fill's pieces of road (ACSRoadNetworkActor::FillGroundHeightMap): a driving strip's chord down its middle, the heights at its ends, its
// half width, the step its levels go by, whether it is steep.
struct FCSRoadNetworkActor_FillPiece
{
	FVector2D A;
	FVector2D B;
	double ZA = 0.0;
	double ZB = 0.0;
	double HalfWidth = 0.0;
	double Step = 0.0;
	bool bSteep = false;
};

// How far a point is from a segment (world cm), as the fill measures it (no division by less than a square centimetre).
double CSRoadNetworkActor_SegmentDist(const FVector2D& P, const FVector2D& A, const FVector2D& B)
{
	const FVector2D AB = B - A;
	const double T = FMath::Clamp(FVector2D::DotProduct(P - A, AB) / FMath::Max(AB.SizeSquared(), 1.0), 0.0, 1.0);
	return FVector2D::Distance(P, A + AB * T);
}

// A list sorted, each item once.
void CSRoadNetworkActor_SortUnique(TArray<int32>& List)
{
	List.Sort();
	int32 Kept = 0;
	for (int32 I = 0; I < List.Num(); I++) if (Kept == 0 || List[I] != List[Kept - 1]) List[Kept++] = List[I];
	List.SetNum(Kept);
}

// CityEditGpu wave 11 T (CSCityGround.h): what the fill and the base's paint take, with CSCity.GroundEnclosed, for the cells the ground takes as
// level 0 (CSCityGroundEnclosure.h), and the fill for those of them past the kit's Reach of every piece. The network's outer edges, each with
// what its side is to the ground (GroundFillBorders, from the CPU's twin); and by 32 m bucket over where the enclosures and the bands lie:
// whether a cell of it may lie past Reach at all; whether it lies within an enclosure whole or out of every one, or each cell's own nearest
// edge says (FaceOf); the band edges that may reach it; the pieces its cells take their heights from (those of the nearest ring of buckets
// round it that has any, and of the ring past that). Rings go out 2 km at the most.
struct FCSRoadNetworkActor_FillFar
{
	static constexpr double BucketCm = 3200.0;
	static constexpr int32 Rings = 64;
	// The most buckets there may be (some 23 km square): past it nothing past Reach is painted.
	static constexpr int64 MaxBuckets = int64(1) << 19;

	struct FBucket
	{
		bool bFar = false;
		uint8 Face = 0;                 // 0: out of every enclosure, 1: within one, 2: each cell's nearest edge says
		TArray<int32> Bands;            // the band edges that may reach a cell of it
		TArray<int32> Pieces;           // the pieces its cells take their heights from
	};

	TArray<CSCity::FGroundFillBorder> Edges;
	FIntPoint First = FIntPoint::ZeroValue;
	FIntPoint Size = FIntPoint::ZeroValue;
	TArray<TArray<int32>> EdgesAt;
	TArray<TArray<int32>> PiecesAt;
	TArray<FBucket> Buckets;
	// Where the enclosures and the bands lie (world cm; a band's only where it reaches past Reach).
	FBox2D Box = FBox2D(ForceInit);
	// The cells past Reach given a level.
	std::atomic<int32> Cells { 0 };

	// Made from the road map's mirror, the band (cm) and the fill's pieces, over Over (the cells within Reach of them) and Box: every bucket over
	// Box told what its cells are to the ground (Default), and those a cell of which may lie past Reach the pieces their cells take their
	// heights from. False: nothing to tell (no enclosure, no band), or (bTooBig) too much ground to look through.
	bool Make(const CSRoad::FRoadMapMirror& Mirror, float Band, TConstArrayView<FCSRoadNetworkActor_FillPiece> Pieces, double Reach, const FBox2D& Over, bool& bTooBig)
	{
		bTooBig = false;
		CSCity::FGroundEnclosureCpu Twin;
		Twin.Band = Band;
		Twin.Build(Mirror);
		CSCity::GroundFillBorders(Mirror, Twin, Edges);
		// Each enclosure lies within its outside's rims (a nested part within a bounded face of another part), each band within its width of its
		// edges.
		for (const uint32 Entry : Twin.Rims) Box += Mirror.RoadBox(Entry & ~CSCity::GroundEnclosureReversed);
		for (const CSCity::FGroundFillBorder& Edge : Edges)
		{
			if (Edge.Wide <= 0.0f) continue;
			FBox2D One(ForceInit);
			One += Edge.A;
			One += Edge.B;
			Box += One.ExpandBy(double(Edge.Wide));
		}
		if (!Box.bIsValid || Edges.Num() == 0) return false;
		FBox2D Area = Over;
		Area += Box;
		First = FIntPoint(FMath::FloorToInt32(Area.Min.X / BucketCm), FMath::FloorToInt32(Area.Min.Y / BucketCm));
		Size = FIntPoint(FMath::FloorToInt32(Area.Max.X / BucketCm), FMath::FloorToInt32(Area.Max.Y / BucketCm)) - First + FIntPoint(1, 1);
		if (int64(Size.X) * int64(Size.Y) > MaxBuckets)
		{
			bTooBig = true;
			return false;
		}
		const int32 Count = Size.X * Size.Y;
		EdgesAt.SetNum(Count);
		PiecesAt.SetNum(Count);
		Buckets.SetNum(Count);
		// Each edge in the buckets its box meets, each piece in those its box meets with its half width round it.
		auto List = [this](TArray<TArray<int32>>& Into, const FVector2D& A, const FVector2D& B, double Round, int32 Item)
		{
			const int32 X0 = FMath::Max(FMath::FloorToInt32((FMath::Min(A.X, B.X) - Round) / BucketCm), First.X);
			const int32 Y0 = FMath::Max(FMath::FloorToInt32((FMath::Min(A.Y, B.Y) - Round) / BucketCm), First.Y);
			const int32 X1 = FMath::Min(FMath::FloorToInt32((FMath::Max(A.X, B.X) + Round) / BucketCm), First.X + Size.X - 1);
			const int32 Y1 = FMath::Min(FMath::FloorToInt32((FMath::Max(A.Y, B.Y) + Round) / BucketCm), First.Y + Size.Y - 1);
			for (int32 Y = Y0; Y <= Y1; Y++) for (int32 X = X0; X <= X1; X++) Into[(Y - First.Y) * Size.X + (X - First.X)].Add(Item);
		};
		for (int32 E = 0; E < Edges.Num(); E++) List(EdgesAt, Edges[E].A, Edges[E].B, 0.0, E);
		for (int32 I = 0; I < Pieces.Num(); I++) List(PiecesAt, Pieces[I].A, Pieces[I].B, Pieces[I].HalfWidth, I);

		// The buckets over Box (no cell the ground takes as level 0 lies past it).
		const FIntPoint Lo(FMath::Max(FMath::FloorToInt32(Box.Min.X / BucketCm), First.X), FMath::Max(FMath::FloorToInt32(Box.Min.Y / BucketCm), First.Y));
		const FIntPoint Hi(FMath::Min(FMath::FloorToInt32(Box.Max.X / BucketCm), First.X + Size.X - 1), FMath::Min(FMath::FloorToInt32(Box.Max.Y / BucketCm), First.Y + Size.Y - 1));
		const FIntPoint Span = Hi - Lo + FIntPoint(1, 1);
		if (Span.X <= 0 || Span.Y <= 0) return false;
		// A cell's middle lies within half a diagonal of its bucket's.
		const double HalfDiagonal = BucketCm * 0.7071067811865476 + 1.0;
		const double BandWidth = double(Twin.BandWidth());
		ParallelFor(Span.X * Span.Y, [&](int32 Job)
		{
			const FIntPoint Bucket(Lo.X + Job % Span.X, Lo.Y + Job / Span.X);
			const int32 Index = (Bucket.Y - First.Y) * Size.X + (Bucket.X - First.X);
			FBucket& Out = Buckets[Index];
			const FVector2D Middle((Bucket.X + 0.5) * BucketCm, (Bucket.Y + 0.5) * BucketCm);
			// The nearest piece, as the fill measures (from its sides): the bucket's cells all within Reach of it, none is past.
			double Nearest = TNumericLimits<double>::Max();
			for (int32 R = 0; R <= Rings && Nearest > (R - 1) * BucketCm && !Outside(Bucket, R); R++)
			{
				Ring(Bucket, R, [&](int32 Slot)
				{
					for (const int32 I : PiecesAt[Slot]) Nearest = FMath::Min(Nearest, CSRoadNetworkActor_SegmentDist(Middle, Pieces[I].A, Pieces[I].B) - Pieces[I].HalfWidth);
				});
			}
			Out.bFar = Nearest + HalfDiagonal > Reach;
			Out.Face = FaceOf(Middle, Bucket, Index, HalfDiagonal);
			// The band edges whose width (and half a diagonal) reaches its middle.
			const int32 BandRings = BandWidth > 0.0 ? FMath::Min(FMath::CeilToInt32((BandWidth + HalfDiagonal) / BucketCm), Rings) : -1;
			for (int32 R = 0; R <= BandRings; R++)
			{
				Ring(Bucket, R, [&](int32 Slot)
				{
					for (const int32 E : EdgesAt[Slot]) if (Edges[E].Wide > 0.0f) Out.Bands.Add(E);
				});
			}
			CSRoadNetworkActor_SortUnique(Out.Bands);
			Out.Bands.RemoveAll([&](int32 E) { return CSRoadNetworkActor_SegmentDist(Middle, Edges[E].A, Edges[E].B) > double(Edges[E].Wide) + HalfDiagonal; });
			if (!Out.bFar) return;
			// The pieces of the nearest ring that has any, and of the ring past it, each once, in order.
			int32 Nearer = INDEX_NONE;
			for (int32 R = 0; R <= Rings && (Nearer == INDEX_NONE || R <= Nearer + 1) && !Outside(Bucket, R); R++)
			{
				Ring(Bucket, R, [&](int32 Slot) { Out.Pieces.Append(PiecesAt[Slot]); });
				if (Nearer == INDEX_NONE && Out.Pieces.Num() > 0) Nearer = R;
			}
			CSRoadNetworkActor_SortUnique(Out.Pieces);
		});
		return true;
	}

	// The bucket a point (world cm) is in (INDEX_NONE: off the grid).
	int32 At(const FVector2D& P) const
	{
		const int32 X = FMath::FloorToInt32(P.X / BucketCm) - First.X;
		const int32 Y = FMath::FloorToInt32(P.Y / BucketCm) - First.Y;
		return X >= 0 && Y >= 0 && X < Size.X && Y < Size.Y ? Y * Size.X + X : INDEX_NONE;
	}

	// Whether the ground takes a cell's middle P (in bucket Index) as level 0: within an enclosure, or within a band's width of a band edge. The
	// cheaper tests first: the bucket's, its bands, the cell's nearest edge last.
	bool Default(const FVector2D& P, int32 Index) const
	{
		const FBucket& One = Buckets[Index];
		if (One.Face == 1) return true;
		for (const int32 E : One.Bands) if (CSRoadNetworkActor_SegmentDist(P, Edges[E].A, Edges[E].B) <= double(Edges[E].Wide)) return true;
		if (One.Face != 2) return false;
		const int32 Edge = NearestEdge(P, FIntPoint(First.X + Index % Size.X, First.Y + Index / Size.X));
		return Edge != INDEX_NONE && (Edges[Edge].Code & CSCity::GroundEnclosureCode::Enclosed) != 0u;
	}

private:
	// Whether the ring R buckets round Bucket lies wholly off the grid (and so every ring past it).
	bool Outside(const FIntPoint& Bucket, int32 R) const
	{
		return Bucket.X - R < First.X && Bucket.Y - R < First.Y && Bucket.X + R >= First.X + Size.X && Bucket.Y + R >= First.Y + Size.Y;
	}

	// Each bucket on the grid R buckets round Bucket (Chebyshev).
	template <typename FVisit>
	void Ring(const FIntPoint& Bucket, int32 R, FVisit&& Visit) const
	{
		auto One = [&](int32 X, int32 Y)
		{
			if (X >= First.X && Y >= First.Y && X < First.X + Size.X && Y < First.Y + Size.Y) Visit((Y - First.Y) * Size.X + (X - First.X));
		};
		if (R == 0)
		{
			One(Bucket.X, Bucket.Y);
			return;
		}
		for (int32 X = Bucket.X - R; X <= Bucket.X + R; X++)
		{
			One(X, Bucket.Y - R);
			One(X, Bucket.Y + R);
		}
		for (int32 Y = Bucket.Y - R + 1; Y <= Bucket.Y + R - 1; Y++)
		{
			One(Bucket.X - R, Y);
			One(Bucket.X + R, Y);
		}
	}

	// What a bucket's cells are to the enclosures by the edge nearest each (Default): 1 all within one, 0 all out of every one, 2 each cell's own
	// nearest edge says. No edge through it: its middle's nearest says for all (the way to that edge crossing no other). Edges through it: the
	// edges that may be the nearest of one of its cells say for all where they agree; a cell's nearest is no further from it than the middle's
	// nearest is, the cell no further from the middle than half a diagonal, so those no further from the middle than its nearest and a whole
	// diagonal.
	uint8 FaceOf(const FVector2D& Middle, const FIntPoint& Bucket, int32 Index, double HalfDiagonal) const
	{
		const int32 Nearest = NearestEdge(Middle, Bucket);
		const bool bThrough = EdgesAt[Index].Num() > 0;
		if (Nearest == INDEX_NONE) return bThrough ? 2 : 0;
		const bool bEnclosed = (Edges[Nearest].Code & CSCity::GroundEnclosureCode::Enclosed) != 0u;
		if (!bThrough) return bEnclosed ? 1 : 0;
		const double Within = CSRoadNetworkActor_SegmentDist(Middle, Edges[Nearest].A, Edges[Nearest].B) + 2.0 * HalfDiagonal;
		// What only a ring R out holds lies R - 1 buckets off at the least; past the rings a search goes, each cell's own.
		const int32 Last = FMath::FloorToInt32(Within / BucketCm) + 1;
		if (Last > Rings) return 2;
		bool bMixed = false;
		for (int32 R = 0; R <= Last && !bMixed && !Outside(Bucket, R); R++)
		{
			Ring(Bucket, R, [&](int32 Slot)
			{
				for (const int32 E : EdgesAt[Slot])
				{
					if (bMixed || ((Edges[E].Code & CSCity::GroundEnclosureCode::Enclosed) != 0u) == bEnclosed) continue;
					bMixed = CSRoadNetworkActor_SegmentDist(Middle, Edges[E].A, Edges[E].B) <= Within;
				}
			});
		}
		return bMixed ? 2 : (bEnclosed ? 1 : 0);
	}

	// The edge nearest P (in bucket Bucket), ring by ring until none further out can be nearer: what only a ring R out holds lies R - 1 buckets
	// off at the least. Ties to the lowest edge. INDEX_NONE: none within the rings.
	int32 NearestEdge(const FVector2D& P, const FIntPoint& Bucket) const
	{
		double Best = TNumericLimits<double>::Max();
		int32 Found = INDEX_NONE;
		for (int32 R = 0; R <= Rings && Best > (R - 1) * BucketCm && !Outside(Bucket, R); R++)
		{
			Ring(Bucket, R, [&](int32 Slot)
			{
				for (const int32 E : EdgesAt[Slot])
				{
					const double Dist = CSRoadNetworkActor_SegmentDist(P, Edges[E].A, Edges[E].B);
					if (!(Dist < Best || (Dist == Best && E < Found))) continue;
					Best = Dist;
					Found = E;
				}
			});
		}
		return Found;
	}
};

// The buckets the fill finds the pieces near a cell by (world cm).
constexpr double CSRoadNetworkActor_NearBucketCm = 3200.0;

// The density byte Paint Base From Roads gives a cell a road serves (CityEditGpu_Plan.md item 17): 100 %, a slot's whole width, as a cell with
// nothing painted was built before the user's ruling of 2026-12-14.
constexpr int32 CSRoadNetworkActor_BaseDensity = 100;

// The fill's pieces: the road map's ground roads (CSCity::GroundFillPieces: no bridge, no tunnel), each with the step its levels go by from the
// kit's shape (ACSRoadNetworkActor::FillGroundHeightMap).
void CSRoadNetworkActor_FillPieces(const CSRoad::FRoadMapMirror& Mirror, const CSCity::FGroundKitShape& Shape, TArray<FCSRoadNetworkActor_FillPiece>& Out)
{
	TArray<CSCity::FGroundRoad> Roads;
	CSCity::GroundFillPieces(Mirror, Roads);
	const double Flight = FMath::Max(Shape.StairRise, 1.0);
	for (const CSCity::FGroundRoad& Road : Roads)
	{
		FCSRoadNetworkActor_FillPiece& Piece = Out.AddDefaulted_GetRef();
		Piece.A = FVector2D(Road.A);
		Piece.B = FVector2D(Road.B);
		Piece.ZA = Road.A.Z;
		Piece.ZB = Road.B.Z;
		Piece.HalfWidth = Road.HalfWidth;
		const double Grade = Road.Grade >= 0.0 ? Road.Grade : FMath::Abs(Road.B.Z - Road.A.Z) / FMath::Max(FVector2D::Distance(Piece.A, Piece.B), 1.0);
		Piece.bSteep = Grade >= Shape.StepSlope;
		Piece.Step = Piece.bSteep ? FMath::Max(Shape.LevelStep, FMath::CeilToDouble(Grade * Shape.LevelSpacing / Flight - 0.01) * Flight) : Shape.LevelStep;
	}
}

// Each piece in the buckets (CSRoadNetworkActor_NearBucketCm) its box meets with its half width and Reach (cm) round it, and the box of them
// all: where the cells within Reach of a piece lie.
void CSRoadNetworkActor_FillNear(TConstArrayView<FCSRoadNetworkActor_FillPiece> Pieces, double Reach, TMultiMap<FIntPoint, int32>& Near, FBox2D& Over)
{
	constexpr double BucketCm = CSRoadNetworkActor_NearBucketCm;
	for (int32 Index = 0; Index < Pieces.Num(); Index++)
	{
		const FCSRoadNetworkActor_FillPiece& Piece = Pieces[Index];
		FBox2D Box(ForceInit);
		Box += Piece.A;
		Box += Piece.B;
		Box = Box.ExpandBy(Piece.HalfWidth + Reach);
		Over += Box;
		for (int32 Y = FMath::FloorToInt32(Box.Min.Y / BucketCm); Y <= FMath::FloorToInt32(Box.Max.Y / BucketCm); Y++)
		{
			for (int32 X = FMath::FloorToInt32(Box.Min.X / BucketCm); X <= FMath::FloorToInt32(Box.Max.X / BucketCm); X++) Near.Add(FIntPoint(X, Y), Index);
		}
	}
}
}

void ACSRoadNetworkActor::FillGroundHeightMap()
{
	// CSCityGround.h: the ground is the field's height map, and where nothing is painted there is none. This paints, once, every cell
	// within the kit's Reach of a road that has nothing yet, at the roads' height there to the nearest level; what is painted stays as it is.
	// The roads' heights near a cell, weighed by the inverse fourth power of how far it is from each (a metre at the least, so that under and
	// beside a road its own height counts the most), and what the field's elevation channel raises or lowers there. The levels by it are
	// LevelStep apart; where the roads that count are mostly steep (their grade over StepSlope), the steepest's own: its grade times
	// LevelSpacing, in whole flights, at least LevelStep (17.4). CityEditGpu wave 11 T: with CSCity.GroundEnclosed, only the cells the ground
	// takes as level 0 (in an enclosure or a band, the user's of 2026-12-16), those past Reach from the nearest roads found (2 km out at the most).
	const double StartTime = FPlatformTime::Seconds();
	UWorld* World = GetWorld();
	// CityEditGpu C3 (P2; CSCityGround.h): the roads from the road map's copy on the CPU, caught up first (the button may wait for the GPU), and
	// the kit's shape from the kit: a road map is all it needs.
	const UCSCityGroundKit* Kit = GroundKit ? GroundKit.Get() : UCSCityGroundKit::Default();
	if (!World || !RoadMap || !Kit || !RoadMap->CatchUpMirror())
	{
		LastError = !World ? TEXT("Fill Ground Height Map: no world")
			: !RoadMap ? TEXT("Fill Ground Height Map: build the roads first (they come from the road map)")
			: !Kit ? TEXT("Fill Ground Height Map: no ground kit (and the default one is missing)")
			: TEXT("Fill Ground Height Map: the road map's copy on the CPU did not come back; press it again");
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s"), *GetName(), *LastError);
		return;
	}
	const CSCity::FGroundKitShape Shape = CSCity::GroundKitShape(*Kit);
	TArray<FCSRoadNetworkActor_FillPiece> Pieces;
	CSRoadNetworkActor_FillPieces(RoadMap->GetMirror(), Shape, Pieces);
	if (Pieces.Num() == 0)
	{
		LastError = TEXT("Fill Ground Height Map: no roads");
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s"), *GetName(), *LastError);
		return;
	}
	// The cells within Reach of a piece, and the pieces near each 32 m bucket of them.
	constexpr double BucketCm = CSRoadNetworkActor_NearBucketCm;
	const double Reach = Shape.Reach;
	FBox2D Over(ForceInit);
	TMultiMap<FIntPoint, int32> Near;
	CSRoadNetworkActor_FillNear(Pieces, Reach, Near, Over);
	// CityEditGpu wave 11 T (CSCityGround.h): with CSCity.GroundEnclosed, the cells the ground takes as level 0 and no others (the user's of
	// 2026-12-16: out as far as the band, not to Reach), those past Reach too, within the enclosures and the bands (FCSRoadNetworkActor_FillFar);
	// the cells looked at take them in. Too much ground to look through: within Reach, as without.
	FBox2D Region = Over;
	TUniquePtr<FCSRoadNetworkActor_FillFar> Far;
	bool bOnlyDefault = false;
	if (CSCity::GroundEnclosedOn())
	{
		Far = MakeUnique<FCSRoadNetworkActor_FillFar>();
		bool bTooBig = false;
		if (!Far->Make(RoadMap->GetMirror(), CSRoadNetworkActor_BandCm(GroundBandWidth), Pieces, Reach, Over, bTooBig)) Far.Reset();
		if (bTooBig) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: Fill Ground Height Map: the roads' enclosures and bands span too much ground to look through; painted within Reach of the roads only"), *GetName());
		bOnlyDefault = !bTooBig;
		if (Far) Region += Far->Box;
	}
	if (bOnlyDefault && !Far)
	{
		LastError = TEXT("Fill Ground Height Map: the roads close nothing in and grow no band (GroundBandWidth 0): no ground to paint");
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s"), *GetName(), *LastError);
		return;
	}
	ACSCityFieldActor* Field = ACSCityFieldActor::Find(World);
	if (!Field) Field = World->SpawnActor<ACSCityFieldActor>();
	if (!Field)
	{
		LastError = TEXT("Fill Ground Height Map: no city field, and none could be made");
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s"), *GetName(), *LastError);
		return;
	}
	const FIntPoint First(FMath::FloorToInt32(Region.Min.X / CSCity::TerraceCellCm), FMath::FloorToInt32(Region.Min.Y / CSCity::TerraceCellCm));
	const FIntPoint Last(FMath::FloorToInt32(Region.Max.X / CSCity::TerraceCellCm), FMath::FloorToInt32(Region.Max.Y / CSCity::TerraceCellCm));
	const FIntPoint Size = Last - First + FIntPoint(1, 1);
	TArray<int16> Levels;
	Levels.Init(CSCity::TerraceNone, Size.X * Size.Y);
	const double TerraceStep = FMath::Max(double(Field->TerraceStep), 1.0);
	// CityEditGpu B4 (wave 4 W): the painted cells read through a table every row's thread may read at once (no wait on any of them); the
	// levels go to the GPU, which writes each where its cell has none (ACSCityFieldActor::FillEmptyTerraceCells).
	const TFunction<int16(int32, int32)> PaintedAt = Field->TerraceCellReader();
	ParallelFor(Size.Y, [&](int32 Row)
	{
		const int32 CellY = First.Y + Row;
		TArray<int32, TInlineAllocator<64>> Found;
		FIntPoint Bucket(MAX_int32, MAX_int32);
		for (int32 Column = 0; Column < Size.X; Column++)
		{
			const int32 CellX = First.X + Column;
			if (PaintedAt(CellX, CellY) != CSCity::TerraceNone) continue;
			const FVector2D P((CellX + 0.5) * CSCity::TerraceCellCm, (CellY + 0.5) * CSCity::TerraceCellCm);
			// With the enclosures, the ground's level-0 cells and no others.
			const int32 FarAt = Far ? Far->At(P) : INDEX_NONE;
			if (bOnlyDefault && (FarAt == INDEX_NONE || !Far->Default(P, FarAt))) continue;
			const FIntPoint Here(FMath::FloorToInt32(P.X / BucketCm), FMath::FloorToInt32(P.Y / BucketCm));
			if (Here != Bucket)
			{
				Bucket = Here;
				Found.Reset();
				Near.MultiFind(Here, Found);
			}
			double Sum = 0.0;
			double Weights = 0.0;
			double SteepWeights = 0.0;
			double Strongest = 0.0;
			double SteepStep = Shape.LevelStep;
			for (const int32 Index : Found)
			{
				const FCSRoadNetworkActor_FillPiece& Piece = Pieces[Index];
				const FVector2D AB = Piece.B - Piece.A;
				const double T = FMath::Clamp(FVector2D::DotProduct(P - Piece.A, AB) / FMath::Max(AB.SizeSquared(), 1.0), 0.0, 1.0);
				const double Dist = FVector2D::Distance(P, Piece.A + AB * T) - Piece.HalfWidth;
				if (Dist > Reach) continue;
				const double Weight = 1.0 / FMath::Square(FMath::Square(FMath::Max(Dist, 100.0) * 0.01));
				Sum += Weight * FMath::Lerp(Piece.ZA, Piece.ZB, T);
				Weights += Weight;
				if (!Piece.bSteep) continue;
				SteepWeights += Weight;
				if (Weight <= Strongest) continue;
				Strongest = Weight;
				SteepStep = Piece.Step;
			}
			// CityEditGpu wave 11 T: past Reach of every piece, a cell the ground takes as level 0 (above) weighs the pieces its bucket found
			// nearest, as above but however far (FCSRoadNetworkActor_FillFar).
			if (Weights <= 0.0 && FarAt != INDEX_NONE && Far->Buckets[FarAt].bFar)
			{
				for (const int32 Index : Far->Buckets[FarAt].Pieces)
				{
					const FCSRoadNetworkActor_FillPiece& Piece = Pieces[Index];
					const FVector2D AB = Piece.B - Piece.A;
					const double T = FMath::Clamp(FVector2D::DotProduct(P - Piece.A, AB) / FMath::Max(AB.SizeSquared(), 1.0), 0.0, 1.0);
					const double Dist = FVector2D::Distance(P, Piece.A + AB * T) - Piece.HalfWidth;
					const double Weight = 1.0 / FMath::Square(FMath::Square(FMath::Max(Dist, 100.0) * 0.01));
					Sum += Weight * FMath::Lerp(Piece.ZA, Piece.ZB, T);
					Weights += Weight;
					if (!Piece.bSteep) continue;
					SteepWeights += Weight;
					if (Weight <= Strongest) continue;
					Strongest = Weight;
					SteepStep = Piece.Step;
				}
				if (Weights > 0.0) Far->Cells.fetch_add(1, std::memory_order_relaxed);
			}
			if (Weights <= 0.0) continue;
			const double Step = SteepWeights >= 0.5 * Weights ? SteepStep : Shape.LevelStep;
			// What the field's elevation raises or lowers there goes into the map with it (18.2): from then on only the map counts.
			const double Height = FMath::RoundToDouble((Sum / Weights + double(Field->ElevationAt(P)) * 100.0) / Step) * Step;
			Levels[Row * Size.X + Column] = int16(FMath::Clamp(FMath::RoundToInt32(Height / TerraceStep), MIN_int16 + 1, MAX_int16));
		}
	});
	const int32 Set = Field->FillEmptyTerraceCells(First, Size, Levels);
	if (LastError.StartsWith(TEXT("Fill Ground Height Map"))) LastError.Reset();
	const FString FarNote = Far ? FString::Printf(TEXT(", %d of them past Reach in the enclosures and bands"), Far->Cells.load(std::memory_order_relaxed)) : FString();
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: the ground's height map filled from %d road pieces: %d cells painted (%.0f m2)%s; %.0f ms"), *GetName(), Pieces.Num(), Set,
		Set * FMath::Square(CSCity::TerraceCellCm * 0.01), *FarNote, (FPlatformTime::Seconds() - StartTime) * 1000.0);
}

void ACSRoadNetworkActor::PaintBaseFromRoads()
{
	// CityEditGpu wave 12 (the user's of 2026-12-11, CityEditGpu_Plan.md item 17: where the base lies is painted, the box does not follow the
	// roads; for now painted once from the roads there are, and saved). Since the user's ruling of 2026-12-14 (a cell with nothing painted has
	// no base: CSCityLotsGpu.h, PaintedOnly) the other way round: the cells FillGroundHeightMap paints with CSCity.GroundEnclosed on (in an area
	// the roads close in or in a band, the user's of 2026-12-16; the enclosures made here whatever the switch says) take density 100 over the
	// cells the base is laid out over, those past them none, the base laid out again there.
	const double StartTime = FPlatformTime::Seconds();
	BaseCellsPainted = 0;
	UWorld* World = GetWorld();
	const UCSCityGroundKit* Kit = GroundKit ? GroundKit.Get() : UCSCityGroundKit::Default();
	const FBox2D Box = CSRoadNetworkActor_BaseBoxWorld(Lots.BaseArea, GetActorTransform());
	if (!World || !Box.bIsValid || !RoadMap || !Kit || !RoadMap->CatchUpMirror())
	{
		LastError = !World ? TEXT("Paint Base From Roads: no world")
			: !Box.bIsValid ? TEXT("Paint Base From Roads: no base box (Lots.BaseArea not set, or of no area)")
			: !RoadMap ? TEXT("Paint Base From Roads: build the roads first (they come from the road map)")
			: !Kit ? TEXT("Paint Base From Roads: no ground kit (and the default one is missing)")
			: TEXT("Paint Base From Roads: the road map's copy on the CPU did not come back; press it again");
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s"), *GetName(), *LastError);
		return;
	}
	const CSCity::FGroundKitShape Shape = CSCity::GroundKitShape(*Kit);
	TArray<FCSRoadNetworkActor_FillPiece> Pieces;
	CSRoadNetworkActor_FillPieces(RoadMap->GetMirror(), Shape, Pieces);
	if (Pieces.Num() == 0)
	{
		LastError = TEXT("Paint Base From Roads: no ground roads");
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s"), *GetName(), *LastError);
		return;
	}
	const double Reach = Shape.Reach;
	FBox2D Over(ForceInit);
	TMultiMap<FIntPoint, int32> Near;
	CSRoadNetworkActor_FillNear(Pieces, Reach, Near, Over);
	FCSRoadNetworkActor_FillFar Far;
	bool bTooBig = false;
	const bool bFar = Far.Make(RoadMap->GetMirror(), CSRoadNetworkActor_BandCm(GroundBandWidth), Pieces, Reach, Over, bTooBig);
	// Without the enclosures their insides would be taken for open land: nothing painted rather.
	if (bTooBig || !bFar)
	{
		LastError = bTooBig ? TEXT("Paint Base From Roads: the roads' enclosures and bands span too much ground to look through; nothing painted")
			: TEXT("Paint Base From Roads: the roads close nothing in and grow no band (GroundBandWidth 0): nothing painted");
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s"), *GetName(), *LastError);
		return;
	}
	ACSCityFieldActor* Field = ACSCityFieldActor::Find(World);
	if (!Field) Field = World->SpawnActor<ACSCityFieldActor>();
	if (!Field)
	{
		LastError = TEXT("Paint Base From Roads: no city field, and none could be made");
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s"), *GetName(), *LastError);
		return;
	}

	// The building cells the base is laid out over, each built (density 100) where the ground takes it as level 0: its box's whole 64 m cells
	// (InteriorRegionOver, relative to the layout's origin, a whole number of 64 m pages: the same cells of the world), past the box by up to a
	// cell; a plot whose middle is in them stands.
	constexpr double CellCm = ACSCityFieldActor::CellCm;
	const FBox2D Cells = CSCity::InteriorRegionOver(Box).Bounds();
	const FIntPoint First = Cells.bIsValid ? FIntPoint(FMath::FloorToInt32(Cells.Min.X / CellCm), FMath::FloorToInt32(Cells.Min.Y / CellCm)) : FIntPoint::ZeroValue;
	const FIntPoint Size = Cells.bIsValid ? FIntPoint(FMath::FloorToInt32(Cells.Max.X / CellCm), FMath::FloorToInt32(Cells.Max.Y / CellCm)) - First : FIntPoint::ZeroValue;
	if (Size.X <= 0 || Size.Y <= 0 || int64(Size.X) * int64(Size.Y) > int64(MAX_int32))
	{
		LastError = TEXT("Paint Base From Roads: the base box is too big to paint at once");
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s"), *GetName(), *LastError);
		return;
	}
	TArray<int16> Words;
	Words.SetNumZeroed(Size.X * Size.Y);
	ParallelFor(Size.Y, [&](int32 Row)
	{
		for (int32 Column = 0; Column < Size.X; Column++)
		{
			const FVector2D P((First.X + Column + 0.5) * CellCm, (First.Y + Row + 0.5) * CellCm);
			const int32 FarAt = Far.At(P);
			if (FarAt != INDEX_NONE && Far.Default(P, FarAt)) Words[Row * Size.X + Column] = int16(CSRoadNetworkActor_BaseDensity);
		}
	});
	BaseCellsPainted = Field->FillEmptyBuildingCells(First, Size, Words);
	if (LastError.StartsWith(TEXT("Paint Base From Roads"))) LastError.Reset();
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: the base painted from %d road pieces over its cells (%.0f, %.0f)-(%.0f, %.0f) m: %d cells given density 100 (%.2f km2); %.0f ms"), *GetName(),
		Pieces.Num(), Cells.Min.X * 0.01, Cells.Min.Y * 0.01, Cells.Max.X * 0.01, Cells.Max.Y * 0.01, BaseCellsPainted, BaseCellsPainted * FMath::Square(CellCm * 0.01) * 1e-6,
		(FPlatformTime::Seconds() - StartTime) * 1000.0);
}

void ACSRoadNetworkActor::ClearBuildingTiles()
{
	ClearGroundTiles();
	// Every page goes with its components and its tiles' whole-mesh instances, the retired ones too (and the unloaded ones are forgotten).
	if (BuildingPages) BuildingPages->Clear();
	BuildingTiles.Reset();
	ResetBuildingShapes();
	UnloadedBuildingPages.Reset();
	SwappingInPages.Reset();
	if (LotState) LotState->Reset();
	BuildingInputs.Reset();
	// CityEditGpu wave 4 L: the plots on the GPU with them; what is on its way lands on nothing, and the next base is laid out afresh.
	LotsGpu.Reset();
	// CityEditGpu P8: what was held for the road map went with them; nothing waits for it.
	bLotsAwaitRoadMap = false;
	NumBuildings = 0;
	NumAirBlocks = 0;
	BuildingTilesRebuilt = 0;
	BuildingTilesLaidOut = 0;
	PendingBuildingTiles = 0;
}
