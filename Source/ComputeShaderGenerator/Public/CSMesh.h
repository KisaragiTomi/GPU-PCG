#pragma once

// -----------------------------------------------------------------------------
// 设计约束（原 Docs/gpu-triangle-buffer-unification.md，2026-11-12 并入此处后删除）：
//  1. 常驻流、单个 RDG 图里的瞬态 buffer、actor 持有的 pooled buffer 生命周期不同，不能为统一接口强行互换所有权。
//  2. 索引数与顶点数分开；已知计数、容量上界、GPU 实际计数分别处理（DrawIndexedIndirect 的首个 uint 是索引数）。
//  3. 回读后恢复各流的访问态，尤其是 Index 与顶点流。
//  4. 异步化要重新处理资源生命周期，不能照搬靠游戏线程阻塞才安全的 proxy 裸指针捕获。
//  5. parity 测试保留独立参考来源，别让生成端和对照端共用同一套可能错的解码数学。
//  常驻网格按世界空间呈现；存盘要显式传 BakeSpace。同步回读和存盘是阻塞的离线路径，不进拖动或每帧生成链。
// -----------------------------------------------------------------------------
// Room to grow, sections with the edit, one-flush readbacks (CityEditGpu A9, M3, M5; 2026-11-18):
//  - UCSMesh::ReserveCount is the one capacity step for a GPU buffer rewritten while something is dragged: the exact count
//    and half as much again, in whole steps of UCSMesh::CapacityStep (4096). It was CSShaperSteps::ReserveCount (house body
//    slots, vine tubes, instance palettes) and is now the mesh layer's, for CSMeshWrite too. Ask for it only when the exact
//    count no longer fits; asked every time, the step moves once the count passes two thirds of the room.
//  - CSMeshWrite::WriteMeshAsync makes a component's first mesh to measure, and a mesh that takes the place of one without
//    the room with ReserveCount's room: a road tile that grows every frame of a drag is made anew once, then written in
//    place, so its proxy, BLAS and Lumen card set are not made again every frame (see CSMeshWrite.h). The extra room draws
//    nothing: the draw args, the counters and the readbacks all go by what the edit wrote.
//  - An edit can publish its section table with itself (FCSMeshEditContext::SetSections): applied before OnMeshChanged
//    fires, so a component whose mesh is written in place sees the new table, never the empty one between the edit
//    dropping it and a later UCSMesh::SetSections. That gap made it rebuild its proxy twice per edit in place.
//  - The blocking readbacks (CSMeshReadback) wait for the render thread once each: the copies, the wait for the GPU and
//    the reads are one render command behind one counted flush. ReadbackResidentSync (counts, then the streams sized by
//    them) went from 4 flushes to 1; ReadUintBufferSync from 2 to 1, and ReadCountersSync, now a call of it (2026-10-24
//    review G3-05), from 2 to 1. GetCountsSync pays 1, a ShrinkCapacitySync that reads the counts first 2. Counted by the
//    test GpuMeshObject.ReadbackOneFlush; the time saved was not measured.
//  - UCSMeshPool is gone (it had no production user); so is review item G3-41 about it.
//  - Shadows through an edit (M1, second tier): an edit that rewrites the counts and draw args also makes every index past
//    its new index count degenerate (ClearIndexTailCS, Shaders/Private/CSMeshIndexTail.usf, last pass of every such edit),
//    and the draw counts read back before it are no longer withdrawn when it starts: the virtual shadow maps keep drawing
//    them (FCSMeshResident::GetShadowDrawArgs) until the edit's own land. Past the new end they reach only degenerate
//    triangles. What must not act on replaced counts (BLAS, Lumen capture batches, lighting refresh) still sees none while
//    they are on the way (GetDrawArgs). Cost: one dispatch over the index capacity per such edit.
// -----------------------------------------------------------------------------
// Colour-only edits, mirrors nobody reads, one readback path (CityEditGpu M1 rest, M3 rest, M4, M6; 2026-11-21):
//  - An operator whose passes write vertex attributes and no geometry says so (FCSMeshEditContext::DeclareAttributeWrites;
//    SetVertexColors and AddPaintSpherePasses do). The edit is then attribute-only if no pass wrote a geometry stream
//    (Position, Index, IndirectArgs, MeshCounters: RDG marks a buffer produced as each writing pass is added) and it neither
//    rewrote the args nor published bounds, counts or sections. An edit that declares nothing is a geometry edit, as every
//    edit was before. A direct QueueBufferUpload is not a write as far as RDG can tell: an operator uploading geometry
//    publishes its counts or bounds (every upload in the module does), or must not share an edit with a declared one.
//  - An attribute-only edit moves GetAttributeSerial, not GetContentSerial. The BLAS follows the publish and content serials
//    only, so it is not rebuilt (hit shaders read the attributes live). UCSMeshRenderComponent sends no transform update for
//    it, so no virtual shadow map page is invalidated, and only recaptures the Lumen cards (their capture batches stand: the
//    counts did not move). Unless a batch material is masked or moves or offsets what it draws (WPO, displacement, pixel depth
//    offset): it may shape its shadow from the colours, and the edit invalidates the shadow pages as a geometry edit does.
//    Counted by GpuMeshObject.AttributeOnlyEdit.
//  - The draw-args mirror is copied back only for a mesh something reads it for (UCSMesh::AddDrawArgsMirrorReader): a mesh a
//    UCSMeshRenderComponent binds, or one made inside such a component (its Outer: CSMeshWrite's, written before it is bound).
//    Instance leaves and boolean, Nanite-cut and HLOD intermediates no longer copy their args back after every edit. While
//    nobody reads it, an edit that rewrites the args still marks the counts behind and abandons a copy on its way; a reader
//    arriving asks for the copy then, in a graph of its own, without a flush. The ray tracing pump compares the publish and
//    content serials before it gathers the args (FCSGpuMeshSceneProxy). Counted by GpuMeshObject.DrawArgsMirrorReaders and
//    GpuMeshObject.RayTracingPumpSkipsUnchanged.
//  - CSMeshReadback::ReadGraphSync is the one-flush readback the module's consumers share: ReadUintBufferSync and
//    ReadCountersSync pay 1 flush; UCSMeshOps::ComputeWorldBoundsSync 2 (was 3: it no longer reduces inside an edit, the second
//    flush is the edit that publishes the bounds); FStaticMeshRenderDataPointSampler::SamplePointsSync 1 (was 2).
//    ReadbackResidentSync (1) keeps its two graphs, counts then streams, over the same copy and wait helpers. Counted by
//    GpuMeshObject.ReadbackOneFlush and GpuMeshObject.ConsumerReadbacksOneFlush.
//  - The scene proxy only borrows a resident set now; its self-hosted buffer mode had no user left (CSGpuMeshSceneProxy.h).
// -----------------------------------------------------------------------------
// Game-thread work inside a flush (wave 6 fix, 2026-11-21):
//  - A flush runs game-thread tasks while it waits. An async edit's landing (EditMeshAsync's game-thread hop: the staged
//    publish, Generation, OnMeshChanged, OnComplete) could therefore run while the render thread was still running the
//    synchronous command that flush fences, and that command rewrites resident bookkeeping the landing and its listeners read:
//    Streams, Sections, the capacities, AllocationGeneration. Ground.ResizeKeepsPaintedContent caught it intermittently: a
//    paint stroke's landing, pumped by EnsureCapacitySync's flush, iterated Streams in IsAllocated (through the bound
//    component's change handler) while CSMesh_ReallocateResident rebuilt them. The race predates wave 6.
//  - The rule: the render thread writes a resident set's game-thread-read state only inside a synchronous operation's command
//    (behind its counted flush) or before an AllocateAndEditAsync lands, and no game-thread code of this layer runs while such
//    a command may be running. A landing that starts inside a counted flush (CSMesh_CountedFlush, UCSMesh::
//    CountedBlockingFlush) is held and run as soon as a counted flush returns, when every render command before it, the
//    synchronous one included, has run. It still lands within the call that flushed, in order, so flush counts and
//    OnComplete's order do not change. Game-thread tasks of other systems that a flush pumps must not touch a UCSMesh.
//    Counted by GpuMeshObject.AsyncLandingOutsideFlush.
// -----------------------------------------------------------------------------

#include <atomic>

#include "CoreMinimal.h"
#include "CSGpuMeshTypes.h"
#include "RenderGraphResources.h"
#include "UObject/Object.h"
#include "CSMesh.generated.h"

class FRDGBuilder;
class FRHICommandListImmediate;
class FRHIGPUBufferReadback;
class UMaterialInterface;

// -----------------------------------------------------------------------------
// GPU-resident mesh object.
//
// UCSMesh is to the GPU-mesh base what UDynamicMesh is to FDynamicMesh3: a UObject
// shell that can be held, passed around, and chained through operators, with the
// actual geometry living in FCSMeshResident. The relationship to the abstract render
// base is the same one the engine has between UDynamicMesh and UBaseDynamicMeshComponent
// — the object owns data, the component only draws it. Do not confuse this with
// UCSMeshAsset (ComputeShaderSceneCapture.h), which is an unrelated MeshFill data asset.
//
// What is deliberately NOT copied from UDynamicMesh: FDynamicMesh3-style topology
// editing. There is no half-edge structure on the GPU, so EditMesh(lambda)'s per-element
// random access has no counterpart. The counterpart here is "an operator is a sequence
// of RDG passes writing the resident streams", and every one of them goes through the
// single EditMeshSync entry point so the change event can never be missed.
//
// There is exactly one other way in, for the one caller shape EditMeshSync cannot serve: a
// per-frame render pass, already inside the renderer's graph, which can neither build its own
// graph nor block on a flush. That is FCSMeshRenderThreadEdit, and it shares EditMeshSync's
// registration and access-state restoration rather than repeating them — see its comment.
// -----------------------------------------------------------------------------

/**
 * One draw batch of the mesh.
 *
 * Sections are parallel to the DrawIndexedIndirect arg sets in the IndirectArgs stream:
 * section i draws with arg set i, and nothing else establishes that pairing, which is why a
 * table longer than the arg buffer is refused instead of clamped.
 *
 * An EMPTY table means "one batch over the whole mesh, from arg set 0". That is what every
 * mesh did before sections existed and is still the default, so a mesh that never goes
 * through the section builder keeps drawing exactly as it did.
 */
USTRUCT(BlueprintType)
struct COMPUTESHADERGENERATOR_API FCSMeshSection
{
	GENERATED_BODY()

	/** Index into UCSMesh::Materials. An out-of-range id is only warned about, not rejected:
	 *  the sort usually runs before the caller has finished filling the material table. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS GpuMesh")
	int32 MaterialIndex = 0;

	/** Where the run sits, for tooling and debugging only — INDEX_NONE when the sort left the
	 *  counts on the GPU, which is the normal case. The draw always takes its counts from the
	 *  arg set; if it took them from here, a table that outlived its args would still draw. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "CS GpuMesh")
	int32 FirstTriangle = INDEX_NONE;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "CS GpuMesh")
	int32 TriangleCount = INDEX_NONE;
};

/**
 * Render-thread-side retained buffer set. Ownership lives here; a scene proxy only borrows it.
 *
 * Releasing does NOT have to happen on the render thread: FRDGPooledBuffer is atomically
 * ref-counted and the RDG pool keeps a buffer alive for the frames still reading it whichever
 * thread drops the last reference (2026-09-07 review B7). UCSMesh still hands the set to a render
 * command on destruction, but only to sequence the drop behind the commands already queued and to
 * keep the draw-args readback object — which is render-thread-only — on its own thread. The real
 * hazards are the other two: a pooled buffer REUSED without being cleared, and a reference nobody
 * drops until garbage collection.
 */
struct COMPUTESHADERGENERATOR_API FCSMeshResident
{
	struct FStream
	{
		FCSGpuStreamDesc Desc;                 // reuses the existing stream description
		TRefCountPtr<FRDGPooledBuffer> Pooled; // retained, survives across frames
	};

	/** Standard triangle set (8 streams) by default; extra streams may be appended. */
	TArray<FStream> Streams;

	/** DrawIndexedIndirect arg sets the IndirectArgs stream is sized for. 1 is the single
	 *  whole-mesh draw; a per-LOD consumer declares one per LOD and the section builder one
	 *  per section. Kept in step with the IndirectArgs descriptor by every path that changes
	 *  either, so a consumer can read the draw count without decoding the descriptor. */
	uint32 NumIndirectDraws = 1;

	/** Draw batches, parallel to the arg sets (section i draws with arg set i). Empty means one
	 *  batch over the whole mesh, which is the default and what every mesh that never meets the
	 *  section builder keeps doing.
	 *
	 *  Game-thread state, written only through FCSMeshEditContext::InvalidateSections (which a
	 *  synchronous edit applies on the render thread behind the flush that fences the game thread,
	 *  and an asynchronous edit stages for its game-thread completion hop), UCSMesh::SetSections and
	 *  MarkBuffersChanged(). Dropped by the latter: a table left pointing at regenerated — and
	 *  therefore zeroed — arg sets draws garbage or nothing, and neither symptom leads anyone back
	 *  to the stale table. */
	TArray<FCSMeshSection> Sections;

	/** Allocated capacity. The *actual* counts are GPU-decided and live in the MeshCounters
	 *  stream — this is the ceiling the operators must not exceed. */
	uint32 VertexCapacity = 0;
	uint32 IndexCapacity = 0;

	/** Conservative world-space bounds readable from the game thread. Operators that move or add
	 *  geometry are responsible for widening it, and do so through FCSMeshEditContext::SetWorldBounds
	 *  only — an asynchronous edit stages the value for its game-thread completion hop instead of
	 *  writing it next to a game thread nothing fenced (2026-09-07 review B2). */
	FBox WorldBounds = FBox(ForceInit);

	/** Incremented on every completed edit. Consumers (render proxies, spatial handles)
	 *  compare against it to decide whether their cached view is stale. */
	uint32 Generation = 0;

	/** Incremented only when the buffers themselves change identity (allocate / grow /
	 *  release). A consumer that merely borrows the buffers can ignore a content edit but
	 *  must rebind when this moves, or it keeps drawing from buffers that no longer exist. */
	uint32 AllocationGeneration = 0;

	/** Counts an operator could state exactly (uploads); INDEX_NONE when only the GPU knows
	 *  (scene extraction, boolean). Published through FCSMeshEditContext::SetKnownCounts: behind the
	 *  flush of a synchronous edit, from the game-thread completion hop of an asynchronous one. */
	int32 KnownVertexCount = INDEX_NONE;
	int32 KnownIndexCount = INDEX_NONE;

	// -------------------------------------------------------------------------
	// GPU-decided draw args, mirrored back to the CPU for the shadow path
	// -------------------------------------------------------------------------
	//
	// Why a CPU copy exists at all when the counts are already in the arg sets the draw reads:
	// a VIRTUAL shadow map does not read them. Its non-Nanite raster puts every batch through
	// GPU-Scene instance culling (ShadowSetup.cpp:2587 forces EBatchProcessingMode::Generic for
	// any shadow with a VSM), and that path SUBSTITUTES the batch's indirect args with ones it
	// builds on the CPU from FMeshDrawCommand::NumPrimitives — see bDoOverrideArgs,
	// MeshPassProcessor.cpp:1304, and AllocateIndirectArgs, InstanceCullingContext.cpp:256
	// (5.7.4). A batch that supplies an IndirectArgsBuffer is *required* to set NumPrimitives to
	// 0 (checkf, MeshPassProcessor.cpp:930/934), so the substituted args say "draw 0 indices".
	// The measured symptom is exactly that: CSM shadows correct, VSM shadows entirely absent,
	// and unaffected by every r.Shadow.Virtual.* switch (2026-08-30 image comparison).
	//
	// Escaping the substitution by dropping the vertex factory's primitive-id stream does not
	// work either: without it FShadowDepthPassMeshProcessor::AddMeshBatch refuses the batch for
	// a VSM outright (ShadowDepthRendering.cpp:2145). Supplying a CPU-side count is the only
	// way through, which is what these are for.

	/** DrawIndexedIndirect arg set ArgSetIndex as last read back from the GPU, while it is still the
	 *  mesh's. False when no readback has landed for that set yet, and while an edit that rewrote the
	 *  args has its own on the way back; OutArgs is left alone. For what must not act on counts an
	 *  edit has replaced: the BLAS, the Lumen capture batches, the lighting refresh. Safe to call from
	 *  the mesh-element gather, which runs on task threads rather than on the render thread. */
	bool GetDrawArgs(int32 ArgSetIndex, FCSGpuDrawArgs& OutArgs) const;

	/** The last arg set read back, kept up while an edit's own counts are on the way: what a virtual
	 *  shadow map draws with (CityEditGpu M1, second tier, 2026-11-18). Safe because an edit that
	 *  rewrites the args first makes every index past its new index count degenerate (CSMesh.cpp,
	 *  CSMesh_FinalizeGraph): counts left over from the geometry before it reach the new triangles, or
	 *  triangles that cover nothing. A mesh that grew casts the shadow of its first old-count indices
	 *  until its counts land, a frame or two later; before this, an edit withdrew the counts and a mesh
	 *  written every frame of a drag cast no virtual shadow for the whole drag. False before the first
	 *  readback has landed and after a reallocation or release. Same threading as GetDrawArgs. */
	bool GetShadowDrawArgs(int32 ArgSetIndex, FCSGpuDrawArgs& OutArgs) const;

	/** Advances when a readback publishes new arg sets; 0 until the first publication. Edits that
	 *  leave the args alone retain both the mirror and this serial. Geometry consumers must also
	 *  compare GetContentSerial(): unchanged counts do not imply unchanged vertices or indices. */
	uint32 GetDrawArgsPublishSerial() const;

	/** Every executed owned edit except an attribute-only one (CityEditGpu M1, see the file header): what the BLAS and the
	 *  shadow depth are built from may have changed, draw args or not. Thread-safe to read. */
	uint32 GetContentSerial() const;
	/** Every executed attribute-only edit: colours (or other vertex attributes) changed, the geometry did not. Thread-safe. */
	uint32 GetAttributeSerial() const;
	void MarkContentChanged(bool bAttributesOnly = false); // render thread, after the edit's graph executes

	/** Adds a copy of the whole IndirectArgs buffer to GraphBuilder and registers this set with
	 *  the end-of-frame pump. Unchanged args keep the published counts or the copy already in
	 *  flight; an allocation with neither still requests its initial copy. Changed args supersede an
	 *  in-flight copy and mark the published counts as behind (GetDrawArgs answers false) while they
	 *  stay up for the shadows (GetShadowDrawArgs). Render thread, inside an owned edit graph.
	 *  While nobody reads the mirror (IsDrawArgsMirrorWanted) it copies nothing: changed args still mark the counts behind
	 *  and abandon a copy on its way, which would land counts this edit replaces (CityEditGpu M4). */
	void RequestDrawArgsReadback(FRDGBuilder& GraphBuilder, FRDGBufferRef IndirectArgsBuffer, bool bArgsChanged = true);

	/** Whether anything reads the mirror. Written by UCSMesh from the game thread (AddDrawArgsMirrorReader), read on the
	 *  render thread by every edit's RequestDrawArgsReadback, hence atomic. Off by default. */
	void SetDrawArgsMirrorWanted(bool bWanted) { bDrawArgsMirrorWanted.store(bWanted, std::memory_order_relaxed); }
	bool IsDrawArgsMirrorWanted() const { return bDrawArgsMirrorWanted.load(std::memory_order_relaxed); }

	/** A reader arrived: asks for the copy the edits since the last one skipped, in a graph of its own, unless the published
	 *  counts are current or a copy is already on its way. Render thread, no flush; UCSMesh enqueues it. */
	void RequestDrawArgsReadbackNow(FRHICommandListImmediate& RHICmdList);

	/** Copies of the args this set has asked the GPU for, a superseding one included. Thread-safe; for tests. */
	uint32 GetDrawArgsCopyCount() const;

	/** Publishes a completed readback, or does nothing if it has not landed. Returns true when
	 *  nothing is in flight any more (published or abandoned) and the pump may forget this set.
	 *  Render thread only — the readback's Lock() goes through the immediate command list. */
	bool TryPublishDrawArgs();

	/** Forgets the published counts and abandons any readback in flight. Called wherever the arg
	 *  sets stop meaning what they meant (reallocation, release), because there the index buffer
	 *  itself changed and a count left over would index whatever the new buffers hold. Render thread. */
	void DiscardDrawArgs();

	/** Registers the standard triangle streams: the seven the render base uses, plus a
	 *  per-triangle material-id stream, and with vertex colours included in the readback
	 *  set. Records InNumIndirectDraws as the mesh's draw count. Replaces any previous
	 *  declaration. Does not allocate; call AllocateBuffers() after setting the capacities. */
	void AddStandardTriangleStreams(uint32 InNumIndirectDraws = 1);

	/** The standard set's descriptors, the two forced extras included (material ids: every CSMeshOps operator needs them;
	 *  colour readback: a mesh that is saved wants its colours). The one place they are stated: a layout rebuilt from a copy
	 *  of these options would drift from it, and a drifted standard stream is refused as a duplicate of the real one, which
	 *  refuses the whole layout (2026-10-24 review G3-27). */
	static void BuildStandardStreamDescs(TArray<FCSGpuStreamDesc>& OutDescs, uint32 InNumIndirectDraws = 1, uint32 NumTexCoordSets = 1);

	/** Allocates a pooled buffer for every registered stream from the current capacities.
	 *  Render thread only. Existing buffers are dropped without copying — UCSMesh's capacity
	 *  and layout entry points are what preserve contents across a reallocation. */
	void AllocateBuffers();

	/** Drops every pooled buffer. Render thread only. */
	void ReleaseBuffers();

	/** The buffers changed identity: bumps AllocationGeneration and drops the section table.
	 *  Every path that allocates or frees ends here, so neither can be forgotten — a consumer
	 *  that missed the generation bump keeps drawing from freed buffers, and a section table
	 *  that outlived its arg sets draws garbage. */
	void MarkBuffersChanged();

	bool IsAllocated() const;

	/** Index into Streams, or INDEX_NONE. (Role, TexCoordIndex) is how every consumer of this
	 *  set addresses a stream. */
	int32 FindStreamIndex(ECSGpuStreamRole Role, uint8 Index = 0) const;

	const FStream* FindStream(ECSGpuStreamRole Role, uint8 Index = 0) const;

	/** Total VRAM held by the allocated streams. Derived from the descriptors and capacities
	 *  rather than queried, so it is safe to call from the game thread. */
	int64 GetAllocatedBytes() const;

	/** What the declared stream set would cost at those capacities, allocated or not. The
	 *  pre-flight twin of GetAllocatedBytes: the budget has to be consulted before the
	 *  allocation exists, not after. Game-thread safe for the same reason. */
	int64 GetRequiredBytes(uint32 InVertexCapacity, uint32 InIndexCapacity) const;

	/** Only cleans up the arg-count readback. The pooled buffers are dropped by ReleaseBuffers()
	 *  and by the TSharedPtr's own render-thread destruction — this destructor adds no rule of
	 *  its own about which thread frees them. */
	~FCSMeshResident();

private:
	/** In flight, or null. Owned and touched on the render thread alone: FRHIGPUBufferReadback's
	 *  Lock() runs through the immediate command list, which is why the gather threads read the
	 *  published array instead of polling this. */
	FRHIGPUBufferReadback* DrawArgsReadback = nullptr;

	/** Published arg sets, one per DrawIndexedIndirect set. Written by the pump on the render
	 *  thread and read from the mesh-element gather on task threads, which is what the lock is
	 *  for — an unsynchronised TArray would be read while a reallocation resizes it. */
	mutable FCriticalSection PublishedDrawArgsLock;
	TArray<FCSGpuDrawArgs> PublishedDrawArgs;
	uint32 DrawArgsPublishSerial = 0;   // under PublishedDrawArgsLock; see GetDrawArgsPublishSerial
	uint32 ContentSerial = 0;          // same lock; independent of asynchronous count publication
	uint32 AttributeSerial = 0;        // same lock; see GetAttributeSerial
	uint32 DrawArgsCopyCount = 0;      // same lock; see GetDrawArgsCopyCount
	// Same lock: PublishedDrawArgs are the mesh's own (no edit has rewritten the args since they
	// landed). False while they are kept up only for the shadows (GetShadowDrawArgs).
	bool bPublishedDrawArgsCurrent = false;

	/** See SetDrawArgsMirrorWanted. */
	std::atomic<bool> bDrawArgsMirrorWanted{ false };
};

/**
 * A mesh's declared stream set: the standard resident streams plus whatever a consumer needs
 * on top of them.
 *
 * The standard extras (per-triangle material ids, vertex-colour readback) are deliberately not
 * configurable here. Every operator in CSMeshOps requires the material-id stream, so a resident
 * set declared without it would not fail at declaration time — it would fail at the first
 * operator, which is much further from the mistake.
 */
struct FCSMeshStreamLayout
{
	/** DrawIndexedIndirect arg sets to size the IndirectArgs stream for: one per LOD for the
	 *  instanced path, one per section for the section builder. 1 keeps the single whole-mesh
	 *  draw every mesh has by default. */
	uint32 NumIndirectDraws = 1;

	/** Appended after the standard set, in order. Each must use a (Role, TexCoordIndex) pair no
	 *  standard stream already holds; AuxVertex slot 0 is the material-id stream. */
	TArray<FCSGpuStreamDesc> ExtraStreams;

	/**
	 * UV 组数。1（默认）= 今天的形态，逐位不变；2 = 房子墙那种"UV0 贴图 + UV1 传解析场"。
	 * 加宽的是同一条 TexCoord 流（交错），不是新增一条 —— 理由见 FStandardStreamOptions。
	 * 只有真正需要的 mesh 才声明，别人不为它付显存。
	 */
	uint32 NumTexCoordSets = 1;
};

/**
 * One already-declared stream's new element count, for UCSMesh::ResizeStreamsSync.
 *
 * The stream is named the way every other consumer of this set names one — by its (Role, SlotIndex)
 * pair, which is what FCSMeshResident::FindStream and FCSMeshEditContext::Find key on. ElementCount
 * is the whole count: only Fixed-CountSource streams can be resized this way, so nothing multiplies
 * it by a capacity afterwards.
 */
struct FCSMeshStreamResize
{
	ECSGpuStreamRole Role = ECSGpuStreamRole::AuxVertex;
	uint8 SlotIndex = 0;
	uint32 ElementCount = 0;
};

/**
 * One edit's view of the resident set: every stream already registered into the graph.
 *
 * Operators receive this instead of the raw FRDGBuilder so that (a) they never register an
 * external buffer themselves and (b) the per-role final access state is restored by the
 * framework rather than by each operator remembering to. A stream left in RDG's default
 * epilogue state (SRVMask) is illegal for index / indirect use, and the symptom — "the
 * component stopped drawing after some operator ran" — is nearly impossible to trace back.
 */
struct COMPUTESHADERGENERATOR_API FCSMeshEditContext
{
	/**
	 * Which of the two sanctioned edit paths built this context. Two things depend on it, and
	 * neither can be decided per operator, because both follow from who owns the graph.
	 */
	enum class EKind : uint8
	{
		/** UCSMesh::EditMeshSync. The edit owns the FRDGBuilder and executes it, with the game
		 *  thread blocked on the flush until it has: RDG's epilogue is therefore the last thing
		 *  that happens before anything can read the streams, and that same flush is what fences
		 *  the resident set's game-thread-read fields. */
		OwnedGraph,
		/** UCSMesh::EditMeshAsync. Owns and executes its own graph exactly like OwnedGraph — same
		 *  registration, same access-state restoration — but the game thread does NOT block on the
		 *  flush. That one difference moves the whole lifetime burden onto the caller: the operator
		 *  callable and everything it reads must be OWNED by the edit (moved into it), never
		 *  borrowed from the caller's stack, because that stack is gone by the time the graph runs.
		 *  Counts published here are only visible to the game thread once the completion callback
		 *  fires — that callback, not this function's return, is the fence. */
		OwnedGraphAsync,
		/** FCSMeshRenderThreadEdit. The edit shares a graph somebody else owns and executes.
		 *  Nothing is fenced, and the passes that read these streams — the draw itself — are later
		 *  passes IN that graph, so an epilogue transition would land after them. */
		BorrowedGraph,
	};

	/**
	 * InStreamMask：第 i 位为 1 才登记 Resident.Streams[i]（下标 ≥ 64 的恒登记）。默认全登记。
	 * 没登记的流在这次编辑里不存在 —— Find 返回空、收尾时也不碰它 —— 它停在上一次编辑留给它的访问状态上，
	 * 那正是它平时该在的状态，所以"只登记要用的"是安全的。给每帧都跑的借图编辑用（实例路的剔除）：
	 * 几百个代理各登记十几条根本不碰的流，建图时间就花在这上面。
	 */
	FCSMeshEditContext(FRDGBuilder& InGraphBuilder, FCSMeshResident& InResident, EKind InKind = EKind::OwnedGraph, uint64 InStreamMask = ~0ull);

	FRDGBuilder& GraphBuilder;
	FCSMeshResident& Resident;

	/** Parallel to Resident.Streams. */
	TArray<FRDGBufferRef> StreamBuffers;

	EKind GetKind() const { return Kind; }

	/**
	 * Restores every registered stream's per-role final access state: the single implementation of
	 * the rule this whole layer exists to enforce. Called for you — by EditMeshSync at the end of
	 * the edit and by ~FCSMeshRenderThreadEdit — and never by an operator.
	 *
	 * How it applies the state is the one thing EKind changes. An owned graph asks RDG for it in
	 * the epilogue (SetBufferAccessFinal); a borrowed graph takes the transition immediately
	 * (UseExternalAccessMode), because the draw that reads these streams is a later pass in that
	 * same graph and an epilogue transition would reach it after the fact — which is to say never.
	 */
	void RestoreStreamAccess();

	FRDGBufferRef Find(ECSGpuStreamRole Role, uint8 Index = 0) const;
	FRDGBufferRef FindBySemantic(ECSGpuMeshSemantic Semantic) const;

	FRDGBufferRef Positions() const { return Find(ECSGpuStreamRole::Position); }
	FRDGBufferRef Tangents() const { return Find(ECSGpuStreamRole::TangentBasis); }
	FRDGBufferRef TexCoords() const { return Find(ECSGpuStreamRole::TexCoord); }
	FRDGBufferRef Colors() const { return Find(ECSGpuStreamRole::Color); }
	FRDGBufferRef Indices() const { return Find(ECSGpuStreamRole::Index); }
	FRDGBufferRef IndirectArgs() const { return Find(ECSGpuStreamRole::IndirectArgs); }
	FRDGBufferRef Counters() const { return Find(ECSGpuStreamRole::MeshCounters); }
	FRDGBufferRef MaterialIds() const { return FindBySemantic(ECSGpuMeshSemantic::MaterialId); }

	/** Every standard stream above is registered. Always so in UCSMesh's own edits (EditMeshSync, EditMeshAsync,
	 *  AllocateAndEditAsync): they run only on an allocated mesh, whose streams always include the standard set
	 *  (BuildStandardStreamDescs), and register all of them; an edit given a narrower InStreamMask need not have them. */
	bool HasStandardStreams() const
	{
		return Positions() && Tangents() && TexCoords() && Colors() && Indices() && MaterialIds() && Counters() && IndirectArgs();
	}

	// -------------------------------------------------------------------------
	// Game-thread-read state an operator publishes: the section table, the conservative world
	// bounds and the known counts. The resident set's copies are read from the game thread with
	// no lock, so an operator never writes them directly — it goes through the calls below, and
	// what they do depends on who owns the graph (2026-09-07 review B2):
	//   OwnedGraph       — EditMeshSync's flush fences the game thread; the write goes through.
	//   OwnedGraphAsync  — nothing blocks the game thread; the write is STAGED here and applied
	//                      by the completion hop, which already runs on the game thread, before
	//                      Generation moves and OnMeshChanged fires.
	//   BorrowedGraph    — refused with a warning: a per-frame render pass has neither a flush nor
	//                      a completion hop behind which to publish anything.
	// -------------------------------------------------------------------------

	/** The bounds this edit will leave behind: the staged value when one is pending, else the
	 *  resident set's. Read-modify-write operators (transforms, displacement) start from this. */
	FBox GetWorldBounds() const;

	/** Publishes conservative world bounds. Operators that move or add geometry must widen them. */
	void SetWorldBounds(const FBox& Bounds);

	/** Drops the section table: the arg sets it described are being rewritten (every
	 *  counter-writing pass). The draw falls back to one whole-mesh batch from arg set 0. */
	void InvalidateSections();
	bool HaveDrawArgsChanged() const { return bDrawArgsChanged; }

	/**
	 * Publishes the section table that the arg sets this edit wrote describe, with the edit: behind the flush of a
	 * synchronous edit, from the completion hop of an asynchronous one, right before OnMeshChanged fires. A consumer woken
	 * by the edit finds the new table rather than none. Dropped in the edit and published once it has landed instead
	 * (UCSMesh::SetSections), a mesh written in place is seen with no table in between, and a bound component rebuilds
	 * its proxy for that and again for the table (CityEditGpu A9). A later InvalidateSections in the same edit drops it
	 * again. A table longer than the mesh's arg sets is refused with a warning (none is published); refused for a borrowed
	 * graph too.
	 */
	void SetSections(const TArray<FCSMeshSection>& InSections);

	/** Record counts the operator knows exactly. Leave alone when only the GPU knows. */
	void SetKnownCounts(int32 VertexCount, int32 IndexCount);

	/** Marks the counts unknown; the next GetTriangleCountSync() will read the GPU. */
	void InvalidateKnownCounts();

	/**
	 * Declares that the passes this operator adds write vertex attributes only (colours; tangents, UVs, aux streams), never
	 * positions, indices, counts or args (CityEditGpu M1). Call it when the passes are added. What the declaration buys is set
	 * out in the file header: an edit that is attribute-only moves the attribute serial instead of the content serial, so the
	 * BLAS stays and the shadow pages are not invalidated. It is checked rather than trusted: IsAttributeOnly also wants no
	 * geometry stream written by any pass in the edit and no args, bounds, counts or sections published by it.
	 */
	void DeclareAttributeWrites() { bDeclaredAttributeWrites = true; }

	/** Whether the edit so far is attribute-only (see DeclareAttributeWrites). Render thread, before the framework's own
	 *  passes are added; CSMesh_FinalizeGraph asks it once the operator has run. */
	bool IsAttributeOnly() const;

	/** What an OwnedGraphAsync edit has staged so far. UCSMesh::EditMeshAsync copies it out of the
	 *  context once the graph has executed and applies it from the game-thread completion hop. */
	struct FStagedPublish
	{
		TOptional<FBox> WorldBounds;
		bool bInvalidateSections = false;
		// SetSections: applied after the drop.
		TOptional<TArray<FCSMeshSection>> Sections;
		bool bSetKnownCounts = false;
		int32 KnownVertexCount = INDEX_NONE;
		int32 KnownIndexCount = INDEX_NONE;

		/** Writes the staged state into the resident set. Game thread. */
		void ApplyTo(FCSMeshResident& InResident) const;
	};
	const FStagedPublish& GetStagedPublish() const { return Staged; }

	/** Holds a non-RDG view alive until the graph has executed. SHADER_PARAMETER_SRV does not
	 *  take a reference, and the graph runs after the operator lambda has returned — so an
	 *  SRV created on the operator's stack would be dead by the time the pass reads it. */
	void KeepAliveResource(const FShaderResourceViewRHIRef& View);

private:
	TArray<FShaderResourceViewRHIRef> KeepAliveViews;
	EKind Kind = EKind::OwnedGraph;
	FStagedPublish Staged;
	bool bDrawArgsChanged = false;
	// See DeclareAttributeWrites. Bounds, counts or a section table published: geometry, whatever was declared.
	bool bDeclaredAttributeWrites = false;
	bool bPublishedGeometry = false;
};

/**
 * The second sanctioned way to write the resident streams: an edit inside a graph the CALLER owns,
 * on the render thread.
 *
 * UCSMesh::EditMeshSync is the first and covers everything the game thread drives — it builds its
 * own FRDGBuilder, runs the operator, restores the access states, executes and blocks. A per-frame
 * render pass can do none of that: it is already inside the renderer's graph, which it must neither
 * execute nor flush. Without this the only way out was to write the streams directly and restore
 * the access states by hand, which is the same load-bearing rule maintained in two places — and the
 * copy that drifts is the one nothing reports, because a stream left in RDG's default epilogue
 * (SRVMask) is illegal for index / indirect use and simply stops working.
 *
 * Scope it around the passes and let it close before the caller executes:
 *
 *     FCSMeshRenderThreadEdit Edit(GraphBuilder, *Resident);
 *     FRDGBufferRef Args = Edit->IndirectArgs();
 *     ... add passes ...
 *                                  // ~FCSMeshRenderThreadEdit restores every stream's access state
 *
 * What it must not touch is the resident set's game-thread-read state. The known counts, the
 * section table and the world bounds are refused by the context's publish calls; Generation and
 * the OnMeshChanged broadcast are simply not its business — nothing fences a render-thread write of
 * them against the game thread reading them, and no consumer expects any of them to move per frame.
 * A render-thread edit changes what is IN the buffers, never what the object says about them.
 */
struct COMPUTESHADERGENERATOR_API FCSMeshRenderThreadEdit
{
	/** InStreamMask 见 FCSMeshEditContext 的构造函数：只登记要用的那几条流。默认全登记。 */
	FCSMeshRenderThreadEdit(FRDGBuilder& InGraphBuilder, FCSMeshResident& InResident, uint64 InStreamMask = ~0ull);
	~FCSMeshRenderThreadEdit();

	// Non-copyable: two scopes over one edit would restore the access states twice, the first time
	// while passes that still write those streams are yet to be added.
	FCSMeshRenderThreadEdit(const FCSMeshRenderThreadEdit&) = delete;
	FCSMeshRenderThreadEdit& operator=(const FCSMeshRenderThreadEdit&) = delete;

	FCSMeshEditContext* operator->() { return &Context; }

private:
	FCSMeshEditContext Context;
};

using FCSMeshResidentRef = TSharedPtr<FCSMeshResident, ESPMode::ThreadSafe>;

/**
 * Readback lifted off the scene proxy.
 *
 * The counter read and the descriptor-driven stream loop used to act on a live
 * FCSGpuMeshSceneProxy, which meant a mesh that was not currently being rendered could not
 * be read back or saved at all. Both now act on a plain FCSMeshResident, and the only entry
 * point is UCSMesh::ReadbackMeshSync: a render component has no readback of its own — read
 * the mesh it draws.
 *
 * Each of these blocks the game thread once (one counted flush): the copies, the wait for the GPU
 * and the reads are a single render command, which the flush behind it fences. Render commands run
 * in order, so nothing is gained by waiting for the copy to be recorded before asking for the read.
 */
namespace CSMeshReadback
{
	/** One buffer ReadGraphSync copies back: its first Bytes, into Dest (the caller's memory, at least Bytes long). */
	struct FGraphRead
	{
		FRDGBufferRef Buffer = nullptr;
		uint32 Bytes = 0;
		void* Dest = nullptr;
	};

	/**
	 * The blocking readback the module's consumers share (CityEditGpu M3, review G3-05): Record runs on the render thread,
	 * adds whatever passes produce what is to be read to the graph it is handed, and names those buffers in OutReads; the
	 * graph executes with a copy of each, the GPU is waited for once, and every copy lands in its Dest. One render command
	 * behind one counted flush. A resident stream (or any external buffer) Record registers has to be put back in the state
	 * its owner expects (CSGpuMeshStreams::SetStreamAccessFinal, which acts at the end of the graph, so where Record calls it
	 * does not matter). True when Record named at least one buffer and every copy landed whole; false may leave a Dest with
	 * part of a copy. Game thread; blocks. Record is a view and may capture the caller's stack: the flush fences it.
	 */
	COMPUTESHADERGENERATOR_API bool ReadGraphSync(const TCHAR* Name, TFunctionRef<void(FRDGBuilder& GraphBuilder, TArray<FGraphRead>& OutReads)> Record);

	/** Reads the two-uint MeshCounters stream (through ReadUintBufferSync). Game thread; blocks on
	 *  the GPU, one flush. */
	COMPUTESHADERGENERATOR_API bool ReadCountersSync(
		const FCSMeshResident& Resident, uint32& OutVertexCount, uint32& OutIndexCount);

	/** Reads every readback stream into a CPU snapshot, as far as the counters say: the counts and
	 *  the streams sized by them in one render command. Game thread; blocks on the GPU, one flush.
	 *  Does not fill OutMeshData.Materials — the resident set carries ids, not materials. */
	COMPUTESHADERGENERATOR_API bool ReadbackResidentSync(
		const FCSMeshResident& Resident, FCSGpuMeshCPUData& OutMeshData);

	/**
	 * **诊断 / 验收专用**：回读任意 uint32 buffer 的前 NumUints 个元素。游戏线程；**阻塞**（one flush）。
	 *
	 * 为什么要有这么一条"什么 buffer 都能读"的通路：本项目栽过三次"CPU 侧断言全绿、画面是错的"，
	 * 其中最难看见的一类是**陈旧的 GPU 计数器** —— CPU 记录说 0，而 GPU 上那个被剔除 pass /
	 * indirect draw 真正消费的计数器还留着上一代的值，于是画面上东西还立着。判据只能是
	 * "把那个计数器本身读出来"，而它可能是 producer 自持的 pooled buffer（GPU 实例源的 Counter），
	 * 也可能是 resident 集合里的 IndirectArgs —— 两者没有共同的宿主对象，所以入口开在这里。
	 *
	 * FinalAccessRole 决定读完把 buffer 放回哪个访问状态：回读要 CopySrc，而这些 buffer 平时
	 * 分别停在 SRVMask（实例计数器，`AuxVertex`）或 IndirectArgs 上 —— **不放回去，下一帧的
	 * 剔除 pass / 间接绘制会在错误的状态上撞见它们**（既有的石阶回读就是这么写的）。
	 *
	 * A call of ReadGraphSync (one flush). OffsetBytes (a multiple of 4): where the uints start, as a GPU instance source's count in
	 * its rows (FCSGpuInstanceSourceGPU::CounterOffset); they are copied out of the buffer first.
	 *
	 * True means OutValues holds exactly NumUints values, so a caller needs no length check of its own. False leaves OutValues
	 * empty, and is what an invalid Buffer gets (no flush, so a caller need not test the buffer first), as do NumUints == 0, an
	 * OffsetBytes that is not a multiple of 4, a call off the game thread and a readback that did not complete.
	 */
	COMPUTESHADERGENERATOR_API bool ReadUintBufferSync(
		const TRefCountPtr<FRDGPooledBuffer>& Buffer, uint32 NumUints,
		ECSGpuStreamRole FinalAccessRole, TArray<uint32>& OutValues, uint32 OffsetBytes = 0);
}

DECLARE_MULTICAST_DELEGATE_OneParam(FOnCSMeshChanged, UCSMesh*);

/**
 * GPU-resident mesh object. Holds the retained buffer set, a material table, and the change
 * event render components listen to. Every mutation goes through EditMeshSync.
 *
 * Transient by default: GPU data does not survive a level reload, so nothing here is
 * serialized except the material table (which must be a UPROPERTY — the resident set is not
 * reflected, so the object shell is the only thing keeping those materials alive) and the
 * memory-policy knobs below, which are settings rather than data.
 */
UCLASS(BlueprintType)
class COMPUTESHADERGENERATOR_API UCSMesh : public UObject
{
	GENERATED_BODY()

public:
	UCSMesh();

	/** Material table indexed by the per-triangle material-id stream.
	 *
	 *  Writing an element directly (Materials[i] = X) changes what the mesh *should* draw with
	 *  but fires no change event, so a bound render component keeps its already-resolved batch
	 *  materials and goes on drawing the old one. Element assignment on a TArray UPROPERTY
	 *  cannot be intercepted, so the notification has to be the caller's move: go through
	 *  SetMaterial, or call NotifyMaterialsChanged after a batch of direct writes. */
	UPROPERTY(BlueprintReadWrite, Category = "CS GpuMesh")
	TArray<TObjectPtr<UMaterialInterface>> Materials;

	/** Assigns one slot and broadcasts. Grows the table when Index is past the end, so a producer
	 *  can fill slots in any order. Negative Index is ignored. */
	UFUNCTION(BlueprintCallable, Category = "CS GpuMesh")
	void SetMaterial(int32 Index, UMaterialInterface* Material);

	/** Announces that Materials was edited in place. The escape hatch for callers that write the
	 *  array directly — including Blueprint, which can assign the whole array in one node. */
	UFUNCTION(BlueprintCallable, Category = "CS GpuMesh")
	void NotifyMaterialsChanged();

	// -------------------------------------------------------------------------
	// Memory policy
	//
	// Every allocation (AllocateSync, EnsureCapacitySync, AllocateAndEditAsync) is checked against
	// what the device can spare before it is made. These settings drive that pre-flight for the
	// object itself, in the shape AComputeShaderMeshGenerator established for the box-scene
	// pipelines.
	// -------------------------------------------------------------------------

	/** Pre-flights every allocation against the device's free VRAM. Off allocates blind, which
	 *  on an over-committed device means a driver-level failure instead of a refusal. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS GpuMesh|Memory Budget")
	bool bCheckGpuMemoryBudget = true;

	/** Fraction of the free VRAM one mesh may claim. The rest covers RDG pooling, the transient
	 *  buffers the operators allocate on top of the resident set, and driver overhead. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS GpuMesh|Memory Budget", meta = (ClampMin = "0.05", ClampMax = "1.0"))
	float GpuMemoryBudgetSafetyRatio = 0.7f;

	/** How much slack ShrinkCapacitySync tolerates before it reallocates: 0.5 means "shrink
	 *  once the allocation is more than 1.5x what the mesh needs". This is the hysteresis that
	 *  keeps a mesh whose size oscillates — a road rebuilt a few hundred vertices shorter, then
	 *  longer again — from reallocating and copying itself on every single rebuild. Zero turns
	 *  that off and shrinks on any surplus at all. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS GpuMesh|Memory Budget", meta = (ClampMin = "0.0"))
	float ShrinkSlackRatio = 0.5f;

	//~ UObject interface
	virtual void PostInitProperties() override;
	virtual void BeginDestroy() override;

	// -------------------------------------------------------------------------
	// Readers of the draw-args mirror (CityEditGpu M4)
	//
	// The mirror (FCSMeshResident::GetDrawArgs / GetShadowDrawArgs and the publish serial) is read for the virtual shadow
	// maps, the BLAS, the Lumen capture batches and the lighting refresh, all of them by a UCSMeshRenderComponent drawing the
	// mesh. Nothing else reads it: the instanced leaf's proxy builds neither BLAS nor capture batches, and a mesh no
	// component draws (a boolean's or a Nanite cut's intermediate, an HLOD build's) has no reader at all. So a mesh's edits
	// copy their args back only while it has a reader: the component that binds it (it adds itself on binding, removes itself
	// on letting go), or the component it was made in (its Outer), which made it to be drawn there and writes it before it
	// binds it. Turning the mirror on over an allocation asks for the copy then, behind whatever is queued, without a flush.
	// Game thread.
	// -------------------------------------------------------------------------

	void AddDrawArgsMirrorReader();
	void RemoveDrawArgsMirrorReader();
	bool IsDrawArgsMirrorRead() const { return DrawArgsMirrorReaders > 0 || bDrawnByOuter; }

	// -------------------------------------------------------------------------
	// Object-level state
	// -------------------------------------------------------------------------

	/** Empties the mesh while keeping the allocation, as UDynamicMesh::Reset does: the
	 *  counters go to zero, the indirect args draw nothing, and the section table goes with
	 *  them (it describes geometry that no longer exists). Blocks (render flush). */
	UFUNCTION(BlueprintCallable, Category = "CS GpuMesh")
	void Reset();

	/** Frees the GPU buffers outright. The object stays usable; the next operator that
	 *  needs capacity reallocates. Blocks (render flush). */
	UFUNCTION(BlueprintCallable, Category = "CS GpuMesh")
	void ReleaseSync();

	/**
	 * 不阻塞地把显存还回去：整套常驻集合交给渲染线程，排在已入队的命令之后释放（与 BeginDestroy
	 * 同一跳）。对象照样可用 —— 下一个要容量的算子会建一套新的；流布局是逐套的，调用方下次上传前
	 * 照常声明（EnsureTexCoordSets 等）即可。
	 *
	 * 先广播 OnMeshChanged 再交出去：绑着的组件据此重建代理，代理的销毁因此排在释放**之前**
	 * （代理借用的正是这几条流）。
	 *
	 * 有异步编辑在途时拒绝（返回 false）：那次编辑的游戏线程尾巴还攥着这套集合，交出去的话最后一份
	 * 引用可能落在游戏线程上，而 ~FCSMeshResident 要删的回读只能在渲染线程碰。被拒的调用方什么都
	 * 不用做 —— 对象被回收时 BeginDestroy 照样会放。
	 */
	bool ReleaseDeferred();

	/** Game-thread approximation: true when nothing is allocated, or when the last operator
	 *  stated a zero count. Never touches the GPU, so it can be wrong right after an operator
	 *  whose output size only the GPU knows — use GetTriangleCountSync() when it matters. */
	UFUNCTION(BlueprintPure, Category = "CS GpuMesh")
	bool IsEmpty() const;

	/** Reads the GPU-decided triangle count back. This is a full GPU stall (flush + readback),
	 *  which is why the name says Sync; do not call it per frame. Returns 0 when unallocated. */
	UFUNCTION(BlueprintCallable, Category = "CS GpuMesh")
	int32 GetTriangleCountSync();

	/** Same stall as GetTriangleCountSync, reporting both counts. */
	bool GetCountsSync(uint32& OutVertexCount, uint32& OutIndexCount);

	/** Conservative world bounds maintained by the operators. No GPU access. */
	UFUNCTION(BlueprintPure, Category = "CS GpuMesh")
	FBox GetWorldBoundsApprox() const;

	UFUNCTION(BlueprintPure, Category = "CS GpuMesh")
	int32 GetVertexCapacity() const;

	UFUNCTION(BlueprintPure, Category = "CS GpuMesh")
	int32 GetIndexCapacity() const;

	/** Bumped by every completed edit; render consumers use it to detect staleness. */
	uint32 GetGeneration() const;

	// -------------------------------------------------------------------------
	// Editing
	// -------------------------------------------------------------------------

	/**
	 * The game thread's mutation entry point. Runs EditFunc on the render thread inside one
	 * FRDGBuilder with every resident stream already registered, restores the per-role
	 * access states, executes, then broadcasts OnMeshChanged on the game thread.
	 *
	 * Synchronous, matching the existing contract for this subsystem (a flush fence is what
	 * makes it safe for the game thread to hand raw pointers to the render thread). Game
	 * thread only. Returns false when the mesh has no allocation to edit.
	 *
	 * A render pass already inside somebody else's graph cannot use this — it would have to
	 * flush the thread it is running on. FCSMeshRenderThreadEdit is that caller's entry point,
	 * over the same registration and the same access-state restoration.
	 */
	bool EditMeshSync(TFunctionRef<void(FCSMeshEditContext&)> EditFunc);

	/**
	 * The non-blocking sibling of EditMeshSync, for game-thread callers that must not stall on the
	 * render thread — a generation triggered from the editor UI, where the flush is the whole hitch.
	 * Same registration, same access-state restoration, same one-graph-per-edit shape; only the
	 * fence moves.
	 *
	 * What that costs the caller: EditFunc is OWNED (TFunction, moved in), not a view of a stack
	 * callable, and everything it reads must be owned by it too. A raw pointer into the caller's
	 * frame — the pattern EditMeshSync's flush makes safe — is a use-after-free here. Results come
	 * back through OnComplete, which runs on the game thread after the graph has executed; its bool
	 * is false when the mesh was destroyed before that point. Whatever the operator published
	 * through the context (bounds, section table, known counts) is staged and applied on the game
	 * thread right before Generation moves and OnMeshChanged fires, so a consumer woken by either
	 * already sees it. A synchronous edit issued while one is in flight publishes its own state at
	 * its flush and the staged state lands after it; callers that must not interleave — every mesh
	 * slot in ACSTinyGlade — park behind IsEditInFlight().
	 *
	 * Refused, and OnComplete never runs, when an async edit is already in flight: a second edit
	 * would write the same resident streams while the first is still queued. Render commands are
	 * FIFO, so a LATER EditMeshSync is correctly ordered behind an in-flight async edit — it just
	 * blocks until both have run.
	 *
	 * Game thread only. Returns whether the edit was accepted and recorded, NOT whether it built.
	 */
	bool EditMeshAsync(TFunction<void(FCSMeshEditContext&)> EditFunc, TFunction<void(bool)> OnComplete = nullptr);

	/**
	 * EnsureCapacitySync + EditMeshAsync for a mesh with no GPU allocation yet, with no flush at all:
	 * the render thread allocates the declared streams at this capacity (counters and args zeroed, as
	 * AllocateSync does) right before it records the edit, in the same command. Everything else is
	 * EditMeshAsync's contract — owned EditFunc, OnComplete on the game thread, in flight until then.
	 *
	 * The price of skipping the flush: the allocation's state (the pooled buffers, AllocationGeneration,
	 * the dropped section table) is written on the render thread with nothing fencing the game thread, so
	 * NOTHING may look at this mesh until OnComplete — above all, no render component may draw it (its
	 * CreateSceneProxy reads the buffers). It is for a fresh mesh written in the background and shown
	 * once it has landed: a double buffer for a mesh on screen is a new UCSMesh written this way,
	 * swapped in from OnComplete, and the old one handed back (ReleaseDeferred). Stream layout and the
	 * arg-set count are declared beforehand (EnsureIndirectDrawCapacitySync on an unallocated mesh only
	 * records the declaration).
	 *
	 * Refused (false, nothing changed, OnComplete never runs) as EditMeshAsync is, when the mesh is
	 * already allocated, and when the VRAM pre-flight refuses the allocation (bCheckGpuMemoryBudget).
	 * Game thread only.
	 */
	bool AllocateAndEditAsync(int32 InVertexCapacity, int32 InIndexCapacity, TFunction<void(FCSMeshEditContext&)> EditFunc, TFunction<void(bool)> OnComplete = nullptr);

	/** True between an accepted EditMeshAsync and its completion callback. */
	bool IsEditInFlight() const { return bAsyncEditInFlight; }

	/**
	 * How many times this class has blocked the game thread on the render thread, process-wide.
	 *
	 * Every FlushRenderingCommands the mesh layer performs is counted here — the sync edit path,
	 * the allocation paths, the readbacks. It exists to make the "no device syncs on the
	 * interactive hot path" rule **testable** instead of aspirational: snapshot it, paint a
	 * stroke / re-evaluate N houses, and the delta must be zero. A rule nothing checks is a rule
	 * that quietly comes untrue the next time somebody reaches for a convenient *Sync operator.
	 */
	UFUNCTION(BlueprintPure, Category = "CS GpuMesh|Diagnostics")
	static int64 GetBlockingFlushCount();

	/** Whether the game thread is inside a counted flush now, and how many async-edit landings have been held for one to
	 *  return ("Game-thread work inside a flush" in the file header). Game thread; for tests. */
	static bool IsInsideCountedFlush();
	static int64 GetHeldLandingCount();

	/**
	 * FlushRenderingCommands + one tick of the counter above. **This is the only flush entry point
	 * outside this class that the discipline can see.**
	 *
	 * 踩过的坑：计数器原来只在 CSMesh.cpp 内部自增，而 GPU 缓冲的分配路径
	 * （CSShaperSteps / CSGroundStairs 的 pooled buffer 必须在渲染线程分配、结果要回到游戏线程）
	 * 各自裸调 FlushRenderingCommands ⇒ **走那条路的阻塞对断言完全隐形**。
	 * 断言绿灯于是只证明了"没走 CSMesh 的同步算子"，没证明"没阻塞"。
	 * 任何新的阻塞点都必须走这里，否则等于把这条纪律的唯一自动化防线关掉。
	 *
	 * ⚠️ **走这里不等于"这条路不该阻塞"**。本模块剩下的 31 处（ComputeShaderBasicFunction /
	 * MeshGeneratorLandscapeCapture / ComputeShaderMeshGenerator / ComputeShaderMeshBoolean /
	 * ComputeShaderMeshFill / CSGpuMeshComponent / StaticMeshRenderDataPointSampler /
	 * ComputeShaderCliffGenerate / CSPointBrushActor / CSMeshOps::ComputeWorldBoundsSync）
	 * 绝大多数是离线 / 编辑器工具路径，**本来就该阻塞**，纳入计数**没有也不许改变它们的行为**。
	 * 目的只有一个：让计数器诚实。计数器少数一次，"零阻塞"那几条断言就是在拿一个不完整的
	 * 度量说话 —— 而它们的绿灯正是这条纪律唯一的自动化证据。若某条交互断言因此转红，
	 * 结论是**我们本来就漏数了**，该修的是那条路径，不是把断言放宽。
	 */
	static void CountedBlockingFlush();

	/**
	 * Guarantees at least this much capacity, reallocating and copying the existing contents
	 * across when it has to grow. Capacity is explicit here in a way it never is for a CPU
	 * mesh: the buffers are fixed-size and the counts inside them are decided by the GPU.
	 * Never shrinks — see ShrinkCapacitySync for that. Game thread only; blocks.
	 *
	 * Returns false when the mesh does not end up with the requested capacity, which today
	 * means the VRAM pre-flight refused it (bCheckGpuMemoryBudget). A refusal leaves the
	 * previous allocation untouched and intact: an allocation is refused outright rather than
	 * clamped to what fits, because a clamped capacity is not a smaller mesh — it is the mesh
	 * the caller asked for with its tail silently cut off by whichever operator hit the ceiling.
	 * Callers that can degrade (fewer triangles, a smaller query box) need to know they must.
	 */
	UFUNCTION(BlueprintCallable, Category = "CS GpuMesh")
	bool EnsureCapacitySync(int32 InVertexCapacity, int32 InIndexCapacity);

	/**
	 * The counterpart to EnsureCapacitySync: hands back capacity a regenerated mesh no longer
	 * needs. Roads and vines are rebuilt over and over, and with only a grow path their buffers
	 * ratchet up to the largest version they ever had and stay there for the session.
	 *
	 * Never shrinks below the live counts, and the surviving contents are copied across exactly
	 * as the grow path copies them, so this is not destructive: the request is a floor, not a
	 * truncation. When only the GPU knows the counts (KnownVertexCount / KnownIndexCount are
	 * INDEX_NONE after a scene extraction or a Boolean) bAllowCounterReadback decides between
	 * paying for a counter readback and refusing the shrink. It defaults to reading back,
	 * because the meshes worth shrinking are precisely the ones whose counts are GPU-decided,
	 * and a two-uint readback is small next to the reallocation it gates. Passing false makes
	 * an unknown-count mesh refuse instead — never truncate on a guess.
	 *
	 * Nothing happens unless the surplus exceeds ShrinkSlackRatio; see that property.
	 *
	 * Game thread only; blocks. Returns true only when the buffers were actually reallocated,
	 * which is also exactly when AllocationGeneration moved and bound proxies must rebind.
	 */
	UFUNCTION(BlueprintCallable, Category = "CS GpuMesh")
	bool ShrinkCapacitySync(int32 InVertexCapacity, int32 InIndexCapacity, bool bAllowCounterReadback = true);

	/** What ReserveCount rounds capacities up to: vertices, indices or instances. */
	static constexpr int32 CapacityStep = 4096;

	/**
	 * Capacity with room to grow, for a GPU buffer rewritten while something is dragged: Exact and
	 * half as much again, rounded up to whole CapacitySteps (one at least). A count that moves with
	 * the drag (a road tile's vertices as the road gets longer, a house body's as its footprint grows,
	 * a vine tube's points) then grows by half before the buffer has to be made again, and making it
	 * again is what costs: EnsureCapacitySync flushes and copies, CSMeshWrite makes a new mesh, and with
	 * it a new proxy, BLAS and Lumen card set. The room draws nothing; what is drawn is what the edit
	 * counted.
	 *
	 * Ask for it only when the exact count no longer fits the capacity there is. Asked every time,
	 * the step follows the count and moves as soon as the count passes two thirds of the room, so half
	 * of the room is never used (the vine tube regression of 2026-09-14).
	 *
	 * The mesh layer's since 2026-11-18 (CityEditGpu A9; it was CSShaperSteps::ReserveCount): the house
	 * body slots, the vine tubes, the instance palettes and CSMeshWrite all take this one step.
	 */
	static int32 ReserveCount(int32 Exact)
	{
		const int64 Want = int64(FMath::Max(Exact, 1)) * 3 / 2;
		return int32(FMath::Max<int64>(CapacityStep, FMath::DivideAndRoundUp<int64>(Want, CapacityStep) * CapacityStep));
	}

	// -------------------------------------------------------------------------
	// Stream layout and draw batches
	// -------------------------------------------------------------------------

	/**
	 * Declares the whole stream set: the standard resident streams, any extra streams on top,
	 * and how many DrawIndexedIndirect arg sets the IndirectArgs stream carries.
	 *
	 * Works before the first allocation (the declaration is simply remembered, and the next
	 * allocation builds from it) and on an allocated mesh, which reallocates at the current
	 * capacities and copies every stream whose per-unit stride survived the change. A stream the
	 * layout adds, and a stream whose stride changed (a UV stream widened by EnsureTexCoordSets),
	 * come back zeroed rather than holding the buffer pool's previous tenant; the caller re-uploads
	 * those. Either way the buffers change identity, so AllocationGeneration moves and the section
	 * table is dropped.
	 *
	 * Not a UFUNCTION: FCSGpuStreamDesc is not reflected. Game thread only; blocks. Returns
	 * false, with nothing changed at all, when the layout is rejected (see FCSMeshResident::
	 * AddStream) or when the VRAM pre-flight refuses the reallocation.
	 */
	bool SetStreamLayoutSync(const FCSMeshStreamLayout& Layout);

	/**
	 * Resizes streams the layout already declares, and only those. Each named stream gets a new
	 * buffer at the new element count; every other stream keeps the buffer — and therefore the
	 * contents — it already had.
	 *
	 * The general twin of EnsureIndirectDrawCapacitySync, and the reason a consumer whose extra
	 * streams are sized from a live count no longer has to re-declare its whole layout to change
	 * one of them: SetStreamLayoutSync reallocates and copies EVERY resident stream, base-mesh
	 * geometry included, which for a per-instance buffer that grows with every AddInstance means
	 * the entire mesh is copied so that one aux buffer can get bigger.
	 *
	 * A resized stream comes back ZEROED. Its previous contents are deliberately not carried
	 * across, for two reasons that point the same way: a stream sized from a live count is indexed
	 * by that count (the instanced leaf's visible-instance regions start at Lod * InstanceCapacity),
	 * so surviving bytes would survive at offsets that no longer mean what they meant; and the
	 * streams worth resizing at all are the ones a pass rewrites in full before anything reads
	 * them, which makes a copy pure cost. Zeroed rather than left alone because a buffer straight
	 * out of the pool holds the previous tenant's bytes, and a consumer reading those has no way
	 * to tell that is what it is reading.
	 *
	 * The resize is EXACT — no hysteresis, no rounding up. A stream left larger than asked for
	 * would put the buffer and the CPU-side stride constants that index it out of step, which is
	 * the class of mistake FCSGpuInstancedGpuLayout exists to prevent. Hysteresis belongs to the
	 * caller, which is also the only place that knows how its counts move.
	 *
	 * Only Fixed-CountSource streams qualify. For a PerVertex / PerIndex / PerTriangle stream
	 * ElementsPerUnit is the per-unit stride — a format constant the vertex factory and the
	 * readback both decode by — and its size follows the mesh capacity, so EnsureCapacitySync /
	 * ShrinkCapacitySync are what resize it. IndirectArgs and MeshCounters are refused too: both
	 * are Fixed but both keep bookkeeping outside the descriptor (NumIndirectDraws, which SetSections
	 * is checked against; "two uints", which the counter readback copies verbatim).
	 *
	 * Batched because each call is its own render round trip, and a consumer whose extras all
	 * derive from one number changes all of them at once.
	 *
	 * Buffers change identity, so AllocationGeneration moves and the section table is dropped;
	 * a bound proxy must rebind. Not a UFUNCTION: ECSGpuStreamRole is not reflected. Game thread
	 * only; blocks. Returns false with NOTHING changed when any entry is rejected or the VRAM
	 * pre-flight refuses the total — validated up front, because half an applied resize leaves some
	 * streams sized for the new count and some for the old, and the constants that index them can
	 * only be right for one of the two.
	 */
	bool ResizeStreamsSync(const TArray<FCSMeshStreamResize>& Resizes);

	/** One stream. Same contract as the batch form; prefer that one for streams that change
	 *  together, since each call here costs its own render flush. */
	bool ResizeStreamSync(ECSGpuStreamRole Role, uint8 SlotIndex, int32 NewElementCount);

	/**
	 * Grows only the IndirectArgs stream, to at least NumArgSets DrawIndexedIndirect arg sets.
	 * Just that one buffer is reallocated; the geometry streams and their contents are left
	 * completely alone, which is what lets a section builder run after the geometry is final.
	 *
	 * The new buffer is zeroed before the existing arg sets are copied back into it, so a set
	 * nobody has written yet draws nothing instead of drawing whatever the pool's previous
	 * tenant left in those five uints. Never shrinks. AllocationGeneration moves (the args
	 * buffer a bound proxy holds is gone) and the section table is dropped, so the builder's
	 * order is: grow, fill the args, then SetSections.
	 *
	 * Game thread only; blocks. Returns true when the stream holds that many sets afterwards;
	 * false for an absurd count, since a set count that came out of an unclamped GPU counter
	 * should not be able to ask for gigabytes of arg buffer.
	 */
	UFUNCTION(BlueprintCallable, Category = "CS GpuMesh")
	bool EnsureIndirectDrawCapacitySync(int32 NumArgSets);

	/** Arg sets the IndirectArgs stream currently holds. 1 is the whole-mesh draw. */
	UFUNCTION(BlueprintPure, Category = "CS GpuMesh")
	int32 GetIndirectDrawCount() const;

	/** The draw batches. Empty means one batch over the whole mesh — see FCSMeshSection. */
	UFUNCTION(BlueprintPure, Category = "CS GpuMesh")
	TArray<FCSMeshSection> GetSections() const;

	/**
	 * Publishes the table produced by the material sort. Refused, with nothing changed, when it
	 * is longer than the IndirectArgs stream's arg-set count: section i draws from arg set i,
	 * so a section past the end would issue a draw out of an arg set that does not exist. Call
	 * EnsureIndirectDrawCapacitySync first.
	 *
	 * An empty table restores the single whole-mesh batch. Broadcasts OnMeshChanged, since the
	 * batch list is part of what a render consumer draws. Game thread only.
	 */
	UFUNCTION(BlueprintCallable, Category = "CS GpuMesh")
	bool SetSections(const TArray<FCSMeshSection>& InSections);

	/** Reads the whole mesh back to a CPU snapshot. One blocking readback; editor/save path
	 *  only. Unlike the component-based readback this needs no registered component and no
	 *  live scene proxy — an unrendered UCSMesh can still be saved. */
	bool ReadbackMeshSync(FCSGpuMeshCPUData& OutMeshData) const;

	/** Fired after every completed edit (game thread). */
	FOnCSMeshChanged OnMeshChanged;

	// -------------------------------------------------------------------------
	// Resident access (render side / operator implementations)
	// -------------------------------------------------------------------------

	const FCSMeshResidentRef& GetResident() const { return Resident; }
	FCSMeshResident* GetResidentPtr() const { return Resident.Get(); }

private:
	/** Allocates the declared stream set at the given capacity, discarding any previous one.
	 *  False means the VRAM pre-flight refused it and nothing was allocated. */
	bool AllocateSync(uint32 InVertexCapacity, uint32 InIndexCapacity);

	/** VRAM pre-flight for an allocation of RequestedBytes. False means "do not allocate".
	 *  The peak it actually tests is RequestedBytes plus whatever is already allocated, because
	 *  a reallocation holds both buffer sets at once while it copies between them. A device
	 *  that cannot report its VRAM at all is not a reason to refuse — that case proceeds with a
	 *  log, matching CSGpuMemoryBudget's BudgetUnknown verdict and the pool's refusal to evict
	 *  on a guess. Never prompts: allocations happen inside operators, and a modal dialog per
	 *  operator is not a thing the callers of this API can survive. */
	bool ConfirmGpuMemoryBudget(int64 RequestedBytes, const TCHAR* OperationName) const;

	/** EditMeshAsync's queueing and game-thread hop, its checks passed. bAllocate: the render thread first
	 *  allocates the streams at the capacities already set (AllocateAndEditAsync). */
	void EnqueueAsyncEdit(bool bAllocate, TFunction<void(FCSMeshEditContext&)> EditFunc, TFunction<void(bool)> OnComplete);

	/** The resident set, made if there is none (after a deferred release), with the mirror switch as the readers have it. */
	FCSMeshResident& EnsureResident();

	/** Hands IsDrawArgsMirrorRead() to the resident set; turned on, asks for the copy the unread edits skipped. */
	void ApplyDrawArgsMirror();

	FCSMeshResidentRef Resident;

	/** Set by an accepted EditMeshAsync, cleared by its completion callback. Guards against a
	 *  second async edit writing the same resident streams while the first is still queued. */
	bool bAsyncEditInFlight = false;

	/** See AddDrawArgsMirrorReader. bDrawnByOuter: made inside a UCSMeshRenderComponent (PostInitProperties). */
	int32 DrawArgsMirrorReaders = 0;
	bool bDrawnByOuter = false;
};
