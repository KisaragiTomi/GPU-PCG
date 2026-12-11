// CityEditGpu wave 9 L8, step 3: the street layer laid out again once a road edit settles (FLotsGpu::Reslot; the user's ruling of 2026-11-25:
// the roads that changed, both sides). A street along +X at y = 0, 160 m long, on a network at the world's origin, as the plots' other tests;
// a side street north from it at x = 80 m, drawn, moved and taken away; a road across the street's plots with sizes painted over them before
// and after the edit settles.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFieldActor.h"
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
constexpr double CSCityLotsReslotTests_Length = 16000.0;
constexpr double CSCityLotsReslotTests_Setback = 300.0;
// What a plot may come into a road's clearance by: the layout keeps plots off discs round the road's points (a metre apart at most), whose
// union lies up to a metre squared over eight clearances inside the road's own (2 to 3 cm) between them.
constexpr double CSCityLotsReslotTests_Spare = 5.0;

// The engine's cube with Nanite on, so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityLotsReslotTests_Cube(const TCHAR* Name)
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

ACSRoadNetworkActor* CSCityLotsReslotTests_Network(UWorld* World, UStaticMesh* House, bool bInterior)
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
	Network->Lots.Setback = float(CSCityLotsReslotTests_Setback * 0.01);
	Network->Lots.bReslot = true;
	Network->Lots.bInterior = bInterior;
	Network->Lots.InteriorReach = 100.0f;
	Network->Lots.FieldWave = 0.0f;
	if (House) Network->BuildingMeshes = { House };
	return Network;
}

// A straight Small Road under the network (its space is the world's) from A to B, or moved there.
void CSCityLotsReslotTests_Place(ACSRoadSplineActor* Road, const FVector& A, const FVector& B)
{
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::Local);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
}

ACSRoadSplineActor* CSCityLotsReslotTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = TEXT("Small Road");
	CSCityLotsReslotTests_Place(Road, A, B);
	return Road;
}

// How near a plot comes to segment AB (0 where they meet).
double CSCityLotsReslotTests_Gap(const CSCity::FPolygon& Plot, const FVector2D& A, const FVector2D& B)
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
// and overlapped: a mitred corner reaches further than the distance it is grown by (by half again at a slanted side's), so two plots more
// than a Gap apart could seem nearer.
double CSCityLotsReslotTests_Apart(const CSCity::FPolygon& A, const CSCity::FPolygon& B)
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

// A road's centre line, for the clearance count.
struct FCSCityLotsReslotTests_Line
{
	FVector2D A;
	FVector2D B;
};

// How many plots come into a road's clearance (Keep, less CSCityLotsReslotTests_Spare); the first few told, for the log.
int32 CSCityLotsReslotTests_Into(FAutomationTestBase& Test, const TCHAR* What, const TArray<CSCity::FLot>& Lots, TConstArrayView<FCSCityLotsReslotTests_Line> Roads, double Keep)
{
	int32 Into = 0;
	for (const CSCity::FLot& Lot : Lots)
	{
		for (const FCSCityLotsReslotTests_Line& Road : Roads)
		{
			const double Gap = CSCityLotsReslotTests_Gap(Lot.Corners, Road.A, Road.B);
			if (Gap >= Keep - CSCityLotsReslotTests_Spare) continue;
			if (Into++ < 4)
			{
				Test.AddInfo(FString::Printf(TEXT("%s: plot %llx at (%.0f, %.0f), %.0f by %.0f cm, facing (%.2f, %.2f), %.1f cm from the road (%.0f, %.0f)-(%.0f, %.0f)"), What, Lot.Id,
					Lot.Centre.X, Lot.Centre.Y, Lot.Width, Lot.Depth, Lot.Front.X, Lot.Front.Y, Gap, Road.A.X, Road.A.Y, Road.B.X, Road.B.Y));
			}
			break;
		}
	}
	return Into;
}

// Every field of two plots bit for bit; what differs first, for the message.
bool CSCityLotsReslotTests_SameLot(const CSCity::FLot& A, const CSCity::FLot& B, FString& OutWhy)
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
bool CSCityLotsReslotTests_Same(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, FString& OutWhy)
{
	OutWhy.Reset();
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++) if (!CSCityLotsReslotTests_SameLot(A[I], B[I], OutWhy)) return false;
	return true;
}

// The plots facing a street along +Y at x = X: their fronts across it, Front cm from its centre line, towards it.
TArray<CSCity::FLot> CSCityLotsReslotTests_Facing(const TArray<CSCity::FLot>& Lots, double X, double Front)
{
	return Lots.FilterByPredicate([X, Front](const CSCity::FLot& Lot)
	{
		const FVector2D Facing = Lot.Front.GetSafeNormal();
		const FVector2D Middle = Lot.Centre + Facing * (Lot.Depth * 0.5);
		return FMath::Abs(Facing.Y) < 1e-3 && FMath::Abs(FMath::Abs(Middle.X - X) - Front) < 2.0 && (Middle.X - X) * Facing.X < 0.0;
	});
}

TSet<uint64> CSCityLotsReslotTests_Ids(const TArray<CSCity::FLot>& Lots)
{
	TSet<uint64> Out;
	for (const CSCity::FLot& Lot : Lots) Out.Add(Lot.Id);
	return Out;
}
}

// A side street drawn after the base: it has no plots of its own until the edit settles, then the street layer lays out its two sides from
// the roads as they are now, and the street's round it among them (one reslot; the base not laid out again, as many rows), no plot in a
// road's clearance. Moved 20 m east: laid out along where it now is; away from the street (where the two streets' plots never give way to each
// other) as many plots along it, none with an id one had before (CityEditGpu wave 11 L: a plot's id is its slot's middle's), none left where it
// was. Moved back: the plots along it as before it moved, bit for bit, ids and all. Taken away: every plot as before it came, bit for bit.
// With the reslot off, a street drawn after the base never gets plots of its own.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsReslotTest, "PCGPlugins.CSRoadNet.City.LotsReslot",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsReslotTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsReslotTests_Network(World, CSCityLotsReslotTests_Cube(TEXT("SM_CSCityLotsReslot")), false);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	CSCityLotsReslotTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsReslotTests_Length, 0.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: plots (%d)"), Before.Num()), Before.Num() >= 16);
	const int32 Bases = Network->LotBasesForTest();
	const int32 Rows = Network->CurrentLotsGpu() ? Network->CurrentLotsGpu()->NumRows() : 0;
	const double Front = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5 + CSCityLotsReslotTests_Setback;
	const double Keep = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5 + CSCityLotsReslotTests_Setback * 0.5;
	auto Roads = [](double X)
	{
		return TArray<FCSCityLotsReslotTests_Line>{ { FVector2D(0.0, 0.0), FVector2D(CSCityLotsReslotTests_Length, 0.0) }, { FVector2D(X, 0.0), FVector2D(X, 12000.0) } };
	};

	// Drawn: no plot of its own yet (it only cuts the street's).
	ACSRoadSplineActor* Side = CSCityLotsReslotTests_Road(World, Network, FVector(8000.0, 0.0, 0.0), FVector(8000.0, 12000.0, 0.0));
	if (!TestNotNull(TEXT("side street"), Side)) return false;
	Network->Rebuild();
	TestEqual(TEXT("drawn: error"), Network->LastError, FString());
	TestTrue(TEXT("drawn: a reslot to come"), Network->IsReslotPendingForTest());
	TestEqual(TEXT("drawn: no plot faces it yet"), CSCityLotsReslotTests_Facing(Network->LotsForTest(), 8000.0, Front).Num(), 0);
	TestEqual(TEXT("drawn: no plot in a road's clearance"), CSCityLotsReslotTests_Into(*this, TEXT("drawn"), Network->LotsForTest(), Roads(8000.0), Keep), 0);

	// Settled: its two sides laid out, and the street's round it.
	Network->ReslotLotsForTest();
	TestEqual(TEXT("settled: error"), Network->LastError, FString());
	TestFalse(TEXT("settled: no reslot to come"), Network->IsReslotPendingForTest());
	TestEqual(TEXT("settled: one reslot"), Network->LotReslotsForTest(), 1);
	TestEqual(TEXT("settled: the base not laid out again"), Network->LotBasesForTest(), Bases);
	TestEqual(TEXT("settled: as many rows"), Network->CurrentLotsGpu() ? Network->CurrentLotsGpu()->NumRows() : -1, Rows);
	const TArray<CSCity::FLot> Settled = Network->LotsForTest();
	const TArray<CSCity::FLot> Along = CSCityLotsReslotTests_Facing(Settled, 8000.0, Front);
	TestTrue(FString::Printf(TEXT("settled: plots facing it (%d)"), Along.Num()), Along.Num() >= 6);
	TestEqual(TEXT("settled: no plot in a road's clearance"), CSCityLotsReslotTests_Into(*this, TEXT("settled"), Settled, Roads(8000.0), Keep), 0);

	// Moved 20 m east: laid out along where it now is. Away from the street, farther than its deepest plot and a Gap, as many plots along it
	// (nearer, the street's plots round where they meet and the side street's may give way to each other otherwise than before), each with an
	// id none had before: their slots' middles moved.
	CSCityLotsReslotTests_Place(Side, FVector(10000.0, 0.0, 0.0), FVector(10000.0, 12000.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("moved: error"), Network->LastError, FString());
	Network->ReslotLotsForTest();
	TestEqual(TEXT("moved: two reslots"), Network->LotReslotsForTest(), 2);
	const TArray<CSCity::FLot> Moved = Network->LotsForTest();
	const TArray<CSCity::FLot> AlongMoved = CSCityLotsReslotTests_Facing(Moved, 10000.0, Front);
	const double Far = Front + (double(Network->Lots.FillDepth) + double(Network->Lots.Gap)) * 100.0 + 1000.0;
	auto Away = [Far](const TArray<CSCity::FLot>& Lots) { return Lots.FilterByPredicate([Far](const CSCity::FLot& Lot) { return Lot.Centre.Y > Far; }); };
	const TSet<uint64> AwayBefore = CSCityLotsReslotTests_Ids(Away(Along));
	const TSet<uint64> AwayMoved = CSCityLotsReslotTests_Ids(Away(AlongMoved));
	TestTrue(FString::Printf(TEXT("moved: plots facing it away from the street (%d)"), AwayMoved.Num()), AwayMoved.Num() >= 4);
	TestEqual(TEXT("moved: as many of them as before"), AwayMoved.Num(), AwayBefore.Num());
	TestEqual(TEXT("moved: of them, those with an id one had before"), AwayMoved.Intersect(AwayBefore).Num(), 0);
	TestEqual(TEXT("moved: none facing where it was"), CSCityLotsReslotTests_Facing(Moved, 8000.0, Front).Num(), 0);
	TestEqual(TEXT("moved: no plot in a road's clearance"), CSCityLotsReslotTests_Into(*this, TEXT("moved"), Moved, Roads(10000.0), Keep), 0);
	TestEqual(TEXT("moved: the base not laid out again"), Network->LotBasesForTest(), Bases);

	// Moved back and settled: the plots along it as before it moved, their ids with them.
	CSCityLotsReslotTests_Place(Side, FVector(8000.0, 0.0, 0.0), FVector(8000.0, 12000.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("moved back: error"), Network->LastError, FString());
	Network->ReslotLotsForTest();
	TestEqual(TEXT("moved back: three reslots"), Network->LotReslotsForTest(), 3);
	FString Why;
	bool bBack = CSCityLotsReslotTests_Same(CSCityLotsReslotTests_Facing(Network->LotsForTest(), 8000.0, Front), Along, Why);
	TestTrue(FString::Printf(TEXT("moved back: the plots along it as before it moved (%s)"), *Why), bBack);
	TestEqual(TEXT("moved back: the base not laid out again"), Network->LotBasesForTest(), Bases);

	// Taken away: every plot as before it came.
	Side->Destroy();
	Network->Rebuild();
	TestEqual(TEXT("gone: error"), Network->LastError, FString());
	Network->ReslotLotsForTest();
	bBack = CSCityLotsReslotTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("gone: every plot as before it came (%s)"), *Why), bBack);
	TestEqual(TEXT("gone: the base not laid out again"), Network->LotBasesForTest(), Bases);

	// The reslot off: a street drawn after the base never gets plots of its own.
	Network->Lots.bReslot = false;
	ACSRoadSplineActor* Late = CSCityLotsReslotTests_Road(World, Network, FVector(8000.0, 0.0, 0.0), FVector(8000.0, 12000.0, 0.0));
	if (!TestNotNull(TEXT("late street"), Late)) return false;
	Network->Rebuild();
	Network->ReslotLotsForTest();
	TestFalse(TEXT("off: no reslot to come"), Network->IsReslotPendingForTest());
	TestEqual(TEXT("off: no plot faces it"), CSCityLotsReslotTests_Facing(Network->LotsForTest(), 8000.0, Front).Num(), 0);
	return true;
}

// The interior layer on (straight rows), a side street drawn through it and laid out once the edit settles: the interior plots keep a Gap from
// every street plot, the side street's too, and stay out of both roads' clearance. Taken away again: the interior plots and the street's as
// before it came, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsInteriorReslotTest, "PCGPlugins.CSRoadNet.City.LotsInteriorReslot",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsInteriorReslotTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsReslotTests_Network(World, CSCityLotsReslotTests_Cube(TEXT("SM_CSCityLotsInteriorReslot")), true);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	CSCityLotsReslotTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsReslotTests_Length, 0.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	const TArray<CSCity::FLot> InteriorBefore = Network->InteriorLotsForTest(false);
	TestTrue(FString::Printf(TEXT("built: interior plots (%d)"), InteriorBefore.Num()), InteriorBefore.Num() >= 40);
	const double Gap = double(Network->Lots.Gap) * 100.0;
	const double Keep = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5 + CSCityLotsReslotTests_Setback * 0.5;

	ACSRoadSplineActor* Side = CSCityLotsReslotTests_Road(World, Network, FVector(8000.0, 0.0, 0.0), FVector(8000.0, 9000.0, 0.0));
	if (!TestNotNull(TEXT("side street"), Side)) return false;
	Network->Rebuild();
	Network->ReslotLotsForTest();
	TestEqual(TEXT("settled: error"), Network->LastError, FString());
	TestEqual(TEXT("settled: one reslot"), Network->LotReslotsForTest(), 1);
	const TArray<CSCity::FLot> Interior = Network->InteriorLotsForTest(false);
	TSet<uint64> InteriorIds = CSCityLotsReslotTests_Ids(Interior);
	const TArray<CSCity::FLot> Street = Network->LotsForTest().FilterByPredicate([&InteriorIds](const CSCity::FLot& Lot) { return !InteriorIds.Contains(Lot.Id); });
	TestTrue(FString::Printf(TEXT("settled: the side street's plots (%d street plots)"), Street.Num()), Street.Num() > Before.Num() - InteriorBefore.Num());
	// How near each interior plot comes to each street plot: a Gap at least (two centimetres spared).
	TArray<FBox2D> Boxes;
	for (const CSCity::FLot& Lot : Street) Boxes.Add(FBox2D(Lot.Corners).ExpandBy(Gap));
	int32 Near = 0;
	for (const CSCity::FLot& Lot : Interior)
	{
		const FBox2D Box(Lot.Corners);
		for (int32 I = 0; I < Street.Num(); I++)
		{
			if (!Box.Intersect(Boxes[I])) continue;
			const double Apart = CSCityLotsReslotTests_Apart(Lot.Corners, Street[I].Corners);
			if (Apart >= Gap - 2.0) continue;
			if (Near++ < 4)
			{
				AddInfo(FString::Printf(TEXT("settled: interior plot %llx at (%.0f, %.0f), %.0f by %.0f cm, %.1f cm from street plot %llx at (%.0f, %.0f), %.0f by %.0f cm"), Lot.Id, Lot.Centre.X,
					Lot.Centre.Y, Lot.Width, Lot.Depth, Apart, Street[I].Id, Street[I].Centre.X, Street[I].Centre.Y, Street[I].Width, Street[I].Depth));
			}
		}
	}
	TestEqual(TEXT("settled: interior plots within a Gap of a street plot"), Near, 0);
	const TArray<FCSCityLotsReslotTests_Line> Roads = { { FVector2D(0.0, 0.0), FVector2D(CSCityLotsReslotTests_Length, 0.0) }, { FVector2D(8000.0, 0.0), FVector2D(8000.0, 9000.0) } };
	TestEqual(TEXT("settled: interior plots in a road's clearance"), CSCityLotsReslotTests_Into(*this, TEXT("settled, interior"), Interior, Roads, Keep), 0);
	TestEqual(TEXT("settled: street plots in a road's clearance"), CSCityLotsReslotTests_Into(*this, TEXT("settled, street"), Street, Roads, Keep), 0);

	Side->Destroy();
	Network->Rebuild();
	Network->ReslotLotsForTest();
	TestEqual(TEXT("gone: error"), Network->LastError, FString());
	FString Why;
	bool bSame = CSCityLotsReslotTests_Same(Network->InteriorLotsForTest(false), InteriorBefore, Why);
	TestTrue(FString::Printf(TEXT("gone: the interior plots as before (%s)"), *Why), bSame);
	bSame = CSCityLotsReslotTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("gone: every plot as before (%s)"), *Why), bSame);
	return true;
}

// A road drawn across the street's north plots after the base, then sizes painted over them before the edit settles: laid out again from what
// it was laid out from (the base's roads), their columns kept among those roads too, so the road still cuts them. Settled (one reslot) and
// the sizes erased: laid out again among the roads as they now are. No plot in either road's clearance at any step; the road taken away and
// settled, every plot as before it came, bit for bit, the base never laid out again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsMapsAfterRoadTest, "PCGPlugins.CSRoadNet.City.LotsMapsAfterRoad",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsMapsAfterRoadTest::RunTest(const FString& Parameters)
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
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsReslotTests_Network(World, CSCityLotsReslotTests_Cube(TEXT("SM_CSCityLotsMapsAfterRoad")), false);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	CSCityLotsReslotTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsReslotTests_Length, 0.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: plots (%d)"), Before.Num()), Before.Num() >= 16);
	const int32 Bases = Network->LotBasesForTest();
	const double Keep = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5 + CSCityLotsReslotTests_Setback * 0.5;
	const FVector2D A(4000.0, 1300.0);
	const FVector2D B(12000.0, 3000.0);
	const TArray<FCSCityLotsReslotTests_Line> Roads = { { FVector2D(0.0, 0.0), FVector2D(CSCityLotsReslotTests_Length, 0.0) }, { A, B } };

	// A road across the street's north plots, a slant from (40 m, 13 m) to (120 m, 30 m), drawn after the base: it cuts them.
	ACSRoadSplineActor* Across = CSCityLotsReslotTests_Road(World, Network, FVector(A, 0.0), FVector(B, 0.0));
	if (!TestNotNull(TEXT("road across"), Across)) return false;
	Network->Rebuild();
	TestEqual(TEXT("drawn: error"), Network->LastError, FString());
	TestTrue(TEXT("drawn: a reslot to come"), Network->IsReslotPendingForTest());
	TestEqual(TEXT("drawn: no plot in a road's clearance"), CSCityLotsReslotTests_Into(*this, TEXT("drawn"), Network->LotsForTest(), Roads, Keep), 0);

	// 8 m sizes over the plots it crosses, before the edit settles: laid out again there, still cut by it.
	const FVector2D PaintMin(3000.0, 0.0);
	const FVector2D PaintMax(13000.0, 6000.0);
	const int32 Relayouts = Network->LotRelayoutsForTest().X;
	Field->SetBuildingSizeInBox(PaintMin, PaintMax, 8.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("painted: error"), Network->LastError, FString());
	TestTrue(TEXT("painted: laid out again there"), Network->LotRelayoutsForTest().X > Relayouts);
	TestTrue(TEXT("painted: the reslot still to come"), Network->IsReslotPendingForTest());
	TestEqual(TEXT("painted: no plot in a road's clearance"), CSCityLotsReslotTests_Into(*this, TEXT("painted"), Network->LotsForTest(), Roads, Keep), 0);

	// Settled: the road's two sides laid out, the street's round it among the roads as they now are.
	Network->ReslotLotsForTest();
	TestEqual(TEXT("settled: error"), Network->LastError, FString());
	TestEqual(TEXT("settled: one reslot"), Network->LotReslotsForTest(), 1);
	TestEqual(TEXT("settled: no plot in a road's clearance"), CSCityLotsReslotTests_Into(*this, TEXT("settled"), Network->LotsForTest(), Roads, Keep), 0);

	// The sizes erased: laid out again from what the reslot packed.
	Field->SetBuildingSizeInBox(PaintMin, PaintMax, 0.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("erased: error"), Network->LastError, FString());
	TestEqual(TEXT("erased: no plot in a road's clearance"), CSCityLotsReslotTests_Into(*this, TEXT("erased"), Network->LotsForTest(), Roads, Keep), 0);

	// Taken away and settled: every plot as before it came.
	Across->Destroy();
	Network->Rebuild();
	Network->ReslotLotsForTest();
	TestEqual(TEXT("gone: error"), Network->LastError, FString());
	FString Why;
	const bool bBack = CSCityLotsReslotTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("gone: every plot as before it came (%s)"), *Why), bBack);
	TestEqual(TEXT("gone: the base not laid out again"), Network->LotBasesForTest(), Bases);
	return true;
}

#endif
