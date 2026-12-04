// CityEditGpu wave 4 L: the batch buildings' plots on the GPU (CityEditGpu C1, scheme one; CSCityLotsGpu.h). A street of plots on both sides
// along +X at y = 0, 160 m long (ten 16 m slots a side), on a network at the world's origin; roads drawn, moved and taken away beside it.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFieldActor.h"
#include "CSCityLayout.h"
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
// The street's slots: 16 m along it, 2 m between plots; plots at least 4 m wide and deep (Lots.MinWidth), none left empty.
constexpr double CSCityLotsGpuTests_Length = 16000.0;
constexpr double CSCityLotsGpuTests_Setback = 300.0;

// The engine's cube with Nanite on (as CSCityTests'), so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityLotsGpuTests_Cube(const TCHAR* Name)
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

ACSRoadNetworkActor* CSCityLotsGpuTests_Network(UWorld* World, UStaticMesh* House)
{
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!Network) return nullptr;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->bBatchBuildings = true;
	Network->bBuildGround = false;
	Network->Lots.MinWidth = 4.0f;
	Network->Lots.Vacancy = 0.0f;
	// The street's plots alone: what follows is asserted of them (the interior layer's plots would stand round them too, CSCityLotsInterior.h).
	Network->Lots.bInterior = false;
	// The base as it was laid out: no reslot lays a road drawn or moved since out again (what follows is asserted of the base's plots).
	Network->Lots.bReslot = false;
	Network->Lots.Setback = float(CSCityLotsGpuTests_Setback * 0.01);
	if (House) Network->BuildingMeshes = { House };
	return Network;
}

// A straight road under the network (its space is the world's): Prefab from A to B.
ACSRoadSplineActor* CSCityLotsGpuTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B, const TCHAR* Prefab = TEXT("Small Road"))
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = Prefab;
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::Local);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	return Road;
}

void CSCityLotsGpuTests_Move(ACSRoadSplineActor* Road, const FVector& A, const FVector& B)
{
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::Local);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
}

// Half a road's width and half its setback: how far every plot keeps from its centre line.
double CSCityLotsGpuTests_Keep(const ACSRoadNetworkActor* Network, const TCHAR* Prefab = TEXT("Small Road"))
{
	return ACSRoadNetworkActor::RoadWidth(Network, Prefab) * 0.5 + CSCityLotsGpuTests_Setback * 0.5;
}

// How near a plot comes to segment AB (0 where they meet).
double CSCityLotsGpuTests_Gap(const CSCity::FPolygon& Plot, const FVector2D& A, const FVector2D& B)
{
	if (CSCity::Contains(Plot, A) || CSCity::Contains(Plot, B) || CSCity::SegmentHits(Plot, A, B)) return 0.0;
	double Best = TNumericLimits<double>::Max();
	for (int32 I = 0; I < Plot.Num(); I++)
	{
		const FVector2D& P = Plot[I];
		const FVector2D& Q = Plot[(I + 1) % Plot.Num()];
		Best = FMath::Min(Best, FVector2D::Distance(P, FMath::ClosestPointOnSegment2D(P, A, B)));
		Best = FMath::Min(Best, FVector2D::Distance(A, FMath::ClosestPointOnSegment2D(A, P, Q)));
		Best = FMath::Min(Best, FVector2D::Distance(B, FMath::ClosestPointOnSegment2D(B, P, Q)));
	}
	return Best;
}

// Every field of two plots bit for bit; what differs first, for the message.
bool CSCityLotsGpuTests_SameLot(const CSCity::FLot& A, const CSCity::FLot& B, FString& OutWhy)
{
	auto Field = [&OutWhy, &A](const TCHAR* Name, bool bSame)
	{
		if (!bSame && OutWhy.IsEmpty()) OutWhy = FString::Printf(TEXT("plot %llx: %s differs"), A.Id, Name);
		return bSame;
	};
	return Field(TEXT("id"), A.Id == B.Id) && Field(TEXT("corners"), A.Corners == B.Corners) && Field(TEXT("centre"), A.Centre == B.Centre) && Field(TEXT("front"), A.Front == B.Front)
		&& Field(TEXT("width"), A.Width == B.Width) && Field(TEXT("depth"), A.Depth == B.Depth) && Field(TEXT("base"), A.Base == B.Base) && Field(TEXT("height"), A.Height == B.Height)
		&& Field(TEXT("front heights"), A.FrontHeightStart == B.FrontHeightStart && A.FrontHeightEnd == B.FrontHeightEnd) && Field(TEXT("front room"), A.FrontRoom == B.FrontRoom)
		&& Field(TEXT("drop"), A.Drop == B.Drop && A.DropX == B.DropX && A.DropY == B.DropY);
}

// Two sets of plots (each by id) the same bit for bit; the first difference in OutWhy.
bool CSCityLotsGpuTests_Same(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, FString& OutWhy)
{
	OutWhy.Reset();
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++) if (!CSCityLotsGpuTests_SameLot(A[I], B[I], OutWhy)) return false;
	return true;
}

const CSCity::FLot* CSCityLotsGpuTests_Find(const TArray<CSCity::FLot>& Lots, uint64 Id)
{
	for (const CSCity::FLot& Lot : Lots) if (Lot.Id == Id) return &Lot;
	return nullptr;
}

// The plot of the street's side (+1 north, -1 south) whose middle is nearest X.
const CSCity::FLot* CSCityLotsGpuTests_Slot(const TArray<CSCity::FLot>& Lots, double Side, double X)
{
	const CSCity::FLot* Best = nullptr;
	for (const CSCity::FLot& Lot : Lots)
	{
		if (Lot.Centre.Y * Side <= 0.0 || FMath::Abs(Lot.Centre.Y) > 5000.0) continue;
		if (!Best || FMath::Abs(Lot.Centre.X - X) < FMath::Abs(Best->Centre.X - X)) Best = &Lot;
	}
	return Best;
}
}

// A road moved across the street's north plots, between two of them: it cuts both. What is left of one is narrower than the least size and goes;
// what is left of the other stands, narrower, with the plot's id, clear of the road. Plots far from it stay as they were, and the base too.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsGpuCutTest, "PCGPlugins.CSRoadNet.City.LotsGpuCut",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsGpuCutTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsGpuTests_Network(World, CSCityLotsGpuTests_Cube(TEXT("SM_CSCityLotsGpuCut")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	CSCityLotsGpuTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsGpuTests_Length, 0.0, 0.0));
	ACSRoadSplineActor* Side = CSCityLotsGpuTests_Road(World, Network, FVector(-20000.0, 20000.0, 0.0), FVector(-20000.0, 26000.0, 0.0));
	if (!TestNotNull(TEXT("side road"), Side)) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	const TArray<CSCity::FLot> Base = Network->BaseLotsForTest();
	TestTrue(FString::Printf(TEXT("built: plots along both roads (%d)"), Before.Num()), Before.Num() >= 20);
	TestEqual(TEXT("built: the base laid out once"), Network->LotBasesForTest(), 1);
	// Slot 4 of the north side runs from x = 65 m to 79 m, slot 5 from 81 m to 95 m.
	const CSCity::FLot* Cut = CSCityLotsGpuTests_Slot(Before, 1.0, 7200.0);
	const CSCity::FLot* Kept = CSCityLotsGpuTests_Slot(Before, 1.0, 8800.0);
	if (!TestNotNull(TEXT("built: the plot in slot 4"), Cut) || !TestNotNull(TEXT("built: the plot in slot 5"), Kept)) return false;
	const CSCity::FLot CutBefore = *Cut;
	const CSCity::FLot KeptBefore = *Kept;
	TestTrue(FString::Printf(TEXT("built: slots 4 and 5 where they should be (%.0f, %.0f)"), CutBefore.Centre.X, KeptBefore.Centre.X), FMath::Abs(CutBefore.Centre.X - 7200.0) < 1.0 && FMath::Abs(KeptBefore.Centre.X - 8800.0) < 1.0);

	// The side road moved onto the north plots, north to south across them: its band leaves 2 m of slot 4 (under the least size of 4 m) and the
	// rest of slot 5. It stops 14 m north of the street, short of joining it.
	const double Keep = CSCityLotsGpuTests_Keep(Network);
	const double X = 6500.0 + Keep + 200.0;
	const FVector2D A(X, 1400.0);
	const FVector2D B(X, 7000.0);
	CSCityLotsGpuTests_Move(Side, FVector(A, 0.0), FVector(B, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("moved: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> After = Network->LotsForTest();
	TestTrue(TEXT("moved: some plots derived again on the GPU"), Network->LotsDerivedForTest() > 0);
	TestEqual(TEXT("moved: the base not laid out again"), Network->LotBasesForTest(), 1);
	int32 Left = 0;
	for (const CSCity::FLot& Lot : After) Left += CSCity::Contains(CutBefore.Corners, Lot.Centre) ? 1 : 0;
	TestEqual(FString::Printf(TEXT("moved: what the road left of slot 4 (%.0f cm, the least is 400) is gone"), X - Keep - 6500.0), Left, 0);
	TestNull(TEXT("moved: slot 4's plot is gone"), CSCityLotsGpuTests_Find(After, CutBefore.Id));
	const double Room = 9500.0 - (X + Keep);
	if (Room >= 400.0 + CSCityLotsGpuTests_Length / 10.0 / 16.0 + 1.0)
	{
		const CSCity::FLot* Rest = CSCityLotsGpuTests_Find(After, KeptBefore.Id);
		if (TestNotNull(FString::Printf(TEXT("moved: slot 5's plot stands with its id (%.0f cm left of it)"), Room), Rest))
		{
			TestTrue(FString::Printf(TEXT("moved: slot 5's plot narrower (%.0f cm, was %.0f) and wide enough"), Rest->Width, KeptBefore.Width), Rest->Width < KeptBefore.Width - 100.0 && Rest->Width >= 399.0);
			TestTrue(FString::Printf(TEXT("moved: slot 5's plot as deep as it was (%.1f, was %.1f)"), Rest->Depth, KeptBefore.Depth), FMath::Abs(Rest->Depth - KeptBefore.Depth) < 5.0);
		}
	}
	else AddWarning(FString::Printf(TEXT("the side road is %.0f cm wide: no room left in slot 5 to check"), Keep * 2.0));
	int32 OnRoad = 0;
	for (const CSCity::FLot& Lot : After)
	{
		const double Gap = CSCityLotsGpuTests_Gap(Lot.Corners, A, B);
		if (Gap >= Keep - 2.0) continue;
		if (OnRoad++ < 4) AddError(FString::Printf(TEXT("moved: plot %llx at (%.0f, %.0f) comes %.1f cm from the side road (it keeps %.1f)"), Lot.Id, Lot.Centre.X, Lot.Centre.Y, Gap, Keep));
	}
	TestEqual(TEXT("moved: plots within the side road's band"), OnRoad, 0);
	// Plots 20 m and more past its band, and away from where it was, as they were (bit for bit: what the GPU derives again of a plot nothing
	// cuts or moves the front of is the base's plot itself).
	int32 Far = 0;
	int32 Changed = 0;
	FString Why;
	for (const CSCity::FLot& Lot : Before)
	{
		if (CSCityLotsGpuTests_Gap(Lot.Corners, A, B) < Keep + 2000.0 || Lot.Centre.X < -10000.0) continue;
		Far++;
		const CSCity::FLot* Now = CSCityLotsGpuTests_Find(After, Lot.Id);
		FString One;
		if (Now && CSCityLotsGpuTests_SameLot(*Now, Lot, One)) continue;
		if (Changed++ == 0) Why = Now ? One : FString::Printf(TEXT("plot %llx gone"), Lot.Id);
	}
	TestTrue(TEXT("moved: plots far from it"), Far >= 8);
	TestEqual(FString::Printf(TEXT("moved: plots far from it changed (%s)"), *Why), Changed, 0);
	const bool bBase = CSCityLotsGpuTests_Same(Network->BaseLotsForTest(), Base, Why);
	TestTrue(FString::Printf(TEXT("moved: the base as it was (%s)"), *Why), bBase);
	return true;
}

// A road drawn across the street's plots cuts them; taken away, every plot is the base's again, bit for bit, and so are the tiles.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsGpuBaseBackTest, "PCGPlugins.CSRoadNet.City.LotsGpuBaseBack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsGpuBaseBackTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsGpuTests_Network(World, CSCityLotsGpuTests_Cube(TEXT("SM_CSCityLotsGpuBaseBack")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	CSCityLotsGpuTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsGpuTests_Length, 0.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Base = Network->LotsForTest();
	TestTrue(TEXT("built: plots"), Base.Num() >= 16);
	const int32 Buildings = Network->NumBuildings;

	// A road across the north plots, a slant from (40 m, 13 m) to (120 m, 30 m): through several of them, short of the street. Drawn in the
	// editor's way (a tick's build that does not wait, then what it wrote landed).
	ACSRoadSplineActor* Across = CSCityLotsGpuTests_Road(World, Network, FVector(4000.0, 1300.0, 0.0), FVector(12000.0, 3000.0, 0.0));
	if (!TestNotNull(TEXT("road across"), Across)) return false;
	CSRoadTest::TickBuild(Network);
	TestEqual(TEXT("drawn: error"), Network->LastError, FString());
	TestFalse(TEXT("drawn: nothing still to land"), Network->IsLotsPendingForTest());
	const TArray<CSCity::FLot> Crossed = Network->LotsForTest();
	FString Why;
	TestFalse(TEXT("drawn: the plots it crosses are cut"), CSCityLotsGpuTests_Same(Crossed, Base, Why));
	TestTrue(TEXT("drawn: some building tiles written"), Network->BuildingTilesRebuilt > 0);
	const double Keep = CSCityLotsGpuTests_Keep(Network);
	int32 OnRoad = 0;
	for (const CSCity::FLot& Lot : Crossed) OnRoad += CSCityLotsGpuTests_Gap(Lot.Corners, FVector2D(4000.0, 1300.0), FVector2D(12000.0, 3000.0)) < Keep - 2.0 ? 1 : 0;
	TestEqual(TEXT("drawn: plots within its band"), OnRoad, 0);

	// Taken away: the base's plots, bit for bit.
	Across->Destroy();
	CSRoadTest::TickBuild(Network);
	TestEqual(TEXT("gone: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Back = Network->LotsForTest();
	const bool bBack = CSCityLotsGpuTests_Same(Back, Base, Why);
	TestTrue(FString::Printf(TEXT("gone: every plot the base's again (%s)"), *Why), bBack);
	TestEqual(TEXT("gone: as many buildings as before"), Network->NumBuildings, Buildings);
	TestEqual(TEXT("gone: the base not laid out again"), Network->LotBasesForTest(), 1);
	return true;
}

// The street moved 4 m north: its south plots' fronts come forward to its new kerb, a setback from it, and no further; the plots of a second
// street 26 m north of it, facing away from it, stay as they were: the street moved lies on their rays beyond their own road, and only the
// first road a ray meets counts.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsGpuFirstHitTest, "PCGPlugins.CSRoadNet.City.LotsGpuFirstHit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsGpuFirstHitTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsGpuTests_Network(World, CSCityLotsGpuTests_Cube(TEXT("SM_CSCityLotsGpuFirstHit")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	ACSRoadSplineActor* Street = CSCityLotsGpuTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsGpuTests_Length, 0.0, 0.0));
	CSCityLotsGpuTests_Road(World, Network, FVector(0.0, 2600.0, 0.0), FVector(CSCityLotsGpuTests_Length, 2600.0, 0.0));
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	const double HalfWidth = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5;
	// The street's own south plots (facing north), and the second street's north plots (north of it, facing south).
	TArray<CSCity::FLot> South;
	TArray<CSCity::FLot> North;
	for (const CSCity::FLot& Lot : Before)
	{
		if (Lot.Centre.Y < 0.0 && Lot.Front.Y > 0.5) South.Add(Lot);
		if (Lot.Centre.Y > 2600.0 && Lot.Front.Y < -0.5) North.Add(Lot);
	}
	TestTrue(FString::Printf(TEXT("built: plots south of the street (%d)"), South.Num()), South.Num() >= 8);
	TestTrue(FString::Printf(TEXT("built: plots north of the second street (%d)"), North.Num()), North.Num() >= 8);

	const double Moved = 400.0;
	CSCityLotsGpuTests_Move(Street, FVector(0.0, Moved, 0.0), FVector(CSCityLotsGpuTests_Length, Moved, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("moved: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> After = Network->LotsForTest();
	// Each south plot: its front a setback from the moved street's kerb, its back where it was.
	const double FrontY = Moved - HalfWidth - CSCityLotsGpuTests_Setback;
	int32 Projected = 0;
	for (const CSCity::FLot& Was : South)
	{
		const CSCity::FLot* Now = CSCityLotsGpuTests_Find(After, Was.Id);
		if (!Now)
		{
			AddError(FString::Printf(TEXT("moved: south plot %llx at x = %.0f gone"), Was.Id, Was.Centre.X));
			continue;
		}
		double Top = TNumericLimits<double>::Lowest();
		double NowBack = TNumericLimits<double>::Max();
		double WasBack = TNumericLimits<double>::Max();
		for (const FVector2D& Corner : Now->Corners) Top = FMath::Max(Top, Corner.Y);
		for (const FVector2D& Corner : Now->Corners) NowBack = FMath::Min(NowBack, Corner.Y);
		for (const FVector2D& Corner : Was.Corners) WasBack = FMath::Min(WasBack, Corner.Y);
		const bool bFront = FMath::Abs(Top - FrontY) < 2.0;
		const bool bBack = FMath::Abs(NowBack - WasBack) < 2.0;
		const bool bDeeper = FMath::Abs(Now->Depth - (Was.Depth + Moved)) < 2.0;
		if (bFront && bBack && bDeeper)
		{
			Projected++;
			continue;
		}
		AddError(FString::Printf(TEXT("moved: south plot %llx at x = %.0f: front at y = %.1f (the kerb's setback is at %.1f), back at %.1f (was %.1f), depth %.1f (was %.1f)"),
			Was.Id, Was.Centre.X, Top, FrontY, NowBack, WasBack, Now->Depth, Was.Depth));
	}
	TestEqual(TEXT("moved: south plots projected onto the street's new kerb"), Projected, South.Num());
	int32 Same = 0;
	FString Why;
	for (const CSCity::FLot& Was : North)
	{
		const CSCity::FLot* Now = CSCityLotsGpuTests_Find(After, Was.Id);
		FString One;
		if (Now && CSCityLotsGpuTests_SameLot(*Now, Was, One)) Same++;
		else if (Why.IsEmpty()) Why = Now ? One : FString::Printf(TEXT("plot %llx gone"), Was.Id);
	}
	TestEqual(FString::Printf(TEXT("moved: the second street's north plots as they were, the street moved beyond their own road (%s)"), *Why), Same, North.Num());
	const double Keep = CSCityLotsGpuTests_Keep(Network);
	int32 OnRoad = 0;
	for (const CSCity::FLot& Lot : After)
	{
		for (const double Y : { Moved, 2600.0 }) OnRoad += CSCityLotsGpuTests_Gap(Lot.Corners, FVector2D(0.0, Y), FVector2D(CSCityLotsGpuTests_Length, Y)) < Keep - 2.0 ? 1 : 0;
	}
	TestEqual(TEXT("moved: plots on a road"), OnRoad, 0);
	return true;
}

// A building style painted over the street's north plots: the tiles under it are written again (their facades read the style), every plot
// comes out the same, bit for bit, and nothing is laid out on the CPU.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsGpuStyleStrokeTest, "PCGPlugins.CSRoadNet.City.LotsGpuStyleStroke",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsGpuStyleStrokeTest::RunTest(const FString& Parameters)
{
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
	ACSRoadNetworkActor* Network = CSCityLotsGpuTests_Network(World, CSCityLotsGpuTests_Cube(TEXT("SM_CSCityLotsGpuStyle")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	CSCityLotsGpuTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsGpuTests_Length, 0.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TestTrue(TEXT("built: plots"), Before.Num() >= 16);

	Field->SetBuildingStyleInBox(FVector2D(3000.0, 500.0), FVector2D(9000.0, 3000.0), 1);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("styled: error"), Network->LastError, FString());
	FString Why;
	bool bSame = CSCityLotsGpuTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("styled: every plot as it was (%s)"), *Why), bSame);
	TestEqual(TEXT("styled: nothing laid out on the CPU"), Network->LotBasesForTest(), 1);
	TestTrue(TEXT("styled: the plots under it derived again on the GPU"), Network->LotsDerivedForTest() > 0);
	TestTrue(TEXT("styled: the tiles under it written again"), Network->BuildingTilesRebuilt > 0);

	// Overhangs too.
	Field->SetOverhangInBox(FVector2D(3000.0, -3000.0), FVector2D(9000.0, -500.0), ECSCityOverhangField::Always);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	bSame = CSCityLotsGpuTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("overhang: every plot as it was (%s)"), *Why), bSame);
	TestEqual(TEXT("overhang: nothing laid out on the CPU"), Network->LotBasesForTest(), 1);
	return true;
}

// The base as the GPU holds it read back after each of a road moved across the plots, the street's point moved, a terrace painted and taken
// away and the road taken away: the same every time, bit for bit, and laid out once.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsGpuBaseFixedTest, "PCGPlugins.CSRoadNet.City.LotsGpuBaseFixed",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsGpuBaseFixedTest::RunTest(const FString& Parameters)
{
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
	Field->TerraceStep = 75.0f;
	ACSRoadNetworkActor* Network = CSCityLotsGpuTests_Network(World, CSCityLotsGpuTests_Cube(TEXT("SM_CSCityLotsGpuBaseFixed")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	ACSRoadSplineActor* Street = CSCityLotsGpuTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsGpuTests_Length, 0.0, 0.0));
	ACSRoadSplineActor* Side = CSCityLotsGpuTests_Road(World, Network, FVector(-20000.0, 20000.0, 0.0), FVector(-20000.0, 26000.0, 0.0));
	if (!TestNotNull(TEXT("street"), Street) || !TestNotNull(TEXT("side road"), Side)) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Base = Network->BaseLotsForTest();
	const TArray<CSCity::FLot> Built = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: the base read back (%d plots)"), Base.Num()), Base.Num() >= 20);
	auto Check = [&](const FString& Case, bool bChanged)
	{
		TestEqual(Case + TEXT(": error"), Network->LastError, FString());
		FString Why;
		const bool bSameBase = CSCityLotsGpuTests_Same(Network->BaseLotsForTest(), Base, Why);
		TestTrue(FString::Printf(TEXT("%s: the base as it was (%s)"), *Case, *Why), bSameBase);
		TestEqual(Case + TEXT(": the base laid out once"), Network->LotBasesForTest(), 1);
		if (bChanged) TestFalse(Case + TEXT(": the plots changed"), CSCityLotsGpuTests_Same(Network->LotsForTest(), Built, Why));
	};
	CSCityLotsGpuTests_Move(Side, FVector(7000.0, 1400.0, 0.0), FVector(7000.0, 7000.0, 0.0));
	Network->Rebuild();
	Check(TEXT("side road moved across"), true);
	Street->Spline->SetLocationAtSplinePoint(1, FVector(CSCityLotsGpuTests_Length, 600.0, 0.0), ESplineCoordinateSpace::Local);
	Network->Rebuild();
	Check(TEXT("street's end moved"), true);
	Field->SetTerraceInBox(FVector2D(10000.0, -4000.0), FVector2D(14000.0, -1500.0), 150.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	Check(TEXT("terrace painted"), true);
	Field->ClearTerraceInBox(FVector2D(9000.0, -5000.0), FVector2D(15000.0, -1000.0));
	Field->EnsureCpuCopy();
	Network->Rebuild();
	Check(TEXT("terrace taken away"), false);
	Side->Destroy();
	Network->Rebuild();
	Check(TEXT("side road gone"), false);
	return true;
}

// The same inputs run twice: one network, its base and its plots after each of three edits of a road across its plots (moved between the
// streets, moved north across the plots, moved far off) recorded; then, the road back where it was, the batch buildings switched off and on (a
// base laid out afresh, its buffers on the GPU and the tiles' fingerprints made anew) and the same edits again: the same base and the same
// plots at every step, bit for bit. Not two networks: a plot's id, and the depth and height drawn from it, come from its road spline's path
// name, which no two splines share.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsGpuDeterminismTest, "PCGPlugins.CSRoadNet.City.LotsGpuDeterminism",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsGpuDeterminismTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsGpuTests_Network(World, CSCityLotsGpuTests_Cube(TEXT("SM_CSCityLotsGpuSame")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	CSCityLotsGpuTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsGpuTests_Length, 0.0, 0.0));
	CSCityLotsGpuTests_Road(World, Network, FVector(0.0, -4000.0, 0.0), FVector(CSCityLotsGpuTests_Length, -4400.0, 0.0), TEXT("Medium Road"));
	const FVector From(3000.0, 1200.0, 0.0);
	const FVector To(13000.0, 3200.0, 0.0);
	ACSRoadSplineActor* Across = CSCityLotsGpuTests_Road(World, Network, From, To);
	if (!TestNotNull(TEXT("road across"), Across)) return false;
	struct FEdit
	{
		const TCHAR* Case;
		FVector A;
		FVector B;
	};
	const FEdit Edits[] = {
		{ TEXT("road moved between the streets"), FVector(2000.0, -1600.0, 0.0), FVector(14000.0, -2500.0, 0.0) },
		{ TEXT("road moved north across the plots"), FVector(5000.0, 1300.0, 0.0), FVector(5000.0, 6000.0, 0.0) },
		{ TEXT("road moved far off"), FVector(-40000.0, 30000.0, 0.0), FVector(-40000.0, 36000.0, 0.0) } };

	// The first run: the base, the plots it gives, and the plots after each edit.
	Network->Rebuild();
	TestEqual(TEXT("first run: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Base = Network->BaseLotsForTest();
	const TArray<CSCity::FLot> Built = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("first run: plots (%d)"), Built.Num()), Built.Num() >= 20);
	TArray<TArray<CSCity::FLot>> After;
	for (const FEdit& Edit : Edits)
	{
		CSCityLotsGpuTests_Move(Across, Edit.A, Edit.B);
		Network->Rebuild();
		TestEqual(FString::Printf(TEXT("first run, %s: error"), Edit.Case), Network->LastError, FString());
		After.Add(Network->LotsForTest());
		FString Why;
		TestFalse(FString::Printf(TEXT("first run, %s: the plots changed"), Edit.Case), CSCityLotsGpuTests_Same(After.Last(), After.Num() > 1 ? After[After.Num() - 2] : Built, Why));
	}

	// The second: the road back, everything on the GPU and the base made anew from the same inputs, the same edits.
	CSCityLotsGpuTests_Move(Across, From, To);
	Network->Rebuild();
	Network->bBatchBuildings = false;
	Network->Rebuild();
	TestEqual(TEXT("switched off: no plots"), Network->LotsForTest().Num(), 0);
	Network->bBatchBuildings = true;
	Network->Rebuild();
	TestEqual(TEXT("second run: error"), Network->LastError, FString());
	TestEqual(TEXT("second run: the base laid out afresh, once"), Network->LotBasesForTest(), 1);
	FString Why;
	bool bSame = CSCityLotsGpuTests_Same(Network->BaseLotsForTest(), Base, Why);
	TestTrue(FString::Printf(TEXT("second run: the same base (%s)"), *Why), bSame);
	bSame = CSCityLotsGpuTests_Same(Network->LotsForTest(), Built, Why);
	TestTrue(FString::Printf(TEXT("second run: the same plots (%s)"), *Why), bSame);
	for (int32 E = 0; E < UE_ARRAY_COUNT(Edits); E++)
	{
		CSCityLotsGpuTests_Move(Across, Edits[E].A, Edits[E].B);
		Network->Rebuild();
		TestEqual(FString::Printf(TEXT("second run, %s: error"), Edits[E].Case), Network->LastError, FString());
		bSame = CSCityLotsGpuTests_Same(Network->LotsForTest(), After[E], Why);
		TestTrue(FString::Printf(TEXT("second run, %s: the same plots as the first (%s)"), Edits[E].Case, *Why), bSame);
	}
	return true;
}

#endif
