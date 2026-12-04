#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSClothActor.h"
#include "CSClothBandSplit.h"
#include "CSClothCurveSet.h"
#include "CSClothForceCurves.h"
#include "CSClothRunSplitActor.h"
#include "CSClothSim.h"
#include "CSClothSimComponent.h"
#include "CSClothSplitActor.h"
#include "CSGpuMeshTypes.h"
#include "CSClothLayout.ush"   // CS_CLOTH_*
#include "CSMesh.h"
#include "CSMeshOps.h"
#include "CSMeshRenderComponent.h"

#include "Components/DirectionalLightComponent.h"
#include "Components/PointLightComponent.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Components/SceneComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Animation/AnimSequence.h"
#include "CoreGlobals.h"          // GFrameCounter
#include "Engine/DirectionalLight.h"
#include "Engine/SceneCapture2D.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "UObject/StrongObjectPtr.h"
#include "StaticMeshResources.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/IConsoleManager.h"
#include "ImageCore.h"
#include "ImageUtils.h"
#include "Misc/Paths.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkinWeightVertexBuffer.h"
#include "RenderingThread.h"
#include "TextureResource.h"
#include "Tests/AutomationEditorCommon.h"

// -----------------------------------------------------------------------------
// GPU 布料（CSClothSim.h）。P0 的验收门：悬挂布 N 帧后钉点不动、自由端下降、边长误差 < 5%、
// 无 NaN；外加每帧零阻塞、rest 姿态写回恒等、碰撞 / 风 / 顶点色钉点 / 失配停摆 / 跟随宿主 / 瞬移 / 重置。
// GPU 用例必须真 RHI（-NullRHI 下本插件的 compute shader 不存在），用 Scripts/RunPluginAutomationTests.ps1 跑。
// -----------------------------------------------------------------------------

namespace CSClothTest
{
constexpr float FrameDt = 1.0f / 60.0f;

/** 宿主 actor（带根组件，才挪得动）+ 网格 + 布料组件。bSimulate 关着：用例自己逐帧 StepSimulation。 */
struct FRig
{
	UWorld* World = nullptr;
	AActor* Host = nullptr;
	UCSMesh* Mesh = nullptr;
	UCSClothSimComponent* Cloth = nullptr;
	UCSMeshRenderComponent* Render = nullptr;
};

bool MakeRig(FAutomationTestBase& Test, const FCSGpuMeshCPUData& Snapshot,
	TFunctionRef<void(UCSClothSimComponent&)> Configure, FRig& Out, bool bWithRenderComponent = false)
{
	Out = FRig();
	Out.World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("Editor test world"), Out.World)) return false;

	Out.Host = Out.World->SpawnActor<AActor>();
	if (!Test.TestNotNull(TEXT("Host actor"), Out.Host)) return false;
	USceneComponent* Root = NewObject<USceneComponent>(Out.Host);
	Out.Host->SetRootComponent(Root);
	Root->RegisterComponent();

	Out.Mesh = UCSMeshOps::AllocateGpuMesh(Out.World, 3, 3);
	if (!Test.TestTrue(TEXT("Cloth mesh upload"), UCSMeshOps::CopyFromMeshSnapshot(Out.Mesh, Snapshot))) return false;

	if (bWithRenderComponent)
	{
		Out.Render = NewObject<UCSMeshRenderComponent>(Out.Host);
		Out.Render->SetupAttachment(Root);
		Out.Render->RegisterComponent();
		Out.Render->SetGpuMesh(Out.Mesh);
	}

	Out.Cloth = NewObject<UCSClothSimComponent>(Out.Host);
	Out.Cloth->bSimulate = false;
	Configure(*Out.Cloth);
	Out.Cloth->RegisterComponent();
	Out.Cloth->SetTargetMesh(Out.Mesh);
	return Test.TestTrue(TEXT("Cloth setup"), Out.Cloth->SetupFromMeshSync());
}

void Step(FRig& Rig, int32 Frames)
{
	for (int32 Frame = 0; Frame < Frames; ++Frame) Rig.Cloth->StepSimulation(FrameDt);
}

/** 宿主在原点、单位变换时，组件的 setup 选项就是这些（SimOrigin = 宿主位置 = 0）——用例拿它在 CPU 上
 *  复刻同一份粒子编号与约束，用来量边长。 */
FCSClothSetupOptions HostAtOriginOptions(const TArray<FBox>& WorldPinBoxes, bool bTethers = true)
{
	FCSClothSetupOptions Options;
	for (const FBox& Box : WorldPinBoxes)
	{
		FCSClothSetupOptions::FPinBox& Pin = Options.PinBoxes.AddDefaulted_GetRef();
		Pin.WorldBox = Box;
	}
	Options.bBuildTethers = bTethers;
	return Options;
}

void AddPinBoxes(UCSClothSimComponent& Cloth, const TArray<FBox>& Boxes)
{
	for (const FBox& Box : Boxes)
	{
		FCSClothPinBox& Pin = Cloth.PinBoxes.AddDefaulted_GetRef();
		Pin.Box = Box;
	}
}

float RestLength(const FUintVector4& Constraint)
{
	float Rest = 0.0f;
	FMemory::Memcpy(&Rest, &Constraint.Z, sizeof(Rest));
	return Rest;
}

/** 拉伸约束的相对边长误差 |L/L0 − 1| 的均值与最大值。 */
void StretchError(const FCSClothSetupData& Data, const TArray<FVector4f>& Particles, double& OutMean, double& OutMax)
{
	OutMean = 0.0;
	OutMax = 0.0;
	int32 Count = 0;
	for (const FUintVector4& Constraint : Data.Constraints)
	{
		if (Constraint.W != CS_CLOTH_CONSTRAINT_STRETCH) continue;   // 约束按颜色存放，类型看 .W
		const float Rest = RestLength(Constraint);
		if (Rest <= UE_KINDA_SMALL_NUMBER) continue;
		const FVector3f A(Particles[Constraint.X]);
		const FVector3f B(Particles[Constraint.Y]);
		const double Error = FMath::Abs(double(FVector3f::Dist(A, B)) / double(Rest) - 1.0);
		OutMean += Error;
		OutMax = FMath::Max(OutMax, Error);
		++Count;
	}
	if (Count > 0) OutMean /= Count;
}

bool AllFinite(const TArray<FVector4f>& Particles)
{
	for (const FVector4f& P : Particles)
		if (!FMath::IsFinite(P.X) || !FMath::IsFinite(P.Y) || !FMath::IsFinite(P.Z)) return false;
	return true;
}
}

// -----------------------------------------------------------------------------
// setup 的 CPU 半程：焊接、约束计数、质量、钉点、tether、双面网格去重（无需 RHI）
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothSetupTopologyTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSim.SetupTopology",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSClothSetupTopologyTest::RunTest(const FString& Parameters)
{
	// 4×3 格、格宽 10 cm：5×4 = 20 个格点，24 个三角。
	// 边：横 4×4 + 竖 5×3 + 对角 4×3 = 43；边界边 2×4 + 2×3 = 14 ⇒ 内边 29 = 弯曲约束数。
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(40.0, 30.0), FIntPoint(4, 3), FTransform::Identity, false, Grid);
	TestEqual(TEXT("Grid vertices"), Grid.Positions.Num(), 20);
	TestEqual(TEXT("Grid triangles"), Grid.Indices.Num() / 3, 24);

	// 钉住 −X 那一列（4 个格点）：它们之间的 3 条竖边两端都钉死，不出拉伸约束。
	const FBox PinColumn(FVector(-21.0, -16.0, -1.0), FVector(-19.0, 16.0, 1.0));
	FCSClothSetupData Data;
	if (!TestTrue(TEXT("Setup builds"), CSClothSetup::BuildFromSnapshot(Grid, CSClothTest::HostAtOriginOptions({ PinColumn }), Data))) return false;

	TestEqual(TEXT("One particle per grid point"), Data.NumParticles, 20);
	TestEqual(TEXT("Every triangle survives"), Data.TriangleParticles.Num() / 3, 24);
	TestEqual(TEXT("Stretch: 43 edges minus 3 with both ends pinned"), Data.NumStretch, 40);
	TestEqual(TEXT("Bend: one per interior edge"), Data.NumBend, 29);
	TestEqual(TEXT("Pinned column"), Data.NumPinned, 4);
	TestEqual(TEXT("Tether: one per free particle"), Data.NumTether, 16);
	TestTrue(TEXT("Mass = area × density (1200 cm² × 0.2 kg/m²)"), FMath::IsNearlyEqual(Data.TotalMassKg, 0.024, 1e-6));

	int32 PinnedWithMass = 0;
	for (int32 P = 0; P < Data.NumParticles; ++P)
	{
		const bool bPinned = Data.PinGroups[P] != CS_CLOTH_FREE_PARTICLE;
		if (bPinned != (Data.RestPositions[P].W == 0.0f)) ++PinnedWithMass;
	}
	TestEqual(TEXT("InvMass is zero exactly on the pinned particles"), PinnedWithMass, 0);

	// 可达半径：最远的自由粒子沿网格离钉列 40 cm，× TetherScale（默认 1.02）。
	TestTrue(TEXT("Group 0 reach = 40 cm × TetherScale"), Data.PinGroupReach.Num() == 1
		&& FMath::IsNearlyEqual(Data.PinGroupReach[0], 40.0f * FCSClothSetupOptions().TetherScale, 0.01f));

	bool bTethersAnchored = true;
	for (const FUintVector4& Tether : Data.Constraints)
	{
		if (Tether.W != CS_CLOTH_CONSTRAINT_TETHER) continue;
		bTethersAnchored &= Data.PinGroups[Tether.X] == CS_CLOTH_FREE_PARTICLE
			&& Data.PinGroups[Tether.Y] != CS_CLOTH_FREE_PARTICLE
			&& CSClothTest::RestLength(Tether) >= FVector3f::Dist(FVector3f(Data.RestPositions[Tether.X]), FVector3f(Data.RestPositions[Tether.Y]));
	}
	TestTrue(TEXT("Tethers run from a free particle to a pinned one, never shorter than at rest"), bTethersAnchored);

	// 上色：颜色段首尾相接覆盖全部约束；同一种颜色里没有两条约束共享可动粒子；tether 全在最后的颜色里。
	int32 Covered = 0;
	bool bColorsIndependent = true;
	bool bTethersLast = true;
	bool bSeenTetherColor = false;
	for (const FIntPoint& Range : Data.ColorRanges)
	{
		bColorsIndependent &= Range.X == Covered;
		Covered += Range.Y;
		TSet<uint32> Touched;
		bool bHasTether = false, bHasDistance = false;
		for (int32 C = Range.X; C < Range.X + Range.Y; ++C)
		{
			const FUintVector4& Record = Data.Constraints[C];
			for (const uint32 P : { Record.X, Record.Y })
			{
				if (Data.RestPositions[P].W <= 0.0f) continue;   // 钉住的端点只读，共享不算冲突
				bool bAlready = false;
				Touched.Add(P, &bAlready);
				bColorsIndependent &= !bAlready;
			}
			(Record.W == CS_CLOTH_CONSTRAINT_TETHER ? bHasTether : bHasDistance) = true;
		}
		bTethersLast &= !(bHasTether && bHasDistance) && !(bSeenTetherColor && bHasDistance);
		bSeenTetherColor |= bHasTether;
	}
	TestEqual(TEXT("Colour ranges cover every constraint"), Covered, Data.Constraints.Num());
	TestTrue(TEXT("No two constraints of one colour share a movable particle"), bColorsIndependent);
	TestTrue(TEXT("Tethers get their own colours, solved last"), bTethersLast);
	TestEqual(TEXT("One free particle per tether, so the tethers fit in one colour"),
		Data.ColorRanges.Num() > 0 ? Data.ColorRanges.Last().Y : 0, Data.NumTether);
	AddInfo(FString::Printf(TEXT("%d constraints in %d colours"), Data.Constraints.Num(), Data.ColorRanges.Num()));

	// 双面：背面焊到同一批粒子上，重复三角被剔除（否则正反两面的面法线互相抵消）。
	FCSGpuMeshCPUData DoubleSided;
	CSClothSetup::BuildGridSnapshot(FVector2D(40.0, 30.0), FIntPoint(4, 3), FTransform::Identity, true, DoubleSided);
	TestEqual(TEXT("Double-sided grid has twice the vertices"), DoubleSided.Positions.Num(), 40);
	FCSClothSetupData DoubleData;
	if (!TestTrue(TEXT("Double-sided setup builds"), CSClothSetup::BuildFromSnapshot(DoubleSided, CSClothTest::HostAtOriginOptions({ PinColumn }), DoubleData))) return false;
	TestEqual(TEXT("Back side welds onto the front particles"), DoubleData.NumParticles, 20);
	TestEqual(TEXT("Back-side triangles are dropped as duplicates"), DoubleData.TriangleParticles.Num() / 3, 24);
	TestEqual(TEXT("Same constraints as the single-sided cloth"), DoubleData.Constraints.Num(), Data.Constraints.Num());
	bool bBackMapsToFront = true;
	for (int32 V = 0; V < 20; ++V) bBackMapsToFront &= DoubleData.CornerToParticle[V] == DoubleData.CornerToParticle[V + 20];
	TestTrue(TEXT("Each back vertex shares its front twin's particle"), bBackMapsToFront);

	// 不钉：没有 tether，全部粒子算作连不到钉点。
	FCSClothSetupData Free;
	if (!TestTrue(TEXT("Unpinned setup builds"), CSClothSetup::BuildFromSnapshot(Grid, CSClothTest::HostAtOriginOptions({}), Free))) return false;
	TestEqual(TEXT("No pins, no tethers"), Free.NumTether, 0);
	TestEqual(TEXT("No pins: every edge is a stretch constraint"), Free.NumStretch, 43);
	TestTrue(TEXT("Unanchored bounds cover the whole cloth"), Free.UnanchoredRestBounds.IsValid
		&& Free.UnanchoredRestBounds.GetSize().Equals(FVector3f(40.0f, 30.0f, 0.0f), 0.01f));

	// 逐角点快照被拒：布料的映射域是逐渲染顶点的。
	FCSGpuMeshCPUData PerCorner = Grid;
	PerCorner.AttrLayout = FCSGpuMeshCPUData::EAttrLayout::PerCorner;
	FCSClothSetupData Refused;
	AddExpectedError(TEXT("per-corner"), EAutomationExpectedErrorFlags::Contains, 1);
	TestFalse(TEXT("Per-corner snapshot is refused"), CSClothSetup::BuildFromSnapshot(PerCorner, CSClothTest::HostAtOriginOptions({}), Refused));
	return true;
}

// -----------------------------------------------------------------------------
// P0 验收：悬挂布
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothHangingTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSim.HangingCloth",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothHangingTest::RunTest(const FString& Parameters)
{
	// 1 m × 1 m、5 cm 一格的水平布，Z = 200，−X 边钉在一根「杆」上：松开后整块往下摆、挂成竖直的帘子。
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(20, 20), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
	const FBox PinEdge(FVector(-51.0, -51.0, 199.0), FVector(-49.0, 51.0, 201.0));

	CSClothTest::FRig Rig;
	if (!CSClothTest::MakeRig(*this, Grid, [&PinEdge](UCSClothSimComponent& Cloth) { CSClothTest::AddPinBoxes(Cloth, { PinEdge }); }, Rig, true)) return false;
	TestEqual(TEXT("Particles"), Rig.Cloth->GetParticleCount(), 21 * 21);
	TestEqual(TEXT("Pinned edge"), Rig.Cloth->GetSetupStats().NumPinned, 21);

	FCSClothSetupData Reference;
	if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, CSClothTest::HostAtOriginOptions({ PinEdge }), Reference))) return false;

	// 运行循环零阻塞：这是「每帧纯 GPU」那条结论唯一能自动化的证据。
	const int64 FlushesBefore = UCSMesh::GetBlockingFlushCount();
	CSClothTest::Step(Rig, 120);
	TestEqual(TEXT("Stepping 120 frames blocks the game thread zero times"), UCSMesh::GetBlockingFlushCount() - FlushesBefore, int64(0));

	UCSMesh::CountedBlockingFlush();
	TestEqual(TEXT("Every frame ran on the render thread"), Rig.Cloth->GetSimulatedFrameCount(), 120);
	TestFalse(TEXT("Not halted"), Rig.Cloth->IsHalted());

	TArray<FVector4f> Particles;
	if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	if (!TestEqual(TEXT("Particle count"), Particles.Num(), Reference.NumParticles)) return false;
	TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));

	double PinDrift = 0.0;
	double FreeEdgeZ = 0.0;
	int32 FreeEdgeCount = 0;
	for (int32 P = 0; P < Particles.Num(); ++P)
	{
		const FVector3f Rest(Reference.RestPositions[P]);
		if (Reference.PinGroups[P] != CS_CLOTH_FREE_PARTICLE)
		{
			PinDrift = FMath::Max(PinDrift, double(FVector3f::Dist(FVector3f(Particles[P]), Rest)));
		}
		else if (Rest.X > 49.0f)
		{
			FreeEdgeZ += Particles[P].Z;
			++FreeEdgeCount;
		}
	}
	TestTrue(FString::Printf(TEXT("Pinned particles stay put (max drift %.4f cm)"), PinDrift), PinDrift < 0.01);
	FreeEdgeZ /= FMath::Max(FreeEdgeCount, 1);
	TestTrue(FString::Printf(TEXT("The free edge fell (mean Z %.1f, started at 200)"), FreeEdgeZ), FreeEdgeZ < 150.0);

	double MeanError = 0.0, MaxError = 0.0;
	CSClothTest::StretchError(Reference, Particles, MeanError, MaxError);
	AddInfo(FString::Printf(TEXT("Stretch error after 120 frames: mean %.3f%%, max %.3f%%"), MeanError * 100.0, MaxError * 100.0));
	TestTrue(FString::Printf(TEXT("Edge length error < 5%% (max %.2f%%)"), MaxError * 100.0), MaxError < 0.05);

	// 写回：网格的 Position 流就是粒子位置（经 CornerToParticle），法线跟着形变转过来了。
	FCSGpuMeshCPUData Mesh;
	if (!TestTrue(TEXT("Mesh readback"), Rig.Mesh->ReadbackMeshSync(Mesh))) return false;
	double SkinError = 0.0;
	for (int32 V = 0; V < Mesh.Positions.Num(); ++V)
		SkinError = FMath::Max(SkinError, double(FVector3f::Dist(Mesh.Positions[V], FVector3f(Particles[Reference.CornerToParticle[V]]))));
	TestTrue(FString::Printf(TEXT("Mesh positions are the particle positions (max %.4f cm)"), SkinError), SkinError < 0.01);

	// CPU 按同一口径（引擎正面 cross(C−A, B−A)、角度加权）从回读位置重算法线，与 GPU 写回的比夹角。
	TArray<FVector3f> Expected;
	Expected.SetNumZeroed(Reference.NumParticles);
	for (int32 T = 0; T + 2 < Reference.TriangleParticles.Num(); T += 3)
	{
		const uint32 I[3] = { Reference.TriangleParticles[T], Reference.TriangleParticles[T + 1], Reference.TriangleParticles[T + 2] };
		const FVector3f A(Particles[I[0]]), B(Particles[I[1]]), C(Particles[I[2]]);
		const FVector3f Face = FVector3f::CrossProduct(C - A, B - A).GetSafeNormal();
		const FVector3f Corners[3] = { A, B, C };
		for (int32 K = 0; K < 3; ++K)
		{
			const FVector3f U = (Corners[(K + 1) % 3] - Corners[K]).GetSafeNormal();
			const FVector3f W = (Corners[(K + 2) % 3] - Corners[K]).GetSafeNormal();
			Expected[I[K]] += Face * FMath::Acos(FMath::Clamp(FVector3f::DotProduct(U, W), -1.0f, 1.0f));
		}
	}
	int32 BadNormals = 0;
	double WorstNormalDeg = 0.0;
	for (int32 V = 0; V < Mesh.Normals.Num(); ++V)
	{
		const FVector3f Want = Expected[Reference.CornerToParticle[V]].GetSafeNormal();
		const double Degrees = FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(double(FVector3f::DotProduct(Want, Mesh.Normals[V].GetSafeNormal())), -1.0, 1.0)));
		WorstNormalDeg = FMath::Max(WorstNormalDeg, Degrees);
		if (Degrees > 5.0) ++BadNormals;
	}
	TestEqual(FString::Printf(TEXT("Written-back normals follow the deformed surface (worst %.2f°)"), WorstNormalDeg), BadNormals, 0);

	// 包围盒：网格发布的包围盒（渲染组件的 CalcBounds 从这里来）装得下每个粒子。
	const FBox Published = Rig.Mesh->GetWorldBoundsApprox();
	int32 Outside = 0;
	for (const FVector4f& P : Particles) Outside += Published.IsInsideOrOn(FVector(P.X, P.Y, P.Z)) ? 0 : 1;
	TestEqual(TEXT("Published bounds contain every particle"), Outside, 0);
	TestTrue(TEXT("The render component draws with VSM invalidation on"),
		Rig.Render && Rig.Render->ShadowCacheInvalidationBehavior == EShadowCacheInvalidationBehavior::Always);

	// 冻结当前姿态：CopyToStaticMesh 读的就是被模拟的流。
	FCSMeshToStaticMeshOptions Bake;
	Bake.bTransient = true;
	Bake.bBakeToLocalSpace = false;
	UStaticMesh* Frozen = UCSMeshOps::CopyToStaticMesh(Rig.Mesh, Rig.World, nullptr, Bake);
	TestTrue(TEXT("The current pose freezes into a StaticMesh"), Frozen != nullptr && Frozen->GetBoundingBox().Min.Z < 160.0);
	return true;
}

// -----------------------------------------------------------------------------
// Jacobi 求解器：同一块悬挂布，上色 Gauss-Seidel 与 Jacobi 各解一遍
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothJacobiTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSim.JacobiSolver",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothJacobiTest::RunTest(const FString& Parameters)
{
	// HangingCloth 那块悬挂布（一边钉住、水平放开），三种配置各解 120 帧，每 10 帧回读一次。Jacobi 把每个粒子的修正取平均，
	// 布更软：这里不验精度，只验它稳（有限、不停摆、钉边不动、摆下来过、没被拉崩），三边的边长误差记进日志对比。
	// 布是一块铰接的板，整段都在来回摆（第 30 帧过最低点、第 60 帧摆到对面）：某一帧的高度取决于摆到哪儿，
	// Jacobi 耗散少、摆得更高，所以「摆下来过」看全程最低，不看第 120 帧。
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(20, 20), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
	const FBox PinEdge(FVector(-51.0, -51.0, 199.0), FVector(-49.0, 51.0, 201.0));
	FCSClothSetupData Reference;
	if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, CSClothTest::HostAtOriginOptions({ PinEdge }), Reference))) return false;

	struct FRun
	{
		const TCHAR* Name;
		ECSClothConstraintSolver Solver;
		int32 Iterations;
		double PeakMean = 0.0;
		double PeakMax = 0.0;
		double LowestFreeEdgeZ = TNumericLimits<double>::Max();
	};
	FRun Runs[] = {
		{ TEXT("Gauss-Seidel x1"), ECSClothConstraintSolver::ColoredGaussSeidel, 1 },
		{ TEXT("Jacobi x1"), ECSClothConstraintSolver::Jacobi, 1 },
		{ TEXT("Jacobi x4"), ECSClothConstraintSolver::Jacobi, 4 },
	};
	for (FRun& Run : Runs)
	{
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Grid, [&PinEdge, &Run](UCSClothSimComponent& Cloth)
		{
			CSClothTest::AddPinBoxes(Cloth, { PinEdge });
			Cloth.Solver = Run.Solver;
			Cloth.Iterations = Run.Iterations;
		}, Rig)) return false;

		const bool bJacobi = Run.Solver == ECSClothConstraintSolver::Jacobi;
		bool bAllFinite = true;
		double PinDrift = 0.0;
		for (int32 Sample = 0; Sample < 12; ++Sample)
		{
			CSClothTest::Step(Rig, 10);
			TArray<FVector4f> Particles;
			if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
			if (!TestEqual(TEXT("Particle count"), Particles.Num(), Reference.NumParticles)) return false;
			bAllFinite &= CSClothTest::AllFinite(Particles);
			double Mean = 0.0, Max = 0.0;
			CSClothTest::StretchError(Reference, Particles, Mean, Max);
			Run.PeakMean = FMath::Max(Run.PeakMean, Mean);
			Run.PeakMax = FMath::Max(Run.PeakMax, Max);
			double FreeEdgeZ = 0.0;
			int32 FreeEdgeCount = 0;
			for (int32 P = 0; P < Particles.Num(); ++P)
			{
				const FVector3f Rest(Reference.RestPositions[P]);
				if (Reference.PinGroups[P] != CS_CLOTH_FREE_PARTICLE)
				{
					PinDrift = FMath::Max(PinDrift, double(FVector3f::Dist(FVector3f(Particles[P]), Rest)));
				}
				else if (Rest.X > 49.0f)
				{
					FreeEdgeZ += Particles[P].Z;
					++FreeEdgeCount;
				}
			}
			Run.LowestFreeEdgeZ = FMath::Min(Run.LowestFreeEdgeZ, FreeEdgeZ / FMath::Max(FreeEdgeCount, 1));
		}
		if (!bJacobi) continue;

		TestTrue(FString::Printf(TEXT("%s: no NaN / Inf"), Run.Name), bAllFinite);
		TestFalse(FString::Printf(TEXT("%s: not halted"), Run.Name), Rig.Cloth->IsHalted());
		TestTrue(FString::Printf(TEXT("%s: pinned particles stay put (max drift %.4f cm)"), Run.Name, PinDrift), PinDrift < 0.01);
		TestTrue(FString::Printf(TEXT("%s: the free edge swung down (lowest mean Z %.1f, started at 200)"), Run.Name, Run.LowestFreeEdgeZ),
			Run.LowestFreeEdgeZ < 150.0);
		TestTrue(FString::Printf(TEXT("%s keeps the cloth together (peak max edge error %.1f%%)"), Run.Name, Run.PeakMax * 100.0),
			Run.PeakMax < 0.5);
	}
	FString Summary;
	for (const FRun& Run : Runs)
	{
		Summary += FString::Printf(TEXT("%s%s peak mean %.2f%% / peak max %.2f%%"), Summary.IsEmpty() ? TEXT("") : TEXT(", "),
			Run.Name, Run.PeakMean * 100.0, Run.PeakMax * 100.0);
	}
	AddInfo(TEXT("Stretch error over 120 frames (sampled every 10): ") + Summary);
	return true;
}

// -----------------------------------------------------------------------------
// 无外力时写回恒等：rest 姿态下旋转是单位阵，位置与切线基原样不动
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothRestIdentityTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSim.RestPoseIsIdentity",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothRestIdentityTest::RunTest(const FString& Parameters)
{
	// 斜着摆、双面：切线基有非平凡的方向，背面的法线与副切线符号都是反的 —— 恒等要对每一种都成立。
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(80.0, 60.0), FIntPoint(8, 6),
		FTransform(FRotator(25.0, 40.0, 10.0), FVector(300.0, -200.0, 150.0)), true, Grid);

	CSClothTest::FRig Rig;
	if (!CSClothTest::MakeRig(*this, Grid, [](UCSClothSimComponent& Cloth) { Cloth.Gravity = FVector::ZeroVector; }, Rig)) return false;

	FCSGpuMeshCPUData Before;
	if (!TestTrue(TEXT("Readback before"), Rig.Mesh->ReadbackMeshSync(Before))) return false;
	CSClothTest::Step(Rig, 10);
	FCSGpuMeshCPUData After;
	if (!TestTrue(TEXT("Readback after"), Rig.Mesh->ReadbackMeshSync(After))) return false;
	if (!TestEqual(TEXT("Vertex count"), After.Positions.Num(), Before.Positions.Num())) return false;

	double PositionDrift = 0.0, NormalDrift = 0.0, TangentDrift = 0.0;
	for (int32 V = 0; V < Before.Positions.Num(); ++V)
	{
		PositionDrift = FMath::Max(PositionDrift, double(FVector3f::Dist(Before.Positions[V], After.Positions[V])));
		NormalDrift = FMath::Max(NormalDrift, double(FVector3f::Dist(Before.Normals[V], After.Normals[V])));
		TangentDrift = FMath::Max(TangentDrift, double(FVector3f::Dist(Before.Tangents[V], After.Tangents[V])));
	}
	TestTrue(FString::Printf(TEXT("Positions unchanged (max %.5f cm)"), PositionDrift), PositionDrift < 1e-3);
	// 8 bit SNORM 一格是 1/127；重新单位化与正交化最多挪一格。
	TestTrue(FString::Printf(TEXT("Normals unchanged within quantisation (max %.4f)"), NormalDrift), NormalDrift < 2.0 / 127.0);
	TestTrue(FString::Printf(TEXT("Tangents unchanged within quantisation (max %.4f)"), TangentDrift), TangentDrift < 2.0 / 127.0);
	return true;
}

// -----------------------------------------------------------------------------
// 碰撞：没钉的布落到球上，任何粒子都不在球（+ 厚度）里
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothSphereCollisionTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSim.SphereCollision",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothSphereCollisionTest::RunTest(const FString& Parameters)
{
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(120.0, 120.0), FIntPoint(24, 24), FTransform(FVector(0.0, 0.0, 100.0)), false, Grid);

	const float Radius = 40.0f;
	const float Thickness = 1.0f;
	CSClothTest::FRig Rig;
	if (!CSClothTest::MakeRig(*this, Grid, [Radius, Thickness](UCSClothSimComponent& Cloth)
	{
		FCSClothCollider& Sphere = Cloth.Colliders.AddDefaulted_GetRef();
		Sphere.Type = ECSClothColliderType::Sphere;
		Sphere.Center = FVector::ZeroVector;
		Sphere.Radius = Radius;
		Cloth.CollisionThickness = Thickness;
	}, Rig)) return false;
	TestEqual(TEXT("Nothing pinned"), Rig.Cloth->GetSetupStats().NumPinned, 0);

	CSClothTest::Step(Rig, 180);

	TArray<FVector4f> Particles;
	if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));

	double Closest = TNumericLimits<double>::Max();
	double CenterZ = 0.0;
	double CenterDist = TNumericLimits<double>::Max();
	for (const FVector4f& P : Particles)
	{
		const FVector X(P.X, P.Y, P.Z);
		Closest = FMath::Min(Closest, X.Size());
		const double Planar = FVector2D(P.X, P.Y).Size();
		if (Planar < CenterDist) { CenterDist = Planar; CenterZ = P.Z; }
	}
	TestTrue(FString::Printf(TEXT("No particle inside the sphere + thickness (closest %.3f cm, limit %.1f)"), Closest, Radius + Thickness),
		Closest >= double(Radius + Thickness) - 0.05);
	TestTrue(FString::Printf(TEXT("The cloth rests on top of the sphere (centre Z %.2f)"), CenterZ),
		FMath::Abs(CenterZ - double(Radius + Thickness)) < 2.0);
	return true;
}

// -----------------------------------------------------------------------------
// P1 风：竖直挂着的帘子，沿法线吹 +X，自由部分往 +X 鼓
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothWindTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSim.Wind",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothWindTest::RunTest(const FString& Parameters)
{
	// 绕 Y 俯仰 90°：网格局部 +X → 世界 +Z，法线 +Z → 世界 −X。帘子在 X = 0 的 YZ 平面里，顶边 Z = 250 钉住。
	FCSGpuMeshCPUData Curtain;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(20, 20), FTransform(FRotator(90.0, 0.0, 0.0), FVector(0.0, 0.0, 200.0)), false, Curtain);
	const FBox TopEdge(FVector(-1.0, -51.0, 249.0), FVector(1.0, 51.0, 251.0));

	auto MeanFreeX = [this, &Curtain, &TopEdge](const FVector& Wind, double& OutMeanX) -> bool
	{
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Curtain, [&TopEdge, &Wind](UCSClothSimComponent& Cloth)
		{
			CSClothTest::AddPinBoxes(Cloth, { TopEdge });
			Cloth.WindVelocity = Wind;
		}, Rig)) return false;
		if (!TestEqual(TEXT("Top edge pinned"), Rig.Cloth->GetSetupStats().NumPinned, 21)) return false;
		CSClothTest::Step(Rig, 90);

		TArray<FVector4f> Particles;
		if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		OutMeanX = 0.0;
		int32 Free = 0;
		for (const FVector4f& P : Particles)
		{
			if (P.W <= 0.0f) continue;
			OutMeanX += P.X;
			++Free;
		}
		OutMeanX /= FMath::Max(Free, 1);
		return TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
	};

	double StillX = 0.0, WindyX = 0.0;
	if (!MeanFreeX(FVector::ZeroVector, StillX)) return false;
	if (!MeanFreeX(FVector(500.0, 0.0, 0.0), WindyX)) return false;
	TestTrue(FString::Printf(TEXT("Without wind the curtain hangs in its plane (mean X %.2f)"), StillX), FMath::Abs(StillX) < 1.0);
	TestTrue(FString::Printf(TEXT("Wind along +X billows the curtain toward +X (mean X %.2f)"), WindyX), WindyX > 10.0);
	return true;
}

// -----------------------------------------------------------------------------
// P1 顶点色钉点：R 通道 = 1 的那条边钉住
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothVertexColorPinTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSim.VertexColorPins",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothVertexColorPinTest::RunTest(const FString& Parameters)
{
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(10, 10), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
	int32 Painted = 0;
	for (int32 V = 0; V < Grid.Positions.Num(); ++V)
	{
		const bool bEdge = Grid.Positions[V].X < -49.0f;
		Grid.Colors[V] = FVector4f(bEdge ? 1.0f : 0.0f, 0.0f, 0.0f, 1.0f);
		Painted += bEdge ? 1 : 0;
	}

	CSClothTest::FRig Rig;
	if (!CSClothTest::MakeRig(*this, Grid, [](UCSClothSimComponent& Cloth) { Cloth.PinColorChannel = ECSClothPinColorChannel::Red; }, Rig)) return false;
	TestEqual(TEXT("Exactly the painted edge is pinned"), Rig.Cloth->GetSetupStats().NumPinned, Painted);

	CSClothTest::Step(Rig, 60);
	TArray<FVector4f> Particles;
	if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	double PinnedDrift = 0.0, FreeZ = 0.0;
	int32 Free = 0;
	for (const FVector4f& P : Particles)
	{
		if (P.W <= 0.0f)
		{
			PinnedDrift = FMath::Max(PinnedDrift, FMath::Max(FMath::Abs(double(P.Z) - 200.0), FMath::Abs(double(P.X) + 50.0)));
			continue;
		}
		FreeZ += P.Z;
		++Free;
	}
	FreeZ /= FMath::Max(Free, 1);
	TestTrue(FString::Printf(TEXT("Painted particles stay on the rail (drift %.4f)"), PinnedDrift), PinnedDrift < 0.01);
	TestTrue(FString::Printf(TEXT("The unpainted part fell (mean Z %.1f, started at 200)"), FreeZ), FreeZ < 185.0);
	return true;
}

// -----------------------------------------------------------------------------
// 失配停摆：setup 之后别的算子改了网格，布料停下，重新 setup 才恢复
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothHaltOnForeignEditTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSim.HaltsOnForeignEdit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothHaltOnForeignEditTest::RunTest(const FString& Parameters)
{
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(10, 10), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);

	CSClothTest::FRig Rig;
	if (!CSClothTest::MakeRig(*this, Grid, [](UCSClothSimComponent&) {}, Rig)) return false;
	TestTrue(TEXT("Steps while the mesh is untouched"), Rig.Cloth->StepSimulation(CSClothTest::FrameDt));

	UCSMeshOps::SetVertexColors(Rig.Mesh, FLinearColor::Red);
	AddExpectedError(TEXT("edited since setup"), EAutomationExpectedErrorFlags::Contains, 1);
	TestFalse(TEXT("Refuses to step after a foreign edit"), Rig.Cloth->StepSimulation(CSClothTest::FrameDt));
	TestTrue(TEXT("Reports itself halted"), Rig.Cloth->IsHalted());

	TestTrue(TEXT("Setup again"), Rig.Cloth->SetupFromMeshSync());
	TestFalse(TEXT("Setup clears the halt"), Rig.Cloth->IsHalted());
	TestTrue(TEXT("Steps again"), Rig.Cloth->StepSimulation(CSClothTest::FrameDt));
	return true;
}

// -----------------------------------------------------------------------------
// 钉点跟着宿主走；一帧挪太远按瞬移整块搬过去；重置回到挂在宿主现位置上的 rest 姿态
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothFollowHostTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSim.PinsFollowHost",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothFollowHostTest::RunTest(const FString& Parameters)
{
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(10, 10), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
	const FBox PinEdge(FVector(-51.0, -51.0, 199.0), FVector(-49.0, 51.0, 201.0));

	CSClothTest::FRig Rig;
	if (!CSClothTest::MakeRig(*this, Grid, [&PinEdge](UCSClothSimComponent& Cloth) { CSClothTest::AddPinBoxes(Cloth, { PinEdge }); }, Rig)) return false;

	FCSClothSetupData Reference;
	if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, CSClothTest::HostAtOriginOptions({ PinEdge }), Reference))) return false;

	// 平滑拖动：30 帧挪 +100 cm X（每帧 3.3 cm，远低于瞬移阈值），再停 10 帧。
	for (int32 Frame = 1; Frame <= 30; ++Frame)
	{
		Rig.Host->SetActorLocation(FVector(100.0 * Frame / 30.0, 0.0, 0.0));
		Rig.Cloth->StepSimulation(CSClothTest::FrameDt);
	}
	CSClothTest::Step(Rig, 10);

	TArray<FVector4f> Particles;
	if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	double PinError = 0.0;
	for (int32 P = 0; P < Particles.Num(); ++P)
	{
		if (Reference.PinGroups[P] == CS_CLOTH_FREE_PARTICLE) continue;
		const FVector3f Want = FVector3f(Reference.RestPositions[P]) + FVector3f(100.0f, 0.0f, 0.0f);
		PinError = FMath::Max(PinError, double(FVector3f::Dist(FVector3f(Particles[P]), Want)));
	}
	TestTrue(FString::Printf(TEXT("Pinned particles followed the host exactly (error %.4f cm)"), PinError), PinError < 0.01);

	// 瞬移：一帧跳 +2000 cm（> TeleportDistance 500），整块布跟着刚体搬过去，而不是被钉边拽着甩过去。
	TArray<FVector4f> BeforeJump = Particles;
	Rig.Host->SetActorLocation(FVector(2100.0, 0.0, 0.0));
	Rig.Cloth->StepSimulation(CSClothTest::FrameDt);
	if (!TestTrue(TEXT("Particle readback after the jump"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	double WorstShift = 0.0;
	for (int32 P = 0; P < Particles.Num(); ++P)
	{
		const double Shift = FVector3f::Dist(FVector3f(Particles[P]), FVector3f(BeforeJump[P]) + FVector3f(2000.0f, 0.0f, 0.0f));
		WorstShift = FMath::Max(WorstShift, Shift);
	}
	// 跳完那一帧布照常受重力、继续摆，所以只要求「整块到了新位置附近」：任何粒子离刚体平移的目标不超过一帧的运动量。
	TestTrue(FString::Printf(TEXT("A teleport carries the whole cloth (worst offset %.2f cm)"), WorstShift), WorstShift < 10.0);

	// 重置：rest 形状挂在宿主现在的位置上，网格当场写回。
	TestTrue(TEXT("Reset"), Rig.Cloth->ResetToRestPose());
	FCSGpuMeshCPUData Mesh;
	if (!TestTrue(TEXT("Mesh readback after reset"), Rig.Mesh->ReadbackMeshSync(Mesh))) return false;
	double ResetError = 0.0;
	for (int32 V = 0; V < Mesh.Positions.Num(); ++V)
		ResetError = FMath::Max(ResetError, double(FVector3f::Dist(Mesh.Positions[V], Grid.Positions[V] + FVector3f(2100.0f, 0.0f, 0.0f))));
	TestTrue(FString::Printf(TEXT("Reset writes the rest pose at the host's current location (error %.4f cm)"), ResetError), ResetError < 0.01);
	return true;
}

// -----------------------------------------------------------------------------
// 规模：~33k 粒子挂 120 帧，数值稳定（计划的「编辑器目视 30k 粒子稳定」的无头半边）
//
// 判据是「稳」而不是「拉得住」：1.1 cm 的格距、181 个粒子长的竖链，默认 8 个 substep 本来就拉不到 P0 那条
// < 5% 的最大边长误差（那条由 HangingCloth 的 5 cm 布验收）。2026-10-26 的扫描：substep 8 / 16 / 32 →
// 平均误差 4.4% / 3.1% / 1.1%（tether 1.1），最坏的边在自由侧边上甩动的那一段。这里守住的是不炸、不停摆、
// 平均误差在 tether 松弛量量级、没有被扯成两倍长的边。
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothScaleTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSim.LargeClothStable",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothScaleTest::RunTest(const FString& Parameters)
{
	// 2 m × 2 m、180² 格（1.1 cm 一格）= 32761 个粒子，双面。
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(200.0, 200.0), FIntPoint(180, 180), FTransform(FVector(0.0, 0.0, 300.0)), true, Grid);
	const FBox PinEdge(FVector(-100.5, -101.0, 299.0), FVector(-99.5, 101.0, 301.0));

	CSClothTest::FRig Rig;
	if (!CSClothTest::MakeRig(*this, Grid, [&PinEdge](UCSClothSimComponent& Cloth) { CSClothTest::AddPinBoxes(Cloth, { PinEdge }); }, Rig, true)) return false;
	TestEqual(TEXT("~33k particles"), Rig.Cloth->GetParticleCount(), 181 * 181);

	// 计时到粒子回读完成：回读等 GPU 空闲，所以这是「CPU 录制 + GPU 执行」的上界，不是纯 GPU 时间。
	const double Start = FPlatformTime::Seconds();
	CSClothTest::Step(Rig, 120);
	TArray<FVector4f> Particles;
	if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double Elapsed = FPlatformTime::Seconds() - Start;
	AddInfo(FString::Printf(TEXT("%d particles, %d constraints: 120 frames done in %.1f ms wall to GPU idle (%.2f ms/frame upper bound)"),
		Rig.Cloth->GetParticleCount(), Rig.Cloth->GetConstraintCount(), Elapsed * 1000.0, Elapsed * 1000.0 / 120.0));

	TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
	TestFalse(TEXT("Not halted"), Rig.Cloth->IsHalted());

	FCSClothSetupData Reference;
	if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, CSClothTest::HostAtOriginOptions({ PinEdge }), Reference))) return false;
	double MeanError = 0.0, MaxError = 0.0;
	CSClothTest::StretchError(Reference, Particles, MeanError, MaxError);
	AddInfo(FString::Printf(TEXT("Stretch error: mean %.3f%%, max %.3f%%"), MeanError * 100.0, MaxError * 100.0));
	TestTrue(FString::Printf(TEXT("Mean stretch error within the tether slack's order (%.2f%%)"), MeanError * 100.0), MeanError < 0.05);
	TestTrue(FString::Printf(TEXT("No edge torn to double length (max %.2f%%)"), MaxError * 100.0), MaxError < 0.5);
	return true;
}

// -----------------------------------------------------------------------------
// ACSClothActor：放进关卡就有布（首次 tick 上传 + setup），网格布预设钉边生效
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothActorTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSim.ClothActor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothActorTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("Editor test world"), World)) return false;

	ACSClothActor* Actor = World->SpawnActor<ACSClothActor>(FVector(0.0, 0.0, 200.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("Cloth actor"), Actor)) return false;
	Actor->GridResolution = FIntPoint(16, 16);
	Actor->GridPin = ECSClothGridPin::CornersMinX;
	Actor->ClothComponent->bSimulate = false;
	Actor->RebuildCloth();

	if (!TestNotNull(TEXT("The actor built its mesh"), Actor->GetClothMesh())) return false;
	TestEqual(TEXT("Render component draws the cloth mesh"), Actor->RenderComponent->GetGpuMesh(), Actor->GetClothMesh());
	TestTrue(TEXT("Simulation ready"), Actor->ClothComponent->IsSimulationReady());
	TestEqual(TEXT("17² particles (the back side welds onto the front)"), Actor->ClothComponent->GetParticleCount(), 17 * 17);
	TestEqual(TEXT("Two corners pinned"), Actor->ClothComponent->GetSetupStats().NumPinned, 2);

	for (int32 Frame = 0; Frame < 30; ++Frame) Actor->ClothComponent->StepSimulation(CSClothTest::FrameDt);
	TArray<FVector4f> Particles;
	if (!TestTrue(TEXT("Particle readback"), Actor->ClothComponent->ReadbackParticlesSync(Particles))) return false;
	double LowestZ = TNumericLimits<double>::Max();
	for (const FVector4f& P : Particles) LowestZ = FMath::Min(LowestZ, double(P.Z));
	TestTrue(TEXT("Hanging from two corners, the cloth sags"), LowestZ < 190.0);
	TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
	return true;
}

// -----------------------------------------------------------------------------
// 出图：挂在杆上的帘子 + 盖在球上的桌布，真渲染一帧（受光一张、世界法线一张），存到 Saved/ClothSimShots/。
//
// 断言只管「渲染路径真的画出了布」——同一机位、布在与不在各拍一张，逐像素比；形状、褶皱与法线对不对
// 靠人看图。这是计划 P0「编辑器目视」在无头环境里的替身，不替代在编辑器里拖着看。
// -----------------------------------------------------------------------------

namespace CSClothTest
{
constexpr int32 ShotWidth = 1280;
constexpr int32 ShotHeight = 720;

/** 摆一个引擎基本体，让它的**包围盒中心**落在 Center（不赌各个基本体的轴心在哪）。 */
AStaticMeshActor* SpawnProp(UWorld* World, const TCHAR* MeshPath, const FRotator& Rotation, const FVector& Center, const FVector& Scale)
{
	UStaticMesh* Mesh = LoadObject<UStaticMesh>(nullptr, MeshPath);
	if (!Mesh) return nullptr;
	const FVector PivotOffset = Rotation.RotateVector(Mesh->GetBoundingBox().GetCenter() * Scale);
	AStaticMeshActor* Prop = World->SpawnActor<AStaticMeshActor>(Center - PivotOffset, Rotation);
	Prop->SetActorScale3D(Scale);
	Prop->GetStaticMeshComponent()->SetMobility(EComponentMobility::Movable);
	Prop->GetStaticMeshComponent()->SetStaticMesh(Mesh);
	return Prop;
}

/** 拍一张，读回 8 bit 颜色。法线图（SCS_Normal）按 n·0.5 + 0.5 映射。 */
TArray<FColor> Capture(UWorld* World, const FVector& Eye, const FVector& Target, ESceneCaptureSource Source)
{
	const bool bNormals = Source == ESceneCaptureSource::SCS_Normal;
	UTextureRenderTarget2D* RenderTarget = NewObject<UTextureRenderTarget2D>(GetTransientPackage());
	RenderTarget->RenderTargetFormat = bNormals ? RTF_RGBA16f : RTF_RGBA8;
	RenderTarget->ClearColor = FLinearColor::Black;
	RenderTarget->InitAutoFormat(ShotWidth, ShotHeight);
	RenderTarget->UpdateResourceImmediate(true);

	FActorSpawnParameters SpawnParameters;
	SpawnParameters.ObjectFlags = RF_Transient;
	ASceneCapture2D* Camera = World->SpawnActor<ASceneCapture2D>(Eye, (Target - Eye).Rotation(), SpawnParameters);
	USceneCaptureComponent2D* Component = Camera->GetCaptureComponent2D();
	Component->TextureTarget = RenderTarget;
	Component->CaptureSource = Source;
	Component->FOVAngle = 55.0f;
	Component->bCaptureEveryFrame = false;
	Component->bCaptureOnMovement = false;
	// 离屏捕获没有 ViewState，自动曝光不收敛：钉成手动曝光，画面亮度只由灯决定。
	Component->PostProcessSettings.bOverride_AutoExposureMethod = true;
	Component->PostProcessSettings.AutoExposureMethod = EAutoExposureMethod::AEM_Manual;
	Component->PostProcessSettings.bOverride_AutoExposureApplyPhysicalCameraExposure = true;
	Component->PostProcessSettings.AutoExposureApplyPhysicalCameraExposure = false;
	Component->PostProcessSettings.bOverride_AutoExposureBias = true;
	Component->PostProcessSettings.AutoExposureBias = 5.5f;

	World->SendAllEndOfFrameUpdates();
	Component->CaptureScene();
	Component->CaptureScene();
	FlushRenderingCommands();

	TArray<FColor> Pixels;
	FTextureRenderTargetResource* Resource = RenderTarget->GameThread_GetRenderTargetResource();
	if (bNormals)
	{
		TArray<FLinearColor> Linear;
		Resource->ReadLinearColorPixels(Linear);
		Pixels.Reserve(Linear.Num());
		for (const FLinearColor& N : Linear)
		{
			Pixels.Add(FLinearColor(N.R * 0.5f + 0.5f, N.G * 0.5f + 0.5f, N.B * 0.5f + 0.5f, 1.0f).ToFColor(false));
		}
	}
	else
	{
		Resource->ReadPixels(Pixels);
		for (FColor& Pixel : Pixels) Pixel.A = 255;
	}
	Camera->Destroy();
	return Pixels;
}

bool SaveShot(const TArray<FColor>& Pixels, const FString& Name)
{
	if (Pixels.Num() != ShotWidth * ShotHeight) return false;
	const FString Path = FPaths::ProjectSavedDir() / TEXT("ClothSimShots") / Name;
	return FImageUtils::SaveImageByExtension(*Path, FImageView(Pixels.GetData(), ShotWidth, ShotHeight));
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothVisualCaptureTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSim.VisualCapture",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothVisualCaptureTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("Editor test world"), World)) return false;

	ADirectionalLight* Sun = World->SpawnActor<ADirectionalLight>(FVector(0.0, 0.0, 600.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("Sun"), Sun)) return false;
	Sun->GetLightComponent()->SetMobility(EComponentMobility::Movable);
	Sun->GetLightComponent()->SetIntensity(10.0f);
	// 生成之后再定朝向：ADirectionalLight 模板的根组件自带 −90° 俯仰，SpawnActor 会把它与生成旋转相乘，
	// 直接在 SpawnActor 里给的角度最后几乎是正下方（实测前向 (−0.06, −0.04, −1)），竖着的帘子一点光都接不到。
	Sun->SetActorRotation(FRotator(-35.0, 200.0, 0.0));

	CSClothTest::SpawnProp(World, TEXT("/Engine/BasicShapes/Plane.Plane"), FRotator::ZeroRotator, FVector::ZeroVector, FVector(12.0));
	// 球 r = 50（BasicShapes 的球直径 100 cm），碰撞体同心同半径，布面浮 1 cm（CollisionThickness）。
	const FVector SphereCenter(0.0, 110.0, 50.0);
	CSClothTest::SpawnProp(World, TEXT("/Engine/BasicShapes/Sphere.Sphere"), FRotator::ZeroRotator, SphereCenter, FVector(1.0));
	// 帘杆：沿 Y 的细圆柱，正好在帘子钉住的那条边上。
	CSClothTest::SpawnProp(World, TEXT("/Engine/BasicShapes/Cylinder.Cylinder"), FRotator(0.0, 0.0, 90.0),
		FVector(-75.0, -100.0, 260.0), FVector(0.05, 0.05, 1.7));

	// 帘子：150 cm 见方、48² 格，−X 边钉在杆上，松开后整块摆下来挂成竖帘。
	ACSClothActor* Curtain = World->SpawnActor<ACSClothActor>(FVector(0.0, -100.0, 260.0), FRotator::ZeroRotator);
	Curtain->GridSize = FVector2D(150.0, 150.0);
	Curtain->GridResolution = FIntPoint(48, 48);
	Curtain->GridPin = ECSClothGridPin::EdgeMinX;
	Curtain->ClothComponent->bSimulate = false;
	Curtain->ClothComponent->Damping = 1.0f;   // 让它在拍照前停下来
	Curtain->RebuildCloth();

	// 桌布：160 cm 见方、不钉，落到球上、四角垂到地面。
	ACSClothActor* Tablecloth = World->SpawnActor<ACSClothActor>(FVector(0.0, 110.0, 130.0), FRotator::ZeroRotator);
	Tablecloth->GridSize = FVector2D(160.0, 160.0);
	Tablecloth->GridResolution = FIntPoint(48, 48);
	Tablecloth->GridPin = ECSClothGridPin::None;
	Tablecloth->ClothComponent->bSimulate = false;
	Tablecloth->ClothComponent->Damping = 1.0f;
	FCSClothCollider& Sphere = Tablecloth->ClothComponent->Colliders.AddDefaulted_GetRef();
	Sphere.Type = ECSClothColliderType::Sphere;
	Sphere.Center = SphereCenter;
	Sphere.Radius = 50.0f;
	FCSClothCollider& Ground = Tablecloth->ClothComponent->Colliders.AddDefaulted_GetRef();
	Ground.Type = ECSClothColliderType::Plane;
	Ground.Center = FVector::ZeroVector;
	Ground.Axis = FVector::UpVector;
	Tablecloth->RebuildCloth();

	if (!TestTrue(TEXT("Both cloths are simulating"), Curtain->ClothComponent->IsSimulationReady() && Tablecloth->ClothComponent->IsSimulationReady())) return false;
	for (int32 Frame = 0; Frame < 360; ++Frame)
	{
		Curtain->ClothComponent->StepSimulation(CSClothTest::FrameDt);
		Tablecloth->ClothComponent->StepSimulation(CSClothTest::FrameDt);
	}
	TestFalse(TEXT("Neither cloth halted"), Curtain->ClothComponent->IsHalted() || Tablecloth->ClothComponent->IsHalted());

	const FVector Eye(430.0, -20.0, 230.0);
	const FVector Target(-20.0, 0.0, 110.0);
	const TArray<FColor> Lit = CSClothTest::Capture(World, Eye, Target, ESceneCaptureSource::SCS_FinalColorLDR);
	const TArray<FColor> Normals = CSClothTest::Capture(World, Eye, Target, ESceneCaptureSource::SCS_Normal);
	TestTrue(TEXT("Lit shot saved"), CSClothTest::SaveShot(Lit, TEXT("cloth_lit.png")));
	TestTrue(TEXT("Normal shot saved"), CSClothTest::SaveShot(Normals, TEXT("cloth_normals.png")));

	// 布藏起来再拍一张：差异像素就是布画出来的那部分。
	Curtain->RenderComponent->SetVisibility(false);
	Tablecloth->RenderComponent->SetVisibility(false);
	const TArray<FColor> Without = CSClothTest::Capture(World, Eye, Target, ESceneCaptureSource::SCS_FinalColorLDR);
	int32 Changed = 0;
	for (int32 Index = 0; Index < FMath::Min(Lit.Num(), Without.Num()); ++Index)
	{
		const FColor A = Lit[Index], B = Without[Index];
		Changed += (FMath::Abs(int32(A.R) - B.R) + FMath::Abs(int32(A.G) - B.G) + FMath::Abs(int32(A.B) - B.B)) > 24 ? 1 : 0;
	}
	const double Coverage = double(Changed) / double(CSClothTest::ShotWidth * CSClothTest::ShotHeight);
	AddInfo(FString::Printf(TEXT("Cloth covers %.1f%% of the shot; images in %s"), Coverage * 100.0, *(FPaths::ProjectSavedDir() / TEXT("ClothSimShots"))));
	TestTrue(FString::Printf(TEXT("The cloth is drawn (%.1f%% of the pixels change without it)"), Coverage * 100.0), Coverage > 0.05);
	return true;
}

// -----------------------------------------------------------------------------
// 带状分块 + 锚点：Houdini AnimationFallSplit 的移植（CSClothBandSplit.h）
// -----------------------------------------------------------------------------

namespace CSClothTest
{
/** 竖着的一张网格：XZ 平面、Z 从 0 到 Size、法线 +Y（滚转 90°：局部 Y → 世界 −Z，局部 +Z → 世界 +Y）。 */
FCSGpuMeshCPUData VerticalGrid(int32 Quads, double Size)
{
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(Size, Size), FIntPoint(Quads, Quads),
		FTransform(FRotator(0.0, 0.0, 90.0), FVector(0.0, 0.0, Size * 0.5)), false, Grid);
	return Grid;
}

/** 平滑过的点的锚点落在原网格的三角内：按绑定把原网格的位置插回来。 */
FVector3f AnchorOf(const FCSClothVertexBinding& Binding, int32 Vertex, const TArray<FVector3f>& SourcePositions)
{
	FVector3f Sum = FVector3f::ZeroVector;
	float WeightSum = 0.0f;
	for (int32 K = 0; K < 3; ++K)
	{
		const int32 Source = Binding.AnchorSources[Vertex][K];
		if (!SourcePositions.IsValidIndex(Source)) continue;
		Sum += SourcePositions[Source] * Binding.AnchorWeights[Vertex][K];
		WeightSum += Binding.AnchorWeights[Vertex][K];
	}
	return WeightSum > 0.0f ? Sum / WeightSum : FVector3f(TNumericLimits<float>::Max());
}

/** 锚点曲线换成常数（测试要的是绳本身，不是 Houdini 的默认时间线）。 */
void SetConstantCurve(FRuntimeFloatCurve& Curve, float Value)
{
	Curve.GetRichCurve()->Reset();
	Curve.GetRichCurve()->AddKey(0.0f, Value);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothBandSplitTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.BandSplit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSClothBandSplitTest::RunTest(const FString& Parameters)
{
	// 100 cm 见方、2 cm 一格的竖网格，从顶边中点切起：到底角的测地距离 ≈ √(50² + 100²) ≈ 112 cm，4.5 cm 一条 ⇒ 约 25 条。
	const double Size = 100.0;
	const FCSGpuMeshCPUData Grid = CSClothTest::VerticalGrid(50, Size);
	const FVector Seed(0.0, 0.0, Size);
	FCSClothBandSplitSettings Settings;
	FCSClothBandSplitResult Result;
	if (!TestTrue(TEXT("Split"), CSClothBandSplit::Split(Grid, Settings, { Seed }, Result))) return false;
	const FCSGpuMeshCPUData& Mesh = Result.Mesh;
	const FCSClothVertexBinding& Binding = Result.Binding;
	const int32 NumOut = Mesh.Positions.Num();

	TestTrue(FString::Printf(TEXT("About 25 bands (%d)"), Result.NumBands), Result.NumBands >= 22 && Result.NumBands <= 30);
	TestTrue(FString::Printf(TEXT("At least one piece per band (%d pieces)"), Result.NumPieces), Result.NumPieces >= Result.NumBands);
	TestEqual(TEXT("Double-sided: twice the triangles"), Mesh.Indices.Num(), Grid.Indices.Num() * 2);
	TestTrue(TEXT("Binding arrays are per output vertex"), Binding.WeldKeys.Num() == NumOut && Binding.AnchorSources.Num() == NumOut
		&& Binding.AnchorWeights.Num() == NumOut && Binding.AnchorParams.Num() == NumOut && Binding.SwirlDirs.Num() == NumOut
		&& Binding.StripCoords.Num() == NumOut);
	if (Binding.WeldKeys.Num() != NumOut || Binding.AnchorParams.Num() != NumOut || Binding.StripCoords.Num() != NumOut) return false;

	// 条带坐标打包成 ±(1 + S)，S ∈ [0, 1]；同一块里两个号都不缺（一端 S ≈ 0、另一端 ≈ 1），且整块同号。
	int32 BadStrip = 0;
	TMap<int32, FVector2f> PieceRange;   // 每块 (最小 S, 最大 S)
	TMap<int32, float> PieceSign;
	for (int32 V = 0; V < NumOut; ++V)
	{
		const float W = Binding.StripCoords[V];
		const float S = FMath::Abs(W) - 1.0f;
		if (S < -1e-4f || S > 1.0f + 1e-4f) ++BadStrip;
		FVector2f& Range = PieceRange.FindOrAdd(Result.PieceIds[V], FVector2f(2.0f, -1.0f));
		Range = FVector2f(FMath::Min(Range.X, S), FMath::Max(Range.Y, S));
		const float* Sign = PieceSign.Find(Result.PieceIds[V]);
		if (Sign && *Sign != FMath::Sign(W)) ++BadStrip;
		if (!Sign) PieceSign.Add(Result.PieceIds[V], FMath::Sign(W));
	}
	int32 FullPieces = 0;
	for (const TPair<int32, FVector2f>& Range : PieceRange) FullPieces += (Range.Value.X < 0.1f && Range.Value.Y > 0.9f) ? 1 : 0;
	TestEqual(TEXT("Strip coordinates are +-(1 + S) with one sign per piece"), BadStrip, 0);
	TestTrue(FString::Printf(TEXT("Most pieces run from S ~ 0 to S ~ 1 (%d of %d)"), FullPieces, PieceRange.Num()),
		FullPieces * 2 > PieceRange.Num());

	int32 MixedTriangles = 0;
	for (int32 I = 0; I + 2 < Mesh.Indices.Num(); I += 3)
	{
		const uint32 Key = Binding.WeldKeys[Mesh.Indices[I]];
		if (Binding.WeldKeys[Mesh.Indices[I + 1]] != Key || Binding.WeldKeys[Mesh.Indices[I + 2]] != Key) ++MixedTriangles;
	}
	TestEqual(TEXT("Every triangle lies in a single band"), MixedTriangles, 0);

	// 切口两侧位置相同：不看键焊回原网格的格点数；看键时两侧分开。
	TArray<uint32> Map;
	TArray<int32> Sources;
	CSClothSetup::WeldPositions(Mesh.Positions, 0.01f, nullptr, Map, Sources);
	const int32 Unkeyed = Sources.Num();
	CSClothSetup::WeldPositions(Mesh.Positions, 0.01f, &Binding.WeldKeys, Map, Sources);
	const int32 Keyed = Sources.Num();
	TestEqual(TEXT("Without keys the cut seams weld back into the source grid"), Unkeyed, 51 * 51);
	TestTrue(FString::Printf(TEXT("With keys the seams stay open (%d > %d)"), Keyed, Unkeyed), Keyed > Unkeyed);

	// 带号跟着测地距离走（带号的零点可能差一条：起点的噪声能把它推到 −1）。
	double WorstBand = 0.0;
	for (int32 V = 0; V < NumOut; ++V)
	{
		WorstBand = FMath::Max(WorstBand, FMath::Abs(double(Binding.WeldKeys[V]) * Settings.BandWidth - double(Result.Distance[V])));
	}
	TestTrue(FString::Printf(TEXT("Band index follows the geodesic distance (worst %.2f cm)"), WorstBand),
		WorstBand < 2.0 * Settings.BandWidth + Settings.BoundaryNoise);

	// 旋流：单位向量、在面内（法线 ±Y），并且沿着以起点为圆心的等距线（与半径方向垂直）。
	int32 BadSwirl = 0;
	double Radial = 0.0;
	int32 RadialCount = 0;
	float MinHigh = 1.0f;
	float MaxHigh = 0.0f;
	for (int32 V = 0; V < NumOut / 2; ++V)
	{
		MinHigh = FMath::Min(MinHigh, Binding.AnchorParams[V].X);
		MaxHigh = FMath::Max(MaxHigh, Binding.AnchorParams[V].X);
		const FVector3f Swirl = Binding.SwirlDirs[V];
		if (Swirl.IsNearlyZero()) continue;
		if (FMath::Abs(Swirl.Size() - 1.0f) > 1e-3f || FMath::Abs(Swirl.Y) > 0.05f) ++BadSwirl;
		const FVector3f Offset = Mesh.Positions[V] - FVector3f(Seed);
		if (Offset.Size() < 20.0f) continue;
		Radial += FMath::Abs(Swirl | Offset.GetSafeNormal());
		++RadialCount;
	}
	TestEqual(TEXT("Swirl directions are unit and tangent to the sheet"), BadSwirl, 0);
	TestTrue(FString::Printf(TEXT("Swirl runs along the bands (mean |swirl . radial| = %.3f)"), RadialCount ? Radial / RadialCount : 1.0),
		RadialCount > 0 && Radial / RadialCount < 0.2);
	TestTrue(FString::Printf(TEXT("High spans the sheet (%.3f .. %.3f)"), MinHigh, MaxHigh), MinHigh < 0.02f && MaxHigh > 0.98f);

	// 锚点：在平面上，平滑挪过的点也落在原平面里 —— 按绑定插回来的锚点与输出位置重合。
	double WorstAnchor = 0.0;
	for (int32 V = 0; V < NumOut; ++V)
	{
		WorstAnchor = FMath::Max(WorstAnchor, double(FVector3f::Dist(CSClothTest::AnchorOf(Binding, V, Grid.Positions), Mesh.Positions[V])));
	}
	TestTrue(FString::Printf(TEXT("Some cut vertices were smoothed (%d)"), Result.NumSmoothedVertices), Result.NumSmoothedVertices > 0);
	TestTrue(FString::Printf(TEXT("Anchors reproduce every output position on a plane (worst %.5f cm)"), WorstAnchor), WorstAnchor < 1e-3);

	// 不平滑：一个点都不挪。
	Settings.BoundarySmoothIterations = 0;
	FCSClothBandSplitResult Raw;
	if (!TestTrue(TEXT("Split without smoothing"), CSClothBandSplit::Split(Grid, Settings, { Seed }, Raw))) return false;
	TestEqual(TEXT("Without smoothing no vertex moves"), Raw.NumSmoothedVertices, 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothSplitSetupTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.SetupKeepsCuts",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSClothSplitSetupTest::RunTest(const FString& Parameters)
{
	const FCSGpuMeshCPUData Grid = CSClothTest::VerticalGrid(30, 60.0);
	FCSClothBandSplitResult Result;
	if (!TestTrue(TEXT("Split"), CSClothBandSplit::Split(Grid, FCSClothBandSplitSettings(), { FVector(0.0, 0.0, 60.0) }, Result))) return false;

	FCSClothSetupOptions Options;
	Options.bBuildTethers = false;
	Options.Binding = &Result.Binding;
	FCSClothSetupData Data;
	if (!TestTrue(TEXT("Setup with the split binding"), CSClothSetup::BuildFromSnapshot(Result.Mesh, Options, Data))) return false;

	TArray<uint32> Map;
	TArray<int32> Sources;
	CSClothSetup::WeldPositions(Result.Mesh.Positions, Options.WeldTolerance, &Result.Binding.WeldKeys, Map, Sources);
	TestEqual(TEXT("One particle per (position, band); the back faces weld onto the front"), Data.NumParticles, Sources.Num());
	TestTrue(TEXT("Every particle is anchored"), Data.HasAnchors() && Data.NumAnchored == Data.NumParticles);

	TArray<uint32> ParticleKey;
	ParticleKey.Init(MAX_uint32, Data.NumParticles);
	int32 Inconsistent = 0;
	for (int32 V = 0; V < Data.CornerToParticle.Num(); ++V)
	{
		uint32& Key = ParticleKey[Data.CornerToParticle[V]];
		if (Key == MAX_uint32) Key = Result.Binding.WeldKeys[V];
		else if (Key != Result.Binding.WeldKeys[V]) ++Inconsistent;
	}
	TestEqual(TEXT("A particle never spans two bands"), Inconsistent, 0);

	int32 Crossing = 0;
	for (const FUintVector4& Constraint : Data.Constraints)
	{
		if (ParticleKey[Constraint.X] != ParticleKey[Constraint.Y]) ++Crossing;
	}
	TestEqual(TEXT("No stretch or bend constraint crosses a cut"), Crossing, 0);

	int32 BadParams = 0;
	for (int32 P = 0; P < Data.NumParticles; ++P)
	{
		const FVector4f& Params = Data.AnchorParams[P];
		const FVector3f Dir(Data.FieldDirs[P]);
		// w = 1 + 所在那一块的随机数 ∈ [1, 2)
		if (Params.W < 1.0f || Params.W >= 2.0f || Params.X < 0.0f || Params.X > 1.0f || FMath::Abs(Params.Z) != 1.0f) ++BadParams;
		if (!Dir.IsNearlyZero() && FMath::Abs(Dir.Size() - 1.0f) > 1e-3f) ++BadParams;
		if (!Data.AnchorSources.IsValidIndex(P) || Data.AnchorSources[P].X == INDEX_NONE) ++BadParams;
	}
	TestEqual(TEXT("Per-particle anchor data is well formed"), BadParams, 0);

	// 拉伸 / 弯曲约束不跨切口，两端必在同一块、随机数相同；块与块之间各不相同。
	int32 MixedPieces = 0;
	for (const FUintVector4& Constraint : Data.Constraints)
	{
		if (Constraint.W == CS_CLOTH_CONSTRAINT_TETHER) continue;
		if (Data.AnchorParams[Constraint.X].W != Data.AnchorParams[Constraint.Y].W) ++MixedPieces;
	}
	TSet<float> PieceValues;
	for (const FVector4f& Params : Data.AnchorParams) PieceValues.Add(Params.W);
	TestEqual(TEXT("Both ends of every constraint carry the same piece random"), MixedPieces, 0);
	TestTrue(FString::Printf(TEXT("Pieces get different randoms (%d distinct values)"), PieceValues.Num()), PieceValues.Num() > 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothAnchorReleaseTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.AnchorsFollowAndRelease",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothAnchorReleaseTest::RunTest(const FString& Parameters)
{
	// 水平的一块布（法线 +Z），每个顶点一个锚点、不给源位置 —— 锚点跟宿主 actor 刚体走。High = 1 ⇒ 绳长 = 全长。
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(20, 20), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
	FCSClothVertexBinding Binding;
	Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
	Binding.SwirlDirs.Init(FVector3f(1.0f, 0.0f, 0.0f), Grid.Positions.Num());   // 场只在最后的收回段打开

	CSClothTest::FRig Rig;
	if (!CSClothTest::MakeRig(*this, Grid, [&Binding](UCSClothSimComponent& Cloth)
	{
		Cloth.SetVertexBinding(Binding);
		Cloth.Gravity = FVector::ZeroVector;
		Cloth.FieldDrag = 0.0f;
		Cloth.ReleaseDelay = 0.25f;
		Cloth.ReleaseVelocityScale = 0.0f;
		Cloth.AnchorRestLengthRange = FVector2D(20.0, 20.0);
		Cloth.AnchorMaxStiffness = 1000.0f;                                // 硬绳：这里验的是绳长，不是胀起来的快慢
		Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);                   // 布不胀（ClothRestScale 单独验）
		CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);          // 不收回
		CSClothTest::SetConstantCurve(Cloth.AnchorStiffnessFade, 0.0f);   // 放开后立刻满刚度
		CSClothTest::SetConstantCurve(Cloth.AnchorReelIn, 1.0f);          // clamp(High + 1 − 1) = High = 1 ⇒ 20 cm
	}, Rig)) return false;
	TestTrue(TEXT("The cloth has anchors"), Rig.Cloth->HasAnchors());

	FCSClothSetupData Reference;
	FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
	Options.Binding = &Binding;
	if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;

	// 放开前：宿主 10 帧挪 +30 cm X，粒子严格跟着锚点（rest + 30）。
	for (int32 Frame = 1; Frame <= 10; ++Frame)
	{
		Rig.Host->SetActorLocation(FVector(3.0 * Frame, 0.0, 0.0));
		Rig.Cloth->StepSimulation(CSClothTest::FrameDt);
	}
	TestFalse(TEXT("Not released before ReleaseDelay"), Rig.Cloth->IsReleased());
	TArray<FVector4f> Particles;
	if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	auto MeanDistanceToAnchors = [&Reference, &Particles]()
	{
		double Sum = 0.0;
		for (int32 P = 0; P < Particles.Num(); ++P)
		{
			Sum += FVector3f::Dist(FVector3f(Particles[P]), FVector3f(Reference.RestPositions[P]) + FVector3f(30.0f, 0.0f, 0.0f));
		}
		return Particles.Num() ? Sum / Particles.Num() : 1e9;
	};
	const double Following = MeanDistanceToAnchors();
	TestTrue(FString::Printf(TEXT("Before release the particles ride on their anchors (mean %.4f cm)"), Following), Following < 0.01);

	// 放开后：满刚度、绳长 20 cm ⇒ 整块布沿法线被推开 20 cm。
	CSClothTest::Step(Rig, 120);
	TestTrue(TEXT("Released after ReleaseDelay"), Rig.Cloth->IsReleased());
	if (!TestTrue(TEXT("Particle readback after release"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
	const double Pushed = MeanDistanceToAnchors();
	TestTrue(FString::Printf(TEXT("The stitch holds the cloth at its rest length (mean %.2f cm, want 20)"), Pushed), FMath::Abs(Pushed - 20.0) < 2.0);

	// 收回段的绳只拉不推，而且修正不攒成速度：收回进度 0.5 ⇒ 绳长 20 → 10 cm（逐块倍数关掉），场关着、没有阻力，布被拽到
	// 10 cm 处就停住。修正攒成速度时布冲过绳长、只拉不推的绳接不住，穿过锚点来回荡 —— 演示收回段里两帧一顿的「一拽一停」。
	Rig.Cloth->AnchorStrengthVariation = 1.0f;
	Rig.Cloth->AnchorReturnSpeedVariation = 1.0f;
	CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReturn, 0.5f);
	CSClothTest::Step(Rig, 30);
	TArray<FVector4f> Before;
	if (!TestTrue(TEXT("Particle readback while shortening"), Rig.Cloth->ReadbackParticlesSync(Before))) return false;
	CSClothTest::Step(Rig, 1);
	if (!TestTrue(TEXT("Particle readback one frame later"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double Shortened = MeanDistanceToAnchors();
	double Drift = 0.0;
	for (int32 P = 0; P < Particles.Num(); ++P) Drift += FVector3f::Dist(FVector3f(Particles[P]), FVector3f(Before[P]));
	Drift /= FMath::Max(Particles.Num(), 1);
	AddInfo(FString::Printf(TEXT("Return shortens the rope to 10 cm: mean distance %.2f cm, still moving %.3f cm per frame"), Shortened, Drift));
	TestTrue(FString::Printf(TEXT("The return pulls the cloth to the shorter rope (mean %.2f cm, want 10)"), Shortened), FMath::Abs(Shortened - 10.0) < 1.5);
	TestTrue(FString::Printf(TEXT("and it stays there instead of swinging through the anchors (%.3f cm per frame)"), Drift), Drift < 0.1);

	// 进度形状 EaseOut（1 − (1 − x)³）：同一个收回进度 0.5 下这一块已经走了 87.5% ⇒ 绳长 2.5 cm（smoothstep 时是一半，10 cm）。
	Rig.Cloth->ReturnEase = ECSClothReturnEase::EaseOut;
	CSClothTest::Step(Rig, 30);
	if (!TestTrue(TEXT("Particle readback with the ease-out return"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double EasedOut = MeanDistanceToAnchors();
	AddInfo(FString::Printf(TEXT("Ease-out return at progress 0.5: mean distance %.2f cm (smoothstep %.2f cm)"), EasedOut, Shortened));
	TestTrue(FString::Printf(TEXT("Ease-out is front-loaded: progress 0.5 leaves 1/8 of the rope (mean %.2f cm, want 2.5)"), EasedOut),
		FMath::Abs(EasedOut - 2.5) < 1.0);
	Rig.Cloth->ReturnEase = ECSClothReturnEase::SmoothStep;
	CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReturn, 0.0f);

	// 收绳：restlengthchange = 2 ⇒ clamp(High + 1 − 2) = 0 ⇒ 绳长 0，布被拉回锚点。
	CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReelIn, 2.0f);
	CSClothTest::Step(Rig, 120);
	if (!TestTrue(TEXT("Particle readback after reeling in"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double Reeled = MeanDistanceToAnchors();
	TestTrue(FString::Printf(TEXT("Reeling in pulls the cloth back onto its anchors (mean %.3f cm)"), Reeled), Reeled < 1.0);

	// 收回段起步时往外推的力不跟着收回刚度变硬（2026-11-16）：胀开时那根绳很软（0.05）、收回刚度 30，收回进度 0.15 ⇒ 这一块的
	// 进度 smoothstep(0.15) ≈ 1/16，只拉不推的切换走到一半，刚度已是软绳的 38 倍，绳长 18.8 cm。布在锚点上（在绳长以内），往外推
	// 的只剩那根软绳的一半：5 帧推出去约 2 cm。推力按收回刚度算时，这一半推力 5 帧就把布顶过绳长（28 cm，2026-11-16 故意改回
	// 旧算法实测）—— 示例里条带在切换前被顶在绳长上、切换完一下子往里掉 4–5 cm 的那一下。
	Rig.Cloth->AnchorMaxStiffness = 0.05f;
	CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReelIn, 1.0f);
	CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReturn, 0.15f);
	CSClothTest::Step(Rig, 5);
	if (!TestTrue(TEXT("Particle readback at the start of the return"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double SoftPush = MeanDistanceToAnchors();
	AddInfo(FString::Printf(TEXT("Start of the return, cloth inside an 18.8 cm rope: pushed out %.2f cm in 5 frames"), SoftPush));
	TestTrue(FString::Printf(TEXT("The push keeps the soft expansion stiffness while it fades out (pushed out %.2f cm)"), SoftPush),
		SoftPush < 5.0);
	Rig.Cloth->AnchorMaxStiffness = 1000.0f;
	CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReelIn, 2.0f);
	CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReturn, 0.0f);
	CSClothTest::Step(Rig, 120);

	// 收回段：绳只拉不推、场不往离锚点更远的方向吹 —— 已经回到锚点上的布，开着旋流也待在原地。绳长曲线放回 1、收回进度
	// 0.5 ⇒ 绳长 ≤ 10 cm；旋流 500 cm/s 沿 +X、阻力 300。场照旧吹时布被吹开到绳长那里（双边绳时直接被推过去），
	// 即用户看到的「收束时的推开感」。
	// 逐块倍数关掉：这块布只有一块，它的随机数会把收回进度推到 1（绳长 0、场全停），那样什么也验不到。
	CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReelIn, 1.0f);
	CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReturn, 0.5f);
	Rig.Cloth->AnchorStrengthVariation = 1.0f;
	Rig.Cloth->AnchorReturnSpeedVariation = 1.0f;
	Rig.Cloth->FieldDrag = 300.0f;
	Rig.Cloth->SwirlSpeed = 500.0f;
	CSClothTest::Step(Rig, 60);
	if (!TestTrue(TEXT("Particle readback during the return"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double Returning = MeanDistanceToAnchors();
	AddInfo(FString::Printf(TEXT("Return with the swirl on: mean distance to the anchors %.3f cm (rope length 10 cm)"), Returning));
	TestTrue(FString::Printf(TEXT("During the return the swirl does not blow the cloth off its anchors (mean %.3f cm)"), Returning),
		Returning < 2.0);
	TestFalse(TEXT("Not halted"), Rig.Cloth->IsHalted());
	return true;
}

// -----------------------------------------------------------------------------
// 绳长的节奏（AnchorLengthRamp）与全局渐入的收回旋涡（ReturnVortexRamp）
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothExpansionAndVortexRampsTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.ExpansionAndVortexRamps",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothExpansionAndVortexRampsTest::RunTest(const FString& Parameters)
{
	// 同 AnchorsFollowAndRelease 的布：每个顶点一个锚点、跟宿主刚体走，硬绳 20 cm、放开后立刻满刚度。
	// 绳长曲线 0 → 1 线性走 1 s：放开 0.5 s 时布只被推开一半（10 cm），1.2 s 时到全长 —— 刚度没动，是绳长在管胀开的快慢。
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(20, 20), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
	FCSClothVertexBinding Binding;
	Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
	Binding.SwirlDirs.Init(FVector3f(1.0f, 0.0f, 0.0f), Grid.Positions.Num());

	CSClothTest::FRig Rig;
	if (!CSClothTest::MakeRig(*this, Grid, [&Binding](UCSClothSimComponent& Cloth)
	{
		Cloth.SetVertexBinding(Binding);
		Cloth.Gravity = FVector::ZeroVector;
		Cloth.FieldDrag = 0.0f;
		Cloth.ReleaseDelay = 0.25f;
		Cloth.ReleaseVelocityScale = 0.0f;
		Cloth.AnchorRestLengthRange = FVector2D(20.0, 20.0);
		Cloth.AnchorMaxStiffness = 1000.0f;
		Cloth.AnchorStrengthVariation = 1.0f;
		Cloth.AnchorReturnSpeedVariation = 1.0f;
		Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
		CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
		CSClothTest::SetConstantCurve(Cloth.AnchorStiffnessFade, 0.0f);
		CSClothTest::SetConstantCurve(Cloth.AnchorReelIn, 1.0f);
		FRichCurve* Ramp = Cloth.AnchorLengthRamp.GetRichCurve();
		Ramp->Reset();
		Ramp->SetKeyInterpMode(Ramp->AddKey(0.0f, 0.0f), RCIM_Linear);
		Ramp->SetKeyInterpMode(Ramp->AddKey(1.0f, 1.0f), RCIM_Linear);
	}, Rig)) return false;

	FCSClothSetupData Reference;
	FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
	Options.Binding = &Binding;
	if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
	TArray<FVector4f> Particles;
	auto MeanDistanceToAnchors = [&Reference, &Particles]()
	{
		double Sum = 0.0;
		for (int32 P = 0; P < Particles.Num(); ++P) Sum += FVector3f::Dist(FVector3f(Particles[P]), FVector3f(Reference.RestPositions[P]));
		return Particles.Num() ? Sum / Particles.Num() : 1e9;
	};

	int32 Frame = 0;
	while (!Rig.Cloth->IsReleased() && Frame < 120)
	{
		Rig.Cloth->StepSimulation(CSClothTest::FrameDt);
		++Frame;
	}
	TestTrue(TEXT("Released"), Rig.Cloth->IsReleased());
	CSClothTest::Step(Rig, 30);   // 放开后约 0.5 s：绳长曲线走到一半
	if (!TestTrue(TEXT("Particle readback halfway"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double Halfway = MeanDistanceToAnchors();
	CSClothTest::Step(Rig, 42);   // 约 1.2 s：曲线已到 1
	if (!TestTrue(TEXT("Particle readback at full length"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double Full = MeanDistanceToAnchors();
	AddInfo(FString::Printf(TEXT("Rope length ramp 0 -> 1 over 1 s: %.2f cm from the anchors at 0.5 s, %.2f cm at 1.2 s (rope 20 cm)"), Halfway, Full));
	TestTrue(FString::Printf(TEXT("Halfway through the ramp the cloth is pushed out half the rope (%.2f cm, want 10)"), Halfway), FMath::Abs(Halfway - 10.0) < 1.5);
	TestTrue(FString::Printf(TEXT("and at the end of the ramp the whole rope (%.2f cm, want 20)"), Full), FMath::Abs(Full - 20.0) < 1.5);

	// 收回段的旋涡：收回进度一直是 0。曲线为空时旋涡按每一块的收回进度渐入 ⇒ 不转，布停在锚点正上方；全局强度 1 时
	// 所有粒子都被带着绕竖轴（过锚点包围盒中心 = 宿主原点）转，沿切向偏离自己的锚点。场的阻力 300、旋流关掉，只看旋涡。
	Rig.Cloth->FieldDrag = 300.0f;
	Rig.Cloth->SwirlSpeed = 0.0f;
	Rig.Cloth->ReturnVortexSpeed = 500.0f;
	auto MeanTangentialOffset = [&Reference, &Particles]()
	{
		double Sum = 0.0;
		for (int32 P = 0; P < Particles.Num(); ++P)
		{
			const FVector3f Anchor = FVector3f(Reference.RestPositions[P]);
			const FVector2f Radial(Anchor.X, Anchor.Y);
			if (Radial.Size() < 10.0f) continue;
			const FVector2f Tangent = FVector2f(-Radial.Y, Radial.X).GetSafeNormal();
			const FVector3f Offset = FVector3f(Particles[P]) - Anchor;
			Sum += FVector2f::DotProduct(FVector2f(Offset.X, Offset.Y), Tangent);
		}
		return FMath::Abs(Sum / FMath::Max(Particles.Num(), 1));
	};
	CSClothTest::Step(Rig, 60);
	if (!TestTrue(TEXT("Particle readback without the vortex ramp"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double Still = MeanTangentialOffset();
	CSClothTest::SetConstantCurve(Rig.Cloth->ReturnVortexRamp, 1.0f);
	CSClothTest::Step(Rig, 60);
	if (!TestTrue(TEXT("Particle readback with the vortex ramp"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double Turned = MeanTangentialOffset();
	AddInfo(FString::Printf(TEXT("Vortex before any return: mean tangential offset %.3f cm with an empty ramp, %.2f cm with the ramp at 1"), Still, Turned));
	TestTrue(FString::Printf(TEXT("With an empty ramp the vortex waits for the return (%.3f cm)"), Still), Still < 0.5);
	TestTrue(FString::Printf(TEXT("With the global ramp every particle is turned around the axis (%.2f cm)"), Turned), Turned > 3.0);

	// 下沉场（SinkSpeed，SinkRamp 为空 ⇒ 强度一直是 1）：场里竖直向下 200 cm/s。绳仍是 20 cm 的硬绳、收回进度 0（双边），
	// 布顺着绳的球面往下滑，从锚点上方落到锚点下方（球面最低处是 −20 cm）。旋涡关掉，只看下沉。
	Rig.Cloth->ReturnVortexSpeed = 0.0f;
	CSClothTest::SetConstantCurve(Rig.Cloth->ReturnVortexRamp, 0.0f);
	auto MeanHeightOverAnchors = [&Reference, &Particles]()
	{
		double Sum = 0.0;
		for (int32 P = 0; P < Particles.Num(); ++P) Sum += double(Particles[P].Z) - double(Reference.RestPositions[P].Z);
		return Particles.Num() ? Sum / Particles.Num() : 0.0;
	};
	const double BeforeSink = MeanHeightOverAnchors();
	Rig.Cloth->SinkSpeed = 200.0f;
	CSClothTest::Step(Rig, 60);
	if (!TestTrue(TEXT("Particle readback with the sink field"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double Sunk = MeanHeightOverAnchors();
	AddInfo(FString::Printf(TEXT("Sink field 200 cm/s: mean height over the anchors %.2f cm before, %.2f cm after 1 s (rope 20 cm)"), BeforeSink, Sunk));
	TestTrue(FString::Printf(TEXT("Before the sink the cloth is above its anchors (%.2f cm)"), BeforeSink), BeforeSink > 2.0);
	TestTrue(FString::Printf(TEXT("The sink field takes it down its ropes to below the anchors (%.2f cm)"), Sunk), Sunk < -15.0);
	TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
	TestFalse(TEXT("Not halted"), Rig.Cloth->IsHalted());
	return true;
}

// -----------------------------------------------------------------------------
// 效果时钟（EffectSpeed）：放开后的曲线按走速积分出来的效果时间取
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothEffectClockTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.EffectClockSlowsCurves",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothEffectClockTest::RunTest(const FString& Parameters)
{
	// 同 ExpansionAndVortexRamps 的布：硬绳 20 cm、绳长曲线 0 → 1 线性走 1 s。EffectSpeed 一直是 0.5：放开 1 s 时效果时间才
	// 0.5 s，绳长曲线只走到一半 ⇒ 布离锚点 10 cm（不按效果时钟时是 20 cm）；2 s 时效果时间 1 s ⇒ 20 cm。
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(20, 20), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
	FCSClothVertexBinding Binding;
	Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
	Binding.SwirlDirs.Init(FVector3f(1.0f, 0.0f, 0.0f), Grid.Positions.Num());

	CSClothTest::FRig Rig;
	if (!CSClothTest::MakeRig(*this, Grid, [&Binding](UCSClothSimComponent& Cloth)
	{
		Cloth.SetVertexBinding(Binding);
		Cloth.Gravity = FVector::ZeroVector;
		Cloth.FieldDrag = 0.0f;
		Cloth.ReleaseDelay = 0.25f;
		Cloth.ReleaseVelocityScale = 0.0f;
		Cloth.AnchorRestLengthRange = FVector2D(20.0, 20.0);
		Cloth.AnchorMaxStiffness = 1000.0f;
		Cloth.AnchorStrengthVariation = 1.0f;
		Cloth.AnchorReturnSpeedVariation = 1.0f;
		Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
		CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
		CSClothTest::SetConstantCurve(Cloth.AnchorStiffnessFade, 0.0f);
		CSClothTest::SetConstantCurve(Cloth.AnchorReelIn, 1.0f);
		CSClothTest::SetConstantCurve(Cloth.EffectSpeed, 0.5f);
		FRichCurve* Ramp = Cloth.AnchorLengthRamp.GetRichCurve();
		Ramp->Reset();
		Ramp->SetKeyInterpMode(Ramp->AddKey(0.0f, 0.0f), RCIM_Linear);
		Ramp->SetKeyInterpMode(Ramp->AddKey(1.0f, 1.0f), RCIM_Linear);
	}, Rig)) return false;

	FCSClothSetupData Reference;
	FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
	Options.Binding = &Binding;
	if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
	TArray<FVector4f> Particles;
	auto MeanDistanceToAnchors = [&Reference, &Particles]()
	{
		double Sum = 0.0;
		for (int32 P = 0; P < Particles.Num(); ++P) Sum += FVector3f::Dist(FVector3f(Particles[P]), FVector3f(Reference.RestPositions[P]));
		return Particles.Num() ? Sum / Particles.Num() : 1e9;
	};

	int32 Frame = 0;
	while (!Rig.Cloth->IsReleased() && Frame < 120)
	{
		Rig.Cloth->StepSimulation(CSClothTest::FrameDt);
		++Frame;
	}
	TestTrue(TEXT("Released"), Rig.Cloth->IsReleased());
	CSClothTest::Step(Rig, 60);   // 放开后约 1 s：效果时间 0.5 s
	if (!TestTrue(TEXT("Particle readback after 1 s"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double AtOneSecond = MeanDistanceToAnchors();
	const float EffectAtOne = Rig.Cloth->GetEffectTimeSinceRelease();
	CSClothTest::Step(Rig, 60);   // 约 2 s：效果时间 1 s，曲线到 1
	if (!TestTrue(TEXT("Particle readback after 2 s"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double AtTwoSeconds = MeanDistanceToAnchors();
	AddInfo(FString::Printf(TEXT("EffectSpeed 0.5, rope ramp 0 -> 1 over 1 s: effect time %.3f s after 1 s; %.2f cm at 1 s, %.2f cm at 2 s (rope 20 cm)"),
		EffectAtOne, AtOneSecond, AtTwoSeconds));
	TestTrue(FString::Printf(TEXT("The effect clock runs at half speed (%.3f s after 1 s)"), EffectAtOne), FMath::Abs(EffectAtOne - 0.5f) < 0.03f);
	TestTrue(FString::Printf(TEXT("so after 1 s the rope ramp is only half way (%.2f cm, want 10)"), AtOneSecond), FMath::Abs(AtOneSecond - 10.0) < 1.5);
	TestTrue(FString::Printf(TEXT("and after 2 s it reaches the whole rope (%.2f cm, want 20)"), AtTwoSeconds), FMath::Abs(AtTwoSeconds - 20.0) < 1.5);
	TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
	TestFalse(TEXT("Not halted"), Rig.Cloth->IsHalted());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothVortexRealTimeTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.VortexRealTimeIgnoresEffectClock",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothVortexRealTimeTest::RunTest(const FString& Parameters)
{
	// 同 ExpansionAndVortexRamps 的布（硬绳 20 cm、一放开就是全长），旋流关掉、旋涡 200 cm/s、阻力 300，EffectSpeed 一直是 0.5。
	// 旋涡的坡在放开后 0.6 s 一下子从 0 到 1。放开 1 s 时效果时间才 0.5 s：bReturnVortexRealTime 开着时坡按实际时间取，旋涡已经
	// 转了 0.4 s，粒子绕竖轴偏开几厘米；关着时坡按效果时间取，旋涡还没开，粒子停在锚点正上方。
	auto Run = [this](bool bRealTime, double& OutOffset)
	{
		FCSGpuMeshCPUData Grid;
		CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(20, 20), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
		FCSClothVertexBinding Binding;
		Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
		Binding.SwirlDirs.Init(FVector3f(1.0f, 0.0f, 0.0f), Grid.Positions.Num());
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Grid, [&Binding, bRealTime](UCSClothSimComponent& Cloth)
		{
			Cloth.SetVertexBinding(Binding);
			Cloth.Gravity = FVector::ZeroVector;
			Cloth.FieldDrag = 300.0f;
			Cloth.SwirlSpeed = 0.0f;
			Cloth.ReturnVortexSpeed = 200.0f;
			Cloth.bReturnVortexRealTime = bRealTime;
			Cloth.ReleaseDelay = 0.25f;
			Cloth.ReleaseVelocityScale = 0.0f;
			Cloth.AnchorRestLengthRange = FVector2D(20.0, 20.0);
			Cloth.AnchorMaxStiffness = 1000.0f;
			Cloth.AnchorStrengthVariation = 1.0f;
			Cloth.AnchorReturnSpeedVariation = 1.0f;
			Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
			CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
			CSClothTest::SetConstantCurve(Cloth.AnchorStiffnessFade, 0.0f);
			CSClothTest::SetConstantCurve(Cloth.AnchorReelIn, 1.0f);
			CSClothTest::SetConstantCurve(Cloth.EffectSpeed, 0.5f);
			FRichCurve* Ramp = Cloth.ReturnVortexRamp.GetRichCurve();
			Ramp->Reset();
			Ramp->SetKeyInterpMode(Ramp->AddKey(0.6f, 0.0f), RCIM_Linear);
			Ramp->SetKeyInterpMode(Ramp->AddKey(0.62f, 1.0f), RCIM_Linear);
		}, Rig)) return false;
		FCSClothSetupData Reference;
		FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
		Options.Binding = &Binding;
		if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
		int32 Frame = 0;
		while (!Rig.Cloth->IsReleased() && Frame < 120)
		{
			Rig.Cloth->StepSimulation(CSClothTest::FrameDt);
			++Frame;
		}
		CSClothTest::Step(Rig, 60);   // 放开后约 1 s：效果时间 0.5 s
		TArray<FVector4f> Particles;
		if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		double Sum = 0.0;
		for (int32 P = 0; P < Particles.Num(); ++P)
		{
			const FVector3f Anchor = FVector3f(Reference.RestPositions[P]);
			const FVector2f Radial(Anchor.X, Anchor.Y);
			if (Radial.Size() < 10.0f) continue;
			const FVector2f Tangent = FVector2f(-Radial.Y, Radial.X).GetSafeNormal();
			const FVector3f Offset = FVector3f(Particles[P]) - Anchor;
			Sum += FVector2f::DotProduct(FVector2f(Offset.X, Offset.Y), Tangent);
		}
		OutOffset = FMath::Abs(Sum / FMath::Max(Particles.Num(), 1));
		TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
		return true;
	};
	double RealTime = 0.0, EffectClock = 0.0;
	if (!Run(true, RealTime) || !Run(false, EffectClock)) return false;
	AddInfo(FString::Printf(TEXT("Vortex ramp stepping on at 0.6 s, EffectSpeed 0.5, 1 s after the release: mean tangential offset %.2f cm on real time, %.3f cm on the effect clock"),
		RealTime, EffectClock));
	TestTrue(FString::Printf(TEXT("On real time the vortex is already turning the cloth (%.2f cm)"), RealTime), RealTime > 3.0);
	TestTrue(FString::Printf(TEXT("On the effect clock it has not started yet (%.3f cm)"), EffectClock), EffectClock < 0.5);
	return true;
}

// -----------------------------------------------------------------------------
// 曲线资产（UCSClothCurveSet）：引用时按帧取曲线，改资产下一帧就生效
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothCurveSetTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.CurveSetDrivesComponent",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothCurveSetTest::RunTest(const FString& Parameters)
{
	// 同 EffectClockSlowsCurves 的布（硬绳 20 cm、没有阻力）。一块布用组件自己的绳长曲线：放开后 1 s 从 0 线性走到 1；另一块引用曲线
	// 资产，绳长那一路是同一条线、横轴换成帧（第 30 帧放开、60 fps：第 30 → 90 帧），资产里其余几路没有键、三种力的速度给 0。放开
	// 0.5 s 时两块布都离锚点 10 cm、彼此一致。之后把资产里的绳长改成常数 0.25：再过 0.5 s 布被拉回 5 cm —— 改资产下一帧就生效。
	auto Run = [this](bool bCurveSet, double& OutHalf, double& OutEdited)
	{
		FCSGpuMeshCPUData Grid;
		CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(20, 20), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
		FCSClothVertexBinding Binding;
		Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
		Binding.SwirlDirs.Init(FVector3f(1.0f, 0.0f, 0.0f), Grid.Positions.Num());
		UCSClothCurveSet* Curves = nullptr;
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Grid, [&Binding, bCurveSet, &Curves](UCSClothSimComponent& Cloth)
		{
			Cloth.SetVertexBinding(Binding);
			Cloth.Gravity = FVector::ZeroVector;
			Cloth.FieldDrag = 0.0f;
			Cloth.ReleaseDelay = 0.25f;
			Cloth.ReleaseVelocityScale = 0.0f;
			Cloth.AnchorRestLengthRange = FVector2D(20.0, 20.0);
			Cloth.AnchorMaxStiffness = 1000.0f;
			Cloth.AnchorStrengthVariation = 1.0f;
			Cloth.AnchorReturnSpeedVariation = 1.0f;
			Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
			CSClothTest::SetConstantCurve(Cloth.AnchorReelIn, 1.0f);
			if (bCurveSet)
			{
				// 建在 CreateNewMap 之后（MakeRig 里），组件的 CurveSet 引用着它，不会被换图的 GC 收走。新建的资产自带演示那一套，先清空。
				Curves = NewObject<UCSClothCurveSet>(GetTransientPackage());
				for (int32 Channel = 0; Channel < 3; ++Channel)
				{
					Curves->Rope.GetRichCurve(Channel)->Reset();
					Curves->Forces.GetRichCurve(Channel)->Reset();
				}
				Curves->RopeStiffness.GetRichCurve()->Reset();
				Curves->ReleaseSweep.GetRichCurve()->Reset();
				Curves->Pace.GetRichCurve()->Reset();
				Curves->ForceSpeed = FVector::ZeroVector;
				Curves->SetChannelKeys(TEXT("Rope"), 0, {FVector(30.0, 0.0, 1.0 / 60.0), FVector(90.0, 1.0, 1.0 / 60.0)});
				Cloth.CurveSet = Curves;
			}
			else
			{
				CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
				CSClothTest::SetConstantCurve(Cloth.AnchorStiffnessFade, 0.0f);
				FRichCurve* Ramp = Cloth.AnchorLengthRamp.GetRichCurve();
				Ramp->Reset();
				Ramp->SetKeyInterpMode(Ramp->AddKey(0.0f, 0.0f), RCIM_Linear);
				Ramp->SetKeyInterpMode(Ramp->AddKey(1.0f, 1.0f), RCIM_Linear);
			}
		}, Rig)) return false;

		FCSClothSetupData Reference;
		FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
		Options.Binding = &Binding;
		if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
		TArray<FVector4f> Particles;
		auto MeanDistanceToAnchors = [&Reference, &Particles]()
		{
			double Sum = 0.0;
			for (int32 P = 0; P < Particles.Num(); ++P) Sum += FVector3f::Dist(FVector3f(Particles[P]), FVector3f(Reference.RestPositions[P]));
			return Particles.Num() ? Sum / Particles.Num() : 1e9;
		};
		int32 Frame = 0;
		while (!Rig.Cloth->IsReleased() && Frame < 120)
		{
			Rig.Cloth->StepSimulation(CSClothTest::FrameDt);
			++Frame;
		}
		TestTrue(TEXT("Released"), Rig.Cloth->IsReleased());
		CSClothTest::Step(Rig, 30);   // 放开后 0.5 s = 第 60 帧
		if (!TestTrue(TEXT("Particle readback at 0.5 s"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		OutHalf = MeanDistanceToAnchors();
		OutEdited = 0.0;
		if (Curves)
		{
			Curves->SetChannelKeys(TEXT("Rope"), 0, {FVector(0.0, 0.25, 0.0)});
			CSClothTest::Step(Rig, 30);
			if (!TestTrue(TEXT("Particle readback after the edit"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
			OutEdited = MeanDistanceToAnchors();
		}
		TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
		TestFalse(TEXT("Not halted"), Rig.Cloth->IsHalted());
		return true;
	};
	double OwnHalf = 0.0, OwnEdited = 0.0, SetHalf = 0.0, SetEdited = 0.0;
	if (!Run(false, OwnHalf, OwnEdited) || !Run(true, SetHalf, SetEdited)) return false;
	AddInfo(FString::Printf(TEXT("Rope ramp 0 -> 1 over 1 s: %.3f cm from the component's own curve, %.3f cm from the curve set (frames 30 -> 90) at 0.5 s; %.2f cm 0.5 s after setting the asset's rope to 0.25"),
		OwnHalf, SetHalf, SetEdited));
	TestTrue(FString::Printf(TEXT("The component's own curve: half the rope after 0.5 s (%.2f cm, want 10)"), OwnHalf), FMath::Abs(OwnHalf - 10.0) < 1.5);
	TestTrue(FString::Printf(TEXT("The curve set on the frame axis gives the same (%.3f vs %.3f cm)"), SetHalf, OwnHalf), FMath::Abs(SetHalf - OwnHalf) < 0.05);
	TestTrue(FString::Printf(TEXT("Editing the asset takes effect while running (%.2f cm, want 5)"), SetEdited), FMath::Abs(SetEdited - 5.0) < 1.0);
	return true;
}

// -----------------------------------------------------------------------------
// GPU 蒙皮锚点（SetAnchorSkinning + SetAnchorBones）：锚点在 GPU 上按骨骼矩阵蒙皮
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothGpuAnchorSkinningTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.GpuAnchorSkinning",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothGpuAnchorSkinningTest::RunTest(const FString& Parameters)
{
	// 网格当「骨骼网格」：每个粒子的锚点源就是它自己那个顶点（权重 1）。X < 0 的顶点只挂骨骼 0，其余骨骼 0 / 1 各一半；骨骼 0 往上
	// 30 cm，骨骼 1 往上 30 cm 再往 +X 10 cm。放开前布硬跟着锚点走，几帧以后左半边应在 rest + (0, 0, 30)，右半边在 rest + (5, 0, 30)。
	// 只交骨骼矩阵、不交源位置：蒙皮没走通时锚点停在 rest，布不动。
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(20, 20), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
	const int32 NumVertices = Grid.Positions.Num();
	FCSClothVertexBinding Binding;
	Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), NumVertices);
	Binding.SwirlDirs.Init(FVector3f(1.0f, 0.0f, 0.0f), NumVertices);
	Binding.AnchorWeights.Init(FVector3f(1.0f, 0.0f, 0.0f), NumVertices);
	Binding.AnchorSources.SetNumUninitialized(NumVertices);
	TArray<uint32> Influences;
	Influences.SetNumZeroed(NumVertices * 2);
	for (int32 Vertex = 0; Vertex < NumVertices; ++Vertex)
	{
		Binding.AnchorSources[Vertex] = FIntVector(Vertex, INDEX_NONE, INDEX_NONE);
		if (Grid.Positions[Vertex].X < 0.0f)
		{
			Influences[Vertex * 2] = 0u | (65535u << 16);
		}
		else
		{
			Influences[Vertex * 2] = 0u | (32768u << 16);
			Influences[Vertex * 2 + 1] = 1u | (32767u << 16);
		}
	}

	CSClothTest::FRig Rig;
	if (!CSClothTest::MakeRig(*this, Grid, [&Binding](UCSClothSimComponent& Cloth)
	{
		Cloth.SetVertexBinding(Binding);
		Cloth.Gravity = FVector::ZeroVector;
		Cloth.ReleaseDelay = 100.0f;   // 整个用例都在放开前
	}, Rig)) return false;
	Rig.Cloth->SetAnchorSkinning(TArray<FVector3f>(Grid.Positions), MoveTemp(Influences), 2);
	TestTrue(TEXT("Skinning data accepted"), Rig.Cloth->HasAnchorSkinning());

	const TArray<FMatrix44f> Bones = { FMatrix44f(FTranslationMatrix(FVector(0.0, 0.0, 30.0))), FMatrix44f(FTranslationMatrix(FVector(10.0, 0.0, 30.0))) };
	for (int32 Frame = 0; Frame < 3; ++Frame)
	{
		Rig.Cloth->SetAnchorBones(Bones, FTransform::Identity);
		Rig.Cloth->StepSimulation(CSClothTest::FrameDt);
	}

	FCSClothSetupData Reference;
	FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
	Options.Binding = &Binding;
	if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
	TArray<FVector4f> Particles;
	if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	double MaxError = 0.0;
	int32 Left = 0, Right = 0;
	for (int32 P = 0; P < Particles.Num(); ++P)
	{
		const FVector3f Rest(Reference.RestPositions[P]);
		const FVector3f Expected = Rest + (Rest.X < 0.0f ? FVector3f(0.0f, 0.0f, 30.0f) : FVector3f(5.0f, 0.0f, 30.0f));
		MaxError = FMath::Max(MaxError, double(FVector3f::Dist(FVector3f(Particles[P]), Expected)));
		(Rest.X < 0.0f ? Left : Right)++;
	}
	AddInfo(FString::Printf(TEXT("GPU-skinned anchors, %d particles on bone 0 only, %d on bones 0/1 half and half: max error %.4f cm"), Left, Right, MaxError));
	TestTrue(TEXT("Both halves are covered"), Left > 0 && Right > 0);
	TestTrue(FString::Printf(TEXT("The cloth follows the GPU-skinned anchors (max error %.4f cm)"), MaxError), MaxError < 0.01);
	TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
	return true;
}

// -----------------------------------------------------------------------------
// 往外的场（OutwardSpeed × OutwardRamp）：只推到绳当前的长度为止
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothOutwardFieldTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.OutwardStopsAtRope",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothOutwardFieldTest::RunTest(const FString& Parameters)
{
	// 同 AnchorsFollowAndRelease 的水平布（rest 法线沿 ±Z），每个顶点一个锚点，绳长 20 cm 但没有刚度 —— 绳推不动也拉不住，
	// 只剩场：旋流关掉，往外 600 cm/s、阻力 300。OutwardRamp 为 0 时布不动；为 1 时被推到绳长（20 cm）就停、之后不再往外走。
	// 不按绳长停的话 1 s 就飞出去 6 m。
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(20, 20), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
	FCSClothVertexBinding Binding;
	Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
	Binding.SwirlDirs.Init(FVector3f(1.0f, 0.0f, 0.0f), Grid.Positions.Num());

	CSClothTest::FRig Rig;
	if (!CSClothTest::MakeRig(*this, Grid, [&Binding](UCSClothSimComponent& Cloth)
	{
		Cloth.SetVertexBinding(Binding);
		Cloth.Gravity = FVector::ZeroVector;
		Cloth.FieldDrag = 300.0f;
		Cloth.SwirlSpeed = 0.0f;
		Cloth.OutwardSpeed = 600.0f;
		CSClothTest::SetConstantCurve(Cloth.OutwardRamp, 0.0f);
		Cloth.ReleaseDelay = 0.25f;
		Cloth.ReleaseVelocityScale = 0.0f;
		Cloth.AnchorRestLengthRange = FVector2D(20.0, 20.0);
		Cloth.AnchorMaxStiffness = 0.0f;                                   // 绳没有刚度：推不动、拉不住
		Cloth.AnchorStrengthVariation = 1.0f;
		Cloth.AnchorReturnSpeedVariation = 1.0f;
		Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
		CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
		CSClothTest::SetConstantCurve(Cloth.AnchorReelIn, 1.0f);          // High = 1 ⇒ 绳长 20 cm
	}, Rig)) return false;

	FCSClothSetupData Reference;
	FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
	Options.Binding = &Binding;
	if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
	TArray<FVector4f> Particles;
	auto MeanDistanceToAnchors = [&Reference, &Particles]()
	{
		double Sum = 0.0;
		for (int32 P = 0; P < Particles.Num(); ++P) Sum += FVector3f::Dist(FVector3f(Particles[P]), FVector3f(Reference.RestPositions[P]));
		return Particles.Num() ? Sum / Particles.Num() : 1e9;
	};

	int32 Frame = 0;
	while (!Rig.Cloth->IsReleased() && Frame < 120)
	{
		Rig.Cloth->StepSimulation(CSClothTest::FrameDt);
		++Frame;
	}
	TestTrue(TEXT("Released"), Rig.Cloth->IsReleased());
	CSClothTest::Step(Rig, 30);
	if (!TestTrue(TEXT("Particle readback with the ramp at 0"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double Still = MeanDistanceToAnchors();
	CSClothTest::SetConstantCurve(Rig.Cloth->OutwardRamp, 1.0f);
	CSClothTest::Step(Rig, 60);
	if (!TestTrue(TEXT("Particle readback after 1 s of the outward field"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double Pushed = MeanDistanceToAnchors();
	CSClothTest::Step(Rig, 60);
	if (!TestTrue(TEXT("Particle readback after 2 s of the outward field"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	const double Held = MeanDistanceToAnchors();
	AddInfo(FString::Printf(TEXT("Outward 600 cm/s, rope 20 cm without stiffness: %.3f cm with the ramp at 0, %.2f cm after 1 s, %.2f cm after 2 s"),
		Still, Pushed, Held));
	TestTrue(FString::Printf(TEXT("With the ramp at 0 the outward field is off (%.3f cm)"), Still), Still < 0.5);
	TestTrue(FString::Printf(TEXT("The outward field carries the cloth out to the rope length (%.2f cm, want 20)"), Pushed), FMath::Abs(Pushed - 20.0) < 1.5);
	TestTrue(FString::Printf(TEXT("and stops there although the rope cannot hold it (%.2f cm)"), Held), FMath::Abs(Held - Pushed) < 0.5);
	TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
	TestFalse(TEXT("Not halted"), Rig.Cloth->IsHalted());
	return true;
}

// -----------------------------------------------------------------------------
// 近约束段：绳长下限（AnchorNearLength）、下限起作用时双边（AnchorNearPush）、上限（AnchorNearCeiling）、
// 近约束段的旋流（NearSwirlSpeed）
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothAnchorNearPhaseTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.AnchorNearPhase",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothAnchorNearPhaseTest::RunTest(const FString& Parameters)
{
	// 同 ExpansionAndVortexRamps 的布：每个顶点一个锚点、跟宿主刚体走，硬绳 40 cm、放开后立刻满刚度，旋流方向 +X（速度 0）。
	// 胀开到 40 cm 后整段收回（收回进度直接给 1，绳只拉不推）：没有下限时贴回锚点；下限 15 cm、推的比例 0 时贴着的不动；
	// 推的比例 1 时被顶到 15 cm 那一层上；近约束段的旋流把它们沿 +X 推到那一层的一侧；收回进度 0（绳全长 40 cm）时
	// 上限 2 × 下限 10 cm 把绳夹到 20 cm。
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(20, 20), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
	FCSClothVertexBinding Binding;
	Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
	Binding.SwirlDirs.Init(FVector3f(1.0f, 0.0f, 0.0f), Grid.Positions.Num());

	CSClothTest::FRig Rig;
	if (!CSClothTest::MakeRig(*this, Grid, [&Binding](UCSClothSimComponent& Cloth)
	{
		Cloth.SetVertexBinding(Binding);
		Cloth.Gravity = FVector::ZeroVector;
		Cloth.FieldDrag = 300.0f;
		Cloth.SwirlSpeed = 0.0f;
		Cloth.ReturnVortexSpeed = 0.0f;
		Cloth.ReleaseDelay = 0.25f;
		Cloth.ReleaseVelocityScale = 0.0f;
		Cloth.AnchorRestLengthRange = FVector2D(40.0, 40.0);
		Cloth.AnchorMaxStiffness = 1000.0f;
		Cloth.AnchorReturnStiffness = 1000.0f;
		Cloth.AnchorStrengthVariation = 1.0f;
		Cloth.AnchorReturnSpeedVariation = 1.0f;
		Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
		CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
		CSClothTest::SetConstantCurve(Cloth.AnchorStiffnessFade, 0.0f);
		CSClothTest::SetConstantCurve(Cloth.AnchorReelIn, 1.0f);
	}, Rig)) return false;

	FCSClothSetupData Reference;
	FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
	Options.Binding = &Binding;
	if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
	TArray<FVector4f> Particles;
	auto Measure = [this, &Rig, &Particles](const TCHAR* What) { return TestTrue(What, Rig.Cloth->ReadbackParticlesSync(Particles)); };
	auto MeanDistanceToAnchors = [&Reference, &Particles]()
	{
		double Sum = 0.0;
		for (int32 P = 0; P < Particles.Num(); ++P) Sum += FVector3f::Dist(FVector3f(Particles[P]), FVector3f(Reference.RestPositions[P]));
		return Particles.Num() ? Sum / Particles.Num() : 1e9;
	};
	auto MeanOffsetX = [&Reference, &Particles]()
	{
		double Sum = 0.0;
		for (int32 P = 0; P < Particles.Num(); ++P) Sum += double(Particles[P].X) - double(Reference.RestPositions[P].X);
		return Particles.Num() ? Sum / Particles.Num() : 0.0;
	};
	int32 Frame = 0;
	while (!Rig.Cloth->IsReleased() && Frame < 120)
	{
		Rig.Cloth->StepSimulation(CSClothTest::FrameDt);
		++Frame;
	}
	TestTrue(TEXT("Released"), Rig.Cloth->IsReleased());
	CSClothTest::Step(Rig, 60);
	if (!Measure(TEXT("Particle readback expanded"))) return false;
	const double Expanded = MeanDistanceToAnchors();

	// 整段收回、没有下限：贴回锚点。
	CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReturn, 1.0f);
	CSClothTest::Step(Rig, 60);
	if (!Measure(TEXT("Particle readback returned"))) return false;
	const double Home = MeanDistanceToAnchors();

	// 下限 15 cm、推的比例 0：仍只拉不推，贴着的不动。
	CSClothTest::SetConstantCurve(Rig.Cloth->AnchorNearLength, 15.0f);
	Rig.Cloth->AnchorNearPush = 0.0f;
	CSClothTest::Step(Rig, 60);
	if (!Measure(TEXT("Particle readback floor without push"))) return false;
	const double FloorNoPush = MeanDistanceToAnchors();

	// 推的比例 1：双边，被顶到 15 cm 那一层上。
	Rig.Cloth->AnchorNearPush = 1.0f;
	CSClothTest::Step(Rig, 60);
	if (!Measure(TEXT("Particle readback floor with push"))) return false;
	const double FloorPushed = MeanDistanceToAnchors();
	const double DriftBefore = MeanOffsetX();

	// 近约束段的旋流 300 cm/s 沿 +X：粒子被推到那一层的 +X 一侧（收回段里普通旋流已经停了）。
	Rig.Cloth->NearSwirlSpeed = 300.0f;
	CSClothTest::Step(Rig, 60);
	if (!Measure(TEXT("Particle readback with the near swirl"))) return false;
	const double Drift = MeanOffsetX();
	const double FloorWithSwirl = MeanDistanceToAnchors();

	// 上限：不收回（绳全长 40 cm），下限 10、上限 2 × 下限 ⇒ 绳被夹到 20 cm。
	Rig.Cloth->NearSwirlSpeed = 0.0f;
	CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReturn, 0.0f);
	CSClothTest::SetConstantCurve(Rig.Cloth->AnchorNearLength, 10.0f);
	Rig.Cloth->AnchorNearCeiling = 2.0f;
	CSClothTest::Step(Rig, 60);
	if (!Measure(TEXT("Particle readback with the ceiling"))) return false;
	const double Ceiled = MeanDistanceToAnchors();

	AddInfo(FString::Printf(TEXT("Near phase: expanded %.2f cm, returned %.2f, floor 15 without push %.2f, with push %.2f; near swirl +X offset %.2f -> %.2f cm (distance %.2f); ceiling 2 x 10 cm on a 40 cm rope %.2f"),
		Expanded, Home, FloorNoPush, FloorPushed, DriftBefore, Drift, FloorWithSwirl, Ceiled));
	TestTrue(FString::Printf(TEXT("Expanded to the 40 cm rope (%.2f)"), Expanded), FMath::Abs(Expanded - 40.0) < 3.0);
	TestTrue(FString::Printf(TEXT("Without a floor the return brings the cloth home (%.2f)"), Home), Home < 2.0);
	TestTrue(FString::Printf(TEXT("A floor without push does not lift the cloth off its anchors (%.2f)"), FloorNoPush), FloorNoPush < 2.0);
	TestTrue(FString::Printf(TEXT("With push the floor holds the cloth at 15 cm (%.2f)"), FloorPushed), FMath::Abs(FloorPushed - 15.0) < 2.0);
	// 顶出来的方向跟着贴回去时残留的那点偏移走，不一定沿法线 —— 起点的 +X 偏移不是 0（实测 7.5 cm），只看推完以后是否到了那一侧。
	TestTrue(FString::Printf(TEXT("The near swirl pushes it to the +X side of that layer (%.2f -> %.2f cm)"), DriftBefore, Drift),
		Drift > 12.0 && Drift - DriftBefore > 3.0);
	TestTrue(FString::Printf(TEXT("and it stays on the 15 cm layer (%.2f)"), FloorWithSwirl), FMath::Abs(FloorWithSwirl - 15.0) < 2.0);
	TestTrue(FString::Printf(TEXT("The ceiling clamps a 40 cm rope to 2 x 10 cm (%.2f)"), Ceiled), FMath::Abs(Ceiled - 20.0) < 2.0);
	TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
	TestFalse(TEXT("Not halted"), Rig.Cloth->IsHalted());
	return true;
}

// -----------------------------------------------------------------------------
// 布的胀缩（Houdini attribwrangle3）：放开后边长 × lerp(1, 倍数, saturate(High + 1 − ReelIn))
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothRestScaleTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.ClothRestScale",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothRestScaleTest::RunTest(const FString& Parameters)
{
	// 一块不受力的水平布：左半 High = 0、右半 High = 1；绳、场、重力都关掉，胀大倍数固定 2、立刻生效。
	// ReelIn = 1 ⇒ 倍数 = lerp(1, 2, saturate(High))：右半边长到 2 倍、左半不变；ReelIn = 2 ⇒ 全部缩回原长。
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(20, 20), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
	FCSClothVertexBinding Binding;
	Binding.AnchorParams.SetNum(Grid.Positions.Num());
	for (int32 V = 0; V < Grid.Positions.Num(); ++V)
	{
		Binding.AnchorParams[V] = FVector4f(Grid.Positions[V].X > 0.0f ? 1.0f : 0.0f, 0.5f, 1.0f, 0.0f);
	}

	CSClothTest::FRig Rig;
	if (!CSClothTest::MakeRig(*this, Grid, [&Binding](UCSClothSimComponent& Cloth)
	{
		Cloth.SetVertexBinding(Binding);
		Cloth.Gravity = FVector::ZeroVector;
		Cloth.FieldDrag = 0.0f;
		Cloth.ReleaseDelay = 0.05f;
		Cloth.ReleaseVelocityScale = 0.0f;
		Cloth.AnchorMaxStiffness = 0.0f;                      // 绳关掉：只看布自己
		Cloth.bUseTethers = false;
		Cloth.ClothRestScaleRange = FVector2D(2.0, 2.0);
		Cloth.ClothRestScaleRampTime = 0.0f;
		CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);          // 不收回
		CSClothTest::SetConstantCurve(Cloth.AnchorReelIn, 1.0f);
	}, Rig)) return false;

	FCSClothSetupData Reference;
	FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
	Options.Binding = &Binding;
	if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;

	// 拉伸边的平均「当前长 / 原长」，只数两端 rest 位置都满足 Select 的边。
	auto MeanRatio = [&Reference](const TArray<FVector4f>& Particles, TFunctionRef<bool(float, float)> Select, int32& OutCount)
	{
		double Sum = 0.0;
		OutCount = 0;
		for (const FUintVector4& Constraint : Reference.Constraints)
		{
			if (Constraint.W != CS_CLOTH_CONSTRAINT_STRETCH) continue;
			if (!Select(Reference.RestPositions[Constraint.X].X, Reference.RestPositions[Constraint.Y].X)) continue;
			const float Rest = CSClothTest::RestLength(Constraint);
			if (Rest <= UE_KINDA_SMALL_NUMBER) continue;
			Sum += double(FVector3f::Dist(FVector3f(Particles[Constraint.X]), FVector3f(Particles[Constraint.Y]))) / double(Rest);
			++OutCount;
		}
		return OutCount > 0 ? Sum / OutCount : 0.0;
	};

	CSClothTest::Step(Rig, 90);
	TestTrue(TEXT("Released"), Rig.Cloth->IsReleased());
	TArray<FVector4f> Particles;
	if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
	int32 RightCount = 0;
	int32 LeftCount = 0;
	const double Right = MeanRatio(Particles, [](float A, float B) { return A > 20.0f && B > 20.0f; }, RightCount);
	const double Left = MeanRatio(Particles, [](float A, float B) { return A < -20.0f && B < -20.0f; }, LeftCount);
	AddInfo(FString::Printf(TEXT("ReelIn 1: edge length / rest = %.3f on the High 1 side (%d edges), %.3f on the High 0 side (%d edges)"),
		Right, RightCount, Left, LeftCount));
	TestTrue(FString::Printf(TEXT("High 1 edges grow to about twice their length (%.3f)"), Right), Right > 1.7 && Right < 2.1);
	TestTrue(FString::Printf(TEXT("High 0 edges keep their length (%.3f)"), Left), Left > 0.9 && Left < 1.15);

	CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReelIn, 2.0f);
	CSClothTest::Step(Rig, 90);
	if (!TestTrue(TEXT("Particle readback after reeling in"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	int32 AllCount = 0;
	const double All = MeanRatio(Particles, [](float, float) { return true; }, AllCount);
	AddInfo(FString::Printf(TEXT("ReelIn 2: edge length / rest = %.3f over %d edges"), All, AllCount));
	TestTrue(FString::Printf(TEXT("Reeling in shrinks every edge back to its rest length (%.3f)"), All), All > 0.9 && All < 1.1);
	TestFalse(TEXT("Not halted"), Rig.Cloth->IsHalted());
	return true;
}

// -----------------------------------------------------------------------------
// 圈开口那一刻留下拉长：之后原长再缩，布也停在那时的长度；收回段照样缩回原长；重置后重新记
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothRingOpenKeepsStretchTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.RingOpenKeepsStretch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothRingOpenKeepsStretchTest::RunTest(const FString& Parameters)
{
	// 同 ClothRestScale 的布：右半 High = 1，ReelIn = 1 时边长胀到 2 倍。放开后 1 s 记下拉长，再把 ReelIn 拧到 2（胀缩归零）：
	// 不留（Keep 0）就缩回原长，全留（1）停在 2 倍，留一半（0.5）停在 1.5 倍。之后收回段（AnchorReturn = 1）一律缩回原长。
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(20, 20), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
	FCSClothVertexBinding Binding;
	Binding.AnchorParams.SetNum(Grid.Positions.Num());
	for (int32 V = 0; V < Grid.Positions.Num(); ++V)
	{
		Binding.AnchorParams[V] = FVector4f(Grid.Positions[V].X > 0.0f ? 1.0f : 0.0f, 0.5f, 1.0f, 0.0f);
	}
	FCSClothSetupData Reference;
	FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
	Options.Binding = &Binding;
	if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
	// 右半（两端 rest x > 20 cm）拉伸边的平均「当前长 / 原长」。
	auto RightRatio = [&Reference](const TArray<FVector4f>& Particles)
	{
		double Sum = 0.0;
		int32 Count = 0;
		for (const FUintVector4& Constraint : Reference.Constraints)
		{
			if (Constraint.W != CS_CLOTH_CONSTRAINT_STRETCH) continue;
			if (Reference.RestPositions[Constraint.X].X <= 20.0f || Reference.RestPositions[Constraint.Y].X <= 20.0f) continue;
			const float Rest = CSClothTest::RestLength(Constraint);
			if (Rest <= UE_KINDA_SMALL_NUMBER) continue;
			Sum += double(FVector3f::Dist(FVector3f(Particles[Constraint.X]), FVector3f(Particles[Constraint.Y]))) / double(Rest);
			++Count;
		}
		return Count > 0 ? Sum / Count : 0.0;
	};

	struct FCase
	{
		float Keep;
		double Min;
		double Max;
	};
	const FCase Cases[] = { { 0.0f, 0.9, 1.1 }, { 1.0f, 1.75, 2.1 }, { 0.5f, 1.35, 1.65 } };
	for (const FCase& Case : Cases)
	{
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Grid, [&Binding, &Case](UCSClothSimComponent& Cloth)
		{
			Cloth.SetVertexBinding(Binding);
			Cloth.Gravity = FVector::ZeroVector;
			Cloth.FieldDrag = 0.0f;
			Cloth.ReleaseDelay = 0.05f;
			Cloth.ReleaseVelocityScale = 0.0f;
			Cloth.AnchorMaxStiffness = 0.0f;                      // 绳关掉：只看布自己的原长
			Cloth.AnchorReturnStiffness = 0.0f;
			Cloth.bUseTethers = false;
			Cloth.ClothRestScaleRange = FVector2D(2.0, 2.0);
			Cloth.ClothRestScaleRampTime = 0.0f;
			Cloth.GlueRingOpenTime = 1.0f;
			Cloth.RingOpenStretchKeep = Case.Keep;
			CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
			CSClothTest::SetConstantCurve(Cloth.AnchorReelIn, 1.0f);
		}, Rig)) return false;

		TArray<FVector4f> Particles;
		CSClothTest::Step(Rig, 90);   // 放开后约 1.45 s：右半胀到 2 倍，1 s 时记下
		if (!TestTrue(TEXT("Particle readback after growing"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		const double Grown = RightRatio(Particles);
		CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReelIn, 2.0f);
		CSClothTest::Step(Rig, 90);
		if (!TestTrue(TEXT("Particle readback after reeling in"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		const double Kept = RightRatio(Particles);
		CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReturn, 1.0f);
		CSClothTest::Step(Rig, 90);
		if (!TestTrue(TEXT("Particle readback after the return"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		const double Returned = RightRatio(Particles);
		AddInfo(FString::Printf(TEXT("Keep %.1f: High 1 edge length / rest = %.3f grown, %.3f after the inflation is reeled in, %.3f after the return"),
			Case.Keep, Grown, Kept, Returned));
		TestTrue(FString::Printf(TEXT("Keep %.1f: the High 1 side grows to about twice its length first (%.3f)"), Case.Keep, Grown), Grown > 1.75 && Grown < 2.1);
		TestTrue(FString::Printf(TEXT("Keep %.1f: after reeling in it stays at %.2f-%.2f (%.3f)"), Case.Keep, Case.Min, Case.Max, Kept),
			Kept > Case.Min && Kept < Case.Max);
		TestTrue(FString::Printf(TEXT("Keep %.1f: the return still shrinks it back to rest (%.3f)"), Case.Keep, Returned), Returned > 0.9 && Returned < 1.1);

		if (Case.Keep >= 1.0f)
		{
			// 重置 = 从头再放一次：上一轮记下的 2 倍要作废。这次一直不胀（ReelIn 2）、不收回，记下的就是 1 倍。
			CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReturn, 0.0f);
			TestTrue(TEXT("Reset to the rest pose"), Rig.Cloth->ResetToRestPose());
			CSClothTest::Step(Rig, 120);
			if (!TestTrue(TEXT("Particle readback after the reset"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
			const double AfterReset = RightRatio(Particles);
			AddInfo(FString::Printf(TEXT("After a reset without inflation: %.3f"), AfterReset));
			TestTrue(FString::Printf(TEXT("A reset forgets the stretch kept in the last run (%.3f)"), AfterReset), AfterReset > 0.9 && AfterReset < 1.1);
		}
		TestTrue(FString::Printf(TEXT("Keep %.1f: no NaN / Inf"), Case.Keep), CSClothTest::AllFinite(Particles));
		TestFalse(FString::Printf(TEXT("Keep %.1f: not halted"), Case.Keep), Rig.Cloth->IsHalted());
	}
	return true;
}

// -----------------------------------------------------------------------------
// 条带切成两截、用胶粘住：断开时刻之前两截不分开，之后各走各的
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothHalvesBreakTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.HalvesBreak",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothHalvesBreakTest::RunTest(const FString& Parameters)
{
	const double Size = 100.0;
	const FCSGpuMeshCPUData Grid = CSClothTest::VerticalGrid(50, Size);
	FCSClothBandSplitSettings Settings;
	Settings.bSplitHalves = true;
	FCSClothBandSplitResult Result;
	if (!TestTrue(TEXT("Split"), CSClothBandSplit::Split(Grid, Settings, { FVector(0.0, 0.0, Size) }, Result))) return false;
	const FCSClothVertexBinding& Binding = Result.Binding;
	TestTrue(FString::Printf(TEXT("Glue pairs on the half cuts (%d)"), Binding.GluePairs.Num()), Binding.GluePairs.Num() > 0);

	// 每对胶：两个顶点位置相同、焊接键不同（焊不回去）、放开正负号相反（分属两截）。
	int32 BadPairs = 0;
	for (const FIntPoint& Pair : Binding.GluePairs)
	{
		if (!Result.Mesh.Positions.IsValidIndex(Pair.X) || !Result.Mesh.Positions.IsValidIndex(Pair.Y)) { ++BadPairs; continue; }
		if (FVector3f::Dist(Result.Mesh.Positions[Pair.X], Result.Mesh.Positions[Pair.Y]) > 1e-3f) ++BadPairs;
		if (Binding.WeldKeys[Pair.X] == Binding.WeldKeys[Pair.Y]) ++BadPairs;
		if (Binding.AnchorParams[Pair.X].Z * Binding.AnchorParams[Pair.Y].Z >= 0.0f) ++BadPairs;
	}
	TestEqual(TEXT("Each glue pair joins two coincident vertices of opposite halves"), BadPairs, 0);

	FCSClothSetupData Reference;
	FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
	Options.Binding = &Binding;
	if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Result.Mesh, Options, Reference))) return false;
	TArray<FIntPoint> Glued;
	for (const FUintVector4& Constraint : Reference.Constraints)
	{
		if (Constraint.W == CS_CLOTH_CONSTRAINT_GLUE) Glued.Add(FIntPoint(int32(Constraint.X), int32(Constraint.Y)));
	}
	TestTrue(FString::Printf(TEXT("Setup turns the pairs into glue constraints (%d)"), Glued.Num()), Glued.Num() > 0 && Glued.Num() == Reference.NumGlue);
	if (Glued.IsEmpty()) return false;

	// 两截算同一块：胶两端的块随机数（AnchorParams.w）相同。各拿各的时，断开前一截的绳能比另一截硬到 8 倍，
	// 两截被往两边扯、切口合不上（2026-11-10 演示里实测裂开 46 cm）。
	if (TestTrue(TEXT("The split binding carries anchors"), Reference.HasAnchors()))
	{
		int32 SplitRandom = 0;
		for (const FIntPoint& Pair : Glued)
		{
			if (Reference.AnchorParams[Pair.X].W != Reference.AnchorParams[Pair.Y].W) ++SplitRandom;
		}
		TestEqual(TEXT("Both halves of a strip share one piece random"), SplitRandom, 0);
	}

	// 右边沿钉在宿主上，放开后宿主往 +X 走：伸到右边沿的条带，右半截被拖着走，左半截只靠胶跟上。场速度为 0、阻力很大，
	// 自由粒子没有惯性 —— 胶一断，左半截就停在原地。绳、胀缩、收回、放开的甩速都关掉，胶 0.5 s 断。
	// 两种求解器各跑一遍：Jacobi 走的是另一条路（胶不进平均、平均之后逐色解），演示用的就是它。
	auto GlueGap = [&Glued](const TArray<FVector4f>& Particles, double& OutMean, double& OutMax)
	{
		OutMean = 0.0;
		OutMax = 0.0;
		for (const FIntPoint& Pair : Glued)
		{
			const double Gap = FVector3f::Dist(FVector3f(Particles[Pair.X]), FVector3f(Particles[Pair.Y]));
			OutMean += Gap;
			OutMax = FMath::Max(OutMax, Gap);
		}
		OutMean /= Glued.Num();
	};
	const FBox RightEdge(FVector(49.0, -1.0, -1.0), FVector(51.0, 1.0, Size + 1.0));
	const TPair<const TCHAR*, ECSClothConstraintSolver> Solvers[] = {
		{ TEXT("Gauss-Seidel"), ECSClothConstraintSolver::ColoredGaussSeidel },
		{ TEXT("Jacobi"), ECSClothConstraintSolver::Jacobi },
	};
	for (const TPair<const TCHAR*, ECSClothConstraintSolver>& Solver : Solvers)
	{
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Result.Mesh, [&Binding, &RightEdge, &Solver](UCSClothSimComponent& Cloth)
		{
			Cloth.SetVertexBinding(Binding);
			CSClothTest::AddPinBoxes(Cloth, { RightEdge });
			Cloth.Solver = Solver.Value;
			Cloth.Gravity = FVector::ZeroVector;
			Cloth.FieldDrag = 300.0f;
			Cloth.SwirlSpeed = 0.0f;
			Cloth.OutwardSpeed = 0.0f;
			Cloth.ReleaseDelay = 0.05f;
			Cloth.ReleaseVelocityScale = 0.0f;
			Cloth.AnchorMaxStiffness = 0.0f;
			Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
			Cloth.GlueBreakTimeRange = FVector2D(0.5, 0.5);
			CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
		}, Rig)) return false;

		int32 Frame = 0;
		while (!Rig.Cloth->IsReleased() && Frame < 120)
		{
			Rig.Cloth->StepSimulation(CSClothTest::FrameDt);
			++Frame;
		}
		TestTrue(FString::Printf(TEXT("%s: released"), Solver.Key), Rig.Cloth->IsReleased());
		double HostX = 0.0;
		auto Drag = [&Rig, &HostX](int32 Frames)
		{
			for (int32 F = 0; F < Frames; ++F)
			{
				HostX += 1.5;
				Rig.Host->SetActorLocation(FVector(HostX, 0.0, 0.0));
				Rig.Cloth->StepSimulation(CSClothTest::FrameDt);
			}
		};
		Drag(15);   // 放开后约 0.25 s：胶还粘着，左半截被拖着走
		TArray<FVector4f> Particles;
		if (!TestTrue(TEXT("Particle readback before the break"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		double MeanBefore = 0.0, MaxBefore = 0.0;
		GlueGap(Particles, MeanBefore, MaxBefore);
		Drag(45);   // 放开后约 1 s：胶在 0.5 s 断了，左半截停下、右半截继续被拖走
		if (!TestTrue(TEXT("Particle readback after the break"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		double MeanAfter = 0.0, MaxAfter = 0.0;
		GlueGap(Particles, MeanAfter, MaxAfter);
		AddInfo(FString::Printf(TEXT("%s glue gap: before the break mean %.3f / max %.3f cm, after mean %.1f / max %.1f cm (%d pairs)"),
			Solver.Key, MeanBefore, MaxBefore, MeanAfter, MaxAfter, Glued.Num()));
		TestTrue(FString::Printf(TEXT("%s: the halves hold together before the break (max gap %.3f cm)"), Solver.Key, MaxBefore), MaxBefore < 2.0);
		TestTrue(FString::Printf(TEXT("%s: the halves come apart after the break (max gap %.1f cm, mean %.1f cm)"), Solver.Key, MaxAfter, MeanAfter),
			MaxAfter > 10.0 && MeanAfter > 2.0);
		TestTrue(FString::Printf(TEXT("%s: no NaN / Inf"), Solver.Key), CSClothTest::AllFinite(Particles));
		TestFalse(FString::Printf(TEXT("%s: not halted"), Solver.Key), Rig.Cloth->IsHalted());
	}
	return true;
}

// -----------------------------------------------------------------------------
// 闭合的圈先开一个口：先断的胶拿掉以后没有块再绕回自己，也没有块被扯成两半
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothRingsOpenEarlyTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.RingsOpenEarly",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSClothRingsOpenEarlyTest::RunTest(const FString& Parameters)
{
	// 一张网格卷成竖直的圆筒（半径 20 cm、高 40 cm，约 1 cm 一格、同示例的重网格；首尾两列重合、切分时焊成闭合的圈），
	// 起点撒满顶边一圈 ⇒ 条带是一圈圈水平的环，切两截后每个环有两条切口（u = 0.5 的两处）。边界没噪声时每条带都是完整的环；
	// 默认噪声会把一部分环掐断成开口的条带、留下孤岛，那些块不该先断。
	const double Radius = 20.0;
	const double Height = 40.0;
	FCSGpuMeshCPUData Cylinder;
	CSClothSetup::BuildGridSnapshot(FVector2D(2.0 * UE_DOUBLE_PI * Radius, Height), FIntPoint(126, 40), FTransform::Identity, false, Cylinder);
	float MinX = TNumericLimits<float>::Max(), MaxX = TNumericLimits<float>::Lowest();
	float MinY = TNumericLimits<float>::Max();
	for (const FVector3f& P : Cylinder.Positions)
	{
		MinX = FMath::Min(MinX, P.X);
		MaxX = FMath::Max(MaxX, P.X);
		MinY = FMath::Min(MinY, P.Y);
	}
	for (int32 V = 0; V < Cylinder.Positions.Num(); ++V)
	{
		const FVector3f Flat = Cylinder.Positions[V];
		const float Angle = 2.0f * UE_PI * (Flat.X - MinX) / (MaxX - MinX);
		Cylinder.Positions[V] = FVector3f(float(Radius) * FMath::Cos(Angle), float(Radius) * FMath::Sin(Angle), Flat.Y - MinY);
		if (Cylinder.Normals.IsValidIndex(V)) Cylinder.Normals[V] = FVector3f(FMath::Cos(Angle), FMath::Sin(Angle), 0.0f);
	}
	TArray<FVector> Seeds;
	for (int32 K = 0; K < 24; ++K)
	{
		const double Angle = 2.0 * UE_DOUBLE_PI * K / 24.0;
		Seeds.Add(FVector(Radius * FMath::Cos(Angle), Radius * FMath::Sin(Angle), Height));
	}

	struct FCase
	{
		const TCHAR* Label;
		float Noise;
		bool bCleanBands;
		float RingCutSpan;
	};
	const float DefaultSpan = FCSClothBandSplitSettings().RingCutSpan;
	const FCase Cases[] = {
		{ TEXT("clean bands"), 0.0f, true, DefaultSpan },
		{ TEXT("noisy bands"), FCSClothBandSplitSettings().BoundaryNoise, false, DefaultSpan },
		{ TEXT("straight ring cuts"), 0.0f, true, 0.0f },
	};
	for (const FCase& Case : Cases)
	{
		FCSClothBandSplitSettings Settings;
		Settings.bSplitHalves = true;
		Settings.bDoubleSided = false;
		Settings.BoundaryNoise = Case.Noise;
		Settings.RingCutSpan = Case.RingCutSpan;
		FCSClothBandSplitResult Result;
		if (!TestTrue(FString::Printf(TEXT("%s: split the cylinder"), Case.Label), CSClothBandSplit::Split(Cylinder, Settings, Seeds, Result))) return false;
		const FCSClothVertexBinding& Binding = Result.Binding;
		if (!TestEqual(FString::Printf(TEXT("%s: one early flag per glue pair"), Case.Label), Binding.GlueEarly.Num(), Binding.GluePairs.Num())) return false;

		// setup 怎么焊这里就怎么焊：同一焊接键、同一位置的顶点（UV 缝副本）是一个粒子。边 = 三角边 + 胶（标着先断没有）。
		const FCSGpuMeshCPUData& Mesh = Result.Mesh;
		TMap<FString, int32> WeldedOf;
		TArray<int32> Welded;
		TArray<double> WeldedAngle;
		TArray<int32> WeldedPiece;
		Welded.SetNumUninitialized(Mesh.Positions.Num());
		for (int32 V = 0; V < Mesh.Positions.Num(); ++V)
		{
			const FVector3f& P = Mesh.Positions[V];
			const FString Key = FString::Printf(TEXT("%u|%.3f|%.3f|%.3f"), Binding.WeldKeys[V], P.X, P.Y, P.Z);
			if (const int32* Found = WeldedOf.Find(Key)) { Welded[V] = *Found; continue; }
			Welded[V] = WeldedAngle.Add(FMath::Atan2(double(P.Y), double(P.X)));
			WeldedPiece.Add(Result.PieceIds[V] / 2);   // 两截共用一块（块号 * 2 + 截）
			WeldedOf.Add(Key, Welded[V]);
		}
		const int32 NumWelded = WeldedAngle.Num();
		TArray<TArray<FIntPoint>> Adjacent;   // (邻居, 1 = 先断的胶)
		Adjacent.SetNum(NumWelded);
		auto Link = [&Adjacent](int32 A, int32 B, int32 bEarly)
		{
			if (A == B) return;
			Adjacent[A].AddUnique(FIntPoint(B, bEarly));
			Adjacent[B].AddUnique(FIntPoint(A, bEarly));
		};
		for (int32 Index = 0; Index < Mesh.Indices.Num(); Index += 3)
		{
			for (int32 K = 0; K < 3; ++K) Link(Welded[Mesh.Indices[Index + K]], Welded[Mesh.Indices[Index + (K + 1) % 3]], 0);
		}
		for (int32 G = 0; G < Binding.GluePairs.Num(); ++G)
		{
			Link(Welded[Binding.GluePairs[G].X], Welded[Binding.GluePairs[G].Y], Binding.GlueEarly[G] ? 1 : 0);
		}

		// 每块走一遍：连通分量数，以及有没有一圈绕着圆筒的轴（沿边累加角度回到同一个粒子时差了一整圈）。
		struct FPieceWalk
		{
			int32 Components = 0;
			bool bWinds = false;
		};
		auto Walk = [&](bool bWithEarly)
		{
			TMap<int32, FPieceWalk> Pieces;
			TArray<double> Unwrapped;
			Unwrapped.Init(TNumericLimits<double>::Max(), NumWelded);
			TArray<int32> Queue;
			for (int32 Start = 0; Start < NumWelded; ++Start)
			{
				if (Unwrapped[Start] != TNumericLimits<double>::Max()) continue;
				FPieceWalk& Piece = Pieces.FindOrAdd(WeldedPiece[Start]);
				++Piece.Components;
				Unwrapped[Start] = WeldedAngle[Start];
				Queue.Reset();
				Queue.Add(Start);
				for (int32 Head = 0; Head < Queue.Num(); ++Head)
				{
					const int32 A = Queue[Head];
					for (const FIntPoint& Edge : Adjacent[A])
					{
						if (Edge.Y != 0 && !bWithEarly) continue;
						const int32 B = Edge.X;
						const double Expected = Unwrapped[A] + FMath::UnwindRadians(WeldedAngle[B] - WeldedAngle[A]);
						if (Unwrapped[B] == TNumericLimits<double>::Max())
						{
							Unwrapped[B] = Expected;
							Queue.Add(B);
						}
						else if (FMath::Abs(Unwrapped[B] - Expected) > UE_DOUBLE_PI)
						{
							Piece.bWinds = true;
						}
					}
				}
			}
			return Pieces;
		};
		const TMap<int32, FPieceWalk> AllGlue = Walk(true);
		const TMap<int32, FPieceWalk> LateGlue = Walk(false);
		int32 Rings = 0, Unglued = 0, Torn = 0, StillClosed = 0;
		for (const TPair<int32, FPieceWalk>& Piece : AllGlue)
		{
			const FPieceWalk& Late = LateGlue.FindChecked(Piece.Key);
			if (Piece.Value.bWinds) ++Rings;
			if (Piece.Value.Components != 1) ++Unglued;
			if (Late.Components != 1) ++Torn;
			if (Late.bWinds) ++StillClosed;
		}
		int32 EarlyGlue = 0;
		for (const uint8 Early : Binding.GlueEarly) EarlyGlue += Early;
		AddInfo(FString::Printf(TEXT("%s: %d bands, %d pieces, %d rings, %d seams open early (%d of %d glue pairs)"), Case.Label,
			Result.NumBands, AllGlue.Num(), Rings, Result.NumRingOpenings, EarlyGlue, Binding.GluePairs.Num()));
		TestEqual(FString::Printf(TEXT("%s: glue holds every piece together"), Case.Label), Unglued, 0);
		TestEqual(FString::Printf(TEXT("%s: no ring stays closed once the early seams break"), Case.Label), StillClosed, 0);
		TestEqual(FString::Printf(TEXT("%s: no piece falls apart when they break"), Case.Label), Torn, 0);
		TestTrue(FString::Printf(TEXT("%s: NumRingOpenings covers every ring"), Case.Label),
			Result.NumRingOpenings >= Rings && EarlyGlue >= Result.NumRingOpenings);
		if (Case.bCleanBands)
		{
			TestEqual(FString::Printf(TEXT("%s: every band is a ring"), Case.Label), Rings, Result.NumBands);
			TestEqual(FString::Printf(TEXT("%s: exactly one opening per ring"), Case.Label), Result.NumRingOpenings, Rings);

			// 切口的形状：每个环先断的那条从带的一条边界斜到另一条、沿环横跨 RingCutSpan 的一周（角度与高度强相关）；
			// 后断的那条是直切（角度几乎不变）。RingCutSpan = 0 时先断的那条也是直切。
			struct FSeamPoints
			{
				TArray<FVector3f> Early;
				TArray<FVector3f> Late;
				float MinZ = TNumericLimits<float>::Max();
				float MaxZ = TNumericLimits<float>::Lowest();
			};
			TMap<int32, FSeamPoints> PieceSeams;
			for (int32 V = 0; V < Mesh.Positions.Num(); ++V)
			{
				FSeamPoints& Piece = PieceSeams.FindOrAdd(Result.PieceIds[V] / 2);
				Piece.MinZ = FMath::Min(Piece.MinZ, Mesh.Positions[V].Z);
				Piece.MaxZ = FMath::Max(Piece.MaxZ, Mesh.Positions[V].Z);
			}
			for (int32 G = 0; G < Binding.GluePairs.Num(); ++G)
			{
				const int32 V = Binding.GluePairs[G].X;
				FSeamPoints& Piece = PieceSeams.FindOrAdd(Result.PieceIds[V] / 2);
				(Binding.GlueEarly[G] ? Piece.Early : Piece.Late).Add(Mesh.Positions[V]);
			}
			// 一组点绕圆筒轴的角度，按它们的圆周平均展开到 (−π, π]。
			auto Unwrapped = [](const TArray<FVector3f>& Points)
			{
				double SumCos = 0.0, SumSin = 0.0;
				for (const FVector3f& P : Points)
				{
					const double Angle = FMath::Atan2(double(P.Y), double(P.X));
					SumCos += FMath::Cos(Angle);
					SumSin += FMath::Sin(Angle);
				}
				const double Mean = FMath::Atan2(SumSin, SumCos);
				TArray<double> Angles;
				for (const FVector3f& P : Points) Angles.Add(FMath::UnwindRadians(FMath::Atan2(double(P.Y), double(P.X)) - Mean));
				return Angles;
			};
			auto SpanDegrees = [](const TArray<double>& Angles)
			{
				if (Angles.IsEmpty()) return 0.0;
				double Lo = Angles[0], Hi = Angles[0];
				for (const double A : Angles) { Lo = FMath::Min(Lo, A); Hi = FMath::Max(Hi, A); }
				return FMath::RadiansToDegrees(Hi - Lo);
			};
			const double TargetDegrees = 360.0 * Case.RingCutSpan;
			int32 GoodEarly = 0, StraightLate = 0;
			double MinSpan = 360.0, MaxSpan = 0.0, MinCorrelation = 1.0, MinAcross = 1.0, MinEndRise = 1.0;
			for (const TPair<int32, FSeamPoints>& Piece : PieceSeams)
			{
				const FSeamPoints& Seam = Piece.Value;
				if (Seam.Early.IsEmpty()) continue;
				const TArray<double> Angles = Unwrapped(Seam.Early);
				const double Span = SpanDegrees(Angles);
				double MeanA = 0.0, MeanZ = 0.0;
				float LoZ = TNumericLimits<float>::Max(), HiZ = TNumericLimits<float>::Lowest();
				for (int32 K = 0; K < Angles.Num(); ++K)
				{
					MeanA += Angles[K];
					MeanZ += Seam.Early[K].Z;
					LoZ = FMath::Min(LoZ, Seam.Early[K].Z);
					HiZ = FMath::Max(HiZ, Seam.Early[K].Z);
				}
				MeanA /= Angles.Num();
				MeanZ /= Angles.Num();
				double Saz = 0.0, Saa = 0.0, Szz = 0.0;
				for (int32 K = 0; K < Angles.Num(); ++K)
				{
					const double DA = Angles[K] - MeanA;
					const double DZ = Seam.Early[K].Z - MeanZ;
					Saz += DA * DZ;
					Saa += DA * DA;
					Szz += DZ * DZ;
				}
				const double Correlation = (Saa > 0.0 && Szz > 0.0) ? FMath::Abs(Saz / FMath::Sqrt(Saa * Szz)) : 0.0;
				const double Across = (HiZ - LoZ) / FMath::Max(Seam.MaxZ - Seam.MinZ, 1e-3f);
				// 斜：按角度排序后，最前三分之一与最后三分之一的平均高度相差超过 35% 条带高 —— 切口从带的一条边界走到另一条
				// （阶梯两头的平均理想是 2/3，1 cm 网格上最差的一条带是 50%；直切只有 20% 上下，靠角度范围拦下）。
				TArray<FVector2D> ByAngle;
				for (int32 K = 0; K < Angles.Num(); ++K) ByAngle.Add(FVector2D(Angles[K], Seam.Early[K].Z));
				ByAngle.Sort([](const FVector2D& A, const FVector2D& B) { return A.X < B.X; });
				const int32 Third = FMath::Max(ByAngle.Num() / 3, 1);
				double HeadZ = 0.0, TailZ = 0.0;
				for (int32 K = 0; K < Third; ++K)
				{
					HeadZ += ByAngle[K].Y;
					TailZ += ByAngle[ByAngle.Num() - 1 - K].Y;
				}
				const double EndRise = FMath::Abs(TailZ - HeadZ) / Third / FMath::Max(Seam.MaxZ - Seam.MinZ, 1e-3f);
				MinEndRise = FMath::Min(MinEndRise, EndRise);
				MinSpan = FMath::Min(MinSpan, Span);
				MaxSpan = FMath::Max(MaxSpan, Span);
				MinCorrelation = FMath::Min(MinCorrelation, Correlation);
				MinAcross = FMath::Min(MinAcross, Across);
				const bool bGood = Case.RingCutSpan > 0.0f
					? (FMath::Abs(Span - TargetDegrees) < 0.25 * TargetDegrees && EndRise > 0.35 && Across > 0.6)
					: Span < 30.0;
				if (bGood) ++GoodEarly;
				else
				{
					FString Points;
					for (const FVector2D& P : ByAngle) Points += FString::Printf(TEXT(" %.0f:%.1f"), FMath::RadiansToDegrees(P.X), P.Y);
					AddInfo(FString::Printf(TEXT("%s: ring at z %.1f-%.1f: early cut spans %.0f deg, ends differ by %.0f%% of the band height, covers %.0f%% (%d glue pairs; deg:z%s)"),
						Case.Label, Seam.MinZ, Seam.MaxZ, Span, 100.0 * EndRise, 100.0 * Across, Seam.Early.Num(), *Points));
				}
				if (!Seam.Late.IsEmpty() && SpanDegrees(Unwrapped(Seam.Late)) < 30.0) ++StraightLate;
			}
			AddInfo(FString::Printf(TEXT("%s: early cuts span %.0f-%.0f deg around the ring (target %.0f), their ends differ by >= %.0f%% of the band height, angle/height correlation >= %.2f, cover >= %.0f%% of the band height"),
				Case.Label, MinSpan, MaxSpan, TargetDegrees, 100.0 * MinEndRise, MinCorrelation, 100.0 * MinAcross));
			TestEqual(Case.RingCutSpan > 0.0f
				? FString::Printf(TEXT("%s: every ring opens along a slanted cut across the band spanning %.0f deg"), Case.Label, TargetDegrees)
				: FString::Printf(TEXT("%s: every ring opens along a straight cut"), Case.Label), GoodEarly, Rings);
			TestEqual(FString::Printf(TEXT("%s: the cut that breaks later stays straight"), Case.Label), StraightLate, Rings);
		}
		else
		{
			TestTrue(FString::Printf(TEXT("%s: noise leaves some rings closed (%d)"), Case.Label, Rings), Rings >= 3);
			TestTrue(FString::Printf(TEXT("%s: and breaks some strips open (%d pieces)"), Case.Label, AllGlue.Num()), AllGlue.Num() > Rings);
		}
	}
	return true;
}

// -----------------------------------------------------------------------------
// 收回时只从一端拽：被拽的那端先回到锚点，另一端还留在外面、被布拖着
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothReturnTowTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.ReturnTowsOneEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothReturnTowTest::RunTest(const FString& Parameters)
{
	// 水平的一条带（100 × 10 cm，法线 +Z），每个顶点一个锚点，条带坐标沿 X：S = 0 在 −X 端、1 在 +X 端。先用 20 cm 的硬绳
	// 把整条推开 20 cm（同 AnchorsFollowAndRelease），再停在收回进度 0.5、延后比例 0.6：被拽那端的进度 = 1（绳长 0、回到锚点），
	// 另一端 = 0（绳长仍 20 cm、只拉不推，留在外面）；不按条带延后时整条都在 10 cm。
	// 正号 = −X 端在旋流上游，SwirlUpstream 先拽它；负号时先拽 +X 端。
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 10.0), FIntPoint(20, 2), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
	float MinX = TNumericLimits<float>::Max(), MaxX = TNumericLimits<float>::Lowest();
	for (const FVector3f& P : Grid.Positions)
	{
		MinX = FMath::Min(MinX, P.X);
		MaxX = FMath::Max(MaxX, P.X);
	}

	for (const float Sign : { 1.0f, -1.0f })
	{
		FCSClothVertexBinding Binding;
		Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
		Binding.StripCoords.SetNumUninitialized(Grid.Positions.Num());
		for (int32 V = 0; V < Grid.Positions.Num(); ++V)
		{
			Binding.StripCoords[V] = (1.0f + (Grid.Positions[V].X - MinX) / (MaxX - MinX)) * Sign;
		}

		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Grid, [&Binding](UCSClothSimComponent& Cloth)
		{
			Cloth.SetVertexBinding(Binding);
			Cloth.Gravity = FVector::ZeroVector;
			Cloth.FieldDrag = 0.0f;
			Cloth.ReleaseDelay = 0.25f;
			Cloth.ReleaseVelocityScale = 0.0f;
			Cloth.AnchorRestLengthRange = FVector2D(20.0, 20.0);
			Cloth.AnchorMaxStiffness = 1000.0f;
			Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
			Cloth.AnchorStrengthVariation = 1.0f;
			Cloth.AnchorReturnSpeedVariation = 1.0f;
			Cloth.ReturnTowDelay = 0.6f;
			Cloth.ReturnTowEnd = ECSClothReturnTowEnd::SwirlUpstream;
			CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
			CSClothTest::SetConstantCurve(Cloth.AnchorStiffnessFade, 0.0f);
			CSClothTest::SetConstantCurve(Cloth.AnchorReelIn, 1.0f);
		}, Rig)) return false;

		FCSClothSetupData Reference;
		FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
		Options.Binding = &Binding;
		if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
		TestTrue(TEXT("The strip coordinate reaches the particles"), Reference.FieldDirs.Num() == Reference.NumParticles
			&& Reference.FieldDirs.Num() > 0 && FMath::Abs(Reference.FieldDirs[0].W) >= 1.0f);

		CSClothTest::Step(Rig, 130);   // 放开、被绳推开 20 cm
		CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReturn, 0.5f);
		CSClothTest::Step(Rig, 60);
		TArray<FVector4f> Particles;
		if (!TestTrue(TEXT("Particle readback during the return"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;

		// 按「离被拽那端的位置」分两头量离锚点的平均距离（宿主没动，锚点就是 rest 位置）。
		double Near = 0.0, Far = 0.0;
		int32 NearCount = 0, FarCount = 0;
		for (int32 P = 0; P < Particles.Num(); ++P)
		{
			const float S = FMath::Abs(Reference.FieldDirs[P].W) - 1.0f;
			const float T = Sign > 0.0f ? S : 1.0f - S;
			const double Distance = FVector3f::Dist(FVector3f(Particles[P]), FVector3f(Reference.RestPositions[P]));
			if (T < 0.2f) { Near += Distance; ++NearCount; }
			if (T > 0.8f) { Far += Distance; ++FarCount; }
		}
		Near /= FMath::Max(NearCount, 1);
		Far /= FMath::Max(FarCount, 1);
		AddInfo(FString::Printf(TEXT("Sign %+.0f: pulled end %.2f cm from its anchors, far end %.2f cm"), Sign, Near, Far));
		TestTrue(FString::Printf(TEXT("Sign %+.0f: the pulled end is home (%.2f cm)"), Sign, Near), Near < 2.0);
		TestTrue(FString::Printf(TEXT("Sign %+.0f: the far end is still out (%.2f cm)"), Sign, Far), Far > 8.0);
		TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
		TestFalse(TEXT("Not halted"), Rig.Cloth->IsHalted());
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothParallelSkinningTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.ParallelSkinning",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSClothParallelSkinningTest::RunTest(const FString& Parameters)
{
	// 并行蒙皮与引擎的 ComputeSkinnedPositions 逐顶点一致。参考姿态下每根骨的 RefToLocal 都 ≈ 单位阵，骨骼映射错了
	// 也看不出来：给每根骨一个各不相同的刚体变换（RefToLocal = 参考姿态的逆 × 这根骨的「当前」变换）再比。
	USkeletalMesh* Mannequin = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!Mannequin)
	{
		AddWarning(TEXT("The engine tutorial mannequin is missing; skipped."));
		return true;
	}
	const FSkeletalMeshLODRenderData& LOD = Mannequin->GetResourceForRendering()->LODRenderData[0];
	const FSkinWeightVertexBuffer& Weights = *LOD.GetSkinWeightVertexBuffer();
	const FPositionVertexBuffer& RefPositions = LOD.StaticVertexBuffers.PositionVertexBuffer;
	if (!RefPositions.GetVertexData() || !Weights.GetNeedsCPUAccess())
	{
		AddWarning(TEXT("The mannequin has no CPU copy of its LOD 0 vertices; skipped."));
		return true;
	}

	const TArray<FMatrix44f>& RefBasesInv = Mannequin->GetRefBasesInvMatrix();
	TArray<FMatrix44f> RefToLocals;
	RefToLocals.SetNumUninitialized(RefBasesInv.Num());
	for (int32 Bone = 0; Bone < RefBasesInv.Num(); ++Bone)
	{
		const FTransform Pose(FRotator(17.0 * Bone, 29.0 * Bone, 11.0 * Bone), FVector(3.0 * Bone, -2.0 * Bone, 1.5 * Bone));
		RefToLocals[Bone] = RefBasesInv[Bone] * FMatrix44f(Pose.ToMatrixWithScale());
	}

	// 引擎那份只从组件上取资产（判空、主姿态组件）：一个没注册的组件就够。
	USkeletalMeshComponent* Body = NewObject<USkeletalMeshComponent>(GetTransientPackage());
	Body->SetSkeletalMeshAsset(Mannequin);
	TArray<FVector3f> Engine, Parallel;
	const double EngineStart = FPlatformTime::Seconds();
	USkinnedMeshComponent::ComputeSkinnedPositions(Body, Engine, RefToLocals, LOD, Weights);
	const double ParallelStart = FPlatformTime::Seconds();
	CSClothSkinning::ComputeSkinnedPositions(LOD, Weights, RefToLocals, Parallel);
	const double ParallelEnd = FPlatformTime::Seconds();
	AddInfo(FString::Printf(TEXT("%d vertices: engine %.2f ms, parallel %.2f ms"), Engine.Num(),
		(ParallelStart - EngineStart) * 1e3, (ParallelEnd - ParallelStart) * 1e3));
	if (!TestEqual(TEXT("One position per LOD 0 vertex"), Parallel.Num(), Engine.Num())) return false;

	double Worst = 0.0;
	double Moved = 0.0;
	int32 Identical = 0;
	for (int32 Vertex = 0; Vertex < Engine.Num(); ++Vertex)
	{
		Worst = FMath::Max(Worst, double(FVector3f::Dist(Parallel[Vertex], Engine[Vertex])));
		Moved = FMath::Max(Moved, double(FVector3f::Dist(Engine[Vertex], RefPositions.VertexPosition(uint32(Vertex)))));
		Identical += Parallel[Vertex] == Engine[Vertex] ? 1 : 0;
	}
	AddInfo(FString::Printf(TEXT("%d of %d positions bit-identical"), Identical, Engine.Num()));
	TestTrue(FString::Printf(TEXT("The test pose moves the vertices (up to %.0f cm)"), Moved), Moved > 10.0);
	// /fp:fast 下两边可能一边并成 FMA 一边没有：差在末位，不要求逐位相同。
	TestTrue(FString::Printf(TEXT("Parallel skinning matches the engine per vertex (worst %.6f cm)"), Worst), Worst < 1e-3);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothRemeshBindTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.RemeshAndBind",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSClothRemeshBindTest::RunTest(const FString& Parameters)
{
	// Houdini 的链：remesh2 均匀重网格 → 切条带 → xyzdist / primuv 绑回原网格。100 cm 见方、2 cm 一格的竖网格（2601 点）
	// 重网格到 4 cm：点数降到约四分之一；在平面上，锚点按原网格的三角插回来应与顶点重合，UV 按同一组重心插值也应精确
	// （网格的 UV 是位置的仿射函数：u = x / Size + 0.5，v = 1 − z / Size）。
	const double Size = 100.0;
	const FCSGpuMeshCPUData Grid = CSClothTest::VerticalGrid(50, Size);
	FCSGpuMeshCPUData Remeshed;
	if (!TestTrue(TEXT("Remesh"), CSClothBandSplit::Remesh(Grid, 4.0f, Remeshed))) return false;
	TArray<double> Edges;
	for (int32 Index = 0; Index + 2 < Remeshed.Indices.Num(); Index += 3)
	{
		for (int32 Corner = 0; Corner < 3; ++Corner)
		{
			Edges.Add(FVector3f::Dist(Remeshed.Positions[Remeshed.Indices[Index + Corner]], Remeshed.Positions[Remeshed.Indices[Index + (Corner + 1) % 3]]));
		}
	}
	Edges.Sort();
	const double MedianEdge = Edges.IsEmpty() ? 0.0 : Edges[Edges.Num() / 2];
	double OffPlane = 0.0;
	for (const FVector3f& P : Remeshed.Positions) OffPlane = FMath::Max(OffPlane, double(FMath::Abs(P.Y)));
	TestTrue(FString::Printf(TEXT("Remeshing coarsens the grid (%d -> %d vertices)"), Grid.Positions.Num(), Remeshed.Positions.Num()),
		Remeshed.Positions.Num() < Grid.Positions.Num() / 2);
	TestTrue(FString::Printf(TEXT("Edges come out near the target (median %.2f cm, want 4)"), MedianEdge), MedianEdge > 3.0 && MedianEdge < 5.0);
	TestTrue(FString::Printf(TEXT("The remeshed surface stays on the source plane (worst %.5f cm)"), OffPlane), OffPlane < 1e-3);

	FCSClothBandSplitResult Result;
	if (!TestTrue(TEXT("Split the remeshed grid"), CSClothBandSplit::Split(Remeshed, FCSClothBandSplitSettings(), { FVector(0.0, 0.0, Size) }, Result))) return false;
	TestTrue(FString::Printf(TEXT("About the same bands as the fine grid (%d)"), Result.NumBands), Result.NumBands >= 22 && Result.NumBands <= 30);
	if (!TestTrue(TEXT("Bind back to the source grid"), CSClothBandSplit::BindToSurface(Grid, Result.Mesh, Result.Binding))) return false;

	double WorstAnchor = 0.0;
	double WorstUV = 0.0;
	int32 BadSources = 0;
	for (int32 Vertex = 0; Vertex < Result.Mesh.Positions.Num(); ++Vertex)
	{
		const FIntVector Sources = Result.Binding.AnchorSources[Vertex];
		if (!Grid.Positions.IsValidIndex(Sources.X) || !Grid.Positions.IsValidIndex(Sources.Y) || !Grid.Positions.IsValidIndex(Sources.Z))
		{
			++BadSources;
			continue;
		}
		const FVector3f P = Result.Mesh.Positions[Vertex];
		WorstAnchor = FMath::Max(WorstAnchor, double(FVector3f::Dist(CSClothTest::AnchorOf(Result.Binding, Vertex, Grid.Positions), P)));
		const FVector2f Expected(P.X / float(Size) + 0.5f, 1.0f - P.Z / float(Size));
		WorstUV = FMath::Max(WorstUV, double(FVector2f::Distance(Result.Mesh.TexCoords()[Vertex], Expected)));
	}
	TestEqual(TEXT("Every anchor names three source vertices"), BadSources, 0);
	TestTrue(FString::Printf(TEXT("Anchors land on their vertices (worst %.5f cm)"), WorstAnchor), WorstAnchor < 1e-3);
	TestTrue(FString::Printf(TEXT("UVs are interpolated from the source grid (worst %.6f)"), WorstUV), WorstUV < 1e-4);
	TestEqual(TEXT("One material slot per triangle"), Result.Mesh.TriangleMaterialSlots.Num(), Result.Mesh.Indices.Num() / 3);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothSplitActorTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.SplitActor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothSplitActorTest::RunTest(const FString& Parameters)
{
	// 引擎自带的 UE4 小白人（教程资产）：骨骼网格 → CPU 蒙皮快照 → 切分 → setup → 跟随 → 放开，整条链。
	USkeletalMesh* Mannequin = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!Mannequin)
	{
		AddWarning(TEXT("The engine tutorial mannequin is missing; skipped."));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("Editor test world"), World)) return false;
	ACSClothSplitActor* Actor = World->SpawnActor<ACSClothSplitActor>();
	if (!TestNotNull(TEXT("Split actor"), Actor)) return false;
	Actor->LoopPeriod = 0.0f;
	Actor->RemeshEdgeLength = 0.0f;   // 直接切 LOD 0：下面的块数、钉点与包围盒判据都按原网格写的
	Actor->ClothComponent->bSimulate = false;
	Actor->ClothComponent->ReleaseDelay = 0.2f;
	Actor->Body->SetSkeletalMeshAsset(Mannequin);
	Actor->Restart();

	UCSClothSimComponent* Cloth = Actor->ClothComponent;
	if (!TestTrue(TEXT("The split cloth is simulating"), Cloth->IsSimulationReady())) return false;
	const UCSClothSimComponent::FSetupStats& Stats = Cloth->GetSetupStats();
	AddInfo(FString::Printf(TEXT("%d bands, %d pieces, %d particles, %d anchored"), Actor->GetNumBands(), Actor->GetNumPieces(),
		Stats.NumParticles, Stats.NumAnchored));
	TestTrue(TEXT("The body is cut into many pieces"), Actor->GetNumPieces() > 20);
	// 不属于任何三角的顶点（小白人有十来个）没有质量，setup 把它们钉在宿主上；其余全挂锚点。
	TestEqual(TEXT("Every cloth particle is anchored to the body"), Stats.NumAnchored + Stats.NumPinned, Stats.NumParticles);
	TestTrue(TEXT("Only a handful of stray vertices are pinned"), Stats.NumPinned < Stats.NumParticles / 100);
	TestFalse(TEXT("The skeletal body is hidden; the cloth draws the character"), Actor->Body->IsVisible());

	// 放开前：不放动画就是参考姿态，蒙皮位置 = LOD 0 的原始顶点 —— 粒子的包围盒应与它们的包围盒重合
	// （组件的 Bounds 不行：那是物理资产给的，T 姿态的指尖在它外面）。容差 1.5 cm：切口穿过指尖这种尖处时，
	// 切口平滑把尖上的点往里收（Houdini 的 attribblur 同样如此），实测最多约 1.2 cm。
	for (int32 Frame = 0; Frame < 6; ++Frame)
	{
		Actor->Tick(CSClothTest::FrameDt);
		Cloth->StepSimulation(CSClothTest::FrameDt);
	}
	TArray<FVector4f> Particles;
	if (!TestTrue(TEXT("Particle readback"), Cloth->ReadbackParticlesSync(Particles))) return false;
	FBox Following(ForceInit);
	for (const FVector4f& P : Particles) Following += FVector(P.X, P.Y, P.Z);
	const FPositionVertexBuffer& RefPositions = Mannequin->GetResourceForRendering()->LODRenderData[0].StaticVertexBuffers.PositionVertexBuffer;
	FBox RefPose(ForceInit);
	for (uint32 Vertex = 0; Vertex < RefPositions.GetNumVertices(); ++Vertex) RefPose += FVector(RefPositions.VertexPosition(Vertex));
	RefPose = RefPose.TransformBy(Actor->Body->GetComponentTransform());
	TestTrue(FString::Printf(TEXT("Before release the cloth is the body (cloth %s, reference pose %s)"), *Following.ToString(), *RefPose.ToString()),
		Following.Min.Equals(RefPose.Min, 1.5) && Following.Max.Equals(RefPose.Max, 1.5));

	// 放开后：条带离开身体（默认曲线：前 0.24 s 绳不起作用，旋流把它们带走），全程有限、不停摆。
	for (int32 Frame = 0; Frame < 60; ++Frame)
	{
		Actor->Tick(CSClothTest::FrameDt);
		Cloth->StepSimulation(CSClothTest::FrameDt);
	}
	TestTrue(TEXT("Released"), Cloth->IsReleased());
	if (!TestTrue(TEXT("Particle readback after release"), Cloth->ReadbackParticlesSync(Particles))) return false;
	TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
	TestFalse(TEXT("Not halted"), Cloth->IsHalted());
	FBox Released(ForceInit);
	for (const FVector4f& P : Particles) Released += FVector(P.X, P.Y, P.Z);
	TestTrue(FString::Printf(TEXT("The strips leave the body (extent %.0f -> %.0f cm)"), Following.GetExtent().Size(), Released.GetExtent().Size()),
		Released.GetExtent().Size() > Following.GetExtent().Size() * 1.1);

	// 重播（LoopPeriod 到点）：沿用切好的布，不重新切分、不重新 setup —— 同一张网格、同样的块数，模拟帧数接着涨
	// （重新 setup 会换一份 GPU 状态，从 0 数起）；布回到身体上，过了 ReleaseDelay 再放开一次。
	UCSMesh* const MeshBefore = Actor->GetClothMesh();
	const int32 PiecesBefore = Actor->GetNumPieces();
	const int32 FramesBefore = Cloth->GetSimulatedFrameCount();
	Actor->LoopPeriod = 1.0f;   // 已经跑了 66 帧 ≈ 1.1 s：下一次 Tick 就到点
	for (int32 Frame = 0; Frame < 6; ++Frame)
	{
		Actor->Tick(CSClothTest::FrameDt);
		Cloth->StepSimulation(CSClothTest::FrameDt);
	}
	TestFalse(TEXT("A replay goes back to the follow phase"), Cloth->IsReleased());
	TestTrue(TEXT("A replay reuses the split cloth (same mesh, same pieces)"),
		Actor->GetClothMesh() == MeshBefore && Actor->GetNumPieces() == PiecesBefore);
	if (!TestTrue(TEXT("Particle readback after the replay"), Cloth->ReadbackParticlesSync(Particles))) return false;
	const int32 FramesAfter = Cloth->GetSimulatedFrameCount();
	TestTrue(FString::Printf(TEXT("A replay does not set the cloth up again (simulated frames %d -> %d)"), FramesBefore, FramesAfter),
		FramesAfter > FramesBefore);
	FBox Replayed(ForceInit);
	for (const FVector4f& P : Particles) Replayed += FVector(P.X, P.Y, P.Z);
	TestTrue(FString::Printf(TEXT("After a replay the cloth is the body again (cloth %s, reference pose %s)"), *Replayed.ToString(), *RefPose.ToString()),
		Replayed.Min.Equals(RefPose.Min, 1.5) && Replayed.Max.Equals(RefPose.Max, 1.5));
	for (int32 Frame = 0; Frame < 20; ++Frame)
	{
		Actor->Tick(CSClothTest::FrameDt);
		Cloth->StepSimulation(CSClothTest::FrameDt);
	}
	TestTrue(TEXT("The replay releases again after ReleaseDelay"), Cloth->IsReleased());
	TestFalse(TEXT("Not halted after the replay"), Cloth->IsHalted());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothBakedSplitTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.BakedSplit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothBakedSplitTest::RunTest(const FString& Parameters)
{
	// 烘焙 → 运行时读：同一个 actor 先现场重网格 + 切分，再烘成 StaticMesh、按烘焙结果重建。两次的布应当一样
	// （粒子数、块数），跟随阶段贴着身体，放开后照常甩出去；StaticMesh 构建不能把切口两侧的顶点并回去。
	USkeletalMesh* Mannequin = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!Mannequin)
	{
		AddWarning(TEXT("The engine tutorial mannequin is missing; skipped."));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("Editor test world"), World)) return false;
	ACSClothSplitActor* Actor = World->SpawnActor<ACSClothSplitActor>();
	if (!TestNotNull(TEXT("Split actor"), Actor)) return false;
	Actor->LoopPeriod = 0.0f;
	Actor->RemeshEdgeLength = 3.0f;
	Actor->ClothComponent->bSimulate = false;
	Actor->ClothComponent->ReleaseDelay = 0.2f;
	Actor->Body->SetSkeletalMeshAsset(Mannequin);
	UCSClothSimComponent* Cloth = Actor->ClothComponent;

	// 跟随阶段跑几帧，取粒子包围盒：粒子在锚点上 = Body 上的 primuv 点。
	auto FollowingBounds = [this, Actor, Cloth](FBox& OutBounds)
	{
		for (int32 Frame = 0; Frame < 6; ++Frame)
		{
			Actor->Tick(CSClothTest::FrameDt);
			Cloth->StepSimulation(CSClothTest::FrameDt);
		}
		TArray<FVector4f> Particles;
		if (!TestTrue(TEXT("Particle readback"), Cloth->ReadbackParticlesSync(Particles))) return false;
		OutBounds = FBox(ForceInit);
		for (const FVector4f& P : Particles) OutBounds += FVector(P.X, P.Y, P.Z);
		return true;
	};

	const double LiveStart = FPlatformTime::Seconds();
	Actor->Restart();
	const double LiveMs = (FPlatformTime::Seconds() - LiveStart) * 1e3;
	if (!TestTrue(TEXT("The live remeshed split is simulating"), Cloth->IsSimulationReady())) return false;
	const UCSClothSimComponent::FSetupStats LiveStats = Cloth->GetSetupStats();
	const int32 LivePieces = Actor->GetNumPieces();
	FBox LiveFollowing;
	if (!FollowingBounds(LiveFollowing)) return false;

	// 烘进 transient 的 StaticMesh：走同一条 MeshDescription 完整构建，但不在 Content 里落资产。
	UStaticMesh* Baked = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!TestTrue(TEXT("Bake into a StaticMesh"), Actor->BakeSplitInto(Baked))) return false;
	const UCSClothSplitBakeData* Data = Baked->GetAssetUserData<UCSClothSplitBakeData>();
	if (!TestNotNull(TEXT("The bake data rides on the StaticMesh"), Data)) return false;
	const FStaticMeshRenderData* RenderData = Baked->GetRenderData();
	if (!TestTrue(TEXT("The StaticMesh has render data"), RenderData && !RenderData->LODResources.IsEmpty())) return false;
	// 每个渲染顶点带着自己的烘焙顶点号，且两两不同：构建没有把切口两侧的顶点并成一个。
	// 渲染顶点会比烘焙顶点少几个：没有三角引用的孤立顶点（重网格留下的）构建时被丢掉，它们在现场切的布里只是钉住的空粒子。
	const FStaticMeshVertexBuffer& BakedVertices = RenderData->LODResources[0].VertexBuffers.StaticMeshVertexBuffer;
	const int32 NumRenderVertices = int32(RenderData->LODResources[0].GetNumVertices());
	TSet<int32> BakedIds;
	int32 OutOfRange = 0;
	for (int32 Vertex = 0; Vertex < NumRenderVertices; ++Vertex)
	{
		const int32 Id = FMath::RoundToInt(BakedVertices.GetVertexUV(uint32(Vertex), uint32(Data->VertexIdChannel)).X);
		OutOfRange += Data->AnchorSources.IsValidIndex(Id) ? 0 : 1;
		BakedIds.Add(Id);
	}
	TestEqual(TEXT("Every render vertex carries a baked vertex id"), OutOfRange, 0);
	TestEqual(TEXT("No two render vertices share a baked vertex (nothing merged across a cut)"), BakedIds.Num(), NumRenderVertices);
	TestTrue(FString::Printf(TEXT("Only isolated vertices are dropped (%d of %d baked vertices render)"), NumRenderVertices, Data->AnchorSources.Num()),
		NumRenderVertices >= Data->AnchorSources.Num() * 99 / 100);
	TestEqual(TEXT("The bake remembers the source mesh's LOD 0"), Data->SourceNumVertices,
		int32(Mannequin->GetResourceForRendering()->LODRenderData[0].GetNumVertices()));
	TestTrue(TEXT("The bake keeps a CPU copy for the runtime"), bool(Baked->bAllowCPUAccess));
	TestTrue(TEXT("BakedSplit points at the new mesh"), Actor->BakedSplit == Baked);

	const double BakedStart = FPlatformTime::Seconds();
	Actor->Restart();
	const double BakedMs = (FPlatformTime::Seconds() - BakedStart) * 1e3;
	if (!TestTrue(TEXT("The baked cloth is simulating"), Cloth->IsSimulationReady())) return false;
	const UCSClothSimComponent::FSetupStats BakedStats = Cloth->GetSetupStats();
	AddInfo(FString::Printf(TEXT("Restart: live %.1f ms, baked %.1f ms; particles live %d (%d pinned), baked %d (%d pinned); %d pieces"),
		LiveMs, BakedMs, LiveStats.NumParticles, LiveStats.NumPinned, BakedStats.NumParticles, BakedStats.NumPinned, Actor->GetNumPieces()));
	TestEqual(TEXT("Same anchored particles as the live split"), BakedStats.NumAnchored, LiveStats.NumAnchored);
	TestEqual(TEXT("Same pieces as the live split"), Actor->GetNumPieces(), LivePieces);
	TestFalse(TEXT("The skeletal body is hidden; the cloth draws the character"), Actor->Body->IsVisible());

	// 跟随阶段：烘焙的布与现场切的布贴在同一组 primuv 点上。对参考姿态只做粗查：3 cm 的重网格会把细的指尖削短几厘米。
	FBox Following;
	if (!FollowingBounds(Following)) return false;
	TestTrue(FString::Printf(TEXT("Before release the baked cloth sits where the live one did (baked %s, live %s)"), *Following.ToString(), *LiveFollowing.ToString()),
		Following.Min.Equals(LiveFollowing.Min, 0.1) && Following.Max.Equals(LiveFollowing.Max, 0.1));
	const FPositionVertexBuffer& RefPositions = Mannequin->GetResourceForRendering()->LODRenderData[0].StaticVertexBuffers.PositionVertexBuffer;
	FBox RefPose(ForceInit);
	for (uint32 Vertex = 0; Vertex < RefPositions.GetNumVertices(); ++Vertex) RefPose += FVector(RefPositions.VertexPosition(Vertex));
	RefPose = RefPose.TransformBy(Actor->Body->GetComponentTransform());
	TestTrue(FString::Printf(TEXT("Before release the baked cloth covers the body (cloth %s, reference pose %s)"), *Following.ToString(), *RefPose.ToString()),
		Following.Min.Equals(RefPose.Min, 6.0) && Following.Max.Equals(RefPose.Max, 6.0));

	TArray<FVector4f> Particles;
	for (int32 Frame = 0; Frame < 60; ++Frame)
	{
		Actor->Tick(CSClothTest::FrameDt);
		Cloth->StepSimulation(CSClothTest::FrameDt);
	}
	TestTrue(TEXT("Released"), Cloth->IsReleased());
	if (!TestTrue(TEXT("Particle readback after release"), Cloth->ReadbackParticlesSync(Particles))) return false;
	TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
	TestFalse(TEXT("Not halted"), Cloth->IsHalted());
	FBox Released(ForceInit);
	for (const FVector4f& P : Particles) Released += FVector(P.X, P.Y, P.Z);
	TestTrue(FString::Printf(TEXT("The strips leave the body (extent %.0f -> %.0f cm)"), Following.GetExtent().Size(), Released.GetExtent().Size()),
		Released.GetExtent().Size() > Following.GetExtent().Size() * 1.1);
	return true;
}

// -----------------------------------------------------------------------------
// AnimetionRunSplit（CSClothRunSplitActor.h）：起伏斜面切大块、逐粒子放开、收绳上限、只让一部分块停在那一层、跑动尾流、
// 场的扰动、旋涡升力、收回段跟着身体走，以及 actor 本身（往前跑 + 起跳的锚点、地面的暖光）
// -----------------------------------------------------------------------------

namespace CSClothTest
{
/** 竖直的圆筒（底在 z = 0，约 Cell 一格），首尾两列重合 —— 切分时焊成闭合的一圈。 */
FCSGpuMeshCPUData VerticalTube(double Radius, double Height, double Cell)
{
	FCSGpuMeshCPUData Tube;
	const int32 Around = FMath::Max(8, FMath::RoundToInt32(2.0 * UE_DOUBLE_PI * Radius / Cell));
	const int32 Up = FMath::Max(2, FMath::RoundToInt32(Height / Cell));
	CSClothSetup::BuildGridSnapshot(FVector2D(2.0 * UE_DOUBLE_PI * Radius, Height), FIntPoint(Around, Up), FTransform::Identity, false, Tube);
	float MinX = TNumericLimits<float>::Max();
	float MaxX = TNumericLimits<float>::Lowest();
	float MinY = TNumericLimits<float>::Max();
	for (const FVector3f& P : Tube.Positions)
	{
		MinX = FMath::Min(MinX, P.X);
		MaxX = FMath::Max(MaxX, P.X);
		MinY = FMath::Min(MinY, P.Y);
	}
	for (int32 V = 0; V < Tube.Positions.Num(); ++V)
	{
		const FVector3f Flat = Tube.Positions[V];
		const float Angle = 2.0f * UE_PI * (Flat.X - MinX) / (MaxX - MinX);
		Tube.Positions[V] = FVector3f(float(Radius) * FMath::Cos(Angle), float(Radius) * FMath::Sin(Angle), Flat.Y - MinY);
		if (Tube.Normals.IsValidIndex(V)) Tube.Normals[V] = FVector3f(FMath::Cos(Angle), FMath::Sin(Angle), 0.0f);
	}
	return Tube;
}

/** 把 Add 拼进 Into（顶点不共享）：一张由几块互不相连的布组成的网格。 */
void AppendSnapshot(FCSGpuMeshCPUData& Into, const FCSGpuMeshCPUData& Add)
{
	const uint32 Base = uint32(Into.Positions.Num());
	Into.Positions.Append(Add.Positions);
	Into.Normals.Append(Add.Normals);
	Into.Tangents.Append(Add.Tangents);
	Into.BinormalSigns.Append(Add.BinormalSigns);
	Into.Colors.Append(Add.Colors);
	Into.NumTexCoordChannels = Add.NumTexCoordChannels;
	for (int32 Channel = 0; Channel < FCSGpuMeshCPUData::MaxTexCoordChannels; ++Channel) Into.TexCoordChannels[Channel].Append(Add.TexCoordChannels[Channel]);
	for (const uint32 Index : Add.Indices) Into.Indices.Add(Base + Index);
	Into.TriangleMaterialSlots.Append(Add.TriangleMaterialSlots);
	if (Into.Materials.IsEmpty()) Into.Materials = Add.Materials;
	Into.SourceSpace = Add.SourceSpace;
	Into.AttrLayout = Add.AttrLayout;
}

/** 每个粒子到自己 rest 位置的距离（cm）。 */
TArray<double> DistancesToRest(const FCSClothSetupData& Reference, const TArray<FVector4f>& Particles, const FVector3f& Offset = FVector3f::ZeroVector)
{
	TArray<double> Out;
	Out.SetNumUninitialized(Particles.Num());
	for (int32 P = 0; P < Particles.Num(); ++P)
	{
		Out[P] = FVector3f::Dist(FVector3f(Particles[P]), FVector3f(Reference.RestPositions[P]) + Offset);
	}
	return Out;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothShatterSplitTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.Shatter",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSClothShatterSplitTest::RunTest(const FString& Parameters)
{
	// 半径 20 cm、高 100 cm、约 2 cm 一格的竖直圆筒（表面 1.26 m²）：每 m² 20 个切面 ⇒ 约 25 个，主方向 +X、偏 25°、起伏 14 cm。
	const FCSGpuMeshCPUData Tube = CSClothTest::VerticalTube(20.0, 100.0, 2.0);
	FCSClothBandSplitSettings Settings;
	Settings.Mode = ECSClothSplitMode::Shatter;
	FCSClothBandSplitResult Result;
	if (!TestTrue(TEXT("Shatter split"), CSClothBandSplit::Split(Tube, Settings, {}, Result))) return false;
	const FCSGpuMeshCPUData& Mesh = Result.Mesh;
	const FCSClothVertexBinding& Binding = Result.Binding;
	const int32 NumOut = Mesh.Positions.Num();
	TestTrue(FString::Printf(TEXT("About 25 planes (%d)"), Result.NumBands), Result.NumBands >= 20 && Result.NumBands <= 30);
	TestTrue(FString::Printf(TEXT("The tube falls into many pieces (%d)"), Result.NumPieces), Result.NumPieces >= 10);
	TestEqual(TEXT("Double-sided: twice the triangles"), Mesh.Indices.Num(), Tube.Indices.Num() * 2);
	if (!TestTrue(TEXT("Binding arrays are per output vertex"), Binding.WeldKeys.Num() == NumOut && Binding.AnchorParams.Num() == NumOut
		&& Binding.StripCoords.Num() == NumOut && Binding.SwirlDirs.Num() == NumOut && Binding.AnchorSources.Num() == NumOut
		&& Result.PieceIds.Num() == NumOut)) return false;
	TestTrue(TEXT("No glue"), Binding.GluePairs.IsEmpty());

	int32 Mixed = 0;
	for (int32 I = 0; I + 2 < Mesh.Indices.Num(); I += 3)
	{
		const uint32 Key = Binding.WeldKeys[Mesh.Indices[I]];
		if (Binding.WeldKeys[Mesh.Indices[I + 1]] != Key || Binding.WeldKeys[Mesh.Indices[I + 2]] != Key) ++Mixed;
	}
	TestEqual(TEXT("Every triangle lies in a single piece"), Mixed, 0);
	// 没有碎屑：每一块（正面那一半三角）都不小于 ShatterMinPieceArea —— 圆筒是一整片，没有可以原样留着的孤立部件。
	auto SmallestPiece = [](const FCSClothBandSplitResult& Split, int32 FrontIndices)
	{
		TMap<int32, double> Area;
		for (int32 I = 0; I + 2 < FrontIndices; I += 3)
		{
			const FVector3f& A = Split.Mesh.Positions[Split.Mesh.Indices[I]];
			const FVector3f& B = Split.Mesh.Positions[Split.Mesh.Indices[I + 1]];
			const FVector3f& C = Split.Mesh.Positions[Split.Mesh.Indices[I + 2]];
			Area.FindOrAdd(Split.PieceIds[Split.Mesh.Indices[I]], 0.0) += 0.5 * double(FVector3f::CrossProduct(B - A, C - A).Size());
		}
		double Smallest = TNumericLimits<double>::Max();
		for (const TPair<int32, double>& Piece : Area) Smallest = FMath::Min(Smallest, Piece.Value);
		return Smallest;
	};
	const double Smallest = SmallestPiece(Result, Tube.Indices.Num());
	TestTrue(FString::Printf(TEXT("No slivers: the smallest piece is %.1f cm2 (limit %.0f)"), Smallest, Settings.ShatterMinPieceArea),
		Smallest >= Settings.ShatterMinPieceArea);
	TArray<uint32> Map;
	TArray<int32> Sources;
	CSClothSetup::WeldPositions(Mesh.Positions, 0.01f, nullptr, Map, Sources);
	const int32 Unkeyed = Sources.Num();
	CSClothSetup::WeldPositions(Mesh.Positions, 0.01f, &Binding.WeldKeys, Map, Sources);
	TestTrue(FString::Printf(TEXT("The cuts stay open (%d keyed > %d unkeyed)"), Sources.Num(), Unkeyed), Sources.Num() > Unkeyed);

	// 放开顺序在 [0, 1]、头先脚后；每块一个绳长随机数；拉回坐标 1 + c，c 在块内的跨度不超过 ShatterReturnCoordScale。
	double Top = 0.0;
	double Bottom = 0.0;
	int32 TopCount = 0;
	int32 BottomCount = 0;
	int32 BadRange = 0;
	int32 BadRope = 0;
	TMap<int32, FVector2f> CoordRange;
	TMap<int32, float> PieceRope;
	for (int32 V = 0; V < NumOut; ++V)
	{
		const FVector4f& Params = Binding.AnchorParams[V];
		if (Params.X < 0.0f || Params.X > 1.0f || Params.Z != 1.0f) ++BadRange;
		const float Z = Mesh.Positions[V].Z;
		if (Z > 90.0f)
		{
			Top += Params.X;
			++TopCount;
		}
		if (Z < 10.0f)
		{
			Bottom += Params.X;
			++BottomCount;
		}
		const float C = Binding.StripCoords[V] - 1.0f;
		if (C < -1e-4f || C > 1.0f + 1e-4f) ++BadRange;
		FVector2f& Range = CoordRange.FindOrAdd(Result.PieceIds[V], FVector2f(2.0f, -1.0f));
		Range = FVector2f(FMath::Min(Range.X, C), FMath::Max(Range.Y, C));
		if (const float* Rope = PieceRope.Find(Result.PieceIds[V]))
		{
			if (*Rope != Params.Y) ++BadRope;
		}
		else
		{
			PieceRope.Add(Result.PieceIds[V], Params.Y);
		}
	}
	TestEqual(TEXT("Release order and return coordinates are in range"), BadRange, 0);
	TestEqual(TEXT("One rope length per piece"), BadRope, 0);
	const double TopMean = TopCount ? Top / TopCount : 0.0;
	const double BottomMean = BottomCount ? Bottom / BottomCount : 1.0;
	TestTrue(FString::Printf(TEXT("The head goes first (release order: top %.3f, bottom %.3f)"), TopMean, BottomMean), TopMean > BottomMean + 0.5);
	int32 WideSpan = 0;
	for (const TPair<int32, FVector2f>& Range : CoordRange) WideSpan += (Range.Value.Y - Range.Value.X > Settings.ShatterReturnCoordScale + 1e-3f) ? 1 : 0;
	TestEqual(TEXT("Within a piece the return coordinate spans at most ShatterReturnCoordScale"), WideSpan, 0);

	// 切面全水平（主方向 Z、不偏、不起伏）：圆筒被切成一圈圈的环，块数不多于切面数 + 1，每一圈的高度跨度小于整个圆筒。
	Settings.ShatterAxis = FVector::UpVector;
	Settings.ShatterTilt = 0.0f;
	Settings.ShatterNoiseAmplitude = 0.0f;
	FCSClothBandSplitResult Rings;
	if (!TestTrue(TEXT("Shatter split with level planes"), CSClothBandSplit::Split(Tube, Settings, {}, Rings))) return false;
	TMap<int32, FVector2f> RingZ;
	for (int32 V = 0; V < Rings.Mesh.Positions.Num(); ++V)
	{
		FVector2f& Range = RingZ.FindOrAdd(Rings.PieceIds[V], FVector2f(1e9f, -1e9f));
		Range = FVector2f(FMath::Min(Range.X, Rings.Mesh.Positions[V].Z), FMath::Max(Range.Y, Rings.Mesh.Positions[V].Z));
	}
	float Tallest = 0.0f;
	for (const TPair<int32, FVector2f>& Range : RingZ) Tallest = FMath::Max(Tallest, Range.Value.Y - Range.Value.X);
	TestTrue(FString::Printf(TEXT("Level planes cut rings: %d pieces for %d planes"), Rings.NumPieces, Rings.NumBands),
		Rings.NumPieces >= 2 && Rings.NumPieces <= Rings.NumBands + 1);
	TestTrue(FString::Printf(TEXT("No ring spans the whole tube (tallest %.1f cm)"), Tallest), Tallest < 80.0f);
	const double SmallestRing = SmallestPiece(Rings, Tube.Indices.Num());
	TestTrue(FString::Printf(TEXT("No slivers between close level planes: the smallest ring is %.1f cm2"), SmallestRing),
		SmallestRing >= Settings.ShatterMinPieceArea);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothReleaseSweepTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.ReleaseSweep",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothReleaseSweepTest::RunTest(const FString& Parameters)
{
	// 水平的一块布（100 cm、5 cm 一格、离地 200 cm），放开顺序 = x 从 −50 到 +50 归一。阈值定在 0.5：右半边放开、受重力往下掉，
	// 左半边贴在锚点上不动（运动学：布的约束只挪放开的那边）；再把阈值降到 0，左半边也掉下来。没有绳、没有场。
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(20, 20), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
	FCSClothVertexBinding Binding;
	Binding.AnchorParams.SetNumUninitialized(Grid.Positions.Num());
	for (int32 V = 0; V < Grid.Positions.Num(); ++V) Binding.AnchorParams[V] = FVector4f((Grid.Positions[V].X + 50.0f) / 100.0f, 0.5f, 1.0f, 0.0f);
	CSClothTest::FRig Rig;
	if (!CSClothTest::MakeRig(*this, Grid, [&Binding](UCSClothSimComponent& Cloth)
	{
		Cloth.SetVertexBinding(Binding);
		Cloth.Gravity = FVector(0.0, 0.0, -980.0);
		Cloth.FieldDrag = 0.0f;
		Cloth.ReleaseDelay = 0.1f;
		Cloth.ReleaseVelocityScale = 1.0f;
		Cloth.AnchorMaxStiffness = 0.0f;
		Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
		CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
		CSClothTest::SetConstantCurve(Cloth.ReleaseSweep, 0.5f);
	}, Rig)) return false;
	FCSClothSetupData Reference;
	FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
	Options.Binding = &Binding;
	if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;

	CSClothTest::Step(Rig, 36);   // 放开（第 6 帧）后 0.5 s
	TestTrue(TEXT("Released"), Rig.Cloth->IsReleased());
	TArray<FVector4f> Particles;
	if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
	TArray<double> Moved = CSClothTest::DistancesToRest(Reference, Particles);
	double WaitingWorst = 0.0;
	double FreeMean = 0.0;
	int32 FreeCount = 0;
	for (int32 P = 0; P < Particles.Num(); ++P)
	{
		const float Order = Reference.AnchorParams[P].X;
		if (Order < 0.45f) WaitingWorst = FMath::Max(WaitingWorst, Moved[P]);
		if (Order > 0.55f)
		{
			FreeMean += Moved[P];
			++FreeCount;
		}
	}
	FreeMean /= FMath::Max(FreeCount, 1);
	AddInfo(FString::Printf(TEXT("Threshold 0.5: the waiting half moved at most %.4f cm, the released half %.1f cm on average"), WaitingWorst, FreeMean));
	TestTrue(FString::Printf(TEXT("Particles below the threshold stay on their anchors (worst %.4f cm)"), WaitingWorst), WaitingWorst < 0.01);
	TestTrue(FString::Printf(TEXT("Particles above it are free and fall (mean %.1f cm)"), FreeMean), FreeMean > 10.0);

	CSClothTest::SetConstantCurve(Rig.Cloth->ReleaseSweep, 0.0f);
	CSClothTest::Step(Rig, 30);
	if (!TestTrue(TEXT("Particle readback after the sweep"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
	Moved = CSClothTest::DistancesToRest(Reference, Particles);
	double LateMean = 0.0;
	int32 LateCount = 0;
	for (int32 P = 0; P < Particles.Num(); ++P)
	{
		if (Reference.AnchorParams[P].X >= 0.45f) continue;
		LateMean += Moved[P];
		++LateCount;
	}
	LateMean /= FMath::Max(LateCount, 1);
	TestTrue(FString::Printf(TEXT("Lowering the threshold to 0 releases the rest (mean %.1f cm)"), LateMean), LateMean > 5.0);
	TestFalse(TEXT("Not halted"), Rig.Cloth->IsHalted());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothReturnReelLimitTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.ReturnReelLimit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothReturnReelLimitTest::RunTest(const FString& Parameters)
{
	// 一块布放开后没有绳；宿主（锚点跟着它刚体走）一下挪开 200 cm，布留在原地。然后收回：进度 1、绳长 0、收回刚度极硬。不限收绳时布
	// 一两帧就被拽回锚点；限成每秒 2.53 × 差 + 120 cm/s（Houdini 每帧 10% + 5 cm）时 0.25 s 后还剩 (200 + 47.4)·e^(−2.53·0.25) − 47.4 ≈ 84 cm。
	auto Run = [this](bool bLimit, double& OutStart, double& OutAfter)
	{
		FCSGpuMeshCPUData Grid;
		CSClothSetup::BuildGridSnapshot(FVector2D(50.0, 50.0), FIntPoint(10, 10), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
		FCSClothVertexBinding Binding;
		Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Grid, [&Binding](UCSClothSimComponent& Cloth)
		{
			Cloth.SetVertexBinding(Binding);
			Cloth.Gravity = FVector::ZeroVector;
			Cloth.FieldDrag = 0.0f;
			Cloth.ReleaseDelay = 0.1f;
			Cloth.ReleaseVelocityScale = 0.0f;
			Cloth.AnchorMaxStiffness = 0.0f;
			Cloth.AnchorReturnStiffness = 1.0e6f;
			Cloth.AnchorStrengthVariation = 1.0f;
			Cloth.AnchorReturnSpeedVariation = 1.0f;
			Cloth.AnchorRestLengthRange = FVector2D(0.0, 0.0);
			Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
			Cloth.ReturnEase = ECSClothReturnEase::Linear;
			CSClothTest::SetConstantCurve(Cloth.AnchorReelIn, 0.0f);
			CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
		}, Rig)) return false;
		FCSClothSetupData Reference;
		FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
		Options.Binding = &Binding;
		if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
		CSClothTest::Step(Rig, 10);
		Rig.Host->SetActorLocation(FVector(200.0, 0.0, 0.0));
		CSClothTest::Step(Rig, 2);
		TArray<FVector4f> Particles;
		if (!TestTrue(TEXT("Particle readback before the return"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		const FVector3f Offset(200.0f, 0.0f, 0.0f);
		auto Mean = [](const TArray<double>& Values) { double Sum = 0.0; for (const double Value : Values) Sum += Value; return Values.Num() ? Sum / Values.Num() : 0.0; };
		OutStart = Mean(CSClothTest::DistancesToRest(Reference, Particles, Offset));
		Rig.Cloth->ReturnReelRate = bLimit ? 2.53f : 0.0f;
		Rig.Cloth->ReturnReelSpeed = bLimit ? 120.0f : 0.0f;
		CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReturn, 1.0f);
		CSClothTest::Step(Rig, 15);
		if (!TestTrue(TEXT("Particle readback after 0.25 s of return"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		OutAfter = Mean(CSClothTest::DistancesToRest(Reference, Particles, Offset));
		TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
		TestFalse(TEXT("Not halted"), Rig.Cloth->IsHalted());
		return true;
	};
	double FreeStart = 0.0, FreeAfter = 0.0, LimitStart = 0.0, LimitAfter = 0.0;
	if (!Run(false, FreeStart, FreeAfter) || !Run(true, LimitStart, LimitAfter)) return false;
	AddInfo(FString::Printf(TEXT("200 cm from the anchors, rope reeled to 0: %.1f -> %.1f cm in 0.25 s unlimited, %.1f -> %.1f cm with the reel limit"),
		FreeStart, FreeAfter, LimitStart, LimitAfter));
	TestTrue(FString::Printf(TEXT("The cloth starts 200 cm away (%.1f / %.1f cm)"), FreeStart, LimitStart),
		FMath::Abs(FreeStart - 200.0) < 2.0 && FMath::Abs(LimitStart - 200.0) < 2.0);
	TestTrue(FString::Printf(TEXT("Unlimited, the hard rope snaps it home (%.2f cm)"), FreeAfter), FreeAfter < 5.0);
	TestTrue(FString::Printf(TEXT("With the reel limit it comes in at 10%% + 5 cm per 24 fps frame (%.1f cm, want ~84)"), LimitAfter),
		LimitAfter > 72.0 && LimitAfter < 96.0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothNearFractionTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.NearFraction",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothNearFractionTest::RunTest(const FString& Parameters)
{
	// 24 块互不相连的小布（每块 10 cm 见方），setup 给每块一个随机数。放开、宿主挪开 100 cm 以后收回到底（绳全长 50 cm、下限 30 cm、
	// 极硬）：AnchorNearFraction 0.5 时随机数 < 0.5 的块停在离锚点 30 cm 的那一层，其余的收回锚点；1 时全部停在 30 cm。
	FCSGpuMeshCPUData Pieces;
	for (int32 K = 0; K < 24; ++K)
	{
		FCSGpuMeshCPUData Square;
		CSClothSetup::BuildGridSnapshot(FVector2D(10.0, 10.0), FIntPoint(2, 2), FTransform(FVector(20.0 * K - 230.0, 0.0, 200.0)), false, Square);
		CSClothTest::AppendSnapshot(Pieces, Square);
	}
	auto Run = [this, &Pieces](float Fraction, int32& OutHover, int32& OutHome, int32& OutOther)
	{
		FCSClothVertexBinding Binding;
		Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Pieces.Positions.Num());
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Pieces, [&Binding, Fraction](UCSClothSimComponent& Cloth)
		{
			Cloth.SetVertexBinding(Binding);
			Cloth.Gravity = FVector::ZeroVector;
			Cloth.FieldDrag = 0.0f;
			Cloth.ReleaseDelay = 0.1f;
			Cloth.ReleaseVelocityScale = 0.0f;
			Cloth.AnchorMaxStiffness = 0.0f;
			Cloth.AnchorReturnStiffness = 1.0e6f;
			Cloth.AnchorStrengthVariation = 1.0f;
			Cloth.AnchorReturnSpeedVariation = 1.0f;
			Cloth.AnchorRestLengthRange = FVector2D(50.0, 50.0);
			Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
			Cloth.ReturnEase = ECSClothReturnEase::Linear;
			Cloth.AnchorNearPush = 1.0f;
			Cloth.AnchorNearFraction = Fraction;
			CSClothTest::SetConstantCurve(Cloth.AnchorReelIn, 0.0f);
			CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
			CSClothTest::SetConstantCurve(Cloth.AnchorNearLength, 30.0f);
		}, Rig)) return false;
		FCSClothSetupData Reference;
		FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
		Options.Binding = &Binding;
		if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Pieces, Options, Reference))) return false;
		CSClothTest::Step(Rig, 10);
		Rig.Host->SetActorLocation(FVector(0.0, 100.0, 0.0));
		CSClothTest::Step(Rig, 2);
		CSClothTest::SetConstantCurve(Rig.Cloth->AnchorReturn, 1.0f);
		CSClothTest::Step(Rig, 60);
		TArray<FVector4f> Particles;
		if (!TestTrue(TEXT("Particle readback after the return"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
		const TArray<double> Distance = CSClothTest::DistancesToRest(Reference, Particles, FVector3f(0.0f, 100.0f, 0.0f));
		// 每块的粒子共用 AnchorParams.w = 1 + 这一块的随机数：按它分块取平均距离。
		TMap<float, FVector2d> PieceSum;
		for (int32 P = 0; P < Particles.Num(); ++P) PieceSum.FindOrAdd(Reference.AnchorParams[P].W, FVector2d::ZeroVector) += FVector2d(Distance[P], 1.0);
		OutHover = OutHome = OutOther = 0;
		for (const TPair<float, FVector2d>& Piece : PieceSum)
		{
			const double Mean = Piece.Value.X / FMath::Max(Piece.Value.Y, 1.0);
			if (FMath::Abs(Mean - 30.0) < 3.0) ++OutHover;
			else if (Mean < 3.0) ++OutHome;
			else ++OutOther;
		}
		return true;
	};
	int32 HalfHover = 0, HalfHome = 0, HalfOther = 0, AllHover = 0, AllHome = 0, AllOther = 0;
	if (!Run(0.5f, HalfHover, HalfHome, HalfOther) || !Run(1.0f, AllHover, AllHome, AllOther)) return false;
	AddInfo(FString::Printf(TEXT("24 pieces: fraction 0.5 -> %d at 30 cm, %d home, %d elsewhere; fraction 1 -> %d at 30 cm, %d home, %d elsewhere"),
		HalfHover, HalfHome, HalfOther, AllHover, AllHome, AllOther));
	TestEqual(TEXT("Every piece ends either on the layer or home"), HalfOther + AllOther, 0);
	TestTrue(FString::Printf(TEXT("With fraction 0.5 some pieces stop on the layer and the rest come home (%d / %d)"), HalfHover, HalfHome),
		HalfHover >= 4 && HalfHome >= 4);
	TestEqual(TEXT("With fraction 1 every piece stops on the layer"), AllHover, 24);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothWakeFieldTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.WakeField",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothWakeFieldTest::RunTest(const FString& Parameters)
{
	// 放开以后宿主（锚点跟着它刚体走）以 200 cm/s 沿 +X 走 0.5 s。布没有绳、放开时没有初速度，场只有跑动尾流（半径 50 cm、不衰减、
	// FieldDrag 300）：布在身体走过的路上，被带着往 +X 走，但落在身体后面 —— 起步前那几帧静止的轨迹点也在平均里，身体速度又是
	// 平滑过的，所以只要求挪了 30 cm 以上、不超过身体走的 100 cm。尾流关掉时布停在原地。
	auto Run = [this](float Gain, double& OutMoved)
	{
		FCSGpuMeshCPUData Grid;
		CSClothSetup::BuildGridSnapshot(FVector2D(50.0, 50.0), FIntPoint(10, 10), FTransform(FVector(0.0, 0.0, 100.0)), false, Grid);
		FCSClothVertexBinding Binding;
		Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Grid, [&Binding, Gain](UCSClothSimComponent& Cloth)
		{
			Cloth.SetVertexBinding(Binding);
			Cloth.Gravity = FVector::ZeroVector;
			Cloth.FieldDrag = 300.0f;
			Cloth.SwirlSpeed = 0.0f;
			Cloth.ReleaseDelay = 0.1f;
			Cloth.ReleaseVelocityScale = 0.0f;
			Cloth.AnchorMaxStiffness = 0.0f;
			Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
			Cloth.WakeGain = Gain;
			Cloth.WakeRadius = 50.0f;
			Cloth.WakeDecay = 0.0f;
			Cloth.WakeHistory = 1.0f;
			CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
		}, Rig)) return false;
		FCSClothSetupData Reference;
		FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
		Options.Binding = &Binding;
		if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
		CSClothTest::Step(Rig, 8);
		TestTrue(TEXT("Released"), Rig.Cloth->IsReleased());
		for (int32 Frame = 1; Frame <= 30; ++Frame)
		{
			Rig.Host->SetActorLocation(FVector(200.0 * Frame * CSClothTest::FrameDt, 0.0, 0.0));
			Rig.Cloth->StepSimulation(CSClothTest::FrameDt);
		}
		TArray<FVector4f> Particles;
		if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
		double Sum = 0.0;
		for (int32 P = 0; P < Particles.Num(); ++P) Sum += Particles[P].X - Reference.RestPositions[P].X;
		OutMoved = Particles.Num() ? Sum / Particles.Num() : 0.0;
		return true;
	};
	double Still = 0.0, Carried = 0.0;
	if (!Run(0.0f, Still) || !Run(1.0f, Carried)) return false;
	AddInfo(FString::Printf(TEXT("Body walks 100 cm: the cloth moves %.2f cm without a wake, %.1f cm with gain 1"), Still, Carried));
	TestTrue(FString::Printf(TEXT("Without a wake the released cloth stays put (%.2f cm)"), Still), FMath::Abs(Still) < 1.0);
	TestTrue(FString::Printf(TEXT("The wake carries it after the body (%.1f cm, body 100 cm)"), Carried), Carried > 30.0 && Carried < 105.0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothFieldTurbulenceTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.FieldTurbulence",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothFieldTurbulenceTest::RunTest(const FString& Parameters)
{
	// 放开后的一块布（100 cm 见方、5 cm 一格、几乎不抗拉）没有绳、没有尾流、放开时没有初速度，场只有扰动（200 cm/s、尺度 50 cm、
	// 不随时间变、FieldDrag 300）：0.5 s 后布被带走，而且各处走得不一样（被卷、被剪切），不是整块平移。扰动关掉时布停在原地。
	auto Run = [this](float Turbulence, double& OutMean, double& OutSpread)
	{
		FCSGpuMeshCPUData Grid;
		CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(20, 20), FTransform(FVector(0.0, 0.0, 100.0)), false, Grid);
		FCSClothVertexBinding Binding;
		Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Grid, [&Binding, Turbulence](UCSClothSimComponent& Cloth)
		{
			Cloth.SetVertexBinding(Binding);
			Cloth.Gravity = FVector::ZeroVector;
			Cloth.FieldDrag = 300.0f;
			Cloth.SwirlSpeed = 0.0f;
			Cloth.ReleaseDelay = 0.1f;
			Cloth.ReleaseVelocityScale = 0.0f;
			Cloth.AnchorMaxStiffness = 0.0f;
			Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
			Cloth.StretchCompliance = 100.0f;
			Cloth.FieldTurbulence = Turbulence;
			Cloth.FieldTurbulenceScale = 50.0f;
			Cloth.FieldTurbulenceSpeed = 0.0f;
			CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
		}, Rig)) return false;
		FCSClothSetupData Reference;
		FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
		Options.Binding = &Binding;
		if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
		CSClothTest::Step(Rig, 36);   // 第 6 帧放开，之后 0.5 s
		TestTrue(TEXT("Released"), Rig.Cloth->IsReleased());
		TArray<FVector4f> Particles;
		if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
		TestFalse(TEXT("Not halted"), Rig.Cloth->IsHalted());
		// 平均挪了多远；各粒子的位移离「整块平移」（位移的平均）差多少（均方根）
		const int32 Num = FMath::Max(Particles.Num(), 1);
		FVector3d Average = FVector3d::ZeroVector;
		double Length = 0.0;
		for (int32 P = 0; P < Particles.Num(); ++P)
		{
			const FVector3d Moved = FVector3d(FVector3f(Particles[P]) - FVector3f(Reference.RestPositions[P]));
			Average += Moved;
			Length += Moved.Size();
		}
		Average /= double(Num);
		double Deviation = 0.0;
		for (int32 P = 0; P < Particles.Num(); ++P)
		{
			Deviation += (FVector3d(FVector3f(Particles[P]) - FVector3f(Reference.RestPositions[P])) - Average).SizeSquared();
		}
		OutMean = Length / double(Num);
		OutSpread = FMath::Sqrt(Deviation / double(Num));
		return true;
	};
	double StillMean = 0.0, StillSpread = 0.0, StirredMean = 0.0, StirredSpread = 0.0;
	if (!Run(0.0f, StillMean, StillSpread) || !Run(200.0f, StirredMean, StirredSpread)) return false;
	AddInfo(FString::Printf(TEXT("0.5 s after the release: %.2f cm moved (%.2f cm off a rigid shift) without turbulence, %.1f cm moved (%.1f cm off a rigid shift) with 200 cm/s"),
		StillMean, StillSpread, StirredMean, StirredSpread));
	TestTrue(FString::Printf(TEXT("Without turbulence the released cloth stays put (%.2f cm)"), StillMean), StillMean < 0.5);
	TestTrue(FString::Printf(TEXT("The turbulence carries the cloth away (%.1f cm)"), StirredMean), StirredMean > 20.0);
	TestTrue(FString::Printf(TEXT("...and shears it instead of shifting it as a whole (%.1f cm off a rigid shift)"), StirredSpread), StirredSpread > 8.0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothVortexLiftTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.VortexLift",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothVortexLiftTest::RunTest(const FString& Parameters)
{
	// 一块布放开后没有绳；宿主（锚点）挪开 200 cm，布离锚点远过旋涡渐弱的 40 cm。旋涡全局强度 1、切向 0、竖直 100 cm/s、
	// FieldDrag 300：0.5 s 后布往上走了约 50 cm —— 往上已经背离锚点（布高过锚点），竖直分量不能被「去掉背离分量」吃掉。
	// 竖直分量为 0 时布不动。
	auto Run = [this](float Lift, double& OutRise)
	{
		FCSGpuMeshCPUData Grid;
		CSClothSetup::BuildGridSnapshot(FVector2D(50.0, 50.0), FIntPoint(10, 10), FTransform(FVector(0.0, 0.0, 100.0)), false, Grid);
		FCSClothVertexBinding Binding;
		Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Grid, [&Binding, Lift](UCSClothSimComponent& Cloth)
		{
			Cloth.SetVertexBinding(Binding);
			Cloth.Gravity = FVector::ZeroVector;
			Cloth.FieldDrag = 300.0f;
			Cloth.SwirlSpeed = 0.0f;
			Cloth.ReleaseDelay = 0.1f;
			Cloth.ReleaseVelocityScale = 0.0f;
			Cloth.AnchorMaxStiffness = 0.0f;
			Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
			Cloth.ReturnVortexSpeed = 0.0f;
			Cloth.ReturnVortexLift = Lift;
			CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
			CSClothTest::SetConstantCurve(Cloth.ReturnVortexRamp, 1.0f);
		}, Rig)) return false;
		FCSClothSetupData Reference;
		FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
		Options.Binding = &Binding;
		if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
		CSClothTest::Step(Rig, 10);
		Rig.Host->SetActorLocation(FVector(200.0, 0.0, 0.0));
		CSClothTest::Step(Rig, 30);
		TArray<FVector4f> Particles;
		if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
		double Sum = 0.0;
		for (int32 P = 0; P < Particles.Num(); ++P) Sum += Particles[P].Z - Reference.RestPositions[P].Z;
		OutRise = Particles.Num() ? Sum / Particles.Num() : 0.0;
		return true;
	};
	double Still = 0.0, Lifted = 0.0;
	if (!Run(0.0f, Still) || !Run(100.0f, Lifted)) return false;
	AddInfo(FString::Printf(TEXT("0.5 s of return vortex 200 cm from the anchors: %.2f cm up without lift, %.1f cm up with 100 cm/s"), Still, Lifted));
	TestTrue(FString::Printf(TEXT("Without lift the cloth stays at its height (%.2f cm)"), Still), FMath::Abs(Still) < 0.5);
	TestTrue(FString::Printf(TEXT("The lift carries it up, past the anchors' height (%.1f cm, want ~50)"), Lifted), Lifted > 35.0 && Lifted < 55.0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothReturnCarryTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.ReturnCarry",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothReturnCarryTest::RunTest(const FString& Parameters)
{
	// 收回段（拉回进度一直是 1、绳长目标 0、收绳上限 2.53 /s + 120 cm/s）：放开后宿主（锚点）以 300 cm/s 匀速走 1 s。
	// 只有绳时绳每步只比此刻的长度收一点，布拖在锚点后面（实测约 34 cm）；ReturnCarry 1 时布在场里带上身体的速度，
	// 跟着走、贴着锚点（实测 0.0 cm）。
	auto Run = [this](float Carry, double& OutGap)
	{
		FCSGpuMeshCPUData Grid;
		CSClothSetup::BuildGridSnapshot(FVector2D(50.0, 50.0), FIntPoint(10, 10), FTransform(FVector(0.0, 0.0, 100.0)), false, Grid);
		FCSClothVertexBinding Binding;
		Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Grid, [&Binding, Carry](UCSClothSimComponent& Cloth)
		{
			Cloth.SetVertexBinding(Binding);
			Cloth.Gravity = FVector::ZeroVector;
			Cloth.FieldDrag = 74.0f;
			Cloth.SwirlSpeed = 0.0f;
			Cloth.ReleaseDelay = 0.1f;
			Cloth.ReleaseVelocityScale = 0.0f;
			Cloth.AnchorMaxStiffness = 0.0f;
			Cloth.AnchorReturnStiffness = 30.0f;
			Cloth.ReturnEase = ECSClothReturnEase::Linear;
			Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
			Cloth.ReturnReelRate = 2.53f;
			Cloth.ReturnReelSpeed = 120.0f;
			Cloth.ReturnCarry = Carry;
			CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 1.0f);
		}, Rig)) return false;
		FCSClothSetupData Reference;
		FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
		Options.Binding = &Binding;
		if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
		CSClothTest::Step(Rig, 10);   // 0.1 s 放开
		FVector Host = FVector::ZeroVector;
		for (int32 Frame = 0; Frame < 60; ++Frame)
		{
			Host.X += 300.0 * double(CSClothTest::FrameDt);
			Rig.Host->SetActorLocation(Host);
			CSClothTest::Step(Rig, 1);
		}
		TArray<FVector4f> Particles;
		if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
		double Sum = 0.0;
		for (int32 P = 0; P < Particles.Num(); ++P)
		{
			Sum += (FVector(Particles[P].X, Particles[P].Y, Particles[P].Z) - (FVector(Reference.RestPositions[P]) + Host)).Size();
		}
		OutGap = Particles.Num() ? Sum / Particles.Num() : 0.0;
		return true;
	};
	double Dragged = 0.0, Carried = 0.0;
	if (!Run(0.0f, Dragged) || !Run(1.0f, Carried)) return false;
	AddInfo(FString::Printf(TEXT("After 1 s of the anchors running at 300 cm/s: %.1f cm behind with ropes only, %.1f cm with ReturnCarry 1"),
		Dragged, Carried));
	TestTrue(FString::Printf(TEXT("With ropes only the cloth trails the running anchors (%.1f cm)"), Dragged), Dragged > 20.0);
	TestTrue(FString::Printf(TEXT("ReturnCarry keeps it on the anchors (%.1f cm)"), Carried), Carried < 5.0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothRunSplitActorTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.RunSplitActor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothRunSplitActorTest::RunTest(const FString& Parameters)
{
	// RunSplit actor 的锚点 = Body 的变换绕脚底往前倾 RunLean、再往前挪 RunVelocity × ∫ RunPace、往上抬 RunLift。放开前布贴着
	// 锚点，粒子的质心就是锚点变换搬过去的那一点：第 1 帧量出它在锚点局部的位置，0.5 s 时（跑速倍数 1 → 0.75，往前 52.5 cm；
	// 抬 30 cm、倾 20°）应落在按这个定义算的地方（actor 转了 30°，跑动方向不是世界 X）。地面的暖光：强度 = GlowLightRamp、位置 = 跑者往上 GlowLightHeight，
	// 曲线为 0 的那段关着。
	USkeletalMesh* Mannequin = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!Mannequin)
	{
		AddWarning(TEXT("The engine tutorial mannequin is missing; skipped."));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("Editor test world"), World)) return false;
	ACSClothRunSplitActor* Actor = World->SpawnActor<ACSClothRunSplitActor>(FVector(100.0, -50.0, 0.0), FRotator(0.0, 30.0, 0.0));
	if (!TestNotNull(TEXT("RunSplit actor"), Actor)) return false;
	auto SetLinear = [](FRuntimeFloatCurve& Curve, std::initializer_list<FVector2f> Keys)
	{
		FRichCurve* Rich = Curve.GetRichCurve();
		Rich->Reset();
		for (const FVector2f& Key : Keys) Rich->AddKey(Key.X, Key.Y);
	};
	constexpr double Speed = 120.0, PaceDrop = 0.5, LiftRate = 60.0, LeanRate = 40.0, LightPeak = 50.0, LightStart = 0.25, LightHeight = 80.0;
	Actor->LoopPeriod = 0.0f;
	Actor->RemeshEdgeLength = 0.0f;
	Actor->BodyRevealTime = -1.0f;
	Actor->ClothComponent->bSimulate = false;
	Actor->ClothComponent->ReleaseDelay = 100.0f;   // 整段都在跟随：粒子 = 锚点
	Actor->RunVelocity = FVector(Speed, 0.0, 0.0);
	SetLinear(Actor->RunPace, { {0.0f, 1.0f}, {1.0f, float(1.0 - PaceDrop)} });
	SetLinear(Actor->RunLift, { {0.0f, 0.0f}, {1.0f, float(LiftRate)} });
	SetLinear(Actor->RunLean, { {0.0f, 0.0f}, {1.0f, float(LeanRate)} });
	SetLinear(Actor->GlowLightRamp, { {0.0f, 0.0f}, {float(LightStart), 0.0f}, {1.0f, float(LightPeak)} });
	Actor->GlowLightHeight = float(LightHeight);
	Actor->Body->SetSkeletalMeshAsset(Mannequin);
	Actor->Restart();
	UCSClothSimComponent* Cloth = Actor->ClothComponent;
	if (!TestTrue(TEXT("The split cloth is simulating"), Cloth->IsSimulationReady())) return false;

	// 按定义算的锚点变换（不经过 actor 的实现）。
	const FTransform BodyTransform = Actor->Body->GetComponentTransform();
	const FVector Forward = Actor->GetActorForwardVector();
	const FVector Up = Actor->GetActorUpVector();
	auto Expected = [&](double Time, bool bLeap)
	{
		FTransform Anchor = BodyTransform;
		if (bLeap) Anchor.SetRotation(FQuat(FVector::CrossProduct(Up, Forward), FMath::DegreesToRadians(LeanRate * Time)) * Anchor.GetRotation());
		const double Travel = bLeap ? Time - 0.5 * PaceDrop * Time * Time : Time;   // ∫₀^T (1 − PaceDrop·t) dt
		Anchor.AddToTranslation(Forward * Speed * Travel + (bLeap ? Up * LiftRate * Time : FVector::ZeroVector));
		return Anchor;
	};
	int32 Ticks = 0;
	auto Advance = [&](int32 Frames)
	{
		for (int32 Frame = 0; Frame < Frames; ++Frame)
		{
			Actor->Tick(CSClothTest::FrameDt);
			Cloth->StepSimulation(CSClothTest::FrameDt);
			++Ticks;
		}
	};
	auto Centroid = [&](FVector& Out)
	{
		TArray<FVector4f> Particles;
		if (!TestTrue(TEXT("Particle readback"), Cloth->ReadbackParticlesSync(Particles)) || Particles.Num() == 0) return false;
		FVector Sum = FVector::ZeroVector;
		for (const FVector4f& P : Particles) Sum += FVector(P.X, P.Y, P.Z);
		Out = Sum / double(Particles.Num());
		return TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
	};

	Advance(1);
	FVector First;
	if (!Centroid(First)) return false;
	const double FirstTime = double(CSClothTest::FrameDt) * Ticks;
	const FVector Local = Expected(FirstTime, true).InverseTransformPosition(First);
	TestFalse(TEXT("The glow light is off while its ramp is 0"), Actor->GlowLight->IsVisible());

	Advance(29);
	const double Time = double(CSClothTest::FrameDt) * Ticks;
	FVector Now;
	if (!Centroid(Now)) return false;
	const FVector Want = Expected(Time, true).TransformPosition(Local);
	const double LeapShift = (Want - Expected(Time, false).TransformPosition(Local)).Size();
	AddInfo(FString::Printf(TEXT("At %.3f s the particle centroid is %s, want %s (%.2f cm off; the leap moves it %.1f cm)"),
		Time, *Now.ToString(), *Want.ToString(), (Now - Want).Size(), LeapShift));
	TestFalse(TEXT("Still following (not released)"), Cloth->IsReleased());
	TestTrue(FString::Printf(TEXT("The leap is large enough to measure (%.1f cm)"), LeapShift), LeapShift > 20.0);
	TestTrue(FString::Printf(TEXT("The cloth follows the leaping, leaning runner (%.2f cm off)"), (Now - Want).Size()), Now.Equals(Want, 1.5));

	const double WantIntensity = LightPeak * (Time - LightStart) / (1.0 - LightStart);
	const FVector WantLight = Expected(Time, true).GetLocation() + Up * LightHeight;
	AddInfo(FString::Printf(TEXT("Glow light: %.3f cd at %s (want %.3f cd at %s)"), Actor->GlowLight->Intensity,
		*Actor->GlowLight->GetComponentLocation().ToString(), WantIntensity, *WantLight.ToString()));
	TestTrue(TEXT("The glow light is on"), Actor->GlowLight->IsVisible());
	TestTrue(TEXT("The glow light follows its ramp"), FMath::IsNearlyEqual(double(Actor->GlowLight->Intensity), WantIntensity, 1e-2));
	TestTrue(TEXT("The glow light rides above the runner"), Actor->GlowLight->GetComponentLocation().Equals(WantLight, 0.01));
	return true;
}

// -----------------------------------------------------------------------------
// 结果不变、少做事的开关（GPU：r.CSCloth.PrepareRest / SkipDeadLambdas / SkipBrokenGlue / CollapseFollow；渲染线程：MergePasses；
// 游戏线程：AnchorBoundsTable / PreDrivePose）：同一块切成两截、带胶、开着胀缩的布，宿主边走边转，开关全关与全开各跑一遍，
// 跟随段、放开后胶还粘着、胶全断以后逐粒子比位置；另把全关跑两遍，确认 GPU 这边本身是确定的（否则「差 0」说明不了什么）。
// 派发数按各开关该省的数核对，确认每条路都走到了。游戏线程那两条另见 ClothSplit.SplitActorSavingsMatch。
// -----------------------------------------------------------------------------

namespace CSClothTest
{
static const TCHAR* const FrameSavingNames[] = {
	TEXT("r.CSCloth.PrepareRest"), TEXT("r.CSCloth.SkipDeadLambdas"), TEXT("r.CSCloth.SkipBrokenGlue"), TEXT("r.CSCloth.CollapseFollow"),
	TEXT("r.CSCloth.MergePasses"), TEXT("r.CSCloth.AnchorBoundsTable"), TEXT("r.CSCloth.PreDrivePose") };

/** 把这些开关一起设成 Value，返回原来的值（按同样的顺序）。设完冲一下渲染命令：渲染线程那份值在命令队列里排着更新。 */
TArray<int32> SetFrameSavings(int32 Value)
{
	TArray<int32> Old;
	for (const TCHAR* Name : FrameSavingNames)
	{
		IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(Name);
		Old.Add(Variable ? Variable->GetInt() : 1);
		if (Variable) Variable->Set(Value, ECVF_SetByCode);
	}
	FlushRenderingCommands();
	return Old;
}

void RestoreFrameSavings(const TArray<int32>& Old)
{
	for (int32 Index = 0; Index < int32(UE_ARRAY_COUNT(FrameSavingNames)) && Index < Old.Num(); ++Index)
	{
		if (IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(FrameSavingNames[Index])) Variable->Set(Old[Index], ECVF_SetByCode);
	}
	FlushRenderingCommands();
}

/** 两份粒子位置之间最大的逐粒子距离（cm）；长度不同时返回无穷大。 */
double MaxParticleGap(const TArray<FVector4f>& A, const TArray<FVector4f>& B)
{
	if (A.Num() != B.Num() || A.IsEmpty()) return TNumericLimits<double>::Max();
	double Max = 0.0;
	for (int32 P = 0; P < A.Num(); ++P) Max = FMath::Max(Max, double(FVector3f::Dist(FVector3f(A[P]), FVector3f(B[P]))));
	return Max;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothFrameSavingsTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.FrameSavingsMatch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothFrameSavingsTest::RunTest(const FString& Parameters)
{
	const double Size = 100.0;
	const FCSGpuMeshCPUData Grid = CSClothTest::VerticalGrid(50, Size);
	FCSClothBandSplitSettings Settings;
	Settings.bSplitHalves = true;
	FCSClothBandSplitResult Result;
	if (!TestTrue(TEXT("Split"), CSClothBandSplit::Split(Grid, Settings, { FVector(0.0, 0.0, Size) }, Result))) return false;
	const FCSClothVertexBinding& Binding = Result.Binding;

	// 胶的颜色数：开关全开时胶全断以后每次迭代少派发这么多次。宿主没有钉盒 → 没有 tether，与组件 setup 出来的约束一样。
	FCSClothSetupData Reference;
	FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
	Options.Binding = &Binding;
	if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Result.Mesh, Options, Reference))) return false;
	const int32 GlueColors = Reference.GlueColorEnd - Reference.GlueColorBegin;
	TestTrue(FString::Printf(TEXT("The halves are glued (%d glue constraints in %d colours)"), Reference.NumGlue, GlueColors), GlueColors > 0);
	TestEqual(TEXT("Every free particle carries an anchor (the follow frames can collapse)"),
		Reference.NumAnchored, Reference.NumParticles - Reference.NumPinned);

	// 第 14 帧还在跟随（0.25 s 放开 = 第 15 帧），第 20 帧胶还粘着，第 60 帧（放开后 0.75 s）胶早已在 0.3–0.4 s 断完。
	constexpr int32 Substeps = 8;
	const int32 Checkpoints[] = { 14, 20, 60 };
	constexpr int32 LastFrame = 60;
	struct FRun
	{
		TArray<TArray<FVector4f>> Particles;
		TArray<int32> Dispatches;
	};
	auto RunOnce = [this, &Result, &Binding, &Checkpoints](ECSClothConstraintSolver Solver, FRun& Out) -> bool
	{
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Result.Mesh, [&Binding, Solver](UCSClothSimComponent& Cloth)
		{
			Cloth.SetVertexBinding(Binding);
			Cloth.Solver = Solver;
			Cloth.Substeps = Substeps;
			Cloth.Iterations = 1;
			Cloth.ReleaseDelay = 0.25f;
			Cloth.ClothRestScaleRange = FVector2D(2.9, 3.0);   // FallSplit 示例的胀缩：每帧一次的有效原长要走到
			Cloth.ClothRestScaleRampTime = 0.1f;
			Cloth.RingOpenStretchKeep = 0.0f;
			Cloth.GlueBreakTimeRange = FVector2D(0.3, 0.4);
			Cloth.GlueRingOpenTime = 0.2f;
		}, Rig)) return false;

		for (int32 Frame = 1; Frame <= LastFrame; ++Frame)
		{
			// 宿主边走边转：跟随段的锚点在两帧之间真的有插值可比，放开后钉组 0 的旋转也进场方向。
			Rig.Host->SetActorLocationAndRotation(FVector(1.2 * Frame, 0.4 * Frame, 0.3 * Frame), FRotator(0.0, 0.6 * Frame, 0.0));
			Rig.Cloth->StepSimulation(CSClothTest::FrameDt);
			for (const int32 Checkpoint : Checkpoints)
			{
				if (Checkpoint != Frame) continue;
				TArray<FVector4f> Particles;
				if (!TestTrue(FString::Printf(TEXT("Particle readback at frame %d"), Frame), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
				Out.Particles.Add(MoveTemp(Particles));
				Out.Dispatches.Add(Rig.Cloth->GetLastFrameDispatchCount());
			}
		}
		TestTrue(TEXT("Released"), Rig.Cloth->IsReleased());
		TestFalse(TEXT("Not halted"), Rig.Cloth->IsHalted());
		return Out.Particles.Num() == int32(UE_ARRAY_COUNT(Checkpoints));
	};

	const TPair<const TCHAR*, ECSClothConstraintSolver> Solvers[] = {
		{ TEXT("Gauss-Seidel"), ECSClothConstraintSolver::ColoredGaussSeidel },
		{ TEXT("Jacobi"), ECSClothConstraintSolver::Jacobi },
	};
	const TArray<int32> Saved = CSClothTest::SetFrameSavings(0);
	bool bRan = true;
	for (const TPair<const TCHAR*, ECSClothConstraintSolver>& Solver : Solvers)
	{
		FRun Off, OffAgain, On;
		CSClothTest::SetFrameSavings(0);
		bRan &= RunOnce(Solver.Value, Off) && RunOnce(Solver.Value, OffAgain);
		CSClothTest::SetFrameSavings(1);
		bRan &= RunOnce(Solver.Value, On);
		if (!bRan) break;

		for (int32 Index = 0; Index < int32(UE_ARRAY_COUNT(Checkpoints)); ++Index)
		{
			const double Control = CSClothTest::MaxParticleGap(Off.Particles[Index], OffAgain.Particles[Index]);
			const double Gap = CSClothTest::MaxParticleGap(Off.Particles[Index], On.Particles[Index]);
			AddInfo(FString::Printf(TEXT("%s frame %d: savings off vs on max gap %.3g cm (off vs off %.3g cm); dispatches %d -> %d"),
				Solver.Key, Checkpoints[Index], Gap, Control, Off.Dispatches[Index], On.Dispatches[Index]));
			TestTrue(FString::Printf(TEXT("%s frame %d: two runs with the savings off agree exactly (%.6f cm)"), Solver.Key, Checkpoints[Index], Control),
				Control == 0.0);
			TestTrue(FString::Printf(TEXT("%s frame %d: the savings leave the particles where they were (%.6f cm)"), Solver.Key, Checkpoints[Index], Gap),
				Gap <= 1.0e-3);
		}
		// 跟随段：8 次 Predict 收拢成 1 次。胶还粘着：只多一次 PrepareRest。胶全断以后：每个 substep 少派发胶的颜色，仍多一次 PrepareRest。
		TestEqual(FString::Printf(TEXT("%s: the follow frame collapses to one Predict"), Solver.Key), Off.Dispatches[0] - On.Dispatches[0], Substeps - 1);
		TestEqual(FString::Printf(TEXT("%s: with glue still holding only PrepareRest is added"), Solver.Key), On.Dispatches[1] - Off.Dispatches[1], 1);
		TestEqual(FString::Printf(TEXT("%s: broken glue is no longer dispatched"), Solver.Key),
			Off.Dispatches[2] - On.Dispatches[2], GlueColors * Substeps - 1);
	}
	CSClothTest::RestoreFrameSavings(Saved);
	return bRan;
}

// -----------------------------------------------------------------------------
// 演示 actor 那一路（游戏线程的 PreDrivePose / AnchorBoundsTable，加上渲染线程的 MergePasses）结果不变：引擎自带小白人播走路动画，
// 放开前停在一个姿势上、放开后接着走（姿势每帧在变），锚点在 GPU 上蒙皮。走引擎的 tick（编辑器视口那一路，Body 自己 tick 求姿势），
// 开关全关跑两遍、全开跑一遍，逐粒子比位置，并核对两条复用的路（姿势、包围盒）确实走到了。
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothSplitActorSavingsTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.SplitActorSavingsMatch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothSplitActorSavingsTest::RunTest(const FString& Parameters)
{
	USkeletalMesh* Mannequin = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	UAnimSequence* Walk = LoadObject<UAnimSequence>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/Tutorial_Walk_Fwd.Tutorial_Walk_Fwd"));
	if (!Mannequin || !Walk)
	{
		AddWarning(TEXT("The engine tutorial mannequin or its walk animation is missing; skipped."));
		return true;
	}

	// 第 10 帧还停着（0.2 s 放开 = 第 12 帧），第 20 帧放开后刚接着走，第 36 帧走了 0.35 s。
	const int32 Checkpoints[] = { 10, 20, 36 };
	constexpr int32 LastFrame = 36;
	struct FRun
	{
		TArray<TArray<FVector4f>> Particles;
		int32 ReusedPoses = 0;
		int32 ReusedBounds = 0;
	};
	auto RunOnce = [this, Mannequin, Walk, &Checkpoints](FRun& Out) -> bool
	{
		UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
		if (!TestNotNull(TEXT("Editor test world"), World)) return false;
		ACSClothSplitActor* Actor = World->SpawnActor<ACSClothSplitActor>();
		if (!TestNotNull(TEXT("Split actor"), Actor)) return false;
		Actor->LoopPeriod = 0.0f;
		Actor->RemeshEdgeLength = 0.0f;
		Actor->Animation = Walk;
		Actor->StartTime = 0.1f;
		Actor->bHoldPoseUntilReturn = true;
		Actor->bStartOnHoldPose = true;
		Actor->HoldPoseTime = 0.3f;
		Actor->StandUpStartTime = 0.05f;   // 放开后 0.05 s 起从 HoldPoseTime 接着播，0.4 s 播到 0.9 s
		Actor->StandUpSeconds = 0.4f;
		Actor->StandUpEndTime = 0.9f;
		UCSClothSimComponent* Cloth = Actor->ClothComponent;
		Cloth->bSimulate = true;
		Cloth->bSimulateInEditor = true;
		Cloth->ReleaseDelay = 0.2f;
		Actor->Body->SetSkeletalMeshAsset(Mannequin);
		Actor->Restart();
		if (!TestTrue(TEXT("The split cloth is simulating"), Cloth->IsSimulationReady())) return false;

		for (int32 Frame = 1; Frame <= LastFrame; ++Frame)
		{
			// 引擎每帧把 GFrameCounter 加一：骨骼网格「这一帧已经求过姿势」、骨骼版本号都按它算，测试里自己推。
			++GFrameCounter;
			World->Tick(LEVELTICK_ViewportsOnly, CSClothTest::FrameDt);
			for (const int32 Checkpoint : Checkpoints)
			{
				if (Checkpoint != Frame) continue;
				TArray<FVector4f> Particles;
				if (!TestTrue(FString::Printf(TEXT("Particle readback at frame %d"), Frame), Cloth->ReadbackParticlesSync(Particles))) return false;
				Out.Particles.Add(MoveTemp(Particles));
			}
		}
		TestTrue(TEXT("Released"), Cloth->IsReleased());
		TestFalse(TEXT("Not halted"), Cloth->IsHalted());
		Out.ReusedPoses = Actor->GetReusedPoseCount();
		Out.ReusedBounds = Cloth->GetReusedAnchorBoundsCount();
		return Out.Particles.Num() == int32(UE_ARRAY_COUNT(Checkpoints));
	};

	const TArray<int32> Saved = CSClothTest::SetFrameSavings(0);
	FRun Off, OffAgain, On;
	bool bRan = RunOnce(Off) && RunOnce(OffAgain);
	CSClothTest::SetFrameSavings(1);
	bRan = bRan && RunOnce(On);
	CSClothTest::RestoreFrameSavings(Saved);
	if (!bRan) return false;

	AddInfo(FString::Printf(TEXT("Reused poses off %d / on %d, reused anchor bounds off %d / on %d (of %d frames)"),
		Off.ReusedPoses, On.ReusedPoses, Off.ReusedBounds, On.ReusedBounds, LastFrame));
	for (int32 Index = 0; Index < int32(UE_ARRAY_COUNT(Checkpoints)); ++Index)
	{
		const double Control = CSClothTest::MaxParticleGap(Off.Particles[Index], OffAgain.Particles[Index]);
		const double Gap = CSClothTest::MaxParticleGap(Off.Particles[Index], On.Particles[Index]);
		AddInfo(FString::Printf(TEXT("Frame %d: savings off vs on max gap %.3g cm (off vs off %.3g cm)"), Checkpoints[Index], Gap, Control));
		TestTrue(FString::Printf(TEXT("Frame %d: two runs with the savings off agree exactly (%.6f cm)"), Checkpoints[Index], Control), Control == 0.0);
		TestTrue(FString::Printf(TEXT("Frame %d: the savings leave the particles where they were (%.6f cm)"), Checkpoints[Index], Gap), Gap == 0.0);
	}
	// 开关关着时两条复用的路都不走；开着时：放开头一帧要记 Body 自己播到的时刻，那一帧照旧重求，其余每帧都复用 Body 自己那次求值；
	// 停着的那几帧骨骼矩阵逐位不变，包围盒沿用。
	TestEqual(TEXT("Savings off: every pose is evaluated again in the actor's tick"), Off.ReusedPoses, 0);
	TestEqual(TEXT("Savings off: the anchor bounds are sampled every frame"), Off.ReusedBounds, 0);
	TestTrue(FString::Printf(TEXT("Savings on: the actor reuses the body's own pose evaluation (%d of %d frames)"), On.ReusedPoses, LastFrame),
		On.ReusedPoses >= LastFrame - 2);
	TestTrue(FString::Printf(TEXT("Savings on: the held pose reuses the anchor bounds (%d frames)"), On.ReusedBounds), On.ReusedBounds >= 5);
	return true;
}

// -----------------------------------------------------------------------------
// 渲染组件藏着时不交 GPU（r.CSCloth.SkipHidden）：时钟照走（照样到点放开），放开那一帧照交；显示出来接着算；开关关掉照算
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothSkipHiddenTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSim.SkipHidden",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothSkipHiddenTest::RunTest(const FString& Parameters)
{
	FCSGpuMeshCPUData Grid;
	CSClothSetup::BuildGridSnapshot(FVector2D(100.0, 100.0), FIntPoint(10, 10), FTransform(FVector(0.0, 0.0, 200.0)), false, Grid);
	FCSClothVertexBinding Binding;
	Binding.AnchorParams.Init(FVector4f(0.5f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());

	IConsoleVariable* SkipHidden = IConsoleManager::Get().FindConsoleVariable(TEXT("r.CSCloth.SkipHidden"));
	if (!TestNotNull(TEXT("r.CSCloth.SkipHidden exists"), SkipHidden)) return false;
	const int32 Saved = SkipHidden->GetInt();
	SkipHidden->Set(1, ECVF_SetByCode);

	CSClothTest::FRig Rig;
	const bool bRig = CSClothTest::MakeRig(*this, Grid, [&Binding](UCSClothSimComponent& Cloth)
	{
		Cloth.SetVertexBinding(Binding);
		Cloth.ReleaseDelay = 0.1f;   // 第 6 帧放开
	}, Rig, true);
	if (!bRig || !TestNotNull(TEXT("Render component"), Rig.Render))
	{
		SkipHidden->Set(Saved, ECVF_SetByCode);
		return false;
	}

	auto Frames = [&Rig]()
	{
		FlushRenderingCommands();
		return Rig.Cloth->GetSimulatedFrameCount();
	};
	const int32 Start = Frames();
	Rig.Render->SetVisibility(false);
	CSClothTest::Step(Rig, 12);
	const int32 Hidden = Frames() - Start;
	AddInfo(FString::Printf(TEXT("Hidden for 12 frames: %d reached the GPU, released = %d"), Hidden, Rig.Cloth->IsReleased() ? 1 : 0));
	TestTrue(TEXT("The clock keeps running while hidden (released on time)"), Rig.Cloth->IsReleased());
	TestEqual(TEXT("Only the release frame reaches the GPU while hidden"), Hidden, 1);

	Rig.Render->SetVisibility(true);
	CSClothTest::Step(Rig, 3);
	TestEqual(TEXT("Shown again: every frame reaches the GPU"), Frames() - Start, Hidden + 3);

	SkipHidden->Set(0, ECVF_SetByCode);
	Rig.Render->SetVisibility(false);
	CSClothTest::Step(Rig, 2);
	TestEqual(TEXT("r.CSCloth.SkipHidden 0: hidden frames are simulated"), Frames() - Start, Hidden + 5);
	TArray<FVector4f> Particles;
	if (TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles)))
	{
		TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
	}
	SkipHidden->Set(Saved, ECVF_SetByCode);
	return true;
}

// -----------------------------------------------------------------------------
// GPU 流体（UCSClothSimComponent::bFluidField）：身体（锚点）的速度叠进格子、压力投影；体积里的螺旋线曲线力带着布转；
// 开着流体时程序化的场不再加（RunSplit 用它代替尾流、扰动、收回段的旋涡）。
// -----------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothFluidWakeTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.FluidWake",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothFluidWakeTest::RunTest(const FString& Parameters)
{
	// 一块 50 cm 见方的布挂在宿主上（锚点 = rest × 宿主变换，始终不放开），宿主以 300 cm/s 沿 +X 走 0.5 s。一层流体只有身体速度源
	// （每秒叠 24 份），域 400 × 200 × 200 cm、10 cm 一格。之后：布扫过的那一带流体顺着 +X 走；投影后散度相对速度的尺度小；
	// 源关掉（每秒 0 份）时流体处处是 0。
	struct FResult
	{
		double MeanAlongX = 0.0;
		double RelativeDivergence = 0.0;
		double MaxSpeed = 0.0;
	};
	auto Run = [this](float SourceRate, FResult& Out)
	{
		FCSGpuMeshCPUData Grid;
		CSClothSetup::BuildGridSnapshot(FVector2D(50.0, 50.0), FIntPoint(10, 10), FTransform(FVector(0.0, 0.0, 100.0)), false, Grid);
		FCSClothVertexBinding Binding;
		Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Grid, [&Binding, SourceRate](UCSClothSimComponent& Cloth)
		{
			Cloth.SetVertexBinding(Binding);
			Cloth.Gravity = FVector::ZeroVector;
			Cloth.ReleaseDelay = 100.0f;
			Cloth.bFluidField = true;
			Cloth.FluidVoxelSize = 10.0f;
			Cloth.FluidPressureIterations = 40;
			Cloth.FluidDomain = FBox(FVector(-100.0, -100.0, 0.0), FVector(300.0, 100.0, 200.0));
			FCSClothFluidLayer Layer;
			Layer.SourceRate = SourceRate;
			Cloth.FluidLayers = { Layer };
		}, Rig)) return false;
		FVector Host = FVector::ZeroVector;
		for (int32 Frame = 0; Frame < 30; ++Frame)
		{
			Host.X += 300.0 * double(CSClothTest::FrameDt);
			Rig.Host->SetActorLocation(Host);
			CSClothTest::Step(Rig, 1);
		}
		TArray<FVector4f> Cells;
		FIntVector Dims;
		FBox Domain;
		if (!TestTrue(TEXT("Fluid readback"), Rig.Cloth->DebugReadbackFluid(0, Cells, Dims, Domain))) return false;
		if (!TestEqual(TEXT("Cell count"), Cells.Num(), Dims.X * Dims.Y * Dims.Z)) return false;
		const double Voxel = (Domain.Max.X - Domain.Min.X) / double(FMath::Max(Dims.X, 1));
		auto At = [&Cells, &Dims](int32 X, int32 Y, int32 Z) -> const FVector4f& { return Cells[(Z * Dims.Y + Y) * Dims.X + X]; };
		double SumX = 0.0, Swept = 0.0, SumDivergence = 0.0, SumSpeed = 0.0;
		for (int32 Z = 0; Z < Dims.Z; ++Z)
		{
			for (int32 Y = 0; Y < Dims.Y; ++Y)
			{
				for (int32 X = 0; X < Dims.X; ++X)
				{
					const FVector4f& Cell = At(X, Y, Z);
					const FVector Velocity(Cell.X, Cell.Y, Cell.Z);
					Out.MaxSpeed = FMath::Max(Out.MaxSpeed, Velocity.Size());
					const FVector Center = Domain.Min + (FVector(X, Y, Z) + 0.5) * Voxel;
					if (Center.X >= 0.0 && Center.X <= 150.0 && FMath::Abs(Center.Y) <= 30.0 && FMath::Abs(Center.Z - 100.0) <= 30.0)
					{
						SumX += Cell.X;
						Swept += 1.0;
					}
					if (X > 0 && Y > 0 && Z > 0 && X + 1 < Dims.X && Y + 1 < Dims.Y && Z + 1 < Dims.Z)
					{
						SumDivergence += FMath::Abs(0.5 * ((At(X + 1, Y, Z).X - At(X - 1, Y, Z).X) + (At(X, Y + 1, Z).Y - At(X, Y - 1, Z).Y)
							+ (At(X, Y, Z + 1).Z - At(X, Y, Z - 1).Z)));
						SumSpeed += Velocity.Size();
					}
				}
			}
		}
		Out.MeanAlongX = Swept > 0.0 ? SumX / Swept : 0.0;
		Out.RelativeDivergence = SumSpeed > 0.0 ? SumDivergence / SumSpeed : 0.0;
		return true;
	};
	FResult Sourced, Quiet;
	if (!Run(24.0f, Sourced) || !Run(0.0f, Quiet)) return false;
	AddInfo(FString::Printf(TEXT("Body at 300 cm/s for 0.5 s: swept band flows %.1f cm/s along +X, |div|·h / |v| = %.3f, max %.0f cm/s; without source max %.4f cm/s"),
		Sourced.MeanAlongX, Sourced.RelativeDivergence, Sourced.MaxSpeed, Quiet.MaxSpeed));
	TestTrue(FString::Printf(TEXT("The band the body swept flows along +X (%.1f cm/s)"), Sourced.MeanAlongX), Sourced.MeanAlongX > 30.0);
	TestTrue(FString::Printf(TEXT("The projection keeps the divergence small (%.3f)"), Sourced.RelativeDivergence), Sourced.RelativeDivergence < 0.35);
	TestTrue(FString::Printf(TEXT("No source, no flow (%.4f cm/s)"), Quiet.MaxSpeed), Quiet.MaxSpeed < 1e-3);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothFluidHelixTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.FluidHelix",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothFluidHelixTest::RunTest(const FString& Parameters)
{
	// 一块 140 cm 见方、离地 60 cm 的布挂在原点上方（锚点包围盒的中心就是螺旋线的竖轴），0.1 s 放开、没有绳、没有重力。
	// 一层流体没有源，只有体积里的螺旋线曲线力：一条高 1 cm、绕一圈的水平环（半径 60 cm，在域的底面 50 cm 处），跟随 100 cm/s、
	// 半径 40 cm、阻力 2 /s —— 环附近的流体顺着环绕竖轴转，布被带着转：0.5 s 后离轴 30–90 cm 的点平均绕竖轴正向转过 > 8°。
	// 另两组用程序化的扰动（FieldTurbulence 200 cm/s）、没有曲线力：开着流体时场取流体（0），布不动；关掉流体时扰动照常推布。
	auto Run = [this](bool bFluid, bool bHelix, double& OutTurnDegrees, double& OutMove)
	{
		FCSGpuMeshCPUData Grid;
		CSClothSetup::BuildGridSnapshot(FVector2D(140.0, 140.0), FIntPoint(14, 14), FTransform(FVector(0.0, 0.0, 60.0)), false, Grid);
		FCSClothVertexBinding Binding;
		Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Grid, [&Binding, bFluid, bHelix](UCSClothSimComponent& Cloth)
		{
			Cloth.SetVertexBinding(Binding);
			Cloth.Gravity = FVector::ZeroVector;
			Cloth.FieldDrag = 74.0f;
			Cloth.SwirlSpeed = 0.0f;
			Cloth.ReleaseDelay = 0.1f;
			Cloth.ReleaseVelocityScale = 0.0f;
			Cloth.AnchorMaxStiffness = 0.0f;
			Cloth.AnchorReturnStiffness = 0.0f;
			Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
			CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
			Cloth.FieldTurbulence = bHelix ? 0.0f : 200.0f;
			Cloth.FieldTurbulenceScale = 50.0f;
			Cloth.bFluidField = bFluid;
			Cloth.FluidVoxelSize = 10.0f;
			Cloth.FluidDomain = FBox(FVector(-150.0, -150.0, 50.0), FVector(150.0, 150.0, 200.0));
			FCSClothFluidLayer Layer;
			Layer.SourceRate = 0.0f;
			FCSClothHelixForce& Curve = Layer.CurveForce;
			Curve.bEnabled = bHelix;
			Curve.Scale = 100.0f;
			Curve.Follow = 1.0f;
			Curve.Suction = 0.0f;
			Curve.Orbit = 0.0f;
			Curve.MaxRadius = 40.0f;
			Curve.AirResist = 2.0f;
			Curve.HelixRadius = 60.0f;
			Curve.HelixHeight = 1.0f;
			Curve.HelixTwist = 2.0f * UE_PI;
			Curve.HelixCount = 1;
			Curve.HelixPhaseStep = 0.0f;
			Cloth.FluidLayers = { Layer };
		}, Rig)) return false;
		FCSClothSetupData Reference;
		FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
		Options.Binding = &Binding;
		if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
		CSClothTest::Step(Rig, 40);
		TArray<FVector4f> Particles;
		if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(Particles))) return false;
		TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(Particles));
		double Turn = 0.0, Ring = 0.0, Move = 0.0;
		for (int32 P = 0; P < Particles.Num(); ++P)
		{
			const FVector Rest(Reference.RestPositions[P]);
			const FVector Now(Particles[P].X, Particles[P].Y, Particles[P].Z);
			Move += (Now - Rest).Size();
			const double Radius = FVector2D(Rest.X, Rest.Y).Size();
			if (Radius < 30.0 || Radius > 90.0) continue;
			Turn += FMath::UnwindRadians(FMath::Atan2(Now.Y, Now.X) - FMath::Atan2(Rest.Y, Rest.X));
			Ring += 1.0;
		}
		OutTurnDegrees = Ring > 0.0 ? FMath::RadiansToDegrees(Turn / Ring) : 0.0;
		OutMove = Particles.Num() ? Move / Particles.Num() : 0.0;
		return true;
	};
	double HelixTurn = 0.0, HelixMove = 0.0, FluidTurn = 0.0, FluidMove = 0.0, FieldTurn = 0.0, FieldMove = 0.0;
	if (!Run(true, true, HelixTurn, HelixMove) || !Run(true, false, FluidTurn, FluidMove) || !Run(false, false, FieldTurn, FieldMove)) return false;
	AddInfo(FString::Printf(TEXT("Helix ring in the fluid: turned %.1f deg (moved %.1f cm); fluid on + turbulence: %.2f cm; fluid off + turbulence: %.1f cm"),
		HelixTurn, HelixMove, FluidMove, FieldMove));
	TestTrue(FString::Printf(TEXT("The fluid around the ring carries the cloth round the axis (%.1f deg)"), HelixTurn), HelixTurn > 8.0);
	TestTrue(FString::Printf(TEXT("With the fluid field on, the procedural turbulence is not added (%.2f cm)"), FluidMove), FluidMove < 0.5);
	TestTrue(FString::Printf(TEXT("With the fluid field off, the same turbulence moves the cloth (%.1f cm)"), FieldMove), FieldMove > 3.0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSClothForceCurvesTest,
	"PCGPlugins.ComputeShaderGenerator.ClothSplit.ForceCurves",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSClothForceCurvesTest::RunTest(const FString& Parameters)
{
	// 力的曲线资产（UCSClothForceCurves）：一块 140 cm 见方、离地 60 cm 的布 0.1 s 放开，没有绳、没有重力、没有场，只有噪声风
	// （200 cm/s、尺度 50 cm，阻力 5 /s）。引用一个资产、Wind 是平的 0：布不动；各条曲线都没有键、或 Wind 是平的 1：与不引用资产逐位相同。
	enum class EMode : uint8 { NoAsset, EmptyAsset, FollowOne, FollowZero };
	auto Run = [this](EMode Mode, TArray<FVector4f>& OutParticles, double& OutMove)
	{
		FCSGpuMeshCPUData Grid;
		CSClothSetup::BuildGridSnapshot(FVector2D(140.0, 140.0), FIntPoint(14, 14), FTransform(FVector(0.0, 0.0, 60.0)), false, Grid);
		FCSClothVertexBinding Binding;
		Binding.AnchorParams.Init(FVector4f(1.0f, 0.5f, 1.0f, 0.0f), Grid.Positions.Num());
		// 强引用拿着：MakeRig 建测试世界时会回收垃圾，只有局部变量指着的新资产会被收掉（第一版就这样崩在 FRichCurve::Eval 里）。
		TStrongObjectPtr<UCSClothForceCurves> Holder;
		UCSClothForceCurves* Curves = nullptr;
		if (Mode != EMode::NoAsset)
		{
			Holder.Reset(NewObject<UCSClothForceCurves>(GetTransientPackage()));
			Curves = Holder.Get();
			for (TFieldIterator<FStructProperty> It(UCSClothForceCurves::StaticClass()); It; ++It)
			{
				if (It->Struct == FRuntimeFloatCurve::StaticStruct()) It->ContainerPtrToValuePtr<FRuntimeFloatCurve>(Curves)->GetRichCurve()->Reset();
			}
			if (Mode == EMode::FollowOne || Mode == EMode::FollowZero)
			{
				Curves->Wind.GetRichCurve()->AddKey(0.0f, Mode == EMode::FollowOne ? 1.0f : 0.0f);
			}
		}
		CSClothTest::FRig Rig;
		if (!CSClothTest::MakeRig(*this, Grid, [&Binding, Curves](UCSClothSimComponent& Cloth)
		{
			Cloth.SetVertexBinding(Binding);
			Cloth.Gravity = FVector::ZeroVector;
			Cloth.FieldDrag = 0.0f;
			Cloth.SwirlSpeed = 0.0f;
			Cloth.ReleaseDelay = 0.1f;
			Cloth.ReleaseVelocityScale = 0.0f;
			Cloth.AnchorMaxStiffness = 0.0f;
			Cloth.AnchorReturnStiffness = 0.0f;
			Cloth.ClothRestScaleRange = FVector2D(1.0, 1.0);
			CSClothTest::SetConstantCurve(Cloth.AnchorReturn, 0.0f);
			Cloth.FieldTurbulence = 0.0f;
			Cloth.WindTurbulence = 200.0f;
			Cloth.WindTurbulenceScale = 50.0f;
			Cloth.WindNormalDrag = 5.0f;
			Cloth.WindTangentialDrag = 5.0f;
			Cloth.bFluidField = false;
			Cloth.ForceCurves = Curves;
		}, Rig)) return false;
		FCSClothSetupData Reference;
		FCSClothSetupOptions Options = CSClothTest::HostAtOriginOptions({}, false);
		Options.Binding = &Binding;
		if (!TestTrue(TEXT("CPU reference setup"), CSClothSetup::BuildFromSnapshot(Grid, Options, Reference))) return false;
		CSClothTest::Step(Rig, 40);
		if (!TestTrue(TEXT("Particle readback"), Rig.Cloth->ReadbackParticlesSync(OutParticles))) return false;
		TestTrue(TEXT("No NaN / Inf"), CSClothTest::AllFinite(OutParticles));
		double Move = 0.0;
		for (int32 P = 0; P < OutParticles.Num(); ++P)
		{
			Move += (FVector(OutParticles[P].X, OutParticles[P].Y, OutParticles[P].Z) - FVector(Reference.RestPositions[P])).Size();
		}
		OutMove = OutParticles.Num() ? Move / OutParticles.Num() : 0.0;
		return true;
	};
	TArray<FVector4f> NoAsset, Empty, One, Zero;
	double MoveNone = 0.0, MoveEmpty = 0.0, MoveOne = 0.0, MoveZero = 0.0;
	if (!Run(EMode::NoAsset, NoAsset, MoveNone) || !Run(EMode::EmptyAsset, Empty, MoveEmpty) || !Run(EMode::FollowOne, One, MoveOne)
		|| !Run(EMode::FollowZero, Zero, MoveZero)) return false;
	auto MaxDiff = [](const TArray<FVector4f>& A, const TArray<FVector4f>& B)
	{
		double Max = A.Num() == B.Num() ? 0.0 : 1e30;
		for (int32 P = 0; P < FMath::Min(A.Num(), B.Num()); ++P)
		{
			Max = FMath::Max(Max, double((FVector3f(A[P]) - FVector3f(B[P])).Size()));
		}
		return Max;
	};
	const double DiffEmpty = MaxDiff(NoAsset, Empty);
	const double DiffOne = MaxDiff(NoAsset, One);
	AddInfo(FString::Printf(TEXT("Mean move: no asset %.1f cm, empty asset %.1f, Wind 1 %.1f, Wind 0 %.3f; max diff to no asset: empty %.4f, wind 1 %.4f cm"),
		MoveNone, MoveEmpty, MoveOne, MoveZero, DiffEmpty, DiffOne));
	TestTrue(FString::Printf(TEXT("Without the asset the wind moves the cloth (%.1f cm)"), MoveNone), MoveNone > 1.0);
	TestTrue(FString::Printf(TEXT("An asset whose curves have no keys changes nothing (max %.4f cm)"), DiffEmpty), DiffEmpty < 1e-3);
	TestTrue(FString::Printf(TEXT("Wind flat at 1 changes nothing (max %.4f cm)"), DiffOne), DiffOne < 1e-3);
	TestTrue(FString::Printf(TEXT("Wind flat at 0 stops the wind from moving the cloth (%.3f cm)"), MoveZero), MoveZero < 0.05);
	return true;
}

#endif
