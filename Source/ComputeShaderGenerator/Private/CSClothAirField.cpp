#include "CSClothAirField.h"

#include "CSClothSimComponent.h"
#include "CSClothSimRender.h"     // FCSClothFrameParams
#include "Math/UnrealMathUtility.h"
#include "UObject/ObjectKey.h"

namespace
{
// Unity/jumbo 构建共享 TU：file-local 名字一律带 CSClothAir_ 前缀。

/** 一个组件最近一帧的场参数（取值与 CSCloth_RecordFrame 交给 PredictCS 的相同）。 */
struct FCSClothAir_Snapshot
{
	int32 Watchers = 0;
	bool bActive = false;
	FVector SimOrigin = FVector::ZeroVector;
	FBox BodyBounds = FBox(ForceInit);
	/** 2 个 float4 / 采样：(轨迹点 xyz（sim 空间）, 年龄 s)、(那一刻身体的速度 xyz, 身体半高 cm)。 */
	TArray<FVector4f> WakeSamples;
	float WakeGain = 0.0f;
	float InvWakeRadiusSq = 0.0f;
	float WakeDecay = 0.0f;
	float FieldTurbulence = 0.0f;
	float FieldNoiseFrequency = 0.0f;
	FVector3f FieldNoiseOffset = FVector3f::ZeroVector;
	FVector3f VortexCenter = FVector3f::ZeroVector;
	float VortexSense = 1.0f;
	float ReturnVortexSpeed = 0.0f;
	float ReturnVortexWeight = -1.0f;
	float ReturnVortexLift = 0.0f;
	float SinkSpeed = 0.0f;
	float AnchorReturn = 0.0f;
	FVector3f ReturnCarryVelocity = FVector3f::ZeroVector;
};

TMap<FObjectKey, FCSClothAir_Snapshot>& CSClothAir_Snapshots()
{
	static TMap<FObjectKey, FCSClothAir_Snapshot> Snapshots;
	return Snapshots;
}

const FCSClothAir_Snapshot* CSClothAir_Find(const UCSClothSimComponent* Component)
{
	return Component ? CSClothAir_Snapshots().Find(FObjectKey(Component)) : nullptr;
}
}

namespace CSClothAirField
{
void Watch(const UCSClothSimComponent* Component)
{
	if (!IsInGameThread()) return;   // 只在游戏线程上记、取
	if (Component) ++CSClothAir_Snapshots().FindOrAdd(FObjectKey(Component)).Watchers;
}

void Unwatch(const UCSClothSimComponent* Component)
{
	if (!IsInGameThread()) return;   // 只在游戏线程上记、取
	if (!Component) return;
	const FObjectKey Key(Component);
	FCSClothAir_Snapshot* Snapshot = CSClothAir_Snapshots().Find(Key);
	if (Snapshot && --Snapshot->Watchers <= 0) CSClothAir_Snapshots().Remove(Key);
}

void Record(const UCSClothSimComponent* Component, bool bActive, const FVector& SimOrigin, const FBox& BodyBounds,
	const FCSClothFrameParams& Params)
{
	if (!IsInGameThread()) return;   // 只在游戏线程上记、取
	FCSClothAir_Snapshot* Snapshot = Component ? CSClothAir_Snapshots().Find(FObjectKey(Component)) : nullptr;
	if (!Snapshot) return;   // 没有可视化盯着：不记
	Snapshot->bActive = bActive;
	Snapshot->SimOrigin = SimOrigin;
	Snapshot->BodyBounds = BodyBounds;
	// 与 CSCloth_RecordFrame 填 PredictCS 参数时同样的夹取。
	Snapshot->WakeSamples = Params.WakeSamples;
	Snapshot->WakeGain = Params.WakeGain;
	const float WakeRadius = FMath::Max(Params.WakeRadius, 1.0f);
	Snapshot->InvWakeRadiusSq = 1.0f / (WakeRadius * WakeRadius);
	Snapshot->WakeDecay = FMath::Max(Params.WakeDecay, 0.0f);
	Snapshot->FieldTurbulence = FMath::Max(Params.FieldTurbulence, 0.0f);
	Snapshot->FieldNoiseFrequency = Params.FieldNoiseFrequency;
	Snapshot->FieldNoiseOffset = Params.FieldNoiseOffset;
	Snapshot->VortexCenter = Params.VortexCenter;
	Snapshot->VortexSense = Params.VortexSense;
	Snapshot->ReturnVortexSpeed = Params.ReturnVortexSpeed;
	Snapshot->ReturnVortexWeight = Params.ReturnVortexWeight;
	Snapshot->ReturnVortexLift = Params.ReturnVortexLift;
	Snapshot->SinkSpeed = Params.SinkSpeed;
	Snapshot->AnchorReturn = Params.AnchorReturn;
	Snapshot->ReturnCarryVelocity = Params.ReturnCarryVelocity;
}

void Forget(const UCSClothSimComponent* Component)
{
	if (!IsInGameThread()) return;   // 只在游戏线程上记、取
	FCSClothAir_Snapshot* Snapshot = Component ? CSClothAir_Snapshots().Find(FObjectKey(Component)) : nullptr;
	if (!Snapshot) return;
	const int32 Watchers = Snapshot->Watchers;
	*Snapshot = FCSClothAir_Snapshot();
	Snapshot->Watchers = Watchers;
}

bool IsActive(const UCSClothSimComponent* Component)
{
	const FCSClothAir_Snapshot* Snapshot = CSClothAir_Find(Component);
	return Snapshot && Snapshot->bActive;
}

FBox GetBodyBounds(const UCSClothSimComponent* Component)
{
	const FCSClothAir_Snapshot* Snapshot = CSClothAir_Find(Component);
	return Snapshot ? Snapshot->BodyBounds : FBox(ForceInit);
}

FVector Sample(const UCSClothSimComponent* Component, const FVector& WorldPosition, int32 Terms)
{
	const FCSClothAir_Snapshot* S = CSClothAir_Find(Component);
	if (!S || !S->bActive) return FVector::ZeroVector;
	const FVector3f X(WorldPosition - S->SimOrigin);
	FVector3f Field = FVector3f::ZeroVector;

	// 收回段的旋涡（PredictCS：rest 时刻的旋流按 VortexRamp 换成 CSCloth_ReturnVortex，再加升力）。全局强度 < 0 时 shader 按每一块
	// 的收回进度在前 1/8 里渐入（saturate(进度 × 8)），这里用全局进度代替；离锚点最后 40 cm 的渐弱不算。
	if (Terms & Vortex)
	{
		const float VortexRamp = S->ReturnVortexWeight >= 0.0f
			? FMath::Clamp(S->ReturnVortexWeight, 0.0f, 1.0f) : FMath::Clamp(S->AnchorReturn * 8.0f, 0.0f, 1.0f);
		if (VortexRamp > 0.0f)
		{
			if (S->ReturnVortexSpeed > 0.0f)
			{
				const FVector2f R(X.X - S->VortexCenter.X, X.Y - S->VortexCenter.Y);
				const float Len = R.Size();
				if (Len > 1e-3f) Field += FVector3f(-R.Y, R.X, 0.0f) * (S->VortexSense * S->ReturnVortexSpeed / Len * VortexRamp);
			}
			Field.Z += S->ReturnVortexLift * VortexRamp;
		}
	}

	// 跑动尾流（CSCloth_Wake）：每个轨迹点那一刻的身体速度 × 高斯（到那一刻身体竖向线段的距离）× exp(−年龄 × WakeDecay)，按权重和归一。
	const int32 NumWake = S->WakeSamples.Num() / 2;
	if ((Terms & Wake) && NumWake > 0)
	{
		FVector3f Sum = FVector3f::ZeroVector;
		float WeightSum = 0.0f;
		for (int32 K = 0; K < NumWake; ++K)
		{
			const FVector4f& A = S->WakeSamples[K * 2 + 0];
			const FVector4f& B = S->WakeSamples[K * 2 + 1];
			const float Dx = X.X - A.X;
			const float Dy = X.Y - A.Y;
			const float Dz = FMath::Max(FMath::Abs(X.Z - A.Z) - B.W, 0.0f);
			const float W = FMath::Exp(-(Dx * Dx + Dy * Dy + Dz * Dz) * S->InvWakeRadiusSq);
			Sum += FVector3f(B.X, B.Y, B.Z) * (W * FMath::Exp(-A.W * S->WakeDecay));
			WeightSum += W;
		}
		Field += Sum * (S->WakeGain / FMath::Max(WeightSum, 1.0f));
	}

	// 收回段跟着身体走（ReturnCarryVelocity × 这个粒子的收回进度）与下沉场：这里取全局进度。
	if (Terms & Carry)
	{
		Field += S->ReturnCarryVelocity * FMath::Clamp(S->AnchorReturn, 0.0f, 1.0f);
		Field.Z -= S->SinkSpeed;
	}

	// 场里的扰动（CSCloth_FieldNoise）：Perlin 向量势的旋度，中心差分。FMath::PerlinNoise3D 就是 GPU 那份 VinePerlinNoise3D 的原版。
	if ((Terms & Turbulence) && S->FieldTurbulence > 0.0f)
	{
		const FVector Q = FVector(X) * double(S->FieldNoiseFrequency) + FVector(S->FieldNoiseOffset);
		const double H = 0.05;
		const FVector O1(31.7, 47.3, 13.1);
		const FVector O2(71.9, 5.3, 89.2);
		const FVector DX(H, 0.0, 0.0);
		const FVector DY(0.0, H, 0.0);
		const FVector DZ(0.0, 0.0, H);
		const auto N = [](const FVector& P) { return FMath::PerlinNoise3D(P); };
		const float ZdY = N(Q + O2 + DY) - N(Q + O2 - DY);
		const float YdZ = N(Q + O1 + DZ) - N(Q + O1 - DZ);
		const float XdZ = N(Q + DZ) - N(Q - DZ);
		const float ZdX = N(Q + O2 + DX) - N(Q + O2 - DX);
		const float YdX = N(Q + O1 + DX) - N(Q + O1 - DX);
		const float XdY = N(Q + DY) - N(Q - DY);
		Field += FVector3f(ZdY - YdZ, XdZ - ZdX, YdX - XdY) * (S->FieldTurbulence / (2.0f * float(H)));
	}
	return FVector(Field);
}
}
