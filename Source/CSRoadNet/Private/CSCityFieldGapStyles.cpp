// The field's retired gap styles (the rules are at the top of CSCityFieldActor.h): bits 5 and 6 of a 4 m cell, moved into the prop type layer
// when the field registers, and the console's CSCity.GapStyles, which lists what moved and has the fields that moved saved so.
#include "CSCityFieldActor.h"

#include "CSCityFieldGpu.h"
#include "CSCityFieldProps.h"
#include "CSRoadNet.h"
#include "Engine/Level.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "HAL/IConsoleManager.h"
#include "UObject/Package.h"

namespace
{
// The bits a cell's gap style was kept in: Auto 0, Planter 1, NightMarket 2, Empty 3.
constexpr uint8 CSCityFieldGapStyles_Mask = 3 << 5;
constexpr int32 CSCityFieldGapStyles_PageCells = 16;
// The prop type each style that has bits becomes (Planter, NightMarket, Empty): the user's ruling of 2026-11-30. Empty is type 0, nothing,
// so that it stays clear whatever the prop set's AutoType says.
constexpr float CSCityFieldGapStyles_Types[3] = { 1.0f, 4.0f, 0.0f };
const TCHAR* const CSCityFieldGapStyles_Names[3] = { TEXT("Planter"), TEXT("NightMarket"), TEXT("Empty") };

// The cell's page and its place in the page (the field's and the prop layers' alike, CSCityGroundProps.h).
FIntPoint CSCityFieldGapStyles_Page(int32 CellX, int32 CellY)
{
	return FIntPoint(CellX >> 4, CellY >> 4);
}

int32 CSCityFieldGapStyles_Index(int32 CellX, int32 CellY)
{
	return (CellY & 15) * CSCityFieldGapStyles_PageCells + (CellX & 15);
}

// Whether a page of the field holds nothing in any of its layers.
bool CSCityFieldGapStyles_Empty(const FCSCityFieldPage& Page)
{
	for (const uint8 Cell : Page.Cells) if (Cell != 0) return false;
	for (const int8 Height : Page.Heights) if (Height != 0) return false;
	for (const uint8 Style : Page.Styles) if (Style != 0) return false;
	return true;
}

// CSCity.GapStyles [Mark]: each field of the world, what moved when it registered and what is left; with Mark, those that moved dirtied.
void CSCityFieldGapStyles_Command(const TArray<FString>& Args, UWorld* InWorld)
{
	UWorld* World = InWorld ? InWorld : GWorld.GetReference();
	const bool bMark = Args.Num() > 0 && Args[0].Equals(TEXT("Mark"), ESearchCase::IgnoreCase);
	if (!World)
	{
		UE_LOG(LogCSRoadNet, Display, TEXT("CSCity.GapStyles: no world"));
		return;
	}
	int32 Fields = 0;
	int32 Marked = 0;
	for (ACSCityFieldActor* Field : TActorRange<ACSCityFieldActor>(World))
	{
		if (!IsValid(Field)) continue;
		Fields++;
		const ACSCityFieldActor::FGapStyleMigration& Moved = Field->GapStylesMigrated();
		const ULevel* Level = Field->GetLevel();
		UPackage* Package = Field->GetPackage();
		if (bMark && Moved.Total() > 0)
		{
			Field->Modify();
			Field->MarkPackageDirty();
			Marked++;
		}
		UE_LOG(LogCSRoadNet, Display, TEXT("CSCity.GapStyles %s, level %s: moved when it registered %d %s cells to type 1, %d %s to 4, %d %s to 0, %d kept the type painted there, %d pages dropped; %d cells still hold a gap style; its package %s %s"),
			*Field->GetActorNameOrLabel(), Level ? *Level->GetOutermost()->GetName() : TEXT("none"), Moved.Cells[0], CSCityFieldGapStyles_Names[0], Moved.Cells[1],
			CSCityFieldGapStyles_Names[1], Moved.Cells[2], CSCityFieldGapStyles_Names[2], Moved.KeptTypes, Moved.DroppedPages, Field->GapStyleCellsLeft(),
			Package ? *Package->GetName() : TEXT("none"), Package && Package->IsDirty() ? TEXT("dirty") : TEXT("clean"));
	}
	UE_LOG(LogCSRoadNet, Display, TEXT("CSCity.GapStyles: %d fields in %s%s"), Fields, *World->GetOutermost()->GetName(),
		bMark ? *FString::Printf(TEXT(", %d that moved marked dirty: save them to keep it"), Marked) : TEXT(""));
}
}

static FAutoConsoleCommandWithWorldAndArgs GCSCityGapStylesCommand(TEXT("CSCity.GapStyles"),
	TEXT("The city fields' retired gap styles (CSCityFieldActor.h): for each field of the world, its level, what moved to prop types when it registered, the cells still holding a style, and whether its package is dirty. 'CSCity.GapStyles Mark': those that moved marked dirty, so that saving them writes them as moved."),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&CSCityFieldGapStyles_Command));

void ACSCityFieldActor::MigrateGapStyles()
{
	if (IsTemplate()) return;
	constexpr int32 PropCells = CSCity::PropPageCells * CSCity::PropPageCells;
	FGapStyleMigration Found;
	for (auto It = Pages.CreateIterator(); It; ++It)
	{
		FCSCityFieldPage& Page = It.Value();
		FCSCityPropPage* Props = nullptr;
		for (int32 Index = 0; Index < Page.Cells.Num(); Index++)
		{
			const int32 Style = (Page.Cells[Index] & CSCityFieldGapStyles_Mask) >> 5;
			if (Style == 0) continue;
			Page.Cells[Index] = uint8(Page.Cells[Index] & ~CSCityFieldGapStyles_Mask);
			Found.Cells[Style - 1]++;
			// The prop layers lie on the field's cells and pages: the same page, the same place in it.
			if (!Props)
			{
				Props = &PropPages.FindOrAdd(It.Key());
				if (Props->Type.Num() != PropCells) Props->Type.Init(CSCity::PropUnset, PropCells);
				PropResident().Touch(It.Key());
			}
			if (Index >= PropCells) continue;
			float& Type = Props->Type[Index];
			if (Type >= 0.0f) Found.KeptTypes++;
			else Type = CSCityFieldGapStyles_Types[Style - 1];
		}
		if (!Props) continue;
		FieldResident().Touch(It.Key());
		// Left with nothing: it goes, as an emptied page does (the terrace pages are none of this one's business).
		if (!CSCityFieldGapStyles_Empty(Page)) continue;
		It.RemoveCurrent();
		Found.DroppedPages++;
	}
	if (Found.Total() == 0) return;
	for (int32 Style = 0; Style < 3; Style++) GapStyles.Cells[Style] += Found.Cells[Style];
	GapStyles.KeptTypes += Found.KeptTypes;
	GapStyles.DroppedPages += Found.DroppedPages;
	NumPages = Pages.Num();
	NumPropPages = PropPages.Num();
	UE_LOG(LogCSRoadNet, Warning, TEXT("%s: its retired gap styles moved to prop types, in memory only: %d %s cells to type 1, %d %s to 4, %d %s to 0 (%d of them kept the type painted there), %d pages left empty dropped. Saved once its level is (CSCity.GapStyles Mark dirties it)."),
		*GetPathName(), Found.Cells[0], CSCityFieldGapStyles_Names[0], Found.Cells[1], CSCityFieldGapStyles_Names[1], Found.Cells[2], CSCityFieldGapStyles_Names[2], Found.KeptTypes,
		Found.DroppedPages);
}

int32 ACSCityFieldActor::GapStyleCellsLeft() const
{
	EnsureCpuCopy();
	int32 Count = 0;
	for (const TPair<FIntPoint, FCSCityFieldPage>& Pair : Pages) for (const uint8 Cell : Pair.Value.Cells) Count += (Cell & CSCityFieldGapStyles_Mask) != 0 ? 1 : 0;
	return Count;
}

void ACSCityFieldActor::SetFieldByteForTest(int32 CellX, int32 CellY, uint8 Byte)
{
	EnsureCpuCopy();
	FCSCityFieldPage& Page = Pages.FindOrAdd(CSCityFieldGapStyles_Page(CellX, CellY));
	if (Page.Cells.Num() != CSCityFieldGapStyles_PageCells * CSCityFieldGapStyles_PageCells) Page.Cells.SetNumZeroed(CSCityFieldGapStyles_PageCells * CSCityFieldGapStyles_PageCells);
	Page.Cells[CSCityFieldGapStyles_Index(CellX, CellY)] = Byte;
	NumPages = Pages.Num();
}
