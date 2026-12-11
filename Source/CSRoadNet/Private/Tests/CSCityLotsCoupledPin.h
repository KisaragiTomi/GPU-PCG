// CityEditGpu wave 12 D2 (Saved/CityEditGpu_Wave12/D/design.md 9.3): a test that counts a network's plots, compares their ids or compares
// the base bit for bit as the base coupled to the roads lays it out pins the switches of package D that change the base to 0 for its scope
// (CSCity.LotsBaseDecoupled; CSCity.LotsFacingField, D3's facing layer in place of the interior layer's waves): set by code, read back (one set
// with a higher priority, as the console's, does not hold: the test is skipped with a warning), put back after. CSCity.LotsSeatInDerive is not
// pinned: these tests pass with it on (wave 12, run w12b).
#pragma once

#include "CoreMinimal.h"
#include "HAL/IConsoleManager.h"
#include "Misc/AutomationTest.h"

class FCSCityLotsCoupledPin
{
public:
	FCSCityLotsCoupledPin()
	{
		for (const TCHAR* Name : { TEXT("CSCity.LotsBaseDecoupled"), TEXT("CSCity.LotsFacingField") })
		{
			IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Name);
			if (!Var) continue;
			Pins.Add({ Name, Var, Var->GetInt() });
			Var->Set(0, ECVF_SetByCode);
		}
	}
	~FCSCityLotsCoupledPin()
	{
		for (const FPin& Pin : Pins) Pin.Var->Set(Pin.Was, ECVF_SetByCode);
	}
	FCSCityLotsCoupledPin(const FCSCityLotsCoupledPin&) = delete;
	FCSCityLotsCoupledPin& operator=(const FCSCityLotsCoupledPin&) = delete;

	// Whether every switch holds 0; else a warning on Test, which is to be skipped.
	bool Holds(FAutomationTestBase& Test) const
	{
		for (const FPin& Pin : Pins)
		{
			if (Pin.Var->GetInt() == 0) continue;
			Test.AddWarning(FString::Printf(TEXT("%s does not hold 0 (set with a higher priority): skipped (Saved/CityEditGpu_Wave12/D/design.md 9.3)"), Pin.Name));
			return false;
		}
		return true;
	}

private:
	struct FPin
	{
		const TCHAR* Name = nullptr;
		IConsoleVariable* Var = nullptr;
		int32 Was = 0;
	};
	TArray<FPin, TInlineAllocator<2>> Pins;
};
