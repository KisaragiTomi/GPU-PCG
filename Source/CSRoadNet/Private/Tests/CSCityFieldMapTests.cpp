#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFieldActor.h"
#include "CSCityFieldGpu.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"

// CityEditGpu wave 11 T (the user, 2026-12-07): the map draws no fill for the terraces, only their lines (an outline 10 cm over its higher
// side's top); the ground's mesh draws their levels. A terrace stroke's preview draws its edges alone. The other channels keep their tiles.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFieldMapTerraceLinesTest, "PCGPlugins.CSRoadNet.City.FieldMapTerraceLines",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFieldMapTerraceLinesTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Field->BrushChannel = ECSCityFieldChannel::Terrace;

	// Two boxes apart, at +2 (150 cm) and -1 (-75 cm): no tile on the map, their outlines at their tops (+10 cm) and nowhere else.
	Field->SetTerraceInBox(FVector2D(0.0, 0.0), FVector2D(3000.0, 3000.0), 150.0f);
	Field->SetTerraceInBox(FVector2D(5000.0, 0.0), FVector2D(8000.0, 3000.0), -75.0f);
	Field->EnsureCpuCopy();
	TestEqual(TEXT("painted: no tile on the map"), Field->MapTiles(), 0);
	const TArray<ACSCityFieldActor::FMapLine> Lines = Field->MapLinesForTest();
	TestEqual(TEXT("painted: the map's lines are the outlines'"), Lines.Num(), Field->BuildMapLines().Num());
	int32 High = 0;
	int32 Low = 0;
	int32 Other = 0;
	for (const ACSCityFieldActor::FMapLine& Line : Lines)
	{
		if (FMath::IsNearlyEqual(Line.A.Z, 160.0) && FMath::IsNearlyEqual(Line.B.Z, 160.0)) High++;
		else if (FMath::IsNearlyEqual(Line.A.Z, -65.0) && FMath::IsNearlyEqual(Line.B.Z, -65.0)) Low++;
		else Other++;
	}
	TestTrue(FString::Printf(TEXT("painted: the +2 box's outline 10 cm over its top (%d lines)"), High), High >= 4);
	TestTrue(FString::Printf(TEXT("painted: the -1 box's outline 10 cm over its top (%d lines)"), Low), Low >= 4);
	TestEqual(TEXT("painted: no line at any other height"), Other, 0);

	// A stroke on the +2 box (one level up from where it starts): its preview draws the edges of what it paints and no fills.
	Field->BrushRadius = 3.0f;
	Field->BrushTerraceLevels = 1;
	Field->BeginTerraceStroke(FVector(1500.0, 1500.0, 0.0));
	Field->PaintDab(FVector2D(1500.0, 1500.0));
	Field->UpdateMapPreview();
	TestTrue(TEXT("stroke: its pages"), Field->MapPreviewPagesForTest().Num() > 0);
	TestTrue(TEXT("stroke: edges"), CSCity::ReadMapPreviewForTest(Field->MapPreviewForTest(), true).Num() > 0);
	TestEqual(TEXT("stroke: no fills"), CSCity::ReadMapPreviewForTest(Field->MapPreviewForTest(), false).Num(), 0);
	TestEqual(TEXT("stroke: still no tile on the map"), Field->MapTiles(), 0);
	Field->EndPaintStroke();
	Field->EnsureCpuCopy();

	// Another channel keeps its tiles; the terraces' map, back on, has its lines and still no tile.
	Field->BrushChannel = ECSCityFieldChannel::Overhang;
	Field->BrushOverhang = ECSCityOverhangField::Always;
	Field->BrushRadius = 12.0f;
	Field->PaintDab(FVector2D(1500.0, 1500.0));
	Field->EndPaintStroke();
	TestTrue(TEXT("overhang: its tiles on its map"), Field->MapTiles() > 0);
	Field->BrushChannel = ECSCityFieldChannel::Terrace;
	TestEqual(TEXT("terraces again: no tile"), Field->MapTiles(), 0);
	TestTrue(TEXT("terraces again: their lines"), Field->MapLinesForTest().Num() > 0);
	return true;
}

#endif
