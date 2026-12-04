// Rule gates of candidate rock poses on RDG (Shaders/Private/PlaneDeformModel/PDRules.usf).
#pragma once

#include "CoreMinimal.h"
#include "PlaneDeformModel/PDAssemble.h"
#include "RenderGraphResources.h"

class FRDGBuilder;

namespace PlaneDeformModel
{
	class FPackage;
	struct FTileTerrain;

	/** Gate status codes (PDRules.usf). */
	enum class EGateStatus : int32 { Pass = 0, Footprint = 1, Angle = 2, Deformation = 3, Horizontal = 4, Lift = 5 };

	/** One candidate's gate results (PDGate). Placement-context fields stay -1 / 0 unless evaluated. */
	struct FGate
	{
		int32 Status = 0;
		float Deformation = -1;
		float HorizontalSum = 0;
		int32 HorizontalHits = 0;
		float ValidationSum = 0;
		int32 ValidationHits = 0;
		float NewArea = -1;
		float Hit = 0;
		float Unique = 0;
		int32 Inside = 0;
		int32 Exposed = 0;
		int32 Samples = 0;

		/** Redundancy.candidate: collision overlap >= 0.70 and terrain repeat >= 0.85. */
		bool Redundant() const;
	};
	static_assert(sizeof(FGate) == 48, "PDGate layout");

	struct FGateSettings
	{
		float HorizontalCap = 4.f;          // m; < 0 skips the horizontal-distance gate
		float DeformationLimit = 3.f;       // m; < 0 skips the deformation gate
		bool bCheckOrientation = true;
		bool bCheckRedundancy = true;
	};

	/** Steep 1 m triangles of a tile (ds_rule_scores.Terrain.steep): Godot x = tile x + E/2, z = E/2 - tile y. */
	struct FTileRules
	{
		int32 Resolution = 0;               // vertices per side (E + 1)
		float Extent = 0;
		TArray<float> Field;                // Godot [z][x] = the tile field as stored (row z = E/2 - y, column x)
		TArray<int32> Steep;                // [(z * E + x) * 2 + half] -> target or -1
		TArray<FVector4f> Targets;          // centroid, area
		TArray<FVector4f> Directions;       // horizontal outward normal
		TArray<FVector4f> Validation;       // 4 barycentric points per target
		void Build(const FTileTerrain& Terrain,const FTileRules* Previous=nullptr,FIntRect DirtyVertices=FIntRect(), TFunctionRef<bool()> Continue=[] { return true; });
	};

	/** Per-tile GPU state kept across graphs: terrain, steep table, cover counts and the placed rocks. */
	struct FRuleState
	{
		TRefCountPtr<FRDGPooledBuffer> Field, Steep, Targets, Directions, Validation, TargetCount, ValidationCount, Placed, PlacedCount;
		int32 PlacedCapacity = 0;
		float Extent = 0;
		int32 Resolution = 0;

		/** Uploads the tile and clears the counts (no rocks placed). */
		void Create(FRDGBuilder& Graph, const FTileRules& Rules, int32 InPlacedCapacity = 4096);
	};

	/** Footprint, angle, deformation and horizontal distance of candidates [First, Count) of Poses (PDRow) into Gates (FGate). */
	void AddPerRockGates(FRDGBuilder& Graph, const FPackage& Package, FRuleState& State, FRDGBufferRef Poses, uint32 First, uint32 Count,
		FRDGBufferRef Gates, const FGateSettings& Settings);
	/** Horizontal distance from a regular X/Z lattice on the steep terrain, restricted to points covered by the candidate's
	 *  0.25 m collision roof. Run per-rock gates with HorizontalCap=-1 first. Spacing is metres in X/Z, clamped to [0.125,4].
	 *  ProbeStats optionally receives uint2(attempted rays, hits) per candidate; no vertical rays are needed. */
	void AddCoveredPointProbe(FRDGBuilder& Graph, const FPackage& Package, FRuleState& State, FRDGBufferRef Poses, uint32 First, uint32 Count,
		FRDGBufferRef Gates, const FGateSettings& Settings, TConstArrayView<FRow> CpuPoses, float Spacing, FRDGBufferRef ProbeStats = nullptr);
	/** Placement context of candidates [First, Count) whose status is Pass, against the rocks placed so far (window: the whole tile).
	 *  CpuPoses: the rows of Poses as uploaded (at least Count), which size the collision-roof lattices. */
	void AddSceneEvaluate(FRDGBuilder& Graph, const FPackage& Package, FRuleState& State, FRDGBufferRef Poses, uint32 First, uint32 Count,
		FRDGBufferRef Gates, const FGateSettings& Settings, TConstArrayView<FRow> CpuPoses);
	/** Where AddRoofCover stores the candidates' records. */
	struct FRoofCoverOutput
	{
		FRDGBufferRef Slots = nullptr;                      // [Count] uint: record slot of each candidate
		FRDGBufferRef Status = nullptr;                     // [slots] int: gate status
		FRDGBufferRef Offsets = nullptr, Counts = nullptr;  // [slots] uint: the candidate's cover list in Pool
		FRDGBufferRef Pool = nullptr;                       // steep target ids
		FRDGBufferRef Cursor = nullptr;                     // [1] uint: next free Pool entry
		uint32 Capacity = 0;                                // Pool entries
	};
	/** Refine cover (ds_layout_refine probe) in one pass: every candidate [0, Count) of Poses gets its gate status at its
	 *  slot and, when it passes, the steep targets under its collision roof as a list reserved from Pool at Cursor. Lists
	 *  that do not fit are dropped (count 0) while Cursor keeps the size needed, so the caller can grow Pool and repeat.
	 *  Run per-rock gates first (row flag bit 1 marks a candidate above its lift limit). */
	void AddRoofCover(FRDGBuilder& Graph, const FPackage& Package, FRuleState& State, FRDGBufferRef Poses, uint32 Count,
		FRDGBufferRef Gates, const FRoofCoverOutput& Output);
	/** Places candidate Index of Poses: cover counts and the placed list. */
	void AddSceneAdd(FRDGBuilder& Graph, const FPackage& Package, FRuleState& State, FRDGBufferRef Poses, uint32 Index, uint32 Count,
		TConstArrayView<FRow> CpuPoses);
}
