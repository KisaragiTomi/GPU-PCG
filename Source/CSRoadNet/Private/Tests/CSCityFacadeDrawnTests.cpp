#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityLotCells.h"
#include "CSCityTestUtils.h"

// CityBitmapLayout_Plan.md step 2: a drawn building's massing (CSCityFacade.usf's FacadeDrawnPrepare) and its ground floor. Boxes of the box kit
// (CSCityTestUtils::BoxKit: 3 m bays, 4 m storeys, 40 cm corners that take no bays) 30 by 24 m (10 by 8 bays; one 60 m wide, 20 bays), 60 m
// apart, their fronts +Y (one +X), each drawn in a pool of their own (FacadeCellsForTest, its origin away from the world's) on 1 m cells over
// its box (columns along its X, rows from its back), a bay's 3 by 3 cells each holding the storeys drawn on the bay (4 m each):
//   full       4 storeys everywhere: one tier on every bay, the same modules as the box not drawn;
//   L          4 storeys but on its front right (6 bays across, 5 deep): as drawn, one tier; its door in what is left of its front row, in the
//              bay there nearest the middle (3); an inner corner, five outer ones to the box's four;
//   L turned   the L, its front +X: the same massing;
//   U          4 storeys but on a notch of 4 by 4 bays in the middle of its back: as drawn, its door in the middle (5); two inner corners,
//              six outer ones;
//   courtyard  4 storeys but on a court of 4 by 4 bays (2 bays from the back and the front, 3 from the sides): as drawn; the court's corners
//              inner ones (four), the box's outer ones;
//   stepped    3 storeys on its left 5 columns, 6 on its right 5: two tiers, the upper on the right;
//   notched    4 storeys but on one bay in the middle of its back: the notch filled (its walls a bay long), a box;
//   levels     60 m wide, 2 columns each of 1 to 10 storeys: the two nearest heights made one until 7 are left (1 into 2, then 3 into 2, then
//              4 into 5: the one fewer bays have, the lower of a tie), a tier each;
//   higher     8 storeys drawn on a box 4 storeys high: as high as the box;
// and not drawn: a box beside them, as alone; one naming an entry past the pool, and the L written without the pool, put together as ever.
// Every drawn one's tiers each on bays of the one below, no wall under two bays. Their ground floors (the prepare pass alone, into a pool of
// ground floors from row 8 on, room for two drawn ones' masks): the rectangle round the lowest tier's bays, the masks after the ground floors
// (a bit a bay: its lowest tier's, then every tier's); a drawn one past the room for masks has its rectangle alone.

namespace
{
// Building Index: Bays bays of the box kit's across, 8 deep, Storeys of 4 m high, Front its front (unit, +Y or +X), 60 m from the one before.
CSCity::FFacadeBuilding FacadeDrawnTests_Building(int32 Index, int32 Bays, int32 Storeys, const FVector2D& Front)
{
	CSCity::FFacadeBuilding Building;
	Building.Block.Base = FVector(6000.0 * Index, 0.0, 0.0);
	Building.Block.Front = Front;
	Building.Block.Width = 300.0 * Bays;
	Building.Block.Depth = 2400.0;
	Building.Block.Height = 400.0 * Storeys;
	Building.Seed = 0x9E3779B1u * uint32(Index + 1);
	Building.Shape = ECSCityMassShape::Box;
	Building.Stack = ECSCityMassStack::None;
	return Building;
}

// Its shape: 1 m cells over its box, columns along its X (its front turned clockwise) from its left, rows along its front from its back, each
// the storeys Draw gives the bay it lies in (its 3 m bays: 3 cells each way).
CSCity::FLotCells FacadeDrawnTests_Shape(const CSCity::FFacadeBuilding& Building, TFunctionRef<int32(int32, int32)> Draw)
{
	const FVector2D Front = Building.Block.Front.GetSafeNormal();
	const FVector2D AxisX(Front.Y, -Front.X);
	CSCity::FLotCells Shape;
	Shape.Columns = FMath::RoundToInt32(Building.Block.Width / 100.0);
	Shape.Rows = FMath::RoundToInt32(Building.Block.Depth / 100.0);
	Shape.Cell = 100.0;
	Shape.Axis = AxisX;
	Shape.Corner = FVector2D(Building.Block.Base) - AxisX * (0.5 * Building.Block.Width) - Front * (0.5 * Building.Block.Depth);
	Shape.Storeys.SetNumZeroed(Shape.Columns * Shape.Rows);
	for (int32 Row = 0; Row < Shape.Rows; Row++) for (int32 Column = 0; Column < Shape.Columns; Column++) Shape.Storeys[Row * Shape.Columns + Column] = uint8(Draw(Column / 3, Row / 3));
	return Shape;
}

// A massing in a line: its grid, storeys, shape and each tier's storeys and bays (a row a group, the front first).
FString FacadeDrawnTests_Describe(const CSCity::FFacadeMassing& Massing)
{
	FString Out = FString::Printf(TEXT("%d x %d, %d storeys, shape %d, %d tiers"), Massing.GridX, Massing.GridY, Massing.Storeys, int32(Massing.Shape), Massing.Tiers.Num());
	for (int32 Tier = 0; Tier < Massing.Tiers.Num(); Tier++)
	{
		Out += FString::Printf(TEXT("; [%d, %d)"), Massing.Tiers[Tier].First, Massing.Tiers[Tier].End);
		for (int32 J = Massing.GridY - 1; J >= 0; J--)
		{
			Out += TEXT(" ");
			for (int32 I = 0; I < Massing.GridX; I++) Out += Massing.At(Tier, I, J) ? TEXT("#") : TEXT(".");
		}
	}
	return Out;
}

// Whether tier Tier runs from storey First to End and stands on just the bays Want has.
bool FacadeDrawnTests_Tier(const CSCity::FFacadeMassing& Massing, int32 Tier, int32 First, int32 End, TFunctionRef<bool(int32, int32)> Want)
{
	if (!Massing.Tiers.IsValidIndex(Tier) || Massing.Tiers[Tier].First != First || Massing.Tiers[Tier].End != End) return false;
	for (int32 J = 0; J < Massing.GridY; J++) for (int32 I = 0; I < Massing.GridX; I++) if (Massing.At(Tier, I, J) != Want(I, J)) return false;
	return true;
}

// Whether each tier stands on bays of the one below, its storeys from the top of the one below.
bool FacadeDrawnTests_Nested(const CSCity::FFacadeMassing& Massing)
{
	for (int32 Tier = 1; Tier < Massing.Tiers.Num(); Tier++)
	{
		if (Massing.Tiers[Tier].First != Massing.Tiers[Tier - 1].End || Massing.Tiers[Tier].End <= Massing.Tiers[Tier].First) return false;
		for (int32 J = 0; J < Massing.GridY; J++) for (int32 I = 0; I < Massing.GridX; I++) if (Massing.At(Tier, I, J) && !Massing.At(Tier - 1, I, J)) return false;
	}
	return true;
}

// The walls under two bays (CSCityFacadeShared.ush's FACADE_MIN_WALL; the box kit's corners take none): on each side of each tier, a run of
// its bays along a row or a column with none of the tier past them that way.
int32 FacadeDrawnTests_Short(const CSCity::FFacadeMassing& Massing)
{
	int32 Short = 0;
	const FIntPoint Sides[4] = { FIntPoint(0, 1), FIntPoint(1, 0), FIntPoint(0, -1), FIntPoint(-1, 0) };
	for (int32 Tier = 0; Tier < Massing.Tiers.Num(); Tier++)
	{
		for (const FIntPoint& Side : Sides)
		{
			const bool bAlongX = Side.Y != 0;
			const int32 Lines = bAlongX ? Massing.GridY : Massing.GridX;
			const int32 Steps = bAlongX ? Massing.GridX : Massing.GridY;
			for (int32 Line = 0; Line < Lines; Line++)
			{
				int32 Run = 0;
				for (int32 Step = 0; Step <= Steps; Step++)
				{
					const int32 I = bAlongX ? Step : Line;
					const int32 J = bAlongX ? Line : Step;
					if (Step < Steps && Massing.At(Tier, I, J) && !Massing.At(Tier, I + Side.X, J + Side.Y))
					{
						Run++;
						continue;
					}
					if (Run == 1) Short++;
					Run = 0;
				}
			}
		}
	}
	return Short;
}

// Whether two massings are the same: grid, storeys, shape, stacking, overhang, style, corners and every tier.
bool FacadeDrawnTests_Same(const CSCity::FFacadeMassing& A, const CSCity::FFacadeMassing& B)
{
	if (A.GridX != B.GridX || A.GridY != B.GridY || A.Storeys != B.Storeys || A.Shape != B.Shape || A.Stack != B.Stack || A.OverhangFaces != B.OverhangFaces
		|| A.OverhangDepth != B.OverhangDepth || A.Style != B.Style || A.CornerFallback != B.CornerFallback || A.bDropped != B.bDropped || A.Tiers.Num() != B.Tiers.Num()) return false;
	for (int32 Tier = 0; Tier < A.Tiers.Num(); Tier++)
	{
		if (A.Tiers[Tier].First != B.Tiers[Tier].First || A.Tiers[Tier].End != B.Tiers[Tier].End || A.Tiers[Tier].Cells != B.Tiers[Tier].Cells) return false;
	}
	return true;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeDrawnTest, "PCGPlugins.CSRoadNet.City.FacadeDrawn",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeDrawnTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	const FFacadeKitShape Kit = CSCityTestUtils::BoxKit();
	const FVector2D Up(0.0, 1.0);
	auto Every = [](int32, int32) { return true; };
	auto LBays = [](int32 I, int32 J) { return I < 4 || J < 3; };
	auto UBays = [](int32 I, int32 J) { return I < 3 || I >= 7 || J >= 4; };
	auto CourtBays = [](int32 I, int32 J) { return I < 3 || I >= 7 || J < 2 || J >= 6; };
	struct FCase
	{
		const TCHAR* Name;
		int32 Bays;
		int32 Storeys;
		FVector2D Front;
		TFunction<int32(int32, int32)> Draw;
	};
	const TArray<FCase> Cases = {
		{ TEXT("full"), 10, 4, Up, [](int32, int32) { return 4; } },
		{ TEXT("L"), 10, 4, Up, [LBays](int32 I, int32 J) { return LBays(I, J) ? 4 : 0; } },
		{ TEXT("L turned"), 10, 4, FVector2D(1.0, 0.0), [LBays](int32 I, int32 J) { return LBays(I, J) ? 4 : 0; } },
		{ TEXT("U"), 10, 4, Up, [UBays](int32 I, int32 J) { return UBays(I, J) ? 4 : 0; } },
		{ TEXT("courtyard"), 10, 4, Up, [CourtBays](int32 I, int32 J) { return CourtBays(I, J) ? 4 : 0; } },
		{ TEXT("stepped"), 10, 6, Up, [](int32 I, int32) { return I < 5 ? 3 : 6; } },
		{ TEXT("notched"), 10, 4, Up, [](int32 I, int32 J) { return I == 5 && J == 0 ? 0 : 4; } },
		{ TEXT("levels"), 20, 10, Up, [](int32 I, int32) { return 1 + I / 2; } },
		{ TEXT("higher"), 10, 4, Up, [](int32, int32) { return 8; } },
	};
	constexpr int32 Full = 0, LShape = 1, LTurned = 2, UShape = 3, Court = 4, Stepped = 5, Notched = 6, Levels = 7, Higher = 8;

	// The shapes in a pool of their own, its origin away from the world's (the passes' points relative to it).
	const FVector2D Origin(51200.0, -25600.0);
	TArray<uint32> Words;
	TArray<FFacadeBuilding> Buildings;
	for (int32 K = 0; K < Cases.Num(); K++)
	{
		FFacadeBuilding Building = FacadeDrawnTests_Building(K, Cases[K].Bays, Cases[K].Storeys, Cases[K].Front);
		Building.Cells = AddLotCells(Words, FacadeDrawnTests_Shape(Building, Cases[K].Draw), Origin, 0u);
		TestTrue(FString::Printf(TEXT("%s: its shape in the pool"), Cases[K].Name), Building.Cells != 0u);
		Buildings.Add(Building);
	}
	// Not drawn: a box beside them, and one naming an entry past the pool.
	const int32 Plain = Buildings.Add(FacadeDrawnTests_Building(Cases.Num(), 10, 4, Up));
	const int32 Stale = Buildings.Add(FacadeDrawnTests_Building(Cases.Num() + 1, 10, 4, Up));
	Buildings[Stale].Cells = uint32(Words.Num()) + 64u;
	const FFacadeCellsIn Cells = FacadeCellsForTest(MoveTemp(Words), Origin, 400.0);
	const TArray<FFacadeMassing> Massing = MassFacades(Kit, Buildings, nullptr, 0, 0, Cells);
	if (!TestEqual(TEXT("a massing a building"), Massing.Num(), Buildings.Num())) return false;

	for (int32 K = 0; K < Cases.Num(); K++)
	{
		const FFacadeMassing& Got = Massing[K];
		const FString Seen = FacadeDrawnTests_Describe(Got);
		TestEqual(FString::Printf(TEXT("%s: drawn (%s)"), Cases[K].Name, *Seen), int32(Got.Shape), int32(ECSCityMassShape::Drawn));
		TestTrue(FString::Printf(TEXT("%s: each tier on bays of the one below (%s)"), Cases[K].Name, *Seen), FacadeDrawnTests_Nested(Got));
		TestEqual(FString::Printf(TEXT("%s: walls under two bays (%s)"), Cases[K].Name, *Seen), FacadeDrawnTests_Short(Got), 0);
	}
	auto Check = [this, &Massing, &Cases](int32 K, const TCHAR* What, bool bOk)
	{
		TestTrue(FString::Printf(TEXT("%s: %s (%s)"), Cases[K].Name, What, *FacadeDrawnTests_Describe(Massing[K])), bOk);
	};
	auto OneTier = [&Massing](int32 K, int32 Storeys, TFunctionRef<bool(int32, int32)> Want)
	{
		return Massing[K].Tiers.Num() == 1 && Massing[K].Storeys == Storeys && FacadeDrawnTests_Tier(Massing[K], 0, 0, Storeys, Want);
	};
	Check(Full, TEXT("one tier on every bay"), OneTier(Full, 4, Every));
	Check(LShape, TEXT("as drawn"), OneTier(LShape, 4, LBays));
	Check(LTurned, TEXT("as the L"), OneTier(LTurned, 4, LBays));
	Check(UShape, TEXT("as drawn"), OneTier(UShape, 4, UBays));
	Check(Court, TEXT("as drawn"), OneTier(Court, 4, CourtBays));
	Check(Stepped, TEXT("two tiers, the upper on the right"), Massing[Stepped].Tiers.Num() == 2 && Massing[Stepped].Storeys == 6
		&& FacadeDrawnTests_Tier(Massing[Stepped], 0, 0, 3, Every) && FacadeDrawnTests_Tier(Massing[Stepped], 1, 3, 6, [](int32 I, int32) { return I >= 5; }));
	Check(Notched, TEXT("the notch filled, a box"), OneTier(Notched, 4, Every));
	const int32 Tops[7] = { 2, 5, 6, 7, 8, 9, 10 };
	const int32 From[7] = { 0, 6, 10, 12, 14, 16, 18 };
	bool bLevels = Massing[Levels].Tiers.Num() == 7 && Massing[Levels].Storeys == 10;
	for (int32 Tier = 0; Tier < 7 && bLevels; Tier++)
	{
		const int32 Left = From[Tier];
		bLevels = FacadeDrawnTests_Tier(Massing[Levels], Tier, Tier > 0 ? Tops[Tier - 1] : 0, Tops[Tier], [Left](int32 I, int32) { return I >= Left; });
	}
	Check(Levels, TEXT("seven tiers: 1 made 2, then 3 made 2, then 4 made 5"), bLevels);
	Check(Higher, TEXT("as high as its box"), OneTier(Higher, 4, Every));

	// Not drawn.
	TestTrue(TEXT("a box beside them: as alone"), FacadeDrawnTests_Same(Massing[Plain], MassFacade(Kit, Buildings[Plain])));
	FFacadeBuilding StaleAlone = Buildings[Stale];
	StaleAlone.Cells = 0u;
	TestTrue(FString::Printf(TEXT("an entry past the pool: put together as ever (%s)"), *FacadeDrawnTests_Describe(Massing[Stale])),
		FacadeDrawnTests_Same(Massing[Stale], MassFacade(Kit, StaleAlone)) && Massing[Stale].Shape == ECSCityMassShape::Box);
	const FFacadeMassing NoPool = MassFacade(Kit, Buildings[LShape]);
	TestTrue(FString::Printf(TEXT("the L without the pool: a box as ever (%s)"), *FacadeDrawnTests_Describe(NoPool)),
		NoPool.Shape == ECSCityMassShape::Box && NoPool.Tiers.Num() == 1 && FacadeDrawnTests_Tier(NoPool, 0, 0, 4, Every));

	// Their modules: the full one as the box not drawn; the doors; the corners.
	auto Layout = [&Kit, &Buildings, &Cells](int32 K) { return LayoutFacade(Kit, Buildings[K], nullptr, 0, 0, {}, Cells); };
	const FFacadeLayout FullLayout = Layout(Full);
	FFacadeBuilding FullAlone = Buildings[Full];
	FullAlone.Cells = 0u;
	const FFacadeLayout BoxLayout = LayoutFacade(Kit, FullAlone);
	bool bSameModules = BoxLayout.Modules() > 0u;
	FString Counts;
	for (int32 Slot = 0; Slot < FacadeSlots; Slot++)
	{
		bSameModules &= FullLayout.Counts[Slot] == BoxLayout.Counts[Slot];
		Counts += FString::Printf(TEXT(" %u/%u"), FullLayout.Counts[Slot], BoxLayout.Counts[Slot]);
	}
	TestTrue(FString::Printf(TEXT("full: the modules of the box not drawn (each slot's, drawn/not:%s)"), *Counts), bSameModules);
	const FFacadeLayout LLayout = Layout(LShape);
	const FFacadeLayout ULayout = Layout(UShape);
	const FFacadeLayout CourtLayout = Layout(Court);
	TestEqual(TEXT("L: a door"), LLayout.Doors, 1u);
	TestEqual(TEXT("L: its door in what is left of its front row, nearest the middle"), LLayout.DoorCell, 3);
	TestEqual(TEXT("U: a door"), ULayout.Doors, 1u);
	TestEqual(TEXT("U: its door in the middle"), ULayout.DoorCell, 5);
	TestEqual(TEXT("the box: no inner corner"), BoxLayout.InnerCorners, 0u);
	TestTrue(FString::Printf(TEXT("L: an inner corner (%u)"), LLayout.InnerCorners), LLayout.InnerCorners > 0u);
	TestEqual(TEXT("U: two inner corners to the L's one"), ULayout.InnerCorners, 2u * LLayout.InnerCorners);
	TestEqual(TEXT("courtyard: the court's four inner corners to the L's one"), CourtLayout.InnerCorners, 4u * LLayout.InnerCorners);
	TestEqual(TEXT("L: five outer corners to the box's four"), 4u * LLayout.Corners, 5u * BoxLayout.Corners);
	TestEqual(TEXT("U: six outer corners to the box's four"), 4u * ULayout.Corners, 6u * BoxLayout.Corners);
	TestEqual(TEXT("courtyard: the box's outer corners"), CourtLayout.Corners, BoxLayout.Corners);

	// Their ground floors: the L, the box beside them, the courtyard and the stepped one, from row 8 of a pool, room for two drawn ones' masks.
	const TArray<FFacadeBuilding> Floors = { Buildings[LShape], Buildings[Plain], Buildings[Court], Buildings[Stepped] };
	const TSharedPtr<FFacadeShapePool, ESPMode::ThreadSafe> Pool = MakeShared<FFacadeShapePool, ESPMode::ThreadSafe>();
	FFacadeShapesOut Shapes;
	Shapes.Pool = Pool;
	Shapes.First = 8u;
	Shapes.Count = uint32(Floors.Num());
	Shapes.Drawn = 2u;
	FacadeShapesForTest(Kit, Floors, Shapes, Cells);
	const TArray<FUintVector4> Rows = Pool->ReadForTest();
	if (!TestTrue(FString::Printf(TEXT("ground floors: read back (%d rows)"), Rows.Num()), Rows.Num() >= int32(Shapes.First + Shapes.Rows()))) return false;
	// As CSCityLotShape.ush has them: the rectangle round every bay, the grid with LOT_SHAPE_SET, a drawn one's .z LOT_SHAPE_DRAWN_Z.
	const uint32 Rect = 0u | (10u << 8) | (0u << 16) | (8u << 24);
	const uint32 Grid = 10u | (8u << 8) | (1u << 16);
	auto Row = [&Rows](int32 At) { return FString::Printf(TEXT("%08x %u %08x %08x"), Rows[At].X, Rows[At].Y, Rows[At].Z, Rows[At].W); };
	TestTrue(FString::Printf(TEXT("ground floors: the L's drawn, its masks after the ground floors (%s)"), *Row(8)), Rows[8] == FUintVector4(Rect, 12u, 0xFFFFFFFFu, Grid));
	TestTrue(FString::Printf(TEXT("ground floors: the box's as ever (%s)"), *Row(9)), Rows[9] == FUintVector4(Rect, 0u, 0u, Grid));
	TestTrue(FString::Printf(TEXT("ground floors: the courtyard's drawn, its masks after the L's (%s)"), *Row(10)), Rows[10] == FUintVector4(Rect, 76u, 0xFFFFFFFFu, Grid));
	TestTrue(FString::Printf(TEXT("ground floors: the stepped one's past the room for masks, its rectangle alone (%s)"), *Row(11)), Rows[11] == FUintVector4(Rect, 0u, 0u, Grid));
	// Bay (I, J)'s bit of mask Plane (CSCityLotShape.ush's LotShapeMaskBit).
	auto MaskBit = [&Rows](uint32 Place, uint32 Plane, int32 I, int32 J)
	{
		const uint32 Bit = uint32(J) * 64u + uint32(I);
		const FUintVector4& At = Rows[int32(Place + Plane * 32u + (Bit >> 7))];
		const uint32 Lanes[4] = { At.X, At.Y, At.Z, At.W };
		return ((Lanes[(Bit >> 5) & 3u] >> (Bit & 31u)) & 1u) != 0u;
	};
	auto Masks = [&MaskBit](uint32 Place, TFunctionRef<bool(int32, int32)> Want)
	{
		for (uint32 Plane = 0; Plane < 2u; Plane++) for (int32 J = 0; J < 64; J++) for (int32 I = 0; I < 64; I++) if (MaskBit(Place, Plane, I, J) != (I < 10 && J < 8 && Want(I, J))) return false;
		return true;
	};
	TestTrue(TEXT("ground floors: the L's masks, its bays"), Masks(12u, LBays));
	TestTrue(TEXT("ground floors: the courtyard's masks, the ring round its court"), Masks(76u, CourtBays));
	return true;
}

#endif
