// An actor in the level whose geometry is GPU meshes it makes itself: made again when something they are made from
// changes (dirty), drawn as GPU meshes while that goes on, frozen into Nanite once they stand. Every such actor derives
// from this class: the road network (ACSRoadNetworkActor, its road and ground tiles) and Tiny Glade's (ACSTinyGlade:
// houses, walls, stairs, the ground, spline blocks). It owns what they all share:
//
//  - Dirty. RequestUpdate marks the actor dirty, as many times a frame as anything likes; the update runs once, on the
//    actor's next tick (RunUpdate, the derived actor's own), or sooner when something reads what it makes
//    (FlushPendingUpdate, which every such getter calls first: scripts and tests read in the same frame they edit). At
//    most a frame late, and nothing outside the actor decides when (the user's ruling: no subsystem, each actor updates
//    itself on its own tick). An update may say "not now" (the road network waiting for the GPU or for video memory):
//    the request stands and is tried again next tick.
//  - The two forms of its meshes. What is on screen for each mesh, its GPU mesh or its Nanite bake, is the mesh's
//    UCSMeshRenderComponent's business ("Two forms of one mesh" in CSMeshRenderComponent.h); the actor decides when its
//    meshes freeze: bBakeNanite, the meshes that take part (GetFreezableComponents), a little game-thread time a tick,
//    the nearest the camera first, nothing while a mouse button is held. No manual unfreezing: any write brings the GPU
//    mesh back, and the bake stays drawn until it has landed.
//  - Its tick: on only while there is an update owed, a mesh to freeze, or work of the derived actor's own (TickWork),
//    so an idle actor costs nothing.
#pragma once

// ---------------------------------------------------------------------------------------------------------------------
// Notes (2026-11-13; the user: "dirty involves switching the actors in the map between GPU meshes and Nanite meshes, so
// these actors should have one parent class"):
//  - Gathered here from three copies of the same dirty plumbing (ACSHouseActor, ACSWallActor, ACSStairsActor: a pending
//    flag, RequestReevaluate, FlushPendingReevaluate, a Tick that flushes) and the road network's (bRebuildRequested and
//    its Tick), and from the freeze pacing the road network (TickBakes) and Tiny Glade (TickMeshFreeze) each had.
//  - Why updates are batched (2026-09-10, houses): a gizmo dragging N window markers registered each of them every tick,
//    and each registration rebuilt the house there and then: N rebuilds a frame, N squared snaps. Batched, it is one
//    update a frame whatever N is.
//  - bUpdateWithoutActorTick: an editor viewport that is not realtime, or Slate throttling a drag, skips actor ticks; the
//    actors that set it (walls, stairs) run their update on a one-shot core ticker then. Houses and the road network do
//    not (their updates wait for a tick, as they always did).
//  - Not derived from it: the city's buildings and streets (their facades are GPU instances of Nanite meshes, nothing to
//    switch), simulations (cloth, flesh, water: their meshes never stand), the mesh generators.
//  - Budgets across actors (several road networks, dozens of houses baking at once) are not shared: each actor paces its
//    own (CityEditGpu_Plan.md at the plugin's root, 4.1, would be the place).
// ---------------------------------------------------------------------------------------------------------------------

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "GameFramework/Actor.h"
#include "CSGpuMeshActor.generated.h"

class UCSMesh;
class UCSMeshRenderComponent;

UCLASS(Abstract)
class COMPUTESHADERGENERATOR_API ACSGpuMeshActor : public AActor
{
	GENERATED_BODY()

public:
	ACSGpuMeshActor();

	/** Bake each of the actor's GPU meshes into a Nanite mesh once it has stood unchanged a moment, draw that in its place and
	 *  free the GPU mesh (editor only). A mesh written again draws its GPU mesh until the new bake is in. Which of the actor's
	 *  meshes take part is the actor's (the road network: its tiles, when it builds in tiles; Tiny Glade: a house's body and
	 *  pillars, a wall's body; not the ground, which other passes read on the GPU). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "GPU Mesh")
	bool bBakeNanite = false;

	// ---- Dirty -------------------------------------------------------------------------------------------------------

	/** Something the actor's meshes are made from changed: they are made again once, on the next tick (however many times
	 *  this comes in until then), or when something reads them first. Ignored where AcceptsUpdates says so. */
	void RequestUpdate();

	/** An update asked for and not run yet. */
	UFUNCTION(BlueprintPure, Category = "GPU Mesh")
	bool IsUpdatePending() const { return bUpdatePending; }

	/** The update owed, run now. What every getter of what an update makes calls first: a script or a test reads in the frame
	 *  it edited, and a tick never comes in between. Idempotent; while an update runs (its own reads) it is a flag test. */
	void FlushPendingUpdate() const;

	// ---- Two forms of its meshes -------------------------------------------------------------------------------------

	/** Of the meshes that take part in freezing, those drawn from their bakes. */
	UFUNCTION(BlueprintPure, Category = "GPU Mesh")
	int32 GetFrozenMeshCount() const;

	/** Freezing is on and a mesh that takes part is drawn from its GPU mesh, or is being written: ticks are wanted. */
	bool WantsFreezeTick() const;

	/** The tick turned on when a mesh waits to freeze: after a write that did not come through an update (those wake it). */
	void WakeForFreeze();

	/** Where the camera is in the world: the editor's perspective viewport on this world (the one last worked in, else any),
	 *  else the first player's camera. False: none. */
	bool CameraLocation(FVector& OutCamera) const;

	//~ AActor
	virtual void Tick(float DeltaSeconds) override;
	/** Editor worlds tick with LEVELTICK_ViewportsOnly: without this the actor would not tick in the editor at all, where
	 *  everything is made. */
	virtual bool ShouldTickIfViewportsOnly() const override { return true; }
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void Destroyed() override;

protected:
	/** The update: everything the actor makes, made again from what it depends on (Tiny Glade: ReevaluateSite; stairs:
	 *  RebuildStairs; the road network: a build). Called with the request consumed. False: it cannot run now, and the request
	 *  stands for the next tick. */
	virtual bool RunUpdate() { return true; }

	/** Whether requests are taken now: false drops them (a template; an actor torn down or not yet subscribed). */
	virtual bool AcceptsUpdates() const { return !IsTemplate(); }

	/** An update is running, however it was started (a derived actor also calls its own directly): a flush then waits. */
	virtual bool IsUpdateRunning() const { return bUpdating; }

	/** An update that started some other way (a direct call) answers the request: called at its start, so that what comes in
	 *  while it runs is for the next one. */
	void ConsumeUpdateRequest() { bUpdatePending = false; }

	/** Work of the derived actor's own, each tick it ticks (a build waiting for the GPU, a drag watched, cover rescattered as
	 *  the camera moves): true keeps the tick on. Runs after freezing and before the update owed. */
	virtual bool TickWork(float DeltaSeconds) { return false; }

	/** The components whose meshes take part in freezing. None by default. */
	virtual void GetFreezableComponents(TArray<UCSMeshRenderComponent*>& OutComponents) const {}

	/** Those that can freeze now (CanFreeze): what the freezing ticks. By default the freezable ones that can, found by a walk; an actor
	 *  with many (the road network's tiles) keeps them as they change (UCSTiledMeshSet::GetFreezing), so that its tick follows changes,
	 *  not meshes. */
	virtual void GetFreezing(TArray<UCSMeshRenderComponent*>& OutComponents) const;
	/** Whether one can (what GetFreezing would find). */
	virtual bool HasFreezing() const;

	/** The mesh is on screen in one form or the other: its GPU mesh holds an allocation, or (freezing on) the component draws
	 *  its bake. A mesh object without an allocation is not enough (the component freed it: an undone delete, a freeze). */
	bool IsMeshDrawn(const UCSMeshRenderComponent* Component, const UCSMesh* Mesh) const;

	/** Moves freezing on, as far as it goes without waiting. Returns whether a mesh still waits (ticks wanted). */
	bool TickFreeze();

	/** The core ticker of bUpdateWithoutActorTick dropped (an actor that stops taking requests). */
	void CancelUpdateTicker();

	/** Run the update on a one-shot core ticker too, in editor worlds: for actors edited where viewports may not be realtime. */
	bool bUpdateWithoutActorTick = false;

	/** Game-thread time a tick for freezing (starting bakes, handing them to the compiler, putting them on screen). */
	double FreezeBudgetSeconds = 0.002;
	/** How long a mesh must have stood unchanged before it freezes. */
	double FreezeSettleSeconds = 0.3;
	/** What the last tick's freezing took (seconds), for a derived actor's logs. */
	double LastFreezeSeconds = 0.0;

private:
	void RunPendingUpdate();

	bool bUpdatePending = false;
	bool bUpdating = false;
#if WITH_EDITOR
	FTSTicker::FDelegateHandle UpdateTicker;
#endif
};
