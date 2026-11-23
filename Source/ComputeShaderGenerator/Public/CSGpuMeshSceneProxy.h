#pragma once

// -----------------------------------------------------------------------------
// 光追与 Lumen（原 Docs/GpuMeshRayTracing.md，2026-11-12 并入此处后删除）：
//  - 本工程 Lumen 走硬件光追（r.RayTracing=True、r.Lumen.HardwareRayTracing=1），追的是 TLAS，给 GPU mesh 写距离场没用。
//  - BLAS 的三角数只能来自 CPU（RHI 没有 indirect BLAS build），所以跟着已有的 draw-args 回读镜像按 serial 重建，不新增回读；
//    Index 流的 access 必须含 SRVMask。只有 BLAS 时只遮挡不反弹：代理另给包围盒六面 card + 只给 card 采集用的静态 batch，
//    提供 Lumen surface cache。凹面（窗洞内侧、架空房底）六个方向都看不到，仍发黑（可只对这些命中开 Hit Lighting）。
//  - 2026-11-21（CityEditGpu M1、M4）：泵先比发布 serial 与内容 serial，没变就不收集 args；只改顶点属性（颜色）的编辑
//    只推进属性 serial，BLAS 不重建（命中着色器现读属性）。规则与计数见 CSMesh.h 开头。
//  - 待定：BLAS 构建不计帧预算（见插件根 CityEditGpu_Plan.md 4.1）；每次回读落地整份 card 重采，百万三角地面开销未测；
//    几何超出 card 包围盒换新代理时，新代理的 BLAS 要到帧末才建，这一帧 TLAS 里没有它。
//  - 复跑 A/B 的坑：r.RayTracing.Visualize 是全局 CVar，逐 SceneCapture 的 show flag 隔离不了，debug 与 lumen 要分两次运行。
// -----------------------------------------------------------------------------

#include "CoreMinimal.h"
#include "PrimitiveSceneProxy.h"
#include "LocalVertexFactory.h"
#include "RenderResource.h"
#include "RenderGraphResources.h"
#include "CSGpuMeshTypes.h"

class UPrimitiveComponent;
class UMaterialInterface;
class FRayTracingGeometry;
class FRayTracingInstanceCollector;
class FMaterialRenderProxy;
class FCardRepresentationData;
struct FCSMeshResident;

/**
 * Base scene proxy that draws a GPU-resident mesh directly through the render pipeline: it binds an
 * FLocalVertexFactory (or a leaf's subclass of it) over the streams of a resident set a UCSMesh owns,
 * and submits one FMeshBatch per view in GetDynamicMeshElements. Vertex and index data live only on the
 * GPU; nothing is read back here and no UDynamicMesh is involved.
 *
 * The proxy BORROWS the set and never allocates or generates anything. It takes the set at construction
 * and holds a shared reference to it, so either teardown order is safe (the component first, or the mesh
 * object first); when its render-thread resources are created it adopts the streams it finds there and
 * binds the vertex factory to them, which makes a render-state recreation a rebind. A reallocation of
 * the set (capacity, layout, release) gives the buffers a new identity, and the owning component then
 * replaces the proxy (FCSMeshResident::AllocationGeneration); until it has, the proxy keeps drawing the
 * buffers it adopted. The two leaves are FCSMeshRenderSceneProxy (UCSMeshRenderComponent: one batch per
 * section) and FCSGpuInstancedMeshSceneProxy (a per-frame cull into the set's aux streams). Until
 * 2026-11-21 the base also had a self-hosted mode, in which a leaf registered and generated buffers of
 * its own through two pure-virtual hooks; it had no user left and is gone (review G3-01).
 *
 * Ray tracing: the base also owns a BLAS over the Position and Index streams, so hardware Lumen,
 * ray traced shadows and reflections see the mesh. It is built from the draw-args mirror the
 * resident set publishes (the only CPU copy of a GPU-decided triangle count) by an end-of-frame
 * pump, and rebuilt whenever a new readback lands or a geometry edit runs (not for a colour-only
 * one: CSMesh.h, CityEditGpu M1). See RefreshRayTracingGeometry for the rules.
 *
 * Lumen surface cache: a BLAS alone only occludes. Hardware Lumen shades a ray hit by looking the
 * hit primitive up in its surface cache, and a primitive without mesh cards comes back black —
 * measured 2026-09-11, hits on GPU meshes returned no bounce at all. So the base also hands Lumen
 * a card set (six axis-aligned cards over the local bounds, the skeletal-mesh recipe) and one
 * card-capture batch per draw batch. See DrawStaticElements for why those are static batches that
 * nothing but the card capture ever draws.
 */
class COMPUTESHADERGENERATOR_API FCSGpuMeshSceneProxy : public FPrimitiveSceneProxy
{
public:
	/** InResident: the set to draw, borrowed for the proxy's whole life. Null draws nothing. */
	FCSGpuMeshSceneProxy(const UPrimitiveComponent* Component, UMaterialInterface* InMaterial, const char* DebugName,
		TSharedPtr<FCSMeshResident, ESPMode::ThreadSafe> InResident);
	virtual ~FCSGpuMeshSceneProxy() override;

	// Heap-owned and never copied; the buffer registry (TArray<TUniquePtr<...>>) is move-only,
	// so deleting the copy operations keeps MSVC from trying to synthesise a copy-assignment.
	FCSGpuMeshSceneProxy(const FCSGpuMeshSceneProxy&) = delete;
	FCSGpuMeshSceneProxy& operator=(const FCSGpuMeshSceneProxy&) = delete;

	//~ FPrimitiveSceneProxy interface
	virtual uint32 GetMemoryFootprint() const override;
	virtual void CreateRenderThreadResources(FRHICommandListBase& RHICmdList) override;
	virtual void DestroyRenderThreadResources() override;
	virtual void GetDynamicMeshElements(const TArray<const FSceneView*>& Views, const FSceneViewFamily& ViewFamily,
		uint32 VisibilityMap, FMeshElementCollector& Collector) const override;
	virtual FPrimitiveViewRelevance GetViewRelevance(const FSceneView* View) const override;
	virtual bool CanBeOccluded() const override;
	// GetTypeHash() stays pure-virtual: each concrete proxy must return its own unique hash.

	//~ Lumen surface cache
	/** Six cards over the local bounds, or null while the proxy takes no part in the surface cache.
	 *  Lumen reads this once, when it builds the primitive's card set, and afterwards only moves
	 *  those cards — a proxy whose geometry outgrew them has to be replaced, which is the owning
	 *  component's call (UCSMeshRenderComponent does it when a landed readback finds new bounds). */
	virtual const FCardRepresentationData* GetMeshCardRepresentation() const override;

	/** The card-capture batches: one direct draw per draw batch, counts from the published mirror.
	 *
	 *  Static rather than dynamic because the card capture has no dynamic path at all — it walks
	 *  the primitive's cached static mesh draw commands (LumenSceneCardCapture.cpp:856 in 5.7.4).
	 *  Nothing else draws them: GetViewRelevance never reports static relevance, and every other
	 *  pass only visits a static mesh through that flag (SceneVisibility.cpp:1512).
	 *
	 *  Direct, not indirect, for the same reason the VSM shadow batch is: cached commands go through
	 *  GPU-Scene instance culling, which rebuilds the args from the CPU-side NumPrimitives. While the
	 *  counts are unknown — first readback pending, or an edit in flight — nothing is registered at
	 *  all: an empty capture is replaced on the next refresh, a capture of stale counts over fresh
	 *  indices would bake scrambled triangles into the cards. The engine calls this again on every
	 *  transform update (RendererScene.cpp:5956-5960), which is how a refresh reaches it. */
	virtual void DrawStaticElements(FStaticPrimitiveDrawInterface* PDI) override;

	/** Keeps the card set's bounds in step with the proxy's local bounds. */
	virtual void OnTransformChanged(FRHICommandListBase& RHICmdList) override;

	/** r.CSGpuMesh.SurfaceCache. Any thread. */
	static bool IsSurfaceCacheEnabled();

	/** GetDrawArgsPublishSerial() value the registered card-capture batches were built from;
	 *  0 = none registered. Written from DrawStaticElements, so read it on the render thread
	 *  after the scene has collected the static batches. For tests. */
	uint32 GetSurfaceCacheBatchSerialForTest() const { return SurfaceCacheBatchSerial; }

#if RHI_RAYTRACING
	//~ Ray tracing. Relevance follows WantsRayTracingGeometry(); a leaf that cannot be expressed as
	//  one BLAS instance (the GPU-instanced leaf) opts out there rather than here.
	virtual bool IsRayTracingRelevant() const override { return WantsRayTracingGeometry(); }
	virtual bool HasRayTracingRepresentation() const override { return WantsRayTracingGeometry(); }
	virtual void GetDynamicRayTracingInstances(FRayTracingInstanceCollector& Collector) override;

	/** The current BLAS, or null while no counts are known. Render thread only; for tests. */
	const FRayTracingGeometry* GetRayTracingGeometryForTest() const { return RayTracingGeometry.Get(); }
	/** GetDrawArgsPublishSerial() value the current BLAS was built from; 0 = never built. For tests. */
	uint32 GetRayTracingBuiltSerialForTest() const { return RayTracingBuiltSerial; }
	uint32 GetRayTracingBuiltContentSerialForTest() const { return RayTracingBuiltContentSerial; }
	/** BLAS builds this proxy has made, and the times the pump gathered the draw args for one (it gathers only when the
	 *  publish or content serial moved, CityEditGpu M4). Render thread; for tests. */
	uint32 GetRayTracingBuildCountForTest() const { return RayTracingBuildCount; }
	uint32 GetRayTracingGatherCountForTest() const { return RayTracingGatherCount; }

	/** One pass of the end-of-frame BLAS refresh over every live proxy. Production code reaches it
	 *  only through the OnEndFrameRT pump; tests call it directly because a synchronous test never
	 *  reaches the end of a frame. Render thread only. */
	static void PumpRayTracingGeometries_RenderThread();
#endif

	/** Module start / stop hooks for the end-of-frame BLAS pump. No-ops without RHI_RAYTRACING. */
	static void RegisterRayTracingPump();
	static void UnregisterRayTracingPump();

	/** Submit an indexed GPU-buffer draw for every visible view: the base's one batch, and the section
	 *  leaf's batch per arg set. It never maps or reads either buffer. NumPrimitives is the direct
	 *  draw's count, read only when IndirectArgsBuffer is null; the proxies here always pass the args.
	 *
	 *  ShadowArgs is the escape hatch for virtual shadow maps and is used for NOTHING else. A VSM
	 *  refuses to draw from the args buffer this path normally hands it — its non-Nanite raster
	 *  goes through GPU-Scene instance culling, which substitutes args built on the CPU from
	 *  FMeshDrawCommand::NumPrimitives, and a batch carrying an IndirectArgsBuffer must report
	 *  NumPrimitives as 0. So a shadow-depth view gets a direct-draw batch built from this CPU
	 *  copy of the arg set instead, and every other view keeps the exact GPU-decided indirect
	 *  draw. Pass null (the default) when no copy is available: the shadow batch then falls back
	 *  to the indirect form, which is today's behaviour — correct everywhere except in a VSM. */
	static void SubmitGpuBufferDraw(
		const FPrimitiveSceneProxy& SceneProxy,
		const TArray<const FSceneView*>& Views,
		uint32 VisibilityMap,
		FMeshElementCollector& Collector,
		const FVertexFactory& InVertexFactory,
		FMaterialRenderProxy& MaterialProxy,
		const FIndexBuffer& IndexBuffer,
		EPrimitiveType PrimitiveType,
		uint32 NumPrimitives,
		uint32 MaxVertexIndex,
		bool bCastShadow = false,
		FRHIBuffer* IndirectArgsBuffer = nullptr,
		uint32 IndirectArgsOffset = 0,
		const FCSGpuDrawArgs* ShadowArgs = nullptr);

protected:
	// The pooled-buffer render-resource wrappers live in CSGpuMeshTypes.h so debug geometry
	// (FCSGpuDebugDraw) and non-derived proxies can use the same types; these aliases keep the
	// long-standing member/leaf spelling.
	using FPooledVertexBuffer = FCSPooledVertexBuffer;
	using FPooledIndexBuffer = FCSPooledIndexBuffer;

	// One adopted stream. Heap-allocated (TUniquePtr in the Streams array) so &VB / &IB stay
	// stable for the vertex-factory streams even as the array grows — FVertexStreamComponent
	// stores the FVertexBuffer pointer.
	struct FCSGpuStreamRuntime
	{
		FCSGpuStreamDesc Desc;
		TRefCountPtr<FRDGPooledBuffer> Pooled;
		FShaderResourceViewRHIRef SRV;
		FPooledVertexBuffer VB;
		FPooledIndexBuffer IB;
	};

	// Everything GetDynamicMeshElements needs to describe one draw, filled by BindStreams from the
	// adopted streams; the base reads it every frame. bValid is set exactly when IndexBuffer is,
	// so a draw path tests bValid alone (review G3-08).
	struct FDrawDesc
	{
		// Index buffer to draw with (always indexed). Null leaves bValid false: nothing is drawn.
		FIndexBuffer* IndexBuffer = nullptr;
		// The DrawIndexedIndirect args, arg set i at byte i * 20. Every draw takes its counts from
		// here; a set with no IndirectArgs stream would draw nothing.
		FRHIBuffer* IndirectArgsBuffer = nullptr;
		uint32 MaxVertexIndex = 0;
		bool bValid = false;
	};

	// -------------------------------------------------------------------------
	// Base services callable by leaves
	// -------------------------------------------------------------------------

	/** SRV of an adopted stream (only streams whose desc set SrvFormat have one). */
	FRHIShaderResourceView* GetStreamSRV(ECSGpuStreamRole Role, uint8 Index = 0) const;

	/** One DrawIndexedIndirect arg set as the CPU last saw it; false when it is not known. It lives
	 *  on the resident set, refreshed a few frames behind every edit that rewrites the args and kept
	 *  up meanwhile (FCSMeshResident::GetShadowDrawArgs). Feed it to SubmitGpuBufferDraw's
	 *  ShadowArgs and nowhere else — it is stale by construction, and every pass except a virtual
	 *  shadow map already reads the exact values out of the args buffer. */
	bool GetShadowDrawArgs(int32 ArgSetIndex, FCSGpuDrawArgs& OutArgs) const;

	// -------------------------------------------------------------------------
	// Vertex-factory hooks
	// -------------------------------------------------------------------------

	/** Create the vertex factory this proxy draws with. Called on the render thread from
	 *  InitGpuGeometry, so leaves can return an FLocalVertexFactory subclass with extra
	 *  streams (the instanced leaf returns one that manual-fetches per-instance transforms). */
	virtual TUniquePtr<FLocalVertexFactory> CreateVertexFactory(ERHIFeatureLevel::Type InFeatureLevel, const char* InDebugName) const;

	/** Called once every adopted stream has its SRV but before the vertex factory is given its
	 *  data and initialised — the one point where a leaf can hand its own SRVs to the vertex
	 *  factory it created. */
	virtual void OnStreamsAllocated(FRHICommandListBase& RHICmdList) {}

	/** Whether this proxy's geometry is one mesh drawn once, which is what a BLAS instance can
	 *  express. The GPU-instanced leaf returns false: its buffers hold the source mesh once and the
	 *  instance transforms live in a GPU buffer, so a BLAS built here would put a single phantom
	 *  copy of the source mesh at the component origin. Read at scene-add time and by the pump. */
	virtual bool WantsRayTracingGeometry() const { return true; }

	/** The material of every draw batch, batch i drawing from arg set i — the same split
	 *  GetDynamicMeshElements uses, restated for everything that mirrors those batches outside the
	 *  mesh-element gather: each BLAS segment and each card-capture batch gets the material of the
	 *  batch it stands for. The base draws one batch of Material; a leaf with a section table returns
	 *  one entry per section. Render thread, or the parallel static-mesh gather. */
	virtual void GetBatchMaterials(TArray<FMaterialRenderProxy*, TInlineAllocator<8>>& OutMaterials) const;

	// Shared vertex factory; created by CreateVertexFactory() and configured by the base from
	// the registered streams. Heap-held so leaves can substitute a subclass.
	TUniquePtr<FLocalVertexFactory> VertexFactory;
	const char* VertexFactoryDebugName = "FCSGpuMeshSceneProxy";

	UMaterialInterface* Material = nullptr;
	FMaterialRelevance MaterialRelevance;
	FDrawDesc DrawDesc;

	// The adopted set's capacities. Soup: IndexCapacity == VertexCapacity; indexed (road): independent.
	uint32 VertexCapacity = 0;
	uint32 IndexCapacity = 0;

	// Batch-level flag mirrored from the component; subclasses may flip it before the
	// proxy is registered. Actual shadow casting is still gated by the component's
	// CastShadow / the proxy's shadow relevance.
	bool bBatchCastShadow = true;

	/** The borrowed set, held as the shared reference so either teardown order is safe. The leaves
	 *  read it too (the instanced cull edits it every frame). Its stream table can move on before the
	 *  proxy is replaced (a reallocation); what the proxy draws is the streams it adopted. */
	const TSharedPtr<FCSMeshResident, ESPMode::ThreadSafe> Resident;

private:
	/** Adopts the borrowed set's streams and binds the vertex factory to them (BindStreams). */
	void InitGpuGeometry(FRHICommandListBase& RHICmdList);
	/** Drops this proxy's references to the adopted streams (after the VF is released); the set
	 *  outlives it. */
	void ReleaseGpuGeometry();

	/** Create SRVs / render-resource wrappers for every adopted stream, bind the vertex-factory
	 *  streams, and fill DrawDesc's index/indirect handles. */
	void BindStreams(FRHICommandListBase& RHICmdList);

	/** Find an adopted stream by role (+ slot index). It searches what the proxy adopted rather
	 *  than asking the set's FindStreamIndex: the set's table may already be a reallocation's. */
	const FCSGpuStreamRuntime* FindStream(ECSGpuStreamRole Role, uint8 Index = 0) const;

	TArray<TUniquePtr<FCSGpuStreamRuntime>> Streams;

	/** One arg set per draw batch, from the set's published mirror. False while nothing is known
	 *  yet. OutSerial identifies the publication the args came from and is never 0 on success.
	 *  Shared by the BLAS and the card-capture batches — the two consumers that need a count on
	 *  the CPU. */
	bool GatherDrawArgs(TArray<FCSGpuDrawArgs, TInlineAllocator<8>>& OutArgs, uint32& OutSerial) const;

	/** Whether this proxy takes part in the Lumen surface cache: the CVar is on, Lumen tracks the
	 *  primitive (hardware Lumen only — this proxy has no distance field for the software path), and
	 *  the geometry is one mesh drawn once, the same condition the BLAS has. */
	bool WantsSurfaceCache() const;

	/** Rebuilds CardRepresentation from the current local bounds; drops it when the proxy takes no
	 *  part in the surface cache. Render thread. */
	void UpdateCardRepresentation();

	/** Six axis-aligned cards over the local bounds; null when WantsSurfaceCache() is false. */
	TUniquePtr<FCardRepresentationData> CardRepresentation;

	/** See GetSurfaceCacheBatchSerialForTest. */
	uint32 SurfaceCacheBatchSerial = 0;

#if RHI_RAYTRACING
	/** Rebuilds the BLAS when the published draw args or the geometry content have advanced since
	 *  the last build, drops it when ray tracing is off or the mesh is empty, and keeps it while a
	 *  readback is in flight. Compares the two serials before it gathers anything (CityEditGpu M4).
	 *  Called by the end-of-frame pump on the render thread. */
	void RefreshRayTracingGeometry(FRHICommandListBase& RHICmdList);
	void ReleaseRayTracingGeometry();

	/** Owned BLAS over the Position and Index streams; null until the first publish lands. */
	TUniquePtr<FRayTracingGeometry> RayTracingGeometry;
	/** Publication the current BLAS (or the current "empty, nothing to build") came from. */
	uint32 RayTracingBuiltSerial = 0;
	uint32 RayTracingBuiltContentSerial = 0;
	/** See GetRayTracingBuildCountForTest. */
	uint32 RayTracingBuildCount = 0;
	uint32 RayTracingGatherCount = 0;
	/** Arg sets the current BLAS was built from, in segment order. The instance's mesh batches
	 *  must describe these, not whatever the mirror holds by the time the gather runs. */
	TArray<FCSGpuDrawArgs, TInlineAllocator<8>> RayTracingBuiltArgs;
#endif
};
