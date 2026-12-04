#pragma once

#include "CoreMinimal.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "CSClothFlowArrowsComponent.generated.h"

class UCSClothSimComponent;

/**
 * 流体方向：在布料身边的一个网格上，用实例化箭头画出场里的空气往哪流、流多快。挂在带布料组件的 actor 上，
 * 取同一个 actor 上的 UCSClothSimComponent（ACSClothRunSplitActor 自带一个，叫 FlowArrows）。
 *
 * 画的是布料组件最近一帧交给 GPU 的场（代替 Houdini 烟雾 PyroVel / PyroVel2 的那份速度）：跑动尾流、场里的扰动、收回段的旋涡与升力、
 * 收回段跟着身体走，在 CPU 上按 PredictCS 同一套算式取（CSClothAirField::Sample）。箭头朝流向，长度跟速度走，太慢的点缩成 0 不画；
 * 每个网格点一个实例，编辑器视口里也每帧跟着更新。只是看：不改模拟。布料还没放开、场还没起作用时（RunSplit 第 35 帧之前）没有箭头。
 *
 * 箭头的网格、材质用组件自己的 Static Mesh / Materials：默认引擎场节点那只 SM_FieldArrow（+X 朝向、尾在原点、长 80 cm），
 * 材质是插件里的 M_CSClothFlowArrow（开了 ISM 用途；网格自带的 MI_FieldRadiusPreview 没开，编辑器会自动加上并把引擎材质标脏）。
 * 默认游戏里隐藏（Hidden in Game）：录像、跑测里不画；看不见时（Visible 关掉、游戏里隐藏）也不取场。
 * 实例每帧整批重摆：不进撤销记录、不标脏关卡，存盘前清空（存档里没有实例，下一帧再摆上）。
 */
UCLASS(ClassGroup = (CSCloth), meta = (BlueprintSpawnableComponent, PrioritizeCategories = "CS Cloth Flow"))
class COMPUTESHADERGENERATOR_API UCSClothFlowArrowsComponent : public UInstancedStaticMeshComponent
{
	GENERATED_BODY()

public:
	UCSClothFlowArrowsComponent(const FObjectInitializer& ObjectInitializer = FObjectInitializer::Get());

	/** 网格中心跟着身体（锚点包围盒的中心）走；关掉时以本组件的位置为中心。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Flow")
	bool bFollowBody = true;

	/** 网格中心相对身体中心（或本组件）的偏移，世界空间。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Flow", meta = (Units = "cm"))
	FVector CenterOffset = FVector::ZeroVector;

	/** 每个轴上几个箭头。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Flow", meta = (ClampMin = "1", ClampMax = "48"))
	FIntVector Count = FIntVector(11, 11, 4);

	/** 箭头之间的间距，世界空间的 X / Y / Z。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Flow", meta = (Units = "cm"))
	FVector Spacing = FVector(40.0, 40.0, 50.0);

	/** 画哪几项：跑动尾流（WakeGain）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Flow|Terms")
	bool bWake = true;

	/** 场里的扰动（FieldTurbulence，Perlin 旋度噪声）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Flow|Terms")
	bool bTurbulence = true;

	/** 收回段绕身体竖轴的旋涡与升力。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Flow|Terms")
	bool bVortex = true;

	/** 收回段跟着身体走（ReturnCarry）与下沉场。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Flow|Terms")
	bool bCarry = true;

	/** 箭头长度 = 速度 × 它（s），夹在 [MinArrowLength, MaxArrowLength] 里。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Flow|Look", meta = (ClampMin = "0.0", Units = "s"))
	float LengthPerSpeed = 0.08f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Flow|Look", meta = (ClampMin = "0.0", Units = "cm"))
	float MinArrowLength = 8.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Flow|Look", meta = (ClampMin = "0.0", Units = "cm"))
	float MaxArrowLength = 45.0f;

	/** 速度低于它的点不画箭头。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Flow|Look", meta = (ClampMin = "0.0", Units = "cm/s"))
	float MinSpeed = 10.0f;

	/** 箭头粗细（相对箭头网格原本的粗细）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Cloth Flow|Look", meta = (ClampMin = "0.01"))
	float ArrowThickness = 0.35f;

	/** 正在画的布料组件（没有时为空）。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth Flow")
	UCSClothSimComponent* GetCloth() const { return WatchedCloth.Get(); }

	/** 这一帧画出来的箭头数（速度够的点）。 */
	UFUNCTION(BlueprintPure, Category = "CS Cloth Flow")
	int32 GetVisibleArrowCount() const { return VisibleArrows; }

	//~ UActorComponent interface
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;
	virtual void OnUnregister() override;

	//~ UObject interface
	virtual void BeginDestroy() override;
	virtual void PreSave(FObjectPreSaveContext SaveContext) override;
#if WITH_EDITOR
	virtual bool Modify(bool bAlwaysMarkDirty = true) override;
#endif

private:
	/** 同一个 actor 上的布料组件；换了就把场的记录挪过去。 */
	UCSClothSimComponent* ResolveCloth();
	void StopWatching();
	void UpdateArrows();

	TWeakObjectPtr<UCSClothSimComponent> WatchedCloth;
	TArray<FTransform> InstanceTransforms;
	int32 VisibleArrows = 0;

	/** 正在重摆实例：这期间 ISM 自己调的 Modify() 不进撤销记录、不标脏关卡。 */
	bool bUpdatingArrows = false;
};
