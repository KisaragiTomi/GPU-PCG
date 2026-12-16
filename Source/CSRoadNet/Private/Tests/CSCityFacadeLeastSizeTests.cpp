#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityAirBlockSettings.h"
#include "CSCityAirLots.h"
#include "CSCityAirLotsGpu.h"
#include "CSCityBuildingActor.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityLayout.h"
#include "CSCityStreetActor.h"
#include "CSMeshWrite.h"
#include "Engine/World.h"
#include "Misc/PackageName.h"
#include "Tests/AutomationEditorCommon.h"

// A building's least size (CityEditGpu wave 12 W2, the user's ruling of 2026-12-10: no wall under two bays besides what its corners take, and a
// building too narrow for that held to a least width): what a corner takes off a wall's bays (FacadeCornerBays), the bays the prepare pass gives
// a box along an axis (FacadeLeastBays), the size from which up it always has room (FacadeLeastSize), as the CPU works them out and as the GPU
// draws them; and what keeps to it: the air blocks (AirLotSettings and their layout), a building placed by hand (its box widened about its
// middle) and a street's plots.

namespace
{
// A box kit (CSCityFacadeWallTests.cpp's): Bay wide bays, 4 m storeys, a parapet; its own corner Corner wide along both walls (none at 0).
CSCity::FFacadeKitShape FacadeLeastSizeTests_Kit(double Bay, double Corner)
{
	using CSCity::EFacadeSlot;
	CSCity::FFacadeKitShape Kit;
	for (int32 Slot = 0; Slot <= int32(EFacadeSlot::GroundWindow); Slot++) Kit.bHas[Slot] = true;
	Kit.Bay = Bay;
	Kit.Storey = 400.0;
	Kit.Parapet = 110.0;
	for (const EFacadeSlot Slot : { EFacadeSlot::Wall, EFacadeSlot::Window, EFacadeSlot::Door, EFacadeSlot::GroundWall, EFacadeSlot::GroundWindow }) Kit.Bounds[int32(Slot)] = FBox(FVector(0.0, -50.0, 0.0), FVector(Bay, 0.0, 400.0));
	Kit.Bounds[int32(EFacadeSlot::Parapet)] = FBox(FVector(0.0, -40.0, 0.0), FVector(Bay, 0.0, 110.0));
	Kit.Bounds[int32(EFacadeSlot::Roof)] = FBox(FVector(0.0, 0.0, -20.0), FVector(Bay, Bay, 0.0));
	Kit.Bounds[int32(EFacadeSlot::CornerInner)] = FBox(FVector(0.0, 0.0, 0.0), FVector(100.0, 100.0, 400.0));
	Kit.bHas[int32(EFacadeSlot::Corner)] = Corner > 0.0;
	if (Corner > 0.0) Kit.Bounds[int32(EFacadeSlot::Corner)] = FBox(FVector(0.0, -Corner, 0.0), FVector(Corner, 0.0, 400.0));
	return Kit;
}

// A corner style's piece Size wide along both walls.
void FacadeLeastSizeTests_SetStyle(CSCity::FFacadeKitShape& Kit, ECSCityCornerStyle Style, double Size)
{
	const int32 Slot = CSCity::FacadeCornerSlot(Style, CSCity::EFacadeCornerPiece::Corner);
	Kit.bHas[Slot] = true;
	Kit.Bounds[Slot] = FBox(FVector(0.0, -Size, 0.0), FVector(Size, 0.0, 400.0));
}

// Whether an axis Length long has room, as FacadeLeastSize asks: two bays of 0.8 of the kit's, and bays the prepare pass's walk comes to.
bool FacadeLeastSizeTests_Fits(const CSCity::FFacadeKitShape& Kit, float Corner, float Length)
{
	return 2.0f * float(Kit.Bay) * 0.8f <= Length && CSCity::FacadeLeastBays(Kit, Corner, Length) > 0;
}

// A straight road line along +X from X0 to X1 at Y, its half width, both sides, its building line 3 m behind its edge.
CSCity::FRoadLine FacadeLeastSizeTests_Line(uint64 Id, double X0, double X1, double Y, double HalfWidth)
{
	CSCity::FRoadLine Line;
	Line.Id = Id;
	Line.Group = Id;
	Line.HalfWidth = HalfWidth;
	Line.Setback = 300.0;
	for (int32 K = 0; K <= 8; K++) Line.Points.Add(FVector(FMath::Lerp(X0, X1, K / 8.0), Y, 0.0));
	return Line;
}

// The air blocks along Anchors laid out on the GPU (CSCityAirLotsGpu.h, a run of its own), waited for. No road but the anchor's own, which a
// block never keeps off (CityEditGpu wave 13 C13: a run's roads are a road map's, none here; each call has one anchor).
TArray<CSCity::FAirLot> FacadeLeastSizeTests_Air(const TArray<CSCity::FRoadLine>& Anchors, const CSCity::FAirLotSettings& Settings)
{
	TArray<CSCity::FAirLot> Out;
	CSCity::StartAirLotsRun(Anchors, nullptr, {}, Settings, [&Out](TArray<CSCity::FAirLot>&& Air) { Out = MoveTemp(Air); });
	CSMeshWrite::LandMeshWrites();
	return Out;
}
}

// The CPU's side: what a corner takes off a wall's bays (none under 0.75 of a cell, else the nearest whole count, a bay more within the slack of a
// tie); the bays an axis is given (the rounded count where its walls keep two besides what the corners take, else the fewest past it that do and
// are no narrower than 0.8 of the kit's bay, else none); the least size for a kit's corners (as worked out apart, by a scan under each every 1/64
// cm: Saved/CityEditGpu_Wave12/W2/model/least_sizes.py), from which up every length has room and in the centimetre under which one has none;
// a corner style's own, the kit's own for a style it has no piece for; and the air blocks' settings held to it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeLeastSizeTest, "PCGPlugins.CSRoadNet.City.FacadeLeastSize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityFacadeLeastSizeTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	struct FEat { float Corner; float Cell; int32 Bays; };
	const FEat Eats[] = { { 0.0f, 300.0f, 0 }, { 40.0f, 300.0f, 0 }, { 224.0f, 300.0f, 0 }, { 225.0f, 300.0f, 1 }, { 300.0f, 300.0f, 1 }, { 449.9f, 300.0f, 1 },
		{ 450.0f, 300.0f, 2 }, { 600.0f, 300.0f, 2 }, { 600.0f, 240.0f, 3 }, { 900.0f, 300.0f, 3 }, { 40.0f, 30.0f, 1 } };
	for (const FEat& Eat : Eats) TestEqual(FString::Printf(TEXT("a %.1f cm corner on %.0f cm cells: bays it takes"), Eat.Corner, Eat.Cell), FacadeCornerBays(Eat.Corner, Eat.Cell), Eat.Bays);

	// 3 m bays.
	struct FAxis { float Corner; float Length; int32 Bays; };
	const FAxis Axes[] = { { 40.0f, 100.0f, 0 }, { 40.0f, 449.0f, 0 }, { 40.0f, 450.0f, 2 }, { 40.0f, 1000.0f, 3 }, { 300.0f, 900.0f, 0 }, { 300.0f, 959.0f, 0 },
		{ 300.0f, 960.0f, 4 }, { 300.0f, 1000.0f, 4 }, { 300.0f, 1800.0f, 6 }, { 600.0f, 1200.0f, 0 }, { 600.0f, 1500.0f, 6 }, { 600.0f, 2400.0f, 8 },
		{ 900.0f, 1950.0f, 0 }, { 900.0f, 2100.0f, 8 } };
	const FFacadeKitShape Three = FacadeLeastSizeTests_Kit(300.0, 40.0);
	for (const FAxis& Axis : Axes) TestEqual(FString::Printf(TEXT("%.0f cm with %.0f cm corners: bays"), Axis.Length, Axis.Corner), FacadeLeastBays(Three, Axis.Corner, Axis.Length), Axis.Bays);

	struct FLeast { double Bay; double Corner; float Least; };
	const FLeast Leasts[] = { { 300.0, 0.0, 480.25f }, { 300.0, 40.0, 480.25f }, { 300.0, 300.0, 960.25f }, { 300.0, 600.0, 1440.3075f }, { 300.0, 900.0, 2057.4517f },
		{ 600.0, 350.0, 960.25f }, { 250.0, 40.0, 400.25f } };
	for (const FLeast& Case : Leasts)
	{
		const FFacadeKitShape Kit = FacadeLeastSizeTests_Kit(Case.Bay, Case.Corner);
		const float Corner = FacadeCornerWidth(Kit, ECSCityCornerStyle::Auto);
		const float Least = FacadeLeastSize(Kit, ECSCityCornerStyle::Auto);
		const FString What = FString::Printf(TEXT("%.0f cm bays, %.0f cm corners"), Case.Bay, Case.Corner);
		TestTrue(What + TEXT(": the corner's width"), FMath::IsNearlyEqual(Corner, float(Case.Corner), 1e-3f));
		TestTrue(FString::Printf(TEXT("%s: least size %.4f, worked out apart %.4f"), *What, Least, Case.Least), FMath::IsNearlyEqual(Least, Case.Least, 0.01f));
		// Every 0.37 cm over 30 m from it up.
		int32 Short = 0;
		for (float Length = Least; Length < Least + 3000.0f; Length += 0.37f) Short += FacadeLeastSizeTests_Fits(Kit, Corner, Length) ? 0 : 1;
		TestEqual(What + TEXT(": lengths from it up with no room"), Short, 0);
		bool bUnder = false;
		for (int32 Step = 1; Step <= 64 && !bUnder; Step++) bUnder = !FacadeLeastSizeTests_Fits(Kit, Corner, Least - float(Step) / 64.0f);
		TestTrue(What + TEXT(": a length in the centimetre under it with no room"), bUnder);
	}

	FFacadeKitShape Styled = FacadeLeastSizeTests_Kit(300.0, 40.0);
	FacadeLeastSizeTests_SetStyle(Styled, ECSCityCornerStyle::Round, 300.0);
	TestTrue(TEXT("styles: the round one's"), FMath::IsNearlyEqual(FacadeLeastSize(Styled, ECSCityCornerStyle::Round), 960.25f, 0.01f));
	TestTrue(TEXT("styles: its own"), FMath::IsNearlyEqual(FacadeLeastSize(Styled, ECSCityCornerStyle::Auto), 480.25f, 0.01f));
	TestTrue(TEXT("styles: one it has no piece for, its own"), FMath::IsNearlyEqual(FacadeLeastSize(Styled, ECSCityCornerStyle::Chamfer), 480.25f, 0.01f));
	TestEqual(TEXT("styles: the plain corner has no width"), FacadeCornerWidth(Styled, ECSCityCornerStyle(FacadePlainCorner)), 0.0f);

	// The air blocks: two bays at least either way and as many as the least size takes, a slot long enough for them and the gap, whatever a
	// level holds under that.
	FCSCityAirBlockSettings In;
	In.Frontage = 3.0f;
	In.Gap = 1.0f;
	In.BayWidth = 3.0f;
	In.MinBays = 1;
	In.MaxBays = 1;
	In.MinDepthBays = 1;
	In.MaxDepthBays = 1;
	const FAirLotSettings Two = AirLotSettings(In, 300.0, 400.0);
	TestTrue(TEXT("air: two bays at least either way"), Two.MinBays == 2 && Two.MaxBays == 2 && Two.MinDepthBays == 2 && Two.MaxDepthBays == 2);
	TestTrue(TEXT("air: a slot long enough for two and the gap"), FMath::IsNearlyEqual(Two.Frontage, Two.Gap + 2.0 * Two.Bay, 1e-6));
	const FAirLotSettings Four = AirLotSettings(In, 300.0, 400.0, 960.25);
	TestTrue(TEXT("air: as many as the least size takes"), Four.MinBays == 4 && Four.MaxBays == 4 && Four.MinDepthBays == 4 && Four.MaxDepthBays == 4);
	TestTrue(TEXT("air: a slot long enough for those and the gap"), FMath::IsNearlyEqual(Four.Frontage, Four.Gap + 4.0 * Four.Bay, 1e-6));
	TestEqual(TEXT("air: three whole bays, three"), AirLotSettings(In, 300.0, 400.0, 900.0).MinBays, 3);
	In.MinBays = 5;
	In.MaxBays = 6;
	const FAirLotSettings Asked = AirLotSettings(In, 300.0, 400.0, 960.25);
	TestTrue(TEXT("air: more asked for, as asked"), Asked.MinBays == 5 && Asked.MaxBays == 6);
	return true;
}

// The GPU's side: a box at a kit's least size or over it either way has the bays FacadeLeastBays gives it and its own corners, with a pilaster,
// a corner a bay wide, two and three bays wide on 3 m bays, and with a round style a bay wide asked for on a kit whose own are pilasters; a box
// a length under it with no room across has its corners made to fall back: none at all where the kit's own take bays too, else its own.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeLeastSizeGpuTest, "PCGPlugins.CSRoadNet.City.FacadeLeastSizeGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeLeastSizeGpuTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	// Own is the kit's own corner (0: a pilaster's, 40 cm), Asked the style the buildings ask for, Under the corners under the least size
	// (INDEX_NONE: not looked at; a pilaster takes no bays there either).
	struct FCase { double Own; ECSCityCornerStyle Asked; int32 Under; };
	const FCase Cases[] = { { 40.0, ECSCityCornerStyle::Auto, INDEX_NONE }, { 300.0, ECSCityCornerStyle::Auto, FacadePlainCorner }, { 600.0, ECSCityCornerStyle::Auto, FacadePlainCorner },
		{ 900.0, ECSCityCornerStyle::Auto, FacadePlainCorner }, { 40.0, ECSCityCornerStyle::Round, 0 } };
	const float Over[] = { 0.0f, 0.3f, 17.0f, 149.9f, 300.0f, 433.3f, 1000.0f, 2222.2f };
	constexpr int32 NumOver = UE_ARRAY_COUNT(Over);
	for (const FCase& Case : Cases)
	{
		FFacadeKitShape Kit = FacadeLeastSizeTests_Kit(300.0, Case.Own);
		if (Case.Asked != ECSCityCornerStyle::Auto) FacadeLeastSizeTests_SetStyle(Kit, Case.Asked, 300.0);
		const float Corner = FacadeCornerWidth(Kit, Case.Asked);
		const float Least = FacadeLeastSize(Kit, Case.Asked);
		const FString What = FString::Printf(TEXT("%.0f cm corners%s"), Corner, Case.Asked != ECSCityCornerStyle::Auto ? TEXT(" asked for") : TEXT(""));
		TArray<FFacadeBuilding> Buildings;
		auto Add = [&Buildings, &Case](float Width, float Depth)
		{
			const int32 Index = Buildings.Num();
			FFacadeBuilding& Building = Buildings.AddDefaulted_GetRef();
			Building.Block.Base = FVector(10000.0 * (Index % 16), 10000.0 * (Index / 16), 0.0);
			Building.Block.Front = FVector2D(0.0, 1.0);
			Building.Block.Width = Width;
			Building.Block.Depth = Depth;
			Building.Block.Height = 1200.0;
			Building.Seed = uint32(Index) * 7919u + 13u;
			Building.Shape = ECSCityMassShape::Box;
			Building.Stack = ECSCityMassStack::None;
			Building.CornerStyle = Case.Asked;
		};
		for (int32 I = 0; I < NumOver; I++) Add(Least + Over[I], Least + Over[(I * 3 + 1) % NumOver]);
		// The last length in the centimetre under it with no room, across.
		float Short = 0.0f;
		for (int32 Step = 1; Step <= 64 && Short == 0.0f; Step++) if (!FacadeLeastSizeTests_Fits(Kit, Corner, Least - float(Step) / 64.0f)) Short = Least - float(Step) / 64.0f;
		if (Case.Under != INDEX_NONE) Add(Short, Least + 300.0f);
		const TArray<FFacadeMassing> Massing = MassFacades(Kit, Buildings);
		if (!TestEqual(What + TEXT(": a massing a building"), Massing.Num(), Buildings.Num())) return false;
		int32 Wrong = 0;
		int32 Ambiguous = 0;
		for (int32 I = 0; I < NumOver; I++)
		{
			const FBlock& Block = Buildings[I].Block;
			auto Bays = [&Kit, Corner](double Length, double Scale) { return FacadeLeastBays(Kit, Corner, float(Length * Scale)); };
			const int32 X = Bays(Block.Width, 1.0);
			const int32 Y = Bays(Block.Depth, 1.0);
			// Where a float's rounding either way would give it otherwise, too close to call.
			if (X != Bays(Block.Width, 1.0 - 1e-6) || X != Bays(Block.Width, 1.0 + 1e-6) || Y != Bays(Block.Depth, 1.0 - 1e-6) || Y != Bays(Block.Depth, 1.0 + 1e-6))
			{
				Ambiguous++;
				continue;
			}
			if (X > 0 && Y > 0 && Massing[I].GridX == X && Massing[I].GridY == Y && Massing[I].CornerFallback == INDEX_NONE) continue;
			if (Wrong++ < 3) AddInfo(FString::Printf(TEXT("%s: %.3f x %.3f: the GPU %d x %d, corners %d; the CPU %d x %d"), *What, Block.Width, Block.Depth, Massing[I].GridX, Massing[I].GridY, Massing[I].CornerFallback, X, Y));
		}
		TestEqual(What + TEXT(": from the least size up, the CPU's bays and its own corners"), Wrong, 0);
		TestTrue(What + TEXT(": a few too close to call at most"), Ambiguous * 4 <= NumOver);
		if (Case.Under != INDEX_NONE) TestEqual(FString::Printf(TEXT("%s: %.4f cm across, under it: the corners it falls back to"), *What, Short), Massing.Last().CornerFallback, Case.Under);
	}
	return true;
}

// The air blocks keep to the least size of the kits they are written with (AirLotSettings' LeastSize): along a 12 m road, whose air is three bays
// deep, none at four bays; along a 20 m road, blocks, every one four bays along and four deep.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityAirLotsLeastSizeTest, "PCGPlugins.CSRoadNet.City.AirLotsLeastSize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityAirLotsLeastSizeTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	FCSCityAirBlockSettings In;
	In.Chance = 1.0f;
	const FAirLotSettings Settings = AirLotSettings(In, 300.0, 400.0, 960.25);
	if (!TestTrue(TEXT("four bays at least either way"), Settings.MinBays == 4 && Settings.MinDepthBays == 4)) return false;
	TestEqual(TEXT("a 12 m road: none"), FacadeLeastSizeTests_Air({ FacadeLeastSizeTests_Line(11, 0.0, 12000.0, 0.0, 600.0) }, Settings).Num(), 0);
	const TArray<FAirLot> Air = FacadeLeastSizeTests_Air({ FacadeLeastSizeTests_Line(12, 0.0, 12000.0, 0.0, 1000.0) }, Settings);
	TestTrue(TEXT("a 20 m road: blocks"), Air.Num() > 0);
	int32 Small = 0;
	for (const FAirLot& One : Air) Small += One.Block.Width < 4.0 * Settings.Bay - 1e-3 || One.Block.Depth < 4.0 * Settings.Bay - 1e-3 ? 1 : 0;
	TestEqual(TEXT("a 20 m road: under four bays either way"), Small, 0);
	return true;
}

// A building placed by hand narrower or shallower than a building of its kit may be is a box widened about its middle to the kit's least size
// both ways (the round kit's corners take a bay each); one as wide as that keeps its outline's hull.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityBuildingLeastSizeTest, "PCGPlugins.CSRoadNet.City.BuildingLeastSize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityBuildingLeastSizeTest::RunTest(const FString& Parameters)
{
	UCSCityFacadeKit* Kit = LoadObject<UCSCityFacadeKit>(nullptr, TEXT("/PCGPlugins/CSRoadNet/Houses/NCSimple/DA_NCSimple_Round.DA_NCSimple_Round"));
	if (!TestNotNull(TEXT("the round kit (MakeNCSimpleModules.py)"), Kit)) return false;
	// Its tables now, so that the buildings find them.
	const TSharedRef<const CSCity::FFacadeKitTables> Tables = CSCity::KitTablesNow(*Kit);
	const double Least = Tables->LeastSize(ECSCityCornerStyle::Auto);
	AddInfo(FString::Printf(TEXT("the round kit: %.0f cm bays, its least size %.2f cm"), Tables->Shape.Bay, Least));
	if (!TestTrue(TEXT("its corners take bays: its least size past two bays of 0.8 of its own"), Least > 1.6 * Tables->Shape.Bay + 1.0)) return false;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;

	ACSCityBuildingActor* Small = World->SpawnActor<ACSCityBuildingActor>(FVector(5000.0, 5000.0, 0.0), FRotator(0.0, 30.0, 0.0));
	if (!TestNotNull(TEXT("building"), Small)) return false;
	Small->Kit = Kit;
	Small->Outline->SetSplinePoints({ FVector(-150.0, -200.0, 0.0), FVector(150.0, -200.0, 0.0), FVector(150.0, 200.0, 0.0), FVector(-150.0, 200.0, 0.0) }, ESplineCoordinateSpace::Local);
	const CSCity::FPolygon Footprint = Small->Footprint();
	const CSCity::FBlock Box = CSCity::HullBlock(Footprint, 0.0, 1000.0);
	FBox2D Bounds(ForceInit);
	for (const FVector2D& Point : Footprint) Bounds += Point;
	AddInfo(FString::Printf(TEXT("3 x 4 m: %d corners, %.2f x %.2f cm"), Footprint.Num(), Box.Width, Box.Depth));
	TestTrue(TEXT("3 x 4 m: a box the least size across and deep"), Footprint.Num() == 4 && FMath::IsNearlyEqual(Box.Width, Least, 0.5) && FMath::IsNearlyEqual(Box.Depth, Least, 0.5));
	TestTrue(TEXT("3 x 4 m: widened about its middle"), Bounds.GetCenter().Equals(FVector2D(5000.0, 5000.0), 0.5));

	// The 20 x 14 m outline it starts with: its hull.
	ACSCityBuildingActor* Large = World->SpawnActor<ACSCityBuildingActor>(FVector(-5000.0, 0.0, 0.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("building"), Large)) return false;
	Large->Kit = Kit;
	FBox2D LargeBounds(ForceInit);
	for (const FVector2D& Point : Large->Footprint()) LargeBounds += Point;
	TestTrue(TEXT("20 x 14 m: as drawn"), LargeBounds.GetSize().Equals(FVector2D(2000.0, 1400.0), 0.5) && LargeBounds.GetCenter().Equals(FVector2D(-5000.0, 0.0), 0.5));
	CSMeshWrite::LandMeshWrites();
	return true;
}

// A street keeps to the least size of its kit (the large round one: its corners take two bays each): asked for 8 m plots 5-6 m deep, it lays
// them out no narrower or shallower than that, and none of its buildings has its corners made to fall back.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityStreetLeastSizeTest, "PCGPlugins.CSRoadNet.City.StreetLeastSize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityStreetLeastSizeTest::RunTest(const FString& Parameters)
{
	UCSCityFacadeKit* Kit = LoadObject<UCSCityFacadeKit>(nullptr, TEXT("/PCGPlugins/CSRoadNet/Houses/NCSimple/DA_NCSimple_RoundLarge.DA_NCSimple_RoundLarge"));
	if (!TestNotNull(TEXT("the large round kit (MakeNCSimpleModules.py)"), Kit)) return false;
	const double Least = CSCity::KitTablesNow(*Kit)->LeastSize(ECSCityCornerStyle::Auto);
	AddInfo(FString::Printf(TEXT("the large round kit: its least size %.2f cm"), Least));
	if (!TestTrue(TEXT("its least size past the 8 m asked for"), Least > 800.0)) return false;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityStreetActor* Street = World->SpawnActor<ACSCityStreetActor>();
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Street->Kit = Kit;
	Street->Vacancy = 0.0f;
	Street->Sides = ECSCityStreetSides::Right;
	Street->StreetWidth = 10.0f;
	Street->bOnGround = false;
	Street->Frontage = 8.0f;
	Street->Gap = 1.0f;
	Street->MinDepth = 5.0f;
	Street->MaxDepth = 6.0f;
	Street->Street->SetSplinePoints({ FVector(0.0, 0.0, 0.0), FVector(12000.0, 0.0, 0.0) }, ESplineCoordinateSpace::World);
	Street->Rebuild();
	CSMeshWrite::LandMeshWrites();

	// Along +X: a plot's size along X its width, along Y its depth.
	const TArray<CSCity::FPolygon> Plots = Street->PlotCorners();
	TestTrue(TEXT("plots"), Plots.Num() >= 3);
	int32 Small = 0;
	for (const CSCity::FPolygon& Plot : Plots)
	{
		FBox2D Box(ForceInit);
		for (const FVector2D& Corner : Plot) Box += Corner;
		Small += Box.GetSize().X < Least - 1.0 || Box.GetSize().Y < Least - 1.0 ? 1 : 0;
	}
	TestEqual(TEXT("plots under the least size"), Small, 0);
	Street->DescribeMassing();
	int32 Fallen = 0;
	for (const FString& Line : Street->Plots) Fallen += Line.Contains(TEXT(" corners")) ? 1 : 0;
	AddInfo(FString::Printf(TEXT("%d plots, %d buildings"), Plots.Num(), Street->NumBuildings));
	TestTrue(TEXT("buildings"), Street->NumBuildings > 0);
	TestEqual(TEXT("buildings with their corners made to fall back"), Fallen, 0);
	return true;
}

// The kits whose own corners take bays have square corners to fall back to (CityEditGpu wave 12 W2's first question, the user's 2026-12-14
// 「添加方角件」: MakeNCSimpleModules.py's SQUARE_CORNERS, the Night City pillar in MakeFacadeKitNC.py for the LchRound ones). A box a length
// under the kit's least size across, with room deep, has its corners made to fall back to those rather than to none at all (the plain
// corner); one over its least size keeps its own. The Night City kits are in the project's content, which another machine may not have.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeKitSquareCornersTest, "PCGPlugins.CSRoadNet.City.FacadeKitSquareCorners",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeKitSquareCornersTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	struct FKit { const TCHAR* Package; bool bPlugin; };
	const FKit Kits[] = { { TEXT("/PCGPlugins/CSRoadNet/Houses/NCSimple/DA_NCSimple_Round"), true }, { TEXT("/PCGPlugins/CSRoadNet/Houses/NCSimple/DA_NCSimple_RoundLarge"), true },
		{ TEXT("/PCGPlugins/CSRoadNet/Houses/NCSimple/DA_NCSimple_Chamfer"), true }, { TEXT("/Game/BuildingGenerator/Cyberpunk2077/Tests/FacadeKit/DA_FacadeKit_LchRound"), false },
		{ TEXT("/Game/BuildingGenerator/Cyberpunk2077/Tests/FacadeKit/DA_FacadeKit_LchRound900"), false } };
	for (const FKit& Entry : Kits)
	{
		const FString Name = FPackageName::GetShortName(Entry.Package);
		if (!Entry.bPlugin && !FPackageName::DoesPackageExist(FString(Entry.Package)))
		{
			AddInfo(Name + TEXT(": not in this project's content, not looked at"));
			continue;
		}
		const UCSCityFacadeKit* Kit = LoadObject<UCSCityFacadeKit>(nullptr, *FString::Printf(TEXT("%s.%s"), Entry.Package, *Name));
		if (!TestNotNull(Name + (Entry.bPlugin ? TEXT(" (MakeNCSimpleModules.py)") : TEXT(" (MakeFacadeKitNC.py)")), Kit)) continue;
		const TSharedRef<const FFacadeKitTables> Tables = KitTablesNow(*Kit);
		const FFacadeKitShape& Shape = Tables->Shape;
		const float Bay = float(Shape.Bay);
		const float Own = FacadeCornerWidth(Shape, ECSCityCornerStyle::Auto);
		const float Square = FacadeCornerWidth(Shape, ECSCityCornerStyle::Square);
		const float Least = FacadeLeastSize(Shape, ECSCityCornerStyle::Auto);
		// The last length in the centimetre under it with no room (as FacadeLeastSizeGpu finds it).
		float Short = 0.0f;
		for (int32 Step = 1; Step <= 64 && Short == 0.0f; Step++) if (!FacadeLeastSizeTests_Fits(Shape, Own, Least - float(Step) / 64.0f)) Short = Least - float(Step) / 64.0f;
		AddInfo(FString::Printf(TEXT("%s: %.0f cm bays, its own corners %.2f cm, its square ones %.2f cm; its least size %.2f cm, under it %.4f cm"), *Name, Bay, Own, Square, Least, Short));
		if (!TestTrue(Name + TEXT(": its own corners take bays"), FacadeCornerBays(Own, Bay) > 0)) continue;
		if (!TestTrue(Name + TEXT(": square corners that take none"), Square > 0.0f && FacadeCornerBays(Square, Bay) == 0)) continue;
		if (!TestTrue(Name + TEXT(": a length under its least size with no room"), Short > 0.0f)) continue;
		TArray<FFacadeBuilding> Buildings;
		auto Add = [&Buildings](float Width, float Depth)
		{
			const int32 Index = Buildings.Num();
			FFacadeBuilding& Building = Buildings.AddDefaulted_GetRef();
			Building.Block.Base = FVector(10000.0 * Index, 0.0, 0.0);
			Building.Block.Front = FVector2D(0.0, 1.0);
			Building.Block.Width = Width;
			Building.Block.Depth = Depth;
			Building.Block.Height = 1200.0;
			Building.Seed = uint32(Index) * 7919u + 13u;
			Building.Shape = ECSCityMassShape::Box;
			Building.Stack = ECSCityMassStack::None;
		};
		Add(Least + 300.0f, Least + 300.0f);
		Add(Short, Least + 300.0f);
		const TArray<FFacadeMassing> Massing = MassFacades(Shape, Buildings);
		if (!TestEqual(Name + TEXT(": a massing a building"), Massing.Num(), Buildings.Num())) continue;
		TestEqual(Name + TEXT(": over its least size, its own corners"), Massing[0].CornerFallback, int32(INDEX_NONE));
		TestFalse(Name + TEXT(": under it, not dropped"), Massing[1].bDropped);
		TestEqual(Name + TEXT(": under it, every corner the square ones (not the plain corner)"), Massing[1].CornerFallback, int32(ECSCityCornerStyle::Square));
	}
	return true;
}

#endif
