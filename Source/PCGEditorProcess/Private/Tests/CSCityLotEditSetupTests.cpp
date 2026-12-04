#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityBuildingActor.h"
#include "CSCityFieldActor.h"
#include "CSCityLotEditActor.h"
#include "CSCityLotEditSetup.h"
#include "Engine/Blueprint.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

// The plots' handles' Blueprint (CityLotEdit, CSCityLotEditSetup.h): it compiles; its buttons are functions in the ViewEdit category, Call In
// Editor (what the ViewEdit panel floats at the viewport's top left); ToggleHandles shows the handles and hides them again; CollectBuildings
// takes the buildings placed by hand into the GPU's manual building table.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotEditBlueprintTest, "PCGPlugins.PCGEditorProcess.CityLotEditBlueprint",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityLotEditBlueprintTest::RunTest(const FString& Parameters)
{
	UPackage* Package = GetTransientPackage();
	const FString Name = MakeUniqueObjectName(Package, UBlueprint::StaticClass(), TEXT("BP_CityLotEditTest")).ToString();
	UBlueprint* Blueprint = UCSCityLotEditSetup::BuildLotEditBlueprint(Package, Name);
	if (!TestNotNull(TEXT("built"), Blueprint)) return false;
	TestTrue(TEXT("compiled"), Blueprint->Status != BS_Error);
	UClass* Class = Blueprint->GeneratedClass;
	TMap<FName, UFunction*> Functions;
	for (const TPair<FName, FName>& Button : UCSCityLotEditSetup::Buttons())
	{
		UFunction* Function = Class ? Class->FindFunctionByName(Button.Key) : nullptr;
		if (!TestNotNull(FString::Printf(TEXT("its button %s"), *Button.Key.ToString()), Function)) return false;
		TestTrue(FString::Printf(TEXT("%s: Call In Editor"), *Button.Key.ToString()), Function->HasMetaData(TEXT("CallInEditor")));
		TestEqual(FString::Printf(TEXT("%s: in the ViewEdit category"), *Button.Key.ToString()), Function->GetMetaData(TEXT("Category")), FString(TEXT("ViewEdit")));
		Functions.Add(Button.Key, Function);
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	ACSCityLotEditActor* Tool = World ? World->SpawnActor<ACSCityLotEditActor>(Class) : nullptr;
	if (!TestNotNull(TEXT("placed"), Tool)) return false;
	UFunction* Toggle = Functions.FindRef(FName(TEXT("ToggleHandles")));
	UFunction* Collect = Functions.FindRef(FName(TEXT("CollectBuildings")));
	if (!TestNotNull(TEXT("toggle"), Toggle) || !TestNotNull(TEXT("collect"), Collect)) return false;
	TestFalse(TEXT("hidden at first"), Tool->bShowHandles);
	Tool->ProcessEvent(Toggle, nullptr);
	TestTrue(TEXT("pressed: shown"), Tool->bShowHandles);
	Tool->ProcessEvent(Toggle, nullptr);
	TestFalse(TEXT("pressed again: hidden"), Tool->bShowHandles);
	// Two buildings placed by hand: collected into the table, the actors gone.
	World->SpawnActor<ACSCityBuildingActor>(FVector(2000.0, 3000.0, 0.0), FRotator::ZeroRotator);
	World->SpawnActor<ACSCityBuildingActor>(FVector(-6000.0, 3000.0, 0.0), FRotator::ZeroRotator);
	Tool->ProcessEvent(Collect, nullptr);
	int32 Left = 0;
	for (ACSCityBuildingActor* Building : TActorRange<ACSCityBuildingActor>(World)) Left += IsValid(Building) ? 1 : 0;
	TestEqual(TEXT("collected: no building actor left"), Left, 0);
	const ACSCityFieldActor* Field = ACSCityFieldActor::Find(World);
	TestTrue(TEXT("collected: two manual buildings"), Field && Field->NumManualLots == 2);
	Blueprint->ClearFlags(RF_Standalone);
	return true;
}

#endif
