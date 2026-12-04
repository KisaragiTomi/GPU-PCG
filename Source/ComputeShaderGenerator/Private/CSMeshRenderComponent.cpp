#include "CSMeshRenderComponent.h"

#include "CSMesh.h"
#include "CSMeshOps.h"
#include "CSMeshRenderSceneProxy.h"

#include "Containers/Ticker.h"   // DeferMeshChanged：FTSTicker（unity 构建下别指望邻居带进来）
#include "Engine/World.h"        // UWorld::bPostTickComponentUpdate
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialRenderProxy.h"
#include "RHIShaderPlatform.h"   // GMaxRHIShaderPlatform: AttributesShapeShadows before the component has a scene
#include "SceneInterface.h"

// -----------------------------------------------------------------------------
// FCSMeshRenderSceneProxy
// -----------------------------------------------------------------------------

FCSMeshRenderSceneProxy::FCSMeshRenderSceneProxy(UCSMeshRenderComponent* Component, const FCSMeshResidentRef& InResident,
	const TArray<TObjectPtr<UMaterialInterface>>& InBatchMaterials)
	: FCSGpuMeshSceneProxy(Component, Component->MeshMaterial, "FCSMeshRenderSceneProxy", InResident)
{
	// The base holds the resident set as a shared reference (not a raw pointer), which is what makes
	// both teardown orders safe: the component can be destroyed first, or the mesh object collected first.
	//
	// The TObjectPtr side of the fence ends here: the render thread only ever sees the raw
	// pointers below. A null slot would become a null GetRenderProxy() mid-frame, so it takes the
	// same default the base falls back to rather than costing a batch.
	UMaterialInterface* const DefaultMaterial = UCSGpuMeshComponent::GetDefaultSurfaceMaterial();
	BatchMaterials.Reserve(InBatchMaterials.Num());
	for (const TObjectPtr<UMaterialInterface>& Mat : InBatchMaterials) BatchMaterials.Add(Mat ? Mat.Get() : DefaultMaterial);

	// The base derived relevance from MeshMaterial alone, which is a lie the moment a second
	// material draws: a translucent section on an otherwise opaque mesh would be gathered into no
	// pass that accepts it and simply not appear. Union rather than replace — over-reporting only
	// costs a pass that gathers batches it then filters out, under-reporting costs the geometry.
	const EShaderPlatform ShaderPlatform = GetScene().GetShaderPlatform();
	for (UMaterialInterface* Mat : BatchMaterials) MaterialRelevance |= Mat->GetRelevance_Concurrent(ShaderPlatform);
}

SIZE_T FCSMeshRenderSceneProxy::GetTypeHash() const
{
	static size_t UniquePointer;
	return reinterpret_cast<size_t>(&UniquePointer);
}

void FCSMeshRenderSceneProxy::GetDynamicMeshElements(const TArray<const FSceneView*>& Views,
	const FSceneViewFamily& ViewFamily, uint32 VisibilityMap, FMeshElementCollector& Collector) const
{
	if (!DrawDesc.bValid || !VertexFactory) return;

	// A proxy with no batches would draw nothing while looking perfectly healthy, and an
	// invisible mesh is the symptom nobody traces back to a list; the base's single batch is the
	// floor under that.
	if (BatchMaterials.Num() == 0) return FCSGpuMeshSceneProxy::GetDynamicMeshElements(Views, ViewFamily, VisibilityMap, Collector);

	// Every batch shares the index buffer and differs only in which arg set it draws from: the
	// sort made each material's triangles contiguous and wrote that run's counts into its own arg
	// set. The section's FirstTriangle/TriangleCount are deliberately never read — a batch built
	// from remembered counts keeps drawing after the args it belongs to have been regenerated.
	for (int32 BatchIndex = 0; BatchIndex < BatchMaterials.Num(); ++BatchIndex)
	{
		FMaterialRenderProxy* MaterialProxy = BatchMaterials[BatchIndex]->GetRenderProxy();
		// The shadow copy is taken per arg set for the same reason the draw is: each section owns
		// a run of the index buffer and its own arg set describes it. A shadow batch built from
		// another section's args would cast the wrong slice of the mesh.
		FCSGpuDrawArgs ShadowArgs;
		const bool bHaveShadowArgs = GetShadowDrawArgs(BatchIndex, ShadowArgs);

		SubmitGpuBufferDraw(*this, Views, VisibilityMap, Collector, *VertexFactory, *MaterialProxy,
			*DrawDesc.IndexBuffer, PT_TriangleList, 0u, DrawDesc.MaxVertexIndex,
			bBatchCastShadow, DrawDesc.IndirectArgsBuffer, uint32(BatchIndex) * IndirectArgsSetBytes,
			bHaveShadowArgs ? &ShadowArgs : nullptr);
	}
}

void FCSMeshRenderSceneProxy::GetBatchMaterials(TArray<FMaterialRenderProxy*, TInlineAllocator<8>>& OutMaterials) const
{
	// The same fallback GetDynamicMeshElements takes: no batch list, one batch of the base material.
	if (BatchMaterials.Num() == 0) return FCSGpuMeshSceneProxy::GetBatchMaterials(OutMaterials);
	OutMaterials.Reset(BatchMaterials.Num());
	for (UMaterialInterface* Mat : BatchMaterials) OutMaterials.Add(Mat->GetRenderProxy());
}

// -----------------------------------------------------------------------------
// UCSMeshRenderComponent
// -----------------------------------------------------------------------------

UCSMeshRenderComponent::UCSMeshRenderComponent()
{
	PrimaryComponentTick.bCanEverTick = false;
	SetCollisionEnabled(ECollisionEnabled::NoCollision);

	// Resident data is world space; rendering with an absolute transform makes local space
	// equal world space so positions draw 1:1 regardless of where the host actor sits.
	SetUsingAbsoluteLocation(true);
	SetUsingAbsoluteRotation(true);
	SetUsingAbsoluteScale(true);

	// **本条路（房体 / 地面 / 柱子）的阴影走 VSM**，与实例化那条正好相反 —— 两条路卡在
	// 两道不同的关卡上（2026-09-07 读源码定位，此前把两条都归因于"进不了实例剔除表"，
	// 那对本条路是错的），各自的解法也不同：
	//   · 这条路用引擎自己的 FLocalVertexFactory，它声明了 SupportsPrimitiveIdStream ⇒ 顺利
	//     通过 VSM 的准入（ShadowDepthRendering.cpp:2145），实例也确实进了 GPU-Scene ——
	//     阴影视图有自己的 DynamicPrimitiveCollector（ShadowSetup.cpp:2806），
	//     FMeshElementCollector::AddMesh 会把 FDynamicPrimitiveUniformBuffer 传上去。
	//     真正拦住它的是 MeshPassProcessor.cpp:1304 的 bDoOverrideArgs：VSM 下 args 被换成
	//     实例剔除按 NumPrimitives*3 现造的那份（InstanceCullingContext.cpp:256），而带
	//     IndirectArgsBuffer 的 batch 必须把 NumPrimitives 填 0 ⇒ 索引数 0 ⇒ 画 0 个三角形。
	//     **已修（2026-09-07）**：阴影视图改发直接绘制，计数走 FCSMeshResident::GetDrawArgs
	//     的 CPU 副本。
	//   · 实例化那条（UCSGpuInstancedMeshComponent）不声明该 flag，args 不被覆盖，但因此连
	//     VSM 的准入都过不去。那条**不修**，改走引擎自带的 CSM 回退级联
	//     （`r.Shadow.Virtual.ForceOnlyVirtualShadowMaps=0`，见 Config/DefaultEngine.ini）——
	//     级联的 MeshSelectionMask 被钉成 SM，正好只收它。详见那边的注释。
	//
	// ⚠️ 两条路的 selection mask 互斥（本条 SupportsGPUScene()=真 ⇒ 只进 VSM；那条为假 ⇒
	//    只进级联），所以开着回退级联也不会有双重阴影。
	//
	// 留 true 而不是退回 false：CSM 下确凿正确，VSM 下在上述修复前一个影子像素都画不出来
	// （改前/改后同机位逐像素比过）。
	CastShadow = true;
	bReceivesDecals = false;
}

void UCSMeshRenderComponent::SetGpuMesh(UCSMesh* InMesh)
{
	if (GpuMesh == InMesh)
	{
		// Same object, but it may have been reallocated since the proxy bound it.
		HandleMeshChanged(InMesh);
		// Unbinding what is unbound already (frozen) still clears its bake.
		if (!InMesh) NoteBound();
		NotifyForm();
		return;
	}

	UnbindMeshDelegate();
	GpuMesh = InMesh;
	BindMeshDelegate();

	const FCSMeshResident* Resident = GpuMesh ? GpuMesh->GetResidentPtr() : nullptr;
	LocalBounds = Resident ? Resident->WorldBounds : FBox(ForceInit);

	// A caller that submits and immediately saves must see the new proxy; MarkRenderStateDirty
	// defers the rebuild to the end-of-frame update, which a bare FlushRenderingCommands does
	// not run (the display component learned the same lesson).
	if (IsRegistered()) RecreateRenderState_Concurrent();
	UpdateBounds();
	NoteBound();
	NotifyForm();
}

bool UCSMeshRenderComponent::HasGeneratedGeometry() const
{
	// Frozen, the geometry is the bake's.
	return (GpuMesh != nullptr && !GpuMesh->IsEmpty()) || IsFrozen();
}

#if WITH_EDITOR
UStaticMesh* UCSMeshRenderComponent::SaveToStaticMesh(const FTransform& BakeSpace,
	const FString& AssetPathAndName, bool bReplaceExistingAsset, bool bSaveAsset, bool bBakeToLocalSpace,
	bool bEnableNanite, UCSMesh* SourceMeshOverride)
{
	// 要存的几何优先取调用方给的那份：本组件的绑定只决定"画什么"，而落盘读的是网格对象。
	// 生产方自己持有 UCSMesh 时（generator 的 DirectGpuMesh），组件被解绑不该连累落盘。
	UCSMesh* SourceMesh = SourceMeshOverride ? SourceMeshOverride : GpuMesh.Get();
	if (!SourceMesh) return nullptr;

	FCSMeshToStaticMeshOptions Options;
	Options.AssetPath = AssetPathAndName.TrimStartAndEnd();
	Options.bTransient = false; // this entry point's whole purpose is to produce an asset
	Options.bReplaceExisting = bReplaceExistingAsset;
	Options.bSaveToDisk = bSaveAsset;
	Options.bEnableNanite = bEnableNanite;
	// 烘回 BakeSpace 的局部空间，资产摆在那个变换上就能复现画面上的东西。
	// GetComponentTransform() 在这里是错的而且错得无声：本组件以绝对变换渲染，组件变换恒为单位，
	// 按它烘等于把几何冻结在世界坐标上。
	Options.TargetTransform = BakeSpace;
	Options.bBakeToLocalSpace = bBakeToLocalSpace;

	// 读的是网格对象而不是 scene proxy：隐藏的、未注册的、甚至已经解绑的组件，存出来的东西完全一样。
	return UCSMeshOps::CopyToStaticMesh(SourceMesh, this, GetOwner(), Options);
}
#endif

FPrimitiveSceneProxy* UCSMeshRenderComponent::CreateSceneProxy()
{
	// The bound state is recorded on the no-proxy path too. Recording it only alongside a real
	// proxy would leave it describing a proxy two rebuilds ago, and every later comparison would
	// be against something that never existed.
	FCSMeshResidentRef Resident = GpuMesh ? GpuMesh->GetResident() : FCSMeshResidentRef();
	BoundAllocationGeneration = Resident.IsValid() ? Resident->AllocationGeneration : 0;
	ResolveBatchMaterials(BoundBatchMaterials);

	if (!Resident.IsValid() || !Resident->IsAllocated()) return nullptr;
	FCSMeshRenderSceneProxy* Proxy = new FCSMeshRenderSceneProxy(this, Resident, BoundBatchMaterials);

	// What the new proxy's surface cache will be built from, as far as this thread can tell: its
	// cards from this component's bounds as they are now, its capture batches from whatever the
	// mirror holds when the scene collects them. The poll settles any difference.
	SurfaceCacheCardBounds = CalcBounds(FTransform::Identity).GetBox();
	MeshLightingServedSerial = Resident->GetDrawArgsPublishSerial();
	MeshLightingServedContentSerial = Resident->GetContentSerial();
	MeshLightingServedAttributeSerial = Resident->GetAttributeSerial();
	SeenContentSerial = MeshLightingServedContentSerial;
	SeenAttributeSerial = MeshLightingServedAttributeSerial;
	ArmMeshLightingRefresh();
	return Proxy;
}

void UCSMeshRenderComponent::GetUsedMaterials(TArray<UMaterialInterface*>& OutMaterials, bool bGetDebugMaterials) const
{
	// Resolved live rather than read off BoundBatchMaterials: this is asked before any proxy
	// exists (shader compilation, streaming, the editor's material-usage queries) and has to
	// answer for the mesh as it is now, not for the proxy as it was.
	TArray<TObjectPtr<UMaterialInterface>> BatchMaterials;
	ResolveBatchMaterials(BatchMaterials);
	for (const TObjectPtr<UMaterialInterface>& Mat : BatchMaterials) OutMaterials.AddUnique(Mat.Get());

	// MeshMaterial stays in the list even while sections are drawing instead of it. It is the
	// component's declared material, and the section table is transient GPU state that any
	// reallocation drops — "which components use this material" must not depend on when it was
	// asked. An extra entry costs nothing; a missing one is a material nothing prepared for.
	if (MeshMaterial) OutMaterials.AddUnique(MeshMaterial.Get());
}

void UCSMeshRenderComponent::ResolveBatchMaterials(TArray<TObjectPtr<UMaterialInterface>>& OutMaterials) const
{
	OutMaterials.Reset();

	UMaterialInterface* const DefaultMaterial = UCSGpuMeshComponent::GetDefaultSurfaceMaterial();
	const FCSMeshResident* Resident = GpuMesh ? GpuMesh->GetResidentPtr() : nullptr;
	const int32 NumSections = Resident ? Resident->Sections.Num() : 0;

	// Not a degenerate case but the default: every mesh that never met the section builder must
	// keep drawing as one batch of MeshMaterial out of arg set 0, exactly as it did before
	// sections existed.
	if (NumSections == 0)
	{
		OutMaterials.Add(MeshMaterial ? MeshMaterial.Get() : DefaultMaterial);
		return;
	}

	// A table longer than the arg buffer would issue draws out of arg sets that do not exist —
	// a read past the end of an indirect buffer, which is a device fault rather than a wrong
	// colour. UCSMesh::SetSections refuses that, but the table may also be written straight into
	// the resident set inside an edit, where nothing checks it.
	const int32 MaxBatches = int32(Resident->NumIndirectDraws);
	const int32 NumBatches = FMath::Min(NumSections, MaxBatches);
	if (NumBatches < NumSections) UE_LOG(LogTemp, Warning, TEXT("[CSMeshRender] %d sections against %d indirect arg sets; the surplus is not drawn."), NumSections, MaxBatches);

	OutMaterials.Reserve(NumBatches);
	for (int32 BatchIndex = 0; BatchIndex < NumBatches; ++BatchIndex)
	{
		const int32 MaterialIndex = Resident->Sections[BatchIndex].MaterialIndex;
		UMaterialInterface* SectionMaterial = GpuMesh->Materials.IsValidIndex(MaterialIndex) ? GpuMesh->Materials[MaterialIndex].Get() : nullptr;

		// An id past the end of the material table, or a slot nobody has filled yet, is a normal
		// transient state — the sort usually runs before the caller has finished the table — so
		// the batch draws in the default material. Dropping it instead would hide geometry, and
		// missing triangles do not lead anyone back to an unfilled material slot.
		OutMaterials.Add(SectionMaterial ? SectionMaterial : DefaultMaterial);
	}
}

FBoxSphereBounds UCSMeshRenderComponent::CalcBounds(const FTransform& LocalToWorld) const
{
	const FCSMeshResident* Resident = GpuMesh ? GpuMesh->GetResidentPtr() : nullptr;
	const FBox Box = (Resident && Resident->WorldBounds.IsValid)
		? Resident->WorldBounds
		: (LocalBounds.IsValid ? LocalBounds : FBox(FVector(-100.0), FVector(100.0)));
	return FBoxSphereBounds(Box.TransformBy(LocalToWorld));
}

void UCSMeshRenderComponent::OnComponentDestroyed(bool bDestroyingHierarchy)
{
	// 本组件**自己的**网格（Outer 是本组件）由本组件还显存：删 actor、DestroyComponent、GC 三条路
	// 都会走到这里，而且都在代理拆掉之后。别人的网格（生产方挂在自己身上、只借本组件显示的那种，
	// 如 generator 的 DirectGpuMesh）一个字节都不动 —— 本组件只负责画它。
	//
	// 只还显存、不解绑：编辑器里的删除可以撤销，复活的是同一个组件，绑定留着，拥有方重建时那张
	// 网格照常把变化广播过来。不阻塞（ReleaseDeferred）：构造脚本建出来的组件每次重跑构造脚本都会
	// 被销毁一遍，那条路落在"改一个属性"上。退出清场（GExitPurge）交给 UCSMesh::BeginDestroy。
	if (!GExitPurge && GpuMesh && GpuMesh->GetOuter() == this) GpuMesh->ReleaseDeferred();
	// A newer mesh written for it goes too, now if it has landed (else when it does), and the bake with its component.
	if (!GExitPurge && LatestMesh && LatestMesh != GpuMesh && LatestMesh->GetOuter() == this) LatestMesh->ReleaseDeferred();
	DestroyFrozen();
	NotifyForm();
	Super::OnComponentDestroyed(bDestroyingHierarchy);
}

void UCSMeshRenderComponent::BeginDestroy()
{
	UnbindMeshDelegate();
	Super::BeginDestroy();
}

void UCSMeshRenderComponent::ArmMeshLightingRefresh()
{
	MeshLightingArmedAt = FPlatformTime::Seconds();
	if (bMeshLightingTickerArmed) return;
	bMeshLightingTickerArmed = true;
	// FTSTicker because it is safe to arm from CreateSceneProxy, which the engine may call off the
	// game thread; the core ticker itself fires on the game thread, outside the end-of-frame update.
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateWeakLambda(this, [this](float DeltaTime)
	{
		return TickMeshLightingRefresh(DeltaTime);
	}));
}

bool UCSMeshRenderComponent::TickMeshLightingRefresh(float /*DeltaTime*/)
{
	const FCSMeshResident* Resident = GpuMesh ? GpuMesh->GetResidentPtr() : nullptr;
	if (!Resident || !IsRegistered() || SceneProxy == nullptr)
	{
		bMeshLightingTickerArmed = false;
		return false;
	}

	// A flush can pump game-thread work into the middle of the end-of-frame update, the one moment
	// render state may not be touched (see DeferMeshChanged). Next frame is soon enough.
	const UWorld* World = GetWorld();
	if (World && World->bPostTickComponentUpdate) return true;

	// Counter edits retire every arg set together. Content-only edits keep their counts and can
	// refresh lighting immediately; set 0 answers for all sets in either case.
	FCSGpuDrawArgs Args;
	if (!Resident->GetDrawArgs(0, Args))
	{
		if (FPlatformTime::Seconds() - MeshLightingArmedAt < 10.0) return true;
		bMeshLightingTickerArmed = false;
		return false;
	}

	// The flag drops before anything below can re-arm: RecreateRenderState_Concurrent reaches
	// CreateSceneProxy, and a flag still up would make that re-arm a no-op right before this ticker
	// removes itself.
	bMeshLightingTickerArmed = false;
	const uint32 Serial = Resident->GetDrawArgsPublishSerial();
	const uint32 ContentSerial = Resident->GetContentSerial();
	const uint32 AttributeSerial = Resident->GetAttributeSerial();
	if (Serial == MeshLightingServedSerial && ContentSerial == MeshLightingServedContentSerial
		&& AttributeSerial == MeshLightingServedAttributeSerial) return false;
	// Only the attributes moved (CityEditGpu M1): the counts and the geometry are as the batches and the shadow pages have them.
	const bool bGeometry = Serial != MeshLightingServedSerial || ContentSerial != MeshLightingServedContentSerial || AttributesShapeShadows();
	MeshLightingServedSerial = Serial;
	MeshLightingServedContentSerial = ContentSerial;
	MeshLightingServedAttributeSerial = AttributeSerial;

	// VSM invalidation must survive r.CSGpuMesh.SurfaceCache=0. The proxy disallows skipping
	// redundant transforms because an edit can change its geometry without changing its bounds.
	if (bGeometry)
	{
		MarkRenderTransformDirty();
		++MeshShadowInvalidations;
	}
	if (!FCSGpuMeshSceneProxy::IsSurfaceCacheEnabled()) return false;

	const FBox MeshBounds = CalcBounds(FTransform::Identity).GetBox();
	if (bGeometry && (!SurfaceCacheCardBounds.IsValid || !SurfaceCacheCardBounds.ExpandBy(1.0).IsInside(MeshBounds)))
	{
		// Grown past its cards: only a new primitive gets a new card set. CreateSceneProxy records
		// what the new proxy is built from; its batches read the landed counts directly.
		RecreateRenderState_Concurrent();
		++MeshShadowInvalidations;
		return false;
	}

	// The transform update is what makes the engine collect static batches again
	// (RendererScene.cpp:5956-5960 in 5.7.4) — this time with the landed counts. The invalidation
	// then recaptures every mapped page of the cards from them; after an attribute-only edit, from
	// the batches already there, in the new colours.
	if (FSceneInterface* ComponentScene = GetScene()) ComponentScene->InvalidateLumenSurfaceCache_GameThread(this);
	return false;
}

bool UCSMeshRenderComponent::AttributesShapeShadows() const
{
	const FSceneInterface* ComponentScene = GetScene();
	const EShaderPlatform Platform = ComponentScene ? ComponentScene->GetShaderPlatform() : GMaxRHIShaderPlatform;
	for (const TObjectPtr<UMaterialInterface>& Mat : BoundBatchMaterials)
	{
		if (!Mat) continue;
		const FMaterialRelevance Relevance = Mat->GetRelevance_Concurrent(Platform);
		if (Relevance.bMasked || Relevance.bUsesWorldPositionOffset || Relevance.bUsesDisplacement || Relevance.bUsesPixelDepthOffset) return true;
	}
	return false;
}

void UCSMeshRenderComponent::BindMeshDelegate()
{
	if (!GpuMesh || MeshChangedHandle.IsValid()) return;
	MeshChangedHandle = GpuMesh->OnMeshChanged.AddUObject(this, &UCSMeshRenderComponent::HandleMeshChanged);
	// Its draw-args mirror is read for as long as this component draws it (CityEditGpu M4): paired with the
	// removal below through the handle, which every bind and unbind goes through.
	GpuMesh->AddDrawArgsMirrorReader();
}

void UCSMeshRenderComponent::UnbindMeshDelegate()
{
	if (GpuMesh && MeshChangedHandle.IsValid())
	{
		GpuMesh->OnMeshChanged.Remove(MeshChangedHandle);
		GpuMesh->RemoveDrawArgsMirrorReader();
	}
	MeshChangedHandle.Reset();
}

void UCSMeshRenderComponent::DeferMeshChanged()
{
	if (bMeshChangedDeferred) return;
	bMeshChangedDeferred = true;
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateWeakLambda(this, [this](float)
	{
		bMeshChangedDeferred = false;
		HandleMeshChanged(GpuMesh);
		return false;   // 一次性
	}));
}

void UCSMeshRenderComponent::HandleMeshChanged(UCSMesh* ChangedMesh)
{
	if (ChangedMesh != GpuMesh) return;

	// 帧末组件更新中途被泵进来（理由见 DeferMeshChanged 的声明）：此刻不许碰渲染状态。
	const UWorld* World = GetWorld();
	if (World && World->bPostTickComponentUpdate)
	{
		DeferMeshChanged();
		return;
	}

	const FCSMeshResident* Resident = GpuMesh ? GpuMesh->GetResidentPtr() : nullptr;
	LocalBounds = Resident ? Resident->WorldBounds : FBox(ForceInit);
	// An edit that landed in the bound mesh is drawn from here, in place of a bake of what it was.
	NoteChanged();
	NotifyForm();

	// The GPU-side advantage of this mode: an ordinary content edit leaves the buffers and the
	// vertex-factory binding untouched — the counts live on the GPU — so all the render side
	// needs is fresh bounds. Only a reallocation forces a proxy rebuild.
	const uint32 AllocationGeneration = Resident ? Resident->AllocationGeneration : 0;
	if (!IsRegistered()) return;

	// ...and a section-table change, which is the one edit that changes what the proxy draws
	// without changing a buffer. AllocationGeneration cannot carry that signal: the section
	// builder only reallocates when the arg buffer is too small, so the common case publishes a
	// whole new material split under an unchanged generation, and a proxy holding the old split
	// would keep drawing the wrong materials with nothing to indicate it.
	//
	// The check is a recomputation, not a flag, and that is the point: every route that *reaches*
	// this handler ends in the same comparison — UCSMesh::SetSections, an operator dropping the
	// table inside an edit (UCSMeshOps::InvalidateSections, which every counter-writing pass
	// calls), UCSMesh::SetMaterial — so none of them can be the one that forgot to signal.
	//
	// What it cannot cover is a write that never broadcasts at all: UCSMesh::Materials is a public
	// UPROPERTY array, and assigning an element in place fires nothing. That is why the mesh
	// exposes SetMaterial / NotifyMaterialsChanged and why the field's own comment calls the direct
	// write out — the gap is on the writing side, not here.
	//
	// A rebuild rather than a per-frame derivation, because a batch needs a material render proxy
	// and the render thread may not read a UObject to find one; because Sections is a game-thread
	// TArray that a per-frame read would race against; and because relevance and GetUsedMaterials
	// are construction-time facts the scene has already cached from the old material set. In this
	// leaf a rebuild is a rebind — no allocation, no compute — which is what the retained design
	// bought.
	TArray<TObjectPtr<UMaterialInterface>> BatchMaterials;
	ResolveBatchMaterials(BatchMaterials);

	if (AllocationGeneration != BoundAllocationGeneration || BatchMaterials != BoundBatchMaterials)
	{
		// Recorded here as well as in CreateSceneProxy, which cannot disagree (same resolve, same
		// call stack) but also does not always run: a registered component that is hidden or
		// otherwise not added to the scene still receives change events, and without this it would
		// recreate its render state on every edit for the rest of its life.
		BoundAllocationGeneration = AllocationGeneration;
		BoundBatchMaterials = MoveTemp(BatchMaterials);
		RecreateRenderState_Concurrent();
		++MeshShadowInvalidations;
		UpdateBounds();
		return;
	}

	// An edit that wrote vertex attributes and no geometry (CityEditGpu M1: a paint stroke, SetVertexColors) moved the
	// attribute serial alone: the shadow depth and the bounds are as they were, so no transform update is sent and no virtual
	// shadow map page is invalidated. The lighting poll still recaptures the cards. Any other event keeps the update.
	const uint32 ContentSerial = Resident ? Resident->GetContentSerial() : 0;
	const uint32 AttributeSerial = Resident ? Resident->GetAttributeSerial() : 0;
	const bool bAttributesOnly = ContentSerial == SeenContentSerial && AttributeSerial != SeenAttributeSerial && !AttributesShapeShadows();
	SeenContentSerial = ContentSerial;
	SeenAttributeSerial = AttributeSerial;

	UpdateBounds();
	if (!bAttributesOnly)
	{
		MarkRenderTransformDirty();
		++MeshShadowInvalidations;
	}
	// Refresh after this content edit, or after replacement counts land if it rewrote the args.
	ArmMeshLightingRefresh();
}
