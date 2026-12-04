// Plots' handles in the editor (CityLotEdit, 2026-11-27; CSCityLotHandles.h has the rules, ACSCityLotHandleActor the handles). Put one in the
// level (its Blueprint, BP_CityLotEdit, has the button that shows them: select it and press Toggle Handles in the ViewEdit panel at the
// viewport's top left, as the shallow water's are: the user's 「检查我的cssw 显示左上方UI的功能。按照那个做一个按钮。content中需要有一个蓝图子类调用这个
// 功能。场景里放这个子类」). While they show, each frame:
//  - the plots near the camera, or near the point the middle of the view looks at on the ground (the field's terraces; none painted: 0), are
//    found on the GPU and read back (CSCityLotHandles.h): CameraReach, FocusReach, MostHandles of them, nearest first;
//  - a handle stands over each one's roof (HandleLift up), from a pool that is kept: handles move from plot to plot, none is made or destroyed
//    while the camera moves unless more are wanted; a selected or dragged one keeps to its plot;
//  - a manual building's handle selected is hot (drawn by a page of its own that follows the handle), cold once let go.
// Editor worlds only; the handles go when they are hidden or the actor goes.
//
// One a level (the user's 11-27: 「这时需要确保场景中只有一个manager actor。不能有多个。如果有多个所有的操作只对第一个有效。并且要有警报」): the first in
// the level (Active) is the one that works; any other shows no handles, does nothing its buttons ask, and says so (the log and a notice in the
// editor): once as soon as it ticks (placed, or its level loaded), and at every button pressed. It takes the buildings placed by hand into the GPU's manual building table (TakeIn): the one a building's own ViewEdit button
// names (ACSCityBuildingActor::JoinGpuTable), or every one in the level (CollectBuildingActors, the user's 「manager actor需要有一个按钮收集场景中
// 所有的ACSCityBuildingActor」), each a manual building of the field (made if the level has none) as it looked, the actors removed; one step of
// undo.
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "CSCityLotEditActor.generated.h"

class ACSCityBuildingActor;
class ACSCityFieldActor;
class ACSCityLotHandleActor;
namespace CSCity
{
class FLotHandleScan;
struct FLotHandleRecord;
}

UCLASS(hidecategories = (Input, Physics, Collision, HLOD, Replication, Cooking, Networking, LOD, Rendering))
class CSROADNET_API ACSCityLotEditActor : public AActor
{
	GENERATED_BODY()

public:
	ACSCityLotEditActor();

	/** Handles over the plots near the camera. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Lots")
	bool bShowHandles = false;

	/** A plot whose roof's middle is this near the camera has a handle. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Lots", meta = (ClampMin = "1", Units = "m"))
	float CameraReach = 150.0f;

	/** So does one whose footprint's middle is this near the point the middle of the view looks at on the ground. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Lots", meta = (ClampMin = "1", Units = "m"))
	float FocusReach = 80.0f;

	/** The handles at most, the nearest first. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Lots", meta = (ClampMin = "1", ClampMax = "1024"))
	int32 MostHandles = 256;

	/** How far over a roof its handle stands. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Lots", meta = (ClampMin = "0", Units = "m"))
	float HandleLift = 3.0f;

	/** The handles shown or hidden. */
	UFUNCTION(BlueprintCallable, Category = "City Lots")
	void ToggleLotHandles();

	UFUNCTION(BlueprintCallable, Category = "City Lots")
	void SetLotHandlesShown(bool bShown);

	/** How many handles stand now. */
	UFUNCTION(BlueprintPure, Category = "City Lots")
	int32 NumLotHandles() const;

	/** Every building placed by hand in the level (ACSCityBuildingActor) taken into the GPU's manual building table, the actors removed. */
	UFUNCTION(BlueprintCallable, Category = "City Lots")
	void CollectBuildingActors();

	// The one of World that works (its first; null: none); bWarn: with more than one, say so.
	static ACSCityLotEditActor* Active(const UWorld* World, bool bWarn = false);
	// A warning: logged, and in an editor a notice.
	static void Warn(const UWorld* World, const FText& Text);
	// Buildings placed by hand taken into the GPU's manual building table (above); how many were.
	int32 TakeIn(const TArray<ACSCityBuildingActor*>& Buildings);

	virtual void Tick(float DeltaSeconds) override;
	virtual bool ShouldTickIfViewportsOnly() const override { return true; }
	virtual void Destroyed() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

	// Tests: a camera and the way it looks in place of the viewport's (unset: the viewport's); the handles (shown or not); a frame's work as Tick
	// does it.
	TOptional<TPair<FVector, FVector>> ViewForTest;
	TArray<ACSCityLotHandleActor*> HandlesForTest() const;
	void TickForTest() { Step(); }
	CSCity::FLotHandleScan* ScanForTest() const { return Scan.Get(); }

private:
	UPROPERTY(Transient, NonTransactional, DuplicateTransient, TextExportTransient)
	TArray<TObjectPtr<ACSCityLotHandleActor>> Handles;

	TSharedPtr<CSCity::FLotHandleScan> Scan;
	// Told already that it is not the one that works.
	bool bToldNotFirst = false;
	// Whether it is the one that works; if not, the warning (once, or every time with bAlways).
	bool CheckFirst(bool bAlways);
	void Step();
	void Apply(const TArray<CSCity::FLotHandleRecord>& Records);
	void UpdateHot();
	void ReleaseHandles();
	bool View(FVector& OutCamera, FVector& OutDirection) const;
	FVector2D FocusOf(const FVector& Camera, const FVector& Direction, const ACSCityFieldActor* Field) const;
	ACSCityLotHandleActor* MakeHandle();
};
