#include "CSCityLotEditSetup.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "CSCityLotEditActor.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "K2Node_CallFunction.h"
#include "K2Node_FunctionEntry.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/PackageName.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"

DEFINE_LOG_CATEGORY_STATIC(LogCSCityLotEditSetup, Log, All);

namespace
{
// The button's category (the ViewEdit panel's).
const TCHAR* CSCityLotEditSetup_Category = TEXT("ViewEdit");
}

TArray<TPair<FName, FName>> UCSCityLotEditSetup::Buttons()
{
	return {
		{ FName(TEXT("ToggleHandles")), GET_FUNCTION_NAME_CHECKED(ACSCityLotEditActor, ToggleLotHandles) },
		{ FName(TEXT("CollectBuildings")), GET_FUNCTION_NAME_CHECKED(ACSCityLotEditActor, CollectBuildingActors) },
	};
}

UBlueprint* UCSCityLotEditSetup::BuildLotEditBlueprint(UPackage* Package, const FString& AssetName)
{
	if (!Package) return nullptr;
	UClass* Parent = ACSCityLotEditActor::StaticClass();
	UBlueprint* Blueprint = FindObject<UBlueprint>(Package, *AssetName);
	if (Blueprint && Blueprint->ParentClass != Parent)
	{
		UE_LOG(LogCSCityLotEditSetup, Warning, TEXT("%s.%s is not of %s; replacing it"), *Package->GetName(), *AssetName, *Parent->GetName());
		Blueprint->Rename(nullptr, GetTransientPackage(), REN_DontCreateRedirectors | REN_NonTransactional);
		Blueprint->MarkAsGarbage();
		Blueprint = nullptr;
	}
	if (!Blueprint) Blueprint = FKismetEditorUtilities::CreateBlueprint(Parent, Package, *AssetName, BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
	if (!Blueprint)
	{
		UE_LOG(LogCSCityLotEditSetup, Error, TEXT("could not make %s.%s"), *Package->GetName(), *AssetName);
		return nullptr;
	}
	// Each button made again from nothing, so that a regenerated one is a fresh one: its body the actor's own function.
	for (const TPair<FName, FName>& Button : Buttons())
	{
		if (UEdGraph* Existing = FindObject<UEdGraph>(Blueprint, *Button.Key.ToString())) FBlueprintEditorUtils::RemoveGraph(Blueprint, Existing);
		UEdGraph* Graph = FBlueprintEditorUtils::CreateNewGraph(Blueprint, Button.Key, UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
		FBlueprintEditorUtils::AddFunctionGraph<UClass>(Blueprint, Graph, /*bIsUserCreated*/ true, nullptr);
		TArray<UK2Node_FunctionEntry*> Entries;
		Graph->GetNodesOfClass(Entries);
		if (Entries.IsEmpty()) return nullptr;
		UK2Node_FunctionEntry* Entry = Entries[0];
		Entry->MetaData.bCallInEditor = true;
		FBlueprintEditorUtils::SetBlueprintFunctionOrMacroCategory(Graph, FText::FromString(CSCityLotEditSetup_Category), true);
		UK2Node_CallFunction* Call = NewObject<UK2Node_CallFunction>(Graph);
		Call->FunctionReference.SetSelfMember(Button.Value);
		Call->CreateNewGuid();
		Call->PostPlacedNewNode();
		Call->SetFlags(RF_Transactional);
		Call->AllocateDefaultPins();
		Graph->AddNode(Call, /*bFromUI*/ false, /*bSelectNewNode*/ false);
		Call->NodePosX = Entry->NodePosX + 320;
		Call->NodePosY = Entry->NodePosY;
		UEdGraphPin* Then = Entry->FindPin(UEdGraphSchema_K2::PN_Then, EGPD_Output);
		UEdGraphPin* Exec = Call->FindPin(UEdGraphSchema_K2::PN_Execute, EGPD_Input);
		if (!Then || !Exec)
		{
			UE_LOG(LogCSCityLotEditSetup, Error, TEXT("%s.%s: the call has no exec pin"), *AssetName, *Button.Key.ToString());
			return nullptr;
		}
		Then->MakeLinkTo(Exec);
	}
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	FKismetEditorUtilities::CompileBlueprint(Blueprint);
	if (Blueprint->Status == BS_Error)
	{
		UE_LOG(LogCSCityLotEditSetup, Error, TEXT("%s did not compile"), *AssetName);
		return nullptr;
	}
	return Blueprint;
}

FString UCSCityLotEditSetup::MakeLotEditBlueprint(const FString& PackageName)
{
	if (!FPackageName::IsValidLongPackageName(PackageName))
	{
		UE_LOG(LogCSCityLotEditSetup, Error, TEXT("'%s' is not a valid package name"), *PackageName);
		return FString();
	}
	UPackage* Package = CreatePackage(*PackageName);
	if (!Package) return FString();
	Package->FullyLoad();
	const FString AssetName = FPackageName::GetShortName(PackageName);
	const bool bNew = FindObject<UBlueprint>(Package, *AssetName) == nullptr;
	UBlueprint* Blueprint = BuildLotEditBlueprint(Package, AssetName);
	if (!Blueprint) return FString();
	if (bNew) FAssetRegistryModule::AssetCreated(Blueprint);
	Blueprint->MarkPackageDirty();
	const FString FileName = FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension());
	FSavePackageArgs SaveArgs;
	SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
	SaveArgs.SaveFlags = SAVE_NoError;
	if (!UPackage::SavePackage(Package, nullptr, *FileName, SaveArgs))
	{
		UE_LOG(LogCSCityLotEditSetup, Error, TEXT("could not save %s"), *FileName);
		return FString();
	}
	return Blueprint->GeneratedClass ? Blueprint->GeneratedClass->GetPathName() : FString();
}

AActor* UCSCityLotEditSetup::PlaceLotEdit(UWorld* World, const FString& ClassPath, FVector Location)
{
	UClass* Class = LoadClass<AActor>(nullptr, *ClassPath);
	if (!World || !Class)
	{
		UE_LOG(LogCSCityLotEditSetup, Error, TEXT("no world, or no class at %s"), *ClassPath);
		return nullptr;
	}
	for (TActorIterator<AActor> It(World, Class); It; ++It) if (IsValid(*It)) return *It;
	FActorSpawnParameters Params;
	Params.ObjectFlags |= RF_Transactional;
	AActor* Placed = World->SpawnActor<AActor>(Class, Location, FRotator::ZeroRotator, Params);
	if (Placed) Placed->MarkPackageDirty();
	return Placed;
}
