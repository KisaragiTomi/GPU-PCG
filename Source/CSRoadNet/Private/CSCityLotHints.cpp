#include "CSCityLotHints.h"

#if WITH_EDITOR

#include "CSCityLotsGpu.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSGpuMeshTypes.h"
#include "CSMesh.h"
#include "CSRoadDecalInstances.h"
#include "CSRoadNet.h"
#include "CSRoadNetworkActor.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Editor.h"
#include "EditorViewportClient.h"
#include "Engine/Selection.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "GlobalShader.h"
#include "LevelEditorViewport.h"
#include "Materials/MaterialInterface.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "SEditorViewport.h"
#include "SceneView.h"
#include "ShaderParameterStruct.h"
#include <atomic>

// CSCityLotHints.usf: a thread a piece of the plots' current set, its box packed into the instance rows.
class FCSCityLotHintsWriteCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotHintsWriteCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotHintsWriteCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, HintDerived)
		SHADER_PARAMETER(uint32, HintNumPieces)
		SHADER_PARAMETER(uint32, HintCapacity)
		SHADER_PARAMETER(uint32, HintGroupsX)
		SHADER_PARAMETER(float, HintMinHeight)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, HintRows)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, HintCounter)
	END_SHADER_PARAMETER_STRUCT()

	// The editor's only: no cooked build draws the hints.
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5) && EnumHasAnyFlags(Parameters.Flags, EShaderPermutationFlags::HasEditorOnlyData);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotHintsWriteCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotHints.usf", "LotHintsWriteCS", SF_Compute);

namespace CSCity
{
struct FLotHints::FGpu
{
	// Made on the render thread (CSCityLotHints_Make) and read there by every write after it; the game thread reads them only right after the
	// wait that made them.
	TRefCountPtr<FRDGPooledBuffer> Rows;
	TRefCountPtr<FRDGPooledBuffer> Counter;
	uint32 Capacity = 0;
	// A write found more pieces than the rows hold: they were left out (told once on the game thread).
	std::atomic<bool> bShort { false };
};

FLotHints::FLotHints()
	: Gpu(MakeShared<FGpu, ESPMode::ThreadSafe>())
{
}

FLotHints::~FLotHints()
{
	if (!Gpu.IsValid()) return;
	// The rows let go on the render thread, behind every write that holds them.
	ENQUEUE_RENDER_COMMAND(CSCityLotHintsRelease)([Held = MoveTemp(Gpu)](FRHICommandListImmediate&) mutable
	{
		Held.Reset();
	});
}

bool LotHintsWorld(const UWorld* World)
{
	return GIsEditor && !IsRunningCommandlet() && World && World->WorldType == EWorldType::Editor;
}

bool LotHintCursorOf(const UWorld* World, bool bOrthographic, FLotHints::FView& View, FLotHintCursor& Out)
{
	Out = FLotHintCursor();
	if (!GEditor || !World || !FSlateApplication::IsInitialized()) return false;
	for (FLevelEditorViewportClient* Client : GEditor->GetLevelViewportClients())
	{
		if (!Client || !Client->Viewport || Client->GetWorld() != World) continue;
		if (!bOrthographic && !Client->IsPerspective()) continue;
		const TSharedPtr<SEditorViewport> Widget = Client->GetEditorViewportWidget();
		if (!Widget.IsValid() || !Widget->IsHovered()) continue;
		const FIntPoint Size = Client->Viewport->GetSizeXY();
		const FIntPoint Mouse(Client->Viewport->GetMouseX(), Client->Viewport->GetMouseY());
		if (Size.X <= 0 || Size.Y <= 0 || Mouse.X < 0 || Mouse.Y < 0 || Mouse.X >= Size.X || Mouse.Y >= Size.Y) continue;
		const FVector Location = Client->GetViewLocation();
		const FRotator Rotation = Client->GetViewRotation();
		const float Fov = Client->ViewFOV;
		const float OrthoZoom = Client->GetOrthoZoom();
		const bool bSame = View.Client == Client && View.Mouse == Mouse && View.Size == Size && View.Location == Location && View.Rotation == Rotation
			&& View.Fov == Fov && View.OrthoZoom == OrthoZoom && View.Cursor.bValid;
		if (!bSame)
		{
			// The viewport's scene view as it would draw now, and the cursor deprojected through it (FEditorViewportClient::
			// GetCursorWorldLocationFromMousePos, which keeps the view's camera to itself).
			FSceneViewFamilyContext Family(FSceneViewFamily::ConstructionValues(Client->Viewport, Client->GetScene(), Client->EngineShowFlags).SetRealtimeUpdate(Client->IsRealtime()));
			const FSceneView* SceneView = Client->CalcSceneView(&Family);
			if (!SceneView) continue;
			const FViewportCursorLocation Cursor(SceneView, Client, Mouse.X, Mouse.Y);
			View.Client = Client;
			View.Mouse = Mouse;
			View.Size = Size;
			View.Location = Location;
			View.Rotation = Rotation;
			View.Fov = Fov;
			View.OrthoZoom = OrthoZoom;
			View.Cursor.bValid = true;
			View.Cursor.Camera = SceneView->ViewMatrices.GetViewOrigin();
			View.Cursor.Origin = Cursor.GetOrigin();
			View.Cursor.Ray = Cursor.GetDirection();
		}
		Out = View.Cursor;
		return true;
	}
	return false;
}
}

namespace
{
using namespace CSCity;

// The most boxes a network's rows are made for: whole 4096s within what the component's cull dispatches in one row of groups (InstanceCull,
// a thread a row of its capacity, 64 a group, at most 65535 groups a dimension). A layout's pieces stay far below (Palmsland: ~180 k).
constexpr uint64 CSCityLotHints_MostBoxes = uint64(65535 * 64 / 4096) * 4096;
// The most pieces one write reads (a thread each, its groups in two dimensions): a bound on what comes from the plots' rows.
constexpr uint64 CSCityLotHints_MostPieces = uint64(1) << 24;

// The boxes the rows of a layout of Rows base rows are made for: every piece it can hold, in whole 4096s.
uint32 CSCityLotHints_Want(int32 Rows)
{
	if (Rows <= 0) return 0;
	return uint32(FMath::Min<uint64>(Align(uint64(Rows) * uint64(LotPieces), uint64(4096)), CSCityLotHints_MostBoxes));
}

UMaterialInterface* CSCityLotHints_Material(FLotHints& Hints, ECSCityLotHintBlend Blend)
{
	const int32 Which = Blend == ECSCityLotHintBlend::Translucent ? 1 : 0;
	if (UMaterialInterface* Held = Hints.Materials[Which].Get()) return Held;
	static const TCHAR* const Paths[2] = { TEXT("/PCGPlugins/CSRoadNet/Editor/M_CityLotHint.M_CityLotHint"), TEXT("/PCGPlugins/CSRoadNet/Editor/M_CityLotHintTranslucent.M_CityLotHintTranslucent") };
	UMaterialInterface* Material = LoadObject<UMaterialInterface>(nullptr, Paths[Which], nullptr, LOAD_NoWarn | LOAD_Quiet);
	Hints.Materials[Which] = Material;
	if (!Material && !Hints.bToldMaterial) UE_LOG(LogCSRoadNet, Warning, TEXT("Plot hints: %s is missing (Scripts/CS2Road/MakeLotHintMaterial.py makes it); no plot boxes are drawn."), Paths[Which]);
	Hints.bToldMaterial |= !Material;
	return Material;
}

// The unit box the rows carry onto each plot: [-0.5, 0.5]^2 x [0, 1], six faces of four corners, each face's UV 0..1 over it (its edges where a
// coordinate is 0 or 1: the materials draw them a constant number of pixels wide).
FCSGpuMeshCPUData CSCityLotHints_UnitBox(UMaterialInterface* Material)
{
	struct FFace
	{
		FVector3f Normal;
		FVector3f U;
		FVector3f V;
	};
	static const FFace Faces[6] = {
		{ FVector3f(1.0f, 0.0f, 0.0f), FVector3f(0.0f, 1.0f, 0.0f), FVector3f(0.0f, 0.0f, 1.0f) },
		{ FVector3f(-1.0f, 0.0f, 0.0f), FVector3f(0.0f, -1.0f, 0.0f), FVector3f(0.0f, 0.0f, 1.0f) },
		{ FVector3f(0.0f, 1.0f, 0.0f), FVector3f(-1.0f, 0.0f, 0.0f), FVector3f(0.0f, 0.0f, 1.0f) },
		{ FVector3f(0.0f, -1.0f, 0.0f), FVector3f(1.0f, 0.0f, 0.0f), FVector3f(0.0f, 0.0f, 1.0f) },
		{ FVector3f(0.0f, 0.0f, 1.0f), FVector3f(1.0f, 0.0f, 0.0f), FVector3f(0.0f, 1.0f, 0.0f) },
		{ FVector3f(0.0f, 0.0f, -1.0f), FVector3f(1.0f, 0.0f, 0.0f), FVector3f(0.0f, -1.0f, 0.0f) },
	};
	static const FVector2f Corners[4] = { FVector2f(0.0f, 0.0f), FVector2f(1.0f, 0.0f), FVector2f(1.0f, 1.0f), FVector2f(0.0f, 1.0f) };
	FCSGpuMeshCPUData Box;
	Box.SourceSpace = FCSGpuMeshCPUData::ESpace::ComponentLocal;
	Box.AttrLayout = FCSGpuMeshCPUData::EAttrLayout::PerVertex;
	const FVector3f Middle(0.0f, 0.0f, 0.5f);
	for (const FFace& Face : Faces)
	{
		const uint32 First = uint32(Box.Positions.Num());
		for (const FVector2f& UV : Corners)
		{
			Box.Positions.Add(Middle + Face.Normal * 0.5f + Face.U * (UV.X - 0.5f) + Face.V * (UV.Y - 0.5f));
			Box.Normals.Add(Face.Normal);
			Box.Tangents.Add(Face.U);
			Box.TexCoords().Add(UV);
			Box.Colors.Add(FVector4f(1.0f, 1.0f, 1.0f, 1.0f));
		}
		Box.Indices.Append({ First, First + 1u, First + 2u, First, First + 2u, First + 3u });
	}
	Box.Materials.Add(Material);
	return Box;
}

// The component's bounds: the plots' box (world xy, none yet: ten kilometres round the origin) about where it stands, a kilometre up and down.
FBox CSCityLotHints_Bounds(const FBox2D& Plots, const FVector2D& Origin)
{
	const FVector2D Min = Plots.bIsValid ? Plots.Min - Origin : FVector2D(-1000000.0);
	const FVector2D Max = Plots.bIsValid ? Plots.Max - Origin : FVector2D(1000000.0);
	return FBox(FVector(Min, -100000.0), FVector(Max, 100000.0));
}

// The component, made on the network itself: drawn in the editor only, never saved, copied (Ctrl+C/V, Ctrl+D), selected, outlined or undone,
// out of navigation, shadows, Lumen, distance fields (GPU-only instances must stay out of the last two), ray tracing and captures.
UCSGpuInstancedMeshComponent* CSCityLotHints_Make(ACSRoadNetworkActor& Network, const FVector2D& Origin, UMaterialInterface* Material)
{
	const FName Unique = MakeUniqueObjectName(&Network, UCSGpuInstancedMeshComponent::StaticClass(), FName(TEXT("LotHints")));
	UCSGpuInstancedMeshComponent* Component = NewObject<UCSGpuInstancedMeshComponent>(&Network, Unique, RF_Transient | RF_DuplicateTransient | RF_TextExportTransient);
	Component->SetupAttachment(Network.GetRootComponent());
	Component->SetUsingAbsoluteLocation(true);
	Component->SetUsingAbsoluteRotation(true);
	Component->SetUsingAbsoluteScale(true);
	Component->SetMobility(EComponentMobility::Movable);
	Component->SetCanEverAffectNavigation(false);
	Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Component->bSelectable = false;
	Component->CastShadow = false;
	Component->bCastDynamicShadow = false;
	Component->bAffectDynamicIndirectLighting = false;
	Component->bAffectDistanceFieldLighting = false;
	Component->bVisibleInRayTracing = false;
	Component->bVisibleInReflectionCaptures = false;
	Component->bVisibleInRealTimeSkyCaptures = false;
	Component->bHiddenInSceneCapture = true;
	Component->bReceivesDecals = false;
	Component->bIsEditorOnly = true;
	Component->SetHiddenInGame(true);
	Component->SetIsVisualizationComponent(true);
	Component->InstanceMaterial = Material;
	Component->SetWorldLocationAndRotation(FVector(Origin, 0.0), FQuat::Identity);
	Component->RegisterComponent();
	// No rows yet: the base mesh is only kept (no GPU mesh made until the rows come).
	Component->SetBaseMeshFromGpuData(CSCityLotHints_UnitBox(Material));
	return Component;
}

// Rows for Capacity boxes made on the render thread, their count zeroed (handed over before the first write, they draw nothing). Waits for it.
void CSCityLotHints_MakeRows(FLotHints& Hints, uint32 Capacity)
{
	ENQUEUE_RENDER_COMMAND(CSCityLotHintsRows)([Gpu = Hints.Gpu, Capacity](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBufferDesc RowsDesc = FRDGBufferDesc::CreateBufferDesc(sizeof(FVector4f), Capacity * uint32(CS_GPU_INSTANCED_ROW_FLOAT4S));
		RowsDesc.Usage |= EBufferUsageFlags::SourceCopy;
		FRDGBufferDesc CounterDesc = FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1);
		CounterDesc.Usage |= EBufferUsageFlags::SourceCopy;
		Gpu->Rows = AllocatePooledBuffer(RowsDesc, TEXT("CSCity.LotHintRows"));
		Gpu->Counter = AllocatePooledBuffer(CounterDesc, TEXT("CSCity.LotHintCounter"));
		Gpu->Capacity = Capacity;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCity.LotHintRows"));
		const FRDGBufferRef Counter = GraphBuilder.RegisterExternalBuffer(Gpu->Counter, TEXT("CSCity.LotHintCounter"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Counter, PF_R32_UINT)), 0u);
		GraphBuilder.SetBufferAccessFinal(Counter, ERHIAccess::SRVMask);
		GraphBuilder.Execute();
	});
	UCSMesh::CountedBlockingFlush();
	Hints.Capacity = Capacity;
}

// The boxes written again from the plots' current set as the render thread has it (render thread).
void CSCityLotHints_Write(FRHICommandListImmediate& RHICmdList, FLotHints::FGpu& Gpu, const FLotsCurrentSet& Set)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotHintsWrite);
	if (!Gpu.Rows.IsValid() || !Gpu.Counter.IsValid()) return;
	TRefCountPtr<FRDGPooledBuffer> Derived;
	uint32 Rows = 0;
	const bool bPlots = Set.Get(Derived, Rows) && Derived.IsValid() && Rows > 0;
	// The rows' pieces, no more than the buffer holds (7 rows a piece: what LotsDerive cleared and wrote) and a constant bound.
	const uint64 Held = bPlots ? uint64(Derived->Desc.NumElements) / 7 : 0;
	const uint64 Pieces = bPlots ? FMath::Min3<uint64>(uint64(Rows) * uint64(LotPieces), Held, CSCityLotHints_MostPieces) : 0;
	if (Pieces > Gpu.Capacity) Gpu.bShort.store(true, std::memory_order_relaxed);
	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCity.LotHints"));
	const FRDGBufferRef Counter = GraphBuilder.RegisterExternalBuffer(Gpu.Counter, TEXT("CSCity.LotHintCounter"));
	const FRDGBufferUAVRef CounterUAV = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Counter, PF_R32_UINT));
	AddClearUAVPass(GraphBuilder, CounterUAV, 0u);
	if (Pieces > 0)
	{
		const FRDGBufferRef Boxes = GraphBuilder.RegisterExternalBuffer(Gpu.Rows, TEXT("CSCity.LotHintRows"));
		const uint32 Groups = uint32(FMath::DivideAndRoundUp<uint64>(Pieces, 64));
		const uint32 GroupsX = FMath::Min<uint32>(Groups, 65535u);
		FCSCityLotHintsWriteCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotHintsWriteCS::FParameters>();
		Params->HintDerived = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Derived, TEXT("CSCityLots.Derived")));
		Params->HintNumPieces = uint32(Pieces);
		Params->HintCapacity = Gpu.Capacity;
		Params->HintGroupsX = GroupsX;
		Params->HintMinHeight = float(LotHintMinHeight);
		Params->HintRows = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Boxes, PF_A32B32G32R32F));
		Params->HintCounter = CounterUAV;
		const TShaderMapRef<FCSCityLotHintsWriteCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCity.LotHintsWrite (%u pieces)", uint32(Pieces)), Shader, Params,
			FIntVector(int32(GroupsX), int32(FMath::DivideAndRoundUp(Groups, GroupsX)), 1));
		GraphBuilder.SetBufferAccessFinal(Boxes, ERHIAccess::SRVMask);
	}
	GraphBuilder.SetBufferAccessFinal(Counter, ERHIAccess::SRVMask);
	GraphBuilder.Execute();
}

// The component at the plots' frame's origin (absolute); moved, the rows written behind it are drawn about the new place.
void CSCityLotHints_Place(UCSGpuInstancedMeshComponent* Component, FLotHints& Hints, const FVector2D& Origin)
{
	Hints.Origin = Origin;
	if (!Component) return;
	const FVector Where(Origin, 0.0);
	if (!Component->GetComponentLocation().Equals(Where, 0.01) || !Component->GetComponentQuat().Equals(FQuat::Identity, 1e-6)) Component->SetWorldLocationAndRotation(Where, FQuat::Identity);
}

// The rows handed to the component (made the first time). Its first rows, or rows of another capacity, rebuild its GPU mesh: the hints' wait.
void CSCityLotHints_HandOver(ACSRoadNetworkActor& Network, TObjectPtr<UCSGpuInstancedMeshComponent>& Component, FLotHints& Hints, UMaterialInterface* Material, const FBox2D& Plots)
{
	if (!Hints.Gpu->Rows.IsValid() || !Hints.Gpu->Counter.IsValid()) return;
	if (!Component || !IsValid(Component)) Component = CSCityLotHints_Make(Network, Hints.Origin, Material);
	FCSGpuInstanceSourceGPU Source;
	Source.PackedInstances = Hints.Gpu->Rows;
	Source.Counter = Hints.Gpu->Counter;
	Source.Capacity = Hints.Capacity;
	Source.LocalBounds = CSCityLotHints_Bounds(Plots, Hints.Origin);
	// The classic path reads the rows every frame: no change notices to promise.
	Source.bNotifiesChanges = false;
	Component->SetInstanceSourceGPU(Source);
	Hints.Bounds = Source.LocalBounds;
	Hints.Handovers++;
}

// Whether the network, or an actor under it (a road), is selected.
bool CSCityLotHints_Selected(const ACSRoadNetworkActor& Network)
{
	if (Network.IsSelected()) return true;
	if (!GEditor) return false;
	for (FSelectionIterator It(GEditor->GetSelectedActorIterator()); It; ++It)
	{
		for (const AActor* Actor = Cast<AActor>(*It); Actor; Actor = Actor->GetAttachParentActor()) if (Actor == &Network) return true;
	}
	return false;
}

// The cursor and the settings into the component's custom primitive data, only when they changed.
void CSCityLotHints_WriteCursor(const ACSRoadNetworkActor& Network, const FCSCityLotHintSettings& Settings, UCSGpuInstancedMeshComponent& Component, FLotHints& Hints)
{
	FLotHintCursor Cursor;
	if (Hints.TestCursor.IsSet()) Cursor = Hints.TestCursor.GetValue();
	else LotHintCursorOf(Network.GetWorld(), Settings.bOrthographic, Hints.View, Cursor);
	const bool bShown = Cursor.bValid && (!Settings.bOnlySelected || CSCityLotHints_Selected(Network));
	float Values[LotHintData::Count] = {};
	if (bShown)
	{
		for (int32 Axis = 0; Axis < 3; Axis++)
		{
			Values[LotHintData::Camera + Axis] = float(Cursor.Camera[Axis]);
			Values[LotHintData::Ray + Axis] = float(Cursor.Ray[Axis]);
			Values[LotHintData::Origin + Axis] = float(Cursor.Origin[Axis]);
		}
		Values[LotHintData::Radius] = FMath::Max(Settings.Radius, 0.01f) * 100.0f;
	}
	Values[LotHintData::Fade] = FMath::Max(Settings.Fade, 0.01f) * 100.0f;
	Values[LotHintData::EdgeWidth] = FMath::Max(Settings.EdgeWidth, 0.0f);
	Values[LotHintData::Color + 0] = Settings.Color.R;
	Values[LotHintData::Color + 1] = Settings.Color.G;
	Values[LotHintData::Color + 2] = Settings.Color.B;
	Values[LotHintData::FaceOpacity] = FMath::Clamp(Settings.FaceOpacity, 0.0f, 1.0f);
	Values[LotHintData::EdgeOpacity] = FMath::Clamp(Settings.EdgeOpacity, 0.0f, 1.0f);
	if (Hints.bWritten && FMemory::Memcmp(Values, Hints.Written, sizeof(Values)) == 0) return;
	Component.SetCustomPrimitiveDataFloatArray(0, TConstArrayView<float>(Values, LotHintData::Count));
	FMemory::Memcpy(Hints.Written, Values, sizeof(Values));
	Hints.bWritten = true;
	Hints.CursorWrites++;
}

// Whether a network shows hints now: switched on, batch buildings with plots on the GPU, an editor world.
bool CSCityLotHints_Wanted(const ACSRoadNetworkActor& Network, const FLotsGpu* Lots)
{
	return Lots && Network.LotHints.bShow && Network.bBatchBuildings && !Network.IsTemplate() && Network.GetRootComponent() && LotHintsWorld(Network.GetWorld());
}

// The component gone without a wait (its proxy first, its GPU mesh to the render thread after it), and the hints' state (its rows let go on the
// render thread).
void CSCityLotHints_Drop(TObjectPtr<UCSGpuInstancedMeshComponent>& Component, TSharedPtr<FLotHints>& State)
{
	if (Component && IsValid(Component)) CSRoad::DestroyDecalComponent(Component);
	Component = nullptr;
	State.Reset();
}
}

void ACSRoadNetworkActor::UpdateLotHints(const CSCity::FLotsGpu* Plots)
{
	// Not wanted: TickLotHints lets them go. Wanted and none yet: made here, at the landing (a build that waits, Rebuild, lands its layout
	// before any tick: its hints are fitted then, not in the editor's next frame).
	if (!CSCityLotHints_Wanted(*this, Plots)) return;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_UpdateLotHints);
	if (!LotHintState.IsValid()) LotHintState = MakeShared<CSCity::FLotHints>();
	CSCity::FLotHints& Hints = *LotHintState;
	// Moved before the rows of a new frame are written: render commands keep their order, so no frame draws the new rows at the old place.
	CSCityLotHints_Place(LotHintComponent, Hints, Plots->GetFrame().Origin);
	if (Plots->BaseSerial() != Hints.FittedFor)
	{
		// A whole layout's first landing (or the hints come on): rows for every piece its rows can hold (fixed for its life), made and handed
		// to the component now when what is held is too few or more than twice too many (or there is no component yet). The hints' only wait;
		// a drag or a stroke lands on the layout they were fitted to and never comes here.
		Hints.FittedFor = Plots->BaseSerial();
		const uint32 Want = CSCityLotHints_Want(Plots->NumRows());
		const bool bNewRows = Want > 0 && (Hints.Capacity == 0 || Want > Hints.Capacity || uint64(Want) * 2 < uint64(Hints.Capacity));
		UMaterialInterface* Material = bNewRows || !LotHintComponent ? CSCityLotHints_Material(Hints, LotHints.Blend) : nullptr;
		if (Material && bNewRows) CSCityLotHints_MakeRows(Hints, Want);
		if (Material && Hints.Capacity > 0) CSCityLotHints_HandOver(*this, LotHintComponent, Hints, Material, Plots->BaseWorldBounds());
	}
	if (Hints.Capacity == 0) return;
	ENQUEUE_RENDER_COMMAND(CSCityLotHints)([Gpu = Hints.Gpu, Set = Plots->CurrentSet()](FRHICommandListImmediate& RHICmdList)
	{
		CSCityLotHints_Write(RHICmdList, *Gpu, Set);
	});
}

void ACSRoadNetworkActor::TickLotHints(const CSCity::FLotsGpu* Plots)
{
	if (!CSCityLotHints_Wanted(*this, Plots))
	{
		CSCityLotHints_Drop(LotHintComponent, LotHintState);
		return;
	}
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_TickLotHints);
	// The hints came on with plots standing: fitted to them now (the wait a whole layout's landing has) and written.
	if (!LotHintState.IsValid()) UpdateLotHints(Plots);
	if (!LotHintState.IsValid()) return;
	CSCity::FLotHints& Hints = *LotHintState;
	UCSGpuInstancedMeshComponent* Component = LotHintComponent;
	if (!Component) return;
	// The plots' box once their layout has landed (the bounds alone: no wait), the blend asked for (the proxy made again: no wait).
	const FBox Bounds = CSCityLotHints_Bounds(Plots->BaseWorldBounds(), Hints.Origin);
	if (!Bounds.Equals(Hints.Bounds))
	{
		FCSGpuInstanceSourceGPU Source = Component->GetInstanceSourceGPU();
		Source.LocalBounds = Bounds;
		if (Source.IsValid()) Component->SetInstanceSourceGPU(Source);
		Hints.Bounds = Bounds;
	}
	UMaterialInterface* Material = CSCityLotHints_Material(Hints, LotHints.Blend);
	if (Material && Component->InstanceMaterial != Material) Component->SetInstanceMaterial(Material);
	if (Hints.Gpu->bShort.load(std::memory_order_relaxed) && !Hints.bToldShort)
	{
		Hints.bToldShort = true;
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: plot hints: more plots than the rows made for their layout (%u boxes); some boxes are left out until the next whole layout"), *GetName(), Hints.Capacity);
	}
	CSCityLotHints_WriteCursor(*this, LotHints, *Component, Hints);
}

UCSGpuInstancedMeshComponent* ACSRoadNetworkActor::LotHintsForTest() const
{
	return LotHintComponent;
}

void ACSRoadNetworkActor::SetLotHintCursorForTest(bool bValid, const FVector& Camera, const FVector& Ray)
{
	if (!LotHintState.IsValid()) return;
	if (!bValid)
	{
		LotHintState->TestCursor.Reset();
		return;
	}
	CSCity::FLotHintCursor Cursor;
	Cursor.bValid = true;
	Cursor.Camera = Camera;
	Cursor.Origin = Camera;
	Cursor.Ray = Ray.GetSafeNormal();
	LotHintState->TestCursor = Cursor;
}

int32 ACSRoadNetworkActor::LotHintCursorWritesForTest() const
{
	return LotHintState.IsValid() ? LotHintState->CursorWrites : 0;
}

int32 ACSRoadNetworkActor::LotHintHandoversForTest() const
{
	return LotHintState.IsValid() ? LotHintState->Handovers : 0;
}

int32 ACSRoadNetworkActor::LotHintCapacityForTest() const
{
	return LotHintState.IsValid() ? int32(LotHintState->Capacity) : 0;
}

#endif
