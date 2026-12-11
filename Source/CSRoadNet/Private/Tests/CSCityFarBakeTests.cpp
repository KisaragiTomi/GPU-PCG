#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFarBake.h"
#include "CSCityFarCull.h"
#include "CSGpuInstancedMeshComponent.h"
#include "Math/RandomStream.h"
#include "MeshDescription.h"

// CityEditGpu wave 12 N (CSCityFarBake.h): a page's far mesh is described the same whatever order the GPU wrote its rows in (its id is then the
// description's hash, and the same page baked again comes from the DDC), and is built with its fallback capped; N5: a page too dense is
// described a cell at a time (FFarBakeCell), each row in the cell its origin falls in. None needs the GPU: the descriptions are made of rows
// written here, and compared by the id their bulk data takes from its hash, as a commit with bUseHashAsGuid does.
namespace
{
constexpr int32 CSFarBakeTest_RowFloat4s = CS_GPU_INSTANCED_ROW_FLOAT4S;
static_assert(CSFarBakeTest_RowFloat4s >= 5, "a row has three rows of rotation and scale, the origin and the culling sphere");

// A packed snorm8888, x in the low byte (the components' tangent basis).
uint32 CSFarBakeTest_Pack(const FVector4f& Value)
{
	auto Byte = [](float Component) { return uint32(uint8(int8(FMath::RoundToInt(FMath::Clamp(Component, -1.0f, 1.0f) * 127.0f)))); };
	return Byte(Value.X) | (Byte(Value.Y) << 8) | (Byte(Value.Z) << 16) | (Byte(Value.W) << 24);
}

// A metre box as a module: 8 corners, 12 triangles, the two of its top on slot 1 and the rest on slot 0.
CSCity::FFarBakeFamily CSFarBakeTest_Box(const FString& Key)
{
	CSCity::FFarBakeFamily Family;
	Family.Key = Key;
	for (int32 Corner = 0; Corner < 8; Corner++)
	{
		const FVector3f Unit(float(Corner & 1), float((Corner >> 1) & 1), float((Corner >> 2) & 1));
		Family.Positions.Add(Unit * 100.0f);
		Family.TangentBasis.Add(CSFarBakeTest_Pack(FVector4f(1.0f, 0.0f, 0.0f, 0.0f)));
		Family.TangentBasis.Add(CSFarBakeTest_Pack(FVector4f((Unit - FVector3f(0.5f)).GetSafeNormal(), 1.0f)));
		Family.TexCoords.Add(FVector2f(Unit.X, Unit.Y));
	}
	const uint32 Faces[12][3] = { { 0, 2, 1 }, { 1, 2, 3 }, { 4, 5, 6 }, { 5, 7, 6 }, { 0, 1, 4 }, { 1, 5, 4 }, { 2, 6, 3 }, { 3, 6, 7 }, { 0, 4, 2 }, { 2, 4, 6 }, { 1, 3, 5 }, { 3, 7, 5 } };
	for (int32 Triangle = 0; Triangle < 12; Triangle++)
	{
		for (int32 Corner = 0; Corner < 3; Corner++) Family.Indices.Add(Faces[Triangle][Corner]);
		Family.TriangleSlots.Add(Triangle == 2 || Triangle == 3 ? 1 : 0);
	}
	return Family;
}

// Count rows as the components hold them: turned about z, scaled unevenly (one in seven mirrored), anywhere on a 512 m page, a random in the
// origin's w; every fifth hidden (w below 0).
TArray<FVector4f> CSFarBakeTest_Rows(int32 Count, int32 Seed)
{
	FRandomStream Random(Seed);
	TArray<FVector4f> Rows;
	for (int32 Index = 0; Index < Count; Index++)
	{
		const float Yaw = float(Random.FRandRange(0.0, 2.0 * UE_DOUBLE_PI));
		const float Cos = FMath::Cos(Yaw);
		const float Sin = FMath::Sin(Yaw);
		const float X = float(Random.FRandRange(0.5, 3.0));
		const float Y = float(Random.FRandRange(0.5, 3.0)) * (Index % 7 == 3 ? -1.0f : 1.0f);
		const float Z = float(Random.FRandRange(0.5, 3.0));
		const float OriginX = float(Random.FRandRange(0.0, 51200.0));
		const float OriginY = float(Random.FRandRange(0.0, 51200.0));
		const float OriginZ = float(Random.FRandRange(0.0, 3000.0));
		const float Random01 = Random.FRand();
		Rows.Add(FVector4f(Cos * X, Sin * X, 0.0f, 0.0f));
		Rows.Add(FVector4f(-Sin * Y, Cos * Y, 0.0f, 0.0f));
		Rows.Add(FVector4f(0.0f, 0.0f, Z, 0.0f));
		Rows.Add(FVector4f(OriginX, OriginY, OriginZ, Index % 5 == 4 ? -1.0f : Random01));
		Rows.Add(FVector4f(150.0f, 150.0f, 150.0f, 300.0f));
		for (int32 Extra = 5; Extra < CSFarBakeTest_RowFloat4s; Extra++) Rows.Add(FVector4f(0.0f, 0.0f, 0.0f, 0.0f));
	}
	return Rows;
}

// The same rows in another order, as another frame's GPU writes would leave them.
TArray<FVector4f> CSFarBakeTest_Shuffled(const TArray<FVector4f>& Rows, int32 Seed)
{
	const int32 Count = Rows.Num() / CSFarBakeTest_RowFloat4s;
	TArray<int32> Order;
	for (int32 Index = 0; Index < Count; Index++) Order.Add(Index);
	FRandomStream Random(Seed);
	for (int32 Index = Count - 1; Index > 0; Index--) Order.Swap(Index, Random.RandRange(0, Index));
	TArray<FVector4f> Out;
	for (const int32 Row : Order) Out.Append(Rows.GetData() + Row * CSFarBakeTest_RowFloat4s, CSFarBakeTest_RowFloat4s);
	return Out;
}

// Two families (the second's component a little off the page's origin) with these rows.
TArray<CSCity::FFarBakeFamily> CSFarBakeTest_Page(const TArray<FVector4f>& RowsA, const TArray<FVector4f>& RowsB)
{
	TArray<CSCity::FFarBakeFamily> Families;
	Families.Add(CSFarBakeTest_Box(TEXT("A")));
	Families.Last().Rows = RowsA;
	Families.Add(CSFarBakeTest_Box(TEXT("B")));
	Families.Last().Rows = RowsB;
	Families.Last().ToPage = FTranslationMatrix44f(FVector3f(10.0f, 20.0f, 0.0f));
	return Families;
}

// The description's triangles (-1: none made) and the id a commit with bUseHashAsGuid gives it (its bulk data's hash); with Cell, of that cell's
// rows alone.
int32 CSFarBakeTest_Describe(TArray<CSCity::FFarBakeFamily> Families, bool bStable, FString& OutId, CSCity::FFarBakeCounts& OutCounts, const CSCity::FFarBakeCell* Cell = nullptr)
{
	FMeshDescription Description;
	FString Why;
	bool bTooBig = false;
	if (!CSCity::DescribeFarBake(Families, 2, bStable, 8000000, Description, OutCounts, Why, bTooBig, Cell)) return -1;
	FMeshDescriptionBulkData Bulk;
	Bulk.SaveMeshDescription(Description);
	Bulk.UseHashAsGuid();
	OutId = Bulk.GetIdString();
	return Description.Triangles().Num();
}

// N5: a 512 m page of two cells a side (FFarBakeCell), its origin its middle.
constexpr int32 CSFarBakeTest_Cells = 2;
constexpr double CSFarBakeTest_CellCm = 25600.0;

// The cell a value in the page's space falls in along an axis, from the page's least corner; outside the grid, the nearest.
int32 CSFarBakeTest_CellIndex(float Value, int32 Cells, double CellCm)
{
	return FMath::Clamp(FMath::FloorToInt32(double(Value) / CellCm + double(Cells) * 0.5), 0, Cells - 1);
}

// A row of a metre box, unturned and unscaled, its origin there.
void CSFarBakeTest_AddRow(TArray<FVector4f>& Rows, const FVector3f& Origin)
{
	Rows.Add(FVector4f(1.0f, 0.0f, 0.0f, 0.0f));
	Rows.Add(FVector4f(0.0f, 1.0f, 0.0f, 0.0f));
	Rows.Add(FVector4f(0.0f, 0.0f, 1.0f, 0.0f));
	Rows.Add(FVector4f(Origin.X, Origin.Y, Origin.Z, 0.5f));
	Rows.Add(FVector4f(150.0f, 150.0f, 150.0f, 300.0f));
	for (int32 Extra = 5; Extra < CSFarBakeTest_RowFloat4s; Extra++) Rows.Add(FVector4f(0.0f, 0.0f, 0.0f, 0.0f));
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFarBakeOrderTest, "PCGPlugins.CSRoadNet.City.FarBakeOrder",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityFarBakeOrderTest::RunTest(const FString& Parameters)
{
	const TArray<FVector4f> RowsA = CSFarBakeTest_Rows(120, 11);
	const TArray<FVector4f> RowsB = CSFarBakeTest_Rows(80, 23);
	const TArray<FVector4f> ShuffledA = CSFarBakeTest_Shuffled(RowsA, 5);
	const TArray<FVector4f> ShuffledB = CSFarBakeTest_Shuffled(RowsB, 6);
	TestFalse(TEXT("the shuffle moved rows"), ShuffledA == RowsA);

	FString Stable;
	CSCity::FFarBakeCounts Counts;
	const int32 Triangles = CSFarBakeTest_Describe(CSFarBakeTest_Page(RowsA, RowsB), true, Stable, Counts);
	TestEqual(TEXT("hidden rows left out (every fifth)"), Counts.Hidden, int64(24 + 16));
	TestEqual(TEXT("instances drawn"), Counts.Instances, int64(96 + 64));
	TestEqual(TEXT("a module's 12 triangles an instance (the mirrored ones too)"), Triangles, (96 + 64) * 12);

	FString StableShuffled;
	CSFarBakeTest_Describe(CSFarBakeTest_Page(ShuffledA, ShuffledB), true, StableShuffled, Counts);
	TestFalse(TEXT("an id made"), Stable.IsEmpty());
	TestEqualSensitive(TEXT("stable: the same rows in another order make the same description"), StableShuffled, Stable);

	// The control: unsorted, the order shows in the description, so the check above can tell.
	FString Unsorted;
	FString UnsortedShuffled;
	CSFarBakeTest_Describe(CSFarBakeTest_Page(RowsA, RowsB), false, Unsorted, Counts);
	CSFarBakeTest_Describe(CSFarBakeTest_Page(ShuffledA, ShuffledB), false, UnsortedShuffled, Counts);
	TestNotEqual(TEXT("unsorted: another order makes another description"), UnsortedShuffled, Unsorted);

	// Too many triangles: nothing made, and said so.
	TArray<CSCity::FFarBakeFamily> Families = CSFarBakeTest_Page(RowsA, RowsB);
	FMeshDescription Description;
	FString Why;
	bool bTooBig = false;
	TestFalse(TEXT("over MaxTriangles: no description"), CSCity::DescribeFarBake(Families, 2, true, 100, Description, Counts, Why, bTooBig));
	TestTrue(TEXT("over MaxTriangles: too big"), bTooBig);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFarBakeNaniteSettingsTest, "PCGPlugins.CSRoadNet.City.FarBakeNaniteSettings",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityFarBakeNaniteSettingsTest::RunTest(const FString& Parameters)
{
	// What CSMeshBake::NewNaniteMesh gives a mesh: a relative error of 1 (CSMesh.NaniteFallbackError).
	FMeshNaniteSettings From;
	From.FallbackTarget = ENaniteFallbackTarget::RelativeError;
	From.FallbackRelativeError = 1.0f;
	CSCity::FFarBakeSettings Settings;
	Settings.FallbackTriangles = 4096;
	Settings.Trim = 0.25f;

	const FMeshNaniteSettings Big = CSCity::FarBakeNaniteSettings(From, Settings, 1211208);
	TestTrue(TEXT("a share of the triangles"), Big.FallbackTarget == ENaniteFallbackTarget::PercentTriangles);
	TestEqual(TEXT("4096 of 1211208"), Big.FallbackPercentTriangles, float(4096.0 / 1211208.0), 1.0e-7f);
	TestEqual(TEXT("no relative error with it"), Big.FallbackRelativeError, 0.0f);
	TestEqual(TEXT("trim passed on"), Big.TrimRelativeError, 0.25f);
	// What the builder makes of it (NaniteBuilder.cpp, BuildFallbackMesh: the triangles times the share): the cap again.
	TestTrue(TEXT("the builder's target is the cap"), FMath::Abs(int64(uint32(1211208.0f * Big.FallbackPercentTriangles)) - 4096) <= 1);

	TestEqual(TEXT("a page under the cap keeps all its triangles"), CSCity::FarBakeNaniteSettings(From, Settings, 1000).FallbackPercentTriangles, 1.0f);
	Settings.FallbackTriangles = 0;
	TestEqual(TEXT("0: none asked for (the builder keeps 64)"), CSCity::FarBakeNaniteSettings(From, Settings, 1211208).FallbackPercentTriangles, 0.0f);

	Settings.FallbackTriangles = -1;
	const FMeshNaniteSettings Old = CSCity::FarBakeNaniteSettings(From, Settings, 1211208);
	TestTrue(TEXT("below 0: the relative error kept"), Old.FallbackTarget == ENaniteFallbackTarget::RelativeError && Old.FallbackRelativeError == 1.0f);
	TestEqual(TEXT("below 0: trim passed on all the same"), Old.TrimRelativeError, 0.25f);
	return true;
}

// N5 (FFarBake::Split, a page too dense baked a cell a part): FarBakeCellOf puts a row in the cell its origin falls in (through its family's
// component's place in the page), one outside the grid in the nearest. A cell's description has that cell's rows alone (its hidden ones counted
// and left out), the cells' together every row once, a module's 12 triangles an instance; a cell with no row makes none; the same rows in
// another order make the same description of a cell, and a cell's is not the page's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFarBakeCellsTest, "PCGPlugins.CSRoadNet.City.FarBakeCells",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityFarBakeCellsTest::RunTest(const FString& Parameters)
{
	const int32 Cells = CSFarBakeTest_Cells;
	const double CellCm = CSFarBakeTest_CellCm;

	// Rows where their cells are known: a quarter each, the middle (the upper cells' corner), outside the grid on every side.
	CSCity::FFarBakeFamily Probe = CSFarBakeTest_Box(TEXT("Probe"));
	const FVector3f At[] = { FVector3f(-100.0f, -100.0f, 0.0f), FVector3f(100.0f, -100.0f, 0.0f), FVector3f(-100.0f, 100.0f, 0.0f), FVector3f(100.0f, 100.0f, 0.0f), FVector3f(0.0f, 0.0f, 0.0f),
		FVector3f(-1.0e6f, 3.0e5f, 0.0f), FVector3f(25599.0f, -25600.0f, 0.0f), FVector3f(-25601.0f, 1.0e7f, 500.0f) };
	const FIntPoint Want[] = { FIntPoint(0, 0), FIntPoint(1, 0), FIntPoint(0, 1), FIntPoint(1, 1), FIntPoint(1, 1), FIntPoint(0, 1), FIntPoint(1, 0), FIntPoint(0, 1) };
	static_assert(UE_ARRAY_COUNT(At) == UE_ARRAY_COUNT(Want), "a cell a row");
	for (const FVector3f& Origin : At) CSFarBakeTest_AddRow(Probe.Rows, Origin);
	for (int32 Row = 0; Row < int32(UE_ARRAY_COUNT(At)); Row++)
	{
		const FIntPoint Got = CSCity::FarBakeCellOf(Probe, Row, Cells, CellCm);
		TestTrue(FString::Printf(TEXT("a row at (%.0f, %.0f): in cell (%d, %d), wanted (%d, %d)"), At[Row].X, At[Row].Y, Got.X, Got.Y, Want[Row].X, Want[Row].Y), Got == Want[Row]);
	}
	// Through its component's place: the same row 200 m off the page's origin, its component 200 m back.
	CSCity::FFarBakeFamily Moved = CSFarBakeTest_Box(TEXT("Moved"));
	CSFarBakeTest_AddRow(Moved.Rows, FVector3f(20100.0f, 20100.0f, 0.0f));
	Moved.ToPage = FTranslationMatrix44f(FVector3f(-20000.0f, -20200.0f, 0.0f));
	TestTrue(TEXT("a row through its component's place: in cell (1, 0)"), CSCity::FarBakeCellOf(Moved, 0, Cells, CellCm) == FIntPoint(1, 0));

	// Two families' rows anywhere on the page (CSFarBakeTest_Rows puts them on [0, 512 m) from their components, here at the page's least corner).
	TArray<CSCity::FFarBakeFamily> Families = CSFarBakeTest_Page(CSFarBakeTest_Rows(120, 11), CSFarBakeTest_Rows(80, 23));
	Families[0].ToPage = FTranslationMatrix44f(FVector3f(-25600.0f, -25600.0f, 0.0f));
	Families[1].ToPage = FTranslationMatrix44f(FVector3f(-25590.0f, -25580.0f, 0.0f));
	int64 Instances = 0;
	int64 Hidden = 0;
	int32 Mismatched = 0;
	FString CornerId;
	for (int32 Y = 0; Y < Cells; Y++)
	{
		for (int32 X = 0; X < Cells; X++)
		{
			const FString Case = FString::Printf(TEXT("cell (%d, %d)"), X, Y);
			CSCity::FFarBakeCell Cell;
			Cell.Cells = Cells;
			Cell.CellCm = CellCm;
			Cell.Cell = FIntPoint(X, Y);
			// Its rows, by their origins in the page's space.
			int64 WantDrawn = 0;
			int64 WantHidden = 0;
			for (const CSCity::FFarBakeFamily& Family : Families)
			{
				const FVector3f Offset = Family.ToPage.GetOrigin();
				for (int32 Row = 0; Row < Family.Rows.Num() / CSFarBakeTest_RowFloat4s; Row++)
				{
					const FVector4f& Origin = Family.Rows[Row * CSFarBakeTest_RowFloat4s + 3];
					const FIntPoint In(CSFarBakeTest_CellIndex(Origin.X + Offset.X, Cells, CellCm), CSFarBakeTest_CellIndex(Origin.Y + Offset.Y, Cells, CellCm));
					if (X == 0 && Y == 0) Mismatched += CSCity::FarBakeCellOf(Family, Row, Cells, CellCm) == In ? 0 : 1;
					if (In != Cell.Cell) continue;
					if (Origin.W < 0.0f) WantHidden++;
					else WantDrawn++;
				}
			}
			FString Id;
			CSCity::FFarBakeCounts Counts;
			const int32 Triangles = CSFarBakeTest_Describe(Families, true, Id, Counts, &Cell);
			TestTrue(FString::Printf(TEXT("%s: rows in it (%lld drawn, %lld hidden)"), *Case, WantDrawn, WantHidden), WantDrawn > 0);
			TestEqual(Case + TEXT(": instances, its rows drawn"), Counts.Instances, WantDrawn);
			TestEqual(Case + TEXT(": hidden, its rows hidden"), Counts.Hidden, WantHidden);
			TestEqual(Case + TEXT(": a module's 12 triangles an instance"), Triangles, int32(WantDrawn * 12));
			Instances += Counts.Instances;
			Hidden += Counts.Hidden;
			if (X == 1 && Y == 1) CornerId = Id;
		}
	}
	TestEqual(TEXT("FarBakeCellOf, against the rows' origins in the page's space: rows in another cell"), Mismatched, 0);
	TestEqual(TEXT("every cell: the rows drawn, each once"), Instances, int64(96 + 64));
	TestEqual(TEXT("every cell: the rows hidden, each once"), Hidden, int64(24 + 16));

	// A grid twice as wide: its corner cell has no row, and makes no description.
	CSCity::FFarBakeCell Outer;
	Outer.Cells = 2 * Cells;
	Outer.CellCm = CellCm;
	Outer.Cell = FIntPoint(0, 0);
	FString OuterId;
	CSCity::FFarBakeCounts OuterCounts;
	TestEqual(TEXT("an empty cell: no description"), CSFarBakeTest_Describe(Families, true, OuterId, OuterCounts, &Outer), -1);
	TestTrue(TEXT("an empty cell: nothing counted"), OuterCounts.Instances == 0 && OuterCounts.Hidden == 0 && OuterCounts.Triangles == 0);

	// The same rows in another order: the same description of a cell; and a cell's is not the page's.
	TArray<CSCity::FFarBakeFamily> Shuffled = Families;
	Shuffled[0].Rows = CSFarBakeTest_Shuffled(Families[0].Rows, 5);
	Shuffled[1].Rows = CSFarBakeTest_Shuffled(Families[1].Rows, 6);
	CSCity::FFarBakeCell Corner;
	Corner.Cells = Cells;
	Corner.CellCm = CellCm;
	Corner.Cell = FIntPoint(1, 1);
	FString ShuffledId;
	CSCity::FFarBakeCounts Counts;
	CSFarBakeTest_Describe(Shuffled, true, ShuffledId, Counts, &Corner);
	TestFalse(TEXT("a cell's id made"), CornerId.IsEmpty());
	TestEqualSensitive(TEXT("a cell: the same rows in another order make the same description"), ShuffledId, CornerId);
	FString WholeId;
	CSFarBakeTest_Describe(Families, true, WholeId, Counts);
	TestNotEqual(TEXT("a cell's description is not the page's"), WholeId, CornerId);
	return true;
}

// N7: the cull's bits as a description takes them (FFarBakeKeep, DescribeFarBake's Keep). A row's triangles seen kept, with the neighbour rule
// those sharing a module vertex with one seen too, the vertices they use alone; a row with none adds nothing (counted culled); every bit set
// makes the description made with no cull, bit for bit; bits set by what a row is (not where it landed) make the same description whatever
// order the rows landed in; a family the bits do not reach keeps all.
namespace
{
// Bits for the families' rows as they landed: a row's triangle seen as Pick says from the row's content (its origin).
CSCity::FFarBakeKeep CSFarBakeTest_Keep(const TArray<CSCity::FFarBakeFamily>& Families, TFunctionRef<bool(const FVector4f& Origin, int32 Triangle)> Pick)
{
	CSCity::FFarBakeKeep Keep;
	int64 Bits = 0;
	for (const CSCity::FFarBakeFamily& Family : Families)
	{
		Keep.Base.Add(Bits);
		Bits += int64(Family.Rows.Num() / CSFarBakeTest_RowFloat4s) * (Family.Indices.Num() / 3);
	}
	Keep.Bits.Init(0u, int32((Bits + 31) / 32));
	for (int32 Index = 0; Index < Families.Num(); Index++)
	{
		const CSCity::FFarBakeFamily& Family = Families[Index];
		const int32 Triangles = Family.Indices.Num() / 3;
		for (int32 Row = 0; Row < Family.Rows.Num() / CSFarBakeTest_RowFloat4s; Row++)
		{
			const FVector4f& Origin = Family.Rows[Row * CSFarBakeTest_RowFloat4s + 3];
			for (int32 Triangle = 0; Triangle < Triangles; Triangle++)
			{
				if (!Pick(Origin, Triangle)) continue;
				const int64 Bit = Keep.Base[Index] + int64(Row) * Triangles + Triangle;
				Keep.Bits[int32(Bit >> 5)] |= 1u << uint32(Bit & 31);
			}
		}
	}
	return Keep;
}

int32 CSFarBakeTest_DescribeKept(const TArray<CSCity::FFarBakeFamily>& Families, const CSCity::FFarBakeKeep& Keep, FString& OutId, CSCity::FFarBakeCounts& OutCounts, int32& OutVertices)
{
	FMeshDescription Description;
	FString Why;
	bool bTooBig = false;
	OutVertices = -1;
	if (!CSCity::DescribeFarBake(Families, 2, true, 8000000, Description, OutCounts, Why, bTooBig, nullptr, &Keep)) return -1;
	FMeshDescriptionBulkData Bulk;
	Bulk.SaveMeshDescription(Description);
	Bulk.UseHashAsGuid();
	OutId = Bulk.GetIdString();
	OutVertices = Description.Vertices().Num();
	return Description.Triangles().Num();
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFarBakeKeepTest, "PCGPlugins.CSRoadNet.City.FarBakeKeep",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityFarBakeKeepTest::RunTest(const FString& Parameters)
{
	// One family of three rows, unhidden: the first sees its triangle 0, the second none, the third all.
	TArray<CSCity::FFarBakeFamily> Three;
	Three.Add(CSFarBakeTest_Box(TEXT("A")));
	CSFarBakeTest_AddRow(Three[0].Rows, FVector3f(0.0f, 0.0f, 0.0f));
	CSFarBakeTest_AddRow(Three[0].Rows, FVector3f(1000.0f, 0.0f, 0.0f));
	CSFarBakeTest_AddRow(Three[0].Rows, FVector3f(2000.0f, 0.0f, 0.0f));
	CSCity::FFarBakeKeep Keep = CSFarBakeTest_Keep(Three, [](const FVector4f& Origin, int32 Triangle) { return Origin.X == 0.0f ? Triangle == 0 : Origin.X == 2000.0f; });
	TestEqual(TEXT("seen: the first row's one"), Keep.SeenOfRow(0, 0, 12), 1);
	TestEqual(TEXT("seen: the second row's none"), Keep.SeenOfRow(0, 1, 12), 0);
	TestEqual(TEXT("seen: the third row's all"), Keep.SeenOfRow(0, 2, 12), 12);
	TestEqual(TEXT("seen in all"), Keep.SeenTotal(), int64(13));

	FString Id;
	CSCity::FFarBakeCounts Counts;
	int32 Vertices = 0;
	Keep.bNeighbors = false;
	TestEqual(TEXT("no neighbours: the seen triangles alone"), CSFarBakeTest_DescribeKept(Three, Keep, Id, Counts, Vertices), 1 + 12);
	TestEqual(TEXT("no neighbours: the vertices they use alone"), Vertices, 3 + 8);
	TestEqual(TEXT("no neighbours: the drawn instances' triangles culled"), Counts.Culled, int64(11 + 12));
	TestEqual(TEXT("no neighbours: an instance with none kept"), Counts.CulledInstances, int64(1));
	TestEqual(TEXT("no neighbours: instances still counted drawn"), Counts.Instances, int64(3));
	// The box's corners are shared: its triangle 0 (corners 0, 2, 1) touches 8 of the 12, which use every corner but 7.
	Keep.bNeighbors = true;
	TestEqual(TEXT("neighbours: those sharing a corner with one seen too"), CSFarBakeTest_DescribeKept(Three, Keep, Id, Counts, Vertices), 8 + 12);
	TestEqual(TEXT("neighbours: the vertices they use"), Vertices, 7 + 8);

	// Every bit set: the description made with no cull, bit for bit.
	const TArray<FVector4f> RowsA = CSFarBakeTest_Rows(120, 11);
	const TArray<FVector4f> RowsB = CSFarBakeTest_Rows(80, 23);
	const TArray<CSCity::FFarBakeFamily> Page = CSFarBakeTest_Page(RowsA, RowsB);
	FString Uncut;
	CSFarBakeTest_Describe(Page, true, Uncut, Counts);
	FString AllId;
	const int32 All = CSFarBakeTest_DescribeKept(Page, CSFarBakeTest_Keep(Page, [](const FVector4f&, int32) { return true; }), AllId, Counts, Vertices);
	TestEqual(TEXT("every bit: every drawn triangle"), All, (96 + 64) * 12);
	TestEqualSensitive(TEXT("every bit: the description made with no cull"), AllId, Uncut);

	// Bits by what a row is: the same description whatever order the rows landed in (the far view's stable id, culled). No neighbours here:
	// a box's every triangle touches one seen.
	auto Some = [](const FVector4f& Origin, int32 Triangle) { return (int32(Origin.X) + Triangle) % 3 != 0; };
	CSCity::FFarBakeKeep SomeKeep = CSFarBakeTest_Keep(Page, Some);
	SomeKeep.bNeighbors = false;
	FString SomeId;
	const int32 Kept = CSFarBakeTest_DescribeKept(Page, SomeKeep, SomeId, Counts, Vertices);
	TestTrue(FString::Printf(TEXT("some kept (%d of %d)"), Kept, All), Kept > 0 && Kept < All);
	const TArray<CSCity::FFarBakeFamily> Shuffled = CSFarBakeTest_Page(CSFarBakeTest_Shuffled(RowsA, 5), CSFarBakeTest_Shuffled(RowsB, 6));
	CSCity::FFarBakeKeep ShuffledKeep = CSFarBakeTest_Keep(Shuffled, Some);
	ShuffledKeep.bNeighbors = false;
	FString ShuffledId;
	CSFarBakeTest_DescribeKept(Shuffled, ShuffledKeep, ShuffledId, Counts, Vertices);
	TestEqualSensitive(TEXT("culled: the same rows in another order make the same description"), ShuffledId, SomeId);
	TestNotEqual(TEXT("culled: not the description of them all"), SomeId, Uncut);

	// A family the bits do not reach (laid out without it) keeps all its triangles.
	CSCity::FFarBakeKeep FirstOnly = CSFarBakeTest_Keep(Page, [](const FVector4f&, int32) { return false; });
	FirstOnly.Base.SetNum(1);
	const int32 SecondAll = CSFarBakeTest_DescribeKept(Page, FirstOnly, Id, Counts, Vertices);
	TestEqual(TEXT("a family past the bits' bases: all kept, the first none"), SecondAll, 64 * 12);
	return true;
}

// N7 (CSCityFarCull.h): the cull on the GPU, from a page laid out here. A 10 m box with a 2 m one well inside it: every face of the big one
// seen (from below too: the views reach 15 degrees under the horizon), none of the inner one's; a hidden row none; a 1 m box with its +x face
// 10 cm or more inside another box every way: all its faces but that one, the other box's every face. (Not two boxes merely touching: their
// shared faces meet faces seen along their edges, where a pixel's depths may tie, and a tie keeps a triangle: kept, never lost.) Needs a real
// RHI.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFarCullTest, "PCGPlugins.CSRoadNet.City.FarCull",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityFarCullTest::RunTest(const FString& Parameters)
{
	if (GUsingNullRHI)
	{
		AddInfo(TEXT("no RHI: the cull draws on the GPU; skipped"));
		return true;
	}
	TArray<CSCity::FFarBakeFamily> Families;
	Families.Add(CSFarBakeTest_Box(TEXT("A")));
	TArray<FVector4f>& Rows = Families[0].Rows;
	auto AddScaled = [&Rows](const FVector3f& Origin, float Scale)
	{
		const int32 First = Rows.Num();
		CSFarBakeTest_AddRow(Rows, Origin);
		for (int32 Axis = 0; Axis < 3; Axis++) Rows[First + Axis] *= Scale;
	};
	AddScaled(FVector3f(0.0f, 0.0f, 0.0f), 10.0f);
	AddScaled(FVector3f(400.0f, 400.0f, 400.0f), 2.0f);
	CSFarBakeTest_AddRow(Rows, FVector3f(2000.0f, 0.0f, 0.0f));
	Rows[2 * CSFarBakeTest_RowFloat4s + 3].W = -1.0f;
	CSFarBakeTest_AddRow(Rows, FVector3f(3000.0f, 0.0f, 0.0f));
	// x from 31 to 31.9 m, y and z from -0.1 to 1.1 m: the box before's +x face (x 31 m, y and z 0 to 1 m) inside it by 10 cm every way.
	CSFarBakeTest_AddRow(Rows, FVector3f(3090.0f, -10.0f, -10.0f));
	Rows[4 * CSFarBakeTest_RowFloat4s + 1] *= 1.2f;
	Rows[4 * CSFarBakeTest_RowFloat4s + 2] *= 1.2f;

	CSCity::FFarCullSettings Settings;
	Settings.Directions = 128;
	Settings.Resolution = 1024;
	Settings.TrianglesPerTick = 64;
	CSCity::FFarBakeKeep Keep;
	FString Why;
	if (!TestTrue(TEXT("culled"), CSCity::FarCullForTest(Families, Settings, Keep, Why)))
	{
		AddError(Why);
		return false;
	}
	TestEqual(TEXT("the bits: a (row, triangle) each"), Keep.Bits.Num(), (5 * 12 + 31) / 32);
	TestEqual(TEXT("the big box: every face seen"), Keep.SeenOfRow(0, 0, 12), 12);
	TestEqual(TEXT("the box inside it: none seen"), Keep.SeenOfRow(0, 1, 12), 0);
	TestEqual(TEXT("a hidden row: none seen"), Keep.SeenOfRow(0, 2, 12), 0);
	TestEqual(TEXT("a box with a face in another: all but that face"), Keep.SeenOfRow(0, 3, 12), 10);
	// The box's faces in CSFarBakeTest_Box: triangles 10 and 11 are its +x face.
	TestFalse(TEXT("its +x face not seen"), Keep.Seen(3 * 12 + 10) || Keep.Seen(3 * 12 + 11));
	TestEqual(TEXT("the box it is in: every face (the ring of its -x face round the other too)"), Keep.SeenOfRow(0, 4, 12), 12);

	// The same page again: the same bits (a far view's id holds only if they do).
	CSCity::FFarBakeKeep Again;
	TestTrue(TEXT("culled again"), CSCity::FarCullForTest(Families, Settings, Again, Why));
	TestTrue(TEXT("the same bits again"), Again.Bits == Keep.Bits);
	return true;
}

#endif
