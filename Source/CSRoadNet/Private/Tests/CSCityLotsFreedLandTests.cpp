// CityEditGpu wave 11 L: the land a road leaves when it moves away (the user's ruling of 2026-12-07, item 10: no plot comes forward of its base
// front, CSCityLotsGpu.h's Projection; the street layer is laid out along the roads again only once the edit settles, the reslot). A street
// along +X at y = 0, 160 m long, on a network at the world's origin, as the plots' other tests, moved 30 m south: within the reach a plot's
// front looks for a road in front of it (past the deepest a plot can be, FillDepth's 40 m), so that its north plots came forward to it before
// the ruling.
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
constexpr double CSCityLotsFreedLandTests_Length = 16000.0;
constexpr double CSCityLotsFreedLandTests_Setback = 300.0;
constexpr double CSCityLotsFreedLandTests_Moved = 3000.0;
// What a plot may come into a road's clearance by (the layout keeps plots off discs round the road's points: CSCityLotsReslotTests.cpp).
constexpr double CSCityLotsFreedLandTests_Spare = 5.0;

// The engine's cube with Nanite on, so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityLotsFreedLandTests_Cube(const TCHAR* Name)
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

// The reslot and the interior layer as asked (a network lays its base out with or without room for the reslot: set before the first build).
ACSRoadNetworkActor* CSCityLotsFreedLandTests_Network(UWorld* World, UStaticMesh* House, bool bReslot, bool bInterior)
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
	Network->Lots.Setback = float(CSCityLotsFreedLandTests_Setback * 0.01);
	Network->Lots.bReslot = bReslot;
	Network->Lots.bInterior = bInterior;
	Network->Lots.InteriorReach = 100.0f;
	Network->Lots.FieldWave = 0.0f;
	if (House) Network->BuildingMeshes = { House };
	return Network;
}

// A straight Small Road under the network (its space is the world's) from A to B, or moved there.
void CSCityLotsFreedLandTests_Place(ACSRoadSplineActor* Road, const FVector& A, const FVector& B)
{
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::Local);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
}

ACSRoadSplineActor* CSCityLotsFreedLandTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = TEXT("Small Road");
	CSCityLotsFreedLandTests_Place(Road, A, B);
	return Road;
}

// How near a plot comes to segment AB (0 where they meet).
double CSCityLotsFreedLandTests_Gap(const CSCity::FPolygon& Plot, const FVector2D& A, const FVector2D& B)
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

// How near two convex polygons come (0 where they overlap): the least of each one's corners to the other's sides. Not their outlines grown
// and overlapped: a mitred corner reaches further than the distance it is grown by, so two plots more than a Gap apart could seem nearer.
double CSCityLotsFreedLandTests_Apart(const CSCity::FPolygon& A, const CSCity::FPolygon& B)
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

// Every field of two plots bit for bit; what differs first, for the message.
bool CSCityLotsFreedLandTests_SameLot(const CSCity::FLot& A, const CSCity::FLot& B, FString& OutWhy)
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
bool CSCityLotsFreedLandTests_Same(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, FString& OutWhy)
{
	OutWhy.Reset();
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++) if (!CSCityLotsFreedLandTests_SameLot(A[I], B[I], OutWhy)) return false;
	return true;
}

// How many of Was stand among Lots as they were, bit for bit (by id); the first that does not, in OutWhy.
int32 CSCityLotsFreedLandTests_Kept(const TArray<CSCity::FLot>& Lots, const TArray<CSCity::FLot>& Was, FString& OutWhy)
{
	OutWhy.Reset();
	int32 Kept = 0;
	for (const CSCity::FLot& Lot : Was)
	{
		const CSCity::FLot* Now = Lots.FindByPredicate([&Lot](const CSCity::FLot& Other) { return Other.Id == Lot.Id; });
		FString One;
		if (Now && CSCityLotsFreedLandTests_SameLot(*Now, Lot, One)) Kept++;
		else if (OutWhy.IsEmpty()) OutWhy = Now ? One : FString::Printf(TEXT("plot %llx gone"), Lot.Id);
	}
	return Kept;
}

TSet<uint64> CSCityLotsFreedLandTests_Ids(const TArray<CSCity::FLot>& Lots)
{
	TSet<uint64> Out;
	for (const CSCity::FLot& Lot : Lots) Out.Add(Lot.Id);
	return Out;
}

// The plots standing now, the street layer's (by id) and the interior layer's (its pieces as they came back).
void CSCityLotsFreedLandTests_Split(const ACSRoadNetworkActor* Network, TArray<CSCity::FLot>& OutStreet, TArray<CSCity::FLot>& OutInterior)
{
	OutInterior = Network->InteriorLotsForTest(false);
	const TSet<uint64> Interior = CSCityLotsFreedLandTests_Ids(OutInterior);
	OutStreet = Network->LotsForTest().FilterByPredicate([&Interior](const CSCity::FLot& Lot) { return !Interior.Contains(Lot.Id); });
}

// The plots facing the street along +X at y = Y from Side of it (1 north, -1 south): their fronts along it, Front cm from its centre line,
// towards it.
TArray<CSCity::FLot> CSCityLotsFreedLandTests_Facing(const TArray<CSCity::FLot>& Lots, double Y, double Front, double Side)
{
	return Lots.FilterByPredicate([Y, Front, Side](const CSCity::FLot& Lot)
	{
		const FVector2D Facing = Lot.Front.GetSafeNormal();
		const FVector2D Middle = Lot.Centre + Facing * (Lot.Depth * 0.5);
		return FMath::Abs(Facing.X) < 1e-3 && FMath::Abs((Middle.Y - Y) * Side - Front) < 2.0 && Facing.Y * Side < 0.0;
	});
}

// How many plots come into the clearance of the street along +X at y = Y (Keep, less CSCityLotsFreedLandTests_Spare); the first few told.
int32 CSCityLotsFreedLandTests_Into(FAutomationTestBase& Test, const TCHAR* What, const TArray<CSCity::FLot>& Lots, double Y, double Keep)
{
	const FVector2D A(0.0, Y);
	const FVector2D B(CSCityLotsFreedLandTests_Length, Y);
	int32 Into = 0;
	for (const CSCity::FLot& Lot : Lots)
	{
		const double Gap = CSCityLotsFreedLandTests_Gap(Lot.Corners, A, B);
		if (Gap >= Keep - CSCityLotsFreedLandTests_Spare) continue;
		if (Into++ < 4) Test.AddInfo(FString::Printf(TEXT("%s: plot %llx at (%.0f, %.0f), %.0f by %.0f cm, %.1f cm from the street"), What, Lot.Id, Lot.Centre.X, Lot.Centre.Y, Lot.Width, Lot.Depth, Gap));
	}
	return Into;
}

// How many plots reach into the land the street stood on before it moved: between its two sides' fronts (Front either side of y = 0, two
// centimetres spared) along its length. The first few told.
int32 CSCityLotsFreedLandTests_InBand(FAutomationTestBase& Test, const TCHAR* What, const TArray<CSCity::FLot>& Lots, double Front)
{
	const FBox2D Band(FVector2D(0.0, 2.0 - Front), FVector2D(CSCityLotsFreedLandTests_Length, Front - 2.0));
	int32 In = 0;
	for (const CSCity::FLot& Lot : Lots)
	{
		if (!FBox2D(Lot.Corners).Intersect(Band)) continue;
		if (In++ < 4) Test.AddInfo(FString::Printf(TEXT("%s: plot %llx at (%.0f, %.0f), %.0f by %.0f cm, on the land the street left"), What, Lot.Id, Lot.Centre.X, Lot.Centre.Y, Lot.Width, Lot.Depth));
	}
	return In;
}

// How far a plot reaches along Facing: the most of its corners'.
double CSCityLotsFreedLandTests_Reach(const CSCity::FLot& Lot, const FVector2D& Facing)
{
	double Most = -TNumericLimits<double>::Max();
	for (const FVector2D& Corner : Lot.Corners) Most = FMath::Max(Most, FVector2D::DotProduct(Corner, Facing));
	return Most;
}

// How many plots stand forward of the front of the base plot of their id (a hundredth of a centimetre spared); a plot no base plot has the id
// of is not counted. The first few told.
int32 CSCityLotsFreedLandTests_Forward(FAutomationTestBase& Test, const TCHAR* What, const TArray<CSCity::FLot>& Lots, const TArray<CSCity::FLot>& Base)
{
	TMap<uint64, const CSCity::FLot*> ById;
	for (const CSCity::FLot& Lot : Base) ById.Add(Lot.Id, &Lot);
	int32 Forward = 0;
	for (const CSCity::FLot& Lot : Lots)
	{
		const CSCity::FLot* const* Was = ById.Find(Lot.Id);
		if (!Was) continue;
		const FVector2D Facing = (*Was)->Front.GetSafeNormal();
		const double Ahead = CSCityLotsFreedLandTests_Reach(Lot, Facing) - CSCityLotsFreedLandTests_Reach(**Was, Facing);
		if (Ahead <= 0.01) continue;
		if (Forward++ < 4) Test.AddInfo(FString::Printf(TEXT("%s: plot %llx at (%.0f, %.0f) %.2f cm forward of its base front"), What, Lot.Id, Lot.Centre.X, Lot.Centre.Y, Ahead));
	}
	return Forward;
}
}

// The street moved 30 m south with the reslot off: its north plots stay where they were, bit for bit, the road now in front of them within
// reach; the land it left stays empty; its south plots, cut at the back by it, keep their base ids and fronts, out of its clearance. Nothing
// is laid out again when the edit settles. Moved back: every plot as before, bit for bit, the base never laid out again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsFreedLandTest, "PCGPlugins.CSRoadNet.City.LotsFreedLand",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsFreedLandTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsFreedLandTests_Network(World, CSCityLotsFreedLandTests_Cube(TEXT("SM_CSCityLotsFreedLand")), false, false);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const FVector From(0.0, 0.0, 0.0);
	const FVector To(CSCityLotsFreedLandTests_Length, 0.0, 0.0);
	const FVector Down(0.0, -CSCityLotsFreedLandTests_Moved, 0.0);
	ACSRoadSplineActor* Street = CSCityLotsFreedLandTests_Road(World, Network, From, To);
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	const TArray<CSCity::FLot> North = Before.FilterByPredicate([](const CSCity::FLot& Lot) { return Lot.Centre.Y > 0.0; });
	const TArray<CSCity::FLot> South = Before.FilterByPredicate([](const CSCity::FLot& Lot) { return Lot.Centre.Y < 0.0; });
	TestTrue(FString::Printf(TEXT("built: plots north of the street (%d)"), North.Num()), North.Num() >= 8);
	TestTrue(FString::Printf(TEXT("built: plots south of it (%d)"), South.Num()), South.Num() >= 8);
	const int32 Bases = Network->LotBasesForTest();
	const double Half = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5;
	const double Front = Half + CSCityLotsFreedLandTests_Setback;
	const double Keep = Half + CSCityLotsFreedLandTests_Setback * 0.5;

	// Moved 30 m south.
	CSCityLotsFreedLandTests_Place(Street, From + Down, To + Down);
	Network->Rebuild();
	TestEqual(TEXT("moved: error"), Network->LastError, FString());
	TestFalse(TEXT("moved: no reslot to come"), Network->IsReslotPendingForTest());
	const TArray<CSCity::FLot> Moved = Network->LotsForTest();
	FString Why;
	const int32 Kept = CSCityLotsFreedLandTests_Kept(Moved, North, Why);
	TestEqual(FString::Printf(TEXT("moved: the north plots where they were, not come forward to the street (%s)"), *Why), Kept, North.Num());
	const int32 SouthKept = CSCityLotsFreedLandTests_Kept(Moved, South, Why);
	TestTrue(FString::Printf(TEXT("moved: south plots cut by it (%d of %d)"), South.Num() - SouthKept, South.Num()), SouthKept < South.Num());
	TestEqual(TEXT("moved: plots on the land the street left"), CSCityLotsFreedLandTests_InBand(*this, TEXT("moved"), Moved, Front), 0);
	TestEqual(TEXT("moved: plots forward of their base fronts"), CSCityLotsFreedLandTests_Forward(*this, TEXT("moved"), Moved, Before), 0);
	TestTrue(TEXT("moved: every plot one of the base's, by id"), CSCityLotsFreedLandTests_Ids(Before).Includes(CSCityLotsFreedLandTests_Ids(Moved)));
	TestEqual(TEXT("moved: plots in the street's clearance"), CSCityLotsFreedLandTests_Into(*this, TEXT("moved"), Moved, -CSCityLotsFreedLandTests_Moved, Keep), 0);
	TestEqual(TEXT("moved: the base not laid out again"), Network->LotBasesForTest(), Bases);

	// Settled: nothing laid out again.
	Network->ReslotLotsForTest();
	TestEqual(TEXT("settled: no reslot"), Network->LotReslotsForTest(), 0);
	bool bSame = CSCityLotsFreedLandTests_Same(Network->LotsForTest(), Moved, Why);
	TestTrue(FString::Printf(TEXT("settled: every plot as it was (%s)"), *Why), bSame);

	// Moved back: every plot as before.
	CSCityLotsFreedLandTests_Place(Street, From, To);
	Network->Rebuild();
	TestEqual(TEXT("back: error"), Network->LastError, FString());
	bSame = CSCityLotsFreedLandTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("back: every plot as before (%s)"), *Why), bSame);
	TestEqual(TEXT("back: the base not laid out again"), Network->LotBasesForTest(), Bases);
	return true;
}

// The same with the reslot on. Until the edit settles, as with it off: the north plots where they were, the land the street left empty.
// Settled (one reslot): the street laid out along where it now is, plots facing it from both sides, none facing where it was, none in its
// clearance, none with a base plot's id (their slots' middles moved). Moved back and settled: every plot as before, bit for bit, ids and all,
// the base never laid out again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsFreedLandReslotTest, "PCGPlugins.CSRoadNet.City.LotsFreedLandReslot",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsFreedLandReslotTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsFreedLandTests_Network(World, CSCityLotsFreedLandTests_Cube(TEXT("SM_CSCityLotsFreedLandReslot")), true, false);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const FVector From(0.0, 0.0, 0.0);
	const FVector To(CSCityLotsFreedLandTests_Length, 0.0, 0.0);
	const FVector Down(0.0, -CSCityLotsFreedLandTests_Moved, 0.0);
	ACSRoadSplineActor* Street = CSCityLotsFreedLandTests_Road(World, Network, From, To);
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	const TArray<CSCity::FLot> North = Before.FilterByPredicate([](const CSCity::FLot& Lot) { return Lot.Centre.Y > 0.0; });
	TestTrue(FString::Printf(TEXT("built: plots north of the street (%d)"), North.Num()), North.Num() >= 8);
	const int32 Bases = Network->LotBasesForTest();
	const double Half = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5;
	const double Front = Half + CSCityLotsFreedLandTests_Setback;
	const double Keep = Half + CSCityLotsFreedLandTests_Setback * 0.5;

	// Moved 30 m south, the edit not settled yet.
	CSCityLotsFreedLandTests_Place(Street, From + Down, To + Down);
	Network->Rebuild();
	TestEqual(TEXT("moved: error"), Network->LastError, FString());
	TestTrue(TEXT("moved: a reslot to come"), Network->IsReslotPendingForTest());
	const TArray<CSCity::FLot> Moved = Network->LotsForTest();
	FString Why;
	const int32 Kept = CSCityLotsFreedLandTests_Kept(Moved, North, Why);
	TestEqual(FString::Printf(TEXT("moved: the north plots where they were, not come forward to the street (%s)"), *Why), Kept, North.Num());
	TestEqual(TEXT("moved: plots on the land the street left"), CSCityLotsFreedLandTests_InBand(*this, TEXT("moved"), Moved, Front), 0);
	TestEqual(TEXT("moved: plots in the street's clearance"), CSCityLotsFreedLandTests_Into(*this, TEXT("moved"), Moved, -CSCityLotsFreedLandTests_Moved, Keep), 0);

	// Settled: laid out along where it now is.
	Network->ReslotLotsForTest();
	TestEqual(TEXT("settled: error"), Network->LastError, FString());
	TestFalse(TEXT("settled: no reslot to come"), Network->IsReslotPendingForTest());
	TestEqual(TEXT("settled: one reslot"), Network->LotReslotsForTest(), 1);
	TestEqual(TEXT("settled: the base not laid out again"), Network->LotBasesForTest(), Bases);
	const TArray<CSCity::FLot> Settled = Network->LotsForTest();
	const int32 FromNorth = CSCityLotsFreedLandTests_Facing(Settled, -CSCityLotsFreedLandTests_Moved, Front, 1.0).Num();
	const int32 FromSouth = CSCityLotsFreedLandTests_Facing(Settled, -CSCityLotsFreedLandTests_Moved, Front, -1.0).Num();
	TestTrue(FString::Printf(TEXT("settled: plots facing it from the north (%d)"), FromNorth), FromNorth >= 6);
	TestTrue(FString::Printf(TEXT("settled: plots facing it from the south (%d)"), FromSouth), FromSouth >= 6);
	const int32 Where = CSCityLotsFreedLandTests_Facing(Settled, 0.0, Front, 1.0).Num() + CSCityLotsFreedLandTests_Facing(Settled, 0.0, Front, -1.0).Num();
	TestEqual(TEXT("settled: plots facing where it was"), Where, 0);
	TestEqual(TEXT("settled: plots in the street's clearance"), CSCityLotsFreedLandTests_Into(*this, TEXT("settled"), Settled, -CSCityLotsFreedLandTests_Moved, Keep), 0);
	// CityEditGpu wave 11 L: a plot's id is its slot's middle's, and every slot's middle moved with the street.
	const TSet<uint64> BaseIds = CSCityLotsFreedLandTests_Ids(Before);
	const int32 Reused = Settled.FilterByPredicate([&BaseIds](const CSCity::FLot& Lot) { return BaseIds.Contains(Lot.Id); }).Num();
	TestEqual(TEXT("settled: plots with a base plot's id"), Reused, 0);

	// Moved back and settled: every plot as before.
	CSCityLotsFreedLandTests_Place(Street, From, To);
	Network->Rebuild();
	TestEqual(TEXT("back: error"), Network->LastError, FString());
	Network->ReslotLotsForTest();
	TestEqual(TEXT("back: two reslots"), Network->LotReslotsForTest(), 2);
	const bool bSame = CSCityLotsFreedLandTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("back: every plot as before (%s)"), *Why), bSame);
	TestEqual(TEXT("back: the base not laid out again"), Network->LotBasesForTest(), Bases);
	return true;
}

// The interior layer on (straight rows), the reslot on: the street moved 30 m south. Until the edit settles its north plots stay where they
// were, bit for bit, and so keep out the interior plots they kept out; none of the street's plots on the land it left, every interior plot a
// Gap from every street plot, no plot in its clearance. Settled (one reslot): the street laid out along where it now is; interior plots with
// their base ids on the ground its north plots stood on; the same spacing. Moved back and settled: every plot as before, bit for bit, the
// base never laid out again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsFreedLandInteriorTest, "PCGPlugins.CSRoadNet.City.LotsFreedLandInterior",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsFreedLandInteriorTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsFreedLandTests_Network(World, CSCityLotsFreedLandTests_Cube(TEXT("SM_CSCityLotsFreedLandInterior")), true, true);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const FVector From(0.0, 0.0, 0.0);
	const FVector To(CSCityLotsFreedLandTests_Length, 0.0, 0.0);
	const FVector Down(0.0, -CSCityLotsFreedLandTests_Moved, 0.0);
	ACSRoadSplineActor* Street = CSCityLotsFreedLandTests_Road(World, Network, From, To);
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TArray<CSCity::FLot> StreetBefore;
	TArray<CSCity::FLot> InteriorBefore;
	CSCityLotsFreedLandTests_Split(Network, StreetBefore, InteriorBefore);
	TestTrue(FString::Printf(TEXT("built: interior plots (%d)"), InteriorBefore.Num()), InteriorBefore.Num() >= 40);
	const TArray<CSCity::FLot> North = StreetBefore.FilterByPredicate([](const CSCity::FLot& Lot) { return Lot.Centre.Y > 0.0; });
	TestTrue(FString::Printf(TEXT("built: street plots north of the street (%d)"), North.Num()), North.Num() >= 8);
	const TSet<uint64> InteriorBase = CSCityLotsFreedLandTests_Ids(Network->InteriorLotsForTest(true));
	const int32 Bases = Network->LotBasesForTest();
	const double Gap = double(Network->Lots.Gap) * 100.0;
	const double Half = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5;
	const double Front = Half + CSCityLotsFreedLandTests_Setback;
	const double Keep = Half + CSCityLotsFreedLandTests_Setback * 0.5;
	// No interior plot within a Gap of a street plot (two centimetres spared); no plot in the clearance of the street, at y = Y.
	auto Check = [&](const TArray<CSCity::FLot>& StreetLots, const TArray<CSCity::FLot>& InteriorLots, double Y, const TCHAR* Case)
	{
		TArray<FBox2D> Boxes;
		for (const CSCity::FLot& Lot : StreetLots) Boxes.Add(FBox2D(Lot.Corners).ExpandBy(Gap));
		int32 Near = 0;
		for (const CSCity::FLot& Lot : InteriorLots)
		{
			const FBox2D Box(Lot.Corners);
			for (int32 I = 0; I < StreetLots.Num(); I++)
			{
				if (!Box.Intersect(Boxes[I])) continue;
				const double Apart = CSCityLotsFreedLandTests_Apart(Lot.Corners, StreetLots[I].Corners);
				if (Apart >= Gap - 2.0) continue;
				if (Near++ < 4)
				{
					AddInfo(FString::Printf(TEXT("%s: interior plot %llx at (%.0f, %.0f) %.1f cm from street plot %llx at (%.0f, %.0f)"), Case, Lot.Id, Lot.Centre.X, Lot.Centre.Y, Apart,
						StreetLots[I].Id, StreetLots[I].Centre.X, StreetLots[I].Centre.Y));
				}
			}
		}
		TestEqual(FString::Printf(TEXT("%s: interior plots within a Gap of a street plot"), Case), Near, 0);
		TestEqual(FString::Printf(TEXT("%s: street plots in the street's clearance"), Case), CSCityLotsFreedLandTests_Into(*this, Case, StreetLots, Y, Keep), 0);
		TestEqual(FString::Printf(TEXT("%s: interior plots in the street's clearance"), Case), CSCityLotsFreedLandTests_Into(*this, Case, InteriorLots, Y, Keep), 0);
	};

	// Moved 30 m south, the edit not settled yet.
	CSCityLotsFreedLandTests_Place(Street, From + Down, To + Down);
	Network->Rebuild();
	TestEqual(TEXT("moved: error"), Network->LastError, FString());
	TArray<CSCity::FLot> StreetLots;
	TArray<CSCity::FLot> InteriorLots;
	CSCityLotsFreedLandTests_Split(Network, StreetLots, InteriorLots);
	FString Why;
	const int32 Kept = CSCityLotsFreedLandTests_Kept(StreetLots, North, Why);
	TestEqual(FString::Printf(TEXT("moved: the street's north plots where they were, not come forward to it (%s)"), *Why), Kept, North.Num());
	TestEqual(TEXT("moved: street plots on the land it left"), CSCityLotsFreedLandTests_InBand(*this, TEXT("moved"), StreetLots, Front), 0);
	Check(StreetLots, InteriorLots, -CSCityLotsFreedLandTests_Moved, TEXT("moved"));

	// Settled: the street laid out along where it now is, interior plots where its north plots stood.
	Network->ReslotLotsForTest();
	TestEqual(TEXT("settled: error"), Network->LastError, FString());
	TestEqual(TEXT("settled: one reslot"), Network->LotReslotsForTest(), 1);
	TestEqual(TEXT("settled: the base not laid out again"), Network->LotBasesForTest(), Bases);
	CSCityLotsFreedLandTests_Split(Network, StreetLots, InteriorLots);
	const int32 FromNorth = CSCityLotsFreedLandTests_Facing(StreetLots, -CSCityLotsFreedLandTests_Moved, Front, 1.0).Num();
	TestTrue(FString::Printf(TEXT("settled: street plots facing it from the north (%d)"), FromNorth), FromNorth >= 6);
	const int32 Where = CSCityLotsFreedLandTests_Facing(StreetLots, 0.0, Front, 1.0).Num() + CSCityLotsFreedLandTests_Facing(StreetLots, 0.0, Front, -1.0).Num();
	TestEqual(TEXT("settled: street plots facing where it was"), Where, 0);
	int32 Freed = 0;
	int32 FreedBase = 0;
	for (const CSCity::FLot& Lot : InteriorLots)
	{
		if (!North.ContainsByPredicate([&Lot](const CSCity::FLot& Was) { return CSCity::Overlap(Lot.Corners, Was.Corners); })) continue;
		Freed++;
		FreedBase += InteriorBase.Contains(Lot.Id) ? 1 : 0;
	}
	TestTrue(FString::Printf(TEXT("settled: interior plots with their base ids on the ground the north plots stood on (%d of %d there)"), FreedBase, Freed), FreedBase >= 4);
	Check(StreetLots, InteriorLots, -CSCityLotsFreedLandTests_Moved, TEXT("settled"));

	// Moved back and settled: every plot as before.
	CSCityLotsFreedLandTests_Place(Street, From, To);
	Network->Rebuild();
	TestEqual(TEXT("back: error"), Network->LastError, FString());
	Network->ReslotLotsForTest();
	TestEqual(TEXT("back: two reslots"), Network->LotReslotsForTest(), 2);
	CSCityLotsFreedLandTests_Split(Network, StreetLots, InteriorLots);
	bool bSame = CSCityLotsFreedLandTests_Same(StreetLots, StreetBefore, Why);
	TestTrue(FString::Printf(TEXT("back: the street's plots as before (%s)"), *Why), bSame);
	bSame = CSCityLotsFreedLandTests_Same(InteriorLots, InteriorBefore, Why);
	TestTrue(FString::Printf(TEXT("back: the interior plots as before (%s)"), *Why), bSame);
	TestEqual(TEXT("back: the base not laid out again"), Network->LotBasesForTest(), Bases);
	return true;
}

#endif
