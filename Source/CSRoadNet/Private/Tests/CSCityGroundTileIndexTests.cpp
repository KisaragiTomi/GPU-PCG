#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Async/TaskGraphInterfaces.h"
#include "Components/SplineComponent.h"
#include "Containers/Ticker.h"
#include "CSCityBuildingActor.h"
#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityGroundKit.h"
#include "CSCityGroundResident.h"
#include "CSCityLayout.h"
#include "CSCityPathActor.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "RenderingThread.h"
#include "HAL/IConsoleManager.h"
#include "Misc/ScopeExit.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

// CityEditGpu wave 6 G6 (CSCityGroundResident.h): the ground's inputs kept by owner (a road, a terrace tile, a building tile, a path), changed
// only where what they are made of changed, and their index by ground tile written on the GPU.

namespace
{
using namespace CSCity;

const TCHAR* const CSCityGroundTileIndexTests_Kinds[GroundInputKinds] = { TEXT("surfaces"), TEXT("borders"), TEXT("plots"), TEXT("edges"), TEXT("paths") };

// What a network's edits bring on, as the editor's ticks do (its build, its preview, its plots on the GPU, its scans, the writes they make), all
// landed.
void CSCityGroundTileIndexTests_Settle(ACSRoadNetworkActor& Network)
{
	Network.FinishWrites();
	for (int32 Frame = 0; Frame < 3000; Frame++)
	{
		if (!Network.IsBuilding() && !Network.IsPreviewPending() && !Network.IsUpdatePending() && !Network.IsGroundScanPendingForTest() && !Network.IsLotsPendingForTest()
			&& CSMeshWrite::MeshWritesInFlight() == 0) break;
		Network.Tick(0.0f);
		FTSTicker::GetCoreTicker().Tick(0.0f);
		FlushRenderingCommands();
		if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		FPlatformProcess::Sleep(0.002f);
	}
	Network.FinishWrites();
}

// Every kind's index as the GPU wrote it against the CPU's own tests, tile for tile and entry for entry: how many tiles differ (the first few
// told); OutEntries, each kind's entries in all.
int32 CSCityGroundTileIndexTests_Index(FAutomationTestBase& Test, const ACSRoadNetworkActor& Network, const FString& What, int32 (&OutEntries)[GroundInputKinds])
{
	int32 Wrong = 0;
	for (int32 Kind = 0; Kind < GroundInputKinds; Kind++)
	{
		OutEntries[Kind] = 0;
		TMap<FIntPoint, TArray<uint32>> Cpu;
		TMap<FIntPoint, TArray<uint32>> Gpu;
		if (!Network.GroundIndexForTest(Kind, Cpu, Gpu))
		{
			if (Wrong++ < 6) Test.AddError(FString::Printf(TEXT("%s: %s: no index read back"), *What, CSCityGroundTileIndexTests_Kinds[Kind]));
			continue;
		}
		if (Cpu.Num() != Gpu.Num() && Wrong++ < 6) Test.AddError(FString::Printf(TEXT("%s: %s: %d tiles by the CPU's tests, %d read back"), *What, CSCityGroundTileIndexTests_Kinds[Kind], Cpu.Num(), Gpu.Num()));
		for (const TPair<FIntPoint, TArray<uint32>>& Pair : Cpu)
		{
			OutEntries[Kind] += Pair.Value.Num();
			const TArray<uint32>* Other = Gpu.Find(Pair.Key);
			if (Other && *Other == Pair.Value) continue;
			if (Wrong++ >= 6) continue;
			const TArray<uint32> None;
			const TArray<uint32>& Written = Other ? *Other : None;
			int32 First = 0;
			while (First < Pair.Value.Num() && First < Written.Num() && Pair.Value[First] == Written[First]) First++;
			Test.AddError(FString::Printf(TEXT("%s: %s: tile (%d, %d): %d entries by the CPU's tests, %d written by the GPU, the first that differs %d (record %s against %s)"), *What,
				CSCityGroundTileIndexTests_Kinds[Kind], Pair.Key.X, Pair.Key.Y, Pair.Value.Num(), Written.Num(), First,
				Pair.Value.IsValidIndex(First) ? *FString::FromInt(int32(Pair.Value[First])) : TEXT("none"), Written.IsValidIndex(First) ? *FString::FromInt(int32(Written[First])) : TEXT("none")));
		}
	}
	return Wrong;
}

// One kind's rows of every ground tile, as the GPU packs them from the sets kept there, against the CPU's gathering, bit for bit: how many tiles
// differ (the first few told); OutRead, how many of the kind the tiles read in all.
int32 CSCityGroundTileIndexTests_Rows(FAutomationTestBase& Test, const ACSRoadNetworkActor& Network, EGroundInput Kind, const FString& What, int32& OutRead)
{
	int32 Wrong = 0;
	OutRead = 0;
	const int32 Rows = int32(GroundInputRows(Kind));
	for (const TPair<FIntPoint, uint64>& Pair : Network.GroundHashesForTest())
	{
		FGroundTile Cpu;
		FGroundTile Gpu;
		if (!Network.GroundTileInputsForTest(Pair.Key, false, Cpu) || !Network.GroundTileInputsForTest(Pair.Key, true, Gpu)) continue;
		const TArray<FVector4f> A = PackGroundInputsForTest(Cpu).Rows[int32(Kind)];
		const TArray<FVector4f> B = PackGroundInputsForTest(Gpu).Rows[int32(Kind)];
		OutRead += A.Num() / Rows;
		if (A.Num() == B.Num() && (A.Num() == 0 || FMemory::Memcmp(A.GetData(), B.GetData(), A.Num() * sizeof(FVector4f)) == 0)) continue;
		if (Wrong++ >= 4) continue;
		int32 First = 0;
		while (First < A.Num() && First < B.Num() && FMemory::Memcmp(&A[First], &B[First], sizeof(FVector4f)) == 0) First++;
		Test.AddError(FString::Printf(TEXT("%s: tile (%d, %d): %s: %d gathered, %d packed on the GPU, the first row that differs %d (%s against %s)"), *What, Pair.Key.X, Pair.Key.Y,
			CSCityGroundTileIndexTests_Kinds[int32(Kind)], A.Num() / Rows, B.Num() / Rows, First, A.IsValidIndex(First) ? *A[First].ToString() : TEXT("none"),
			B.IsValidIndex(First) ? *B[First].ToString() : TEXT("none")));
	}
	return Wrong;
}

ACSRoadNetworkActor* CSCityGroundTileIndexTests_Network(UWorld* World)
{
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!Network) return nullptr;
	Network->bLocalUpdate = true;
	Network->TileSize = 64.0f;
	Network->bBatchBuildings = true;
	Network->bBuildGround = true;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	return Network;
}

ACSRoadSplineActor* CSCityGroundTileIndexTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B, const TCHAR* Prefab)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = Prefab;
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::World);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	return Road;
}

void CSCityGroundTileIndexTests_Move(ACSRoadSplineActor* Road, const FVector& A, const FVector& B)
{
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::World);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
}

// A terrace stroke of dabs From to To, a dab every 2 m, Levels up from the ground where it starts.
void CSCityGroundTileIndexTests_Stroke(ACSCityFieldActor* Field, const FVector2D& From, const FVector2D& To, float Radius, int32 Levels)
{
	Field->BrushChannel = ECSCityFieldChannel::Terrace;
	Field->BrushRadius = Radius;
	Field->BrushTerraceLevels = Levels;
	Field->BeginTerraceStroke(FVector(From, 0.0));
	const int32 Dabs = FMath::Max(FMath::CeilToInt32(FVector2D::Distance(From, To) / 200.0), 1);
	for (int32 I = 0; I <= Dabs; I++) Field->PaintDab(FMath::Lerp(From, To, double(I) / double(Dabs)));
	Field->EndPaintStroke();
}

// The engine's cube with Nanite on (as the plots' tests'), so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityGroundTileIndexTests_Cube(const TCHAR* Name)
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

bool CSCityGroundTileIndexTests_Ready(FAutomationTestBase& Test)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		Test.AddWarning(Lib.Error + TEXT(" (skipped)"));
		return false;
	}
	if (!UCSCityGroundKit::Default())
	{
		Test.AddWarning(TEXT("no ground kit: run Scripts/NightCity/MakeNCSimpleModules.py (skipped)"));
		return false;
	}
	return true;
}
}

// On a network with two roads crossing, batch buildings, a building placed by hand, the height map filled from the roads, a terrace and a path:
// after the build and after each edit (a terrace stroke across a tile's border, the path moved, a road moved, which lays plots out again, the
// building moved), every kind's index by ground tile as the GPU wrote it (GroundResidentIndexCS: an owner's share of a tile a thread group,
// count, prefix, scatter) is, tile for tile and entry for entry, the elements the CPU's own tests take for the tile in the gathering's order
// (the owners in their keys' order, each owner's elements in theirs).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundTileIndexGpuTest, "PCGPlugins.CSRoadNet.City.GroundTileIndexGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundTileIndexGpuTest::RunTest(const FString& Parameters)
{
	// CityEditGpu C3 (P2): the road sets hold the ground's roads only with CSCity.GroundRoadMap 0 (until step 4a takes them out).
	IConsoleVariable* RoadMapSwitch = IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.GroundRoadMap"));
	const int32 RoadMapWas = RoadMapSwitch ? RoadMapSwitch->GetInt() : 0;
	if (RoadMapSwitch) RoadMapSwitch->Set(0, ECVF_SetByCode);
	ON_SCOPE_EXIT
	{
		if (RoadMapSwitch) RoadMapSwitch->Set(RoadMapWas, ECVF_SetByCode);
	};
	if (!CSCityGroundTileIndexTests_Ready(*this)) return true;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityGroundTileIndexTests_Network(World);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->Lots.Seed = 3;
	ACSRoadSplineActor* Along = CSCityGroundTileIndexTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(18000.0, 0.0, 300.0), TEXT("Medium Road"));
	ACSRoadSplineActor* Across = CSCityGroundTileIndexTests_Road(World, Network, FVector(9000.0, -7000.0, 0.0), FVector(11000.0, 9000.0, 0.0), TEXT("Medium Road"));
	if (!TestNotNull(TEXT("roads"), Along) || !TestNotNull(TEXT("roads"), Across)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	auto Build = [&]()
	{
		Network->Rebuild();
		CSCityGroundTileIndexTests_Settle(*Network);
	};
	Build();
	Network->FillGroundHeightMap();
	// A terrace across the ground tiles' (and the terrace tiles') border at x = 64 m.
	Field->SetTerraceInBox(FVector2D(2000.0, 1500.0), FVector2D(8500.0, 4500.0), 225.0f);
	ACSCityBuildingActor* Building = World->SpawnActor<ACSCityBuildingActor>(FVector(14000.0, -3000.0, 0.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("building"), Building)) return false;
	Building->Rebuild();
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("path"), Path)) return false;
	Path->Width = 3.0f;
	Path->Path->SetSplinePoints({ FVector(4500.0, 900.0, 0.0), FVector(4500.0, 3600.0, 0.0) }, ESplineCoordinateSpace::World);
	Build();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	if (!TestTrue(TEXT("built: ground tiles"), Network->NumGroundTiles > 1)) return false;

	auto Check = [&](const FString& What)
	{
		int32 Entries[GroundInputKinds] = {};
		const int32 Wrong = CSCityGroundTileIndexTests_Index(*this, *Network, What, Entries);
		AddInfo(FString::Printf(TEXT("%s: %d surfaces, %d borders, %d plots, %d edges, %d paths in the tiles' runs"), *What, Entries[0], Entries[1], Entries[2], Entries[3], Entries[4]));
		TestEqual(What + TEXT(": every tile's entries as the GPU wrote them, the CPU's tests' entry for entry"), Wrong, 0);
		return TArray<int32>(Entries, GroundInputKinds);
	};
	const TArray<int32> Built = Check(TEXT("built"));
	for (int32 Kind = 0; Kind < GroundInputKinds; Kind++) TestTrue(FString::Printf(TEXT("built: %s in the index"), CSCityGroundTileIndexTests_Kinds[Kind]), Built[Kind] > 0);

	// A stroke biting the terrace's north edge where it crosses the ground tiles' border at x = 64 m (its outline's stretches in two terrace
	// tiles, and their ways across it, made again).
	CSCityGroundTileIndexTests_Stroke(Field, FVector2D(5800.0, 4100.0), FVector2D(7000.0, 4100.0), 4.0f, -3);
	Build();
	Check(TEXT("a stroke across a tile's border"));

	Path->Path->SetSplinePoints({ FVector(5500.0, 900.0, 0.0), FVector(5500.0, 3600.0, 0.0) }, ESplineCoordinateSpace::World);
	Build();
	Check(TEXT("the path moved"));

	CSCityGroundTileIndexTests_Move(Across, FVector(10000.0, -7000.0, 0.0), FVector(11500.0, 9000.0, 0.0));
	Build();
	Check(TEXT("a road moved"));

	Building->SetActorLocation(FVector(15500.0, -3500.0, 0.0));
	Building->Rebuild();
	Build();
	Check(TEXT("the building moved"));
	return true;
}

// A long terrace strip by a road over six terrace tiles, the height map filled round it: a stroke within one terrace tile, then one biting the
// strip's edge where it crosses two tiles' border. Each puts in again only the edges of the terrace tiles the field says came out different
// (none made anew; each such tile taken out and put in at most once an update; under half of what the edges' set holds uploaded), the edges every
// ground tile's passes read are, bit for bit, the CPU's gathering of the whole map's outlines (the ways across the crossing included), and
// nothing else was uploaded; a build with nothing changed uploads none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundEdgesByTerraceTileTest, "PCGPlugins.CSRoadNet.City.GroundEdgesByTerraceTile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundEdgesByTerraceTileTest::RunTest(const FString& Parameters)
{
	// CityEditGpu C3 (P2): the road sets hold the ground's roads only with CSCity.GroundRoadMap 0 (until step 4a takes them out).
	IConsoleVariable* RoadMapSwitch = IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.GroundRoadMap"));
	const int32 RoadMapWas = RoadMapSwitch ? RoadMapSwitch->GetInt() : 0;
	if (RoadMapSwitch) RoadMapSwitch->Set(0, ECVF_SetByCode);
	ON_SCOPE_EXIT
	{
		if (RoadMapSwitch) RoadMapSwitch->Set(RoadMapWas, ECVF_SetByCode);
	};
	if (!CSCityGroundTileIndexTests_Ready(*this)) return true;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityGroundTileIndexTests_Network(World);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->Lots.Vacancy = 1.0f;
	if (!TestNotNull(TEXT("road"), CSCityGroundTileIndexTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(43200.0, 0.0, 0.0), TEXT("Medium Road")))) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	auto Build = [&]()
	{
		Network->Rebuild();
		CSCityGroundTileIndexTests_Settle(*Network);
	};
	Build();
	Network->FillGroundHeightMap();
	// The strip: x 10 to 380 m (terrace tiles of 64 m, 0 to 5), y 15 to 45 m.
	Field->SetTerraceInBox(FVector2D(1000.0, 1500.0), FVector2D(38000.0, 4500.0), 225.0f);
	Build();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	if (!TestTrue(TEXT("built: ground tiles"), Network->NumGroundTiles > 4)) return false;
	{
		int32 Read = 0;
		TestEqual(TEXT("built: every tile's edges as gathered"), CSCityGroundTileIndexTests_Rows(*this, *Network, EGroundInput::TerraceEdges, TEXT("built"), Read), 0);
		TestTrue(TEXT("built: edges read"), Read > 0);
	}

	auto Check = [&](const TCHAR* What, TFunctionRef<void()> Edit)
	{
		Field->TerraceChains();
		const uint32 Since = Field->TerraceOutlineRevision();
		const TArray<int32> Before = Network->GroundInputUploadsForTest();
		Network->MarkGroundForTest();
		Edit();
		Build();
		TestEqual(FString::Printf(TEXT("%s: error"), What), Network->LastError, FString());
		Field->TerraceChains();
		TArray<FIntPoint> Changed;
		int32 Cells = 0;
		TestTrue(FString::Printf(TEXT("%s: the field says which terrace tiles came out different"), What), Field->TerraceTilesChangedSince(Since, Changed, Cells));
		TestTrue(FString::Printf(TEXT("%s: some did"), What), Changed.Num() > 0);
		const FGroundRoadUpdateStats Total = Network->GroundSetTotalsForTest(int32(EGroundInput::TerraceEdges));
		AddInfo(FString::Printf(TEXT("%s: %d terrace tiles came out different (%d cells wide); %d updates put in %d and took out %d terrace tiles' edges, %lld of %lld uint4s uploaded, %lld index entries written for %d ground tiles, %d terrace tiles kept"),
			What, Changed.Num(), Cells, Total.Kept, Total.Added, Total.Removed, Total.RowsUploaded, Total.Rows, Total.EntriesUploaded, Total.TilesTouched, Total.Owners));
		TestTrue(FString::Printf(TEXT("%s: the edges updated"), What), Total.Kept > 0);
		TestFalse(FString::Printf(TEXT("%s: the edges not made anew"), What), Total.bWhole);
		const int32 Most = Total.Kept * Changed.Num();
		TestTrue(FString::Printf(TEXT("%s: only the terrace tiles that came out different put in again (%d put in, %d taken out, %d at the most)"), What, Total.Added, Total.Removed, Most),
			Total.Added + Total.Removed > 0 && Total.Added <= Most && Total.Removed <= Most);
		TestTrue(FString::Printf(TEXT("%s: under half of the edges uploaded (%lld of %lld)"), What, Total.RowsUploaded, Total.Rows), Total.RowsUploaded * 2 < Total.Rows);
		TestTrue(FString::Printf(TEXT("%s: terrace tiles kept"), What), Total.Owners > Total.Added);
		const TArray<int32> Now = Network->GroundInputUploadsForTest();
		TestTrue(FString::Printf(TEXT("%s: the edges uploaded"), What), Now[int32(EGroundInput::TerraceEdges)] > Before[int32(EGroundInput::TerraceEdges)]);
		TestEqual(FString::Printf(TEXT("%s: the paths not"), What), Now[int32(EGroundInput::Paths)], Before[int32(EGroundInput::Paths)]);
		TestEqual(FString::Printf(TEXT("%s: the roads' surfaces not"), What), Now[int32(EGroundInput::Surfaces)], Before[int32(EGroundInput::Surfaces)]);
		TestEqual(FString::Printf(TEXT("%s: the roads' edges not"), What), Now[int32(EGroundInput::Borders)], Before[int32(EGroundInput::Borders)]);
		int32 Read = 0;
		TestEqual(FString::Printf(TEXT("%s: every tile's edges as gathered"), What), CSCityGroundTileIndexTests_Rows(*this, *Network, EGroundInput::TerraceEdges, What, Read), 0);
		int32 Entries[GroundInputKinds] = {};
		TestEqual(FString::Printf(TEXT("%s: the GPU's index the CPU's tests'"), What), CSCityGroundTileIndexTests_Index(*this, *Network, What, Entries), 0);
	};

	// A raised blob in the strip within terrace tile 5 (x 320 to 384 m), away from its borders.
	Check(TEXT("a stroke within a terrace tile"), [&]() { CSCityGroundTileIndexTests_Stroke(Field, FVector2D(34500.0, 3000.0), FVector2D(35500.0, 3000.0), 4.0f, 2); });
	// A notch down to the fill's level out of the strip's north edge, across the border of terrace tiles 4 and 5 (x = 320 m).
	Check(TEXT("a stroke across a terrace tiles' border"), [&]() { CSCityGroundTileIndexTests_Stroke(Field, FVector2D(31600.0, 4100.0), FVector2D(32400.0, 4100.0), 4.0f, -3); });

	// Nothing changed: nothing uploaded.
	const TArray<int32> Settled = Network->GroundInputUploadsForTest();
	Build();
	TestTrue(TEXT("unchanged: nothing uploaded"), Network->GroundInputUploadsForTest() == Settled);
	return true;
}

// A street of plots on both sides along +X and a side road far off, batch buildings drawn as instances, the height map filled from the roads:
// the side road moved across the street's north plots (C1 derives the plots near it again on the GPU). Only the building tiles whose plots
// changed are put in again (none made anew, the others kept, under all of what the plots' set holds uploaded); the ground tiles the GPU looked at
// since are only those the updates touched (the plots', the roads'), not every tile (before wave 6 G6, a plot laid out again had every tile
// looked at); every tile's plots read are the CPU's gathering, bit for bit, and the index the CPU's tests'.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundLotsByBuildingTileTest, "PCGPlugins.CSRoadNet.City.GroundLotsByBuildingTile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundLotsByBuildingTileTest::RunTest(const FString& Parameters)
{
	// CityEditGpu C3 (P2): the road sets hold the ground's roads only with CSCity.GroundRoadMap 0 (until step 4a takes them out).
	IConsoleVariable* RoadMapSwitch = IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.GroundRoadMap"));
	const int32 RoadMapWas = RoadMapSwitch ? RoadMapSwitch->GetInt() : 0;
	if (RoadMapSwitch) RoadMapSwitch->Set(0, ECVF_SetByCode);
	ON_SCOPE_EXIT
	{
		if (RoadMapSwitch) RoadMapSwitch->Set(RoadMapWas, ECVF_SetByCode);
	};
	if (!CSCityGroundTileIndexTests_Ready(*this)) return true;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityGroundTileIndexTests_Network(World);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bBakeNanite = false;
	// Building tiles as small as the roads' (64 m; 256 m by default), so the street's plots lie in several and an edit touches only some.
	Network->BuildingTileSize = 64.0f;
	Network->Lots.MinWidth = 4.0f;
	Network->Lots.Vacancy = 0.0f;
	Network->Lots.Setback = 3.0f;
	if (UStaticMesh* House = CSCityGroundTileIndexTests_Cube(TEXT("SM_CSCityGroundLotsByBuildingTile"))) Network->BuildingMeshes = { House };
	if (!TestNotNull(TEXT("street"), CSCityGroundTileIndexTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(16000.0, 0.0, 0.0), TEXT("Small Road")))) return false;
	ACSRoadSplineActor* Side = CSCityGroundTileIndexTests_Road(World, Network, FVector(-20000.0, 20000.0, 0.0), FVector(-20000.0, 26000.0, 0.0), TEXT("Small Road"));
	if (!TestNotNull(TEXT("side road"), Side)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	auto Build = [&]()
	{
		Network->Rebuild();
		CSCityGroundTileIndexTests_Settle(*Network);
	};
	Build();
	Network->FillGroundHeightMap();
	Build();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const int32 Tiles = Network->NumGroundTiles;
	if (!TestTrue(TEXT("built: ground tiles"), Tiles > 4)) return false;
	TestTrue(FString::Printf(TEXT("built: plots along both roads (%d)"), Network->LotsForTest().Num()), Network->LotsForTest().Num() >= 20);
	TestTrue(TEXT("built: the plots kept on the GPU"), Network->GroundSetStatsForTest(int32(EGroundInput::Lots)).Rows > 0);

	// The side road moved onto the street's north plots, north to south across them, stopping 14 m short of the street (as City.LotsGpuCut).
	Network->MarkGroundForTest();
	const double Keep = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5 + 150.0;
	const double X = 6500.0 + Keep + 200.0;
	CSCityGroundTileIndexTests_Move(Side, FVector(X, 1400.0, 0.0), FVector(X, 7000.0, 0.0));
	Build();
	TestEqual(TEXT("moved: error"), Network->LastError, FString());
	TestTrue(TEXT("moved: plots derived again on the GPU"), Network->LotsDerivedForTest() > 0);
	TSet<FIntPoint> LotTiles;
	const FGroundRoadUpdateStats Lots = Network->GroundSetTotalsForTest(int32(EGroundInput::Lots), &LotTiles);
	AddInfo(FString::Printf(TEXT("moved: %d updates of the plots put in %d and took out %d building tiles' plots, %lld of %lld uint4s uploaded, %lld index entries written for %d ground tiles; %d building tiles held"),
		Lots.Kept, Lots.Added, Lots.Removed, Lots.RowsUploaded, Lots.Rows, Lots.EntriesUploaded, Lots.TilesTouched, Lots.Owners));
	TestTrue(TEXT("moved: the plots updated"), Lots.Kept > 0);
	TestFalse(TEXT("moved: the plots not made anew"), Lots.bWhole);
	TestTrue(TEXT("moved: some building tiles' plots put in again"), Lots.Added > 0);
	TestTrue(FString::Printf(TEXT("moved: not every building tile's (%d put in, %d held)"), Lots.Added, Lots.Owners), Lots.Added < Lots.Owners);
	TestTrue(FString::Printf(TEXT("moved: not all the plots uploaded (%lld of %lld)"), Lots.RowsUploaded, Lots.Rows), Lots.RowsUploaded < Lots.Rows);
	// The tiles the scans looked at: only those the updates touched.
	TSet<FIntPoint> Touched;
	for (int32 Kind = 0; Kind < GroundInputKinds; Kind++)
	{
		TSet<FIntPoint> Of;
		Network->GroundSetTotalsForTest(Kind, &Of);
		Touched.Append(Of);
	}
	const TSet<FIntPoint> Looked = Network->GroundLookedAtSinceMarkForTest();
	int32 Off = 0;
	for (const FIntPoint& Key : Looked) if (!Touched.Contains(Key) && Off++ < 4) AddError(FString::Printf(TEXT("moved: ground tile (%d, %d) looked at, which no update touched"), Key.X, Key.Y));
	TestEqual(TEXT("moved: only the tiles the updates touched looked at"), Off, 0);
	AddInfo(FString::Printf(TEXT("moved: %d of %d ground tiles looked at (%d the plots' updates touched, %d all the updates)"), Looked.Num(), Network->NumGroundTiles, LotTiles.Num(), Touched.Num()));
	TestTrue(TEXT("moved: some looked at"), Looked.Num() > 0);
	TestTrue(FString::Printf(TEXT("moved: not every tile looked at (%d of %d)"), Looked.Num(), Network->NumGroundTiles), Looked.Num() < Network->NumGroundTiles);
	int32 Read = 0;
	TestEqual(TEXT("moved: every tile's plots as gathered"), CSCityGroundTileIndexTests_Rows(*this, *Network, EGroundInput::Lots, TEXT("moved"), Read), 0);
	TestTrue(TEXT("moved: plots read"), Read > 0);
	int32 Entries[GroundInputKinds] = {};
	TestEqual(TEXT("moved: the GPU's index the CPU's tests'"), CSCityGroundTileIndexTests_Index(*this, *Network, TEXT("moved"), Entries), 0);
	return true;
}

#endif
