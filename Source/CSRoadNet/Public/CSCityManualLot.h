// A building the city keeps by hand (CityLotEdit, 2026-11-27): one entry of the field's manual plot table (ACSCityFieldActor::ManualLots, its
// copy on the CPU; the table itself is the GPU's, CSCityManualLots.h). A batch plot whose handle is dragged comes into it with the look its road
// network gave it; a building placed by hand (ACSCityBuildingActor) is taken into it. Its plot is a reserved plot of a building placed by hand
// (CSCityLotsGpu.h's ELotsReserved::Building): it only cuts the batch plots under it, is in no base, and taken away gives the base back. The
// user's rulings of 11-27: 「自动楼一直按底图生成不会变，它只会避让自动楼。移动了自动楼它会进入手动楼data。自动楼生成的时候发现这里有占位自然就
// 避让了」 (the batch layer is the base less what stands on it) and 「道路与手动楼交汇后，让它们穿插，可以让问题暴露出来」 (a road never cuts or
// pushes it). And how a picked-up batch plot goes: 「拖走自动楼后相当于自动楼 dirty 它将在下一帧更新，而这一帧将组件移动到手动楼data。下一帧自动楼由于dirty
// 更新后，发现这里已经有手动楼。所以当前处不生成任何东西完成闭环」 (picked up, the manual building stands where the plot was, so the batch
// layer derived there the frame after puts nothing there: never two) and 「拖走了之后底稿没变，它就应该长出来」 (dragged away, the base
// unchanged, the batch plot grows back there once that ground is derived again: the drag's end tells the box it left).
#pragma once

#include "CoreMinimal.h"
#include "CSCityFacadeKit.h"
#include "CSCityManualLot.generated.h"

/** Where a manual building came from. */
UENUM()
enum class ECSCityManualLotOrigin : uint8
{
	/** A batch plot whose handle was dragged: it keeps the look its road network gave it. */
	Moved,
	/** A building placed by hand (an ACSCityBuildingActor taken in). */
	Placed,
};

/** One manual building: its plot, its building's box and how it is put together. World cm. */
USTRUCT(BlueprintType)
struct CSROADNET_API FCSCityManualLot
{
	GENERATED_BODY()

	/** The field's own number for it: never 0, never given twice. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Manual Building")
	int64 Id = 0;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Manual Building")
	ECSCityManualLotOrigin Origin = ECSCityManualLotOrigin::Moved;

	/** What its massing, windows and walls are drawn from (a moved batch plot's: its plot id's, so it looks as it did). */
	UPROPERTY(VisibleAnywhere, Category = "Manual Building")
	uint32 Seed = 0;

	/** The plot it keeps, counter-clockwise, eight corners at most: the batch plots under it, grown by Setback, are cut. */
	UPROPERTY(VisibleAnywhere, Category = "Manual Building")
	TArray<FVector2D> Corners;

	/** How far round Corners it keeps batch plots off (cm). */
	UPROPERTY(VisibleAnywhere, Category = "Manual Building")
	double Setback = 0.0;

	/** A building placed by hand widened to its kit's least size (CityEditGpu wave 12 W2): its outline as drawn, about Centre (so that it moves
	 *  with it), which the paths are kept off in its box's stead (the user's 2026-12-11: a path its widening reaches does not stop it; a
	 *  terrace's side still does). None: its box. */
	UPROPERTY()
	TArray<FVector2D> Drawn;

	/** Its building's box, as a batch plot's (CSCityLayout.h's LotBlock): its base's height, its height, the middle of the Width by Depth
	 *  rectangle on its front, which way its front faces. */
	UPROPERTY(VisibleAnywhere, Category = "Manual Building")
	double Base = 0.0;

	UPROPERTY(VisibleAnywhere, Category = "Manual Building")
	double Height = 0.0;

	UPROPERTY(VisibleAnywhere, Category = "Manual Building")
	FVector2D Centre = FVector2D::ZeroVector;

	UPROPERTY(VisibleAnywhere, Category = "Manual Building")
	FVector2D Front = FVector2D(1.0, 0.0);

	UPROPERTY(VisibleAnywhere, Category = "Manual Building")
	double Width = 0.0;

	UPROPERTY(VisibleAnywhere, Category = "Manual Building")
	double Depth = 0.0;

	/** The ground under its base as a batch plot was seated (FLot's Drop, DropX, DropY), and the room in front of it to its road. */
	UPROPERTY()
	double Drop = 0.0;

	UPROPERTY()
	double DropX = 0.0;

	UPROPERTY()
	double DropY = 0.0;

	UPROPERTY()
	double FrontRoom = 0.0;

	/** What it is put together from (null: UCSCityFacadeKit::Default), and the style kits its walls vote among (a moved batch plot's: its
	 *  network's StyleKits; none: its kit alone). */
	UPROPERTY(VisibleAnywhere, Category = "Manual Building")
	TObjectPtr<UCSCityFacadeKit> Kit;

	UPROPERTY(VisibleAnywhere, Category = "Manual Building")
	TArray<TObjectPtr<UCSCityFacadeKit>> StyleKits;

	UPROPERTY(VisibleAnywhere, Category = "Manual Building")
	ECSCityMassShape Shape = ECSCityMassShape::Auto;

	UPROPERTY(VisibleAnywhere, Category = "Manual Building")
	ECSCityMassStack Stack = ECSCityMassStack::Auto;

	UPROPERTY(VisibleAnywhere, Category = "Manual Building")
	ECSCityMassOverhang Overhang = ECSCityMassOverhang::Auto;

	UPROPERTY(VisibleAnywhere, Category = "Manual Building")
	ECSCityCornerStyle CornerStyle = ECSCityCornerStyle::Auto;

	UPROPERTY()
	bool bLockMassing = false;

	/** Where along its front its door is, 0..1 from the front's -X corner (negative: none). */
	UPROPERTY()
	double DoorAt = 0.5;

	/** A garage (a building placed by hand's, CSCityGarage.h): the road network joins its door to a road. GarageLocation is world, and moves with
	 *  the building. */
	UPROPERTY(VisibleAnywhere, Category = "Manual Building|Garage")
	bool bHasGarage = false;

	UPROPERTY(VisibleAnywhere, Category = "Manual Building|Garage")
	FVector GarageLocation = FVector::ZeroVector;

	UPROPERTY(VisibleAnywhere, Category = "Manual Building|Garage")
	FString GarageRoad = TEXT("Alley");

	/** m. */
	UPROPERTY(VisibleAnywhere, Category = "Manual Building|Garage")
	float GarageReach = 50.0f;

	/** The garage's driveway's id (a building placed by hand's: as it had as an actor, so the driveway stays the road it was) and the road network
	 *  that joins it (the actor's network when it was taken in). */
	UPROPERTY()
	uint64 GarageId = 0;

	UPROPERTY(VisibleAnywhere, Category = "Manual Building|Garage")
	TSoftObjectPtr<class ACSRoadNetworkActor> GarageNetwork;

	/** The garage's door (world cm, on its plot's side nearest GarageLocation, at its base) and the level way out of it; false without a garage or
	 *  a plot (as ACSCityBuildingActor::GarageDoor). */
	bool GarageDoor(FVector& OutDoor, FVector& OutFacing) const;

	/** The box round its plot grown by its setback (world cm). */
	FBox2D ReservedBox() const;
	/** Moved by Delta, all of it (what a handle's drag does to it). */
	void Translate(const FVector& Delta);
};

/** What the plots' handles' panel sets of a manual building (ACSCityLotHandleActor's ViewEdit; the user's 11-30: 「先暂时做8个最重要的参数」): its kit
 *  and style kits, its height, its plot's setback, its massing and its corners. Height and Setback in cm, as the building's. */
struct CSROADNET_API FCSCityManualLotLook
{
	TObjectPtr<UCSCityFacadeKit> Kit;
	TArray<TObjectPtr<UCSCityFacadeKit>> StyleKits;
	double Height = 0.0;
	double Setback = 0.0;
	ECSCityMassShape Shape = ECSCityMassShape::Auto;
	ECSCityMassStack Stack = ECSCityMassStack::Auto;
	ECSCityMassOverhang Overhang = ECSCityMassOverhang::Auto;
	ECSCityCornerStyle CornerStyle = ECSCityCornerStyle::Auto;

	static FCSCityManualLotLook Of(const FCSCityManualLot& Lot);
	/** Into Lot, its massing locked as a building placed by hand's is: when its stacking is set (not Auto). */
	void ApplyTo(FCSCityManualLot& Lot) const;
	bool operator==(const FCSCityManualLotLook& Other) const;
};
