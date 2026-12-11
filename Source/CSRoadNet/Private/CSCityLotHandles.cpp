#include "CSCityLotHandles.h"

#include "ComputeShaderGenerateHelper.h"
#include "Containers/BitArray.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "HAL/IConsoleManager.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

class FCSCityHandleIndexPiecesCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityHandleIndexPiecesCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityHandleIndexPiecesCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, HandlePieces)
		SHADER_PARAMETER(uint32, HandleNumItems)
		SHADER_PARAMETER(uint32, HandleSource)
		SHADER_PARAMETER(uint32, HandleGroupsX)
		SHADER_PARAMETER(uint32, HandleCapacity)
		SHADER_PARAMETER(FVector2f, HandleOrigin)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, HandleIndexRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, HandleCountRW)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("HANDLES_PASS"), 0);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityHandleIndexPiecesCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotHandles.usf", "HandleIndexPiecesCS", SF_Compute);

class FCSCityHandleIndexManualCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityHandleIndexManualCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityHandleIndexManualCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, HandleManual)
		SHADER_PARAMETER(uint32, HandleNumItems)
		SHADER_PARAMETER(uint32, HandleSource)
		SHADER_PARAMETER(uint32, HandleGroupsX)
		SHADER_PARAMETER(uint32, HandleCapacity)
		SHADER_PARAMETER(FVector2f, HandleOrigin)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, HandleIndexRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, HandleCountRW)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("HANDLES_PASS"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityHandleIndexManualCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotHandles.usf", "HandleIndexManualCS", SF_Compute);

class FCSCityHandleSelectCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityHandleSelectCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityHandleSelectCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, HandleIndex)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, HandleCount)
		SHADER_PARAMETER(uint32, HandleCapacity)
		SHADER_PARAMETER(uint32, HandleGroupsX)
		SHADER_PARAMETER(FVector3f, HandleCamera)
		SHADER_PARAMETER(FVector2f, HandleFocus)
		SHADER_PARAMETER(float, HandleCameraReach)
		SHADER_PARAMETER(float, HandleFocusReach)
		SHADER_PARAMETER(uint32, HandleMostOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, HandleOutRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, HandleOutCountRW)
		// The grid (CSCityLotHandles.h): 1 reads the listed buckets' records (dispatched from HandleSelectArgs), 0 every record (the grid's
		// buffers bound, never read).
		SHADER_PARAMETER(uint32, HandleGridMode)
		SHADER_PARAMETER(uint32, HandleNumVisit)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, HandleGridStart)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, HandleVisit)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, HandleVisitPrefix)
		RDG_BUFFER_ACCESS(HandleSelectArgs, ERHIAccess::IndirectArgs)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("HANDLES_PASS"), 2);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityHandleSelectCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotHandles.usf", "HandleSelectCS", SF_Compute);

// The grid's passes (CSCityLotHandles.h: the grid), each its own parameters: a bucket's records counted, where each bucket's run starts, the
// records copied into their runs (when the index is made); the listed buckets' runs summed and the select's dispatch (each scan that lists them).
class FCSCityHandleGridCountCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityHandleGridCountCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityHandleGridCountCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, HandleIndex)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, HandleCount)
		SHADER_PARAMETER(uint32, HandleCapacity)
		SHADER_PARAMETER(uint32, HandleGroupsX)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, HandleGridCountRW)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("HANDLES_PASS"), 3);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityHandleGridCountCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotHandles.usf", "HandleGridCountCS", SF_Compute);

class FCSCityHandleGridStartCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityHandleGridStartCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityHandleGridStartCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, HandleGridCount)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, HandleGridStartRW)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("HANDLES_PASS"), 4);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityHandleGridStartCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotHandles.usf", "HandleGridStartCS", SF_Compute);

class FCSCityHandleGridFillCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityHandleGridFillCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityHandleGridFillCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, HandleIndex)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, HandleCount)
		SHADER_PARAMETER(uint32, HandleCapacity)
		SHADER_PARAMETER(uint32, HandleGroupsX)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, HandleGridStart)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, HandleGridFillRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, HandleSortedRW)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("HANDLES_PASS"), 5);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityHandleGridFillCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotHandles.usf", "HandleGridFillCS", SF_Compute);

class FCSCityHandleGridVisitCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityHandleGridVisitCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityHandleGridVisitCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, HandleGridStart)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, HandleVisit)
		SHADER_PARAMETER(uint32, HandleNumVisit)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, HandleVisitPrefixRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, HandleSelectArgsRW)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("HANDLES_PASS"), 6);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityHandleGridVisitCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotHandles.usf", "HandleGridVisitCS", SF_Compute);

namespace CSCity
{
namespace
{
// As the shader's HANDLE_RECORD; the scans on their way at most.
constexpr uint32 CSCityHandles_Record = 2;
constexpr int32 CSCityHandles_MaxScans = 3;
// The grid (as the shader's HANDLE_GRID_*): the buckets a side, the one for what no cell takes, all of them; a cell's side (cm); the buckets a
// scan lists at most (the special one with them); the select's groups a row when it reads the listed buckets.
constexpr uint32 CSCityHandles_GridSide = 128;
constexpr uint32 CSCityHandles_GridSpecial = CSCityHandles_GridSide * CSCityHandles_GridSide;
constexpr uint32 CSCityHandles_GridBuckets = CSCityHandles_GridSpecial + 1;
constexpr double CSCityHandles_GridCell = 16384.0;
constexpr int32 CSCityHandles_VisitMost = 1024;
constexpr uint32 CSCityHandles_SelectGroupsX = 65535;

TAutoConsoleVariable<int32> CVarCSCityLotHandlesGrid(TEXT("CSCity.LotHandlesGrid"), 1,
	TEXT("The plots' handles: 1 (default) sorts their index by a grid of 163.84 m cells when it is made, and each frame's scan reads only the ")
	TEXT("records of the cells near the camera and the point the view looks at (the same handles, bit for bit). 0: each scan reads every record, ")
	TEXT("as before the grid. Changing it makes the index again."),
	ECVF_Default);

FIntVector CSCityHandles_Groups(uint32 Threads, uint32& OutGroupsX)
{
	const uint32 Groups = FMath::Max(1u, FMath::DivideAndRoundUp(Threads, 64u));
	OutGroupsX = FMath::Min(Groups, 65535u);
	return FIntVector(int32(OutGroupsX), int32(FMath::DivideAndRoundUp(Groups, OutGroupsX)), 1);
}

float CSCityHandles_Float(uint32 Bits)
{
	float Out = 0.0f;
	FMemory::Memcpy(&Out, &Bits, sizeof(Out));
	return Out;
}

// A Near as a key that sorts as the floats do (-0 before +0), one not a number after every other.
uint32 CSCityHandles_Order(float Near)
{
	if (FMath::IsNaN(Near)) return MAX_uint32;
	uint32 Bits = 0;
	FMemory::Memcpy(&Bits, &Near, sizeof(Bits));
	return (Bits & 0x80000000u) != 0 ? ~Bits : (Bits | 0x80000000u);
}

// The grid's buckets a scan reads (CSCityLotHandles.h: the grid), from what the shader is given: those of the cells the camera's and the focus's
// squares reach into, each once, then the special one. False: the scan reads every record (a camera, focus or reach not finite: the shader's
// test keeps what no square holds; a square wider than the fold or past what doubles hold to a centimetre; more buckets than the most).
bool CSCityHandles_Visit(const FVector3f& Camera, const FVector2f& Focus, float CameraReach, float FocusReach, TArray<uint32>& Out)
{
	Out.Reset();
	if (!FMath::IsFinite(Camera.X) || !FMath::IsFinite(Camera.Y) || !FMath::IsFinite(Camera.Z) || !FMath::IsFinite(Focus.X) || !FMath::IsFinite(Focus.Y)) return false;
	if (!FMath::IsFinite(CameraReach) || !FMath::IsFinite(FocusReach)) return false;
	TBitArray<> Listed(false, int32(CSCityHandles_GridSpecial));
	const auto Square = [&Out, &Listed](double X, double Y, double Reach)
	{
		// The reach grown past what the shader's floats can err: a ten-thousandth, and a centimetre at least.
		const double Grow = FMath::Max(Reach, 0.0) + FMath::Max(1.0, FMath::Abs(Reach) * 1e-4);
		if (FMath::Abs(X) + Grow > 1e15 || FMath::Abs(Y) + Grow > 1e15) return false;
		const int64 X0 = int64(FMath::FloorToDouble((X - Grow) / CSCityHandles_GridCell));
		const int64 X1 = int64(FMath::FloorToDouble((X + Grow) / CSCityHandles_GridCell));
		const int64 Y0 = int64(FMath::FloorToDouble((Y - Grow) / CSCityHandles_GridCell));
		const int64 Y1 = int64(FMath::FloorToDouble((Y + Grow) / CSCityHandles_GridCell));
		if (X1 - X0 >= int64(CSCityHandles_GridSide) || Y1 - Y0 >= int64(CSCityHandles_GridSide)) return false;
		for (int64 CY = Y0; CY <= Y1; CY++)
		{
			for (int64 CX = X0; CX <= X1; CX++)
			{
				// Folded as the shader folds a cell (its two's complement's low bits).
				const int32 Bucket = int32(CX & int64(CSCityHandles_GridSide - 1)) + int32(CY & int64(CSCityHandles_GridSide - 1)) * int32(CSCityHandles_GridSide);
				if (Listed[Bucket]) continue;
				if (Out.Num() >= CSCityHandles_VisitMost - 1) return false;
				Listed[Bucket] = true;
				Out.Add(uint32(Bucket));
			}
		}
		return true;
	};
	if (!Square(double(Camera.X), double(Camera.Y), double(CameraReach)) || !Square(double(Focus.X), double(Focus.Y), double(FocusReach))) return false;
	Out.Add(CSCityHandles_GridSpecial);
	return true;
}
}

// Render thread: the index and its count, and the records it has room for; made with the grid, where each bucket's run starts in it (sorted by
// bucket), else null.
struct FLotHandleScan::FRender
{
	TRefCountPtr<FRDGPooledBuffer> Index;
	TRefCountPtr<FRDGPooledBuffer> Count;
	TRefCountPtr<FRDGPooledBuffer> GridStart;
	uint32 Capacity = 0;
};

// A scan on its way: its readbacks (render thread), what it read (once State is 1), and whose records the index held.
struct FLotHandleScan::FScan
{
	FRHIGPUBufferReadback* Records = nullptr;
	FRHIGPUBufferReadback* Count = nullptr;
	uint32 MostOut = 0;
	TSharedPtr<TArray<FOwner>, ESPMode::ThreadSafe> Owners;
	TArray<FUintVector4> Rows;
	std::atomic<int32> State { 0 };
	~FScan()
	{
		if (!Records && !Count) return;
		ENQUEUE_RENDER_COMMAND(CSCityHandleScanFree)([Records = Records, Count = Count](FRHICommandListImmediate&)
		{
			delete Records;
			delete Count;
		});
	}
};

FLotHandleScan::FLotHandleScan()
	: Rt(MakeShared<FRender, ESPMode::ThreadSafe>())
	, IndexOwners(MakeShared<TArray<FOwner>, ESPMode::ThreadSafe>())
{
}

FLotHandleScan::~FLotHandleScan() = default;

void FLotHandleScan::Scan(TArray<FLotHandleSource>&& Sources, const FVector& Camera, const FVector2D& Focus, double CameraReach, double FocusReach, int32 MostOut)
{
	Poll(/*bWait*/ false);
	if (Scans.Num() >= CSCityHandles_MaxScans || MostOut <= 0) return;
	// The index made again if the sources are not what it was made of, or (while it holds any) the grid was turned on or off.
	const bool bGrid = GridForTest.IsSet() ? GridForTest.GetValue() : CVarCSCityLotHandlesGrid.GetValueOnGameThread() != 0;
	TArray<TPair<TWeakObjectPtr<AActor>, uint64>> Now;
	for (const FLotHandleSource& Source : Sources) Now.Emplace(Source.Owner, Source.Version);
	const bool bRebuild = Now != Indexed || (bGrid != bIndexedGrid && Indexed.Num() > 0);
	TSharedPtr<TArray<FLotHandleSource>, ESPMode::ThreadSafe> Rebuild;
	if (bRebuild)
	{
		Indexed = MoveTemp(Now);
		bIndexedGrid = bGrid;
		IndexOwners = MakeShared<TArray<FOwner>, ESPMode::ThreadSafe>();
		for (const FLotHandleSource& Source : Sources) IndexOwners->Add({ Source.Owner, Source.Manual.IsValid() });
		Rebuild = MakeShared<TArray<FLotHandleSource>, ESPMode::ThreadSafe>(MoveTemp(Sources));
		IndexBuilds++;
	}
	// What the shader is given, and the buckets it reads if the index it reads was made with the grid (none listed: every record).
	const FVector3f CameraF(Camera);
	const FVector2f FocusF(Focus);
	const float CameraReachF = float(CameraReach);
	const float FocusReachF = float(FocusReach);
	TArray<uint32> Visit;
	if (bIndexedGrid && CSCityHandles_Visit(CameraF, FocusF, CameraReachF, FocusReachF, Visit)) GridScans++;
	else Visit.Reset();
	const TSharedRef<FScan, ESPMode::ThreadSafe> One = MakeShared<FScan, ESPMode::ThreadSafe>();
	One->MostOut = uint32(MostOut);
	One->Owners = IndexOwners;
	Scans.Add(One);
	ENQUEUE_RENDER_COMMAND(CSCityHandleScan)([Rt = Rt, Rebuild, bMakeGrid = bIndexedGrid, Visit = MoveTemp(Visit), One, CameraF, FocusF, CameraReachF, FocusReachF](FRHICommandListImmediate& RHICmdList)
	{
		// CityEditGpu wave 12 D5: the render thread's part of a frame's scan (its index made again with Rebuild), by name in a trace.
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotHandlesScan);
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityHandles.Scan"));
		const FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GMaxRHIFeatureLevel);
		FRDGBufferRef Index = Rt->Index.IsValid() ? GraphBuilder.RegisterExternalBuffer(Rt->Index, TEXT("CSCityHandles.Index")) : nullptr;
		FRDGBufferRef Count = Rt->Count.IsValid() ? GraphBuilder.RegisterExternalBuffer(Rt->Count, TEXT("CSCityHandles.Count")) : nullptr;
		FRDGBufferRef GridStart = Rt->GridStart.IsValid() && !Rebuild ? GraphBuilder.RegisterExternalBuffer(Rt->GridStart, TEXT("CSCityHandles.GridStart")) : nullptr;
		if (Rebuild)
		{
			// Every plot of every source, as the render thread has them now.
			uint32 Capacity = 0;
			TArray<TPair<TRefCountPtr<FRDGPooledBuffer>, uint32>> Pieces;
			for (const FLotHandleSource& Source : *Rebuild)
			{
				TRefCountPtr<FRDGPooledBuffer> Derived;
				uint32 Rows = 0;
				if (!Source.Manual && Source.Plots.Get(Derived, Rows))
				{
					Pieces.Emplace(Derived, Rows * uint32(LotPieces));
					Capacity += Rows * uint32(LotPieces);
				}
				else
				{
					Pieces.Emplace(nullptr, 0u);
					if (Source.Manual && Source.Manual->Table.IsValid()) Capacity += Source.Manual->Slots;
				}
			}
			Rt->Capacity = FMath::Max(Capacity, 1u);
			Index = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Rt->Capacity * CSCityHandles_Record), TEXT("CSCityHandles.Index"));
			Count = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1), TEXT("CSCityHandles.Count"));
			// Written before it is read whatever the sources hold (none at all: the scan reads its count of 0).
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Index), 0u);
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Count), 0u);
			for (int32 S = 0; S < Rebuild->Num(); S++)
			{
				const FLotHandleSource& Source = (*Rebuild)[S];
				if (!Source.Manual && Pieces[S].Value > 0)
				{
					FCSCityHandleIndexPiecesCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityHandleIndexPiecesCS::FParameters>();
					Params->HandlePieces = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Pieces[S].Key, TEXT("CSCityLots.Derived")));
					Params->HandleNumItems = Pieces[S].Value;
					Params->HandleSource = uint32(S);
					const FIntVector Groups = CSCityHandles_Groups(Pieces[S].Value, Params->HandleGroupsX);
					Params->HandleCapacity = Rt->Capacity;
					Params->HandleOrigin = FVector2f(Source.Plots.Origin);
					Params->HandleIndexRW = GraphBuilder.CreateUAV(Index);
					Params->HandleCountRW = GraphBuilder.CreateUAV(Count);
					FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityHandles.IndexPieces (%u)", Pieces[S].Value), TShaderMapRef<FCSCityHandleIndexPiecesCS>(ShaderMap), Params, Groups);
				}
				else if (Source.Manual && Source.Manual->Table.IsValid() && Source.Manual->Slots > 0)
				{
					FCSCityHandleIndexManualCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityHandleIndexManualCS::FParameters>();
					Params->HandleManual = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Source.Manual->Table, TEXT("CSCityManual.Table")));
					Params->HandleNumItems = Source.Manual->Slots;
					Params->HandleSource = uint32(S);
					const FIntVector Groups = CSCityHandles_Groups(Source.Manual->Slots, Params->HandleGroupsX);
					Params->HandleCapacity = Rt->Capacity;
					Params->HandleOrigin = FVector2f::ZeroVector;
					Params->HandleIndexRW = GraphBuilder.CreateUAV(Index);
					Params->HandleCountRW = GraphBuilder.CreateUAV(Count);
					FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityHandles.IndexManual (%u)", Source.Manual->Slots), TShaderMapRef<FCSCityHandleIndexManualCS>(ShaderMap), Params, Groups);
				}
			}
			Rt->GridStart.SafeRelease();
			if (bMakeGrid)
			{
				// Sorted by bucket (CSCityLotHandles.h: the grid): each bucket's records counted, where each bucket's run starts, each record copied
				// into its run. The sorted index is the index from now on, as many records as before, in the same place (the count's records).
				const FRDGBufferRef GridCount = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSCityHandles_GridBuckets), TEXT("CSCityHandles.GridCount"));
				const FRDGBufferRef GridFill = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSCityHandles_GridBuckets), TEXT("CSCityHandles.GridFill"));
				const FRDGBufferRef Sorted = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Rt->Capacity * CSCityHandles_Record), TEXT("CSCityHandles.Sorted"));
				GridStart = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSCityHandles_GridBuckets + 1), TEXT("CSCityHandles.GridStart"));
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(GridCount), 0u);
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(GridFill), 0u);
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Sorted), 0u);
				FCSCityHandleGridCountCS::FParameters* CountParams = GraphBuilder.AllocParameters<FCSCityHandleGridCountCS::FParameters>();
				CountParams->HandleIndex = GraphBuilder.CreateSRV(Index);
				CountParams->HandleCount = GraphBuilder.CreateSRV(Count);
				CountParams->HandleCapacity = Rt->Capacity;
				const FIntVector CountGroups = CSCityHandles_Groups(Rt->Capacity, CountParams->HandleGroupsX);
				CountParams->HandleGridCountRW = GraphBuilder.CreateUAV(GridCount);
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityHandles.GridCount (%u)", Rt->Capacity), TShaderMapRef<FCSCityHandleGridCountCS>(ShaderMap), CountParams, CountGroups);
				FCSCityHandleGridStartCS::FParameters* StartParams = GraphBuilder.AllocParameters<FCSCityHandleGridStartCS::FParameters>();
				StartParams->HandleGridCount = GraphBuilder.CreateSRV(GridCount);
				StartParams->HandleGridStartRW = GraphBuilder.CreateUAV(GridStart);
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityHandles.GridStart"), TShaderMapRef<FCSCityHandleGridStartCS>(ShaderMap), StartParams, FIntVector(1, 1, 1));
				FCSCityHandleGridFillCS::FParameters* FillParams = GraphBuilder.AllocParameters<FCSCityHandleGridFillCS::FParameters>();
				FillParams->HandleIndex = GraphBuilder.CreateSRV(Index);
				FillParams->HandleCount = GraphBuilder.CreateSRV(Count);
				FillParams->HandleCapacity = Rt->Capacity;
				const FIntVector FillGroups = CSCityHandles_Groups(Rt->Capacity, FillParams->HandleGroupsX);
				FillParams->HandleGridStart = GraphBuilder.CreateSRV(GridStart);
				FillParams->HandleGridFillRW = GraphBuilder.CreateUAV(GridFill);
				FillParams->HandleSortedRW = GraphBuilder.CreateUAV(Sorted);
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityHandles.GridFill (%u)", Rt->Capacity), TShaderMapRef<FCSCityHandleGridFillCS>(ShaderMap), FillParams, FillGroups);
				Index = Sorted;
				GraphBuilder.QueueBufferExtraction(GridStart, &Rt->GridStart);
			}
			GraphBuilder.QueueBufferExtraction(Index, &Rt->Index);
			GraphBuilder.QueueBufferExtraction(Count, &Rt->Count);
		}
		if (!Index || !Count)
		{
			One->State.store(1, std::memory_order_release);
			GraphBuilder.Execute();
			return;
		}
		FRDGBufferDesc OutDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), One->MostOut * CSCityHandles_Record);
		OutDesc.Usage |= EBufferUsageFlags::SourceCopy;
		const FRDGBufferRef Out = GraphBuilder.CreateBuffer(OutDesc, TEXT("CSCityHandles.Out"));
		FRDGBufferDesc OutCountDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1);
		OutCountDesc.Usage |= EBufferUsageFlags::SourceCopy;
		const FRDGBufferRef OutCount = GraphBuilder.CreateBuffer(OutCountDesc, TEXT("CSCityHandles.OutCount"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(OutCount), 0u);
		FCSCityHandleSelectCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityHandleSelectCS::FParameters>();
		Params->HandleIndex = GraphBuilder.CreateSRV(Index);
		Params->HandleCount = GraphBuilder.CreateSRV(Count);
		Params->HandleCapacity = Rt->Capacity;
		Params->HandleCamera = CameraF;
		Params->HandleFocus = FocusF;
		Params->HandleCameraReach = CameraReachF;
		Params->HandleFocusReach = FocusReachF;
		Params->HandleMostOut = One->MostOut;
		Params->HandleOutRW = GraphBuilder.CreateUAV(Out);
		Params->HandleOutCountRW = GraphBuilder.CreateUAV(OutCount);
		const TShaderMapRef<FCSCityHandleSelectCS> SelectShader(ShaderMap);
		if (GridStart && Visit.Num() > 0)
		{
			// The listed buckets' records only (CSCityLotHandles.h: the grid): their runs summed and the select's dispatch made on the GPU, a thread
			// a record of theirs.
			const FRDGBufferRef VisitBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("CSCityHandles.Visit"), Visit);
			const FRDGBufferRef Prefix = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), uint32(Visit.Num()) + 1), TEXT("CSCityHandles.VisitPrefix"));
			const FRDGBufferRef Args = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateIndirectDesc<FRHIDispatchIndirectParameters>(1), TEXT("CSCityHandles.SelectArgs"));
			FCSCityHandleGridVisitCS::FParameters* VisitParams = GraphBuilder.AllocParameters<FCSCityHandleGridVisitCS::FParameters>();
			VisitParams->HandleGridStart = GraphBuilder.CreateSRV(GridStart);
			VisitParams->HandleVisit = GraphBuilder.CreateSRV(VisitBuffer);
			VisitParams->HandleNumVisit = uint32(Visit.Num());
			VisitParams->HandleVisitPrefixRW = GraphBuilder.CreateUAV(Prefix);
			VisitParams->HandleSelectArgsRW = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Args, PF_R32_UINT));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityHandles.GridVisit (%d buckets)", Visit.Num()), TShaderMapRef<FCSCityHandleGridVisitCS>(ShaderMap), VisitParams, FIntVector(1, 1, 1));
			Params->HandleGroupsX = CSCityHandles_SelectGroupsX;
			Params->HandleGridMode = 1;
			Params->HandleNumVisit = uint32(Visit.Num());
			Params->HandleGridStart = GraphBuilder.CreateSRV(GridStart);
			Params->HandleVisit = GraphBuilder.CreateSRV(VisitBuffer);
			Params->HandleVisitPrefix = GraphBuilder.CreateSRV(Prefix);
			Params->HandleSelectArgs = Args;
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityHandles.Select (%d buckets)", Visit.Num()), SelectShader, Params, Args, 0);
		}
		else
		{
			// Every record, a thread each (as before the grid); the grid's buffers bound, never read.
			const FIntVector Groups = CSCityHandles_Groups(Rt->Capacity, Params->HandleGroupsX);
			const uint32 Zero = 0;
			const FRDGBufferSRVRef Unread = GraphBuilder.CreateSRV(CreateStructuredBuffer(GraphBuilder, TEXT("CSCityHandles.NoGrid"), sizeof(uint32), 1, &Zero, sizeof(uint32)));
			Params->HandleGridMode = 0;
			Params->HandleNumVisit = 0;
			Params->HandleGridStart = Unread;
			Params->HandleVisit = Unread;
			Params->HandleVisitPrefix = Unread;
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityHandles.Select (%u)", Rt->Capacity), SelectShader, Params, Groups);
		}
		One->Records = new FRHIGPUBufferReadback(TEXT("CSCityHandles.Records"));
		One->Count = new FRHIGPUBufferReadback(TEXT("CSCityHandles.RecordCount"));
		AddEnqueueCopyPass(GraphBuilder, One->Records, Out, One->MostOut * CSCityHandles_Record * sizeof(FUintVector4));
		AddEnqueueCopyPass(GraphBuilder, One->Count, OutCount, sizeof(uint32));
		GraphBuilder.Execute();
	});
}

void FLotHandleScan::Poll(bool bWait)
{
	TArray<TSharedRef<FScan, ESPMode::ThreadSafe>> Waiting;
	for (const TSharedRef<FScan, ESPMode::ThreadSafe>& One : Scans) if (One->State.load(std::memory_order_acquire) == 0) Waiting.Add(One);
	if (Waiting.Num() > 0)
	{
		ENQUEUE_RENDER_COMMAND(CSCityHandleLook)([Waiting, bWait](FRHICommandListImmediate& RHICmdList)
		{
			if (bWait) RHICmdList.SubmitAndBlockUntilGPUIdle();
			for (const TSharedRef<FScan, ESPMode::ThreadSafe>& One : Waiting)
			{
				if (One->State.load(std::memory_order_acquire) != 0) continue;
				if (!One->Records || !One->Count || !One->Records->IsReady() || !One->Count->IsReady())
				{
					if (bWait) One->State.store(2, std::memory_order_release);
					continue;
				}
				uint32 Count = 0;
				if (const uint32* Word = static_cast<const uint32*>(One->Count->Lock(sizeof(uint32))))
				{
					Count = FMath::Min(*Word, One->MostOut);
					One->Count->Unlock();
				}
				if (Count > 0)
				{
					if (const FUintVector4* Rows = static_cast<const FUintVector4*>(One->Records->Lock(Count * CSCityHandles_Record * sizeof(FUintVector4))))
					{
						One->Rows.Append(Rows, int32(Count * CSCityHandles_Record));
						One->Records->Unlock();
					}
				}
				One->State.store(1, std::memory_order_release);
			}
		});
		if (bWait) FlushRenderingCommands();
	}
	// In order: the latest that has landed is what the handles follow.
	while (Scans.Num() > 0)
	{
		const TSharedRef<FScan, ESPMode::ThreadSafe> One = Scans[0];
		const int32 State = One->State.load(std::memory_order_acquire);
		if (State == 0) break;
		Scans.RemoveAt(0);
		if (State != 1) continue;
		Latest.Reset();
		for (int32 Row = 0; Row + 1 < One->Rows.Num(); Row += CSCityHandles_Record)
		{
			const FUintVector4& R0 = One->Rows[Row];
			const FUintVector4& R1 = One->Rows[Row + 1];
			if (!One->Owners || !One->Owners->IsValidIndex(int32(R1.X))) continue;
			const FOwner& Owner = (*One->Owners)[int32(R1.X)];
			FLotHandleRecord& Record = Latest.AddDefaulted_GetRef();
			Record.Owner = Owner.Actor;
			Record.bManual = Owner.bManual;
			Record.Source = R1.X;
			Record.Address = R1.Y;
			Record.Id = uint64(R1.Z) | (uint64(R1.W) << 32);
			Record.Top = FVector(CSCityHandles_Float(R0.X), CSCityHandles_Float(R0.Y), CSCityHandles_Float(R0.Z));
			Record.Near = CSCityHandles_Float(R0.W);
		}
		// One order whatever order the atomics wrote them in (a source and an address are a record's own): nearest first, then by id, source
		// and address.
		Latest.Sort([](const FLotHandleRecord& A, const FLotHandleRecord& B)
		{
			const uint32 NearA = CSCityHandles_Order(A.Near);
			const uint32 NearB = CSCityHandles_Order(B.Near);
			if (NearA != NearB) return NearA < NearB;
			if (A.Id != B.Id) return A.Id < B.Id;
			return A.Source != B.Source ? A.Source < B.Source : A.Address < B.Address;
		});
		bLatest = true;
	}
}

bool FLotHandleScan::TakeLanded(TArray<FLotHandleRecord>& Out)
{
	Poll(/*bWait*/ false);
	if (!bLatest) return false;
	bLatest = false;
	Out = Latest;
	return true;
}

void FLotHandleScan::LandAllForTest()
{
	Poll(/*bWait*/ true);
}
}
