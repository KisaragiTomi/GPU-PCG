// What the city's ground is made of (CSCityGround.h): its tops at the heights of the user's height map (the field's terraces,
// ACSCityFieldActor; CSCityGround.h), cut at the roads' surfaces, and a vertical face where it steps and where it stands off a road's
// edge: one mesh a tile, one layer, its pieces joined at their vertices (19.11), in TopMaterial and FaceMaterial. On it, placed as GPU instances
// (CSCityGround.h; give their meshes Nanite): stairs where paths cross a step, paving along paths, and what stands in the ground left free between
// the buildings: planters, or cart shops where the field says it is a night market.
// And the ground props of Props (CSCityGroundProps.h), as the field's prop layers ask, written a tile at a time on their own
// (CSCityGroundPropsWrite.h). Props is not in GroundKitHash: another set, or a change in it, rewrites the props and not the ground.
#pragma once

#include "CoreMinimal.h"
#include "CSCityFacadeKit.h"
#include "Engine/DataAsset.h"
#include "CSCityGroundKit.generated.h"

class UCSCityGroundPropSet;
class UMaterialInterface;

UCLASS(BlueprintType)
class CSROADNET_API UCSCityGroundKit : public UDataAsset
{
	GENERATED_BODY()

public:
	/** The ground's tops, textured by the world (a metre a unit). None: the engine's default material. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground")
	TObjectPtr<UMaterialInterface> TopMaterial;

	/** The vertical faces where the ground steps (CSCityGround.h, 19): between the height map's levels, where its ground stands off a
	 *  road's edge (over it or under it), round a stair's well. Textured along the face and up, a metre a unit. None: the default material. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground")
	TObjectPtr<UMaterialInterface> FaceMaterial;

	/** In the ground left free, its long side (+X) along the nearest road, standing on the ground at its box's bottom. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Gaps")
	FCSCityFacadeModule Planter;

	/** Another, drawn half the time. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Gaps")
	FCSCityFacadeModule Planter2;

	/** In a night market: its front (+Y) towards the nearest road, standing on the ground at its box's bottom. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Gaps")
	FCSCityFacadeModule CartShop;

	/** Another, drawn half the time. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Gaps")
	FCSCityFacadeModule CartShop2;

	/** A flight of stairs where a path crosses a step: across X, going down along +Y from its top at the box's top at Y = 0. Stretched
	 *  across to the path's width only: flights follow one another down, StairRise and its depth apart, and the last goes into the lower
	 *  ground; give it a body that reaches well down. Cut into the higher side, in a well walled round, so that it stays within what it
	 *  climbs onto; down into a sunk terrace. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Terraces")
	FCSCityFacadeModule Stair;

	/** How far one flight goes down. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Terraces", meta = (ClampMin = "1", Units = "cm"))
	float StairRise = 75.0f;

	/** The height map's fill from the roads (ACSRoadNetworkActor::FillGroundHeightMap, CSCityGround.h): how far apart its levels are
	 *  by a gentle road. A step between two is a wall, and stairs where a path crosses it; best a whole number of StairRise. The ground drawn
	 *  does not read it: it is the map's. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Height Map Fill", meta = (ClampMin = "10", Units = "cm"))
	float LevelStep = 150.0f;

	/** The fill: how steep a road must be (rise over run; 0.268 is 15 degrees) for its own level step (LevelSpacing) to count by it. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Height Map Fill", meta = (ClampMin = "0", ClampMax = "1"))
	float StepSlope = 0.268f;

	/** The fill: by a steep road, how far apart its levels are along it at the least: they stand that road's grade times this apart in height,
	 *  if that is more than LevelStep, in whole StairRise. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Height Map Fill", meta = (ClampMin = "0", Units = "m"))
	float LevelSpacing = 9.0f;

	/** A path's paving (ACSCityPathActor): stretched along the path and across it, its top at Z = 0, a little over the ground. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Terraces")
	FCSCityFacadeModule Path;

	/** How far from a road the height map's fill paints (a block closed in by roads is filled by anything over half its width), and how far
	 *  from one planters and carts stand. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground", meta = (ClampMin = "0", Units = "m"))
	float Reach = 60.0f;

	/** How far from any building ground must be to count as free: a gap between buildings narrower than twice this has nothing in it. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Gaps", meta = (ClampMin = "0", Units = "m"))
	float BuildingClearance = 3.0f;

	/** How far from a road's edge. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Gaps", meta = (ClampMin = "0", Units = "m"))
	float RoadClearance = 2.0f;

	/** Free ground this steep has nothing on it. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Gaps", meta = (ClampMin = "0", ClampMax = "1"))
	float MaxPropSlope = 0.15f;

	/** How likely each 6 m square of free ground has a planter, where the field says nothing. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Gaps", meta = (ClampMin = "0", ClampMax = "1"))
	float AutoPlanterChance = 0.25f;

	/** Where the field says planters. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Gaps", meta = (ClampMin = "0", ClampMax = "1"))
	float PlanterChance = 0.6f;

	/** Where the field says night market. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Gaps", meta = (ClampMin = "0", ClampMax = "1"))
	float CartChance = 0.8f;

	/** What stands on the ground's free cells as the city field's prop layers ask (CSCityGroundProps.h): the props and their types.
	 *  None: no ground props. Not in GroundKitHash: another set, or a change in it, rewrites the props at the next build, not the ground. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Props")
	TObjectPtr<UCSCityGroundPropSet> Props;

	/** /PCGPlugins/CSRoadNet/Houses/NCSimple/DA_NCSimple_Ground (Scripts/NightCity/MakeNCSimpleModules.py). */
	static UCSCityGroundKit* Default();
};
