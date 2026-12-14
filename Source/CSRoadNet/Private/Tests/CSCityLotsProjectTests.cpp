// CityEditGpu wave 12 D6a (CSCityLotsGpu.h, Projected; the user's answers of 2026-12-09, Saved/CityEditGpu_Wave12/D/design.md 12): the plots
// near a road are cut or pushed to its setback line, the rest stand as the base has them. Each test sets CSCity.LotsSeatInDerive,
// CSCity.LotsBaseDecoupled, CSCity.LotsFacingField and CSCity.LotsProjectToRoads to 1 by code, CSCity.LotsBasePaintedOnly to 0 (the base over
// cells with nothing painted, as before CityEditGpu_Plan.md item 17; City.LotsBasePaintedOnly turns it to 1), and puts them back after (one
// set with a higher priority, as the console's, skips the test with a warning). A network at the world's origin, no terrain (the ground: its plane), the
// engine's cube as every building (no kit: the least plot Lots.MinWidth, 10 m), no vacancy, no ground. FieldAngle 0 and nothing painted: the
// base is the facing layer (CSCityLotsAttributeMapsTests.cpp): every plot faces +y, its line along x at y = (k + 1/2) 20 m, its plots south of
// it, 18 m deep, their fronts 1.33 m back from it, in 16 m slots from x = 0, 14 m wide; over Lots.BaseArea (0, 0)-(191, 63) the rows k = 1 to
// 3, 12 plots each, the last row's fronts at 68.67 m, nothing north of them. Each test reads the base back before it draws a road and places
// its roads from the base plots' corners. A road's setback lines lie its prefab's half width and the network's setback (3 m) either side of its
// centre line (the two parts of its clearance, CSRoadNetworkActor.cpp; checked against the table the derive reads). After every build
// (CSCityLotsProjectTests_Sound): no plot nearer a road's centre curve than its setback line, every plot a convex quad whose corners are 45 to
// 135 degrees with its rectangle (its middle, front and size) on the base plot's axes, inside it and at least the least width and depth the
// derive keeps (max(Lots.MinWidth, 4 m, 3 widest bays): the user's ruling of 2026-12-07), every two plots a Gap apart (each a centimetre
// spared). The tests take D6a-3 for granted (ACSRoadNetworkActor: no street layer under the switch, City.LotsProjectNoStreet; the rows round
// an edit derived again as far as a neighbour's stage 2 reads, so that every plot derived again then writes no tile; a network with no box
// given its default one round its roads, which it keeps, and with a box of no area none projected and the street layer kept,
// City.LotsProjectDefaultArea). A tunnel cannot be built from splines here (none is anywhere in the suite): the derive reads it as it reads a
// bridge.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Containers/Ticker.h"
#include "CSCityFieldActor.h"
#include "CSCityLayout.h"
#include "CSCityLotsGpu.h"
#include "CSCityLotsInterior.h"
#include "CSCityManualLot.h"
#include "CSMeshWrite.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
// The four switches each test sets to 1, put back after; CityEditGpu_Plan.md item 17, CSCity.LotsBasePaintedOnly set to 0 the same way (the
// base laid over cells with nothing painted, as before the user's ruling of 2026-12-14: these tests paint nothing; City.LotsBasePaintedOnly
// turns it to 1 itself, Set).
class FCSCityLotsProjectTests_Pin
{
public:
	FCSCityLotsProjectTests_Pin()
	{
		for (const TCHAR* Name : { TEXT("CSCity.LotsSeatInDerive"), TEXT("CSCity.LotsBaseDecoupled"), TEXT("CSCity.LotsFacingField"), TEXT("CSCity.LotsProjectToRoads") }) Pin(Name, 1);
		Pin(TEXT("CSCity.LotsBasePaintedOnly"), 0);
	}
	~FCSCityLotsProjectTests_Pin()
	{
		for (const FPin& One : Pins) One.Var->Set(One.Was, ECVF_SetByCode);
	}
	FCSCityLotsProjectTests_Pin(const FCSCityLotsProjectTests_Pin&) = delete;
	FCSCityLotsProjectTests_Pin& operator=(const FCSCityLotsProjectTests_Pin&) = delete;

	// Whether all five are there (else an error) and hold what they were set to (else a warning: one set with a higher priority stays); false:
	// skipped.
	bool Holds(FAutomationTestBase& Test) const
	{
		if (Pins.Num() < 5)
		{
			Test.AddError(TEXT("CSCity.LotsSeatInDerive, CSCity.LotsBaseDecoupled, CSCity.LotsFacingField, CSCity.LotsProjectToRoads or CSCity.LotsBasePaintedOnly is missing"));
			return false;
		}
		for (const FPin& One : Pins)
		{
			if (One.Var->GetInt() == One.Value) continue;
			Test.AddWarning(FString::Printf(TEXT("%s does not hold %d (set with a higher priority): skipped"), One.Name, One.Value));
			return false;
		}
		return true;
	}

	// A pinned switch set to Value from now on (put back after as the others); false, with a warning, where it does not hold it.
	bool Set(FAutomationTestBase& Test, const TCHAR* Name, int32 Value)
	{
		FPin* One = Pins.FindByPredicate([Name](const FPin& Each) { return FCString::Strcmp(Each.Name, Name) == 0; });
		if (!One) return false;
		One->Value = Value;
		One->Var->Set(Value, ECVF_SetByCode);
		if (One->Var->GetInt() == Value) return true;
		Test.AddWarning(FString::Printf(TEXT("%s does not hold %d (set with a higher priority): skipped"), Name, Value));
		return false;
	}

private:
	struct FPin
	{
		const TCHAR* Name = nullptr;
		IConsoleVariable* Var = nullptr;
		int32 Was = 0;
		int32 Value = 0;
	};
	TArray<FPin, TInlineAllocator<5>> Pins;

	void Pin(const TCHAR* Name, int32 Value)
	{
		IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Name);
		if (!Var) return;
		Pins.Add({ Name, Var, Var->GetInt(), Value });
		Var->Set(Value, ECVF_SetByCode);
	}
};

// The switches holding and the road library loaded (else skipped with a warning, or failed with an error).
bool CSCityLotsProjectTests_Begin(FAutomationTestBase& Test, const FCSCityLotsProjectTests_Pin& Pin)
{
	if (!Pin.Holds(Test)) return false;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (Lib.bLoaded) return true;
	Test.AddWarning(Lib.Error + TEXT(" (skipped)"));
	return false;
}

// The engine's cube with Nanite on, as every building: no kit, so no plinth and no bay.
UStaticMesh* CSCityLotsProjectTests_Cube(const TCHAR* Name)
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

// A road of Prefab under the network (its space the world's), straight from point to point, or moved there.
void CSCityLotsProjectTests_Place(ACSRoadSplineActor* Road, const TArray<FVector>& Points)
{
	Road->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::Local);
	for (int32 I = 0; I < Points.Num(); I++) Road->Spline->SetSplinePointType(I, ESplinePointType::Linear, I + 1 == Points.Num());
}

ACSRoadSplineActor* CSCityLotsProjectTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const TArray<FVector>& Points, const TCHAR* Prefab = TEXT("Small Road"))
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = Prefab;
	CSCityLotsProjectTests_Place(Road, Points);
	return Road;
}

// A building placed by hand, W by D cm, its footprint's middle at Middle, facing +y, on the ground; its plot its footprint (no setback).
FCSCityManualLot CSCityLotsProjectTests_Lot(const FVector2D& Middle, double W, double D)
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

// How far a road of Prefab keeps the plots from its centre line, where its setback lines lie (cm): half its default width and the network's
// setback.
double CSCityLotsProjectTests_Reach(const ACSRoadNetworkActor* Network, const TCHAR* Prefab)
{
	return ACSRoadNetworkActor::RoadWidth(Network, Prefab) * 0.5 + double(Network->Lots.Setback) * 100.0;
}

// Tests that the table the derive reads grows a road of Prefab by Reach (its clearance's two parts; the road map gives a prefab its id when a
// road of it first comes).
void CSCityLotsProjectTests_CheckReach(FAutomationTestBase& Test, const ACSRoadNetworkActor* Network, const TCHAR* Prefab, double Reach)
{
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	const TArray<FVector4f> Clearance = Network->LotsClearanceForTest();
	double Table = -1.0;
	for (uint32 Id = 0; Map && Id < Map->NumPrefabs() && int32(Id) < Clearance.Num(); Id++) if (Map->PrefabName(Id) == Prefab) Table = double(Clearance[int32(Id)].X) + double(Clearance[int32(Id)].Y);
	Test.TestTrue(FString::Printf(TEXT("the derive grows a %s to its setback lines, %.2f cm off its centre line (its table: %.2f)"), Prefab, Reach, Table),
		Reach > 100.0 && FMath::Abs(Table - Reach) < 0.05);
}

// A road the network's map holds, as the derive reads it: its centre curve (curve 0, world cm) at 64 even steps of its parameter, its flags
// (CSRoad::RoadMapFlag) and how far its setback lines lie from it (its prefab's clearance's two parts, what the derive grows its chords by).
struct FCSCityLotsProjectTests_MapRoad
{
	TArray<FVector2D> Points;
	uint32 Flags = 0;
	double Reach = 0.0;
};

// The roads the network's map holds whose boxes meet Box (world cm), its mirror caught up (waits for the GPU): those whose prefab has a
// clearance in the derive's table (the derive skips the rest). None without a map.
TArray<FCSCityLotsProjectTests_MapRoad> CSCityLotsProjectTests_MapRoads(const ACSRoadNetworkActor* Network, const FBox2D& Box)
{
	TArray<FCSCityLotsProjectTests_MapRoad> Out;
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	if (!Map || !Map->CatchUpMirror()) return Out;
	const CSRoad::FRoadMapMirror& Mirror = Map->GetMirror();
	const TArray<FVector4f> Clearance = Network->LotsClearanceForTest();
	TArray<uint32> Slots;
	Mirror.RoadsIn(Box, Slots);
	for (const uint32 Slot : Slots)
	{
		// Its prefab's id: its record's first row's w (CSRoadMapCommon.ush).
		const float W = Mirror.Roads[int32(Slot * CSRoad::RoadMapRoadStride)].W;
		uint32 Prefab = 0;
		FMemory::Memcpy(&Prefab, &W, sizeof(Prefab));
		if (!Clearance.IsValidIndex(int32(Prefab)) || Clearance[int32(Prefab)].W != 0.0f) continue;
		FCSCityLotsProjectTests_MapRoad& Road = Out.AddDefaulted_GetRef();
		Road.Flags = Mirror.RoadFlags(Slot);
		Road.Reach = double(Clearance[int32(Prefab)].X) + double(Clearance[int32(Prefab)].Y);
		FVector K[4];
		Mirror.RoadCurve(Slot, 0u, K);
		for (int32 S = 0; S <= 64; S++)
		{
			const double T = double(S) / 64.0;
			const double U = 1.0 - T;
			Road.Points.Add(FVector2D(K[0] * (U * U * U) + K[1] * (3.0 * U * U * T) + K[2] * (3.0 * U * T * T) + K[3] * (T * T * T)));
		}
	}
	return Out;
}

// How near a plot comes to segment AB (0 where they meet).
double CSCityLotsProjectTests_Gap(const CSCity::FPolygon& Plot, const FVector2D& A, const FVector2D& B)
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
double CSCityLotsProjectTests_Apart(const CSCity::FPolygon& A, const CSCity::FPolygon& B)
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

// A plot for a message.
FString CSCityLotsProjectTests_Say(const CSCity::FLot& Lot)
{
	FString Corners;
	for (const FVector2D& C : Lot.Corners) Corners += FString::Printf(TEXT(" (%.2f, %.2f)"), C.X, C.Y);
	return FString::Printf(TEXT("plot %llx at (%.2f, %.2f), %.2f by %.2f cm, facing (%.3f, %.3f), corners%s"), Lot.Id, Lot.Centre.X, Lot.Centre.Y, Lot.Width, Lot.Depth, Lot.Front.X,
		Lot.Front.Y, *Corners);
}

// Whether point P lies in the counter-clockwise convex polygon Q, Tolerance cm spared.
bool CSCityLotsProjectTests_In(const CSCity::FPolygon& Q, const FVector2D& P, double Tolerance)
{
	for (int32 I = 0; I < Q.Num(); I++)
	{
		const FVector2D A = Q[I];
		const FVector2D E = Q[(I + 1) % Q.Num()] - A;
		const double Len = E.Size();
		if (Len < 1.0e-6) continue;
		if (FVector2D::CrossProduct(E, P - A) / Len < -Tolerance) return false;
	}
	return true;
}

// What is wrong with a plot's shape (empty: nothing): four corners counter-clockwise, each side a centimetre long or more, each corner 45 to
// 135 degrees (CSCityLots.usf's LotsShapeValid); its front a unit vector along the base plot's axes (x or y: FieldAngle 0); at least MinWidth
// by MinDepth and its rectangle (its middle, front and size) inside its corners, each a centimetre spared.
FString CSCityLotsProjectTests_Wrong(const CSCity::FLot& Lot, double MinWidth, double MinDepth)
{
	const CSCity::FPolygon& Q = Lot.Corners;
	if (Q.Num() != 4) return FString::Printf(TEXT("%d corners"), Q.Num());
	for (int32 I = 0; I < 4; I++)
	{
		const FVector2D In = Q[I] - Q[(I + 3) % 4];
		const FVector2D Out = Q[(I + 1) % 4] - Q[I];
		const double LenIn = In.Size();
		const double LenOut = Out.Size();
		if (LenIn < 1.0 || LenOut < 1.0) return FString::Printf(TEXT("a side %.2f cm long"), FMath::Min(LenIn, LenOut));
		if (FVector2D::CrossProduct(In, Out) <= 0.0) return FString::Printf(TEXT("corner %d not convex counter-clockwise"), I);
		const double Cos = FVector2D::DotProduct(In, Out) / (LenIn * LenOut);
		if (FMath::Abs(Cos) > 0.7072 + 1.0e-3) return FString::Printf(TEXT("corner %d of %.1f degrees"), I, 180.0 - FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(Cos, -1.0, 1.0))));
	}
	if (FMath::Abs(Lot.Front.Size() - 1.0) > 1.0e-4 || FMath::Max(FMath::Abs(Lot.Front.X), FMath::Abs(Lot.Front.Y)) < 1.0 - 1.0e-4) return TEXT("its front off the base plot's axes");
	if (Lot.Width < MinWidth - 1.0 || Lot.Depth < MinDepth - 1.0) return FString::Printf(TEXT("narrower or shallower than %.0f by %.0f cm"), MinWidth, MinDepth);
	const FVector2D Along(Lot.Front.Y, -Lot.Front.X);
	for (const double Ahead : { -0.5, 0.5 }) for (const double Aside : { -0.5, 0.5 })
	{
		const FVector2D P = Lot.Centre + Lot.Front * (Lot.Depth * Ahead) + Along * (Lot.Width * Aside);
		if (!CSCityLotsProjectTests_In(Q, P, 1.0)) return FString::Printf(TEXT("its rectangle's corner (%.2f, %.2f) outside its corners"), P.X, P.Y);
	}
	return FString();
}

// A test's level: the field, and a network at the world's origin building its batch buildings in 64 m tiles, every plot built (no vacancy),
// its base the facing layer over Area (m); the cube as every building; built once with no road, its base laid out once and read back; what the
// derive keeps (cm): its Gap, the least width and depth of a piece, how far an edge is pushed at most (ProjectReach).
struct FCSCityLotsProjectTests_Scene
{
	UWorld* World = nullptr;
	ACSCityFieldActor* Field = nullptr;
	ACSRoadNetworkActor* Network = nullptr;
	TArray<CSCity::FLot> Base;
	double Gap = 0.0;
	double MinWidth = 0.0;
	double MinDepth = 0.0;
	double Reach = 0.0;
};

// Tests what every build leaves (at the top of this file); MinRoads: the roads the map holds round the plots at least (the tests' own).
void CSCityLotsProjectTests_Sound(FAutomationTestBase& Test, const TCHAR* What, const FCSCityLotsProjectTests_Scene& Scene, const TArray<CSCity::FLot>& Lots, int32 MinRoads)
{
	FBox2D Box(ForceInit);
	for (const CSCity::FLot& Lot : Lots) Box += FBox2D(Lot.Corners);
	const TArray<FCSCityLotsProjectTests_MapRoad> Roads = Box.bIsValid ? CSCityLotsProjectTests_MapRoads(Scene.Network, Box.ExpandBy(10000.0)) : TArray<FCSCityLotsProjectTests_MapRoad>();
	Test.TestTrue(FString::Printf(TEXT("%s: roads the map holds round the plots (%d)"), What, Roads.Num()), Roads.Num() >= MinRoads);
	int32 Into = 0;
	int32 Wrong = 0;
	for (const CSCity::FLot& Lot : Lots)
	{
		for (const FCSCityLotsProjectTests_MapRoad& Road : Roads)
		{
			double Gap = TNumericLimits<double>::Max();
			for (int32 I = 0; I + 1 < Road.Points.Num(); I++) Gap = FMath::Min(Gap, CSCityLotsProjectTests_Gap(Lot.Corners, Road.Points[I], Road.Points[I + 1]));
			if (Gap >= Road.Reach - 1.0) continue;
			if (Into++ < 4) Test.AddInfo(FString::Printf(TEXT("%s: %s, %.2f cm from a road's centre curve (its setback line %.2f)"), What, *CSCityLotsProjectTests_Say(Lot), Gap, Road.Reach));
			break;
		}
		const FString Why = CSCityLotsProjectTests_Wrong(Lot, Scene.MinWidth, Scene.MinDepth);
		if (Why.IsEmpty()) continue;
		if (Wrong++ < 4) Test.AddInfo(FString::Printf(TEXT("%s: %s: %s"), What, *CSCityLotsProjectTests_Say(Lot), *Why));
	}
	Test.TestEqual(FString::Printf(TEXT("%s: plots inside a road's setback line"), What), Into, 0);
	Test.TestEqual(FString::Printf(TEXT("%s: plots of a shape the derive does not build"), What), Wrong, 0);
	int32 Near = 0;
	for (int32 I = 0; I < Lots.Num(); I++)
	{
		const FBox2D Grown = FBox2D(Lots[I].Corners).ExpandBy(Scene.Gap);
		for (int32 J = I + 1; J < Lots.Num(); J++)
		{
			if (!Grown.Intersect(FBox2D(Lots[J].Corners))) continue;
			const double Apart = CSCityLotsProjectTests_Apart(Lots[I].Corners, Lots[J].Corners);
			if (Apart >= Scene.Gap - 1.0) continue;
			if (Near++ < 4) Test.AddInfo(FString::Printf(TEXT("%s: %s %.2f cm from %s"), What, *CSCityLotsProjectTests_Say(Lots[I]), Apart, *CSCityLotsProjectTests_Say(Lots[J])));
		}
	}
	Test.TestEqual(FString::Printf(TEXT("%s: plots within a Gap of another"), What), Near, 0);
}

// What differs (empty: nothing) between plot Was of the base and the plot of its id standing among Lots: its corners (in any order), middle,
// width and depth within a hundredth of a centimetre, its front the same way.
FString CSCityLotsProjectTests_AsBase(const TArray<CSCity::FLot>& Lots, const CSCity::FLot& Was)
{
	const CSCity::FLot* Now = Lots.FindByPredicate([&Was](const CSCity::FLot& One) { return One.Id == Was.Id; });
	if (!Now) return FString::Printf(TEXT("plot %llx gone"), Was.Id);
	constexpr double Tolerance = 0.01;
	bool bSame = Now->Corners.Num() == Was.Corners.Num() && Now->Centre.Equals(Was.Centre, Tolerance) && FMath::Abs(Now->Width - Was.Width) <= Tolerance
		&& FMath::Abs(Now->Depth - Was.Depth) <= Tolerance && Now->Front.GetSafeNormal().Equals(Was.Front.GetSafeNormal(), 1.0e-5);
	for (const FVector2D& P : Was.Corners) bSame = bSame && Now->Corners.ContainsByPredicate([&P](const FVector2D& C) { return C.Equals(P, Tolerance); });
	return bSame ? FString() : FString::Printf(TEXT("%s; the base's %s"), *CSCityLotsProjectTests_Say(*Now), *CSCityLotsProjectTests_Say(Was));
}

// Two sets of plots of the same ids, each as the other has it (CSCityLotsProjectTests_AsBase); the first difference in OutWhy.
bool CSCityLotsProjectTests_SameShapes(const TArray<CSCity::FLot>& Lots, const TArray<CSCity::FLot>& Was, FString& OutWhy)
{
	OutWhy.Reset();
	if (Lots.Num() != Was.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), Lots.Num(), Was.Num());
		return false;
	}
	for (const CSCity::FLot& One : Was)
	{
		OutWhy = CSCityLotsProjectTests_AsBase(Lots, One);
		if (!OutWhy.IsEmpty()) return false;
	}
	return true;
}

// Every field of two plots bit for bit; what differs first, for the message.
bool CSCityLotsProjectTests_SameLot(const CSCity::FLot& A, const CSCity::FLot& B, FString& OutWhy)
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

// A copy of Lots in a fixed order, whatever order they were read in: by id, then by middle.
TArray<CSCity::FLot> CSCityLotsProjectTests_Sorted(TArray<CSCity::FLot> Lots)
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
bool CSCityLotsProjectTests_Same(const TArray<CSCity::FLot>& InA, const TArray<CSCity::FLot>& InB, FString& OutWhy)
{
	OutWhy.Reset();
	const TArray<CSCity::FLot> A = CSCityLotsProjectTests_Sorted(InA);
	const TArray<CSCity::FLot> B = CSCityLotsProjectTests_Sorted(InB);
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++) if (!CSCityLotsProjectTests_SameLot(A[I], B[I], OutWhy)) return false;
	return true;
}

// How many of Was stand among Lots as they were, bit for bit (by id); the first that does not, in OutWhy.
int32 CSCityLotsProjectTests_Kept(const TArray<CSCity::FLot>& Lots, const TArray<CSCity::FLot>& Was, FString& OutWhy)
{
	OutWhy.Reset();
	int32 Kept = 0;
	for (const CSCity::FLot& Lot : Was)
	{
		const CSCity::FLot* Now = Lots.FindByPredicate([&Lot](const CSCity::FLot& Other) { return Other.Id == Lot.Id; });
		FString One;
		if (Now && CSCityLotsProjectTests_SameLot(*Now, Lot, One)) Kept++;
		else if (OutWhy.IsEmpty()) OutWhy = Now ? One : FString::Printf(TEXT("plot %llx gone"), Lot.Id);
	}
	return Kept;
}

TSet<uint64> CSCityLotsProjectTests_Ids(const TArray<CSCity::FLot>& Lots)
{
	TSet<uint64> Out;
	for (const CSCity::FLot& Lot : Lots) Out.Add(Lot.Id);
	return Out;
}

// What differs (empty: nothing) between plot Id as it stands among Lots and a piece with corners Expected (in any order), its rectangle's
// middle Centre, its front Front and its size Width by Depth, each within a centimetre.
FString CSCityLotsProjectTests_Differs(const TArray<CSCity::FLot>& Lots, uint64 Id, const TArray<FVector2D>& Expected, const FVector2D& Centre, const FVector2D& Front,
	double Width, double Depth)
{
	const CSCity::FLot* Lot = Lots.FindByPredicate([Id](const CSCity::FLot& One) { return One.Id == Id; });
	if (!Lot) return FString::Printf(TEXT("plot %llx gone"), Id);
	constexpr double Tolerance = 1.0;
	bool bSame = Lot->Corners.Num() == Expected.Num() && FVector2D::Distance(Lot->Centre, Centre) <= Tolerance && Lot->Front.Equals(Front, 1.0e-3)
		&& FMath::Abs(Lot->Width - Width) <= Tolerance && FMath::Abs(Lot->Depth - Depth) <= Tolerance;
	for (const FVector2D& P : Expected) bSame = bSame && Lot->Corners.ContainsByPredicate([&P](const FVector2D& C) { return FVector2D::Distance(C, P) <= Tolerance; });
	if (bSame) return FString();
	FString Wanted;
	for (const FVector2D& P : Expected) Wanted += FString::Printf(TEXT(" (%.2f, %.2f)"), P.X, P.Y);
	return FString::Printf(TEXT("%s; expected at (%.2f, %.2f), %.2f by %.2f cm, facing (%.0f, %.0f), corners%s"), *CSCityLotsProjectTests_Say(*Lot), Centre.X, Centre.Y, Width, Depth,
		Front.X, Front.Y, *Wanted);
}

// The same for a piece that is the rectangle Box facing Front (its width along x facing +y or -y, along y facing +x or -x).
FString CSCityLotsProjectTests_DiffersBox(const TArray<CSCity::FLot>& Lots, uint64 Id, const FBox2D& Box, const FVector2D& Front)
{
	const FVector2D Size = Box.GetSize();
	const bool bAcross = FMath::Abs(Front.X) > 0.5;
	return CSCityLotsProjectTests_Differs(Lots, Id, { Box.Min, FVector2D(Box.Max.X, Box.Min.Y), Box.Max, FVector2D(Box.Min.X, Box.Max.Y) }, Box.GetCenter(), Front,
		bAcross ? Size.Y : Size.X, bAcross ? Size.X : Size.Y);
}

// Tests that each base plot of Rows stands as Expect says (what differs: empty, nothing), telling the first few that do not.
void CSCityLotsProjectTests_ExpectAll(FAutomationTestBase& Test, const TCHAR* What, const TArray<CSCity::FLot>& Rows, TFunctionRef<FString(const CSCity::FLot&)> Expect)
{
	int32 Wrong = 0;
	for (const CSCity::FLot& Was : Rows)
	{
		const FString Why = Expect(Was);
		if (Why.IsEmpty()) continue;
		if (Wrong++ < 4) Test.AddInfo(FString::Printf(TEXT("%s: %s"), What, *Why));
	}
	Test.TestEqual(FString::Printf(TEXT("%s: plots not so (of %d)"), What, Rows.Num()), Wrong, 0);
}

// A plot's front's y (its box's top: the base plots face +y).
double CSCityLotsProjectTests_FrontY(const CSCity::FLot& Lot)
{
	return FBox2D(Lot.Corners).Max.Y;
}

// The base plots whose fronts lie within a centimetre of FrontY, west to east.
TArray<CSCity::FLot> CSCityLotsProjectTests_Row(const TArray<CSCity::FLot>& Base, double FrontY)
{
	TArray<CSCity::FLot> Out = Base.FilterByPredicate([FrontY](const CSCity::FLot& Lot) { return FMath::Abs(CSCityLotsProjectTests_FrontY(Lot) - FrontY) < 1.0; });
	Out.Sort([](const CSCity::FLot& A, const CSCity::FLot& B) { return A.Centre.X < B.Centre.X; });
	return Out;
}

// The last row: the frontmost (nothing north of it), west to east.
TArray<CSCity::FLot> CSCityLotsProjectTests_LastRow(const TArray<CSCity::FLot>& Base)
{
	double FrontY = -TNumericLimits<double>::Max();
	for (const CSCity::FLot& Lot : Base) FrontY = FMath::Max(FrontY, CSCityLotsProjectTests_FrontY(Lot));
	return CSCityLotsProjectTests_Row(Base, FrontY);
}

// The base plots of every row behind the last.
TArray<CSCity::FLot> CSCityLotsProjectTests_Behind(const TArray<CSCity::FLot>& Base, const CSCity::FLot& Last)
{
	const double FrontY = CSCityLotsProjectTests_FrontY(Last);
	return Base.FilterByPredicate([FrontY](const CSCity::FLot& Lot) { return CSCityLotsProjectTests_FrontY(Lot) < FrontY - 1.0; });
}

// The base plots of Like's slot in every row (their middles within a centimetre of its x), south to north.
TArray<CSCity::FLot> CSCityLotsProjectTests_Column(const TArray<CSCity::FLot>& Base, const CSCity::FLot& Like)
{
	const double X = Like.Centre.X;
	TArray<CSCity::FLot> Out = Base.FilterByPredicate([X](const CSCity::FLot& Lot) { return FMath::Abs(Lot.Centre.X - X) < 1.0; });
	Out.Sort([](const CSCity::FLot& A, const CSCity::FLot& B) { return A.Centre.Y < B.Centre.Y; });
	return Out;
}

// A build as an edit asks for it, landed (its writes too); false: an error.
bool CSCityLotsProjectTests_Build(FAutomationTestBase& Test, const TCHAR* What, ACSRoadNetworkActor* Network)
{
	Network->Rebuild();
	CSMeshWrite::LandMeshWrites();
	return Test.TestEqual(FString::Printf(TEXT("%s: error"), What), Network->LastError, FString());
}

// Every plot derived again, landed: no tile written (what the builds derived is what a derive from scratch gives).
void CSCityLotsProjectTests_Rederive(FAutomationTestBase& Test, const TCHAR* What, ACSRoadNetworkActor* Network)
{
	Network->RederiveAllLotsForTest();
	CSMeshWrite::LandMeshWrites();
	Test.TestEqual(FString::Printf(TEXT("%s: every plot derived again: tiles written"), What), Network->BuildingTilesRebuilt, 0);
}

bool CSCityLotsProjectTests_Make(FAutomationTestBase& Test, const TCHAR* Mesh, const FBox2D& Area, int32 Plots, FCSCityLotsProjectTests_Scene& Out)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("editor world"), World)) return false;
	Out.World = World;
	Out.Field = World->SpawnActor<ACSCityFieldActor>();
	if (!Test.TestNotNull(TEXT("field"), Out.Field)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!Test.TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->bBatchBuildings = true;
	Network->bBuildGround = false;
	Network->Lots.MinWidth = 10.0f;
	Network->Lots.Setback = 3.0f;
	Network->Lots.Vacancy = 0.0f;
	Network->Lots.bFillBlocks = false;
	Network->Lots.bReslot = false;
	Network->Lots.FieldAngle = 0.0f;
	Network->Lots.FieldWave = 0.0f;
	Network->Lots.BaseArea = Area;
	if (UStaticMesh* House = CSCityLotsProjectTests_Cube(Mesh)) Network->BuildingMeshes = { House };
	Out.Network = Network;
	if (!CSCityLotsProjectTests_Build(Test, TEXT("built"), Network)) return false;
	Test.TestEqual(TEXT("built: the base laid out once"), Network->LotBasesForTest(), 1);
	const CSCity::FLotsGpu* Gpu = Network->CurrentLotsGpu();
	if (!Test.TestNotNull(TEXT("built: the plots on the GPU"), Gpu)) return false;
	const CSCity::FLotsGpuSettings& Settings = Gpu->GetSettings();
	Out.Gap = Settings.Gap;
	Out.MinWidth = Settings.MinWidth;
	Out.MinDepth = Settings.MinDepth;
	Out.Reach = Settings.ProjectReach;
	// The least piece Lots.MinWidth each way at least (no bay: the cube), a push a Gap and the least depth at most (the user's answer 1).
	Test.TestTrue(FString::Printf(TEXT("built: the least piece %.0f by %.0f cm (Lots.MinWidth, 10 m, at least)"), Out.MinWidth, Out.MinDepth), Out.MinWidth >= 999.99 && Out.MinDepth >= 999.99);
	Test.TestTrue(FString::Printf(TEXT("built: a push %.0f cm at most, a Gap (%.0f) and the least depth"), Out.Reach, Out.Gap), FMath::Abs(Out.Reach - (Out.Gap + Out.MinDepth)) < 0.01);
	Out.Base = Network->InteriorLotsForTest(true);
	Test.TestEqual(TEXT("built: base plots"), Out.Base.Num(), Plots);
	// The facing layer as the tests take it: plots 14 by 18 m facing +y.
	int32 Odd = 0;
	for (const CSCity::FLot& Lot : Out.Base)
	{
		const FVector2D Size = FBox2D(Lot.Corners).GetSize();
		if (Lot.Corners.Num() == 4 && Lot.Front.Equals(FVector2D(0.0, 1.0), 1.0e-4) && FMath::Abs(Size.X - 1400.0) < 1.0 && FMath::Abs(Size.Y - 1800.0) < 1.0
			&& FMath::Abs(Lot.Width - 1400.0) < 1.0 && FMath::Abs(Lot.Depth - 1800.0) < 1.0) continue;
		if (Odd++ < 4) Test.AddInfo(FString::Printf(TEXT("built: %s"), *CSCityLotsProjectTests_Say(Lot)));
	}
	if (!Test.TestEqual(TEXT("built: base plots not 14 by 18 m facing +y (the facing layer, nothing painted)"), Odd, 0)) return false;
	const TArray<CSCity::FLot> Lots = Network->LotsForTest();
	CSCityLotsProjectTests_Sound(Test, TEXT("built"), Out, Lots, 0);
	FString Why;
	const bool bSame = CSCityLotsProjectTests_SameShapes(Lots, Out.Base, Why);
	Test.TestTrue(FString::Printf(TEXT("built: no road, every plot as the base has it (%s)"), *Why), bSame);
	return bSame;
}

// Whether a build, an update asked for, the plots or the writes are still on their way.
bool CSCityLotsProjectTests_Busy(const ACSRoadNetworkActor* Network)
{
	return Network->IsBuilding() || Network->IsUpdatePending() || Network->IsGroundScanPendingForTest() || Network->IsLotsPendingForTest() || CSMeshWrite::MeshWritesInFlight() > 0;
}

// Ticks as the editor runs them (the render thread and the GPU given a moment each) until nothing is on its way, then a few more (an edit
// settles in ticks).
void CSCityLotsProjectTests_Settle(ACSRoadNetworkActor* Network)
{
	int32 Idle = 0;
	for (int32 Frame = 0; Frame < 3000 && Idle < 30; Frame++)
	{
		Network->Tick(0.0f);
		FTSTicker::GetCoreTicker().Tick(0.0f);
		FlushRenderingCommands();
		FPlatformProcess::Sleep(0.002f);
		Idle = CSCityLotsProjectTests_Busy(Network) ? 0 : Idle + 1;
	}
}
}

// A road slanting 5 degrees over the last row's fronts: its setback line 40 cm north of the first plot's front-left corner, falling to the east,
// so that from the first plot's front-right corner on it crosses the row's fronts deeper and deeper. Each plot it crosses no deeper than the
// least depth leaves, and in front by no more than a push reaches, stands with its front's corners on the line (cut back to it; the first:
// its right corner cut, its left pushed on to it), along its sides, its back where it was, facing +y (the road), as wide as it was and as deep
// as the rectangle inscribed in it (to its deeper front corner). Every plot derived again writes no tile. Taken away: every plot as the base
// has it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsProjectCutTest, "PCGPlugins.CSRoadNet.City.LotsProjectCut",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsProjectCutTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsProjectTests_Pin Pin;
	if (!CSCityLotsProjectTests_Begin(*this, Pin)) return true;
	FCSCityLotsProjectTests_Scene Scene;
	if (!CSCityLotsProjectTests_Make(*this, TEXT("SM_CSCityLotsProjectCut"), FBox2D(FVector2D(0.0, 0.0), FVector2D(191.0, 63.0)), 36, Scene)) return false;
	ACSRoadNetworkActor* Network = Scene.Network;
	const TArray<CSCity::FLot> Last = CSCityLotsProjectTests_LastRow(Scene.Base);
	if (!TestEqual(TEXT("the last row's plots"), Last.Num(), 12)) return false;
	const double FrontY = CSCityLotsProjectTests_FrontY(Last[0]);
	const double Reach = CSCityLotsProjectTests_Reach(Network, TEXT("Small Road"));
	// The setback line, and the centre line Reach north of it, square to it.
	const double Angle = FMath::DegreesToRadians(5.0);
	const double Slope = FMath::Tan(Angle);
	const double X0 = FBox2D(Last[0].Corners).Min.X;
	auto LineY = [FrontY, Slope, X0](double X) { return FrontY + 40.0 - Slope * (X - X0); };
	const double Rise = Reach / FMath::Cos(Angle);
	ACSRoadSplineActor* Road = CSCityLotsProjectTests_Road(Scene.World, Network, { FVector(-4000.0, LineY(-4000.0) + Rise, 0.0), FVector(23000.0, LineY(23000.0) + Rise, 0.0) });
	if (!TestNotNull(TEXT("road"), Road)) return false;
	if (!CSCityLotsProjectTests_Build(*this, TEXT("road"), Network)) return false;
	CSCityLotsProjectTests_CheckReach(*this, Network, TEXT("Small Road"), Reach);
	const TArray<CSCity::FLot> Lots = Network->LotsForTest();
	CSCityLotsProjectTests_Sound(*this, TEXT("road"), Scene, Lots, 1);
	const TArray<CSCity::FLot> Crossed = Last.FilterByPredicate([&](const CSCity::FLot& Was)
	{
		const FBox2D Box(Was.Corners);
		const double Left = FrontY - LineY(Box.Min.X);
		const double Right = FrontY - LineY(Box.Max.X);
		return FMath::Max(Left, Right) <= Was.Depth - Scene.MinDepth - 1.0 && FMath::Min(Left, Right) >= 1.0 - Scene.Reach;
	});
	TestTrue(FString::Printf(TEXT("road: plots of the last row it crosses within reach (%d)"), Crossed.Num()), Crossed.Num() >= 4);
	CSCityLotsProjectTests_ExpectAll(*this, TEXT("road: their fronts' corners on its setback line, facing it"), Crossed, [&](const CSCity::FLot& Was)
	{
		const FBox2D Box(Was.Corners);
		const FVector2D Left(Box.Min.X, LineY(Box.Min.X));
		const FVector2D Right(Box.Max.X, LineY(Box.Max.X));
		const double Front = FMath::Min(Left.Y, Right.Y);
		return CSCityLotsProjectTests_Differs(Lots, Was.Id, { Box.Min, FVector2D(Box.Max.X, Box.Min.Y), Right, Left }, FVector2D(Box.GetCenter().X, 0.5 * (Box.Min.Y + Front)),
			FVector2D(0.0, 1.0), Box.GetSize().X, Front - Box.Min.Y);
	});
	CSCityLotsProjectTests_Rederive(*this, TEXT("road"), Network);

	// Taken away.
	Road->Destroy();
	if (!CSCityLotsProjectTests_Build(*this, TEXT("taken away"), Network)) return false;
	FString Why;
	const bool bSame = CSCityLotsProjectTests_SameShapes(Network->LotsForTest(), Scene.Base, Why);
	TestTrue(FString::Printf(TEXT("taken away: every plot as the base has it (%s)"), *Why), bSame);
	return true;
}

// A street along +x whose setback line lies 6 m north of the last row's fronts: each plot of the row pushed on to it (its front 6 m north, its
// sides along their lines, its back where it was, facing it), the other rows as the base has them. Dragged so that its line lies 25 m north
// (past ProjectReach, 12 m): every plot as the base has it. Back: every plot as at 6 m, bit for bit. A building placed by hand in front of the
// row's fourth plot, between its front and the line (6 by 2 m, 2 m north of the front): that plot not pushed (as the base has it), its
// neighbours pushed, nothing on the building's ground. Taken out: every plot as at 6 m, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsProjectExtendTest, "PCGPlugins.CSRoadNet.City.LotsProjectExtend",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsProjectExtendTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsProjectTests_Pin Pin;
	if (!CSCityLotsProjectTests_Begin(*this, Pin)) return true;
	FCSCityLotsProjectTests_Scene Scene;
	if (!CSCityLotsProjectTests_Make(*this, TEXT("SM_CSCityLotsProjectExtend"), FBox2D(FVector2D(0.0, 0.0), FVector2D(191.0, 63.0)), 36, Scene)) return false;
	ACSRoadNetworkActor* Network = Scene.Network;
	const TArray<CSCity::FLot> Last = CSCityLotsProjectTests_LastRow(Scene.Base);
	if (!TestEqual(TEXT("the last row's plots"), Last.Num(), 12)) return false;
	const TArray<CSCity::FLot> Behind = CSCityLotsProjectTests_Behind(Scene.Base, Last[0]);
	const double FrontY = CSCityLotsProjectTests_FrontY(Last[0]);
	const double Reach = CSCityLotsProjectTests_Reach(Network, TEXT("Small Road"));
	// The street's centre line where its setback line lies Ahead north of the last row's fronts.
	auto Along = [FrontY, Reach](double Ahead) -> TArray<FVector> { return { FVector(-4000.0, FrontY + Ahead + Reach, 0.0), FVector(23000.0, FrontY + Ahead + Reach, 0.0) }; };
	const double Line = FrontY + 600.0;
	// A plot of the last row pushed on to the line.
	auto Pushed = [Line](const TArray<CSCity::FLot>& Lots, const CSCity::FLot& Was)
	{
		const FBox2D Box(Was.Corners);
		return CSCityLotsProjectTests_DiffersBox(Lots, Was.Id, FBox2D(Box.Min, FVector2D(Box.Max.X, Line)), FVector2D(0.0, 1.0));
	};
	ACSRoadSplineActor* Street = CSCityLotsProjectTests_Road(Scene.World, Network, Along(600.0));
	if (!TestNotNull(TEXT("street"), Street)) return false;
	if (!CSCityLotsProjectTests_Build(*this, TEXT("6 m"), Network)) return false;
	CSCityLotsProjectTests_CheckReach(*this, Network, TEXT("Small Road"), Reach);
	const TArray<CSCity::FLot> At6 = Network->LotsForTest();
	CSCityLotsProjectTests_Sound(*this, TEXT("6 m"), Scene, At6, 1);
	CSCityLotsProjectTests_ExpectAll(*this, TEXT("6 m: the last row pushed on to its setback line"), Last, [&](const CSCity::FLot& Was) { return Pushed(At6, Was); });
	CSCityLotsProjectTests_ExpectAll(*this, TEXT("6 m: the rows behind as the base"), Behind, [&](const CSCity::FLot& Was) { return CSCityLotsProjectTests_AsBase(At6, Was); });
	CSCityLotsProjectTests_Rederive(*this, TEXT("6 m"), Network);

	// 25 m north: past what a push reaches.
	CSCityLotsProjectTests_Place(Street, Along(2500.0));
	if (!CSCityLotsProjectTests_Build(*this, TEXT("25 m"), Network)) return false;
	CSCityLotsProjectTests_Sound(*this, TEXT("25 m"), Scene, Network->LotsForTest(), 1);
	FString Why;
	bool bSame = CSCityLotsProjectTests_SameShapes(Network->LotsForTest(), Scene.Base, Why);
	TestTrue(FString::Printf(TEXT("25 m: every plot as the base has it (%s)"), *Why), bSame);

	// Back.
	CSCityLotsProjectTests_Place(Street, Along(600.0));
	if (!CSCityLotsProjectTests_Build(*this, TEXT("back"), Network)) return false;
	bSame = CSCityLotsProjectTests_Same(Network->LotsForTest(), At6, Why);
	TestTrue(FString::Printf(TEXT("back: every plot as at 6 m, bit for bit (%s)"), *Why), bSame);

	// A building placed by hand in front of the fourth plot.
	const CSCity::FLot& Fourth = Last[3];
	const FCSCityManualLot Lot = CSCityLotsProjectTests_Lot(FVector2D(Fourth.Centre.X, FrontY + 300.0), 600.0, 200.0);
	const int64 Id = Scene.Field->AddManualLot(Lot);
	if (!CSCityLotsProjectTests_Build(*this, TEXT("placed"), Network)) return false;
	const TArray<CSCity::FLot> Placed = Network->LotsForTest();
	CSCityLotsProjectTests_Sound(*this, TEXT("placed"), Scene, Placed, 1);
	const FString Kept = CSCityLotsProjectTests_AsBase(Placed, Fourth);
	TestTrue(FString::Printf(TEXT("placed: the fourth plot not pushed, as the base has it (%s)"), *Kept), Kept.IsEmpty());
	CSCityLotsProjectTests_ExpectAll(*this, TEXT("placed: its neighbours pushed on to the line"), { Last[2], Last[4] }, [&](const CSCity::FLot& Was) { return Pushed(Placed, Was); });
	// What a building placed by hand keeps plots off: its plot grown by half a Gap (two centimetres spared).
	const CSCity::FPolygon Ground = CSCity::Grow(Lot.Corners, Scene.Gap * 0.5 - 2.0);
	int32 OnGround = 0;
	for (const CSCity::FLot& One : Placed) OnGround += CSCity::Overlap(One.Corners, Ground) ? 1 : 0;
	TestEqual(TEXT("placed: plots on the building's ground"), OnGround, 0);
	CSCityLotsProjectTests_Rederive(*this, TEXT("placed"), Network);

	// Taken out.
	TestTrue(TEXT("taken out"), Scene.Field->RemoveManualLot(Id));
	if (!CSCityLotsProjectTests_Build(*this, TEXT("taken out"), Network)) return false;
	bSame = CSCityLotsProjectTests_Same(Network->LotsForTest(), At6, Why);
	TestTrue(FString::Printf(TEXT("taken out: every plot as at 6 m, bit for bit (%s)"), *Why), bSame);
	return true;
}

// Two streets north to south through every row: the first's east setback line 2 m into the third slot's plots, the second's west line 3 m east
// of the ninth slot's. The third slot's plots cut to the first's line and facing it (west: 18 m wide along it, 12 m deep, what is left across);
// the ninth slot's pushed on to the second's line and facing it (east: 18 by 17 m). Taken away: every plot as the base has it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsProjectSideTest, "PCGPlugins.CSRoadNet.City.LotsProjectSide",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsProjectSideTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsProjectTests_Pin Pin;
	if (!CSCityLotsProjectTests_Begin(*this, Pin)) return true;
	FCSCityLotsProjectTests_Scene Scene;
	if (!CSCityLotsProjectTests_Make(*this, TEXT("SM_CSCityLotsProjectSide"), FBox2D(FVector2D(0.0, 0.0), FVector2D(191.0, 63.0)), 36, Scene)) return false;
	ACSRoadNetworkActor* Network = Scene.Network;
	const TArray<CSCity::FLot> Last = CSCityLotsProjectTests_LastRow(Scene.Base);
	if (!TestEqual(TEXT("the last row's plots"), Last.Num(), 12)) return false;
	const double FrontY = CSCityLotsProjectTests_FrontY(Last[0]);
	const double Reach = CSCityLotsProjectTests_Reach(Network, TEXT("Small Road"));
	const TArray<CSCity::FLot> Third = CSCityLotsProjectTests_Column(Scene.Base, Last[2]);
	const TArray<CSCity::FLot> Ninth = CSCityLotsProjectTests_Column(Scene.Base, Last[8]);
	TestEqual(TEXT("the third slot's plots"), Third.Num(), 3);
	TestEqual(TEXT("the ninth slot's plots"), Ninth.Num(), 3);
	const double East = FBox2D(Last[2].Corners).Min.X + 200.0;
	const double West = FBox2D(Last[8].Corners).Max.X + 300.0;
	ACSRoadSplineActor* First = CSCityLotsProjectTests_Road(Scene.World, Network, { FVector(East - Reach, -4000.0, 0.0), FVector(East - Reach, FrontY + 4000.0, 0.0) });
	ACSRoadSplineActor* Second = CSCityLotsProjectTests_Road(Scene.World, Network, { FVector(West + Reach, -4000.0, 0.0), FVector(West + Reach, FrontY + 4000.0, 0.0) });
	if (!TestTrue(TEXT("streets"), First && Second)) return false;
	if (!CSCityLotsProjectTests_Build(*this, TEXT("streets"), Network)) return false;
	CSCityLotsProjectTests_CheckReach(*this, Network, TEXT("Small Road"), Reach);
	const TArray<CSCity::FLot> Lots = Network->LotsForTest();
	CSCityLotsProjectTests_Sound(*this, TEXT("streets"), Scene, Lots, 2);
	CSCityLotsProjectTests_ExpectAll(*this, TEXT("streets: the third slot's plots cut to the first's setback line, facing it"), Third, [&](const CSCity::FLot& Was)
	{
		const FBox2D Box(Was.Corners);
		return CSCityLotsProjectTests_DiffersBox(Lots, Was.Id, FBox2D(FVector2D(East, Box.Min.Y), Box.Max), FVector2D(-1.0, 0.0));
	});
	CSCityLotsProjectTests_ExpectAll(*this, TEXT("streets: the ninth slot's plots pushed on to the second's setback line, facing it"), Ninth, [&](const CSCity::FLot& Was)
	{
		const FBox2D Box(Was.Corners);
		return CSCityLotsProjectTests_DiffersBox(Lots, Was.Id, FBox2D(Box.Min, FVector2D(West, Box.Max.Y)), FVector2D(1.0, 0.0));
	});
	CSCityLotsProjectTests_Rederive(*this, TEXT("streets"), Network);

	// Taken away.
	First->Destroy();
	Second->Destroy();
	if (!CSCityLotsProjectTests_Build(*this, TEXT("taken away"), Network)) return false;
	FString Why;
	const bool bSame = CSCityLotsProjectTests_SameShapes(Network->LotsForTest(), Scene.Base, Why);
	TestTrue(FString::Printf(TEXT("taken away: every plot as the base has it (%s)"), *Why), bSame);
	return true;
}

// A street along +x whose setback line lies 3 m north of the last row's fronts, and a road joining it from the south (a T, ending on its centre
// line) whose west setback line lies 3 m east of the last row's ninth plot: that plot pushed on to both lines, its front-right corner where
// they meet (17 m wide, 21 m deep, facing the street); the eighth's front pushed on to the street's line.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsProjectJunctionTest, "PCGPlugins.CSRoadNet.City.LotsProjectJunction",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsProjectJunctionTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsProjectTests_Pin Pin;
	if (!CSCityLotsProjectTests_Begin(*this, Pin)) return true;
	FCSCityLotsProjectTests_Scene Scene;
	if (!CSCityLotsProjectTests_Make(*this, TEXT("SM_CSCityLotsProjectJunction"), FBox2D(FVector2D(0.0, 0.0), FVector2D(191.0, 63.0)), 36, Scene)) return false;
	ACSRoadNetworkActor* Network = Scene.Network;
	const TArray<CSCity::FLot> Last = CSCityLotsProjectTests_LastRow(Scene.Base);
	if (!TestEqual(TEXT("the last row's plots"), Last.Num(), 12)) return false;
	const double FrontY = CSCityLotsProjectTests_FrontY(Last[0]);
	const double Reach = CSCityLotsProjectTests_Reach(Network, TEXT("Small Road"));
	const FBox2D Eighth(Last[7].Corners);
	const FBox2D Ninth(Last[8].Corners);
	const double North = FrontY + 300.0;
	const double West = Ninth.Max.X + 300.0;
	const double StreetY = North + Reach;
	ACSRoadSplineActor* Street = CSCityLotsProjectTests_Road(Scene.World, Network, { FVector(-4000.0, StreetY, 0.0), FVector(23000.0, StreetY, 0.0) });
	ACSRoadSplineActor* Joining = CSCityLotsProjectTests_Road(Scene.World, Network, { FVector(West + Reach, -4000.0, 0.0), FVector(West + Reach, StreetY, 0.0) });
	if (!TestTrue(TEXT("roads"), Street && Joining)) return false;
	if (!CSCityLotsProjectTests_Build(*this, TEXT("joined"), Network)) return false;
	CSCityLotsProjectTests_CheckReach(*this, Network, TEXT("Small Road"), Reach);
	const TArray<CSCity::FLot> Lots = Network->LotsForTest();
	CSCityLotsProjectTests_Sound(*this, TEXT("joined"), Scene, Lots, 2);
	const FString Corner = CSCityLotsProjectTests_DiffersBox(Lots, Last[8].Id, FBox2D(Ninth.Min, FVector2D(West, North)), FVector2D(0.0, 1.0));
	TestTrue(FString::Printf(TEXT("joined: the ninth plot pushed on to both setback lines, its front-right corner where they meet (%s)"), *Corner), Corner.IsEmpty());
	const FString Beside = CSCityLotsProjectTests_DiffersBox(Lots, Last[7].Id, FBox2D(Eighth.Min, FVector2D(Eighth.Max.X, North)), FVector2D(0.0, 1.0));
	TestTrue(FString::Printf(TEXT("joined: the eighth plot's front pushed on to the street's setback line (%s)"), *Beside), Beside.IsEmpty());
	CSCityLotsProjectTests_Rederive(*this, TEXT("joined"), Network);
	return true;
}

// The street of City.LotsProjectExtend 4 m up (no bridge: the road map does not flag it), its setback line 6 m north of the last row's fronts:
// no plot pushed (it is more than 3 m above the ground, the user's ruling of 2026-12-08), every plot as the base has it. 2.5 m up: the last row
// pushed on to its line and seated on it (its fronts' heights the street's, not the ground's). A medium road 10 m up over the box instead (a
// bridge, as City.LotsDecoupledBridges has it), its line 6 m north: no plot pushed (a piece faces no bridge); its line 2 m into the last row's
// plots: they are cut to it (a bridge still blocks plots, the user's ruling of 2026-12-03), facing +y as the base does, standing on the ground
// (their fronts' heights not the deck's). A tunnel is read alike; none is built from splines here.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsProjectHeightTest, "PCGPlugins.CSRoadNet.City.LotsProjectHeight",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsProjectHeightTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsProjectTests_Pin Pin;
	if (!CSCityLotsProjectTests_Begin(*this, Pin)) return true;
	FCSCityLotsProjectTests_Scene Scene;
	if (!CSCityLotsProjectTests_Make(*this, TEXT("SM_CSCityLotsProjectHeight"), FBox2D(FVector2D(0.0, 0.0), FVector2D(191.0, 63.0)), 36, Scene)) return false;
	ACSRoadNetworkActor* Network = Scene.Network;
	const TArray<CSCity::FLot> Last = CSCityLotsProjectTests_LastRow(Scene.Base);
	if (!TestEqual(TEXT("the last row's plots"), Last.Num(), 12)) return false;
	const TArray<CSCity::FLot> Behind = CSCityLotsProjectTests_Behind(Scene.Base, Last[0]);
	const double FrontY = CSCityLotsProjectTests_FrontY(Last[0]);
	const double Reach = CSCityLotsProjectTests_Reach(Network, TEXT("Small Road"));
	const double Line = FrontY + 600.0;
	auto Raise = [Line, Reach](double Z) -> TArray<FVector> { return { FVector(-4000.0, Line + Reach, Z), FVector(23000.0, Line + Reach, Z) }; };
	FString Why;

	// 4 m up.
	ACSRoadSplineActor* Street = CSCityLotsProjectTests_Road(Scene.World, Network, Raise(400.0));
	if (!TestNotNull(TEXT("street"), Street)) return false;
	if (!CSCityLotsProjectTests_Build(*this, TEXT("4 m up"), Network)) return false;
	CSCityLotsProjectTests_CheckReach(*this, Network, TEXT("Small Road"), Reach);
	CSCityLotsProjectTests_Sound(*this, TEXT("4 m up"), Scene, Network->LotsForTest(), 1);
	bool bSame = CSCityLotsProjectTests_SameShapes(Network->LotsForTest(), Scene.Base, Why);
	TestTrue(FString::Printf(TEXT("4 m up: no plot pushed, every plot as the base has it (%s)"), *Why), bSame);

	// 2.5 m up.
	CSCityLotsProjectTests_Place(Street, Raise(250.0));
	if (!CSCityLotsProjectTests_Build(*this, TEXT("2.5 m up"), Network)) return false;
	const TArray<CSCity::FLot> Up = Network->LotsForTest();
	CSCityLotsProjectTests_Sound(*this, TEXT("2.5 m up"), Scene, Up, 1);
	CSCityLotsProjectTests_ExpectAll(*this, TEXT("2.5 m up: the last row pushed on to its setback line"), Last, [&](const CSCity::FLot& Was)
	{
		const FBox2D Box(Was.Corners);
		return CSCityLotsProjectTests_DiffersBox(Up, Was.Id, FBox2D(Box.Min, FVector2D(Box.Max.X, Line)), FVector2D(0.0, 1.0));
	});
	CSCityLotsProjectTests_ExpectAll(*this, TEXT("2.5 m up: the last row seated on it"), Last, [&](const CSCity::FLot& Was)
	{
		const CSCity::FLot* Now = Up.FindByPredicate([&Was](const CSCity::FLot& One) { return One.Id == Was.Id; });
		if (!Now) return FString::Printf(TEXT("plot %llx gone"), Was.Id);
		if (Now->FrontHeightStart > 150.0 && Now->FrontHeightEnd > 150.0) return FString();
		return FString::Printf(TEXT("%s, its front %.2f to %.2f cm high"), *CSCityLotsProjectTests_Say(*Now), Now->FrontHeightStart, Now->FrontHeightEnd);
	});
	CSCityLotsProjectTests_ExpectAll(*this, TEXT("2.5 m up: the rows behind as the base"), Behind, [&](const CSCity::FLot& Was) { return CSCityLotsProjectTests_AsBase(Up, Was); });
	CSCityLotsProjectTests_Rederive(*this, TEXT("2.5 m up"), Network);
	Street->Destroy();

	// A bridge whose setback line lies Ahead north of the last row's fronts: a medium road from 60 m west of the box to 60 m east of it, 10 m up
	// from 20 m west of it to 20 m east of it.
	const double BridgeReach = CSCityLotsProjectTests_Reach(Network, TEXT("Medium Road"));
	auto Bridge = [&](double Ahead) -> ACSRoadSplineActor*
	{
		const double Y = FrontY + Ahead + BridgeReach;
		ACSRoadSplineActor* Deck = CSCityLotsProjectTests_Road(Scene.World, Network, { FVector(-6000.0, Y, 0.0), FVector(-2000.0, Y, 0.0), FVector(21200.0, Y, 0.0), FVector(25200.0, Y, 0.0) },
			TEXT("Medium Road"));
		UCSRoadSplineMetadata* Meta = Deck ? Deck->Spline->RoadMetadata.Get() : nullptr;
		if (!Meta || Meta->Points.Num() != 4) return nullptr;
		Meta->Points[1].bSegmentElevation = true;
		Meta->Points[1].SegmentElevation = FVector2D(10.0, 10.0);
		return Deck;
	};
	// The map's records flagged elevated over the box.
	FBox2D Box(ForceInit);
	for (const CSCity::FLot& Lot : Scene.Base) Box += FBox2D(Lot.Corners);
	auto Elevated = [&]()
	{
		int32 Count = 0;
		for (const FCSCityLotsProjectTests_MapRoad& Road : CSCityLotsProjectTests_MapRoads(Network, Box.ExpandBy(10000.0)))
		{
			if ((Road.Flags & CSRoad::RoadMapFlag::Elevated) == 0u) continue;
			Count += Road.Points.ContainsByPredicate([&Box](const FVector2D& P) { return P.X > Box.Min.X && P.X < Box.Max.X; }) ? 1 : 0;
		}
		return Count;
	};
	ACSRoadSplineActor* Deck = Bridge(600.0);
	if (!TestNotNull(TEXT("bridge"), Deck)) return false;
	if (!CSCityLotsProjectTests_Build(*this, TEXT("bridge"), Network)) return false;
	CSCityLotsProjectTests_CheckReach(*this, Network, TEXT("Medium Road"), BridgeReach);
	int32 Records = Elevated();
	TestTrue(FString::Printf(TEXT("bridge: elevated records over the box (%d)"), Records), Records > 0);
	CSCityLotsProjectTests_Sound(*this, TEXT("bridge"), Scene, Network->LotsForTest(), 1);
	bSame = CSCityLotsProjectTests_SameShapes(Network->LotsForTest(), Scene.Base, Why);
	TestTrue(FString::Printf(TEXT("bridge: no plot pushed, every plot as the base has it (%s)"), *Why), bSame);
	Deck->Destroy();

	// Its setback line 2 m into the last row's plots.
	Deck = Bridge(-200.0);
	if (!TestNotNull(TEXT("bridge over the row"), Deck)) return false;
	if (!CSCityLotsProjectTests_Build(*this, TEXT("bridge over the row"), Network)) return false;
	Records = Elevated();
	TestTrue(FString::Printf(TEXT("bridge over the row: elevated records over the box (%d)"), Records), Records > 0);
	const TArray<CSCity::FLot> Under = Network->LotsForTest();
	CSCityLotsProjectTests_Sound(*this, TEXT("bridge over the row"), Scene, Under, 1);
	CSCityLotsProjectTests_ExpectAll(*this, TEXT("bridge over the row: the last row cut to its setback line, facing +y"), Last, [&](const CSCity::FLot& Was)
	{
		const FBox2D Plot(Was.Corners);
		return CSCityLotsProjectTests_DiffersBox(Under, Was.Id, FBox2D(Plot.Min, FVector2D(Plot.Max.X, FrontY - 200.0)), FVector2D(0.0, 1.0));
	});
	CSCityLotsProjectTests_ExpectAll(*this, TEXT("bridge over the row: the last row on the ground, not the deck"), Last, [&](const CSCity::FLot& Was)
	{
		const CSCity::FLot* Now = Under.FindByPredicate([&Was](const CSCity::FLot& One) { return One.Id == Was.Id; });
		if (!Now) return FString::Printf(TEXT("plot %llx gone"), Was.Id);
		if (FMath::Abs(Now->FrontHeightStart) < 500.0 && FMath::Abs(Now->FrontHeightEnd) < 500.0) return FString();
		return FString::Printf(TEXT("%s, its front %.2f to %.2f cm high"), *CSCityLotsProjectTests_Say(*Now), Now->FrontHeightStart, Now->FrontHeightEnd);
	});
	CSCityLotsProjectTests_ExpectAll(*this, TEXT("bridge over the row: the rows behind as the base"), Behind, [&](const CSCity::FLot& Was) { return CSCityLotsProjectTests_AsBase(Under, Was); });
	CSCityLotsProjectTests_Rederive(*this, TEXT("bridge over the row"), Network);
	return true;
}

// A road north to south through every row (x = 60 m), then dragged 40 m east: every plot far enough from where it now is that it bears on none
// of them (their base plots its setback line, ProjectReach and a Gap off, a metre spared) as with no road, bit for bit: the plots it cut or
// pushed where it was back to the base. Dragged back: every plot as before the drag, bit for bit. Each time every plot derived again writes no
// tile.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsProjectDragTest, "PCGPlugins.CSRoadNet.City.LotsProjectDrag",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsProjectDragTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsProjectTests_Pin Pin;
	if (!CSCityLotsProjectTests_Begin(*this, Pin)) return true;
	FCSCityLotsProjectTests_Scene Scene;
	if (!CSCityLotsProjectTests_Make(*this, TEXT("SM_CSCityLotsProjectDrag"), FBox2D(FVector2D(0.0, 0.0), FVector2D(191.0, 63.0)), 36, Scene)) return false;
	ACSRoadNetworkActor* Network = Scene.Network;
	const TArray<CSCity::FLot> NoRoad = Network->LotsForTest();
	const double FrontY = CSCityLotsProjectTests_FrontY(CSCityLotsProjectTests_LastRow(Scene.Base)[0]);
	const double Reach = CSCityLotsProjectTests_Reach(Network, TEXT("Small Road"));
	const double Low = -4000.0;
	const double High = FrontY + 4000.0;
	auto Across = [Low, High](double X) -> TArray<FVector> { return { FVector(X, Low, 0.0), FVector(X, High, 0.0) }; };
	ACSRoadSplineActor* Road = CSCityLotsProjectTests_Road(Scene.World, Network, Across(6000.0));
	if (!TestNotNull(TEXT("road"), Road)) return false;
	if (!CSCityLotsProjectTests_Build(*this, TEXT("road"), Network)) return false;
	CSCityLotsProjectTests_CheckReach(*this, Network, TEXT("Small Road"), Reach);
	const TArray<CSCity::FLot> WithRoad = Network->LotsForTest();
	CSCityLotsProjectTests_Sound(*this, TEXT("road"), Scene, WithRoad, 1);
	FString Why;
	TestFalse(TEXT("road: plots cut or pushed"), CSCityLotsProjectTests_SameShapes(WithRoad, Scene.Base, Why));
	CSCityLotsProjectTests_Rederive(*this, TEXT("road"), Network);

	// Dragged 40 m east.
	CSCityLotsProjectTests_Place(Road, Across(10000.0));
	if (!CSCityLotsProjectTests_Build(*this, TEXT("dragged"), Network)) return false;
	const TArray<CSCity::FLot> Dragged = Network->LotsForTest();
	CSCityLotsProjectTests_Sound(*this, TEXT("dragged"), Scene, Dragged, 1);
	const double Far = Reach + Scene.Reach + Scene.Gap + 100.0;
	TArray<CSCity::FLot> Away;
	int32 Moved = 0;
	for (const CSCity::FLot& Plot : Scene.Base)
	{
		if (CSCityLotsProjectTests_Gap(Plot.Corners, FVector2D(10000.0, Low), FVector2D(10000.0, High)) < Far) continue;
		const CSCity::FLot* Alone = NoRoad.FindByPredicate([&Plot](const CSCity::FLot& One) { return One.Id == Plot.Id; });
		if (!Alone) continue;
		Away.Add(*Alone);
		const CSCity::FLot* Before = WithRoad.FindByPredicate([&Plot](const CSCity::FLot& One) { return One.Id == Plot.Id; });
		FString Differ;
		if (!Before || !CSCityLotsProjectTests_SameLot(*Before, *Alone, Differ)) Moved++;
	}
	TestTrue(FString::Printf(TEXT("dragged: plots it bears on no more (%d)"), Away.Num()), Away.Num() >= 12);
	TestTrue(FString::Printf(TEXT("dragged: of them, cut or pushed before the drag (%d)"), Moved), Moved >= 2);
	const int32 Kept = CSCityLotsProjectTests_Kept(Dragged, Away, Why);
	TestEqual(FString::Printf(TEXT("dragged: of them, as with no road, bit for bit (%s)"), *Why), Kept, Away.Num());
	CSCityLotsProjectTests_Rederive(*this, TEXT("dragged"), Network);

	// Dragged back.
	CSCityLotsProjectTests_Place(Road, Across(6000.0));
	if (!CSCityLotsProjectTests_Build(*this, TEXT("back"), Network)) return false;
	CSCityLotsProjectTests_Sound(*this, TEXT("back"), Scene, Network->LotsForTest(), 1);
	const bool bSame = CSCityLotsProjectTests_Same(Network->LotsForTest(), WithRoad, Why);
	TestTrue(FString::Printf(TEXT("back: every plot as before the drag, bit for bit (%s)"), *Why), bSame);
	CSCityLotsProjectTests_Rederive(*this, TEXT("back"), Network);
	return true;
}

// A base 640 m long (three rows of 40 plots: longer than the rows round an edit derived again) under a street whose setback line lies 6 m north
// of the last row: every plot of the row pushed on to it. A string of edits at its east end: a road joining it from the south (a T), that road
// dragged 30 m west, taken away; after each, every plot derived again writes no tile (each edit derived all it changed, its neighbours'
// stage 2 too). After the last, every plot as before the edits, bit for bit; so too after the Rebuild button (the base laid out again).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsProjectPathTest, "PCGPlugins.CSRoadNet.City.LotsProjectPath",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsProjectPathTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsProjectTests_Pin Pin;
	if (!CSCityLotsProjectTests_Begin(*this, Pin)) return true;
	FCSCityLotsProjectTests_Scene Scene;
	if (!CSCityLotsProjectTests_Make(*this, TEXT("SM_CSCityLotsProjectPath"), FBox2D(FVector2D(0.0, 0.0), FVector2D(639.0, 63.0)), 120, Scene)) return false;
	ACSRoadNetworkActor* Network = Scene.Network;
	const TArray<CSCity::FLot> Last = CSCityLotsProjectTests_LastRow(Scene.Base);
	if (!TestEqual(TEXT("the last row's plots"), Last.Num(), 40)) return false;
	const double FrontY = CSCityLotsProjectTests_FrontY(Last[0]);
	const double Reach = CSCityLotsProjectTests_Reach(Network, TEXT("Small Road"));
	const double Line = FrontY + 600.0;
	const double StreetY = Line + Reach;
	if (!TestNotNull(TEXT("street"), CSCityLotsProjectTests_Road(Scene.World, Network, { FVector(-4000.0, StreetY, 0.0), FVector(68000.0, StreetY, 0.0) }))) return false;
	if (!CSCityLotsProjectTests_Build(*this, TEXT("street"), Network)) return false;
	CSCityLotsProjectTests_CheckReach(*this, Network, TEXT("Small Road"), Reach);
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	CSCityLotsProjectTests_Sound(*this, TEXT("street"), Scene, Before, 1);
	CSCityLotsProjectTests_ExpectAll(*this, TEXT("street: the last row pushed on to its setback line"), Last, [&](const CSCity::FLot& Was)
	{
		const FBox2D Box(Was.Corners);
		return CSCityLotsProjectTests_DiffersBox(Before, Was.Id, FBox2D(Box.Min, FVector2D(Box.Max.X, Line)), FVector2D(0.0, 1.0));
	});
	CSCityLotsProjectTests_Rederive(*this, TEXT("street"), Network);
	FString Why;

	// A road joining the street from the south at x = 560 m.
	ACSRoadSplineActor* Joining = CSCityLotsProjectTests_Road(Scene.World, Network, { FVector(56000.0, -4000.0, 0.0), FVector(56000.0, StreetY, 0.0) });
	if (!TestNotNull(TEXT("joining road"), Joining)) return false;
	if (!CSCityLotsProjectTests_Build(*this, TEXT("joined"), Network)) return false;
	CSCityLotsProjectTests_Sound(*this, TEXT("joined"), Scene, Network->LotsForTest(), 2);
	TestFalse(TEXT("joined: plots cut or pushed by it"), CSCityLotsProjectTests_Same(Network->LotsForTest(), Before, Why));
	CSCityLotsProjectTests_Rederive(*this, TEXT("joined"), Network);

	// Dragged 30 m west.
	CSCityLotsProjectTests_Place(Joining, { FVector(53000.0, -4000.0, 0.0), FVector(53000.0, StreetY, 0.0) });
	if (!CSCityLotsProjectTests_Build(*this, TEXT("dragged"), Network)) return false;
	CSCityLotsProjectTests_Sound(*this, TEXT("dragged"), Scene, Network->LotsForTest(), 2);
	CSCityLotsProjectTests_Rederive(*this, TEXT("dragged"), Network);

	// Taken away.
	Joining->Destroy();
	if (!CSCityLotsProjectTests_Build(*this, TEXT("taken away"), Network)) return false;
	CSCityLotsProjectTests_Sound(*this, TEXT("taken away"), Scene, Network->LotsForTest(), 1);
	bool bSame = CSCityLotsProjectTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("taken away: every plot as before the edits, bit for bit (%s)"), *Why), bSame);
	CSCityLotsProjectTests_Rederive(*this, TEXT("taken away"), Network);

	// The Rebuild button.
	Network->RebuildAndRelayout();
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("relaid: error"), Network->LastError, FString());
	TestEqual(TEXT("relaid: the base laid out again"), Network->LotBasesForTest(), 2);
	bSame = CSCityLotsProjectTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("relaid: every plot as before the edits, bit for bit (%s)"), *Why), bSame);
	return true;
}

// D6a-3 (design.md 12.5): projected, the street layer is not laid out. With a street along +x 6 m north of the last row, the base's rows are
// the interior layer's alone and every plot standing is one of its pieces. The street dragged 10 m north and the edit settled (ticked as the
// editor runs it): no reslot started, none to come; one asked for starts none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsProjectNoStreetTest, "PCGPlugins.CSRoadNet.City.LotsProjectNoStreet",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsProjectNoStreetTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsProjectTests_Pin Pin;
	if (!CSCityLotsProjectTests_Begin(*this, Pin)) return true;
	FCSCityLotsProjectTests_Scene Scene;
	if (!CSCityLotsProjectTests_Make(*this, TEXT("SM_CSCityLotsProjectNoStreet"), FBox2D(FVector2D(0.0, 0.0), FVector2D(191.0, 63.0)), 36, Scene)) return false;
	ACSRoadNetworkActor* Network = Scene.Network;
	const double FrontY = CSCityLotsProjectTests_FrontY(CSCityLotsProjectTests_LastRow(Scene.Base)[0]);
	const double Reach = CSCityLotsProjectTests_Reach(Network, TEXT("Small Road"));
	auto Along = [FrontY, Reach](double Ahead) -> TArray<FVector> { return { FVector(-4000.0, FrontY + Ahead + Reach, 0.0), FVector(23000.0, FrontY + Ahead + Reach, 0.0) }; };
	// The base's rows and plots the interior layer's alone; every plot standing one of its pieces.
	auto Interior = [&](const TCHAR* What)
	{
		const CSCity::FLotsGpu* Gpu = Network->CurrentLotsGpu();
		if (!TestNotNull(FString::Printf(TEXT("%s: the plots on the GPU"), What), Gpu)) return;
		TestEqual(FString::Printf(TEXT("%s: the base's rows past the interior layer's"), What), Gpu->NumRows() - Gpu->NumInteriorRows(), 0);
		TestEqual(FString::Printf(TEXT("%s: anchors in the street layer's table"), What), Gpu->NumStreetAnchors(), 0);
		TestEqual(FString::Printf(TEXT("%s: the base's plots past the interior layer's"), What), Network->BaseLotsForTest().Num() - Network->InteriorLotsForTest(true).Num(), 0);
		const TSet<uint64> Pieces = CSCityLotsProjectTests_Ids(Network->InteriorLotsForTest(false));
		int32 Others = 0;
		for (const CSCity::FLot& Lot : Network->LotsForTest()) Others += Pieces.Contains(Lot.Id) ? 0 : 1;
		TestEqual(FString::Printf(TEXT("%s: plots standing not the interior layer's"), What), Others, 0);
	};
	ACSRoadSplineActor* Street = CSCityLotsProjectTests_Road(Scene.World, Network, Along(600.0));
	if (!TestNotNull(TEXT("street"), Street)) return false;
	if (!CSCityLotsProjectTests_Build(*this, TEXT("street"), Network)) return false;
	CSCityLotsProjectTests_Sound(*this, TEXT("street"), Scene, Network->LotsForTest(), 1);
	Interior(TEXT("street"));

	// Dragged 10 m north, the edit settled.
	CSCityLotsProjectTests_Place(Street, Along(1600.0));
	if (!CSCityLotsProjectTests_Build(*this, TEXT("dragged"), Network)) return false;
	TestFalse(TEXT("dragged: a reslot to come"), Network->IsReslotPendingForTest());
	CSCityLotsProjectTests_Settle(Network);
	TestEqual(TEXT("dragged, settled: error"), Network->LastError, FString());
	TestEqual(TEXT("dragged, settled: reslots"), Network->LotReslotsForTest(), 0);
	TestFalse(TEXT("dragged, settled: a reslot to come"), Network->IsReslotPendingForTest());
	Interior(TEXT("dragged, settled"));

	// One asked for.
	Network->ReslotLotsForTest();
	TestEqual(TEXT("asked for: error"), Network->LastError, FString());
	TestEqual(TEXT("asked for: reslots"), Network->LotReslotsForTest(), 0);
	CSCityLotsProjectTests_Sound(*this, TEXT("asked for"), Scene, Network->LotsForTest(), 1);
	Interior(TEXT("asked for"));
	return true;
}

// The user's rulings of 2026-12-11 (a road network has a base box by default, of a set size): the level's first network with no
// Lots.BaseArea is given its default box at its next build, a square of Lots.BaseSide (here 400 m) about its roads' middle (the middle of the
// 2nd to 98th percentile of their control points each way, rounded to 10 m: with one street along +x at y = 100 m from x = -40 m to 240 m,
// (-100, -100)-(300, 300) m), and keeps it in Lots.BaseArea: the base laid out over it, projected (no street layer), every base plot's middle in
// the box's 64 m cells. The street dragged 50 m north: the box as it was, the base not laid out again. A box of no area: no base to project,
// the street layer as decoupled alone has it. Is Valid unticked: the box given again about the street where it is now, (-100, -50)-(300, 350) m,
// the base laid out afresh over it. Lots.BaseSide set to 600 m in the details panel (PostEditChangeProperty): the box a square of that side
// about its middle, (-200, -150)-(400, 450) m, the base laid out afresh over it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsProjectDefaultAreaTest, "PCGPlugins.CSRoadNet.City.LotsProjectDefaultArea",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsProjectDefaultAreaTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsProjectTests_Pin Pin;
	if (!CSCityLotsProjectTests_Begin(*this, Pin)) return true;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	if (!TestNotNull(TEXT("field"), World->SpawnActor<ACSCityFieldActor>())) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->bBatchBuildings = true;
	Network->bBuildGround = false;
	Network->Lots.MinWidth = 10.0f;
	Network->Lots.Setback = 3.0f;
	Network->Lots.Vacancy = 0.0f;
	Network->Lots.bFillBlocks = false;
	Network->Lots.bReslot = false;
	Network->Lots.FieldAngle = 0.0f;
	Network->Lots.FieldWave = 0.0f;
	Network->Lots.BaseArea = FBox2D(ForceInit);
	Network->Lots.BaseSide = 400.0f;
	if (UStaticMesh* House = CSCityLotsProjectTests_Cube(TEXT("SM_CSCityLotsProjectDefaultArea"))) Network->BuildingMeshes = { House };
	ACSRoadSplineActor* Street = CSCityLotsProjectTests_Road(World, Network, { FVector(-4000.0, 10000.0, 0.0), FVector(24000.0, 10000.0, 0.0) });
	if (!TestNotNull(TEXT("street"), Street)) return false;
	int32 Bases = 0;
	// The layers as projected or not, the base laid out afresh or not.
	auto Layers = [&](const TCHAR* What, bool bProjected, bool bAfresh)
	{
		const int32 Laid = Network->LotBasesForTest();
		TestTrue(FString::Printf(TEXT("%s: the base %s (%d layouts, %d before)"), What, bAfresh ? TEXT("laid out afresh") : TEXT("not laid out again"), Laid, Bases), bAfresh ? Laid > Bases : Laid == Bases);
		Bases = Laid;
		const CSCity::FLotsGpu* Gpu = Network->CurrentLotsGpu();
		if (!TestNotNull(FString::Printf(TEXT("%s: the plots on the GPU"), What), Gpu)) return;
		TestTrue(FString::Printf(TEXT("%s: the derives %s"), What, bProjected ? TEXT("project") : TEXT("do not project")), Gpu->IsProjected() == bProjected);
		const int32 StreetRows = Gpu->NumRows() - Gpu->NumInteriorRows();
		TestTrue(FString::Printf(TEXT("%s: the street layer's rows (%d)"), What, StreetRows), bProjected ? StreetRows == 0 : StreetRows > 0);
		const int32 Anchors = Gpu->NumStreetAnchors();
		TestTrue(FString::Printf(TEXT("%s: anchors in the street layer's table (%d)"), What, Anchors), bProjected ? Anchors == 0 : Anchors > 0);
		const int32 Interior = Network->InteriorLotsForTest(true).Num();
		TestTrue(FString::Printf(TEXT("%s: the interior layer's plots (%d)"), What, Interior), bProjected ? Interior > 0 : Interior == 0);
		TestTrue(FString::Printf(TEXT("%s: plots standing"), What), Network->LotsForTest().Num() > 0);
	};
	// Lots.BaseArea as expected, and every base plot's middle in its 64 m cells (the region the base is laid out over: the network at the
	// world's origin, its frame's too).
	auto Box = [&](const TCHAR* What, const FBox2D& Expected)
	{
		const FBox2D Area = Network->Lots.BaseArea;
		TestTrue(FString::Printf(TEXT("%s: Lots.BaseArea %s, (%.0f, %.0f)-(%.0f, %.0f) expected"), What, *Area.ToString(), Expected.Min.X, Expected.Min.Y, Expected.Max.X, Expected.Max.Y),
			Area.bIsValid && Area.Min.Equals(Expected.Min, 0.01) && Area.Max.Equals(Expected.Max, 0.01));
		const double Cell = CSCity::InteriorRegionCellCm;
		const FBox2D Cells(FVector2D(FMath::FloorToDouble(Expected.Min.X * 100.0 / Cell), FMath::FloorToDouble(Expected.Min.Y * 100.0 / Cell)) * Cell,
			FVector2D(FMath::FloorToDouble(Expected.Max.X * 100.0 / Cell) + 1.0, FMath::FloorToDouble(Expected.Max.Y * 100.0 / Cell) + 1.0) * Cell);
		int32 Off = 0;
		for (const CSCity::FLot& Lot : Network->InteriorLotsForTest(true))
		{
			if (Cells.IsInside(FBox2D(Lot.Corners).GetCenter())) continue;
			if (Off++ < 4) AddInfo(FString::Printf(TEXT("%s: off the box's cells: %s"), What, *CSCityLotsProjectTests_Say(Lot)));
		}
		TestEqual(FString::Printf(TEXT("%s: base plots off the box's cells %s"), What, *Cells.ToString()), Off, 0);
	};
	const FBox2D Given(FVector2D(-100.0, -100.0), FVector2D(300.0, 300.0));
	if (!CSCityLotsProjectTests_Build(*this, TEXT("no box"), Network)) return false;
	Box(TEXT("no box"), Given);
	Layers(TEXT("no box"), true, true);
	CSCityLotsProjectTests_Place(Street, { FVector(-4000.0, 15000.0, 0.0), FVector(24000.0, 15000.0, 0.0) });
	if (!CSCityLotsProjectTests_Build(*this, TEXT("dragged north"), Network)) return false;
	Box(TEXT("dragged north"), Given);
	Layers(TEXT("dragged north"), true, false);
	Network->Lots.BaseArea = FBox2D(FVector2D(10.0, 10.0), FVector2D(10.0, 10.0));
	if (!CSCityLotsProjectTests_Build(*this, TEXT("a box of no area"), Network)) return false;
	TestTrue(TEXT("a box of no area: kept"), Network->Lots.BaseArea.bIsValid && Network->Lots.BaseArea.Min.Equals(FVector2D(10.0, 10.0)) && Network->Lots.BaseArea.Max.Equals(FVector2D(10.0, 10.0)));
	Layers(TEXT("a box of no area"), false, true);
	Network->Lots.BaseArea = FBox2D(ForceInit);
	if (!CSCityLotsProjectTests_Build(*this, TEXT("unticked"), Network)) return false;
	Box(TEXT("unticked"), FBox2D(FVector2D(-100.0, -50.0), FVector2D(300.0, 350.0)));
	Layers(TEXT("unticked"), true, true);
	// The side set in the details panel.
	FProperty* SideProperty = FindFProperty<FProperty>(FCSCityLotSettings::StaticStruct(), GET_MEMBER_NAME_CHECKED(FCSCityLotSettings, BaseSide));
	FProperty* LotsProperty = FindFProperty<FProperty>(ACSRoadNetworkActor::StaticClass(), GET_MEMBER_NAME_CHECKED(ACSRoadNetworkActor, Lots));
	if (!TestTrue(TEXT("Lots.BaseSide's property"), SideProperty && LotsProperty)) return false;
	Network->Lots.BaseSide = 600.0f;
	FPropertyChangedEvent SideSet(SideProperty);
	SideSet.SetActiveMemberProperty(LotsProperty);
	Network->PostEditChangeProperty(SideSet);
	if (!CSCityLotsProjectTests_Build(*this, TEXT("side set"), Network)) return false;
	Box(TEXT("side set"), FBox2D(FVector2D(-200.0, -150.0), FVector2D(400.0, 450.0)));
	Layers(TEXT("side set"), true, true);
	return true;
}

// CityEditGpu_Plan.md item 17 (CSCityLotsGpu.h, PaintedOnly; the user's ruling of 2026-12-14: the base lies only where it is painted, the box
// only bounds it from outside). The scene laid out with CSCity.LotsBasePaintedOnly 0 (its 36 plots, as before), then the switch set to 1: the
// base laid out afresh, nothing painted, no plot. Density 100 over every building cell from (-64, -64) to (256, 128) m: the base laid out again
// there, every plot as with the switch at 0, bit for bit (100 % is what a cell with nothing painted was taken for). The density taken off east
// of x = 96 m (nothing painted there): the plots of the six slots west of it alone (16 m slots from x = 0), bit for bit. A street whose setback
// line lies 6 m north of the last row's fronts: the last row's plots pushed on to it. The density taken off from y = 68 m north, west of 96 m
// (the strip the pushes sweep, which no slot reads: the last row's fronts at 68.67 m, their bands read from 1.8 m behind them): the base as it
// was, the last row as the base has it (no push over a cell with nothing painted). Painted again: every plot as it stood pushed, bit for bit.
// Every plot derived again after each edit writes no tile.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsBasePaintedOnlyTest, "PCGPlugins.CSRoadNet.City.LotsBasePaintedOnly",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsBasePaintedOnlyTest::RunTest(const FString& Parameters)
{
	FCSCityLotsProjectTests_Pin Pin;
	if (!CSCityLotsProjectTests_Begin(*this, Pin)) return true;
	FCSCityLotsProjectTests_Scene Scene;
	if (!CSCityLotsProjectTests_Make(*this, TEXT("SM_CSCityLotsBasePaintedOnly"), FBox2D(FVector2D(0.0, 0.0), FVector2D(191.0, 63.0)), 36, Scene)) return false;
	ACSRoadNetworkActor* Network = Scene.Network;
	ACSCityFieldActor* Field = Scene.Field;
	FString Why;

	// Nothing painted.
	if (!Pin.Set(*this, TEXT("CSCity.LotsBasePaintedOnly"), 1)) return true;
	if (!CSCityLotsProjectTests_Build(*this, TEXT("nothing painted"), Network)) return false;
	TestEqual(TEXT("nothing painted: the base laid out afresh"), Network->LotBasesForTest(), 2);
	TestEqual(TEXT("nothing painted: base plots"), Network->InteriorLotsForTest(true).Num(), 0);
	TestEqual(TEXT("nothing painted: plots"), Network->LotsForTest().Num(), 0);

	// Density 100 over all of it: the base as before, bit for bit.
	const FVector2D PaintMin(-6400.0, -6400.0);
	const FVector2D PaintMax(25599.0, 12799.0);
	Field->SetBuildingDensityInBox(PaintMin, PaintMax, 100.0f);
	if (!CSCityLotsProjectTests_Build(*this, TEXT("painted"), Network)) return false;
	TestEqual(TEXT("painted: laid out again, not afresh"), Network->LotBasesForTest(), 2);
	bool bSame = CSCityLotsProjectTests_Same(Network->InteriorLotsForTest(true), Scene.Base, Why);
	TestTrue(FString::Printf(TEXT("painted: the base as with nothing painted before, bit for bit (%s)"), *Why), bSame);
	bSame = CSCityLotsProjectTests_SameShapes(Network->LotsForTest(), Scene.Base, Why);
	TestTrue(FString::Printf(TEXT("painted: no road, every plot as the base has it (%s)"), *Why), bSame);
	CSCityLotsProjectTests_Rederive(*this, TEXT("painted"), Network);

	// Taken off east of 96 m.
	Field->SetBuildingDensityInBox(FVector2D(9600.0, PaintMin.Y), PaintMax, 0.0f);
	if (!CSCityLotsProjectTests_Build(*this, TEXT("west"), Network)) return false;
	const TArray<CSCity::FLot> West = Scene.Base.FilterByPredicate([](const CSCity::FLot& Lot) { return Lot.Centre.X < 9600.0; });
	TestEqual(TEXT("west: the first base's plots west of 96 m"), West.Num(), 18);
	bSame = CSCityLotsProjectTests_Same(Network->InteriorLotsForTest(true), West, Why);
	TestTrue(FString::Printf(TEXT("west: those plots alone, bit for bit (%s)"), *Why), bSame);
	CSCityLotsProjectTests_Rederive(*this, TEXT("west"), Network);

	// A street 6 m north of the last row's fronts.
	const TArray<CSCity::FLot> Last = CSCityLotsProjectTests_LastRow(West);
	if (!TestEqual(TEXT("the last row's plots west of 96 m"), Last.Num(), 6)) return false;
	const double FrontY = CSCityLotsProjectTests_FrontY(Last[0]);
	const double Reach = CSCityLotsProjectTests_Reach(Network, TEXT("Small Road"));
	const double Line = FrontY + 600.0;
	ACSRoadSplineActor* Street = CSCityLotsProjectTests_Road(Scene.World, Network, { FVector(-4000.0, Line + Reach, 0.0), FVector(23000.0, Line + Reach, 0.0) });
	if (!TestNotNull(TEXT("street"), Street)) return false;
	if (!CSCityLotsProjectTests_Build(*this, TEXT("street"), Network)) return false;
	CSCityLotsProjectTests_CheckReach(*this, Network, TEXT("Small Road"), Reach);
	const TArray<CSCity::FLot> Pushed = Network->LotsForTest();
	CSCityLotsProjectTests_Sound(*this, TEXT("street"), Scene, Pushed, 1);
	auto OnLine = [Line](const TArray<CSCity::FLot>& Lots, const CSCity::FLot& Was)
	{
		const FBox2D Box(Was.Corners);
		return CSCityLotsProjectTests_DiffersBox(Lots, Was.Id, FBox2D(Box.Min, FVector2D(Box.Max.X, Line)), FVector2D(0.0, 1.0));
	};
	CSCityLotsProjectTests_ExpectAll(*this, TEXT("street: the last row pushed on to its setback line"), Last, [&](const CSCity::FLot& Was) { return OnLine(Pushed, Was); });
	CSCityLotsProjectTests_Rederive(*this, TEXT("street"), Network);

	// The strip the pushes sweep taken off.
	const FVector2D StripMin(PaintMin.X, 6800.0);
	const FVector2D StripMax(9599.0, PaintMax.Y);
	TestTrue(FString::Printf(TEXT("the strip from 68 m: north of the last row's fronts (%.2f m)"), FrontY * 0.01), FrontY > 6800.0 && FrontY < 7200.0);
	Field->SetBuildingDensityInBox(StripMin, StripMax, 0.0f);
	if (!CSCityLotsProjectTests_Build(*this, TEXT("strip taken off"), Network)) return false;
	bSame = CSCityLotsProjectTests_Same(Network->InteriorLotsForTest(true), West, Why);
	TestTrue(FString::Printf(TEXT("strip taken off: the base as it was, bit for bit (%s)"), *Why), bSame);
	const TArray<CSCity::FLot> Unpushed = Network->LotsForTest();
	CSCityLotsProjectTests_Sound(*this, TEXT("strip taken off"), Scene, Unpushed, 1);
	CSCityLotsProjectTests_ExpectAll(*this, TEXT("strip taken off: the last row as the base has it"), Last, [&](const CSCity::FLot& Was) { return CSCityLotsProjectTests_AsBase(Unpushed, Was); });
	CSCityLotsProjectTests_Rederive(*this, TEXT("strip taken off"), Network);

	// Painted again.
	Field->SetBuildingDensityInBox(StripMin, StripMax, 100.0f);
	if (!CSCityLotsProjectTests_Build(*this, TEXT("painted again"), Network)) return false;
	bSame = CSCityLotsProjectTests_Same(Network->LotsForTest(), Pushed, Why);
	TestTrue(FString::Printf(TEXT("painted again: every plot as it stood pushed, bit for bit (%s)"), *Why), bSame);
	CSCityLotsProjectTests_Rederive(*this, TEXT("painted again"), Network);
	return true;
}

#endif
