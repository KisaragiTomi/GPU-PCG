#pragma once

#include "CoreMinimal.h"
#include "CSGpuMeshTypes.h"
#include "CSFleshSim.generated.h"

COMPUTESHADERGENERATOR_API DECLARE_LOG_CATEGORY_EXTERN(LogCSFlesh, Log, All);

// -----------------------------------------------------------------------------
// GPU 肉块：VBD 四面体 + 全局接触域（Docs/GpuFleshSim_Survey.md，P0 + P1 的一部分）。
//
// 本头文件是与 RHI 无关的那一半：编辑面板上的数据类型、setup 的 CPU 半程（程序化四面体网格 → 合并进全局域 →
// 顶点上色、按色重排 → 表面 / 邻接 / 渲染嵌入），以及测试用的 CPU 参考步进与诊断。
// 运行期的 GPU 状态与 pass 在 Private/CSFleshSimRender.h，宿主是 UCSFleshSimComponent。
//
// 单位：cm、kg、s。μ、λ 在 GPU 上是 kg/(cm·s²)（= Pa × 0.01）；接触刚度是 kg/s²，数值上等于 N/m。
// -----------------------------------------------------------------------------

/** 程序化肉块的形状。四面体网格是规则格的 Kuhn 六分（相邻格的剖分天然协调），非盒子形状把表面点投到隐式面上。 */
UENUM(BlueprintType)
enum class ECSFleshShape : uint8
{
	/** Extent = 三个半边长。表面是精确的。 */
	Box,
	/** Extent.X = 半径。 */
	Sphere,
	/** Extent = 三个半轴。 */
	Ellipsoid,
	/** 沿局部 Z 的胶囊：Extent.X = 半径，Extent.Z = 圆柱段的半长。 */
	Capsule,
	/**
	 * 人体一类：从标签体素体生成（LabelVolume，Scripts/bp3d_voxelize_body.py 的输出）。四面体按标签分材料（软组织 / 肌肉 /
	 * 器官），骨头里的顶点是运动学点（跟着身体的动画走，不解）。Extent 不用；同目录有 body_skin.bin 就拿它当渲染皮肤。
	 */
	LabelVolume,
};

/** 一块肉：形状、分辨率、放在哪、材料。 */
USTRUCT(BlueprintType)
struct COMPUTESHADERGENERATOR_API FCSFleshBodySpec
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh")
	ECSFleshShape Shape = ECSFleshShape::Sphere;

	/** 半尺寸（cm），含义见 ECSFleshShape。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh", meta = (Units = "cm"))
	FVector Extent = FVector(12.0, 12.0, 12.0);

	/** 四面体格的边长（cm）。越小越圆、越贵：顶点数大致按 (尺寸 / 格长)³ 涨。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh", meta = (ClampMin = "0.5", UIMax = "10.0", Units = "cm"))
	float CellSize = 2.5f;

	/** 相对宿主 actor 的变换（缩放会烘进 rest 形状）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh")
	FTransform Transform = FTransform::Identity;

	/** 起始速度（世界空间，cm/s）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh", meta = (Units = "CentimetersPerSecond"))
	FVector InitialVelocity = FVector::ZeroVector;

	/** 杨氏模量（kPa）。软组织大致 5–100：肥肉偏低、绷紧的肌肉偏高。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Material", meta = (ClampMin = "0.1", UIMax = "500.0"))
	float YoungsModulusKPa = 30.0f;

	/** 泊松比：越接近 0.5 越不可压缩（肉 ≈ 0.45–0.49），也越难收敛。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Material", meta = (ClampMin = "0.0", ClampMax = "0.495"))
	float PoissonRatio = 0.45f;

	/** 密度（kg/m³），肉 ≈ 1000–1100。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Material", meta = (ClampMin = "10.0", UIMax = "3000.0"))
	float DensityKgPerM3 = 1000.0f;

	/**
	 * 黏性阻尼（秒）：Kelvin–Voigt，黏性应力 = Damping × 弹性模量 × Green 应变的变化率；整体平移、转动不受阻，对任何形状都只耗散。
	 * 0 = 不衰减；单元尺度的高频抖动大致按 Damping × ω 的阻尼比衰减。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Material", meta = (ClampMin = "0.0", UIMax = "0.02", Units = "s"))
	float Damping = 0.002f;

	/** 顶点色（配 M_VertexColor 一类材质时区分各块）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh")
	FLinearColor Color = FLinearColor(0.85f, 0.38f, 0.33f, 1.0f);

	/** LabelVolume：标签体素体文件，相对工程目录或绝对路径。YoungsModulusKPa 是软组织（皮下脂肪）的模量。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Volume")
	FString LabelVolume;

	/** LabelVolume：肌肉（放松状态）的杨氏模量（kPa）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Volume", meta = (ClampMin = "0.1", UIMax = "500.0"))
	float MuscleYoungsModulusKPa = 25.0f;

	/** LabelVolume：器官（内脏）的杨氏模量（kPa）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh|Volume", meta = (ClampMin = "0.1", UIMax = "500.0"))
	float OrganYoungsModulusKPa = 10.0f;
};

/** 局部模拟的一个区域：rest 时落在 Box（宿主局部空间，cm）里的粒子归它，盒外 FCSFleshSetupOptions::RegionBlendWidth 内平滑过渡。 */
USTRUCT(BlueprintType)
struct COMPUTESHADERGENERATOR_API FCSFleshRegion
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh")
	FName Name;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh")
	FBox Box = FBox(FVector(-10.0), FVector(10.0));

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh")
	bool bStartAwake = false;
};

/** 运动学胶囊（抓手的指肚、手掌）：世界空间的两端与半径。每帧由宿主交，substep 之间按上一帧到本帧插值。 */
USTRUCT(BlueprintType)
struct COMPUTESHADERGENERATOR_API FCSFleshCapsule
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh")
	FVector A = FVector::ZeroVector;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh")
	FVector B = FVector(0.0, 0.0, 4.0);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "CS Flesh", meta = (ClampMin = "0.1", Units = "cm"))
	float Radius = 1.0f;
};

/** 一块肉的四面体网格（局部空间，cm）。四面体一律正向：det[x1 − x0, x2 − x0, x3 − x0] > 0。 */
struct COMPUTESHADERGENERATOR_API FCSFleshTetMesh
{
	TArray<FVector3f> Positions;
	TArray<FIntVector4> Tets;
	/** 每四面体的层：0 = 主材料（程序化形状 / 软组织），1 = 肌肉，2 = 器官，3 = 骨。 */
	TArray<uint8> TetLayers;
	/** 每顶点 1 = 运动学点（骨里的顶点：跟着身体的动画走，不解）。 */
	TArray<uint8> Kinematic;
	/** 可选的渲染皮肤（局部空间，cm，右手定则朝外）：有就嵌进四面体渲染，没有就画四面体表面。 */
	TArray<FVector3f> SkinPositions;
	TArray<FIntVector3> SkinTriangles;
};

/** setup 的输入。 */
struct COMPUTESHADERGENERATOR_API FCSFleshSetupOptions
{
	TArray<FCSFleshBodySpec> Bodies;
	/** 肉块的 Transform 相对于它。 */
	FTransform HostTransform = FTransform::Identity;
	/** sim 空间原点（世界坐标）。 */
	FVector SimOrigin = FVector::ZeroVector;
	/** 局部模拟的区域（宿主局部空间）。区域 0 是隐含的「其余部分」，这里的第 k 个是区域 k + 1。 */
	TArray<FCSFleshRegion> Regions;
	/** 区域盒外的过渡带宽（cm）：醒睡权重在这段距离里从盒内的值平滑过渡到「其余部分」的值。 */
	float RegionBlendWidth = 4.0f;
};

/**
 * setup 的 CPU 产物：一个全局域，全部肉块的粒子、四面体、表面拼在一起。粒子按颜色重排（同色连续），
 * 所以同一块肉的粒子在数组里不连续 —— 按块统计请用 ParticleBody / BodyTetRanges。
 */
struct COMPUTESHADERGENERATOR_API FCSFleshSetupData
{
	int32 NumBodies = 0;
	int32 NumParticles = 0;

	/** xyz = rest 位置（sim 空间），w = InvMass。 */
	TArray<FVector4f> RestPositions;
	/** 起始速度（xyz），w = 上一步沿重力的加速度比（起步按自由落体给 1）。 */
	TArray<FVector4f> InitialVelocities;
	TArray<uint32> ParticleBody;
	/** 表面槽号；CS_FLESH_NOT_SURFACE = 内部粒子。 */
	TArray<uint32> ParticleSurfSlot;
	/** 每块肉的粒子表（CSR，粒子号升序）：动量校正按块归约用。 */
	TArray<uint32> BodyParticleOffsets;
	TArray<uint32> BodyParticles;

	TArray<FUintVector4> Tets;
	/** 3 个 float4 / 四面体：Dm⁻¹ 的三行；[0].w = rest 体积，[1].w = 材料号的位（asfloat）。 */
	TArray<FVector4f> TetRest;
	/** 每块肉的四面体在 Tets 里的 [Offset, Count)（四面体不重排，按块连续）。 */
	TArray<FIntPoint> BodyTetRanges;

	TArray<uint32> VertexTetOffsets;
	TArray<uint32> VertexTetEntries;
	/** 每种颜色在粒子数组里的 [Offset, Count)，按求解顺序。 */
	TArray<FIntPoint> ColorRanges;

	/** 表面槽 → (粒子号, 肉体号)。 */
	TArray<FUintVector2> SurfVerts;
	/** (a, b, c, 肉体号)，cross(b − a, c − a) 朝外。 */
	TArray<FUintVector4> SurfTris;
	/** 每块肉的表面三角在 SurfTris 里的 [Offset, Count)。 */
	TArray<FIntPoint> BodySurfTriRanges;
	TArray<uint32> VertexTriOffsets;
	TArray<uint32> VertexTriEntries;

	/**
	 * 渲染顶点 → 4 个粒子号与重心权重，按块连续。有渲染皮肤的块：皮肤顶点嵌在所在（或最近）的四面体里，权重可略出 [0, 1]；
	 * 没有的块画四面体表面：每个表面粒子一个渲染顶点，权重 (1, 0, 0, 0)。
	 */
	TArray<FUintVector4> EmbedIndices;
	TArray<FVector4f> EmbedWeights;
	/** 3 渲染顶点号 / 三角，引擎绕序（cross(C − A, B − A) 朝外）。 */
	TArray<uint32> RenderTriangles;
	int32 NumRenderVertices = 0;
	/** 上传 UCSMesh 用的快照（世界空间、逐顶点属性）。 */
	FCSGpuMeshCPUData RenderSnapshot;

	/** 材料表 (μ, λ, 阻尼, 0)，μ / λ 是 kg/(cm·s²)。每块肉占一段（CSFleshSetup::MaterialRows 的顺序），起点见 BodyMaterialOffsets。 */
	TArray<FVector4f> Materials;
	TArray<int32> BodyMaterialOffsets;
	/** 每块肉的标志位：CS_FLESH_BODY_KINEMATIC = 有运动学点（被骨头钉着，动量校正不管它）。 */
	TArray<uint32> BodyFlags;
	/** 局部模拟：每粒子 主区域 | 次区域 << 8 | 次区域的混合比例（0–255）<< 16；没有区域时全是 0。 */
	TArray<uint32> ParticleRegions;
	/** 区域数（含区域 0「其余部分」）。 */
	int32 NumRegions = 1;
	TArray<double> BodyRestVolumes;
	TArray<double> BodyMasses;
	/** sim 空间里全部 rest 位置的包围盒。 */
	FBox3f RestBounds = FBox3f(ForceInit);
	/** 一个粒子最多挂几个四面体（求解 kernel 的循环长度）。 */
	int32 MaxTetsPerVertex = 0;

	bool IsValid() const { return NumParticles > 0 && Tets.Num() > 0 && RestPositions.Num() == NumParticles; }
	int64 GetGpuBytes() const;
};

/** 一帧的全部参数：游戏线程打包好、按值进渲染命令；CPU 参考步进也吃同一份。 */
struct COMPUTESHADERGENERATOR_API FCSFleshFrameParams
{
	int32 Substeps = 8;
	int32 Iterations = 2;
	float SubstepDt = 1.0f / 480.0f;
	/**
	 * 颜色顺序逐次迭代前后交替（对称 Gauss-Seidel）。固定顺序在持续接触面上留下方向性偏差，摩擦把它变成打滑：
	 * 四块软盒子叠一摞，固定顺序时最上面那块 3 秒滑出 42 cm 掉下去，交替时只挪 4.6 cm（Diagnostics.StackSweep，2026-11-12）。
	 */
	bool bSymmetricSweeps = true;
	/** 每解完一种颜色就把这种颜色的粒子同步进接触快照（异色接触对变成 Gauss-Seidel），每次迭代多 C 个拷贝派发。 */
	bool bSyncSnapshotPerColor = false;
	/**
	 * 动量校正：每个 substep 解完以后，每块肉的线动量与角动量补到「上一步 + h × 允许的冲量」（重力、地面与接触的外力、
	 * 截断约束力，都按求解器最后一次迭代实际用的那份）。逐色 Gauss-Seidel 没收敛时内力不再成对抵消，凭空生出动量与力矩
	 * （失重挤压回弹质心漂几厘米、落地的球自己滚走、一硬一软对撞动量漂 0.7 个球）；收敛时修正量为零。
	 */
	bool bConserveMomentum = true;
	/** 每几个 substep 检测一次碰撞（1 = 每个都检）。 */
	int32 DetectEvery = 1;

	FVector3f Gravity = FVector3f(0.0f, 0.0f, -980.0f);
	float MaxSpeed = 1000.0f;

	/** 解析平面（地面、墙，sim 空间）：(朝里的法线 n, d)，肉块待在 n·x ≥ d 那一侧；最多 CS_FLESH_MAX_PLANES 个。默认是 z = 0 的地面。 */
	TArray<FVector4f> Planes = { FVector4f(0.0f, 0.0f, 1.0f, 0.0f) };
	/** 地面与墙共用的惩罚刚度（N/m）与摩擦系数。 */
	float GroundStiffness = 4000.0f;
	float GroundFriction = 0.5f;

	/** 肉体之间的接触（关掉时也不检测、不截断）。 */
	bool bContacts = true;
	bool bTruncate = true;
	float ContactRadius = 0.5f;
	float ContactStiffness = 2000.0f;
	float Friction = 0.3f;
	/** 静摩擦到动摩擦的速度阈值（cm/s）。 */
	float FrictionVelocity = 1.0f;
	float QueryRadius = 4.0f;
	float BoundScale = 0.4f;
	float MinBound = 1e-3f;
	float MaxPenetration = 1.0f;

	/** 材料表（同 FCSFleshSetupData::Materials 的布局）；长度必须 ≥ setup 时的材料数。 */
	TArray<FVector4f> Materials;

	// --- 局部模拟（单角色）-------------------------------------------------------------
	/**
	 * 每块肉的动画：CS_FLESH_BODY_ANIM_FLOAT4S 个 float4 = 上一帧末与本帧末的 3×4 仿射（sim → sim，作用在 rest 位置上），
	 * substep 之间线性插值。运动学点（骨）与睡着的粒子直接摆到这里，醒着的粒子被拉回弹簧拉向它。空 = 全部恒等。
	 */
	TArray<FVector4f> BodyAnim;
	/**
	 * 每个区域 (帧首, 帧末) 的醒睡权重 [0, 1]：0 = 睡（摆到动画上、不解），1 = 全醒；substep 之间线性插值。
	 * 空 = 全部醒着、没有拉回弹簧；不够 NumRegions 的按全醒补齐。
	 */
	TArray<FVector2f> RegionWeights;
	/**
	 * 拉回弹簧（Hz）：权重 w 处的固有频率在 SleepFrequency 与 AwakeFrequency 之间按对数插值再除以 √w（w → 0 时无穷硬，
	 * 睡下那一刻位置连续），阻尼比从 1 降到 AwakeDampingRatio。
	 */
	float DriveAwakeFrequency = 1.5f;
	float DriveSleepFrequency = 40.0f;
	float DriveAwakeDampingRatio = 0.1f;

	/** 运动学胶囊（抓手）：CS_FLESH_CAPSULE_FLOAT4S 个 float4 / 个，sim 空间，见 CSFleshLayout.ush。 */
	TArray<FVector4f> Capsules;
	float CapsuleStiffness = 6000.0f;
	float CapsuleFriction = 0.8f;

	/** sim 空间原点（世界坐标，float）。写回时加回去。 */
	FVector3f SimOrigin = FVector3f::ZeroVector;

	/** 记录接触的距离：两次检测之间一对图元最多相互接近 2·BoundScale·d，能在这期间进到接触半径里的才记。 */
	float GetRecordRadius() const
	{
		const float Shrink = FMath::Max(1.0f - 2.0f * BoundScale, 0.05f);
		return FMath::Min(QueryRadius, ContactRadius / Shrink);
	}
};

namespace CSFleshSetup
{
	/** 杨氏模量 / 泊松比 → (μ, λ)（kg/(cm·s²)）。 */
	COMPUTESHADERGENERATOR_API void LameParameters(float YoungsModulusKPa, float PoissonRatio, float& OutMu, float& OutLambda);

	/** 一块肉的主材料 (μ, λ, 阻尼, 0)。 */
	COMPUTESHADERGENERATOR_API FVector4f MaterialRow(const FCSFleshBodySpec& Spec);

	/** 一块肉占的全部材料行：程序化形状 1 行；LabelVolume 4 行（软组织、肌肉、器官、骨）。 */
	COMPUTESHADERGENERATOR_API void AppendMaterialRows(const FCSFleshBodySpec& Spec, TArray<FVector4f>& OutRows);

	/** 把 LabelVolume 的相对路径解析成绝对路径（相对工程目录）。 */
	COMPUTESHADERGENERATOR_API FString ResolveVolumePath(const FString& Path);

	/** 宿主空间 → sim 空间的动画仿射行（RestToCurrent：rest 姿态的世界坐标 → 当前姿态的世界坐标）。 */
	COMPUTESHADERGENERATOR_API void AnimRows(const FTransform& RestToCurrent, const FVector& SimOrigin, FVector4f OutRows[3]);

	/** 程序化四面体网格（局部空间，已含 Spec.Transform 的缩放之前的形状）。失败（尺寸非法、格数过多）返回 false。 */
	COMPUTESHADERGENERATOR_API bool BuildBodyTetMesh(const FCSFleshBodySpec& Spec, FCSFleshTetMesh& Out);

	/** LabelVolume 形状的四面体网格：标签体 → Kuhn 格 → 投到体表 → 按标签分层、骨里的顶点设运动学，再读同目录的渲染皮肤。 */
	COMPUTESHADERGENERATOR_API bool BuildVolumeTetMesh(const FCSFleshBodySpec& Spec, FCSFleshTetMesh& Out);

	/** 全部肉块 → 全局域。 */
	COMPUTESHADERGENERATOR_API bool BuildSetupData(const FCSFleshSetupOptions& Options, FCSFleshSetupData& Out);

	/** 闭合表面三角的外表面 (a, b, c)（cross(b − a, c − a) 朝外），从四面体的单侧面里提出来。 */
	COMPUTESHADERGENERATOR_API void ExtractSurface(TConstArrayView<FIntVector4> Tets, TArray<FIntVector3>& OutTriangles);

	/** 一块肉当前的体积（四面体有向体积之和，cm³）。 */
	COMPUTESHADERGENERATOR_API double BodyVolume(const FCSFleshSetupData& Data, int32 Body, TConstArrayView<FVector4f> Positions);

	/** 一块肉的质心（sim 空间）。 */
	COMPUTESHADERGENERATOR_API FVector3d BodyCenterOfMass(const FCSFleshSetupData& Data, int32 Body, TConstArrayView<FVector4f> Positions);

	/** 翻转（有向体积 ≤ 0）的四面体数。 */
	COMPUTESHADERGENERATOR_API int32 CountInvertedTets(const FCSFleshSetupData& Data, TConstArrayView<FVector4f> Positions);

	/** 不同肉块的表面三角两两相交的对数（暴力 + AABB 预筛，测试用）。 */
	COMPUTESHADERGENERATOR_API int32 CountInterBodyIntersections(const FCSFleshSetupData& Data, TConstArrayView<FVector4f> Positions);

	/** 一个粒子作为 Corner 角时、一个四面体的 Neo-Hookean 能量对它的梯度与块 Hessian（与 SolveCS 同一公式，测试用）。 */
	COMPUTESHADERGENERATOR_API double NeoHookeanEnergy(const FVector3d X[4], const FVector3d DmInvRows[3], double Volume, double Mu, double Lambda);
	COMPUTESHADERGENERATOR_API void NeoHookeanVertexDerivatives(const FVector3d X[4], const FVector3d DmInvRows[3], double Volume, double Mu, double Lambda,
		int32 Corner, FVector3d& OutGradient, FMatrix& OutHessian);

	/**
	 * CPU 参考步进：与 GPU 同一个算法、同一个顺序（逐色 Gauss-Seidel），**不含肉体之间的接触**（Params.bContacts 必须为 false）。
	 * Positions / Velocities 是逐粒子 float4（同 GPU 的布局），原地推进一帧（Params.Substeps 个 substep）。
	 */
	COMPUTESHADERGENERATOR_API bool StepReferenceCpu(const FCSFleshSetupData& Data, const FCSFleshFrameParams& Params,
		TArray<FVector4f>& Positions, TArray<FVector4f>& Velocities);
}
