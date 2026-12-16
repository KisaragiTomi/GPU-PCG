// Ground props: what stands on the city's free ground, a mesh at a time, as the field's three prop layers ask (ACSCityFieldActor) and
// each mesh's own data asset allows.
//
// The layers: a type, a density and a dirt for every 4 m cell of the field, floats, -1 unset, in pages of their own (FCSCityPropPage), not
// in the field's: a prop stroke changes neither the field's pages nor GpuField and tells only the road networks. A value becomes a tag 0..15 by
// floor(v + 0.5), clamped (GroundPropTag): never HLSL round(), which takes halves to even. The type is the nearest cell's and is never
// interpolated (between types 1 and 4, 2.5 would be a third type that has nothing to do with either); the dirt is interpolated
// bilinearly, then made a tag; the density is interpolated and stays a float. Where a layer is unset (FGroundPropTable::ResolveCell):
// the type is the set's StyleTypes entry for the building style there, if it has one, else AutoType at AutoDensity; the density and
// the dirt are the type's own defaults; type 0 places nothing. Density 0..1 is a fraction of the type's AttemptsPerM2: the placement
// (CSCityGroundPropsWrite.h) takes one candidate a CandidatePitch square, tries it with p = density x AttemptsPerM2 x pitch^2 and keeps it
// at p x its score, room allowing.
//
// The assets: one UCSCityGroundPropProfile a mesh (DA_GroundProp_<mesh>) says which types it serves, from which dirt up, its bounds
// (the mesh's box after QuarterTurns, read whenever the table is made so that a reimport never leaves it stale, or Bounds instead), its
// room and where it likes to stand; one UCSCityGroundPropSet (DA_NCGroundProps) lists them, in order, with the types' table. The
// existing DA_Attachment_NCProp_* are wall mounts and stay as they are: a mesh may have both. The CPU makes a set into one table
// (GroundPropTable): the props as the placement reads them, their terms, and a bucket for each of the 16 x 16 (type, dirt) of the
// props that match: a prop matches when it serves the type and Dirtiness <= dirt <= MaxDirtiness; where none does, the type's props
// whose dirt range is nearest the dirt, the cleaner side winning a tie (a [0, 3] before a [7, 9] for dirt 5); a type with none places
// nothing, which CheckProps reports and the table logs once. The table's hash is the set's (GroundPropSetHash): whatever reaches the
// placement is in it, the types' names and map colours are not.
//
// Where a prop likes to stand (Docs/CityZoneTriangles_Plan.md, sections 2, 3 and 6): it is allowed in some zones (Zones), and its
// Terms score a candidate: each a trapezoid over one measure (0 outside [A, D], 1 on [B, C], straight between; A == B or C == D a hard
// edge that itself counts 1; ">= x" is B = x with C and D large), multiplied within a group (and), the best group taken (or); no
// terms score 1 (GroundPropScore). v1 has no zone layer: all painted ground is Forecourt, KerbDist is the ground's RoadDist (to the
// road's outer edge), WallDist the distance to the nearest building's ground floor (CityEditGpu item 15: its plot's rectangle where the
// network has none, and the reserved areas'), or for a prop as tall as the room under a building's overhang to that building's whole
// footprint (the user's ruling of 2026-12-15), Dirt the interpolated dirt; DoorDist, CrossingDist, Width,
// Linger and Sheltered have no source and their terms count 1 (CheckProps lists the profiles that have such terms). Facing, the
// spacing groups and Layer are in the table for the placement; ClusterCount, ClusterGap and LingerEmit are kept on the profile only,
// which v1 does not read (and the hash leaves out).
//
// The placement runs on the GPU a ground tile at a time (CSCityGroundPropsWrite.h, Shaders/Private/CSRoad/CSCityGroundProps.usf), with
// HLSL twins of GroundPropTag, the cells' defaults, the bucket pick and GroundPropScore; GroundPropTagsAt is the CPU's twin of how it
// samples the field.
//
// The road network writes a ground tile's props as a job of their own (ACSRoadNetworkActor::WriteGroundTiles), from the ground kit's set
// (UCSCityGroundKit::Props): a tile's props' fingerprint, on the GPU (CityEditGpu G3, CSCityGroundFingerprint.h), takes its ground's, the
// set's table, and the field's prop cells and building styles over the tile and the props' margin round it, cell by cell, so a prop stroke
// (ACSRoadNetworkActor::PropsChanged) writes the props of the tiles whose cells it changed and nothing else: no ground, no plot layout.
//
// The ground kit's planters and cart shops and the field's gap styles that placed them are retired (the plan's 6b, the user's ruling of
// 2026-11-27): the props are all that stands on the free ground.
//
// Not done yet (the ground props plan's later steps): the assets (MakeNCGroundProps.py). The field's map colours the types itself until it
// can see the set's MapColor.
#pragma once

#include "CoreMinimal.h"
#include "Engine/DataAsset.h"
#include "CSCityGroundProps.generated.h"

class UStaticMesh;

/** Where a ground prop stands along the walk (Docs/CityZoneTriangles_Plan.md, 2.1). A bit each in a profile's Zones; append only: the
 *  GPU reads the bits. */
UENUM(BlueprintType, meta = (Bitflags))
enum class ECSCityPropZone : uint8
{
	/** The strip along the kerb: bins, phone booths, lamps, benches. */
	Furniture,
	/** The walk's clear middle: small litter only. */
	Through,
	/** The strip along the walls: vending machines, bins, pots. */
	Frontage,
	/** Before a door: kept clear. */
	DoorApron,
	/** A plot's ground between the road and the building line. v1 calls all painted ground this. */
	Forecourt,
	/** Open ground by neither a road nor a building. */
	Plaza,
	/** Where a crossing lands: kept clear. */
	CrossingLanding,
};

/** What a profile's terms measure at a candidate; distances in cm. Append only: the GPU reads the numbers. */
UENUM(BlueprintType)
enum class ECSCityPropMeasure : uint8
{
	/** From the kerb, the road's outer edge (v1: the ground's RoadDist). */
	KerbDist,
	/** From the nearest wall (v1: the nearest building's ground floor, else its plot's or a reserved area's rectangle; for a prop as tall as
	 *  the room under a building's overhang, that building's whole footprint). */
	WallDist,
	/** From the nearest door. No source in v1: its terms count 1. */
	DoorDist,
	/** From the nearest crossing's landing. No source in v1. */
	CrossingDist,
	/** The walk's width there, kerb to wall. No source in v1. */
	Width,
	/** How much people stop there, from what draws them. No source in v1. */
	Linger,
	/** 1 under cover (an overhang, a bridge), 0 in the open. No source in v1. */
	Sheltered,
	/** The cell's dirt, interpolated, in dirt tags (not rounded). */
	Dirt,
};

/** Which way a ground prop turns: its front is +Y once QuarterTurns are applied. */
UENUM(BlueprintType)
enum class ECSCityPropFacing : uint8
{
	/** Any way, from the candidate's hash. */
	Random,
	/** Its back to the nearest kerb, facing the walk. */
	BackToKerb,
	/** Its back to the nearest wall (v1: a plot's edge). */
	BackToWall,
	/** Its back to whichever of the two is nearer: it faces the walk. */
	BackToNearestEdge,
	/** Its X along the nearest kerb or wall. */
	AlongEdge,
};

/** One factor of a profile's score: a trapezoid over one measure, 0 outside [A, D], 1 on [B, C], straight between. A == B or C == D
 *  is a hard edge, which itself counts 1; ">= x" is B = x with C and D large (A = B = x for a hard one). */
USTRUCT(BlueprintType)
struct CSROADNET_API FCSCityPropTerm
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	ECSCityPropMeasure Measure = ECSCityPropMeasure::KerbDist;

	/** Terms of one group multiply (and); the best group is the score (or). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement", meta = (ClampMin = "0"))
	int32 Group = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	float A = 0.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	float B = 0.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	float C = 1.0e6f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	float D = 1.0e6f;
};

/** One mesh a ground prop: which types it serves and at what dirt, its room, and where it likes to stand. */
UCLASS(BlueprintType)
class CSROADNET_API UCSCityGroundPropProfile : public UDataAsset
{
	GENERATED_BODY()

public:
	/** Stands on the ground at its box's bottom (plus ZOffset). Empty: never placed. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Prop")
	TObjectPtr<UStaticMesh> Mesh;

	/** Quarter turns about Z, counter-clockwise from above, that bring the mesh's front to +Y. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Prop", meta = (ClampMin = "0", ClampMax = "3"))
	int32 QuarterTurns = 0;

	/** The types it serves (the set's Types, 1..15): a trash bin can serve the slum and the snack street. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Prop", meta = (ClampMin = "1", ClampMax = "15"))
	TArray<int32> Types;

	/** It shows from this dirt tag up: clean props stay as the ground gets dirtier, dirty ones join. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Prop", meta = (ClampMin = "0", ClampMax = "15"))
	int32 Dirtiness = 0;

	/** And up to this one. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Prop", meta = (ClampMin = "0", ClampMax = "15"))
	int32 MaxDirtiness = 15;

	/** How often it is picked among the props that match a cell's type and dirt. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Prop", meta = (ClampMin = "0"))
	float Weight = 1.0f;

	/** Bounds instead of the mesh's box: an umbrella's footprint set to its base, so that stools fit under it. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Prop|Bounds")
	bool bOverrideBounds = false;

	/** In the mesh's own frame, as its box would be (QuarterTurns turn it too); cm. Its XY is the footprint. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Prop|Bounds", meta = (EditCondition = "bOverrideBounds"))
	FBox Bounds = FBox(FVector(-50.0, -50.0, 0.0), FVector(50.0, 50.0, 100.0));

	/** The gap its footprint keeps from any other prop's: the larger of the two props' clearances. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Prop|Bounds", meta = (ClampMin = "0", Units = "cm"))
	float Clearance = 10.0f;

	/** Raised (sunk if negative) from standing on the ground. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Prop|Bounds", meta = (Units = "cm"))
	float ZOffset = 0.0f;

	// ---- Placement preferences (Docs/CityZoneTriangles_Plan.md, sections 2, 3 and 6; CSCityGroundProps.h) ----

	/** The zones it may stand in. v1 has no zone layer and calls all painted ground Forecourt: a profile without it is not placed yet. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement", meta = (Bitmask, BitmaskEnum = "/Script/CSRoadNet.ECSCityPropZone"))
	int32 Zones = (1 << int32(ECSCityPropZone::Forecourt)) | (1 << int32(ECSCityPropZone::Plaza));

	/** How much it likes a candidate: within a group the terms multiply, the best group is the score, no terms score 1. A candidate is
	 *  kept at the density's odds times the score. A term on a measure with no source yet counts 1. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	TArray<FCSCityPropTerm> Terms;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	ECSCityPropFacing Facing = ECSCityPropFacing::Random;

	/** How far its yaw strays either way from what Facing gives, from the candidate's hash. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement", meta = (ClampMin = "0", ClampMax = "180", Units = "Degrees"))
	float YawJitter = 0.0f;

	/** Which props win where they overlap: lower layers first (0 big pieces, 1 bins, 2 litter), within a layer the larger footprint.
	 *  -1: the layer by its footprint's area (GroundPropBigM2, GroundPropBinM2). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement", meta = (ClampMin = "-1", ClampMax = "2"))
	int32 Layer = -1;

	/** Two of this mesh keep their footprints this much further apart than their clearance. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement", meta = (ClampMin = "0", Units = "cm"))
	float MinSameSpacing = 0.0f;

	/** Props of one kind (all trash bins) keep GroupSpacing apart, whatever their meshes. None: no group. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	FName SpacingGroup;

	/** How far apart two props of its group stand at the least, point to point (the larger of the two's). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement", meta = (ClampMin = "0", Units = "cm"))
	float GroupSpacing = 0.0f;

	/** How many stand together when one does (vending machines side by side). Kept only: v1 places them one at a time. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement")
	FInt32Interval ClusterCount = FInt32Interval(1, 1);

	/** The gap between the props of a cluster. Kept only. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement", meta = (ClampMin = "0", Units = "cm"))
	float ClusterGap = 0.0f;

	/** How much it draws people to stop by it (a bench, a stall), for the Linger of the layers placed after it. Kept only. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Placement", meta = (ClampMin = "0"))
	float LingerEmit = 0.0f;
};

/** A ground prop type: a tag of the field's type layer (0 nothing). */
USTRUCT(BlueprintType)
struct CSROADNET_API FCSCityGroundPropType
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Props")
	FName Name;

	/** Its colour on the field's map. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Props")
	FColor MapColor = FColor(120, 200, 90);

	/** Tries a square metre at density 1. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Props", meta = (ClampMin = "0"))
	float AttemptsPerM2 = 0.1f;

	/** The density where the field has none. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Props", meta = (ClampMin = "0", ClampMax = "1"))
	float DefaultDensity = 1.0f;

	/** The dirt tag where the field has none. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Props", meta = (ClampMin = "0", ClampMax = "15"))
	int32 DefaultDirtiness = 0;

	/** How far a prop's footprint keeps from lots and reserved areas. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Props", meta = (ClampMin = "0", Units = "cm"))
	float BuildingClearance = 300.0f;

	/** How far from a road's outer edge (the sidewalk is the road's). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Props", meta = (ClampMin = "0", Units = "cm"))
	float RoadClearance = 200.0f;
};

/** The ground props of a city (DA_NCGroundProps): the types the field paints and the props that serve them. */
UCLASS(BlueprintType)
class CSROADNET_API UCSCityGroundPropSet : public UDataAsset
{
	GENERATED_BODY()

public:
	/** By tag: 0 is nothing, 1.. the types the field paints (16 at most). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Props")
	TArray<FCSCityGroundPropType> Types;

	/** Every prop, in an order of its own: the table follows it. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Props")
	TArray<TObjectPtr<UCSCityGroundPropProfile>> Props;

	/** The type where the field has none and the building style names none (0: nothing). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Props", meta = (ClampMin = "0", ClampMax = "15"))
	int32 AutoType = 1;

	/** Its density there: 0.0694 x AttemptsPerM2 0.1 is one try in 144 m2, as often as the retired planters' 25% chance in each 6 m square
	 *  (DA_NCGroundProps: type 1 at 0.23, its AttemptsPerM2 being 0.03). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Props", meta = (ClampMin = "0", ClampMax = "1"))
	float AutoDensity = 0.0694f;

	/** By building style (the field's BuildingStyle; 0 none painted): the type where the field has none. -1: not set (AutoType). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Props", meta = (ClampMin = "-1", ClampMax = "15"))
	TArray<int32> StyleTypes;

	/** One candidate a square this size, at a point jittered in it by the world's hash. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Props", meta = (ClampMin = "25", Units = "cm"))
	float CandidatePitch = 100.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ground Props")
	int32 Seed = 0;

	/** Why any prop cannot be placed, which types have nothing to place, which terms count for nothing yet: into Problems and the log. */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "Ground Props")
	void CheckProps();

	/** What CheckProps found the last time; empty when all is well. */
	UPROPERTY(VisibleAnywhere, Transient, BlueprintReadOnly, Category = "Ground Props")
	TArray<FString> Problems;
};

/** 64 m of the field's ground prop layers (ACSCityFieldActor::PropPages): 16 x 16 cells of 4 m, row by row, each layer empty or a
 *  value a cell, -1 unset. */
USTRUCT()
struct FCSCityPropPage
{
	GENERATED_BODY()

	/** The prop type, a whole number 0..15. */
	UPROPERTY()
	TArray<float> Type;

	/** 0..1 of the type's AttemptsPerM2. */
	UPROPERTY()
	TArray<float> Density;

	/** In dirt tags, 0..15. */
	UPROPERTY()
	TArray<float> Dirt;

	// 0 Type, 1 Density, 2 Dirt.
	TArray<float>& Layer(int32 Index) { return Index == 0 ? Type : Index == 1 ? Density : Dirt; }
	const TArray<float>& Layer(int32 Index) const { return Index == 0 ? Type : Index == 1 ? Density : Dirt; }
};

namespace CSCity
{
// The prop layers' GPU copy (CSCityFieldProps.h).
class FPropFieldGpu;

// The field's cells and pages, as the prop layers lie on them (CSCityFieldActor.cpp keeps its own copy).
inline constexpr double PropCellCm = 400.0;
inline constexpr int32 PropPageCells = 16;
inline constexpr int32 PropLayers = 3;

// Type and dirt tags, 0..15: a table of 16 x 16 buckets. ECSCityPropMeasure's and ECSCityPropZone's counts (checked in
// CSCityGroundPropSet.cpp).
inline constexpr int32 GroundPropTags = 16;
inline constexpr int32 GroundPropMeasures = 8;
inline constexpr int32 GroundPropZones = 7;

// Layer -1 by the footprint's area (placeholders to calibrate with the meshes): big pieces from 1 m2, bins from 0.1 m2, litter below.
inline constexpr double GroundPropBigM2 = 1.0;
inline constexpr double GroundPropBinM2 = 0.1;

inline constexpr uint32 GroundPropMeasureBit(ECSCityPropMeasure Measure) { return 1u << uint32(Measure); }
inline constexpr uint32 GroundPropZoneBit(ECSCityPropZone Zone) { return 1u << uint32(Zone); }
// The measures v1 has a source for (no zone layer): the rest's terms count 1.
inline constexpr uint32 GroundPropMeasuresV1 = GroundPropMeasureBit(ECSCityPropMeasure::KerbDist) | GroundPropMeasureBit(ECSCityPropMeasure::WallDist) | GroundPropMeasureBit(ECSCityPropMeasure::Dirt);
// The zone v1 calls all painted ground.
inline constexpr ECSCityPropZone GroundPropZoneV1 = ECSCityPropZone::Forecourt;

// A layer's value as a tag: floor(v + 0.5) in float, clamped to 0..15, so that halves go up. Its HLSL twin (CSCityGroundProps.usf, PropTag)
// is written the same way: floor(V + 0.5), never round(), which takes halves to even (2.5 to 2 where this says 3).
inline int32 GroundPropTag(float Value) { return FMath::Clamp(FMath::FloorToInt32(Value + 0.5f), 0, GroundPropTags - 1); }

// A term's value at X: 0 outside [A, D], 1 on [B, C], straight between; where A == B or C == D the edge itself counts 1. In float, the
// comparisons and the division in this order, as the HLSL twin does them.
inline float GroundPropTrapezoid(float X, float A, float B, float C, float D)
{
	if (X < A || X > D) return 0.0f;
	if (X >= B && X <= C) return 1.0f;
	if (X < B) return (X - A) / (B - A);
	return (D - X) / (D - C);
}

// A candidate's measures, one per ECSCityPropMeasure (distances cm, Dirt in tags).
struct FGroundPropMeasures
{
	float Values[GroundPropMeasures] = {};
	float& operator[](ECSCityPropMeasure Measure) { return Values[uint8(Measure)]; }
	float operator[](ECSCityPropMeasure Measure) const { return Values[uint8(Measure)]; }
};

// A profile's term as the table keeps it: a prop's terms sorted by group, the first of each group marked.
struct FGroundPropTerm
{
	// A, B, C, D.
	FVector4f Range = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	uint32 Measure = 0;
	bool bGroupStart = false;
	// The profile's own group number (only for what CheckProps says).
	int32 Group = 0;
};

// A candidate's score for one prop: 0 where Zone is not one of Zones; else the best group's product of its terms, a term whose measure
// is not in Available counting 1; no terms, 1. Its HLSL twin (CSCityGroundProps.usf, PropScore) goes through the terms in the same order
// and multiplies in float.
float GroundPropScore(TConstArrayView<FGroundPropTerm> Terms, uint32 Zones, ECSCityPropZone Zone, const FGroundPropMeasures& Measures, uint32 Available);

// A profile's box after its QuarterTurns (cm): the mesh's, or Bounds where overridden; invalid with neither.
FBox GroundPropBounds(const UCSCityGroundPropProfile& Profile);

// A profile as the placement reads it.
struct FGroundProp
{
	const UCSCityGroundPropProfile* Profile = nullptr;
	UStaticMesh* Mesh = nullptr;
	// Its place in the set's Props.
	int32 Entry = INDEX_NONE;
	int32 Turns = 0;
	// After Turns, cm.
	FBox Bounds = FBox(ForceInit);
	double FootprintM2 = 0.0;
	// A bit for each type it serves.
	uint32 Types = 0;
	int32 Dirtiness = 0;
	int32 MaxDirtiness = GroundPropTags - 1;
	float Weight = 1.0f;
	float Clearance = 0.0f;
	float ZOffset = 0.0f;
	float MinSameSpacing = 0.0f;
	ECSCityPropFacing Facing = ECSCityPropFacing::Random;
	float YawJitter = 0.0f;
	// Never -1: a layer by the footprint where the profile leaves it.
	int32 Layer = 0;
	uint32 Zones = 0;
	// Its group in the table's SpacingGroups (INDEX_NONE: none).
	int32 SpacingGroup = INDEX_NONE;
	float GroupSpacing = 0.0f;
	// Its terms in the table's Terms.
	int32 FirstTerm = 0;
	int32 NumTerms = 0;
};

// A type as the placement reads it.
struct FGroundPropTypeRow
{
	// In the set's Types.
	bool bDefined = false;
	// Some prop serves it.
	bool bHasProps = false;
	float AttemptsPerM2 = 0.0f;
	float DefaultDensity = 0.0f;
	float DefaultDirtiness = 0.0f;
	float BuildingClearance = 0.0f;
	float RoadClearance = 0.0f;
};

// A cell with what it leaves unset taken from the set: its type, density and dirt (not yet made a tag).
struct FGroundPropCell
{
	int32 Type = 0;
	float Density = 0.0f;
	float Dirt = 0.0f;
};

// Its props in PickProps: from First, Count of them.
struct FGroundPropBucket
{
	int32 First = 0;
	int32 Count = 0;
};

// A set made into what the placement reads (GroundPropTable).
struct FGroundPropTable
{
	TArray<FGroundProp> Props;
	TArray<FGroundPropTerm> Terms;
	// By Type * 16 + Dirt; each a run of PickProps (indices into Props, in Props' order) with PickUpTo, each one's share of the bucket's
	// weight up to and including it (the last exactly 1).
	FGroundPropBucket Buckets[GroundPropTags * GroundPropTags];
	TArray<int32> PickProps;
	TArray<float> PickUpTo;
	FGroundPropTypeRow Types[GroundPropTags];
	// By building style: a type, or -1.
	TArray<int32> StyleTypes;
	TArray<FName> SpacingGroups;
	int32 AutoType = 0;
	float AutoDensity = 0.0f;
	float CandidatePitch = 100.0f;
	int32 Seed = 0;
	uint64 Hash = 0;

	// The props a cell of that type and dirt tag picks from (indices into Props).
	TConstArrayView<int32> Bucket(int32 Type, int32 Dirt) const;
	// The prop a uniform U in [0, 1) picks there: the first whose PickUpTo is above U. INDEX_NONE: the bucket is empty.
	int32 Pick(int32 Type, int32 Dirt, float U) const;
	// GroundPropScore for Props[Prop].
	float Score(int32 Prop, ECSCityPropZone Zone, const FGroundPropMeasures& Measures, uint32 Available = GroundPropMeasuresV1) const;
	// One cell's painted values (-1 unset) with the set's defaults filled in: the type painted (as a tag), else StyleTypes[BuildingStyle]
	// where that is set, else AutoType; the density painted, else AutoType's AutoDensity or the type's DefaultDensity; the dirt painted,
	// else the type's DefaultDirtiness. A candidate takes the type of the cell it is in, and the density and the dirt of the four cells
	// round it, each so filled in, interpolated (the dirt then made a tag).
	FGroundPropCell ResolveCell(float Type, float Density, float Dirt, int32 BuildingStyle) const;
};

// The table of a set. Problems: what CheckProps reports; null, each logged once (as the placement makes its table).
FGroundPropTable GroundPropTable(const UCSCityGroundPropSet& Set, TArray<FString>* Problems = nullptr);
// The table's hash: what a ground tile's prop hash takes of the set.
uint64 GroundPropSetHash(const UCSCityGroundPropSet& Set);
}
