// CityEditGpu wave 12 D2 (CSCityLotsGpu.h, Decoupled; the user's rulings of 2026-12-08, Saved/CityEditGpu_Wave12/D/design.md 9.1): the
// base is the interior layer over Lots.BaseArea, roads or none; the street layer is laid out along the roads, and again once each road edit
// settles; the derive seats every piece, keeps off a street's reserved ground as off a building placed by hand, pushes an interior front a
// street piece stands over back past it, and hides a dragged road's street rows the road has left. D2b: every road but a garage's driveway has
// street plots, each attached to its road only where the road is about as high as the ground under it. CSCity.LotsBaseDecoupled is set to 1 by
// each test and put back after, CSCity.LotsFacingField to 0 (D3's facing layer would take the waves' place) and CSCity.LotsProjectToRoads to 0
// (D6a has no street layer: its tests are CSCityLotsProjectTests.cpp, design.md 12.8; one set with a higher priority, as the console's, skips
// the test with a warning). Small Roads on a network at the world's origin (a road's space is the world's), the
// engine's cube as every building (no kit: no plinth), no terrain but where a test writes a snapshot; plots 10 m deep, 3 m back from their
// roads; straight interior rows along +X (FieldAngle 0, FieldWave 0): with InteriorDepth 18 m and a Gap of 2 m the field's lines run at
// y = 20 m + 40 m k, a row either side of each, from 1 m to 19 m off it, its fronts towards it. Every box a few 64 m cells, so that each test
// lays out a few dozen plots.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Containers/Ticker.h"
#include "CSCityFieldActor.h"
#include "CSCityGrid.h"
#include "CSCityLayout.h"
#include "CSCityLotsInterior.h"
#include "CSCityManualLot.h"
#include "CSCityStreetActor.h"
#include "CSMeshWrite.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
// A street along +X from the world's origin, as the plots' other tests have it (CSCityLotsFreedLandTests.cpp), and how far it is dragged.
constexpr double CSCityLotsDecoupledTests_Length = 16000.0;
constexpr double CSCityLotsDecoupledTests_Setback = 300.0;
constexpr double CSCityLotsDecoupledTests_Moved = 3000.0;
// What a plot may come into a road's clearance by (the layout keeps plots off discs round the road's points: CSCityLotsReslotTests.cpp).
constexpr double CSCityLotsDecoupledTests_Spare = 5.0;

// The switch set to 1 for a test, CSCity.LotsFacingField to 0 (these tests' interior layer is the waves', not D3's facing layer) and
// CSCity.LotsProjectToRoads to 0 (these tests' street layer is D2's: D6a has none), as they were after; Holds: whether they hold (one set with
// a higher priority, as the console's, stays).
struct FCSCityLotsDecoupledTests_Switch
{
	IConsoleVariable* Var = nullptr;
	int32 Was = 0;
	IConsoleVariable* Facing = nullptr;
	int32 FacingWas = 0;
	IConsoleVariable* Project = nullptr;
	int32 ProjectWas = 0;

	FCSCityLotsDecoupledTests_Switch()
		: Var(IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.LotsBaseDecoupled")))
		, Facing(IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.LotsFacingField")))
		, Project(IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.LotsProjectToRoads")))
	{
		Was = Var ? Var->GetInt() : 0;
		FacingWas = Facing ? Facing->GetInt() : 0;
		ProjectWas = Project ? Project->GetInt() : 0;
		if (Var) Var->Set(1, ECVF_SetByCode);
		if (Facing) Facing->Set(0, ECVF_SetByCode);
		if (Project) Project->Set(0, ECVF_SetByCode);
	}
	~FCSCityLotsDecoupledTests_Switch()
	{
		if (Var) Var->Set(Was, ECVF_SetByCode);
		if (Facing) Facing->Set(FacingWas, ECVF_SetByCode);
		if (Project) Project->Set(ProjectWas, ECVF_SetByCode);
	}
	FCSCityLotsDecoupledTests_Switch(const FCSCityLotsDecoupledTests_Switch&) = delete;
	FCSCityLotsDecoupledTests_Switch& operator=(const FCSCityLotsDecoupledTests_Switch&) = delete;
	bool Holds() const
	{
		return Var && Var->GetInt() == 1 && (!Facing || Facing->GetInt() == 0) && (!Project || Project->GetInt() == 0);
	}
};

// The road library (else skipped, with a warning) and the switch at 1 (else skipped, with a warning; no switch: failed). False: skipped or
// failed (the test returns whether the switch is there).
bool CSCityLotsDecoupledTests_Begin(FAutomationTestBase& Test, const FCSCityLotsDecoupledTests_Switch& Switch)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		Test.AddWarning(Lib.Error + TEXT(" (skipped)"));
		return false;
	}
	if (!Test.TestNotNull(TEXT("CSCity.LotsBaseDecoupled"), Switch.Var)) return false;
	if (Switch.Holds()) return true;
	Test.AddWarning(TEXT("CSCity.LotsBaseDecoupled does not hold 1, or CSCity.LotsFacingField or CSCity.LotsProjectToRoads 0 (set with a higher priority): skipped"));
	return false;
}

// The engine's cube with Nanite on, as every building: no kit, so no plinth.
UStaticMesh* CSCityLotsDecoupledTests_Cube(const TCHAR* Name)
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

// A network at Location building its batch buildings in 64 m tiles: every plot built, 10 m deep, 3 m back from its road, 4 m wide at least, no
// block filled; the reslot and the interior layer off (decoupled, the street layer is laid out again once edits settle and the base is the
// interior layer whatever they say); straight interior rows along +X; its base over Area (m, its own x and y; not valid: the default).
ACSRoadNetworkActor* CSCityLotsDecoupledTests_Network(UWorld* World, const TCHAR* Mesh, const FBox2D& Area, const FVector& Location = FVector::ZeroVector)
{
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!Network) return nullptr;
	Network->SetActorLocation(Location);
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->bBatchBuildings = true;
	Network->bBuildGround = false;
	Network->Lots.MinWidth = 4.0f;
	Network->Lots.Vacancy = 0.0f;
	Network->Lots.Setback = float(CSCityLotsDecoupledTests_Setback * 0.01);
	Network->Lots.bFillBlocks = false;
	Network->Lots.MinDepth = 10.0f;
	Network->Lots.MaxDepth = 10.0f;
	Network->Lots.bReslot = false;
	Network->Lots.bInterior = false;
	Network->Lots.FieldAngle = 0.0f;
	Network->Lots.FieldWave = 0.0f;
	Network->Lots.BaseArea = Area;
	if (UStaticMesh* House = CSCityLotsDecoupledTests_Cube(Mesh)) Network->BuildingMeshes = { House };
	return Network;
}

// A road of Prefab under the network (its space the world's), straight from point to point, or moved there.
void CSCityLotsDecoupledTests_Place(ACSRoadSplineActor* Road, const TArray<FVector>& Points)
{
	Road->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::Local);
	for (int32 I = 0; I < Points.Num(); I++) Road->Spline->SetSplinePointType(I, ESplinePointType::Linear, I + 1 == Points.Num());
}

ACSRoadSplineActor* CSCityLotsDecoupledTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const TArray<FVector>& Points, const TCHAR* Prefab = TEXT("Small Road"))
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = Prefab;
	CSCityLotsDecoupledTests_Place(Road, Points);
	return Road;
}

// A building placed by hand, W by D cm, its footprint's middle at Middle, facing +Y, on the ground; its plot its footprint.
FCSCityManualLot CSCityLotsDecoupledTests_Lot(const FVector2D& Middle, double W, double D)
{
	FCSCityManualLot Lot;
	Lot.Origin = ECSCityManualLotOrigin::Placed;
	Lot.Seed = 7;
	const FVector2D Hx(W * 0.5, 0.0);
	const FVector2D Hy(0.0, D * 0.5);
	Lot.Corners = { Middle - Hx - Hy, Middle + Hx - Hy, Middle + Hx + Hy, Middle - Hx + Hy };
	Lot.Centre = Middle;
	Lot.Front = FVector2D(0.0, 1.0);
	Lot.Width = W;
	Lot.Depth = D;
	Lot.Height = 1500.0;
	return Lot;
}

// Every field of two plots bit for bit; what differs first, for the message.
bool CSCityLotsDecoupledTests_SameLot(const CSCity::FLot& A, const CSCity::FLot& B, FString& OutWhy)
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

// A copy of Lots in a fixed order, whatever order they were read in (a base's is its rows'): by id, then by middle.
TArray<CSCity::FLot> CSCityLotsDecoupledTests_Sorted(TArray<CSCity::FLot> Lots)
{
	Lots.Sort([](const CSCity::FLot& A, const CSCity::FLot& B)
	{
		if (A.Id != B.Id) return A.Id < B.Id;
		if (A.Centre.X != B.Centre.X) return A.Centre.X < B.Centre.X;
		return A.Centre.Y < B.Centre.Y;
	});
	return Lots;
}

// Two sets of plots (each by id) the same bit for bit; the first difference in OutWhy.
bool CSCityLotsDecoupledTests_Same(const TArray<CSCity::FLot>& InA, const TArray<CSCity::FLot>& InB, FString& OutWhy)
{
	OutWhy.Reset();
	const TArray<CSCity::FLot> A = CSCityLotsDecoupledTests_Sorted(InA);
	const TArray<CSCity::FLot> B = CSCityLotsDecoupledTests_Sorted(InB);
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++) if (!CSCityLotsDecoupledTests_SameLot(A[I], B[I], OutWhy)) return false;
	return true;
}

// Two sets of plots (each by id) of the same ids and shapes, what stands against what the base has (each read back its own way): corners,
// middles, widths and depths within a hundredth of a centimetre, fronts the same way. The first difference in OutWhy.
bool CSCityLotsDecoupledTests_SameShapes(const TArray<CSCity::FLot>& InA, const TArray<CSCity::FLot>& InB, FString& OutWhy)
{
	OutWhy.Reset();
	const TArray<CSCity::FLot> A = CSCityLotsDecoupledTests_Sorted(InA);
	const TArray<CSCity::FLot> B = CSCityLotsDecoupledTests_Sorted(InB);
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	constexpr double Tolerance = 0.01;
	for (int32 I = 0; I < A.Num(); I++)
	{
		const CSCity::FLot& P = A[I];
		const CSCity::FLot& Q = B[I];
		bool bSame = P.Id == Q.Id && P.Corners.Num() == Q.Corners.Num() && P.Centre.Equals(Q.Centre, Tolerance) && FMath::Abs(P.Width - Q.Width) <= Tolerance
			&& FMath::Abs(P.Depth - Q.Depth) <= Tolerance && P.Front.GetSafeNormal().Equals(Q.Front.GetSafeNormal(), 1e-5);
		for (int32 C = 0; bSame && C < P.Corners.Num(); C++) bSame = P.Corners[C].Equals(Q.Corners[C], Tolerance);
		if (bSame) continue;
		OutWhy = FString::Printf(TEXT("plot %llx at (%.0f, %.0f), %.0f by %.0f cm, against %llx at (%.0f, %.0f), %.0f by %.0f cm"), P.Id, P.Centre.X, P.Centre.Y, P.Width, P.Depth, Q.Id,
			Q.Centre.X, Q.Centre.Y, Q.Width, Q.Depth);
		return false;
	}
	return true;
}

// How many of Was stand among Lots as they were, bit for bit (by id); the first that does not, in OutWhy.
int32 CSCityLotsDecoupledTests_Kept(const TArray<CSCity::FLot>& Lots, const TArray<CSCity::FLot>& Was, FString& OutWhy)
{
	OutWhy.Reset();
	int32 Kept = 0;
	for (const CSCity::FLot& Lot : Was)
	{
		const CSCity::FLot* Now = Lots.FindByPredicate([&Lot](const CSCity::FLot& Other) { return Other.Id == Lot.Id; });
		FString One;
		if (Now && CSCityLotsDecoupledTests_SameLot(*Now, Lot, One)) Kept++;
		else if (OutWhy.IsEmpty()) OutWhy = Now ? One : FString::Printf(TEXT("plot %llx gone"), Lot.Id);
	}
	return Kept;
}

TSet<uint64> CSCityLotsDecoupledTests_Ids(const TArray<CSCity::FLot>& Lots)
{
	TSet<uint64> Out;
	for (const CSCity::FLot& Lot : Lots) Out.Add(Lot.Id);
	return Out;
}

// How many plots of Was stand among Lots, in whatever shape (by id).
int32 CSCityLotsDecoupledTests_Standing(const TArray<CSCity::FLot>& Lots, const TArray<CSCity::FLot>& Was)
{
	const TSet<uint64> Ids = CSCityLotsDecoupledTests_Ids(Lots);
	int32 Standing = 0;
	for (const CSCity::FLot& Lot : Was) Standing += Ids.Contains(Lot.Id) ? 1 : 0;
	return Standing;
}

// The plots standing now, the street layer's (by id) and the interior layer's (its pieces as they came back).
void CSCityLotsDecoupledTests_Split(const ACSRoadNetworkActor* Network, TArray<CSCity::FLot>& OutStreet, TArray<CSCity::FLot>& OutInterior)
{
	OutInterior = Network->InteriorLotsForTest(false);
	const TSet<uint64> Interior = CSCityLotsDecoupledTests_Ids(OutInterior);
	OutStreet = Network->LotsForTest().FilterByPredicate([&Interior](const CSCity::FLot& Lot) { return !Interior.Contains(Lot.Id); });
}

// How near a plot comes to segment AB (0 where they meet).
double CSCityLotsDecoupledTests_Gap(const CSCity::FPolygon& Plot, const FVector2D& A, const FVector2D& B)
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

// How near two convex polygons come (0 where they overlap): the least of each one's corners to the other's sides.
double CSCityLotsDecoupledTests_Apart(const CSCity::FPolygon& A, const CSCity::FPolygon& B)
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

// How far every plot keeps from a road's centre line (cm): half its default width and half the network's plot setback.
double CSCityLotsDecoupledTests_Keep(const ACSRoadNetworkActor* Network, const FString& Prefab)
{
	return ACSRoadNetworkActor::RoadWidth(Network, Prefab) * 0.5 + double(Network->Lots.Setback) * 100.0 * 0.5;
}

// How many plots come into the clearance (Keep, less CSCityLotsDecoupledTests_Spare) of a straight road from A to B; the first few told.
int32 CSCityLotsDecoupledTests_Into(FAutomationTestBase& Test, const TCHAR* What, const TArray<CSCity::FLot>& Lots, const FVector2D& A, const FVector2D& B, double Keep)
{
	int32 Into = 0;
	for (const CSCity::FLot& Lot : Lots)
	{
		const double Gap = CSCityLotsDecoupledTests_Gap(Lot.Corners, A, B);
		if (Gap >= Keep - CSCityLotsDecoupledTests_Spare) continue;
		if (Into++ < 4) Test.AddInfo(FString::Printf(TEXT("%s: plot %llx at (%.0f, %.0f), %.0f by %.0f cm, %.1f cm from the road"), What, Lot.Id, Lot.Centre.X, Lot.Centre.Y, Lot.Width, Lot.Depth, Gap));
	}
	return Into;
}

// How many interior plots come within a Gap of a street plot (two centimetres spared); the first few told.
int32 CSCityLotsDecoupledTests_Near(FAutomationTestBase& Test, const TCHAR* What, const TArray<CSCity::FLot>& StreetLots, const TArray<CSCity::FLot>& InteriorLots, double Gap)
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
			const double Apart = CSCityLotsDecoupledTests_Apart(Lot.Corners, StreetLots[I].Corners);
			if (Apart >= Gap - 2.0) continue;
			if (Near++ < 4)
			{
				Test.AddInfo(FString::Printf(TEXT("%s: interior plot %llx at (%.0f, %.0f) %.1f cm from street plot %llx at (%.0f, %.0f)"), What, Lot.Id, Lot.Centre.X, Lot.Centre.Y, Apart,
					StreetLots[I].Id, StreetLots[I].Centre.X, StreetLots[I].Centre.Y));
			}
		}
	}
	return Near;
}

// The plots facing the street along +X at y = Y from Side of it (1 north, -1 south): their fronts along it, Front cm from its centre line,
// towards it.
TArray<CSCity::FLot> CSCityLotsDecoupledTests_Facing(const TArray<CSCity::FLot>& Lots, double Y, double Front, double Side)
{
	return Lots.FilterByPredicate([Y, Front, Side](const CSCity::FLot& Lot)
	{
		const FVector2D Facing = Lot.Front.GetSafeNormal();
		const FVector2D Middle = Lot.Centre + Facing * (Lot.Depth * 0.5);
		return FMath::Abs(Facing.X) < 1e-3 && FMath::Abs((Middle.Y - Y) * Side - Front) < 2.0 && Facing.Y * Side < 0.0;
	});
}

// The box round the 64 m cells the interior layer is laid out over for a base area (m, the network's own x and y, no rotation; the cells
// counted from the network's place rounded to 64 m, its tile frame's origin): world cm (CSCity::InteriorRegionOver).
FBox2D CSCityLotsDecoupledTests_Region(const ACSRoadNetworkActor* Network, const FBox2D& Area)
{
	const FVector2D Location(Network->GetActorLocation());
	const FVector2D Origin(FMath::RoundToDouble(Location.X / CSCity::GridPageCm) * CSCity::GridPageCm, FMath::RoundToDouble(Location.Y / CSCity::GridPageCm) * CSCity::GridPageCm);
	const FVector2D Min = Area.Min * 100.0 + Location - Origin;
	const FVector2D Max = Area.Max * 100.0 + Location - Origin;
	const double Cell = CSCity::InteriorRegionCellCm;
	const FVector2D First(FMath::FloorToDouble(Min.X / Cell) * Cell, FMath::FloorToDouble(Min.Y / Cell) * Cell);
	const FVector2D Last(FMath::FloorToDouble(Max.X / Cell) * Cell + Cell, FMath::FloorToDouble(Max.Y / Cell) * Cell + Cell);
	return FBox2D(Origin + First, Origin + Last);
}

// How many plots' middles lie off Region (a centimetre spared); the first few told.
int32 CSCityLotsDecoupledTests_Off(FAutomationTestBase& Test, const TCHAR* What, const TArray<CSCity::FLot>& Lots, const FBox2D& Region)
{
	const FBox2D Spared = Region.ExpandBy(1.0);
	int32 Off = 0;
	for (const CSCity::FLot& Lot : Lots)
	{
		if (Spared.IsInside(Lot.Centre)) continue;
		if (Off++ < 4) Test.AddInfo(FString::Printf(TEXT("%s: plot %llx at (%.0f, %.0f) off the cells (%s)"), What, Lot.Id, Lot.Centre.X, Lot.Centre.Y, *Region.ToString()));
	}
	return Off;
}

// The road map's prefab id of the record in Slot (its first row's w, CSRoadMapCommon.ush).
uint32 CSCityLotsDecoupledTests_PrefabOf(const CSRoad::FRoadMapMirror& Mirror, uint32 Slot)
{
	const float W = Mirror.Roads[int32(Slot * CSRoad::RoadMapRoadStride)].W;
	uint32 Id = 0;
	FMemory::Memcpy(&Id, &W, sizeof(Id));
	return Id;
}

// A road the network's map holds, as plots keep from it: its centre curve (curve 0, world cm) at 64 even steps of its parameter, its prefab,
// its flags (CSRoad::RoadMapFlag) and how far plots keep from it.
struct FCSCityLotsDecoupledTests_Centre
{
	TArray<FVector2D> Points;
	FString Prefab;
	uint32 Flags = 0;
	double Keep = 0.0;
};

// The roads the network's map holds whose boxes meet Box (world cm), its mirror caught up (waits for the GPU); none without a map.
TArray<FCSCityLotsDecoupledTests_Centre> CSCityLotsDecoupledTests_Centres(const ACSRoadNetworkActor* Network, const FBox2D& Box)
{
	TArray<FCSCityLotsDecoupledTests_Centre> Out;
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	if (!Map || !Map->CatchUpMirror()) return Out;
	const CSRoad::FRoadMapMirror& Mirror = Map->GetMirror();
	TArray<uint32> Slots;
	Mirror.RoadsIn(Box, Slots);
	for (const uint32 Slot : Slots)
	{
		FCSCityLotsDecoupledTests_Centre& Centre = Out.AddDefaulted_GetRef();
		Centre.Prefab = Map->PrefabName(CSCityLotsDecoupledTests_PrefabOf(Mirror, Slot));
		Centre.Flags = Mirror.RoadFlags(Slot);
		Centre.Keep = CSCityLotsDecoupledTests_Keep(Network, Centre.Prefab);
		FVector K[4];
		Mirror.RoadCurve(Slot, 0u, K);
		for (int32 S = 0; S <= 64; S++)
		{
			const double T = double(S) / 64.0;
			const double U = 1.0 - T;
			Centre.Points.Add(FVector2D(K[0] * (U * U * U) + K[1] * (3.0 * U * U * T) + K[2] * (3.0 * U * T * T) + K[3] * (T * T * T)));
		}
	}
	return Out;
}

// How many plots come nearer a road the map holds than it keeps them, less Spare (cm); the first few told.
int32 CSCityLotsDecoupledTests_IntoRoads(FAutomationTestBase& Test, const TCHAR* What, const TArray<CSCity::FLot>& Lots, const TArray<FCSCityLotsDecoupledTests_Centre>& Roads, double Spare)
{
	int32 Into = 0;
	for (const CSCity::FLot& Lot : Lots)
	{
		for (const FCSCityLotsDecoupledTests_Centre& Road : Roads)
		{
			double Gap = TNumericLimits<double>::Max();
			for (int32 I = 0; I + 1 < Road.Points.Num(); I++) Gap = FMath::Min(Gap, CSCityLotsDecoupledTests_Gap(Lot.Corners, Road.Points[I], Road.Points[I + 1]));
			if (Gap >= Road.Keep - Spare) continue;
			if (Into++ < 4) Test.AddInfo(FString::Printf(TEXT("%s: plot %llx at (%.0f, %.0f), %.0f by %.0f cm, %.1f cm from a %s's centre line (it keeps %.1f)"), What, Lot.Id, Lot.Centre.X, Lot.Centre.Y, Lot.Width, Lot.Depth, Gap, *Road.Prefab, Road.Keep));
			break;
		}
	}
	return Into;
}

// The network's road map's serial (0: none yet).
uint64 CSCityLotsDecoupledTests_Serial(const ACSRoadNetworkActor* Network)
{
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	return Map ? Map->GetSerial() : 0;
}

// Whether a build, an update asked for, the plots (those held for the road map too) or the writes are still on their way.
bool CSCityLotsDecoupledTests_Busy(const ACSRoadNetworkActor* Network)
{
	return Network->IsBuilding() || Network->IsUpdatePending() || Network->IsGroundScanPendingForTest() || Network->IsLotsPendingForTest() || CSMeshWrite::MeshWritesInFlight() > 0;
}

// A tick as the editor runs it, then the render thread and the GPU given a moment.
void CSCityLotsDecoupledTests_TickOnce(ACSRoadNetworkActor* Network)
{
	Network->Tick(0.0f);
	FTSTicker::GetCoreTicker().Tick(0.0f);
	FlushRenderingCommands();
	FPlatformProcess::Sleep(0.002f);
}

// Ticks until nothing is on its way.
void CSCityLotsDecoupledTests_Settle(ACSRoadNetworkActor* Network)
{
	for (int32 Frame = 0; Frame < 3000 && CSCityLotsDecoupledTests_Busy(Network); Frame++) CSCityLotsDecoupledTests_TickOnce(Network);
}

// A flat snapshot of no roads, written to Saved/CSCityTests/LotsDecoupled/Name: its playable area Half m either way of the world's origin,
// its world map four times as wide. Its path; empty: not written.
FString CSCityLotsDecoupledTests_Snapshot(const TCHAR* Name, double Half)
{
	const FString Directory = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("CSCityTests"), TEXT("LotsDecoupled"), Name));
	IFileManager::Get().MakeDirectory(*Directory, true);
	TArray<uint16> Flat;
	Flat.SetNumZeroed(16 * 16);
	const TArrayView64<const uint8> Bytes(reinterpret_cast<const uint8*>(Flat.GetData()), int64(Flat.Num()) * int64(sizeof(uint16)));
	const FString Json = FString::Printf(TEXT("{ \"format\": \"cs2-road-network-v1\", \"source\": {}, \"nodes\": [], \"roads\": [], \"terrain\": { \"heightScaleOffset\": [200.0, 0.0], ")
		TEXT("\"playable\": { \"width\": 16, \"height\": 16, \"file\": \"playable.r16\" }, \"playableOffset\": [%.1f, %.1f], \"playableArea\": [%.1f, %.1f], ")
		TEXT("\"world\": { \"width\": 16, \"height\": 16, \"file\": \"world.r16\" }, \"worldOffset\": [%.1f, %.1f], \"worldSize\": [%.1f, %.1f] } }\n"), -Half, -Half, 2.0 * Half, 2.0 * Half,
		-4.0 * Half, -4.0 * Half, 8.0 * Half, 8.0 * Half);
	const FString Path = FPaths::Combine(Directory, TEXT("network.json"));
	if (!FFileHelper::SaveArrayToFile(Bytes, *FPaths::Combine(Directory, TEXT("playable.r16"))) || !FFileHelper::SaveArrayToFile(Bytes, *FPaths::Combine(Directory, TEXT("world.r16")))
		|| !FFileHelper::SaveStringToFile(Json, *Path)) return FString();
	return Path;
}
}

// No road: the base is the interior layer over the box, every plot's middle in its cells, every plot standing as the base has it. A road drawn
// north to south across the box, then the Rebuild button: the interior layer laid out bit for bit as with no road (the base has nothing to do
// with the roads), the street layer along the road, interior plots cut, none in its clearance. The road taken away (a build, its reslot still
// to come): its street rows stand no more, every plot standing as the interior base has it; the same once settled and after the Rebuild button.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsDecoupledNoRoadsTest, "PCGPlugins.CSRoadNet.City.LotsDecoupledNoRoads",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsDecoupledNoRoadsTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsDecoupledTests_Switch Switch;
	if (!CSCityLotsDecoupledTests_Begin(*this, Switch)) return Switch.Var != nullptr;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	const FBox2D Area(FVector2D(0.0, 0.0), FVector2D(191.0, 127.0));
	ACSRoadNetworkActor* Network = CSCityLotsDecoupledTests_Network(World, TEXT("SM_CSCityLotsDecoupledNoRoads"), Area);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->Rebuild();
	TestEqual(TEXT("no road: error"), Network->LastError, FString());
	TestEqual(TEXT("no road: the base laid out"), Network->LotBasesForTest(), 1);
	const TArray<CSCity::FLot> Base = Network->InteriorLotsForTest(true);
	TestTrue(FString::Printf(TEXT("no road: interior plots in the base (%d)"), Base.Num()), Base.Num() >= 40);
	TestEqual(TEXT("no road: base plots off the box's cells"), CSCityLotsDecoupledTests_Off(*this, TEXT("no road"), Base, CSCityLotsDecoupledTests_Region(Network, Area)), 0);
	FString Why;
	bool bSame = CSCityLotsDecoupledTests_SameShapes(Network->LotsForTest(), Base, Why);
	TestTrue(FString::Printf(TEXT("no road: every plot standing as the base has it (%s)"), *Why), bSame);

	// A road north to south across the box at x = 100 m, and the Rebuild button.
	const FVector2D A(10000.0, -5000.0);
	const FVector2D B(10000.0, 18000.0);
	ACSRoadSplineActor* Road = CSCityLotsDecoupledTests_Road(World, Network, { FVector(A, 0.0), FVector(B, 0.0) });
	if (!TestNotNull(TEXT("road"), Road)) return false;
	Network->RebuildAndRelayout();
	TestEqual(TEXT("road: error"), Network->LastError, FString());
	TestEqual(TEXT("road: the base laid out again"), Network->LotBasesForTest(), 2);
	bSame = CSCityLotsDecoupledTests_Same(Network->InteriorLotsForTest(true), Base, Why);
	TestTrue(FString::Printf(TEXT("road: the interior layer laid out as with no road, bit for bit (%s)"), *Why), bSame);
	TArray<CSCity::FLot> Street;
	TArray<CSCity::FLot> Interior;
	CSCityLotsDecoupledTests_Split(Network, Street, Interior);
	TestTrue(FString::Printf(TEXT("road: street plots along it (%d)"), Street.Num()), Street.Num() >= 8);
	TestFalse(TEXT("road: interior plots cut"), CSCityLotsDecoupledTests_SameShapes(Interior, Base, Why));
	const double Keep = CSCityLotsDecoupledTests_Keep(Network, TEXT("Small Road"));
	TestEqual(TEXT("road: plots in its clearance"), CSCityLotsDecoupledTests_Into(*this, TEXT("road"), Network->LotsForTest(), A, B, Keep), 0);

	// Taken away: a build (no road: its street rows stand no more), its reslot, the Rebuild button.
	Road->Destroy();
	Network->Rebuild();
	TestEqual(TEXT("taken away: error"), Network->LastError, FString());
	TestEqual(TEXT("taken away: the base not laid out again"), Network->LotBasesForTest(), 2);
	bSame = CSCityLotsDecoupledTests_SameShapes(Network->LotsForTest(), Base, Why);
	TestTrue(FString::Printf(TEXT("taken away: every plot standing as the interior base has it (%s)"), *Why), bSame);
	Network->ReslotLotsForTest();
	TestEqual(TEXT("taken away, settled: one reslot"), Network->LotReslotsForTest(), 1);
	bSame = CSCityLotsDecoupledTests_SameShapes(Network->LotsForTest(), Base, Why);
	TestTrue(FString::Printf(TEXT("taken away, settled: every plot standing as the interior base has it (%s)"), *Why), bSame);
	Network->RebuildAndRelayout();
	TestEqual(TEXT("relaid: error"), Network->LastError, FString());
	TestEqual(TEXT("relaid: the base laid out again"), Network->LotBasesForTest(), 3);
	bSame = CSCityLotsDecoupledTests_Same(Network->InteriorLotsForTest(true), Base, Why);
	TestTrue(FString::Printf(TEXT("relaid: the interior layer as at first, bit for bit (%s)"), *Why), bSame);
	bSame = CSCityLotsDecoupledTests_SameShapes(Network->LotsForTest(), Base, Why);
	TestTrue(FString::Printf(TEXT("relaid: every plot standing as the base has it (%s)"), *Why), bSame);
	return true;
}

// A street along +X at y = 0, 160 m long, over a box of two rows of cells: interior plots behind its plots, their fronts pushed back from
// them. Dragged 30 m south (a build; its reslot still to come, the user's answer 6): no plot of its street rows stands, nothing faces where it
// was, the base shows where its north plots stood (interior plots with their base ids), every interior plot a Gap from every street plot,
// nothing in the road's clearance; every plot derived again writes no tile (the build derived all the drag changed). Settled (one reslot): the
// street laid out along where it now is, plots facing it from both sides, none facing where it was. Dragged back and settled: every plot as at
// first, bit for bit; the base never laid out again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsDecoupledDragTest, "PCGPlugins.CSRoadNet.City.LotsDecoupledDrag",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsDecoupledDragTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsDecoupledTests_Switch Switch;
	if (!CSCityLotsDecoupledTests_Begin(*this, Switch)) return Switch.Var != nullptr;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsDecoupledTests_Network(World, TEXT("SM_CSCityLotsDecoupledDrag"), FBox2D(FVector2D(0.0, -64.0), FVector2D(191.0, 63.0)));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const FVector From(0.0, 0.0, 0.0);
	const FVector To(CSCityLotsDecoupledTests_Length, 0.0, 0.0);
	const FVector Down(0.0, -CSCityLotsDecoupledTests_Moved, 0.0);
	ACSRoadSplineActor* Street = CSCityLotsDecoupledTests_Road(World, Network, { From, To });
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TArray<CSCity::FLot> StreetBefore;
	TArray<CSCity::FLot> InteriorBefore;
	CSCityLotsDecoupledTests_Split(Network, StreetBefore, InteriorBefore);
	const TArray<CSCity::FLot> North = StreetBefore.FilterByPredicate([](const CSCity::FLot& Lot) { return Lot.Centre.Y > 0.0; });
	TestTrue(FString::Printf(TEXT("built: street plots north of the street (%d)"), North.Num()), North.Num() >= 8);
	TestTrue(FString::Printf(TEXT("built: interior plots (%d)"), InteriorBefore.Num()), InteriorBefore.Num() >= 16);
	const TSet<uint64> InteriorBase = CSCityLotsDecoupledTests_Ids(Network->InteriorLotsForTest(true));
	const int32 Bases = Network->LotBasesForTest();
	const double Gap = double(Network->Lots.Gap) * 100.0;
	const double Half = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5;
	const double Front = Half + CSCityLotsDecoupledTests_Setback;
	const double Keep = Half + CSCityLotsDecoupledTests_Setback * 0.5;
	// Every interior plot a Gap from every street plot; no plot in the clearance of the street, at y = Y.
	auto Check = [&](const TCHAR* Case, double Y)
	{
		TArray<CSCity::FLot> StreetLots;
		TArray<CSCity::FLot> InteriorLots;
		CSCityLotsDecoupledTests_Split(Network, StreetLots, InteriorLots);
		TestEqual(FString::Printf(TEXT("%s: interior plots within a Gap of a street plot"), Case), CSCityLotsDecoupledTests_Near(*this, Case, StreetLots, InteriorLots, Gap), 0);
		TestEqual(FString::Printf(TEXT("%s: plots in the street's clearance"), Case),
			CSCityLotsDecoupledTests_Into(*this, Case, Network->LotsForTest(), FVector2D(0.0, Y), FVector2D(CSCityLotsDecoupledTests_Length, Y), Keep), 0);
	};
	Check(TEXT("built"), 0.0);

	// Dragged 30 m south, the edit not settled yet.
	CSCityLotsDecoupledTests_Place(Street, { From + Down, To + Down });
	Network->Rebuild();
	TestEqual(TEXT("dragged: error"), Network->LastError, FString());
	TestTrue(TEXT("dragged: a reslot to come"), Network->IsReslotPendingForTest());
	TestEqual(TEXT("dragged: the base not laid out again"), Network->LotBasesForTest(), Bases);
	const TArray<CSCity::FLot> Dragged = Network->LotsForTest();
	TestEqual(TEXT("dragged: plots of its street rows standing"), CSCityLotsDecoupledTests_Standing(Dragged, StreetBefore), 0);
	int32 Where = CSCityLotsDecoupledTests_Facing(Dragged, 0.0, Front, 1.0).Num() + CSCityLotsDecoupledTests_Facing(Dragged, 0.0, Front, -1.0).Num();
	TestEqual(TEXT("dragged: plots facing where it was"), Where, 0);
	int32 Shown = 0;
	for (const CSCity::FLot& Lot : Network->InteriorLotsForTest(false))
	{
		if (!InteriorBase.Contains(Lot.Id)) continue;
		Shown += North.ContainsByPredicate([&Lot](const CSCity::FLot& Was) { return CSCity::Overlap(Lot.Corners, Was.Corners); }) ? 1 : 0;
	}
	TestTrue(FString::Printf(TEXT("dragged: interior plots with their base ids where its north plots stood (%d)"), Shown), Shown >= 4);
	Check(TEXT("dragged"), -CSCityLotsDecoupledTests_Moved);
	Network->RederiveAllLotsForTest();
	TestEqual(TEXT("dragged: every plot derived again: no tile written"), Network->BuildingTilesRebuilt, 0);

	// Settled: laid out along where it now is.
	Network->ReslotLotsForTest();
	TestEqual(TEXT("settled: error"), Network->LastError, FString());
	TestFalse(TEXT("settled: no reslot to come"), Network->IsReslotPendingForTest());
	TestEqual(TEXT("settled: one reslot"), Network->LotReslotsForTest(), 1);
	TestEqual(TEXT("settled: the base not laid out again"), Network->LotBasesForTest(), Bases);
	const TArray<CSCity::FLot> Settled = Network->LotsForTest();
	const int32 FromNorth = CSCityLotsDecoupledTests_Facing(Settled, -CSCityLotsDecoupledTests_Moved, Front, 1.0).Num();
	const int32 FromSouth = CSCityLotsDecoupledTests_Facing(Settled, -CSCityLotsDecoupledTests_Moved, Front, -1.0).Num();
	TestTrue(FString::Printf(TEXT("settled: plots facing it from the north (%d)"), FromNorth), FromNorth >= 6);
	TestTrue(FString::Printf(TEXT("settled: plots facing it from the south (%d)"), FromSouth), FromSouth >= 6);
	Where = CSCityLotsDecoupledTests_Facing(Settled, 0.0, Front, 1.0).Num() + CSCityLotsDecoupledTests_Facing(Settled, 0.0, Front, -1.0).Num();
	TestEqual(TEXT("settled: plots facing where it was"), Where, 0);
	Check(TEXT("settled"), -CSCityLotsDecoupledTests_Moved);
	Network->RederiveAllLotsForTest();
	TestEqual(TEXT("settled: every plot derived again: no tile written"), Network->BuildingTilesRebuilt, 0);

	// Dragged back and settled: every plot as at first.
	CSCityLotsDecoupledTests_Place(Street, { From, To });
	Network->Rebuild();
	TestEqual(TEXT("back: error"), Network->LastError, FString());
	Network->ReslotLotsForTest();
	TestEqual(TEXT("back: two reslots"), Network->LotReslotsForTest(), 2);
	FString Why;
	const bool bSame = CSCityLotsDecoupledTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("back: every plot as at first (%s)"), *Why), bSame);
	TestEqual(TEXT("back: the base not laid out again"), Network->LotBasesForTest(), Bases);
	return true;
}

// An interior plot made a manual building where it stands (as its handle dragged makes it one: ACSRoadNetworkActor::ManualLotOf): nothing
// stands under it (no plot within half a Gap of it), every other plot as it was. Moved 40 m north (the edit's end; the user's ruling: a drag is
// a copy, the base is the same): the plot back where it was, bit for bit, nothing under the building where it now stands, the plot there gone.
// Taken out: every plot as at first, the base laid out once.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsDecoupledManualTest, "PCGPlugins.CSRoadNet.City.LotsDecoupledManual",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsDecoupledManualTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsDecoupledTests_Switch Switch;
	if (!CSCityLotsDecoupledTests_Begin(*this, Switch)) return Switch.Var != nullptr;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsDecoupledTests_Network(World, TEXT("SM_CSCityLotsDecoupledManual"), FBox2D(FVector2D(0.0, 0.0), FVector2D(127.0, 127.0)));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: interior plots (%d)"), Before.Num()), Before.Num() >= 24);
	// A plot in the box's middle whose row's next, 40 m north (the same side of the next field line), is in the box too.
	const CSCity::FLot* Picked = Before.FindByPredicate([](const CSCity::FLot& Lot) { return Lot.Centre.X > 4000.0 && Lot.Centre.X < 8800.0 && Lot.Centre.Y > 4000.0 && Lot.Centre.Y < 8000.0; });
	if (!TestNotNull(TEXT("built: a plot in the box's middle"), Picked)) return false;
	const CSCity::FLot X = *Picked;
	FCSCityManualLot Lot;
	if (!TestTrue(TEXT("the plot as a manual building"), Network->ManualLotOf(X.Id, Lot))) return false;
	const double Gap = double(Network->Lots.Gap) * 100.0;
	// What a manual building keeps plots off: its plot grown by its setback and half a Gap (two centimetres spared).
	auto Kept = [Gap](const FCSCityManualLot& Manual) { return CSCity::Grow(CSCity::Grow(Manual.Corners, Manual.Setback), Gap * 0.5 - 2.0); };
	auto Under = [](const TArray<CSCity::FLot>& Lots, const CSCity::FPolygon& Ground)
	{
		int32 Count = 0;
		for (const CSCity::FLot& One : Lots) Count += CSCity::Overlap(One.Corners, Ground) ? 1 : 0;
		return Count;
	};
	const int64 Id = Field->AddManualLot(Lot);
	Network->Rebuild();
	TestEqual(TEXT("made manual: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Made = Network->LotsForTest();
	TestEqual(TEXT("made manual: plots under it"), Under(Made, Kept(Lot)), 0);
	const TArray<CSCity::FLot> Others = Before.FilterByPredicate([&X](const CSCity::FLot& One) { return One.Id != X.Id; });
	FString Why;
	int32 Standing = CSCityLotsDecoupledTests_Kept(Made, Others, Why);
	TestEqual(FString::Printf(TEXT("made manual: every other plot as it was (%s)"), *Why), Standing, Others.Num());
	TestEqual(TEXT("made manual: no plot but those"), Made.Num(), Others.Num());

	// Moved 40 m north.
	TestTrue(TEXT("moved"), Field->MoveManualLot(Id, FVector(0.0, 4000.0, 0.0)));
	Field->EndManualEdit();
	const FCSCityManualLot* Moved = Field->FindManualLot(Id);
	if (!TestNotNull(TEXT("moved: the manual building"), Moved)) return false;
	TestTrue(FString::Printf(TEXT("moved: 40 m north (%s)"), *Moved->Centre.ToString()), Moved->Centre.Equals(Lot.Centre + FVector2D(0.0, 4000.0), 1.0));
	const CSCity::FPolygon There = Kept(*Moved);
	Network->Rebuild();
	TestEqual(TEXT("moved: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> After = Network->LotsForTest();
	Standing = CSCityLotsDecoupledTests_Kept(After, { X }, Why);
	TestEqual(FString::Printf(TEXT("moved: the plot back where it was, bit for bit (%s)"), *Why), Standing, 1);
	TestEqual(TEXT("moved: plots under it"), Under(After, There), 0);
	const int32 Was = Under(Before, There);
	TestTrue(FString::Printf(TEXT("moved: plots where it now stands before it came (%d)"), Was), Was >= 1);

	// Taken out.
	TestTrue(TEXT("taken out"), Field->RemoveManualLot(Id));
	Network->Rebuild();
	TestEqual(TEXT("taken out: error"), Network->LastError, FString());
	const bool bSame = CSCityLotsDecoupledTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("taken out: every plot as at first (%s)"), *Why), bSame);
	TestEqual(TEXT("taken out: the base laid out once"), Network->LotBasesForTest(), 1);
	return true;
}

// A city street hung under the road along +X (CSCityStreetActor.h), lining it from 20 m to 100 m (the user's answer 9): the base never
// changes with it (not laid out round its reserved ground, nor laid out again; the Rebuild button lays the base out as without it, bit for
// bit); the derive keeps every plot off its reserved ground as off a building placed by hand; every plot derived again writes no tile. Taken
// away: every plot as before it came, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsDecoupledStreetReservedTest, "PCGPlugins.CSRoadNet.City.LotsDecoupledStreetReserved",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsDecoupledStreetReservedTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsDecoupledTests_Switch Switch;
	if (!CSCityLotsDecoupledTests_Begin(*this, Switch)) return Switch.Var != nullptr;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsDecoupledTests_Network(World, TEXT("SM_CSCityLotsDecoupledStreetReserved"), FBox2D(FVector2D(0.0, -64.0), FVector2D(191.0, 63.0)));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	ACSRoadSplineActor* Main = CSCityLotsDecoupledTests_Road(World, Network, { FVector(-4000.0, 0.0, 0.0), FVector(20000.0, 0.0, 0.0) });
	if (!TestNotNull(TEXT("road"), Main)) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Base = Network->BaseLotsForTest();
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: plots (%d)"), Before.Num()), Before.Num() >= 24);

	ACSCityStreetActor* City = World->SpawnActor<ACSCityStreetActor>();
	if (!TestNotNull(TEXT("street"), City)) return false;
	City->AttachToActor(Main, FAttachmentTransformRules::KeepRelativeTransform);
	City->ApplyFabric(ECSCityFabric::MidMixed);
	City->Vacancy = 0.0f;
	City->bOnGround = false;
	City->FollowFrom = 60.0f;
	City->FollowTo = 140.0f;
	TestTrue(TEXT("the street belongs to the network"), ACSRoadNetworkActor::NetworkOf(City) == Network);
	City->Rebuild();
	Network->Rebuild();
	TestEqual(TEXT("street: error"), Network->LastError, FString());
	TestEqual(TEXT("street: the base not laid out again"), Network->LotBasesForTest(), 1);
	TArray<CSCity::FPolygon> Ground;
	for (const TArray<FVector2D>& Piece : City->Reservations()) Ground.Add(CSCity::Grow(Piece, -1.0));
	TestTrue(FString::Printf(TEXT("street: its reserved ground (%d pieces)"), Ground.Num()), Ground.Num() > 0);
	auto OnGround = [&Ground](const TArray<CSCity::FLot>& Lots)
	{
		int32 Count = 0;
		for (const CSCity::FLot& Lot : Lots) Count += Ground.ContainsByPredicate([&Lot](const CSCity::FPolygon& Piece) { return CSCity::Overlap(Lot.Corners, Piece); }) ? 1 : 0;
		return Count;
	};
	const int32 Was = OnGround(Base);
	TestTrue(FString::Printf(TEXT("street: base plots on its ground (%d)"), Was), Was > 0);
	TestEqual(TEXT("street: plots on its ground"), OnGround(Network->LotsForTest()), 0);
	Network->RederiveAllLotsForTest();
	TestEqual(TEXT("street: every plot derived again: no tile written"), Network->BuildingTilesRebuilt, 0);

	// The Rebuild button: the base laid out as without the street.
	Network->RebuildAndRelayout();
	TestEqual(TEXT("relaid: error"), Network->LastError, FString());
	TestEqual(TEXT("relaid: the base laid out again"), Network->LotBasesForTest(), 2);
	FString Why;
	bool bSame = CSCityLotsDecoupledTests_Same(Network->BaseLotsForTest(), Base, Why);
	TestTrue(FString::Printf(TEXT("relaid: the base as without the street, bit for bit (%s)"), *Why), bSame);
	TestEqual(TEXT("relaid: plots on its ground"), OnGround(Network->LotsForTest()), 0);

	// Taken away.
	City->Destroy();
	Network->Rebuild();
	TestEqual(TEXT("taken away: error"), Network->LastError, FString());
	bSame = CSCityLotsDecoupledTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("taken away: every plot as before it came (%s)"), *Why), bSame);
	return true;
}

// A medium road over the box along +X at y = 64 m, 10 m up from 20 m west of it to 20 m east of it (CS2's elevated: a bridge), drawn after the
// base (a build): bridges still block plots (the user's ruling of 2026-12-03): the derive reads every valid record of the road map
// (CSCityLots.usf), so the interior plots under it are cut, none in its clearance. Taken away: every plot as before, bit for bit. A tunnel's
// record is read alike; none is built from splines here (none is anywhere in the suite).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsDecoupledBridgesTest, "PCGPlugins.CSRoadNet.City.LotsDecoupledBridges",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsDecoupledBridgesTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsDecoupledTests_Switch Switch;
	if (!CSCityLotsDecoupledTests_Begin(*this, Switch)) return Switch.Var != nullptr;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsDecoupledTests_Network(World, TEXT("SM_CSCityLotsDecoupledBridges"), FBox2D(FVector2D(0.0, 0.0), FVector2D(191.0, 127.0)));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: interior plots (%d)"), Before.Num()), Before.Num() >= 40);
	const double Y = 6400.0;
	ACSRoadSplineActor* Raised = CSCityLotsDecoupledTests_Road(World, Network, { FVector(-6000.0, Y, 0.0), FVector(-2000.0, Y, 0.0), FVector(21200.0, Y, 0.0), FVector(25200.0, Y, 0.0) },
		TEXT("Medium Road"));
	if (!TestNotNull(TEXT("bridge"), Raised)) return false;
	UCSRoadSplineMetadata* Meta = Raised->Spline->RoadMetadata.Get();
	if (!TestTrue(TEXT("the bridge's points"), Meta && Meta->Points.Num() == 4)) return false;
	// 10 m up (CSRoadMapUpdateTests' City.RoadMapDeck: elevated, twice CS2's limit).
	Meta->Points[1].bSegmentElevation = true;
	Meta->Points[1].SegmentElevation = FVector2D(10.0, 10.0);
	Network->Rebuild();
	TestEqual(TEXT("bridge: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Cut = Network->LotsForTest();
	FString Why;
	TestFalse(TEXT("bridge: plots cut"), CSCityLotsDecoupledTests_Same(Cut, Before, Why));
	const TArray<FCSCityLotsDecoupledTests_Centre> Centres = CSCityLotsDecoupledTests_Centres(Network, FBox2D(FVector2D(-10000.0, -5000.0), FVector2D(30000.0, 18000.0)));
	int32 Elevated = 0;
	for (const FCSCityLotsDecoupledTests_Centre& Centre : Centres) Elevated += (Centre.Flags & CSRoad::RoadMapFlag::Elevated) != 0u && Centre.Points.ContainsByPredicate([](const FVector2D& P) { return P.X > 0.0 && P.X < 19200.0; }) ? 1 : 0;
	TestTrue(FString::Printf(TEXT("bridge: elevated records over the box (%d)"), Elevated), Elevated > 0);
	TestEqual(TEXT("bridge: plots nearer a road than its prefab keeps them"), CSCityLotsDecoupledTests_IntoRoads(*this, TEXT("bridge"), Cut, Centres, 3.0), 0);

	// Taken away.
	Raised->Destroy();
	Network->Rebuild();
	TestEqual(TEXT("taken away: error"), Network->LastError, FString());
	const bool bSame = CSCityLotsDecoupledTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("taken away: every plot as before (%s)"), *Why), bSame);
	return true;
}

// A street along +X whose north plots (from 14 m to 24 m north) stand over the fronts of the interior row behind them, facing south (the
// user's answer 13): each of that row's plots pushed back to a Gap past them, its back where it was, its base id kept; every interior plot a
// Gap from every street plot. A building placed by hand over the fronts of the two rows facing each other across the field line at 60 m (6 m
// wide): both rows closed under it the whole of their depth (no front of theirs faces it, the user's ruling of 2026-11-20), not pushed. Taken
// out: every plot as before.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsDecoupledStreetCutTest, "PCGPlugins.CSRoadNet.City.LotsDecoupledStreetCut",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsDecoupledStreetCutTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsDecoupledTests_Switch Switch;
	if (!CSCityLotsDecoupledTests_Begin(*this, Switch)) return Switch.Var != nullptr;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsDecoupledTests_Network(World, TEXT("SM_CSCityLotsDecoupledStreetCut"), FBox2D(FVector2D(0.0, 0.0), FVector2D(191.0, 127.0)));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	// The road's centre line where its north plots' fronts come 14 m north (half its width and the setback north of it).
	const double Half = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5;
	const double RoadY = 1400.0 - Half - CSCityLotsDecoupledTests_Setback;
	if (!TestNotNull(TEXT("road"), CSCityLotsDecoupledTests_Road(World, Network, { FVector(-4000.0, RoadY, 0.0), FVector(23000.0, RoadY, 0.0) }))) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	const TArray<CSCity::FLot> Base = Network->InteriorLotsForTest(true);
	TArray<CSCity::FLot> Street;
	TArray<CSCity::FLot> Interior;
	CSCityLotsDecoupledTests_Split(Network, Street, Interior);
	const double Gap = double(Network->Lots.Gap) * 100.0;
	// The street's north plots: from their fronts to their backs.
	double BandFront = TNumericLimits<double>::Max();
	double BandBack = -TNumericLimits<double>::Max();
	int32 NorthStreet = 0;
	for (const CSCity::FLot& Lot : Street)
	{
		if (Lot.Centre.Y < RoadY) continue;
		NorthStreet++;
		BandFront = FMath::Min(BandFront, FBox2D(Lot.Corners).Min.Y);
		BandBack = FMath::Max(BandBack, FBox2D(Lot.Corners).Max.Y);
	}
	TestTrue(FString::Printf(TEXT("built: street plots north of the road (%d)"), NorthStreet), NorthStreet >= 8);
	TestTrue(FString::Printf(TEXT("built: they run from 14 m to 24 m north (%.2f to %.2f cm)"), BandFront, BandBack), FMath::Abs(BandFront - 1400.0) < 2.0 && FMath::Abs(BandBack - 2400.0) < 2.0);
	// The interior plots facing south whose fronts they stand over (grown by a Gap): each pushed back to a Gap past them.
	int32 Row = 0;
	int32 Pushed = 0;
	for (const CSCity::FLot& Was : Base)
	{
		const FBox2D Box(Was.Corners);
		if (Was.Front.GetSafeNormal().Y > -0.5 || Box.Min.Y <= BandFront - Gap || Box.Min.Y >= BandBack + Gap) continue;
		Row++;
		const CSCity::FLot* Now = Interior.FindByPredicate([&Was](const CSCity::FLot& Lot) { return Lot.Id == Was.Id; });
		const FBox2D Piece = Now ? FBox2D(Now->Corners) : FBox2D(ForceInit);
		const bool bPushed = Now && FMath::Abs(Piece.Min.Y - (BandBack + Gap)) < 2.0 && FMath::Abs(Piece.Max.Y - Box.Max.Y) < 2.0 && FMath::Abs(Piece.Min.X - Box.Min.X) < 2.0
			&& FMath::Abs(Piece.Max.X - Box.Max.X) < 2.0;
		if (bPushed) Pushed++;
		else if (Row - Pushed <= 4) AddInfo(FString::Printf(TEXT("built: plot %llx (%s) stands as %s"), Was.Id, *Box.ToString(), Now ? *Piece.ToString() : TEXT("nothing")));
	}
	TestTrue(FString::Printf(TEXT("built: interior plots facing south the street's plots stand over (%d)"), Row), Row >= 8);
	TestEqual(TEXT("built: of them, pushed back to a Gap past the street's plots, their backs and ids kept"), Pushed, Row);
	TestEqual(TEXT("built: interior plots within a Gap of a street plot"), CSCityLotsDecoupledTests_Near(*this, TEXT("built"), Street, Interior, Gap), 0);

	// A building placed by hand over the fronts of the rows facing each other across the field line at 60 m, over the middle of one of the
	// south row's plots: 6 m wide, from half a metre south of that row's fronts to half a metre north of the other row's.
	const CSCity::FLot* Picked = Base.FindByPredicate([](const CSCity::FLot& Lot)
	{
		const FBox2D Box(Lot.Corners);
		return Lot.Front.GetSafeNormal().Y > 0.5 && Box.Max.Y > 5000.0 && Box.Max.Y < 7000.0 && Lot.Centre.X > 4000.0 && Lot.Centre.X < 15000.0;
	});
	if (!TestNotNull(TEXT("an interior plot facing the field line at 60 m"), Picked)) return false;
	const FBox2D Facing(Picked->Corners);
	const double X = Picked->Centre.X;
	const double Depth = Facing.Max.Y - Facing.Min.Y;
	const int64 Id = Field->AddManualLot(CSCityLotsDecoupledTests_Lot(FVector2D(X, Facing.Max.Y + Gap * 0.5), 600.0, Gap + 100.0));
	Network->Rebuild();
	TestEqual(TEXT("placed: error"), Network->LastError, FString());
	CSCityLotsDecoupledTests_Split(Network, Street, Interior);
	const CSCity::FPolygon Strip = { FVector2D(X - 298.0, Facing.Min.Y + 2.0), FVector2D(X + 298.0, Facing.Min.Y + 2.0), FVector2D(X + 298.0, Facing.Max.Y + Gap + Depth - 2.0),
		FVector2D(X - 298.0, Facing.Max.Y + Gap + Depth - 2.0) };
	int32 InStrip = 0;
	for (const CSCity::FLot& Lot : Interior) InStrip += CSCity::Overlap(Lot.Corners, Strip) ? 1 : 0;
	TestEqual(TEXT("placed: interior plots under it, the whole depth of both rows"), InStrip, 0);
	int32 Was = 0;
	for (const CSCity::FLot& Lot : Base) Was += CSCity::Overlap(Lot.Corners, Strip) ? 1 : 0;
	TestTrue(FString::Printf(TEXT("placed: base plots under it (%d)"), Was), Was >= 2);

	// Taken out.
	TestTrue(TEXT("taken out"), Field->RemoveManualLot(Id));
	Network->Rebuild();
	TestEqual(TEXT("taken out: error"), Network->LastError, FString());
	FString Why;
	const bool bSame = CSCityLotsDecoupledTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("taken out: every plot as before (%s)"), *Why), bSame);
	return true;
}

// Where the base is laid out (the user's answer 1, and the default box of 2026-12-11, a square of Lots.BaseSide about the roads): the level's
// first network with no box and no road lays none out yet; a road drawn across its snapshot's playable area (120 m square, narrower than the
// side), given the square cut to that area, its base over the area (every plot's middle in the area's cells); another network with no box
// lays none out, warned once; given a box, over its cells (its own x and y through its place), the first's plots as they were; a box ticked
// valid with no area: no interior base, its road's street layer.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsDecoupledAreaTest, "PCGPlugins.CSRoadNet.City.LotsDecoupledArea",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsDecoupledAreaTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsDecoupledTests_Switch Switch;
	if (!CSCityLotsDecoupledTests_Begin(*this, Switch)) return Switch.Var != nullptr;
	const FString Snapshot = CSCityLotsDecoupledTests_Snapshot(TEXT("Area"), 60.0);
	if (!TestFalse(TEXT("the snapshot written"), Snapshot.IsEmpty())) return false;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* First = CSCityLotsDecoupledTests_Network(World, TEXT("SM_CSCityLotsDecoupledArea"), FBox2D(ForceInit));
	if (!TestNotNull(TEXT("first network"), First)) return false;
	First->NetworkFile.FilePath = Snapshot;
	First->Rebuild();
	TestEqual(TEXT("first, no box, no road: error"), First->LastError, FString());
	TestFalse(TEXT("first, no box, no road: none given yet"), First->Lots.BaseArea.bIsValid);
	TestEqual(TEXT("first, no box, no road: plots"), First->LotsForTest().Num(), 0);
	if (!TestNotNull(TEXT("first: a road"), CSCityLotsDecoupledTests_Road(World, First, { FVector(-5000.0, 0.0, 0.0), FVector(5000.0, 0.0, 0.0) }))) return false;
	First->Rebuild();
	TestEqual(TEXT("first, no box: error"), First->LastError, FString());
	const FBox2D Given = First->Lots.BaseArea;
	TestTrue(FString::Printf(TEXT("first, no box: given the playable area (the default square cut to it): %s"), *Given.ToString()),
		Given.bIsValid && Given.Min.Equals(FVector2D(-60.0, -60.0), 0.01) && Given.Max.Equals(FVector2D(60.0, 60.0), 0.01));
	const TArray<CSCity::FLot> FirstLots = First->LotsForTest();
	TestTrue(FString::Printf(TEXT("first, no box: plots over the playable area (%d)"), FirstLots.Num()), FirstLots.Num() >= 16);
	const FBox2D Playable = CSCityLotsDecoupledTests_Region(First, FBox2D(FVector2D(-60.0, -60.0), FVector2D(60.0, 60.0)));
	TestEqual(TEXT("first, no box: base plots off the playable area's cells"), CSCityLotsDecoupledTests_Off(*this, TEXT("first, no box"), First->BaseLotsForTest(), Playable), 0);

	// Another network, 1 km east, with no box.
	ACSRoadNetworkActor* Second = CSCityLotsDecoupledTests_Network(World, TEXT("SM_CSCityLotsDecoupledArea2"), FBox2D(ForceInit), FVector(102400.0, 0.0, 0.0));
	if (!TestNotNull(TEXT("second network"), Second)) return false;
	AddExpectedMessagePlain(TEXT("not the level's first road network and no Lots.BaseArea set"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	Second->Rebuild();
	TestEqual(TEXT("second, no box: error"), Second->LastError, FString());
	TestEqual(TEXT("second, no box: plots"), Second->LotsForTest().Num(), 0);
	TestEqual(TEXT("second, no box: base plots"), Second->BaseLotsForTest().Num(), 0);

	// Given a box.
	const FBox2D Area(FVector2D(0.0, 0.0), FVector2D(127.0, 63.0));
	Second->Lots.BaseArea = Area;
	Second->Rebuild();
	TestEqual(TEXT("second, a box: error"), Second->LastError, FString());
	const TArray<CSCity::FLot> SecondBase = Second->BaseLotsForTest();
	TestTrue(FString::Printf(TEXT("second, a box: base plots (%d)"), SecondBase.Num()), SecondBase.Num() >= 8);
	TestEqual(TEXT("second, a box: base plots off its cells"), CSCityLotsDecoupledTests_Off(*this, TEXT("second, a box"), SecondBase, CSCityLotsDecoupledTests_Region(Second, Area)), 0);
	TestEqual(TEXT("second, a box: plots standing"), Second->LotsForTest().Num(), SecondBase.Num());
	FString Why;
	const bool bSame = CSCityLotsDecoupledTests_Same(First->LotsForTest(), FirstLots, Why);
	TestTrue(FString::Printf(TEXT("second, a box: the first's plots as they were (%s)"), *Why), bSame);

	// The first's box ticked valid with no area: no interior base; its road's street layer, as decoupled alone has it.
	First->Lots.BaseArea = FBox2D(FVector2D(10.0, 10.0), FVector2D(10.0, 10.0));
	First->Rebuild();
	TestEqual(TEXT("first, a box of no area: error"), First->LastError, FString());
	TestEqual(TEXT("first, a box of no area: interior plots in the base"), First->InteriorLotsForTest(true).Num(), 0);
	const int32 AlongRoad = First->LotsForTest().Num();
	TestTrue(FString::Printf(TEXT("first, a box of no area: the street layer's plots along its road (%d)"), AlongRoad), AlongRoad > 0);
	return true;
}

// A string of edits, each a build, settled now and then (each settling a reslot), then the Rebuild button: every plot as the edits left it,
// bit for bit (design.md 7: the base is the building maps' alone, a street's slots only its own road's, the derive only what is there now).
// The street along +X dragged north, then south; a road joined to its middle from the south; that road dragged west. Every plot derived again
// after the edits writes no tile.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsDecoupledPathIndependenceTest, "PCGPlugins.CSRoadNet.City.LotsDecoupledPathIndependence",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsDecoupledPathIndependenceTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsDecoupledTests_Switch Switch;
	if (!CSCityLotsDecoupledTests_Begin(*this, Switch)) return Switch.Var != nullptr;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsDecoupledTests_Network(World, TEXT("SM_CSCityLotsDecoupledPathIndependence"), FBox2D(FVector2D(0.0, -64.0), FVector2D(191.0, 63.0)));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const double Length = CSCityLotsDecoupledTests_Length;
	ACSRoadSplineActor* Street = CSCityLotsDecoupledTests_Road(World, Network, { FVector(0.0, 0.0, 0.0), FVector(Length, 0.0, 0.0) });
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	// An edit's build, then (bSettle) its reslot.
	auto Edit = [&](const TCHAR* Case, bool bSettle)
	{
		Network->Rebuild();
		TestEqual(FString::Printf(TEXT("%s: error"), Case), Network->LastError, FString());
		if (!bSettle) return;
		Network->ReslotLotsForTest();
		TestFalse(FString::Printf(TEXT("%s, settled: no reslot to come"), Case), Network->IsReslotPendingForTest());
	};
	CSCityLotsDecoupledTests_Place(Street, { FVector(0.0, 1000.0, 0.0), FVector(Length, 1000.0, 0.0) });
	Edit(TEXT("dragged north"), false);
	CSCityLotsDecoupledTests_Place(Street, { FVector(0.0, -1000.0, 0.0), FVector(Length, -1000.0, 0.0) });
	Edit(TEXT("dragged south"), true);
	ACSRoadSplineActor* Tee = CSCityLotsDecoupledTests_Road(World, Network, { FVector(10000.0, -8000.0, 0.0), FVector(10000.0, -1000.0, 0.0) });
	if (!TestNotNull(TEXT("joined road"), Tee)) return false;
	Edit(TEXT("a road joined to its middle"), true);
	CSCityLotsDecoupledTests_Place(Tee, { FVector(6000.0, -8000.0, 0.0), FVector(6000.0, -1000.0, 0.0) });
	Edit(TEXT("the joined road dragged west"), true);
	TestEqual(TEXT("edited: three reslots"), Network->LotReslotsForTest(), 3);
	TestEqual(TEXT("edited: the base laid out once"), Network->LotBasesForTest(), 1);
	const TArray<CSCity::FLot> Edited = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("edited: plots (%d)"), Edited.Num()), Edited.Num() >= 24);
	Network->RederiveAllLotsForTest();
	TestEqual(TEXT("edited: every plot derived again: no tile written"), Network->BuildingTilesRebuilt, 0);

	// The Rebuild button.
	Network->RebuildAndRelayout();
	TestEqual(TEXT("relaid: error"), Network->LastError, FString());
	TestEqual(TEXT("relaid: the base laid out again"), Network->LotBasesForTest(), 2);
	FString Why;
	const bool bSame = CSCityLotsDecoupledTests_Same(Network->LotsForTest(), Edited, Why);
	TestTrue(FString::Printf(TEXT("relaid: every plot as the edits left it, bit for bit (%s)"), *Why), bSame);
	return true;
}

// The buildings wait for the roads (the user's ruling of 2026-12-03; CSCityLotsGpu.h, P8): decoupled too, where the interior layer is laid
// out with no road, its derive waits for the road map. The street along +X dragged 30 m south, ticked as the editor runs it: as its build
// waits for the GPU the plots' rows and tiles are held, nothing starts in a tick the road map is not written, and in the tick it is the held
// work starts, let go, with the map as it then is (after that a reslot may start once the edit settles: decoupled, always). Landed: nothing
// held, no plot in the road's clearance. Dragged back and settled: every plot as at first, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsDecoupledWaitsForRoadsTest, "PCGPlugins.CSRoadNet.City.LotsDecoupledWaitsForRoads",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsDecoupledWaitsForRoadsTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsDecoupledTests_Switch Switch;
	if (!CSCityLotsDecoupledTests_Begin(*this, Switch)) return Switch.Var != nullptr;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsDecoupledTests_Network(World, TEXT("SM_CSCityLotsDecoupledWaitsForRoads"), FBox2D(FVector2D(0.0, -64.0), FVector2D(191.0, 63.0)));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const FVector From(0.0, 0.0, 0.0);
	const FVector To(CSCityLotsDecoupledTests_Length, 0.0, 0.0);
	const FVector Down(0.0, -CSCityLotsDecoupledTests_Moved, 0.0);
	ACSRoadSplineActor* Street = CSCityLotsDecoupledTests_Road(World, Network, { From, To });
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Network->Rebuild();
	CSCityLotsDecoupledTests_Settle(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Built = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: plots (%d)"), Built.Num()), Built.Num() >= 24);

	// Dragged 30 m south as the editor asks for it, ticked until it has landed.
	CSCityLotsDecoupledTests_Place(Street, { From + Down, To + Down });
	Network->RequestRebuild();
	uint64 Serial = CSCityLotsDecoupledTests_Serial(Network);
	bool bWaited = false;
	int32 Written = INDEX_NONE;
	int32 Frame = 0;
	for (; Frame < 3000 && CSCityLotsDecoupledTests_Busy(Network); Frame++)
	{
		const FIntPoint Before = Network->LotsStartsForTest();
		CSCityLotsDecoupledTests_TickOnce(Network);
		const FIntPoint After = Network->LotsStartsForTest();
		const uint64 SerialNow = CSCityLotsDecoupledTests_Serial(Network);
		if (!bWaited && Network->IsBuilding())
		{
			bWaited = true;
			const FIntVector Held = Network->LotsHeldForTest();
			TestEqual(TEXT("dragged: as its build waits for the GPU, the plots wait for the road map"), Held.X, 1);
			TestTrue(FString::Printf(TEXT("dragged: rows (%d) and tiles (%d) held"), Held.Y, Held.Z), Held.Y > 0 && Held.Z > 0);
		}
		// Once the map is written a reslot may start, the edit settled.
		if (Written != INDEX_NONE) continue;
		if (SerialNow == Serial)
		{
			if (After.X != Before.X) AddError(FString::Printf(TEXT("dragged: started in tick %d, the road map not written"), Frame));
			continue;
		}
		Serial = SerialNow;
		Written = Frame;
		TestEqual(TEXT("dragged: started in the tick the road map was written"), After.X, Before.X + 1);
		TestEqual(TEXT("dragged: let go in that tick"), After.Y, Before.Y + 1);
		TestEqual(TEXT("dragged: with the road map as it then is"), Network->LotsStartSerialForTest(), SerialNow);
	}
	TestTrue(TEXT("dragged: its build waited for the GPU"), bWaited);
	TestTrue(TEXT("dragged: the road map written"), Written != INDEX_NONE);
	TestFalse(TEXT("dragged: landed"), CSCityLotsDecoupledTests_Busy(Network));
	TestEqual(TEXT("dragged: error"), Network->LastError, FString());
	TestTrue(TEXT("dragged: nothing held"), Network->LotsHeldForTest() == FIntVector::ZeroValue);
	const double Keep = CSCityLotsDecoupledTests_Keep(Network, TEXT("Small Road"));
	TestEqual(TEXT("dragged: plots in the street's clearance"), CSCityLotsDecoupledTests_Into(*this, TEXT("dragged"), Network->LotsForTest(), FVector2D(From + Down), FVector2D(To + Down), Keep), 0);
	AddInfo(FString::Printf(TEXT("dragged: the road map written in tick %d, landed after %d (%d reslots)"), Written, Frame, Network->LotReslotsForTest()));

	// Dragged back and settled.
	CSCityLotsDecoupledTests_Place(Street, { From, To });
	Network->Rebuild();
	CSCityLotsDecoupledTests_Settle(Network);
	Network->ReslotLotsForTest();
	TestEqual(TEXT("back: error"), Network->LastError, FString());
	FString Why;
	const bool bSame = CSCityLotsDecoupledTests_Same(Network->LotsForTest(), Built, Why);
	TestTrue(FString::Printf(TEXT("back: every plot as at first (%s)"), *Why), bSame);
	return true;
}

// CityEditGpu wave 12 D2b (CSCityLotsGpu.h, Decoupled; the user's ruling of 2026-12-08: the plots near a road all attach to it): a two-lane
// highway (a prefab without zone blocks: coupled, no plots along it) along +X at y = 0, 160 m long, over a box of two rows of cells. Street plots
// face it from both sides, their fronts at its kerb and setback; every interior plot a Gap from every street plot; none in its clearance. (A
// garage's driveway still has none: City.GarageNetwork.)
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsDecoupledEveryRoadTest, "PCGPlugins.CSRoadNet.City.LotsDecoupledEveryRoad",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsDecoupledEveryRoadTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsDecoupledTests_Switch Switch;
	if (!CSCityLotsDecoupledTests_Begin(*this, Switch)) return Switch.Var != nullptr;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsDecoupledTests_Network(World, TEXT("SM_CSCityLotsDecoupledEveryRoad"), FBox2D(FVector2D(0.0, -64.0), FVector2D(191.0, 63.0)));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const FString Prefab = TEXT("Highway Twoway - 2 lanes");
	const FVector From(0.0, 0.0, 0.0);
	const FVector To(CSCityLotsDecoupledTests_Length, 0.0, 0.0);
	if (!TestNotNull(TEXT("highway"), CSCityLotsDecoupledTests_Road(World, Network, { From, To }, *Prefab))) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Lots = Network->LotsForTest();
	const double Front = ACSRoadNetworkActor::RoadWidth(Network, Prefab) * 0.5 + CSCityLotsDecoupledTests_Setback;
	const int32 FromNorth = CSCityLotsDecoupledTests_Facing(Lots, 0.0, Front, 1.0).Num();
	const int32 FromSouth = CSCityLotsDecoupledTests_Facing(Lots, 0.0, Front, -1.0).Num();
	TestTrue(FString::Printf(TEXT("built: plots facing it from the north (%d)"), FromNorth), FromNorth >= 6);
	TestTrue(FString::Printf(TEXT("built: plots facing it from the south (%d)"), FromSouth), FromSouth >= 6);
	TArray<CSCity::FLot> Street;
	TArray<CSCity::FLot> Interior;
	CSCityLotsDecoupledTests_Split(Network, Street, Interior);
	const double Gap = double(Network->Lots.Gap) * 100.0;
	TestEqual(TEXT("built: interior plots within a Gap of a street plot"), CSCityLotsDecoupledTests_Near(*this, TEXT("built"), Street, Interior, Gap), 0);
	TestEqual(TEXT("built: plots in its clearance"),
		CSCityLotsDecoupledTests_Into(*this, TEXT("built"), Lots, FVector2D(From), FVector2D(To), CSCityLotsDecoupledTests_Keep(Network, Prefab)), 0);
	return true;
}

// CityEditGpu wave 12 D2b (CSCityLotsGpu.h, Decoupled; the user's ruling of 2026-12-08: the plots near a road all attach to it, their height
// checked): a street along +X at y = 0, 160 m long, over a box of two rows of cells, no terrain (the ground: the network's plane, at 0). Raised
// 4 m where it is (no bridge: under 8 m only its sides are raised, which the road map does not flag), the edit not settled and then settled: no
// plot faces it, the base shows where its north plots stood (interior plots with their base ids), none in its clearance. 2.5 m up and settled:
// plots face it from both sides again, every interior plot a Gap from every street plot. Back down and settled: every plot as at first, bit for
// bit; the base never laid out again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsDecoupledHeightTest, "PCGPlugins.CSRoadNet.City.LotsDecoupledHeight",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsDecoupledHeightTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsDecoupledTests_Switch Switch;
	if (!CSCityLotsDecoupledTests_Begin(*this, Switch)) return Switch.Var != nullptr;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsDecoupledTests_Network(World, TEXT("SM_CSCityLotsDecoupledHeight"), FBox2D(FVector2D(0.0, -64.0), FVector2D(191.0, 63.0)));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const FVector From(0.0, 0.0, 0.0);
	const FVector To(CSCityLotsDecoupledTests_Length, 0.0, 0.0);
	ACSRoadSplineActor* Street = CSCityLotsDecoupledTests_Road(World, Network, { From, To });
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TArray<CSCity::FLot> StreetBefore;
	TArray<CSCity::FLot> InteriorBefore;
	CSCityLotsDecoupledTests_Split(Network, StreetBefore, InteriorBefore);
	const TArray<CSCity::FLot> North = StreetBefore.FilterByPredicate([](const CSCity::FLot& Lot) { return Lot.Centre.Y > 0.0; });
	TestTrue(FString::Printf(TEXT("built: street plots north of the street (%d)"), North.Num()), North.Num() >= 6);
	const TSet<uint64> InteriorBase = CSCityLotsDecoupledTests_Ids(Network->InteriorLotsForTest(true));
	const int32 Bases = Network->LotBasesForTest();
	const double Gap = double(Network->Lots.Gap) * 100.0;
	const double Half = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5;
	const double Front = Half + CSCityLotsDecoupledTests_Setback;
	const double Keep = Half + CSCityLotsDecoupledTests_Setback * 0.5;
	// The plots facing it from the north and from the south; every interior plot a Gap from every street plot, none in its clearance.
	auto Check = [&](const TCHAR* Case, int32& OutNorth, int32& OutSouth)
	{
		const TArray<CSCity::FLot> Lots = Network->LotsForTest();
		OutNorth = CSCityLotsDecoupledTests_Facing(Lots, 0.0, Front, 1.0).Num();
		OutSouth = CSCityLotsDecoupledTests_Facing(Lots, 0.0, Front, -1.0).Num();
		TArray<CSCity::FLot> StreetLots;
		TArray<CSCity::FLot> InteriorLots;
		CSCityLotsDecoupledTests_Split(Network, StreetLots, InteriorLots);
		TestEqual(FString::Printf(TEXT("%s: interior plots within a Gap of a street plot"), Case), CSCityLotsDecoupledTests_Near(*this, Case, StreetLots, InteriorLots, Gap), 0);
		TestEqual(FString::Printf(TEXT("%s: plots in the street's clearance"), Case), CSCityLotsDecoupledTests_Into(*this, Case, Lots, FVector2D(From), FVector2D(To), Keep), 0);
	};
	// The interior plots with their base ids where the street's north plots stood.
	auto Shown = [&]()
	{
		int32 Count = 0;
		for (const CSCity::FLot& Lot : Network->InteriorLotsForTest(false))
		{
			if (!InteriorBase.Contains(Lot.Id)) continue;
			Count += North.ContainsByPredicate([&Lot](const CSCity::FLot& Was) { return CSCity::Overlap(Lot.Corners, Was.Corners); }) ? 1 : 0;
		}
		return Count;
	};
	int32 FromNorth = 0;
	int32 FromSouth = 0;
	Check(TEXT("built"), FromNorth, FromSouth);
	TestTrue(FString::Printf(TEXT("built: plots facing it from the north (%d) and from the south (%d)"), FromNorth, FromSouth), FromNorth >= 6 && FromSouth >= 6);

	// 4 m up, the edit not settled, then settled.
	const FVector Up(0.0, 0.0, 400.0);
	CSCityLotsDecoupledTests_Place(Street, { From + Up, To + Up });
	Network->Rebuild();
	TestEqual(TEXT("4 m up: error"), Network->LastError, FString());
	TestTrue(TEXT("4 m up: a reslot to come"), Network->IsReslotPendingForTest());
	Check(TEXT("4 m up"), FromNorth, FromSouth);
	TestEqual(TEXT("4 m up: plots facing it"), FromNorth + FromSouth, 0);
	int32 Count = Shown();
	TestTrue(FString::Printf(TEXT("4 m up: interior plots with their base ids where its north plots stood (%d)"), Count), Count >= 4);
	Network->ReslotLotsForTest();
	TestEqual(TEXT("4 m up, settled: error"), Network->LastError, FString());
	TestEqual(TEXT("4 m up, settled: one reslot"), Network->LotReslotsForTest(), 1);
	Check(TEXT("4 m up, settled"), FromNorth, FromSouth);
	TestEqual(TEXT("4 m up, settled: plots facing it"), FromNorth + FromSouth, 0);
	Count = Shown();
	TestTrue(FString::Printf(TEXT("4 m up, settled: interior plots with their base ids where its north plots stood (%d)"), Count), Count >= 4);

	// 2.5 m up and settled: plots face it again.
	const FVector Lower(0.0, 0.0, 250.0);
	CSCityLotsDecoupledTests_Place(Street, { From + Lower, To + Lower });
	Network->Rebuild();
	Network->ReslotLotsForTest();
	TestEqual(TEXT("2.5 m up: error"), Network->LastError, FString());
	TestEqual(TEXT("2.5 m up: two reslots"), Network->LotReslotsForTest(), 2);
	Check(TEXT("2.5 m up"), FromNorth, FromSouth);
	TestTrue(FString::Printf(TEXT("2.5 m up: plots facing it from the north (%d) and from the south (%d)"), FromNorth, FromSouth), FromNorth >= 6 && FromSouth >= 6);

	// Back down and settled: every plot as at first.
	CSCityLotsDecoupledTests_Place(Street, { From, To });
	Network->Rebuild();
	Network->ReslotLotsForTest();
	TestEqual(TEXT("back: error"), Network->LastError, FString());
	TestEqual(TEXT("back: three reslots"), Network->LotReslotsForTest(), 3);
	FString Why;
	const bool bSame = CSCityLotsDecoupledTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("back: every plot as at first (%s)"), *Why), bSame);
	TestEqual(TEXT("back: the base not laid out again"), Network->LotBasesForTest(), Bases);
	return true;
}

#endif
