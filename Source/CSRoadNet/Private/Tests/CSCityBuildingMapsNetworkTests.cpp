// CityEditGpu wave 8 L8: the field's building maps as a road network's batch plots take them (CSCityLotsGpu.h, CSCityLotsLayoutGpu.h). A street of
// plots on both sides along +X at y = 0, 160 m long, on a network at the world's origin, as the plots' other tests (CSCityLotsGpuTests.cpp).
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFieldActor.h"
#include "CSCityLayout.h"
#include "CSCityLotsCoupledPin.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
constexpr double CSCityBuildingMapsNetworkTests_Length = 16000.0;

// The engine's cube with Nanite on, so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityBuildingMapsNetworkTests_Cube(const TCHAR* Name)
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

ACSRoadNetworkActor* CSCityBuildingMapsNetworkTests_Network(UWorld* World, UStaticMesh* House)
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
	Network->Lots.Setback = 3.0f;
	if (House) Network->BuildingMeshes = { House };
	return Network;
}

ACSRoadSplineActor* CSCityBuildingMapsNetworkTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B)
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

// Two plots' shapes the same bit for bit (all but their heights).
bool CSCityBuildingMapsNetworkTests_SameShape(const CSCity::FLot& A, const CSCity::FLot& B)
{
	return A.Id == B.Id && A.Corners == B.Corners && A.Centre == B.Centre && A.Front == B.Front && A.Width == B.Width && A.Depth == B.Depth && A.Base == B.Base
		&& A.FrontHeightStart == B.FrontHeightStart && A.FrontHeightEnd == B.FrontHeightEnd && A.FrontRoom == B.FrontRoom && A.Drop == B.Drop && A.DropX == B.DropX && A.DropY == B.DropY;
}

// What differs first between two plots, with both values (for a message): what a plot changed by tells which pass it came from.
FString CSCityBuildingMapsNetworkTests_Diff(const CSCity::FLot& L, const CSCity::FLot& R)
{
	if (L.Id != R.Id) return FString::Printf(TEXT("id %llx against %llx"), L.Id, R.Id);
	if (L.Corners != R.Corners)
	{
		for (int32 I = 0; I < FMath::Min(L.Corners.Num(), R.Corners.Num()); I++) if (L.Corners[I] != R.Corners[I]) return FString::Printf(TEXT("corner %d (%.6f, %.6f) against (%.6f, %.6f)"), I, L.Corners[I].X, L.Corners[I].Y, R.Corners[I].X, R.Corners[I].Y);
		return FString::Printf(TEXT("%d corners against %d"), L.Corners.Num(), R.Corners.Num());
	}
	auto Field = [](const TCHAR* Name, double A, double B) { return A != B ? FString::Printf(TEXT("%s %.6f against %.6f"), Name, A, B) : FString(); };
	const FString Fields[] = { Field(TEXT("centre x"), L.Centre.X, R.Centre.X), Field(TEXT("centre y"), L.Centre.Y, R.Centre.Y), Field(TEXT("front x"), L.Front.X, R.Front.X),
		Field(TEXT("front y"), L.Front.Y, R.Front.Y), Field(TEXT("width"), L.Width, R.Width), Field(TEXT("depth"), L.Depth, R.Depth), Field(TEXT("base"), L.Base, R.Base),
		Field(TEXT("height"), L.Height, R.Height), Field(TEXT("front height start"), L.FrontHeightStart, R.FrontHeightStart), Field(TEXT("front height end"), L.FrontHeightEnd, R.FrontHeightEnd),
		Field(TEXT("front room"), L.FrontRoom, R.FrontRoom), Field(TEXT("drop"), L.Drop, R.Drop), Field(TEXT("drop x"), L.DropX, R.DropX), Field(TEXT("drop y"), L.DropY, R.DropY) };
	for (const FString& Why : Fields) if (!Why.IsEmpty()) return Why;
	return FString(TEXT("nothing"));
}

const CSCity::FLot* CSCityBuildingMapsNetworkTests_Find(const TArray<CSCity::FLot>& Lots, uint64 Id)
{
	for (const CSCity::FLot& Lot : Lots) if (Lot.Id == Id) return &Lot;
	return nullptr;
}

// Whether the plot's Width by Depth rectangle lies wholly within a box (cm), a cell's width and more inside its sides.
bool CSCityBuildingMapsNetworkTests_Within(const CSCity::FLot& Lot, const FBox2D& Box)
{
	const FBox2D Inner(Box.Min + FVector2D(ACSCityFieldActor::CellCm), Box.Max - FVector2D(ACSCityFieldActor::CellCm));
	for (const FVector2D& Corner : Lot.Corners) if (!Inner.IsInside(Corner)) return false;
	return true;
}

// Whether it lies a cell's width and more off the box.
bool CSCityBuildingMapsNetworkTests_Off(const CSCity::FLot& Lot, const FBox2D& Box)
{
	return !FBox2D(Lot.Corners).Intersect(Box.ExpandBy(ACSCityFieldActor::CellCm));
}
}

// Storeys painted over some of the street's north plots: those plots' heights are the storeys times one storey (the same one for all), their
// shapes bit for bit as they were; the plots off the strokes keep their heights; nothing is laid out again; erased, every plot is as it was.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityBuildingMapsHeightTest, "PCGPlugins.CSRoadNet.City.BuildingMapsHeight",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityBuildingMapsHeightTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsCoupledPin Coupled;
	if (!Coupled.Holds(*this)) return true;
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
	ACSRoadNetworkActor* Network = CSCityBuildingMapsNetworkTests_Network(World, CSCityBuildingMapsNetworkTests_Cube(TEXT("SM_CSCityBuildingMapsHeight")));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	CSCityBuildingMapsNetworkTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityBuildingMapsNetworkTests_Length, 0.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: plots (%d)"), Before.Num()), Before.Num() >= 16);

	// Six storeys over the north plots from 16 to 64 m, twelve from 96 to 144 m; the boxes run 60 m north of the street.
	const FBox2D Six(FVector2D(1600.0, 0.0), FVector2D(6400.0, 6000.0));
	const FBox2D Twelve(FVector2D(9600.0, 0.0), FVector2D(14400.0, 6000.0));
	Field->SetBuildingStoreysInBox(Six.Min, Six.Max, 6);
	Field->SetBuildingStoreysInBox(Twelve.Min, Twelve.Max, 12);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("painted: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Painted = Network->LotsForTest();
	TestEqual(TEXT("painted: as many plots"), Painted.Num(), Before.Num());
	TestEqual(TEXT("painted: nothing laid out again"), Network->LotBasesForTest(), 1);
	TestTrue(TEXT("painted: tiles written again"), Network->BuildingTilesRebuilt > 0);
	double Storey = 0.0;
	int32 InSix = 0;
	int32 InTwelve = 0;
	int32 Off = 0;
	int32 Wrong = 0;
	for (const CSCity::FLot& Was : Before)
	{
		const CSCity::FLot* Now = CSCityBuildingMapsNetworkTests_Find(Painted, Was.Id);
		if (!Now)
		{
			if (Wrong++ < 4) AddError(FString::Printf(TEXT("painted: plot %llx gone"), Was.Id));
			continue;
		}
		if (!CSCityBuildingMapsNetworkTests_SameShape(*Now, Was) && Wrong++ < 4) AddError(FString::Printf(TEXT("painted: plot %llx at (%.0f, %.0f) changed shape (%s)"), Was.Id, Was.Centre.X, Was.Centre.Y, *CSCityBuildingMapsNetworkTests_Diff(*Now, Was)));
		const bool bSix = CSCityBuildingMapsNetworkTests_Within(Was, Six);
		const bool bTwelve = CSCityBuildingMapsNetworkTests_Within(Was, Twelve);
		if (bSix || bTwelve)
		{
			const double Storeys = bSix ? 6.0 : 12.0;
			if (Storey <= 0.0) Storey = Now->Height / Storeys;
			const bool bRight = FMath::Abs(Now->Height - Storeys * Storey) < 0.01;
			if (!bRight && Wrong++ < 4) AddError(FString::Printf(TEXT("painted: plot %llx at (%.0f, %.0f) is %.1f cm high, %.0f storeys of %.1f cm"), Was.Id, Was.Centre.X, Was.Centre.Y, Now->Height, Storeys, Storey));
			(bSix ? InSix : InTwelve)++;
			continue;
		}
		if (!CSCityBuildingMapsNetworkTests_Off(Was, Six) || !CSCityBuildingMapsNetworkTests_Off(Was, Twelve)) continue;
		Off++;
		if (Now->Height != Was.Height && Wrong++ < 4) AddError(FString::Printf(TEXT("painted: plot %llx at (%.0f, %.0f) off the strokes changed height (%.1f, was %.1f)"), Was.Id, Was.Centre.X, Was.Centre.Y, Now->Height, Was.Height));
	}
	TestTrue(FString::Printf(TEXT("painted: plots under six storeys (%d)"), InSix), InSix >= 1);
	TestTrue(FString::Printf(TEXT("painted: plots under twelve storeys (%d)"), InTwelve), InTwelve >= 1);
	TestTrue(FString::Printf(TEXT("painted: plots off the strokes (%d)"), Off), Off >= 8);
	TestTrue(FString::Printf(TEXT("painted: a storey of the kit's size (%.1f cm)"), Storey), Storey >= 100.0 && Storey <= 2000.0);
	TestEqual(TEXT("painted: plots wrong"), Wrong, 0);

	// Erased: every plot as it was, bit for bit.
	Field->SetBuildingStoreysInBox(FVector2D(0.0, -1000.0), FVector2D(16000.0, 7000.0), 0);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("erased: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Erased = Network->LotsForTest();
	int32 Back = 0;
	for (const CSCity::FLot& Was : Before)
	{
		const CSCity::FLot* Now = CSCityBuildingMapsNetworkTests_Find(Erased, Was.Id);
		Back += Now && CSCityBuildingMapsNetworkTests_SameShape(*Now, Was) && Now->Height == Was.Height ? 1 : 0;
	}
	TestEqual(TEXT("erased: every plot as it was"), Back, Before.Num());
	TestEqual(TEXT("erased: as many plots"), Erased.Num(), Before.Num());
	TestEqual(TEXT("erased: nothing laid out again"), Network->LotBasesForTest(), 1);
	return true;
}

#endif
