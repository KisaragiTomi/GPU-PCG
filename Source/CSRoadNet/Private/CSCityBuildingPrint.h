// A city building's dirty check on the GPU (CityEditGpu, wave 8 F8, 2026-11-23; CSCityGpuDirty.h, the user's ruling of 11-18: deciding and
// writing are the GPU's). What its facade write reads of the field, the facade cells (overhang, corner, building style) over its hull's box
// and a cell round it, is fingerprinted on the GPU (CSCityBuildingPrint.usf's BuildingPrintCS, LotsFieldTerms as the plots' tiles take it)
// into a table of its own, one lane, one slot:
//  - A change of the field over it (ACSCityFieldActor::GroundChanged) scans it, and the building is written again only when the scan finds
//    the fingerprint changed (a round of the city's writes later: nothing waits). The CPU no longer hashes the field's cells for it (HashBox).
//  - A write it was not asked for by a scan (an edit of the building, a load, a kit's meshes in) scans it too, only to store what the write
//    read: the next change is weighed against that. The scan's graph runs right after the write's own on the render thread, so both read the
//    same copy of the field.
//  - The fingerprint holds the cells the box reads, not only what is set in them: a box that moved is another fingerprint.
//  - Where it stands among the paths and the terraces (CSCity::FootprintSite: whether it can be built, ELotSite) is still the CPU's, compared
//    with the site of its last write: moving it to the GPU wants the paths and terraces in a GPU table of their own (the network's G2 has
//    them only for its own tiles). Wave 9.
// Test: City.BuildingDirtyGpu.
#pragma once

#include "CoreMinimal.h"
#include "CSCityGpuDirty.h"

class FRDGBuilder;

namespace CSCity
{
class FFacadeFieldGpu;

// The most a building's box reaches a side (cm), and how far from the frame's origin it may start: the pass's loops over its cells stop there.
inline constexpr double BuildingPrintMaxSide = 100000.0;

// What a scan of a building reads: the field's GPU copy (none: no field), and its hull's box (world cm).
struct FBuildingPrintInputs
{
	TSharedPtr<FFacadeFieldGpu> Field;
	FBox2D Box = FBox2D(ForceInit);
};

// A building's table: one lane, one slot.
TSharedRef<FGpuDirtyTable> MakeBuildingPrintTable();
// Starts a scan of the building's slot (In); Landed, if set, on the game thread once it is back: whether the fingerprint changed since the
// last scan stored one (a first scan, or a list that could not be read back, counts as changed).
void StartBuildingPrintScan(FGpuDirtyTable& Table, FBuildingPrintInputs&& In, TFunction<void(bool bChanged)> Landed);
}
