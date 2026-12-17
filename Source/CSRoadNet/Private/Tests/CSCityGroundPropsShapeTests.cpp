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

// CityEditGpu item 15 (2026-12-14): the ground props keep off what stands on each plot as its facade write put it in the network's pool (its
// ground floor: CSCityFacade.h's FFacadeShapePool, CSCityLotShape.ush), not the plot's rectangle.

namespace
{
// As CSCityLotShape.ush: a ground floor written, and one of a building dropped as too narrow; a drawn building's (CityBitmapLayout_Plan.md step
// 2: its .z), its masks' rows and the most bays a side they hold.
constexpr uint32 GroundPropsShapeTests_Set = 1u << 16;
constexpr uint32 GroundPropsShapeTests_Dropped = 1u << 17;
constexpr uint32 GroundPropsShapeTests_DrawnZ = 0xFFFFFFFFu;
constexpr uint32 GroundPropsShapeTests_MaskRows = 64u;
constexpr int32 GroundPropsShapeTests_MaskSide = 64;

// As CSCityFacade.usf's FacadeRect: a building's grid's columns I0 to I1 (past the last) and rows J0 to J1.
uint32 GroundPropsShapeTests_Cells(uint32 I0, uint32 I1, uint32 J0, uint32 J1)
{
	return I0 | (I1 << 8) | (J0 << 16) | (J1 << 24);
}

// A ground floor as the facade's prepare pass writes it: its lowest tier's cells, the cells cut out of its footprint (0: none), its grid.
FUintVector4 GroundPropsShapeTests_Shape(uint32 Tier, uint32 Cut0, uint32 Cut1, uint32 Columns, uint32 Rows, bool bDropped = false)
{
	return FUintVector4(Tier, Cut0, Cut1, Columns | (Rows << 8) | GroundPropsShapeTests_Set | (bDropped ? GroundPropsShapeTests_Dropped : 0u));
}

// How far P is from the box Lo to Hi (negative in it), as CSCityLotShape.ush's LotShapeBoxDist.
double GroundPropsShapeTests_BoxDist(const FVector2D& P, const FVector2D& Lo, const FVector2D& Hi)
{
	const FVector2D Q(FMath::Max(Lo.X - P.X, P.X - Hi.X), FMath::Max(Lo.Y - P.Y, P.Y - Hi.Y));
	return FVector2D(FMath::Max(Q.X, 0.0), FMath::Max(Q.Y, 0.0)).Size() + FMath::Min(FMath::Max(Q.X, Q.Y), 0.0);
}

// A rectangle of a grid's cells in a plot's frame, as CSCityLotShape.ush's LotShapeRect.
void GroundPropsShapeTests_Rect(uint32 Rect, const FVector2D& Half, const FVector2D& Cell, bool bOpen, const FIntPoint& Grid, FVector2D& Lo, FVector2D& Hi)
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

// Bay (I, J)'s bit in plane Plane (0: the lowest tier's bays, 1: every tier's) of a drawn ground floor's masks from row Place, as
// CSCityLotShape.ush's LotShapeMaskBit lays them out: a bit a bay, 64 a row of the grid, two rows of the grid a row of the pool.
bool GroundPropsShapeTests_DrawnAt(TConstArrayView<FUintVector4> Shapes, uint32 Place, uint32 Plane, int32 I, int32 J)
{
	const uint32 Bit = uint32(J) * uint32(GroundPropsShapeTests_MaskSide) + uint32(I);
	const FUintVector4& Row = Shapes[int32(Place + Plane * (GroundPropsShapeTests_MaskRows / 2u) + (Bit >> 7))];
	const uint32 Words[4] = { Row.X, Row.Y, Row.Z, Row.W };
	return ((Words[(Bit >> 5) & 3u] >> (Bit & 31u)) & 1u) != 0u;
}

// A drawn ground floor's masks as the facade's prepare pass writes them: Bays' bays of a Columns by Rows grid, the lowest tier's and every
// tier's alike (one tier).
TArray<FUintVector4> GroundPropsShapeTests_Masks(int32 Columns, int32 Rows, TFunctionRef<bool(int32, int32)> Bays)
{
	TArray<FUintVector4> Masks;
	Masks.SetNumZeroed(int32(GroundPropsShapeTests_MaskRows));
	for (int32 J = 0; J < Rows; J++)
	{
		for (int32 I = 0; I < Columns; I++)
		{
			if (!Bays(I, J)) continue;
			const uint32 Bit = uint32(J) * uint32(GroundPropsShapeTests_MaskSide) + uint32(I);
			for (uint32 Plane = 0; Plane < 2u; Plane++)
			{
				FUintVector4& Row = Masks[int32(Plane * (GroundPropsShapeTests_MaskRows / 2u) + (Bit >> 7))];
				uint32* Words[4] = { &Row.X, &Row.Y, &Row.Z, &Row.W };
				*Words[(Bit >> 5) & 3u] |= 1u << (Bit & 31u);
			}
		}
	}
	return Masks;
}

// A point in a plot's frame, as CSCityGroundQuery.ush's GroundLotDist takes it: along the plot's X (its front turned clockwise) and its front,
// from its middle.
FVector2D GroundPropsShapeTests_Local(const CSCity::FGroundLot& Lot, const FVector2D& P)
{
	const FVector2D Front = Lot.Front.GetSafeNormal();
	const FVector2D D = P - Lot.Centre;
	return FVector2D(D.Dot(FVector2D(Front.Y, -Front.X)), D.Dot(Front));
}

bool GroundPropsShapeTests_OnPlot(const CSCity::FGroundLot& Lot, const FVector2D& P)
{
	const FVector2D Local = GroundPropsShapeTests_Local(Lot, P);
	return FMath::Abs(Local.X) < Lot.HalfWidth && FMath::Abs(Local.Y) < Lot.HalfDepth;
}

// How far Local (in a plot's frame, Half its half sizes) is from a drawn building's ground floor (its lowest tier's bays; Shapes the pool read
// back), as CSCityGroundQuery.ush's GroundLotDrawnDist: exact over the bays two round the point's each way, past them no more than the
// rectangle round its bays or two bays, inside no deeper than they reach; its rectangle alone where its masks lie past the pool's end.
double GroundPropsShapeTests_DrawnDist(const FVector2D& Local, const FVector2D& Half, const FUintVector4& Shape, TConstArrayView<FUintVector4> Shapes)
{
	const FIntPoint Grid(int32(Shape.W & 255u), int32((Shape.W >> 8) & 255u));
	if ((Shape.W & GroundPropsShapeTests_Dropped) != 0u || Shape.X == 0u || Grid.X == 0 || Grid.Y == 0) return 1e9;
	const FVector2D Cell(2.0 * Half.X / Grid.X, 2.0 * Half.Y / Grid.Y);
	FVector2D Lo;
	FVector2D Hi;
	GroundPropsShapeTests_Rect(Shape.X, Half, Cell, false, Grid, Lo, Hi);
	const double Box = GroundPropsShapeTests_BoxDist(Local, Lo, Hi);
	const double Reach = 2.0 * FMath::Min(Cell.X, Cell.Y);
	const uint32 Size = uint32(Shapes.Num());
	if (Box > Reach || Shape.Y > Size || Size - Shape.Y < GroundPropsShapeTests_MaskRows || Grid.X > GroundPropsShapeTests_MaskSide || Grid.Y > GroundPropsShapeTests_MaskSide) return Box;
	const FIntPoint At(FMath::FloorToInt32((Local.X + Half.X) / Cell.X), FMath::FloorToInt32((Local.Y + Half.Y) / Cell.Y));
	double Out = 1e9;
	double In = Reach;
	for (int32 DJ = -2; DJ <= 2; DJ++)
	{
		for (int32 DI = -2; DI <= 2; DI++)
		{
			const FIntPoint Bay = At + FIntPoint(DI, DJ);
			const FVector2D BayLo = -Half + FVector2D(Bay.X * Cell.X, Bay.Y * Cell.Y);
			const double D = GroundPropsShapeTests_BoxDist(Local, BayLo, BayLo + Cell);
			if (Bay.X >= 0 && Bay.Y >= 0 && Bay.X < Grid.X && Bay.Y < Grid.Y && GroundPropsShapeTests_DrawnAt(Shapes, Shape.Y, 0u, Bay.X, Bay.Y)) Out = FMath::Min(Out, D);
			else In = FMath::Min(In, D);
		}
	}
	if (Out > 0.0) return FMath::Min(Out, FMath::Max(Box, Reach));
	return -FMath::Max(In, 0.0);
}

// How far a point is from what stands on a plot, as CSCityGroundQuery.ush's GroundLotWallDist: its ground floor where Shapes (the pool read
// back) has one written at the plot's place (a drawn one's: GroundPropsShapeTests_DrawnDist), else its rectangle; 1e9 for a building dropped.
double GroundPropsShapeTests_WallDist(const CSCity::FGroundLot& Lot, TConstArrayView<FUintVector4> Shapes, const FVector2D& P)
{
	const FVector2D Local = GroundPropsShapeTests_Local(Lot, P);
	const FVector2D Half(Lot.HalfWidth, Lot.HalfDepth);
	if (Lot.Shape < 0 || Lot.Shape >= Shapes.Num() || (Shapes[int32(Lot.Shape)].W & GroundPropsShapeTests_Set) == 0u) return GroundPropsShapeTests_BoxDist(Local, -Half, Half);
	const FUintVector4& Shape = Shapes[int32(Lot.Shape)];
	if (Shape.Z == GroundPropsShapeTests_DrawnZ) return GroundPropsShapeTests_DrawnDist(Local, Half, Shape, Shapes);
	const FIntPoint Grid(int32(Shape.W & 255u), int32((Shape.W >> 8) & 255u));
	if ((Shape.W & GroundPropsShapeTests_Dropped) != 0u || Shape.X == 0u || Grid.X == 0 || Grid.Y == 0) return 1e9;
	const FVector2D Cell(2.0 * Half.X / Grid.X, 2.0 * Half.Y / Grid.Y);
	FVector2D Lo;
	FVector2D Hi;
	GroundPropsShapeTests_Rect(Shape.X, Half, Cell, false, Grid, Lo, Hi);
	double Dist = GroundPropsShapeTests_BoxDist(Local, Lo, Hi);
	for (const uint32 Cut : { Shape.Y, Shape.Z })
	{
		if (Cut == 0u) continue;
		GroundPropsShapeTests_Rect(Cut, Half, Cell, true, Grid, Lo, Hi);
		Dist = FMath::Max(Dist, -GroundPropsShapeTests_BoxDist(Local, Lo, Hi));
	}
	return Dist;
}

// The nearest of the plots' (CSCityGroundProps.usf's PropPlotDist). Below Within, the plots further than it are passed over.
double GroundPropsShapeTests_Nearest(TConstArrayView<CSCity::FGroundLot> Lots, TConstArrayView<FUintVector4> Shapes, const FVector2D& P, double Within = 1e9)
{
	double Best = 1e9;
	for (const CSCity::FGroundLot& Lot : Lots)
	{
		const double Radius = FVector2D(Lot.HalfWidth, Lot.HalfDepth).Size();
		if (Within < 1e9 && FVector2D::DistSquared(P, Lot.Centre) > FMath::Square(Radius + Within)) continue;
		Best = FMath::Min(Best, GroundPropsShapeTests_WallDist(Lot, Shapes, P));
	}
	return Best;
}

// A set of one prop: a 60 cm cube of type 1, kept off nothing but what stands on the plots (and their reach).
UCSCityGroundPropSet* GroundPropsShapeTests_PropSet(UStaticMesh* Cube)
{
	UCSCityGroundPropSet* Set = NewObject<UCSCityGroundPropSet>();
	Set->Types.SetNum(2);
	Set->Types[1].Name = TEXT("Test");
	Set->Types[1].AttemptsPerM2 = 0.5f;
	Set->Types[1].DefaultDensity = 1.0f;
	Set->Types[1].BuildingClearance = 0.0f;
	Set->Types[1].RoadClearance = 0.0f;
	Set->AutoType = 0;
	Set->AutoDensity = 0.0f;
	UCSCityGroundPropProfile* Profile = NewObject<UCSCityGroundPropProfile>();
	Profile->Mesh = Cube;
	Profile->Types = { 1 };
	Profile->bOverrideBounds = true;
	Profile->Bounds = FBox(FVector(-30.0, -30.0, 0.0), FVector(30.0, 30.0, 60.0));
	Set->Props.Add(Profile);
	return Set;
}

// How far a prop's middle keeps off a ground floor at least: its footprint's half side (the placement keeps its reach, more).
constexpr double GroundPropsShapeTests_HalfSide = 30.0;
}

// The ground props' placement (CSCityGroundPropsWrite.h) over plots whose ground floors are put in the pool by hand: an L (a notch out of its
// front right), a building dropped, a box, a plot with no place in the pool, a narrower and shallower base (an overhang's), a courtyard, a
// place never written, a U with a corner cut, a drawn courtyard (CityBitmapLayout_Plan.md step 2: its ground floor's masks after the others, a
// bit a bay) with its front right corner not drawn. Every candidate tried in the tile has, as its distance to what stands, the CPU's of the
// ground floors (the rectangle where there is none), and no prop stands over a ground floor. Props stand in the notch (only there of the L), on
// the dropped building's plot, round the narrower base, in the courtyard (only there), in the U's notch and cut and in the drawn one's court and
// corner (only there); none on the box, on the plot with no place, nor on the place never written. Without the pool every plot is its
// rectangle: no prop on any.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundPropsLotShapeTest, "PCGPlugins.CSRoadNet.City.GroundPropsLotShape",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundPropsLotShapeTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (!TestNotNull(TEXT("the engine's cube"), Cube)) return false;
	UCSCityGroundPropSet* Set = GroundPropsShapeTests_PropSet(Cube);
	Set->CandidatePitch = 100.0f;
	Set->Seed = 11;
	TArray<FString> Problems;
	const CSCity::FGroundPropTable Table = CSCity::GroundPropTable(*Set, &Problems);
	if (!TestEqual(TEXT("the table: its prop"), Table.Props.Num(), 1)) return false;

	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	// The height map at 0 all round; type 1 south of the road, density 1, no dirt.
	const FVector2D PaintMin(-3000.0, -3000.0);
	const FVector2D PaintMax(15000.0, 15000.0);
	Field->TerraceStep = 75.0f;
	Field->SetTerraceInBox(PaintMin, PaintMax, 0.0f);
	Field->SetPropTypeInBox(PaintMin, FVector2D(PaintMax.X, 7999.0), 1);
	Field->SetPropDensityInBox(PaintMin, PaintMax, 1.0f);
	Field->SetPropDirtInBox(PaintMin, PaintMax, 0.0f);

	// A tile of 120 m, a road along X at y = 90 m on a road map of its own (as City.GroundProps), the plots south of it, their fronts +Y, a
	// 500 cm grid each.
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
	struct FPlot
	{
		const TCHAR* Name;
		FVector2D Centre;
		FVector2D Half;
		int64 Shape;
	};
	const TArray<FPlot> Plots = {
		{ TEXT("the L"), FVector2D(1500.0, 1500.0), FVector2D(1000.0), 0 },
		{ TEXT("the dropped"), FVector2D(4000.0, 1500.0), FVector2D(1000.0), 1 },
		{ TEXT("the box"), FVector2D(6500.0, 1500.0), FVector2D(1000.0), 2 },
		{ TEXT("the one with no place"), FVector2D(9000.0, 1500.0), FVector2D(1000.0), INDEX_NONE },
		{ TEXT("the narrower base"), FVector2D(1500.0, 5000.0), FVector2D(1000.0), 3 },
		{ TEXT("the courtyard"), FVector2D(4500.0, 5000.0), FVector2D(1250.0), 4 },
		{ TEXT("the place never written"), FVector2D(7500.0, 5000.0), FVector2D(1000.0), 5 },
		{ TEXT("the U"), FVector2D(10500.0, 5000.0), FVector2D(1500.0, 1000.0), 6 },
		{ TEXT("the drawn courtyard"), FVector2D(11000.0, 1500.0), FVector2D(900.0), 7 },
	};
	TArray<FUintVector4> Rows = {
		// The L: its front right quarter cut out (open to the right and the front).
		GroundPropsShapeTests_Shape(GroundPropsShapeTests_Cells(0, 4, 0, 4), GroundPropsShapeTests_Cells(2, 4, 2, 4), 0u, 4, 4),
		GroundPropsShapeTests_Shape(0u, 0u, 0u, 4, 4, true),
		GroundPropsShapeTests_Shape(GroundPropsShapeTests_Cells(0, 4, 0, 4), 0u, 0u, 4, 4),
		// A base a column in from each side and a row back from the front.
		GroundPropsShapeTests_Shape(GroundPropsShapeTests_Cells(1, 3, 0, 3), 0u, 0u, 4, 4),
		// The middle 3 x 3 of 5 x 5 cut out: shut on every side.
		GroundPropsShapeTests_Shape(GroundPropsShapeTests_Cells(0, 5, 0, 5), GroundPropsShapeTests_Cells(1, 4, 1, 4), 0u, 5, 5),
		FUintVector4(0u, 0u, 0u, 0u),
		// 6 x 4: the middle two columns of the front half out (open to the front), and the back left cell.
		GroundPropsShapeTests_Shape(GroundPropsShapeTests_Cells(0, 6, 0, 4), GroundPropsShapeTests_Cells(2, 4, 2, 4), GroundPropsShapeTests_Cells(0, 1, 0, 1), 6, 4),
	};
	// The drawn courtyard: 8 x 8 bays (225 cm), all but a court of the middle 4 x 4 and the front right 2 x 2 (open to the right and the front);
	// the rectangle round them, its masks after the ground floors.
	const uint32 MaskPlace = uint32(Rows.Num()) + 1u;
	Rows.Add(FUintVector4(GroundPropsShapeTests_Cells(0, 8, 0, 8), MaskPlace, GroundPropsShapeTests_DrawnZ, 8u | (8u << 8) | GroundPropsShapeTests_Set));
	Rows.Append(GroundPropsShapeTests_Masks(8, 8, [](int32 I, int32 J) { return !(I >= 2 && I < 6 && J >= 2 && J < 6) && !(I >= 6 && J >= 6); }));
	for (const FPlot& Plot : Plots)
	{
		CSCity::FGroundLot& Lot = Tile.Lots.AddDefaulted_GetRef();
		Lot.Centre = Plot.Centre;
		Lot.Front = FVector2D(0.0, 1.0);
		Lot.HalfWidth = Plot.Half.X;
		Lot.HalfDepth = Plot.Half.Y;
		Lot.Shape = Plot.Shape;
	}
	CSCity::GroundTerracesAndPaths(World, FBox2D(Tile.Min, Tile.Min + FVector2D(Tile.Size)).ExpandBy(CSCity::GroundTileMargin), Tile);

	// The pool, written by hand and read back.
	const TSharedPtr<CSCity::FFacadeShapePool, ESPMode::ThreadSafe> Pool = MakeShared<CSCity::FFacadeShapePool, ESPMode::ThreadSafe>();
	Pool->WriteForTest(Rows);
	const TArray<FUintVector4> Shapes = Pool->ReadForTest();
	if (!TestTrue(FString::Printf(TEXT("the pool: read back (%d ground floors)"), Shapes.Num()), Shapes.Num() >= Rows.Num())) return false;
	bool bAsWritten = true;
	for (int32 Row = 0; Row < Rows.Num(); Row++) bAsWritten &= Shapes[Row] == Rows[Row];
	for (int32 Row = Rows.Num(); Row < Shapes.Num(); Row++) bAsWritten &= Shapes[Row] == FUintVector4(0u, 0u, 0u, 0u);
	TestTrue(TEXT("the pool: as written, zeros past it"), bAsWritten);

	Tile.LotShapes = Pool;
	const CSCity::FGroundPropLayout With = CSCity::LayoutGroundProps(Table, Tile, Field->PropField(), Field->GpuField());
	Tile.LotShapes.Reset();
	const CSCity::FGroundPropLayout Without = CSCity::LayoutGroundProps(Table, Tile, Field->PropField(), Field->GpuField());

	// Each layout: every candidate tried in the tile measured as the CPU measures it (no pool: every plot its rectangle), the kept ones, and
	// none over a ground floor.
	auto Check = [&](const TCHAR* What, const CSCity::FGroundPropLayout& Out, TConstArrayView<FUintVector4> Read)
	{
		int32 Tried = 0;
		int32 Off = 0;
		double Worst = 0.0;
		TArray<FVector2D> Kept;
		for (const CSCity::FGroundPropCandidate& C : Out.Candidates)
		{
			if (!C.bInTile) continue;
			if (C.State == CSCity::EGroundPropState::Kept) Kept.Add(C.Point);
			if (!C.bAttempt || C.Prop == INDEX_NONE) continue;
			Tried++;
			const double Cpu = GroundPropsShapeTests_Nearest(Tile.Lots, Read, C.Point);
			const double Error = FMath::Abs(Cpu - double(C.WallDist));
			Worst = FMath::Max(Worst, Error);
			if (Error > 0.1 && Off++ < 4) AddError(FString::Printf(TEXT("%s: (%.1f, %.1f) measured %.3f cm from what stands, the CPU %.3f"), What, C.Point.X, C.Point.Y, C.WallDist, Cpu));
		}
		TestTrue(FString::Printf(TEXT("%s: candidates tried (%d)"), What, Tried), Tried > 100);
		TestEqual(FString::Printf(TEXT("%s: what stands measured as the CPU does (worst %.4f cm)"), What, Worst), Off, 0);
		int32 Over = 0;
		for (const FVector2D& P : Kept)
		{
			const double Dist = GroundPropsShapeTests_Nearest(Tile.Lots, Read, P);
			if (Dist < GroundPropsShapeTests_HalfSide - 0.1 && Over++ < 4) AddError(FString::Printf(TEXT("%s: a prop at (%.1f, %.1f), %.1f cm from what stands"), What, P.X, P.Y, Dist));
		}
		TestEqual(FString::Printf(TEXT("%s: no prop over what stands"), What), Over, 0);
		return Kept;
	};
	const TArray<FVector2D> KeptWith = Check(TEXT("with the pool"), With, Shapes);
	const TArray<FVector2D> KeptWithout = Check(TEXT("without"), Without, TConstArrayView<FUintVector4>());
	AddInfo(FString::Printf(TEXT("%d props kept with the pool, %d without; %u tries"), KeptWith.Num(), KeptWithout.Num(), With.Attempts));

	// Plot by plot: how many stand on it either way, and where.
	auto On = [](const CSCity::FGroundLot& Lot, const TArray<FVector2D>& Kept, TFunctionRef<bool(const FVector2D&)> Where, int32& OutElsewhere)
	{
		int32 Count = 0;
		OutElsewhere = 0;
		for (const FVector2D& P : Kept)
		{
			if (!GroundPropsShapeTests_OnPlot(Lot, P)) continue;
			Count++;
			OutElsewhere += Where(GroundPropsShapeTests_Local(Lot, P)) ? 0 : 1;
		}
		return Count;
	};
	auto Anywhere = [](const FVector2D&) { return true; };
	for (int32 Index = 0; Index < Plots.Num(); Index++)
	{
		const FPlot& Plot = Plots[Index];
		const CSCity::FGroundLot& Lot = Tile.Lots[Index];
		int32 Elsewhere = 0;
		int32 Ignored = 0;
		TFunction<bool(const FVector2D&)> Where = Anywhere;
		// The L's notch, the courtyard (from -750 to 750 each way), the drawn one's court (from -450 to 450) and front right corner.
		if (Index == 0) Where = [](const FVector2D& L) { return L.X > 0.0 && L.Y > 0.0; };
		if (Index == 5) Where = [](const FVector2D& L) { return FMath::Abs(L.X) < 750.0 && FMath::Abs(L.Y) < 750.0; };
		if (Index == 8) Where = [](const FVector2D& L) { return (FMath::Abs(L.X) < 450.0 && FMath::Abs(L.Y) < 450.0) || (L.X > 450.0 && L.Y > 450.0); };
		const int32 WithCount = On(Lot, KeptWith, Where, Elsewhere);
		const int32 WithoutCount = On(Lot, KeptWithout, Anywhere, Ignored);
		AddInfo(FString::Printf(TEXT("%s: %d props on it with the pool, %d without"), Plot.Name, WithCount, WithoutCount));
		TestEqual(FString::Printf(TEXT("%s: without the pool, a rectangle no prop stands on"), Plot.Name), WithoutCount, 0);
		const bool bRoom = Index == 0 || Index == 1 || Index == 4 || Index == 5 || Index == 7 || Index == 8;
		if (bRoom) TestTrue(FString::Printf(TEXT("%s: props where its ground floor leaves room (%d)"), Plot.Name, WithCount), WithCount > 0);
		else TestEqual(FString::Printf(TEXT("%s: no prop on it"), Plot.Name), WithCount, 0);
		TestEqual(FString::Printf(TEXT("%s: only where it leaves room"), Plot.Name), Elsewhere, 0);
	}
	return true;
}

// On a network whose batch buildings the kit's modules put together (City.GroundPropsNetwork's road and ground, type 1 painted over the
// base): every plot the ground takes with a place in the pool has its ground floor written there, and no prop stands over one. The overhang
// painted over the base narrows ground floors and moves no plot: the ground's fingerprints and meshes are as they were (no ground written),
// the props are written again in the tiles round the floors that changed, more of them on the plots (under the overhangs), and still none
// over a ground floor. The overhang taken off brings every ground floor and every tile's props back to what they were.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundPropsFollowBuildingsTest, "PCGPlugins.CSRoadNet.City.GroundPropsFollowBuildings",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundPropsFollowBuildingsTest::RunTest(const FString& Parameters)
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
	if (!TestNotNull(TEXT("the engine's cube"), Cube)) return false;
	UCSCityGroundKit* Kit = DuplicateObject<UCSCityGroundKit>(Default, GetTransientPackage());
	Kit->Props = GroundPropsShapeTests_PropSet(Cube);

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

	// What stands: every plot the ground takes (once), the pool read back, where the props stand, each tile's fingerprints and ground mesh.
	struct FState
	{
		TArray<CSCity::FGroundLot> Lots;
		TArray<FUintVector4> Shapes;
		TArray<FVector2D> Props;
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
			TArray<FVector4f> Rows;
			if (!Component->DebugReadInstanceRowsSync(Rows)) continue;
			const FTransform ToWorld = Component->GetComponentTransform();
			for (int32 Row = 0; Row + CS_GPU_INSTANCED_ROW_FLOAT4S <= Rows.Num(); Row += CS_GPU_INSTANCED_ROW_FLOAT4S)
			{
				if (Rows[Row + 3].W < 0.0f) continue;
				Out.Props.Add(FVector2D(ToWorld.TransformPosition(FVector(Rows[Row + 3]))));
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
	// Every plot given a place has its ground floor written there; no prop stands over one. How many props stand on plots.
	auto Check = [&](const TCHAR* What, const FState& State)
	{
		int32 Placed = 0;
		int32 Unwritten = 0;
		int32 Dropped = 0;
		int32 Smaller = 0;
		for (const CSCity::FGroundLot& Lot : State.Lots)
		{
			if (Lot.Shape < 0) continue;
			Placed++;
			if (Lot.Shape >= State.Shapes.Num() || (State.Shapes[int32(Lot.Shape)].W & GroundPropsShapeTests_Set) == 0u)
			{
				Unwritten++;
				continue;
			}
			const FUintVector4& Shape = State.Shapes[int32(Lot.Shape)];
			if ((Shape.W & GroundPropsShapeTests_Dropped) != 0u) Dropped++;
			else if (Shape.Y != 0u || Shape.Z != 0u || Shape.X != GroundPropsShapeTests_Cells(0, Shape.W & 255u, 0, (Shape.W >> 8) & 255u)) Smaller++;
		}
		TestTrue(FString::Printf(TEXT("%s: ground floors in the pool (%d plots of %d)"), What, Placed, State.Lots.Num()), Placed > 0);
		TestEqual(FString::Printf(TEXT("%s: every plot given a place, its ground floor written"), What), Unwritten, 0);
		int32 Over = 0;
		int32 OnPlots = 0;
		for (const FVector2D& P : State.Props)
		{
			const double Dist = GroundPropsShapeTests_Nearest(State.Lots, State.Shapes, P, GroundPropsShapeTests_HalfSide);
			if (Dist < GroundPropsShapeTests_HalfSide - 0.5 && Over++ < 4) AddError(FString::Printf(TEXT("%s: a prop at (%.1f, %.1f), %.1f cm from what stands"), What, P.X, P.Y, Dist));
			for (const CSCity::FGroundLot& Lot : State.Lots)
			{
				if (!GroundPropsShapeTests_OnPlot(Lot, P)) continue;
				OnPlots++;
				break;
			}
		}
		TestEqual(FString::Printf(TEXT("%s: no prop over what stands"), What), Over, 0);
		AddInfo(FString::Printf(TEXT("%s: %d plots, %d with a ground floor (%d dropped, %d smaller than the plot); %d props, %d on plots"), What, State.Lots.Num(), Placed, Dropped, Smaller,
			State.Props.Num(), OnPlots));
		return OnPlots;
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
	const int32 BuiltOnPlots = Check(TEXT("built"), Built);
	TestTrue(FString::Printf(TEXT("built: props standing (%d)"), Built.Props.Num()), Built.Props.Num() > 0);

	// The overhang over the base: the same plots, narrower ground floors; the props written again round them, the ground not.
	Field->SetOverhangInBox(PaintMin, PaintMax, ECSCityOverhangField::Always);
	Build();
	TestEqual(TEXT("overhang: error"), Network->LastError, FString());
	const FState Overhung = Read();
	TestTrue(TEXT("overhang: the ground's fingerprints as they were (no plot moved)"), Overhung.Ground.OrderIndependentCompareEqual(Built.Ground));
	TestTrue(TEXT("overhang: the ground's meshes as they were (none written)"), SameMeshes(Built.Meshes, Overhung.Meshes));
	TestEqual(TEXT("overhang: nothing written that the GPU did not list"), Network->GroundWrittenUnlistedForTest(), 0);
	const TMap<FIntPoint, FUintVector4> BuiltFloors = Floors(Built);
	const TMap<FIntPoint, FUintVector4> OverhungFloors = Floors(Overhung);
	int32 Narrowed = 0;
	for (const TPair<FIntPoint, FUintVector4>& Pair : OverhungFloors) if (const FUintVector4* Was = BuiltFloors.Find(Pair.Key); Was && *Was != Pair.Value) Narrowed++;
	TestTrue(FString::Printf(TEXT("overhang: ground floors changed (%d of %d)"), Narrowed, OverhungFloors.Num()), Narrowed > 0);
	const int32 PropTiles = ChangedTiles(Built.PropHashes, Overhung.PropHashes);
	AddInfo(FString::Printf(TEXT("overhang: %d of %d tiles' props changed, %d written by the last write, %d ground tiles written"), PropTiles, Overhung.PropHashes.Num(), Network->GroundPropTilesRebuilt,
		Network->GroundTilesRebuilt));
	TestTrue(TEXT("overhang: props written again"), PropTiles > 0);
	TestEqual(TEXT("overhang: no ground written"), Network->GroundTilesRebuilt, 0);
	const int32 OverhungOnPlots = Check(TEXT("overhang"), Overhung);
	TestTrue(FString::Printf(TEXT("overhang: more props on the plots, under the overhangs (%d, %d before)"), OverhungOnPlots, BuiltOnPlots), OverhungOnPlots > BuiltOnPlots);

	// Taken off: every ground floor and every tile's props as they were.
	Field->SetOverhangInBox(PaintMin, PaintMax, ECSCityOverhangField::Unset);
	Build();
	TestEqual(TEXT("taken off: error"), Network->LastError, FString());
	const FState Back = Read();
	TestTrue(TEXT("taken off: the ground's fingerprints as they were"), Back.Ground.OrderIndependentCompareEqual(Built.Ground));
	TestTrue(TEXT("taken off: the ground's meshes as they were"), SameMeshes(Built.Meshes, Back.Meshes));
	TestTrue(TEXT("taken off: every ground floor as it was"), Floors(Back).OrderIndependentCompareEqual(BuiltFloors));
	TestEqual(TEXT("taken off: every tile's props as they were"), ChangedTiles(Built.PropHashes, Back.PropHashes), 0);
	Check(TEXT("taken off"), Back);
	return true;
}

#endif
