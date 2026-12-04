#include "CSPlaneDeformInternal.h"
#include "GlobalShader.h"
#include "ShaderParameterStruct.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "ScreenPass.h"
#include "RenderingThread.h"
#include "LandscapeEditLayerMergeRenderContext.h"
#include "LandscapeEditResourcesSubsystem.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Misc/ScopeLock.h"
#include "Containers/Ticker.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

namespace CSPlaneDeform
{
namespace
{
FCriticalSection MemoryLock;
uint64 MemoryUsed=0, GenerationUsed=0, MemoryPeak=0;
TArray<TSharedPtr<FGpuJob,ESPMode::ThreadSafe>> Retired;
uint64 RoundedBytes(uint64 Bytes) { return Align(FMath::Max(1ull,Bytes),65536ull); }
struct FRetirementTicker
{
	FTSTicker::FDelegateHandle Handle;
	FRetirementTicker() { Handle=FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([](float) { PollRetiredJobs(); return true; })); }
	~FRetirementTicker() { FTSTicker::RemoveTicker(Handle); }
};
}
uint64 ReservedGpuBytes() { FScopeLock Lock(&MemoryLock); return MemoryUsed; }
uint64 PeakGpuBytes() { FScopeLock Lock(&MemoryLock); return MemoryPeak; }

void RetireJob(TSharedPtr<FGpuJob,ESPMode::ThreadSafe> Job)
{
	if (!Job || !Job->ReservedBytes) return;
	ENQUEUE_RENDER_COMMAND(PDRetire)([Job](FRHICommandListImmediate& RHICmdList)
	{
		Job->RetirementFence=RHICreateGPUFence(TEXT("PlaneDeform.Retire"));
		RHICmdList.WriteGPUFence(Job->RetirementFence);
		Retired.Add(Job);
	});
}
void PollRetiredJobs()
{
	ENQUEUE_RENDER_COMMAND(PDReclaim)([](FRHICommandListImmediate& RHICmdList)
	{
		for (int32 J=Retired.Num()-1;J>=0;--J)
		{
			auto& Job=Retired[J];
			if (!Job->RetirementFence->Poll()) continue;
			if (!Job->ReleasedFrame)
			{
				Job->Buffers.Reset(); Job->Readback.Reset(); Job->MergeOutput.SafeRelease(); Job->ReleasedFrame=GFrameNumberRenderThread+1;
			}
			// Keep the reservation across RHI's deferred deletion frames, as well as GPU completion.
			if (GFrameNumberRenderThread+1<Job->ReleasedFrame+8) continue;
			{ FScopeLock Lock(&MemoryLock); MemoryUsed-=Job->ReservedBytes; if (!Job->Input->bMerge) GenerationUsed-=Job->ReservedBytes; }
			Job->ReservedBytes=0; Retired.RemoveAtSwap(J);
		}
	});
}
class FKernel : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FKernel);
	SHADER_USE_PARAMETER_STRUCT(FKernel, FGlobalShader);
public:
	class FStage : SHADER_PERMUTATION_INT("PD_STAGE", 16);
	using FPermutationDomain = TShaderPermutationDomain<FStage>;
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(FIntVector4, Counts)
		SHADER_PARAMETER(FIntVector4, Work)
		SHADER_PARAMETER(FIntVector4, Raster)
		SHADER_PARAMETER(FVector4f, Region)
		SHADER_PARAMETER(FVector4f, Limits)
		SHADER_PARAMETER(FVector3f, GridOrigin)
		SHADER_PARAMETER(FVector3f, GridX)
		SHADER_PARAMETER(FVector3f, GridY)
		SHADER_PARAMETER(FVector2f, LandscapeZ)
		SHADER_PARAMETER(float, Alpha)
		SHADER_PARAMETER(uint32, MergeMode)
		SHADER_PARAMETER(FIntPoint, HeightOffset)
		SHADER_PARAMETER(uint32, FlowMode)
		SHADER_PARAMETER(FVector4f, FlowSettings)
		SHADER_PARAMETER(float, FlowWeight)
		SHADER_PARAMETER(float, TeacherHorizontalLimit)
		SHADER_PARAMETER(uint32, TeacherBatchPass)
		SHADER_PARAMETER(FVector4f, ReductionSettings)
		SHADER_PARAMETER(FVector4f, SmoothingSettings)
		SHADER_PARAMETER(FIntVector4, PostPhase)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, PostData)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, WorldOpenings)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, OpeningSource)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, PostCoverage)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, RockFlow)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, FlowNormals)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, FlowSmooth)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, FaceFlow)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, FaceInfo)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, TargetFlow)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<PDNode>, Nodes)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<PDAsset>, Assets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Triangles)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Samples)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Reference)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Terrain)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Points)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Directions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<PDPose>, Poses)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<PDPose>, Existing)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, State)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, Metrics)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, Scores)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, Reduction)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, Decision)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, MergeTerrain)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Masks)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Covered)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Nearest)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Owner)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, Layer)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, Composed)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, HeightInput)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, HeightOutput)
	END_SHADER_PARAMETER_STRUCT()
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& P) { return IsFeatureLevelSupported(P.Platform, ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FKernel, "/Plugin/PCGPlugins/Shaders/Private/CSPlaneDeform.usf", "MainCS", SF_Compute);

static void Dispatch(FRDGBuilder& Graph, const FKernel::FParameters& Base, int32 Stage, int32 Groups)
{
	if (Groups <= 0) return;
	FKernel::FPermutationDomain Permutation;
	Permutation.Set<FKernel::FStage>(Stage);
	TShaderMapRef<FKernel> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel), Permutation);
	auto* P = Graph.AllocParameters<FKernel::FParameters>();
	*P = Base;
	FComputeShaderUtils::AddPass(Graph, RDG_EVENT_NAME("PlaneDeform.Stage%d", Stage), Base.MergeMode?ERDGPassFlags::Compute:ERDGPassFlags::AsyncCompute, Shader, P, FIntVector(Groups,1,1));
}

static FRDGBufferRef Buffer(FRDGBuilder& Graph, FGpuJob& Job, const TCHAR* Name, uint32 Stride, uint32 Count, const void* Data = nullptr)
{
	auto& Pooled = Job.Buffers.FindOrAdd(FName(Name));
	if (Pooled.IsValid()) return Graph.RegisterExternalBuffer(Pooled, Name);
	const uint32 SafeCount = FMath::Max(1u, Count);
	const auto Desc=FRDGBufferDesc::CreateStructuredDesc(Stride,SafeCount);
	auto& RHICmdList=FRHICommandListImmediate::Get();
	const auto CreateDesc=FRHIBufferCreateDesc::Create(Name,Desc.GetSize(),Stride,Desc.Usage).SetInitialState(RHIGetDefaultResourceState(Desc.Usage,false));
	// Private allocations: the global RDG pool must not retain a history of differently sized tiles.
	Pooled=new FRDGPooledBuffer(RHICmdList,RHICmdList.CreateBuffer(CreateDesc),Desc,SafeCount,Name);
	Job.AllocatedBytes+=RoundedBytes(Desc.GetSize());
	check(Job.AllocatedBytes<=Job.ReservedBytes);
	FRDGBufferRef B = Graph.RegisterExternalBuffer(Pooled,Name);
	if (Data && Count) Graph.QueueBufferUpload(B, Data, Stride * Count, ERDGInitialDataFlags::None);
	else AddClearUAVPass(Graph, Graph.CreateUAV(B), 0u);
	return B;
}

// One resource layout drives both admission accounting and actual allocation.
static uint64 Resources(const FInput& I,int32 Width,int32 Height,FRDGBuilder* Graph=nullptr,FGpuJob* Job=nullptr,FKernel::FParameters* P=nullptr,uint64* OutGeometryBytes=nullptr)
{
	const auto& L=*I.Library;
	const bool Search=!I.bMerge&&!I.bQueryMembership,Merge=I.bMerge,Flow=Search&&I.FlowWeight>0;
	const uint64 Count=I.Poses.Num(),Words=FMath::DivideAndRoundUp(I.Points.Num(),32),Pixels=uint64(Width)*Height;
	uint64 Bytes=0;
	// These six library buffers are immutable. Teacher regions register the same pooled buffers in their graphs.
	FGpuJob* BufferOwner=Job && Job->Geometry?Job->Geometry.Get():Job;
	auto Make=[&](const TCHAR* Name,uint32 Stride,uint64 Num,const void* Data)->FRDGBufferRef
	{
		Bytes+=RoundedBytes(Stride*Num);
		if (Data&&Num) Bytes+=RoundedBytes(Stride*Num); // Include upload staging conservatively.
		return Graph?Buffer(*Graph,*BufferOwner,Name,Stride,uint32(Num),Data):nullptr;
	};
#define PD_SRV(Name,Array,Use) { auto B=Make(TEXT("PD." #Name),sizeof(Array[0]),Use?Array.Num():0,Use?Array.GetData():nullptr); if(P) P->Name=Graph->CreateSRV(B); }
	PD_SRV(Nodes,L.Nodes,true); PD_SRV(Assets,L.Assets,true); PD_SRV(Triangles,L.Triangles,true);
	PD_SRV(Samples,L.Samples,Search); PD_SRV(Reference,L.Reference,!I.bQueryMembership); PD_SRV(RockFlow,L.Flow,Flow);
	if (OutGeometryBytes) *OutGeometryBytes=Bytes;
	BufferOwner=Job;
	PD_SRV(Terrain,I.Terrain,Search); PD_SRV(Points,I.Points,!Merge); PD_SRV(Directions,I.Directions,!Merge);
	PD_SRV(Poses,I.Poses,true); PD_SRV(Existing,I.Existing,Search);
	PD_SRV(OpeningSource,I.Openings,Merge);
#undef PD_SRV
#define PD_UAV(Name,Stride,Num) { auto B=Make(TEXT("PD." #Name),Stride,Num,nullptr); if(P) P->Name=Graph->CreateUAV(B); }
	PD_UAV(State,16,Search?Count:0); PD_UAV(Metrics,16,Search?Count:0); PD_UAV(Scores,16,Search?Count:0);
	PD_UAV(Reduction,16,!I.bQueryMembership?(Pixels+63)/64:0); PD_UAV(Decision,16,Search?2:1);
	PD_UAV(MergeTerrain,16,Merge?Pixels:0);
	PD_UAV(FlowNormals,16,Flow?Pixels:0); PD_UAV(FlowSmooth,16,Flow?Pixels:0);
	PD_UAV(FaceFlow,16,Flow?uint64(FMath::Max(0,Width-1))*FMath::Max(0,Height-1)*2:0);
	PD_UAV(FaceInfo,16,Flow?uint64(FMath::Max(0,Width-1))*FMath::Max(0,Height-1)*2:0); PD_UAV(TargetFlow,16,Flow?I.Points.Num():0);
	PD_UAV(Masks,4,!Merge?Count*Words:0); PD_UAV(Covered,4,Search?Words:0);
	PD_UAV(Nearest,4,!I.bQueryMembership?Pixels:0); PD_UAV(Owner,4,!I.bQueryMembership?Pixels:0);
	PD_UAV(Layer,4,!I.bQueryMembership?Pixels:0); PD_UAV(Composed,4,!I.bQueryMembership?Pixels:0);
	PD_UAV(PostData,16,Merge?Pixels:0); PD_UAV(PostCoverage,4,Merge?Pixels:0);
	auto Openings=Make(TEXT("PD.WorldOpenings"),16,Merge?I.Openings.Num():0,Merge?I.Openings.GetData():nullptr);
	if (P) P->WorldOpenings=Graph->CreateUAV(Openings);
#undef PD_UAV
	Bytes+=RoundedBytes(I.bQueryMembership?Count*Words*4:(Search?32:16)); // GPU readback staging.
	if (Merge) Bytes+=RoundedBytes(Pixels*8); // Reused RGBA16F merge output.
	return Bytes;
}
uint64 EstimateJobBytes(const FInput& I,int32 Width,int32 Height)
{
	return Resources(I,Width?Width:I.Resolution,Height?Height:(Width?Width:I.Resolution));
}
bool ReserveJob(const TSharedPtr<FGpuJob,ESPMode::ThreadSafe>& Job,int32 Width,int32 Height)
{
	static FRetirementTicker Ticker;
	if (Job->ReservedBytes) return true;
	uint64 GeometryBytes=0;
	if (!Width) Width=Job->Input->Resolution;
	if (!Height) Height=Width;
	const uint64 Total=Resources(*Job->Input,Width,Height,nullptr,nullptr,nullptr,Job->Geometry?&GeometryBytes:nullptr);
	// Keep the original limit per region for identical subdivision. Charge shared storage only once globally.
	if (Total>(Job->Input->bMerge?MergeBudgetBytes:JobBudgetBytes)) return false;
	FScopeLock Lock(&MemoryLock);
	const uint64 PrivateBytes=Total-GeometryBytes;
	const uint64 Bytes=PrivateBytes+(Job->Geometry && !Job->Geometry->ReservedBytes?GeometryBytes:0);
	if (MemoryUsed+Bytes>GpuBudgetBytes || (!Job->Input->bMerge&&GenerationUsed+Bytes>GenerationBudgetBytes)) return false;
	if (Job->Geometry) Job->Geometry->ReservedBytes=GeometryBytes;
	Job->ReservedBytes=PrivateBytes; MemoryUsed+=Bytes;
	if (!Job->Input->bMerge) GenerationUsed+=Bytes;
	MemoryPeak=FMath::Max(MemoryPeak,MemoryUsed); return true;
}

static FKernel::FParameters Parameters(FRDGBuilder& Graph, FGpuJob& Job, int32 Width = 0, int32 Height = 0)
{
	const FInput& I = *Job.Input;
	const FLibrary& L = *I.Library;
	const int32 Count = I.Poses.Num(), Words = FMath::DivideAndRoundUp(I.Points.Num(),32);
	if (!Width) Width = I.Resolution;
	if (!Height) Height = Width;
	const int32 Pixels = Width * Height;
	FKernel::FParameters P{};
	P.MergeMode=0; P.Alpha=1; P.FlowMode=0; P.LandscapeZ=FVector2f(1,0);
	P.HeightOffset=FIntPoint::ZeroValue;
	P.PostPhase=FIntVector4(0,0,0,0); P.ReductionSettings=FVector4f(0,0,0,0); P.SmoothingSettings=FVector4f(0,0,0,0);
	P.Counts = FIntVector4(Count,I.Points.Num(),I.Resolution,I.Existing.Num());
	P.Work = FIntVector4(0,Count,Words,Job.Iteration);
	P.Raster = FIntVector4(Width,Height,0,-1);
	for (const FAsset& A : L.Assets) P.Raster.Z = FMath::Max(P.Raster.Z,A.Reference.Y);
	P.Region = I.Region;
	P.Limits = FVector4f(3,I.MeanLimit,I.RaiseWeight,I.DistanceWeight);
	P.FlowWeight=I.FlowWeight; P.FlowSettings=FVector4f(2,.025f,0,0);
	P.TeacherHorizontalLimit=I.TeacherHorizontalLimit; P.TeacherBatchPass=0;
	P.GridOrigin = FVector3f(I.Region.X,0,I.Region.Y);
	P.GridX = FVector3f(I.Region.Z / FMath::Max(1,I.Resolution-1),0,0);
	P.GridY = FVector3f(0,0,I.Region.W / FMath::Max(1,I.Resolution-1));
	Resources(I,Width,Height,&Graph,&Job,&P);
	return P;
}

void StartJob(const TSharedPtr<FGpuJob, ESPMode::ThreadSafe>& Job, int32 Budget) { AdvanceJob(Job,Budget); }

void AdvanceJob(const TSharedPtr<FGpuJob, ESPMode::ThreadSafe>& Job, int32 Budget)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_AdvanceJob);
	if (!ReserveJob(Job)) return;
	if (Job->Pending.Load())
	{
		ENQUEUE_RENDER_COMMAND(PDPoll)([Job](FRHICommandListImmediate& RHICmdList)
		{
			if (!Job->Readback || !Job->Readback->IsReady()) return;
			const uint32 Bytes=Job->Input->bQueryMembership?Job->Membership.Num()*sizeof(uint32):(Job->Geometry?2:1)*sizeof(FVector4f);
			const void* Data = Job->Readback->Lock(Bytes);
			if (Data && Job->Input->bQueryMembership) FMemory::Memcpy(Job->Membership.GetData(),Data,Bytes);
			else if (Data)
			{
				FMemory::Memcpy(&Job->Result,Data,sizeof(FVector4f));
				if (Job->Geometry) FMemory::Memcpy(&Job->RejectedCandidates,static_cast<const uint8*>(Data)+sizeof(FVector4f),sizeof(uint32));
			}
			else Job->Failed.Store(true);
			Job->Readback->Unlock();
			Job->Readback.Reset();
			Job->Ready.Store(true);
			Job->Pending.Store(false);
		});
		return;
	}
	if (Job->Ready.Load()) return;
	Job->Pending.Store(true);
	ENQUEUE_RENDER_COMMAND(PDStep)([Job,Budget](FRHICommandListImmediate& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_StepRenderThread);
		FRDGBuilder Graph(RHICmdList,RDG_EVENT_NAME("PlaneDeform.Tile"));
		// Reserve before retaining pointers to map values for buffer extraction.
		Job->Buffers.Reserve(48);
		auto P = Parameters(Graph,*Job);
		const int32 Pixels = P.Raster.X*P.Raster.Y, Groups = FMath::DivideAndRoundUp(Pixels,64);
		if (Job->Input->bQueryMembership)
		{
			P.Work.X=Job->InitOffset; P.Work.Y=FMath::Min(Budget,P.Counts.X-Job->InitOffset);
			Dispatch(Graph,P,15,P.Work.Y); Job->InitOffset+=P.Work.Y;
			if (Job->InitOffset>=P.Counts.X)
			{
				Job->Membership.SetNumUninitialized(P.Counts.X*P.Work.Z);
				Job->Readback=MakeUnique<FRHIGPUBufferReadback>(TEXT("PlaneDeform.CleanupMembership"));
				AddEnqueueCopyPass(Graph,Job->Readback.Get(),P.Masks->GetParent(),Job->Membership.Num()*sizeof(uint32));
			}
			Graph.Execute();
			if (!Job->Readback) Job->Pending.Store(false);
			return;
		}
		if (!Job->bInitialized)
		{
			Dispatch(Graph,P,0,FMath::DivideAndRoundUp(FMath::Max(Pixels,P.Counts.Y),64));
			if (P.FlowWeight>0)
			{
				for (uint32 Mode=0;Mode<4;++Mode)
				{
					P.FlowMode=Mode;
					const int32 Items=Mode<2?Pixels:(Mode==2?(P.Counts.Z-1)*(P.Counts.Z-1)*2:P.Counts.Y);
					Dispatch(Graph,P,13,FMath::DivideAndRoundUp(Items,64));
				}
			}
			// Existing neighbouring rocks contribute both coverage and marginal raise cost.
			if (!Job->Input->Existing.IsEmpty())
			{
				auto ExistingP = P;
				ExistingP.Poses = P.Existing;
				for (int32 J=0;J<Job->Input->Existing.Num();++J)
				{
					ExistingP.Raster.W=J;
					Dispatch(Graph,ExistingP,4,Groups); Dispatch(Graph,ExistingP,5,P.Raster.Z); Dispatch(Graph,ExistingP,6,P.Raster.Z);
					Dispatch(Graph,ExistingP,7,Groups); Dispatch(Graph,ExistingP,11,Groups);
				}
			}
			Job->bInitialized=true;
		}
		if (Job->InitOffset<P.Counts.X)
		{
			P.Work.X=Job->InitOffset;
			P.Work.Y=FMath::Min(Budget,P.Counts.X-Job->InitOffset);
			Dispatch(Graph,P,1,P.Work.Y);
			Job->InitOffset+=P.Work.Y;
			Graph.Execute();
			Job->Pending.Store(false);
			return;
		}
		// Finalize updates the one provisional winner's score. Coverage changes only when a pose is accepted.
		if (!Job->Geometry || Job->LastScoredIteration!=Job->Iteration)
		{
			Dispatch(Graph,P,2,P.Counts.X);
			Job->LastScoredIteration=Job->Iteration;
		}
		// A rejected winner changes only its own score. Retry locally, preserving the first accepted layer
		// for publication. Bound each batch so cancellation and sculpt pauses still yield between graphs.
		const int32 Attempts=Job->Geometry?8:1;
		for (int32 Attempt=0;Attempt<Attempts;++Attempt)
		{
			P.TeacherBatchPass=Job->Geometry?Attempt+1:0;
			Dispatch(Graph,P,3,1);
			Dispatch(Graph,P,4,Groups); Dispatch(Graph,P,5,P.Raster.Z); Dispatch(Graph,P,6,P.Raster.Z);
			Dispatch(Graph,P,7,Groups); Dispatch(Graph,P,8,1);
		}
		Dispatch(Graph,P,9,FMath::DivideAndRoundUp(FMath::Max(Pixels,P.Work.Z),64));
		Job->Readback=MakeUnique<FRHIGPUBufferReadback>(TEXT("PlaneDeform.Decision"));
		AddEnqueueCopyPass(Graph,Job->Readback.Get(),P.Decision->GetParent(),(Job->Geometry?2:1)*sizeof(FVector4f));
		Graph.Execute();
	});
}

bool MergeLayer(UE::Landscape::EditLayers::FRenderParams& Params, UE::Landscape::FRDGBuilderRecorder& Recorder,
	const TSharedPtr<FLibrary, ESPMode::ThreadSafe>& Library, const TArray<FPose>& Poses, float ZScale, float ZOffset, float Alpha,
	FVector4f ReductionSettings, FVector4f SmoothingSettings, int32 ReductionIterations, int32 SmoothIterations)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_MergeLayer);
	const FIntPoint Size=Params.RenderAreaSectionRect.Size();
	const FTransform Area=Params.RenderAreaWorldTransform;
	auto Job=MakeShared<FGpuJob,ESPMode::ThreadSafe>();
	Job->Input=MakeShared<FInput,ESPMode::ThreadSafe>();
	Job->Input->Library=Library;
	Job->Input->bMerge=true;
	Job->Input->Poses=Poses;
	for (int32 J=0;J<Poses.Num();++J)
	{
		const FPose& Pose=Poses[J]; const FAsset& Asset=Library->Assets[FMath::RoundToInt(Pose.Origin.W)];
		for (int32 K=0;K<Asset.Reference.W;++K)
		{
			const FVector4f V=Library->Openings[Asset.Reference.Z+K];
			const FVector3f Point=FVector3f(Pose.X)*V.X+FVector3f(Pose.Y)*V.Y+FVector3f(Pose.Z)*V.Z+FVector3f(Pose.Origin);
			Job->Input->Openings.Add(FVector4f(Point,float(J)));
		}
	}
	// Reuse one bounded scratch region across every output block. Border samples are
	// evaluated too, then cropped; no full-Landscape intermediate allocation exists.
	const int32 Border=FMath::Clamp(FMath::CeilToInt(FMath::Max(Library->Halo,SmoothingSettings.X+SmoothingSettings.Y+8.f)/(float(Area.GetScale3D().X)*.01f)),2,192);
	// Every block costs ~340 passes plus 5 per rock, each re-evaluating its border: use the largest
	// core whose scratch fits the merge budget, so a typical render batch is a single block.
	auto ScratchFor=[&](int32 Core) { return FIntPoint(FMath::Min(Size.X,Core+Border*2),FMath::Min(Size.Y,Core+Border*2)); };
	int32 CoreSize=FMath::Max(Size.X,Size.Y);
	while (CoreSize>128 && EstimateJobBytes(*Job->Input,ScratchFor(CoreSize).X,ScratchFor(CoreSize).Y)>MergeBudgetBytes) CoreSize=FMath::Max(128,CoreSize/2);
	const FIntPoint Scratch=ScratchFor(CoreSize);
	if (!ReserveJob(Job,Scratch.X,Scratch.Y)) return false;
	Params.MergeRenderContext->CycleBlendRenderTargets(Recorder);
	auto* Read=Params.MergeRenderContext->GetBlendRenderTargetRead();
	auto* Write=Params.MergeRenderContext->GetBlendRenderTargetWrite();
	Read->TransitionTo(ERHIAccess::SRVMask,Recorder); Write->TransitionTo(ERHIAccess::RTV,Recorder);
	auto* ReadResource=Read->GetRenderTarget2D()->GameThread_GetRenderTargetResource();
	auto* WriteResource=Write->GetRenderTarget2D()->GameThread_GetRenderTargetResource();
	Job->Buffers.Reserve(48);
	auto Command=[=](FRDGBuilder& Graph)
	{
		RDG_EVENT_SCOPE(Graph,"PlaneDeform.TerrainMerge");
		auto P=Parameters(Graph,*Job,Scratch.X,Scratch.Y);
		P.MergeMode=1;
		P.GridOrigin=ToSource(Area.GetLocation());
		P.GridX=ToSource(Area.TransformVector(FVector::ForwardVector));
		P.GridY=ToSource(Area.TransformVector(FVector::RightVector));
		P.LandscapeZ=FVector2f(ZScale,ZOffset); P.Alpha=Alpha;
		P.HeightInput=Graph.RegisterExternalTexture(CreateRenderTarget(ReadResource->GetRenderTargetTexture(),TEXT("PD.HeightInput")));
		auto& RHICmdList=FRHICommandListImmediate::Get();
		const auto OutputDesc=FRHITextureCreateDesc::Create2D(TEXT("PD.HeightOutput"),Scratch.X,Scratch.Y,PF_FloatRGBA).SetFlags(TexCreate_ShaderResource|TexCreate_UAV).SetInitialState(ERHIAccess::UAVCompute);
		Job->MergeOutput=CreateRenderTarget(RHICmdList.CreateTexture(OutputDesc),TEXT("PD.HeightOutput"));
		auto Output=Graph.RegisterExternalTexture(Job->MergeOutput);
		P.HeightOutput=Graph.CreateUAV(Output);
		auto Destination=Graph.RegisterExternalTexture(CreateRenderTarget(WriteResource->GetRenderTargetTexture(),TEXT("PD.MergeOutput")));
		for (int32 Y=0;Y<Size.Y;Y+=CoreSize) for (int32 X=0;X<Size.X;X+=CoreSize)
		{
			const FIntPoint Begin(FMath::Max(0,X-Border),FMath::Max(0,Y-Border));
			const FIntPoint End(FMath::Min(Size.X,X+CoreSize+Border),FMath::Min(Size.Y,Y+CoreSize+Border));
			const FIntPoint Block=End-Begin;
			P.Raster.X=Block.X; P.Raster.Y=Block.Y; P.HeightOffset=Begin;
			P.GridOrigin=ToSource(Area.TransformPosition(FVector(Begin.X,Begin.Y,0)));
			const int32 Groups=FMath::DivideAndRoundUp(Block.X*Block.Y,64);
			Dispatch(Graph,P,10,Groups);
			{
				RDG_EVENT_SCOPE(Graph,"PlaneDeform.TerrainRaster");
				for (int32 J=0;J<Poses.Num();++J)
				{
					P.Raster.W=J;
					Dispatch(Graph,P,4,Groups); Dispatch(Graph,P,5,P.Raster.Z); Dispatch(Graph,P,6,P.Raster.Z);
					Dispatch(Graph,P,7,Groups); Dispatch(Graph,P,11,Groups);
				}
			}
			if (ReductionSettings.Y>0)
			{
				RDG_EVENT_SCOPE(Graph,"PlaneDeform.TerrainPostprocess");
				P.ReductionSettings=ReductionSettings; P.SmoothingSettings=SmoothingSettings;
				P.PostPhase=FIntVector4(0,0,0,Job->Input->Openings.Num());
				for (int32 Mode=0;Mode<5;++Mode)
				{
					P.PostPhase.X=Mode;
					Dispatch(Graph,P,14,Mode==1?FMath::DivideAndRoundUp(P.PostPhase.W,64):Groups);
				}
				for (int32 Iteration=0;Iteration<ReductionIterations+SmoothIterations;++Iteration)
				{
					if (Iteration>=ReductionIterations)
					{
						if (SmoothingSettings.Y<=0 || SmoothingSettings.Z<=0) break;
						P.PostPhase.X=6; Dispatch(Graph,P,14,Groups);
					}
					for (int32 K=0;K<4;++K)
					{
						const int32 Color=((Iteration%2==0?K:3-K)+Iteration/2)%4;
						P.PostPhase.X=5; P.PostPhase.Y=(Color%2-Begin.X)&1; P.PostPhase.Z=(Color/2-Begin.Y)&1;
						Dispatch(Graph,P,14,Groups);
					}
				}
			}
			Dispatch(Graph,P,12,Groups);
			FRDGDrawTextureInfo DrawInfo; DrawInfo.SourcePosition=FIntPoint(X,Y)-Begin; DrawInfo.DestPosition=FIntPoint(X,Y);
			DrawInfo.Size=FIntPoint(FMath::Min(CoreSize,Size.X-X),FMath::Min(CoreSize,Size.Y-Y));
			// The RenderCore format-conversion helper adds SourcePosition to absolute
			// SV_Position. ScreenPass maps the source and destination rectangles independently.
			AddDrawTexturePass(Graph,FScreenPassViewInfo(GMaxRHIFeatureLevel),Output,Destination,DrawInfo.SourcePosition,DrawInfo.DestPosition,DrawInfo.Size);
		}
		// Release only after GPU completion and the RHI deferred-deletion window.
		Graph.AddPostExecuteCallback([Job]() { RetireJob(Job); });
	};
	using FAccess=UE::Landscape::FRDGBuilderRecorder::FRDGExternalTextureAccessFinal;
	Recorder.EnqueueRDGCommand(MoveTemp(Command),TArray<FAccess>{{ReadResource,ERHIAccess::SRVMask},{WriteResource,ERHIAccess::RTV}});
	return true;
}
}
