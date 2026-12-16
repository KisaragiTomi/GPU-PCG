#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Async/TaskGraphInterfaces.h"
#include "Components/SplineComponent.h"
#include "Containers/Ticker.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityFieldActor.h"
#include "CSCityFieldProps.h"
#include "CSCityGround.h"
#include "CSCityGroundKit.h"
#include "CSCityGroundProps.h"
#include "CSCityGroundPropsWrite.h"
#include "CSCityLotsUnpaintedPin.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSMesh.h"
#include "CSMeshRenderComponent.h"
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

// CityEditGpu item 15, the user's ruling of 2026-12-15: a ground prop as tall as the room under a building's overhang keeps off the
// building's whole footprint (less its cuts: a notch or a courtyard is open to the sky), a low one may still stand under the overhang
// (CSCityLotShape.ush's LOT_SHAPE_OVERHANG and LotShapeAbove). The room is world z, from the building's base (FGroundLot::Base) up to the
// overhang's underside; the prop's top is the ground it stands on, its ZOffset and its height.

namespace
{
// As CSCityLotShape.ush: a ground floor written, one of a building dropped as too narrow, one under an overhang and the room under it.
constexpr uint32 GroundPropsOverhangTests_Set = 1u << 16;
constexpr uint32 GroundPropsOverhangTests_Dropped = 1u << 17;
constexpr uint32 GroundPropsOverhangTests_Overhang = 1u << 18;
constexpr uint32 GroundPropsOverhangTests_ClearShift = 19u;
constexpr double GroundPropsOverhangTests_ClearMax = 8191.0;

// As CSCityFacade.usf's FacadeRect: a building's grid's columns I0 to I1 (past the last) and rows J0 to J1.
uint32 GroundPropsOverhangTests_Cells(uint32 I0, uint32 I1, uint32 J0, uint32 J1)
{
	return I0 | (I1 << 8) | (J0 << 16) | (J1 << 24);
}

// A ground floor as the facade's prepare pass writes it: its lowest tier's cells, the cells cut out of its footprint (0: none), its grid;
// with Room 0 or more, an overhang's, that many cm under it.
FUintVector4 GroundPropsOverhangTests_Shape(uint32 Tier, uint32 Cut0, uint32 Cut1, uint32 Columns, uint32 Rows, int32 Room = -1)
{
	const uint32 Over = Room >= 0 ? GroundPropsOverhangTests_Overhang | (uint32(Room) << GroundPropsOverhangTests_ClearShift) : 0u;
	return FUintVector4(Tier, Cut0, Cut1, Columns | (Rows << 8) | GroundPropsOverhangTests_Set | Over);
}

// How far P is from the box Lo to Hi (negative in it), as CSCityLotShape.ush's LotShapeBoxDist.
double GroundPropsOverhangTests_BoxDist(const FVector2D& P, const FVector2D& Lo, const FVector2D& Hi)
{
	const FVector2D Q(FMath::Max(Lo.X - P.X, P.X - Hi.X), FMath::Max(Lo.Y - P.Y, P.Y - Hi.Y));
	return FVector2D(FMath::Max(Q.X, 0.0), FMath::Max(Q.Y, 0.0)).Size() + FMath::Min(FMath::Max(Q.X, Q.Y), 0.0);
}

// A rectangle of a grid's cells in a plot's frame, as CSCityLotShape.ush's LotShapeRect.
void GroundPropsOverhangTests_Rect(uint32 Rect, const FVector2D& Half, const FVector2D& Cell, bool bOpen, const FIntPoint& Grid, FVector2D& Lo, FVector2D& Hi)
{
	const uint32 I0 = Rect & 255u;
	const uint32 I1 = (Rect >> 8) & 255u;
	const uint32 J0 = (Rect >> 16) & 255u;
	const uint32 J1 = Rect >> 24;
	Lo = -Half + FVector2D(double(I0) * Cell.X, double(J0) * Cell.Y);
	Hi = -Half + FVector2D(double(I1) * Cell.X, double(J1) * Cell.Y);
	if (!bOpen) return;
	if (I0 == 0u) Lo.X = -1e9;
	if (I1 >= uint32(Grid.X)) Hi.X = 1e9;
	if (J0 == 0u) Lo.Y = -1e9;
	if (J1 >= uint32(Grid.Y)) Hi.Y = 1e9;
}

// A point in a plot's frame, as CSCityGroundQuery.ush's GroundLotDist takes it: along the plot's X (its front turned clockwise) and its front,
// from its middle.
FVector2D GroundPropsOverhangTests_Local(const CSCity::FGroundLot& Lot, const FVector2D& P)
{
	const FVector2D Front = Lot.Front.GetSafeNormal();
	const FVector2D D = P - Lot.Centre;
	return FVector2D(D.Dot(FVector2D(Front.Y, -Front.X)), D.Dot(Front));
}

bool GroundPropsOverhangTests_OnPlot(const CSCity::FGroundLot& Lot, const FVector2D& P)
{
	const FVector2D Local = GroundPropsOverhangTests_Local(Lot, P);
	return FMath::Abs(Local.X) < Lot.HalfWidth && FMath::Abs(Local.Y) < Lot.HalfDepth;
}

// How far a point is from what stands on a plot for a prop whose top is at Top (world z), as CSCityGroundQuery.ush's GroundLotWallDist: its
// ground floor where Shapes (the pool read back) has one written at the plot's place, or its whole grid where the prop reaches the room under
// its overhang (LotShapeAbove), less the cuts either way; else its rectangle; 1e9 for a building dropped. Top -1e9: the ground floor; 1e9:
// the whole grid of an overhang's.
double GroundPropsOverhangTests_WallDist(const CSCity::FGroundLot& Lot, TConstArrayView<FUintVector4> Shapes, const FVector2D& P, double Top)
{
	const FVector2D Local = GroundPropsOverhangTests_Local(Lot, P);
	const FVector2D Half(Lot.HalfWidth, Lot.HalfDepth);
	if (Lot.Shape < 0 || Lot.Shape >= Shapes.Num() || (Shapes[int32(Lot.Shape)].W & GroundPropsOverhangTests_Set) == 0u) return GroundPropsOverhangTests_BoxDist(Local, -Half, Half);
	const FUintVector4& Shape = Shapes[int32(Lot.Shape)];
	const FIntPoint Grid(int32(Shape.W & 255u), int32((Shape.W >> 8) & 255u));
	if ((Shape.W & GroundPropsOverhangTests_Dropped) != 0u || Shape.X == 0u || Grid.X == 0 || Grid.Y == 0) return 1e9;
	const bool bAbove = (Shape.W & GroundPropsOverhangTests_Overhang) != 0u && Top >= Lot.Base + double(Shape.W >> GroundPropsOverhangTests_ClearShift);
	const FVector2D Cell(2.0 * Half.X / Grid.X, 2.0 * Half.Y / Grid.Y);
	FVector2D Lo;
	FVector2D Hi;
	GroundPropsOverhangTests_Rect(bAbove ? GroundPropsOverhangTests_Cells(0, uint32(Grid.X), 0, uint32(Grid.Y)) : Shape.X, Half, Cell, false, Grid, Lo, Hi);
	double Dist = GroundPropsOverhangTests_BoxDist(Local, Lo, Hi);
	for (const uint32 Cut : { Shape.Y, Shape.Z })
	{
		if (Cut == 0u) continue;
		GroundPropsOverhangTests_Rect(Cut, Half, Cell, true, Grid, Lo, Hi);
		Dist = FMath::Max(Dist, -GroundPropsOverhangTests_BoxDist(Local, Lo, Hi));
	}
	return Dist;
}

// The nearest of the plots' for a prop whose top is at Top (CSCityGroundProps.usf's PropPlotDist). Below Within, the plots further than it
// are passed over.
double GroundPropsOverhangTests_Nearest(TConstArrayView<CSCity::FGroundLot> Lots, TConstArrayView<FUintVector4> Shapes, const FVector2D& P, double Top, double Within = 1e9)
{
	double Best = 1e9;
	for (const CSCity::FGroundLot& Lot : Lots)
	{
		const double Radius = FVector2D(Lot.HalfWidth, Lot.HalfDepth).Size();
		if (Within < 1e9 && FVector2D::DistSquared(P, Lot.Centre) > FMath::Square(Radius + Within)) continue;
		Best = FMath::Min(Best, GroundPropsOverhangTests_WallDist(Lot, Shapes, P, Top));
	}
	return Best;
}

// Whether a point is under an overhang: within a plot's whole grid less its cuts, out of its ground floor.
bool GroundPropsOverhangTests_Under(TConstArrayView<CSCity::FGroundLot> Lots, TConstArrayView<FUintVector4> Shapes, const FVector2D& P)
{
	for (const CSCity::FGroundLot& Lot : Lots)
	{
		if (Lot.Shape < 0 || Lot.Shape >= Shapes.Num() || (Shapes[int32(Lot.Shape)].W & GroundPropsOverhangTests_Overhang) == 0u) continue;
		if (FVector2D::DistSquared(P, Lot.Centre) > FVector2D(Lot.HalfWidth, Lot.HalfDepth).SizeSquared()) continue;
		if (GroundPropsOverhangTests_WallDist(Lot, Shapes, P, 1e9) < 0.0 && GroundPropsOverhangTests_WallDist(Lot, Shapes, P, -1e9) > 0.0) return true;
	}
	return false;
}

// A set of two props of type 1, kept off nothing but what stands on the plots (and their reach): a 60 cm cube, and a cylinder as wide and
// Tall cm high.
UCSCityGroundPropSet* GroundPropsOverhangTests_PropSet(UStaticMesh* Cube, UStaticMesh* Cylinder, double Tall, float AttemptsPerM2)
{
	UCSCityGroundPropSet* Set = NewObject<UCSCityGroundPropSet>();
	Set->Types.SetNum(2);
	Set->Types[1].Name = TEXT("Test");
	Set->Types[1].AttemptsPerM2 = AttemptsPerM2;
	Set->Types[1].DefaultDensity = 1.0f;
	Set->Types[1].BuildingClearance = 0.0f;
	Set->Types[1].RoadClearance = 0.0f;
	Set->AutoType = 0;
	Set->AutoDensity = 0.0f;
	for (UStaticMesh* Mesh : { Cube, Cylinder })
	{
		UCSCityGroundPropProfile* Profile = NewObject<UCSCityGroundPropProfile>();
		Profile->Mesh = Mesh;
		Profile->Types = { 1 };
		Profile->bOverrideBounds = true;
		Profile->Bounds = FBox(FVector(-30.0, -30.0, 0.0), FVector(30.0, 30.0, Mesh == Cube ? 60.0 : Tall));
		Set->Props.Add(Profile);
	}
	return Set;
}

// How far a prop's middle keeps off what stands at least: its footprint's half side (the placement keeps its reach, more).
constexpr double GroundPropsOverhangTests_HalfSide = 30.0;
constexpr double GroundPropsOverhangTests_ShortCm = 60.0;

// How deep the deepest piece a kit hangs under a floor standing out over the tier below is, as CSCityFacade.cpp's CSCityFacade_BankRows
// takes it from the kit's constants: its soffit, else its roof tile, and each corner style's roof piece it has (a slot with a mesh but no
// box 1 cm, as the constants have it); 0 with neither tile.
float GroundPropsOverhangTests_UnderDepth(const CSCity::FFacadeKitShape& Shape)
{
	auto Depth = [&Shape](int32 Slot) { return Shape.Bounds[Slot].IsValid ? float(Shape.Bounds[Slot].GetSize().Z) : 1.0f; };
	const int32 Soffit = int32(CSCity::EFacadeSlot::Soffit);
	const int32 Under = Shape.bHas[Soffit] ? Soffit : int32(CSCity::EFacadeSlot::Roof);
	if (!Shape.bHas[Under]) return 0.0f;
	float Out = Depth(Under);
	for (int32 Style = 0; Style <= CSCity::FacadeCornerStyles; Style++)
	{
		const int32 Slot = CSCity::FacadeCornerSlot(ECSCityCornerStyle(Style), CSCity::EFacadeCornerPiece::Roof);
		if (Shape.bHas[Slot]) Out = FMath::Max(Out, Depth(Slot));
	}
	return Out;
}
}

// The ground props' placement (CSCityGroundPropsWrite.h) over plots whose ground floors are put in the pool by hand, a 60 cm prop and a
// 600 cm one, the ground at 0 but under the fifth plot. Four plots with an overhang over their front half: 375 cm under it and the base at
// 0 (the tall prop keeps off it), 700 cm and the base at 0 (it stands under: the room is read, not only the flag), 700 cm and the base at
// -150 (it keeps off: the underside at 550, world z), 375 cm and the base at 300 (it stands under: the underside at 675); the fifth as the
// fourth on a terrace at 300 (it keeps off: its top at 900, the ground counts; the low one stands under, its top at 360). Then a narrower
// base without the flag (both stand round it), a box (neither on it) and an overhang over a courtyard (the low prop under the overhang and
// in the courtyard, the tall one only in the courtyard). Every candidate tried in the tile measures what stands as the CPU does for its own
// top, no prop stands over what it keeps off, and without the pool every plot is its rectangle: no prop on any.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundPropsOverhangHeightTest, "PCGPlugins.CSRoadNet.City.GroundPropsOverhangHeight",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundPropsOverhangHeightTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	UStaticMesh* Cylinder = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cylinder.Cylinder"));
	if (!TestNotNull(TEXT("the engine's cube"), Cube) || !TestNotNull(TEXT("the engine's cylinder"), Cylinder)) return false;
	UCSCityGroundPropSet* Set = GroundPropsOverhangTests_PropSet(Cube, Cylinder, 600.0, 1.0f);
	Set->CandidatePitch = 100.0f;
	Set->Seed = 11;
	TArray<FString> Problems;
	const CSCity::FGroundPropTable Table = CSCity::GroundPropTable(*Set, &Problems);
	if (!TestEqual(TEXT("the table: its props"), Table.Props.Num(), 2)) return false;
	// Each prop's top over the ground it stands on (its ZOffset, then its box's height), and which one is the tall one.
	const int32 Tall = Table.Props[1].Mesh == Cylinder ? 1 : 0;
	double Heights[2];
	for (int32 Prop = 0; Prop < 2; Prop++) Heights[Prop] = double(Table.Props[Prop].ZOffset) + Table.Props[Prop].Bounds.GetSize().Z;
	TestTrue(FString::Printf(TEXT("the table: a 60 cm prop and a 600 cm one (%.1f, %.1f)"), Heights[1 - Tall], Heights[Tall]), FMath::IsNearlyEqual(Heights[1 - Tall], 60.0) && FMath::IsNearlyEqual(Heights[Tall], 600.0));

	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	// The height map at 0 all round but a terrace at 300 under the fifth plot (2 m past it each way); type 1 south of the road, density 1, no
	// dirt.
	const FVector2D PaintMin(-3000.0, -3000.0);
	const FVector2D PaintMax(15000.0, 15000.0);
	Field->TerraceStep = 75.0f;
	Field->SetTerraceInBox(PaintMin, PaintMax, 0.0f);
	Field->SetTerraceInBox(FVector2D(300.0, 3800.0), FVector2D(2700.0, 6200.0), 300.0f);
	Field->SetPropTypeInBox(PaintMin, FVector2D(PaintMax.X, 7999.0), 1);
	Field->SetPropDensityInBox(PaintMin, PaintMax, 1.0f);
	Field->SetPropDirtInBox(PaintMin, PaintMax, 0.0f);

	// A tile of 120 m, a road along X at y = 90 m on a road map of its own (as City.GroundPropsLotShape), the plots south of it, their fronts +Y.
	CSCity::FGroundTile Tile;
	Tile.Min = FVector2D::ZeroVector;
	Tile.Size = 12000.0;
	CSRoad::FRoadMapGpu Map(FVector2D::ZeroVector);
	CSRoad::FRoadMapSyntheticRoad Road;
	Road.Key = 1;
	Road.StartNode = 1;
	Road.EndNode = 2;
	Road.Start = FVector(-6000.0, 9000.0, 0.0);
	Road.End = FVector(18000.0, 9000.0, 0.0);
	Road.HalfWidth = 500.0;
	Map.WriteSyntheticForTest({ Road });
	Tile.RoadMap = Map.GetData();

	// Where on its plot (in its frame) each prop may stand; none: it stands nowhere on it. A 4 x 4 grid of 500 cm cells under an overhang
	// has its back two rows for a ground floor: the front half is under the overhang. The courtyard's plot is 5 x 6 cells of 600 by 500 cm,
	// its back four rows the ground floor, the middle three columns of rows 1 and 2 the courtyard.
	using FWhere = TFunction<bool(const FVector2D&)>;
	const FWhere Front = [](const FVector2D& L) { return L.Y > 0.0; };
	const FWhere AroundBase = [](const FVector2D& L) { return FMath::Abs(L.X) > 500.0 || FMath::Abs(L.Y) > 500.0; };
	const FWhere Court = [](const FVector2D& L) { return FMath::Abs(L.X) < 900.0 && L.Y > -1000.0 && L.Y < 0.0; };
	const FWhere FrontOrCourt = [Court](const FVector2D& L) { return L.Y > 500.0 || Court(L); };
	struct FPlot
	{
		const TCHAR* Name;
		FVector2D Centre;
		FVector2D Half;
		double Base;
		FUintVector4 Row;
		FWhere Low;
		FWhere High;
	};
	const uint32 Back = GroundPropsOverhangTests_Cells(0, 4, 0, 2);
	const TArray<FPlot> Plots = {
		{ TEXT("375 cm under the overhang, the base at 0"), FVector2D(1500.0, 1500.0), FVector2D(1000.0), 0.0, GroundPropsOverhangTests_Shape(Back, 0u, 0u, 4, 4, 375), Front, nullptr },
		{ TEXT("700 cm under the overhang, the base at 0"), FVector2D(4000.0, 1500.0), FVector2D(1000.0), 0.0, GroundPropsOverhangTests_Shape(Back, 0u, 0u, 4, 4, 700), Front, Front },
		{ TEXT("700 cm under the overhang, the base at -150"), FVector2D(6500.0, 1500.0), FVector2D(1000.0), -150.0, GroundPropsOverhangTests_Shape(Back, 0u, 0u, 4, 4, 700), Front, nullptr },
		{ TEXT("375 cm under the overhang, the base at 300"), FVector2D(9000.0, 1500.0), FVector2D(1000.0), 300.0, GroundPropsOverhangTests_Shape(Back, 0u, 0u, 4, 4, 375), Front, Front },
		{ TEXT("375 cm under the overhang, the base and the ground at 300"), FVector2D(1500.0, 5000.0), FVector2D(1000.0), 300.0, GroundPropsOverhangTests_Shape(Back, 0u, 0u, 4, 4, 375), Front, nullptr },
		{ TEXT("a narrower base, no overhang"), FVector2D(4000.0, 5000.0), FVector2D(1000.0), 0.0,
			GroundPropsOverhangTests_Shape(GroundPropsOverhangTests_Cells(1, 3, 1, 3), 0u, 0u, 4, 4), AroundBase, AroundBase },
		{ TEXT("a box"), FVector2D(6500.0, 5000.0), FVector2D(1000.0), 0.0, GroundPropsOverhangTests_Shape(GroundPropsOverhangTests_Cells(0, 4, 0, 4), 0u, 0u, 4, 4), nullptr, nullptr },
		{ TEXT("375 cm under the overhang, a courtyard"), FVector2D(10000.0, 4750.0), FVector2D(1500.0), 0.0,
			GroundPropsOverhangTests_Shape(GroundPropsOverhangTests_Cells(0, 5, 0, 4), GroundPropsOverhangTests_Cells(1, 4, 1, 3), 0u, 5, 6, 375), FrontOrCourt, Court },
	};
	TArray<FUintVector4> Rows;
	for (int32 Index = 0; Index < Plots.Num(); Index++)
	{
		const FPlot& Plot = Plots[Index];
		CSCity::FGroundLot& Lot = Tile.Lots.AddDefaulted_GetRef();
		Lot.Centre = Plot.Centre;
		Lot.Front = FVector2D(0.0, 1.0);
		Lot.HalfWidth = Plot.Half.X;
		Lot.HalfDepth = Plot.Half.Y;
		Lot.Base = Plot.Base;
		Lot.Shape = Index;
		Rows.Add(Plot.Row);
	}
	CSCity::GroundTerracesAndPaths(World, FBox2D(Tile.Min, Tile.Min + FVector2D(Tile.Size)).ExpandBy(CSCity::GroundTileMargin), Tile);

	// The pool, written by hand and read back.
	const TSharedPtr<CSCity::FFacadeShapePool, ESPMode::ThreadSafe> Pool = MakeShared<CSCity::FFacadeShapePool, ESPMode::ThreadSafe>();
	Pool->WriteForTest(Rows);
	const TArray<FUintVector4> Shapes = Pool->ReadForTest();
	if (!TestTrue(FString::Printf(TEXT("the pool: read back (%d ground floors)"), Shapes.Num()), Shapes.Num() >= Rows.Num())) return false;
	bool bAsWritten = true;
	for (int32 Row = 0; Row < Rows.Num(); Row++) bAsWritten &= Shapes[Row] == Rows[Row];
	TestTrue(TEXT("the pool: as written"), bAsWritten);

	Tile.LotShapes = Pool;
	const CSCity::FGroundPropLayout With = CSCity::LayoutGroundProps(Table, Tile, Field->PropField(), Field->GpuField());
	Tile.LotShapes.Reset();
	const CSCity::FGroundPropLayout Without = CSCity::LayoutGroundProps(Table, Tile, Field->PropField(), Field->GpuField());

	// The ground the candidates stand on: 300 over the fifth plot, 0 over the first.
	int32 OnTerrace = 0;
	int32 OffLevel = 0;
	for (const CSCity::FGroundPropCandidate& C : With.Candidates)
	{
		if (!C.bInTile || !C.bAttempt || C.Prop == INDEX_NONE) continue;
		for (const int32 Index : { 0, 4 })
		{
			if (!GroundPropsOverhangTests_OnPlot(Tile.Lots[Index], C.Point)) continue;
			const double Expected = Index == 4 ? 300.0 : 0.0;
			OnTerrace += Index == 4 ? 1 : 0;
			if (FMath::Abs(C.Height - Expected) > 0.5 && OffLevel++ < 4) AddError(FString::Printf(TEXT("a candidate on %s at (%.1f, %.1f) stands at %.2f cm, not %.0f"), Plots[Index].Name, C.Point.X, C.Point.Y, C.Height, Expected));
		}
	}
	TestTrue(FString::Printf(TEXT("the terrace: candidates on it (%d)"), OnTerrace), OnTerrace > 0);
	TestEqual(TEXT("the terrace: the ground as painted"), OffLevel, 0);

	// Each layout: every candidate tried in the tile measured as the CPU measures it for its own top (no pool: every plot its rectangle),
	// the kept ones of each prop, and none over what it keeps off.
	struct FKept
	{
		FVector2D Point;
		double Top = 0.0;
	};
	auto Check = [&](const TCHAR* What, const CSCity::FGroundPropLayout& Out, TConstArrayView<FUintVector4> Read, TArray<FKept> (&OutKept)[2])
	{
		int32 Tried = 0;
		int32 Off = 0;
		double Worst = 0.0;
		for (const CSCity::FGroundPropCandidate& C : Out.Candidates)
		{
			if (!C.bInTile || !C.bAttempt || C.Prop < 0 || C.Prop > 1) continue;
			const double Top = C.Height + Heights[C.Prop];
			if (C.State == CSCity::EGroundPropState::Kept) OutKept[C.Prop == Tall ? 1 : 0].Add({ C.Point, Top });
			Tried++;
			const double Cpu = GroundPropsOverhangTests_Nearest(Tile.Lots, Read, C.Point, Top);
			const double Error = FMath::Abs(Cpu - double(C.WallDist));
			Worst = FMath::Max(Worst, Error);
			if (Error > 0.1 && Off++ < 4) AddError(FString::Printf(TEXT("%s: (%.1f, %.1f), its top at %.1f, measured %.3f cm from what stands, the CPU %.3f"), What, C.Point.X, C.Point.Y, Top, C.WallDist, Cpu));
		}
		TestTrue(FString::Printf(TEXT("%s: candidates tried (%d)"), What, Tried), Tried > 100);
		TestEqual(FString::Printf(TEXT("%s: what stands measured as the CPU does (worst %.4f cm)"), What, Worst), Off, 0);
		int32 Over = 0;
		for (const TArray<FKept>& Kept : OutKept)
		{
			for (const FKept& K : Kept)
			{
				const double Dist = GroundPropsOverhangTests_Nearest(Tile.Lots, Read, K.Point, K.Top);
				if (Dist < GroundPropsOverhangTests_HalfSide - 0.1 && Over++ < 4) AddError(FString::Printf(TEXT("%s: a prop at (%.1f, %.1f), its top at %.1f, %.1f cm from what stands"), What, K.Point.X, K.Point.Y, K.Top, Dist));
			}
		}
		TestEqual(FString::Printf(TEXT("%s: no prop over what stands"), What), Over, 0);
	};
	TArray<FKept> KeptWith[2];
	TArray<FKept> KeptWithout[2];
	Check(TEXT("with the pool"), With, Shapes, KeptWith);
	Check(TEXT("without"), Without, TConstArrayView<FUintVector4>(), KeptWithout);
	AddInfo(FString::Printf(TEXT("kept with the pool: %d low props, %d tall; without: %d, %d; %u tries"), KeptWith[0].Num(), KeptWith[1].Num(), KeptWithout[0].Num(), KeptWithout[1].Num(), With.Attempts));

	// Plot by plot, each prop: how many stand on it either way, and whether only where they may.
	for (int32 Index = 0; Index < Plots.Num(); Index++)
	{
		const FPlot& Plot = Plots[Index];
		const CSCity::FGroundLot& Lot = Tile.Lots[Index];
		for (int32 Kind = 0; Kind < 2; Kind++)
		{
			const TCHAR* Prop = Kind == 0 ? TEXT("the low prop") : TEXT("the tall prop");
			const FWhere& Where = Kind == 0 ? Plot.Low : Plot.High;
			int32 Count = 0;
			int32 Elsewhere = 0;
			int32 CountWithout = 0;
			for (const FKept& K : KeptWith[Kind])
			{
				if (!GroundPropsOverhangTests_OnPlot(Lot, K.Point)) continue;
				Count++;
				if (!Where || !Where(GroundPropsOverhangTests_Local(Lot, K.Point))) Elsewhere++;
			}
			for (const FKept& K : KeptWithout[Kind]) if (GroundPropsOverhangTests_OnPlot(Lot, K.Point)) CountWithout++;
			AddInfo(FString::Printf(TEXT("%s: %s, %d on it with the pool, %d without"), Plot.Name, Prop, Count, CountWithout));
			TestEqual(FString::Printf(TEXT("%s: %s, without the pool a rectangle it does not stand on"), Plot.Name, Prop), CountWithout, 0);
			if (Where) TestTrue(FString::Printf(TEXT("%s: %s stands where there is room for it (%d)"), Plot.Name, Prop, Count), Count > 0);
			TestEqual(FString::Printf(TEXT("%s: %s, only where there is room for it"), Plot.Name, Prop), Elsewhere, 0);
		}
	}
	return true;
}

// On a network whose batch buildings the kit's modules put together (City.GroundPropsFollowBuildings' road and ground, type 1 painted over
// the base), a 60 cm prop and a 1500 cm one, higher than any overhang's underside. Each time: every ground floor in the pool that is not its
// grid's whole is an overhang's, with the room under it the kit's for a podium of one storey or two (its ground storey, then a storey, less
// the deepest piece it hangs under a floor), and the others have no flag; no prop stands over what it keeps off (the tall one the whole
// footprint of a building with an overhang, less its cuts). The overhang painted over the base: more overhangs, the ground's fingerprints
// and meshes as they were (no ground written), the props written again, low props under the overhangs and no tall one. Taken off: every
// ground floor and every tile's props as they were.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundPropsOverhangFollowTest, "PCGPlugins.CSRoadNet.City.GroundPropsOverhangFollow",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundPropsOverhangFollowTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UCSCityGroundKit* Default = UCSCityGroundKit::Default();
	UCSCityFacadeKit* Facades = UCSCityFacadeKit::Default();
	if (!Default || !Facades)
	{
		AddWarning(TEXT("no ground kit or facade kit: run Scripts/NightCity/MakeNCSimpleModules.py (skipped)"));
		return true;
	}
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	UStaticMesh* Cylinder = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cylinder.Cylinder"));
	if (!TestNotNull(TEXT("the engine's cube"), Cube) || !TestNotNull(TEXT("the engine's cylinder"), Cylinder)) return false;
	constexpr double TallCm = 1500.0;
	UCSCityGroundKit* Kit = DuplicateObject<UCSCityGroundKit>(Default, GetTransientPackage());
	Kit->Props = GroundPropsOverhangTests_PropSet(Cube, Cylinder, TallCm, 0.5f);

	// The room the kit leaves under an overhang, its podium a storey or two (CSCityFacade.usf's STACK_OVERHANG), in float as the prepare pass
	// works it out.
	const CSCity::FFacadeKitShape FacadeShape = CSCity::KitShape(*Facades, false);
	const float Depth = GroundPropsOverhangTests_UnderDepth(FacadeShape);
	double Rooms[2];
	for (int32 Podium = 1; Podium <= 2; Podium++)
	{
		const float Room = float(FacadeShape.GroundHeight()) + float(Podium - 1) * float(FacadeShape.Storey) - Depth;
		Rooms[Podium - 1] = Room > 0.0f ? FMath::Min(FMath::FloorToDouble(double(Room)), GroundPropsOverhangTests_ClearMax) : 0.0;
	}
	AddInfo(FString::Printf(TEXT("the kit: a ground storey of %.0f cm, storeys of %.0f cm, %.1f cm hung under a floor: %.0f or %.0f cm under an overhang"), FacadeShape.GroundHeight(),
		FacadeShape.Storey, Depth, Rooms[0], Rooms[1]));

	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 350.0f; // the default base box (a square about the roads) only as wide as these roads need
	Network->bBuildGround = true;
	Network->GroundKit = Kit;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	// A building on every plot, put together from the kit's modules (no whole meshes): each its ground floor written.
	Network->Lots.Vacancy = 0.0f;
	Network->BuildingKit = Facades;
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!TestNotNull(TEXT("road"), Road)) return false;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = TEXT("Medium Road");
	Road->Spline->SetSplinePoints({ FVector(0.0, 0.0, 0.0), FVector(18000.0, 0.0, 0.0) }, ESplineCoordinateSpace::World);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;

	// What edits bring settled: the plots laid out again, the building tiles and the ground written, every scan back.
	auto Settle = [&]()
	{
		Network->FinishWrites();
		for (int32 Frame = 0; Frame < 3000; Frame++)
		{
			if (!Network->IsBuilding() && !Network->IsPreviewPending() && !Network->IsUpdatePending() && !Network->IsGroundScanPendingForTest() && !Network->IsLotsPendingForTest()
				&& CSMeshWrite::MeshWritesInFlight() == 0) break;
			Network->Tick(0.0f);
			FTSTicker::GetCoreTicker().Tick(0.0f);
			FlushRenderingCommands();
			if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			FPlatformProcess::Sleep(0.002f);
		}
		Network->FinishWrites();
	};
	auto Build = [&]()
	{
		Network->Rebuild();
		Settle();
	};
	auto IsProps = [](const UActorComponent* Component) { return Component->GetName().StartsWith(TEXT("GroundProps")); };

	// What stands: every plot the ground takes (once), the pool read back, each prop's instances (where they stand and their tops), each
	// tile's fingerprints and ground mesh.
	struct FProp
	{
		FVector2D Point;
		double Top = 0.0;
	};
	struct FState
	{
		TArray<CSCity::FGroundLot> Lots;
		TArray<FUintVector4> Shapes;
		TArray<FProp> Props[2];
		TMap<FIntPoint, uint64> Ground;
		TMap<FIntPoint, uint64> PropHashes;
		TMap<FString, const UCSMesh*> Meshes;
	};
	auto Read = [&]()
	{
		FState Out;
		CSMeshWrite::LandMeshWrites();
		Out.Ground = Network->GroundHashesForTest();
		Out.PropHashes = Network->GroundPropHashes();
		Out.Shapes = Network->BuildingShapesForTest();
		TSet<FIntVector> Seen;
		for (const TPair<FIntPoint, uint64>& Pair : Out.Ground)
		{
			CSCity::FGroundTile Inputs;
			if (!Network->GroundTileInputsForTest(Pair.Key, false, Inputs)) continue;
			for (const CSCity::FGroundLot& Lot : Inputs.Lots)
			{
				bool bSeen = false;
				Seen.Add(FIntVector(FMath::RoundToInt32(Lot.Centre.X * 10.0), FMath::RoundToInt32(Lot.Centre.Y * 10.0), int32(Lot.Shape)), &bSeen);
				if (!bSeen) Out.Lots.Add(Lot);
			}
		}
		for (const UCSGpuInstancedMeshComponent* Component : CSRoadTest::Built<UCSGpuInstancedMeshComponent>(Network))
		{
			if (!IsProps(Component) || !Component->HasInstanceSourceGPU()) continue;
			const bool bTall = Component->BaseMesh == Cylinder;
			if (!bTall && Component->BaseMesh != Cube) continue;
			TArray<FVector4f> Rows;
			if (!Component->DebugReadInstanceRowsSync(Rows)) continue;
			const FTransform ToWorld = Component->GetComponentTransform();
			for (int32 Row = 0; Row + CS_GPU_INSTANCED_ROW_FLOAT4S <= Rows.Num(); Row += CS_GPU_INSTANCED_ROW_FLOAT4S)
			{
				if (Rows[Row + 3].W < 0.0f) continue;
				// Its local origin: on the ground (its box's bottom at 0), under its footprint's middle.
				const FVector Origin = ToWorld.TransformPosition(FVector(Rows[Row + 3]));
				Out.Props[bTall ? 1 : 0].Add({ FVector2D(Origin), Origin.Z + (bTall ? TallCm : GroundPropsOverhangTests_ShortCm) });
			}
		}
		for (const UCSMeshRenderComponent* Component : CSRoadTest::Built<UCSMeshRenderComponent>(Network)) if (Component->GetName().StartsWith(TEXT("GroundTile"))) Out.Meshes.Add(Component->GetName(), Component->GetGpuMesh());
		return Out;
	};
	// Each plot's ground floor by where the plot stands (cm).
	auto Floors = [](const FState& State)
	{
		TMap<FIntPoint, FUintVector4> Out;
		for (const CSCity::FGroundLot& Lot : State.Lots) if (Lot.Shape >= 0 && Lot.Shape < State.Shapes.Num()) Out.Add(FIntPoint(FMath::RoundToInt32(Lot.Centre.X), FMath::RoundToInt32(Lot.Centre.Y)), State.Shapes[int32(Lot.Shape)]);
		return Out;
	};
	// The pool's rows: an overhang's flag, with the kit's room under it, on every ground floor written that is not its grid's whole (a building
	// dropped, or one with no tier, none), and none on the others. How many overhangs.
	auto CheckRows = [&](const TCHAR* What, const FState& State)
	{
		int32 Placed = 0;
		int32 Unwritten = 0;
		int32 Overhangs = 0;
		int32 Flagged = 0;
		int32 Unflagged = 0;
		int32 OffRoom = 0;
		for (const CSCity::FGroundLot& Lot : State.Lots)
		{
			if (Lot.Shape < 0) continue;
			Placed++;
			if (Lot.Shape >= State.Shapes.Num() || (State.Shapes[int32(Lot.Shape)].W & GroundPropsOverhangTests_Set) == 0u)
			{
				Unwritten++;
				continue;
			}
			const FUintVector4& Row = State.Shapes[int32(Lot.Shape)];
			const bool bOverhang = (Row.W & GroundPropsOverhangTests_Overhang) != 0u;
			const uint32 Room = Row.W >> GroundPropsOverhangTests_ClearShift;
			const bool bWhole = Row.X == GroundPropsOverhangTests_Cells(0, Row.W & 255u, 0, (Row.W >> 8) & 255u);
			if ((Row.W & GroundPropsOverhangTests_Dropped) != 0u || bWhole || Row.X == 0u)
			{
				if ((bOverhang || Room != 0u) && Flagged++ < 4) AddError(FString::Printf(TEXT("%s: the plot at (%.0f, %.0f), its ground floor its whole grid, none or dropped, has an overhang's flag or room (%08x)"), What, Lot.Centre.X, Lot.Centre.Y, Row.W));
				continue;
			}
			if (!bOverhang)
			{
				if (Unflagged++ < 4) AddError(FString::Printf(TEXT("%s: the plot at (%.0f, %.0f), its ground floor narrower than its grid, has no overhang's flag (%08x)"), What, Lot.Centre.X, Lot.Centre.Y, Row.W));
				continue;
			}
			Overhangs++;
			if (FMath::Abs(double(Room) - Rooms[0]) > 1.0 && FMath::Abs(double(Room) - Rooms[1]) > 1.0 && OffRoom++ < 4)
			{
				AddError(FString::Printf(TEXT("%s: the plot at (%.0f, %.0f) has %u cm under its overhang, not %.0f or %.0f"), What, Lot.Centre.X, Lot.Centre.Y, Room, Rooms[0], Rooms[1]));
			}
		}
		TestTrue(FString::Printf(TEXT("%s: ground floors in the pool (%d plots of %d)"), What, Placed, State.Lots.Num()), Placed > 0);
		TestEqual(FString::Printf(TEXT("%s: every plot given a place, its ground floor written"), What), Unwritten, 0);
		TestEqual(FString::Printf(TEXT("%s: no flag on a whole grid's or a dropped building's"), What), Flagged, 0);
		TestEqual(FString::Printf(TEXT("%s: every ground floor narrower than its grid an overhang's"), What), Unflagged, 0);
		TestEqual(FString::Printf(TEXT("%s: the room under each overhang the kit's"), What), OffRoom, 0);
		return Overhangs;
	};
	// No prop over what it keeps off (for its own top); how many of each stand under an overhang.
	auto CheckProps = [&](const TCHAR* What, const FState& State, int32 (&OutUnder)[2])
	{
		int32 Over = 0;
		for (int32 Kind = 0; Kind < 2; Kind++)
		{
			OutUnder[Kind] = 0;
			for (const FProp& Prop : State.Props[Kind])
			{
				const double Dist = GroundPropsOverhangTests_Nearest(State.Lots, State.Shapes, Prop.Point, Prop.Top, GroundPropsOverhangTests_HalfSide);
				if (Dist < GroundPropsOverhangTests_HalfSide - 0.5 && Over++ < 4)
				{
					AddError(FString::Printf(TEXT("%s: a prop at (%.1f, %.1f), its top at %.1f, %.1f cm from what stands"), What, Prop.Point.X, Prop.Point.Y, Prop.Top, Dist));
				}
				if (GroundPropsOverhangTests_Under(State.Lots, State.Shapes, Prop.Point)) OutUnder[Kind]++;
			}
		}
		TestEqual(FString::Printf(TEXT("%s: no prop over what stands"), What), Over, 0);
		TestTrue(FString::Printf(TEXT("%s: low props standing (%d)"), What, State.Props[0].Num()), State.Props[0].Num() > 0);
		TestTrue(FString::Printf(TEXT("%s: tall props standing (%d)"), What, State.Props[1].Num()), State.Props[1].Num() > 0);
		AddInfo(FString::Printf(TEXT("%s: %d plots; %d low props (%d under an overhang), %d tall (%d)"), What, State.Lots.Num(), State.Props[0].Num(), OutUnder[0], State.Props[1].Num(), OutUnder[1]));
	};
	auto SameMeshes = [](const TMap<FString, const UCSMesh*>& A, const TMap<FString, const UCSMesh*>& B)
	{
		if (A.Num() != B.Num()) return false;
		for (const TPair<FString, const UCSMesh*>& Pair : A) if (const UCSMesh* const* Other = B.Find(Pair.Key); !Other || *Other != Pair.Value) return false;
		return true;
	};
	auto ChangedTiles = [](const TMap<FIntPoint, uint64>& Before, const TMap<FIntPoint, uint64>& After)
	{
		int32 Count = 0;
		for (const TPair<FIntPoint, uint64>& Pair : After) if (const uint64* Old = Before.Find(Pair.Key); !Old || *Old != Pair.Value) Count++;
		return Count + FMath::Max(Before.Num() - After.Num(), 0);
	};

	// The ground: the roads first, then the height map filled from them, then built over it; then type 1 over the base (a prop stroke).
	Build();
	Network->FillGroundHeightMap();
	Build();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	if (!TestTrue(FString::Printf(TEXT("built: ground tiles (%d)"), Network->NumGroundTiles), Network->NumGroundTiles >= 4)) return false;
	const FVector2D PaintMin(-10000.0, -19000.0);
	const FVector2D PaintMax(28000.0, 19000.0);
	Field->SetPropTypeInBox(PaintMin, PaintMax, 1);
	Settle();
	TestEqual(TEXT("painted: error"), Network->LastError, FString());
	const FState Built = Read();
	const int32 BuiltOverhangs = CheckRows(TEXT("built"), Built);
	int32 BuiltUnder[2];
	CheckProps(TEXT("built"), Built, BuiltUnder);

	// The overhang over the base: the same plots, more ground floors an overhang's; the props written again round them, the ground not.
	Field->SetOverhangInBox(PaintMin, PaintMax, ECSCityOverhangField::Always);
	Build();
	TestEqual(TEXT("overhang: error"), Network->LastError, FString());
	const FState Overhung = Read();
	TestTrue(TEXT("overhang: the ground's fingerprints as they were (no plot moved)"), Overhung.Ground.OrderIndependentCompareEqual(Built.Ground));
	TestTrue(TEXT("overhang: the ground's meshes as they were (none written)"), SameMeshes(Built.Meshes, Overhung.Meshes));
	TestEqual(TEXT("overhang: nothing written that the GPU did not list"), Network->GroundWrittenUnlistedForTest(), 0);
	TestEqual(TEXT("overhang: no ground written"), Network->GroundTilesRebuilt, 0);
	const int32 PropTiles = ChangedTiles(Built.PropHashes, Overhung.PropHashes);
	AddInfo(FString::Printf(TEXT("overhang: %d of %d tiles' props changed, %d written by the last write"), PropTiles, Overhung.PropHashes.Num(), Network->GroundPropTilesRebuilt));
	TestTrue(TEXT("overhang: props written again"), PropTiles > 0);
	const int32 Overhangs = CheckRows(TEXT("overhang"), Overhung);
	TestTrue(FString::Printf(TEXT("overhang: more overhangs (%d, %d before)"), Overhangs, BuiltOverhangs), Overhangs > BuiltOverhangs);
	int32 OverhungUnder[2];
	CheckProps(TEXT("overhang"), Overhung, OverhungUnder);
	TestTrue(FString::Printf(TEXT("overhang: low props under the overhangs (%d)"), OverhungUnder[0]), OverhungUnder[0] > 0);
	TestEqual(TEXT("overhang: no tall prop under an overhang"), OverhungUnder[1], 0);

	// Taken off: every ground floor and every tile's props as they were.
	Field->SetOverhangInBox(PaintMin, PaintMax, ECSCityOverhangField::Unset);
	Build();
	TestEqual(TEXT("taken off: error"), Network->LastError, FString());
	const FState Back = Read();
	TestTrue(TEXT("taken off: the ground's fingerprints as they were"), Back.Ground.OrderIndependentCompareEqual(Built.Ground));
	TestTrue(TEXT("taken off: the ground's meshes as they were"), SameMeshes(Built.Meshes, Back.Meshes));
	TestTrue(TEXT("taken off: every ground floor as it was"), Floors(Back).OrderIndependentCompareEqual(Floors(Built)));
	TestEqual(TEXT("taken off: every tile's props as they were"), ChangedTiles(Built.PropHashes, Back.PropHashes), 0);
	CheckRows(TEXT("taken off"), Back);
	int32 BackUnder[2];
	CheckProps(TEXT("taken off"), Back, BackUnder);
	return true;
}

#endif
