#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/SplineComponent.h"
#include "CSCityFieldActor.h"
#include "CSCityGroundKit.h"
#include "CSCityGroundProps.h"
#include "CSCityGroundPropsWrite.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSMesh.h"
#include "CSMeshRenderComponent.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
// The tiles whose prop hash is not what it was (or is new).
TArray<FIntPoint> GroundPropsNetworkTests_Changed(const TMap<FIntPoint, uint64>& Before, const TMap<FIntPoint, uint64>& After)
{
	TArray<FIntPoint> Out;
	for (const TPair<FIntPoint, uint64>& Pair : After) if (const uint64* Old = Before.Find(Pair.Key); !Old || *Old != Pair.Value) Out.Add(Pair.Key);
	return Out;
}
}

// The ground props on a network (CSCityGroundPropsWrite.h; ACSRoadNetworkActor::PropsChanged), with a kit whose set places props only
// where the field paints their type. The first build writes every tile's props, none standing; an unchanged rebuild writes nothing. A prop
// stroke writes, there and then, the props of the tiles whose cells it changed (only tiles within the props' reach of it), no ground mesh,
// and asks for no rebuild, so no plot is laid out; its props land under it, and a rebuild after it writes nothing. Erasing it writes the
// same tiles again and brings every tile's prop hash back to what it was. The set taken off the kit lets every tile's props go, and the
// ground stays as it is (the set is not in GroundKitHash).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundPropsNetworkTest, "PCGPlugins.CSRoadNet.City.GroundPropsNetwork",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundPropsNetworkTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UCSCityGroundKit* Default = UCSCityGroundKit::Default();
	if (!Default)
	{
		AddWarning(TEXT("no ground kit: run Scripts/NightCity/MakeNCSimpleModules.py (skipped)"));
		return true;
	}
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (!TestNotNull(TEXT("the engine's cube"), Cube)) return false;

	// The default kit with a set of its own: type 1 a cube on a 60 cm footprint, dense, kept off nothing but the road; no type where the
	// field has none.
	UCSCityGroundKit* Kit = DuplicateObject<UCSCityGroundKit>(Default, GetTransientPackage());
	UCSCityGroundPropSet* Set = NewObject<UCSCityGroundPropSet>();
	Set->Types.SetNum(2);
	Set->Types[1].Name = TEXT("Test");
	Set->Types[1].AttemptsPerM2 = 0.5f;
	Set->Types[1].BuildingClearance = 0.0f;
	Set->Types[1].RoadClearance = 0.0f;
	Set->AutoType = 0;
	UCSCityGroundPropProfile* Profile = NewObject<UCSCityGroundPropProfile>();
	Profile->Mesh = Cube;
	Profile->Types = { 1 };
	Profile->bOverrideBounds = true;
	Profile->Bounds = FBox(FVector(-30.0, -30.0, 0.0), FVector(30.0, 30.0, 60.0));
	Set->Props.Add(Profile);
	Kit->Props = Set;
	TArray<FString> Problems;
	const CSCity::FGroundPropTable Table = CSCity::GroundPropTable(*Set, &Problems);
	TestEqual(TEXT("the set: its prop"), Table.Props.Num(), 1);

	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->TileSize = 64.0f;
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 350.0f; // the default base box (a square about the roads) only as wide as these roads need
	Network->bBuildGround = true;
	Network->GroundKit = Kit;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	// No buildings: the ground off the road is free.
	Network->Lots.Vacancy = 1.0f;
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!TestNotNull(TEXT("road"), Road)) return false;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = TEXT("Medium Road");
	Road->Spline->SetSplinePoints({ FVector(0.0, 0.0, 0.0), FVector(18000.0, 0.0, 0.0) }, ESplineCoordinateSpace::World);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;

	auto Build = [&]()
	{
		Network->Rebuild();
		Network->FinishWrites();
	};
	auto IsProps = [](const UActorComponent* Component) { return Component->GetName().StartsWith(TEXT("GroundProps")); };
	auto PropInstances = [&]()
	{
		CSMeshWrite::LandMeshWrites();
		int32 Count = 0;
		for (const UCSGpuInstancedMeshComponent* Component : CSRoadTest::Built<UCSGpuInstancedMeshComponent>(Network)) if (IsProps(Component) && Component->HasInstanceSourceGPU()) Count += Component->DebugReadDrawnInstanceCountSync();
		return Count;
	};
	auto PropComponents = [&]()
	{
		int32 Count = 0;
		for (const UCSGpuInstancedMeshComponent* Component : CSRoadTest::Built<UCSGpuInstancedMeshComponent>(Network)) Count += IsProps(Component) ? 1 : 0;
		return Count;
	};
	// The ground tiles' meshes by name: a tile written again draws another mesh.
	auto GroundMeshes = [&]()
	{
		CSMeshWrite::LandMeshWrites();
		TMap<FString, const UCSMesh*> Out;
		for (const UCSMeshRenderComponent* Component : CSRoadTest::Built<UCSMeshRenderComponent>(Network)) if (Component->GetName().StartsWith(TEXT("GroundTile"))) Out.Add(Component->GetName(), Component->GetGpuMesh());
		return Out;
	};
	auto SameMeshes = [](const TMap<FString, const UCSMesh*>& A, const TMap<FString, const UCSMesh*>& B)
	{
		if (A.Num() != B.Num()) return false;
		for (const TPair<FString, const UCSMesh*>& Pair : A) if (const UCSMesh* const* Other = B.Find(Pair.Key); !Other || *Other != Pair.Value) return false;
		return true;
	};

	// The ground: the roads first, then the height map filled from them, then built over it.
	Build();
	Network->FillGroundHeightMap();
	Build();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const int32 Tiles = Network->NumGroundTiles;
	TestTrue(FString::Printf(TEXT("built: ground tiles (%d)"), Tiles), Tiles >= 4);
	TestEqual(TEXT("built: every tile's props written"), Network->GroundPropTilesRebuilt, Tiles);
	TestEqual(TEXT("built: nothing painted, no props standing"), PropInstances(), 0);
	const TMap<FIntPoint, uint64> Before = Network->GroundPropHashes();
	bool bHashed = Before.Num() == Tiles;
	for (const TPair<FIntPoint, uint64>& Pair : Before) bHashed &= Pair.Value != 0;
	TestTrue(TEXT("built: a prop hash a tile"), bHashed);
	Build();
	TestEqual(TEXT("again: no ground written"), Network->GroundTilesRebuilt, 0);
	TestEqual(TEXT("again: no props written"), Network->GroundPropTilesRebuilt, 0);

	// A stroke of type 1, 8 m round a cell's middle 34 m off the road.
	const TMap<FString, const UCSMesh*> Meshes = GroundMeshes();
	TestTrue(TEXT("built: ground meshes"), Meshes.Num() > 0);
	const FVector2D At(9400.0, 3400.0);
	const double Radius = 800.0;
	Field->BrushChannel = ECSCityFieldChannel::PropType;
	Field->BrushRadius = float(Radius * 0.01);
	Field->BrushPropType = 1;
	const bool bPendingBefore = Network->IsUpdatePending();
	Field->PaintDab(At);
	Field->EndPaintStroke();
	if (!bPendingBefore) TestFalse(TEXT("stroke: no rebuild asked for, so no plot laid out"), Network->IsUpdatePending());
	else AddInfo(TEXT("a rebuild was asked for before the stroke: whether the stroke asks for one is not checked"));
	Network->FinishWrites();
	TestEqual(TEXT("stroke: no ground written"), Network->GroundTilesRebuilt, 0);
	TestTrue(TEXT("stroke: the ground's meshes as they were"), SameMeshes(Meshes, GroundMeshes()));
	const TArray<FIntPoint> Changed = GroundPropsNetworkTests_Changed(Before, Network->GroundPropHashes());
	TestEqual(TEXT("stroke: the tiles whose props it changed, written"), Network->GroundPropTilesRebuilt, Changed.Num());
	const double TileCm = double(Network->GroundTileSizeInUse) * 100.0;
	const FIntPoint Under(FMath::FloorToInt32(At.X / TileCm), FMath::FloorToInt32(At.Y / TileCm));
	TestTrue(TEXT("stroke: the tile under it written"), Changed.Contains(Under));
	TestTrue(FString::Printf(TEXT("stroke: not every tile (%d of %d)"), Changed.Num(), Tiles), Changed.Num() < Tiles);
	// A tile's props read the field over the tile and the props' margin round it, and a cell further.
	const double Reach = CSCity::GroundPropMargin(Table) + CSCity::PropCellCm;
	const FBox2D Stroke(At - FVector2D(Radius + CSCity::PropCellCm), At + FVector2D(Radius + CSCity::PropCellCm));
	bool bNear = true;
	for (const FIntPoint& Key : Changed) bNear &= FBox2D(FVector2D(Key) * TileCm, FVector2D(Key + FIntPoint(1, 1)) * TileCm).ExpandBy(Reach).Intersect(Stroke);
	TestTrue(TEXT("stroke: only tiles whose props reach it"), bNear);
	const int32 Standing = PropInstances();
	TestTrue(FString::Printf(TEXT("stroke: props standing (%d)"), Standing), Standing > 0);
	// Where it painted: a cell takes the type if its middle is within the radius, a candidate the type of its cell; the cube's box a
	// little further.
	bool bUnder = true;
	for (const UCSGpuInstancedMeshComponent* Component : CSRoadTest::Built<UCSGpuInstancedMeshComponent>(Network))
	{
		if (!IsProps(Component) || !Component->HasInstanceSourceGPU()) continue;
		for (const FVector3f& Corner : CSRoadTest::InstanceCorners(Component)) bUnder &= FVector2D::Distance(FVector2D(Corner.X, Corner.Y), At) < Radius + CSCity::PropCellCm * 1.5 + 100.0;
	}
	TestTrue(TEXT("stroke: the props stand where it painted"), bUnder);
	Build();
	TestEqual(TEXT("rebuilt after it: no ground written"), Network->GroundTilesRebuilt, 0);
	TestEqual(TEXT("rebuilt after it: no props written"), Network->GroundPropTilesRebuilt, 0);

	// Erased: the same tiles written again, every prop hash as before the stroke, none standing.
	Field->BrushPropType = -1;
	Field->PaintDab(At);
	Field->EndPaintStroke();
	Network->FinishWrites();
	TestEqual(TEXT("erased: the same tiles written again"), Network->GroundPropTilesRebuilt, Changed.Num());
	TestEqual(TEXT("erased: every prop hash as before the stroke"), GroundPropsNetworkTests_Changed(Before, Network->GroundPropHashes()).Num(), 0);
	TestEqual(TEXT("erased: no props standing"), PropInstances(), 0);
	TestTrue(TEXT("erased: the ground's meshes still as they were"), SameMeshes(Meshes, GroundMeshes()));

	// The set taken off the kit: every tile's props go, the ground stays.
	Kit->Props = nullptr;
	Build();
	TestEqual(TEXT("no set: every tile's props let go"), Network->GroundPropTilesRebuilt, Tiles);
	TestEqual(TEXT("no set: no ground written"), Network->GroundTilesRebuilt, 0);
	TestEqual(TEXT("no set: no props' components"), PropComponents(), 0);
	return true;
}

#endif
