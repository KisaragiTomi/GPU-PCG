#pragma once

// ---------------------------------------------------------------------------------------------------------------------
// Attachments (the NightCity_* attachment, placement and simple-prop documents, folded in here and deleted on 2026-11-12):
//  - Two kinds of data: a building surface's placement regions (UCSCityPlacementProfile on the source mesh, CSCityPlacementProfile.h)
//    answer "where may something be mounted"; an attachment's UCSCityAttachmentProfile answers "which interfaces does this
//    device have, where, facing where" (SurfaceMount / Plug / Socket / Peer anchors, each with a contact patch). Neither writes
//    back into the source mesh.
//  - Props: 37 vertex-coloured simple meshes in /PCGPlugins/CSRoadNet/Props (RGB colour; A = matte / metal / emissive, one
//    material, no UVs, no textures; Scripts/NightCity/MakeNCSimpleProps.py, level L_NCProps), picked by how often Night City
//    places them. Their profiles DA_Attachment_NCProp_* (Scripts/NightCity/MakeNCSimpleAttachmentAssets.py): 47 anchors, 356
//    contact triangles, 36 Ready, the food cart PendingReview. Air conditioners mount a bracket first, then the unit.
//  - On facades (11-12): each part's preferred height band lives in its own DA_Attachment_NCProp_* (signs low, air conditioners
//    anywhere); the kit's Attachments list gives density x weight = attempts per m2. While the GPU writes a building, an
//    attempt is kept only if its whole footprint lands on an allowed region of the simple module's placement profile, and
//    attempts are made mutually exclusive by their boxes in 8 rounds (CSCityFacade). Seven DA_NCSimple_* kits carry 3 air
//    conditioners and 5 signs; review level L_NCFacadeAttachments.
//  - Limits: exclusion and "not into another building" only within one write (a network's building tile, a street actor, a
//    building actor). There every other building holds its own massing, whichever style kit draws it, and the kits'
//    attachments keep out of each other too: the overlapped part of buildings is no placeable surface (user, 11-13), and
//    CSCityFacade.usf's FACADE_STYLES_APART is 0 (user, 11-23; 1 would bring back whole boxes between kits). Only wall bays
//    and outer corners grow parts (no columns, parapets, roof units); rounded walls with windows have no room; no
//    classification of walls hidden by a neighbour; no stable identity of GPU results.
// ---------------------------------------------------------------------------------------------------------------------

#include "CoreMinimal.h"
#include "Engine/DataAsset.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "CSCityAttachmentProfile.generated.h"

class UStaticMesh;

UENUM(BlueprintType)
enum class ECSCityAttachmentState : uint8 { PendingReview, Ready, Disabled };

UENUM(BlueprintType)
enum class ECSCityAttachmentAnchorRole : uint8
{
	/** Attaches to a verified building surface. Never mates with another object's anchor. */
	SurfaceMount,
	Plug,
	Socket,
	/** A symmetric interface, e.g. the endpoints of a cable. */
	Peer
};

/** A reusable connection frame, independent of render triangles and scene instance indices. */
USTRUCT(BlueprintType)
struct CSROADNET_API FCSCityAttachmentAnchor
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment")
	FGuid AnchorId;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment")
	FName Label;

	/** Built source mesh local space, cm. Unit scale; +X faces the mate, +Z is the preferred up. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment")
	FTransform LocalFrame = FTransform::Identity;

	/** Optional contact surface in the anchor's YZ plane (cm): FVector2D(X,Y) means local (0,X,Y).
	 * Disconnected patches are allowed. This is required support, not the object's collision/clearance footprint. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment|Contact")
	TArray<FVector2D> ContactVertices;

	/** Own topology, counter-clockwise in YZ so cross(P1-P0,P2-P0) faces local +X, toward the mate.
	 * Empty arrays keep legacy point anchors valid; a surface placement solver must require contact data. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment|Contact")
	TArray<FIntVector> ContactTriangles;

	/** Exact interface family, e.g. AirConditioner.D_F. Does not imply collision clearance. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment")
	FName InterfaceType;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment")
	ECSCityAttachmentAnchorRole Role = ECSCityAttachmentAnchorRole::SurfaceMount;

	/** Capacity per (instance, anchor), enforced by the future scene connection graph. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment", meta = (ClampMin = "1"))
	int32 MaxConnections = 1;
};

class UCSCityAttachmentProfile;

/** How a piece goes on the walls of the buildings a facade kit puts together (UCSCityFacadeKit::Attachments): what the wall
 * must allow, at what height the piece is most at home, and how much room it keeps. The facade's GPU passes read it
 * (CSCityFacade.h); heights are of the mount anchor above the building's base. */
USTRUCT(BlueprintType)
struct CSROADNET_API FCSCityAttachmentPlacement
{
	GENERATED_BODY()

	/** What a wall region must allow (FCSCityPlacementRegion::AllowedCategories), e.g. AirConditioner, Sign; spaces,
	 * underscores and case aside. None: the piece is never put on a facade. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	FName Category;

	/** The height it is most at home at: its wall mount anchor above the building's base. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement", meta = (Units = "cm"))
	float PreferredHeight = 0.0f;

	/** How far from PreferredHeight it still goes, a normal distribution's spread: one spread away it is kept 61% of the
	 * times it is tried, two 14%, three 1%. 0: any height between MinHeight and MaxHeight alike. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement", meta = (ClampMin = "0", Units = "cm"))
	float HeightSpread = 0.0f;

	/** Never with its anchor lower than this above the base. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement", meta = (ClampMin = "0", Units = "cm"))
	float MinHeight = 0.0f;

	/** Never higher; 0: no limit. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement", meta = (ClampMin = "0", Units = "cm"))
	float MaxHeight = 0.0f;

	/** The gap its bounds keep from any other piece's (the larger of the two pieces' clearances). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement", meta = (ClampMin = "0", Units = "cm"))
	float Clearance = 10.0f;

	/** For a piece that does not go on the wall itself (an air conditioner on its bracket): the piece that holds it. That
	 * piece's SurfaceMount anchor goes on the wall and a Socket of it takes one of this piece's Plugs; both are drawn. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	TObjectPtr<UCSCityAttachmentProfile> Support;
};

/** Object-side connections. Building-side placement permissions belong to the assembled building. */
UCLASS(BlueprintType)
class CSROADNET_API UCSCityAttachmentProfile : public UDataAsset
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment")
	FGuid ProfileId;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment")
	int32 SchemaVersion = 1;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment")
	int32 DataRevision = 1;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment")
	TSoftObjectPtr<UStaticMesh> SourceMesh;

	/** SHA-256, using the same built-source export as placement profiles. Recheck after reimport. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment")
	FString SourceGeometryHash;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment")
	ECSCityAttachmentState State = ECSCityAttachmentState::PendingReview;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment", meta = (MultiLine = "true"))
	FString ReviewNotes;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attachment")
	TArray<FCSCityAttachmentAnchor> Anchors;

	/** Where the facade puts it (a kit's Attachments): its category, preferred height and clearance. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	FCSCityAttachmentPlacement Placement;

	/** Structural validation only; does not load the source or recheck its current fingerprint. */
	UFUNCTION(BlueprintCallable, Category = "Attachment")
	bool ValidateData(FString& Error) const;
};

UCLASS()
class CSROADNET_API UCSCityAttachmentLibrary : public UBlueprintFunctionLibrary
{
	GENERATED_BODY()

public:
	/** Requires Ready profiles, the same interface and Plug/Socket or Peer/Peer roles.
	 * Does not check occupancy, source revisions, collision, or building exterior permissions. */
	UFUNCTION(BlueprintCallable, Category = "Attachment")
	static bool AreAnchorsCompatible(const UCSCityAttachmentProfile* HostProfile, FGuid HostAnchorId,
		const UCSCityAttachmentProfile* GuestProfile, FGuid GuestAnchorId, FString& Error);

	/** Rigid candidate pose: origins coincide, +X axes oppose, +Z axes agree.
	 * HostWorld must have unit scale. No spawning, reserving, or placement permission is implied. */
	UFUNCTION(BlueprintCallable, Category = "Attachment")
	static bool ComputeConnectedTransform(const UCSCityAttachmentProfile* HostProfile, FGuid HostAnchorId,
		const FTransform& HostWorld, const UCSCityAttachmentProfile* GuestProfile, FGuid GuestAnchorId,
		FTransform& GuestWorld, FString& Error);
};
