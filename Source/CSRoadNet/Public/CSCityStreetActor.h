// A street front: buildings along a spline, put together from a facade kit on the GPU as the batch buildings are
// (CSCityFacade.h). Its plots are laid out on the GPU as the road network's batch plots are (CSCityStreetLotsGpu.h, the
// layout CSCity::LayoutLots has): on one side of the spline or both, one every Frontage, Setback from the street's edge,
// none over a path or across a terrace's side (CSCitySiteGpu.h); their heights are drawn from a storey distribution, and a
// fabric preset fills in the plots and heights of one of Night City's fabrics (measured by Scripts/NightCity/nc_fabric.py).
// Edits stay local: a plot can be emptied or given its storeys and massing (Overrides, which come before any draw), a
// special building (ACSCityBuildingActor) dropped on the street takes its place, and the spline's points' scale (Z)
// scales the storeys near them. The city field's building maps (CityEditGpu wave 13 S; CSCityStreetLotsGpu.h, CSCity.StreetBuildingMaps)
// give a plot the storeys painted under it and leave one open where no-build is painted under it, after its Overrides and before any
// draw; they never move a plot (their density 1..100 %, size and facing are not read).
//
// It stands on its own: a level with no road network is enough to try a kit or a fabric. Hung under a road (an
// ACSRoadSplineActor) with bFollowRoad it lines a stretch of that road instead of its own spline. Belonging to a road
// network (NetworkOf), it keeps clear of the network's roads as its road map has them (CityEditGpu wave 13 C13: read on the GPU,
// ACSRoadNetworkActor::PlotRoads; none before the network's first build), and reserves its strip of ground: the network's
// batch plots and the alleys keep out of it, so the stretch it lines is its own.
//
// What the GPU draws of its buildings is not read back with every write (CityEditGpu A7, 2026-11-18: 64 B a building, only for Plots'
// text): DescribeMassing reads it when asked. What changed in a level asks the layout after it to follow in one place (LayoutAfter: the
// network builds again, else the streets after it).
//
// Laid out on the GPU (CityEditGpu wave 9 F8; the user's rulings of 2026-11-06 and 11-18): every layout is a scan of its own
// (CSCityStreetLotsGpu.h) whose plots, and the GPU's verdict on what changed since the scan before, come back a frame or two later:
//  - An edit of the street (Rebuild: its construction script, a move, its spline, an undo, a load, a kit's meshes in) is written once its
//    layout is back, whatever the verdict, and has what comes after it follow (LayoutAfter).
//  - A change about it (the field, a path or a terrace, FieldChanged; the network's roads, UpdateFromNetwork once the network's road map is
//    written; a street before it or a building placed by hand, RelayoutStreets) is written only when the verdict says a lane changed, and
//    has what comes after it follow only when its plots changed.
//  - Layouts land in the order they were started; one that lands after a later one only adds what it found to what is to be written.
//  - The plots as they stand on the ground: on a terrace at its top (the GPU's site); else with bOnGround on what the physics traces
//    find under them (the CPU's, only when the plots changed: the GPU has no world's collision), else at the street's height.
//  - With air blocks, they are laid out afresh (CSCityAirLotsGpu.h's run) before a write when what they read may have changed (its plots,
//    its inputs), and written with the buildings once back.
#pragma once

#include "CoreMinimal.h"
#include "Components/SplineComponent.h"
#include "Containers/Ticker.h"
#include "GameFramework/Actor.h"
#include "CSCityAirBlockSettings.h"
#include "CSCityFacadeKit.h"
#include "CSCityStreetActor.generated.h"

class ACSRoadSplineActor;
class UCSCityFacadeKit;
class UCSGpuInstancedMeshComponent;
namespace CSCity
{
class FFacadePage;
struct FAirLot;
struct FRoadLine;
struct FStreetLotsResult;
struct FStreetPlot;
}
struct FCSCityStreetActor_Layout;
struct FCSCityStreetActor_Request;

/** Which sides of the street have buildings, looking along the spline. */
UENUM(BlueprintType)
enum class ECSCityStreetSides : uint8
{
	Both,
	Right,
	Left,
};

UENUM(BlueprintType)
enum class ECSCityStreetSide : uint8
{
	Right,
	Left,
};

/** Night City's fabrics (Scripts/NightCity/nc_fabric.py measured them): choosing one fills in the plots and heights below. */
UENUM(BlueprintType)
enum class ECSCityFabric : uint8
{
	/** The values as set. */
	Custom,
	/** A: low-rise scatter at the city's edge, 2-3 storeys, wide gaps (19% of the ground built on). */
	LowScatter UMETA(DisplayName = "A Low-rise Scatter"),
	/** B: low and mid-rise mixed, 4 storeys (9 one in ten), plots left open (36%). */
	MidMixed UMETA(DisplayName = "B Mid-rise Mixed"),
	/** C: a continuous mid-rise street wall, 6 storeys, now and then a tall one (67%). */
	StreetWall UMETA(DisplayName = "C Mid-rise Street Wall"),
	/** D: the high-rise core, towers on podiums, 22 storeys (45 one in ten), hardly a gap (81%). */
	HighCore UMETA(DisplayName = "D High-rise Core"),
};

/** One plot set by hand: which one (the Plots list names them), and what stands on it. */
USTRUCT(BlueprintType)
struct CSROADNET_API FCSCityStreetLot
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot")
	ECSCityStreetSide Side = ECSCityStreetSide::Right;

	/** Its slot along the street, from 0 at the spline's start. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot", meta = (ClampMin = "0"))
	int32 Slot = 0;

	/** Nothing built there: the plot stays open (and still reserved). Its row says so whatever the city field paints there (no-build too). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot")
	bool bEmpty = false;

	/** 0: the storeys the city field paints under it, else drawn as the others are. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot", meta = (ClampMin = "0", EditCondition = "!bEmpty"))
	int32 Storeys = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot", meta = (EditCondition = "!bEmpty"))
	ECSCityMassShape MassShape = ECSCityMassShape::Auto;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot", meta = (EditCondition = "!bEmpty"))
	ECSCityMassStack MassStack = ECSCityMassStack::Auto;

	/** With an overhang: which sides stand out past the base. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot", meta = (EditCondition = "!bEmpty"))
	ECSCityMassOverhang MassOverhang = ECSCityMassOverhang::Auto;

	/** Auto: as the city's field has them (ACSCityFieldActor), else the kit's own. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot", meta = (EditCondition = "!bEmpty"))
	ECSCityCornerStyle CornerStyle = ECSCityCornerStyle::Auto;
};

/** The street of an ACSCityStreetActor: only its points' x and y count for the plots; their scale's Z scales the storeys
 *  near them. */
UCLASS(ClassGroup = (CS2Road))
class CSROADNET_API UCSCityStreetSplineComponent : public USplineComponent
{
	GENERATED_BODY()

public:
	UCSCityStreetSplineComponent(const FObjectInitializer& ObjectInitializer);

	// Every change of the curve, from the editor's spline tools (each step of a drag) or from code.
	virtual void UpdateSpline() override;
};

UCLASS()
class CSROADNET_API ACSCityStreetActor : public AActor
{
	GENERATED_BODY()

public:
	ACSCityStreetActor();
	virtual ~ACSCityStreetActor() override;
	// Declared here so UHT does not define it in the .gen.cpp, where Layout's type is incomplete (as ACSRoadNetworkActor's).
	ACSCityStreetActor(FVTableHelper& Helper);

	/** The street's centre line (unless it follows a road). */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "City Street")
	TObjectPtr<UCSCityStreetSplineComponent> Street;

	/** Hung under a road (an ACSRoadSplineActor): line that road from FollowFrom to FollowTo, as wide as it is, instead of
	 *  the own spline. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street")
	bool bFollowRoad = true;

	/** Where along the road the street starts. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street", meta = (ClampMin = "0", Units = "m", EditCondition = "bFollowRoad"))
	float FollowFrom = 0.0f;

	/** Where along the road it ends; 0: at the road's end. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street", meta = (ClampMin = "0", Units = "m", EditCondition = "bFollowRoad"))
	float FollowTo = 0.0f;

	/** The street's width about its own spline (the plots stand Setback from its edge). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street", meta = (ClampMin = "0", Units = "m"))
	float StreetWidth = 0.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street")
	ECSCityStreetSides Sides = ECSCityStreetSides::Both;

	/** Fills in the plots and heights below as one of Night City's fabrics; any of them can be changed afterwards. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street")
	ECSCityFabric Fabric = ECSCityFabric::Custom;

	/** Along the street per plot, of which Gap stays between neighbours (0: a continuous street wall). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street|Plots", meta = (ClampMin = "4", Units = "m"))
	float Frontage = 16.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street|Plots", meta = (ClampMin = "0", Units = "m"))
	float Gap = 2.0f;

	/** From the street's edge to the plots. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street|Plots", meta = (ClampMin = "0", Units = "m"))
	float Setback = 3.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street|Plots", meta = (ClampMin = "2", Units = "m"))
	float MinDepth = 10.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street|Plots", meta = (ClampMin = "2", Units = "m"))
	float MaxDepth = 18.0f;

	/** How many plots are left open (drawn from each plot's id): with the gaps, how much of the street is built on. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street|Plots", meta = (ClampMin = "0", ClampMax = "1"))
	float Vacancy = 0.0f;

	/** Half the buildings have fewer storeys than this... */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street|Height", meta = (ClampMin = "1"))
	float MedianStoreys = 4.0f;

	/** ...and nine in ten fewer than this (a log-normal spread between them, as Night City's roofs have). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street|Height", meta = (ClampMin = "1"))
	float P90Storeys = 8.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street|Height", meta = (ClampMin = "1"))
	int32 MinStoreys = 1;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street|Height", meta = (ClampMin = "1"))
	int32 MaxStoreys = 60;

	/** The chances below instead of the kit's: whether a building is a tower on a podium (six storeys or more), else
	 *  stands out past its base (three or more), else steps back (four or more). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street|Massing")
	bool bOverrideStacking = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street|Massing", meta = (ClampMin = "0", ClampMax = "1", EditCondition = "bOverrideStacking"))
	float PodiumChance = 0.15f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street|Massing", meta = (ClampMin = "0", ClampMax = "1", EditCondition = "bOverrideStacking"))
	float OverhangChance = 0.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street|Massing", meta = (ClampMin = "0", ClampMax = "1", EditCondition = "bOverrideStacking"))
	float SetbackChance = 0.35f;

	/** What the plots' depths and heights and the buildings' massing and windows are drawn from. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street")
	int32 Seed = 1;

	/** What the buildings are put together from (heights in whole storeys of it). Empty: UCSCityFacadeKit::Default. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street")
	TObjectPtr<UCSCityFacadeKit> Kit;

	/** The kits the city field's building styles name (style 1 the first; a null entry is Kit): each building and air block takes the style
	 *  most of the cells along its walls have and is all that one kit (ACSRoadNetworkActor::StyleKits). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street")
	TArray<TObjectPtr<UCSCityFacadeKit>> StyleKits;

	/** Boxes over the street, each side's up to the middle less half a gap (CSCityAirLots.h); their storeys are Kit's. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street")
	FCSCityAirBlockSettings AirBlocks;

	/** Each building stands on whatever the ground below its plot is (traced, half a metre into it below its lowest
	 *  corner); else on the street's height. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street")
	bool bOnGround = true;

	/** Plots set by hand. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Street")
	TArray<FCSCityStreetLot> Overrides;

	/** Every plot as last laid out: side and slot (what Overrides name), storeys and size; Describe Massing adds what the GPU draws on it. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "City Street")
	TArray<FString> Plots;

	UPROPERTY(VisibleAnywhere, Transient, Category = "City Street")
	int32 NumBuildings = 0;

	UPROPERTY(VisibleAnywhere, Transient, Category = "City Street")
	int32 NumAirBlocks = 0;

	/** What it lines: the own spline, or the road it follows (or why it cannot). */
	UPROPERTY(VisibleAnywhere, Transient, Category = "City Street")
	FString Status;

	/** The kit's modules, a component per slot (null where the kit has none), made when it builds. Kept out of undo and copies
	 *  (CityEditGpu C7): a copy or a load writes its own. */
	UPROPERTY(VisibleAnywhere, Transient, DuplicateTransient, NonTransactional, TextExportTransient, Category = "City Street")
	TArray<TObjectPtr<UCSGpuInstancedMeshComponent>> Facade;

	/** Hangs it under the road nearest its spline's start, following it. */
	UFUNCTION(CallInEditor, Category = "City Street")
	void FollowNearestRoad();

	/** Adds to each building's line in Plots what the GPU draws of it (its footprint, its stacking, its style, the corners its box made it
	 *  take where it had no room for its own), read back there and then
	 *  (it waits for the GPU): the writes do not read it back. */
	UFUNCTION(CallInEditor, Category = "City Street")
	void DescribeMassing();

	// The road it follows: its attach parent, when bFollowRoad.
	ACSRoadSplineActor* FollowedRoad() const;
	// The ground it keeps (world space, counter-clockwise convex pieces): its strip along each side it builds on, from
	// the street's edge back as deep as a plot may be, and every plot.
	const TArray<TArray<FVector2D>>& Reservations() const;
	// The plots as last laid out (world space, counter-clockwise), built on or not.
	TArray<TArray<FVector2D>> PlotCorners() const;

	// Lays the plots out again (on the GPU) and writes the modules once they are back (drawn a frame or two later, no wait for the
	// render thread); then has the network (or, with none, the streets after it) follow.
	void Rebuild();
	// What the field, the paths or the terraces ask of its plots and buildings may have changed over a world box: laid out again and,
	// if the GPU finds anything changed, written again; nothing when the box is clear of it (a street of no network:
	// ACSCityFieldActor::GroundChanged).
	void FieldChanged(const FBox2D& Box);
	// The network's part (NetworkOf), once its road map is written (CityEditGpu wave 13 C13: ACSRoadNetworkActor's RoadMapReadyForStreets):
	// lays the plots out with the roads as the map has them now (its layout reads them on the GPU). With bWait (a build that waits: the
	// network's batch plots and ground read its plots next), the layout and its air blocks are back before it returns: true when it wrote.
	// Else: true when a layout was started.
	bool UpdateFromNetwork(bool bWait = false);
	// The street's centre line as laid out from (world space, points about 2 m apart), along the followed road's
	// stretch or the own spline.
	TArray<FVector> CentreLine() const;
	// The streets of the level laid out again in name order (given After, only those after it): with no road network,
	// what a special building's change, or a street's, asks for.
	static void RelayoutStreets(const ULevel* Level, const ACSCityStreetActor* After = nullptr);
	// What a change of a street or a special building asks of the layout after it: the network it belongs to builds again; with none, the
	// streets after it (given After, a street: those after it by name; else all of them) are laid out again (review C27: the one place).
	static void LayoutAfter(const AActor& Changed, const ACSCityStreetActor* After = nullptr);
	// Tests: how many times its modules were written (or let go) since it was made.
	int32 WritesForTest() const { return Writes; }
	// Tests: whether its modules are unloaded, far from every view (CityEditGpu wave 11 U; CSCityFacade.h, "Residency").
	bool IsFacadeUnloadedForTest() const { return bFacadeUnloaded; }
	// CityEditGpu wave 13 C13. Tests: the layouts it started since it was made; its network's road map's serial when the latest of them
	// started (0: no map); the lanes the latest one back found changed (CSCityStreetLotsGpu.h's StreetLane*; 0 before one).
	int32 LayoutsStartedForTest() const;
	uint64 LayoutMapSerialForTest() const;
	uint32 LayoutMaskForTest() const;
	// CityEditGpu wave 13 C13. Tests: its air blocks' footprints as last landed (world space, counter-clockwise rectangles).
	TArray<TArray<FVector2D>> AirBlockCornersForTest() const;

	virtual void OnConstruction(const FTransform& Transform) override;
	virtual void PostRegisterAllComponents() override;
	virtual void Destroyed() override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	virtual void PostEditMove(bool bFinished) override;
	virtual void PostEditUndo() override;
#endif

	// The values a fabric fills in (Custom: none).
	void ApplyFabric(ECSCityFabric Preset);

private:
	// Its facade output (CSCityFacade.h, CityEditGpu C7): one key, whose components it keeps in Facade.
	TSharedPtr<CSCity::FFacadePage> FacadePage;
	TUniquePtr<FCSCityStreetActor_Layout> Layout;
	int32 Writes = 0;
	// CityEditGpu wave 11 U (CSCityFacade.h, "Residency"): its page unloaded, far from every view (nothing drawn, FacadePage let go), and the
	// core ticker that unloads it and writes it again as a view comes near (an editor world's only). Plain members: kept out of undo and copies.
	bool bFacadeUnloaded = false;
	FTSTicker::FDelegateHandle ResidencyTicker;

	// Starts a layout on the GPU (bEdit: an edit of the street's, written whatever it finds); false when there is nothing to lay out
	// along (written as it is there and then, nothing standing).
	bool Relayout(bool bEdit);
	// A layout back (Request: what it was started with).
	void LandLots(const TSharedRef<const FCSCityStreetActor_Request>& Request, CSCity::FStreetLotsResult&& Result);
	// The plots a layout brought back put where they stand, and what stands on each (Overrides first): the buildings, Plots' lines.
	void PutPlots(const FCSCityStreetActor_Request& Request, TArray<CSCity::FStreetPlot>&& Landed);
	// Writes what changed since the last write, the air blocks laid out again first when what they read may have changed.
	void WritePending();
	// The air blocks of the latest run back: over the street with the buildings, then written.
	void LandAirBlocks(TArray<CSCity::FAirLot>&& Air);
	// Writes the plots' buildings and the air blocks; false while a mesh the kits need is still loading (laid out again once it is in).
	// Unloaded, nothing (true).
	bool WriteModules();
	// Its residency, from its ticker: unloaded past the radius and the margin from every view (the box of the ground it keeps), written again
	// within the radius; false once it is gone (the ticker stops).
	bool TickResidency();
};
