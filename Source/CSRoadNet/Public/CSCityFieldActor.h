// The city's attribute field: one byte for every 4 m cell of the world (CSRoadTiles.h), saying what stands there,
// and where anything has been raised or lowered, a second byte of height. Sparse: only pages with something painted exist, 64 m
// square, 256 bytes a layer; on the GPU a page table over the painted pages and the pages (the cells and the building styles: no pass
// reads the heights), which the facade, ground and ground prop passes read as they put things together (Shaders/Private/CSRoad/
// CSCityFacade.usf, CSCityGround.usf, CSCityGroundProps.usf). Each sample looks at several cells and goes by their average: a face
// stands out or not by the cells along it, a corner takes the style on at least half of the four cells round it.
//
// A cell: 2 bits of overhang (ECSCityOverhangField), 3 of corner style (ECSCityCornerStyle), 3 spare (bits 5 to 7, unset in
// every saved level). A height: half metres up or down, only a bias on the ground's height map where it is filled from the roads
// (ACSRoadNetworkActor's Fill Ground Height Map); the ground stands at its terraces' heights (CSCityGround.h). A building style, a layer of its own like
// the heights: which of a road network's (or a street's) StyleKits the buildings over the cells are put together from, 1 the first, 0
// (or unset) the network's own kit; each building, and each air block over the street, takes the style most of the cells along its
// walls have (CSCityFacade.usf), so every building is all one kit and the styles change only from one building to the next. What is
// set on a building or a plot by hand wins over the field, and the field over what the seed draws. One a level; a second is not looked
// at.
//
// Terraces (CSCityGround.h) are a layer of their own: 0.5 m cells, 128 to a page, each the terrace's top as a whole number
// of TerraceStep, a page all one value kept as that value. Their outlines are turned into straight edges (CSCityTerrace.h), which a ground
// tile being written takes round it. The cells, as TerraceAt has them, are kept on the GPU (GpuTerraces, CSCityTerraceGpu.h), each page
// written again only when its cells, or those squaring moved in it, change; the ground's passes read them there within each tile's window
// (CityEditGpu A1, 2026-11-18: before, every tile written took a copy of the 204 x 204 cells round it, and every build hashed that copy for
// every painted tile, 31 ms of the 33 a stroke's end took on L_NCCornerTest).
//
// What changes is told once, with a box round it (CityEditGpu A1, A4): each edit of the field's own layers calls Changed once (EraseBox's
// four layers together; its props on their own path, PropsChanged), a stroke once at its end. The road networks have the GPU look at the
// ground tiles that box reaches, and, when the outlines were worked out again (TerraceOutlineRevision), at those the terrace tiles that came
// out different reach (TerraceTilesChangedSince, below; every tile when it cannot say). The GPU's fingerprints find the tiles that changed
// (CityEditGpu G3, CSCityGround.h). The buildings and the streets take the box as before. (TerraceWindowSummary, TerraceOutlineChanges and its
// log of what came out different, and HashPropBox, which the networks read before G3, are gone.)
//
// The outlines are worked out a tile at a time (CityEditGpu B4, the wiring: wave 4 W, 2026-11-20; CSCityTerraceTiles.h has the rules they come
// out by). Rules and numbers:
//  - The tiles are squares of TerraceTileCells cells from cell 0: the ground's tile, GroundTileCm / TerraceCellCm of the road networks that write
//    ground (the smallest of theirs: 32 m times a power of two, so that any network's tiles are whole numbers of them), else a network's
//    default (256 m, 512 cells); 64 cells (32 m) at least. It is looked at again whenever the
//    outlines are worked out and once a frame at most besides (GFrameCounter); another size makes the cache anew.
//  - Every write of terrace cells notes the tiles it reaches when it is handed to the GPU, from the cells the CPU hands it (a dab's box of
//    cells, a box tool's, a polygon's cells round it, a fill's box): a dab of a stroke, a box tool, SetTerraceInPolygon, FillEmptyTerraceCells.
//    What they wrote lands later; TerraceChains catches the CPU's copy up first. A load, an undo or redo and a clear (TerracePagesReplaced) and
//    a write reaching more than 4096 tiles have every tile worked out again (FTerraceTileCache::RecomputeAll, which still says which came out
//    different); the squaring switched (CSCity.TerraceSquareCorners) or another tile size make the cache anew.
//  - TerraceChains works out the tiles noted and the ring round them (FTerraceTileCache::Recompute), reading the CPU's copy through a table of
//    its pages made first, which the tiles' threads (ParallelFor) only read. Its outlines are every tile's, the tiles row by row; the cells
//    squaring moved (SquaredCells) are the tiles' (AllMoved), and on the GPU the pages of the cells a tile that changed moves, or moved, are
//    written again. The map's lines are a set a tile, made again only for the tiles that came out different. Each lies 10 cm over its higher
//    side's top and is drawn over everything, so seen from above in perspective two outlines meeting at different heights meet on screen only
//    straight under the eye: on L_NCCornerTest from 31.5 m up, a junction 14 m off the middle where a plateau's outline (2.35 m) meets a
//    squaring cut's (10 cm) shows the cut's line running on about 1 m into the plateau (11-20; City.TerraceStrokeJunctions holds the outlines
//    there to the cells, the whole map's and the ground's).
//  - Each working out logs, with the revision it makes, the tiles that came out different (outlines or moved cells), and each tile across a
//    crossing of one of them whose stretch's end there changed way (the ground's edges at a crossing take their ways before and after from the
//    stretch that goes on across it: CSCityGround.cpp's GatherGroundTerraces). TerraceTilesChangedSince answers from the last 64 revisions; a
//    new cache, or another TerraceStep (every top moves), puts the log's floor at its revision: it cannot say what changed then.
//  - The whole map's VectorizeTerraces is only the tests' reference now (TerraceSharpCorners counts on tiles too).
//
// The tiles are worked out on the GPU (CityEditGpu B4, wave 5 X, 2026-11-20; CSCityTerraceTilesGpu.h): CSCity.TerraceTilesGpu 1, the
// default since 11-22 (wave 6 X6, the main session's decision: on L_NCCornerTest an 8 ms graph, landing in the network's first tick after
// it is back, the longest frame 25 ms against the CPU path's 36 and the ground's mesh as soon, within 2 ms, or sooner; CSCityFieldActor.cpp's
// CVar has the numbers). 0 works them out on the CPU as above (FTerraceTileCache::Recompute, RecomputeAll): the reference the GPU's are
// held to, and the fallback for a run the GPU did not finish (below). Rules and numbers:
//  - Every write of terrace cells is counted (TerraceWrites: a dab, a box, a polygon, a fill, and the pages a load, an undo or a clear put
//    back). A run (CSCityTerraceTilesGpu.h's FTerraceOutlineRun) works out what TerraceChains would at the count it started at: the tiles
//    noted and the ring round them; else every tile over a page the GPU has and the ring round them, with those kept (none, for a new cache).
//    It reads a copy of the painted pages alone (CSCityTerraceGpu.h's PaintedCopy; a stroke's slots over its pages' while one is on), held
//    until it lands. A run that does not fit the count, the tiles' size, the squaring and the cache any more is let go when it lands.
//  - A run starts: at a stroke's end, from its pages on the GPU (EndPaintStroke; it comes back with the stroke's cells); after a box tool, a
//    polygon, a fill, a load, an undo or a clear, on the field's next tick (writes made in one frame make one run); when the road networks ask
//    whether anything is on its way (IsReadbackPending(World), which they wait on); and when a reader needs the outlines now and none fits.
//  - It lands without anything waiting for it (the writes' ticker reads it back once the GPU is done, CSCityGpuWrite.h; every scene's render
//    looks for it after its visibility, wave 6 X6, so that it is found before the network's next tick; and whoever asks
//    IsReadbackPending(World), or the field's ticker, lands it once back, never waiting: LandOutlines, so that a road network's tick, which
//    waits while a run is on its way, goes on without the writes' ticker) and is kept until
//    TerraceChains takes it: FTerraceTileCache::Land puts its tiles in as Recompute puts its own (the same log of what came out different,
//    the same moved cells, the same map lines), and nothing is worked out on the CPU. A reader that needs them before it lands waits for it
//    in EnsureCpuCopy's wait for the pages (the GPU idle by then; FTerraceTilesGpuRun::Wait), or, with none started, starts one in TerraceChains
//    and waits for it the same way: a test, a script, a building placed by hand that looks at a stroke's end. A run that does not come back
//    whole (out of room after 4 runs or past 4 x BytesPerRun, past its work cap, a readback lost) and a reader off the game thread take the
//    CPU's. The cache is the GPU's or the CPU's
//    throughout: switching makes it anew, as switching the squaring does (a crossing pairs with its other tile's end only bit for bit,
//    CSCityTerraceTilesGpu.h).
//  - While a run is on its way, IsReadbackPending says so (the networks wait for it rather than in TerraceChains); a stroke still ends when
//    its cells are back, and the map then draws the lines it drew last until the run is back, when the field's ticker draws it again.
//  - The frame the outlines land in: no tile worked out on the CPU, which took 9 to 10 ms there for a stroke in a tile's middle on
//    L_NCCornerTest and 20 to 26 ms for one on a corner (11-22). Left on the CPU: the landed tiles put in and compared with those kept,
//    every tile's chains into TerraceChains, the moved cells by page, the log, the map's lines of the tiles that changed, and the squared
//    pages written again from the moved cells (GpuTerraces): 0.2 to 0.5 ms there. On the GPU 7.9 to 8.7 ms a stroke at L_NCCornerTest's 144
//    cells (CSCityTerraceTilesGpu.h); it lands 2 or 3 frames after the stroke's end, the network building 18 to 21 ms after it.
//  - Not done: the moved cells written into the squared pages on the GPU, and the ground's edges taken from the run's buffers without the CPU
//    (CityEditGpu_Plan.md 3.4: "write the edge buffer and the pages straight, the ground no longer waits for the readback"). They would need
//    a pass that copies a page's slot and writes the run's moved cells over it, and the ground's resident edges (CSCityGroundResident.h)
//    and their fingerprints made from the run's chains on the GPU; the networks would still wait for the stroke's cells (their plots' sites
//    read TerraceAt on the CPU), which come back in the same frame or two, so the gain is a frame at the most.
//
// Terraces cut by roads, the largest piece kept (CityEditGpu wave 7 T7, 2026-11-22; CSCityTerrace.h has the rule, CSCityTerraceCut.h how it is
// worked out). Rules:
//  - The cut is worked out by a stage at the head of every GPU outline run, over every page the GPU has as painted (a run with no road that
//    cuts and no cell cut before has none), or on the CPU by its twin where the CPU works the outlines out. The cells it moves are kept by terrace
//    tile (CutCells) and lie under squaring's in SquaredCells: TerraceAt, the ground's copy on the GPU and both vectorizers read the cells as cut.
//  - Which tiles it changed is the GPU's to say: a table of each terrace tile's sums of its cut cells (CSCityTerraceCut.h); a run compares every
//    tile over a page, and those it finds changed outside the tiles it works the neighbourhoods of are worked out by the same run, with the ring
//    round them (its extension), so that one run lands with every tile the cut changed. The table takes a run's sums only when the run lands
//    (the tiles it noted and those changed), so that a run let go of leaves it as it was; the CPU's path lets the table go.
//  - A road network tells the field the boxes its road map logged since it last told (RoadsChanged, ACSRoadNetworkActor::TellTerraceCut, at its
//    tick's and build's end), everything as it goes or stops cutting (CityEditGpu C3). Where the box reaches a painted page the cut is stale
//    (bCutStale): the next IsReadbackPending, or the field's ticker, starts a run. CityEditGpu wave 8 T8: one at a time: a road's change is
//    counted apart from the cells' writes (RoadWrites, not TerraceWrites), so that a run on its way still fits and lands; it is taken as it comes
//    back (the cut as the roads were when it started), and the cut is still stale if a road changed since, so the next run, started then, takes
//    the roads as they are: a road dragged has one run on the GPU at a time, every change meanwhile in the next. Nothing waits for a road's
//    change alone: IsReadbackPending does not count its run (so a network's next round, and the ground writes its scan found, go on),
//    TerraceChains keeps the outlines as they were until it lands, the field's ticker (or the next reader) takes it once back, and on the next
//    tick GroundChanged tells whatever stands where the cut changed (the tiles it changed are in the log too): the ground there is written again
//    then. A stroke or a box meanwhile makes a run of its own, which the cut rides with, and which the networks wait for as ever.
//  - CSCity.TerraceRoadCut switched makes the cache anew; another step works the cut out again (where a road stands off a top changes).
//  - CityEditGpu wave 8 T8, B4 (3) (the user's ruling of 2026-11-23): where a road cuts a level's edge at a slant, the edge's acute tip is cut off
//    square to the road's edge (CSCityTerraceCut.h has the rule): the same stage works it out after the cut, from the cells as cut, and its moved
//    cells are the cut's (CutCells), told, compared and written as those are. CSCity.TerraceRoadSquare (on by default) switched makes the cache
//    anew too; with both off there is no stage.
//  - CityEditGpu wave 9 T8: a road's change alone works the cut out over the pages round what changed, not every page, where that comes out as
//    every page's would, cell for cell (CSCityTerraceCut.h's "Bounded"; BoundRoadRun, CSCity.TerraceRoadCutBound): what changed is told by the
//    roads the cut was last worked out with (CutTaken) against those now, the cells the cut moved as cut are kept by tile beside CutCells
//    (CutMovedCells), the tiles compared are those round what changed, and no slot past them is let go of. A bounded run that comes back not
//    whole (a region past its pages with a piece dropped, a crossing's cut past its reach) is let go of, the cut still stale, and the next run
//    works over every page, on the GPU (bRoadRunWhole). A map past MostSlots pages so keeps a road's change on the GPU where the pages round it
//    are few enough.
//  - Taking a run costs what it changed, not the map (the measurements of 11-25 and 11-26, 0.9 ms a round of a road dragged on
//    L_NCCornerTest at first): a run that merges tells what its cut changed by the tiles it read back alone (CSCityField_CutDiffTile),
//    SquaredCells is made again only at the cells that can have changed (CSCityField_SquaredCell: those whose level as cut changed and those a
//    tile that came out different moves or moved; every page for a new cache), and the outlines are put together again only where a tile's
//    came out different. Where no page's margins fit what a bounded stage may take (CSCity::TerraceCutBoundFits, worked out again only when the
//    pages change), a road's change asks nothing of the bound.
//  - CityEditGpu C3 (CSCityTerraceCut.h): the roads that cut are the networks' road maps (CutMaps), every road as built. A network tells
//    RoadsChanged at its tick's and build's end what its map changed (ACSRoadNetworkActor::TellTerraceCut). Every run takes the maps' roads as
//    their mirrors have them (LastRoads, CutTaken's Roads: MakeTerraceCutRoads, each mirror caught up first); a road's change alone waits for the
//    mirrors (RoadRunWaitSince, CSCity::TerraceCut::RoadRunWaitSeconds at the most, then every page), is told what changed by the roads the cut
//    was last worked out with against those now (ChangedRoadsBox), and starts no run where nothing changed near a painted page. The CPU's twin
//    takes the roads of the run that did not come back whole, or the maps' once their mirrors catch up (CutOnCpu). Roads the maps' grid bins
//    nowhere (a box past 2 km) cut nothing: warned of once (WarnedUnbinned).
//
// The map shows a stroke without working the outlines out on every dab (CityEditGpu A2; it was 63 ms a dab on L_NCCornerTest). Since
// CityEditGpu G4 the pages a stroke has reached are drawn straight from the pages on the GPU (UpdateMapPreview, CSCityFieldGpu.h's
// DrawMapPreview and CollectMapPreview, CSCityFieldMap.usf): every frame a dab changed something, passes write two meshes the map's own proxy
// draws: the fills, a quad a run of cells of one colour a row, drawn as the map draws its own tiles (its material, a draw a colour, its
// height, its depth group: the stroke's pages look as they will once it is over); and, for the terraces, the cells' own outline, a 15 cm white
// strip a run of cell sides between two levels, 10 cm over the higher one's top (a side two pages of the stroke share drawn once, by the right
// or upper one), over everything as the map's lines are, in M_CityFieldMap (made by Scripts/CS2Road/MakeCityFieldMapMaterial.py; without it,
// in the tiles' material). The terraces have no fills, on the map or in its preview (the user, 2026-12-07: a fill at the map's height lay on
// the ground's tops and fought them for depth): the ground's mesh draws their levels, the map their lines, and a stroke shows its edges alone
// until its end has the ground written again. Nothing is read back for it, and nothing waits for the render thread (the meshes grow there;
// CityEditGpu G4, 11-19: two components drew it before, over everything, and each stroke that grew their buffers flushed 4 to 5 times). Off
// those pages, the map's own tiles and the outlines as they were before the stroke, cut off at them; on them, none of its own until what the
// stroke wrote is back: then the stroke's end works the outlines out once and the map is as it always was. The compute pipelines a stroke uses are made in the background when the first field registers in an editor (CSCity::
// WarmFieldPipelines: the editor's first stroke waited 411 ms for one made cold).
//
// The brush and the box tools write on the GPU (CityEditGpu G1, G4, CityEditGpu_Plan.md 3.4): the terraces, the 4 m field's three layers (its
// cells, building styles and heights) and the ground props' three are kept there in pools of pages (CSCityFieldGpu.h, CSCityFieldProps.h;
// GpuTerraces, GpuField, PropField), and a dab is one pass over the pages it reaches (CSCityFieldBrush.usf), the CPU only giving each page a
// slot of the stroke's the first time. The pages as they were before the stroke are what every copy taken during it reads; its end makes its
// slots the pages. A box tool (Set...InBox, Erase Box, Clear Terrace In Box) is a stroke of one pass of its own a layer (Erase Box: three on
// the 4 m field, three on the props, one on the terraces), over the cells each tool's CPU loop went over, and tells what stands there once, as
// before. The CPU's copy (Pages, TerracePages, PropPages) follows: what a stroke or a box wrote is read back once, when it ends (G1 read each
// dab back), and lands a frame or so later, in order; it serves saving, undo and the readers still on the CPU (TerraceAt, the outlines).
// Fences, so that nothing reads it behind the GPU: EnsureCpuCopy waits for whatever is on its way, and in the middle
// of a stroke reads what the stroke has written so far back first (at most once a dab; every reader above and Find call it; it blocks only
// inside the frame or two a readback takes); Modify does the first time a transaction takes the field, so that its "before" is the
// GPU's; PreEditUndo does, so that what redo puts back is the stroke's; PreSave and PreDuplicate do. A stroke's or a box's end bumps
// StrokeSerial, so that the transaction it ends in counts it as a change while its cells are still on their way (a transaction with no
// change is dropped). The road networks wait while a stroke is on or a readback is on its way (IsReadbackPending). CityEditGpu B4 (wave 4 W):
// a terrace polygon and the empty cells the networks fill from the roads (SetTerraceInPolygon, FillEmptyTerraceCells), the last terrace
// cells the CPU wrote, are such writes too, a pass of their own each (CSCityFieldGpu.h's FPageDab::EShape::Polygon and Fill), by the rules
// their CPU loops had: the polygon in floats, so that a cell whose middle lies within a float's rounding of a side may come out the other way
// (the GPU's is the field's, CityEditGpu_Plan.md 3.4). The outlines and the cells squaring moved are the GPU's too since wave 5 X (above); the
// moved cells come back with them and the squared pages are written from them on the CPU.
//
// The four building maps (CityEditGpu wave 8 L8; CSCityFieldBuildingMaps.h has the rules and the bytes): a building's density, size, storeys and
// facing a 4 m cell, a 32-bit word a cell in pages of their own (BuildingPages; on the GPU a pool of their own, a page table apart from the 4 m
// field's), painted, boxed, read back, saved and undone as the field's other layers are. Nothing on the CPU reads them but the map, saving and
// undo: the road networks' plot passes and the city streets' scans (storeys and no-build alone, CityEditGpu wave 13 S) read their copy
// (GpuBuildingMaps). A stroke or a box tells what stands there once (Changed), as the 4 m field's channels do.
//
// The building bitmap (CityBitmapLayout_Plan.md step 3; CSCityFieldBuildingBitmap.h has the rules and the bytes): a building's footprint and
// storeys a 1 m cell, a byte a cell in pages of their own (BitmapPages; on the GPU a pool of their own), painted, boxed, read back, saved and
// undone as the other layers are. Nothing reads it yet, so a stroke or a box on it tells nothing that stands there: only the map is drawn again.
//
// Ground props (CSCityGroundProps.h) have three layers of their own: a type, a density and a dirt a cell, floats, -1 unset, kept in
// pages of their own (PropPages; on the GPU their own pool), not in the field's, so that a prop stroke changes neither the field's pages
// nor GpuField and tells only the road networks (PropsChanged), never the buildings or the streets. PropField (CSCityFieldProps.h) is theirs. The brush
// paints them as it does the other channels: the type always hard, density and dirt fading over BrushPropSoftness of the radius from what a
// cell held before the stroke, never past the most weight the stroke has given it (PropDabCS keeps that weight in the stroke's slot; a CPU
// edit in the middle of a stroke starts it again from there).
#pragma once

#include "CoreMinimal.h"
#include "Components/PrimitiveComponent.h"
#include "Containers/Ticker.h"
#include "CSCityFacadeKit.h"
#include "CSCityGroundProps.h"
#include "CSCityManualLot.h"
#include "GameFramework/Actor.h"
#include "CSCityFieldActor.generated.h"

class UBoxComponent;
class ACSCityFieldActor;
class FObjectPreSaveContext;
class UMaterialInterface;
struct FObjectDuplicationParameters;

namespace CSCity
{
class FFacadeFieldGpu;
struct FTerraceChain;
// CityEditGpu A1
class FTerraceFieldGpu;
class FTerraceResident;
// CityEditGpu G1
class FFieldResident;
class FPageReadback;
// CityEditGpu G4
class FPagePool;
class FPropResident;
class FMapPreviewGpu;
struct FMapPreviewDraw;
struct FPageDab;
enum class EPageKind : uint8;
// CityEditGpu B4 (wave 4 W)
class FTerraceTileCache;
// CityEditGpu B4 (wave 5 X)
struct FTerraceOutlineRun;
struct FTerraceTilesGpuResult;
// CityEditGpu wave 7 T7
class FTerraceCutTable;
// CityEditGpu wave 8 L8
class FBuildingMapsGpu;
class FBuildingMapsResident;
// CityBitmapLayout step 3
class FBuildingBitmapResident;
// CityEditGpu wave 9 T8
struct FTerraceCutRunInfo;
struct FTerraceCutBound;
struct FTerraceCutNetIn;
struct FTerraceCutRoads;
// CityLotEdit
class FManualLotsGpu;
class FManualFacades;
struct FManualLotsRead;
class FGpuDirtyTable;
struct FBuildingPrintResult;
}

class UCSGpuInstancedMeshComponent;
class USceneComponent;

/** What a cell says of the faces over it. */
UENUM(BlueprintType)
enum class ECSCityOverhangField : uint8
{
	/** Up to the building's seed. */
	Unset,
	/** A face over these cells stays flush. */
	Never,
	/** A face over these cells stands out past the base. */
	Always,
};

/** Which layer a brush paints, and which the map of it shows. */
UENUM(BlueprintType)
enum class ECSCityFieldChannel : uint8
{
	Overhang,
	CornerStyle,
	Elevation,
	/** Raised or sunk ground with level tops (CSCityGround.h). */
	Terrace,
	/** Which of the network's StyleKits the buildings over the cells are put together from (0: its own kit). */
	BuildingStyle,
	/** Which ground props stand on the free ground over the cells (CSCityGroundProps.h: the prop set's Types, 0 none). */
	PropType,
	/** How many of them, a fraction of the type's AttemptsPerM2. */
	PropDensity,
	/** How dirty the ground is there: which of the type's props show, each from its Dirtiness up. */
	PropDirt,
	/** The share of a plot's frontage its batch building takes (%): the rest is green between the buildings. Unpainted: all but the Gap. */
	BuildingDensity,
	/** A batch plot's frontage (m); its depth in proportion. Unpainted: the network's Frontage. */
	BuildingSize,
	/** A batch building's storeys. Unpainted: drawn between the network's MinHeight and MaxHeight. */
	BuildingStoreys,
	/** Which way the batch buildings' fronts face where two roads would have the same ground (a corner, between two roads). */
	BuildingFacing,
	/** A building's footprint and storeys a 1 m cell, drawn as it should stand (Shift: no-build). Nothing reads it yet: the batch buildings are
	 *  laid out from the maps above until the lots are made of it (CityBitmapLayout_Plan.md step 4). */
	BuildingBitmap,
};

USTRUCT()
struct FCSCityFieldPage
{
	GENERATED_BODY()

	/** 16 x 16 cells, row by row. */
	UPROPERTY()
	TArray<uint8> Cells;

	/** The same cells' heights in half metres; empty when none is raised or lowered. */
	UPROPERTY()
	TArray<int8> Heights;

	/** The same cells' building styles (0: none set); empty when none is set. */
	UPROPERTY()
	TArray<uint8> Styles;
};

/** 64 m of the four building maps (CityEditGpu wave 8 L8, CSCityFieldBuildingMaps.h): 16 x 16 cells of 4 m, a word a cell (density, size,
 *  storeys and facing a byte each, 0 not painted). */
USTRUCT()
struct FCSCityBuildingPage
{
	GENERATED_BODY()

	/** Row by row. */
	UPROPERTY()
	TArray<uint32> Cells;
};

/** 64 m of the building bitmap (CityBitmapLayout step 3, CSCityFieldBuildingBitmap.h): 64 x 64 cells of 1 m, a byte a cell (0 nothing, 1..254
 *  storeys, 255 no-build). */
USTRUCT()
struct FCSCityBitmapPage
{
	GENERATED_BODY()

	/** Row by row. */
	UPROPERTY()
	TArray<uint8> Cells;
};

/** 64 m of terraces: 128 x 128 cells of 0.5 m. */
USTRUCT()
struct FCSCityTerracePage
{
	GENERATED_BODY()

	/** Row by row, each the top as a whole number of TerraceStep (-32768: no terrace); empty when every cell is Uniform. */
	UPROPERTY()
	TArray<int16> Cells;

	UPROPERTY()
	int16 Uniform = MIN_int16;
};

/** The map of the field over the world: a flat tile of colour for each stretch of painted cells, over everything, while the field is
 *  selected. Only for looking at: nothing reads it. */
UCLASS(ClassGroup = (CS2Road), hidecategories = (Object, LOD, Physics, Collision, Rendering, Cooking))
class CSROADNET_API UCSCityFieldMapComponent : public UPrimitiveComponent
{
	GENERATED_BODY()

public:
	UCSCityFieldMapComponent(const FObjectInitializer& ObjectInitializer);

	/** Show it when the field is not selected too. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field")
	bool bAlwaysShow = false;

	virtual FPrimitiveSceneProxy* CreateSceneProxy() override;
	virtual FBoxSphereBounds CalcBounds(const FTransform& LocalToWorld) const override;
};

DECLARE_MULTICAST_DELEGATE_OneParam(FCSCityFieldPaintRequest, ACSCityFieldActor*);

/** Paints what the buildings and the ground over it should do. Choose a channel and what to paint, press Start Paint and drag in the
 *  viewport (the buildings follow when the mouse comes up, Esc to leave), or put the box where you want it and press Paint Box. */
UCLASS(hidecategories = (Input, Physics, Collision, HLOD, Replication, Cooking, Networking))
class CSROADNET_API ACSCityFieldActor : public AActor
{
	GENERATED_BODY()

public:
	ACSCityFieldActor();

	// A cell's side (cm): a facade reads the cells round its corners, so what a building's write reads is its box grown by one (as the
	// GPU's fingerprints read it, CSCityLotsCommon.ush's LotsFieldTerms).
	static constexpr double CellCm = 400.0;

	/** The box Paint Box fills. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "City Field")
	TObjectPtr<UBoxComponent> Brush;

	/** The map of the field. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "City Field")
	TObjectPtr<UCSCityFieldMapComponent> Map;

	/** What the brush paints, and what the map shows. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field")
	ECSCityFieldChannel BrushChannel = ECSCityFieldChannel::PropType;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field", meta = (EditCondition = "BrushChannel == ECSCityFieldChannel::Overhang", EditConditionHides))
	ECSCityOverhangField BrushOverhang = ECSCityOverhangField::Always;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field", meta = (EditCondition = "BrushChannel == ECSCityFieldChannel::CornerStyle", EditConditionHides))
	ECSCityCornerStyle BrushCorner = ECSCityCornerStyle::Round;

	/** The height painted (lowered if negative), to the half metre: a bias on the ground's height map where Fill Ground Height Map fills
	 *  it from the roads. The ground itself stands at its terraces' heights. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field", meta = (ClampMin = "-60", ClampMax = "60", Units = "m", EditCondition = "BrushChannel == ECSCityFieldChannel::Elevation", EditConditionHides))
	float BrushElevation = 3.0f;

	/** The building style painted: 1 the network's first StyleKits entry, 0 takes it off (the network's own kit). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field", meta = (ClampMin = "0", ClampMax = "15", EditCondition = "BrushChannel == ECSCityFieldChannel::BuildingStyle", EditConditionHides))
	int32 BrushStyle = 1;

	/** How many steps above (below, if negative) the ground where the stroke starts its terrace's top is; 0 takes terraces away. The
	 *  top is kept as a height of its own: whatever the roads do later, it stays level where it is (CSCityGround.h). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field", meta = (ClampMin = "-20", ClampMax = "20", EditCondition = "BrushChannel == ECSCityFieldChannel::Terrace", EditConditionHides))
	int32 BrushTerraceLevels = 1;

	/** The ground prop type painted (the prop set's Types, CSCityGroundProps.h; 0 nothing), always hard; -1 takes it off (the
	 *  building style's type, else the set's own). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field", meta = (ClampMin = "-1", ClampMax = "15", EditCondition = "BrushChannel == ECSCityFieldChannel::PropType", EditConditionHides))
	int32 BrushPropType = 1;

	/** The props' density painted: 0..1 of the type's AttemptsPerM2; -1 takes it off (the type's own). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field", meta = (ClampMin = "-1", ClampMax = "1", EditCondition = "BrushChannel == ECSCityFieldChannel::PropDensity", EditConditionHides))
	float BrushPropDensity = 1.0f;

	/** The dirt painted, in the props' dirt tags (0 clean; a prop shows from its Dirtiness up); -1 takes it off (the type's own). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field", meta = (ClampMin = "-1", ClampMax = "15", EditCondition = "BrushChannel == ECSCityFieldChannel::PropDirt", EditConditionHides))
	float BrushPropDirt = 1.0f;

	/** How much of the brush's radius density and dirt fade out over: 0 hard, 1 from the middle out. A cell goes from what it held when
	 *  the stroke first reached it (unset as 0) only as far as the most the stroke has given it, so passing again does not build it up. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field", meta = (ClampMin = "0", ClampMax = "1", EditCondition = "BrushChannel == ECSCityFieldChannel::PropDensity || BrushChannel == ECSCityFieldChannel::PropDirt", EditConditionHides))
	float BrushPropSoftness = 0.0f;

	/** The share of a plot's frontage its building takes, 1..100 %; 0 takes it off. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field", meta = (ClampMin = "0", ClampMax = "100", EditCondition = "BrushChannel == ECSCityFieldChannel::BuildingDensity", EditConditionHides))
	int32 BrushBuildingDensity = 60;

	/** A plot's frontage, up to the network's Size Cap; 0 takes it off. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field", meta = (ClampMin = "0", ClampMax = "255", Units = "m", EditCondition = "BrushChannel == ECSCityFieldChannel::BuildingSize", EditConditionHides))
	float BrushBuildingSize = 24.0f;

	/** A building's storeys, 1..255; 0 takes it off. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field", meta = (ClampMin = "0", ClampMax = "255", EditCondition = "BrushChannel == ECSCityFieldChannel::BuildingStoreys", EditConditionHides))
	int32 BrushBuildingStoreys = 12;

	/** Which way the fronts face, as an actor's yaw (0 along +X, 90 along +Y); below 0 takes it off. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field", meta = (ClampMin = "-1", ClampMax = "360", Units = "deg", EditCondition = "BrushChannel == ECSCityFieldChannel::BuildingFacing", EditConditionHides))
	float BrushBuildingFacing = 0.0f;

	/** The storeys drawn on the building bitmap, 1..254 (Shift paints no-build); 0 takes it off. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field", meta = (ClampMin = "0", ClampMax = "254", EditCondition = "BrushChannel == ECSCityFieldChannel::BuildingBitmap", EditConditionHides))
	int32 BrushBuildingBitmap = 12;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field", meta = (ClampMin = "0.5", Units = "m"))
	float BrushRadius = 12.0f;

	/** What a terrace's top goes up in: the rise of a flight of the ground kit's stairs. Changing it moves every terrace. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Field|Terraces", meta = (ClampMin = "5", Units = "cm"))
	float TerraceStep = 75.0f;

	/** Pages with something painted, 64 m square. */
	UPROPERTY(VisibleAnywhere, Category = "City Field")
	int32 NumPages = 0;

	/** Pages of terraces, 64 m square. */
	UPROPERTY(VisibleAnywhere, Category = "City Field|Terraces")
	int32 NumTerracePages = 0;

	/** Pages of ground prop layers, 64 m square. */
	UPROPERTY(VisibleAnywhere, Category = "City Field|Ground Props")
	int32 NumPropPages = 0;

	/** Pages of the building maps, 64 m square. */
	UPROPERTY(VisibleAnywhere, Category = "City Field|Buildings")
	int32 NumBuildingPages = 0;

	/** Pages of the building bitmap, 64 m square. */
	UPROPERTY(VisibleAnywhere, Category = "City Field|Buildings")
	int32 NumBitmapPages = 0;

	/** Paint in the viewport with the channel chosen; Esc to leave. Painting Unset, Auto or a height of 0 takes it off again. */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "City Field")
	void StartPaint();

	/** What the channel chosen says, over the cells of the box. */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "City Field")
	void PaintBox();

	/** Every channel off the cells of the box. */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "City Field")
	void EraseBox();

	/** Nothing painted anywhere. */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "City Field")
	void ClearField();

	/** Over the cells of a world box (cm, x and y). */
	UFUNCTION(BlueprintCallable, Category = "City Field")
	void SetOverhangInBox(FVector2D Min, FVector2D Max, ECSCityOverhangField Value);

	UFUNCTION(BlueprintCallable, Category = "City Field")
	void SetCornerStyleInBox(FVector2D Min, FVector2D Max, ECSCityCornerStyle Style);

	/** Raises the ground over them by Metres (lowers if negative), to the half metre. */
	UFUNCTION(BlueprintCallable, Category = "City Field")
	void SetElevationInBox(FVector2D Min, FVector2D Max, float Metres);

	/** The building style over them (0..MaxBuildingStyle; 0 takes it off). */
	UFUNCTION(BlueprintCallable, Category = "City Field")
	void SetBuildingStyleInBox(FVector2D Min, FVector2D Max, int32 Style);

	/** A dab of the brush at a world point: the channel chosen, over the cells within BrushRadius. The map shows it now; whatever stands
	 *  there is told when EndPaintStroke is called. */
	UFUNCTION(BlueprintCallable, Category = "City Field")
	void PaintDab(FVector2D World);

	/** The stroke is done: whatever stands where it went is written again. */
	UFUNCTION(BlueprintCallable, Category = "City Field")
	void EndPaintStroke();

	UFUNCTION(BlueprintPure, Category = "City Field")
	ECSCityOverhangField OverhangAt(FVector2D World) const;

	UFUNCTION(BlueprintPure, Category = "City Field")
	ECSCityCornerStyle CornerStyleAt(FVector2D World) const;

	/** The height painted at the cell under a point, in metres: a bias on the ground's height map where it is filled from the roads. */
	UFUNCTION(BlueprintPure, Category = "City Field")
	float ElevationAt(FVector2D World) const;

	/** The building style at the cell under a point (0: none). */
	UFUNCTION(BlueprintPure, Category = "City Field")
	int32 BuildingStyleAt(FVector2D World) const;

	// The most building styles a field holds; in the vote a style past a network's StyleKits counts as 0, as an unset cell does.
	static constexpr int32 MaxBuildingStyle = 15;

	/** A terrace over the cells of a world box (cm), its top at TopCm, to the nearest TerraceStep. */
	UFUNCTION(BlueprintCallable, Category = "City Field|Terraces")
	void SetTerraceInBox(FVector2D Min, FVector2D Max, float TopCm);

	/** The same inside a polygon (world cm, either way round): the cells whose middles are inside it, written on the GPU. */
	UFUNCTION(BlueprintCallable, Category = "City Field|Terraces")
	void SetTerraceInPolygon(const TArray<FVector2D>& Points, float TopCm);

	UFUNCTION(BlueprintCallable, Category = "City Field|Terraces")
	void ClearTerraceInBox(FVector2D Min, FVector2D Max);

	/** The terrace's top at the cell under a point, if any: as the ground has it, where a sharp corner cut square (CSCityTerrace.h)
	 *  gave the cell to the level beside it. */
	UFUNCTION(BlueprintPure, Category = "City Field|Terraces")
	bool TerraceAt(FVector2D World, float& TopCm) const;

	/** Where a terrace stroke starts: its top is BrushTerraceLevels steps from the ground there (the ground under World if a road
	 *  network makes ground there, else World's own height). The viewport brush calls it; PaintDab does when nobody has. */
	UFUNCTION(BlueprintCallable, Category = "City Field|Terraces")
	void BeginTerraceStroke(FVector World);

	/** The ground's height at a world point as the road networks write it (terraces included); false where none makes ground there (not built
	 *  yet, no road near). For scripts that put a terrace a step or two over the ground. */
	UFUNCTION(BlueprintCallable, Category = "City Field|Terraces")
	bool QueryGroundHeight(FVector2D World, float& HeightCm) const;

	/** How many stretches the terraces' outlines are cut into, and how many corners they have in all. */
	UFUNCTION(BlueprintPure, Category = "City Field|Terraces")
	void TerraceOutlineStats(int32& Stretches, int32& Corners) const;

	/** How many corners of the terraces' outlines are under a right angle (89.5 degrees) on either side: as painted, outlined without
	 *  squaring them (worked out anew), and as the ground has them (CSCityTerrace.h; 0 unless something stood in the way). Each one left
	 *  goes to the log, where it is and why. */
	UFUNCTION(BlueprintCallable, Category = "City Field|Terraces")
	void TerraceSharpCorners(int32& AsPainted, int32& AsBuilt) const;

	/** The ground prop type over the cells of a world box (cm, x and y): 0..15, 0 nothing; -1 takes it off. */
	UFUNCTION(BlueprintCallable, Category = "City Field|Ground Props")
	void SetPropTypeInBox(FVector2D Min, FVector2D Max, int32 Type);

	/** The props' density over them: 0..1 of the type's AttemptsPerM2; -1 takes it off. */
	UFUNCTION(BlueprintCallable, Category = "City Field|Ground Props")
	void SetPropDensityInBox(FVector2D Min, FVector2D Max, float Density);

	/** The dirt over them, in dirt tags 0..15; -1 takes it off. */
	UFUNCTION(BlueprintCallable, Category = "City Field|Ground Props")
	void SetPropDirtInBox(FVector2D Min, FVector2D Max, float Dirt);

	/** The batch buildings' density over the cells of a world box (cm, x and y): 1..100 % of a plot's frontage; below 0 no-build (the city
	 *  streets' plots over it stand open too); 0 takes it off. */
	UFUNCTION(BlueprintCallable, Category = "City Field|Buildings")
	void SetBuildingDensityInBox(FVector2D Min, FVector2D Max, float Percent);

	/** The batch plots' frontage over them (m); 0 takes it off. */
	UFUNCTION(BlueprintCallable, Category = "City Field|Buildings")
	void SetBuildingSizeInBox(FVector2D Min, FVector2D Max, float Metres);

	/** The batch buildings' and the city streets' storeys over them, 1..255; 0 takes it off. */
	UFUNCTION(BlueprintCallable, Category = "City Field|Buildings")
	void SetBuildingStoreysInBox(FVector2D Min, FVector2D Max, int32 Storeys);

	/** Which way the batch buildings' fronts face over them (degrees of yaw); below 0 takes it off. */
	UFUNCTION(BlueprintCallable, Category = "City Field|Buildings")
	void SetBuildingFacingInBox(FVector2D Min, FVector2D Max, float Degrees);

	/** The building bitmap over the 1 m cells of a world box (cm, x and y): 1..254 storeys; below 0 no-build; 0 takes it off. */
	UFUNCTION(BlueprintCallable, Category = "City Field|Buildings")
	void SetBuildingBitmapInBox(FVector2D Min, FVector2D Max, int32 Storeys);

	/** The building bitmap at the 1 m cell under a point: its storeys, 0 nothing, -1 no-build. */
	UFUNCTION(BlueprintPure, Category = "City Field|Buildings")
	int32 BuildingBitmapAt(FVector2D World) const;

	/** The prop type painted at the cell under a point (-1: none). */
	UFUNCTION(BlueprintPure, Category = "City Field|Ground Props")
	int32 PropTypeAt(FVector2D World) const;

	/** The density painted at the cell under a point (-1: none). */
	UFUNCTION(BlueprintPure, Category = "City Field|Ground Props")
	float PropDensityAt(FVector2D World) const;

	/** The dirt painted at the cell under a point (-1: none). */
	UFUNCTION(BlueprintPure, Category = "City Field|Ground Props")
	float PropDirtAt(FVector2D World) const;

	/** The bytes it takes on the GPU: the page table and the pages. */
	UFUNCTION(BlueprintPure, Category = "City Field")
	int32 GpuBytes() const;

	/** How many flat tiles the map shows now (none for the terraces: the map draws their lines only, the ground their levels). */
	UFUNCTION(BlueprintPure, Category = "City Field")
	int32 MapTiles() const;

	// The field in World; null when it has none.
	static ACSCityFieldActor* Find(const UWorld* World);
	// What stands on the ground over a world box may have to change: the field, a path or a terrace changed there. The road networks
	// see to their batch buildings, ground and streets; the streets of no network and the buildings placed by hand are told too, and
	// each does something only where the box reaches it.
	static void GroundChanged(UWorld* World, const FBox2D& Box);
	// The field's GPU copy, up to date (null with nothing painted): uploaded when it has changed, what was uploaded before left to
	// whatever is still reading it.
	TSharedPtr<CSCity::FFacadeFieldGpu> GpuField() const;
	// The same of the ground prop layers, which GpuField never looks at: their copy for the GPU (null with none painted), a page
	// table over their pool there and a float4 a cell (CityEditGpu G4, CSCityFieldProps.h), made again when they have changed; while a stroke
	// is on, the copy from before it. The road networks' fingerprints read their cells there (CityEditGpu G3, CSCityGroundFingerprint.h).
	TSharedPtr<CSCity::FPropFieldGpu> PropField() const;
	// CityEditGpu wave 8 L8: the same of the four building maps (CSCityFieldBuildingMaps.h), which only the road networks' plot passes and the
	// city streets' scans read: their copy for the GPU (null with none painted), made again when they have changed; while a stroke is on, the
	// copy from before it.
	TSharedPtr<CSCity::FBuildingMapsGpu> GpuBuildingMaps() const;
	// How far any height goes from 0 (cm).
	double MaxElevation() const;

	// The map's flat tiles: a rectangle of cells (world cm) and its colour; Skip, 64 m pages left out (CityEditGpu G4: the preview's).
	struct FMapTile
	{
		FBox2D Box;
		FColor Color;
	};
	TArray<FMapTile> BuildMap(const TSet<FIntPoint>* Skip = nullptr) const;
	// The terraces' outlines as straight edges, at the height of their higher side, while the map shows terraces: made afresh from
	// TerraceChains, what the map's lines (MapSets, kept a terrace tile at a time) come to, line for line.
	struct FMapLine
	{
		FVector A;
		FVector B;
		FColor Color;
	};
	TArray<FMapLine> BuildMapLines() const;

	// The terraces' outlines (world cm), worked out again where they have changed: every terrace tile's, the tiles row by row (at the top of this
	// file; an outline across a tile's border is a stretch in each tile, ending where it crosses).
	const TArray<CSCity::FTerraceChain>& TerraceChains() const;
	// CityEditGpu G3, G4: the outlines' revision, how many times TerraceChains has worked them out (it does not work them out itself: call
	// TerraceChains first). It changes every time they may have come out different: the terraces changed (the cells of a stroke or a box
	// landing from the GPU included, so once at a stroke's end), whether sharp corners are cut square did, or the tiles' size. The road networks
	// make their outline edges again when it changes, and the GPU's fingerprints find the ground tiles that changed among those the terrace
	// tiles that came out different reach (TerraceTilesChangedSince; CSCityGroundResident.h).
	uint32 TerraceOutlineRevision() const { return Vectorizations; }
	// CityEditGpu B4 (wave 4 W): the terrace tiles (OutTileCells cells wide, CSCityTerraceTiles.h's TerraceTileBox) whose outlines or moved cells
	// came out different in the revisions after Since, up to the last worked out (call TerraceChains first), and those across a crossing of one
	// whose end there changed way; row by row, each once. False when it cannot say (Since is older than the 64 revisions it keeps, or everything
	// may have changed after it: a new cache, another TerraceStep): every tile may have changed.
	bool TerraceTilesChangedSince(uint32 Since, TArray<FIntPoint>& OutTiles, int32& OutTileCells) const;
	// CityEditGpu B4 (wave 4 W): how many cells wide the terrace tiles are to be (at the top of this file): the networks' ground tile.
	int32 TerraceTileCells() const;
	// CityEditGpu B4 (wave 4 W): a cell's level as painted (the CPU's copy, caught up first), readable from many threads at once (a ParallelFor):
	// a table of the pages made now, which nothing may change while it is used (no edit of the field meanwhile).
	TFunction<int16(int32, int32)> TerraceCellReader() const;
	// CityEditGpu B4 (wave 4 W). Tests: the terrace tiles as last worked out (null before the first).
	const CSCity::FTerraceTileCache* TerraceTilesForTest() const { return TerraceTiles.Get(); }
	// CityEditGpu wave 6 G6:
	// The terrace tiles as TerraceChains last worked them out (call it first; null before the first): the road networks' ground keeps its
	// outline edges a terrace tile at a time from them, those TerraceTilesChangedSince names made again (CSCityGroundResident.h).
	const CSCity::FTerraceTileCache* TerraceTileCacheForGround() const { return TerraceTiles.Get(); }
	// End of CityEditGpu wave 6 G6.
	// A terrace level's top (cm).
	double TerraceTop(int16 Level) const { return double(Level) * double(TerraceStep); }
	bool HasTerraces() const
	{
		EnsureCpuCopy();
		return TerracePages.Num() > 0;
	}
	// The terrace cells over a world box: the first cell, how many each way, and their levels two to a word, row by row. False with
	// no terrace page over it.
	bool TerraceWindow(const FBox2D& Box, FIntPoint& OutFirst, FIntPoint& OutSize, TArray<uint32>& OutCells) const;
	// The ground's height under a point: the height map's (the terraces'; CSCityGround.h) where a road network makes ground.
	bool GroundHeightAt(const FVector2D& World, double& OutHeight) const;
	// A cell's level as painted (the CPU's copy caught up with the GPU first).
	int16 TerraceCell(int32 X, int32 Y) const;
	// A cell's level as the ground has it: as painted, unless a sharp corner cut square gave it to another (CSCityTerrace.h).
	int16 SquaredTerraceCell(int32 X, int32 Y) const;
	// The world boxes of the terrace pages with anything painted: where the ground is (CSCityGround.h).
	void TerracePageBoxes(TArray<FBox2D>& Out) const;
	// The cells of a rectangle of terrace cells (First, Size cells each way) that have nothing painted yet set to Levels, row by row
	// (TerraceNone: left as it is); what is painted stays. CityEditGpu B4 (wave 4 W): written on the GPU, a cell where it holds none when the pass
	// runs (CSCityFieldBrush.usf's fill); how many cells it was given a level for (a network gives levels only to cells with none: those it
	// sets). Undoable; whatever stands there is told.
	int32 FillEmptyTerraceCells(const FIntPoint& First, const FIntPoint& Size, TConstArrayView<int16> Levels);
	// CityEditGpu wave 12 (ACSRoadNetworkActor::PaintBaseFromRoads): the building cells of a rectangle (First, Size 4 m cells each way) given a
	// word in Words, row by row (its low 16 bits: the density byte and the size byte; 0: left as it is), take it where nothing is painted on any
	// of the four maps; what is painted stays. One pass on the GPU (CSCityFieldBrush.usf's fill); how many cells it gave a word to (those with
	// nothing painted in the CPU's copy, caught up first). Undoable; whatever stands there is told.
	int32 FillEmptyBuildingCells(const FIntPoint& First, const FIntPoint& Size, TConstArrayView<int16> Words);

	// CityEditGpu A1: the terrace cells on the GPU as the ground's passes read them (CSCityTerraceGpu.h): every page as TerraceAt has it,
	// the outlines worked out first if the terraces changed; the last copy where nothing changed since, else one made from it with the pages
	// that changed written again (their cells, or those squaring moved). Null with no terrace.
	TSharedPtr<CSCity::FTerraceFieldGpu> GpuTerraces() const;

	// CityEditGpu A2: the map in pieces made once and then only read, so that drawing it again after a dab makes only what the dab changed:
	// flat tiles (a terrace page's, or all of another channel's) or lines, each with the box round them.
	struct FMapTileSet
	{
		TArray<FMapTile> Tiles;
		FBox2D Box = FBox2D(ForceInit);
		// The tiles by colour (indices into Tiles), each colour drawn as one mesh.
		TArray<int32> ByColor;
	};
	struct FMapLineSet
	{
		TArray<FMapLine> Lines;
		FBox Box = FBox(ForceInit);
	};
	// What the map draws now of the channel the brush paints; while a stroke is on, what it draws itself of it (at the top of this file).
	void MapSets(TArray<TSharedPtr<const FMapTileSet>>& OutTiles, TArray<TSharedPtr<const FMapLineSet>>& OutLines) const;

	// Tests (CityEditGpu): how many changes whatever stands on the field was told of (Changed), the lines the map draws now, and the
	// terraces' copy on the GPU (null before the first).
	uint32 ChangesForTest() const { return Revision; }
	TArray<FMapLine> MapLinesForTest() const;
	const CSCity::FTerraceResident* TerraceResidentForTest() const { return TerraceGpu.Get(); }

	// CityEditGpu G4: the map's preview of a stroke drawn from the pages on the GPU, if something changed since it was last (the hook before
	// each frame calls it; tests may).
	void UpdateMapPreview();
	// CityEditGpu G4: what the map's proxy draws the preview with (UCSCityFieldMapComponent): its meshes (null before a stroke had one), the
	// material its edges are drawn in (M_CityFieldMap; null without it), whether it has pages now, and the box round them (world cm, up and
	// down a long way: the edges lie at their levels' tops).
	TSharedPtr<CSCity::FMapPreviewGpu> MapPreviewMeshes() const { return MapPreviewGpu; }
	UMaterialInterface* MapPreviewEdgeMaterial() const { return MapEdgeMaterial; }
	bool HasMapPreview() const;
	FBox MapPreviewBounds() const;
	// Tests (CityEditGpu G4): the readbacks on their way; the props' pool (null before the first); the preview's meshes and the pages it
	// draws of the channel the brush paints.
	int32 ReadbacksForTest() const { return Readbacks.Num(); }
	const CSCity::FPropResident* PropResidentForTest() const { return PropGpu.Get(); }
	TSharedPtr<CSCity::FMapPreviewGpu> MapPreviewForTest() const { return MapPreviewGpu; }
	TArray<FIntPoint> MapPreviewPagesForTest() const;

	// CityEditGpu G1: whether a stroke is on, or what the GPU wrote is still on its way back to the CPU's copy (at the top of this file): the
	// road networks wait meanwhile (RunUpdate). The first asks of every field in World and never waits itself. CityEditGpu B4 (wave 5 X): or
	// the outlines the GPU is working out of the cells as they are; the first starts that run if they are wanted and none is on its way.
	static bool IsReadbackPending(const UWorld* World);
	bool IsReadbackPending() const;
	// CityEditGpu B4 (wave 5 X): whether the GPU works the terraces' outlines out (CSCity.TerraceTilesGpu, and a renderer that can): at the top of
	// this file.
	static bool TerraceOutlinesOnGpu();
	// CityEditGpu wave 7 T7: terraces cut by roads (at the top of this file): whether roads cut them (CSCity.TerraceRoadCut); CityEditGpu wave 8
	// T8: what the roads' stage works out (CSCityTerraceCut.h's TerraceCut::EWork: the cut, and road squaring, CSCity.TerraceRoadSquare; 0:
	// none, no stage); a road network's roads changed over a world box (what its ground takes of them, old and new): where that reaches a painted
	// page, the cut is worked out again (a run the networks wait for, as for a stroke, which nothing here waits for).
	static bool TerraceRoadCutOn();
	static uint32 TerraceRoadWork();
	static void RoadsChanged(UWorld* World, const FBox2D& Box);
	void RoadsChanged(const FBox2D& Box);
	// CityEditGpu wave 7 T7. Tests: the cells the roads' cut moves, every tile's, as last worked out (it calls TerraceChains first); the run a
	// road's change called for started, waited for (the GPU idle) and taken, as the field's ticker and the networks take it in the editor.
	TMap<FIntPoint, int16> TerraceCutCellsForTest() const;
	void SettleTerracesForTest() const;
	// CityEditGpu wave 8 T8. Tests: how many outline runs have been started; whether one is kept that is a road's change alone and has not landed;
	// whether the cut is stale (a road changed since the run it was last taken from started).
	uint32 OutlineRunsForTest() const { return OutlineSerial; }
	bool RoadRunOnItsWayForTest() const;
	bool CutStaleForTest() const { return bCutStale; }
	// CityEditGpu wave 9 T8. Tests: how many bounded runs of a road's change alone (CSCityTerraceCut.h's "Bounded") were started, taken, and let
	// go of not whole (the next then works over every page); the cells the cut moved as cut (before road squaring), every tile's, as last worked
	// out; a tiles' size in place of the networks' ground tile (0: theirs).
	// CityEditGpu C3. Tests: the road maps that cut, given in place of the networks' (unset: the networks'; tell RoadsChanged after a write);
	// how long a road's change alone waits for their mirrors (seconds; below zero: CSCity::TerraceCut::RoadRunWaitSeconds).
	TFunction<void(TArray<CSCity::FTerraceCutNetIn>&)> CutMapsForTest;
	double RoadRunWaitSecondsForTest = -1.0;
	uint32 BoundRunsStartedForTest() const { return BoundRunsStarted; }
	uint32 BoundRunsTakenForTest() const { return BoundRunsTaken; }
	uint32 BoundRunsDroppedForTest() const { return BoundRunsDropped; }
	TSet<FIntPoint> TerraceCutMovedForTest() const;
	int32 TerraceTileCellsForTest = 0;
	// CityEditGpu wave 9 T8. Tests: whether the cells the ground reads where they are not as painted (SquaredCells, made again a page at a time
	// where they can have changed) are those made all at once from the cut and the tiles kept (TerraceChains first).
	bool SquaredCellsWholeForTest() const;
	// CityEditGpu G1: the CPU's copy caught up with the GPU: whatever is on its way back waited for (the GPU idle first), in order. On the
	// game thread; elsewhere it does nothing (Find calls it, before anything reads the field on other threads). CityEditGpu B4 (wave 5 X): the
	// outlines the GPU is working out of the cells as they are too (landed, not yet taken: TerraceChains takes them).
	void EnsureCpuCopy() const;
	// Tests (CityEditGpu G1): the 4 m field's pool on the GPU (null before the first copy), and a cell's byte as the CPU's copy has it now,
	// without waiting for anything (Layer: 0 the cell, 1 the building style, 2 the height).
	const CSCity::FFieldResident* FieldResidentForTest() const { return FieldGpu.Get(); }
	uint8 FieldByteForTest(int32 CellX, int32 CellY, int32 Layer) const;
	// Tests (CityEditGpu wave 8 L8): the building maps' pool on the GPU (null before the first), and a cell's word as the CPU's copy has it
	// now, without waiting for anything.
	const CSCity::FBuildingMapsResident* BuildingResidentForTest() const { return BuildingGpu.Get(); }
	uint32 BuildingCellForTest(int32 CellX, int32 CellY) const;
	// Tests (CityBitmapLayout step 3): the building bitmap's pool on the GPU, synced with the CPU's copy (caught up first) and read back (it waits
	// for the GPU), each page's bytes.
	TMap<FIntPoint, TArray<uint8>> BitmapOnGpuForTest() const;

	// CityLotEdit (2026-11-27; CSCityManualLot.h, CSCityManualLots.h, CSCityManualFacades.h): the manual buildings, a table the GPU holds and this
	// field owns, and their components (the user's rulings: 「数据权威在gpu」, 「让属性场actor拥有手动楼 组件」).
	//  - AddManualLot puts one in: an id of the field's own, its facade written, the box it keeps told (ManualLotsChanged: the road networks derive
	//    their plots there again, which read the table on the GPU and give way to it, and write their ground and streets there again; the streets
	//    of no network lay themselves out again).
	//  - MoveManualLot hands the GPU a drag's step, nothing else; EndManualEdit reads the moved ones back into the CPU's copy and then tells what
	//    stands over the boxes they left and came to, and writes their facades where they now stand. The road networks wait for that readback
	//    (IsReadbackPending), so that what they read of the CPU's copy is the GPU's.
	//  - RemoveManualLot takes one out. Each edit Modify()s the field first: the CPU's copy as it was is what an undo puts back (the table and the
	//    facades made again from it, PostEditUndo), and what landed since what a redo does (PreEditUndo lands it first).
	//  - HeatManualLot: drawn by a page of its own that follows Parent (a handle) while it is handled; CoolManualLot: back into its page, once a
	//    readback of it on its way has landed. Hot again before its cooling scan is back, that scan writes its hot page: it stays hot.
	//  - SetManualLook sets what the plots' handles' panel sets (FCSCityManualLotLook; the user's 11-30: 「先暂时做8个最重要的参数」): the CPU's
	//    copy (Modify()d first; what was on its way landed first) and, its height or setback changed, the GPU's slot; its facade written again
	//    (hot: its own page at once; else once its scan is back); its setback changed, what stands over its plot's box as it was and as it is told
	//    once bFinished (the steps of an interactive change, a slider's, wait for its last, as a drag's do). False: no such building, or one a
	//    drag is moving (its edit not ended).
	//  - Where each stands is the GPU's, as a building placed by hand's is (CSCityBuildingPrint.h; the user's ruling of 11-18: every building on
	//    the ground keeps off the paths and the terraces' sides): its building's Width by Depth rectangle scanned, a slot a building in one table,
	//    after each edit (then written where it stands, whatever the scan found, or let go there if it cannot be built) and wherever the field,
	//    a path or a terrace changed over it (ManualGroundChanged, from GroundChanged: written again only where the scan found a change). Not
	//    built is still kept: its plot still cuts the batch plots under it. A hot one is never scanned (it follows its handle); going back cold is
	//    its scan's.
	/** How many manual buildings the field holds. */
	UPROPERTY(VisibleAnywhere, Category = "City Field|Manual Buildings")
	int32 NumManualLots = 0;

	// HotParent: put in hot (a batch plot's handle being dragged: drawn by a page following it from the first).
	int64 AddManualLot(FCSCityManualLot Lot, USceneComponent* HotParent = nullptr);
	bool MoveManualLot(int64 Id, const FVector& Delta);
	void EndManualEdit();
	bool RemoveManualLot(int64 Id);
	void HeatManualLot(int64 Id, USceneComponent* Parent);
	void CoolManualLot(int64 Id);
	bool SetManualLook(int64 Id, const FCSCityManualLotLook& Look, bool bFinished = true);
	// The CPU's copy, caught up with the GPU first.
	const FCSCityManualLot* FindManualLot(int64 Id) const;
	const TArray<FCSCityManualLot>& GetManualLots() const;
	// The CPU's copy as it is, nothing landed or waited for (a frame's look: the handles' panel). Its look is the CPU's own: only where it
	// stands comes back from the GPU.
	const FCSCityManualLot* PeekManualLot(int64 Id) const;
	// Whether it can be built where it stands, as its scans last found (true before the first).
	bool IsManualLotBuilt(int64 Id) const;
	// Whether a page following its handle draws it (cooled: until its cold write has landed).
	bool IsManualLotHot(int64 Id) const;
	// What the manual buildings keep (each one's plot grown by its setback, world cm, counter-clockwise), from the CPU's copy caught up first:
	// for what still lays out round them on the CPU (the streets, the alley regions, the ground's inputs). Within: only those whose box meets it.
	void ManualReservations(TArray<TArray<FVector2D>>& Out, const FBox2D* Within = nullptr) const;
	// The table on the GPU (null before the field registered).
	TSharedPtr<CSCity::FManualLotsGpu> ManualLotsGpu() const { return ManualGpu; }
	// The field in World, made there if it has none (an editor's world: an empty field, nothing painted; the user's ruling of 11-27,
	// 「自动建一个」).
	static ACSCityFieldActor* FindOrMake(UWorld* World);
	// A kit the manual buildings' facades waited for is in.
	void ManualKitsReady();
	// The field, a path or a terrace changed over a world box: the manual buildings it reaches scanned (above).
	void ManualGroundChanged(const FBox2D& Box);
	// Tests: the manual buildings' facades.
	const CSCity::FManualFacades* ManualFacadesForTest() const { return ManualFacades.Get(); }

	// The editor's brush (PCGEditorProcess) listens.
	static FCSCityFieldPaintRequest OnPaintRequest;

	virtual void PostRegisterAllComponents() override;
	virtual void Destroyed() override;
	// CityEditGpu G1, G4: the fences (at the top of this file), and the readbacks and the preview's hook let go of.
	virtual bool Modify(bool bAlwaysMarkDirty = true) override;
	virtual void PreSave(FObjectPreSaveContext ObjectSaveContext) override;
	virtual void PreDuplicate(FObjectDuplicationParameters& DupParams) override;
	virtual void BeginDestroy() override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	virtual void PreEditUndo() override;
	virtual void PostEditUndo() override;
#endif

private:
	UPROPERTY()
	TMap<FIntPoint, FCSCityFieldPage> Pages;

	UPROPERTY()
	TMap<FIntPoint, FCSCityTerracePage> TerracePages;

	// The ground prop layers (CSCityGroundProps.h).
	UPROPERTY()
	TMap<FIntPoint, FCSCityPropPage> PropPages;

	// CityEditGpu wave 8 L8: the four building maps (CSCityFieldBuildingMaps.h).
	UPROPERTY()
	TMap<FIntPoint, FCSCityBuildingPage> BuildingPages;

	// CityBitmapLayout step 3: the building bitmap (CSCityFieldBuildingBitmap.h).
	UPROPERTY()
	TMap<FIntPoint, FCSCityBitmapPage> BitmapPages;

	uint32 Revision = 1;
	FBox2D StrokeBox = FBox2D(ForceInit);
	// The terraces' own revision: their outlines are worked out again only when they change.
	uint32 TerraceRevision = 1;
	mutable uint32 ChainsRevision = 0;
	mutable TSharedPtr<TArray<CSCity::FTerraceChain>> Chains;
	// The cells cutting the outlines' sharp corners square gave to another level (CSCityTerrace.h), by page: each cell's level now.
	mutable TMap<FIntPoint, TMap<FIntPoint, int16>> SquaredCells;
	// The level a terrace stroke paints, once it has started.
	int16 StrokeTerrace = MIN_int16;
	bool bStrokeTerrace = false;

	// CityEditGpu B4 (wave 4 W): the outlines a tile at a time (at the top of this file): the tiles as last worked out and whether with the
	// squaring on; the tiles' size as last looked at, and the frame it was; the tiles noted to be worked out again (with the ring round them), or
	// every one; the log of the tiles that came out different, each with the revision it came out at (every one after TerraceLogFloor), and
	// whether the next working out puts the floor at its own revision.
	mutable TSharedPtr<CSCity::FTerraceTileCache> TerraceTiles;
	mutable bool bTerraceTilesSquare = true;
	mutable int32 TerraceTileCellsSeen = 0;
	mutable uint64 TerraceTileCellsFrame = MAX_uint64;
	mutable TSet<FIntPoint> DirtyTerraceTiles;
	mutable bool bTerraceTilesAll = true;
	mutable TArray<TPair<uint32, FIntPoint>> TerraceTileLog;
	mutable uint32 TerraceLogFloor = 0;
	mutable bool bTerraceLogAll = false;
	// The tiles a write of the cells First .. Last (both in) reaches noted, to be worked out again.
	void TerraceCellsWritten(const FIntPoint& First, const FIntPoint& Last);
	// The tiles' size, looked at again once a frame at most (bNow: now).
	int32 TerraceTileCellsInUse(bool bNow) const;

	// CityEditGpu B4 (wave 5 X): the outlines worked out on the GPU (at the top of this file): every write of terrace cells counted, the
	// cache's own way (the GPU's or the CPU's), the run started last and the serial of the runs, and whether the map drew the lines it drew
	// before because a run was on its way.
	mutable uint32 TerraceWrites = 0;
	mutable bool bTerraceTilesGpu = false;
	mutable TSharedPtr<CSCity::FTerraceOutlineRun> OutlineRun;
	mutable uint32 OutlineSerial = 0;
	mutable bool bMapLinesWaited = false;
	// What working the outlines out would do now (CSCityTerraceTilesGpu.h's FTerraceOutlineRun::Work; 0 nothing), with the tiles' size and the
	// squaring it would take.
	uint8 OutlineWork(int32& OutTileCells, bool& bOutSquare) const;
	// Whether the run started last works out exactly that, of the cells as they are.
	bool OutlineRunFits(uint8 Work, int32 TileCells, bool bSquare) const;
	// A run for it started (it takes the place of the last).
	void StartOutlineRun(uint8 Work, int32 TileCells, bool bSquare) const;
	// A run started if the GPU's outlines are wanted and none fits (not in the middle of a stroke: its end starts one).
	void KickOutlines() const;
	// The run on its way landed if it is back, never waiting (FTerraceTilesGpuRun::Poll): IsReadbackPending's askers and the field's ticker
	// bring it on themselves, not only the writes' ticker.
	void LandOutlines() const;
	// Whether the GPU's outlines are wanted and have not landed; whether a run of the cells as they are is on its way.
	bool OutlinesWaited() const;
	bool OutlineRunPending() const;
	// The run for this work landed, waited for if need be (at the top of this file); null where none could come back whole.
	CSCity::FTerraceTilesGpuResult* LandedOutlines(uint8 Work, int32 TileCells, bool bSquare) const;
	// A run's landing (the writes' ticker, or a wait): kept for TerraceChains if it is the last started.
	void OutlinesLanded(uint32 Serial, CSCity::FTerraceTilesGpuResult&& Result);
	// The field's ticker (PollReadbacks) running; on each tick, a run started if one is wanted, and the map drawn again once it has landed.
	void StartFieldTicker();
	void PollOutlines();

	// CityEditGpu wave 7 T7: terraces cut by roads (at the top of this file): the cells the cut moves, by terrace tile, as last worked out; whether
	// it is to be worked out again with no cell written (a road changed, the step); whether the tiles kept were worked out with it; the GPU's sums
	// of each terrace tile's cut cells (CSCityTerraceCut.h); the box of what the cut changed, told on the field's next tick (GroundChanged).
	mutable TMap<FIntPoint, TMap<FIntPoint, int16>> CutCells;
	mutable bool bCutStale = false;
	// CityEditGpu wave 8 T8: the roads' changes counted apart from the cells' writes (at the top of this file): a run keeps the count it started
	// at, and a road changed since leaves the cut stale once that run is taken.
	mutable uint32 RoadWrites = 0;
	mutable uint32 TerraceTilesRoadWork = 0;
	mutable TSharedPtr<CSCity::FTerraceCutTable> CutTable;
	mutable FBox2D CutChangedBox = FBox2D(ForceInit);
	// CityEditGpu C3 (at the top of this file): the road maps that cut, the networks' in their order; the roads the last run (or the CPU's
	// twin) was made with, which the next is made from; since when a road's change alone waits for the maps' mirrors (0: it does not); how many
	// roads the grid bins nowhere each network was last warned of.
	void CutMaps(TArray<CSCity::FTerraceCutNetIn>& Out) const;
	mutable TSharedPtr<const CSCity::FTerraceCutRoads> LastRoads;
	mutable double RoadRunWaitSince = 0.0;
	mutable TMap<FString, int32> WarnedUnbinned;
	// The roads of the maps as their mirrors have them now, made from LastRoads (each mirror caught up with its map, or false), unbinned roads
	// warned of.
	bool TakeCutRoads(const TArray<CSCity::FTerraceCutNetIn>& Nets, TSharedPtr<const CSCity::FTerraceCutRoads>& OutRoads) const;
	// The cut worked out on the CPU (CSCityTerraceCut.h's twin) into CutCells by terrace tile (TileCells wide), the tiles whose cut cells came out
	// different added to OutChanged (the pages of their cells, before and after, to OutPages; CityEditGpu wave 9 T8: the cells to OutCells).
	void CutOnCpu(int32 TileCells, TSet<FIntPoint>& OutChanged, TSet<FIntPoint>& OutPages, TSet<FIntPoint>& OutCells) const;
	// CityEditGpu wave 9 T8: bounded stages (CSCityTerraceCut.h's "Bounded"): what the cut was last worked out with (the roads and the step of the
	// run taken last, or of the CPU's twin; null: not known, and a road's change works over every page); the cells it moved as cut (before road
	// squaring) by terrace tile, as last worked out, kept as CutCells is; whether the next road's change works over every page (a bounded run
	// came back not whole: let go of, the cut still stale); the runs counted (tests).
	mutable TSharedPtr<CSCity::FTerraceCutRunInfo> CutTaken;
	mutable TMap<FIntPoint, TArray<FIntPoint>> CutMovedCells;
	mutable bool bRoadRunWhole = false;
	mutable uint32 BoundRunsStarted = 0;
	mutable uint32 BoundRunsTaken = 0;
	mutable uint32 BoundRunsDropped = 0;
	// Whether any page's margins fit what a bounded stage may take (CSCity::TerraceCutBoundFits), for the pages and tiles' size BoundFitKey sums.
	mutable uint64 BoundFitKey = 0;
	mutable bool bBoundFits = true;
	// The layout of a bounded stage for a road's change alone over Pool (every page the GPU has as painted) with Roads (the road maps' now), from
	// the CPU's copy of the cells; false (and why, logged): every page.
	bool BoundRoadRun(const TArray<FIntPoint>& Pool, const CSCity::FTerraceCutRoads& Roads, int32 TileCells, CSCity::FTerraceCutBound& Out) const;

	void CompactTerracePages();
	int16 TerraceLevelOf(float TopCm) const;
	// A cell's level as the CPU's copy has it now, not waiting for anything (the loops over many cells).
	int16 TerraceCellAsIs(int32 X, int32 Y) const;

	// A stroke on the prop layers: its box.
	FBox2D PropStrokeBox = FBox2D(ForceInit);
	// CityEditGpu G4: the prop layers' copy on the GPU (CSCityFieldProps.h), made when first asked for.
	mutable TSharedPtr<CSCity::FPropResident> PropGpu;
	CSCity::FPropResident& PropResident() const;

	// CSCityFieldProps.cpp. Layer: 0 type, 1 density, 2 dirt.
	void FillProps(const FBox2D& Box, int32 Layer, float Value);
	void PaintPropBox(const FBox2D& Box);
	// False for the field's other channels.
	bool PaintPropDab(const FVector2D& World);
	void EndPropStroke();
	void ErasePropBox(const FBox2D& Box);
	void ClearProps();
	void DropEmptyPropPages();
	FBox2D PropPagesBox() const;
	// False for the field's other channels. Skip: pages left out (the map's preview draws them).
	bool BuildPropMap(TArray<FMapTile>& Out, const TSet<FIntPoint>* Skip = nullptr) const;
	// CityEditGpu G4: the map's colours of the prop layer the brush paints (CSCityFieldMap.usf), and that layer; false for the other channels.
	bool PropMapPalette(TArray<uint32>& Out, int32& OutLayer) const;
	// CityEditGpu G4: a readback of the prop layers landed in the CPU's copy.
	void LandPropReadback(const CSCity::FPageReadback& Readback);
	// A load or an undo brought the pages back as they were saved: emptied layers dropped, counted, the road networks told.
	void PropsReloaded();
	// The road networks over a box of prop cells are told; nothing else reads these layers.
	void PropsChanged(const FBox2D& Box);

	// CityEditGpu wave 8 L8, CSCityFieldBuildingMaps.cpp: the building maps' copy on the GPU, made when first asked for; a box's cells of one map
	// (a CSCity::EBuildingMap) set to Value (taken off at 0); a dab of the brush (false for the field's other channels); every map off a box's
	// cells; all of them gone; the pages emptied dropped; a readback landed in the CPU's copy; the box round the pages; the map's tiles and colours
	// of the map the brush paints (false for the other channels); a load or an undo put the pages back; the brush's value of a map.
	mutable TSharedPtr<CSCity::FBuildingMapsResident> BuildingGpu;
	CSCity::FBuildingMapsResident& BuildingResident() const;
	void FillBuildingMap(const FBox2D& Box, uint8 Layer, double Value);
	bool PaintBuildingDab(const FVector2D& World);
	void EraseBuildingBox(const FBox2D& Box);
	void ClearBuildingMaps();
	void DropEmptyBuildingPages();
	void LandBuildingReadback(const CSCity::FPageReadback& Readback);
	FBox2D BuildingPagesBox() const;
	bool BuildBuildingMap(TArray<FMapTile>& Out, const TSet<FIntPoint>* Skip = nullptr) const;
	bool BuildingMapPalette(TArray<uint32>& Out, int32& OutLayer) const;
	void BuildingPagesReloaded();
	double BrushBuildingValue(uint8 Layer) const;

	// CityBitmapLayout step 3, CSCityFieldBuildingBitmap.cpp: the building bitmap's pool on the GPU, made when first asked for; a box's cells set to
	// Value (CSCity::BuildingBitmapByte's); a dab of the brush (false for the field's other channels); a box's cells taken off; all of it gone; the
	// pages emptied dropped; a readback landed in the CPU's copy; the map's tiles and colours of it (false for the other channels); a load or an
	// undo put the pages back. None tells what stands there (Changed): nothing reads the bitmap yet.
	mutable TSharedPtr<CSCity::FBuildingBitmapResident> BitmapGpu;
	CSCity::FBuildingBitmapResident& BitmapResident() const;
	void FillBuildingBitmap(const FBox2D& Box, double Value);
	bool PaintBuildingBitmapDab(const FVector2D& World);
	void EraseBuildingBitmapBox(const FBox2D& Box);
	void ClearBuildingBitmap();
	void DropEmptyBitmapPages();
	void LandBitmapReadback(const CSCity::FPageReadback& Readback);
	bool BuildBuildingBitmapMap(TArray<FMapTile>& Out, const TSet<FIntPoint>* Skip = nullptr) const;
	bool BuildingBitmapPalette(TArray<uint32>& Out) const;
	void BitmapPagesReloaded();

	// CityEditGpu G4: the box tools, a pass a layer on the GPU (at the top of this file): the cells of a box in the 4 m field's Layer (the bits
	// of Mask set to Value's), or a terrace level in the cells whose middles lie in it.
	void Fill(const FBox2D& Box, uint8 Mask, uint8 Value);
	void FillHeights(const FBox2D& Box, int8 Value);
	void FillStyles(const FBox2D& Box, uint8 Value);
	void FieldBox(const FBox2D& Box, int32 Layer, uint8 Mask, uint8 Value);
	void TerraceBox(const FBox2D& Box, int16 Level);
	// A box tool's write: a stroke of one dab of its own on the kind's pool, made its pages at once, and read back. Whether it wrote.
	bool WriteBox(CSCity::EPageKind Kind, const CSCity::FPageDab& Dab);
	CSCity::FPagePool* PoolOf(CSCity::EPageKind Kind) const;
	void DropEmptyPages();
	FBox2D BrushBox() const;
	FBox2D PaintedBox() const;
	uint8 ValueAt(const FVector2D& World) const;
	// Whatever stands over a box of cells is told, and the map drawn again.
	void Changed(const FBox2D& Box);
	void RedrawMap();

	// CityEditGpu A4: while an edit writes several layers (EraseBox), Changed only gathers the box round what they changed; told once after.
	bool bHoldChanged = false;
	FBox2D HeldBox = FBox2D(ForceInit);

	// CityEditGpu A1: the terraces' copy on the GPU (CSCityTerraceGpu.h), made when first asked for, and the pages to write again in it.
	mutable TSharedPtr<CSCity::FTerraceResident> TerraceGpu;
	CSCity::FTerraceResident& TerraceResident() const;
	// Every page's painted cells changed (a load, an undo, a clear): their copy on the GPU and every terrace tile's outlines are made again. (A page's own, TerracePageChanged, went with the CPU's last cell writes: CityEditGpu B4, wave 4 W.)
	void TerracePagesReplaced();
	// How many times the outlines were worked out (TerraceOutlineRevision).
	mutable uint32 Vectorizations = 0;

	// CityEditGpu B4 (wave 4 W): the map's terrace outlines' lines a terrace tile at a time, a tile's made again only when it came out
	// different (TerraceChains notes those, or all), and all of them in the tiles' order at the outlines' revision (TerraceOutlineRevision)
	// they were drawn from. (The map's terrace fill, a page's tiles at a time since CityEditGpu A2, went on 2026-12-07: MapSets.)
	mutable TMap<FIntPoint, TSharedPtr<const FMapLineSet>> MapOutlineTiles;
	mutable TSet<FIntPoint> MapLinesStale;
	mutable bool bMapLinesAll = true;
	mutable TArray<TSharedPtr<const FMapLineSet>> MapOutline;
	mutable uint32 MapOutlineRevision = MAX_uint32;
	const TArray<TSharedPtr<const FMapLineSet>>& MapOutlineLines() const;
	// A terrace stroke on the map: the lines from before it, off the pages it has reached.
	bool bMapStroke = false;
	TArray<TSharedPtr<const FMapLineSet>> MapStrokeOld;
	void EndMapStroke();

	// CityEditGpu G4: the map's preview (at the top of this file): the pages a stroke has reached, by pool (CSCity::EPageKind), until what it
	// wrote has landed; whether it has to be drawn again, and whether it has drawn anything; its meshes (made when first asked for), the hook
	// before each frame that draws it, and the material its edges are drawn in, loaded when the field registers in an editor
	// (NonTransactional: a transaction carries Transient properties, and undoing one that took the field before it was loaded would put it
	// back to null).
	TSet<FIntPoint> MapPreviewPages[5];
	bool bMapPreviewDirty = false;
	bool bMapPreviewDrawn = false;
	TSharedPtr<CSCity::FMapPreviewGpu> MapPreviewGpu;
	FDelegateHandle MapPreviewHook;
	UPROPERTY(Transient, NonTransactional)
	TObjectPtr<UMaterialInterface> MapEdgeMaterial;
	// The pages a dab reached join the preview (the map drawn again when there are more of them).
	void AddMapPreview(CSCity::EPageKind Kind, const TArray<FIntPoint>& Reached);
	// The pool the map shows now.
	CSCity::EPageKind MapKind() const;
	// The colours the map draws the channel the brush paints in, and each value's place among them (CSCityFieldGpu.h's FMapPreviewDraw).
	void MapPreviewPalette(CSCity::EPageKind Kind, CSCity::FMapPreviewDraw& Draw) const;
	void MapPreviewBeforeFrame(UWorld* InWorld);
	void StopMapPreviewHook();

	// CityEditGpu G1: bumped at the end of each stroke or box the GPU wrote, so that the transaction it ends in is never taken for one that
	// changed nothing while its cells are still on their way (a transaction carries Transient properties; a save does not).
	UPROPERTY(Transient)
	int32 StrokeSerial = 0;
	// CityEditGpu G1: the 4 m field's copy on the GPU (CSCityFieldGpu.h), made when first asked for.
	mutable TSharedPtr<CSCity::FFieldResident> FieldGpu;
	CSCity::FFieldResident& FieldResident() const;
	// CityEditGpu G1, G4: what the strokes and boxes wrote, on its way back from the GPU, in the order they went, and the ticker that lands it.
	TArray<TSharedRef<CSCity::FPageReadback>> Readbacks;
	FTSTicker::FDelegateHandle ReadbackTicker;
	// A stroke is on (its first dab on the GPU until EndPaintStroke); one (or a box) has ended and what it wrote is not all back; the GPU wrote
	// something in the one on; readbacks are landing.
	bool bStrokeOn = false;
	bool bStrokeEnding = false;
	bool bStrokeWrote = false;
	bool bLanding = false;
	// The first dab of a stroke on a pool: what changed on the CPU goes up first, so that the stroke builds on it.
	void BeginGpuStroke(CSCity::EPageKind Kind);
	// What a stroke wrote on the GPU made the pages, and (bReadBack) read back once: at its end, or in its middle for an edit on the CPU (its
	// next dab starts again from them and from what the edit wrote).
	void EndGpuStrokes(bool bReadBack = true);
	// CityEditGpu G4: what the strokes on have written so far read back, those that wrote since they were last.
	void PeekGpuStrokes();
	// An undo put the pages back: a stroke on the GPU is over, and nothing still on its way may land over them.
	void DropGpuStroke();
	void QueueReadback(const TSharedRef<CSCity::FPageReadback>& Readback);
	// The ticker's: what is back lands; whether any is still on its way.
	bool PollReadbacks();
	// What is back lands, in order, up to the first still on its way (with bWait none is: the GPU waited for); after the last of an ended
	// stroke, the stroke is finished.
	void LandReadbacks(bool bWait);
	void LandReadback(const CSCity::FPageReadback& Readback);
	void FinishStroke();
	void StopReadbacks();

	// CityLotEdit: the manual buildings (above). Their copy on the CPU (what is saved and undone) and the next id; the table on the GPU and the
	// facades, made when the field registers; the components the facades keep (garbage collection: never saved, copied or undone); an edit's
	// boxes (each moved one's box as the edit found it, and the steps handed out since); the ones to go back cold once their readback is in.
	UPROPERTY()
	TArray<FCSCityManualLot> ManualLots;

	UPROPERTY()
	int64 NextManualLotId = 1;

	TSharedPtr<CSCity::FManualLotsGpu> ManualGpu;
	TSharedPtr<CSCity::FManualFacades> ManualFacades;

	UPROPERTY(Transient, DuplicateTransient, NonTransactional, TextExportTransient)
	TArray<TObjectPtr<UCSGpuInstancedMeshComponent>> ManualFacade;

	// Bumped at each edit's end, so that the transaction it ends in is never taken for one that changed nothing while the moves are still on their
	// way back (as StrokeSerial).
	UPROPERTY(Transient)
	int32 ManualEditSerial = 0;

	TMap<int64, FBox2D> ManualEditBoxes;
	TMap<int64, FVector> ManualEditSteps;
	// The boxes an interactive change of a setback has covered so far (SetManualLook), told at its last step.
	TMap<int64, FBox2D> ManualLookBoxes;
	TSet<int64> ManualCoolAfterRead;
	// Where each stands as its scans found it (CSCity::ELotSite), the edits each has had (a scan an edit has since followed writes nothing),
	// those to go back cold when their scan lands, and the table the scans keep their fingerprints in.
	TSharedPtr<CSCity::FGpuDirtyTable> ManualPrint;
	TMap<int64, uint8> ManualSites;
	TMap<int64, uint32> ManualScanEdits;
	TSet<int64> ManualCooling;
	void ScanManualLots(const TArray<int64>& Ids, bool bEdit);
	void ManualScanned(TConstArrayView<FIntPoint> Keys, const TArray<CSCity::FBuildingPrintResult>& Results, const TArray<uint32>& Edits, bool bEdit);
	// The table and the facades made (once), and made again from the CPU's copy (a load, an undo).
	void EnsureManual();
	void ManualLotsReloaded();
	void ManualReadLanded(const CSCity::FManualLotsRead& Read);
	// What stands over a box a manual building left or came to is told.
	void ManualLotsChanged(const FBox2D& Box);
	int32 ManualIndexOf(int64 Id) const;
};
