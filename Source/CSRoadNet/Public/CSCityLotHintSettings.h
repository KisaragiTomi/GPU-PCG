// What a road network shows of its batch plots in the editor: an outline box over each plot near the mouse (CSCityLotHints.h).
#pragma once

#include "CoreMinimal.h"
#include "CSCityLotHintSettings.generated.h"

/** How the plot boxes are blended over what is drawn. */
UENUM()
enum class ECSCityLotHintBlend : uint8
{
	/** Added to what is drawn: the order the boxes are drawn in never shows. */
	Additive,
	/** Laid over what is drawn: steadier on bright ground, but where boxes overlap their order may change from frame to frame. */
	Translucent,
};

/** Editor only: near the mouse, in the editor's viewport the mouse is over, an outline box over each of the network's batch plots: the box round
 *  the plot in its own frame (along its front and towards its road; a slanted back's deepest side bounds it), from the lowest ground under its
 *  plinth to its building's top. The boxes come in as the point under the mouse comes within Radius of them and fade where they lie behind what
 *  is drawn. Changing these never rebuilds anything. */
USTRUCT(BlueprintType)
struct CSROADNET_API FCSCityLotHintSettings
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot Hints")
	bool bShow = true;

	/** Only while the network, or an actor under it (a road), is selected. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot Hints", meta = (EditCondition = "bShow"))
	bool bOnlySelected = false;

	/** In the orthographic viewports (top, front, side) too, not only in perspective ones. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot Hints", meta = (EditCondition = "bShow"))
	bool bOrthographic = false;

	/** How far from the point under the mouse (to a plot's footprint) its box shows, fading in from Radius to half of it. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot Hints", meta = (ClampMin = "1", Units = "m", EditCondition = "bShow"))
	float Radius = 30.0f;

	/** How far behind what is drawn (a building, the ground) a box's surface fades out. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot Hints", meta = (ClampMin = "0.01", Units = "m", EditCondition = "bShow"))
	float Fade = 5.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot Hints", meta = (HideAlphaChannel, EditCondition = "bShow"))
	FLinearColor Color = FLinearColor(0.2f, 0.8f, 1.0f);

	/** How strongly a box's faces show. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot Hints", meta = (ClampMin = "0", ClampMax = "1", EditCondition = "bShow"))
	float FaceOpacity = 0.05f;

	/** How strongly a box's edges show. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot Hints", meta = (ClampMin = "0", ClampMax = "1", EditCondition = "bShow"))
	float EdgeOpacity = 0.8f;

	/** How wide a box's edges are drawn, in pixels whatever the distance. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot Hints", meta = (ClampMin = "0", ClampMax = "16", EditCondition = "bShow"))
	float EdgeWidth = 1.5f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plot Hints", meta = (EditCondition = "bShow"))
	ECSCityLotHintBlend Blend = ECSCityLotHintBlend::Additive;
};
