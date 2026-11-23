#include "CSRoadSplineVisualization.h"

#if WITH_EDITOR
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "DynamicMeshBuilder.h"
#include "EditorModeManager.h"
#include "EditorViewportClient.h"
#include "Elements/Framework/TypedElementSelectionSet.h"
#include "Engine/Engine.h"
#include "Engine/Level.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "LevelEditor.h"
#include "LocalVertexFactory.h"
#include "Materials/Material.h"
#include "Materials/MaterialRenderProxy.h"
#include "Modules/ModuleManager.h"
#include "PrimitiveSceneProxy.h"
#include "SceneManagement.h"
#include "SceneInterface.h"
#include "SceneView.h"
#include "ScopedTransaction.h"
#include "Settings/LevelEditorViewportSettings.h"
#include "SplineComponentVisualizer.h"
#include "StaticMeshResources.h"
#include "ToolContextInterfaces.h"
#include "Tools/EdModeInteractiveToolsContext.h"
#include "UObject/StrongObjectPtr.h"

namespace CSRoadSplineUI
{
constexpr double TubeRadius = 14.0;
constexpr double PointRadius = 45.0;
constexpr double SnapRadius = 32.0;
constexpr int32 Sides = 12;
const FLinearColor CurveColor(0.55f, 0.65f, 0.74f);
const FLinearColor PointColor(0.85f, 0.92f, 1.0f);
const FLinearColor SelectedColor(1.0f, 0.5f, 0.04f);
const FLinearColor SnapColor(0.015f, 0.3f, 1.0f);

UMaterial* OverlayMaterial()
{
	// A saved editor-only, unlit vertex-color material: opaque-looking translucent spheres,
	// with depth testing disabled. This also avoids the editor's occluded/dithered gizmo fade.
	static TStrongObjectPtr<UMaterial> Material(LoadObject<UMaterial>(nullptr, TEXT("/PCGPlugins/CSRoadNet/Editor/M_RoadSplineOverlay.M_RoadSplineOverlay")));
	return Material.IsValid() ? Material.Get() : GEngine->VertexColorMaterial.Get();
}

// USplineComponent advertises its native line material. The renderer must instead
// track this material's translucency/shader updates for our persistent meshes.
void GetUsedMaterials(TArray<UMaterialInterface*>& Materials) { Materials.Add(OverlayMaterial()); }

template<typename T>
struct TSelectableProxy : T
{
	using T::T;
	virtual bool AlwaysAllowsTranslucentPrimitives() const override { return true; }
};

struct FGeometry
{
	TArray<FDynamicMeshVertex> Vertices;
	TArray<uint32> Indices;

	void Vertex(const FVector& Position, const FVector& Normal, const FLinearColor& Color)
	{
		FDynamicMeshVertex V;
		V.Position = FVector3f(Position);
		V.TextureCoordinate[0] = FVector2f::ZeroVector;
		FVector X, Y;
		Normal.FindBestAxisVectors(X, Y);
		V.SetTangents(FVector3f(X), FVector3f(Y), FVector3f(Normal));
		// Fixed soft studio lighting makes the round surface readable even in an unlit viewport.
		const float Light = 0.42f + 0.58f * FMath::Max(0.0, Normal.Dot(FVector(-0.35, -0.45, 0.82).GetSafeNormal()));
		V.Color = (Color * Light).ToFColor(false);
		V.Color.A = 255;
		Vertices.Add(V);
	}

	void Quad(int32 A, int32 B, int32 C, int32 D)
	{
		// Match Unreal's clockwise front faces, so the lit exterior is visible.
		Indices.Append({uint32(A), uint32(C), uint32(B), uint32(A), uint32(D), uint32(C)});
	}

	void Sphere(const FVector& Center, double Radius, const FLinearColor& Color)
	{
		constexpr int32 Rings = 8;
		const int32 Base = Vertices.Num();
		for (int32 Ring = 0; Ring <= Rings; ++Ring)
		{
			const double Phi = PI * Ring / Rings;
			for (int32 Side = 0; Side < Sides; ++Side)
			{
				const double Theta = 2.0 * PI * Side / Sides;
				const FVector Normal(FMath::Sin(Phi) * FMath::Cos(Theta), FMath::Sin(Phi) * FMath::Sin(Theta), FMath::Cos(Phi));
				Vertex(Center + Radius * Normal, Normal, Color);
			}
		}
		for (int32 Ring = 0; Ring < Rings; ++Ring) for (int32 Side = 0; Side < Sides; ++Side)
		{
			const int32 A = Base + Ring * Sides + Side, B = Base + Ring * Sides + (Side + 1) % Sides;
			Quad(A, A + Sides, B + Sides, B);
		}
	}

	void Tube(const TArray<FVector>& Centers, double Radius, const FLinearColor& Color)
	{
		if (Centers.Num() < 2) return;
		const int32 Base = Vertices.Num();
		FVector Right = FVector::ZeroVector;
		for (int32 Ring = 0; Ring < Centers.Num(); ++Ring)
		{
			const FVector Forward = (Centers[FMath::Min(Ring + 1, Centers.Num() - 1)] - Centers[FMath::Max(Ring - 1, 0)]).GetSafeNormal(UE_SMALL_NUMBER, FVector::ForwardVector);
			// Parallel transport prevents the tube's frame flipping on a vertical bend.
			Right = (Right - Forward * Right.Dot(Forward)).GetSafeNormal();
			FVector Up;
			if (Right.IsNearlyZero()) Forward.FindBestAxisVectors(Right, Up);
			Up = Forward.Cross(Right).GetSafeNormal();
			for (int32 Side = 0; Side < Sides; ++Side)
			{
				const double Angle = 2.0 * PI * Side / Sides;
				const FVector Normal = Right * FMath::Cos(Angle) + Up * FMath::Sin(Angle);
				Vertex(Centers[Ring] + Radius * Normal, Normal, Color);
			}
			if (Ring == 0) continue;
			for (int32 Side = 0; Side < Sides; ++Side)
			{
				const int32 A = Base + (Ring - 1) * Sides + Side, B = Base + (Ring - 1) * Sides + (Side + 1) % Sides;
				Quad(A, B, B + Sides, A + Sides);
			}
		}
	}

	void Segment(const UCSRoadSplineComponent* Spline, int32 Index, double Radius, const FLinearColor& Color)
	{
		const auto& Curve = Spline->GetSplinePointsPosition();
		const auto& Start = Curve.Points[Index];
		const float EndKey = Curve.Points.IsValidIndex(Index + 1) ? Curve.Points[Index + 1].InVal : Start.InVal + Curve.LoopKeyOffset;
		const FVector End = Spline->GetLocationAtSplineInputKey(EndKey, ESplineCoordinateSpace::Local);
		TArray<FVector> Centers;
		// Constant keys are a discontinuity, so show separated short tubes, not a false smooth bend.
		if (Start.InterpMode == CIM_Constant)
		{
			for (int32 Step = 0; Step < 16; Step += 2) Tube({FMath::Lerp(Start.OutVal, End, Step / 16.0), FMath::Lerp(Start.OutVal, End, (Step + 1) / 16.0)}, Radius, Color);
			return;
		}
		const int32 Steps = Start.InterpMode == CIM_Linear ? 1 : 32;
		for (int32 Step = 0; Step <= Steps; ++Step) Centers.Add(Spline->GetLocationAtSplineInputKey(FMath::Lerp(Start.InVal, EndKey, float(Step) / Steps), ESplineCoordinateSpace::Local));
		Tube(Centers, Radius, Color);
	}

	void Draw(FPrimitiveDrawInterface* PDI, const FSceneView* View, const FTransform& Transform, HHitProxy* HitProxy = nullptr)
	{
		if (Indices.IsEmpty()) return;
		PDI->SetHitProxy(HitProxy);
		FDynamicMeshBuilder Builder(View->GetFeatureLevel());
		Builder.AddVertices(Vertices);
		Builder.AddTriangles(Indices);
		Builder.Draw(PDI, Transform.ToMatrixWithScale(), OverlayMaterial()->GetRenderProxy(), SDPG_Foreground, false, false, HitProxy ? HitProxy->Id : FHitProxyId());
		PDI->SetHitProxy(nullptr);
	}
};

void DrawSnapSpheres(const UCSRoadSplineComponent* Spline, const FSceneView* View, FPrimitiveDrawInterface* PDI)
{
	TArray<int32> PointIndices;
	const TArray<FVector> Ports = ACSRoadNetworkActor::LaneSnapPoints(Spline, &PointIndices);
	const FTransform& Transform = Spline->GetComponentTransform();
	for (int32 Port = 0; Port < Ports.Num(); ++Port)
	{
		FGeometry Ball;
		Ball.Sphere(Transform.InverseTransformPosition(Ports[Port]), SnapRadius, SnapColor);
		Ball.Draw(PDI, View, Transform, !Spline->bModifiedByConstructionScript ? new TSelectableProxy<HSplineKeyProxy>(Spline, PointIndices[Port]) : nullptr);
	}
}

TWeakObjectPtr<UModeManagerInteractiveToolsContext> PickingContext;
FDelegateHandle PickingHandle;
FDelegateHandle LevelEditorCreatedHandle;

void DrawSnapHitProxies(IToolsContextRenderAPI* RenderAPI)
{
	FPrimitiveDrawInterface* PDI = RenderAPI->GetPrimitiveDrawInterface();
	const FSceneView* View = RenderAPI->GetSceneView();
	if (!PDI || !PDI->IsHitTesting() || !View || View->bIsGameView || !View->Family->Scene) return;
	UWorld* World = View->Family->Scene->GetWorld();
	if (!World || World->IsGameWorld()) return;
	// Persistent scene meshes use the world's depth-tested picking pass. Submit only
	// blue spheres to foreground picking so a visible port can also be clicked
	// through a road/building, before its actor has been selected.
	for (TActorIterator<ACSRoadSplineActor> It(World); It; ++It)
	{
		const UCSRoadSplineComponent* Spline = It->Spline;
		if (!Spline || !Spline->IsVisible() || Spline->bModifiedByConstructionScript || It->IsHiddenEd() || !It->IsEditable() || !It->GetLevel()->bIsVisible) continue;
		const FBoxSphereBounds Bounds = Spline->Bounds;
		if (!View->ViewFrustum.IntersectBox(Bounds.Origin, Bounds.BoxExtent)) continue;
		DrawSnapSpheres(Spline, View, PDI);
	}
}

void RegisterPicking()
{
	if (PickingHandle.IsValid() || IsRunningCommandlet()) return;
	FLevelEditorModule& LevelEditor = FModuleManager::LoadModuleChecked<FLevelEditorModule>(TEXT("LevelEditor"));
	if (!LevelEditor.GetFirstLevelEditor().IsValid())
	{
		// PostEngineInit runs before the level editor owns its mode tools in UE 5.7.
		if (!LevelEditorCreatedHandle.IsValid()) LevelEditorCreatedHandle = LevelEditor.OnLevelEditorCreated().AddLambda([](TSharedPtr<ILevelEditor>) { RegisterPicking(); });
		return;
	}
	LevelEditor.OnLevelEditorCreated().Remove(LevelEditorCreatedHandle);
	LevelEditorCreatedHandle.Reset();
	PickingContext = GLevelEditorModeTools().GetInteractiveToolsContext();
	if (PickingContext.IsValid()) PickingHandle = PickingContext->OnRender.AddStatic(&DrawSnapHitProxies);
}

void UnregisterPicking()
{
	if (FLevelEditorModule* LevelEditor = FModuleManager::GetModulePtr<FLevelEditorModule>(TEXT("LevelEditor"))) LevelEditor->OnLevelEditorCreated().Remove(LevelEditorCreatedHandle);
	LevelEditorCreatedHandle.Reset();
	if (PickingContext.IsValid()) PickingContext->OnRender.Remove(PickingHandle);
	PickingContext.Reset();
	PickingHandle.Reset();
}

class FOverlaySceneProxy final : public FPrimitiveSceneProxy
{
	FLocalVertexFactory VertexFactory;
	FStaticMeshVertexBuffers VertexBuffers;
	FDynamicMeshIndexBuffer32 IndexBuffer;
	const FMaterialRenderProxy* Material;
	FMaterialRelevance MaterialRelevance;
	int32 SnapFirstIndex = 0;
	bool bDrawCurve;

public:
	explicit FOverlaySceneProxy(UCSRoadSplineComponent* Spline)
		: FPrimitiveSceneProxy(Spline), VertexFactory(GetScene().GetFeatureLevel(), "CSRoadSplineUI"), Material(OverlayMaterial()->GetRenderProxy()), MaterialRelevance(OverlayMaterial()->GetRelevance_Concurrent(GetScene().GetFeatureLevel())), bDrawCurve(Spline->bDrawDebug)
	{
		bWillEverBeLit = false;
		FGeometry Geometry;
		for (int32 Segment = 0; Segment < Spline->GetNumberOfSplineSegments(); ++Segment) Geometry.Segment(Spline, Segment, TubeRadius, CurveColor);
		for (int32 Point = 0; Point < Spline->GetNumberOfSplinePoints(); ++Point) Geometry.Sphere(Spline->GetLocationAtSplinePoint(Point, ESplineCoordinateSpace::Local), PointRadius, PointColor);
		SnapFirstIndex = Geometry.Indices.Num();
		for (const FVector& Point : ACSRoadNetworkActor::LaneSnapPoints(Spline)) Geometry.Sphere(Spline->GetComponentTransform().InverseTransformPosition(Point), SnapRadius, SnapColor);
		IndexBuffer.Indices = MoveTemp(Geometry.Indices);
		VertexBuffers.InitFromDynamicVertex(&VertexFactory, Geometry.Vertices);
		BeginInitResource(&IndexBuffer);
	}

	virtual ~FOverlaySceneProxy() override
	{
		VertexBuffers.PositionVertexBuffer.ReleaseResource();
		VertexBuffers.StaticMeshVertexBuffer.ReleaseResource();
		VertexBuffers.ColorVertexBuffer.ReleaseResource();
		VertexFactory.ReleaseResource();
		IndexBuffer.ReleaseResource();
	}

	virtual SIZE_T GetTypeHash() const override
	{
		static size_t Unique;
		return reinterpret_cast<SIZE_T>(&Unique);
	}
	virtual bool CanBeOccluded() const override { return false; }
	virtual uint32 GetMemoryFootprint() const override { return sizeof(*this) + GetAllocatedSize() + IndexBuffer.Indices.GetAllocatedSize(); }
	virtual FPrimitiveViewRelevance GetViewRelevance(const FSceneView* View) const override
	{
		FPrimitiveViewRelevance Result;
		MaterialRelevance.SetPrimitiveViewRelevance(Result);
		// The road editor's ports are always on; the engine's optional debug-spline show flag
		// must not hide them on unselected roads.
		Result.bDrawRelevance = IsShown(View) && !View->bIsGameView;
		Result.bDynamicRelevance = true;
		// Use the depth-disabled translucent pass; no scene occlusion, shadows or lighting dependency.
		Result.bRenderInMainPass = true;
		return Result;
	}
	virtual void GetDynamicMeshElements(const TArray<const FSceneView*>& Views, const FSceneViewFamily&, uint32 VisibilityMap, FMeshElementCollector& Collector) const override
	{
		const int32 First = !IsSelected() && bDrawCurve ? 0 : SnapFirstIndex;
		if (First == IndexBuffer.Indices.Num()) return;
		for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ++ViewIndex)
		{
			if (!(VisibilityMap & (1u << ViewIndex))) continue;
			FMeshBatch& Mesh = Collector.AllocateMesh();
			Mesh.VertexFactory = &VertexFactory;
			Mesh.MaterialRenderProxy = Material;
			Mesh.Type = PT_TriangleList;
			Mesh.DepthPriorityGroup = SDPG_World;
			Mesh.ReverseCulling = IsLocalToWorldDeterminantNegative();
			Mesh.bCanApplyViewModeOverrides = false;
			Mesh.bUseSelectionOutline = false;
			Mesh.CastShadow = false;
			FMeshBatchElement& Element = Mesh.Elements[0];
			Element.IndexBuffer = &IndexBuffer;
			Element.FirstIndex = First;
			Element.NumPrimitives = (IndexBuffer.Indices.Num() - First) / 3;
			Element.MinVertexIndex = 0;
			Element.MaxVertexIndex = VertexBuffers.PositionVertexBuffer.GetNumVertices() - 1;
			FDynamicPrimitiveUniformBuffer& Uniform = Collector.AllocateOneFrameResource<FDynamicPrimitiveUniformBuffer>();
			Uniform.Set(Collector.GetRHICommandList(), GetLocalToWorld(), GetLocalToWorld(), GetBounds(), GetLocalBounds(), false, false, false);
			Element.PrimitiveUniformBufferResource = &Uniform.UniformBuffer;
			Collector.AddMesh(ViewIndex, Mesh);
		}
	}
};

class FVisualizer final : public FSplineComponentVisualizer
{
public:
	virtual bool ShouldAutoSelectElementOnHandleClick() const override { return true; }
	virtual bool VisProxyHandleClick(FEditorViewportClient* ViewportClient, HComponentVisProxy* Proxy, const FViewportClick& Click) override
	{
		// Selection callbacks invalidate the viewport's hit-proxy map. Keep this click
		// alive until the native visualizer has finished reading its key/segment data.
		const TRefCountPtr<HComponentVisProxy> KeepProxy(Proxy);
		const UCSRoadSplineComponent* Spline = Proxy ? Cast<UCSRoadSplineComponent>(Proxy->Component.Get()) : nullptr;
		const bool bReplaceSelection = Click.GetKey() == EKeys::LeftMouseButton && !Click.IsControlDown() && !Click.IsShiftDown() && !Click.IsAltDown();
		if (Spline && !Spline->bModifiedByConstructionScript && bReplaceSelection && ViewportClient && ViewportClient->GetModeTools())
		{
			if (UTypedElementSelectionSet* Selection = ViewportClient->GetModeTools()->GetEditorSelectionSet())
			{
				// The component visualizer manager only adds the clicked component. Replace
				// the editor selection first, otherwise every previously clicked road stays orange.
				// Notify before the native point click so selection callbacks cannot clear its new key.
				const FScopedTransaction Transaction(NSLOCTEXT("CSRoadSplineUI", "SelectRoadSpline", "Select Road Spline"));
				Selection->Modify();
				Selection->SetSelection(TArray<FTypedElementHandle>{Proxy->GetElementHandle()}, FTypedElementSelectionOptions());
				Selection->NotifyPendingChanges();
				return FSplineComponentVisualizer::VisProxyHandleClick(ViewportClient, Proxy, Click);
			}
		}
		return FSplineComponentVisualizer::VisProxyHandleClick(ViewportClient, Proxy, Click);
	}
	virtual void DrawVisualization(const UActorComponent* Component, const FSceneView* View, FPrimitiveDrawInterface* PDI) override
	{
		const UCSRoadSplineComponent* Spline = Cast<UCSRoadSplineComponent>(Component);
		if (!Spline || !Spline->IsVisible() || View->bIsGameView) return;
		const bool bEditable = !Spline->bModifiedByConstructionScript;
		const bool bEdited = Spline == GetEditedSplineComponent();
		const FTransform& Transform = Spline->GetComponentTransform();
		const FLinearColor NormalColor = bEditable ? PointColor : FLinearColor(0.8f, 0.1f, 0.7f);
		// Keep native hit proxies and all of FSplineComponentVisualizer's editing/undo behavior.
		if (bEdited) for (int32 Key : TSet<int32>(GetSelectedKeys()))
		{
			if (Key < 0 || Key >= Spline->GetNumberOfSplinePoints())
			{
				ChangeSelectionState(Key, true);
				continue;
			}
			if (!Spline->GetSplinePointsPosition().Points[Key].IsCurveKey()) continue;
			const FVector Center = Spline->GetLocationAtSplinePoint(Key, ESplineCoordinateSpace::Local);
			const float Scale = GetDefault<ULevelEditorViewportSettings>()->SplineTangentScale;
			for (bool bArrive : {true, false})
			{
				const FVector End = Center + (bArrive ? -Spline->GetArriveTangentAtSplinePoint(Key, ESplineCoordinateSpace::Local) : Spline->GetLeaveTangentAtSplinePoint(Key, ESplineCoordinateSpace::Local)) * Scale;
				FGeometry Handle;
				Handle.Tube({Center, End}, TubeRadius * 0.4, SelectedColor);
				Handle.Draw(PDI, View, Transform);
				FGeometry Ball;
				Ball.Sphere(End, PointRadius * 0.7, SelectedColor);
				Ball.Draw(PDI, View, Transform, bEditable ? new TSelectableProxy<HSplineTangentHandleProxy>(Spline, Key, bArrive) : nullptr);
			}
		}
		for (int32 Segment = 0; Segment < Spline->GetNumberOfSplineSegments(); ++Segment)
		{
			FGeometry Tube;
			Tube.Segment(Spline, Segment, TubeRadius, SelectedColor);
			Tube.Draw(PDI, View, Transform, bEditable ? new TSelectableProxy<HSplineSegmentProxy>(Spline, Segment) : nullptr);
		}
		for (int32 Point = 0; Point < Spline->GetNumberOfSplinePoints(); ++Point)
		{
			FGeometry Ball;
			Ball.Sphere(Spline->GetLocationAtSplinePoint(Point, ESplineCoordinateSpace::Local), PointRadius, bEdited && GetSelectedKeys().Contains(Point) ? SelectedColor : NormalColor);
			Ball.Draw(PDI, View, Transform, bEditable ? new TSelectableProxy<HSplineKeyProxy>(Spline, Point) : nullptr);
		}
		// A blue port selects the same native spline key as its white control sphere.
		// Draw it last so one-lane ports remain visible when the two spheres coincide.
		DrawSnapSpheres(Spline, View, PDI);
	}
};

FPrimitiveSceneProxy* CreateSceneProxy(UCSRoadSplineComponent* Spline)
{
	if (!Spline->GetWorld() || Spline->GetWorld()->IsGameWorld() || Spline->GetNumberOfSplinePoints() == 0) return nullptr;
	return new FOverlaySceneProxy(Spline);
}

TSharedPtr<FComponentVisualizer> MakeVisualizer() { return MakeShared<FVisualizer>(); }

FBoxSphereBounds CalcBounds(const UCSRoadSplineComponent* Spline, const FTransform& LocalToWorld)
{
	FBox Box = Spline->USplineComponent::CalcBounds(LocalToWorld).GetBox();
	if (Spline->IsTemplate() || !Spline->GetWorld() || Spline->GetWorld()->IsGameWorld()) return FBoxSphereBounds(Box);
	const FTransform& Current = Spline->GetComponentTransform();
	for (const FVector& Point : ACSRoadNetworkActor::LaneSnapPoints(Spline)) Box += LocalToWorld.TransformPosition(Current.InverseTransformPosition(Point));
	return FBoxSphereBounds(Box.ExpandBy(PointRadius * LocalToWorld.GetMaximumAxisScale()));
}
}
#endif
