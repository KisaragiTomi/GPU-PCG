#pragma once

#include "CoreMinimal.h"
#include "CSGpuMeshComponent.h"
#include "CSMeshRenderComponent.generated.h"

class FCSMeshBake;
class UCSMesh;
class UMaterialInterface;
class UStaticMesh;
class UStaticMeshComponent;
struct FCSMeshEditContext;
namespace CSMeshWrite
{
enum class EResult : uint8;
}

/** One tick of a component's freeze (UCSMeshRenderComponent::TickFreeze), as its actor paces it (ACSGpuMeshActor). */
struct FCSMeshFreezeTick
{
	// Outer of the static mesh baked into (the component keeps it alive); null: the component's owner.
	UObject* Outer = nullptr;
	// Seconds (FPlatformTime): now, how long the mesh must have stood, and until when this tick may start a bake, hand
	// one to the compiler or put one on screen.
	double Now = 0.0;
	double SettleSeconds = 0.3;
	double Deadline = 0.0;
};

enum class ECSMeshFreeze : uint8
{
	// Nothing to freeze: no GPU mesh of its own with anything in it, or one that could not be baked (it stays until written again).
	Idle,
	// A GPU mesh that has not stood long enough, is still being written, or found the tick's time spent.
	Waiting,
	// A bake on its way.
	Baking,
	// The bake just took the GPU mesh's place, which was freed.
	Frozen,
	// The bake just failed: the GPU mesh stays.
	Failed,
};

class UCSMeshRenderComponent;
// Something happened that may change what a component's CanFreeze, IsFrozen or GetGpuBytes answer (UCSMeshRenderComponent::OnFormChanged).
DECLARE_MULTICAST_DELEGATE_OneParam(FOnCSMeshFormChanged, UCSMeshRenderComponent*);

/**
 * Renders a UCSMesh. The GPU counterpart of UDynamicMeshComponent: it draws a mesh object
 * someone else owns and edits, and generates nothing itself.
 *
 * The buffers belong to the UCSMesh and the scene proxy only borrows them, so a render-state
 * recreation costs a rebind, never a regeneration. Every GPU mesh in the plugin lives in a UCSMesh
 * now: the box-scene display, the road (URoadMeshComponent derives from this class), the vine
 * geometry, the city's tiles and Tiny Glade's houses draw through this component; the instanced
 * leaf (UCSGpuInstancedMeshComponent) keeps its source mesh in a UCSMesh of its own and borrows it
 * through its own proxy, whose vertex factory fetches the instance transforms.
 *
 * A bound mesh's draw-args mirror is read for this component (its proxy's shadow batches, BLAS and
 * capture batches, and the lighting refresh), so binding adds the component as a reader of it and
 * letting go removes it (UCSMesh::AddDrawArgsMirrorReader, CityEditGpu M4).
 *
 * 显存各归各：网格的 Outer 是本组件时它**归本组件**，组件销毁时自己把它的显存还掉
 * （OnComponentDestroyed，不阻塞）；生产方挂在自己身上、只借本组件显示的网格一个字节都不动。
 * 这与 UCSGpuInstancedMeshComponent 对它自己那张常驻网格的做法同一条纪律 —— 拥有方不必
 * 在销毁前替 gpumesh 收拾。
 *
 * The data is world-space, so the component renders with an absolute transform: its own
 * placement in the level does not move the geometry.
 *
 * A mesh that carries a section table draws one FMeshBatch per section, each out of its own
 * DrawIndexedIndirect arg set — the material sort already made every material's triangles
 * contiguous, so the whole split lives in the args and the batches share one index buffer. A
 * mesh with no table (everything that never met the section builder) still draws as exactly one
 * batch with MeshMaterial, which is what the rest of the subsystem assumes of it.
 */
UCLASS(ClassGroup = Rendering, meta = (BlueprintSpawnableComponent))
class COMPUTESHADERGENERATOR_API UCSMeshRenderComponent : public UCSGpuMeshComponent
{
	GENERATED_BODY()

public:
	UCSMeshRenderComponent();

	/** Material for the whole mesh, used while the bound mesh carries no section table. Null falls
	 *  back to the engine default surface material. Once sections exist each batch draws with its
	 *  own entry from UCSMesh::Materials and this is no longer a draw material — but it stays the
	 *  component's declared material, so GetUsedMaterials keeps reporting it. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS GpuMesh")
	TObjectPtr<UMaterialInterface> MeshMaterial;

	/** Binds a mesh object. Passing null clears the display. The component listens for the
	 *  mesh's change event, so later operators show up without another call. */
	UFUNCTION(BlueprintCallable, Category = "CS GpuMesh")
	void SetGpuMesh(UCSMesh* InMesh);

	UFUNCTION(BlueprintPure, Category = "CS GpuMesh")
	UCSMesh* GetGpuMesh() const { return GpuMesh; }

	/**
	 * 这儿有没有几何——生成方在决定"要不要重跑一次生成"时问的那个问题。
	 *
	 * 问的是网格对象，因为几何归它所有。"有没有 scene proxy"从渲染状态重建变成重新绑定的那
	 * 一刻起就不再是证据了。
	 *
	 * IsEmpty() 在 game thread 上就能答，不碰 GPU；当只有 GPU 知道计数时它报非空——这正是
	 * 生成结果尺寸由 GPU 决定那些路径（藤蔓的 SC 求解、道路的路口数）的常态。所以它刻意不是
	 * "确定有三角形"，而是"有一块装着某次生成产物的分配"：把它问准就得在每次调用上挂一次 GPU
	 * 停顿，而这类调用每次关卡加载都会发生一遍。
	 */
	UFUNCTION(BlueprintPure, Category = "CS GpuMesh")
	bool HasGeneratedGeometry() const;

#if WITH_EDITOR
	/**
	 * 把当前绑定的这份几何存成 StaticMesh 资产。
	 *
	 * BakeSpace 是烘焙用的局部空间：常驻数据是世界空间的，资产按它烘回去，摆在那个变换上就能
	 * 复现画面上的东西。生产方知道自己是在哪个空间里建的几何（道路是 spline 重采样时的那个
	 * InputToWorld，藤蔓是 actor 变换），所以由调用方给。
	 *
	 * 不需要任何东西正在渲染这份几何——读的是网格对象，不是 scene proxy。
	 * AssetPathAndName 留空则由落盘层兜底到当前关卡旁的 AutoResult 目录。
	 * bSaveAsset=false（默认）只把资产标脏，留给手动保存。
	 * bBakeToLocalSpace=false 表示常驻数据本来就是局部空间的，别再变换（此时 BakeSpace 不参与）。
	 *
	 * bEnableNanite 一路透传到 BuildFromMeshDescriptions —— 必须在那次构建之前设置，建完再改只会
	 * 标脏、不会真的产出 Nanite 数据。默认 false 保持既有行为；GPU 生成的网格常是百万级三角的一次性
	 * 产物，需要时由生产方显式打开。
	 *
	 * SourceMeshOverride 指定要存的几何，留空则用本组件当前绑定的那份。
	 * **生产方若把 UCSMesh 存在自己身上（AComputeShaderMeshGenerator::DirectGpuMesh 就是），
	 * 必须显式传进来**：组件的绑定是渲染用的，解绑（SetGpuMesh(nullptr)）只该让它不再显示，
	 * 不该让生产方连自己的几何都存不出来 —— 而这正是"不需要任何东西正在渲染"这条契约的含义。
	 */
	UStaticMesh* SaveToStaticMesh(const FTransform& BakeSpace, const FString& AssetPathAndName = TEXT(""),
		bool bReplaceExistingAsset = true, bool bSaveAsset = false, bool bBakeToLocalSpace = true,
		bool bEnableNanite = false, UCSMesh* SourceMeshOverride = nullptr);
#endif

	// -------------------------------------------------------------------------
	// Two forms of one mesh
	//
	// The one place that decides what is on screen for a mesh that is edited now and then: its GPU mesh while it is
	// being edited, a Nanite bake of it once it has stood (editor only), and the GPU mesh again as soon as anything
	// writes it. Every user of the component has both forms (the city's road and ground tiles through UCSTiledMeshSet,
	// Tiny Glade's houses and walls); nobody freezes or unfreezes by hand. When a mesh freezes is its actor's
	// (ACSGpuMeshActor, the parent of every actor whose meshes switch: CSGpuMeshActor.h):
	//  - Whatever lands in the bound mesh (an edit in place, a newer mesh taking its place) is drawn from then on, and
	//    the bake of what it was is dropped. Until it lands the bake stays drawn, so nothing blinks; a mesh bound while
	//    still empty (allocated for a write on its way) does not count as landed.
	//  - Its actor calls TickFreeze from its tick (the component holds no timer and there is no manager): once the
	//    mesh has stood SettleSeconds with no write on its way it is baked (CSMeshBake.h), and
	//    the bake is drawn in its place by a UStaticMeshComponent of the component's own, attached to it; the GPU mesh
	//    is unbound and freed. Only a mesh the component owns (its Outer) freezes. GetGpuMesh() is null while frozen.
	//  - A host unbinding the mesh (SetGpuMesh(nullptr)) clears both forms.
	//  - Frozen, the host's part is small: a move is MoveFrozen (the bake is in the space the GPU mesh was written
	//    in), new materials are SetFrozenMaterials. The bake draws what the GPU mesh drew: a section each in its
	//    slot's material, or all of it in MeshMaterial when the mesh had no sections.
	// (This was FCSMeshSlot, and before that the per-tile half of ACSRoadNetworkActor; made the component's on
	// 2026-11-12 so that the city and Tiny Glade share one rule. Not frozen yet: Tiny Glade's ground, which other
	// passes read on the GPU.)
	// -------------------------------------------------------------------------

	/** Writes the mesh the component draws without waiting for the render thread (CSMeshWrite::WriteMeshAsync into a
	 *  mesh of the component's own): drawn once it has landed, in place of the mesh drawn before or of the bake.
	 *  BeforeShown runs once the edit has run, before the mesh is drawn (null: it went first): the place to publish
	 *  its sections. bSupersede: a write still on its way is left to land and this one goes into a new mesh; else it
	 *  is refused as Busy. */
	CSMeshWrite::EResult WriteAsync(const TArray<TObjectPtr<UMaterialInterface>>& Materials, uint32 Vertices, uint32 Indices, int32 NumSlots,
		TFunction<void(FCSMeshEditContext&)> Edit, TFunction<void(UCSMesh*)> BeforeShown = nullptr, bool bSupersede = false);

	/** The mesh last written for the component, drawn once it has landed. A host that writes it there and then (waiting)
	 *  makes and binds it itself through this; one that edits the bound mesh in place never needs it. */
	TObjectPtr<UCSMesh>& GetLatestMesh() { return LatestMesh; }

	/** A write is on its way: a WriteAsync not yet landed, or an edit of the bound mesh in flight. */
	bool IsWriteInFlight() const;

	/** Drawn from its bake, with no GPU mesh. */
	UFUNCTION(BlueprintPure, Category = "CS GpuMesh")
	bool IsFrozen() const;

	/** Holds a GPU mesh of its own that TickFreeze could freeze, now or once what is being written has landed: a host
	 *  that ticks only while there is something to do keeps ticking while this holds. */
	bool CanFreeze() const;

	/** Moves the freeze on, as far as it goes without waiting. Editor only (Idle elsewhere). */
	ECSMeshFreeze TickFreeze(const FCSMeshFreezeTick& Tick);

	/** Frozen: the bake moved by Delta in the world, as a transform pass would have moved the GPU mesh. */
	void MoveFrozen(const FTransform& Delta);

	/** Frozen: the bake drawn in these materials, slot by slot (see above for how slots map). */
	void SetFrozenMaterials(const TArray<TObjectPtr<UMaterialInterface>>& SlotMaterials);

	UStaticMeshComponent* GetFrozenComponent() const { return FrozenComponent; }

	/** What the component that draws the bake is named (made unique); empty: this component's name and "_Nanite". */
	FString FrozenName;

	/** The bake's fallback mesh keeps 32-bit UVs (CSMeshBake::NewNaniteMesh): for a mesh textured by the world. */
	bool bFrozenFullPrecisionUVs = false;

	/** Both forms gone and the component's own meshes freed; the component stays. */
	void ReleaseContent();

	/** What the component's own GPU meshes hold as a budget counts it: every stream at the capacity the game thread
	 *  knows, in the pools' 64 KiB granules, for the mesh drawn and a newer one on its way, and the BLAS (about 31
	 *  bytes a triangle). 0 once frozen. */
	int64 GetGpuBytes() const;
	/** The same for a mesh of the standard streams with that many vertices and indices, before it is written. */
	static int64 EstimateGpuBytes(uint32 Vertices, uint32 Indices);

	/** Broadcast after anything that may change what CanFreeze, IsFrozen or GetGpuBytes answer: a write issued or landed, a mesh bound
	 *  or unbound, an edit landed in the bound mesh, a freeze step that froze or failed, its content released, the component destroyed.
	 *  Its tiled set (UCSTiledMeshSet) keeps its counts by it, so that a host never walks its tiles to know them. What a host edits in the
	 *  bound mesh in place (not through WriteAsync) is seen when the edit lands, a latest mesh it sets itself (GetLatestMesh) when it binds
	 *  it. Not at exit. */
	FOnCSMeshFormChanged OnFormChanged;

	/** One step of the lighting poll, exactly as the core ticker runs it; returns whether the
	 *  poll wants another. For tests: a synchronous test never reaches the next frame. */
	bool TickMeshLightingRefreshForTest() { return TickMeshLightingRefresh(0.0f); }

	/** Transform updates and proxy replacements this component has sent for its mesh's content: each invalidates the
	 *  virtual shadow map pages the mesh covers. An attribute-only edit sends none (CityEditGpu M1). For tests. */
	uint32 GetMeshShadowInvalidationsForTest() const { return MeshShadowInvalidations; }

	//~ UPrimitiveComponent interface
	virtual FPrimitiveSceneProxy* CreateSceneProxy() override;
	virtual FBoxSphereBounds CalcBounds(const FTransform& LocalToWorld) const override;

	/** Every material the bound mesh can draw with, not just GetRenderMaterial(). The base only
	 *  knows the component's single material, and a section material nothing ever reported is one
	 *  the engine never prepared shaders, texture streaming or editor usage queries for. */
	virtual void GetUsedMaterials(TArray<UMaterialInterface*>& OutMaterials, bool bGetDebugMaterials = false) const override;

protected:
	//~ UCSGpuMeshComponent interface
	virtual UMaterialInterface* GetRenderMaterial() const override { return MeshMaterial; }

	virtual void OnComponentDestroyed(bool bDestroyingHierarchy) override;
	virtual void BeginDestroy() override;
	// The bake is shown and hidden with the component.
	virtual void OnVisibilityChanged() override;
	virtual void OnHiddenInGameChanged() override;

private:
	// ---- Two forms of one mesh (CSMeshRenderFreeze.cpp) ----

	// A WriteAsync landed (Landed: the mesh written, null if it went first).
	void Land(UCSMesh* Landed);
	// A mesh was bound or unbound; an edit may have landed in the bound mesh.
	void NoteBound();
	void NoteChanged();
	// The bound mesh holds something new: drawn from here, the bake of what it was dropped, the wait to freeze begun again.
	void ContentArrived();
	// The bake's component and whatever is being baked, gone.
	void DestroyFrozen();
	// OnFormChanged broadcast.
	void NotifyForm();

	UPROPERTY(Transient)
	TObjectPtr<UCSMesh> LatestMesh;

	/** Draws the bake while frozen; made when first needed, attached to this component. */
	UPROPERTY(Transient)
	TObjectPtr<UStaticMeshComponent> FrozenComponent;

	/** What a bake in progress builds. */
	UPROPERTY(Transient)
	TObjectPtr<UStaticMesh> FreezeTarget;

	TSharedPtr<FCSMeshBake> Freeze;
	// WriteAsync writes not yet landed.
	int32 WritesInFlight = 0;
	// The bound mesh's generation as last looked at, and when its content last moved on.
	uint32 SeenGeneration = 0;
	double ContentSeconds = 0.0;
	// The mesh as it stands could not be baked: it stays until written again.
	bool bFreezeFailed = false;
	// TickFreeze is unbinding the mesh it just baked.
	bool bFreezing = false;
	// The bake's slots are the mesh's sections' (else all of it drew in MeshMaterial).
	bool bFrozenBySections = false;

	void BindMeshDelegate();
	void UnbindMeshDelegate();
	void HandleMeshChanged(UCSMesh* ChangedMesh);

	/**
	 * 变化事件落在帧末组件更新（SendAllEndOfFrameUpdates）中途时，推迟到下一次 core tick 再对账。
	 *
	 * 渲染线程 flush 会顺手泵游戏线程任务 —— 异步编辑的尾巴（广播本组件的变化事件）就在里面；而引擎
	 * 自己也会在帧末组件更新的中途 flush（例如新建的代理给材质补 usage 标志时走 FMaterialUpdateContext）。
	 * 那一刻碰渲染状态是 check 崩（UWorld::MarkActorComponentForNeededEndOfFrameUpdate 的
	 * !bPostTickComponentUpdate）。晚一帧对上画面，代价只是这一帧的包围盒 / 代理还是旧的。
	 */
	void DeferMeshChanged();
	bool bMeshChangedDeferred = false;

	/**
	 * VSM invalidation and Lumen surface cache upkeep, independent of the surface-cache cvar.
	 *
	 * The proxy's card-capture batches carry the published draw counts, and the engine collects
	 * static batches only when the primitive is added or its transform is updated — while a landed
	 * readback has no game-thread event of its own. So after every edit, and after every proxy
	 * creation (whose batches may have been collected before any count was known), this polls the
	 * resident set's count-publication and content serials. When either moves, a transform update
	 * invalidates VSM pages and recollects static batches. If surface-cache captures are enabled,
	 * their invalidation recaptures the cards from the updated batches.
	 *
	 * Geometry that grew past the bounds the live proxy's cards were built from gets a new proxy
	 * instead. Lumen builds a primitive's card set once and afterwards only moves it
	 * (FLumenSceneData::UpdateMeshCards), so no transform update can widen it.
	 *
	 * A poll rather than a flag the render thread raises: this component's state is game-thread
	 * state, and the only ways back from the render thread are the task hops DeferMeshChanged
	 * already documents as unsafe. Armed only after an edit or proxy creation; waits only while
	 * counts are unknown. Same ticker discipline as DeferMeshChanged: a weak lambda and a flag, no
	 * handle — a collected component unbinds the delegate and the core ticker drops it.
	 *
	 * When only the attribute serial moved (an attribute-only edit: CSMesh.h, CityEditGpu M1) the
	 * counts and the geometry are as they were, so the batches stand and so do the shadow pages:
	 * no transform update, only the surface-cache invalidation that recaptures the cards in the new
	 * colours. Unless AttributesShapeShadows().
	 */
	void ArmMeshLightingRefresh();
	bool TickMeshLightingRefresh(float DeltaTime);
	bool bMeshLightingTickerArmed = false;

	/** Publish serial the live proxy's capture batches were last collected against. */
	uint32 MeshLightingServedSerial = 0;
	uint32 MeshLightingServedContentSerial = 0;
	uint32 MeshLightingServedAttributeSerial = 0;

	/** The mesh's content and attribute serials as the last change event (or proxy creation) saw them: a change event after
	 *  which only the attribute serial moved came from an attribute-only edit. */
	uint32 SeenContentSerial = 0;
	uint32 SeenAttributeSerial = 0;

	/** See GetMeshShadowInvalidationsForTest. */
	uint32 MeshShadowInvalidations = 0;

	/**
	 * Whether a batch material can shape the mesh's shadow from its vertex attributes: masked (the colour may be its opacity),
	 * or moving or offsetting what it draws (WPO, displacement, pixel depth offset). Whether it really reads them is not known
	 * here, so any of these counts, and an attribute-only edit then invalidates the shadow pages as a geometry edit does (the
	 * BLAS still stays: a hit shader reads the attributes live). Game thread.
	 */
	bool AttributesShapeShadows() const;

	/** Bounds the live proxy built its cards from — its local bounds when it joined the scene. */
	FBox SurfaceCacheCardBounds = FBox(ForceInit);

	/** When the poll was last armed. A readback that publishes nothing leaves the counts unknown
	 *  until the next edit (which re-arms), so the wait is bounded instead of permanent. */
	double MeshLightingArmedAt = 0.0;

	/**
	 * The material of every draw batch, in batch order — batch i draws from indirect arg set i.
	 * One entry (MeshMaterial, or the default surface material) when the mesh has no section
	 * table, one per section otherwise. Never contains null and never comes back empty, so the
	 * proxy has nothing to second-guess and the mesh cannot end up with no batch to draw.
	 *
	 * Deriving the list rather than caching a "sections changed" flag is what closes the hole:
	 * the answer is recomputed from the current table on every change event, so no publication
	 * path can be the one that forgot to raise the flag. Game thread only.
	 */
	void ResolveBatchMaterials(TArray<TObjectPtr<UMaterialInterface>>& OutMaterials) const;

	UPROPERTY(Transient)
	TObjectPtr<UCSMesh> GpuMesh;

	FDelegateHandle MeshChangedHandle;

	// What the live proxy was built from, and the only thing HandleMeshChanged compares against.
	// Both are written by CreateSceneProxy — on its no-proxy path too, so a mesh that becomes
	// allocated later is still seen as a change — and re-stated by HandleMeshChanged for the
	// components CreateSceneProxy never runs for.

	/** Allocation generation the current proxy was built against. A content edit reuses the
	 *  same buffers and only needs new bounds; a reallocation (capacity growth, release) has
	 *  to rebuild the proxy or it keeps drawing from freed buffers. */
	uint32 BoundAllocationGeneration = 0;

	/** The proxy's batch materials, and the reason this is a UPROPERTY rather than a bare array:
	 *  the proxy holds them as raw pointers, and an entry of UCSMesh::Materials can be replaced
	 *  with no event at all — without a reference here that would leave the render thread
	 *  dereferencing a collected material. */
	UPROPERTY(Transient)
	TArray<TObjectPtr<UMaterialInterface>> BoundBatchMaterials;
};
