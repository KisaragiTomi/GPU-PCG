// CityEditGpu_Plan.md item 17 (CSCityLotsGpu.h, PaintedOnly; the user's ruling of 2026-12-14: no base where nothing is painted): a test that
// lays a decoupled base out with nothing painted and counts on its plots pins CSCity.LotsBasePaintedOnly to 0 for its scope (every cell laid
// out as before, a cell with nothing painted as fully dense). Tests of the rule itself set it to 1 (City.LotsBasePaintedOnly,
// City.BaseFromRoads).
#pragma once

#include "CSCityCVarPin.h"

class FCSCityLotsUnpaintedPin : public FCSCityCVarPin
{
public:
	FCSCityLotsUnpaintedPin() : FCSCityCVarPin(TEXT("CSCity.LotsBasePaintedOnly"), 0, TEXT("CityEditGpu_Plan.md item 17")) {}
};
