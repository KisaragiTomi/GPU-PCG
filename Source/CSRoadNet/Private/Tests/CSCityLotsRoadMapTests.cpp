// CityEditGpu P8 (CSCityLotsGpu.h): a build that may change the roads starts the batch buildings' derive and building dirty tile scan once its
// road map is written, what came meanwhile merged into them (step 1: what the CPU does per edit), and the plots take their roads from that map,
// a new base's layout waiting for it too (step 2: Obstacles). A street of plots on both sides along +X at y = 0, 160 m long (as
// CSCityLotsGpuTests.cpp's), its base laid out alone, and roads drawn after it (no plots of their own) across its plots. Step 3: the air blocks
// take their roads from the map too, a road's spline from its record (City.AirBlocksRoadMapGroup).
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Containers/Ticker.h"
#include "CSCityAirLots.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityFieldActor.h"
#include "CSCityLayout.h"
#include "CSCityLotsCoupledPin.h"
#include "CSCityLotsGpu.h"
#include "CSCityLotsUnpaintedPin.h"
#include "CSMeshWrite.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
constexpr double CSCityLotsRoadMapTests_Length = 16000.0;

// The engine's cube with Nanite on (as CSCityLotsGpuTests'), so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityLotsRoadMapTests_Cube(const TCHAR* Name)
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

// A network of batch buildings in tiles, as CSCityLotsGpuTests' (plots at least 4 m wide and deep, none left empty, 3 m back from their roads;
// the street's alone, no interior layer; the base as laid out, no reslot), with no ground.
ACSRoadNetworkActor* CSCityLotsRoadMapTests_Network(UWorld* World, UStaticMesh* House)
{
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!Network) return nullptr;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 350.0f; // the default base box (a square about the roads) only as wide as these roads need
	Network->bBuildGround = false;
	Network->Lots.MinWidth = 4.0f;
	Network->Lots.Vacancy = 0.0f;
	Network->Lots.bInterior = false;
	Network->Lots.bReslot = false;
	Network->Lots.Setback = 3.0f;
	if (House) Network->BuildingMeshes = { House };
	return Network;
}

// A straight small road under the network (its space is the world's) from A to B; its actor named Name if one is given (null if the level has
// an actor of that name).
ACSRoadSplineActor* CSCityLotsRoadMapTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B, FName Name = NAME_None)
{
	FActorSpawnParameters Params;
	Params.Name = Name;
	Params.NameMode = FActorSpawnParameters::ESpawnActorNameMode::Required_ErrorAndReturnNull;
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>(Params);
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = TEXT("Small Road");
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::Local);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	return Road;
}

void CSCityLotsRoadMapTests_Move(ACSRoadSplineActor* Road, const FVector& A, const FVector& B)
{
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::Local);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
}

// Every field of two plots bit for bit; what differs first, for the message.
bool CSCityLotsRoadMapTests_SameLot(const CSCity::FLot& A, const CSCity::FLot& B, FString& OutWhy)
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
bool CSCityLotsRoadMapTests_Same(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, FString& OutWhy)
{
	OutWhy.Reset();
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++) if (!CSCityLotsRoadMapTests_SameLot(A[I], B[I], OutWhy)) return false;
	return true;
}

// The network's road map's serial (0: none yet).
uint64 CSCityLotsRoadMapTests_Serial(const ACSRoadNetworkActor* Network)
{
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	return Map ? Map->GetSerial() : 0;
}

// Whether a build, an update asked for, the plots (those held for the road map too) or the writes are still on their way.
bool CSCityLotsRoadMapTests_Busy(const ACSRoadNetworkActor* Network)
{
	return Network->IsBuilding() || Network->IsUpdatePending() || Network->IsGroundScanPendingForTest() || Network->IsLotsPendingForTest() || CSMeshWrite::MeshWritesInFlight() > 0;
}

// A tick as the editor runs it, then the render thread and the GPU given a moment.
void CSCityLotsRoadMapTests_TickOnce(ACSRoadNetworkActor* Network)
{
	Network->Tick(0.0f);
	FTSTicker::GetCoreTicker().Tick(0.0f);
	FlushRenderingCommands();
	FPlatformProcess::Sleep(0.002f);
}

// Ticks until nothing is on its way.
void CSCityLotsRoadMapTests_Settle(ACSRoadNetworkActor* Network)
{
	for (int32 Frame = 0; Frame < 3000 && CSCityLotsRoadMapTests_Busy(Network); Frame++) CSCityLotsRoadMapTests_TickOnce(Network);
}

// How far a plot may lie from where another build of the same straight roads puts it (cm, CSCityLotsRoadMapTests_Moved): a whole build's
// against the tiles' builds' (City.LotsWaitForRoadMap; a whole build writes the road map again from its own geometry). The same but for
// rounding: well under a millimetre.
constexpr double CSCityLotsRoadMapTests_Straight = 0.25;

// How far a point lies from a polygon's outline.
double CSCityLotsRoadMapTests_ToOutline(const FVector2D& Point, const CSCity::FPolygon& To)
{
	double Nearest = TNumericLimits<double>::Max();
	for (int32 I = 0; I < To.Num(); I++) Nearest = FMath::Min(Nearest, FVector2D::Distance(Point, FMath::ClosestPointOnSegment2D(Point, To[I], To[(I + 1) % To.Num()])));
	return Nearest;
}

// How far plot B lies from plot A (cm): the most any corner (in order where they have as many, else each to the other's outline) or the middle
// moved, or a size, a height, the room in front or the ground's plane changed by.
double CSCityLotsRoadMapTests_Moved(const CSCity::FLot& A, const CSCity::FLot& B)
{
	double Most = FVector2D::Distance(A.Centre, B.Centre);
	const bool bInOrder = A.Corners.Num() == B.Corners.Num();
	for (int32 I = 0; I < A.Corners.Num(); I++) Most = FMath::Max(Most, bInOrder ? FVector2D::Distance(A.Corners[I], B.Corners[I]) : CSCityLotsRoadMapTests_ToOutline(A.Corners[I], B.Corners));
	if (!bInOrder) for (const FVector2D& Corner : B.Corners) Most = FMath::Max(Most, CSCityLotsRoadMapTests_ToOutline(Corner, A.Corners));
	for (const double Change : { A.Width - B.Width, A.Depth - B.Depth, A.Base - B.Base, A.Height - B.Height, A.FrontHeightStart - B.FrontHeightStart, A.FrontHeightEnd - B.FrontHeightEnd,
		A.FrontRoom - B.FrontRoom, A.Drop - B.Drop, A.DropX - B.DropX, A.DropY - B.DropY }) Most = FMath::Max(Most, FMath::Abs(Change));
	return Most;
}

// Two sets of plots (by id) alike: each plot of either in the other, facing the same way, within Tolerance of it (cm, CSCityLotsRoadMapTests_Moved);
// the most any moved in OutMost, what differs first in OutWhy.
bool CSCityLotsRoadMapTests_Near(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, double Tolerance, double& OutMost, FString& OutWhy)
{
	OutMost = 0.0;
	OutWhy.Reset();
	auto Tell = [&OutWhy](const FString& What) { if (OutWhy.IsEmpty()) OutWhy = What; };
	TMap<uint64, const CSCity::FLot*> Others;
	for (const CSCity::FLot& Lot : B) Others.Add(Lot.Id, &Lot);
	for (const CSCity::FLot& Lot : A)
	{
		const CSCity::FLot* Other = nullptr;
		if (!Others.RemoveAndCopyValue(Lot.Id, Other))
		{
			Tell(FString::Printf(TEXT("plot %llx at (%.1f, %.1f), %.1f by %.1f cm, in the first only"), Lot.Id, Lot.Centre.X, Lot.Centre.Y, Lot.Width, Lot.Depth));
			continue;
		}
		const double Moved = CSCityLotsRoadMapTests_Moved(Lot, *Other);
		OutMost = FMath::Max(OutMost, Moved);
		if (!Lot.Front.Equals(Other->Front, 1e-3)) Tell(FString::Printf(TEXT("plot %llx at (%.1f, %.1f) faces (%.4f, %.4f), against (%.4f, %.4f)"), Lot.Id, Lot.Centre.X, Lot.Centre.Y, Lot.Front.X, Lot.Front.Y, Other->Front.X, Other->Front.Y));
		else if (Moved > Tolerance) Tell(FString::Printf(TEXT("plot %llx at (%.1f, %.1f), %.1f by %.1f cm, lies %.3f cm from where the second has it (%.1f by %.1f)"), Lot.Id, Lot.Centre.X, Lot.Centre.Y, Lot.Width, Lot.Depth, Moved, Other->Width, Other->Depth));
	}
	for (const TPair<uint64, const CSCity::FLot*>& Left : Others) Tell(FString::Printf(TEXT("plot %llx at (%.1f, %.1f), %.1f by %.1f cm, in the second only"), Left.Key, Left.Value->Centre.X, Left.Value->Centre.Y, Left.Value->Width, Left.Value->Depth));
	return OutWhy.IsEmpty();
}

// Near as a test, what differs first told; how far the plots lie apart at most logged (the tolerance's margin, for whoever tunes it).
bool CSCityLotsRoadMapTests_TestNear(FAutomationTestBase& Test, const FString& What, const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, double Tolerance)
{
	double Most = 0.0;
	FString Why;
	const bool bNear = CSCityLotsRoadMapTests_Near(A, B, Tolerance, Most, Why);
	Test.AddInfo(FString::Printf(TEXT("%s: %d plots against %d, %.4f cm apart at most"), *What, A.Num(), B.Num(), Most));
	return Test.TestTrue(FString::Printf(TEXT("%s (%s)"), *What, *Why), bNear);
}

// How near a plot comes to segment AB (0 where they meet).
double CSCityLotsRoadMapTests_Gap(const CSCity::FPolygon& Plot, const FVector2D& A, const FVector2D& B)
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

// How far every plot keeps from a road's centre line (cm): half its default width and half its plot setback, the network's or a custom road's
// own ("Alley 2m" keeps 0.5 m, Data/CustomRoads.json, as PCGPlugins.CSRoadNet.Assets.CustomRoads pins it).
double CSCityLotsRoadMapTests_Keep(const ACSRoadNetworkActor* Network, const FString& Prefab)
{
	const double Setback = Prefab == TEXT("Alley 2m") ? 50.0 : double(Network->Lots.Setback) * 100.0;
	return ACSRoadNetworkActor::RoadWidth(Network, Prefab) * 0.5 + Setback * 0.5;
}

// A road of Prefab under the network (its space is the world's) through Points, each point Linear or, bCurved, Curve (the spline's own
// tangents).
ACSRoadSplineActor* CSCityLotsRoadMapTests_Path(UWorld* World, ACSRoadNetworkActor* Network, const TArray<FVector>& Points, const TCHAR* Prefab, bool bCurved = false)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = Prefab;
	Road->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::Local);
	for (int32 I = 0; I < Points.Num(); I++) Road->Spline->SetSplinePointType(I, bCurved ? ESplinePointType::Curve : ESplinePointType::Linear, I + 1 == Points.Num());
	return Road;
}

// The road map's prefab id of the record in Slot (its first row's w, CSRoadMapCommon.ush).
uint32 CSCityLotsRoadMapTests_PrefabOf(const CSRoad::FRoadMapMirror& Mirror, uint32 Slot)
{
	const float W = Mirror.Roads[int32(Slot * CSRoad::RoadMapRoadStride)].W;
	uint32 Id = 0;
	FMemory::Memcpy(&Id, &W, sizeof(Id));
	return Id;
}

// A road the network's map holds, as plots keep from it: its centre curve (curve 0, world cm) at 64 even steps of its parameter, its prefab,
// its flags (CSRoad::RoadMapFlag) and how far plots keep from it (CSCityLotsRoadMapTests_Keep).
struct FCSCityLotsRoadMapTests_Centre
{
	TArray<FVector2D> Points;
	FString Prefab;
	uint32 Flags = 0;
	double Keep = 0.0;
};

// The roads the network's map holds whose boxes meet Box (world cm), its mirror caught up (waits for the GPU); none without a map.
TArray<FCSCityLotsRoadMapTests_Centre> CSCityLotsRoadMapTests_Centres(const ACSRoadNetworkActor* Network, const FBox2D& Box)
{
	TArray<FCSCityLotsRoadMapTests_Centre> Out;
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	if (!Map || !Map->CatchUpMirror()) return Out;
	const CSRoad::FRoadMapMirror& Mirror = Map->GetMirror();
	TArray<uint32> Slots;
	Mirror.RoadsIn(Box, Slots);
	for (const uint32 Slot : Slots)
	{
		FCSCityLotsRoadMapTests_Centre& Centre = Out.AddDefaulted_GetRef();
		Centre.Prefab = Map->PrefabName(CSCityLotsRoadMapTests_PrefabOf(Mirror, Slot));
		Centre.Flags = Mirror.RoadFlags(Slot);
		Centre.Keep = CSCityLotsRoadMapTests_Keep(Network, Centre.Prefab);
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

// How many plots come nearer a road than it keeps them, less Spare (cm); the first few told.
int32 CSCityLotsRoadMapTests_Into(FAutomationTestBase& Test, const FString& What, const TArray<CSCity::FLot>& Lots, const TArray<FCSCityLotsRoadMapTests_Centre>& Roads, double Spare)
{
	int32 Into = 0;
	for (const CSCity::FLot& Lot : Lots)
	{
		for (const FCSCityLotsRoadMapTests_Centre& Road : Roads)
		{
			double Gap = TNumericLimits<double>::Max();
			for (int32 I = 0; I + 1 < Road.Points.Num(); I++) Gap = FMath::Min(Gap, CSCityLotsRoadMapTests_Gap(Lot.Corners, Road.Points[I], Road.Points[I + 1]));
			if (Gap >= Road.Keep - Spare) continue;
			if (Into++ < 4) Test.AddInfo(FString::Printf(TEXT("%s: plot %llx at (%.0f, %.0f), %.0f by %.0f cm, %.1f cm from a %s's centre line (it keeps %.1f)"), *What, Lot.Id, Lot.Centre.X, Lot.Centre.Y, Lot.Width, Lot.Depth, Gap, *Road.Prefab, Road.Keep));
			break;
		}
	}
	return Into;
}

// The plot of the street's side (+1 north, -1 south) whose middle is nearest X.
const CSCity::FLot* CSCityLotsRoadMapTests_Slot(const TArray<CSCity::FLot>& Lots, double Side, double X)
{
	const CSCity::FLot* Best = nullptr;
	for (const CSCity::FLot& Lot : Lots)
	{
		if (Lot.Centre.Y * Side <= 0.0 || FMath::Abs(Lot.Centre.Y) > 5000.0) continue;
		if (!Best || FMath::Abs(Lot.Centre.X - X) < FMath::Abs(Best->Centre.X - X)) Best = &Lot;
	}
	return Best;
}

// The plots facing a road along +Y at x = X: their fronts across it, Front cm from its centre line, towards it.
TArray<CSCity::FLot> CSCityLotsRoadMapTests_Facing(const TArray<CSCity::FLot>& Lots, double X, double Front)
{
	return Lots.FilterByPredicate([X, Front](const CSCity::FLot& Lot)
	{
		const FVector2D Facing = Lot.Front.GetSafeNormal();
		const FVector2D Middle = Lot.Centre + Facing * (Lot.Depth * 0.5);
		return FMath::Abs(Facing.Y) < 1e-3 && FMath::Abs(FMath::Abs(Middle.X - X) - Front) < 2.0 && (Middle.X - X) * Facing.X < 0.0;
	});
}

// A plot by its id (null: none of it).
const CSCity::FLot* CSCityLotsRoadMapTests_Find(const TArray<CSCity::FLot>& Lots, uint64 Id)
{
	for (const CSCity::FLot& Lot : Lots) if (Lot.Id == Id) return &Lot;
	return nullptr;
}
}

// The plots wait for their road map:
//  - a road moved across the north plots, ticked as the editor runs it (in tiles): as its build waits for the GPU the plots' rows and tiles are
//    held and nothing starts; nothing starts in a tick the road map is not written; in the tick it is, the held work starts, let go, with the
//    map as it then is; once in all; the plots it crosses cut, none within its clearance (as City.LotsRoadMapBaseBack counts them);
//  - moved again, and Rebuild() while that build waits for the GPU (it drops it): the held work goes with the new build's, one derive and scan
//    after its map, landed when Rebuild() returns; other plots cut, none within its clearance;
//  - a style stroke (no road changed): its build comes to its batch stage within the tick it runs, and the plots' work starts there;
//  - whole builds: the plots as the tiles' builds left them (within Straight); a road moved is held until the build's geometry is back and the
//    map replaced, the plots cut as above; a style stroke is not held: its work starts as the build lays the buildings out;
//  - every spline taken away while a move waits for the GPU, then Rebuild(): the splines make no road, the map is emptied, and the work the
//    dropped build held starts after that, with no road in the plots' way (every plot the base's).
// The road moved back far off: every plot the base's again, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsWaitForRoadMapTest, "PCGPlugins.CSRoadNet.City.LotsWaitForRoadMap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsWaitForRoadMapTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsRoadMapTests_Network(World, CSCityLotsRoadMapTests_Cube(TEXT("SM_CSCityLotsWaitForRoadMap")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	ACSRoadSplineActor* Street = CSCityLotsRoadMapTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsRoadMapTests_Length, 0.0, 0.0));
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Network->Rebuild();
	TestEqual(TEXT("base: error"), Network->LastError, FString());
	// The road moved about, drawn after the base far off (no plots of its own, none near it); a slant across the north plots short of the street
	// (City.LotsGpuBaseBack's) and a north-south road across them. CityEditGpu P8 step 2: the latter at x = 49.75 m, its clearance's edges 25 cm
	// off the north plots' columns' edges (at 50 m its east edge met one: a column a clearance's edge touches is cut, and rounding could tell it
	// otherwise).
	const FVector FarA(-20000.0, 20000.0, 0.0);
	const FVector FarB(-20000.0, 26000.0, 0.0);
	const FVector OneA(4000.0, 1300.0, 0.0);
	const FVector OneB(12000.0, 3000.0, 0.0);
	const FVector TwoA(4975.0, 1300.0, 0.0);
	const FVector TwoB(4975.0, 6000.0, 0.0);
	ACSRoadSplineActor* Across = CSCityLotsRoadMapTests_Road(World, Network, FarA, FarB);
	if (!TestNotNull(TEXT("road across"), Across)) return false;
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Built = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: the street's plots (%d)"), Built.Num()), Built.Num() >= 16);
	TestTrue(TEXT("built: the prefabs' clearances"), Network->LotsClearanceForTest().Num() > 0);
	const double Keep = CSCityLotsRoadMapTests_Keep(Network, TEXT("Small Road"));
	FString Why;
	bool bSame = false;

	// The road back far off: every plot the base's again (Base: the base's plots, nothing else in their way).
	auto Back = [&](const FString& Case, const TArray<CSCity::FLot>& Base)
	{
		CSCityLotsRoadMapTests_Move(Across, FarA, FarB);
		Network->Rebuild();
		CSCityLotsRoadMapTests_Settle(Network);
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		bSame = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), Base, Why);
		TestTrue(FString::Printf(TEXT("%s: every plot the base's again (%s)"), *Case, *Why), bSame);
	};
	// A move asked for as the editor asks for it, ticked until its build starts (which then waits for the GPU).
	auto StartMove = [&](const FVector& A, const FVector& B)
	{
		CSCityLotsRoadMapTests_Move(Across, A, B);
		Network->RequestRebuild();
		for (int32 Frame = 0; Frame < 100 && !Network->IsBuilding(); Frame++) CSCityLotsRoadMapTests_TickOnce(Network);
	};
	// An edit asked for, ticked as the editor runs it until it has landed: as its build waits for the GPU the plots wait for the road map, their
	// rows and tiles held; nothing starts in a tick the map is not written; in the tick it is (once), the held work starts, let go, with the map
	// as it then is; one start in all, nothing held after.
	auto Follow = [&](const FString& Case)
	{
		const FIntPoint Was = Network->LotsStartsForTest();
		uint64 Serial = CSCityLotsRoadMapTests_Serial(Network);
		bool bWaited = false;
		int32 Written = INDEX_NONE;
		int32 Frame = 0;
		for (; Frame < 3000 && CSCityLotsRoadMapTests_Busy(Network); Frame++)
		{
			const FIntPoint Before = Network->LotsStartsForTest();
			CSCityLotsRoadMapTests_TickOnce(Network);
			const FIntPoint After = Network->LotsStartsForTest();
			const uint64 SerialNow = CSCityLotsRoadMapTests_Serial(Network);
			if (!bWaited && Network->IsBuilding())
			{
				bWaited = true;
				const FIntVector Held = Network->LotsHeldForTest();
				TestEqual(Case + TEXT(": as its build waits for the GPU, the plots wait for the road map"), Held.X, 1);
				TestTrue(FString::Printf(TEXT("%s: rows (%d) and tiles (%d) held"), *Case, Held.Y, Held.Z), Held.Y > 0 && Held.Z > 0);
			}
			if (SerialNow == Serial)
			{
				if (After.X != Before.X) AddError(FString::Printf(TEXT("%s: started in tick %d, the road map not written"), *Case, Frame));
				continue;
			}
			Serial = SerialNow;
			if (Written != INDEX_NONE) AddError(FString::Printf(TEXT("%s: the road map written again in tick %d (first in tick %d)"), *Case, Frame, Written));
			Written = Frame;
			TestEqual(Case + TEXT(": started in the tick the road map was written"), After.X, Before.X + 1);
			TestEqual(Case + TEXT(": let go in that tick"), After.Y, Before.Y + 1);
			TestEqual(Case + TEXT(": with the road map as it then is"), Network->LotsStartSerialForTest(), SerialNow);
		}
		TestTrue(Case + TEXT(": its build waited for the GPU"), bWaited);
		TestTrue(Case + TEXT(": the road map written"), Written != INDEX_NONE);
		TestFalse(Case + TEXT(": landed"), CSCityLotsRoadMapTests_Busy(Network));
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		const FIntPoint Now = Network->LotsStartsForTest();
		TestEqual(Case + TEXT(": one derive and scan started"), Now.X, Was.X + 1);
		TestEqual(Case + TEXT(": let go once"), Now.Y, Was.Y + 1);
		TestTrue(Case + TEXT(": nothing held"), Network->LotsHeldForTest() == FIntVector::ZeroValue);
		AddInfo(FString::Printf(TEXT("%s: the road map written in tick %d, landed after %d"), *Case, Written, Frame));
	};
	// The plots as the road from A to B left them: some of Was cut, none within its clearance (as City.LotsRoadMapBaseBack counts them), none
	// too many to tell.
	auto Cut = [&](const FString& Case, const TArray<CSCity::FLot>& Was, const FVector& A, const FVector& B)
	{
		const TArray<CSCity::FLot> Now = Network->LotsForTest();
		TestFalse(Case + TEXT(": plots cut"), CSCityLotsRoadMapTests_Same(Now, Was, Why));
		int32 OnRoad = 0;
		for (const CSCity::FLot& Lot : Now) OnRoad += CSCityLotsRoadMapTests_Gap(Lot.Corners, FVector2D(A), FVector2D(B)) < Keep - 2.0 ? 1 : 0;
		TestEqual(Case + TEXT(": plots within its clearance"), OnRoad, 0);
		TestEqual(Case + TEXT(": plots too many to tell"), Network->LotsOverflowsForTest(), 0);
		return Now;
	};

	// The road moved across the plots, ticked.
	CSCityLotsRoadMapTests_Move(Across, OneA, OneB);
	Network->RequestRebuild();
	Follow(TEXT("moved across"));
	const TArray<CSCity::FLot> One = Cut(TEXT("moved across"), Built, OneA, OneB);
	// Moved again, and Rebuild() while that build waits for the GPU.
	{
		const FIntPoint Was = Network->LotsStartsForTest();
		StartMove(TwoA, TwoB);
		const FIntVector Held = Network->LotsHeldForTest();
		TestTrue(TEXT("moved again: its build waits for the GPU"), Network->IsBuilding());
		TestEqual(TEXT("moved again: the plots wait for the road map"), Held.X, 1);
		TestTrue(FString::Printf(TEXT("moved again: rows (%d) and tiles (%d) held"), Held.Y, Held.Z), Held.Y > 0 && Held.Z > 0);
		TestEqual(TEXT("moved again: nothing started"), Network->LotsStartsForTest().X, Was.X);
		Network->Rebuild();
		TestEqual(TEXT("moved again, Rebuild(): error"), Network->LastError, FString());
		TestTrue(TEXT("moved again, Rebuild(): nothing held"), Network->LotsHeldForTest() == FIntVector::ZeroValue);
		TestFalse(TEXT("moved again, Rebuild(): landed as it returns"), Network->IsLotsPendingForTest());
		const FIntPoint Now = Network->LotsStartsForTest();
		TestEqual(TEXT("moved again, Rebuild(): one derive and scan for both builds"), Now.X, Was.X + 1);
		TestEqual(TEXT("moved again, Rebuild(): let go once"), Now.Y, Was.Y + 1);
		TestEqual(TEXT("moved again, Rebuild(): with the road map as it is"), Network->LotsStartSerialForTest(), CSCityLotsRoadMapTests_Serial(Network));
		CSCityLotsRoadMapTests_Settle(Network);
		TestEqual(TEXT("moved again, Rebuild(): nothing started after"), Network->LotsStartsForTest().X, Was.X + 1);
		Cut(TEXT("moved again, Rebuild()"), One, TwoA, TwoB);
	}
	Back(TEXT("back"), Built);
	// A style stroke changes no road: its build comes to its batch stage in the tick it runs (no round trip), and the plots' work starts there.
	{
		Field->SetBuildingStyleInBox(FVector2D(3000.0, 500.0), FVector2D(9000.0, 3000.0), 1);
		Field->EnsureCpuCopy();
		const FIntPoint Was = Network->LotsStartsForTest();
		const uint64 Serial = CSCityLotsRoadMapTests_Serial(Network);
		Network->RequestRebuild();
		for (int32 Frame = 0; Frame < 100 && Network->IsUpdatePending(); Frame++) CSCityLotsRoadMapTests_TickOnce(Network);
		TestFalse(TEXT("style: its build ran"), Network->IsUpdatePending());
		const FIntPoint Now = Network->LotsStartsForTest();
		TestEqual(TEXT("style: started in the tick its build ran"), Now.X, Was.X + 1);
		TestEqual(TEXT("style: let go in it"), Now.Y, Was.Y + 1);
		TestEqual(TEXT("style: nothing waits"), Network->LotsHeldForTest().X, 0);
		TestEqual(TEXT("style: the road map as it was"), CSCityLotsRoadMapTests_Serial(Network), Serial);
		CSCityLotsRoadMapTests_Settle(Network);
		TestEqual(TEXT("style: error"), Network->LastError, FString());
		TestEqual(TEXT("style: started once"), Network->LotsStartsForTest().X, Was.X + 1);
		TestTrue(TEXT("style: the tiles under it written again"), Network->BuildingTilesRebuilt > 0);
		bSame = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), Built, Why);
		TestTrue(FString::Printf(TEXT("style: every plot as it was (%s)"), *Why), bSame);
	}

	// Whole builds (bLocalUpdate off; not in the network's signature: the base stays), the road far off: the plots as the tiles' builds left
	// them, the road map written again whole from the same roads. Then the road moved across them, ticked.
	Network->bLocalUpdate = false;
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("whole: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> WholeBuilt = Network->LotsForTest();
	CSCityLotsRoadMapTests_TestNear(*this, TEXT("whole: the plots as the tiles' builds left them"), WholeBuilt, Built, CSCityLotsRoadMapTests_Straight);
	CSCityLotsRoadMapTests_Move(Across, OneA, OneB);
	Network->RequestRebuild();
	Follow(TEXT("whole, moved across"));
	const TArray<CSCity::FLot> WholeOne = Cut(TEXT("whole, moved across"), WholeBuilt, OneA, OneB);
	// A style stroke: no road came or went, so the build does not wait for the map: the plots' work starts as it lays the buildings out, while
	// it still waits for its geometry.
	{
		Field->SetBuildingStyleInBox(FVector2D(3000.0, -3000.0), FVector2D(9000.0, -500.0), 1);
		Field->EnsureCpuCopy();
		const FIntPoint Was = Network->LotsStartsForTest();
		Network->RequestRebuild();
		for (int32 Frame = 0; Frame < 100 && Network->IsUpdatePending(); Frame++) CSCityLotsRoadMapTests_TickOnce(Network);
		TestTrue(TEXT("whole, style: its build waits for its geometry"), Network->IsBuilding());
		TestEqual(TEXT("whole, style: the plots do not wait for the road map"), Network->LotsHeldForTest().X, 0);
		const FIntPoint Now = Network->LotsStartsForTest();
		TestEqual(TEXT("whole, style: started as its build laid the buildings out"), Now.X, Was.X + 1);
		TestEqual(TEXT("whole, style: nothing let go"), Now.Y, Was.Y);
		CSCityLotsRoadMapTests_Settle(Network);
		TestEqual(TEXT("whole, style: error"), Network->LastError, FString());
		TestEqual(TEXT("whole, style: started once"), Network->LotsStartsForTest().X, Was.X + 1);
		bSame = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), WholeOne, Why);
		TestTrue(FString::Printf(TEXT("whole, style: every plot as it was (%s)"), *Why), bSame);
	}
	Back(TEXT("whole, back"), WholeBuilt);
	Network->bLocalUpdate = true;
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("tiles again: error"), Network->LastError, FString());
	// The plots as they now stand, the road far off: every plot the base's.
	const TArray<CSCity::FLot> Again = Network->LotsForTest();

	// Every spline taken away while a move waits for the GPU, then Rebuild(): the dropped build left the plots waiting; the splines make no road,
	// so the map is emptied, and the held work starts after that, nothing in the plots' way.
	{
		const FIntPoint Was = Network->LotsStartsForTest();
		StartMove(OneA, OneB);
		TestEqual(TEXT("no road: the move before it waits for the road map"), Network->LotsHeldForTest().X, 1);
		Across->Destroy();
		Street->Destroy();
		Network->Rebuild();
		TestEqual(TEXT("no road: error"), Network->LastError, FString());
		const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
		if (TestNotNull(TEXT("no road: road map"), Map)) TestEqual(TEXT("no road: the road map holds none"), Map->NumRoads(), 0);
		TestTrue(TEXT("no road: nothing held"), Network->LotsHeldForTest() == FIntVector::ZeroValue);
		TestFalse(TEXT("no road: landed as Rebuild() returns"), Network->IsLotsPendingForTest());
		const FIntPoint Now = Network->LotsStartsForTest();
		TestEqual(TEXT("no road: one derive and scan"), Now.X, Was.X + 1);
		TestEqual(TEXT("no road: let go once"), Now.Y, Was.Y + 1);
		TestEqual(TEXT("no road: after the map was emptied"), Network->LotsStartSerialForTest(), CSCityLotsRoadMapTests_Serial(Network));
		CSCityLotsRoadMapTests_Settle(Network);
		bSame = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), Again, Why);
		TestTrue(FString::Printf(TEXT("no road: nothing in the plots' way, every plot the base's (%s)"), *Why), bSame);
	}
	return true;
}

// Every edit's scan finds every building tile the edit changes: after each of a road drawn far off, dragged across the street's north plots, a
// road joined to the street's middle from the south (the street's edges change), the first road's prefab made a medium road and then a custom
// road with a plot setback of its own ("Alley 2m", Data/CustomRoads.json), the joined road and the first one taken away, each ticked as the
// editor runs it: every base plot derived again and every tile looked at writes none (a tile written then is one the edit's scan missed). Then
// every plot is the base's again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsMapCoverageTest, "PCGPlugins.CSRoadNet.City.LotsMapCoverage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsMapCoverageTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsRoadMapTests_Network(World, CSCityLotsRoadMapTests_Cube(TEXT("SM_CSCityLotsMapCoverage")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	if (!TestNotNull(TEXT("street"), CSCityLotsRoadMapTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsRoadMapTests_Length, 0.0, 0.0)))) return false;
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("base: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Base = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("base: the street's plots (%d)"), Base.Num()), Base.Num() >= 16);
	const bool bCustom = ACSRoadNetworkActor::RoadPrefabNames(Network).Contains(TEXT("Alley 2m"));
	if (!bCustom) AddWarning(TEXT("no \"Alley 2m\" among the prefabs (Data/CustomRoads.json): a road's own plot setback not covered"));
	// The edit made, asked for and ticked until it has landed; then every base plot derived again and every tile looked at.
	auto Covered = [&](const TCHAR* Case)
	{
		const FString What = Case;
		Network->RequestRebuild();
		CSCityLotsRoadMapTests_Settle(Network);
		TestEqual(What + TEXT(": error"), Network->LastError, FString());
		TestFalse(What + TEXT(": landed"), CSCityLotsRoadMapTests_Busy(Network));
		TestTrue(What + TEXT(": nothing held"), Network->LotsHeldForTest() == FIntVector::ZeroValue);
		Network->RederiveAllLotsForTest();
		CSCityLotsRoadMapTests_Settle(Network);
		TestEqual(What + TEXT(": every plot derived again and every tile looked at: none written"), Network->BuildingTilesRebuilt, 0);
	};
	ACSRoadSplineActor* Across = CSCityLotsRoadMapTests_Road(World, Network, FVector(-20000.0, 20000.0, 0.0), FVector(-20000.0, 26000.0, 0.0));
	if (!TestNotNull(TEXT("road across"), Across)) return false;
	Covered(TEXT("a road drawn far off"));
	// Across the north plots, 20 m and more from the street's middle: clear of the street as a medium road too.
	CSCityLotsRoadMapTests_Move(Across, FVector(4000.0, 2000.0, 0.0), FVector(12000.0, 3400.0, 0.0));
	Covered(TEXT("dragged across the north plots"));
	FString Why;
	TestFalse(TEXT("dragged across the north plots: the plots it crosses are cut"), CSCityLotsRoadMapTests_Same(Network->LotsForTest(), Base, Why));
	ACSRoadSplineActor* Tee = CSCityLotsRoadMapTests_Road(World, Network, FVector(8000.0, -9000.0, 0.0), FVector(8000.0, 0.0, 0.0));
	if (!TestNotNull(TEXT("joined road"), Tee)) return false;
	Covered(TEXT("a road joined to the street's middle"));
	Across->Spline->Prefab = TEXT("Medium Road");
	Across->Spline->NotifyNetwork();
	Covered(TEXT("its prefab a medium road"));
	if (bCustom)
	{
		Across->Spline->Prefab = TEXT("Alley 2m");
		Across->Spline->NotifyNetwork();
		Covered(TEXT("its prefab a custom road with a plot setback of its own"));
	}
	Tee->Destroy();
	Covered(TEXT("the joined road taken away"));
	Across->Destroy();
	Covered(TEXT("the road across taken away"));
	const bool bBack = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), Base, Why);
	TestTrue(FString::Printf(TEXT("every plot the base's again (%s)"), *Why), bBack);
	return true;
}

// CityEditGpu P8 step 2. The plots take their roads from the road map, for every kind of road that cuts them. The base laid out alone, then
// roads drawn after it (no plots of their own) in two builds, each taken away again:
//  - a straight small road north to south across the north plots of slots 4 and 5 (City.LotsGpuCut's), a custom road with a plot setback of
//    its own ("Alley 2m", if there is one) along the north plots of slots 8 and 9, 8 m back from their fronts (it splits them), and a small
//    road joined to the street's middle from the south;
//  - a small road bent over the whole street, highest in its middle, across the north plots' backs (they lie towards its centre, the
//    bend's two inflections past the street's ends), and a medium road along the south plots' backs, 10 m up past all of them (CS2's
//    elevated: a bridge, which still blocks plots, the user's ruling of 2026-12-03) and on the ground past the street's ends.
// No plot comes nearer a road the map holds than its prefab keeps plots (Alley 2m's own setback in the depth it leaves the plots in front of
// it); no record's prefab past the table nor a plot too many to tell; the elevated records among those the plots read. Taken away, every plot
// the base's again, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsRoadMapObstaclesTest, "PCGPlugins.CSRoadNet.City.LotsRoadMapObstacles",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsRoadMapObstaclesTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsRoadMapTests_Network(World, CSCityLotsRoadMapTests_Cube(TEXT("SM_CSCityLotsRoadMapObstacles")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	if (!TestNotNull(TEXT("street"), CSCityLotsRoadMapTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsRoadMapTests_Length, 0.0, 0.0)))) return false;
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	// Slot 4 of the north side runs from x = 65 m to 79 m, slot 5 from 81 m to 95 m, each derived in 16 columns of 87.5 cm: the roads below keep
	// their clearances' edges 25 cm and more off the columns' edges and their ends in the gaps between slots, so that no rounding decides whether
	// a column is blocked.
	{
		const TArray<CSCity::FLot> Built = Network->LotsForTest();
		const CSCity::FLot* Four = CSCityLotsRoadMapTests_Slot(Built, 1.0, 7200.0);
		const CSCity::FLot* Five = CSCityLotsRoadMapTests_Slot(Built, 1.0, 8800.0);
		const bool bSlots = Four && Five && FMath::Abs(Four->Centre.X - 7200.0) < 1.0 && FMath::Abs(Five->Centre.X - 8800.0) < 1.0 && FMath::Abs(Four->Width - 1400.0) < 1.0;
		if (!TestTrue(FString::Printf(TEXT("built: %d plots, the slots where the roads below are drawn round them"), Built.Num()), bSlots)) return false;
	}
	const double Keep = CSCityLotsRoadMapTests_Keep(Network, TEXT("Small Road"));
	const double KeepMedium = CSCityLotsRoadMapTests_Keep(Network, TEXT("Medium Road"));
	const double KeepCustom = CSCityLotsRoadMapTests_Keep(Network, TEXT("Alley 2m"));
	const double Front = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5 + double(Network->Lots.Setback) * 100.0;
	const bool bCustom = ACSRoadNetworkActor::RoadPrefabNames(Network).Contains(TEXT("Alley 2m"));
	if (!bCustom) AddWarning(TEXT("no \"Alley 2m\" among the prefabs (Data/CustomRoads.json): a road's own plot setback not covered"));
	// The straight road as City.LotsGpuCut's; the custom road's centre line 8 m behind the north plots' fronts, its clearance from x = 128 m (in
	// the gap past slot 7's end) to the street's end; the elevated road's clearance 8 m behind the south plots' fronts (each at least 10 m deep).
	const double CutX = 6500.0 + Keep + 200.0;
	const double CustomY = Front + 800.0;
	const double ElevatedY = -(Front + 800.0 + KeepMedium);
	// The bend: from 140 m west of its middle (x = 80 m) to 140 m east of it, 5.47 m higher in its middle than at its ends. Each half is the
	// spline's Hermite segment, whose curve turns the other way before a third of it (x = -13.3 m, 173.3 m): past the street's ends. Its
	// clearance's edge runs 7 m (at the street's ends) to 9.5 m (its middle) behind the north plots' fronts: every one cut, none under 5 m.
	const double BendRise = 547.0;
	const double BendY = Front + Keep + 950.0 - BendRise;
	auto Draw = [&](int32 Build)
	{
		TArray<ACSRoadSplineActor*> Roads;
		if (Build == 0)
		{
			Roads.Add(CSCityLotsRoadMapTests_Path(World, Network, { FVector(CutX, 1400.0, 0.0), FVector(CutX, 7000.0, 0.0) }, TEXT("Small Road")));
			if (bCustom) Roads.Add(CSCityLotsRoadMapTests_Path(World, Network, { FVector(12800.0 + KeepCustom, CustomY, 0.0), FVector(CSCityLotsRoadMapTests_Length - KeepCustom, CustomY, 0.0) }, TEXT("Alley 2m")));
			Roads.Add(CSCityLotsRoadMapTests_Path(World, Network, { FVector(8000.0, -9000.0, 0.0), FVector(8000.0, 0.0, 0.0) }, TEXT("Small Road")));
			return Roads;
		}
		Roads.Add(CSCityLotsRoadMapTests_Path(World, Network, { FVector(-6000.0, BendY, 0.0), FVector(8000.0, BendY + BendRise, 0.0), FVector(22000.0, BendY, 0.0) }, TEXT("Small Road"), true));
		ACSRoadSplineActor* Raised = CSCityLotsRoadMapTests_Path(World, Network, { FVector(-6000.0, ElevatedY, 0.0), FVector(-2000.0, ElevatedY, 0.0), FVector(18000.0, ElevatedY, 0.0),
			FVector(22000.0, ElevatedY, 0.0) }, TEXT("Medium Road"));
		UCSRoadSplineMetadata* Meta = Raised ? Raised->Spline->RoadMetadata.Get() : nullptr;
		if (TestTrue(TEXT("the elevated road's points"), Meta && Meta->Points.Num() == 4))
		{
			// 10 m up from 20 m west of the street to 20 m east of it (CSRoadMapUpdateTests' City.RoadMapDeck: elevated, twice CS2's limit).
			Meta->Points[1].bSegmentElevation = true;
			Meta->Points[1].SegmentElevation = FVector2D(10.0, 10.0);
		}
		Roads.Add(Raised);
		return Roads;
	};
	const FBox2D Scene(FVector2D(-10000.0, -12000.0), FVector2D(26000.0, 12000.0));
	TestTrue(TEXT("built: the prefabs' clearances"), Network->LotsClearanceForTest().Num() > 0);
	const int32 Laid = Network->LotBasesForTest();
	const TArray<CSCity::FLot> Base = Network->LotsForTest();
	for (const int32 Build : { 0, 1 })
	{
		const FString Case = Build == 0 ? TEXT("straight, custom and joined roads") : TEXT("a bent and an elevated road");
		const TArray<ACSRoadSplineActor*> Roads = Draw(Build);
		if (!TestFalse(Case + TEXT(": a road not drawn"), Roads.Contains(nullptr))) return false;
		Network->Rebuild();
		CSCityLotsRoadMapTests_Settle(Network);
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		TestEqual(Case + TEXT(": the base not laid out again"), Network->LotBasesForTest(), Laid);
		const TArray<CSCity::FLot> Cut = Network->LotsForTest();
		FString Why;
		TestFalse(Case + TEXT(": plots cut"), CSCityLotsRoadMapTests_Same(Cut, Base, Why));
		const TArray<FCSCityLotsRoadMapTests_Centre> Centres = CSCityLotsRoadMapTests_Centres(Network, Scene);
		TestTrue(FString::Printf(TEXT("%s: the roads the map holds (%d)"), *Case, Centres.Num()), Centres.Num() > Roads.Num());
		TestEqual(Case + TEXT(": plots nearer a road than its prefab keeps them"), CSCityLotsRoadMapTests_Into(*this, Case, Cut, Centres, 3.0), 0);
		TestEqual(Case + TEXT(": plots too many to tell"), Network->LotsOverflowsForTest(), 0);
		// How many plots of a side (+1 north, -1 south) were cut back to Depth (within a centimetre: at a road's clearance), or by a metre or
		// more where Depth is 0.
		auto CutBack = [&](double Side, double Depth)
		{
			int32 Count = 0;
			for (const CSCity::FLot& Lot : Cut)
			{
				const CSCity::FLot* Was = CSCityLotsRoadMapTests_Find(Base, Lot.Id);
				if (!Was || Lot.Centre.Y * Side <= 0.0 || FMath::Abs(Lot.Centre.Y) > 5000.0) continue;
				Count += (Depth > 0.0 ? FMath::Abs(Lot.Depth - Depth) < 1.0 : Lot.Depth < Was->Depth - 100.0) ? 1 : 0;
			}
			return Count;
		};
		if (Build == 0 && bCustom)
		{
			const int32 Split = CutBack(1.0, CustomY - KeepCustom - Front);
			TestTrue(FString::Printf(TEXT("%s: north plots of slots 8 and 9 in front of the custom road, %.0f cm deep (%d)"), *Case, CustomY - KeepCustom - Front, Split), Split >= 2);
		}
		if (Build == 1)
		{
			const int32 North = CutBack(1.0, 0.0);
			TestTrue(FString::Printf(TEXT("%s: north plots cut back from the bent road (%d)"), *Case, North), North >= 5);
			const int32 South = CutBack(-1.0, -ElevatedY - KeepMedium - Front);
			TestTrue(FString::Printf(TEXT("%s: south plots cut back to the elevated road's clearance, %.0f cm deep (%d)"), *Case, -ElevatedY - KeepMedium - Front, South), South >= 5);
			int32 Elevated = 0;
			for (const FCSCityLotsRoadMapTests_Centre& Centre : Centres) Elevated += (Centre.Flags & CSRoad::RoadMapFlag::Elevated) != 0u && Centre.Points.ContainsByPredicate([](const FVector2D& P) { return P.X > 0.0 && P.X < CSCityLotsRoadMapTests_Length; }) ? 1 : 0;
			TestTrue(FString::Printf(TEXT("%s: elevated records along the south plots (%d)"), *Case, Elevated), Elevated > 0);
		}
		const TArray<FVector4f> Table = Network->LotsClearanceForTest();
		const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
		if (TestNotNull(Case + TEXT(": the road map"), Map))
		{
			const CSRoad::FRoadMapMirror& Mirror = Map->GetMirror();
			int32 Past = 0;
			for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++) Past += (Mirror.RoadFlags(Slot) & CSRoad::RoadMapFlag::Valid) != 0u && CSCityLotsRoadMapTests_PrefabOf(Mirror, Slot) >= uint32(Table.Num()) ? 1 : 0;
			TestEqual(Case + TEXT(": records whose prefab is past the table"), Past, 0);
			TestTrue(FString::Printf(TEXT("%s: the table (%d) has every prefab the map has a name for"), *Case, Table.Num()), Map->PrefabName(uint32(Table.Num())).IsEmpty());
		}
		for (ACSRoadSplineActor* Road : Roads) Road->Destroy();
		Network->Rebuild();
		CSCityLotsRoadMapTests_Settle(Network);
		TestEqual(Case + TEXT(", taken away: error"), Network->LastError, FString());
		const bool bBack = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), Base, Why);
		TestTrue(FString::Printf(TEXT("%s, taken away: every plot the base's again (%s)"), *Case, *Why), bBack);
	}
	return true;
}

// CityEditGpu P8 step 2: City.LotsGpuBaseBack with the road map's part told. The first Rebuild() lays the base out once its road map is
// written (its base pass and R0 read the map), landed as it returns, nothing held, the prefabs' clearances set. A road drawn across the
// street's north plots in the editor's way (a tick's build, which waits for the GPU, then what it wrote landed) cuts them, none in its
// clearance, no plot too many to tell; taken away, every plot the base's again, bit for bit, as many buildings, the base not laid out again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsRoadMapBaseBackTest, "PCGPlugins.CSRoadNet.City.LotsRoadMapBaseBack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsRoadMapBaseBackTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsRoadMapTests_Network(World, CSCityLotsRoadMapTests_Cube(TEXT("SM_CSCityLotsRoadMapBaseBack")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	if (!TestNotNull(TEXT("street"), CSCityLotsRoadMapTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsRoadMapTests_Length, 0.0, 0.0)))) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestFalse(TEXT("built: landed as Rebuild() returns"), Network->IsLotsPendingForTest());
	TestTrue(TEXT("built: nothing held"), Network->LotsHeldForTest() == FIntVector::ZeroValue);
	CSCityLotsRoadMapTests_Settle(Network);
	const TArray<CSCity::FLot> Base = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: plots (%d)"), Base.Num()), Base.Num() >= 16);
	TestEqual(TEXT("built: the base laid out once"), Network->LotBasesForTest(), 1);
	TestTrue(TEXT("built: the prefabs' clearances"), Network->LotsClearanceForTest().Num() > 0);
	const int32 Buildings = Network->NumBuildings;

	// A road across the north plots, a slant from (40 m, 13 m) to (120 m, 30 m): through several of them, short of the street.
	const FVector2D A(4000.0, 1300.0);
	const FVector2D B(12000.0, 3000.0);
	ACSRoadSplineActor* Across = CSCityLotsRoadMapTests_Road(World, Network, FVector(A, 0.0), FVector(B, 0.0));
	if (!TestNotNull(TEXT("road across"), Across)) return false;
	CSRoadTest::TickBuild(Network);
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("drawn: error"), Network->LastError, FString());
	TestTrue(TEXT("drawn: nothing held"), Network->LotsHeldForTest() == FIntVector::ZeroValue);
	const TArray<CSCity::FLot> Crossed = Network->LotsForTest();
	FString Why;
	TestFalse(TEXT("drawn: the plots it crosses are cut"), CSCityLotsRoadMapTests_Same(Crossed, Base, Why));
	TestTrue(TEXT("drawn: some building tiles written"), Network->BuildingTilesRebuilt > 0);
	const double Keep = CSCityLotsRoadMapTests_Keep(Network, TEXT("Small Road"));
	int32 OnRoad = 0;
	for (const CSCity::FLot& Lot : Crossed) OnRoad += CSCityLotsRoadMapTests_Gap(Lot.Corners, A, B) < Keep - 2.0 ? 1 : 0;
	TestEqual(TEXT("drawn: plots within its clearance"), OnRoad, 0);
	TestEqual(TEXT("drawn: plots too many to tell"), Network->LotsOverflowsForTest(), 0);

	// Taken away: the base's plots, bit for bit.
	Across->Destroy();
	CSRoadTest::TickBuild(Network);
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("gone: error"), Network->LastError, FString());
	const bool bBack = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), Base, Why);
	TestTrue(FString::Printf(TEXT("gone: every plot the base's again (%s)"), *Why), bBack);
	TestEqual(TEXT("gone: as many buildings as before"), Network->NumBuildings, Buildings);
	TestEqual(TEXT("gone: the base not laid out again"), Network->LotBasesForTest(), 1);
	return true;
}

// CityEditGpu P8 step 2, R0: what a base's rows are laid out again among where the building maps change (the road map's records copied as the
// street layer was packed, and the grid the map had then; no reslot, so R0 stays the base's): sizes painted over the north plots and erased
// again, every plot the base's again, bit for bit; then a road drawn across them after the base (City.LotsMapsAfterRoad's slant) and the sizes
// painted again while it stands: laid out again among R0, not the road, which still cuts them (none in its clearance); taken away, the plots
// the sizes gave with no road, bit for bit. Erased, every plot the base's again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsRoadMapR0Test, "PCGPlugins.CSRoadNet.City.LotsRoadMapR0",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsRoadMapR0Test::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsRoadMapTests_Network(World, CSCityLotsRoadMapTests_Cube(TEXT("SM_CSCityLotsRoadMapR0")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	if (!TestNotNull(TEXT("street"), CSCityLotsRoadMapTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsRoadMapTests_Length, 0.0, 0.0)))) return false;
	const double Keep = CSCityLotsRoadMapTests_Keep(Network, TEXT("Small Road"));
	const FVector2D A(4000.0, 1300.0);
	const FVector2D B(12000.0, 3000.0);
	const FVector2D PaintMin(3000.0, 0.0);
	const FVector2D PaintMax(13000.0, 6000.0);
	// The plots that come into the road's clearance (as City.LotsGpuBaseBack counts them).
	auto InBand = [&](const TArray<CSCity::FLot>& Lots)
	{
		int32 Count = 0;
		for (const CSCity::FLot& Lot : Lots) Count += CSCityLotsRoadMapTests_Gap(Lot.Corners, A, B) < Keep - 2.0 ? 1 : 0;
		return Count;
	};
	FString Why;
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestEqual(TEXT("built: the base laid out once"), Network->LotBasesForTest(), 1);
	const TArray<CSCity::FLot> Built = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: the street's plots (%d)"), Built.Num()), Built.Num() >= 16);
	const int32 Bases = Network->LotBasesForTest();
	// Sizes painted (Metres; 0 erases them) and the build landed: the plots there laid out again, the base not laid out afresh.
	auto Paint = [&](const FString& Case, float Metres)
	{
		const int32 Relayouts = Network->LotRelayoutsForTest().X;
		Field->SetBuildingSizeInBox(PaintMin, PaintMax, Metres);
		Field->EnsureCpuCopy();
		Network->Rebuild();
		CSCityLotsRoadMapTests_Settle(Network);
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		TestTrue(Case + TEXT(": laid out again there"), Network->LotRelayoutsForTest().X > Relayouts);
		TestEqual(Case + TEXT(": the base not laid out afresh"), Network->LotBasesForTest(), Bases);
		return Network->LotsForTest();
	};
	// 8 m sizes, no road yet: plots where it will run.
	const TArray<CSCity::FLot> Clean = Paint(TEXT("painted"), 8.0f);
	const int32 Where = InBand(Clean);
	TestTrue(FString::Printf(TEXT("painted: plots where the road will run (%d)"), Where), Where > 0);
	bool bSame = CSCityLotsRoadMapTests_Same(Paint(TEXT("erased"), 0.0f), Built, Why);
	TestTrue(FString::Printf(TEXT("erased: every plot the base's again (%s)"), *Why), bSame);
	// The road drawn after the base: it cuts the plots.
	ACSRoadSplineActor* Across = CSCityLotsRoadMapTests_Road(World, Network, FVector(A, 0.0), FVector(B, 0.0));
	if (!TestNotNull(TEXT("road across"), Across)) return false;
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("drawn: error"), Network->LastError, FString());
	TestEqual(TEXT("drawn: plots in its clearance"), InBand(Network->LotsForTest()), 0);
	// The sizes painted again while it stands: laid out again among R0 (the street alone), cut by it.
	const TArray<CSCity::FLot> Relaid = Paint(TEXT("painted over it"), 8.0f);
	TestEqual(TEXT("painted over it: plots in its clearance"), InBand(Relaid), 0);
	TestFalse(TEXT("painted over it: the plots it crosses cut"), CSCityLotsRoadMapTests_Same(Relaid, Clean, Why));
	// Taken away: what the sizes gave with no road, bit for bit (the rows were laid out again among R0, not among the road).
	Across->Destroy();
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("taken away: error"), Network->LastError, FString());
	bSame = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), Clean, Why);
	TestTrue(FString::Printf(TEXT("taken away: the plots the sizes gave with no road (%s)"), *Why), bSame);
	TestEqual(TEXT("taken away: the base not laid out afresh"), Network->LotBasesForTest(), Bases);
	bSame = CSCityLotsRoadMapTests_Same(Paint(TEXT("erased again"), 0.0f), Built, Why);
	TestTrue(FString::Printf(TEXT("erased again: every plot the base's again (%s)"), *Why), bSame);
	return true;
}

// CityEditGpu P8 step 2 with reslots (Lots.bReslot): City.LotsReslot's side street, drawn north from the street's middle after the base. While
// its build waits for the GPU no reslot starts (the plots wait for the road map); its build landed, a reslot to come and no plot facing it yet;
// settled, its two sides laid out and the street's round it (one reslot, as many rows, the base not laid out again; R0 then the map's records
// as they are), no plot nearer a road the map holds than it keeps plots, every tile it changed written (every plot derived again then writes
// none); moved 20 m east before it settles, the plots where it now runs cut, none nearer a road than it keeps them; taken away and settled,
// every plot as before it came, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsRoadMapReslotTest, "PCGPlugins.CSRoadNet.City.LotsRoadMapReslot",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsRoadMapReslotTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsRoadMapTests_Network(World, CSCityLotsRoadMapTests_Cube(TEXT("SM_CSCityLotsRoadMapReslot")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->Lots.bReslot = true;
	if (!TestNotNull(TEXT("street"), CSCityLotsRoadMapTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsRoadMapTests_Length, 0.0, 0.0)))) return false;
	const double Front = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5 + double(Network->Lots.Setback) * 100.0;
	const FBox2D Scene(FVector2D(-4000.0, -8000.0), FVector2D(20000.0, 16000.0));
	FString Why;
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestEqual(TEXT("built: the base laid out once"), Network->LotBasesForTest(), 1);
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: the street's plots (%d)"), Before.Num()), Before.Num() >= 16);
	const int32 Bases = Network->LotBasesForTest();
	const int32 Reslots = Network->LotReslotsForTest();
	const int32 Rows = Network->CurrentLotsGpu() ? Network->CurrentLotsGpu()->NumRows() : 0;
	ACSRoadSplineActor* Side = CSCityLotsRoadMapTests_Road(World, Network, FVector(8000.0, 0.0, 0.0), FVector(8000.0, 12000.0, 0.0));
	if (!TestNotNull(TEXT("side street"), Side)) return false;
	// Asked for as the editor asks: while its build waits for the GPU the plots wait for the road map, and no reslot starts.
	Network->RequestRebuild();
	for (int32 Frame = 0; Frame < 100 && !Network->IsBuilding(); Frame++) CSCityLotsRoadMapTests_TickOnce(Network);
	TestTrue(TEXT("drawn: its build waits for the GPU"), Network->IsBuilding());
	TestEqual(TEXT("drawn: the plots wait for the road map"), Network->LotsHeldForTest().X, 1);
	TestTrue(TEXT("drawn: a reslot to come"), Network->IsReslotPendingForTest());
	Network->ReslotLotsForTest();
	TestEqual(TEXT("drawn: no reslot while the plots wait for the road map"), Network->LotReslotsForTest(), Reslots);
	TestTrue(TEXT("drawn: the reslot still to come"), Network->IsReslotPendingForTest());
	// Rebuild() (the build that waits dropped): the edit landed, not settled.
	Network->Rebuild();
	TestEqual(TEXT("drawn, Rebuild(): error"), Network->LastError, FString());
	TestTrue(TEXT("drawn, Rebuild(): a reslot to come"), Network->IsReslotPendingForTest());
	TestEqual(TEXT("drawn, Rebuild(): no plot faces it yet"), CSCityLotsRoadMapTests_Facing(Network->LotsForTest(), 8000.0, Front).Num(), 0);
	// Settled: one reslot.
	Network->ReslotLotsForTest();
	TestEqual(TEXT("settled: error"), Network->LastError, FString());
	TestFalse(TEXT("settled: no reslot to come"), Network->IsReslotPendingForTest());
	TestEqual(TEXT("settled: one reslot"), Network->LotReslotsForTest(), Reslots + 1);
	TestEqual(TEXT("settled: the base not laid out again"), Network->LotBasesForTest(), Bases);
	TestEqual(TEXT("settled: as many rows"), Network->CurrentLotsGpu() ? Network->CurrentLotsGpu()->NumRows() : -1, Rows);
	const TArray<CSCity::FLot> Settled = Network->LotsForTest();
	const int32 Along = CSCityLotsRoadMapTests_Facing(Settled, 8000.0, Front).Num();
	TestTrue(FString::Printf(TEXT("settled: plots facing it (%d)"), Along), Along >= 6);
	const TArray<FCSCityLotsRoadMapTests_Centre> Centres = CSCityLotsRoadMapTests_Centres(Network, Scene);
	TestTrue(FString::Printf(TEXT("settled: the roads the map holds (%d)"), Centres.Num()), Centres.Num() >= 2);
	TestEqual(TEXT("settled: plots nearer a road than it keeps them"), CSCityLotsRoadMapTests_Into(*this, TEXT("settled"), Settled, Centres, 5.0), 0);
	// Every plot derived again and every tile looked at: none written (the reslot wrote every tile it changed).
	Network->RederiveAllLotsForTest();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("settled: every plot derived again and every tile looked at: none written"), Network->BuildingTilesRebuilt, 0);
	// Moved 20 m east before the edit settles: the plots where it now runs cut.
	CSCityLotsRoadMapTests_Move(Side, FVector(10000.0, 0.0, 0.0), FVector(10000.0, 12000.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("moved: error"), Network->LastError, FString());
	TestFalse(TEXT("moved: landed as Rebuild() returns"), Network->IsLotsPendingForTest());
	TestTrue(FString::Printf(TEXT("moved: plots derived again (%d)"), Network->LotsDerivedForTest()), Network->LotsDerivedForTest() > 0);
	TestTrue(TEXT("moved: a reslot to come"), Network->IsReslotPendingForTest());
	TestEqual(TEXT("moved: plots nearer a road than it keeps them"), CSCityLotsRoadMapTests_Into(*this, TEXT("moved"), Network->LotsForTest(), CSCityLotsRoadMapTests_Centres(Network, Scene), 5.0), 0);
	// Taken away and settled: every plot as before it came.
	Side->Destroy();
	Network->Rebuild();
	Network->ReslotLotsForTest();
	TestEqual(TEXT("gone: error"), Network->LastError, FString());
	const bool bBack = CSCityLotsRoadMapTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("gone: every plot as before it came (%s)"), *Why), bBack);
	TestEqual(TEXT("gone: the base not laid out again"), Network->LotBasesForTest(), Bases);
	return true;
}

// CityEditGpu P8 step 2, the prefabs' table (CSCityLotsGpu.h's FLotsRoadSource). A custom road with a plot setback of its own ("Alley 2m",
// 0.5 m, Data/CustomRoads.json) along +X at y = 0 and a small road 200 m north of it, each with plots of its own. The plots along each face it,
// their fronts its half default width and its own setback from its centre line (the layout's; how far the custom road's clearance cuts another
// road's plots is City.LotsRoadMapObstacles'). The table has an entry for every prefab the map has a name for (both roads' among them), each as
// the plots' inputs take the prefab (x half its default width and half its setback, y half its setback, z half its default width; one the road
// assets do not know no obstacle); no record's prefab is past it; the records round the custom road's middle are its prefab's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsRoadMapClearanceTest, "PCGPlugins.CSRoadNet.City.LotsRoadMapClearance",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsRoadMapClearanceTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityLotsRoadMapTests_Network(World, CSCityLotsRoadMapTests_Cube(TEXT("SM_CSCityLotsRoadMapClearance")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const TArray<FString> Names = ACSRoadNetworkActor::RoadPrefabNames(Network);
	if (!Names.Contains(TEXT("Alley 2m")))
	{
		AddWarning(TEXT("no \"Alley 2m\" among the prefabs (Data/CustomRoads.json): a road's own plot setback not covered (skipped)"));
		return true;
	}
	if (!TestNotNull(TEXT("custom road"), CSCityLotsRoadMapTests_Path(World, Network, { FVector(0.0, 0.0, 0.0), FVector(CSCityLotsRoadMapTests_Length, 0.0, 0.0) }, TEXT("Alley 2m")))) return false;
	if (!TestNotNull(TEXT("small road"), CSCityLotsRoadMapTests_Path(World, Network, { FVector(0.0, 20000.0, 0.0), FVector(CSCityLotsRoadMapTests_Length, 20000.0, 0.0) }, TEXT("Small Road")))) return false;
	// A prefab's plot setback (cm): Alley 2m's own (as CSCityLotsRoadMapTests_Keep has it), else the network's.
	auto SetbackOf = [Network](const FString& Prefab) { return Prefab == TEXT("Alley 2m") ? 50.0 : double(Network->Lots.Setback) * 100.0; };
	struct FStreet
	{
		const TCHAR* Prefab;
		double Y;
	};
	const FStreet Streets[] = { { TEXT("Alley 2m"), 0.0 }, { TEXT("Small Road"), 20000.0 } };
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestEqual(TEXT("built: the base laid out once"), Network->LotBasesForTest(), 1);
	const TArray<CSCity::FLot> Lots = Network->LotsForTest();
	// Each street's plots (their middles within 50 m of it): facing it across, the middles of their fronts its half width and setback from its
	// centre line.
	for (const FStreet& Street : Streets)
	{
		const double Front = ACSRoadNetworkActor::RoadWidth(Network, Street.Prefab) * 0.5 + SetbackOf(Street.Prefab);
		int32 Along = 0;
		int32 Off = 0;
		for (const CSCity::FLot& Lot : Lots)
		{
			if (FMath::Abs(Lot.Centre.Y - Street.Y) > 5000.0) continue;
			const FVector2D Facing = Lot.Front.GetSafeNormal();
			const FVector2D Middle = Lot.Centre + Facing * (Lot.Depth * 0.5);
			if (FMath::Abs(Facing.X) < 1e-3 && FMath::Abs(FMath::Abs(Middle.Y - Street.Y) - Front) < 2.0 && (Middle.Y - Street.Y) * Facing.Y < 0.0)
			{
				Along++;
				continue;
			}
			if (Off++ < 4)
			{
				AddInfo(FString::Printf(TEXT("%s: plot %llx at (%.0f, %.0f), %.0f by %.0f cm, facing (%.3f, %.3f), its front %.1f cm from the centre line (%.1f)"), Street.Prefab,
					Lot.Id, Lot.Centre.X, Lot.Centre.Y, Lot.Width, Lot.Depth, Facing.X, Facing.Y, FMath::Abs(Middle.Y - Street.Y), Front));
			}
		}
		TestTrue(FString::Printf(TEXT("%s: plots along it (%d)"), Street.Prefab, Along), Along >= 8);
		TestEqual(FString::Printf(TEXT("%s: plots by it not facing it from its setback"), Street.Prefab), Off, 0);
	}
	const TArray<FVector4f> Table = Network->LotsClearanceForTest();
	// The records round the custom road's middle (its mirror caught up, CSCityLotsRoadMapTests_Centres): its prefab's.
	const TArray<FCSCityLotsRoadMapTests_Centre> Custom = CSCityLotsRoadMapTests_Centres(Network, FBox2D(FVector2D(7900.0, -100.0), FVector2D(8100.0, 100.0)));
	const bool bCustom = Custom.Num() > 0 && !Custom.ContainsByPredicate([](const FCSCityLotsRoadMapTests_Centre& Road) { return Road.Prefab != TEXT("Alley 2m"); });
	TestTrue(FString::Printf(TEXT("the records round the custom road's middle (%d) its prefab's"), Custom.Num()), bCustom);
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("the road map"), Map)) return false;
	TestTrue(FString::Printf(TEXT("the table (%d) has every prefab the map has a name for"), Table.Num()), Table.Num() > 0 && Map->PrefabName(uint32(Table.Num())).IsEmpty());
	int32 Drawn = 0;
	for (int32 Id = 0; Id < Table.Num(); Id++)
	{
		const FString Name = Map->PrefabName(uint32(Id));
		const FVector4f& Clear = Table[Id];
		if (!TestFalse(FString::Printf(TEXT("prefab %d's name"), Id), Name.IsEmpty())) continue;
		if (!Names.Contains(Name))
		{
			TestTrue(FString::Printf(TEXT("%s, which the road assets do not know, no obstacle (w %.0f)"), *Name, Clear.W), Clear.W == 1.0f);
			continue;
		}
		if (Name == TEXT("Alley 2m") || Name == TEXT("Small Road")) Drawn++;
		const double Half = ACSRoadNetworkActor::RoadWidth(Network, Name) * 0.5;
		const double Setback = SetbackOf(Name);
		const bool bAsInputs = FMath::Abs(Clear.X - (Half + Setback * 0.5)) < 1e-3 && FMath::Abs(Clear.Y - Setback * 0.5) < 1e-3 && FMath::Abs(Clear.Z - Half) < 1e-3 && Clear.W == 0.0f;
		TestTrue(FString::Printf(TEXT("%s's clearance (%.3f, %.3f, %.3f, %.0f), from its half default width %.1f and setback %.1f"), *Name, Clear.X, Clear.Y, Clear.Z, Clear.W, Half, Setback), bAsInputs);
	}
	TestEqual(TEXT("both roads' prefabs in the table"), Drawn, 2);
	const CSRoad::FRoadMapMirror& Mirror = Map->GetMirror();
	int32 Past = 0;
	for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++) Past += (Mirror.RoadFlags(Slot) & CSRoad::RoadMapFlag::Valid) != 0u && CSCityLotsRoadMapTests_PrefabOf(Mirror, Slot) >= uint32(Table.Num()) ? 1 : 0;
	TestEqual(TEXT("records whose prefab is past the table"), Past, 0);
	TestEqual(TEXT("plots too many to tell"), Network->LotsOverflowsForTest(), 0);
	return true;
}

// CityEditGpu P8 step 3: the air blocks (CSCityAirLotsGpu.h) take their roads from the road map, a road's spline from its record (the deck
// row's y, z). A street of one spline of two segments along +X (a node of its own at x = 61 m: each segment's slots start there, none ending
// across it) and a small road across it at x = 110 m, the default kit, a block in every slot, at least two bays deep (so that the blocks either
// side of the joint come within the reach a junction keeps, whatever their widths): blocks along the street, some within that reach of its
// joint (its other segment is its own road's: no junction there); none of the street's within the cross road's half width and the margin, none
// of the cross road's within the street's; the street's records in the map all of one spline, the cross road's of another. The street then
// taken away and drawn again where it was by an actor of another name (another spline, the same roads): its records keep their slots and keys,
// retagged with the new spline (FRoadMapGpu::Retag; none of the old one left), and the blocks as above.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityAirBlocksRoadMapGroupTest, "PCGPlugins.CSRoadNet.City.AirBlocksRoadMapGroup",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityAirBlocksRoadMapGroupTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsRoadMapTests_Network(World, nullptr);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->BuildingKit = UCSCityFacadeKit::Default();
	Network->AirBlocks.bEnabled = true;
	Network->AirBlocks.Chance = 1.0f;
	Network->AirBlocks.MinDepthBays = 2;
	const double JointX = 6100.0;
	const double CrossX = 11000.0;
	// The street, its actor named Name: two segments meeting at x = JointX.
	auto Street = [&](const TCHAR* Name)
	{
		ACSRoadSplineActor* Road = CSCityLotsRoadMapTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsRoadMapTests_Length, 0.0, 0.0), FName(Name));
		if (!Road) return Road;
		Road->Spline->SetSplinePoints({ FVector(0.0, 0.0, 0.0), FVector(JointX, 0.0, 0.0), FVector(CSCityLotsRoadMapTests_Length, 0.0, 0.0) }, ESplineCoordinateSpace::Local);
		for (int32 I = 0; I < 3; I++) Road->Spline->SetSplinePointType(I, ESplinePointType::Linear, I == 2);
		return Road;
	};
	ACSRoadSplineActor* Drawn = Street(TEXT("CSCityAirBlocksRoadMapGroup_Street"));
	if (!TestNotNull(TEXT("street"), Drawn)) return false;
	if (!TestNotNull(TEXT("cross road"), CSCityLotsRoadMapTests_Road(World, Network, FVector(CrossX, -6000.0, 0.0), FVector(CrossX, 6000.0, 0.0)))) return false;
	// The settings the build takes (CSRoadNetworkActor.cpp: its kit's least size too, CityEditGpu wave 12 W2).
	const TSharedPtr<const CSCity::FFacadeKitTables> Tables = CSCity::FindKitTables(*UCSCityFacadeKit::Default());
	const CSCity::FAirLotSettings Settings = CSCity::AirLotSettings(Network->AirBlocks, 300.0, 400.0, Tables ? Tables->LeastSize(ECSCityCornerStyle::Auto) : 0.0);
	const double Reach = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5 + Settings.JunctionMargin - 1.0;

	// The blocks a build left: along the street (facing across it), those within Reach of its joint; none of the street's within Reach of the
	// cross road's centre line, none of the cross road's within Reach of the street's.
	auto Look = [&](const FString& Case, const TArray<CSCity::FAirLot>& Air)
	{
		int32 Along = 0;
		int32 Joint = 0;
		int32 Over = 0;
		for (const CSCity::FAirLot& One : Air)
		{
			const bool bStreet = FMath::Abs(One.Block.Front.Y) > 0.9;
			Along += bStreet ? 1 : 0;
			Joint += bStreet && CSCityLotsRoadMapTests_ToOutline(FVector2D(JointX, 0.0), One.Footprint) < Reach ? 1 : 0;
			for (const FVector2D& Corner : One.Footprint) Over += (bStreet ? FMath::Abs(Corner.X - CrossX) : FMath::Abs(Corner.Y)) < Reach ? 1 : 0;
		}
		AddInfo(FString::Printf(TEXT("%s: %d air blocks, %d along the street, %d of them within %.0f cm of its joint"), *Case, Air.Num(), Along, Joint, Reach));
		TestTrue(Case + TEXT(": blocks along the street"), Along >= 8);
		TestTrue(Case + TEXT(": blocks by the street's joint (its other segment no junction)"), Joint >= 2);
		TestEqual(Case + TEXT(": corners within a cross road's half width and the margin"), Over, 0);
	};
	// The map's records along the street (y = 0) and along the cross road: their splines, the street's slots with their keys, every record's
	// spline (the mirror caught up).
	struct FRecords
	{
		TSet<uint64> Street;
		TSet<uint64> Cross;
		TSet<uint64> All;
		TMap<uint32, uint64> StreetKeys;
	};
	auto Records = [&]()
	{
		FRecords Out;
		const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
		if (!Map || !Map->CatchUpMirror()) return Out;
		const CSRoad::FRoadMapMirror& Mirror = Map->GetMirror();
		for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++)
		{
			if ((Mirror.RoadFlags(Slot) & CSRoad::RoadMapFlag::Valid) == 0u) continue;
			FVector K[4];
			Mirror.RoadCurve(Slot, 0u, K);
			const uint64 Group = Mirror.RoadGroup(Slot);
			Out.All.Add(Group);
			if (FMath::Abs(K[0].Y) < 1.0 && FMath::Abs(K[3].Y) < 1.0)
			{
				Out.Street.Add(Group);
				Out.StreetKeys.Add(Slot, Mirror.RoadKeys[int32(Slot)]);
			}
			else if (FMath::Abs(K[0].X - CrossX) < 1.0 && FMath::Abs(K[3].X - CrossX) < 1.0) Out.Cross.Add(Group);
		}
		return Out;
	};
	// A set's one element (0: none, or more than one).
	auto OnlyOf = [](const TSet<uint64>& Set) { return Set.Num() == 1 ? *Set.CreateConstIterator() : uint64(0); };

	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	Look(TEXT("built"), Network->AirLotsForTest());
	const FRecords Was = Records();
	const uint64 StreetGroup = OnlyOf(Was.Street);
	const uint64 CrossGroup = OnlyOf(Was.Cross);
	TestTrue(FString::Printf(TEXT("built: the street's records (%d) of one spline, the cross road's of another"), Was.StreetKeys.Num()),
		Was.StreetKeys.Num() >= 3 && StreetGroup != 0u && CrossGroup != 0u && StreetGroup != CrossGroup);

	// Drawn again by another actor: no road written, every one of the street's retagged.
	Drawn->Destroy();
	if (!TestNotNull(TEXT("street drawn again"), Street(TEXT("CSCityAirBlocksRoadMapGroup_Again")))) return false;
	Network->Rebuild();
	CSCityLotsRoadMapTests_Settle(Network);
	TestEqual(TEXT("drawn again: error"), Network->LastError, FString());
	const FRecords Now = Records();
	const uint64 OldGroup = OnlyOf(Was.Street);
	const uint64 NewGroup = OnlyOf(Now.Street);
	TestTrue(TEXT("drawn again: the street's records of one spline, another"), NewGroup != 0u && OldGroup != 0u && NewGroup != OldGroup && OnlyOf(Now.Cross) == OnlyOf(Was.Cross));
	TestFalse(TEXT("drawn again: no record of the old spline left"), Now.All.Contains(OldGroup));
	TestTrue(FString::Printf(TEXT("drawn again: the street's records (%d) in their slots with their keys (retagged, not written again)"), Now.StreetKeys.Num()),
		Now.StreetKeys.Num() > 0 && Now.StreetKeys.OrderIndependentCompareEqual(Was.StreetKeys));
	Look(TEXT("drawn again"), Network->AirLotsForTest());
	return true;
}

#endif
