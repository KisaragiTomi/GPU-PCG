#include "CSClothCurveSet.h"

#include "CSClothSimComponent.h"
#include "Curves/RichCurve.h"

namespace
{
// Unity/jumbo 构建共享 TU：本文件的 file-local 名字一律带 CSClothCurveSet_ 前缀。

/** 一个键：帧（60 fps，第 30 帧放开）、值、斜率（值 / 帧）。三次插值、手动切线 —— FRichCurve 按 Hermite 求值。 */
struct FCSClothCurveSet_Key
{
	float Frame;
	float Value;
	float Slope;
};

constexpr float CSClothCurveSet_Fps = 60.0f;
constexpr float CSClothCurveSet_ReleaseFrame = 30.0f;

// FallSplit 演示的曲线（2026-11-18）。来历：11-17 按用户 Houdini 里 Retime 的那条走速加了效果时钟，曲线按效果时间取、往外与下沉
// 乘走速；11-18 改成曲线资产时把效果时钟烘进曲线（每帧按组件的梯形积分算效果时间，取原曲线的值，往外 / 下沉再乘走速），
// 横轴换成录像的帧，再用单调三次（PCHIP 斜率）挑最少的键拟合（绳与刚度误差 ≤ 0.003、近约束下限 ≤ 0.4 cm、三种力 ≤ 0.01）。
// 帧号与录像一致：第 30 帧放开，第 111 帧圆罩到顶，收回段第 110 帧起走。
//
// 绳长（胀开时占全长的比例）：原片第 2–9 帧冲出去的节奏（用户 11-16「爆炸到最大位置的时间太长了，前几帧要快一些」）——
// 第 35 / 40 / 45 帧 38% / 62% / 74%；之后 Retime 放慢（第 51–95 帧几乎停在 82–86%），第 111 帧到全长、斜率为 0。
const FCSClothCurveSet_Key CSClothCurveSet_RopeLength[] = {
	{30.0f, 0.0f, 0.044776f}, {31.0f, 0.051097f, 0.058085f}, {33.0f, 0.191218f, 0.083707f}, {34.0f, 0.290376f, 0.09423f},
	{35.0f, 0.380145f, 0.077451f}, {36.0f, 0.44825f, 0.05956f}, {38.0f, 0.551221f, 0.041213f}, {40.0f, 0.619937f, 0.031261f},
	{42.0f, 0.67729f, 0.023553f}, {45.0f, 0.735969f, 0.014984f}, {48.0f, 0.772397f, 0.008365f}, {56.0f, 0.819451f, 0.002668f},
	{62.0f, 0.830145f, 0.000891f}, {75.0f, 0.837211f, 0.000767f}, {89.0f, 0.855728f, 0.002051f}, {97.0f, 0.886063f, 0.005305f},
	{101.0f, 0.91724f, 0.00906f}, {104.0f, 0.949125f, 0.008854f}, {111.0f, 1.0f, 0.0f}};
// 收回进度：圆罩胀满就收（用户 11-13「胀开和收缩之间不停」），一开收就加速（11-16）—— 第 110 帧起 6 帧里从 0 斜率匀加速、之后每帧
// 0.00935 匀速走，第 221 帧到 1。每一块按自己的快慢倍数 ×1–×3 与 EaseOut 走，最慢的块约第 170 帧收一半。
const FCSClothCurveSet_Key CSClothCurveSet_RopeReturn[] = {
	{110.0f, 0.0f, 0.0f}, {115.0f, 0.015101f, 0.004657f}, {118.0f, 0.040912f, 0.00893f}, {123.0f, 0.087662f, 0.00935f},
	{141.0f, 0.255962f, 0.00935f}, {196.0f, 0.770212f, 0.00935f}, {212.0f, 0.919812f, 0.00935f}, {218.0f, 0.975912f, 0.008567f},
	{221.0f, 1.0f, 0.0f}};
// 近约束下限（m）：Houdini 那边所有绳一起收的那条绳长（用户 11-15「还原原视频 43 帧左右的身体近处效果」），换到录像的帧：
// 第 110 帧 1.68 m，第 150 帧前后 0.55 m，第 175 帧 0.18 m，第 239 帧收到 0。
const FCSClothCurveSet_Key CSClothCurveSet_RopeNear[] = {
	{110.0f, 1.675f, 0.0f}, {115.0f, 1.634583f, -0.01014f}, {125.0f, 1.485877f, -0.018919f}, {128.0f, 1.415857f, -0.02652f},
	{135.0f, 1.189957f, -0.036882f}, {142.0f, 0.888751f, -0.045043f}, {145.0f, 0.748606f, -0.043954f},
	{149.0f, 0.583525f, -0.036954f}, {153.0f, 0.449708f, -0.027269f}, {158.0f, 0.336001f, -0.018019f},
	{162.0f, 0.275578f, -0.01157f}, {171.0f, 0.195663f, -0.006119f}, {179.0f, 0.157977f, -0.003273f},
	{207.0f, 0.094494f, -0.002963f}, {222.0f, 0.035199f, -0.003614f}, {229.0f, 0.011497f, -0.001768f}, {239.0f, 0.0f, 0.0f}};
// 绳的刚度比例：Houdini stiffnesschange 的 1 − 它（hip 求值采样，放开后 0.08 s 起绷紧、1.84 s 到最大），按 Retime 拉长：
// 第 34 帧以前是 0，放慢的那段停在 7–9%，第 187 帧到 1。
const FCSClothCurveSet_Key CSClothCurveSet_RopeStiffness[] = {
	{34.0f, 0.0f, 0.0f}, {57.0f, 0.066327f, 0.001156f}, {92.0f, 0.090294f, 0.001329f}, {103.0f, 0.133573f, 0.005742f},
	{107.0f, 0.168148f, 0.009808f}, {116.0f, 0.275053f, 0.012761f}, {138.0f, 0.586447f, 0.013572f}, {157.0f, 0.834577f, 0.010437f},
	{171.0f, 0.958242f, 0.006062f}, {177.0f, 0.987575f, 0.002085f}, {187.0f, 1.0f, 0.0f}};
// 旋涡：放开起就有 20%，第 60 帧起按 smoothstep 变强、第 108 帧到 1（用户 11-18「让旋转场初始就存在，只是比较弱只有 20%，在 60 帧
// 时开始变强 108 帧时最强，增长为非线性」）。两端斜率为 0 的三次就是 smoothstep。
const FCSClothCurveSet_Key CSClothCurveSet_Vortex[] = {
	{60.0f, 0.2f, 0.0f}, {108.0f, 1.0f, 0.0f}};
// 往外：放开就冲（用户 11-16），第 40 帧起跟着 Retime 的走速慢下来，第 95–101 帧回升到三成，第 106 帧前渐出（只推到绳长，
// 收回段之前已经没了）。
const FCSClothCurveSet_Key CSClothCurveSet_Outward[] = {
	{39.0f, 1.0f, 0.0f}, {42.0f, 0.975364f, -0.012895f}, {46.0f, 0.836951f, -0.046306f}, {50.0f, 0.557073f, -0.065674f},
	{54.0f, 0.309573f, -0.044185f}, {61.0f, 0.079281f, -0.01108f}, {68.0f, 0.03265f, 0.0f}, {83.0f, 0.097499f, 0.006951f},
	{91.0f, 0.207782f, 0.015066f}, {98.0f, 0.323529f, 0.0f}, {101.0f, 0.248979f, -0.037378f}, {102.0f, 0.190567f, -0.064524f},
	{104.0f, 0.042102f, -0.050492f}, {105.0f, 0.001897f, -0.003622f}, {106.0f, 0.0f, 0.0f}};
// 下沉：原片 f12 → f21 下半截落到地面铺开（用户 11-13「加下沉场」）；Retime 以后主要落在圆罩到顶那几帧（第 100–118 帧），
// 第 124 帧前渐出。
const FCSClothCurveSet_Key CSClothCurveSet_Sink[] = {
	{49.0f, 0.0f, 0.0f}, {52.0f, 0.06167f, 0.014419f}, {55.0f, 0.094983f, 0.0f}, {62.0f, 0.038522f, -0.002562f},
	{71.0f, 0.025282f, 0.0f}, {85.0f, 0.103731f, 0.008993f}, {91.0f, 0.204124f, 0.020866f}, {97.0f, 0.370395f, 0.035012f},
	{101.0f, 0.552397f, 0.054855f}, {103.0f, 0.683703f, 0.056848f}, {108.0f, 0.924826f, 0.030628f}, {110.0f, 0.972921f, 0.011267f},
	{114.0f, 1.0f, 0.0f}, {116.0f, 0.931798f, -0.054711f}, {117.0f, 0.825871f, -0.122346f}, {120.0f, 0.357108f, -0.142262f},
	{122.0f, 0.093256f, -0.068903f}, {124.0f, 0.0f, 0.0f}};
// 三种力的速度（cm/s）：旋涡 500、往外 3000、下沉 300。胶在第 148–184 帧断开，圈在第 87 帧开口（同样按 Retime 换到录像的帧）。
const FVector CSClothCurveSet_ForceSpeed(500.0, 3000.0, 300.0);
const FVector2D CSClothCurveSet_GlueBreakFrames(148.0, 184.0);
constexpr float CSClothCurveSet_RingOpenFrame = 87.0f;

/**
 * 键写进曲线：横轴 = (帧 − FrameOffset) × TimeScale，值 = 值 × ValueScale + ValueOffset，斜率随之换算。三次插值、手动切线，
 * 曲线外按首尾的值延伸。
 */
void CSClothCurveSet_Write(FRichCurve& Curve, TConstArrayView<FCSClothCurveSet_Key> Keys, float FrameOffset, float TimeScale,
	float ValueScale = 1.0f, float ValueOffset = 0.0f)
{
	TArray<FRichCurveKey> Out;
	Out.Reserve(Keys.Num());
	for (const FCSClothCurveSet_Key& Key : Keys)
	{
		const float Slope = Key.Slope * ValueScale / TimeScale;
		FRichCurveKey& Written = Out.Emplace_GetRef((Key.Frame - FrameOffset) * TimeScale, Key.Value * ValueScale + ValueOffset, Slope, Slope, RCIM_Cubic);
		Written.TangentMode = RCTM_User;
	}
	Curve.SetKeys(Out);
}
}

UCSClothCurveSet::UCSClothCurveSet()
{
	CSClothFallSplitCurves::Apply(*this);
}

FRichCurve* UCSClothCurveSet::FindChannel(FName Curve, int32 Channel)
{
	return const_cast<FRichCurve*>(static_cast<const UCSClothCurveSet*>(this)->FindChannel(Curve, Channel));
}

const FRichCurve* UCSClothCurveSet::FindChannel(FName Curve, int32 Channel) const
{
	static const FName RopeName(TEXT("Rope"));
	static const FName ForcesName(TEXT("Forces"));
	static const FName StiffnessName(TEXT("RopeStiffness"));
	static const FName PaceName(TEXT("Pace"));
	if (Curve == RopeName) return Rope.GetRichCurveConst(Channel);
	if (Curve == ForcesName) return Forces.GetRichCurveConst(Channel);
	if (Channel != 0) return nullptr;
	if (Curve == StiffnessName) return RopeStiffness.GetRichCurveConst();
	if (Curve == PaceName) return Pace.GetRichCurveConst();
	return nullptr;
}

bool UCSClothCurveSet::SetChannelKeys(FName Curve, int32 Channel, const TArray<FVector>& Keys)
{
	FRichCurve* Target = FindChannel(Curve, Channel);
	if (!Target) return false;
	Modify();
	TArray<FCSClothCurveSet_Key> Converted;
	Converted.Reserve(Keys.Num());
	for (const FVector& Key : Keys) Converted.Add({float(Key.X), float(Key.Y), float(Key.Z)});
	Converted.Sort([](const FCSClothCurveSet_Key& A, const FCSClothCurveSet_Key& B) { return A.Frame < B.Frame; });
	CSClothCurveSet_Write(*Target, Converted, 0.0f, 1.0f);
	return true;
}

TArray<FVector> UCSClothCurveSet::GetChannelKeys(FName Curve, int32 Channel) const
{
	TArray<FVector> Keys;
	if (const FRichCurve* Source = FindChannel(Curve, Channel))
	{
		for (const FRichCurveKey& Key : Source->GetConstRefOfKeys()) Keys.Add(FVector(Key.Time, Key.Value, Key.LeaveTangent));
	}
	return Keys;
}

void UCSClothCurveSet::ResetToFallSplitDefaults()
{
	Modify();
	CSClothFallSplitCurves::Apply(*this);
#if WITH_EDITOR
	PostEditChange();
#endif
}

void CSClothFallSplitCurves::Apply(UCSClothCurveSet& Set)
{
	Set.FrameRate = CSClothCurveSet_Fps;
	Set.ReleaseFrame = CSClothCurveSet_ReleaseFrame;
	Set.Rope.ExternalCurve = nullptr;
	Set.Forces.ExternalCurve = nullptr;
	Set.RopeStiffness.ExternalCurve = nullptr;
	Set.Pace.ExternalCurve = nullptr;
	CSClothCurveSet_Write(Set.Rope.VectorCurves[0], CSClothCurveSet_RopeLength, 0.0f, 1.0f);
	CSClothCurveSet_Write(Set.Rope.VectorCurves[1], CSClothCurveSet_RopeReturn, 0.0f, 1.0f);
	CSClothCurveSet_Write(Set.Rope.VectorCurves[2], CSClothCurveSet_RopeNear, 0.0f, 1.0f);
	CSClothCurveSet_Write(*Set.RopeStiffness.GetRichCurve(), CSClothCurveSet_RopeStiffness, 0.0f, 1.0f);
	CSClothCurveSet_Write(Set.Forces.VectorCurves[0], CSClothCurveSet_Vortex, 0.0f, 1.0f);
	CSClothCurveSet_Write(Set.Forces.VectorCurves[1], CSClothCurveSet_Outward, 0.0f, 1.0f);
	CSClothCurveSet_Write(Set.Forces.VectorCurves[2], CSClothCurveSet_Sink, 0.0f, 1.0f);
	Set.Pace.GetRichCurve()->Reset();
	Set.ForceSpeed = CSClothCurveSet_ForceSpeed;
	Set.GlueBreakFrames = CSClothCurveSet_GlueBreakFrames;
	Set.RingOpenFrame = CSClothCurveSet_RingOpenFrame;
	Set.bVortexRealTime = true;
}

void CSClothFallSplitCurves::Apply(UCSClothSimComponent& Component)
{
	// 同一套键换成放开后的秒数：t = (帧 − 30) / 60，斜率 × 60。刚度写成 Houdini 的 stiffnesschange（1 − 比例），下限换成 cm。
	constexpr float Offset = CSClothCurveSet_ReleaseFrame;
	constexpr float Scale = 1.0f / CSClothCurveSet_Fps;
	CSClothCurveSet_Write(*Component.AnchorLengthRamp.GetRichCurve(), CSClothCurveSet_RopeLength, Offset, Scale);
	CSClothCurveSet_Write(*Component.AnchorReturn.GetRichCurve(), CSClothCurveSet_RopeReturn, Offset, Scale);
	CSClothCurveSet_Write(*Component.AnchorNearLength.GetRichCurve(), CSClothCurveSet_RopeNear, Offset, Scale, 100.0f);
	CSClothCurveSet_Write(*Component.AnchorStiffnessFade.GetRichCurve(), CSClothCurveSet_RopeStiffness, Offset, Scale, -1.0f, 1.0f);
	CSClothCurveSet_Write(*Component.ReturnVortexRamp.GetRichCurve(), CSClothCurveSet_Vortex, Offset, Scale);
	CSClothCurveSet_Write(*Component.OutwardRamp.GetRichCurve(), CSClothCurveSet_Outward, Offset, Scale);
	CSClothCurveSet_Write(*Component.SinkRamp.GetRichCurve(), CSClothCurveSet_Sink, Offset, Scale);
	Component.EffectSpeed.GetRichCurve()->Reset();
	Component.bReturnVortexRealTime = true;
	Component.ReturnVortexSpeed = float(CSClothCurveSet_ForceSpeed.X);
	Component.OutwardSpeed = float(CSClothCurveSet_ForceSpeed.Y);
	Component.SinkSpeed = float(CSClothCurveSet_ForceSpeed.Z);
	Component.GlueBreakTimeRange = FVector2D((CSClothCurveSet_GlueBreakFrames.X - Offset) * Scale, (CSClothCurveSet_GlueBreakFrames.Y - Offset) * Scale);
	Component.GlueRingOpenTime = (CSClothCurveSet_RingOpenFrame - Offset) * Scale;
}
