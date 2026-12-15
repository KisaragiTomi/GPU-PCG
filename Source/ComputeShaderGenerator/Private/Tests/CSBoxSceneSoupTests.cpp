#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSBoxSceneCollectionImpl.h"
#include "CSMesh.h"
#include "ComputeShaderMeshGenerator.h"

#include "RenderGraphBuilder.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSBoxSceneSoupCornerDefaultsTest,
	"PCGPlugins.ComputeShaderGenerator.BoxSceneSoup.LandscapeCornerDefaults",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

// A landscape soup carries positions only, so its corners keep whatever the soup's attribute
// buffers were cleared to: colours must read white, the colour of a source without vertex colours
// (MeshBoolean.usf interpolates them into the cut), and tangents zero. The buffers are float4, and a
// buffer UAV's AddClearUAVPass takes only a uint32: a float clear value handed to it is written as
// the integer's bits, so 1.0f lands as 0x00000001 (a denormal) rather than 1.0f.
bool FCSBoxSceneSoupCornerDefaultsTest::RunTest(const FString& Parameters)
{
	FCSBoxScenePreparedData Prepared;
	Prepared.Impl = MakeShared<FCSBoxScenePreparedDataImpl, ESPMode::ThreadSafe>();
	Prepared.Impl->LandscapeTriangleData.Vertices = { FVector(0.0, 0.0, 0.0), FVector(100.0, 0.0, 0.0), FVector(0.0, 100.0, 0.0) };
	Prepared.Impl->SafeMaxTriangles = 1;
	if (!TestTrue(TEXT("The prepared data holds the triangle"), Prepared.HasAnyTriangles())) return false;

	uint32 TriangleCount = 0;
	FVector4f Colours[3];
	FVector4f Tangents[3];
	FVector4f BiTangents[3];
	const bool bRead = CSMeshReadback::ReadGraphSync(TEXT("CSBoxSceneSoupTest"),
		[&](FRDGBuilder& GraphBuilder, TArray<CSMeshReadback::FGraphRead>& OutReads)
		{
			const FCSStaticMeshTriangleRDGOutput Soup = AComputeShaderMeshGenerator::AddPreparedBoxSceneTrianglesToRDG(
				GraphBuilder, GraphBuilder.RHICmdList, Prepared, TEXT("CSBoxSceneSoupTest"));
			if (!Soup.TriangleCounter || !Soup.TriangleColors || !Soup.TriangleTangents || !Soup.TriangleBiTangents) return;
			auto Read = [&OutReads](FRDGBufferRef Buffer, uint32 Bytes, void* Dest)
			{
				CSMeshReadback::FGraphRead& Entry = OutReads.AddDefaulted_GetRef();
				Entry.Buffer = Buffer;
				Entry.Bytes = Bytes;
				Entry.Dest = Dest;
			};
			Read(Soup.TriangleCounter, sizeof(uint32), &TriangleCount);
			Read(Soup.TriangleColors, sizeof(Colours), Colours);
			Read(Soup.TriangleTangents, sizeof(Tangents), Tangents);
			Read(Soup.TriangleBiTangents, sizeof(BiTangents), BiTangents);
		});
	if (!TestTrue(TEXT("The soup was built and read back"), bRead)) return false;
	TestEqual(TEXT("The landscape triangle landed in the soup"), int32(TriangleCount), 1);

	auto Describe = [](const FVector4f& Value)
	{
		uint32 XBits = 0;
		FMemory::Memcpy(&XBits, &Value.X, sizeof(XBits));
		return FString::Printf(TEXT("(%g, %g, %g, %g), x bits 0x%08x"), Value.X, Value.Y, Value.Z, Value.W, XBits);
	};
	const FVector4f White(1.0f, 1.0f, 1.0f, 1.0f);
	const FVector4f Zero(0.0f, 0.0f, 0.0f, 0.0f);
	for (int32 Corner = 0; Corner < 3; ++Corner)
	{
		TestTrue(*FString::Printf(TEXT("Corner %d colour is white, got %s"), Corner, *Describe(Colours[Corner])), Colours[Corner] == White);
		TestTrue(*FString::Printf(TEXT("Corner %d tangent is zero, got %s"), Corner, *Describe(Tangents[Corner])), Tangents[Corner] == Zero);
		TestTrue(*FString::Printf(TEXT("Corner %d bitangent is zero, got %s"), Corner, *Describe(BiTangents[Corner])), BiTangents[Corner] == Zero);
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
