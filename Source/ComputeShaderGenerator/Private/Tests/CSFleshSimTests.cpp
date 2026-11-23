#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSFleshActor.h"
#include "CSFleshLayout.ush"   // CS_FLESH_*
#include "CSFleshSim.h"
#include "CSFleshSimComponent.h"
#include "CSMesh.h"
#include "CSMeshRenderComponent.h"

#include "Components/DirectionalLightComponent.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Components/SceneComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/DirectionalLight.h"
#include "Engine/SceneCapture2D.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/IConsoleManager.h"
#include "ImageCore.h"
#include "ImageUtils.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "Math/RandomStream.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "RenderingThread.h"
#include "ShaderCompiler.h"   // GShaderCompilingManager
#include "TextureResource.h"
#include "Tests/AutomationEditorCommon.h"

// -----------------------------------------------------------------------------
// GPU 肉块（Docs/GpuFleshSim_Survey.md 的 P0 与 P1 的一部分）。
//
// CPU 用例（不需要 RHI）：盒子 / 球的四面体网格、表面闭合与朝外、上色、Neo-Hookean 的梯度与 Hessian（有限差分）、
// CPU 参考步进的 rest 恒等。GPU 用例必须真 RHI（-NullRHI 下 compute shader 不存在），用
// Scripts/RunPluginAutomationTests.ps1 跑：rest 恒等、与 CPU 参考逐位置对照、落地、挤压回弹、两球对撞
// （逐帧表面三角相交计数 = 0，采样点运动写 CSV）、叠堆、确定性（含 r.RDG.ImmediateMode=1）、零阻塞、出图。
// -----------------------------------------------------------------------------

namespace CSFleshTest
{
constexpr float FrameDt = 1.0f / 60.0f;
const TCHAR* VertexColorMaterial = TEXT("/PCGPlugins/MeshBoolean/M_VertexColor.M_VertexColor");

FCSFleshBodySpec Sphere(const FVector& Center, float Radius, float Cell, const FVector& Velocity = FVector::ZeroVector)
{
	FCSFleshBodySpec Spec;
	Spec.Shape = ECSFleshShape::Sphere;
	Spec.Extent = FVector(Radius);
	Spec.CellSize = Cell;
	Spec.Transform.SetLocation(Center);
	Spec.InitialVelocity = Velocity;
	return Spec;
}

FCSFleshBodySpec Box(const FVector& Center, const FVector& HalfExtent, float Cell, const FRotator& Rotation = FRotator::ZeroRotator)
{
	FCSFleshBodySpec Spec;
	Spec.Shape = ECSFleshShape::Box;
	Spec.Extent = HalfExtent;
	Spec.CellSize = Cell;
	Spec.Transform = FTransform(Rotation, Center);
	return Spec;
}

/** 宿主 actor（原点、单位变换 ⇒ sim 空间 = 世界空间）+ 肉块组件（bSimulate 关着，用例自己逐帧 StepSimulation）。 */
struct FRig
{
	UWorld* World = nullptr;
	AActor* Host = nullptr;
	UCSFleshSimComponent* Flesh = nullptr;
	UCSMeshRenderComponent* Render = nullptr;
};

bool MakeRig(FAutomationTestBase& Test, const TArray<FCSFleshBodySpec>& Bodies, TFunctionRef<void(UCSFleshSimComponent&)> Configure,
	FRig& Out, bool bWithRenderComponent = false)
{
	Out = FRig();
	Out.World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("Editor test world"), Out.World)) return false;

	Out.Host = Out.World->SpawnActor<AActor>();
	if (!Test.TestNotNull(TEXT("Host actor"), Out.Host)) return false;
	USceneComponent* Root = NewObject<USceneComponent>(Out.Host);
	Out.Host->SetRootComponent(Root);
	Root->RegisterComponent();

	Out.Flesh = NewObject<UCSFleshSimComponent>(Out.Host);
	Out.Flesh->bSimulate = false;
	Out.Flesh->Bodies = Bodies;
	Configure(*Out.Flesh);
	Out.Flesh->RegisterComponent();

	if (bWithRenderComponent)
	{
		Out.Render = NewObject<UCSMeshRenderComponent>(Out.Host);
		Out.Render->SetupAttachment(Root);
		Out.Render->RegisterComponent();
	}
	if (!Test.TestTrue(TEXT("Flesh setup"), Out.Flesh->SetupSync())) return false;
	if (Out.Render)
	{
		Out.Render->MeshMaterial = LoadObject<UMaterialInterface>(nullptr, VertexColorMaterial);
		Out.Render->SetGpuMesh(Out.Flesh->GetOutputMesh());
		Out.Render->MarkRenderStateDirty();
	}
	return true;
}

void Step(FRig& Rig, int32 Frames)
{
	for (int32 Frame = 0; Frame < Frames; ++Frame) Rig.Flesh->StepSimulation(FrameDt);
}

bool AllFinite(const TArray<FVector4f>& Values)
{
	for (const FVector4f& V : Values)
	{
		if (!FMath::IsFinite(V.X) || !FMath::IsFinite(V.Y) || !FMath::IsFinite(V.Z)) return false;
	}
	return true;
}

double MaxDistance(const TArray<FVector4f>& A, const TArray<FVector4f>& B)
{
	if (A.Num() != B.Num()) return TNumericLimits<double>::Max();
	double Max = 0.0;
	for (int32 I = 0; I < A.Num(); ++I)
	{
		Max = FMath::Max(Max, double(FVector3f::Dist(FVector3f(A[I].X, A[I].Y, A[I].Z), FVector3f(B[I].X, B[I].Y, B[I].Z))));
	}
	return Max;
}

FVector3d BodyMomentum(const FCSFleshSetupData& Data, int32 Body, const TArray<FVector4f>& Velocities)
{
	FVector3d Sum = FVector3d::ZeroVector;
	for (int32 P = 0; P < Data.NumParticles; ++P)
	{
		if (int32(Data.ParticleBody[P]) != Body || !(Data.RestPositions[P].W > 0.0f)) continue;
		Sum += FVector3d(Velocities[P].X, Velocities[P].Y, Velocities[P].Z) / double(Data.RestPositions[P].W);
	}
	return Sum;
}

/** 闭合流形检查：每条有向边恰好一次，且反向边也恰好一次。 */
bool IsClosedOriented(const TArray<FIntVector3>& Triangles)
{
	TMap<TPair<int32, int32>, int32> Directed;
	for (const FIntVector3& Tri : Triangles)
	{
		const int32 V[3] = { Tri.X, Tri.Y, Tri.Z };
		for (int32 E = 0; E < 3; ++E) ++Directed.FindOrAdd(TPair<int32, int32>(V[E], V[(E + 1) % 3]));
	}
	for (const TPair<TPair<int32, int32>, int32>& Edge : Directed)
	{
		if (Edge.Value != 1) return false;
		const int32* Reverse = Directed.Find(TPair<int32, int32>(Edge.Key.Value, Edge.Key.Key));
		if (!Reverse || *Reverse != 1) return false;
	}
	return true;
}

/** 散度定理：闭合朝外表面围的体积 = Σ a·(b × c)/6。 */
double EnclosedVolume(const TArray<FVector3f>& Positions, const TArray<FIntVector3>& Triangles)
{
	double Sum = 0.0;
	for (const FIntVector3& Tri : Triangles)
	{
		const FVector3d A(Positions[Tri.X]);
		const FVector3d B(Positions[Tri.Y]);
		const FVector3d C(Positions[Tri.Z]);
		Sum += FVector3d::DotProduct(A, FVector3d::CrossProduct(B, C));
	}
	return Sum / 6.0;
}

int32 ColorOf(const FCSFleshSetupData& Data, uint32 Particle)
{
	for (int32 C = 0; C < Data.ColorRanges.Num(); ++C)
	{
		const FIntPoint R = Data.ColorRanges[C];
		if (int32(Particle) >= R.X && int32(Particle) < R.X + R.Y) return C;
	}
	return INDEX_NONE;
}
}

// 出图：同布料的离屏捕获（手动曝光），存到 Saved/FleshSimShots/。
namespace CSFleshTest
{
constexpr int32 ShotWidth = 1280;
constexpr int32 ShotHeight = 720;

AStaticMeshActor* SpawnProp(UWorld* World, const TCHAR* MeshPath, const FVector& Location, const FVector& Scale)
{
	UStaticMesh* Mesh = LoadObject<UStaticMesh>(nullptr, MeshPath);
	if (!Mesh) return nullptr;
	AStaticMeshActor* Prop = World->SpawnActor<AStaticMeshActor>(Location, FRotator::ZeroRotator);
	Prop->SetActorScale3D(Scale);
	Prop->GetStaticMeshComponent()->SetMobility(EComponentMobility::Movable);
	Prop->GetStaticMeshComponent()->SetStaticMesh(Mesh);
	return Prop;
}

TArray<FColor> Capture(UWorld* World, const FVector& Eye, const FVector& Target)
{
	UTextureRenderTarget2D* RenderTarget = NewObject<UTextureRenderTarget2D>(GetTransientPackage());
	RenderTarget->RenderTargetFormat = RTF_RGBA8;
	RenderTarget->ClearColor = FLinearColor::Black;
	RenderTarget->InitAutoFormat(ShotWidth, ShotHeight);
	RenderTarget->UpdateResourceImmediate(true);

	FActorSpawnParameters SpawnParameters;
	SpawnParameters.ObjectFlags = RF_Transient;
	ASceneCapture2D* Camera = World->SpawnActor<ASceneCapture2D>(Eye, (Target - Eye).Rotation(), SpawnParameters);
	USceneCaptureComponent2D* Component = Camera->GetCaptureComponent2D();
	Component->TextureTarget = RenderTarget;
	Component->CaptureSource = ESceneCaptureSource::SCS_FinalColorLDR;
	Component->FOVAngle = 50.0f;
	Component->bCaptureEveryFrame = false;
	Component->bCaptureOnMovement = false;
	// 离屏捕获没有 ViewState，自动曝光不收敛：钉成手动曝光（同布料出图）
	Component->PostProcessSettings.bOverride_AutoExposureMethod = true;
	Component->PostProcessSettings.AutoExposureMethod = EAutoExposureMethod::AEM_Manual;
	Component->PostProcessSettings.bOverride_AutoExposureApplyPhysicalCameraExposure = true;
	Component->PostProcessSettings.AutoExposureApplyPhysicalCameraExposure = false;
	Component->PostProcessSettings.bOverride_AutoExposureBias = true;
	Component->PostProcessSettings.AutoExposureBias = 5.5f;

	// 材质对本插件顶点工厂的 shader 是异步编的：没编完时画的是默认的棋盘格材质（2026-11-12 落箱图就是这样），先等它编完
	if (GShaderCompilingManager) GShaderCompilingManager->FinishAllCompilation();
	World->SendAllEndOfFrameUpdates();
	Component->CaptureScene();
	Component->CaptureScene();
	FlushRenderingCommands();

	TArray<FColor> Pixels;
	RenderTarget->GameThread_GetRenderTargetResource()->ReadPixels(Pixels);
	for (FColor& Pixel : Pixels) Pixel.A = 255;
	Camera->Destroy();
	return Pixels;
}

bool SaveShot(const TArray<FColor>& Pixels, const FString& Name)
{
	if (Pixels.Num() != ShotWidth * ShotHeight) return false;
	const FString Path = FPaths::ProjectSavedDir() / TEXT("FleshSimShots") / Name;
	return FImageUtils::SaveImageByExtension(*Path, FImageView(Pixels.GetData(), ShotWidth, ShotHeight));
}

// -----------------------------------------------------------------------------
// CPU 半程
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshSetupTopologyTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.SetupTopology",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSFleshSetupTopologyTest::RunTest(const FString& Parameters)
{
	// 20 × 16 × 12 cm 的盒子、格长 2 cm：10 × 8 × 6 = 480 格，每格 6 个四面体，11 × 9 × 7 = 693 个格点
	const FCSFleshBodySpec Spec = CSFleshTest::Box(FVector::ZeroVector, FVector(10.0, 8.0, 6.0), 2.0f);
	FCSFleshTetMesh Mesh;
	if (!TestTrue(TEXT("Box tet mesh"), CSFleshSetup::BuildBodyTetMesh(Spec, Mesh))) return false;
	TestEqual(TEXT("6 tets per cell"), Mesh.Tets.Num(), 480 * 6);
	TestEqual(TEXT("Every lattice node is used"), Mesh.Positions.Num(), 11 * 9 * 7);

	double Volume = 0.0;
	int32 NonPositive = 0;
	for (const FIntVector4& Tet : Mesh.Tets)
	{
		const FVector3d X0(Mesh.Positions[Tet.X]);
		const double V6 = FVector3d::DotProduct(FVector3d(Mesh.Positions[Tet.Y]) - X0,
			FVector3d::CrossProduct(FVector3d(Mesh.Positions[Tet.Z]) - X0, FVector3d(Mesh.Positions[Tet.W]) - X0));
		NonPositive += V6 > 0.0 ? 0 : 1;
		Volume += V6 / 6.0;
	}
	TestEqual(TEXT("All tets positively oriented"), NonPositive, 0);
	TestTrue(FString::Printf(TEXT("Tet volumes sum to the box volume (%.4f vs 3840)"), Volume), FMath::Abs(Volume - 3840.0) < 1e-2);

	TArray<FIntVector3> Surface;
	CSFleshSetup::ExtractSurface(Mesh.Tets, Surface);
	TestEqual(TEXT("Surface = 2 triangles per boundary cell face"), Surface.Num(), 4 * (10 * 8 + 10 * 6 + 8 * 6));
	TestTrue(TEXT("Surface is a closed, consistently oriented manifold"), CSFleshTest::IsClosedOriented(Surface));
	const double Enclosed = CSFleshTest::EnclosedVolume(Mesh.Positions, Surface);
	TestTrue(FString::Printf(TEXT("Surface faces outward (enclosed %.3f = +3840)"), Enclosed), FMath::Abs(Enclosed - 3840.0) < 1e-2);

	// 全局域：上色、重排、邻接
	FCSFleshSetupOptions Options;
	Options.Bodies = { Spec };
	FCSFleshSetupData Data;
	if (!TestTrue(TEXT("Setup data"), CSFleshSetup::BuildSetupData(Options, Data))) return false;
	TestEqual(TEXT("Particles"), Data.NumParticles, Mesh.Positions.Num());

	int32 Covered = 0;
	for (int32 C = 0; C < Data.ColorRanges.Num(); ++C)
	{
		TestEqual(TEXT("Color ranges are contiguous"), Data.ColorRanges[C].X, Covered);
		Covered += Data.ColorRanges[C].Y;
	}
	TestEqual(TEXT("Color ranges cover every particle"), Covered, Data.NumParticles);
	int32 Conflicts = 0;
	for (const FUintVector4& Tet : Data.Tets)
	{
		const int32 C[4] = { CSFleshTest::ColorOf(Data, Tet.X), CSFleshTest::ColorOf(Data, Tet.Y), CSFleshTest::ColorOf(Data, Tet.Z), CSFleshTest::ColorOf(Data, Tet.W) };
		for (int32 A = 0; A < 4; ++A)
		{
			for (int32 B = A + 1; B < 4; ++B) Conflicts += C[A] == C[B] ? 1 : 0;
		}
	}
	TestEqual(TEXT("No two vertices of a tet share a color"), Conflicts, 0);
	AddInfo(FString::Printf(TEXT("%d colors, max %d tets per vertex"), Data.ColorRanges.Num(), Data.MaxTetsPerVertex));

	int32 BadAdjacency = 0;
	for (int32 P = 0; P < Data.NumParticles; ++P)
	{
		for (uint32 K = Data.VertexTetOffsets[P]; K < Data.VertexTetOffsets[P + 1]; ++K)
		{
			const uint32 Entry = Data.VertexTetEntries[K];
			const FUintVector4& Tet = Data.Tets[Entry >> 2];
			const uint32 Ids[4] = { Tet.X, Tet.Y, Tet.Z, Tet.W };
			BadAdjacency += Ids[Entry & 3u] == uint32(P) ? 0 : 1;
		}
	}
	TestEqual(TEXT("Vertex -> tet adjacency names the right corner"), BadAdjacency, 0);
	TestEqual(TEXT("Adjacency has 4 entries per tet"), int32(Data.VertexTetEntries.Num()), Data.Tets.Num() * 4);
	TestEqual(TEXT("Surface triangles survive the reorder"), Data.SurfTris.Num(), Surface.Num());
	TestEqual(TEXT("One render vertex per surface particle"), Data.NumRenderVertices, Data.SurfVerts.Num());
	TestEqual(TEXT("Render triangles"), Data.RenderTriangles.Num(), Surface.Num() * 3);

	double Mass = 0.0;
	for (const FVector4f& P : Data.RestPositions) Mass += 1.0 / double(P.W);
	TestTrue(FString::Printf(TEXT("Lumped mass = density x volume (%.4f kg vs 3.84)"), Mass), FMath::Abs(Mass - 3.84) < 1e-3);
	TestTrue(TEXT("Rest volume matches"), FMath::Abs(CSFleshSetup::BodyVolume(Data, 0, Data.RestPositions) - 3840.0) < 1e-1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshSphereMeshTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.SphereMesh",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSFleshSphereMeshTest::RunTest(const FString& Parameters)
{
	const float Radius = 10.0f;
	const float Cell = 2.0f;
	FCSFleshTetMesh Mesh;
	if (!TestTrue(TEXT("Sphere tet mesh"), CSFleshSetup::BuildBodyTetMesh(CSFleshTest::Sphere(FVector::ZeroVector, Radius, Cell), Mesh))) return false;

	double Volume = 0.0;
	double MinVolume6 = TNumericLimits<double>::Max();
	for (const FIntVector4& Tet : Mesh.Tets)
	{
		const FVector3d X0(Mesh.Positions[Tet.X]);
		const double V6 = FVector3d::DotProduct(FVector3d(Mesh.Positions[Tet.Y]) - X0,
			FVector3d::CrossProduct(FVector3d(Mesh.Positions[Tet.Z]) - X0, FVector3d(Mesh.Positions[Tet.W]) - X0));
		Volume += V6 / 6.0;
		MinVolume6 = FMath::Min(MinVolume6, V6);
	}
	const double Exact = 4.0 / 3.0 * UE_DOUBLE_PI * Radius * Radius * Radius;
	TestTrue(FString::Printf(TEXT("Volume within 5%% of the sphere (%.1f vs %.1f)"), Volume, Exact), FMath::Abs(Volume / Exact - 1.0) < 0.05);
	TestTrue(FString::Printf(TEXT("No sliver: min 6V %.4f >= 0.1 cell^3"), MinVolume6), MinVolume6 >= 0.1 * Cell * Cell * Cell - 1e-4);

	TArray<FIntVector3> Surface;
	CSFleshSetup::ExtractSurface(Mesh.Tets, Surface);
	TestTrue(TEXT("Surface is closed and oriented"), CSFleshTest::IsClosedOriented(Surface));
	TestTrue(TEXT("Surface faces outward"), CSFleshTest::EnclosedVolume(Mesh.Positions, Surface) > 0.0);

	TSet<int32> SurfaceVertices;
	for (const FIntVector3& Tri : Surface)
	{
		SurfaceVertices.Add(Tri.X);
		SurfaceVertices.Add(Tri.Y);
		SurfaceVertices.Add(Tri.Z);
	}
	double SumError = 0.0;
	double MaxError = 0.0;
	for (const int32 V : SurfaceVertices)
	{
		const double Error = FMath::Abs(double(Mesh.Positions[V].Length()) - Radius);
		SumError += Error;
		MaxError = FMath::Max(MaxError, Error);
	}
	const double MeanError = SumError / FMath::Max(SurfaceVertices.Num(), 1);
	AddInfo(FString::Printf(TEXT("%d vertices, %d tets, %d surface triangles; radius error mean %.3f / max %.3f cm"),
		Mesh.Positions.Num(), Mesh.Tets.Num(), Surface.Num(), MeanError, MaxError));
	TestTrue(TEXT("Surface vertices sit on the sphere (mean error < 0.15 cm)"), MeanError < 0.15);
	TestTrue(TEXT("No surface vertex off by more than half a cell"), MaxError < 0.5 * Cell);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshNeoHookeanDerivativesTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.NeoHookeanDerivatives",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSFleshNeoHookeanDerivativesTest::RunTest(const FString& Parameters)
{
	// SolveCS 的弹性项 = 这两个函数（同一公式）：梯度对能量、块 Hessian 对梯度，都拿中心差分对
	FRandomStream Random(20261112);
	const double Mu = 100.0;
	const double Lambda = 900.0;
	double WorstGradient = 0.0;
	double WorstHessian = 0.0;
	for (int32 Trial = 0; Trial < 24; ++Trial)
	{
		FVector3d Rest[4] = { FVector3d(0, 0, 0), FVector3d(2, 0, 0), FVector3d(0, 2, 0), FVector3d(0, 0, 2) };
		for (FVector3d& P : Rest) P += FVector3d(Random.FRandRange(-0.3, 0.3), Random.FRandRange(-0.3, 0.3), Random.FRandRange(-0.3, 0.3));
		const FVector3d E1 = Rest[1] - Rest[0];
		const FVector3d E2 = Rest[2] - Rest[0];
		const FVector3d E3 = Rest[3] - Rest[0];
		const FVector3d Rows[3] = { FVector3d(E1.X, E2.X, E3.X), FVector3d(E1.Y, E2.Y, E3.Y), FVector3d(E1.Z, E2.Z, E3.Z) };
		// Dm⁻¹（列 = 行的叉积 / det）
		const FVector3d C0 = FVector3d::CrossProduct(Rows[1], Rows[2]);
		const FVector3d C1 = FVector3d::CrossProduct(Rows[2], Rows[0]);
		const FVector3d C2 = FVector3d::CrossProduct(Rows[0], Rows[1]);
		const double Det = FVector3d::DotProduct(Rows[0], C0);
		const FVector3d Inv[3] = { FVector3d(C0.X, C1.X, C2.X) / Det, FVector3d(C0.Y, C1.Y, C2.Y) / Det, FVector3d(C0.Z, C1.Z, C2.Z) / Det };
		const double Volume = Det / 6.0;

		FVector3d X[4];
		for (int32 K = 0; K < 4; ++K)
		{
			X[K] = Rest[K] + FVector3d(Random.FRandRange(-0.4, 0.4), Random.FRandRange(-0.4, 0.4), Random.FRandRange(-0.4, 0.4));
		}
		for (int32 Corner = 0; Corner < 4; ++Corner)
		{
			FVector3d Gradient;
			FMatrix Hessian;
			CSFleshSetup::NeoHookeanVertexDerivatives(X, Inv, Volume, Mu, Lambda, Corner, Gradient, Hessian);
			const double H = 1e-5;
			for (int32 Axis = 0; Axis < 3; ++Axis)
			{
				FVector3d Plus[4] = { X[0], X[1], X[2], X[3] };
				FVector3d Minus[4] = { X[0], X[1], X[2], X[3] };
				Plus[Corner][Axis] += H;
				Minus[Corner][Axis] -= H;
				const double Numeric = (CSFleshSetup::NeoHookeanEnergy(Plus, Inv, Volume, Mu, Lambda)
					- CSFleshSetup::NeoHookeanEnergy(Minus, Inv, Volume, Mu, Lambda)) / (2.0 * H);
				WorstGradient = FMath::Max(WorstGradient, FMath::Abs(Numeric - Gradient[Axis]) / FMath::Max(FMath::Abs(Gradient[Axis]), 1.0));

				FVector3d GradPlus;
				FVector3d GradMinus;
				FMatrix Unused;
				CSFleshSetup::NeoHookeanVertexDerivatives(Plus, Inv, Volume, Mu, Lambda, Corner, GradPlus, Unused);
				CSFleshSetup::NeoHookeanVertexDerivatives(Minus, Inv, Volume, Mu, Lambda, Corner, GradMinus, Unused);
				const FVector3d Column = (GradPlus - GradMinus) / (2.0 * H);
				for (int32 Row = 0; Row < 3; ++Row)
				{
					WorstHessian = FMath::Max(WorstHessian, FMath::Abs(Column[Row] - Hessian.M[Row][Axis]) / FMath::Max(FMath::Abs(Hessian.M[Row][Axis]), 1.0));
				}
			}
		}
	}
	AddInfo(FString::Printf(TEXT("worst relative error: gradient %.2e, Hessian %.2e"), WorstGradient, WorstHessian));
	TestTrue(TEXT("Gradient matches the energy"), WorstGradient < 1e-5);
	TestTrue(TEXT("Per-vertex Hessian is exact (J is affine in one vertex)"), WorstHessian < 1e-5);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshCpuRestIdentityTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.CpuRestIdentity",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSFleshCpuRestIdentityTest::RunTest(const FString& Parameters)
{
	FCSFleshSetupOptions Options;
	Options.Bodies = { CSFleshTest::Sphere(FVector::ZeroVector, 8.0f, 2.0f) };
	FCSFleshSetupData Data;
	if (!TestTrue(TEXT("Setup data"), CSFleshSetup::BuildSetupData(Options, Data))) return false;

	FCSFleshFrameParams Params;
	Params.Gravity = FVector3f::ZeroVector;
	Params.Planes.Reset();
	Params.bContacts = false;
	Params.Materials = Data.Materials;
	Params.SubstepDt = CSFleshTest::FrameDt / float(Params.Substeps);
	TArray<FVector4f> Positions = Data.RestPositions;
	TArray<FVector4f> Velocities = Data.InitialVelocities;
	for (int32 Frame = 0; Frame < 10; ++Frame)
	{
		if (!TestTrue(TEXT("Reference step"), CSFleshSetup::StepReferenceCpu(Data, Params, Positions, Velocities))) return false;
	}
	const double Drift = CSFleshTest::MaxDistance(Positions, Data.RestPositions);
	TestTrue(FString::Printf(TEXT("Rest is an equilibrium (max drift %.2e cm)"), Drift), Drift < 1e-4);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshCpuFreeFlightTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.CpuFreeFlight",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSFleshCpuFreeFlightTest::RunTest(const FString& Parameters)
{
	// 阻尼只许阻尼形变：失重、不碰任何东西的肉块，整体速度一帧都不该掉
	// （2026-11-12 第一版只拿顶点自己的对角块阻尼，整体平移被当成形变，150 cm/s 的球一帧就停了）
	FCSFleshSetupOptions Options;
	Options.Bodies = { CSFleshTest::Sphere(FVector::ZeroVector, 8.0f, 2.0f, FVector(100.0, -40.0, 25.0)) };
	FCSFleshSetupData Data;
	if (!TestTrue(TEXT("Setup data"), CSFleshSetup::BuildSetupData(Options, Data))) return false;

	FCSFleshFrameParams Params;
	Params.Gravity = FVector3f::ZeroVector;
	Params.Planes.Reset();
	Params.bContacts = false;
	Params.Materials = Data.Materials;
	Params.SubstepDt = CSFleshTest::FrameDt / float(Params.Substeps);
	TArray<FVector4f> Positions = Data.RestPositions;
	TArray<FVector4f> Velocities = Data.InitialVelocities;
	for (int32 Frame = 0; Frame < 30; ++Frame)
	{
		if (!TestTrue(TEXT("Reference step"), CSFleshSetup::StepReferenceCpu(Data, Params, Positions, Velocities))) return false;
	}
	const FVector3d Velocity = CSFleshSetup::BodyCenterOfMass(Data, 0, Velocities);
	const FVector3d Expected(100.0, -40.0, 25.0);
	const FVector3d Moved = CSFleshSetup::BodyCenterOfMass(Data, 0, Positions) - CSFleshSetup::BodyCenterOfMass(Data, 0, Data.RestPositions);
	AddInfo(FString::Printf(TEXT("COM velocity after 0.5 s: %s (expected %s); moved %s"), *Velocity.ToString(), *Expected.ToString(), *Moved.ToString()));
	TestTrue(TEXT("Free flight keeps its velocity (within 0.1%)"), (Velocity - Expected).Length() < 1e-3 * Expected.Length());
	TestTrue(TEXT("Free flight covers v·t"), (Moved - Expected * 0.5).Length() < 0.05);
	TestTrue(TEXT("And does not deform"), CSFleshTest::MaxDistance(Positions, Data.RestPositions) < (Expected * 0.5).Length() + 1e-2);
	return true;
}

// -----------------------------------------------------------------------------
// GPU
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshGpuRestIdentityTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.GpuRestIdentity",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshGpuRestIdentityTest::RunTest(const FString& Parameters)
{
	CSFleshTest::FRig Rig;
	const bool bMade = CSFleshTest::MakeRig(*this, { CSFleshTest::Sphere(FVector(0, 0, 50), 10.0f, 2.0f) },
		[](UCSFleshSimComponent& Flesh)
		{
			Flesh.Gravity = FVector::ZeroVector;
			Flesh.bGround = false;
		}, Rig);
	if (!bMade) return false;

	CSFleshTest::Step(Rig, 60);
	TArray<FVector4f> Positions;
	if (!TestTrue(TEXT("Readback"), Rig.Flesh->ReadbackPositionsSync(Positions))) return false;
	TestEqual(TEXT("60 frames ran on the render thread"), Rig.Flesh->GetSimulatedFrameCount(), 60);
	TestTrue(TEXT("No NaN"), CSFleshTest::AllFinite(Positions));
	const double Drift = CSFleshTest::MaxDistance(Positions, Rig.Flesh->GetSetupData().RestPositions);
	TestTrue(FString::Printf(TEXT("Zero gravity: the rest shape does not move (max drift %.2e cm)"), Drift), Drift < 1e-3);
	TestFalse(TEXT("Not halted"), Rig.Flesh->IsHalted());
	AddInfo(FString::Printf(TEXT("%d passes per frame"), Rig.Flesh->GetLastFramePasses()));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshGpuMatchesCpuTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.GpuMatchesCpuReference",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshGpuMatchesCpuTest::RunTest(const FString& Parameters)
{
	// 一块软盒子从 20 cm 落到地上：同一份 setup 数据、同一组帧参数，GPU 一帧 vs CPU 参考一帧
	CSFleshTest::FRig Rig;
	FCSFleshBodySpec Spec = CSFleshTest::Box(FVector(0, 0, 20), FVector(8.0, 6.0, 5.0), 2.0f);
	Spec.YoungsModulusKPa = 20.0f;
	const bool bMade = CSFleshTest::MakeRig(*this, { Spec }, [](UCSFleshSimComponent& Flesh) { Flesh.bContacts = false; }, Rig);
	if (!bMade) return false;

	const FCSFleshSetupData& Data = Rig.Flesh->GetSetupData();
	const FCSFleshFrameParams Params = Rig.Flesh->BuildFrameParams(CSFleshTest::FrameDt);
	TArray<FVector4f> CpuPositions = Data.RestPositions;
	TArray<FVector4f> CpuVelocities = Data.InitialVelocities;

	double Worst1 = 0.0;
	double Worst30 = 0.0;
	for (int32 Frame = 1; Frame <= 30; ++Frame)
	{
		Rig.Flesh->StepSimulation(CSFleshTest::FrameDt);
		if (!TestTrue(TEXT("CPU reference step"), CSFleshSetup::StepReferenceCpu(Data, Params, CpuPositions, CpuVelocities))) return false;
		if (Frame != 1 && Frame != 30) continue;
		TArray<FVector4f> GpuPositions;
		if (!TestTrue(TEXT("Readback"), Rig.Flesh->ReadbackPositionsSync(GpuPositions))) return false;
		(Frame == 1 ? Worst1 : Worst30) = CSFleshTest::MaxDistance(GpuPositions, CpuPositions);
	}
	AddInfo(FString::Printf(TEXT("GPU vs CPU max position difference: frame 1 %.2e cm, frame 30 %.2e cm"), Worst1, Worst30));
	TestTrue(TEXT("Frame 1 matches the CPU reference (< 1e-3 cm)"), Worst1 < 1e-3);
	TestTrue(TEXT("Frame 30 (on the ground) still matches (< 0.05 cm)"), Worst30 < 0.05);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshDropOnGroundTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.DropOnGround",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshDropOnGroundTest::RunTest(const FString& Parameters)
{
	CSFleshTest::FRig Rig;
	if (!CSFleshTest::MakeRig(*this, { CSFleshTest::Sphere(FVector(0, 0, 30), 10.0f, 2.0f) }, [](UCSFleshSimComponent&) {}, Rig)) return false;

	CSFleshTest::Step(Rig, 180);
	TArray<FVector4f> Positions;
	TArray<FVector4f> Velocities;
	if (!TestTrue(TEXT("Readback"), Rig.Flesh->ReadbackPositionsSync(Positions) && Rig.Flesh->ReadbackVelocitiesSync(Velocities))) return false;
	TestFalse(TEXT("Not halted"), Rig.Flesh->IsHalted());
	TestTrue(TEXT("No NaN"), CSFleshTest::AllFinite(Positions));

	const FCSFleshSetupData& Data = Rig.Flesh->GetSetupData();
	double MinZ = TNumericLimits<double>::Max();
	double MaxSpeed = 0.0;
	for (int32 P = 0; P < Positions.Num(); ++P)
	{
		MinZ = FMath::Min(MinZ, double(Positions[P].Z));
		MaxSpeed = FMath::Max(MaxSpeed, double(FVector3f(Velocities[P].X, Velocities[P].Y, Velocities[P].Z).Length()));
	}
	const double VolumeRatio = CSFleshSetup::BodyVolume(Data, 0, Positions) / Data.BodyRestVolumes[0];
	const FVector3d Com = CSFleshSetup::BodyCenterOfMass(Data, 0, Positions);
	const FVector3d ComVelocity = CSFleshSetup::BodyCenterOfMass(Data, 0, Velocities);
	AddInfo(FString::Printf(TEXT("after 3 s: lowest point z = %.3f cm, COM %s, COM velocity %s, max speed %.3f cm/s, volume ratio %.4f"),
		MinZ, *Com.ToString(), *ComVelocity.ToString(), MaxSpeed, VolumeRatio));
	TestTrue(TEXT("Resting on the ground, not through it (lowest z > -0.25 cm)"), MinZ > -0.25);
	TestTrue(TEXT("Stopped bouncing (|v_z| of the COM < 0.5 cm/s)"), FMath::Abs(ComVelocity.Z) < 0.5);
	// 已知残留：每个 substep 只迭代 2 次、没收敛的 Gauss-Seidel 让落地时接触面的摩擦力矩不对称，球会慢慢滚
	// （2026-11-12 实测：固定颜色顺序 ~1.9 cm/s，默认的前后交替 ~4.0 cm/s）。这里只卡住「不会更糟」：> 5 cm/s 就红。
	TestTrue(TEXT("Residual roll stays slow (horizontal COM speed < 5 cm/s)"), FVector2d(ComVelocity.X, ComVelocity.Y).Length() < 5.0);
	TestTrue(TEXT("Sags under its weight but keeps its volume (within 3%)"), FMath::Abs(VolumeRatio - 1.0) < 0.03);
	TestTrue(TEXT("COM below the rest radius (it squashed) but well above the ground"), Com.Z < 10.5 && Com.Z > 6.0);
	TestEqual(TEXT("No inverted tets"), CSFleshSetup::CountInvertedTets(Data, Positions), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshSqueezeRecoversTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.SqueezeRecovers",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshSqueezeRecoversTest::RunTest(const FString& Parameters)
{
	// P0 验收：挤压后松开，体积回到 rest ±1%，形状回到 rest
	CSFleshTest::FRig Rig;
	const bool bMade = CSFleshTest::MakeRig(*this, { CSFleshTest::Sphere(FVector(0, 0, 50), 10.0f, 2.0f) },
		[](UCSFleshSimComponent& Flesh)
		{
			Flesh.Gravity = FVector::ZeroVector;
			Flesh.bGround = false;
		}, Rig);
	if (!bMade) return false;

	const FCSFleshSetupData& Data = Rig.Flesh->GetSetupData();
	const FVector3d Center = CSFleshSetup::BodyCenterOfMass(Data, 0, Data.RestPositions);
	TArray<FVector4f> Squeezed = Data.RestPositions;
	for (FVector4f& P : Squeezed)
	{
		P.X = float(Center.X + (P.X - Center.X) * 1.15);
		P.Y = float(Center.Y + (P.Y - Center.Y) * 1.15);
		P.Z = float(Center.Z + (P.Z - Center.Z) * 0.70);
	}
	TArray<FVector4f> Still;
	Still.Init(FVector4f(0.0f, 0.0f, 0.0f, 0.0f), Data.NumParticles);
	const double SqueezedRatio = CSFleshSetup::BodyVolume(Data, 0, Squeezed) / Data.BodyRestVolumes[0];
	if (!TestTrue(TEXT("Reset to the squeezed state"), Rig.Flesh->ResetToState(Squeezed, Still))) return false;

	CSFleshTest::Step(Rig, 150);
	TArray<FVector4f> Positions;
	if (!TestTrue(TEXT("Readback"), Rig.Flesh->ReadbackPositionsSync(Positions))) return false;
	const double VolumeRatio = CSFleshSetup::BodyVolume(Data, 0, Positions) / Data.BodyRestVolumes[0];
	const FVector3d Shift = CSFleshSetup::BodyCenterOfMass(Data, 0, Positions) - Center;
	double ShapeError = 0.0;
	for (int32 P = 0; P < Positions.Num(); ++P)
	{
		const FVector3d Now(Positions[P].X, Positions[P].Y, Positions[P].Z);
		const FVector3d Rest(Data.RestPositions[P].X, Data.RestPositions[P].Y, Data.RestPositions[P].Z);
		ShapeError = FMath::Max(ShapeError, FVector3d::Dist(Now - Shift, Rest));
	}
	// 形状用四面体边长的相对误差量（与整体平移、转动无关：动量守恒下的软体照样能靠形变把自己转一个小角度）
	auto MaxEdgeStrain = [&Data](const TArray<FVector4f>& X)
	{
		double Worst = 0.0;
		for (const FUintVector4& Tet : Data.Tets)
		{
			const uint32 Ids[4] = { Tet.X, Tet.Y, Tet.Z, Tet.W };
			for (int32 A = 0; A < 4; ++A)
			{
				for (int32 B = A + 1; B < 4; ++B)
				{
					const FVector4f& PA = X[Ids[A]];
					const FVector4f& PB = X[Ids[B]];
					const FVector4f& RA = Data.RestPositions[Ids[A]];
					const FVector4f& RB = Data.RestPositions[Ids[B]];
					const double Now = FVector3d(PA.X - PB.X, PA.Y - PB.Y, PA.Z - PB.Z).Length();
					const double Rest = FVector3d(RA.X - RB.X, RA.Y - RB.Y, RA.Z - RB.Z).Length();
					Worst = FMath::Max(Worst, FMath::Abs(Now / Rest - 1.0));
				}
			}
		}
		return Worst;
	};
	const double SqueezedStrain = MaxEdgeStrain(Squeezed);
	const double Strain = MaxEdgeStrain(Positions);
	AddInfo(FString::Printf(TEXT("squeezed volume ratio %.4f -> %.4f after 2.5 s; max edge strain %.4f -> %.4f; max translation-only shape error %.3f cm; COM shift %.3f cm"),
		SqueezedRatio, VolumeRatio, SqueezedStrain, Strain, ShapeError, Shift.Length()));
	TestTrue(TEXT("The squeeze really changed the volume"), SqueezedRatio < 0.95);
	TestTrue(TEXT("Volume back to rest within 1%"), FMath::Abs(VolumeRatio - 1.0) < 0.01);
	TestTrue(TEXT("Shape back to rest (max tet edge strain < 1%)"), Strain < 0.01);
	TestTrue(TEXT("No drift (COM shift < 0.05 cm)"), Shift.Length() < 0.05);
	TestEqual(TEXT("No inverted tets"), CSFleshSetup::CountInvertedTets(Data, Positions), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshTwoSpheresCollideTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.TwoSpheresCollide",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshTwoSpheresCollideTest::RunTest(const FString& Parameters)
{
	// 失重的两颗肉球（一硬一软）相向 ±150 cm/s：逐帧读回，表面三角两两不相交；动量守恒；撞完分开。
	// 采样点（每块的迎面点、背面点、顶点、核心点）逐帧写 Saved/FleshSim/collide_samples.csv。
	FCSFleshBodySpec Hard = CSFleshTest::Sphere(FVector(-15, 0, 50), 10.0f, 2.0f, FVector(150, 0, 0));
	Hard.YoungsModulusKPa = 40.0f;
	FCSFleshBodySpec Soft = CSFleshTest::Sphere(FVector(15, 0, 51), 10.0f, 2.0f, FVector(-150, 0, 0));
	Soft.YoungsModulusKPa = 12.0f;
	CSFleshTest::FRig Rig;
	const bool bMade = CSFleshTest::MakeRig(*this, { Hard, Soft },
		[](UCSFleshSimComponent& Flesh)
		{
			Flesh.Gravity = FVector::ZeroVector;
			Flesh.bGround = false;
		}, Rig);
	if (!bMade) return false;
	const FCSFleshSetupData& Data = Rig.Flesh->GetSetupData();

	// 采样点：按 rest 位置挑
	struct FSample
	{
		const TCHAR* Name;
		int32 Particle;
		int32 Body;
	};
	TArray<FSample> Samples;
	for (int32 Body = 0; Body < 2; ++Body)
	{
		const FVector3d Com = CSFleshSetup::BodyCenterOfMass(Data, Body, Data.RestPositions);
		const double Toward = Body == 0 ? 1.0 : -1.0;   // 朝对方的方向
		int32 Front = INDEX_NONE, Back = INDEX_NONE, Top = INDEX_NONE, Core = INDEX_NONE;
		double BestFront = -1e30, BestBack = -1e30, BestTop = -1e30, BestCore = 1e30;
		for (int32 P = 0; P < Data.NumParticles; ++P)
		{
			if (int32(Data.ParticleBody[P]) != Body) continue;
			const FVector3d X = FVector3d(Data.RestPositions[P].X, Data.RestPositions[P].Y, Data.RestPositions[P].Z) - Com;
			const bool bSurface = Data.ParticleSurfSlot[P] != CS_FLESH_NOT_SURFACE;
			if (bSurface && X.X * Toward - FMath::Abs(X.Y) - FMath::Abs(X.Z) > BestFront) { BestFront = X.X * Toward - FMath::Abs(X.Y) - FMath::Abs(X.Z); Front = P; }
			if (bSurface && -X.X * Toward - FMath::Abs(X.Y) - FMath::Abs(X.Z) > BestBack) { BestBack = -X.X * Toward - FMath::Abs(X.Y) - FMath::Abs(X.Z); Back = P; }
			if (bSurface && X.Z - FMath::Abs(X.X) - FMath::Abs(X.Y) > BestTop) { BestTop = X.Z - FMath::Abs(X.X) - FMath::Abs(X.Y); Top = P; }
			if (!bSurface && X.Length() < BestCore) { BestCore = X.Length(); Core = P; }
		}
		if (Front != INDEX_NONE) Samples.Add({ TEXT("front"), Front, Body });
		if (Back != INDEX_NONE) Samples.Add({ TEXT("back"), Back, Body });
		if (Top != INDEX_NONE) Samples.Add({ TEXT("top"), Top, Body });
		if (Core != INDEX_NONE) Samples.Add({ TEXT("core"), Core, Body });
	}

	FString Csv = TEXT("frame,body,sample,x,y,z,offset_from_com_x,offset_from_com_y,offset_from_com_z,step_along_x,step_across,com_x,com_vx,volume_ratio,intersections\n");
	TArray<FVector4f> Previous = Data.RestPositions;
	const FVector3d MomentumBefore = CSFleshTest::BodyMomentum(Data, 0, Data.InitialVelocities) + CSFleshTest::BodyMomentum(Data, 1, Data.InitialVelocities);
	const double OneBodyMomentum = CSFleshTest::BodyMomentum(Data, 0, Data.InitialVelocities).Length();
	int32 TotalIntersections = 0;
	int32 FirstBadFrame = INDEX_NONE;
	double MinCenterDistance = TNumericLimits<double>::Max();
	double MinFrontToCore[2] = { 1e30, 1e30 };
	double ApproachSpeed = 300.0;
	double SeparationSpeed = 0.0;
	TArray<FVector4f> Positions;
	TArray<FVector4f> Velocities;
	bool bFinite = true;
	for (int32 Frame = 1; Frame <= 60; ++Frame)
	{
		Rig.Flesh->StepSimulation(CSFleshTest::FrameDt);
		if (!Rig.Flesh->ReadbackPositionsSync(Positions) || !Rig.Flesh->ReadbackVelocitiesSync(Velocities)) return TestTrue(TEXT("Readback"), false);
		bFinite = bFinite && CSFleshTest::AllFinite(Positions);
		const int32 Intersections = CSFleshSetup::CountInterBodyIntersections(Data, Positions);
		TotalIntersections += Intersections;
		if (Intersections > 0 && FirstBadFrame == INDEX_NONE) FirstBadFrame = Frame;

		FVector3d Com[2];
		FVector3d ComVelocity[2];
		double VolumeRatio[2];
		for (int32 Body = 0; Body < 2; ++Body)
		{
			Com[Body] = CSFleshSetup::BodyCenterOfMass(Data, Body, Positions);
			ComVelocity[Body] = CSFleshSetup::BodyCenterOfMass(Data, Body, Velocities);
			VolumeRatio[Body] = CSFleshSetup::BodyVolume(Data, Body, Positions) / Data.BodyRestVolumes[Body];
		}
		MinCenterDistance = FMath::Min(MinCenterDistance, FVector3d::Dist(Com[0], Com[1]));
		SeparationSpeed = ComVelocity[1].X - ComVelocity[0].X;

		for (const FSample& Sample : Samples)
		{
			const FVector3d X(Positions[Sample.Particle].X, Positions[Sample.Particle].Y, Positions[Sample.Particle].Z);
			const FVector3d Before(Previous[Sample.Particle].X, Previous[Sample.Particle].Y, Previous[Sample.Particle].Z);
			const FVector3d StepVector = X - Before;
			const FVector3d Offset = X - Com[Sample.Body];
			if (FCString::Strcmp(Sample.Name, TEXT("front")) == 0) MinFrontToCore[Sample.Body] = FMath::Min(MinFrontToCore[Sample.Body], FMath::Abs(Offset.X));
			Csv += FString::Printf(TEXT("%d,%d,%s,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.3f,%.5f,%d\n"),
				Frame, Sample.Body, Sample.Name, X.X, X.Y, X.Z, Offset.X, Offset.Y, Offset.Z, StepVector.X,
				FVector2d(StepVector.Y, StepVector.Z).Length(), Com[Sample.Body].X, ComVelocity[Sample.Body].X, VolumeRatio[Sample.Body], Intersections);
		}
		Previous = Positions;
	}
	const FString CsvPath = FPaths::ProjectSavedDir() / TEXT("FleshSim") / TEXT("collide_samples.csv");
	FFileHelper::SaveStringToFile(Csv, *CsvPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);

	const FVector3d MomentumAfter = CSFleshTest::BodyMomentum(Data, 0, Velocities) + CSFleshTest::BodyMomentum(Data, 1, Velocities);
	const double MomentumDrift = (MomentumAfter - MomentumBefore).Length() / FMath::Max(OneBodyMomentum, 1e-6);
	AddInfo(FString::Printf(TEXT("intersections %d (first bad frame %d); min COM distance %.2f cm; front point min |x - COM| %.2f / %.2f cm (rest 10); ")
		TEXT("separation speed %.1f cm/s after approach %.1f (restitution %.2f); momentum drift %.3f of one body; status VT %u bucket %u TV %u; %d passes/frame; CSV %s"),
		TotalIntersections, FirstBadFrame, MinCenterDistance, MinFrontToCore[0], MinFrontToCore[1], SeparationSpeed, ApproachSpeed,
		SeparationSpeed / ApproachSpeed, MomentumDrift, Rig.Flesh->GetStatusCount(CS_FLESH_STATUS_VT_OVERFLOW),
		Rig.Flesh->GetStatusCount(CS_FLESH_STATUS_BUCKET_OVERFLOW), Rig.Flesh->GetStatusCount(CS_FLESH_STATUS_TV_OVERFLOW),
		Rig.Flesh->GetLastFramePasses(), *CsvPath));
	TestTrue(TEXT("No NaN"), bFinite);
	TestEqual(TEXT("Surfaces never intersect (triangle pairs, every frame)"), TotalIntersections, 0);
	TestTrue(TEXT("They actually met (COM distance dropped below 20 cm = R1 + R2)"), MinCenterDistance < 20.0);
	TestTrue(TEXT("The contact squashed the front of the softer body"), MinFrontToCore[1] < 9.5);
	TestTrue(TEXT("They bounced apart"), SeparationSpeed > 0.0);
	// 动量校正之后剩下的是接触对两侧在不同时刻求值的不对称（一硬一软时最明显），动量校正管不到它：2026-11-12 实测 0.085
	// （交替颜色顺序）/ 0.050（固定顺序）；11-15 阻尼换成 Kelvin–Voigt 后 0.111（4 次迭代 0.031，8 次 0.010，不加阻尼 0.062）。
	// 不校正时是 0.66–0.71：阈值是用来抓「动量校正坏了」的，不是接触对称性的指标
	TestTrue(TEXT("Momentum conserved within 15% of one body's momentum"), MomentumDrift < 0.15);
	TestEqual(TEXT("No inverted tets"), CSFleshSetup::CountInvertedTets(Data, Positions), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshStackTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.StackOnGround",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshStackTest::RunTest(const FString& Parameters)
{
	// 四块软盒子（越往上越小、绕竖轴各转一个角度）先后落下叠成一摞：全程不相交、不炸、不翻、最后停住、摞着不倒。
	// （第一版摞的是球与斜放的盒子：球摞在球 / 斜面上本来就站不住，滚走是物理不是 bug —— 2026-11-12 实测轨迹。）
	TArray<FCSFleshBodySpec> Bodies;
	Bodies.Add(CSFleshTest::Box(FVector(0, 0, 7), FVector(10.0, 10.0, 6.0), 2.0f));
	Bodies.Add(CSFleshTest::Box(FVector(1, -1, 25), FVector(8.0, 8.0, 5.0), 2.0f, FRotator(0.0, 25.0, 0.0)));
	Bodies.Add(CSFleshTest::Box(FVector(-1, 1, 41), FVector(6.0, 7.0, 4.0), 2.0f, FRotator(0.0, -15.0, 0.0)));
	Bodies.Add(CSFleshTest::Box(FVector(0, 0, 55), FVector(4.0, 4.0, 4.0), 2.0f, FRotator(0.0, 40.0, 0.0)));
	Bodies[1].YoungsModulusKPa = 20.0f;
	Bodies[3].YoungsModulusKPa = 12.0f;
	// 阻尼 0.02 s：Kelvin–Voigt 是刚度比例的，阻尼比 ≈ kd·ω/2，软盒子叠堆整体摇晃（约 1.3 Hz）在默认 0.002 s 时只有 1%，
	// 4 秒后还以 18 cm/s 晃、摩擦 0.3 时顶上那块晃着晃着滑掉（42 cm）。原来那版阻尼对受压整块的转动也有阻尼，把它压住了。
	// 0.02 s（低频约 10%，软组织的量级）时摩擦 0.3 就摞得住、停得下来（Diagnostics.StackSweep，2026-11-15）
	for (FCSFleshBodySpec& Spec : Bodies) Spec.Damping = 0.02f;
	CSFleshTest::FRig Rig;
	if (!CSFleshTest::MakeRig(*this, Bodies, [](UCSFleshSimComponent&) {}, Rig)) return false;
	const FCSFleshSetupData& Data = Rig.Flesh->GetSetupData();

	int32 TotalIntersections = 0;
	TArray<FVector4f> Positions;
	for (int32 Frame = 1; Frame <= 240; ++Frame)
	{
		Rig.Flesh->StepSimulation(CSFleshTest::FrameDt);
		if (Frame % 10 != 0) continue;
		if (!TestTrue(TEXT("Readback"), Rig.Flesh->ReadbackPositionsSync(Positions))) return false;
		const int32 Intersections = CSFleshSetup::CountInterBodyIntersections(Data, Positions);
		TotalIntersections += Intersections;
		FString Track = FString::Printf(TEXT("frame %3d: intersections %d |"), Frame, Intersections);
		for (int32 Body = 0; Body < Data.NumBodies; ++Body)
		{
			const FVector3d Com = CSFleshSetup::BodyCenterOfMass(Data, Body, Positions);
			Track += FString::Printf(TEXT(" b%d (%.1f, %.1f, %.1f)"), Body, Com.X, Com.Y, Com.Z);
		}
		AddInfo(Track);
	}
	TArray<FVector4f> Velocities;
	if (!TestTrue(TEXT("Velocity readback"), Rig.Flesh->ReadbackVelocitiesSync(Velocities))) return false;
	double MaxSpeed = 0.0;
	double MinZ = 1e30;
	for (int32 P = 0; P < Positions.Num(); ++P)
	{
		MaxSpeed = FMath::Max(MaxSpeed, double(FVector3f(Velocities[P].X, Velocities[P].Y, Velocities[P].Z).Length()));
		MinZ = FMath::Min(MinZ, double(Positions[P].Z));
	}
	FString Heights;
	for (int32 Body = 0; Body < Data.NumBodies; ++Body)
	{
		Heights += FString::Printf(TEXT("%.1f "), CSFleshSetup::BodyCenterOfMass(Data, Body, Positions).Z);
	}
	AddInfo(FString::Printf(TEXT("%d particles, intersections %d, max speed %.2f cm/s, lowest z %.3f, COM heights %s, status VT %u bucket %u TV %u, %d passes/frame"),
		Data.NumParticles, TotalIntersections, MaxSpeed, MinZ, *Heights, Rig.Flesh->GetStatusCount(CS_FLESH_STATUS_VT_OVERFLOW),
		Rig.Flesh->GetStatusCount(CS_FLESH_STATUS_BUCKET_OVERFLOW), Rig.Flesh->GetStatusCount(CS_FLESH_STATUS_TV_OVERFLOW),
		Rig.Flesh->GetLastFramePasses()));
	TestTrue(TEXT("No NaN"), CSFleshTest::AllFinite(Positions));
	TestFalse(TEXT("Not halted"), Rig.Flesh->IsHalted());
	TestEqual(TEXT("Surfaces never intersect (sampled every 10 frames)"), TotalIntersections, 0);
	TestEqual(TEXT("No inverted tets"), CSFleshSetup::CountInvertedTets(Data, Positions), 0);
	TestTrue(TEXT("Nothing fell through the ground"), MinZ > -0.25);
	TestTrue(TEXT("The pile settled (max speed < 5 cm/s)"), MaxSpeed < 5.0);
	// 摞着没倒：每块的质心比下面那块高，且相对下面那块的水平滑移 < 6 cm。
	// 已知残留：没收敛的 Gauss-Seidel 在持续接触面上留下方向性偏差，摩擦把它变成慢慢打滑（2026-11-12 实测，交替颜色顺序：
	// 三块依次滑 0.2 / 1.9 / 4.6 cm；固定顺序时最上面那块滑 42 cm 掉下去，见 Diagnostics.StackSweep）。
	for (int32 Body = 1; Body < Data.NumBodies; ++Body)
	{
		const FVector3d Below = CSFleshSetup::BodyCenterOfMass(Data, Body - 1, Positions);
		const FVector3d Above = CSFleshSetup::BodyCenterOfMass(Data, Body, Positions);
		const FVector3d Start = CSFleshSetup::BodyCenterOfMass(Data, Body, Data.RestPositions) - CSFleshSetup::BodyCenterOfMass(Data, Body - 1, Data.RestPositions);
		const double Slide = FVector2d(Above.X - Below.X - Start.X, Above.Y - Below.Y - Start.Y).Length();
		AddInfo(FString::Printf(TEXT("box %d slid %.2f cm on box %d, height above it %.1f cm"), Body, Slide, Body - 1, Above.Z - Below.Z));
		TestTrue(FString::Printf(TEXT("Box %d stays on top of box %d"), Body, Body - 1), Above.Z > Below.Z + 3.0 && Slide < 6.0);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshPileInBoxTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.PileInBox",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshPileInBoxTest::RunTest(const FString& Parameters)
{
	// 设计稿 P1 的验收场景「十个肉块落箱成堆」：十块软硬不一的球 / 椭球落进 50 × 50 cm 的箱子（地面 + 四面墙），
	// 逐 10 帧数表面三角相交，最后不炸、不翻、都在箱子里、停住；顺手拍三张图（Saved/FleshSimShots/pile_*.png）。
	TArray<FCSFleshBodySpec> Bodies;
	FRandomStream Random(1112);
	const FVector Slots[] = {
		FVector(-10, -10, 12), FVector(10, -10, 12), FVector(-10, 10, 12), FVector(10, 10, 12),
		FVector(-7, -9, 32), FVector(12, -8, 32), FVector(-9, 12, 32), FVector(8, 9, 32),
		FVector(-6, 1, 52), FVector(7, -2, 52),
	};
	const FLinearColor Tints[] = { FLinearColor(0.82f, 0.32f, 0.30f), FLinearColor(0.95f, 0.78f, 0.62f), FLinearColor(0.70f, 0.22f, 0.25f) };
	for (int32 K = 0; K < UE_ARRAY_COUNT(Slots); ++K)
	{
		FCSFleshBodySpec Spec = (K % 3 == 1)
			? CSFleshTest::Sphere(Slots[K], 6.5f, 2.0f)
			: CSFleshTest::Sphere(Slots[K], 7.0f, 2.0f);
		if (K % 3 != 1)
		{
			Spec.Shape = ECSFleshShape::Ellipsoid;
			Spec.Extent = FVector(7.0, 5.5, 5.0);
			Spec.Transform.SetRotation(FQuat(FRotator(0.0, Random.FRandRange(0.0, 180.0), 0.0)));
		}
		Spec.YoungsModulusKPa = Random.FRandRange(10.0f, 40.0f);
		Spec.Color = Tints[K % 3];
		Bodies.Add(Spec);
	}
	CSFleshTest::FRig Rig;
	const bool bMade = CSFleshTest::MakeRig(*this, Bodies,
		[](UCSFleshSimComponent& Flesh)
		{
			Flesh.bWalls = true;
			Flesh.WallHalfExtent = FVector2D(25.0, 25.0);
		}, Rig, true);
	if (!bMade) return false;
	const FCSFleshSetupData& Data = Rig.Flesh->GetSetupData();

	// 出图用的灯、地板、两面看得见的墙（墙本身是解析平面，不画）
	ADirectionalLight* Sun = Rig.World->SpawnActor<ADirectionalLight>(FVector(0.0, 0.0, 600.0), FRotator::ZeroRotator);
	Sun->GetLightComponent()->SetMobility(EComponentMobility::Movable);
	Sun->GetLightComponent()->SetIntensity(10.0f);
	Sun->SetActorRotation(FRotator(-45.0, 125.0, 0.0));   // 从相机身后斜打过来
	CSFleshTest::SpawnProp(Rig.World, TEXT("/Engine/BasicShapes/Plane.Plane"), FVector::ZeroVector, FVector(3.0));
	CSFleshTest::SpawnProp(Rig.World, TEXT("/Engine/BasicShapes/Cube.Cube"), FVector(0.0, 26.0, 15.0), FVector(0.52, 0.02, 0.3));
	CSFleshTest::SpawnProp(Rig.World, TEXT("/Engine/BasicShapes/Cube.Cube"), FVector(-26.0, 0.0, 15.0), FVector(0.02, 0.52, 0.3));
	const FVector Eye(70.0, -95.0, 85.0);
	const FVector Target(0.0, 0.0, 12.0);

	int32 TotalIntersections = 0;
	int32 FirstBad = INDEX_NONE;
	TArray<FVector4f> Positions;
	for (int32 Frame = 1; Frame <= 300; ++Frame)
	{
		Rig.Flesh->StepSimulation(CSFleshTest::FrameDt);
		if (Frame == 20 || Frame == 300)
		{
			TestTrue(TEXT("Shot saved"), CSFleshTest::SaveShot(CSFleshTest::Capture(Rig.World, Eye, Target), FString::Printf(TEXT("pile_f%03d.png"), Frame)));
		}
		if (Frame % 10 != 0) continue;
		if (!TestTrue(TEXT("Readback"), Rig.Flesh->ReadbackPositionsSync(Positions))) return false;
		const int32 Intersections = CSFleshSetup::CountInterBodyIntersections(Data, Positions);
		TotalIntersections += Intersections;
		if (Intersections > 0 && FirstBad == INDEX_NONE) FirstBad = Frame;
	}
	TArray<FVector4f> Velocities;
	if (!TestTrue(TEXT("Velocity readback"), Rig.Flesh->ReadbackVelocitiesSync(Velocities))) return false;
	double MaxSpeed = 0.0;
	double MaxComSpeed = 0.0;
	FBox3d Extent(ForceInit);
	for (int32 P = 0; P < Positions.Num(); ++P)
	{
		MaxSpeed = FMath::Max(MaxSpeed, double(FVector3f(Velocities[P].X, Velocities[P].Y, Velocities[P].Z).Length()));
		Extent += FVector3d(Positions[P].X, Positions[P].Y, Positions[P].Z);
	}
	for (int32 Body = 0; Body < Data.NumBodies; ++Body) MaxComSpeed = FMath::Max(MaxComSpeed, CSFleshSetup::BodyCenterOfMass(Data, Body, Velocities).Length());
	AddInfo(FString::Printf(TEXT("%d bodies, %d particles, %d tets, %d colors; intersections %d (first bad frame %d); extent %s; max speed %.2f, max body speed %.2f cm/s; status VT %u bucket %u TV %u; %d passes/frame"),
		Data.NumBodies, Data.NumParticles, Data.Tets.Num(), Data.ColorRanges.Num(), TotalIntersections, FirstBad, *Extent.ToString(), MaxSpeed, MaxComSpeed,
		Rig.Flesh->GetStatusCount(CS_FLESH_STATUS_VT_OVERFLOW), Rig.Flesh->GetStatusCount(CS_FLESH_STATUS_BUCKET_OVERFLOW),
		Rig.Flesh->GetStatusCount(CS_FLESH_STATUS_TV_OVERFLOW), Rig.Flesh->GetLastFramePasses()));
	TestTrue(TEXT("No NaN"), CSFleshTest::AllFinite(Positions));
	TestFalse(TEXT("Not halted"), Rig.Flesh->IsHalted());
	TestEqual(TEXT("Surfaces never intersect (sampled every 10 frames)"), TotalIntersections, 0);
	TestEqual(TEXT("No inverted tets"), CSFleshSetup::CountInvertedTets(Data, Positions), 0);
	TestTrue(TEXT("Everything stayed in the box"), Extent.Min.X > -25.5 && Extent.Max.X < 25.5 && Extent.Min.Y > -25.5 && Extent.Max.Y < 25.5 && Extent.Min.Z > -0.25);
	TestTrue(TEXT("The pile settled (every body slower than 5 cm/s)"), MaxComSpeed < 5.0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshDeterminismTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.Determinism",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshDeterminismTest::RunTest(const FString& Parameters)
{
	// 接触的求和顺序与调度无关：同一段对撞跑两遍逐位相同，r.RDG.ImmediateMode=1 再跑一遍也逐位相同
	CSFleshTest::FRig Rig;
	const bool bMade = CSFleshTest::MakeRig(*this,
		{ CSFleshTest::Sphere(FVector(-13, 0, 40), 9.0f, 2.0f, FVector(160, 0, 0)), CSFleshTest::Sphere(FVector(13, 1, 41), 9.0f, 2.0f, FVector(-160, 0, 0)) },
		[](UCSFleshSimComponent&) {}, Rig);
	if (!bMade) return false;

	auto Run = [&](TArray<FVector4f>& Out)
	{
		Rig.Flesh->ResetToRest();
		CSFleshTest::Step(Rig, 40);
		return Rig.Flesh->ReadbackPositionsSync(Out);
	};
	TArray<FVector4f> A;
	TArray<FVector4f> B;
	TArray<FVector4f> C;
	if (!TestTrue(TEXT("Run 1"), Run(A)) || !TestTrue(TEXT("Run 2"), Run(B))) return false;
	TestTrue(TEXT("Two runs are bit-identical"), A.Num() == B.Num() && FMemory::Memcmp(A.GetData(), B.GetData(), A.Num() * sizeof(FVector4f)) == 0);

	IConsoleVariable* Immediate = IConsoleManager::Get().FindConsoleVariable(TEXT("r.RDG.ImmediateMode"));
	if (Immediate)
	{
		const int32 Saved = Immediate->GetInt();
		Immediate->Set(1, ECVF_SetByCode);
		const bool bRan = Run(C);
		Immediate->Set(Saved, ECVF_SetByCode);
		if (TestTrue(TEXT("Run 3 (immediate mode)"), bRan))
		{
			TestTrue(TEXT("r.RDG.ImmediateMode=1 is bit-identical too"), A.Num() == C.Num() && FMemory::Memcmp(A.GetData(), C.GetData(), A.Num() * sizeof(FVector4f)) == 0);
		}
	}
	else
	{
		AddWarning(TEXT("r.RDG.ImmediateMode is not available in this build; skipped the immediate-mode run."));
	}
	TestTrue(TEXT("The run is not trivially still (the spheres moved)"), CSFleshTest::MaxDistance(A, Rig.Flesh->GetSetupData().RestPositions) > 1.0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshNoBlockingTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.NoBlockingFlush",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshNoBlockingTest::RunTest(const FString& Parameters)
{
	CSFleshTest::FRig Rig;
	const bool bMade = CSFleshTest::MakeRig(*this,
		{ CSFleshTest::Sphere(FVector(-13, 0, 30), 9.0f, 2.0f, FVector(100, 0, 0)), CSFleshTest::Sphere(FVector(13, 0, 30), 9.0f, 2.0f) },
		[](UCSFleshSimComponent&) {}, Rig, true);
	if (!bMade) return false;
	const int64 FlushesBefore = UCSMesh::GetBlockingFlushCount();
	CSFleshTest::Step(Rig, 120);
	TestEqual(TEXT("Stepping 120 frames blocks the game thread zero times"), UCSMesh::GetBlockingFlushCount() - FlushesBefore, int64(0));
	FlushRenderingCommands();
	TestEqual(TEXT("All 120 frames ran"), Rig.Flesh->GetSimulatedFrameCount(), 120);
	return true;
}

// -----------------------------------------------------------------------------
// 出图：ACSFleshActor 的默认场景（两颗肉球对撞后落地），真渲染几帧存到 Saved/FleshSimShots/。
// 断言只管「渲染路径真的画出了肉」；形状与接触看图。
// -----------------------------------------------------------------------------

}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshVisualCaptureTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.VisualCapture",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshVisualCaptureTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("Editor test world"), World)) return false;

	ADirectionalLight* Sun = World->SpawnActor<ADirectionalLight>(FVector(0.0, 0.0, 600.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("Sun"), Sun)) return false;
	Sun->GetLightComponent()->SetMobility(EComponentMobility::Movable);
	Sun->GetLightComponent()->SetIntensity(10.0f);
	// 生成之后再定朝向：模板根组件自带 −90° 俯仰，SpawnActor 里给的角度会被叠掉
	Sun->SetActorRotation(FRotator(-40.0, 115.0, 0.0));   // 从相机身后斜打过来
	CSFleshTest::SpawnProp(World, TEXT("/Engine/BasicShapes/Plane.Plane"), FVector::ZeroVector, FVector(6.0));

	ACSFleshActor* Flesh = World->SpawnActor<ACSFleshActor>(FVector::ZeroVector, FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("Flesh actor"), Flesh)) return false;
	Flesh->FleshComponent->bSimulate = false;
	Flesh->RebuildFlesh();
	if (!TestTrue(TEXT("Default flesh scene is simulating"), Flesh->FleshComponent->IsSimulationReady())) return false;

	const FVector Eye(0.0, -150.0, 70.0);
	const FVector Target(0.0, 0.0, 22.0);
	const int32 ShotFrames[] = { 0, 6, 10, 16, 40, 120 };
	int32 Frame = 0;
	TArray<FColor> First;
	for (const int32 ShotFrame : ShotFrames)
	{
		for (; Frame < ShotFrame; ++Frame) Flesh->FleshComponent->StepSimulation(CSFleshTest::FrameDt);
		const TArray<FColor> Lit = CSFleshTest::Capture(World, Eye, Target);
		TestTrue(TEXT("Shot saved"), CSFleshTest::SaveShot(Lit, FString::Printf(TEXT("flesh_collide_f%03d.png"), ShotFrame)));
		if (First.IsEmpty()) First = Lit;
	}

	// 肉藏起来再拍一张：差异像素就是肉画出来的那部分
	Flesh->RenderComponent->SetVisibility(false);
	const TArray<FColor> Without = CSFleshTest::Capture(World, Eye, Target);
	int32 Different = 0;
	for (int32 I = 0; I < FMath::Min(First.Num(), Without.Num()); ++I)
	{
		const FColor& L = First[I];
		const FColor& W = Without[I];
		Different += (FMath::Abs(L.R - W.R) + FMath::Abs(L.G - W.G) + FMath::Abs(L.B - W.B)) > 24 ? 1 : 0;
	}
	AddInfo(FString::Printf(TEXT("%d pixels belong to the flesh in the first shot; shots in %s"), Different,
		*(FPaths::ProjectSavedDir() / TEXT("FleshSimShots"))));
	TestTrue(TEXT("The flesh is actually drawn (> 1% of the frame)"), Different > CSFleshTest::ShotWidth * CSFleshTest::ShotHeight / 100);
	TestFalse(TEXT("Not halted"), Flesh->FleshComponent->IsHalted());
	return true;
}

// -----------------------------------------------------------------------------
// 诊断（不设门槛，只记数）：CPU 参考上的挤压回弹，迭代数从 1 到 64，看动量漂移是「没收敛」还是「有 bug」。
// 失重、无地面、无接触：精确解下质心速度与角动量恒为零。
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshCpuSqueezeConvergenceTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.Diagnostics.CpuSqueezeConvergence",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSFleshCpuSqueezeConvergenceTest::RunTest(const FString& Parameters)
{
	FCSFleshSetupOptions Options;
	Options.Bodies = { CSFleshTest::Sphere(FVector::ZeroVector, 10.0f, 2.0f) };
	FCSFleshSetupData Data;
	if (!TestTrue(TEXT("Setup data"), CSFleshSetup::BuildSetupData(Options, Data))) return false;
	const FVector3d Center = CSFleshSetup::BodyCenterOfMass(Data, 0, Data.RestPositions);
	TArray<FVector4f> Squeezed = Data.RestPositions;
	for (FVector4f& P : Squeezed)
	{
		P.X = float(Center.X + (P.X - Center.X) * 1.15);
		P.Y = float(Center.Y + (P.Y - Center.Y) * 1.15);
		P.Z = float(Center.Z + (P.Z - Center.Z) * 0.70);
	}

	// (substep 数, 迭代数, 对称)：同一行里 substep × 迭代 = 每帧的扫描次数
	const FIntVector Configs[] = {
		FIntVector(8, 1, 0), FIntVector(8, 2, 0), FIntVector(16, 1, 0),
		FIntVector(8, 4, 0), FIntVector(16, 2, 0), FIntVector(32, 1, 0),
		FIntVector(8, 8, 0), FIntVector(16, 4, 0), FIntVector(32, 2, 0), FIntVector(64, 1, 0),
		FIntVector(8, 16, 0), FIntVector(32, 4, 0), FIntVector(64, 2, 0),
		FIntVector(8, 2, 1), FIntVector(32, 2, 1),
	};
	for (const FIntVector& Config : Configs)
	{
		const int32 Iterations = Config.Y;
		const bool bSymmetric = Config.Z != 0;
		{
			FCSFleshFrameParams Params;
			Params.Gravity = FVector3f::ZeroVector;
			Params.Planes.Reset();
			Params.bContacts = false;
			Params.Materials = Data.Materials;
			Params.Substeps = Config.X;
			Params.Iterations = Iterations;
			Params.bSymmetricSweeps = bSymmetric;
			Params.SubstepDt = CSFleshTest::FrameDt / float(Params.Substeps);
			TArray<FVector4f> Positions = Squeezed;
			TArray<FVector4f> Velocities;
			Velocities.Init(FVector4f(0, 0, 0, 0), Data.NumParticles);
			for (int32 Frame = 0; Frame < 6; ++Frame) CSFleshSetup::StepReferenceCpu(Data, Params, Positions, Velocities);

			// 质心速度、绕质心的角动量
			const FVector3d Com = CSFleshSetup::BodyCenterOfMass(Data, 0, Positions);
			const FVector3d ComVelocity = CSFleshSetup::BodyCenterOfMass(Data, 0, Velocities);
			FVector3d Angular = FVector3d::ZeroVector;
			double KineticEnergy = 0.0;
			for (int32 P = 0; P < Data.NumParticles; ++P)
			{
				const double M = 1.0 / double(Data.RestPositions[P].W);
				const FVector3d X = FVector3d(Positions[P].X, Positions[P].Y, Positions[P].Z) - Com;
				const FVector3d V(Velocities[P].X, Velocities[P].Y, Velocities[P].Z);
				Angular += FVector3d::CrossProduct(X, V) * M;
				KineticEnergy += 0.5 * M * V.SquaredLength();
			}
			AddInfo(FString::Printf(TEXT("%s %2d substeps x %2d iterations (%3d sweeps): |v_com| %.4f cm/s, |L| %.4f, KE %.1f, volume %.4f"),
				bSymmetric ? TEXT("symmetric") : TEXT("fixed    "), Config.X, Iterations, Config.X * Iterations, ComVelocity.Length(),
				Angular.Length(), KineticEnergy, CSFleshSetup::BodyVolume(Data, 0, Positions) / Data.BodyRestVolumes[0]));
		}
	}
	return true;
}

// -----------------------------------------------------------------------------
// 诊断（不设门槛）：耗时。落箱场景三档体量，120 帧的墙钟时间（帧末等 GPU 空闲）÷ 帧数 —— 含渲染线程录图，是上限。
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshTimingTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.Diagnostics.Timing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshTimingTest::RunTest(const FString& Parameters)
{
	struct FCase
	{
		const TCHAR* Name;
		int32 Count;
		float Cell;
		TFunction<void(UCSFleshSimComponent&)> Tweak;
	};
	const TArray<FCase> Cases = {
		{ TEXT("10 bodies, cell 2 cm"), 10, 2.0f, [](UCSFleshSimComponent&) {} },
		{ TEXT("  - no contacts"), 10, 2.0f, [](UCSFleshSimComponent& F) { F.bContacts = false; } },
		{ TEXT("  - detect every 4"), 10, 2.0f, [](UCSFleshSimComponent& F) { F.DetectEvery = 4; } },
		{ TEXT("  - no momentum fix"), 10, 2.0f, [](UCSFleshSimComponent& F) { F.bConserveMomentum = false; } },
		{ TEXT("  - 1 iteration"), 10, 2.0f, [](UCSFleshSimComponent& F) { F.Iterations = 1; } },
		{ TEXT("  - 4 substeps"), 10, 2.0f, [](UCSFleshSimComponent& F) { F.Substeps = 4; } },
		{ TEXT("40 bodies, cell 2 cm"), 40, 2.0f, [](UCSFleshSimComponent&) {} },
		{ TEXT("10 bodies, cell 1 cm"), 10, 1.0f, [](UCSFleshSimComponent&) {} },
	};
	for (const FCase& Case : Cases)
	{
		TArray<FCSFleshBodySpec> Bodies;
		FRandomStream Random(7);
		const int32 PerLayer = 4;
		const double Half = Case.Count > 10 ? 45.0 : 25.0;
		for (int32 K = 0; K < Case.Count; ++K)
		{
			const int32 Layer = K / PerLayer;
			const int32 InLayer = K % PerLayer;
			const FVector Center((InLayer % 2 == 0 ? -1.0 : 1.0) * (Half * 0.45) + Random.FRandRange(-3.0, 3.0),
				(InLayer < 2 ? -1.0 : 1.0) * (Half * 0.45) + Random.FRandRange(-3.0, 3.0), 12.0 + Layer * 20.0);
			FCSFleshBodySpec Spec = CSFleshTest::Sphere(Center, 7.0f, Case.Cell);
			Spec.YoungsModulusKPa = Random.FRandRange(10.0f, 40.0f);
			Bodies.Add(Spec);
		}
		CSFleshTest::FRig Rig;
		const bool bMade = CSFleshTest::MakeRig(*this, Bodies,
			[Half, &Case](UCSFleshSimComponent& Flesh)
			{
				Flesh.bWalls = true;
				Flesh.WallHalfExtent = FVector2D(Half, Half);
				Case.Tweak(Flesh);
			}, Rig);
		if (!bMade) return false;

		auto WaitGpu = []()
		{
			ENQUEUE_RENDER_COMMAND(CSFleshTimingIdle)([](FRHICommandListImmediate& RHICmdList) { RHICmdList.SubmitAndBlockUntilGPUIdle(); });
			FlushRenderingCommands();
		};
		CSFleshTest::Step(Rig, 20);   // 预热（shader、池化 buffer）
		WaitGpu();
		const int32 Frames = 120;
		const double Start = FPlatformTime::Seconds();
		CSFleshTest::Step(Rig, Frames);
		WaitGpu();
		const double Milliseconds = (FPlatformTime::Seconds() - Start) * 1000.0 / Frames;
		const FCSFleshSetupData& Data = Rig.Flesh->GetSetupData();
		// 渲染线程上录图 + 执行（不等 GPU）的时间：单独再跑一段、每帧量一次 SimulateFrame 所在命令的耗时太绕，
		// 这里用「每帧都等 GPU 空闲」对照：两者差不多 ⇒ GPU 不是瓶颈；后者大得多 ⇒ 时间在 GPU 上。
		const double StartSerial = FPlatformTime::Seconds();
		for (int32 Frame = 0; Frame < 30; ++Frame)
		{
			Rig.Flesh->StepSimulation(CSFleshTest::FrameDt);
			WaitGpu();
		}
		const double SerialMilliseconds = (FPlatformTime::Seconds() - StartSerial) * 1000.0 / 30.0;
		AddInfo(FString::Printf(TEXT("%-22s %6d particles, %6d tets, %5d surface triangles, %2d colors, %3d passes/frame: %.3f ms/frame pipelined, %.3f ms/frame waiting for the GPU each frame, render thread %.3f ms"),
			Case.Name, Data.NumParticles, Data.Tets.Num(), Data.SurfTris.Num(), Data.ColorRanges.Num(), Rig.Flesh->GetLastFramePasses(), Milliseconds, SerialMilliseconds,
			Rig.Flesh->GetLastFrameRenderThreadMs()));
	}
	return true;
}

// -----------------------------------------------------------------------------
// 诊断（不设门槛）：录逐帧图给人看 —— 两颗肉球对撞落地、十块肉落箱，存 Saved/FleshSimShots/seq_*/f####.png，
// 再用 ffmpeg 拼成视频。不进常规回归（每帧一次离屏渲染，慢）。
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshRecordFramesTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.Diagnostics.RecordFrames",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshRecordFramesTest::RunTest(const FString& Parameters)
{
	auto Record = [this](UWorld* World, UCSFleshSimComponent* Flesh, const TCHAR* Folder, int32 Frames, const FVector& Eye, const FVector& Target)
	{
		int32 Saved = 0;
		for (int32 Frame = 0; Frame < Frames; ++Frame)
		{
			if (Frame > 0) Flesh->StepSimulation(CSFleshTest::FrameDt);
			Saved += CSFleshTest::SaveShot(CSFleshTest::Capture(World, Eye, Target), FString::Printf(TEXT("%s/f%04d.png"), Folder, Frame)) ? 1 : 0;
		}
		TestEqual(FString::Printf(TEXT("%s: every frame saved"), Folder), Saved, Frames);
	};

	// 一：ACSFleshActor 的默认场景（一硬一软两颗肉球对撞后落地）
	{
		UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
		if (!TestNotNull(TEXT("World"), World)) return false;
		ADirectionalLight* Sun = World->SpawnActor<ADirectionalLight>(FVector(0.0, 0.0, 600.0), FRotator::ZeroRotator);
		Sun->GetLightComponent()->SetMobility(EComponentMobility::Movable);
		Sun->GetLightComponent()->SetIntensity(10.0f);
		Sun->SetActorRotation(FRotator(-40.0, 115.0, 0.0));
		CSFleshTest::SpawnProp(World, TEXT("/Engine/BasicShapes/Plane.Plane"), FVector::ZeroVector, FVector(6.0));
		ACSFleshActor* Actor = World->SpawnActor<ACSFleshActor>(FVector::ZeroVector, FRotator::ZeroRotator);
		Actor->FleshComponent->bSimulate = false;
		Actor->RebuildFlesh();
		if (!TestTrue(TEXT("Collide scene ready"), Actor->FleshComponent->IsSimulationReady())) return false;
		Record(World, Actor->FleshComponent, TEXT("seq_collide"), 150, FVector(0.0, -120.0, 55.0), FVector(0.0, 0.0, 22.0));
	}

	// 二：十块肉落箱（同 PileInBox）
	{
		TArray<FCSFleshBodySpec> Bodies;
		FRandomStream Random(1112);
		const FVector Slots[] = {
			FVector(-10, -10, 12), FVector(10, -10, 12), FVector(-10, 10, 12), FVector(10, 10, 12),
			FVector(-7, -9, 32), FVector(12, -8, 32), FVector(-9, 12, 32), FVector(8, 9, 32),
			FVector(-6, 1, 52), FVector(7, -2, 52),
		};
		const FLinearColor Tints[] = { FLinearColor(0.82f, 0.32f, 0.30f), FLinearColor(0.95f, 0.78f, 0.62f), FLinearColor(0.70f, 0.22f, 0.25f) };
		for (int32 K = 0; K < UE_ARRAY_COUNT(Slots); ++K)
		{
			FCSFleshBodySpec Spec = CSFleshTest::Sphere(Slots[K], K % 3 == 1 ? 6.5f : 7.0f, 2.0f);
			if (K % 3 != 1)
			{
				Spec.Shape = ECSFleshShape::Ellipsoid;
				Spec.Extent = FVector(7.0, 5.5, 5.0);
				Spec.Transform.SetRotation(FQuat(FRotator(0.0, Random.FRandRange(0.0, 180.0), 0.0)));
			}
			Spec.YoungsModulusKPa = Random.FRandRange(10.0f, 40.0f);
			Spec.Color = Tints[K % 3];
			Bodies.Add(Spec);
		}
		CSFleshTest::FRig Rig;
		const bool bMade = CSFleshTest::MakeRig(*this, Bodies,
			[](UCSFleshSimComponent& Flesh)
			{
				Flesh.bWalls = true;
				Flesh.WallHalfExtent = FVector2D(25.0, 25.0);
			}, Rig, true);
		if (!bMade) return false;
		ADirectionalLight* Sun = Rig.World->SpawnActor<ADirectionalLight>(FVector(0.0, 0.0, 600.0), FRotator::ZeroRotator);
		Sun->GetLightComponent()->SetMobility(EComponentMobility::Movable);
		Sun->GetLightComponent()->SetIntensity(10.0f);
		Sun->SetActorRotation(FRotator(-45.0, 125.0, 0.0));
		CSFleshTest::SpawnProp(Rig.World, TEXT("/Engine/BasicShapes/Plane.Plane"), FVector::ZeroVector, FVector(3.0));
		CSFleshTest::SpawnProp(Rig.World, TEXT("/Engine/BasicShapes/Cube.Cube"), FVector(0.0, 26.0, 15.0), FVector(0.52, 0.02, 0.3));
		CSFleshTest::SpawnProp(Rig.World, TEXT("/Engine/BasicShapes/Cube.Cube"), FVector(-26.0, 0.0, 15.0), FVector(0.02, 0.52, 0.3));
		Record(Rig.World, Rig.Flesh, TEXT("seq_pile"), 180, FVector(70.0, -95.0, 85.0), FVector(0.0, 0.0, 14.0));
	}
	return true;
}

// -----------------------------------------------------------------------------
// 诊断（不设门槛，只记数）：四块软盒子叠一摞，换几组摩擦 / 接触 / 迭代参数，看持续接触面上谁在打滑。
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshStackSweepTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.Diagnostics.StackSweep",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshStackSweepTest::RunTest(const FString& Parameters)
{
	TArray<FCSFleshBodySpec> Bodies;
	Bodies.Add(CSFleshTest::Box(FVector(0, 0, 7), FVector(10.0, 10.0, 6.0), 2.0f));
	Bodies.Add(CSFleshTest::Box(FVector(1, -1, 25), FVector(8.0, 8.0, 5.0), 2.0f, FRotator(0.0, 25.0, 0.0)));
	Bodies.Add(CSFleshTest::Box(FVector(-1, 1, 41), FVector(6.0, 7.0, 4.0), 2.0f, FRotator(0.0, -15.0, 0.0)));
	Bodies.Add(CSFleshTest::Box(FVector(0, 0, 55), FVector(4.0, 4.0, 4.0), 2.0f, FRotator(0.0, 40.0, 0.0)));
	Bodies[1].YoungsModulusKPa = 20.0f;
	Bodies[3].YoungsModulusKPa = 12.0f;
	CSFleshTest::FRig Rig;
	if (!CSFleshTest::MakeRig(*this, Bodies, [](UCSFleshSimComponent&) {}, Rig)) return false;
	const FCSFleshSetupData& Data = Rig.Flesh->GetSetupData();
	const UCSFleshSimComponent* Defaults = GetDefault<UCSFleshSimComponent>();

	struct FConfig
	{
		const TCHAR* Name;
		TFunction<void(UCSFleshSimComponent&)> Apply;
	};
	const TArray<FConfig> Configs = {
		{ TEXT("baseline"), [](UCSFleshSimComponent&) {} },
		{ TEXT("no momentum fix"), [](UCSFleshSimComponent& F) { F.bConserveMomentum = false; } },
		{ TEXT("friction v 10"), [](UCSFleshSimComponent& F) { F.FrictionVelocity = 10.0f; } },
		{ TEXT("friction 0.8"), [](UCSFleshSimComponent& F) { F.Friction = 0.8f; } },
		{ TEXT("4 iterations"), [](UCSFleshSimComponent& F) { F.Iterations = 4; } },
		{ TEXT("contact k x0.5"), [](UCSFleshSimComponent& F) { F.ContactStiffness *= 0.5f; } },
		{ TEXT("fixed color order"), [](UCSFleshSimComponent& F) { F.bSymmetricSweeps = false; } },
		{ TEXT("per-color sync"), [](UCSFleshSimComponent& F) { F.bSyncSnapshotPerColor = true; } },
		{ TEXT("no truncation"), [](UCSFleshSimComponent& F) { F.bTruncate = false; } },
		{ TEXT("damping 0.02"), [](UCSFleshSimComponent& F) { for (FCSFleshBodySpec& Spec : F.Bodies) Spec.Damping = 0.02f; } },
		{ TEXT("damping 0.02, friction 0.8"), [](UCSFleshSimComponent& F) { for (FCSFleshBodySpec& Spec : F.Bodies) Spec.Damping = 0.02f; F.Friction = 0.8f; } },
		{ TEXT("damping 0.01, friction 0.8"), [](UCSFleshSimComponent& F) { for (FCSFleshBodySpec& Spec : F.Bodies) Spec.Damping = 0.01f; F.Friction = 0.8f; } },
	};
	const TArray<FCSFleshBodySpec> OriginalBodies = Rig.Flesh->Bodies;
	for (const FConfig& Config : Configs)
	{
		Rig.Flesh->Bodies = OriginalBodies;
		Rig.Flesh->bSyncSnapshotPerColor = Defaults->bSyncSnapshotPerColor;
		Rig.Flesh->Iterations = Defaults->Iterations;
		Rig.Flesh->bSymmetricSweeps = Defaults->bSymmetricSweeps;
		Rig.Flesh->bConserveMomentum = Defaults->bConserveMomentum;
		Rig.Flesh->bTruncate = Defaults->bTruncate;
		Rig.Flesh->Friction = Defaults->Friction;
		Rig.Flesh->FrictionVelocity = Defaults->FrictionVelocity;
		Rig.Flesh->ContactStiffness = Defaults->ContactStiffness;
		Config.Apply(*Rig.Flesh);
		Rig.Flesh->ResetToRest();
		CSFleshTest::Step(Rig, 240);
		TArray<FVector4f> Positions;
		TArray<FVector4f> Velocities;
		if (!Rig.Flesh->ReadbackPositionsSync(Positions) || !Rig.Flesh->ReadbackVelocitiesSync(Velocities)) return TestTrue(TEXT("Readback"), false);
		double MaxSpeed = 0.0;
		for (const FVector4f& V : Velocities) MaxSpeed = FMath::Max(MaxSpeed, double(FVector3f(V.X, V.Y, V.Z).Length()));
		FString Offsets = FString::Printf(TEXT(" max speed %5.2f cm/s |"), MaxSpeed);
		for (int32 Body = 1; Body < Data.NumBodies; ++Body)
		{
			const FVector3d Below = CSFleshSetup::BodyCenterOfMass(Data, Body - 1, Positions);
			const FVector3d Above = CSFleshSetup::BodyCenterOfMass(Data, Body, Positions);
			const FVector3d Start = CSFleshSetup::BodyCenterOfMass(Data, Body, Data.RestPositions) - CSFleshSetup::BodyCenterOfMass(Data, Body - 1, Data.RestPositions);
			const FVector2d Slide = FVector2d(Above.X - Below.X - Start.X, Above.Y - Below.Y - Start.Y);
			Offsets += FString::Printf(TEXT(" b%d slid %.2f (dz %.1f)"), Body, Slide.Length(), Above.Z - Below.Z);
		}
		AddInfo(FString::Printf(TEXT("%-16s |%s | intersections %d"), Config.Name, *Offsets, CSFleshSetup::CountInterBodyIntersections(Data, Positions)));
	}
	return true;
}

// -----------------------------------------------------------------------------
// 诊断（不设门槛，只记数）：同一段两球对撞换几组求解参数，看动量漂移、最近距离、相交、回弹从哪来。
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshCollisionSweepTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.Diagnostics.CollisionSweep",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshCollisionSweepTest::RunTest(const FString& Parameters)
{
	FCSFleshBodySpec Hard = CSFleshTest::Sphere(FVector(-15, 0, 50), 10.0f, 2.0f, FVector(150, 0, 0));
	Hard.YoungsModulusKPa = 40.0f;
	FCSFleshBodySpec Soft = CSFleshTest::Sphere(FVector(15, 0, 51), 10.0f, 2.0f, FVector(-150, 0, 0));
	Soft.YoungsModulusKPa = 12.0f;
	auto Baseline = [](UCSFleshSimComponent& Flesh)
	{
		Flesh.Gravity = FVector::ZeroVector;
		Flesh.bGround = false;
	};
	CSFleshTest::FRig Rig;
	if (!CSFleshTest::MakeRig(*this, { Hard, Soft }, Baseline, Rig)) return false;
	const FCSFleshSetupData& Data = Rig.Flesh->GetSetupData();
	const UCSFleshSimComponent* Defaults = GetDefault<UCSFleshSimComponent>();

	struct FConfig
	{
		const TCHAR* Name;
		TFunction<void(UCSFleshSimComponent&)> Apply;
	};
	const TArray<FConfig> Configs = {
		{ TEXT("baseline"), [](UCSFleshSimComponent&) {} },
		{ TEXT("no momentum fix"), [](UCSFleshSimComponent& F) { F.bConserveMomentum = false; } },
		{ TEXT("fixed color order"), [](UCSFleshSimComponent& F) { F.bSymmetricSweeps = false; } },
		{ TEXT("per-color sync"), [](UCSFleshSimComponent& F) { F.bSyncSnapshotPerColor = true; } },
		{ TEXT("sync + k x4"), [](UCSFleshSimComponent& F) { F.bSyncSnapshotPerColor = true; F.ContactStiffness *= 4.0f; } },
		{ TEXT("no truncation"), [](UCSFleshSimComponent& F) { F.bTruncate = false; } },
		{ TEXT("no friction"), [](UCSFleshSimComponent& F) { F.Friction = 0.0f; } },
		{ TEXT("4 iterations"), [](UCSFleshSimComponent& F) { F.Iterations = 4; } },
		{ TEXT("8 iterations"), [](UCSFleshSimComponent& F) { F.Iterations = 8; } },
		{ TEXT("16 substeps"), [](UCSFleshSimComponent& F) { F.Substeps = 16; } },
		{ TEXT("equal stiffness"), [](UCSFleshSimComponent& F) { F.Bodies[1].YoungsModulusKPa = F.Bodies[0].YoungsModulusKPa; } },
		{ TEXT("contact k x4"), [](UCSFleshSimComponent& F) { F.ContactStiffness *= 4.0f; } },
		{ TEXT("no damping"), [](UCSFleshSimComponent& F) { F.Bodies[0].Damping = 0.0f; F.Bodies[1].Damping = 0.0f; } },
		{ TEXT("friction v 10"), [](UCSFleshSimComponent& F) { F.FrictionVelocity = 10.0f; } },
	};

	const double OneBodyMomentum = CSFleshTest::BodyMomentum(Data, 0, Data.InitialVelocities).Length();
	for (const FConfig& Config : Configs)
	{
		// 每组从同一份基线出发：求解 / 接触参数回默认，材料回到 setup 时的两块
		Rig.Flesh->Substeps = Defaults->Substeps;
		Rig.Flesh->Iterations = Defaults->Iterations;
		Rig.Flesh->bSymmetricSweeps = Defaults->bSymmetricSweeps;
		Rig.Flesh->bSyncSnapshotPerColor = Defaults->bSyncSnapshotPerColor;
		Rig.Flesh->bConserveMomentum = Defaults->bConserveMomentum;
		Rig.Flesh->bTruncate = Defaults->bTruncate;
		Rig.Flesh->Friction = Defaults->Friction;
		Rig.Flesh->FrictionVelocity = Defaults->FrictionVelocity;
		Rig.Flesh->ContactStiffness = Defaults->ContactStiffness;
		Rig.Flesh->Bodies = { Hard, Soft };
		Config.Apply(*Rig.Flesh);
		Rig.Flesh->ResetToRest();

		int32 Intersections = 0;
		double MinDistance = 1e30;
		TArray<FVector4f> Positions;
		TArray<FVector4f> Velocities;
		for (int32 Frame = 1; Frame <= 30; ++Frame)
		{
			Rig.Flesh->StepSimulation(CSFleshTest::FrameDt);
			if (!Rig.Flesh->ReadbackPositionsSync(Positions)) return TestTrue(TEXT("Readback"), false);
			Intersections += CSFleshSetup::CountInterBodyIntersections(Data, Positions);
			MinDistance = FMath::Min(MinDistance, FVector3d::Dist(CSFleshSetup::BodyCenterOfMass(Data, 0, Positions), CSFleshSetup::BodyCenterOfMass(Data, 1, Positions)));
		}
		if (!Rig.Flesh->ReadbackVelocitiesSync(Velocities)) return TestTrue(TEXT("Readback"), false);
		const FVector3d P0 = CSFleshTest::BodyMomentum(Data, 0, Velocities);
		const FVector3d P1 = CSFleshTest::BodyMomentum(Data, 1, Velocities);
		const double Drift = (P0 + P1).Length() / OneBodyMomentum;
		const double V0 = CSFleshSetup::BodyCenterOfMass(Data, 0, Velocities).X;
		const double V1 = CSFleshSetup::BodyCenterOfMass(Data, 1, Velocities).X;
		AddInfo(FString::Printf(TEXT("%-18s momentum drift %.3f | v0 %7.1f v1 %7.1f restitution %.2f | min COM dist %5.2f | intersections %d | NaN %d"),
			Config.Name, Drift, V0, V1, (V1 - V0) / 300.0, MinDistance, Intersections, CSFleshTest::AllFinite(Positions) ? 0 : 1));
	}
	return true;
}

// -----------------------------------------------------------------------------
// 人体：BodyParts3D 体素化的标签体（Scripts/bp3d_voxelize_body.py → SourceAssets/HumanAnatomy/BodyParts3D/derived/，
// CC BY-SA 2.1 JP，不进插件仓库；本机没有就跳过）。软组织 / 肌肉 / 器官三层材料，骨里的顶点是运动学点，外层皮肤
// 网格嵌在四面体里渲染。宿主在原点、变换恒等 ⇒ sim 空间 = 标签体的坐标（cm，前 = −Y，上 = +Z，+X = 身体左侧）。
//
// Human.Setup           CPU：层的体积比例对上体素统计、骨点不进颜色、皮肤嵌入原样还原 rest 皮肤、区域与过渡带
// Human.Grab            六个部位：前臂、小腿（握）；大腿、肚子、臀（捏住往外提）；胸（手掌按）。局部模拟只醒抓的那块
//                       （抓手靠近自动叫醒）。同一部位不抓再跑一遍当基线：抓握造成的位移 = 抓 − 不抓，去掉重力下沉
// Human.LocalSimSwitch  肚子随身体晃，醒、睡各切一次：缓动 vs 一帧切完，量「偏离动画」的逐帧跳变与二阶差分
// -----------------------------------------------------------------------------

namespace CSFleshHuman
{
const TCHAR* LabelVolumePath = TEXT("SourceAssets/HumanAnatomy/BodyParts3D/derived/body_labels_5mm.bin");
const TCHAR* SkinMeshPath = TEXT("SourceAssets/HumanAnatomy/BodyParts3D/derived/body_skin.bin");

bool HasData(FAutomationTestBase& Test)
{
	const FString Path = CSFleshSetup::ResolveVolumePath(LabelVolumePath);
	if (FPaths::FileExists(Path)) return true;
	Test.AddInfo(FString::Printf(TEXT("Skipped: no label volume at %s (Scripts/bp3d_voxelize_body.py makes it from BodyParts3D)."), *Path));
	return false;
}

FCSFleshBodySpec Body(float Cell)
{
	FCSFleshBodySpec Spec;
	Spec.Shape = ECSFleshShape::LabelVolume;
	Spec.LabelVolume = LabelVolumePath;
	Spec.CellSize = Cell;
	Spec.YoungsModulusKPa = 15.0f;          // 皮下脂肪
	Spec.MuscleYoungsModulusKPa = 40.0f;    // 放松的肌肉
	Spec.OrganYoungsModulusKPa = 10.0f;
	Spec.PoissonRatio = 0.45f;
	Spec.Damping = 0.003f;
	Spec.Color = FLinearColor(0.80f, 0.56f, 0.46f);
	return Spec;
}

FName BellyName()
{
	return FName(TEXT("belly"));
}

/** 肚子的区域盒（前腹壁到腹腔中部）。 */
FBox BellyBox()
{
	return FBox(FVector(-13.0, -23.0, 89.0), FVector(13.0, -5.0, 111.0));
}

/** 身体的动画：左右晃 ±4 cm（1.2 Hz）+ 上下颠 ±2 cm（2.4 Hz），纯平移。 */
FVector SwayOffset(double Time)
{
	return FVector(4.0 * FMath::Sin(2.0 * UE_DOUBLE_PI * 1.2 * Time), 0.0, 2.0 * FMath::Sin(2.0 * UE_DOUBLE_PI * 2.4 * Time));
}

FVector3d P3(const FVector4f& V)
{
	return FVector3d(V.X, V.Y, V.Z);
}

/** 粒子的醒睡权重（与 CSFlesh_WakeWeight 同一公式）：Weights[r] = 区域 r 此刻的权重。 */
double ParticleWeight(const FCSFleshSetupData& Data, int32 P, const TArray<double>& Weights)
{
	const uint32 Code = Data.ParticleRegions.IsValidIndex(P) ? Data.ParticleRegions[P] : 0u;
	const int32 Primary = int32(Code & 0xFFu);
	const int32 Secondary = int32((Code >> 8) & 0xFFu);
	const double A = Weights.IsValidIndex(Primary) ? Weights[Primary] : 1.0;
	const double B = Weights.IsValidIndex(Secondary) ? Weights[Secondary] : 1.0;
	return FMath::Lerp(A, B, double((Code >> 16) & 0xFFu) / 255.0);
}

/** 粒子是否属于区域 Region（主区域，或次区域且混合比例 > 0）。 */
bool InRegion(const FCSFleshSetupData& Data, int32 P, int32 Region)
{
	const uint32 Code = Data.ParticleRegions.IsValidIndex(P) ? Data.ParticleRegions[P] : 0u;
	return int32(Code & 0xFFu) == Region || (int32((Code >> 8) & 0xFFu) == Region && ((Code >> 16) & 0xFFu) > 0u);
}

/** t 在 [T0, T1] 上从 A 平滑（smoothstep）走到 B；之前是 A，之后是 B。 */
double Ramp(double T, double T0, double T1, double A, double B)
{
	const double X = FMath::Clamp((T - T0) / (T1 - T0), 0.0, 1.0);
	return FMath::Lerp(A, B, X * X * (3.0 - 2.0 * X));
}

/** 离 Target 最近的动态粒子（表面的或内部的）。 */
int32 NearestParticle(const FCSFleshSetupData& Data, const FVector3d& Target, bool bSurface)
{
	int32 Best = INDEX_NONE;
	double BestDistance = TNumericLimits<double>::Max();
	for (int32 P = 0; P < Data.NumParticles; ++P)
	{
		if ((Data.ParticleSurfSlot[P] != CS_FLESH_NOT_SURFACE) != bSurface || !(Data.RestPositions[P].W > 0.0f)) continue;
		const double Distance = FVector3d::DistSquared(P3(Data.RestPositions[P]), Target);
		if (Distance < BestDistance)
		{
			BestDistance = Distance;
			Best = P;
		}
	}
	return Best;
}

enum class EGrip : uint8
{
	Wrap,    // 握住肢体：手掌两根 + 四指各三节绕着截面 + 拇指两节往另一边绕
	Pinch,   // 拇指对食指、中指：按进去 → 合拢 → 往外提 → 松开
	Press,   // 手掌连四指按下去再抬起
};

struct FSite
{
	const TCHAR* Name = TEXT("");
	EGrip Grip = EGrip::Wrap;
	FVector Probe = FVector::ZeroVector;      // Wrap：截面中心附近（Z = 截面高度）；Pinch / Press：体表附近
	FVector Outward = FVector::ZeroVector;    // Pinch / Press：体表朝外
	FVector Across = FVector::ZeroVector;     // Pinch：两指相对的方向；Press：手指排开的方向
	double PalmAngle = 0.0;                   // Wrap：手掌的方位角（度，xy 平面，0 = +X）
	double FingerSign = 1.0;                  // Wrap：四指绕的方向（+1 = 逆时针）
	double ProbeRadius = 9.0;                 // Wrap：截面取点的水平半径（排除旁边的躯干、另一条腿）
	double Depth = 1.0;                       // 压进去多深（cm）
	double GapOpen = 8.0;                     // Pinch：张开、合上时两指的中心距（cm）
	double GapClosed = 3.4;
	double Lift = 0.0;                        // Pinch：捏住以后往外提（cm）
	FVector RegionHalf = FVector(9.0);        // 局部模拟区域的半尺寸（cm）；盒心 = Probe 往里 RegionInset
	double RegionInset = 0.0;
};

TArray<FSite> Sites()
{
	TArray<FSite> Out;
	FSite S;
	S = FSite();
	S.Name = TEXT("forearm");
	S.Grip = EGrip::Wrap;
	S.Probe = FVector(23.8, -9.0, 92.0);
	// 手掌贴在外侧（+X），四指绕前面、拇指绕后面，朝躯干的内侧（180°）空着：手掌朝前时拇指绕进前臂与躯干之间的缝里，
	// 张手时把躯干的肉往里顶（2026-11-16 Diagnostics.HumanStick 量到被拇指推了 0.5 cm）
	S.PalmAngle = 0.0;
	S.FingerSign = -1.0;
	S.ProbeRadius = 6.5;
	S.Depth = 1.0;
	S.RegionHalf = FVector(7.0, 7.0, 10.0);
	Out.Add(S);

	S = FSite();
	S.Name = TEXT("calf");
	S.Grip = EGrip::Wrap;
	S.Probe = FVector(8.1, -5.7, 32.0);
	S.PalmAngle = 90.0;
	S.FingerSign = -1.0;
	S.ProbeRadius = 8.5;
	S.Depth = 1.3;
	S.RegionHalf = FVector(9.0, 9.0, 10.0);
	Out.Add(S);

	S = FSite();
	S.Name = TEXT("thigh");
	S.Grip = EGrip::Pinch;
	S.Probe = FVector(8.6, -17.0, 55.0);
	S.Outward = FVector(0.0, -1.0, 0.0);
	S.Across = FVector(1.0, 0.0, 0.0);
	S.Depth = 1.5;
	S.GapOpen = 9.0;
	S.GapClosed = 4.0;
	S.Lift = 1.5;
	S.RegionHalf = FVector(9.0, 9.0, 10.0);
	S.RegionInset = 5.0;
	Out.Add(S);

	S = FSite();
	S.Name = TEXT("belly");
	S.Grip = EGrip::Pinch;
	S.Probe = FVector(3.0, -21.0, 98.0);
	S.Outward = FVector(0.0, -1.0, 0.0);
	S.Across = FVector(0.0, 0.0, 1.0);
	S.Depth = 1.5;
	S.GapOpen = 8.0;
	S.GapClosed = 3.4;
	S.Lift = 2.0;
	S.RegionHalf = FVector(10.0, 9.0, 10.0);
	S.RegionInset = 6.0;
	Out.Add(S);

	S = FSite();
	S.Name = TEXT("chest");
	S.Grip = EGrip::Press;
	S.Probe = FVector(9.0, -22.0, 120.0);
	S.Outward = FVector(0.0, -1.0, 0.0);
	S.Across = FVector(1.0, 0.0, 0.0);
	S.Depth = 1.2;
	S.RegionHalf = FVector(10.0, 9.0, 11.0);
	S.RegionInset = 5.0;
	Out.Add(S);

	S = FSite();
	S.Name = TEXT("buttock");
	S.Grip = EGrip::Pinch;
	S.Probe = FVector(8.0, 4.0, 78.0);
	S.Outward = FVector(0.0, 1.0, 0.0);
	S.Across = FVector(0.0, 0.0, 1.0);
	S.Depth = 1.5;
	S.GapOpen = 10.0;
	S.GapClosed = 3.2;
	S.Lift = 2.0;
	S.RegionHalf = FVector(10.0, 9.0, 10.0);
	S.RegionInset = 6.0;
	Out.Add(S);
	return Out;
}

/** 手指离骨头至少留这么厚的肉（cm）：手是按位置驱动的运动学胶囊、推不动骨头，再往里压只会把夹在中间的四面体压翻。 */
constexpr double MinTissueOverBone = 0.75;

/** 侧向网格（Across × Along，0.5 cm 一格，±12 cm）：每格存体表（或骨）沿 Normal 最靠外的高度（相对抓握点）。 */
struct FHeightField
{
	static constexpr int32 Cells = 48;
	static constexpr double CellSize = 0.5;
	static constexpr double Empty = -1e30;
	TArray<double> Values;

	/** Points = (a, b, h)：侧向坐标与高度；Splat = 每个点盖住的侧向半径；bFill = 空格用邻格补（体表要补，骨头不补：没有骨 = 不设限）。 */
	void Build(const TArray<FVector3d>& Points, double Splat, bool bFill)
	{
		Values.Init(Empty, Cells * Cells);
		const int32 Reach = FMath::CeilToInt32(Splat / CellSize);
		for (const FVector3d& Point : Points)
		{
			const int32 CI = FMath::FloorToInt32(Point.X / CellSize) + Cells / 2;
			const int32 CJ = FMath::FloorToInt32(Point.Y / CellSize) + Cells / 2;
			for (int32 J = CJ - Reach; J <= CJ + Reach; ++J)
			{
				for (int32 I = CI - Reach; I <= CI + Reach; ++I)
				{
					if (I < 0 || J < 0 || I >= Cells || J >= Cells) continue;
					const double A = (I - Cells / 2 + 0.5) * CellSize;
					const double B = (J - Cells / 2 + 0.5) * CellSize;
					if (FMath::Square(A - Point.X) + FMath::Square(B - Point.Y) > Splat * Splat) continue;
					Values[J * Cells + I] = FMath::Max(Values[J * Cells + I], Point.Z);
				}
			}
		}
		for (int32 Pass = 0; bFill && Pass < Cells; ++Pass)
		{
			bool bChanged = false;
			TArray<double> Next = Values;
			for (int32 J = 0; J < Cells; ++J)
			{
				for (int32 I = 0; I < Cells; ++I)
				{
					if (Values[J * Cells + I] > Empty) continue;
					double Best = Empty;
					if (I > 0) Best = FMath::Max(Best, Values[J * Cells + I - 1]);
					if (I + 1 < Cells) Best = FMath::Max(Best, Values[J * Cells + I + 1]);
					if (J > 0) Best = FMath::Max(Best, Values[(J - 1) * Cells + I]);
					if (J + 1 < Cells) Best = FMath::Max(Best, Values[(J + 1) * Cells + I]);
					if (Best > Empty)
					{
						Next[J * Cells + I] = Best;
						bChanged = true;
					}
				}
			}
			Values = MoveTemp(Next);
			if (!bChanged) break;
		}
	}

	double At(double A, double B) const
	{
		if (Values.IsEmpty()) return Empty;
		const int32 I = FMath::Clamp(FMath::FloorToInt32(A / CellSize) + Cells / 2, 0, Cells - 1);
		const int32 J = FMath::Clamp(FMath::FloorToInt32(B / CellSize) + Cells / 2, 0, Cells - 1);
		return Values[J * Cells + I];
	}
};

/** 抓握的局部坐标：从 setup 的 rest 位置量出来。 */
struct FGripFrame
{
	FVector Point = FVector::ZeroVector;    // Wrap：截面中心；Pinch / Press：体表点
	FVector Normal = FVector::ZeroVector;   // Pinch / Press：朝外
	FVector Across = FVector::ZeroVector;
	FVector Along = FVector::UpVector;
	TArray<double> Radius;                  // Wrap：每 5° 一格的体表半径（±10° 内体表点的最大半径）
	TArray<double> BoneRadius;              // Wrap：每 5° 一格的骨半径（手覆盖的高度范围内骨点的最大半径；没有骨 = 0）
	FHeightField Skin;                      // Pinch / Press：体表高度
	FHeightField Bone;                      // Pinch / Press：骨的高度

	static double Sample(const TArray<double>& Bins, double Degrees)
	{
		const double Bin = FMath::Fmod(FMath::Fmod(Degrees, 360.0) + 360.0, 360.0) / 5.0;
		const int32 I0 = FMath::FloorToInt32(Bin) % 72;
		return FMath::Lerp(Bins[I0], Bins[(I0 + 1) % 72], Bin - FMath::FloorToDouble(Bin));
	}

	double RadiusAt(double Degrees) const
	{
		return Sample(Radius, Degrees);
	}

	FVector OnSkin(double Degrees, double Z, double Inset) const
	{
		const double R = RadiusAt(Degrees) - Inset;
		const double Angle = FMath::DegreesToRadians(Degrees);
		return FVector(Point.X + R * FMath::Cos(Angle), Point.Y + R * FMath::Sin(Angle), Z);
	}

	/** Wrap：一节手指在方位角 Degrees 处的轴心 —— 按体表退 Clearance，但离骨至少 MinTissueOverBone。 */
	FVector WrapJoint(double Degrees, double Z, double CapsuleRadius, double Clearance) const
	{
		const double R = FMath::Max(RadiusAt(Degrees) + CapsuleRadius + Clearance, Sample(BoneRadius, Degrees) + MinTissueOverBone + CapsuleRadius);
		const double Angle = FMath::DegreesToRadians(Degrees);
		return FVector(Point.X + R * FMath::Cos(Angle), Point.Y + R * FMath::Sin(Angle), Z);
	}

	/** Pinch / Press：侧向 (A, B) 处体表上的点。 */
	FVector SkinPoint(double A, double B) const
	{
		return Point + Across * A + Along * B + Normal * Skin.At(A, B);
	}

	/** Pinch / Press：侧向 (A, B) 处胶囊的轴心 —— 贴着当地体表退 Clearance（负 = 压进去），但离骨至少 MinTissueOverBone。 */
	FVector Conform(double A, double B, double CapsuleRadius, double Clearance) const
	{
		const double Height = FMath::Max(Skin.At(A, B) + CapsuleRadius + Clearance, Bone.At(A, B) + MinTissueOverBone + CapsuleRadius);
		return Point + Across * A + Along * B + Normal * Height;
	}
};

bool MakeFrame(const FCSFleshSetupData& Data, const FSite& Site, FGripFrame& Out)
{
	Out = FGripFrame();
	if (Site.Grip == EGrip::Wrap)
	{
		// 截面：高度 ±1.5 cm、离 Probe 水平 ProbeRadius 以内的体表粒子；中心取平均，半径按方位角分格取最大
		TArray<FVector2d> Points;
		for (int32 P = 0; P < Data.NumParticles; ++P)
		{
			if (Data.ParticleSurfSlot[P] == CS_FLESH_NOT_SURFACE) continue;
			const FVector3d X = P3(Data.RestPositions[P]);
			if (FMath::Abs(X.Z - Site.Probe.Z) > 1.5) continue;
			if (FVector2d(X.X - Site.Probe.X, X.Y - Site.Probe.Y).Length() > Site.ProbeRadius) continue;
			Points.Add(FVector2d(X.X, X.Y));
		}
		if (Points.Num() < 12) return false;
		FVector2d Center = FVector2d::ZeroVector;
		for (const FVector2d& Point : Points) Center += Point;
		Center /= double(Points.Num());
		auto AddToBins = [](TArray<double>& Bins, const FVector2d& D)
		{
			const double Degrees = FMath::RadiansToDegrees(FMath::Atan2(D.Y, D.X));
			const int32 Bin = FMath::FloorToInt32(FMath::Fmod(Degrees + 360.0, 360.0) / 5.0) % 72;
			for (int32 K = -2; K <= 2; ++K)
			{
				double& R = Bins[(Bin + K + 72) % 72];
				R = FMath::Max(R, D.Length());
			}
		};
		Out.Radius.Init(0.0, 72);
		for (const FVector2d& Point : Points) AddToBins(Out.Radius, Point - Center);
		double Mean = 0.0;
		int32 Filled = 0;
		for (const double R : Out.Radius)
		{
			if (R > 0.0)
			{
				Mean += R;
				++Filled;
			}
		}
		if (Filled == 0) return false;
		Mean /= double(Filled);
		for (double& R : Out.Radius)
		{
			if (R <= 0.0) R = Mean;
		}
		// 骨：手掌、手指覆盖的高度（±4.5 cm）里的运动学粒子
		Out.BoneRadius.Init(0.0, 72);
		for (int32 P = 0; P < Data.NumParticles; ++P)
		{
			if (Data.RestPositions[P].W > 0.0f) continue;
			const FVector3d X = P3(Data.RestPositions[P]);
			if (FMath::Abs(X.Z - Site.Probe.Z) > 4.5) continue;
			const FVector2d D(X.X - Center.X, X.Y - Center.Y);
			if (D.Length() > Site.ProbeRadius) continue;
			AddToBins(Out.BoneRadius, D);
		}
		Out.Point = FVector(Center.X, Center.Y, Site.Probe.Z);
		Out.Along = FVector::UpVector;
		return true;
	}

	// 体表点：Probe 附近 ±2.5 cm 的窗口里沿 Outward 最靠外的动态体表粒子
	const FVector N = Site.Outward.GetSafeNormal();
	const FVector Across = (Site.Across - N * FVector::DotProduct(Site.Across, N)).GetSafeNormal();
	const FVector Along = FVector::CrossProduct(N, Across);
	int32 Best = INDEX_NONE;
	double BestOut = -TNumericLimits<double>::Max();
	for (int32 P = 0; P < Data.NumParticles; ++P)
	{
		if (Data.ParticleSurfSlot[P] == CS_FLESH_NOT_SURFACE || !(Data.RestPositions[P].W > 0.0f)) continue;
		const FVector3d D = P3(Data.RestPositions[P]) - Site.Probe;
		if (FMath::Abs(FVector3d::DotProduct(D, Across)) > 2.5 || FMath::Abs(FVector3d::DotProduct(D, Along)) > 2.5) continue;
		const double Out_ = FVector3d::DotProduct(D, N);
		if (Out_ > BestOut)
		{
			BestOut = Out_;
			Best = P;
		}
	}
	if (Best == INDEX_NONE) return false;
	Out.Point = P3(Data.RestPositions[Best]);
	Out.Normal = N;
	Out.Across = Across;
	Out.Along = Along;

	// 侧向高度场：体表（表面粒子）与骨（运动学粒子），手的每个胶囊端点都贴着当地的体表走、不压到骨头上
	TArray<FVector3d> SkinPoints;
	TArray<FVector3d> BonePoints;
	for (int32 P = 0; P < Data.NumParticles; ++P)
	{
		const bool bBone = !(Data.RestPositions[P].W > 0.0f);
		if (!bBone && Data.ParticleSurfSlot[P] == CS_FLESH_NOT_SURFACE) continue;
		const FVector3d D = P3(Data.RestPositions[P]) - FVector3d(Out.Point);
		const FVector3d Lateral(FVector3d::DotProduct(D, Across), FVector3d::DotProduct(D, Along), FVector3d::DotProduct(D, N));
		if (FMath::Abs(Lateral.X) > 13.0 || FMath::Abs(Lateral.Y) > 13.0 || Lateral.Z < -15.0) continue;
		(bBone ? BonePoints : SkinPoints).Add(Lateral);
	}
	Out.Skin.Build(SkinPoints, 1.0, true);
	Out.Bone.Build(BonePoints, 0.8, false);
	return true;
}

/** 手在时刻 Time（秒，帧末）的胶囊组（世界 = sim 空间）。三种手法的时间线见各分支。 */
TArray<FCSFleshCapsule> HandCapsules(const FSite& Site, const FGripFrame& F, double Time)
{
	TArray<FCSFleshCapsule> Out;
	auto Add = [&Out](const FVector& A, const FVector& B, double Radius)
	{
		FCSFleshCapsule Capsule;
		Capsule.A = A;
		Capsule.B = B;
		Capsule.Radius = float(Radius);
		Out.Add(Capsule);
	};

	if (Site.Grip == EGrip::Wrap)
	{
		// 离皮 1.5 cm 张着 → 0.3–0.8 s 合上（压进 Depth，离骨留够肉）→ 握到 1.4 s → 1.4–1.7 s 张开 → 1.75 s 起手拿走。
		// 张开的手不能沿径向往外撤：拇指那一侧往外就是躯干 / 另一条腿，会捅进去拖着那边的肉走（2026-11-12 实测前臂拖了 8 cm）
		if (Time >= 1.75) return Out;
		const double Clearance = Time < 1.4 ? Ramp(Time, 0.3, 0.8, 1.5, -Site.Depth) : Ramp(Time, 1.4, 1.7, -Site.Depth, 1.5);
		auto Joint = [&F, Clearance](double Degrees, double Z, double CapsuleRadius)
		{
			return F.WrapJoint(Degrees, Z, CapsuleRadius, Clearance);
		};
		const double Z0 = F.Point.Z;
		for (const double Offset : { -16.0, 16.0 })
		{
			Add(Joint(Site.PalmAngle + Offset, Z0 - 4.0, 1.3), Joint(Site.PalmAngle + Offset, Z0 + 4.0, 1.3), 1.3);
		}
		for (const double Dz : { -3.0, -1.0, 1.0, 3.0 })
		{
			for (int32 K = 0; K < 3; ++K)
			{
				const double A0 = Site.PalmAngle + Site.FingerSign * (26.0 + 40.0 * K);
				const double A1 = Site.PalmAngle + Site.FingerSign * (26.0 + 40.0 * (K + 1));
				Add(Joint(A0, Z0 + Dz, 0.9), Joint(A1, Z0 + Dz, 0.9), 0.9);
			}
		}
		for (int32 K = 0; K < 2; ++K)
		{
			const double A0 = Site.PalmAngle - Site.FingerSign * (28.0 + 38.0 * K);
			const double A1 = Site.PalmAngle - Site.FingerSign * (28.0 + 38.0 * (K + 1));
			Add(Joint(A0, Z0 - 1.5, 1.0), Joint(A1, Z0 - 1.5, 1.0), 1.0);
		}
		return Out;
	}

	if (Site.Grip == EGrip::Pinch)
	{
		// 0.3–0.6 s 按进去 Depth → 0.6–1.0 s 两指合拢 → 1.0–1.4 s 往外提 Lift → 捏到 1.7 s → 1.7–2.0 s 松开、退到 2.5 cm
		// → 2.0–2.3 s 手撤到 10 cm 外（挤出来搭在指头上的肉要等手真走了才放得下来）
		double Clearance;
		double Gap;
		if (Time < 1.7)
		{
			Clearance = Ramp(Time, 0.3, 0.6, 1.5, -Site.Depth) + Ramp(Time, 1.0, 1.4, 0.0, Site.Lift);
			Gap = Ramp(Time, 0.6, 1.0, Site.GapOpen, Site.GapClosed);
		}
		else
		{
			Clearance = Time < 2.0 ? Ramp(Time, 1.7, 2.0, Site.Lift - Site.Depth, 2.5) : Ramp(Time, 2.0, 2.3, 2.5, 10.0);
			Gap = Ramp(Time, 1.7, 2.0, Site.GapClosed, Site.GapOpen);
		}
		const double ThumbA = 0.5 * Gap;
		Add(F.Conform(ThumbA, -2.0, 1.1, Clearance), F.Conform(ThumbA, 2.0, 1.1, Clearance), 1.1);
		for (const double Offset : { -1.9, 1.9 })
		{
			Add(F.Conform(-0.5 * Gap, Offset - 1.4, 0.9, Clearance), F.Conform(-0.5 * Gap, Offset + 1.4, 0.9, Clearance), 0.9);
		}
		return Out;
	}

	// Press：0.3–0.8 s 按进去 Depth → 按到 1.4 s → 1.4–1.7 s 抬起 → 1.7–2.0 s 撤到 10 cm 外。四指沿 Along 伸、按 Across 排开，
	// 手掌两根在指根下面
	const double Clearance = Time < 1.4 ? Ramp(Time, 0.3, 0.8, 1.5, -Site.Depth)
		: (Time < 1.7 ? Ramp(Time, 1.4, 1.7, -Site.Depth, 2.0) : Ramp(Time, 1.7, 2.0, 2.0, 10.0));
	for (const double Offset : { -3.0, -1.0, 1.0, 3.0 })
	{
		Add(F.Conform(Offset, 0.5, 0.9, Clearance), F.Conform(Offset, 6.0, 0.9, Clearance), 0.9);
	}
	for (const double Offset : { -1.6, 1.6 })
	{
		Add(F.Conform(Offset, -5.0, 1.4, Clearance), F.Conform(Offset, -0.5, 1.4, Clearance), 1.4);
	}
	return Out;
}

/** 点到胶囊表面的距离（负 = 在里面）。 */
double CapsuleClearance(const FCSFleshCapsule& Capsule, const FVector3d& X)
{
	const FVector3d Axis = Capsule.B - Capsule.A;
	const double S = FMath::Clamp(FVector3d::DotProduct(X - Capsule.A, Axis) / FMath::Max(Axis.SquaredLength(), 1e-12), 0.0, 1.0);
	return FVector3d::Dist(X, Capsule.A + Axis * S) - double(Capsule.Radius);
}

double HandClearance(const TArray<FCSFleshCapsule>& Hand, const FVector3d& X)
{
	double Min = TNumericLimits<double>::Max();
	for (const FCSFleshCapsule& Capsule : Hand) Min = FMath::Min(Min, CapsuleClearance(Capsule, X));
	return Min;
}

/** 点到三角形 ABC 的最近点（Ericson 5.1.5）。 */
FVector3d ClosestOnTriangle(const FVector3d& P, const FVector3d& A, const FVector3d& B, const FVector3d& C)
{
	const FVector3d AB = B - A;
	const FVector3d AC = C - A;
	const FVector3d AP = P - A;
	const double D1 = FVector3d::DotProduct(AB, AP);
	const double D2 = FVector3d::DotProduct(AC, AP);
	if (D1 <= 0.0 && D2 <= 0.0) return A;
	const FVector3d BP = P - B;
	const double D3 = FVector3d::DotProduct(AB, BP);
	const double D4 = FVector3d::DotProduct(AC, BP);
	if (D3 >= 0.0 && D4 <= D3) return B;
	const double VC = D1 * D4 - D3 * D2;
	if (VC <= 0.0 && D1 >= 0.0 && D3 <= 0.0) return A + AB * (D1 / (D1 - D3));
	const FVector3d CP = P - C;
	const double D5 = FVector3d::DotProduct(AB, CP);
	const double D6 = FVector3d::DotProduct(AC, CP);
	if (D6 >= 0.0 && D5 <= D6) return C;
	const double VB = D5 * D2 - D1 * D6;
	if (VB <= 0.0 && D2 >= 0.0 && D6 <= 0.0) return A + AC * (D2 / (D2 - D6));
	const double VA = D3 * D6 - D5 * D4;
	if (VA <= 0.0 && D4 - D3 >= 0.0 && D5 - D6 >= 0.0) return B + (C - B) * ((D4 - D3) / ((D4 - D3) + (D5 - D6)));
	const double Denom = 1.0 / (VA + VB + VC);
	return A + AB * (VB * Denom) + AC * (VC * Denom);
}

/** 两线段之间最近距离的平方（Ericson 5.1.9）。 */
double SegmentSegmentDistSq(const FVector3d& P1, const FVector3d& Q1, const FVector3d& P2, const FVector3d& Q2)
{
	const FVector3d D1 = Q1 - P1;
	const FVector3d D2 = Q2 - P2;
	const FVector3d R = P1 - P2;
	const double A = D1.SquaredLength();
	const double E = D2.SquaredLength();
	const double F = FVector3d::DotProduct(D2, R);
	double S = 0.0;
	double T = 0.0;
	if (A <= 1e-12 && E <= 1e-12) return R.SquaredLength();
	if (A <= 1e-12)
	{
		T = FMath::Clamp(F / E, 0.0, 1.0);
	}
	else
	{
		const double C = FVector3d::DotProduct(D1, R);
		if (E <= 1e-12)
		{
			S = FMath::Clamp(-C / A, 0.0, 1.0);
		}
		else
		{
			const double B = FVector3d::DotProduct(D1, D2);
			const double Denom = A * E - B * B;
			S = Denom > 1e-12 ? FMath::Clamp((B * F - C * E) / Denom, 0.0, 1.0) : 0.0;
			T = (B * S + F) / E;
			if (T < 0.0)
			{
				T = 0.0;
				S = FMath::Clamp(-C / A, 0.0, 1.0);
			}
			else if (T > 1.0)
			{
				T = 1.0;
				S = FMath::Clamp((B - C) / A, 0.0, 1.0);
			}
		}
	}
	return ((P1 + D1 * S) - (P2 + D2 * T)).SquaredLength();
}

/** 线段 PQ 到三角形 ABC 的最近距离（相交 = 0）。 */
double SegmentTriangleDistance(const FVector3d& P, const FVector3d& Q, const FVector3d& A, const FVector3d& B, const FVector3d& C)
{
	const FVector3d N = FVector3d::CrossProduct(B - A, C - A);
	const double Denom = FVector3d::DotProduct(Q - P, N);
	if (FMath::Abs(Denom) > 1e-12)
	{
		const double T = FVector3d::DotProduct(A - P, N) / Denom;
		if (T >= 0.0 && T <= 1.0)
		{
			const FVector3d X = P + (Q - P) * T;
			if ((ClosestOnTriangle(X, A, B, C) - X).SquaredLength() < 1e-10) return 0.0;
		}
	}
	double Best = FMath::Min((ClosestOnTriangle(P, A, B, C) - P).SquaredLength(), (ClosestOnTriangle(Q, A, B, C) - Q).SquaredLength());
	Best = FMath::Min(Best, SegmentSegmentDistSq(P, Q, A, B));
	Best = FMath::Min(Best, SegmentSegmentDistSq(P, Q, B, C));
	Best = FMath::Min(Best, SegmentSegmentDistSq(P, Q, C, A));
	return FMath::Sqrt(Best);
}

/** 粒子 X 最近的胶囊：返回下标（没有 = INDEX_NONE），OutAxis = 轴上最近点、OutClearance = 到表面的距离。 */
int32 NearestCapsule(const TArray<FCSFleshCapsule>& Hand, const FVector3d& X, FVector3d& OutAxis, double& OutClearance)
{
	int32 Best = INDEX_NONE;
	OutClearance = TNumericLimits<double>::Max();
	for (int32 C = 0; C < Hand.Num(); ++C)
	{
		const FCSFleshCapsule& Capsule = Hand[C];
		const FVector3d Axis = Capsule.B - Capsule.A;
		const double S = FMath::Clamp(FVector3d::DotProduct(X - Capsule.A, Axis) / FMath::Max(Axis.SquaredLength(), 1e-12), 0.0, 1.0);
		const FVector3d Q = Capsule.A + Axis * S;
		const double Clearance = FVector3d::Dist(X, Q) - double(Capsule.Radius);
		if (Clearance < OutClearance)
		{
			OutClearance = Clearance;
			OutAxis = Q;
			Best = C;
		}
	}
	return Best;
}

/** 采样点：分层挑（贴着手指的、手指之间的、手边鼓起来的、深处的），位移按局部坐标拆开记。 */
struct FSample
{
	const TCHAR* Name = TEXT("");
	int32 Particle = INDEX_NONE;
	FVector Normal = FVector::ZeroVector;     // 朝外（Wrap：从截面中心往外）
	FVector Tangent1 = FVector::ZeroVector;   // Wrap：绕截面；Pinch / Press：Across
	FVector Tangent2 = FVector::ZeroVector;   // Wrap：沿肢体；Pinch / Press：Along
	bool bContact = false;                    // 预期被手指 / 手掌直接压到
};

TArray<FSample> PickSamples(const FCSFleshSetupData& Data, const FSite& Site, const FGripFrame& F)
{
	TArray<FSample> Out;
	auto Add = [&](const TCHAR* Name, const FVector3d& Target, bool bSurface, bool bContact)
	{
		const int32 P = NearestParticle(Data, Target, bSurface);
		if (P == INDEX_NONE) return;
		FSample Sample;
		Sample.Name = Name;
		Sample.Particle = P;
		Sample.bContact = bContact;
		if (Site.Grip == EGrip::Wrap)
		{
			const FVector3d X = P3(Data.RestPositions[P]);
			Sample.Normal = FVector(X.X - F.Point.X, X.Y - F.Point.Y, 0.0).GetSafeNormal();
			Sample.Tangent1 = FVector::CrossProduct(FVector::UpVector, Sample.Normal);
			Sample.Tangent2 = FVector::UpVector;
		}
		else
		{
			Sample.Normal = F.Normal;
			Sample.Tangent1 = F.Across;
			Sample.Tangent2 = F.Along;
		}
		Out.Add(Sample);
	};
	if (Site.Grip == EGrip::Wrap)
	{
		const double Finger = Site.PalmAngle + Site.FingerSign * 66.0;
		Add(TEXT("finger"), F.OnSkin(Finger, F.Point.Z - 1.0, 0.0), true, true);
		Add(TEXT("palm"), F.OnSkin(Site.PalmAngle + 16.0, F.Point.Z, 0.0), true, true);
		Add(TEXT("between"), F.OnSkin(Finger, F.Point.Z, 0.0), true, false);
		Add(TEXT("gap"), F.OnSkin(Site.PalmAngle + Site.FingerSign * 201.0, F.Point.Z, 0.0), true, false);
		Add(TEXT("above"), F.OnSkin(Finger, F.Point.Z + 6.5, 0.0), true, false);
		Add(TEXT("deep"), F.OnSkin(Finger, F.Point.Z - 1.0, 0.5 * F.RadiusAt(Finger)), false, false);
	}
	else if (Site.Grip == EGrip::Pinch)
	{
		// 拇指、食指按下去时（张开位置）底下的点；捏拢以后夹在中间的点；旁边；深处
		Add(TEXT("thumb"), F.SkinPoint(0.5 * Site.GapOpen, 0.0), true, true);
		Add(TEXT("finger"), F.SkinPoint(-0.5 * Site.GapOpen, 1.9), true, true);
		Add(TEXT("fold"), F.Point, true, false);
		Add(TEXT("side"), F.SkinPoint(0.0, 6.5), true, false);
		Add(TEXT("deep"), F.Point - F.Normal * 3.0, false, false);
	}
	else
	{
		Add(TEXT("finger"), F.SkinPoint(1.0, 3.5), true, true);
		Add(TEXT("palm"), F.SkinPoint(1.6, -3.0), true, true);
		Add(TEXT("between"), F.SkinPoint(0.0, 3.5), true, false);
		Add(TEXT("rim"), F.SkinPoint(7.0, 0.0), true, false);
		Add(TEXT("deep"), F.Point - F.Normal * 3.0, false, false);
	}
	return Out;
}

/** 抓手的样子：每个胶囊一根圆柱 + 两端两个球（引擎自带的基本形状，枢轴在中心）。只给出图用。 */
struct FHandVisual
{
	TArray<AStaticMeshActor*> Parts;

	void Update(UWorld* World, const TArray<FCSFleshCapsule>& Capsules)
	{
		while (Parts.Num() < Capsules.Num() * 3)
		{
			const bool bCylinder = Parts.Num() % 3 == 0;
			AStaticMeshActor* Part = CSFleshTest::SpawnProp(World, bCylinder ? TEXT("/Engine/BasicShapes/Cylinder.Cylinder") : TEXT("/Engine/BasicShapes/Sphere.Sphere"),
				FVector::ZeroVector, FVector(0.01));
			// 手套色：和皮肤分得开（基本形状自带的材质在离屏捕获里是默认的棋盘格）
			if (Part)
			{
				if (UMaterialInterface* Base = LoadObject<UMaterialInterface>(nullptr, TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial")))
				{
					UMaterialInstanceDynamic* Glove = UMaterialInstanceDynamic::Create(Base, Part);
					Glove->SetVectorParameterValue(TEXT("Color"), FLinearColor(0.16f, 0.32f, 0.55f));
					Part->GetStaticMeshComponent()->SetMaterial(0, Glove);
				}
			}
			Parts.Add(Part);
		}
		// 这一帧用不上的零件藏起来：握的手 1.75 s 起从 sim 里拿走了，画面上也得跟着没有（之前停在原地，看着像粘在腿上）
		for (int32 K = 0; K < Parts.Num(); ++K)
		{
			if (Parts[K]) Parts[K]->GetStaticMeshComponent()->SetVisibility(K < Capsules.Num() * 3);
		}
		for (int32 C = 0; C < Capsules.Num(); ++C)
		{
			const FCSFleshCapsule& Capsule = Capsules[C];
			const FVector Axis = Capsule.B - Capsule.A;
			const double Length = Axis.Length();
			const double Scale = double(Capsule.Radius) / 50.0;
			if (AStaticMeshActor* Cylinder = Parts[C * 3 + 0])
			{
				const FQuat Rotation = FQuat::FindBetweenNormals(FVector::UpVector, Length > 1e-6 ? Axis / Length : FVector::UpVector);
				Cylinder->SetActorLocationAndRotation((Capsule.A + Capsule.B) * 0.5, Rotation);
				Cylinder->SetActorScale3D(FVector(Scale, Scale, FMath::Max(Length, 1e-3) / 100.0));
			}
			for (int32 End = 0; End < 2; ++End)
			{
				if (AStaticMeshActor* Sphere = Parts[C * 3 + 1 + End])
				{
					Sphere->SetActorLocation(End == 0 ? Capsule.A : Capsule.B);
					Sphere->SetActorScale3D(FVector(Scale));
				}
			}
		}
	}
};

/** 出图用的灯：主光从前上方，补光从背后。 */
void AddLights(UWorld* World)
{
	ADirectionalLight* Key = World->SpawnActor<ADirectionalLight>(FVector(0.0, 0.0, 600.0), FRotator::ZeroRotator);
	Key->GetLightComponent()->SetMobility(EComponentMobility::Movable);
	Key->GetLightComponent()->SetIntensity(8.0f);
	Key->SetActorRotation(FRotator(-35.0, 70.0, 0.0));
	ADirectionalLight* Fill = World->SpawnActor<ADirectionalLight>(FVector(0.0, 0.0, 600.0), FRotator::ZeroRotator);
	Fill->GetLightComponent()->SetMobility(EComponentMobility::Movable);
	Fill->GetLightComponent()->SetIntensity(2.5f);
	Fill->GetLightComponent()->SetCastShadows(false);
	Fill->SetActorRotation(FRotator(-20.0, -110.0, 0.0));
}

/** 看抓握点的机位。 */
void ShotCamera(const FSite& Site, const FGripFrame& F, FVector& OutEye, FVector& OutTarget)
{
	if (Site.Grip == EGrip::Wrap)
	{
		const double Angle = FMath::DegreesToRadians(Site.PalmAngle + Site.FingerSign * 40.0);
		OutTarget = F.Point;
		OutEye = F.Point + FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0) * 42.0 + FVector(0.0, 0.0, 12.0);
		return;
	}
	OutTarget = F.Point - F.Normal * 2.0;
	OutEye = F.Point + F.Normal * 40.0 + F.Along * 14.0 + FVector(0.0, 0.0, 10.0);
}

/**
 * 一个部位跑一遍：bGrab = 有手（区域靠抓手自动叫醒），否则不抓、手动叫醒同一个区域（基线）。每帧读回位置交给 PerFrame
 * （返回 false 中止）。OutFrame / OutSamples 在第一帧之前就填好。
 */
bool RunSite(FAutomationTestBase& Test, const FSite& Site, float Cell, bool bGrab, bool bRender, int32 Frames,
	TFunctionRef<bool(int32, double, const TArray<FVector4f>&, const TArray<FCSFleshCapsule>&, CSFleshTest::FRig&)> PerFrame,
	FGripFrame& OutFrame, TArray<FSample>& OutSamples, float CapsuleFriction = -1.0f)
{
	FCSFleshRegion Region;
	Region.Name = FName(Site.Name);
	Region.Box = FBox::BuildAABB(Site.Probe - Site.Outward.GetSafeNormal() * Site.RegionInset, Site.RegionHalf);
	CSFleshTest::FRig Rig;
	const bool bMade = CSFleshTest::MakeRig(Test, { Body(Cell) },
		[&Region, bGrab, CapsuleFriction](UCSFleshSimComponent& Flesh)
		{
			Flesh.bGround = false;
			Flesh.bLocalSimulation = true;
			Flesh.bRestAwake = false;
			Flesh.Regions = { Region };
			Flesh.bAutoWakeNearGrabbers = bGrab;
			Flesh.AutoSleepDelay = 30.0f;
			if (CapsuleFriction >= 0.0f) Flesh.CapsuleFriction = CapsuleFriction;
		}, Rig, bRender);
	if (!bMade) return false;
	if (!MakeFrame(Rig.Flesh->GetSetupData(), Site, OutFrame))
	{
		Test.AddError(FString::Printf(TEXT("%s: no skin found around the probe %s."), Site.Name, *Site.Probe.ToString()));
		return false;
	}
	OutSamples = PickSamples(Rig.Flesh->GetSetupData(), Site, OutFrame);
	if (!bGrab) Rig.Flesh->SetRegionAwake(Region.Name, true);

	TArray<FVector4f> Positions;
	TArray<FCSFleshCapsule> Hand;
	for (int32 Frame = 1; Frame <= Frames; ++Frame)
	{
		const double Time = double(Frame) * CSFleshTest::FrameDt;
		if (bGrab)
		{
			Hand = HandCapsules(Site, OutFrame, Time);
			Rig.Flesh->SetGrabCapsules(Hand);
		}
		Rig.Flesh->StepSimulation(CSFleshTest::FrameDt);
		if (!Rig.Flesh->ReadbackPositionsSync(Positions))
		{
			Test.AddError(TEXT("Readback failed"));
			return false;
		}
		if (!PerFrame(Frame, Time, Positions, Hand, Rig)) return false;
	}
	return true;
}

/** 肚子随身体晃，WakeFrame 叫醒、SleepFrame 让它睡（bInstant = 一帧切完）。每帧读回位置交给 PerFrame。 */
constexpr int32 LodWakeFrame = 30;
constexpr int32 LodSleepFrame = 120;
constexpr int32 LodFrames = 180;

bool RunLodSwitch(FAutomationTestBase& Test, bool bInstant, bool bRender,
	TFunctionRef<bool(int32, double, const TArray<FVector4f>&, CSFleshTest::FRig&)> PerFrame)
{
	FCSFleshRegion Region;
	Region.Name = BellyName();
	Region.Box = BellyBox();
	CSFleshTest::FRig Rig;
	const bool bMade = CSFleshTest::MakeRig(Test, { Body(2.0f) },
		[&Region](UCSFleshSimComponent& Flesh)
		{
			Flesh.bGround = false;
			Flesh.bLocalSimulation = true;
			Flesh.bRestAwake = false;
			Flesh.Regions = { Region };
			Flesh.bAutoWakeNearGrabbers = false;
		}, Rig, bRender);
	if (!bMade) return false;

	TArray<FVector4f> Positions;
	for (int32 Frame = 1; Frame <= LodFrames; ++Frame)
	{
		const double Time = double(Frame) * CSFleshTest::FrameDt;
		if (Frame == LodWakeFrame) Rig.Flesh->SetRegionAwake(BellyName(), true, bInstant);
		if (Frame == LodSleepFrame) Rig.Flesh->SetRegionAwake(BellyName(), false, bInstant);
		Rig.Flesh->SetBodyAnimation(0, FTransform(SwayOffset(Time)));
		Rig.Flesh->StepSimulation(CSFleshTest::FrameDt);
		if (!Rig.Flesh->ReadbackPositionsSync(Positions))
		{
			Test.AddError(TEXT("Readback failed"));
			return false;
		}
		if (!PerFrame(Frame, Time, Positions, Rig)) return false;
	}
	return true;
}

/** 读 CSFM 皮肤文件（同 CSFlesh_LoadSkinMesh 的格式）。 */
bool LoadSkin(TArray<FVector3f>& OutPositions, int32& OutTriangles)
{
	TArray<uint8> Bytes;
	if (!FFileHelper::LoadFileToArray(Bytes, *CSFleshSetup::ResolveVolumePath(SkinMeshPath)) || Bytes.Num() < 16) return false;
	if (FMemory::Memcmp(Bytes.GetData(), "CSFM", 4) != 0) return false;
	int32 Header[3];
	FMemory::Memcpy(Header, Bytes.GetData() + 4, sizeof(Header));
	if (Header[0] != 1 || Header[1] <= 0 || Header[2] <= 0) return false;
	if (int64(Bytes.Num()) < 16 + int64(Header[1]) * 12 + int64(Header[2]) * 12) return false;
	OutPositions.SetNumUninitialized(Header[1]);
	FMemory::Memcpy(OutPositions.GetData(), Bytes.GetData() + 16, size_t(Header[1]) * 12);
	OutTriangles = Header[2];
	return true;
}

/** 读 CSFV 标签体，数每种标签的体素。 */
bool CountLabels(int64 OutCounts[5], double& OutVoxel)
{
	TArray<uint8> Bytes;
	if (!FFileHelper::LoadFileToArray(Bytes, *CSFleshSetup::ResolveVolumePath(LabelVolumePath)) || Bytes.Num() < 36) return false;
	if (FMemory::Memcmp(Bytes.GetData(), "CSFV", 4) != 0) return false;
	int32 Header[4];
	float Grid[4];
	FMemory::Memcpy(Header, Bytes.GetData() + 4, sizeof(Header));
	FMemory::Memcpy(Grid, Bytes.GetData() + 20, sizeof(Grid));
	const int64 Count = int64(Header[1]) * Header[2] * Header[3];
	if (Header[0] != 1 || int64(Bytes.Num()) < 36 + Count) return false;
	for (int32 L = 0; L < 5; ++L) OutCounts[L] = 0;
	const uint8* Labels = Bytes.GetData() + 36;
	for (int64 I = 0; I < Count; ++I) ++OutCounts[FMath::Min<int32>(Labels[I], 4)];
	OutVoxel = Grid[3];
	return true;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshHumanSetupTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.Human.Setup",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSFleshHumanSetupTest::RunTest(const FString& Parameters)
{
	if (!CSFleshHuman::HasData(*this)) return true;

	FCSFleshSetupOptions Options;
	Options.Bodies = { CSFleshHuman::Body(2.0f) };
	FCSFleshRegion Region;
	Region.Name = CSFleshHuman::BellyName();
	Region.Box = CSFleshHuman::BellyBox();
	Options.Regions = { Region };
	Options.RegionBlendWidth = 4.0f;
	FCSFleshSetupData Data;
	const double Start = FPlatformTime::Seconds();
	if (!TestTrue(TEXT("Human setup"), CSFleshSetup::BuildSetupData(Options, Data))) return false;
	const double SetupSeconds = FPlatformTime::Seconds() - Start;

	// 一：材料四行；骨点 = 运动学点（InvMass 0），不进任何颜色
	TestEqual(TEXT("Four material rows (fat, muscle, organ, bone)"), Data.Materials.Num(), 4);
	TestTrue(TEXT("Body flagged as kinematic-anchored"), Data.BodyFlags.IsValidIndex(0) && (Data.BodyFlags[0] & CS_FLESH_BODY_KINEMATIC) != 0);
	int32 Kinematic = 0;
	for (const FVector4f& Rest : Data.RestPositions) Kinematic += Rest.W > 0.0f ? 0 : 1;
	int32 Colored = 0;
	int32 KinematicColored = 0;
	for (const FIntPoint& Range : Data.ColorRanges)
	{
		Colored += Range.Y;
		for (int32 P = Range.X; P < Range.X + Range.Y; ++P) KinematicColored += Data.RestPositions[P].W > 0.0f ? 0 : 1;
	}
	TestTrue(TEXT("Some particles are bone"), Kinematic > 0);
	TestEqual(TEXT("Colors cover exactly the dynamic particles"), Colored, Data.NumParticles - Kinematic);
	TestEqual(TEXT("No bone particle in a color"), KinematicColored, 0);

	// 二：层的体积比例对上体素统计（标签 1 软组织 → 层 0，2 肌肉 → 1，4 器官 → 2，3 骨 → 3）
	double LayerVolume[4] = { 0.0, 0.0, 0.0, 0.0 };
	int32 BoneTetsWithDynamic = 0;
	for (int32 T = 0; T < Data.Tets.Num(); ++T)
	{
		const int32 Layer = int32(FMath::AsUInt(Data.TetRest[T * 3 + 1].W)) - Data.BodyMaterialOffsets[0];
		if (Layer < 0 || Layer > 3) continue;
		LayerVolume[Layer] += Data.TetRest[T * 3 + 0].W;
		if (Layer == 3)
		{
			const FUintVector4& Tet = Data.Tets[T];
			const uint32 Ids[4] = { Tet.X, Tet.Y, Tet.Z, Tet.W };
			for (const uint32 Id : Ids) BoneTetsWithDynamic += Data.RestPositions[Id].W > 0.0f ? 1 : 0;
		}
	}
	TestEqual(TEXT("Every vertex of a bone tet is kinematic"), BoneTetsWithDynamic, 0);
	int64 Labels[5];
	double Voxel = 0.0;
	if (TestTrue(TEXT("Label volume readable"), CSFleshHuman::CountLabels(Labels, Voxel)))
	{
		const double VoxelVolume = Voxel * Voxel * Voxel;
		const double LabelVolume[4] = { Labels[1] * VoxelVolume, Labels[2] * VoxelVolume, Labels[4] * VoxelVolume, Labels[3] * VoxelVolume };
		const double TetTotal = LayerVolume[0] + LayerVolume[1] + LayerVolume[2] + LayerVolume[3];
		const double LabelTotal = LabelVolume[0] + LabelVolume[1] + LabelVolume[2] + LabelVolume[3];
		const TCHAR* Names[4] = { TEXT("fat"), TEXT("muscle"), TEXT("organ"), TEXT("bone") };
		FString Fractions;
		for (int32 L = 0; L < 4; ++L)
		{
			const double TetFraction = LayerVolume[L] / TetTotal;
			const double LabelFraction = LabelVolume[L] / LabelTotal;
			Fractions += FString::Printf(TEXT(" %s %.3f (voxels %.3f)"), Names[L], TetFraction, LabelFraction);
			TestTrue(FString::Printf(TEXT("%s volume fraction within 0.08 of the voxels"), Names[L]), FMath::Abs(TetFraction - LabelFraction) < 0.08);
		}
		AddInfo(FString::Printf(TEXT("tet volume %.1f L vs voxels %.1f L; fractions%s"), TetTotal * 1e-3, LabelTotal * 1e-3, *Fractions));
		TestTrue(TEXT("Tet volume within 8% of the voxel volume"), FMath::Abs(TetTotal / LabelTotal - 1.0) < 0.08);
	}

	// 三：皮肤嵌入原样还原 rest 皮肤（重心坐标对仿射精确，出界的也一样）
	TArray<FVector3f> Skin;
	int32 SkinTriangles = 0;
	if (TestTrue(TEXT("Skin mesh readable"), CSFleshHuman::LoadSkin(Skin, SkinTriangles)))
	{
		TestEqual(TEXT("One render vertex per skin vertex"), Data.NumRenderVertices, Skin.Num());
		TestEqual(TEXT("One render triangle per skin triangle"), Data.RenderTriangles.Num(), SkinTriangles * 3);
		// 出界的皮肤顶点（指尖、耳廓这些四面体格够不着的薄处）按重心坐标外推：对所在四面体的仿射变形是精确的，
		// 只有那个四面体被非刚性地拉扯时才会放大。四个顶点全是骨（运动学点）的四面体只做刚体运动，外推无害，单独记。
		double WorstError = 0.0;
		double WorstWeightSum = 0.0;
		int32 FarOutside = 0;
		int32 FarOutsideRigid = 0;
		int32 FarOutsideHands = 0;
		const int32 Count = FMath::Min(Skin.Num(), Data.NumRenderVertices);
		for (int32 V = 0; V < Count; ++V)
		{
			const FUintVector4& Ids = Data.EmbedIndices[V];
			const FVector4f& W = Data.EmbedWeights[V];
			const FVector3d P = CSFleshHuman::P3(Data.RestPositions[Ids.X]) * W.X + CSFleshHuman::P3(Data.RestPositions[Ids.Y]) * W.Y
				+ CSFleshHuman::P3(Data.RestPositions[Ids.Z]) * W.Z + CSFleshHuman::P3(Data.RestPositions[Ids.W]) * W.W;
			WorstError = FMath::Max(WorstError, FVector3d::Dist(P, FVector3d(Skin[V])));
			WorstWeightSum = FMath::Max(WorstWeightSum, FMath::Abs(double(W.X + W.Y + W.Z + W.W) - 1.0));
			if (FMath::Min(FMath::Min(W.X, W.Y), FMath::Min(W.Z, W.W)) >= -0.5f) continue;
			++FarOutside;
			const bool bRigid = !(Data.RestPositions[Ids.X].W > 0.0f) && !(Data.RestPositions[Ids.Y].W > 0.0f)
				&& !(Data.RestPositions[Ids.Z].W > 0.0f) && !(Data.RestPositions[Ids.W].W > 0.0f);
			FarOutsideRigid += bRigid ? 1 : 0;
			// 手：双臂垂在身侧，手在 z < 85、|x| > 18 的地方
			FarOutsideHands += (Skin[V].Z < 85.0f && FMath::Abs(Skin[V].X) > 18.0f) ? 1 : 0;
		}
		const int32 FarOutsideSoft = FarOutside - FarOutsideRigid;
		AddInfo(FString::Printf(TEXT("skin: %d vertices, embedding error %.5f cm, weight-sum error %.2e; %d (%.2f%%) more than half a tet outside, of which %d on all-bone tets and %d on the hands; %d (%.2f%%) on tets with soft vertices"),
			Count, WorstError, WorstWeightSum, FarOutside, 100.0 * FarOutside / FMath::Max(Count, 1), FarOutsideRigid, FarOutsideHands,
			FarOutsideSoft, 100.0 * FarOutsideSoft / FMath::Max(Count, 1)));
		TestTrue(TEXT("Embedding reproduces the rest skin (< 0.01 cm)"), WorstError < 0.01);
		TestTrue(TEXT("Weights sum to 1"), WorstWeightSum < 1e-4);
	}

	// 四：区域：盒内 → 主区域 1、不混合；盒外过渡带内 → 混合比例 = smoothstep(距离 / 带宽)；带外 → 区域 0
	TestEqual(TEXT("Two regions (rest + belly)"), Data.NumRegions, 2);
	int32 Inside = 0;
	int32 Band = 0;
	int32 Wrong = 0;
	for (int32 P = 0; P < Data.NumParticles; ++P)
	{
		const uint32 Code = Data.ParticleRegions[P];
		const int32 Primary = int32(Code & 0xFFu);
		const double Blend = double((Code >> 16) & 0xFFu) / 255.0;
		const double Distance = FMath::Sqrt(Region.Box.ComputeSquaredDistanceToPoint(FVector(CSFleshHuman::P3(Data.RestPositions[P]))));
		if (Distance <= 0.0)
		{
			++Inside;
			Wrong += (Primary == 1 && Blend == 0.0) ? 0 : 1;
		}
		else if (Distance < 4.0)
		{
			++Band;
			const double T = Distance / 4.0;
			Wrong += (Primary == 1 && FMath::Abs(Blend - T * T * (3.0 - 2.0 * T)) < 0.01) ? 0 : 1;
		}
		else
		{
			Wrong += (Primary == 0 && Blend == 0.0) ? 0 : 1;
		}
	}
	AddInfo(FString::Printf(TEXT("setup %.2f s: %d particles (%d bone), %d tets, %d colors, %d surface triangles; belly region %d inside, %d in the blend band"),
		SetupSeconds, Data.NumParticles, Kinematic, Data.Tets.Num(), Data.ColorRanges.Num(), Data.SurfTris.Num(), Inside, Band));
	TestTrue(TEXT("Belly region has particles inside and in the band"), Inside > 50 && Band > 50);
	TestEqual(TEXT("Region codes match the box distances"), Wrong, 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshHumanGrabTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.Human.Grab",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshHumanGrabTest::RunTest(const FString& Parameters)
{
	// 每个部位：基线（不抓、同一区域手动叫醒）→ 抓。抓握造成的位移 = 抓 − 基线（同一帧），重力下沉、局部模拟的过渡全抵掉。
	// 采样点逐帧写 Saved/FleshSim/human_grab_samples.csv，峰值帧出图 Saved/FleshSimShots/human_grab_<部位>.png。
	if (!CSFleshHuman::HasData(*this)) return true;
	using namespace CSFleshHuman;
	const float Cell = 1.5f;
	const int32 Frames = 180;          // 3.0 s：手 2.0 s（捏的 2.3 s）就撤到 10 cm 外了，留 0.7–1.0 s 看回弹
	const int32 PressedFrame = 36;     // 0.6 s：捏的两指刚按到底、还没合拢
	const int32 LiftStartFrame = 60;   // 1.0 s
	const int32 PeakFrame = 84;        // 1.4 s：握 / 按到头、捏的已经提完
	const int32 GoneFrame = 138;       // 2.3 s：哪种手法的手都已经撤走
	const int32 SettleFrames = 30;     // 回弹按最后 0.5 s 的平均偏移判：手走以后肉还在 3 Hz 上下晃（低频阻尼弱），单看一帧量到的是晃到哪了

	FString Csv = TEXT("site,frame,time,sample,contact,x,y,z,disp_normal,disp_tangent1,disp_tangent2,disp,step,clearance,region_weight\n");
	for (const FSite& Site : Sites())
	{
		// --- 基线 ---
		TArray<TArray<FVector3d>> BaseSamples;
		TArray<TArray<FVector4f>> BaseAll;   // 每帧全部粒子（松手以后的拖拽、最后 0.5 s 的平均偏移都要逐帧减基线）
		TArray<float> BaseWeights;
		int32 BaseInverted = 0;
		FGripFrame Frame;
		TArray<FSample> Samples;
		const bool bBase = RunSite(*this, Site, Cell, false, false, Frames,
			[&](int32 Index, double, const TArray<FVector4f>& Positions, const TArray<FCSFleshCapsule>&, CSFleshTest::FRig& Rig)
			{
				TArray<FVector3d>& Row = BaseSamples.AddDefaulted_GetRef();
				for (const FSample& Sample : Samples) Row.Add(P3(Positions[Sample.Particle]));
				BaseAll.Add(Positions);
				BaseWeights.Add(Rig.Flesh->GetRegionWeight(FName(Site.Name)));
				BaseInverted += CSFleshSetup::CountInvertedTets(Rig.Flesh->GetSetupData(), Positions);
				return true;
			}, Frame, Samples);
		if (!bBase) return false;
		const TArray<FVector4f>& BasePeak = BaseAll[PeakFrame - 1];
		// 松手的那一帧：握 / 按 1.4 s 开始松，捏 1.7 s
		const int32 ReleaseFrame = Site.Grip == EGrip::Pinch ? 102 : PeakFrame;
		int32 FoldSample = INDEX_NONE;
		for (int32 K = 0; K < Samples.Num(); ++K)
		{
			if (FCString::Strcmp(Samples[K].Name, TEXT("fold")) == 0) FoldSample = K;
		}

		// --- 抓（bMain：写 CSV、出图；否则只量折子跟不跟着提，摩擦对照用）---
		struct FGrabMetrics
		{
			double MaxPenetration = 0.0;
			double BoneDrift = 0.0;
			double SleepDrift = 0.0;
			double ReleasePenetration = 0.0;   // 松手、撤手时（搭在指头上的肉被扯下来）的最大穿入，只记不判
			int32 Inverted = 0;            // 全部帧的翻转四面体数之和
			int32 InvertedAfterRelease = 0;   // 手撤走以后（GoneFrame 起）各帧之和
			int32 InvertedPeak = 0;        // 单帧最多
			int32 InvertedFirstFrame = 0;
			FString InvertedWhere;         // 单帧最多时翻转的四面体：层、挨不挨着骨
			bool bFinite = true;
			bool bWeightsMatch = true;
			double Indent = 0.0;           // 被直接压到的采样点里往里走得最多的（cm，负 = 往里）：握 / 按看峰值帧，捏看两指按到底的那一帧
			double Bulge = 0.0;            // 峰值帧：附近没碰到手的体表点往外鼓得最多的
			double LocalVolume = 1.0;      // 峰值帧：抓握点 8 cm 内四面体的体积比（抓 / 基线）
			double MaxDisplacement = 0.0;
			double FoldAtLift = 0.0;
			double FoldAtPeak = 0.0;
			double Recovery = 0.0;         // 最后 SettleFrames 帧里 (抓 − 基线) 的平均偏移，粒子里最大的
			double FinalOffset = 0.0;      // 最后一帧的 |抓 − 基线|（含还没停的晃），只记
			FString RecoveryWhere;
			double ReleaseDrag = 0.0;      // 松手以后，部位 15 cm 内的体表粒子沿局部朝外方向比基线多出来的最大量：手把肉带出来多少
			int32 ReleaseDragFrame = 0;
			int32 Awake = 0;
		};
		auto GrabPass = [&](bool bMain, float Friction, FGrabMetrics& M)
		{
			TArray<FVector3d> PrevSample;
			PrevSample.Init(FVector3d::ZeroVector, Samples.Num());
			TArray<FVector3d> SettleSum;
			return RunSite(*this, Site, Cell, true, bMain, Frames,
				[&](int32 Index, double Time, const TArray<FVector4f>& Positions, const TArray<FCSFleshCapsule>& Hand, CSFleshTest::FRig& Rig)
				{
					const FCSFleshSetupData& Data = Rig.Flesh->GetSetupData();
					const FCSFleshSetupData* Setup = &Data;
					M.bFinite = M.bFinite && CSFleshTest::AllFinite(Positions);
					const int32 InvertedNow = CSFleshSetup::CountInvertedTets(Data, Positions);
					M.Inverted += InvertedNow;
					if (Index >= GoneFrame) M.InvertedAfterRelease += InvertedNow;
					if (InvertedNow > 0 && M.InvertedFirstFrame == 0) M.InvertedFirstFrame = Index;
					if (InvertedNow > M.InvertedPeak)
					{
						// 翻转的四面体：哪一层、挨不挨骨、四个顶点是不是全在表面上、rest 体积是格四面体（格长³/6）的几成
						M.InvertedPeak = InvertedNow;
						int32 Layers[4] = { 0, 0, 0, 0 };
						int32 TouchBone = 0;
						int32 AllSurface = 0;
						TArray<double> Quality;
						const double LatticeVolume = double(Cell) * Cell * Cell / 6.0;
						for (int32 T = 0; T < Data.Tets.Num(); ++T)
						{
							const FUintVector4& Tet = Data.Tets[T];
							const FVector3d A = P3(Positions[Tet.X]);
							if (FVector3d::DotProduct(P3(Positions[Tet.Y]) - A, FVector3d::CrossProduct(P3(Positions[Tet.Z]) - A, P3(Positions[Tet.W]) - A)) > 0.0) continue;
							++Layers[FMath::Clamp(int32(FMath::AsUInt(Data.TetRest[T * 3 + 1].W)) - Data.BodyMaterialOffsets[0], 0, 3)];
							const uint32 Ids[4] = { Tet.X, Tet.Y, Tet.Z, Tet.W };
							bool bBone = false;
							bool bAllSurface = true;
							for (const uint32 Id : Ids)
							{
								bBone |= !(Data.RestPositions[Id].W > 0.0f);
								bAllSurface &= Data.ParticleSurfSlot[Id] != CS_FLESH_NOT_SURFACE;
							}
							TouchBone += bBone ? 1 : 0;
							AllSurface += bAllSurface ? 1 : 0;
							Quality.Add(double(Data.TetRest[T * 3 + 0].W) / LatticeVolume);
						}
						Quality.Sort();
						M.InvertedWhere = FString::Printf(TEXT("frame %d: fat %d muscle %d organ %d, %d touch bone, %d with all four vertices on the surface, rest volume / lattice tet min %.2f median %.2f"),
							Index, Layers[0], Layers[1], Layers[2], TouchBone, AllSurface, Quality.IsEmpty() ? 0.0 : Quality[0], Quality.IsEmpty() ? 0.0 : Quality[Quality.Num() / 2]);
					}
					const float Weight = Rig.Flesh->GetRegionWeight(FName(Site.Name));
					M.bWeightsMatch = M.bWeightsMatch && BaseWeights.IsValidIndex(Index - 1) && BaseWeights[Index - 1] == Weight;
					const TArray<double> Weights = { 0.0, double(Weight) };
					// 握 / 按到 1.4 s 开始松，捏到 1.7 s 开始松
					const bool bGripping = Time <= (Site.Grip == EGrip::Pinch ? 1.7 : 1.4) + 1e-6;
					double& Penetration = bGripping ? M.MaxPenetration : M.ReleasePenetration;
					int32 AwakeNow = 0;
					for (int32 P = 0; P < Data.NumParticles; ++P)
					{
						const FVector3d X = P3(Positions[P]);
						const FVector3d Rest = P3(Data.RestPositions[P]);
						if (!(Data.RestPositions[P].W > 0.0f))
						{
							M.BoneDrift = FMath::Max(M.BoneDrift, FVector3d::Dist(X, Rest));
							continue;
						}
						if (ParticleWeight(Data, P, Weights) <= 0.0)
						{
							M.SleepDrift = FMath::Max(M.SleepDrift, FVector3d::Dist(X, Rest));
							continue;
						}
						++AwakeNow;
						Penetration = FMath::Max(Penetration, -HandClearance(Hand, X));
					}
					M.Awake = FMath::Max(M.Awake, AwakeNow);

					// 松手以后手把肉带出来多少（「粘连」）：部位 15 cm 内的体表粒子沿局部朝外方向比基线多走的
					const TArray<FVector4f>& BaseNow = BaseAll[Index - 1];
					if (Index >= ReleaseFrame)
					{
						for (int32 P = 0; P < Data.NumParticles; ++P)
						{
							if (Data.ParticleSurfSlot[P] == CS_FLESH_NOT_SURFACE) continue;
							const FVector3d Rest = P3(Data.RestPositions[P]);
							if (FVector3d::Dist(Rest, FVector3d(Frame.Point)) > 15.0) continue;
							const FVector3d Out = Site.Grip == EGrip::Wrap
								? FVector3d(Rest.X - Frame.Point.X, Rest.Y - Frame.Point.Y, 0.0).GetSafeNormal() : FVector3d(Frame.Normal);
							const double Drag = FVector3d::DotProduct(P3(Positions[P]) - P3(BaseNow[P]), Out);
							if (Drag > M.ReleaseDrag)
							{
								M.ReleaseDrag = Drag;
								M.ReleaseDragFrame = Index;
							}
						}
					}
					if (Index > Frames - SettleFrames)
					{
						if (SettleSum.IsEmpty()) SettleSum.Init(FVector3d::ZeroVector, Positions.Num());
						for (int32 P = 0; P < Positions.Num(); ++P) SettleSum[P] += P3(Positions[P]) - P3(BaseNow[P]);
					}

					// 采样点：抓 − 基线，按局部坐标拆
					const TArray<FVector3d>& BaseRow = BaseSamples[Index - 1];
					const int32 IndentFrame = Site.Grip == EGrip::Pinch ? PressedFrame : PeakFrame;
					for (int32 K = 0; K < Samples.Num(); ++K)
					{
						const FSample& Sample = Samples[K];
						const FVector3d X = P3(Positions[Sample.Particle]);
						const FVector3d D = X - BaseRow[K];
						const double Step = Index > 1 ? FVector3d::Dist(X, PrevSample[K]) : 0.0;
						PrevSample[K] = X;
						if (bMain)
						{
							Csv += FString::Printf(TEXT("%s,%d,%.4f,%s,%d,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f\n"),
								Site.Name, Index, Time, Sample.Name, Sample.bContact ? 1 : 0, X.X, X.Y, X.Z,
								FVector3d::DotProduct(D, Sample.Normal), FVector3d::DotProduct(D, Sample.Tangent1), FVector3d::DotProduct(D, Sample.Tangent2),
								D.Length(), Step, FMath::Min(HandClearance(Hand, X), 99.0), Weight);
						}
						if (K == FoldSample && Index == LiftStartFrame) M.FoldAtLift = FVector3d::DotProduct(D, Sample.Normal);
						if (K == FoldSample && Index == PeakFrame) M.FoldAtPeak = FVector3d::DotProduct(D, Sample.Normal);
						if (Index == IndentFrame && Sample.bContact) M.Indent = FMath::Min(M.Indent, FVector3d::DotProduct(D, Sample.Normal));
					}

					if (Index == PeakFrame)
					{
						// 鼓包：抓握点 12 cm 内、离手 0.5 cm 以外的体表点沿局部朝外方向的位移
						for (int32 P = 0; P < Data.NumParticles; ++P)
						{
							const FVector3d Rest = P3(Data.RestPositions[P]);
							const FVector3d D = P3(Positions[P]) - P3(BasePeak[P]);
							M.MaxDisplacement = FMath::Max(M.MaxDisplacement, D.Length());
							if (Data.ParticleSurfSlot[P] == CS_FLESH_NOT_SURFACE || FVector3d::Dist(Rest, Frame.Point) > 12.0) continue;
							if (HandClearance(Hand, P3(Positions[P])) < 0.5) continue;
							const FVector3d Out = Site.Grip == EGrip::Wrap
								? FVector3d(Rest.X - Frame.Point.X, Rest.Y - Frame.Point.Y, 0.0).GetSafeNormal() : FVector3d(Frame.Normal);
							M.Bulge = FMath::Max(M.Bulge, FVector3d::DotProduct(D, Out));
						}
						double GrabVolume = 0.0;
						double BaseVolume = 0.0;
						for (int32 T = 0; T < Data.Tets.Num(); ++T)
						{
							const FUintVector4& Tet = Data.Tets[T];
							const FVector3d Centroid = 0.25 * (P3(Data.RestPositions[Tet.X]) + P3(Data.RestPositions[Tet.Y]) + P3(Data.RestPositions[Tet.Z]) + P3(Data.RestPositions[Tet.W]));
							if (FVector3d::Dist(Centroid, Frame.Point) > 8.0) continue;
							auto Volume = [&Tet](const TArray<FVector4f>& X)
							{
								const FVector3d A = P3(X[Tet.X]);
								return FVector3d::DotProduct(P3(X[Tet.Y]) - A, FVector3d::CrossProduct(P3(X[Tet.Z]) - A, P3(X[Tet.W]) - A)) / 6.0;
							};
							GrabVolume += Volume(Positions);
							BaseVolume += Volume(BasePeak);
						}
						M.LocalVolume = BaseVolume > 0.0 ? GrabVolume / BaseVolume : 0.0;

						if (bMain)
						{
							FVector Eye;
							FVector Target;
							ShotCamera(Site, Frame, Eye, Target);
							AddLights(Rig.World);
							FHandVisual Visual;
							Visual.Update(Rig.World, Hand);
							CSFleshTest::Capture(Rig.World, Eye, Target);   // 空拍一张：头一次捕获拿不到灯和手套材质
							CSFleshTest::SaveShot(CSFleshTest::Capture(Rig.World, Eye, Target), FString::Printf(TEXT("human_grab_%s.png"), Site.Name));
						}
					}
					if (Index == Frames)
					{
						int32 Worst = INDEX_NONE;
						for (int32 P = 0; P < Positions.Num(); ++P)
						{
							M.FinalOffset = FMath::Max(M.FinalOffset, FVector3d::Dist(P3(Positions[P]), P3(BaseNow[P])));
							const double Error = (SettleSum[P] / double(SettleFrames)).Length();
							if (Error > M.Recovery)
							{
								M.Recovery = Error;
								Worst = P;
							}
						}
						if (Worst != INDEX_NONE)
						{
							bool bNextToBone = false;
							for (uint32 E = Setup->VertexTetOffsets[Worst]; E < Setup->VertexTetOffsets[Worst + 1]; ++E)
							{
								const FUintVector4& Tet = Setup->Tets[Setup->VertexTetEntries[E] >> 2];
								const uint32 Ids[4] = { Tet.X, Tet.Y, Tet.Z, Tet.W };
								for (const uint32 Id : Ids) bNextToBone |= !(Setup->RestPositions[Id].W > 0.0f);
							}
							M.RecoveryWhere = FString::Printf(TEXT("particle %d at rest %s, %s, %s, mean offset from the baseline %s, %s"), Worst,
								*P3(Setup->RestPositions[Worst]).ToString(), Setup->ParticleSurfSlot[Worst] != CS_FLESH_NOT_SURFACE ? TEXT("surface") : TEXT("interior"),
								bNextToBone ? TEXT("next to bone") : TEXT("no bone"), *(SettleSum[Worst] / double(SettleFrames)).ToString(),
								Hand.IsEmpty() ? TEXT("hand removed") : *FString::Printf(TEXT("%.2f cm from the hand"), HandClearance(Hand, P3(Positions[Worst]))));
						}
					}
					return true;
				}, Frame, Samples, Friction);
		};

		FGrabMetrics M;
		if (!GrabPass(true, -1.0f, M)) return false;
		const double LiftFollow = Site.Lift > 0.0 ? (M.FoldAtPeak - M.FoldAtLift) / Site.Lift : 0.0;
		AddInfo(FString::Printf(TEXT("%-8s indent %.2f cm (press %.1f), bulge %.2f cm, max displacement %.2f cm, local volume %.4f, max penetration %.3f cm gripping / %.3f letting go, ")
			TEXT("lift follow %.2f, release drag %.2f cm (frame %d), recovery %.3f cm (last frame incl. jiggle %.3f), inverted %d (baseline %d, peak %d in one frame, first frame %d, %d after the hand left), bone drift %.1e, asleep drift %.1e, awake particles %d"),
			Site.Name, M.Indent, Site.Depth, M.Bulge, M.MaxDisplacement, M.LocalVolume, M.MaxPenetration, M.ReleasePenetration, LiftFollow, M.ReleaseDrag, M.ReleaseDragFrame,
			M.Recovery, M.FinalOffset, M.Inverted, BaseInverted, M.InvertedPeak, M.InvertedFirstFrame, M.InvertedAfterRelease, M.BoneDrift, M.SleepDrift, M.Awake));
		if (!M.InvertedWhere.IsEmpty()) AddInfo(FString::Printf(TEXT("%-8s inverted tets at %s"), Site.Name, *M.InvertedWhere));
		if (M.Recovery >= 0.1) AddInfo(FString::Printf(TEXT("%-8s worst recovery: %s"), Site.Name, *M.RecoveryWhere));
		const FString Prefix = FString(Site.Name) + TEXT(": ");
		TestTrue(Prefix + TEXT("no NaN"), M.bFinite);
		TestEqual(Prefix + TEXT("baseline has no inverted tets"), BaseInverted, 0);
		// 指尖带着摩擦按下去时，个别四面体会短暂翻转（关掉摩擦就没有；stable Neo-Hookean 对翻转有定义、会自己翻回来）。
		// 判的是：任何一帧不超过醒着的四面体的千分之一，手走了以后一个都没有，且形状完全回到基线（见下面的回弹）
		TestTrue(Prefix + TEXT("inversions while gripping stay transient and rare (< 0.1% of the awake tets in any frame)"),
			M.InvertedPeak * 1000 < FMath::Max(M.Awake * 4, 1));
		TestEqual(Prefix + TEXT("no inverted tets once the hand has left"), M.InvertedAfterRelease, 0);
		TestTrue(Prefix + TEXT("auto-wake ramps exactly like the manual wake of the baseline"), M.bWeightsMatch);
		TestTrue(Prefix + TEXT("bones stay on the animation (exactly)"), M.BoneDrift < 1e-4);
		TestTrue(Prefix + TEXT("asleep flesh stays on the animation (exactly)"), M.SleepDrift < 1e-4);
		TestTrue(Prefix + TEXT("the hand pushed the flesh in (contact samples moved in by > 30% of the press)"), M.Indent < -0.3 * Site.Depth);
		// 鼓包只对握判：一圈指头把肉往里挤，体积要从手的上下沿走。捏是把肉往折子里收、旁边跟着往下陷，鼓起来的就是夹在指间的
		// 折子本身（贴着手，不算鼓包）—— 以前量到的 0.7–1.6 cm「鼓包」是翻上来盖住指头的肉（2026-11-16 接触补上表面三角、
		// 只许往体内推以后消失）。手掌平按在胸口是骨头上一层薄肉的受限压缩，只判体积
		if (Site.Grip == EGrip::Wrap) TestTrue(Prefix + TEXT("the flesh bulged around the hand (> 0.1 cm)"), M.Bulge > 0.1);
		// 局部体积：接触补上表面三角以后，手按多深肉就真的被压多深（以前胶囊从顶点之间陷进面里 0.6–0.9 cm，实际压得浅）；
		// ν = 0.45 的肉被一圈手指箍住时有一部分是压缩而不是往外鼓（前臂 1 cm 一圈：体积 0.90），阈值防的是塌陷
		TestTrue(Prefix + TEXT("local volume kept within 12%"), FMath::Abs(M.LocalVolume - 1.0) < 0.12);
		// 穿入按握着的时候判，阈值是格长的三分之一
		TestTrue(Prefix + TEXT("while gripping, no particle more than 0.5 cm inside a capsule"), M.MaxPenetration < 0.5);
		// 不粘手：松手以后肉不跟着手出来（以前大腿被拇指兜出 10 cm、胸口 4.8 cm）。回弹时冲过头的晃动在 0.4 cm 以内
		TestTrue(Prefix + TEXT("the hand does not drag the flesh out when letting go (< 0.5 cm beyond the baseline)"), M.ReleaseDrag < 0.5);
		TestTrue(Prefix + TEXT("back to the baseline after the hand left (mean offset over the last 0.5 s < 0.3 cm)"), M.Recovery < 0.3);

		// 摩擦对照：同一个部位把胶囊摩擦关掉再跑一遍。指头是圆的，夹住的折子被两边挤着往外冒，关掉摩擦也提得起来
		// （2026-11-16 起；以前关掉摩擦就提不起来，是因为指头陷在面底下、夹不住折子）—— 摩擦只记不判
		FGrabMetrics NoFriction;
		if (!GrabPass(false, 0.0f, NoFriction)) return false;
		const double FollowWithoutFriction = Site.Lift > 0.0 ? (NoFriction.FoldAtPeak - NoFriction.FoldAtLift) / Site.Lift : 0.0;
		AddInfo(FString::Printf(TEXT("%-8s without capsule friction: lift follow %.2f, release drag %.2f cm, inverted %d (peak %d), recovery %.3f cm, indent %.2f cm"),
			Site.Name, FollowWithoutFriction, NoFriction.ReleaseDrag, NoFriction.Inverted, NoFriction.InvertedPeak, NoFriction.Recovery, NoFriction.Indent));
		if (!NoFriction.InvertedWhere.IsEmpty()) AddInfo(FString::Printf(TEXT("%-8s without friction, inverted tets at %s"), Site.Name, *NoFriction.InvertedWhere));
		if (Site.Lift > 0.0) TestTrue(Prefix + TEXT("the pinched fold followed the lift (> 15%)"), LiftFollow > 0.15);
	}
	const FString CsvPath = FPaths::ProjectSavedDir() / TEXT("FleshSim") / TEXT("human_grab_samples.csv");
	FFileHelper::SaveStringToFile(Csv, *CsvPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
	AddInfo(FString::Printf(TEXT("CSV %s"), *CsvPath));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshHumanLocalSimSwitchTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.Human.LocalSimSwitch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshHumanLocalSimSwitchTest::RunTest(const FString& Parameters)
{
	// 偏离动画的量 d = x − x_anim（肚子区域与过渡带的粒子）。跳变 = max |d(t) − d(t−1)|（一帧里 d 变了多少：睡下时一下子归零
	// 就是「啪」的一跳），二阶差分 = max |d(t) − 2d(t−1) + d(t−2)|（醒来时下沉一下子开始就是一记顿挫）。两遍：缓动 vs 一帧切完。
	if (!CSFleshHuman::HasData(*this)) return true;
	using namespace CSFleshHuman;

	struct FRunResult
	{
		TArray<double> Jump;
		TArray<double> Jerk;
		TArray<double> MaxDev;
		TArray<float> Weight;
		double BoneDrift = 0.0;
		double SleepDrift = 0.0;
		int32 Inverted = 0;
		bool bFinite = true;
	};
	FRunResult Results[2];
	FString Csv = TEXT("run,frame,time,weight,max_dev,jump,jerk,sample,dx,dy,dz\n");
	for (int32 Run = 0; Run < 2; ++Run)
	{
		const bool bInstant = Run == 1;
		const TCHAR* RunName = bInstant ? TEXT("instant") : TEXT("eased");
		FRunResult& R = Results[Run];
		TArray<int32> Members;
		TArray<TPair<const TCHAR*, int32>> Samples;
		TArray<FVector3d> Dev1;   // 上一帧的 d
		TArray<FVector3d> Dev2;   // 上上帧的 d
		R.Jump.Init(0.0, LodFrames + 1);
		R.Jerk.Init(0.0, LodFrames + 1);
		R.MaxDev.Init(0.0, LodFrames + 1);
		R.Weight.Init(0.0f, LodFrames + 1);
		const bool bRan = RunLodSwitch(*this, bInstant, false,
			[&](int32 Index, double Time, const TArray<FVector4f>& Positions, CSFleshTest::FRig& Rig)
			{
				const FCSFleshSetupData& Data = Rig.Flesh->GetSetupData();
				if (Members.IsEmpty())
				{
					for (int32 P = 0; P < Data.NumParticles; ++P)
					{
						if (Data.RestPositions[P].W > 0.0f && InRegion(Data, P, 1)) Members.Add(P);
					}
					Dev1.Init(FVector3d::ZeroVector, Members.Num());   // t = 0：全在 rest、动画也在 rest
					Dev2.Init(FVector3d::ZeroVector, Members.Num());
					Samples.Emplace(TEXT("front"), NearestParticle(Data, FVector3d(0.0, -21.0, 100.0), true));
					Samples.Emplace(TEXT("deep"), NearestParticle(Data, FVector3d(0.0, -12.0, 100.0), false));
					Samples.Emplace(TEXT("band"), NearestParticle(Data, FVector3d(0.0, -20.0, 113.0), true));
					Samples.Emplace(TEXT("outside"), NearestParticle(Data, FVector3d(0.0, -22.0, 122.0), true));
				}
				const FVector3d Offset = SwayOffset(Time);
				const float Weight = Rig.Flesh->GetRegionWeight(BellyName());
				const TArray<double> Weights = { 0.0, double(Weight) };
				R.Weight[Index] = Weight;
				R.bFinite = R.bFinite && CSFleshTest::AllFinite(Positions);
				R.Inverted += CSFleshSetup::CountInvertedTets(Data, Positions);
				for (int32 P = 0; P < Data.NumParticles; ++P)
				{
					const double Drift = FVector3d::Dist(P3(Positions[P]), P3(Data.RestPositions[P]) + Offset);
					if (!(Data.RestPositions[P].W > 0.0f)) R.BoneDrift = FMath::Max(R.BoneDrift, Drift);
					else if (ParticleWeight(Data, P, Weights) <= 0.0) R.SleepDrift = FMath::Max(R.SleepDrift, Drift);
				}
				for (int32 K = 0; K < Members.Num(); ++K)
				{
					const int32 P = Members[K];
					const FVector3d D = P3(Positions[P]) - (P3(Data.RestPositions[P]) + Offset);
					R.MaxDev[Index] = FMath::Max(R.MaxDev[Index], D.Length());
					R.Jump[Index] = FMath::Max(R.Jump[Index], (D - Dev1[K]).Length());
					if (Index >= 2) R.Jerk[Index] = FMath::Max(R.Jerk[Index], (D - 2.0 * Dev1[K] + Dev2[K]).Length());
					Dev2[K] = Dev1[K];
					Dev1[K] = D;
				}
				for (const TPair<const TCHAR*, int32>& Sample : Samples)
				{
					if (Sample.Value == INDEX_NONE) continue;
					const FVector3d D = P3(Positions[Sample.Value]) - (P3(Data.RestPositions[Sample.Value]) + Offset);
					Csv += FString::Printf(TEXT("%s,%d,%.4f,%.4f,%.5f,%.5f,%.5f,%s,%.5f,%.5f,%.5f\n"), RunName, Index, Time, Weight,
						R.MaxDev[Index], R.Jump[Index], R.Jerk[Index], Sample.Key, D.X, D.Y, D.Z);
				}
				return true;
			});
		if (!bRan) return false;
	}
	const FString CsvPath = FPaths::ProjectSavedDir() / TEXT("FleshSim") / TEXT("human_lod_switch.csv");
	FFileHelper::SaveStringToFile(Csv, *CsvPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);

	auto WindowMax = [](const TArray<double>& Values, int32 First, int32 Last)
	{
		double Max = 0.0;
		for (int32 F = First; F <= Last && F < Values.Num(); ++F) Max = FMath::Max(Max, Values[F]);
		return Max;
	};
	// 窗口（帧）：醒 [30, 50]、稳态 [70, 119]、睡 [120, 155]、睡完 [156, 180]
	double WakeJerk[2], SteadyJump[2], SteadyJerk[2], SleepJump[2], SleepJerk[2], SteadyDev[2], AfterDev[2];
	for (int32 Run = 0; Run < 2; ++Run)
	{
		const FRunResult& R = Results[Run];
		WakeJerk[Run] = WindowMax(R.Jerk, LodWakeFrame, LodWakeFrame + 20);
		SteadyJump[Run] = WindowMax(R.Jump, 70, LodSleepFrame - 1);
		SteadyJerk[Run] = WindowMax(R.Jerk, 70, LodSleepFrame - 1);
		SleepJump[Run] = WindowMax(R.Jump, LodSleepFrame, LodSleepFrame + 35);
		SleepJerk[Run] = WindowMax(R.Jerk, LodSleepFrame, LodSleepFrame + 35);
		SteadyDev[Run] = WindowMax(R.MaxDev, 70, LodSleepFrame - 1);
		AfterDev[Run] = WindowMax(R.MaxDev, LodSleepFrame + 36, LodFrames);
		AddInfo(FString::Printf(TEXT("%-7s wake jerk %.4f | steady: deviation %.3f, jump %.4f, jerk %.4f | sleep: jump %.4f, jerk %.4f | after sleep deviation %.1e | bone drift %.1e, asleep drift %.1e, inverted %d (cm)"),
			Run == 0 ? TEXT("eased") : TEXT("instant"), WakeJerk[Run], SteadyDev[Run], SteadyJump[Run], SteadyJerk[Run], SleepJump[Run], SleepJerk[Run],
			AfterDev[Run], R.BoneDrift, R.SleepDrift, R.Inverted));
		TestTrue(TEXT("No NaN"), R.bFinite);
		TestEqual(TEXT("No inverted tets"), R.Inverted, 0);
		TestTrue(TEXT("Bones follow the animation exactly"), R.BoneDrift < 1e-3);
		TestTrue(TEXT("Asleep flesh sits exactly on the animation"), R.SleepDrift < 1e-3);
		TestTrue(TEXT("Back on the animation once asleep"), AfterDev[Run] < 1e-3);
	}
	AddInfo(FString::Printf(TEXT("CSV %s"), *CsvPath));
	// 「看不出切换」= 切换窗口里的跳变 / 顿挫不超过醒着时本来就有的晃动（同一遍的稳态窗口）的 1.5 倍；硬切的要明显超出它
	TestTrue(TEXT("The awake belly really leaves the animation (> 0.1 cm), so there is something to pop"), SteadyDev[0] > 0.1);
	TestTrue(TEXT("Instant sleep pops: one frame jumps by most of the deviation"), SleepJump[1] > 0.5 * SteadyDev[1]);
	TestTrue(TEXT("Eased sleep: no frame jumps more than 1.5x the steady frame-to-frame motion"), SleepJump[0] < 1.5 * SteadyJump[0]);
	TestTrue(TEXT("Eased sleep removes at least 2/3 of the pop"), SleepJump[0] < SleepJump[1] / 3.0);
	TestTrue(TEXT("Instant wake jolts: onset jerk above 2x the steady jiggle"), WakeJerk[1] > 2.0 * SteadyJerk[1]);
	TestTrue(TEXT("Eased wake: onset jerk within 1.5x the steady jiggle"), WakeJerk[0] < 1.5 * SteadyJerk[0]);
	return true;
}

// -----------------------------------------------------------------------------
// 诊断（不设门槛）：人体的耗时（全身都醒 / 只醒前臂 / 全睡），与给人看的逐帧图（前臂握、肚子捏、局部模拟缓动 vs 硬切）。
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshHumanTimingTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.Diagnostics.HumanTiming",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshHumanTimingTest::RunTest(const FString& Parameters)
{
	if (!CSFleshHuman::HasData(*this)) return true;
	struct FCase
	{
		const TCHAR* Name;
		float Cell;
		bool bLocal;
		bool bForearmAwake;
		bool bHand = false;   // 握着前臂的手（16 根胶囊，握紧时的姿势）：量胶囊对表面三角的接触要多少
	};
	const FCase Cases[] = {
		{ TEXT("cell 1.5, all awake"), 1.5f, false, true },
		{ TEXT("cell 1.5, forearm awake"), 1.5f, true, true },
		{ TEXT("cell 1.5, forearm gripped"), 1.5f, true, true, true },
		{ TEXT("cell 1.5, all asleep"), 1.5f, true, false },
		{ TEXT("cell 2.0, all awake"), 2.0f, false, true },
		{ TEXT("cell 2.0, forearm awake"), 2.0f, true, true },
	};
	for (const FCase& Case : Cases)
	{
		FCSFleshRegion Region;
		Region.Name = TEXT("forearm");
		Region.Box = FBox::BuildAABB(FVector(23.8, -9.0, 92.0), FVector(7.0, 7.0, 10.0));
		Region.bStartAwake = Case.bForearmAwake;
		CSFleshTest::FRig Rig;
		const bool bMade = CSFleshTest::MakeRig(*this, { CSFleshHuman::Body(Case.Cell) },
			[&Case, &Region](UCSFleshSimComponent& Flesh)
			{
				Flesh.bGround = false;
				Flesh.bLocalSimulation = Case.bLocal;
				Flesh.Regions = { Region };
			}, Rig);
		if (!bMade) return false;
		const FCSFleshSetupData& Data = Rig.Flesh->GetSetupData();
		if (Case.bHand)
		{
			const CSFleshHuman::FSite Site = CSFleshHuman::Sites()[0];
			CSFleshHuman::FGripFrame Grip;
			if (!TestTrue(TEXT("Forearm grip frame"), CSFleshHuman::MakeFrame(Data, Site, Grip))) return false;
			Rig.Flesh->SetGrabCapsules(CSFleshHuman::HandCapsules(Site, Grip, 1.0));
		}
		int32 Dynamic = 0;
		int32 Awake = 0;
		const TArray<double> Weights = { 0.0, Case.bForearmAwake ? 1.0 : 0.0 };
		for (int32 P = 0; P < Data.NumParticles; ++P)
		{
			if (!(Data.RestPositions[P].W > 0.0f)) continue;
			++Dynamic;
			Awake += (!Case.bLocal || CSFleshHuman::ParticleWeight(Data, P, Weights) > 0.0) ? 1 : 0;
		}
		auto WaitGpu = []()
		{
			ENQUEUE_RENDER_COMMAND(CSFleshHumanTimingIdle)([](FRHICommandListImmediate& RHICmdList) { RHICmdList.SubmitAndBlockUntilGPUIdle(); });
			FlushRenderingCommands();
		};
		CSFleshTest::Step(Rig, 20);
		WaitGpu();
		const int32 Frames = 120;
		const double Start = FPlatformTime::Seconds();
		CSFleshTest::Step(Rig, Frames);
		WaitGpu();
		const double Pipelined = (FPlatformTime::Seconds() - Start) * 1000.0 / Frames;
		const double StartSerial = FPlatformTime::Seconds();
		for (int32 Frame = 0; Frame < 30; ++Frame)
		{
			Rig.Flesh->StepSimulation(CSFleshTest::FrameDt);
			WaitGpu();
		}
		const double Serial = (FPlatformTime::Seconds() - StartSerial) * 1000.0 / 30.0;
		AddInfo(FString::Printf(TEXT("%-26s %6d particles (%6d dynamic, %6d awake), %6d tets, %2d colors, %3d passes/frame: %.3f ms/frame pipelined, %.3f ms waiting each frame, render thread %.3f ms"),
			Case.Name, Data.NumParticles, Dynamic, Awake, Data.Tets.Num(), Data.ColorRanges.Num(), Rig.Flesh->GetLastFramePasses(), Pipelined, Serial,
			Rig.Flesh->GetLastFrameRenderThreadMs()));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshHumanStabilityTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.Diagnostics.HumanStability",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshHumanStabilityTest::RunTest(const FString& Parameters)
{
	// 不抓、只醒一个区域：逐帧找第一个离 rest 超过 3 cm 的粒子，把它和它的四面体邻域打出来。几组求解参数对照
	if (!CSFleshHuman::HasData(*this)) return true;
	using namespace CSFleshHuman;
	struct FVariant
	{
		const TCHAR* Name;
		TFunction<void(UCSFleshSimComponent&)> Tweak;
	};
	const FVariant Variants[] = {
		{ TEXT("default"), nullptr },
		{ TEXT("damping 0"), [](UCSFleshSimComponent& F) { for (FCSFleshBodySpec& Spec : F.Bodies) Spec.Damping = 0.0f; } },
		{ TEXT("4 iterations"), [](UCSFleshSimComponent& F) { F.Iterations = 4; } },
		{ TEXT("16 substeps"), [](UCSFleshSimComponent& F) { F.Substeps = 16; } },
	};
	for (const FSite& Site : Sites())
	for (const FVariant& Variant : Variants)
	{
		if (FCString::Strcmp(Site.Name, TEXT("calf")) != 0 && FCString::Strcmp(Site.Name, TEXT("belly")) != 0) continue;
		FGripFrame Frame;
		TArray<FSample> Samples;
		bool bReported = false;
		bool bTweaked = false;
		TArray<FVector4f> Previous;
		AddInfo(FString::Printf(TEXT("=== %s, %s"), Site.Name, Variant.Name));
		const bool bRan = RunSite(*this, Site, 1.5f, false, false, 40,
			[&](int32 Index, double, const TArray<FVector4f>& Positions, const TArray<FCSFleshCapsule>&, CSFleshTest::FRig& Rig)
			{
				// 参数在第一帧之后才改（setup 已经做完）；材料每帧现算，阻尼改了下一帧就生效
				if (!bTweaked && Variant.Tweak)
				{
					Variant.Tweak(*Rig.Flesh);
					bTweaked = true;
				}
				const FCSFleshSetupData& Data = Rig.Flesh->GetSetupData();
				double MaxMove = 0.0;
				TArray<TPair<double, int32>> Worst;
				for (int32 P = 0; P < Data.NumParticles; ++P)
				{
					const double Move = FVector3d::Dist(P3(Positions[P]), P3(Data.RestPositions[P]));
					MaxMove = FMath::Max(MaxMove, FMath::IsFinite(Move) ? Move : 1e30);
					Worst.Emplace(FMath::IsFinite(Move) ? Move : 1e30, P);
				}
				if (Index % 5 == 0 || MaxMove >= 3.0)
				{
					AddInfo(FString::Printf(TEXT("%s frame %d: max move %.4g cm, inverted %d, weight %.4f"), Site.Name, Index, MaxMove,
						CSFleshSetup::CountInvertedTets(Data, Positions), Rig.Flesh->GetRegionWeight(FName(Site.Name))));
				}
				if (bReported || MaxMove < 3.0)
				{
					Previous = Positions;
					return true;
				}
				bReported = true;
				Worst.Sort([](const TPair<double, int32>& A, const TPair<double, int32>& B) { return A.Key > B.Key; });
				const TArray<double> Weights = { 0.0, double(Rig.Flesh->GetRegionWeight(FName(Site.Name))) };
				const double LatticeVolume = 1.5 * 1.5 * 1.5 / 6.0;
				for (int32 K = 0; K < FMath::Min(6, Worst.Num()); ++K)
				{
					const int32 P = Worst[K].Value;
					const uint32 Begin = Data.VertexTetOffsets[P];
					const uint32 End = Data.VertexTetOffsets[P + 1];
					double MinQuality = 1e30;
					double MaxQuality = 0.0;
					int32 KinematicNeighbors = 0;
					int32 Color = CSFleshTest::ColorOf(Data, uint32(P));
					for (uint32 E = Begin; E < End; ++E)
					{
						const int32 T = int32(Data.VertexTetEntries[E] >> 2);
						const double Quality = double(Data.TetRest[T * 3 + 0].W) / LatticeVolume;
						MinQuality = FMath::Min(MinQuality, Quality);
						MaxQuality = FMath::Max(MaxQuality, Quality);
						const FUintVector4& Tet = Data.Tets[T];
						const uint32 Ids[4] = { Tet.X, Tet.Y, Tet.Z, Tet.W };
						for (const uint32 Id : Ids) KinematicNeighbors += Data.RestPositions[Id].W > 0.0f ? 0 : 1;
					}
					const FVector3d Before = Previous.Num() == Positions.Num() ? P3(Previous[P]) : FVector3d::ZeroVector;
					AddInfo(FString::Printf(TEXT("  particle %d move %.4g: rest %s, before %s, now %s, mass %.3g g, %d tets (rest volume / lattice %.2f..%.2f), %d kinematic corners, color %d, weight %.4f, region code 0x%06x, %s"),
						P, Worst[K].Key, *P3(Data.RestPositions[P]).ToString(), *Before.ToString(), *P3(Positions[P]).ToString(),
						1000.0 / FMath::Max(double(Data.RestPositions[P].W), 1e-30), int32(End - Begin), MinQuality, MaxQuality, KinematicNeighbors, Color,
						ParticleWeight(Data, P, Weights), Data.ParticleRegions[P], Data.ParticleSurfSlot[P] != CS_FLESH_NOT_SURFACE ? TEXT("surface") : TEXT("interior")));
				}
				Previous = Positions;
				return true;
			}, Frame, Samples);
		if (!bRan) return false;
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshHumanStickTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.Diagnostics.HumanStick",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshHumanStickTest::RunTest(const FString& Parameters)
{
	// 手走的时候肉被带出来多少（「粘连」）：每个部位基线 + 抓，逐帧记
	// - drag：松手以后，体表粒子 / 渲染皮肤顶点沿局部朝外方向比基线多出来的最大量（被手兜出来的「帐篷」高度）
	// - draped：离手 0.3 cm 以内、却在胶囊轴「外侧」（朝外方向超过半个半径）的体表粒子数 —— 肉搭到了指头上面
	// - face：胶囊从顶点之间切进表面三角的最大深度（三个顶点都在这个胶囊外面）—— 顶点上的接触看不见的那部分
	// 逐帧写 Saved/FleshSim/human_stick.csv。
	if (!CSFleshHuman::HasData(*this)) return true;
	using namespace CSFleshHuman;
	const float Cell = 1.5f;
	const int32 Frames = 180;
	FString Csv = TEXT("site,friction,frame,time,hand,drag_sim,drag_render,draped,face_pen,vertex_pen\n");
	for (const FSite& Site : Sites())
	for (const float Friction : { -1.0f, 0.0f })
	{
		const TCHAR* FrictionName = Friction < 0.0f ? TEXT("default") : TEXT("off");
		const int32 ReleaseFrame = Site.Grip == EGrip::Pinch ? 102 : 84;
		FGripFrame Frame;
		TArray<FSample> Samples;
		TArray<TArray<FVector4f>> Base;
		Base.Reserve(Frames);
		if (!RunSite(*this, Site, Cell, false, false, Frames,
			[&](int32, double, const TArray<FVector4f>& Positions, const TArray<FCSFleshCapsule>&, CSFleshTest::FRig&)
			{
				Base.Add(Positions);
				return true;
			}, Frame, Samples)) return false;

		// 部位附近（rest 15 cm 内）的体表粒子、渲染顶点与表面三角
		TArray<int32> NearSurface;
		TArray<int32> NearRender;
		TArray<FVector3d> RenderOut;
		TArray<int32> NearTris;
		double DragSim = 0.0;
		int32 DragSimFrame = 0;
		FString DragSimWhere;
		double DragRender = 0.0;
		int32 DragRenderFrame = 0;
		int32 DrapedMax = 0;
		int32 DrapedMaxFrame = 0;
		int32 DrapedAtRelease = 0;
		double FacePen = 0.0;
		int32 FacePenFrame = 0;
		double VertexPen = 0.0;
		auto OutDir = [&Site, &Frame](const FVector3d& Rest)
		{
			return Site.Grip == EGrip::Wrap ? FVector3d(Rest.X - Frame.Point.X, Rest.Y - Frame.Point.Y, 0.0).GetSafeNormal() : FVector3d(Frame.Normal);
		};
		const bool bRan = RunSite(*this, Site, Cell, true, false, Frames,
			[&](int32 Index, double Time, const TArray<FVector4f>& Positions, const TArray<FCSFleshCapsule>& Hand, CSFleshTest::FRig& Rig)
			{
				const FCSFleshSetupData& Data = Rig.Flesh->GetSetupData();
				if (NearSurface.IsEmpty())
				{
					for (int32 P = 0; P < Data.NumParticles; ++P)
					{
						if (Data.ParticleSurfSlot[P] == CS_FLESH_NOT_SURFACE || !(Data.RestPositions[P].W > 0.0f)) continue;
						if (FVector3d::Dist(P3(Data.RestPositions[P]), FVector3d(Frame.Point)) < 15.0) NearSurface.Add(P);
					}
					for (int32 V = 0; V < Data.NumRenderVertices; ++V)
					{
						const FUintVector4& Ids = Data.EmbedIndices[V];
						const FVector4f& W = Data.EmbedWeights[V];
						const FVector3d Rest = P3(Data.RestPositions[Ids.X]) * W.X + P3(Data.RestPositions[Ids.Y]) * W.Y + P3(Data.RestPositions[Ids.Z]) * W.Z
							+ P3(Data.RestPositions[Ids.W]) * W.W;
						if (FVector3d::Dist(Rest, FVector3d(Frame.Point)) >= 15.0) continue;
						NearRender.Add(V);
						RenderOut.Add(OutDir(Rest));
					}
					for (int32 T = 0; T < Data.SurfTris.Num(); ++T)
					{
						const FUintVector4& Tri = Data.SurfTris[T];
						if (FVector3d::Dist(P3(Data.RestPositions[Tri.X]), FVector3d(Frame.Point)) < 15.0) NearTris.Add(T);
					}
				}
				const TArray<FVector4f>& B = Base[Index - 1];
				double DragSimNow = 0.0;
				double DragRenderNow = 0.0;
				int32 DrapedNow = 0;
				double FacePenNow = 0.0;
				double VertexPenNow = 0.0;
				for (const int32 P : NearSurface)
				{
					const FVector3d X = P3(Positions[P]);
					const FVector3d Out = OutDir(P3(Data.RestPositions[P]));
					if (Index >= ReleaseFrame)
					{
						const double Drag = FVector3d::DotProduct(X - P3(B[P]), Out);
						if (Drag > DragSimNow) DragSimNow = Drag;
						if (Drag > DragSim)
						{
							DragSim = Drag;
							DragSimFrame = Index;
							FVector3d Axis;
							double Clearance = 0.0;
							const int32 C = NearestCapsule(Hand, X, Axis, Clearance);
							DragSimWhere = C == INDEX_NONE ? TEXT("hand gone") : FString::Printf(TEXT("capsule %d, clearance %.2f cm, above the axis by %.2f cm"), C, Clearance,
								FVector3d::DotProduct(X - Axis, Out));
						}
					}
					FVector3d Axis;
					double Clearance = 0.0;
					const int32 C = NearestCapsule(Hand, X, Axis, Clearance);
					if (C == INDEX_NONE) continue;
					VertexPenNow = FMath::Max(VertexPenNow, -Clearance);
					if (Clearance < 0.3 && FVector3d::DotProduct(X - Axis, Out) > 0.5 * double(Hand[C].Radius)) ++DrapedNow;
				}
				if (Index >= ReleaseFrame)
				{
					for (int32 K = 0; K < NearRender.Num(); ++K)
					{
						const FUintVector4& Ids = Data.EmbedIndices[NearRender[K]];
						const FVector4f& W = Data.EmbedWeights[NearRender[K]];
						const FVector3d D = (P3(Positions[Ids.X]) - P3(B[Ids.X])) * W.X + (P3(Positions[Ids.Y]) - P3(B[Ids.Y])) * W.Y
							+ (P3(Positions[Ids.Z]) - P3(B[Ids.Z])) * W.Z + (P3(Positions[Ids.W]) - P3(B[Ids.W])) * W.W;
						DragRenderNow = FMath::Max(DragRenderNow, FVector3d::DotProduct(D, RenderOut[K]));
					}
					if (DragRenderNow > DragRender)
					{
						DragRender = DragRenderNow;
						DragRenderFrame = Index;
					}
				}
				for (const FCSFleshCapsule& Capsule : Hand)
				{
					const double R = double(Capsule.Radius);
					for (const int32 T : NearTris)
					{
						const FUintVector4& Tri = Data.SurfTris[T];
						const FVector3d A = P3(Positions[Tri.X]);
						const FVector3d Bv = P3(Positions[Tri.Y]);
						const FVector3d Cv = P3(Positions[Tri.Z]);
						if (CapsuleClearance(Capsule, (A + Bv + Cv) / 3.0) > 3.0) continue;
						if (CapsuleClearance(Capsule, A) <= 0.0 || CapsuleClearance(Capsule, Bv) <= 0.0 || CapsuleClearance(Capsule, Cv) <= 0.0) continue;
						FacePenNow = FMath::Max(FacePenNow, R - SegmentTriangleDistance(Capsule.A, Capsule.B, A, Bv, Cv));
					}
				}
				if (DrapedNow > DrapedMax)
				{
					DrapedMax = DrapedNow;
					DrapedMaxFrame = Index;
				}
				if (Index == ReleaseFrame) DrapedAtRelease = DrapedNow;
				if (FacePenNow > FacePen)
				{
					FacePen = FacePenNow;
					FacePenFrame = Index;
				}
				VertexPen = FMath::Max(VertexPen, VertexPenNow);
				Csv += FString::Printf(TEXT("%s,%s,%d,%.4f,%d,%.4f,%.4f,%d,%.4f,%.4f\n"), Site.Name, FrictionName, Index, Time, Hand.Num(), DragSimNow, DragRenderNow,
					DrapedNow, FacePenNow, VertexPenNow);
				return true;
			}, Frame, Samples, Friction);
		if (!bRan) return false;
		AddInfo(FString::Printf(TEXT("%-8s friction %-7s drag after release: sim %.2f cm (frame %d, %s), skin %.2f cm (frame %d) | draped particles max %d (frame %d), %d at release | face cut by a capsule %.2f cm (frame %d), vertex penetration %.2f cm"),
			Site.Name, FrictionName, DragSim, DragSimFrame, *DragSimWhere, DragRender, DragRenderFrame, DrapedMax, DrapedMaxFrame, DrapedAtRelease, FacePen, FacePenFrame,
			VertexPen));
	}
	const FString CsvPath = FPaths::ProjectSavedDir() / TEXT("FleshSim") / TEXT("human_stick.csv");
	FFileHelper::SaveStringToFile(Csv, *CsvPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
	AddInfo(FString::Printf(TEXT("CSV %s"), *CsvPath));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSFleshRecordHumanTest,
	"PCGPlugins.ComputeShaderGenerator.FleshSim.Diagnostics.RecordHuman",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSFleshRecordHumanTest::RunTest(const FString& Parameters)
{
	// 逐帧图存 Saved/FleshSimShots/seq_human_*/f####.png，再用 ffmpeg 拼成视频
	if (!CSFleshHuman::HasData(*this)) return true;
	using namespace CSFleshHuman;
	for (const FSite& Site : Sites())
	{
		FGripFrame Frame;
		TArray<FSample> Samples;
		FHandVisual Visual;
		bool bLit = false;
		int32 Saved = 0;
		const FString Folder = FString::Printf(TEXT("seq_human_%s"), Site.Name);
		const bool bRan = RunSite(*this, Site, 1.5f, true, true, 180,
			[&](int32 Index, double, const TArray<FVector4f>&, const TArray<FCSFleshCapsule>& Hand, CSFleshTest::FRig& Rig)
			{
				Visual.Update(Rig.World, Hand);
				FVector Eye;
				FVector Target;
				ShotCamera(Site, Frame, Eye, Target);
				if (!bLit)
				{
					// 进程里头一次捕获拿不到灯和手套材质（第一个部位第一帧整张发暗、手是棋盘格），先空拍一张
					AddLights(Rig.World);
					CSFleshTest::Capture(Rig.World, Eye, Target);
					bLit = true;
				}
				Saved += CSFleshTest::SaveShot(CSFleshTest::Capture(Rig.World, Eye, Target), FString::Printf(TEXT("%s/f%04d.png"), *Folder, Index)) ? 1 : 0;
				return true;
			}, Frame, Samples);
		if (!bRan) return false;
		TestEqual(FString::Printf(TEXT("%s: every frame saved"), *Folder), Saved, 180);
	}
	for (int32 Run = 0; Run < 2; ++Run)
	{
		bool bLit = false;
		int32 Saved = 0;
		const FString Folder = Run == 0 ? TEXT("seq_human_lod_eased") : TEXT("seq_human_lod_instant");
		const bool bRan = RunLodSwitch(*this, Run == 1, true,
			[&](int32 Index, double, const TArray<FVector4f>&, CSFleshTest::FRig& Rig)
			{
				if (!bLit)
				{
					AddLights(Rig.World);
					bLit = true;
				}
				// 侧面看肚子的轮廓：下沉、晃、睡下时弹回去都在这条线上
				Saved += CSFleshTest::SaveShot(CSFleshTest::Capture(Rig.World, FVector(75.0, -40.0, 104.0), FVector(0.0, -14.0, 100.0)),
					FString::Printf(TEXT("%s/f%04d.png"), *Folder, Index)) ? 1 : 0;
				return true;
			});
		if (!bRan) return false;
		TestEqual(FString::Printf(TEXT("%s: every frame saved"), *Folder), Saved, LodFrames);
	}
	return true;
}

#endif
