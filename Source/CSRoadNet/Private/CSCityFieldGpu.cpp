#include "CSCityFieldGpu.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityFieldActor.h"
#include "CSCityGpuWrite.h"
#include "CSCityTerraceGpu.h"
#include "CSRoadNet.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "LocalVertexFactory.h"
#include "Materials/MaterialRenderProxy.h"
#include "MeshBatch.h"
#include "Misc/App.h"
#include "PackedNormal.h"
#include "PipelineStateCache.h"
#include "PrimitiveUniformShaderParametersBuilder.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "RenderMath.h"
#include "RHIGPUReadback.h"
#include "SceneManagement.h"
#include "ShaderParameterStruct.h"

// A dab of the field's brush on the terraces or the 4 m field (CSCityFieldBrush.usf, CSCityFieldGpu.h): a thread a word of each page it
// reaches.
class FCSCityFieldDabCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFieldDabCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFieldDabCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(uint32, DabNumPages)
		SHADER_PARAMETER(uint32, DabWords)
		SHADER_PARAMETER(uint32, DabLayers)
		SHADER_PARAMETER(uint32, DabSide)
		SHADER_PARAMETER(uint32, DabBits)
		SHADER_PARAMETER(uint32, DabEmpty)
		SHADER_PARAMETER(uint32, DabLayer)
		SHADER_PARAMETER(uint32, DabMask)
		SHADER_PARAMETER(uint32, DabValue)
		SHADER_PARAMETER(uint32, DabShape)
		SHADER_PARAMETER(float, DabCellSize)
		SHADER_PARAMETER(float, DabRadius2)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, DabPages)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, DabShapes)
		// CityEditGpu B4 (wave 4 W): a polygon's corners, a fill's levels (FPageDab::EShape::Polygon, Fill).
		SHADER_PARAMETER(uint32, DabNumPoints)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, DabPoints)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, DabFill)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, DabLayer0)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, DabLayer1)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, DabLayer2)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("DAB_PROPS"), 0);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFieldDabCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFieldBrush.usf", "FieldDabCS", SF_Compute);

// CityEditGpu G4: a dab of the brush on the ground props' layers (CSCityFieldBrush.usf, CSCityFieldProps.h): a thread a cell of each page it
// reaches.
class FCSCityPropDabCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityPropDabCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityPropDabCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(uint32, DabNumPages)
		SHADER_PARAMETER(uint32, DabSide)
		SHADER_PARAMETER(uint32, DabLayer)
		SHADER_PARAMETER(uint32, DabValue)
		SHADER_PARAMETER(uint32, DabShape)
		SHADER_PARAMETER(float, DabCellSize)
		SHADER_PARAMETER(float, DabRadius)
		SHADER_PARAMETER(float, DabRadius2)
		SHADER_PARAMETER(float, DabSoft)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, DabPages)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, DabShapes)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, DabCells)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, DabSeen)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("DAB_PROPS"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityPropDabCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFieldBrush.usf", "PropDabCS", SF_Compute);

// CityEditGpu G4: the map's preview passes (CSCityFieldMap.usf), which read the same.
BEGIN_SHADER_PARAMETER_STRUCT(FCSCityFieldMapParams, )
	SHADER_PARAMETER(uint32, MapKind)
	SHADER_PARAMETER(uint32, MapLayer)
	SHADER_PARAMETER(uint32, MapNumPages)
	SHADER_PARAMETER(uint32, MapSide)
	SHADER_PARAMETER(uint32, MapWords)
	SHADER_PARAMETER(uint32, MapEmpty)
	SHADER_PARAMETER(uint32, MapCapacity)
	SHADER_PARAMETER(uint32, MapSlots)
	SHADER_PARAMETER(uint32, MapPhase)
	SHADER_PARAMETER(uint32, MapTangentX)
	SHADER_PARAMETER(uint32, MapTangentZ)
	SHADER_PARAMETER(float, MapCellSize)
	SHADER_PARAMETER(float, MapZ)
	SHADER_PARAMETER(float, MapStep)
	SHADER_PARAMETER(float, MapEdgeWidth)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, MapPages)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, MapSlotOf)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, MapPalette)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, MapPool)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, MapPropCells)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, MapCounts)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, MapArgs)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float>, MapPositions)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, MapTangents)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float>, MapTexCoords)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, MapColors)
END_SHADER_PARAMETER_STRUCT()

// A thread a row of cells of a page: a quad a run of one colour.
class FCSCityFieldMapFillsCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFieldMapFillsCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFieldMapFillsCS, FGlobalShader);
	using FParameters = FCSCityFieldMapParams;
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFieldMapFillsCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFieldMap.usf", "MapFillsCS", SF_Compute);

// A thread a line of cell sides of a terrace page: a strip a run of sides between two levels.
class FCSCityFieldMapEdgesCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFieldMapEdgesCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFieldMapEdgesCS, FGlobalShader);
	using FParameters = FCSCityFieldMapParams;
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFieldMapEdgesCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFieldMap.usf", "MapEdgesCS", SF_Compute);

// One thread: each colour's room in a mesh and its draw's arguments.
class FCSCityFieldMapArgsCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFieldMapArgsCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFieldMapArgsCS, FGlobalShader);
	using FParameters = FCSCityFieldMapParams;
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFieldMapArgsCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFieldMap.usf", "MapArgsCS", SF_Compute);

namespace CSCity
{
// CityEditGpu G4: one of the preview's meshes (CSCityFieldGpu.h), render thread only: six vertices a quad in the four streams the map's own
// tiles have (FDynamicMeshBuilder's: positions, two packed tangents, a UV, a colour; each a typed buffer the passes write and the vertex
// factory fetches from), the colours' draws (four words each, an indirect draw's arguments) with their counts, and a local vertex factory over
// the streams. The colours it draws are set by each draw (Palette).
class FMapPreviewMesh
{
public:
	FMapPreviewMesh() : Factory(GMaxRHIFeatureLevel, "CSCityFieldMapPreview") {}
	~FMapPreviewMesh()
	{
		Factory.ReleaseResource();
		for (FVertexBuffer* One : { &PositionBuffer, &TangentBuffer, &TexCoordBuffer, &ColorBuffer }) One->ReleaseResource();
	}

	uint32 Capacity = 0;
	TArray<FColor> Palette;
	TRefCountPtr<FRDGPooledBuffer> Positions;
	TRefCountPtr<FRDGPooledBuffer> Tangents;
	TRefCountPtr<FRDGPooledBuffer> TexCoords;
	TRefCountPtr<FRDGPooledBuffer> Colors;
	TRefCountPtr<FRDGPooledBuffer> Args;
	TRefCountPtr<FRDGPooledBuffer> Counts;
	FVertexBuffer PositionBuffer;
	FVertexBuffer TangentBuffer;
	FVertexBuffer TexCoordBuffer;
	FVertexBuffer ColorBuffer;
	FLocalVertexFactory Factory;

	// Room for Quads quads (the old contents dropped: every draw writes them all again), cleared, nothing drawn until a pass writes it.
	void Make(FRHICommandListImmediate& RHICmdList, uint32 Quads, const TCHAR* Name)
	{
		Factory.ReleaseResource();
		const uint32 Vertices = Quads * 6u;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityFieldMap.Make %s", Name));
		// Read back by tests too (SourceCopy).
		auto Stream = [&GraphBuilder](uint32 Bytes, uint32 Count, EPixelFormat Format, const TCHAR* StreamName, TRefCountPtr<FRDGPooledBuffer>& Out)
		{
			FRDGBufferDesc Desc = FRDGBufferDesc::CreateBufferDesc(Bytes, Count);
			Desc.Usage |= EBufferUsageFlags::SourceCopy;
			const FRDGBufferRef Buffer = GraphBuilder.CreateBuffer(Desc, StreamName);
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Buffer, Format), 0u);
			Out = GraphBuilder.ConvertToExternalBuffer(Buffer);
			GraphBuilder.SetBufferAccessFinal(Buffer, ERHIAccess::SRVMask);
		};
		Stream(sizeof(float), Vertices * 3u, PF_R32_FLOAT, TEXT("CSCityFieldMap.Positions"), Positions);
		Stream(sizeof(uint32), Vertices * 2u, PF_R32_UINT, TEXT("CSCityFieldMap.Tangents"), Tangents);
		Stream(sizeof(float), Vertices * 2u, PF_R32_FLOAT, TEXT("CSCityFieldMap.TexCoords"), TexCoords);
		Stream(sizeof(uint32), Vertices, PF_R32_UINT, TEXT("CSCityFieldMap.Colors"), Colors);
		FRDGBufferDesc ArgsDesc = FRDGBufferDesc::CreateIndirectDesc(MapPreviewMostColors * 4u);
		ArgsDesc.Usage |= EBufferUsageFlags::SourceCopy;
		const FRDGBufferRef ArgsBuffer = GraphBuilder.CreateBuffer(ArgsDesc, TEXT("CSCityFieldMap.Args"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(ArgsBuffer, PF_R32_UINT), 0u);
		Args = GraphBuilder.ConvertToExternalBuffer(ArgsBuffer);
		GraphBuilder.SetBufferAccessFinal(ArgsBuffer, ERHIAccess::IndirectArgs);
		const FRDGBufferRef CountsBuffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), MapPreviewMostColors * 3u), TEXT("CSCityFieldMap.Counts"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(CountsBuffer), 0u);
		Counts = GraphBuilder.ConvertToExternalBuffer(CountsBuffer);
		GraphBuilder.SetBufferAccessFinal(CountsBuffer, ERHIAccess::SRVMask);
		GraphBuilder.Execute();
		Capacity = Quads;

		// The vertex factory as FDynamicMeshBuilder's (DynamicMeshBuilder.cpp, FPooledDynamicMeshVertexFactory): its streams fetched by
		// hand through typed views of the buffers.
		auto View = [&RHICmdList](const TRefCountPtr<FRDGPooledBuffer>& Pooled, EPixelFormat Format)
		{
			return RHICmdList.CreateShaderResourceView(Pooled->GetRHI(), FRHIViewDesc::CreateBufferSRV().SetType(FRHIViewDesc::EBufferType::Typed).SetFormat(Format));
		};
		auto Wrap = [&RHICmdList](FVertexBuffer& Buffer, const TRefCountPtr<FRDGPooledBuffer>& Pooled)
		{
			Buffer.ReleaseResource();
			Buffer.VertexBufferRHI = Pooled->GetRHI();
			Buffer.InitResource(RHICmdList);
		};
		Wrap(PositionBuffer, Positions);
		Wrap(TangentBuffer, Tangents);
		Wrap(TexCoordBuffer, TexCoords);
		Wrap(ColorBuffer, Colors);
		FLocalVertexFactory::FDataType Data;
		Data.PositionComponent = FVertexStreamComponent(&PositionBuffer, 0, sizeof(FVector3f), VET_Float3);
		Data.PositionComponentSRV = View(Positions, PF_R32_FLOAT);
		Data.TangentBasisComponents[0] = FVertexStreamComponent(&TangentBuffer, 0, 2 * sizeof(FPackedNormal), VET_PackedNormal, EVertexStreamUsage::ManualFetch);
		Data.TangentBasisComponents[1] = FVertexStreamComponent(&TangentBuffer, sizeof(FPackedNormal), 2 * sizeof(FPackedNormal), VET_PackedNormal, EVertexStreamUsage::ManualFetch);
		Data.TangentsSRV = View(Tangents, PF_R8G8B8A8_SNORM);
		Data.TextureCoordinates.Add(FVertexStreamComponent(&TexCoordBuffer, 0, sizeof(FVector2f), VET_Float2, EVertexStreamUsage::ManualFetch));
		Data.TextureCoordinatesSRV = View(TexCoords, PF_G32R32F);
		Data.NumTexCoords = 1;
		Data.LightMapCoordinateIndex = 0;
		Data.ColorComponent = FVertexStreamComponent(&ColorBuffer, 0, sizeof(FColor), VET_Color, EVertexStreamUsage::ManualFetch);
		Data.ColorComponentsSRV = View(Colors, PF_R8G8B8A8);
		Factory.SetData(RHICmdList, Data);
		Factory.InitResource(RHICmdList);
	}

	bool IsReady() const { return Capacity > 0 && Factory.IsInitialized(); }
};

FMapPreviewGpu::FMapPreviewGpu() = default;

FMapPreviewGpu::~FMapPreviewGpu()
{
	// The meshes' render resources go on the render thread (the map's proxy lets go of the last reference there, the actor here).
	if (!Fills && !Edges) return;
	if (IsInRenderingThread())
	{
		Fills.Reset();
		Edges.Reset();
		return;
	}
	ENQUEUE_RENDER_COMMAND(CSCityFieldMapGone)([Doomed = MoveTemp(Fills), Also = MoveTemp(Edges)](FRHICommandListImmediate&) mutable
	{
		Doomed.Reset();
		Also.Reset();
	});
}
FRDGBufferRef UploadPageWords(FRDGBuilder& GraphBuilder, const TArray<uint32>& Words, const TCHAR* Name)
{
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), uint32(FMath::Max(Words.Num(), 1)));
	Desc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Buffer = GraphBuilder.CreateBuffer(Desc, Name);
	static const uint32 Zero = 0u;
	if (Words.Num() > 0) GraphBuilder.QueueBufferUpload(Buffer, Words.GetData(), uint64(Words.Num()) * sizeof(uint32));
	else GraphBuilder.QueueBufferUpload(Buffer, &Zero, sizeof(uint32));
	return Buffer;
}

TArray<TArray<uint32>> ReadBuffersForTest(const TArray<TRefCountPtr<FRDGPooledBuffer>>& Buffers)
{
	TArray<TArray<uint32>> Out;
	Out.SetNum(Buffers.Num());
	ENQUEUE_RENDER_COMMAND(CSCityPagesReadForTest)([Buffers, &Out](FRHICommandListImmediate& RHICmdList)
	{
		TArray<TUniquePtr<FRHIGPUBufferReadback>> Backs;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityPages.ReadForTest"));
		for (const TRefCountPtr<FRDGPooledBuffer>& Buffer : Buffers)
		{
			Backs.Add(MakeUnique<FRHIGPUBufferReadback>(TEXT("CSCityPages.ReadbackForTest")));
			if (!Buffer.IsValid()) continue;
			const FRDGBufferRef Registered = GraphBuilder.RegisterExternalBuffer(Buffer);
			AddEnqueueCopyPass(GraphBuilder, Backs.Last().Get(), Registered, uint32(Buffer->Desc.GetSize()));
			// Back as the passes that bind it leave it.
			GraphBuilder.SetBufferAccessFinal(Registered, ERHIAccess::SRVMask);
		}
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 I = 0; I < Buffers.Num(); I++)
		{
			if (!Buffers[I].IsValid()) continue;
			FRHIGPUBufferReadback& Back = *Backs[I];
			for (int32 Round = 0; Round < 1000 && !Back.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
			const uint32 Bytes = uint32(Buffers[I]->Desc.GetSize());
			if (const void* Data = Back.Lock(Bytes))
			{
				Out[I].SetNumUninitialized(int32(Bytes / sizeof(uint32)));
				FMemory::Memcpy(Out[I].GetData(), Data, Bytes);
				Back.Unlock();
			}
		}
	});
	FlushRenderingCommands();
	return Out;
}

FPageReadback::~FPageReadback()
{
	if (!Readback) return;
	FRHIGPUBufferReadback* Doomed = Readback;
	ENQUEUE_RENDER_COMMAND(CSCityPagesReadbackGone)([Doomed](FRHICommandListImmediate&) { delete Doomed; });
}

bool FPageReadback::Look(bool bWait)
{
	if (State.load(std::memory_order_acquire) != 0) return true;
	// The command made none: it will never come.
	if (!Readback)
	{
		State.store(2, std::memory_order_release);
		return true;
	}
	for (int32 Round = 0; bWait && Round < 2000 && !Readback->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
	if (!Readback->IsReady())
	{
		if (!bWait) return false;
		// The GPU idle and still not back: given up on, so that nothing waits for it again.
		State.store(2, std::memory_order_release);
		return true;
	}
	const uint32 Bytes = uint32(Data.Num()) * sizeof(uint32);
	if (const void* Source = Readback->Lock(Bytes))
	{
		FMemory::Memcpy(Data.GetData(), Source, Bytes);
		Readback->Unlock();
		State.store(1, std::memory_order_release);
	}
	else State.store(2, std::memory_order_release);
	return true;
}

void FPagePool::BeginSlots(int32 Need, const TMap<FIntPoint, uint32>* Also)
{
	Holders.RemoveAll([](const FHolder& Holder) { return !Holder.IsHeld(); });
	Taken.Init(false, Capacity);
	auto Take = [this](uint32 Entry)
	{
		if (Entry == 0u || (Config.bUniform && (Entry & TerraceUniformEntry) != 0u)) return;
		if (int32(Entry - 1u) < Capacity) Taken[int32(Entry - 1u)] = true;
	};
	for (const TPair<FIntPoint, uint32>& Pair : Entries) Take(Pair.Value);
	if (Also) for (const TPair<FIntPoint, uint32>& Pair : *Also) Take(Pair.Value);
	for (const TPair<FIntPoint, int32>& Pair : Stroke) Take(uint32(Pair.Value) + 1u);
	for (const FHolder& Holder : Holders) for (const int32 Slot : Holder.Slots) if (Slot < Capacity) Taken[Slot] = true;
	NextFree = 0;
	const int32 Free = Capacity - Taken.CountSetBits();
	if (Free < Need) Grow(Capacity + FMath::Max(Capacity / 2, Need - Free + 16));
}

int32 FPagePool::AllocateSlot()
{
	while (NextFree < Taken.Num() && Taken[NextFree]) NextFree++;
	if (NextFree >= Taken.Num()) Grow(Capacity + FMath::Max(Capacity / 2, 16));
	while (Taken[NextFree]) NextFree++;
	Taken[NextFree] = true;
	Written++;
	return NextFree++;
}

void FPagePool::Grow(int32 NewCapacity)
{
	const TSharedPtr<FPagePoolBuffers> Old = Buffers;
	const TSharedPtr<FPagePoolBuffers> New = MakeShared<FPagePoolBuffers>();
	ENQUEUE_RENDER_COMMAND(CSCityPagesGrow)([Old, New, Layers = Config.Layers, Words = uint64(Config.Words()), Stride = uint32(Config.Stride), OldCapacity = uint64(Capacity), NewCapacity = uint32(NewCapacity), Name = Config.Name](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityPages.Grow"));
		for (int32 Layer = 0; Layer < Layers; Layer++)
		{
			FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(Stride, uint32(uint64(NewCapacity) * Words * sizeof(uint32) / Stride));
			Desc.Usage |= EBufferUsageFlags::SourceCopy;
			const FRDGBufferRef Buffer = GraphBuilder.CreateBuffer(Desc, Name);
			// Every slot of the old one, where they were; nothing else is read before it is written (a pool of words starts cleared).
			if (Old && Old->Layers.IsValidIndex(Layer) && Old->Layers[Layer].IsValid() && OldCapacity > 0) AddCopyBufferPass(GraphBuilder, Buffer, 0, GraphBuilder.RegisterExternalBuffer(Old->Layers[Layer]), 0, OldCapacity * Words * sizeof(uint32));
			else if (Stride == sizeof(uint32)) AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Buffer), 0u);
			New->Layers.Add(GraphBuilder.ConvertToExternalBuffer(Buffer));
			GraphBuilder.SetBufferAccessFinal(Buffer, ERHIAccess::SRVMask);
		}
		GraphBuilder.Execute();
	});
	Buffers = New;
	Capacity = NewCapacity;
	Taken.SetNum(NewCapacity, false);
	// The copies made before read the old pool: in this one their slots are free.
	Holders.Reset();
	bGrew = true;
}

void FPagePool::Upload(const TArray<int32>& Slots, TArray<uint32> Words)
{
	if (Slots.Num() == 0 || !Buffers) return;
	ENQUEUE_RENDER_COMMAND(CSCityPagesUpload)([Pool = Buffers, Slots, Words = MoveTemp(Words), Layers = Config.Layers, PageBytes = uint64(Config.Words()) * sizeof(uint32)](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityPages.Upload"));
		const FRDGBufferRef Staging = UploadPageWords(GraphBuilder, Words, TEXT("CSCityPages.Staging"));
		for (int32 Layer = 0; Layer < Layers; Layer++)
		{
			const FRDGBufferRef Target = GraphBuilder.RegisterExternalBuffer(Pool->Layers[Layer]);
			for (int32 I = 0; I < Slots.Num(); I++) AddCopyBufferPass(GraphBuilder, Target, uint64(Slots[I]) * PageBytes, Staging, (uint64(I) * Layers + Layer) * PageBytes, PageBytes);
			GraphBuilder.SetBufferAccessFinal(Target, ERHIAccess::SRVMask);
		}
		GraphBuilder.Execute();
	});
}

FPagePool::FTable FPagePool::MakeTable(const TMap<FIntPoint, uint32>* Over, bool bWithStroke) const
{
	FTable Out;
	TMap<FIntPoint, uint32> All = Entries;
	if (Over) for (const TPair<FIntPoint, uint32>& Pair : *Over) All.Add(Pair.Key, Pair.Value);
	// CityEditGpu B4 (wave 5 X): a stroke's pages as View reads them.
	if (bWithStroke) for (const TPair<FIntPoint, int32>& Pair : Stroke) All.Add(Pair.Key, uint32(Pair.Value) + 1u);
	if (All.Num() == 0) return Out;
	FIntPoint Min(MAX_int32, MAX_int32);
	FIntPoint Max(MIN_int32, MIN_int32);
	for (const TPair<FIntPoint, uint32>& Pair : All)
	{
		Min = Min.ComponentMin(Pair.Key);
		Max = Max.ComponentMax(Pair.Key);
	}
	Out.First = Min;
	Out.Size = Max - Min + FIntPoint(1, 1);
	Out.Words.SetNumZeroed(Out.Size.X * Out.Size.Y);
	for (const TPair<FIntPoint, uint32>& Pair : All)
	{
		Out.Words[(Pair.Key.Y - Min.Y) * Out.Size.X + (Pair.Key.X - Min.X)] = Pair.Value;
		if (!Config.bUniform || (Pair.Value & TerraceUniformEntry) == 0u) Out.Slots.Add(int32(Pair.Value - 1u));
	}
	return Out;
}

void FPagePool::Hold(TFunction<bool()> IsHeld, TArray<int32> Slots)
{
	FHolder& Holder = Holders.AddDefaulted_GetRef();
	Holder.IsHeld = MoveTemp(IsHeld);
	Holder.Slots = MoveTemp(Slots);
}

bool FPagePool::Dab(const FPageDab& InDab, const TMap<FIntPoint, uint32>* Also, TArray<FIntPoint>* OutReached)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityPages_Dab);
	if (!bStroke)
	{
		bStroke = true;
		Stroke.Reset();
		StrokeDabs = 0;
		ReadDabs = 0;
	}
	if (OutReached) OutReached->Reset();
	const double Cell = Config.CellCm;
	const int32 Side = Config.Side;
	const bool bDisc = InDab.Shape == FPageDab::EShape::Disc;
	const bool bBox = InDab.Shape == FPageDab::EShape::Box;
	const bool bPolygon = InDab.Shape == FPageDab::EShape::Polygon;
	const bool bFill = InDab.Shape == FPageDab::EShape::Fill;
	const double Radius = InDab.Radius;
	const uint32 CellMask = Config.Bits >= 32 ? 0xFFFFFFFFu : (1u << Config.Bits) - 1u;
	const uint32 Mask = Config.bFloat ? 0xFFFFFFFFu : InDab.Mask & CellMask;
	const uint32 Value = Config.bFloat ? FMath::AsUInt(InDab.FloatValue) : InDab.Value & Mask;
	// CityEditGpu B4 (wave 4 W): a polygon's and a fill's only on a pool of bits; a fill's values one a cell of its box.
	if ((bPolygon || bFill) && Config.bFloat) return false;
	if (bPolygon && InDab.Points.Num() < 3) return false;
	if (bPolygon && InDab.Points.Num() > FPageDab::MaxPoints)
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("CSCity field: a polygon of %d corners not written (FPageDab::MaxPoints %d)"), InDab.Points.Num(), FPageDab::MaxPoints);
		return false;
	}
	if (bFill && int64(InDab.Fill.Num()) != int64(InDab.Last.X - InDab.First.X + 1) * int64(InDab.Last.Y - InDab.First.Y + 1)) return false;
	// A soft float: a cell goes from what it held (unset as 0), so it changes even one that held nothing. A float of no page is unset, which
	// only taking it off (hard, below 0) keeps.
	const bool bSoft = Config.bFloat && bDisc && InDab.Soft > 0.0 && InDab.FloatValue >= 0.0f;
	auto Unchanged = [Mask, Value, bSoft, bFloat = Config.bFloat, FloatValue = InDab.FloatValue](uint32 Was)
	{
		if (bFloat) return !bSoft && !(FloatValue >= 0.0f);
		return ((Was & ~Mask) | Value) == Was;
	};
	// The cells: a box's (a polygon's and a fill's too), or those of the disc's box (the CPU's loop went over them), and the pages they are on: a
	// page none of whose cells has its middle within the radius is not reached.
	FIntPoint Low = InDab.First;
	FIntPoint High = InDab.Last;
	if (bDisc)
	{
		Low = FIntPoint(FMath::FloorToInt32((InDab.Centre.X - Radius) / Cell), FMath::FloorToInt32((InDab.Centre.Y - Radius) / Cell));
		High = FIntPoint(FMath::FloorToInt32((InDab.Centre.X + Radius) / Cell), FMath::FloorToInt32((InDab.Centre.Y + Radius) / Cell));
	}
	if (High.X < Low.X || High.Y < Low.Y) return false;
	auto PageOf = [Side](int32 C) { return FMath::FloorToInt32(double(C) / double(Side)); };
	// A fill's: a page's levels as its own words (the pool's empty cell where none is given); false when it gives none.
	const uint32 EmptyCell = Config.Empty & CellMask;
	const int32 PerWord = FMath::Max(32 / FMath::Max(Config.Bits, 1), 1);
	auto FillPage = [&](const FIntPoint& Key, TArray<uint32>& Out)
	{
		uint32 EmptyWord = 0u;
		for (int32 K = 0; K < PerWord; K++) EmptyWord |= EmptyCell << uint32(K * Config.Bits);
		Out.Init(EmptyWord, Config.Words());
		const FIntPoint PageFirst = Key * Side;
		const int32 Width = High.X - Low.X + 1;
		bool bAny = false;
		for (int32 Y = FMath::Max(Low.Y, PageFirst.Y); Y <= FMath::Min(High.Y, PageFirst.Y + Side - 1); Y++)
		{
			for (int32 X = FMath::Max(Low.X, PageFirst.X); X <= FMath::Min(High.X, PageFirst.X + Side - 1); X++)
			{
				const uint32 Level = uint32(uint16(InDab.Fill[(Y - Low.Y) * Width + (X - Low.X)])) & CellMask;
				if (Level == EmptyCell) continue;
				const int32 Index = (Y - PageFirst.Y) * Side + (X - PageFirst.X);
				const uint32 Shift = uint32((Index % PerWord) * Config.Bits);
				uint32& Word = Out[Index / PerWord];
				Word = (Word & ~(CellMask << Shift)) | (Level << Shift);
				bAny = true;
			}
		}
		return bAny;
	};
	TArray<FIntPoint> Reached;
	TArray<FIntPoint> Fresh;
	TArray<uint32> FillWords;
	TArray<uint32> PageFill;
	for (int32 PageY = PageOf(Low.Y); PageY <= PageOf(High.Y); PageY++)
	{
		for (int32 PageX = PageOf(Low.X); PageX <= PageOf(High.X); PageX++)
		{
			const FIntPoint Key(PageX, PageY);
			if (bDisc)
			{
				const int32 X0 = FMath::Max(Low.X, PageX * Side);
				const int32 X1 = FMath::Min(High.X, PageX * Side + Side - 1);
				const int32 Y0 = FMath::Max(Low.Y, PageY * Side);
				const int32 Y1 = FMath::Min(High.Y, PageY * Side + Side - 1);
				const FVector2D Near(FMath::Clamp(InDab.Centre.X, (X0 + 0.5) * Cell, (X1 + 0.5) * Cell), FMath::Clamp(InDab.Centre.Y, (Y0 + 0.5) * Cell, (Y1 + 0.5) * Cell));
				if (FVector2D::DistSquared(Near, InDab.Centre) > Radius * Radius) continue;
			}
			if (bFill && !FillPage(Key, PageFill)) continue;
			if (!Stroke.Contains(Key))
			{
				// Nothing it would change: no page where it writes what a cell of no page holds, or a page all one value that it keeps; a fill, a page
				// all one level (none of its cells is empty).
				const uint32 Entry = Entries.FindRef(Key);
				const bool bUniform = Config.bUniform && (Entry & TerraceUniformEntry) != 0u;
				if (bFill && bUniform && (Entry & CellMask) != EmptyCell) continue;
				if (!bFill && Entry == 0u && Unchanged(Config.Empty & CellMask)) continue;
				if (!bFill && bUniform && Unchanged(Entry & CellMask)) continue;
				Fresh.Add(Key);
			}
			Reached.Add(Key);
			if (bFill) FillWords.Append(PageFill);
		}
	}
	if (Reached.Num() == 0) return false;
	// Its pages' first touch of the stroke: a slot of their own, the page's cells copied in by the pass first.
	TMap<FIntPoint, uint32> Sources;
	if (Fresh.Num() > 0)
	{
		BeginSlots(Fresh.Num(), Also);
		for (const FIntPoint& Key : Fresh)
		{
			Sources.Add(Key, Entries.FindRef(Key));
			Stroke.Add(Key, AllocateSlot());
		}
	}
	TArray<FUintVector4> List;
	TArray<FVector4f> Shapes;
	const double PageCm = double(Side) * Cell;
	for (const FIntPoint& Key : Reached)
	{
		const int32 Slot = Stroke.FindChecked(Key);
		const uint32* Source = Sources.Find(Key);
		// The page's entry from before the stroke: what a soft prop dab fades from.
		List.Add(FUintVector4(uint32(Slot), Source ? *Source : uint32(Slot) + 1u, Entries.FindRef(Key), 0u));
		// Relative to the page's corner, where the cells' middles are exact; a box's cells relative to the page's first; a polygon's page by its
		// first cell less the dab's first (its corners are in cells from that).
		const FIntPoint FirstCell = Key * Side;
		const FVector2D Middle = InDab.Centre - FVector2D(Key) * PageCm;
		if (bBox) Shapes.Add(FVector4f(float(Low.X - FirstCell.X), float(Low.Y - FirstCell.Y), float(High.X - FirstCell.X), float(High.Y - FirstCell.Y)));
		else if (bPolygon) Shapes.Add(FVector4f(float(FirstCell.X - Low.X), float(FirstCell.Y - Low.Y), 0.0f, 0.0f));
		else Shapes.Add(FVector4f(float(Middle.X), float(Middle.Y), 0.0f, 0.0f));
	}
	TArray<FVector4f> Points;
	if (bPolygon) for (const FVector2f& Point : InDab.Points) Points.Add(FVector4f(Point.X, Point.Y, 0.0f, 0.0f));
	StrokeDabs++;
	if (OutReached) *OutReached = Reached;
	const uint32 Words = uint32(Config.Words());
	const uint32 Shape = uint32(InDab.Shape);
	ENQUEUE_RENDER_COMMAND(CSCityPagesDab)([Pool = Buffers, List = MoveTemp(List), Shapes = MoveTemp(Shapes), Points = MoveTemp(Points), FillWords = MoveTemp(FillWords), Config = Config, Words, Shape,
		Layer = uint32(InDab.Layer), Mask, Value, Radius = float(Radius), Radius2 = float(Radius * Radius), Soft = bSoft ? float(InDab.Soft) : 0.0f](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityPages.Dab"));
		TArray<FRDGBufferRef, TInlineAllocator<5>> Layers;
		for (const TRefCountPtr<FRDGPooledBuffer>& One : Pool->Layers) Layers.Add(GraphBuilder.RegisterExternalBuffer(One));
		const FRDGBufferSRVRef PagesSRV = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, List, TEXT("CSCityPages.DabPages"), false, true).SRV;
		const FRDGBufferSRVRef ShapesSRV = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Shapes, TEXT("CSCityPages.DabShapes"), false, true).SRV;
		// A pool of fewer layers binds a scratch word for the others, which the pass never touches.
		FRDGBufferRef Spare = nullptr;
		auto LayerUAV = [&](int32 Index)
		{
			if (Layers.IsValidIndex(Index)) return GraphBuilder.CreateUAV(Layers[Index]);
			if (!Spare) Spare = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1), TEXT("CSCityPages.NoLayer"));
			return GraphBuilder.CreateUAV(Spare);
		};
		if (Config.bFloat && Layers.Num() >= 2)
		{
			// A thread a cell; the cells and the stroke's weights, a float4 a cell each.
			FCSCityPropDabCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityPropDabCS::FParameters>();
			Params->DabNumPages = uint32(List.Num());
			Params->DabSide = uint32(Config.Side);
			Params->DabLayer = Layer;
			Params->DabValue = Value;
			Params->DabShape = Shape;
			Params->DabCellSize = float(Config.CellCm);
			Params->DabRadius = Radius;
			Params->DabRadius2 = Radius2;
			Params->DabSoft = Soft;
			Params->DabPages = PagesSRV;
			Params->DabShapes = ShapesSRV;
			Params->DabCells = GraphBuilder.CreateUAV(Layers[0]);
			Params->DabSeen = GraphBuilder.CreateUAV(Layers[1]);
			TShaderMapRef<FCSCityPropDabCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityPages.PropDab"), Shader, Params, FComputeShaderUtils::GetGroupCountWrapped(List.Num() * Config.Side * Config.Side, 64));
		}
		else
		{
			FCSCityFieldDabCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityFieldDabCS::FParameters>();
			Params->DabNumPages = uint32(List.Num());
			Params->DabWords = Words;
			Params->DabLayers = uint32(Config.Layers);
			Params->DabSide = uint32(Config.Side);
			Params->DabBits = uint32(Config.Bits);
			Params->DabEmpty = Config.Empty;
			Params->DabLayer = Layer;
			Params->DabMask = Mask;
			Params->DabValue = Value;
			Params->DabShape = Shape;
			Params->DabCellSize = float(Config.CellCm);
			Params->DabRadius2 = Radius2;
			Params->DabPages = PagesSRV;
			Params->DabShapes = ShapesSRV;
			// A polygon's corners and a fill's levels; one stand-in each where the dab has none (the pass reads them only for its shape).
			static const TArray<FVector4f> NoPoints = { FVector4f(0.0f, 0.0f, 0.0f, 0.0f) };
			static const TArray<uint32> NoFill = { 0u };
			Params->DabNumPoints = uint32(Points.Num());
			Params->DabPoints = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Points.Num() > 0 ? Points : NoPoints, TEXT("CSCityPages.DabPoints"), false, true).SRV;
			Params->DabFill = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, FillWords.Num() > 0 ? FillWords : NoFill, TEXT("CSCityPages.DabFill"), false, true).SRV;
			Params->DabLayer0 = LayerUAV(0);
			Params->DabLayer1 = LayerUAV(1);
			Params->DabLayer2 = LayerUAV(2);
			TShaderMapRef<FCSCityFieldDabCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityPages.Dab"), Shader, Params, FComputeShaderUtils::GetGroupCountWrapped(int32(uint32(List.Num()) * Words), 64));
		}
		for (const FRDGBufferRef One : Layers) GraphBuilder.SetBufferAccessFinal(One, ERHIAccess::SRVMask);
		GraphBuilder.Execute();
	});
	return true;
}

TSharedPtr<FPageReadback> FPagePool::ReadStroke(EPageKind Kind)
{
	if (!bStroke || Stroke.Num() == 0 || !Buffers) return nullptr;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityPages_ReadStroke);
	ReadDabs = StrokeDabs;
	const TSharedRef<FPageReadback> Readback = MakeShared<FPageReadback>();
	Readback->Kind = Kind;
	Readback->Layers = Config.LayersRead();
	Readback->Words = Config.Words();
	TArray<int32> Slots;
	for (const TPair<FIntPoint, int32>& Pair : Stroke)
	{
		Readback->Pages.Add(Pair.Key);
		Slots.Add(Pair.Value);
	}
	Readback->Data.SetNumZeroed(Slots.Num() * Readback->Layers * Readback->Words);
	ENQUEUE_RENDER_COMMAND(CSCityPagesReadStroke)([Pool = Buffers, Readback, Slots = MoveTemp(Slots), NumLayers = Readback->Layers, Words = uint32(Readback->Words)](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityPages.ReadStroke"));
		TArray<FRDGBufferRef, TInlineAllocator<5>> Layers;
		for (int32 L = 0; L < NumLayers && L < Pool->Layers.Num(); L++) Layers.Add(GraphBuilder.RegisterExternalBuffer(Pool->Layers[L]));
		// The stroke's slots, every layer read, out into one buffer and read back.
		const uint64 PageBytes = uint64(Words) * sizeof(uint32);
		FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), uint32(Slots.Num() * NumLayers) * Words);
		Desc.Usage |= EBufferUsageFlags::SourceCopy;
		const FRDGBufferRef Out = GraphBuilder.CreateBuffer(Desc, TEXT("CSCityPages.StrokeOut"));
		for (int32 I = 0; I < Slots.Num(); I++) for (int32 L = 0; L < Layers.Num(); L++) AddCopyBufferPass(GraphBuilder, Out, (uint64(I) * NumLayers + L) * PageBytes, Layers[L], uint64(Slots[I]) * PageBytes, PageBytes);
		Readback->Readback = new FRHIGPUBufferReadback(TEXT("CSCityPages.StrokeReadback"));
		AddEnqueueCopyPass(GraphBuilder, Readback->Readback, Out, uint32(Desc.GetSize()));
		for (const FRDGBufferRef One : Layers) GraphBuilder.SetBufferAccessFinal(One, ERHIAccess::SRVMask);
		GraphBuilder.Execute();
	});
	return Readback;
}

TArray<FIntPoint> FPagePool::EndStroke()
{
	TArray<FIntPoint> Out;
	for (const TPair<FIntPoint, int32>& Pair : Stroke)
	{
		Entries.Add(Pair.Key, uint32(Pair.Value) + 1u);
		Out.Add(Pair.Key);
	}
	Stroke.Reset();
	bStroke = false;
	StrokeDabs = 0;
	ReadDabs = 0;
	return Out;
}

uint32 FPagePool::View(const FIntPoint& Key) const
{
	if (const int32* Slot = Stroke.Find(Key)) return uint32(*Slot) + 1u;
	return Entries.FindRef(Key);
}

TArray<FIntPoint> FPagePool::ViewedPages() const
{
	TSet<FIntPoint> Out;
	for (const TPair<FIntPoint, uint32>& Pair : Entries) Out.Add(Pair.Key);
	for (const TPair<FIntPoint, int32>& Pair : Stroke) Out.Add(Pair.Key);
	return Out.Array();
}

FFieldResident::FFieldResident()
	: Pool([]()
	{
		FPagePool::FConfig Config;
		Config.Layers = 3;
		Config.Side = 16;
		Config.Bits = 8;
		Config.CellCm = 400.0;
		Config.Empty = 0u;
		Config.Name = TEXT("CSCityField.Pool");
		return Config;
	}())
{
}

void FFieldResident::Sync(const TMap<FIntPoint, FCSCityFieldPage>& Pages)
{
	if (!bAll && Dirty.Num() == 0) return;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_Sync);
	// Pages written again from the CPU copy: the cells, the styles and the heights, four bytes to a word, as the passes read them. A page
	// that went, no entry.
	TArray<FIntPoint> Keys;
	if (bAll)
	{
		for (auto It = Pool.Entries.CreateIterator(); It; ++It) if (!Pages.Contains(It.Key())) It.RemoveCurrent();
		Pages.GetKeys(Keys);
	}
	else for (const FIntPoint& Key : Dirty)
	{
		if (Pages.Contains(Key)) Keys.Add(Key);
		else Pool.Entries.Remove(Key);
	}
	if (Keys.Num() > 0)
	{
		const int32 Words = Pool.Config.Words();
		TArray<uint32> Data;
		Data.SetNumZeroed(Keys.Num() * Pool.Config.Layers * Words);
		TArray<int32> Slots;
		Pool.BeginSlots(Keys.Num());
		for (int32 I = 0; I < Keys.Num(); I++)
		{
			const FCSCityFieldPage& Page = Pages[Keys[I]];
			const int32 Slot = Pool.AllocateSlot();
			Pool.Entries.Add(Keys[I], uint32(Slot) + 1u);
			Slots.Add(Slot);
			uint32* Out = &Data[I * Pool.Config.Layers * Words];
			for (int32 Cell = 0; Cell < Words * 4; Cell++)
			{
				const uint32 Shift = uint32(Cell & 3) * 8u;
				if (Page.Cells.IsValidIndex(Cell)) Out[Cell >> 2] |= uint32(Page.Cells[Cell]) << Shift;
				if (Page.Styles.IsValidIndex(Cell)) Out[Words + (Cell >> 2)] |= uint32(Page.Styles[Cell]) << Shift;
				if (Page.Heights.IsValidIndex(Cell)) Out[2 * Words + (Cell >> 2)] |= uint32(uint8(Page.Heights[Cell])) << Shift;
			}
		}
		Pool.Upload(Slots, MoveTemp(Data));
	}
	Dirty.Reset();
	bAll = false;
	bPublish = true;
}

TSharedPtr<FFacadeFieldGpu> FFieldResident::Update(const TMap<FIntPoint, FCSCityFieldPage>& Pages)
{
	// A stroke on: the copy from before it, so that a write running now never sees half a stroke.
	if (Pool.IsStroke() || (Latest && !bAll && !bPublish && Dirty.Num() == 0)) return Latest;
	if (!Latest && !bAll && !bPublish && Dirty.Num() == 0 && Pool.Entries.Num() == 0) return nullptr;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_Update);
	// Pages dropped on the CPU (emptied), whether or not they were told of; then what changed there.
	for (auto It = Pool.Entries.CreateIterator(); It; ++It) if (!Pages.Contains(It.Key())) It.RemoveCurrent();
	Sync(Pages);
	bPublish = false;
	LastWritten = Pool.Written;
	bLastNewPool = Pool.bGrew;
	Capacity = Pool.Capacity;
	Pool.Written = 0;
	Pool.bGrew = false;
	if (Pool.Entries.Num() == 0)
	{
		Latest = nullptr;
		return nullptr;
	}
	// The copy: its table, and the pool's buffers as they are now (the cells as Pages, the styles as Styles).
	const FPagePool::FTable Table = Pool.MakeTable();
	const TSharedPtr<FFacadeFieldGpu> Copy = MakeShared<FFacadeFieldGpu>();
	Copy->FirstPage = Table.First;
	Copy->TableSize = Table.Size;
	Pool.Hold([Weak = TWeakPtr<FFacadeFieldGpu>(Copy)]() { return Weak.IsValid(); }, Table.Slots);
	ENQUEUE_RENDER_COMMAND(CSCityFieldPublish)([Copy, Buffers = Pool.Buffers, Words = Table.Words](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityField.Publish"));
		GraphBuilder.QueueBufferExtraction(UploadPageWords(GraphBuilder, Words, TEXT("CSCityField.Table")), &Copy->Table, ERHIAccess::SRVMask);
		GraphBuilder.Execute();
		if (Buffers && Buffers->Layers.Num() >= 2)
		{
			Copy->Pages = Buffers->Layers[0];
			Copy->Styles = Buffers->Layers[1];
		}
	});
	Latest = Copy;
	return Latest;
}

TMap<FIntPoint, TArray<uint8>> ReadFieldForTest(const FFieldResident& Resident, const TSharedPtr<FFacadeFieldGpu>& Copy)
{
	TMap<FIntPoint, TArray<uint8>> Out;
	if (!Copy || !Resident.Pool.Buffers) return Out;
	// The copy's table, cells and styles, and the heights from the pool now.
	TArray<TRefCountPtr<FRDGPooledBuffer>> Buffers;
	ENQUEUE_RENDER_COMMAND(CSCityFieldReadForTestBuffers)([Copy, Pool = Resident.Pool.Buffers, &Buffers](FRHICommandListImmediate&)
	{
		Buffers = { Copy->Table, Copy->Pages, Copy->Styles, Pool->Layers.IsValidIndex(2) ? Pool->Layers[2] : TRefCountPtr<FRDGPooledBuffer>() };
	});
	FlushRenderingCommands();
	const TArray<TArray<uint32>> Read = ReadBuffersForTest(Buffers);
	const FIntPoint Size = Copy->TableSize;
	for (int32 I = 0; I < Read[0].Num() && I < Size.X * Size.Y; I++)
	{
		const uint32 Entry = Read[0][I];
		if (Entry == 0u) continue;
		TArray<uint8>& Bytes = Out.Add(Copy->FirstPage + FIntPoint(I % Size.X, I / Size.X));
		Bytes.SetNumZeroed(3 * 256);
		const int64 Base = int64(Entry - 1u) * 256;
		for (int32 Layer = 0; Layer < 3; Layer++)
		{
			const TArray<uint32>& Words = Read[Layer + 1];
			for (int32 Cell = 0; Cell < 256; Cell++)
			{
				const int64 Byte = Base + Cell;
				if (Byte / 4 < Words.Num()) Bytes[Layer * 256 + Cell] = uint8((Words[int32(Byte / 4)] >> ((Byte & 3) * 8)) & 0xFFu);
			}
		}
	}
	return Out;
}

bool GrowMapPreview(const TSharedRef<FMapPreviewGpu>& Gpu, uint32 Fills, uint32 Edges)
{
	// Powers of two from MapPreviewFirstQuads, at most MapPreviewMostQuads; never smaller, so that a stroke's preview grows them a few times
	// at most. Edges only once a stroke asks for some.
	auto Wanted = [](uint32 Held, uint32 Need)
	{
		if (Need <= Held) return Held;
		return FMath::Min(FMath::Max(FMath::RoundUpToPowerOfTwo(FMath::Min(Need, MapPreviewMostQuads)), MapPreviewFirstQuads), MapPreviewMostQuads);
	};
	const uint32 NewFills = Wanted(Gpu->AskedFills, FMath::Max(Fills, 1u));
	const uint32 NewEdges = Edges > 0 ? Wanted(Gpu->AskedEdges, Edges) : Gpu->AskedEdges;
	if (NewFills == Gpu->AskedFills && NewEdges == Gpu->AskedEdges) return false;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_GrowMapPreview);
	Gpu->AskedFills = NewFills;
	Gpu->AskedEdges = NewEdges;
	// CityEditGpu G4, 11-19: made on the render thread, where the draws enqueued after it find them; the game thread waits for nothing
	// (it flushed here before, so as to hand the buffers to two components).
	ENQUEUE_RENDER_COMMAND(CSCityFieldMapGrow)([Gpu, NewFills, NewEdges](FRHICommandListImmediate& RHICmdList)
	{
		auto Make = [&RHICmdList](TUniquePtr<FMapPreviewMesh>& Mesh, uint32 Quads, const TCHAR* Name)
		{
			if (Quads == 0 || (Mesh && Mesh->Capacity == Quads)) return;
			if (!Mesh) Mesh = MakeUnique<FMapPreviewMesh>();
			Mesh->Make(RHICmdList, Quads, Name);
		};
		Make(Gpu->Fills, NewFills, TEXT("Fills"));
		Make(Gpu->Edges, NewEdges, TEXT("Edges"));
	});
	return true;
}

void DrawMapPreview(const TSharedRef<FMapPreviewGpu>& Gpu, const FPagePool& Pool, const FMapPreviewDraw& Draw)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_DrawMapPreview);
	// The pages as the shader's MapPages, two rows each (corners in world cm), and the layer read.
	TArray<FUintVector4> Pages;
	for (const FMapPreviewPage& Page : Draw.Pages)
	{
		const FVector2f Corner = FVector2f(FVector2D(Page.Key) * MapPreviewPageCm);
		Pages.Add(FUintVector4(Page.Views[0], Page.Views[1], Page.Views[2], Page.Views[3]));
		Pages.Add(FUintVector4(Page.Views[4], (Page.bRight ? 1u : 0u) | (Page.bUp ? 2u : 0u), FMath::AsUInt(Corner.X), FMath::AsUInt(Corner.Y)));
	}
	// CityEditGpu wave 8 L8: the building maps' layer is the byte of a cell's word (their pool has one layer).
	const int32 Layer = Draw.Kind == EPageKind::Field ? FMath::Clamp(Draw.Layer, 0, Pool.Config.Layers - 1) : Draw.Kind == EPageKind::Props ? FMath::Clamp(Draw.Layer, 0, 2)
		: Draw.Kind == EPageKind::Building ? FMath::Clamp(Draw.Layer, 0, 3) : 0;
	// A cell's value where there is no page, as the shader reads one: a byte (the 4 m field's, the building bitmap's), sixteen bits, a float's.
	const bool bBytes = Draw.Kind == EPageKind::Field || Draw.Kind == EPageKind::Bitmap;
	const uint32 Empty = Draw.Kind == EPageKind::Terrace ? (Pool.Config.Empty & 0xFFFFu) : bBytes ? (Pool.Config.Empty & 0xFFu) : Pool.Config.Empty;
	// The tangents every vertex has, packed as FDynamicMeshBuilder::AddVertex packs those the map's proxy gives it for its tiles.
	const FVector3f AxisX(1.0f, 0.0f, 0.0f);
	const FVector3f AxisY(0.0f, 1.0f, 0.0f);
	const FVector3f AxisZ(0.0f, 0.0f, 1.0f);
	FPackedNormal PackedX;
	PackedX = AxisX;
	FPackedNormal PackedZ;
	PackedZ = AxisZ;
	PackedZ.Vector.W = GetBasisDeterminantSignByte(FPackedNormal(AxisX), FPackedNormal(AxisY), FPackedNormal(AxisZ));
	const uint32 TangentX = PackedX.Vector.Packed;
	const uint32 TangentZ = PackedZ.Vector.Packed;
	TArray<FColor> Palette = Draw.Palette;
	Palette.SetNum(FMath::Min(Palette.Num(), int32(MapPreviewMostColors)));
	TArray<uint32> Colors;
	for (const FColor& Color : Palette) Colors.Add(Color.DWColor());
	ENQUEUE_RENDER_COMMAND(CSCityFieldMapPreview)([Gpu, Buffers = Pool.Buffers, Pages = MoveTemp(Pages), Palette = MoveTemp(Palette), Colors = MoveTemp(Colors), Slots = Draw.Slots, Config = Pool.Config,
		Kind = Draw.Kind, FillZ = Draw.FillZ, Step = Draw.Step, EdgeWidth = Draw.EdgeWidth, Layer, Empty, TangentX, TangentZ](FRHICommandListImmediate& RHICmdList)
	{
		FMapPreviewMesh* Fills = Gpu->Fills.Get();
		FMapPreviewMesh* Edges = Gpu->Edges.Get();
		if (!Fills) return;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityFieldMap.Preview"));
		const uint32 NumPages = uint32(Pages.Num() / 2);
		// The layer read: the props' cells are their first, a float4 a cell, the layer a component of it; the building maps' their only one, a
		// word a cell, the layer a byte of it.
		const bool bProps = Kind == EPageKind::Props;
		const int32 PoolIndex = bProps || Kind == EPageKind::Building ? 0 : Layer;
		const bool bPool = Buffers && Buffers->Layers.IsValidIndex(PoolIndex) && Buffers->Layers[PoolIndex].IsValid();
		FRDGBufferRef PoolLayer = bPool ? GraphBuilder.RegisterExternalBuffer(Buffers->Layers[PoolIndex]) : nullptr;
		// The fills where the map has colours for the kind (none for the terraces, whose levels the map does not fill: ACSCityFieldActor::
		// MapSets), the edges for the terraces: each on its own, so that the terraces' empty palette leaves their edges drawn.
		const bool bPages = NumPages > 0 && bPool;
		const bool bFills = bPages && Palette.Num() > 0;
		const bool bEdges = bPages && Kind == EPageKind::Terrace;
		FRDGBufferSRVRef PagesSRV = nullptr;
		FRDGBufferSRVRef SlotsSRV = nullptr;
		FRDGBufferSRVRef PaletteSRV = nullptr;
		FRDGBufferSRVRef WhiteSRV = nullptr;
		FRDGBufferSRVRef PoolSRV = nullptr;
		FRDGBufferSRVRef PropCellsSRV = nullptr;
		if (bFills || bEdges)
		{
			static const TArray<uint32> NoWords = { 0u };
			static const TArray<FVector4f> NoCells = { FVector4f(-1.0f, -1.0f, -1.0f, 0.0f) };
			static const TArray<uint32> White = { FColor::White.DWColor() };
			PagesSRV = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Pages, TEXT("CSCityFieldMap.Pages"), false, true).SRV;
			SlotsSRV = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Slots.Num() > 0 ? Slots : NoWords, TEXT("CSCityFieldMap.Slots"), false, true).SRV;
			PaletteSRV = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Colors.Num() > 0 ? Colors : NoWords, TEXT("CSCityFieldMap.Palette"), false, true).SRV;
			WhiteSRV = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, White, TEXT("CSCityFieldMap.White"), false, true).SRV;
			PoolSRV = bProps ? CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, NoWords, TEXT("CSCityFieldMap.NoPool"), false, true).SRV : GraphBuilder.CreateSRV(FRDGBufferSRVDesc(PoolLayer));
			PropCellsSRV = bProps ? GraphBuilder.CreateSRV(FRDGBufferSRVDesc(PoolLayer)) : CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, NoCells, TEXT("CSCityFieldMap.NoPropCells"), false, true).SRV;
		}
		// A mesh: its colours' counts cleared, and, with pages, its quads counted, its colours given their room and draws, and its quads
		// written; without, its draws drawing nothing. Each pass its own parameters: AddPass clears what its shader does not read.
		auto Write = [&](FMapPreviewMesh& Mesh, bool bEdges, uint32 NumSlots)
		{
			const FRDGBufferRef Counts = GraphBuilder.RegisterExternalBuffer(Mesh.Counts);
			const FRDGBufferRef Args = GraphBuilder.RegisterExternalBuffer(Mesh.Args);
			const FRDGBufferRef Positions = GraphBuilder.RegisterExternalBuffer(Mesh.Positions);
			const FRDGBufferRef Tangents = GraphBuilder.RegisterExternalBuffer(Mesh.Tangents);
			const FRDGBufferRef TexCoords = GraphBuilder.RegisterExternalBuffer(Mesh.TexCoords);
			const FRDGBufferRef VertexColors = GraphBuilder.RegisterExternalBuffer(Mesh.Colors);
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Counts), 0u);
			if (NumSlots == 0)
			{
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Args, PF_R32_UINT), 0u);
			}
			else
			{
				auto Params = [&](uint32 Phase)
				{
					FCSCityFieldMapParams* Out = GraphBuilder.AllocParameters<FCSCityFieldMapParams>();
					Out->MapKind = uint32(Kind);
					Out->MapLayer = uint32(Layer);
					Out->MapNumPages = NumPages;
					Out->MapSide = uint32(Config.Side);
					Out->MapWords = uint32(Config.Words());
					Out->MapEmpty = Empty;
					Out->MapCapacity = Mesh.Capacity;
					Out->MapSlots = NumSlots;
					Out->MapPhase = Phase;
					Out->MapTangentX = TangentX;
					Out->MapTangentZ = TangentZ;
					Out->MapCellSize = float(Config.CellCm);
					Out->MapZ = FillZ;
					Out->MapStep = Step;
					Out->MapEdgeWidth = EdgeWidth;
					Out->MapPages = PagesSRV;
					Out->MapSlotOf = SlotsSRV;
					Out->MapPalette = bEdges ? WhiteSRV : PaletteSRV;
					Out->MapPool = PoolSRV;
					Out->MapPropCells = PropCellsSRV;
					Out->MapCounts = GraphBuilder.CreateUAV(Counts);
					Out->MapArgs = GraphBuilder.CreateUAV(Args, PF_R32_UINT);
					Out->MapPositions = GraphBuilder.CreateUAV(Positions, PF_R32_FLOAT);
					Out->MapTangents = GraphBuilder.CreateUAV(Tangents, PF_R32_UINT);
					Out->MapTexCoords = GraphBuilder.CreateUAV(TexCoords, PF_R32_FLOAT);
					Out->MapColors = GraphBuilder.CreateUAV(VertexColors, PF_R32_UINT);
					return Out;
				};
				const FIntVector Groups = bEdges ? FComputeShaderUtils::GetGroupCountWrapped(int32(NumPages * 2u * uint32(Config.Side + 1)), 64) : FComputeShaderUtils::GetGroupCountWrapped(int32(NumPages * uint32(Config.Side)), 64);
				TShaderMapRef<FCSCityFieldMapEdgesCS> EdgesShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
				TShaderMapRef<FCSCityFieldMapFillsCS> FillsShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
				TShaderMapRef<FCSCityFieldMapArgsCS> ArgsShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
				if (bEdges) FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFieldMap.CountEdges %u pages", NumPages), EdgesShader, Params(0u), Groups);
				else FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFieldMap.CountFills %u pages", NumPages), FillsShader, Params(0u), Groups);
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFieldMap.Args"), ArgsShader, Params(0u), FIntVector(1, 1, 1));
				if (bEdges) FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFieldMap.WriteEdges %u pages", NumPages), EdgesShader, Params(1u), Groups);
				else FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFieldMap.WriteFills %u pages", NumPages), FillsShader, Params(1u), Groups);
			}
			// The map's proxy draws from them: the streams fetched by hand, the arguments read by the draws.
			GraphBuilder.SetBufferAccessFinal(Counts, ERHIAccess::SRVMask);
			GraphBuilder.SetBufferAccessFinal(Args, ERHIAccess::IndirectArgs);
			for (const FRDGBufferRef Stream : { Positions, Tangents, TexCoords, VertexColors }) GraphBuilder.SetBufferAccessFinal(Stream, ERHIAccess::SRVMask);
		};
		Write(*Fills, false, bFills ? uint32(Palette.Num()) : 0u);
		if (Edges) Write(*Edges, true, bEdges ? 1u : 0u);
		if (PoolLayer) GraphBuilder.SetBufferAccessFinal(PoolLayer, ERHIAccess::SRVMask);
		GraphBuilder.Execute();
		Fills->Palette = bFills ? Palette : TArray<FColor>();
		if (Edges) Edges->Palette = bEdges ? TArray<FColor>({ FColor::White }) : TArray<FColor>();
		Gpu->bDrawn = bFills || (bEdges && Edges != nullptr);
	});
}

void CollectMapPreview(const FMapPreviewGpu& Gpu, int32 ViewIndex, FMeshElementCollector& Collector, const FMaterialRenderProxy* FillMaterial, const FMaterialRenderProxy* EdgeMaterial)
{
	if (!Gpu.bDrawn) return;
	// As FDynamicMeshBuilder::GetMesh makes the map's tiles' (identity transform, world positions; the settings the map's proxy gives it), a
	// draw a colour whose arguments the passes wrote.
	FPrimitiveUniformShaderParametersBuilder Builder;
	Builder.Defaults()
		.LocalToWorld(FMatrix::Identity)
		.PreviousLocalToWorld(FMatrix::Identity)
		.ActorWorldPosition(FVector::ZeroVector)
		.WorldBounds(FBoxSphereBounds(EForceInit::ForceInit))
		.LocalBounds(FBoxSphereBounds(EForceInit::ForceInit))
		.ReceivesDecals(false)
		.OutputVelocity(true);
	FDynamicPrimitiveUniformBuffer& Primitive = Collector.AllocateOneFrameResource<FDynamicPrimitiveUniformBuffer>();
	Primitive.Set(Collector.GetRHICommandList(), Builder);
	auto Add = [&](const FMapPreviewMesh* Mesh, const FMaterialRenderProxy* Parent)
	{
		if (!Mesh || !Parent || !Mesh->IsReady() || !Mesh->Args.IsValid()) return;
		for (int32 Slot = 0; Slot < Mesh->Palette.Num(); Slot++)
		{
			FMeshBatch& Batch = Collector.AllocateMesh();
			FMeshBatchElement& Element = Batch.Elements[0];
			Batch.VertexFactory = &Mesh->Factory;
			Batch.MaterialRenderProxy = &Collector.AllocateOneFrameResource<FColoredMaterialRenderProxy>(Parent, Mesh->Palette[Slot]);
			Batch.CastShadow = true;
			Batch.bWireframe = false;
			Batch.bCanApplyViewModeOverrides = false;
			Batch.bUseWireframeSelectionColoring = false;
			Batch.ReverseCulling = false;
			Batch.bDisableBackfaceCulling = true;
			Batch.Type = PT_TriangleList;
			Batch.DepthPriorityGroup = SDPG_Foreground;
			Batch.bUseSelectionOutline = true;
			Element.PrimitiveUniformBufferResource = &Primitive.UniformBuffer;
			Element.IndexBuffer = nullptr;
			Element.FirstIndex = 0;
			Element.NumPrimitives = 0;
			Element.MinVertexIndex = 0;
			Element.MaxVertexIndex = Mesh->Capacity * 6u - 1u;
			Element.IndirectArgsBuffer = Mesh->Args->GetRHI();
			Element.IndirectArgsOffset = uint32(Slot) * 4u * sizeof(uint32);
			Collector.AddMesh(ViewIndex, Batch);
		}
	};
	Add(Gpu.Fills.Get(), FillMaterial);
	Add(Gpu.Edges.Get(), EdgeMaterial);
}

void WarmFieldPipelines()
{
	check(IsInGameThread());
	static bool bWarmed = false;
	if (bWarmed || !FApp::CanEverRender()) return;
	bWarmed = true;
	// CityEditGpu G4, 11-19: the editor's first stroke waited 411 ms for one of these, made cold on the render thread while the game thread
	// flushed. Asked for as a pipeline cache's precompile is (bFromFileCache): made on a worker, and nothing made to wait for it; a pass
	// that runs before it is done waits only for what is left.
	ENQUEUE_RENDER_COMMAND(CSCityFieldWarmPipelines)([](FRHICommandListImmediate& RHICmdList)
	{
		FGlobalShaderMap* Map = GetGlobalShaderMap(GMaxRHIFeatureLevel);
		// A shader not there (yet) is left alone: its pipeline is made when it is first used, as before.
		auto Warm = [&RHICmdList, Map](FShaderType& Type)
		{
			const TShaderRef<FShader> Shader = Map ? Map->GetShader(&Type) : TShaderRef<FShader>();
			if (!Shader.IsValid()) return;
			if (FRHIComputeShader* Compute = static_cast<FRHIComputeShader*>(Shader.GetRHIShaderBase(SF_Compute, /*bRequired*/ false))) PipelineStateCache::GetAndOrCreateComputePipelineState(RHICmdList, Compute, /*bFromFileCache*/ true);
		};
		Warm(FCSCityFieldDabCS::GetStaticType());
		Warm(FCSCityPropDabCS::GetStaticType());
		Warm(FCSCityFieldMapFillsCS::GetStaticType());
		Warm(FCSCityFieldMapEdgesCS::GetStaticType());
		Warm(FCSCityFieldMapArgsCS::GetStaticType());
	});
}

TArray<FMapPreviewQuad> ReadMapPreviewForTest(const TSharedPtr<FMapPreviewGpu>& Gpu, bool bEdges)
{
	TArray<FMapPreviewQuad> Out;
	if (!Gpu) return Out;
	TArray<TRefCountPtr<FRDGPooledBuffer>> Buffers;
	TArray<FColor> Palette;
	bool bDrawn = false;
	ENQUEUE_RENDER_COMMAND(CSCityFieldMapReadForTest)([Gpu, bEdges, &Buffers, &Palette, &bDrawn](FRHICommandListImmediate&)
	{
		const FMapPreviewMesh* Mesh = bEdges ? Gpu->Edges.Get() : Gpu->Fills.Get();
		bDrawn = Gpu->bDrawn;
		if (!Mesh || !Mesh->IsReady()) return;
		Buffers = { Mesh->Args, Mesh->Positions, Mesh->Colors };
		Palette = Mesh->Palette;
	});
	FlushRenderingCommands();
	if (!bDrawn || Buffers.Num() < 3) return Out;
	const TArray<TArray<uint32>> Read = ReadBuffersForTest(Buffers);
	// Each colour's draw: its vertices from its first, six a quad (corners 0 2 1 0 3 2: the first the box's least, the second its most).
	for (int32 Slot = 0; Slot < Palette.Num() && Slot * 4 + 2 < Read[0].Num(); Slot++)
	{
		const uint32 Vertices = Read[0][Slot * 4];
		const uint32 First = Read[0][Slot * 4 + 2];
		for (uint32 V = First; V + 5 < First + Vertices; V += 6)
		{
			if (int64(V + 1) * 3 > Read[1].Num() || int64(V) >= Read[2].Num()) break;
			FMapPreviewQuad& Quad = Out.AddDefaulted_GetRef();
			auto At = [&Read](uint32 Vertex, int32 Axis) { return double(FMath::AsFloat(Read[1][int32(Vertex) * 3 + Axis])); };
			Quad.Min = FVector2D(At(V, 0), At(V, 1));
			Quad.Max = FVector2D(At(V + 1, 0), At(V + 1, 1));
			Quad.Z = At(V, 2);
			Quad.Color = FColor(Read[2][int32(V)]);
		}
	}
	return Out;
}
}
