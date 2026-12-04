// CityLotEdit (2026-11-27): buildings placed by hand taken into the GPU's manual building table by a button (ACSCityBuildingActor::JoinGpuTable,
// ACSCityLotEditActor::CollectBuildingActors), one ACSCityLotEditActor a level, and the garages of the buildings taken in.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityBuildingActor.h"
#include "CSCityFieldActor.h"
#include "CSCityLayout.h"
#include "CSCityLotEditActor.h"
#include "CSCityManualFacades.h"
#include "CSCityManualLot.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadSplineNetwork.h"
#include "CSRoadTestUtils.h"
#include "Editor.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Hash/xxhash.h"
#include "Tests/AutomationEditorCommon.h"

namespace
{
int32 CSCityBuildingJoinTests_Actors(UWorld* World)
{
	int32 Count = 0;
	for (ACSCityBuildingActor* Building : TActorRange<ACSCityBuildingActor>(World)) Count += IsValid(Building) ? 1 : 0;
	return Count;
}
}

// A building placed by hand, its button pressed: a manual building of the field as it was (its footprint, reserve, box, seed: its look), the
// actor gone, written once its scan is back; one step of undo puts the actor back and takes the manual building out, redo the other way.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityBuildingJoinGpuTest, "PCGPlugins.CSRoadNet.City.BuildingJoinGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityBuildingJoinGpuTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	ACSCityLotEditActor* Tool = World->SpawnActor<ACSCityLotEditActor>();
	ACSCityBuildingActor* Building = World->SpawnActor<ACSCityBuildingActor>(FVector(2000.0, 3000.0, 120.0), FRotator(0.0, 20.0, 0.0));
	if (!TestNotNull(TEXT("field"), Field) || !TestNotNull(TEXT("tool"), Tool) || !TestNotNull(TEXT("building"), Building)) return false;
	Building->Height = 20.0f;
	Building->Setback = 4.0f;
	Building->MassShape = ECSCityMassShape::Box;
	CSMeshWrite::LandMeshWrites();
	FCSCityManualLot Want;
	TestTrue(TEXT("as a manual building"), Building->MakeManualLot(Want));
	const FString Identity = Building->GetPathName(Building->GetOuter());
	const CSCity::FBlock Block = CSCity::HullBlock(Building->Footprint(), 120.0, 2000.0);

	Building->JoinGpuTable();
	TestFalse(TEXT("joined: the actor gone"), IsValid(Building));
	TestEqual(TEXT("joined: no building actor left"), CSCityBuildingJoinTests_Actors(World), 0);
	if (!TestEqual(TEXT("joined: one manual building"), Field->NumManualLots, 1)) return false;
	const FCSCityManualLot& Lot = Field->GetManualLots()[0];
	TestEqual(TEXT("joined: placed by hand"), Lot.Origin, ECSCityManualLotOrigin::Placed);
	TestEqual(TEXT("joined: its look (the actor name's seed)"), Lot.Seed, uint32(FXxHash64::HashBuffer(*Identity, Identity.Len() * sizeof(TCHAR)).Hash));
	TestEqual(TEXT("joined: its footprint"), Lot.Corners, Want.Corners);
	TestEqual(TEXT("joined: its reserve"), Lot.Setback, 400.0);
	TestTrue(TEXT("joined: its box"), Lot.Centre.Equals(FVector2D(Block.Base), 0.01) && FMath::IsNearlyEqual(Lot.Base, 120.0) && FMath::IsNearlyEqual(Lot.Height, 2000.0)
		&& FMath::IsNearlyEqual(Lot.Width, Block.Width) && FMath::IsNearlyEqual(Lot.Depth, Block.Depth));
	TestEqual(TEXT("joined: its massing"), Lot.Shape, ECSCityMassShape::Box);
	CSMeshWrite::LandMeshWrites();
	FIntPoint Page;
	TestTrue(TEXT("joined: written once its scan is back"), Field->ManualFacadesForTest() && Field->ManualFacadesForTest()->ColdPageOfForTest(Lot.Id, Page));

	// Undo: the actor back, the manual building out; redo: the other way.
	GEditor->UndoTransaction();
	TestEqual(TEXT("undone: the actor back"), CSCityBuildingJoinTests_Actors(World), 1);
	TestEqual(TEXT("undone: no manual building"), Field->NumManualLots, 0);
	GEditor->RedoTransaction();
	TestEqual(TEXT("redone: the actor gone"), CSCityBuildingJoinTests_Actors(World), 0);
	TestEqual(TEXT("redone: the manual building back"), Field->NumManualLots, 1);
	return true;
}

// One ACSCityLotEditActor a level: with two, the first works; the second says so once at its first tick (placed, or its level loaded), its
// buttons do nothing and say so each time, and a building's own button goes to the first and says there are two.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotEditFirstTest, "PCGPlugins.CSRoadNet.City.LotEditFirst",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotEditFirstTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	ACSCityLotEditActor* First = World->SpawnActor<ACSCityLotEditActor>();
	ACSCityLotEditActor* Second = World->SpawnActor<ACSCityLotEditActor>();
	if (!TestNotNull(TEXT("field"), Field) || !TestNotNull(TEXT("first"), First) || !TestNotNull(TEXT("second"), Second)) return false;
	TestTrue(TEXT("the first works"), ACSCityLotEditActor::Active(World) == First);
	World->SpawnActor<ACSCityBuildingActor>(FVector(2000.0, 3000.0, 0.0), FRotator::ZeroRotator);
	World->SpawnActor<ACSCityBuildingActor>(FVector(-6000.0, 3000.0, 0.0), FRotator::ZeroRotator);
	// The second: a warning at its first tick (not again at the next), then nothing from its buttons, and a warning each.
	AddExpectedMessage(TEXT("does nothing: only the level's first BP_CityLotEdit"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 3);
	First->Tick(0.0f);
	Second->Tick(0.0f);
	Second->Tick(0.0f);
	Second->CollectBuildingActors();
	TestEqual(TEXT("second: nothing taken"), Field->NumManualLots, 0);
	Second->SetLotHandlesShown(true);
	TestFalse(TEXT("second: no handles"), Second->bShowHandles);
	// The first's: every building taken in.
	First->CollectBuildingActors();
	TestEqual(TEXT("first: both taken"), Field->NumManualLots, 2);
	TestEqual(TEXT("first: no building actor left"), CSCityBuildingJoinTests_Actors(World), 0);
	// A building's own button: to the first, saying there are two.
	ACSCityBuildingActor* Third = World->SpawnActor<ACSCityBuildingActor>(FVector(9000.0, 3000.0, 0.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("third"), Third)) return false;
	AddExpectedMessage(TEXT("2 BP_CityLotEdit in the level: only the first"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	Third->JoinGpuTable();
	TestEqual(TEXT("its own button: taken in"), Field->NumManualLots, 3);
	return true;
}

// A garage: a building placed by hand with a garage near a main road, taken in, is still joined to the road by the same driveway (its id kept),
// the manual building's status saying which road.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityManualGarageTest, "PCGPlugins.CSRoadNet.City.ManualGarage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityManualGarageTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	ACSCityLotEditActor* Tool = World->SpawnActor<ACSCityLotEditActor>();
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("field"), Field) || !TestNotNull(TEXT("tool"), Tool) || !TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->MaxTilesPerBatch = 0;
	Network->SplineSettings.MaxSegmentLength = 0.0f;
	ACSRoadSplineActor* Main = World->SpawnActor<ACSRoadSplineActor>();
	if (!TestNotNull(TEXT("main road"), Main)) return false;
	Main->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Main->Spline->Prefab = TEXT("Medium Road");
	Main->Spline->SetSplinePoints({ FVector(-10000.0, 0.0, 0.0), FVector(10000.0, 0.0, 0.0) }, ESplineCoordinateSpace::Local);
	// As City.GarageNetwork's: 20 x 14 m, its south side 33 m north of the road, the garage in its middle.
	ACSCityBuildingActor* House = World->SpawnActor<ACSCityBuildingActor>(FVector(2000.0, -4000.0, 0.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("house"), House)) return false;
	House->bHasGarage = true;
	House->GarageLocation = FVector(0.0, 700.0, 0.0);
	House->Rebuild();
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("as an actor: joined"), Network->NumJoinedGarages, 1);
	const TArray<CSRoad::FSplineRoad>* Splines = Network->SplinesForTest();
	const uint64 DrivewayId = Splines && Splines->Num() > 1 ? Splines->Last().Id : 0;
	TestTrue(TEXT("as an actor: a driveway"), DrivewayId != 0);

	House->JoinGpuTable();
	if (!TestEqual(TEXT("taken in"), Field->NumManualLots, 1)) return false;
	const int64 Id = Field->GetManualLots()[0].Id;
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("taken in: error"), Network->LastError, FString());
	TestEqual(TEXT("taken in: garages"), Network->NumGarages, 1);
	TestEqual(TEXT("taken in: joined"), Network->NumJoinedGarages, 1);
	Splines = Network->SplinesForTest();
	TestTrue(TEXT("taken in: the same driveway"), Splines && Splines->Num() > 1 && Splines->Last().Id == DrivewayId);
	const FString Status = Network->ManualGarageStatusForTest(Id);
	AddInfo(Status);
	TestTrue(TEXT("taken in: its status says which road"), Status.StartsWith(FString::Printf(TEXT("joins %s"), *Main->GetActorNameOrLabel())));
	return true;
}

#endif
