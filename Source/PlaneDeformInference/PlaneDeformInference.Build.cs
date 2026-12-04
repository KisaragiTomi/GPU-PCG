using UnrealBuildTool;

public class PlaneDeformInference : ModuleRules
{
	public PlaneDeformInference(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		bEnableExceptions = true;
		bDisableAutoRTFMInstrumentation = true;
		PublicDependencyModuleNames.Add("Core");
		PrivateIncludePathModuleNames.Add("PCGEditorProcess");
		PrivateDependencyModuleNames.AddRange(new[] { "Projects", "RHI", "D3D12RHI", "NNEOnnxruntime" });
		AddEngineThirdPartyPrivateStaticDependencies(Target, "DirectML", "DX12");
	}
}
