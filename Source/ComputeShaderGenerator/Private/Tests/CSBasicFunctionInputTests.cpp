#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "ComputeShaderBasicFunction.h"
#include "Components/SplineComponent.h"
#include "Engine/TextureRenderTarget2D.h"
#include "RenderingThread.h"
#include "TextureResource.h"

// -----------------------------------------------------------------------------
// Blueprint-callable helpers in UComputeShaderBasicFunction on inputs a Blueprint passes easily, which used to
// crash or write out of bounds (Docs/Review_CodeRedundancy.md P0 #5, #6 and #15):
//  1. DrawLinearColorsToRenderTarget16 with more colors than the target has pixels converted every color into
//     an array sized to the pixel count. Now the target gets the first pixel-count colors, each exactly its own.
//  2. SampleSpline with a None entry dereferenced it. Now the entry is skipped, and the splines around it
//     sample exactly as they do on their own.
//  3. ExtentMaskFast with a None target now returns before touching anything.
// -----------------------------------------------------------------------------

namespace
{
	UTextureRenderTarget2D* CSBasicFunctionInputs_Target(int32 Size)
	{
		UTextureRenderTarget2D* Target = NewObject<UTextureRenderTarget2D>();
		Target->RenderTargetFormat = RTF_RGBA16f;
		Target->ClearColor = FLinearColor::Black;
		Target->bAutoGenerateMips = false;
		Target->bCanCreateUAV = true;
		Target->InitAutoFormat(Size, Size);
		Target->UpdateResourceImmediate(true);
		return Target;
	}

	bool CSBasicFunctionInputs_SameHalf(const FFloat16Color& A, const FFloat16Color& B)
	{
		return A.R.Encoded == B.R.Encoded && A.G.Encoded == B.G.Encoded && A.B.Encoded == B.B.Encoded && A.A.Encoded == B.A.Encoded;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSBasicFunctionInputsTest,
	"PCGPlugins.ComputeShaderGenerator.BasicFunction.Inputs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSBasicFunctionInputsTest::RunTest(const FString& Parameters)
{
	// 1. Twice as many colors as the 4x4 target has pixels.
	constexpr int32 Side = 4;
	UTextureRenderTarget2D* Small = CSBasicFunctionInputs_Target(Side);
	TArray<FLinearColor> Colors;
	for (int32 i = 0; i < 2 * Side * Side; ++i) Colors.Add(FLinearColor(0.25f * i, 1.0f + i, -0.5f * i, 0.125f * i));
	UComputeShaderBasicFunction::DrawLinearColorsToRenderTarget16(Small, Colors);

	FTextureRenderTargetResource* SmallResource = Small->GameThread_GetRenderTargetResource();
	if (!TestNotNull(TEXT("the 4x4 target has a resource"), SmallResource)) return false;
	TArray<FFloat16Color> Read;
	if (!TestTrue(TEXT("the 4x4 target reads back"), SmallResource->ReadFloat16Pixels(Read, FReadSurfaceDataFlags(RCM_MinMax, CubeFace_MAX)))) return false;
	if (!TestEqual(TEXT("pixels read back"), Read.Num(), Side * Side)) return false;
	int32 Wrong = 0;
	for (int32 i = 0; i < Side * Side; ++i) if (!CSBasicFunctionInputs_SameHalf(Read[i], FFloat16Color(Colors[i]))) ++Wrong;
	TestEqual(TEXT("each pixel holds its own color, in half precision; the extra colors went nowhere"), Wrong, 0);

	// 2. A None entry ahead of a real spline.
	USplineComponent* Spline = NewObject<USplineComponent>();
	Spline->ClearSplinePoints(false);
	Spline->AddSplinePoint(FVector(0, 0, 0), ESplineCoordinateSpace::Local, false);
	Spline->AddSplinePoint(FVector(1000, 300, 0), ESplineCoordinateSpace::Local, true);
	const FBoxSphereBounds Bounds(FBox(FVector(-200, -200, -100), FVector(1200, 500, 100)));
	UTextureRenderTarget2D* DistRotate = CSBasicFunctionInputs_Target(16);
	UTextureRenderTarget2D* GradientHeight = CSBasicFunctionInputs_Target(16);
	UTextureRenderTarget2D* DebugView = CSBasicFunctionInputs_Target(16);

	const TArray<FTransform> Alone = UComputeShaderBasicFunction::SampleSpline(DistRotate, GradientHeight, DebugView, { Spline }, Bounds, 16);
	const TArray<FTransform> WithNone = UComputeShaderBasicFunction::SampleSpline(DistRotate, GradientHeight, DebugView, { nullptr, Spline }, Bounds, 16);
	const TArray<FTransform> OnlyNone = UComputeShaderBasicFunction::SampleSpline(DistRotate, GradientHeight, DebugView, { nullptr }, Bounds, 16);
	TestEqual(TEXT("the spline on its own gives one transform per sample"), Alone.Num(), 1024);
	if (TestEqual(TEXT("a None entry adds no transforms"), WithNone.Num(), Alone.Num()))
	{
		int32 Moved = 0;
		for (int32 i = 0; i < Alone.Num(); ++i) if (!Alone[i].Equals(WithNone[i], 0.0)) ++Moved;
		TestEqual(TEXT("the spline after a None entry samples exactly as on its own"), Moved, 0);
	}
	TestEqual(TEXT("only a None entry gives nothing"), OnlyNone.Num(), 0);
	if (Alone.Num() > 0)
	{
		TestTrue(TEXT("the samples start at the first point"), Alone[0].GetLocation().Equals(FVector(0, 0, 0), 0.5));
		TestTrue(TEXT("the samples end at the last point"), Alone.Last().GetLocation().Equals(FVector(1000, 300, 0), 0.5));
	}

	// 3. None targets.
	UComputeShaderBasicFunction::ExtentMaskFast(nullptr, nullptr, 0, 1);
	UComputeShaderBasicFunction::ExtentMaskFast(Small, nullptr, 0, 1);

	// The sampling passes hold the targets' resources; let them finish before the targets can be collected.
	FlushRenderingCommands();
	return true;
}

#endif
