// The city's ground on the GPU, a tile at a time (Shaders/Private/CSRoad/CSCityGround.usf): the user's height map and nothing else
// (CSCityGround.h). The map is the field's terraces (ACSCityFieldActor): 0.5 m cells, each an absolute height, a whole number of
// TerraceStep, or none. The CPU gives a tile the map's edges round it and the window of its cells in the field's copy of them on the GPU, the
// plots and the paths, and the road map, whose roads' surfaces and outer edges the GPU makes for it;
// the passes fill the tile with the map's levels where it has any, cut at the roads' surfaces, put walls where the levels step and where the
// map's ground stands off a road's edge, stairs where paths cross a step (cut into the higher side, in a walled well) and paving along paths;
// what else stands on the ground is the ground props' (CSCityGroundProps.h), written on their own. The stairs are listed first; then one
// pass counts, the counts come back without waiting, another writes: as the facades do (CSCityGpuWrite.h). The ground itself, its tops and
// the faces where it steps, is not instances but a mesh a tile, one layer, its pieces joined at their vertices, made from the pieces the write lists once it has
// landed (CSCityGround.h). Where the map has nothing there is ground only within the roads' enclosures and bands, at level 0, with
// CSCity.GroundEnclosed (see the rules below); ACSRoadNetworkActor::FillGroundHeightMap paints the map once from the roads.
#pragma once

// ---------------------------------------------------------------------------------------------------------------------
// Rules and history (the plan GroundJoin_Plan.md was folded in here and deleted on 2026-11-12):
//  - The user's rulings, in order (2026-11-11/12): the ground's height comes from the painted height map only (the field's
//    terrace layer, 0.5 m cells, level x TerraceStep, MIN_int16 = not painted): roads, plots, the field's elevation channel
//    and street corners never set it. Not painted = no ground, but within the roads' enclosures and bands (below).
//    No blocks: tops are horizontal, faces vertical, no copings, no skirts, no thickness. And one layer: the pieces the write
//    pass lists are welded on the GPU (50 cm buckets, 0.5 mm, tops one class, faces one class per facing), T-junctions split,
//    fan-triangulated; tops and faces meet in coincident but separate vertices (a hard edge). Do not add any rule that
//    derives a height from roads or plots: change the map, or the fill.
//  - Unpainted ground (the user, 2026-12-07; it changed 2026-11-11's "not painted = no ground"; CityEditGpu wave 11 T, with
//    CSCity.GroundEnclosed, on by default since the user's 2026-12-16): within the roads' enclosures an unpainted cell reads as level 0, height 0
//    (levels are absolute; where the field actor stands plays no part). A point is enclosed when the network's ground roads close it in:
//    it lies in a bounded face of their planar graph, or in the outer face of a part of the network that lies within a bounded face of
//    another part (CSCityGroundEnclosure.h). Bridges, viaducts and tunnels take no part, as they cut no ground; each network encloses on
//    its own. So does a band along each side of a road that is not enclosed (both sides of a road that closes nothing in: a dead end, an
//    open block, a lone road, the user's of 12-07; the outer side of a network's outer ring, its outside's rims, the user's of 12-16):
//    within GroundBandWidth of its outer edge, round at its ends. Painted cells win whatever their level, and the fill paints over the
//    default as over nothing. Elsewhere unpainted is no ground, as before.
//  - The default is the ground's alone: its passes, props and stairs read it through GroundAt (CSCityGroundQuery.ush; each road
//    border's piece carries its side's code and its band's width in the road rows, CSCityGroundRoads.h), the CPU through
//    ACSRoadNetworkActor::GroundHeightAt (the twin's rows, GroundRowsDefaultAt). A band's outer edge is a cut line as a road's outer edge
//    is (the cells refine along it, so the default ends on it); a piece only a band reaches is no road to cut at, wall or measure to. What
//    is painted, and only that, makes the levels' outlines and the map's lines, their squaring and the roads' cut (CSCityTerrace.h,
//    CSCityTerraceCut.h); the map draws no fill for terraces (ACSCityFieldActor), and plots and buildings take an unpainted place as the
//    ground (CitySite, CSCitySite.ush).
//  - Ground tiles: on every painted 64 m page and over the boxes of the network's enclosures (each outside's rims) and bands (each band
//    road's, widened by the band and GroundTileMargin), read back with each enclosure update, whose flips (the roads whose sides or bands
//    changed, or that moved with them) widened by the band have the tiles there looked at again; a tile listed with nothing in it has an
//    empty mesh. Their bounds take level 0 in (GroundTerraceRange).
//  - Roads only cut the ground at their surface's outer edge and, where the ground and the curb differ, put a face along that
//    edge (ground higher: a retaining wall facing the road; road higher: the curb's face down to the ground), split where the
//    curb crosses the ground's height. Faces under a road sink ROAD_SINK below it; where the road is the high side the face's
//    top leans under the road by ROAD_LEAN (10% of its height, at most 1 cm): the CS2 road meshes carry their own outer face
//    at least ~70 cm down, and two coplanar faces z-fight.
//  - ACSRoadNetworkActor::FillGroundHeightMap paints only unpainted cells within the kit's Reach of a road (under roads too):
//    the roads' heights weighted by 1/d^4 (d >= 1 m) plus the field's elevation channel, rounded to LevelStep, or to a steep
//    road's own step (slope x LevelSpacing) where steep roads weigh over half; bridges and tunnels take no part. Test levels
//    regenerated by script need the button pressed once. With CSCity.GroundEnclosed it paints the cells the ground takes as level 0 and
//    no others (the user's, 2026-12-16: the fill goes as far out as the band, not to Reach): every unpainted cell within the roads'
//    enclosures and the bands, those beyond Reach from the nearest roads found, ring by ring of 32 m buckets out (2 km at the most),
//    weighted as the rest; a cell within Reach of a road but past its band stays unpainted.
//  - No corner of the map's levels under a right angle (the user, 2026-11-13): the outlines' sharp corners are cut off square to a
//    side where the spike is 3 m across, the piece going to the level beside it and the cells under it moved to match; the painted
//    cells stay (CSCityTerrace.h). CSCity.TerraceSquareCorners 0, set before the level loads, shows them as painted. Where a level's
//    edge meets a road's edge at a slant (the user, 2026-11-23), the roads' stage squares it in the cells, the tip of its acute side cut off
//    square to the road where it stands off the road by a wall (CSCityTerraceCut.h; CSCity.TerraceRoadSquare).
//  - Roads cut terraces, the largest piece kept (the user, 2026-11-22; CSCityTerrace.h has the rule): where a road stands off a terrace by
//    half a step or more and cuts it into pieces, every piece but the largest goes to the level round it, its cells moved as squaring's are
//    (the painted cells stay), and the ground reads them as it reads those. Where a road runs on a level (as the fill paints the ground under it)
//    nothing is cut. This changes only which level cells read as, never a height from the road.
//  - Instances that remain (stairs, path paving) are things on the ground; the ground itself was instanced slabs and walls up to 11-12
//    and that approach is abandoned (the slab/wall modules were deleted). The free ground's planters and cart shops (a 6 m square at a time,
//    by the field's gap style) are retired (the user's ruling of 2026-11-27: the ground props plan's 6b): what stands there is the ground
//    props' (CSCityGroundProps.h), and a field saved with gap styles moves them to prop types when it registers (CSCityFieldActor.h).
//  - The cells (the user's ruling of 2026-11-27, align on 64 m): the city's grid cells, 32 m (CSCity::GridCellCm, CSCityGrid.h; 36 m
//    before), each the root of a quadtree that halves while more than the shader's CUT_LINES lines reach in, down to 25 cm (seven halvings);
//    a tile GridTileCm wide (GroundTileCm), so that its cells lie on the field's 4 m cells and 64 m pages and the tiles on the city's others.
//    A tile's cells are 16 threads each (CSCityGround_CellJobs): 1024 for a 256 m tile.
//  - Where a tile's mesh lives is its owner's business (FGroundMeshSink, since 2026-11-12): the network keeps it as a tile of its
//    ground mesh set (ComputeShaderGenerator's CSTiledMeshSet.h), which bakes it into a Nanite mesh once it has stood (bBakeNanite;
//    full-precision UVs, the mesh being textured by the world) and, when GroundTileSize changes, keeps the old tiles drawn, what
//    stands on them too, until the new ones over them have landed. Its GPU meshes are not counted against GpuMeshBudget.
//  - Pitfalls: UCSMesh::SetWorldBounds wants the component's local box (CalcBounds multiplies by the transform again); two
//    RDG passes must not share one parameter struct (the later AddPass clears what the first needs); a tile's mesh is not
//    welded to its neighbour's (the seam is axis-aligned and exact, no crack seen so far).
//  - Not done: welding across tiles; a face round the painted area's outer rim outside the enclosures (it ends in a zero-thickness edge); cutting
//    level boundaries along straight lines to cut triangles (the fill makes many level edges, refined to 25 cm); levelled /
//    hollowed / self-owned zones and podiums for buildings (a podium is the building's own ground: base = curb + rise,
//    edged by the kit's Plinth/Platform/Stair, not the field's elevation channel).
//  - What a tile reads of the map (CityEditGpu A1, 2026-11-18): its cells are the field's copy on the GPU (ACSCityFieldActor::GpuTerraces,
//    CSCityTerraceGpu.h), read only within the tile's window (its box and GroundTileMargin round it: past it a cell reads as none), no longer
//    a copy of the window uploaded with the tile. CityEditGpu G3: the window is every cell over that box (GroundTileWindow), with nothing summed
//    up on the CPU first (a window with no terrace in it reads as none either way); its levels' range for the tile's bounds is the GPU scan's.
//  - What else a tile reads (CityEditGpu G2, 2026-11-18): the plots, the outlines' edges and the paths are kept on the GPU (the roads' surfaces
//    and outer edges too until CityEditGpu C3's P2 step 4a, 12-04; the road map's rows since (below)), each kind one set for the world with an
//    index by ground tile, changed only where what it is made from changed (by owner since CityEditGpu wave 6 G6: a building tile's plots, a
//    terrace tile's edges, a path; the index written by the GPU; CSCityGroundResident.h). A network's tile (FGroundTile::Inputs) takes its
//    slices of them: a pass packs them, bit for bit as CSCityGround_Inputs packs what the CPU gathered, and the CPU no longer gathers anything
//    for a tile it writes. The CPU's gathering (GatherGroundTerraces, GroundTerracesAndPaths, the network's for the plots) stays for tests and
//    is what the sets are compared with (City.GroundResident); it takes the paths by GroundPathKey and the plots by building tile, row by row,
//    as the sets do.
//  - Which tiles to write (CityEditGpu G3, 2026-11-19; the user's ruling of 2026-11-18, the dirty system is the GPU's): the GPU says. Each
//    network keeps, on the GPU, each tile's last fingerprint of what its passes read and of what its props read (CSCityGroundFingerprint.h;
//    CSCityGpuDirty.h has the table, the scan and the compaction, for any consumer). A write lists the tiles (where the map is painted),
//    makes the inputs on the GPU what they are, and starts a scan of the tiles a change may have reached: those the boxes of the changes since
//    reach (the field's, a terrace's, a path's: FieldChanged), those the plots, paths and edges changed in (their sets kept by owner: wave 6 G6;
//    before it every tile when the plots were laid out again, which with C1 every road dragged beside batch buildings did), those the road map's
//    changes reach (below) and those the terrace tiles that came out different reach (CityEditGpu B4, wave 4 W: CSCityGroundResident.h); every
//    tile when the field cannot say which terrace tiles changed (a new cache of them, another step), when the kit, the tile size, the terrace
//    step, the props' set or the field changed, and when nothing was scanned yet (a load, ground switched on); and any tile never written. A
//    thread group a tile sums its fingerprint, compares it with the table's and lists it if it changed; only the list comes back, without
//    waiting, and the tiles on it are written then (GroundScanLanded), a batch at most, the rest by the next builds. The CPU hashes nothing of a
//    tile, compares nothing (ACSRoadNetworkActor::GroundWrittenUnlistedForTest: no ground written that no list named). Since B4's wiring the
//    outlines are worked out a terrace tile at a time (ACSCityFieldActor, CSCityTerraceTiles.h): a stroke changes only the outlines of the tiles
//    it touched and the ring round them, so it no longer has every tile looked at (it did: 11-19, on L_NCCornerTest a stroke had all 58 tiles
//    looked at and 39 written). A prop stroke scans only its tiles' props.
//  - CityEditGpu B4 (wave 4 W): an outline across a terrace tile's border is a stretch in each tile, ending at one point on the border; the
//    edges there take their ways before and after (FGroundTerraceEdge::Prev, Next) from the stretch that goes on across it, where exactly one
//    ends and one starts there parting the same two levels (GatherGroundTerraces), so that GroundTerraceAt decides a point near the crossing by
//    both edges, as at any corner. A junction or a contact keeps zero ways, as at the whole map's junctions. The pairing takes the two ends
//    being the very same point: since the outlines are the GPU's (CityEditGpu B4, wave 5 X; CSCityTerraceTilesGpu.h) both tiles work a crossing
//    out from the corner it crosses at, so that they are (City.TerraceOutlinesGpu checks it).
//  - The same pieces make the same mesh (CityEditGpu G3): the mesh passes no longer depend on the order the write's atomics list the pieces in
//    (CSCityGround.usf, GROUND_PASS_MESH): a corner welds to the first of its kind at its place by where it is, not by its index; what lies on
//    a side is the same list whatever order it is found in; every triangle slot taken is written. And the stairs are put in order once listed
//    (GroundStairSortCS), since the cells' cuts take them in the list's order. City.GroundResident's one stray triangle (11-19) was the fan's:
//    a sliver piece whose apex came round again left the last of its slots unwritten, holding whatever the buffer held before.
//  - The roads from the road map (CityEditGpu C3, P2, 2026-11-30; CSCityGroundRoads.h; the ground's only roads since step 4, 12-03): a tile's
//    road surfaces and outer edges are made on the GPU from the network's road map (CSRoadMapGpu.h) when the tile is written, in the graph that
//    counts, and kept for the one that writes (the map may change between them; too little room: counted again, twice at most). Every road
//    whose box comes within the tile, GroundTileMargin and its half width (at most GroundRoadHalfWidthMax), 512 a tile at most (more: cut,
//    counted, warned), its strips' quads and its outer edges' pieces at the map's own steps (RoadMapChordPoint), the roads in order of where
//    they are, never of the map's slots. The user's rulings (2026-11-30): bridges and tunnels (ROADMAP_ELEVATED | ROADMAP_TUNNEL) do not cut
//    the ground; the ground does not wait for the map's pending tiles: the map is the network as it is, and the ground follows it each round
//    (its write waits only for that round's map update, so an edit writes the ground once: ACSRoadNetworkActor::AwaitRoadMapForGround).
//    Which tiles: the boxes of the map's change log (ChangesSince) round the margin and the widest half width; the fingerprint hashes the
//    very rows the write makes (GROUND_FP_ROADS). The network no longer makes the roads for the ground from its geometry (step 4b, 12-03),
//    nor keeps them in the inputs (step 4a, 12-04: the road sets and FGroundTile::Surfaces and Borders gone).
//  - The fill (the user, 2026-11-30): it keeps the roads' 1/d^4 weighting and takes the roads from the road map's CPU mirror (CatchUpMirror;
//    GroundFillPieces: the six driving strips, a piece a chord along their middle at their lower side's height; bridges and tunnels left out),
//    and needs nothing but a road map (no ground written first).
// ---------------------------------------------------------------------------------------------------------------------

#include "CoreMinimal.h"
#include "CSCityFacade.h"
#include "CSCityGrid.h"
#include "CSCityGroundKit.h"
#include "CSCityTerrace.h"

class ACSCityFieldActor;
class ACSCityPathActor;
class UCSMesh;
class UMaterialInterface;
struct FCSMeshEditContext;

namespace CSRoad
{
class FRoadMapGpuData;
}

namespace CSCity
{
class FTerraceFieldGpu;
// CityEditGpu item 15: CSCityFacade.h
class FFacadeShapePool;
// CityEditGpu G2
class FGroundInputsSnapshot;
// CityEditGpu wave 6 G6
class FTerraceTileCache;
// CityEditGpu C3 (P2): CSCityGroundRoads.h
struct FGroundRoadRoom;
// CityEditGpu wave 11 T: CSCityGroundEnclosure.h
class FGroundEnclosureGpu;

// What is placed as instances (the shader's SLOT_*): the ground itself is the mesh.
enum class EGroundSlot : uint8 { Stair, Path };
inline constexpr int32 GroundSlots = 2;
// What the passes count: each slot's instances, then the mesh's faces and pieces of the tops (the shader's COUNT_EDGE_*).
inline constexpr int32 GroundCounts = GroundSlots + 2;
// What a height query gives where the map has no ground (GroundHeights).
inline constexpr double GroundNone = -1e9;

// Where a tile's ground mesh goes once its pieces are listed, wherever the tile's owner keeps it (the network: a tile of its ground mesh
// set, which bakes it once it stands). Write queues Edit, which makes the mesh, into one placed at Origin with room for that many vertices and
// indices (how many it comes to is the GPU's to say) in Materials, and returns whether it did; Written runs once Edit has run, before the mesh
// is drawn (null: it went first). Clear: the tile has no ground mesh any more.
struct FGroundMeshSink
{
	TFunction<bool(const FVector& Origin, const TArray<TObjectPtr<UMaterialInterface>>& Materials, uint32 Vertices, uint32 Indices, int32 NumSlots,
		TFunction<void(FCSMeshEditContext&)> Edit, TFunction<void(UCSMesh*)> Written)> Write;
	TFunction<void()> Clear;
};

// What the pass needs of a kit (cm).
struct FGroundKitShape
{
	bool bHas[GroundSlots] = {};
	FBox Bounds[GroundSlots];
	int32 Turns[GroundSlots] = {};
	double StairRise = 75.0;
	// Only for the height map's fill (ACSRoadNetworkActor::FillGroundHeightMap).
	double Reach = 6000.0;
	double LevelStep = 150.0;
	double StepSlope = 0.268;
	double LevelSpacing = 900.0;

	FGroundKitShape() { for (FBox& Box : Bounds) Box = FBox(ForceInit); }
};
FGroundKitShape GroundKitShape(const UCSCityGroundKit& Kit);
uint64 GroundKitHash(const UCSCityGroundKit& Kit);

// The ground's tiles are squares of the world, its 32 m cells (the city's grid cells) times a power of two wide, so that its cells line up from one
// tile to the next and the tiles with the city's other tiles however the network lies: the size asked for as GridTileCm takes it (CSCityGrid.h).
inline double GroundTileCm(double NetworkTileCm) { return GridTileCm(NetworkTileCm); }
// How far past a tile what bears on it is looked for: its cells look half a cell out, its walls and stairs a little more.
inline constexpr double GroundTileMargin = 1500.0;

// A straight piece of road: world cm, along its middle at the road's height. Not for the ground drawn (that only knows the roads' surfaces), but
// for the height map's fill, which takes the roads' heights from it (GroundFillPieces). Grade: how steep the road it is a piece of gets along
// its curve (rise over run), which says how far apart the fill's levels are by it (UCSCityGroundKit::StepSlope); -1: not known, the piece's own.
struct FGroundRoad
{
	FVector A = FVector::ZeroVector;
	FVector B = FVector::ZeroVector;
	double HalfWidth = 0.0;
	double Grade = -1.0;
};

// What stands on a rectangle of ground: stairs are not cut into it, and the ground props keep their type's BuildingClearance from it.
// CityEditGpu item 15: from its building's ground floor, where the network's pool has it (FGroundTile::LotShapes; CSCityLotShape.ush),
// the rectangle standing for it where not; a prop as tall as the room under its building's overhang, from the building's whole footprint.
struct FGroundLot
{
	FVector2D Centre = FVector2D::ZeroVector;
	FVector2D Front = FVector2D::UnitY();
	double HalfWidth = 0.0;
	double HalfDepth = 0.0;
	// Its building's base (world z, FLot::Base): the room under an overhang is measured from it (CSCityLotShape.ush's LOT_SHAPE_OVERHANG).
	// 0 for the city's reserved blocks, which have no ground floor in the pool.
	double Base = 0.0;
	// Its ground floor's place in the pool (INDEX_NONE: none, as for the city's reserved blocks). 64 bits: no padding, so the sets' sources
	// compare byte for byte (CSCityGroundResident.cpp).
	int64 Shape = INDEX_NONE;
};
static_assert(sizeof(FGroundLot) == 64, "FGroundLot has no padding: the ground's resident sets compare their sources byte for byte");
FGroundLot GroundLot(const FLot& Lot);
// How far past a plot's radius the ground tiles that take it reach (cm; GroundLotTiles, CSCityGroundResident.h): what a plot bears on lies
// within it. 10 m: the retired planters' 3 m clearance and 7 m, as every kit had it (the user's ruling of 2026-11-30).
inline constexpr double GroundLotReach = 1000.0;

// A straight edge of a terrace (CSCityTerrace.h), world cm: the tops on its left and right walking from A to B (bLeft, bRight: a
// terrace there), and the directions of the edges before and after it on its outline (zero where it meets other outlines).
struct FGroundTerraceEdge
{
	FVector2D A = FVector2D::ZeroVector;
	FVector2D B = FVector2D::ZeroVector;
	FVector2D Prev = FVector2D::ZeroVector;
	FVector2D Next = FVector2D::ZeroVector;
	double Left = 0.0;
	double Right = 0.0;
	bool bLeft = false;
	bool bRight = false;
};

// A straight piece of path, world cm.
struct FGroundPath
{
	FVector2D A = FVector2D::ZeroVector;
	FVector2D B = FVector2D::ZeroVector;
	double HalfWidth = 0.0;
};

// The terrace cells a tile reads (CityEditGpu A1, G3): the first cell and how many each way, every cell over the tile's box and
// GroundTileMargin round it (GroundTileWindow; none without terraces), and their lowest and highest levels as the GPU's scan found them
// (TerraceNone: none, or not known), which the tile's bounds take.
struct FGroundTerraceWindow
{
	FIntPoint First = FIntPoint::ZeroValue;
	FIntPoint Size = FIntPoint::ZeroValue;
	int16 Low = TerraceNone;
	int16 High = TerraceNone;
	bool HasCells() const { return Size.X > 0 && Size.Y > 0; }
};

// A tile of ground: a square of the world (cm) and what bears on it.
struct FGroundTile
{
	FVector2D Min = FVector2D::ZeroVector;
	double Size = 0.0;
	TArray<FGroundLot> Lots;
	TArray<FGroundTerraceEdge> TerraceEdges;
	// The terrace cells round it: the field's copy on the GPU (ACSCityFieldActor::GpuTerraces), read only within the window.
	FGroundTerraceWindow TerraceWindow;
	TSharedPtr<FTerraceFieldGpu> Terraces;
	double TerraceStep = 75.0;
	TArray<FGroundPath> Paths;
	// CityEditGpu G2: the inputs kept on the GPU (CSCityGroundResident.h), the tile's key among the sets' ground tiles (Min is it times Size,
	// Size the sets' tile size): with them, Lots, TerraceEdges and Paths are left empty and the passes take the tile's slices of the sets
	// instead, packed on the GPU as CSCityGround_Inputs packs those arrays.
	TSharedPtr<const FGroundInputsSnapshot> Inputs;
	FIntPoint InputsKey = FIntPoint::ZeroValue;
	// CityEditGpu C3 (P2): the roads, from a road map (CSCityGroundRoads.h): its data, the tile's quads and pieces made from it on the GPU when
	// the tile is written (none without it); RoadRoom, the room those rows start with (0: the first room); RoadRoomSink, the owner's, told how
	// many the write found (null: told nothing).
	TSharedPtr<const CSRoad::FRoadMapGpuData> RoadMap;
	FUintVector2 RoadRoom = FUintVector2(0u, 0u);
	TSharedPtr<FGroundRoadRoom> RoadRoomSink;
	// CityEditGpu wave 11 T: the network's enclosures (CSCityGroundEnclosure.h), brought up to RoadMap and bound by the rows (their codes,
	// bands and flags); null (CSCity.GroundEnclosed off): none, the rows as before.
	TSharedPtr<FGroundEnclosureGpu, ESPMode::ThreadSafe> Enclosure;
	// CityEditGpu item 15: the network's plots' ground floors, which its plots' Shape index (null: none; only the props read them).
	TSharedPtr<FFacadeShapePool, ESPMode::ThreadSafe> LotShapes;
};

// The terraces' edges and the paths of a world, gathered once for the tiles of a write to take theirs from (CityEditGpu A1): every edge of
// every outline in their order, with what lies either side of it; each path, in the order of the actors, as its pieces and the box round them;
// the field, and its copy of the cells on the GPU.
struct FGroundTerraceSource
{
	const ACSCityFieldActor* Field = nullptr;
	double TerraceStep = 75.0;
	TArray<FGroundTerraceEdge> Edges;
	struct FPath
	{
		FBox2D Bounds = FBox2D(ForceInit);
		TArray<FGroundPath> Pieces;
	};
	TArray<FPath> Paths;
	TSharedPtr<FTerraceFieldGpu> Terraces;
};
// CityEditGpu G2: without bCells, the field's copy of the cells is not taken (the resident sets take only the edges and paths). CityEditGpu
// wave 6 G6: the paths in the order of their keys (GroundPathKey), as the ground's resident set keeps them (CSCityGroundResident.h).
FGroundTerraceSource GatherGroundTerraces(const UWorld* World, bool bCells = true);
// CityEditGpu wave 6 G6: one terrace tile's edges as GatherGroundTerraces has them (the tile's chains in their order, each edge with what lies
// either side of it and its ways before and after; at a crossing, from the stretch of the tile beyond that goes on from it), from Tiles, the
// field's tiles as TerraceChains last worked them out: the tile's own chains and those of the eight round it, which hold every end on its border
// (an open stretch ends at a crossing on the border, or at a junction or contact at its own cells' corners). The ground's resident edges are made
// a terrace tile at a time from it (CSCityGroundResident.h).
void GroundTerraceTileEdges(const ACSCityFieldActor& Field, const FTerraceTileCache& Tiles, const FIntPoint& Tile, TArray<FGroundTerraceEdge>& Out);
// CityEditGpu wave 6 G6: a path's pieces as the ground takes them (ACSCityPathActor::Pieces, its width), and its key: the ground's order of the
// paths (GetUniqueID: an actor's own while it lives; TActorRange goes in a hash set's order, which one path more can change throughout).
void GroundPathPieces(const ACSCityPathActor& Path, TArray<FGroundPath>& Out);
uint64 GroundPathKey(const ACSCityPathActor& Path);

// The terraces and paths round a box of the world, as a tile takes them: the edges near it, the cells under it, the paths through it. From
// Source, the window of cells only with bWindow (else the caller's, kept from before).
void GroundTerracesAndPaths(const FGroundTerraceSource& Source, const FBox2D& Box, FGroundTile& Tile, bool bWindow = true);
void GroundTerracesAndPaths(const UWorld* World, const FBox2D& Box, FGroundTile& Tile);
// The lowest and highest tops of the cells a tile reads (cm) folded into InOutLow and InOutHigh; left as they are with none. With the enclosures
// (Tile.Enclosure) 0 too, the default level's top (CityEditGpu wave 11 T).
void GroundTerraceRange(const FGroundTile& Tile, double& InOutLow, double& InOutHigh);

// What a building on the ground is to be built on among a world's paths and terraces (the rule every one keeps; it is the GPU's,
// CSCitySiteGpu.h): on the ground, wholly on a terrace (its top the ground), or not built (a path on or within its half width and
// LotPathClearance of it, or a terrace's side through it).
enum class ELotSite : uint8 { Ground, Terrace, None };
inline constexpr double LotPathClearance = 50.0;
// A world's paths, every ACSCityPathActor's pieces (what the sites are worked out among, on the GPU: CSCitySiteGpu.h, CSCityLotsGpu.h).
struct FLotObstacles
{
	TArray<FGroundPath> Paths;
};
FLotObstacles GroundLotObstacles(const UWorld* World);

// Writes a tile with Kit: when the counts are back and the instances written, a component per slot that has any, made in Owner and attached
// to Parent as Name, and the ground's mesh wherever Mesh puts it, in the kit's face and top materials. Of the field it reads only the
// terraces the tile brings. Until then what was last written stays drawn.
void WriteGround(AActor& Owner, USceneComponent* Parent, const FString& Name, const UCSCityGroundKit& Kit, const FGroundTile& Tile, FFacadeComponents Components, FGroundMeshSink Mesh,
	TSharedPtr<FFacadeGpu>& Gpu);

// A face of the ground's mesh as the passes list it (world cm; CSCityGround.h): the vertical quad on A -> B from BottomA, BottomB up
// to TopA, TopB, facing Facing (towards its lower side).
struct FGroundEdgePiece
{
	FVector2D A = FVector2D::ZeroVector;
	FVector2D B = FVector2D::ZeroVector;
	double TopA = 0.0;
	double TopB = 0.0;
	double BottomA = 0.0;
	double BottomB = 0.0;
	FVector2D Facing = FVector2D::ZeroVector;
};

// What a tile comes to, the passes run and waited for: only for tests. Each instance's box in the world (cm).
struct FGroundLayout
{
	uint32 Counts[GroundSlots] = {};
	TArray<FBox> Boxes[GroundSlots];
	// Each instance's frame: its X, Y and Z axes as written, and where its local origin goes.
	TArray<FMatrix> Frames[GroundSlots];
	// The mesh's pieces as the write lists them, before they are joined: the faces,
	TArray<FGroundEdgePiece> EdgeWalls;
	// and each piece of the tops by its four corners round it (a triangle's last two the same), world cm.
	TArray<FVector> TopCorners;
	uint32 Tops() const { return uint32(TopCorners.Num() / 4); }
	uint32 Stairs() const { return Counts[int32(EGroundSlot::Stair)]; }
	uint32 Paths() const { return Counts[int32(EGroundSlot::Path)]; }
};
FGroundLayout LayoutGround(const FGroundKitShape& Kit, const FGroundTile& Tile);

// The ground's mesh as its passes make it, read back (CSCityGround.h): only for tests. Positions world cm, each vertex's normal, three
// indices a triangle, a material slot a triangle (0 the faces, 1 the tops).
struct FGroundMeshData
{
	TArray<FVector3f> Positions;
	TArray<FVector3f> Normals;
	TArray<uint32> Indices;
	TArray<uint32> Materials;
};
FGroundMeshData MeshGround(const FGroundKitShape& Kit, const FGroundTile& Tile);

// The ground's height at world points over a tile (the map's, a stair's well's floor in one; GroundNone where the map has none), the pass run
// and waited for: for tests.
TArray<double> GroundHeights(const FGroundKitShape& Kit, const FGroundTile& Tile, const TArray<FVector2D>& Points);
}
