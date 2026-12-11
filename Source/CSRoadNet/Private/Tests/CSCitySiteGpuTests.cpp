#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityBuildingPrint.h"
#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityPathActor.h"
#include "CSCitySiteGpu.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"

namespace
{
// A rectangle's corners, counter-clockwise (world cm).
TArray<FVector2D> CSCitySiteGpuTests_Box(double MinX, double MinY, double MaxX, double MaxY)
{
	return { FVector2D(MinX, MinY), FVector2D(MaxX, MinY), FVector2D(MaxX, MaxY), FVector2D(MinX, MaxY) };
}

// A regular heptagon about Centre, counter-clockwise.
TArray<FVector2D> CSCitySiteGpuTests_Heptagon(const FVector2D& Centre, double Radius)
{
	TArray<FVector2D> Out;
	for (int32 I = 0; I < 7; I++) Out.Add(Centre + FVector2D(FMath::Cos(2.0 * UE_DOUBLE_PI * I / 7.0), FMath::Sin(2.0 * UE_DOUBLE_PI * I / 7.0)) * Radius);
	return Out;
}

const TCHAR* CSCitySiteGpuTests_Name(CSCity::ELotSite Site)
{
	return Site == CSCity::ELotSite::None ? TEXT("not built") : Site == CSCity::ELotSite::Terrace ? TEXT("terrace") : TEXT("ground");
}
}

// Where a building may stand, decided on the GPU (CityEditGpu wave 9 F8; CSCitySiteGpu.h, CSCitySite.ush): footprints sited among a path
// 3 m wide along x = 100 m and, once painted, a terrace (level 2, 150 cm) over x -20 .. 50 m, y 3 .. 60 m. Over the path or within its
// half width and clearance: not built; a centimetre further: the ground; a path's end inside: not built; wholly on the terrace: on it, at its
// top; across its side: not built; a heptagon as a rectangle. With a second outline (a building placed by hand widened to its kit's least
// size, CityEditGpu wave 12 W2), the path is kept off that and the terrace's side off the hull: a hull over the path whose second is past the
// clearance stands, one whose second is over the path does not, one across the terrace's side whose second is wholly on it does not. With no
// field, and before the terrace is painted, the terraces read none. The paths a scan takes are those within reach of where it looks.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCitySiteGpuTest, "PCGPlugins.CSRoadNet.City.SiteGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCitySiteGpuTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("path"), Path)) return false;
	Path->Width = 3.0f;
	Path->Path->SetSplinePoints({ FVector(10000.0, 400.0, 0.0), FVector(10000.0, 6000.0, 0.0) }, ESplineCoordinateSpace::World);
	const double Reach = 150.0 + LotPathClearance;

	struct FCase
	{
		const TCHAR* Name;
		TArray<FVector2D> Hull;
		ELotSite NoTerrace;
		ELotSite Terraced;
		// What the paths are kept off in the hull's stead (none: the hull).
		TArray<FVector2D> Second;
	};
	const TArray<FCase> Cases = {
		{ TEXT("clear ground"), CSCitySiteGpuTests_Box(19500.0, 2500.0, 20500.0, 3500.0), ELotSite::Ground, ELotSite::Ground },
		{ TEXT("over the path"), CSCitySiteGpuTests_Box(9500.0, 2500.0, 10500.0, 3500.0), ELotSite::None, ELotSite::None },
		{ TEXT("a centimetre within its clearance"), CSCitySiteGpuTests_Box(10000.0 + Reach - 1.0, 2500.0, 11000.0 + Reach, 3500.0), ELotSite::None, ELotSite::None },
		{ TEXT("a centimetre past its clearance"), CSCitySiteGpuTests_Box(10000.0 + Reach + 1.0, 2500.0, 11000.0 + Reach, 3500.0), ELotSite::Ground, ELotSite::Ground },
		{ TEXT("the path's end inside"), CSCitySiteGpuTests_Box(9000.0, 5500.0, 11000.0, 7000.0), ELotSite::None, ELotSite::None },
		{ TEXT("wholly on the terrace"), CSCitySiteGpuTests_Box(0.0, 1000.0, 1000.0, 2000.0), ELotSite::Ground, ELotSite::Terrace },
		{ TEXT("across the terrace's side"), CSCitySiteGpuTests_Box(4500.0, 1000.0, 5500.0, 2000.0), ELotSite::Ground, ELotSite::None },
		{ TEXT("a heptagon on the terrace"), CSCitySiteGpuTests_Heptagon(FVector2D(1000.0, 4000.0), 800.0), ELotSite::Ground, ELotSite::Terrace },
		{ TEXT("a heptagon across its side"), CSCitySiteGpuTests_Heptagon(FVector2D(5000.0, 4000.0), 800.0), ELotSite::Ground, ELotSite::None },
		{ TEXT("over the path, its second past the clearance"), CSCitySiteGpuTests_Box(9000.0, 2500.0, 11500.0, 3500.0), ELotSite::Ground, ELotSite::Ground,
			CSCitySiteGpuTests_Box(10000.0 + Reach + 1.0, 2600.0, 11400.0, 3400.0) },
		{ TEXT("over the path, its second over it too"), CSCitySiteGpuTests_Box(9000.0, 2500.0, 11500.0, 3500.0), ELotSite::None, ELotSite::None,
			CSCitySiteGpuTests_Box(9800.0, 2600.0, 10400.0, 3400.0) },
		{ TEXT("across the terrace's side, its second wholly on it"), CSCitySiteGpuTests_Box(4000.0, 1000.0, 6000.0, 2000.0), ELotSite::Ground, ELotSite::None,
			CSCitySiteGpuTests_Box(4100.0, 1100.0, 4800.0, 1900.0) },
		{ TEXT("wholly on the terrace, its second too"), CSCitySiteGpuTests_Box(-1500.0, 2500.0, -500.0, 3500.0), ELotSite::Ground, ELotSite::Terrace,
			CSCitySiteGpuTests_Box(-1300.0, 2700.0, -700.0, 3300.0) },
	};
	TArray<TArray<FVector2D>> Hulls;
	TArray<TArray<FVector2D>> Seconds;
	for (const FCase& Case : Cases)
	{
		Hulls.Add(Case.Hull);
		Seconds.Add(Case.Second);
	}
	auto Check = [&](const TCHAR* When, bool bTerraced)
	{
		const TArray<FBuildingPrintResult> Results = BuildingPrintsForTest(World, Hulls, Seconds);
		if (!TestEqual(FString::Printf(TEXT("%s: a result a hull"), When), Results.Num(), Cases.Num())) return;
		for (int32 I = 0; I < Cases.Num(); I++)
		{
			const ELotSite Want = bTerraced ? Cases[I].Terraced : Cases[I].NoTerrace;
			const FBuildingPrintResult& Got = Results[I];
			TestTrue(FString::Printf(TEXT("%s, %s: back"), When, Cases[I].Name), Got.bRead && Got.bSite && Got.bChanged);
			TestEqual(FString::Printf(TEXT("%s, %s"), When, Cases[I].Name), FString(CSCitySiteGpuTests_Name(Got.Site)), FString(CSCitySiteGpuTests_Name(Want)));
			if (Want == ELotSite::Terrace) TestEqual(FString::Printf(TEXT("%s, %s: the terrace's top"), When, Cases[I].Name), Got.Top, 150.0, 0.01);
		}
	};
	Check(TEXT("no field"), false);

	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Check(TEXT("a field, no terrace"), false);
	Field->SetTerraceInBox(FVector2D(-2000.0, 300.0), FVector2D(5000.0, 6000.0), 150.0f);
	Check(TEXT("the terrace painted"), true);

	// The paths a scan takes: those whose clearance reaches where it looks, relative to its frame.
	const FVector2D Origin(6400.0, 0.0);
	const FSiteGpuInputs Near = GatherSiteInputs(World, Origin, FBox2D(FVector2D(10150.0, 1000.0), FVector2D(11000.0, 2000.0)));
	const FSiteGpuInputs Far = GatherSiteInputs(World, Origin, FBox2D(FVector2D(30000.0, 1000.0), FVector2D(31000.0, 2000.0)));
	TestTrue(FString::Printf(TEXT("paths: the pieces within reach (%d)"), Near.NumPaths), Near.NumPaths > 0 && Near.Paths.Num() == 2 * Near.NumPaths && Near.CutPaths == 0);
	TestEqual(TEXT("paths: none from far off"), Far.NumPaths, 0);
	TestTrue(TEXT("paths: the field's terraces"), Near.Terraces.IsValid() && FMath::IsNearlyEqual(Near.TerraceStep, 75.0f));
	if (Near.NumPaths > 0)
	{
		float AX = 0.0f;
		FMemory::Memcpy(&AX, &Near.Paths[0].X, sizeof(AX));
		float HalfWidth = 0.0f;
		FMemory::Memcpy(&HalfWidth, &Near.Paths[1].X, sizeof(HalfWidth));
		TestEqual(TEXT("paths: relative to the frame"), double(AX), 10000.0 - Origin.X, 0.01);
		TestEqual(TEXT("paths: half its width"), double(HalfWidth), 150.0, 0.01);
	}
	return true;
}

#endif
