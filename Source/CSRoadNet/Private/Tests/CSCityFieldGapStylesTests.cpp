#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CoreGlobals.h"
#include "CSCityFieldActor.h"
#include "CSCityFieldGpu.h"
#include "CSCityFieldProps.h"
#include "CSCityGpuWrite.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

// The retired gap styles (CSCityFieldActor.h, CSCityFieldGapStyles.cpp): a field registering with cells as a level saved before 6b has them
// (bits 5 and 6) moves them into the prop type layer, in memory.

namespace
{
// A 4 m cell's middle (world cm).
FVector2D CSCityFieldGapStylesTests_At(int32 X, int32 Y)
{
	return FVector2D((X + 0.5) * ACSCityFieldActor::CellCm, (Y + 0.5) * ACSCityFieldActor::CellCm);
}

// A gap style as a cell kept it: Planter 1, NightMarket 2, Empty 3, in bits 5 and 6.
constexpr uint8 CSCityFieldGapStylesTests_Planter = 1 << 5;
constexpr uint8 CSCityFieldGapStylesTests_Market = 2 << 5;
constexpr uint8 CSCityFieldGapStylesTests_Empty = 3 << 5;
}

// Old cells written into a field's CPU copy (the bytes a level saved with gap styles loads with), then the field registered again, as a load
// registers it: Planter is prop type 1, NightMarket 4, Empty 0, Auto (no bits) left unset, and no density written; a type painted already
// stays; the other bits of a cell stay (a corner style); the gap bits are all cleared; a page left with nothing goes, and a page with anything
// else stays; the counts are those, the Warning logged once; the copies on the GPU are the CPU's (the field's pages, the prop types). Registered
// again, nothing moves and the counts stay. CSCity.GapStyles Mark runs on the field's world.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFieldGapStylesTest, "PCGPlugins.CSRoadNet.City.FieldGapStyles",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFieldGapStylesTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	TestEqual(TEXT("made: nothing moved"), Field->GapStylesMigrated().Total(), 0);
	// The move's Warning, once in the whole test.
	AddExpectedMessage(TEXT("its retired gap styles moved to prop types"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);

	// A prop type painted where a NightMarket cell will be: it stays.
	Field->SetPropTypeInBox(FVector2D(2050.0, 450.0), FVector2D(2350.0, 750.0), 3);
	// The first page (cells 0..15): each style, one with a corner style too, one over the painted type, one cell left Auto.
	Field->SetFieldByteForTest(1, 1, CSCityFieldGapStylesTests_Planter);
	Field->SetFieldByteForTest(2, 1, CSCityFieldGapStylesTests_Market);
	Field->SetFieldByteForTest(3, 1, CSCityFieldGapStylesTests_Empty);
	const uint8 Corner = uint8(uint8(ECSCityCornerStyle::Round) << 2);
	Field->SetFieldByteForTest(4, 1, uint8(CSCityFieldGapStylesTests_Planter | Corner));
	Field->SetFieldByteForTest(5, 1, CSCityFieldGapStylesTests_Market);
	// The third page along (cells 32..47): one Empty cell and nothing else.
	Field->SetFieldByteForTest(33, 2, CSCityFieldGapStylesTests_Empty);
	TestEqual(TEXT("old cells: two pages"), Field->NumPages, 2);
	TestEqual(TEXT("old cells: six hold a gap style"), Field->GapStyleCellsLeft(), 6);
	TestEqual(TEXT("old cells: the type painted there"), Field->PropTypeAt(CSCityFieldGapStylesTests_At(5, 1)), 3);

	// Registered again, as a load registers it.
	Field->ReregisterAllComponents();
	const ACSCityFieldActor::FGapStyleMigration First = Field->GapStylesMigrated();
	TestEqual(TEXT("moved: Planter cells"), First.Cells[0], 2);
	TestEqual(TEXT("moved: NightMarket cells"), First.Cells[1], 2);
	TestEqual(TEXT("moved: Empty cells"), First.Cells[2], 2);
	TestEqual(TEXT("moved: the type painted kept"), First.KeptTypes, 1);
	TestEqual(TEXT("moved: the page left empty dropped"), First.DroppedPages, 1);
	TestEqual(TEXT("moved: no gap style left"), Field->GapStyleCellsLeft(), 0);
	TestEqual(TEXT("moved: one page left"), Field->NumPages, 1);
	struct FWant
	{
		int32 X;
		int32 Y;
		int32 Type;
		const TCHAR* What;
	};
	const FWant Wants[] = {
		{ 1, 1, 1, TEXT("Planter: type 1") },
		{ 2, 1, 4, TEXT("NightMarket: type 4") },
		{ 3, 1, 0, TEXT("Empty: type 0, nothing") },
		{ 4, 1, 1, TEXT("Planter with a corner style: type 1") },
		{ 5, 1, 3, TEXT("NightMarket over a painted type: the painted type") },
		{ 6, 1, -1, TEXT("Auto: unset") },
		{ 33, 2, 0, TEXT("Empty on a page of its own: type 0") },
	};
	for (const FWant& Want : Wants)
	{
		TestEqual(FString::Printf(TEXT("moved: %s"), Want.What), Field->PropTypeAt(CSCityFieldGapStylesTests_At(Want.X, Want.Y)), Want.Type);
		TestEqual(FString::Printf(TEXT("moved: %s, no density written"), Want.What), Field->PropDensityAt(CSCityFieldGapStylesTests_At(Want.X, Want.Y)), -1.0f);
	}
	TestEqual(TEXT("moved: the corner style's bits stay"), int32(Field->FieldByteForTest(4, 1, 0)), int32(Corner));
	TestEqual(TEXT("moved: the corner style reads as before"), Field->CornerStyleAt(CSCityFieldGapStylesTests_At(4, 1)), ECSCityCornerStyle::Round);
	TestEqual(TEXT("moved: a Planter cell cleared"), int32(Field->FieldByteForTest(1, 1, 0)), 0);

	// The copies on the GPU: the field's pages the CPU's, byte for byte, the dropped one gone; the prop types the CPU's.
	{
		const TSharedPtr<CSCity::FFacadeFieldGpu> Copy = Field->GpuField();
		const CSCity::FFieldResident* Resident = Field->FieldResidentForTest();
		if (TestTrue(TEXT("GPU: the field's copy"), Copy.IsValid() && Resident != nullptr))
		{
			const TMap<FIntPoint, TArray<uint8>> Read = CSCity::ReadFieldForTest(*Resident, Copy);
			TestEqual(TEXT("GPU: the field's pages"), Read.Num(), Field->NumPages);
			TestFalse(TEXT("GPU: the dropped page gone"), Read.Contains(FIntPoint(2, 0)));
			int32 Wrong = 0;
			for (const TPair<FIntPoint, TArray<uint8>>& Pair : Read)
			{
				for (int32 Index = 0; Index < 3 * 256 && Index < Pair.Value.Num(); Index++)
				{
					const FIntPoint Cell = Pair.Key * 16 + FIntPoint((Index % 256) % 16, (Index % 256) / 16);
					if (Pair.Value[Index] == Field->FieldByteForTest(Cell.X, Cell.Y, Index / 256)) continue;
					if (Wrong++ < 4) AddError(FString::Printf(TEXT("GPU: cell (%d, %d) layer %d reads %d, the CPU's %d"), Cell.X, Cell.Y, Index / 256, Pair.Value[Index], Field->FieldByteForTest(Cell.X, Cell.Y, Index / 256)));
				}
			}
			TestEqual(TEXT("GPU: the field's copy is the CPU's"), Wrong, 0);
		}
		const TMap<FIntPoint, TArray<FVector4f>> Props = CSCity::ReadPropFieldForTest(Field->PropField());
		int32 Wrong = 0;
		for (const FWant& Want : Wants)
		{
			const TArray<FVector4f>* Page = Props.Find(FIntPoint(Want.X >> 4, Want.Y >> 4));
			const float Got = Page && Page->Num() == 256 ? (*Page)[(Want.Y & 15) * 16 + (Want.X & 15)].X : -1.0f;
			const float Cpu = Want.Type < 0 ? -1.0f : float(Want.Type);
			if (Got == Cpu) continue;
			if (Wrong++ < 4) AddError(FString::Printf(TEXT("GPU: %s: the prop type reads %g, the CPU's %g"), Want.What, Got, Cpu));
		}
		TestEqual(TEXT("GPU: the prop types the CPU's"), Wrong, 0);
	}

	// Registered again: nothing to move, the counts as they were.
	Field->ReregisterAllComponents();
	const ACSCityFieldActor::FGapStyleMigration Again = Field->GapStylesMigrated();
	TestTrue(TEXT("again: the counts as they were"), Again.Cells[0] == First.Cells[0] && Again.Cells[1] == First.Cells[1] && Again.Cells[2] == First.Cells[2] && Again.KeptTypes == First.KeptTypes
		&& Again.DroppedPages == First.DroppedPages);
	TestEqual(TEXT("again: one page"), Field->NumPages, 1);
	TestEqual(TEXT("again: the Planter cell's type"), Field->PropTypeAt(CSCityFieldGapStylesTests_At(1, 1)), 1);

	// The console's list and Mark, on the field's world.
	TestTrue(TEXT("CSCity.GapStyles: a command"), IConsoleManager::Get().ProcessUserConsoleInput(TEXT("CSCity.GapStyles"), *GLog, World));
	TestTrue(TEXT("CSCity.GapStyles Mark: a command"), IConsoleManager::Get().ProcessUserConsoleInput(TEXT("CSCity.GapStyles Mark"), *GLog, World));
	const UPackage* Package = Field->GetPackage();
	TestTrue(TEXT("CSCity.GapStyles Mark: the field's package dirty"), Package && Package->IsDirty());
	return true;
}

#endif
