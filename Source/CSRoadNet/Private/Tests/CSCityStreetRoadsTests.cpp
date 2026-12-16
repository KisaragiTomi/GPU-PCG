// CityEditGpu wave 13 S, C13 (Saved/CityEditGpu_Wave13/S/C13/design.md 6.1): what a road network's city streets lay out along its roads,
// held to a golden. C13 moves the streets' road input from the lines the CPU samples (ACSRoadNetworkActor::UpdateStreets) to the GPU's road
// map; the plots must stay where they were. The golden, Tests/Data/StreetRoadsCpuGolden.json, is what the CPU's input gave, captured before
// the move with CSCity.Test.WriteStreetRoadsGolden 1. City.StreetRoadsGolden reads only what is there before and after the move (the
// network's Rebuild, its counts and error; a street's PlotCorners, Plots, NumBuildings, NumAirBlocks and Status), so that one test captures
// the golden and holds the move to it. The tests after it (design 6.1, 7.12) hold the rest of the move, with its test hooks: when the streets
// are laid out (City.StreetRoadsWait), bridges and tunnels (City.StreetRoadsBridgeTunnel), the air blocks' roads (City.StreetRoadsAirInputs),
// every road taken away (City.StreetRoadsNoRoad), and a whole build's plots waiting for a spline's flags (City.LotsWaitForSplineFlags).
//
// The scenes (every actor named: a plot's id comes from its street's name, a road's group from its actor's), each built and settled:
//  - lined road, in tiles: a street along a main road from 60 to 580 m, both sides, an air block over it wherever one fits; by it a small
//    road across (it claims the corners), a small road bending about 25 m round behind the north plots (its claim cuts into them), another
//    bending as round nearer the south plots (its points keep their fronts off along the bend), a small road at 45 degrees ending in the
//    south plots, a main road 10 m up behind the south plots (it keeps them off all the same: the user's ruling of 12-03), a garage's
//    driveway across the north plots (a road of no plots: it keeps them off and claims none), a dead end of "Alley 2m" in the north plots
//    (a setback of its own, no plots; left out with a warning when the prefab is not there), and a street of its own spline across the
//    main road (it gives way to the first street's plots, and the road claims from it);
//  - turned network, in tiles: the network 1.8 km out and turned 31.7 degrees, a street along its main road with air blocks, a small road
//    across and one bending behind its south plots;
//  - whole build: a street along a main road with air blocks, a small road across and a garage's driveway, the network built whole.
// No tunnel: no test of the suite builds one from splines (those of the road map write their tunnels' rows themselves), and the streets'
// road input takes a tunnel as it takes a bridge, by neither flag (design 3.5): the bridge stands for both.
//
// Against the golden: the same inputs, else nothing is compared and a new golden is asked for (what the plots follow that C13 does not
// change: the default kit's least building, the prefabs' widths, the network's plot setback, whether "Alley 2m" is there); the same
// streets, each with the same status and buildings, its plots in the same order (by id: their lines' slots, as "R3") with the same storeys,
// sizes within a step of the 0.1 m they are printed to and every corner within a centimetre; air blocks within one (the road map's 2 cm
// chords against the CPU's 2 cm stretches move a block's clearance by up to 4 cm, design 3.6). Either way, written or compared: each
// street has plots, a building on each; none overlaps another, of its street or another; none comes within a road's half width of its
// centre line.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Containers/Ticker.h"
#include "CSCityBuildingActor.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityLayout.h"
#include "CSCityLotsCoupledPin.h"
#include "CSCityLotsLayoutGpu.h"
#include "CSCityLotsUnpaintedPin.h"
#include "CSCityStreetActor.h"
#include "CSCityStreetLotsGpu.h"
#include "CSMeshWrite.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadSplineNetwork.h"
#include "CSRoadTestUtils.h"
#include "Dom/JsonObject.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "Hash/xxhash.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
// For the tests only: 1 has City.StreetRoadsGolden write what the streets laid out to Saved/CSCityTests/StreetRoadsCpuGolden.json in the
// golden's format, and compare with what it wrote (the file's round trip) instead of the golden; looked over, it is copied to
// Tests/Data/StreetRoadsCpuGolden.json (S/C13/stepA.md).
TAutoConsoleVariable<int32> CVarCSCityStreetRoadsTestsWriteGolden(TEXT("CSCity.Test.WriteStreetRoadsGolden"), 0,
	TEXT("Tests only. 1: City.StreetRoadsGolden writes what the streets laid out to Saved/CSCityTests/StreetRoadsCpuGolden.json and compares ")
	TEXT("with that instead of the golden (Source/CSRoadNet/Private/Tests/Data/StreetRoadsCpuGolden.json)."));

// How near the golden a street must come: every corner (cm), the sizes its plots' lines print (m: a step of their %.1f), its air blocks.
constexpr double CSCityStreetRoadsTests_CornerSlack = 1.0;
constexpr double CSCityStreetRoadsTests_SizeSlack = 0.1 + 1e-6;
constexpr int32 CSCityStreetRoadsTests_AirSlack = 1;
// Errors told at most, a street or a scene.
constexpr int32 CSCityStreetRoadsTests_Told = 6;

// What a street laid out: its scene, name and status, its buildings and air blocks, and its plots in its order (by id) as their lines and
// corners (world cm, counter-clockwise).
struct FCSCityStreetRoadsTests_Street
{
	FString Case;
	FString Name;
	FString Status;
	int32 Buildings = 0;
	int32 Air = 0;
	TArray<FString> Lines;
	TArray<CSCity::FPolygon> Corners;
};

// What the plots follow that C13 leaves as it is: the default kit's least building (cm), the network's plot setback (cm), the widths of the
// prefabs the scenes use (cm), whether "Alley 2m" is there.
struct FCSCityStreetRoadsTests_Inputs
{
	double Least = 0.0;
	double Setback = 0.0;
	TArray<TPair<FString, double>> Widths;
	bool bCustom = false;
};

// A road's centre line (world cm, a point about every 50 cm) and half its width (cm): no plot comes nearer.
struct FCSCityStreetRoadsTests_Centre
{
	FString Name;
	TArray<FVector2D> Points;
	double HalfWidth = 0.0;
};

// A street's plots (as ACSCityStreetActor has them, in metres) and seed; bAir: an air block over every slot one fits (CSCityAirLots.h).
struct FCSCityStreetRoadsTests_Plots
{
	float Frontage = 16.0f;
	float Gap = 2.0f;
	float Setback = 3.0f;
	float MinDepth = 12.0f;
	float MaxDepth = 18.0f;
	int32 Seed = 7;
	bool bAir = true;
};

// An actor of the name given, labelled so (a street's status names the road it follows by its label).
template <class T>
T* CSCityStreetRoadsTests_Spawn(FAutomationTestBase& Test, UWorld* World, const TCHAR* Name, const FTransform& Transform = FTransform::Identity)
{
	FActorSpawnParameters Params;
	Params.Name = FName(Name);
	Params.NameMode = FActorSpawnParameters::ESpawnActorNameMode::Required_ErrorAndReturnNull;
	Params.InitialActorLabel = Name;
	T* Actor = World ? World->SpawnActor<T>(T::StaticClass(), Transform, Params) : nullptr;
	Test.TestNotNull(FString::Printf(TEXT("%s spawned"), Name), Actor);
	return Actor;
}

// A new editor map and a road network in it at Transform, built in tiles (bTiles) or whole: no Nanite baked, every tile written in the
// build, never held back for video memory, no batch buildings (the streets lay out before them and never read them).
ACSRoadNetworkActor* CSCityStreetRoadsTests_Network(FAutomationTestBase& Test, const TCHAR* Name, bool bTiles, const FTransform& Transform)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("editor world"), World)) return nullptr;
	ACSRoadNetworkActor* Network = CSCityStreetRoadsTests_Spawn<ACSRoadNetworkActor>(Test, World, Name, Transform);
	if (!Network) return nullptr;
	Network->bLocalUpdate = bTiles;
	Network->bBakeNanite = false;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->bBatchBuildings = false;
	return Network;
}

// A road of Prefab under the network through Points (the network's space): straight between them or, bCurved, a curve through them.
ACSRoadSplineActor* CSCityStreetRoadsTests_Road(FAutomationTestBase& Test, ACSRoadNetworkActor* Network, const TCHAR* Name, const TCHAR* Prefab, const TArray<FVector>& Points,
	bool bCurved = false)
{
	ACSRoadSplineActor* Road = CSCityStreetRoadsTests_Spawn<ACSRoadSplineActor>(Test, Network->GetWorld(), Name);
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = Prefab;
	Road->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::Local);
	for (int32 I = 0; I < Points.Num(); I++) Road->Spline->SetSplinePointType(I, bCurved ? ESplinePointType::Curve : ESplinePointType::Linear, I + 1 == Points.Num());
	return Road;
}

// A street named Name, its plots as Plots has them, every plot built on (no vacancy), its buildings at the street's height (a test map has
// no ground to trace).
ACSCityStreetActor* CSCityStreetRoadsTests_Street(FAutomationTestBase& Test, UWorld* World, const TCHAR* Name, const FCSCityStreetRoadsTests_Plots& Plots)
{
	ACSCityStreetActor* Street = CSCityStreetRoadsTests_Spawn<ACSCityStreetActor>(Test, World, Name);
	if (!Street) return nullptr;
	Street->bOnGround = false;
	Street->Vacancy = 0.0f;
	Street->Frontage = Plots.Frontage;
	Street->Gap = Plots.Gap;
	Street->Setback = Plots.Setback;
	Street->MinDepth = Plots.MinDepth;
	Street->MaxDepth = Plots.MaxDepth;
	Street->Seed = Plots.Seed;
	Street->AirBlocks.bEnabled = Plots.bAir;
	Street->AirBlocks.Chance = 1.0f;
	return Street;
}

// Such a street hung under Road, lining it from From to To (m).
ACSCityStreetActor* CSCityStreetRoadsTests_Along(FAutomationTestBase& Test, ACSRoadSplineActor* Road, const TCHAR* Name, const FCSCityStreetRoadsTests_Plots& Plots, float From, float To)
{
	ACSCityStreetActor* Street = Road ? CSCityStreetRoadsTests_Street(Test, Road->GetWorld(), Name, Plots) : nullptr;
	if (!Street) return nullptr;
	Street->AttachToActor(Road, FAttachmentTransformRules::KeepRelativeTransform);
	Street->bFollowRoad = true;
	Street->FollowFrom = From;
	Street->FollowTo = To;
	Street->Rebuild();
	return Street;
}

// Such a street of its own spline from A to B (world), Width (m) wide.
ACSCityStreetActor* CSCityStreetRoadsTests_Own(FAutomationTestBase& Test, UWorld* World, const TCHAR* Name, const FCSCityStreetRoadsTests_Plots& Plots, const FVector& A, const FVector& B,
	float Width)
{
	ACSCityStreetActor* Street = CSCityStreetRoadsTests_Street(Test, World, Name, Plots);
	if (!Street) return nullptr;
	Street->bFollowRoad = false;
	Street->StreetWidth = Width;
	Street->Street->SetSplinePoints({ A, B }, ESplineCoordinateSpace::World);
	Street->Rebuild();
	return Street;
}

// A building of the default 20 x 14 m footprint at Location with a garage on its -Y side (the default, facing -Y): the network joins it to
// the main road in front of it with a driveway, a road of no plots.
ACSCityBuildingActor* CSCityStreetRoadsTests_House(FAutomationTestBase& Test, UWorld* World, const TCHAR* Name, const FVector& Location)
{
	ACSCityBuildingActor* House = CSCityStreetRoadsTests_Spawn<ACSCityBuildingActor>(Test, World, Name, FTransform(Location));
	if (!House) return nullptr;
	House->bHasGarage = true;
	House->GarageReach = 70.0f;
	House->Rebuild();
	return House;
}

// Whether a build, an update asked for, a ground scan, the plots (those held for the road map too) or the writes are still on their way.
bool CSCityStreetRoadsTests_Busy(const ACSRoadNetworkActor* Network)
{
	return Network->IsBuilding() || Network->IsUpdatePending() || Network->IsGroundScanPendingForTest() || Network->IsLotsPendingForTest() || CSMeshWrite::MeshWritesInFlight() > 0;
}

// Builds the network as an edit's build does, then ticks it as the editor would (a few frames at least: what waits a frame for the road map
// to be written is let go a frame or two later) until nothing is on its way: the streets' plots as they stay.
void CSCityStreetRoadsTests_Build(ACSRoadNetworkActor* Network)
{
	Network->Rebuild();
	for (int32 Frame = 0; Frame < 3000 && (Frame < 8 || CSCityStreetRoadsTests_Busy(Network)); Frame++)
	{
		Network->Tick(0.0f);
		FTSTicker::GetCoreTicker().Tick(0.0f);
		FlushRenderingCommands();
		FPlatformProcess::Sleep(0.002f);
	}
	CSMeshWrite::LandMeshWrites();
}

// What a street laid out (Street null: nothing).
FCSCityStreetRoadsTests_Street CSCityStreetRoadsTests_Take(const TCHAR* Case, const ACSCityStreetActor* Street)
{
	FCSCityStreetRoadsTests_Street Out;
	Out.Case = Case;
	if (!Street) return Out;
	Out.Name = Street->GetName();
	Out.Status = Street->Status;
	Out.Buildings = Street->NumBuildings;
	Out.Air = Street->NumAirBlocks;
	Out.Lines = Street->Plots;
	Out.Corners = Street->PlotCorners();
	return Out;
}

// A spline road's centre line (its spline: the network builds the road on it) and half its prefab's width.
FCSCityStreetRoadsTests_Centre CSCityStreetRoadsTests_CentreOf(const ACSRoadNetworkActor* Network, const ACSRoadSplineActor& Road)
{
	FCSCityStreetRoadsTests_Centre Out;
	Out.Name = Road.GetName();
	Out.HalfWidth = ACSRoadNetworkActor::RoadWidth(Network, Road.Spline->Prefab) * 0.5;
	const float Length = Road.Spline->GetSplineLength();
	const int32 Steps = FMath::Max(1, FMath::CeilToInt32(Length / 50.0f));
	for (int32 S = 0; S <= Steps; S++) Out.Points.Add(FVector2D(Road.Spline->GetLocationAtDistanceAlongSpline(Length * float(S) / float(Steps), ESplineCoordinateSpace::World)));
	return Out;
}

// The garages' driveways (the roads of no plots the network derives) as centre lines: from the last build's splines, which a build in tiles
// keeps (a whole build none).
void CSCityStreetRoadsTests_Driveways(const ACSRoadNetworkActor* Network, TArray<FCSCityStreetRoadsTests_Centre>& Out)
{
	const TArray<CSRoad::FSplineRoad>* Splines = Network->SplinesForTest();
	if (!Splines) return;
	const FTransform NetworkToWorld = Network->GetActorTransform();
	for (const CSRoad::FSplineRoad& Spline : *Splines)
	{
		const int32 Count = Spline.Points.Num();
		if (Spline.bPlots || Count < 2 || Spline.Arrive.Num() != Count || Spline.Leave.Num() != Count) continue;
		FCSCityStreetRoadsTests_Centre& Way = Out.AddDefaulted_GetRef();
		Way.Name = Spline.Name;
		Way.HalfWidth = ACSRoadNetworkActor::RoadWidth(Network, Spline.Prefab) * 0.5;
		for (int32 I = 0; I + 1 < Count; I++)
		{
			const CSRoad::FCSRoadSplineNetwork_Curve Curve = CSRoad::CSRoadSplineNetwork_Segment(Spline, I);
			for (int32 K = I == 0 ? 0 : 1; K <= 128; K++) Way.Points.Add(FVector2D(NetworkToWorld.TransformPosition(CSRoadNetworkActor_ToUnreal(Curve.Position(K / 128.0)))));
		}
	}
}

// How near segment AB comes to segment CD (0: they cross).
double CSCityStreetRoadsTests_Apart(const FVector2D& A, const FVector2D& B, const FVector2D& C, const FVector2D& D)
{
	auto Cross = [](const FVector2D& U, const FVector2D& V) { return U.X * V.Y - U.Y * V.X; };
	const double C1 = Cross(B - A, C - A);
	const double C2 = Cross(B - A, D - A);
	const double C3 = Cross(D - C, A - C);
	const double C4 = Cross(D - C, B - C);
	if (((C1 > 0.0 && C2 < 0.0) || (C1 < 0.0 && C2 > 0.0)) && ((C3 > 0.0 && C4 < 0.0) || (C3 < 0.0 && C4 > 0.0))) return 0.0;
	const double FromAB = FMath::Min(FVector2D::Distance(A, FMath::ClosestPointOnSegment2D(A, C, D)), FVector2D::Distance(B, FMath::ClosestPointOnSegment2D(B, C, D)));
	const double FromCD = FMath::Min(FVector2D::Distance(C, FMath::ClosestPointOnSegment2D(C, A, B)), FVector2D::Distance(D, FMath::ClosestPointOnSegment2D(D, A, B)));
	return FMath::Min(FromAB, FromCD);
}

// How near a road's centre line comes to a plot (0: it runs into it). Only the stretches that may come within its half width are looked at.
double CSCityStreetRoadsTests_Nearest(const FCSCityStreetRoadsTests_Centre& Road, const CSCity::FPolygon& Plot)
{
	double Nearest = TNumericLimits<double>::Max();
	if (Plot.Num() < 3) return Nearest;
	const FBox2D Near = FBox2D(Plot).ExpandBy(Road.HalfWidth + 100.0);
	for (int32 I = 0; I < Road.Points.Num(); I++)
	{
		const FVector2D& P = Road.Points[I];
		const FVector2D& Q = Road.Points[FMath::Min(I + 1, Road.Points.Num() - 1)];
		if (!Near.IsInside(P) && !Near.IsInside(Q)) continue;
		if (CSCity::Contains(Plot, P)) return 0.0;
		for (int32 K = 0; K < Plot.Num(); K++) Nearest = FMath::Min(Nearest, CSCityStreetRoadsTests_Apart(P, Q, Plot[K], Plot[(K + 1) % Plot.Num()]));
	}
	return Nearest;
}

// What every scene shows, written or compared: each street's plots (four or more), a line and a building each; no plot overlapping another,
// of its street or another (a centimetre in from their sides); none nearer a road's centre line than half its width (a centimetre spare).
void CSCityStreetRoadsTests_Sane(FAutomationTestBase& Test, const TCHAR* Case, const TArray<FCSCityStreetRoadsTests_Street>& Streets, const TArray<FCSCityStreetRoadsTests_Centre>& Roads)
{
	struct FPlot
	{
		const FCSCityStreetRoadsTests_Street* Street = nullptr;
		int32 Index = 0;
		CSCity::FPolygon Inner;
		FBox2D Box = FBox2D(ForceInit);
	};
	TArray<FPlot> Plots;
	for (const FCSCityStreetRoadsTests_Street& Street : Streets)
	{
		const FString Who = Street.Case + TEXT(", ") + Street.Name;
		Test.TestTrue(FString::Printf(TEXT("%s: plots (%d)"), *Who, Street.Corners.Num()), Street.Corners.Num() >= 4);
		Test.TestEqual(Who + TEXT(": a line a plot"), Street.Lines.Num(), Street.Corners.Num());
		Test.TestEqual(Who + TEXT(": a building a plot"), Street.Buildings, Street.Corners.Num());
		for (int32 I = 0; I < Street.Corners.Num(); I++)
		{
			FPlot& Plot = Plots.AddDefaulted_GetRef();
			Plot.Street = &Street;
			Plot.Index = I;
			Plot.Inner = CSCity::Grow(Street.Corners[I], -1.0);
			Plot.Box = FBox2D(Street.Corners[I]);
		}
	}
	auto Say = [](const FPlot& Plot)
	{
		const FString Line = Plot.Street->Lines.IsValidIndex(Plot.Index) ? Plot.Street->Lines[Plot.Index] : FString();
		return FString::Printf(TEXT("%s's plot %d (\"%s\") at (%.0f, %.0f)"), *Plot.Street->Name, Plot.Index, *Line, Plot.Box.GetCenter().X, Plot.Box.GetCenter().Y);
	};
	int32 Overlaps = 0;
	for (int32 I = 0; I < Plots.Num(); I++)
	{
		for (int32 J = I + 1; J < Plots.Num(); J++)
		{
			if (!Plots[I].Box.Intersect(Plots[J].Box) || !CSCity::Overlap(Plots[I].Inner, Plots[J].Inner)) continue;
			if (Overlaps++ < CSCityStreetRoadsTests_Told) Test.AddError(FString::Printf(TEXT("%s: %s overlaps %s"), Case, *Say(Plots[I]), *Say(Plots[J])));
		}
	}
	Test.TestEqual(FString(Case) + TEXT(": plots overlapping another"), Overlaps, 0);
	int32 Near = 0;
	for (const FCSCityStreetRoadsTests_Centre& Road : Roads)
	{
		for (const FPlot& Plot : Plots)
		{
			const double Apart = CSCityStreetRoadsTests_Nearest(Road, Plot.Street->Corners[Plot.Index]);
			if (Apart >= Road.HalfWidth - 1.0) continue;
			if (Near++ < CSCityStreetRoadsTests_Told) Test.AddError(FString::Printf(TEXT("%s: %s %.1f cm from %s's centre line, half its width %.1f cm"), Case, *Say(Plot), Apart, *Road.Name, Road.HalfWidth));
		}
	}
	Test.TestEqual(FString(Case) + TEXT(": plots within a road's half width of its centre line"), Near, 0);
}

// The first scene (lined road, at the top of this file): its streets into Out, what the scenes share into Inputs. False: not set up.
bool CSCityStreetRoadsTests_Lined(FAutomationTestBase& Test, FCSCityStreetRoadsTests_Inputs& Inputs, TArray<FCSCityStreetRoadsTests_Street>& Out)
{
	const TCHAR* Case = TEXT("lined road");
	ACSRoadNetworkActor* Network = CSCityStreetRoadsTests_Network(Test, TEXT("GoldenNetwork"), true, FTransform::Identity);
	if (!Network) return false;
	UWorld* World = Network->GetWorld();
	const double Medium = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Medium Road"));
	const double Small = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road"));
	const double Alley = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Alley"));
	if (!Test.TestTrue(FString::Printf(TEXT("the prefabs' widths (%.0f, %.0f, %.0f cm)"), Medium, Small, Alley), Medium > 0.0 && Small > 0.0 && Alley > 0.0)) return false;
	Inputs.Setback = double(Network->Lots.Setback) * 100.0;
	Inputs.bCustom = ACSRoadNetworkActor::RoadPrefabNames(Network).Contains(TEXT("Alley 2m"));
	Inputs.Widths.Reset();
	Inputs.Widths.Emplace(TEXT("Medium Road"), Medium);
	Inputs.Widths.Emplace(TEXT("Small Road"), Small);
	Inputs.Widths.Emplace(TEXT("Alley"), Alley);
	if (Inputs.bCustom) Inputs.Widths.Emplace(TEXT("Alley 2m"), ACSRoadNetworkActor::RoadWidth(Network, TEXT("Alley 2m")));
	else Test.AddWarning(TEXT("no \"Alley 2m\" among the prefabs (Data/CustomRoads.json): a road with a plot setback of its own not covered"));

	// The street's plots' fronts (its setback past the main road's edge); how far a road claims plots off (half its width and the network's
	// plot setback: a CS2 prefab sets none of its own) and how far its points keep their fronts off (half its width and half that setback).
	// The roads by the street are placed from these, a few odd centimetres over whole ones, so that no claim or clearance falls on a plot's
	// front, back or end.
	FCSCityStreetRoadsTests_Plots Lined;
	const double Front = Medium * 0.5 + double(Lined.Setback) * 100.0;
	const double ClaimSmall = Small * 0.5 + Inputs.Setback;
	const double ClaimMedium = Medium * 0.5 + Inputs.Setback;
	const double ClearSmall = Small * 0.5 + Inputs.Setback * 0.5;
	ACSRoadSplineActor* Main = CSCityStreetRoadsTests_Road(Test, Network, TEXT("GoldenMain"), TEXT("Medium Road"), { FVector(-32000.0, 0.0, 0.0), FVector(32000.0, 0.0, 0.0) });
	ACSRoadSplineActor* Cross = CSCityStreetRoadsTests_Road(Test, Network, TEXT("GoldenCross"), TEXT("Small Road"), { FVector(-21337.0, -7000.0, 0.0), FVector(-21337.0, 7000.0, 0.0) });
	// Its claim's edge 11.37 m behind the north fronts at its lowest and past their backs at its ends: the plots under it run back to it.
	// It turns about 25 m round there: a curve through three points, its middle tangent level and its ends' along the chords (the spline's
	// own tangents), half chord H and rise S, bends H^2 / 4S round at its lowest.
	const double Bend = Front + 1137.0 + ClaimSmall;
	ACSRoadSplineActor* Bent = CSCityStreetRoadsTests_Road(Test, Network, TEXT("GoldenBend"), TEXT("Small Road"),
		{ FVector(-16163.0, Bend + 900.0, 0.0), FVector(-13163.0, Bend, 0.0), FVector(-10163.0, Bend + 900.0, 0.0) }, true);
	// As that one, behind the south plots and nearer: its points keep the fronts off to 3.37 m behind them at its lowest, well into the band
	// along the fronts where a road's points take the street's frontage (a plot's least depth, half the street's MinDepth at least), so that
	// where along the bend its points stop taking frontage, and so where the plots by it end, follows its points.
	const double Dip = -(Front + 337.0 + ClearSmall);
	ACSRoadSplineActor* Dipped = CSCityStreetRoadsTests_Road(Test, Network, TEXT("GoldenDip"), TEXT("Small Road"),
		{ FVector(-19163.0, Dip - 900.0, 0.0), FVector(-16163.0, Dip, 0.0), FVector(-13163.0, Dip - 900.0, 0.0) }, true);
	// Its end 5.37 m behind the south fronts.
	const FVector SlantEnd(-6421.0, -(Front + 537.0), 0.0);
	ACSRoadSplineActor* Slant = CSCityStreetRoadsTests_Road(Test, Network, TEXT("GoldenSlant"), TEXT("Small Road"), { SlantEnd - FVector(5000.0, 5000.0, 0.0), SlantEnd });
	// Its claim's edge 15.37 m behind the south fronts: the plots by it kept shallower.
	const double Raised = -(Front + 1537.0 + ClaimMedium);
	ACSRoadSplineActor* Bridge = CSCityStreetRoadsTests_Road(Test, Network, TEXT("GoldenRaised"), TEXT("Medium Road"),
		{ FVector(-2000.0, Raised, 0.0), FVector(2000.0, Raised, 0.0), FVector(10000.0, Raised, 0.0), FVector(14000.0, Raised, 0.0) });
	UCSRoadSplineMetadata* Meta = Bridge ? Bridge->Spline->RoadMetadata.Get() : nullptr;
	if (!Test.TestTrue(TEXT("the elevated road's points"), Meta && Meta->Points.Num() == 4)) return false;
	// 10 m up between its middle points (CSRoadMapUpdateTests' City.RoadMapDeck: elevated, twice CS2's limit).
	Meta->Points[1].bSegmentElevation = true;
	Meta->Points[1].SegmentElevation = FVector2D(10.0, 10.0);
	// Its door 28.37 m behind the north fronts.
	ACSCityBuildingActor* House = CSCityStreetRoadsTests_House(Test, World, TEXT("GoldenHouse"), FVector(4729.0, Front + 3537.0, 0.0));
	// Its end 4.37 m behind the north fronts.
	ACSRoadSplineActor* Lane = Inputs.bCustom ? CSCityStreetRoadsTests_Road(Test, Network, TEXT("GoldenLane"), TEXT("Alley 2m"), { FVector(12391.0, Front + 6000.0, 0.0), FVector(12391.0, Front + 437.0, 0.0) }) : nullptr;
	ACSCityStreetActor* First = CSCityStreetRoadsTests_Along(Test, Main, TEXT("GoldenStreetA"), Lined, 60.0f, 580.0f);
	FCSCityStreetRoadsTests_Plots Own;
	Own.Frontage = 13.0f;
	Own.Gap = 1.5f;
	Own.Setback = 2.5f;
	Own.MinDepth = 10.0f;
	Own.MaxDepth = 14.0f;
	Own.Seed = 11;
	ACSCityStreetActor* Second = CSCityStreetRoadsTests_Own(Test, World, TEXT("GoldenStreetB"), Own, FVector(19937.0, -9000.0, 0.0), FVector(19937.0, 9000.0, 0.0), 7.3f);
	TArray<const ACSRoadSplineActor*> Roads = { Main, Cross, Bent, Dipped, Slant, Bridge };
	if (Inputs.bCustom) Roads.Add(Lane);
	if (Roads.Contains(nullptr) || !House || !First || !Second) return false;

	CSCityStreetRoadsTests_Build(Network);
	Test.TestEqual(FString(Case) + TEXT(": error"), Network->LastError, FString());
	Test.TestEqual(FString(Case) + TEXT(": streets"), Network->NumStreets, 2);
	Test.TestEqual(FString(Case) + TEXT(": the garage joined"), Network->NumJoinedGarages, 1);
	const TArray<FCSCityStreetRoadsTests_Street> Streets = { CSCityStreetRoadsTests_Take(Case, First), CSCityStreetRoadsTests_Take(Case, Second) };
	TArray<FCSCityStreetRoadsTests_Centre> Centres;
	for (const ACSRoadSplineActor* Road : Roads) Centres.Add(CSCityStreetRoadsTests_CentreOf(Network, *Road));
	const int32 Drawn = Centres.Num();
	CSCityStreetRoadsTests_Driveways(Network, Centres);
	Test.TestEqual(FString(Case) + TEXT(": the driveway's centre line"), Centres.Num() - Drawn, 1);
	CSCityStreetRoadsTests_Sane(Test, Case, Streets, Centres);
	Out.Append(Streets);
	return true;
}

// The second scene (turned network, at the top of this file): its street into Out.
bool CSCityStreetRoadsTests_Turned(FAutomationTestBase& Test, TArray<FCSCityStreetRoadsTests_Street>& Out)
{
	const TCHAR* Case = TEXT("turned network");
	ACSRoadNetworkActor* Network = CSCityStreetRoadsTests_Network(Test, TEXT("TurnedNetwork"), true, FTransform(FRotator(0.0, 31.7, 0.0), FVector(153731.0, -87313.0, 0.0)));
	if (!Network) return false;
	FCSCityStreetRoadsTests_Plots Turned;
	Turned.Frontage = 15.0f;
	Turned.MinDepth = 11.0f;
	Turned.MaxDepth = 17.0f;
	Turned.Seed = 5;
	const double Front = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Medium Road")) * 0.5 + double(Turned.Setback) * 100.0;
	const double ClaimSmall = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5 + double(Network->Lots.Setback) * 100.0;
	ACSRoadSplineActor* Main = CSCityStreetRoadsTests_Road(Test, Network, TEXT("TurnedMain"), TEXT("Medium Road"), { FVector(-12000.0, 0.0, 0.0), FVector(12000.0, 0.0, 0.0) });
	ACSRoadSplineActor* Cross = CSCityStreetRoadsTests_Road(Test, Network, TEXT("TurnedCross"), TEXT("Small Road"), { FVector(2137.0, -7000.0, 0.0), FVector(2137.0, 7000.0, 0.0) });
	// As the first scene's bend, behind the south plots.
	const double Bend = -(Front + 1137.0 + ClaimSmall);
	ACSRoadSplineActor* Bent = CSCityStreetRoadsTests_Road(Test, Network, TEXT("TurnedBend"), TEXT("Small Road"),
		{ FVector(-9163.0, Bend - 900.0, 0.0), FVector(-6163.0, Bend, 0.0), FVector(-3163.0, Bend - 900.0, 0.0) }, true);
	ACSCityStreetActor* Street = CSCityStreetRoadsTests_Along(Test, Main, TEXT("TurnedStreet"), Turned, 30.0f, 210.0f);
	const TArray<const ACSRoadSplineActor*> Roads = { Main, Cross, Bent };
	if (Roads.Contains(nullptr) || !Street) return false;

	CSCityStreetRoadsTests_Build(Network);
	Test.TestEqual(FString(Case) + TEXT(": error"), Network->LastError, FString());
	Test.TestEqual(FString(Case) + TEXT(": streets"), Network->NumStreets, 1);
	const TArray<FCSCityStreetRoadsTests_Street> Streets = { CSCityStreetRoadsTests_Take(Case, Street) };
	TArray<FCSCityStreetRoadsTests_Centre> Centres;
	for (const ACSRoadSplineActor* Road : Roads) Centres.Add(CSCityStreetRoadsTests_CentreOf(Network, *Road));
	CSCityStreetRoadsTests_Sane(Test, Case, Streets, Centres);
	Out.Append(Streets);
	return true;
}

// The third scene (whole build, at the top of this file): its street into Out.
bool CSCityStreetRoadsTests_Whole(FAutomationTestBase& Test, TArray<FCSCityStreetRoadsTests_Street>& Out)
{
	const TCHAR* Case = TEXT("whole build");
	ACSRoadNetworkActor* Network = CSCityStreetRoadsTests_Network(Test, TEXT("WholeNetwork"), false, FTransform::Identity);
	if (!Network) return false;
	FCSCityStreetRoadsTests_Plots Whole;
	Whole.Seed = 5;
	const double Front = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Medium Road")) * 0.5 + double(Whole.Setback) * 100.0;
	ACSRoadSplineActor* Main = CSCityStreetRoadsTests_Road(Test, Network, TEXT("WholeMain"), TEXT("Medium Road"), { FVector(-12000.0, 0.0, 0.0), FVector(12000.0, 0.0, 0.0) });
	ACSRoadSplineActor* Cross = CSCityStreetRoadsTests_Road(Test, Network, TEXT("WholeCross"), TEXT("Small Road"), { FVector(2137.0, -7000.0, 0.0), FVector(2137.0, 7000.0, 0.0) });
	ACSCityBuildingActor* House = CSCityStreetRoadsTests_House(Test, Network->GetWorld(), TEXT("WholeHouse"), FVector(-5263.0, Front + 3537.0, 0.0));
	ACSCityStreetActor* Street = CSCityStreetRoadsTests_Along(Test, Main, TEXT("WholeStreet"), Whole, 30.0f, 210.0f);
	const TArray<const ACSRoadSplineActor*> Roads = { Main, Cross };
	if (Roads.Contains(nullptr) || !House || !Street) return false;

	CSCityStreetRoadsTests_Build(Network);
	Test.TestEqual(FString(Case) + TEXT(": error"), Network->LastError, FString());
	Test.TestEqual(FString(Case) + TEXT(": streets"), Network->NumStreets, 1);
	Test.TestEqual(FString(Case) + TEXT(": the garage joined"), Network->NumJoinedGarages, 1);
	const TArray<FCSCityStreetRoadsTests_Street> Streets = { CSCityStreetRoadsTests_Take(Case, Street) };
	TArray<FCSCityStreetRoadsTests_Centre> Centres;
	for (const ACSRoadSplineActor* Road : Roads) Centres.Add(CSCityStreetRoadsTests_CentreOf(Network, *Road));
	CSCityStreetRoadsTests_Sane(Test, Case, Streets, Centres);
	Out.Append(Streets);
	return true;
}

// Text as a JSON string.
FString CSCityStreetRoadsTests_Quote(const FString& Text)
{
	return TEXT("\"") + Text.Replace(TEXT("\\"), TEXT("\\\\")).Replace(TEXT("\""), TEXT("\\\"")) + TEXT("\"");
}

// The golden as this file writes and reads it (tabs, a plot a line, numbers %.17g, LF, as LotsLayoutCpuGolden.json): the inputs, then the
// streets in the scenes' order, each one's plots in its order.
FString CSCityStreetRoadsTests_Json(const FCSCityStreetRoadsTests_Inputs& Inputs, const TArray<FCSCityStreetRoadsTests_Street>& Streets)
{
	auto Number = [](double Value) { return FString::Printf(TEXT("%.17g"), Value); };
	FString Widths;
	for (int32 I = 0; I < Inputs.Widths.Num(); I++) Widths += FString::Printf(TEXT("%s%s: %s"), I > 0 ? TEXT(", ") : TEXT(""), *CSCityStreetRoadsTests_Quote(Inputs.Widths[I].Key), *Number(Inputs.Widths[I].Value));
	FString Json = FString::Printf(TEXT("{\n\t\"inputs\": { \"least\": %s, \"setback\": %s, \"custom\": %s, \"widths\": { %s } },\n\t\"streets\": [\n"), *Number(Inputs.Least),
		*Number(Inputs.Setback), Inputs.bCustom ? TEXT("true") : TEXT("false"), *Widths);
	for (int32 S = 0; S < Streets.Num(); S++)
	{
		const FCSCityStreetRoadsTests_Street& Street = Streets[S];
		Json += FString::Printf(TEXT("\t\t{ \"case\": %s, \"name\": %s, \"status\": %s, \"buildings\": %d, \"air\": %d, \"plots\": [\n"), *CSCityStreetRoadsTests_Quote(Street.Case),
			*CSCityStreetRoadsTests_Quote(Street.Name), *CSCityStreetRoadsTests_Quote(Street.Status), Street.Buildings, Street.Air);
		for (int32 P = 0; P < Street.Corners.Num(); P++)
		{
			FString Corners;
			for (int32 K = 0; K < Street.Corners[P].Num(); K++) Corners += FString::Printf(TEXT("%s%s, %s"), K > 0 ? TEXT(", ") : TEXT(""), *Number(Street.Corners[P][K].X), *Number(Street.Corners[P][K].Y));
			const FString Line = Street.Lines.IsValidIndex(P) ? Street.Lines[P] : FString();
			Json += FString::Printf(TEXT("\t\t\t{ \"line\": %s, \"corners\": [%s] }%s\n"), *CSCityStreetRoadsTests_Quote(Line), *Corners, P + 1 < Street.Corners.Num() ? TEXT(",") : TEXT(""));
		}
		Json += FString::Printf(TEXT("\t\t] }%s\n"), S + 1 < Streets.Num() ? TEXT(",") : TEXT(""));
	}
	Json += TEXT("\t]\n}\n");
	return Json;
}

// The golden at Path read back: false, and why, when it cannot be.
bool CSCityStreetRoadsTests_Read(const FString& Path, FCSCityStreetRoadsTests_Inputs& OutInputs, TArray<FCSCityStreetRoadsTests_Street>& OutStreets, FString& OutWhy)
{
	const TSharedPtr<FJsonObject> Root = Path.IsEmpty() ? nullptr : CSRoadTest::LoadJson(Path);
	const TSharedPtr<FJsonObject>* Inputs = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* Streets = nullptr;
	if (!Root.IsValid() || !Root->TryGetObjectField(TEXT("inputs"), Inputs) || !Root->TryGetArrayField(TEXT("streets"), Streets))
	{
		OutWhy = FString::Printf(TEXT("%s not read"), *Path);
		return false;
	}
	(*Inputs)->TryGetNumberField(TEXT("least"), OutInputs.Least);
	(*Inputs)->TryGetNumberField(TEXT("setback"), OutInputs.Setback);
	(*Inputs)->TryGetBoolField(TEXT("custom"), OutInputs.bCustom);
	const TSharedPtr<FJsonObject>* Widths = nullptr;
	if ((*Inputs)->TryGetObjectField(TEXT("widths"), Widths)) for (const TPair<FString, TSharedPtr<FJsonValue>>& Width : (*Widths)->Values) OutInputs.Widths.Emplace(Width.Key, Width.Value->AsNumber());
	for (const TSharedPtr<FJsonValue>& Value : *Streets)
	{
		TSharedPtr<FJsonObject> Object;
		if (Value.IsValid()) Object = Value->AsObject();
		const TArray<TSharedPtr<FJsonValue>>* Plots = nullptr;
		if (!Object.IsValid() || !Object->TryGetArrayField(TEXT("plots"), Plots))
		{
			OutWhy = FString::Printf(TEXT("%s: a street not whole"), *Path);
			return false;
		}
		FCSCityStreetRoadsTests_Street& Street = OutStreets.AddDefaulted_GetRef();
		Object->TryGetStringField(TEXT("case"), Street.Case);
		Object->TryGetStringField(TEXT("name"), Street.Name);
		Object->TryGetStringField(TEXT("status"), Street.Status);
		Object->TryGetNumberField(TEXT("buildings"), Street.Buildings);
		Object->TryGetNumberField(TEXT("air"), Street.Air);
		for (const TSharedPtr<FJsonValue>& PlotValue : *Plots)
		{
			TSharedPtr<FJsonObject> Plot;
			if (PlotValue.IsValid()) Plot = PlotValue->AsObject();
			const TArray<double> Numbers = CSRoadTest::Numbers(Plot, TEXT("corners"));
			FString Line;
			if (!Plot.IsValid() || !Plot->TryGetStringField(TEXT("line"), Line) || Numbers.Num() < 6 || Numbers.Num() % 2 != 0)
			{
				OutWhy = FString::Printf(TEXT("%s: a plot of %s not whole"), *Path, *Street.Name);
				return false;
			}
			Street.Lines.Add(Line);
			CSCity::FPolygon& Corners = Street.Corners.AddDefaulted_GetRef();
			for (int32 K = 0; K + 1 < Numbers.Num(); K += 2) Corners.Emplace(Numbers[K], Numbers[K + 1]);
		}
	}
	return true;
}

// A plot's line as what it says of the plot ("R3: 7 storeys") and its size ("15.6 x 15.0 m", as numbers): false when it is no such line.
bool CSCityStreetRoadsTests_Split(const FString& Line, FString& OutHead, FVector2D& OutSize)
{
	FString Size;
	FString Width;
	FString Depth;
	if (!Line.Split(TEXT(", "), &OutHead, &Size, ESearchCase::CaseSensitive, ESearchDir::FromEnd) || !Size.Split(TEXT(" x "), &Width, &Depth) || !Depth.EndsWith(TEXT(" m"))) return false;
	OutSize = FVector2D(FCString::Atod(*Width), FCString::Atod(*Depth.LeftChop(2)));
	return true;
}

// The scenes' streets (Inputs, Now) against the golden's (WasInputs, Was): the same inputs (else nothing compared: they are not what C13
// changes, the golden is to be captured again), the same streets, each as the golden has it within the slack at the top of this file.
// Told: the largest corner moved, the sizes printed a step apart and the air blocks one apart.
void CSCityStreetRoadsTests_Compare(FAutomationTestBase& Test, const FCSCityStreetRoadsTests_Inputs& WasInputs, const TArray<FCSCityStreetRoadsTests_Street>& Was,
	const FCSCityStreetRoadsTests_Inputs& Inputs, const TArray<FCSCityStreetRoadsTests_Street>& Now)
{
	TArray<FString> Changed;
	if (Inputs.Least != WasInputs.Least) Changed.Add(FString::Printf(TEXT("the kit's least building %.4f cm, was %.4f"), Inputs.Least, WasInputs.Least));
	if (Inputs.Setback != WasInputs.Setback) Changed.Add(FString::Printf(TEXT("the network's plot setback %.1f cm, was %.1f"), Inputs.Setback, WasInputs.Setback));
	if (Inputs.bCustom != WasInputs.bCustom) Changed.Add(Inputs.bCustom ? TEXT("\"Alley 2m\" there, was not") : TEXT("\"Alley 2m\" not there, was"));
	for (const TPair<FString, double>& Width : Inputs.Widths)
	{
		const TPair<FString, double>* Old = WasInputs.Widths.FindByPredicate([&Width](const TPair<FString, double>& One) { return One.Key == Width.Key; });
		if (!Old) Changed.Add(FString::Printf(TEXT("%s %.1f cm wide, not in the golden"), *Width.Key, Width.Value));
		else if (Old->Value != Width.Value) Changed.Add(FString::Printf(TEXT("%s %.1f cm wide, was %.1f"), *Width.Key, Width.Value, Old->Value));
	}
	for (const TPair<FString, double>& Old : WasInputs.Widths) if (!Inputs.Widths.ContainsByPredicate([&Old](const TPair<FString, double>& One) { return One.Key == Old.Key; })) Changed.Add(FString::Printf(TEXT("%s not used, was"), *Old.Key));
	if (Changed.Num() > 0)
	{
		Test.AddError(TEXT("What the plots follow changed since the golden was captured (") + FString::Join(Changed, TEXT("; ")) +
			TEXT("): not compared; capture it again (CSCity.Test.WriteStreetRoadsGolden 1, Saved/CityEditGpu_Wave13/S/C13/stepA.md)"));
		return;
	}
	Test.TestEqual(TEXT("streets, as many as the golden's"), Now.Num(), Was.Num());
	auto Same = [](const FCSCityStreetRoadsTests_Street& A, const FCSCityStreetRoadsTests_Street& B) { return A.Case == B.Case && A.Name == B.Name; };
	for (const FCSCityStreetRoadsTests_Street& New : Now) if (!Was.ContainsByPredicate([&](const FCSCityStreetRoadsTests_Street& One) { return Same(One, New); })) Test.AddError(New.Case + TEXT(", ") + New.Name + TEXT(": not in the golden"));
	double Moved = 0.0;
	FString MovedWhere = TEXT("none");
	int32 Flips = 0;
	int32 AirMoved = 0;
	for (const FCSCityStreetRoadsTests_Street& Old : Was)
	{
		const FString Who = Old.Case + TEXT(", ") + Old.Name;
		const FCSCityStreetRoadsTests_Street* New = Now.FindByPredicate([&](const FCSCityStreetRoadsTests_Street& One) { return Same(One, Old); });
		if (!New)
		{
			Test.AddError(Who + TEXT(": in the golden, not laid out"));
			continue;
		}
		Test.TestEqual(Who + TEXT(": status"), New->Status, Old.Status);
		Test.TestEqual(Who + TEXT(": buildings"), New->Buildings, Old.Buildings);
		if (FMath::Abs(New->Air - Old.Air) > CSCityStreetRoadsTests_AirSlack) Test.AddError(FString::Printf(TEXT("%s: %d air blocks, the golden %d"), *Who, New->Air, Old.Air));
		else if (New->Air != Old.Air)
		{
			AirMoved++;
			Test.AddInfo(FString::Printf(TEXT("%s: %d air blocks, the golden %d (within one)"), *Who, New->Air, Old.Air));
		}
		if (!Test.TestEqual(Who + TEXT(": plots"), New->Corners.Num(), Old.Corners.Num()) || New->Lines.Num() != New->Corners.Num())
		{
			// Where they part.
			for (int32 I = 0; I < FMath::Max(New->Lines.Num(), Old.Lines.Num()); I++)
			{
				const FString Mine = New->Lines.IsValidIndex(I) ? New->Lines[I] : FString(TEXT("(none)"));
				const FString Golden = Old.Lines.IsValidIndex(I) ? Old.Lines[I] : FString(TEXT("(none)"));
				if (Mine == Golden) continue;
				Test.AddError(FString::Printf(TEXT("%s: plot %d \"%s\", the golden's \"%s\""), *Who, I, *Mine, *Golden));
				break;
			}
			continue;
		}
		int32 Wrong = 0;
		for (int32 I = 0; I < Old.Corners.Num(); I++)
		{
			const FString& Mine = New->Lines[I];
			const FString Golden = Old.Lines.IsValidIndex(I) ? Old.Lines[I] : FString();
			FString MineHead;
			FString GoldenHead;
			FVector2D MineSize = FVector2D::ZeroVector;
			FVector2D GoldenSize = FVector2D::ZeroVector;
			const bool bMine = CSCityStreetRoadsTests_Split(Mine, MineHead, MineSize);
			const bool bGolden = CSCityStreetRoadsTests_Split(Golden, GoldenHead, GoldenSize);
			FString Why;
			if (bMine != bGolden || MineHead != GoldenHead || (!bMine && Mine != Golden)) Why = TEXT("its line");
			else if (bMine && (FMath::Abs(MineSize.X - GoldenSize.X) > CSCityStreetRoadsTests_SizeSlack || FMath::Abs(MineSize.Y - GoldenSize.Y) > CSCityStreetRoadsTests_SizeSlack)) Why = TEXT("its size");
			else if (New->Corners[I].Num() != Old.Corners[I].Num()) Why = FString::Printf(TEXT("%d corners, the golden's %d"), New->Corners[I].Num(), Old.Corners[I].Num());
			else
			{
				for (int32 K = 0; K < Old.Corners[I].Num(); K++)
				{
					const double Off = FVector2D::Distance(New->Corners[I][K], Old.Corners[I][K]);
					if (Off > Moved)
					{
						Moved = Off;
						MovedWhere = FString::Printf(TEXT("%s's plot %d \"%s\", corner %d"), *Who, I, *Golden, K);
					}
					if (Off > CSCityStreetRoadsTests_CornerSlack && Why.IsEmpty()) Why = FString::Printf(TEXT("its corner %d %.3f cm off"), K, Off);
				}
			}
			if (Why.IsEmpty())
			{
				Flips += Mine != Golden ? 1 : 0;
				continue;
			}
			if (Wrong++ < CSCityStreetRoadsTests_Told) Test.AddError(FString::Printf(TEXT("%s: plot %d \"%s\" against the golden's \"%s\": %s"), *Who, I, *Mine, *Golden, *Why));
		}
		Test.TestEqual(Who + TEXT(": plots not as the golden's"), Wrong, 0);
	}
	Test.AddInfo(FString::Printf(TEXT("Against the golden: the largest corner moved %.4f cm (%s); %d sizes printed a step apart; %d streets' air blocks one apart"), Moved, *MovedWhere, Flips,
		AirMoved));
}
}

// The scenes at the top of this file, their streets' plots held to the golden (CSCity.Test.WriteStreetRoadsGolden 1: written out, and
// read back against themselves, instead).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityStreetRoadsGoldenTest, "PCGPlugins.CSRoadNet.City.StreetRoadsGolden",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityStreetRoadsGoldenTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UCSCityFacadeKit* Kit = UCSCityFacadeKit::Default();
	if (!TestNotNull(TEXT("the default kit"), Kit)) return false;
	FCSCityStreetRoadsTests_Inputs Inputs;
	// Its tables in before any street lays out: their least building is the plots' least size (ACSCityStreetActor::Relayout).
	Inputs.Least = CSCity::KitTablesNow(*Kit)->LeastSize(ECSCityCornerStyle::Auto);
	TArray<FCSCityStreetRoadsTests_Street> Streets;
	if (!CSCityStreetRoadsTests_Lined(*this, Inputs, Streets) || !CSCityStreetRoadsTests_Turned(*this, Streets) || !CSCityStreetRoadsTests_Whole(*this, Streets)) return false;
	for (const FCSCityStreetRoadsTests_Street& Street : Streets) AddInfo(FString::Printf(TEXT("%s, %s: %d plots, %d buildings, %d air blocks; %s"), *Street.Case, *Street.Name, Street.Corners.Num(), Street.Buildings, Street.Air, *Street.Status));
	FString Path;
	if (CVarCSCityStreetRoadsTestsWriteGolden.GetValueOnGameThread() != 0)
	{
		Path = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("CSCityTests"), TEXT("StreetRoadsCpuGolden.json"));
		const bool bSaved = FFileHelper::SaveStringToFile(CSCityStreetRoadsTests_Json(Inputs, Streets), *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
		if (!TestTrue(FString::Printf(TEXT("the golden written to %s (%d streets)"), *Path, Streets.Num()), bSaved)) return false;
	}
	else
	{
		const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("PCGPlugins"));
		if (Plugin) Path = FPaths::Combine(Plugin->GetBaseDir(), TEXT("Source"), TEXT("CSRoadNet"), TEXT("Private"), TEXT("Tests"), TEXT("Data"), TEXT("StreetRoadsCpuGolden.json"));
	}
	FCSCityStreetRoadsTests_Inputs WasInputs;
	TArray<FCSCityStreetRoadsTests_Street> Was;
	FString Why;
	if (!CSCityStreetRoadsTests_Read(Path, WasInputs, Was, Why))
	{
		AddError(Why + TEXT(": capture the golden with CSCity.Test.WriteStreetRoadsGolden 1 (Saved/CityEditGpu_Wave13/S/C13/stepA.md)"));
		return false;
	}
	CSCityStreetRoadsTests_Compare(*this, WasInputs, Was, Inputs, Streets);
	return true;
}

namespace
{
// The network's road map's serial (0: none yet).
uint64 CSCityStreetRoadsTests_Serial(const ACSRoadNetworkActor* Network)
{
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	return Map ? Map->GetSerial() : 0u;
}

// A tick as the editor runs it, then the render thread and the GPU given a moment (as CSCityStreetRoadsTests_Build ticks).
void CSCityStreetRoadsTests_TickOnce(ACSRoadNetworkActor* Network)
{
	Network->Tick(0.0f);
	FTSTicker::GetCoreTicker().Tick(0.0f);
	FlushRenderingCommands();
	FPlatformProcess::Sleep(0.002f);
}

// Ticks until nothing is on its way, the writes landed.
void CSCityStreetRoadsTests_Settle(ACSRoadNetworkActor* Network)
{
	for (int32 Frame = 0; Frame < 3000 && CSCityStreetRoadsTests_Busy(Network); Frame++) CSCityStreetRoadsTests_TickOnce(Network);
	CSMeshWrite::LandMeshWrites();
}

// A road's points set again (the network's space), straight between them.
void CSCityStreetRoadsTests_Move(ACSRoadSplineActor* Road, const TArray<FVector>& Points)
{
	Road->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::Local);
	for (int32 I = 0; I < Points.Num(); I++) Road->Spline->SetSplinePointType(I, ESplinePointType::Linear, I + 1 == Points.Num());
}

// A straight centre line from A to B (world cm, a point about every 50 cm), half its width HalfWidth.
FCSCityStreetRoadsTests_Centre CSCityStreetRoadsTests_Straight(const TCHAR* Name, const FVector2D& A, const FVector2D& B, double HalfWidth)
{
	FCSCityStreetRoadsTests_Centre Out;
	Out.Name = Name;
	Out.HalfWidth = HalfWidth;
	const int32 Steps = FMath::Max(1, FMath::CeilToInt32(FVector2D::Distance(A, B) / 50.0));
	for (int32 S = 0; S <= Steps; S++) Out.Points.Add(FMath::Lerp(A, B, double(S) / double(Steps)));
	return Out;
}

// Whether two sets of plots (as PlotCorners has them, in the street's order) are as many, each of as many corners, each corner within Slack
// (cm) of the other's; where they part first in OutWhy.
bool CSCityStreetRoadsTests_SamePlots(const TArray<CSCity::FPolygon>& A, const TArray<CSCity::FPolygon>& B, double Slack, FString& OutWhy)
{
	OutWhy = TEXT("the same");
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++)
	{
		if (A[I].Num() != B[I].Num())
		{
			OutWhy = FString::Printf(TEXT("plot %d: %d corners against %d"), I, A[I].Num(), B[I].Num());
			return false;
		}
		for (int32 K = 0; K < A[I].Num(); K++)
		{
			const double Off = FVector2D::Distance(A[I][K], B[I][K]);
			if (Off <= Slack) continue;
			OutWhy = FString::Printf(TEXT("plot %d: corner %d %.3f cm off"), I, K, Off);
			return false;
		}
	}
	return true;
}

// How many corners of the network's batch buildings stand in a street's ground (its Reservations: its strips and its plots, a centimetre in).
int32 CSCityStreetRoadsTests_BatchInGround(const ACSRoadNetworkActor* Network, const ACSCityStreetActor* Street)
{
	TArray<CSCity::FPolygon> Ground;
	for (const CSCity::FPolygon& Piece : Street->Reservations()) Ground.Add(CSCity::Grow(Piece, -1.0));
	int32 Inside = 0;
	for (const FVector3f& P : CSRoadTest::BuildingCorners(Network))
	{
		for (const CSCity::FPolygon& Piece : Ground)
		{
			if (!CSCity::Contains(Piece, FVector2D(P.X, P.Y))) continue;
			Inside++;
			break;
		}
	}
	return Inside;
}

// The engine's cube with Nanite on (as CSCityLotsRoadMapTests'), so that the batch plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityStreetRoadsTests_Cube(const TCHAR* Name)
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

// A road spline's id as the network gathers it (its roads' group in the road map, FRoadMapMirror::RoadGroup): its path below its actor's
// outer, hashed.
uint64 CSCityStreetRoadsTests_SplineId(const ACSRoadSplineActor* Road)
{
	const FString Identity = Road->Spline->GetPathName(Road->GetOuter());
	return FXxHash64::HashBuffer(*Identity, Identity.Len() * sizeof(TCHAR)).Hash;
}

// A spline's roads as the network's road map holds them (the valid records of its group, CSCityStreetRoadsTests_SplineId): each one's centre
// curve (curve 0, world cm) as a centre line, a point about every 50 cm, HalfWidth wide. None without the map's mirror.
TArray<FCSCityStreetRoadsTests_Centre> CSCityStreetRoadsTests_Records(const ACSRoadNetworkActor* Network, uint64 Group, double HalfWidth)
{
	TArray<FCSCityStreetRoadsTests_Centre> Out;
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	if (!Map || !Map->CatchUpMirror()) return Out;
	const CSRoad::FRoadMapMirror& Mirror = Map->GetMirror();
	for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++)
	{
		if ((Mirror.RoadFlags(Slot) & CSRoad::RoadMapFlag::Valid) == 0u || Mirror.RoadGroup(Slot) != Group) continue;
		FVector P[4];
		Mirror.RoadCurve(Slot, 0, P);
		FCSCityStreetRoadsTests_Centre& Centre = Out.AddDefaulted_GetRef();
		Centre.Name = FString::Printf(TEXT("road map record %u"), Slot);
		Centre.HalfWidth = HalfWidth;
		const double Length = FVector2D::Distance(FVector2D(P[0]), FVector2D(P[1])) + FVector2D::Distance(FVector2D(P[1]), FVector2D(P[2])) + FVector2D::Distance(FVector2D(P[2]), FVector2D(P[3]));
		const int32 Steps = FMath::Clamp(FMath::CeilToInt32(Length / 50.0), 1, 4096);
		for (int32 S = 0; S <= Steps; S++)
		{
			const double T = double(S) / double(Steps);
			const double U = 1.0 - T;
			Centre.Points.Add(FVector2D(P[0] * (U * U * U) + P[1] * (3.0 * U * U * T) + P[2] * (3.0 * U * T * T) + P[3] * (T * T * T)));
		}
	}
	return Out;
}

// How many of Blocks come within a centre line's half width of it (a centimetre spare): CSCityStreetRoadsTests_Nearest's.
int32 CSCityStreetRoadsTests_InTheWay(const TArray<CSCity::FPolygon>& Blocks, const TArray<FCSCityStreetRoadsTests_Centre>& Roads)
{
	int32 Count = 0;
	for (const CSCity::FPolygon& Block : Blocks)
	{
		for (const FCSCityStreetRoadsTests_Centre& Road : Roads)
		{
			if (CSCityStreetRoadsTests_Nearest(Road, Block) >= Road.HalfWidth - 1.0) continue;
			Count++;
			break;
		}
	}
	return Count;
}
}

// CityEditGpu wave 13 C13 (design 4.4, 4.5, 6.1.2): a network's streets are laid out from the road map its build writes, once it is written.
// Built in tiles, a small road added across a street's plots (an edit's build, ticked as the editor runs it): nothing of the street starts
// before the map is written; in the tick it is, the street is laid out once, from the map as it then is, and its plots keep off the road (the
// build its new plots ask for lays it out once more, from the same map). The road moved and the street edited while that build waits for the
// GPU: laid out at once, from the map as it stands (a street's own edits never wait), and again in the tick the map is written. Batch
// buildings on, the road moved back in a build that waits: the street wrote, nothing waits after it, no build is asked for after it and no
// batch building stands in the street's ground as it now is (they are laid out again once it wrote: design 4.5, q1).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityStreetRoadsWaitTest, "PCGPlugins.CSRoadNet.City.StreetRoadsWait",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityStreetRoadsWaitTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	ACSRoadNetworkActor* Network = CSCityStreetRoadsTests_Network(*this, TEXT("WaitNetwork"), true, FTransform::Identity);
	if (!Network) return false;
	FCSCityStreetRoadsTests_Plots Plots;
	Plots.Seed = 5;
	Plots.bAir = false;
	ACSRoadSplineActor* Main = CSCityStreetRoadsTests_Road(*this, Network, TEXT("WaitMain"), TEXT("Medium Road"), { FVector(-12000.0, 0.0, 0.0), FVector(12000.0, 0.0, 0.0) });
	ACSCityStreetActor* Street = CSCityStreetRoadsTests_Along(*this, Main, TEXT("WaitStreet"), Plots, 30.0f, 210.0f);
	if (!Main || !Street) return false;
	CSCityStreetRoadsTests_Build(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestTrue(TEXT("built: a road map"), CSCityStreetRoadsTests_Serial(Network) != 0u);
	TestTrue(TEXT("built: the streets' roads"), Network->PlotRoads().IsValid());
	TestFalse(TEXT("built: the streets wait for nothing"), Network->IsStreetsAwaitingRoadMapForTest());
	TestEqual(TEXT("built: the street laid out from the road map as it is"), Street->LayoutMapSerialForTest(), CSCityStreetRoadsTests_Serial(Network));
	const TArray<CSCity::FPolygon> Alone = Street->PlotCorners();
	FString Why;
	auto Centres = [Network, Main](const ACSRoadSplineActor* Cross)
	{
		TArray<FCSCityStreetRoadsTests_Centre> Out = { CSCityStreetRoadsTests_CentreOf(Network, *Main) };
		if (Cross) Out.Add(CSCityStreetRoadsTests_CentreOf(Network, *Cross));
		return Out;
	};

	// A small road across the plots.
	ACSRoadSplineActor* Cross = CSCityStreetRoadsTests_Road(*this, Network, TEXT("WaitCross"), TEXT("Small Road"), { FVector(2137.0, -7000.0, 0.0), FVector(2137.0, 7000.0, 0.0) });
	if (!Cross) return false;
	{
		const uint64 Before = CSCityStreetRoadsTests_Serial(Network);
		int32 Written = INDEX_NONE;
		int32 Early = 0;
		int32 Later = 0;
		Network->RequestRebuild();
		for (int32 Frame = 0; Frame < 3000 && (Frame < 8 || CSCityStreetRoadsTests_Busy(Network)); Frame++)
		{
			const int32 Starts = Street->LayoutsStartedForTest();
			CSCityStreetRoadsTests_TickOnce(Network);
			const int32 Started = Street->LayoutsStartedForTest() - Starts;
			const uint64 Serial = CSCityStreetRoadsTests_Serial(Network);
			if (Serial == Before) Early += Started;
			else if (Written != INDEX_NONE) Later += Started;
			else
			{
				Written = Frame;
				TestEqual(TEXT("road added: laid out once, in the tick the road map was written"), Started, 1);
				TestEqual(TEXT("road added: from the map as it then is"), Street->LayoutMapSerialForTest(), Serial);
			}
		}
		CSMeshWrite::LandMeshWrites();
		TestEqual(TEXT("road added: error"), Network->LastError, FString());
		TestTrue(TEXT("road added: the road map written"), Written != INDEX_NONE);
		TestEqual(TEXT("road added: laid out before the road map was written"), Early, 0);
		TestTrue(FString::Printf(TEXT("road added: laid out at most once more, by the build its new plots asked for (%d)"), Later), Later <= 1);
		TestEqual(TEXT("road added: its latest layout from the map as it is"), Street->LayoutMapSerialForTest(), CSCityStreetRoadsTests_Serial(Network));
		TestFalse(TEXT("road added: its plots changed"), CSCityStreetRoadsTests_SamePlots(Street->PlotCorners(), Alone, 0.0, Why));
		CSCityStreetRoadsTests_Sane(*this, TEXT("road added"), { CSCityStreetRoadsTests_Take(TEXT("road added"), Street) }, Centres(Cross));
		AddInfo(FString::Printf(TEXT("road added: the road map written in tick %d, %d layouts after it"), Written, Later));
	}

	// The road moved, and the street edited while that build waits for the GPU.
	{
		CSCityStreetRoadsTests_Move(Cross, { FVector(-3163.0, -7000.0, 0.0), FVector(-3163.0, 7000.0, 0.0) });
		Network->RequestRebuild();
		for (int32 Frame = 0; Frame < 100 && !Network->IsBuilding(); Frame++) CSCityStreetRoadsTests_TickOnce(Network);
		const uint64 Before = CSCityStreetRoadsTests_Serial(Network);
		TestTrue(TEXT("edited: its build waits for the GPU"), Network->IsBuilding());
		TestTrue(TEXT("edited: the streets wait for the road map"), Network->IsStreetsAwaitingRoadMapForTest());
		const int32 Was = Street->LayoutsStartedForTest();
		Street->Rebuild();
		TestEqual(TEXT("edited: laid out at once"), Street->LayoutsStartedForTest(), Was + 1);
		TestEqual(TEXT("edited: from the map as it stands"), Street->LayoutMapSerialForTest(), Before);
		int32 Written = INDEX_NONE;
		int32 Early = 0;
		for (int32 Frame = 0; Frame < 3000 && CSCityStreetRoadsTests_Busy(Network); Frame++)
		{
			const int32 Starts = Street->LayoutsStartedForTest();
			CSCityStreetRoadsTests_TickOnce(Network);
			const int32 Started = Street->LayoutsStartedForTest() - Starts;
			const uint64 Serial = CSCityStreetRoadsTests_Serial(Network);
			if (Serial == Before) Early += Started;
			else if (Written == INDEX_NONE)
			{
				Written = Frame;
				TestEqual(TEXT("edited: laid out again in the tick the road map was written"), Started, 1);
				TestEqual(TEXT("edited: from the map as it then is"), Street->LayoutMapSerialForTest(), Serial);
			}
		}
		CSMeshWrite::LandMeshWrites();
		TestEqual(TEXT("edited: error"), Network->LastError, FString());
		TestTrue(TEXT("edited: the road map written"), Written != INDEX_NONE);
		TestEqual(TEXT("edited: laid out otherwise before the road map was written"), Early, 0);
		TestEqual(TEXT("edited: its latest layout from the map as it is"), Street->LayoutMapSerialForTest(), CSCityStreetRoadsTests_Serial(Network));
		CSCityStreetRoadsTests_Sane(*this, TEXT("edited"), { CSCityStreetRoadsTests_Take(TEXT("edited"), Street) }, Centres(Cross));
	}

	// Batch buildings on (drawn as cubes, no kit's passes), then the road moved back in a build that waits.
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 350.0f; // the default base box (a square about the roads) only as wide as these roads need
	if (UStaticMesh* House = CSCityStreetRoadsTests_Cube(TEXT("SM_CSCityStreetRoadsWait"))) Network->BuildingMeshes = { House };
	CSCityStreetRoadsTests_Build(Network);
	TestEqual(TEXT("batch buildings: error"), Network->LastError, FString());
	TestTrue(TEXT("batch buildings: some"), Network->NumBuildings > 0);
	CSCityStreetRoadsTests_Move(Cross, { FVector(2137.0, -7000.0, 0.0), FVector(2137.0, 7000.0, 0.0) });
	Network->Rebuild();
	TestEqual(TEXT("waited: error"), Network->LastError, FString());
	TestEqual(TEXT("waited: the street wrote"), Network->StreetsRebuilt, 1);
	TestFalse(TEXT("waited: the streets wait for nothing"), Network->IsStreetsAwaitingRoadMapForTest());
	TestFalse(TEXT("waited: no build asked for after it"), Network->IsUpdatePending());
	TestEqual(TEXT("waited: batch building corners in the street's ground"), CSCityStreetRoadsTests_BatchInGround(Network, Street), 0);
	CSCityStreetRoadsTests_Settle(Network);
	TestEqual(TEXT("waited, settled: batch building corners in the street's ground"), CSCityStreetRoadsTests_BatchInGround(Network, Street), 0);
	CSCityStreetRoadsTests_Sane(*this, TEXT("waited"), { CSCityStreetRoadsTests_Take(TEXT("waited"), Street) }, Centres(Cross));
	return true;
}

// CityEditGpu wave 13 C13 (design 3.5, 6.1.3; the user's ruling of 2026-12-03): a road over or under a street's plots keeps them off as one on
// the ground does: the road map's records are read whatever their flags. Built in tiles, a main road 10 m up along the south plots' band
// (from its spline: the map's record of it elevated); then a tunnel of a small road along the north plots' band, written into the map (no
// build makes a tunnel from splines here: those of the road map write their tunnels' rows themselves), the streets' tables made again for it
// (what a build makes ready: RefillPlotRoadsForTest) and the street laid out again: plots gone where each runs, none within either road's half
// width of its centre line.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityStreetRoadsBridgeTunnelTest, "PCGPlugins.CSRoadNet.City.StreetRoadsBridgeTunnel",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityStreetRoadsBridgeTunnelTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	ACSRoadNetworkActor* Network = CSCityStreetRoadsTests_Network(*this, TEXT("BridgeNetwork"), true, FTransform::Identity);
	if (!Network) return false;
	const double Medium = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Medium Road"));
	const double Small = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road"));
	if (!TestTrue(FString::Printf(TEXT("the prefabs' widths (%.0f, %.0f cm)"), Medium, Small), Medium > 0.0 && Small > 0.0)) return false;
	FCSCityStreetRoadsTests_Plots Plots;
	Plots.Seed = 5;
	Plots.bAir = false;
	const double Front = Medium * 0.5 + double(Plots.Setback) * 100.0;
	ACSRoadSplineActor* Main = CSCityStreetRoadsTests_Road(*this, Network, TEXT("BridgeMain"), TEXT("Medium Road"), { FVector(-12000.0, 0.0, 0.0), FVector(12000.0, 0.0, 0.0) });
	ACSCityStreetActor* Street = CSCityStreetRoadsTests_Along(*this, Main, TEXT("BridgeStreet"), Plots, 30.0f, 210.0f);
	if (!Main || !Street) return false;
	CSCityStreetRoadsTests_Build(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FPolygon> Alone = Street->PlotCorners();
	FString Why;

	// 6.37 m into the south plots, 10 m up between its middle points (as City.StreetRoadsGolden's raised road).
	const double South = -(Front + 637.0);
	ACSRoadSplineActor* Bridge = CSCityStreetRoadsTests_Road(*this, Network, TEXT("BridgeRaised"), TEXT("Medium Road"),
		{ FVector(-2000.0, South, 0.0), FVector(2000.0, South, 0.0), FVector(10000.0, South, 0.0), FVector(14000.0, South, 0.0) });
	UCSRoadSplineMetadata* Meta = Bridge ? Bridge->Spline->RoadMetadata.Get() : nullptr;
	if (!TestTrue(TEXT("the elevated road's points"), Meta && Meta->Points.Num() == 4)) return false;
	Meta->Points[1].bSegmentElevation = true;
	Meta->Points[1].SegmentElevation = FVector2D(10.0, 10.0);
	CSCityStreetRoadsTests_Build(Network);
	TestEqual(TEXT("bridge: error"), Network->LastError, FString());
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	if (TestTrue(TEXT("bridge: the road map's mirror"), Map && Map->CatchUpMirror()))
	{
		const CSRoad::FRoadMapMirror& Mirror = Map->GetMirror();
		constexpr uint32 Raised = CSRoad::RoadMapFlag::Valid | CSRoad::RoadMapFlag::Elevated;
		int32 Elevated = 0;
		for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++) Elevated += (Mirror.RoadFlags(Slot) & Raised) == Raised ? 1 : 0;
		TestTrue(TEXT("bridge: elevated in the road map"), Elevated > 0);
	}
	const TArray<CSCity::FPolygon> Bridged = Street->PlotCorners();
	TestFalse(TEXT("bridge: plots gone from under it"), CSCityStreetRoadsTests_SamePlots(Bridged, Alone, 0.0, Why));
	TArray<FCSCityStreetRoadsTests_Centre> Centres = { CSCityStreetRoadsTests_CentreOf(Network, *Main), CSCityStreetRoadsTests_CentreOf(Network, *Bridge) };
	CSCityStreetRoadsTests_Sane(*this, TEXT("bridge"), { CSCityStreetRoadsTests_Take(TEXT("bridge"), Street) }, Centres);

	// 6.37 m into the north plots, 8 m down, from 80 to 10 m west of the middle.
	CSRoad::FRoadMapSyntheticRoad Tunnel;
	Tunnel.Key = 0x7E57C13000000001ull;
	Tunnel.StartNode = 0x7E57C13000000001ull;
	Tunnel.EndNode = 0x7E57C13000000002ull;
	Tunnel.Start = FVector(-8000.0, Front + 637.0, -800.0);
	Tunnel.End = FVector(-1000.0, Front + 637.0, -800.0);
	Tunnel.HalfWidth = Small * 0.5;
	Tunnel.Flags = CSRoad::RoadMapFlag::Tunnel;
	Tunnel.Prefab = TEXT("Small Road");
	Network->EnsureRoadMapForTest().WriteSyntheticForTest({ Tunnel });
	Network->RefillPlotRoadsForTest();
	Street->Rebuild();
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("tunnel: laid out from the map as it is"), Street->LayoutMapSerialForTest(), CSCityStreetRoadsTests_Serial(Network));
	TestFalse(TEXT("tunnel: plots gone from over it"), CSCityStreetRoadsTests_SamePlots(Street->PlotCorners(), Bridged, 0.0, Why));
	Centres.Add(CSCityStreetRoadsTests_Straight(TEXT("the tunnel"), FVector2D(Tunnel.Start), FVector2D(Tunnel.End), Tunnel.HalfWidth));
	CSCityStreetRoadsTests_Sane(*this, TEXT("tunnel"), { CSCityStreetRoadsTests_Take(TEXT("tunnel"), Street) }, Centres);
	return true;
}

// CityEditGpu wave 13 C13 (design 4.7, 6.1.4): a street's air blocks keep off the roads near it as the road map has them, which its scan
// hashes into its inputs lane on the GPU (the roads of the bands over the street, its own road's left out). Built in tiles, a street on the
// +Y side of its main road only, an air block over each slot there, kept 4 m past a cross road's half width (JunctionMargin; by default 1 m,
// with which a small road ending on the main road's middle keeps off only a block three bays deep: one two bays deep fronts 9.5 m off it, past
// its 8 m and 1 m). A small road from -Y ending on the main road (between the building lines; its claim, half its width and the network's plot
// setback, short of the plots by 4 m): the scan's inputs lane alone changed, the plots as they were, the air blocks laid out again and
// written: those in its way (within its half width and JunctionMargin of its records' centre curves in the road map) gone, some there were.
// Then a small road far off: no lane changed, nothing written.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityStreetRoadsAirInputsTest, "PCGPlugins.CSRoadNet.City.StreetRoadsAirInputs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityStreetRoadsAirInputsTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	ACSRoadNetworkActor* Network = CSCityStreetRoadsTests_Network(*this, TEXT("AirNetwork"), true, FTransform::Identity);
	if (!Network) return false;
	const double Small = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road"));
	if (!TestTrue(FString::Printf(TEXT("the small road's width (%.0f cm)"), Small), Small > 0.0)) return false;
	FCSCityStreetRoadsTests_Plots Plots;
	Plots.Seed = 5;
	ACSRoadSplineActor* Main = CSCityStreetRoadsTests_Road(*this, Network, TEXT("AirMain"), TEXT("Medium Road"), { FVector(-12000.0, 0.0, 0.0), FVector(12000.0, 0.0, 0.0) });
	ACSCityStreetActor* Street = CSCityStreetRoadsTests_Along(*this, Main, TEXT("AirStreet"), Plots, 30.0f, 210.0f);
	if (!Main || !Street) return false;
	Street->Sides = ECSCityStreetSides::Right;
	Street->AirBlocks.JunctionMargin = 4.0f;
	Street->Rebuild();
	CSCityStreetRoadsTests_Build(Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FPolygon> Plotted = Street->PlotCorners();
	const TArray<CSCity::FPolygon> Blocks = Street->AirBlockCornersForTest();
	const int32 Air = Street->NumAirBlocks;
	int32 Across = 0;
	for (const CSCity::FPolygon& Plot : Plotted) for (const FVector2D& Corner : Plot) Across += Corner.Y <= 0.0 ? 1 : 0;
	TestTrue(FString::Printf(TEXT("built: plots (%d)"), Plotted.Num()), Plotted.Num() >= 4);
	TestEqual(TEXT("built: plot corners on its -Y side"), Across, 0);
	TestTrue(FString::Printf(TEXT("built: air blocks (%d)"), Air), Air >= 4);
	TestEqual(TEXT("built: an air block's footprint each"), Blocks.Num(), Air);
	FString Why;

	// A small road from -Y ending on the main road at x = 21.37 m.
	ACSRoadSplineActor* Tee = CSCityStreetRoadsTests_Road(*this, Network, TEXT("AirTee"), TEXT("Small Road"), { FVector(2137.0, -7000.0, 0.0), FVector(2137.0, 0.0, 0.0) });
	if (!Tee) return false;
	CSCityStreetRoadsTests_Build(Network);
	TestEqual(TEXT("T road: error"), Network->LastError, FString());
	TestEqual(TEXT("T road: the lanes changed, its inputs' alone"), Street->LayoutMaskForTest(), CSCity::StreetLaneInputs);
	bool bSame = CSCityStreetRoadsTests_SamePlots(Street->PlotCorners(), Plotted, 0.0, Why);
	TestTrue(FString::Printf(TEXT("T road: the plots as they were (%s)"), *Why), bSame);
	TestEqual(TEXT("T road: the street wrote"), Network->StreetsRebuilt, 1);
	// Its roads as the air blocks read them: the map's records of its spline, its prefab's half width and the blocks' JunctionMargin wide.
	const TArray<FCSCityStreetRoadsTests_Centre> TeeRoads = CSCityStreetRoadsTests_Records(Network, CSCityStreetRoadsTests_SplineId(Tee),
		Small * 0.5 + double(Street->AirBlocks.JunctionMargin) * 100.0);
	TestTrue(FString::Printf(TEXT("T road: in the road map (%d records)"), TeeRoads.Num()), TeeRoads.Num() > 0);
	const int32 WasInTheWay = CSCityStreetRoadsTests_InTheWay(Blocks, TeeRoads);
	TestTrue(FString::Printf(TEXT("T road: air blocks in its way before it came (%d)"), WasInTheWay), WasInTheWay > 0);
	TestEqual(TEXT("T road: air blocks in its way"), CSCityStreetRoadsTests_InTheWay(Street->AirBlockCornersForTest(), TeeRoads), 0);
	TestTrue(FString::Printf(TEXT("T road: air blocks gone (%d, %d before)"), Street->NumAirBlocks, Air), Street->NumAirBlocks > 0 && Street->NumAirBlocks < Air);
	const int32 Teed = Street->NumAirBlocks;

	// A small road far off.
	ACSRoadSplineActor* Far = CSCityStreetRoadsTests_Road(*this, Network, TEXT("AirFar"), TEXT("Small Road"), { FVector(-5000.0, 30000.0, 0.0), FVector(5000.0, 30000.0, 0.0) });
	if (!Far) return false;
	CSCityStreetRoadsTests_Build(Network);
	TestEqual(TEXT("far road: error"), Network->LastError, FString());
	TestEqual(TEXT("far road: no lane changed"), Street->LayoutMaskForTest(), 0u);
	TestEqual(TEXT("far road: the street wrote nothing"), Network->StreetsRebuilt, 0);
	TestEqual(TEXT("far road: the air blocks as they were"), Street->NumAirBlocks, Teed);
	bSame = CSCityStreetRoadsTests_SamePlots(Street->PlotCorners(), Plotted, 0.0, Why);
	TestTrue(FString::Printf(TEXT("far road: the plots as they were (%s)"), *Why), bSame);
	return true;
}

// CityEditGpu wave 13 C13 (design 8, a: ACSRoadNetworkActor's CSRoadNetworkActor_StreetsFollowNoRoad): every road taken away (the splines
// make none: the build empties the road map), the network's streets are laid out again there and then, as with no road. A street of its own
// spline laid out before the network had a road map (no road); a small road across its plots, built: its plots keep off it; the road taken
// away, built: its plots, laid out from the emptied map, those it had with no road (within a centimetre). With b (left as they are until their
// next layout) they would still keep off the road that went: this test follows the switch.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityStreetRoadsNoRoadTest, "PCGPlugins.CSRoadNet.City.StreetRoadsNoRoad",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityStreetRoadsNoRoadTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	ACSRoadNetworkActor* Network = CSCityStreetRoadsTests_Network(*this, TEXT("NoRoadNetwork"), true, FTransform::Identity);
	if (!Network) return false;
	FCSCityStreetRoadsTests_Plots Plots;
	Plots.Seed = 5;
	Plots.bAir = false;
	ACSCityStreetActor* Street = CSCityStreetRoadsTests_Own(*this, Network->GetWorld(), TEXT("NoRoadStreet"), Plots, FVector(-9000.0, 0.0, 0.0), FVector(9000.0, 0.0, 0.0), 7.3f);
	if (!Street) return false;
	CSMeshWrite::LandMeshWrites();
	TestTrue(TEXT("the network's street"), ACSRoadNetworkActor::NetworkOf(Street) == Network);
	const TArray<CSCity::FPolygon> Alone = Street->PlotCorners();
	TestTrue(FString::Printf(TEXT("no road: plots (%d)"), Alone.Num()), Alone.Num() >= 4);
	FString Why;

	ACSRoadSplineActor* Cross = CSCityStreetRoadsTests_Road(*this, Network, TEXT("NoRoadCross"), TEXT("Small Road"), { FVector(2137.0, -7000.0, 0.0), FVector(2137.0, 7000.0, 0.0) });
	if (!Cross) return false;
	CSCityStreetRoadsTests_Build(Network);
	TestEqual(TEXT("a road across: error"), Network->LastError, FString());
	TestEqual(TEXT("a road across: streets"), Network->NumStreets, 1);
	TestFalse(TEXT("a road across: the plots keep off it"), CSCityStreetRoadsTests_SamePlots(Street->PlotCorners(), Alone, CSCityStreetRoadsTests_CornerSlack, Why));
	CSCityStreetRoadsTests_Sane(*this, TEXT("a road across"), { CSCityStreetRoadsTests_Take(TEXT("a road across"), Street) }, { CSCityStreetRoadsTests_CentreOf(Network, *Cross) });

	Cross->Destroy();
	CSCityStreetRoadsTests_Build(Network);
	TestEqual(TEXT("taken away: error"), Network->LastError, FString());
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	if (TestNotNull(TEXT("taken away: the road map"), Map)) TestEqual(TEXT("taken away: the road map holds none"), Map->NumRoads(), 0);
	TestEqual(TEXT("taken away: streets"), Network->NumStreets, 1);
	TestFalse(TEXT("taken away: the streets wait for nothing"), Network->IsStreetsAwaitingRoadMapForTest());
	TestEqual(TEXT("taken away: laid out from the emptied map"), Street->LayoutMapSerialForTest(), CSCityStreetRoadsTests_Serial(Network));
	const bool bSame = CSCityStreetRoadsTests_SamePlots(Street->PlotCorners(), Alone, CSCityStreetRoadsTests_CornerSlack, Why);
	TestTrue(FString::Printf(TEXT("taken away: its plots as with no road (%s)"), *Why), bSame);
	CSCityStreetRoadsTests_Sane(*this, TEXT("taken away"), { CSCityStreetRoadsTests_Take(TEXT("taken away"), Street) }, {});
	return true;
}

// CityEditGpu wave 13 C13 (design 7.12): a whole build in which only a spline's bPlots changed waits for its road map before the batch plots
// start (AwaitRoadMapForLots): the map's records of that spline's roads carry its plots flag (PLOTS, which the plots' facing reads), which a
// whole build writes only as it replaces the map, once its geometry is back. A street of plots along +X and a small road across its north
// plots (City.LotsWaitForRoadMap's), built whole; the road across given no plots, then plots again (SetSplinePlotsForTest: what the next
// build gathers of it changes in that alone), each an edit's build ticked: as it waits for its geometry the plots wait for the map, nothing
// started; landed, one derive and scan started and let go once, with the map as written, the map's records of the road across with the plots
// flag as its spline has it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsWaitForSplineFlagsTest, "PCGPlugins.CSRoadNet.City.LotsWaitForSplineFlags",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsWaitForSplineFlagsTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsCoupledPin Coupled;
	if (!Coupled.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	ACSRoadNetworkActor* Network = CSCityStreetRoadsTests_Network(*this, TEXT("FlagsNetwork"), false, FTransform::Identity);
	if (!Network) return false;
	// Batch buildings as City.LotsWaitForRoadMap's (CSCityLotsRoadMapTests_Network): plots at least 4 m wide and deep, none left empty, 3 m back
	// from their roads; the street's alone, no interior layer, no reslot; no ground.
	Network->TileSize = 64.0f;
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 350.0f;
	Network->bBuildGround = false;
	Network->Lots.MinWidth = 4.0f;
	Network->Lots.Vacancy = 0.0f;
	Network->Lots.bInterior = false;
	Network->Lots.bReslot = false;
	Network->Lots.Setback = 3.0f;
	UStaticMesh* House = CSCityStreetRoadsTests_Cube(TEXT("SM_CSCityLotsWaitForSplineFlags"));
	if (House) Network->BuildingMeshes = { House };
	ACSRoadSplineActor* Street = CSCityStreetRoadsTests_Road(*this, Network, TEXT("FlagsStreet"), TEXT("Small Road"), { FVector(0.0, 0.0, 0.0), FVector(16000.0, 0.0, 0.0) });
	ACSRoadSplineActor* Across = CSCityStreetRoadsTests_Road(*this, Network, TEXT("FlagsAcross"), TEXT("Small Road"), { FVector(4975.0, 1300.0, 0.0), FVector(4975.0, 6000.0, 0.0) });
	if (!Street || !Across) return false;
	Network->Rebuild();
	CSCityStreetRoadsTests_Settle(Network);
	TestEqual(TEXT("built whole: error"), Network->LastError, FString());
	const int32 NumLots = Network->LotsForTest().Num();
	TestTrue(FString::Printf(TEXT("built whole: the street's plots (%d)"), NumLots), NumLots >= 16);
	const uint64 AcrossId = CSCityStreetRoadsTests_SplineId(Across);

	auto Flip = [&](const FString& Case, bool bPlots)
	{
		const FIntPoint Was = Network->LotsStartsForTest();
		const uint64 Serial = CSCityStreetRoadsTests_Serial(Network);
		Network->SetSplinePlotsForTest(Across->Spline, bPlots);
		Network->RequestRebuild();
		for (int32 Frame = 0; Frame < 100 && Network->IsUpdatePending(); Frame++) CSCityStreetRoadsTests_TickOnce(Network);
		TestFalse(Case + TEXT(": its build ran"), Network->IsUpdatePending());
		TestTrue(Case + TEXT(": its build waits for its geometry"), Network->IsBuilding());
		TestEqual(Case + TEXT(": the plots wait for the road map"), Network->LotsHeldForTest().X, 1);
		TestEqual(Case + TEXT(": nothing started"), Network->LotsStartsForTest().X, Was.X);
		CSCityStreetRoadsTests_Settle(Network);
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		const FIntPoint Now = Network->LotsStartsForTest();
		const uint64 Written = CSCityStreetRoadsTests_Serial(Network);
		TestEqual(Case + TEXT(": one derive and scan started"), Now.X, Was.X + 1);
		TestEqual(Case + TEXT(": let go once"), Now.Y, Was.Y + 1);
		TestTrue(Case + TEXT(": the road map written"), Written != Serial);
		TestEqual(Case + TEXT(": with the road map as written"), Network->LotsStartSerialForTest(), Written);
		TestTrue(Case + TEXT(": nothing held"), Network->LotsHeldForTest() == FIntVector::ZeroValue);
		const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
		if (!TestTrue(Case + TEXT(": the road map's mirror"), Map && Map->CatchUpMirror())) return;
		const CSRoad::FRoadMapMirror& Mirror = Map->GetMirror();
		int32 Records = 0;
		int32 Wrong = 0;
		for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++)
		{
			const uint32 Flags = Mirror.RoadFlags(Slot);
			if ((Flags & CSRoad::RoadMapFlag::Valid) == 0u || Mirror.RoadGroup(Slot) != AcrossId) continue;
			Records++;
			Wrong += ((Flags & CSRoad::RoadMapFlag::Plots) != 0u) != bPlots ? 1 : 0;
		}
		TestTrue(FString::Printf(TEXT("%s: the road across in the map (%d records)"), *Case, Records), Records > 0);
		TestEqual(Case + TEXT(": its records whose plots flag is not its spline's"), Wrong, 0);
	};
	Flip(TEXT("no plots"), false);
	Flip(TEXT("plots again"), true);
	return true;
}

#endif
