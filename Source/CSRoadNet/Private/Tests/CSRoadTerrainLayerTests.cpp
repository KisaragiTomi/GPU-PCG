#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTerrainLayer.h"
#include "CSRoadTerrainTestUtils.h"
#include "CSRoadTestUtils.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "Landscape.h"
#include "LandscapeInfo.h"
#include "Misc/ScopeExit.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"

// The road network's terrain layer (CSRoadTerrainLayer.h) has the landscape merge again only the components within reach
// of what changed; with CSRoad.TerrainFullMerge 1 it merges every one. Either way the heightmaps must come out the same,
// byte for byte. PartialMerge: the preview's footprint (CSRoad.TerrainRoadMap 0); MapPartialMerge: the road map (1).

namespace
{
using CSRoadTerrainTests::FHeights;

// A landscape of 4 x 4 components (2 x 2 sections of 127 quads, 1 m a quad; 2 x 2 components a heightmap, as Palmsland's)
// with bumps of 2 m, shaped by a long road across its top row and a short road crossing it, built in tiles (bTiles) or whole.
// The short road moved 60 m and the landscape merged in whole (CSRoad.TerrainFullMerge 1): the ground changes; moved back it is
// as built, byte for byte. The same moves merging only the components the change reaches (0) merge some of them, not all,
// and leave the very heightmaps the whole merges left, byte for byte. What the layer draws is checked to be the same each
// time the road stands in a place (the footprint's hash, or the road map's content whatever its slots), so that a difference
// in the ground is the merge's.
bool CSRoadTerrainTests_PartialMerge(FAutomationTestBase& Test, bool bRoadMap)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		Test.AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	IConsoleVariable* FullMerge = IConsoleManager::Get().FindConsoleVariable(TEXT("CSRoad.TerrainFullMerge"));
	IConsoleVariable* RoadMap = IConsoleManager::Get().FindConsoleVariable(TEXT("CSRoad.TerrainRoadMap"));
	if (!Test.TestNotNull(TEXT("CSRoad.TerrainFullMerge"), FullMerge) || !Test.TestNotNull(TEXT("CSRoad.TerrainRoadMap"), RoadMap)) return false;
	const int32 FullMergeWas = FullMerge->GetInt();
	const int32 RoadMapWas = RoadMap->GetInt();
	ON_SCOPE_EXIT
	{
		FullMerge->Set(FullMergeWas, ECVF_SetByConsole);
		RoadMap->Set(RoadMapWas, ECVF_SetByConsole);
	};
	RoadMap->Set(bRoadMap ? 1 : 0, ECVF_SetByConsole);
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("editor world"), World)) return false;

	constexpr int32 Components = 4;
	ALandscape* Landscape = CSRoadTerrainTests::MakeLandscape(Test, World, Components, 127, [](int32 X, int32 Y) { return uint16(32768 + FMath::RoundToInt32(256.0 * FMath::Sin(X * 0.031) * FMath::Cos(Y * 0.023))); });
	if (!Landscape) return false;
	const FHeights Imported = CSRoadTerrainTests::Read(*Landscape);
	if (!Test.TestTrue(TEXT("imported: heightmaps read"), Imported.Mips.Num() > 0)) return false;

	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector::ZeroVector, FRotator::ZeroRotator);
	if (!Test.TestNotNull(TEXT("network actor"), Network)) return false;
	Network->bBuildOnLoad = false;
	Network->bBuildMarkings = false;
	Network->MinFreeVideoMemory = 0;
	Network->bShowTraffic = false;
	Network->bShapeTerrain = true;
	// The road map path follows edits in tiles: a whole build's every edit is a change of everything (merged whole once edits settle).
	Network->bLocalUpdate = bRoadMap;
	auto Road = [&](const TArray<FVector>& Points, const TCHAR* Prefab)
	{
		ACSRoadSplineActor* Spline = World->SpawnActor<ACSRoadSplineActor>();
		Spline->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
		Spline->Spline->Prefab = Prefab;
		Spline->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::Local);
		return Spline;
	};
	// The long road along y 300 m (the top row of components, y 254 to 508 m); the short one at x 200 m (the third
	// column), from y 50 m (the third row) up across the long one.
	Road({ FVector(-40000.0, 30000.0, 0.0), FVector(40000.0, 30000.0, 0.0) }, TEXT("Medium Road"));
	ACSRoadSplineActor* Short = Road({ FVector(20000.0, 5000.0, 0.0), FVector(20000.0, 40000.0, 0.0) }, TEXT("Small Road"));
	auto Settle = [&]()
	{
		if (bRoadMap) return CSRoadTerrainTests::Settle(*Network, *Landscape);
		for (int32 Frame = 0; Frame < 600 && (Network->IsBuilding() || Network->IsPreviewPending() || Network->IsUpdatePending()); Frame++)
		{
			Network->Tick(0.0f);
			FlushRenderingCommands();
			FPlatformProcess::Sleep(0.002f);
		}
		return true;
	};
	// The short road Shift (cm) along x from where it was made, the network built, what the layer follows made (the preview,
	// or the road map and the layer's asks) and the landscape's merge landed: the heightmaps then.
	auto Place = [&](double Shift, const TCHAR* What)
	{
		Short->Spline->SetLocationAtSplinePoint(0, FVector(20000.0 + Shift, 5000.0, 0.0), ESplineCoordinateSpace::Local);
		Short->Spline->SetLocationAtSplinePoint(1, FVector(20000.0 + Shift, 40000.0, 0.0), ESplineCoordinateSpace::Local);
		Network->Rebuild();
		Test.TestTrue(FString::Printf(TEXT("%s: settled"), What), Settle());
		Test.TestEqual(FString::Printf(TEXT("%s: error"), What), Network->LastError, FString());
		Test.TestTrue(FString::Printf(TEXT("%s: built and its preview made"), What), !Network->IsBuilding() && !Network->IsPreviewPending() && !Network->IsTerrainPending());
		Test.TestTrue(FString::Printf(TEXT("%s: the landscape's merge landed"), What), CSRoad::LandLandscapeEdits(*Landscape));
		return CSRoadTerrainTests::Read(*Landscape);
	};

	FullMerge->Set(1, ECVF_SetByConsole);
	const FHeights Built = Place(0.0, TEXT("built"));
	if (bRoadMap) Test.TestTrue(FString::Printf(TEXT("built: roads in the map the layer reads (%d)"), Network->TerrainRoads), Network->TerrainRoads > 0);
	else Test.TestTrue(FString::Printf(TEXT("built: road pieces on the ground (%d)"), Network->TerrainPieces), Network->TerrainPieces > 0);
	Test.TestFalse(TEXT("built: the roads shaped the ground"), CSRoadTerrainTests::Diff(Imported, Built).IsEmpty());
	UCSRoadTerrainRenderer* Renderer = CSRoadTerrainTests::RendererOf(*Network, *Landscape);
	if (!Test.TestNotNull(TEXT("built: the CS2 Roads layer and its renderer"), Renderer)) return false;
	// What the layer draws each time the short road stands in a place: the same, else the ground may differ for that alone.
	auto Drawn = [&]() -> uint64
	{
		if (!bRoadMap) return Renderer->GetFootprintHash();
		const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
		return Map ? CSRoadTerrainTests::MapHash(*Map) : 0u;
	};
	const uint64 BuiltDrawn = Drawn();
	auto SameDrawn = [&](const TCHAR* What, uint64 Expected)
	{
		const uint64 Hash = Drawn();
		Test.TestTrue(FString::Printf(TEXT("%s: what the layer draws as before in that place (%016llx, %016llx)"), What, Hash, Expected), Hash == Expected);
	};

	Renderer->ResetAsksForTest();
	const FHeights Whole = Place(6000.0, TEXT("moved, whole merge"));
	const uint64 MovedDrawn = Drawn();
	if (bRoadMap)
	{
		Test.TestTrue(FString::Printf(TEXT("moved, whole merge: every component (%d of %d)"), Renderer->GetMergedComponents(), Renderer->GetLandscapeComponents()),
			Renderer->WholeAskedForTest() && Renderer->WasWholeMerge() && Renderer->GetMergedComponents() == Components * Components);
	}
	else
	{
		Test.TestTrue(FString::Printf(TEXT("moved, whole merge: every component (%d of %d)"), Renderer->GetMergedComponents(), Renderer->GetLandscapeComponents()),
			Renderer->WasWholeMerge() && Renderer->GetMergedComponents() == Components * Components);
	}
	Test.TestTrue(TEXT("moved, whole merge: another drawing"), MovedDrawn != BuiltDrawn);
	Test.TestFalse(TEXT("moved, whole merge: the ground changed"), CSRoadTerrainTests::Diff(Built, Whole).IsEmpty());
	Test.TestEqual(TEXT("back, whole merge: the ground as built, byte for byte"), CSRoadTerrainTests::Diff(Built, Place(0.0, TEXT("back, whole merge"))), FString());
	SameDrawn(TEXT("back, whole merge"), BuiltDrawn);

	FullMerge->Set(0, ECVF_SetByConsole);
	Renderer->ResetAsksForTest();
	const FHeights Partial = Place(6000.0, TEXT("moved, partial merge"));
	SameDrawn(TEXT("moved, partial merge"), MovedDrawn);
	if (bRoadMap)
	{
		// Every ask since the move, the collision's once edits settled among them.
		const int32 Asked = Renderer->ComponentsAskedForTest();
		Test.AddInfo(FString::Printf(TEXT("moved, partial merge: %d of %d components merged again"), Asked, Renderer->GetLandscapeComponents()));
		Test.TestTrue(FString::Printf(TEXT("moved, partial merge: some components, not every one (%d of %d)"), Asked, Renderer->GetLandscapeComponents()),
			!Renderer->WholeAskedForTest() && Asked > 0 && Asked < Components * Components);
	}
	else
	{
		const int32 Merged = Renderer->GetMergedComponents();
		Test.AddInfo(FString::Printf(TEXT("moved, partial merge: %d of %d components merged again"), Merged, Renderer->GetLandscapeComponents()));
		Test.TestTrue(FString::Printf(TEXT("moved, partial merge: some components, not every one (%d of %d)"), Merged, Renderer->GetLandscapeComponents()),
			!Renderer->WasWholeMerge() && Merged > 0 && Merged < Components * Components);
	}
	Test.TestEqual(TEXT("moved, partial merge: the ground the whole merge made, byte for byte"), CSRoadTerrainTests::Diff(Whole, Partial), FString());
	Test.TestEqual(TEXT("back, partial merge: the ground as built, byte for byte"), CSRoadTerrainTests::Diff(Built, Place(0.0, TEXT("back, partial merge"))), FString());
	SameDrawn(TEXT("back, partial merge"), BuiltDrawn);
	return true;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTerrainPartialMergeTest, "PCGPlugins.CSRoadNet.TerrainLayer.PartialMerge",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTerrainPartialMergeTest::RunTest(const FString& Parameters)
{
	return CSRoadTerrainTests_PartialMerge(*this, false);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTerrainMapPartialMergeTest, "PCGPlugins.CSRoadNet.TerrainLayer.MapPartialMerge",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTerrainMapPartialMergeTest::RunTest(const FString& Parameters)
{
	return CSRoadTerrainTests_PartialMerge(*this, true);
}

#endif
