// The network's plot settings as the details panel shows them (CSRoadNetworkActor.h, FCSCityLotSettings). Decoupled, the default
// (CSCity.LotsBaseDecoupled 1, CSCityLotsGpu.h), the base is the interior layer whatever bInterior says, so what lays it out (InteriorDepth,
// FieldAngle) is editable without that tick box; what only the coupled interior layer reads (InteriorReach, InteriorSlant) or the field's
// waves (FieldWave, FieldWavelength: CSCity.LotsFacingField 0 only) follows it.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSRoadNetworkActor.h"
#include "UObject/UnrealType.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotSettingsPanelTest, "PCGPlugins.CSRoadNet.City.LotSettingsPanel",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityLotSettingsPanelTest::RunTest(const FString& Parameters)
{
	const UScriptStruct* Struct = FCSCityLotSettings::StaticStruct();
	if (!TestNotNull(TEXT("FCSCityLotSettings"), Struct)) return false;
	auto Condition = [this, Struct](const TCHAR* Name, const TCHAR* Expected)
	{
		const FProperty* Property = Struct->FindPropertyByName(Name);
		if (!TestNotNull(Name, Property)) return;
		TestEqual(*FString::Printf(TEXT("%s: its edit condition"), Name), Property->GetMetaData(TEXT("EditCondition")), FString(Expected));
	};
	for (const TCHAR* Name : { TEXT("InteriorDepth"), TEXT("FieldAngle") }) Condition(Name, TEXT(""));
	for (const TCHAR* Name : { TEXT("InteriorReach"), TEXT("InteriorSlant"), TEXT("FieldWave"), TEXT("FieldWavelength") }) Condition(Name, TEXT("bInterior"));
	return true;
}

#endif
