#include "CSRoadNet.h"

#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"

#if WITH_EDITOR
#include "CSRoadSplineActor.h"
#include "CSRoadSplineVisualization.h"
#include "ComponentVisualizer.h"
#include "Misc/CoreDelegates.h"
#include "UnrealEdGlobals.h"
#include "Editor/UnrealEdEngine.h"

namespace
{
FDelegateHandle CSRoadNet_PostEngineInit;
bool CSRoadNet_VisualizerRegistered = false;

void CSRoadNet_RegisterVisualizer()
{
	if (!GUnrealEd || IsRunningCommandlet() || CSRoadNet_VisualizerRegistered) return;
	const TSharedPtr<FComponentVisualizer> Visualizer = CSRoadSplineUI::MakeVisualizer();
	GUnrealEd->RegisterComponentVisualizer(UCSRoadSplineComponent::StaticClass()->GetFName(), Visualizer);
	Visualizer->OnRegister();
	CSRoadSplineUI::RegisterPicking();
	CSRoadNet_VisualizerRegistered = true;
}
}
#endif

DEFINE_LOG_CATEGORY(LogCSRoadNet);

FString CSRoadDataDir()
{
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("PCGPlugins"));
	const FString Base = Plugin.IsValid() ? Plugin->GetBaseDir() : FPaths::Combine(FPaths::ProjectPluginsDir(), TEXT("PCGPlugins"));
	return FPaths::ConvertRelativePathToFull(FPaths::Combine(Base, TEXT("Data"), TEXT("CS2Road")));
}

void FCSRoadNetModule::StartupModule()
{
	// Shaders live under /Plugin/PCGPlugins/Shaders/Private/CSRoad; ComputeShaderGenerator
	// (a dependency, loaded first) registers that mapping.
#if WITH_EDITOR
	if (GUnrealEd) CSRoadNet_RegisterVisualizer();
	else CSRoadNet_PostEngineInit = FCoreDelegates::OnPostEngineInit.AddStatic(&CSRoadNet_RegisterVisualizer);
#endif
}

void FCSRoadNetModule::ShutdownModule()
{
#if WITH_EDITOR
	FCoreDelegates::OnPostEngineInit.Remove(CSRoadNet_PostEngineInit);
	CSRoadSplineUI::UnregisterPicking();
	if (GUnrealEd && CSRoadNet_VisualizerRegistered) GUnrealEd->UnregisterComponentVisualizer(UCSRoadSplineComponent::StaticClass()->GetFName());
	CSRoadNet_VisualizerRegistered = false;
#endif
}

IMPLEMENT_MODULE(FCSRoadNetModule, CSRoadNet)
