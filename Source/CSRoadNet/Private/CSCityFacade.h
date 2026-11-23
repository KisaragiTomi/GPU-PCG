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
#pragma once

#include "CoreMinimal.h"
#include "CSCityFacadeKit.h"
#include "CSCityLayout.h"

class AActor;
class UCSGpuInstancedMeshComponent;
class USceneComponent;

namespace CSCity
{
enum class EFacadeSlot : uint8 { Wall, Window, Door, Corner, Parapet, Roof, CornerInner, GroundWall, GroundWindow, RoofCorner, ParapetCorner, Soffit, Column, Plinth, PlinthCorner, Platform, Stair };
// The slots above, then four for each corner style after the kit's own: its corner, roof, parapet and plinth pieces; then the
// pipes' four pieces (FCSCityFacadePipes).
inline constexpr int32 FacadeBaseSlots = 17;
inline constexpr int32 FacadeCornerStyles = 4;
enum class EFacadePipePiece : uint8 { Straight, Elbow, Tee, Bracket };
inline constexpr int32 FacadePipeSlot = FacadeBaseSlots + FacadeCornerStyles * 4;
inline constexpr int32 FacadeSlots = FacadePipeSlot + 4;
// The meshes a kit's attachments are drawn with, a slot each after the modules' (FacadeSlots + its index); as many pieces.
inline constexpr int32 FacadeAttachSlots = 16;
inline constexpr int32 FacadeAllSlots = FacadeSlots + FacadeAttachSlots;
enum class EFacadeCornerPiece : uint8 { Corner, Roof, Parapet, Plinth };
// The slot of a corner style's piece (ECSCityCornerStyle; Auto is the kit's own).
int32 FacadeCornerSlot(ECSCityCornerStyle Style, EFacadeCornerPiece Piece);

// A kit's attachments as the passes read them (CSCityFacadeAttach.cpp; CSCityFacade.usf has the rows' layout): the pieces that
// go on (Ready, with a category and a wall mount, their own or their support's) and each slot's placement regions that face
// sideways and allow a category of theirs.
struct FFacadeAttachKit
{
	// 11 rows a piece (CSCityFacade.usf's ATTACH_PIECE_F): its box in its mount's frame (along, up; then out, with its clearance and
	// weight), its heights, and for each of 2 parts its frame there (3 rows) and its bounds. One a piece: its category bit, parts |
	// sample grid, its parts' meshes.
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

// A kit's tables as the writes take them (CityEditGpu A5, CSCityFacadeKit.cpp): its shape, its hash, and the mesh of each slot (null where it
// has none; the attachments' after the modules', FacadeSlots + their index), held for as long as the tables are.
struct FFacadeKitTables
{
	FFacadeKitShape Shape;
	uint64 Hash = 0;
	UStaticMesh* Meshes[FacadeAllSlots] = {};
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
};
// A plot's building: its box, its seed (from its id) and the ground under it.
FFacadeBuilding LotBuilding(const FLot& Lot);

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
	TConstArrayView<FFacadeBuilding> Others = {});
FFacadeMassing MassFacade(const FFacadeKitShape& Kit, const FFacadeBuilding& Building, const TSharedPtr<FFacadeFieldGpu>& Field = nullptr, int32 StyleBank = 0, int32 StyleKits = 0);
// Each building's massing as one bank of a write draws it (Buildings' order; none for a building with no box), waiting for the GPU: what a
// write no longer reads back (CityEditGpu A7), for whoever asks (ACSCityStreetActor::DescribeMassing).
TArray<FFacadeMassing> MassFacades(const FFacadeKitShape& Kit, TConstArrayView<FFacadeBuilding> Buildings, const TSharedPtr<FFacadeFieldGpu>& Field = nullptr, int32 StyleBank = 0,
	int32 StyleKits = 0);

// The GPU side of one owner's facade (a building tile, a city building): each slot's instance buffers, which only the
// render thread touches.
class FFacadeGpu;

// Where a write's components live: looked up when it lands, which may be never (null: the owner is gone).
using FFacadeComponents = TFunction<TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>*()>;

// Writes Buildings with Kit: when the counts are back and the modules written, a component per slot that has any, made in Owner and
// attached to Parent as Name, placed at Origin unturned (world; the instances are written relative to it), the others destroyed.
// Until then those of the last write stay drawn; a later write supersedes one still on its way. The field is the one in Owner's
// world. bFollowParent: the components move with Parent until the next write (a building being dragged); else they stay where they
// are put. OnMassing: each building's massing once landed, in Buildings' order.
//
// StyleKits: the kits the field's building styles name (1 the first; a null entry is Kit). Each building votes on the GPU for the
// style most of the cells along its walls have (ties to the lower number; an unset cell, or a style past the list, counts for 0,
// Kit, so a building only touching a painted patch stays Kit), and is put together from that kit alone. A bank a kit: the same buildings go to every bank, each keeps those that voted
// for it, and the components array holds FacadeAllSlots a bank. OnMassing comes once a bank, the others' buildings with no tiers.
void WriteFacade(AActor& Owner, USceneComponent* Parent, const FString& Name, const FVector& Origin, const UCSCityFacadeKit& Kit, TConstArrayView<FFacadeBuilding> Buildings,
	FFacadeComponents Components, TSharedPtr<FFacadeGpu>& Gpu, bool bFollowParent = false, TFunction<void(TConstArrayView<FFacadeMassing>)> OnMassing = nullptr,
	TConstArrayView<const UCSCityFacadeKit*> StyleKits = {});
// The same with the banks' tables in hand (FindKitBanks: the kit's first, then the style kits'): nothing worked out of the kits again. The
// one above takes them, waiting for any load.
void WriteFacade(AActor& Owner, USceneComponent* Parent, const FString& Name, const FVector& Origin, TConstArrayView<TSharedRef<const FFacadeKitTables>> Banks,
	TConstArrayView<FFacadeBuilding> Buildings, FFacadeComponents Components, TSharedPtr<FFacadeGpu>& Gpu, bool bFollowParent = false,
	TFunction<void(TConstArrayView<FFacadeMassing>)> OnMassing = nullptr);
// Whether a write to Gpu is still on its way.
bool FacadeWritePending(const TSharedPtr<FFacadeGpu>& Gpu);
// Components destroyed and the buffers handed back; a write on its way comes to nothing.
void ReleaseFacade(TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>& Components, TSharedPtr<FFacadeGpu>& Gpu);
// Only the writer's side let go: a write still on its way comes to nothing, and the components go on drawing what they were last given
// (the buffers are theirs too) until whoever keeps them destroys them.
void ReleaseFacadeGpu(TSharedPtr<FFacadeGpu>& Gpu);
}
