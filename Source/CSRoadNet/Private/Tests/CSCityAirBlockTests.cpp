#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityAirLots.h"
#include "CSCityAirLotsGpu.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityFieldActor.h"
#include "CSCityLayout.h"
#include "CSCityLotsUnpaintedPin.h"
#include "CSCityStreetActor.h"
#include "CSCityTestUtils.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSMeshWrite.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"

namespace
{
// The blocks along Anchors laid out on the GPU (CSCityAirLotsGpu.h, a run of its own), waited for. CityEditGpu wave 13 C13: a run reads its
// roads off a road map, so Roads are written into one of their own as straight roads (these lines are straight: each from its first point to
// its last), each of a prefab named for its half width, its spline its group (else its id: the anchor's own road a block never keeps off); a
// prefab's half width in its row of the table the blocks read the map with.
TArray<CSCity::FAirLot> CSCityAirTests_Layout(const TArray<CSCity::FRoadLine>& Anchors, const TArray<CSCity::FRoadLine>& Roads, const TArray<CSCity::FPolygon>& Obstacles,
	const CSCity::FAirLotSettings& Settings)
{
	CSRoad::FRoadMapGpu Map(FVector2D::ZeroVector);
	TArray<CSRoad::FRoadMapSyntheticRoad> Synthetic;
	for (int32 I = 0; I < Roads.Num(); I++)
	{
		const CSCity::FRoadLine& Line = Roads[I];
		if (Line.Points.Num() < 2) continue;
		CSRoad::FRoadMapSyntheticRoad& Road = Synthetic.AddDefaulted_GetRef();
		Road.Key = uint64(I) + 1u;
		Road.StartNode = 2u * uint64(I) + 1u;
		Road.EndNode = 2u * uint64(I) + 2u;
		Road.Start = Line.Points[0];
		Road.End = Line.Points.Last();
		Road.HalfWidth = Line.HalfWidth;
		Road.Prefab = FString::Printf(TEXT("AirTest%.0f"), Line.HalfWidth);
		Road.Group = Line.Group != 0 ? Line.Group : Line.Id;
	}
	Map.WriteSyntheticForTest(Synthetic);
	const TSharedRef<CSCity::FLotsLayoutRoadMap> Table = MakeShared<CSCity::FLotsLayoutRoadMap>();
	Table->Map = Map.GetData();
	Table->Clearance.SetNumZeroed(int32(Map.NumPrefabs()));
	for (const CSRoad::FRoadMapSyntheticRoad& Road : Synthetic)
	{
		const int32 Id = int32(Map.PrefabId(Road.Prefab));
		if (Table->Clearance.IsValidIndex(Id)) Table->Clearance[Id] = FVector4f(float(Road.HalfWidth), 0.0f, float(Road.HalfWidth), 0.0f);
	}
	TArray<CSCity::FAirLot> Out;
	CSCity::StartAirLotsRun(Anchors, Table, Obstacles, Settings, [&Out](TArray<CSCity::FAirLot>&& Air) { Out = MoveTemp(Air); });
	CSMeshWrite::LandMeshWrites();
	return Out;
}

// A plain box's kit with soffits, its ground storey 4.5 m.
CSCity::FFacadeKitShape CSCityAirTests_Kit()
{
	using CSCity::EFacadeSlot;
	CSCity::FFacadeKitShape Kit = CSCityTestUtils::BoxKit();
	Kit.Ground = 450.0;
	Kit.bHas[int32(EFacadeSlot::Soffit)] = true;
	Kit.Bounds[int32(EFacadeSlot::Soffit)] = FBox(FVector(0.0, 0.0, -25.0), FVector(300.0, 300.0, 0.0));
	return Kit;
}

// A straight road line along +X from X0 to X1 at Y, its half width, both sides.
CSCity::FRoadLine CSCityAirTests_Line(uint64 Id, double X0, double X1, double Y, double HalfWidth)
{
	CSCity::FRoadLine Line;
	Line.Id = Id;
	Line.Group = Id;
	Line.HalfWidth = HalfWidth;
	Line.Setback = 300.0;
	for (int32 K = 0; K <= 8; K++) Line.Points.Add(FVector(FMath::Lerp(X0, X1, K / 8.0), Y, 0.0));
	return Line;
}

// The nearest a footprint comes to the line Y = Y0 across, signed by the side it lies on.
double CSCityAirTests_Near(const CSCity::FPolygon& Footprint, double Y0)
{
	double Near = TNumericLimits<double>::Max();
	for (const FVector2D& Corner : Footprint) Near = FMath::Min(Near, FMath::Abs(Corner.Y - Y0));
	return Near;
}
}

// The street's air is the road's: along each side a block every Frontage slot at most, from a little behind the building line out to
// half the centre gap short of the road's middle, so the two sides never meet; none within a cross road's band, none in front of
// the building line where a plot pokes into the air, none over another; the same blocks whatever order the anchors come in. Laid out
// on the GPU (CityEditGpu C2), a run of its own.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityAirLotsTest, "PCGPlugins.CSRoadNet.City.AirLots",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityAirLotsTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	FAirLotSettings Settings;
	Settings.Chance = 1.0;
	Settings.Frontage = 1500.0;
	Settings.Gap = 300.0;
	Settings.CentreGap = 100.0;
	Settings.Embed = 50.0;
	Settings.MinDepthBays = 3;
	Settings.MaxDepthBays = 3;
	// A 12 m road (6 m each side of its middle), its building line 3 m behind its edge: 9 m from the middle, a block's back at 9.5 m.
	const FRoadLine Road = CSCityAirTests_Line(11, 0.0, 12000.0, 0.0, 600.0);
	const TArray<FAirLot> Air = CSCityAirTests_Layout({ Road }, { Road }, {}, Settings);
	TestEqual(TEXT("a block a slot a side"), Air.Num(), 2 * 8);
	int32 Right = 0;
	for (const FAirLot& One : Air)
	{
		const FPolygon& Footprint = One.Footprint;
		const bool bRight = One.Block.Base.Y > 0.0;
		Right += bRight ? 1 : 0;
		double Far = 0.0;
		for (const FVector2D& Corner : Footprint) Far = FMath::Max(Far, FMath::Abs(Corner.Y));
		TestTrue(TEXT("its back a little behind the building line"), FMath::IsNearlyEqual(Far, 950.0, 1.0));
		TestTrue(TEXT("its front half the centre gap short of the middle"), FMath::IsNearlyEqual(CSCityAirTests_Near(Footprint, 0.0), 50.0, 1.0));
		TestTrue(TEXT("its front faces the middle"), FMath::IsNearlyEqual(One.Block.Front.Y, bRight ? -1.0 : 1.0, 1e-6));
		TestTrue(TEXT("a whole number of bays along"), FMath::IsNearlyEqual(FMath::Fmod(One.Block.Width, 300.0), 0.0, 1e-3) && One.Block.Width <= 1200.0 + 1e-3);
		TestTrue(TEXT("first storey 1 or 2"), One.FirstStorey >= 1 && One.FirstStorey <= 2);
	}
	TestEqual(TEXT("both sides"), Right, 8);
	int32 Meeting = 0;
	for (int32 A = 0; A < Air.Num(); A++) for (int32 B = A + 1; B < Air.Num(); B++) Meeting += Overlap(Air[A].Footprint, Air[B].Footprint) ? 1 : 0;
	TestEqual(TEXT("no two meet: not across the middle, not along a side"), Meeting, 0);

	// A cross road at X = 6000: no block within its half width and the margin of its middle.
	const FRoadLine Cross = [] { FRoadLine Line; Line.Id = 22; Line.Group = 22; Line.HalfWidth = 500.0; for (int32 K = 0; K <= 4; K++) Line.Points.Add(FVector(6000.0, -3000.0 + 1500.0 * K, 0.0)); return Line; }();
	const TArray<FAirLot> Crossed = CSCityAirTests_Layout({ Road }, { Road, Cross }, {}, Settings);
	TestTrue(TEXT("a cross road takes some"), Crossed.Num() < Air.Num() && Crossed.Num() > 0);
	int32 Over = 0;
	for (const FAirLot& One : Crossed) for (const FVector2D& Corner : One.Footprint) Over += FMath::Abs(Corner.X - 6000.0) < 500.0 + Settings.JunctionMargin - 1.0 ? 1 : 0;
	TestEqual(TEXT("none over the junction"), Over, 0);

	// A plot poking out past the building line, as a corner plot of a cross street may: the block in front of it goes.
	const FPolygon Poking = ConvexHull({ FVector2D(1700.0, 700.0), FVector2D(2900.0, 700.0), FVector2D(2900.0, 2500.0), FVector2D(1700.0, 2500.0) });
	const TArray<FAirLot> Kept = CSCityAirTests_Layout({ Road }, { Road }, { Poking }, Settings);
	TestEqual(TEXT("the plot takes one block"), Kept.Num(), Air.Num() - 1);
	// A plot behind the building line takes none: the block's back is meant to go into it.
	const FPolygon Behind = ConvexHull({ FVector2D(1500.0, 900.0), FVector2D(3000.0, 900.0), FVector2D(3000.0, 2500.0), FVector2D(1500.0, 2500.0) });
	TestEqual(TEXT("a plot behind the line takes none"), CSCityAirTests_Layout({ Road }, { Road }, { Behind }, Settings).Num(), Air.Num());

	// A narrow road leaves room for a bay or so only; a side with no room for one has none.
	Settings.MinDepthBays = 1;
	auto LaneOf = [](uint64 Id, double HalfWidth) { FRoadLine Line = CSCityAirTests_Line(Id, 0.0, 6000.0, 5000.0, HalfWidth); Line.Setback = 0.0; return Line; };
	const FRoadLine Lane = LaneOf(33, 300.0);
	const TArray<FAirLot> Narrow = CSCityAirTests_Layout({ Lane }, { Lane }, {}, Settings);
	TestTrue(TEXT("a 6 m lane: blocks"), Narrow.Num() > 0);
	for (const FAirLot& One : Narrow) TestTrue(TEXT("a 6 m lane: a bay deep, no more"), FMath::IsNearlyEqual(One.Block.Depth, 300.0, 1e-3));
	const FRoadLine Alley = LaneOf(34, 150.0);
	TestEqual(TEXT("a 3 m alley: no room for a bay"), CSCityAirTests_Layout({ Alley }, { Alley }, {}, Settings).Num(), 0);

	// The order the anchors come in changes nothing.
	const FRoadLine Other = CSCityAirTests_Line(44, 0.0, 9000.0, 20000.0, 600.0);
	const TArray<FAirLot> First = CSCityAirTests_Layout({ Road, Other }, { Road, Other }, {}, Settings);
	const TArray<FAirLot> Second = CSCityAirTests_Layout({ Other, Road }, { Other, Road }, {}, Settings);
	bool bSame = First.Num() == Second.Num();
	for (int32 K = 0; bSame && K < First.Num(); K++) bSame = First[K].Id == Second[K].Id && First[K].Block.Base.Equals(Second[K].Block.Base, 1e-6);
	TestTrue(TEXT("the same blocks whatever the order"), bSame);
	return true;
}

// An air block is a building with nothing on the ground: lifted to its first storey of the kit (the ground storey's height for the
// first), storeys of one height all the way, no door, no ground storey's modules, no plinth or platform, soffits all over its underside.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityAirBlockFacadeTest, "PCGPlugins.CSRoadNet.City.AirBlockFacade",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityAirBlockFacadeTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	FFacadeKitShape Kit = CSCityAirTests_Kit();
	// Plinths and a platform to leave out.
	Kit.bHas[int32(EFacadeSlot::Plinth)] = true;
	Kit.Bounds[int32(EFacadeSlot::Plinth)] = FBox(FVector(0.0, -50.0, -100.0), FVector(300.0, 0.0, 0.0));
	Kit.PlinthSink = 100.0;
	FAirLot Air;
	Air.Id = 0x1234;
	Air.Block.Base = FVector(1000.0, 2000.0, 300.0);
	Air.Block.Front = FVector2D(0.0, -1.0);
	Air.Block.Width = 900.0;
	Air.Block.Depth = 600.0;
	Air.Block.Height = 800.0;
	Air.FirstStorey = 1;
	const FFacadeBuilding Building = AirBuilding(Air);
	const FFacadeLayout Out = LayoutFacade(Kit, Building);
	TestEqual(TEXT("a box, two storeys"), Out.Massing.Storeys, 2);
	TestEqual(TEXT("no door"), Out.Doors, 0u);
	TestEqual(TEXT("no ground storey modules"), Out.GroundCells, 0u);
	TestEqual(TEXT("no plinth"), Out.Plinths + Out.PlinthCorners, 0u);
	TestEqual(TEXT("no platform or stairs"), Out.Platforms + Out.Stairs, 0u);
	TestEqual(TEXT("wall and window bays all round, both storeys"), Out.FacadeCells, 2u * 2u * (3u + 2u));
	TestEqual(TEXT("a soffit under every bay"), Out.Soffits, 3u * 2u);
	TestEqual(TEXT("a roof tile on every bay"), Out.Roofs, 3u * 2u);
	// Lifted by the kit's ground storey: its floors meet the buildings' behind it.
	double Lowest = TNumericLimits<double>::Max();
	for (const FBox& Box : Out.Boxes[int32(EFacadeSlot::Wall)]) Lowest = FMath::Min(Lowest, Box.Min.Z);
	for (const FBox& Box : Out.Boxes[int32(EFacadeSlot::Window)]) Lowest = FMath::Min(Lowest, Box.Min.Z);
	TestTrue(TEXT("its walls start at the kit's first storey"), FMath::IsNearlyEqual(Lowest, 450.0, 0.5));
	for (const FBox& Box : Out.Boxes[int32(EFacadeSlot::Soffit)]) TestTrue(TEXT("its soffits' tops at its floor"), FMath::IsNearlyEqual(Box.Max.Z, 450.0, 0.5));
	double Highest = TNumericLimits<double>::Lowest();
	for (const FBox& Box : Out.Boxes[int32(EFacadeSlot::Wall)]) Highest = FMath::Max(Highest, Box.Max.Z);
	for (const FBox& Box : Out.Boxes[int32(EFacadeSlot::Window)]) Highest = FMath::Max(Highest, Box.Max.Z);
	TestTrue(TEXT("storeys of one height over it"), FMath::IsNearlyEqual(Highest, 450.0 + 800.0, 0.5));
	// Started a storey higher, a storey higher.
	Air.FirstStorey = 2;
	const FFacadeLayout Up = LayoutFacade(Kit, AirBuilding(Air));
	double UpLowest = TNumericLimits<double>::Max();
	for (const FBox& Box : Up.Boxes[int32(EFacadeSlot::Soffit)]) UpLowest = FMath::Min(UpLowest, Box.Max.Z);
	TestTrue(TEXT("second storey: soffits at 8.5 m"), FMath::IsNearlyEqual(UpLowest, 850.0, 0.5));
	return true;
}

// The field's building styles pick each building's kit by one vote over the cells along all its walls: every cell votes, an unset
// one and a style past the write's kits for 0 (the default kit), the most wins and a tie goes to the lower number. A bank keeps only
// the buildings that voted for its kit; the others have no tiers there. Each wall then varies within its kit: the sides' and back's
// own window odds.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityStyleVoteTest, "PCGPlugins.CSRoadNet.City.StyleVote",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityStyleVoteTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	const FFacadeKitShape Kit = CSCityAirTests_Kit();
	// 18 x 12 m, front +Y, three storeys, in the middle of a page.
	FFacadeBuilding Building;
	Building.Block.Base = FVector(3200.0, 3200.0, 0.0);
	Building.Block.Front = FVector2D(0.0, 1.0);
	Building.Block.Width = 1800.0;
	Building.Block.Depth = 1200.0;
	Building.Block.Height = 1200.0;
	Building.Seed = 7;
	Building.Shape = ECSCityMassShape::Box;
	Building.Stack = ECSCityMassStack::None;
	const FVector2D Middle(Building.Block.Base);
	auto Paint = [&](double X0, double Y0, double X1, double Y1, int32 Style) { Field->SetBuildingStyleInBox(Middle + FVector2D(X0, Y0), Middle + FVector2D(X1, Y1), Style); };
	auto Vote = [&](int32 Kits) { return MassFacade(Kit, Building, Field->GpuField(), 0, Kits).Style; };

	TestEqual(TEXT("nothing painted: no style"), Vote(3), 0);
	Paint(-1500.0, -1000.0, 1500.0, 1000.0, 2);
	TestEqual(TEXT("all round style 2"), Vote(3), 2);
	TestEqual(TEXT("past the write's kits: the default"), Vote(1), 0);
	TestTrue(TEXT("a style layer costs a page's bytes"), Field->GpuBytes() > 0);
	// Its own bank keeps it, another has nothing of it.
	TestTrue(TEXT("bank 2 draws it"), MassFacade(Kit, Building, Field->GpuField(), 2, 3).Tiers.Num() > 0);
	TestEqual(TEXT("bank 0 has nothing of it"), MassFacade(Kit, Building, Field->GpuField(), 0, 3).Tiers.Num(), 0);
	TestEqual(TEXT("no style kits: every building is the write's"), MassFacade(Kit, Building, Field->GpuField(), 0, 0).Tiers.Num(), 1);
	// The most wins: the -X half 1, the +X half 2, the back strip too 2: style 2 has more of the walls.
	Paint(-1500.0, -1000.0, -1.0, 1000.0, 1);
	Paint(-1500.0, -1000.0, 1500.0, -500.0, 2);
	TestEqual(TEXT("most of the walls: 2"), Vote(3), 2);
	// A tie goes to the lower number: the -X half 1, the +X half 3 (mirror image).
	Field->ClearField();
	Paint(-1500.0, -1000.0, -1.0, 1000.0, 1);
	Paint(1.0, -1000.0, 1500.0, 1000.0, 3);
	TestEqual(TEXT("a tie: the lower number"), Vote(3), 1);
	// Unset cells vote for the default: a building only touching a patch of style 3 (3 of its 20 samples) stays 0, one mostly on it
	// (12 of 20, the -X end left unset) takes it.
	Field->ClearField();
	Paint(-1000.0, 500.0, -600.0, 700.0, 3);
	TestEqual(TEXT("touching a patch: the default"), Vote(3), 0);
	Field->ClearField();
	Paint(-400.0, -1000.0, 1500.0, 1000.0, 3);
	TestEqual(TEXT("mostly on a patch: it"), Vote(3), 3);
	Field->ClearField();

	// Each wall's variant: windows on the front only.
	FFacadeKitShape Plain = Kit;
	Plain.WindowChance = 1.0;
	Plain.SideWindowChance = 0.0;
	Plain.BackWindowChance = 0.0;
	const FFacadeLayout Out = LayoutFacade(Plain, Building);
	int32 Elsewhere = 0;
	for (const FBox& Box : Out.Boxes[int32(EFacadeSlot::Window)]) Elsewhere += Box.GetCenter().Y < 0.5 * Building.Block.Depth - 100.0 ? 1 : 0;
	TestTrue(TEXT("windows on the front"), Out.Counts[int32(EFacadeSlot::Window)] > 0);
	TestEqual(TEXT("no windows on the sides or the back"), Elsewhere, 0);
	return true;
}

// A street with air blocks over it and two kits in its field: every block stands clear of the middle, the write lands in a bank of
// components a kit, and the buildings painted with the second style are drawn from it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityStreetAirStylesTest, "PCGPlugins.CSRoadNet.City.StreetAirStyles",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityStreetAirStylesTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	UCSCityFacadeKit* Kit = UCSCityFacadeKit::Default();
	if (!TestNotNull(TEXT("default kit"), Kit)) return false;
	// A second kit: the default's modules, all windows on the front, none on the sides or the back.
	UCSCityFacadeKit* Second = DuplicateObject<UCSCityFacadeKit>(Kit, GetTransientPackage());
	Second->WindowChance = 1.0f;
	Second->SideWindowChance = 0.0f;
	Second->BackWindowChance = 0.0f;
	ACSCityStreetActor* Street = World->SpawnActor<ACSCityStreetActor>();
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Street->ApplyFabric(ECSCityFabric::StreetWall);
	Street->Vacancy = 0.0f;
	Street->StreetWidth = 12.0f;
	Street->bOnGround = false;
	Street->Kit = Kit;
	Street->StyleKits = { Second };
	Street->AirBlocks.bEnabled = true;
	Street->AirBlocks.Chance = 1.0f;
	Street->Street->SetSplinePoints({ FVector(0.0, 0.0, 0.0), FVector(12000.0, 0.0, 0.0) }, ESplineCoordinateSpace::World);
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	// The second style over the +X half of the street.
	Field->SetBuildingStyleInBox(FVector2D(6000.0, -6000.0), FVector2D(14000.0, 6000.0), 1);
	Street->Rebuild();
	// The plots and the air blocks come back from the GPU, and the modules are written with them.
	CSMeshWrite::LandMeshWrites();
	TestTrue(TEXT("buildings"), Street->NumBuildings >= 4);
	TestTrue(TEXT("air blocks"), Street->NumAirBlocks >= 4);
	TestEqual(TEXT("a bank of components a kit"), Street->Facade.Num(), 2 * CSCity::FacadeAllSlots);
	int32 Default = 0;
	int32 Styled = 0;
	for (int32 Slot = 0; Slot < Street->Facade.Num(); Slot++)
	{
		const UCSGpuInstancedMeshComponent* Component = Street->Facade[Slot];
		if (!Component || !Component->HasInstanceSourceGPU()) continue;
		(Slot < CSCity::FacadeAllSlots ? Default : Styled) += Component->DebugReadDrawnInstanceCountSync();
	}
	AddInfo(FString::Printf(TEXT("%d buildings, %d air blocks; %d modules from the default kit, %d from the second"), Street->NumBuildings, Street->NumAirBlocks, Default, Styled));
	TestTrue(TEXT("both kits draw"), Default > 0 && Styled > 0);
	// Nothing painted: one kit, its bank only.
	Field->ClearField();
	Street->Rebuild();
	CSMeshWrite::LandMeshWrites();
	int32 Left = 0;
	for (int32 Slot = CSCity::FacadeAllSlots; Slot < Street->Facade.Num(); Slot++)
	{
		const UCSGpuInstancedMeshComponent* Component = Street->Facade[Slot];
		if (Component && Component->HasInstanceSourceGPU()) Left += Component->DebugReadDrawnInstanceCountSync();
	}
	TestEqual(TEXT("unpainted: nothing from the second kit"), Left, 0);
	return true;
}

// A network's air blocks (CityEditGpu C2): laid out on the GPU in the scan of its building tiles, written with the tiles. A street of plots
// along +X with the default kit: blocks along both sides, over the street only; a cross road takes those within its band; a field stroke
// clear of every plot and block writes no tile (the tiles' fingerprints know the blocks: they are no longer all written again); switched off,
// they go.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityNetworkAirBlocksTest, "PCGPlugins.CSRoadNet.City.NetworkAirBlocks",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityNetworkAirBlocksTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->bBatchBuildings = true;
	// The base over the roads and 50 m round them (the default box of the morning of 2026-12-11; a square about them would reach the far
	// stroke below).
	Network->Lots.BaseArea = FBox2D(FVector2D(-50.0, -50.0), FVector2D(210.0, 50.0));
	Network->bBuildGround = false;
	Network->Lots.MinWidth = 4.0f;
	Network->Lots.Vacancy = 0.0f;
	// The street's plots alone: what follows is asserted of them (the interior layer's plots would stand round them too, CSCityLotsInterior.h).
	Network->Lots.bInterior = false;
	Network->Lots.Setback = 3.0f;
	Network->BuildingKit = UCSCityFacadeKit::Default();
	Network->AirBlocks.bEnabled = true;
	Network->AirBlocks.Chance = 1.0f;
	auto Road = [&](const FVector& A, const FVector& B)
	{
		ACSRoadSplineActor* Spline = World->SpawnActor<ACSRoadSplineActor>();
		Spline->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
		Spline->Spline->Prefab = TEXT("Small Road");
		Spline->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::Local);
		Spline->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
		Spline->Spline->SetSplinePointType(1, ESplinePointType::Linear);
		return Spline;
	};
	Road(FVector(0.0, 0.0, 0.0), FVector(16000.0, 0.0, 0.0));
	Network->Rebuild();
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const double Half = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5;
	// The settings the build took (CSRoadNetworkActor.cpp: its kit's least size too, CityEditGpu wave 12 W2).
	const TSharedPtr<const CSCity::FFacadeKitTables> Tables = CSCity::FindKitTables(*UCSCityFacadeKit::Default());
	const CSCity::FAirLotSettings Settings = CSCity::AirLotSettings(Network->AirBlocks, 300.0, 400.0, Tables ? Tables->LeastSize(ECSCityCornerStyle::Auto) : 0.0);
	const TArray<CSCity::FAirLot> Air = Network->AirLotsForTest();
	AddInfo(FString::Printf(TEXT("%d air blocks over a 160 m street (%d listed), %d buildings"), Air.Num(), Network->AirListedForTest(), Network->NumBuildings));
	TestTrue(TEXT("built: blocks along the street"), Air.Num() >= 8);
	TestEqual(TEXT("built: counted"), Network->NumAirBlocks, Air.Num());
	int32 North = 0;
	for (const CSCity::FAirLot& One : Air)
	{
		double Near = TNumericLimits<double>::Max();
		double Far = 0.0;
		for (const FVector2D& Corner : One.Footprint)
		{
			Near = FMath::Min(Near, FMath::Abs(Corner.Y));
			Far = FMath::Max(Far, FMath::Abs(Corner.Y));
		}
		North += One.Block.Base.Y > 0.0 ? 1 : 0;
		TestTrue(FString::Printf(TEXT("built: block %llx stops half the centre gap short of the middle (%.1f)"), One.Id, Near), Near >= 0.5 * Settings.CentreGap - 1.0);
		TestTrue(FString::Printf(TEXT("built: block %llx reaches no further back than its embed (%.1f)"), One.Id, Far), Far <= Half + 300.0 + Settings.Embed + 1.0);
	}
	TestTrue(TEXT("built: both sides"), North > 0 && North < Air.Num());

	// A cross road at X = 80 m: none of the street's within its half width and the margin of it, none of its own (it has some, though no plots
	// of its own: a road that came lays none out) within the street's.
	Road(FVector(8000.0, -6000.0, 0.0), FVector(8000.0, 6000.0, 0.0));
	Network->Rebuild();
	CSMeshWrite::LandMeshWrites();
	const TArray<CSCity::FAirLot> Crossed = Network->AirLotsForTest();
	auto Along = [](const TArray<CSCity::FAirLot>& Blocks, bool bStreet)
	{
		TArray<const CSCity::FAirLot*> Out;
		for (const CSCity::FAirLot& One : Blocks) if ((FMath::Abs(One.Block.Front.Y) > 0.9) == bStreet) Out.Add(&One);
		return Out;
	};
	const int32 Before = Along(Air, true).Num();
	const int32 After = Along(Crossed, true).Num();
	AddInfo(FString::Printf(TEXT("crossed: %d of the street's blocks left of %d, %d along the cross road"), After, Before, Along(Crossed, false).Num()));
	TestTrue(TEXT("crossed: the street's near it go"), After < Before && After > 0);
	int32 Over = 0;
	for (const CSCity::FAirLot* One : Along(Crossed, true)) for (const FVector2D& Corner : One->Footprint) Over += FMath::Abs(Corner.X - 8000.0) < Half + Settings.JunctionMargin - 1.0 ? 1 : 0;
	for (const CSCity::FAirLot* One : Along(Crossed, false)) for (const FVector2D& Corner : One->Footprint) Over += FMath::Abs(Corner.Y) < Half + Settings.JunctionMargin - 1.0 ? 1 : 0;
	TestEqual(TEXT("crossed: none over the junction"), Over, 0);

	// A stroke of the field clear of every plot and block: looked at, nothing written.
	Field->SetBuildingStyleInBox(FVector2D(2000.0, 9000.0), FVector2D(4000.0, 9800.0), 1);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("far stroke: no tile written"), Network->BuildingTilesRebuilt, 0);
	TestEqual(TEXT("far stroke: the blocks as they were"), Network->AirLotsForTest().Num(), Crossed.Num());

	// Switched off: they go.
	Network->AirBlocks.bEnabled = false;
	Network->Rebuild();
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("off: none"), Network->AirLotsForTest().Num(), 0);
	TestEqual(TEXT("off: none counted"), Network->NumAirBlocks, 0);
	return true;
}

#endif
