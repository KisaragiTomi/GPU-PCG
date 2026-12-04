// A plot's handle (CityLotEdit, 2026-11-27; CSCityLotHandles.h has the rules, ACSCityLotEditActor makes and places them): a marker over a plot's
// roof that the editor's own gizmo drags (no edit mode or hit proxy of its own, as the Tiny Glade house's handles: selecting, framing and undo
// come with the editor). It only moves (the user: 「手柄当前只能平移」): a turn or a scale is put back.
//  - A batch plot's: dragged, it becomes a manual building of the field at once (ACSCityFieldActor::AddManualLot, its look its network's;
//    ACSRoadNetworkActor::ManualLotOf), drawn by a page following the handle; the field made if the level has none (the user: 「自动建一个」).
//    Picked up, it stands over its plot, so the batch layer derived there the frame after puts nothing there; dragged away, the base being
//    unchanged, the batch plot grows back there when the drag's end has the ground it left derived again (CSCityManualLot.h has the user's words).
//  - A manual building's: each step of a drag goes to the GPU (MoveManualLot), the drag's end is the edit's end (EndManualEdit: read back,
//    then the road networks told, then written where it went). Selected, it is hot (drawn by a page following the handle); let go, cold.
//  - Where it stands is the scan's (the GPU's) but while it is dragged; one the field undid elsewhere is cooled, moved and heated again, as a hot
//    page follows the handle. A hot one whose roof only rose or fell (its height set in the panel) stays where it is until it is let go: moving
//    it would move its building with it.
//  - Never saved, copied or undone itself (Transient, RF_Transient): the field's table is what an undo puts back. It cannot be deleted.
//  - The panel (the user's 11-30: 「我的项目中已经有在左上角出现UI窗口的逻辑。能不能将参数绑定到上面」「先暂时做8个最重要的参数」): its ViewEdit
//    category, which the viewport's top left shows while it is selected (PCGEditorProcess's ViewEdit overlay), is its building's look
//    (FCSCityManualLotLook): kit, style kits, height, setback, massing (shape, stack, overhang) and corners. Read while it is selected (a manual
//    building's from the field's copy every frame, so an undo shows; a batch plot's from its network once). Set there, it goes to the table at
//    once (ACSCityFieldActor::SetManualLook); a batch plot's first comes into the table where it stands, of that look, as a drag's first step
//    makes it (one step of undo with the change). Its manual building undone away, a handle that was a batch plot's is that plot's again.
//    Not in the panel yet: the garage, its width, depth and footprint, which way it faces.
#pragma once

#include "CoreMinimal.h"
#include "CSCityFacadeKit.h"
#include "GameFramework/Actor.h"
#include "CSCityLotHandleActor.generated.h"

class ACSCityFieldActor;
class ACSCityLotEditActor;
class ACSRoadNetworkActor;
class UStaticMeshComponent;
struct FCSCityManualLotLook;

UCLASS(Transient, NotBlueprintable, NotPlaceable, hidecategories = (Input, Physics, Collision, HLOD, Replication, Cooking, Networking, LOD, Rendering, Actor))
class CSROADNET_API ACSCityLotHandleActor : public AActor
{
	GENERATED_BODY()

public:
	ACSCityLotHandleActor();

	UPROPERTY(VisibleAnywhere, Category = "City Lot")
	TObjectPtr<UStaticMeshComponent> Marker;

	/** A manual building of the field (its id), or a road network's batch plot. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "City Lot")
	bool bManual = false;

	UPROPERTY(VisibleAnywhere, Transient, Category = "City Lot")
	int64 ManualId = 0;

	/** Which building the panel is of, and what a change there does. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "ViewEdit")
	FString Status;

	/** What it is put together from, as a building placed by hand's (empty: UCSCityFacadeKit::Default). */
	UPROPERTY(EditAnywhere, Transient, Category = "ViewEdit")
	TObjectPtr<UCSCityFacadeKit> Kit;

	/** The kits the city field's building styles name, as a road network's StyleKits: the style most cells along its walls have picks one (a
	 *  null entry, or none painted: Kit). */
	UPROPERTY(EditAnywhere, Transient, Category = "ViewEdit")
	TArray<TObjectPtr<UCSCityFacadeKit>> StyleKits;

	/** Rounded to the kit's storeys. */
	UPROPERTY(EditAnywhere, Transient, Category = "ViewEdit", meta = (ClampMin = "1", Units = "m"))
	float Height = 15.0f;

	/** How far round its plot the batch plots keep off. */
	UPROPERTY(EditAnywhere, Transient, Category = "ViewEdit", meta = (ClampMin = "0", Units = "m"))
	float Setback = 0.0f;

	/** Its footprint on the kit's bay grid (Auto: drawn from the kit's weights and its seed). */
	UPROPERTY(EditAnywhere, Transient, Category = "ViewEdit")
	ECSCityMassShape MassShape = ECSCityMassShape::Auto;

	/** How its upper storeys sit on the lower ones (set: the field leaves it as it is). */
	UPROPERTY(EditAnywhere, Transient, Category = "ViewEdit")
	ECSCityMassStack MassStack = ECSCityMassStack::Auto;

	/** With an overhang: which sides of the upper storeys stand out past the base. */
	UPROPERTY(EditAnywhere, Transient, Category = "ViewEdit")
	ECSCityMassOverhang MassOverhang = ECSCityMassOverhang::Auto;

	/** Its outer corners (Auto: as the city's field has them, else the kit's own). */
	UPROPERTY(EditAnywhere, Transient, Category = "ViewEdit")
	ECSCityCornerStyle CornerStyle = ECSCityCornerStyle::Auto;

	// A batch plot's: its network and id.
	TWeakObjectPtr<ACSRoadNetworkActor> Network;
	uint64 LotId = 0;

	// Placed by the scan (not while it is dragged): the drag's bookkeeping starts there.
	void PlaceAt(const FVector& Location);
	bool IsDragged() const { return bDragging; }
	bool IsHot() const { return bHot; }
	// Hot while selected (a manual building's), cold once let go.
	void SetHot(bool bInHot);
	// Its key as the scan's records say it: the field (Field) or the network, and the id.
	AActor* KeyOwner(AActor* Field) const;
	uint64 KeyId() const { return bManual ? uint64(ManualId) : LotId; }
	// Over another plot (the pool hands it on), or none: cold, what it was of forgotten, its panel read again when it is next selected.
	void Assign(bool bInManual, int64 InManualId, ACSRoadNetworkActor* InNetwork, uint64 InLotId);

	// Each frame (ACSCityLotEditActor): while it is selected, the panel's values (above) as its building has them now (ReadLook); let go, a batch
	// plot's read again when it is next selected.
	void RefreshPanel(ACSCityFieldActor* Field);
	// A manual building's from Field's copy (nothing waited for), a batch plot's from its network (once until it is let go or assigned again).
	void ReadLook(ACSCityFieldActor* Field);
	// Its building's look as it is now (false: none stands).
	bool LookNow(FCSCityManualLotLook& Out) const;
	// That look set on its building (a batch plot's first into the table where it stands); the panel read again after. False: nothing to set
	// it on.
	bool SetLook(const FCSCityManualLotLook& InLook, bool bFinished);

#if WITH_EDITOR
	virtual void PostEditMove(bool bFinished) override;
	virtual void PostEditChangeProperty(FPropertyChangedEvent& Event) override;
	virtual bool CanDeleteSelectedActor(FText& OutReason) const override;
#endif

private:
	// Where the drag was last taken from; a drag on.
	FVector LastConsumed = FVector::ZeroVector;
	bool bDragging = false;
	bool bHot = false;
	// A batch plot's panel read since it was assigned.
	bool bLookRead = false;
	// The batch plot a manual building it holds came from (by its drag or its panel): its handle again if that building is undone away.
	TWeakObjectPtr<ACSRoadNetworkActor> FormerNetwork;
	uint64 FormerLotId = 0;
	// A batch plot's handle's first step: into the field's table, moved by Step, of InLook if given; false: no plot of its id stands.
	bool Convert(const FVector& Step, const FCSCityManualLotLook* InLook = nullptr);
	void ShowLook(const FCSCityManualLotLook& InLook);
};
