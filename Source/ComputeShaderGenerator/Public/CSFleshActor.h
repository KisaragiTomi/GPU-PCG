#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "CSFleshActor.generated.h"

class UCSFleshSimComponent;
class UCSMeshRenderComponent;
class UMaterialInterface;

/**
 * 摆进关卡就能看的肉块：求解组件（UCSFleshSimComponent，肉块列表在它的 Bodies 里）+ 画输出网格的渲染组件。
 * 默认两颗肉球对撞后落地。网格在编辑器里也建（首帧 tick 兜底），模拟默认只在 PIE / 游戏里跑。
 */
UCLASS()
class COMPUTESHADERGENERATOR_API ACSFleshActor : public AActor
{
	GENERATED_BODY()

public:
	ACSFleshActor();

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "CS Flesh")
	TObjectPtr<UCSFleshSimComponent> FleshComponent;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "CS Flesh")
	TObjectPtr<UCSMeshRenderComponent> RenderComponent;

	/** 为空时用 /PCGPlugins/MeshBoolean/M_VertexColor（各块按 FCSFleshBodySpec::Color 着色）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh")
	TObjectPtr<UMaterialInterface> Material;

	/** 按当前的 Bodies 重建（四面体网格、GPU 状态、输出网格）。 */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "CS Flesh")
	void RebuildFlesh();

	/** 摆回 rest 姿态与起始速度。 */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "CS Flesh")
	void ResetFlesh();

	virtual void OnConstruction(const FTransform& Transform) override;
	virtual void BeginPlay() override;
	virtual void Tick(float DeltaSeconds) override;
	virtual bool ShouldTickIfViewportsOnly() const override { return true; }

#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

private:
	bool CanBuildFlesh() const;

	bool bBuilt = false;
	bool bRebuildPending = false;
};
