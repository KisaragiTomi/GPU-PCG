// CityEditGpu wave 12 D4 (2026-12-08): the plots' handles read through the grid (CSCityLotHandles.h: the grid) keep what a scan of every record
// keeps, bit for bit and in the same order, ties included. Two manual tables of their own (no world, no road network): plots spread over 1.2 km,
// a dense block, plots on cells' edges, plots 21 km east and 42 km south folded onto the block's buckets, plots whose numbers no cell takes, and
// plots as near as others (copies in the other table, copies with other ids in both). Each view is scanned with the grid off, then with it on.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityLotHandles.h"
#include "CSCityManualLot.h"
#include "CSCityManualLots.h"
#include "Math/RandomStream.h"
#include "RenderingThread.h"

#include <limits>

namespace
{
// A building of Side by Side cm whose footprint's middle is at Middle, from Base to Base + Height (as CSCityManualLotsTests.cpp's).
FCSCityManualLot CSCityLotHandlesGridTests_Lot(int64 Id, const FVector2D& Middle, double Side, double Base, double Height)
{
	FCSCityManualLot Lot;
	Lot.Id = Id;
	Lot.Origin = ECSCityManualLotOrigin::Placed;
	Lot.Seed = uint32(Id);
	const FVector2D Hx(Side * 0.5, 0.0);
	const FVector2D Hy(0.0, Side * 0.5);
	Lot.Corners = { Middle - Hx - Hy, Middle + Hx - Hy, Middle + Hx + Hy, Middle - Hx + Hy };
	Lot.Centre = Middle;
	Lot.Front = FVector2D(0.0, 1.0);
	Lot.Width = Side;
	Lot.Depth = Side;
	Lot.Base = Base;
	Lot.Height = Height;
	return Lot;
}

// A view: the camera, the point it looks at on the ground, the reaches (cm), and whether the grid lists buckets for it (else every record).
struct FCSCityLotHandlesGridTests_View
{
	const TCHAR* Name = TEXT("");
	FVector Camera = FVector::ZeroVector;
	FVector2D Focus = FVector2D::ZeroVector;
	double CameraReach = 0.0;
	double FocusReach = 0.0;
	bool bListed = true;
};

// What the select's test does with a plot, worked out in doubles from the floats the shader is given: 1 kept, 0 left out, -1 too near a reach
// to say. A comparison with a value not a number is false: never past the reach.
int32 CSCityLotHandlesGridTests_Expect(const FCSCityManualLot& Lot, const FCSCityLotHandlesGridTests_View& View)
{
	const FVector2f Middle(Lot.Centre);
	const float Top = float(Lot.Base) + float(Lot.Height);
	const FVector3f Camera(View.Camera);
	const FVector2f Focus(View.Focus);
	const double Cx = double(Camera.X) - double(Middle.X);
	const double Cy = double(Camera.Y) - double(Middle.Y);
	const double Cz = double(Camera.Z) - double(Top);
	const double Fx = double(Focus.X) - double(Middle.X);
	const double Fy = double(Focus.Y) - double(Middle.Y);
	const auto Past = [](double To, float Reach)
	{
		if (FMath::IsNaN(To) || FMath::IsNaN(Reach)) return 0;
		const double Slack = FMath::Abs(double(Reach)) * 1e-4 + 0.01;
		if (To > double(Reach) + Slack) return 1;
		if (To < double(Reach) - Slack) return 0;
		return -1;
	};
	const int32 PastCamera = Past(FMath::Sqrt(Cx * Cx + Cy * Cy + Cz * Cz), float(View.CameraReach));
	const int32 PastFocus = Past(FMath::Sqrt(Fx * Fx + Fy * Fy), float(View.FocusReach));
	if (PastCamera == 0 || PastFocus == 0) return 1;
	if (PastCamera == 1 && PastFocus == 1) return 0;
	return -1;
}

// Two records the same, bit for bit (the floats' bits, not their values: a value not a number is the same only as itself).
bool CSCityLotHandlesGridTests_Same(const CSCity::FLotHandleRecord& A, const CSCity::FLotHandleRecord& B)
{
	return A.Owner == B.Owner && A.bManual == B.bManual && A.Source == B.Source && A.Address == B.Address && A.Id == B.Id
		&& FMemory::Memcmp(&A.Top, &B.Top, sizeof(FVector)) == 0 && FMemory::Memcmp(&A.Near, &B.Near, sizeof(float)) == 0;
}

FString CSCityLotHandlesGridTests_Describe(const CSCity::FLotHandleRecord& Record)
{
	uint32 Near = 0;
	FMemory::Memcpy(&Near, &Record.Near, sizeof(Near));
	return FString::Printf(TEXT("source %u address %u id %lld near %08x top (%.1f, %.1f, %.1f)"), Record.Source, Record.Address, int64(Record.Id), Near, Record.Top.X, Record.Top.Y,
		Record.Top.Z);
}
}

// The same handles, in the same order, with the grid as without it, for views near and far, on cells' edges, past the fold and past every
// cell; the index made again only when a table changed or the grid was turned on or off.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotHandlesGridTest, "PCGPlugins.CSRoadNet.City.LotHandlesGrid",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotHandlesGridTest::RunTest(const FString& Parameters)
{
	const double NaN = std::numeric_limits<double>::quiet_NaN();
	const double Infinity = std::numeric_limits<double>::infinity();
	// The cell's side and 128 of them (CSCityLotHandles.h: the grid), as the test reads them.
	const double Cell = 16384.0;
	const double Fold = 128.0 * Cell;

	// Table A.
	TArray<FCSCityManualLot> LotsA;
	int64 NextId = 1;
	FRandomStream Random(20261208);
	auto Add = [&LotsA, &NextId](const FVector2D& Middle, double Side, double Base, double Height)
	{
		LotsA.Add(CSCityLotHandlesGridTests_Lot(NextId++, Middle, Side, Base, Height));
		return LotsA.Last().Id;
	};
	// A plot of a random size and height at Middle; a point within Spread of (X, Y). One draw a statement: the same plots whatever order a
	// compiler works out arguments in.
	auto AddSome = [&Add, &Random](const FVector2D& Middle)
	{
		const double Side = Random.FRandRange(800.0, 3000.0);
		const double Base = Random.FRandRange(0.0, 2000.0);
		const double Height = Random.FRandRange(500.0, 6000.0);
		Add(Middle, Side, Base, Height);
	};
	auto Around = [&Random](double X, double Y, double Spread)
	{
		const double Dx = Random.FRandRange(-Spread, Spread);
		const double Dy = Random.FRandRange(-Spread, Spread);
		return FVector2D(X + Dx, Y + Dy);
	};
	// Spread over 1.2 km round the origin (cells -4 to 3 a side).
	for (int32 I = 0; I < 600; I++) AddSome(Around(0.0, 0.0, 60000.0));
	// A dense block round (200 m, 200 m).
	for (int32 I = 0; I < 400; I++) AddSome(Around(20000.0, 20000.0, 3000.0));
	// On cells' edges: x or y a whole number of cells, or half a centimetre either side.
	for (int32 I = 0; I < 200; I++)
	{
		const double Whole = Cell * double(Random.RandRange(-4, 4));
		const double Edge = Whole + 0.5 * double(Random.RandRange(-1, 1));
		const double Along = Random.FRandRange(-60000.0, 60000.0);
		AddSome(I % 2 == 0 ? FVector2D(Edge, Along) : FVector2D(Along, Edge));
	}
	// Folded onto the dense block's buckets: 128 cells east and 256 south of it.
	for (int32 I = 0; I < 100; I++) AddSome(Around(20000.0 + Fold, 20000.0 - 2.0 * Fold, 3000.0));
	// What no cell takes, and cells far out: a middle not a number, a top not a number, a top past every float, a middle past 2^30 cells, and
	// middles within them 150 million km out (both signs).
	const int64 NaNMiddle = Add(FVector2D(NaN, NaN), 1000.0, 0.0, 1500.0);
	const int64 NaNTop = Add(FVector2D(20500.0, 19500.0), 1000.0, 0.0, NaN);
	Add(FVector2D(20600.0, 19400.0), 1000.0, Infinity, 1500.0);
	const int64 PastCells = Add(FVector2D(1.0e14, -1.0e14), 1000.0, 0.0, 1500.0);
	const int64 FarOut = Add(FVector2D(1.5e13, 2.5e12), 1000.0, 0.0, 1500.0);
	Add(FVector2D(-1.5e13, -2.5e12), 1000.0, 0.0, 1500.0);
	// As near as others of the same table (other ids).
	for (int32 I = 0; I < 20; I++)
	{
		FCSCityManualLot Copy = LotsA[I];
		Copy.Id = 2000000 + I;
		LotsA.Add(Copy);
	}
	// Table B: A's first 50 as they are (the same ids: only the source tells them apart), and the next 250 with other ids.
	TArray<FCSCityManualLot> LotsB;
	for (int32 I = 0; I < 300; I++)
	{
		FCSCityManualLot Copy = LotsA[I];
		if (I >= 50) Copy.Id = 1000000 + I;
		LotsB.Add(Copy);
	}
	const TSharedRef<CSCity::FManualLotsGpu> A = MakeShared<CSCity::FManualLotsGpu>();
	const TSharedRef<CSCity::FManualLotsGpu> B = MakeShared<CSCity::FManualLotsGpu>();
	A->ReplaceAll(LotsA);
	B->ReplaceAll(LotsB);
	if (!TestEqual(TEXT("table A: a slot a plot, in order"), A->NumSlots(), LotsA.Num()) || !TestEqual(TEXT("table B: a slot a plot, in order"), B->NumSlots(), LotsB.Num())) return false;
	auto Sources = [&A, &B]()
	{
		TArray<CSCity::FLotHandleSource> Out;
		for (const TSharedRef<CSCity::FManualLotsGpu>& Table : { A, B })
		{
			CSCity::FLotHandleSource& Source = Out.AddDefaulted_GetRef();
			Source.Manual = Table->Rt;
			Source.Slots = uint32(Table->NumSlots());
			Source.Version = Table->Serial();
		}
		return Out;
	};

	const TArray<FCSCityLotHandlesGridTests_View> Views = {
		{ TEXT("over the dense block"), FVector(20000.0, 20000.0, 6000.0), FVector2D(21000.0, 19000.0), 15000.0, 8000.0, true },
		{ TEXT("on a cell's edge"), FVector(Cell, 5000.0, 3000.0), FVector2D(Cell, -Cell), 9000.0, 5000.0, true },
		{ TEXT("on a corner of negative cells"), FVector(-2.0 * Cell, -Cell, 4000.0), FVector2D(-2.0 * Cell - 0.5, -Cell + 0.5), 12000.0, 7000.0, true },
		{ TEXT("reaching 1.5 km"), FVector(0.0, 0.0, 10000.0), FVector2D(30000.0, -20000.0), 150000.0, 80000.0, true },
		{ TEXT("150 million km out"), FVector(1.5e13, 2.5e12, 3000.0), FVector2D(1.5e13, 2.5e12), 15000.0, 8000.0, true },
		{ TEXT("a camera reach not a number"), FVector(20000.0, 20000.0, 6000.0), FVector2D(21000.0, 19000.0), NaN, 8000.0, false },
		{ TEXT("more buckets than a scan lists"), FVector(0.0, 0.0, 5000.0), FVector2D(0.0, 0.0), 1.0e6, 8000.0, false },
		{ TEXT("wider than the fold"), FVector(0.0, 0.0, 5000.0), FVector2D(0.0, 0.0), 2.0e6, 8000.0, false },
		{ TEXT("past 2^30 cells"), FVector(1.0e14, -1.0e14, 0.0), FVector2D(1.0e14, -1.0e14), 15000.0, 8000.0, true },
		{ TEXT("a camera reach below zero"), FVector(20000.0, 20000.0, 6000.0), FVector2D(20000.0, 20000.0), -100.0, 8000.0, true },
		{ TEXT("the focus 21 km east and 42 km south, on the block's buckets"), FVector(20000.0, 20000.0, 6000.0), FVector2D(20000.0 + Fold, 20000.0 - 2.0 * Fold), 15000.0, 8000.0, true },
		{ TEXT("a focus not a number"), FVector(20000.0, 20000.0, 6000.0), FVector2D(NaN, 0.0), 15000.0, 8000.0, false },
	};
	int32 Listed = 0;
	for (const FCSCityLotHandlesGridTests_View& View : Views) Listed += View.bListed ? 1 : 0;
	// More than any view keeps: past it, which are kept is the atomics' to say.
	const int32 MostOut = 4096;
	if (!TestTrue(TEXT("fewer plots than a scan keeps"), LotsA.Num() + LotsB.Num() < MostOut)) return false;

	CSCity::FLotHandleScan Scan;
	auto Run = [&Scan, &Sources, MostOut](const FCSCityLotHandlesGridTests_View& View, TArray<CSCity::FLotHandleRecord>& Out)
	{
		Scan.Scan(Sources(), View.Camera, View.Focus, View.CameraReach, View.FocusReach, MostOut);
		Scan.LandAllForTest();
		Out.Reset();
		return Scan.TakeLanded(Out);
	};
	// Every record of one scan against the other's, in order.
	auto Compare = [this](const FString& Case, const TArray<CSCity::FLotHandleRecord>& Every, const TArray<CSCity::FLotHandleRecord>& Grid)
	{
		TestEqual(Case + TEXT(": as many records"), Grid.Num(), Every.Num());
		int32 Differ = 0;
		for (int32 I = 0; I < FMath::Min(Every.Num(), Grid.Num()); I++)
		{
			if (CSCityLotHandlesGridTests_Same(Every[I], Grid[I])) continue;
			if (Differ++ < 4) AddError(FString::Printf(TEXT("%s: record %d: every record's scan %s; the grid's %s"), *Case, I, *CSCityLotHandlesGridTests_Describe(Every[I]),
				*CSCityLotHandlesGridTests_Describe(Grid[I])));
		}
		TestEqual(Case + TEXT(": records not the same, bit for bit and in order"), Differ, 0);
	};
	// What the test keeps is there and what it leaves out is not; each record the plot of its source and slot.
	auto Check = [this, &LotsA, &LotsB](const FString& Case, const FCSCityLotHandlesGridTests_View& View, const TArray<CSCity::FLotHandleRecord>& Got)
	{
		TSet<TPair<uint32, uint32>> Found;
		int32 Wrong = 0;
		for (const CSCity::FLotHandleRecord& Record : Got)
		{
			const TArray<FCSCityManualLot>& Lots = Record.Source == 0 ? LotsA : LotsB;
			const bool bRight = Record.bManual && Record.Source < 2 && Lots.IsValidIndex(int32(Record.Address)) && uint64(Lots[int32(Record.Address)].Id) == Record.Id;
			if (!bRight && Wrong++ < 4) AddError(FString::Printf(TEXT("%s: a record of no plot: %s"), *Case, *CSCityLotHandlesGridTests_Describe(Record)));
			Found.Add(TPair<uint32, uint32>(Record.Source, Record.Address));
		}
		TestEqual(Case + TEXT(": records of no plot"), Wrong, 0);
		int32 Missing = 0;
		int32 Extra = 0;
		for (uint32 Source = 0; Source < 2; Source++)
		{
			const TArray<FCSCityManualLot>& Lots = Source == 0 ? LotsA : LotsB;
			for (int32 Slot = 0; Slot < Lots.Num(); Slot++)
			{
				const int32 Want = CSCityLotHandlesGridTests_Expect(Lots[Slot], View);
				const bool bFound = Found.Contains(TPair<uint32, uint32>(Source, uint32(Slot)));
				if (Want == 1 && !bFound && Missing++ < 4) AddError(FString::Printf(TEXT("%s: plot %lld (source %u, slot %d) within reach, not kept"), *Case, Lots[Slot].Id, Source, Slot));
				if (Want == 0 && bFound && Extra++ < 4) AddError(FString::Printf(TEXT("%s: plot %lld (source %u, slot %d) out of reach, kept"), *Case, Lots[Slot].Id, Source, Slot));
			}
		}
		TestEqual(Case + TEXT(": plots within reach not kept"), Missing, 0);
		TestEqual(Case + TEXT(": plots out of reach kept"), Extra, 0);
	};

	// Every record read, each view.
	Scan.SetGridForTest(false);
	TArray<TArray<CSCity::FLotHandleRecord>> Every;
	for (const FCSCityLotHandlesGridTests_View& View : Views)
	{
		TArray<CSCity::FLotHandleRecord>& Got = Every.AddDefaulted_GetRef();
		if (!TestTrue(FString::Printf(TEXT("%s, every record: landed"), View.Name), Run(View, Got))) return false;
		TestTrue(FString::Printf(TEXT("%s, every record: fewer than the most kept (%d)"), View.Name, Got.Num()), Got.Num() < MostOut);
		Check(FString::Printf(TEXT("%s, every record"), View.Name), View, Got);
	}
	TestEqual(TEXT("every record: the index made once"), Scan.IndexBuildsForTest(), 1);
	TestEqual(TEXT("every record: no scan listed buckets"), Scan.GridScansForTest(), 0);

	// The grid's buckets, each view: the same records in the same order.
	Scan.SetGridForTest(true);
	for (int32 V = 0; V < Views.Num(); V++)
	{
		const FCSCityLotHandlesGridTests_View& View = Views[V];
		TArray<CSCity::FLotHandleRecord> Got;
		if (!TestTrue(FString::Printf(TEXT("%s, the grid: landed"), View.Name), Run(View, Got))) return false;
		Compare(View.Name, Every[V], Got);
		AddInfo(FString::Printf(TEXT("%s: %d records"), View.Name, Got.Num()));
	}
	TestEqual(TEXT("the grid: the index made again once (the grid turned on)"), Scan.IndexBuildsForTest(), 2);
	TestEqual(TEXT("the grid: the scans that listed buckets"), Scan.GridScansForTest(), Listed);
	// What every view keeps whatever it reaches: a middle not a number, a top not a number; and the far ones near their views.
	const auto Has = [](const TArray<CSCity::FLotHandleRecord>& Got, int64 Id) { return Got.ContainsByPredicate([Id](const CSCity::FLotHandleRecord& One) { return One.Id == uint64(Id); }); };
	for (int32 V = 0; V < Views.Num(); V++) TestTrue(FString::Printf(TEXT("%s: the plots whose numbers no cell takes kept"), Views[V].Name), Has(Every[V], NaNMiddle) && Has(Every[V], NaNTop));
	TestTrue(TEXT("150 million km out: its plot"), Has(Every[4], FarOut));
	TestTrue(TEXT("past 2^30 cells: its plot"), Has(Every[8], PastCells));
	TestTrue(FString::Printf(TEXT("over the dense block: plots (%d)"), Every[0].Num()), Every[0].Num() > 50);
	// Ties, reaching 1.5 km (every plot of the spread kept): the 50 ids in both tables, each pair as near, the first table's first, side by side.
	int32 Ties = 0;
	const TArray<CSCity::FLotHandleRecord>& Wide = Every[3];
	for (int32 I = 0; I + 1 < Wide.Num(); I++) Ties += Wide[I].Id == Wide[I + 1].Id && Wide[I].Source == 0 && Wide[I + 1].Source == 1 ? 1 : 0;
	TestEqual(TEXT("reaching 1.5 km: one id in both tables, as near, the first table's first"), Ties, 50);

	// A plot put in: the index made again (with the grid), its plot kept, the same as every record's scan.
	FCSCityManualLot Put = CSCityLotHandlesGridTests_Lot(3000000, FVector2D(19000.0, 21000.0), 1200.0, 0.0, 2000.0);
	A->Put(Put);
	TArray<CSCity::FLotHandleRecord> GridAfter;
	if (!TestTrue(TEXT("put in, the grid: landed"), Run(Views[0], GridAfter))) return false;
	TestEqual(TEXT("put in, the grid: the index made again"), Scan.IndexBuildsForTest(), 3);
	TestTrue(TEXT("put in, the grid: its plot kept"), Has(GridAfter, Put.Id));
	Scan.SetGridForTest(false);
	TArray<CSCity::FLotHandleRecord> EveryAfter;
	if (!TestTrue(TEXT("put in, every record: landed"), Run(Views[0], EveryAfter))) return false;
	Compare(TEXT("put in"), EveryAfter, GridAfter);
	TestEqual(TEXT("put in: the index made again once more (the grid turned off)"), Scan.IndexBuildsForTest(), 4);
	TestEqual(TEXT("put in: scans that listed buckets"), Scan.GridScansForTest(), Listed + 1);
	FlushRenderingCommands();
	return true;
}

#endif
