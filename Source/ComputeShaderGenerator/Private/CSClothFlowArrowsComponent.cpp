#include "CSClothFlowArrowsComponent.h"

#include "CSClothAirField.h"
#include "CSClothSimComponent.h"

#include "Engine/CollisionProfile.h"
#include "Engine/StaticMesh.h"
#include "GameFramework/Actor.h"
#include "Materials/MaterialInterface.h"
#include "Templates/UnrealTemplate.h"   // TGuardValue
#include "UObject/ConstructorHelpers.h"
#include "UObject/ObjectSaveContext.h"

UCSClothFlowArrowsComponent::UCSClothFlowArrowsComponent(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	PrimaryComponentTick.bCanEverTick = true;
	PrimaryComponentTick.bStartWithTickEnabled = true;
	// 布料组件在 TG_PostPhysics 交完这一帧的场：在它之后取。
	PrimaryComponentTick.TickGroup = TG_PostUpdateWork;
	bTickInEditor = true;
	bAutoActivate = true;

	// 只是看：游戏里（录像、跑测）默认不画，也就不取场。
	SetHiddenInGame(true);
	SetMobility(EComponentMobility::Movable);
	SetCollisionProfileName(UCollisionProfile::NoCollision_ProfileName);
	SetGenerateOverlapEvents(false);
	SetCanEverAffectNavigation(false);
	CastShadow = false;
	bAffectDistanceFieldLighting = false;

	static ConstructorHelpers::FObjectFinderOptional<UStaticMesh> FieldArrow(TEXT("/Engine/EditorResources/FieldNodes/_Resources/SM_FieldArrow.SM_FieldArrow"));
	SetStaticMesh(FieldArrow.Get());

	// 箭头网格自带的 MI_FieldRadiusPreview 没开 ISM 用途：编辑器会自动加上、把两份引擎材质标脏（每次关编辑器都要问存不存）。
	// 换成插件里开了 ISM 用途的青色半透明材质（Color / Opacity 两个参数）。
	static ConstructorHelpers::FObjectFinderOptional<UMaterialInterface> ArrowMaterial(TEXT("/PCGPlugins/ClothSim/M_CSClothFlowArrow.M_CSClothFlowArrow"));
	if (ArrowMaterial.Get()) SetMaterial(0, ArrowMaterial.Get());
}

void UCSClothFlowArrowsComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
	if (!ShouldRender())
	{
		// 看不见时不取场：布料组件也就不必每帧抄一份场的参数。
		StopWatching();
		return;
	}
	UpdateArrows();
}

void UCSClothFlowArrowsComponent::OnUnregister()
{
	StopWatching();
	Super::OnUnregister();
}

void UCSClothFlowArrowsComponent::BeginDestroy()
{
	// CSClothAirField 只在游戏线程上动表（别的线程上调是空操作）。
	StopWatching();
	Super::BeginDestroy();
}

void UCSClothFlowArrowsComponent::PreSave(FObjectPreSaveContext SaveContext)
{
	// 实例每帧从场里重算：存档里不留（清掉以后下一帧再摆上）。先清再交给 ISM，它按清过的实例存包围盒。
	if (!IsTemplate() && GetInstanceCount() > 0)
	{
		TGuardValue<bool> Updating(bUpdatingArrows, true);
		ClearInstances();
		InstanceTransforms.Reset();
	}
	Super::PreSave(SaveContext);
}

#if WITH_EDITOR
bool UCSClothFlowArrowsComponent::Modify(bool bAlwaysMarkDirty)
{
	// ClearInstances / AddInstances / BatchUpdateInstancesTransforms 每次都先 Modify()：每帧重摆那几下不进撤销记录、不标脏关卡。
	// 在细节面板里改属性走的是这之外的 Modify()，照常记录、标脏。
	if (bUpdatingArrows) return false;
	return Super::Modify(bAlwaysMarkDirty);
}
#endif

void UCSClothFlowArrowsComponent::StopWatching()
{
	// 同一个 actor 一起销毁时布料组件可能已标成垃圾：照样放掉它的记录。
	if (UCSClothSimComponent* Cloth = WatchedCloth.Get(/*bEvenIfPendingKill*/ true)) CSClothAirField::Unwatch(Cloth);
	WatchedCloth.Reset();
}

UCSClothSimComponent* UCSClothFlowArrowsComponent::ResolveCloth()
{
	const AActor* Owner = GetOwner();
	UCSClothSimComponent* Found = Owner ? Owner->FindComponentByClass<UCSClothSimComponent>() : nullptr;
	if (Found != WatchedCloth.Get())
	{
		StopWatching();
		if (Found)
		{
			CSClothAirField::Watch(Found);
			WatchedCloth = Found;
		}
	}
	return Found;
}

void UCSClothFlowArrowsComponent::UpdateArrows()
{
	const UStaticMesh* Mesh = GetStaticMesh();
	if (!Mesh) return;

	TGuardValue<bool> Updating(bUpdatingArrows, true);
	const int32 Nx = FMath::Clamp(Count.X, 1, 48);
	const int32 Ny = FMath::Clamp(Count.Y, 1, 48);
	const int32 Nz = FMath::Clamp(Count.Z, 1, 48);
	const int32 Total = Nx * Ny * Nz;
	if (InstanceTransforms.Num() != Total || GetInstanceCount() != Total)
	{
		InstanceTransforms.Init(FTransform(FQuat::Identity, FVector::ZeroVector, FVector::ZeroVector), Total);
		ClearInstances();
		AddInstances(InstanceTransforms, /*bShouldReturnIndices*/ false, /*bWorldSpace*/ true);
	}

	UCSClothSimComponent* Cloth = ResolveCloth();
	const bool bField = Cloth && CSClothAirField::IsActive(Cloth);
	const FBox Body = Cloth ? CSClothAirField::GetBodyBounds(Cloth) : FBox(ForceInit);
	const FVector Center = ((bFollowBody && Body.IsValid) ? Body.GetCenter() : GetComponentLocation()) + CenterOffset;
	const int32 Terms = (bWake ? CSClothAirField::Wake : 0) | (bTurbulence ? CSClothAirField::Turbulence : 0)
		| (bVortex ? CSClothAirField::Vortex : 0) | (bCarry ? CSClothAirField::Carry : 0);

	// 网格的 +X 是箭头的方向；按包围盒在 X 上的范围把箭头摆成以网格点为中点。
	const FBox MeshBounds = Mesh->GetBoundingBox();
	const double MeshLength = FMath::Max(MeshBounds.Max.X - MeshBounds.Min.X, 1.0);
	VisibleArrows = 0;
	int32 Index = 0;
	for (int32 Z = 0; Z < Nz; ++Z)
	{
		for (int32 Y = 0; Y < Ny; ++Y)
		{
			for (int32 X = 0; X < Nx; ++X, ++Index)
			{
				const FVector Point = Center + FVector((X - 0.5 * (Nx - 1)) * Spacing.X, (Y - 0.5 * (Ny - 1)) * Spacing.Y, (Z - 0.5 * (Nz - 1)) * Spacing.Z);
				const FVector Velocity = bField ? CSClothAirField::Sample(Cloth, Point, Terms) : FVector::ZeroVector;
				const double Speed = Velocity.Size();
				if (!(Speed >= double(MinSpeed)) || Speed <= UE_KINDA_SMALL_NUMBER)
				{
					InstanceTransforms[Index] = FTransform(FQuat::Identity, Point, FVector::ZeroVector);
					continue;
				}
				const FVector Direction = Velocity / Speed;
				const double Length = FMath::Clamp(Speed * double(LengthPerSpeed), double(MinArrowLength), double(FMath::Max(MaxArrowLength, MinArrowLength)));
				const double ScaleX = Length / MeshLength;
				const FQuat Rotation = FRotationMatrix::MakeFromX(Direction).ToQuat();
				// 网格尾在 Min.X：把尾挪到 Point − Direction × Length / 2。
				const FVector Tail = Point - Direction * (0.5 * Length);
				const FVector Location = Tail - Rotation.RotateVector(FVector(MeshBounds.Min.X * ScaleX, 0.0, 0.0));
				InstanceTransforms[Index] = FTransform(Rotation, Location, FVector(ScaleX, ArrowThickness, ArrowThickness));
				++VisibleArrows;
			}
		}
	}
	BatchUpdateInstancesTransforms(0, InstanceTransforms, /*bWorldSpace*/ true, /*bMarkRenderStateDirty*/ true, /*bTeleport*/ true);
}
