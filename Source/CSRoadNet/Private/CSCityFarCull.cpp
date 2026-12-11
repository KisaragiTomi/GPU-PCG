#include "CSCityFarCull.h"

#if WITH_EDITOR
#include "CSGpuInstancedMeshComponent.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "PipelineStateCache.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

#include <atomic>

class FCSCityFarCullRasterCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFarCullRasterCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFarCullRasterCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, FarCull_Positions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FarCull_Indices)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FarCull_Transforms)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FarCull_Views)
		SHADER_PARAMETER(uint32, FarCull_FirstRow)
		SHADER_PARAMETER(uint32, FarCull_NumRows)
		SHADER_PARAMETER(uint32, FarCull_FirstIndex)
		SHADER_PARAMETER(uint32, FarCull_NumTriangles)
		SHADER_PARAMETER(uint32, FarCull_KeepBase)
		SHADER_PARAMETER(uint32, FarCull_View)
		SHADER_PARAMETER(uint32, FarCull_Resolution)
		SHADER_PARAMETER(uint32, FarCull_Mode)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, FarCull_Depth)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, FarCull_Keep)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFarCullRasterCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFarCull.usf", "FarCullRasterCS", SF_Compute);

namespace CSCity
{
namespace
{
constexpr int32 FarCullRowFloat4s = CS_GPU_INSTANCED_ROW_FLOAT4S;
constexpr int32 FarCullGroupSize = 64;
// A step's passes at most (a family's a view in a mode each), whatever its budget: a page of small families would else set up hundreds of
// passes in one graph (some 5 us each on the render thread).
constexpr int32 FarCullMaxPassesPerStep = 64;

// Render thread: true once Shader's pipeline is compiled. The first call has the engine's PSO precache compile it on a worker (forced: the
// editor runs without precaching; on NVIDIA it is kept in memory, so the passes' own finds it compiled). Made by the first pass instead,
// its compile held the RHI thread, and so the frame, 1.3 s (Palmsland, 2026-12-10, Wave12 N7: the far view's first page, on a driver that
// had not seen the shader); no other pipeline of that run took 50 ms.
bool FarCull_PipelineReady(FRHIComputeShader* Shader)
{
	static FRHIComputeShader* Asked = nullptr;
	// Never destroyed: an event let go after the task system has shut down would crash the exit.
	static FGraphEventRef& Compiling = *new FGraphEventRef();
	if (Shader != Asked)
	{
		Asked = Shader;
		Compiling = PipelineStateCache::PrecacheComputePipelineState(Shader, TEXT("CSCity.FarCull"), true).AsyncCompileEvent;
	}
	if (Compiling.IsValid() && Compiling->IsComplete()) Compiling.SafeRelease();
	return !Compiling.IsValid();
}

// A row's module space to its family's component's, as DescribeFarBake reads it (row vectors: P' = P.x * R0 + P.y * R1 + P.z * R2 + origin).
FMatrix44f FarCull_RowMatrix(const FVector4f* R)
{
	return FMatrix44f(FPlane4f(R[0].X, R[0].Y, R[0].Z, 0.0f), FPlane4f(R[1].X, R[1].Y, R[1].Z, 0.0f), FPlane4f(R[2].X, R[2].Y, R[2].Z, 0.0f),
		FPlane4f(R[3].X, R[3].Y, R[3].Z, 1.0f));
}

// Orthographic views of a sphere of Radius about the page's middle, from Directions spread by area over the band of elevations (a
// Fibonacci sphere's, as the HLOD cull's): x and y in [-1, 1] across the sphere, the depth 0 at its near side, 1 at its far.
void FarCull_MakeViews(const FFarCullSettings& Settings, float Radius, TArray<FVector4f>& Out)
{
	const int32 Directions = FMath::Clamp(Settings.Directions, 1, 4096);
	double ZMin = FMath::Sin(FMath::DegreesToRadians(FMath::Clamp<double>(Settings.MinElevation, -90.0, 90.0)));
	double ZMax = FMath::Sin(FMath::DegreesToRadians(FMath::Clamp<double>(Settings.MaxElevation, -90.0, 90.0)));
	if (ZMax < ZMin) Swap(ZMin, ZMax);
	const double GoldenAngle = UE_DOUBLE_PI * (3.0 - FMath::Sqrt(5.0));
	const double InvRadius = 1.0 / FMath::Max(double(Radius), 1.0);
	Out.Reset(Directions * 3);
	for (int32 Index = 0; Index < Directions; Index++)
	{
		const double Z = ZMin + (ZMax - ZMin) * (double(Index) + 0.5) / double(Directions);
		const double Ring = FMath::Sqrt(FMath::Max(1.0 - Z * Z, 0.0));
		const double Phi = GoldenAngle * double(Index);
		// From the page towards the eye.
		const FVector Dir(Ring * FMath::Cos(Phi), Ring * FMath::Sin(Phi), Z);
		const FVector Forward = -Dir;
		const FVector UpHint = FMath::Abs(Forward.Z) > 0.99 ? FVector::XAxisVector : FVector::ZAxisVector;
		const FVector Right = FVector::CrossProduct(UpHint, Forward).GetSafeNormal();
		const FVector Up = FVector::CrossProduct(Forward, Right);
		Out.Add(FVector4f(FVector3f(Right * InvRadius), 0.0f));
		Out.Add(FVector4f(FVector3f(Up * InvRadius), 0.0f));
		// 0.5 - Dir.P / 2R: 0 where the sphere is nearest the eye.
		Out.Add(FVector4f(FVector3f(-Dir * (0.5 * InvRadius)), 0.5f));
	}
}
}

bool FarCullLayout(const TArray<FFarBakeFamily>& Families, const FFarCullSettings& Settings, FFarCullInput& Out, FString& OutWhy)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarCull_Layout);
	Out = FFarCullInput();
	// Every live row's module box in the page's space, and the bits: a (row, triangle) each, hidden rows too (they keep their place).
	FBox3f Bounds(ForceInit);
	int64 NumBits = 0;
	int64 NumRows = 0;
	int64 NumVerts = 0;
	int64 NumIndices = 0;
	for (const FFarBakeFamily& Family : Families)
	{
		const int32 Rows = Family.Rows.Num() / FarCullRowFloat4s;
		const int32 Triangles = Family.Indices.Num() / 3;
		NumBits += int64(Rows) * Triangles;
		NumRows += Rows;
		NumVerts += Family.Positions.Num();
		NumIndices += int64(Triangles) * 3;
		if (Family.Positions.Num() == 0 || Triangles == 0) continue;
		const FBox3f Local(Family.Positions.GetData(), Family.Positions.Num());
		for (int32 Row = 0; Row < Rows; Row++)
		{
			const FVector4f* R = Family.Rows.GetData() + Row * FarCullRowFloat4s;
			if (R[3].W < 0.0f) continue;
			const FMatrix44f ToPage = FarCull_RowMatrix(R) * Family.ToPage;
			for (int32 Corner = 0; Corner < 8; Corner++)
			{
				const FVector3f At((Corner & 1) ? Local.Max.X : Local.Min.X, (Corner & 2) ? Local.Max.Y : Local.Min.Y, (Corner & 4) ? Local.Max.Z : Local.Min.Z);
				Bounds += FVector3f(ToPage.TransformPosition(At));
			}
		}
	}
	if (!Bounds.IsValid || NumBits == 0)
	{
		OutWhy = TEXT("no live row");
		return false;
	}
	// The bits are counted in uint32 on the GPU (a thread's bit: its family's base plus its index).
	if (NumBits > int64(MAX_int32) || NumRows * 3 > int64(MAX_int32) || NumVerts * 3 > int64(MAX_int32) || NumIndices > int64(MAX_int32))
	{
		OutWhy = FString::Printf(TEXT("%lld triangles, too many to cull"), NumBits);
		return false;
	}
	Out.Center = Bounds.GetCenter();
	Out.Radius = FMath::Max(Bounds.GetExtent().Size(), 1.0f);
	Out.Resolution = FMath::Clamp(Settings.Resolution, 64, 8192);
	Out.NumBits = uint32(NumBits);
	Out.Positions.Reserve(int32(NumVerts * 3));
	Out.Indices.Reserve(int32(NumIndices));
	Out.Transforms.Reserve(int32(NumRows * 3));
	int64 KeepBase = 0;
	for (const FFarBakeFamily& Family : Families)
	{
		const int32 Rows = Family.Rows.Num() / FarCullRowFloat4s;
		const int32 Triangles = Family.Indices.Num() / 3;
		const uint32 FirstVertex = uint32(Out.Positions.Num() / 3);
		FFarCullInput::FFamily& Into = Out.Families.AddDefaulted_GetRef();
		Into.FirstRow = uint32(Out.Transforms.Num() / 3);
		Into.NumRows = uint32(Rows);
		Into.FirstIndex = uint32(Out.Indices.Num());
		Into.NumTriangles = uint32(Triangles);
		Into.KeepBase = uint32(KeepBase);
		Out.KeepBase.Add(KeepBase);
		KeepBase += int64(Rows) * Triangles;
		for (const FVector3f& Position : Family.Positions)
		{
			Out.Positions.Add(Position.X);
			Out.Positions.Add(Position.Y);
			Out.Positions.Add(Position.Z);
		}
		const uint32 Verts = uint32(Family.Positions.Num());
		for (int32 Triangle = 0; Triangle < Triangles; Triangle++)
		{
			const uint32* Corner = Family.Indices.GetData() + Triangle * 3;
			// A triangle off its module's vertices drawn as none (all on its first vertex: no area).
			const bool bValid = Corner[0] < Verts && Corner[1] < Verts && Corner[2] < Verts;
			for (int32 Index = 0; Index < 3; Index++) Out.Indices.Add(FirstVertex + (bValid ? Corner[Index] : 0u));
		}
		for (int32 Row = 0; Row < Rows; Row++)
		{
			const FVector4f* R = Family.Rows.GetData() + Row * FarCullRowFloat4s;
			if (R[3].W < 0.0f || Verts == 0)
			{
				// Hidden: drawn nowhere, its bits never set.
				Out.Transforms.AddZeroed(3);
				continue;
			}
			const FMatrix44f ToPage = FarCull_RowMatrix(R) * Family.ToPage;
			for (int32 Axis = 0; Axis < 3; Axis++) Out.Transforms.Add(FVector4f(ToPage.M[0][Axis], ToPage.M[1][Axis], ToPage.M[2][Axis], ToPage.M[3][Axis] - Out.Center[Axis]));
		}
	}
	FarCull_MakeViews(Settings, Out.Radius, Out.Views);
	Out.NumViews = Out.Views.Num() / 3;
	return Out.NumViews > 0;
}

FFarCullGpu::~FFarCullGpu()
{
	delete Readback;
}

void FFarCullGpu::Step(FRHICommandListImmediate& RHICmdList, const FFarCullInput& Input, int64 Budget)
{
	if (Readback || Input.NumViews == 0 || Input.Families.Num() == 0) return;
	TShaderMapRef<FCSCityFarCullRasterCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	if (!bBegun && !FarCull_PipelineReady(Shader.GetComputeShader())) return;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarCull_Step);
	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCity.FarCull"));
	const uint32 Words = FMath::DivideAndRoundUp(Input.NumBits, 32u);
	const uint32 Pixels = uint32(Input.Resolution) * uint32(Input.Resolution);
	FRDGBufferRef PositionsBuffer;
	FRDGBufferRef IndicesBuffer;
	FRDGBufferRef TransformsBuffer;
	FRDGBufferRef ViewsBuffer;
	FRDGBufferRef DepthBuffer;
	FRDGBufferRef KeepBuffer;
	if (!bBegun)
	{
		bBegun = true;
		// Copied as the graph is set up (Input goes on living, but a step's graph is done with it before the next).
		PositionsBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("CSCity.FarCull.Positions"), sizeof(float), FMath::Max(Input.Positions.Num(), 1), Input.Positions.GetData(), Input.Positions.Num() * sizeof(float));
		IndicesBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("CSCity.FarCull.Indices"), sizeof(uint32), FMath::Max(Input.Indices.Num(), 1), Input.Indices.GetData(), Input.Indices.Num() * sizeof(uint32));
		TransformsBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("CSCity.FarCull.Transforms"), sizeof(FVector4f), FMath::Max(Input.Transforms.Num(), 1), Input.Transforms.GetData(), Input.Transforms.Num() * sizeof(FVector4f));
		ViewsBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("CSCity.FarCull.Views"), sizeof(FVector4f), Input.Views.Num(), Input.Views.GetData(), Input.Views.Num() * sizeof(FVector4f));
		DepthBuffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), Pixels), TEXT("CSCity.FarCull.Depth"));
		KeepBuffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), Words), TEXT("CSCity.FarCull.Keep"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(KeepBuffer, PF_R32_UINT)), 0u);
		Positions = GraphBuilder.ConvertToExternalBuffer(PositionsBuffer);
		Indices = GraphBuilder.ConvertToExternalBuffer(IndicesBuffer);
		Transforms = GraphBuilder.ConvertToExternalBuffer(TransformsBuffer);
		Views = GraphBuilder.ConvertToExternalBuffer(ViewsBuffer);
		Depth = GraphBuilder.ConvertToExternalBuffer(DepthBuffer);
		Keep = GraphBuilder.ConvertToExternalBuffer(KeepBuffer);
	}
	else
	{
		PositionsBuffer = GraphBuilder.RegisterExternalBuffer(Positions);
		IndicesBuffer = GraphBuilder.RegisterExternalBuffer(Indices);
		TransformsBuffer = GraphBuilder.RegisterExternalBuffer(Transforms);
		ViewsBuffer = GraphBuilder.RegisterExternalBuffer(Views);
		DepthBuffer = GraphBuilder.RegisterExternalBuffer(Depth);
		KeepBuffer = GraphBuilder.RegisterExternalBuffer(Keep);
	}
	FRDGBufferSRVRef PositionsSRV = GraphBuilder.CreateSRV(PositionsBuffer);
	FRDGBufferSRVRef IndicesSRV = GraphBuilder.CreateSRV(IndicesBuffer);
	FRDGBufferSRVRef TransformsSRV = GraphBuilder.CreateSRV(TransformsBuffer);
	FRDGBufferSRVRef ViewsSRV = GraphBuilder.CreateSRV(ViewsBuffer);
	FRDGBufferUAVRef DepthUAV = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(DepthBuffer, PF_R32_UINT));
	FRDGBufferUAVRef KeepUAV = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(KeepBuffer, PF_R32_UINT));

	int64 Spent = 0;
	int32 Passes = 0;
	while (View < Input.NumViews && Spent < FMath::Max<int64>(Budget, 1) && Passes < FarCullMaxPassesPerStep)
	{
		if (Mode == 0 && Family == 0) AddClearUAVPass(GraphBuilder, DepthUAV, 0xFFFFFFFFu);
		const FFarCullInput::FFamily& One = Input.Families[Family];
		const uint64 Threads = uint64(One.NumRows) * One.NumTriangles;
		if (Threads > 0)
		{
			// Each pass its own parameters (RDG clears what a later pass does not set of a shared one).
			FCSCityFarCullRasterCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityFarCullRasterCS::FParameters>();
			Params->FarCull_Positions = PositionsSRV;
			Params->FarCull_Indices = IndicesSRV;
			Params->FarCull_Transforms = TransformsSRV;
			Params->FarCull_Views = ViewsSRV;
			Params->FarCull_FirstRow = One.FirstRow;
			Params->FarCull_NumRows = One.NumRows;
			Params->FarCull_FirstIndex = One.FirstIndex;
			Params->FarCull_NumTriangles = One.NumTriangles;
			Params->FarCull_KeepBase = One.KeepBase;
			Params->FarCull_View = uint32(View);
			Params->FarCull_Resolution = uint32(Input.Resolution);
			Params->FarCull_Mode = uint32(Mode);
			Params->FarCull_Depth = DepthUAV;
			Params->FarCull_Keep = KeepUAV;
			FComputeShaderUtils::AddPass(GraphBuilder, Mode == 0 ? RDG_EVENT_NAME("CSCity.FarCull.Depth") : RDG_EVENT_NAME("CSCity.FarCull.Mark"), Shader, Params,
				FComputeShaderUtils::GetGroupCountWrapped(int32(Threads), FarCullGroupSize));
			Spent += int64(Threads);
			Passes++;
		}
		if (++Family < Input.Families.Num()) continue;
		Family = 0;
		if (++Mode < 2) continue;
		Mode = 0;
		View++;
	}
	if (View >= Input.NumViews)
	{
		Readback = new FRHIGPUBufferReadback(TEXT("CSCity.FarCull.Keep"));
		AddEnqueueCopyPass(GraphBuilder, Readback, KeepBuffer, Words * sizeof(uint32));
	}
	GraphBuilder.Execute();
}

bool FFarCullGpu::Poll(const FFarCullInput& Input, TArray<uint32>& OutBits, bool& bOutOk)
{
	bOutOk = false;
	if (!Readback || !Readback->IsReady()) return false;
	const uint32 Words = FMath::DivideAndRoundUp(Input.NumBits, 32u);
	if (const uint32* Data = static_cast<const uint32*>(Readback->Lock(Words * sizeof(uint32))))
	{
		OutBits.SetNumUninitialized(int32(Words));
		FMemory::Memcpy(OutBits.GetData(), Data, Words * sizeof(uint32));
		Readback->Unlock();
		bOutOk = true;
	}
	delete Readback;
	Readback = nullptr;
	// Its buffers back to the pool (the next page's depth of the same size takes this one's).
	Positions.SafeRelease();
	Indices.SafeRelease();
	Transforms.SafeRelease();
	Views.SafeRelease();
	Depth.SafeRelease();
	Keep.SafeRelease();
	return true;
}

bool FarCullForTest(const TArray<FFarBakeFamily>& Families, const FFarCullSettings& Settings, FFarBakeKeep& OutKeep, FString& OutWhy)
{
	check(IsInGameThread());
	OutKeep = FFarBakeKeep();
	TSharedRef<FFarCullInput, ESPMode::ThreadSafe> Input = MakeShared<FFarCullInput, ESPMode::ThreadSafe>();
	if (!FarCullLayout(Families, Settings, *Input, OutWhy)) return false;
	// Deleted on the render thread, as FFarBake's.
	FFarCullGpu* Gpu = new FFarCullGpu();
	TSharedRef<TArray<uint32>, ESPMode::ThreadSafe> Bits = MakeShared<TArray<uint32>, ESPMode::ThreadSafe>();
	TSharedRef<std::atomic<int32>, ESPMode::ThreadSafe> Done = MakeShared<std::atomic<int32>, ESPMode::ThreadSafe>(0);
	// As FFarBake steps it: a step a tick, here back to back, each waited for (the copy lands a frame or two after the last view).
	for (int32 Step = 0; Step < 100000 && Done->load() == 0; Step++)
	{
		ENQUEUE_RENDER_COMMAND(CSCityFarCullTest)([Input, Gpu, Bits, Done, Budget = Settings.TrianglesPerTick](FRHICommandListImmediate& RHICmdList)
		{
			bool bOk = false;
			if (Gpu->Poll(*Input, *Bits, bOk)) Done->store(bOk ? 1 : 2);
			else Gpu->Step(RHICmdList, *Input, Budget);
		});
		FlushRenderingCommands();
		if (!Gpu->HasBegun() || Gpu->ViewsDrawn() >= Input->NumViews) FPlatformProcess::Sleep(0.001f);
	}
	ENQUEUE_RENDER_COMMAND(CSCityFarCullTestRelease)([Gpu](FRHICommandListImmediate&) { delete Gpu; });
	FlushRenderingCommands();
	if (Done->load() != 1)
	{
		OutWhy = TEXT("the bits could not be read back");
		return false;
	}
	OutKeep.Bits = MoveTemp(*Bits);
	OutKeep.Base = Input->KeepBase;
	return true;
}
}
#endif
