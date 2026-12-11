// A building placed by hand in the city layout: a facade kit's modules round the smallest box about its outline's convex
// hull, put together on the GPU as the batch buildings are (CSCityFacade.h), its door on the side its garage is on; it
// makes no mesh of its own. Its footprint grown by Setback is the plot it reserves: alleys laid out afterwards
// (ACSCityAlleyRegion) keep out of it, and a road network's batch buildings leave it free. A garage on it the network
// joins to the nearest main road (or, none in reach, the nearest small road leading to one) with a driveway it derives on
// every build (CSCityGarage).
#pragma once

#include "CoreMinimal.h"
#include "Components/SplineComponent.h"
#include "Containers/Ticker.h"
#include "GameFramework/Actor.h"
#include "CSCityFacadeKit.h"
#include "CSCityBuildingActor.generated.h"

class UCSCityFacadeKit;
class UCSGpuInstancedMeshComponent;
struct FCSCityManualLot;
namespace CSCity
{
class FFacadePage;
class FGpuDirtyTable;
}

/** The outline of an ACSCityBuildingActor: a closed loop; only its points' x and y count. */
UCLASS(ClassGroup = (CS2Road))
class CSROADNET_API UCSCityOutlineComponent : public USplineComponent
{
	GENERATED_BODY()

public:
	UCSCityOutlineComponent(const FObjectInitializer& ObjectInitializer);

	// Every change of the curve, from the editor's spline tools (each step of a drag) or from code.
	virtual void UpdateSpline() override;
};

UCLASS()
class CSROADNET_API ACSCityBuildingActor : public AActor
{
	GENERATED_BODY()

public:
	ACSCityBuildingActor();

	/** The footprint is the convex hull of these points. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "City Building")
	TObjectPtr<UCSCityOutlineComponent> Outline;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Building", meta = (ClampMin = "1", Units = "m"))
	float Height = 15.0f;

	/** How far around the footprint its plot reaches: alleys and batch buildings stay out of it. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Building", meta = (ClampMin = "0", Units = "m"))
	float Setback = 4.0f;

	/** What it is put together from, as ACSRoadNetworkActor::BuildingKit (Height rounded to its storeys). Empty:
	 *  UCSCityFacadeKit::Default. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Building")
	TObjectPtr<UCSCityFacadeKit> Kit;

	/** Its footprint on the kit's bay grid. Auto: drawn from the kit's shape weights and the building's name. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Building")
	ECSCityMassShape MassShape = ECSCityMassShape::Auto;

	/** How its upper storeys sit on the lower ones. Auto: drawn from the kit's chances and the building's name. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Building")
	ECSCityMassStack MassStack = ECSCityMassStack::Auto;

	/** With an overhang: which sides of the upper storeys stand out past the base (the outline is theirs). Auto: drawn from
	 *  the building's name. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Building")
	ECSCityMassOverhang MassOverhang = ECSCityMassOverhang::Auto;

	/** Its outer corners. Auto: as the city's field has them (ACSCityFieldActor), else the kit's own. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Building")
	ECSCityCornerStyle CornerStyle = ECSCityCornerStyle::Auto;

	/** A garage: the road network joins it to the nearest main road in front of it (within GarageReach) with a driveway of
	 *  GarageRoad, which batch buildings keep clear of but do not line. With no main road there, to the nearest small road
	 *  in front of it, which counts as joined when it leads on to a main road. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Building|Garage")
	bool bHasGarage = false;

	/** Where the garage is, relative to the building (the diamond in the viewport while it is selected): its door is the
	 *  nearest point of the footprint's sides, facing out. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Building|Garage", meta = (MakeEditWidget, EditCondition = "bHasGarage"))
	FVector GarageLocation = FVector(0.0, -700.0, 0.0);

	/** The driveway's road. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Building|Garage", meta = (GetOptions = "GetRoadPrefabOptions", EditCondition = "bHasGarage"))
	FString GarageRoad = TEXT("Alley");

	/** How far from the door a road may be for the garage to join it: a driveway no longer than that. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Building|Garage", meta = (ClampMin = "1", Units = "m", EditCondition = "bHasGarage"))
	float GarageReach = 50.0f;

	/** What the road network made of the garage when it last built: the road it joins (a small road: and the main road it
	 *  leads to), or why it joins none. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "City Building|Garage")
	FString GarageStatus;

	/** The kit's modules, a component per slot (null where the kit has none), made when it builds. Kept out of undo and copies
	 *  (CityEditGpu C7): a copy or a load writes its own. */
	UPROPERTY(VisibleAnywhere, Transient, DuplicateTransient, NonTransactional, TextExportTransient, Category = "City Building")
	TArray<TObjectPtr<UCSGpuInstancedMeshComponent>> Facade;

	/** Why it is not built, when it is not: over a path or across a terrace's side, which no building on the ground stands on
	 *  (CSCitySiteGpu.h; widened to its kit's least size, the paths are kept off its outline as drawn, and its widened box off a terrace's
	 *  side). Empty when it is. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "City Building")
	FString Status;

	// World space (cm), counter-clockwise from above: the convex hull of its outline's points; where the smallest box round that is narrower
	// or shallower than a building of its kit may be (two bays and what its corners take: FacadeLeastSize, CityEditGpu wave 12 W2), that box
	// widened about its middle, which its building fills.
	TArray<FVector2D> Footprint() const;
	// The footprint grown by Setback.
	TArray<FVector2D> Reservation() const;
	// The garage door (world space, on the footprint's side at the building's base) and the level way out of it; false
	// without a garage or a footprint.
	bool GarageDoor(FVector& OutDoor, FVector& OutFacing) const;

	// Writes its modules again once a GPU scan of where it stands is back (CSCityBuildingPrint.h: whether it can be built there; drawn a few
	// frames later, no wait for the render thread or the GPU), and tells the road network its plot may have moved.
	void Rebuild();
	// The field, a path or a terrace changed over a world box (ACSCityFieldActor::GroundChanged): where the box reaches it, a GPU scan of what
	// its write reads (the field's cells over it, the paths and the terraces under it), and written again (or let go) once the scan finds that
	// changed (CSCityBuildingPrint.h).
	void FieldChanged(const FBox2D& Box);
	// Tests: how many times its modules were written since it was made.
	int32 WritesForTest() const { return Writes; }
	// Tests: whether its modules are unloaded, far from every view (CityEditGpu wave 11 U; CSCityFacade.h, "Residency").
	bool IsFacadeUnloadedForTest() const { return bFacadeUnloaded; }

	/** Into the GPU's manual building table (CityLotEdit; the user's 11-27: 「从面板拖进关卡的建筑，通过一个按钮加入gpu体系。同样在左上角UI中显示
	 *  按钮」): through the level's plots' handles actor (ACSCityLotEditActor, its first: one a level), which takes it in as a manual building of the
	 *  field and removes this actor. One step of undo. Nothing turns it back into an actor (the user: 「暂时不考虑加入gpu buffer后怎么变回来」). */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "ViewEdit")
	void JoinGpuTable();

	// What it comes to as a manual building (CSCityManualLot.h): its footprint and reserve, its building's box and door as its write makes them,
	// its seed (its actor name's, so it looks as it did), its kit, massing and garage (the driveway keeps its id and its network). False: no
	// footprint.
	bool MakeManualLot(FCSCityManualLot& Out) const;

	UFUNCTION()
	TArray<FString> GetRoadPrefabOptions() const;

	virtual void OnConstruction(const FTransform& Transform) override;
	virtual void PostRegisterAllComponents() override;
	virtual void Destroyed() override;
#if WITH_EDITOR
	virtual void PostEditMove(bool bFinished) override;
	virtual void PostEditUndo() override;
#endif

private:
	// Its facade output (CSCityFacade.h, CityEditGpu C7): one key, whose components it keeps in Facade.
	TSharedPtr<CSCity::FFacadePage> FacadePage;
	// What its writes read, on the GPU (CSCityBuildingPrint.h): the field's cells, whether it can be built where it stands.
	TSharedPtr<CSCity::FGpuDirtyTable> PrintTable;
	// Its edits so far (Rebuild): a scan that lands after a later edit is let go, the later edit's scan writes.
	uint32 Edits = 0;
	// Its scans so far, and where it stands as the latest of them to say so found it (CSCity::ELotSite; the ground before the first). A scan
	// says only when it finds a change (CSCityBuildingPrint.h): one that finds none read what the one before it read, so the site stands.
	uint32 Scans = 0;
	uint32 SiteScan = 0;
	uint8 Site = 0;
	int32 Writes = 0;
	// CityEditGpu wave 11 U (CSCityFacade.h, "Residency"): its page unloaded, far from every view (nothing drawn, FacadePage let go), and the
	// core ticker that unloads it and writes it again as a view comes near (an editor world's only). Plain members: kept out of undo and copies.
	bool bFacadeUnloaded = false;
	FTSTicker::FDelegateHandle ResidencyTicker;

	void NotifyNetwork() const;
	// A GPU scan of what its write reads: bEdit for an edit of its own (written once back, whatever it found), else written if that changed.
	void StartPrintScan(bool bEdit);
	// Writes its modules where it stands (or, not built there, lets them go); unloaded, nothing.
	void WriteModules();
	// Its residency, from its ticker: unloaded past the radius and the margin from every view, written again within the radius; false once it
	// is gone (the ticker stops).
	bool TickResidency();
};
