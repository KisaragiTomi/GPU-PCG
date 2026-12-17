// Buildings put together from a facade kit (UCSCityFacadeKit) on the GPU, as the roads are. The CPU only says what stands where:
// each building's box, seed and whatever is asked of it by hand. Compute passes (Shaders/Private/CSRoad/CSCityFacade.usf) do the
// rest: draw its massing (which bays of its grid each storey keeps), read the city's attribute field (ACSCityFieldActor: which
// faces stand out, which corner style) and walk the outlines, a thread per bay, into modules. As with the roads' refinement, one
// pass counts what each slot gets, the counts come back without waiting, and another writes that many into each slot's GPU
// instance source, which a UCSGpuInstancedMeshComponent per slot draws. A slot with nothing in it has no buffers and no component.
// Nothing waits for the render thread or the GPU: what was drawn stays drawn until the new write has landed (CSMeshWrite.h).
//
// A kit's Attachments (air conditioners, signs) go on in the same write, on the GPU too: the count pass also counts the pieces
// tried on the modules' placement regions, at the heights each piece's data asset prefers; then the tries are fitted to the
// walls, the ones whose boxes would meet are weighed against each other until none of those kept meet, and the kept ones are
// written to a slot per mesh after the modules' (CSCityFacade.usf has the passes).
//
// Styles (2026-11-12): the field's building-style layer says which of several kits a stretch of the city is put together from. Each
// building votes once for a style over the cells along all its walls and is then all that one kit, so two kits never meet on one wall:
// Night City almost never joins kits of different families cleanly (4% of the joints measured; Scripts/NightCity/nc_joints.py), and
// keeps a wall one kit (95% of its joints). Within its kit a building's sides and back may be plainer (SideWindowChance,
// BackWindowChance). Air blocks over the street (CSCityAirLots.h) are buildings with nothing on the ground, written alongside.
//
// Pipes (2026-11-13, FCSCityFacadePipes): the same pass writes a wall's pipe system, if it has one, from the thread of the wall's
// first cell, into four more slots (a straight length, an elbow, a tee, a bracket, each placed by a frame of its own rather than by
// its box). Where they go is worked out again wherever it is needed (CSCityFacade.usf, FacadePipesOf), so the attachments keep out
// of them without a buffer between the passes.
//
// The placeable surfaces' cover (user ruling 11-13: where buildings overlap, the overlapped part is no placeable surface, and that
// belongs to everything that depends on placeable surfaces): one query of what the write's other buildings hold, by their own
// massing (the cells each tier keeps, from under the base or the tier's floor to its parapet's top), which the attachments' boxes
// and the pipes' runs keep out of, and the links will. A building of another style kit's bank, whose massing this bank does not have,
// holds its whole box. CSCityFacade.usf, FacadeOtherSpanAt and the functions round it.
//
// Standing out of the walls (2026-11-16): a kit with bPlacedByOrigin places its corner pieces, parapet and plinth by their mesh's
// origin (the Night City simple models are made with their outside at Y = 0, an outer corner's corner at the origin), so that what of
// a mesh reaches past it stands out by as much: a fixed depth, the mesh's own, never stretched. The passes know such a slot by its size's
// .w (2: FacadeByOrigin) and take everything from its box: where it is held (FacadeHeldAt) and how far it reaches inside and out
// (FacadeSlotReach), which is a corner's width and depth too. A corner piece takes off the walls' end bays only what of it lies inside;
// the attachments on it are fitted to it where it is; a pipe keeps off a parapet that stands out past its back (it ends under it) and
// off an inner corner's piece. Where a tier's parapet stops because the tier above starts on the same wall (a setback's side flush
// with the tier below), the upper tier's corner piece standing out of that wall would hang in the air past the parapet's end: the
// parapet goes on under it (CSCityFacade.usf, FacadeParapetSpan; the attachments do not look for that stretch, AttachWallModuleAt).
// City.FacadeByOrigin.
//
// A kit's tables (CityEditGpu A5, 2026-11-18): what the passes need of a kit (KitShape: 37 meshes' boxes, every attachment checked, the
// placement regions' triangles and their area sums) and its hash are worked out once (FindKitTables, CSCityFacadeKit.cpp) and kept by the
// kit until it, or a data asset or mesh they were read from, changes. Before, they were worked out (1 + style kits) times a batch-building
// update, once a street layout, once a bank of every write and twice in CheckAttachments (not measured on its own: it was part of the
// 11.9 ms the buildings took a drag round on Palmsland on 11-17). What keeps them right is what kept KitHash right when it read everything
// every time: the key is the kit's own fields (a fingerprint, so a change made in code without telling anyone counts too) and a revision
// that every edit of a kit, an attachment or placement profile, a placement binding or a mesh the tables read moves (property changes,
// Modify, undo and redo, a mesh rebuilt, objects replaced, packages reloaded); an attachment or placement profile changed in code with no
// notice is not seen until one of those. The meshes the attachments need are soft references: they are loaded without waiting,
// when the kit loads or is first asked for, and until they are in FindKitTables gives nothing and whoever asked waits as it is (a network
// leaves its batch buildings as they stand, a street or a building leaves what it last wrote), then builds again once they have landed;
// automation tests and commandlets wait for the load instead. A package that comes back without its mesh leaves the piece out, as
// LoadSynchronous failing did, and is asked for again only after one of those edits or once the asset comes in after all; a load landing
// moves no revision, so other kits' tables stand. KitShape and AttachKit themselves still work everything out there and then.
//
// Stable instance buffers (CityEditGpu A10): a write's components keep their buffers and their render state when a rewrite comes out about
// the same. A slot's capacity goes in steps (32, 48, 64, 96, 128, ...: the smallest with a quarter more room than its count) and is held
// while the count stays between a quarter of it and all of it; the box the components are given is what the write's buildings may fill
// (the parapet over the top, the modules round them, what stands out of the walls), grown out to a 16 m grid about the write's origin, and
// a component keeps the box it holds while that still holds them and is no more than a step larger each way. A rewrite that moves a
// building or two then lands as a notification (UCSGpuInstancedMeshComponent::NotifyInstanceSourceChanged): on the Nanite path a GPU-Scene
// write and no new proxy (a proxy is made again only when the capacity, which is its GPU-Scene slot count, changes); on the classic path
// no new layout and no upload. Before, the box was the write's exact union, so nearly every rewrite gave each slot a new source.
//
// One write, every bank (CityEditGpu B6, 2026-11-23). A write with style kits used to be a write a bank: each bank rounded every building
// to its kit, laid out every building's threads, uploaded the buildings, drew every building's massing and vote (twice: once to count,
// once to write) and dispatched every building's bays, a bank's own and the others' alike, and the CPU worked out each bank's box from
// Block.Height with its own rounding of the storeys. Now a write is one job (CSCityFacade.cpp, FFacadeJob):
//  - The buildings go up once, each with its box's height rather than its storeys. The prepare pass (a thread a building) has its walls
//    vote for a style, which is its bank, rounds its box to that kit's bays and storeys (half up, as FMath::RoundToInt32), draws its
//    massing from that kit's odds, writes that kit's storey heights and parapet with it, and merges the box its modules may fill (the
//    formula the CPU had) into its bank's with atomics. The bank scan (a thread a bank) lists each bank's buildings in the write's order
//    with the thread each one's first bay is, and its dispatch.
//  - Each bank counts its own bays only (indirect dispatches); each bank's counts and stats (its buildings, threads and box) come back in
//    one readback. The modules graph takes the buildings, the massing and the lists the count graph left (nothing drawn or uploaded
//    again), and runs each bank's bays as many as came back; every bank's attachment candidates are weighed in one go.
//  - Every building's massing is in the one table whichever bank draws it, so the placeable surfaces' cover reads a building of another
//    style by its own massing and storeys (it held its whole box, by the bank's storeys, when a bank had no massing of it), and attachments
//    on either side of a style boundary keep out of each other (user ruling 11-23, after the 11-13 one: the overlapped part of buildings
//    is no placeable surface). CSCityFacade.usf's FACADE_STYLES_APART 1 goes back to how it was.
//  - A bank's components are given the box of its own buildings (it was every building's, with this bank's kit).
// Tests: City.FacadeBanksOnce, City.FacadeGpuRounding, City.FacadeGpuBounds.
//
// Pages (CityEditGpu C7, 2026-11-23). Every owner's facade output is a page (FFacadePage): its keys' writes, its families (a component each)
// and their rows. A city building's and a street's page has one key, as their facades had before (a family a bank's slot, its component at
// bank x FacadeAllSlots + slot of their Facade arrays; the run is the whole buffer at A10's capacity steps; the counter what the write
// appended). A road network's page holds R x R of its building tiles (CVar CSCity.BuildingPageTiles), a key a tile: a family is a (bank,
// slot, mesh), so that tiles written with a kit's old and new meshes are drawn side by side while a kit changes; its rows are its tiles'
// runs back to back, each tile's where its last write put it:
//  - A write lays out its key's runs on the render thread when its counts are back (CSCityFacade_PlaceRun): in place when the length holds;
//    else what comes after it is moved (a copy through a scratch buffer), or, outgrowing the buffer, everything goes into one of the next
//    capacity step. Each run is hidden first (FacadeHideCS: [3].w < 0, which UCSGpuInstancedMeshComponent never draws), so that what a
//    write leaves of it draws nothing, then written through the write's cursors; the counter is every run's rows. All in the modules graph,
//    so the GPU never sees a tile half moved: the classic path draws the new rows from the frame the graph runs before, the Nanite path keeps
//    the old GPU-Scene until the landing's notice. A module run is as long as the count (an attachment mesh's: its candidates at most).
//  - A family's component is made the first time it lands with rows (the one NewObject left; a drag that only rewrites tiles makes none),
//    kept while the page has rows of it, given new rows when they are another buffer and else told they changed (its rows' serial keeps
//    a later landing's rows from being swapped back by an earlier one's), with the stable box (A10) of every tile's box of its bank.
//  - A tile removed closes up on the GPU (FFacadeRemoval, no readback); the page's last one, and a city building's, go at once.
//  - The tiles laid out anew (a tile size that changed, the content made again) retire every page as a whole (UCSTiledMeshSet::SetGrid): it
//    stays drawn until the pages of the new layout over it have landed (ReleaseCovered). The page size is taken then, or while the network
//    has no page. FCSCityRetiredTile and the network's own copy of that are gone.
//  - A page's origin is the world position its middle had when the page was made, and it stays there: the components stand at it, unturned,
//    and every tile's rows are relative to it. A network moved keeps its pages (a drag rebuilds it every frame: retiring them would leave a
//    set of pages behind, and make every family's component anew, each frame); its tiles are written again anyway (the layout's signature
//    holds the placement), about the same origins. What that costs is precision: rows are floats about an origin the network may have left,
//    about 0.004 cm at the 400 m a page of 2 x 256 m tiles reaches, 0.06 cm with the network 10 km off where its pages were made.
//  - What a page costs: an instance a row of each family (with the capacity's room), its families' components and their Nanite stand-ins;
//    a landing rewrites the GPU-Scene of, and invalidates the virtual shadow maps of, every instance of the families it touched (the
//    engine does both per primitive), which is why a network has pages and not one family a slot.
// Every component is RF_Transient | RF_DuplicateTransient | RF_TextExportTransient (LandSlot), and the arrays owners keep them in are
// NonTransactional and TextExportTransient: undo never brings an array back to name components gone since, and a copy and paste never
// takes them along. Tests: City.FacadePageRuns, City.FacadePageRetire, City.FacadePageKitChange, City.FacadeActorComponents.
//
// Residency (CityEditGpu wave 11 U, 2026-12-07; CSCityFacadeResidency.h). The video memory the buildings take is their pages' (rows,
// components, their Nanite stand-ins and GPU-Scene), so the pages far from every view are unloaded and written again as a view comes near.
// The CPU keeps what a page is written from, never a copy of its rows: nothing is read back to unload, and a page comes back the way any
// write goes.
//  - Views: every perspective level viewport on an editor world (FacadeViews), or what a test or a measurement sets instead
//    (SetFacadeViewsForTest, the command CSCity.FacadeViewAt). A world with none (PIE, a game, a commandlet; automation tests, unless they
//    set some) keeps every page resident and swaps back in whatever it had unloaded; so does CSCity.FacadeResidency 0.
//  - Distance: horizontal, from the nearest view to the square or box a page draws over (0 inside it). A page is unloaded past the radius
//    and the margin, and swapped in within the radius (CSCity.FacadeResidentRadius, CSCity.FacadeResidentMargin: 1000 m, 256 m), so that a
//    view going to and fro over one line does not load and unload a page over and over. A page no one decided on yet (its first write: a
//    load, a copy, a tile laid out) starts resident only within the radius, and while its owner's pool has room; else it is unloaded before
//    anything of it is made.
//  - Owners, each with its own pages and limits (CityEditGpu_Plan.md 4.1: no manager above them, no budget across them). A road network's
//    building pages (ACSRoadNetworkActor::TickBuildingResidency, from its tick) and a city field's manual buildings' cold pages
//    (CSCityManualFacades.h) are weighed together, owner by owner: at most CSCity.FacadeResidentPages resident (48; the farthest go first,
//    and one nearer by more than the margin takes a far one's place), at most CSCity.FacadeSwapInPages swapped in and CSCity.FacadeUnloadPages
//    unloaded a tick (1 each), the nearest and the farthest first. A building placed by hand and a street are a page each (the box of its
//    footprint, of the ground it keeps), with the radius and the margin only. Those three ask from a core ticker of their own, every 0.25 s
//    from a phase drawn from their name (AddFacadeResidencyTicker), and only in an editor world.
//  - Unloading: ReleaseFacadePage there and then: the components destroyed (their Nanite stand-ins let go of their feeds, so that nothing
//    holds the rows until a garbage collection), the rows released on the render thread after whatever is queued there; no wait for the
//    render thread or the GPU, and a write of the page on its way lands on nothing. A field's hot page (one following a handle) is never
//    unloaded, nor a cold page a building cooling waits on.
//  - Unloaded, edits go on as ever: scans, layouts and dirty tiles, on the GPU, and what a write reads is kept on the CPU (a network's tiles'
//    plots and air blocks, a street's layout, a building's site, a field's table); only the write is left out. A network's tiles of an
//    unloaded page leave its pending list at once (the ground does not wait for them; WritePendingBuildingTiles), and a tile size changed
//    with pages unloaded forgets them with the pages retired (the new pages are decided as they come).
//  - Swapping in is that write, with no scan again and nothing told (it is no edit): a network puts the page's tiles back in its pending
//    list once its plots have settled (no join on its way, nothing held for the road map: the buildings wait for the roads); a building, a
//    street or a field's page writes there and then (a field's page not while a readback of its table is on its way, which would move what it
//    writes). A building of a field cooling into a page unloaded, or not decided on yet, has it drawn at once, whatever the tick's limits: its
//    hot page goes only once its cold key has landed.
//  - Far views (CityEditGpu wave 12 N, CSCityFarView.h; CSCity.FarView 1, a road network's pages only): a page to be unloaded may wait, drawn
//    and out of the plan, until its far view is placed; an unloaded page whose far view is not of what it is now is visited, one at a time:
//    written as a swap-in is but hidden (SetFacadePageHidden), baked as it lands, and unloaded again (neither counted as a swap-in nor as an
//    unload); a view coming near turns the visit into its swap-in.
// Stats: ACSRoadNetworkActor's NumResidentBuildingPages, NumUnloadedBuildingPages, BuildingPagesUnloaded, BuildingPagesSwappedIn; trace scopes
// CSCity_FacadeResidency and CSCity_FacadeLand; a network's swap-ins' latency in frames at Verbose. Tests: City.FacadeResidencyUnload,
// City.FacadeResidencySwapIn, City.FacadeResidencyPool, City.FacadeResidencyNoViews, City.FacadeResidencyEdits, City.FacadeResidencyTileSize,
// City.FacadeResidencyManual.
#pragma once

#include "CoreMinimal.h"
#include "CSCityFacadeKit.h"
#include "CSCityLayout.h"
#include "CSRoad/CSCityFacadeShared.ush"     // the numbers the passes share with C++ (Shaders/Private, only #define)
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"

class AActor;
class FRDGBuilder;
class UCSGpuInstancedMeshComponent;
class USceneComponent;

namespace CSCity
{
enum class EFacadeSlot : uint8 { Wall, Window, Door, Corner, Parapet, Roof, CornerInner, GroundWall, GroundWindow, RoofCorner, ParapetCorner, Soffit, Column, Plinth, PlinthCorner, Platform, Stair };
// The slots above, then four for each corner style after the kit's own: its corner, roof, parapet and plinth pieces; then the
// pipes' four pieces (FCSCityFacadePipes). The numbers are CSCityFacadeShared.ush's, as the passes have them (CSCityFacade.cpp checks
// the enums against them).
inline constexpr int32 FacadeBaseSlots = int32(FACADE_STYLE_SLOTS);
inline constexpr int32 FacadeCornerStyles = FACADE_STYLES - 1;
enum class EFacadePipePiece : uint8 { Straight, Elbow, Tee, Bracket };
inline constexpr int32 FacadePipeSlot = int32(FACADE_PIPE);
inline constexpr int32 FacadeSlots = int32(FACADE_SLOTS);
// The meshes a kit's attachments are drawn with, a slot each after the modules' (FacadeSlots + its index); FACADE_MAX_PIECES pieces at
// most.
inline constexpr int32 FacadeAttachSlots = FACADE_ATTACH_SLOTS;
inline constexpr int32 FacadeAllSlots = FacadeSlots + FacadeAttachSlots;
enum class EFacadeCornerPiece : uint8 { Corner, Roof, Parapet, Plinth };
// The slot of a corner style's piece (ECSCityCornerStyle; Auto is the kit's own).
int32 FacadeCornerSlot(ECSCityCornerStyle Style, EFacadeCornerPiece Piece);
// The other way: the style and the piece of a slot that is a corner's piece (Auto: the kit's own Corner, RoofCorner, ParapetCorner and
// PlinthCorner). False for any other slot, the inner corner's too (it has no style).
bool FacadeCornerOfSlot(int32 Slot, ECSCityCornerStyle& OutStyle, EFacadeCornerPiece& OutPiece);
// The plain corner, after the corner styles: no piece at all, the walls running to the corner (CSCityFacadeShared.ush's FACADE_CORNER_PLAIN),
// what a building's outer corners take when its box has no room for the bays their pieces take and neither the kit's square corner nor its
// own takes none (FFacadeMassing::CornerFallback), unless they take a whole side of it: then it is dropped (FFacadeMassing::bDropped).
inline constexpr int32 FacadePlainCorner = FACADE_CORNER_PLAIN;

// A kit's attachments as the passes read them (CSCityFacadeAttach.cpp; CSCityFacade.usf has the rows' layout): the pieces that
// go on (Ready, with a category and a wall mount, their own or their support's) and each slot's placement regions that face
// sideways and allow a category of theirs.
struct FFacadeAttachKit
{
	// ATTACH_PIECE_F rows a piece (CSCityFacadeShared.ush): its box in its mount's frame (along, up; then out, with its clearance and
	// weight), its heights, and for each of its FACADE_MAX_PARTS parts its frame there (3 rows) and its bounds. One a piece: its category
	// bit, parts | sample grid, its parts' meshes.
	TArray<FVector4f> PiecesF;
	TArray<FUintVector4> PiecesU;
	// 3 rows a triangle (module-local; the first's w its region's area share up to it), 1 a region (first triangle, triangles,
	// categories it allows, 1 when curved), each slot's run of regions.
	TArray<FVector4f> Tris;
	TArray<FUintVector4> Regions;
	FUintVector4 SlotRegions[FacadeSlots];
	// Each attachment slot's mesh, and each piece's entry in the kit's Attachments.
	TArray<UStaticMesh*> Meshes;
	TArray<int32> Entries;
	// Tries per square cm of region; how far a piece's box reaches from its anchor, its clearance in.
	float Density = 0.0f;
	float Reach = 0.0f;

	FFacadeAttachKit() { for (FUintVector4& Range : SlotRegions) Range = FUintVector4(0u, 0u, 0u, 0u); }
	bool IsOn() const { return PiecesU.Num() > 0 && Regions.Num() > 0 && Density > 0.0f; }
};

// What the passes need of a kit (cm): each slot's module box once turned, and the sizes and odds the cells take.
struct FFacadeKitShape
{
	bool bHas[FacadeSlots] = {};
	FBox Bounds[FacadeSlots];
	int32 Turns[FacadeSlots] = {};
	double Bay = 300.0;
	double Storey = 400.0;
	// The ground storey's height (0: Storey).
	double Ground = 0.0;
	double WindowChance = 0.6;
	// The same on the sides and the back (the wall's own variant of the kit: plainer away from the street).
	double SideWindowChance = 0.6;
	double BackWindowChance = 0.6;
	double GroundWindowChance = 0.7;
	int32 ColumnGroup = 1;
	// The parapet's height (0: no parapet). A corner's width along the sides and depth into the building are its corner piece's
	// (Bounds; with bPlacedByOrigin what of it lies inside its origin): the passes take them from the boxes (FacadeSlotReach).
	double Parapet = 0.0;
	// Footprint weights in ECSCityMassShape's order from Box; stacking odds. A shape put together by hand is a box.
	float ShapeWeights[5] = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f };
	float SetbackChance = 0.0f;
	float PodiumChance = 0.0f;
	int32 MinSetbackStoreys = 4;
	// Overhangs: their odds and depth in bays, the columns' spacing in bays and inset.
	float OverhangChance = 0.0f;
	int32 OverhangBays = 1;
	int32 ColumnEvery = 2;
	double ColumnInset = 0.0;
	// Under the base: how far the plinth and columns go on under the ground (0 without a plinth), how far a platform
	// reaches, the drop under which there is none, the bays between its flights of steps.
	double PlinthSink = 0.0;
	double PlatformDepth = 150.0;
	double PlatformMinDrop = 15.0;
	int32 StairEvery = 4;
	// What the buildings carry on their walls (none: Attach.IsOn() false).
	FFacadeAttachKit Attach;
	// Pipes up the walls (FCSCityFacadePipes): a wall's odds, a branch along each storey's, going on to the top's, coming up from
	// the base's; the main and thin pipes' diameters, thin ones beside the main at most, a branch's height and its bays at most,
	// the brackets' spacing. None unless HasPipes().
	float PipeChance = 0.0f;
	float PipeBranchChance = 0.0f;
	float PipeFullHeightChance = 0.0f;
	float PipeFromBaseChance = 0.0f;
	double PipeDiameter = 26.0;
	double PipeThinDiameter = 15.0;
	int32 PipeCompanions = 0;
	double PipeBranchHeight = 40.0;
	int32 PipeBranchBays = 1;
	double PipeBracketEvery = 200.0;
	// The corner pieces, the parapet and the plinth placed by their mesh's origin (UCSCityFacadeKit::bPlacedByOrigin): what of them
	// reaches out past it stands out of the walls; Corner and the styles' widths and depths are then what lies inside the origin.
	bool bPlacedByOrigin = false;

	FFacadeKitShape() { for (FBox& Box : Bounds) Box = FBox(ForceInit); }
	bool HasPipes() const { return PipeChance > 0.0f && bHas[FacadePipeSlot] && bHas[FacadePipeSlot + 1] && bHas[FacadePipeSlot + 2] && bHas[FacadePipeSlot + 3]; }
	double GroundHeight() const { return Ground > 0.0 ? Ground : Storey; }
	// The bottom of storey S above the building's base.
	double StoreyBase(int32 S) const { return S <= 0 ? 0.0 : GroundHeight() + double(S - 1) * Storey; }
};
// Worked out there and then, the meshes its attachments need loaded if they are not (tests and tools; whatever builds takes them from
// FindKitTables). bAttachments false: none of its attachments (Attach left empty).
FFacadeKitShape KitShape(const UCSCityFacadeKit& Kit, bool bAttachments = true);
// A kit's attachments for the passes (KitShape makes them into its Attach); Problems: why each piece or profile left out is. bLoad false:
// only the meshes loaded already (one that is not counts as not loading).
FFacadeAttachKit AttachKit(const UCSCityFacadeKit& Kit, const FFacadeKitShape& Shape, TArray<FString>* Problems = nullptr, bool bLoad = true);
// Equal hashes, the same modules in the same places: of the kit's tables as FindKitTables keeps them (waiting for any load).
uint64 KitHash(const UCSCityFacadeKit& Kit);
// The hash of a shape worked out from Kit (KitHash's).
uint64 HashKitShape(const UCSCityFacadeKit& Kit, const FFacadeKitShape& Shape);

// No wall under two bays besides what its corners take (CityEditGpu wave 12 W2, user rulings 2026-12-09 and 12-10; CSCityFacade.usf's
// MassLeastGrid, by CSCityFacadeShared.ush's FACADE_MIN_WALL and MASS_* rule numbers), as the CPU sees it, in float as the GPU has it:
// A corner style's piece's width along the walls as the prepare pass takes it (the cell passes' FacadeStyleWidth): 0 without a piece.
float FacadeCornerWidth(const FFacadeKitShape& Shape, ECSCityCornerStyle Style);
// The bays an outer corner Corner wide takes off each wall it ends whose cells are Cell long, as the prepare pass counts them (MassEat: a bay
// more within its slack of a tie).
int32 FacadeCornerBays(float Corner, float Cell);
// The bays the prepare pass gives a box Length long along an axis whose four corners are Corner wide, from the count it rounds Length to
// the kit's bays: the fewest from that up whose walls keep two bays besides what the corners take, any past the rounded count no narrower
// than MASS_LEAST_BAY (0.8) of the kit's bay; 0 when there is none such (it then gives the corners a style that takes no bays, or drops the
// building where they would take a whole side: FFacadeMassing::bDropped).
int32 FacadeLeastBays(const FFacadeKitShape& Shape, float Corner, float Length);
// The least size across and deep of a building of the kit whose corners take Style (a style it has no piece for: its own), from which up
// the prepare pass always finds it room (FacadeLeastBays) and two bays of MASS_LEAST_BAY of the kit's fit (user ruling 2026-12-10: a
// building too narrow is held to a least width; the streets, the air blocks and the buildings laid out by hand keep to it): a quarter of a
// centimetre over the last length that falls short.
float FacadeLeastSize(const FFacadeKitShape& Shape, ECSCityCornerStyle Style);

// A kit's tables as the writes take them (CityEditGpu A5, CSCityFacadeKit.cpp): its shape, its hash, and the mesh of each slot (null where it
// has none; the attachments' after the modules', FacadeSlots + their index), held for as long as the tables are.
struct FFacadeKitTables
{
	FFacadeKitShape Shape;
	uint64 Hash = 0;
	UStaticMesh* Meshes[FacadeAllSlots] = {};
	// The least size of a building of the kit across and deep with each corner style (FacadeLeastSize; the kit's own first), worked out with
	// the rest of the tables (0 in tables made otherwise, for tests).
	float LeastSizes[FacadeCornerStyles + 1] = {};

	// What FacadeLeastSize gives for Style (a style the kit has no piece for: its own corner's, as the passes take it).
	double LeastSize(ECSCityCornerStyle Style) const { return double(LeastSizes[FMath::Clamp(int32(Style), 0, FacadeCornerStyles)]); }
};
// Kit's tables, worked out the first time and kept until it or what they were read from changes. Null while a mesh its attachments need is
// still loading: the load is asked for, and WhenReady, if set, runs once (on the game thread, a tick after the last of them has landed)
// for each Waiter (a later call with the same waiter takes its place). Automation tests and commandlets wait for the loads instead.
TSharedPtr<const FFacadeKitTables> FindKitTables(const UCSCityFacadeKit& Kit, const UObject* Waiter = nullptr, TFunction<void()> WhenReady = nullptr);
// The same, waiting for any load there and then: never null (tests, tools).
TSharedRef<const FFacadeKitTables> KitTablesNow(const UCSCityFacadeKit& Kit);
// The meshes Kit's attachments need, loaded without waiting (a kit loaded or changed asks for them).
void PreloadKit(const UCSCityFacadeKit& Kit);
// The tables of a write's banks: Kit's, then one for each of the style kits the field's building styles name (a null entry is Kit's), as
// many as a write takes. False, Out empty, while any of them waits for a load (FindKitTables, with Waiter and WhenReady).
bool FindKitBanks(const UCSCityFacadeKit& Kit, TConstArrayView<const UCSCityFacadeKit*> StyleKits, TArray<TSharedRef<const FFacadeKitTables>>& Out, const UObject* Waiter = nullptr,
	TFunction<void()> WhenReady = nullptr);

// A building to put together: its box (Height rounded to whole storeys), its seed (what its massing, windows and walls
// are drawn from), where along its front the door goes (0..1 along the front's +X, from its -X corner; negative:
// none), and what is asked of its massing (Auto: drawn on the GPU from the kit, an overhang's sides from the seed).
struct FFacadeBuilding
{
	FBlock Block;
	uint32 Seed = 0;
	double DoorAt = 0.5;
	ECSCityMassShape Shape = ECSCityMassShape::Auto;
	ECSCityMassStack Stack = ECSCityMassStack::Auto;
	ECSCityMassOverhang Overhang = ECSCityMassOverhang::Auto;
	// Its stacking was set by hand: the field does not change it. Otherwise the field's wanted faces stand out whatever was
	// drawn or set here, and those it will not have do not.
	bool bLockMassing = false;
	// Auto: as the field has it, else the kit's own.
	ECSCityCornerStyle CornerStyle = ECSCityCornerStyle::Auto;
	// The ground under its base, as FLot's Drop, and the room in front of it to the road (0: no platform).
	double Drop = 0.0;
	double DropX = 0.0;
	double DropY = 0.0;
	double FrontRoom = 0.0;
	// An air block over the street (CSCityAirLots.h): nothing on the ground. Its box's base is the road's height; it starts AirStorey
	// storeys of the kit up (the kit's ground storey and then its storeys, so that its floors meet the buildings' behind it), has
	// storeys of one height all the way, no door, ground storey, plinth or platform, and soffits all over its underside.
	bool bAirborne = false;
	int32 AirStorey = 1;
	// CityBitmapLayout_Plan.md step 2: its plot's drawn shape in its network's pool (FLot::Cells, CSCityLotCells.h; 0: none). A write with the
	// pool (FFacadeCellsIn) makes its massing what is drawn there (CSCityFacade.usf's FacadeDrawnPrepare: no L, U, T or courtyard, no setback,
	// podium or tower; the field's overhangs and corner styles as ever); without it, it is put together as ever.
	uint32 Cells = 0;
};
// A plot's building: its box, its seed (from its id), the ground under it and its drawn shape.
FFacadeBuilding LotBuilding(const FLot& Lot);

// CityBitmapLayout_Plan.md step 2: where a write's drawn buildings' shapes are (FFacadeBuilding::Cells: their network's pool, CSCityLotCells.h).
// Get, on the render thread: the pool and how many words it has (false: none, every building put together as ever). Origin: what the shapes'
// corners are relative to (world cm); Storey: the storey their storeys are drawn in (cm), which each bank's kit rounds to its own.
struct FFacadeCellsIn
{
	TFunction<bool(TRefCountPtr<FRDGPooledBuffer>&, uint32&)> Get;
	FVector2D Origin = FVector2D::ZeroVector;
	double Storey = 400.0;

	bool IsOn() const { return bool(Get); }
};
// Tests: a source of the shapes Words (a pool laid out as CSCityLotCells.h has it, its corners relative to Origin), up on the GPU now.
FFacadeCellsIn FacadeCellsForTest(TArray<uint32>&& Words, const FVector2D& Origin, double Storey);
// The massing set by hand on a building (a building actor's, a street plot's override, a lot's look in the field), into an
// FFacadeBuilding or an FCSCityManualLot: Auto leaves a part to the kit's draws, and a stacking set by hand is one the field leaves
// as it is (bLockMassing).
template <typename T>
void SetMassing(T& To, ECSCityMassShape Shape, ECSCityMassStack Stack, ECSCityMassOverhang Overhang, ECSCityCornerStyle CornerStyle)
{
	To.Shape = Shape;
	To.Stack = Stack;
	To.Overhang = Overhang;
	To.bLockMassing = Stack != ECSCityMassStack::Auto;
	To.CornerStyle = CornerStyle;
}
// A building's massing as another holds it, its lock included (a building actor's lot in the field, a lot's building).
template <typename TTo, typename TFrom>
void CopyMassing(TTo& To, const TFrom& From)
{
	To.Shape = From.Shape;
	To.Stack = From.Stack;
	To.Overhang = From.Overhang;
	To.bLockMassing = From.bLockMassing;
	To.CornerStyle = From.CornerStyle;
}

// A building's massing as the GPU drew it, read back. The building's frame: X along its front (FBlock::Front turned clockwise), Y
// out of its front, from the box's middle. The bay grid is GridX by GridY cells, cell (I, J) at X from -Width / 2 + I * CellX, Y
// from -Depth / 2 + J * CellY; row GridY - 1 is the front. A tier is a run of storeys standing on the same cells; each tier keeps a
// subset of the one below, except that an overhang's upper tier stands on more cells than its base.
struct FFacadeTier
{
	int32 First = 0;
	int32 End = 0;
	TArray<uint8> Cells;   // GridX * GridY, row by row from the back
};

struct FFacadeMassing
{
	int32 GridX = 0;
	int32 GridY = 0;
	int32 Storeys = 0;
	ECSCityMassShape Shape = ECSCityMassShape::Box;
	ECSCityMassStack Stack = ECSCityMassStack::None;
	// Which faces stand out past the base: 1 front, 2 right (+X), 4 back, 8 left. How many bays by (0: none).
	uint32 OverhangFaces = 0;
	int32 OverhangDepth = 0;
	// The building style its walls' cells voted for (0: the write's own kit, or no style kits); a building written by another kit's
	// bank has no tiers.
	int32 Style = 0;
	// The corner style every outer corner of it was made to take, its box having no room for the bays its corners' pieces take
	// (CityEditGpu wave 12 W2, CSCityFacade.usf's MassLeastGrid): 0 the kit's own, 1 to FacadeCornerStyles ECSCityCornerStyle's, FacadePlainCorner
	// none at all; INDEX_NONE when its corners are their own (asked for or the field's), or it was dropped.
	int32 CornerFallback = INDEX_NONE;
	// Dropped as too narrow: on the grid it was rounded to (two bays at least), the outer corners its own style gives took every bay of a
	// side of its box, which had no wall at all (a drum, a capsule's ends, a side a bay deep; the user's answer of 2026-12-11 to CityEditGpu
	// wave 12 W2's second question: 「这种情况算宽度不够直接丢弃」). Nothing of it is written and it holds nothing the others keep out of (no
	// tiers here); its grid and storeys are the rounded ones. A box FacadeLeastSize or more across and deep never is.
	bool bDropped = false;
	TArray<FFacadeTier> Tiers;

	bool At(int32 Tier, int32 I, int32 J) const { return Tiers.IsValidIndex(Tier) && I >= 0 && J >= 0 && I < GridX && J < GridY && Tiers[Tier].Cells[J * GridX + I] != 0; }
};

// The GPU copy of a field (ACSCityFieldActor makes it): only the render thread looks inside.
class FFacadeFieldGpu;

// A piece the passes kept on a wall, in the building's frame as FFacadeLayout's boxes are.
struct FFacadeAttachmentPlaced
{
	// Its entry in the kit's Attachments.
	int32 Entry = INDEX_NONE;
	// Its mount anchor (its height above the base is Anchor.Z), and the wall's outward direction there.
	FVector Anchor = FVector::ZeroVector;
	FVector Out = FVector::ZeroVector;
	// Its box: centre, half sizes along the anchor's X (into the wall), Y (along it) and up; and its clearance.
	FVector Centre = FVector::ZeroVector;
	FVector Half = FVector::ZeroVector;
	double Clearance = 0.0;
};

// What one building comes to, the passes run and waited for: only for tests (and whatever else may wait).
struct FFacadeLayout
{
	// The pieces kept on its walls, how many fitted before they were weighed against each other, and the instances written to
	// each attachment mesh.
	TArray<FFacadeAttachmentPlaced> Attachments;
	uint32 AttachCandidates = 0;
	uint32 AttachWritten[FacadeAttachSlots] = {};
	FFacadeMassing Massing;
	uint32 Counts[FacadeSlots] = {};
	// Each module's box in the building's frame (from the middle of its box, up from its base), slot by slot.
	TArray<FBox> Boxes[FacadeSlots];
	// The same counts by what they are for.
	uint32 FacadeCells = 0;
	uint32 GroundCells = 0;
	uint32 Doors = 0;
	uint32 Corners = 0;
	uint32 InnerCorners = 0;
	uint32 Parapets = 0;
	uint32 Roofs = 0;
	uint32 RoofCorners = 0;
	uint32 Soffits = 0;
	uint32 Columns = 0;
	uint32 Plinths = 0;
	uint32 PlinthCorners = 0;
	uint32 Platforms = 0;
	uint32 Stairs = 0;
	// How far the platform reaches out from the outline (0: none), and the front cell with the door (INDEX_NONE: none).
	double PlatformDepth = 0.0;
	int32 DoorCell = INDEX_NONE;
	uint32 Modules() const;
};
// StyleKits > 0: as one bank (StyleBank, 0 the default kit's) of a write with that many style kits (WriteFacade), so that a building
// that voted for another bank's style comes to nothing here. Others: buildings written alongside it (what its pipes and attachments
// keep out of); their modules are in the counts and boxes too, in Building's frame, and the massing is Building's.
FFacadeLayout LayoutFacade(const FFacadeKitShape& Kit, const FFacadeBuilding& Building, const TSharedPtr<FFacadeFieldGpu>& Field = nullptr, int32 StyleBank = 0, int32 StyleKits = 0,
	TConstArrayView<FFacadeBuilding> Others = {}, const FFacadeCellsIn& Cells = FFacadeCellsIn());
// Building's massing as LayoutFacade has it alone, from the count graph only (MassFacades of the one building): no modules written.
FFacadeMassing MassFacade(const FFacadeKitShape& Kit, const FFacadeBuilding& Building, const TSharedPtr<FFacadeFieldGpu>& Field = nullptr, int32 StyleBank = 0, int32 StyleKits = 0);
// Each building's massing as one bank of a write draws it (Buildings' order; none for a building with no box), waiting for the GPU: what a
// write no longer reads back (CityEditGpu A7), for whoever asks (ACSCityStreetActor::DescribeMassing).
TArray<FFacadeMassing> MassFacades(const FFacadeKitShape& Kit, TConstArrayView<FFacadeBuilding> Buildings, const TSharedPtr<FFacadeFieldGpu>& Field = nullptr, int32 StyleBank = 0,
	int32 StyleKits = 0, const FFacadeCellsIn& Cells = FFacadeCellsIn());

// What came back of one bank of a write (CityEditGpu B6): its buildings, their bays (the threads it ran), the buildings left out of it (past
// the most bays a bank runs, CSCityFacade.usf's FACADE_MAX_THREADS: none in any real write), the box its modules may fill (the write's frame;
// none without buildings), the modules each slot got and the candidates each attachment mesh may get, and its tries.
struct FFacadeBankResult
{
	int32 Buildings = 0;
	int32 Threads = 0;
	int32 LeftOut = 0;
	// Its buildings whose box two bays of 0.8 of its kit's bay do not fit across or deep, given two all the same (CityEditGpu wave 12 W2:
	// FacadeLeastSize keeps the ones laid out by hand, the streets' and the air blocks' clear of it).
	int32 Narrow = 0;
	// Its buildings dropped as too narrow for their corners (FFacadeMassing::bDropped), none of them among Buildings.
	int32 Dropped = 0;
	FBox Bounds = FBox(ForceInit);
	uint32 Counts[FacadeAllSlots] = {};
	uint32 Tries = 0;
};
// Tests: Buildings put together as one write with a bank of each of Banks (the first the write's own kit), relative to the origin, its
// counts waited for; each building's massing (Buildings' order) if asked. And how many prepare passes have run since the module loaded
// (one a write, whatever its banks).
TArray<FFacadeBankResult> FacadeBanksForTest(TConstArrayView<FFacadeKitShape> Banks, TConstArrayView<FFacadeBuilding> Buildings, const TSharedPtr<FFacadeFieldGpu>& Field = nullptr,
	TArray<FFacadeMassing>* OutMassing = nullptr);
int64 FacadePreparesForTest();

// A writer's GPU side: the latest write asked for and those on their way (CSCityGpuWrite.h; the ground's writes keep their slots in it too).
class FFacadeGpu;

// An owner's facade output (CityEditGpu C7, see the top of this file): its components and their rows. A city building's or a street's has one
// key; a road network's is a page of its building tiles, a key a tile.
class FFacadePage;
struct FFacadePageSetup
{
	// The components' outer, and what they are attached to.
	TWeakObjectPtr<AActor> Owner;
	TWeakObjectPtr<USceneComponent> Parent;
	// What they are named: Name (several keys: then _<bank>_<slot>).
	FString Name;
	// Several keys: the rows are relative to Origin (world, unturned), where the components stay. One key: each write's own origin, the
	// components put there when it lands.
	bool bManyKeys = false;
	FVector Origin = FVector::ZeroVector;
	// The components move with Parent until the next write (a building being dragged); else they stay where they are put.
	bool bFollowParent = false;
	// The page's components whenever they change, for the owner to keep (garbage collection, its readers): one key, FacadeAllSlots a bank
	// (null where it has none); several, every one.
	TFunction<void(TConstArrayView<UCSGpuInstancedMeshComponent*>)> OnComponents;
};
TSharedRef<FFacadePage> MakeFacadePage(FFacadePageSetup Setup);

// A key's writes: none asked for (or it was removed), one on its way, or the latest landed.
enum class EFacadeKeyState : uint8 { None, Pending, Written };
EFacadeKeyState FacadeKeyState(const FFacadePage& Page, const FIntPoint& Key);
// Whether any of the page's writes or removals is on its way; how many keys it has.
bool FacadePagePending(const FFacadePage& Page);
int32 FacadePageKeys(const FFacadePage& Page);
// Tests: the times a key's latest write landed; the page's components; each of its families as made (their ids' order): its bank, slot and
// mesh (one key: the last landed write's), and its component (null while it has no rows).
uint32 FacadeKeyLandings(const FFacadePage& Page, const FIntPoint& Key);
TArray<UCSGpuInstancedMeshComponent*> FacadePageComponents(const FFacadePage& Page);
struct FFacadeFamilyForTest
{
	int32 Bank = 0;
	int32 Slot = 0;
	UStaticMesh* Mesh = nullptr;
	UCSGpuInstancedMeshComponent* Component = nullptr;
};
TArray<FFacadeFamilyForTest> FacadePageFamiliesForTest(const FFacadePage& Page);

// CityEditGpu item 15 (2026-12-14; CSCityLotShape.ush): a road network's plots' ground floors as its writes' prepare passes draw them, a
// uint4 each (the lowest tier's rectangle, the two cuts, the grid), which the ground props keep off and face instead of the plots' boxes
// (CSCityGroundQuery.ush's GroundLotWallDist). An overhang's ground floor also carries LOT_SHAPE_OVERHANG and the room under the overhang
// over the base (whole cm), so that a prop whose top reaches it keeps off the whole plot (the user's ruling of 2026-12-15: tall props keep
// off the upper tier, low ones may stand under it). The network hands out ranges of it (a building tile's plots) and never reads it; the
// buffer lives on the render thread, where every write and read of it is queued in order, so a write asked for before a ground write is in
// it when that one's passes run. It only grows: what it held is kept (a range let go is given again).
class FFacadeShapePool
{
public:
	~FFacadeShapePool();
	// Render thread: the buffer in GraphBuilder, grown first (zeros, then what it held) to hold Needed at least; or as it is (null: none yet).
	FRDGBufferRef Ensure(FRDGBuilder& GraphBuilder, uint32 Needed);
	FRDGBufferRef Read(FRDGBuilder& GraphBuilder) const;
	// Render thread: how many ground floors it holds.
	uint32 Size() const { return Words; }
	// Tests, from the game thread, each waiting for the GPU: Rows put in from its first ground floor on (grown to hold them), and every
	// ground floor it holds read back.
	void WriteForTest(TConstArrayView<FUintVector4> Rows);
	TArray<FUintVector4> ReadForTest() const;

private:
	TRefCountPtr<FRDGPooledBuffer> Buffer;
	uint32 Words = 0;
};

// The rows a drawn building's ground floor's masks take (CSCityLotShape.ush's LOT_SHAPE_MASK_ROWS): its lowest tier's bays and every tier's, a
// bit a bay of its grid (64 a side at most).
inline constexpr uint32 FacadeShapeMaskRows = 64;

// Where a write's prepare pass puts the ground floors of its first Count buildings, in their order: Pool, from First on (no pool: nowhere).
// CityBitmapLayout_Plan.md step 2: then the masks of the first Drawn drawn ones among them (FFacadeBuilding::Cells, those the write takes in
// their order), FacadeShapeMaskRows each, from First + Count on; one past them has its rectangle alone.
struct FFacadeShapesOut
{
	TSharedPtr<FFacadeShapePool, ESPMode::ThreadSafe> Pool;
	uint32 First = 0;
	uint32 Count = 0;
	uint32 Drawn = 0;

	// The rows they take in the pool from First on.
	uint32 Rows() const { return Count + Drawn * FacadeShapeMaskRows; }
};
// Tests (CityBitmapLayout_Plan.md step 2): the ground floors a write of Buildings with Kit writes into Shapes (the prepare pass alone, as a
// building tile of an unloaded page has it), waiting for the GPU.
void FacadeShapesForTest(const FFacadeKitShape& Kit, TConstArrayView<FFacadeBuilding> Buildings, const FFacadeShapesOut& Shapes, const FFacadeCellsIn& Cells);

// Whether a write takes a building in: a box with no width, depth or height it leaves out, so the buildings it puts together (and their
// ground floors) are those it takes, in their order.
inline bool FacadeTakes(const FBlock& Block) { return Block.Width > 0.0 && Block.Depth > 0.0 && Block.Height > 0.0; }

// Writes Buildings as Key of Page with Banks, the banks' tables (FindKitBanks: the write's own kit's first, then a style kit's each): its
// rows land in each family's run of Key (a family a (bank, slot), several keys a (bank, slot, mesh)), and each family's component is
// made the first time it has rows, given new rows or told they changed, or destroyed once none are left. Until then what was drawn stays
// drawn; a later write of the key supersedes one still on its way. The field is the one in the owner's world. Origin: one key, what the
// rows are relative to (world, unturned); several, the page's. OnMassing: each building's massing once landed, in Buildings' order.
// Shapes (CityEditGpu item 15): where the ground floors of the first buildings it takes go (a network's plots), written by its prepare pass.
// Cells (CityBitmapLayout_Plan.md step 2): where its drawn buildings' shapes are (none: every building put together as ever).
//
// Each building votes on the GPU for the building style most of the cells along its walls have (ties to the lower number; an unset cell,
// or a style past Banks, counts for 0, the write's own kit, so a building only touching a painted patch stays it), and is put together from
// that bank's kit alone (one job for every bank, CityEditGpu B6).
void WriteFacade(FFacadePage& Page, const FIntPoint& Key, const FVector& Origin, TConstArrayView<TSharedRef<const FFacadeKitTables>> Banks, TConstArrayView<FFacadeBuilding> Buildings,
	TFunction<void(TConstArrayView<FFacadeMassing>)> OnMassing = nullptr, const FFacadeShapesOut& Shapes = FFacadeShapesOut(), const FFacadeCellsIn& Cells = FFacadeCellsIn());
// CityEditGpu item 15: only the prepare pass of such a write in World, for the ground floors it writes into Shapes: a network's building tile
// that is not drawn (its page unloaded) still has its plots' ground floors for the ground props. Nothing comes back or lands.
// Origin: what such a write's rows would be relative to (its page's, for a page of many keys), so that both draw the same ground floors.
void WriteFacadeShapes(const UWorld* World, const FVector& Origin, TConstArrayView<TSharedRef<const FFacadeKitTables>> Banks, TConstArrayView<FFacadeBuilding> Buildings,
	const FFacadeShapesOut& Shapes, const FFacadeCellsIn& Cells = FFacadeCellsIn());
// Key's rows taken out: a write of it on its way comes to nothing. One key, or the page's last: every component destroyed at once. Else
// the other keys' runs close up on the GPU (no wait), and what the families come to lands as a write's does.
void RemoveFacadeKey(FFacadePage& Page, const FIntPoint& Key);
// The page's writes on their way come to nothing, and whatever lands later is left alone: its components go on drawing what they draw
// until whoever keeps them destroys them (a network's page of a tile size it no longer has, CSTiledMeshSet.h).
void RetireFacadePage(FFacadePage& Page);
// Every component destroyed, the rows let go, writes on their way come to nothing; Page reset.
void ReleaseFacadePage(TSharedPtr<FFacadePage>& Page);
// The same for a page its owner keeps elsewhere (a road network's, in its set's tile; CityEditGpu wave 11 U unloads it so): whoever else still
// holds it, nothing lands on it again.
void ReleaseFacadePage(FFacadePage& Page);
// CityEditGpu wave 12 N4 (CSCityFarView.h, visits): the page's components hidden from now on, those to come made hidden before they register
// (never drawn, not even the frame they are made, nor their Nanite stand-ins), or all shown again; whether they are. Its rows land as ever.
void SetFacadePageHidden(FFacadePage& Page, bool bHidden);
bool FacadePageHidden(const FFacadePage& Page);

// The ground's writes (CSCityGround.h, CSCityGroundPropsWrite.h):
// Where a write's components live: looked up when it lands, which may be never (null: the owner is gone).
using FFacadeComponents = TFunction<TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>*()>;
// Components destroyed and the buffers handed back; a write on its way comes to nothing.
void ReleaseFacade(TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>& Components, TSharedPtr<FFacadeGpu>& Gpu);
// Only the writer's side let go: a write still on its way comes to nothing, and the components go on drawing what they were last given
// (the buffers are theirs too) until whoever keeps them destroys them.
void ReleaseFacadeGpu(TSharedPtr<FFacadeGpu>& Gpu);
}
