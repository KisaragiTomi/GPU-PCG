// A ground tile's props on the GPU (Shaders/Private/CSRoad/CSCityGroundProps.usf; CSCityGroundProps.h has the props, the field's layers,
// the tag rule and the scoring): a candidate a CandidatePitch cell of the world over the tile and a margin round it, each tried at the
// field's odds, given a prop by weight, scored and given room as the shader's top says, then weighed against the others, and the kept ones
// in the tile written to a GPU instance slot a prop. One pass counts (each prop's candidates in the tile: the room its buffers need), the
// counts come back without waiting, another writes, as the ground's and the facades' writes do (CSCityGpuWrite.h). A job of its own, not
// a stage of the ground's, so that a prop stroke writes props only; its inputs are the ground's (FGroundGpuInputs, FillCommon), and it
// lists no stairs: the paths they and their wells lie on keep the props off them.
//
// Seams: a tile's candidates in its margin are weighed with its own but not written. Where a chain of props that meet runs further than
// the margin (GroundPropMargin), two tiles may weigh a candidate near their seam differently: one overlap or one gap there, rarely, as the
// facade attachments have too. A spacing group wider than the margin's cap holds only within a tile and its margin.
//
// The road network writes its ground tiles' props with it (ACSRoadNetworkActor::WriteGroundTiles), and a prop stroke only those of the
// tiles whose cells it changed (ACSRoadNetworkActor::PropsChanged).
//
// Not done yet (the ground props plan): zones other than Forecourt and the measures without a source (CSCityGroundProps.h).
#pragma once

#include "CoreMinimal.h"
#include "CSCityGround.h"
#include "CSCityGroundProps.h"

class ACSCityFieldActor;

namespace CSCity
{
class FPropFieldGpu;

// How far past a tile its candidates go: twice the most two props that meet can reach (their footprints, the larger clearance and a
// MinSameSpacing), or the widest GroupSpacing, kept within these. The tile's inputs reach further (GroundTileMargin).
inline constexpr double GroundPropMarginMin = 600.0;
inline constexpr double GroundPropMarginMax = 1200.0;
double GroundPropMargin(const FGroundPropTable& Table);

// What a candidate at World takes from the field: the type of the cell it is in; the density and the dirt of the four cells round it, each
// with the set's defaults where unset (FGroundPropTable::ResolveCell), interpolated, the dirt then made a tag. In float, as the shader's
// twin of it (PropTagsAt) works it out. No field: all unset.
struct FGroundPropTags
{
	int32 Type = 0;
	float Density = 0.0f;
	float Dirt = 0.0f;
	int32 DirtTag = 0;
};
FGroundPropTags GroundPropTagsAt(const ACSCityFieldActor* Field, const FGroundPropTable& Table, const FVector2D& World);

// Writes a tile's props from Table: when the counts are back and the instances written, a component a prop that has any (Components holds
// them, the props' order), made in Owner and attached to Parent as Name; the instances in Gpu's slots, a prop each, the props past
// MaxGpuWriteSlots in Gpu's banks. The field is the one in Owner's world. Until then what was last written stays drawn.
void WriteGroundProps(AActor& Owner, USceneComponent* Parent, const FString& Name, const FGroundPropTable& Table, const FGroundTile& Tile, FFacadeComponents Components,
	TSharedPtr<FFacadeGpu>& Gpu);

// What a tile's placement comes to, the passes run and waited for: only for tests. World cm.
enum class EGroundPropState : uint8 { Empty, Undecided, Kept, Dropped };

// A cell of the candidates' grid as the passes left it.
struct FGroundPropCandidate
{
	// Its world cell (CandidatePitch), the point it stands on, the ground's top there.
	FIntPoint Cell = FIntPoint::ZeroValue;
	FVector2D Point = FVector2D::ZeroVector;
	double Height = 0.0;
	// Its X axis.
	FVector2D Along = FVector2D(1.0, 0.0);
	// The field's tags there, and its prop in the table's Props (INDEX_NONE: no try, or none to pick).
	int32 Type = 0;
	int32 DirtTag = 0;
	float Density = 0.0f;
	float Dirt = 0.0f;
	int32 Prop = INDEX_NONE;
	// Its measures and its prop's score of them, where it was tried and given a prop.
	float KerbDist = 0.0f;
	float WallDist = 0.0f;
	float Score = 0.0f;
	bool bAttempt = false;
	bool bInTile = false;
	EGroundPropState State = EGroundPropState::Empty;
};

// An instance as written.
struct FGroundPropInstance
{
	int32 Prop = INDEX_NONE;
	// Its mesh's X, Y and Z axes and where its local origin goes.
	FMatrix Frame = FMatrix::Identity;
	float Random = 0.0f;
	// Its box's middle (its culling sphere's).
	FVector Centre = FVector::ZeroVector;
};

struct FGroundPropLayout
{
	// Every cell of the grid, the tile's and the margin's.
	TArray<FGroundPropCandidate> Candidates;
	TArray<FGroundPropInstance> Instances;
	// In the tile: its cells, the tries, the candidates that found room before they were weighed.
	uint32 Cells = 0;
	uint32 Attempts = 0;
	uint32 Live = 0;
	double Margin = 0.0;
};
FGroundPropLayout LayoutGroundProps(const FGroundPropTable& Table, const FGroundTile& Tile, const TSharedPtr<FPropFieldGpu>& PropField, const TSharedPtr<FFacadeFieldGpu>& Field = nullptr);
}
