// The field's four building maps (CityEditGpu wave 8 L8; CityEditGpu_Plan.md 6.11; ACSCityFieldActor): a byte each a 4 m cell, the four in one
// 32-bit word a cell, in pages of their own (64 m, 16 x 16 cells, 1 KB), kept on the GPU in a pool as the field's other layers are
// (CSCityFieldGpu.h: FBuildingMapsResident), which the brush and the box tools write (FieldDabCS, one byte of a word a dab) and the CPU's copy
// (the field's BuildingPages) follows by readback, once a stroke. That copy is for saving, undo and the map only: no CPU code reads the maps to
// lay out or build anything (the user's rulings of 2026-11-06 and 11-23); the plots' passes read a copy of the pool (FBuildingMapsGpu:
// CSCityLotsLayout.usf, CSCityLots.usf; the city streets' scan, CSCityStreetLots.usf).
//
// A cell's word (0 in a byte: not painted there; the plots then go by the network's settings, or by its seed). CityEditGpu_Plan.md item 17 (the
// user's ruling of 2026-12-14; CSCityLotsGpu.h, PaintedOnly): a cell with all four 0 has no decoupled base over it, the base lying only where
// something is painted.
//  - byte 0, density: the share of a plot's frontage its building takes, in % (1..100); or no-build (BuildingNoBuild; CityEditGpu wave 12 D3,
//    the user's answer 11: a value of its own, painted with the brush's Shift or a box), which the facing layer (CSCity.LotsFacingField,
//    CSCityLotsLayoutGpu.h) builds nothing over and the layout without it takes for a whole plot's width;
//  - byte 1, size: a plot's frontage (m, 1..255);
//  - byte 2, storeys (1..255);
//  - byte 3, facing: the way a building's front faces, (b - 1) * 360 / 255 degrees of UE yaw (0 = +X, 90 = +Y).
// What each does is the plots' (CSCityLotsLayoutGpu.h: density, size and facing, as the base is laid out; CSCityLotsGpu.h: storeys, as each plot
// is derived) and the city streets' (CSCityStreetLotsGpu.h: storeys, and density's no-build alone, under each plot as laid out; CityEditGpu
// wave 13 S). Painting one never changes another's byte (a dab writes its byte's mask), and taking one off writes 0 there.
#pragma once

#include "CoreMinimal.h"
#include "CSCityFieldGpu.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"

class FRDGBuilder;
struct FCSCityBuildingPage;
enum class ECSCityFieldChannel : uint8;

namespace CSCity
{
// The four maps, in the order of their bytes in a cell's word.
enum class EBuildingMap : uint8 { Density, Size, Storeys, Facing };
inline constexpr int32 NumBuildingMaps = 4;
inline constexpr int32 BuildingPageCells = 16;
inline constexpr int32 BuildingPageWords = BuildingPageCells * BuildingPageCells;

// The density map's no-build byte (above): what a density below 0 is kept as, and what it gives back (-1).
inline constexpr uint8 BuildingNoBuild = 255;

// The map a channel paints; false for the field's other channels.
bool BuildingMapOf(ECSCityFieldChannel Channel, EBuildingMap& OutMap);
// A value as its map keeps it (density in %, below 0 no-build; size in m, storeys, facing in degrees; 0 or not a number, a size or storeys
// below 0, a facing below 0: 0, taken off), and back.
uint8 BuildingMapByte(EBuildingMap Map, double Value);
double BuildingMapValue(EBuildingMap Map, uint8 Byte);
// What a map's byte looks like on the map: density green (sparse) to red (dense), no-build dark grey, size pale to deep blue (6 to 64 m),
// storeys yellow to purple (1 to 40), facing a hue round the wheel; nothing painted (0), nothing drawn. The building bitmap's storeys and
// no-build are drawn in the same (CSCityFieldBuildingBitmap.cpp).
FColor BuildingMapColor(EBuildingMap Map, uint8 Byte);

// A copy (as FPropFieldGpu, CSCityFieldProps.h): made on the game thread with its box, its buffers set on the render thread by its upload.
class FBuildingMapsGpu
{
public:
	TRefCountPtr<FRDGPooledBuffer> Table;
	// The pool's words: a cell a word, 256 a slot, row by row.
	TRefCountPtr<FRDGPooledBuffer> Cells;
	FIntPoint FirstPage = FIntPoint::ZeroValue;
	FIntPoint TableSize = FIntPoint::ZeroValue;
};

// The maps as a pass binds them (with none, one-element buffers that are never read: On 0).
struct FBuildingMapsBinding
{
	FRDGBufferSRVRef Table = nullptr;
	FRDGBufferSRVRef Cells = nullptr;
	// First page x, y; table size x, y.
	FIntVector4 Box = FIntVector4(0, 0, 0, 0);
	uint32 On = 0;
};
// Render thread, in the graph of the pass that reads it.
FBuildingMapsBinding BindBuildingMaps(FRDGBuilder& GraphBuilder, const FBuildingMapsGpu* Maps);

// The maps on the GPU, on the game thread (as FPropResident).
class FBuildingMapsResident
{
public:
	FBuildingMapsResident();
	FPagePool Pool;
	// The CPU copy of a page changed (a load, an undo, a clear; or the page went), or of every page: written again from it (or its entry
	// dropped) at the next copy, or before the next stroke builds on it (Sync).
	void Touch(const FIntPoint& Page) { Dirty.Add(Page); }
	void TouchAll() { bAll = true; }
	bool HasCpuChanges() const { return bAll || Dirty.Num() > 0; }
	void Republish() { bPublish = true; }
	// What changed on the CPU written into the pool (Pages: the CPU's copy, which must have caught up with the GPU), without a copy.
	void Sync(const TMap<FIntPoint, FCSCityBuildingPage>& Pages);
	// The copy of the pages as they are: the last one while a stroke is on or nothing changed. Null with no page.
	TSharedPtr<FBuildingMapsGpu> Update(const TMap<FIntPoint, FCSCityBuildingPage>& Pages);
	// What the last copy made took, for tests (as FFieldResident's).
	int32 LastWritten = 0;
	bool bLastNewPool = false;
	int32 Capacity = 0;

private:
	TSharedPtr<FBuildingMapsGpu> Latest;
	TSet<FIntPoint> Dirty;
	bool bAll = true;
	bool bPublish = false;
};

// Tests: a copy read back (it waits for the GPU), each page's words by page, row by row.
TMap<FIntPoint, TArray<uint32>> ReadBuildingMapsForTest(const TSharedPtr<FBuildingMapsGpu>& Maps);
}
