// The plots' handles' Blueprint and its place in a level (CityLotEdit, 2026-11-27; CSCityLotEditActor.h). The user: 「检查我的cssw 显示左上方UI的
// 功能。按照那个做一个按钮。content中需要有一个蓝图子类调用这个功能。场景里放这个子类」: as the shallow water's Blueprints (BP_CSSW_Source, BP_CSSW_Capture),
// a Blueprint whose function marked Call In Editor sits in the ViewEdit category, which the ViewEdit panel (ViewEditCategoryViewportOverlay.h)
// floats at the viewport's top left while the actor is selected; the function calls the C++ (ACSCityLotEditActor::ToggleLotHandles).
#pragma once

#include "CoreMinimal.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "CSCityLotEditSetup.generated.h"

class AActor;
class UWorld;

UCLASS(BlueprintType)
class PCGEDITORPROCESS_API UCSCityLotEditSetup : public UBlueprintFunctionLibrary
{
	GENERATED_BODY()

public:
	/** The Blueprint of ACSCityLotEditActor at PackageName (made, or its buttons made again): functions in the ViewEdit category, Call In Editor,
	 *  each calling the actor's own (Buttons: ToggleHandles its ToggleLotHandles, CollectBuildings its CollectBuildingActors). Compiled and saved.
	 *  Returns the generated class's path; empty on failure (logged). */
	UFUNCTION(BlueprintCallable, Category = "City Lots")
	static FString MakeLotEditBlueprint(const FString& PackageName);

	/** One of ClassPath's placed in World at Location, unless World has one already (that one returned); the level marked to be saved. */
	UFUNCTION(BlueprintCallable, Category = "City Lots")
	static AActor* PlaceLotEdit(UWorld* World, const FString& ClassPath, FVector Location);

	// The Blueprint (above) as AssetName in Package, made or its button made again, and compiled; not saved. Null on failure (logged). Tests.
	static UBlueprint* BuildLotEditBlueprint(UPackage* Package, const FString& AssetName);
	// The buttons: each Blueprint function (not the parent's own name, which a Blueprint function may not take) and the actor's function it calls.
	static TArray<TPair<FName, FName>> Buttons();
};
