#include "Misc/AutomationTest.h"
#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
#include "CSPlaneDeformInternal.h"
#include "CSPlaneDeformTeacher.h"
#include "MLScatterRock.h"
#include "PlaneDeformModel/PDModelPackage.h"
#include "RenderingThread.h"
#include "HAL/PlatformProcess.h"
#include "Tests/AutomationEditorCommon.h"
#include "Landscape.h"
#include "LandscapeInfo.h"
#include "LandscapeEdit.h"
#include "LandscapeEditLayer.h"
#include "LandscapeComponent.h"
#include "LandscapeStreamingProxy.h"
#include "WorldPartition/WorldPartition.h"
#include "EngineUtils.h"
#include "Editor.h"
#include "LevelEditorSubsystem.h"
#include "WorldPartition/WorldPartitionHelpers.h"
#include "WorldPartition/WorldPartitionHandle.h"
#include "WorldPartition/WorldPartitionActorDescInstance.h"
#include "LevelEditorViewport.h"
#include "Interfaces/IPluginManager.h"
#include "Components/BoxComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "ScopedTransaction.h"

static UMLScatterSettings& TestSettings(AMLScatter* Tool)
{
	if (!Tool->Configuration || Tool->Configuration->GetOuter()!=Tool) Tool->Configuration=NewObject<UMLScatterSettings>(Tool);
	return *Tool->Configuration;
}
/** The test stub instead of the model (rocks at x = -96, 0, 96 m on each tile's centre row; the last at half size) and a box over everything. */
static UMLScatterSettings& StubSettings(AMLScatter* Tool,float Seconds=.2f)
{
	auto& C=TestSettings(Tool); Tool->TestStubSeconds=Seconds; C.ReductionIterations=4; C.SmoothingIterations=0;
	Tool->GeneratorBounds->SetWorldLocation(FVector::ZeroVector); Tool->GeneratorBounds->SetBoxExtent(FVector(1e7,1e7,1e6));
	return C;
}
static void SetBox(AMLScatter* Tool,double MinX,double MaxX)
{
	Tool->GeneratorBounds->SetWorldLocation(FVector((MinX+MaxX)*.5,0,0)); Tool->GeneratorBounds->SetBoxExtent(FVector((MaxX-MinX)*.5,1e7,1e6));
}
static int32 WorldRocks(UWorld* World)
{
	int32 Count=0; for (TActorIterator<AMLScatterRock> It(World);It;++It) if (IsValid(*It)) ++Count;
	return Count;
}

static int32 BeginTestSculptStroke()
{
	return GEditor->BeginTransaction(FText::Format(NSLOCTEXT("UnrealEd","LandscapeMode_EditTransaction","Landscape Editing: {0}"),FText::FromString(TEXT("Sculpt"))));
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDCoordinates,"PCGPlugins.MLScatter.Coordinates",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDCoordinates::RunTest(const FString& Parameters)
{
	using namespace CSPlaneDeform;
	FMLScatterPlacement P; P.AssetIndex=3;
	P.Transform=FTransform(FRotator(17,43,-9),FVector(12000,-53000,8123),FVector(.7,1.2,2));
	const auto G=SourcePose(P); const FTransform Roundtrip=UnrealPose(G);
	TestEqual(TEXT("Asset ID"),G.Origin.W,3.f);
	for (FVector V:{FVector::ZeroVector,FVector(100,0,0),FVector(0,100,0),FVector(0,0,100)}) TestTrue(TEXT("Y-up metre conversion preserves the world transform"),Roundtrip.TransformPosition(V).Equals(P.Transform.TransformPosition(V),.02));
	FLibrary L; FString Error;
	TestTrue(*Error,LoadLibrary(L,Error)); TestEqual(TEXT("Five source meshes"),L.Assets.Num(),5);
	TestEqual(TEXT("Closed collision triangles"),L.Triangles.Num()/3,44306);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDTilePriority,"PCGPlugins.MLScatter.ViewportPriority",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDTilePriority::RunTest(const FString& Parameters)
{
	using namespace CSPlaneDeform;
	TArray<FTile> Tiles;
	FTile Far; Far.Bounds=FBox(FVector(100,-1,-1),FVector(110,1,1)); Tiles.Add(Far);
	FTile Near; Near.Bounds=FBox(FVector(10,-1,-1),FVector(20,1,1)); Tiles.Add(Near);
	FTile Behind; Behind.Bounds=FBox(FVector(-3,-1,-1),FVector(-2,1,1)); Tiles.Add(Behind);
	FTile Peak; Peak.Bounds=FBox(FVector(40,-1,4999),FVector(50,1,5001)); Tiles.Add(Peak);
	TestEqual(TEXT("Nearest tile first, even behind the camera"),SelectTile(Tiles,FVector::ZeroVector),2);
	TestEqual(TEXT("Camera height does not reorder tiles by ground distance"),SelectTile(Tiles,FVector(14,0,5000)),1);
	TestEqual(TEXT("Moving the camera reprioritizes pending work"),SelectTile(Tiles,FVector(120,0,0)),0);
	TestEqual(TEXT("Map distance ignores height"),TileDistance(Peak,FVector(45,0,0)),0.);
	TestEqual(TEXT("Empty queue"),SelectTile({},FVector::ZeroVector),INDEX_NONE);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDGpu,"PCGPlugins.MLScatter.GpuSelection",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDGpu::RunTest(const FString& Parameters)
{
	using namespace CSPlaneDeform;
	for (float Limit:{3.f,1.f})
	{
		auto I=MakeShared<FInput,ESPMode::ThreadSafe>(); I->Library=MakeShared<FLibrary,ESPMode::ThreadSafe>();
		auto& L=*I->Library;
		L.Reference={FVector4f(0,0,0,1),FVector4f(3,0,0,1),FVector4f(0,0,3,1),FVector4f(3,0,0,1),FVector4f(3,0,3,1),FVector4f(0,0,3,1)};
		L.Triangles=L.Reference; L.Samples={FVector4f(1,0,1,0)};
		L.Nodes.Add({FVector4f(0,0,0,0),FVector4f(3,0,3,0),FIntVector4(0,2,1,0)});
		L.Assets.Add({FVector4f(0,0,0,0),FVector4f(3,0,3,0),FIntVector4(0,0,1,0),FIntVector4(0,2,0,0)});
		I->Resolution=4; I->Region=FVector4f(0,0,3,3); I->Terrain.Init(FVector4f(0,1,1,0),16);
		I->Points={FVector4f(1,0,1,4)}; I->Directions={FVector4f(0,1,0,0)};
		FMatrix44f M=FMatrix44f::Identity; M.SetOrigin(FVector3f(0,2,0)); I->Poses.Add(MakePose(M,0));
		I->MeanLimit=Limit; I->RaiseWeight=0; I->DistanceWeight=0; I->FlowWeight=0;
		auto J=MakeShared<FGpuJob,ESPMode::ThreadSafe>(); J->Input=I;
		const double Deadline=FPlatformTime::Seconds()+30;
		while (!J->Ready.Load() && FPlatformTime::Seconds()<Deadline)
		{
			AdvanceJob(J,1); FlushRenderingCommands(); FPlatformProcess::Sleep(.01f);
		}
		if (!TestTrue(TEXT("GPU decision readback completes"),J->Ready.Load())) return false;
		TestFalse(TEXT("Readback succeeds"),J->Failed.Load());
		TestEqual(TEXT("Mean gate accepts/rejects the complete pose"),J->Result.X,Limit>2?1.f:0.f);
		if (Limit>2) TestEqual(TEXT("Changed-vertex mean is two metres"),J->Result.W,2.f,.001f);
		RetireJob(J);
		if (Limit>1) continue;
		// Nine tied high poses fail deformation across two batches. The remaining two valid poses tie.
		for (int32 Extra=0;Extra<8;++Extra) I->Poses.Add(MakePose(M,0));
		M.SetOrigin(FVector3f(0,.5f,0)); I->Poses.Add(MakePose(M,0)); I->Poses.Add(MakePose(M,0));
		FTeacherGeometry Shared;
		FRDGPooledBuffer* FirstTriangles=nullptr;
		for (int32 Region=0;Region<2;++Region)
		{
			auto Search=MakeShared<FGpuJob,ESPMode::ThreadSafe>(); Search->Input=I; Search->Geometry=Shared.Allocation;
			for (float Expected:{0.f,1.f,-1.f})
			{
				const double End=FPlatformTime::Seconds()+10;
				while (!Search->Ready.Load() && FPlatformTime::Seconds()<End)
				{
					AdvanceJob(Search,16); FlushRenderingCommands(); FPlatformProcess::Sleep(.001f);
				}
				if (!TestTrue(TEXT("Teacher search returned a decision"),Search->Ready.Load() && !Search->Failed.Load())) { RetireJob(Search); return false; }
				TestEqual(TEXT("Reject, reuse cached scores, then refresh coverage"),Search->Result.X,Expected);
				if (Expected==1) { TestEqual(TEXT("Equal scores keep the earlier candidate"),Search->Result.Y,9.f); ++Search->Iteration; }
				Search->Ready.Store(false);
			}
			auto* Triangles=Shared.Allocation->Buffers.FindChecked(TEXT("PD.Triangles")).GetReference();
			TestEqual(TEXT("Only the nine rejected poses are retried"),Search->RejectedCandidates,9u);
			if (Region==0) FirstTriangles=Triangles;
			else TestTrue(TEXT("Regions reuse the same GPU triangle buffer"),Triangles==FirstTriangles);
			TestEqual(TEXT("Geometry and regional reservations sum to the original limit"),Search->ReservedBytes+Shared.Allocation->ReservedBytes,EstimateJobBytes(*I));
			RetireJob(Search);
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDLandscape,"PCGPlugins.MLScatter.LandscapeLifecycle",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDLandscape::RunTest(const FString& Parameters)
{
	using namespace CSPlaneDeform;
	UWorld* World=FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("Test world"),World)) return false;
	auto* Tool=World->SpawnActor<AMLScatter>();
	const FString File=FPaths::ProjectSavedDir()/TEXT("PlaneDeformPort/test-base.f32");
	TArray<float> Heights; Heights.Init(1000.f,64*64);
	TestTrue(TEXT("Write known base heightfield"),FFileHelper::SaveArrayToFile(TArrayView<const uint8>(reinterpret_cast<const uint8*>(Heights.GetData()),Heights.Num()*4),*File));
	ALandscape* L=Tool->CreateLandscapeFromHeightfield(File,FIntPoint(64,64),FVector::ZeroVector,100);
	if (!TestNotNull(TEXT("Native Landscape import"),L)) return false;
	TestEqual(TEXT("Persistent base plus procedural layer"),L->GetLayersConst().Num(),2);
	FMLScatterPlacement P; P.AssetIndex=0;
	P.Transform=FTransform(FRotator::ZeroRotator,FVector(3150,3150,1200));
	Tool->Placements.Add(P); Tool->RefreshRocks();
	TestEqual(TEXT("One rock actor per placement"),WorldRocks(World),1);
	L->ForceLayersFullUpdate(); FlushRenderingCommands();
	TArray<uint16> Merged; Merged.SetNumUninitialized(64*64);
	FLandscapeEditDataInterface Edit(L->GetLandscapeInfo());
	Edit.GetHeightDataFast(0,0,63,63,Merged.GetData(),0);
	uint16 Peak=0; for (uint16 H:Merged) Peak=FMath::Max(Peak,H);
	TestTrue(TEXT("GPU procedural layer raises the Landscape"),Peak>32768);
	TestSettings(Tool).bAutoRegenerate=false;
	const TArray<uint16> BeforeStroke=Merged;
	BeginTestSculptStroke();
	L->ForceLayersFullUpdate(); FlushRenderingCommands();
	Edit.GetHeightDataFast(0,0,63,63,Merged.GetData(),0);
	TestFalse(TEXT("Brush preview shows the base height below the stone"),Merged.ContainsByPredicate([](uint16 H) { return FMath::Abs(int32(H)-32768)>1; }));
	GEditor->EndTransaction();
	Tool->Tick(.016f);
	L->ForceUpdateLayersContent(); FlushRenderingCommands();
	Edit.GetHeightDataFast(0,0,63,63,Merged.GetData(),0);
	TestTrue(TEXT("Release restores every merged height with automatic regeneration disabled"),Merged==BeforeStroke);
	Tool->ClearRocks(); L->ForceLayersFullUpdate(); FlushRenderingCommands();
	TestEqual(TEXT("Clear Rocks deletes the rock actors"),WorldRocks(World),0);
	Edit.GetHeightDataFast(0,0,63,63,Merged.GetData(),0);
	int32 Changed=0; for (uint16 H:Merged) if (FMath::Abs(int32(H)-32768)>1) ++Changed;
	TestEqual(TEXT("Clearing rocks restores every original Landscape sample"),Changed,0);
	Tool->Placements.Add(P); Tool->RefreshRocks();
	World->DestroyActor(Tool); TestEqual(TEXT("Deleting tool removes only its owned layer"),L->GetLayersConst().Num(),1);
	TestEqual(TEXT("Deleting tool deletes its rock actors"),WorldRocks(World),0);
	return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDBlockCopy,"PCGPlugins.MLScatter.MultiBlockHeightCopy",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDBlockCopy::RunTest(const FString& Parameters)
{
	UWorld* World=FAutomationEditorCommonUtils::CreateNewMap(); auto* Tool=World->SpawnActor<AMLScatter>();
	TArray<float> Heights; Heights.SetNumUninitialized(253*253);
	for (int32 Y=0;Y<253;++Y) for (int32 X=0;X<253;++X) Heights[Y*253+X]=1000.f+X*5.f+Y*10.f;
	const FString File=FPaths::ProjectSavedDir()/TEXT("PlaneDeformPort/test-block-copy.f32");
	FFileHelper::SaveArrayToFile(TArrayView<const uint8>(reinterpret_cast<const uint8*>(Heights.GetData()),Heights.Num()*4),*File);
	auto* L=Tool->CreateLandscapeFromHeightfield(File,FIntPoint(253,253),FVector::ZeroVector,100);
	if (!TestNotNull(TEXT("Multi-block Landscape"),L)) return false;
	FMLScatterPlacement P; P.Transform=FTransform(FVector(12600,12600,-1000000)); Tool->Placements.Add(P);
	Tool->RefreshRocks(); L->ForceLayersFullUpdate(); FlushRenderingCommands();
	TArray<uint16> Base,Merged;
	CSPlaneDeform::ReadSculptHeights(L,L->GetLayerConst(1)->EditLayer->GetGuid(),FIntRect(0,0,252,252),Base);
	Merged.SetNumUninitialized(253*253);
	FLandscapeEditDataInterface Edit(L->GetLandscapeInfo()); Edit.GetHeightDataFast(0,0,252,252,Merged.GetData(),0); Edit.Flush();
	int32 MaxError=0; for (int32 I=0;I<Merged.Num();++I) MaxError=FMath::Max(MaxError,FMath::Abs(int32(Merged[I])-int32(Base[I])));
	TestTrue(*FString::Printf(TEXT("Every output block preserves non-flat input for a buried rock (max encoded error %d)"),MaxError),MaxError<=1);
	World->DestroyActor(Tool); return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDGenerate,"PCGPlugins.MLScatter.GenerateAndCleanup",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDGenerate::RunTest(const FString& Parameters)
{
	UWorld* World=FAutomationEditorCommonUtils::CreateNewMap();
	auto* Tool=World->SpawnActor<AMLScatter>();
	TArray<float> Heights; Heights.SetNumUninitialized(253*253);
	for (int32 Y=0;Y<253;++Y) for (int32 X=0;X<253;++X) Heights[Y*253+X]=1000.f+FMath::Clamp(X-28,0,6)*200.f;
	const FString File=FPaths::ProjectSavedDir()/TEXT("PlaneDeformPort/test-cliff.f32");
	FFileHelper::SaveArrayToFile(TArrayView<const uint8>(reinterpret_cast<const uint8*>(Heights.GetData()),Heights.Num()*4),*File);
	if (!TestNotNull(TEXT("Test cliff Landscape"),Tool->CreateLandscapeFromHeightfield(File,FIntPoint(253,253),FVector::ZeroVector,100))) return false;
	StubSettings(Tool); Tool->Generate();
	double End=FPlatformTime::Seconds()+45;
	while (Tool->bIsGenerating&&FPlatformTime::Seconds()<End)
	{
		Tool->Tick(.016f); FlushRenderingCommands(); FPlatformProcess::Sleep(.005f);
	}
	TestEqual(TEXT("Model generation drains the tile queue"),Tool->CompletedTiles,Tool->TotalTiles);
	if (!TestEqual(TEXT("The worker's three rocks are published"),Tool->Placements.Num(),3)) { AddInfo(Tool->Status); return false; }
	for (const auto& P:Tool->Placements)
	{
		// The stub stands each rock on the sampled terrain: 10 m, rising 2 m per metre from x = 28 m to 34 m.
		const FVector L=P.Transform.GetLocation(); const double Ground=1000+FMath::Clamp(L.X/100-28,0.,6.)*200;
		TestTrue(*FString::Printf(TEXT("Rock at x = %.0f cm stands on the terrain (%.2f vs %.2f cm)"),L.X,L.Z,Ground),FMath::Abs(L.Z-Ground)<3);
	}
	const auto* Half=Tool->Placements.FindByPredicate([](const auto& P) { return FMath::IsNearlyEqual(P.Transform.GetScale3D().X,.5,1e-6); });
	TestTrue(TEXT("A half-size model geometry maps to its library mesh at scale 0.5"),Half&&Half->AssetIndex==2&&Half->HorizontalDistanceCap==4);
	TestEqual(TEXT("One rock actor per placement"),WorldRocks(World),3);
	const auto Duplicate=Tool->Placements[0]; Tool->Placements.Add(Duplicate); Tool->RefreshRocks(); Tool->CleanOverlaps();
	TestTrue(TEXT("Overlap cleanup keeps a background editor unthrottled"),GEditor->ShouldDisableCPUThrottlingDelegates.ContainsByPredicate([&](const auto& D) { return D.IsBoundToObject(Tool) && D.Execute(); }));
	End=FPlatformTime::Seconds()+45;
	while (Tool->Placements.Num()>3&&FPlatformTime::Seconds()<End)
	{
		Tool->Tick(.016f); FlushRenderingCommands(); FPlatformProcess::Sleep(.005f);
	}
	TestEqual(TEXT("GPU body membership removes one duplicate, preserving one owner"),Tool->Placements.Num(),3);
	TestEqual(TEXT("Cleanup leaves one rock actor per placement"),WorldRocks(World),3);
	World->DestroyActor(Tool);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDCleanup,"PCGPlugins.MLScatter.CleanupGates",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDCleanup::RunTest(const FString& Parameters)
{
	using namespace CSPlaneDeform;
	FInput I; I.Poses.SetNum(3);
	I.Points={FVector4f(0,0,0,4),FVector4f(0,0,0,4),FVector4f(0,0,0,-1),FVector4f(0,0,0,-2),FVector4f(0,0,0,-3)};
	I.Directions={FVector4f(0,1,0,0),FVector4f(0,1,0,1),FVector4f(0,0,0,0),FVector4f(0,0,0,0),FVector4f(0,0,0,0)};
	TestEqual(TEXT("Mutual duplicate ownership retains one rock"),SelectRedundant(I,{27,23,15},.7f,.85f).Num(),1);
	I.MutableCleanupPoses.Init(false,3); I.MutableCleanupPoses[1]=true;
	TestTrue(TEXT("Teacher cleanup preserves fixed rocks"),SelectRedundant(I,{27,23,15},.7f,.85f)==TArray<int32>{0,2});
	I.MutableCleanupPoses.Reset();
	I.Poses.SetNum(2); I.Points.SetNum(4); I.Directions.SetNum(4);
	TestEqual(TEXT("Unique coverage on second surface blocks removal"),SelectRedundant(I,{10,5},.7f,.85f).Num(),2);
	TestEqual(TEXT("Collision gate blocks disjoint bodies"),SelectRedundant(I,{3,3},.7f,.85f).Num(),2);
	return true;
}

struct FCSPlaneDeformTestAccess
{
	static void CheckWindow(FAutomationTestBase& Test,AMLScatter* Tool)
	{
		auto& S=*Tool->Session;
		const auto& Work=S.Active[0];
		auto& Cached=S.HeightWindows.FindChecked(Work.Tile.Key);
		Test.TestTrue(TEXT("A local brush resamples only affected blocks"),Cached.ResampledVertices>0 && Cached.ResampledVertices<Cached.Field.Num());
		const double Half=(FMath::Sqrt(double(Cached.Field.Num()))-1)*50.;
		const FVector2D Min=FVector2D(Work.Center)-FVector2D(Half),Max=FVector2D(Work.Center)+FVector2D(Half);
		TArray<int32> Reference;
		auto InWindow=[&](const auto& P) { const FVector2D XY(P.Transform.GetLocation()); return XY.X>Min.X && XY.X<Max.X && XY.Y>Min.Y && XY.Y<Max.Y; };
		for (int32 I=0;I<Tool->Placements.Num();++I) if (InWindow(Tool->Placements[I])) Reference.Add(I);
		auto Rows=Tool->FindPlacements(CSPlaneDeform::DirtyTileRange(FBox2D(Min,Max),Tool->PlacementGridOrigin.GetValue()));
		Rows.RemoveAll([&](int32 Row) { return !InWindow(Tool->Placements[Row]); });
		Test.TestTrue(TEXT("Indexed neighbours match full scan including order and uniqueness"),Rows==Reference);
		FCSPlaneDeformHeightWindow Previous=MoveTemp(Cached); S.HeightWindows.Remove(Work.Tile.Key);
		FCSPlaneDeformTileWork Cold; Cold.Tile=Work.Tile;
		FString Error;
		const float Seconds=Tool->TestStubSeconds; Tool->TestStubSeconds=0;
		const bool Started=Tool->StartTile(Cold,Error); Tool->TestStubSeconds=Seconds;
		if (Test.TestTrue(TEXT("Cold reference tile starts"),Started))
		{
			const auto& Fresh=S.HeightWindows.FindChecked(Work.Tile.Key);
			Test.TestTrue(TEXT("Patched heights, normalization and edge fallback match a cold build"),Fresh.Field==Previous.Field && Fresh.WorldHeights==Previous.WorldHeights && Fresh.Base==Previous.Base);
		}
		S.HeightWindows.Add(Work.Tile.Key,MoveTemp(Previous));
	}
	static bool BrushHeld(AMLScatter* Tool) { return Tool->SculptTransactionId.IsValid(); }
	static bool BoundsCurrent(AMLScatter* Tool) { return !Tool->bBoundsChangePending && Tool->SameBounds(); }
	static FCSPlaneDeformSession& Session(AMLScatter* Tool) { return *Tool->Session; }
	static void Upgrade(AMLScatter* Tool) { Tool->UpgradeTileLayout(); }
	static bool Initialize(AMLScatter* Tool) { return Tool->InitializeTiles(); }
	static void RefreshLoaded(AMLScatter* Tool) { Tool->RefreshLoadedLandscape(); Tool->AdvanceInitialization(DBL_MAX); }
	static void Start(AMLScatter* Tool) { Tool->Tick(.016f); Tool->AdvanceInitialization(DBL_MAX); Tool->Tick(.016f); }
	static void CheckChanges(AMLScatter* Tool) { Tool->Session->ChangeTime=0; Tool->CheckLandscapeChanges(); }
	static FCSPlaneDeformSession* TrySession(AMLScatter* Tool) { return Tool->Session.Get(); }
	static TArray<FIntPoint>& Generated(AMLScatter* Tool) { return Tool->GeneratedTiles; }
	static const FMLScatterRetainedArea* Retained(AMLScatter* Tool,FIntPoint Key) { return Tool->RetainedTileAreas.Find(Key); }
	static TArray<TObjectPtr<UStaticMeshComponent>>& LegacyComponents(AMLScatter* Tool) { return Tool->RockComponents; }
	static bool JobRunning(AMLScatter* Tool) { return Tool->Session && Tool->Session->Active.ContainsByPredicate([](const auto& W) { return W.bStarted && !W.bFinished; }); }
	/** Rock actors attached to the tool and carrying the tile's tag. */
	static TArray<AMLScatterRock*> TileRocks(AMLScatter* Tool,FIntPoint Key)
	{
		TArray<AMLScatterRock*> Out=Tool->GetRocks(); const FName Tag(*FString::Printf(TEXT("PD_%d_%d"),Key.X,Key.Y));
		Out.RemoveAll([&](const AMLScatterRock* R) { return R->Tile!=Key || !R->Tags.Contains(Tag); }); return Out;
	}
	static TArray<AMLScatterRock*> Rocks(AMLScatter* Tool) { return Tool->GetRocks(); }
	static bool InBounds(AMLScatter* Tool,const FVector& World) { return Tool->InBounds(World); }
};

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDDirtyGrid,"PCGPlugins.MLScatter.DirtyGrid32",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDDirtyGrid::RunTest(const FString& Parameters)
{
	using namespace CSPlaneDeform;
	const FVector2D Origin(-153825.,723.);
	const FBox2D Cell=DirtyTileBounds(FIntPoint(-1,2),Origin);
	TestTrue(TEXT("A dirty cell is exactly 32 m on both axes"),Cell.GetSize().Equals(FVector2D(3200,3200),0.));
	TestTrue(TEXT("Negative cells align to the Landscape"),Cell.Min.Equals(Origin+FVector2D(-3200,6400),0.));
	TestTrue(TEXT("An exact edge does not dirty the next cell"),DirtyTileRange(Cell,Origin)==FIntRect(-1,2,0,3));
	const FBox2D Stroke(Cell.Max-FVector2D(100,100),Cell.Max+FVector2D(100,100));
	TestTrue(TEXT("A stroke crossing a corner marks four cells"),DirtyTileRange(Stroke,Origin)==FIntRect(-1,2,1,4));
	TestTrue(TEXT("One model tile covers eight by eight dirty cells"),DirtyTileRange(FBox2D(Origin,Origin+FVector2D(TileSizeCm)),Origin)==FIntRect(0,0,8,8));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDRockTileIndex,"PCGPlugins.MLScatter.RockTileIndex",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDRockTileIndex::RunTest(const FString& Parameters)
{
	auto* Tool=FAutomationEditorCommonUtils::CreateNewMap()->SpawnActor<AMLScatter>();
	FMLScatterPlacement P; P.Tile=FIntPoint(0,0);
	P.Transform=FTransform(FQuat::Identity,FVector(3200,1600,0),FVector(.05));
	Tool->Placements.Add(P); Tool->RefreshRocks();
	const FIntPoint Left(0,0),Right(1,0),Moved(2,0);
	auto Joined=Tool->GetRocksInDirtyTile(Left);
	if (!TestEqual(TEXT("One cross-boundary actor in the left cell"),Joined.Num(),1)) return false;
	auto* Rock=Joined[0];
	TestTrue(TEXT("Both cells refer to the same actor"),Tool->GetRocksInDirtyTile(Right).Contains(Rock));
	Rock->SetActorLocation(FVector(8000,1600,0));
	TestTrue(TEXT("Moving clears the old memberships"),Tool->GetRocksInDirtyTile(Left).IsEmpty() && Tool->GetRocksInDirtyTile(Right).IsEmpty());
	TestTrue(TEXT("Moving immediately registers the new cell"),Tool->GetRocksInDirtyTile(Moved).Contains(Rock));
	Rock->DetachFromActor(FDetachmentTransformRules::KeepWorldTransform);
	TestTrue(TEXT("Detaching drops the rock from its generator index"),Tool->GetRocksInDirtyTile(Moved).IsEmpty());
	Rock->AttachToComponent(Tool->GetRootComponent(),FAttachmentTransformRules::KeepRelativeTransform);
	TestTrue(TEXT("Reattaching restores one membership"),Tool->GetRocksInDirtyTile(Moved).Num()==1);
	Rock->Destroy();
	TestTrue(TEXT("Destroying clears the last occupied cell"),Tool->GetRocksInDirtyTile(Moved).IsEmpty());
	Tool->RefreshRocks();
	TestTrue(TEXT("Reconciliation indexes the restored placement in both cells"),Tool->GetRocksInDirtyTile(Left).Num()==1 && Tool->GetRocksInDirtyTile(Right).Num()==1);
	Tool->ClearRocks();
	TestTrue(TEXT("Clearing removes all memberships"),Tool->GetRocksInDirtyTile(Left).IsEmpty() && Tool->GetRocksInDirtyTile(Right).IsEmpty());
	Tool->Destroy(); return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDBoundsDifference,"PCGPlugins.MLScatter.BoundsDifference",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDBoundsDifference::RunTest(const FString& Parameters)
{
	using CSPlaneDeform::BoundsCoverageChanged;
	const FBox2D Tile(FVector2D(0,0),FVector2D(25600,25600));
	const FTransform Old(FVector(6400,12800,0)),ExpandedLeft(FVector(0,12800,0));
	TestFalse(TEXT("An unchanged partially covered tile stays clean when the opposite edge expands"),BoundsCoverageChanged(Tile,Old,FVector(6400,6400,1),ExpandedLeft,FVector(12800,6400,1)));
	TestFalse(TEXT("The reverse shrink also leaves unchanged partial coverage clean"),BoundsCoverageChanged(Tile,ExpandedLeft,FVector(12800,6400,1),Old,FVector(6400,6400,1)));
	TestTrue(TEXT("An actual newly covered strip dirties the tile"),BoundsCoverageChanged(Tile,Old,FVector(6400,6400,1),Old,FVector(9600,6400,1)));
	TestTrue(TEXT("Equal covered area at a different position is still dirty"),BoundsCoverageChanged(Tile,FTransform(FVector(6400,12800,0)),FVector(3200,6400,1),FTransform(FVector(9600,12800,0)),FVector(3200,6400,1)));
	const FQuat Rotation(FRotator(0,30,0));
	TestFalse(TEXT("Rotated bounds retain their unchanged clipped footprint"),BoundsCoverageChanged(Tile,FTransform(Rotation),FVector(10000,1000000,1),FTransform(Rotation,Rotation.RotateVector(FVector(-4000,0,0))),FVector(14000,1000000,1)));
	TestFalse(TEXT("Equivalent scale and extent are the same footprint"),BoundsCoverageChanged(Tile,Old,FVector(6400,6400,1),FTransform(FQuat::Identity,Old.GetLocation(),FVector(2,2,1)),FVector(3200,3200,1)));
	const FBox2D Edge(FVector2D(76800,0),FVector2D(100800,25600));
	TestFalse(TEXT("Expanding beyond the actual Landscape edge changes no input"),BoundsCoverageChanged(Edge,FTransform(FVector(50400,12800,0)),FVector(50400,12800,1),FTransform(FVector(51200,12800,0)),FVector(51200,12800,1)));
	return true;
}

class FPDBoundsDifferenceCommand : public IAutomationLatentCommand
{
public:
	explicit FPDBoundsDifferenceCommand(FAutomationTestBase* T):Test(T) {}
	FAutomationTestBase* Test;
	TWeakObjectPtr<AMLScatter> Tool;
	TArray<TWeakObjectPtr<AMLScatterRock>> Kept;
	TArray<FTransform> OriginalTransforms;
	int32 Stage=0; double Started=0,WorkerStarted=0;
	static void Box(AMLScatter* A,double Min,double Max)
	{
		A->GeneratorBounds->SetWorldLocation(FVector((Min+Max)*.5,12800,0));
		A->GeneratorBounds->SetBoxExtent(FVector((Max-Min)*.5,6400,100000)); // Every tile remains only partially covered in Y.
	}
	void Remember(AMLScatter* A)
	{
		Kept.Reset(); OriginalTransforms.Reset();
		for (auto* R:FCSPlaneDeformTestAccess::Rocks(A))
		{
			Kept.Add(R); OriginalTransforms.Add(R->GetActorTransform());
		}
	}
	bool Settled(AMLScatter* A) const { return FCSPlaneDeformTestAccess::BoundsCurrent(A) && !A->bIsGenerating; }
	bool Retained() const { return !Kept.IsEmpty() && !Kept.ContainsByPredicate([](const auto& R) { return !R.IsValid(); }); }
	virtual bool Update() override
	{
		if (Stage==0)
		{
			Started=FPlatformTime::Seconds(); auto* A=FAutomationEditorCommonUtils::CreateNewMap()->SpawnActor<AMLScatter>(); Tool=A;
			TArray<float> H; H.Init(1000,253*64);
			const FString File=FPaths::ProjectSavedDir()/TEXT("PlaneDeformPort/test-bounds-difference.f32");
			FFileHelper::SaveArrayToFile(TArrayView<const uint8>(reinterpret_cast<const uint8*>(H.GetData()),H.Num()*4),*File);
			if (!Test->TestNotNull(TEXT("Four-tile difference Landscape"),A->CreateLandscapeFromHeightfield(File,FIntPoint(253,64),FVector::ZeroVector,400))) return true;
			StubSettings(A,3.f).bPrioritizeViewport=false; Box(A,0,60000); A->Generate(); Stage=1; return false;
		}
		auto* A=Tool.Get(); if (!A) { Test->AddError(TEXT("Difference actor disappeared")); return true; }
		if (FPlatformTime::Seconds()-Started>60) { Test->AddError(FString::Printf(TEXT("Difference test timed out at stage %d: %s"),Stage,*A->Status)); A->GetWorld()->DestroyActor(A); return true; }
		auto* S=FCSPlaneDeformTestAccess::TrySession(A); if (!S || S->bInitializing) return false;
		if (Stage==1 && !S->Active.IsEmpty() && S->Active[0].bStarted)
		{
			WorkerStarted=S->Active[0].Started; A->TestStubSeconds=.1f;
			// Resize through the same property callback as the viewport, while tile zero is running.
			A->GeneratorBounds->SetWorldLocation(FVector(45000,12800,0)); A->GenerationSizeMeters=FVector2D(900,128);
			auto* Property=FindFProperty<FProperty>(AMLScatter::StaticClass(),GET_MEMBER_NAME_CHECKED(AMLScatter,GenerationSizeMeters));
			FPropertyChangedEvent Event(Property,EPropertyChangeType::ValueSet); A->PostEditChangeProperty(Event); Stage=2;
		}
		else if (Stage==2 && FCSPlaneDeformTestAccess::BoundsCurrent(A))
		{
			Test->TestTrue(TEXT("The unchanged partially covered running tile was not restarted"),S->Active.Num()==1 && S->Active[0].Tile.Key==FIntPoint(0,0) && S->Active[0].Started==WorkerStarted);
			Stage=3;
		}
		else if (Stage==3 && Settled(A))
		{
			Test->TestEqual(TEXT("Expanded area generated"),A->Placements.Num(),11); Remember(A); Box(A,-6400,90000); Stage=4;
		}
		else if (Stage==4 && Settled(A))
		{
			Test->TestTrue(TEXT("Expanding only outside the Landscape leaves all partial tiles and actors untouched"),Retained());
			Box(A,25600,90000); Stage=5;
		}
		else if (Stage==5 && Settled(A))
		{
			Test->TestEqual(TEXT("Shrinking removes only the tile that left"),A->Placements.Num(),8);
			for (const auto& R:Kept) if (R.IsValid()) Test->TestTrue(TEXT("Retained tiles have their original actor identities"),R->Tile.X>=1);
			Test->TestEqual(TEXT("The partial right boundary keeps both actors"),FCSPlaneDeformTestAccess::TileRocks(A,FIntPoint(3,0)).Num(),2);
			Remember(A); Box(A,0,90000); Stage=6;
		}
		else if (Stage==6 && Settled(A))
		{
			Test->TestEqual(TEXT("Expanding left adds just the newly covered tile"),A->Placements.Num(),11);
			Test->TestTrue(TEXT("All unchanged partial tiles, including the right boundary, retain their actors"),Retained());
			Remember(A); Box(A,10000,100000); Stage=7;
		}
		else if (Stage==7 && Settled(A))
		{
			int32 Survived=0;
			for (int32 I=0;I<Kept.Num();++I)
			{
				if (OriginalTransforms[I].GetLocation().X<10000.) Test->TestFalse(TEXT("The rock that left the box was removed"),Kept[I].IsValid());
				else
				{
					++Survived;
					Test->TestTrue(TEXT("The same rock actor retains its exact world transform across a move"),Kept[I].IsValid() && Kept[I]->GetActorTransform().Equals(OriginalTransforms[I],0.));
				}
			}
			Test->TestEqual(TEXT("Ten existing rocks were in the overlap"),Survived,10);
			auto Current=FCSPlaneDeformTestAccess::Rocks(A);
			Test->TestEqual(TEXT("Move keeps the placement and actor counts in sync"),Current.Num(),A->Placements.Num());
			Current.RemoveAll([this](auto* Rock) { return Kept.Contains(Rock); });
			Test->TestTrue(TEXT("Only the newly covered strip gained a rock"),Current.Num()==1 && Current[0]->GetActorLocation().X>90000.);
			Remember(A); Box(A,10000,90100); Stage=8;
		}
		else if (Stage==8 && Settled(A))
		{
			Test->TestEqual(TEXT("Shrinking a partially covered tile removes just the excluded rock"),A->Placements.Num(),10);
			for (int32 I=0;I<Kept.Num();++I) if (OriginalTransforms[I].GetLocation().X<=90100.) Test->TestTrue(TEXT("Shrinking retains every in-bounds actor and pose"),Kept[I].IsValid() && Kept[I]->GetActorTransform().Equals(OriginalTransforms[I],0.));
			Remember(A); Box(A,10000,100000);
			// A height notification can arrive after the bounds component moved but before the bounds debounce commits.
			auto* L=S->Landscape.Get();
			FLandscapeEditDataInterface Edit(L->GetLandscapeInfo()); Edit.SetEditLayer(L->GetLayerConst(0)->EditLayer->GetGuid());
			TArray<uint16> Heights; Heights.Init(34000,9); Edit.SetHeightData(223,31,225,33,Heights.GetData(),0,true); Edit.Flush();
			L->InvalidateGeneratedComponentData(false); FCSPlaneDeformTestAccess::CheckChanges(A); Stage=9;
		}
		else if (Stage==9 && Settled(A))
		{
			Test->TestTrue(TEXT("An overlapping sculpt does not mark the new bounds strip as already filled"),A->Placements.ContainsByPredicate([](const auto& P) { return P.Transform.GetLocation().X>90100.; }));
			Test->TestEqual(TEXT("The brushed rock and the new strip both regenerated"),A->Placements.Num(),11);
			for (int32 I=0;I<Kept.Num();++I) if (OriginalTransforms[I].GetLocation().X<85000.) Test->TestTrue(TEXT("Sculpt plus bounds edit preserves unrelated actors"),Kept[I].IsValid() && Kept[I]->GetActorTransform().Equals(OriginalTransforms[I],0.));
			A->GetWorld()->DestroyActor(A); return true;
		}
		return false;
	}
};
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDBoundsDifferenceActors,"PCGPlugins.MLScatter.BoundsDifferenceActors",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDBoundsDifferenceActors::RunTest(const FString& Parameters)
{
	ADD_LATENT_AUTOMATION_COMMAND(FPDBoundsDifferenceCommand(this)); return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDTileMigration,"PCGPlugins.MLScatter.TileMigration",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDTileMigration::RunTest(const FString& Parameters)
{
	auto* Tool=FAutomationEditorCommonUtils::CreateNewMap()->SpawnActor<AMLScatter>();
	FMLScatterPlacement P; P.Tile=FIntPoint(7,-1); P.Transform=FTransform(FVector(123,456,789)); Tool->Placements.Add(P);
	FCSPlaneDeformTestAccess::Upgrade(Tool);
	TestEqual(TEXT("64 m owners migrate to their containing 256 m tile, including negative coordinates"),Tool->Placements[0].Tile,FIntPoint(1,-1));
	TestTrue(TEXT("Migration retains the exact rock pose"),Tool->Placements[0].Transform.Equals(P.Transform,0));
	FCSPlaneDeformTestAccess::Upgrade(Tool);
	TestEqual(TEXT("Migration runs once"),Tool->Placements[0].Tile,FIntPoint(1,-1));
	Tool->GetWorld()->DestroyActor(Tool); return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDWorldPartition,"PCGPlugins.MLScatter.WorldPartition",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDWorldPartition::RunTest(const FString& Parameters)
{
	UWorld* World=GEditor->NewMap(true);
	if (!TestNotNull(TEXT("Partitioned world"),World->GetWorldPartition())) return false;
	auto* Tool=World->SpawnActor<AMLScatter>();
	TArray<float> Heights; Heights.SetNumUninitialized(127*127);
	for (int32 Y=0;Y<127;++Y) for (int32 X=0;X<127;++X) Heights[Y*127+X]=1000.f+10.f*X+20.f*Y;
	const FString File=FPaths::ProjectSavedDir()/TEXT("PlaneDeformPort/test-wp.f32");
	FFileHelper::SaveArrayToFile(TArrayView<const uint8>(reinterpret_cast<const uint8*>(Heights.GetData()),Heights.Num()*4),*File);
	auto* L=Tool->CreateLandscapeFromHeightfield(File,FIntPoint(127,127),FVector::ZeroVector,25600.f/63.f);
	if (!TestNotNull(TEXT("Partitioned Landscape imported"),L)) return false;
	TArray<uint16> BaseHeights;
	TestTrue(TEXT("Read partitioned base height layer"),CSPlaneDeform::ReadSculptHeights(L,L->GetLayerConst(1)->EditLayer->GetGuid(),FIntRect(0,0,126,126),BaseHeights));
	if (BaseHeights.Num()==Heights.Num())
	{
		float MaxError=0;
		for (int32 I=0;I<Heights.Num();++I) MaxError=FMath::Max(MaxError,float(FMath::Abs(L->GetTransform().TransformPosition(FVector(0,0,LandscapeDataAccess::GetLocalHeight(BaseHeights[I]))).Z-Heights[I])));
		TestTrue(*FString::Printf(TEXT("Partitioning preserves the non-flat source heightfield (error %.3f cm)"),MaxError),MaxError<.1f);
	}
	L->ForceLayersFullUpdate(); FlushRenderingCommands();
	TArray<uint16> MergedHeights; MergedHeights.SetNumUninitialized(127*127);
	FLandscapeEditDataInterface MergedEdit(L->GetLandscapeInfo()); MergedEdit.GetHeightDataFast(0,0,126,126,MergedHeights.GetData(),0); MergedEdit.Flush();
	TestTrue(TEXT("Partitioned Landscape renders the imported relief"),MergedHeights.Last()>MergedHeights[0]+1000);
	TestTrue(TEXT("World Partition streaming enabled"),World->GetWorldPartition()->IsStreamingEnabled());
	TestFalse(TEXT("EditLayer provider always loaded"),Tool->GetIsSpatiallyLoaded());
	TArray<ALandscapeStreamingProxy*> Proxies;
	for (TActorIterator<ALandscapeStreamingProxy> It(World);It;++It) Proxies.Add(*It);
	if (!TestEqual(TEXT("One streaming proxy per 256 m component"),Proxies.Num(),4)) return false;
	for (const auto* Proxy:Proxies) TestTrue(TEXT("Terrain proxy spatially loaded"),Proxy->GetIsSpatiallyLoaded());
	// Owned by a tile outside the loaded set, so regenerating the four loaded tiles never deletes it.
	FMLScatterPlacement P; P.Transform=FTransform(FVector(3200,3200,1200)); P.Tile=FIntPoint(5,5);
	StubSettings(Tool); Tool->Placements.Add(P); Tool->Generate(); FCSPlaneDeformTestAccess::Start(Tool);
	TestEqual(TEXT("Four logical tiles"),Tool->TotalTiles,4);
	Proxies[0]->UnregisterAllComponents();
	FCSPlaneDeformTestAccess::RefreshLoaded(Tool);
	auto& S=FCSPlaneDeformTestAccess::Session(Tool);
	TestEqual(TEXT("Unloaded tile request deferred"),S.DeferredTiles.Num(),1);
	TestEqual(TEXT("Loaded tile requests retained"),S.PendingTiles.Num(),3);
	TestEqual(TEXT("Streaming preserves saved poses"),Tool->Placements.Num(),1);
	const auto Rocks=FCSPlaneDeformTestAccess::Rocks(Tool);
	TestTrue(TEXT("Streaming preserves the rock actor"),Rocks.Num()==1 && Rocks[0]->GetStaticMeshComponent()->IsRegistered());
	Proxies[0]->RegisterAllComponents();
	FCSPlaneDeformTestAccess::RefreshLoaded(Tool);
	TestEqual(TEXT("Reload resumes deferred tile"),S.DeferredTiles.Num(),0);
	TestEqual(TEXT("Reload restores four requested tiles"),S.PendingTiles.Num(),4);
	Tool->Cancel();
	Tool->GenerateTeacherLayout(); FCSPlaneDeformTestAccess::Start(Tool);
	Proxies[0]->UnregisterAllComponents(); FCSPlaneDeformTestAccess::RefreshLoaded(Tool);
	TestEqual(TEXT("Unloaded manual teacher request retains its generator"),S.DeferredTeacherTiles.Num(),1);
	Proxies[0]->RegisterAllComponents(); FCSPlaneDeformTestAccess::RefreshLoaded(Tool);
	TestEqual(TEXT("Teacher resumes its four requested tiles"),S.PendingTiles.Num(),4);
	TestFalse(TEXT("Manual teacher never resumes as ML after streaming"),S.PendingTiles.ContainsByPredicate([](const auto& Tile){ return !Tile.bTeacher; }));
	Tool->Cancel();
	Proxies[0]->UnregisterAllComponents(); FCSPlaneDeformTestAccess::RefreshLoaded(Tool);
	Proxies[0]->RegisterAllComponents(); FCSPlaneDeformTestAccess::RefreshLoaded(Tool);
	TestTrue(TEXT("Loading alone never regenerates unchanged results"),S.PendingTiles.IsEmpty());
	// As if the four tiles had finished: sculpting rebuilds generated tiles, not missing ones.
	FCSPlaneDeformTestAccess::Generated(Tool)={FIntPoint(0,0),FIntPoint(1,0),FIntPoint(0,1),FIntPoint(1,1)};
	Proxies[0]->UnregisterAllComponents(); FCSPlaneDeformTestAccess::RefreshLoaded(Tool);
	const auto* C=L->GetLandscapeInfo()->XYtoComponentMap.CreateConstIterator().Value();
	const auto Start=FIntPoint(C->GetSectionBase().X==0?61:64,C->GetSectionBase().Y==0?61:64);
	FLandscapeEditDataInterface Edit(L->GetLandscapeInfo()); Edit.SetEditLayer(L->GetLayerConst(0)->EditLayer->GetGuid());
	TArray<uint16> Sculpt; Sculpt.Init(33000,9);
	Edit.SetHeightData(Start.X,Start.Y,Start.X+2,Start.Y+2,Sculpt.GetData(),0,true); Edit.Flush();
	// This test runs in a single editor frame; Modify can already be latched by import.
	// Emit the component notification used by the Landscape sculpt tool as well.
	C->GetLandscapeProxy()->InvalidateGeneratedComponentData(false);
	FCSPlaneDeformTestAccess::CheckChanges(Tool);
	TestEqual(TEXT("Sculpt remembers an affected unloaded neighbor"),S.DeferredTiles.Num(),1);
	Proxies[0]->RegisterAllComponents(); FCSPlaneDeformTestAccess::RefreshLoaded(Tool);
	TestEqual(TEXT("Affected neighbor resumes after loading"),S.DeferredTiles.Num(),0);
	TestEqual(TEXT("Only affected known tiles requested"),S.PendingTiles.Num(),4);
	Tool->Cancel();
	World->DestroyActor(Tool);
	return true;
}

class FPDExampleMapTest : public FAutomationTestBase
{
public:
	using FAutomationTestBase::FAutomationTestBase;
	virtual bool CanRunInEnvironment(const FString& TestParams,FString* OutReason,bool* OutWarn) const override
	{
		if (FPackageName::DoesPackageExist(TEXT("/PCGPlugins/PlaneDeform/Maps/L_DeathStranding_Full_WP"))) return true;
		if (OutReason) *OutReason=TEXT("Requires the optional full Death Stranding example Landscape.");
		if (OutWarn) *OutWarn=false;
		return false;
	}
};

IMPLEMENT_CUSTOM_SIMPLE_AUTOMATION_TEST(FPDDefaultMap,FPDExampleMapTest,"PCGPlugins.MLScatter.DefaultMap",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDDefaultMap::RunTest(const FString& Parameters)
{
	if (!TestTrue(TEXT("Load saved default map"),GEditor->GetEditorSubsystem<ULevelEditorSubsystem>()->LoadLevel(TEXT("/PCGPlugins/PlaneDeform/Maps/L_DeathStranding_Full_WP")))) return false;
	UWorld* World=GEditor->GetEditorWorldContext().World();
	TestTrue(TEXT("Saved map has streaming enabled"),World->GetWorldPartition() && World->GetWorldPartition()->IsStreamingEnabled());
	TArray<FWorldPartitionReference> References;
	FWorldPartitionHelpers::ForEachActorDescInstance<ALandscapeProxy>(World->GetWorldPartition(),[&](const FWorldPartitionActorDescInstance* D)
	{
		References.Emplace(World->GetWorldPartition(),D->GetGuid()); return true;
	});
	ALandscape* L=nullptr; for (TActorIterator<ALandscape> It(World);It;++It) L=*It;
	if (!TestNotNull(TEXT("Saved native Landscape"),L)) return false;
	AMLScatter* Tool=nullptr; for (TActorIterator<AMLScatter> It(World);It;++It) Tool=*It;
	if (!TestNotNull(TEXT("Saved terrain tool"),Tool)) return false;
	TestTrue(TEXT("Initialize the entire loaded Central terrain"),FCSPlaneDeformTestAccess::Initialize(Tool));
	TestEqual(TEXT("All 784 complete 256 m tiles available, with no rounding slivers"),FCSPlaneDeformTestAccess::Session(Tool).Tiles.Num(),784);
	TestEqual(TEXT("Full terrain uses 127 quads per component"),L->ComponentSizeQuads,127);
	TArray<uint8> Raw; FFileHelper::LoadFileToArray(Raw,*(IPluginManager::Get().FindPlugin(TEXT("PCGPlugins"))->GetBaseDir()/TEXT("Resources/PlaneDeform/DeathStrandingFull.height.f32")));
	TArray<uint16> Base;
	if (!TestTrue(TEXT("Read saved base layer"),CSPlaneDeform::ReadSculptHeights(L,L->GetLayerConst(1)->EditLayer->GetGuid(),FIntRect(0,0,3556,3556),Base))) return false;
	if (!TestEqual(TEXT("Source and saved sample counts"),Raw.Num(),Base.Num()*4)) return false;
	float MaxError=0;
	for (int32 I=0;I<Base.Num();++I)
	{
		float H; FMemory::Memcpy(&H,Raw.GetData()+I*4,4);
		MaxError=FMath::Max(MaxError,float(FMath::Abs(L->GetTransform().TransformPosition(FVector(0,0,LandscapeDataAccess::GetLocalHeight(Base[I]))).Z-H)));
	}
	TestTrue(*FString::Printf(TEXT("Saved Death Stranding height error %.3f cm"),MaxError),MaxError<=L->GetActorScale3D().Z/256.+.02);
	// Inspect the saved composited heightmap before forcing any regeneration.
	FlushRenderingCommands();
	TArray<uint16> Merged; Merged.SetNumUninitialized(Base.Num());
	FLandscapeEditDataInterface Edit(L->GetLandscapeInfo()); Edit.GetHeightDataFast(0,0,3556,3556,Merged.GetData(),0); Edit.Flush();
	uint16 Min=65535,Max=0; for (uint16 H:Merged) { Min=FMath::Min(Min,H); Max=FMath::Max(Max,H); }
	int32 BelowSource=0; for (int32 I=0;I<Base.Num();++I) if (int32(Merged[I])+1<int32(Base[I])) ++BelowSource;
	TestEqual(TEXT("No saved block loses the original terrain height"),BelowSource,0);
	TestTrue(TEXT("Saved Landscape relief exceeds 200 metres"),(Max-Min)*L->GetActorScale3D().Z/128.>20000.);
	AddInfo(FString::Printf(TEXT("Saved base max error %.3f cm; rendered height range %.2f m"),MaxError,(Max-Min)*L->GetActorScale3D().Z/12800.));
	References.Reset(); FAutomationEditorCommonUtils::CreateNewMap();
	return true;
}

IMPLEMENT_CUSTOM_SIMPLE_AUTOMATION_TEST(FPDWholeMap,FPDExampleMapTest,"PCGPlugins.MLScatter.BoundsPinning",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDWholeMap::RunTest(const FString& Parameters)
{
	if (!TestTrue(TEXT("Load saved default map"),GEditor->GetEditorSubsystem<ULevelEditorSubsystem>()->LoadLevel(TEXT("/PCGPlugins/PlaneDeform/Maps/L_DeathStranding_Full_WP")))) return false;
	UWorld* World=GEditor->GetEditorWorldContext().World(); UWorldPartition* Partition=World->GetWorldPartition();
	AMLScatter* Tool=nullptr; for (TActorIterator<AMLScatter> It(World);It;++It) Tool=*It;
	if (!TestNotNull(TEXT("Saved terrain tool"),Tool)) return false;
	auto Proxies=[&](TFunctionRef<bool(const FWorldPartitionActorDescInstance*)> Filter)
	{
		TArray<FGuid> Out;
		FWorldPartitionHelpers::ForEachActorDescInstance<ALandscapeStreamingProxy>(Partition,[&](const FWorldPartitionActorDescInstance* D) { if (Filter(D)) Out.Add(D->GetGuid()); return true; });
		return Out;
	};
	auto Unloaded=[&]() { return Proxies([](const auto* D) { return !D->IsLoaded(); }).Num(); };
	const int32 Before=Unloaded();
	if (!TestTrue(TEXT("Opening the map leaves terrain proxies unloaded"),Before>0)) return false;
	Tool->Tick(.016f);
	TestEqual(TEXT("Without Generate nothing is pinned"),Unloaded(),Before);
	// One tile's box in the middle of the 28 x 28 tile Landscape.
	ALandscape* L=nullptr; for (TActorIterator<ALandscape> It(World);It;++It) L=*It;
	if (!TestNotNull(TEXT("Saved Landscape"),L)) return false;
	const FVector Middle=L->GetTransform().TransformPosition(FVector(14*CSPlaneDeform::TileSizeCm/L->GetActorScale3D().X,14*CSPlaneDeform::TileSizeCm/L->GetActorScale3D().X,0));
	Tool->GeneratorBounds->SetWorldLocation(Middle); Tool->GeneratorBounds->SetBoxExtent(FVector(12800,12800,25600));
	Tool->Generate(); Tool->Tick(.016f);
	const TArray<FGuid> Pinned=Proxies([&](const auto* D) { return Partition->IsActorPinned(D->GetGuid()); });
	TestTrue(*FString::Printf(TEXT("Generate pins only proxies under the box and its margin (%d of %d)"),Pinned.Num(),Before),Pinned.Num()>0 && Pinned.Num()<Before);
	TestEqual(TEXT("Pinned proxies are loaded"),Unloaded(),Before-Pinned.Num());
	TestTrue(TEXT("Pending work keeps a background editor unthrottled"),GEditor->ShouldDisableCPUThrottlingDelegates.ContainsByPredicate([&](const auto& D) { return D.IsBoundToObject(Tool) && D.Execute(); }));
	Tool->Cancel(); Partition->UnpinActors(Pinned); FAutomationEditorCommonUtils::CreateNewMap();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDMemory,"PCGPlugins.MLScatter.MemoryAdmission",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDMemory::RunTest(const FString& Parameters)
{
	using namespace CSPlaneDeform;
	auto I=MakeShared<FInput,ESPMode::ThreadSafe>(); I->Library=MakeShared<FLibrary,ESPMode::ThreadSafe>();
	FString Error; if (!TestTrue(TEXT("Load accounting library"),LoadLibrary(*I->Library,Error))) return false;
	I->Resolution=129; I->Terrain.SetNum(129*129); I->Poses.SetNum(12000); I->Points.SetNum(8000); I->Directions.SetNum(8000);
	const uint64 WithFlow=EstimateJobBytes(*I); I->FlowWeight=0;
	TestTrue(TEXT("Disabled flow allocates no full-sized flow scratch"),EstimateJobBytes(*I)<WithFlow);
	I->Poses.SetNum(65535); I->Points.SetNum(32768);
	auto Job=MakeShared<FGpuJob,ESPMode::ThreadSafe>(); Job->Input=I;
	const uint64 Before=ReservedGpuBytes();
	TestFalse(TEXT("Oversized job rejected before allocating GPU memory"),ReserveJob(Job));
	TestEqual(TEXT("Rejected work consumes no reservation"),ReservedGpuBytes(),Before);
	TestTrue(TEXT("Global hard reservation ceiling below decimal 200 MB"),GpuBudgetBytes<200000000ull);
	TestTrue(TEXT("Generation leaves a full merge reservation"),GenerationBudgetBytes+MergeBudgetBytes<=GpuBudgetBytes);
	I->bQueryMembership=true;
	TestTrue(TEXT("Cleanup accounts for GPU mask AND asynchronous readback"),EstimateJobBytes(*I)>=uint64(I->Poses.Num())*((I->Points.Num()+31)/32)*8);
	return true;
}

class FPDIncrementalCommand : public IAutomationLatentCommand
{
public:
	explicit FPDIncrementalCommand(FAutomationTestBase* InTest):Test(InTest) {}
	FAutomationTestBase* Test;
	TWeakObjectPtr<AMLScatter> Tool;
	TWeakObjectPtr<ALandscape> Landscape;
	TWeakObjectPtr<AMLScatterRock> UntouchedRock;
	TArray<TWeakObjectPtr<AMLScatterRock>> SameTileKept;
	TArray<FTransform> SameTilePoses;
	TWeakObjectPtr<AMLScatterRock> BrushedRock;
	FTransform UntouchedPose;
	int32 Stage=0,PeakActive=0;
	int32 BrushTransaction=INDEX_NONE;
	uint32 OldRevision=0;
	double Started=0,Edited=0;
	void Sculpt(uint16 Height)
	{
		auto* L=Landscape.Get(); const auto* Base=L->GetLayerConst(Stage>=2?1:0);
		FLandscapeEditDataInterface Edit(L->GetLandscapeInfo()); Edit.SetEditLayer(Base->EditLayer->GetGuid());
		TArray<uint16> H; H.Init(Height,9); Edit.SetHeightData(7,31,9,33,H.GetData(),0,true); Edit.Flush();
		TArray<ULandscapeComponent*> Components{L->GetLandscapeInfo()->XYtoComponentMap[FIntPoint(0,0)]};
		// Same component notification that the editor emits after a sculpt update.
		if (Stage<2) L->InvalidateGeneratedComponentData(Components,false); // Second stroke tests the direct texture path without a merged-height notification.
	}
	virtual bool Update() override
	{
		using namespace CSPlaneDeform;
		if (Stage==0)
		{
			Started=FPlatformTime::Seconds(); UWorld* World=FAutomationEditorCommonUtils::CreateNewMap();
			auto* A=World->SpawnActor<AMLScatter>(); Tool=A;
			TArray<float> H; H.SetNumUninitialized(253*64);
			for (int32 Y=0;Y<64;++Y) for (int32 X=0;X<253;++X) H[Y*253+X]=1000.f+FMath::Clamp(Y-28,0,6)*800.f;
			const FString File=FPaths::ProjectSavedDir()/TEXT("PlaneDeformPort/test-four-tiles.f32");
			FFileHelper::SaveArrayToFile(TArrayView<const uint8>(reinterpret_cast<const uint8*>(H.GetData()),H.Num()*4),*File);
			Landscape=A->CreateLandscapeFromHeightfield(File,FIntPoint(253,64),FVector::ZeroVector,400);
			if (!Test->TestTrue(TEXT("Four-tile Landscape"),Landscape.IsValid())) return true;
			const int32 SculptLayer=Landscape->CreateLayer(FName(TEXT("Test Sculpt")),ULandscapeEditLayer::StaticClass());
			Landscape->ReorderLayer(SculptLayer,1);
			StubSettings(A,.5f);
			A->Generate(); Test->TestTrue(TEXT("Generate returns with deferred work"),A->bIsGenerating); Test->TestEqual(TEXT("Tile size"),A->TileSize,256.f);
			Stage=1; return false;
		}
		auto* A=Tool.Get();
		if (!A || FPlatformTime::Seconds()-Started>120)
		{
			if (BrushTransaction!=INDEX_NONE) GEditor->CancelTransaction(BrushTransaction);
			Test->AddError(A?FString::Printf(TEXT("Incremental test timeout: %s"),*A->Status):TEXT("Tool unexpectedly destroyed"));
			if (A) A->GetWorld()->DestroyActor(A);
			return true;
		}
		A->Tick(.016f); auto& S=FCSPlaneDeformTestAccess::Session(A);
		PeakActive=FMath::Max(PeakActive,A->ActiveTiles);
		Test->TestTrue(TEXT("One tile in flight at a time"),A->ActiveTiles<=1);
		Test->TestTrue(TEXT("All in-flight and retiring reservations fit below 200 MB"),ReservedGpuBytes()<200000000ull);
		if (Stage==1 && !A->bIsGenerating && A->CompletedTiles==A->TotalTiles && !S.bGenerating)
		{
			Test->TestEqual(TEXT("Four logical tiles completed"),A->CompletedTiles,4);
			Test->TestEqual(TEXT("Tiles ran one after another"),PeakActive,1);
			const auto* P=A->Placements.FindByPredicate([](const auto& V) { return V.Tile==FIntPoint(3,0); });
			if (!Test->TestNotNull(TEXT("Far tile generated a rock"),P)) { A->GetWorld()->DestroyActor(A); return true; }
			UntouchedPose=P->Transform;
			const auto Untouched=FCSPlaneDeformTestAccess::TileRocks(A,FIntPoint(3,0));
			Test->TestEqual(TEXT("One rock actor per rock"),Untouched.Num(),3);
			for (const auto* Rock:Untouched) if (Rock->GetActorTransform().Equals(UntouchedPose,0)) UntouchedRock=const_cast<AMLScatterRock*>(Rock);
			Test->TestEqual(TEXT("Every completed tile recorded"),FCSPlaneDeformTestAccess::Generated(A).Num(),4);
			for (auto* Rock:FCSPlaneDeformTestAccess::TileRocks(A,FIntPoint(0,0)))
			{
				if (Rock->AssetIndex==0) BrushedRock=Rock;
				else { SameTileKept.Add(Rock); SameTilePoses.Add(Rock->GetActorTransform()); }
			}
			Test->TestEqual(TEXT("Two rocks away from the brush share its tile"),SameTileKept.Num(),2);
			OldRevision=S.Tiles[0].Revision;
			BrushTransaction=BeginTestSculptStroke();
			Test->TestTrue(TEXT("Native Landscape brush transaction pauses the generator on press"),FCSPlaneDeformTestAccess::BrushHeld(A));
			Sculpt(32768); Edited=FPlatformTime::Seconds(); Stage=5;
		}
		else if (Stage==5 && FPlatformTime::Seconds()-Edited>.5)
		{
			Test->TestEqual(TEXT("Holding the brush still past debounce does not invalidate a tile"),S.Tiles[0].Revision,OldRevision);
			Test->TestTrue(TEXT("The brushed stone stays visible throughout the stroke"),BrushedRock.IsValid());
			Test->TestFalse(TEXT("No tile generation starts during the stroke"),S.bGenerating);
			GEditor->EndTransaction(); BrushTransaction=INDEX_NONE;
			Test->TestFalse(TEXT("Releasing the brush lifts the pause"),FCSPlaneDeformTestAccess::BrushHeld(A));
			Edited=FPlatformTime::Seconds(); Stage=2;
		}
		else if (Stage==2 && S.Tiles[0].Revision>OldRevision && FCSPlaneDeformTestAccess::JobRunning(A))
		{
			FCSPlaneDeformTestAccess::CheckWindow(*Test,A);
			Test->TestFalse(TEXT("The brushed rock is removed before replacement"),BrushedRock.IsValid());
			const auto* Kept=FCSPlaneDeformTestAccess::Retained(A,FIntPoint(0,0));
			TSet<FIntPoint> Cells;
			if (Kept) for (const FBox2D& Region:Kept->SculptRegions)
			{
				const FIntRect Range=DirtyTileRange(Region,FVector2D(S.LandscapeTransform.GetLocation()));
				Test->TestTrue(TEXT("A queued sculpt mask lies in one 32 m cell"),Range.Size()==FIntPoint(1,1));
				Cells.Add(Range.Min);
			}
			Test->TestEqual(TEXT("The dab at (32,128) m crosses exactly four dirty cells"),Cells.Num(),4);
			Test->TestEqual(TEXT("The two distant rocks in the same tile remain during local generation"),FCSPlaneDeformTestAccess::TileRocks(A,FIntPoint(0,0)).Num(),2);
			Test->TestFalse(TEXT("Invalidated tile is no longer recorded as generated"),FCSPlaneDeformTestAccess::Generated(A).Contains(FIntPoint(0,0)));
			// A second edit invalidates the running job; the worker restarts and no stale result is published.
			OldRevision=S.Tiles[0].Revision; Sculpt(33000); Edited=FPlatformTime::Seconds(); Stage=3;
		}
		else if (Stage==3 && S.Tiles[0].Revision>OldRevision && !S.bGenerating && FPlatformTime::Seconds()-Edited>.2)
		{
			const auto* P=A->Placements.FindByPredicate([](const auto& V) { return V.Tile==FIntPoint(3,0); });
			Test->TestTrue(TEXT("Unaffected tile transform is bit-for-bit unchanged"),P&&P->Transform.Equals(UntouchedPose,0));
			Test->TestTrue(TEXT("Unaffected tile keeps the same rock actor"),UntouchedRock.IsValid());
			for (int32 I=0;I<SameTileKept.Num();++I) Test->TestTrue(TEXT("Both strokes preserve the untouched same-tile actors and exact transforms"),SameTileKept[I].IsValid() && SameTileKept[I]->GetActorTransform().Equals(SameTilePoses[I],0.));
			Test->TestEqual(TEXT("Only the brushed rock was replenished"),FCSPlaneDeformTestAccess::TileRocks(A,FIntPoint(0,0)).Num(),3);
			Test->TestEqual(TEXT("Affected tile regenerated as rock actors"),FCSPlaneDeformTestAccess::TileRocks(A,FIntPoint(0,0)).Num(),
				A->Placements.FilterByPredicate([](const auto& V) { return V.Tile==FIntPoint(0,0); }).Num());
			Test->TestEqual(TEXT("Far tile revision never changed"),S.Tiles[3].Revision,1u);
			Test->TestTrue(TEXT("Only the sculpt dependency tiles were queued"),A->TotalTiles<4);
			const uint32 Revision=S.Tiles[0].Revision;
			Landscape->InvalidateGeneratedComponentData(false); Edited=FPlatformTime::Seconds(); OldRevision=Revision; Stage=4;
		}
		else if (Stage==4 && FPlatformTime::Seconds()-Edited>.3 && S.ChangedRegions.IsEmpty())
		{
			Test->TestEqual(TEXT("Procedural notifications with unchanged sculpt input do not regenerate"),S.Tiles[0].Revision,OldRevision);
			A->GetWorld()->DestroyActor(A); return true;
		}
		return false;
	}
};
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDIncremental,"PCGPlugins.MLScatter.IncrementalTiles",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDIncremental::RunTest(const FString& Parameters)
{
	ADD_LATENT_AUTOMATION_COMMAND(FPDIncrementalCommand(this)); return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDConfiguration,"PCGPlugins.MLScatter.ConfigurationAsset",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDConfiguration::RunTest(const FString& Parameters)
{
	auto* Config=LoadObject<UMLScatterSettings>(nullptr,TEXT("/PCGPlugins/PlaneDeform/DA_PlaneDeformSettings.DA_PlaneDeformSettings"));
	if (!TestNotNull(TEXT("Saved configuration DataAsset"),Config)) return false;
	TestEqual(TEXT("Five original rock assets configured"),Config->RockMeshes.Num(),5);
	for (FName Name:{FName(TEXT("SteepSlope")),FName(TEXT("MaxConcurrentTiles")),FName(TEXT("SmoothingIterations"))})
	{
		const auto* ActorProperty=FindFProperty<FProperty>(AMLScatter::StaticClass(),Name);
		const auto* AssetProperty=FindFProperty<FProperty>(UMLScatterSettings::StaticClass(),Name);
		TestTrue(TEXT("Legacy actor setting is hidden from Details"),ActorProperty&&!ActorProperty->HasAnyPropertyFlags(CPF_Edit));
		TestTrue(TEXT("Setting is editable on DataAsset"),AssetProperty&&AssetProperty->HasAnyPropertyFlags(CPF_Edit));
	}
	for (FName Name:{FName(TEXT("HorizontalDistanceCap")),FName(TEXT("ContextMargin")),FName(TEXT("bRefineWithGpu"))})
	{
		const auto* AssetProperty=FindFProperty<FProperty>(UMLScatterSettings::StaticClass(),Name);
		TestTrue(*FString::Printf(TEXT("Model setting %s is editable on the DataAsset"),*Name.ToString()),AssetProperty&&AssetProperty->HasAnyPropertyFlags(CPF_Edit));
	}
	TestTrue(TEXT("The exported model package exists"),FPaths::FileExists(PlaneDeformModel::FPackage::DefaultDirectory()/TEXT("PlaneDeformModel.bin")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDViewportBounds,"PCGPlugins.MLScatter.ViewportBounds",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDViewportBounds::RunTest(const FString& Parameters)
{
	UWorld* World=FAutomationEditorCommonUtils::CreateNewMap();
	auto* A=World->SpawnActor<AMLScatter>();
	auto* Property=FindFProperty<FProperty>(AMLScatter::StaticClass(),GET_MEMBER_NAME_CHECKED(AMLScatter,GenerationSizeMeters));
	TestTrue(TEXT("Root transform can be edited"),A->GetRootComponent()->IsEditableWhenInherited());
	TestTrue(TEXT("Generation bounds transform can be edited"),A->GeneratorBounds->IsEditableWhenInherited());
	if (!TestNotNull(TEXT("Viewport size property"),Property)) return false;
	TestEqual(TEXT("Uses the existing selected-actor overlay"),Property->GetMetaData(TEXT("Category")),FString(TEXT("ViewEdit")));
	A->GeneratorBounds->SetBoxExtent(FVector(10000,6000,45000));
	A->GeneratorBounds->SetRelativeScale3D(FVector(2,.5,3));
	A->Tick(.016f);
	TestTrue(TEXT("Existing component bounds are shown as full metres"),A->GenerationSizeMeters.Equals(FVector2D(400,60)));
	{
		const FScopedTransaction Transaction(NSLOCTEXT("PlaneDeformTests","ViewportBounds","Resize MLScatter bounds"));
		A->Modify(); A->GenerationSizeMeters=FVector2D(512,256);
		FPropertyChangedEvent Event(Property,EPropertyChangeType::ValueSet); A->PostEditChangeProperty(Event);
	}
	TestTrue(TEXT("Viewport edit respects component scale and preserves height"),A->GeneratorBounds->GetUnscaledBoxExtent().Equals(FVector(12800,25600,45000)));
	GEditor->UndoTransaction(); A->Tick(.016f);
	TestTrue(TEXT("Undo restores the actual generation bounds"),A->GeneratorBounds->GetUnscaledBoxExtent().Equals(FVector(10000,6000,45000)));
	TestTrue(TEXT("Undo resynchronizes the viewport size"),A->GenerationSizeMeters.Equals(FVector2D(400,60)));
	World->DestroyActor(A);
	return true;
}

class FPDProgressiveCommand : public IAutomationLatentCommand
{
public:
	explicit FPDProgressiveCommand(FAutomationTestBase* T):Test(T) {}
	FAutomationTestBase* Test;
	TWeakObjectPtr<AMLScatter> Tool;
	TWeakObjectPtr<ALandscape> Landscape;
	TWeakObjectPtr<UWorld> World;
	FTransform PreviousPose;
	int32 Stage=0, LastPublished=0; double Started=0;
	virtual bool Update() override
	{
		if (Stage==0)
		{
			Started=FPlatformTime::Seconds(); World=FAutomationEditorCommonUtils::CreateNewMap(); auto* A=World->SpawnActor<AMLScatter>(); Tool=A;
			TArray<float> H; H.SetNumUninitialized(64*64);
			for (int32 Y=0;Y<64;++Y) for (int32 X=0;X<64;++X) H[Y*64+X]=1000.f+FMath::Clamp(Y-28,0,6)*800.f;
			const FString File=FPaths::ProjectSavedDir()/TEXT("PlaneDeformPort/test-progressive.f32");
			FFileHelper::SaveArrayToFile(TArrayView<const uint8>(reinterpret_cast<const uint8*>(H.GetData()),H.Num()*4),*File);
			Landscape=A->CreateLandscapeFromHeightfield(File,FIntPoint(64,64),FVector::ZeroVector,400);
			if (!Test->TestTrue(TEXT("Progressive test Landscape"),Landscape.IsValid())) return true;
			auto& Config=StubSettings(A,.3f); Config.ResultsPerUpdate=1; Config.ResultUpdateInterval=0;
			A->Generate();
			Test->TestTrue(TEXT("Generate only queues work and returns"),A->bIsGenerating&&A->Placements.IsEmpty()&&FCSPlaneDeformTestAccess::Session(A).Active.IsEmpty());
			Stage=1; return false;
		}
		auto* A=Tool.Get();
		if (FPlatformTime::Seconds()-Started>90) { Test->AddError(TEXT("Progressive worker test timed out")); if (A) A->GetWorld()->DestroyActor(A); return true; }
		if (Stage==4)
		{
			Test->TestEqual(TEXT("Deleting the actor deletes its rock actors"),World.IsValid()?WorldRocks(World.Get()):0,0);
			return true;
		}
		if (!A) { Test->AddError(TEXT("Progressive actor unexpectedly disappeared")); return true; }
		// Do not manually tick the actor: this test exercises the editor ticker even without a realtime viewport.
		Test->TestTrue(TEXT("Per-tick publication budget respected"),A->PublishedRocks-LastPublished<=1);
		LastPublished=A->PublishedRocks;
		auto& S=FCSPlaneDeformTestAccess::Session(A);
		if (Stage==1 && A->PublishedRocks>0)
		{
			Test->TestTrue(TEXT("A rock is visible while its tile still publishes"),A->CompletedTiles==0&&A->bIsGenerating&&!A->Placements.IsEmpty());
			Test->TestTrue(TEXT("Terrain merge waits until the tile finishes"),S.TerrainDirty.Contains(FIntPoint(0,0)));
			PreviousPose=A->Placements[0].Transform; A->Cancel();
			Test->TestTrue(TEXT("Cancel retains already published rocks"),!A->bIsGenerating&&A->Placements[0].Transform.Equals(PreviousPose,0));
			Test->TestTrue(TEXT("Cancel merges the terrain for the rocks it keeps"),S.TerrainDirty.IsEmpty());
			A->Generate(); Stage=2;
		}
		else if (Stage==2 && A->PublishedRocks>0)
		{
			auto* L=Landscape.Get(); FLandscapeEditDataInterface Edit(L->GetLandscapeInfo()); Edit.SetEditLayer(L->GetLayerConst(0)->EditLayer->GetGuid());
			TArray<uint16> H; H.Init(33000,9); Edit.SetHeightData(7,31,9,33,H.GetData(),0,true); Edit.Flush();
			L->InvalidateGeneratedComponentData(false); FCSPlaneDeformTestAccess::CheckChanges(A); A->Tick(.016f);
			Test->TestTrue(TEXT("Sculpt invalidation deletes the tile's rocks before restarting"),A->Placements.IsEmpty());
			Test->TestEqual(TEXT("Sculpt invalidation deletes the tile's rock actors"),FCSPlaneDeformTestAccess::TileRocks(A,FIntPoint(0,0)).Num(),0);
			A->Cancel(); A->Generate(); Stage=3;
		}
		else if (Stage==3 && FCSPlaneDeformTestAccess::JobRunning(A))
		{
			// Deleting the actor ends the running tile task before the actor goes.
			A->GetWorld()->DestroyActor(A); Stage=4;
		}
		return false;
	}
};
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDProgressive,"PCGPlugins.MLScatter.ProgressiveWorker",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDProgressive::RunTest(const FString& Parameters)
{
	ADD_LATENT_AUTOMATION_COMMAND(FPDProgressiveCommand(this)); return true;
}

class FPDBoundsCommand : public IAutomationLatentCommand
{
public:
	explicit FPDBoundsCommand(FAutomationTestBase* T):Test(T) {}
	FAutomationTestBase* Test;
	TWeakObjectPtr<AMLScatter> Tool;
	TArray<TWeakObjectPtr<AMLScatterRock>> Kept;
	int32 Stage=0; double Started=0,Waited=0;
	bool Done(AMLScatter* A,TArray<FIntPoint> Expected) const
	{
		const auto* S=FCSPlaneDeformTestAccess::TrySession(A);
		TArray<FIntPoint> Generated=FCSPlaneDeformTestAccess::Generated(A);
		auto Order=[](const FIntPoint& X,const FIntPoint& Y) { return X.X<Y.X || (X.X==Y.X && X.Y<Y.Y); };
		Generated.Sort(Order); Expected.Sort(Order);
		return S && !S->bInitializing && !A->bIsGenerating && !S->bGenerating && Generated==Expected;
	}
	// The test DataAsset has no meshes, so the actor uses the plugin's five library meshes in this order.
	static constexpr const TCHAR* RockNames[]={TEXT("3e1d085efb53b987"),TEXT("a86424ce42ddfbb2"),TEXT("ce5b57a77677ea93"),TEXT("c835aa7b8fd57e9e"),TEXT("ab021d4c52322630")};
	static FString MeshName(const AMLScatterRock* R) { const UStaticMesh* Mesh=R->GetStaticMeshComponent()->GetStaticMesh(); return Mesh?Mesh->GetName():FString(); }
	void CheckRocks(AMLScatter* A)
	{
		TArray<UInstancedStaticMeshComponent*> Instanced; A->GetComponents(Instanced);
		Test->TestEqual(TEXT("No instanced rock components"),Instanced.Num(),0);
		TArray<UStaticMeshComponent*> Components; A->GetComponents(Components);
		Test->TestEqual(TEXT("No rock components on the generator"),Components.Num(),0);
		const auto Rocks=FCSPlaneDeformTestAccess::Rocks(A);
		Test->TestEqual(TEXT("One rock actor per placement"),Rocks.Num(),A->Placements.Num());
		int32 Matched=0;
		for (const auto& P:A->Placements) for (const auto* R:FCSPlaneDeformTestAccess::TileRocks(A,P.Tile))
			if (R->GetActorTransform().Equals(P.Transform,KINDA_SMALL_NUMBER) && R->AssetIndex==P.AssetIndex && MeshName(R)==FString(TEXT("SM_"))+RockNames[P.AssetIndex]
				&& R->GetAttachParentActor()==A && R->GetRootComponent()->IsUsingAbsoluteLocation()) { ++Matched; break; }
		Test->TestEqual(TEXT("Every rock is its own attached StaticMeshActor at its placement, tagged by tile"),Matched,A->Placements.Num());
		for (const auto& P:A->Placements) Test->TestTrue(TEXT("Every rock lies inside Bounds"),FCSPlaneDeformTestAccess::InBounds(A,P.Transform.GetLocation()));
	}
	virtual bool Update() override
	{
		if (Stage==0)
		{
			Started=FPlatformTime::Seconds(); auto* A=FAutomationEditorCommonUtils::CreateNewMap()->SpawnActor<AMLScatter>(); Tool=A;
			TArray<float> H; H.SetNumUninitialized(253*64);
			for (int32 Y=0;Y<64;++Y) for (int32 X=0;X<253;++X) H[Y*253+X]=1000.f+FMath::Clamp(Y-28,0,6)*800.f;
			const FString File=FPaths::ProjectSavedDir()/TEXT("PlaneDeformPort/test-bounds.f32");
			FFileHelper::SaveArrayToFile(TArrayView<const uint8>(reinterpret_cast<const uint8*>(H.GetData()),H.Num()*4),*File);
			if (!Test->TestNotNull(TEXT("Four-tile bounds Landscape"),A->CreateLandscapeFromHeightfield(File,FIntPoint(253,64),FVector::ZeroVector,400))) return true;
			StubSettings(A,.1f); SetBox(A,25600,76800); // Exactly tiles (1,0) and (2,0); touching neighbours do not count.
			Waited=FPlatformTime::Seconds(); Stage=1; return false;
		}
		auto* A=Tool.Get();
		if (!A) { Test->AddError(TEXT("Bounds actor unexpectedly disappeared")); return true; }
		if (FPlatformTime::Seconds()-Started>90) { Test->AddError(FString::Printf(TEXT("Bounds test timed out at stage %d: %s"),Stage,*A->Status)); A->GetWorld()->DestroyActor(A); return true; }
		if (Stage==1 && FPlatformTime::Seconds()-Waited>1)
		{
			Test->TestTrue(TEXT("A placed actor generates nothing until Generate"),A->Placements.IsEmpty()&&!A->bIsGenerating&&!FCSPlaneDeformTestAccess::JobRunning(A));
			A->Generate(); Stage=2;
		}
		else if (Stage==2 && Done(A,{FIntPoint(1,0),FIntPoint(2,0)}))
		{
			Test->TestEqual(TEXT("Three stub rocks in each of the two tiles"),A->Placements.Num(),6);
			CheckRocks(A);
			Test->TestTrue(TEXT("A half-size rock actor"),FCSPlaneDeformTestAccess::Rocks(A).ContainsByPredicate([](const auto* R) { return FMath::IsNearlyEqual(R->GetActorScale3D().X,.5,1e-6); }));
			for (auto* R:FCSPlaneDeformTestAccess::TileRocks(A,FIntPoint(2,0))) Kept.Add(R);
			A->Generate(); Waited=FPlatformTime::Seconds(); Stage=3;
		}
		else if (Stage==3 && FPlatformTime::Seconds()-Waited>.5)
		{
			Test->TestTrue(*FString::Printf(TEXT("A second Generate has nothing to do: %s"),*A->Status),!A->bIsGenerating&&A->Placements.Num()==6&&A->Status.Contains(TEXT("already have results")));
			SetBox(A,51200,76800); Stage=4; // Component edits queue automatically on later ticks.
		}
		else if (Stage==4 && Done(A,{FIntPoint(2,0)}))
		{
			Test->TestFalse(TEXT("Rocks of the tile left outside the box are deleted"),A->Placements.ContainsByPredicate([](const auto& P) { return P.Tile==FIntPoint(1,0); }));
			Test->TestEqual(TEXT("And its rock actors"),FCSPlaneDeformTestAccess::TileRocks(A,FIntPoint(1,0)).Num(),0);
			Test->TestTrue(TEXT("A tile inside both boxes keeps its rock actors"),Kept.Num()==3&&!Kept.ContainsByPredicate([](const auto& R) { return !R.IsValid(); }));
			Test->TestTrue(TEXT("Shrinking without new tiles flushes removed terrain"),FCSPlaneDeformTestAccess::Session(A).TerrainDirty.IsEmpty());
			CheckRocks(A);
			const TArray<FMLScatterPlacement> Before=A->Placements;
			const FVector OldLocation=A->GetActorLocation(),OldBounds=A->GeneratorBounds->GetComponentLocation(),Delta(25600,400,0);
			A->SetActorLocation(OldLocation+Delta); A->PostEditMove(true);
			Test->TestTrue(TEXT("Actor moves freely on both horizontal axes"),A->GetActorLocation().Equals(OldLocation+Delta));
			Test->TestTrue(TEXT("Bounds follow the actor's horizontal movement"),A->GeneratorBounds->GetComponentLocation().Equals(OldBounds+Delta));
			bool Still=true; for (int32 J=0;J<Before.Num();++J) for (const auto& R:Kept) if (R.IsValid() && R->Tile==Before[J].Tile) Still&=Before.ContainsByPredicate([&](const auto& P) { return R->GetActorTransform().Equals(P.Transform,KINDA_SMALL_NUMBER); });
			Test->TestTrue(TEXT("Moving the generator leaves placed rocks where they are"),Still);
			Stage=5;
		}
		else if (Stage==5 && Done(A,{FIntPoint(3,0)}))
		{
			Test->TestEqual(TEXT("Moving automatically generates the newly covered tile"),A->Placements.Num(),3);
			Test->TestTrue(TEXT("Moving removes actors left outside the new bounds"),!Kept.ContainsByPredicate([](const auto& R) { return R.IsValid(); }));
			Kept.Reset(); for (auto* R:FCSPlaneDeformTestAccess::TileRocks(A,FIntPoint(3,0))) Kept.Add(R);
			A->GenerationSizeMeters.X=512;
			auto* Property=FindFProperty<FProperty>(AMLScatter::StaticClass(),GET_MEMBER_NAME_CHECKED(AMLScatter,GenerationSizeMeters));
			FPropertyChangedEvent Event(Property,EPropertyChangeType::ValueSet); A->PostEditChangeProperty(Event);
			Test->TestEqual(TEXT("Resizing does not synchronously generate"),A->Placements.Num(),3);
			Stage=6;
		}
		else if (Stage==6 && Done(A,{FIntPoint(2,0),FIntPoint(3,0)}))
		{
			Test->TestEqual(TEXT("Expansion generates only the newly covered part of the adjacent tile"),FCSPlaneDeformTestAccess::TileRocks(A,FIntPoint(2,0)).Num(),2);
			Test->TestTrue(TEXT("Expansion retains the unchanged tile's actor identities"),Kept.Num()==3&&!Kept.ContainsByPredicate([](const auto& R) { return !R.IsValid(); }));
			CheckRocks(A);
			A->GeneratorBounds->SetBoxExtent(A->GeneratorBounds->GetUnscaledBoxExtent()+FVector(12800,0,0)); A->Tick(.016f); A->Cancel();
			Waited=FPlatformTime::Seconds(); Stage=7;
		}
		else if (Stage==7 && FPlatformTime::Seconds()-Waited>.3)
		{
			Test->TestTrue(TEXT("Cancel suppresses a pending bounds regeneration"),!A->bIsGenerating&&!FCSPlaneDeformTestAccess::JobRunning(A));
			A->ClearRocks();
			Test->TestTrue(TEXT("Clear Rocks deletes every rock actor"),A->Placements.IsEmpty()&&FCSPlaneDeformTestAccess::Rocks(A).IsEmpty());
			// A result saved before rock actors: one StaticMesh component per rock on the generator.
			FMLScatterPlacement P; P.AssetIndex=1; P.Tile=FIntPoint(0,0); P.Transform=FTransform(FVector(5000,5000,1000)); A->Placements.Add(P);
			auto* Legacy=NewObject<UStaticMeshComponent>(A); Legacy->SetupAttachment(A->GetRootComponent()); Legacy->RegisterComponent();
			FCSPlaneDeformTestAccess::LegacyComponents(A).Add(Legacy); A->RefreshRocks();
			Test->TestTrue(TEXT("Legacy rock components become rock actors"),!IsValid(Legacy)||!Legacy->IsRegistered());
			Test->TestEqual(TEXT("Legacy placement spawned as an actor"),FCSPlaneDeformTestAccess::TileRocks(A,FIntPoint(0,0)).Num(),1);
			UWorld* World=A->GetWorld(); World->DestroyActor(A);
			Test->TestEqual(TEXT("Deleting the generator deletes its rocks"),WorldRocks(World),0);
			return true;
		}
		return false;
	}
};
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDBounds,"PCGPlugins.MLScatter.BoundsRockActors",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDBounds::RunTest(const FString& Parameters)
{
	ADD_LATENT_AUTOMATION_COMMAND(FPDBoundsCommand(this)); return true;
}

class FPDCameraCommand : public IAutomationLatentCommand
{
public:
	explicit FPDCameraCommand(FAutomationTestBase* T):Test(T) {}
	FAutomationTestBase* Test;
	TWeakObjectPtr<AMLScatter> Tool;
	int32 Stage=0; double Started=0;
	// Every level viewport and the actor fallback, so the result does not depend on which viewport has focus.
	static void Look(AMLScatter* A,const FVector& At)
	{
		A->SetActorLocation(At);
		if (GEditor) for (FLevelEditorViewportClient* Client:GEditor->GetLevelViewportClients()) Client->SetViewLocation(At);
	}
	static bool Active(const FCSPlaneDeformSession& S,FIntPoint Key) { return S.Active.ContainsByPredicate([&](const auto& W) { return W.Tile.Key==Key; }); }
	virtual bool Update() override
	{
		if (Stage==0)
		{
			Started=FPlatformTime::Seconds(); auto* A=FAutomationEditorCommonUtils::CreateNewMap()->SpawnActor<AMLScatter>(); Tool=A;
			TArray<float> H; H.SetNumUninitialized(253*64);
			for (int32 Y=0;Y<64;++Y) for (int32 X=0;X<253;++X) H[Y*253+X]=1000.f+FMath::Clamp(Y-28,0,6)*800.f;
			const FString File=FPaths::ProjectSavedDir()/TEXT("PlaneDeformPort/test-camera.f32");
			FFileHelper::SaveArrayToFile(TArrayView<const uint8>(reinterpret_cast<const uint8*>(H.GetData()),H.Num()*4),*File);
			if (!Test->TestNotNull(TEXT("Four-tile camera Landscape"),A->CreateLandscapeFromHeightfield(File,FIntPoint(253,64),FVector::ZeroVector,400))) return true;
			StubSettings(A,.3f).bAutoRegenerate=false; // This test moves the actor only as a camera fallback, not to edit its bounds.
			Look(A,FVector(0,12800,0)); A->Generate(); Stage=1; return false;
		}
		auto* A=Tool.Get();
		if (!A) { Test->AddError(TEXT("Camera test actor unexpectedly disappeared")); return true; }
		if (FPlatformTime::Seconds()-Started>120) { Test->AddError(FString::Printf(TEXT("Camera priority timed out at stage %d: %s"),Stage,*A->Status)); A->GetWorld()->DestroyActor(A); return true; }
		const auto* S=FCSPlaneDeformTestAccess::TrySession(A);
		if (!S || S->bInitializing) return false;
		const auto& Order=FCSPlaneDeformTestAccess::Generated(A);
		if (Stage==1 && Active(*S,FIntPoint(0,0)))
		{
			Test->TestEqual(TEXT("Only the tile under the camera starts"),S->Active.Num(),1);
			Look(A,FVector(100000,12800,0)); Stage=2;
		}
		else if (Stage==2 && Active(*S,FIntPoint(3,0)))
		{
			Test->TestTrue(TEXT("The running tile finishes before the tile under the moved camera starts"),Order.Contains(FIntPoint(0,0)));
			Stage=3;
		}
		else if (Stage==3 && !A->bIsGenerating && Order.Num()==S->Tiles.Num())
		{
			FString Finished; for (const FIntPoint& Key:Order) Finished+=Key.ToString()+TEXT(" ");
			Test->TestTrue(*FString::Printf(TEXT("Remaining tiles finish nearest the moved camera first: %s"),*Finished),Order==TArray<FIntPoint>{FIntPoint(0,0),FIntPoint(3,0),FIntPoint(2,0),FIntPoint(1,0)});
			Test->TestEqual(TEXT("One rock actor per placement"),FCSPlaneDeformTestAccess::Rocks(A).Num(),A->Placements.Num());
			Test->TestTrue(*FString::Printf(TEXT("The last tile's job carried its finished neighbours (%d)"),S->LastNeighbors),S->LastNeighbors>=2);
			A->GetWorld()->DestroyActor(A); return true;
		}
		return false;
	}
};
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDCamera,"PCGPlugins.MLScatter.CameraPriority",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDCamera::RunTest(const FString& Parameters)
{
	ADD_LATENT_AUTOMATION_COMMAND(FPDCameraCommand(this)); return true;
}
#endif
