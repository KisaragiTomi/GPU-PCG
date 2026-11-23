// Writing the GPU mesh a component draws without waiting for the render thread. A mesh with the room
// is edited in place (UCSMesh::EditMeshAsync); one without, or none, is written into a new mesh that the
// render thread allocates with the edit (UCSMesh::AllocateAndEditAsync) and that takes the old one's
// place once it has landed: until then the old one stays drawn, and no flush is paid for the room.
//
// Shared by whatever keeps GPU meshes up to date while it is being edited: the city's road tiles and
// ground (through UCSMeshRenderComponent::WriteAsync, which also tracks the write and draws it when it
// lands) and anything else that writes a UCSMesh a frame late. It was CSRoadNet's CSRoad::WriteMeshAsync
// until 2026-11-12.
//
// Room to grow (CityEditGpu A9, 2026-11-18). A new mesh is a new proxy, a new ray tracing BLAS and a new Lumen
// card set, and a road tile dragged longer outgrew its exact-size mesh nearly every frame of the drag. Now:
//  - a component's first mesh, and its first after a freeze, is made to measure (most tiles are written once
//    and baked: their video memory and the GPU mesh budget stay as they were);
//  - a mesh made because the component's own last one had no room (or was still busy with the write before)
//    gets UCSMesh::ReserveCount's room, and the next writes of the drag land in it in place; refused that much
//    by the video memory check, it is made to measure after all;
//  - whether a write fits is still decided by its exact counts, and what is drawn is what the edit counted (its
//    counters and draw args): the room past them draws nothing and is read back by nothing. A road tile written
//    in place keeps its proxy only if its section table is published with the edit (FCSMeshEditContext::
//    SetSections), which the road tiles do.
// Not done: giving the room back once a tile settles (UCSMesh::ShrinkCapacitySync blocks, and the tick paths
// may not; with Nanite baking on, a settled tile's GPU mesh is freed anyway). Counted, not timed: test
// TiledMesh.WriteRoom (a new mesh only when the room runs out) and Tiles.DragRoom (a road tile's mesh made anew
// at most once over a drag).
#pragma once

#include "CoreMinimal.h"
#include "Templates/Function.h"

class UCSMesh;
class UCSMeshRenderComponent;
class UMaterialInterface;
struct FCSMeshEditContext;

namespace CSMeshWrite
{
enum class EResult : uint8
{
	// On its way: OnLanded runs on the game thread a frame or two later.
	Queued,
	// The mesh's last write is still on its way: nothing done; write again once it has landed.
	Busy,
	// The video memory check refused a new mesh the room: nothing done.
	Refused,
};

// Edit writes the mesh Component draws. Mesh is the latest written (Component draws it once it has landed): edited
// in place when it has room for Vertices and Indices and NumSlots indirect arg sets, else Mesh becomes a new mesh in
// Component, with Materials: to measure if Component had no mesh of its own, else with room to grow (see above).
// OnLanded runs once the edit has run, on the game thread outside the end-of-frame update,
// with the mesh written (null: it went first); it puts the latest mesh on screen (ShowLatest), finding it where the
// caller keeps it: a later write may have replaced this one by then.
COMPUTESHADERGENERATOR_API EResult WriteMeshAsync(UCSMeshRenderComponent& Component, TObjectPtr<UCSMesh>& Mesh, const TArray<TObjectPtr<UMaterialInterface>>& Materials,
	uint32 Vertices, uint32 Indices, int32 NumSlots, TFunction<void(FCSMeshEditContext&)> Edit, TFunction<void(UCSMesh*)> OnLanded);

// Component draws Latest (a mesh of its own) once it has landed, and the mesh it drew before is handed back; Landed,
// written and passed over (neither drawn nor the latest), is handed back too. Null Component: Landed handed back.
COMPUTESHADERGENERATOR_API void ShowLatest(UCSMeshRenderComponent* Component, UCSMesh* Latest, UCSMesh* Landed);

// Other writes that land on their own (a facade's count, then its modules): counted with the others while on their way, and
// each pump run while LandMeshWrites waits: it should bring them on, from the game thread.
COMPUTESHADERGENERATOR_API void AddWriteInFlight(int32 Delta);
COMPUTESHADERGENERATOR_API void AddLandPump(void (*Pump)());

// Writes queued and not yet landed, every mesh's (OnLanded run) and those AddWriteInFlight counts.
COMPUTESHADERGENERATOR_API int32 MeshWritesInFlight();
// Waits until they have landed (tests, and builds that wait).
COMPUTESHADERGENERATOR_API void LandMeshWrites();
}
