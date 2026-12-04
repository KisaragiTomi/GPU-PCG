#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "AssetCompilingManager.h"
#include "Async/TaskGraphInterfaces.h"
#include "Components/SceneComponent.h"
#include "CSGpuMeshTypes.h"
#include "CSMesh.h"
#include "CSMeshOps.h"
#include "CSMeshRenderComponent.h"
#include "CSMeshWrite.h"
#include "CSTiledMeshSet.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Math/RandomStream.h"
#include "Misc/ScopeExit.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"

namespace
{
// A sheet of Quads x Quads quads of a metre, its corner at Corner, packed for an edit that does not wait (one UV set).
TSharedRef<UCSMeshOps::FCSMeshUploadPayload> CSTiledMeshCountsTests_Payload(const FVector3f& Corner, int32 Quads)
{
	FCSGpuMeshCPUData Sheet;
	Sheet.NumTexCoordChannels = 2;
	const int32 Side = Quads + 1;
	for (int32 Y = 0; Y < Side; Y++)
	{
		for (int32 X = 0; X < Side; X++)
		{
			const FVector3f P = Corner + FVector3f(float(X) * 100.0f, float(Y) * 100.0f, float((X * 7 + Y * 3) % 5) * 10.0f);
			Sheet.Positions.Add(P);
			Sheet.Normals.Add(FVector3f::UnitZ());
			Sheet.Tangents.Add(FVector3f::UnitX());
			Sheet.TexCoordChannels[0].Add(FVector2f(float(X) / float(Quads), float(Y) / float(Quads)));
			Sheet.TexCoordChannels[1].Add(FVector2f(P.X, P.Y) * 0.01f);
			Sheet.Colors.Add(FVector4f(1.0f, 1.0f, 1.0f, 1.0f));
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
			for (const uint32 Index : { A, C, B, B, C, D }) Sheet.Indices.Add(Index);
			Sheet.TriangleMaterialSlots.Add(0);
			Sheet.TriangleMaterialSlots.Add(0);
		}
	}
	const TSharedRef<UCSMeshOps::FCSMeshUploadPayload> Payload = MakeShared<UCSMeshOps::FCSMeshUploadPayload>();
	UCSMeshOps::BuildUploadPayload(Sheet, *Payload, 1);
	return Payload;
}

// A component's mesh written without waiting, as its host would (superseding: a write still on its way is left to land).
CSMeshWrite::EResult CSTiledMeshCountsTests_Write(UCSMeshRenderComponent& Component, const TSharedRef<UCSMeshOps::FCSMeshUploadPayload>& Payload, bool bSupersede)
{
	const TArray<TObjectPtr<UMaterialInterface>> Materials = { UMaterial::GetDefaultMaterial(MD_Surface) };
	Component.MeshMaterial = Materials[0];
	return Component.WriteAsync(Materials, uint32(Payload->VertexCount), uint32(Payload->IndexCount), 1,
		[Payload](FCSMeshEditContext& Context) { UCSMeshOps::AddCopyFromSnapshotPasses(Context, *Payload); }, nullptr, bSupersede);
}

// What the editor's frames run for edits and bakes: the render thread, the tails of edits on the game thread, the static mesh compiler;
// until Done holds or Seconds pass.
bool CSTiledMeshCountsTests_Drive(double Seconds, TFunctionRef<bool()> Done)
{
	const double End = FPlatformTime::Seconds() + Seconds;
	while (FPlatformTime::Seconds() < End)
	{
		if (Done()) return true;
		FlushRenderingCommands();
		if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		FAssetCompilingManager::Get().ProcessAsyncTasks(false);
		FPlatformProcess::Sleep(0.002f);
	}
	return Done();
}
}

// CityEditGpu wave 9 F8 (CSTiledMeshSet.h, "Counts follow changes"): what a tiled set counts (NumFrozen, GpuBytes) and keeps as waiting to
// freeze (GetFreezing), as its tiles' components tell it, is what a walk over every tile finds (CheckCountsForTest) after each step of a
// random run of what hosts do: write a tile without waiting (superseding or not, refused as busy), land the writes, edit a bound mesh in
// place, step freezing part of the way or until a tile stands frozen, release a tile's content, remove a tile, change the grid's cell
// size, let old tiles go as the backlog moves, clear. A tile that begins to wait wakes its host (FCSTiledMeshSetup::OnFreezing).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSTiledMeshCountsTest, "PCGPlugins.ComputeShaderGenerator.TiledMesh.Counts",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSTiledMeshCountsTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	AActor* Host = World->SpawnActor<AActor>();
	if (!TestNotNull(TEXT("host actor"), Host)) return false;
	USceneComponent* Root = NewObject<USceneComponent>(Host, TEXT("Root"));
	Host->SetRootComponent(Root);
	Root->RegisterComponent();
	UCSTiledMeshSet* Set = NewObject<UCSTiledMeshSet>(Host);
	Set->AddToRoot();
	// The host's backlog, and how many times the set woke it.
	TSet<FIntPoint> Pending;
	int32 Woken = 0;
	ON_SCOPE_EXIT
	{
		Set->Clear();
		Set->Configure(FCSTiledMeshSetup());
		Set->RemoveFromRoot();
	};
	FCSTiledMeshSetup Setup;
	Setup.Owner = Host;
	Setup.Parent = Root;
	Setup.MeshName = TEXT("CountTile");
	Setup.NaniteName = TEXT("CountNanite");
	Setup.IsPending = [&Pending](const FIntPoint& Key) { return Pending.Contains(Key); };
	Setup.OnFreezing = [&Woken]() { Woken++; };
	Set->Configure(MoveTemp(Setup));
	const double Cells[] = { 1000.0, 2000.0, 500.0 };
	int32 CellIndex = 0;
	FCSTileGrid Grid;
	Grid.Cell = Cells[CellIndex];
	Set->SetGrid(Grid);

	auto Check = [&](int32 Step, const TCHAR* What)
	{
		FString Difference;
		if (Set->CheckCountsForTest(Difference)) return true;
		AddError(FString::Printf(TEXT("step %d (%s): %s"), Step, What, *Difference));
		return false;
	};
	// A freeze step of each component waiting (at most Most of them), as the actor's tick takes them; bUntilFrozen: each until it stands
	// frozen, fails, or has nothing to freeze.
	auto StepFreezing = [&](int32 Most, bool bUntilFrozen)
	{
		TArray<UCSMeshRenderComponent*> Components;
		Set->GetFreezing(Components);
		if (Components.Num() > Most) Components.SetNum(Most);
		for (UCSMeshRenderComponent* Component : Components)
		{
			FCSMeshFreezeTick Tick;
			Tick.SettleSeconds = 0.0;
			auto Once = [&]()
			{
				if (!IsValid(Component) || !Component->CanFreeze()) return true;
				Tick.Now = FPlatformTime::Seconds();
				Tick.Deadline = Tick.Now + 0.5;
				const ECSMeshFreeze Result = Component->TickFreeze(Tick);
				return Result == ECSMeshFreeze::Frozen || Result == ECSMeshFreeze::Failed || Result == ECSMeshFreeze::Idle;
			};
			if (bUntilFrozen) CSTiledMeshCountsTests_Drive(30.0, Once);
			else Once();
		}
	};

	FRandomStream Random(20261126);
	const int32 Steps = 240;
	int32 Results[3] = { 0, 0, 0 };
	int32 MostFrozen = 0;
	int32 MostRetired = 0;
	int32 InPlace = 0;
	for (int32 Step = 0; Step < Steps; Step++)
	{
		// Keys over the same 4 x 4 cells whatever the size, so that tiles are written again, frozen, released and retired over and over.
		const FIntPoint Key(Random.RandRange(0, 3), Random.RandRange(0, 3));
		const int32 Roll = Random.RandRange(0, 99);
		const TCHAR* What = TEXT("");
		TArray<UCSMeshRenderComponent*> WaitedBefore;
		Set->GetFreezing(WaitedBefore);
		const int32 WokenBefore = Woken;
		if (Roll < 30)
		{
			What = TEXT("write");
			FCSMeshTile* Tile = Set->Ensure(Key);
			if (!TestTrue(TEXT("a tile to write"), Tile && Tile->Component)) return false;
			// Within its cell at every size (500 cm the narrowest).
			const FBox2D Cell = Set->GetGrid().BoundsOf(Key);
			const CSMeshWrite::EResult Result = CSTiledMeshCountsTests_Write(*Tile->Component, CSTiledMeshCountsTests_Payload(FVector3f(float(Cell.Min.X) + 50.0f, float(Cell.Min.Y) + 50.0f, 0.0f), Random.RandRange(1, 4)), Random.RandRange(0, 1) == 1);
			Results[Result == CSMeshWrite::EResult::Queued ? 0 : Result == CSMeshWrite::EResult::Busy ? 1 : 2]++;
		}
		else if (Roll < 45)
		{
			What = TEXT("land");
			CSMeshWrite::LandMeshWrites();
		}
		else if (Roll < 52)
		{
			// Tiny Glade's way: the bound mesh edited in place, seen as the edit lands.
			What = TEXT("in place");
			TArray<UCSMeshRenderComponent*> Components;
			Set->GetComponents(Components);
			UCSMeshRenderComponent* Component = Components.Num() > 0 ? Components[Random.RandRange(0, Components.Num() - 1)] : nullptr;
			UCSMesh* Mesh = Component ? Component->GetGpuMesh() : nullptr;
			const FCSMeshResident* Resident = Mesh ? Mesh->GetResidentPtr() : nullptr;
			if (Mesh && Mesh->GetOuter() == Component && Resident && Resident->IsAllocated() && !Component->IsWriteInFlight())
			{
				const TSharedRef<UCSMeshOps::FCSMeshUploadPayload> Payload = CSTiledMeshCountsTests_Payload(FVector3f(50.0f, 50.0f, 0.0f), 1);
				if (Mesh->EditMeshAsync([Payload](FCSMeshEditContext& Context) { UCSMeshOps::AddCopyFromSnapshotPasses(Context, *Payload); }, [](bool) {}))
				{
					InPlace++;
					for (int32 Round = 0; Round < 100 && Mesh->IsEditInFlight(); Round++)
					{
						UCSMesh::CountedBlockingFlush();
						if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
					}
				}
			}
		}
		else if (Roll < 60)
		{
			What = TEXT("freeze, a step");
			StepFreezing(4, false);
		}
		else if (Roll < 64)
		{
			What = TEXT("freeze");
			CSMeshWrite::LandMeshWrites();
			StepFreezing(2, true);
		}
		else if (Roll < 72)
		{
			What = TEXT("release content");
			TArray<UCSMeshRenderComponent*> Components;
			Set->GetComponents(Components);
			if (Components.Num() > 0) Components[Random.RandRange(0, Components.Num() - 1)]->ReleaseContent();
		}
		else if (Roll < 80)
		{
			What = TEXT("remove");
			Set->Remove(Key);
		}
		else if (Roll < 84)
		{
			What = TEXT("grid");
			CellIndex = (CellIndex + Random.RandRange(1, 2)) % 3;
			Grid.Cell = Cells[CellIndex];
			Set->SetGrid(Grid);
		}
		else if (Roll < 92)
		{
			What = TEXT("release covered");
			Set->ReleaseCovered();
		}
		else
		{
			What = TEXT("backlog");
			if (Pending.Contains(Key)) Pending.Remove(Key);
			else Pending.Add(Key);
		}
		if (!Check(Step, What)) return false;
		// A tile that began to wait woke its host.
		TArray<UCSMeshRenderComponent*> WaitedAfter;
		Set->GetFreezing(WaitedAfter);
		bool bBegan = false;
		for (const UCSMeshRenderComponent* Component : WaitedAfter) bBegan |= !WaitedBefore.Contains(Component);
		if (bBegan && !TestTrue(FString::Printf(TEXT("step %d (%s): a tile that begins to wait wakes its host"), Step, What), Woken > WokenBefore)) return false;
		MostFrozen = FMath::Max(MostFrozen, Set->NumFrozen());
		MostRetired = FMath::Max(MostRetired, Set->NumRetired());
	}

	// Everything landed and frozen.
	CSMeshWrite::LandMeshWrites();
	if (!Check(Steps, TEXT("all landed"))) return false;
	StepFreezing(64, true);
	if (!Check(Steps + 1, TEXT("all frozen"))) return false;
	MostFrozen = FMath::Max(MostFrozen, Set->NumFrozen());
	AddInfo(FString::Printf(TEXT("%d steps: %d writes queued, %d busy, %d refused, %d edits in place; at most %d tiles frozen and %d of old grids; woken %d times"),
		Steps, Results[0], Results[1], Results[2], InPlace, MostFrozen, MostRetired, Woken));
	TestTrue(TEXT("the run froze tiles"), MostFrozen > 0);
	TestTrue(TEXT("the run kept tiles of old grids"), MostRetired > 0);
	TestTrue(TEXT("the run edited bound meshes in place"), InPlace > 0);
	TestTrue(TEXT("the run woke its host"), Woken > 0);

	Set->Clear();
	if (!Check(Steps + 2, TEXT("cleared"))) return false;
	TestTrue(TEXT("cleared: nothing counted"), Set->NumFrozen() == 0 && Set->GpuBytes() == 0 && Set->NumFreezing() == 0);
	return true;
}

#endif
