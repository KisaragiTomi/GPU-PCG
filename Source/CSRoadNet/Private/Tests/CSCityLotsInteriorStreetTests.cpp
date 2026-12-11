// CityEditGpu wave 9 L8, step 2: the street's plots cut the interior layer's (CSCityLotsGpu.h: the street rows derived first, their pieces as they
// then stand cut the interior rows). A street along +X at y = 0, 160 m long, on a network at the world's origin, as the plots' other tests; the
// interior within 100 m of it.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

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
constexpr double CSCityLotsInteriorStreetTests_Length = 16000.0;
constexpr double CSCityLotsInteriorStreetTests_Setback = 300.0;

// The engine's cube with Nanite on, so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityLotsInteriorStreetTests_Cube(const TCHAR* Name)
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

// How near two convex polygons come (0 where they overlap): the least of each one's corners to the other's sides. Not their outlines grown
// and overlapped: a mitred corner reaches further than the distance it is grown by (by half again at a slanted side's), so two plots more
// than a Gap apart could seem nearer.
double CSCityLotsInteriorStreetTests_Apart(const CSCity::FPolygon& A, const CSCity::FPolygon& B)
{
	if (CSCity::Overlap(A, B)) return 0.0;
	double Least = TNumericLimits<double>::Max();
	for (const CSCity::FPolygon* From : { &A, &B })
	{
		const CSCity::FPolygon& To = From == &A ? B : A;
		for (const FVector2D& P : *From) for (int32 I = 0; I < To.Num(); I++) Least = FMath::Min(Least, FVector2D::Distance(P, FMath::ClosestPointOnSegment2D(P, To[I], To[(I + 1) % To.Num()])));
	}
	return Least;
}

ACSRoadNetworkActor* CSCityLotsInteriorStreetTests_Network(UWorld* World, UStaticMesh* House)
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
	Network->Lots.Setback = float(CSCityLotsInteriorStreetTests_Setback * 0.01);
	Network->Lots.bInterior = false;
	Network->Lots.InteriorReach = 100.0f;
	if (House) Network->BuildingMeshes = { House };
	return Network;
}

// A straight Small Road under the network (its space is the world's) from A to B, or moved there.
void CSCityLotsInteriorStreetTests_Place(ACSRoadSplineActor* Road, const FVector& A, const FVector& B)
{
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::Local);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
}

ACSRoadSplineActor* CSCityLotsInteriorStreetTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = TEXT("Small Road");
	CSCityLotsInteriorStreetTests_Place(Road, A, B);
	return Road;
}

// How near a plot comes to segment AB (0 where they meet).
double CSCityLotsInteriorStreetTests_Gap(const CSCity::FPolygon& Plot, const FVector2D& A, const FVector2D& B)
{
	if (CSCity::Contains(Plot, A) || CSCity::Contains(Plot, B) || CSCity::SegmentHits(Plot, A, B)) return 0.0;
	double Best = TNumericLimits<double>::Max();
	for (int32 I = 0; I < Plot.Num(); I++)
	{
		const FVector2D& P = Plot[I];
		const FVector2D& Q = Plot[(I + 1) % Plot.Num()];
		Best = FMath::Min(Best, FVector2D::Distance(P, FMath::ClosestPointOnSegment2D(P, A, B)));
		Best = FMath::Min(Best, FVector2D::Distance(A, FMath::ClosestPointOnSegment2D(A, P, Q)));
		Best = FMath::Min(Best, FVector2D::Distance(B, FMath::ClosestPointOnSegment2D(B, P, Q)));
	}
	return Best;
}

// Every field of two plots bit for bit; what differs first, for the message.
bool CSCityLotsInteriorStreetTests_SameLot(const CSCity::FLot& A, const CSCity::FLot& B, FString& OutWhy)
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

// Two sets of plots (each by id) the same bit for bit; the first difference in OutWhy.
bool CSCityLotsInteriorStreetTests_Same(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, FString& OutWhy)
{
	OutWhy.Reset();
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++) if (!CSCityLotsInteriorStreetTests_SameLot(A[I], B[I], OutWhy)) return false;
	return true;
}

// The plots standing now, the street's (by id) and the interior layer's (its pieces as they came back).
void CSCityLotsInteriorStreetTests_Split(const ACSRoadNetworkActor* Network, TArray<CSCity::FLot>& OutStreet, TArray<CSCity::FLot>& OutInterior)
{
	OutInterior = Network->InteriorLotsForTest(false);
	TSet<uint64> Interior;
	for (const CSCity::FLot& Lot : OutInterior) Interior.Add(Lot.Id);
	OutStreet = Network->LotsForTest().FilterByPredicate([&Interior](const CSCity::FLot& Lot) { return !Interior.Contains(Lot.Id); });
}
}

// The interior on beside a street: the street's plots stand as they do with no interior layer, bit for bit; every interior plot keeps a Gap
// from every one of them and stays out of the street's clearance. The street moved 6 m south (its north plots stay where they were, bit for
// bit: no plot comes forward of its base front, CityEditGpu wave 11 L; its south ones are cut by it): the same, as they now stand. Moved
// back: every plot as before, bit for bit, the base laid out no more.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsInteriorStreetTest, "PCGPlugins.CSRoadNet.City.LotsInteriorStreet",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsInteriorStreetTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsInteriorStreetTests_Network(World, CSCityLotsInteriorStreetTests_Cube(TEXT("SM_CSCityLotsInteriorStreet")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const FVector From(0.0, 0.0, 0.0);
	const FVector To(CSCityLotsInteriorStreetTests_Length, 0.0, 0.0);
	ACSRoadSplineActor* Street = CSCityLotsInteriorStreetTests_Road(World, Network, From, To);
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Network->Rebuild();
	TestEqual(TEXT("off: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> StreetOnly = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("off: street plots (%d)"), StreetOnly.Num()), StreetOnly.Num() >= 16);

	const double Gap = double(Network->Lots.Gap) * 100.0;
	const double Keep = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5 + CSCityLotsInteriorStreetTests_Setback * 0.5;
	// No interior plot within a Gap of a street plot (two centimetres spared), none in the street's clearance.
	auto Check = [&](const TArray<CSCity::FLot>& StreetLots, const TArray<CSCity::FLot>& InteriorLots, const FVector& A, const FVector& B, const TCHAR* Case)
	{
		TArray<FBox2D> Boxes;
		for (const CSCity::FLot& Lot : StreetLots) Boxes.Add(FBox2D(Lot.Corners).ExpandBy(Gap));
		int32 Near = 0;
		int32 Into = 0;
		for (const CSCity::FLot& Lot : InteriorLots)
		{
			const FBox2D Box(Lot.Corners);
			for (int32 I = 0; I < StreetLots.Num(); I++)
			{
				if (!Box.Intersect(Boxes[I])) continue;
				const double Apart = CSCityLotsInteriorStreetTests_Apart(Lot.Corners, StreetLots[I].Corners);
				if (Apart >= Gap - 2.0) continue;
				if (Near++ < 4)
				{
					AddError(FString::Printf(TEXT("%s: interior plot %llx at (%.0f, %.0f) %.1f cm from street plot %llx at (%.0f, %.0f)"), Case, Lot.Id, Lot.Centre.X, Lot.Centre.Y, Apart,
						StreetLots[I].Id, StreetLots[I].Centre.X, StreetLots[I].Centre.Y));
				}
			}
			Into += CSCityLotsInteriorStreetTests_Gap(Lot.Corners, FVector2D(A), FVector2D(B)) < Keep - 2.0 ? 1 : 0;
		}
		TestEqual(FString::Printf(TEXT("%s: interior plots within a Gap of a street plot"), Case), Near, 0);
		TestEqual(FString::Printf(TEXT("%s: interior plots in the street's clearance"), Case), Into, 0);
	};

	// On: a new base with the interior layer; the street's plots as they were without it.
	Network->Lots.bInterior = true;
	Network->Rebuild();
	TestEqual(TEXT("on: error"), Network->LastError, FString());
	TArray<CSCity::FLot> StreetLots;
	TArray<CSCity::FLot> InteriorLots;
	CSCityLotsInteriorStreetTests_Split(Network, StreetLots, InteriorLots);
	TestTrue(FString::Printf(TEXT("on: interior plots (%d)"), InteriorLots.Num()), InteriorLots.Num() >= 40);
	FString Why;
	bool bSame = CSCityLotsInteriorStreetTests_Same(StreetLots, StreetOnly, Why);
	TestTrue(FString::Printf(TEXT("on: the street's plots as with no interior layer (%s)"), *Why), bSame);
	Check(StreetLots, InteriorLots, From, To, TEXT("on"));
	const int32 Bases = Network->LotBasesForTest();
	const TArray<CSCity::FLot> StreetBefore = StreetLots;
	const TArray<CSCity::FLot> InteriorBefore = InteriorLots;

	// Moved 6 m south: the street's plots as they now stand cut the interior's.
	const FVector Down(0.0, -600.0, 0.0);
	CSCityLotsInteriorStreetTests_Place(Street, From + Down, To + Down);
	Network->Rebuild();
	TestEqual(TEXT("moved: error"), Network->LastError, FString());
	CSCityLotsInteriorStreetTests_Split(Network, StreetLots, InteriorLots);
	// Its north plots where they were, its south ones cut by it.
	int32 North = 0;
	int32 NorthSame = 0;
	int32 SouthCut = 0;
	FString NorthWhy;
	for (const CSCity::FLot& Was : StreetBefore)
	{
		const CSCity::FLot* Now = StreetLots.FindByPredicate([&Was](const CSCity::FLot& Lot) { return Lot.Id == Was.Id; });
		FString One;
		const bool bSameLot = Now && CSCityLotsInteriorStreetTests_SameLot(*Now, Was, One);
		if (Was.Centre.Y < 0.0)
		{
			SouthCut += bSameLot ? 0 : 1;
			continue;
		}
		North++;
		NorthSame += bSameLot ? 1 : 0;
		if (!bSameLot && NorthWhy.IsEmpty()) NorthWhy = Now ? One : FString::Printf(TEXT("plot %llx gone"), Was.Id);
	}
	TestTrue(FString::Printf(TEXT("moved: the street's north plots (%d)"), North), North >= 8);
	TestEqual(FString::Printf(TEXT("moved: the street's north plots where they were, not come forward to it (%s)"), *NorthWhy), NorthSame, North);
	TestTrue(FString::Printf(TEXT("moved: the street's south plots cut by it (%d)"), SouthCut), SouthCut > 0);
	Check(StreetLots, InteriorLots, From + Down, To + Down, TEXT("moved"));

	// Moved back: every plot as before.
	CSCityLotsInteriorStreetTests_Place(Street, From, To);
	Network->Rebuild();
	TestEqual(TEXT("back: error"), Network->LastError, FString());
	CSCityLotsInteriorStreetTests_Split(Network, StreetLots, InteriorLots);
	bSame = CSCityLotsInteriorStreetTests_Same(StreetLots, StreetBefore, Why);
	TestTrue(FString::Printf(TEXT("back: the street's plots as before (%s)"), *Why), bSame);
	bSame = CSCityLotsInteriorStreetTests_Same(InteriorLots, InteriorBefore, Why);
	TestTrue(FString::Printf(TEXT("back: the interior plots as before (%s)"), *Why), bSame);
	TestEqual(TEXT("back: the base not laid out again"), Network->LotBasesForTest(), Bases);
	return true;
}

#endif
