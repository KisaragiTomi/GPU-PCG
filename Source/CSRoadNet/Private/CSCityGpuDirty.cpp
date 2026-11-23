#include "CSCityGpuDirty.h"

#include "ComputeShaderGenerateHelper.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

#include <atomic>

// The compaction every scan ends with (CSCityGpuDirty.h; CSCityGroundFingerprint.usf): a thread a candidate.
class FCSCityGpuDirtyCompactCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGpuDirtyCompactCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGpuDirtyCompactCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, DirtyCandidates)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, DirtyFingerprints)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, DirtyPayloads)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, DirtyTable)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, DirtyList)
		SHADER_PARAMETER(uint32, DirtyNumCandidates)
		SHADER_PARAMETER(uint32, DirtyLanes)
		SHADER_PARAMETER(uint32, DirtyLaneMask)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("GPU_DIRTY_COMPACT"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGpuDirtyCompactCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundFingerprint.usf", "GpuDirtyCompactCS", SF_Compute);

namespace CSCity
{
namespace
{
std::atomic<int64> GCSCityGpuDirty_Scans { 0 };
std::atomic<int64> GCSCityGpuDirty_Landed { 0 };
std::atomic<int64> GCSCityGpuDirty_Candidates { 0 };

// An entry of the list as the compaction writes it: the candidate, the lanes it changed in, the payload, then each lane's fingerprint.
uint32 CSCityGpuDirty_Stride(int32 Lanes)
{
	return 6u + 2u * uint32(Lanes);
}

// A scan on its way (CSCityGpuDirty.h): run on the render thread when started, looked at with the city's GPU writes, landed on the game
// thread.
class FCSCityGpuDirty_Scan : public FGpuWrite
{
public:
	TSharedPtr<FGpuDirtyTable::FGpu> TableGpu;
	int32 Lanes = 1;
	uint32 LaneMask = 0xFFFFFFFFu;
	// The slots the table must hold, as it stood when the scan started.
	uint32 TableSlots = 0;
	FGpuDirtyResult Result;
	TFunction<void(FRDGBuilder&, TConstArrayView<FGpuDirtyCandidate>, const FGpuDirtyPassBuffers&)> AddPass;
	TFunction<void(FGpuDirtyResult&&)> Landed;
	FRHIGPUBufferReadback* Readback = nullptr;
	uint32 ListWords = 0;
	// The consumer's own list, if its pass gave one.
	FRHIGPUBufferReadback* ExtraReadback = nullptr;
	uint32 ExtraWords = 0;

	virtual ~FCSCityGpuDirty_Scan() override
	{
		if (!Readback && !ExtraReadback) return;
		ENQUEUE_RENDER_COMMAND(CSCityGpuDirtyReadback)([Readback = Readback, ExtraReadback = ExtraReadback](FRHICommandListImmediate&)
		{
			delete Readback;
			delete ExtraReadback;
		});
	}

	void Run(FRHICommandListImmediate& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GpuDirtyScan);
		const uint32 Count = uint32(Result.Candidates.Num());
		const uint32 Words = uint32(Lanes) * 2u;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityGpuDirty.Scan"));
		// The table, grown to hold every slot given so far, what it held kept: a slot that is not fresh is compared with it.
		FRDGBufferRef Table = nullptr;
		if (!TableGpu->Buffer.IsValid() || TableGpu->Slots < TableSlots)
		{
			const uint32 Slots = FMath::Max3(TableSlots, TableGpu->Slots * 2u, 64u);
			Table = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Slots * Words), TEXT("CSCityGpuDirty.Table"));
			if (TableGpu->Buffer.IsValid() && TableGpu->Slots > 0)
			{
				const FRDGBufferRef Old = GraphBuilder.RegisterExternalBuffer(TableGpu->Buffer, TEXT("CSCityGpuDirty.OldTable"));
				AddCopyBufferPass(GraphBuilder, Table, 0, Old, 0, uint64(TableGpu->Slots) * Words * sizeof(uint32));
			}
			TableGpu->Slots = Slots;
		}
		else Table = GraphBuilder.RegisterExternalBuffer(TableGpu->Buffer, TEXT("CSCityGpuDirty.Table"));
		TArray<FUintVector4> Packed;
		Packed.Reserve(int32(Count));
		for (const FGpuDirtyCandidate& Candidate : Result.Candidates) Packed.Add(FUintVector4(uint32(Candidate.Key.X), uint32(Candidate.Key.Y), uint32(Candidate.Slot), Candidate.bFresh ? 1u : 0u));
		FGpuDirtyPassBuffers Buffers;
		Buffers.NumCandidates = Count;
		Buffers.Candidates = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Packed, TEXT("CSCityGpuDirty.Candidates"), false, true).SRV;
		const FRDGBufferRef Fingerprints = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Count * Words), TEXT("CSCityGpuDirty.Fingerprints"));
		const FRDGBufferRef Payloads = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Count), TEXT("CSCityGpuDirty.Payloads"));
		Buffers.Fingerprints = GraphBuilder.CreateUAV(Fingerprints);
		Buffers.Payloads = GraphBuilder.CreateUAV(Payloads);
		FRDGBufferRef Extra = nullptr;
		uint32 ExtraCount = 0;
		Buffers.ExtraOut = &Extra;
		Buffers.ExtraWordsOut = &ExtraCount;
		AddClearUAVPass(GraphBuilder, Buffers.Fingerprints, 0u);
		AddClearUAVPass(GraphBuilder, Buffers.Payloads, 0u);
		if (AddPass) AddPass(GraphBuilder, Result.Candidates, Buffers);
		if (Extra && ExtraCount > 0)
		{
			ExtraWords = ExtraCount;
			ExtraReadback = new FRHIGPUBufferReadback(TEXT("CSCityGpuDirty.ExtraReadback"));
			AddEnqueueCopyPass(GraphBuilder, ExtraReadback, Extra, ExtraWords * sizeof(uint32));
		}
		// The list: its count, then an entry a candidate that changed.
		ListWords = 1u + Count * CSCityGpuDirty_Stride(Lanes);
		FRDGBufferDesc ListDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), ListWords);
		ListDesc.Usage |= EBufferUsageFlags::SourceCopy;
		const FRDGBufferRef List = GraphBuilder.CreateBuffer(ListDesc, TEXT("CSCityGpuDirty.List"));
		const FRDGBufferUAVRef ListUAV = GraphBuilder.CreateUAV(List);
		AddClearUAVPass(GraphBuilder, ListUAV, 0u);
		FCSCityGpuDirtyCompactCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGpuDirtyCompactCS::FParameters>();
		Params->DirtyCandidates = Buffers.Candidates;
		Params->DirtyFingerprints = GraphBuilder.CreateSRV(Fingerprints);
		Params->DirtyPayloads = GraphBuilder.CreateSRV(Payloads);
		Params->DirtyTable = GraphBuilder.CreateUAV(Table);
		Params->DirtyList = ListUAV;
		Params->DirtyNumCandidates = Count;
		Params->DirtyLanes = uint32(Lanes);
		Params->DirtyLaneMask = LaneMask;
		TShaderMapRef<FCSCityGpuDirtyCompactCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGpuDirty.Compact"), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(Count), 64));
		Readback = new FRHIGPUBufferReadback(TEXT("CSCityGpuDirty.ListReadback"));
		AddEnqueueCopyPass(GraphBuilder, Readback, List, ListWords * sizeof(uint32));
		GraphBuilder.QueueBufferExtraction(Table, &TableGpu->Buffer, ERHIAccess::UAVCompute);
		GraphBuilder.Execute();
	}

	virtual void Look(FRHICommandListImmediate& RHICmdList) override
	{
		if (State.load(std::memory_order_relaxed) != 0 || !Readback || !Readback->IsReady() || (ExtraReadback && !ExtraReadback->IsReady())) return;
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GpuDirtyLook);
		if (ExtraReadback)
		{
			if (const uint32* Words = static_cast<const uint32*>(ExtraReadback->Lock(ExtraWords * sizeof(uint32))))
			{
				Result.Extra.SetNumUninitialized(int32(ExtraWords));
				FMemory::Memcpy(Result.Extra.GetData(), Words, ExtraWords * sizeof(uint32));
				ExtraReadback->Unlock();
				Result.bExtraRead = true;
			}
		}
		const int32 Count = Result.Candidates.Num();
		const uint32 Stride = CSCityGpuDirty_Stride(Lanes);
		if (const uint32* Data = static_cast<const uint32*>(Readback->Lock(ListWords * sizeof(uint32))))
		{
			const uint32 Listed = FMath::Min(Data[0], uint32(Count));
			Result.Dirty.Reserve(int32(Listed));
			for (uint32 Index = 0; Index < Listed; Index++)
			{
				const uint32* Row = Data + 1 + Index * Stride;
				if (Row[0] >= uint32(Count)) continue;
				FGpuDirtyEntry& Entry = Result.Dirty.AddDefaulted_GetRef();
				Entry.Candidate = int32(Row[0]);
				Entry.Mask = Row[1];
				Entry.Payload = FUintVector4(Row[2], Row[3], Row[4], Row[5]);
				for (int32 Lane = 0; Lane < Lanes; Lane++) Entry.Fingerprints[Lane] = uint64(Row[6 + 2 * Lane]) | (uint64(Row[7 + 2 * Lane]) << 32);
			}
			Readback->Unlock();
			Result.bRead = true;
		}
		else
		{
			// Not read: every candidate taken as changed, which writes too much but never too little.
			Result.Dirty.Reset();
			for (int32 Index = 0; Index < Count; Index++)
			{
				FGpuDirtyEntry& Entry = Result.Dirty.AddDefaulted_GetRef();
				Entry.Candidate = Index;
				Entry.Mask = (1u << uint32(Lanes)) - 1u;
			}
			Result.bRead = false;
		}
		State.store(1, std::memory_order_release);
	}

	virtual void Land() override
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_GpuDirtyLand);
		GCSCityGpuDirty_Landed.fetch_add(1, std::memory_order_relaxed);
		if (Landed) Landed(MoveTemp(Result));
	}
};
}

FGpuDirtyTable::FGpuDirtyTable(int32 InLanes, const TCHAR* InName)
	: Lanes(FMath::Clamp(InLanes, 1, GpuDirtyMaxLanes)), Name(InName), Gpu(MakeShared<FGpu>()), InFlight(MakeShared<FFacadeGpu>())
{
}

int32 FGpuDirtyTable::Acquire(const FIntPoint& Key, bool& bOutFresh)
{
	if (const int32* Found = Slots.Find(Key))
	{
		bOutFresh = false;
		return *Found;
	}
	bOutFresh = true;
	const int32 Slot = Free.Num() > 0 ? Free.Pop(EAllowShrinking::No) : HighWater++;
	Slots.Add(Key, Slot);
	return Slot;
}

int32 FGpuDirtyTable::Find(const FIntPoint& Key) const
{
	const int32* Found = Slots.Find(Key);
	return Found ? *Found : INDEX_NONE;
}

void FGpuDirtyTable::Release(const FIntPoint& Key)
{
	int32 Slot = INDEX_NONE;
	if (Slots.RemoveAndCopyValue(Key, Slot)) Free.Add(Slot);
}

void FGpuDirtyTable::Reset()
{
	Slots.Reset();
	Free.Reset();
	HighWater = 0;
	Gen++;
}

void StartGpuDirtyScan(FGpuDirtyTable& Table, FGpuDirtyScanDesc&& Desc)
{
	if (Desc.Candidates.Num() == 0)
	{
		FGpuDirtyResult Empty;
		Empty.Generation = Table.Generation();
		Empty.bRead = true;
		if (Desc.Landed) Desc.Landed(MoveTemp(Empty));
		return;
	}
	const TSharedRef<FCSCityGpuDirty_Scan> Scan = MakeShared<FCSCityGpuDirty_Scan>();
	Scan->Gpu = Table.InFlight;
	Scan->TableGpu = Table.Gpu;
	Scan->Lanes = Table.Lanes;
	Scan->LaneMask = Desc.LaneMask;
	Scan->TableSlots = uint32(Table.Capacity());
	Scan->Result.Generation = Table.Generation();
	Scan->Result.Candidates = MoveTemp(Desc.Candidates);
	Scan->AddPass = MoveTemp(Desc.AddPass);
	Scan->Landed = MoveTemp(Desc.Landed);
	GCSCityGpuDirty_Scans.fetch_add(1, std::memory_order_relaxed);
	GCSCityGpuDirty_Candidates.fetch_add(Scan->Result.Candidates.Num(), std::memory_order_relaxed);
	ENQUEUE_RENDER_COMMAND(CSCityGpuDirtyScan)([Scan](FRHICommandListImmediate& RHICmdList) { Scan->Run(RHICmdList); });
	AddGpuWrite(Scan);
}

FGpuDirtyStats GpuDirtyStatsForTest()
{
	FGpuDirtyStats Out;
	Out.Scans = GCSCityGpuDirty_Scans.load(std::memory_order_relaxed);
	Out.Landed = GCSCityGpuDirty_Landed.load(std::memory_order_relaxed);
	Out.Candidates = GCSCityGpuDirty_Candidates.load(std::memory_order_relaxed);
	return Out;
}
}
