// CityEditGpu_Plan.md 3.3, the building maps' fallback (FLotsGpu::Relist, which nothing tested): a relayout whose lists run out of room reads
// every row of the base back and derives every row again (ACSRoadNetworkActor::LandLots) instead of the rows it changed. With a list of one row
// (CSCity.LotsRelayoutListCap 1 for the test's scope) a paint and its erasing both run out of it: the base and the plots standing bit for bit
// what the same edits gave with room, nothing laid out afresh, no relayout landed in part. Coupled: the base along two streets, as
// City.BuildingMapsRelayout has it. Decoupled (the defaults): the base over an area with no road, as City.LotsBrushLocality* has it.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Async/TaskGraphInterfaces.h"
#include "Containers/Ticker.h"
#include "CSCityFieldActor.h"
#include "CSCityLayout.h"
#include "CSCityLotsGpu.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
// Console variables set by code for a test's scope and put back after (in the opposite order). One set with a higher priority (the console's)
// does not hold: the test is skipped with a warning.
class FCSCityLotsRelistTests_Pins
{
public:
	FCSCityLotsRelistTests_Pins() = default;
	~FCSCityLotsRelistTests_Pins()
	{
		for (int32 I = Pins.Num() - 1; I >= 0; I--) Pins[I].Var->Set(Pins[I].Was, ECVF_SetByCode);
	}
	FCSCityLotsRelistTests_Pins(const FCSCityLotsRelistTests_Pins&) = delete;
	FCSCityLotsRelistTests_Pins& operator=(const FCSCityLotsRelistTests_Pins&) = delete;

	// Name set to Value; false (an error on Test) where there is no such variable.
	bool Set(FAutomationTestBase& Test, const TCHAR* Name, int32 Value)
	{
		IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Name);
		if (!Var)
		{
			Test.AddError(FString::Printf(TEXT("%s is missing"), Name));
			return false;
		}
		Pins.Add({ Name, Var, Var->GetInt(), Value });
		Var->Set(Value, ECVF_SetByCode);
		return true;
	}

	// Whether every one holds what it was set to; else a warning on Test, which is to be skipped.
	bool Holds(FAutomationTestBase& Test) const
	{
		for (const FPin& Pin : Pins)
		{
			if (Pin.Var->GetInt() == Pin.Value) continue;
			Test.AddWarning(FString::Printf(TEXT("%s does not hold %d (set with a higher priority): skipped"), Pin.Name, Pin.Value));
			return false;
		}
		return true;
	}

private:
	struct FPin
	{
		const TCHAR* Name = nullptr;
		IConsoleVariable* Var = nullptr;
		int32 Was = 0;
		int32 Value = 0;
	};
	TArray<FPin> Pins;
};

// The engine's cube with Nanite on, so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityLotsRelistTests_Cube(const TCHAR* Name)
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

// A network at the world's origin building its batch buildings in 64 m tiles, every plot built (no vacancy), the base as it was laid out (no
// reslot), the cube as every building.
ACSRoadNetworkActor* CSCityLotsRelistTests_Network(UWorld* World, const TCHAR* MeshName)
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
	Network->Lots.bReslot = false;
	if (UStaticMesh* House = CSCityLotsRelistTests_Cube(MeshName)) Network->BuildingMeshes = { House };
	return Network;
}

// Frames as the editor runs them, until the network has nothing left to build, write or land (a relist starts as its relayout lands).
void CSCityLotsRelistTests_Drive(ACSRoadNetworkActor& Network)
{
	for (int32 Frame = 0; Frame < 3000; Frame++)
	{
		Network.Tick(0.0f);
		FTSTicker::GetCoreTicker().Tick(0.0f);
		if (!Network.IsBuilding() && !Network.IsUpdatePending() && !Network.IsLotsPendingForTest() && CSMeshWrite::MeshWritesInFlight() == 0) break;
		FlushRenderingCommands();
		if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		FPlatformProcess::Sleep(0.002f);
	}
}

// Two plots the same bit for bit.
bool CSCityLotsRelistTests_SameLot(const CSCity::FLot& L, const CSCity::FLot& R)
{
	return L.Id == R.Id && L.Corners == R.Corners && L.Centre == R.Centre && L.Front == R.Front && L.Width == R.Width && L.Depth == R.Depth && L.Base == R.Base
		&& L.Height == R.Height && L.FrontHeightStart == R.FrontHeightStart && L.FrontHeightEnd == R.FrontHeightEnd && L.FrontRoom == R.FrontRoom && L.Drop == R.Drop
		&& L.DropX == R.DropX && L.DropY == R.DropY;
}

// Two sets of plots (each by id) the same bit for bit; the first difference in OutWhy.
bool CSCityLotsRelistTests_Same(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, FString& OutWhy)
{
	OutWhy.Reset();
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++)
	{
		if (CSCityLotsRelistTests_SameLot(A[I], B[I])) continue;
		OutWhy = FString::Printf(TEXT("plot %llx at (%.0f, %.0f) against plot %llx at (%.0f, %.0f), %.0f x %.0f cm against %.0f x %.0f"), A[I].Id, A[I].Centre.X, A[I].Centre.Y,
			B[I].Id, B[I].Centre.X, B[I].Centre.Y, A[I].Width, A[I].Depth, B[I].Width, B[I].Depth);
		return false;
	}
	return true;
}

// Tests that two sets of plots are the same bit for bit, naming the first difference.
void CSCityLotsRelistTests_Expect(FAutomationTestBase& Test, const FString& What, const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B)
{
	FString Why;
	const bool bSame = CSCityLotsRelistTests_Same(A, B, Why);
	Test.TestTrue(bSame ? What : FString::Printf(TEXT("%s (%s)"), *What, *Why), bSame);
}

// Paint (true) and erase (false) once with room, the reference, then again with a list of one row: what the fallback gives is what the
// relayouts with room gave, and erased, every plot and the base as at first. Mode names the case in the messages.
void CSCityLotsRelistTests_Check(FAutomationTestBase& Test, const TCHAR* Mode, ACSCityFieldActor& Field, ACSRoadNetworkActor& Network, TFunctionRef<void(bool)> Edit)
{
	auto Build = [&Test, Mode, &Field, &Network, &Edit](const TCHAR* What, bool bPaint)
	{
		Edit(bPaint);
		Field.EnsureCpuCopy();
		Network.Rebuild();
		CSMeshWrite::LandMeshWrites();
		CSCityLotsRelistTests_Drive(Network);
		Test.TestEqual(FString::Printf(TEXT("%s, %s: error"), Mode, What), Network.LastError, FString());
		Test.TestEqual(FString::Printf(TEXT("%s, %s: nothing laid out afresh"), Mode, What), Network.LotBasesForTest(), 1);
		Test.TestFalse(FString::Printf(TEXT("%s, %s: nothing left to land"), Mode, What), Network.IsLotsPendingForTest());
	};
	const TArray<CSCity::FLot> Before = Network.LotsForTest();
	const TArray<CSCity::FLot> BaseBefore = Network.BaseLotsForTest();
	Test.TestTrue(FString::Printf(TEXT("%s, built: plots (%d)"), Mode, Before.Num()), Before.Num() >= 8);

	// With room: laid out again in part, more than one row changed (more than a list of one has room for).
	const FIntVector Start = Network.LotRelayoutsForTest();
	Build(TEXT("painted"), true);
	const FIntVector Painted = Network.LotRelayoutsForTest();
	Test.TestTrue(FString::Printf(TEXT("%s, painted: laid out again in part (%d times, %d rows)"), Mode, Painted.X - Start.X, Painted.Y - Start.Y), Painted.X > Start.X && Painted.Y - Start.Y >= 2);
	const TArray<CSCity::FLot> PaintedLots = Network.LotsForTest();
	const TArray<CSCity::FLot> PaintedBase = Network.BaseLotsForTest();
	FString Why;
	Test.TestFalse(FString::Printf(TEXT("%s, painted: some plot changed"), Mode), CSCityLotsRelistTests_Same(PaintedLots, Before, Why));
	Build(TEXT("erased"), false);
	CSCityLotsRelistTests_Expect(Test, FString::Printf(TEXT("%s, erased: every plot as at first"), Mode), Network.LotsForTest(), Before);
	CSCityLotsRelistTests_Expect(Test, FString::Printf(TEXT("%s, erased: the base as at first"), Mode), Network.BaseLotsForTest(), BaseBefore);

	// A list of one row: each relayout runs out of room, every row is read back and derived (the log says so each time).
	FCSCityLotsRelistTests_Pins Cap;
	if (!Cap.Set(Test, TEXT("CSCity.LotsRelayoutListCap"), 1) || !Cap.Holds(Test)) return;
	Test.AddExpectedMessage(TEXT("more than the list had room for"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 0);
	const int32 Landed = Network.LotRelayoutsForTest().X;
	Build(TEXT("relisted, painted"), true);
	CSCityLotsRelistTests_Expect(Test, FString::Printf(TEXT("%s, relisted, painted: the plots the relayout with room gave"), Mode), Network.LotsForTest(), PaintedLots);
	CSCityLotsRelistTests_Expect(Test, FString::Printf(TEXT("%s, relisted, painted: the base the relayout with room gave"), Mode), Network.BaseLotsForTest(), PaintedBase);
	Build(TEXT("relisted, erased"), false);
	CSCityLotsRelistTests_Expect(Test, FString::Printf(TEXT("%s, relisted, erased: every plot as at first"), Mode), Network.LotsForTest(), Before);
	CSCityLotsRelistTests_Expect(Test, FString::Printf(TEXT("%s, relisted, erased: the base as at first"), Mode), Network.BaseLotsForTest(), BaseBefore);
	Test.TestEqual(FString::Printf(TEXT("%s, relisted: no relayout landed in part (each ran out of room)"), Mode), Network.LotRelayoutsForTest().X, Landed);
}
}

// Coupled: two streets along +X 160 m long, 80 m apart, the street layer alone (no interior layer); 8 m sizes over the north side of the
// first from 32 to 96 m, as City.BuildingMapsRelayout paints them.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsRelistCoupledTest, "PCGPlugins.CSRoadNet.City.LotsRelistCoupled",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsRelistCoupledTest::RunTest(const FString& Parameters)
{
	FCSCityLotsRelistTests_Pins Pins;
	if (!Pins.Set(*this, TEXT("CSCity.LotsBaseDecoupled"), 0) || !Pins.Set(*this, TEXT("CSCity.LotsFacingField"), 0)) return false;
	if (!Pins.Holds(*this)) return true;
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
	ACSRoadNetworkActor* Network = CSCityLotsRelistTests_Network(World, TEXT("SM_CSCityLotsRelistCoupled"));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->Lots.bInterior = false;
	Network->Lots.Setback = 3.0f;
	for (const double Y : { 0.0, -8000.0 })
	{
		ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
		if (!TestNotNull(TEXT("road"), Road)) return false;
		Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
		Road->Spline->Prefab = TEXT("Small Road");
		Road->Spline->SetSplinePoints({ FVector(0.0, Y, 0.0), FVector(16000.0, Y, 0.0) }, ESplineCoordinateSpace::Local);
		Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
		Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	}
	Network->Rebuild();
	CSMeshWrite::LandMeshWrites();
	CSCityLotsRelistTests_Drive(*Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestEqual(TEXT("built: the base laid out once"), Network->LotBasesForTest(), 1);
	const FBox2D Sized(FVector2D(3200.0, 0.0), FVector2D(9600.0, 6000.0));
	CSCityLotsRelistTests_Check(*this, TEXT("coupled"), *Field, *Network, [Field, Sized](bool bPaint) { Field->SetBuildingSizeInBox(Sized.Min, Sized.Max, bPaint ? 8.0f : 0.0f); });
	return true;
}

// Decoupled (the defaults, every cell laid out): the base over 768 x 64 m with no road, the facing layer's lines along x every 20 m; 30 m sizes
// over x 344 to 408 m, y 40 to 52 m, the cells City.LotsBrushLocalitySize's stroke paints (line 2's window cut afresh: five rows change).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsRelistDecoupledTest, "PCGPlugins.CSRoadNet.City.LotsRelistDecoupled",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsRelistDecoupledTest::RunTest(const FString& Parameters)
{
	FCSCityLotsRelistTests_Pins Pins;
	for (const TCHAR* Name : { TEXT("CSCity.LotsSeatInDerive"), TEXT("CSCity.LotsBaseDecoupled"), TEXT("CSCity.LotsFacingField") }) if (!Pins.Set(*this, Name, 1)) return false;
	if (!Pins.Set(*this, TEXT("CSCity.LotsBasePaintedOnly"), 0)) return false;
	if (!Pins.Holds(*this)) return true;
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
	ACSRoadNetworkActor* Network = CSCityLotsRelistTests_Network(World, TEXT("SM_CSCityLotsRelistDecoupled"));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->Lots.bFillBlocks = false;
	Network->Lots.FieldAngle = 0.0f;
	Network->Lots.FieldWave = 0.0f;
	Network->Lots.BaseArea = FBox2D(FVector2D(0.0, 0.0), FVector2D(767.0, 63.0));
	Network->Rebuild();
	CSMeshWrite::LandMeshWrites();
	CSCityLotsRelistTests_Drive(*Network);
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestEqual(TEXT("built: the base laid out once"), Network->LotBasesForTest(), 1);
	const FBox2D Sized(FVector2D(34400.0, 4000.0), FVector2D(40800.0, 5200.0));
	CSCityLotsRelistTests_Check(*this, TEXT("decoupled"), *Field, *Network, [Field, Sized](bool bPaint) { Field->SetBuildingSizeInBox(Sized.Min, Sized.Max, bPaint ? 30.0f : 0.0f); });
	return true;
}

#endif
