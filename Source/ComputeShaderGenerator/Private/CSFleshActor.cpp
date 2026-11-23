#include "CSFleshActor.h"

#include "CSFleshSimComponent.h"
#include "CSMesh.h"
#include "CSMeshRenderComponent.h"

#include "Components/SceneComponent.h"
#include "CoreGlobals.h"          // IsRunningCommandlet
#include "Engine/World.h"
#include "Materials/MaterialInterface.h"
#include "RHIGlobals.h"           // GUsingNullRHI
#include "UObject/UnrealType.h"   // FPropertyChangedEvent

namespace
{
const TCHAR* CSFleshActor_DefaultMaterialPath = TEXT("/PCGPlugins/MeshBoolean/M_VertexColor.M_VertexColor");
}

ACSFleshActor::ACSFleshActor()
{
	// 编辑器里也 tick：首次建网格在 tick 里兜底（关卡加载时 OnConstruction 不保证被调到）
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = true;

	USceneComponent* Root = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
	SetRootComponent(Root);

	RenderComponent = CreateDefaultSubobject<UCSMeshRenderComponent>(TEXT("FleshRender"));
	RenderComponent->SetupAttachment(Root);
	// 每帧变形而变换不动：VSM 的缓存页不会自己失效
	RenderComponent->ShadowCacheInvalidationBehavior = EShadowCacheInvalidationBehavior::Always;

	FleshComponent = CreateDefaultSubobject<UCSFleshSimComponent>(TEXT("FleshSim"));

	// 默认：一硬一软两颗肉球相向而行，撞上以后落到地上
	FCSFleshBodySpec Left;
	Left.Shape = ECSFleshShape::Sphere;
	Left.Extent = FVector(12.0);
	Left.CellSize = 2.0f;
	Left.Transform.SetLocation(FVector(-35.0, 0.0, 40.0));
	Left.InitialVelocity = FVector(180.0, 0.0, 0.0);
	Left.YoungsModulusKPa = 40.0f;
	Left.Color = FLinearColor(0.80f, 0.30f, 0.28f, 1.0f);

	FCSFleshBodySpec Right = Left;
	Right.Transform.SetLocation(FVector(35.0, 0.0, 46.0));
	Right.InitialVelocity = FVector(-180.0, 0.0, 0.0);
	Right.YoungsModulusKPa = 12.0f;
	Right.Color = FLinearColor(0.95f, 0.78f, 0.62f, 1.0f);

	FleshComponent->Bodies = { Left, Right };
}

bool ACSFleshActor::CanBuildFlesh() const
{
	const UWorld* World = GetWorld();
	if (!World || IsTemplate() || IsRunningCommandlet() || GUsingNullRHI) return false;
	return World->WorldType == EWorldType::Editor || World->WorldType == EWorldType::EditorPreview || World->IsGameWorld();
}

void ACSFleshActor::RebuildFlesh()
{
	if (!FleshComponent || !RenderComponent || !CanBuildFlesh()) return;
	bRebuildPending = false;
	// 失败也记成「建过」：不在每个 tick 里重试同一份坏输入
	bBuilt = true;
	if (!FleshComponent->SetupSync()) return;

	UMaterialInterface* DrawMaterial = Material;
	if (!DrawMaterial) DrawMaterial = LoadObject<UMaterialInterface>(nullptr, CSFleshActor_DefaultMaterialPath);
	RenderComponent->MeshMaterial = DrawMaterial;
	RenderComponent->SetGpuMesh(FleshComponent->GetOutputMesh());
	RenderComponent->MarkRenderStateDirty();
}

void ACSFleshActor::ResetFlesh()
{
	if (FleshComponent) FleshComponent->ResetToRest();
}

void ACSFleshActor::OnConstruction(const FTransform& Transform)
{
	Super::OnConstruction(Transform);
	// 编辑器里挪动宿主：肉块的 rest 位置是 setup 时烘进去的，跟着重建
	const UWorld* World = GetWorld();
	const bool bEditorWorld = World && !World->IsGameWorld();
	if (!bBuilt || bRebuildPending || bEditorWorld) RebuildFlesh();
}

void ACSFleshActor::BeginPlay()
{
	Super::BeginPlay();
	// PIE / 运行时的副本不带 transient 的网格过来：在这里建，第一帧就有肉
	RebuildFlesh();
}

void ACSFleshActor::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (!bBuilt || bRebuildPending) RebuildFlesh();
}

#if WITH_EDITOR
void ACSFleshActor::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	const FName Changed = PropertyChangedEvent.MemberProperty ? PropertyChangedEvent.MemberProperty->GetFName() : NAME_None;
	if (Changed == GET_MEMBER_NAME_CHECKED(ACSFleshActor, Material) && RenderComponent)
	{
		RenderComponent->MeshMaterial = Material ? Material.Get() : LoadObject<UMaterialInterface>(nullptr, CSFleshActor_DefaultMaterialPath);
		RenderComponent->MarkRenderStateDirty();
	}
}
#endif
