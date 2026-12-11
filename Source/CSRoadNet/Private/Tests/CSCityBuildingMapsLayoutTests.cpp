// CityEditGpu wave 8 L8: the field's building maps laying a road network's batch plots out (CSCityLotsLayoutGpu.h), and laying them out again
// where they are painted (FLotsGpu::Relayout, CSCityLotsGpu.h). Streets along +X, 160 m long, on a network at the world's origin, as the plots'
// other tests (CSCityLotsGpuTests.cpp).
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFieldActor.h"
#include "CSCityLayout.h"
#include "CSCityLotsCoupledPin.h"
#include "CSCityLotsGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
constexpr double CSCityBuildingMapsLayoutTests_Length = 16000.0;

// The engine's cube with Nanite on, so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityBuildingMapsLayoutTests_Cube(const TCHAR* Name)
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

ACSRoadNetworkActor* CSCityBuildingMapsLayoutTests_Network(UWorld* World, const TCHAR* MeshName)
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
	Network->Lots.Setback = 3.0f;
	if (UStaticMesh* House = CSCityBuildingMapsLayoutTests_Cube(MeshName)) Network->BuildingMeshes = { House };
	return Network;
}

ACSRoadSplineActor* CSCityBuildingMapsLayoutTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B)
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

// Two plots the same bit for bit.
bool CSCityBuildingMapsLayoutTests_SameLot(const CSCity::FLot& L, const CSCity::FLot& R)
{
	return L.Id == R.Id && L.Corners == R.Corners && L.Centre == R.Centre && L.Front == R.Front && L.Width == R.Width && L.Depth == R.Depth && L.Base == R.Base
		&& L.Height == R.Height && L.FrontHeightStart == R.FrontHeightStart && L.FrontHeightEnd == R.FrontHeightEnd && L.FrontRoom == R.FrontRoom && L.Drop == R.Drop
		&& L.DropX == R.DropX && L.DropY == R.DropY;
}

// What differs first between two plots, with both values (for a message): what a plot changed by tells which pass it came from.
FString CSCityBuildingMapsLayoutTests_Diff(const CSCity::FLot& L, const CSCity::FLot& R)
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

// Two sets of plots (each by id) the same bit for bit; the first difference in OutWhy.
bool CSCityBuildingMapsLayoutTests_Same(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, FString& OutWhy)
{
	OutWhy.Reset();
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++)
	{
		if (CSCityBuildingMapsLayoutTests_SameLot(A[I], B[I])) continue;
		OutWhy = FString::Printf(TEXT("plot %llx at (%.0f, %.0f) differs: %s"), A[I].Id, A[I].Centre.X, A[I].Centre.Y, *CSCityBuildingMapsLayoutTests_Diff(A[I], B[I]));
		return false;
	}
	return true;
}

// Tests that two sets of plots are the same bit for bit, naming the first difference.
bool CSCityBuildingMapsLayoutTests_Expect(FAutomationTestBase& Test, const TCHAR* What, const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B)
{
	FString Why;
	const bool bSame = CSCityBuildingMapsLayoutTests_Same(A, B, Why);
	return Test.TestTrue(bSame ? FString(What) : FString::Printf(TEXT("%s (%s)"), What, *Why), bSame);
}

// The plots (by id) a test picks.
TArray<CSCity::FLot> CSCityBuildingMapsLayoutTests_Pick(const TArray<CSCity::FLot>& Lots, TFunctionRef<bool(const CSCity::FLot&)> Pick)
{
	TArray<CSCity::FLot> Out;
	for (const CSCity::FLot& Lot : Lots) if (Pick(Lot)) Out.Add(Lot);
	return Out;
}

const CSCity::FLot* CSCityBuildingMapsLayoutTests_Find(const TArray<CSCity::FLot>& Lots, uint64 Id)
{
	for (const CSCity::FLot& Lot : Lots) if (Lot.Id == Id) return &Lot;
	return nullptr;
}

// A plot facing -y (on the north side of a street along +X) or +y, its middle between Y0 and Y1.
bool CSCityBuildingMapsLayoutTests_Faces(const CSCity::FLot& Lot, double Sign, double Y0, double Y1)
{
	return Lot.Front.GetSafeNormal().Y * Sign > 0.9 && Lot.Centre.Y > Y0 && Lot.Centre.Y < Y1;
}

double CSCityBuildingMapsLayoutTests_MeanDepth(const TArray<CSCity::FLot>& Lots)
{
	double Sum = 0.0;
	for (const CSCity::FLot& Lot : Lots) Sum += Lot.Depth;
	return Lots.Num() > 0 ? Sum / Lots.Num() : 0.0;
}

// Whether every plot's id is its own.
bool CSCityBuildingMapsLayoutTests_Unique(const TArray<CSCity::FLot>& Lots)
{
	TSet<uint64> Ids;
	for (const CSCity::FLot& Lot : Lots)
	{
		bool bThere = false;
		Ids.Add(Lot.Id, &bThere);
		if (bThere) return false;
	}
	return true;
}
}

// Sizes painted over part of a street's north side: that side laid out again on the GPU where they are (more, narrower plots there), with as
// many rows, the same plots on the GPU, nothing laid out afresh; the street's south side and a street off to the south bit for bit as they were.
// What the relayout gives is what laying all of it out again gives (the Rebuild button), bit for bit. Erased: every plot as it was before.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityBuildingMapsRelayoutTest, "PCGPlugins.CSRoadNet.City.BuildingMapsRelayout",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityBuildingMapsRelayoutTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityBuildingMapsLayoutTests_Network(World, TEXT("SM_CSCityBuildingMapsRelayout"));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const double Length = CSCityBuildingMapsLayoutTests_Length;
	CSCityBuildingMapsLayoutTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(Length, 0.0, 0.0));
	CSCityBuildingMapsLayoutTests_Road(World, Network, FVector(0.0, -8000.0, 0.0), FVector(Length, -8000.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	const TArray<CSCity::FLot> BaseBefore = Network->BaseLotsForTest();
	TestTrue(FString::Printf(TEXT("built: plots (%d)"), Before.Num()), Before.Num() >= 32);
	const CSCity::FLotsGpu* First = Network->CurrentLotsGpu();
	if (!TestNotNull(TEXT("built: the plots on the GPU"), First)) return false;
	const uint32 FirstSerial = First->BaseSerial();
	const int32 Rows = First->NumRows();
	auto North = [](const CSCity::FLot& Lot) { return CSCityBuildingMapsLayoutTests_Faces(Lot, -1.0, 0.0, 6000.0); };
	auto Elsewhere = [](const CSCity::FLot& Lot) { return Lot.Centre.Y < 0.0; };
	auto Middle = [&North](const CSCity::FLot& Lot) { return North(Lot) && Lot.Centre.X > 4000.0 && Lot.Centre.X < 8800.0; };
	const int32 MiddleBefore = CSCityBuildingMapsLayoutTests_Pick(Before, Middle).Num();

	// 8 m over the north side from 32 to 96 m: 8 m plots there (6 m wide), the side's others as wide as before.
	const FBox2D Sized(FVector2D(3200.0, 0.0), FVector2D(9600.0, 6000.0));
	Field->SetBuildingSizeInBox(Sized.Min, Sized.Max, 8.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("sized: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Sized1 = Network->LotsForTest();
	const FIntVector Relaid = Network->LotRelayoutsForTest();
	TestTrue(FString::Printf(TEXT("sized: laid out again there (%d times, %d rows)"), Relaid.X, Relaid.Y), Relaid.X >= 1 && Relaid.Y >= 1);
	TestEqual(TEXT("sized: no candidate left out at a limit"), Relaid.Z, 0);
	TestEqual(TEXT("sized: nothing laid out afresh"), Network->LotBasesForTest(), 1);
	TestTrue(TEXT("sized: the same plots on the GPU, as many rows"), Network->CurrentLotsGpu() && Network->CurrentLotsGpu()->BaseSerial() == FirstSerial && Network->CurrentLotsGpu()->NumRows() == Rows);
	const TArray<CSCity::FLot> MiddleNow = CSCityBuildingMapsLayoutTests_Pick(Sized1, Middle);
	TestTrue(FString::Printf(TEXT("sized: more plots where painted (%d, were %d)"), MiddleNow.Num(), MiddleBefore), MiddleNow.Num() >= 5 && MiddleNow.Num() > MiddleBefore);
	int32 Wide = 0;
	for (const CSCity::FLot& Lot : MiddleNow) if (Lot.Width > 700.0 && Wide++ < 4) AddError(FString::Printf(TEXT("sized: plot %llx at (%.0f, %.0f) is %.0f cm wide"), Lot.Id, Lot.Centre.X, Lot.Centre.Y, Lot.Width));
	TestTrue(TEXT("sized: the plots' ids their own"), CSCityBuildingMapsLayoutTests_Unique(Sized1));
	CSCityBuildingMapsLayoutTests_Expect(*this, TEXT("sized: the south side and the other street as they were"), CSCityBuildingMapsLayoutTests_Pick(Sized1, Elsewhere), CSCityBuildingMapsLayoutTests_Pick(Before, Elsewhere));
	const TArray<CSCity::FLot> SizedBase = Network->BaseLotsForTest();

	// The Rebuild button: the whole base laid out afresh with the maps as they are gives the same plots, bit for bit.
	Network->RebuildAndRelayout();
	TestEqual(TEXT("afresh: error"), Network->LastError, FString());
	TestEqual(TEXT("afresh: laid out afresh"), Network->LotBasesForTest(), 2);
	const CSCity::FLotsGpu* Second = Network->CurrentLotsGpu();
	if (!TestNotNull(TEXT("afresh: the plots on the GPU"), Second)) return false;
	const uint32 SecondSerial = Second->BaseSerial();
	TestTrue(TEXT("afresh: a new base, as many rows"), SecondSerial != FirstSerial && Second->NumRows() == Rows);
	CSCityBuildingMapsLayoutTests_Expect(*this, TEXT("afresh: the base the relayout gave"), Network->BaseLotsForTest(), SizedBase);
	CSCityBuildingMapsLayoutTests_Expect(*this, TEXT("afresh: the plots the relayout gave"), Network->LotsForTest(), Sized1);

	// Erased: the plots and the base as they were before the paint (this base's rows laid out again).
	Field->SetBuildingSizeInBox(Sized.Min, Sized.Max, 0.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("erased: error"), Network->LastError, FString());
	CSCityBuildingMapsLayoutTests_Expect(*this, TEXT("erased: every plot as it was"), Network->LotsForTest(), Before);
	CSCityBuildingMapsLayoutTests_Expect(*this, TEXT("erased: the base as it was"), Network->BaseLotsForTest(), BaseBefore);
	TestEqual(TEXT("erased: nothing laid out afresh"), Network->LotBasesForTest(), 2);
	TestTrue(TEXT("erased: the same plots on the GPU, as many rows"), Network->CurrentLotsGpu() && Network->CurrentLotsGpu()->BaseSerial() == SecondSerial && Network->CurrentLotsGpu()->NumRows() == Rows);
	return true;
}

// Density painted over part of a street's north side: its plots there half as wide, about their slots' middles; erased, as they were. Facing
// painted over a block between two streets towards the south one: the south street's plots there face it and run back deeper, the north
// street's give way; erased, as they were.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityBuildingMapsDensityFacingTest, "PCGPlugins.CSRoadNet.City.BuildingMapsDensityFacing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityBuildingMapsDensityFacingTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityBuildingMapsLayoutTests_Network(World, TEXT("SM_CSCityBuildingMapsDensityFacing"));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const double Length = CSCityBuildingMapsLayoutTests_Length;
	CSCityBuildingMapsLayoutTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(Length, 0.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: plots (%d)"), Before.Num()), Before.Num() >= 16);

	// Half the density over the north side from 32 to 96 m.
	const FBox2D Dense(FVector2D(3200.0, 0.0), FVector2D(9600.0, 6000.0));
	Field->SetBuildingDensityInBox(Dense.Min, Dense.Max, 50.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("density: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Thinned = Network->LotsForTest();
	TestEqual(TEXT("density: as many plots"), Thinned.Num(), Before.Num());
	TestEqual(TEXT("density: nothing laid out afresh"), Network->LotBasesForTest(), 1);
	int32 Narrow = 0;
	int32 Wrong = 0;
	for (const CSCity::FLot& Was : Before)
	{
		if (!CSCityBuildingMapsLayoutTests_Faces(Was, -1.0, 0.0, 6000.0) || Was.Centre.X < 4000.0 || Was.Centre.X > 8800.0) continue;
		const CSCity::FLot* Now = CSCityBuildingMapsLayoutTests_Find(Thinned, Was.Id);
		const bool bRight = Now && Now->Width <= Was.Width * 0.6 && Now->Width >= 300.0 && FVector2D::Distance(Now->Centre, Was.Centre) < 100.0;
		if (bRight) Narrow++;
		else if (Wrong++ < 4) AddError(FString::Printf(TEXT("density: plot %llx at (%.0f, %.0f), %.0f cm wide, is %s"), Was.Id, Was.Centre.X, Was.Centre.Y, Was.Width,
			Now ? *FString::Printf(TEXT("%.0f cm wide at (%.0f, %.0f)"), Now->Width, Now->Centre.X, Now->Centre.Y) : TEXT("gone")));
	}
	TestTrue(FString::Printf(TEXT("density: plots half as wide where painted (%d)"), Narrow), Narrow >= 2);
	TestEqual(TEXT("density: plots wrong"), Wrong, 0);
	auto South = [](const CSCity::FLot& Lot) { return Lot.Centre.Y < 0.0; };
	CSCityBuildingMapsLayoutTests_Expect(*this, TEXT("density: the south side as it was"), CSCityBuildingMapsLayoutTests_Pick(Thinned, South), CSCityBuildingMapsLayoutTests_Pick(Before, South));
	Field->SetBuildingDensityInBox(Dense.Min, Dense.Max, 0.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	CSCityBuildingMapsLayoutTests_Expect(*this, TEXT("density erased: every plot as it was"), Network->LotsForTest(), Before);

	// A street 60 m north, laid out with the base (the Rebuild button); then the block between them painted to face south.
	CSCityBuildingMapsLayoutTests_Road(World, Network, FVector(0.0, 6000.0, 0.0), FVector(Length, 6000.0, 0.0));
	Network->RebuildAndRelayout();
	TestEqual(TEXT("block: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Block = Network->LotsForTest();
	auto Facing = [](const CSCity::FLot& Lot) { return CSCityBuildingMapsLayoutTests_Faces(Lot, -1.0, 0.0, 6000.0); };
	auto Giving = [](const CSCity::FLot& Lot) { return CSCityBuildingMapsLayoutTests_Faces(Lot, 1.0, 0.0, 6000.0); };
	const TArray<CSCity::FLot> FacingBefore = CSCityBuildingMapsLayoutTests_Pick(Block, Facing);
	const TArray<CSCity::FLot> GivingBefore = CSCityBuildingMapsLayoutTests_Pick(Block, Giving);
	TestTrue(FString::Printf(TEXT("block: plots on both sides of it (%d, %d)"), FacingBefore.Num(), GivingBefore.Num()), FacingBefore.Num() >= 4 && GivingBefore.Num() >= 4);
	const uint32 BlockSerial = Network->CurrentLotsGpu() ? Network->CurrentLotsGpu()->BaseSerial() : 0u;
	Field->SetBuildingFacingInBox(FVector2D(0.0, 0.0), FVector2D(Length, 6000.0), 270.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("faced: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Faced = Network->LotsForTest();
	const TArray<CSCity::FLot> FacingNow = CSCityBuildingMapsLayoutTests_Pick(Faced, Facing);
	const TArray<CSCity::FLot> GivingNow = CSCityBuildingMapsLayoutTests_Pick(Faced, Giving);
	const double DeepBefore = CSCityBuildingMapsLayoutTests_MeanDepth(FacingBefore);
	const double DeepNow = CSCityBuildingMapsLayoutTests_MeanDepth(FacingNow);
	TestTrue(FString::Printf(TEXT("faced: the plots facing the way painted run deeper (%.0f cm, were %.0f)"), DeepNow, DeepBefore), FacingNow.Num() >= 4 && DeepNow > DeepBefore + 300.0);
	const double GiveBefore = CSCityBuildingMapsLayoutTests_MeanDepth(GivingBefore) * GivingBefore.Num();
	const double GiveNow = CSCityBuildingMapsLayoutTests_MeanDepth(GivingNow) * GivingNow.Num();
	TestTrue(FString::Printf(TEXT("faced: the plots facing away give way (%d plots %.0f cm deep in all, were %d, %.0f)"), GivingNow.Num(), GiveNow, GivingBefore.Num(), GiveBefore), GiveNow < GiveBefore - 300.0);
	TestTrue(TEXT("faced: the same plots on the GPU"), Network->CurrentLotsGpu() && Network->CurrentLotsGpu()->BaseSerial() == BlockSerial);
	TestEqual(TEXT("faced: no candidate left out at a limit"), Network->LotRelayoutsForTest().Z, 0);
	Field->SetBuildingFacingInBox(FVector2D(0.0, 0.0), FVector2D(Length, 6000.0), -1.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	CSCityBuildingMapsLayoutTests_Expect(*this, TEXT("facing erased: every plot as it was"), Network->LotsForTest(), Block);
	return true;
}

// The least size painted over a whole street (both sides; plots not filled back, no least plot of the network's own): as many slots as the
// street has room for at most (its rows, fixed with the base), none past them; the rows, the plots on the GPU and nothing laid out afresh as
// before, every plot its own id and no narrower than the least. The street dragged longer and painted again: still no more rows, no plot past
// where the base had them, and the least size again gives the base it gave before the drag.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityBuildingMapsSlotCapacityTest, "PCGPlugins.CSRoadNet.City.BuildingMapsSlotCapacity",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityBuildingMapsSlotCapacityTest::RunTest(const FString& Parameters)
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
	ACSRoadNetworkActor* Network = CSCityBuildingMapsLayoutTests_Network(World, TEXT("SM_CSCityBuildingMapsSlotCapacity"));
	if (!TestNotNull(TEXT("network"), Network)) return false;
	// Plots at their drawn depths (scaled down by the least size) and none left out for being small: one a slot.
	Network->Lots.bFillBlocks = false;
	Network->Lots.MinWidth = 0.0f;
	const double Length = CSCityBuildingMapsLayoutTests_Length;
	ACSRoadSplineActor* Street = CSCityBuildingMapsLayoutTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(Length, 0.0, 0.0));
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	const CSCity::FLotsGpu* Plots = Network->CurrentLotsGpu();
	if (!TestNotNull(TEXT("built: the plots on the GPU"), Plots)) return false;
	const uint32 Serial = Plots->BaseSerial();
	const int32 Rows = Plots->NumRows();
	// A side's room: as many slots as the least plot (4 m) and a Gap (2 m) fit along it (a centimetre spare).
	const int32 Room = FMath::CeilToInt32(Length / (400.0 + 200.0 + 1.0));
	TestTrue(FString::Printf(TEXT("built: rows (%d) for both sides' room (%d each) and the plots (%d)"), Rows, Room, Before.Num()), Rows == 2 * Room && Before.Num() < Rows);
	auto Same = [&](const TCHAR* What)
	{
		const CSCity::FLotsGpu* Now = Network->CurrentLotsGpu();
		TestTrue(FString::Printf(TEXT("%s: the same plots on the GPU, as many rows"), What), Now == Plots && Now->BaseSerial() == Serial && Now->NumRows() == Rows);
		TestEqual(FString::Printf(TEXT("%s: nothing laid out afresh"), What), Network->LotBasesForTest(), 1);
		TestEqual(FString::Printf(TEXT("%s: no candidate left out at a limit"), What), Network->LotRelayoutsForTest().Z, 0);
	};

	// The least size (1 m, taken as the least plot and a Gap) over the whole street: as many slots as fit, no more than its rows.
	Field->SetBuildingSizeInBox(FVector2D(-2000.0, -6000.0), FVector2D(Length + 2000.0, 6000.0), 1.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("least: error"), Network->LastError, FString());
	Same(TEXT("least"));
	const TArray<CSCity::FLot> Least = Network->LotsForTest();
	const TArray<CSCity::FLot> LeastBase = Network->BaseLotsForTest();
	const int32 NorthLeast = CSCityBuildingMapsLayoutTests_Pick(LeastBase, [](const CSCity::FLot& Lot) { return Lot.Centre.Y > 0.0; }).Num();
	const int32 SouthLeast = LeastBase.Num() - NorthLeast;
	TestTrue(FString::Printf(TEXT("least: each side's slots up to its room (%d, %d of %d)"), NorthLeast, SouthLeast, Room), NorthLeast >= Room - 2 && NorthLeast <= Room && SouthLeast >= Room - 2 && SouthLeast <= Room);
	TestTrue(FString::Printf(TEXT("least: no more plots than rows (%d of %d)"), Least.Num(), Rows), Least.Num() <= Rows && LeastBase.Num() <= Rows);
	TestTrue(TEXT("least: the plots' ids their own"), CSCityBuildingMapsLayoutTests_Unique(LeastBase) && CSCityBuildingMapsLayoutTests_Unique(Least));
	int32 Thin = 0;
	for (const CSCity::FLot& Lot : LeastBase) if ((Lot.Width < 400.0 || Lot.Width > 700.0) && Thin++ < 4) AddError(FString::Printf(TEXT("least: plot %llx at (%.0f, %.0f) is %.1f cm wide"), Lot.Id, Lot.Centre.X, Lot.Centre.Y, Lot.Width));

	// The street dragged 40 m longer: its base stays (no plots past where it had them), as many rows.
	Street->Spline->SetLocationAtSplinePoint(1, FVector(Length + 4000.0, 0.0, 0.0), ESplineCoordinateSpace::Local);
	Network->Rebuild();
	TestEqual(TEXT("dragged: error"), Network->LastError, FString());
	Same(TEXT("dragged"));
	const TArray<CSCity::FLot> Dragged = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("dragged: no more plots than rows (%d of %d)"), Dragged.Num(), Rows), Dragged.Num() <= Rows);
	int32 Past = 0;
	for (const CSCity::FLot& Lot : Dragged) Past += Lot.Centre.X > Length + 300.0 ? 1 : 0;
	TestEqual(TEXT("dragged: no plot past where the base had them"), Past, 0);

	// Painted again over the new length (8 m): the base's street in 8 m slots (its own length, not the new one), still no more than its rows.
	Field->SetBuildingSizeInBox(FVector2D(-2000.0, -6000.0), FVector2D(Length + 6000.0, 6000.0), 8.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("repainted: error"), Network->LastError, FString());
	Same(TEXT("repainted"));
	const TArray<CSCity::FLot> Repainted = Network->BaseLotsForTest();
	const int32 Eights = FMath::FloorToInt32(Length / 800.0);
	TestTrue(FString::Printf(TEXT("repainted: 8 m slots along the base's street (%d, %d a side)"), Repainted.Num(), Eights), Repainted.Num() >= 2 * Eights - 2 && Repainted.Num() <= 2 * Eights);
	TestTrue(FString::Printf(TEXT("repainted: no more plots than rows (%d of %d)"), Repainted.Num(), Rows), Repainted.Num() <= Rows && Network->LotsForTest().Num() <= Rows);
	TestTrue(TEXT("repainted: the plots' ids their own"), CSCityBuildingMapsLayoutTests_Unique(Repainted));

	// The least size again: the base it gave before the drag, bit for bit.
	Field->SetBuildingSizeInBox(FVector2D(-2000.0, -6000.0), FVector2D(Length + 6000.0, 6000.0), 1.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("least again: error"), Network->LastError, FString());
	Same(TEXT("least again"));
	CSCityBuildingMapsLayoutTests_Expect(*this, TEXT("least again: the base the least size gave"), Network->BaseLotsForTest(), LeastBase);
	return true;
}

#endif
