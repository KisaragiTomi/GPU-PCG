// CityEditGpu wave 12 D4 (2026-12-08): the plot hints' cap (CSCityLotHints.h: CSCity.LotHintsCap). The street of CSCityLotHintsTests.cpp (plots
// on both sides along +X at y = 0, 160 m long, and a side road off it): with every box within the cap, the boxes drawn are those drawn before the
// cap, bit for bit; past it, the nearest to the camera, as many as the rows hold, the rest counted as left out; the nearest follow the camera;
// the cap set back, every box again.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityLotHints.h"
#include "CSCityLotsGpu.h"
#include "CSCityLotsUnpaintedPin.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "Materials/MaterialInterface.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
// CVars set for the test, each set back as it was when it ends (as CSCityFacadeResidencyTests.cpp's).
class FCSCityLotHintsCapTests_CVars
{
public:
	~FCSCityLotHintsCapTests_CVars()
	{
		for (int32 Index = Was.Num() - 1; Index >= 0; Index--) Was[Index].Key->Set(*Was[Index].Value, ECVF_SetByCode);
	}

	// False with no such CVar, or one that did not take the value (set from the console before: a higher priority than code's).
	bool Set(const TCHAR* Name, const FString& Value)
	{
		IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(Name);
		if (!Variable) return false;
		if (!Was.ContainsByPredicate([Variable](const TPair<IConsoleVariable*, FString>& One) { return One.Key == Variable; })) Was.Emplace(Variable, Variable->GetString());
		Variable->Set(*Value, ECVF_SetByCode);
		return Variable->GetInt() == FCString::Atoi(*Value);
	}

private:
	TArray<TPair<IConsoleVariable*, FString>> Was;
};

// The engine's cube with Nanite on (as CSCityLotHintsTests.cpp's).
UStaticMesh* CSCityLotHintsCapTests_Cube(const TCHAR* Name)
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

ACSRoadSplineActor* CSCityLotHintsCapTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = TEXT("Small Road");
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::Local);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	return Road;
}

// The street and the side road on a network building in tiles with batch buildings and nothing else that writes, built; the hints fitted at
// the layout's landing (as CSCityLotHintsTests.cpp's). Null (an error added) when it cannot be.
ACSRoadNetworkActor* CSCityLotHintsCapTests_Built(FAutomationTestBase& Test)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("editor world"), World)) return nullptr;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!Test.TestNotNull(TEXT("network"), Network)) return nullptr;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->bBuildMarkings = false;
	Network->SetShowTraffic(false);
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 550.0f; // the default base box (a square about the roads) only as wide as these roads need
	Network->bBuildGround = false;
	Network->Lots.MinWidth = 4.0f;
	Network->Lots.Vacancy = 0.0f;
	Network->Lots.bReslot = false;
	Network->Lots.Setback = 3.0f;
	if (UStaticMesh* House = CSCityLotHintsCapTests_Cube(TEXT("SM_CSCityLotHintsCap"))) Network->BuildingMeshes = { House };
	CSCityLotHintsCapTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(16000.0, 0.0, 0.0));
	if (!Test.TestNotNull(TEXT("side road"), CSCityLotHintsCapTests_Road(World, Network, FVector(-20000.0, 20000.0, 0.0), FVector(-20000.0, 26000.0, 0.0)))) return nullptr;
	Network->Rebuild();
	Network->FinishWrites();
	Test.TestEqual(TEXT("built: error"), Network->LastError, FString());
	Network->Tick(0.0f);
	FlushRenderingCommands();
	if (!LoadObject<UMaterialInterface>(nullptr, TEXT("/PCGPlugins/CSRoadNet/Editor/M_CityLotHint.M_CityLotHint"), nullptr, LOAD_NoWarn | LOAD_Quiet))
	{
		Test.AddError(TEXT("/PCGPlugins/CSRoadNet/Editor/M_CityLotHint is missing: run Scripts/CS2Road/MakeLotHintMaterial.py"));
		return nullptr;
	}
	if (!Test.TestNotNull(TEXT("built: the hints' component"), Network->LotHintsForTest())) return nullptr;
	return Network;
}

// A box drawn: its rows' bits (what it is matched by) and its middle (world xy).
struct FCSCityLotHintsCapTests_Box
{
	FString Bits;
	FVector2D Middle = FVector2D::ZeroVector;
};

// Every box the hints' component draws (waits for the GPU), sorted by its bits: what it draws, whatever slot the atomics gave each.
bool CSCityLotHintsCapTests_Drawn(const ACSRoadNetworkActor& Network, TArray<FCSCityLotHintsCapTests_Box>& Out)
{
	Out.Reset();
	const UCSGpuInstancedMeshComponent* Component = Network.LotHintsForTest();
	TArray<FVector4f> Rows;
	if (!Component || !Component->DebugReadInstanceRowsSync(Rows)) return false;
	const FVector Where = Component->GetComponentLocation();
	for (int32 I = 0; I + CS_GPU_INSTANCED_ROW_FLOAT4S <= Rows.Num(); I += CS_GPU_INSTANCED_ROW_FLOAT4S)
	{
		FCSCityLotHintsCapTests_Box& Box = Out.AddDefaulted_GetRef();
		for (int32 R = 0; R < CS_GPU_INSTANCED_ROW_FLOAT4S; R++)
		{
			uint32 Bits[4] = {};
			FMemory::Memcpy(Bits, &Rows[I + R].X, sizeof(Bits));
			Box.Bits += FString::Printf(TEXT("%08x%08x%08x%08x"), Bits[0], Bits[1], Bits[2], Bits[3]);
		}
		Box.Middle = FVector2D(Where) + FVector2D(Rows[I + 3].X, Rows[I + 3].Y);
	}
	Out.Sort([](const FCSCityLotHintsCapTests_Box& A, const FCSCityLotHintsCapTests_Box& B) { return A.Bits < B.Bits; });
	return true;
}

bool CSCityLotHintsCapTests_Same(const TArray<FCSCityLotHintsCapTests_Box>& A, const TArray<FCSCityLotHintsCapTests_Box>& B)
{
	if (A.Num() != B.Num()) return false;
	for (int32 I = 0; I < A.Num(); I++) if (A[I].Bits != B[I].Bits) return false;
	return true;
}

// Whether each box of Some is one of All's, bit for bit (both sorted by their bits; as many times as there): All's others into OutRest.
bool CSCityLotHintsCapTests_Part(const TArray<FCSCityLotHintsCapTests_Box>& Some, const TArray<FCSCityLotHintsCapTests_Box>& All, TArray<FCSCityLotHintsCapTests_Box>& OutRest)
{
	OutRest.Reset();
	int32 Taken = 0;
	for (const FCSCityLotHintsCapTests_Box& One : All)
	{
		if (Taken < Some.Num() && Some[Taken].Bits == One.Bits) Taken++;
		else OutRest.Add(One);
	}
	return Taken == Some.Num();
}

// The nearest to Where drawn: none of those drawn farther from it than one left out (a centimetre for the floats the GPU measured in).
void CSCityLotHintsCapTests_Nearest(FAutomationTestBase& Test, const FString& Case, const TArray<FCSCityLotHintsCapTests_Box>& Drawn,
	const TArray<FCSCityLotHintsCapTests_Box>& Rest, const FVector2D& Where)
{
	double Farthest = 0.0;
	for (const FCSCityLotHintsCapTests_Box& One : Drawn) Farthest = FMath::Max(Farthest, FVector2D::Distance(One.Middle, Where));
	double Nearest = TNumericLimits<double>::Max();
	for (const FCSCityLotHintsCapTests_Box& One : Rest) Nearest = FMath::Min(Nearest, FVector2D::Distance(One.Middle, Where));
	Test.TestTrue(FString::Printf(TEXT("%s: the farthest drawn (%.1f cm) no farther than the nearest left out (%.1f cm)"), *Case, Farthest, Nearest), Farthest <= Nearest + 1.0);
}

// Ticks as the editor runs them, the GPU idle after each, until the hints' last write has its report (two ticks at least: one to send, one to
// take it). False: it never came.
bool CSCityLotHintsCapTests_Settle(ACSRoadNetworkActor& Network)
{
	for (int32 Frame = 0; Frame < 100; Frame++)
	{
		Network.Tick(0.0f);
		ENQUEUE_RENDER_COMMAND(CSCityLotHintsCapTestsIdle)([](FRHICommandListImmediate& RHICmdList) { RHICmdList.SubmitAndBlockUntilGPUIdle(); });
		FlushRenderingCommands();
		const CSCity::FLotHints* State = Network.LotHintStateForTest();
		if (Frame > 0 && State && State->Reported == State->Writes) return true;
	}
	return false;
}
}

// Within the cap every box as before, bit for bit; past it the nearest to the camera, the rest counted; the nearest follow the camera; the cap
// set back, every box again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotHintsCapTest, "PCGPlugins.CSRoadNet.City.LotHintsCap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotHintsCapTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	FCSCityLotHintsCapTests_CVars CVars;
	const FString Default = TEXT("262144");
	if (!TestTrue(TEXT("CSCity.LotHintsCap at its default"), CVars.Set(TEXT("CSCity.LotHintsCap"), Default))) return false;
	ACSRoadNetworkActor* Network = CSCityLotHintsCapTests_Built(*this);
	if (!Network) return false;
	const CSCity::FLotsGpu* Plots = Network->CurrentLotsGpu();
	if (!TestNotNull(TEXT("the plots on the GPU"), Plots)) return false;
	const int32 Pieces = Plots->NumRows() * CSCity::LotPieces;

	// The default cap: rows for every piece (no pick), a box a plot standing.
	TArray<FCSCityLotHintsCapTests_Box> Every;
	if (!TestTrue(TEXT("default: the boxes read back"), CSCityLotHintsCapTests_Drawn(*Network, Every))) return false;
	TestEqual(TEXT("default: a box a plot standing"), Every.Num(), Network->LotsForTest().Num());
	TestTrue(TEXT("default: rows for every piece"), Network->LotHintCapacityForTest() >= Pieces);
	if (!TestTrue(FString::Printf(TEXT("default: boxes enough to halve (%d)"), Every.Num()), Every.Num() >= 8)) return false;

	// The camera over the street's west end (the pick measures from its xy).
	const FVector Ray = FVector(0.0, 0.6, -0.8).GetSafeNormal();
	const FVector West(2000.0, -3000.0, 5000.0);
	Network->SetLotHintCursorForTest(true, West, Ray);

	// The cap at the boxes there are: rows for no more (the pick keys every box when the pieces are more), every box kept, the same, bit for bit.
	TestTrue(TEXT("cap at the boxes: set"), CVars.Set(TEXT("CSCity.LotHintsCap"), FString::FromInt(Every.Num())));
	if (!TestTrue(TEXT("cap at the boxes: the write's report in"), CSCityLotHintsCapTests_Settle(*Network))) return false;
	const CSCity::FLotHints* State = Network->LotHintStateForTest();
	if (!TestNotNull(TEXT("cap at the boxes: the hints' state"), State)) return false;
	TestEqual(TEXT("cap at the boxes: the rows' capacity"), Network->LotHintCapacityForTest(), Every.Num());
	TArray<FCSCityLotHintsCapTests_Box> AtCap;
	if (!TestTrue(TEXT("cap at the boxes: the boxes read back"), CSCityLotHintsCapTests_Drawn(*Network, AtCap))) return false;
	TestTrue(FString::Printf(TEXT("cap at the boxes: the same boxes, bit for bit (%d against %d)"), AtCap.Num(), Every.Num()), CSCityLotHintsCapTests_Same(AtCap, Every));
	TestEqual(TEXT("cap at the boxes: none left out"), int32(State->LeftOut), 0);
	if (Pieces > Every.Num()) TestEqual(TEXT("cap at the boxes: every box keyed (the pick ran)"), int32(State->Keyed), Every.Num());
	else AddInfo(FString::Printf(TEXT("cap at the boxes: as many pieces as boxes (%d): no pick"), Pieces));

	// Half the boxes: the half nearest the camera drawn, each as before, the rest counted.
	const int32 Half = Every.Num() / 2;
	TestTrue(TEXT("half: set"), CVars.Set(TEXT("CSCity.LotHintsCap"), FString::FromInt(Half)));
	if (!TestTrue(TEXT("half: the write's report in"), CSCityLotHintsCapTests_Settle(*Network))) return false;
	State = Network->LotHintStateForTest();
	if (!TestNotNull(TEXT("half: the hints' state"), State)) return false;
	TestEqual(TEXT("half: the rows' capacity"), Network->LotHintCapacityForTest(), Half);
	TArray<FCSCityLotHintsCapTests_Box> Nearest;
	TArray<FCSCityLotHintsCapTests_Box> Rest;
	if (!TestTrue(TEXT("half: the boxes read back"), CSCityLotHintsCapTests_Drawn(*Network, Nearest))) return false;
	TestEqual(TEXT("half: as many boxes as the rows hold"), Nearest.Num(), Half);
	TestTrue(TEXT("half: each box drawn as before, bit for bit"), CSCityLotHintsCapTests_Part(Nearest, Every, Rest));
	CSCityLotHintsCapTests_Nearest(*this, TEXT("half, the west end"), Nearest, Rest, FVector2D(West));
	TestEqual(TEXT("half: the boxes keyed"), int32(State->Keyed), Every.Num());
	TestEqual(TEXT("half: the boxes left out"), int32(State->LeftOut), Every.Num() - Half);

	// The camera to the east end: the nearest written again from there.
	const int32 Refocuses = State->Refocuses;
	const FVector East(15000.0, -3000.0, 5000.0);
	Network->SetLotHintCursorForTest(true, East, Ray);
	if (!TestTrue(TEXT("moved: the write's report in"), CSCityLotHintsCapTests_Settle(*Network))) return false;
	State = Network->LotHintStateForTest();
	if (!TestNotNull(TEXT("moved: the hints' state"), State)) return false;
	TestTrue(FString::Printf(TEXT("moved: the nearest written again (%d times before, %d now)"), Refocuses, State->Refocuses), State->Refocuses > Refocuses);
	TArray<FCSCityLotHintsCapTests_Box> Followed;
	if (!TestTrue(TEXT("moved: the boxes read back"), CSCityLotHintsCapTests_Drawn(*Network, Followed))) return false;
	TestEqual(TEXT("moved: as many boxes as the rows hold"), Followed.Num(), Half);
	TestTrue(TEXT("moved: each box drawn as before, bit for bit"), CSCityLotHintsCapTests_Part(Followed, Every, Rest));
	CSCityLotHintsCapTests_Nearest(*this, TEXT("moved, the east end"), Followed, Rest, FVector2D(East));
	TestFalse(TEXT("moved: other boxes than at the west end"), CSCityLotHintsCapTests_Same(Followed, Nearest));
	TestEqual(TEXT("moved: the boxes left out"), int32(State->LeftOut), Every.Num() - Half);

	// The cap set back: rows for every piece again, every box as before.
	TestTrue(TEXT("default again: set"), CVars.Set(TEXT("CSCity.LotHintsCap"), Default));
	if (!TestTrue(TEXT("default again: the write's report in"), CSCityLotHintsCapTests_Settle(*Network))) return false;
	State = Network->LotHintStateForTest();
	if (!TestNotNull(TEXT("default again: the hints' state"), State)) return false;
	TestTrue(TEXT("default again: rows for every piece"), Network->LotHintCapacityForTest() >= Pieces);
	TArray<FCSCityLotHintsCapTests_Box> Back;
	if (!TestTrue(TEXT("default again: the boxes read back"), CSCityLotHintsCapTests_Drawn(*Network, Back))) return false;
	TestTrue(FString::Printf(TEXT("default again: the same boxes, bit for bit (%d against %d)"), Back.Num(), Every.Num()), CSCityLotHintsCapTests_Same(Back, Every));
	TestEqual(TEXT("default again: none left out"), int32(State->LeftOut), 0);
	Network->SetLotHintCursorForTest(false);
	return true;
}

#endif
