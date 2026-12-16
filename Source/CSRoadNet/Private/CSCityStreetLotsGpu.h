// A street's plots laid out, sited and fingerprinted on the GPU, one scan a layout (CityEditGpu wave 9 F8; ACSCityStreetActor; the user's
// rulings of 2026-11-06 and 11-18: a building's logic and the dirty checks are the GPU's, the CPU hashes nothing and compares nothing). The
// scan's graph (a GPU dirty scan, CSCityGpuDirty.h: one slot, four lanes):
//  - L8's layout of the street's one anchor (CSCityLotsLayoutGpu.h's PackLotsLayout and AddLotsLayoutPasses, as CSCity::LayoutLots lays out:
//    with bFill, its sides, its setback), its Place the network's with no terrain (the street's own heights), no plot left vacant there (the
//    street draws its own open plots when they are back, its Overrides first).
//  - Each plot sited (CSCitySiteGpu.h's rule, CSCitySite.ush, on its Width x Depth rectangle) among the paths near the street and the field's
//    terraces, after the layout: a plot left out over a path or across a terrace's side made its neighbours give way all the same, so a
//    small gap may be left beside it (as the network's base, CityEditGpu_Plan.md 3.3; the user's default of 2026-11-25).
//  - The field's building maps (CityEditGpu wave 13 S; CSCityFieldBuildingMaps.h; Maps, none with CSCity.StreetBuildingMaps 0), read under
//    each plot built on, its Width x Depth rectangle's 4 m cells: the storeys painted there, by the batch plots' rule (CSCityLotsStoreys.ush),
//    and whether any of them is painted no-build (FStreetPlot). The layout never reads them (wave 13 S's option a: density 1..100 %, size and
//    facing are not read, a street's frontage, gaps and depths being its own settings), so its slots, ids and Overrides stay where they are
//    whatever is painted.
//  - The street's fingerprint (CSCityStreetLots.usf), four lanes summed over its plots: Plots, each plot's base row and site (what the
//    street reserves and what its buildings are made of); Cells, the field's facade cells under each plot built on and, with air blocks,
//    over the street between its building lines (Bands); Inputs, Inputs' rows (what the writes read that the plots do not show: the kits'
//    tables, the street's origin; with air blocks, the reserved plots they keep off, as the layout packed them) and, with air blocks, the
//    roads they keep off near each band as the road map has them (AirRoads; CityEditGpu wave 13 C13, in place of the roads' rows); Maps, each plot
//    built on's verdict of the building maps where they give one (apart from Plots: a verdict changes a building, not the ground the street
//    keeps, so nothing after the street follows it).
//  - Back with the list (which lanes changed, the plots built on and those the site left out), every address's row, site and verdict and the
//    layout's counts (the scan's Extra): the plots, which the street takes only when its plots or maps lane changed or it was edited.
//  - Which slot each plot is (the street's Overrides are by slot): its address in the layout, the anchor's right side's room of slots and then
//    its left side's (CSCityLotsLayout.usf's LayoutSlotsCS writes them so), checked against the plot's id (LotId of the anchor, the slot and
//    the side): a plot whose id is not its address's (the layout's addresses laid out otherwise) has no slot, and is told of.
// Numbers: an address is 144 B back, 24 B of terms (32 B with AirRoads) and a 4 B verdict; a street has at most 8192 slots a side
// (StreetMaxAddresses).
// Tests: City.StreetGpu, City.Street, City.StreetOnRoad, City.GroundRulesEveryBuilding, City.StreetMaps*.
#pragma once

#include "CoreMinimal.h"
#include "CSCityGpuDirty.h"
#include "CSCityGround.h"
#include "CSCityLayout.h"
#include "CSCityLotsLayoutGpu.h"
#include "CSCitySiteGpu.h"

namespace CSCity
{
class FBuildingMapsGpu;
class FFacadeFieldGpu;

// The shader's STREET_MAX_ADDRESSES, STREET_MAX_BANDS, STREET_MAX_INPUTS: past them, left out.
inline constexpr int32 StreetMaxAddresses = 16384;
inline constexpr int32 StreetMaxBands = 4096;
inline constexpr int32 StreetMaxInputs = 65536;
// The lanes, as the scan's masks have them.
inline constexpr uint32 StreetLanePlots = 1u << 0;
inline constexpr uint32 StreetLaneCells = 1u << 1;
inline constexpr uint32 StreetLaneInputs = 1u << 2;
inline constexpr uint32 StreetLaneMaps = 1u << 3;
inline constexpr uint32 StreetLanes = StreetLanePlots | StreetLaneCells | StreetLaneInputs | StreetLaneMaps;

// What a scan of a street reads (made on the game thread): its layout's inputs (PackLotsLayout's, framed at their Origin), the paths and
// terraces it is sited among (framed the same), the field's copy and its building maps' (null: none read, every verdict 0), the inputs
// lane's rows, the bands' boxes (frame cm: min, max).
struct FStreetLotsRequest
{
	TSharedPtr<FLotsLayoutInputs> Layout;
	// The layout's one anchor's id: what each plot's slot is checked against (LotId).
	uint64 AnchorId = 0;
	FSiteGpuInputs Site;
	TSharedPtr<FFacadeFieldGpu> Field;
	TSharedPtr<FBuildingMapsGpu> Maps;
	TArray<FUintVector4> Inputs;
	TArray<FVector4f> Bands;
	// CityEditGpu wave 13 C13: with air blocks, the roads they keep off as the road map has them near each band, a term of the inputs lane
	// each (CSCityStreetLots.usf's StreetAirRoads; its STREET_AIR_ROADS 1 permutation): the map and its Clearance table (null: none read), the
	// street's own road as its air blocks' run takes it (its anchor's group, else its id: none of its records is read) and JunctionMargin (cm).
	TSharedPtr<const FLotsLayoutRoadMap> AirRoads;
	uint64 AirGroup = 0;
	double AirMargin = 0.0;
};

// A plot back, where it stands (the site's Ground or Terrace: those it leaves out do not come back), and which slot it is: its side
// (right, looking along the anchor) and its index along that side from the anchor's start, as LotId has them (INDEX_NONE: not told).
// The building maps' verdict on it: the storeys painted under it (0: none), and whether a cell under it is painted no-build.
struct FStreetPlot
{
	FLot Lot;
	ELotSite Site = ELotSite::Ground;
	double Top = 0.0;
	bool bRight = true;
	int32 Slot = INDEX_NONE;
	int32 PaintedStoreys = 0;
	bool bNoBuild = false;
};

// What a scan of a street came to.
struct FStreetLotsResult
{
	// The lanes that changed since the scan before stored them (a first scan, or a list not read back: all).
	uint32 Mask = StreetLanes;
	bool bRead = false;
	// The plots came back (sorted by id): what the layout made of each address, less those the site left out (SiteLeftOut).
	bool bPlotsRead = false;
	TArray<FStreetPlot> Plots;
	int32 SiteLeftOut = 0;
	FLotsLayoutStats Stats;
};

// A street's table: four lanes, one slot.
TSharedRef<FGpuDirtyTable> MakeStreetLotsTable();
// Starts a scan of a street's slot (Request); Landed on the game thread once it is back.
void StartStreetLotsScan(FGpuDirtyTable& Table, FStreetLotsRequest&& Request, TFunction<void(FStreetLotsResult&&)> Landed);
}
