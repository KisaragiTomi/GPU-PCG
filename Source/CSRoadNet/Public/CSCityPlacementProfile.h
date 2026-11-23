#pragma once

// Placement regions (the NightCity_Placement_* documents, deleted 2026-11-12): the first batch of 24 Night City source models
// (71 regions) is module-geometry experiment data only and is left as it is; generation uses the plugin's SM_NC_* simple
// modules instead (11-11 ruling), whose 39 DA_PL_NC_* profiles are generated and bound (bCurved for rounded regions; regions
// stretch with the module). A region is placeable only where the assembled buildings leave it open: what stands on it keeps out of
// its own building's other cells and inner corners, and (user ruling 11-13: the overlapped part of buildings is no placeable surface,
// and that belongs to everything that depends on placeable surfaces) out of what the other buildings of the write hold by their own
// massing: a neighbour against a party wall, an air block over the street (CSCityFacade.h, the placeable surfaces' cover). The
// attachments and the pipes keep to it; the links (Docs/NightCity_Buildings_Plan.md, section 6) are to.

#include "CoreMinimal.h"
#include "Engine/AssetUserData.h"
#include "Engine/DataAsset.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "CSCityPlacementProfile.generated.h"

class UStaticMesh;

UENUM(BlueprintType)
enum class ECSCityPlacementState : uint8 { PendingReview, Ready, Disabled };

/** An installation patch in the source mesh's built local space (cm), with its own topology: planar, or curved when
 * bCurved. Each triangle is wound so that cross(P1 - P0, P2 - P0) points out of the building. */
USTRUCT(BlueprintType)
struct CSROADNET_API FCSCityPlacementRegion
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	FGuid RegionId;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	FName Label;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	TArray<FVector> Positions;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	TArray<FIntVector> Triangles;

	/** The plane's normal; for a curved patch its mean outward direction, each triangle's own normal being the one there. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	FVector OutwardNormal = FVector(0, 1, 0);

	/** Tangent to the patch; on a curved patch, project it onto the triangle in use. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	FVector PreferredUp = FVector(0, 0, 1);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	TArray<FName> AllowedCategories;

	/** The triangles need not share a plane (a round corner's outside, a cornice round it): no planarity check; every
	 * triangle faces OutwardNormal's side and none has PreferredUp along its normal. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	bool bCurved = false;
};

/** Shared semantic surface data, independent of render LODs. Ready means reviewed for this source revision,
 * not that every device fits: callers still verify device footprints, geometry, and neighbouring buildings. */
UCLASS(BlueprintType)
class CSROADNET_API UCSCityPlacementProfile : public UDataAsset
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	FGuid ProfileId;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	int32 SchemaVersion = 1;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	int32 DataRevision = 1;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	TSoftObjectPtr<UStaticMesh> SourceMesh;

	/** SHA-256 of the exported built source geometry and material references, not render LOD indices. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	FString SourceGeometryHash;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	ECSCityPlacementState State = ECSCityPlacementState::PendingReview;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement", meta = (MultiLine = "true"))
	FString ReviewNotes;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	TArray<FCSCityPlacementRegion> Regions;

	/** Structural validation. Source-revision checking is the asset builder's responsibility. */
	UFUNCTION(BlueprintCallable, Category = "Placement")
	bool ValidateData(FString& Error) const;
};

/** A persistent default association on a source StaticMesh; the geometry belongs to the profile asset. */
UCLASS()
class CSROADNET_API UCSCityPlacementBinding : public UAssetUserData
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	TObjectPtr<UCSCityPlacementProfile> Profile;
};

UCLASS()
class CSROADNET_API UCSCityPlacementLibrary : public UBlueprintFunctionLibrary
{
	GENERATED_BODY()

public:
	/** Returns the association including PendingReview/Disabled states. Does not imply placement is permitted. */
	UFUNCTION(BlueprintPure, Category = "Placement")
	static UCSCityPlacementProfile* GetDefaultProfile(UStaticMesh* SourceMesh);

	/** Editor-only mutation. Validates ownership and data; saves neither asset. */
	UFUNCTION(BlueprintCallable, Category = "Placement")
	static bool SetDefaultProfile(UStaticMesh* SourceMesh, UCSCityPlacementProfile* Profile, FString& Error);
};
