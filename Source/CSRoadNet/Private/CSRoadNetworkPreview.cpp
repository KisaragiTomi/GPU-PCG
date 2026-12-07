#include "CSRoadNetworkActor.h"

#include "CSRoadBridgePiers.h"
#include "CSRoadCurves.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNet.h"
#include "CSRoadNetworkContent.h"
#include "CSRoadNetworkFile.h"
#include "CSRoadNetworkPreview.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSGpuInstancedNaniteComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

// CityEditGpu C4: the traffic's game-thread cost, logged as the CPU version's measuring copy logs it (Saved/CityEditGpu_Wave3/C/OldCpuTiming).
static TAutoConsoleVariable<int32> CVarCSRoadTrafficLog(TEXT("CSRoad.Traffic.Log"), 0,
	TEXT("1: each road network logs its traffic's game-thread time once a second (ms a frame, frames, steps, cars)."));

namespace
{
// CityEditGpu C4: a traffic component, made the first time on the network itself (CSRoadNetworkActor.h, TrafficBodies): drawn in the network's
// space, never saved, copied, selected or outlined, out of navigation, Lumen and distance fields (GPU-only instances must stay out of the last two).
UCSGpuInstancedMeshComponent* CSRoadPreview_TrafficComponent(ACSRoadNetworkActor& Network, TObjectPtr<UCSGpuInstancedMeshComponent>& Slot, const TCHAR* Name)
{
	if (Slot && IsValid(Slot)) return Slot;
	const FName Unique = MakeUniqueObjectName(&Network, UCSGpuInstancedMeshComponent::StaticClass(), FName(Name));
	UCSGpuInstancedMeshComponent* Component = NewObject<UCSGpuInstancedMeshComponent>(&Network, Unique, RF_Transient | RF_DuplicateTransient | RF_TextExportTransient);
	Component->SetupAttachment(Network.GetRootComponent());
	Component->SetMobility(EComponentMobility::Movable);
	Component->SetCanEverAffectNavigation(false);
	Component->bSelectable = false;
	Component->bAffectDynamicIndirectLighting = false;
	Component->bAffectDistanceFieldLighting = false;
	Component->RegisterComponent();
	Slot = Component;
	return Component;
}

// The cars' default body and cabin (CSRoadTrafficGpu.h): the engine's cube with Nanite on, which the instanced components draw without a mesh of
// their own and so without waiting for the render thread; the engine's cube itself when the box is missing.
UStaticMesh* CSRoadPreview_TrafficBox()
{
	if (UStaticMesh* Box = LoadObject<UStaticMesh>(nullptr, TEXT("/PCGPlugins/CSRoadNet/Traffic/SM_TrafficBox.SM_TrafficBox"), {}, LOAD_NoWarn | LOAD_Quiet)) return Box;
	static bool bWarned = false;
	if (!bWarned) UE_LOG(LogCSRoadNet, Warning, TEXT("Traffic: /PCGPlugins/CSRoadNet/Traffic/SM_TrafficBox is missing; the cars are drawn with the engine's cube, which waits for the render thread when traffic starts."));
	bWarned = true;
	return LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
}

// The component drawing one part of the cars from the simulation's rows: its mesh and material as the settings say, the source handed over only
// when it changed (the rows are made once, for every count; new lanes only move the bounds, which keeps the component's buffers and proxy).
void CSRoadPreview_TrafficSource(UCSGpuInstancedMeshComponent& Component, UStaticMesh* Mesh, UMaterialInterface* Material, const CSRoadTraffic::FSimulation& Traffic, bool bCabins)
{
	if (Component.BaseMesh != Mesh) Component.SetBaseMesh(Mesh);
	Component.SetInstanceMaterial(Material);
	FCSGpuInstanceSourceGPU Source;
	Source.PackedInstances = Traffic.GetRows(bCabins);
	Source.Counter = Traffic.GetCounter(bCabins);
	Source.Capacity = CSRoadTraffic::FSimulation::GetRowCapacity();
	Source.LocalBounds = Traffic.GetBounds().IsValid ? Traffic.GetBounds() : FBox(FVector(-100.0), FVector(100.0));
	// The steps rewrite the rows every frame they run: the Nanite path rewrites its GPU-Scene slots every frame (no change notices).
	Source.bNotifiesChanges = false;
	const FCSGpuInstanceSourceGPU& Held = Component.GetInstanceSourceGPU();
	const bool bSame = Held.PackedInstances == Source.PackedInstances && Held.Counter == Source.Counter && Held.Capacity == Source.Capacity && Held.LocalBounds.Equals(Source.LocalBounds) && !Held.bNotifiesChanges;
	if (!bSame) Component.SetInstanceSourceGPU(Source);
	// On the Nanite path a stand-in of the component's draws the cars, selectable unless told: they are never selected or outlined.
	if (UPrimitiveComponent* StandIn = Component.GetNaniteComponent(); StandIn && StandIn->bSelectable)
	{
		StandIn->bSelectable = false;
		StandIn->MarkRenderStateDirty();
	}
}
}

void ACSRoadNetworkActor::SetShowTraffic(bool bShow)
{
	bShowTraffic = bShow;
	if (TrafficBodies) TrafficBodies->SetVisibility(bShow);
	if (TrafficCabins) TrafficCabins->SetVisibility(bShow && !TrafficVehicleMesh);
	// Shown with lanes and nothing driving (never started, or lanes made again under other settings): it starts afresh.
	if (bShow && Preview && Preview->Traffic.HasLanes() && !Preview->Traffic.IsRunning()) ResetTraffic();
}

void ACSRoadNetworkActor::ResetTraffic()
{
	if (!Preview || !Preview->Traffic.HasLanes()) return;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoadTraffic_ResetTraffic);
	Preview->Count = TrafficVehicleCount;
	Preview->Seed = TrafficSeed;
	Preview->Speed = TrafficSpeed;
	Preview->Gap = TrafficGap;
	CSRoadTraffic::FSimulation& Traffic = Preview->Traffic;
	Traffic.MaxSpeed = TrafficSpeed / 3.6f;
	Traffic.Gap = TrafficGap;
	Traffic.bSignals = bTrafficSignals;
	const UStaticMesh* Box = CSRoadPreview_TrafficBox();
	const UStaticMesh* Body = TrafficVehicleMesh ? TrafficVehicleMesh.Get() : Box;
	Traffic.Shape = CSRoadTraffic::FShape::Make(Body ? Body->GetBoundingBox() : FBox(ForceInit), TrafficVehicleMesh != nullptr, Box ? Box->GetBoundingBox() : FBox(ForceInit));
	Traffic.Reset(TrafficVehicleCount, static_cast<uint32>(TrafficSeed));
	Traffic.RequestStats();
	TrafficSteps = 0;
	// The first time, the buffers are still being made: the components are handed them once they are (TickPreview).
	Traffic.PollBuffers();
	RenderTraffic();
	SetShowTraffic(bShowTraffic);
}

void ACSRoadNetworkActor::TickPreview(float DeltaSeconds)
{
	const double Start = FPlatformTime::Seconds();
	{
		// CityEditGpu C4: nothing here looks at a car. The steps due are counted and handed to the render thread (CSRoadTrafficGpu.h).
		TRACE_CPUPROFILER_EVENT_SCOPE(CSRoadTraffic_Tick);
		// CityEditGpu C3 P5 (CSRoadNetworkPreview.h): the table's counts as they land, asked for until they are its last update's.
		if (Preview)
		{
			CSRoad::FLanesStats LaneStats;
			const bool bLanded = Preview->Lanes.GetStats(LaneStats);
			if (bLanded)
			{
				NumTrafficLanes = LaneStats.Driveable;
				UnsupportedTrafficRoundabouts = Preview->Lanes.NumUnsupportedRoundabouts();
				if (LaneStats.Serial != Preview->LoggedLaneSerial && CVarCSRoadTrafficLog.GetValueOnGameThread() != 0)
				{
					Preview->LoggedLaneSerial = LaneStats.Serial;
					UE_LOG(LogCSRoadNet, Log, TEXT("%s: traffic lanes on the GPU, update %u: %d lanes (%d connectors, %d of them joining segments end to start), %d driveable, %d dead ends, %d junctions with signals"),
						*GetName(), LaneStats.Serial, LaneStats.Lanes, LaneStats.Connectors, LaneStats.Joins, LaneStats.Driveable, LaneStats.DeadEnds, LaneStats.SignalNodes);
				}
			}
			if (Preview->Lanes.GetSerial() > 0 && (!bLanded || LaneStats.Serial != Preview->Lanes.GetSerial())) Preview->Lanes.RequestStats();
		}
		// The buffers the first start asked for are made: the components get them now (CSRoadTrafficGpu.h; nothing waited for them).
		if (Preview && Preview->Traffic.PollBuffers())
		{
			RenderTraffic();
			SetShowTraffic(bShowTraffic);
		}
		// Also honor direct Blueprint/C++ property writes, which do not send editor notifications (no components yet: shown as asked).
		const bool bShown = TrafficBodies ? TrafficBodies->IsVisible() : bShowTraffic;
		if (Preview && Preview->Traffic.HasLanes() && (bShown != bShowTraffic || (bShowTraffic && !Preview->Traffic.IsRunning()))) SetShowTraffic(bShowTraffic);
		if (!Preview || !bShowTraffic || !Preview->Traffic.IsRunning()) return;
		if (Preview->Count != TrafficVehicleCount || Preview->Seed != TrafficSeed || Preview->Speed != TrafficSpeed || Preview->Gap != TrafficGap) ResetTraffic();
		CSRoadTraffic::FSimulation& Traffic = Preview->Traffic;
		Traffic.bSignals = bTrafficSignals;
		if (GetWorld() && (GetWorld()->IsGameWorld() || bTrafficInEditor)) Traffic.Advance(DeltaSeconds);
		NumTrafficVehicles = Traffic.GetAliveEstimate();
		TrafficSteps = int32(FMath::Min<uint64>(Traffic.GetSteps(), uint64(MAX_int32)));
	}
	// The game thread's time over the last second (TrafficGameThreadMs), and the counters asked back once a second.
	FCSRoadNetworkPreview& Window = *Preview;
	const double Now = FPlatformTime::Seconds();
	if (Window.WindowFrames == 0) Window.WindowStart = Start;
	Window.WindowMs += (Now - Start) * 1000.0;
	Window.WindowFrames++;
	if (Now - Window.WindowStart < 1.0) return;
	TrafficGameThreadMs = float(Window.WindowMs / Window.WindowFrames);
	if (CVarCSRoadTrafficLog.GetValueOnGameThread() != 0)
	{
		UE_LOG(LogCSRoadNet, Log, TEXT("%s: traffic: game thread %.3f ms/frame over %d frames (%d steps, %d cars)"), *GetName(), TrafficGameThreadMs, Window.WindowFrames,
			int32(Window.Traffic.GetSteps() - Window.WindowSteps), NumTrafficVehicles);
	}
	Window.Traffic.RequestStats();
	Window.WindowFrames = 0;
	Window.WindowMs = 0.0;
	Window.WindowSteps = Window.Traffic.GetSteps();
}

void ACSRoadNetworkActor::RenderTraffic()
{
	// CityEditGpu C4: not a frame's work. The steps write the cars' rows on the GPU every frame they run; here the components are made and given
	// those rows, their meshes, materials and bounds, after a reset or new lanes.
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoadTraffic_Render);
	if (!Preview || !Preview->Traffic.GetRows(false).IsValid() || !GetRootComponent()) return;
	UStaticMesh* Box = CSRoadPreview_TrafficBox();
	if (UCSGpuInstancedMeshComponent* Bodies = CSRoadPreview_TrafficComponent(*this, TrafficBodies, TEXT("TrafficBodies")))
	{
		CSRoadPreview_TrafficSource(*Bodies, TrafficVehicleMesh ? TrafficVehicleMesh.Get() : Box, TrafficMaterial, Preview->Traffic, false);
	}
	// A vehicle mesh draws the whole car: the cabins' rows stay hidden and their component, if any, is hidden too (SetShowTraffic).
	if (TrafficVehicleMesh) return;
	if (UCSGpuInstancedMeshComponent* Cabins = CSRoadPreview_TrafficComponent(*this, TrafficCabins, TEXT("TrafficCabins")))
	{
		CSRoadPreview_TrafficSource(*Cabins, Box, TrafficMaterial, Preview->Traffic, true);
	}
}

bool ACSRoadNetworkActor::TrafficStatsForTest(int32& OutAlive, int32& OutCompleted, int32& OutTransitions, int64& OutSteps, int64& OutCommands, int64& OutBytes) const
{
	if (!Preview || !Preview->Traffic.HasGpuState()) return false;
	const CSRoadTraffic::FTrafficStats Stats = Preview->Traffic.ReadStatsForTest();
	OutAlive = Stats.Alive;
	OutCompleted = Stats.Completed;
	OutTransitions = Stats.Transitions;
	OutSteps = int64(Preview->Traffic.GetSteps());
	OutCommands = Preview->Traffic.GetCommandsEnqueued();
	OutBytes = Preview->Traffic.GetBytesHandedOver();
	return true;
}

// CityEditGpu C3 P5 (CSRoadNetworkPreview.h): the lane table on the GPU updated, the cars on it carried over in the update's graph. The roads
// gone are taken by the table's own keys (the road map keeps its own the same way). An edit's update it refuses leaves it out of step: once
// edits settle it is written whole from the network as last built (StartLaneResync, CityEditGpu C3 P7); a whole one it refuses waits for the
// next road edit. A build that waits (Rebuild) lands the table's counts there and then, as it waits for the rest; else they land a frame or two
// later (TickPreview).
void ACSRoadNetworkActor::UpdateTrafficLanes(CSRoad::FLaneUpdate&& Update, bool bWait)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoadTraffic_UpdateTrafficLanes);
	if (!Preview) Preview = MakeUnique<FCSRoadNetworkPreview>();
	FCSRoadNetworkPreview& Window = *Preview;
	const bool bWhole = Update.bReplaceAll;
	if (Update.Network && !bWhole) Update.Remove = CSRoad::LanesGone(*Update.Network, Window.Lanes);
	FString Error;
	const bool bUpdated = Window.Traffic.UpdateLanes(Window.Lanes, MoveTemp(Update), Error);
	if (!bUpdated) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: traffic lanes: %s"), *GetName(), *Error);
	if (!bWhole && Window.Lanes.NeedsReplaceAll()) bPreviewStale = true;
	if (!bUpdated) return;
	// Its counts; the components' bounds may have grown with the lanes.
	if (bWait) NumTrafficLanes = Window.Lanes.LandStatsNow().Driveable;
	else Window.Lanes.RequestStats();
	UnsupportedTrafficRoundabouts = Window.Lanes.NumUnsupportedRoundabouts();
	if (Window.Traffic.IsRunning()) RenderTraffic();
}

void ACSRoadNetworkActor::BreakLaneTableForTest()
{
	if (Preview) Preview->Lanes.MarkOutOfStepForTest();
}

namespace
{
// CityEditGpu C3 P6: what the piers that follow the road map are laid out with (CSRoadBridgePiers.h): the network's transform and pier settings,
// the ground (Terrain: the snapshot's the network was built on; the world but for the network and its content), its content's piers. The mirror
// is the caller's.
CSRoadBridgePiers::FPiers::FInputs CSRoadPreview_PierInputs(const ACSRoadNetworkActor& Network, ACSRoadNetworkContent& Content, const CSRoad::FSavedTerrain* Terrain)
{
	CSRoadBridgePiers::FPiers::FInputs In;
	In.NetworkToWorld = Network.GetActorTransform();
	In.Spacing = Network.BridgePierSpacing;
	In.MinHeight = Network.BridgePierMinHeight;
	In.PierWidth = Network.BridgePierWidth;
	In.World = Network.GetWorld();
	In.Terrain = Terrain;
	In.bTrace = Network.bTraceBridgeGround;
	In.Network = &Network;
	In.Content = &Content;
	In.Component = Content.BridgePiers.Get();
	return In;
}
}

void ACSRoadNetworkActor::TickBridgePiers()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_TickBridgePiers);
	UInstancedStaticMeshComponent* Component = Content ? Content->BridgePiers.Get() : nullptr;
	if (!Component) return;
	if (!Preview) Preview = MakeUnique<FCSRoadNetworkPreview>();
	FCSRoadNetworkPreview& State = *Preview;
	if (!bBuildBridgePiers)
	{
		// Turned off: they go (turned on again, they are laid out whole).
		if (State.Piers.IsValid() || Component->GetInstanceCount() > 0) State.Piers.Reset(Component);
		NumBridgePiers = SkippedBridgePiers = 0;
		return;
	}
	// The material at once (set only when it is another).
	Component->SetMaterial(0, BridgePierMaterial);
	// Edits settled (EditsSettled); a map written at least once.
	if (!EditsSettled() || !RoadMap || RoadMap->NumUpdates() == 0) return;
	const CSRoad::FSavedTerrain* Terrain = PreviewTerrain && PreviewTerrain->Terrain.IsValid() ? &PreviewTerrain->Terrain : nullptr;
	CSRoadBridgePiers::FPiers::FInputs In = CSRoadPreview_PierInputs(*this, *Content, Terrain);
	// The ground the terrain layer changed (CSRoadTerrainLayer.h), traced again where it is under them; taken only while they stand on some (an
	// elevated road held), else left for whatever else asks.
	if (bTraceBridgeGround && State.Piers.IsValid() && State.Piers.GetLayout().GetStats().Elevated > 0)
	{
		TArray<FBox2D> Changed;
		bool bAll = false;
		if (TakeTerrainGroundChanges(Changed, bAll))
		{
			if (bAll) State.Piers.ForgetGround();
			else for (const FBox2D& Box : Changed) State.Piers.ForgetGround(Box);
		}
	}
	const CSRoad::FRoadMapSerial MapSerial = RoadMap->GetSerial();
	bool bWhole = State.bPiersWhole || !State.Piers.IsValid();
	if (!bWhole && State.Piers.IsUpToDate(In, MapSerial)) return;
	// The mirror behind the map: a later tick (readbacks land as they come back).
	if (!RoadMap->IsMirrorAt(MapSerial)) return;
	// The map replaced or emptied since they were laid out (or its log no longer reaching back that far): every road again.
	if (!bWhole && State.Piers.GetSerial() != MapSerial) bWhole = RoadMap->ChangesSince(State.Piers.GetSerial()).bAll;
	In.Mirror = CSRoadBridgePiers::ViewOf(RoadMap->GetMirror());
	if (bWhole || !State.Piers.Apply(In)) State.Piers.Rebuild(In);
	State.bPiersWhole = false;
	NumBridgePiers = State.Piers.NumPiers();
	SkippedBridgePiers = State.Piers.NumSkipped();
}

void ACSRoadNetworkActor::RegroundBridgePiers()
{
	UInstancedStaticMeshComponent* Component = Content ? Content->BridgePiers.Get() : nullptr;
	if (!bBuildBridgePiers || !Component || !RoadMap || !RoadMap->CatchUpMirror()) return;
	if (!Preview) Preview = MakeUnique<FCSRoadNetworkPreview>();
	FCSRoadNetworkPreview& State = *Preview;
	const CSRoad::FSavedTerrain* Terrain = PreviewTerrain && PreviewTerrain->Terrain.IsValid() ? &PreviewTerrain->Terrain : nullptr;
	CSRoadBridgePiers::FPiers::FInputs In = CSRoadPreview_PierInputs(*this, *Content, Terrain);
	In.Mirror = CSRoadBridgePiers::ViewOf(RoadMap->GetMirror());
	// Every pier's ground traced again now, every road laid out again from the map as it is.
	State.Piers.ForgetGround();
	State.Piers.Rebuild(In);
	State.bPiersWhole = false;
	NumBridgePiers = State.Piers.NumPiers();
	SkippedBridgePiers = State.Piers.NumSkipped();
}

bool ACSRoadNetworkActor::IsBridgePiersPending() const
{
	if (!bBuildBridgePiers || !Content || !Content->BridgePiers || !RoadMap || RoadMap->NumUpdates() == 0) return false;
	if (!Preview || Preview->bPiersWhole || !Preview->Piers.IsValid()) return true;
	const CSRoad::FSavedTerrain* Terrain = PreviewTerrain && PreviewTerrain->Terrain.IsValid() ? &PreviewTerrain->Terrain : nullptr;
	return !Preview->Piers.IsUpToDate(CSRoadPreview_PierInputs(*this, *Content, Terrain), RoadMap->GetSerial());
}
