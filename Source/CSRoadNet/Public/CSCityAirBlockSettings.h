// What a road network or a street puts over its street: air blocks, boxes with nothing on the ground (CSCityAirLots.h).
#pragma once

#include "CoreMinimal.h"
#include "CSCityAirBlockSettings.generated.h"

/** Boxes over the street: from a little behind the building line out towards the road's middle, from a storey or two up, an object
 *  of their own with no building holding them (they float where nothing stands behind). Each side's air stops half CentreGap short
 *  of the road's middle, so the two sides never meet. Each block votes for its building style as a building does. */
USTRUCT(BlueprintType)
struct CSROADNET_API FCSCityAirBlockSettings
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks")
	bool bEnabled = false;

	/** How many of the slots along each side get a block. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (ClampMin = "0", ClampMax = "1", EditCondition = "bEnabled"))
	float Chance = 0.4f;

	/** A slot along the road, a block in it at most. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (ClampMin = "3", Units = "m", EditCondition = "bEnabled"))
	float Frontage = 15.0f;

	/** Kept between neighbouring blocks along a side. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (ClampMin = "0", Units = "m", EditCondition = "bEnabled"))
	float Gap = 3.0f;

	/** Kept clear over the road's middle; each side stops half of it short. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (ClampMin = "0", Units = "m", EditCondition = "bEnabled"))
	float CentreGap = 1.0f;

	/** How far a block's back reaches behind the building line, into whatever stands there. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (ClampMin = "0", Units = "m", EditCondition = "bEnabled"))
	float Embed = 0.5f;

	/** How far from a cross road's edge a block keeps (no blocks over junctions). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (ClampMin = "0", Units = "m", EditCondition = "bEnabled"))
	float JunctionMargin = 1.0f;

	/** The bay its sizes are counted in (the kit's bays stretch to fit). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (ClampMin = "0.5", Units = "m", EditCondition = "bEnabled"))
	float BayWidth = 3.0f;

	/** Bays along the road: two at least, and as many as the kit's least building takes (no wall under two bays besides what its
	 *  corners take); a slot is made long enough for them and the Gap. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (ClampMin = "2", EditCondition = "bEnabled"))
	int32 MinBays = 2;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (ClampMin = "2", EditCondition = "bEnabled"))
	int32 MaxBays = 4;

	/** Bays out from the building line, no further than the side's air allows (Night City reaches 1-5 m past the curb): two at least,
	 *  and as many as the kit's least building takes; a side whose air does not reach that far has none. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (ClampMin = "2", EditCondition = "bEnabled"))
	int32 MinDepthBays = 2;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (ClampMin = "2", EditCondition = "bEnabled"))
	int32 MaxDepthBays = 3;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (ClampMin = "1", EditCondition = "bEnabled"))
	int32 MinStoreys = 1;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (ClampMin = "1", EditCondition = "bEnabled"))
	int32 MaxStoreys = 3;

	/** The kit's storey a block starts at: 1 is the first over the ground storey (Night City's start a median 5.3 m up). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (ClampMin = "1", ClampMax = "7", EditCondition = "bEnabled"))
	int32 MinFirstStorey = 1;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (ClampMin = "1", ClampMax = "7", EditCondition = "bEnabled"))
	int32 MaxFirstStorey = 2;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Air Blocks", meta = (EditCondition = "bEnabled"))
	int32 Seed = 1;
};
