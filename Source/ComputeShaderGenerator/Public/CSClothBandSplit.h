#pragma once

// 与 Houdini 原版的差异与没做的（原 Docs/HoudiniFallSplit_Port.md，2026-11-12 删除）：BackVel 只移植了表面旋流项（要更像可以
// 把速度场烘成 Vector Field）；圆罩是横环、原版是竖弧加几片帆（差别可能来自没移植的流线外延）；网格已均匀 1 cm，16 个
// substep 可能能降到 8；CPU 蒙皮全部 LOD0 顶点（0.36 ms，可挪 GPU 只传骨骼矩阵）；烘焙后重建仍有 31–33 ms 在
// SetupFromMeshSync（约束与上色也能烘进 UCSClothSplitBakeData）；条带只在 StartTime 姿态切一次；无自碰撞；收回段旋涡绕竖轴，
// 头顶几圈卷不动；环开口是全局同一时刻；倒放（拼回人形）由 AnchorReturn 收回段代替，顶点位置插值那段没做。

#include "CoreMinimal.h"
#include "CSClothSim.h"
#include "CSGpuMeshTypes.h"
#include "CSClothBandSplit.generated.h"

// -----------------------------------------------------------------------------
// 带状分块：把一张三角网格沿「到起点的测地距离」切成一圈圈条带，每条带是一块独立的布。
//
// 移植自 Houdini 场景 AnimationFallSplit 的 CharSplit 链（CSClothBandSplit.h 有逐节点的对照）：
//   起点捕获（kalou_attribfromgeometry）→ 测地距离（distancealonggeometry）→
//   split = floor((5·aanoise(P·39) + 222·dist) × 0.1)（attribvop2）→ 面取三角最小值（attribpromote min）→
//   沿 split 变化处切开（splitpoints）→ 切口曲线平滑并带动附近的点（attribblur + attribwrangle18）→
//   连通分量与沿条带的参数（connectivity + kalou_createcurveuv）。
// 产物除了切开的网格，还有喂给 UCSClothSimComponent 的逐顶点绑定：焊接键（条带号，切口不被焊回去）、
// 锚点（原网格上的点，宿主每帧交原网格的动画位置，锚点就跟着动画走）、(High, 随机数, 正负号)、旋流方向。
// -----------------------------------------------------------------------------

USTRUCT(BlueprintType)
struct COMPUTESHADERGENERATOR_API FCSClothBandSplitSettings
{
	GENERATED_BODY()

	/** 网格上离起点 SeedRadius 以内的顶点是测地距离的源（Houdini：手画在身上的一条笔画，捕获半径 1 cm）。
	 *  写在源网格的局部空间里（cm）。为空时取最高的那个顶点（头顶）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Band Split")
	TArray<FVector> SeedPoints;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Band Split", meta = (ClampMin = "0.1", Units = "cm"))
	float SeedRadius = 2.0f;

	/** 条带宽度（沿测地距离）。Houdini：split = floor((5·n + 222·dist_m) × 0.1) ⇒ 10/222 m ≈ 4.5 cm。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Band Split", meta = (ClampMin = "0.5", Units = "cm"))
	float BandWidth = 4.5f;

	/** 条带边界的噪声抖动：测地距离加上 ±它（Houdini：5/222 m × aanoise）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Band Split", meta = (ClampMin = "0.0", Units = "cm"))
	float BoundaryNoise = 2.25f;

	/** 噪声的空间周期（Houdini：频率 39 /m ⇒ 约 2.6 cm）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Band Split", meta = (ClampMin = "0.1", Units = "cm"))
	float BoundaryNoisePeriod = 2.6f;

	/** 切口曲线沿自身做多少次拉普拉斯平滑（Houdini attribblur：9 次、步长 0.643）。0 = 不平滑，切口沿三角边走、呈锯齿。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Band Split", meta = (ClampMin = "0", ClampMax = "64"))
	int32 BoundarySmoothIterations = 9;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Band Split", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float BoundarySmoothStep = 0.643f;

	/** 切口平滑带动附近顶点的范围（线性衰减；Houdini attribwrangle18 的 maxdist 0.044 m）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Band Split", meta = (ClampMin = "0.0", Units = "cm"))
	float SmoothFalloff = 4.4f;

	/** 噪声相位与逐点随机数（锚点绳长）的种子（Houdini attribrandomize 的种子是 8278）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Band Split")
	int32 Seed = 8278;

	/** 追加翻转的背面：条带会翻过来，单面材质从背后看是透明的。背面焊到同一批粒子上，不进约束。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Band Split")
	bool bDoubleSided = true;

	/**
	 * 每段条带再从中点（curvev = 0.5，放开速度正负号的分界）切成两截：两截的顶点各自独立、焊接键不同，切口上的
	 * 顶点对记进绑定的 GluePairs，setup 用胶粘住，放开后到断开时刻（布料组件的 GlueBreakTimeRange）松开。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Band Split")
	bool bSplitHalves = false;

	/**
	 * bSplitHalves 时，绕身体闭合的环上先断的那条切口（GlueEarly）斜着切：从带的一条边界斜到另一条边界，沿环横跨
	 * 这个比例的周长（用户 2026-11-12「每个环形布料切口改斜并且切口横跨三分之一的周长」）。环开口后两端是长长的斜尖。
	 * 0 = 直切（跨过带宽就完）。另一条切口（到 GlueBreakTimeRange 才断的那条）照旧直切。
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Band Split", meta = (ClampMin = "0.0", ClampMax = "0.9"))
	float RingCutSpan = 1.0f / 3.0f;
};

struct COMPUTESHADERGENERATOR_API FCSClothBandSplitResult
{
	/** 切开后的网格（逐顶点布局，与输入同一空间）。 */
	FCSGpuMeshCPUData Mesh;

	/** 每输出顶点的绑定：WeldKeys = 条带号；AnchorSources / AnchorWeights = 输入网格的渲染顶点及权重（宿主每帧按
	 *  输入网格的顶点序交位置）；AnchorParams = (High, RandomU, ReleaseSign, 0)；SwirlDirs = 沿条带的旋流方向；
	 *  StripCoords = 沿条带的坐标 ±(1 + S)（每段从外端 0 到另一端 1，正号 = 外端在旋流上游）；GluePairs = 两截之间的切口顶点对。 */
	FCSClothVertexBinding Binding;

	/** 每输出顶点：测地距离（cm）与所在块号（连通分量）。调试与测试用。 */
	TArray<float> Distance;
	TArray<int32> PieceIds;

	int32 NumBands = 0;
	int32 NumPieces = 0;
	/** bSplitHalves 时先断的切口数（FCSClothVertexBinding::GlueEarly）：每条会让一块绕回自己、闭成圈的切口，开口的条带一条都不算。 */
	int32 NumRingOpenings = 0;
	int32 NumSeedVertices = 0;
	/** 被切口平滑挪动过的顶点数（它们的锚点落在原网格的三角内部）。 */
	int32 NumSmoothedVertices = 0;
};

namespace CSClothBandSplit
{
	/**
	 * Source：逐顶点布局的三角网格；SeedPoints 与它同一空间（覆盖 Settings.SeedPoints，调用方负责变换）。
	 * 失败（网格无效、全退化）返回 false 并写日志。
	 */
	COMPUTESHADERGENERATOR_API bool Split(const FCSGpuMeshCPUData& Source, const FCSClothBandSplitSettings& Settings,
		const TArray<FVector>& SeedPoints, FCSClothBandSplitResult& OutResult);

	/**
	 * Houdini remesh2：把网格重铺成边长约 TargetEdgeLength 的均匀三角。先按位置焊掉 UV 缝，只留几何；
	 * 输出逐顶点布局、单材质槽、UV 全零（UV 与材质槽由 BindToSurface 从原网格插回来）。失败返回 false 并写日志。
	 */
	COMPUTESHADERGENERATOR_API bool Remesh(const FCSGpuMeshCPUData& Source, float TargetEdgeLength, FCSGpuMeshCPUData& OutMesh);

	/**
	 * primuv 绑定：InOutMesh 的每个顶点在 Surface 上找最近的三角，锚点改成那个三角的三个顶点 + 重心坐标
	 * （Houdini：attribwrangle18 的 xyzdist 记下 sourceprim / sourceprimuv，attribinterpolate 按它插回动画角色）。
	 * Surface 是会动的那张网格（骨骼网格 LOD 0 的快照），两者同一空间。UV 与顶点色按同一组重心坐标从 Surface 插值，
	 * 每个三角取它第一个角所在 Surface 三角的材质槽。
	 */
	COMPUTESHADERGENERATOR_API bool BindToSurface(const FCSGpuMeshCPUData& Surface, FCSGpuMeshCPUData& InOutMesh,
		FCSClothVertexBinding& InOutBinding);
}
