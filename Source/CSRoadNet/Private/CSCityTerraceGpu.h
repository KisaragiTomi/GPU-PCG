// The field's terrace layer kept on the GPU (CityEditGpu A1, G1; ACSCityFieldActor::GpuTerraces, CSCityTerrace.h): its 64 m pages of 0.5 m
// cells in slots of a pool (CSCityFieldGpu.h), behind a page table, as the field's 4 m layer is. The ground's passes read a copy
// (CSCityGroundQuery.ush's GroundTerraceLevel) within each tile's window of cells, in place of a copy of those cells uploaded with every
// tile.
//
// A copy's entry is 0 for no page, TerraceUniformEntry and the level for a page all one level, else 1 + the page's slot in the pool. What the
// pool keeps of each page is its cells as painted: the brush and the boxes write them there (G1, G4), an edit on the CPU, an undo or a load
// writes them from the CPU's copy, and a stroke's come back to the CPU by readback, once at its end (G4). A copy is the cells as TerraceAt
// has them: where cutting the outlines' sharp corners square moved cells (CSCityTerrace.h), the page as the ground reads it has a slot of
// its own, written from the CPU's copy with those cells moved; every other page is read as painted. CityEditGpu B4 (wave 5 X): the outlines
// are worked out on the GPU from a copy of the painted pages alone (PaintedCopy; CSCityTerraceTilesGpu.h), and the cells they move come back
// with them, from which the squared pages are written as before (writing them on the GPU straight from the run is not done).
#pragma once

#include "CoreMinimal.h"
#include "CSCityFieldGpu.h"
#include "CSCityTerrace.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"

struct FCSCityTerracePage;
class FRDGBuilder;

namespace CSCity
{
// A page's cells, and the uint32 words they take two to a word (the shader's TERRACE_PAGE_SIZE).
inline constexpr int32 TerracePageSize = TerracePageCells * TerracePageCells;
inline constexpr int32 TerracePageWords = TerracePageSize / 2;
// A table entry of a page all one level: this bit, and the level in the low 16 (the shader's TERRACE_PAGE_UNIFORM).
inline constexpr uint32 TerraceUniformEntry = 0x80000000u;

// One copy (above): made on the game thread with its box, its buffers set on the render thread by its upload; only the render thread looks
// at them.
class FTerraceFieldGpu
{
public:
	TRefCountPtr<FRDGPooledBuffer> Table;
	// Null where every page is all one level.
	TRefCountPtr<FRDGPooledBuffer> Pool;
	FIntPoint FirstPage = FIntPoint::ZeroValue;
	FIntPoint TableSize = FIntPoint::ZeroValue;
};

// A copy as a pass binds it (with none, one-element buffers and no pages: every cell reads as no terrace).
struct FTerraceBinding
{
	FRDGBufferSRVRef Table = nullptr;
	FRDGBufferSRVRef Pool = nullptr;
	// First page x, y; table size x, y.
	FIntVector4 Pages = FIntVector4(0, 0, 0, 0);
};
FTerraceBinding BindTerraces(FRDGBuilder& GraphBuilder, const FTerraceFieldGpu* Terraces);

// A field's terraces on the GPU, on the game thread (above).
class FTerraceResident
{
public:
	FTerraceResident();
	// The pages as painted.
	FPagePool Pool;
	// A page's painted cells changed on the CPU (an edit there, not a stroke; or the page went), or every page's (a load, an undo, a clear):
	// written again from the CPU's copy (or its entry dropped) at the next copy, or before the next stroke builds on it (Sync).
	void Touch(const FIntPoint& Page) { Dirty.Add(Page); }
	void TouchAll() { bAll = true; }
	bool HasCpuChanges() const { return bAll || Dirty.Num() > 0; }
	// The cells squaring moved changed on a page: the page as the ground reads it written again.
	void TouchMoved(const FIntPoint& Page) { MovedDirty.Add(Page); }
	// Pages a stroke wrote (their entries now the stroke's), or pages dropped on the CPU: the next copy sees to them.
	void Restroked(const TArray<FIntPoint>& Pages);
	void Republish() { bPublish = true; }
	// A dab of a stroke on the painted pages, or a box (CSCityFieldGpu.h): whether it wrote; the pages it reached.
	bool Dab(const FPageDab& InDab, TArray<FIntPoint>* OutReached = nullptr) { return Pool.Dab(InDab, &Moved, OutReached); }
	// What changed on the CPU written into the pool as painted (Pages: the CPU's copy, which must have caught up with the GPU), without a
	// copy: a stroke's first dab does it, so that the stroke builds on it.
	void Sync(const TMap<FIntPoint, FCSCityTerracePage>& Pages);
	// The copy of the pages as they are now: Pages as painted (the CPU's copy, which must have caught up with the GPU), Squared the cells
	// squaring moved, by page. The last one while a stroke is on or nothing changed. Null with no page.
	TSharedPtr<FTerraceFieldGpu> Update(const TMap<FIntPoint, FCSCityTerracePage>& Pages, const TMap<FIntPoint, TMap<FIntPoint, int16>>& Squared);
	// CityEditGpu B4 (wave 5 X): a copy of the pages as painted, no squared page over them (what the GPU works the outlines out from): the
	// pool's entries, and a stroke's slots over its pages' while one is on; held as Update's copies are (its slots never written while it is
	// kept). Write what changed on the CPU first (Sync). Null with no page.
	TSharedPtr<FTerraceFieldGpu> PaintedCopy();

	// What the last copy made took, for tests: pages given slots of their own since the one before (by a stroke or written from the CPU),
	// whether the pool grew, and the pool's slots.
	int32 LastWritten = 0;
	bool bLastNewPool = false;
	int32 Capacity = 0;

private:
	TSharedPtr<FTerraceFieldGpu> Latest;
	// The pages with cells squaring moved: their entries as the ground reads them, over the painted ones.
	TMap<FIntPoint, uint32> Moved;
	TSet<FIntPoint> Dirty;
	TSet<FIntPoint> MovedDirty;
	bool bAll = true;
	// Sync wrote every painted page: every page with moved cells written again too.
	bool bMovedAll = false;
	bool bPublish = false;
};

// A page's cells as TerraceAt has them, row by row into Out (TerracePageSize of them): as painted (none without Page), then the cells squaring
// moved (Squared, may be null). True when they are all one level (OutLevel).
bool TerracePageCellsOf(const FCSCityTerracePage* Page, const TMap<FIntPoint, int16>* Squared, int16* Out, int16& OutLevel);

// Tests: a copy read back (it waits for the GPU), each page's cells by page, row by row; pages with no entry left out.
TMap<FIntPoint, TArray<int16>> ReadTerracesForTest(const TSharedPtr<FTerraceFieldGpu>& Terraces);
}
