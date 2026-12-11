// CityEditGpu wave 8 L8: a building placed by hand only cuts the batch plots (the user's ruling of 2026-11-20; CSCityLotsGpu.h): it is in no
// base, no plot's front faces it, and taking it away gives the base back. A street of plots on both sides along +X at y = 0, 160 m long, on a
// network at the world's origin, as the plots' other tests (CSCityLotsGpuTests.cpp).
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityBuildingActor.h"
#include "CSCityLayout.h"
#include "CSCityLotsCoupledPin.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
constexpr double CSCityLotsHandPlacedTests_Length = 16000.0;
constexpr double CSCityLotsHandPlacedTests_Setback = 300.0;

// The engine's cube with Nanite on, so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityLotsHandPlacedTests_Cube(const TCHAR* Name)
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

ACSRoadNetworkActor* CSCityLotsHandPlacedTests_Network(UWorld* World, UStaticMesh* House)
{
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!Network) return nullptr;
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
	Network->Lots.Setback = float(CSCityLotsHandPlacedTests_Setback * 0.01);
	if (House) Network->BuildingMeshes = { House };
	return Network;
}

ACSRoadSplineActor* CSCityLotsHandPlacedTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B)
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

// Every field of two plots bit for bit; what differs first, for the message.
bool CSCityLotsHandPlacedTests_SameLot(const CSCity::FLot& A, const CSCity::FLot& B, FString& OutWhy)
{
	auto Field = [&OutWhy, &A](const TCHAR* Name, bool bSame)
	{
		if (!bSame && OutWhy.IsEmpty()) OutWhy = FString::Printf(TEXT("plot %llx: %s differs"), A.Id, Name);
		return bSame;
	};
	return Field(TEXT("id"), A.Id == B.Id) && Field(TEXT("corners"), A.Corners == B.Corners) && Field(TEXT("centre"), A.Centre == B.Centre) && Field(TEXT("front"), A.Front == B.Front)
		&& Field(TEXT("width"), A.Width == B.Width) && Field(TEXT("depth"), A.Depth == B.Depth) && Field(TEXT("base"), A.Base == B.Base) && Field(TEXT("height"), A.Height == B.Height)
		&& Field(TEXT("front heights"), A.FrontHeightStart == B.FrontHeightStart && A.FrontHeightEnd == B.FrontHeightEnd) && Field(TEXT("front room"), A.FrontRoom == B.FrontRoom)
		&& Field(TEXT("drop"), A.Drop == B.Drop && A.DropX == B.DropX && A.DropY == B.DropY);
}

bool CSCityLotsHandPlacedTests_Same(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, FString& OutWhy)
{
	OutWhy.Reset();
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++) if (!CSCityLotsHandPlacedTests_SameLot(A[I], B[I], OutWhy)) return false;
	return true;
}

const CSCity::FLot* CSCityLotsHandPlacedTests_Find(const TArray<CSCity::FLot>& Lots, uint64 Id)
{
	for (const CSCity::FLot& Lot : Lots) if (Lot.Id == Id) return &Lot;
	return nullptr;
}
}

// A building placed by hand behind the street's north plots: the plots under it are cut short of it (half a Gap clear of its reserved plot),
// each still facing the street from where it did (none faces the building), the base laid out once and never with it; one moved over the plots'
// fronts closes them there; moved far off, every plot is the base's again, bit for bit; moved beside a plot, half a Gap off its side or a little
// nearer, that plot is the base's as it was (CityEditGpu wave 11 L).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsGpuHandPlacedTest, "PCGPlugins.CSRoadNet.City.LotsGpuHandPlaced",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsGpuHandPlacedTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsHandPlacedTests_Network(World, CSCityLotsHandPlacedTests_Cube(TEXT("SM_CSCityLotsHandPlaced")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	CSCityLotsHandPlacedTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsHandPlacedTests_Length, 0.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	const TArray<CSCity::FLot> Base = Network->BaseLotsForTest();
	TestTrue(FString::Printf(TEXT("built: plots on both sides (%d)"), Before.Num()), Before.Num() >= 16);
	TestEqual(TEXT("built: the base laid out once"), Network->LotBasesForTest(), 1);
	// Where every plot's front lies: half the road's width and its setback off the street's centre line, either side.
	const double FrontY = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5 + CSCityLotsHandPlacedTests_Setback;
	auto FrontsOnTheStreet = [&](const TArray<CSCity::FLot>& Lots, const FString& Case)
	{
		int32 Off = 0;
		for (const CSCity::FLot& Lot : Lots)
		{
			const FVector2D Front = Lot.Front.GetSafeNormal();
			const FVector2D Middle = Lot.Centre + Front * (Lot.Depth * 0.5);
			const bool bFacesStreet = FMath::Abs(Front.X) < 1e-3 && FMath::Abs(FMath::Abs(Middle.Y) - FrontY) < 2.0 && Middle.Y * Front.Y < 0.0;
			if (bFacesStreet) continue;
			if (Off++ < 4) AddError(FString::Printf(TEXT("%s: plot %llx at (%.0f, %.0f) faces (%.2f, %.2f) from y = %.1f (the street's fronts are at +-%.1f)"), *Case, Lot.Id, Lot.Centre.X, Lot.Centre.Y, Front.X, Front.Y, Middle.Y, FrontY));
		}
		return Off;
	};
	TestEqual(TEXT("built: every front on the street"), FrontsOnTheStreet(Before, TEXT("built")), 0);

	// A building of 20 x 14 m (its outline's default) north of the street, between x = 70 and 90 m, its reserved plot (4 m round it) from 8 m
	// behind the north plots' fronts: the plots under it keep 7 m cut short of it (half a Gap clear), more than a piece's least depth (5 m: the
	// network's MinDepth / 2), so they are cut, not left out. (11-24: its plot from 4 m behind the fronts left them 3 m, and they went.)
	ACSCityBuildingActor* Building = World->SpawnActor<ACSCityBuildingActor>(FVector(8000.0, 0.0, 0.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("building"), Building)) return false;
	{
		FBox2D Box(ForceInit);
		for (const FVector2D& Corner : Building->Reservation()) Box += Corner;
		Building->SetActorLocation(FVector(8000.0, FrontY + 800.0 - Box.Min.Y, 0.0));
	}
	TestTrue(TEXT("the building is the network's"), ACSRoadNetworkActor::NetworkOf(Building) == Network);
	Network->Rebuild();
	TestEqual(TEXT("placed: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Placed = Network->LotsForTest();
	const CSCity::FPolygon Reserved = Building->Reservation();
	// The plots keep half a Gap (1 m) from its reserved plot: none comes within half a metre of it.
	const CSCity::FPolygon Kept = CSCity::Grow(Reserved, 50.0);
	int32 Into = 0;
	for (const CSCity::FLot& Lot : Placed)
	{
		if (!CSCity::Overlap(Lot.Corners, Kept)) continue;
		if (Into++ < 4) AddError(FString::Printf(TEXT("placed: plot %llx at (%.0f, %.0f) comes within half a metre of the building's plot"), Lot.Id, Lot.Centre.X, Lot.Centre.Y));
	}
	TestEqual(TEXT("placed: plots into the building's plot"), Into, 0);
	// The plots it stood over are cut, not gone: shallower, with their ids, their fronts where they were.
	int32 Over = 0;
	int32 Cut = 0;
	for (const CSCity::FLot& Was : Before)
	{
		if (!CSCity::Overlap(Was.Corners, Reserved)) continue;
		Over++;
		const CSCity::FLot* Now = CSCityLotsHandPlacedTests_Find(Placed, Was.Id);
		if (!Now) continue;
		Cut += Now->Depth < Was.Depth - 100.0 ? 1 : 0;
	}
	TestTrue(FString::Printf(TEXT("placed: plots under the building (%d)"), Over), Over >= 1);
	TestTrue(FString::Printf(TEXT("placed: of them cut shallower with their ids (%d of %d)"), Cut, Over), Cut >= 1);
	TestEqual(TEXT("placed: every front still on the street"), FrontsOnTheStreet(Placed, TEXT("placed")), 0);
	TestEqual(TEXT("placed: the base not laid out again"), Network->LotBasesForTest(), 1);
	FString Why;
	bool bSame = CSCityLotsHandPlacedTests_Same(Network->BaseLotsForTest(), Base, Why);
	TestTrue(FString::Printf(TEXT("placed: the base as it was, without the building (%s)"), *Why), bSame);

	// Moved over the north plots' fronts (its plot from y = 2 to 24 m: over the street's kerb side of them): no plot comes into it, the plots
	// beside it face the street as before.
	Building->SetActorLocation(FVector(4000.0, 1300.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("over the fronts: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Fronts = Network->LotsForTest();
	const CSCity::FPolygon KeptThere = CSCity::Grow(Building->Reservation(), 50.0);
	Into = 0;
	for (const CSCity::FLot& Lot : Fronts) Into += Lot.Centre.Y > 0.0 && CSCity::Overlap(Lot.Corners, KeptThere) ? 1 : 0;
	TestEqual(TEXT("over the fronts: north plots into the building's plot"), Into, 0);
	TestEqual(TEXT("over the fronts: every front still on the street"), FrontsOnTheStreet(Fronts, TEXT("over the fronts")), 0);
	TestTrue(TEXT("over the fronts: fewer north plots"), Fronts.FilterByPredicate([](const CSCity::FLot& Lot) { return Lot.Centre.Y > 0.0; }).Num() < Before.FilterByPredicate([](const CSCity::FLot& Lot) { return Lot.Centre.Y > 0.0; }).Num());

	// Moved far off: every plot is the base's again, bit for bit.
	Building->SetActorLocation(FVector(-40000.0, 40000.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("moved off: error"), Network->LastError, FString());
	bSame = CSCityLotsHandPlacedTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("moved off: every plot as before it came (%s)"), *Why), bSame);
	bSame = CSCityLotsHandPlacedTests_Same(Network->BaseLotsForTest(), Base, Why);
	TestTrue(FString::Printf(TEXT("moved off: the base as it was (%s)"), *Why), bSame);
	TestEqual(TEXT("moved off: the base laid out once"), Network->LotBasesForTest(), 1);

	// Beside a north plot, across its front: its reserved plot half a Gap off the plot's side, then a quarter of a centimetre nearer (as near as
	// CSCityLotsLayout.usf's LAYOUT_RESERVED_SLACK leaves a street's reserved plot to a filled plot), so that grown by half a Gap it lies on the
	// plot's side, or that much over it. A building is in no base, so the plot is worked out column by column; within LOTS_RESERVED_SLACK of a
	// column's side a reserved plot does not count (CityEditGpu wave 11 L): the plot's last column is not closed and it is the base's plot as it
	// was, bit for bit. The plots the building stands over show that it was taken in.
	const double HalfGap = double(Network->Lots.Gap) * 50.0;
	const CSCity::FLot* Beside = nullptr;
	for (const CSCity::FLot& Lot : Before) if (Lot.Centre.Y > 0.0 && (!Beside || FMath::Abs(Lot.Centre.X - 4000.0) < FMath::Abs(Beside->Centre.X - 4000.0))) Beside = &Lot;
	if (!TestNotNull(TEXT("beside: a north plot"), Beside)) return false;
	FBox2D Side(ForceInit);
	for (const FVector2D& Corner : Beside->Corners) Side += Corner;
	for (const double Nearer : { 0.0, 0.25 })
	{
		const FString Case = FString::Printf(TEXT("beside, %.2f cm nearer than half a Gap"), Nearer);
		FBox2D Box(ForceInit);
		for (const FVector2D& Corner : Building->Reservation()) Box += Corner;
		const FVector2D Want(Side.Max.X + HalfGap - Nearer, FrontY - 200.0);
		Building->SetActorLocation(Building->GetActorLocation() + FVector(Want - Box.Min, 0.0));
		Network->Rebuild();
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		const TArray<CSCity::FLot> Now = Network->LotsForTest();
		const CSCity::FLot* Stayed = CSCityLotsHandPlacedTests_Find(Now, Beside->Id);
		Why.Reset();
		bSame = Stayed && CSCityLotsHandPlacedTests_SameLot(*Stayed, *Beside, Why);
		TestTrue(FString::Printf(TEXT("%s: the plot beside it as it was, its last column not closed (%s)"), *Case, Stayed ? *Why : TEXT("gone")), bSame);
		const CSCity::FPolygon Stands = Building->Reservation();
		int32 Under = 0;
		int32 Changed = 0;
		for (const CSCity::FLot& Was : Before)
		{
			if (!CSCity::Overlap(Was.Corners, Stands)) continue;
			Under++;
			const CSCity::FLot* Got = CSCityLotsHandPlacedTests_Find(Now, Was.Id);
			FString Differs;
			Changed += !Got || !CSCityLotsHandPlacedTests_SameLot(*Got, Was, Differs) ? 1 : 0;
		}
		TestTrue(FString::Printf(TEXT("%s: the plots it stands over changed (%d of %d)"), *Case, Changed, Under), Under >= 1 && Changed >= 1);
		TestEqual(Case + TEXT(": the base laid out once"), Network->LotBasesForTest(), 1);
	}
	return true;
}

#endif
