// CityLotEdit (2026-11-27): the field's manual buildings (CSCityManualLot.h, CSCityManualLots.h, CSCityManualFacades.h) and the plots' handles
// (CSCityLotHandles.h, CSCityLotHandleActor.h, CSCityLotEditActor.h).
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFacade.h"
#include "CSCityFieldActor.h"
#include "CSCityLayout.h"
#include "CSCityLotEditActor.h"
#include "CSCityLotHandleActor.h"
#include "CSCityLotHandles.h"
#include "CSCityLotsUnpaintedPin.h"
#include "CSCityManualFacades.h"
#include "CSCityManualLot.h"
#include "CSCityManualLots.h"
#include "CSCityPathActor.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "ScopedTransaction.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
// A building of W by D cm whose footprint's middle is at Middle, facing +Y, on the ground; its plot its footprint, Setback round it.
FCSCityManualLot CSCityManualLotsTests_Lot(const FVector2D& Middle, double W, double D, double Setback = 0.0, double Height = 1500.0)
{
	FCSCityManualLot Lot;
	Lot.Origin = ECSCityManualLotOrigin::Placed;
	Lot.Seed = 7;
	const FVector2D Hx(W * 0.5, 0.0);
	const FVector2D Hy(0.0, D * 0.5);
	Lot.Corners = { Middle - Hx - Hy, Middle + Hx - Hy, Middle + Hx + Hy, Middle - Hx + Hy };
	Lot.Setback = Setback;
	Lot.Centre = Middle;
	Lot.Front = FVector2D(0.0, 1.0);
	Lot.Width = W;
	Lot.Depth = D;
	Lot.Height = Height;
	return Lot;
}

// The GPU's table row of a slot.
const FUintVector4* CSCityManualLotsTests_Slot(const TArray<FUintVector4>& Table, int32 Slot)
{
	return Table.IsValidIndex((Slot + 1) * CSCity::ManualLotStride - 1) ? &Table[Slot * CSCity::ManualLotStride] : nullptr;
}

UStaticMesh* CSCityManualLotsTests_Cube(const TCHAR* Name)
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

// A street of plots on both sides along +X at y = 0, 160 m long, as CSCityLotsHandPlacedTests.cpp's.
ACSRoadNetworkActor* CSCityManualLotsTests_Network(UWorld* World)
{
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!Network) return nullptr;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->bBatchBuildings = true;
	Network->Lots.BaseSide = 350.0f; // the default base box (a square about the roads) only as wide as these roads need
	Network->bBuildGround = false;
	Network->Lots.MinWidth = 4.0f;
	Network->Lots.Vacancy = 0.0f;
	Network->Lots.bInterior = false;
	Network->Lots.Setback = 3.0f;
	if (UStaticMesh* House = CSCityManualLotsTests_Cube(TEXT("SM_CSCityManualLots"))) Network->BuildingMeshes = { House };
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return Network;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = TEXT("Small Road");
	Road->Spline->SetSplinePoints({ FVector::ZeroVector, FVector(16000.0, 0.0, 0.0) }, ESplineCoordinateSpace::Local);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	return Network;
}
}

// The table: a building put in is the GPU's as the CPU put it; moved, only the GPU moves it until the edit's end reads it back; taken out, its
// slot empty and given to the next.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityManualLotsTableTest, "PCGPlugins.CSRoadNet.City.ManualLotsTable",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityManualLotsTableTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	const TSharedPtr<CSCity::FManualLotsGpu> Gpu = Field->ManualLotsGpu();
	if (!TestTrue(TEXT("the table made with the field"), Gpu.IsValid())) return false;
	const int64 A = Field->AddManualLot(CSCityManualLotsTests_Lot(FVector2D(5000.0, 3000.0), 2000.0, 1400.0));
	const int64 B = Field->AddManualLot(CSCityManualLotsTests_Lot(FVector2D(-8000.0, 1000.0), 1200.0, 1200.0));
	TestTrue(TEXT("ids given"), A > 0 && B > 0 && A != B);
	TestEqual(TEXT("two held"), Field->NumManualLots, 2);
	TArray<FUintVector4> Table = Gpu->ReadAllForTest();
	const FUintVector4* RowA = CSCityManualLotsTests_Slot(Table, Gpu->SlotOf(A));
	if (!TestNotNull(TEXT("A on the GPU"), RowA)) return false;
	TestEqual(TEXT("A's id on the GPU"), CSCity::ManualLotIdOf(RowA), A);
	FCSCityManualLot Read;
	CSCity::UnpackManualLot(RowA, Read);
	TestEqual(TEXT("A's corners on the GPU"), Read.Corners.Num(), 4);
	TestTrue(TEXT("A's first corner on the GPU"), Read.Corners.Num() == 4 && Read.Corners[0].Equals(FVector2D(4000.0, 2300.0), 0.01));

	// Moved twice: the CPU's copy as it was until the edit's end has come back.
	TestTrue(TEXT("moved"), Field->MoveManualLot(A, FVector(1000.0, 0.0, 0.0)));
	TestTrue(TEXT("moved again"), Field->MoveManualLot(A, FVector(1000.0, 500.0, 100.0)));
	Table = Gpu->ReadAllForTest();
	CSCity::UnpackManualLot(CSCityManualLotsTests_Slot(Table, Gpu->SlotOf(A)), Read);
	TestTrue(FString::Printf(TEXT("the GPU moved it (centre %s)"), *Read.Centre.ToString()), Read.Centre.Equals(FVector2D(7000.0, 3500.0), 0.01) && FMath::IsNearlyEqual(Read.Base, 100.0, 0.01));
	TestTrue(TEXT("the GPU moved its corners"), Read.Corners.Num() == 4 && Read.Corners[2].Equals(FVector2D(8000.0, 4200.0), 0.01));
	Field->EndManualEdit();
	const FCSCityManualLot* Copy = Field->FindManualLot(A);
	if (!TestNotNull(TEXT("A on the CPU"), Copy)) return false;
	TestTrue(FString::Printf(TEXT("the CPU's copy came back moved (centre %s)"), *Copy->Centre.ToString()), Copy->Centre.Equals(FVector2D(7000.0, 3500.0), 0.01));
	TestTrue(TEXT("its corners too"), Copy->Corners.Num() == 4 && Copy->Corners[0].Equals(FVector2D(6000.0, 2800.0), 0.01));
	TestEqual(TEXT("its seed stays the CPU's"), Copy->Seed, 7u);
	TestTrue(TEXT("B never moved"), Field->FindManualLot(B) && Field->FindManualLot(B)->Centre.Equals(FVector2D(-8000.0, 1000.0), 0.01));

	// Taken out: its slot empty; the next building takes it.
	const int32 SlotA = Gpu->SlotOf(A);
	TestTrue(TEXT("taken out"), Field->RemoveManualLot(A));
	TestEqual(TEXT("one held"), Field->NumManualLots, 1);
	Table = Gpu->ReadAllForTest();
	const FUintVector4* Gone = CSCityManualLotsTests_Slot(Table, SlotA);
	TestTrue(TEXT("its slot empty on the GPU"), Gone && Gone->Z == 0u);
	const int64 C = Field->AddManualLot(CSCityManualLotsTests_Lot(FVector2D(0.0, 9000.0), 1000.0, 1000.0));
	TestEqual(TEXT("the next takes the slot let go"), Gpu->SlotOf(C), SlotA);
	TestTrue(TEXT("ids never given twice"), C != A && C != B);
	return true;
}

// Undo and redo: the CPU's copy puts the table and the facades back, a move that was still on its way included.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityManualLotsUndoTest, "PCGPlugins.CSRoadNet.City.ManualLotsUndo",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityManualLotsUndoTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	int64 A = 0;
	{
		const FScopedTransaction Transaction(FText::FromString(TEXT("Add a manual building")));
		A = Field->AddManualLot(CSCityManualLotsTests_Lot(FVector2D(5000.0, 3000.0), 2000.0, 1400.0));
	}
	{
		const FScopedTransaction Transaction(FText::FromString(TEXT("Move a manual building")));
		Field->MoveManualLot(A, FVector(3000.0, 0.0, 0.0));
		Field->EndManualEdit();
	}
	// The move's readback is still on its way: the undo lands it first, so that the redo has it.
	GEditor->UndoTransaction();
	const FCSCityManualLot* Lot = Field->FindManualLot(A);
	TestTrue(TEXT("undone: back where it was"), Lot && Lot->Centre.Equals(FVector2D(5000.0, 3000.0), 0.01));
	const TSharedPtr<CSCity::FManualLotsGpu> Gpu = Field->ManualLotsGpu();
	FCSCityManualLot Read;
	TArray<FUintVector4> Table = Gpu->ReadAllForTest();
	if (const FUintVector4* Row = CSCityManualLotsTests_Slot(Table, Gpu->SlotOf(A))) CSCity::UnpackManualLot(Row, Read);
	TestTrue(FString::Printf(TEXT("undone: the GPU's too (%s)"), *Read.Centre.ToString()), Read.Centre.Equals(FVector2D(5000.0, 3000.0), 0.01));
	GEditor->RedoTransaction();
	Lot = Field->FindManualLot(A);
	TestTrue(TEXT("redone: moved again"), Lot && Lot->Centre.Equals(FVector2D(8000.0, 3000.0), 0.01));
	GEditor->UndoTransaction();
	GEditor->UndoTransaction();
	TestEqual(TEXT("both undone: none held"), Field->NumManualLots, 0);
	TestNull(TEXT("both undone: gone"), Field->FindManualLot(A));
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("both undone: no facade component left"), Field->ManualFacadesForTest() ? Field->ManualFacadesForTest()->PagesForTest() : 0, 0);
	return true;
}

// Facades: a building is written into the page of the 512 m square its middle is in; moved to another square it leaves the first; hot, drawn by a
// page of its own that follows its parent (its cold key gone once that has landed); cool again, back in its square's page.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityManualFacadesTest, "PCGPlugins.CSRoadNet.City.ManualFacades",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityManualFacadesTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	const int64 A = Field->AddManualLot(CSCityManualLotsTests_Lot(FVector2D(5000.0, 3000.0), 2000.0, 1400.0));
	CSMeshWrite::LandMeshWrites();
	const CSCity::FManualFacades* Facades = Field->ManualFacadesForTest();
	if (!TestNotNull(TEXT("facades"), Facades)) return false;
	FIntPoint Page;
	TestTrue(TEXT("written into a page"), Facades->ColdPageOfForTest(A, Page) && Page == FIntPoint(0, 0));
	TSharedPtr<CSCity::FFacadePage> Cold = Facades->PageForTest(FIntPoint(0, 0));
	TestTrue(TEXT("its key written"), Cold && CSCity::FacadeKeyState(*Cold, CSCity::ManualFacadeKey(A)) == CSCity::EFacadeKeyState::Written);
	TestTrue(TEXT("components made"), Cold && CSCity::FacadePageComponents(*Cold).Num() > 0);

	// Hot: a page of its own on a parent; its cold key gone once that has landed (the field's ticker; here by hand).
	USceneComponent* Parent = NewObject<USceneComponent>(Field, TEXT("ManualFacadesTestParent"));
	Parent->SetupAttachment(Field->GetRootComponent());
	Parent->RegisterComponent();
	Parent->SetWorldLocation(FVector(5000.0, 3000.0, 1800.0));
	Field->HeatManualLot(A, Parent);
	CSMeshWrite::LandMeshWrites();
	const_cast<CSCity::FManualFacades*>(Facades)->Tick();
	const TSharedPtr<CSCity::FFacadePage> Hot = Facades->HotPageForTest(A);
	TestTrue(TEXT("hot: its page written"), Hot && CSCity::FacadeKeyState(*Hot, FIntPoint::ZeroValue) == CSCity::EFacadeKeyState::Written);
	TestFalse(TEXT("hot: out of its cold page"), Facades->ColdPageOfForTest(A, Page));
	// The parent moved: the components follow it.
	TArray<UCSGpuInstancedMeshComponent*> HotComponents = Hot ? CSCity::FacadePageComponents(*Hot) : TArray<UCSGpuInstancedMeshComponent*>();
	TestTrue(TEXT("hot: components"), HotComponents.Num() > 0);
	const FVector Before = HotComponents.Num() > 0 ? FVector(HotComponents[0]->GetComponentLocation()) : FVector::ZeroVector;
	Parent->SetWorldLocation(FVector(25000.0, 3000.0, 1800.0));
	const FVector After = HotComponents.Num() > 0 ? FVector(HotComponents[0]->GetComponentLocation()) : FVector::ZeroVector;
	TestTrue(FString::Printf(TEXT("hot: the components followed (%s to %s)"), *Before.ToString(), *After.ToString()), After.Equals(Before + FVector(20000.0, 0.0, 0.0), 0.1));

	// Moved as a drag moves it, and cooled: written into its new square's page, the hot page gone once that has landed.
	Field->MoveManualLot(A, FVector(50000.0, 0.0, 0.0));
	Field->EndManualEdit();
	Field->CoolManualLot(A);
	Field->FindManualLot(A);
	CSMeshWrite::LandMeshWrites();
	const_cast<CSCity::FManualFacades*>(Facades)->Tick();
	TestTrue(TEXT("cool: in the page of its new square"), Facades->ColdPageOfForTest(A, Page) && Page == FIntPoint(1, 0));
	TestFalse(TEXT("cool: the hot page gone"), Facades->HotPageForTest(A).IsValid());
	TestNull(TEXT("cool: the first square's page gone with its last key"), Facades->PageForTest(FIntPoint(0, 0)).Get());
	Field->RemoveManualLot(A);
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("taken out: no page left"), Facades->PagesForTest(), 0);
	return true;
}

// Where a manual building stands is the GPU's, as a building placed by hand's (CSCityBuildingPrint.h): over a path it is not built (its plot
// kept); moved off it, built once its scan is back; a building style painted over it writes it again, one painted away from it does not; a path
// drawn across it lets it go.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityManualLotsSiteTest, "PCGPlugins.CSRoadNet.City.ManualLotsSite",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityManualLotsSiteTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("field"), Field) || !TestNotNull(TEXT("path"), Path)) return false;
	// A path 3 m wide along x = 100 m, y 4 .. 60 m.
	Path->Width = 3.0f;
	Path->Path->SetSplinePoints({ FVector(10000.0, 400.0, 0.0), FVector(10000.0, 6000.0, 0.0) }, ESplineCoordinateSpace::World);
	CSMeshWrite::LandMeshWrites();
	const CSCity::FManualFacades* Facades = Field->ManualFacadesForTest();
	auto Landings = [&](int64 Id)
	{
		FIntPoint Page;
		if (!Facades || !Facades->ColdPageOfForTest(Id, Page)) return -1;
		const TSharedPtr<CSCity::FFacadePage> Cold = Facades->PageForTest(Page);
		return Cold ? int32(CSCity::FacadeKeyLandings(*Cold, CSCity::ManualFacadeKey(Id))) : -1;
	};

	// Over the path: not built, nothing written; its plot kept.
	const int64 Id = Field->AddManualLot(CSCityManualLotsTests_Lot(FVector2D(10000.0, 3000.0), 2000.0, 1400.0));
	CSMeshWrite::LandMeshWrites();
	if (!TestNotNull(TEXT("facades"), Facades)) return false;
	TestFalse(TEXT("over the path: not built"), Field->IsManualLotBuilt(Id));
	TestEqual(TEXT("over the path: nothing written"), Landings(Id), -1);
	TestEqual(TEXT("over the path: still held"), Field->NumManualLots, 1);

	// Moved 40 m off it: built there once its scan is back.
	Field->MoveManualLot(Id, FVector(-4000.0, 0.0, 0.0));
	Field->EndManualEdit();
	Field->FindManualLot(Id);
	CSMeshWrite::LandMeshWrites();
	TestTrue(TEXT("off the path: built"), Field->IsManualLotBuilt(Id));
	TestEqual(TEXT("off the path: written once"), Landings(Id), 1);

	// A style painted over it: scanned and written again; one painted far off: neither.
	const FBox2D Over(FVector2D(5000.0, 2200.0), FVector2D(7000.0, 3800.0));
	Field->SetBuildingStyleInBox(Over.Min, Over.Max, 1);
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("a style over it: written again"), Landings(Id), 2);
	Field->SetBuildingStyleInBox(FVector2D(40000.0, 40000.0), FVector2D(44000.0, 44000.0), 1);
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("a style far off: not written"), Landings(Id), 2);

	// A path drawn across it: let go.
	ACSCityPathActor* Across = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("second path"), Across)) return false;
	Across->Width = 3.0f;
	Across->Path->SetSplinePoints({ FVector(6000.0, 0.0, 0.0), FVector(6000.0, 6000.0, 0.0) }, ESplineCoordinateSpace::World);
	CSMeshWrite::LandMeshWrites();
	TestFalse(TEXT("a path across it: not built"), Field->IsManualLotBuilt(Id));
	TestEqual(TEXT("a path across it: let go"), Landings(Id), -1);
	TestEqual(TEXT("a path across it: still held"), Field->NumManualLots, 1);
	return true;
}

// The road networks give way: a manual building over the north plots cuts them as a building placed by hand does (half a Gap clear of its
// plot), the base never with it; moved off, or taken out, every plot is the base's again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityManualLotsCutPlotsTest, "PCGPlugins.CSRoadNet.City.ManualLotsCutPlots",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityManualLotsCutPlotsTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	ACSRoadNetworkActor* Network = CSCityManualLotsTests_Network(World);
	if (!TestNotNull(TEXT("field"), Field) || !TestNotNull(TEXT("network"), Network)) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: plots (%d)"), Before.Num()), Before.Num() >= 16);
	const double FrontY = ACSRoadNetworkActor::RoadWidth(Network, TEXT("Small Road")) * 0.5 + 300.0;
	// 20 x 14 m north of the street, its plot (4 m round it) from 8 m behind the north plots' fronts, as the hand-placed building's test.
	const FCSCityManualLot Lot = CSCityManualLotsTests_Lot(FVector2D(8000.0, FrontY + 800.0 + 400.0 + 700.0), 2000.0, 1400.0, 400.0);
	const int64 Id = Field->AddManualLot(Lot);
	Network->Rebuild();
	TestEqual(TEXT("placed: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Placed = Network->LotsForTest();
	const CSCity::FPolygon Reserved = CSCity::Grow(Lot.Corners, Lot.Setback);
	const CSCity::FPolygon Kept = CSCity::Grow(Reserved, 50.0);
	int32 Into = 0;
	for (const CSCity::FLot& One : Placed) Into += CSCity::Overlap(One.Corners, Kept) ? 1 : 0;
	TestEqual(TEXT("placed: plots into the manual building's plot"), Into, 0);
	int32 Over = 0;
	for (const CSCity::FLot& Was : Before) Over += CSCity::Overlap(Was.Corners, Reserved) ? 1 : 0;
	TestTrue(FString::Printf(TEXT("placed: plots it stood over (%d)"), Over), Over >= 1);
	TestEqual(TEXT("placed: the base laid out once"), Network->LotBasesForTest(), 1);

	// A batch plot as a manual building: its plot, box and seed.
	FCSCityManualLot Taken;
	const CSCity::FLot& First = Before[0];
	TestTrue(TEXT("a batch plot taken"), Network->ManualLotOf(First.Id, Taken));
	TestTrue(TEXT("its plot"), Taken.Corners == First.Corners && Taken.Centre == First.Centre);
	TestEqual(TEXT("its seed"), Taken.Seed, uint32(First.Id ^ (First.Id >> 32)));
	TestFalse(TEXT("no plot of id 0"), Network->ManualLotOf(0, Taken));

	// Moved far off: every plot as before.
	Field->MoveManualLot(Id, FVector(-60000.0, 60000.0, 0.0));
	Field->EndManualEdit();
	Field->FindManualLot(Id);
	Network->Rebuild();
	TArray<CSCity::FLot> After = Network->LotsForTest();
	TestEqual(TEXT("moved off: as many plots as before"), After.Num(), Before.Num());
	Into = 0;
	for (const CSCity::FLot& One : After) Into += CSCity::Overlap(One.Corners, Kept) ? 1 : 0;
	TestTrue(FString::Printf(TEXT("moved off: plots back where it stood (%d)"), Into), Into >= 1);
	// Back, then taken out: as before again.
	Field->MoveManualLot(Id, FVector(60000.0, -60000.0, 0.0));
	Field->EndManualEdit();
	Field->FindManualLot(Id);
	Network->Rebuild();
	TestTrue(TEXT("back: cut again"), Network->LotsForTest().Num() <= Placed.Num() + 1);
	Field->RemoveManualLot(Id);
	Network->Rebuild();
	TestEqual(TEXT("taken out: as many plots as before"), Network->LotsForTest().Num(), Before.Num());
	return true;
}

// The handles: those within reach of a camera stand over the roofs, nearest first; a manual building's handle dragged moves it (the GPU's, read
// back at the drag's end); a batch plot's handle dragged makes it a manual building, the batch plot staying the base's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotHandlesTest, "PCGPlugins.CSRoadNet.City.LotHandles",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotHandlesTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	ACSRoadNetworkActor* Network = CSCityManualLotsTests_Network(World);
	ACSCityLotEditActor* Tool = World->SpawnActor<ACSCityLotEditActor>();
	if (!TestNotNull(TEXT("field"), Field) || !TestNotNull(TEXT("network"), Network) || !TestNotNull(TEXT("tool"), Tool)) return false;
	Network->Rebuild();
	const TArray<CSCity::FLot> Plots = Network->LotsForTest();
	// Far from the street, a manual building.
	const int64 Far = Field->AddManualLot(CSCityManualLotsTests_Lot(FVector2D(0.0, 60000.0), 1500.0, 1500.0));
	Tool->CameraReach = 100.0f;
	Tool->FocusReach = 50.0f;
	Tool->HandleLift = 3.0f;
	auto Settle = [Tool]()
	{
		Tool->TickForTest();
		Tool->ScanForTest()->LandAllForTest();
		Tool->TickForTest();
	};
	// Over the street's middle, looking down: the plots within 100 m of the camera (60 m up) have handles; the far building has none.
	Tool->ViewForTest = TPair<FVector, FVector>(FVector(8000.0, 0.0, 6000.0), FVector(0.0, 0.0, -1.0));
	Tool->SetLotHandlesShown(true);
	Settle();
	TArray<ACSCityLotHandleActor*> Handles = Tool->HandlesForTest();
	TestTrue(FString::Printf(TEXT("street: handles (%d)"), Handles.Num()), Handles.Num() >= 4);
	int32 Manual = 0;
	for (const ACSCityLotHandleActor* Handle : Handles) Manual += Handle->bManual ? 1 : 0;
	TestEqual(TEXT("street: none over the far building"), Manual, 0);
	// Each over its plot's roof, HandleLift up.
	int32 Placed = 0;
	for (const ACSCityLotHandleActor* Handle : Handles)
	{
		for (const CSCity::FLot& Lot : Plots)
		{
			if (Lot.Id != Handle->LotId) continue;
			Placed += Handle->GetActorLocation().Equals(FVector(Lot.Centre, Lot.Base + Lot.Height + 300.0), 2.0) ? 1 : 0;
		}
	}
	TestEqual(TEXT("street: each over its roof"), Placed, Handles.Num());

	// A batch plot's handle picked up (the user: 「这一帧将组件移动到手动楼data。下一帧自动楼由于dirty 更新后，发现这里已经有手动楼。所以当前处不生成
	// 任何东西」): a manual building of its look, standing over its plot, which the batch layer derived the frame after gives way to.
	ACSCityLotHandleActor* Handle = Handles[0];
	const uint64 PlotId = Handle->LotId;
	const CSCity::FLot* Was = Plots.FindByPredicate([PlotId](const CSCity::FLot& Lot) { return Lot.Id == PlotId; });
	if (!TestNotNull(TEXT("its plot"), Was)) return false;
	auto Standing = [&Network, PlotId]() { return Network->LotsForTest().ContainsByPredicate([PlotId](const CSCity::FLot& Lot) { return Lot.Id == PlotId; }); };
	const int32 Before = Field->NumManualLots;
	Handle->SetActorLocation(Handle->GetActorLocation() + FVector(0.0, 5.0, 0.0));
	Handle->PostEditMove(false);
	TestTrue(TEXT("picked up: manual now"), Handle->bManual && Handle->ManualId > 0);
	TestEqual(TEXT("picked up: one more manual building"), Field->NumManualLots, Before + 1);
	Network->Rebuild();
	TestFalse(TEXT("picked up: nothing of the batch layer where it stands"), Standing());
	// Dragged 80 m north (clear of its plot) and let go (the user: 「拖走了之后底稿没变，它就应该长出来」): moved; the batch plot grows back.
	Handle->SetActorLocation(Handle->GetActorLocation() + FVector(0.0, 7995.0, 0.0));
	Handle->PostEditMove(false);
	Handle->PostEditMove(true);
	const FCSCityManualLot* Moved = Field->FindManualLot(Handle->ManualId);
	if (!TestNotNull(TEXT("dragged: its manual building"), Moved)) return false;
	TestTrue(FString::Printf(TEXT("dragged: moved by the drag (%s from %s)"), *Moved->Centre.ToString(), *Was->Centre.ToString()), Moved->Centre.Equals(Was->Centre + FVector2D(0.0, 8000.0), 0.5));
	TestEqual(TEXT("dragged: its look"), Moved->Seed, uint32(PlotId ^ (PlotId >> 32)));
	Network->Rebuild();
	TestTrue(TEXT("dragged away: the batch plot grows back"), Standing());

	// A manual building's handle: over the far building with the camera there; dragged 10 m east, it moves.
	Tool->ViewForTest = TPair<FVector, FVector>(FVector(0.0, 60000.0, 6000.0), FVector(0.0, 0.0, -1.0));
	Settle();
	ACSCityLotHandleActor* Over = nullptr;
	for (ACSCityLotHandleActor* One : Tool->HandlesForTest()) if (One->bManual && One->ManualId == Far) Over = One;
	if (!TestNotNull(TEXT("far: its handle"), Over)) return false;
	TestTrue(TEXT("far: over its roof"), Over->GetActorLocation().Equals(FVector(0.0, 60000.0, 1500.0 + 300.0), 2.0));
	Over->SetActorLocation(Over->GetActorLocation() + FVector(1000.0, 0.0, 0.0));
	Over->PostEditMove(false);
	Over->PostEditMove(true);
	const FCSCityManualLot* FarLot = Field->FindManualLot(Far);
	TestTrue(TEXT("far: moved"), FarLot && FarLot->Centre.Equals(FVector2D(1000.0, 60000.0), 0.5));
	// Turned: put back; only a move moves it.
	Over->SetActorRotation(FRotator(0.0, 45.0, 0.0));
	Over->PostEditMove(true);
	TestTrue(TEXT("far: never turned"), Over->GetActorQuat().Equals(FQuat::Identity, 1e-6));
	// Hidden: no handle left.
	Tool->SetLotHandlesShown(false);
	TestEqual(TEXT("hidden: none"), Tool->NumLotHandles(), 0);
	return true;
}

// The panel's look (SetManualLook; the user's 11-30: 「先暂时做8个最重要的参数」): set on the CPU's copy, on the GPU's slot (height, setback) and
// written again, the massing locked once its stacking is set; the same look again writes nothing; refused while a drag moves it, taken where the
// drag left it once let go; undone with the transaction it was set in.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityManualLookTest, "PCGPlugins.CSRoadNet.City.ManualLook",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityManualLookTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	const int64 Id = Field->AddManualLot(CSCityManualLotsTests_Lot(FVector2D(5000.0, 3000.0), 2000.0, 1400.0));
	CSMeshWrite::LandMeshWrites();
	const CSCity::FManualFacades* Facades = Field->ManualFacadesForTest();
	if (!TestNotNull(TEXT("facades"), Facades)) return false;
	auto Landings = [&]()
	{
		FIntPoint Page;
		if (!Facades->ColdPageOfForTest(Id, Page)) return -1;
		const TSharedPtr<CSCity::FFacadePage> Cold = Facades->PageForTest(Page);
		return Cold ? int32(CSCity::FacadeKeyLandings(*Cold, CSCity::ManualFacadeKey(Id))) : -1;
	};
	const TSharedPtr<CSCity::FManualLotsGpu> Gpu = Field->ManualLotsGpu();
	auto OnGpu = [&](FCSCityManualLot& Out, float& OutSetback)
	{
		const TArray<FUintVector4> Table = Gpu->ReadAllForTest();
		const FUintVector4* Row = CSCityManualLotsTests_Slot(Table, Gpu->SlotOf(Id));
		if (!Row) return false;
		CSCity::UnpackManualLot(Row, Out);
		FMemory::Memcpy(&OutSetback, &Row[3].X, sizeof(float));
		return true;
	};
	TestEqual(TEXT("put in: written once"), Landings(), 1);

	const FCSCityManualLot* Lot = Field->FindManualLot(Id);
	if (!TestNotNull(TEXT("its copy"), Lot)) return false;
	FCSCityManualLotLook Look = FCSCityManualLotLook::Of(*Lot);
	TestTrue(TEXT("its look as put in"), FMath::IsNearlyEqual(Look.Height, 1500.0) && Look.Stack == ECSCityMassStack::Auto && !Lot->bLockMassing);
	Look.Kit = UCSCityFacadeKit::Default();
	Look.Height = 3000.0;
	Look.Setback = 400.0;
	Look.Shape = ECSCityMassShape::Box;
	Look.Stack = ECSCityMassStack::PodiumTower;
	Look.Overhang = ECSCityMassOverhang::Sides;
	Look.CornerStyle = ECSCityCornerStyle::Chamfer;
	{
		const FScopedTransaction Transaction(FText::FromString(TEXT("Set a manual building's look")));
		TestTrue(TEXT("set"), Field->SetManualLook(Id, Look));
	}
	Lot = Field->FindManualLot(Id);
	if (!TestNotNull(TEXT("set: its copy"), Lot)) return false;
	TestTrue(TEXT("set: its height and setback"), FMath::IsNearlyEqual(Lot->Height, 3000.0) && FMath::IsNearlyEqual(Lot->Setback, 400.0));
	TestTrue(TEXT("set: its massing and corners"), Lot->Shape == ECSCityMassShape::Box && Lot->Stack == ECSCityMassStack::PodiumTower && Lot->Overhang == ECSCityMassOverhang::Sides
		&& Lot->CornerStyle == ECSCityCornerStyle::Chamfer);
	TestTrue(TEXT("set: its kit"), Lot->Kit == UCSCityFacadeKit::Default());
	TestTrue(TEXT("set: its stacking set, its massing locked"), Lot->bLockMassing);
	FCSCityManualLot Read;
	float SetbackOnGpu = 0.0f;
	TestTrue(TEXT("set: on the GPU"), OnGpu(Read, SetbackOnGpu));
	TestTrue(FString::Printf(TEXT("set: the GPU's height and setback (%.1f, %.1f)"), Read.Height, SetbackOnGpu), FMath::IsNearlyEqual(Read.Height, 3000.0, 0.01) && FMath::IsNearlyEqual(SetbackOnGpu, 400.0f, 0.01f));
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("set: written again"), Landings(), 2);
	TestTrue(TEXT("the same look again: taken"), Field->SetManualLook(Id, Look));
	CSMeshWrite::LandMeshWrites();
	TestEqual(TEXT("the same look again: nothing written"), Landings(), 2);

	// A drag on: refused (the CPU's copy is not where the GPU has it); let go, taken where the drag left it.
	FCSCityManualLotLook Taller = Look;
	Taller.Height = 4500.0;
	Field->MoveManualLot(Id, FVector(1000.0, 0.0, 0.0));
	TestFalse(TEXT("a drag on: refused"), Field->SetManualLook(Id, Taller));
	Field->EndManualEdit();
	TestTrue(TEXT("let go: taken"), Field->SetManualLook(Id, Taller));
	Lot = Field->FindManualLot(Id);
	TestTrue(TEXT("let go: its height"), Lot && FMath::IsNearlyEqual(Lot->Height, 4500.0));
	TestTrue(TEXT("let go: where the drag left it"), Lot && Lot->Centre.Equals(FVector2D(6000.0, 3000.0), 0.01));
	TestTrue(TEXT("let go: the GPU's slot"), OnGpu(Read, SetbackOnGpu) && Read.Centre.Equals(FVector2D(6000.0, 3000.0), 0.01) && FMath::IsNearlyEqual(Read.Height, 4500.0, 0.01));
	TestFalse(TEXT("no such building: refused"), Field->SetManualLook(Id + 100, Look));

	// Undone: as it was put in.
	GEditor->UndoTransaction();
	Lot = Field->FindManualLot(Id);
	TestTrue(TEXT("undone: its height and setback"), Lot && FMath::IsNearlyEqual(Lot->Height, 1500.0) && FMath::IsNearlyEqual(Lot->Setback, 0.0));
	TestTrue(TEXT("undone: its massing"), Lot && Lot->Stack == ECSCityMassStack::Auto && !Lot->bLockMassing && Lot->CornerStyle == ECSCityCornerStyle::Auto);
	TestTrue(TEXT("undone: the GPU's"), OnGpu(Read, SetbackOnGpu) && FMath::IsNearlyEqual(Read.Height, 1500.0, 0.01) && FMath::IsNearlyEqual(SetbackOnGpu, 0.0f, 0.01f));
	return true;
}

// The handles' panel (the user's 11-30: 「我的项目中已经有在左上角出现UI窗口的逻辑。能不能将参数绑定到上面」): selected, a handle shows its building's
// look; a value set there goes to the table, a batch plot's first coming into it where it stands (the batch layer gives way), one step of undo
// with the change (the handle its batch plot's again); a manual building's handle keeps its place while its roof rises under it and goes over
// the new roof once let go; undone while it is selected, it is placed back and stays hot.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotHandlePanelTest, "PCGPlugins.CSRoadNet.City.LotHandlePanel",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotHandlePanelTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	ACSRoadNetworkActor* Network = CSCityManualLotsTests_Network(World);
	ACSCityLotEditActor* Tool = World->SpawnActor<ACSCityLotEditActor>();
	if (!TestNotNull(TEXT("field"), Field) || !TestNotNull(TEXT("network"), Network) || !TestNotNull(TEXT("tool"), Tool)) return false;
	Network->Rebuild();
	const TArray<CSCity::FLot> Plots = Network->LotsForTest();
	Tool->CameraReach = 100.0f;
	Tool->FocusReach = 50.0f;
	Tool->HandleLift = 3.0f;
	auto Settle = [Tool]()
	{
		Tool->TickForTest();
		Tool->ScanForTest()->LandAllForTest();
		Tool->TickForTest();
	};
	auto Set = [](ACSCityLotHandleActor* Handle, FName Name, EPropertyChangeType::Type Change = EPropertyChangeType::ValueSet)
	{
		FPropertyChangedEvent Event(ACSCityLotHandleActor::StaticClass()->FindPropertyByName(Name), Change);
		Handle->PostEditChangeProperty(Event);
	};
	auto Select = [](AActor* Actor)
	{
		GEditor->SelectNone(/*bNoteSelectionChange*/ false, /*bDeselectBSPSurfs*/ true, /*WarnAboutManyActors*/ false);
		if (Actor) GEditor->SelectActor(Actor, /*bInSelected*/ true, /*bNotify*/ false, /*bSelectEvenIfHidden*/ true);
	};
	Tool->ViewForTest = TPair<FVector, FVector>(FVector(8000.0, 0.0, 6000.0), FVector(0.0, 0.0, -1.0));
	Tool->SetLotHandlesShown(true);
	Settle();
	TArray<ACSCityLotHandleActor*> Handles = Tool->HandlesForTest();
	if (!TestTrue(FString::Printf(TEXT("street: handles (%d)"), Handles.Num()), Handles.Num() > 0)) return false;
	ACSCityLotHandleActor* Handle = Handles[0];
	const uint64 PlotId = Handle->LotId;
	const CSCity::FLot* Was = Plots.FindByPredicate([PlotId](const CSCity::FLot& Lot) { return Lot.Id == PlotId; });
	if (!TestNotNull(TEXT("its plot"), Was)) return false;
	auto Standing = [&Network, PlotId]() { return Network->LotsForTest().ContainsByPredicate([PlotId](const CSCity::FLot& Lot) { return Lot.Id == PlotId; }); };

	// Selected: its panel is its batch plot's look as its network would put it into the table.
	Select(Handle);
	Tool->TickForTest();
	if (!TestTrue(TEXT("batch plot: selected"), Handle->IsSelected())) return false;
	FCSCityManualLot Taken;
	TestTrue(TEXT("batch plot: as the table would take it"), Network->ManualLotOf(PlotId, Taken));
	TestTrue(FString::Printf(TEXT("batch plot: its panel's height (%.2f m)"), Handle->Height), FMath::IsNearlyEqual(double(Handle->Height), Taken.Height / 100.0, 0.01));
	TestTrue(TEXT("batch plot: its panel's kit"), Handle->Kit == Taken.Kit);
	TestTrue(FString::Printf(TEXT("batch plot: its panel says so (%s)"), *Handle->Status), Handle->Status.StartsWith(TEXT("Batch plot")));

	// Its height set there: a manual building where its plot is, of that height and otherwise of its look; the batch layer gives way.
	const int32 Before = Field->NumManualLots;
	{
		const FScopedTransaction Transaction(FText::FromString(TEXT("Set a batch plot's height")));
		Handle->Height = 30.0f;
		Set(Handle, GET_MEMBER_NAME_CHECKED(ACSCityLotHandleActor, Height));
	}
	TestTrue(TEXT("set: manual now"), Handle->bManual && Handle->ManualId > 0);
	TestEqual(TEXT("set: one more manual building"), Field->NumManualLots, Before + 1);
	const FCSCityManualLot* Made = Field->FindManualLot(Handle->ManualId);
	if (!TestNotNull(TEXT("set: its manual building"), Made)) return false;
	TestTrue(FString::Printf(TEXT("set: of the height set (%.1f)"), Made->Height), FMath::IsNearlyEqual(Made->Height, 3000.0, 0.5));
	TestTrue(TEXT("set: where its plot is"), Made->Centre.Equals(Was->Centre, 0.5));
	TestEqual(TEXT("set: of its look otherwise"), Made->Seed, uint32(PlotId ^ (PlotId >> 32)));
	TestTrue(FString::Printf(TEXT("set: its panel says so (%s)"), *Handle->Status), Handle->Status.StartsWith(TEXT("Manual building")));
	Network->Rebuild();
	TestFalse(TEXT("set: nothing of the batch layer where it stands"), Standing());

	// Undone: out of the table; the handle, still selected, its batch plot's again, and the plot stands again.
	GEditor->UndoTransaction();
	TestEqual(TEXT("undone: the manual building gone"), Field->NumManualLots, Before);
	Tool->TickForTest();
	TestFalse(TEXT("undone: the handle a batch plot's again"), Handle->bManual);
	TestEqual(TEXT("undone: its plot's"), Handle->LotId, PlotId);
	Network->Rebuild();
	TestTrue(TEXT("undone: the batch plot stands again"), Standing());

	// A manual building's handle, selected: hot, its panel its look.
	const int64 Far = Field->AddManualLot(CSCityManualLotsTests_Lot(FVector2D(0.0, 60000.0), 1500.0, 1500.0));
	Select(nullptr);
	Tool->ViewForTest = TPair<FVector, FVector>(FVector(0.0, 60000.0, 6000.0), FVector(0.0, 0.0, -1.0));
	Settle();
	ACSCityLotHandleActor* Over = nullptr;
	for (ACSCityLotHandleActor* One : Tool->HandlesForTest()) if (One->bManual && One->ManualId == Far) Over = One;
	if (!TestNotNull(TEXT("far: its handle"), Over)) return false;
	Select(Over);
	Tool->TickForTest();
	TestTrue(TEXT("far: hot while selected"), Over->IsHot() && Field->IsManualLotHot(Far));
	TestTrue(FString::Printf(TEXT("far: its panel's height (%.2f m)"), Over->Height), FMath::IsNearlyEqual(Over->Height, 15.0f, 0.01f));

	// Its stacking, corners and height set: the table has them; while hot, the handle stays where it stands as its roof rises.
	const FVector Stood = Over->GetActorLocation();
	Over->MassStack = ECSCityMassStack::PodiumTower;
	Set(Over, GET_MEMBER_NAME_CHECKED(ACSCityLotHandleActor, MassStack));
	Over->CornerStyle = ECSCityCornerStyle::Chamfer;
	Set(Over, GET_MEMBER_NAME_CHECKED(ACSCityLotHandleActor, CornerStyle));
	// A slider's steps, then its last.
	Over->Height = 20.0f;
	Set(Over, GET_MEMBER_NAME_CHECKED(ACSCityLotHandleActor, Height), EPropertyChangeType::Interactive);
	Over->Height = 24.0f;
	Set(Over, GET_MEMBER_NAME_CHECKED(ACSCityLotHandleActor, Height));
	const FCSCityManualLot* FarLot = Field->FindManualLot(Far);
	if (!TestNotNull(TEXT("far: its manual building"), FarLot)) return false;
	TestTrue(TEXT("far: its stacking set, locked"), FarLot->Stack == ECSCityMassStack::PodiumTower && FarLot->bLockMassing);
	TestTrue(TEXT("far: its corners"), FarLot->CornerStyle == ECSCityCornerStyle::Chamfer);
	TestTrue(FString::Printf(TEXT("far: its height (%.1f)"), FarLot->Height), FMath::IsNearlyEqual(FarLot->Height, 2400.0, 0.5));
	TestTrue(TEXT("far: its kit and seed as they were"), FarLot->Seed == 7u && FarLot->Kit == nullptr);
	Settle();
	Settle();
	TestTrue(FString::Printf(TEXT("far: kept its place while hot (%s)"), *Over->GetActorLocation().ToString()), Over->GetActorLocation().Equals(Stood, 0.5));
	TestTrue(TEXT("far: still hot"), Over->IsHot() && Field->IsManualLotHot(Far));

	// Let go: cold once its cold write has landed, then over its new roof.
	Select(nullptr);
	Tool->TickForTest();
	CSMeshWrite::LandMeshWrites();
	CSCity::FManualFacades* Facades = const_cast<CSCity::FManualFacades*>(Field->ManualFacadesForTest());
	if (!TestNotNull(TEXT("facades"), Facades)) return false;
	Facades->Tick();
	TestFalse(TEXT("let go: cold"), Over->IsHot() || Field->IsManualLotHot(Far));
	Settle();
	TestTrue(FString::Printf(TEXT("let go: over its new roof (%s)"), *Over->GetActorLocation().ToString()), Over->GetActorLocation().Equals(FVector(0.0, 60000.0, 2400.0 + 300.0), 2.0));

	// Selected again, dragged 20 m east and the drag undone while still selected: placed back over it, and still drawn by its own page (a
	// cooling scan that lands after it was heated again leaves it hot).
	Select(Over);
	Tool->TickForTest();
	CSMeshWrite::LandMeshWrites();
	Facades->Tick();
	{
		const FScopedTransaction Transaction(FText::FromString(TEXT("Drag a manual building")));
		Over->SetActorLocation(Over->GetActorLocation() + FVector(2000.0, 0.0, 0.0));
		Over->PostEditMove(false);
		Over->PostEditMove(true);
	}
	FarLot = Field->FindManualLot(Far);
	TestTrue(TEXT("dragged: moved"), FarLot && FarLot->Centre.Equals(FVector2D(2000.0, 60000.0), 0.5));
	GEditor->UndoTransaction();
	FarLot = Field->FindManualLot(Far);
	TestTrue(TEXT("undone: back"), FarLot && FarLot->Centre.Equals(FVector2D(0.0, 60000.0), 0.5));
	Settle();
	CSMeshWrite::LandMeshWrites();
	Facades->Tick();
	Settle();
	TestTrue(FString::Printf(TEXT("undone: its handle back over it (%s)"), *Over->GetActorLocation().ToString()), Over->GetActorLocation().Equals(FVector(0.0, 60000.0, 2400.0 + 300.0), 2.0));
	TestTrue(TEXT("undone: still drawn by its own page"), Over->IsHot() && Field->IsManualLotHot(Far));
	Select(nullptr);
	Tool->SetLotHandlesShown(false);
	return true;
}

#endif
