// CityEditGpu_Plan.md item 17 (CSCityLotsGpu.h, PaintedOnly; the user's ruling of 2026-12-14: no base where nothing is painted): a test that
// lays a decoupled base out with nothing painted and counts on its plots pins CSCity.LotsBasePaintedOnly to 0 for its scope (every cell laid
// out as before, a cell with nothing painted as fully dense): set by code, read back (one set with a higher priority, as the console's, does
// not hold: the test is skipped with a warning), put back after. Tests of the rule itself set it to 1 (City.LotsBasePaintedOnly,
// City.BaseFromRoads).
#pragma once

#include "CoreMinimal.h"
#include "HAL/IConsoleManager.h"
#include "Misc/AutomationTest.h"

class FCSCityLotsUnpaintedPin
{
public:
	FCSCityLotsUnpaintedPin()
		: Var(IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.LotsBasePaintedOnly")))
	{
		if (!Var) return;
		Was = Var->GetInt();
		Var->Set(0, ECVF_SetByCode);
	}
	~FCSCityLotsUnpaintedPin()
	{
		if (Var) Var->Set(Was, ECVF_SetByCode);
	}
	FCSCityLotsUnpaintedPin(const FCSCityLotsUnpaintedPin&) = delete;
	FCSCityLotsUnpaintedPin& operator=(const FCSCityLotsUnpaintedPin&) = delete;

	// Whether the switch is there (else an error) and holds 0 (else a warning); false: the test is to be skipped.
	bool Holds(FAutomationTestBase& Test) const
	{
		if (!Var)
		{
			Test.AddError(TEXT("CSCity.LotsBasePaintedOnly is missing"));
			return false;
		}
		if (Var->GetInt() == 0) return true;
		Test.AddWarning(TEXT("CSCity.LotsBasePaintedOnly does not hold 0 (set with a higher priority): skipped (CityEditGpu_Plan.md item 17)"));
		return false;
	}

private:
	IConsoleVariable* Var = nullptr;
	int32 Was = 0;
};
