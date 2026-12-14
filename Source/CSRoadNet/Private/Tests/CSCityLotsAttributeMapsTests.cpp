// CityEditGpu wave 12 (the user's words of 2026-12-09: the building maps tested at switch 1, in small scenes): the four building maps
// (density, size, storeys, facing; CSCityFieldBuildingMaps.h) over the base far from any road, with the derive seating every piece
// (CSCity.LotsSeatInDerive), the base decoupled from the roads (CSCity.LotsBaseDecoupled) and laid out as the facing layer
// (CSCity.LotsFacingField): all three set to 1 by code for each test and put back after (one set with a higher priority, as the console's,
// skips the test with a warning). No road: a network at the world's origin (its frame's origin too) lays its base out over the 64 m cells
// round Lots.BaseArea, and every plot stands as the base has it (nothing cuts it). The engine's cube as every building (no kit) but where a
// kit's bays are tested; no vacancy, no ground. FieldAngle 0 and nothing painted: every tile faces +y, its lines along x at y = (k + 1/2) 20 m,
// each one's plots south of it, 18 m deep, their fronts 1.33 m back from it (two thirds of a Gap less a third of a centimetre), in 16 m slots
// from x = 0: plots 14 m wide, their middles at x = 16 n + 8 m, y = 20 k - 0.33 m. A slot's density and facing are read over its length and
// its plot's whole depth (the 4 m cells x from 16 n to 16 n + 16 m, y from 20 k - 8 to 20 k + 8 m: no other line's), the sizes 2 m in from
// the fronts all along its line's 256 m piece (the cells y from 20 k + 4 to 20 k + 8 m), a plot's storeys over the plot. What the plots do by
// the roads comes with D6 (Saved/CityEditGpu_Wave12/D/design.md 12): no test here has a road. CSCity.LotsProjectToRoads is left as it is (1 by
// default since 2026-12-11: with no road in reach a plot stands as the base has it all the same; CSCityLotsAttributeMapsTests_Standing).
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFacadeKit.h"
#include "CSCityFieldActor.h"
#include "CSCityLayout.h"
#include "CSCityLotsGpu.h"
#include "CSCityLotsInterior.h"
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
#include "UObject/StrongObjectPtr.h"

namespace
{
// The network's measures nothing changes here (cm): its Gap, Frontage and InteriorDepth as they default; a line's spacing (a depth and a
// Gap) and its plots' fronts' setback off it; a facing tile's pieces' length.
constexpr double CSCityLotsAttributeMapsTests_Gap = 200.0;
constexpr double CSCityLotsAttributeMapsTests_Frontage = 1600.0;
constexpr double CSCityLotsAttributeMapsTests_Depth = 1800.0;
constexpr double CSCityLotsAttributeMapsTests_Spacing = 2000.0;
constexpr double CSCityLotsAttributeMapsTests_Setback = (2.0 * 200.0 - 1.0) / 3.0;
constexpr double CSCityLotsAttributeMapsTests_Piece = 25600.0;

// The three switches each test sets to 1, put back after.
class FCSCityLotsAttributeMapsTests_Pin
{
public:
	FCSCityLotsAttributeMapsTests_Pin()
	{
		for (const TCHAR* Name : { TEXT("CSCity.LotsSeatInDerive"), TEXT("CSCity.LotsBaseDecoupled"), TEXT("CSCity.LotsFacingField") }) Pin(Name);
	}
	~FCSCityLotsAttributeMapsTests_Pin()
	{
		for (const FPin& One : Pins) One.Var->Set(One.Was, ECVF_SetByCode);
	}
	FCSCityLotsAttributeMapsTests_Pin(const FCSCityLotsAttributeMapsTests_Pin&) = delete;
	FCSCityLotsAttributeMapsTests_Pin& operator=(const FCSCityLotsAttributeMapsTests_Pin&) = delete;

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
bool CSCityLotsAttributeMapsTests_Begin(FAutomationTestBase& Test, const FCSCityLotsAttributeMapsTests_Pin& Pin)
{
	if (!Pin.Holds(Test)) return false;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (Lib.bLoaded) return true;
	Test.AddWarning(Lib.Error + TEXT(" (skipped)"));
	return false;
}

// The engine's cube with Nanite on, so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityLotsAttributeMapsTests_Cube(const TCHAR* Name)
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
// the base as it was laid out (no reslot), over Area (m), no plot under MinWidth m; the cube as every building, or Kit's modules (no meshes:
// the least plot a size makes is three of its bays at least); built once, its base laid out once.
struct FCSCityLotsAttributeMapsTests_Scene
{
	ACSCityFieldActor* Field = nullptr;
	ACSRoadNetworkActor* Network = nullptr;
};

bool CSCityLotsAttributeMapsTests_Make(FAutomationTestBase& Test, const TCHAR* Mesh, const FBox2D& Area, float MinWidth, UCSCityFacadeKit* Kit,
	FCSCityLotsAttributeMapsTests_Scene& Out)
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
	Network->Lots.MinWidth = MinWidth;
	Network->Lots.Vacancy = 0.0f;
	Network->Lots.bFillBlocks = false;
	Network->Lots.bReslot = false;
	Network->Lots.FieldAngle = 0.0f;
	Network->Lots.FieldWave = 0.0f;
	Network->Lots.BaseArea = Area;
	if (Kit) Network->BuildingKit = Kit;
	else if (UStaticMesh* House = CSCityLotsAttributeMapsTests_Cube(Mesh)) Network->BuildingMeshes = { House };
	Network->Rebuild();
	CSMeshWrite::LandMeshWrites();
	Test.TestEqual(TEXT("built: error"), Network->LastError, FString());
	Test.TestEqual(TEXT("built: the base laid out once"), Network->LotBasesForTest(), 1);
	Out.Network = Network;
	return true;
}

// Paint, the field's copy caught up, and the build an edit asks for: the base laid out again in part where the maps changed, never afresh,
// no candidate left out at a limit.
void CSCityLotsAttributeMapsTests_Stroke(FAutomationTestBase& Test, const TCHAR* What, ACSCityFieldActor& Field, ACSRoadNetworkActor& Network, TFunctionRef<void()> Paint)
{
	Paint();
	Field.EnsureCpuCopy();
	Network.Rebuild();
	CSMeshWrite::LandMeshWrites();
	Test.TestEqual(FString::Printf(TEXT("%s: error"), What), Network.LastError, FString());
	Test.TestEqual(FString::Printf(TEXT("%s: nothing laid out afresh"), What), Network.LotBasesForTest(), 1);
	Test.TestEqual(FString::Printf(TEXT("%s: no candidate left out at a limit"), What), Network.LotRelayoutsForTest().Z, 0);
}

// The base's plots (the interior layer's rows: no road, no street layer), by row (read back: waits for the GPU).
TMap<int32, CSCity::FLot> CSCityLotsAttributeMapsTests_Rows(const ACSRoadNetworkActor& Network)
{
	TMap<int32, CSCity::FLot> Out;
	const CSCity::FLotsGpu* Gpu = Network.CurrentLotsGpu();
	if (!Gpu) return Out;
	TArray<int32> Rows;
	TArray<CSCity::FLot> Lots = Gpu->ReadBaseForTest(Gpu->NumInteriorRows(), &Rows);
	for (int32 I = 0; I < Lots.Num() && I < Rows.Num(); I++) Out.Add(Rows[I], MoveTemp(Lots[I]));
	return Out;
}

// The line a plot facing +y stands on (k: the line at (k + 1/2) 20 m), from its front's middle, rounded.
int32 CSCityLotsAttributeMapsTests_Line(const CSCity::FLot& Lot)
{
	const double Front = Lot.Centre.Y + Lot.Front.GetSafeNormal().Y * Lot.Depth * 0.5;
	return FMath::RoundToInt32((Front + CSCityLotsAttributeMapsTests_Setback) / CSCityLotsAttributeMapsTests_Spacing - 0.5);
}

// The slots A to B - 1 of the lines K0 to K1, laid out with nothing painted: the cells their density and facing are read over (x from 16 A to
// 16 B m, y from 20 K0 - 8 to 20 K1 + 8 m), as the box tool is given them (it takes the cells both its corners are in: the far one a tenth
// of a metre in), and whether a plot laid out with nothing painted stands on one of them.
struct FCSCityLotsAttributeMapsTests_Slots
{
	int32 A = 0;
	int32 B = 0;
	int32 K0 = 0;
	int32 K1 = 0;

	FBox2D Told() const
	{
		const double Pitch = CSCityLotsAttributeMapsTests_Frontage;
		const double Spacing = CSCityLotsAttributeMapsTests_Spacing;
		return FBox2D(FVector2D(Pitch * A, Spacing * K0 - 800.0), FVector2D(Pitch * B - 10.0, Spacing * K1 + 800.0 - 10.0));
	}
	bool Holds(const CSCity::FLot& Lot) const
	{
		const int32 Slot = FMath::FloorToInt32(Lot.Centre.X / CSCityLotsAttributeMapsTests_Frontage);
		const int32 K = CSCityLotsAttributeMapsTests_Line(Lot);
		return Slot >= A && Slot < B && K >= K0 && K <= K1;
	}
};

// Two plots the same bit for bit.
bool CSCityLotsAttributeMapsTests_SameLot(const CSCity::FLot& L, const CSCity::FLot& R)
{
	return L.Id == R.Id && L.Corners == R.Corners && L.Centre == R.Centre && L.Front == R.Front && L.Width == R.Width && L.Depth == R.Depth && L.Base == R.Base
		&& L.Height == R.Height && L.FrontHeightStart == R.FrontHeightStart && L.FrontHeightEnd == R.FrontHeightEnd && L.FrontRoom == R.FrontRoom && L.Drop == R.Drop
		&& L.DropX == R.DropX && L.DropY == R.DropY;
}

// A plot for a message.
FString CSCityLotsAttributeMapsTests_Say(const CSCity::FLot& Lot)
{
	return FString::Printf(TEXT("plot %llx at (%.2f, %.2f), %.2f by %.2f cm, %.1f cm high, facing (%.4f, %.4f)"), Lot.Id, Lot.Centre.X, Lot.Centre.Y, Lot.Width, Lot.Depth,
		Lot.Height, Lot.Front.X, Lot.Front.Y);
}

// Tests that the rows Keep picks hold the same plots in A and B bit for bit, naming the first few that do not; how many rows it looked at.
int32 CSCityLotsAttributeMapsTests_ExpectRows(FAutomationTestBase& Test, const FString& What, const TMap<int32, CSCity::FLot>& A, const TMap<int32, CSCity::FLot>& B,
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
		if (L && R && CSCityLotsAttributeMapsTests_SameLot(*L, *R)) continue;
		if (Wrong++ >= 4) continue;
		const FString Why = L && R ? CSCityLotsAttributeMapsTests_Say(*L) + TEXT(" against ") + CSCityLotsAttributeMapsTests_Say(*R) : FString(L ? TEXT("lost its plot") : TEXT("has a plot it had not"));
		Test.AddError(FString::Printf(TEXT("%s: row %d %s"), *What, Row, *Why));
	}
	Test.TestEqual(FString::Printf(TEXT("%s: rows not as they were"), *What), Wrong, 0);
	return Rows.Num();
}

// Tests that the plots standing are the base's (by id), each as the base has it: corners, middle, width and depth within a hundredth of a
// centimetre, the front within 1e-5 (no road cuts any; the derive seats it where it stands). Projected too (CSCity.LotsProjectToRoads, 1 by
// default since 2026-12-11): a plot with nothing over its grown frame is the base's as it is (CSCityLots.usf's LotsDeriveCS, bVerbatim), a
// turned one's corners too (till 2026-12-11 the columns squared them off, 2.6 to 2.9 m out). The worst offsets go to the log.
void CSCityLotsAttributeMapsTests_Standing(FAutomationTestBase& Test, const TCHAR* What, const ACSRoadNetworkActor& Network, const TMap<int32, CSCity::FLot>& Rows)
{
	TMap<uint64, const CSCity::FLot*> Base;
	for (const TPair<int32, CSCity::FLot>& Pair : Rows) Base.Add(Pair.Value.Id, &Pair.Value);
	const CSCity::FLotsGpu* Gpu = Network.CurrentLotsGpu();
	const bool bProjected = Gpu && Gpu->IsProjected();
	const double Cm = 0.01;
	const double Turn = 1.0e-5;
	const TArray<CSCity::FLot> Lots = Network.LotsForTest();
	int32 Wrong = 0;
	double WorstCm = 0.0;
	double WorstTurn = 0.0;
	for (const CSCity::FLot& Lot : Lots)
	{
		const CSCity::FLot* const* Found = Base.Find(Lot.Id);
		const CSCity::FLot* Was = Found ? *Found : nullptr;
		bool bSame = Was && Lot.Corners.Num() == Was->Corners.Num();
		double OffCm = 0.0;
		double OffTurn = 0.0;
		if (bSame)
		{
			OffCm = FMath::Max3((Lot.Centre - Was->Centre).GetAbsMax(), FMath::Abs(Lot.Width - Was->Width), FMath::Abs(Lot.Depth - Was->Depth));
			for (int32 C = 0; C < Lot.Corners.Num(); C++) OffCm = FMath::Max(OffCm, (Lot.Corners[C] - Was->Corners[C]).GetAbsMax());
			OffTurn = (Lot.Front.GetSafeNormal() - Was->Front.GetSafeNormal()).GetAbsMax();
			WorstCm = FMath::Max(WorstCm, OffCm);
			WorstTurn = FMath::Max(WorstTurn, OffTurn);
			bSame = OffCm <= Cm && OffTurn <= Turn;
		}
		if (bSame || Wrong++ >= 4) continue;
		Test.AddError(FString::Printf(TEXT("%s: %s stands %s (off by %.4f cm, its front by %.2g)"), What, *CSCityLotsAttributeMapsTests_Say(Lot),
			Was ? *(TEXT("where the base has ") + CSCityLotsAttributeMapsTests_Say(*Was)) : TEXT("with no base plot"), OffCm, OffTurn));
	}
	Test.AddInfo(FString::Printf(TEXT("%s: plots standing off their base plots by %.4f cm at most, their fronts by %.2g (%s)"), What, WorstCm, WorstTurn,
		bProjected ? TEXT("projected") : TEXT("not projected")));
	Test.TestEqual(FString::Printf(TEXT("%s: plots standing not as the base has them"), What), Wrong, 0);
	Test.TestEqual(FString::Printf(TEXT("%s: plots standing, one a base plot"), What), Lots.Num(), Rows.Num());
}

// Tests that two sets of plots are the same bit for bit (by id), naming the first difference.
void CSCityLotsAttributeMapsTests_Expect(FAutomationTestBase& Test, const TCHAR* What, const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B)
{
	TMap<uint64, const CSCity::FLot*> ById;
	for (const CSCity::FLot& Lot : B) ById.Add(Lot.Id, &Lot);
	FString Why;
	if (A.Num() != B.Num()) Why = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
	for (int32 I = 0; Why.IsEmpty() && I < A.Num(); I++)
	{
		const CSCity::FLot* const* Other = ById.Find(A[I].Id);
		if (Other && CSCityLotsAttributeMapsTests_SameLot(A[I], **Other)) continue;
		Why = Other ? CSCityLotsAttributeMapsTests_Say(A[I]) + TEXT(" against ") + CSCityLotsAttributeMapsTests_Say(**Other) : CSCityLotsAttributeMapsTests_Say(A[I]) + TEXT(" not there before");
	}
	Test.TestTrue(Why.IsEmpty() ? FString(What) : FString::Printf(TEXT("%s (%s)"), What, *Why), Why.IsEmpty());
}

// Tests the base laid out with nothing painted over Count slots: every plot 14 m wide and 18 m deep, facing +y, on a slot of the grid.
void CSCityLotsAttributeMapsTests_Unpainted(FAutomationTestBase& Test, const TMap<int32, CSCity::FLot>& Rows, int32 Count)
{
	Test.TestEqual(TEXT("built: base plots"), Rows.Num(), Count);
	int32 Wrong = 0;
	for (const TPair<int32, CSCity::FLot>& Pair : Rows)
	{
		const CSCity::FLot& Lot = Pair.Value;
		const double Slot = Lot.Centre.X / CSCityLotsAttributeMapsTests_Frontage - 0.5;
		const double Line = (Lot.Centre.Y + CSCityLotsAttributeMapsTests_Depth * 0.5 + CSCityLotsAttributeMapsTests_Setback) / CSCityLotsAttributeMapsTests_Spacing - 0.5;
		const bool bRight = FMath::Abs(Lot.Width - (CSCityLotsAttributeMapsTests_Frontage - CSCityLotsAttributeMapsTests_Gap)) < 0.01
			&& FMath::Abs(Lot.Depth - CSCityLotsAttributeMapsTests_Depth) < 0.01 && Lot.Front.GetSafeNormal().Equals(FVector2D(0.0, 1.0), 1e-5)
			&& FMath::Abs(Slot - FMath::RoundToDouble(Slot)) < 1e-4 && FMath::Abs(Line - FMath::RoundToDouble(Line)) < 1e-4;
		if (!bRight && Wrong++ < 4) Test.AddError(FString::Printf(TEXT("built: row %d %s is not 14 by 18 m on a slot facing +y"), Pair.Key, *CSCityLotsAttributeMapsTests_Say(Lot)));
	}
	Test.TestEqual(TEXT("built: plots not 14 by 18 m on a slot facing +y"), Wrong, 0);
}

// What a size painted all along a piece makes of it with Floor the least plot and SizeCap (cm): its plots in order along it (x), each one's
// middle and width; all as deep.
struct FCSCityLotsAttributeMapsTests_Sized
{
	TArray<double> Middles;
	TArray<double> Widths;
	double Depth = 0.0;
};

// As CSCityLotsLayout.usf's LayoutFacingSlots has it (CityEditGpu wave 12 D7, the user's ruling of 2026-12-10: a stroke changes only the
// plots near it), the size clamped to the least plot and a Gap and a centimetre .. SizeCap: the piece cut at the whole numbers of the size
// from its start (each cut the first at the least size or more past the one before: the size never under it, the next whole number), what is
// left at its end under the least size joined to the slot before it; each slot split evenly into the nearest whole number of the size, none
// past SizeCap and a centimetre where none comes under the least size. Each plot its part less a Gap wide (no wider than SizeCap less a Gap)
// about its middle, its depth scaled by the size over the frontage (no shallower than the least plot, no deeper than InteriorDepth). A tile
// facing +y has its lines' tangent -x: a piece starts at its east end (x 256 m), so what is left lies at its west end.
FCSCityLotsAttributeMapsTests_Sized CSCityLotsAttributeMapsTests_Size(double Metres, double Floor, double SizeCap)
{
	const double Gap = CSCityLotsAttributeMapsTests_Gap;
	const double Piece = CSCityLotsAttributeMapsTests_Piece;
	const double Depth = CSCityLotsAttributeMapsTests_Depth;
	const double Least = Floor + Gap + 1.0;
	const double Widest = FMath::Max(SizeCap, Least);
	const double Size = FMath::Clamp(Metres * 100.0, Least, Widest);
	// The slots along the piece (from its start).
	TArray<FVector2D> Slots;
	double Cut = 0.0;
	for (double At = Size; At < Piece; At += Size)
	{
		Slots.Add(FVector2D(Cut, At));
		Cut = At;
	}
	if (Slots.Num() > 0 && Piece - Cut < Least - 0.01) Slots.Last().Y = Piece;
	else Slots.Add(FVector2D(Cut, Piece));
	// Their plots: middles (x), widths; by x.
	TArray<FVector2D> Plots;
	for (const FVector2D& Slot : Slots)
	{
		const double Arc = Slot.Y - Slot.X;
		const int32 Most = FMath::Max(FMath::FloorToInt32(Arc / Least), 1);
		const int32 Fewest = FMath::Min(FMath::Max(FMath::CeilToInt32(Arc / (Widest + 1.0)), 1), Most);
		const int32 Parts = FMath::Clamp(FMath::RoundToInt32(Arc / Size), Fewest, Most);
		for (int32 P = 0; P < Parts; P++) Plots.Add(FVector2D(Piece - (Slot.X + (P + 0.5) * Arc / Parts), FMath::Min(Arc / Parts, Widest) - Gap));
	}
	Plots.Sort([](const FVector2D& A, const FVector2D& B) { return A.X < B.X; });
	FCSCityLotsAttributeMapsTests_Sized Out;
	for (const FVector2D& Plot : Plots)
	{
		Out.Middles.Add(Plot.X);
		Out.Widths.Add(Plot.Y);
	}
	Out.Depth = FMath::Min(FMath::Max(Depth * Size / CSCityLotsAttributeMapsTests_Frontage, FMath::Min(Depth, Floor + 1.0)), Depth);
	return Out;
}

// Tests that line K's plots are as Want has them, in order along it (a centimetre spared), none narrower or shallower than Floor, none wider
// than SizeCap less a Gap.
void CSCityLotsAttributeMapsTests_ExpectLine(FAutomationTestBase& Test, const FString& What, const TMap<int32, CSCity::FLot>& Rows, int32 K,
	const FCSCityLotsAttributeMapsTests_Sized& Want, double Floor, double SizeCap)
{
	const double Widest = FMath::Max(SizeCap, Floor + CSCityLotsAttributeMapsTests_Gap + 1.0) - CSCityLotsAttributeMapsTests_Gap;
	TArray<const CSCity::FLot*> Plots;
	for (const TPair<int32, CSCity::FLot>& Pair : Rows) if (CSCityLotsAttributeMapsTests_Line(Pair.Value) == K) Plots.Add(&Pair.Value);
	Plots.Sort([](const CSCity::FLot& A, const CSCity::FLot& B) { return A.Centre.X < B.Centre.X; });
	int32 Wrong = 0;
	for (int32 I = 0; I < Plots.Num() && I < Want.Widths.Num(); I++)
	{
		const CSCity::FLot& Lot = *Plots[I];
		const bool bRight = FMath::Abs(Lot.Centre.X - Want.Middles[I]) <= 1.0 && FMath::Abs(Lot.Width - Want.Widths[I]) <= 1.0 && FMath::Abs(Lot.Depth - Want.Depth) <= 1.0
			&& Lot.Width >= Floor - 0.5 && Lot.Depth >= Floor - 0.5 && Lot.Width <= Widest + 0.5 && Lot.Front.GetSafeNormal().Equals(FVector2D(0.0, 1.0), 1e-5);
		if (!bRight && Wrong++ < 4) Test.AddError(FString::Printf(TEXT("%s: plot %d, %s, not %.1f by %.1f cm about x %.1f (the least plot %.0f cm)"), *What, I,
			*CSCityLotsAttributeMapsTests_Say(Lot), Want.Widths[I], Want.Depth, Want.Middles[I], Floor));
	}
	Test.TestEqual(FString::Printf(TEXT("%s: plots"), *What), Plots.Num(), Want.Widths.Num());
	Test.TestEqual(FString::Printf(TEXT("%s: plots not as the size makes them"), *What), Wrong, 0);
}

// Line K's piece (x from 0 to 256 m) as the box tool is given it: its slots' cells, 16 of them.
FBox2D CSCityLotsAttributeMapsTests_Along(int32 K)
{
	return FCSCityLotsAttributeMapsTests_Slots{ 0, 16, K, K }.Told();
}

// The world tile (256 m) whose anchors a row is of: its place's (MIN_int32 both ways: none).
FIntPoint CSCityLotsAttributeMapsTests_TileOf(const CSCity::FFacingInteriorLayout& Facing, uint32 Room, int32 Row)
{
	const int64 PerPlace = int64(Facing.PerTile) * int64(Room);
	const int64 Place = PerPlace > 0 && Row >= 0 ? int64(Row) / PerPlace : -1;
	if (Place < 0 || Place >= int64(Facing.Tiles.Num())) return FIntPoint(MIN_int32, MIN_int32);
	const FIntVector4& Tile = Facing.Tiles[int32(Place)];
	return FIntPoint(Tile.X, Tile.Y);
}

// The tiles a stroke the box tool was given Told for traces again: those FacingRelayoutTiles takes first for the box the field tells the
// networks (a cell more all round, ACSCityFieldActor::Changed).
TSet<FIntPoint> CSCityLotsAttributeMapsTests_Traced(const CSCity::FFacingInteriorLayout& Facing, const FBox2D& Told)
{
	const FBox2D Box = Told.ExpandBy(ACSCityFieldActor::CellCm);
	TArray<uint32> List;
	uint32 Traced = 0;
	uint32 Resolved = 0;
	CSCity::FacingRelayoutTiles(Facing, MakeArrayView(&Box, 1), List, Traced, Resolved);
	TSet<FIntPoint> Out;
	for (uint32 I = 0; I < Traced && I < uint32(List.Num()); I++)
	{
		const FIntVector4& Tile = Facing.Tiles[int32(List[I])];
		Out.Add(FIntPoint(Tile.X, Tile.Y));
	}
	return Out;
}

// How many rings of tiles round the nearest of Traced a tile lies (MAX_int32: none, or no tile).
int32 CSCityLotsAttributeMapsTests_Rings(const FIntPoint& Tile, const TSet<FIntPoint>& Traced)
{
	if (Tile.X == MIN_int32) return MAX_int32;
	int32 Best = MAX_int32;
	for (const FIntPoint& One : Traced) Best = FMath::Min(Best, FMath::Max(FMath::Abs(Tile.X - One.X), FMath::Abs(Tile.Y - One.Y)));
	return Best;
}
}

// Density over whole slots of lines 1 and 2 (100 %, 50 %, 25 %, 1 %) and no-build over eight slots of line 4: a slot's building takes the
// density's share of the slot less a Gap about its middle, no less than half the slot's least width each way (CSCityLotsLayout.usf's
// LayoutUseSlot: 0.4 of the frontage less a Gap, 5.6 m), so 100 % leaves its plots bit for bit, 50 % makes them 7 m wide, 25 % and 1 % 5.6 m,
// each about the same middle, as deep, on its id; no-build leaves its slots with no plot. Every other plot stays as it was bit for bit (the
// strokes' cells are no other slot's). The plots standing are the base's; erased, the base and the plots are as at first, bit for bit. Every
// plot here at least MinWidth wide (4 m): with the default 10 m, a slot narrowed under it has no plot at all (D/report.md, the building maps).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsAttributeMapsDensityTest, "PCGPlugins.CSRoadNet.City.LotsAttributeMapsDensity",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsAttributeMapsDensityTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	const FCSCityLotsAttributeMapsTests_Pin Pin;
	if (!CSCityLotsAttributeMapsTests_Begin(*this, Pin)) return true;
	FCSCityLotsAttributeMapsTests_Scene Scene;
	if (!CSCityLotsAttributeMapsTests_Make(*this, TEXT("SM_CSCityLotsAttributeMapsDensity"), FBox2D(FVector2D(0.0, 0.0), FVector2D(255.0, 127.0)), 4.0f, nullptr, Scene)) return false;
	ACSCityFieldActor* Field = Scene.Field;
	ACSRoadNetworkActor* Network = Scene.Network;
	// The cells (0, 0) to (256, 128) m: lines 1 to 6, 16 slots each.
	const TMap<int32, CSCity::FLot> Before = CSCityLotsAttributeMapsTests_Rows(*Network);
	const TArray<CSCity::FLot> BeforeStanding = Network->LotsForTest();
	CSCityLotsAttributeMapsTests_Unpainted(*this, Before, 96);
	CSCityLotsAttributeMapsTests_Standing(*this, TEXT("built"), *Network, Before);

	struct FDensity
	{
		FCSCityLotsAttributeMapsTests_Slots Slots;
		float Percent = 0.0f;
		double Width = 0.0;
		int32 Count = 0;
	};
	const FDensity Strokes[] = { { { 0, 3, 1, 2 }, 100.0f, 1400.0, 6 }, { { 4, 7, 1, 2 }, 50.0f, 700.0, 6 }, { { 8, 11, 1, 2 }, 25.0f, 560.0, 6 },
		{ { 12, 15, 1, 2 }, 1.0f, 560.0, 6 }, { { 2, 10, 4, 4 }, -1.0f, 0.0, 8 } };
	CSCityLotsAttributeMapsTests_Stroke(*this, TEXT("painted"), *Field, *Network, [&]()
	{
		for (const FDensity& Stroke : Strokes) Field->SetBuildingDensityInBox(Stroke.Slots.Told().Min, Stroke.Slots.Told().Max, Stroke.Percent);
	});
	const FIntVector Relaid = Network->LotRelayoutsForTest();
	TestTrue(FString::Printf(TEXT("painted: laid out again in part (%d times, %d rows)"), Relaid.X, Relaid.Y), Relaid.X >= 1 && Relaid.Y >= 1);
	const TMap<int32, CSCity::FLot> After = CSCityLotsAttributeMapsTests_Rows(*Network);
	constexpr int32 NumStrokes = UE_ARRAY_COUNT(Strokes);
	int32 Counts[NumStrokes] = {};
	int32 Others = 0;
	int32 Wrong = 0;
	for (const TPair<int32, CSCity::FLot>& Pair : Before)
	{
		const CSCity::FLot& Was = Pair.Value;
		const CSCity::FLot* Now = After.Find(Pair.Key);
		int32 Which = INDEX_NONE;
		for (int32 S = 0; S < NumStrokes && Which == INDEX_NONE; S++) if (Strokes[S].Slots.Holds(Was)) Which = S;
		FString Why;
		if (Which == INDEX_NONE)
		{
			Others++;
			if (!Now || !CSCityLotsAttributeMapsTests_SameLot(*Now, Was)) Why = Now ? TEXT("off the strokes, now ") + CSCityLotsAttributeMapsTests_Say(*Now) : FString(TEXT("off the strokes, lost its plot"));
		}
		else
		{
			const FDensity& Stroke = Strokes[Which];
			Counts[Which]++;
			if (Stroke.Percent < 0.0f)
			{
				if (Now) Why = TEXT("under no-build, still ") + CSCityLotsAttributeMapsTests_Say(*Now);
			}
			else if (!Now) Why = FString::Printf(TEXT("under %.0f %%, lost its plot"), Stroke.Percent);
			else if (Stroke.Percent >= 100.0f)
			{
				if (!CSCityLotsAttributeMapsTests_SameLot(*Now, Was)) Why = TEXT("under 100 %, now ") + CSCityLotsAttributeMapsTests_Say(*Now);
			}
			else if (Now->Id != Was.Id || !Now->Centre.Equals(Was.Centre, 0.01) || FMath::Abs(Now->Depth - Was.Depth) > 0.01 || !Now->Front.Equals(Was.Front, 1e-6)
				|| FMath::Abs(Now->Width - Stroke.Width) > 0.01)
			{
				Why = FString::Printf(TEXT("under %.0f %%, now %s, not %.0f cm wide about its middle"), Stroke.Percent, *CSCityLotsAttributeMapsTests_Say(*Now), Stroke.Width);
			}
		}
		if (!Why.IsEmpty() && Wrong++ < 6) AddError(FString::Printf(TEXT("painted: row %d, %s: %s"), Pair.Key, *CSCityLotsAttributeMapsTests_Say(Was), *Why));
	}
	for (const TPair<int32, CSCity::FLot>& Pair : After)
	{
		if (Before.Contains(Pair.Key)) continue;
		if (Wrong++ < 6) AddError(FString::Printf(TEXT("painted: row %d has a plot it had not: %s"), Pair.Key, *CSCityLotsAttributeMapsTests_Say(Pair.Value)));
	}
	for (int32 S = 0; S < NumStrokes; S++) TestEqual(FString::Printf(TEXT("painted: plots under the stroke of %.0f %%"), Strokes[S].Percent), Counts[S], Strokes[S].Count);
	TestEqual(TEXT("painted: plots off the strokes"), Others, 96 - 32);
	TestEqual(TEXT("painted: plots not as the strokes make them"), Wrong, 0);
	TestEqual(TEXT("painted: base plots"), After.Num(), 96 - 8);
	CSCityLotsAttributeMapsTests_Standing(*this, TEXT("painted"), *Network, After);

	// Erased: as at first.
	CSCityLotsAttributeMapsTests_Stroke(*this, TEXT("erased"), *Field, *Network, [&]()
	{
		for (const FDensity& Stroke : Strokes) Field->SetBuildingDensityInBox(Stroke.Slots.Told().Min, Stroke.Slots.Told().Max, 0.0f);
	});
	CSCityLotsAttributeMapsTests_ExpectRows(*this, TEXT("erased: the base"), CSCityLotsAttributeMapsTests_Rows(*Network), Before, [](int32) { return true; });
	CSCityLotsAttributeMapsTests_Expect(*this, TEXT("erased: the plots standing as at first"), Network->LotsForTest(), BeforeStanding);
	return true;
}

// Sizes painted all along a line's piece (x from 0 to 256 m), a line each: the least (1 m: the least plot, MinWidth 10 m here, a Gap and a
// centimetre, 12.01 m), 20 m, 32 m, SizeCap's 48 m and 64 m (as 48 m), line 2 left. CityEditGpu wave 12 D7 (the user's ruling of 2026-12-10:
// a stroke changes only the plots near it; CSCityLotsLayout.usf's LayoutFacingSlots): each painted line cut at the whole numbers of the size
// from its start, what is left at its end under the least size joined to the slot before (CSCityLotsAttributeMapsTests_Size): 20 plots
// 10.01 m wide and one of 13.8 m, 12 of 18 m and one of 14 m, 8 of 30 m, 5 of 46 m and one of 14 m (none wider than SizeCap less a Gap; till
// D7 the line was split evenly, 6 plots 40.67 m wide); each as deep as the size over the frontage scales it (no shallower than the least plot,
// no deeper than InteriorDepth); the unpainted line bit for bit as it was. Erased: the base and the plots as at first. Then a kit of 4 m bays
// (no meshes): the least plot three bays, 12 m, and the least size painted on line 2 of three makes 18 plots (17 of 12.01 m, the last 15.83 m
// with the 3.82 m left at the piece's end), none under it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsAttributeMapsSizeTest, "PCGPlugins.CSRoadNet.City.LotsAttributeMapsSize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsAttributeMapsSizeTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	const FCSCityLotsAttributeMapsTests_Pin Pin;
	if (!CSCityLotsAttributeMapsTests_Begin(*this, Pin)) return true;
	auto Along = [](int32 K) { return CSCityLotsAttributeMapsTests_Along(K); };

	{
		FCSCityLotsAttributeMapsTests_Scene Scene;
		if (!CSCityLotsAttributeMapsTests_Make(*this, TEXT("SM_CSCityLotsAttributeMapsSize"), FBox2D(FVector2D(0.0, 0.0), FVector2D(255.0, 127.0)), 10.0f, nullptr, Scene)) return false;
		ACSCityFieldActor* Field = Scene.Field;
		ACSRoadNetworkActor* Network = Scene.Network;
		const double Floor = 1000.0;
		const double SizeCap = double(Network->Lots.SizeCap) * 100.0;
		const TMap<int32, CSCity::FLot> Before = CSCityLotsAttributeMapsTests_Rows(*Network);
		const TArray<CSCity::FLot> BeforeStanding = Network->LotsForTest();
		CSCityLotsAttributeMapsTests_Unpainted(*this, Before, 96);

		struct FSize
		{
			int32 K = 0;
			float Metres = 0.0f;
		};
		const FSize Strokes[] = { { 1, 1.0f }, { 3, 20.0f }, { 4, 32.0f }, { 5, 48.0f }, { 6, 64.0f } };
		CSCityLotsAttributeMapsTests_Stroke(*this, TEXT("sized"), *Field, *Network, [&]()
		{
			for (const FSize& Stroke : Strokes) Field->SetBuildingSizeInBox(Along(Stroke.K).Min, Along(Stroke.K).Max, Stroke.Metres);
		});
		const TMap<int32, CSCity::FLot> After = CSCityLotsAttributeMapsTests_Rows(*Network);
		for (const FSize& Stroke : Strokes)
		{
			CSCityLotsAttributeMapsTests_ExpectLine(*this, FString::Printf(TEXT("sized: line %d, %.0f m"), Stroke.K, Stroke.Metres), After, Stroke.K,
				CSCityLotsAttributeMapsTests_Size(Stroke.Metres, Floor, SizeCap), Floor, SizeCap);
		}
		const int32 Kept = CSCityLotsAttributeMapsTests_ExpectRows(*this, TEXT("sized: line 2, unpainted"), Before, After,
			[&Before, &After](int32 Row)
			{
				const CSCity::FLot* Lot = Before.Contains(Row) ? Before.Find(Row) : After.Find(Row);
				return Lot && CSCityLotsAttributeMapsTests_Line(*Lot) == 2;
			});
		TestEqual(TEXT("sized: line 2's rows"), Kept, 16);
		// 64 m is as 48 m: the two lines' plots side by side, 20 m apart.
		TArray<FVector2D> Capped;
		TArray<FVector2D> Over;
		for (const TPair<int32, CSCity::FLot>& Pair : After)
		{
			const int32 K = CSCityLotsAttributeMapsTests_Line(Pair.Value);
			if (K == 5) Capped.Add(FVector2D(Pair.Value.Centre.X, Pair.Value.Width));
			if (K == 6) Over.Add(FVector2D(Pair.Value.Centre.X, Pair.Value.Width));
		}
		Capped.Sort([](const FVector2D& A, const FVector2D& B) { return A.X < B.X; });
		Over.Sort([](const FVector2D& A, const FVector2D& B) { return A.X < B.X; });
		bool bSame = Capped.Num() == Over.Num() && Capped.Num() > 0;
		for (int32 I = 0; bSame && I < Capped.Num(); I++) bSame = Capped[I].Equals(Over[I], 0.01);
		TestTrue(TEXT("sized: 64 m as SizeCap's 48 m"), bSame);
		// SizeCap's 48 m: 256 m cut every 48 m, the 16 m left a slot of its own: 6 plots, none wider than SizeCap less a Gap.
		const FCSCityLotsAttributeMapsTests_Sized Capped48 = CSCityLotsAttributeMapsTests_Size(48.0, Floor, SizeCap);
		double Widest48 = 0.0;
		for (const double Width : Capped48.Widths) Widest48 = FMath::Max(Widest48, Width);
		TestTrue(FString::Printf(TEXT("sized: SizeCap's 48 m in 6 plots (%d, the widest %.2f cm)"), Capped48.Widths.Num(), Widest48),
			Capped48.Widths.Num() == 6 && Widest48 <= SizeCap - CSCityLotsAttributeMapsTests_Gap);
		CSCityLotsAttributeMapsTests_Standing(*this, TEXT("sized"), *Network, After);

		CSCityLotsAttributeMapsTests_Stroke(*this, TEXT("erased"), *Field, *Network, [&]()
		{
			for (const FSize& Stroke : Strokes) Field->SetBuildingSizeInBox(Along(Stroke.K).Min, Along(Stroke.K).Max, 0.0f);
		});
		CSCityLotsAttributeMapsTests_ExpectRows(*this, TEXT("erased: the base"), CSCityLotsAttributeMapsTests_Rows(*Network), Before, [](int32) { return true; });
		CSCityLotsAttributeMapsTests_Expect(*this, TEXT("erased: the plots standing as at first"), Network->LotsForTest(), BeforeStanding);
	}

	// A kit of 4 m bays: the least plot three of them.
	UCSCityFacadeKit* Kit = UCSCityFacadeKit::Default();
	if (!Kit)
	{
		AddWarning(TEXT("No default kit (Scripts/CS2Road/MakeFacadeKit.py): the least plot of a kit's bays not tried"));
		return true;
	}
	const TStrongObjectPtr<UCSCityFacadeKit> Kit4(DuplicateObject<UCSCityFacadeKit>(Kit, GetTransientPackage()));
	Kit4->BayWidth = 400.0f;
	FCSCityLotsAttributeMapsTests_Scene Scene;
	if (!CSCityLotsAttributeMapsTests_Make(*this, TEXT("SM_CSCityLotsAttributeMapsSizeKit"), FBox2D(FVector2D(0.0, 0.0), FVector2D(255.0, 63.0)), 10.0f, Kit4.Get(), Scene)) return false;
	const double Floor = 1200.0;
	const TMap<int32, CSCity::FLot> Before = CSCityLotsAttributeMapsTests_Rows(*Scene.Network);
	CSCityLotsAttributeMapsTests_Unpainted(*this, Before, 48);
	CSCityLotsAttributeMapsTests_Stroke(*this, TEXT("kit, least"), *Scene.Field, *Scene.Network, [&]() { Scene.Field->SetBuildingSizeInBox(Along(2).Min, Along(2).Max, 1.0f); });
	const TMap<int32, CSCity::FLot> After = CSCityLotsAttributeMapsTests_Rows(*Scene.Network);
	const double KitSizeCap = double(Scene.Network->Lots.SizeCap) * 100.0;
	const FCSCityLotsAttributeMapsTests_Sized Least = CSCityLotsAttributeMapsTests_Size(1.0, Floor, KitSizeCap);
	TestEqual(TEXT("kit, least: 18 slots along 256 m (17 of the least plot and a Gap, the last with what is left)"), Least.Widths.Num(), 18);
	CSCityLotsAttributeMapsTests_ExpectLine(*this, TEXT("kit, least: line 2"), After, 2, Least, Floor, KitSizeCap);
	CSCityLotsAttributeMapsTests_ExpectRows(*this, TEXT("kit, least: lines 1 and 3"), Before, After, [&Before, &After](int32 Row)
	{
		const CSCity::FLot* Lot = Before.Contains(Row) ? Before.Find(Row) : After.Find(Row);
		return Lot && CSCityLotsAttributeMapsTests_Line(*Lot) != 2;
	});
	return true;
}

// The least plot 4 m (MinWidth 4 m, the cube: no bay), under a slot's least width (0.4 of the frontage less a Gap, 5.6 m) and the interior
// layer's MinFill (half of InteriorDepth, 9 m): 6, 7 and 8 m painted all along lines 1, 3 and 5's pieces make 42 plots (6 m is under the least
// slot, 6.01 m: 41 of 4.01 m, the last 7.59 m with the 3.58 m left at the piece's end), 36 plots (35 of 5 m, the last 9 m with the 4 m left;
// till CityEditGpu wave 12 D7 the line was split evenly, 37 plots 4.92 m wide) and 32 plots 6 m wide (CSCityLotsAttributeMapsTests_Size),
// 6.76, 7.88 and 9 m deep (the sizes over the frontage), and every one of them stands: a slot a size is painted over holds its plot to the
// least plot, 4 m wide, its shallow side 5 m deep (the derive's least piece, half of MinDepth: CSCityLotsLayoutGpu.h's SizedLeast; CityEditGpu
// wave 12 D, the building maps' finding 2: till then the slot's 5.6 m and MinFill's 9 m left the 6 and 7 m lines with no plot). Lines 2, 4
// and 6 bit for bit as they were; erased, the base and the plots as at first.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsAttributeMapsSizeSmallTest, "PCGPlugins.CSRoadNet.City.LotsAttributeMapsSizeSmall",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsAttributeMapsSizeSmallTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	const FCSCityLotsAttributeMapsTests_Pin Pin;
	if (!CSCityLotsAttributeMapsTests_Begin(*this, Pin)) return true;
	FCSCityLotsAttributeMapsTests_Scene Scene;
	if (!CSCityLotsAttributeMapsTests_Make(*this, TEXT("SM_CSCityLotsAttributeMapsSizeSmall"), FBox2D(FVector2D(0.0, 0.0), FVector2D(255.0, 127.0)), 4.0f, nullptr, Scene)) return false;
	ACSCityFieldActor* Field = Scene.Field;
	ACSRoadNetworkActor* Network = Scene.Network;
	const double Floor = 400.0;
	const double SizeCap = double(Network->Lots.SizeCap) * 100.0;
	const TMap<int32, CSCity::FLot> Before = CSCityLotsAttributeMapsTests_Rows(*Network);
	const TArray<CSCity::FLot> BeforeStanding = Network->LotsForTest();
	CSCityLotsAttributeMapsTests_Unpainted(*this, Before, 96);

	struct FSize
	{
		int32 K = 0;
		float Metres = 0.0f;
		int32 Plots = 0;
	};
	const FSize Strokes[] = { { 1, 6.0f, 42 }, { 3, 7.0f, 36 }, { 5, 8.0f, 32 } };
	CSCityLotsAttributeMapsTests_Stroke(*this, TEXT("sized"), *Field, *Network, [&]()
	{
		for (const FSize& Stroke : Strokes) Field->SetBuildingSizeInBox(CSCityLotsAttributeMapsTests_Along(Stroke.K).Min, CSCityLotsAttributeMapsTests_Along(Stroke.K).Max, Stroke.Metres);
	});
	const TMap<int32, CSCity::FLot> After = CSCityLotsAttributeMapsTests_Rows(*Network);
	for (const FSize& Stroke : Strokes)
	{
		const FCSCityLotsAttributeMapsTests_Sized Want = CSCityLotsAttributeMapsTests_Size(Stroke.Metres, Floor, SizeCap);
		TestEqual(FString::Printf(TEXT("sized: %.0f m in %d plots"), Stroke.Metres, Stroke.Plots), Want.Widths.Num(), Stroke.Plots);
		CSCityLotsAttributeMapsTests_ExpectLine(*this, FString::Printf(TEXT("sized: line %d, %.0f m"), Stroke.K, Stroke.Metres), After, Stroke.K, Want, Floor, SizeCap);
	}
	const int32 Kept = CSCityLotsAttributeMapsTests_ExpectRows(*this, TEXT("sized: lines 2, 4 and 6, unpainted"), Before, After,
		[&Before, &After](int32 Row)
		{
			const CSCity::FLot* Lot = Before.Contains(Row) ? Before.Find(Row) : After.Find(Row);
			return Lot && CSCityLotsAttributeMapsTests_Line(*Lot) % 2 == 0;
		});
	TestEqual(TEXT("sized: lines 2, 4 and 6's rows"), Kept, 48);
	CSCityLotsAttributeMapsTests_Standing(*this, TEXT("sized"), *Network, After);

	CSCityLotsAttributeMapsTests_Stroke(*this, TEXT("erased"), *Field, *Network, [&]()
	{
		for (const FSize& Stroke : Strokes) Field->SetBuildingSizeInBox(CSCityLotsAttributeMapsTests_Along(Stroke.K).Min, CSCityLotsAttributeMapsTests_Along(Stroke.K).Max, 0.0f);
	});
	CSCityLotsAttributeMapsTests_ExpectRows(*this, TEXT("erased: the base"), CSCityLotsAttributeMapsTests_Rows(*Network), Before, [](int32) { return true; });
	CSCityLotsAttributeMapsTests_Expect(*this, TEXT("erased: the plots standing as at first"), Network->LotsForTest(), BeforeStanding);
	return true;
}

// Storeys painted over whole plots of line 1 (1, 3 and 10 storeys) and over two plots of line 3 in halves (5 and 2 storeys over eight cells
// each: the smaller of two as often, 2; 5 over twelve cells and 2 over four: 5). The derive takes a plot's storeys from the cells under it
// (CSCityLots.usf's LotsPieceStoreys): those plots stand that many storeys of the kit's storey high, in the shape they had; storeys painted
// are not held to Lots.MinHeight and MaxHeight (10 storeys of a 4 m storey stand 40 m, as BuildingMapsHeight has it), the plots not painted
// keep the height drawn for them within those. The base is as it was bit for bit (the layout reads no storeys); erased, every plot as at first.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsAttributeMapsStoreysTest, "PCGPlugins.CSRoadNet.City.LotsAttributeMapsStoreys",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsAttributeMapsStoreysTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	const FCSCityLotsAttributeMapsTests_Pin Pin;
	if (!CSCityLotsAttributeMapsTests_Begin(*this, Pin)) return true;
	FCSCityLotsAttributeMapsTests_Scene Scene;
	if (!CSCityLotsAttributeMapsTests_Make(*this, TEXT("SM_CSCityLotsAttributeMapsStoreys"), FBox2D(FVector2D(0.0, 0.0), FVector2D(255.0, 127.0)), 4.0f, nullptr, Scene)) return false;
	ACSCityFieldActor* Field = Scene.Field;
	ACSRoadNetworkActor* Network = Scene.Network;
	const TMap<int32, CSCity::FLot> Before = CSCityLotsAttributeMapsTests_Rows(*Network);
	const TArray<CSCity::FLot> BeforeStanding = Network->LotsForTest();
	CSCityLotsAttributeMapsTests_Unpainted(*this, Before, 96);
	const double MinHeight = double(Network->Lots.MinHeight) * 100.0;
	const double MaxHeight = double(FMath::Max(Network->Lots.MinHeight, Network->Lots.MaxHeight)) * 100.0;

	// What a plot stands on, by its middle: whole slots of line 1, and the two plots of line 3 (slots 4 and 6) painted in parts.
	struct FStoreys
	{
		FCSCityLotsAttributeMapsTests_Slots Slots;
		int32 Storeys = 0;
	};
	const FStoreys Whole[] = { { { 0, 4, 1, 1 }, 1 }, { { 6, 10, 1, 1 }, 3 }, { { 12, 16, 1, 1 }, 10 }, { { 4, 5, 3, 3 }, 2 }, { { 6, 7, 3, 3 }, 5 } };
	const double Y0 = 3.0 * CSCityLotsAttributeMapsTests_Spacing - 800.0;
	const double Y1 = 3.0 * CSCityLotsAttributeMapsTests_Spacing + 800.0 - 10.0;
	CSCityLotsAttributeMapsTests_Stroke(*this, TEXT("painted"), *Field, *Network, [&]()
	{
		for (int32 S = 0; S < 3; S++) Field->SetBuildingStoreysInBox(Whole[S].Slots.Told().Min, Whole[S].Slots.Told().Max, Whole[S].Storeys);
		// Slot 4 of line 3 (x 64 to 80 m): 5 over its west half, 2 over its east half. Slot 6 (x 96 to 112 m): 5 over three columns, 2 over one.
		Field->SetBuildingStoreysInBox(FVector2D(6400.0, Y0), FVector2D(7200.0 - 10.0, Y1), 5);
		Field->SetBuildingStoreysInBox(FVector2D(7200.0, Y0), FVector2D(8000.0 - 10.0, Y1), 2);
		Field->SetBuildingStoreysInBox(FVector2D(9600.0, Y0), FVector2D(10800.0 - 10.0, Y1), 5);
		Field->SetBuildingStoreysInBox(FVector2D(10800.0, Y0), FVector2D(11200.0 - 10.0, Y1), 2);
	});
	CSCityLotsAttributeMapsTests_ExpectRows(*this, TEXT("painted: the base"), CSCityLotsAttributeMapsTests_Rows(*Network), Before, [](int32) { return true; });
	CSCityLotsAttributeMapsTests_Standing(*this, TEXT("painted"), *Network, Before);
	const TArray<CSCity::FLot> Painted = Network->LotsForTest();
	TMap<uint64, const CSCity::FLot*> Was;
	for (const CSCity::FLot& Lot : BeforeStanding) Was.Add(Lot.Id, &Lot);
	double Storey = 0.0;
	constexpr int32 NumWhole = UE_ARRAY_COUNT(Whole);
	int32 Counts[NumWhole] = {};
	int32 Others = 0;
	int32 Wrong = 0;
	// The storey first, from a plot of one storey.
	for (const CSCity::FLot& Lot : Painted) if (Storey <= 0.0 && Whole[0].Slots.Holds(Lot)) Storey = Lot.Height;
	for (const CSCity::FLot& Lot : Painted)
	{
		int32 Which = INDEX_NONE;
		for (int32 S = 0; S < NumWhole && Which == INDEX_NONE; S++) if (Whole[S].Slots.Holds(Lot)) Which = S;
		const CSCity::FLot* const* Found = Was.Find(Lot.Id);
		FString Why;
		if (Which == INDEX_NONE)
		{
			Others++;
			if (!Found || !CSCityLotsAttributeMapsTests_SameLot(Lot, **Found)) Why = TEXT("off the strokes, changed");
			else if (Lot.Height < MinHeight - 0.01 || Lot.Height > MaxHeight + 0.01) Why = FString::Printf(TEXT("off the strokes, not within %.0f to %.0f cm high"), MinHeight, MaxHeight);
		}
		else
		{
			Counts[Which]++;
			if (FMath::Abs(Lot.Height - Whole[Which].Storeys * Storey) > 0.01) Why = FString::Printf(TEXT("not %d storeys of %.1f cm high"), Whole[Which].Storeys, Storey);
		}
		if (!Why.IsEmpty() && Wrong++ < 6) AddError(FString::Printf(TEXT("painted: %s %s"), *CSCityLotsAttributeMapsTests_Say(Lot), *Why));
	}
	TestTrue(FString::Printf(TEXT("painted: a storey of the kit's size (%.1f cm)"), Storey), Storey >= 100.0 && Storey <= 2000.0);
	const int32 Want[NumWhole] = { 4, 4, 4, 1, 1 };
	for (int32 S = 0; S < NumWhole; S++) TestEqual(FString::Printf(TEXT("painted: plots of %d storeys"), Whole[S].Storeys), Counts[S], Want[S]);
	TestEqual(TEXT("painted: plots off the strokes"), Others, 96 - 14);
	TestEqual(TEXT("painted: plots not as the strokes make them"), Wrong, 0);
	AddInfo(FString::Printf(TEXT("painted: 10 storeys stand %.0f cm, MaxHeight %.0f cm"), 10.0 * Storey, MaxHeight));

	// Erased: every plot as at first.
	CSCityLotsAttributeMapsTests_Stroke(*this, TEXT("erased"), *Field, *Network, [&]()
	{
		Field->SetBuildingStoreysInBox(FVector2D(0.0, 0.0), FVector2D(25600.0 - 10.0, 12800.0 - 10.0), 0);
	});
	CSCityLotsAttributeMapsTests_Expect(*this, TEXT("erased: the plots standing as at first"), Network->LotsForTest(), BeforeStanding);
	return true;
}

// Four tiles in a row (x from 0 to 1024 m, y from 0 to 256 m). Tile (3, 0) painted whole at 45 degrees (on a step of 15 from the default):
// its plots well inside it face 45 degrees on ids none had before; no base plot's middle off the base's cells; the rows of the tiles two rings
// and more round those the stroke traces again stay bit for bit (CSCityLotsFacingFieldTests.cpp's Locality has the same for the coupled
// base); the plots standing are the base's. The facing taken off: the base and the plots as at first, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsAttributeMapsFacingTest, "PCGPlugins.CSRoadNet.City.LotsAttributeMapsFacing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsAttributeMapsFacingTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	const FCSCityLotsAttributeMapsTests_Pin Pin;
	if (!CSCityLotsAttributeMapsTests_Begin(*this, Pin)) return true;
	FCSCityLotsAttributeMapsTests_Scene Scene;
	if (!CSCityLotsAttributeMapsTests_Make(*this, TEXT("SM_CSCityLotsAttributeMapsFacing"), FBox2D(FVector2D(0.0, 0.0), FVector2D(1023.0, 255.0)), 4.0f, nullptr, Scene)) return false;
	ACSCityFieldActor* Field = Scene.Field;
	ACSRoadNetworkActor* Network = Scene.Network;
	const CSCity::FLotsGpu* Gpu = Network->CurrentLotsGpu();
	const CSCity::FInteriorLayout* Interior = Gpu ? Gpu->InteriorForTest() : nullptr;
	const TSharedPtr<const CSCity::FFacingInteriorLayout> Facing = Interior ? Interior->Facing : nullptr;
	if (!TestTrue(TEXT("built: the facing layer"), Facing.IsValid())) return false;
	const uint32 Room = Interior->Room;
	auto TileOf = [Facing, Room](int32 Row) { return CSCityLotsAttributeMapsTests_TileOf(*Facing, Room, Row); };
	const TMap<int32, CSCity::FLot> Before = CSCityLotsAttributeMapsTests_Rows(*Network);
	const TArray<CSCity::FLot> BeforeStanding = Network->LotsForTest();
	CSCityLotsAttributeMapsTests_Unpainted(*this, Before, 4 * 12 * 16);

	const FIntPoint TurnedTile(3, 0);
	const FBox2D Turned(FVector2D(3.0 * CSCity::InteriorFacingTileCm, 0.0), FVector2D(4.0 * CSCity::InteriorFacingTileCm, CSCity::InteriorFacingTileCm));
	const FBox2D TurnedTold(Turned.Min, Turned.Max - FVector2D(10.0));
	CSCityLotsAttributeMapsTests_Stroke(*this, TEXT("turned"), *Field, *Network, [&]() { Field->SetBuildingFacingInBox(TurnedTold.Min, TurnedTold.Max, 45.0f); });
	const FIntVector Relaid = Network->LotRelayoutsForTest();
	TestTrue(FString::Printf(TEXT("turned: laid out again in part (%d times, %d rows)"), Relaid.X, Relaid.Y), Relaid.X >= 1 && Relaid.Y >= 1);
	const TMap<int32, CSCity::FLot> After = CSCityLotsAttributeMapsTests_Rows(*Network);
	const TSet<FIntPoint> Traced = CSCityLotsAttributeMapsTests_Traced(*Facing, TurnedTold);
	TestTrue(FString::Printf(TEXT("turned: its tile among those traced again (%d of them)"), Traced.Num()), Traced.Contains(TurnedTile));
	const int32 Far = CSCityLotsAttributeMapsTests_ExpectRows(*this, TEXT("turned: two rings and more round the tiles traced"), Before, After,
		[&TileOf, &Traced](int32 Row) { return CSCityLotsAttributeMapsTests_Rings(TileOf(Row), Traced) >= 2; });
	TestTrue(FString::Printf(TEXT("turned: rows two rings and more round the tiles traced (%d)"), Far), Far >= 100);
	TSet<uint64> WasIds;
	for (const TPair<int32, CSCity::FLot>& Pair : Before) WasIds.Add(Pair.Value.Id);
	const FBox2D Inside = Turned.ExpandBy(-4000.0);
	const FBox2D Cells(FVector2D(0.0, 0.0), FVector2D(4.0 * CSCity::InteriorFacingTileCm, CSCity::InteriorFacingTileCm));
	int32 Inner = 0;
	int32 Kept = 0;
	int32 Askew = 0;
	int32 Off = 0;
	for (const TPair<int32, CSCity::FLot>& Pair : After)
	{
		const CSCity::FLot& Lot = Pair.Value;
		if (!Cells.ExpandBy(1.0).IsInside(Lot.Centre) && Off++ < 4) AddError(TEXT("turned: off the base's cells: ") + CSCityLotsAttributeMapsTests_Say(Lot));
		if (!Inside.IsInside(Lot.Centre)) continue;
		Inner++;
		Kept += WasIds.Contains(Lot.Id) ? 1 : 0;
		const double Yaw = FMath::RadiansToDegrees(FMath::Atan2(Lot.Front.Y, Lot.Front.X));
		if (FMath::Abs(FMath::FindDeltaAngleDegrees(45.0, Yaw)) >= 0.5 && Askew++ < 4) AddError(TEXT("turned: not facing 45 degrees: ") + CSCityLotsAttributeMapsTests_Say(Lot));
	}
	TestTrue(FString::Printf(TEXT("turned: plots well inside it (%d)"), Inner), Inner >= 20);
	TestEqual(TEXT("turned: plots well inside it on ids there were before"), Kept, 0);
	TestEqual(TEXT("turned: plots well inside it not facing 45 degrees"), Askew, 0);
	TestEqual(TEXT("turned: plots off the base's cells"), Off, 0);
	CSCityLotsAttributeMapsTests_Standing(*this, TEXT("turned"), *Network, After);

	// Taken off: as at first.
	CSCityLotsAttributeMapsTests_Stroke(*this, TEXT("taken off"), *Field, *Network, [&]() { Field->SetBuildingFacingInBox(TurnedTold.Min, TurnedTold.Max, -1.0f); });
	CSCityLotsAttributeMapsTests_ExpectRows(*this, TEXT("taken off: the base"), CSCityLotsAttributeMapsTests_Rows(*Network), Before, [](int32) { return true; });
	CSCityLotsAttributeMapsTests_Expect(*this, TEXT("taken off: the plots standing as at first"), Network->LotsForTest(), BeforeStanding);
	return true;
}

// A stroke of the brush (sizes of 48 m, a dab 8 m round on line 3's size cells, those x from 120 to 136 m) as the editor makes one, in a
// transaction. CityEditGpu wave 12 D7 (the user's ruling of 2026-12-10: a stroke changes only the plots near it): the slots its metres lie
// on (x 112 to 144 m) cut afresh as one (no whole number of the size from the piece's start, of the pitch where none is painted, falls the
// least size past their start and before their end), one plot 30 m wide about x 128 m on one of their rows and none on the other; every other
// row bit for bit, the rest of line 3 too (till D7 the whole line was split again). Undone: the base and the plots as at first, bit for bit;
// redone: as the stroke made them, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsAttributeMapsUndoTest, "PCGPlugins.CSRoadNet.City.LotsAttributeMapsUndo",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsAttributeMapsUndoTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	const FCSCityLotsAttributeMapsTests_Pin Pin;
	if (!CSCityLotsAttributeMapsTests_Begin(*this, Pin)) return true;
	if (!GEditor)
	{
		AddWarning(TEXT("No editor: undo and redo not tried"));
		return true;
	}
	FCSCityLotsAttributeMapsTests_Scene Scene;
	if (!CSCityLotsAttributeMapsTests_Make(*this, TEXT("SM_CSCityLotsAttributeMapsUndo"), FBox2D(FVector2D(0.0, 0.0), FVector2D(255.0, 127.0)), 4.0f, nullptr, Scene)) return false;
	ACSCityFieldActor* Field = Scene.Field;
	ACSRoadNetworkActor* Network = Scene.Network;
	const TMap<int32, CSCity::FLot> Before = CSCityLotsAttributeMapsTests_Rows(*Network);
	const TArray<CSCity::FLot> BeforeStanding = Network->LotsForTest();
	CSCityLotsAttributeMapsTests_Unpainted(*this, Before, 96);

	CSCityLotsAttributeMapsTests_Stroke(*this, TEXT("stroke"), *Field, *Network, [&]()
	{
		Field->BrushChannel = ECSCityFieldChannel::BuildingSize;
		Field->BrushBuildingSize = 48.0f;
		Field->BrushRadius = 8.0f;
		FScopedTransaction Transaction(NSLOCTEXT("CSCityLotsAttributeMapsTests", "Stroke", "Paint City Field"));
		Field->Modify();
		Field->PaintDab(FVector2D(12800.0, 3.0 * CSCityLotsAttributeMapsTests_Spacing + 600.0));
		Field->EndPaintStroke();
	});
	const TMap<int32, CSCity::FLot> Stroke = CSCityLotsAttributeMapsTests_Rows(*Network);
	const TArray<CSCity::FLot> StrokeStanding = Network->LotsForTest();
	// The rows of line 3's slots from x 112 to 144 m: one of them its plot 30 m wide about x 128 m (the first of the window's addresses), the
	// other unused.
	const FCSCityLotsAttributeMapsTests_Slots Near{ 7, 9, 3, 3 };
	TArray<int32> NearRows;
	for (const TPair<int32, CSCity::FLot>& Pair : Before) if (Near.Holds(Pair.Value)) NearRows.Add(Pair.Key);
	TestEqual(TEXT("stroke: the rows of the slots its metres lie on"), NearRows.Num(), 2);
	int32 Joined = 0;
	int32 Unused = 0;
	for (const int32 Row : NearRows)
	{
		const CSCity::FLot* Now = Stroke.Find(Row);
		if (!Now)
		{
			Unused++;
			continue;
		}
		const bool bJoined = FMath::Abs(Now->Width - 3000.0) <= 1.0 && FMath::Abs(Now->Centre.X - 12800.0) <= 1.0 && FMath::Abs(Now->Depth - CSCityLotsAttributeMapsTests_Depth) <= 1.0;
		if (bJoined) Joined++;
		else AddError(FString::Printf(TEXT("stroke: row %d %s, not 30 by 18 m about x 128 m"), Row, *CSCityLotsAttributeMapsTests_Say(*Now)));
	}
	TestEqual(TEXT("stroke: those rows' plots 30 m wide about x 128 m"), Joined, 1);
	TestEqual(TEXT("stroke: those rows unused"), Unused, 1);
	const int32 Kept = CSCityLotsAttributeMapsTests_ExpectRows(*this, TEXT("stroke: every other row"), Before, Stroke, [&NearRows](int32 Row) { return !NearRows.Contains(Row); });
	TestEqual(TEXT("stroke: every other row's count"), Kept, 96 - 2);

	CSCityLotsAttributeMapsTests_Stroke(*this, TEXT("undone"), *Field, *Network, [this]() { TestTrue(TEXT("undone: undone"), GEditor->UndoTransaction()); });
	CSCityLotsAttributeMapsTests_ExpectRows(*this, TEXT("undone: the base"), CSCityLotsAttributeMapsTests_Rows(*Network), Before, [](int32) { return true; });
	CSCityLotsAttributeMapsTests_Expect(*this, TEXT("undone: the plots standing as at first"), Network->LotsForTest(), BeforeStanding);
	CSCityLotsAttributeMapsTests_Stroke(*this, TEXT("redone"), *Field, *Network, [this]() { TestTrue(TEXT("redone: redone"), GEditor->RedoTransaction()); });
	CSCityLotsAttributeMapsTests_ExpectRows(*this, TEXT("redone: the base"), CSCityLotsAttributeMapsTests_Rows(*Network), Stroke, [](int32) { return true; });
	CSCityLotsAttributeMapsTests_Expect(*this, TEXT("redone: the plots standing as the stroke made them"), Network->LotsForTest(), StrokeStanding);
	return true;
}

#endif
