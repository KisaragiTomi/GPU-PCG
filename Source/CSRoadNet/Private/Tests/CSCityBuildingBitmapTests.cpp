// CityBitmapLayout step 3: the field's building bitmap (CSCityFieldBuildingBitmap.h): a byte a 1 m cell, drawn and boxed on the GPU, the CPU's
// copy following by readback; apart from the four building maps; undone, redone and saved as the field's other layers; the map's preview of a
// stroke drawn from the pages, cell for cell what the map then draws from the CPU's copy, whose rows of the same run make one tile.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/BoxComponent.h"
#include "CSCityFieldActor.h"
#include "CSCityFieldBuildingBitmap.h"
#include "CSCityFieldGpu.h"
#include "Editor.h"
#include "Engine/World.h"
#include "ScopedTransaction.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/ObjectSaveContext.h"

namespace
{
using namespace CSCity;

// The middle of a 1 m cell (world cm).
FVector2D CSCityBuildingBitmapTests_Middle(int32 X, int32 Y)
{
	return FVector2D((double(X) + 0.5) * BitmapCellCm, (double(Y) + 0.5) * BitmapCellCm);
}

// The copy on the GPU read back against the CPU's copy, every cell of every page: how many differ (a page the GPU has that the CPU has not, or
// the other way round, counts as one more), the first few told.
int32 CSCityBuildingBitmapTests_CopyWrong(FAutomationTestBase& Test, const ACSCityFieldActor& Field, const FString& What)
{
	const TMap<FIntPoint, TArray<uint8>> Read = Field.BitmapOnGpuForTest();
	int32 Count = Read.Num() == Field.NumBitmapPages ? 0 : 1;
	if (Count > 0) Test.AddError(FString::Printf(TEXT("%s: %d pages on the GPU, %d on the CPU"), *What, Read.Num(), Field.NumBitmapPages));
	for (const TPair<FIntPoint, TArray<uint8>>& Pair : Read)
	{
		for (int32 Index = 0; Index < BitmapPageBytes; Index++)
		{
			const FIntPoint Cell = Pair.Key * BitmapPageCells + FIntPoint(Index % BitmapPageCells, Index / BitmapPageCells);
			const int32 Want = Field.BuildingBitmapAt(CSCityBuildingBitmapTests_Middle(Cell.X, Cell.Y));
			const int32 Got = BuildingBitmapValue(Pair.Value[Index]);
			if (Got == Want) continue;
			if (Count++ < 4) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) reads %d on the GPU, %d on the CPU"), *What, Cell.X, Cell.Y, Got, Want));
		}
	}
	return Count;
}

// A quad of the preview or a tile of the map as the colour of each 1 m cell it covers, on the pages given; a cell covered before counted.
void CSCityBuildingBitmapTests_Cover(const FBox2D& Box, const FColor& Color, const TArray<FIntPoint>& Pages, TMap<FIntPoint, uint32>& Out, int32& Twice)
{
	const FIntPoint First(FMath::RoundToInt32(Box.Min.X / BitmapCellCm), FMath::RoundToInt32(Box.Min.Y / BitmapCellCm));
	const FIntPoint Last(FMath::RoundToInt32(Box.Max.X / BitmapCellCm), FMath::RoundToInt32(Box.Max.Y / BitmapCellCm));
	for (int32 Y = First.Y; Y < Last.Y; Y++)
	{
		for (int32 X = First.X; X < Last.X; X++)
		{
			if (!Pages.Contains(FIntPoint(X >> 6, Y >> 6))) continue;
			if (Out.Contains(FIntPoint(X, Y))) Twice++;
			Out.Add(FIntPoint(X, Y), Color.DWColor());
		}
	}
}
}

// A value as its byte, and back; a box writes the 1 m cells its corners are in and all between, none of the four building maps; no-build and
// taking off; a dab writes the cells whose middles are within its radius, and a stroke of the editor's Shift no-build; none of them tells what
// stands there; Erase Box takes it off and the pages it emptied go; the copy on the GPU is the CPU's throughout; undo, redo and a save while a
// stroke is on its way.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityBuildingBitmapBrushTest, "PCGPlugins.CSRoadNet.City.BuildingBitmapBrush",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityBuildingBitmapBrushTest::RunTest(const FString& Parameters)
{
	// The bytes.
	TestEqual(TEXT("12 storeys"), int32(BuildingBitmapByte(12.0)), 12);
	TestEqual(TEXT("300 storeys: the most"), int32(BuildingBitmapByte(300.0)), int32(BitmapMostStoreys));
	TestEqual(TEXT("0.3 storeys: the least drawn"), int32(BuildingBitmapByte(0.3)), 1);
	TestEqual(TEXT("0: taken off"), int32(BuildingBitmapByte(0.0)), 0);
	TestEqual(TEXT("below 0: no-build"), int32(BuildingBitmapByte(-1.0)), int32(BitmapNoBuild));
	TestEqual(TEXT("no-build back"), BuildingBitmapValue(BitmapNoBuild), -1);
	TestEqual(TEXT("storeys back"), BuildingBitmapValue(12), 12);

	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;

	// Nothing reads the bitmap yet: none of the boxes and strokes below tells what stands there (Changed), up to Erase Box, which takes every
	// layer off.
	const uint32 Changes = Field->ChangesForTest();

	// --- A box: its edges to the metre, two pages, nothing in the four building maps.
	Field->SetBuildingBitmapInBox(FVector2D(1020.0, 1020.0), FVector2D(8990.0, 4990.0), 9);
	TestEqual(TEXT("box: inside"), Field->BuildingBitmapAt(FVector2D(5000.0, 3000.0)), 9);
	TestEqual(TEXT("box: its first cell"), Field->BuildingBitmapAt(CSCityBuildingBitmapTests_Middle(10, 10)), 9);
	TestEqual(TEXT("box: its last cell"), Field->BuildingBitmapAt(CSCityBuildingBitmapTests_Middle(89, 49)), 9);
	TestEqual(TEXT("box: none a metre before it"), Field->BuildingBitmapAt(CSCityBuildingBitmapTests_Middle(9, 30)), 0);
	TestEqual(TEXT("box: none a metre past it"), Field->BuildingBitmapAt(CSCityBuildingBitmapTests_Middle(90, 30)), 0);
	TestEqual(TEXT("box: none a metre above it"), Field->BuildingBitmapAt(CSCityBuildingBitmapTests_Middle(30, 50)), 0);
	TestEqual(TEXT("box: its pages"), Field->NumBitmapPages, 2);
	TestEqual(TEXT("box: no building map painted"), Field->NumBuildingPages, 0);
	TestEqual(TEXT("box: the copy on the GPU is the CPU's"), CSCityBuildingBitmapTests_CopyWrong(*this, *Field, TEXT("box")), 0);
	TestTrue(TEXT("box: its pool in the GPU's bytes"), Field->GpuBytes() >= Field->NumBitmapPages * BitmapPageBytes);

	// --- No-build over part of it, then taken off there.
	Field->SetBuildingBitmapInBox(FVector2D(2000.0, 2000.0), FVector2D(2950.0, 2950.0), -1);
	TestEqual(TEXT("no-build"), Field->BuildingBitmapAt(FVector2D(2500.0, 2500.0)), -1);
	TestEqual(TEXT("no-build: the storeys beside it kept"), Field->BuildingBitmapAt(FVector2D(3050.0, 2500.0)), 9);
	Field->SetBuildingBitmapInBox(FVector2D(2000.0, 2000.0), FVector2D(2950.0, 2950.0), 0);
	TestEqual(TEXT("taken off"), Field->BuildingBitmapAt(FVector2D(2500.0, 2500.0)), 0);
	TestEqual(TEXT("taken off: the storeys beside it kept"), Field->BuildingBitmapAt(FVector2D(3050.0, 2500.0)), 9);

	// --- A dab: the cells whose middles are within the radius (one 6 m off on it), then a stroke of no-build as the editor's Shift paints it.
	const FVector2D At = CSCityBuildingBitmapTests_Middle(-121, 70);
	Field->BrushChannel = ECSCityFieldChannel::BuildingBitmap;
	Field->BrushBuildingBitmap = 7;
	Field->BrushRadius = 6.0f;
	Field->PaintDab(At);
	Field->EndPaintStroke();
	TestEqual(TEXT("dab: under it"), Field->BuildingBitmapAt(At), 7);
	TestEqual(TEXT("dab: a cell 5 m off"), Field->BuildingBitmapAt(At + FVector2D(500.0, 0.0)), 7);
	TestEqual(TEXT("dab: a cell 6 m off, on its radius"), Field->BuildingBitmapAt(At + FVector2D(0.0, -600.0)), 7);
	TestEqual(TEXT("dab: none 7 m off"), Field->BuildingBitmapAt(At + FVector2D(700.0, 0.0)), 0);
	TestEqual(TEXT("dab: none diagonally past its radius"), Field->BuildingBitmapAt(At + FVector2D(500.0, 500.0)), 0);
	TestEqual(TEXT("dab: no building map painted"), Field->NumBuildingPages, 0);
	TestEqual(TEXT("dab: the copy on the GPU is the CPU's"), CSCityBuildingBitmapTests_CopyWrong(*this, *Field, TEXT("dab")), 0);
	Field->BrushBuildingBitmap = -1;
	Field->PaintDab(At);
	Field->EndPaintStroke();
	Field->BrushBuildingBitmap = 7;
	TestEqual(TEXT("no-build stroke"), Field->BuildingBitmapAt(At), -1);
	TestEqual(TEXT("nothing told of the boxes and strokes"), Field->ChangesForTest(), Changes);

	// --- Erase Box: the bitmap off its cells too, and the pages it emptied go.
	const int32 PagesBefore = Field->NumBitmapPages;
	Field->SetActorLocation(FVector(At, 0.0));
	Field->Brush->SetBoxExtent(FVector(1000.0, 1000.0, 1000.0));
	Field->EraseBox();
	TestEqual(TEXT("erase: gone"), Field->BuildingBitmapAt(At), 0);
	TestEqual(TEXT("erase: the page it emptied gone"), Field->NumBitmapPages, PagesBefore - 1);
	TestEqual(TEXT("erase: the box far off kept"), Field->BuildingBitmapAt(FVector2D(5000.0, 3000.0)), 9);
	TestEqual(TEXT("erase: the copy on the GPU is the CPU's"), CSCityBuildingBitmapTests_CopyWrong(*this, *Field, TEXT("erase")), 0);

	if (!GEditor)
	{
		AddWarning(TEXT("No editor: undo, redo and save not tried."));
		return true;
	}

	// --- Undo and redo of a stroke, while what it wrote is still on its way.
	const FVector2D Here = CSCityBuildingBitmapTests_Middle(200, -90);
	Field->BrushBuildingBitmap = 30;
	{
		FScopedTransaction Transaction(NSLOCTEXT("CSCityBuildingBitmapTests", "Stroke", "Paint City Field"));
		Field->Modify();
		Field->PaintDab(Here);
		Field->EndPaintStroke();
	}
	TestTrue(TEXT("undo: still on its way when undone"), Field->IsReadbackPending());
	TestTrue(TEXT("undo: undone"), GEditor->UndoTransaction());
	TestEqual(TEXT("undo: the cell as before"), Field->BuildingBitmapAt(Here), 0);
	TestEqual(TEXT("undo: the copy on the GPU is the CPU's"), CSCityBuildingBitmapTests_CopyWrong(*this, *Field, TEXT("undo")), 0);
	TestTrue(TEXT("redo: redone"), GEditor->RedoTransaction());
	TestEqual(TEXT("redo: the stroke's cell"), Field->BuildingBitmapAt(Here), 30);
	TestEqual(TEXT("redo: the copy on the GPU is the CPU's"), CSCityBuildingBitmapTests_CopyWrong(*this, *Field, TEXT("redo")), 0);

	// --- A save while a box's cells are on their way: they are what is saved.
	const FVector2D There = CSCityBuildingBitmapTests_Middle(-300, -300);
	Field->SetBuildingBitmapInBox(There - FVector2D(1000.0), There + FVector2D(1000.0), 44);
	TestTrue(TEXT("save: still on its way when saved"), Field->IsReadbackPending());
	FObjectSaveContextData SaveData;
	Field->PreSave(FObjectPreSaveContext(SaveData));
	TestFalse(TEXT("save: nothing left on its way"), Field->IsReadbackPending());
	TestEqual(TEXT("save: the box's cell on the CPU"), Field->BuildingBitmapAt(There), 44);
	return true;
}

// The map's preview of a stroke on the building bitmap: its pages' fills cover each cell in the colour the map's own tiles then give it, a cell
// once; no edges; after its end, the map's tiles of the bitmap, a box drawn alone on its page one tile.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityBuildingBitmapPreviewTest, "PCGPlugins.CSRoadNet.City.BuildingBitmapPreview",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityBuildingBitmapPreviewTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	// Something drawn there already, no-build, which the preview shows beside the stroke.
	Field->SetBuildingBitmapInBox(FVector2D(6000.0, 6000.0), FVector2D(6990.0, 6990.0), -1);
	Field->EnsureCpuCopy();
	Field->BrushChannel = ECSCityFieldChannel::BuildingBitmap;
	Field->BrushBuildingBitmap = 15;
	Field->BrushRadius = 9.0f;
	Field->PaintDab(FVector2D(6300.0, 6500.0));
	Field->UpdateMapPreview();
	const TArray<FIntPoint> Pages = Field->MapPreviewPagesForTest();
	TestTrue(FString::Printf(TEXT("preview: the stroke's pages (%d)"), Pages.Num()), Pages.Num() >= 2);
	TMap<FIntPoint, uint32> Shown;
	int32 ShownTwice = 0;
	for (const FMapPreviewQuad& Quad : ReadMapPreviewForTest(Field->MapPreviewForTest(), false)) CSCityBuildingBitmapTests_Cover(FBox2D(Quad.Min, Quad.Max), Quad.Color, Pages, Shown, ShownTwice);
	TestTrue(TEXT("preview: fills"), Shown.Num() > 0);
	TestEqual(TEXT("preview: no cell filled twice"), ShownTwice, 0);
	// The map's own tiles of the same pages, from the CPU's copy caught up with the stroke so far.
	Field->EnsureCpuCopy();
	TMap<FIntPoint, uint32> Drawn;
	int32 DrawnTwice = 0;
	for (const ACSCityFieldActor::FMapTile& Tile : Field->BuildMap()) CSCityBuildingBitmapTests_Cover(Tile.Box, Tile.Color, Pages, Drawn, DrawnTwice);
	TestEqual(TEXT("map: no cell drawn twice"), DrawnTwice, 0);
	TestEqual(TEXT("preview: as many cells as the map's own tiles"), Shown.Num(), Drawn.Num());
	int32 Differ = 0;
	for (const TPair<FIntPoint, uint32>& Pair : Drawn)
	{
		const uint32* Color = Shown.Find(Pair.Key);
		Differ += Color && *Color == Pair.Value ? 0 : 1;
	}
	TestEqual(TEXT("preview: the map's own colours, cell for cell"), Differ, 0);
	TestEqual(TEXT("preview: no edges"), ReadMapPreviewForTest(Field->MapPreviewForTest(), true).Num(), 0);
	Field->EndPaintStroke();
	TestTrue(TEXT("end: the map draws the bitmap"), Field->MapTiles() > 0);

	// --- A box of 20 by 10 m alone on its page: its rows one tile.
	const FBox2D Drawing(FVector2D(-25000.0, -25000.0), FVector2D(-23000.0, -24000.0));
	Field->SetBuildingBitmapInBox(Drawing.Min, Drawing.Max - FVector2D(10.0), 6);
	Field->EnsureCpuCopy();
	int32 OnPage = 0;
	int32 Whole = 0;
	for (const ACSCityFieldActor::FMapTile& Tile : Field->BuildMap())
	{
		if (Tile.Box.Max.X > -19200.0 || Tile.Box.Max.Y > -19200.0) continue;
		OnPage++;
		Whole += Tile.Box.Min.Equals(Drawing.Min) && Tile.Box.Max.Equals(Drawing.Max) ? 1 : 0;
	}
	TestEqual(TEXT("map: the box's tiles"), OnPage, 1);
	TestEqual(TEXT("map: one tile, the box"), Whole, 1);
	return true;
}

#endif
