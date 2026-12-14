// CityEditGpu wave 12 D7 (the user's ruling of 2026-12-10: a stroke of the brush over a row of plots changes only the plots near it, the rest
// of the row bit for bit): a row three tiles long (x from 0 to 768 m, lines 1 to 3 of the scene CSCityLotsAttributeMapsTests.cpp has: no road,
// FieldAngle 0, every tile facing +y, its lines along x at y = (k + 1/2) 20 m, each one's plots south of it in 16 m slots from x = 0, 14 m wide,
// 18 m deep; the switches CSCity.LotsSeatInDerive, CSCity.LotsBaseDecoupled and CSCity.LotsFacingField set to 1 for each test and put back
// after), a stroke of one building map in its middle tile, as the editor makes one (its dabs and its end in a transaction). Near a stroke
// (FCSCityLotsBrushLocalityTests_Reach): the cells it painted (read back from the field), as far as the plots read them (a slot's size 2 m in
// from its plots' fronts, CSCityLotsLayout.usf's LayoutFacingSlots; its density and facing over its plot's depth, LayoutUseSlot; a plot's
// storeys from the cells under it, CSCityLots.usf's LotsPieceStoreys; a facing over the facing layer's trace window, 5 cells each way of a
// point's, a line it bends back onto its place within twice the most it can come off and a step, CSCityLotsInterior.usf's InteriorStep, the
// lines next to one it bends taken too), and one slot more each side. Every row of the base and every plot standing off that is bit for bit as
// it was; each line it reaches has three slots and more each side of it; the base laid out again in part as the stroke landed is bit for bit
// the base laid out afresh (RebuildAndRelayout); undone, everything as it was; redone, as the stroke made it. What it changed is told (AddInfo:
// the reach measured, how far past the brush's cells).
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFieldActor.h"
#include "CSCityFieldBuildingMaps.h"
#include "CSCityLayout.h"
#include "CSCityLotsGpu.h"
#include "CSCityLotsUnpaintedPin.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadTestUtils.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "ScopedTransaction.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
// The network's measures nothing changes here (cm), as CSCityLotsAttributeMapsTests.cpp has them: its Gap, Frontage (a slot along a line) and
// InteriorDepth; a line's spacing (a depth and a Gap) and its plots' fronts' setback off it; a cell of the maps.
constexpr double CSCityLotsBrushLocalityTests_Gap = 200.0;
constexpr double CSCityLotsBrushLocalityTests_Pitch = 1600.0;
constexpr double CSCityLotsBrushLocalityTests_Depth = 1800.0;
constexpr double CSCityLotsBrushLocalityTests_Spacing = 2000.0;
constexpr double CSCityLotsBrushLocalityTests_Setback = (2.0 * 200.0 - 1.0) / 3.0;
constexpr double CSCityLotsBrushLocalityTests_Cell = ACSCityFieldActor::CellCm;
// The row: lines 1 to 3 (y 30, 50 and 70 m), 48 slots each (three tiles of 256 m), no plot under MinWidth.
constexpr int32 CSCityLotsBrushLocalityTests_FirstLine = 1;
constexpr int32 CSCityLotsBrushLocalityTests_NumLines = 3;
constexpr int32 CSCityLotsBrushLocalityTests_NumSlots = 48;
constexpr float CSCityLotsBrushLocalityTests_MinWidth = 4.0f;
// The facing layer's trace (CSCityLotsInterior.usf): the cells its window takes each way of a point's (INTERIOR_WINDOW; 121 in all), a step
// along a line (INTERIOR_STEP_CM), how much of a step a line off its place comes back (INTERIOR_RETURN); the facing where none is painted
// (FieldAngle 0, and 90 degrees).
constexpr int32 CSCityLotsBrushLocalityTests_Window = 5;
constexpr double CSCityLotsBrushLocalityTests_Step = 400.0;
constexpr double CSCityLotsBrushLocalityTests_Return = 0.5;
constexpr double CSCityLotsBrushLocalityTests_Facing = 90.0;

// The three switches each test sets to 1, put back after.
class FCSCityLotsBrushLocalityTests_Pin
{
public:
	FCSCityLotsBrushLocalityTests_Pin()
	{
		for (const TCHAR* Name : { TEXT("CSCity.LotsSeatInDerive"), TEXT("CSCity.LotsBaseDecoupled"), TEXT("CSCity.LotsFacingField") }) Pin(Name);
	}
	~FCSCityLotsBrushLocalityTests_Pin()
	{
		for (const FPin& One : Pins) One.Var->Set(One.Was, ECVF_SetByCode);
	}
	FCSCityLotsBrushLocalityTests_Pin(const FCSCityLotsBrushLocalityTests_Pin&) = delete;
	FCSCityLotsBrushLocalityTests_Pin& operator=(const FCSCityLotsBrushLocalityTests_Pin&) = delete;

	// Whether all three are there (else an error) and hold 1 (else a warning: one set with a higher priority stays); false: skipped.
	bool Holds(FAutomationTestBase& Test) const
	{
		if (Pins.Num() < 3)
		{
			Test.AddError(TEXT("CSCity.LotsSeatInDerive, CSCity.LotsBaseDecoupled or CSCity.LotsFacingField is missing"));
			return false;
		}
		for (const FPin& One : Pins)
		{
			if (One.Var->GetInt() == 1) continue;
			Test.AddWarning(FString::Printf(TEXT("%s does not hold 1 (set with a higher priority): skipped"), One.Name));
			return false;
		}
		return true;
	}

private:
	struct FPin
	{
		const TCHAR* Name = nullptr;
		IConsoleVariable* Var = nullptr;
		int32 Was = 0;
	};
	TArray<FPin, TInlineAllocator<3>> Pins;

	void Pin(const TCHAR* Name)
	{
		IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Name);
		if (!Var) return;
		Pins.Add({ Name, Var, Var->GetInt() });
		Var->Set(1, ECVF_SetByCode);
	}
};

// The switches holding and the road library loaded (else skipped with a warning, or failed with an error).
bool CSCityLotsBrushLocalityTests_Begin(FAutomationTestBase& Test, const FCSCityLotsBrushLocalityTests_Pin& Pin)
{
	if (!Pin.Holds(Test)) return false;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (Lib.bLoaded) return true;
	Test.AddWarning(Lib.Error + TEXT(" (skipped)"));
	return false;
}

// The engine's cube with Nanite on, so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityLotsBrushLocalityTests_Cube(const TCHAR* Name)
{
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (!Cube) return nullptr;
	UStaticMesh* Mesh = DuplicateObject<UStaticMesh>(Cube, GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UStaticMesh::StaticClass(), Name));
	FMeshNaniteSettings Settings = Mesh->GetNaniteSettings();
	Settings.bEnabled = true;
	Mesh->SetNaniteSettings(Settings);
	TArray<FText> Errors;
	Mesh->Build(/*bInSilent*/ true, &Errors);
	return Mesh;
}

// A test's level: the field, and a network at the world's origin building its batch buildings in 64 m tiles, every plot built (no vacancy),
// the base as it was laid out (no reslot), over the row; the cube as every building; built once, its base laid out once.
struct FCSCityLotsBrushLocalityTests_Scene
{
	ACSCityFieldActor* Field = nullptr;
	ACSRoadNetworkActor* Network = nullptr;
};

bool CSCityLotsBrushLocalityTests_Make(FAutomationTestBase& Test, const TCHAR* Mesh, FCSCityLotsBrushLocalityTests_Scene& Out)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("editor world"), World)) return false;
	Out.Field = World->SpawnActor<ACSCityFieldActor>();
	if (!Test.TestNotNull(TEXT("field"), Out.Field)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!Test.TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->bBatchBuildings = true;
	Network->bBuildGround = false;
	Network->Lots.MinWidth = CSCityLotsBrushLocalityTests_MinWidth;
	Network->Lots.Vacancy = 0.0f;
	Network->Lots.bFillBlocks = false;
	Network->Lots.bReslot = false;
	Network->Lots.FieldAngle = 0.0f;
	Network->Lots.FieldWave = 0.0f;
	Network->Lots.BaseArea = FBox2D(FVector2D(0.0, 0.0), FVector2D(767.0, 63.0));
	if (UStaticMesh* House = CSCityLotsBrushLocalityTests_Cube(Mesh)) Network->BuildingMeshes = { House };
	Network->Rebuild();
	CSMeshWrite::LandMeshWrites();
	Test.TestEqual(TEXT("built: error"), Network->LastError, FString());
	Test.TestEqual(TEXT("built: the base laid out once"), Network->LotBasesForTest(), 1);
	Out.Network = Network;
	return true;
}

// An edit, the field's copy caught up, and the build it asks for: the base laid out again in part where the maps changed, never afresh, no
// candidate left out at a limit.
void CSCityLotsBrushLocalityTests_Build(FAutomationTestBase& Test, const TCHAR* What, ACSCityFieldActor& Field, ACSRoadNetworkActor& Network, TFunctionRef<void()> Edit)
{
	Edit();
	Field.EnsureCpuCopy();
	Network.Rebuild();
	CSMeshWrite::LandMeshWrites();
	Test.TestEqual(FString::Printf(TEXT("%s: error"), What), Network.LastError, FString());
	Test.TestEqual(FString::Printf(TEXT("%s: nothing laid out afresh"), What), Network.LotBasesForTest(), 1);
	Test.TestEqual(FString::Printf(TEXT("%s: no candidate left out at a limit"), What), Network.LotRelayoutsForTest().Z, 0);
}

// The base's plots (the interior layer's rows: no road, no street layer), by row (read back: waits for the GPU).
TMap<int32, CSCity::FLot> CSCityLotsBrushLocalityTests_Rows(const ACSRoadNetworkActor& Network)
{
	TMap<int32, CSCity::FLot> Out;
	const CSCity::FLotsGpu* Gpu = Network.CurrentLotsGpu();
	if (!Gpu) return Out;
	TArray<int32> Rows;
	TArray<CSCity::FLot> Lots = Gpu->ReadBaseForTest(Gpu->NumInteriorRows(), &Rows);
	for (int32 I = 0; I < Lots.Num() && I < Rows.Num(); I++) Out.Add(Rows[I], MoveTemp(Lots[I]));
	return Out;
}

// Two plots the same bit for bit.
bool CSCityLotsBrushLocalityTests_SameLot(const CSCity::FLot& L, const CSCity::FLot& R)
{
	return L.Id == R.Id && L.Corners == R.Corners && L.Centre == R.Centre && L.Front == R.Front && L.Width == R.Width && L.Depth == R.Depth && L.Base == R.Base
		&& L.Height == R.Height && L.FrontHeightStart == R.FrontHeightStart && L.FrontHeightEnd == R.FrontHeightEnd && L.FrontRoom == R.FrontRoom && L.Drop == R.Drop
		&& L.DropX == R.DropX && L.DropY == R.DropY;
}

// A plot for a message.
FString CSCityLotsBrushLocalityTests_Say(const CSCity::FLot& Lot)
{
	return FString::Printf(TEXT("plot %llx at (%.2f, %.2f), %.2f by %.2f cm, %.1f cm high, facing (%.4f, %.4f)"), Lot.Id, Lot.Centre.X, Lot.Centre.Y, Lot.Width, Lot.Depth,
		Lot.Height, Lot.Front.X, Lot.Front.Y);
}

// The slot (16 m from x = 0) and the line (k) a plot whose middle lies at Centre stands on: the strip between lines k - 1 and k, where line k's
// plots stand.
FIntPoint CSCityLotsBrushLocalityTests_Place(const FVector2D& Centre)
{
	return FIntPoint(FMath::FloorToInt32(Centre.X / CSCityLotsBrushLocalityTests_Pitch),
		FMath::FloorToInt32((Centre.Y + 0.5 * CSCityLotsBrushLocalityTests_Spacing) / CSCityLotsBrushLocalityTests_Spacing));
}

// The line of the row (from FirstLine, 0 to NumLines - 1) a plot whose middle lies at Centre counts on: Place's, or for a plot past the first
// line's strip or the last's (none stood there: one a bent line moved there) the nearest.
int32 CSCityLotsBrushLocalityTests_LineOf(const FVector2D& Centre)
{
	return FMath::Clamp(CSCityLotsBrushLocalityTests_Place(Centre).Y - CSCityLotsBrushLocalityTests_FirstLine, 0, CSCityLotsBrushLocalityTests_NumLines - 1);
}

// Tests that the rows Keep picks hold the same plots in A and B bit for bit, naming the first few that do not; how many rows it looked at.
int32 CSCityLotsBrushLocalityTests_ExpectRows(FAutomationTestBase& Test, const FString& What, const TMap<int32, CSCity::FLot>& A, const TMap<int32, CSCity::FLot>& B,
	TFunctionRef<bool(int32)> Keep)
{
	TSet<int32> Rows;
	for (const TPair<int32, CSCity::FLot>& Pair : A) if (Keep(Pair.Key)) Rows.Add(Pair.Key);
	for (const TPair<int32, CSCity::FLot>& Pair : B) if (Keep(Pair.Key)) Rows.Add(Pair.Key);
	int32 Wrong = 0;
	for (const int32 Row : Rows)
	{
		const CSCity::FLot* L = A.Find(Row);
		const CSCity::FLot* R = B.Find(Row);
		if (L && R && CSCityLotsBrushLocalityTests_SameLot(*L, *R)) continue;
		if (Wrong++ >= 4) continue;
		const FString Why = L && R ? CSCityLotsBrushLocalityTests_Say(*L) + TEXT(" against ") + CSCityLotsBrushLocalityTests_Say(*R) : FString(L ? TEXT("lost its plot") : TEXT("has a plot it had not"));
		Test.AddError(FString::Printf(TEXT("%s: row %d %s"), *What, Row, *Why));
	}
	Test.TestEqual(FString::Printf(TEXT("%s: rows not as they were"), *What), Wrong, 0);
	return Rows.Num();
}

// Tests that two sets of plots are the same bit for bit (by id), naming the first difference.
void CSCityLotsBrushLocalityTests_Expect(FAutomationTestBase& Test, const TCHAR* What, const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B)
{
	TMap<uint64, const CSCity::FLot*> ById;
	for (const CSCity::FLot& Lot : B) ById.Add(Lot.Id, &Lot);
	FString Why;
	if (A.Num() != B.Num()) Why = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
	for (int32 I = 0; Why.IsEmpty() && I < A.Num(); I++)
	{
		const CSCity::FLot* const* Other = ById.Find(A[I].Id);
		if (Other && CSCityLotsBrushLocalityTests_SameLot(A[I], **Other)) continue;
		Why = Other ? CSCityLotsBrushLocalityTests_Say(A[I]) + TEXT(" against ") + CSCityLotsBrushLocalityTests_Say(**Other) : CSCityLotsBrushLocalityTests_Say(A[I]) + TEXT(" not there before");
	}
	Test.TestTrue(Why.IsEmpty() ? FString(What) : FString::Printf(TEXT("%s (%s)"), What, *Why), Why.IsEmpty());
}

// Tests the base laid out with nothing painted: lines 1 to 3, 48 slots each, every plot 14 m wide and 18 m deep, facing +y, on a slot.
void CSCityLotsBrushLocalityTests_Unpainted(FAutomationTestBase& Test, const TMap<int32, CSCity::FLot>& Rows)
{
	Test.TestEqual(TEXT("built: base plots"), Rows.Num(), CSCityLotsBrushLocalityTests_NumLines * CSCityLotsBrushLocalityTests_NumSlots);
	int32 Wrong = 0;
	for (const TPair<int32, CSCity::FLot>& Pair : Rows)
	{
		const CSCity::FLot& Lot = Pair.Value;
		const double Slot = Lot.Centre.X / CSCityLotsBrushLocalityTests_Pitch - 0.5;
		const double Line = (Lot.Centre.Y + CSCityLotsBrushLocalityTests_Depth * 0.5 + CSCityLotsBrushLocalityTests_Setback) / CSCityLotsBrushLocalityTests_Spacing - 0.5;
		const bool bRight = FMath::Abs(Lot.Width - (CSCityLotsBrushLocalityTests_Pitch - CSCityLotsBrushLocalityTests_Gap)) < 0.01
			&& FMath::Abs(Lot.Depth - CSCityLotsBrushLocalityTests_Depth) < 0.01 && Lot.Front.GetSafeNormal().Equals(FVector2D(0.0, 1.0), 1e-5)
			&& FMath::Abs(Slot - FMath::RoundToDouble(Slot)) < 1e-4 && FMath::Abs(Line - FMath::RoundToDouble(Line)) < 1e-4;
		if (!bRight && Wrong++ < 4) Test.AddError(FString::Printf(TEXT("built: row %d %s is not 14 by 18 m on a slot facing +y"), Pair.Key, *CSCityLotsBrushLocalityTests_Say(Lot)));
	}
	Test.TestEqual(TEXT("built: plots not 14 by 18 m on a slot facing +y"), Wrong, 0);
}

// A stroke of the brush: Dabs dabs from From to To (cm, evenly), BrushRadius Radius (m), Value in the channel's units.
struct FCSCityLotsBrushLocalityTests_Stroke
{
	ECSCityFieldChannel Channel = ECSCityFieldChannel::BuildingSize;
	float Value = 0.0f;
	float Radius = 1.0f;
	FVector2D From = FVector2D::ZeroVector;
	FVector2D To = FVector2D::ZeroVector;
	int32 Dabs = 1;
};

// The stroke as the editor makes one: its dabs and its end in a transaction, the field modified first (so that it can be undone).
void CSCityLotsBrushLocalityTests_Paint(ACSCityFieldActor& Field, const FCSCityLotsBrushLocalityTests_Stroke& Stroke)
{
	Field.BrushChannel = Stroke.Channel;
	Field.BrushRadius = Stroke.Radius;
	switch (Stroke.Channel)
	{
	case ECSCityFieldChannel::BuildingDensity: Field.BrushBuildingDensity = FMath::RoundToInt32(Stroke.Value); break;
	case ECSCityFieldChannel::BuildingSize: Field.BrushBuildingSize = Stroke.Value; break;
	case ECSCityFieldChannel::BuildingStoreys: Field.BrushBuildingStoreys = FMath::RoundToInt32(Stroke.Value); break;
	case ECSCityFieldChannel::BuildingFacing: Field.BrushBuildingFacing = Stroke.Value; break;
	default: break;
	}
	FScopedTransaction Transaction(NSLOCTEXT("CSCityLotsBrushLocalityTests", "Stroke", "Paint City Field"));
	Field.Modify();
	for (int32 I = 0; I < Stroke.Dabs; I++) Field.PaintDab(Stroke.Dabs > 1 ? FMath::Lerp(Stroke.From, Stroke.To, double(I) / double(Stroke.Dabs - 1)) : Stroke.From);
	Field.EndPaintStroke();
}

// The cells the stroke painted: those round its dabs (its radius and a cell more) whose byte of its map the field's copy holds.
TArray<FIntPoint> CSCityLotsBrushLocalityTests_Painted(const ACSCityFieldActor& Field, const FCSCityLotsBrushLocalityTests_Stroke& Stroke, CSCity::EBuildingMap Map)
{
	Field.EnsureCpuCopy();
	const double Cell = CSCityLotsBrushLocalityTests_Cell;
	const double Reach = double(Stroke.Radius) * 100.0 + Cell;
	const FIntPoint First(FMath::FloorToInt32((FMath::Min(Stroke.From.X, Stroke.To.X) - Reach) / Cell), FMath::FloorToInt32((FMath::Min(Stroke.From.Y, Stroke.To.Y) - Reach) / Cell));
	const FIntPoint Last(FMath::FloorToInt32((FMath::Max(Stroke.From.X, Stroke.To.X) + Reach) / Cell), FMath::FloorToInt32((FMath::Max(Stroke.From.Y, Stroke.To.Y) + Reach) / Cell));
	const FIntPoint Span = Last - First + FIntPoint(1, 1);
	TArray<FIntPoint> Out;
	for (int32 I = 0; I < Span.X * Span.Y; I++)
	{
		const FIntPoint At = First + FIntPoint(I % Span.X, I / Span.X);
		if (((Field.BuildingCellForTest(At.X, At.Y) >> (8u * uint32(Map))) & 0xFFu) != 0u) Out.Add(At);
	}
	return Out;
}

// A stroke's reach (the user's ruling of 2026-12-10: the brush's cells, as far as the plots read them, and at most one slot more each side):
// on each line (from FirstLine) the slots whose rows or plots it may change, before that one slot more each side (X > Y: none); the x its
// painted cells span (cm); how it was worked out.
struct FCSCityLotsBrushLocalityTests_Reach
{
	TArray<FIntPoint> Lines;
	FVector2D CellsX = FVector2D::ZeroVector;
	FString How;

	// Whether a plot whose middle lies at Centre is near: on a line the stroke reaches (LineOf), within one slot more each side of its slots there.
	bool Holds(const FVector2D& Centre) const
	{
		const int32 Slot = CSCityLotsBrushLocalityTests_Place(Centre).X;
		const int32 Line = CSCityLotsBrushLocalityTests_LineOf(Centre);
		return Lines.IsValidIndex(Line) && Lines[Line].X <= Lines[Line].Y && Slot >= Lines[Line].X - 1 && Slot <= Lines[Line].Y + 1;
	}
};

// A reach's slots line by line ("-": none), as the tests write what they want.
FString CSCityLotsBrushLocalityTests_SayNear(const FCSCityLotsBrushLocalityTests_Reach& Reach)
{
	TArray<FString> Parts;
	for (const FIntPoint& Range : Reach.Lines) Parts.Add(Range.X > Range.Y ? FString(TEXT("-")) : FString::Printf(TEXT("%d-%d"), Range.X, Range.Y));
	return FString::Join(Parts, TEXT(", "));
}

// Works a stroke's reach out from the cells it painted of Map (Degrees: the facing painted, for a facing).
FCSCityLotsBrushLocalityTests_Reach CSCityLotsBrushLocalityTests_ReachOf(CSCity::EBuildingMap Map, const TArray<FIntPoint>& Cells, double Degrees)
{
	constexpr int32 NumLines = CSCityLotsBrushLocalityTests_NumLines;
	const double Cell = CSCityLotsBrushLocalityTests_Cell;
	const double Pitch = CSCityLotsBrushLocalityTests_Pitch;
	FCSCityLotsBrushLocalityTests_Reach Out;
	Out.Lines.Init(FIntPoint(MAX_int32, MIN_int32), NumLines);
	if (Cells.Num() == 0) return Out;
	auto Grow = [&Out](int32 Line, int32 Low, int32 High) { Out.Lines[Line] = FIntPoint(FMath::Min(Out.Lines[Line].X, Low), FMath::Max(Out.Lines[Line].Y, High)); };
	FIntPoint CellMin(MAX_int32, MAX_int32);
	FIntPoint CellMax(MIN_int32, MIN_int32);
	for (const FIntPoint& C : Cells)
	{
		CellMin = FIntPoint(FMath::Min(CellMin.X, C.X), FMath::Min(CellMin.Y, C.Y));
		CellMax = FIntPoint(FMath::Max(CellMax.X, C.X), FMath::Max(CellMax.Y, C.Y));
	}
	Out.CellsX = FVector2D(double(CellMin.X) * Cell, double(CellMax.X + 1) * Cell);
	// What each line's slots read of the cells: the size 2 m in from the plots' fronts (CSCityLotsLayout.usf's LayoutFacingSized: a slot with
	// one painted there is of a window, cut afresh), the density and facing over the plot's depth (LayoutUseSlot's band), the storeys from the
	// cells under the plot (CSCityLots.usf's LotsPieceStoreys).
	for (int32 Line = 0; Line < NumLines; Line++)
	{
		const double Front = (double(CSCityLotsBrushLocalityTests_FirstLine + Line) + 0.5) * CSCityLotsBrushLocalityTests_Spacing - CSCityLotsBrushLocalityTests_Setback;
		for (const FIntPoint& C : Cells)
		{
			const double Low = double(C.Y) * Cell;
			const double High = Low + Cell;
			const bool bSize = Low <= Front - 200.0 && Front - 200.0 < High;
			const bool bBand = Low < Front && High > Front - CSCityLotsBrushLocalityTests_Depth;
			const int32 Slot = FMath::FloorToInt32(double(C.X) * Cell / Pitch);
			if (Map == CSCity::EBuildingMap::Size ? bSize : bBand) Grow(Line, Slot, Slot);
		}
	}
	Out.How = Map == CSCity::EBuildingMap::Size ? TEXT("the slots whose sizes (2 m in from their plots' fronts) are read off a painted cell")
		: TEXT("the slots with a painted cell within their plots' depth");
	if (Map != CSCity::EBuildingMap::Facing) return Out;

	// The facing layer's lines (CSCityLotsInterior.usf's InteriorSlope and InteriorStep): a line bends only where its trace window (the cells 5
	// each way of its point's) sees painted cells, so along it no farther than the window reaches past them, two steps more (the slope is read
	// at a step's middle too, and a step is bent where either end of it is off). The painted cells, all the one facing, turn the window's
	// doubled angles' sum no more than with all of them in it and the rest the tile's own; the line's slope (the half angle's tangent) at most
	// that, a hundredth more and a thousandth for the bytes' rounding. Over that stretch it comes off its place by that slope at most, and back
	// onto it within twice that and a step. The lines that may bend: those whose window sees a painted cell from their places (none moves
	// before it bends); with them the lines next to them (a bent line may come towards their plots' backs, which come back shallower).
	const double Off = FMath::DegreesToRadians(FMath::Abs(FMath::FindDeltaAngleDegrees(CSCityLotsBrushLocalityTests_Facing, Degrees)));
	const double Painted = FMath::Min(double(Cells.Num()), 121.0);
	const double Turn = FMath::Atan2(Painted * FMath::Abs(FMath::Sin(2.0 * Off)), (121.0 - Painted) + Painted * FMath::Cos(2.0 * Off));
	const double Slope = FMath::Tan(0.5 * Turn) * 1.01 + 0.001;
	const double Seen = double(CSCityLotsBrushLocalityTests_Window) * Cell + 2.0 * CSCityLotsBrushLocalityTests_Step;
	const double SeenFrom = Out.CellsX.X - Seen;
	const double SeenTo = Out.CellsX.Y + Seen;
	const double MostOff = Slope * (SeenTo - SeenFrom);
	const double Back = MostOff / CSCityLotsBrushLocalityTests_Return + CSCityLotsBrushLocalityTests_Step;
	const int32 Low = FMath::FloorToInt32((SeenFrom - Back) / Pitch);
	const int32 High = FMath::FloorToInt32((SeenTo + Back) / Pitch);
	// A line more each way of the row's too: they have no plots, but one of them bent comes towards the row's.
	TArray<bool> Bends;
	Bends.Init(false, NumLines + 2);
	for (int32 Line = -1; Line <= NumLines; Line++)
	{
		const int32 Row = FMath::FloorToInt32((double(CSCityLotsBrushLocalityTests_FirstLine + Line) + 0.5) * CSCityLotsBrushLocalityTests_Spacing / Cell);
		Bends[Line + 1] = Row >= CellMin.Y - CSCityLotsBrushLocalityTests_Window && Row <= CellMax.Y + CSCityLotsBrushLocalityTests_Window;
	}
	for (int32 Line = 0; Line < NumLines; Line++) if (Bends[Line] || Bends[Line + 1] || Bends[Line + 2]) Grow(Line, Low, High);
	Out.How += FString::Printf(TEXT("; on the lines whose trace windows see one and those next to them, the slots over x %.1f to %.1f m (a slope of %.4f at most over the %.1f m the windows see them: %.1f m off at most, back within %.1f m)"),
		(SeenFrom - Back) / 100.0, (SeenTo + Back) / 100.0, Slope, (SeenTo - SeenFrom) / 100.0, MostOff / 100.0, Back / 100.0);
	return Out;
}

// What a stroke landed: the scene, the base (by row) and the plots standing before and after it, its reach, how many rows and plots standing
// it changed.
struct FCSCityLotsBrushLocalityTests_Result
{
	FCSCityLotsBrushLocalityTests_Scene Scene;
	TMap<int32, CSCity::FLot> Before;
	TMap<int32, CSCity::FLot> After;
	TArray<CSCity::FLot> BeforeStanding;
	TArray<CSCity::FLot> AfterStanding;
	FCSCityLotsBrushLocalityTests_Reach Reach;
	int32 RowsChanged = 0;
	int32 PlotsChanged = 0;
};

// Tests that the plots standing off a stroke's reach are in A and B alike, bit for bit (by id), naming the first few that are not; how many it
// looked at.
int32 CSCityLotsBrushLocalityTests_ExpectFar(FAutomationTestBase& Test, const FString& What, const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B,
	const FCSCityLotsBrushLocalityTests_Reach& Reach)
{
	TMap<uint64, const CSCity::FLot*> InA;
	TMap<uint64, const CSCity::FLot*> InB;
	for (const CSCity::FLot& Lot : A) InA.Add(Lot.Id, &Lot);
	for (const CSCity::FLot& Lot : B) InB.Add(Lot.Id, &Lot);
	int32 Looked = 0;
	int32 Wrong = 0;
	for (const CSCity::FLot& Lot : A)
	{
		if (Reach.Holds(Lot.Centre)) continue;
		Looked++;
		const CSCity::FLot* const* Other = InB.Find(Lot.Id);
		if (Other && CSCityLotsBrushLocalityTests_SameLot(Lot, **Other)) continue;
		if (Wrong++ < 4) Test.AddError(FString::Printf(TEXT("%s: %s %s"), *What, *CSCityLotsBrushLocalityTests_Say(Lot), Other ? *(TEXT("now ") + CSCityLotsBrushLocalityTests_Say(**Other)) : TEXT("gone")));
	}
	for (const CSCity::FLot& Lot : B)
	{
		if (Reach.Holds(Lot.Centre) || InA.Contains(Lot.Id)) continue;
		if (Wrong++ < 4) Test.AddError(FString::Printf(TEXT("%s: %s, not there before"), *What, *CSCityLotsBrushLocalityTests_Say(Lot)));
	}
	Test.TestEqual(FString::Printf(TEXT("%s: plots not as they were"), *What), Wrong, 0);
	return Looked;
}

// Tells what a stroke changed (the reach measured): on each line the x its rows (the base) and its plots standing that are not as they were
// span (their plots' extents, before and after), how far past the brush's cells each way, against the slots taken as near; counts them.
void CSCityLotsBrushLocalityTests_Tell(FAutomationTestBase& Test, FCSCityLotsBrushLocalityTests_Result& Out)
{
	constexpr int32 NumLines = CSCityLotsBrushLocalityTests_NumLines;
	const FVector2D None(TNumericLimits<double>::Max(), TNumericLimits<double>::Lowest());
	TArray<FVector2D> Rows;
	TArray<FVector2D> Plots;
	Rows.Init(None, NumLines);
	Plots.Init(None, NumLines);
	auto Note = [](TArray<FVector2D>& Spans, const CSCity::FLot& Lot)
	{
		const int32 Line = CSCityLotsBrushLocalityTests_LineOf(Lot.Centre);
		if (!Spans.IsValidIndex(Line)) return;
		Spans[Line] = FVector2D(FMath::Min(Spans[Line].X, Lot.Centre.X - 0.5 * Lot.Width), FMath::Max(Spans[Line].Y, Lot.Centre.X + 0.5 * Lot.Width));
	};
	TSet<int32> Keys;
	for (const TPair<int32, CSCity::FLot>& Pair : Out.Before) Keys.Add(Pair.Key);
	for (const TPair<int32, CSCity::FLot>& Pair : Out.After) Keys.Add(Pair.Key);
	for (const int32 Row : Keys)
	{
		const CSCity::FLot* L = Out.Before.Find(Row);
		const CSCity::FLot* R = Out.After.Find(Row);
		if (L && R && CSCityLotsBrushLocalityTests_SameLot(*L, *R)) continue;
		Out.RowsChanged++;
		if (L) Note(Rows, *L);
		if (R) Note(Rows, *R);
	}
	TMap<uint64, const CSCity::FLot*> Was;
	for (const CSCity::FLot& Lot : Out.BeforeStanding) Was.Add(Lot.Id, &Lot);
	TSet<uint64> Now;
	for (const CSCity::FLot& Lot : Out.AfterStanding)
	{
		Now.Add(Lot.Id);
		const CSCity::FLot* const* Found = Was.Find(Lot.Id);
		if (Found && CSCityLotsBrushLocalityTests_SameLot(Lot, **Found)) continue;
		Out.PlotsChanged++;
		Note(Plots, Lot);
		if (Found) Note(Plots, **Found);
	}
	for (const CSCity::FLot& Lot : Out.BeforeStanding)
	{
		if (Now.Contains(Lot.Id)) continue;
		Out.PlotsChanged++;
		Note(Plots, Lot);
	}
	const FVector2D Cells = Out.Reach.CellsX;
	auto Span = [&Cells](const FVector2D& S)
	{
		if (S.X > S.Y) return FString(TEXT("none"));
		return FString::Printf(TEXT("x %.1f to %.1f m (%.1f m west, %.1f m east of the brush's cells)"), S.X / 100.0, S.Y / 100.0, (Cells.X - S.X) / 100.0, (S.Y - Cells.Y) / 100.0);
	};
	Test.AddInfo(FString::Printf(TEXT("stroke: %d rows and %d plots standing changed; the brush's cells x %.1f to %.1f m; near: %s, a slot more each side"), Out.RowsChanged,
		Out.PlotsChanged, Cells.X / 100.0, Cells.Y / 100.0, *Out.Reach.How));
	for (int32 Line = 0; Line < NumLines; Line++)
	{
		const FIntPoint& Near = Out.Reach.Lines[Line];
		const FString Taken = Near.X > Near.Y ? FString(TEXT("none")) : FString::Printf(TEXT("slots %d to %d (x %.0f to %.0f m)"), Near.X - 1, Near.Y + 1,
			double(Near.X - 1) * CSCityLotsBrushLocalityTests_Pitch / 100.0, double(Near.Y + 2) * CSCityLotsBrushLocalityTests_Pitch / 100.0);
		Test.AddInfo(FString::Printf(TEXT("stroke: line %d: rows changed over %s; plots standing changed over %s; near taken as %s"), CSCityLotsBrushLocalityTests_FirstLine + Line,
			*Span(Rows[Line]), *Span(Plots[Line]), *Taken));
	}
}

// The scene, the base and the plots before, the stroke (as the editor makes one) and what it made; its reach worked out from the cells it
// painted; every row and plot standing off it bit for bit; three slots and more each side of it on each line it reaches; every plot of the
// base no narrower or shallower than the least plot, none wider than SizeCap less a Gap; what it changed told. False: no scene, or nothing
// painted.
bool CSCityLotsBrushLocalityTests_Land(FAutomationTestBase& Test, const TCHAR* Mesh, const FCSCityLotsBrushLocalityTests_Stroke& Stroke, FCSCityLotsBrushLocalityTests_Result& Out)
{
	CSCity::EBuildingMap Map = CSCity::EBuildingMap::Size;
	if (!Test.TestTrue(TEXT("the stroke paints a building map"), CSCity::BuildingMapOf(Stroke.Channel, Map))) return false;
	if (!CSCityLotsBrushLocalityTests_Make(Test, Mesh, Out.Scene)) return false;
	ACSCityFieldActor& Field = *Out.Scene.Field;
	ACSRoadNetworkActor& Network = *Out.Scene.Network;
	Out.Before = CSCityLotsBrushLocalityTests_Rows(Network);
	Out.BeforeStanding = Network.LotsForTest();
	CSCityLotsBrushLocalityTests_Unpainted(Test, Out.Before);

	CSCityLotsBrushLocalityTests_Build(Test, TEXT("stroke"), Field, Network, [&Field, &Stroke]() { CSCityLotsBrushLocalityTests_Paint(Field, Stroke); });
	Out.After = CSCityLotsBrushLocalityTests_Rows(Network);
	Out.AfterStanding = Network.LotsForTest();
	const FIntVector Relaid = Network.LotRelayoutsForTest();
	if (Map != CSCity::EBuildingMap::Storeys) Test.TestTrue(FString::Printf(TEXT("stroke: laid out again in part (%d times, %d rows)"), Relaid.X, Relaid.Y), Relaid.X >= 1 && Relaid.Y >= 1);
	const TArray<FIntPoint> Cells = CSCityLotsBrushLocalityTests_Painted(Field, Stroke, Map);
	if (!Test.TestTrue(FString::Printf(TEXT("stroke: cells painted (%d)"), Cells.Num()), Cells.Num() > 0)) return false;
	const uint8 Byte = uint8((Field.BuildingCellForTest(Cells[0].X, Cells[0].Y) >> (8u * uint32(Map))) & 0xFFu);
	Out.Reach = CSCityLotsBrushLocalityTests_ReachOf(Map, Cells, CSCity::BuildingMapValue(Map, Byte));

	// Off its reach: every row and plot standing bit for bit.
	auto NearRow = [&Out](int32 Row)
	{
		const CSCity::FLot* Lot = Out.Before.Contains(Row) ? Out.Before.Find(Row) : Out.After.Find(Row);
		return Lot && Out.Reach.Holds(Lot->Centre);
	};
	const int32 Far = CSCityLotsBrushLocalityTests_ExpectRows(Test, TEXT("stroke: the rows off its reach"), Out.Before, Out.After, [&NearRow](int32 Row) { return !NearRow(Row); });
	const int32 FarStanding = CSCityLotsBrushLocalityTests_ExpectFar(Test, TEXT("stroke: the plots standing off its reach"), Out.BeforeStanding, Out.AfterStanding, Out.Reach);
	Test.TestTrue(FString::Printf(TEXT("stroke: rows off its reach (%d) and plots standing (%d)"), Far, FarStanding), Far >= 96 && FarStanding >= 96);

	// Each line it reaches: three slots and more each side of that, the row long enough to tell.
	for (int32 Line = 0; Line < CSCityLotsBrushLocalityTests_NumLines; Line++)
	{
		const FIntPoint& Near = Out.Reach.Lines[Line];
		if (Near.X > Near.Y) continue;
		int32 West = 0;
		int32 East = 0;
		for (const TPair<int32, CSCity::FLot>& Pair : Out.Before)
		{
			const FIntPoint Place = CSCityLotsBrushLocalityTests_Place(Pair.Value.Centre);
			if (Place.Y != CSCityLotsBrushLocalityTests_FirstLine + Line) continue;
			West += Place.X < Near.X - 1 ? 1 : 0;
			East += Place.X > Near.Y + 1 ? 1 : 0;
		}
		Test.TestTrue(FString::Printf(TEXT("stroke: line %d, three slots and more each side of its reach (slots %d to %d: %d west, %d east)"), CSCityLotsBrushLocalityTests_FirstLine + Line,
			Near.X - 1, Near.Y + 1, West, East), West >= 3 && East >= 3);
	}

	// The least plot holds, none wider than SizeCap less a Gap.
	const double Floor = double(CSCityLotsBrushLocalityTests_MinWidth) * 100.0;
	const double Widest = FMath::Max(double(Network.Lots.SizeCap) * 100.0, Floor + CSCityLotsBrushLocalityTests_Gap + 1.0) - CSCityLotsBrushLocalityTests_Gap;
	int32 Outside = 0;
	for (const TPair<int32, CSCity::FLot>& Pair : Out.After)
	{
		const CSCity::FLot& Lot = Pair.Value;
		if (Lot.Width >= Floor - 0.5 && Lot.Depth >= Floor - 0.5 && Lot.Width <= Widest + 0.5) continue;
		if (Outside++ < 4) Test.AddError(FString::Printf(TEXT("stroke: row %d %s, under the least plot (%.0f cm) or wider than %.0f cm"), Pair.Key, *CSCityLotsBrushLocalityTests_Say(Lot), Floor, Widest));
	}
	Test.TestEqual(TEXT("stroke: plots under the least plot or wider than SizeCap less a Gap"), Outside, 0);
	CSCityLotsBrushLocalityTests_Tell(Test, Out);
	return true;
}

// Undone: the base and the plots standing as at first, bit for bit; redone: as the stroke made them. Then the whole base laid out afresh (the
// Rebuild button): bit for bit what the stroke's own relayout gave, row by row, and the plots standing.
void CSCityLotsBrushLocalityTests_Finish(FAutomationTestBase& Test, const FCSCityLotsBrushLocalityTests_Result& Result)
{
	ACSCityFieldActor& Field = *Result.Scene.Field;
	ACSRoadNetworkActor& Network = *Result.Scene.Network;
	auto All = [](int32) { return true; };
	if (GEditor)
	{
		CSCityLotsBrushLocalityTests_Build(Test, TEXT("undone"), Field, Network, [&Test]() { Test.TestTrue(TEXT("undone: undone"), GEditor->UndoTransaction()); });
		CSCityLotsBrushLocalityTests_ExpectRows(Test, TEXT("undone: the base"), CSCityLotsBrushLocalityTests_Rows(Network), Result.Before, All);
		CSCityLotsBrushLocalityTests_Expect(Test, TEXT("undone: the plots standing as at first"), Network.LotsForTest(), Result.BeforeStanding);
		CSCityLotsBrushLocalityTests_Build(Test, TEXT("redone"), Field, Network, [&Test]() { Test.TestTrue(TEXT("redone: redone"), GEditor->RedoTransaction()); });
		CSCityLotsBrushLocalityTests_ExpectRows(Test, TEXT("redone: the base"), CSCityLotsBrushLocalityTests_Rows(Network), Result.After, All);
		CSCityLotsBrushLocalityTests_Expect(Test, TEXT("redone: the plots standing as the stroke made them"), Network.LotsForTest(), Result.AfterStanding);
	}
	else Test.AddWarning(TEXT("No editor: undo and redo not tried"));
	const TArray<CSCity::FLot> PartialBase = Network.BaseLotsForTest();
	Network.RebuildAndRelayout();
	CSMeshWrite::LandMeshWrites();
	Test.TestEqual(TEXT("afresh: error"), Network.LastError, FString());
	Test.TestEqual(TEXT("afresh: laid out afresh"), Network.LotBasesForTest(), 2);
	Test.TestEqual(TEXT("afresh: no candidate left out at a limit"), Network.LotRelayoutsForTest().Z, 0);
	CSCityLotsBrushLocalityTests_ExpectRows(Test, TEXT("afresh: the base row by row"), CSCityLotsBrushLocalityTests_Rows(Network), Result.After, All);
	CSCityLotsBrushLocalityTests_Expect(Test, TEXT("afresh: the base the stroke's relayout gave"), Network.BaseLotsForTest(), PartialBase);
	CSCityLotsBrushLocalityTests_Expect(Test, TEXT("afresh: the plots standing the stroke's relayout gave"), Network.LotsForTest(), Result.AfterStanding);
}
}

// Sizes of 30 m: 13 dabs 6.5 m round from x 352 to 400 m along y 46 m (line 2's size cells, 2 m in from its plots' fronts), painting the cells
// x from 344 to 408 m, y from 40 to 52 m. Line 2 reads them over slots 21 to 25 (x 336 to 416 m), its window, cut afresh from the window's start
// (the tile's lines run -x: x 416 m) at the whole numbers of 30 m from the piece's start (x 512 m) the least plot and a Gap (6.01 m) or more past
// the cut before: three plots 24, 28 and 22 m wide about x 349, 377 and 404 m, 18 m deep (the size over the frontage would make them deeper than
// InteriorDepth), on three of the window's five rows, the other two unused. Near: slots 20 to 26 of line 2. Just those five rows change (till
// D7 line 2's whole piece in the tile was split again: 16 plots).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsBrushLocalitySizeTest, "PCGPlugins.CSRoadNet.City.LotsBrushLocalitySize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsBrushLocalitySizeTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	const FCSCityLotsBrushLocalityTests_Pin Pin;
	if (!CSCityLotsBrushLocalityTests_Begin(*this, Pin)) return true;
	const FCSCityLotsBrushLocalityTests_Stroke Stroke{ ECSCityFieldChannel::BuildingSize, 30.0f, 6.5f, FVector2D(35200.0, 4600.0), FVector2D(40000.0, 4600.0), 13 };
	FCSCityLotsBrushLocalityTests_Result Result;
	if (!CSCityLotsBrushLocalityTests_Land(*this, TEXT("SM_CSCityLotsBrushLocalitySize"), Stroke, Result)) return false;
	TestEqual(TEXT("sized: near, line by line, before a slot more each side"), CSCityLotsBrushLocalityTests_SayNear(Result.Reach), FString(TEXT("-, 21-25, -")));

	// Line 2's window: three plots as the size cuts it, on three of its five rows.
	struct FPlot
	{
		double X = 0.0;
		double Width = 0.0;
	};
	const FPlot Want[] = { { 34900.0, 2400.0 }, { 37700.0, 2800.0 }, { 40400.0, 2200.0 } };
	constexpr int32 NumWant = UE_ARRAY_COUNT(Want);
	auto InWindow = [](const CSCity::FLot& Lot)
	{
		const FIntPoint Place = CSCityLotsBrushLocalityTests_Place(Lot.Centre);
		return Place.Y == 2 && Place.X >= 21 && Place.X <= 25;
	};
	TArray<const CSCity::FLot*> Window;
	for (const TPair<int32, CSCity::FLot>& Pair : Result.After) if (InWindow(Pair.Value)) Window.Add(&Pair.Value);
	int32 Held = 0;
	for (const TPair<int32, CSCity::FLot>& Pair : Result.Before) if (InWindow(Pair.Value) && Result.After.Contains(Pair.Key)) Held++;
	Window.Sort([](const CSCity::FLot& A, const CSCity::FLot& B) { return A.Centre.X < B.Centre.X; });
	TestEqual(TEXT("sized: plots over line 2's window (slots 21 to 25)"), Window.Num(), NumWant);
	TestEqual(TEXT("sized: the window's rows with a plot, of its five"), Held, NumWant);
	for (int32 I = 0; I < Window.Num() && I < NumWant; I++)
	{
		const CSCity::FLot& Lot = *Window[I];
		TestTrue(FString::Printf(TEXT("sized: %s, %.0f m wide about x %.0f m, 18 m deep"), *CSCityLotsBrushLocalityTests_Say(Lot), Want[I].Width / 100.0, Want[I].X / 100.0),
			FMath::Abs(Lot.Centre.X - Want[I].X) <= 1.0 && FMath::Abs(Lot.Width - Want[I].Width) <= 1.0 && FMath::Abs(Lot.Depth - CSCityLotsBrushLocalityTests_Depth) <= 1.0);
	}
	TestEqual(TEXT("sized: rows changed (the window's five, no other)"), Result.RowsChanged, 5);
	CSCityLotsBrushLocalityTests_Finish(*this, Result);
	return true;
}

// Half the density: 8 dabs 6 m round from x 364 to 392 m along y 40 m (the middle of line 2's plots), painting the cells x from 360 to 396 m,
// y from 36 to 44 m. Line 2 reads them over slots 22 to 24 (x 352 to 400 m, within their plots' depth): those three plots narrower about the
// same middles, on the same ids, as deep (the density only narrows). Near: slots 21 to 25 of line 2. Just those three rows change.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsBrushLocalityDensityTest, "PCGPlugins.CSRoadNet.City.LotsBrushLocalityDensity",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsBrushLocalityDensityTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	const FCSCityLotsBrushLocalityTests_Pin Pin;
	if (!CSCityLotsBrushLocalityTests_Begin(*this, Pin)) return true;
	const FCSCityLotsBrushLocalityTests_Stroke Stroke{ ECSCityFieldChannel::BuildingDensity, 50.0f, 6.0f, FVector2D(36400.0, 4000.0), FVector2D(39200.0, 4000.0), 8 };
	FCSCityLotsBrushLocalityTests_Result Result;
	if (!CSCityLotsBrushLocalityTests_Land(*this, TEXT("SM_CSCityLotsBrushLocalityDensity"), Stroke, Result)) return false;
	TestEqual(TEXT("thinned: near, line by line, before a slot more each side"), CSCityLotsBrushLocalityTests_SayNear(Result.Reach), FString(TEXT("-, 22-24, -")));
	int32 Narrower = 0;
	for (const TPair<int32, CSCity::FLot>& Pair : Result.Before)
	{
		const FIntPoint Place = CSCityLotsBrushLocalityTests_Place(Pair.Value.Centre);
		if (Place.Y != 2 || Place.X < 22 || Place.X > 24) continue;
		const CSCity::FLot& Was = Pair.Value;
		const CSCity::FLot* Now = Result.After.Find(Pair.Key);
		const bool bNarrower = Now && Now->Id == Was.Id && Now->Centre.Equals(Was.Centre, 0.01) && Now->Front.Equals(Was.Front, 1e-6) && FMath::Abs(Now->Depth - Was.Depth) <= 0.01
			&& Now->Width < Was.Width - 1.0;
		if (bNarrower) Narrower++;
		else AddError(FString::Printf(TEXT("thinned: row %d %s, now %s: not narrower about its middle on its id"), Pair.Key, *CSCityLotsBrushLocalityTests_Say(Was),
			Now ? *CSCityLotsBrushLocalityTests_Say(*Now) : TEXT("none")));
	}
	TestEqual(TEXT("thinned: plots narrower about their middles (slots 22 to 24 of line 2)"), Narrower, 3);
	TestEqual(TEXT("thinned: rows changed (those three, no other)"), Result.RowsChanged, 3);
	CSCityLotsBrushLocalityTests_Finish(*this, Result);
	return true;
}

// 30 storeys, the density's dabs: the base bit for bit (the layout reads no storeys); the plots standing of line 2's slots 22 to 24 (cells'
// middles under them painted) all as high as each other and not as they were, in the shape they had, on the same ids. Near: slots 21 to 25 of
// line 2. Just those three plots change.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsBrushLocalityStoreysTest, "PCGPlugins.CSRoadNet.City.LotsBrushLocalityStoreys",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsBrushLocalityStoreysTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	const FCSCityLotsBrushLocalityTests_Pin Pin;
	if (!CSCityLotsBrushLocalityTests_Begin(*this, Pin)) return true;
	const FCSCityLotsBrushLocalityTests_Stroke Stroke{ ECSCityFieldChannel::BuildingStoreys, 30.0f, 6.0f, FVector2D(36400.0, 4000.0), FVector2D(39200.0, 4000.0), 8 };
	FCSCityLotsBrushLocalityTests_Result Result;
	if (!CSCityLotsBrushLocalityTests_Land(*this, TEXT("SM_CSCityLotsBrushLocalityStoreys"), Stroke, Result)) return false;
	TestEqual(TEXT("storeys: near, line by line, before a slot more each side"), CSCityLotsBrushLocalityTests_SayNear(Result.Reach), FString(TEXT("-, 22-24, -")));
	TestEqual(TEXT("storeys: rows changed (the layout reads no storeys)"), Result.RowsChanged, 0);
	TMap<uint64, const CSCity::FLot*> Was;
	for (const CSCity::FLot& Lot : Result.BeforeStanding) Was.Add(Lot.Id, &Lot);
	TArray<double> Heights;
	int32 Wrong = 0;
	for (const CSCity::FLot& Lot : Result.AfterStanding)
	{
		const FIntPoint Place = CSCityLotsBrushLocalityTests_Place(Lot.Centre);
		if (Place.Y != 2 || Place.X < 22 || Place.X > 24) continue;
		const CSCity::FLot* const* Found = Was.Find(Lot.Id);
		const bool bRaised = Found && Lot.Corners == (*Found)->Corners && Lot.Centre == (*Found)->Centre && Lot.Front == (*Found)->Front && Lot.Width == (*Found)->Width
			&& Lot.Depth == (*Found)->Depth && Lot.Height != (*Found)->Height;
		Heights.Add(Lot.Height);
		if (!bRaised && Wrong++ < 4) AddError(FString::Printf(TEXT("storeys: %s, not its shape on its id at another height"), *CSCityLotsBrushLocalityTests_Say(Lot)));
	}
	TestEqual(TEXT("storeys: plots of slots 22 to 24 of line 2"), Heights.Num(), 3);
	TestEqual(TEXT("storeys: plots not as the storeys make them"), Wrong, 0);
	bool bAlike = Heights.Num() > 0;
	for (const double Height : Heights) bAlike = bAlike && FMath::Abs(Height - Heights[0]) <= 0.01;
	TestTrue(TEXT("storeys: those plots as high as each other (30 storeys)"), bAlike);
	TestEqual(TEXT("storeys: plots standing changed (those three, no other)"), Result.PlotsChanged, 3);
	CSCityLotsBrushLocalityTests_Finish(*this, Result);
	return true;
}

// A facing of 110 degrees (20 off the tile's; 42 cells of its 4096, too few to turn it): 5 dabs 10.5 m round from x 352 to 368 m along y 50 m
// (line 2), painting the cells x from 340 to 380 m, y from 40 to 60 m. Lines 1 to 3 see them in their trace windows (5 cells each way of a
// point's) and bend where 7 or more are in one (x from about 328 to 392 m), each back onto its place within twice the most it came off and a
// step (CSCityLotsInterior.usf's InteriorStep); the plots over those steps take the line's length there (new middles, new ids), those over
// the lines next to a bent one may come back shallower. Near (a slope of 0.12 at most, 11.8 m off at most over the 96 m the windows see the
// cells, back within 27.5 m): slots 16 to 28 of each line. Every other row and plot bit for bit, the bent lines' too (till D7 a line once bent
// stayed off its place to its piece's end, and every slot of its piece moved with its length).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsBrushLocalityFacingTest, "PCGPlugins.CSRoadNet.City.LotsBrushLocalityFacing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsBrushLocalityFacingTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	const FCSCityLotsBrushLocalityTests_Pin Pin;
	if (!CSCityLotsBrushLocalityTests_Begin(*this, Pin)) return true;
	const FCSCityLotsBrushLocalityTests_Stroke Stroke{ ECSCityFieldChannel::BuildingFacing, 110.0f, 10.5f, FVector2D(35200.0, 5000.0), FVector2D(36800.0, 5000.0), 5 };
	FCSCityLotsBrushLocalityTests_Result Result;
	if (!CSCityLotsBrushLocalityTests_Land(*this, TEXT("SM_CSCityLotsBrushLocalityFacing"), Stroke, Result)) return false;
	TestEqual(TEXT("faced: near, line by line, before a slot more each side"), CSCityLotsBrushLocalityTests_SayNear(Result.Reach), FString(TEXT("17-27, 17-27, 17-27")));
	TestTrue(FString::Printf(TEXT("faced: rows changed (%d)"), Result.RowsChanged), Result.RowsChanged >= 1);
	CSCityLotsBrushLocalityTests_Finish(*this, Result);
	return true;
}

#endif
