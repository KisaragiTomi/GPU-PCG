#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Algo/Sort.h"
#include "CSCityGroundEnclosure.h"
#include "CSCityGroundRoads.h"
#include "CSRoadMapCpu.h"
#include "CSRoadMapGpu.h"

// The ground's enclosures (CityEditGpu wave 11 T, step 2; CSCityGroundEnclosure.h), on synthetic maps (FRoadMapGpu::WriteSyntheticForTest):
// each road's bits as the GPU makes them are the CPU twin's and the ones written down here, the rims the same set, the counts the same; the
// winding round a point is what the loops say; and an update's block tells the flips (sides or bands changed, or moved with them) and the band
// roads' boxes as they are. Step 3 (City.GroundEnclosureRows): a tile's road rows with them bound are the CPU twin's bit for bit, their codes,
// widths and flags as the roads say, and but for those and the band's own pieces the rows without them, which are as before.

namespace
{
using namespace CSCity;

// The maps' origin: a whole number of 64 m pages away from the world's, as a network's is.
const FVector2D CSCityGroundEnclosureTests_Origin(12800.0, -6400.0);
// A square's side, the roads' half width (cm), the band (cm; the bits do not hang on its width).
constexpr double CSCityGroundEnclosureTests_Side = 10000.0;
constexpr double CSCityGroundEnclosureTests_Half = 300.0;
constexpr float CSCityGroundEnclosureTests_Band = 5000.0f;

// The bits a road is written down with: a rim bounded on its right (going round its bounded side the plane's way: anticlockwise), on its
// left, each with a band on its other side (the user's of 12-16), both sides enclosed, a rim nested within another part (its outside enclosed
// too), a road that closes nothing in (a band both sides).
constexpr uint32 CSCityGroundEnclosureTests_RimRight = GroundEnclosureBit::Ground | GroundEnclosureBit::Right | GroundEnclosureBit::Rim | GroundEnclosureBit::BandLeft;
constexpr uint32 CSCityGroundEnclosureTests_RimLeft = GroundEnclosureBit::Ground | GroundEnclosureBit::Left | GroundEnclosureBit::Rim | GroundEnclosureBit::RimLeft
	| GroundEnclosureBit::BandRight;
constexpr uint32 CSCityGroundEnclosureTests_Inside = GroundEnclosureBit::Ground | GroundEnclosureBit::Left | GroundEnclosureBit::Right;
constexpr uint32 CSCityGroundEnclosureTests_NestedRim = CSCityGroundEnclosureTests_Inside | GroundEnclosureBit::Rim | GroundEnclosureBit::RimLeft;
constexpr uint32 CSCityGroundEnclosureTests_Banded = GroundEnclosureBit::Ground | GroundEnclosureBit::BandLeft | GroundEnclosureBit::BandRight;

struct FCSCityGroundEnclosureTests_Road
{
	uint64 Key = 0;
	uint64 Start = 0;                       // node keys: roads giving one meet there
	uint64 End = 0;
	FVector2D From = FVector2D::ZeroVector; // world cm
	FVector2D To = FVector2D::ZeroVector;
	uint32 Flags = 0;
	uint32 Bits = 0;                        // as written down
};

struct FCSCityGroundEnclosureTests_Case
{
	const TCHAR* Name = TEXT("");
	TArray<FCSCityGroundEnclosureTests_Road> Roads;
	// Bounded faces, outsides, outsides nested, rims, band roads, outsides with rims (each a box in the block).
	uint32 Bounded = 0;
	uint32 Outsides = 0;
	uint32 Nested = 0;
	uint32 Rims = 0;
	uint32 Bands = 0;
	int32 Faces = 0;
	// Points (world cm) and the rims' winding round each.
	TArray<TPair<FVector2D, int32>> Windings;
};

CSRoad::FRoadMapSyntheticRoad CSCityGroundEnclosureTests_Synthetic(const FCSCityGroundEnclosureTests_Road& Road)
{
	CSRoad::FRoadMapSyntheticRoad Out;
	Out.Key = Road.Key;
	Out.StartNode = Road.Start;
	Out.EndNode = Road.End;
	Out.Start = FVector(Road.From, 0.0);
	Out.End = FVector(Road.To, 0.0);
	Out.HalfWidth = CSCityGroundEnclosureTests_Half;
	Out.Flags = Road.Flags;
	return Out;
}

FCSCityGroundEnclosureTests_Road CSCityGroundEnclosureTests_R(uint64 Key, uint64 Start, uint64 End, double X0, double Y0, double X1, double Y1, uint32 Bits, uint32 Flags = 0u)
{
	FCSCityGroundEnclosureTests_Road Out;
	Out.Key = Key;
	Out.Start = Start;
	Out.End = End;
	Out.From = FVector2D(X0, Y0);
	Out.To = FVector2D(X1, Y1);
	Out.Flags = Flags;
	Out.Bits = Bits;
	return Out;
}

// The cases (design.md 8.1 and 10.6): a square; it with a dead end in and one out; two squares sharing a side; a square with a side a
// viaduct; a big square round a small one (going the other way round) and a lone road; a lone road in a square; an open U; a square with a
// hub and four spokes; a lone road.
TArray<FCSCityGroundEnclosureTests_Case> CSCityGroundEnclosureTests_Cases()
{
	constexpr double S = CSCityGroundEnclosureTests_Side;
	constexpr uint32 RR = CSCityGroundEnclosureTests_RimRight;
	constexpr uint32 RL = CSCityGroundEnclosureTests_RimLeft;
	constexpr uint32 In = CSCityGroundEnclosureTests_Inside;
	constexpr uint32 NR = CSCityGroundEnclosureTests_NestedRim;
	constexpr uint32 BB = CSCityGroundEnclosureTests_Banded;
	constexpr uint32 Viaduct = CSRoad::RoadMapFlag::Elevated;
	auto R = [](uint64 Key, uint64 Start, uint64 End, double X0, double Y0, double X1, double Y1, uint32 Bits, uint32 Flags = 0u)
	{
		return CSCityGroundEnclosureTests_R(Key, Start, End, X0, Y0, X1, Y1, Bits, Flags);
	};
	TArray<FCSCityGroundEnclosureTests_Case> Out;
	auto Add = [&Out](const TCHAR* Name, TArray<FCSCityGroundEnclosureTests_Road> Roads, uint32 Bounded, uint32 Outsides, uint32 Nested, uint32 Rims, uint32 Bands, int32 Faces)
	{
		FCSCityGroundEnclosureTests_Case& Case = Out.AddDefaulted_GetRef();
		Case.Name = Name;
		Case.Roads = MoveTemp(Roads);
		Case.Bounded = Bounded;
		Case.Outsides = Outsides;
		Case.Nested = Nested;
		Case.Rims = Rims;
		Case.Bands = Bands;
		Case.Faces = Faces;
	};
	Add(TEXT("square"), { R(1, 101, 102, 0, 0, S, 0, RR), R(2, 102, 103, S, 0, S, S, RR), R(3, 104, 103, 0, S, S, S, RL), R(4, 104, 101, 0, S, 0, 0, RR) },
		1, 1, 0, 4, 4, 1);
	Out.Last().Windings = { { FVector2D(5000.0, 5000.0), 1 }, { FVector2D(-5000.0, 5000.0), 0 }, { FVector2D(5000.0, 15000.0), 0 } };
	Add(TEXT("dead ends"), { R(1, 101, 105, 0, 0, 5000, 0, RR), R(2, 105, 102, 5000, 0, S, 0, RR), R(3, 102, 103, S, 0, S, S, RR), R(4, 104, 103, 0, S, S, S, RL),
		R(5, 104, 101, 0, S, 0, 0, RR), R(6, 105, 106, 5000, 0, 5000, 4000, In), R(7, 103, 107, S, S, 14000, 14000, BB) },
		1, 1, 0, 5, 6, 1);
	Add(TEXT("two squares"), { R(1, 101, 102, 0, 0, S, 0, RR), R(2, 102, 103, S, 0, 2 * S, 0, RR), R(3, 103, 104, 2 * S, 0, 2 * S, S, RR), R(4, 104, 105, 2 * S, S, S, S, RR),
		R(5, 106, 105, 0, S, S, S, RL), R(6, 106, 101, 0, S, 0, 0, RR), R(7, 102, 105, S, 0, S, S, In) },
		2, 1, 0, 6, 6, 1);
	Add(TEXT("a side a viaduct"), { R(1, 101, 102, 0, 0, S, 0, BB), R(2, 102, 103, S, 0, S, S, BB), R(3, 104, 103, 0, S, S, S, 0u, Viaduct),
		R(4, 104, 101, 0, S, 0, 0, BB) },
		0, 1, 0, 0, 3, 0);
	Add(TEXT("big and small"), { R(1, 101, 102, 0, 0, S, 0, RR), R(2, 102, 103, S, 0, S, S, RR), R(3, 103, 104, S, S, 0, S, RR), R(4, 104, 101, 0, S, 0, 0, RR),
		R(5, 105, 106, 3000, 3000, 3000, 7000, NR), R(6, 106, 107, 3000, 7000, 7000, 7000, NR), R(7, 107, 108, 7000, 7000, 7000, 3000, NR),
		R(8, 108, 105, 7000, 3000, 3000, 3000, NR), R(9, 109, 110, 1000, 8500, 9000, 8500, In) },
		2, 3, 2, 8, 4, 2);
	Out.Last().Windings = { { FVector2D(5000.0, 5000.0), 2 }, { FVector2D(1500.0, 1500.0), 1 }, { FVector2D(20000.0, 5000.0), 0 } };
	Add(TEXT("a lone road in a square"), { R(1, 101, 102, 0, 0, S, 0, RR), R(2, 102, 103, S, 0, S, S, RR), R(3, 103, 104, S, S, 0, S, RR), R(4, 104, 101, 0, S, 0, 0, RR),
		R(5, 105, 106, 2000, 5000, 8000, 5000, In) },
		1, 2, 1, 4, 4, 1);
	Add(TEXT("open U"), { R(1, 101, 102, 0, S, 0, 0, BB), R(2, 102, 103, 0, 0, S, 0, BB), R(3, 103, 104, S, 0, S, S, BB) },
		0, 1, 0, 0, 3, 0);
	Add(TEXT("star"), { R(1, 101, 102, 0, 0, S, 0, RR), R(2, 102, 103, S, 0, S, S, RR), R(3, 103, 104, S, S, 0, S, RR), R(4, 104, 101, 0, S, 0, 0, RR),
		R(5, 105, 101, 5000, 5000, 0, 0, In), R(6, 105, 102, 5000, 5000, S, 0, In), R(7, 105, 103, 5000, 5000, S, S, In), R(8, 105, 104, 5000, 5000, 0, S, In) },
		4, 1, 0, 4, 4, 1);
	Out.Last().Windings = { { FVector2D(2500.0, 1000.0), 1 }, { FVector2D(5000.0, -1000.0), 0 } };
	Add(TEXT("a lone road"), { R(1, 101, 102, 0, 0, S, 0, BB) },
		0, 1, 0, 0, 1, 0);
	return Out;
}

// A point (world cm) in a map's frame, as the shaders take it.
FVector2f CSCityGroundEnclosureTests_InFrame(const FVector2D& World)
{
	return FVector2f(World - CSCityGroundEnclosureTests_Origin);
}

// A straight road's box as its record holds it (RoadMapSyntheticRecordForTest: its edges' control points), world cm, for roads along x or y.
FBox2D CSCityGroundEnclosureTests_Box(const FVector2D& From, const FVector2D& To)
{
	const FVector2D Way = (To - From).GetSafeNormal();
	const FVector2D Off(Way.Y * CSCityGroundEnclosureTests_Half, -Way.X * CSCityGroundEnclosureTests_Half);
	FBox2D Box(ForceInit);
	for (const FVector2D& P : { From + Off, From - Off, To + Off, To - Off }) Box += P;
	return Box;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundEnclosureFacesTest, "PCGPlugins.CSRoadNet.City.GroundEnclosureFaces",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundEnclosureFacesTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	// The one place that says which sides grow a band, as the user put it: every side of a ground road that is not enclosed (12-07: a road that
	// closes nothing in, both; 12-16: a rim of a network's outside, the side away from what it bounds).
	TestEqual(TEXT("a road that closes nothing in grows a band both sides"), int32(GroundEnclosureBandSidesCpu(GroundEnclosureBit::Ground)),
		int32(GroundEnclosureBit::BandLeft | GroundEnclosureBit::BandRight));
	TestEqual(TEXT("a rim bounded on its right grows one on its left"),
		int32(GroundEnclosureBandSidesCpu(GroundEnclosureBit::Ground | GroundEnclosureBit::Right | GroundEnclosureBit::Rim)), int32(GroundEnclosureBit::BandLeft));
	TestEqual(TEXT("a rim bounded on its left grows one on its right"),
		int32(GroundEnclosureBandSidesCpu(GroundEnclosureBit::Ground | GroundEnclosureBit::Left | GroundEnclosureBit::Rim | GroundEnclosureBit::RimLeft)),
		int32(GroundEnclosureBit::BandRight));
	TestEqual(TEXT("a road with both sides enclosed grows none"), int32(GroundEnclosureBandSidesCpu(CSCityGroundEnclosureTests_Inside)), 0);
	TestEqual(TEXT("a rim nested within another part grows none"), int32(GroundEnclosureBandSidesCpu(CSCityGroundEnclosureTests_NestedRim)), 0);
	TestEqual(TEXT("no ground road grows none"), int32(GroundEnclosureBandSidesCpu(0u)), 0);

	for (const FCSCityGroundEnclosureTests_Case& Case : CSCityGroundEnclosureTests_Cases())
	{
		FRoadMapGpu Map(CSCityGroundEnclosureTests_Origin);
		TArray<FRoadMapSyntheticRoad> Put;
		for (const FCSCityGroundEnclosureTests_Road& Road : Case.Roads) Put.Add(CSCityGroundEnclosureTests_Synthetic(Road));
		Map.WriteSyntheticForTest(Put);
		if (!TestTrue(*FString::Printf(TEXT("%s: the mirror caught up"), Case.Name), Map.CatchUpMirror())) continue;
		const FRoadMapMirror& Mirror = Map.GetMirror();
		const TSharedRef<FGroundEnclosureGpu, ESPMode::ThreadSafe> Gpu = MakeShared<FGroundEnclosureGpu, ESPMode::ThreadSafe>(CSCityGroundEnclosureTests_Band);
		const FGroundEnclosureRead Read = ReadGroundEnclosureForTest(Gpu, Map.GetData());
		const TArray<FGroundEnclosureLanded> Landed = Gpu->TakeLanded(true);
		FGroundEnclosureCpu Cpu;
		Cpu.Band = CSCityGroundEnclosureTests_Band;
		Cpu.Build(Mirror);

		// Each slot's bits the CPU's, each road's as written down.
		if (!TestEqual(*FString::Printf(TEXT("%s: the GPU's slots"), Case.Name), Read.Bits.Num(), int32(Mirror.RoadSlots))) continue;
		TestEqual(*FString::Printf(TEXT("%s: the CPU's slots"), Case.Name), Cpu.Bits.Num(), int32(Mirror.RoadSlots));
		int32 Differ = 0;
		for (int32 Slot = 0; Slot < Read.Bits.Num() && Slot < Cpu.Bits.Num(); Slot++)
		{
			if (Read.Bits[Slot] == Cpu.Bits[Slot] || Differ++ >= 8) continue;
			AddError(FString::Printf(TEXT("%s: slot %d's bits: GPU %u, CPU %u"), Case.Name, Slot, Read.Bits[Slot], Cpu.Bits[Slot]));
		}
		for (const FCSCityGroundEnclosureTests_Road& Road : Case.Roads)
		{
			const int32 Slot = Map.SlotOf(Road.Key);
			if (!TestTrue(*FString::Printf(TEXT("%s: road %llu in the map"), Case.Name, Road.Key), Read.Bits.IsValidIndex(Slot))) continue;
			TestEqual(*FString::Printf(TEXT("%s: road %llu's bits"), Case.Name, Road.Key), int32(Read.Bits[Slot]), int32(Road.Bits));
			// What the rows will keep with its outer edges (CodeOfBorder): its right edge (1) its right side's, its left edge (0) its left's; the
			// right edge a strip's right curve, its band's way out its pieces' left (OutLeft), the left edge's their right.
			const uint32 BandCode = (Road.Bits & GroundEnclosureBit::BandRight) != 0u ? GroundEnclosureCode::Band | GroundEnclosureCode::OutLeft : 0u;
			TestEqual(*FString::Printf(TEXT("%s: road %llu's right edge"), Case.Name, Road.Key), int32(Cpu.CodeOfBorder(uint32(Slot), 1u)),
				int32(((Road.Bits & GroundEnclosureBit::Right) != 0u ? GroundEnclosureCode::Enclosed : 0u) | BandCode));
			TestEqual(*FString::Printf(TEXT("%s: road %llu's left edge"), Case.Name, Road.Key), int32(Cpu.CodeOfBorder(uint32(Slot), 0u)),
				int32(((Road.Bits & GroundEnclosureBit::Left) != 0u ? GroundEnclosureCode::Enclosed : 0u) | ((Road.Bits & GroundEnclosureBit::BandLeft) != 0u ? GroundEnclosureCode::Band : 0u)));
		}

		// The rims: the same set (the GPU lists them in whatever order its atomics took).
		TArray<uint32> GpuRims = Read.Rims;
		TArray<uint32> CpuRims = Cpu.Rims;
		GpuRims.Sort();
		CpuRims.Sort();
		TestTrue(*FString::Printf(TEXT("%s: the GPU's rims the CPU's"), Case.Name), GpuRims == CpuRims);
		TestEqual(*FString::Printf(TEXT("%s: rims"), Case.Name), CpuRims.Num(), int32(Case.Rims));

		// The winding round points the loops close round.
		for (const TPair<FVector2D, int32>& Probe : Case.Windings)
		{
			TestEqual(*FString::Printf(TEXT("%s: winding round (%.0f, %.0f)"), Case.Name, Probe.Key.X, Probe.Key.Y), Cpu.WindingAt(Mirror, CSCityGroundEnclosureTests_InFrame(Probe.Key)),
				Probe.Value);
		}

		// The block: one update, a first; its counts the CPU's and as written down; a box an outside with rims, a box a band road.
		if (!TestEqual(*FString::Printf(TEXT("%s: updates landed"), Case.Name), Landed.Num(), 1) || !TestTrue(*FString::Printf(TEXT("%s: its block read"), Case.Name), Landed[0].bRead)) continue;
		const FGroundEnclosureLanded& Block = Landed[0];
		TestTrue(*FString::Printf(TEXT("%s: a first"), Case.Name), Block.bFirst);
		TestTrue(*FString::Printf(TEXT("%s: the map's serial"), Case.Name), Block.Serial == Map.GetSerial());
		const uint32 Expected[GroundEnclosureStat::Num] = { 0u, 0u, Case.Bounded, Case.Outsides, Case.Nested, Case.Rims, 0u, 0u, Case.Bands, 0u };
		for (int32 Stat = 0; Stat < GroundEnclosureStat::Num; Stat++)
		{
			TestEqual(*FString::Printf(TEXT("%s: count %d, the GPU's the CPU's"), Case.Name, Stat), int32(Block.Stats[Stat]), int32(Cpu.Stats[Stat]));
			TestEqual(*FString::Printf(TEXT("%s: count %d"), Case.Name, Stat), int32(Block.Stats[Stat]), int32(Expected[Stat]));
		}
		TestEqual(*FString::Printf(TEXT("%s: outsides with rims"), Case.Name), Block.Faces.Num(), Case.Faces);
		TestEqual(*FString::Printf(TEXT("%s: band roads"), Case.Name), Block.Bands.Num(), int32(Case.Bands));
		TestTrue(*FString::Printf(TEXT("%s: nothing left on its way"), Case.Name), !Gpu->HasPending());
	}
	// The flips through five updates of one map: an open U and a far road (a first: all four grow bands), the U closed (its rims grow theirs
	// outwards), the far road moved, the square moved 10 m along x, a side taken out. World cm; a road's box its edges' (half width either side,
	// nothing past its ends).
	{
		constexpr double S = CSCityGroundEnclosureTests_Side;
		FRoadMapGpu Map(CSCityGroundEnclosureTests_Origin);
		const TSharedRef<FGroundEnclosureGpu, ESPMode::ThreadSafe> Gpu = MakeShared<FGroundEnclosureGpu, ESPMode::ThreadSafe>(CSCityGroundEnclosureTests_Band);
		const FCSCityGroundEnclosureTests_Road R1 = CSCityGroundEnclosureTests_R(1, 101, 102, 0, 0, S, 0, 0u);
		const FCSCityGroundEnclosureTests_Road R2 = CSCityGroundEnclosureTests_R(2, 102, 103, S, 0, S, S, 0u);
		const FCSCityGroundEnclosureTests_Road R3 = CSCityGroundEnclosureTests_R(3, 104, 103, 0, S, S, S, 0u);
		const FCSCityGroundEnclosureTests_Road R4 = CSCityGroundEnclosureTests_R(4, 104, 101, 0, S, 0, 0, 0u);
		const FCSCityGroundEnclosureTests_Road Far = CSCityGroundEnclosureTests_R(5, 105, 106, 40000, 0, 50000, 0, 0u);
		const FCSCityGroundEnclosureTests_Road FarMoved = CSCityGroundEnclosureTests_R(5, 105, 106, 40000, 20000, 50000, 20000, 0u);
		// The square 10 m along x, on nodes of their own.
		auto Shifted = [](FCSCityGroundEnclosureTests_Road Road)
		{
			Road.From.X += 1000.0;
			Road.To.X += 1000.0;
			Road.Start += 100u;
			Road.End += 100u;
			return Road;
		};
		auto BoxOf = [](std::initializer_list<FCSCityGroundEnclosureTests_Road> Roads)
		{
			FBox2D Box(ForceInit);
			for (const FCSCityGroundEnclosureTests_Road& Road : Roads) Box += CSCityGroundEnclosureTests_Box(Road.From, Road.To);
			return Box;
		};
		auto Same = [this](const FString& What, const FBox2D& Actual, const FBox2D& Expected)
		{
			const bool bSame = Actual.bIsValid == Expected.bIsValid && (!Actual.bIsValid || (Actual.Min == Expected.Min && Actual.Max == Expected.Max));
			if (bSame) return;
			AddError(FString::Printf(TEXT("%s: (%.0f, %.0f) - (%.0f, %.0f)%s, not (%.0f, %.0f) - (%.0f, %.0f)%s"), *What, Actual.Min.X, Actual.Min.Y, Actual.Max.X, Actual.Max.Y,
				Actual.bIsValid ? TEXT("") : TEXT(" (none)"), Expected.Min.X, Expected.Min.Y, Expected.Max.X, Expected.Max.Y, Expected.bIsValid ? TEXT("") : TEXT(" (none)")));
		};
		// An update (Put written, Remove's keys taken out), the enclosure brought up to it and its block landed: whether it came back.
		auto Step = [&](const TCHAR* Name, std::initializer_list<FCSCityGroundEnclosureTests_Road> Put, TArray<uint64> Remove, FGroundEnclosureLanded& Out)
		{
			TArray<FRoadMapSyntheticRoad> Roads;
			for (const FCSCityGroundEnclosureTests_Road& Road : Put) Roads.Add(CSCityGroundEnclosureTests_Synthetic(Road));
			Map.WriteSyntheticForTest(Roads, Remove);
			Gpu->Enqueue(Map.GetData());
			TArray<FGroundEnclosureLanded> Landed = Gpu->TakeLanded(true);
			if (!TestEqual(*FString::Printf(TEXT("flips, %s: updates landed"), Name), Landed.Num(), 1) || !TestTrue(*FString::Printf(TEXT("flips, %s: read"), Name), Landed[0].bRead)) return false;
			TestTrue(*FString::Printf(TEXT("flips, %s: the map's serial"), Name), Landed[0].Serial == Map.GetSerial());
			Out = MoveTemp(Landed[0]);
			return true;
		};
		// The band roads' boxes, in any order.
		auto SameBands = [this, &Same](const TCHAR* Name, const FGroundEnclosureLanded& Block, std::initializer_list<FBox2D> Expected)
		{
			if (!TestEqual(*FString::Printf(TEXT("flips, %s: band roads"), Name), Block.Bands.Num(), int32(Expected.size()))) return;
			for (const FBox2D& Box : Expected)
			{
				const bool bFound = Block.Bands.ContainsByPredicate([&Box](const FBox2D& Band) { return Band.Min == Box.Min && Band.Max == Box.Max; });
				if (!bFound) AddError(FString::Printf(TEXT("flips, %s: no band road's box (%.0f, %.0f) - (%.0f, %.0f)"), Name, Box.Min.X, Box.Min.Y, Box.Max.X, Box.Max.Y));
			}
		};
		FGroundEnclosureLanded Block;
		if (Step(TEXT("open"), { R1, R2, R3, Far }, {}, Block))
		{
			TestTrue(TEXT("flips, open: a first"), Block.bFirst);
			Same(TEXT("flips, open: the flips"), Block.Flips, BoxOf({ R1, R2, R3, Far }));
			Same(TEXT("flips, open: the band roads"), Block.Banded, BoxOf({ R1, R2, R3, Far }));
			SameBands(TEXT("open"), Block, { BoxOf({ R1 }), BoxOf({ R2 }), BoxOf({ R3 }), BoxOf({ Far }) });
			TestEqual(TEXT("flips, open: outsides with rims"), Block.Faces.Num(), 0);
		}
		if (Step(TEXT("closed"), { R4 }, {}, Block))
		{
			TestFalse(TEXT("flips, closed: not a first"), Block.bFirst);
			Same(TEXT("flips, closed: the flips"), Block.Flips, FBox2D(FVector2D(-300.0, -300.0), FVector2D(10300.0, 10300.0)));
			Same(TEXT("flips, closed: the rims"), Block.Rimmed, BoxOf({ R1, R2, R3, R4 }));
			if (TestEqual(TEXT("flips, closed: outsides with rims"), Block.Faces.Num(), 1)) Same(TEXT("flips, closed: the outside's box"), Block.Faces[0], BoxOf({ R1, R2, R3, R4 }));
			SameBands(TEXT("closed"), Block, { BoxOf({ R1 }), BoxOf({ R2 }), BoxOf({ R3 }), BoxOf({ R4 }), BoxOf({ Far }) });
		}
		if (Step(TEXT("far road moved"), { FarMoved }, {}, Block))
		{
			Same(TEXT("flips, far road moved: the flips"), Block.Flips, BoxOf({ Far, FarMoved }));
			SameBands(TEXT("far road moved"), Block, { BoxOf({ R1 }), BoxOf({ R2 }), BoxOf({ R3 }), BoxOf({ R4 }), BoxOf({ FarMoved }) });
			TestEqual(TEXT("flips, far road moved: outsides with rims"), Block.Faces.Num(), 1);
		}
		if (Step(TEXT("square moved"), { Shifted(R1), Shifted(R2), Shifted(R3), Shifted(R4) }, {}, Block))
		{
			Same(TEXT("flips, square moved: the flips"), Block.Flips, FBox2D(FVector2D(-300.0, -300.0), FVector2D(11300.0, 10300.0)));
			if (TestEqual(TEXT("flips, square moved: outsides with rims"), Block.Faces.Num(), 1))
			{
				Same(TEXT("flips, square moved: the outside's box"), Block.Faces[0], BoxOf({ Shifted(R1), Shifted(R2), Shifted(R3), Shifted(R4) }));
			}
		}
		if (Step(TEXT("side taken out"), {}, { R4.Key }, Block))
		{
			Same(TEXT("flips, side taken out: the flips"), Block.Flips, FBox2D(FVector2D(700.0, -300.0), FVector2D(11300.0, 10300.0)));
			Same(TEXT("flips, side taken out: the rims"), Block.Rimmed, FBox2D(ForceInit));
			TestEqual(TEXT("flips, side taken out: outsides with rims"), Block.Faces.Num(), 0);
			SameBands(TEXT("side taken out"), Block, { BoxOf({ Shifted(R1) }), BoxOf({ Shifted(R2) }), BoxOf({ Shifted(R3) }), BoxOf({ FarMoved }) });
			Same(TEXT("flips, side taken out: the band roads"), Block.Banded, BoxOf({ Shifted(R1), Shifted(R2), Shifted(R3), FarMoved }));
		}
	}
	return true;
}

namespace
{
using namespace CSCity;

// The ground tiles the rows are read for: 64 m (32 m from the middle; the window 47 m, a 3 m road's reach 50 m, its band's 100 m).
constexpr double CSCityGroundEnclosureTests_TileCm = 6400.0;

// A tile the rows are read for: its middle (world cm), what the rows tell of its window (GroundRoadFlag::Enclosed, Open), and the codes its
// pieces come with (a bit a code, 1 << code: 0 open, 1 enclosed, 2 open with a band, 6 the band's only; 10 and 14 those two on a strip's right
// curve, the band's way out their left).
struct FCSCityGroundEnclosureTests_Probe
{
	const TCHAR* Name = TEXT("");
	FVector2D Middle = FVector2D::ZeroVector;
	uint32 Flags = 0;
	uint32 Codes = 0;
};

struct FCSCityGroundEnclosureTests_RowsCase
{
	const TCHAR* Name = TEXT("");
	TArray<FCSCityGroundEnclosureTests_Road> Roads;
	TArray<FCSCityGroundEnclosureTests_Probe> Probes;
};

// Whether two reads of a tile's rows are the same bit for bit (else the first difference, in What).
bool CSCityGroundEnclosureTests_SameRows(const FGroundRoadRowsRead& A, const FGroundRoadRowsRead& B, FString& What)
{
	for (uint32 Word = 0; Word < GroundRoadInfoWords; Word++)
	{
		if (A.Info[Word] == B.Info[Word]) continue;
		What = FString::Printf(TEXT("info word %u: %u, not %u"), Word, A.Info[Word], B.Info[Word]);
		return false;
	}
	auto Same = [&What](const TCHAR* Name, const TArray<FVector4f>& X, const TArray<FVector4f>& Y)
	{
		if (X.Num() != Y.Num())
		{
			What = FString::Printf(TEXT("%s: %d rows, not %d"), Name, X.Num(), Y.Num());
			return false;
		}
		for (int32 Row = 0; Row < X.Num(); Row++)
		{
			if (FMemory::Memcmp(&X[Row], &Y[Row], sizeof(FVector4f)) == 0) continue;
			What = FString::Printf(TEXT("%s, row %d: (%.3f, %.3f, %.3f, %.3f), not (%.3f, %.3f, %.3f, %.3f)"), Name, Row, X[Row].X, X[Row].Y, X[Row].Z, X[Row].W, Y[Row].X, Y[Row].Y,
				Y[Row].Z, Y[Row].W);
			return false;
		}
		return true;
	};
	return Same(TEXT("quads"), A.Surfaces, B.Surfaces) && Same(TEXT("pieces"), A.Borders, B.Borders);
}

// The maps and their tiles (design.md 10.6): a lone road (a tile on it, one beside it that only its band reaches, one past the band); a square
// of 200 m (a tile across a side: its inner edge's pieces enclosed, its outer edge's the band's, each straight edge one piece through the
// reach; one outside that only the rims' band reaches; one inside and one outside with no road near: told by the winding); an open U (a tile
// in it, its far side's pieces the band's only). No middle, window or reach lies on a piece's line.
TArray<FCSCityGroundEnclosureTests_RowsCase> CSCityGroundEnclosureTests_RowsCases()
{
	constexpr double S = CSCityGroundEnclosureTests_Side;
	constexpr uint32 Enclosed = GroundRoadFlag::Enclosed;
	constexpr uint32 Open = GroundRoadFlag::Open;
	constexpr uint32 C0 = 1u << 0;
	constexpr uint32 C1 = 1u << GroundEnclosureCode::Enclosed;
	constexpr uint32 C2 = 1u << GroundEnclosureCode::Band;
	constexpr uint32 C6 = 1u << (GroundEnclosureCode::Band | GroundEnclosureCode::BandOnly);
	constexpr uint32 C10 = 1u << (GroundEnclosureCode::Band | GroundEnclosureCode::OutLeft);
	constexpr uint32 C14 = 1u << (GroundEnclosureCode::Band | GroundEnclosureCode::BandOnly | GroundEnclosureCode::OutLeft);
	auto R = [](uint64 Key, uint64 Start, uint64 End, double X0, double Y0, double X1, double Y1)
	{
		return CSCityGroundEnclosureTests_R(Key, Start, End, X0, Y0, X1, Y1, 0u);
	};
	auto Probe = [](const TCHAR* Name, double X, double Y, uint32 Flags, uint32 Codes)
	{
		FCSCityGroundEnclosureTests_Probe Out;
		Out.Name = Name;
		Out.Middle = FVector2D(X, Y);
		Out.Flags = Flags;
		Out.Codes = Codes;
		return Out;
	};
	TArray<FCSCityGroundEnclosureTests_RowsCase> Out;
	auto Add = [&Out](const TCHAR* Name, TArray<FCSCityGroundEnclosureTests_Road> Roads, TArray<FCSCityGroundEnclosureTests_Probe> Probes)
	{
		FCSCityGroundEnclosureTests_RowsCase& Case = Out.AddDefaulted_GetRef();
		Case.Name = Name;
		Case.Roads = MoveTemp(Roads);
		Case.Probes = MoveTemp(Probes);
	};
	// Along x, its right edges (a strip's right curve, OutLeft) at +y.
	Add(TEXT("a lone road"), { R(1, 101, 102, 0, 0, S, 0) },
		{ Probe(TEXT("on it"), 5000, 0, Open, C2 | C10), Probe(TEXT("beside it, in its band only"), 5000, 7000, Open, C6 | C14), Probe(TEXT("past its band"), 5000, 20000, Open, 0u) });
	Add(TEXT("a square"), { R(1, 101, 102, 0, 0, 2 * S, 0), R(2, 102, 103, 2 * S, 0, 2 * S, 2 * S), R(3, 104, 103, 0, 2 * S, 2 * S, 2 * S), R(4, 104, 101, 0, 2 * S, 0, 0) },
		{ Probe(TEXT("across a side"), S, 0, Enclosed | Open, C1 | C2), Probe(TEXT("outside, in the rims' band only"), S, -8000, Open, C6),
			Probe(TEXT("inside, no road near"), S, S, Enclosed, 0u), Probe(TEXT("outside, no road near"), S, -1.5 * S, Open, 0u) });
	// Its far side's pieces (both edges) the band's only.
	Add(TEXT("an open U"), { R(1, 101, 102, 0, S, 0, 0), R(2, 102, 103, 0, 0, S, 0), R(3, 103, 104, S, 0, S, S) },
		{ Probe(TEXT("in it"), 4000, 4000, Open, C2 | C10 | C6 | C14) });
	return Out;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundEnclosureRowsTest, "PCGPlugins.CSRoadNet.City.GroundEnclosureRows",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundEnclosureRowsTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	constexpr double TileCm = CSCityGroundEnclosureTests_TileCm;
	constexpr float Band = CSCityGroundEnclosureTests_Band;
	constexpr uint32 Told = GroundRoadFlag::Enclosed | GroundRoadFlag::Open;
	const FUintVector2 Room(GroundRoadRowsMax, GroundRoadRowsMax);
	for (const FCSCityGroundEnclosureTests_RowsCase& Case : CSCityGroundEnclosureTests_RowsCases())
	{
		FRoadMapGpu Map(CSCityGroundEnclosureTests_Origin);
		TArray<FRoadMapSyntheticRoad> Put;
		for (const FCSCityGroundEnclosureTests_Road& Road : Case.Roads) Put.Add(CSCityGroundEnclosureTests_Synthetic(Road));
		Map.WriteSyntheticForTest(Put);
		if (!TestTrue(*FString::Printf(TEXT("%s: the mirror caught up"), Case.Name), Map.CatchUpMirror())) continue;
		const FRoadMapMirror& Mirror = Map.GetMirror();
		const TSharedPtr<FGroundEnclosureGpu, ESPMode::ThreadSafe> Gpu = MakeShared<FGroundEnclosureGpu, ESPMode::ThreadSafe>(Band);
		FGroundEnclosureCpu Twin;
		Twin.Band = Band;
		Twin.Build(Mirror);
		for (const FCSCityGroundEnclosureTests_Probe& Probe : Case.Probes)
		{
			const FString At = FString::Printf(TEXT("%s, %s"), Case.Name, Probe.Name);
			FString What;
			// None bound: the GPU's rows the twin's, no piece with a code or a width, nothing told.
			const FGroundRoadRowsRead Off = ReadGroundRoadRowsForTest(Map.GetData(), Probe.Middle, TileCm);
			if (!CSCityGroundEnclosureTests_SameRows(Off, GroundRoadRowsCpu(Mirror, Probe.Middle, TileCm), What)) AddError(FString::Printf(TEXT("%s, none bound: the GPU's rows not the twin's: %s"), *At, *What));
			int32 Marked = 0;
			for (const FVector4f& Row : Off.Borders) Marked += Row.W != 0.0f ? 1 : 0;
			TestEqual(*FString::Printf(TEXT("%s, none bound: pieces' rows with a code or a width"), *At), Marked, 0);
			TestEqual(*FString::Printf(TEXT("%s, none bound: told"), *At), int32(Off.Info[6] & Told), 0);

			// Bound: the GPU's rows the twin's, bit for bit.
			const FGroundRoadRowsRead On = ReadGroundRoadRowsForTest(Map.GetData(), Probe.Middle, TileCm, Room, Gpu);
			if (!CSCityGroundEnclosureTests_SameRows(On, GroundRoadRowsCpu(Mirror, Probe.Middle, TileCm, &Twin), What)) AddError(FString::Printf(TEXT("%s, bound: the GPU's rows not the twin's: %s"), *At, *What));
			TestEqual(*FString::Printf(TEXT("%s, bound: told"), *At), int32(On.Info[6] & Told), int32(Probe.Flags));
			// Its pieces' codes, each with its width; those within the reach, their codes and widths taken out, are the rows without them.
			uint32 Codes = 0u;
			FGroundRoadRowsRead Near;
			Near.Surfaces = On.Surfaces;
			FMemory::Memcpy(Near.Info, Off.Info, sizeof(Near.Info));
			for (int32 Row = 0; Row + 1 < On.Borders.Num(); Row += 2)
			{
				const FVector4f& A = On.Borders[Row];
				const FVector4f& B = On.Borders[Row + 1];
				const uint32 Code = uint32(A.W);
				Codes |= 1u << FMath::Min(Code, 31u);
				const float Wide = (Code & GroundEnclosureCode::Band) != 0u ? Band : 0.0f;
				if (B.W != Wide) AddError(FString::Printf(TEXT("%s, bound: piece %d (code %u) with a width of %.1f, not %.1f"), *At, Row / 2, Code, B.W, Wide));
				if ((Code & GroundEnclosureCode::BandOnly) != 0u) continue;
				Near.Borders.Add(FVector4f(A.X, A.Y, A.Z, 0.0f));
				Near.Borders.Add(FVector4f(B.X, B.Y, B.Z, 0.0f));
			}
			TestEqual(*FString::Printf(TEXT("%s, bound: the codes its pieces come with"), *At), int32(Codes), int32(Probe.Codes));
			if (!CSCityGroundEnclosureTests_SameRows(Near, Off, What)) AddError(FString::Printf(TEXT("%s, bound: but for the band's own pieces, not the rows without: %s"), *At, *What));
			// The info as without them: the band's own pieces counted, no part of the z range; the flags but the two told the same.
			const int32 BandOnly = (On.Borders.Num() - Near.Borders.Num()) / 2;
			const int32 Expected[7] = { int32(Off.Info[0]), int32(Off.Info[1]) + BandOnly, int32(Off.Info[2]), int32(Off.Info[3]) + BandOnly, int32(Off.Info[4]), int32(Off.Info[5]),
				int32(Off.Info[6] | Probe.Flags) };
			for (int32 Word = 0; Word < 7; Word++) TestEqual(*FString::Printf(TEXT("%s, bound: info word %d"), *At, Word), int32(On.Info[Word]), Expected[Word]);
		}
	}
	return true;
}

#endif
