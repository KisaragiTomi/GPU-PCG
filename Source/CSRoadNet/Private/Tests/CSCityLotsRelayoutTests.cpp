// CityEditGpu wave 8 L8: the details panel's Rebuild button lays the batch buildings' base out again from the roads there are then (the user's
// choice of 2026-11-23; CSCityLotsGpu.h). A street of plots on both sides along +X at y = 0, 160 m long, and side roads north of it.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityLayout.h"
#include "CSCityLotsCoupledPin.h"
#include "CSCityLotsGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
// The engine's cube with Nanite on, so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityLotsRelayoutTests_Cube(const TCHAR* Name)
{
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (!Cube) return nullptr;
	UStaticMesh* Mesh = DuplicateObject<UStaticMesh>(Cube, GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UStaticMesh::StaticClass(), Name));
	FMeshNaniteSettings Settings = Mesh->GetNaniteSettings();
	Settings.bEnabled = true;
	Mesh->SetNaniteSettings(Settings);
	TArray<FText> Errors;
	Mesh->Build(/*bInSilent*/ true, &Errors);
	return Mesh;
}

ACSRoadSplineActor* CSCityLotsRelayoutTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = TEXT("Small Road");
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::Local);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	return Road;
}

// Two sets of plots (each by id) the same bit for bit; the first difference in OutWhy.
bool CSCityLotsRelayoutTests_Same(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, FString& OutWhy)
{
	OutWhy.Reset();
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++)
	{
		const CSCity::FLot& L = A[I];
		const CSCity::FLot& R = B[I];
		const bool bSame = L.Id == R.Id && L.Corners == R.Corners && L.Centre == R.Centre && L.Front == R.Front && L.Width == R.Width && L.Depth == R.Depth && L.Base == R.Base
			&& L.Height == R.Height && L.FrontHeightStart == R.FrontHeightStart && L.FrontHeightEnd == R.FrontHeightEnd && L.FrontRoom == R.FrontRoom && L.Drop == R.Drop
			&& L.DropX == R.DropX && L.DropY == R.DropY;
		if (bSame) continue;
		OutWhy = FString::Printf(TEXT("plot %llx at (%.0f, %.0f) differs"), L.Id, L.Centre.X, L.Centre.Y);
		return false;
	}
	return true;
}

// The plots facing along x: those along the side roads (the street's face +-y).
int32 CSCityLotsRelayoutTests_FacingX(const TArray<CSCity::FLot>& Lots)
{
	int32 Count = 0;
	for (const CSCity::FLot& Lot : Lots) Count += FMath::Abs(Lot.Front.GetSafeNormal().X) > 0.9 ? 1 : 0;
	return Count;
}
}

// A road drawn north of the street only cuts its plots; the Rebuild button gives it plots of its own (the base laid out again, its rows another
// FLotsGpu's). A road drawn then and taken away gives this base back bit for bit; the road the button laid out taken away gives this base back
// too, not the one before. Builds never change the base's rows: as many, the same FLotsGpu.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsRebuildRelayoutTest, "PCGPlugins.CSRoadNet.City.LotsRebuildRelayout",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsRebuildRelayoutTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsCoupledPin Coupled;
	if (!Coupled.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->bBatchBuildings = true;
	Network->bBuildGround = false;
	Network->Lots.MinWidth = 4.0f;
	Network->Lots.Vacancy = 0.0f;
	// The street's plots alone: what follows is asserted of them (the interior layer's plots would stand round them too, CSCityLotsInterior.h).
	Network->Lots.bInterior = false;
	// The base as it was laid out: no reslot lays a road drawn or moved since out again (what follows is asserted of the base's plots).
	Network->Lots.bReslot = false;
	Network->Lots.Setback = 3.0f;
	if (UStaticMesh* House = CSCityLotsRelayoutTests_Cube(TEXT("SM_CSCityLotsRebuildRelayout"))) Network->BuildingMeshes = { House };
	CSCityLotsRelayoutTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(16000.0, 0.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: plots (%d)"), Before.Num()), Before.Num() >= 16);
	TestEqual(TEXT("built: the base laid out once"), Network->LotBasesForTest(), 1);
	const CSCity::FLotsGpu* First = Network->CurrentLotsGpu();
	if (!TestNotNull(TEXT("built: the plots on the GPU"), First)) return false;
	const uint32 FirstSerial = First->BaseSerial();
	const int32 FirstRows = First->NumRows();
	TestTrue(FString::Printf(TEXT("built: rows (%d) for every plot (%d)"), FirstRows, First->NumBaseLots()), FirstRows >= First->NumBaseLots() && First->NumBaseLots() == Before.Num());

	// A side road north of the street, across its north plots (not joining it): it cuts them, and has none of its own.
	ACSRoadSplineActor* Side = CSCityLotsRelayoutTests_Road(World, Network, FVector(8000.0, 1600.0, 0.0), FVector(8000.0, 7000.0, 0.0));
	if (!TestNotNull(TEXT("side road"), Side)) return false;
	Network->Rebuild();
	TestEqual(TEXT("side road: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Cut = Network->LotsForTest();
	TestEqual(TEXT("side road: the base not laid out again"), Network->LotBasesForTest(), 1);
	TestEqual(TEXT("side road: no plot along it"), CSCityLotsRelayoutTests_FacingX(Cut), 0);
	TestTrue(TEXT("side road: the same plots on the GPU"), Network->CurrentLotsGpu() && Network->CurrentLotsGpu()->BaseSerial() == FirstSerial && Network->CurrentLotsGpu()->NumRows() == FirstRows);

	// The Rebuild button: the base laid out again with the side road in it.
	Network->RebuildAndRelayout();
	TestEqual(TEXT("relaid: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Relaid = Network->LotsForTest();
	const TArray<CSCity::FLot> RelaidBase = Network->BaseLotsForTest();
	TestEqual(TEXT("relaid: the base laid out again"), Network->LotBasesForTest(), 2);
	TestTrue(FString::Printf(TEXT("relaid: plots along the side road (%d)"), CSCityLotsRelayoutTests_FacingX(Relaid)), CSCityLotsRelayoutTests_FacingX(Relaid) >= 2);
	const CSCity::FLotsGpu* Second = Network->CurrentLotsGpu();
	if (!TestNotNull(TEXT("relaid: the plots on the GPU"), Second)) return false;
	const uint32 SecondSerial = Second->BaseSerial();
	const int32 SecondRows = Second->NumRows();
	TestTrue(TEXT("relaid: a new base, another serial"), SecondSerial != FirstSerial);
	FString Why;
	TestTrue(FString::Printf(TEXT("relaid: every plot standing is the base's (%s)"), *Why), CSCityLotsRelayoutTests_Same(Relaid, RelaidBase, Why));

	// A road drawn now only cuts; taken away, this base's plots are back bit for bit.
	ACSRoadSplineActor* Later = CSCityLotsRelayoutTests_Road(World, Network, FVector(4000.0, 1600.0, 0.0), FVector(4000.0, 7000.0, 0.0));
	if (!TestNotNull(TEXT("later road"), Later)) return false;
	Network->Rebuild();
	TestEqual(TEXT("later road: error"), Network->LastError, FString());
	TestFalse(TEXT("later road: it cuts the plots"), CSCityLotsRelayoutTests_Same(Network->LotsForTest(), Relaid, Why));
	TestTrue(TEXT("later road: the same plots on the GPU, as many rows"), Network->CurrentLotsGpu() && Network->CurrentLotsGpu()->BaseSerial() == SecondSerial && Network->CurrentLotsGpu()->NumRows() == SecondRows);
	World->DestroyActor(Later);
	Network->Rebuild();
	TestEqual(TEXT("later road gone: error"), Network->LastError, FString());
	const bool bBack = CSCityLotsRelayoutTests_Same(Network->LotsForTest(), Relaid, Why);
	TestTrue(FString::Printf(TEXT("later road gone: this base's plots back (%s)"), *Why), bBack);
	TestEqual(TEXT("later road gone: the base not laid out again"), Network->LotBasesForTest(), 2);

	// The side road taken away: this base's plots stand (its plots along it keep their places), not the first base's.
	World->DestroyActor(Side);
	Network->Rebuild();
	TestEqual(TEXT("side road gone: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> After = Network->LotsForTest();
	const bool bNewBase = CSCityLotsRelayoutTests_Same(After, Relaid, Why);
	TestTrue(FString::Printf(TEXT("side road gone: this base's plots (%s)"), *Why), bNewBase);
	TestFalse(TEXT("side road gone: not the first base's plots"), CSCityLotsRelayoutTests_Same(After, Before, Why));
	TestTrue(FString::Printf(TEXT("side road gone: the base as it was (%s)"), *Why), CSCityLotsRelayoutTests_Same(Network->BaseLotsForTest(), RelaidBase, Why));
	TestEqual(TEXT("side road gone: the base not laid out again"), Network->LotBasesForTest(), 2);
	TestTrue(TEXT("side road gone: the same plots on the GPU, as many rows"), Network->CurrentLotsGpu() && Network->CurrentLotsGpu()->BaseSerial() == SecondSerial && Network->CurrentLotsGpu()->NumRows() == SecondRows);
	return true;
}

#endif
