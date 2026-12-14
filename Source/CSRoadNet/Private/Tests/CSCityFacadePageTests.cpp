#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/SceneComponent.h"
#include "CSCityAlleyRegion.h"
#include "CSCityBuildingActor.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityLotsUnpaintedPin.h"
#include "CSCityStreetActor.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadTestUtils.h"
#include "Components/BoxComponent.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/IConsoleManager.h"
#include "Misc/ScopeExit.h"
#include "RenderingThread.h"
#include "ScopedTransaction.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

// CityEditGpu C7 (CSCityFacade.h, "Pages"): an owner's facade output is a page; a road network's page holds several tiles' runs back to back
// in its families' rows, a family a (bank, slot, mesh); a city building's and a street's has one key.

namespace
{
// An actor to hang a page's components on: a scene root at the world's origin.
AActor* CSCityFacadePageTests_Owner(UWorld* World)
{
	AActor* Owner = World->SpawnActor<AActor>();
	if (!Owner) return nullptr;
	USceneComponent* Root = NewObject<USceneComponent>(Owner, TEXT("Root"));
	Owner->SetRootComponent(Root);
	Root->RegisterComponent();
	return Owner;
}

// A building of Width x Depth x Height cm, its front +Y, its base's middle at (X, Y).
CSCity::FFacadeBuilding CSCityFacadePageTests_Building(double X, double Y, double Width, double Depth, double Height, uint32 Seed)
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

// Count buildings in a row along +X, 60 m apart (nothing of one reaches another), from (X, Y).
TArray<CSCity::FFacadeBuilding> CSCityFacadePageTests_Row(int32 Count, double X, double Y, uint32 Seed)
{
	TArray<CSCity::FFacadeBuilding> Out;
	for (int32 Index = 0; Index < Count; Index++) Out.Add(CSCityFacadePageTests_Building(X + 6000.0 * Index, Y, 1500.0 + 300.0 * (Index % 3), 1200.0, 900.0 + 500.0 * (Index % 4), Seed + uint32(Index)));
	return Out;
}

// A family as its component draws it, its writes landed: the origins of the rows it draws (world), the rows hidden within its count, and its
// rows' buffer.
struct FCSCityFacadePageTests_Family
{
	CSCity::FFacadeFamilyForTest Family;
	TArray<FVector> Origins;
	int32 Hidden = 0;
	const FRDGPooledBuffer* Rows = nullptr;
};

TArray<FCSCityFacadePageTests_Family> CSCityFacadePageTests_Read(const CSCity::FFacadePage& Page)
{
	CSMeshWrite::LandMeshWrites();
	FlushRenderingCommands();
	TArray<FCSCityFacadePageTests_Family> Out;
	for (const CSCity::FFacadeFamilyForTest& Family : CSCity::FacadePageFamiliesForTest(Page))
	{
		FCSCityFacadePageTests_Family& One = Out.AddDefaulted_GetRef();
		One.Family = Family;
		const UCSGpuInstancedMeshComponent* Component = Family.Component;
		if (!IsValid(Component) || !Component->HasInstanceSourceGPU()) continue;
		One.Rows = Component->GetInstanceSourceGPU().PackedInstances.GetReference();
		TArray<FVector4f> Rows;
		if (!Component->DebugReadInstanceRowsSync(Rows)) continue;
		const FTransform ToWorld = Component->GetComponentTransform();
		for (int32 Row = 0; Row + CS_GPU_INSTANCED_ROW_FLOAT4S <= Rows.Num(); Row += CS_GPU_INSTANCED_ROW_FLOAT4S)
		{
			if (Rows[Row + 3].W < 0.0f)
			{
				One.Hidden++;
				continue;
			}
			One.Origins.Add(ToWorld.TransformPosition(FVector(Rows[Row + 3])));
		}
	}
	return Out;
}

// What a page draws checked against each standing building alone (LayoutFacade, slot by slot): every module drawn by the families of its
// slot, near the building it belongs to, none near a building gone, no row hidden in a module family. Returns the families as read.
TArray<FCSCityFacadePageTests_Family> CSCityFacadePageTests_Check(FAutomationTestBase& Test, const FString& Case, const CSCity::FFacadePage& Page, const CSCity::FFacadeKitShape& Shape,
	const TArray<CSCity::FFacadeBuilding>& Standing, const TArray<CSCity::FFacadeBuilding>& Gone)
{
	using namespace CSCity;
	const TArray<FCSCityFacadePageTests_Family> Families = CSCityFacadePageTests_Read(Page);
	TArray<TArray<int32>> Got;
	Got.SetNum(Standing.Num());
	for (TArray<int32>& Counts : Got) Counts.SetNumZeroed(FacadeSlots);
	int32 Stray = 0;
	int32 Far = 0;
	int32 Hidden = 0;
	for (const FCSCityFacadePageTests_Family& One : Families)
	{
		if (One.Family.Slot >= FacadeSlots) continue;
		Hidden += One.Hidden;
		for (const FVector& Origin : One.Origins)
		{
			// The nearest building's middle (they stand 60 m apart): a standing one's, or one gone.
			double Best = TNumericLimits<double>::Max();
			int32 Nearest = INDEX_NONE;
			bool bGone = false;
			for (int32 Index = 0; Index < Standing.Num(); Index++)
			{
				const double Distance = FVector2D::Distance(FVector2D(Origin), FVector2D(Standing[Index].Block.Base));
				if (Distance >= Best) continue;
				Best = Distance;
				Nearest = Index;
			}
			for (const FFacadeBuilding& Was : Gone) bGone |= FVector2D::Distance(FVector2D(Origin), FVector2D(Was.Block.Base)) < Best;
			if (bGone) Stray++;
			else if (Nearest == INDEX_NONE || Best > 2500.0) Far++;
			else Got[Nearest][One.Family.Slot]++;
		}
	}
	int32 Off = 0;
	for (int32 Index = 0; Index < Standing.Num(); Index++)
	{
		const FFacadeLayout Alone = LayoutFacade(Shape, Standing[Index]);
		for (int32 Slot = 0; Slot < FacadeSlots; Slot++)
		{
			if (Got[Index][Slot] == int32(Alone.Counts[Slot])) continue;
			if (Off++ < 3) Test.AddInfo(FString::Printf(TEXT("%s: building %d, slot %d: %d drawn, %u its own"), *Case, Index, Slot, Got[Index][Slot], Alone.Counts[Slot]));
		}
	}
	Test.TestEqual(Case + TEXT(": slots of a building drawn otherwise than it alone"), Off, 0);
	Test.TestEqual(Case + TEXT(": modules of buildings gone"), Stray, 0);
	Test.TestEqual(Case + TEXT(": modules far from every building"), Far, 0);
	Test.TestEqual(Case + TEXT(": rows hidden in the modules' runs"), Hidden, 0);
	return Families;
}

// The family of a bank's slot and mesh, if the page has it.
const FCSCityFacadePageTests_Family* CSCityFacadePageTests_Find(const TArray<FCSCityFacadePageTests_Family>& Families, int32 Slot, const UStaticMesh* Mesh)
{
	return Families.FindByPredicate([Slot, Mesh](const FCSCityFacadePageTests_Family& One) { return One.Family.Bank == 0 && One.Family.Slot == Slot && One.Family.Mesh == Mesh; });
}

// The families with a component both before and after that have another one after (a component made anew, where a landing should have
// given the old one its rows), and those whose rows are another buffer after.
FIntPoint CSCityFacadePageTests_Remade(const TArray<FCSCityFacadePageTests_Family>& Before, const TArray<FCSCityFacadePageTests_Family>& After)
{
	FIntPoint Out = FIntPoint::ZeroValue;
	for (const FCSCityFacadePageTests_Family& Now : After)
	{
		const FCSCityFacadePageTests_Family* Was = CSCityFacadePageTests_Find(Before, Now.Family.Slot, Now.Family.Mesh);
		if (!Now.Family.Component || !Was || !Was->Family.Component) continue;
		Out.X += Now.Family.Component != Was->Family.Component ? 1 : 0;
		Out.Y += Now.Rows != Was->Rows ? 1 : 0;
	}
	return Out;
}
}

// A page of three keys of the default kit (CityEditGpu C7): each family draws every key's modules, each building's its own; a key written
// again with its buildings moved a little keeps every family's component and rows; with fewer buildings its run shrinks and the runs after it
// move up; with more, the families grow (their components kept, given new rows); a key removed closes up on the GPU; the last one removed
// takes every component with it at once.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadePageRunsTest, "PCGPlugins.CSRoadNet.City.FacadePageRuns",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadePageRunsTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	UCSCityFacadeKit* Kit = UCSCityFacadeKit::Default();
	if (!TestNotNull(TEXT("the default kit (Scripts/CS2Road/MakeFacadeKit.py)"), Kit)) return false;
	AActor* Owner = CSCityFacadePageTests_Owner(World);
	if (!TestNotNull(TEXT("owner"), Owner)) return false;
	const TArray<TSharedRef<const FFacadeKitTables>> Banks = { KitTablesNow(*Kit) };
	const FFacadeKitShape& Shape = Banks[0]->Shape;

	int32 Published = 0;
	FFacadePageSetup Setup;
	Setup.Owner = Owner;
	Setup.Parent = Owner->GetRootComponent();
	Setup.Name = TEXT("PageTest");
	Setup.bManyKeys = true;
	Setup.OnComponents = [&Published](TConstArrayView<UCSGpuInstancedMeshComponent*>) { Published++; };
	const TSharedRef<FFacadePage> Page = MakeFacadePage(MoveTemp(Setup));
	const FIntPoint KeyA(0, 0);
	const FIntPoint KeyB(1, 0);
	const FIntPoint KeyC(0, 1);
	TArray<FFacadeBuilding> A = CSCityFacadePageTests_Row(3, 0.0, 0.0, 11);
	TArray<FFacadeBuilding> B = CSCityFacadePageTests_Row(2, 0.0, 8000.0, 21);
	const TArray<FFacadeBuilding> C = CSCityFacadePageTests_Row(4, 0.0, 16000.0, 31);
	auto All = [](std::initializer_list<const TArray<FFacadeBuilding>*> Parts)
	{
		TArray<FFacadeBuilding> Out;
		for (const TArray<FFacadeBuilding>* Part : Parts) Out.Append(*Part);
		return Out;
	};

	WriteFacade(*Page, KeyA, FVector::ZeroVector, Banks, A);
	WriteFacade(*Page, KeyB, FVector::ZeroVector, Banks, B);
	WriteFacade(*Page, KeyC, FVector::ZeroVector, Banks, C);
	TestTrue(TEXT("written: pending until landed"), FacadeKeyState(*Page, KeyA) == EFacadeKeyState::Pending);
	const TArray<FCSCityFacadePageTests_Family> Written = CSCityFacadePageTests_Check(*this, TEXT("written"), *Page, Shape, All({ &A, &B, &C }), {});
	TestTrue(TEXT("written: landed"), FacadeKeyState(*Page, KeyC) == EFacadeKeyState::Written);
	TestEqual(TEXT("written: three keys"), FacadePageKeys(*Page), 3);
	TestTrue(TEXT("written: the owner told of its components"), Published > 0);
	int32 Drawing = 0;
	for (const FCSCityFacadePageTests_Family& One : Written) Drawing += One.Origins.Num() > 0 ? 1 : 0;
	TestTrue(TEXT("written: families drawing"), Drawing > 0);

	// Moved 50 cm: every run as long as it was, in place.
	for (FFacadeBuilding& Building : B) Building.Block.Base.X += 50.0;
	WriteFacade(*Page, KeyB, FVector::ZeroVector, Banks, B);
	const TArray<FCSCityFacadePageTests_Family> Moved = CSCityFacadePageTests_Check(*this, TEXT("moved"), *Page, Shape, All({ &A, &B, &C }), {});
	const FIntPoint MovedRemade = CSCityFacadePageTests_Remade(Written, Moved);
	TestEqual(TEXT("moved: components made anew"), MovedRemade.X, 0);
	TestEqual(TEXT("moved: components given other rows"), MovedRemade.Y, 0);
	TestEqual(TEXT("moved: the key's landed writes"), FacadeKeyLandings(*Page, KeyB), 2u);
	TestEqual(TEXT("moved: the other keys' landed writes"), FacadeKeyLandings(*Page, KeyA) + FacadeKeyLandings(*Page, KeyC), 2u);

	// Fewer: B's runs shrink, C's move up within the rows they have.
	const TArray<FFacadeBuilding> Dropped(B.GetData() + 1, B.Num() - 1);
	B.SetNum(1);
	WriteFacade(*Page, KeyB, FVector::ZeroVector, Banks, B);
	const TArray<FCSCityFacadePageTests_Family> Fewer = CSCityFacadePageTests_Check(*this, TEXT("fewer"), *Page, Shape, All({ &A, &B, &C }), Dropped);
	const FIntPoint FewerRemade = CSCityFacadePageTests_Remade(Moved, Fewer);
	TestEqual(TEXT("fewer: components made anew"), FewerRemade.X, 0);
	TestEqual(TEXT("fewer: components given other rows"), FewerRemade.Y, 0);

	// More: the families outgrow their rows, their components kept.
	const TArray<FFacadeBuilding> More = CSCityFacadePageTests_Row(8, 0.0, 8000.0, 41);
	WriteFacade(*Page, KeyB, FVector::ZeroVector, Banks, More);
	const TArray<FCSCityFacadePageTests_Family> Grown = CSCityFacadePageTests_Check(*this, TEXT("more"), *Page, Shape, All({ &A, &More, &C }), {});
	const FIntPoint GrownRemade = CSCityFacadePageTests_Remade(Fewer, Grown);
	TestEqual(TEXT("more: components made anew"), GrownRemade.X, 0);
	TestTrue(TEXT("more: some families given larger rows"), GrownRemade.Y > 0);

	// A removed: the runs close up, no readback.
	RemoveFacadeKey(*Page, KeyA);
	TestTrue(TEXT("A removed: none of it asked for"), FacadeKeyState(*Page, KeyA) == EFacadeKeyState::None);
	CSCityFacadePageTests_Check(*this, TEXT("A removed"), *Page, Shape, All({ &More, &C }), A);

	// The last two: B on its way out, then C, the last, at once.
	RemoveFacadeKey(*Page, KeyB);
	RemoveFacadeKey(*Page, KeyC);
	TestEqual(TEXT("all removed: no keys"), FacadePageKeys(*Page), 0);
	TestEqual(TEXT("all removed: no components, there and then"), FacadePageComponents(*Page).Num(), 0);
	int32 Live = 0;
	for (const FCSCityFacadePageTests_Family& Was : Grown) Live += IsValid(Was.Family.Component) ? 1 : 0;
	TestEqual(TEXT("all removed: every component destroyed"), Live, 0);
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("all removed, landed: no components"), FacadePageComponents(*Page).Num(), 0);
	return true;
}

// A kit changed under a page of two keys (CityEditGpu C7): the key written with it has its walls in a family of the new mesh while the other
// key's stay in the old mesh's, both drawn; once the other key is written with it too, the old mesh's family loses its component. Families
// whose mesh did not change keep their components throughout.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadePageKitChangeTest, "PCGPlugins.CSRoadNet.City.FacadePageKitChange",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadePageKitChangeTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	UCSCityFacadeKit* Kit = UCSCityFacadeKit::Default();
	if (!TestNotNull(TEXT("the default kit (Scripts/CS2Road/MakeFacadeKit.py)"), Kit)) return false;
	UStaticMesh* WallMesh = Kit->Wall.Mesh;
	UStaticMesh* WindowMesh = Kit->Window.Mesh;
	if (!TestTrue(TEXT("the kit's walls and windows of meshes of their own"), WallMesh && WindowMesh && WallMesh != WindowMesh)) return false;
	// The same kit with its walls of the windows' mesh.
	UCSCityFacadeKit* Other = DuplicateObject<UCSCityFacadeKit>(Kit, GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UCSCityFacadeKit::StaticClass(), TEXT("DA_CSCityFacadePageTestsKit")));
	Other->Wall.Mesh = WindowMesh;
	AActor* Owner = CSCityFacadePageTests_Owner(World);
	if (!TestNotNull(TEXT("owner"), Owner)) return false;
	const TArray<TSharedRef<const FFacadeKitTables>> First = { KitTablesNow(*Kit) };
	const TArray<TSharedRef<const FFacadeKitTables>> Second = { KitTablesNow(*Other) };

	FFacadePageSetup Setup;
	Setup.Owner = Owner;
	Setup.Parent = Owner->GetRootComponent();
	Setup.Name = TEXT("KitChangeTest");
	Setup.bManyKeys = true;
	const TSharedRef<FFacadePage> Page = MakeFacadePage(MoveTemp(Setup));
	const FIntPoint KeyA(0, 0);
	const FIntPoint KeyB(1, 0);
	const TArray<FFacadeBuilding> A = CSCityFacadePageTests_Row(3, 0.0, 0.0, 51);
	const TArray<FFacadeBuilding> B = CSCityFacadePageTests_Row(3, 0.0, 8000.0, 61);
	auto Walls = [](const FFacadeKitShape& Shape, const TArray<FFacadeBuilding>& Buildings)
	{
		int32 Count = 0;
		for (const FFacadeBuilding& Building : Buildings) Count += int32(LayoutFacade(Shape, Building).Counts[int32(EFacadeSlot::Wall)]);
		return Count;
	};
	const int32 Wall = int32(EFacadeSlot::Wall);
	const int32 Roof = int32(EFacadeSlot::Roof);

	WriteFacade(*Page, KeyA, FVector::ZeroVector, First, A);
	WriteFacade(*Page, KeyB, FVector::ZeroVector, First, B);
	const TArray<FCSCityFacadePageTests_Family> Before = CSCityFacadePageTests_Read(*Page);
	const FCSCityFacadePageTests_Family* OldWalls = CSCityFacadePageTests_Find(Before, Wall, WallMesh);
	const FCSCityFacadePageTests_Family* Roofs = CSCityFacadePageTests_Find(Before, Roof, Kit->Roof.Mesh);
	if (!TestTrue(TEXT("first kit: its walls drawn"), OldWalls && OldWalls->Family.Component)) return false;
	TestEqual(TEXT("first kit: walls"), OldWalls->Origins.Num(), Walls(First[0]->Shape, A) + Walls(First[0]->Shape, B));
	UCSGpuInstancedMeshComponent* OldWallComponent = OldWalls->Family.Component;
	UCSGpuInstancedMeshComponent* RoofComponent = Roofs ? Roofs->Family.Component : nullptr;

	WriteFacade(*Page, KeyA, FVector::ZeroVector, Second, A);
	const TArray<FCSCityFacadePageTests_Family> Half = CSCityFacadePageTests_Read(*Page);
	const FCSCityFacadePageTests_Family* HalfOld = CSCityFacadePageTests_Find(Half, Wall, WallMesh);
	const FCSCityFacadePageTests_Family* HalfNew = CSCityFacadePageTests_Find(Half, Wall, WindowMesh);
	if (TestTrue(TEXT("half: both walls' families"), HalfOld && HalfNew))
	{
		TestTrue(TEXT("half: the old walls' component kept"), HalfOld->Family.Component == OldWallComponent);
		TestEqual(TEXT("half: the old walls, the other key's"), HalfOld->Origins.Num(), Walls(First[0]->Shape, B));
		TestTrue(TEXT("half: the new walls drawn"), HalfNew->Family.Component != nullptr);
		TestEqual(TEXT("half: the new walls, the key's written with the new kit"), HalfNew->Origins.Num(), Walls(Second[0]->Shape, A));
	}

	WriteFacade(*Page, KeyB, FVector::ZeroVector, Second, B);
	const TArray<FCSCityFacadePageTests_Family> After = CSCityFacadePageTests_Read(*Page);
	const FCSCityFacadePageTests_Family* AfterOld = CSCityFacadePageTests_Find(After, Wall, WallMesh);
	const FCSCityFacadePageTests_Family* AfterNew = CSCityFacadePageTests_Find(After, Wall, WindowMesh);
	TestTrue(TEXT("changed: the old walls' family without a component"), !AfterOld || !AfterOld->Family.Component);
	TestFalse(TEXT("changed: the old walls' component destroyed"), IsValid(OldWallComponent));
	if (TestNotNull(TEXT("changed: the new walls' family"), AfterNew)) TestEqual(TEXT("changed: every wall of the new mesh"), AfterNew->Origins.Num(), Walls(Second[0]->Shape, A) + Walls(Second[0]->Shape, B));
	if (RoofComponent)
	{
		const FCSCityFacadePageTests_Family* AfterRoofs = CSCityFacadePageTests_Find(After, Roof, Kit->Roof.Mesh);
		TestTrue(TEXT("changed: the roofs' component kept throughout"), AfterRoofs && AfterRoofs->Family.Component == RoofComponent);
	}
	CSCityFacadePageTests_Check(*this, TEXT("changed"), *Page, Second[0]->Shape, [&]() { TArray<FFacadeBuilding> Both = A; Both.Append(B); return Both; }(), {});
	RemoveFacadeKey(*Page, KeyA);
	RemoveFacadeKey(*Page, KeyB);
	return true;
}

// A network's building tiles in pages (CityEditGpu C7), the batch buildings of an alley region of the default kit: a tile's page is the one
// its key falls in (2 x 2 tiles); a tile size and page size changed while it stands keep the old pages drawn while the new ones are on their
// way, and let them go once those have landed, the same buildings standing. Needs the CS2 prefab data.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadePageRetireTest, "PCGPlugins.CSRoadNet.City.FacadePageRetire",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadePageRetireTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	IConsoleVariable* PageTiles = IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.BuildingPageTiles"));
	if (!TestNotNull(TEXT("CSCity.BuildingPageTiles"), PageTiles)) return false;
	const int32 PageTilesWere = PageTiles->GetInt();
	PageTiles->Set(2, ECVF_SetByCode);
	ON_SCOPE_EXIT { PageTiles->Set(PageTilesWere, ECVF_SetByCode); };

	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->TileSize = 64.0f;
	// The buildings' tiles of their own size (their default is 256 m whatever the roads').
	Network->BuildingTileSize = 64.0f;
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 400.0f; // the default base box (a square about the roads) only as wide as these roads need
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	ACSCityAlleyRegion* Region = World->SpawnActor<ACSCityAlleyRegion>();
	if (!TestNotNull(TEXT("alley region"), Region)) return false;
	Region->Bounds->SetBoxExtent(FVector(12000.0, 8000.0, 500.0));
	Region->Generate();
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const int32 Standing = Network->NumBuildings;
	TestTrue(TEXT("built: batch buildings"), Standing > 0);
	const TMap<FIntPoint, uint32> Tiles = Network->BuildingTileSerialsForTest();
	int32 Retired = 0;
	const int32 Pages = Network->BuildingPagesForTest(&Retired);
	AddInfo(FString::Printf(TEXT("built: %d buildings in %d tiles, %d pages"), Standing, Tiles.Num(), Pages));
	TestTrue(TEXT("built: fewer pages than tiles"), Pages > 0 && Pages < Tiles.Num());
	TestEqual(TEXT("built: no old pages"), Retired, 0);
	int32 Misplaced = 0;
	for (const TPair<FIntPoint, uint32>& Pair : Tiles)
	{
		const FIntPoint Page = Network->BuildingPageKeyForTest(Pair.Key);
		Misplaced += Page.X == FMath::FloorToInt32(Pair.Key.X / 2.0) && Page.Y == FMath::FloorToInt32(Pair.Key.Y / 2.0) ? 0 : 1;
	}
	TestEqual(TEXT("built: tiles off their 2 x 2 page"), Misplaced, 0);
	const int32 Corners = CSRoadTest::BuildingCorners(Network).Num();
	TestTrue(TEXT("built: modules drawn"), Corners > 0);

	// Smaller tiles a page of their own each, by a tick's build (which does not wait): the old pages drawn meanwhile.
	PageTiles->Set(1, ECVF_SetByCode);
	Network->BuildingTileSize = 32.0f;
	Network->RequestRebuild();
	Network->Tick(0.0f);
	Network->Tick(0.0f);
	Network->BuildingPagesForTest(&Retired);
	TestTrue(TEXT("resized, on its way: the old pages kept"), Retired > 0);
	TestTrue(TEXT("resized, on its way: the old pages still drawn"), CSRoadTest::BuildingCorners(Network).Num() >= Corners);
	CSRoadTest::TickBuild(Network);
	Network->FinishWrites();
	TestEqual(TEXT("resized: error"), Network->LastError, FString());
	const int32 NewPages = Network->BuildingPagesForTest(&Retired);
	TestEqual(TEXT("resized: no old pages left"), Retired, 0);
	TestEqual(TEXT("resized: the same buildings"), Network->NumBuildings, Standing);
	const TMap<FIntPoint, uint32> Small = Network->BuildingTileSerialsForTest();
	TestTrue(FString::Printf(TEXT("resized: more tiles, %d after %d"), Small.Num(), Tiles.Num()), Small.Num() > Tiles.Num());
	TestTrue(TEXT("resized: a page a tile at most"), NewPages > 0 && NewPages <= Small.Num());
	Misplaced = 0;
	for (const TPair<FIntPoint, uint32>& Pair : Small) Misplaced += Network->BuildingPageKeyForTest(Pair.Key) == Pair.Key ? 0 : 1;
	TestEqual(TEXT("resized: tiles off their own page"), Misplaced, 0);
	TestTrue(TEXT("resized: modules drawn"), CSRoadTest::BuildingCorners(Network).Num() > 0);

	// Batch buildings switched off: every page goes.
	Network->bBatchBuildings = false;
	Network->Rebuild();
	const int32 Left = Network->BuildingPagesForTest(&Retired);
	TestEqual(TEXT("switched off: pages, old ones too"), Left + Retired, 0);
	return true;
}

// A city building's and a street's facade (CityEditGpu C7: a page of one key): the components land in Facade, a bank's slots each, made at
// build time and kept out of undo and copies (the flags); a building written again keeps its components; a street whose buildings came
// in an undone transaction loses them on the undo (its Facade is not restored to name none of them, leaving them drawn); a building
// destroyed takes its components with it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeActorComponentsTest, "PCGPlugins.CSRoadNet.City.FacadeActorComponents",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeActorComponentsTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	if (!TestNotNull(TEXT("the default kit (Scripts/CS2Road/MakeFacadeKit.py)"), UCSCityFacadeKit::Default())) return false;
	const EPropertyFlags Kept = CPF_Transient | CPF_DuplicateTransient | CPF_NonTransactional | CPF_TextExportTransient;
	for (UClass* Class : { ACSCityBuildingActor::StaticClass(), ACSCityStreetActor::StaticClass() })
	{
		const FProperty* Facade = FindFProperty<FProperty>(Class, TEXT("Facade"));
		TestTrue(FString::Printf(TEXT("%s: Facade kept out of undo and copies"), *Class->GetName()), Facade && Facade->HasAllPropertyFlags(Kept));
	}
	auto Live = [](const AActor* Actor)
	{
		TArray<UCSGpuInstancedMeshComponent*> Out;
		Actor->GetComponents<UCSGpuInstancedMeshComponent>(Out);
		Out.RemoveAll([](const UCSGpuInstancedMeshComponent* Component) { return !IsValid(Component); });
		return Out;
	};
	auto Held = [](const TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>& Facade)
	{
		TArray<UCSGpuInstancedMeshComponent*> Out;
		for (UCSGpuInstancedMeshComponent* Component : Facade) if (IsValid(Component)) Out.Add(Component);
		return Out;
	};

	ACSCityBuildingActor* Building = World->SpawnActor<ACSCityBuildingActor>(FVector(2000.0, 3000.0, 0.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("city building"), Building)) return false;
	CSMeshWrite::LandMeshWrites();
	const TArray<UCSGpuInstancedMeshComponent*> Made = Held(Building->Facade);
	TestEqual(TEXT("building: a bank's slots"), Building->Facade.Num(), FacadeAllSlots);
	TestTrue(TEXT("building: components"), Made.Num() > 0);
	int32 Flagged = 0;
	for (const UCSGpuInstancedMeshComponent* Component : Made) Flagged += Component->HasAllFlags(RF_Transient | RF_DuplicateTransient | RF_TextExportTransient) ? 1 : 0;
	TestEqual(TEXT("building: components never saved, duplicated or exported"), Flagged, Made.Num());
	TestEqual(TEXT("building: the components it keeps are all it has"), Live(Building).Num(), Made.Num());
	Building->SetActorLocation(FVector(2050.0, 3000.0, 0.0));
	Building->Rebuild();
	CSMeshWrite::LandMeshWrites();
	const TArray<UCSGpuInstancedMeshComponent*> Again = Held(Building->Facade);
	bool bSame = Again.Num() == Made.Num();
	for (UCSGpuInstancedMeshComponent* Component : Made) bSame &= Again.Contains(Component);
	TestTrue(TEXT("building moved: the same components"), bSame);

	if (GEditor)
	{
		ACSCityStreetActor* Street = World->SpawnActor<ACSCityStreetActor>();
		if (!TestNotNull(TEXT("street"), Street)) return false;
		Street->ApplyFabric(ECSCityFabric::StreetWall);
		Street->Sides = ECSCityStreetSides::Right;
		Street->StreetWidth = 10.0f;
		Street->bOnGround = false;
		Street->Vacancy = 1.0f;
		Street->Street->SetSplinePoints({ FVector(0.0, 20000.0, 0.0), FVector(12000.0, 20000.0, 0.0) }, ESplineCoordinateSpace::World);
		Street->Rebuild();
		CSMeshWrite::LandMeshWrites();
		if (TestEqual(TEXT("street, every plot open: no buildings"), Street->NumBuildings + Street->NumAirBlocks, 0))
		{
			TestEqual(TEXT("street, every plot open: no components"), Live(Street).Num(), 0);
			{
				FScopedTransaction Transaction(NSLOCTEXT("CSCityFacadePageTests", "Built", "Build the Street"));
				Street->Modify();
				Street->Vacancy = 0.0f;
				Street->Rebuild();
			}
			CSMeshWrite::LandMeshWrites();
			TestTrue(TEXT("street built: buildings"), Street->NumBuildings > 0);
			const int32 Components = Live(Street).Num();
			TestTrue(TEXT("street built: components"), Components > 0);
			TestEqual(TEXT("street built: the components it keeps are all it has"), Held(Street->Facade).Num(), Components);
			TestTrue(TEXT("undo: undone"), GEditor->UndoTransaction());
			CSMeshWrite::LandMeshWrites();
			TestEqual(TEXT("undo: every plot open again"), Street->NumBuildings, 0);
			TestEqual(TEXT("undo: no components left drawing"), Live(Street).Num(), 0);
		}
	}

	Building->Destroy();
	int32 Left = 0;
	for (const UCSGpuInstancedMeshComponent* Component : Again) Left += IsValid(Component) ? 1 : 0;
	TestEqual(TEXT("building destroyed: its components with it"), Left, 0);
	return true;
}

#endif
