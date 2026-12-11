// CityEditGpu wave 9 L8: the batch buildings' interior layer (CSCityLotsInterior.h): plots laid out along a direction field over the region round
// the roads, its rows before the street layer's; the roads only cut them. A street along +X at y = 0, 160 m long, on a network at the world's
// origin (its frame's origin too), as the plots' other tests (CSCityLotsGpuTests.cpp); the interior within 100 m of it.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityLayout.h"
#include "CSCityLotsCoupledPin.h"
#include "CSCityLotsInterior.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
constexpr double CSCityLotsInteriorTests_Length = 16000.0;
constexpr double CSCityLotsInteriorTests_Setback = 300.0;
constexpr float CSCityLotsInteriorTests_Reach = 100.0f;

// The engine's cube with Nanite on, so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityLotsInteriorTests_Cube(const TCHAR* Name)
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

// The plots' tests' network, with the interior layer as asked (within CSCityLotsInteriorTests_Reach of the roads).
ACSRoadNetworkActor* CSCityLotsInteriorTests_Network(UWorld* World, UStaticMesh* House, bool bInterior)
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
	Network->Lots.Setback = float(CSCityLotsInteriorTests_Setback * 0.01);
	Network->Lots.bInterior = bInterior;
	Network->Lots.InteriorReach = CSCityLotsInteriorTests_Reach;
	if (House) Network->BuildingMeshes = { House };
	return Network;
}

// A straight Small Road under the network (its space is the world's) from A to B.
ACSRoadSplineActor* CSCityLotsInteriorTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B)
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

// Half a road's width and half its setback: how far every plot keeps from its centre line.
double CSCityLotsInteriorTests_Keep(const ACSRoadNetworkActor* Network)
{
	return ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5 + CSCityLotsInteriorTests_Setback * 0.5;
}

// How near a plot comes to segment AB (0 where they meet).
double CSCityLotsInteriorTests_Gap(const CSCity::FPolygon& Plot, const FVector2D& A, const FVector2D& B)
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
bool CSCityLotsInteriorTests_SameLot(const CSCity::FLot& A, const CSCity::FLot& B, FString& OutWhy)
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
bool CSCityLotsInteriorTests_Same(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, FString& OutWhy)
{
	OutWhy.Reset();
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++) if (!CSCityLotsInteriorTests_SameLot(A[I], B[I], OutWhy)) return false;
	return true;
}

// The largest of a polygon's corners' turns off a right angle (degrees); its corners' count otherwise than four: 90.
double CSCityLotsInteriorTests_OffSquare(const CSCity::FPolygon& Corners)
{
	if (Corners.Num() != 4) return 90.0;
	double Worst = 0.0;
	for (int32 I = 0; I < 4; I++)
	{
		const FVector2D In = (Corners[(I + 3) % 4] - Corners[I]).GetSafeNormal();
		const FVector2D Out = (Corners[(I + 1) % 4] - Corners[I]).GetSafeNormal();
		Worst = FMath::Max(Worst, FMath::Abs(90.0 - FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(In.Dot(Out), -1.0, 1.0)))));
	}
	return Worst;
}

// Whether a polygon turns the same way at every corner (convex), counter-clockwise.
bool CSCityLotsInteriorTests_Convex(const CSCity::FPolygon& Corners)
{
	if (Corners.Num() < 3) return false;
	for (int32 I = 0; I < Corners.Num(); I++)
	{
		const FVector2D A = Corners[(I + 1) % Corners.Num()] - Corners[I];
		const FVector2D B = Corners[(I + 2) % Corners.Num()] - Corners[(I + 1) % Corners.Num()];
		if (FVector2D::CrossProduct(A, B) < -1.0) return false;
	}
	return true;
}
}

// The placeholder field: the same settings give the same pieces, another seed other ids, a region moved keeps the ids of the pieces it still
// has; one group a line, its lines a spacing apart. On the GPU, straight rows (no wave) along +X: every interior plot of the base is a rectangle
// of the frontage less a Gap by InteriorDepth, facing its line from half a Gap off it, the lines on their grid ((k + 1/2) x 2 (InteriorDepth +
// Gap) from the origin); laid out again (the Rebuild button), the same interior base bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsInteriorFieldTest, "PCGPlugins.CSRoadNet.City.LotsInteriorField",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsInteriorFieldTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsCoupledPin Coupled;
	if (!Coupled.Holds(*this)) return true;
	// The field alone (CPU): waves 40 m either way, 800 m long, lines 40 m apart along +X.
	const double Spacing = 4000.0;
	const double Reach = 4000.0;
	const CSCity::FWaveInteriorField Field(0.0, 4000.0, 80000.0, Spacing, 1);
	const CSCity::FInteriorRegion Region = CSCity::InteriorRegionOver(FBox2D(FVector2D(-20000.0, -20000.0), FVector2D(20000.0, 20000.0)));
	TArray<CSCity::FInteriorPiece> Pieces;
	Field.ListPieces(Region, Reach, Pieces);
	TestTrue(FString::Printf(TEXT("field: pieces over the region (%d)"), Pieces.Num()), Pieces.Num() >= 20);
	TSet<uint64> Ids;
	TMap<int32, uint64> Groups;
	TMap<FIntPoint, const CSCity::FInteriorPiece*> ByPlace;
	bool bOneGroup = true;
	for (const CSCity::FInteriorPiece& Piece : Pieces)
	{
		Ids.Add(Piece.Id);
		ByPlace.Add(FIntPoint(Piece.Line, Piece.Index), &Piece);
		if (const uint64* Group = Groups.Find(Piece.Line)) bOneGroup = bOneGroup && *Group == Piece.Group;
		else Groups.Add(Piece.Line, Piece.Group);
	}
	TestEqual(TEXT("field: every piece its own id"), Ids.Num(), Pieces.Num());
	TestTrue(TEXT("field: one group a line"), bOneGroup);
	TSet<uint64> GroupSet;
	for (const TPair<int32, uint64>& Pair : Groups) GroupSet.Add(Pair.Value);
	TestEqual(TEXT("field: every line its own group"), GroupSet.Num(), Groups.Num());
	// The next line's piece: the same band a spacing over (+Y: the field's across at 0 degrees).
	int32 Apart = 0;
	int32 Off = 0;
	for (const CSCity::FInteriorPiece& Piece : Pieces)
	{
		const CSCity::FInteriorPiece* const* Next = ByPlace.Find(FIntPoint(Piece.Line + 1, Piece.Index));
		if (!Next) continue;
		Apart++;
		const bool bSpaced = FMath::Abs((*Next)->Box.Min.Y - Piece.Box.Min.Y - Spacing) < 1e-6 && FMath::Abs((*Next)->Box.Min.X - Piece.Box.Min.X) < 1e-6;
		if (!bSpaced && Off++ < 4) AddError(FString::Printf(TEXT("field: line %d piece %d's band from y = %.3f, the next line's from %.3f (%.0f apart)"), Piece.Line, Piece.Index, Piece.Box.Min.Y, (*Next)->Box.Min.Y, Spacing));
	}
	TestTrue(FString::Printf(TEXT("field: pieces with a next line (%d)"), Apart), Apart >= 10);
	TestEqual(TEXT("field: lines a spacing apart"), Off, 0);
	// The same settings: the same pieces. Another seed: the same places, other ids.
	TArray<CSCity::FInteriorPiece> Again;
	CSCity::FWaveInteriorField(0.0, 4000.0, 80000.0, Spacing, 1).ListPieces(Region, Reach, Again);
	bool bSame = Again.Num() == Pieces.Num();
	for (int32 I = 0; bSame && I < Pieces.Num(); I++) bSame = Again[I].Id == Pieces[I].Id && Again[I].Group == Pieces[I].Group && Again[I].Box.Min == Pieces[I].Box.Min && Again[I].Box.Max == Pieces[I].Box.Max;
	TestTrue(TEXT("field: the same settings, the same pieces"), bSame);
	TArray<CSCity::FInteriorPiece> Drawn;
	CSCity::FWaveInteriorField(0.0, 4000.0, 80000.0, Spacing, 2).ListPieces(Region, Reach, Drawn);
	int32 Shared = 0;
	for (const CSCity::FInteriorPiece& Piece : Drawn) Shared += Ids.Contains(Piece.Id) ? 1 : 0;
	TestTrue(TEXT("field: another seed, pieces"), Drawn.Num() > 0);
	TestEqual(TEXT("field: another seed, no id the same"), Shared, 0);
	// A region two cells east: the pieces both have keep their ids.
	const CSCity::FInteriorRegion Moved = CSCity::InteriorRegionOver(FBox2D(FVector2D(-7200.0, -20000.0), FVector2D(32800.0, 20000.0)));
	TArray<CSCity::FInteriorPiece> There;
	Field.ListPieces(Moved, Reach, There);
	int32 Both = 0;
	int32 Kept = 0;
	for (const CSCity::FInteriorPiece& Piece : There)
	{
		const CSCity::FInteriorPiece* const* Was = ByPlace.Find(FIntPoint(Piece.Line, Piece.Index));
		if (!Was) continue;
		Both++;
		Kept += (*Was)->Id == Piece.Id && (*Was)->Group == Piece.Group ? 1 : 0;
	}
	TestTrue(FString::Printf(TEXT("field moved: pieces in both regions (%d)"), Both), Both >= 10);
	TestEqual(TEXT("field moved: their ids kept"), Kept, Both);

	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsInteriorTests_Network(World, CSCityLotsInteriorTests_Cube(TEXT("SM_CSCityLotsInteriorField")), true);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->Lots.FieldWave = 0.0f;
	CSCityLotsInteriorTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsInteriorTests_Length, 0.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("straight rows: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Interior = Network->InteriorLotsForTest(true);
	TestTrue(FString::Printf(TEXT("straight rows: interior plots in the base (%d)"), Interior.Num()), Interior.Num() >= 40);
	// A straight piece is 256 m long: 16 slots of the 16 m frontage, each plot the frontage less a Gap wide.
	const double Gap = double(Network->Lots.Gap) * 100.0;
	const double Depth = double(Network->Lots.InteriorDepth) * 100.0;
	const double Width = double(Network->Lots.Frontage) * 100.0 - Gap;
	const double Delta = 2.0 * (Depth + Gap);
	int32 Wrong = 0;
	for (const CSCity::FLot& Lot : Interior)
	{
		const FVector2D Front = Lot.Front.GetSafeNormal();
		// The line it faces: half a Gap past its front.
		const double Line = Lot.Centre.Y + Front.Y * (Lot.Depth * 0.5 + Gap * 0.5);
		const double K = Line / Delta - 0.5;
		const bool bGrid = FMath::Abs(Front.X) < 1e-4 && FMath::Abs(K - FMath::RoundToDouble(K)) * Delta < 1.0;
		const bool bSize = FMath::Abs(Lot.Width - Width) < 1.0 && FMath::Abs(Lot.Depth - Depth) < 1.0 && CSCityLotsInteriorTests_OffSquare(Lot.Corners) < 0.01;
		if (bGrid && bSize) continue;
		if (Wrong++ < 4)
		{
			AddError(FString::Printf(TEXT("straight rows: plot %llx at (%.0f, %.0f), %.1f x %.1f, %d corners, faces (%.3f, %.3f) a line at y = %.1f (k = %.3f)"), Lot.Id, Lot.Centre.X, Lot.Centre.Y,
				Lot.Width, Lot.Depth, Lot.Corners.Num(), Front.X, Front.Y, Line, K));
		}
	}
	TestEqual(TEXT("straight rows: plots off the grid or not the frontage by the depth"), Wrong, 0);
	// Laid out again from the same inputs: the same interior base.
	Network->RebuildAndRelayout();
	TestEqual(TEXT("laid out again: error"), Network->LastError, FString());
	FString Why;
	const bool bAgain = CSCityLotsInteriorTests_Same(Network->InteriorLotsForTest(true), Interior, Why);
	TestTrue(FString::Printf(TEXT("laid out again: the same interior base (%s)"), *Why), bAgain);
	return true;
}

// One street, the interior on (the default waves): its plots come in rows before the street's, which stay as they were bit for bit; they lie in
// the region, keep a Gap from each other, are convex with four corners at most, cover most of the ground between the street's plots and the
// region's edge, and none comes into the street's clearance. Off again: the base and the plots as they were without it, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsInteriorFillTest, "PCGPlugins.CSRoadNet.City.LotsInteriorFill",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsInteriorFillTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsInteriorTests_Network(World, CSCityLotsInteriorTests_Cube(TEXT("SM_CSCityLotsInteriorFill")), false);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	CSCityLotsInteriorTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsInteriorTests_Length, 0.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("off: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> StreetBase = Network->BaseLotsForTest();
	const TArray<CSCity::FLot> StreetPlots = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("off: street plots (%d)"), StreetBase.Num()), StreetBase.Num() >= 16);
	TestEqual(TEXT("off: no interior plot"), Network->InteriorLotsForTest(true).Num(), 0);

	// On: a new base, the interior layer's plots and the street's as they were.
	Network->Lots.bInterior = true;
	Network->Rebuild();
	TestEqual(TEXT("on: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Interior = Network->InteriorLotsForTest(true);
	TestTrue(FString::Printf(TEXT("on: interior plots (%d)"), Interior.Num()), Interior.Num() >= 60);
	TSet<uint64> InteriorIds;
	for (const CSCity::FLot& Lot : Interior) InteriorIds.Add(Lot.Id);
	const TArray<CSCity::FLot> Both = Network->BaseLotsForTest();
	TestEqual(TEXT("on: the base's plots both layers'"), Both.Num(), StreetBase.Num() + Interior.Num());
	FString Why;
	const bool bStreet = CSCityLotsInteriorTests_Same(Both.FilterByPredicate([&InteriorIds](const CSCity::FLot& Lot) { return !InteriorIds.Contains(Lot.Id); }), StreetBase, Why);
	TestTrue(FString::Printf(TEXT("on: the street's plots as they were (%s)"), *Why), bStreet);

	// In the region: within its reach of the street, a 64 m cell more.
	const double Reach = double(CSCityLotsInteriorTests_Reach) * 100.0 + 6400.0;
	int32 Outside = 0;
	for (const CSCity::FLot& Lot : Interior) Outside += Lot.Centre.X < -Reach || Lot.Centre.X > CSCityLotsInteriorTests_Length + Reach || FMath::Abs(Lot.Centre.Y) > Reach ? 1 : 0;
	TestEqual(TEXT("on: interior plots off the region"), Outside, 0);
	// Shapes: convex, four corners at most.
	int32 Misshapen = 0;
	for (const CSCity::FLot& Lot : Interior) Misshapen += Lot.Corners.Num() > 4 || !CSCityLotsInteriorTests_Convex(Lot.Corners) ? 1 : 0;
	TestEqual(TEXT("on: interior plots not convex or of more than four corners"), Misshapen, 0);
	// Apart: no two within a Gap of each other (two centimetres spared).
	const double Gap = double(Network->Lots.Gap) * 100.0;
	TArray<CSCity::FPolygon> Grown;
	TArray<FBox2D> Boxes;
	for (const CSCity::FLot& Lot : Interior)
	{
		Grown.Add(CSCity::Grow(Lot.Corners, Gap * 0.5 - 2.0));
		Boxes.Add(FBox2D(Grown.Last()));
	}
	int32 Near = 0;
	for (int32 I = 0; I < Interior.Num(); I++)
	{
		for (int32 J = I + 1; J < Interior.Num(); J++)
		{
			if (!Boxes[I].Intersect(Boxes[J]) || !CSCity::Overlap(Grown[I], Grown[J])) continue;
			if (Near++ < 4)
			{
				AddError(FString::Printf(TEXT("on: interior plots %llx at (%.0f, %.0f) and %llx at (%.0f, %.0f) within a Gap"), Interior[I].Id, Interior[I].Centre.X, Interior[I].Centre.Y,
					Interior[J].Id, Interior[J].Centre.X, Interior[J].Centre.Y));
			}
		}
	}
	TestEqual(TEXT("on: interior plots within a Gap of another"), Near, 0);
	// Covered: of the ground 60 to 90 m north of the street (past its plots, inside the region), sampled every 2 m, most is plots.
	int32 Samples = 0;
	int32 Covered = 0;
	for (double Y = 6000.0; Y <= 9000.0; Y += 200.0)
	{
		for (double X = 2000.0; X <= 14000.0; X += 200.0)
		{
			Samples++;
			const FVector2D Point(X, Y);
			for (int32 I = 0; I < Interior.Num(); I++)
			{
				if (!Boxes[I].IsInside(Point) || !CSCity::Contains(Interior[I].Corners, Point)) continue;
				Covered++;
				break;
			}
		}
	}
	const double Share = double(Covered) / double(FMath::Max(Samples, 1));
	TestTrue(FString::Printf(TEXT("on: the ground past the street's plots mostly plots (%.2f)"), Share), Share >= 0.5);
	// Derived: none comes into the street's clearance (the roads cut the interior's plots).
	const double Keep = CSCityLotsInteriorTests_Keep(Network);
	const TArray<CSCity::FLot> Pieces = Network->InteriorLotsForTest(false);
	TestTrue(FString::Printf(TEXT("on: interior plots derived (%d)"), Pieces.Num()), Pieces.Num() >= 60);
	int32 Into = 0;
	for (const CSCity::FLot& Lot : Pieces) Into += CSCityLotsInteriorTests_Gap(Lot.Corners, FVector2D(0.0, 0.0), FVector2D(CSCityLotsInteriorTests_Length, 0.0)) < Keep - 2.0 ? 1 : 0;
	TestEqual(TEXT("on: interior plots in the street's clearance"), Into, 0);

	// Off again: the base and the plots as they were without it.
	Network->Lots.bInterior = false;
	Network->Rebuild();
	TestEqual(TEXT("off again: error"), Network->LastError, FString());
	bool bSame = CSCityLotsInteriorTests_Same(Network->BaseLotsForTest(), StreetBase, Why);
	TestTrue(FString::Printf(TEXT("off again: the base as it was (%s)"), *Why), bSame);
	bSame = CSCityLotsInteriorTests_Same(Network->LotsForTest(), StreetPlots, Why);
	TestTrue(FString::Printf(TEXT("off again: the plots as they were (%s)"), *Why), bSame);
	TestEqual(TEXT("off again: no interior plot"), Network->InteriorLotsForTest(true).Num(), 0);
	return true;
}

// Straight interior rows (no wave), backs cut square (InteriorSlant 0): a road drawn across the interior after the base cuts its plots, none left
// in its clearance, each piece a rectangle of the least size or more; taken away, every interior plot is as it was before it came, bit for bit,
// and the base never changed.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsInteriorRoadCutTest, "PCGPlugins.CSRoadNet.City.LotsInteriorRoadCut",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsInteriorRoadCutTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsInteriorTests_Network(World, CSCityLotsInteriorTests_Cube(TEXT("SM_CSCityLotsInteriorRoadCut")), true);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->Lots.FieldWave = 0.0f;
	Network->Lots.InteriorSlant = 0.0f;
	CSCityLotsInteriorTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsInteriorTests_Length, 0.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Base = Network->InteriorLotsForTest(true);
	const TArray<CSCity::FLot> Before = Network->InteriorLotsForTest(false);
	TestTrue(FString::Printf(TEXT("built: interior plots (%d)"), Before.Num()), Before.Num() >= 40);

	// A road across the interior north of the street's plots, a slant from (30 m, 55 m) to (130 m, 90 m), drawn in the editor's way: it has no
	// plots of its own (not in the base), it only cuts.
	const FVector2D A(3000.0, 5500.0);
	const FVector2D B(13000.0, 9000.0);
	ACSRoadSplineActor* Across = CSCityLotsInteriorTests_Road(World, Network, FVector(A, 0.0), FVector(B, 0.0));
	if (!TestNotNull(TEXT("road across"), Across)) return false;
	CSRoadTest::TickBuild(Network);
	TestEqual(TEXT("drawn: error"), Network->LastError, FString());
	TestFalse(TEXT("drawn: nothing still to land"), Network->IsLotsPendingForTest());
	const TArray<CSCity::FLot> Cut = Network->InteriorLotsForTest(false);
	FString Why;
	TestFalse(TEXT("drawn: the interior plots it crosses are cut"), CSCityLotsInteriorTests_Same(Cut, Before, Why));
	const double Keep = CSCityLotsInteriorTests_Keep(Network);
	int32 Into = 0;
	for (const CSCity::FLot& Lot : Cut) Into += CSCityLotsInteriorTests_Gap(Lot.Corners, A, B) < Keep - 2.0 ? 1 : 0;
	TestEqual(TEXT("drawn: interior plots in its clearance"), Into, 0);
	// What is left of a plot: as wide and deep as the derive's least sizes or more (Lots.MinWidth, 4 m wide at least, half of MinDepth deep), a
	// rectangle (no back slanted: InteriorSlant 0).
	const double MinWidth = FMath::Max(double(Network->Lots.MinWidth) * 100.0, 400.0);
	const double MinDepth = FMath::Max(double(Network->Lots.MinWidth) * 100.0, FMath::Max(200.0, double(Network->Lots.MinDepth) * 50.0));
	int32 Small = 0;
	int32 Slanted = 0;
	for (const CSCity::FLot& Lot : Cut)
	{
		Small += Lot.Width < MinWidth - 1.0 || Lot.Depth < MinDepth - 1.0 ? 1 : 0;
		const double OffSquare = CSCityLotsInteriorTests_OffSquare(Lot.Corners);
		if (OffSquare < 0.5) continue;
		if (Slanted++ < 4) AddError(FString::Printf(TEXT("drawn: interior plot %llx at (%.0f, %.0f) of %d corners, %.2f degrees off square"), Lot.Id, Lot.Centre.X, Lot.Centre.Y, Lot.Corners.Num(), OffSquare));
	}
	TestEqual(TEXT("drawn: interior plots under the least size"), Small, 0);
	TestEqual(TEXT("drawn: interior plots not rectangles"), Slanted, 0);

	// Taken away: every interior plot as before it came; the base never changed.
	Across->Destroy();
	CSRoadTest::TickBuild(Network);
	TestEqual(TEXT("gone: error"), Network->LastError, FString());
	bool bSame = CSCityLotsInteriorTests_Same(Network->InteriorLotsForTest(false), Before, Why);
	TestTrue(FString::Printf(TEXT("gone: every interior plot as before (%s)"), *Why), bSame);
	bSame = CSCityLotsInteriorTests_Same(Network->InteriorLotsForTest(true), Base, Why);
	TestTrue(FString::Printf(TEXT("gone: the interior base as it was (%s)"), *Why), bSame);
	TestEqual(TEXT("gone: the base laid out once"), Network->LotBasesForTest(), 1);
	return true;
}

#endif
