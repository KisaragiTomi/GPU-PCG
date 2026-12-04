#include "CSClothRunSplitActor.h"

#include "CSClothCurveSet.h"
#include "CSClothFlowArrowsComponent.h"
#include "CSClothSimComponent.h"
#include "CSMeshRenderComponent.h"

#include "Components/PointLightComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Materials/MaterialInstanceDynamic.h"

namespace CSClothRunSplitActorLocal
{
/** 曲线在 Time（秒）处的值；没有键时是 Default。 */
static float Eval(const FRuntimeFloatCurve& Curve, double Time, float Default = 0.0f)
{
	const FRichCurve* Rich = Curve.GetRichCurveConst();
	return (Rich && Rich->GetNumKeys() > 0) ? Rich->Eval(float(Time), Default) : Default;
}

/** 每个键平切线的三次插值（键与键之间是 smoothstep）：起跳的弧线要圆滑 —— 放开时粒子带走的是锚点的速度，折线的拐角会让速度一帧跳变。 */
static void SetEasedKeys(FRuntimeFloatCurve& Curve, std::initializer_list<FVector2f> Keys)
{
	FRichCurve* Rich = Curve.GetRichCurve();
	if (!Rich) return;
	Rich->Reset();
	for (const FVector2f& Key : Keys)
	{
		const FKeyHandle Handle = Rich->AddKey(Key.X, Key.Y);
		FRichCurveKey& Added = Rich->GetKey(Handle);
		Added.InterpMode = RCIM_Cubic;
		Added.TangentMode = RCTM_User;
		Added.ArriveTangent = 0.0f;
		Added.LeaveTangent = 0.0f;
	}
}

static void SetLinearKeys(FRuntimeFloatCurve& Curve, std::initializer_list<FVector2f> Keys)
{
	FRichCurve* Rich = Curve.GetRichCurve();
	if (!Rich) return;
	Rich->Reset();
	for (const FVector2f& Key : Keys) Rich->AddKey(Key.X, Key.Y);
}

/** ∫₀^Time 曲线 dt（Simpson，步长不超过 1/240 s）；没有键时就是 Time（倍数恒为 1）。 */
static double Integrate(const FRuntimeFloatCurve& Curve, double Time)
{
	const FRichCurve* Rich = Curve.GetRichCurveConst();
	if (!Rich || Rich->GetNumKeys() == 0 || !(Time > 0.0)) return FMath::Max(Time, 0.0);
	const int32 Steps = 2 * FMath::Clamp(FMath::CeilToInt32(Time * 120.0), 1, 4096);
	const double H = Time / double(Steps);
	double Sum = double(Rich->Eval(0.0f, 1.0f)) + double(Rich->Eval(float(Time), 1.0f));
	for (int32 I = 1; I < Steps; ++I) Sum += double(Rich->Eval(float(H * I), 1.0f)) * ((I & 1) ? 4.0 : 2.0);
	return Sum * H / 3.0;
}
}

ACSClothRunSplitActor::ACSClothRunSplitActor()
{
	RevealBody = CreateDefaultSubobject<USkeletalMeshComponent>(TEXT("RevealBody"));
	RevealBody->SetupAttachment(RootComponent);
	RevealBody->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	RevealBody->SetVisibility(false);

	// 碎片照亮地面的暖光：不投影（灯在身体 / 碎片中间，自己挡光会把地面的光斑切碎），软光源。强度、位置每帧按 GlowLightRamp 设。
	GlowLight = CreateDefaultSubobject<UPointLightComponent>(TEXT("GlowLight"));
	GlowLight->SetupAttachment(RootComponent);
	GlowLight->SetVisibility(false);
	GlowLight->IntensityUnits = ELightUnits::Candelas;
	GlowLight->Intensity = 0.0f;
	GlowLight->LightColor = FColor(255, 170, 90);
	GlowLight->AttenuationRadius = 600.0f;
	GlowLight->SourceRadius = 30.0f;
	GlowLight->CastShadows = false;

	// 流体方向的箭头：每帧按 ClothComponent 交给 GPU 的场重摆，只在编辑器视口里画。
	FlowArrows = CreateDefaultSubobject<UCSClothFlowArrowsComponent>(TEXT("FlowArrows"));
	FlowArrows->SetupAttachment(RootComponent);

	// 切法：起伏斜面切大块（Houdini scatter24 → grid6 → mountain3 → boolean2 shatter），每块一片布；不切两截、没有胶。
	Split.Mode = ECSClothSplitMode::Shatter;
	Split.bSplitHalves = false;
	// 小于约 6 × 6 cm 的块并进邻块：只并 10 cm² 的碎屑时演示角色碎成三四百片纸屑（平均 44 cm²），参考里是卷曲的大条带
	// （Houdini 还先用 removetinypart4 删了 0.2175 m² 以下的小件，这边不删）。
	// 2026-11-27 碎片球对照：40 cm² 时只有 174 块，参考那团碎片球密得多；8 cm² 时 367 块（只并切面挨得太近夹出来的碎屑）。
	Split.ShatterMinPieceArea = 8.0f;
	// 地面不碰撞：Houdini AnimetionRunSplit 没有碰撞、没有地面；碰撞时翻滚的靶子钻到地下的那些锚点上的碎片在地上压成一圈。
	bGroundPlane = false;

	// 动画：原地循环跑；锚点按 RunVelocity 往前挪（GetAnchorTransform）。不停住、不起身（那是 FallSplit 的节奏）。
	bLoopAnimation = true;
	bHoldPoseUntilReturn = false;
	bStartOnHoldPose = false;
	StartTime = 0.0f;
	// 放开在第 35 帧（0.58 s），拉回到第 240 帧前后收完（Houdini 1098 帧 = 第 242.5 帧），再停一会儿重播。
	LoopPeriod = 4.5f;

	UCSClothSimComponent* Cloth = ClothComponent;
	// 布（Houdini vellumcloth12，每个大块一片）：拉伸 0.1 × 10⁻¹ = 0.01 —— 几乎不抗拉，碎片被风扯成一条条长丝（参考视频
	// 第 1020–1060 帧）；压缩 1e3、密度 0.1（基类已是 0.1）。柔度按基类的口径取刚度的倒数，拉伸与弯曲再各软一倍（刚度减半，见下）。
	Cloth->StretchCompliance = 2.0f / 0.01f;
	Cloth->CompressionCompliance = 1.0f / 1.0e3f;
	// 弯曲：Houdini 1e-4 按二面角算，不抗拉；这边的弯曲是跨边的距离约束，也抗拉。沿用基类的 1.0 时它比拉伸硬 100 倍，
	// 碎片一直是一小片，拉回时也不变形。10 时被风扯成长条、拉回时成条往身上收（参考 1063–1071 帧那种放射状长条）；
	// 30 以上整块拉成大片膜（2026-11-23 编辑器里 1 / 10 / 30 / 100 / 1e4 对照）。
	// 拉伸 / 弯曲柔度从 100 / 10 各翻一倍、刚度减半（用户 2026-11-24：收回时拉得不够，1000 / 30 又拉太长，取原来刚度的一半）。
	// 录像对照（块的直径 ÷ 放开前，第 185 帧中位）：100 / 10 时 1.00，300 / 20 时 1.12，1000 / 30 时 1.37。
	Cloth->BendCompliance = 20.0f;
	// 放开：第 35 帧（Houdini 1015 帧）；放开那一下带着身体的速度（Houdini 碎片的 v 是插值来的身体速度）。
	Cloth->ReleaseDelay = 35.0f / 60.0f;
	Cloth->ReleaseVelocityScale = 1.0f;
	// 绳：碎开段没有（vellumstitch3 刚度 0）；拉回段走到 30 N/m（近乎硬，Houdini 11），每块一样硬、一样快（Houdini 没有逐块倍数）。
	Cloth->AnchorMaxStiffness = 0.0f;
	Cloth->AnchorReturnStiffness = 30.0f;
	Cloth->AnchorStrengthVariation = 1.0f;
	Cloth->AnchorReturnSpeedVariation = 1.0f;
	// 拉回的先后：每根绳的进度 = saturate((拉回曲线 − 0.5·c) / 0.5)，c 是分块给的条带坐标（0.28·块内坐标 + offsetnoise）——
	// 同 Houdini 的 clamp(stiffness − curveu − offsetnoise, 0, 1)，曲线本身就是那条通道 ÷ 2，不再过形状。
	Cloth->ReturnEase = ECSClothReturnEase::Linear;
	Cloth->ReturnTowDelay = 0.5f;
	Cloth->ReturnTowEnd = ECSClothReturnTowEnd::OuterEnd;
	// 绳长：每块 0.79–2.0 m（restlengthnoise 过 kalou_fitvalue8），布自己不胀缩。
	Cloth->AnchorRestLengthRange = FVector2D(79.0, 200.0);
	Cloth->ClothRestScaleRange = FVector2D(1.0, 1.0);
	// 一部分块先停在 1.5 m（offsetnoise < 0.5 的那些，这边按块随机数挑六成），第 197 帧再收到 0；停的那一层是双边的。
	// 六成：参考 1076–1082 帧身体四周的罩子比贴身的那团大得多，四成时罩子稀稀拉拉（2026-11-24 录像对照）。
	Cloth->AnchorNearFraction = 0.6f;
	// 往外推的力度（每 substep 修正违反量的比例 × 它）：1 时停层的块被靶子追上、贴回身上以后，绳一起作用就被一帧推出去一米多
	// （第 155–163 帧最快 85 m/s，用户 2026-11-28「第 160 帧附近有一个明显的强烈跳变」）；0.02 时最快 23 m/s、第 185 帧照样落在 1.5 m。
	Cloth->AnchorNearPush = 0.02f;
	Cloth->AnchorNearCeiling = 0.0f;
	// 停层的块都落在 1.5 m：Houdini 的 restlengthtar 从每块的随机绳长走到 1.5 m，短绳也往外推。
	Cloth->bAnchorNearExact = true;
	// 绳只往短里收，每步最多收 ReturnReelRate × 差 + ReturnReelSpeed。Houdini 是每帧（24 fps）10% 的差 + 5 cm（−ln 0.9 × 24 ≈ 2.53 /s
	// 与 120 cm/s）；照搬时这边的碎片在拉回开始时离身体 2 m 多，要 0.6–0.8 s 才收得回来：整段匀速往里收，停在 1.5 m 的那层第 195 帧
	// 还在 1.8 m 外，参考第 80 帧（return）那一下「罩子收回身上」看不出来，3.83 s 换原身体时还差 36 cm（用户 2026-11-24）。
	// 5 /s + 250 cm/s：其余的块第 185–195 帧回到身上，停层的块正好停在 1.5 m，return 后第 205 帧 51 cm、第 215 帧收齐（对上参考 82 → 86 帧）。
	Cloth->ReturnReelRate = 5.0f;
	Cloth->ReturnReelSpeed = 250.0f;
	// 场：速度几乎每步换成空气的速度（popadvectbyvolumes 的 velblend 0.954 / 帧 ⇒ −ln(1 − 0.954) × 24 ≈ 74 /s）。
	Cloth->FieldDrag = 74.0f;
	Cloth->SwirlSpeed = 0.0f;
	Cloth->NearSwirlSpeed = 0.0f;
	// 跑动尾流：身后那道被身体带着往前走的空气（Houdini pyrosolver4 的身体速度源，1023–1028 帧渐出）。
	// 1.1 / 1.0：放开后碎片还跟着身体往前走一阵（batch1 对照：0.8 / 1.5 时一放开就落在原地）。
	Cloth->WakeGain = 1.1f;
	Cloth->WakeRadius = 35.0f;
	Cloth->WakeDecay = 1.0f;
	Cloth->WakeHistory = 1.5f;
	// 烟雾自带的扰动（pyrosolver4：disturbance 2.5、块 0.549 m）：旋度噪声，把碎片扯成丝、卷成涡（2026-11-20 对照：只有尾流时整团跟着走）。
	// 幅度与尺度按录像对照调（2026-11-20 batch1：尺度 55 cm 时碎成小片，90 cm 时拉出参考 1028–1042 帧那种长丝）。
	Cloth->FieldTurbulence = 220.0f;
	Cloth->FieldTurbulenceScale = 90.0f;
	Cloth->FieldTurbulenceSpeed = 0.5f;
	// 收回段的旋涡往上托（CurveVel1 的螺旋线）：停在 1.5 m 那一层的块被托起来，堆成罩子。按录像对照取（2026-11-20 batch3：
	// 80 时碎片云贴着身体高度一条平带，250 时整团托过头顶、拼回时还悬在上面，400 飞出画面）。2026-11-24 收绳加快以后，150 时停层的块
	// 大多被托到锚点正上方（第 195 帧中位高 1 m，一根竖柱），80 时 0.6 m、围在身体四周。旋涡与升力一直开到最后
	// （CSClothCurveSet.cpp 的 RunVortex 键），离锚点最后 40 cm 里渐弱。
	Cloth->ReturnVortexLift = 80.0f;
	// 收回段跟着身体走（PyroVel2 由跑动的靶子驱动）：没有它时 324 cm/s 的跑者把碎片拖在身后约 80 cm，拼不回身上（2026-11-20 look2）。
	Cloth->ReturnCarry = 1.0f;
	// 噪声风：popwind 0.37 m/s、阻力 0.3。
	Cloth->WindTurbulence = 37.0f;
	Cloth->WindTurbulenceScale = 100.0f;
	Cloth->WindNormalDrag = 0.3f;
	Cloth->WindTangentialDrag = 0.3f;
	// 场 = GPU 流体（用户 2026-11-26「先把流体实现了，替换掉当前场」）：照 Houdini 的两次烟雾 —— 第 0 层是跑动的身体搅起的尾流
	// （pyrosolver4，1001 帧起），第 1 层是拉回段绕身体的螺旋烟（pyrosolver5，1035 帧 = 第 85 帧起，起始那帧拿第 0 层当初值，
	// gascurveforce1 沿两条螺旋线绕）。碎片每 substep 往两层的和收 FieldDrag（74 /s ≈ velblend 0.954 / 帧），再被直接推粒子的
	// 螺旋线曲线力（popcurveforce1）推。上面那套程序化的场（WakeGain、FieldTurbulence、收回段的旋涡与升力、ReturnCarry）只在
	// bFluidField 关掉时才起作用（shader 的另一个排列）。Houdini 的单位换成 cm：速度 × 100；扰动、湍流的强度当加速度（m/s² × 100）。
	// 两次烟雾的设置见 Docs/HoudiniRunSplit_Port.md「速度场」；域按这一轮跑过的路设（UpdateFluidDomain）。
	Cloth->bFluidField = true;
	Cloth->FluidVoxelSize = 10.0f;
	Cloth->FluidPressureIterations = 40;
	{
		FCSClothFluidLayer Wake;
		Wake.StartTime = 0.0f;
		// 源的速度缩放 1023 → 1028 帧从 1 降到 0（第 55 → 67.5 帧）。
		CSClothRunSplitActorLocal::SetLinearKeys(Wake.SourceScale, { {0.0f, 1.0f}, {55.0f / 60.0f, 1.0f}, {67.5f / 60.0f, 0.0f} });
		Wake.SourceRate = 24.0f;
		Wake.Disturbance = 250.0f;
		Wake.DisturbanceBlockSize = 54.9f;
		Wake.DisturbancePulse = 0.2f;
		Wake.bDisturbanceUsesDensity = true;
		Wake.Turbulence = 13.5f;
		Wake.TurbulenceSwirlSize = 100.0f;
		Wake.TurbulencePulse = 0.5f;

		FCSClothFluidLayer Swirl;
		Swirl.StartTime = 85.0f / 60.0f;
		Swirl.bInitFromPreviousLayer = true;
		Swirl.SourceRate = 24.0f;
		Swirl.Disturbance = 50.0f;
		Swirl.DisturbanceBlockSize = 20.0f;
		Swirl.DisturbancePulse = 0.2f;
		Swirl.Turbulence = 10.0f;
		Swirl.TurbulenceSwirlSize = 100.0f;
		Swirl.TurbulencePulse = 0.5f;
		Swirl.bTurbulenceUsesDensity = true;
		// gascurveforce1（2026-11-27 读两个资产内部的 VOP 网络与 KALOU_rotationcurves 的参数改正，见 Docs/HoudiniRunSplit_Port.md「碎片球」）：
		// - 跟随沿 −N（N = 曲线点往顶的切向）：顺着螺旋线往下绕，取负；绕转 = cross(N, 指向线)，UE 左手系里同一个叉乘方向相反，取负。
		// - 三个分量都按离线距离 ÷ 影响半径渐变：跟随 0.633 → 1（0.316 处）→ 0，绕转 0 → 1（0.137 处）→ 0，吸入 0 → 1；
		//   影响半径沿线从底端 0 长到顶端 1 m（radiusalonglength 0 → 1）。
		// - 螺旋线半径 = posoffset 渐变 × Fit Range 0.68 × posoffsetscale 0.903 = 61.4 cm，沿线 0.818 以上收回竖轴；Houdini 从上往下看
		//   越往上越逆时针，UE 左手系里转角取负。
		// 原来（11-26）方向反、渐变当成沿线的、半径 90.3 cm、不收口：碎片被吸到螺旋线那一圈上，在身体上方堆成一根柱子。
		FCSClothHelixForce& Curve = Swirl.CurveForce;
		Curve.bEnabled = true;
		Curve.Scale = 1870.0f;
		Curve.Follow = -1.0f;
		Curve.Suction = 1.0f;
		Curve.Orbit = -1.0f;
		Curve.MaxRadius = 100.0f;
		Curve.AirResist = 1.0f;
		Curve.HelixRadius = 61.4f;
		Curve.HelixHeight = 184.0f;
		Curve.HelixTwist = -24.0f;
		Curve.HelixCount = 2;
		Curve.HelixPhaseStep = -182.0f;
		Curve.FollowRampStart = 0.633f;
		Curve.FollowRampEnd = 0.316f;
		Curve.OrbitRampEnd = 0.137f;
		Curve.LengthFadeStart = 0.909f;
		Curve.HelixCloseStart = 0.818f;
		Curve.ReachAtBase = 0.0f;
		Cloth->FluidLayers = { Wake, Swirl };

		// popcurveforce1：同一组螺旋线，跟随 4.2、吸入 3.6、绕转 2.4 m/s，半径 0.811 m，阻力 1.9；跟随、绕转按离线距离 1 → 0，吸入 0 → 1，
		// 影响半径处处一样。方向：跟随同样沿 −N；绕转 = cross(离开曲线的方向, −N)，与 gascurveforce 的相反（UE 里取正）。
		// 只在拉回段推（Houdini 碎开段那个没接到 force_output）：时间由力的曲线资产 ForceCurves 的 ParticleCurveForce 管（第 115 帧起）。
		FCSClothHelixForce& Particle = Cloth->ParticleCurveForce;
		Particle = Curve;
		Particle.Scale = 100.0f;
		Particle.Follow = -4.2f;
		Particle.Suction = 3.6f;
		Particle.Orbit = 2.4f;
		Particle.MaxRadius = 81.1f;
		Particle.AirResist = 1.9f;
		Particle.FollowRampStart = 1.0f;
		Particle.FollowRampEnd = 0.0f;
		Particle.OrbitRampEnd = 0.0f;
		Particle.ReachAtBase = 1.0f;
	}
	// 按时间走的曲线：放开阈值、拉回、停在那一层的距离、旋涡（CSClothCurveSet.cpp 的 RunSplit 键表，横轴换成放开后的秒数）。
	CSClothRunSplitCurves::Apply(*Cloth);

	// 材质：参考视频里 1008 帧前是灰色素模，1012–1015 帧烧成金色（放开在第 35 帧 = 0.58 s），1082–1088 帧拼回时发白，1093 帧
	// 又是灰色素模（录像秒数 = (F − 1001) / 24）。
	// 2026-11-27：参考 1077 帧起碎片已经发白，2.95 → 3.25 s 先提到 4.5。
	CSClothRunSplitActorLocal::SetLinearKeys(GlowRamp, { {0.30f, 0.0f}, {0.55f, 1.6f}, {2.95f, 1.6f}, {3.25f, 4.5f}, {3.55f, 6.0f}, {3.85f, 0.0f} });

	// 起跳（参考 1013 帧蹲下、1016 帧起跳前扑、1019 帧整个人在空中斜成一条线）：放开从头扫到脚的那 1/3 s（第 35–55 帧）里
	// 锚点抬高 40 cm、往前倾 35°，头部先放开的那几块落在前上方。之后停在空中、不往前跑（RunPace），到拉回段（第 115 帧起）
	// 才落地、回正、接着跑：参考的靶子 DynaPosRetime 在 1024–1047 帧停着不动；落地、回正要是放在碎片还在身边的时候，
	// 锚点往下、往后的那股速度会进尾流，把刚放开的碎片往回带（2026-11-20 look1：抬 60 cm、1.5 s 落地时碎片一路飘出画面顶）。
	// 收回段末尾再往前倾 25°（3.1 → 3.6 s），一直保持到重播：参考 1088–1098 帧拼回的身体是上身前倾约 30°、后腿蹬直的冲刺姿势，
	// 这边的跑步动画是直身慢跑（原动画缓存不在）；前倾绕脚底整个人转，35° 以上像往前飞（2026-11-24 录像对照 20 / 25 / 35 / 45°）。
	CSClothRunSplitActorLocal::SetEasedKeys(RunLift, { {0.0f, 0.0f}, {0.55f, 0.0f}, {0.90f, 40.0f}, {1.90f, 40.0f}, {2.40f, 0.0f} });
	CSClothRunSplitActorLocal::SetEasedKeys(RunLean,
		{ {0.0f, 0.0f}, {0.45f, 0.0f}, {0.75f, 35.0f}, {1.90f, 35.0f}, {2.40f, 0.0f}, {3.10f, 0.0f}, {3.60f, 25.0f} });
	CSClothRunSplitActorLocal::SetEasedKeys(RunPace, { {0.0f, 1.0f}, {0.95f, 1.0f}, {1.25f, 0.0f}, {1.90f, 0.0f}, {2.30f, 1.0f} });
	// 地面的暖光（cd）：起跳、碎开时亮（碎片还聚在身上），碎片散开后只剩一点，拼回发白时最亮，换回原身体（3.83 s）前灭。
	CSClothRunSplitActorLocal::SetLinearKeys(GlowLightRamp,
		{ {0.30f, 0.0f}, {0.55f, 6.0f}, {0.95f, 6.0f}, {1.30f, 1.5f}, {3.00f, 1.5f}, {3.50f, 15.0f}, {3.62f, 15.0f}, {3.82f, 0.0f} });
}

void ACSClothRunSplitActor::UpdateFluidDomain()
{
	UCSClothSimComponent* Cloth = ClothComponent;
	if (!Cloth || !Cloth->bFluidField) return;
	const FTransform Actor = GetActorTransform();
	if (Cloth->FluidDomain.IsValid && FluidDomainLoop == LoopPeriod && Actor.Equals(FluidDomainTransform, 0.1)) return;
	const FVector Base = Body ? Body->GetComponentLocation() : GetActorLocation();
	const double End = LoopPeriod > 0.0f ? double(LoopPeriod) : 4.5;
	FBox Path(ForceInit);
	for (double Time = 0.0; Time <= End + 1e-6; Time += 0.05)
	{
		Path += Base + Actor.TransformVectorNoScale(RunVelocity * CSClothRunSplitActorLocal::Integrate(RunPace, Time));
	}
	constexpr double Margin = 250.0;
	constexpr double Height = 450.0;
	Cloth->FluidDomain = FBox(FVector(Path.Min.X - Margin, Path.Min.Y - Margin, Base.Z), FVector(Path.Max.X + Margin, Path.Max.Y + Margin, Base.Z + Height));
	FluidDomainTransform = Actor;
	FluidDomainLoop = LoopPeriod;
}

void ACSClothRunSplitActor::Tick(float DeltaSeconds)
{
	// 流体的域在布料这一帧模拟之前定好（布料组件排在本 actor 之后 tick）；重播时布料按它重建格子。
	UpdateFluidDomain();
	Super::Tick(DeltaSeconds);
	const double Time = GetTimeSinceRestart();
	const FRichCurve* Ramp = GlowRamp.GetRichCurveConst();
	if (Ramp && Ramp->GetNumKeys() > 0 && Material && RenderComponent)
	{
		if (!GlowMaterial || GlowMaterial->Parent != Material)
		{
			GlowMaterial = UMaterialInstanceDynamic::Create(Material, this);
		}
		// 基类重建（Restart）时把渲染组件的材质设回 Material：每帧看一眼，换回实例。
		if (RenderComponent->MeshMaterial != GlowMaterial)
		{
			RenderComponent->MeshMaterial = GlowMaterial;
			RenderComponent->MarkRenderStateDirty();
		}
		GlowMaterial->SetScalarParameterValue(GlowParameter, Ramp->Eval(float(Time)));
	}

	// 拼回后换成原身体。Body 本身不动（烘焙的绑定、锚点都按它的变换算），另一个组件照抄它的姿势、放到跑者此刻的位置。
	const bool bReveal = RevealBody && BodyRevealTime >= 0.0f && Time >= double(BodyRevealTime)
		&& Body && Body->GetSkeletalMeshAsset() && GetClothMesh();
	if (bReveal)
	{
		if (RevealBody->GetSkeletalMeshAsset() != Body->GetSkeletalMeshAsset()) RevealBody->SetSkeletalMeshAsset(Body->GetSkeletalMeshAsset());
		if (RevealBody->LeaderPoseComponent.Get() != Body) RevealBody->SetLeaderPoseComponent(Body);
		UMaterialInterface* Skin = GlowMaterial ? static_cast<UMaterialInterface*>(GlowMaterial) : Material.Get();
		for (int32 Slot = 0; Skin && Slot < RevealBody->GetNumMaterials(); ++Slot)
		{
			if (RevealBody->GetMaterial(Slot) != Skin) RevealBody->SetMaterial(Slot, Skin);
		}
		const FTransform Runner = GetAnchorTransform();
		RevealBody->SetWorldLocationAndRotation(Runner.GetLocation(), Runner.GetRotation());
	}
	if (RevealBody && RevealBody->IsVisible() != bReveal) RevealBody->SetVisibility(bReveal);
	if (RenderComponent && RenderComponent->IsVisible() == bReveal) RenderComponent->SetVisibility(!bReveal);

	// 地面的暖光跟着跑者（起跳时跟着往上走）。
	if (GlowLight)
	{
		const float Intensity = FMath::Max(CSClothRunSplitActorLocal::Eval(GlowLightRamp, Time), 0.0f);
		const bool bLit = Intensity > 0.0f;
		if (bLit)
		{
			GlowLight->SetIntensity(Intensity);
			GlowLight->SetWorldLocation(GetAnchorTransform().GetLocation() + GetActorUpVector() * double(GlowLightHeight));
		}
		if (GlowLight->IsVisible() != bLit) GlowLight->SetVisibility(bLit);
	}
}

FVector ACSClothRunSplitActor::GetRunOffset() const
{
	const double Time = GetTimeSinceRestart();
	// 积分每次从 0 积到此刻（每秒 240 次曲线求值，越到循环后面越贵），GetAnchorTransform 一帧要调好几次（推锚点、换回原身体、
	// 暖光）：同一时刻只积一次，结果与每次现积相同。
	if (Time != CachedRunPaceTime)
	{
		CachedRunPaceIntegral = CSClothRunSplitActorLocal::Integrate(RunPace, Time);
		CachedRunPaceTime = Time;
	}
	const FVector Local = RunVelocity * CachedRunPaceIntegral
		+ FVector(0.0, 0.0, CSClothRunSplitActorLocal::Eval(RunLift, Time));
	return GetActorTransform().TransformVectorNoScale(Local);
}

FTransform ACSClothRunSplitActor::GetAnchorTransform() const
{
	FTransform ToWorld = Super::GetAnchorTransform();
	const float Lean = CSClothRunSplitActorLocal::Eval(RunLean, GetTimeSinceRestart());
	if (Lean != 0.0f)
	{
		// 绕脚底（Body 的原点）转：轴 = 上 × 前（水平的跑动方向），正角度让头往前倒。
		FVector Forward = GetActorTransform().TransformVectorNoScale(RunVelocity * FVector(1.0, 1.0, 0.0)).GetSafeNormal();
		if (Forward.IsNearlyZero()) Forward = GetActorForwardVector();
		const FVector Axis = FVector::CrossProduct(GetActorUpVector(), Forward).GetSafeNormal();
		if (!Axis.IsNearlyZero()) ToWorld.SetRotation(FQuat(Axis, FMath::DegreesToRadians(double(Lean))) * ToWorld.GetRotation());
	}
	ToWorld.AddToTranslation(GetRunOffset());
	return ToWorld;
}
