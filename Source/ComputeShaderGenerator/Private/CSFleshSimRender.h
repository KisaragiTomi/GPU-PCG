#pragma once

#include "CoreMinimal.h"
#include "CSFleshSim.h"
#include "RenderGraphResources.h"

#include <atomic>

class FRHIGPUBufferReadback;
struct FCSMeshResident;

/**
 * 肉块的 GPU 状态：一个全局域（全部肉块）的 pooled buffer，组件自持，不进 UCSMesh 的流集合（理由同布料 D1：
 * 粒子数 ≠ 渲染顶点数）。线程规矩同 FCSClothGpuState：buffer 引用在 setup 的渲染命令里写、之后只在渲染线程读；
 * 回读对象只在渲染线程碰，最后一份引用由组件交给一条渲染命令放掉。
 */
struct FCSFleshGpuState
{
	uint32 NumParticles = 0;
	uint32 NumTets = 0;
	uint32 NumSurfVerts = 0;
	uint32 NumSurfTris = 0;
	uint32 NumRenderVertices = 0;
	uint32 NumRenderTriangles = 0;
	uint32 NumBuckets = 0;
	uint32 NumBodies = 0;
	uint32 NumRegions = 1;
	/** rest 时最长的表面边（cm）：抓手胶囊的包围盒按它的两倍外扩，盒外的粒子连相邻三角都够不着胶囊，整段胶囊接触跳过。 */
	float MaxSurfaceEdge = 0.0f;

	// 粒子域
	TRefCountPtr<FRDGPooledBuffer> RestPositions;     // 动画目标 = BodyAnim · rest
	TRefCountPtr<FRDGPooledBuffer> ParticleRegions;   // 局部模拟：主区域 | 次区域 << 8 | 混合比例 << 16
	TRefCountPtr<FRDGPooledBuffer> BodyFlags;
	TRefCountPtr<FRDGPooledBuffer> Positions;
	TRefCountPtr<FRDGPooledBuffer> PrevPositions;
	TRefCountPtr<FRDGPooledBuffer> InertiaTargets;
	TRefCountPtr<FRDGPooledBuffer> Velocities;
	TRefCountPtr<FRDGPooledBuffer> DetectPositions;
	TRefCountPtr<FRDGPooledBuffer> ContactSnapshot;
	TRefCountPtr<FRDGPooledBuffer> MinDistBits;
	TRefCountPtr<FRDGPooledBuffer> ParticleSurfSlot;
	TRefCountPtr<FRDGPooledBuffer> ParticleBody;

	// 动量校正：每块肉的粒子表（CSR）、最后一次迭代每个顶点允许的力（重力 + 外力 + 截断约束力）、每块肉的 (ΔV, Δω, 质心)
	TRefCountPtr<FRDGPooledBuffer> BodyParticleOffsets;
	TRefCountPtr<FRDGPooledBuffer> BodyParticles;
	TRefCountPtr<FRDGPooledBuffer> AllowedForces;
	TRefCountPtr<FRDGPooledBuffer> BodyCorrections;

	// 拓扑域
	TRefCountPtr<FRDGPooledBuffer> Tets;
	TRefCountPtr<FRDGPooledBuffer> TetRest;
	TRefCountPtr<FRDGPooledBuffer> VertexTetOffsets;
	TRefCountPtr<FRDGPooledBuffer> VertexTetEntries;

	// 表面与接触域
	TRefCountPtr<FRDGPooledBuffer> SurfVerts;
	TRefCountPtr<FRDGPooledBuffer> SurfTris;
	TRefCountPtr<FRDGPooledBuffer> VertexTriOffsets;
	TRefCountPtr<FRDGPooledBuffer> VertexTriEntries;
	TRefCountPtr<FRDGPooledBuffer> GridCounts;
	TRefCountPtr<FRDGPooledBuffer> GridEntries;
	TRefCountPtr<FRDGPooledBuffer> VTCounts;
	TRefCountPtr<FRDGPooledBuffer> VTList;
	TRefCountPtr<FRDGPooledBuffer> TVCounts;
	TRefCountPtr<FRDGPooledBuffer> TVList;
	TRefCountPtr<FRDGPooledBuffer> Status;

	// 渲染映射
	TRefCountPtr<FRDGPooledBuffer> EmbedIndices;
	TRefCountPtr<FRDGPooledBuffer> EmbedWeights;
	TRefCountPtr<FRDGPooledBuffer> RenderTriangles;
	TRefCountPtr<FRDGPooledBuffer> NormalAccum;
	TRefCountPtr<FRDGPooledBuffer> RenderNormals;
	TRefCountPtr<FRDGPooledBuffer> RestNormals;
	TRefCountPtr<FRDGPooledBuffer> RestTangents;

	bool IsInitialized() const { return Positions.IsValid() && Status.IsValid(); }

	// --- 渲染线程独占 ---------------------------------------------------------------
	TArray<FIntPoint> ColorRanges;
	FRHIGPUBufferReadback* StatusReadback = nullptr;

	// --- 跨线程读数（渲染线程写、游戏线程读）------------------------------------------
	/** 最近一次落地的状态回读：写回时的非有限顶点数、VT / 桶 / TV 溢出数（CS_FLESH_STATUS_*）。 */
	std::atomic<uint32> StatusCounts[4] = { 0, 0, 0, 0 };
	std::atomic<uint32> FramesSimulated{ 0 };
	/** 上一帧录进图的 compute / copy pass 数（不含清零与回读）。 */
	std::atomic<uint32> LastFramePasses{ 0 };
	/** 上一帧在渲染线程上录图 + 执行（RDG 编译、录命令，不等 GPU）的耗时（微秒）。 */
	std::atomic<uint32> LastFrameRenderThreadMicroseconds{ 0 };

	~FCSFleshGpuState();
};

using FCSFleshGpuStateRef = TSharedPtr<FCSFleshGpuState, ESPMode::ThreadSafe>;

namespace CSFleshRender
{
	/** setup 的 GPU 半程：建 buffer、上传，从网格切线流拷 rest 切线基，用运行期同一套法线 pass 算 rest 法线。渲染线程。 */
	void InitState_RenderThread(FRHICommandListImmediate& RHICmdList, FCSFleshGpuState& State,
		const FCSFleshSetupData& Data, FCSMeshResident& Resident);

	/** 一帧：自建一张图跑完全部 substep，图尾写回网格流，执行。渲染线程。 */
	void SimulateFrame_RenderThread(FRHICommandListImmediate& RHICmdList, FCSFleshGpuState& State,
		const FCSFleshFrameParams& Params, FCSMeshResident& Resident);

	/** 把粒子摆到给定位置与速度（sim 空间，逐粒子 float4），并当场写回网格流。渲染线程。 */
	void ResetState_RenderThread(FRHICommandListImmediate& RHICmdList, FCSFleshGpuState& State,
		const TArray<FVector4f>& Positions, const TArray<FVector4f>& Velocities, FCSMeshResident& Resident, const FVector3f& SimOrigin);

	/**
	 * 读回一个逐粒子 float4 的常驻 buffer（Positions / Velocities …）。**测试 / 诊断专用**：游戏线程、阻塞，
	 * 计入 UCSMesh::GetBlockingFlushCount。
	 */
	bool ReadbackParticleBufferSync(const FCSFleshGpuStateRef& State, TRefCountPtr<FRDGPooledBuffer> FCSFleshGpuState::* Buffer,
		TArray<FVector4f>& OutValues);
}
