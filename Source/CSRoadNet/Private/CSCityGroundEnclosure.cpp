#include "CSCityGroundEnclosure.h"

#include "CSCityGroundRoads.h"
#include "CSMesh.h"
#include "CSRoadGpuShaders.h"
#include "CSRoadMapCpu.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNet.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/ScopeLock.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

// The CPU's twin (FGroundEnclosureCpu, at the end) compiled precise as CSRoadMapCpu.cpp is: the crossings' and the squares' signs are products
// and differences each rounded on its own, bit for bit the GPU's (CSCityGroundEnclosure.ush, RoadMapKeep).
#if defined(_MSC_VER) || defined(__clang__)
#pragma float_control(precise, on, push)
#endif

// The passes of CSCityGroundEnclosure.usf (CSCityGroundEnclosure.h), each its own GROUND_ENCLOSURE_PASS and parameters.
#define CSCITY_GROUND_ENCLOSURE_SHADER(Pass) \
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); } \
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment) \
	{ \
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment); \
		OutEnvironment.SetDefine(TEXT("GROUND_ENCLOSURE_PASS"), Pass); \
	}

class FCSCityGroundEnclosureEdgesCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundEnclosureEdgesCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundEnclosureEdgesCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSRoadMapParameters, RoadMap)
		SHADER_PARAMETER(uint32, EnclosureSlots)
		SHADER_PARAMETER(uint32, EnclosureGroupsX)
		SHADER_PARAMETER(uint32, EnclosureNodeSlots)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, EnclosureLabelOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, EnclosureJumpOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, EnclosureTermOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, EnclosureBlockOut)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_GROUND_ENCLOSURE_SHADER(1)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundEnclosureEdgesCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundEnclosure.usf", "EnclosureEdgesCS", SF_Compute);

class FCSCityGroundEnclosureJumpCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundEnclosureJumpCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundEnclosureJumpCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(uint32, EnclosureSlots)
		SHADER_PARAMETER(uint32, EnclosureGroupsX)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, EnclosureLabelIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, EnclosureJumpIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, EnclosureLabelOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, EnclosureJumpOut)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_GROUND_ENCLOSURE_SHADER(2)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundEnclosureJumpCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundEnclosure.usf", "EnclosureJumpCS", SF_Compute);

class FCSCityGroundEnclosureTurnCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundEnclosureTurnCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundEnclosureTurnCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(uint32, EnclosureSlots)
		SHADER_PARAMETER(uint32, EnclosureGroupsX)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, EnclosureLabelIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, EnclosureTermIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, EnclosureFaceTurnOut)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_GROUND_ENCLOSURE_SHADER(3)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundEnclosureTurnCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundEnclosure.usf", "EnclosureTurnCS", SF_Compute);

class FCSCityGroundEnclosureRimCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundEnclosureRimCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundEnclosureRimCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSRoadMapParameters, RoadMap)
		SHADER_PARAMETER(uint32, EnclosureSlots)
		SHADER_PARAMETER(uint32, EnclosureGroupsX)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, EnclosureLabelIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, EnclosureFaceTurnIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, EnclosureSidesOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, EnclosureRimsOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, EnclosureFaceBoxOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, EnclosureBlockOut)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_GROUND_ENCLOSURE_SHADER(4)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundEnclosureRimCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundEnclosure.usf", "EnclosureRimCS", SF_Compute);

class FCSCityGroundEnclosureNestCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundEnclosureNestCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundEnclosureNestCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSRoadMapParameters, RoadMap)
		SHADER_PARAMETER(uint32, EnclosureSlots)
		SHADER_PARAMETER(uint32, EnclosureGroupsX)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, GroundEnclosureRims)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, EnclosureLabelIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, EnclosureFaceTurnIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, EnclosureNestOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, EnclosureBlockOut)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_GROUND_ENCLOSURE_SHADER(5)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundEnclosureNestCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundEnclosure.usf", "EnclosureNestCS", SF_Compute);

class FCSCityGroundEnclosureFinalCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundEnclosureFinalCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundEnclosureFinalCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSRoadMapParameters, RoadMap)
		SHADER_PARAMETER(uint32, EnclosureSlots)
		SHADER_PARAMETER(uint32, EnclosureGroupsX)
		SHADER_PARAMETER(uint32, EnclosureOldSlots)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, EnclosureLabelIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, EnclosureSidesIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, EnclosureNestIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, EnclosureFaceBoxIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, EnclosureBitsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, EnclosureBoxesRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, EnclosureBlockOut)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_GROUND_ENCLOSURE_SHADER(6)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundEnclosureFinalCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundEnclosure.usf", "EnclosureFinalCS", SF_Compute);

#undef CSCITY_GROUND_ENCLOSURE_SHADER

namespace CSCity
{
namespace
{
TAutoConsoleVariable<int32> CVarCSCityGroundEnclosed(
	TEXT("CSCity.GroundEnclosed"),
	1,
	TEXT("1 (the default, the user's of 2026-12-16): unpainted ground a network's roads close in, and a band along every side of its roads that is not ")
	TEXT("closed in, is level 0 (CSCityGroundEnclosure.h); Fill Ground Height Map paints those cells and no others. 0: unpainted ground is none, ")
	TEXT("the fill paints within the ground kit's Reach of the roads. A network writes its ground whole when it flips."),
	ECVF_Default);

// The most updates whose readbacks wait to land: past it the oldest go, and the next to land is taken as a first (nothing told is lost).
constexpr int32 CSCityGroundEnclosure_MaxReads = 64;
// Groups a row of a dispatch, at the most (the GPU rules of 11-24).
constexpr uint32 CSCityGroundEnclosure_GroupsX = 65535u;

// A dispatch of Groups groups, folded into rows of at most 65535.
FIntVector CSCityGroundEnclosure_Fold(uint32 Groups)
{
	const uint32 X = FMath::Clamp(Groups, 1u, CSCityGroundEnclosure_GroupsX);
	return FIntVector(int32(X), int32(FMath::DivideAndRoundUp(FMath::Max(Groups, 1u), X)), 1);
}

// Items 64 a group (EnclosureItem).
FIntVector CSCityGroundEnclosure_Items(uint32 Items)
{
	return CSCityGroundEnclosure_Fold(FMath::DivideAndRoundUp(FMath::Max(Items, 1u), 64u));
}

FRDGBufferRef CSCityGroundEnclosure_Words(FRDGBuilder& GraphBuilder, uint32 Count, const TCHAR* Name, bool bCopy = false)
{
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), FMath::Max(Count, 1u));
	if (bCopy) Desc.Usage |= EBufferUsageFlags::SourceCopy;
	return GraphBuilder.CreateBuffer(Desc, Name);
}

void CSCityGroundEnclosure_Clear(FRDGBuilder& GraphBuilder, FRDGBufferRef Buffer)
{
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Buffer), 0u);
}

// A box of the block (four words at Words, CSCityGroundEnclosure.usf's coding) in the world: none where its third word is 0.
FBox2D CSCityGroundEnclosure_Box(const uint32* Words, const FVector2D& Origin)
{
	if (Words[2] == 0u) return FBox2D(ForceInit);
	const FVector2D Min(GroundRoadOrderedToFloat(~Words[0]), GroundRoadOrderedToFloat(~Words[1]));
	const FVector2D Max(GroundRoadOrderedToFloat(Words[2]), GroundRoadOrderedToFloat(Words[3]));
	return FBox2D(Min + Origin, Max + Origin);
}
}

bool GroundEnclosedOn()
{
	return CVarCSCityGroundEnclosed.GetValueOnAnyThread() != 0;
}

uint32 GroundEnclosureBandSidesCpu(uint32 Bits)
{
	if ((Bits & GroundEnclosureBit::Ground) == 0u) return 0u;
	return ((Bits & GroundEnclosureBit::Left) == 0u ? GroundEnclosureBit::BandLeft : 0u) | ((Bits & GroundEnclosureBit::Right) == 0u ? GroundEnclosureBit::BandRight : 0u);
}

// ---------------------------------------------------------------------------------------------------------------------
// The GPU's.
// ---------------------------------------------------------------------------------------------------------------------

// An update's block on its way back: made and read on the render thread, landed on the game thread (TakeLanded).
struct FGroundEnclosureGpu::FRead
{
	uint64 Serial = 0;
	FVector2D Origin = FVector2D::ZeroVector;
	bool bFirst = false;
	TArray<uint32> Words;
	// 0 on its way, 1 read, 2 could not be read.
	std::atomic<int32> State { 0 };
	FRHIGPUBufferReadback* Readback = nullptr;

	~FRead()
	{
		if (!Readback) return;
		FRHIGPUBufferReadback* Doomed = Readback;
		ENQUEUE_RENDER_COMMAND(CSCityGroundEnclosureReadGone)([Doomed](FRHICommandListImmediate&) { delete Doomed; });
	}

	// Render thread: read, if it is back. Whether it is no longer on its way (bWait: always, the GPU idle by then; one not back is given up).
	bool Look(bool bWait)
	{
		if (State.load(std::memory_order_acquire) != 0) return true;
		// Its graph made none: it will never come.
		if (!Readback)
		{
			State.store(2, std::memory_order_release);
			return true;
		}
		for (int32 Round = 0; bWait && Round < 2000 && !Readback->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (!Readback->IsReady())
		{
			if (!bWait) return false;
			State.store(2, std::memory_order_release);
			return true;
		}
		const uint32 Bytes = GroundEnclosureBlockWords * uint32(sizeof(uint32));
		if (const void* Source = Readback->Lock(Bytes))
		{
			Words.SetNumUninitialized(int32(GroundEnclosureBlockWords));
			FMemory::Memcpy(Words.GetData(), Source, Bytes);
			Readback->Unlock();
			State.store(1, std::memory_order_release);
		}
		else State.store(2, std::memory_order_release);
		return true;
	}
};

FGroundEnclosureGpu::FGroundEnclosureGpu(float InBand)
	: Band(FMath::IsFinite(InBand) ? FMath::Clamp(InBand, 0.0f, GroundEnclosureBandMax) : 0.0f)
{
}

FGroundEnclosureGpu::~FGroundEnclosureGpu()
{
	if (!Bits.IsValid() && !Boxes.IsValid() && !Rims.IsValid()) return;
	// The pooled buffers go back on the render thread (this may be the render thread: the command runs at once).
	ENQUEUE_RENDER_COMMAND(CSCityGroundEnclosureGone)([InBits = MoveTemp(Bits), InBoxes = MoveTemp(Boxes), InRims = MoveTemp(Rims)](FRHICommandListImmediate&) mutable
	{
		InBits.SafeRelease();
		InBoxes.SafeRelease();
		InRims.SafeRelease();
	});
}

bool FGroundEnclosureGpu::Update(FRDGBuilder& GraphBuilder, const CSRoad::FRoadMapGpuData& Map)
{
	check(IsInRenderingThread());
	if (bRun && Map.Serial == Serial && Map.Origin == Origin) return false;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityGroundEnclosure_Update);
	RDG_EVENT_SCOPE(GraphBuilder, "CSCity.GroundEnclosure");
	// Another map than the last update's (or none yet): the bits kept say nothing of this one's.
	const bool bFirst = !bRun || (Map.Serial >> 32) != (Serial >> 32) || Map.Origin != Origin;
	// As SetRoadMapParameters binds it: no map, no roads (every bit 0).
	const bool bMap = Map.Roads.IsValid() && Map.Nodes.IsValid() && Map.GridOffsets.IsValid() && Map.GridItems.IsValid() && Map.RoadSlots > 0u;
	const uint32 NewSlots = bMap ? FMath::Min(Map.RoadSlots, GroundEnclosureMaxRims) : 0u;
	const uint32 OldSlots = bFirst ? 0u : Slots;
	const uint32 Halves = NewSlots * 2u;

	// The kept bits and boxes: grown to the slots (what they held kept, the rest zero), or cleared for another map.
	FRDGBufferRef BitsBuffer = Bits.IsValid() ? GraphBuilder.RegisterExternalBuffer(Bits, TEXT("CSCity.GroundEnclosureBits")) : nullptr;
	FRDGBufferRef BoxesBuffer = Boxes.IsValid() ? GraphBuilder.RegisterExternalBuffer(Boxes, TEXT("CSCity.GroundEnclosureBoxes")) : nullptr;
	if (!BitsBuffer || !BoxesBuffer || Capacity < NewSlots)
	{
		const uint32 Room = FMath::Max3(FMath::Max(NewSlots, 1u), Capacity * 2u, 256u);
		const FRDGBufferRef GrownBits = CSCityGroundEnclosure_Words(GraphBuilder, Room, TEXT("CSCity.GroundEnclosureBits"), true);
		FRDGBufferDesc BoxesDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), Room);
		BoxesDesc.Usage |= EBufferUsageFlags::SourceCopy;
		const FRDGBufferRef GrownBoxes = GraphBuilder.CreateBuffer(BoxesDesc, TEXT("CSCity.GroundEnclosureBoxes"));
		CSCityGroundEnclosure_Clear(GraphBuilder, GrownBits);
		CSCityGroundEnclosure_Clear(GraphBuilder, GrownBoxes);
		if (BitsBuffer && BoxesBuffer && Capacity > 0u && !bFirst)
		{
			AddCopyBufferPass(GraphBuilder, GrownBits, 0, BitsBuffer, 0, uint64(Capacity) * sizeof(uint32));
			AddCopyBufferPass(GraphBuilder, GrownBoxes, 0, BoxesBuffer, 0, uint64(Capacity) * sizeof(FVector4f));
		}
		Bits = GraphBuilder.ConvertToExternalBuffer(GrownBits);
		Boxes = GraphBuilder.ConvertToExternalBuffer(GrownBoxes);
		Capacity = Room;
		BitsBuffer = GrownBits;
		BoxesBuffer = GrownBoxes;
	}
	else if (bFirst)
	{
		CSCityGroundEnclosure_Clear(GraphBuilder, BitsBuffer);
		CSCityGroundEnclosure_Clear(GraphBuilder, BoxesBuffer);
	}

	// The passes' own (an element at least each): the labels and jumps both ways for the rounds, the turnings, the faces' turnings, the sides,
	// the rims' list (kept), the outsides' boxes and nests, the block (read back). What a pass only adds to is cleared first; with no
	// half-edges, what the last pass reads is.
	const FRDGBufferRef LabelA = CSCityGroundEnclosure_Words(GraphBuilder, Halves, TEXT("CSCity.GroundEnclosureLabelA"));
	const FRDGBufferRef LabelB = CSCityGroundEnclosure_Words(GraphBuilder, Halves, TEXT("CSCity.GroundEnclosureLabelB"));
	const FRDGBufferRef JumpA = CSCityGroundEnclosure_Words(GraphBuilder, Halves, TEXT("CSCity.GroundEnclosureJumpA"));
	const FRDGBufferRef JumpB = CSCityGroundEnclosure_Words(GraphBuilder, Halves, TEXT("CSCity.GroundEnclosureJumpB"));
	const FRDGBufferRef Term = CSCityGroundEnclosure_Words(GraphBuilder, Halves, TEXT("CSCity.GroundEnclosureTerm"));
	const FRDGBufferRef FaceTurn = CSCityGroundEnclosure_Words(GraphBuilder, Halves, TEXT("CSCity.GroundEnclosureFaceTurn"));
	const FRDGBufferRef Sides = CSCityGroundEnclosure_Words(GraphBuilder, NewSlots, TEXT("CSCity.GroundEnclosureSides"));
	const FRDGBufferRef RimList = CSCityGroundEnclosure_Words(GraphBuilder, 1u + NewSlots, TEXT("CSCity.GroundEnclosureRims"), true);
	const FRDGBufferRef FaceBox = CSCityGroundEnclosure_Words(GraphBuilder, 4u * Halves, TEXT("CSCity.GroundEnclosureFaceBox"));
	const FRDGBufferRef Nest = CSCityGroundEnclosure_Words(GraphBuilder, Halves, TEXT("CSCity.GroundEnclosureNest"));
	const FRDGBufferRef Block = CSCityGroundEnclosure_Words(GraphBuilder, GroundEnclosureBlockWords, TEXT("CSCity.GroundEnclosureBlock"), true);
	CSCityGroundEnclosure_Clear(GraphBuilder, FaceTurn);
	CSCityGroundEnclosure_Clear(GraphBuilder, RimList);
	CSCityGroundEnclosure_Clear(GraphBuilder, FaceBox);
	CSCityGroundEnclosure_Clear(GraphBuilder, Nest);
	CSCityGroundEnclosure_Clear(GraphBuilder, Block);
	if (Halves == 0u)
	{
		CSCityGroundEnclosure_Clear(GraphBuilder, LabelA);
		CSCityGroundEnclosure_Clear(GraphBuilder, Sides);
	}

	// The map bound once, copied into each pass's own parameters (a pass's are never another's).
	FCSRoadMapParameters RoadMap;
	CSRoad::SetRoadMapParameters(GraphBuilder, bMap ? &Map : nullptr, Map.Origin, RoadMap);
	const FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GMaxRHIFeatureLevel);
	const FIntVector ItemGroups = CSCityGroundEnclosure_Items(Halves);
	FRDGBufferRef Label = LabelA;
	if (Halves > 0u)
	{
		// 1: each half-edge's next and turning.
		{
			FCSCityGroundEnclosureEdgesCS::FParameters* P = GraphBuilder.AllocParameters<FCSCityGroundEnclosureEdgesCS::FParameters>();
			P->RoadMap = RoadMap;
			P->EnclosureSlots = NewSlots;
			P->EnclosureGroupsX = uint32(ItemGroups.X);
			P->EnclosureNodeSlots = Map.NodeSlots;
			P->EnclosureLabelOut = GraphBuilder.CreateUAV(LabelA);
			P->EnclosureJumpOut = GraphBuilder.CreateUAV(JumpA);
			P->EnclosureTermOut = GraphBuilder.CreateUAV(Term);
			P->EnclosureBlockOut = GraphBuilder.CreateUAV(Block);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCity.GroundEnclosure.Edges (%u half-edges)", Halves), TShaderMapRef<FCSCityGroundEnclosureEdgesCS>(ShaderMap), P, ItemGroups);
		}
		// 2: the jumps' rounds, each reading what the last wrote: after ceil(log2) of them each label is the least half-edge of its face.
		const uint32 Rounds = FMath::Max(1u, FMath::CeilLogTwo(Halves));
		FRDGBufferRef LabelIn = LabelA;
		FRDGBufferRef JumpIn = JumpA;
		FRDGBufferRef LabelOut = LabelB;
		FRDGBufferRef JumpOut = JumpB;
		for (uint32 Round = 0u; Round < Rounds; Round++)
		{
			FCSCityGroundEnclosureJumpCS::FParameters* P = GraphBuilder.AllocParameters<FCSCityGroundEnclosureJumpCS::FParameters>();
			P->EnclosureSlots = NewSlots;
			P->EnclosureGroupsX = uint32(ItemGroups.X);
			P->EnclosureLabelIn = GraphBuilder.CreateSRV(LabelIn);
			P->EnclosureJumpIn = GraphBuilder.CreateSRV(JumpIn);
			P->EnclosureLabelOut = GraphBuilder.CreateUAV(LabelOut);
			P->EnclosureJumpOut = GraphBuilder.CreateUAV(JumpOut);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCity.GroundEnclosure.Jump"), TShaderMapRef<FCSCityGroundEnclosureJumpCS>(ShaderMap), P, ItemGroups);
			Swap(LabelIn, LabelOut);
			Swap(JumpIn, JumpOut);
		}
		Label = LabelIn;
		// 3: each face's turning.
		{
			FCSCityGroundEnclosureTurnCS::FParameters* P = GraphBuilder.AllocParameters<FCSCityGroundEnclosureTurnCS::FParameters>();
			P->EnclosureSlots = NewSlots;
			P->EnclosureGroupsX = uint32(ItemGroups.X);
			P->EnclosureLabelIn = GraphBuilder.CreateSRV(Label);
			P->EnclosureTermIn = GraphBuilder.CreateSRV(Term);
			P->EnclosureFaceTurnOut = GraphBuilder.CreateUAV(FaceTurn);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCity.GroundEnclosure.Turn"), TShaderMapRef<FCSCityGroundEnclosureTurnCS>(ShaderMap), P, ItemGroups);
		}
		// 4: each road's sides, the rims, the outsides' boxes.
		{
			FCSCityGroundEnclosureRimCS::FParameters* P = GraphBuilder.AllocParameters<FCSCityGroundEnclosureRimCS::FParameters>();
			P->RoadMap = RoadMap;
			P->EnclosureSlots = NewSlots;
			P->EnclosureGroupsX = uint32(ItemGroups.X);
			P->EnclosureLabelIn = GraphBuilder.CreateSRV(Label);
			P->EnclosureFaceTurnIn = GraphBuilder.CreateSRV(FaceTurn);
			P->EnclosureSidesOut = GraphBuilder.CreateUAV(Sides);
			P->EnclosureRimsOut = GraphBuilder.CreateUAV(RimList);
			P->EnclosureFaceBoxOut = GraphBuilder.CreateUAV(FaceBox);
			P->EnclosureBlockOut = GraphBuilder.CreateUAV(Block);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCity.GroundEnclosure.Rim"), TShaderMapRef<FCSCityGroundEnclosureRimCS>(ShaderMap), P, ItemGroups);
		}
		// 5: each outside's nest, a group a half-edge.
		{
			const FIntVector NestGroups = CSCityGroundEnclosure_Fold(Halves);
			FCSCityGroundEnclosureNestCS::FParameters* P = GraphBuilder.AllocParameters<FCSCityGroundEnclosureNestCS::FParameters>();
			P->RoadMap = RoadMap;
			P->EnclosureSlots = NewSlots;
			P->EnclosureGroupsX = uint32(NestGroups.X);
			P->GroundEnclosureRims = GraphBuilder.CreateSRV(RimList);
			P->EnclosureLabelIn = GraphBuilder.CreateSRV(Label);
			P->EnclosureFaceTurnIn = GraphBuilder.CreateSRV(FaceTurn);
			P->EnclosureNestOut = GraphBuilder.CreateUAV(Nest);
			P->EnclosureBlockOut = GraphBuilder.CreateUAV(Block);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCity.GroundEnclosure.Nest"), TShaderMapRef<FCSCityGroundEnclosureNestCS>(ShaderMap), P, NestGroups);
		}
	}
	// 6: each road's bits (the slots of the last update too), the flips, the boxes.
	{
		const FIntVector FinalGroups = CSCityGroundEnclosure_Items(FMath::Max(Halves, OldSlots));
		FCSCityGroundEnclosureFinalCS::FParameters* P = GraphBuilder.AllocParameters<FCSCityGroundEnclosureFinalCS::FParameters>();
		P->RoadMap = RoadMap;
		P->EnclosureSlots = NewSlots;
		P->EnclosureGroupsX = uint32(FinalGroups.X);
		P->EnclosureOldSlots = OldSlots;
		P->EnclosureLabelIn = GraphBuilder.CreateSRV(Label);
		P->EnclosureSidesIn = GraphBuilder.CreateSRV(Sides);
		P->EnclosureNestIn = GraphBuilder.CreateSRV(Nest);
		P->EnclosureFaceBoxIn = GraphBuilder.CreateSRV(FaceBox);
		P->EnclosureBitsRW = GraphBuilder.CreateUAV(BitsBuffer);
		P->EnclosureBoxesRW = GraphBuilder.CreateUAV(BoxesBuffer);
		P->EnclosureBlockOut = GraphBuilder.CreateUAV(Block);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCity.GroundEnclosure.Final"), TShaderMapRef<FCSCityGroundEnclosureFinalCS>(ShaderMap), P, FinalGroups);
	}

	// The block on its way back to the game thread; the rims kept for the readers (this graph's after this, and the graphs after it).
	const TSharedRef<FRead, ESPMode::ThreadSafe> Read = MakeShared<FRead, ESPMode::ThreadSafe>();
	Read->Serial = Map.Serial;
	Read->Origin = Map.Origin;
	Read->bFirst = bFirst;
	Read->Readback = new FRHIGPUBufferReadback(TEXT("CSCity.GroundEnclosureBlockReadback"));
	AddEnqueueCopyPass(GraphBuilder, Read->Readback, Block, GroundEnclosureBlockWords * uint32(sizeof(uint32)));
	Rims = GraphBuilder.ConvertToExternalBuffer(RimList);
	GraphBuilder.SetBufferAccessFinal(BitsBuffer, ERHIAccess::SRVMask);
	GraphBuilder.SetBufferAccessFinal(RimList, ERHIAccess::SRVMask);
	{
		FScopeLock Lock(&ReadsLock);
		Reads.Add(Read);
		// Nobody has taken them for long: the oldest go, and the next one landed is told as a first (the flips of those gone are not known).
		if (Reads.Num() > CSCityGroundEnclosure_MaxReads)
		{
			Reads.RemoveAt(0, Reads.Num() - CSCityGroundEnclosure_MaxReads);
			bReadsLost = true;
		}
	}
	Slots = NewSlots;
	Serial = Map.Serial;
	Origin = Map.Origin;
	bRun = true;
	return true;
}

void FGroundEnclosureGpu::Enqueue(const TSharedPtr<const CSRoad::FRoadMapGpuData>& Map)
{
	check(IsInGameThread());
	if (!Map) return;
	// Counted till its command has run (its read in by then), so that HasPending and TakeLanded(true) know of it before the render thread does.
	Queued.fetch_add(1, std::memory_order_acq_rel);
	ENQUEUE_RENDER_COMMAND(CSCityGroundEnclosureUpdate)([Self = AsShared(), Map](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCity.GroundEnclosure"));
		Self->Update(GraphBuilder, *Map);
		GraphBuilder.Execute();
		Self->Queued.fetch_sub(1, std::memory_order_acq_rel);
	});
}

void FGroundEnclosureGpu::Look(bool bWait)
{
	TArray<TSharedRef<FRead, ESPMode::ThreadSafe>> Pending;
	{
		FScopeLock Lock(&ReadsLock);
		Pending = Reads;
	}
	for (const TSharedRef<FRead, ESPMode::ThreadSafe>& Read : Pending) if (!Read->Look(bWait)) break;
}

bool FGroundEnclosureGpu::HasPending() const
{
	// The count first: once it is down, the read it stood for is in Reads.
	if (Queued.load(std::memory_order_acquire) > 0) return true;
	FScopeLock Lock(&ReadsLock);
	return Reads.Num() > 0;
}

bool FGroundEnclosureGpu::LookLanded()
{
	check(IsInRenderingThread());
	Look(false);
	// An update whose command has not run: its read is not in yet.
	if (Queued.load(std::memory_order_acquire) > 0) return false;
	FScopeLock Lock(&ReadsLock);
	for (const TSharedRef<FRead, ESPMode::ThreadSafe>& Read : Reads) if (Read->State.load(std::memory_order_acquire) == 0) return false;
	return true;
}

TArray<FGroundEnclosureLanded> FGroundEnclosureGpu::TakeLanded(bool bWait)
{
	check(IsInGameThread());
	if (bWait && HasPending())
	{
		ENQUEUE_RENDER_COMMAND(CSCityGroundEnclosureWait)([Self = AsShared()](FRHICommandListImmediate& RHICmdList)
		{
			RHICmdList.SubmitAndBlockUntilGPUIdle();
			Self->Look(true);
		});
		UCSMesh::CountedBlockingFlush();
	}
	// What has come back, in order (one not back yet holds the rest behind it).
	TArray<TSharedRef<FRead, ESPMode::ThreadSafe>> Done;
	bool bLost = false;
	bool bMore = false;
	{
		FScopeLock Lock(&ReadsLock);
		int32 Count = 0;
		while (Count < Reads.Num() && Reads[Count]->State.load(std::memory_order_acquire) != 0) Count++;
		Done.Append(Reads.GetData(), Count);
		Reads.RemoveAt(0, Count);
		if (Count > 0 && bReadsLost)
		{
			bLost = true;
			bReadsLost = false;
		}
		bMore = Reads.Num() > 0;
	}
	if (bMore && !bLooking.exchange(true))
	{
		ENQUEUE_RENDER_COMMAND(CSCityGroundEnclosureLook)([Self = AsShared()](FRHICommandListImmediate&)
		{
			Self->Look(false);
			Self->bLooking.store(false);
		});
	}
	TArray<FGroundEnclosureLanded> Out;
	Out.Reserve(Done.Num());
	for (int32 I = 0; I < Done.Num(); I++)
	{
		const FRead& Read = *Done[I];
		FGroundEnclosureLanded& Landed = Out.AddDefaulted_GetRef();
		Landed.Serial = Read.Serial;
		Landed.bFirst = Read.bFirst || (I == 0 && bLost);
		Landed.bRead = Read.State.load(std::memory_order_acquire) == 1 && Read.Words.Num() == int32(GroundEnclosureBlockWords);
		if (!Landed.bRead) continue;
		const uint32* Words = Read.Words.GetData();
		for (int32 S = 0; S < GroundEnclosureStat::Num; S++) Landed.Stats[S] = Words[S];
		Landed.Flips = CSCityGroundEnclosure_Box(Words + GroundEnclosureBlockFlips, Read.Origin);
		Landed.Rimmed = CSCityGroundEnclosure_Box(Words + GroundEnclosureBlockRimmed, Read.Origin);
		Landed.Banded = CSCityGroundEnclosure_Box(Words + GroundEnclosureBlockBanded, Read.Origin);
		const uint32 Faces = FMath::Min(Words[GroundEnclosureBlockFaces], uint32(GroundEnclosureFacesMax));
		Landed.Faces.Reserve(int32(Faces));
		for (uint32 F = 0u; F < Faces; F++)
		{
			const FBox2D Box = CSCityGroundEnclosure_Box(Words + GroundEnclosureBlockFaceBoxes + 4u * F, Read.Origin);
			if (Box.bIsValid) Landed.Faces.Add(Box);
		}
		const uint32 Bands = FMath::Min(Words[GroundEnclosureBlockBandCount], uint32(GroundEnclosureBandsMax));
		Landed.Bands.Reserve(int32(Bands));
		for (uint32 B = 0u; B < Bands; B++)
		{
			const FBox2D Box = CSCityGroundEnclosure_Box(Words + GroundEnclosureBlockBandBoxes + 4u * B, Read.Origin);
			if (Box.bIsValid) Landed.Bands.Add(Box);
		}
	}
	return Out;
}

void SetGroundEnclosureParameters(FRDGBuilder& GraphBuilder, FGroundEnclosureGpu* Enclosure, const CSRoad::FRoadMapGpuData* Map, FCSCityGroundEnclosureParameters& Out)
{
	if (Enclosure && Map)
	{
		Enclosure->Update(GraphBuilder, *Map);
		if (Enclosure->GetBits().IsValid() && Enclosure->GetRims().IsValid())
		{
			Out.GroundEnclosureBits = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Enclosure->GetBits(), TEXT("CSCity.GroundEnclosureBits")));
			Out.GroundEnclosureRims = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Enclosure->GetRims(), TEXT("CSCity.GroundEnclosureRims")));
			Out.GroundEnclosureSlots = Enclosure->GetSlots();
			Out.GroundEnclosureOn = 1u;
			Out.GroundEnclosureBand = Enclosure->GetBand();
			return;
		}
	}
	// None: two zeros a buffer (no rims, no slot's bits), nothing on.
	Out.GroundEnclosureBits = GraphBuilder.CreateSRV(CSRoad::GpuDetail::Zeroed<uint32>(GraphBuilder, 2u, TEXT("CSCity.NoGroundEnclosureBits")));
	Out.GroundEnclosureRims = GraphBuilder.CreateSRV(CSRoad::GpuDetail::Zeroed<uint32>(GraphBuilder, 2u, TEXT("CSCity.NoGroundEnclosureRims")));
	Out.GroundEnclosureSlots = 0u;
	Out.GroundEnclosureOn = 0u;
	Out.GroundEnclosureBand = 0.0f;
}

FGroundEnclosureRead ReadGroundEnclosureForTest(const TSharedRef<FGroundEnclosureGpu, ESPMode::ThreadSafe>& Enclosure, const TSharedPtr<const CSRoad::FRoadMapGpuData>& Map)
{
	FGroundEnclosureRead Out;
	if (!Map) return Out;
	ENQUEUE_RENDER_COMMAND(CSCityGroundEnclosureReadForTest)([Enclosure, Map, &Out](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCity.GroundEnclosure.ReadForTest"));
		Enclosure->Update(GraphBuilder, *Map);
		if (!Enclosure->GetBits().IsValid() || !Enclosure->GetRims().IsValid())
		{
			GraphBuilder.Execute();
			return;
		}
		const uint32 Slots = Enclosure->GetSlots();
		const FRDGBufferRef Bits = GraphBuilder.RegisterExternalBuffer(Enclosure->GetBits());
		const FRDGBufferRef Rims = GraphBuilder.RegisterExternalBuffer(Enclosure->GetRims());
		// The bits' buffer holds 256 at least, the rims' 1 + the slots.
		FRHIGPUBufferReadback BitsBack(TEXT("CSCity.GroundEnclosureBitsReadback"));
		FRHIGPUBufferReadback RimsBack(TEXT("CSCity.GroundEnclosureRimsReadback"));
		const uint32 BitsBytes = FMath::Max(Slots, 1u) * uint32(sizeof(uint32));
		const uint32 RimsBytes = (1u + Slots) * uint32(sizeof(uint32));
		AddEnqueueCopyPass(GraphBuilder, &BitsBack, Bits, BitsBytes);
		AddEnqueueCopyPass(GraphBuilder, &RimsBack, Rims, RimsBytes);
		GraphBuilder.SetBufferAccessFinal(Bits, ERHIAccess::SRVMask);
		GraphBuilder.SetBufferAccessFinal(Rims, ERHIAccess::SRVMask);
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (FRHIGPUBufferReadback* Back : { &BitsBack, &RimsBack }) for (int32 Round = 0; Round < 1000 && !Back->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (BitsBack.IsReady())
		{
			if (const uint32* Words = static_cast<const uint32*>(BitsBack.Lock(BitsBytes)))
			{
				Out.Bits.Append(Words, int32(Slots));
				BitsBack.Unlock();
			}
		}
		if (RimsBack.IsReady())
		{
			if (const uint32* Words = static_cast<const uint32*>(RimsBack.Lock(RimsBytes)))
			{
				Out.Rims.Append(Words + 1, int32(FMath::Min(Words[0], Slots)));
				RimsBack.Unlock();
			}
		}
	});
	FlushRenderingCommands();
	return Out;
}

// ---------------------------------------------------------------------------------------------------------------------
// The CPU's twin: CSCityGroundEnclosure.usf's passes in order over a mirror, in floats.
// ---------------------------------------------------------------------------------------------------------------------

namespace
{
// As the shader's ENCLOSURE_* (its literals are floats).
constexpr float CSCityGroundEnclosure_Pi = 3.14159265358979f;
constexpr float CSCityGroundEnclosure_TwoPi = 6.28318530717959f;
constexpr float CSCityGroundEnclosure_TurnClamp = 12.5663706143592f;
constexpr float CSCityGroundEnclosure_NestOffset = 1.0f;
constexpr uint32 CSCityGroundEnclosure_Excluded = CSRoad::RoadMapFlag::Elevated | CSRoad::RoadMapFlag::Tunnel;

// HLSL's min and max (a NaN gives way to the other).
float CSCityGroundEnclosure_Min(float A, float B)
{
	if (A != A) return B;
	if (B != B) return A;
	return A < B ? A : B;
}

float CSCityGroundEnclosure_Max(float A, float B)
{
	if (A != A) return B;
	if (B != B) return A;
	return A > B ? A : B;
}

// EnclosureGround: valid, neither elevated nor a tunnel (a slot past the mirror's: not).
bool CSCityGroundEnclosure_Ground(const CSRoad::FRoadMapMirror& Mirror, uint32 Road)
{
	const uint32 Flags = Mirror.RoadFlags(Road);
	return (Flags & CSRoad::RoadMapFlag::Valid) != 0u && (Flags & CSCityGroundEnclosure_Excluded) == 0u;
}

// EnclosureWrap.
float CSCityGroundEnclosure_Wrap(float A)
{
	float W = A;
	if (W > CSCityGroundEnclosure_Pi) W -= CSCityGroundEnclosure_TwoPi;
	if (W > CSCityGroundEnclosure_Pi) W -= CSCityGroundEnclosure_TwoPi;
	if (W <= -CSCityGroundEnclosure_Pi) W += CSCityGroundEnclosure_TwoPi;
	if (W <= -CSCityGroundEnclosure_Pi) W += CSCityGroundEnclosure_TwoPi;
	return W;
}

// EnclosureWayOut.
float CSCityGroundEnclosure_WayOut(const CSRoad::FRoadMapCpuCurve& K, bool bEnd)
{
	FVector2f Out = bEnd ? FVector2f(K.C.X - K.D.X, K.C.Y - K.D.Y) : FVector2f(K.B.X - K.A.X, K.B.Y - K.A.Y);
	if (Out.X * Out.X + Out.Y * Out.Y < 1.0f) Out = bEnd ? FVector2f(K.A.X - K.D.X, K.A.Y - K.D.Y) : FVector2f(K.D.X - K.A.X, K.D.Y - K.A.Y);
	return FMath::Atan2(Out.Y, Out.X);
}

// EnclosureFind.
uint32 CSCityGroundEnclosure_Find(const CSRoad::FRoadMapMirror& Mirror, uint32 Node, uint32 Ref)
{
	if (Node >= Mirror.NodeSlots) return CSRoad::RoadMapNone;
	const uint32 Count = FMath::Min(Mirror.NodeRoadCount(Node), uint32(CSRoad::RoadMapNodeRoads));
	for (uint32 I = 0u; I < Count; I++) if (Mirror.NodeRoad(Node, I) == Ref) return I;
	return CSRoad::RoadMapNone;
}

// GroundEnclosureCrossings.
int32 CSCityGroundEnclosure_Crossings(const CSRoad::FRoadMapMirror& Mirror, uint32 Road, bool bReverse, const FVector2f& Q)
{
	const FVector4f* Record = CSRoad::RoadMapRecordCpu(Mirror, Road);
	if (!Record) return 0;
	const FVector4f& Box = Record[1];
	if (Q.Y < Box.Y || Q.Y > Box.W || Q.X > Box.Z) return 0;
	const CSRoad::FRoadMapCpuCurve K = CSRoad::RoadMapCurveCpu(Record, 0u);
	const uint32 Steps = CSRoad::RoadMapStepsCpu(K);
	int32 Sum = 0;
	FVector2f A(K.A.X, K.A.Y);
	for (uint32 S = 1u; S <= Steps; S++)
	{
		const FVector3f Point = CSRoad::RoadMapChordPointCpu(K, S, Steps);
		const FVector2f B(Point.X, Point.Y);
		Sum += GroundEnclosureCrossCpu(A, B, Q);
		A = B;
	}
	return bReverse ? -Sum : Sum;
}

bool CSCityGroundEnclosure_Finite(const FVector4f& Box)
{
	return CSRoad::RoadMapFiniteCpu(Box.X) && CSRoad::RoadMapFiniteCpu(Box.Y) && CSRoad::RoadMapFiniteCpu(Box.Z) && CSRoad::RoadMapFiniteCpu(Box.W);
}
}

int32 GroundEnclosureCrossCpu(const FVector2f& A, const FVector2f& B, const FVector2f& Q)
{
	const bool bUp = A.Y <= Q.Y && Q.Y < B.Y;
	const bool bDown = B.Y <= Q.Y && Q.Y < A.Y;
	if (!bUp && !bDown) return 0;
	const float Side = (B.X - A.X) * (Q.Y - A.Y) - (Q.X - A.X) * (B.Y - A.Y);
	if (bUp && Side > 0.0f) return 1;
	if (bDown && Side < 0.0f) return -1;
	return 0;
}

bool GroundEnclosureMeetsSquareCpu(const FVector2f& A, const FVector2f& B, float E)
{
	const bool bLow = CSCityGroundEnclosure_Max(A.X, B.X) < -E || CSCityGroundEnclosure_Max(A.Y, B.Y) < -E;
	const bool bHigh = CSCityGroundEnclosure_Min(A.X, B.X) > E || CSCityGroundEnclosure_Min(A.Y, B.Y) > E;
	if (bLow || bHigh) return false;
	const float Dx = B.X - A.X;
	const float Dy = B.Y - A.Y;
	uint32 Left = 0u;
	uint32 Right = 0u;
	for (uint32 C = 0u; C < 4u; C++)
	{
		const FVector2f P((C & 1u) != 0u ? E : -E, (C & 2u) != 0u ? E : -E);
		const float S = Dx * (P.Y - A.Y) - (P.X - A.X) * Dy;
		Left += S > 0.0f ? 1u : 0u;
		Right += S < 0.0f ? 1u : 0u;
	}
	return Left < 4u && Right < 4u;
}

void FGroundEnclosureCpu::Build(const CSRoad::FRoadMapMirror& Mirror)
{
	using namespace CSRoad;
	FMemory::Memzero(Stats, sizeof(Stats));
	const uint32 NumSlots = FMath::Min(Mirror.RoadSlots, GroundEnclosureMaxRims);
	const uint32 Halves = NumSlots * 2u;
	Bits.Reset();
	Bits.SetNumZeroed(int32(NumSlots));
	Rims.Reset();
	if (Halves == 0u) return;

	// 1: each half-edge's next and turning.
	TArray<uint32> Label;
	TArray<uint32> Jump;
	TArray<int32> Term;
	Label.SetNumUninitialized(int32(Halves));
	Jump.SetNumUninitialized(int32(Halves));
	Term.SetNumUninitialized(int32(Halves));
	for (uint32 H = 0u; H < Halves; H++)
	{
		Label[H] = H;
		const uint32 Road = H >> 1u;
		const bool bBack = (H & 1u) != 0u;
		if (!CSCityGroundEnclosure_Ground(Mirror, Road))
		{
			Jump[H] = H;
			Term[H] = 0;
			continue;
		}
		const FRoadMapCpuCurve K = RoadMapCurveCpu(RoadMapRecordCpu(Mirror, Road), 0u);
		const uint32 From = Mirror.RoadNode(Road, bBack);
		const uint32 To = Mirror.RoadNode(Road, !bBack);
		const uint32 Mine = CSCityGroundEnclosure_Find(Mirror, From, Road | (bBack ? RoadMapNodeEnd : 0u));
		const uint32 Twin = CSCityGroundEnclosure_Find(Mirror, To, Road | (bBack ? 0u : RoadMapNodeEnd));
		const float Leave = Mine != RoadMapNone ? Mirror.NodeWay(From, Mine) : CSCityGroundEnclosure_WayOut(K, bBack);
		const float Arrive = Twin != RoadMapNone ? Mirror.NodeWay(To, Twin) : CSCityGroundEnclosure_WayOut(K, !bBack);
		uint32 Next = H ^ 1u;
		float Corner = -CSCityGroundEnclosure_Pi;
		if (Twin == RoadMapNone) Stats[GroundEnclosureStat::Unlisted]++;
		else
		{
			const uint32 Count = FMath::Min(Mirror.NodeRoadCount(To), uint32(RoadMapNodeRoads));
			for (uint32 Step = 1u; Step < Count; Step++)
			{
				const uint32 J = (Twin + Count - Step) % Count;
				const uint32 Ref = Mirror.NodeRoad(To, J);
				const uint32 Other = Ref & ~RoadMapNodeEnd;
				const bool bEnds = (Ref & RoadMapNodeEnd) != 0u;
				if (Other >= NumSlots || !CSCityGroundEnclosure_Ground(Mirror, Other) || Mirror.RoadNode(Other, bEnds) != To) continue;
				Next = Other * 2u + (bEnds ? 1u : 0u);
				float Alpha = Arrive - Mirror.NodeWay(To, J);
				if (J > Twin || Alpha < 0.0f) Alpha += CSCityGroundEnclosure_TwoPi;
				Corner = CSCityGroundEnclosure_Pi - Alpha;
				break;
			}
		}
		const uint32 Steps = RoadMapStepsCpu(K);
		float Turn = 0.0f;
		float Way = Leave;
		FVector2f P0 = bBack ? FVector2f(K.D.X, K.D.Y) : FVector2f(K.A.X, K.A.Y);
		for (uint32 S = 1u; S <= Steps; S++)
		{
			const FVector3f Point = RoadMapChordPointCpu(K, bBack ? Steps - S : S, Steps);
			const FVector2f P1(Point.X, Point.Y);
			const FVector2f D = P1 - P0;
			P0 = P1;
			if (D.X * D.X + D.Y * D.Y < 1.0e-4f) continue;
			const float Chord = FMath::Atan2(D.Y, D.X);
			Turn += CSCityGroundEnclosure_Wrap(Chord - Way);
			Way = Chord;
		}
		Turn += CSCityGroundEnclosure_Wrap(Arrive + CSCityGroundEnclosure_Pi - Way);
		Turn += Corner;
		int32 Units = 0;
		if (RoadMapFiniteCpu(Turn)) Units = int32(FMath::RoundHalfToEven(FMath::Clamp(Turn, -CSCityGroundEnclosure_TurnClamp, CSCityGroundEnclosure_TurnClamp) * GroundEnclosureTurnUnits));
		else Stats[GroundEnclosureStat::NotFinite]++;
		Jump[H] = Next;
		Term[H] = Units;
	}

	// 2: the jumps' rounds, as many as the GPU's.
	{
		const uint32 Rounds = FMath::Max(1u, FMath::CeilLogTwo(Halves));
		TArray<uint32> LabelOut;
		TArray<uint32> JumpOut;
		LabelOut.SetNumUninitialized(int32(Halves));
		JumpOut.SetNumUninitialized(int32(Halves));
		for (uint32 Round = 0u; Round < Rounds; Round++)
		{
			for (uint32 H = 0u; H < Halves; H++)
			{
				const uint32 To = FMath::Min(Jump[H], Halves - 1u);
				LabelOut[H] = FMath::Min(Label[H], Label[To]);
				JumpOut[H] = Jump[To];
			}
			Swap(Label, LabelOut);
			Swap(Jump, JumpOut);
		}
	}

	// 3: each face's turning (wrapping as the GPU's integers do).
	TArray<uint32> FaceTurn;
	FaceTurn.SetNumZeroed(int32(Halves));
	for (uint32 H = 0u; H < Halves; H++) if (Term[H] != 0) FaceTurn[FMath::Min(Label[H], Halves - 1u)] += uint32(Term[H]);
	auto TurnOf = [&FaceTurn](uint32 H) { return int32(FaceTurn[H]); };

	// 4: each road's sides, the rims (in slot order), the faces counted.
	for (uint32 T = 0u; T < Halves; T++)
	{
		if (!CSCityGroundEnclosure_Ground(Mirror, T >> 1u) || Label[T] != T) continue;
		const int32 Turn = TurnOf(T);
		Stats[Turn > 0 ? GroundEnclosureStat::Bounded : GroundEnclosureStat::Outsides]++;
		const uint32 Size = Turn < 0 ? 0u - uint32(Turn) : uint32(Turn);
		if (Size + uint32(GroundEnclosureTurnQuarter) < uint32(GroundEnclosureTurnFull) || Size > uint32(GroundEnclosureTurnFull + GroundEnclosureTurnQuarter)) Stats[GroundEnclosureStat::Odd]++;
	}
	TArray<uint32> Sides;
	Sides.SetNumZeroed(int32(NumSlots));
	TSet<uint32> RimmedOutsides;
	for (uint32 T = 0u; T < NumSlots; T++)
	{
		if (!CSCityGroundEnclosure_Ground(Mirror, T)) continue;
		const uint32 RightFace = FMath::Min(Label[T * 2u], Halves - 1u);
		const uint32 LeftFace = FMath::Min(Label[T * 2u + 1u], Halves - 1u);
		const bool bRight = TurnOf(RightFace) > 0;
		const bool bLeft = TurnOf(LeftFace) > 0;
		uint32 Side = GroundEnclosureBit::Ground | (bLeft ? GroundEnclosureBit::Left : 0u) | (bRight ? GroundEnclosureBit::Right : 0u);
		if (bLeft != bRight)
		{
			Side |= GroundEnclosureBit::Rim | (bLeft ? GroundEnclosureBit::RimLeft : 0u);
			Rims.Add(T | (bLeft ? GroundEnclosureReversed : 0u));
			Stats[GroundEnclosureStat::Rims]++;
			if (CSCityGroundEnclosure_Finite(RoadMapRecordCpu(Mirror, T)[1])) RimmedOutsides.Add(bLeft ? RightFace : LeftFace);
		}
		Sides[T] = Side;
	}
	if (RimmedOutsides.Num() > GroundEnclosureFacesMax) Stats[GroundEnclosureStat::FacesPast] = uint32(RimmedOutsides.Num() - GroundEnclosureFacesMax);

	// 5: each outside's nest, the winding round a point just left of its least half-edge's first chord.
	TArray<int32> Nest;
	Nest.SetNumZeroed(int32(Halves));
	for (uint32 H = 0u; H < Halves; H++)
	{
		const uint32 Road = H >> 1u;
		if (!CSCityGroundEnclosure_Ground(Mirror, Road) || Label[H] != H || TurnOf(H) > 0) continue;
		const bool bBack = (H & 1u) != 0u;
		const FRoadMapCpuCurve K = RoadMapCurveCpu(RoadMapRecordCpu(Mirror, Road), 0u);
		const uint32 Steps = RoadMapStepsCpu(K);
		const FVector2f P0 = bBack ? FVector2f(K.D.X, K.D.Y) : FVector2f(K.A.X, K.A.Y);
		const FVector3f First = RoadMapChordPointCpu(K, bBack ? Steps - 1u : 1u, Steps);
		const FVector2f P1(First.X, First.Y);
		const FVector2f D = P1 - P0;
		const float Length = FMath::Sqrt(D.X * D.X + D.Y * D.Y);
		const FVector2f Side = Length > 1.0e-3f ? FVector2f(-D.Y / Length, D.X / Length) : FVector2f(1.0f, 0.0f);
		const FVector2f Q((P0.X + P1.X) * 0.5f + Side.X * CSCityGroundEnclosure_NestOffset, (P0.Y + P1.Y) * 0.5f + Side.Y * CSCityGroundEnclosure_NestOffset);
		Nest[H] = WindingAt(Mirror, Q);
		if (Nest[H] >= 1) Stats[GroundEnclosureStat::Nested]++;
	}

	// 6: each road's bits, then which of its sides grow a band.
	int32 BandBoxes = 0;
	for (uint32 T = 0u; T < NumSlots; T++)
	{
		const uint32 Side = Sides[T];
		if ((Side & GroundEnclosureBit::Ground) == 0u) continue;
		const uint32 RightFace = FMath::Min(Label[T * 2u], Halves - 1u);
		const uint32 LeftFace = FMath::Min(Label[T * 2u + 1u], Halves - 1u);
		const bool bLeft = (Side & GroundEnclosureBit::Left) != 0u || Nest[LeftFace] >= 1;
		const bool bRight = (Side & GroundEnclosureBit::Right) != 0u || Nest[RightFace] >= 1;
		uint32 New = (Side & ~(GroundEnclosureBit::Left | GroundEnclosureBit::Right)) | (bLeft ? GroundEnclosureBit::Left : 0u) | (bRight ? GroundEnclosureBit::Right : 0u);
		New |= GroundEnclosureBandSidesCpu(New);
		Bits[T] = New;
		if ((New & (GroundEnclosureBit::BandLeft | GroundEnclosureBit::BandRight)) == 0u) continue;
		Stats[GroundEnclosureStat::Bands]++;
		if (CSCityGroundEnclosure_Finite(RoadMapRecordCpu(Mirror, T)[1]) && BandBoxes++ >= GroundEnclosureBandsMax) Stats[GroundEnclosureStat::BandsPast]++;
	}
}

int32 FGroundEnclosureCpu::WindingAt(const CSRoad::FRoadMapMirror& Mirror, const FVector2f& Q) const
{
	int32 Sum = 0;
	const int32 Count = FMath::Min(Rims.Num(), int32(GroundEnclosureMaxRims));
	for (int32 I = 0; I < Count; I++) Sum += CSCityGroundEnclosure_Crossings(Mirror, Rims[I] & ~GroundEnclosureReversed, (Rims[I] & GroundEnclosureReversed) != 0u, Q);
	return Sum;
}

float FGroundEnclosureCpu::BandWidth() const
{
	return Band > 0.0f ? FMath::Min(Band, GroundEnclosureBandMax) : 0.0f;
}

bool FGroundEnclosureCpu::Bands(uint32 Road) const
{
	if (BandWidth() <= 0.0f || Road >= uint32(Bits.Num())) return false;
	return (Bits[int32(Road)] & (GroundEnclosureBit::BandLeft | GroundEnclosureBit::BandRight)) != 0u;
}

uint32 FGroundEnclosureCpu::CodeOfBorder(uint32 Road, uint32 Border) const
{
	if (Road >= uint32(Bits.Num()) || Border >= 32u) return 0u;
	const uint32 Side = (GroundEnclosureBorderRight >> Border) & 1u;
	const uint32 Value = Bits[int32(Road)];
	const uint32 BandBit = BandWidth() > 0.0f ? (Value >> (5u + Side)) & 1u : 0u;
	// With a band, which way is out along the edge's pieces (GroundEnclosureCode::OutLeft: a strip's right curve, GroundEnclosureBorderOutLeft).
	const uint32 OutLeft = BandBit & ((GroundEnclosureBorderOutLeft >> Border) & 1u);
	return ((Value >> Side) & 1u) | (BandBit << 1u) | (OutLeft << 3u);
}
}

#if defined(_MSC_VER) || defined(__clang__)
#pragma float_control(pop)
#endif
