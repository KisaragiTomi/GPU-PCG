#include "CSCityLotHandles.h"

#include "ComputeShaderGenerateHelper.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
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
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("HANDLES_PASS"), 2);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityHandleSelectCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotHandles.usf", "HandleSelectCS", SF_Compute);

namespace CSCity
{
namespace
{
// As the shader's HANDLE_RECORD; the scans on their way at most.
constexpr uint32 CSCityHandles_Record = 2;
constexpr int32 CSCityHandles_MaxScans = 3;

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
}

// Render thread: the index and its count, and the records it has room for.
struct FLotHandleScan::FRender
{
	TRefCountPtr<FRDGPooledBuffer> Index;
	TRefCountPtr<FRDGPooledBuffer> Count;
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
	// The index made again if the sources are not what it was made of.
	TArray<TPair<TWeakObjectPtr<AActor>, uint64>> Now;
	for (const FLotHandleSource& Source : Sources) Now.Emplace(Source.Owner, Source.Version);
	const bool bRebuild = Now != Indexed;
	TSharedPtr<TArray<FLotHandleSource>, ESPMode::ThreadSafe> Rebuild;
	if (bRebuild)
	{
		Indexed = MoveTemp(Now);
		IndexOwners = MakeShared<TArray<FOwner>, ESPMode::ThreadSafe>();
		for (const FLotHandleSource& Source : Sources) IndexOwners->Add({ Source.Owner, Source.Manual.IsValid() });
		Rebuild = MakeShared<TArray<FLotHandleSource>, ESPMode::ThreadSafe>(MoveTemp(Sources));
		IndexBuilds++;
	}
	const TSharedRef<FScan, ESPMode::ThreadSafe> One = MakeShared<FScan, ESPMode::ThreadSafe>();
	One->MostOut = uint32(MostOut);
	One->Owners = IndexOwners;
	Scans.Add(One);
	ENQUEUE_RENDER_COMMAND(CSCityHandleScan)([Rt = Rt, Rebuild, One, Camera, Focus, CameraReach, FocusReach](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityHandles.Scan"));
		const FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GMaxRHIFeatureLevel);
		FRDGBufferRef Index = Rt->Index.IsValid() ? GraphBuilder.RegisterExternalBuffer(Rt->Index, TEXT("CSCityHandles.Index")) : nullptr;
		FRDGBufferRef Count = Rt->Count.IsValid() ? GraphBuilder.RegisterExternalBuffer(Rt->Count, TEXT("CSCityHandles.Count")) : nullptr;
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
		const FIntVector Groups = CSCityHandles_Groups(Rt->Capacity, Params->HandleGroupsX);
		Params->HandleCamera = FVector3f(Camera);
		Params->HandleFocus = FVector2f(Focus);
		Params->HandleCameraReach = float(CameraReach);
		Params->HandleFocusReach = float(FocusReach);
		Params->HandleMostOut = One->MostOut;
		Params->HandleOutRW = GraphBuilder.CreateUAV(Out);
		Params->HandleOutCountRW = GraphBuilder.CreateUAV(OutCount);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityHandles.Select (%u)", Rt->Capacity), TShaderMapRef<FCSCityHandleSelectCS>(ShaderMap), Params, Groups);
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
			Record.Address = R1.Y;
			Record.Id = uint64(R1.Z) | (uint64(R1.W) << 32);
			Record.Top = FVector(CSCityHandles_Float(R0.X), CSCityHandles_Float(R0.Y), CSCityHandles_Float(R0.Z));
			Record.Near = CSCityHandles_Float(R0.W);
		}
		Latest.Sort([](const FLotHandleRecord& A, const FLotHandleRecord& B) { return A.Near != B.Near ? A.Near < B.Near : A.Id < B.Id; });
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
