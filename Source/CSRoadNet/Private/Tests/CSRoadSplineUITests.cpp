#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadSplineVisualization.h"
#include "ComponentVisualizerManager.h"
#include "Components/StaticMeshComponent.h"
#include "Editor.h"
#include "Editor/EditorPerProjectUserSettings.h"
#include "Editor/UnrealEdEngine.h"
#include "EditorViewportClient.h"
#include "EditorModeManager.h"
#include "Elements/Framework/TypedElementSelectionSet.h"
#include "Engine/Selection.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "Materials/Material.h"
#include "PrimitiveSceneProxy.h"
#include "RenderingThread.h"
#include "SceneView.h"
#include "ScopedTransaction.h"
#include "SplineComponentVisualizer.h"
#include "Tests/AutomationEditorCommon.h"
#include "UnrealClient.h"
#include "UnrealEdGlobals.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadSplineUITest, "PCGPlugins.CSRoadNet.Splines.EditorOverlay", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadSplineUITest::RunTest(const FString&)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	ACSRoadSplineActor* Actor = World->SpawnActor<ACSRoadSplineActor>();
	UCSRoadSplineComponent* Spline = Actor->Spline;
	Spline->Prefab = TEXT("Highway Oneway - 2 lanes");
	Spline->SetTangentsAtSplinePoint(0, FVector(4000, 1000, 0), FVector(4000, 1000, 0), ESplineCoordinateSpace::Local);
	const FVector Original = Spline->GetLocationAtSplinePoint(0, ESplineCoordinateSpace::Local);
	const FVector OriginalTangent = Spline->GetLeaveTangentAtSplinePoint(0, ESplineCoordinateSpace::Local);
	const TArray<FVector> Ports = ACSRoadNetworkActor::LaneSnapPoints(Spline);
	TestEqual(TEXT("Two lanes have two ports per end"), Ports.Num(), 4);
	const FBox Bounds = Spline->CalcBounds(Spline->GetComponentTransform()).GetBox();
	for (const FVector& Port : Ports) TestTrue(TEXT("Bounds contain off-centre snap spheres"), Bounds.IsInsideOrOn(Port + FVector(0, 0, 32)));

	UMaterial* Material = LoadObject<UMaterial>(nullptr, TEXT("/PCGPlugins/CSRoadNet/Editor/M_RoadSplineOverlay.M_RoadSplineOverlay"));
	if (!TestNotNull(TEXT("Saved overlay material exists"), Material)) return false;
	TArray<UMaterialInterface*> UsedMaterials;
	Spline->GetUsedMaterials(UsedMaterials);
	TestTrue(TEXT("Component declares the actual overlay material to the renderer"), UsedMaterials.Contains(Material));
	TestTrue(TEXT("UI material ignores scene depth"), Material->bDisableDepthTest);
	TestEqual(TEXT("Opaque-looking overlay uses translucent depth-independent rendering"), Material->GetBlendMode(), BLEND_Translucent);
	TestTrue(TEXT("Overlay is visible without scene lights"), Material->GetShadingModels().HasShadingModel(MSM_Unlit));

	FViewport* Viewport = GEditor->GetActiveViewport();
	if (!TestNotNull(TEXT("Editor viewport available"), Viewport)) return false;
	FEditorViewportClient* Client = static_cast<FEditorViewportClient*>(Viewport->GetClient());
	FSceneViewFamilyContext Family(FSceneViewFamily::ConstructionValues(Viewport, World->Scene, Client->EngineShowFlags));
	FSceneView* View = Client->CalcSceneView(&Family);
	World->SendAllEndOfFrameUpdates();
	FlushRenderingCommands();
	const FPrimitiveSceneProxy* Proxy = Spline->GetSceneProxy();
	if (!TestNotNull(TEXT("Unselected road has its own persistent overlay proxy"), Proxy)) return false;
	Family.EngineShowFlags.SetSplines(false);
	View->bIsGameView = false;
	const FPrimitiveViewRelevance Relevance = Proxy->GetViewRelevance(View);
	TestTrue(TEXT("Ports visible with debug splines off and no selection"), Relevance.bDrawRelevance);
	TestTrue(TEXT("Overlay participates in the material's actual translucency pass"), Relevance.HasTranslucency());
	TestFalse(TEXT("Scene occlusion cannot cull the overlay"), Proxy->CanBeOccluded());
	View->bIsGameView = true;
	TestFalse(TEXT("Editor UI stays out of game view"), Proxy->GetViewRelevance(View).bDrawRelevance);
	View->bIsGameView = false;
	FViewportClick Click(View, Client, EKeys::LeftMouseButton, IE_Pressed, Viewport->GetSizeXY().X / 2, Viewport->GetSizeXY().Y / 2);
	const TSharedPtr<FSplineComponentVisualizer> Visualizer = StaticCastSharedPtr<FSplineComponentVisualizer>(CSRoadSplineUI::MakeVisualizer());
	Visualizer->OnRegister();
	TRefCountPtr<HSplineKeyProxy> KeyProxy = new HSplineKeyProxy(Spline, 0);
	TestTrue(TEXT("Sphere hit proxy selects spline control point"), Visualizer->VisProxyHandleClick(Client, KeyProxy, Click));
	TestTrue(TEXT("Selected component remains native editable spline"), Visualizer->GetEditedSplineComponent() == Spline);
	TestTrue(TEXT("Point zero selected"), Visualizer->GetSelectedKeys().Contains(0));
	FVector Delta(75, -25, 10), Scale = FVector::ZeroVector;
	FRotator Rotation = FRotator::ZeroRotator;
	{
		FScopedTransaction Transaction(NSLOCTEXT("CSRoadSplineUI", "TestMove", "Test Road Sphere Move"));
		Actor->Modify();
		Spline->Modify();
		TestTrue(TEXT("Dragging a sphere uses the native edit path"), Visualizer->HandleInputDelta(Client, Viewport, Delta, Rotation, Scale));
	}
	TestTrue(TEXT("Only the selected point moves by the drag delta"), Spline->GetLocationAtSplinePoint(0, ESplineCoordinateSpace::Local).Equals(Original + FVector(75, -25, 10), 0.01));
	GEditor->UndoTransaction();
	TestTrue(TEXT("Undo restores the point exactly"), Spline->GetLocationAtSplinePoint(0, ESplineCoordinateSpace::Local).Equals(Original, 0.001));
	TestTrue(TEXT("Undo preserves original tangents"), Spline->GetLeaveTangentAtSplinePoint(0, ESplineCoordinateSpace::Local).Equals(OriginalTangent, 0.001));
	TRefCountPtr<HSplineTangentHandleProxy> TangentProxy = new HSplineTangentHandleProxy(Spline, 0, false);
	TestTrue(TEXT("Spherical tangent handle is selectable"), Visualizer->VisProxyHandleClick(Client, TangentProxy, Click));
	Visualizer->EndEditing();
	// The visualizer goes with this test. Its click bound it raw to the spline's deselect (FSplineComponentVisualizer takes that off only when
	// the spline is deselected, not in EndEditing or its destructor): off first, or the next test's new map deselects the spline into the
	// freed visualizer (an access violation in OnDeselectedInEditor, CityEditGpu w10f 12-03, whenever the memory was reused).
	Spline->OnDeselectedInEditor.RemoveAll(Visualizer.Get());
	GEditor->SelectNone(true, true, false);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadBluePortSelectionTest, "PCGPlugins.CSRoadNet.Splines.BluePortSelection", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadBluePortSelectionTest::RunTest(const FString&)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	ACSRoadSplineActor* Actor = World->SpawnActor<ACSRoadSplineActor>();
	UCSRoadSplineComponent* Spline = Actor->Spline;
	Spline->Prefab = TEXT("Highway Oneway - 2 lanes");
	const TArray<FVector> Original{FVector(-1500, 0, 0), FVector(0, 650, 0), FVector(1500, 0, 0)};
	Spline->SetSplinePoints(Original, ESplineCoordinateSpace::Local);
	TArray<int32> Keys;
	const TArray<FVector> Ports = ACSRoadNetworkActor::LaneSnapPoints(Spline, &Keys);
	if (!TestEqual(TEXT("Two blue ports at each end"), Ports.Num(), 4)) return false;
	TestTrue(TEXT("Ports retain their actual owning endpoints"), Keys == TArray<int32>{0, 0, 2, 2});
	AStaticMeshActor* Cover = World->SpawnActor<AStaticMeshActor>();
	Cover->GetStaticMeshComponent()->SetStaticMesh(LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube")));
	Cover->SetActorLocation(FVector(0, 0, 1000));
	Cover->SetActorScale3D(FVector(50, 50, 10));
	FViewport* Viewport = GEditor->GetActiveViewport();
	if (!TestNotNull(TEXT("Real editor viewport available"), Viewport)) return false;
	FEditorViewportClient* Client = static_cast<FEditorViewportClient*>(Viewport->GetClient());
	Client->SetViewLocation(FVector(0, 0, 5000));
	Client->SetViewRotation(FRotator(-90, 0, 0));
	UEditorPerProjectUserSettings* Settings = GetMutableDefault<UEditorPerProjectUserSettings>();
	const bool bOldSelectTranslucent = Settings->bAllowSelectTranslucent;
	Settings->bAllowSelectTranslucent = false;
	for (bool bOccluded : {false, true}) for (bool bAlreadySelected : {false, true})
	{
		Cover->SetIsTemporarilyHiddenInEditor(!bOccluded);
		for (int32 Port = 0; Port < Ports.Num(); ++Port)
		{
			GUnrealEd->ComponentVisManager.ClearActiveComponentVis();
			GEditor->SelectNone(false, true, false);
			if (bAlreadySelected) GEditor->SelectActor(Actor, true, true);
			World->SendAllEndOfFrameUpdates();
			FlushRenderingCommands();
			FSceneViewFamilyContext Family(FSceneViewFamily::ConstructionValues(Viewport, World->Scene, Client->EngineShowFlags));
			FSceneView* View = Client->CalcSceneView(&Family);
			FVector2D Pixel;
			if (!TestTrue(TEXT("Blue sphere projects into viewport"), View->WorldToPixel(Ports[Port], Pixel))) continue;
			Viewport->InvalidateHitProxy();
			HHitProxy* Hit = Viewport->GetHitProxy(FMath::RoundToInt(Pixel.X), FMath::RoundToInt(Pixel.Y));
			const FString Case = FString::Printf(TEXT("Port %d, selected=%d, occluded=%d"), Port, bAlreadySelected, bOccluded);
			if (!TestTrue(Case + TEXT(" hits its white control point"), Hit && Hit->IsA(HSplineKeyProxy::StaticGetType()))) continue;
			const HSplineKeyProxy* KeyHit = static_cast<HSplineKeyProxy*>(Hit);
			TestEqual(Case + TEXT(" endpoint index"), KeyHit->KeyIndex, Keys[Port]);
			TestTrue(Case + TEXT(" owning component"), KeyHit->Component.Get() == Spline);
			FViewportClick Click(View, Client, EKeys::LeftMouseButton, IE_Pressed, FMath::RoundToInt(Pixel.X), FMath::RoundToInt(Pixel.Y));
			if (!TestTrue(Case + TEXT(" updates editor selection"), GUnrealEd->ComponentVisManager.HandleClick(Client, Hit, Click))) continue;
			const TSharedPtr<FSplineComponentVisualizer> Visualizer = StaticCastSharedPtr<FSplineComponentVisualizer>(GUnrealEd->ComponentVisManager.GetActiveComponentVis());
			TestTrue(Case + TEXT(" has exactly the mapped key selected"), Visualizer.IsValid() && Visualizer->GetEditedSplineComponent() == Spline && Visualizer->GetSelectedKeys().Num() == 1 && Visualizer->GetSelectedKeys().Contains(Keys[Port]));
			FVector Widget;
			TestTrue(Case + TEXT(" moves gizmo to the white sphere"), Visualizer.IsValid() && Visualizer->GetWidgetLocation(Client, Widget) && Widget.Equals(Original[Keys[Port]], 0.01));
			TestTrue(Case + TEXT(" selects spline in editor"), GEditor->GetSelectedComponents()->IsSelected(Spline));
		}
	}
	// Do not clear selection between clicks: the earlier cases missed the additive
	// actor/component selection that left previously clicked roads highlighted.
	AActor* OtherActor = World->SpawnActor<ACSRoadSplineActor>();
	UCSRoadSplineComponent* Other = CastChecked<ACSRoadSplineActor>(OtherActor)->Spline;
	Other->Prefab = Spline->Prefab;
	OtherActor->SetActorLocation(FVector(0, -1400, 0));
	Other->SetSplinePoints(Original, ESplineCoordinateSpace::Local);
	Cover->SetIsTemporarilyHiddenInEditor(true);
	GEditor->SelectActor(Cover, true, true);
	struct FModifiedClick : FViewportClick
	{
		bool bControl = false;
		using FViewportClick::FViewportClick;
		virtual bool IsControlDown() const override { return bControl; }
	};
	auto ClickSphere = [&](UCSRoadSplineComponent* Target, const FVector& Position, int32 Key, bool bControl = false)
	{
		World->SendAllEndOfFrameUpdates();
		FlushRenderingCommands();
		FSceneViewFamilyContext Family(FSceneViewFamily::ConstructionValues(Viewport, World->Scene, Client->EngineShowFlags));
		FSceneView* View = Client->CalcSceneView(&Family);
		FVector2D Pixel;
		if (!TestTrue(TEXT("Sequential click projects into viewport"), View->WorldToPixel(Position, Pixel))) return;
		Viewport->InvalidateHitProxy();
		HHitProxy* Hit = Viewport->GetHitProxy(FMath::RoundToInt(Pixel.X), FMath::RoundToInt(Pixel.Y));
		if (!TestTrue(TEXT("Sequential click hits control point"), Hit && Hit->IsA(HSplineKeyProxy::StaticGetType()))) return;
		const HSplineKeyProxy* KeyHit = static_cast<HSplineKeyProxy*>(Hit);
		TestTrue(TEXT("Sequential click hits correct road"), KeyHit->Component.Get() == Target);
		TestEqual(TEXT("Sequential click maps to correct key"), KeyHit->KeyIndex, Key);
		FModifiedClick Click(View, Client, EKeys::LeftMouseButton, IE_Pressed, FMath::RoundToInt(Pixel.X), FMath::RoundToInt(Pixel.Y));
		Click.bControl = bControl;
		TestTrue(TEXT("Sequential click updates selection"), GUnrealEd->ComponentVisManager.HandleClick(Client, Hit, Click));
		const TSharedPtr<FSplineComponentVisualizer> Visualizer = StaticCastSharedPtr<FSplineComponentVisualizer>(GUnrealEd->ComponentVisManager.GetActiveComponentVis());
		TestTrue(TEXT("New road and key are active"), Visualizer.IsValid() && Visualizer->GetEditedSplineComponent() == Target && Visualizer->GetSelectedKeys().Num() == 1 && Visualizer->GetSelectedKeys().Contains(Key));
		FVector Widget;
		TestTrue(TEXT("Switching roads updates the white sphere's gizmo"), Visualizer.IsValid() && Visualizer->GetWidgetLocation(Client, Widget) && Widget.Equals(Target->GetLocationAtSplinePoint(Key, ESplineCoordinateSpace::World), 0.01));
		if (!bControl)
		{
			TestEqual(TEXT("Plain click selects only one actor"), GEditor->GetSelectedActorCount(), 1);
			TestEqual(TEXT("Plain click selects only one component"), GEditor->GetSelectedComponentCount(), 1);
			TestTrue(TEXT("Only the new road component is selected"), GEditor->GetSelectedComponents()->IsSelected(Target));
			UCSRoadSplineComponent* Previous = Target == Spline ? Other : Spline;
			TestFalse(TEXT("Previous road actor is deselected"), GEditor->GetSelectedActors()->IsSelected(Previous->GetOwner()));
			World->SendAllEndOfFrameUpdates();
			FlushRenderingCommands();
			TestFalse(TEXT("Previous road render proxy no longer uses selected orange UI"), Previous->GetSceneProxy()->IsSelected());
		}
	};
	const TArray<FVector> OtherPorts = ACSRoadNetworkActor::LaneSnapPoints(Other);
	for (int32 Port : {0, 3, 1})
	{
		ClickSphere(Spline, Ports[Port], Keys[Port]);
		ClickSphere(Other, OtherPorts[Port], Keys[Port]);
	}
	ClickSphere(Other, Other->GetLocationAtSplinePoint(1, ESplineCoordinateSpace::World), 1);
	ClickSphere(Spline, Ports[0], 0, true);
	TestTrue(TEXT("Ctrl click preserves intentional multi-selection"), GEditor->GetSelectedActors()->IsSelected(Actor) && GEditor->GetSelectedActors()->IsSelected(OtherActor));
	ClickSphere(Other, OtherPorts[3], 2);
	for (int32 Point = 0; Point < Original.Num(); ++Point) TestTrue(TEXT("Selecting blue does not move geometry"), Spline->GetLocationAtSplinePoint(Point, ESplineCoordinateSpace::Local).Equals(Original[Point], 0.001));
	for (int32 Point = 0; Point < Original.Num(); ++Point) TestTrue(TEXT("Switching roads does not move geometry"), Other->GetLocationAtSplinePoint(Point, ESplineCoordinateSpace::Local).Equals(Original[Point], 0.001));
	GUnrealEd->ComponentVisManager.ClearActiveComponentVis();
	GEditor->SelectNone(true, true, false);
	Viewport->InvalidateHitProxy();
	Settings->bAllowSelectTranslucent = bOldSelectTranslucent;
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadSplineHitProxyLifetimeTest, "PCGPlugins.CSRoadNet.Splines.HitProxyLifetime", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadSplineHitProxyLifetimeTest::RunTest(const FString&)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	ACSRoadSplineActor* Roads[] = {World->SpawnActor<ACSRoadSplineActor>(), World->SpawnActor<ACSRoadSplineActor>()};
	FViewport* Viewport = GEditor->GetActiveViewport();
	if (!TestNotNull(TEXT("Editor viewport available"), Viewport)) return false;
	FEditorViewportClient* Client = static_cast<FEditorViewportClient*>(Viewport->GetClient());
	UTypedElementSelectionSet* Selection = Client->GetModeTools()->GetEditorSelectionSet();
	if (!TestNotNull(TEXT("Editor selection available"), Selection)) return false;
	GUnrealEd->ComponentVisManager.ClearActiveComponentVis();
	GEditor->SelectNone(true, true, false);
	struct FTrackedKeyProxy : HSplineKeyProxy
	{
		bool& bDestroyed;
		FTrackedKeyProxy(const USplineComponent* Spline, int32 Key, bool& Destroyed) : HSplineKeyProxy(Spline, Key), bDestroyed(Destroyed) {}
		virtual ~FTrackedKeyProxy() override { bDestroyed = true; }
	};
	for (int32 Step = 0; Step < 6; ++Step)
	{
		UCSRoadSplineComponent* Spline = Roads[Step % 2]->Spline;
		const int32 Key = Step % 2;
		FSceneViewFamilyContext Family(FSceneViewFamily::ConstructionValues(Viewport, World->Scene, Client->EngineShowFlags));
		FSceneView* View = Client->CalcSceneView(&Family);
		FViewportClick Click(View, Client, EKeys::LeftMouseButton, IE_Pressed, Viewport->GetSizeXY().X / 2, Viewport->GetSizeXY().Y / 2);
		bool bDestroyed = false, bInvalidated = false;
		// The cache owns the only reference at entry, as in FViewport::GetHitProxy.
		// A selection callback drops it while the custom click handler is still running.
		TRefCountPtr<FTrackedKeyProxy> CacheOwner = new FTrackedKeyProxy(Spline, Key, bDestroyed);
		HComponentVisProxy* ClickProxy = CacheOwner.GetReference();
		const FDelegateHandle Changed = Selection->OnChanged().AddLambda([&](const UTypedElementSelectionSet*)
		{
			if (!CacheOwner) return;
			bInvalidated = true;
			Viewport->InvalidateHitProxy();
			CacheOwner.SafeRelease();
			TestFalse(TEXT("Click retains proxy after the selection callback releases the cache"), bDestroyed);
		});
		const bool bHandled = GUnrealEd->ComponentVisManager.HandleClick(Client, ClickProxy, Click);
		Selection->OnChanged().Remove(Changed);
		TestTrue(TEXT("Selection invalidated the only external proxy owner during the click"), bInvalidated);
		TestTrue(TEXT("Click completed after proxy cache invalidation"), bHandled);
		TestTrue(TEXT("Proxy is released when the click finishes"), bDestroyed);
		const TSharedPtr<FSplineComponentVisualizer> Visualizer = StaticCastSharedPtr<FSplineComponentVisualizer>(GUnrealEd->ComponentVisManager.GetActiveComponentVis());
		TestTrue(TEXT("Correct spline and key selected"), Visualizer && Visualizer->GetEditedSplineComponent() == Spline && Visualizer->GetSelectedKeys().Num() == 1 && Visualizer->GetSelectedKeys().Contains(Key));
		if (Step % 2 == 1)
		{
			GEditor->UndoTransaction();
			GEditor->RedoTransaction();
		}
	}
	GUnrealEd->ComponentVisManager.ClearActiveComponentVis();
	GEditor->SelectNone(true, true, false);
	return true;
}
#endif
