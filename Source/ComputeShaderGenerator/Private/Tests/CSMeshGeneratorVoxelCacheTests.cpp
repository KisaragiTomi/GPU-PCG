#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "ComputeShaderMeshGenerator.h"

#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSMeshGeneratorEmptyVoxelStoreTest,
	"PCGPlugins.ComputeShaderGenerator.MeshGenerator.EmptyVoxelStoreKeepsSize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

// BuildBoxSceneFilteredSurfaceVoxels hands StoreSurfaceVoxelTextureData the cached
// LastSurfaceVoxelData itself. When the sanitized result is empty, the store clears that cache and
// keeps only the voxel size, so it has to read the size before the clear: read after it, the size
// is the cleared default (0). The call below is that same aliased call, made directly, because the
// real path needs a GPU result whose every voxel the readback then rejects.
bool FCSMeshGeneratorEmptyVoxelStoreTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("Editor test world"), World)) return false;

	AComputeShaderMeshGenerator* Generator = World->SpawnActor<AComputeShaderMeshGenerator>();
	if (!TestNotNull(TEXT("Compute shader mesh generator"), Generator)) return false;

	constexpr float VoxelSize = 7.5f;
	Generator->LastSurfaceVoxelData = FCSSurfaceVoxelData();
	Generator->LastSurfaceVoxelData.VoxelSize = VoxelSize;
	Generator->LastSurfaceVoxelData.VoxelCount = 0;
	Generator->StoreSurfaceVoxelTextureData(Generator->LastSurfaceVoxelData, FVector(100.0, 200.0, 300.0));

	TestEqual(TEXT("The cached voxel data keeps its size through an empty store"), Generator->LastSurfaceVoxelData.VoxelSize, VoxelSize);
	TestEqual(TEXT("So does the texture handle"), Generator->GetLastSurfaceVoxelTextureData().VoxelSize, VoxelSize);
	TestEqual(TEXT("Nothing is cached"), Generator->LastSurfaceVoxelData.Positions.Num(), 0);
	TestFalse(TEXT("The texture handle holds no textures"), Generator->GetLastSurfaceVoxelTextureData().bValid);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
