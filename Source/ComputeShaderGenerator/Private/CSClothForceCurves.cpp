#include "CSClothForceCurves.h"

#include "Curves/RichCurve.h"

namespace
{
// Unity/jumbo 构建共享 TU：本文件的 file-local 名字一律带 CSClothForceCurves_ 前缀。

/** 一个键：帧、值、斜率（值 / 帧）。 */
struct FCSClothForceCurves_Key
{
	float Frame;
	float Value;
	float Slope;
};

// 放开阈值：vellumsolver13 的 high 通道 1015 帧 6 → 1023 帧 0、两头斜率 −24 /s（÷ 6、换到录像帧：第 35 → 55 帧 1 → 0，斜率 −1/15 每帧）。
// 原通道是一段贝塞尔，两个键的 Hermite 与它逐帧取值（6 / 5.09 / 4.31 / … / 0）一致到 0.001。
const FCSClothForceCurves_Key CSClothForceCurves_Release[] = {
	{35.0f, 1.0f, -0.0667f}, {55.0f, 0.0f, -0.0667f}};

// 收回进度：vellumsolver14 stiffness 通道（1047 帧 0 → 1071 帧 2，先慢后快）÷ 2。原来 12 个键是逐 7.5 帧取的值，这里是
// Saved/RunSplitLoop/fit_keys.py 的 decimate 留下的最少的键（三次 Hermite、切线 = 导数），全程差 < 0.006。
const FCSClothForceCurves_Key CSClothForceCurves_RopeReturn[] = {
	{115.0f, 0.0f, 0.0f}, {145.0f, 0.106f, 0.00899f}, {160.0f, 0.3245f, 0.02281f}, {170.0f, 0.73f, 0.06846f}, {175.0f, 1.0f, 0.0f}};

// 停层距离（cm）：offsetnoise < 0.5 的块 1.5 m（第 195 帧前一直是，曲线外按首键的值延伸）；return（1079 → 1080 帧 = 第 195 → 197.5 帧）
// 后照 Houdini 的棘轮每帧（24 fps）收 10% + 5 cm（r ← 0.9 r − 5），第 230 帧收完。五个键，全程差 < 0.7 cm。
const FCSClothForceCurves_Key CSClothForceCurves_RopeHold[] = {
	{195.0f, 150.0f, -8.0f}, {197.5f, 130.0f, -7.6f}, {225.0f, 6.49f, -2.385f}, {227.5f, 0.84f, -1.297f}, {232.5f, 0.0f, 0.0f}};

void CSClothForceCurves_SetCubic(FRuntimeFloatCurve& Curve, TConstArrayView<FCSClothForceCurves_Key> Keys)
{
	Curve.ExternalCurve = nullptr;
	TArray<FRichCurveKey> Out;
	Out.Reserve(Keys.Num());
	for (const FCSClothForceCurves_Key& Key : Keys)
	{
		FRichCurveKey& Written = Out.Emplace_GetRef(Key.Frame, Key.Value, Key.Slope, Key.Slope, RCIM_Cubic);
		Written.TangentMode = RCTM_User;
	}
	Curve.GetRichCurve()->SetKeys(Out);
}

void CSClothForceCurves_SetKeys(FRuntimeFloatCurve& Curve, TConstArrayView<FVector2f> Keys, ERichCurveInterpMode Mode)
{
	Curve.ExternalCurve = nullptr;
	TArray<FRichCurveKey> Out;
	Out.Reserve(Keys.Num());
	for (const FVector2f& Key : Keys) Out.Emplace(Key.X, Key.Y, 0.0f, 0.0f, Mode);
	Curve.GetRichCurve()->SetKeys(Out);
}

/** 倍数曲线：一个键的 1（曲线外按它延伸，整段是 1）。 */
void CSClothForceCurves_One(FRuntimeFloatCurve& Curve)
{
	CSClothForceCurves_SetKeys(Curve, { FVector2f(0.0f, 1.0f) }, RCIM_Linear);
}

void CSClothForceCurves_ApplyRunSplit(UCSClothForceCurves& Set)
{
	Set.FrameRate = 60.0f;
	CSClothForceCurves_SetCubic(Set.Release, CSClothForceCurves_Release);
	// 尾流烟的源：pyrosolver4 的源速度缩放 1023 → 1028 帧 1 → 0（第 55 → 67.5 帧）；两个线性键，之前按首键的 1 延伸。
	CSClothForceCurves_SetKeys(Set.WakeSource, { FVector2f(55.0f, 1.0f), FVector2f(67.5f, 0.0f) }, RCIM_Linear);
	CSClothForceCurves_One(Set.Swirl);
	// 粒子的螺旋线曲线力：只有拉回段的解算器（vellumsolver14，1047 帧 = 第 115 帧起）里接着。阶跃（常数插值）。
	CSClothForceCurves_SetKeys(Set.ParticleCurveForce, { FVector2f(0.0f, 0.0f), FVector2f(115.0f, 1.0f) }, RCIM_Constant);
	CSClothForceCurves_One(Set.Wind);
	CSClothForceCurves_SetCubic(Set.RopeReturn, CSClothForceCurves_RopeReturn);
	CSClothForceCurves_SetCubic(Set.RopeHold, CSClothForceCurves_RopeHold);
	CSClothForceCurves_One(Set.Cloth);
}
}

UCSClothForceCurves::UCSClothForceCurves()
{
	CSClothForceCurves_ApplyRunSplit(*this);
}

void UCSClothForceCurves::ResetToRunSplitDefaults()
{
	Modify();
	CSClothForceCurves_ApplyRunSplit(*this);
#if WITH_EDITOR
	PostEditChange();
#endif
}

bool UCSClothForceCurves::HasKeys(const FRuntimeFloatCurve& Curve)
{
	const FRichCurve* Rich = Curve.GetRichCurveConst();
	return Rich && Rich->GetNumKeys() > 0;
}

float UCSClothForceCurves::Eval(const FRuntimeFloatCurve& Curve, float Frame, float Default)
{
	const FRichCurve* Rich = Curve.GetRichCurveConst();
	return (Rich && Rich->GetNumKeys() > 0) ? Rich->Eval(Frame, Default) : Default;
}
