// A city building's dirty check and site on the GPU (CityEditGpu, wave 8 F8, 2026-11-23; wave 9 F8, 2026-11-25; CSCityGpuDirty.h, the user's
// ruling of 11-18: deciding and writing are the GPU's). What its facade write reads, fingerprinted on the GPU (CSCityBuildingPrint.usf's
// BuildingPrintCS) into a table of its own, two lanes, one slot:
//  - Lane 0: the facade cells (overhang, corner, building style) over its hull's box and a cell round it (LotsFieldTerms, as the plots'
//    tiles take them). The fingerprint holds the cells the box reads, not only what is set in them: a box that moved is another fingerprint.
//  - Lane 1: whether it can be built where it stands among the paths and the terraces (CSCitySiteGpu.h's rule, CSCitySite.ush), sited on
//    the GPU against the paths near it and the field's terrace copy. A scan may bring a second outline, which the paths are kept off in
//    its hull's stead: a building placed by hand widened to its kit's least size (CityEditGpu wave 12 W2) keeps the paths off its outline
//    as drawn (the user's 2026-12-11: 「手放楼放大后压到小路时 让它压上去就行」), its widened hull still off a terrace's side. Only whether: where it is built it stands where it is put, on a
//    terrace too, so a move from the ground onto a terrace writes nothing. The site itself comes back as the scan's payload (a verdict: none,
//    the ground, a terrace and its top) and nothing else of what the scan read: the CPU reads no terrace and no path for it.
// Every write of the building follows a scan of it (ACSCityBuildingActor):
//  - An edit of the building (Rebuild: its construction script, a move, an undo, a load) scans it, and it is written when the scan is back,
//    whatever the scan found: the scan has stored what that write reads. A scan of an edit that another followed is let go: that one writes.
//  - A change of the field, a path or a terrace over it (ACSCityFieldActor::GroundChanged) scans it, and it is written again only when the
//    scan finds a lane changed (a round of the city's writes later: nothing waits). The CPU neither hashes the field's cells for it nor
//    sites it.
// The write reads the field when it is made, after the scan's graph: a change in between is a change the next scan finds.
// Tests: City.BuildingDirtyGpu, City.BuildingSiteGpu, City.SiteGpu.
#pragma once

#include "CoreMinimal.h"
#include "CSCityGpuDirty.h"
#include "CSCityGround.h"

class UWorld;

namespace CSCity
{
// The most a building's box reaches a side (cm), and how far from the frame's origin it may start: the pass's loops over its cells stop there.
inline constexpr double BuildingPrintMaxSide = 100000.0;

// What a scan of a building came to.
struct FBuildingPrintResult
{
	// A lane changed since the scan before stored one (a first scan, or a list that could not be read back, counts as changed).
	bool bChanged = true;
	// The list came back.
	bool bRead = false;
	// Where it stands came back: with a change only (the list holds only what changed), so without one it stands as the scan before found.
	bool bSite = false;
	// Where it stands: whether it can be built, and the top of the terrace it is wholly on.
	ELotSite Site = ELotSite::Ground;
	double Top = 0.0;
};

// A building's table: two lanes, one slot.
TSharedRef<FGpuDirtyTable> MakeBuildingPrintTable();
// Starts a scan of a building's slot in World: its hull (world cm, convex, counter-clockwise; past SiteMaxCorners, its box), the field's copy
// and the paths and terraces about it as they are now. Landed on the game thread once it is back. Second (as Hull; none, or fewer than three
// corners: its hull): the outline the paths are kept off.
void StartBuildingPrintScan(FGpuDirtyTable& Table, const UWorld* World, const TArray<FVector2D>& Hull, TFunction<void(const FBuildingPrintResult&)> Landed,
	const TArray<FVector2D>& Second = TArray<FVector2D>());
// CityLotEdit: one scan of several buildings of one table (the field's manual buildings, CSCityManualLots.h), each by its key (its slot, taken
// the first time), hull and second outline (Seconds by index; past its end, none), as StartBuildingPrintScan's; Landed gets a result each,
// in Keys' order. BuildingPrintMaxBatch a scan at most: past that, several scans, each landing on its own.
inline constexpr int32 BuildingPrintMaxBatch = 65535;
void StartBuildingPrintScans(FGpuDirtyTable& Table, const UWorld* World, TConstArrayView<FIntPoint> Keys, TConstArrayView<TArray<FVector2D>> Hulls,
	TFunction<void(TConstArrayView<FIntPoint>, TArray<FBuildingPrintResult>&&)> Landed, TConstArrayView<TArray<FVector2D>> Seconds = {});
// Tests: hulls (world cm) scanned as in a scan of each, in a table of their own (a first scan: each changed), waiting for them; a result each.
// Seconds: their second outlines, by index (as StartBuildingPrintScans').
TArray<FBuildingPrintResult> BuildingPrintsForTest(const UWorld* World, const TArray<TArray<FVector2D>>& Hulls,
	const TArray<TArray<FVector2D>>& Seconds = TArray<TArray<FVector2D>>());
}
