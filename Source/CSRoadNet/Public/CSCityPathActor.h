// A path (CSCityGround.h): a footway drawn as a spline, not a road of the network. It cuts nothing and needs no heights of
// its own: the ground every road network in the level makes (bBuildGround) paves along it at whatever height the ground is, and
// where it crosses a terrace's side, or a road's edge a terrace stands over, puts flights of stairs down from the higher side.
// Without a path a terrace's side is a wall all along.
#pragma once

#include "CoreMinimal.h"
#include "Components/SplineComponent.h"
#include "GameFramework/Actor.h"
#include "CSCityPathActor.generated.h"

/** A path's spline: every change of it tells the ground. Only its points' x and y count. */
UCLASS(ClassGroup = (CS2Road))
class CSROADNET_API UCSCityPathSplineComponent : public USplineComponent
{
	GENERATED_BODY()

public:
	UCSCityPathSplineComponent(const FObjectInitializer& ObjectInitializer);

	virtual void UpdateSpline() override;
};

UCLASS()
class CSROADNET_API ACSCityPathActor : public AActor
{
	GENERATED_BODY()

public:
	ACSCityPathActor();

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "City Path")
	TObjectPtr<UCSCityPathSplineComponent> Path;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "City Path", meta = (ClampMin = "0.5", Units = "m"))
	float Width = 3.0f;

	// The path as straight pieces about 2 m long, world cm.
	TArray<TPair<FVector2D, FVector2D>> Pieces() const;
	FBox2D Bounds() const;

	// The ground over where it was and where it is now is written again, and the buildings there laid out again (none stands on a path).
	void Changed();

	virtual void PostRegisterAllComponents() override;
	virtual void Destroyed() override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	virtual void PostEditMove(bool bFinished) override;
	virtual void PostEditUndo() override;
#endif

private:
	// Where it was when it last told the networks.
	FBox2D LastBounds = FBox2D(ForceInit);
};
