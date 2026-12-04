// One tile of rule-guided rock generation with the native model (C++ port of AutoregressiveSceneGen ds_model.rollout with
// ds_rule_guidance.Guidance). Heavy work runs on RDG (input assembly, the NNE policy, sampling, pose head, critic, rule
// gates); the per-candidate decisions (budgets, walk order, clones, repair alternatives) run on the CPU between graphs.
// Each Step() executes one or a few graphs and waits for their results; AMLScatter steps a tile on a background task.
#pragma once

#include "CoreMinimal.h"
#include "Containers/Queue.h"
#include "HAL/Event.h"
#include <atomic>
#include <limits>
#include "PlaneDeformModel/PDAssemble.h"
#include "PlaneDeformModel/PDRules.h"
#include "PlaneDeformModel/PDTerrain.h"

namespace PlaneDeformModel
{
	class FPackage;

	struct FRolloutSettings
	{
		float HorizontalCap = 4.f;          // m (job cap_m)
		float DeformationLimit = 3.f;       // m
		int32 Rounds = 64;
		int32 PerCrop = 8;                  // accepted rocks per window and round at most
		int32 Candidates = 8;               // picks per budget slot (rule_candidates)
		float Fraction = .5f;               // share of the predicted remaining count placed per round
		float MinRemaining = .5f;           // windows predicting fewer rocks stop (count head)
		float MoreThreshold = 0.f;          // continue-head threshold (0: never stops a window)
		float Temperature = .7f;
		float CloneDistance = .1f;          // times the asset radius
		float CloneAngle = 20.f;            // degrees
		float MinNewArea = 1.f;             // m2 of new steep coverage
		float RepairPrune = .1f;            // critic probability below which a rotation alternative is skipped
		int32 RepairAreaChecks = 4;         // alternatives per repair allowed to fail the coverage / redundancy gates
		uint32 Seed = 0;
		int32 Core = 256;                   // tile core side (m); new rocks anchor inside it
		bool bRefine = false;              // Optional post-policy GPU local moves and pruning; off for policy evaluation.
		/** Optional edit mask. The pose is expressed in tile-local metres. */
		TFunction<bool(int32,const FVector3d&,const FQuat4d&)> CanPlaceAt;
		/** Broad phase for a sampled column's possible mesh pivots, in tile-local metres. */
		TFunction<bool(const FBox2D&)> CanPlaceIn;
		int32 RefineRecenter = 4;           // candidate rebuilds around moved contacts
		float RefineLift = 0.f;             // m a moved contact may rise above the rock's source contact height over the terrain
	};

	/** A rock in the tile frame: UE metres around the tile centre, heights above the window minimum. */
	struct FRolloutRock
	{
		int32 Geo = 0;
		FVector3d Position = FVector3d::ZeroVector;
		FQuat4d Rotation = FQuat4d::Identity;
		FVector3d Anchor = FVector3d::ZeroVector;   // contact point
		int32 Round = -1;                           // -1: initial (neighbour) rock
		bool bKeepAsFixedContext = false;
		int32 Repair = -1;                          // -1 none, 0 rotation, 1 nudge, 2 smaller asset
		float Deformation = -1;                     // GPU gate values at acceptance: mean deformation (m)
		float Horizontal = -1;                      // mean horizontal distance (m), -1 when unmeasured
		float NewArea = -1;                         // new steep roof area (m2)
	};

	struct FRolloutStats
	{
		int32 Rounds = 0, Proposed = 0, Clones = 0, Accepted = 0, InitialDropped = 0;
		int32 RejectedAngle = 0, RejectedDeformation = 0, RejectedHorizontal = 0, RejectedRedundant = 0, RejectedNoArea = 0;
		int32 RepairAttempted = 0, Repaired = 0, RepairFailed = 0, RepairAlternatives = 0, RepairSkipped = 0, RepairPruned = 0;
		int32 EncoderRuns = 0, EncoderReused = 0, WindowsFiltered = 0, WindowsRequested = 0, SceneEvaluations = 0;
		double SecondsSetup = 0, SecondsCoverageFilter = 0, SecondsEncoders = 0, SecondsWindows = 0, SecondsScene = 0, SecondsRepair = 0;
		// RefineCandidates: candidates the GPU evaluated; RefineSkipped: decided on the CPU (lift limit, off the field);
		// RefineReused: rebuilt candidates that took the record of a coinciding earlier one.
		int32 RefineCandidates = 0, RefineSkipped = 0, RefineReused = 0, RefineSteps = 0, RefineMoves = 0, RefineMoved = 0, RefineRecentered = 0;
		int32 RefinePrunedNoArea = 0, RefinePrunedRedundant = 0, RefineLevels = 0, RefinePoolRetries = 0;
		int32 RefineProbed = 0;                     // chosen candidates whose horizontal distance was probed on demand
		double RefineCoverageBefore = 0, RefineCoverageAfter = 0, SecondsRefine = 0;   // steep area fraction of the window
		// Refine stages: candidate poses (CPU), gates + cover lists, best-response rounds, placement-order replay.
		double SecondsRefineBuild = 0, SecondsRefineGates = 0, SecondsRefineSettle = 0, SecondsRefinePrune = 0;
		int32 RefineStatus[6] = {0, 0, 0, 0, 0, 0};                                    // final candidate records per EGateStatus (Pass includes unprobed ones)
		int64 RefineCoverEntries = 0;                                                  // cover pool entries used
		FString StopReason;
		TArray<FString> RoundLog;
	};

	// Published together after preprocessing. Workers read the previous snapshot but never mutate it.
	struct FPreparedTile
	{
		TSharedPtr<FTileTerrain,ESPMode::ThreadSafe> Terrain;
		TSharedPtr<FTileRules,ESPMode::ThreadSafe> Rules;
		FCriticalSection Lock;
	};

	class FTileRollout
	{
	public:
		~FTileRollout();
		/** Game thread. Field: (Extent+1)^2 vertex heights (row i at y = E/2 - i, column j at x = j - E/2). */
		bool Start(const TSharedPtr<FPackage, ESPMode::ThreadSafe>& InPackage, TArray<float> Field, int32 Extent, const TArray<FRolloutRock>& Neighbours,
			const FRolloutSettings& InSettings, FString& Error, TSharedPtr<FPreparedTile,ESPMode::ThreadSafe> Previous = nullptr);
		TSharedPtr<FPreparedTile,ESPMode::ThreadSafe> PreparedTile() const { return Prepared; }
		/** Any thread but the render thread: one blocking unit of work (setup, a batch of encoders, or one window). False once
		 *  the tile is finished or cancelled. Steps of one rollout must not overlap. */
		bool Step();
		bool IsDone() const { return Stage == EStage::Done; }
		/** Thread safe: the next Step() ends the rollout (stop reason "cancelled"). */
		void RequestCancel() { bCancel = true; SculptResumed->Trigger(); }
		void SetSculptPaused(bool bPaused);
		/** Thread safe progress for status lines: the current round and the new rocks placed so far. */
		int32 ProgressRound() const { return ProgressRoundValue; }
		int32 ProgressRocks() const { return ProgressRocksValue; }
		/** Game-thread consumer. With refinement disabled, each accepted core rock is available immediately. */
		bool DequeueRock(FRolloutRock& Out) { return AcceptedRocks.Dequeue(Out); }
		bool StreamsResults() const { return !Settings.bRefine; }
		/** Thread-safe diagnostic snapshot; never reads the worker's mutable arrays or Stats. */
		FString ProgressDescription() const;
		/** Rocks placed by this tile whose anchor lay inside the core when the walk ended (neighbours excluded), after refine. */
		TArray<FRolloutRock> NewRocks() const;
		/** Every rock on the canvas: neighbours that passed validation, then the new rocks. */
		const TArray<FRolloutRock>& AllRocks() const { return Rocks; }
		/** The tile's 1 m window field (see Start) and its side in metres. */
		const TArray<float>& Field() const { return Terrain ? Terrain->Field : PendingField; }
		int32 Extent() const { return FieldExtent; }

		FRolloutStats Stats;

	private:
		enum class EStage { Setup, Encoders, Windows, Refine, Done };
		enum class EProgress { Setup, Encoding, Policy, Repair, Scene, Refining, Done, Cancelled };
		struct FItem;
		struct FGpuState;
		struct FPolicyBuffers;
		bool InferWindow(int32 Window, TConstArrayView<FRow> Rows, bool bDecode, FPolicyBuffers& Buffers, float& Count, float& More);

		bool PrepareTerrain();
		TSharedPtr<FPreparedTile,ESPMode::ThreadSafe> Prepared;
		TArray<float> PendingField;
		int32 FieldExtent=0;
		void Setup();
		TArray<int32> CoverageWindows();
		void RunEncoders();
		void RunWindow(int32 Window);
		void FinishRound();
		/** The walk's new rocks in the core: ResultIndices, and Stage Refine or Done. */
		void FinishWalk();
		/** GPU local moves of the rocks in ResultIndices with the validated neighbours fixed (PDRefine). */
		void Refine();
		void AddRock(const FRolloutRock& Rock, const FRow& Row, int32 Class);
		bool IsClone(int32 Class, const FVector3d& Anchor, const FMatrix44d& R, int32 Geo) const;
		FIntVector FootprintLo(int32 Index) const { return FootLo[Index]; }
		void Footprint(const FRow& Row, int32 Geo, FIntVector& Lo, FIntVector& Hi) const;
		TArray<FGate> EvaluateScene(const TArray<FRow>& Poses);
		void RunGraph(TFunction<TFunction<void()>(FRDGBuilder&)> Build);

		TSharedPtr<FPackage, ESPMode::ThreadSafe> Package;
		TSharedPtr<FTileTerrain, ESPMode::ThreadSafe> Terrain;
		TSharedPtr<FTileRules, ESPMode::ThreadSafe> Rules;
		TSharedPtr<FGpuState, ESPMode::ThreadSafe> Gpu;
		FRolloutSettings Settings;
		EStage Stage = EStage::Setup;
		int32 Round = 0, NextWindow = 0, RoundAccepted = 0, Snapshot = 0;
		std::atomic<bool> bCancel{false};
		std::atomic<bool> bSculptPaused{false};
		FEventRef SculptResumed{EEventMode::ManualReset};
		bool WaitForWork();
		std::atomic<int32> ProgressRoundValue{0}, ProgressRocksValue{0};
		std::atomic<int32> ProgressWindowValue{0}, ProgressWindowsValue{0}, ProgressProposedValue{0}, ProgressRepairedValue{0};
		std::atomic<EProgress> ProgressPhase{EProgress::Setup};
		TQueue<FRolloutRock, EQueueMode::Spsc> AcceptedRocks;
		TArray<FRolloutRock> Rocks, PendingNeighbours;
		TArray<FRow> GpuRows;                       // the rocks as the kernels read them (same order as Rocks)
		TArray<int32> ResultIndices;                // NewRocks
		TArray<int32> RockClass;
		TArray<FIntVector> FootLo, FootHi;
		TArray<FRow> PendingSceneAdds;              // accepted rocks not yet added to the GPU placement context
		TMap<FIntVector, TArray<int32>> CloneCells[10];
		TArray<bool> WindowDirty;
		TBitArray<> EditableColumns;
		TArray<uint32> CoverageColumns;
		TArray<float> WindowCount, WindowMore;
		TArray<int32> Requested;

	};
}
