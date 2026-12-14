#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityFieldActor.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"

// CityEditGpu B6 (CSCityFacade.h, "One write, every bank"): a write's buildings are prepared once whatever its banks, each bank runs its
// own buildings only, the GPU rounds every building to its own bank's kit, and the box a bank's modules may fill is merged on the GPU.

namespace
{
// A box kit of walls, windows, doors, corners, a parapet and a roof: Bay and Storey as asked, the ground storey Ground high (0: Storey).
CSCity::FFacadeKitShape CSCityFacadeBankTests_Kit(double Bay, double Storey, double Ground)
{
	using CSCity::EFacadeSlot;
	CSCity::FFacadeKitShape Kit;
	for (int32 Slot = 0; Slot <= int32(EFacadeSlot::GroundWindow); Slot++) Kit.bHas[Slot] = true;
	Kit.Bay = Bay;
	Kit.Storey = Storey;
	Kit.Ground = Ground;
	Kit.Parapet = 110.0;
	for (const EFacadeSlot Slot : { EFacadeSlot::Wall, EFacadeSlot::Window, EFacadeSlot::Door, EFacadeSlot::GroundWall, EFacadeSlot::GroundWindow }) Kit.Bounds[int32(Slot)] = FBox(FVector(0.0, -50.0, 0.0), FVector(Bay, 0.0, Storey));
	Kit.Bounds[int32(EFacadeSlot::Parapet)] = FBox(FVector(0.0, -40.0, 0.0), FVector(Bay, 0.0, 110.0));
	Kit.Bounds[int32(EFacadeSlot::Roof)] = FBox(FVector(0.0, 0.0, -20.0), FVector(Bay, Bay, 0.0));
	Kit.Bounds[int32(EFacadeSlot::CornerInner)] = FBox(FVector(0.0, 0.0, 0.0), FVector(100.0, 100.0, Storey));
	Kit.Bounds[int32(EFacadeSlot::Corner)] = FBox(FVector(0.0, -40.0, 0.0), FVector(40.0, 0.0, Storey));
	return Kit;
}

// A building of Width x Depth x Height cm, its front +Y, its base at (X, Y).
CSCity::FFacadeBuilding CSCityFacadeBankTests_Building(double X, double Y, double Width, double Depth, double Height, uint32 Seed)
{
	CSCity::FFacadeBuilding Building;
	Building.Block.Base = FVector(X, Y, 0.0);
	Building.Block.Front = FVector2D(0.0, 1.0);
	Building.Block.Width = Width;
	Building.Block.Depth = Depth;
	Building.Block.Height = Height;
	Building.Seed = Seed;
	return Building;
}

// The box the CPU used to give a bank's components for a building (WriteFacade's loop before CityEditGpu B6), relative to the origin, by the
// CPU's own rounding of the storeys.
FBox CSCityFacadeBankTests_CpuBox(const CSCity::FFacadeKitShape& Shape, const CSCity::FFacadeBuilding& Building)
{
	using CSCity::EFacadeSlot;
	const CSCity::FBlock& Block = Building.Block;
	const FVector Base = Block.Base;
	const FVector2D Front = Block.Front.GetSafeNormal();
	const int32 Storeys = FMath::Max(FMath::RoundToInt32(Block.Height / Shape.Storey), 1);
	const double Room = Shape.bHas[int32(EFacadeSlot::Platform)] && !Building.bAirborne ? Building.FrontRoom : 0.0;
	const FVector2D Half = FVector2D(FMath::Abs(Front.Y) * Block.Width + FMath::Abs(Front.X) * Block.Depth, FMath::Abs(Front.X) * Block.Width + FMath::Abs(Front.Y) * Block.Depth) * 0.5 + FVector2D(Room);
	double Low = -(FMath::Abs(Building.Drop) + FMath::Abs(Building.DropX) * Block.Width + FMath::Abs(Building.DropY) * (Block.Depth + Building.FrontRoom) + Shape.PlinthSink);
	double Top = Shape.StoreyBase(Storeys) + Shape.Parapet;
	if (Building.bAirborne)
	{
		const double Lift = Shape.StoreyBase(FMath::Clamp(Building.AirStorey, 0, 7));
		Low = Lift - 100.0;
		Top = Lift + Storeys * Shape.Storey + Shape.Parapet;
	}
	const FBox Box(FVector(Base.X - Half.X, Base.Y - Half.Y, Base.Z + Low), FVector(Base.X + Half.X, Base.Y + Half.Y, Base.Z + Top));
	return Box.ExpandBy(200.0 + (Shape.Attach.IsOn() ? double(Shape.Attach.Reach) : 0.0));
}
}

// Three banks of different kits (bays, storeys, ground storeys, stacking odds) over three painted stretches: one prepare pass for the write;
// each bank has the buildings that voted for it, as many threads as their bays, and the modules each of them gets alone from its kit; the
// massing of every building is its own bank's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeBanksOnceTest, "PCGPlugins.CSRoadNet.City.FacadeBanksOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeBanksOnceTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	TArray<FFacadeKitShape> Banks;
	Banks.Add(CSCityFacadeBankTests_Kit(300.0, 400.0, 450.0));
	Banks.Add(CSCityFacadeBankTests_Kit(250.0, 350.0, 0.0));
	Banks.Add(CSCityFacadeBankTests_Kit(400.0, 420.0, 500.0));
	Banks[2].SetbackChance = 1.0f;
	Banks[2].MinSetbackStoreys = 2;
	// Three rows of four buildings, 60 m apart (nothing of one reaches another), the second row painted style 1, the third style 2.
	TArray<FFacadeBuilding> Buildings;
	TArray<int32> Wanted;
	for (int32 Row = 0; Row < 3; Row++)
	{
		for (int32 Column = 0; Column < 4; Column++)
		{
			Buildings.Add(CSCityFacadeBankTests_Building(6000.0 * Column, 6000.0 * Row, 1500.0 + 300.0 * Column, 1100.0 + 200.0 * Row, 900.0 + 700.0 * Column, uint32(11 + Row * 4 + Column)));
			Wanted.Add(Row);
		}
		if (Row > 0) Field->SetBuildingStyleInBox(FVector2D(-3000.0, 6000.0 * Row - 2500.0), FVector2D(24000.0, 6000.0 * Row + 2500.0), Row);
	}
	const TSharedPtr<FFacadeFieldGpu> Gpu = Field->GpuField();
	if (!TestTrue(TEXT("the styles painted"), Gpu.IsValid())) return false;

	const int64 PreparesBefore = FacadePreparesForTest();
	TArray<FFacadeMassing> Massing;
	const TArray<FFacadeBankResult> Results = FacadeBanksForTest(Banks, Buildings, Gpu, &Massing);
	TestEqual(TEXT("one prepare pass for the write"), FacadePreparesForTest() - PreparesBefore, int64(1));
	if (!TestEqual(TEXT("a result a bank"), Results.Num(), Banks.Num()) || !TestEqual(TEXT("a massing a building"), Massing.Num(), Buildings.Num())) return false;

	int32 WrongBank = 0;
	int32 WrongGrid = 0;
	for (int32 Index = 0; Index < Buildings.Num(); Index++)
	{
		WrongBank += Massing[Index].Style == Wanted[Index] ? 0 : 1;
		const FFacadeKitShape& Kit = Banks[Wanted[Index]];
		const FBlock& Block = Buildings[Index].Block;
		WrongGrid += Massing[Index].GridX == FMath::Clamp(FMath::RoundToInt32(Block.Width / Kit.Bay), 1, 64) && Massing[Index].GridY == FMath::Clamp(FMath::RoundToInt32(Block.Depth / Kit.Bay), 1, 64)
			&& Massing[Index].Storeys == FMath::Max(FMath::RoundToInt32(Block.Height / Kit.Storey), 1) ? 0 : 1;
	}
	TestEqual(TEXT("every building in the bank its stretch votes for"), WrongBank, 0);
	TestEqual(TEXT("every building rounded to its own bank's kit"), WrongGrid, 0);
	for (int32 Bank = 0; Bank < Banks.Num(); Bank++)
	{
		int32 Threads = 0;
		uint32 Want[FacadeSlots] = {};
		int32 Mine = 0;
		for (int32 Index = 0; Index < Buildings.Num(); Index++)
		{
			if (Wanted[Index] != Bank) continue;
			Mine++;
			Threads += Massing[Index].GridX * Massing[Index].GridY;
			// The building alone, as bank Bank of a write with the same style kits: what it gets of the bank's kit.
			const FFacadeLayout Alone = LayoutFacade(Banks[Bank], Buildings[Index], Gpu, Bank, Banks.Num() - 1);
			for (int32 Slot = 0; Slot < FacadeSlots; Slot++) Want[Slot] += Alone.Counts[Slot];
		}
		const FFacadeBankResult& Result = Results[Bank];
		const FString Case = FString::Printf(TEXT("bank %d"), Bank);
		TestEqual(Case + TEXT(": its buildings"), Result.Buildings, Mine);
		TestEqual(Case + TEXT(": its threads, its buildings' bays"), Result.Threads, Threads);
		int32 Off = 0;
		for (int32 Slot = 0; Slot < FacadeSlots; Slot++) Off += Result.Counts[Slot] == Want[Slot] ? 0 : 1;
		TestEqual(Case + TEXT(": slots whose modules differ from its buildings' own"), Off, 0);
		TestTrue(Case + TEXT(": walls"), Result.Counts[int32(EFacadeSlot::Wall)] + Result.Counts[int32(EFacadeSlot::Window)] > 0);
	}
	// The third kit sets back whatever it draws: its buildings of more than one storey have two tiers or more; the first kit's never do.
	int32 SetBack = 0;
	int32 Flat = 0;
	for (int32 Index = 0; Index < Buildings.Num(); Index++)
	{
		if (Wanted[Index] == 2 && Massing[Index].Storeys >= 2) SetBack += Massing[Index].Tiers.Num() >= 2 ? 0 : 1;
		if (Wanted[Index] == 0) Flat += Massing[Index].Stack == ECSCityMassStack::Setback ? 1 : 0;
	}
	TestEqual(TEXT("the third bank's odds: set back"), SetBack, 0);
	TestEqual(TEXT("the first bank's odds: none set back"), Flat, 0);
	return true;
}

// The GPU rounds a building's box to its kit's bays and storeys as FMath::RoundToInt32 does: halves up (bays at 1.5, 2.5, 3.5, storeys at
// 1.5 and 2.5, all exact in a float), clamped to 2..64 bays (two at least across and deep: CityEditGpu wave 12 W2; this kit's corners take
// no bays, so none is given more), at least a storey; and a thousand random sizes as the CPU rounds them. A box under 1.07 m across or deep,
// whose two bays its 40 cm corners take whole, is dropped (FFacadeMassing::bDropped) with the grid it was rounded to all the same.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeGpuRoundingTest, "PCGPlugins.CSRoadNet.City.FacadeGpuRounding",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeGpuRoundingTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	const FFacadeKitShape Kit = CSCityFacadeBankTests_Kit(300.0, 400.0, 450.0);
	TArray<FFacadeBuilding> Buildings;
	auto Add = [&Buildings](double Width, double Depth, double Height)
	{
		Buildings.Add(CSCityFacadeBankTests_Building(10000.0 * (Buildings.Num() % 32), 10000.0 * (Buildings.Num() / 32), Width, Depth, Height, uint32(Buildings.Num() + 1)));
	};
	// Halves, exactly.
	Add(450.0, 750.0, 600.0);
	Add(1050.0, 450.0, 1000.0);
	Add(750.0, 1050.0, 200.0);
	// Narrower than half a bay and lower than half a storey: two bays and a storey; wider than 64 bays: 64.
	Add(100.0, 120.0, 150.0);
	Add(30000.0, 900.0, 1200.0);
	// Random sizes away from the halves (a float's rounding of the division may tip a half either way).
	FRandomStream Random(42);
	while (Buildings.Num() < 1000)
	{
		const double Width = Random.FRandRange(100.0, 6000.0);
		const double Depth = Random.FRandRange(100.0, 6000.0);
		const double Height = Random.FRandRange(100.0, 8000.0);
		auto NearHalf = [](double Value) { return FMath::Abs(FMath::Frac(Value) - 0.5) < 1e-3; };
		if (NearHalf(Width / Kit.Bay) || NearHalf(Depth / Kit.Bay) || NearHalf(Height / Kit.Storey)) continue;
		Add(Width, Depth, Height);
	}
	const TArray<FFacadeMassing> Massing = MassFacades(Kit, Buildings);
	if (!TestEqual(TEXT("a massing a building"), Massing.Num(), Buildings.Num())) return false;
	int32 Wrong = 0;
	for (int32 Index = 0; Index < Buildings.Num(); Index++)
	{
		const FBlock& Block = Buildings[Index].Block;
		const int32 X = FMath::Clamp(FMath::RoundToInt32(Block.Width / Kit.Bay), 2, 64);
		const int32 Y = FMath::Clamp(FMath::RoundToInt32(Block.Depth / Kit.Bay), 2, 64);
		const int32 S = FMath::Max(FMath::RoundToInt32(Block.Height / Kit.Storey), 1);
		if (Massing[Index].GridX == X && Massing[Index].GridY == Y && Massing[Index].Storeys == S) continue;
		if (Wrong++ < 3) AddInfo(FString::Printf(TEXT("%.3f x %.3f x %.3f: the GPU %d x %d x %d, the CPU %d x %d x %d"), Block.Width, Block.Depth, Block.Height, Massing[Index].GridX, Massing[Index].GridY, Massing[Index].Storeys, X, Y, S));
	}
	TestEqual(TEXT("buildings rounded otherwise than the CPU rounds them"), Wrong, 0);
	TestEqual(TEXT("halves up: 1.5 bays are 2"), Massing[0].GridX, 2);
	TestEqual(TEXT("halves up: 2.5 bays are 3"), Massing[0].GridY, 3);
	TestEqual(TEXT("halves up: 1.5 storeys are 2"), Massing[0].Storeys, 2);
	TestEqual(TEXT("halves up: 3.5 bays are 4"), Massing[1].GridX, 4);
	TestEqual(TEXT("halves up: 2.5 storeys are 3"), Massing[1].Storeys, 3);
	TestEqual(TEXT("less than half a bay: two all the same"), Massing[3].GridX, 2);
	TestTrue(TEXT("a metre across: its corners take both its bays, dropped"), Massing[3].bDropped && !Massing[2].bDropped);
	TestEqual(TEXT("less than half a storey: one"), Massing[3].Storeys, 1);
	TestEqual(TEXT("more than 64 bays: 64"), Massing[4].GridX, 64);
	return true;
}

// The box each bank's components get is merged on the GPU (CityEditGpu B6): for every case the CPU's loop had (flat ground; sloping ground
// with a plinth and room in front; an air block), each bank's equals the CPU's box of its own buildings, within float; a bank's is clear of
// the other bank's buildings; a bank no building voted for has none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeGpuBoundsTest, "PCGPlugins.CSRoadNet.City.FacadeGpuBounds",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeGpuBoundsTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	FFacadeKitShape First = CSCityFacadeBankTests_Kit(300.0, 400.0, 450.0);
	// A plinth and a platform, so that the sink and the room in front count.
	First.bHas[int32(EFacadeSlot::Plinth)] = true;
	First.Bounds[int32(EFacadeSlot::Plinth)] = FBox(FVector(0.0, -50.0, -100.0), FVector(300.0, 0.0, 0.0));
	First.PlinthSink = 100.0;
	First.bHas[int32(EFacadeSlot::Platform)] = true;
	First.Bounds[int32(EFacadeSlot::Platform)] = FBox(FVector(0.0, 0.0, -20.0), FVector(300.0, 150.0, 0.0));
	const FFacadeKitShape Second = CSCityFacadeBankTests_Kit(350.0, 380.0, 0.0);
	const FFacadeKitShape Third = CSCityFacadeBankTests_Kit(300.0, 400.0, 450.0);

	TArray<FFacadeBuilding> Buildings;
	// Flat.
	Buildings.Add(CSCityFacadeBankTests_Building(0.0, 0.0, 1800.0, 1200.0, 1600.0, 1));
	// Sloping both ways, turned, with room in front.
	FFacadeBuilding Slope = CSCityFacadeBankTests_Building(6000.0, 500.0, 2100.0, 1500.0, 2000.0, 2);
	Slope.Block.Front = FVector2D(1.0, 1.0).GetSafeNormal();
	Slope.Drop = 80.0;
	Slope.DropX = 0.05;
	Slope.DropY = -0.03;
	Slope.FrontRoom = 300.0;
	Buildings.Add(Slope);
	// An air block over the street, three storeys of the kit up.
	FFacadeBuilding Air = CSCityFacadeBankTests_Building(-5000.0, 3000.0, 1500.0, 900.0, 1200.0, 3);
	Air.bAirborne = true;
	Air.AirStorey = 3;
	Buildings.Add(Air);
	// The second bank's: painted style 1 under it alone.
	Buildings.Add(CSCityFacadeBankTests_Building(0.0, 12000.0, 1500.0, 1000.0, 1200.0, 4));
	Field->SetBuildingStyleInBox(FVector2D(-2500.0, 9500.0), FVector2D(2500.0, 14500.0), 1);
	const TSharedPtr<FFacadeFieldGpu> Gpu = Field->GpuField();
	const TArray<FFacadeBankResult> Results = FacadeBanksForTest({ First, Second, Third }, Buildings, Gpu);
	if (!TestEqual(TEXT("a result a bank"), Results.Num(), 3)) return false;

	FBox Want[2] = { FBox(ForceInit), FBox(ForceInit) };
	for (int32 Index = 0; Index < 3; Index++) Want[0] += CSCityFacadeBankTests_CpuBox(First, Buildings[Index]);
	Want[1] += CSCityFacadeBankTests_CpuBox(Second, Buildings[3]);
	for (int32 Bank = 0; Bank < 2; Bank++)
	{
		const FBox& Got = Results[Bank].Bounds;
		const FString Case = FString::Printf(TEXT("bank %d"), Bank);
		if (!TestTrue(Case + TEXT(": a box"), Got.IsValid != 0)) continue;
		const double Off = FMath::Max((Got.Min - Want[Bank].Min).GetAbsMax(), (Got.Max - Want[Bank].Max).GetAbsMax());
		if (Off > 0.5) AddInfo(FString::Printf(TEXT("%s: the GPU %s, the CPU %s"), *Case, *Got.ToString(), *Want[Bank].ToString()));
		TestTrue(Case + TEXT(": the CPU's box of its buildings, within half a centimetre"), Off <= 0.5);
	}
	TestFalse(TEXT("the second bank's box clear of the first bank's buildings"), Results[1].Bounds.IsInside(Buildings[0].Block.Base));
	TestFalse(TEXT("the first bank's box clear of the second bank's building"), Results[0].Bounds.IsInside(Buildings[3].Block.Base));
	TestEqual(TEXT("a bank no building voted for: no buildings"), Results[2].Buildings, 0);
	TestFalse(TEXT("a bank no building voted for: no box"), Results[2].Bounds.IsValid != 0);
	return true;
}

#endif
