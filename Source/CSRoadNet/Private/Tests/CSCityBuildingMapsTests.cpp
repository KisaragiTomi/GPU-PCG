// CityEditGpu wave 8 L8: the field's four building maps (CSCityFieldBuildingMaps.h): a word a 4 m cell, a byte a map, painted and boxed on the GPU,
// the CPU's copy following by readback; each map's byte its own; undone, redone and saved as the field's other layers; the map's preview of a
// stroke drawn from the pages in the map's own colours.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/BoxComponent.h"
#include "CSCityFieldActor.h"
#include "CSCityFieldBuildingMaps.h"
#include "CSCityFieldGpu.h"
#include "Editor.h"
#include "Engine/World.h"
#include "ScopedTransaction.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/ObjectSaveContext.h"

namespace
{
using namespace CSCity;

constexpr double CSCityBuildingMapsTests_Cell = ACSCityFieldActor::CellCm;

FIntPoint CSCityBuildingMapsTests_CellOf(const FVector2D& World)
{
	return FIntPoint(FMath::FloorToInt32(World.X / CSCityBuildingMapsTests_Cell), FMath::FloorToInt32(World.Y / CSCityBuildingMapsTests_Cell));
}

uint8 CSCityBuildingMapsTests_Byte(const ACSCityFieldActor& Field, const FVector2D& World, EBuildingMap Map)
{
	const FIntPoint Cell = CSCityBuildingMapsTests_CellOf(World);
	return uint8((Field.BuildingCellForTest(Cell.X, Cell.Y) >> (8u * uint32(Map))) & 0xFFu);
}

// The copy on the GPU read back against the CPU's copy, every cell of every page: how many words differ (a page the GPU has that the CPU has not,
// or the other way round, counts as one more), the first few told.
int32 CSCityBuildingMapsTests_CopyWrong(FAutomationTestBase& Test, const ACSCityFieldActor& Field, const FString& What)
{
	const TMap<FIntPoint, TArray<uint32>> Read = ReadBuildingMapsForTest(Field.GpuBuildingMaps());
	int32 Count = Read.Num() == Field.NumBuildingPages ? 0 : 1;
	if (Count > 0) Test.AddError(FString::Printf(TEXT("%s: %d pages on the GPU, %d on the CPU"), *What, Read.Num(), Field.NumBuildingPages));
	for (const TPair<FIntPoint, TArray<uint32>>& Pair : Read)
	{
		for (int32 Index = 0; Index < BuildingPageWords; Index++)
		{
			const FIntPoint Cell = Pair.Key * BuildingPageCells + FIntPoint(Index % BuildingPageCells, Index / BuildingPageCells);
			const uint32 Want = Field.BuildingCellForTest(Cell.X, Cell.Y);
			if (Pair.Value[Index] == Want) continue;
			if (Count++ < 4) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) reads %08x on the GPU, %08x on the CPU"), *What, Cell.X, Cell.Y, Pair.Value[Index], Want));
		}
	}
	return Count;
}

TArray<FString> CSCityBuildingMapsTests_Fills(const TArray<FMapPreviewQuad>& Quads)
{
	TArray<FString> Out;
	for (const FMapPreviewQuad& Quad : Quads) Out.Add(FString::Printf(TEXT("%lld,%lld,%lld,%lld,%08x"), FMath::RoundToInt64(Quad.Min.X), FMath::RoundToInt64(Quad.Min.Y), FMath::RoundToInt64(Quad.Max.X), FMath::RoundToInt64(Quad.Max.Y), Quad.Color.DWColor()));
	Out.Sort();
	return Out;
}

// The map's own tiles over the pages (BuildMap of the CPU's copy, caught up first), as the preview should draw them.
TArray<FString> CSCityBuildingMapsTests_Tiles(const ACSCityFieldActor& Field, const TArray<FIntPoint>& Pages)
{
	Field.EnsureCpuCopy();
	TArray<FString> Out;
	for (const ACSCityFieldActor::FMapTile& Tile : Field.BuildMap())
	{
		const FIntPoint Page(FMath::FloorToInt32(Tile.Box.GetCenter().X / MapPreviewPageCm), FMath::FloorToInt32(Tile.Box.GetCenter().Y / MapPreviewPageCm));
		if (!Pages.Contains(Page)) continue;
		Out.Add(FString::Printf(TEXT("%lld,%lld,%lld,%lld,%08x"), FMath::RoundToInt64(Tile.Box.Min.X), FMath::RoundToInt64(Tile.Box.Min.Y), FMath::RoundToInt64(Tile.Box.Max.X), FMath::RoundToInt64(Tile.Box.Max.Y), Tile.Color.DWColor()));
	}
	Out.Sort();
	return Out;
}
}

// The four maps' values as their bytes, and back; each box writes its map's byte only; a dab writes the cells within the radius (a 32-bit
// cell's mask was 0 before CityEditGpu wave 8 L8, and a dab wrote none); taking a map off leaves the others; Erase Box takes every map off and
// the pages go; the copy on the GPU is the CPU's throughout; undo, redo and a save while a stroke is on its way.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityBuildingMapsBrushTest, "PCGPlugins.CSRoadNet.City.BuildingMapsBrush",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityBuildingMapsBrushTest::RunTest(const FString& Parameters)
{
	// The bytes.
	TestEqual(TEXT("density 60 %"), int32(BuildingMapByte(EBuildingMap::Density, 60.0)), 60);
	TestEqual(TEXT("density over 100 %"), int32(BuildingMapByte(EBuildingMap::Density, 250.0)), 100);
	TestEqual(TEXT("density 0.3 %: the least painted"), int32(BuildingMapByte(EBuildingMap::Density, 0.3)), 1);
	TestEqual(TEXT("density 0: taken off"), int32(BuildingMapByte(EBuildingMap::Density, 0.0)), 0);
	TestEqual(TEXT("size 300 m"), int32(BuildingMapByte(EBuildingMap::Size, 300.0)), 255);
	TestEqual(TEXT("storeys 12"), int32(BuildingMapByte(EBuildingMap::Storeys, 12.0)), 12);
	TestEqual(TEXT("facing 0 degrees"), int32(BuildingMapByte(EBuildingMap::Facing, 0.0)), 1);
	TestEqual(TEXT("facing 360 degrees: as 0"), int32(BuildingMapByte(EBuildingMap::Facing, 360.0)), 1);
	TestEqual(TEXT("facing 90 degrees"), int32(BuildingMapByte(EBuildingMap::Facing, 90.0)), 65);
	TestEqual(TEXT("facing -90 degrees: taken off"), int32(BuildingMapByte(EBuildingMap::Facing, -90.0)), 0);
	TestTrue(TEXT("facing back within a step"), FMath::Abs(BuildingMapValue(EBuildingMap::Facing, 65) - 90.0) < 360.0 / 255.0);

	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;

	// --- Boxes: density then size over the same cells, then storeys and facing over part of them.
	const FVector2D Min(1000.0, 1000.0);
	const FVector2D Max(9000.0, 5000.0);
	const FVector2D Inside(5000.0, 3000.0);
	const FVector2D Corner(8500.0, 4500.0);
	Field->SetBuildingDensityInBox(Min, Max, 40.0f);
	Field->SetBuildingSizeInBox(Min, Max, 30.0f);
	Field->SetBuildingStoreysInBox(Min, FVector2D(5200.0, 5000.0), 9);
	Field->SetBuildingFacingInBox(Min, FVector2D(5200.0, 5000.0), 180.0f);
	Field->EnsureCpuCopy();
	TestEqual(TEXT("box: density"), int32(CSCityBuildingMapsTests_Byte(*Field, Inside, EBuildingMap::Density)), 40);
	TestEqual(TEXT("box: size kept beside density"), int32(CSCityBuildingMapsTests_Byte(*Field, Inside, EBuildingMap::Size)), 30);
	TestEqual(TEXT("box: storeys"), int32(CSCityBuildingMapsTests_Byte(*Field, Inside, EBuildingMap::Storeys)), 9);
	TestEqual(TEXT("box: facing"), int32(CSCityBuildingMapsTests_Byte(*Field, Inside, EBuildingMap::Facing)), int32(BuildingMapByte(EBuildingMap::Facing, 180.0)));
	TestEqual(TEXT("box: no storeys past its box"), int32(CSCityBuildingMapsTests_Byte(*Field, Corner, EBuildingMap::Storeys)), 0);
	TestEqual(TEXT("box: density past the storeys' box"), int32(CSCityBuildingMapsTests_Byte(*Field, Corner, EBuildingMap::Density)), 40);
	TestTrue(TEXT("box: pages"), Field->NumBuildingPages >= 2);
	TestEqual(TEXT("box: the copy on the GPU is the CPU's"), CSCityBuildingMapsTests_CopyWrong(*this, *Field, TEXT("box")), 0);

	// --- Taking density off leaves size, storeys and facing.
	Field->SetBuildingDensityInBox(Min, Max, 0.0f);
	Field->EnsureCpuCopy();
	TestEqual(TEXT("off: density gone"), int32(CSCityBuildingMapsTests_Byte(*Field, Inside, EBuildingMap::Density)), 0);
	TestEqual(TEXT("off: size kept"), int32(CSCityBuildingMapsTests_Byte(*Field, Inside, EBuildingMap::Size)), 30);
	TestEqual(TEXT("off: storeys kept"), int32(CSCityBuildingMapsTests_Byte(*Field, Inside, EBuildingMap::Storeys)), 9);

	// --- A dab: the cells whose middles are within the radius, only its map's byte.
	const FVector2D At(-12000.0, 7000.0);
	Field->BrushChannel = ECSCityFieldChannel::BuildingStoreys;
	Field->BrushBuildingStoreys = 7;
	Field->BrushRadius = 6.0f;
	Field->PaintDab(At);
	Field->EndPaintStroke();
	Field->EnsureCpuCopy();
	TestEqual(TEXT("dab: storeys under it"), int32(CSCityBuildingMapsTests_Byte(*Field, At, EBuildingMap::Storeys)), 7);
	TestEqual(TEXT("dab: nothing in another map"), int32(CSCityBuildingMapsTests_Byte(*Field, At, EBuildingMap::Size)), 0);
	TestEqual(TEXT("dab: none past its radius"), int32(CSCityBuildingMapsTests_Byte(*Field, At + FVector2D(1200.0, 0.0), EBuildingMap::Storeys)), 0);
	TestEqual(TEXT("dab: the copy on the GPU is the CPU's"), CSCityBuildingMapsTests_CopyWrong(*this, *Field, TEXT("dab")), 0);

	// --- Erase Box: every map off the box's cells, and the pages it emptied go.
	const int32 PagesBefore = Field->NumBuildingPages;
	Field->SetActorLocation(FVector(-12000.0, 7000.0, 0.0));
	Field->Brush->SetBoxExtent(FVector(3000.0, 3000.0, 1000.0));
	Field->EraseBox();
	Field->EnsureCpuCopy();
	TestEqual(TEXT("erase: storeys gone"), int32(CSCityBuildingMapsTests_Byte(*Field, At, EBuildingMap::Storeys)), 0);
	TestTrue(FString::Printf(TEXT("erase: its pages gone (%d, were %d)"), Field->NumBuildingPages, PagesBefore), Field->NumBuildingPages < PagesBefore);
	TestEqual(TEXT("erase: the copy on the GPU is the CPU's"), CSCityBuildingMapsTests_CopyWrong(*this, *Field, TEXT("erase")), 0);

	if (!GEditor)
	{
		AddWarning(TEXT("No editor: undo, redo and save not tried."));
		return true;
	}

	// --- Undo and redo of a stroke, while what it wrote is still on its way.
	const FVector2D Here(20000.0, -9000.0);
	Field->BrushChannel = ECSCityFieldChannel::BuildingFacing;
	Field->BrushBuildingFacing = 270.0f;
	{
		FScopedTransaction Transaction(NSLOCTEXT("CSCityBuildingMapsTests", "Stroke", "Paint City Field"));
		Field->Modify();
		Field->PaintDab(Here);
		Field->EndPaintStroke();
	}
	TestTrue(TEXT("undo: still on its way when undone"), Field->IsReadbackPending());
	TestTrue(TEXT("undo: undone"), GEditor->UndoTransaction());
	TestEqual(TEXT("undo: the cell as before"), int32(CSCityBuildingMapsTests_Byte(*Field, Here, EBuildingMap::Facing)), 0);
	TestEqual(TEXT("undo: the copy on the GPU is the CPU's"), CSCityBuildingMapsTests_CopyWrong(*this, *Field, TEXT("undo")), 0);
	TestTrue(TEXT("redo: redone"), GEditor->RedoTransaction());
	TestEqual(TEXT("redo: the stroke's cell"), int32(CSCityBuildingMapsTests_Byte(*Field, Here, EBuildingMap::Facing)), int32(BuildingMapByte(EBuildingMap::Facing, 270.0)));
	TestEqual(TEXT("redo: the copy on the GPU is the CPU's"), CSCityBuildingMapsTests_CopyWrong(*this, *Field, TEXT("redo")), 0);

	// --- A save while a box's cells are on their way: they are what is saved.
	const FVector2D There(-30000.0, -30000.0);
	Field->SetBuildingSizeInBox(There - FVector2D(1000.0), There + FVector2D(1000.0), 44.0f);
	TestTrue(TEXT("save: still on its way when saved"), Field->IsReadbackPending());
	FObjectSaveContextData SaveData;
	Field->PreSave(FObjectPreSaveContext(SaveData));
	TestFalse(TEXT("save: nothing left on its way"), Field->IsReadbackPending());
	TestEqual(TEXT("save: the box's cell on the CPU"), int32(CSCityBuildingMapsTests_Byte(*Field, There, EBuildingMap::Size)), 44);
	return true;
}

// The map's preview of a stroke on a building map: its pages' fills are the map's own tiles of them, run for run, in the map's colours; no
// edges; after its end, the map's tiles of the map the brush paints, from the CPU's copy.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityBuildingMapsPreviewTest, "PCGPlugins.CSRoadNet.City.BuildingMapsPreview",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityBuildingMapsPreviewTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	// Something of another map already there, which the density preview does not show.
	Field->SetBuildingSizeInBox(FVector2D(6000.0, 6000.0), FVector2D(7000.0, 7000.0), 20.0f);
	Field->EnsureCpuCopy();
	Field->BrushChannel = ECSCityFieldChannel::BuildingDensity;
	Field->BrushBuildingDensity = 75;
	Field->BrushRadius = 9.0f;
	Field->PaintDab(FVector2D(6300.0, 6500.0));
	Field->UpdateMapPreview();
	const TArray<FIntPoint> Pages = Field->MapPreviewPagesForTest();
	TestTrue(FString::Printf(TEXT("preview: the stroke's pages (%d)"), Pages.Num()), Pages.Num() >= 2);
	const TArray<FString> Fills = CSCityBuildingMapsTests_Fills(ReadMapPreviewForTest(Field->MapPreviewForTest(), false));
	TestTrue(TEXT("preview: fills"), Fills.Num() > 0);
	const TArray<FString> Tiles = CSCityBuildingMapsTests_Tiles(*Field, Pages);
	TestEqual(TEXT("preview: as many runs as the map's own tiles"), Fills.Num(), Tiles.Num());
	int32 Differ = 0;
	for (const FString& One : Tiles) Differ += Fills.Contains(One) ? 0 : 1;
	TestEqual(TEXT("preview: the map's own tiles of its pages, in its colours"), Differ, 0);
	TestEqual(TEXT("preview: no edges"), ReadMapPreviewForTest(Field->MapPreviewForTest(), true).Num(), 0);
	Field->EndPaintStroke();
	Field->EnsureCpuCopy();
	TestTrue(TEXT("end: the map draws the density"), Field->MapTiles() > 0);
	return true;
}

#endif
