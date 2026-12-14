// CityEditGpu wave 8 H8: the editor's plot hints (CSCityLotHints.h). A street of plots on both sides along +X at y = 0, 160 m long, and a side
// road off it, on a network at the world's origin: a box over every plot standing, matching it, written without a wait as roads are dragged,
// the mouse and the settings in its custom primitive data, nothing outside editor worlds.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Async/TaskGraphInterfaces.h"
#include "Containers/Ticker.h"
#include "CSCityLayout.h"
#include "CSCityLotHints.h"
#include "CSCityLotsUnpaintedPin.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSMesh.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/PlatformProcess.h"
#include "Materials/MaterialInterface.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
constexpr double CSCityLotHintsTests_Length = 16000.0;

// The engine's cube with Nanite on, so that the plots are drawn as instances with no kit's passes (as CSCityLotsGpuTests').
UStaticMesh* CSCityLotHintsTests_Cube(const TCHAR* Name)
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

// A network building in tiles with batch buildings and nothing else that writes (no markings, traffic or ground), so that what waits is the
// hints' or the plots'.
ACSRoadNetworkActor* CSCityLotHintsTests_Network(UWorld* World, UStaticMesh* House)
{
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!Network) return nullptr;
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
	// The base as it was laid out: no reslot lays a road drawn or moved since out again (what follows is asserted of the base's plots).
	Network->Lots.bReslot = false;
	Network->Lots.Setback = 3.0f;
	if (House) Network->BuildingMeshes = { House };
	return Network;
}

ACSRoadSplineActor* CSCityLotHintsTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B)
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

void CSCityLotHintsTests_Move(ACSRoadSplineActor* Road, const FVector& A, const FVector& B)
{
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::Local);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
}

// The street, a side road off its north side and the network built; the hints fitted at the layout's landing. Null (an error added) when it
// cannot be.
ACSRoadNetworkActor* CSCityLotHintsTests_Built(FAutomationTestBase& Test, UWorld*& OutWorld, ACSRoadSplineActor*& OutSide, const TCHAR* Name)
{
	OutWorld = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("editor world"), OutWorld)) return nullptr;
	ACSRoadNetworkActor* Network = CSCityLotHintsTests_Network(OutWorld, CSCityLotHintsTests_Cube(Name));
	if (!Test.TestNotNull(TEXT("network"), Network)) return nullptr;
	CSCityLotHintsTests_Road(OutWorld, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotHintsTests_Length, 0.0, 0.0));
	OutSide = CSCityLotHintsTests_Road(OutWorld, Network, FVector(-20000.0, 20000.0, 0.0), FVector(-20000.0, 26000.0, 0.0));
	if (!Test.TestNotNull(TEXT("side road"), OutSide)) return nullptr;
	Network->Rebuild();
	Network->FinishWrites();
	Test.TestEqual(TEXT("built: error"), Network->LastError, FString());
	// The tick after: the cursor and the settings written.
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

// A plot's box as the hints draw it: round its corners in its own frame, from the lowest ground under its plinth to its top (world cm).
struct FCSCityLotHintsTests_Box
{
	FVector2D Middle = FVector2D::ZeroVector;
	FVector2D Along = FVector2D(1.0, 0.0);
	double Width = 0.0;
	double Depth = 0.0;
	double Bottom = 0.0;
	double Top = 0.0;
};

FCSCityLotHintsTests_Box CSCityLotHintsTests_BoxOf(const CSCity::FLot& Lot)
{
	FCSCityLotHintsTests_Box Out;
	FVector2D Toward = Lot.Front.GetSafeNormal();
	if (Toward.IsNearlyZero()) Toward = FVector2D(0.0, 1.0);
	const FVector2D Along(Toward.Y, -Toward.X);
	FVector2D Lo(TNumericLimits<double>::Max());
	FVector2D Hi(TNumericLimits<double>::Lowest());
	for (const FVector2D& Corner : Lot.Corners)
	{
		const FVector2D D = Corner - Lot.Centre;
		const FVector2D P(D.Dot(Along), D.Dot(Toward));
		Lo = FVector2D::Min(Lo, P);
		Hi = FVector2D::Max(Hi, P);
	}
	Out.Along = Along;
	Out.Width = FMath::Max(Hi.X - Lo.X, 1.0);
	Out.Depth = FMath::Max(Hi.Y - Lo.Y, 1.0);
	Out.Middle = Lot.Centre + Along * (0.5 * (Lo.X + Hi.X)) + Toward * (0.5 * (Lo.Y + Hi.Y));
	const double Drop = Lot.Drop + FMath::Abs(Lot.DropX) * 0.5 * Lot.Width + FMath::Abs(Lot.DropY) * 0.5 * Lot.Depth;
	Out.Bottom = Lot.Base - FMath::Max(Drop, 0.0);
	Out.Top = Lot.Base + FMath::Max(Lot.Height, CSCity::LotHintMinHeight);
	return Out;
}

// The boxes the hints' component draws, read back (waits for the GPU): its rows about where it stands.
bool CSCityLotHintsTests_Drawn(const UCSGpuInstancedMeshComponent& Component, TArray<FCSCityLotHintsTests_Box>& Out)
{
	Out.Reset();
	TArray<FVector4f> Rows;
	if (!Component.DebugReadInstanceRowsSync(Rows)) return false;
	const FVector Where = Component.GetComponentLocation();
	for (int32 I = 0; I + CS_GPU_INSTANCED_ROW_FLOAT4S <= Rows.Num(); I += CS_GPU_INSTANCED_ROW_FLOAT4S)
	{
		FCSCityLotHintsTests_Box& Box = Out.AddDefaulted_GetRef();
		const FVector2D X(Rows[I].X, Rows[I].Y);
		const FVector2D Y(Rows[I + 1].X, Rows[I + 1].Y);
		Box.Width = X.Size();
		Box.Depth = Y.Size();
		Box.Along = X.GetSafeNormal();
		Box.Middle = FVector2D(Where) + FVector2D(Rows[I + 3].X, Rows[I + 3].Y);
		Box.Bottom = Where.Z + Rows[I + 3].Z;
		Box.Top = Box.Bottom + Rows[I + 2].Z;
	}
	return true;
}

// Every plot standing has one box drawn, and every box drawn is a plot's: each the box round the plot within a centimetre. Case names them.
void CSCityLotHintsTests_Match(FAutomationTestBase& Test, const FString& Case, const ACSRoadNetworkActor& Network)
{
	const UCSGpuInstancedMeshComponent* Component = Network.LotHintsForTest();
	if (!Test.TestNotNull(Case + TEXT(": the hints' component"), Component)) return;
	const TArray<CSCity::FLot> Lots = Network.LotsForTest();
	Test.TestTrue(FString::Printf(TEXT("%s: plots standing (%d)"), *Case, Lots.Num()), Lots.Num() > 0);
	Test.TestEqual(Case + TEXT(": boxes drawn (the GPU's count) against plots standing"), Component->DebugReadDrawnInstanceCountSync(), Lots.Num());
	TArray<FCSCityLotHintsTests_Box> Drawn;
	if (!Test.TestTrue(Case + TEXT(": the boxes read back"), CSCityLotHintsTests_Drawn(*Component, Drawn))) return;
	Test.TestEqual(Case + TEXT(": boxes read back against plots standing"), Drawn.Num(), Lots.Num());
	TArray<bool> Taken;
	Taken.Init(false, Drawn.Num());
	int32 Wrong = 0;
	for (const CSCity::FLot& Lot : Lots)
	{
		const FCSCityLotHintsTests_Box Want = CSCityLotHintsTests_BoxOf(Lot);
		int32 Best = INDEX_NONE;
		for (int32 I = 0; I < Drawn.Num(); I++)
		{
			if (Taken[I]) continue;
			if (Best == INDEX_NONE || FVector2D::Distance(Drawn[I].Middle, Want.Middle) < FVector2D::Distance(Drawn[Best].Middle, Want.Middle)) Best = I;
		}
		const FCSCityLotHintsTests_Box* Got = Best != INDEX_NONE ? &Drawn[Best] : nullptr;
		const bool bSame = Got && FVector2D::Distance(Got->Middle, Want.Middle) < 1.0 && FMath::Abs(Got->Width - Want.Width) < 1.0 && FMath::Abs(Got->Depth - Want.Depth) < 1.0
			&& Got->Along.Dot(Want.Along) > 1.0 - 1.0e-4 && FMath::Abs(Got->Bottom - Want.Bottom) < 1.0 && FMath::Abs(Got->Top - Want.Top) < 1.0;
		if (Got) Taken[Best] = true;
		if (bSame) continue;
		if (Wrong++ < 4)
		{
			Test.AddError(Got ? FString::Printf(TEXT("%s: plot %llx's box: middle (%.1f, %.1f) %.1f x %.1f, %.1f..%.1f; drawn (%.1f, %.1f) %.1f x %.1f, %.1f..%.1f"), *Case, Lot.Id,
				Want.Middle.X, Want.Middle.Y, Want.Width, Want.Depth, Want.Bottom, Want.Top, Got->Middle.X, Got->Middle.Y, Got->Width, Got->Depth, Got->Bottom, Got->Top)
				: FString::Printf(TEXT("%s: plot %llx has no box"), *Case, Lot.Id));
		}
	}
	Test.TestEqual(Case + TEXT(": plots whose box is not drawn as it should be"), Wrong, 0);
}

// Frames as the editor runs them, until the network has nothing left to build, write or land.
void CSCityLotHintsTests_Drive(ACSRoadNetworkActor& Network)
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
}

// A box over every plot standing, the box round it in its own frame from the ground under its plinth to its top; the component an editor-only
// classic-path one (never Nanite: it draws no translucency) that nothing saves, copies or selects.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotHintsBoxesTest, "PCGPlugins.CSRoadNet.City.LotHintsBoxes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotHintsBoxesTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = nullptr;
	ACSRoadSplineActor* Side = nullptr;
	ACSRoadNetworkActor* Network = CSCityLotHintsTests_Built(*this, World, Side, TEXT("SM_CSCityLotHintsBoxes"));
	if (!Network) return false;
	const UCSGpuInstancedMeshComponent* Component = Network->LotHintsForTest();
	TestFalse(TEXT("the component: not drawn by Nanite"), Component->IsNaniteRenderPath());
	TestEqual(TEXT("the component: its material drawable"), Component->GetMaterialUndrawableReason(), FString());
	TestEqual(TEXT("the component: what it draws is what it was given"), Component->DebugGetDrawnAssetMismatchSync(), FString());
	TestTrue(TEXT("the component: transient, never duplicated or exported"), Component->HasAllFlags(RF_Transient | RF_DuplicateTransient | RF_TextExportTransient));
	TestTrue(TEXT("the component: editor only, not selectable, a visualisation"), Component->bIsEditorOnly && !Component->bSelectable && Component->IsVisualizationComponent());
	TestFalse(TEXT("the component: no shadow"), Component->CastShadow);
	TestTrue(TEXT("the component: rows for every piece the layout's rows can hold"), Network->LotHintCapacityForTest() >= 3 * 20);
	TestTrue(TEXT("the component: handed its rows at the layout's landing"), Network->LotHintHandoversForTest() >= 1);
	CSCityLotHintsTests_Match(*this, TEXT("built"), *Network);
	return true;
}

// A road dragged across the street's plots by frames, as the editor runs them: the boxes follow the plots it cuts, and not one wait (the
// hints' rows were fitted to the layout when it landed; a drag keeps it).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotHintsDragTest, "PCGPlugins.CSRoadNet.City.LotHintsDragNoWait",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotHintsDragTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = nullptr;
	ACSRoadSplineActor* Side = nullptr;
	ACSRoadNetworkActor* Network = CSCityLotHintsTests_Built(*this, World, Side, TEXT("SM_CSCityLotHintsDrag"));
	if (!Network) return false;
	const int32 Handovers = Network->LotHintHandoversForTest();
	const int32 Capacity = Network->LotHintCapacityForTest();
	const UCSGpuInstancedMeshComponent* Component = Network->LotHintsForTest();
	TMap<uint64, double> WidthBefore;
	for (const CSCity::FLot& Lot : Network->LotsForTest()) WidthBefore.Add(Lot.Id, Lot.Width);
	// The side road dragged onto the north plots and across them, 3 m a frame's edit, each edit's plots landed by frames.
	const int64 Waits = UCSMesh::GetBlockingFlushCount();
	for (int32 Step = 0; Step < 6; Step++)
	{
		const double X = 6000.0 + Step * 300.0;
		CSCityLotHintsTests_Move(Side, FVector(X, 1400.0, 0.0), FVector(X, 7000.0, 0.0));
		Network->RequestRebuild();
		CSCityLotHintsTests_Drive(*Network);
	}
	TestEqual(TEXT("dragged: waits for the render thread"), UCSMesh::GetBlockingFlushCount() - Waits, int64(0));
	TestEqual(TEXT("dragged: rows handed to the component"), Network->LotHintHandoversForTest(), Handovers);
	TestEqual(TEXT("dragged: the rows' capacity"), Network->LotHintCapacityForTest(), Capacity);
	TestTrue(TEXT("dragged: the same component"), Network->LotHintsForTest() == Component);
	Network->FinishWrites();
	TestEqual(TEXT("dragged: error"), Network->LastError, FString());
	// The road cut plots on its way (else the drag proved nothing).
	int32 Changed = 0;
	const TArray<CSCity::FLot> After = Network->LotsForTest();
	for (const CSCity::FLot& Lot : After) Changed += !WidthBefore.Contains(Lot.Id) || FMath::Abs(WidthBefore[Lot.Id] - Lot.Width) > 1.0 ? 1 : 0;
	TestTrue(FString::Printf(TEXT("dragged: plots cut or moved (%d; %d plots before, %d after)"), Changed, WidthBefore.Num(), After.Num()), Changed > 0 || After.Num() != WidthBefore.Num());
	CSCityLotHintsTests_Match(*this, TEXT("dragged"), *Network);
	return true;
}

// The mouse and the settings in the component's custom primitive data: written as they change and only then, nothing near the mouse while
// only a selected network shows its boxes and none is, and nothing dirtied.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotHintsCursorTest, "PCGPlugins.CSRoadNet.City.LotHintsCursor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotHintsCursorTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = nullptr;
	ACSRoadSplineActor* Side = nullptr;
	ACSRoadNetworkActor* Network = CSCityLotHintsTests_Built(*this, World, Side, TEXT("SM_CSCityLotHintsCursor"));
	if (!Network) return false;
	using namespace CSCity;
	UPackage* Level = World->GetOutermost();
	Level->SetDirtyFlag(false);
	const FVector Camera(8000.0, -9000.0, 6000.0);
	const FVector Ray = FVector(0.0, 0.6, -0.8).GetSafeNormal();
	Network->SetLotHintCursorForTest(true, Camera, Ray);
	Network->Tick(0.0f);
	const UCSGpuInstancedMeshComponent* Component = Network->LotHintsForTest();
	auto Data = [&](int32 Index) { const TArray<float>& Values = Component->GetCustomPrimitiveData().Data; return Values.IsValidIndex(Index) ? Values[Index] : -1.0e9f; };
	auto Near = [](float A, double B) { return FMath::Abs(double(A) - B) < 0.01; };
	TestTrue(TEXT("cursor: the camera"), Near(Data(LotHintData::Camera), Camera.X) && Near(Data(LotHintData::Camera + 1), Camera.Y) && Near(Data(LotHintData::Camera + 2), Camera.Z));
	TestTrue(TEXT("cursor: the ray"), Near(Data(LotHintData::Ray), Ray.X) && Near(Data(LotHintData::Ray + 1), Ray.Y) && Near(Data(LotHintData::Ray + 2), Ray.Z));
	TestTrue(TEXT("cursor: the ray's origin (perspective: the camera)"), Near(Data(LotHintData::Origin), Camera.X) && Near(Data(LotHintData::Origin + 2), Camera.Z));
	TestTrue(TEXT("cursor: the radius (cm)"), Near(Data(LotHintData::Radius), Network->LotHints.Radius * 100.0));
	TestTrue(TEXT("cursor: the fade (cm)"), Near(Data(LotHintData::Fade), Network->LotHints.Fade * 100.0));
	TestTrue(TEXT("cursor: the colour and opacities"), Near(Data(LotHintData::Color + 1), Network->LotHints.Color.G) && Near(Data(LotHintData::FaceOpacity), Network->LotHints.FaceOpacity)
		&& Near(Data(LotHintData::EdgeOpacity), Network->LotHints.EdgeOpacity) && Near(Data(LotHintData::EdgeWidth), Network->LotHints.EdgeWidth));
	const int32 Writes = Network->LotHintCursorWritesForTest();
	Network->Tick(0.0f);
	Network->Tick(0.0f);
	TestEqual(TEXT("cursor unchanged: not written again"), Network->LotHintCursorWritesForTest(), Writes);
	Network->LotHints.Radius = 50.0f;
	Network->Tick(0.0f);
	TestEqual(TEXT("radius changed: written once"), Network->LotHintCursorWritesForTest(), Writes + 1);
	TestTrue(TEXT("radius changed: the new radius"), Near(Data(LotHintData::Radius), 5000.0));
	if (GEditor)
	{
		GEditor->SelectNone(false, true);
		Network->LotHints.bOnlySelected = true;
		Network->Tick(0.0f);
		TestTrue(TEXT("only selected, none selected: no boxes"), Near(Data(LotHintData::Radius), 0.0));
		GEditor->SelectActor(Side, true, false);
		Network->Tick(0.0f);
		TestTrue(TEXT("only selected, a road under it selected: boxes"), Near(Data(LotHintData::Radius), 5000.0));
		GEditor->SelectNone(false, true);
		Network->LotHints.bOnlySelected = false;
	}
	Network->Tick(0.0f);
	TestFalse(TEXT("the level not dirtied by the cursor"), Level->IsDirty());
	Network->SetLotHintCursorForTest(false);
	return true;
}

// Nothing outside editor worlds; switched off, the component goes without a wait; switched on, it comes back fitted to the plots standing; Batch
// Buildings off, it goes. A whole layout again (the plots' seed changed) fits the boxes to it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotHintsLifeTest, "PCGPlugins.CSRoadNet.City.LotHintsEditorOnly",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotHintsLifeTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsUnpaintedPin Unpainted;
	if (!Unpainted.Holds(*this)) return true;
	// The worlds that show hints.
	UWorld* Game = UWorld::CreateWorld(EWorldType::Game, false);
	if (TestNotNull(TEXT("a game world"), Game))
	{
		TestFalse(TEXT("a game world shows no hints"), CSCity::LotHintsWorld(Game));
		Game->DestroyWorld(false);
	}
	UWorld* Preview = UWorld::CreateWorld(EWorldType::EditorPreview, false);
	if (TestNotNull(TEXT("an editor preview world"), Preview))
	{
		TestFalse(TEXT("an editor preview world shows no hints"), CSCity::LotHintsWorld(Preview));
		Preview->DestroyWorld(false);
	}
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = nullptr;
	ACSRoadSplineActor* Side = nullptr;
	ACSRoadNetworkActor* Network = CSCityLotHintsTests_Built(*this, World, Side, TEXT("SM_CSCityLotHintsLife"));
	if (!Network) return false;
	TestTrue(TEXT("an editor world shows hints"), CSCity::LotHintsWorld(World));

	// Off: gone in the next tick, without a wait.
	Network->LotHints.bShow = false;
	const int64 OffWaits = UCSMesh::GetBlockingFlushCount();
	Network->Tick(0.0f);
	TestEqual(TEXT("off: waits"), UCSMesh::GetBlockingFlushCount() - OffWaits, int64(0));
	TestNull(TEXT("off: the component gone"), Network->LotHintsForTest());

	// On again: fitted to the plots standing in the next tick (the wait a whole layout's landing has), the boxes those plots'.
	Network->LotHints.bShow = true;
	Network->Tick(0.0f);
	FlushRenderingCommands();
	if (!TestNotNull(TEXT("on: the component back"), Network->LotHintsForTest())) return false;
	TestEqual(TEXT("on: rows handed over once"), Network->LotHintHandoversForTest(), 1);
	CSCityLotHintsTests_Match(*this, TEXT("on again"), *Network);

	// A whole layout again: the boxes the new plots'; rows handed over again only if the layout needs another capacity.
	const int32 Handovers = Network->LotHintHandoversForTest();
	Network->Lots.Seed += 1;
	Network->Rebuild();
	Network->FinishWrites();
	Network->Tick(0.0f);
	FlushRenderingCommands();
	TestTrue(TEXT("laid out again: rows handed over at most once"), Network->LotHintHandoversForTest() - Handovers <= 1);
	CSCityLotHintsTests_Match(*this, TEXT("laid out again"), *Network);

	// Batch Buildings off: nothing to show.
	Network->bBatchBuildings = false;
	Network->Rebuild();
	Network->FinishWrites();
	Network->Tick(0.0f);
	TestNull(TEXT("no batch buildings: the component gone"), Network->LotHintsForTest());
	return true;
}

#endif
