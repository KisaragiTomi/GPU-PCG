#pragma once

#include "CoreMinimal.h"

class UCSClothSimComponent;
struct FCSClothFrameParams;

/**
 * 场里的空气（代替 Houdini 烟雾 PyroVel / PyroVel2 的那份速度）最近一帧的参数，给 UCSClothFlowArrowsComponent 画流向箭头用。
 *
 * 只记被可视化盯着的布料组件（Watch）：UCSClothSimComponent::StepSimulation 打包好交给 GPU 的那份参数后调 Record，
 * Sample 在 CPU 上按 PredictCS 同一套算式（CSCloth_Wake / CSCloth_FieldNoise / CSCloth_ReturnVortex）取一点的速度。
 * 只读，不影响模拟；游戏线程独占。
 */
namespace CSClothAirField
{
	/** Sample 的 Terms 按位挑项。 */
	enum ETerm : int32
	{
		Wake = 1,         // 跑动尾流（WakeGain）
		Turbulence = 2,   // 场里的扰动（FieldTurbulence，Perlin 向量势的旋度）
		Vortex = 4,       // 收回段绕身体竖轴的旋涡与升力（ReturnVortexSpeed / ReturnVortexLift）
		Carry = 8,        // 收回段跟着身体走（ReturnCarry）与下沉场（SinkSpeed）
		All = 15,
	};

	/** 开始 / 停止记这个组件的场（箭头组件找到布料时调 Watch，没了、看不见时 Unwatch）。 */
	void Watch(const UCSClothSimComponent* Component);
	void Unwatch(const UCSClothSimComponent* Component);

	/** StepSimulation 每帧调：bActive = 这一帧有场在起作用（带锚点、已放开、FieldDrag > 0）。BodyBounds 是锚点的世界包围盒（没有时无效）。 */
	void Record(const UCSClothSimComponent* Component, bool bActive, const FVector& SimOrigin, const FBox& BodyBounds,
		const FCSClothFrameParams& Params);

	/** 组件放掉模拟 / 销毁时调：记的那份作废。 */
	void Forget(const UCSClothSimComponent* Component);

	/** 最近一帧有没有场在起作用。 */
	bool IsActive(const UCSClothSimComponent* Component);

	/** 最近一帧锚点（身体）的世界包围盒；没有记过时无效。 */
	FBox GetBodyBounds(const UCSClothSimComponent* Component);

	/**
	 * 世界里一点的空气速度（cm/s）。逐块的收回进度在这里取全局进度（AnchorReturn），离锚点最后 40 cm 的渐弱与「不往离锚点更远的方向吹」
	 * 不算：看的是空气往哪流，不是某个粒子此刻受的力。没有场时返回 0。
	 */
	FVector Sample(const UCSClothSimComponent* Component, const FVector& WorldPosition, int32 Terms = All);
}
