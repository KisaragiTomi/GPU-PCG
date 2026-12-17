// What the city's buildings are put together from: a facade kit after Night City's modular buildings (the rulings and
// findings below). A building's box is cut into a grid of bays about BayWidth square; its massing (a
// rectangle, an L, a U, a T or a ring, with setbacks or a tower on a podium) keeps some of the bays on each storey.
// Walls and windows fill the bays round each storey StoreyHeight high (the ground storey may take its own modules and
// height), a door goes in the front, corner pieces run up the outer corners and inner pieces up the inner ones, a
// parapet goes round every roof and roof tiles cover them. Every module is fitted into its cell by its bounds box:
// stretched along the facade and up, its own thickness kept, its +Y side out (towards the street) and +X along the
// facade once its QuarterTurns are applied; its pivot can be anywhere, but for the pieces a kit with bPlacedByOrigin places by
// it (the outer corners', the parapet and the plinth). The modules are drawn as GPU instances that a
// compute pass writes (CSCityFacade.h), so a building makes no mesh of its own; give the meshes Nanite, or each
// component uploads a copy of its mesh and waits for the render thread to.
//
// An outer corner piece about as wide as a bay or wider takes whole bays of both sides and is stretched to fit them, so
// a quarter cylinder or a cut-off wall makes round or chamfered corners (with RoofCorner to match); a narrower one is a
// pilaster that the end bays give its width. The upper storeys can stand out past a smaller base (ECSCityMassStack::
// Overhang), whole bays at a time. A building stands level, whatever the road beside it does (CSCityGround.h): its base
// at the top of the road along its front, a plinth down to the ground round it, and where the road falls away a platform in
// front, its sides and steps standing on down into the ground, so that as much of them shows as the slope leaves.
#pragma once

// ---------------------------------------------------------------------------------------------------------------------
// Rulings and findings (NightCity_BuildingKit.md, folded in here and deleted on 2026-11-12):
//  - Night City's buildings are made of a few hundred reused modules (wall bays, corners, cornices, balconies) on a bay grid;
//    the kit mirrors that with a slot per kind of module (walls, windows, doors, corners, parapets, roofs, plinths and more:
//    CSCity::EFacadeSlot, and four for each corner style), instanced, written by a compute pass (CSCityFacade.h), Nanite meshes.
//  - User rulings: buildings are always level, only roads slope (sloped overhangs were tried and removed); on a slope the
//    building gets a base height, plinth, front platform and stairs (only when the kit has Plinth); "the side wall standing out
//    of the base" means an upper-storey overhang. As much of the house logic as possible runs on the GPU: massing and layout
//    are in the shader (count -> async readback -> write), overhang and corner style come from the city field (4 m cells,
//    several pixels averaged). Test in the small levels (L_NCBuildingTypes, L_NCSlopeStreets, ...), not in Palmsland.
//  - Measured on Night City (11-12): faces of one building differ a lot (the two faces at a corner share 29% of their
//    modules), within a face they are regular, and half the modules are in-between pieces; the kit is the other way round.
//    Upper storeys reach over the sidewalk and road (three in ten curb points have a building above, from the second storey,
//    Scripts/NightCity/nc_overhang.py). Not done: a "face recipe" per face.
//  - User rulings 11-12: what hangs over the street is an object of its own, an air block (CSCityAirLots.h), with no host
//    building and no brackets, floating if nothing stands behind it; the street's air is the road's, each side's up to the middle
//    less half a gap, so the two sides never meet. One style buffer (ACSCityFieldActor's building styles) picks each building's
//    kit by one vote over its walls (most cells, ties to the lower number), so a building is all one kit; a wall only varies within
//    it (SideWindowChance, BackWindowChance). Kits of different families meet cleanly at 4% of Night City's joints
//    (Scripts/NightCity/nc_joints.py), which is why the vote is never taken per module.
//  - Bridges between buildings, cables and pipes are one kind of link with different profiles (Docs/NightCity_Buildings_Plan.md,
//    section 6; not implemented).
//  - Pipes on Night City's facades (11-13, Scripts/NightCity/nc_pipes.py over 250k pipe pieces and 18k faces): only a fifth of the
//    pieces are on ordinary facades (the rest on roofs, industry, megabuildings); there they are thin (15 cm most, 26, 10-20 cable
//    conduit, a few 48; the 100-200 cm pipes and 150 cm ducts are not facade pipes) and come in systems: a riser, often with one to
//    three thin ones beside it 24 cm apart (centres), with a branch along each storey near its floor line, the same on every storey
//    (a comb); stacks of drain pipes near a face's ends with an elbow at every break; short pipes down from the roof's edge. Risers
//    keep off windows (23% of their length over one, against 37% for any place on the face) and keep to joints between modules
//    (23% within 30 cm of one, against 14%), sit low (their middle a third of the way up the face; 36% from the ground, 19% to the
//    top), stand about 30 cm (centre) off the wall, and four in ten end in an elbow. Only 4% of faces have one, about one a 10 m
//    where they do: few faces, each with a whole system; street fronts and others alike. FCSCityFacadePipes is the simple
//    version: one system a wall at most, a riser and its comb.
//  - User rulings 11-16, standing out of the walls: columns, parapets and the like stand out of the facade (not bay windows) by a
//    fixed depth that is the component's own, after Night City's components: the simple models are made at their sizes and placed
//    by their origin (bPlacedByOrigin), so that a column stands out 30 cm and a cornice 40 because their meshes reach that far past
//    the wall. Nothing is stretched to make it (a city-field layer that grew the pieces out of the walls by a painted expectation was
//    tried the same day and removed: stretching went wrong too easily). Pilasters and cornices of their own
//    (Docs/NightCity_Buildings_Plan.md, 4.1 stage 1) are to be made and placed the same way.
// ---------------------------------------------------------------------------------------------------------------------

#include "CoreMinimal.h"
#include "Engine/DataAsset.h"
#include "CSCityFacadeKit.generated.h"

class UCSCityAttachmentProfile;
class UStaticMesh;

/** A piece the kit's buildings carry on their walls: an air conditioner, a sign (CSCityFacade.h, attachments). */
USTRUCT(BlueprintType)
struct CSROADNET_API FCSCityFacadeAttachment
{
	GENERATED_BODY()

	/** The piece's own data asset: its mesh, its wall mount, and in Placement what wall it needs, the height it is most at home at
	 *  and its clearance. Only Ready pieces with a category go on. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachments")
	TObjectPtr<UCSCityAttachmentProfile> Piece;

	/** How often it is tried: AttachmentDensity x Weight times a square metre of wall that allows it, each try kept at the odds
	 *  its preferred height gives it there. A piece that fits only a narrow band (a shop sign over the shop front) wants a
	 *  larger weight. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachments", meta = (ClampMin = "0"))
	float Weight = 1.0f;
};

/** One kind of module. */
USTRUCT(BlueprintType)
struct CSROADNET_API FCSCityFacadeModule
{
	GENERATED_BODY()

	/** Empty: the slot is left out (a window slot without a mesh takes walls, and the other way round). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade")
	TObjectPtr<UStaticMesh> Mesh;

	/** Quarter turns about Z, counter-clockwise from above, that bring the mesh's outside to +Y. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade", meta = (ClampMin = "0", ClampMax = "3"))
	int32 QuarterTurns = 0;
};

/** A building's footprint on its bay grid. The front row of bays (the street side) is always kept. */
UENUM(BlueprintType)
enum class ECSCityMassShape : uint8
{
	/** Drawn from the kit's shape weights and the building's seed. */
	Auto,
	/** Every bay. */
	Box,
	/** A back corner cut away. */
	L,
	/** A notch cut into the back between two wings. */
	U,
	/** Both back corners cut away. */
	T,
	/** A courtyard in the middle, open to the sky. */
	Courtyard,
	/** Its plot's drawn shape (CityBitmapLayout_Plan.md step 2): only a massing read back says so; asked of a building, it is Auto. */
	Drawn UMETA(Hidden),
};

/** How a building's upper storeys sit on its lower ones. */
UENUM(BlueprintType)
enum class ECSCityMassStack : uint8
{
	/** Drawn from the kit's chances and the building's seed. */
	Auto,
	/** Every storey on the whole footprint. */
	None,
	/** The upper storeys step back from the street (and on tall buildings once more), leaving roof terraces. */
	Setback,
	/** A low podium on the whole footprint with a narrower tower on it. */
	PodiumTower,
	/** The upper storeys stand out past a smaller base, on columns over a flat soffit (ECSCityMassOverhang says where). */
	Overhang,
};

/** Which sides of the upper storeys stand out past the base. */
UENUM(BlueprintType)
enum class ECSCityMassOverhang : uint8
{
	/** Drawn from the building's seed. */
	Auto,
	/** Over the street. */
	Front,
	/** The two side walls stand out past the base; front and back stay flush. */
	Sides,
	FrontAndSides,
	AllRound,
};

/** Which pieces an outer corner takes. The city's field (ACSCityFieldActor) can ask for one corner by corner, a building for one
 *  all round; a style the kit has no Corner for is the kit's own. In order: a new style goes at the end, the field stores them. */
UENUM(BlueprintType)
enum class ECSCityCornerStyle : uint8
{
	/** The field's, else the kit's own Corner and its pieces. */
	Auto,
	Square,
	Chamfer,
	Round,
	RoundLarge,
};

/** A corner style's pieces, placed as the kit's own Corner, RoofCorner, ParapetCorner and PlinthCorner are. */
USTRUCT(BlueprintType)
struct CSROADNET_API FCSCityCornerSet
{
	GENERATED_BODY()

	/** Empty: the kit has no such style. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade")
	FCSCityFacadeModule Corner;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade")
	FCSCityFacadeModule RoofCorner;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade")
	FCSCityFacadeModule ParapetCorner;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade")
	FCSCityFacadeModule PlinthCorner;
};

/** Pipes up the walls after Night City's (Scripts/NightCity/nc_pipes.py; CSCityFacade.usf, pipes): now and then a wall gets one
 *  system, a main pipe with up to two thin ones beside it, standing beside a joint between bays on a column with no windows (over
 *  windows only where a wall has nothing else). It comes up from the base or out of the wall at a storey (never across a shop
 *  front or the door), and goes on to the top, over the parapet down onto the roof, or one to three storeys, turning into the
 *  wall. Often the main pipe has a branch along every storey it passes, the same length on each, a tee on the pipe and an elbow
 *  into the wall at its end. Brackets hold every pipe. Where another building written with it covers the wall (a neighbour against
 *  a party wall, an air block over the street: by its own massing, so a neighbour's terrace leaves the wall over it open), the pipes
 *  keep to the longer stretch out of it, above or below, or the wall has none. The pipes come before the attachments: no
 *  attachment goes where they are.
 *
 *  The pieces are made for a pipe 100 cm across and scaled to each pipe's diameter (QuarterTurns are not used): Straight along
 *  +Z from 0 to 100, stretched to each run's length; Elbow coming in along +Z at its origin and going out along +X at
 *  (100, 0, 100); Tee through along Z from -60 to 60, its branch along +X out to 60; Bracket round a pipe along Z through its
 *  origin, its plate against the wall at Y = -80 (a pipe's centre stands 0.8 of its diameter off the wall). All four are needed;
 *  without them, or with Chance 0, there are no pipes. */
USTRUCT(BlueprintType)
struct CSROADNET_API FCSCityFacadePipes
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pipes")
	FCSCityFacadeModule Straight;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pipes")
	FCSCityFacadeModule Elbow;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pipes")
	FCSCityFacadeModule Tee;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pipes")
	FCSCityFacadeModule Bracket;

	/** The odds that a wall gets a system, each wall of each tier on its own. Night City's ordinary facades: 4% have one, and those
	 *  that have one have about one a 10 m. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pipes", meta = (ClampMin = "0", ClampMax = "1"))
	float Chance = 0.0f;

	/** The odds that the main pipe has a branch along every storey it passes. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pipes", meta = (ClampMin = "0", ClampMax = "1"))
	float BranchChance = 0.5f;

	/** The odds that the pipes go on to the tier's top (over the parapet onto the roof, or under the tier above); otherwise they stop
	 *  one to three storeys up. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pipes", meta = (ClampMin = "0", ClampMax = "1"))
	float FullHeightChance = 0.4f;

	/** The odds that the pipes come up from the tier's base (the ground, or the roof under the tier); otherwise out of the wall at a
	 *  storey, more often a low one. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pipes", meta = (ClampMin = "0", ClampMax = "1"))
	float FromBaseChance = 0.4f;

	/** The main pipe's diameter (Night City's most common facade pipes: 26 and 15 cm). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pipes", meta = (ClampMin = "4", Units = "cm"))
	float Diameter = 26.0f;

	/** The thin ones' beside it. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pipes", meta = (ClampMin = "4", Units = "cm"))
	float ThinDiameter = 15.0f;

	/** At most this many thin pipes beside the main one (Night City: three in five risers stand alone, most others in twos and threes). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pipes", meta = (ClampMin = "0", ClampMax = "2"))
	int32 Companions = 2;

	/** A branch's height above its storey's floor, under the sills. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pipes", meta = (ClampMin = "0", Units = "cm"))
	float BranchHeight = 40.0f;

	/** A branch reaches one to this many bays along the wall, the room there allowing. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pipes", meta = (ClampMin = "1", ClampMax = "8"))
	int32 BranchBays = 2;

	/** The brackets' spacing along a pipe. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pipes", meta = (ClampMin = "50", Units = "cm"))
	float BracketEvery = 200.0f;
};

UCLASS(BlueprintType)
class CSROADNET_API UCSCityFacadeKit : public UDataAsset
{
	GENERATED_BODY()

public:
	/** A bay of plain wall. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade")
	FCSCityFacadeModule Wall;

	/** A bay with a window: whole columns of bays are windows, WindowChance of them. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade")
	FCSCityFacadeModule Window;

	/** The ground storey's bay on the front where the door is. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade")
	FCSCityFacadeModule Door;

	/** Up each outer corner, a storey at a time (and the parapet's height on top); as wide as the bays start in from the corner. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade")
	FCSCityFacadeModule Corner;

	/** Round every roof, a bay at a time, kept at its own height. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade")
	FCSCityFacadeModule Parapet;

	/** Tiles over every roof and terrace, a bay square, their tops at the storey's top. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade")
	FCSCityFacadeModule Roof;

	/** Up each inner corner (an L's, a U's), in the open square outside both walls, its box's corner on the corner;
	 *  kept at its own width and depth. Empty: the walls just meet. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade")
	FCSCityFacadeModule CornerInner;

	/** The ground storey's plain bays (Night City's gf walls). Empty: the ground storey takes walls and windows. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Ground")
	FCSCityFacadeModule GroundWall;

	/** The ground storey's glazed bays, shop fronts, GroundWindowChance of them. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Ground")
	FCSCityFacadeModule GroundWindow;

	/** The roof over an outer corner when Corner is round or cut off (Night City's corner_round_floor): over the corner's
	 *  square, placed as Corner is, its top at the storey's top; the roof tiles keep out of that square. Where such a corner
	 *  stands on the roof of a lower tier (a tower's corners on its podium, a setback's front corners), that roof's tiles go on
	 *  under its whole square, and over such a corner of a base under an overhang the soffit tiles do, so that the rest of the
	 *  square is not left open into the hollow tier (CSCityFacade.usf, FacadeInCornerSquareOf). Empty: the tiles cover the
	 *  corner's bays and stand out past a round corner. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Corners")
	FCSCityFacadeModule RoofCorner;

	/** The piece on top of an outer corner, as wide as Corner, at the parapet's height (Night City's
	 *  facade_top_w600_corner_round). Empty: Corner stretched to that height. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Corners")
	FCSCityFacadeModule ParapetCorner;

	/** Under the storeys that stand out past the base, a bay square, its top at their floor (Night City's bottom_cover).
	 *  Empty: the roof tile. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Overhang")
	FCSCityFacadeModule Soffit;

	/** Under the outer edge of a flat overhang, ColumnEvery bays apart and at its corners, from the ground to the soffit;
	 *  kept at its own width and depth. Empty: nothing holds it up. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Overhang")
	FCSCityFacadeModule Column;

	/** Under the walls, a bay at a time, its top at the building's base, stretched down to PlinthSink under the ground; along the
	 *  platform's edges too. Empty: no plinth, and the building goes half a metre into the ground at its lowest instead. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Slope")
	FCSCityFacadeModule Plinth;

	/** Under an outer corner, placed as Corner is, its top at the base. Empty: Corner stretched down. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Slope")
	FCSCityFacadeModule PlinthCorner;

	/** The floor of the platform in front of a building the road falls away from, a bay wide, its top level with the base. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Slope")
	FCSCityFacadeModule Platform;

	/** A flight of steps down from the platform's edge: +X across it, +Y the way down from its top step at the box's -Y side,
	 *  its top at the box's top. As many flights one after another as the drop asks and there is room for, the ground hiding
	 *  what lies below it; steeper when the room runs out before the ground. Empty: no steps. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Slope")
	FCSCityFacadeModule Stair;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Corner Styles")
	FCSCityCornerSet SquareCorners;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Corner Styles")
	FCSCityCornerSet ChamferCorners;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Corner Styles")
	FCSCityCornerSet RoundCorners;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Corner Styles")
	FCSCityCornerSet RoundLargeCorners;

	/** The bays of each side come nearest this width (the modules stretch to fit); a building's footprint is a grid of them. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade", meta = (ClampMin = "50", Units = "cm"))
	float BayWidth = 300.0f;

	/** A storey's height: a building's height is rounded to whole storeys. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade", meta = (ClampMin = "100", Units = "cm"))
	float StoreyHeight = 400.0f;

	/** The ground storey's height (Night City's gf modules are 450 cm). 0: StoreyHeight. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Ground", meta = (ClampMin = "0", Units = "cm"))
	float GroundStoreyHeight = 0.0f;

	/** How likely a column of bays is windows rather than walls, drawn from the building's seed, the side and the
	 *  column; a column is the same all the way up (as 84% of Night City's are) and lines up across setbacks. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade", meta = (ClampMin = "0", ClampMax = "1"))
	float WindowChance = 0.6f;

	/** The same on a building's two sides and on its back (negative: WindowChance): each wall's own variant of the kit, plainer away
	 *  from the street, as Night City's turn to plain back walls round a corner. A building is all one kit; only this differs. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade", meta = (ClampMin = "-1", ClampMax = "1"))
	float SideWindowChance = -1.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade", meta = (ClampMin = "-1", ClampMax = "1"))
	float BackWindowChance = -1.0f;

	/** Columns drawn together: 2 makes pairs of window columns and pairs of wall columns. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade", meta = (ClampMin = "1", ClampMax = "8"))
	int32 ColumnGroup = 1;

	/** How likely a ground-storey bay is a shop front (GroundWindow) rather than GroundWall. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Ground", meta = (ClampMin = "0", ClampMax = "1"))
	float GroundWindowChance = 0.7f;

	/** How often each footprint is drawn (Night City's masses: 58% rectangles, 15% L, 10% U/T/Z, 1.5% courtyards). A
	 *  shape the grid is too small for falls back to a box. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Massing", meta = (ClampMin = "0"))
	float BoxWeight = 0.58f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Massing", meta = (ClampMin = "0"))
	float LWeight = 0.15f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Massing", meta = (ClampMin = "0"))
	float UWeight = 0.06f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Massing", meta = (ClampMin = "0"))
	float TWeight = 0.04f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Massing", meta = (ClampMin = "0"))
	float CourtyardWeight = 0.02f;

	/** How likely a building of MinSetbackStoreys or more steps back (59% of Night City's masses have a taller one
	 *  rising at their edge). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Massing", meta = (ClampMin = "0", ClampMax = "1"))
	float SetbackChance = 0.35f;

	/** How likely a building of six storeys or more is a tower on a podium (drawn before the setback). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Massing", meta = (ClampMin = "0", ClampMax = "1"))
	float PodiumChance = 0.15f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Massing", meta = (ClampMin = "2"))
	int32 MinSetbackStoreys = 4;

	/** How likely a building of three storeys or more stands out past its base (drawn after the tower, before the setback). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Massing", meta = (ClampMin = "0", ClampMax = "1"))
	float OverhangChance = 0.0f;

	/** How many bays the upper storeys stand out by. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Massing", meta = (ClampMin = "1", ClampMax = "4"))
	int32 OverhangBays = 1;

	/** Bays between columns along an overhang's edge. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Overhang", meta = (ClampMin = "1", ClampMax = "16"))
	int32 ColumnEvery = 2;

	/** How far the columns stand in from the overhang's edge. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Overhang", meta = (ClampMin = "0", Units = "cm"))
	float ColumnInset = 0.0f;

	/** How far the plinth, the platform's sides and the columns go on under the ground. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Slope", meta = (ClampMin = "0", Units = "cm"))
	float PlinthSink = 50.0f;

	/** How far the platform reaches out from the front, no further than the plot's room to the road leaves for a flight of steps. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Slope", meta = (ClampMin = "0", Units = "cm"))
	float PlatformDepth = 150.0f;

	/** The drop along the front under which there is no platform, and no steps where it comes to less. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Slope", meta = (ClampMin = "0", Units = "cm"))
	float PlatformMinDrop = 15.0f;

	/** Bays between flights of steps along the platform, counted from the door. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade|Slope", meta = (ClampMin = "1", ClampMax = "32"))
	int32 StairEvery = 4;

	/** What the buildings carry on their walls (16 pieces and 16 meshes at most). A piece goes only where its module's placement
	 *  profile (UCSCityPlacementBinding) allows its category, its whole footprint on such regions, kept at the heights its own
	 *  data asset prefers, and no two pieces' boxes (grown by their clearance) meet. Empty: none. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachments")
	TArray<FCSCityFacadeAttachment> Attachments;

	/** Tries per square metre of wall for each unit of a piece's Weight: heights, room and each other decide how many stay. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachments", meta = (ClampMin = "0", ClampMax = "4"))
	float AttachmentDensity = 0.02f;

	/** Why any of Attachments cannot go on (not Ready, no category, no wall mount or bracket that fits, too many), or that no
	 *  module has placement regions allowing them; empty when all can. */
	UFUNCTION(BlueprintCallable, Category = "Attachments")
	TArray<FString> CheckAttachments() const;

	/** Pipes up the walls (none unless its four pieces are set and Chance is above 0). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pipes")
	FCSCityFacadePipes Pipes;

	/** The outer corners' pieces (Corner, ParapetCorner, PlinthCorner and the corner styles' corner, parapet and plinth pieces), the
	 *  Parapet and the Plinth are made with their outside at the mesh's Y = 0 and an outer corner's corner at its origin, as the Night
	 *  City simple models are (Scripts/NightCity/MakeNCSimpleModules.py): they are placed by that origin, and whatever of a mesh
	 *  reaches out past it stands out of the walls by as much. That is how far a column or a cornice stands out: a fixed depth, the
	 *  mesh's own, never stretched; scale the mesh to change it. A corner piece takes off the walls' end bays only what of it lies
	 *  inside its origin, and one that takes whole bays is stretched to them about its origin. Where a lower tier's parapet stops at a
	 *  taller tier flush with it (a setback's side), the parapet goes on under that tier's corner piece, so that the piece stands on it.
	 *  Off: every module is fitted by its box, its +Y side on the outline. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Facade")
	bool bPlacedByOrigin = false;

	// The slots in CSCity::EFacadeSlot's order, then the corner styles' pieces, then the pipes' (CSCity::EFacadePipePiece's order).
	const FCSCityFacadeModule& Module(int32 Slot) const;

	/** The facade's slot names, in the order a building's Facade array holds its components (a street's, for each of its kits in turn):
	 *  CSCity::EFacadeSlot's, each corner style's four pieces ("SquareCorner"), the pipes' four ("PipeStraight"), then the attachments'
	 *  ("Attachment0"). For scripts, which cannot enumerate those plain enums (Scripts/ue_shots.py); CSCityFacadeKit.cpp holds the names
	 *  to the enums, so that a slot added, moved or renamed there does not compile until its name follows. */
	UFUNCTION(BlueprintPure, Category = "Facade")
	static TArray<FName> GetFacadeSlotNames();

	// /PCGPlugins/CSRoadNet/Houses/Facade/DA_FacadeKit_Simple: boxes put together (Scripts/CS2Road/MakeFacadeKit.py).
	static UCSCityFacadeKit* Default();
	// The kit a building is put together from: its own (a building actor's, a street's, a lot's, a network's), else Default().
	static UCSCityFacadeKit* Resolve(UCSCityFacadeKit* Kit) { return Kit ? Kit : Default(); }
	// A storey's height (cm), at least StoreyHeight's ClampMin of 1 m, which a kit set from code skips; 4 m without a kit.
	static double StoreyCm(const UCSCityFacadeKit* Kit) { return Kit ? FMath::Max(double(Kit->StoreyHeight), 100.0) : 400.0; }

	// Loaded or changed: the meshes its attachments need are loaded without waiting (CSCityFacadeKit.cpp), so that the writes find them in
	// (CSCityFacade.h, the kit's tables).
	virtual void PostLoad() override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif
};
