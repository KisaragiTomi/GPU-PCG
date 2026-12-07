#include "CSCityAirLotsGpu.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityGpuDirty.h"
#include "CSCityGpuWrite.h"
#include "CSRoadMapGpu.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

// The passes of CSCityAirLots.usf (CSCityAirLotsGpu.h), each its own AIR_PASS.
#define CSCITYAIR_SHADER_ENV(Pass) \
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); } \
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment) \
	{ \
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment); \
		OutEnvironment.SetDefine(TEXT("AIR_PASS"), Pass); \
	}

class FCSCityAirAnchorWriteCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityAirAnchorWriteCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityAirAnchorWriteCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AirWrites)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, AirAnchorsRW)
		SHADER_PARAMETER(uint32, AirNumWrites)
	END_SHADER_PARAMETER_STRUCT()

	CSCITYAIR_SHADER_ENV(0)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityAirAnchorWriteCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityAirLots.usf", "AirAnchorWriteCS", SF_Compute);

// What the grid's count and fill passes read of the boxes they bin.
BEGIN_SHADER_PARAMETER_STRUCT(FCSCityAirItemParameters, )
	SHADER_PARAMETER(uint32, AirItemSource)
	SHADER_PARAMETER(uint32, AirNumItems)
	SHADER_PARAMETER(uint32, AirNumPieceItems)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AirPieces)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AirPolygons)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AirBlocksIn)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AirSegments)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AirCountersIn)
	SHADER_PARAMETER(float, AirInvCell)
END_SHADER_PARAMETER_STRUCT()

class FCSCityAirGridCountCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityAirGridCountCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityAirGridCountCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityAirItemParameters, Items)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AirGridCounts)
	END_SHADER_PARAMETER_STRUCT()

	CSCITYAIR_SHADER_ENV(1)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityAirGridCountCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityAirLots.usf", "AirGridCountCS", SF_Compute);

class FCSCityAirGridScanCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityAirGridScanCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityAirGridScanCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AirGridCountsIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AirGridOffsetsRW)
	END_SHADER_PARAMETER_STRUCT()

	CSCITYAIR_SHADER_ENV(2)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityAirGridScanCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityAirLots.usf", "AirGridScanCS", SF_Compute);

class FCSCityAirGridFillCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityAirGridFillCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityAirGridFillCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityAirItemParameters, Items)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AirGridOffsets)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AirGridCursor)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AirGridItemsRW)
		SHADER_PARAMETER(uint32, AirGridCapacity)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AirGridStats)
		SHADER_PARAMETER(uint32, AirOverIndex)
	END_SHADER_PARAMETER_STRUCT()

	CSCITYAIR_SHADER_ENV(3)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityAirGridFillCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityAirLots.usf", "AirGridFillCS", SF_Compute);

class FCSCityAirCandidatesCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityAirCandidatesCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityAirCandidatesCS, FGlobalShader);

	// CityEditGpu P8 step 3: 1 reads the roads from the road map (the network's scans), 0 a run's own roads as stretches (StartAirLotsRun). A
	// permutation, so that the 0 one stays the code it was (a uniform choosing between them let the map's precise reach the block geometry both
	// share: CSCityAirLots.usf, AirNearRoadMap).
	class FRoadMapDim : SHADER_PERMUTATION_BOOL("AIR_ROAD_MAP");
	using FPermutationDomain = TShaderPermutationDomain<FRoadMapDim>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AirAnchors)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AirAnchorList)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AirLinePoints)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, AirPointsRW)
		SHADER_PARAMETER(uint32, AirNumAnchors)
		SHADER_PARAMETER(uint32, AirGroupsX)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AirSegments)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AirBandOffsets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AirBandItems)
		SHADER_PARAMETER(uint32, AirBandSide)
		SHADER_PARAMETER(float, AirBandInvCell)
		// CityEditGpu P8 step 3 (FRoadMapDim 1): the roads from the road map (CSRoadMapGpu.h) in place of the stretches, each prefab's half
		// width by the map's id (FLotsRoadSource's z), how many there are, the widest.
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSRoadMapParameters, RoadMap)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AirClearance)
		SHADER_PARAMETER(uint32, AirNumClearance)
		SHADER_PARAMETER(float, AirRoadHalfMax)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AirPieces)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AirPolygons)
		SHADER_PARAMETER(uint32, AirNumPieceItems)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AirObstacleOffsets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AirObstacleItems)
		SHADER_PARAMETER(float, AirInvCell)
		SHADER_PARAMETER(FVector4f, AirSizes)
		SHADER_PARAMETER(FVector4f, AirSizes2)
		SHADER_PARAMETER(FIntVector4, AirCounts)
		SHADER_PARAMETER(FIntVector4, AirCounts2)
		SHADER_PARAMETER(uint32, AirSeed)
		SHADER_PARAMETER(FVector4f, AirTileFrame)
		SHADER_PARAMETER(FIntVector4, AirTileOrigin)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, AirBlocksRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AirCounters)
		SHADER_PARAMETER(uint32, AirCapacity)
	END_SHADER_PARAMETER_STRUCT()

	CSCITYAIR_SHADER_ENV(4)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityAirCandidatesCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityAirLots.usf", "AirCandidatesCS", SF_Compute);

class FCSCityAirResolveCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityAirResolveCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityAirResolveCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AirBlocks)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AirCountersIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AirGridStatsIn)
		SHADER_PARAMETER(uint32, AirCapacity)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AirBlockOffsets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AirBlockItems)
		SHADER_PARAMETER(float, AirInvCell)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AirTileTable)
		SHADER_PARAMETER(uint32, AirTileMask)
		SHADER_PARAMETER(uint32, AirTilesOn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AirOut)
		SHADER_PARAMETER(uint32, AirOutCapacity)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AirPrints)
		SHADER_PARAMETER(uint32, AirPrintStride)
		SHADER_PARAMETER(uint32, AirPrintsOn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldPages)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldStyles)
		SHADER_PARAMETER(FIntVector4, LotsFieldBox)
		SHADER_PARAMETER(uint32, LotsFieldOn)
		SHADER_PARAMETER(uint32, LotsFieldStylesOn)
		SHADER_PARAMETER(FIntPoint, LotsOriginFieldCell)
	END_SHADER_PARAMETER_STRUCT()

	CSCITYAIR_SHADER_ENV(5)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityAirResolveCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityAirLots.usf", "AirResolveCS", SF_Compute);

#undef CSCITYAIR_SHADER_ENV

namespace CSCity
{
namespace
{
// The layouts, as the shader's AIR_*.
constexpr uint32 CSCityAir_AnchorStride = 5;
constexpr uint32 CSCityAir_BlockStride = 6;
constexpr uint32 CSCityAir_PolygonStride = 5;
constexpr uint32 CSCityAir_OutHead = 8;
constexpr uint32 CSCityAir_OutWords = 28;
constexpr uint32 CSCityAir_Buckets = 256u * 256u;
constexpr uint32 CSCityAir_MaxPoints = 4096u;
constexpr uint32 CSCityAir_KindLine = 1u;
constexpr uint32 CSCityAir_Valid = 0x10000u;
enum : uint32 { CSCityAir_Obstacles = 0, CSCityAir_Blocks = 1, CSCityAir_Segments = 2 };

uint32 CSCityAir_Bits(double Value)
{
	const float Single = float(Value);
	uint32 Out = 0;
	FMemory::Memcpy(&Out, &Single, sizeof(Out));
	return Out;
}

double CSCityAir_Float(uint32 Bits)
{
	float Single = 0.0f;
	FMemory::Memcpy(&Single, &Bits, sizeof(Single));
	return double(Single);
}

FUintVector4 CSCityAir_Row(double A, double B, double C, double D)
{
	return FUintVector4(CSCityAir_Bits(A), CSCityAir_Bits(B), CSCityAir_Bits(C), CSCityAir_Bits(D));
}

// An anchor's head rows: its id and group, then its half width, setback, sides and kind, and its points.
void CSCityAir_Head(uint64 Id, uint64 Group, double HalfWidth, double Setback, uint8 Sides, uint32 Kind, uint32 Points, FUintVector4 (&Rows)[CSCityAir_AnchorStride])
{
	Rows[0] = FUintVector4(uint32(Id), uint32(Id >> 32), uint32(Group), uint32(Group >> 32));
	Rows[1] = FUintVector4(CSCityAir_Bits(HalfWidth), CSCityAir_Bits(Setback), uint32(Sides & 3u) | (Kind << 8u) | CSCityAir_Valid, Points);
}

template <typename T>
FRDGBufferSRVRef CSCityAir_Upload(FRDGBuilder& GraphBuilder, const TArray<T>& Rows, const TCHAR* Name)
{
	if (Rows.Num() > 0) return CSHelper::CreateUploadedStructuredBuffer<T>(GraphBuilder, Rows, Name, false, true).SRV;
	// None: one zeroed element, never read.
	static const TArray<T> None = []
	{
		TArray<T> One;
		One.SetNumZeroed(1);
		return One;
	}();
	return CSHelper::CreateUploadedStructuredBuffer<T>(GraphBuilder, None, Name, false, true).SRV;
}

FRDGBufferRef CSCityAir_Zeroed(FRDGBuilder& GraphBuilder, uint32 Bytes, uint32 Count, const TCHAR* Name, bool bCopy = false)
{
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(Bytes, FMath::Max(Count, 1u));
	if (bCopy) Desc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Buffer = GraphBuilder.CreateBuffer(Desc, Name);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Buffer), 0u);
	return Buffer;
}
}

// The anchors' buffer, render thread only.
class FAirAnchorsGpuData
{
public:
	TRefCountPtr<FRDGPooledBuffer> Buffer;
	uint32 Slots = 0;
};

// What goes up with the next pass: a write a slot (the later one in place), and the slots the table must hold.
struct FAirAnchorWrites
{
	TArray<FUintVector4> Rows;
	TMap<int32, int32> At;
	int32 Slots = 0;

	void Write(int32 Slot, const FUintVector4 (&Record)[CSCityAir_AnchorStride])
	{
		int32& Where = At.FindOrAdd(Slot, INDEX_NONE);
		if (Where == INDEX_NONE)
		{
			Where = Rows.Num();
			Rows.Add(FUintVector4(uint32(Slot), 0u, 0u, 0u));
			Rows.AddZeroed(int32(CSCityAir_AnchorStride));
		}
		for (uint32 R = 0; R < CSCityAir_AnchorStride; R++) Rows[Where + 1 + int32(R)] = Record[R];
	}
};

FAirAnchorTable::FAirAnchorTable(const FVector2D& InOrigin)
	: Origin(InOrigin), Data(MakeShared<FAirAnchorsGpuData>())
{
}

FAirAnchorTable::~FAirAnchorTable() = default;

FAirAnchorWrites& FAirAnchorTable::Next()
{
	if (!Pending) Pending = MakeShared<FAirAnchorWrites>();
	return *Pending;
}

void FAirAnchorTable::Put(uint64 Key, const FAirAnchorCurve& Anchor)
{
	if (Slots.Contains(Key)) Remove(Key);
	FEntry& Entry = Slots.Add(Key);
	Entry.Slot = Free.Num() > 0 ? Free.Pop(EAllowShrinking::No) : HighWater++;
	const int32 Steps = FMath::Clamp(Anchor.Steps, 1, 256);
	Entry.Points = uint32(Steps) + 1u;
	for (int32 I = 1; I < 4; I++) Entry.Upper += FVector2D::Distance(FVector2D(Anchor.Curve[I - 1]), FVector2D(Anchor.Curve[I]));
	FUintVector4 Record[CSCityAir_AnchorStride];
	CSCityAir_Head(Anchor.Id, Anchor.Group, Anchor.HalfWidth, Anchor.Setback, Anchor.Sides, 0u, uint32(Steps), Record);
	FVector Rel[4];
	for (int32 I = 0; I < 4; I++) Rel[I] = Anchor.Curve[I] - FVector(Origin, 0.0);
	Record[2] = CSCityAir_Row(Rel[0].X, Rel[0].Y, Rel[0].Z, Rel[1].X);
	Record[3] = CSCityAir_Row(Rel[1].Y, Rel[1].Z, Rel[2].X, Rel[2].Y);
	Record[4] = CSCityAir_Row(Rel[2].Z, Rel[3].X, Rel[3].Y, Rel[3].Z);
	FAirAnchorWrites& Up = Next();
	Up.Write(Entry.Slot, Record);
	Up.Slots = HighWater;
}

void FAirAnchorTable::Remove(uint64 Key)
{
	FEntry Entry;
	if (!Slots.RemoveAndCopyValue(Key, Entry)) return;
	FUintVector4 Zero[CSCityAir_AnchorStride];
	for (FUintVector4& Row : Zero) Row = FUintVector4(0u, 0u, 0u, 0u);
	FAirAnchorWrites& Up = Next();
	Up.Write(Entry.Slot, Zero);
	Up.Slots = HighWater;
	Free.Add(Entry.Slot);
}

bool FAirAnchorTable::List(uint64 Key, double Frontage, uint32& Points, FUintVector4& OutRow) const
{
	const FEntry* Entry = Slots.Find(Key);
	if (!Entry) return false;
	const int64 Most = FMath::Clamp<int64>(FMath::FloorToInt64(Entry->Upper / FMath::Max(Frontage, 1.0)), 0, 1 << 20) + 1;
	OutRow = FUintVector4(uint32(Entry->Slot), Points, Entry->Points, uint32(2 * Most));
	Points += Entry->Points;
	return true;
}

TSharedPtr<FAirAnchorWrites> FAirAnchorTable::TakeWrites()
{
	TSharedPtr<FAirAnchorWrites> Out = MoveTemp(Pending);
	Pending.Reset();
	return Out;
}

void FAirLotsPlan::AddAnchor(const FAirAnchorTable& Table, uint64 Key)
{
	FUintVector4 Row;
	if (!Table.List(Key, Settings.Frontage, Points, Row)) return;
	List.Add(Row);
	Capacity += Row.W;
}

void FAirLotsPlan::SetPolygons(TConstArrayView<FPolygon> InPolygons, double GrowBy)
{
	Polygons.Reset();
	NumPolygons = 0;
	PolygonCells = 0;
	FVector2D Min;
	FVector2D Max;
	for (const FPolygon& Polygon : InPolygons)
	{
		if (!PackPolygonRows(Polygon, GrowBy, Origin, Polygons, Min, Max)) continue;
		NumPolygons++;
		PolygonCells += LotsGridCells(Min, Max);
	}
}

void FAirLotsPlan::SetPolygonRows(const TArray<FUintVector4>& Rows)
{
	Polygons = Rows;
	NumPolygons = Rows.Num() / int32(CSCityAir_PolygonStride);
	PolygonCells = 0;
	for (int32 P = 0; P < NumPolygons; P++)
	{
		const int32 Row = P * int32(CSCityAir_PolygonStride);
		const int32 Count = FMath::Min(int32(Rows[Row].X), 8);
		FVector2D Min(TNumericLimits<double>::Max());
		FVector2D Max(TNumericLimits<double>::Lowest());
		for (int32 V = 0; V < Count; V++)
		{
			const FUintVector4& Pair = Rows[Row + 1 + V / 2];
			const FVector2D Corner = (V & 1) == 0 ? FVector2D(CSCityAir_Float(Pair.X), CSCityAir_Float(Pair.Y)) : FVector2D(CSCityAir_Float(Pair.Z), CSCityAir_Float(Pair.W));
			Min = FVector2D::Min(Min, Corner);
			Max = FVector2D::Max(Max, Corner);
		}
		if (Count >= 3) PolygonCells += LotsGridCells(Min, Max);
	}
}

void FAirLotsPlan::SetTileFrame(const FLotsTileFrame& Frame)
{
	Origin = Frame.Origin;
	TileFrame = Frame.GpuFrame();
	TileOrigin = Frame.GpuOrigin();
}

FRDGBufferRef AddAirLotsPasses(FRDGBuilder& GraphBuilder, const FAirLotsPlan& Plan, const FAirLotsGraphInputs& In, TConstArrayView<FGpuDirtyCandidate> Tiles,
	FRDGBufferUAVRef Prints, uint32 PrintStride, uint32& OutWords)
{
	OutWords = 0;
	if (!Plan.Anchors && Plan.List.Num() == 0) return nullptr;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_AirLotsPasses);
	RDG_EVENT_SCOPE(GraphBuilder, "CSCityAirLots (%d anchors)", Plan.List.Num());
	const FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GMaxRHIFeatureLevel);
	const float InvCell = float(1.0 / LotsGridCellCm);
	const FAirLotSettings& S = Plan.Settings;

	// The anchors: the table's, what changed written in first (grown, what it held kept); or the run's own.
	FRDGBufferRef Anchors = nullptr;
	if (Plan.Anchors)
	{
		FAirAnchorsGpuData& Held = *Plan.Anchors;
		const uint32 Needed = Plan.Writes ? uint32(FMath::Max(Plan.Writes->Slots, 1)) : 1u;
		if (Held.Buffer.IsValid()) Anchors = GraphBuilder.RegisterExternalBuffer(Held.Buffer, TEXT("CSCityAir.Anchors"));
		if (!Anchors || Held.Slots < Needed)
		{
			const uint32 Slots = FMath::Max3(Needed, Held.Slots * 2u, 256u);
			const FRDGBufferRef Grown = CSCityAir_Zeroed(GraphBuilder, sizeof(FUintVector4), Slots * CSCityAir_AnchorStride, TEXT("CSCityAir.Anchors"));
			if (Anchors && Held.Slots > 0) AddCopyBufferPass(GraphBuilder, Grown, 0, Anchors, 0, uint64(Held.Slots) * CSCityAir_AnchorStride * sizeof(FUintVector4));
			Anchors = Grown;
			Held.Slots = Slots;
			GraphBuilder.QueueBufferExtraction(Grown, &Held.Buffer);
		}
		if (Plan.Writes && Plan.Writes->Rows.Num() > 0)
		{
			const uint32 Writes = uint32(Plan.Writes->Rows.Num()) / (CSCityAir_AnchorStride + 1u);
			FCSCityAirAnchorWriteCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityAirAnchorWriteCS::FParameters>();
			Params->AirWrites = CSCityAir_Upload(GraphBuilder, Plan.Writes->Rows, TEXT("CSCityAir.Writes"));
			Params->AirAnchorsRW = GraphBuilder.CreateUAV(Anchors);
			Params->AirNumWrites = Writes;
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityAir.AnchorWrite (%u)", Writes), TShaderMapRef<FCSCityAirAnchorWriteCS>(ShaderMap), Params,
				FComputeShaderUtils::GetGroupCount(int32(Writes), 64));
		}
	}
	else
	{
		const FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), uint32(FMath::Max(Plan.LineAnchors.Num(), 1)));
		Anchors = GraphBuilder.CreateBuffer(Desc, TEXT("CSCityAir.LineAnchors"));
		if (Plan.LineAnchors.Num() > 0) GraphBuilder.QueueBufferUpload(Anchors, Plan.LineAnchors.GetData(), Plan.LineAnchors.Num() * sizeof(FUintVector4));
		else AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Anchors), 0u);
	}
	// The table's writes are in whether or not this pass lays anything out.
	if (Plan.List.Num() == 0 || Plan.Capacity == 0) return nullptr;

	const FRDGBufferSRVRef None4 = CSCityAir_Upload(GraphBuilder, TArray<FUintVector4>(), TEXT("CSCityAir.None4"));
	const FRDGBufferSRVRef None1 = CSCityAir_Upload(GraphBuilder, TArray<uint32>(), TEXT("CSCityAir.None1"));
	const FRDGBufferRef Counters = CSCityAir_Zeroed(GraphBuilder, sizeof(uint32), 4, TEXT("CSCityAir.Counters"));
	const FRDGBufferRef GridStats = CSCityAir_Zeroed(GraphBuilder, sizeof(uint32), 4, TEXT("CSCityAir.GridStats"));
	const FRDGBufferRef Blocks = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Plan.Capacity * CSCityAir_BlockStride), TEXT("CSCityAir.Blocks"));
	// CityLotEdit: the field's manual buildings after the plan's polygons (CSCityManualLots.h), each given room for the cells of a box 4 cells across
	// (LotsGridCells' bound of a building to 128 m; a larger one's items past the room are dropped, as an overflow is).
	uint32 NumPolygons = uint32(Plan.NumPolygons);
	const FRDGBufferSRVRef Polygons = GraphBuilder.CreateSRV(ManualReservedBuffer(GraphBuilder, Plan.Polygons, NumPolygons, In.Manual, Plan.Origin, In.ManualGrowBy,
		TEXT("CSCityAir.Polygons")));
	const int64 ManualCells = int64(NumPolygons - uint32(Plan.NumPolygons)) * 36;
	const FRDGBufferSRVRef Pieces = In.Pieces ? In.Pieces : None4;
	const uint32 NumPieceItems = In.Pieces ? In.NumPieceItems : 0u;

	// Boxes into a grid of 64 k buckets: counted, scanned into offsets, filled.
	auto Bin = [&](uint32 Source, uint32 NumItems, int64 Bound, uint32 OverIndex, FRDGBufferSRVRef SegmentsIn, FRDGBufferSRVRef BlocksIn, FRDGBufferSRVRef CountersIn,
		FRDGBufferSRVRef& OutOffsets, FRDGBufferSRVRef& OutItems)
	{
		auto Items = [&](FCSCityAirItemParameters& P)
		{
			P.AirItemSource = Source;
			P.AirNumItems = NumItems;
			P.AirNumPieceItems = NumPieceItems;
			P.AirPieces = Pieces;
			P.AirPolygons = Polygons;
			P.AirBlocksIn = BlocksIn ? BlocksIn : None4;
			P.AirSegments = SegmentsIn ? SegmentsIn : None4;
			P.AirCountersIn = CountersIn ? CountersIn : None1;
			P.AirInvCell = InvCell;
		};
		const FRDGBufferRef Counts = CSCityAir_Zeroed(GraphBuilder, sizeof(uint32), CSCityAir_Buckets, TEXT("CSCityAir.GridCounts"));
		if (NumItems > 0)
		{
			FCSCityAirGridCountCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityAirGridCountCS::FParameters>();
			Items(Params->Items);
			Params->AirGridCounts = GraphBuilder.CreateUAV(Counts);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityAir.GridCount (%u)", Source), TShaderMapRef<FCSCityAirGridCountCS>(ShaderMap), Params,
				FComputeShaderUtils::GetGroupCount(int32(NumItems), 64));
		}
		const FRDGBufferRef Offsets = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSCityAir_Buckets + 1u), TEXT("CSCityAir.GridOffsets"));
		{
			FCSCityAirGridScanCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityAirGridScanCS::FParameters>();
			Params->AirGridCountsIn = GraphBuilder.CreateSRV(Counts);
			Params->AirGridOffsetsRW = GraphBuilder.CreateUAV(Offsets);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityAir.GridScan"), TShaderMapRef<FCSCityAirGridScanCS>(ShaderMap), Params, FIntVector(1, 1, 1));
		}
		const uint32 Capacity = uint32(FMath::Clamp<int64>(Bound, 1, MAX_int32 / 4));
		const FRDGBufferRef ItemsBuffer = CSCityAir_Zeroed(GraphBuilder, sizeof(uint32), Capacity, TEXT("CSCityAir.GridItems"));
		if (NumItems > 0)
		{
			// The counts again, as each bucket's cursor.
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Counts), 0u);
			FCSCityAirGridFillCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityAirGridFillCS::FParameters>();
			Items(Params->Items);
			Params->AirGridOffsets = GraphBuilder.CreateSRV(Offsets);
			Params->AirGridCursor = GraphBuilder.CreateUAV(Counts);
			Params->AirGridItemsRW = GraphBuilder.CreateUAV(ItemsBuffer);
			Params->AirGridCapacity = Capacity;
			Params->AirGridStats = GraphBuilder.CreateUAV(GridStats);
			Params->AirOverIndex = OverIndex;
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityAir.GridFill (%u)", Source), TShaderMapRef<FCSCityAirGridFillCS>(ShaderMap), Params,
				FComputeShaderUtils::GetGroupCount(int32(NumItems), 64));
		}
		OutOffsets = GraphBuilder.CreateSRV(Offsets);
		OutItems = GraphBuilder.CreateSRV(ItemsBuffer);
	};

	// The roads: the road map's (CityEditGpu P8 step 3: no stretch read, none binned), or the run's own (StartAirLotsRun) binned here.
	FRDGBufferSRVRef Segments = None4;
	FRDGBufferSRVRef BandOffsets = None1;
	FRDGBufferSRVRef BandItems = None1;
	if (!In.RoadMap)
	{
		Segments = CSCityAir_Upload(GraphBuilder, Plan.Roads, TEXT("CSCityAir.Roads"));
		Bin(CSCityAir_Segments, uint32(Plan.NumRoads), Plan.RoadCells, 2u, Segments, nullptr, nullptr, BandOffsets, BandItems);
	}
	// What is in the way: the plots' pieces, then the polygons.
	FRDGBufferSRVRef ObstacleOffsets = nullptr;
	FRDGBufferSRVRef ObstacleItems = nullptr;
	Bin(CSCityAir_Obstacles, NumPieceItems + NumPolygons, int64(NumPieceItems) * Plan.PieceCells + Plan.PolygonCells + ManualCells, 0u, nullptr, nullptr, nullptr, ObstacleOffsets, ObstacleItems);

	// Each anchor's slots.
	{
		FCSCityAirCandidatesCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityAirCandidatesCS::FParameters>();
		const int32 Count = Plan.List.Num();
		Params->AirAnchors = GraphBuilder.CreateSRV(Anchors);
		Params->AirAnchorList = CSCityAir_Upload(GraphBuilder, Plan.List, TEXT("CSCityAir.List"));
		Params->AirLinePoints = CSCityAir_Upload(GraphBuilder, Plan.LinePoints, TEXT("CSCityAir.LinePoints"));
		Params->AirPointsRW = GraphBuilder.CreateUAV(GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), FMath::Max(Plan.Points, 1u)), TEXT("CSCityAir.Points")));
		Params->AirNumAnchors = uint32(Count);
		const int32 GroupsX = FMath::Min(Count, 65535);
		Params->AirGroupsX = uint32(GroupsX);
		Params->AirSegments = Segments;
		Params->AirBandOffsets = BandOffsets;
		Params->AirBandItems = BandItems;
		// The run's roads are binned in the air grid (CSCityAir_Buckets, the shader's AIR_GRID_SIDE); the road map's 1 permutation reads none.
		Params->AirBandSide = 256u;
		Params->AirBandInvCell = InvCell;
		// CityEditGpu P8 step 3: with a road map the AIR_ROAD_MAP 1 permutation, the map bound by this pass alone and its prefabs' half widths;
		// with none the 0 one, which reads neither: nothing is bound or uploaded for them.
		if (In.RoadMap)
		{
			CSRoad::SetRoadMapParameters(GraphBuilder, In.RoadMap, Plan.Origin, Params->RoadMap);
			static const TArray<FVector4f> NoClearance;
			const TArray<FVector4f>& Clearance = In.Clearance ? *In.Clearance : NoClearance;
			float HalfMax = 0.0f;
			for (const FVector4f& Clear : Clearance) HalfMax = FMath::Max(HalfMax, Clear.Z);
			Params->AirClearance = CSCityAir_Upload(GraphBuilder, Clearance, TEXT("CSCityAir.Clearance"));
			Params->AirNumClearance = uint32(Clearance.Num());
			Params->AirRoadHalfMax = HalfMax;
		}
		Params->AirPieces = Pieces;
		Params->AirPolygons = Polygons;
		Params->AirNumPieceItems = NumPieceItems;
		Params->AirObstacleOffsets = ObstacleOffsets;
		Params->AirObstacleItems = ObstacleItems;
		Params->AirInvCell = InvCell;
		Params->AirSizes = FVector4f(float(S.Frontage), float(S.Gap), float(S.Chance), float(S.CentreGap));
		Params->AirSizes2 = FVector4f(float(S.Embed), float(S.JunctionMargin), float(S.Bay), float(S.Storey));
		Params->AirCounts = FIntVector4(S.MinBays, S.MaxBays, S.MinDepthBays, S.MaxDepthBays);
		Params->AirCounts2 = FIntVector4(S.MinStoreys, S.MaxStoreys, S.MinFirstStorey, S.MaxFirstStorey);
		Params->AirSeed = 0xA1B10C5u ^ uint32(S.Seed) * 0x9E3779B9u;
		Params->AirTileFrame = Plan.TileFrame;
		Params->AirTileOrigin = Plan.TileOrigin;
		Params->AirBlocksRW = GraphBuilder.CreateUAV(Blocks);
		Params->AirCounters = GraphBuilder.CreateUAV(Counters);
		Params->AirCapacity = Plan.Capacity;
		FCSCityAirCandidatesCS::FPermutationDomain Permutation;
		Permutation.Set<FCSCityAirCandidatesCS::FRoadMapDim>(In.RoadMap != nullptr);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityAir.Candidates (%d anchors)", Count), TShaderMapRef<FCSCityAirCandidatesCS>(ShaderMap, Permutation),
			Params, FIntVector(GroupsX, FMath::DivideAndRoundUp(Count, GroupsX), 1));
	}

	// The blocks that came through, binned.
	const FRDGBufferSRVRef BlocksSRV = GraphBuilder.CreateSRV(Blocks);
	const FRDGBufferSRVRef CountersSRV = GraphBuilder.CreateSRV(Counters);
	FRDGBufferSRVRef BlockOffsets = nullptr;
	FRDGBufferSRVRef BlockItems = nullptr;
	// A block's box is no wider either way than its width and depth together: the cells it takes at most.
	const double BlockExtent = double(FMath::Max(S.MaxBays, 1) + FMath::Max(S.MaxDepthBays, 1)) * S.Bay;
	const int64 BlockAxis = int64(BlockExtent / LotsGridCellCm) + 2;
	const int64 BlockCells = BlockAxis * BlockAxis;
	Bin(CSCityAir_Blocks, Plan.Capacity, int64(Plan.Capacity) * BlockCells, 1u, nullptr, BlocksSRV, CountersSRV, BlockOffsets, BlockItems);

	// The tiles asked about, by key: open addressing, twice as many entries at least.
	TArray<FUintVector4> Table;
	uint32 Mask = 0;
	if (Tiles.Num() > 0)
	{
		const uint32 Size = FMath::RoundUpToPowerOfTwo(FMath::Max(uint32(Tiles.Num()) * 2u, 16u));
		Mask = Size - 1u;
		Table.SetNumZeroed(int32(Size));
		for (int32 I = 0; I < Tiles.Num(); I++)
		{
			const FIntPoint& Key = Tiles[I].Key;
			uint32 Probe = (uint32(Key.X) * 73856093u ^ uint32(Key.Y) * 19349663u) & Mask;
			while (Table[int32(Probe)].Z != 0u) Probe = (Probe + 1u) & Mask;
			Table[int32(Probe)] = FUintVector4(uint32(Key.X), uint32(Key.Y), uint32(I) + 1u, 0u);
		}
	}

	// Each against those that go before it; those that stay listed (and summed into their tiles' fingerprints).
	OutWords = CSCityAir_OutHead + Plan.Capacity * CSCityAir_OutWords;
	const FRDGBufferRef Out = CSCityAir_Zeroed(GraphBuilder, sizeof(uint32), OutWords, TEXT("CSCityAir.Out"), /*bCopy*/ true);
	{
		FCSCityAirResolveCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityAirResolveCS::FParameters>();
		Params->AirBlocks = BlocksSRV;
		Params->AirCountersIn = CountersSRV;
		Params->AirGridStatsIn = GraphBuilder.CreateSRV(GridStats);
		Params->AirCapacity = Plan.Capacity;
		Params->AirBlockOffsets = BlockOffsets;
		Params->AirBlockItems = BlockItems;
		Params->AirInvCell = InvCell;
		Params->AirTileTable = CSCityAir_Upload(GraphBuilder, Table, TEXT("CSCityAir.TileTable"));
		Params->AirTileMask = Mask;
		Params->AirTilesOn = Tiles.Num() > 0 ? 1u : 0u;
		Params->AirOut = GraphBuilder.CreateUAV(Out);
		Params->AirOutCapacity = Plan.Capacity;
		const bool bPrints = Prints && Tiles.Num() > 0 && PrintStride >= 4u;
		Params->AirPrints = bPrints ? Prints : GraphBuilder.CreateUAV(CSCityAir_Zeroed(GraphBuilder, sizeof(uint32), 4, TEXT("CSCityAir.NoPrints")));
		Params->AirPrintStride = PrintStride;
		Params->AirPrintsOn = bPrints ? 1u : 0u;
		const FFieldBinding Field = BindField(GraphBuilder, bPrints ? In.Field : nullptr);
		Params->LotsFieldTable = Field.Table;
		Params->LotsFieldPages = Field.Pages;
		Params->LotsFieldStyles = Field.Styles;
		Params->LotsFieldBox = Field.Box;
		Params->LotsFieldOn = Field.On;
		Params->LotsFieldStylesOn = Field.StylesOn;
		Params->LotsOriginFieldCell = In.OriginFieldCell;
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityAir.Resolve"), TShaderMapRef<FCSCityAirResolveCS>(ShaderMap), Params,
			FComputeShaderUtils::GetGroupCount(int32(Plan.Capacity), 64));
	}
	return Out;
}

void ReadAirLots(const uint32* Words, uint32 NumWords, const FVector2D& Origin, TFunctionRef<void(int32 Tile, FAirLot&&)> Each, FAirLotsStats& OutStats)
{
	OutStats = FAirLotsStats();
	if (!Words || NumWords < CSCityAir_OutHead) return;
	OutStats.OverList = Words[1];
	OutStats.CameThrough = Words[2];
	OutStats.OverCapacity = Words[3];
	for (int32 I = 0; I < 3; I++) OutStats.GridOver[I] = Words[4 + I];
	const uint32 Fits = (NumWords - CSCityAir_OutHead) / CSCityAir_OutWords;
	const uint32 Listed = FMath::Min(Words[0], Fits);
	for (uint32 I = 0; I < Listed; I++)
	{
		const uint32* Record = Words + CSCityAir_OutHead + I * CSCityAir_OutWords;
		const uint32* B = Record + 4;
		auto F = [B](int32 Word) { return CSCityAir_Float(B[Word]); };
		FAirLot Air;
		Air.Id = uint64(B[0]) | (uint64(B[1]) << 32);
		Air.FirstStorey = int32(B[5]);
		Air.Block.Base = FVector(F(8) + Origin.X, F(9) + Origin.Y, F(10));
		Air.Block.Width = F(11);
		Air.Block.Front = FVector2D(F(12), F(13));
		Air.Block.Depth = F(14);
		Air.Block.Height = F(15);
		for (int32 K = 0; K < 4; K++) Air.Footprint.Add(FVector2D(F(16 + K * 2), F(17 + K * 2)) + Origin);
		OutStats.Listed++;
		Each(int32(Record[0]), MoveTemp(Air));
	}
}

namespace
{
// A run of its own on its way (StartAirLotsRun): run on the render thread when started, looked at with the city's GPU writes, landed on the
// game thread.
class FCSCityAirLots_Run : public FGpuWrite
{
public:
	FAirLotsPlan Plan;
	TFunction<void(TArray<FAirLot>&&)> Landed;
	TArray<FAirLot> Result;
	FRHIGPUBufferReadback* Readback = nullptr;
	uint32 Words = 0;

	virtual ~FCSCityAirLots_Run() override
	{
		if (!Readback) return;
		ENQUEUE_RENDER_COMMAND(CSCityAirLotsReadback)([Readback = Readback](FRHICommandListImmediate&) { delete Readback; });
	}

	void Run(FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityAirLots.Run"));
		const FRDGBufferRef List = AddAirLotsPasses(GraphBuilder, Plan, FAirLotsGraphInputs(), {}, nullptr, 0u, Words);
		if (List)
		{
			Readback = new FRHIGPUBufferReadback(TEXT("CSCityAirLots.RunReadback"));
			AddEnqueueCopyPass(GraphBuilder, Readback, List, Words * sizeof(uint32));
		}
		GraphBuilder.Execute();
	}

	virtual void Look(FRHICommandListImmediate& RHICmdList) override
	{
		if (State.load(std::memory_order_relaxed) != 0) return;
		if (Readback && !Readback->IsReady()) return;
		if (Readback)
		{
			if (const uint32* Read = static_cast<const uint32*>(Readback->Lock(Words * sizeof(uint32))))
			{
				FAirLotsStats Stats;
				ReadAirLots(Read, Words, Plan.Origin, [this](int32, FAirLot&& Air) { Result.Add(MoveTemp(Air)); }, Stats);
				Readback->Unlock();
			}
		}
		Result.Sort([](const FAirLot& A, const FAirLot& B) { return A.Id < B.Id; });
		State.store(1, std::memory_order_release);
	}

	virtual void Land() override
	{
		if (Landed) Landed(MoveTemp(Result));
	}
};
}

void StartAirLotsRun(const TArray<FRoadLine>& Anchors, const TArray<FRoadLine>& Roads, const TArray<FPolygon>& Obstacles, const FAirLotSettings& Settings,
	TFunction<void(TArray<FAirLot>&&)> Landed)
{
	const TSharedRef<FCSCityAirLots_Run> Job = MakeShared<FCSCityAirLots_Run>();
	Job->Gpu = MakeShared<FFacadeGpu>();
	Job->Landed = MoveTemp(Landed);
	FAirLotsPlan& Plan = Job->Plan;
	Plan.Settings = Settings;
	// Its frame: the first anchor's first point, to a whole 64 m page; its tiles none (every block that stays is listed).
	for (const FRoadLine& Anchor : Anchors)
	{
		if (Anchor.Points.Num() == 0) continue;
		Plan.Origin = FVector2D(FMath::RoundToDouble(Anchor.Points[0].X / 6400.0) * 6400.0, FMath::RoundToDouble(Anchor.Points[0].Y / 6400.0) * 6400.0);
		break;
	}
	for (const FRoadLine& Anchor : Anchors)
	{
		const int32 Count = FMath::Min(Anchor.Points.Num(), int32(CSCityAir_MaxPoints));
		if (Count < 2) continue;
		FUintVector4 Record[CSCityAir_AnchorStride];
		CSCityAir_Head(Anchor.Id, Anchor.Group, Anchor.HalfWidth, Anchor.Setback < 0.0 ? Settings.Setback : Anchor.Setback, Anchor.Sides, CSCityAir_KindLine, uint32(Count), Record);
		Record[2] = FUintVector4(uint32(Plan.LinePoints.Num()), 0u, 0u, 0u);
		Record[3] = FUintVector4(0u, 0u, 0u, 0u);
		Record[4] = FUintVector4(0u, 0u, 0u, 0u);
		double Length = 0.0;
		for (int32 I = 0; I < Count; I++)
		{
			const FVector& Point = Anchor.Points[I];
			if (I > 0) Length += FVector2D::Distance(FVector2D(Anchor.Points[I - 1]), FVector2D(Point));
			Plan.LinePoints.Add(FVector4f(float(Point.X - Plan.Origin.X), float(Point.Y - Plan.Origin.Y), float(Point.Z), 0.0f));
		}
		const uint32 Slot = uint32(Plan.LineAnchors.Num()) / CSCityAir_AnchorStride;
		for (const FUintVector4& Row : Record) Plan.LineAnchors.Add(Row);
		const uint32 Blocks = 2u * (uint32(FMath::Clamp<int64>(FMath::FloorToInt64(Length / FMath::Max(Settings.Frontage, 1.0)), 0, 1 << 20)) + 1u);
		Plan.List.Add(FUintVector4(Slot, Plan.Points, uint32(Count), Blocks));
		Plan.Points += uint32(Count);
		Plan.Capacity += Blocks;
	}
	for (const FRoadLine& Road : Roads)
	{
		if (Road.Points.Num() < 2) continue;
		ForEachRoadStretch(Road.Points, Road.HalfWidth, 0.0, Road.Group ? Road.Group : Road.Id, Plan.Origin,
			[&Plan](const FUintVector4& Row0, const FUintVector4& Row1, const FUintVector4& Head, const FVector2D& RelMin, const FVector2D& RelMax)
		{
			Plan.Roads.Add(Row0);
			Plan.Roads.Add(Row1);
			Plan.Roads.Add(Head);
			Plan.NumRoads++;
			Plan.RoadCells += LotsGridCells(RelMin, RelMax);
		});
	}
	Plan.SetPolygons(Obstacles, 0.0);
	// The macro is more than one statement: braces.
	if (Plan.List.Num() > 0)
	{
		ENQUEUE_RENDER_COMMAND(CSCityAirLotsRun)([Job](FRHICommandListImmediate& RHICmdList) { Job->Run(RHICmdList); });
	}
	AddGpuWrite(Job);
}
}
