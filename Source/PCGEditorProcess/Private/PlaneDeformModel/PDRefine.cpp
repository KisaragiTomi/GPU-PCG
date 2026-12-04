#include "PlaneDeformModel/PDRefine.h"

#include "GlobalShader.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "ShaderParameterStruct.h"

namespace PlaneDeformModel
{
	BEGIN_SHADER_PARAMETER_STRUCT(FRefineParameters, )
		SHADER_PARAMETER(uint32, Rocks)
		SHADER_PARAMETER(uint32, Slots)
		SHADER_PARAMETER(uint32, TargetTotal)
		SHADER_PARAMETER(int32, MinGain)
		SHADER_PARAMETER(uint32, UpdateCount)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, Status)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, CoverOffset)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, CoverCount)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, Pool)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, Area)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Totals)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Current)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TargetCount)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TargetOwner)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, Gains)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, BestGain)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Choice)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, ClaimGain)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, ClaimRank)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Counters)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, Checked)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Pending)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, CheckedOut)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int4>, Updates)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int4>, UpdateRecords)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, StatusOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, CoverOffsetOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, CoverCountOut)
	END_SHADER_PARAMETER_STRUCT()

#define PD_REFINE_SHADER(Name, Entry) \
	class Name : public FGlobalShader \
	{ \
		DECLARE_GLOBAL_SHADER(Name); \
		SHADER_USE_PARAMETER_STRUCT(Name, FGlobalShader); \
		using FParameters = FRefineParameters; \
		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& P) { return IsFeatureLevelSupported(P.Platform, ERHIFeatureLevel::SM6); } \
	}; \
	IMPLEMENT_GLOBAL_SHADER(Name, "/Plugin/PCGPlugins/Shaders/Private/PlaneDeformModel/PDRefine.usf", Entry, SF_Compute);

	PD_REFINE_SHADER(FPDRefineTotalsCS, "TotalsCS")
	PD_REFINE_SHADER(FPDRefineClearCS, "ClearCS")
	PD_REFINE_SHADER(FPDRefineCountCS, "CountCS")
	PD_REFINE_SHADER(FPDRefineCoveredCS, "CoveredCS")
	PD_REFINE_SHADER(FPDRefineGainsCS, "GainsCS")
	PD_REFINE_SHADER(FPDRefineBestCS, "BestCS")
	PD_REFINE_SHADER(FPDRefineClaimGainCS, "ClaimGainCS")
	PD_REFINE_SHADER(FPDRefineClaimRankCS, "ClaimRankCS")
	PD_REFINE_SHADER(FPDRefineCommitCS, "CommitCS")
	PD_REFINE_SHADER(FPDRefineGatherCS, "GatherCS")
	PD_REFINE_SHADER(FPDRefineScatterCS, "ScatterCS")
	PD_REFINE_SHADER(FPDRefineMarkCS, "MarkCS")
	PD_REFINE_SHADER(FPDRefineResetCS, "ResetCS")
	PD_REFINE_SHADER(FPDRefineCollectCS, "CollectCS")
#undef PD_REFINE_SHADER

	namespace
	{
		template<typename TShader>
		void AddPass(FRDGBuilder& Graph, const TCHAR* Name, const FRefineParameters& Base, uint32 Groups)
		{
			if (!Groups) return;
			TShaderMapRef<TShader> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FRefineParameters* P = Graph.AllocParameters<FRefineParameters>();
			*P = Base;
			FComputeShaderUtils::AddPass(Graph, RDG_EVENT_NAME("PlaneDeformModel.Refine%s", Name), ERDGPassFlags::Compute, Shader, P, FIntVector(int32(Groups), 1, 1));
		}

		template<typename T>
		TRefCountPtr<FRDGPooledBuffer> Upload(FRDGBuilder& Graph, const TCHAR* Name, TConstArrayView<T> Data)
		{
			TArray<T> Copy(Data.GetData(), Data.Num());
			if (Copy.IsEmpty()) Copy.Add(T(0));
			return Graph.ConvertToExternalBuffer(CreateStructuredBuffer(Graph, Name, Copy));
		}

		TRefCountPtr<FRDGPooledBuffer> Work(FRDGBuilder& Graph, const TCHAR* Name, uint32 Count)
		{
			return Graph.ConvertToExternalBuffer(Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, FMath::Max(Count, 1u)), Name));
		}

		FRefineParameters Parameters(FRDGBuilder& Graph, const FRefineBuffers& B, int32 MinGain)
		{
			FRefineParameters P;
			P.Rocks = B.Rocks;
			P.Slots = B.Slots;
			P.TargetTotal = B.Targets;
			P.MinGain = MinGain;
			P.UpdateCount = 0;
			auto Srv = [&Graph](const TRefCountPtr<FRDGPooledBuffer>& Buffer) { return Graph.CreateSRV(Graph.RegisterExternalBuffer(Buffer)); };
			auto Uav = [&Graph](const TRefCountPtr<FRDGPooledBuffer>& Buffer) { return Graph.CreateUAV(Graph.RegisterExternalBuffer(Buffer)); };
			P.Status = Srv(B.Status);
			P.CoverOffset = Srv(B.CoverOffset);
			P.CoverCount = Srv(B.CoverCount);
			P.Pool = Srv(B.Pool);
			P.Area = Srv(B.Area);
			P.Totals = Uav(B.Totals);
			P.Current = Uav(B.Current);
			P.TargetCount = Uav(B.TargetCount);
			P.TargetOwner = Uav(B.TargetOwner);
			P.Gains = Uav(B.Gains);
			P.BestGain = Uav(B.BestGain);
			P.Choice = Uav(B.Choice);
			P.ClaimGain = Uav(B.ClaimGain);
			P.ClaimRank = Uav(B.ClaimRank);
			P.Counters = Uav(B.Counters);
			P.Checked = Srv(B.Checked);
			P.Pending = Uav(B.Pending);
			return P;
		}
	}

	void FRefineBuffers::Create(FRDGBuilder& Graph, TConstArrayView<int32> InStatus, TConstArrayView<uint32> InChecked, TConstArrayView<uint32> InArea)
	{
		check(InStatus.Num() == int32(Rocks*Slots) && InChecked.Num() == InStatus.Num());
		Checked = Upload(Graph, TEXT("PD.Refine.Checked"), InChecked);
		TArray<uint32> Zeros;
		Zeros.SetNumZeroed(FMath::Max(int32(Rocks*Slots), 1));
		Status = Upload(Graph, TEXT("PD.Refine.Status"), InStatus);
		CoverOffset = Upload(Graph, TEXT("PD.Refine.CoverOffset"), TConstArrayView<uint32>(Zeros));
		CoverCount = Upload(Graph, TEXT("PD.Refine.CoverCount"), TConstArrayView<uint32>(Zeros));
		Area = Upload(Graph, TEXT("PD.Refine.Area"), InArea);
		Current = Upload(Graph, TEXT("PD.Refine.Current"), TConstArrayView<uint32>(Zeros.GetData(), FMath::Max(int32(Rocks), 1)));
		Totals = Work(Graph, TEXT("PD.Refine.Totals"), Rocks*Slots);
		Gains = Work(Graph, TEXT("PD.Refine.Gains"), Rocks*Slots);
		TargetCount = Work(Graph, TEXT("PD.Refine.TargetCount"), Targets);
		TargetOwner = Work(Graph, TEXT("PD.Refine.TargetOwner"), Targets);
		ClaimGain = Work(Graph, TEXT("PD.Refine.ClaimGain"), Targets);
		ClaimRank = Work(Graph, TEXT("PD.Refine.ClaimRank"), Targets);
		BestGain = Work(Graph, TEXT("PD.Refine.BestGain"), Rocks);
		Choice = Work(Graph, TEXT("PD.Refine.Choice"), Rocks);
		Counters = Work(Graph, TEXT("PD.Refine.Counters"), 4);
		Pending = Work(Graph, TEXT("PD.Refine.Pending"), Rocks);
	}

	FRDGBufferRef FRefineBuffers::PreparePool(FRDGBuilder& Graph, uint32 Used, uint32 Capacity)
	{
		FRDGBufferRef Buffer;
		if (!Pool || PoolCapacity < Capacity)
		{
			PoolCapacity = FMath::Max(Capacity, 1u);
			Buffer = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, PoolCapacity), TEXT("PD.Refine.Pool"));
			if (Pool && Used) AddCopyBufferPass(Graph, Buffer, 0, Graph.RegisterExternalBuffer(Pool), 0, uint64(Used)*4);
			Pool = Graph.ConvertToExternalBuffer(Buffer);
		}
		else Buffer = Graph.RegisterExternalBuffer(Pool);
		Cursor = Upload(Graph, TEXT("PD.Refine.Cursor"), TConstArrayView<uint32>(&Used, 1));
		return Buffer;
	}

	void FRefineBuffers::SetCurrent(FRDGBuilder& Graph, TConstArrayView<uint32> InCurrent)
	{
		check(InCurrent.Num() == int32(Rocks));
		Current = Upload(Graph, TEXT("PD.Refine.Current"), InCurrent);
	}

	void FRefineBuffers::AddUpdates(FRDGBuilder& Graph, TConstArrayView<FIntVector4> Updates)
	{
		if (Updates.IsEmpty()) return;
		RDG_EVENT_SCOPE(Graph, "PlaneDeformModel.RefineUpdates");
		FRefineParameters Gather = Parameters(Graph, *this, 0);
		Gather.UpdateCount = uint32(Updates.Num());
		Gather.Updates = Graph.CreateSRV(CreateStructuredBuffer(Graph, TEXT("PD.Refine.Updates"), TArray<FIntVector4>(Updates.GetData(), Updates.Num())));
		Gather.UpdateRecords = Graph.CreateUAV(Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(16, Updates.Num()), TEXT("PD.Refine.UpdateRecords")));
		const uint32 Groups = FMath::DivideAndRoundUp(uint32(Updates.Num()), 64u);
		AddPass<FPDRefineGatherCS>(Graph, TEXT("Gather"), Gather, Groups);
		// The scatter writes the tables the gather read, so it binds them as outputs only.
		FRefineParameters Scatter = Gather;
		Scatter.Status = nullptr;
		Scatter.CoverOffset = nullptr;
		Scatter.CoverCount = nullptr;
		Scatter.Checked = nullptr;
		Scatter.StatusOut = Graph.CreateUAV(Graph.RegisterExternalBuffer(Status));
		Scatter.CoverOffsetOut = Graph.CreateUAV(Graph.RegisterExternalBuffer(CoverOffset));
		Scatter.CoverCountOut = Graph.CreateUAV(Graph.RegisterExternalBuffer(CoverCount));
		Scatter.CheckedOut = Graph.CreateUAV(Graph.RegisterExternalBuffer(Checked));
		AddPass<FPDRefineScatterCS>(Graph, TEXT("Scatter"), Scatter, Groups);
	}

	void FRefineBuffers::AddMarks(FRDGBuilder& Graph, TConstArrayView<FIntVector4> Marks)
	{
		if (Marks.IsEmpty()) return;
		FRefineParameters P = Parameters(Graph, *this, 0);
		P.UpdateCount = uint32(Marks.Num());
		P.Updates = Graph.CreateSRV(CreateStructuredBuffer(Graph, TEXT("PD.Refine.Marks"), TArray<FIntVector4>(Marks.GetData(), Marks.Num())));
		P.Status = nullptr;
		P.Checked = nullptr;
		P.StatusOut = Graph.CreateUAV(Graph.RegisterExternalBuffer(Status));
		P.CheckedOut = Graph.CreateUAV(Graph.RegisterExternalBuffer(Checked));
		AddPass<FPDRefineMarkCS>(Graph, TEXT("Mark"), P, FMath::DivideAndRoundUp(uint32(Marks.Num()), 64u));
	}

	void FRefineBuffers::AddTotals(FRDGBuilder& Graph)
	{
		AddPass<FPDRefineTotalsCS>(Graph, TEXT("Totals"), Parameters(Graph, *this, 0), FMath::DivideAndRoundUp(Rocks*Slots, 64u));
	}

	void AddRefineStep(FRDGBuilder& Graph, FRefineBuffers& B, int32 MinGain, bool bRecount)
	{
		RDG_EVENT_SCOPE(Graph, "PlaneDeformModel.RefineStep");
		const FRefineParameters P = Parameters(Graph, B, MinGain);
		const uint32 RockGroups = FMath::DivideAndRoundUp(B.Rocks, 64u), TargetGroups = FMath::DivideAndRoundUp(FMath::Max(B.Targets, 4u), 64u);
		if (bRecount)
		{
			AddPass<FPDRefineClearCS>(Graph, TEXT("Clear"), P, TargetGroups);
			AddPass<FPDRefineCountCS>(Graph, TEXT("Count"), P, RockGroups);
			AddPass<FPDRefineCoveredCS>(Graph, TEXT("Covered"), P, TargetGroups);
			AddPass<FPDRefineGainsCS>(Graph, TEXT("Gains"), P, FMath::DivideAndRoundUp(B.Rocks*B.Slots, 64u));
		}
		else AddPass<FPDRefineResetCS>(Graph, TEXT("Reset"), P, 1);
		AddPass<FPDRefineBestCS>(Graph, TEXT("Best"), P, B.Rocks);
		AddPass<FPDRefineCollectCS>(Graph, TEXT("Collect"), P, RockGroups);
		AddPass<FPDRefineClaimGainCS>(Graph, TEXT("ClaimGain"), P, RockGroups);
		AddPass<FPDRefineClaimRankCS>(Graph, TEXT("ClaimRank"), P, RockGroups);
		AddPass<FPDRefineCommitCS>(Graph, TEXT("Commit"), P, RockGroups);
	}
}
