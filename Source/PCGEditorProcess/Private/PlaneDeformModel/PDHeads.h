// Anchor sampling, pose head, contact rotation, rule critic and ranking on RDG
// (Shaders/Private/PlaneDeformModel/PDSample.usf, PDHeads.usf).
#pragma once

#include "CoreMinimal.h"
#include "RenderGraphResources.h"

class FRDGBuilder;

namespace PlaneDeformModel
{
	class FPackage;
	struct FTileTerrain;

	constexpr int32 MaxPicks = 64;              // per_crop 8 x rule_candidates 8

	/** The 39 residual grid deflections in degrees (ds_contact_rotation.grid_offsets) and their relative rotations. */
	TArray<FVector3d> GridOffsetsDegrees();
	FMatrix44d RelativeMatrix(const FVector3d& AnglesRadians);       // columns: up x n, up, n (as a 3x3 in M[row][col])
	FVector2f SampleLiftRange(const FPackage& Package);

	/** Edge mask of a tile: [class][grid column] 1 where some local pose keeps the rock's collision box inside the tile window. */
	FRDGBufferRef AddEdgeMask(FRDGBuilder& Graph, const FPackage& Package, const FTileTerrain& Terrain, FRDGBufferRef Field);

	struct FPicks
	{
		FRDGBufferRef Picks = nullptr;          // [MaxPicks] class * voxels + voxel, best first
		FRDGBufferRef LogProb = nullptr;        // [MaxPicks] log softmax probability
		FRDGBufferRef Count = nullptr;          // [1]
	};

	struct FSampleSettings
	{
		float Temperature = .7f;
		uint32 MaxPicks = 64;                   // budget * candidates per pick
		uint32 Seed = 0;
	};

	/** Up to MaxPicks legal anchors of the window at Lo without replacement, in proportion to softmax(heat / T). */
	FPicks AddSample(FRDGBuilder& Graph, const FPackage& Package, const FTileTerrain& Terrain, FRDGBufferRef Heat, FRDGBufferRef Columns0,
		FRDGBufferRef EdgeMask, const FIntVector& Lo, const FSampleSettings& Settings, FRDGBufferRef CoverageColumns = nullptr);

	/** Pose head + contact rotation of the picks: Candidates [MaxPicks] (PDRow), CandidateInfo [2 * MaxPicks] (contact + log prob, angles in degrees + pick). */
	void AddPoseHead(FRDGBuilder& Graph, const FPackage& Package, const FTileTerrain& Terrain, FRDGBufferRef Field, FRDGBufferRef Input,
		FRDGBufferRef Features, uint32 FeatureBytes, const FIntVector& Lo, const FPicks& Picks, FRDGBufferRef Candidates, FRDGBufferRef CandidateInfo);

	/** Rule critic of Poses [0, min(Capacity, *CountBuffer)) (all Capacity without a count buffer) into Out (float4: deform logit,
	 *  redundant logit, log score). bSet adds the body branch on the canvas crop (Input at CanvasLo) and the set head. */
	void AddCritic(FRDGBuilder& Graph, const FPackage& Package, const FTileTerrain& Terrain, FRDGBufferRef Field, FRDGBufferRef Canvas,
		const FIntVector& CanvasLo, FRDGBufferRef Poses, uint32 Capacity, FRDGBufferRef CountBuffer, bool bSet, FRDGBufferRef Out);

	/** Walk order of the picks from their log probabilities and critic outputs (Guidance.rank). */
	void AddRank(FRDGBuilder& Graph, const FPackage& Package, const FTileTerrain& Terrain, const FPicks& Picks, FRDGBufferRef CandidateInfo,
		FRDGBufferRef CriticOut, FRDGBufferRef Order);
}
