// The field's building bitmap (CityBitmapLayout_Plan.md step 3; the user's 2026-12-17 「可以」: the new layer first, the four building maps working
// as ever): a building's storeys a 1 m cell, drawn as its footprint. A byte a cell (0 nothing, 1..254 storeys, 255 no-build), in pages of 64 m
// (64 x 64 cells, 4 KB) as the field's other layers are, kept on the GPU in a pool of its own (FBuildingBitmapResident), which the brush and the
// box tools write (FieldDabCS, four cells a word) and the CPU's copy (the field's BitmapPages) follows by readback, once a stroke: for saving, undo
// and the map only.
//
// Nothing reads it yet: the plots are still laid out from the four building maps (CSCityFieldBuildingMaps.h), so a stroke on it tells nothing
// that stands there (no Changed), and the buildings stay bit for bit as they were. Step 4 makes the lots of it (CityBitmapLayout_Plan.md §4), and
// then takes the maps' density and size and their 4 m storeys away.
#pragma once

#include "CoreMinimal.h"
#include "CSCityFieldGpu.h"

struct FCSCityBitmapPage;

namespace CSCity
{
inline constexpr double BitmapCellCm = 100.0;
inline constexpr int32 BitmapPageCells = 64;
inline constexpr int32 BitmapPageBytes = BitmapPageCells * BitmapPageCells;
// A cell's byte (above): the most storeys, and no-build.
inline constexpr uint8 BitmapMostStoreys = 254;
inline constexpr uint8 BitmapNoBuild = 255;

// A value as a cell keeps it: storeys 1..254 (more held to 254, a fraction rounded); below 0, no-build; 0 or not a number, taken off (0). And
// back: the storeys, 0 for nothing, -1 for no-build.
uint8 BuildingBitmapByte(double Value);
int32 BuildingBitmapValue(uint8 Byte);

// The bitmap on the GPU, on the game thread (as FBuildingMapsResident; no copy for passes to bind yet, none reading it).
class FBuildingBitmapResident
{
public:
	FBuildingBitmapResident();
	FPagePool Pool;
	// The CPU copy of a page changed (a page emptied and dropped), or of every page (a load, an undo, a clear): written again from it (or its
	// entry dropped) before the next stroke builds on it (Sync).
	void Touch(const FIntPoint& Page) { Dirty.Add(Page); }
	void TouchAll() { bAll = true; }
	bool HasCpuChanges() const { return bAll || Dirty.Num() > 0; }
	// What changed on the CPU written into the pool (Pages: the CPU's copy, which must have caught up with the GPU).
	void Sync(const TMap<FIntPoint, FCSCityBitmapPage>& Pages);

private:
	TSet<FIntPoint> Dirty;
	bool bAll = true;
};

// Tests: the pool's pages read back (it waits for the GPU), each page's bytes row by row. The caller syncs the pool first.
TMap<FIntPoint, TArray<uint8>> ReadBuildingBitmapForTest(const FBuildingBitmapResident& Resident);
}
