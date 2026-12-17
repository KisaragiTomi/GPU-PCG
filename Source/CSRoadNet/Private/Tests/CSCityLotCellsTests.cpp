// CityBitmapLayout_Plan.md step 1: batch plots with drawn shapes (CSCityLotCells.h) through the derive, projected onto the roads
// (CSCity.LotsProjectToRoads 1, decoupled, seated). A network at the world's origin building its batch buildings in 64 m tiles, no vacancy, no
// ground, the engine's cube as every building, the least plot 10 m, its base the facing layer over (0, 0)-(210, 175) m with nothing painted,
// its plots 48 by 40 m (Interior Depth 40 m; a line's pieces of 256 m in five slots, Frontage 50 m, so 51.2 m each, less a Gap of 3.2 m): rows
// A (nearest y = 0), B and C, four plots each by x; a road far off (y = -200 m) so that it builds. Laid out once to find the plots; then a path 3 m wide in the hole of A2's ring and one across the arm of
// A3's L, a road along the middle of A4 from just past its front to 60 m behind it, a terrace of 150 cm over B2 and a metre round it and one
// in the notch of B3's L (over B3's middle); built again, every plot derived again (Before); the shapes given to the plots, every plot
// derived again (After). The shapes are 1 m cells over each plot's rectangle (columns along +X, rows from its back), their arms 14 m wide at
// least (the least plot, 10 m, keeps them) and the slivers 6 m at most (it takes them away):
//   A1 an L (an arm 16 m wide along its left side, 34 m deep; one 16 m deep across it, its front 6 m short of the plot's, 40 m wide) of 4
//      storeys, a 2 by 2 of 9, and a sliver 5 by 6 m of 15 off its arm's back: one piece, the L's box (40 by 34 m), 9 storeys high, its cells
//      the L's (the sliver gone).
//   A2 a ring (arms 14 m at its back and front, 16 m at its sides) of 6 storeys: built (the path in its hole is off its cells: Before, the plot
//      whole was not), its cells the ring's (the hole kept), its rectangle the plot's.
//   A3 an L, the path across its arm: not built.
//   A4 every cell, 3 storeys left of the middle and 7 right of it: cut by the road into two pieces, each with cells of its own (within its
//      rectangle, the shape's, none the other's), 3 and 7 storeys high, neither pushed.
//   B1 a cross of arms 6 m wide: not built.
//   B2 every cell, 4 storeys, wholly on the terrace: on it.
//   B3 an L (an arm 16 m wide along its left side, one 16 m deep across its front), the terrace in its notch: built on the ground (Before, the
//      plot whole was not), its cells the L's.
//   C1-C4 no shape: as Before, bit for bit.
// Each shaped plot's base row names its entry; a piece names the slot after it of its place among the row's pieces; the entries are as given.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityCVarPin.h"
#include "CSCityFacadeKit.h"
#include "CSCityFieldActor.h"
#include "CSCityLayout.h"
#include "CSCityLotCells.h"
#include "CSCityLotsGpu.h"
#include "CSCityPathActor.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
// The engine's cube with Nanite on, as every building.
UStaticMesh* CSCityLotCellsTests_Cube()
{
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (!Cube) return nullptr;
	UStaticMesh* Mesh = DuplicateObject<UStaticMesh>(Cube, GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UStaticMesh::StaticClass(), TEXT("SM_CSCityLotCells")));
	FMeshNaniteSettings Settings = Mesh->GetNaniteSettings();
	Settings.bEnabled = true;
	Mesh->SetNaniteSettings(Settings);
	TArray<FText> Errors;
	Mesh->Build(/*bInSilent*/ true, &Errors);
	return Mesh;
}

// A straight Small Road under the network, point to point.
ACSRoadSplineActor* CSCityLotCellsTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector2D& A, const FVector2D& B)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = TEXT("Small Road");
	Road->Spline->SetSplinePoints({ FVector(A, 0.0), FVector(B, 0.0) }, ESplineCoordinateSpace::Local);
	for (int32 I = 0; I < 2; I++) Road->Spline->SetSplinePointType(I, ESplinePointType::Linear, I == 1);
	return Road;
}

// A path 3 m wide, point to point.
ACSCityPathActor* CSCityLotCellsTests_Path(UWorld* World, const FVector2D& A, const FVector2D& B)
{
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!Path) return nullptr;
	Path->Width = 3.0f;
	Path->Path->SetSplinePoints({ FVector(A, 0.0), FVector(B, 0.0) }, ESplineCoordinateSpace::World);
	return Path;
}

// A base plot facing +Y and its base row.
struct FCSCityLotCellsTests_Plot
{
	CSCity::FLot Lot;
	int32 Row = INDEX_NONE;

	// Its back-left corner (cm), where its shape's cells start.
	FVector2D Corner() const { return Lot.Centre - FVector2D(Lot.Width, Lot.Depth) * 0.5; }
};

// The base's plots facing +Y (the facing layer's), in rows by y (nearest y = 0 first), each by x (read back: waits for the GPU).
TArray<TArray<FCSCityLotCellsTests_Plot>> CSCityLotCellsTests_Rows(const ACSRoadNetworkActor& Network)
{
	TArray<TArray<FCSCityLotCellsTests_Plot>> Out;
	const CSCity::FLotsGpu* Gpu = Network.CurrentLotsGpu();
	if (!Gpu) return Out;
	TArray<int32> Rows;
	TArray<CSCity::FLot> Lots = Gpu->ReadBaseForTest(Gpu->NumInteriorRows(), &Rows);
	TArray<FCSCityLotCellsTests_Plot> Plots;
	for (int32 I = 0; I < Lots.Num() && I < Rows.Num(); I++)
	{
		if (!Lots[I].Front.Equals(FVector2D(0.0, 1.0), 1.0e-3)) continue;
		FCSCityLotCellsTests_Plot& Plot = Plots.AddDefaulted_GetRef();
		Plot.Lot = MoveTemp(Lots[I]);
		Plot.Row = Rows[I];
	}
	Plots.Sort([](const FCSCityLotCellsTests_Plot& A, const FCSCityLotCellsTests_Plot& B) { return A.Lot.Centre.Y < B.Lot.Centre.Y; });
	for (FCSCityLotCellsTests_Plot& Plot : Plots)
	{
		if (Out.Num() == 0 || FMath::Abs(Out.Last()[0].Lot.Centre.Y - Plot.Lot.Centre.Y) > 100.0) Out.AddDefaulted();
		Out.Last().Add(MoveTemp(Plot));
	}
	for (TArray<FCSCityLotCellsTests_Plot>& Row : Out) Row.Sort([](const FCSCityLotCellsTests_Plot& A, const FCSCityLotCellsTests_Plot& B) { return A.Lot.Centre.X < B.Lot.Centre.X; });
	return Out;
}

// A plot's shape: its rectangle in 1 m cells, each cell's storeys Storeys(column, row).
CSCity::FLotCells CSCityLotCellsTests_Shape(const CSCity::FLot& Plot, TFunctionRef<uint8(int32, int32)> Storeys)
{
	CSCity::FLotCells Shape;
	Shape.Axis = FVector2D(Plot.Front.Y, -Plot.Front.X);
	Shape.Cell = 100.0;
	Shape.Columns = FMath::RoundToInt32(Plot.Width / Shape.Cell);
	Shape.Rows = FMath::RoundToInt32(Plot.Depth / Shape.Cell);
	Shape.Corner = Plot.Centre - Shape.Axis * (Plot.Width * 0.5) - Plot.Front * (Plot.Depth * 0.5);
	Shape.Storeys.SetNumZeroed(Shape.Columns * Shape.Rows);
	for (int32 Row = 0; Row < Shape.Rows; Row++) for (int32 Column = 0; Column < Shape.Columns; Column++) Shape.Storeys[Row * Shape.Columns + Column] = Storeys(Column, Row);
	return Shape;
}

// A row's pieces.
TArray<CSCity::FLotPiece> CSCityLotCellsTests_PiecesOf(const TArray<TPair<int32, CSCity::FLotPiece>>& Pieces, int32 Row)
{
	TArray<CSCity::FLotPiece> Out;
	for (const TPair<int32, CSCity::FLotPiece>& Pair : Pieces) if (Pair.Key == Row) Out.Add(Pair.Value);
	return Out;
}

// A piece as text, every field as it reads back.
FString CSCityLotCellsTests_Line(const CSCity::FLotPiece& Piece)
{
	const CSCity::FLot& Lot = Piece.Lot;
	FString Line = FString::Printf(TEXT("flags %08x tile %d %d id %016llx cells %u corners %d"), Piece.Flags, Piece.Tile.X, Piece.Tile.Y, Lot.Id, Lot.Cells, Lot.Corners.Num());
	for (const FVector2D& C : Lot.Corners) Line += FString::Printf(TEXT(" %.17g %.17g"), C.X, C.Y);
	for (const double Value : { Lot.Centre.X, Lot.Centre.Y, Lot.Front.X, Lot.Front.Y, Lot.Width, Lot.Depth, Lot.Base, Lot.Height, Lot.FrontHeightStart, Lot.FrontHeightEnd,
		Lot.FrontRoom, Lot.Drop, Lot.DropX, Lot.DropY }) Line += FString::Printf(TEXT(" %.17g"), Value);
	return Line;
}

// What a test expects of a shaped plot's piece: its cells (Storeys, as the shape's: 0 where none), its rectangle (its centre, width and depth,
// facing +Y), its height.
struct FCSCityLotCellsTests_Expect
{
	TArray<uint8> Storeys;
	FVector2D Centre = FVector2D::ZeroVector;
	double Width = 0.0;
	double Depth = 0.0;
	double Height = 0.0;
};

// A piece of a shaped plot (its entry at Ref of Shape) checked against Expected: its slot (a slot after the entry), its cells as the pool holds
// them, its rectangle and its corners, its height.
void CSCityLotCellsTests_Check(FAutomationTestBase& Test, const TCHAR* Name, const CSCity::FLotPiece& Piece, const CSCity::FLotCells& Shape, uint32 Ref,
	TConstArrayView<uint32> Pool, const FVector2D& Origin, const FCSCityLotCellsTests_Expect& Expected)
{
	const CSCity::FLot& Lot = Piece.Lot;
	const uint32 Entry = CSCity::LotCellsEntryWords(Shape.Columns, Shape.Rows);
	Test.TestEqual(FString::Printf(TEXT("%s: its slot is the first after its plot's entry"), Name), Lot.Cells, Ref + Entry);
	CSCity::FLotCells Cut;
	if (!Test.TestTrue(FString::Printf(TEXT("%s: its slot reads back"), Name), CSCity::ReadLotCells(Pool, Lot.Cells, Origin, Cut))) return;
	Test.TestTrue(FString::Printf(TEXT("%s: its slot's grid is its plot's"), Name), Cut.Columns == Shape.Columns && Cut.Rows == Shape.Rows && Cut.Corner.Equals(Shape.Corner, 0.01)
		&& Cut.Axis.Equals(Shape.Axis, 1.0e-6) && Cut.Cell == Shape.Cell);
	Test.TestNotEqual(FString::Printf(TEXT("%s: its cells hashed"), Name), Cut.Hash, 0u);
	int32 Wrong = 0;
	FString First;
	for (int32 I = 0; I < Expected.Storeys.Num() && I < Cut.Storeys.Num(); I++)
	{
		if (Cut.Storeys[I] == Expected.Storeys[I]) continue;
		if (Wrong++ == 0) First = FString::Printf(TEXT(" (first: column %d row %d, %d for %d)"), I % Shape.Columns, I / Shape.Columns, Cut.Storeys[I], Expected.Storeys[I]);
	}
	Test.TestEqual(FString::Printf(TEXT("%s: cells not as expected%s"), Name, *First), Wrong, 0);
	Test.TestTrue(FString::Printf(TEXT("%s: its rectangle (%s %.1f x %.1f; expected %s %.1f x %.1f)"), Name, *Lot.Centre.ToString(), Lot.Width, Lot.Depth, *Expected.Centre.ToString(),
		Expected.Width, Expected.Depth), Lot.Centre.Equals(Expected.Centre, 0.5) && FMath::IsNearlyEqual(Lot.Width, Expected.Width, 0.5)
		&& FMath::IsNearlyEqual(Lot.Depth, Expected.Depth, 0.5) && Lot.Front.Equals(FVector2D(0.0, 1.0), 1.0e-4));
	bool bCorners = Lot.Corners.Num() == 4;
	for (int32 C = 0; bCorners && C < 4; C++)
	{
		const FVector2D Away = Lot.Corners[C] - Expected.Centre;
		bCorners = FMath::IsNearlyEqual(FMath::Abs(Away.X), Expected.Width * 0.5, 0.5) && FMath::IsNearlyEqual(FMath::Abs(Away.Y), Expected.Depth * 0.5, 0.5);
	}
	Test.TestTrue(FString::Printf(TEXT("%s: its corners its rectangle's"), Name), bCorners);
	Test.TestTrue(FString::Printf(TEXT("%s: its height (%.1f; expected %.1f)"), Name, Lot.Height, Expected.Height), FMath::IsNearlyEqual(Lot.Height, Expected.Height, 0.5));
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotCellsProjectedTest, "PCGPlugins.CSRoadNet.City.LotCells.Projected",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotCellsProjectedTest::RunTest(const FString& Parameters)
{
	const FCSCityCVarPin Seat(TEXT("CSCity.LotsSeatInDerive"), 1, TEXT("LotCells"));
	const FCSCityCVarPin Decoupled(TEXT("CSCity.LotsBaseDecoupled"), 1, TEXT("LotCells"));
	const FCSCityCVarPin Facing(TEXT("CSCity.LotsFacingField"), 1, TEXT("LotCells"));
	const FCSCityCVarPin Project(TEXT("CSCity.LotsProjectToRoads"), 1, TEXT("LotCells"));
	const FCSCityCVarPin Unpainted(TEXT("CSCity.LotsBasePaintedOnly"), 0, TEXT("LotCells"));
	for (const FCSCityCVarPin* Pin : { &Seat, &Decoupled, &Facing, &Project, &Unpainted }) if (!Pin->Holds(*this)) return true;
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
	Field->TerraceStep = 75.0f;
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
	Network->Lots.Frontage = 50.0f;
	Network->Lots.Gap = 3.2f;
	Network->Lots.InteriorDepth = 40.0f;
	Network->Lots.BaseArea = FBox2D(FVector2D(0.0, 0.0), FVector2D(210.0, 175.0));
	if (UStaticMesh* House = CSCityLotCellsTests_Cube()) Network->BuildingMeshes = { House };
	if (!TestNotNull(TEXT("far road"), CSCityLotCellsTests_Road(World, Network, FVector2D(-10000.0, -20000.0), FVector2D(30000.0, -20000.0)))) return false;
	Network->Rebuild();
	CSMeshWrite::LandMeshWrites();
	if (!TestEqual(TEXT("laid out: error"), Network->LastError, FString())) return false;
	const TArray<TArray<FCSCityLotCellsTests_Plot>> Laid = CSCityLotCellsTests_Rows(*Network);
	const bool bThree = Laid.Num() >= 3 && Laid[0].Num() >= 4 && Laid[1].Num() >= 4 && Laid[2].Num() >= 4;
	if (!TestTrue(FString::Printf(TEXT("three rows of four plots 48 by 40 m (%d rows)"), Laid.Num()), bThree)) return false;
	for (int32 R = 0; R < 3; R++) for (int32 I = 0; I < 4; I++)
	{
		const CSCity::FLot& Lot = Laid[R][I].Lot;
		if (!TestTrue(FString::Printf(TEXT("plot %c%d is 48 by 40 m (%.1f x %.1f)"), TCHAR('A' + R), I + 1, Lot.Width, Lot.Depth),
			FMath::IsNearlyEqual(Lot.Width, 4800.0, 1.0) && FMath::IsNearlyEqual(Lot.Depth, 4000.0, 1.0))) return false;
	}

	// The paths, the road and the terraces round the plots, then all built again.
	const FVector2D A2 = Laid[0][1].Corner();
	const FVector2D A3 = Laid[0][2].Corner();
	const FVector2D A4 = Laid[0][3].Corner();
	const FVector2D B2 = Laid[1][1].Corner();
	const FVector2D B3 = Laid[1][2].Corner();
	if (!TestNotNull(TEXT("path in A2's hole"), CSCityLotCellsTests_Path(World, A2 + FVector2D(2000.0, 2000.0), A2 + FVector2D(2800.0, 2000.0)))) return false;
	if (!TestNotNull(TEXT("path across A3's arm"), CSCityLotCellsTests_Path(World, A3 + FVector2D(400.0, 800.0), A3 + FVector2D(1200.0, 800.0)))) return false;
	if (!TestNotNull(TEXT("road along A4"), CSCityLotCellsTests_Road(World, Network, A4 + FVector2D(2400.0, 4100.0), A4 + FVector2D(2400.0, -6000.0)))) return false;
	Field->SetTerraceInBox(B2 - FVector2D(100.0, 100.0), B2 + FVector2D(4900.0, 4100.0), 150.0f);
	Field->SetTerraceInBox(B3 + FVector2D(2000.0, 200.0), B3 + FVector2D(4600.0, 2100.0), 150.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	CSMeshWrite::LandMeshWrites();
	if (!TestEqual(TEXT("built: error"), Network->LastError, FString())) return false;
	Network->RederiveAllLotsForTest();
	CSMeshWrite::LandMeshWrites();
	// The plots as laid out again (the base follows no road, path or terrace), their rows.
	const TArray<TArray<FCSCityLotCellsTests_Plot>> Plots = CSCityLotCellsTests_Rows(*Network);
	if (!TestTrue(TEXT("built: three rows of four plots"), Plots.Num() >= 3 && Plots[0].Num() >= 4 && Plots[1].Num() >= 4 && Plots[2].Num() >= 4)) return false;
	bool bWhere = true;
	for (int32 R = 0; R < 3; R++) for (int32 I = 0; I < 4; I++) bWhere = bWhere && Plots[R][I].Lot.Centre.Equals(Laid[R][I].Lot.Centre, 1.0);
	if (!TestTrue(TEXT("built: the plots laid out where they were"), bWhere)) return false;
	const TArray<TPair<int32, CSCity::FLotPiece>> Before = Network->LotPiecesForTest();
	TestEqual(TEXT("Before: A2 not built whole (the path over it)"), CSCityLotCellsTests_PiecesOf(Before, Plots[0][1].Row).Num(), 0);
	TestEqual(TEXT("Before: B3 not built whole (the terrace's side through it)"), CSCityLotCellsTests_PiecesOf(Before, Plots[1][2].Row).Num(), 0);
	for (int32 I = 0; I < 4; I++) TestTrue(FString::Printf(TEXT("Before: C%d built"), I + 1), CSCityLotCellsTests_PiecesOf(Before, Plots[2][I].Row).Num() > 0);

	// The shapes.
	auto InL = [](int32 C, int32 R) { return (C < 16 && R < 34) || (R >= 18 && R < 34 && C < 40); };
	auto InSliver = [](int32 C, int32 R) { return C >= 16 && C < 21 && R < 6; };
	auto InNine = [](int32 C, int32 R) { return C >= 5 && C < 7 && R >= 25 && R < 27; };
	auto InRing = [](int32 C, int32 R) { return !(C >= 16 && C < 32 && R >= 14 && R < 26); };
	auto InWideL = [](int32 C, int32 R) { return C < 16 || R >= 24; };
	auto InCross = [](int32 C, int32 R) { return (C >= 21 && C < 27) || (R >= 17 && R < 23); };
	struct FShaped
	{
		const TCHAR* Name;
		int32 Plot;
		CSCity::FLotCells Shape;
		uint32 Ref = 0;
	};
	TArray<FShaped> Shaped;
	Shaped.Add({ TEXT("A1"), 0, CSCityLotCellsTests_Shape(Plots[0][0].Lot, [&](int32 C, int32 R) { return uint8(InL(C, R) ? (InNine(C, R) ? 9 : 4) : (InSliver(C, R) ? 15 : 0)); }) });
	Shaped.Add({ TEXT("A2"), 1, CSCityLotCellsTests_Shape(Plots[0][1].Lot, [&](int32 C, int32 R) { return uint8(InRing(C, R) ? 6 : 0); }) });
	Shaped.Add({ TEXT("A3"), 2, CSCityLotCellsTests_Shape(Plots[0][2].Lot, [&](int32 C, int32 R) { return uint8(InWideL(C, R) ? 4 : 0); }) });
	Shaped.Add({ TEXT("A4"), 3, CSCityLotCellsTests_Shape(Plots[0][3].Lot, [](int32 C, int32 R) { return uint8(C < 24 ? 3 : 7); }) });
	Shaped.Add({ TEXT("B1"), 4, CSCityLotCellsTests_Shape(Plots[1][0].Lot, [&](int32 C, int32 R) { return uint8(InCross(C, R) ? 5 : 0); }) });
	Shaped.Add({ TEXT("B2"), 5, CSCityLotCellsTests_Shape(Plots[1][1].Lot, [](int32 C, int32 R) { return uint8(4); }) });
	Shaped.Add({ TEXT("B3"), 6, CSCityLotCellsTests_Shape(Plots[1][2].Lot, [&](int32 C, int32 R) { return uint8(InWideL(C, R) ? 5 : 0); }) });
	auto PlotOf = [&Plots](int32 Index) -> const FCSCityLotCellsTests_Plot& { return Plots[Index / 4][Index % 4]; };
	const CSCity::FLotsGpu* Gpu = Network->CurrentLotsGpu();
	if (!TestNotNull(TEXT("plots on the GPU"), Gpu)) return false;
	const FVector2D Origin = Gpu->GetFrame().Origin;
	TArray<uint32> Words;
	TArray<int32> Rows;
	TArray<uint32> Refs;
	for (FShaped& One : Shaped)
	{
		One.Ref = CSCity::AddLotCells(Words, One.Shape, Origin, 3u);
		if (!TestNotEqual(FString::Printf(TEXT("%s: its shape is valid"), One.Name), One.Ref, 0u)) return false;
		Rows.Add(PlotOf(One.Plot).Row);
		Refs.Add(One.Ref);
	}
	const TArray<uint32> Given = Words;
	Network->AttachLotCellsForTest(MoveTemp(Words), Rows, Refs);
	{
		TArray<int32> BaseRows;
		const TArray<CSCity::FLot> Base = Gpu->ReadBaseForTest(Gpu->NumInteriorRows(), &BaseRows);
		TMap<int32, uint32> CellsOf;
		for (int32 I = 0; I < Base.Num() && I < BaseRows.Num(); I++) CellsOf.Add(BaseRows[I], Base[I].Cells);
		for (const FShaped& One : Shaped) TestEqual(FString::Printf(TEXT("%s: its base row names its shape"), One.Name), CellsOf.FindRef(PlotOf(One.Plot).Row), One.Ref);
		for (int32 I = 0; I < 4; I++) TestEqual(FString::Printf(TEXT("C%d: its base row names no shape"), I + 1), CellsOf.FindRef(Plots[2][I].Row), 0u);
	}
	Network->RederiveAllLotsForTest();
	CSMeshWrite::LandMeshWrites();
	const TArray<TPair<int32, CSCity::FLotPiece>> After = Network->LotPiecesForTest();
	const TArray<uint32> Pool = Network->LotCellsForTest();
	if (!TestEqual(TEXT("the pool reads back whole"), Pool.Num(), Given.Num())) return false;
	for (const FShaped& One : Shaped)
	{
		const uint32 Entry = CSCity::LotCellsEntryWords(One.Shape.Columns, One.Shape.Rows);
		bool bKept = true;
		for (uint32 W = 0; W < Entry && bKept; W++) bKept = Pool[One.Ref + W] == Given[One.Ref + W];
		TestTrue(FString::Printf(TEXT("%s: its entry as given"), One.Name), bKept);
	}
	const double Storey = UCSCityFacadeKit::StoreyCm(UCSCityFacadeKit::Resolve(Network->BuildingKit.Get()));
	auto PiecesOf = [&](int32 Index) { return CSCityLotCellsTests_PiecesOf(After, PlotOf(Shaped[Index].Plot).Row); };
	auto Cells = [&](int32 Index, TFunctionRef<bool(int32, int32)> Keep)
	{
		const CSCity::FLotCells& Shape = Shaped[Index].Shape;
		TArray<uint8> Out = Shape.Storeys;
		for (int32 I = 0; I < Out.Num(); I++) if (!Keep(I % Shape.Columns, I / Shape.Columns)) Out[I] = 0;
		return Out;
	};

	// A1: the L's box, the sliver gone, 9 storeys.
	{
		const TArray<CSCity::FLotPiece> Pieces = PiecesOf(0);
		if (TestEqual(TEXT("A1: one piece"), Pieces.Num(), 1))
		{
			FCSCityLotCellsTests_Expect Expected;
			Expected.Storeys = Cells(0, InL);
			Expected.Centre = Shaped[0].Shape.Corner + FVector2D(2000.0, 1700.0);
			Expected.Width = 4000.0;
			Expected.Depth = 3400.0;
			Expected.Height = 9.0 * Storey;
			CSCityLotCellsTests_Check(*this, TEXT("A1"), Pieces[0], Shaped[0].Shape, Shaped[0].Ref, Pool, Origin, Expected);
			TestTrue(TEXT("A1: the base plot (nothing round it)"), (Pieces[0].Flags & 1u) != 0u);
		}
	}
	// A2: the ring, its hole kept, built round the path.
	{
		const TArray<CSCity::FLotPiece> Pieces = PiecesOf(1);
		if (TestEqual(TEXT("A2: one piece (the path in its hole off its cells)"), Pieces.Num(), 1))
		{
			FCSCityLotCellsTests_Expect Expected;
			Expected.Storeys = Cells(1, InRing);
			Expected.Centre = PlotOf(1).Lot.Centre;
			Expected.Width = 4800.0;
			Expected.Depth = 4000.0;
			Expected.Height = 6.0 * Storey;
			CSCityLotCellsTests_Check(*this, TEXT("A2"), Pieces[0], Shaped[1].Shape, Shaped[1].Ref, Pool, Origin, Expected);
		}
	}
	TestEqual(TEXT("A3: not built (the path across its arm)"), PiecesOf(2).Num(), 0);
	// A4: cut in two by the road, each piece with cells of its own.
	{
		const TArray<CSCity::FLotPiece> Pieces = PiecesOf(3);
		const CSCity::FLotCells& Shape = Shaped[3].Shape;
		const uint32 Entry = CSCity::LotCellsEntryWords(Shape.Columns, Shape.Rows);
		if (TestEqual(TEXT("A4: two pieces"), Pieces.Num(), 2))
		{
			TArray<uint8> Taken;
			Taken.SetNumZeroed(Shape.Storeys.Num());
			TSet<uint32> Slots;
			TArray<double> Heights;
			for (int32 P = 0; P < Pieces.Num(); P++)
			{
				const CSCity::FLot& Lot = Pieces[P].Lot;
				const FString Name = FString::Printf(TEXT("A4 piece %d"), P);
				TestTrue(FString::Printf(TEXT("%s: not pushed"), *Name), (Pieces[P].Flags & 0x3C00u) == 0u);
				const bool bSlot = Lot.Cells > Shaped[3].Ref && (Lot.Cells - Shaped[3].Ref) % Entry == 0u && (Lot.Cells - Shaped[3].Ref) / Entry <= 3u;
				TestTrue(FString::Printf(TEXT("%s: names a slot after its plot's entry"), *Name), bSlot);
				TestFalse(FString::Printf(TEXT("%s: a slot of its own"), *Name), Slots.Contains(Lot.Cells));
				Slots.Add(Lot.Cells);
				CSCity::FLotCells Cut;
				if (!bSlot || !TestTrue(FString::Printf(TEXT("%s: its slot reads back"), *Name), CSCity::ReadLotCells(Pool, Lot.Cells, Origin, Cut))) continue;
				const FVector2D Along(Lot.Front.Y, -Lot.Front.X);
				int32 Kept = 0;
				int32 Outside = 0;
				int32 NotShape = 0;
				int32 Shared = 0;
				uint8 Most = 0;
				for (int32 I = 0; I < Cut.Storeys.Num() && I < Shape.Storeys.Num(); I++)
				{
					if (Cut.Storeys[I] == 0) continue;
					Kept++;
					Most = FMath::Max(Most, Cut.Storeys[I]);
					if (Cut.Storeys[I] != Shape.Storeys[I]) NotShape++;
					if (Taken[I]++ > 0) Shared++;
					const FVector2D Middle = Shape.Point(double(I % Shape.Columns) + 0.5, double(I / Shape.Columns) + 0.5) - Lot.Centre;
					if (FMath::Abs(Middle.Dot(Along)) > Lot.Width * 0.5 + 1.0 || FMath::Abs(Middle.Dot(Lot.Front)) > Lot.Depth * 0.5 + 1.0) Outside++;
				}
				TestTrue(FString::Printf(TEXT("%s: has cells (%d)"), *Name, Kept), Kept > 0);
				TestEqual(FString::Printf(TEXT("%s: cells outside its rectangle"), *Name), Outside, 0);
				TestEqual(FString::Printf(TEXT("%s: cells not the shape's"), *Name), NotShape, 0);
				TestEqual(FString::Printf(TEXT("%s: cells the other piece's too"), *Name), Shared, 0);
				TestTrue(FString::Printf(TEXT("%s: its height its cells' most (%.1f; %d storeys)"), *Name, Lot.Height, Most), FMath::IsNearlyEqual(Lot.Height, double(Most) * Storey, 0.5));
				Heights.Add(Lot.Height);
			}
			Heights.Sort();
			TestTrue(TEXT("A4: its pieces 3 and 7 storeys high"), Heights.Num() == 2 && FMath::IsNearlyEqual(Heights[0], 3.0 * Storey, 0.5) && FMath::IsNearlyEqual(Heights[1], 7.0 * Storey, 0.5));
		}
	}
	TestEqual(TEXT("B1: not built (its arms narrower than the least plot)"), PiecesOf(4).Num(), 0);
	// B2: wholly on the terrace.
	{
		const TArray<CSCity::FLotPiece> Pieces = PiecesOf(5);
		if (TestEqual(TEXT("B2: one piece"), Pieces.Num(), 1))
		{
			TestTrue(TEXT("B2: on the terrace"), (Pieces[0].Flags & 2u) != 0u);
			TestTrue(TEXT("B2: its rectangle the plot's"), Pieces[0].Lot.Centre.Equals(PlotOf(5).Lot.Centre, 0.5) && FMath::IsNearlyEqual(Pieces[0].Lot.Width, 4800.0, 0.5)
				&& FMath::IsNearlyEqual(Pieces[0].Lot.Depth, 4000.0, 0.5));
		}
	}
	// B3: the L, the terrace in its notch off its cells.
	{
		const TArray<CSCity::FLotPiece> Pieces = PiecesOf(6);
		if (TestEqual(TEXT("B3: one piece (the terrace in its notch off its cells)"), Pieces.Num(), 1))
		{
			TestTrue(TEXT("B3: on the ground"), (Pieces[0].Flags & 2u) == 0u);
			FCSCityLotCellsTests_Expect Expected;
			Expected.Storeys = Cells(6, InWideL);
			Expected.Centre = PlotOf(6).Lot.Centre;
			Expected.Width = 4800.0;
			Expected.Depth = 4000.0;
			Expected.Height = 5.0 * Storey;
			CSCityLotCellsTests_Check(*this, TEXT("B3"), Pieces[0], Shaped[6].Shape, Shaped[6].Ref, Pool, Origin, Expected);
		}
	}
	// C1-C4: no shape, as Before.
	for (int32 I = 0; I < 4; I++)
	{
		const TArray<CSCity::FLotPiece> Was = CSCityLotCellsTests_PiecesOf(Before, Plots[2][I].Row);
		const TArray<CSCity::FLotPiece> Now = CSCityLotCellsTests_PiecesOf(After, Plots[2][I].Row);
		bool bSame = Was.Num() == Now.Num();
		for (int32 P = 0; bSame && P < Was.Num(); P++) bSame = CSCityLotCellsTests_Line(Was[P]) == CSCityLotCellsTests_Line(Now[P]);
		TestTrue(FString::Printf(TEXT("C%d: as Before, bit for bit"), I + 1), bSame);
		for (const CSCity::FLotPiece& Piece : Now) TestEqual(FString::Printf(TEXT("C%d: names no cells"), I + 1), Piece.Lot.Cells, 0u);
	}
	AddInfo(FString::Printf(TEXT("pool %d words, storey %.0f cm, %d pieces Before, %d After"), Pool.Num(), Storey, Before.Num(), After.Num()));
	return true;
}

#endif
