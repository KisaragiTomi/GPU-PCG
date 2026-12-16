// A console variable a test pins for its scope: set by code, read back (one set with a higher priority, as the console's, does not hold: the
// test is to be skipped with a warning), put back after. The named pins: CSCityLotsUnpaintedPin.h, CSCityGroundEnclosedPin.h.
#pragma once

#include "CoreMinimal.h"
#include "HAL/IConsoleManager.h"
#include "Misc/AutomationTest.h"

class FCSCityCVarPin
{
public:
	// Why: where the rule the value stands for is written, for the warning.
	FCSCityCVarPin(const TCHAR* InName, int32 InValue, const TCHAR* InWhy)
		: Var(IConsoleManager::Get().FindConsoleVariable(InName))
		, Name(InName)
		, Value(InValue)
		, Why(InWhy)
	{
		if (!Var) return;
		Was = Var->GetInt();
		Var->Set(Value, ECVF_SetByCode);
	}
	~FCSCityCVarPin()
	{
		if (Var) Var->Set(Was, ECVF_SetByCode);
	}
	FCSCityCVarPin(const FCSCityCVarPin&) = delete;
	FCSCityCVarPin& operator=(const FCSCityCVarPin&) = delete;

	// Whether the variable is there (else an error) and holds the value (else a warning); false: the test is to be skipped.
	bool Holds(FAutomationTestBase& Test) const
	{
		if (!Var)
		{
			Test.AddError(FString::Printf(TEXT("%s is missing"), Name));
			return false;
		}
		if (Var->GetInt() == Value) return true;
		Test.AddWarning(FString::Printf(TEXT("%s does not hold %d (set with a higher priority): skipped (%s)"), Name, Value, Why));
		return false;
	}

private:
	IConsoleVariable* Var = nullptr;
	const TCHAR* Name = nullptr;
	int32 Value = 0;
	const TCHAR* Why = nullptr;
	int32 Was = 0;
};
