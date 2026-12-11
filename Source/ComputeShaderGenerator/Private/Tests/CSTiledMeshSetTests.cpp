#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "AssetCompilingManager.h"
#include "Async/TaskGraphInterfaces.h"
#include "Components/SceneComponent.h"
#include "Components/SplineComponent.h"
#include "Components/StaticMeshComponent.h"
#include "CSGpuMeshTypes.h"
#include "CSHouseActor.h"
#include "CSMesh.h"
#include "CSMeshBake.h"
#include "CSMeshOps.h"
#include "CSMeshRenderComponent.h"
#include "CSMeshWrite.h"
#include "CSTiledMeshSet.h"
#include "CSWallActor.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "MeshDescription.h"
#include "Misc/ScopeExit.h"
#include "Rendering/NaniteResources.h"
#include "RenderingThread.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshResources.h"
#include "Tests/AutomationEditorCommon.h"

namespace
{
// A sheet of Quads x Quads quads sharing their vertices, its corner at Corner: every vertex its own colour, two UV sets
// (the second by the world, a metre a unit), and the triangles' materials going round NumSlots slots.
void CSTiledMeshTests_Sheet(const FVector3f& Corner, int32 Quads, float QuadSize, int32 NumSlots, FCSGpuMeshCPUData& Out)
{
	Out.Reset();
	Out.NumTexCoordChannels = 2;
	const int32 Side = Quads + 1;
	for (int32 Y = 0; Y < Side; Y++)
	{
		for (int32 X = 0; X < Side; X++)
		{
			const FVector3f P = Corner + FVector3f(float(X) * QuadSize, float(Y) * QuadSize, float((X * 7 + Y * 3) % 5) * 10.0f);
			Out.Positions.Add(P);
			Out.Normals.Add(FVector3f::UnitZ());
			Out.Tangents.Add(FVector3f::UnitX());
			Out.TexCoordChannels[0].Add(FVector2f(float(X) / float(Quads), float(Y) / float(Quads)));
			Out.TexCoordChannels[1].Add(FVector2f(P.X, P.Y) * 0.01f);
			Out.Colors.Add(FVector4f(float((X * 37 + 11) % 256) / 255.0f, float((Y * 53 + 5) % 256) / 255.0f, float((X + Y) * 9 % 256) / 255.0f, float(255 - (X * Y) % 200) / 255.0f));
		}
	}
	for (int32 Y = 0; Y < Quads; Y++)
	{
		for (int32 X = 0; X < Quads; X++)
		{
			const uint32 A = uint32(Y * Side + X);
			const uint32 B = A + 1;
			const uint32 C = A + uint32(Side);
			const uint32 D = C + 1;
			for (const uint32 Index : { A, C, B, B, C, D }) Out.Indices.Add(Index);
			Out.TriangleMaterialSlots.Add((X + Y * 2) % NumSlots);
			Out.TriangleMaterialSlots.Add((X + Y * 2 + 1) % NumSlots);
		}
	}
}

// The sheet packed for an edit that does not wait: one UV set, as a mesh declares unless told otherwise.
TSharedRef<UCSMeshOps::FCSMeshUploadPayload> CSTiledMeshTests_Payload(const FVector3f& Corner, int32 Quads)
{
	FCSGpuMeshCPUData Sheet;
	CSTiledMeshTests_Sheet(Corner, Quads, 100.0f, 1, Sheet);
	const TSharedRef<UCSMeshOps::FCSMeshUploadPayload> Payload = MakeShared<UCSMeshOps::FCSMeshUploadPayload>();
	UCSMeshOps::BuildUploadPayload(Sheet, *Payload, 1);
	return Payload;
}

AActor* CSTiledMeshTests_Host(UWorld* World)
{
	AActor* Host = World->SpawnActor<AActor>();
	if (!Host) return nullptr;
	USceneComponent* Root = NewObject<USceneComponent>(Host, TEXT("Root"));
	Host->SetRootComponent(Root);
	Root->RegisterComponent();
	return Host;
}

// A component's mesh written without waiting, as its host would.
bool CSTiledMeshTests_Write(UCSMeshRenderComponent& Component, const TSharedRef<UCSMeshOps::FCSMeshUploadPayload>& Payload)
{
	const TArray<TObjectPtr<UMaterialInterface>> Materials = { UMaterial::GetDefaultMaterial(MD_Surface) };
	Component.MeshMaterial = Materials[0];
	return Component.WriteAsync(Materials, uint32(Payload->VertexCount), uint32(Payload->IndexCount), 1,
		[Payload](FCSMeshEditContext& Context) { UCSMeshOps::AddCopyFromSnapshotPasses(Context, *Payload); }) == CSMeshWrite::EResult::Queued;
}

// Runs what the editor's frames would for a bake: the render thread and the static mesh compiler, until Done holds or
// Seconds pass.
bool CSTiledMeshTests_Drive(double Seconds, TFunctionRef<bool()> Done)
{
	const double End = FPlatformTime::Seconds() + Seconds;
	while (FPlatformTime::Seconds() < End)
	{
		if (Done()) return true;
		FlushRenderingCommands();
		FAssetCompilingManager::Get().ProcessAsyncTasks(false);
		FPlatformProcess::Sleep(0.005f);
	}
	return Done();
}
}

// A GPU mesh with a colour a vertex, two UV sets and three materials, baked: the description the bake commits holds
// every vertex as the GPU mesh has it (position, normal, tangent, both UVs, colour) and every triangle with its
// material; then the static mesh builds with Nanite data over as many triangles. Once with the counts given, once
// with the counts read from the mesh's own counters.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSMeshBakeStreamsTest, "PCGPlugins.ComputeShaderGenerator.TiledMesh.BakeStreams",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSMeshBakeStreamsTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	const int32 NumSlots = 3;
	FCSGpuMeshCPUData Sheet;
	// Far from the origin: the bake's own origin has to carry it.
	CSTiledMeshTests_Sheet(FVector3f(120000.0f, -45000.0f, 300.0f), 8, 100.0f, NumSlots, Sheet);
	UCSMesh* GpuMesh = UCSMeshOps::AllocateGpuMesh(World, 3, 3);
	if (!TestNotNull(TEXT("GPU mesh"), GpuMesh)) return false;
	for (int32 Slot = 0; Slot < NumSlots; Slot++) GpuMesh->Materials.Add(UMaterial::GetDefaultMaterial(MD_Surface));
	if (!TestTrue(TEXT("two UV sets declared"), UCSMeshOps::EnsureTexCoordSets(GpuMesh, 2))) return false;
	if (!TestTrue(TEXT("uploaded"), UCSMeshOps::CopyFromMeshSnapshot(GpuMesh, Sheet))) return false;
	// What the GPU holds, as its streams pack it.
	FCSGpuMeshCPUData Held;
	if (!TestTrue(TEXT("read back"), GpuMesh->ReadbackMeshSync(Held))) return false;
	TestEqual(TEXT("read back: vertices"), Held.Positions.Num(), Sheet.Positions.Num());
	TestEqual(TEXT("read back: UV sets"), Held.NumTexCoordChannels, 2);
	TestEqual(TEXT("read back: colours"), Held.Colors.Num(), Sheet.Positions.Num());
	if (HasAnyErrors()) return false;

	TArray<UMaterialInterface*> Materials;
	for (const TObjectPtr<UMaterialInterface>& Material : GpuMesh->Materials) Materials.Add(Material.Get());
	for (const bool bCounted : { true, false })
	{
		const FString Case = bCounted ? TEXT("counts given") : TEXT("counts read");
		UStaticMesh* Target = CSMeshBake::NewNaniteMesh(World, Materials);
		FCSMeshBake Bake;
		if (!TestTrue(Case + TEXT(": started"), Bake.Start(*GpuMesh, bCounted ? Held.Positions.Num() : INDEX_NONE, bCounted ? Held.Indices.Num() : INDEX_NONE, Target))) return false;
		// Held back from the compiler: the description is read where the bake commits it.
		if (!TestTrue(Case + TEXT(": described"), CSTiledMeshTests_Drive(20.0, [&]()
		{
			Bake.Tick(false);
			return Bake.IsDescribed() || Bake.Stage() == FCSMeshBake::EStage::Failed;
		}) && Bake.IsDescribed())) return false;
		const FMeshDescription* Description = Target->GetMeshDescription(0);
		if (!TestNotNull(Case + TEXT(": description"), Description)) return false;
		FStaticMeshConstAttributes Attributes(*Description);
		TestEqual(Case + TEXT(": vertices"), Description->Vertices().Num(), Held.Positions.Num());
		TestEqual(Case + TEXT(": a vertex instance a vertex"), Description->VertexInstances().Num(), Held.Positions.Num());
		TestEqual(Case + TEXT(": triangles"), Description->Triangles().Num(), Held.Indices.Num() / 3);
		TestEqual(Case + TEXT(": UV channels"), Attributes.GetVertexInstanceUVs().GetNumChannels(), 2);
		TestEqual(Case + TEXT(": material slots"), Description->PolygonGroups().Num(), NumSlots);
		if (HasAnyErrors()) return false;
		const FVector3f Origin(Bake.Origin());
		TestTrue(Case + TEXT(": origin on whole centimetres, in the mesh"), Bake.Origin().X == FMath::RoundToDouble(Bake.Origin().X) && Bake.Origin().Z == FMath::RoundToDouble(Bake.Origin().Z) && FMath::Abs(Origin.X - 120400.0f) < 1.0f && FMath::Abs(Origin.Y + 44600.0f) < 1.0f);
		int32 Positions = 0;
		int32 Frames = 0;
		int32 UVs = 0;
		int32 Colors = 0;
		for (int32 V = 0; V < Held.Positions.Num(); V++)
		{
			const FVertexInstanceID Corner(V);
			Positions += (Attributes.GetVertexPositions()[FVertexID(V)] + Origin).Equals(Held.Positions[V], 0.02f) ? 0 : 1;
			Frames += Attributes.GetVertexInstanceNormals()[Corner].Equals(Held.Normals[V], 0.02f) && Attributes.GetVertexInstanceTangents()[Corner].Equals(Held.Tangents[V], 0.02f) && Attributes.GetVertexInstanceBinormalSigns()[Corner] == 1.0f ? 0 : 1;
			UVs += Attributes.GetVertexInstanceUVs().Get(Corner, 0) == Held.TexCoordChannels[0][V] && Attributes.GetVertexInstanceUVs().Get(Corner, 1) == Held.TexCoordChannels[1][V] ? 0 : 1;
			// The description's colour is linear; the static mesh build stores its sRGB bytes: the bytes the GPU mesh has.
			const FColor Built = FLinearColor(Attributes.GetVertexInstanceColors()[Corner]).ToFColor(true);
			const FVector4f& Had = Held.Colors[V];
			const FColor Wanted(uint8(FMath::RoundToInt32(Had.X * 255.0f)), uint8(FMath::RoundToInt32(Had.Y * 255.0f)), uint8(FMath::RoundToInt32(Had.Z * 255.0f)), uint8(FMath::RoundToInt32(Had.W * 255.0f)));
			Colors += Built == Wanted ? 0 : 1;
		}
		TestEqual(Case + TEXT(": vertices placed otherwise"), Positions, 0);
		TestEqual(Case + TEXT(": normals or tangents that differ"), Frames, 0);
		TestEqual(Case + TEXT(": UVs that differ, either set"), UVs, 0);
		TestEqual(Case + TEXT(": colours that differ"), Colors, 0);
		int32 Slots = 0;
		int32 Triangle = 0;
		for (const FTriangleID Id : Description->Triangles().GetElementIDs())
		{
			const FName Slot = Attributes.GetPolygonGroupMaterialSlotNames()[Description->GetTrianglePolygonGroup(Id)];
			Slots += Slot == FName(*FString::Printf(TEXT("Slot_%d"), Held.TriangleMaterialSlots[Triangle])) ? 0 : 1;
			Triangle++;
		}
		TestEqual(Case + TEXT(": triangles in another material slot"), Slots, 0);

		// On to the compiler: Nanite data over every triangle, the fallback with its colours and both UV sets.
		TestTrue(Case + TEXT(": built"), CSTiledMeshTests_Drive(120.0, [&]()
		{
			const FCSMeshBake::EStage Stage = Bake.Tick(true);
			return Stage == FCSMeshBake::EStage::Done || Stage == FCSMeshBake::EStage::Failed;
		}) && Bake.Stage() == FCSMeshBake::EStage::Done);
		TestTrue(Case + TEXT(": Nanite data"), Target->HasValidNaniteData());
		if (Target->GetRenderData() && Target->GetRenderData()->NaniteResourcesPtr.IsValid()) TestEqual(Case + TEXT(": Nanite input triangles"), int32(Target->GetRenderData()->NaniteResourcesPtr->NumInputTriangles), Held.Indices.Num() / 3);
		if (Target->GetRenderData() && Target->GetRenderData()->LODResources.Num() > 0)
		{
			const FStaticMeshLODResources& Fallback = Target->GetRenderData()->LODResources[0];
			TestEqual(Case + TEXT(": fallback UV sets"), int32(Fallback.GetNumTexCoords()), 2);
			TestTrue(Case + TEXT(": fallback keeps the colours"), Fallback.bHasColorVertexData);
			// Named so (CSMeshBake::MeshName), the build made neither, the project's r.GenerateMeshDistanceFields notwithstanding.
			TestTrue(Case + TEXT(": no distance field made"), Fallback.DistanceFieldData == nullptr);
			TestTrue(Case + TEXT(": no Lumen cards made"), Fallback.CardRepresentationData == nullptr);
		}
	}
	return true;
}

// A bake let go while its description is being made (an edit landing on a tile being baked): its task is handed over, not waited for, and
// the mesh it fills held through a garbage collection until the task is done; then let go, the next collection takes it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSMeshBakeLetGoTest, "PCGPlugins.ComputeShaderGenerator.TiledMesh.BakeLetGo",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSMeshBakeLetGoTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	TestEqual(TEXT("nothing held before"), CSMeshBake::LetGoBakesHeld(), 0);
	// 512 x 512 quads: half a million triangles take long enough to describe to be let go in the middle of it.
	FCSGpuMeshCPUData Sheet;
	CSTiledMeshTests_Sheet(FVector3f(0.0f, 0.0f, 0.0f), 512, 100.0f, 1, Sheet);
	UCSMesh* GpuMesh = UCSMeshOps::AllocateGpuMesh(World, 3, 3);
	if (!TestNotNull(TEXT("GPU mesh"), GpuMesh)) return false;
	GpuMesh->Materials.Add(UMaterial::GetDefaultMaterial(MD_Surface));
	if (!TestTrue(TEXT("uploaded"), UCSMeshOps::CopyFromMeshSnapshot(GpuMesh, Sheet))) return false;
	const TArray<UMaterialInterface*> Materials = { UMaterial::GetDefaultMaterial(MD_Surface) };
	UStaticMesh* Target = CSMeshBake::NewNaniteMesh(World, Materials);
	const TWeakObjectPtr<UStaticMesh> Weak = Target;
	TestTrue(TEXT("named for no distance field or Lumen cards"), Target->GetName().StartsWith(TEXT("LandscapeNaniteMesh")));
	TUniquePtr<FCSMeshBake> Bake = MakeUnique<FCSMeshBake>();
	if (!TestTrue(TEXT("started"), Bake->Start(*GpuMesh, Sheet.Positions.Num(), Sheet.Indices.Num(), Target))) return false;
	// The tick that sees the copies landed starts the description: let go right after it.
	if (!TestTrue(TEXT("describing"), CSTiledMeshTests_Drive(20.0, [&]()
	{
		Bake->Tick(false);
		return Bake->Stage() != FCSMeshBake::EStage::Copying;
	}) && Bake->Stage() == FCSMeshBake::EStage::Describing)) return false;
	const bool bWasRunning = !Bake->IsDescribed();
	const double Start = FPlatformTime::Seconds();
	Bake.Reset();
	const double LetGoMs = (FPlatformTime::Seconds() - Start) * 1000.0;
	Target = nullptr;
	const int32 Held = CSMeshBake::LetGoBakesHeld();
	AddInfo(FString::Printf(TEXT("let go in %.3f ms, its description %s; held: %d"), LetGoMs, bWasRunning ? TEXT("being made") : TEXT("done"), Held));
	// Done before it was let go, or just after: nothing to hold, nothing more to see.
	if (Held == 0) return true;
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	TestTrue(TEXT("its mesh held through a garbage collection while its description is made"), Weak.IsValid());
	TestTrue(TEXT("the description done, the hold let go"), CSTiledMeshTests_Drive(30.0, []() { return CSMeshBake::LetGoBakesHeld() == 0; }));
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	TestFalse(TEXT("then its mesh goes"), Weak.IsValid());
	return true;
}

// One mesh in its two forms (UCSMeshRenderComponent): written without waiting, the component draws its GPU mesh once the
// write lands; once that has stood it is frozen, and the bake is drawn where the mesh was, the GPU mesh unbound and freed
// and nothing left of it in the budget; written again, the bake stays drawn until the new write lands, then the GPU mesh;
// an edit in place of the bound mesh does the same; moved while frozen, the bake moves; unbound by its host, both go.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSMeshRenderFreezeTest, "PCGPlugins.ComputeShaderGenerator.TiledMesh.Freeze",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSMeshRenderFreezeTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	AActor* Host = CSTiledMeshTests_Host(World);
	if (!TestNotNull(TEXT("host actor"), Host)) return false;
	UCSMeshRenderComponent* Component = NewObject<UCSMeshRenderComponent>(Host, TEXT("TwoForms"));
	Component->FrozenName = TEXT("TwoFormsNanite");
	Component->SetupAttachment(Host->GetRootComponent());
	Component->RegisterComponent();
	TestTrue(TEXT("new: nothing to freeze, nothing held"), !Component->IsFrozen() && !Component->CanFreeze() && Component->GetGpuBytes() == 0 && !Component->HasGeneratedGeometry());
	// The host's tick, until the mesh is frozen (or cannot be).
	auto Freeze = [&]()
	{
		FCSMeshFreezeTick Tick;
		Tick.SettleSeconds = 0.05;
		ECSMeshFreeze Last = ECSMeshFreeze::Idle;
		const bool bEnded = CSTiledMeshTests_Drive(120.0, [&]()
		{
			Tick.Now = FPlatformTime::Seconds();
			Tick.Deadline = Tick.Now + 1.0;
			Last = Component->TickFreeze(Tick);
			return Last == ECSMeshFreeze::Frozen || Last == ECSMeshFreeze::Failed || Last == ECSMeshFreeze::Idle;
		});
		return bEnded && Last == ECSMeshFreeze::Frozen;
	};

	const FVector3f Corner(5000.0f, 2000.0f, 100.0f);
	if (!TestTrue(TEXT("written"), CSTiledMeshTests_Write(*Component, CSTiledMeshTests_Payload(Corner, 6)))) return false;
	TestTrue(TEXT("on its way: nothing drawn yet"), Component->IsWriteInFlight() && !Component->GetGpuMesh() && Component->CanFreeze() == false);
	CSMeshWrite::LandMeshWrites();
	TestTrue(TEXT("landed: the GPU mesh drawn"), !Component->IsWriteInFlight() && Component->GetGpuMesh() && Component->GetGpuMesh() == Component->GetLatestMesh() && Component->HasGeneratedGeometry());
	TestTrue(TEXT("landed: counted in the budget, and to be frozen"), Component->GetGpuBytes() > 0 && Component->CanFreeze() && !Component->IsFrozen());
	{
		// Not before it has stood.
		FCSMeshFreezeTick Tick;
		Tick.Now = FPlatformTime::Seconds();
		Tick.SettleSeconds = 3600.0;
		Tick.Deadline = Tick.Now + 1.0;
		TestTrue(TEXT("landed: the freeze waits until it has stood"), Component->TickFreeze(Tick) == ECSMeshFreeze::Waiting);
	}

	if (!TestTrue(TEXT("frozen"), Freeze())) return false;
	UStaticMeshComponent* Bake = Component->GetFrozenComponent();
	TestTrue(TEXT("frozen: drawn from the bake"), Component->IsFrozen() && Bake && Bake->GetStaticMesh() && Bake->GetStaticMesh()->HasValidNaniteData() && Component->HasGeneratedGeometry());
	TestTrue(TEXT("frozen: the GPU mesh unbound, nothing more to freeze"), !Component->GetGpuMesh() && !Component->GetLatestMesh() && !Component->CanFreeze());
	TestEqual(TEXT("frozen: nothing left in the budget"), Component->GetGpuBytes(), int64(0));
	if (Bake)
	{
		// Where the GPU mesh was: 6 quads of 1 m from the corner, heights within half a metre.
		const FBox Drawn = Bake->Bounds.GetBox();
		TestTrue(TEXT("frozen: where the GPU mesh was"), Drawn.Min.Equals(FVector(Corner), 1.0) && Drawn.Max.Equals(FVector(Corner) + FVector(600.0, 600.0, 40.0), 1.0));
		// Moved as a transform pass would have moved the GPU mesh.
		Component->MoveFrozen(FTransform(FVector(300.0, -200.0, 50.0)));
		TestTrue(TEXT("frozen: moved with its host"), Bake->Bounds.GetBox().Min.Equals(FVector(Corner) + FVector(300.0, -200.0, 50.0), 1.0));
		// Shown and hidden with the component.
		Component->SetVisibility(false);
		TestFalse(TEXT("frozen: hidden with the component"), Bake->IsVisible());
		Component->SetVisibility(true);
		TestTrue(TEXT("frozen: shown with the component"), Bake->IsVisible());
	}

	// Written again: the bake drawn until the new mesh lands.
	if (!TestTrue(TEXT("rewritten"), CSTiledMeshTests_Write(*Component, CSTiledMeshTests_Payload(Corner, 4)))) return false;
	TestTrue(TEXT("rewritten, on its way: the bake still drawn"), Bake && Bake->GetStaticMesh() != nullptr && !Component->GetGpuMesh() && !Component->IsFrozen());
	CSMeshWrite::LandMeshWrites();
	TestTrue(TEXT("rewritten, landed: the GPU mesh drawn"), Component->GetGpuMesh() && Component->GetGpuMesh() == Component->GetLatestMesh());
	TestTrue(TEXT("rewritten, landed: the bake of what it was gone"), Bake && !Bake->GetStaticMesh() && !Component->IsFrozen());
	// And frozen again, into the same component.
	if (!TestTrue(TEXT("frozen again"), Freeze())) return false;
	TestTrue(TEXT("frozen again: the same component draws the bake"), Component->IsFrozen() && Component->GetFrozenComponent() == Bake);

	// A host that edits the bound mesh in place (Tiny Glade's way): it makes the mesh room and binds it while it is still
	// empty, which leaves the bake drawn; the edit landing is what puts the GPU mesh on screen.
	UCSMesh* Own = NewObject<UCSMesh>(Component);
	const TSharedRef<UCSMeshOps::FCSMeshUploadPayload> Payload = CSTiledMeshTests_Payload(Corner, 5);
	Own->EnsureCapacitySync(Payload->VertexCount, Payload->IndexCount);
	Component->SetGpuMesh(Own);
	TestTrue(TEXT("in place, bound empty: the bake still drawn"), Bake && Bake->GetStaticMesh() != nullptr);
	TestTrue(TEXT("in place: edit accepted"), Own->EditMeshAsync([Payload](FCSMeshEditContext& Context) { UCSMeshOps::AddCopyFromSnapshotPasses(Context, *Payload); }, [](bool) {}));
	TestTrue(TEXT("in place, on its way: a write in flight, the bake still drawn"), Component->IsWriteInFlight() && Bake && Bake->GetStaticMesh() != nullptr && Component->CanFreeze());
	for (int32 Round = 0; Round < 100 && Own->IsEditInFlight(); Round++)
	{
		UCSMesh::CountedBlockingFlush();
		if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
	}
	TestTrue(TEXT("in place, landed: the GPU mesh drawn, the bake gone"), !Component->IsWriteInFlight() && Component->GetGpuMesh() == Own && Bake && !Bake->GetStaticMesh());
	if (!TestTrue(TEXT("in place: frozen"), Freeze())) return false;

	// Unbound by its host: both forms go.
	Component->SetGpuMesh(nullptr);
	TestTrue(TEXT("unbound: nothing drawn"), !Component->IsFrozen() && Bake && !Bake->GetStaticMesh() && !Component->HasGeneratedGeometry());

	// Destroyed: the bake's component with it.
	Component->DestroyComponent();
	TestFalse(TEXT("destroyed: the bake's component gone"), IsValid(Bake));
	return true;
}

// Tiles of one cell size, then another: the old tiles stay drawn while any tile of the new size over them is still to be
// written or on its way, and go once every one is settled; a cell with nothing to draw counts as settled. A write that
// lands after its tile went hands its mesh back.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSTiledMeshSetResizeTest, "PCGPlugins.ComputeShaderGenerator.TiledMesh.Resize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSTiledMeshSetResizeTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	AActor* Host = CSTiledMeshTests_Host(World);
	if (!TestNotNull(TEXT("host actor"), Host)) return false;
	UCSTiledMeshSet* Set = NewObject<UCSTiledMeshSet>(Host);
	Set->AddToRoot();
	ON_SCOPE_EXIT { Set->RemoveFromRoot(); };
	// The host's backlog.
	TSet<FIntPoint> Pending;
	FCSTiledMeshSetup Setup;
	Setup.Owner = Host;
	Setup.Parent = Host->GetRootComponent();
	Setup.MeshName = TEXT("TestTile");
	Setup.NaniteName = TEXT("TestNanite");
	Setup.IsPending = [&Pending](const FIntPoint& Key) { return Pending.Contains(Key); };
	Set->Configure(MoveTemp(Setup));
	FCSTileGrid Grid;
	Grid.Cell = 1000.0;
	Set->SetGrid(Grid);
	TestTrue(TEXT("grid: the cell a point lies in"), Grid.KeyOf(FVector2D(-1.0, 2500.0)) == FIntPoint(-1, 2));
	TestTrue(TEXT("grid: nearest the focus first, then by row"), FCSTileGrid::Before(FIntPoint(3, 3), FIntPoint(0, 0), &FVector2D::ZeroVector) == false && FCSTileGrid::Before(FIntPoint(1, 0), FIntPoint(0, 1), nullptr));

	// A tile's sheet lies inside its cell.
	auto Write = [&](const FIntPoint& Key)
	{
		FCSMeshTile* Tile = Set->Ensure(Key);
		const FBox2D Cell = Set->GetGrid().BoundsOf(Key);
		return Tile && CSTiledMeshTests_Write(*Tile->Component, CSTiledMeshTests_Payload(FVector3f(float(Cell.Min.X) + 50.0f, float(Cell.Min.Y) + 50.0f, 0.0f), 2));
	};
	auto Drawn = [&](const FString& Prefix)
	{
		int32 Count = 0;
		TInlineComponentArray<UCSMeshRenderComponent*> Components(Host);
		for (const UCSMeshRenderComponent* Component : Components) Count += Component->GetName().StartsWith(Prefix) && Component->GetGpuMesh() ? 1 : 0;
		return Count;
	};

	for (const FIntPoint& Key : { FIntPoint(0, 0), FIntPoint(1, 0), FIntPoint(0, 1), FIntPoint(1, 1) }) TestTrue(TEXT("first size: written"), Write(Key));
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("first size: tiles"), Set->Num(), 4);
	TestEqual(TEXT("first size: drawn"), Drawn(TEXT("TestTile")), 4);
	// (A name's trailing number is the engine's to make unique: the column is what a name can be told by.)
	TestTrue(TEXT("first size: named by their columns"), Set->Find(FIntPoint(1, 0)) && Set->Find(FIntPoint(1, 0))->Component && Set->Find(FIntPoint(1, 0))->Component->GetName().StartsWith(TEXT("TestTile_1_")));
	const int64 Held = Set->GpuBytes();
	TestTrue(TEXT("first size: counted in the budget"), Held > 0);
	TestEqual(TEXT("first size: nothing old to let go"), Set->ReleaseCovered(), 0);

	// Twice as wide: one tile over the four, which stay drawn until it is written and has landed.
	Grid.Cell = 2000.0;
	TestTrue(TEXT("wider: a new grid"), Set->SetGrid(Grid));
	TestFalse(TEXT("wider: the same grid again changes nothing"), Set->SetGrid(Grid));
	Pending.Add(FIntPoint(0, 0));
	TestTrue(TEXT("wider: no tile of the new size yet, the four old ones kept"), Set->Num() == 0 && Set->NumRetired() == 4);
	TestEqual(TEXT("wider: the old ones still drawn"), Drawn(TEXT("TestTile")), 4);
	TestEqual(TEXT("wider: and still counted"), Set->GpuBytes(), Held);
	TestEqual(TEXT("wider, pending: none let go"), Set->ReleaseCovered(), 0);
	TestTrue(TEXT("wider: written"), Write(FIntPoint(0, 0)));
	Pending.Remove(FIntPoint(0, 0));
	TestEqual(TEXT("wider, on its way: none let go"), Set->ReleaseCovered(), 0);
	TestEqual(TEXT("wider, on its way: the old ones still drawn"), Drawn(TEXT("TestTile")), 4);
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("wider, landed: all four let go"), Set->ReleaseCovered(), 4);
	TestTrue(TEXT("wider, landed: only the new tile left"), Set->Num() == 1 && Set->NumRetired() == 0 && Drawn(TEXT("TestTile")) == 1);

	// A quarter as wide: sixteen cells over the one old tile, of which only two have anything to draw.
	Grid.Cell = 500.0;
	Set->SetGrid(Grid);
	Pending.Add(FIntPoint(0, 0));
	Pending.Add(FIntPoint(3, 3));
	TestTrue(TEXT("narrower: the old tile kept"), Set->NumRetired() == 1 && Drawn(TEXT("TestTile")) == 1);
	TestTrue(TEXT("narrower: first written"), Write(FIntPoint(0, 0)));
	Pending.Remove(FIntPoint(0, 0));
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("narrower, one of two written: the old tile stays"), Set->ReleaseCovered(), 0);
	TestEqual(TEXT("narrower, one of two written: both drawn"), Drawn(TEXT("TestTile")), 2);
	TestTrue(TEXT("narrower: second written"), Write(FIntPoint(3, 3)));
	Pending.Remove(FIntPoint(3, 3));
	TestEqual(TEXT("narrower, second on its way: the old tile stays"), Set->ReleaseCovered(), 0);
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("narrower, both landed: the old tile goes"), Set->ReleaseCovered(), 1);
	TestTrue(TEXT("narrower, both landed: the two new tiles left"), Set->Num() == 2 && Set->NumRetired() == 0 && Drawn(TEXT("TestTile")) == 2);

	// A tile removed while its write is on its way: the write lands nowhere and its mesh goes back.
	TestTrue(TEXT("removed: written"), Write(FIntPoint(1, 1)));
	Set->Remove(FIntPoint(1, 1));
	CSMeshWrite::LandMeshWrites();
	TestTrue(TEXT("removed: gone, the others as they were"), Set->Num() == 2 && Drawn(TEXT("TestTile")) == 2 && CSMeshWrite::MeshWritesInFlight() == 0);

	Set->Clear();
	TestTrue(TEXT("cleared: nothing left"), Set->Num() == 0 && Set->NumRetired() == 0 && Drawn(TEXT("TestTile")) == 0 && Set->GpuBytes() == 0);
	return true;
}

// Tiny Glade on the same rule (ACSGpuMeshActor::bBakeNanite): a wall's body, once it has stood, is drawn from its bake with its GPU
// mesh freed, and the wall does not take that for a lost mesh; edited, the bake stays drawn until the new body has landed, then goes,
// and the body freezes again; with the switch off, the next reevaluation writes the GPU mesh back. A house moved while frozen takes its
// bake with it and rebuilds nothing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSTinyGladeFreezeTest, "PCGPlugins.ComputeShaderGenerator.TiledMesh.TinyGladeFreeze",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSTinyGladeFreezeTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	// The editor's frames for one actor: its tick, the render thread, the tails of its edits, the static mesh compiler.
	auto Drive = [](AActor* Actor, double Seconds, TFunctionRef<bool()> Done)
	{
		return CSTiledMeshTests_Drive(Seconds, [&]()
		{
			Actor->Tick(0.0f);
			if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			return Done();
		});
	};
	auto Land = [](const UCSMeshRenderComponent* Component)
	{
		for (int32 Round = 0; Round < 100 && Component->IsWriteInFlight(); Round++)
		{
			UCSMesh::CountedBlockingFlush();
			if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		}
	};

	// ---- A wall: the default L-shaped spline.
	ACSWallActor* Wall = World->SpawnActor<ACSWallActor>(FVector(1000.0, 1000.0, 0.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("wall"), Wall)) return false;
	UCSMeshRenderComponent* Body = Wall->GetTinyGladeMeshComponent();
	if (!TestNotNull(TEXT("wall body component"), Body)) return false;
	TestTrue(TEXT("wall: body built"), Wall->GetBodyTriangleCount() > 0);
	Land(Body);
	// Off, nothing freezes however long it stands.
	TestFalse(TEXT("wall, switch off: stays a GPU mesh"), Drive(Wall, 1.0, [&]() { return Body->IsFrozen(); }));
	Wall->bBakeNanite = true;
	TestTrue(TEXT("wall: frozen once it has stood"), Drive(Wall, 120.0, [&]() { return Body->IsFrozen(); }));
	TestTrue(TEXT("wall, frozen: drawn from its bake, the GPU mesh freed"), Body->GetFrozenComponent() && Body->GetFrozenComponent()->GetStaticMesh() && !Body->GetGpuMesh() && Body->GetGpuBytes() == 0);
	const int32 Uploads = Wall->GetBodyUploadCount();
	Wall->ReevaluateSite();
	TestEqual(TEXT("wall, frozen: a reevaluation uploads nothing"), Wall->GetBodyUploadCount(), Uploads);
	TestTrue(TEXT("wall, frozen: still frozen after it"), Body->IsFrozen());

	// Edited: the far end dragged out. Nothing blinks: the bake stays until the new body has landed. (The wall's bricks and vines may
	// wait on the render thread in the same update, which lands the body there and then.)
	Wall->GetSpline()->SetLocationAtSplinePoint(2, FVector(600.0, 800.0, 0.0), ESplineCoordinateSpace::Local, true);
	Wall->FlushPendingUpdate();
	TestEqual(TEXT("wall, edited: one upload"), Wall->GetBodyUploadCount(), Uploads + 1);
	const bool bBakeShown = Body->GetFrozenComponent() && Body->GetFrozenComponent()->GetStaticMesh() != nullptr;
	const bool bBodyShown = !Body->IsWriteInFlight() && Body->GetGpuMesh() && !Body->GetGpuMesh()->IsEmpty();
	TestTrue(FString::Printf(TEXT("wall, edited: never blank (bake %d, landed body %d, write on its way %d)"), bBakeShown, bBodyShown, Body->IsWriteInFlight()), Body->IsWriteInFlight() ? bBakeShown : bBodyShown);
	Land(Body);
	TestTrue(TEXT("wall, edited, landed: the GPU mesh drawn, the bake gone"), Body->GetGpuMesh() && !Body->GetGpuMesh()->IsEmpty() && Body->GetFrozenComponent() && !Body->GetFrozenComponent()->GetStaticMesh());
	TestTrue(TEXT("wall, edited: frozen again"), Drive(Wall, 120.0, [&]() { return Body->IsFrozen(); }));

	// Switched off: frozen no longer counts, and the next reevaluation writes the GPU mesh back.
	Wall->bBakeNanite = false;
	Wall->ReevaluateSite();
	TestEqual(TEXT("wall, switched off: written again"), Wall->GetBodyUploadCount(), Uploads + 2);
	Land(Body);
	TestTrue(TEXT("wall, switched off: a GPU mesh again"), Body->GetGpuMesh() && !Body->IsFrozen() && Body->GetFrozenComponent() && !Body->GetFrozenComponent()->GetStaticMesh());

	// ---- A house: frozen, then moved.
	ACSHouseActor* House = World->SpawnActor<ACSHouseActor>(FVector(4000.0, 2000.0, 0.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("house"), House)) return false;
	House->bBakeNanite = true;
	House->ReevaluateSite();
	UCSMeshRenderComponent* HouseBody = House->GetTinyGladeMeshComponent();
	if (!TestNotNull(TEXT("house body component"), HouseBody)) return false;
	if (!TestTrue(TEXT("house: body frozen once it has stood"), Drive(House, 120.0, [&]() { return HouseBody->IsFrozen(); }))) return false;
	const FVector Before = HouseBody->GetFrozenComponent()->Bounds.GetBox().GetCenter();
	const FVector Step(500.0, 300.0, 0.0);
	House->SetActorLocation(House->GetActorLocation() + Step);
	House->ReevaluateSite();
	TestTrue(TEXT("house, moved: still frozen, nothing rebuilt"), HouseBody->IsFrozen() && !HouseBody->GetGpuMesh() && !HouseBody->IsWriteInFlight());
	const FVector After = HouseBody->GetFrozenComponent()->Bounds.GetBox().GetCenter();
	TestTrue(FString::Printf(TEXT("house, moved: its bake went with it (%s)"), *(After - Before).ToString()), (After - Before).Equals(Step, 1.0));
	return true;
}

// A component's mesh written bigger and smaller without waiting (CityEditGpu A9, CSMeshWrite.h): its first mesh is made to
// measure; a write that outgrows it goes into a new mesh with room to grow (UCSMesh::ReserveCount), and the writes after it
// that fit, a smaller one too, go into that mesh in place, until one outgrows the room. A write superseding one still on its way
// gets the room too; once the component has let its meshes go, its next mesh is made to measure again. Every mesh draws what
// was written, not the room; no write waits for the render thread.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSMeshWriteRoomTest, "PCGPlugins.ComputeShaderGenerator.TiledMesh.WriteRoom",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSMeshWriteRoomTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	AActor* Host = CSTiledMeshTests_Host(World);
	if (!TestNotNull(TEXT("host actor"), Host)) return false;
	UCSMeshRenderComponent* Component = NewObject<UCSMeshRenderComponent>(Host, TEXT("Grows"));
	Component->SetupAttachment(Host->GetRootComponent());
	Component->RegisterComponent();
	const FVector3f Corner(-3000.0f, 7000.0f, 50.0f);

	// A sheet of Quads x Quads written and landed: the mesh drawn after it, which draws what was written.
	auto Write = [&](const FString& Case, int32 Quads) -> UCSMesh*
	{
		const TSharedRef<UCSMeshOps::FCSMeshUploadPayload> Payload = CSTiledMeshTests_Payload(Corner, Quads);
		const int64 Flushes = UCSMesh::GetBlockingFlushCount();
		TestTrue(Case + TEXT(": written"), CSTiledMeshTests_Write(*Component, Payload));
		TestEqual(Case + TEXT(": without waiting"), UCSMesh::GetBlockingFlushCount() - Flushes, int64(0));
		CSMeshWrite::LandMeshWrites();
		UCSMesh* Mesh = Component->GetGpuMesh();
		uint32 Vertices = 0;
		uint32 Indices = 0;
		const bool bCounted = Mesh && Mesh == Component->GetLatestMesh() && !Component->IsWriteInFlight() && Mesh->GetCountsSync(Vertices, Indices);
		TestTrue(FString::Printf(TEXT("%s: drawn, what was written (%u of %d vertices, %u of %d indices)"), *Case, Vertices, Payload->VertexCount, Indices, Payload->IndexCount),
			bCounted && Vertices == uint32(Payload->VertexCount) && Indices == uint32(Payload->IndexCount));
		return Mesh;
	};
	// The room AllocateAndEditAsync makes for Indices indices: whole triangles.
	auto IndexRoom = [](int32 Indices) { return (UCSMesh::ReserveCount(Indices) + 2) / 3 * 3; };

	UCSMesh* First = Write(TEXT("first"), 4);
	if (!First) return false;
	TestTrue(TEXT("first: made to measure"), First->GetVertexCapacity() == 25 && First->GetIndexCapacity() == 96);

	UCSMesh* Roomy = Write(TEXT("outgrown"), 5);
	if (!Roomy) return false;
	TestTrue(TEXT("outgrown: a new mesh"), Roomy != First);
	TestTrue(FString::Printf(TEXT("outgrown: with room to grow (%d / %d)"), Roomy->GetVertexCapacity(), Roomy->GetIndexCapacity()),
		Roomy->GetVertexCapacity() == UCSMesh::ReserveCount(36) && Roomy->GetIndexCapacity() == IndexRoom(150));
	const uint32 RoomyGeneration = Roomy->GetGeneration();

	TestTrue(TEXT("grown within the room: the same mesh, in place"), Write(TEXT("grown within the room"), 8) == Roomy && Roomy->GetGeneration() != RoomyGeneration);
	TestTrue(TEXT("shrunk: the same mesh, in place"), Write(TEXT("shrunk"), 2) == Roomy);
	TestTrue(TEXT("in place: the room as it was"), Roomy->GetVertexCapacity() == UCSMesh::ReserveCount(36) && Roomy->GetIndexCapacity() == IndexRoom(150));

	// Past the room on the indices alone: 1681 vertices still fit, 9600 indices do not.
	UCSMesh* Roomier = Write(TEXT("past the room"), 40);
	if (!Roomier) return false;
	TestTrue(FString::Printf(TEXT("past the room: a new mesh with room for it (%d / %d)"), Roomier->GetVertexCapacity(), Roomier->GetIndexCapacity()),
		Roomier != Roomy && Roomier->GetVertexCapacity() == UCSMesh::ReserveCount(1681) && Roomier->GetIndexCapacity() == IndexRoom(9600));
	TestTrue(TEXT("grown within the new room: in place"), Write(TEXT("grown within the new room"), 45) == Roomier);

	// The meshes let go (as a freeze does): the next one is the component's first again.
	Component->ReleaseContent();
	UCSMesh* Again = Write(TEXT("after letting go"), 3);
	if (!Again) return false;
	TestTrue(TEXT("after letting go: made to measure"), Again != Roomier && Again->GetVertexCapacity() == 16 && Again->GetIndexCapacity() == 54);

	// A write in place on its way, superseded (as the ground's writes do): the new mesh has the room.
	const TSharedRef<UCSMeshOps::FCSMeshUploadPayload> Small = CSTiledMeshTests_Payload(Corner, 3);
	TestTrue(TEXT("superseding: the first one in place"), CSTiledMeshTests_Write(*Component, Small) && Again->IsEditInFlight());
	const TArray<TObjectPtr<UMaterialInterface>> Materials = { UMaterial::GetDefaultMaterial(MD_Surface) };
	TestTrue(TEXT("superseding: written"), Component->WriteAsync(Materials, uint32(Small->VertexCount), uint32(Small->IndexCount), 1,
		[Small](FCSMeshEditContext& Context) { UCSMeshOps::AddCopyFromSnapshotPasses(Context, *Small); }, nullptr, /*bSupersede*/ true) == CSMeshWrite::EResult::Queued);
	UCSMesh* Superseding = Component->GetLatestMesh();
	TestTrue(TEXT("superseding: into a new mesh with room"), Superseding && Superseding != Again && Superseding->GetVertexCapacity() == UCSMesh::ReserveCount(16));
	CSMeshWrite::LandMeshWrites();
	TestTrue(TEXT("superseding, landed: it is drawn"), Component->GetGpuMesh() == Superseding && !Component->IsWriteInFlight());
	return true;
}

#endif
