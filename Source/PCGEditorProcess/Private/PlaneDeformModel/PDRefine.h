// GPU local moves of a tile's rocks on RDG (Shaders/Private/PlaneDeformModel/PDRefine.usf; port of AutoregressiveSceneGen
// ds_layout_refine.Refiner). FTileRollout::Refine builds the candidate poses, PDRules AddRoofCover fills their records
// (gate status and cover list) and these passes move the rocks.
#pragma once

#include "CoreMinimal.h"
#include "RenderGraphResources.h"

class FRDGBuilder;

namespace PlaneDeformModel
{
	/** Persistent buffers of one refine. A candidate's record is its gate status, its cover list (offset, count) in Pool and
	 *  whether its horizontal distance was probed (status Pass means every other gate until then); the records live on the
	 *  GPU, written by AddRoofCover, AddUpdates and AddMarks. */
	struct FRefineBuffers
	{
		uint32 Rocks = 0, Slots = 0, Targets = 0;
		uint32 PoolCapacity = 0;                                                                   // entries of Pool
		TRefCountPtr<FRDGPooledBuffer> Status, CoverOffset, CoverCount, Checked, Pool, Cursor, Area, Current;
		TRefCountPtr<FRDGPooledBuffer> Totals, TargetCount, TargetOwner, Gains, BestGain, Choice, ClaimGain, ClaimRank, Counters, Pending;

		/** Allocates everything but the pool: each record starts as InStatus / InChecked with an empty cover, each rock at slot 0. */
		void Create(FRDGBuilder& Graph, TConstArrayView<int32> InStatus, TConstArrayView<uint32> InChecked, TConstArrayView<uint32> InArea);
		/** The pool with room for Capacity entries, keeping its first Used ones, and the cursor set to Used. */
		FRDGBufferRef PreparePool(FRDGBuilder& Graph, uint32 Used, uint32 Capacity);
		void SetCurrent(FRDGBuilder& Graph, TConstArrayView<uint32> InCurrent);
		/** Record updates, x: destination slot; y: source slot whose record it takes, or -1 for status z with an empty
		 *  cover. Every source is read before any destination is written. */
		void AddUpdates(FRDGBuilder& Graph, TConstArrayView<FIntVector4> Updates);
		/** Probe outcomes, x: slot, z: its status now; the records become checked. */
		void AddMarks(FRDGBuilder& Graph, TConstArrayView<FIntVector4> Marks);
		/** Cover area of every candidate from the current records. */
		void AddTotals(FRDGBuilder& Graph);
	};

	/** One round of parallel best responses. Counters: [0] rocks that moved, [1] rocks that proposed a move, [2] steep
	 *  area units covered before the round, [3] chosen candidates without a horizontal-distance probe (their slots in
	 *  Pending); nothing moves while [3] is not zero: probe them, AddMarks, and repeat the round with bRecount false.
	 *  MinGain: area units a move must add. */
	void AddRefineStep(FRDGBuilder& Graph, FRefineBuffers& Buffers, int32 MinGain, bool bRecount = true);
}
