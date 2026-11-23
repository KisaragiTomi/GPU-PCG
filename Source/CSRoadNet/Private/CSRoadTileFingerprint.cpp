#include "CSRoadTileFingerprint.h"

#include "CSRoadGpuShaders.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

// The words the shader reads a road's geometry as (CSRoadTileFingerprint.usf: TFP_EDGE_WORDS, TFP_NODE_WORDS).
static_assert(sizeof(CSRoad::EdgeGeometry) == 58 * sizeof(uint32), "EdgeGeometry must be the 58 words CSRoadTileFingerprint.usf reads");
static_assert(sizeof(CSRoad::EdgeNodeGeometry) == 79 * sizeof(uint32), "EdgeNodeGeometry must be the 79 words CSRoadTileFingerprint.usf reads");

// A candidate tile's fingerprint (CSRoadTileFingerprint.h): a thread group a candidate, a road a thread.
class FCSRoadTileFingerprintCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadTileFingerprintCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadTileFingerprintCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, TfpCandidates)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint2>, TfpRanges)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, TfpReads)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, TfpRoads)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FTfpEdge>, TfpEdgeGeometry)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FTfpEdgeNode>, TfpStartNodeGeometry)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FTfpEdgeNode>, TfpEndNodeGeometry)
		SHADER_PARAMETER(FUintVector4, TfpSeed)
		SHADER_PARAMETER(uint32, TfpNumCandidates)
		SHADER_PARAMETER(uint32, TfpGroupsX)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TfpFingerprints)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("TILE_FINGERPRINT_STORE"), 0);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadTileFingerprintCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadTileFingerprint.usf", "TileFingerprintCS", SF_Compute);

// What a build committed, into the table: a thread an entry.
class FCSRoadTileFingerprintStoreCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadTileFingerprintStoreCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadTileFingerprintStoreCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, TfpStores)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TfpTable)
		SHADER_PARAMETER(uint32, TfpNumStores)
		SHADER_PARAMETER(uint32, TfpTableSlots)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("TILE_FINGERPRINT_STORE"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadTileFingerprintStoreCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadTileFingerprint.usf", "TileFingerprintStoreCS", SF_Compute);

// G3's compaction, as CSCityGpuDirty.cpp binds it (CSCityGroundFingerprint.usf's GpuDirtyCompactCS, the same parameters), run here in the
// round trip's graph against a copy of the table: a thread a candidate.
class FCSRoadTileDirtyCompactCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadTileDirtyCompactCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadTileDirtyCompactCS, FGlobalShader);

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
IMPLEMENT_GLOBAL_SHADER(FCSRoadTileDirtyCompactCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundFingerprint.usf", "GpuDirtyCompactCS", SF_Compute);

namespace CSRoad
{
namespace
{
// G3's list entry with one lane (CSCityGpuDirty.cpp): the candidate, the lanes it changed in, the payload (4 words), the fingerprint (2).
constexpr uint32 CSRoadTileFingerprint_Stride = 8u;

// The list: its count, then an entry a candidate.
uint32 CSRoadTileFingerprint_ListWords(int32 NumCandidates)
{
	return 1u + uint32(NumCandidates) * CSRoadTileFingerprint_Stride;
}

// Render thread, in the round trip's graph once its geometry passes are in: the scan's passes over that geometry. Returns the list to read back.
FRDGBufferRef CSRoadTileFingerprint_AddPasses(FRDGBuilder& GraphBuilder, const FGpuGeometryOutput& Geometry, const FTileScanInput& In, CSCity::FGpuDirtyTable::FGpu& Table)
{
	RDG_EVENT_SCOPE(GraphBuilder, "CSRoad.TileFingerprints");
	const uint32 Count = uint32(In.Candidates.Num());
	// The table grown to hold every slot given so far, what it held kept (as CSCityGpuDirty.cpp grows its tables); a new one is cleared first, so
	// that it is never read unwritten.
	FRDGBufferRef TableBuffer = nullptr;
	if (!Table.Buffer.IsValid() || Table.Slots < In.TableSlots)
	{
		const uint32 Slots = FMath::Max3(In.TableSlots, Table.Slots * 2u, 64u);
		TableBuffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Slots * 2u), TEXT("CSRoad.TileFingerprints.Table"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(TableBuffer), 0u);
		if (Table.Buffer.IsValid() && Table.Slots > 0)
		{
			const FRDGBufferRef Old = GraphBuilder.RegisterExternalBuffer(Table.Buffer, TEXT("CSRoad.TileFingerprints.OldTable"));
			AddCopyBufferPass(GraphBuilder, TableBuffer, 0, Old, 0, uint64(Table.Slots) * 2u * sizeof(uint32));
		}
		Table.Slots = Slots;
	}
	else TableBuffer = GraphBuilder.RegisterExternalBuffer(Table.Buffer, TEXT("CSRoad.TileFingerprints.Table"));
	GraphBuilder.QueueBufferExtraction(TableBuffer, &Table.Buffer, ERHIAccess::UAVCompute);
	// Compared with a copy: the table takes this build's fingerprints only once it has committed them (CommitTileScan).
	const FRDGBufferRef Compared = GraphBuilder.CreateBuffer(TableBuffer->Desc, TEXT("CSRoad.TileFingerprints.Compared"));
	AddCopyBufferPass(GraphBuilder, Compared, TableBuffer);

	const FRDGBufferSRVRef Candidates = GpuDetail::UploadSRV(GraphBuilder, In.Candidates, TEXT("CSRoad.TileFingerprints.Candidates"));
	const FRDGBufferRef Fingerprints = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Count * 2u), TEXT("CSRoad.TileFingerprints.New"));
	const FRDGBufferRef Payloads = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Count), TEXT("CSRoad.TileFingerprints.Payloads"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Fingerprints), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Payloads), 0u);
	{
		FCSRoadTileFingerprintCS::FParameters* Parameters = GraphBuilder.AllocParameters<FCSRoadTileFingerprintCS::FParameters>();
		Parameters->TfpCandidates = Candidates;
		Parameters->TfpRanges = GpuDetail::UploadSRV(GraphBuilder, In.Ranges, TEXT("CSRoad.TileFingerprints.Ranges"));
		Parameters->TfpReads = GpuDetail::UploadSRV(GraphBuilder, In.Reads, TEXT("CSRoad.TileFingerprints.Reads"));
		Parameters->TfpRoads = GpuDetail::UploadSRV(GraphBuilder, In.Roads, TEXT("CSRoad.TileFingerprints.Roads"));
		Parameters->TfpEdgeGeometry = GraphBuilder.CreateSRV(Geometry.EdgeGeometry);
		Parameters->TfpStartNodeGeometry = GraphBuilder.CreateSRV(Geometry.StartNodeGeometry);
		Parameters->TfpEndNodeGeometry = GraphBuilder.CreateSRV(Geometry.EndNodeGeometry);
		Parameters->TfpSeed = In.Seed;
		Parameters->TfpNumCandidates = Count;
		// A group a candidate, in rows of at most 65535.
		const uint32 GroupsX = FMath::Min(Count, 65535u);
		Parameters->TfpGroupsX = GroupsX;
		Parameters->TfpFingerprints = GraphBuilder.CreateUAV(Fingerprints);
		TShaderMapRef<FCSRoadTileFingerprintCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoad.TileFingerprint (%u tiles)", Count), Shader, Parameters,
			FIntVector(int32(GroupsX), int32(FMath::DivideAndRoundUp(Count, GroupsX)), 1));
	}

	// The list: its count, then an entry a candidate whose fingerprint differs from the copy's, or that is fresh (G3's compaction).
	FRDGBufferDesc ListDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSRoadTileFingerprint_ListWords(int32(Count)));
	ListDesc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef List = GraphBuilder.CreateBuffer(ListDesc, TEXT("CSRoad.TileFingerprints.List"));
	const FRDGBufferUAVRef ListUAV = GraphBuilder.CreateUAV(List);
	AddClearUAVPass(GraphBuilder, ListUAV, 0u);
	FCSRoadTileDirtyCompactCS::FParameters* Compact = GraphBuilder.AllocParameters<FCSRoadTileDirtyCompactCS::FParameters>();
	Compact->DirtyCandidates = Candidates;
	Compact->DirtyFingerprints = GraphBuilder.CreateSRV(Fingerprints);
	Compact->DirtyPayloads = GraphBuilder.CreateSRV(Payloads);
	Compact->DirtyTable = GraphBuilder.CreateUAV(Compared);
	Compact->DirtyList = ListUAV;
	Compact->DirtyNumCandidates = Count;
	Compact->DirtyLanes = 1u;
	Compact->DirtyLaneMask = 1u;
	TShaderMapRef<FCSRoadTileDirtyCompactCS> CompactShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoad.TileDirtyCompact"), CompactShader, Compact, FComputeShaderUtils::GetGroupCount(int32(Count), 64));
	return List;
}

// Game thread: the list as it came back (Words: null when it did not).
void CSRoadTileFingerprint_Read(FTileScan& Scan, const TArray<uint32>* Words)
{
	Scan.bLanded = true;
	Scan.Changed.Reset();
	Scan.Fingerprints.Reset();
	const int32 Count = Scan.Candidates.Num();
	if (!Words || Words->Num() < int32(CSRoadTileFingerprint_ListWords(Count)))
	{
		// Not read: every candidate taken as changed, which writes too much but never too little.
		Scan.bRead = false;
		for (int32 Candidate = 0; Candidate < Count; Candidate++)
		{
			Scan.Changed.Add(Candidate);
			Scan.Fingerprints.Add(0);
		}
		return;
	}
	const uint32* Data = Words->GetData();
	const uint32 Listed = FMath::Min(Data[0], uint32(Count));
	for (uint32 Index = 0; Index < Listed; Index++)
	{
		const uint32* Row = Data + 1 + Index * CSRoadTileFingerprint_Stride;
		if (Row[0] >= uint32(Count)) continue;
		Scan.Changed.Add(int32(Row[0]));
		Scan.Fingerprints.Add(uint64(Row[6]) | (uint64(Row[7]) << 32));
	}
	Scan.bRead = true;
}

// Game thread: the stores (slot, fingerprint low, high, 0) into the table, on the render thread after every scan already queued and before
// those to come.
void CSRoadTileFingerprint_Store(const TSharedRef<CSCity::FGpuDirtyTable::FGpu>& Table, TArray<FUintVector4>&& Stores)
{
	ENQUEUE_RENDER_COMMAND(CSRoadTileFingerprintStore)([Table, Stores = MoveTemp(Stores)](FRHICommandListImmediate& RHICmdList)
	{
		// The scan that found them grew the table to hold their slots.
		if (!Table->Buffer.IsValid()) return;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoad.TileFingerprintStore"));
		const FRDGBufferRef Buffer = GraphBuilder.RegisterExternalBuffer(Table->Buffer, TEXT("CSRoad.TileFingerprints.Table"));
		FCSRoadTileFingerprintStoreCS::FParameters* Parameters = GraphBuilder.AllocParameters<FCSRoadTileFingerprintStoreCS::FParameters>();
		Parameters->TfpStores = GpuDetail::UploadSRV(GraphBuilder, Stores, TEXT("CSRoad.TileFingerprints.Stores"));
		Parameters->TfpTable = GraphBuilder.CreateUAV(Buffer);
		Parameters->TfpNumStores = uint32(Stores.Num());
		Parameters->TfpTableSlots = Table->Slots;
		TShaderMapRef<FCSRoadTileFingerprintStoreCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoad.TileFingerprintStore (%d)", Stores.Num()), Shader, Parameters, FComputeShaderUtils::GetGroupCount(Stores.Num(), 64));
		GraphBuilder.QueueBufferExtraction(Buffer, &Table->Buffer, ERHIAccess::UAVCompute);
		GraphBuilder.Execute();
	});
}

// A pointer's low (Half 0) or high (1) word: a composition by identity.
uint32 CSRoadTileFingerprint_Word(const void* Pointer, int32 Half)
{
	return uint32(uint64(reinterpret_cast<UPTRINT>(Pointer)) >> (32 * Half));
}
}

TSet<FIntPoint> FTileScan::ChangedTiles() const
{
	TSet<FIntPoint> Out;
	for (const int32 Candidate : Changed) Out.Add(Candidates[Candidate].Key);
	return Out;
}

TSharedRef<FTileScan> MakeTileScan(FTileState& State, const FTileNetwork& Network, const FGraph& Graph, const TMap<int32, int32>& RoadOfSpec, const TArray<FIntPoint>& Tiles,
	uint64 Seed)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoad_MakeTileScan);
	const TSharedRef<FTileScanInput> In = MakeShared<FTileScanInput>();
	const TSharedRef<FTileScan> Scan = MakeShared<FTileScan>();
	Scan->Candidates.Reserve(Tiles.Num());
	Scan->Incomplete.Init(false, Tiles.Num());
	In->Candidates.Reserve(Tiles.Num());
	In->Ranges.Reserve(Tiles.Num());
	// A road several tiles read goes up once.
	TMap<int32, uint32> RecordOf;
	for (int32 Index = 0; Index < Tiles.Num(); Index++)
	{
		const FIntPoint& Tile = Tiles[Index];
		bool bGiven = false;
		const int32 Slot = State.Fingerprints.Acquire(Tile, bGiven);
		if (bGiven) State.Unstored.Add(Tile);
		const uint32 First = uint32(In->Reads.Num());
		// What its mesh is made from: its roads and the roads at their nodes.
		if (const TArray<int32>* Own = Network.InTile(Tile))
		{
			for (const int32 Spec : Network.Around(*Own, {}, 1))
			{
				const int32* Road = RoadOfSpec.Find(Spec);
				if (!Road)
				{
					Scan->Incomplete[Index] = true;
					continue;
				}
				uint32 Record = 0;
				if (const uint32* Known = RecordOf.Find(Spec)) Record = *Known;
				else
				{
					const FRoadInstance& Instance = Graph.Roads[*Road];
					const uint64 Key = Network.Roads[Spec].Key;
					Record = uint32(In->Roads.Num() / 3);
					RecordOf.Add(Spec, Record);
					In->Roads.Add(FUintVector4(uint32(Instance.Entity), uint32(Key), uint32(Key >> 32), 0u));
					In->Roads.Add(FUintVector4(CSRoadTileFingerprint_Word(Instance.EdgeComposition, 0), CSRoadTileFingerprint_Word(Instance.EdgeComposition, 1),
						CSRoadTileFingerprint_Word(Instance.StartComposition, 0), CSRoadTileFingerprint_Word(Instance.StartComposition, 1)));
					In->Roads.Add(FUintVector4(CSRoadTileFingerprint_Word(Instance.EndComposition, 0), CSRoadTileFingerprint_Word(Instance.EndComposition, 1), 0u, 0u));
				}
				In->Reads.Add(Record);
			}
		}
		CSCity::FGpuDirtyCandidate& Candidate = Scan->Candidates.AddDefaulted_GetRef();
		Candidate.Key = Tile;
		Candidate.Slot = Slot;
		Candidate.bFresh = State.Unstored.Contains(Tile) || Scan->Incomplete[Index];
		In->Ranges.Add(FUintVector2(First, uint32(In->Reads.Num()) - First));
		In->Candidates.Add(FUintVector4(uint32(Tile.X), uint32(Tile.Y), uint32(Slot), Candidate.bFresh ? 1u : 0u));
	}
	ensureMsgf(!Scan->Incomplete.Contains(true), TEXT("CSRoad: a road tile's detection reads a road its sub-graph does not hold"));
	In->Seed = FUintVector4(uint32(Seed), uint32(Seed >> 32), 0u, 0u);
	In->TableSlots = uint32(State.Fingerprints.Capacity());
	Scan->Input = In;
	Scan->Generation = State.Fingerprints.Generation();
	return Scan;
}

TUniquePtr<FRefineCountsReadback> StartTileRoundTrip(FGpuGeometryInput&& Geometry, FGpuRoadMeshInput&& Mesh, TSharedPtr<const void> KeepAlive, bool bTables,
	const TSharedPtr<FTileScan>& Scan, CSCity::FGpuDirtyTable* Table)
{
	FRefineCountsExtra Extra;
	Extra.bTables = bTables;
	if (Scan && Scan->Input && Table && Scan->Candidates.Num() > 0)
	{
		Extra.Words.Add(CSRoadTileFingerprint_ListWords(Scan->Candidates.Num()));
		Extra.AddPasses = [In = Scan->Input.ToSharedRef(), Gpu = Table->Gpu](FRDGBuilder& GraphBuilder, const FGpuGeometryOutput& Geometry)
		{
			return TArray<FRDGBufferRef>{ CSRoadTileFingerprint_AddPasses(GraphBuilder, Geometry, *In, *Gpu) };
		};
	}
	return MakeUnique<FRefineCountsReadback>(MoveTemp(Geometry), MoveTemp(Mesh), MoveTemp(KeepAlive), MoveTemp(Extra));
}

bool FinishTileRoundTrip(FRefineCountsReadback& Readback, FGpuGeometryInput& OutGeometry, FGpuRoadMeshInput& OutMesh, FGpuGeometryResult& OutResult,
	FPooledGeometry& OutShared, FString& OutError, FTileScan* Scan)
{
	TArray<TArray<uint32>> Extra;
	const bool bFinished = Readback.Finish(OutGeometry, OutMesh, OutResult, OutShared, OutError, &Extra);
	if (Scan) CSRoadTileFingerprint_Read(*Scan, bFinished && Extra.Num() > 0 ? &Extra[0] : nullptr);
	return bFinished;
}

void CommitTileScan(FTileState& State, const FTileScan* Scan, const TMap<FIntPoint, TArray<int32>>& Dirty)
{
	// A tile left without roads is removed, or will be once written: its slot goes, and a tile there again is fresh.
	for (const TPair<FIntPoint, TArray<int32>>& Pair : Dirty)
	{
		if (Pair.Value.Num() > 0) continue;
		State.Fingerprints.Release(Pair.Key);
		State.Unstored.Remove(Pair.Key);
	}
	if (!Scan || !Scan->bLanded || Scan->Generation != State.Fingerprints.Generation()) return;
	TArray<FUintVector4> Stores;
	Stores.Reserve(Scan->Changed.Num());
	for (int32 Index = 0; Index < Scan->Changed.Num(); Index++)
	{
		const int32 Changed = Scan->Changed[Index];
		const CSCity::FGpuDirtyCandidate& Candidate = Scan->Candidates[Changed];
		// Let go of just now.
		if (State.Fingerprints.Find(Candidate.Key) != Candidate.Slot) continue;
		// Nothing to store: compared as fresh until a scan stores it.
		if (!Scan->bRead || Scan->Incomplete[Changed])
		{
			State.Unstored.Add(Candidate.Key);
			continue;
		}
		const uint64 Fingerprint = Scan->Fingerprints[Index];
		Stores.Add(FUintVector4(uint32(Candidate.Slot), uint32(Fingerprint), uint32(Fingerprint >> 32), 0u));
		State.Unstored.Remove(Candidate.Key);
	}
	if (Stores.Num() > 0) CSRoadTileFingerprint_Store(State.Fingerprints.Gpu, MoveTemp(Stores));
}
}
