// A GPU mesh (UCSMesh) baked into a Nanite static mesh without stalling the GPU or the game thread: its
// streams are copied back as the render thread gets to them, laid into a mesh description and committed
// to the static mesh on a worker, then built by the editor's static mesh compiler on its own threads (and
// cached in the DDC by content). Whoever owns the mesh draws the GPU mesh until the static mesh is ready,
// then draws that and frees the GPU mesh (UCSMeshRenderComponent does both: "Two forms of one mesh"). Editor
// only: Nanite meshes are not built at runtime, so nothing here exists outside the editor (the class is
// declared, never defined).
#pragma once

// ---------------------------------------------------------------------------------------------------------------------
// Notes (this was CSRoadNet's CSRoad::FRoadBake until 2026-11-12; made general for the tiled dirty plan, whose open items are now in
// CityEditGpu_Plan.md at the plugin's root, 4.2):
//  - Copies by stream semantic, whatever the mesh declares: positions, tangent basis and indices are needed; every UV
//    set (a stream may carry several, interleaved), vertex colours and per-triangle material ids are taken when there.
//    No material ids: one slot. Colours are written only when some vertex is not white, so a mesh that never coloured
//    its vertices gets the description (and the DDC key) it always got. Colours go in as what their bytes decode to
//    from sRGB: the static mesh build encodes the description's linear colour back to the same bytes.
//  - Counts: a caller that knows what the mesh draws passes them; INDEX_NONE reads the mesh's own counters first (a mesh
//    whose passes decide its size on the GPU, e.g. the city ground), a frame or two more, then copies only that much.
//  - One vertex instance a vertex (the GPU mesh has no per-corner data), origin = the vertices' box centre on a whole
//    centimetre, PositionPrecision 4 (1/16 cm): tiles side by side quantize shared points alike.
//  - Measured on the road tiles (L_PalmslandSplines, 771 tiles of 256 m, 2026-10-28): all baked 90-120 s after opening;
//    road GPU meshes 1,316 MiB -> 0, Nanite root pages ~16 MB, fallback ~17 MB, BLAS ~12 MB; editor memory +1.7 GB while
//    baking (+7 GB before the mesh descriptions were freed, ~9 MB a tile). CSMesh.NaniteFallbackError (default 1, ~3% of
//    the triangles) sets the fallback; at 0.05 it is 22% and ~100 MB more.
//  - A Nanite mesh covering 256 m has root clusters a metre or two off: see RedrawShadowsOnStreaming.
// ---------------------------------------------------------------------------------------------------------------------

#include "CoreMinimal.h"
#include "Tasks/Task.h"
#include "UObject/WeakObjectPtr.h"
#include "UObject/WeakObjectPtrTemplates.h"

class UCSMesh;
class UMaterialInterface;
class UStaticMesh;

class COMPUTESHADERGENERATOR_API FCSMeshBake
{
public:
	enum class EStage : uint8 { Copying, Describing, Compiling, Done, Failed };

	~FCSMeshBake();

	// Game thread: starts copying the first NumVertices / NumIndices of Mesh's streams for Target (a
	// CSMeshBake::NewNaniteMesh); INDEX_NONE for either: as many as the mesh's counters say, read first. False when
	// the mesh is not allocated or lacks a stream the bake needs.
	bool Start(const UCSMesh& Mesh, int32 NumVertices, int32 NumIndices, UStaticMesh* Target);
	// Game thread, once a tick: moves the bake on as far as it can without waiting. bMayLaunch: a
	// finished description may hand the static mesh to the compiler (the caller paces those).
	EStage Tick(bool bMayLaunch);
	EStage Stage() const { return Current; }
	// The description has been committed to the target and waits for bMayLaunch (tests read it there:
	// the bake frees it once the mesh is built).
	bool IsDescribed() const;
	// The static mesh's local space in the GPU mesh's space, once the copies have landed.
	FVector Origin() const;

private:
	struct FShared;
	TSharedPtr<FShared, ESPMode::ThreadSafe> Shared;
	UE::Tasks::FTask Describe;
	TWeakObjectPtr<UStaticMesh> Target;
	EStage Current = EStage::Failed;
};

namespace CSMeshBake
{
// A transient static mesh in Outer to bake a GPU mesh into: Nanite on, one material slot per material
// (Slot_<n>, as the mesh's per-triangle ids), normals and tangents kept as the GPU wrote them, no lightmap
// UVs or distance field. bFullPrecisionUVs: the fallback mesh keeps 32-bit UVs, for a mesh textured by the world (UVs in
// metres from the world's origin lose whole texels as 16-bit floats; Nanite's own UVs are exact either way).
COMPUTESHADERGENERATOR_API UStaticMesh* NewNaniteMesh(UObject* Outer, const TArray<UMaterialInterface*>& Materials, bool bFullPrecisionUVs = false);

// Game thread, before a bake is first drawn: turns r.Nanite.VSMInvalidateOnLODDelta on, unless an ini
// or the console set it. A view caches its virtual shadow map pages as first drawn, from the clusters
// resident then: for a bake just swapped in, or a mesh first seen up close, its root clusters, which
// over 256 m are a metre or two off, and coarse curbs shade the road beside them black. With it
// on, pages drawn from clusters coarser than wanted are drawn again until the finer ones stream in.
COMPUTESHADERGENERATOR_API void RedrawShadowsOnStreaming();
}
