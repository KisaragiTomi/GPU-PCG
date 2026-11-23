#include "CSCityTerraceTilesGpu.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityGpuWrite.h"
#include "CSCityTerraceCut.h"
#include "CSCityTerraceGpu.h"
#include "CSRoadNet.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/Engine.h"
#include "GlobalShader.h"
#include "HAL/PlatformTime.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "SceneViewExtension.h"
#include "ShaderParameterStruct.h"

// Every pass binds these (CSCityTerraceTiles.usf), each its own copy: AddPass clears what its shader does not read.
BEGIN_SHADER_PARAMETER_STRUCT(FCSCityTerraceTilesParams, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, TTPageTable)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, TTPagePool)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int4>, TTTiles)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int4>, TTSlotTiles)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, TTAreaTable)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, TTArea)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TTCounters)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, TTCand)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, TTCuts)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TTCutCells)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TTCutCount)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint2>, TTCutInfo)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TTMark)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TTAux)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TTTileInfo)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TTSlot)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TTStep)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TTNext)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TTPrev)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, TTJump)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint2>, TTStepOf)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, TTStretch)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, TTStretchB)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TTList)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, TTCross)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float2>, TTQ)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, TTRun)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, TTLine)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, TTMain)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, TTParent)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, TTChain)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int4>, TTChainLR)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, TTChainBox)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float2>, TTPool)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, TTHash)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, TTEndPt)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, TTEndIdx)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, TTEnd)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, TTEndB)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint2>, TTMoved)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TTOut)
	SHADER_PARAMETER(FIntVector4, TTPages)
	SHADER_PARAMETER(FIntVector4, TTAreaBox)
	SHADER_PARAMETER(FIntVector4, TTCutBox)
	SHADER_PARAMETER(uint32, TTNumTiles)
	SHADER_PARAMETER(uint32, TTNumSlots)
	SHADER_PARAMETER(int32, TTS)
	SHADER_PARAMETER(int32, TTFar)
	SHADER_PARAMETER(int32, TTMargin)
	SHADER_PARAMETER(int32, TTRadius)
	SHADER_PARAMETER(int32, TTViewPad)
	SHADER_PARAMETER(int32, TTViewSize)
	SHADER_PARAMETER(uint32, TTCapSteps)
	SHADER_PARAMETER(uint32, TTCapCand)
	SHADER_PARAMETER(uint32, TTCapCutCells)
	SHADER_PARAMETER(uint32, TTCapOut)
	SHADER_PARAMETER(uint32, TTWorkCap)
	SHADER_PARAMETER(float, TTTolerance)
	SHADER_PARAMETER(float, TTSnapDegrees)
	SHADER_PARAMETER(float, TTMergeDegrees)
	SHADER_PARAMETER(float, TTMinEdge)
	SHADER_PARAMETER(float, TTSharpDegrees)
	SHADER_PARAMETER(float, TTSquareWidth)
	SHADER_PARAMETER(float, TTMaxSquareCut)
END_SHADER_PARAMETER_STRUCT()

#define CSCITYTERRACETILES_SHADER(Class, Entry) \
	class Class : public FGlobalShader \
	{ \
	public: \
		DECLARE_GLOBAL_SHADER(Class); \
		SHADER_USE_PARAMETER_STRUCT(Class, FGlobalShader); \
		using FParameters = FCSCityTerraceTilesParams; \
		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); } \
	}; \
	IMPLEMENT_GLOBAL_SHADER(Class, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityTerraceTiles.usf", Entry, SF_Compute);

CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesDespeckleCS, "TTDespeckleCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesCutFindCS, "TTCutFindCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesCutSortCS, "TTCutSortCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesCutCS, "TTCutCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesCutScanCS, "TTCutScanCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesCutEmitCS, "TTCutEmitCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesViewMarkCS, "TTViewMarkCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesStepsCS, "TTStepsCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesNextCS, "TTNextCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesRankCS, "TTRankCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesEndsCS, "TTEndsCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesGroupsCS, "TTGroupsCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesFitSplitCS, "TTFitSplitCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesMainDirCS, "TTMainDirCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesFitFinishCS, "TTFitFinishCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesObstacleCS, "TTObstacleCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesObstacleClearCS, "TTObstacleClearCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesSquareCS, "TTSquareCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesMovedCS, "TTMovedCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesOutScanCS, "TTOutScanCS")
CSCITYTERRACETILES_SHADER(FCSCityTerraceTilesOutWriteCS, "TTOutWriteCS")
#undef CSCITYTERRACETILES_SHADER

namespace CSCity
{
namespace
{
// The shader's thread counts: a pass that works an item a thread (TT_THREADS), a pass that works a tile with a group (TT_GROUP).
constexpr uint32 CSCityTerraceTilesGpu_Threads = 64;
// The runs a batch may take: the first, then again with the room the last said it needed.
constexpr int32 CSCityTerraceTilesGpu_MostRuns = 4;

uint32 CSCityTerraceTilesGpu_Div(uint32 A, uint32 B)
{
	return (A + B - 1) / B;
}

// One run's tiles (FTerraceTilesGpuRoom::TilesPerRun at most), its plan and room, and what came back.
struct FCSCityTerraceTilesGpu_Batch
{
	TArray<FIntPoint> Tiles;
	TerraceTilesGpu::FPlan Plan;
	uint32 Steps = 0;
	uint32 Cuts = 0;
	uint32 CutCells = 0;
	uint32 OutWords = 0;
	int32 Runs = 0;
	FRHIGPUBufferReadback* Readback = nullptr;
	bool bDone = false;
	bool bOk = false;
	uint32 Flags = 0;
	TArray<FTerraceTile> Results;
	// Wave 5 X: when its last run was sent (render thread, FPlatformTime::Seconds) and how long it took to come back (ms): the GPU's time and the
	// wait for the look that found it back (a frame at the most; none where the GPU was waited for, Wait).
	double SentAt = 0.0;
	double BackMs = 0.0;
};

FRDGBufferUAVRef CSCityTerraceTilesGpu_Buffer(FRDGBuilder& GraphBuilder, uint32 Stride, uint32 Count, const TCHAR* Name)
{
	return GraphBuilder.CreateUAV(GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(Stride, FMath::Max(Count, 1u)), Name));
}

template<typename TShaderClass>
void CSCityTerraceTilesGpu_Pass(FRDGBuilder& GraphBuilder, const TCHAR* Name, const FCSCityTerraceTilesParams& Template, uint32 GroupsX, uint32 GroupsY)
{
	FCSCityTerraceTilesParams* Params = GraphBuilder.AllocParameters<FCSCityTerraceTilesParams>();
	*Params = Template;
	TShaderMapRef<TShaderClass> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityTerraceTiles.%s", Name), Shader, Params, FIntVector(int32(FMath::Max(GroupsX, 1u)), int32(FMath::Max(GroupsY, 1u)), 1));
}

// Below (CityEditGpu wave 7 T7: the extension's batches are made by the job too).
TArray<TArray<FIntPoint>> CSCityTerraceTilesGpu_Batches(const TArray<FIntPoint>& Tiles, int32 TileCells, const FTerraceVectorSettings& Settings, const FTerraceTilesGpuRoom& Room);

// A run on its way (CSCityTerraceTilesGpu.h): its batches enqueued on the render thread, each read back when the GPU is done with it and run
// again where it ran out of room, landed on the game thread once every batch is back. Wave 5 X: it lands once, whichever brings it on first (the
// writes' ticker, CSMeshWrite::LandMeshWrites, Poll or Wait), and lets go of the pages it read then.
class FCSCityTerraceTilesGpu_Job : public FGpuWrite, public FTerraceTilesGpuRun, public TSharedFromThis<FCSCityTerraceTilesGpu_Job>
{
public:
	FTerraceTilesGpuPages Pages;
	FTerraceVectorSettings Settings;
	int32 TileCells = 72;
	TArray<FIntPoint> Tiles;
	TArray<FCSCityTerraceTilesGpu_Batch> Batches;
	TFunction<void(FTerraceTilesGpuResult&&)> Landed;
	// Wave 5 X: the bytes a batch run again with more room may take (FTerraceTilesGpuRoom::BytesPerRun x 4): past them it is not run again.
	uint64 MostBytes = 1024ull * 1024 * 1024;
	// Game thread: Landed has been called.
	bool bLanded = false;
	// Wave 5 X: a look Poll asked the render thread for and it has not run yet.
	std::atomic<bool> bPollLooking { false };
	// CityEditGpu wave 7 T7: the cut stage at its head (CSCityTerraceTilesGpu.h): the stage, the tiles noted (bAllNoted: every one), the room the
	// extension's batches take; render thread: the cut copy the batches read, and whether the extension has been added.
	TSharedPtr<FTerraceCutStage> Cut;
	TSet<FIntPoint> Noted;
	bool bAllNoted = false;
	FTerraceTilesGpuRoom Room;
	FTerraceTilesGpuPages CutPages;
	bool bExtended = false;

	// Render thread: the pages the batches read: the cut copy where there is a stage that made one, else the painted pages.
	const FTerraceTilesGpuPages& BatchPages() const
	{
		return Cut.IsValid() && CutPages.Gpu.IsValid() ? CutPages : Pages;
	}

	// CityEditGpu wave 7 T7, render thread: the stage's changed tiles outside those noted worked out too, with the ring round them, in batches
	// of their own after the others (Tiles in their order: the batches' results follow them).
	void Extend(FRHICommandListImmediate& RHICmdList)
	{
		bExtended = true;
		if (!Cut.IsValid() || !Cut->IsOk() || bAllNoted) return;
		TArray<FIntPoint> Missing;
		for (const FIntPoint& Tile : Cut->Changed()) if (!Noted.Contains(Tile)) Missing.Add(Tile);
		if (Missing.Num() == 0) return;
		TSet<FIntPoint> Have;
		Have.Append(Tiles);
		TArray<FIntPoint> More;
		for (const FIntPoint& Tile : TerraceTilesGpu::RunTiles(Missing)) if (!Have.Contains(Tile)) More.Add(Tile);
		if (More.Num() == 0) return;
		UE_LOG(LogCSRoadNet, Verbose, TEXT("CSCityTerraceTiles: the cut changed %d tiles past those noted: %d more worked out"), Missing.Num(), More.Num());
		Tiles.Append(More);
		for (TArray<FIntPoint>& Some : CSCityTerraceTilesGpu_Batches(More, TileCells, Settings, Room))
		{
			FCSCityTerraceTilesGpu_Batch& Batch = Batches.AddDefaulted_GetRef();
			Batch.Tiles = MoveTemp(Some);
			Batch.Steps = uint32(FMath::Max(Room.StepsPerTile, 64));
			Batch.Cuts = uint32(FMath::Max(Room.Cuts, 16));
			Batch.CutCells = uint32(FMath::Max(Room.CutCells, 1024));
			Batch.OutWords = uint32(FMath::Max(Room.OutWordsPerTile, 256));
			Enqueue(RHICmdList, Batch);
		}
	}

	virtual ~FCSCityTerraceTilesGpu_Job() override
	{
		TArray<FRHIGPUBufferReadback*> Left;
		for (FCSCityTerraceTilesGpu_Batch& Batch : Batches) if (Batch.Readback) Left.Add(Batch.Readback);
		if (Left.Num() == 0) return;
		ENQUEUE_RENDER_COMMAND(CSCityTerraceTilesReadback)([Left](FRHICommandListImmediate&) { for (FRHIGPUBufferReadback* Readback : Left) delete Readback; });
	}

	// Render thread: a batch's graph, with its room now.
	void Enqueue(FRHICommandListImmediate& RHICmdList, FCSCityTerraceTilesGpu_Batch& Batch)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_TerraceTilesGpu);
		Batch.Plan = TerraceTilesGpu::MakePlan(Batch.Tiles, TileCells, Settings, Batch.Steps, Batch.Cuts, Batch.CutCells, Batch.OutWords);
		const TerraceTilesGpu::FPlan& Plan = Batch.Plan;
		const uint32 NT = Plan.NumTiles();
		Batch.Runs++;
		Batch.SentAt = FPlatformTime::Seconds();
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityTerraceTiles"));
		FCSCityTerraceTilesParams P;
		// The painted pages: a copy on the GPU, else the words. Wave 5 X: a copy whose pages are all one level each has its table only (a pool
		// that never had a slot has no buffer): a word of no terrace stands in for the pool, which no entry of it reads. CityEditGpu wave 7 T7:
		// the cut copy in their place where the run has a stage.
		const FTerraceTilesGpuPages& Read = BatchPages();
		const bool bGpu = Read.Gpu.IsValid() && Read.Gpu->Table.IsValid();
		if (bGpu)
		{
			static const TArray<uint32> NoWord = { 0x80008000u };
			P.TTPageTable = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Read.Gpu->Table)));
			P.TTPagePool = Read.Gpu->Pool.IsValid() ? GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Read.Gpu->Pool)))
				: CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, NoWord, TEXT("CSCityTerraceTiles.NoPool"), false, true).SRV;
			P.TTPages = FIntVector4(Read.Gpu->FirstPage.X, Read.Gpu->FirstPage.Y, Read.Gpu->TableSize.X, Read.Gpu->TableSize.Y);
		}
		else
		{
			static const TArray<uint32> NoPage = { 0u };
			P.TTPageTable = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Read.Table.Num() > 0 ? Read.Table : NoPage, TEXT("CSCityTerraceTiles.PageTable"), false, true).SRV;
			P.TTPagePool = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Read.Pool.Num() > 0 ? Read.Pool : NoPage, TEXT("CSCityTerraceTiles.PagePool"), false, true).SRV;
			P.TTPages = Read.Table.Num() > 0 ? FIntVector4(Read.FirstPage.X, Read.FirstPage.Y, Read.TableSize.X, Read.TableSize.Y) : FIntVector4(0, 0, 0, 0);
		}
		TArray<FIntVector4> TileWords;
		for (const FIntPoint& Tile : Plan.Tiles) TileWords.Add(FIntVector4(Tile.X, Tile.Y, 0, 0));
		TArray<FIntVector4> SlotWords;
		for (const FIntPoint& Tile : Plan.SlotTiles) SlotWords.Add(FIntVector4(Tile.X, Tile.Y, 0, 0));
		P.TTTiles = CSHelper::CreateUploadedStructuredBuffer<FIntVector4>(GraphBuilder, TileWords, TEXT("CSCityTerraceTiles.Tiles"), false, true).SRV;
		P.TTSlotTiles = CSHelper::CreateUploadedStructuredBuffer<FIntVector4>(GraphBuilder, SlotWords, TEXT("CSCityTerraceTiles.SlotTiles"), false, true).SRV;
		P.TTAreaTable = CSHelper::CreateUploadedStructuredBuffer<int32>(GraphBuilder, Plan.AreaTable, TEXT("CSCityTerraceTiles.AreaTable"), false, true).SRV;
		P.TTArea = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(int32), uint32(Plan.SlotTiles.Num()) * Plan.TileCells(), TEXT("CSCityTerraceTiles.Area"));
		P.TTCounters = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(uint32), 8u, TEXT("CSCityTerraceTiles.Counters"));
		P.TTCand = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FUintVector4), 2u * Plan.CapCand, TEXT("CSCityTerraceTiles.Cand"));
		P.TTCuts = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FUintVector4), 2u * Plan.CapCand, TEXT("CSCityTerraceTiles.Cuts"));
		P.TTCutCells = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(uint32), 3u * Plan.CapCutCells, TEXT("CSCityTerraceTiles.CutCells"));
		P.TTCutCount = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(uint32), 2u * Plan.CapCand, TEXT("CSCityTerraceTiles.CutCount"));
		P.TTCutInfo = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FUintVector2), 2u * Plan.CapCand, TEXT("CSCityTerraceTiles.CutInfo"));
		P.TTMark = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(uint32), NT * Plan.WindowCells(), TEXT("CSCityTerraceTiles.Mark"));
		P.TTAux = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(uint32), NT * Plan.WindowCells(), TEXT("CSCityTerraceTiles.Aux"));
		P.TTTileInfo = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(uint32), NT * 16u, TEXT("CSCityTerraceTiles.TileInfo"));
		P.TTSlot = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(uint32), NT * Plan.TileCells() * 4u, TEXT("CSCityTerraceTiles.Slot"));
		P.TTStep = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(uint32), Plan.StepSlots(), TEXT("CSCityTerraceTiles.Step"));
		P.TTNext = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(uint32), Plan.StepSlots(), TEXT("CSCityTerraceTiles.Next"));
		P.TTPrev = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(uint32), Plan.StepSlots(), TEXT("CSCityTerraceTiles.Prev"));
		P.TTJump = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FUintVector4), 2u * Plan.StepSlots(), TEXT("CSCityTerraceTiles.Jump"));
		P.TTStepOf = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FUintVector2), Plan.StepSlots(), TEXT("CSCityTerraceTiles.StepOf"));
		P.TTStretch = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FUintVector4), Plan.StepSlots(), TEXT("CSCityTerraceTiles.Stretch"));
		P.TTStretchB = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FUintVector4), Plan.StepSlots(), TEXT("CSCityTerraceTiles.StretchB"));
		P.TTList = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(uint32), Plan.StepSlots(), TEXT("CSCityTerraceTiles.List"));
		P.TTCross = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FVector4f), Plan.StepSlots(), TEXT("CSCityTerraceTiles.Cross"));
		P.TTQ = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FVector2f), Plan.QSlots(), TEXT("CSCityTerraceTiles.Q"));
		P.TTRun = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(int32), Plan.QSlots(), TEXT("CSCityTerraceTiles.Run"));
		P.TTLine = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FVector4f), Plan.QSlots(), TEXT("CSCityTerraceTiles.Line"));
		P.TTMain = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(float), Plan.StepSlots(), TEXT("CSCityTerraceTiles.Main"));
		P.TTParent = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(int32), Plan.StepSlots(), TEXT("CSCityTerraceTiles.Parent"));
		P.TTChain = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FUintVector4), Plan.ChainSlots(), TEXT("CSCityTerraceTiles.Chain"));
		P.TTChainLR = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FIntVector4), Plan.ChainSlots(), TEXT("CSCityTerraceTiles.ChainLR"));
		P.TTChainBox = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FVector4f), Plan.ChainSlots(), TEXT("CSCityTerraceTiles.ChainBox"));
		P.TTPool = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FVector2f), Plan.PoolSlots(), TEXT("CSCityTerraceTiles.Pool"));
		P.TTHash = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FUintVector4), Plan.HashSlots(), TEXT("CSCityTerraceTiles.Hash"));
		P.TTEndPt = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FUintVector4), Plan.EndSlots(), TEXT("CSCityTerraceTiles.EndPt"));
		P.TTEndIdx = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FUintVector4), Plan.EndSlots(), TEXT("CSCityTerraceTiles.EndIdx"));
		P.TTEnd = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FUintVector4), Plan.EndSlots(), TEXT("CSCityTerraceTiles.End"));
		P.TTEndB = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FUintVector4), Plan.EndSlots(), TEXT("CSCityTerraceTiles.EndB"));
		P.TTMoved = CSCityTerraceTilesGpu_Buffer(GraphBuilder, sizeof(FUintVector2), NT * Plan.WindowCells(), TEXT("CSCityTerraceTiles.Moved"));
		FRDGBufferDesc OutDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Plan.CapOut);
		OutDesc.Usage |= EBufferUsageFlags::SourceCopy;
		const FRDGBufferRef Out = GraphBuilder.CreateBuffer(OutDesc, TEXT("CSCityTerraceTiles.Out"));
		P.TTOut = GraphBuilder.CreateUAV(Out);
		P.TTAreaBox = FIntVector4(Plan.AreaFirst.X, Plan.AreaFirst.Y, Plan.AreaSize.X, Plan.AreaSize.Y);
		P.TTCutBox = FIntVector4(Plan.CutFirst.X, Plan.CutFirst.Y, Plan.CutSize.X, Plan.CutSize.Y);
		P.TTNumTiles = NT;
		P.TTNumSlots = uint32(Plan.SlotTiles.Num());
		P.TTS = Plan.S;
		P.TTFar = Plan.Far;
		P.TTMargin = Plan.Margin;
		P.TTRadius = Plan.Radius;
		P.TTViewPad = Plan.ViewPad;
		P.TTViewSize = Plan.ViewSize;
		P.TTCapSteps = Plan.CapSteps;
		P.TTCapCand = Plan.CapCand;
		P.TTCapCutCells = Plan.CapCutCells;
		P.TTCapOut = Plan.CapOut;
		P.TTWorkCap = Plan.WorkCap;
		P.TTTolerance = float(Settings.Tolerance);
		P.TTSnapDegrees = float(Settings.SnapDegrees);
		P.TTMergeDegrees = float(Settings.MergeDegrees);
		P.TTMinEdge = float(Settings.MinEdge);
		P.TTSharpDegrees = float(Settings.SharpDegrees);
		P.TTSquareWidth = float(Settings.SquareWidth);
		P.TTMaxSquareCut = float(Settings.MaxSquareCut);
		// What the passes read before they write it.
		AddClearUAVPass(GraphBuilder, P.TTCounters, 0u);
		AddClearUAVPass(GraphBuilder, P.TTMark, 0u);
		AddClearUAVPass(GraphBuilder, P.TTPrev, 0xFFFFFFFFu);
		AddClearUAVPass(GraphBuilder, P.TTHash, 0u);
		AddClearUAVPass(GraphBuilder, P.TTTileInfo, 0u);
		AddClearUAVPass(GraphBuilder, P.TTCutCount, 0u);
		AddClearUAVPass(GraphBuilder, P.TTCutInfo, 0u);
		AddClearUAVPass(GraphBuilder, P.TTOut, 0u);
		// The passes (CSCityTerraceTilesGpu.h), in order.
		const uint32 T = CSCityTerraceTilesGpu_Threads;
		const uint32 Cand = 2u * Plan.CapCand;
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesDespeckleCS>(GraphBuilder, TEXT("Despeckle"), P, CSCityTerraceTilesGpu_Div(Plan.TileCells(), T), uint32(Plan.SlotTiles.Num()));
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesCutFindCS>(GraphBuilder, TEXT("CutFind"), P, CSCityTerraceTilesGpu_Div(uint32(Plan.CutSize.X), T), uint32(Plan.CutSize.Y));
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesCutSortCS>(GraphBuilder, TEXT("CutSort"), P, CSCityTerraceTilesGpu_Div(Cand, T), 1u);
		// Wave 6 X6: Cut and CutEmit a group a cut slot (TerraceTilesGpu::CutLanes lanes walking and fitting its sides together; Cut's trials at
		// once, a lane each); Groups and Square a group a tile, one thread (a wave's tiles went different ways, which took them one after another).
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesCutCS>(GraphBuilder, TEXT("Cut"), P, Cand, 1u);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesCutScanCS>(GraphBuilder, TEXT("CutScan"), P, 1u, 1u);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesCutEmitCS>(GraphBuilder, TEXT("CutEmit"), P, Cand, 1u);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesViewMarkCS>(GraphBuilder, TEXT("ViewMark"), P, Cand, NT);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesStepsCS>(GraphBuilder, TEXT("Steps"), P, NT, 1u);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesNextCS>(GraphBuilder, TEXT("Next"), P, CSCityTerraceTilesGpu_Div(Plan.CapSteps, T), NT);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesRankCS>(GraphBuilder, TEXT("Rank"), P, NT, 1u);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesEndsCS>(GraphBuilder, TEXT("Ends"), P, CSCityTerraceTilesGpu_Div(Plan.CapSteps, T), NT);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesGroupsCS>(GraphBuilder, TEXT("Groups"), P, NT, 1u);
		// Wave 5 X: FitSplit's O(n^2) fits over a stretch go round more than any other pass's thread, each round a point read in order. Wave 6
		// X6: a group a stretch, TerraceTilesGpu::FitGroups groups a tile.
		FCSCityTerraceTilesParams PFit = P;
		PFit.TTWorkCap = Plan.FitWorkCap;
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesFitSplitCS>(GraphBuilder, TEXT("FitSplit"), PFit, TerraceTilesGpu::FitGroups, NT);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesMainDirCS>(GraphBuilder, TEXT("MainDir"), P, CSCityTerraceTilesGpu_Div(Plan.CapSteps, T), NT);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesFitFinishCS>(GraphBuilder, TEXT("FitFinish"), P, CSCityTerraceTilesGpu_Div(Plan.CapSteps, T), NT);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesObstacleCS>(GraphBuilder, TEXT("Obstacle"), P, CSCityTerraceTilesGpu_Div(Plan.WindowCells(), T), NT);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesObstacleClearCS>(GraphBuilder, TEXT("ObstacleClear"), P, CSCityTerraceTilesGpu_Div(Plan.CapSteps, T), NT);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesSquareCS>(GraphBuilder, TEXT("Square"), P, NT, 1u);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesMovedCS>(GraphBuilder, TEXT("Moved"), P, NT, 1u);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesOutScanCS>(GraphBuilder, TEXT("OutScan"), P, 1u, 1u);
		CSCityTerraceTilesGpu_Pass<FCSCityTerraceTilesOutWriteCS>(GraphBuilder, TEXT("OutWrite"), P, NT, 1u);
		if (!Batch.Readback) Batch.Readback = new FRHIGPUBufferReadback(TEXT("CSCityTerraceTiles.Readback"));
		AddEnqueueCopyPass(GraphBuilder, Batch.Readback, Out, Plan.CapOut * sizeof(uint32));
		GraphBuilder.Execute();
	}

	// Wave 6 X6 (11-21, round 2): the runs sent and not back yet, render thread only, which every scene's render looks at
	// (FCSCityTerraceTilesGpu_LookExtension); a weak hold, so that a run let go of goes.
	static TArray<TWeakPtr<FCSCityTerraceTilesGpu_Job>>& Sent()
	{
		static TArray<TWeakPtr<FCSCityTerraceTilesGpu_Job>> List;
		return List;
	}

	void Run(FRHICommandListImmediate& RHICmdList)
	{
		// CityEditGpu wave 7 T7: the cut stage first: the batches read the copy it writes.
		if (Cut.IsValid()) Cut->Enqueue(RHICmdList, Pages, CutPages.Gpu);
		for (FCSCityTerraceTilesGpu_Batch& Batch : Batches) Enqueue(RHICmdList, Batch);
		TArray<TWeakPtr<FCSCityTerraceTilesGpu_Job>>& List = Sent();
		List.RemoveAll([](const TWeakPtr<FCSCityTerraceTilesGpu_Job>& One)
		{
			const TSharedPtr<FCSCityTerraceTilesGpu_Job> Job = One.Pin();
			return !Job || Job->State.load(std::memory_order_relaxed) != 0;
		});
		List.Add(AsShared());
	}

	virtual void Look(FRHICommandListImmediate& RHICmdList) override
	{
		LookAt(RHICmdList, false);
	}

	// Render thread: the batches that are back read (bWait: after the GPU has gone idle, each waited for a while), those that ran out of room run
	// again; State 1 once every batch is done. Wave 6 X6 (round 2) bNoRerun: a look from inside a scene's render (its graph being set up), where
	// a batch that ran out of room is left as it is for the next look to run again.
	void LookAt(FRHICommandListImmediate& RHICmdList, bool bWait, bool bNoRerun = false)
	{
		if (State.load(std::memory_order_relaxed) != 0) return;
		bool bAll = true;
		// CityEditGpu wave 7 T7: the cut stage first; the extension it calls for after the batches (below).
		if (Cut.IsValid() && !Cut->IsDone()) Cut->Look(RHICmdList, bWait, bNoRerun, Pages, CutPages.Gpu);
		for (FCSCityTerraceTilesGpu_Batch& Batch : Batches)
		{
			if (Batch.bDone) continue;
			for (int32 Round = 0; bWait && Batch.Readback && Round < 2000 && !Batch.Readback->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
			if (!Batch.Readback || !Batch.Readback->IsReady())
			{
				// Not back after the GPU went idle and a while more: given up on, so that it lands (not whole) and nothing waits for it again.
				if (bWait)
				{
					delete Batch.Readback;
					Batch.Readback = nullptr;
					Batch.Results.Reset();
					Batch.bOk = false;
					Batch.bDone = true;
					continue;
				}
				bAll = false;
				continue;
			}
			TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_TerraceTilesGpuLook);
			const uint32 Words = Batch.Plan.CapOut;
			TArray<uint32> Data;
			if (const uint32* Mapped = static_cast<const uint32*>(Batch.Readback->Lock(Words * sizeof(uint32))))
			{
				Data.Append(Mapped, int32(Words));
				Batch.Readback->Unlock();
			}
			uint32 NeedSteps = 0;
			uint32 NeedWords = 0;
			Batch.bOk = Data.Num() > 0 && TerraceTilesGpu::ParseOut(Batch.Plan, Data, Batch.Results, Batch.Flags, NeedSteps, NeedWords);
			// Out of room (not out of a tile's window, which more room does not help; wave 5 X: nor past the work cap, which more room only makes
			// longer): again with what it said it needed, while its buffers stay within MostBytes.
			const uint32 Grows = TerraceTilesGpu::FlagCuts | TerraceTilesGpu::FlagCutCells | TerraceTilesGpu::FlagSteps | TerraceTilesGpu::FlagSquare | TerraceTilesGpu::FlagOut;
			const bool bGrow = !Batch.bOk && Batch.Runs < CSCityTerraceTilesGpu_MostRuns && (Batch.Flags & Grows) != 0u && (Batch.Flags & (TerraceTilesGpu::FlagWindow | TerraceTilesGpu::FlagWork)) == 0u;
			// Wave 6 X6 (round 2): read again by the next look, which runs it again (ParseOut starts the results afresh).
			if (bGrow && bNoRerun)
			{
				bAll = false;
				continue;
			}
			Batch.BackMs = (FPlatformTime::Seconds() - Batch.SentAt) * 1000.0;
			UE_LOG(LogCSRoadNet, Verbose, TEXT("CSCityTerraceTiles: run %d of %u tiles (%d cells a side) back after %.1f ms: %s, flags %u"), Batch.Runs, Batch.Plan.NumTiles(), Batch.Plan.S, Batch.BackMs,
				Batch.bOk ? TEXT("whole") : TEXT("not whole"), Batch.Flags);
			if (bGrow)
			{
				const uint32 MostSteps = 4u * uint32(Batch.Plan.S * Batch.Plan.S);
				uint32 Steps = Batch.Steps;
				uint32 Cuts = Batch.Cuts;
				uint32 CutCells = Batch.CutCells;
				uint32 OutWords = Batch.OutWords;
				if ((Batch.Flags & TerraceTilesGpu::FlagSteps) != 0u) Steps = FMath::Min(FMath::Max(Steps * 2u, NeedSteps + 64u), MostSteps);
				if ((Batch.Flags & TerraceTilesGpu::FlagSquare) != 0u) Steps = FMath::Min(Steps * 2u, MostSteps);
				if ((Batch.Flags & TerraceTilesGpu::FlagCuts) != 0u) Cuts = FMath::Min(Cuts * 4u, 16384u);
				if ((Batch.Flags & TerraceTilesGpu::FlagCutCells) != 0u) CutCells = FMath::Min(CutCells * 4u, 1u << 22);
				if ((Batch.Flags & TerraceTilesGpu::FlagOut) != 0u) OutWords = FMath::Min(FMath::Max(OutWords * 2u, NeedWords / FMath::Max(Batch.Plan.NumTiles(), 1u) + 1024u), 1u << 22);
				const TerraceTilesGpu::FPlan Grown = TerraceTilesGpu::MakePlan(TArray<FIntPoint>(), TileCells, Settings, Steps, Cuts, CutCells, OutWords);
				const uint64 Bytes = TerraceTilesGpu::PlanBytes(Batch.Plan.NumTiles(), uint64(Batch.Plan.SlotTiles.Num()), Grown, OutWords);
				if (Bytes <= MostBytes)
				{
					Batch.Steps = Steps;
					Batch.Cuts = Cuts;
					Batch.CutCells = CutCells;
					Batch.OutWords = OutWords;
					Batch.Results.Reset();
					Enqueue(RHICmdList, Batch);
					bAll = false;
					continue;
				}
				UE_LOG(LogCSRoadNet, Warning, TEXT("CSCityTerraceTiles: %u tiles (%d cells a side) ran out of room (flags %u) and would take %llu MB to run again (%llu MB at the most): the CPU works them out"),
					Batch.Plan.NumTiles(), Batch.Plan.S, Batch.Flags, Bytes >> 20, MostBytes >> 20);
			}
			delete Batch.Readback;
			Batch.Readback = nullptr;
			Batch.bDone = true;
		}
		// CityEditGpu wave 7 T7: once the stage is back, the extension (where a look may enqueue: not inside a scene's render); its batches are
		// looked at by the next look, and the run is done only once they are back too.
		if (Cut.IsValid())
		{
			if (Cut->IsDone() && !bExtended && !bNoRerun)
			{
				const int32 Before = Batches.Num();
				Extend(RHICmdList);
				if (Batches.Num() > Before) bAll = false;
			}
			if (!Cut->IsDone() || !bExtended) bAll = false;
		}
		if (bAll) State.store(1, std::memory_order_release);
	}

	virtual void Land() override
	{
		if (bLanded) return;
		bLanded = true;
		FTerraceTilesGpuResult Result;
		Result.Tiles = Tiles;
		Result.bOk = true;
		for (const FCSCityTerraceTilesGpu_Batch& Batch : Batches)
		{
			Result.bOk &= Batch.bOk;
			Result.Flags |= Batch.Flags;
			Result.Runs += Batch.Runs;
		}
		// CityEditGpu wave 7 T7: the cut stage's result with it; the run whole only with the stage whole.
		if (Cut.IsValid())
		{
			Result.bCut = true;
			Result.Cut = MakeShared<FTerraceCutResult>(Cut->TakeResult());
			Result.bOk &= Result.Cut->bOk;
		}
		if (Result.bOk) for (FCSCityTerraceTilesGpu_Batch& Batch : Batches) Result.Results.Append(MoveTemp(Batch.Results));
		// Wave 5 X: a thread past the work cap (TerraceTilesGpu::WorkCapOf) is a field past what the GPU is meant for, or a bug in the shader: told
		// as an error (a loop that would have run on hangs the GPU, and nothing else would say so); the run is dropped and the CPU works it out.
		for (const FCSCityTerraceTilesGpu_Batch& Batch : Batches)
		{
			if ((Batch.Flags & TerraceTilesGpu::FlagWork) == 0u) continue;
			UE_LOG(LogCSRoadNet, Error, TEXT("CSCityTerraceTiles: a run of %u tiles (%d cells a side) went past its work cap (%u loop rounds a thread, %u in FitSplit; flags %u, run %d, back after %.0f ms): dropped, the CPU works the tiles out"),
				Batch.Plan.NumTiles(), Batch.Plan.S, Batch.Plan.WorkCap, Batch.Plan.FitWorkCap, Batch.Flags, Batch.Runs, Batch.BackMs);
		}
		// The pages it read are let go (a copy held keeps its slots from being written: CSCityFieldGpu.h), and the cut copy.
		Pages = FTerraceTilesGpuPages();
		CutPages = FTerraceTilesGpuPages();
		const TFunction<void(FTerraceTilesGpuResult&&)> Call = MoveTemp(Landed);
		Landed = nullptr;
		if (Call) Call(MoveTemp(Result));
	}

	virtual bool HasLanded() const override
	{
		return bLanded;
	}

	virtual bool Wait() override
	{
		check(IsInGameThread());
		// The GPU idle, then a look: a batch that ran out of room is run again there, so a round a run at the most. CityEditGpu wave 7 T7: and a
		// cut stage's runs, and its extension's batches (enqueued by the look that finds the stage back, looked at by the next).
		const int32 Rounds = Cut.IsValid() ? 2 * CSCityTerraceTilesGpu_MostRuns + 2 : CSCityTerraceTilesGpu_MostRuns;
		for (int32 Round = 0; Round <= Rounds && !bLanded && State.load(std::memory_order_acquire) == 0; Round++)
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_TerraceTilesGpuWait);
			ENQUEUE_RENDER_COMMAND(CSCityTerraceTilesWait)([this](FRHICommandListImmediate& RHICmdList)
			{
				RHICmdList.SubmitAndBlockUntilGPUIdle();
				LookAt(RHICmdList, true);
			});
			// Waited for here: the command uses this only before it returns.
			FlushRenderingCommands();
		}
		if (State.load(std::memory_order_acquire) == 1) Land();
		return bLanded;
	}

	virtual bool Poll() override
	{
		check(IsInGameThread());
		if (bLanded) return true;
		if (State.load(std::memory_order_acquire) == 1)
		{
			Land();
			return true;
		}
		// A look on the render thread, not waiting for the GPU (a batch back is read, one out of room run again); what it finds lands on a
		// later call (or by the writes' ticker). The command holds the run.
		if (!bPollLooking.exchange(true))
		{
			ENQUEUE_RENDER_COMMAND(CSCityTerraceTilesPoll)([Job = AsShared()](FRHICommandListImmediate& RHICmdList)
			{
				Job->bPollLooking.store(false);
				Job->LookAt(RHICmdList, false);
			});
		}
		return false;
	}
};

// Wave 6 X6 (11-21, round 2): every scene's render looks at the runs sent, after its visibility and before its base pass (render thread, never
// waiting, a run that ran out of room left for the next look). Why: a stroke's end comes after its frame's scene went to the GPU (the editor
// draws its viewports in UEditorEngine::Tick, Slate's input and the driver's post-tick come after), so its run goes on the GPU behind that scene,
// and its ~8 ms put the next frame's scene behind it; the render thread then waits 2.5-4 ms in the visibility of the frame after, until the GPU
// is into that scene, which held back the looks queued behind it until after the game thread's next network tick (11-21, L_NCCornerTest: the
// run back 13.4-13.6 ms after the stroke's end, the looks at 19.7-20.1, that tick at 18.5-19.7, the network building a frame later). Here,
// after that wait, the run is back (the GPU did it before that scene), so it lands in that tick (FTerraceTilesGpuRun::Poll): measured clean on
// 11-22 (X6/Tune3), the network builds 18-21 ms after the stroke's end, from 27-29 (CSCityFieldActor.cpp's CSCity.TerraceTilesGpu).
class FCSCityTerraceTilesGpu_LookExtension : public FSceneViewExtensionBase
{
public:
	explicit FCSCityTerraceTilesGpu_LookExtension(const FAutoRegister& AutoReg) : FSceneViewExtensionBase(AutoReg) {}

	virtual void PreRenderBasePass_RenderThread(FRDGBuilder& GraphBuilder, bool bDepthBufferIsPopulated) override
	{
		TArray<TWeakPtr<FCSCityTerraceTilesGpu_Job>>& Sent = FCSCityTerraceTilesGpu_Job::Sent();
		for (int32 Index = Sent.Num() - 1; Index >= 0; Index--)
		{
			const TSharedPtr<FCSCityTerraceTilesGpu_Job> Job = Sent[Index].Pin();
			if (Job && Job->State.load(std::memory_order_relaxed) == 0) Job->LookAt(GraphBuilder.RHICmdList, false, /*bNoRerun*/ true);
			if (!Job || Job->State.load(std::memory_order_relaxed) != 0) Sent.RemoveAtSwap(Index);
		}
	}
};
TSharedPtr<FCSCityTerraceTilesGpu_LookExtension, ESPMode::ThreadSafe> GCSCityTerraceTilesGpu_Look;

// Wave 5 X: tiles (row by row) into batches of TilesPerRun at the most, each while its buffers stay within BytesPerRun (one tile at least).
TArray<TArray<FIntPoint>> CSCityTerraceTilesGpu_Batches(const TArray<FIntPoint>& Tiles, int32 TileCells, const FTerraceVectorSettings& Settings, const FTerraceTilesGpuRoom& Room)
{
	TArray<TArray<FIntPoint>> Out;
	const TerraceTilesGpu::FPlan Shape = TerraceTilesGpu::MakePlan(TArray<FIntPoint>(), TileCells, Settings, uint32(FMath::Max(Room.StepsPerTile, 64)), uint32(FMath::Max(Room.Cuts, 16)), uint32(FMath::Max(Room.CutCells, 1024)), uint32(FMath::Max(Room.OutWordsPerTile, 256)));
	const int32 PerRun = FMath::Max(Room.TilesPerRun, 1);
	const uint64 Budget = uint64(FMath::Max<int64>(Room.BytesPerRun, 1));
	TSet<FIntPoint> Slots;
	for (const FIntPoint& Tile : Tiles)
	{
		// The area's slots this tile would add (the tiles within two of it).
		int32 More = 0;
		for (int32 Y = -2; Y <= 2; Y++) for (int32 X = -2; X <= 2; X++) More += Slots.Contains(Tile + FIntPoint(X, Y)) ? 0 : 1;
		const bool bFull = Out.Num() > 0 && (Out.Last().Num() >= PerRun || TerraceTilesGpu::PlanBytes(uint64(Out.Last().Num() + 1), uint64(Slots.Num() + More), Shape, uint32(FMath::Max(Room.OutWordsPerTile, 256))) > Budget);
		if (Out.Num() == 0 || bFull)
		{
			Out.AddDefaulted();
			Slots.Reset();
		}
		Out.Last().Add(Tile);
		for (int32 Y = -2; Y <= 2; Y++) for (int32 X = -2; X <= 2; X++) Slots.Add(Tile + FIntPoint(X, Y));
	}
	return Out;
}
}

TSharedPtr<FTerraceTilesGpuRun> StartTerraceTilesGpu(FTerraceTilesGpuPages&& Pages, TConstArrayView<FIntPoint> Dirty, int32 TileCells, const FTerraceVectorSettings& Settings, TFunction<void(FTerraceTilesGpuResult&&)> Landed, const FTerraceTilesGpuRoom& Room)
{
	return StartTerraceTilesGpuExact(MoveTemp(Pages), TerraceTilesGpu::RunTiles(Dirty), TileCells, Settings, MoveTemp(Landed), Room);
}

TSharedPtr<FTerraceTilesGpuRun> StartTerraceTilesGpuExact(FTerraceTilesGpuPages&& Pages, TConstArrayView<FIntPoint> InTiles, int32 TileCells, const FTerraceVectorSettings& Settings, TFunction<void(FTerraceTilesGpuResult&&)> Landed, const FTerraceTilesGpuRoom& Room)
{
	return StartTerraceTilesGpuCut(MoveTemp(Pages), InTiles, TSet<FIntPoint>(), true, nullptr, TileCells, Settings, MoveTemp(Landed), Room);
}

TSharedPtr<FTerraceTilesGpuRun> StartTerraceTilesGpuCut(FTerraceTilesGpuPages&& Pages, TConstArrayView<FIntPoint> InTiles, TSet<FIntPoint>&& Noted, bool bAllNoted, const TSharedPtr<FTerraceCutStage>& Cut, int32 TileCells, const FTerraceVectorSettings& Settings, TFunction<void(FTerraceTilesGpuResult&&)> Landed, const FTerraceTilesGpuRoom& Room)
{
	// Each once, row by row.
	TSet<FIntPoint> Unique;
	Unique.Append(InTiles);
	TArray<FIntPoint> Tiles = Unique.Array();
	Tiles.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	static TSharedPtr<FFacadeGpu> Writes = MakeShared<FFacadeGpu>();
	const TSharedRef<FCSCityTerraceTilesGpu_Job> Job = MakeShared<FCSCityTerraceTilesGpu_Job>();
	Job->Gpu = Writes;
	Job->Settings = Settings;
	Job->Settings.OnLeftSharp = nullptr;
	Job->TileCells = TileCells;
	Job->Tiles = Tiles;
	Job->Landed = MoveTemp(Landed);
	Job->MostBytes = 4ull * uint64(FMath::Max<int64>(Room.BytesPerRun, 1));
	// CityEditGpu wave 7 T7: the cut stage at its head, what it noted, the room its extension takes.
	Job->Cut = Cut;
	Job->Noted = MoveTemp(Noted);
	Job->bAllNoted = bAllNoted;
	Job->Room = Room;
	if (Tiles.Num() == 0 && !Cut.IsValid())
	{
		// Nothing to work out: landed now, never on the GPU.
		Job->State.store(1, std::memory_order_release);
		Job->Land();
		return Job;
	}
	Job->Pages = MoveTemp(Pages);
	// Wave 6 X6 (round 2): the scenes' look, made once (game thread).
	if (!GCSCityTerraceTilesGpu_Look.IsValid() && GEngine && IsInGameThread()) GCSCityTerraceTilesGpu_Look = FSceneViewExtensions::NewExtension<FCSCityTerraceTilesGpu_LookExtension>();
	// Batches of rows of tiles, TilesPerRun and BytesPerRun at most each.
	for (TArray<FIntPoint>& Some : CSCityTerraceTilesGpu_Batches(Tiles, TileCells, Job->Settings, Room))
	{
		FCSCityTerraceTilesGpu_Batch& Batch = Job->Batches.AddDefaulted_GetRef();
		Batch.Tiles = MoveTemp(Some);
		Batch.Steps = uint32(FMath::Max(Room.StepsPerTile, 64));
		Batch.Cuts = uint32(FMath::Max(Room.Cuts, 16));
		Batch.CutCells = uint32(FMath::Max(Room.CutCells, 1024));
		Batch.OutWords = uint32(FMath::Max(Room.OutWordsPerTile, 256));
	}
	ENQUEUE_RENDER_COMMAND(CSCityTerraceTilesRun)([Job](FRHICommandListImmediate& RHICmdList) { Job->Run(RHICmdList); });
	AddGpuWrite(Job);
	return Job;
}
}
