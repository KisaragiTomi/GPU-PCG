#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/BoxComponent.h"
#include "CSCityFieldActor.h"
#include "CSCityFieldGpu.h"
#include "CSCityFieldProps.h"
#include "CSCityGpuWrite.h"
#include "CSCityGroundProps.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceGpu.h"
#include "CSGpuInstancedMeshComponent.h"
#include "Editor.h"
#include "Engine/World.h"
#include "ScopedTransaction.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/ObjectSaveContext.h"

// CityEditGpu G1 (CityEditGpu_Plan.md 3.4, steps 1 and 2): the 4 m field kept on the GPU in a pool of pages as the terraces are, and the
// brush writing both there, the CPU's copy following by readback. G4 (step 3): the props' layers and the box tools there too, a stroke read
// back once, and the map's preview of a stroke drawn from the pages.

namespace
{
using namespace CSCity;

constexpr double CSCityFieldGpuTests_Cell = ACSCityFieldActor::CellCm;

// A copy of the 4 m field read back against the CPU's copy, every cell of every page in it, all three layers (the heights as the pool has
// them now): how many bytes differ, the first few told. A page of the copy's with nothing in it, or a copy of more or fewer pages than the
// CPU's, counts as one more (a page on the CPU always has something in it).
int32 CSCityFieldGpuTests_FieldWrong(FAutomationTestBase& Test, const ACSCityFieldActor& Field, const TSharedPtr<FFacadeFieldGpu>& Copy, const FString& What)
{
	const FFieldResident* Resident = Field.FieldResidentForTest();
	if (!Copy || !Resident) return Field.NumPages == 0 ? 0 : 1;
	const TMap<FIntPoint, TArray<uint8>> Read = ReadFieldForTest(*Resident, Copy);
	int32 Count = Read.Num() == Field.NumPages ? 0 : 1;
	if (Count > 0) Test.AddError(FString::Printf(TEXT("%s: %d pages on the GPU, %d on the CPU"), *What, Read.Num(), Field.NumPages));
	for (const TPair<FIntPoint, TArray<uint8>>& Pair : Read)
	{
		bool bAny = false;
		for (int32 Layer = 0; Layer < 3; Layer++)
		{
			for (int32 Index = 0; Index < 256; Index++)
			{
				const uint8 Got = Pair.Value[Layer * 256 + Index];
				bAny |= Got != 0;
				const FIntPoint Cell = Pair.Key * 16 + FIntPoint(Index % 16, Index / 16);
				const uint8 Want = Field.FieldByteForTest(Cell.X, Cell.Y, Layer);
				if (Got == Want) continue;
				if (Count++ < 4) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) layer %d reads %d on the GPU, %d on the CPU"), *What, Cell.X, Cell.Y, Layer, Got, Want));
			}
		}
		if (bAny) continue;
		Count++;
		Test.AddError(FString::Printf(TEXT("%s: page (%d, %d) on the GPU has nothing in it"), *What, Pair.Key.X, Pair.Key.Y));
	}
	return Count;
}

// A copy of the terraces read back against TerraceAt's cells (SquaredTerraceCell), over every page painted and the pages round them: how
// many cells differ, the first few told.
int32 CSCityFieldGpuTests_TerraceWrong(FAutomationTestBase& Test, const ACSCityFieldActor& Field, const TSharedPtr<FTerraceFieldGpu>& Copy, const FString& What)
{
	const TMap<FIntPoint, TArray<int16>> Read = ReadTerracesForTest(Copy);
	TSet<FIntPoint> Pages;
	for (const TPair<FIntPoint, TArray<int16>>& Pair : Read) Pages.Add(Pair.Key);
	TArray<FBox2D> Painted;
	Field.TerracePageBoxes(Painted);
	const double PageCm = TerraceCellCm * TerracePageCells;
	for (const FBox2D& Box : Painted)
	{
		const FIntPoint Key(FMath::FloorToInt32(Box.GetCenter().X / PageCm), FMath::FloorToInt32(Box.GetCenter().Y / PageCm));
		for (int32 Y = -1; Y <= 1; Y++) for (int32 X = -1; X <= 1; X++) Pages.Add(Key + FIntPoint(X, Y));
	}
	int32 Count = 0;
	for (const FIntPoint& Key : Pages)
	{
		const TArray<int16>* Cells = Read.Find(Key);
		for (int32 Y = 0; Y < TerracePageCells; Y++)
		{
			for (int32 X = 0; X < TerracePageCells; X++)
			{
				const FIntPoint Cell = Key * TerracePageCells + FIntPoint(X, Y);
				const int16 Want = Field.SquaredTerraceCell(Cell.X, Cell.Y);
				const int16 Got = Cells ? (*Cells)[Y * TerracePageCells + X] : TerraceNone;
				if (Want == Got) continue;
				if (Count++ < 4) Test.AddError(FString::Printf(TEXT("%s: terrace cell (%d, %d) reads %d on the GPU, %d by TerraceAt"), *What, Cell.X, Cell.Y, Got, Want));
			}
		}
	}
	return Count;
}

// The 4 m field over a rectangle of cells as the CPU's copy has it, three bytes a cell (the cell, the building style, the height), row by row;
// and what the brush before CityEditGpu G1 made of it, in double: each cell whose middle is within the radius of the dab's middle takes the
// channel's value (the cell's bits of Mask; a style or a height whole).
struct FCSCityFieldGpuTests_Cells
{
	FIntPoint First = FIntPoint::ZeroValue;
	FIntPoint Size = FIntPoint::ZeroValue;
	TArray<uint8> Bytes;

	void Read(const ACSCityFieldActor& Field)
	{
		Bytes.SetNumZeroed(Size.X * Size.Y * 3);
		for (int32 Y = 0; Y < Size.Y; Y++) for (int32 X = 0; X < Size.X; X++) for (int32 Layer = 0; Layer < 3; Layer++) Bytes[(Y * Size.X + X) * 3 + Layer] = Field.FieldByteForTest(First.X + X, First.Y + Y, Layer);
	}

	void Dab(const FVector2D& Centre, float BrushRadius, int32 Layer, uint8 Mask, uint8 Value)
	{
		const double Radius = FMath::Max(double(BrushRadius), 0.5) * 100.0;
		for (int32 Y = FMath::FloorToInt32((Centre.Y - Radius) / CSCityFieldGpuTests_Cell); Y <= FMath::FloorToInt32((Centre.Y + Radius) / CSCityFieldGpuTests_Cell); Y++)
		{
			for (int32 X = FMath::FloorToInt32((Centre.X - Radius) / CSCityFieldGpuTests_Cell); X <= FMath::FloorToInt32((Centre.X + Radius) / CSCityFieldGpuTests_Cell); X++)
			{
				const FVector2D Middle((X + 0.5) * CSCityFieldGpuTests_Cell, (Y + 0.5) * CSCityFieldGpuTests_Cell);
				if (FVector2D::DistSquared(Middle, Centre) > Radius * Radius) continue;
				const FIntPoint At = FIntPoint(X, Y) - First;
				if (At.X < 0 || At.Y < 0 || At.X >= Size.X || At.Y >= Size.Y) continue;
				uint8& Byte = Bytes[(At.Y * Size.X + At.X) * 3 + Layer];
				Byte = (Byte & ~Mask) | (Value & Mask);
			}
		}
	}

	// The pages with anything in them (those a field keeps).
	int32 Pages() const
	{
		TSet<FIntPoint> Out;
		for (int32 I = 0; I < Size.X * Size.Y; I++) if (Bytes[I * 3] != 0 || Bytes[I * 3 + 1] != 0 || Bytes[I * 3 + 2] != 0) Out.Add(FIntPoint((First.X + I % Size.X) >> 4, (First.Y + I / Size.X) >> 4));
		return Out.Num();
	}
};

// A prop layer's value at a world point as a copy on the GPU has it (it waits for the GPU): the type, or -1 with no page there.
float CSCityFieldGpuTests_PropAt(const TSharedPtr<FPropFieldGpu>& Copy, const FVector2D& World, int32 Layer = 0)
{
	const FIntPoint Cell(FMath::FloorToInt32(World.X / PropCellCm), FMath::FloorToInt32(World.Y / PropCellCm));
	const TMap<FIntPoint, TArray<FVector4f>> Read = ReadPropFieldForTest(Copy);
	const TArray<FVector4f>* Cells = Read.Find(FIntPoint(Cell.X >> 4, Cell.Y >> 4));
	return Cells ? (*Cells)[(Cell.Y & 15) * 16 + (Cell.X & 15)][Layer] : -1.0f;
}

// The same of the terraces: a rectangle of 0.5 m cells as painted (TerraceCell), and the old brush's rule on it.
struct FCSCityFieldGpuTests_Terraces
{
	FIntPoint First = FIntPoint::ZeroValue;
	FIntPoint Size = FIntPoint::ZeroValue;
	TArray<int16> Levels;

	void Read(const ACSCityFieldActor& Field)
	{
		Levels.SetNumUninitialized(Size.X * Size.Y);
		for (int32 Y = 0; Y < Size.Y; Y++) for (int32 X = 0; X < Size.X; X++) Levels[Y * Size.X + X] = Field.TerraceCell(First.X + X, First.Y + Y);
	}

	void Dab(const FVector2D& Centre, float BrushRadius, int16 Level)
	{
		const double Radius = FMath::Max(double(BrushRadius), 0.5) * 100.0;
		for (int32 Y = FMath::FloorToInt32((Centre.Y - Radius) / TerraceCellCm); Y <= FMath::FloorToInt32((Centre.Y + Radius) / TerraceCellCm); Y++)
		{
			for (int32 X = FMath::FloorToInt32((Centre.X - Radius) / TerraceCellCm); X <= FMath::FloorToInt32((Centre.X + Radius) / TerraceCellCm); X++)
			{
				const FVector2D Middle((X + 0.5) * TerraceCellCm, (Y + 0.5) * TerraceCellCm);
				const FIntPoint At = FIntPoint(X, Y) - First;
				if (FVector2D::DistSquared(Middle, Centre) <= Radius * Radius && At.X >= 0 && At.Y >= 0 && At.X < Size.X && At.Y < Size.Y) Levels[At.Y * Size.X + At.X] = Level;
			}
		}
	}
};
}

// Step 1: the 4 m field's pages on the GPU are the CPU's, cell for cell and layer for layer, over pages of one layer and of all three; a copy is
// kept while nothing changes; an edit writes again only the pages it changed, into slots of their own (the copy before still reads what it
// did); more pages than the pool has room for go into a new one (the copy before still on the old); a page emptied goes; nothing painted, no
// copy.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFieldResidentTest, "PCGPlugins.CSRoadNet.City.FieldResident",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFieldResidentTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	TestFalse(TEXT("nothing painted: no copy"), Field->GpuField().IsValid());

	// Four pages of gap style round the origin, heights on one, styles on another, corners and an overhang far off.
	Field->SetGapStyleInBox(FVector2D(-3000.0, -3000.0), FVector2D(3000.0, 3000.0), ECSCityGapStyle::NightMarket);
	Field->SetElevationInBox(FVector2D(500.0, 500.0), FVector2D(1700.0, 1300.0), -3.5f);
	Field->SetBuildingStyleInBox(FVector2D(-2500.0, 300.0), FVector2D(-900.0, 2100.0), 7);
	Field->SetCornerStyleInBox(FVector2D(32500.0, 13000.0), FVector2D(33500.0, 14000.0), ECSCityCornerStyle::Chamfer);
	const TSharedPtr<FFacadeFieldGpu> First = Field->GpuField();
	if (!TestTrue(TEXT("painted: a copy"), First.IsValid())) return false;
	const FFieldResident* Resident = Field->FieldResidentForTest();
	if (!TestNotNull(TEXT("painted: kept"), Resident)) return false;
	TestEqual(TEXT("painted: the copy is the CPU's"), CSCityFieldGpuTests_FieldWrong(*this, *Field, First, TEXT("painted")), 0);
	TestTrue(TEXT("painted: the same copy while nothing changes"), Field->GpuField() == First);
	// CityEditGpu G4: each box a pass on the GPU, a slot of its own for each page it wrote (one written by two boxes takes two).
	TestTrue(FString::Printf(TEXT("painted: every page written (%d slots, %d pages)"), Resident->LastWritten, Field->NumPages), Resident->LastWritten >= Field->NumPages);
	const TMap<FIntPoint, TArray<uint8>> FirstRead = ReadFieldForTest(*Resident, First);

	// One page edited: only it written again, into a slot of its own; the copy before reads what it did.
	Field->SetOverhangInBox(FVector2D(32600.0, 13100.0), FVector2D(33000.0, 13500.0), ECSCityOverhangField::Always);
	const TSharedPtr<FFacadeFieldGpu> Second = Field->GpuField();
	TestTrue(TEXT("one page: a new copy"), Second.IsValid() && Second != First);
	TestEqual(TEXT("one page: the copy is the CPU's"), CSCityFieldGpuTests_FieldWrong(*this, *Field, Second, TEXT("one page")), 0);
	TestEqual(TEXT("one page: only it written"), Resident->LastWritten, 1);
	TestFalse(TEXT("one page: into the same pool"), Resident->bLastNewPool);
	// A copy's cells and styles read back as they were read when it was made (its heights are read from the pool as it is now, which a copy
	// does not hold).
	auto AsRead = [Resident](const TSharedPtr<FFacadeFieldGpu>& Copy, const TMap<FIntPoint, TArray<uint8>>& Before)
	{
		const TMap<FIntPoint, TArray<uint8>> Again = ReadFieldForTest(*Resident, Copy);
		bool bSame = Again.Num() == Before.Num();
		for (const TPair<FIntPoint, TArray<uint8>>& Pair : Before)
		{
			const TArray<uint8>* Read = Again.Find(Pair.Key);
			bSame &= Read && FMemory::Memcmp(Read->GetData(), Pair.Value.GetData(), 2 * 256) == 0;
		}
		return bSame;
	};
	TestTrue(TEXT("one page: the copy before still reads what it read"), AsRead(First, FirstRead));
	const TMap<FIntPoint, TArray<uint8>> SecondRead = ReadFieldForTest(*Resident, Second);

	// More pages than the pool has room for: a new pool, and the copy before still on the old one.
	for (int32 I = 0; I < 40; I++) Field->SetBuildingStyleInBox(FVector2D(I * 6400.0 + 1000.0, -19000.0), FVector2D(I * 6400.0 + 2000.0, -18000.0), 1 + I % 15);
	const TSharedPtr<FFacadeFieldGpu> Third = Field->GpuField();
	TestTrue(TEXT("many pages: a new pool"), Resident->bLastNewPool);
	TestEqual(TEXT("many pages: those written"), Resident->LastWritten, 40);
	TestEqual(TEXT("many pages: the copy is the CPU's"), CSCityFieldGpuTests_FieldWrong(*this, *Field, Third, TEXT("many pages")), 0);
	TestTrue(TEXT("many pages: the copy before still reads what it read"), AsRead(Second, SecondRead));

	// The far page erased: it goes from the copy too.
	const int32 Before = Field->NumPages;
	Field->SetActorLocation(FVector(33000.0, 13500.0, 0.0));
	Field->Brush->SetBoxExtent(FVector(1000.0, 1000.0, 1000.0));
	Field->EraseBox();
	// CityEditGpu G4: written on the GPU, the CPU's copy following when it is back.
	Field->EnsureCpuCopy();
	TestEqual(TEXT("erased: a page fewer"), Field->NumPages, Before - 1);
	const TSharedPtr<FFacadeFieldGpu> Fourth = Field->GpuField();
	TestEqual(TEXT("erased: the copy is the CPU's"), CSCityFieldGpuTests_FieldWrong(*this, *Field, Fourth, TEXT("erased")), 0);
	TestFalse(TEXT("erased: its page not in the copy"), ReadFieldForTest(*Resident, Fourth).Contains(FIntPoint(5, 2)));

	Field->ClearField();
	TestFalse(TEXT("cleared: no copy"), Field->GpuField().IsValid());
	return true;
}

// Step 2: the brush on the GPU. Each channel's dabs (at cells' middles, so that cells at the radius count; off them; across pages and on a
// page's corner; writing 0, on painted pages and off them) come to what the CPU's loop made of the same field, cell for cell, and the copies
// on the GPU to the CPU's copy; the terraces' too. While a stroke is on, every copy taken is the one from before it. After its end, before
// anything has come back, it is waited for: an undo (the stroke undone, and the GPU's copy with it), a redo (the stroke back), a save. A
// stroke right after another builds on it on the GPU, without waiting for it. CityEditGpu G4: no dab is read back, a stroke once at its end
// (once a pool); a reader in its middle reads what it has so far back, and its end then reads only what came after; the same fences hold for
// a prop stroke and for a box tool inside the window.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFieldBrushGpuTest, "PCGPlugins.CSRoadNet.City.FieldBrushGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFieldBrushGpuTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;

	// --- The 4 m channels: what the CPU's loop made of the same dabs.
	Field->SetGapStyleInBox(FVector2D(5000.0, 2000.0), FVector2D(7000.0, 3000.0), ECSCityGapStyle::Planter);
	// CityEditGpu G4: a box is written on the GPU, the CPU's copy following when it is back (FieldByteForTest does not wait for it).
	Field->EnsureCpuCopy();
	FCSCityFieldGpuTests_Cells Want;
	Want.First = FIntPoint(-8, -8);
	Want.Size = FIntPoint(33, 33);
	Want.Read(*Field);
	const TSharedPtr<FFacadeFieldGpu> FieldBefore = Field->GpuField();
	if (!TestTrue(TEXT("4 m: a copy before"), FieldBefore.IsValid())) return false;
	struct FDab
	{
		ECSCityFieldChannel Channel;
		FVector2D Centre;
		float Radius;
		int32 Layer;
		uint8 Mask;
		uint8 Value;
	};
	const FDab Dabs[] = {
		// A cell's middle, 20 m: the cells 20 m off its middle count.
		{ ECSCityFieldChannel::GapStyle, FVector2D(3400.0, 3400.0), 20.0f, 0, 3 << 5, uint8(uint8(ECSCityGapStyle::NightMarket) << 5) },
		// Off the cells' middles, across two pages, onto one with no heights yet.
		{ ECSCityFieldChannel::Elevation, FVector2D(6100.0, 2911.0), 11.25f, 2, 0xFF, uint8(int8(-5)) },
		// Across four pages, one painted and three fresh.
		{ ECSCityFieldChannel::BuildingStyle, FVector2D(-200.0, -600.0), 9.0f, 1, 0xFF, 3 },
		// On a page's corner.
		{ ECSCityFieldChannel::CornerStyle, FVector2D(6400.0, 6400.0), 6.0f, 0, 7 << 2, uint8(uint8(ECSCityCornerStyle::Round) << 2) },
		// Another layer's bits over the first: those stay.
		{ ECSCityFieldChannel::Overhang, FVector2D(3400.0, 3400.0), 8.0f, 0, 3, uint8(ECSCityOverhangField::Never) },
		// 0 written over painted cells, and where nothing is painted (no page made).
		{ ECSCityFieldChannel::GapStyle, FVector2D(3400.0, 3400.0), 4.0f, 0, 3 << 5, 0 },
		{ ECSCityFieldChannel::BuildingStyle, FVector2D(20000.0, 20000.0), 5.0f, 1, 0xFF, 0 },
	};
	for (const FDab& Dab : Dabs)
	{
		Field->BrushChannel = Dab.Channel;
		Field->BrushRadius = Dab.Radius;
		Field->BrushGap = ECSCityGapStyle((Dab.Value & (3 << 5)) >> 5);
		Field->BrushCorner = ECSCityCornerStyle((Dab.Value & (7 << 2)) >> 2);
		Field->BrushOverhang = ECSCityOverhangField(Dab.Value & 3);
		Field->BrushElevation = float(int8(Dab.Value)) * 0.5f;
		Field->BrushStyle = int32(Dab.Value);
		Field->PaintDab(Dab.Centre);
		Want.Dab(Dab.Centre, Dab.Radius, Dab.Layer, Dab.Mask, Dab.Value);
		TestTrue(TEXT("4 m stroke: the copy from before it"), Field->GpuField() == FieldBefore);
		TestTrue(TEXT("4 m stroke: on its way"), Field->IsReadbackPending());
		TestEqual(TEXT("4 m stroke: no dab read back"), Field->ReadbacksForTest(), 0);
	}
	Field->EndPaintStroke();
	TestEqual(TEXT("4 m stroke: read back once, at its end"), Field->ReadbacksForTest(), 1);
	Field->EnsureCpuCopy();
	TestFalse(TEXT("4 m stroke: all back"), Field->IsReadbackPending());
	FCSCityFieldGpuTests_Cells Got = Want;
	Got.Read(*Field);
	int32 Differ = 0;
	for (int32 I = 0; I < Want.Bytes.Num(); I++)
	{
		if (Want.Bytes[I] == Got.Bytes[I]) continue;
		const int32 Cell = I / 3;
		if (Differ++ < 4) AddError(FString::Printf(TEXT("4 m stroke: cell (%d, %d) layer %d is %d, the CPU's loop made %d"), Want.First.X + Cell % Want.Size.X, Want.First.Y + Cell / Want.Size.X, I % 3, Got.Bytes[I], Want.Bytes[I]));
	}
	TestEqual(TEXT("4 m stroke: the CPU's loop's cells"), Differ, 0);
	TestEqual(TEXT("4 m stroke: its pages"), Field->NumPages, Want.Pages());
	const TSharedPtr<FFacadeFieldGpu> FieldAfter = Field->GpuField();
	TestTrue(TEXT("4 m stroke: a new copy after it"), FieldAfter.IsValid() && FieldAfter != FieldBefore);
	TestEqual(TEXT("4 m stroke: the copy is the CPU's"), CSCityFieldGpuTests_FieldWrong(*this, *Field, FieldAfter, TEXT("4 m stroke")), 0);

	// --- The terraces: a page all one level, one painted in part, one fresh.
	Field->SetTerraceInBox(FVector2D(0.0, 0.0), FVector2D(6400.0, 6400.0), 300.0f);
	Field->SetTerraceInBox(FVector2D(7000.0, 1000.0), FVector2D(9000.0, 3000.0), 150.0f);
	FCSCityFieldGpuTests_Terraces WantTerraces;
	WantTerraces.First = FIntPoint(0, 0);
	WantTerraces.Size = FIntPoint(280, 80);
	WantTerraces.Read(*Field);
	const TSharedPtr<FTerraceFieldGpu> TerracesBefore = Field->GpuTerraces();
	if (!TestTrue(TEXT("terraces: a copy before"), TerracesBefore.IsValid())) return false;
	Field->BrushChannel = ECSCityFieldChannel::Terrace;
	Field->BrushTerraceLevels = 2;
	// On the terrace at 300 (level 4): two steps up.
	Field->BeginTerraceStroke(FVector(1025.0, 1025.0, 0.0));
	const int16 Level = 6;
	struct FTerraceDab
	{
		FVector2D Centre;
		float Radius;
	};
	const FTerraceDab TerraceDabs[] = {
		// A cell's middle, 2.5 m: the cells 2.5 m off its middle count.
		{ FVector2D(1025.0, 1025.0), 2.5f },
		// Across into the page painted in part, and in it; then a fresh page.
		{ FVector2D(6390.0, 2000.0), 3.25f },
		{ FVector2D(8000.0, 2000.0), 3.0f },
		{ FVector2D(13000.0, 500.0), 2.0f },
	};
	for (const FTerraceDab& Dab : TerraceDabs)
	{
		Field->BrushRadius = Dab.Radius;
		Field->PaintDab(Dab.Centre);
		WantTerraces.Dab(Dab.Centre, Dab.Radius, Level);
		TestTrue(TEXT("terrace stroke: the copy from before it"), Field->GpuTerraces() == TerracesBefore);
		TestEqual(TEXT("terrace stroke: no dab read back"), Field->ReadbacksForTest(), 0);
	}
	Field->EndPaintStroke();
	TestEqual(TEXT("terrace stroke: read back once, at its end"), Field->ReadbacksForTest(), 1);
	FCSCityFieldGpuTests_Terraces GotTerraces = WantTerraces;
	Field->EnsureCpuCopy();
	GotTerraces.Read(*Field);
	Differ = 0;
	for (int32 I = 0; I < WantTerraces.Levels.Num(); I++)
	{
		if (WantTerraces.Levels[I] == GotTerraces.Levels[I]) continue;
		if (Differ++ < 4) AddError(FString::Printf(TEXT("terrace stroke: cell (%d, %d) is %d, the CPU's loop made %d"), I % WantTerraces.Size.X, I / WantTerraces.Size.X, GotTerraces.Levels[I], WantTerraces.Levels[I]));
	}
	TestEqual(TEXT("terrace stroke: the CPU's loop's cells"), Differ, 0);
	const TSharedPtr<FTerraceFieldGpu> TerracesAfter = Field->GpuTerraces();
	TestTrue(TEXT("terrace stroke: a new copy after it"), TerracesAfter.IsValid() && TerracesAfter != TerracesBefore);
	TestEqual(TEXT("terrace stroke: the copy is TerraceAt's"), CSCityFieldGpuTests_TerraceWrong(*this, *Field, TerracesAfter, TEXT("terrace stroke")), 0);

	if (!GEditor)
	{
		AddWarning(TEXT("No editor: undo, redo and save not tried."));
		return true;
	}

	// --- Undo and redo of a terrace stroke, both while what it wrote is still on its way.
	const FVector2D At(3000.0, 4000.0);
	const FIntPoint AtCell(FMath::FloorToInt32(At.X / TerraceCellCm), FMath::FloorToInt32(At.Y / TerraceCellCm));
	const int16 Was = Field->TerraceCell(AtCell.X, AtCell.Y);
	Field->BrushRadius = 3.0f;
	Field->BrushTerraceLevels = 1;
	{
		FScopedTransaction Transaction(NSLOCTEXT("CSCityFieldGpuTests", "TerraceStroke", "Paint City Field"));
		Field->Modify();
		Field->BeginTerraceStroke(FVector(At, 0.0));
		Field->PaintDab(At);
		Field->PaintDab(At + FVector2D(400.0, 0.0));
		Field->EndPaintStroke();
	}
	const int16 Stroked = int16(Was + 1);
	TestTrue(TEXT("terrace undo: still on its way when undone"), Field->IsReadbackPending());
	TestTrue(TEXT("terrace undo: undone"), GEditor->UndoTransaction());
	TestFalse(TEXT("terrace undo: nothing left on its way"), Field->IsReadbackPending());
	TestEqual(TEXT("terrace undo: the cell as before"), Field->TerraceCell(AtCell.X, AtCell.Y), Was);
	TestEqual(TEXT("terrace undo: the copy is TerraceAt's"), CSCityFieldGpuTests_TerraceWrong(*this, *Field, Field->GpuTerraces(), TEXT("terrace undo")), 0);
	TestTrue(TEXT("terrace redo: redone"), GEditor->RedoTransaction());
	TestEqual(TEXT("terrace redo: the stroke's cell"), Field->TerraceCell(AtCell.X, AtCell.Y), Stroked);
	TestEqual(TEXT("terrace redo: the copy is TerraceAt's"), CSCityFieldGpuTests_TerraceWrong(*this, *Field, Field->GpuTerraces(), TEXT("terrace redo")), 0);

	// --- The same of a 4 m stroke.
	const FVector2D Here(-5000.0, 9000.0);
	const FIntPoint HereCell(FMath::FloorToInt32(Here.X / CSCityFieldGpuTests_Cell), FMath::FloorToInt32(Here.Y / CSCityFieldGpuTests_Cell));
	Field->BrushChannel = ECSCityFieldChannel::GapStyle;
	Field->BrushGap = ECSCityGapStyle::Empty;
	Field->BrushRadius = 6.0f;
	{
		FScopedTransaction Transaction(NSLOCTEXT("CSCityFieldGpuTests", "FieldStroke", "Paint City Field"));
		Field->Modify();
		Field->PaintDab(Here);
		Field->EndPaintStroke();
	}
	TestTrue(TEXT("4 m undo: still on its way when undone"), Field->IsReadbackPending());
	TestEqual(TEXT("4 m undo: not on the CPU yet"), int32(Field->FieldByteForTest(HereCell.X, HereCell.Y, 0)), 0);
	TestTrue(TEXT("4 m undo: undone"), GEditor->UndoTransaction());
	TestEqual(TEXT("4 m undo: the cell as before"), Field->GapStyleAt(Here), ECSCityGapStyle::Auto);
	TestEqual(TEXT("4 m undo: the copy is the CPU's"), CSCityFieldGpuTests_FieldWrong(*this, *Field, Field->GpuField(), TEXT("4 m undo")), 0);
	TestTrue(TEXT("4 m redo: redone"), GEditor->RedoTransaction());
	TestEqual(TEXT("4 m redo: the stroke's cell"), Field->GapStyleAt(Here), ECSCityGapStyle::Empty);
	TestEqual(TEXT("4 m redo: the copy is the CPU's"), CSCityFieldGpuTests_FieldWrong(*this, *Field, Field->GpuField(), TEXT("4 m redo")), 0);

	// --- A save while a stroke's cells are on their way: they are what is saved.
	const FVector2D There(-5000.0, 15000.0);
	const FIntPoint ThereCell(FMath::FloorToInt32(There.X / CSCityFieldGpuTests_Cell), FMath::FloorToInt32(There.Y / CSCityFieldGpuTests_Cell));
	Field->BrushChannel = ECSCityFieldChannel::BuildingStyle;
	Field->BrushStyle = 9;
	Field->PaintDab(There);
	Field->EndPaintStroke();
	TestTrue(TEXT("save: still on its way when saved"), Field->IsReadbackPending());
	FObjectSaveContextData SaveData;
	Field->PreSave(FObjectPreSaveContext(SaveData));
	TestFalse(TEXT("save: nothing left on its way"), Field->IsReadbackPending());
	TestEqual(TEXT("save: the stroke's cell on the CPU"), int32(Field->FieldByteForTest(ThereCell.X, ThereCell.Y, 1)), 9);

	// --- A stroke right after another, before anything of the first has come back: it builds on the first on the GPU.
	const FVector2D Next(-12000.0, 15000.0);
	const FIntPoint NextCell(FMath::FloorToInt32(Next.X / CSCityFieldGpuTests_Cell), FMath::FloorToInt32(Next.Y / CSCityFieldGpuTests_Cell));
	Field->BrushChannel = ECSCityFieldChannel::GapStyle;
	Field->BrushGap = ECSCityGapStyle::Planter;
	Field->PaintDab(Next);
	Field->EndPaintStroke();
	Field->BrushChannel = ECSCityFieldChannel::CornerStyle;
	Field->BrushCorner = ECSCityCornerStyle::Chamfer;
	Field->PaintDab(Next);
	TestEqual(TEXT("chained: the first not waited for"), int32(Field->FieldByteForTest(NextCell.X, NextCell.Y, 0)), 0);
	Field->EndPaintStroke();
	TestEqual(TEXT("chained: the first stroke's"), Field->GapStyleAt(Next), ECSCityGapStyle::Planter);
	TestEqual(TEXT("chained: the second stroke's"), Field->CornerStyleAt(Next), ECSCityCornerStyle::Chamfer);
	TestEqual(TEXT("chained: the copy is the CPU's"), CSCityFieldGpuTests_FieldWrong(*this, *Field, Field->GpuField(), TEXT("chained")), 0);

	// --- CityEditGpu G4: a reader in the middle of a stroke reads what it has written so far; its end reads only what came after.
	const FVector2D Mid(-20000.0, 15000.0);
	Field->BrushChannel = ECSCityFieldChannel::GapStyle;
	Field->BrushGap = ECSCityGapStyle::NightMarket;
	Field->PaintDab(Mid);
	TestEqual(TEXT("middle: what it has written so far"), Field->GapStyleAt(Mid), ECSCityGapStyle::NightMarket);
	TestEqual(TEXT("middle: back and landed"), Field->ReadbacksForTest(), 0);
	TestTrue(TEXT("middle: the stroke still on"), Field->IsReadbackPending());
	Field->EndPaintStroke();
	TestEqual(TEXT("middle: nothing more to read at its end"), Field->ReadbacksForTest(), 0);
	TestFalse(TEXT("middle: done at once"), Field->IsReadbackPending());
	Field->PaintDab(Mid + FVector2D(1600.0, 0.0));
	TestEqual(TEXT("middle, again: a dab after it"), Field->GapStyleAt(Mid), ECSCityGapStyle::NightMarket);
	Field->PaintDab(Mid + FVector2D(3200.0, 0.0));
	Field->EndPaintStroke();
	TestEqual(TEXT("middle, again: what came after read at its end"), Field->ReadbacksForTest(), 1);
	TestEqual(TEXT("middle, again: its last dab"), Field->GapStyleAt(Mid + FVector2D(3200.0, 0.0)), ECSCityGapStyle::NightMarket);
	TestEqual(TEXT("middle, again: the copy is the CPU's"), CSCityFieldGpuTests_FieldWrong(*this, *Field, Field->GpuField(), TEXT("middle")), 0);

	// --- A prop stroke undone and redone while it is on its way.
	const FVector2D Prop(30200.0, -3400.0);
	Field->BrushChannel = ECSCityFieldChannel::PropType;
	Field->BrushPropType = 5;
	Field->BrushRadius = 8.0f;
	{
		FScopedTransaction Transaction(NSLOCTEXT("CSCityFieldGpuTests", "PropStroke", "Paint City Field"));
		Field->Modify();
		Field->PaintDab(Prop);
		Field->EndPaintStroke();
	}
	TestTrue(TEXT("props undo: still on its way when undone"), Field->IsReadbackPending());
	TestTrue(TEXT("props undo: undone"), GEditor->UndoTransaction());
	TestEqual(TEXT("props undo: the cell as before"), Field->PropTypeAt(Prop), -1);
	TestTrue(TEXT("props redo: redone"), GEditor->RedoTransaction());
	TestEqual(TEXT("props redo: the stroke's cell"), Field->PropTypeAt(Prop), 5);
	TestEqual(TEXT("props redo: on the GPU too"), CSCityFieldGpuTests_PropAt(Field->PropField(), Prop), 5.0f);

	// --- A box undone and redone, and saved, while it is on its way.
	const FVector2D Box(-30000.0, -30000.0);
	const FIntPoint BoxCell(FMath::FloorToInt32(Box.X / CSCityFieldGpuTests_Cell), FMath::FloorToInt32(Box.Y / CSCityFieldGpuTests_Cell));
	{
		FScopedTransaction Transaction(NSLOCTEXT("CSCityFieldGpuTests", "Box", "Set Building Style"));
		Field->SetBuildingStyleInBox(Box - FVector2D(1000.0), Box + FVector2D(1000.0), 11);
	}
	TestTrue(TEXT("box undo: still on its way when undone"), Field->IsReadbackPending());
	TestEqual(TEXT("box undo: not on the CPU yet"), int32(Field->FieldByteForTest(BoxCell.X, BoxCell.Y, 1)), 0);
	TestTrue(TEXT("box undo: undone"), GEditor->UndoTransaction());
	TestEqual(TEXT("box undo: the cell as before"), Field->BuildingStyleAt(Box), 0);
	TestEqual(TEXT("box undo: the copy is the CPU's"), CSCityFieldGpuTests_FieldWrong(*this, *Field, Field->GpuField(), TEXT("box undo")), 0);
	TestTrue(TEXT("box redo: redone"), GEditor->RedoTransaction());
	TestEqual(TEXT("box redo: the box's cell"), Field->BuildingStyleAt(Box), 11);
	TestEqual(TEXT("box redo: the copy is the CPU's"), CSCityFieldGpuTests_FieldWrong(*this, *Field, Field->GpuField(), TEXT("box redo")), 0);
	Field->SetBuildingStyleInBox(Box - FVector2D(1000.0), Box + FVector2D(1000.0), 12);
	TestTrue(TEXT("box save: still on its way when saved"), Field->IsReadbackPending());
	FObjectSaveContextData BoxSaveData;
	Field->PreSave(FObjectPreSaveContext(BoxSaveData));
	TestEqual(TEXT("box save: the box's cell on the CPU"), int32(Field->FieldByteForTest(BoxCell.X, BoxCell.Y, 1)), 12);
	return true;
}

#endif
