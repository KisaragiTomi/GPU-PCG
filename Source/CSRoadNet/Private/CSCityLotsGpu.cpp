#include "CSCityLotsGpu.h"

#include "CSCityAirLotsGpu.h"
#include "ComputeShaderGenerateHelper.h"
#include "CSCityGpuWrite.h"
#include "CSCityGround.h"
#include "CSCityTerraceGpu.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "HAL/PlatformProcess.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

// The passes of CSCityLots.usf (CSCityLotsGpu.h), each its own LOTS_PASS.
class FCSCityLotsSegmentWriteCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsSegmentWriteCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsSegmentWriteCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsSegmentWrites)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LotsSegmentsRW)
		SHADER_PARAMETER(uint32, LotsNumWrites)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LOTS_PASS"), 0);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsSegmentWriteCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLots.usf", "LotsSegmentWriteCS", SF_Compute);

class FCSCityLotsGridCountCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsGridCountCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsGridCountCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsSegments)
		SHADER_PARAMETER(float, LotsInvCell)
		SHADER_PARAMETER(uint32, LotsNumSlots)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LotsGridCounts)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LOTS_PASS"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsGridCountCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLots.usf", "LotsGridCountCS", SF_Compute);

class FCSCityLotsGridScanCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsGridScanCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsGridScanCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsGridCountsIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LotsGridOffsetsRW)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LOTS_PASS"), 2);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsGridScanCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLots.usf", "LotsGridScanCS", SF_Compute);

class FCSCityLotsGridFillCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsGridFillCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsGridFillCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsSegments)
		SHADER_PARAMETER(float, LotsInvCell)
		SHADER_PARAMETER(uint32, LotsNumSlots)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsGridOffsets)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LotsGridCursor)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LotsGridItemsRW)
		SHADER_PARAMETER(uint32, LotsGridCapacity)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LOTS_PASS"), 3);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsGridFillCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLots.usf", "LotsGridFillCS", SF_Compute);

class FCSCityLotsDeriveCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsDeriveCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsDeriveCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsSegments)
		SHADER_PARAMETER(float, LotsInvCell)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsBase)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LotsAux)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LotsDerived)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LotsOut)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsCandidates)
		SHADER_PARAMETER(uint32, LotsNumCandidates)
		SHADER_PARAMETER(uint32, LotsGroupsX)
		SHADER_PARAMETER(uint32, LotsBaseMode)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsGridOffsets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsGridItems)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsReserved)
		SHADER_PARAMETER(uint32, LotsNumReserved)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsPaths)
		SHADER_PARAMETER(uint32, LotsNumPaths)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsTerraceTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsTerracePool)
		SHADER_PARAMETER(FIntVector4, LotsTerracePages)
		SHADER_PARAMETER(uint32, LotsTerraceOn)
		SHADER_PARAMETER(float, LotsTerraceStep)
		SHADER_PARAMETER(FIntPoint, LotsOriginTerraceCell)
		SHADER_PARAMETER(FVector4f, LotsTileFrame)
		SHADER_PARAMETER(FVector4f, LotsTileFrame2)
		SHADER_PARAMETER(FVector4f, LotsSizes)
		SHADER_PARAMETER(FVector4f, LotsSizes2)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LOTS_PASS"), 4);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsDeriveCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLots.usf", "LotsDeriveCS", SF_Compute);

class FCSCityLotsTilePrintCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsTilePrintCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsTilePrintCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsPrintCandidates)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsDerivedIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint2>, LotsTileIndex)
		SHADER_PARAMETER(FIntVector4, LotsIndexRect)
		SHADER_PARAMETER(int32, LotsRadius)
		SHADER_PARAMETER(uint32, LotsNumCandidates)
		SHADER_PARAMETER(uint32, LotsGroupsX)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldPages)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldStyles)
		SHADER_PARAMETER(FIntVector4, LotsFieldBox)
		SHADER_PARAMETER(uint32, LotsFieldOn)
		SHADER_PARAMETER(uint32, LotsFieldStylesOn)
		SHADER_PARAMETER(FIntPoint, LotsOriginFieldCell)
		SHADER_PARAMETER(FUintVector4, LotsSeeds)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LotsPrints)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LotsPayloads)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LOTS_PASS"), 5);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsTilePrintCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLots.usf", "LotsTilePrintCS", SF_Compute);

namespace CSCity
{
namespace
{
// The layouts (uint4 rows), as the shader's LOTS_*_STRIDE.
constexpr uint32 CSCityLots_BaseStride = 8;
constexpr uint32 CSCityLots_AuxStride = 9;
constexpr uint32 CSCityLots_PieceStride = 7;
constexpr uint32 CSCityLots_SegmentStride = 3;
constexpr uint32 CSCityLots_ReservedStride = 5;
constexpr uint32 CSCityLots_PathStride = 2;
constexpr uint32 CSCityLots_Buckets = 512u * 512u;
constexpr int32 CSCityLots_MaxCorners = 8;
// How far in from a corner the terraces under a plot are read (CSCity::FootprintSite's).
constexpr double CSCityLots_TerraceInset = 30.0;

uint32 CSCityLots_Bits(double Value)
{
	const float Single = float(Value);
	uint32 Out = 0;
	FMemory::Memcpy(&Out, &Single, sizeof(Out));
	return Out;
}

double CSCityLots_Float(uint32 Bits)
{
	float Single = 0.0f;
	FMemory::Memcpy(&Single, &Bits, sizeof(Single));
	return double(Single);
}

FUintVector4 CSCityLots_Row(double A, double B, double C, double D)
{
	return FUintVector4(CSCityLots_Bits(A), CSCityLots_Bits(B), CSCityLots_Bits(C), CSCityLots_Bits(D));
}

FRDGBufferSRVRef CSCityLots_None4(FRDGBuilder& GraphBuilder, const TCHAR* Name)
{
	static const TArray<FUintVector4> Zero = { FUintVector4(0u, 0u, 0u, 0u) };
	return CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Zero, Name, false, true).SRV;
}

FRDGBufferSRVRef CSCityLots_None1(FRDGBuilder& GraphBuilder, const TCHAR* Name)
{
	static const TArray<uint32> Zero = { 0u, 0u };
	return CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Zero, Name, false, true).SRV;
}

// A piece as the shader writes it (LOTS_PIECE_STRIDE rows, CSCityLots.usf's LotsWritePiece), back in the world.
bool CSCityLots_Piece(const uint32* Row, const FVector2D& Origin, FLotPiece& Out)
{
	const uint32 Corners = Row[26];
	if (Corners == 0u) return false;
	auto F = [Row](int32 Word) { return CSCityLots_Float(Row[Word]); };
	FLot& Lot = Out.Lot;
	Lot.Corners.Reset();
	for (int32 I = 0; I < FMath::Min<int32>(int32(Corners), 4); I++) Lot.Corners.Add(FVector2D(F(I * 2), F(I * 2 + 1)) + Origin);
	Lot.Centre = FVector2D(F(8), F(9)) + Origin;
	Lot.Front = FVector2D(F(10), F(11));
	Lot.Width = F(12);
	Lot.Depth = F(13);
	Lot.Base = F(14);
	Lot.Height = F(15);
	Lot.FrontHeightStart = F(16);
	Lot.FrontHeightEnd = F(17);
	Lot.FrontRoom = F(18);
	Lot.Drop = F(19);
	Lot.DropX = F(20);
	Lot.DropY = F(21);
	Lot.Id = uint64(Row[22]) | (uint64(Row[23]) << 32);
	Out.Tile = FIntPoint(int32(Row[24]), int32(Row[25]));
	Out.Flags = Row[27];
	return true;
}

// What the derive pass takes of the frame and the settings.
struct FCSCityLots_Shape
{
	FVector4f TileFrame = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FVector4f TileFrame2 = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FVector4f Sizes = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FVector4f Sizes2 = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FIntPoint OriginTerraceCell = FIntPoint::ZeroValue;
};

FCSCityLots_Shape CSCityLots_ShapeOf(const FLotsTileFrame& Frame, const FLotsGpuSettings& Settings)
{
	FCSCityLots_Shape Out;
	Out.TileFrame = FVector4f(float(Frame.L0.X), float(Frame.L0.Y), float(Frame.Lx.X), float(Frame.Lx.Y));
	Out.TileFrame2 = FVector4f(float(Frame.Ly.X), float(Frame.Ly.Y), float(1.0 / FMath::Max(Frame.TileCm, 1.0)), 0.0f);
	Out.Sizes = FVector4f(float(Settings.MinWidth), float(Settings.MinDepth), float(Settings.Gap), float(Settings.FrontReach));
	Out.Sizes2 = FVector4f(float(Settings.SlantWidth), Settings.bPlinth ? 1.0f : 0.0f, float(LotPathClearance), float(CSCityLots_TerraceInset));
	Out.OriginTerraceCell = FIntPoint(FMath::RoundToInt32(Frame.Origin.X / TerraceCellCm), FMath::RoundToInt32(Frame.Origin.Y / TerraceCellCm));
	return Out;
}

}

int32 LotsGridCells(const FVector2D& RelMin, const FVector2D& RelMax)
{
	const int64 X = FMath::FloorToInt64(RelMax.X / LotsGridCellCm) - FMath::FloorToInt64(RelMin.X / LotsGridCellCm) + 2;
	const int64 Y = FMath::FloorToInt64(RelMax.Y / LotsGridCellCm) - FMath::FloorToInt64(RelMin.Y / LotsGridCellCm) + 2;
	return int32(FMath::Clamp<int64>(X * Y, 1, 1 << 20));
}

void ForEachRoadStretch(TConstArrayView<FVector> Points, double HalfWidth, double Setback, uint64 Group, const FVector2D& Origin,
	TFunctionRef<void(const FUintVector4& Row0, const FUintVector4& Row1, const FUintVector4& Head, const FVector2D& RelMin, const FVector2D& RelMax)> Each)
{
	const double Reach = HalfWidth + Setback * 0.5;
	TArray<FVector2D> Kept;
	for (int32 S = 0; S + 1 < Points.Num();)
	{
		int32 E = S + 1;
		while (E + 1 < Points.Num())
		{
			const FVector2D From(Points[S]);
			const FVector2D To(Points[E + 1]);
			bool bStraight = true;
			for (int32 J = S + 1; J <= E && bStraight; J++) bStraight = FVector2D::Distance(FVector2D(Points[J]), FMath::ClosestPointOnSegment2D(FVector2D(Points[J]), From, To)) <= 2.0;
			if (!bStraight) break;
			E++;
		}
		if (Kept.Num() == 0) Kept.Add(FVector2D(Points[S]));
		Kept.Add(FVector2D(Points[E]));
		S = E;
	}
	for (int32 I = 0; I + 1 < Kept.Num(); I++)
	{
		const FVector2D A = Kept[I];
		const FVector2D B = Kept[I + 1];
		const FVector2D Along = (B - A).GetSafeNormal();
		if (Along.IsNearlyZero()) continue;
		const FVector2D Across(-Along.Y, Along.X);
		const FVector2D Corners[4] = { A - Along * Reach - Across * Reach, B + Along * Reach - Across * Reach, B + Along * Reach + Across * Reach, A - Along * Reach + Across * Reach };
		FVector2D Min = Corners[0];
		FVector2D Max = Corners[0];
		for (const FVector2D& Corner : Corners)
		{
			Min = FVector2D::Min(Min, Corner);
			Max = FVector2D::Max(Max, Corner);
		}
		const FVector2D P0 = Corners[0] - Origin;
		const FVector2D P1 = Corners[1] - Origin;
		const FVector2D P2 = Corners[2] - Origin;
		const FVector2D P3 = Corners[3] - Origin;
		Each(CSCityLots_Row(P0.X, P0.Y, P1.X, P1.Y), CSCityLots_Row(P2.X, P2.Y, P3.X, P3.Y), FUintVector4(CSCityLots_Bits(Setback * 0.5), 1u, uint32(Group), uint32(Group >> 32)), Min - Origin, Max - Origin);
	}
}

bool PackPolygonRows(const FPolygon& Polygon, double GrowBy, const FVector2D& Origin, TArray<FUintVector4>& Out, FVector2D& OutRelMin, FVector2D& OutRelMax)
{
	if (Polygon.Num() < 3) return false;
	FPolygon Kept = Grow(Polygon, GrowBy);
	if (Kept.Num() > CSCityLots_MaxCorners)
	{
		const FBlock Box = HullBlock(Kept, 0.0, 0.0);
		const FVector2D Middle(Box.Base);
		const FVector2D Out2 = Box.Front.GetSafeNormal();
		const FVector2D Along(Out2.Y, -Out2.X);
		const FVector2D HX = Along * (Box.Width * 0.5);
		const FVector2D HY = Out2 * (Box.Depth * 0.5);
		Kept = { Middle - HX - HY, Middle + HX - HY, Middle + HX + HY, Middle - HX + HY };
	}
	const int32 Count = FMath::Min(Kept.Num(), CSCityLots_MaxCorners);
	Out.Add(FUintVector4(uint32(Count), 0u, 0u, 0u));
	FVector2D Points[CSCityLots_MaxCorners];
	OutRelMin = FVector2D(TNumericLimits<double>::Max());
	OutRelMax = FVector2D(TNumericLimits<double>::Lowest());
	for (int32 I = 0; I < CSCityLots_MaxCorners; I++)
	{
		Points[I] = I < Count ? Kept[I] - Origin : FVector2D::ZeroVector;
		if (I >= Count) continue;
		OutRelMin = FVector2D::Min(OutRelMin, Points[I]);
		OutRelMax = FVector2D::Max(OutRelMax, Points[I]);
	}
	for (int32 I = 0; I < CSCityLots_MaxCorners; I += 2) Out.Add(CSCityLots_Row(Points[I].X, Points[I].Y, Points[I + 1].X, Points[I + 1].Y));
	return true;
}

// The plots' buffers, render thread only (CSCityLotsGpu.h).
class FLotsGpuData
{
public:
	TRefCountPtr<FRDGPooledBuffer> Base;
	TRefCountPtr<FRDGPooledBuffer> Aux;
	TRefCountPtr<FRDGPooledBuffer> Derived;
	TRefCountPtr<FRDGPooledBuffer> TileIndex;
	TRefCountPtr<FRDGPooledBuffer> Segments;
	TRefCountPtr<FRDGPooledBuffer> GridOffsets;
	TRefCountPtr<FRDGPooledBuffer> GridItems;
	uint32 NumLots = 0;
	uint32 SegmentSlots = 0;
	uint32 LiveSlots = 0;
	uint32 GridCapacity = 0;
	FIntVector4 IndexRect = FIntVector4(0, 0, 0, 0);
};

// What goes up with a derive: a new base, and the stretches that came or went since the last.
struct FLotsUpload
{
	bool bBase = false;
	TArray<FUintVector4> Base;
	TArray<FUintVector2> TileIndex;
	FIntVector4 IndexRect = FIntVector4(0, 0, 0, 0);
	int32 NumLots = 0;
	bool bSegments = false;
	// 4 rows a write: (slot, 0, 0, 0), then the slot's three. One write a slot (Write), so that no two threads of the write pass write one slot.
	TArray<FUintVector4> SegmentWrites;
	TMap<int32, int32> SlotWrites;
	int32 SegmentSlots = 0;
	int64 GridCapacity = 0;

	// A slot's three rows into the upload. A slot written already in it (a road gone and the next one put into the slot it freed) takes the
	// later rows in place: the pass writes a record a thread, and two records of one slot raced, the zeros of the road gone could win over the
	// road that came (found at the wave-4 integration, 2026-11-20).
	void Write(int32 Slot, const FUintVector4& Row0, const FUintVector4& Row1, const FUintVector4& Row2)
	{
		bSegments = true;
		int32& At = SlotWrites.FindOrAdd(Slot, INDEX_NONE);
		if (At == INDEX_NONE)
		{
			At = SegmentWrites.Num();
			SegmentWrites.Add(FUintVector4(uint32(Slot), 0u, 0u, 0u));
			SegmentWrites.AddDefaulted(3);
		}
		SegmentWrites[At + 1] = Row0;
		SegmentWrites[At + 2] = Row1;
		SegmentWrites[At + 3] = Row2;
	}
};

namespace
{
// A derive on its way: run on the render thread when started, looked at with the city's GPU writes, landed on the game thread.
class FCSCityLots_Derive : public FGpuWrite
{
public:
	TSharedPtr<FLotsGpuData> Data;
	TSharedPtr<FLotsUpload> Upload;
	TArray<FUintVector4> Reserved;
	int32 NumReserved = 0;
	TArray<FUintVector4> Paths;
	int32 NumPaths = 0;
	TArray<int32> Lots;
	bool bBase = false;
	TSharedPtr<FTerraceFieldGpu> Terraces;
	double TerraceStep = 75.0;
	FLotsTileFrame Frame;
	FLotsGpuSettings Settings;
	TFunction<void(FLotsDerived&&)> Landed;
	FLotsDerived Result;
	FRHIGPUBufferReadback* Readback = nullptr;
	uint32 OutBytes = 0;

	virtual ~FCSCityLots_Derive() override
	{
		if (!Readback) return;
		ENQUEUE_RENDER_COMMAND(CSCityLotsReadback)([Readback = Readback](FRHICommandListImmediate&) { delete Readback; });
	}

	void Run(FRHICommandListImmediate& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsDerive);
		FLotsGpuData& D = *Data;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityLots.Derive"));
		const FCSCityLots_Shape Shape = CSCityLots_ShapeOf(Frame, Settings);
		auto Registered = [&GraphBuilder](const TRefCountPtr<FRDGPooledBuffer>& Pooled, const TCHAR* Name) { return Pooled.IsValid() ? GraphBuilder.RegisterExternalBuffer(Pooled, Name) : FRDGBufferRef(nullptr); };
		FRDGBufferRef Base = Registered(D.Base, TEXT("CSCityLots.Base"));
		FRDGBufferRef Aux = Registered(D.Aux, TEXT("CSCityLots.Aux"));
		FRDGBufferRef Derived = Registered(D.Derived, TEXT("CSCityLots.Derived"));
		FRDGBufferRef Segments = Registered(D.Segments, TEXT("CSCityLots.Segments"));
		FRDGBufferRef Offsets = Registered(D.GridOffsets, TEXT("CSCityLots.GridOffsets"));
		FRDGBufferRef Items = Registered(D.GridItems, TEXT("CSCityLots.GridItems"));

		// A new base: its plots, their columns and their pieces (none yet), the index of its tiles.
		if (Upload && Upload->bBase)
		{
			const uint32 Count = uint32(FMath::Max(Upload->NumLots, 1));
			FRDGBufferDesc BaseDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Count * CSCityLots_BaseStride);
			BaseDesc.Usage |= EBufferUsageFlags::SourceCopy;
			Base = GraphBuilder.CreateBuffer(BaseDesc, TEXT("CSCityLots.Base"));
			if (Upload->Base.Num() > 0) GraphBuilder.QueueBufferUpload(Base, Upload->Base.GetData(), Upload->Base.Num() * sizeof(FUintVector4));
			else AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Base), 0u);
			Aux = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Count * CSCityLots_AuxStride), TEXT("CSCityLots.Aux"));
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Aux), 0u);
			Derived = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Count * LotPieces * CSCityLots_PieceStride), TEXT("CSCityLots.Derived"));
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Derived), 0u);
			TArray<FUintVector2> Index = Upload->TileIndex;
			if (Index.Num() == 0) Index.Add(FUintVector2(0u, 0u));
			const FRDGBufferRef TileIndex = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector2), uint32(Index.Num())), TEXT("CSCityLots.TileIndex"));
			GraphBuilder.QueueBufferUpload(TileIndex, Index.GetData(), Index.Num() * sizeof(FUintVector2));
			GraphBuilder.QueueBufferExtraction(Base, &D.Base);
			GraphBuilder.QueueBufferExtraction(Aux, &D.Aux);
			GraphBuilder.QueueBufferExtraction(Derived, &D.Derived);
			GraphBuilder.QueueBufferExtraction(TileIndex, &D.TileIndex);
			D.NumLots = uint32(Upload->NumLots);
			D.IndexRect = Upload->IndexRect;
		}

		// The stretches that came or went into their slots (grown first, what they held kept), then the grid binned again from every slot.
		if (Upload && Upload->bSegments)
		{
			const uint32 Needed = uint32(FMath::Max(Upload->SegmentSlots, 1));
			if (!Segments || D.SegmentSlots < Needed)
			{
				const uint32 Slots = FMath::Max3(Needed, D.SegmentSlots * 2u, 1024u);
				const FRDGBufferRef Grown = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Slots * CSCityLots_SegmentStride), TEXT("CSCityLots.Segments"));
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Grown), 0u);
				if (Segments && D.SegmentSlots > 0) AddCopyBufferPass(GraphBuilder, Grown, 0, Segments, 0, uint64(D.SegmentSlots) * CSCityLots_SegmentStride * sizeof(FUintVector4));
				Segments = Grown;
				D.SegmentSlots = Slots;
				GraphBuilder.QueueBufferExtraction(Grown, &D.Segments);
			}
			D.LiveSlots = FMath::Max(D.LiveSlots, uint32(Upload->SegmentSlots));
			// One record a slot (FLotsUpload::Write): a thread a record, none racing another.
			if (Upload->SegmentWrites.Num() >= 4)
			{
				const uint32 Writes = uint32(Upload->SegmentWrites.Num() / 4);
				FCSCityLotsSegmentWriteCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsSegmentWriteCS::FParameters>();
				Params->LotsSegmentWrites = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Upload->SegmentWrites, TEXT("CSCityLots.SegmentWrites"), false, true).SRV;
				Params->LotsSegmentsRW = GraphBuilder.CreateUAV(Segments);
				Params->LotsNumWrites = Writes;
				TShaderMapRef<FCSCityLotsSegmentWriteCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.SegmentWrite (%u)", Writes), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(Writes), 64));
			}
			const float InvCell = float(1.0 / LotsGridCellCm);
			const FRDGBufferRef Counts = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSCityLots_Buckets), TEXT("CSCityLots.GridCounts"));
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Counts), 0u);
			if (D.LiveSlots > 0)
			{
				FCSCityLotsGridCountCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsGridCountCS::FParameters>();
				Params->LotsSegments = GraphBuilder.CreateSRV(Segments);
				Params->LotsInvCell = InvCell;
				Params->LotsNumSlots = D.LiveSlots;
				Params->LotsGridCounts = GraphBuilder.CreateUAV(Counts);
				TShaderMapRef<FCSCityLotsGridCountCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.GridCount"), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(D.LiveSlots), 64));
			}
			Offsets = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSCityLots_Buckets + 1u), TEXT("CSCityLots.GridOffsets"));
			{
				FCSCityLotsGridScanCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsGridScanCS::FParameters>();
				Params->LotsGridCountsIn = GraphBuilder.CreateSRV(Counts);
				Params->LotsGridOffsetsRW = GraphBuilder.CreateUAV(Offsets);
				TShaderMapRef<FCSCityLotsGridScanCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.GridScan"), Shader, Params, FIntVector(1, 1, 1));
			}
			const uint32 Capacity = uint32(FMath::Clamp<int64>(Upload->GridCapacity, 1, MAX_int32 / 4));
			Items = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Capacity), TEXT("CSCityLots.GridItems"));
			if (D.LiveSlots > 0)
			{
				// The counts again, as each bucket's cursor.
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Counts), 0u);
				FCSCityLotsGridFillCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsGridFillCS::FParameters>();
				Params->LotsSegments = GraphBuilder.CreateSRV(Segments);
				Params->LotsInvCell = InvCell;
				Params->LotsNumSlots = D.LiveSlots;
				Params->LotsGridOffsets = GraphBuilder.CreateSRV(Offsets);
				Params->LotsGridCursor = GraphBuilder.CreateUAV(Counts);
				Params->LotsGridItemsRW = GraphBuilder.CreateUAV(Items);
				Params->LotsGridCapacity = Capacity;
				TShaderMapRef<FCSCityLotsGridFillCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.GridFill"), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(D.LiveSlots), 64));
			}
			else AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Items), 0u);
			GraphBuilder.QueueBufferExtraction(Offsets, &D.GridOffsets);
			GraphBuilder.QueueBufferExtraction(Items, &D.GridItems);
			D.GridCapacity = Capacity;
		}

		// The plots asked for, derived again; their pieces into the current set and the list read back.
		const int32 Count = Lots.Num();
		if (Count > 0 && Base && Aux && Derived)
		{
			TArray<uint32> Candidates;
			Candidates.Reserve(Count);
			for (const int32 Lot : Lots) Candidates.Add(uint32(Lot));
			OutBytes = uint32(Count) * LotPieces * CSCityLots_PieceStride * sizeof(FUintVector4);
			FRDGBufferDesc OutDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), uint32(Count) * LotPieces * CSCityLots_PieceStride);
			OutDesc.Usage |= EBufferUsageFlags::SourceCopy;
			const FRDGBufferRef Out = GraphBuilder.CreateBuffer(OutDesc, TEXT("CSCityLots.Out"));
			FCSCityLotsDeriveCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsDeriveCS::FParameters>();
			Params->LotsSegments = Segments ? GraphBuilder.CreateSRV(Segments) : CSCityLots_None4(GraphBuilder, TEXT("CSCityLots.NoSegments"));
			Params->LotsInvCell = float(1.0 / LotsGridCellCm);
			Params->LotsBase = GraphBuilder.CreateSRV(Base);
			Params->LotsAux = GraphBuilder.CreateUAV(Aux);
			Params->LotsDerived = GraphBuilder.CreateUAV(Derived);
			Params->LotsOut = GraphBuilder.CreateUAV(Out);
			Params->LotsCandidates = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Candidates, TEXT("CSCityLots.Candidates"), false, true).SRV;
			Params->LotsNumCandidates = uint32(Count);
			const int32 GroupsX = FMath::Min(Count, 65535);
			Params->LotsGroupsX = uint32(GroupsX);
			Params->LotsBaseMode = bBase ? 1u : 0u;
			// With no road yet, every bucket reads as empty (past the one-element buffer, a read gives 0).
			Params->LotsGridOffsets = Offsets ? GraphBuilder.CreateSRV(Offsets) : CSCityLots_None1(GraphBuilder, TEXT("CSCityLots.NoOffsets"));
			Params->LotsGridItems = Items ? GraphBuilder.CreateSRV(Items) : CSCityLots_None1(GraphBuilder, TEXT("CSCityLots.NoItems"));
			Params->LotsReserved = NumReserved > 0 ? CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Reserved, TEXT("CSCityLots.Reserved"), false, true).SRV : CSCityLots_None4(GraphBuilder, TEXT("CSCityLots.NoReserved"));
			Params->LotsNumReserved = uint32(NumReserved);
			Params->LotsPaths = NumPaths > 0 ? CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Paths, TEXT("CSCityLots.Paths"), false, true).SRV : CSCityLots_None4(GraphBuilder, TEXT("CSCityLots.NoPaths"));
			Params->LotsNumPaths = uint32(NumPaths);
			const FTerraceBinding Bound = BindTerraces(GraphBuilder, Terraces.Get());
			Params->LotsTerraceTable = Bound.Table;
			Params->LotsTerracePool = Bound.Pool;
			Params->LotsTerracePages = Bound.Pages;
			Params->LotsTerraceOn = Terraces ? 1u : 0u;
			Params->LotsTerraceStep = float(TerraceStep);
			Params->LotsOriginTerraceCell = Shape.OriginTerraceCell;
			Params->LotsTileFrame = Shape.TileFrame;
			Params->LotsTileFrame2 = Shape.TileFrame2;
			Params->LotsSizes = Shape.Sizes;
			Params->LotsSizes2 = Shape.Sizes2;
			TShaderMapRef<FCSCityLotsDeriveCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.Derive (%d plots%s)", Count, bBase ? TEXT(", base") : TEXT("")), Shader, Params, FIntVector(GroupsX, FMath::DivideAndRoundUp(Count, GroupsX), 1));
			Readback = new FRHIGPUBufferReadback(TEXT("CSCityLots.OutReadback"));
			AddEnqueueCopyPass(GraphBuilder, Readback, Out, OutBytes);
		}
		GraphBuilder.Execute();
	}

	virtual void Look(FRHICommandListImmediate& RHICmdList) override
	{
		if (State.load(std::memory_order_relaxed) != 0) return;
		// Nothing was asked of the GPU (no base yet): it lands with nothing read.
		if (!Readback)
		{
			Result.bRead = false;
			State.store(1, std::memory_order_release);
			return;
		}
		if (!Readback->IsReady()) return;
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsLook);
		const int32 Count = Lots.Num();
		Result.Pieces.SetNum(Count);
		if (const uint32* Words = static_cast<const uint32*>(Readback->Lock(OutBytes)))
		{
			const uint32 Stride = CSCityLots_PieceStride * 4u;
			for (int32 C = 0; C < Count; C++)
			{
				for (int32 Piece = 0; Piece < LotPieces; Piece++)
				{
					FLotPiece One;
					if (!CSCityLots_Piece(Words + (uint32(C) * LotPieces + uint32(Piece)) * Stride, Frame.Origin, One)) continue;
					if ((One.Flags & 16u) != 0u) Result.Overflows++;
					Result.Pieces[C].Add(MoveTemp(One));
				}
			}
			Readback->Unlock();
			Result.bRead = true;
		}
		else
		{
			Result.Pieces.Reset();
			Result.bRead = false;
		}
		State.store(1, std::memory_order_release);
	}

	virtual void Land() override
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsLand);
		if (Landed) Landed(MoveTemp(Result));
	}
};
}

FLotsGpu::FLotsGpu(const FLotsTileFrame& InFrame, const FLotsGpuSettings& InSettings)
	: Frame(InFrame), Settings(InSettings), Data(MakeShared<FLotsGpuData>()), InFlight(MakeShared<FFacadeGpu>())
{
}

FLotsGpu::~FLotsGpu() = default;

FLotsUpload& FLotsGpu::Next()
{
	if (!Pending) Pending = MakeShared<FLotsUpload>();
	return *Pending;
}

void FLotsGpu::SetBase(TArray<FLot>&& Lots, const TArray<FIntPoint>& Tiles)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsSetBase);
	Serial++;
	NumLots = Lots.Num();
	ByTile.Reset();
	// In order of their tiles (row by row), each tile's in the layout's order.
	TArray<int32> Order;
	Order.Reserve(NumLots);
	for (int32 I = 0; I < NumLots; I++) Order.Add(I);
	auto TileAt = [&Tiles](int32 I) { return Tiles.IsValidIndex(I) ? Tiles[I] : FIntPoint::ZeroValue; };
	Order.StableSort([&TileAt](int32 A, int32 B)
	{
		const FIntPoint TA = TileAt(A);
		const FIntPoint TB = TileAt(B);
		return TA.Y != TB.Y ? TA.Y < TB.Y : TA.X < TB.X;
	});
	FLotsUpload& Up = Next();
	Up.bBase = true;
	Up.NumLots = NumLots;
	Up.Base.Reset(NumLots * CSCityLots_BaseStride);
	FIntPoint Min(MAX_int32, MAX_int32);
	FIntPoint Max(MIN_int32, MIN_int32);
	for (int32 Index = 0; Index < NumLots; Index++)
	{
		const FLot& Lot = Lots[Order[Index]];
		const FIntPoint Tile = TileAt(Order[Index]);
		FIntPoint& Range = ByTile.FindOrAdd(Tile, FIntPoint(Index, 0));
		Range.Y++;
		Min = Min.ComponentMin(Tile);
		Max = Max.ComponentMax(Tile);
		// Its frame: the middle of its front, towards the road; X across it (Front turned clockwise, as the building's).
		const FVector2D Front = Lot.Front.GetSafeNormal();
		const FVector2D X(Front.Y, -Front.X);
		const FVector2D O = Lot.Centre + Front * (Lot.Depth * 0.5);
		// Its back at either side (t back from the front): the corners well behind the front.
		double Left = Lot.Depth;
		double Right = Lot.Depth;
		bool bLeft = false;
		bool bRight = false;
		for (const FVector2D& Corner : Lot.Corners)
		{
			const FVector2D Offset = Corner - O;
			const double S = Offset.Dot(X);
			const double T = -Offset.Dot(Front);
			if (T <= Lot.Depth * 0.25) continue;
			if (S < 0.0)
			{
				Left = bLeft ? FMath::Max(Left, T) : T;
				bLeft = true;
			}
			else
			{
				Right = bRight ? FMath::Max(Right, T) : T;
				bRight = true;
			}
		}
		const double Width = Lot.Width;
		const double BackA = 0.5 * (Left + Right);
		const double BackB = Width > 0.0 ? (Right - Left) / Width : 0.0;
		const double Grow = FMath::Max(0.0, Settings.Deepest - Lot.Depth);
		const FVector2D Rel = O - Frame.Origin;
		Up.Base.Add(CSCityLots_Row(Rel.X, Rel.Y, Front.X, Front.Y));
		Up.Base.Add(CSCityLots_Row(Width, BackA, BackB, Grow));
		Up.Base.Add(CSCityLots_Row(Lot.Base, Lot.Height, Lot.FrontHeightStart, Lot.FrontHeightEnd));
		Up.Base.Add(CSCityLots_Row(Lot.FrontRoom, Lot.Drop, Lot.DropX, Lot.DropY));
		const int32 Corners = FMath::Min(Lot.Corners.Num(), 4);
		Up.Base.Add(FUintVector4(uint32(Lot.Id), uint32(Lot.Id >> 32), uint32(Corners), 1u));
		FVector2D Points[4] = { FVector2D::ZeroVector, FVector2D::ZeroVector, FVector2D::ZeroVector, FVector2D::ZeroVector };
		for (int32 I = 0; I < Corners; I++) Points[I] = Lot.Corners[I] - Frame.Origin;
		Up.Base.Add(CSCityLots_Row(Points[0].X, Points[0].Y, Points[1].X, Points[1].Y));
		Up.Base.Add(CSCityLots_Row(Points[2].X, Points[2].Y, Points[3].X, Points[3].Y));
		const FVector2D Centre = Lot.Centre - Frame.Origin;
		Up.Base.Add(CSCityLots_Row(Centre.X, Centre.Y, Lot.Width, Lot.Depth));
	}
	// The index of its tiles: a rectangle round them, each tile its first plot and how many.
	Up.TileIndex.Reset();
	Up.IndexRect = FIntVector4(0, 0, 0, 0);
	if (NumLots > 0)
	{
		const FIntPoint Size = Max - Min + FIntPoint(1, 1);
		Up.IndexRect = FIntVector4(Min.X, Min.Y, Size.X, Size.Y);
		Up.TileIndex.SetNumZeroed(Size.X * Size.Y);
		for (const TPair<FIntPoint, FIntPoint>& Pair : ByTile) Up.TileIndex[(Pair.Key.Y - Min.Y) * Size.X + (Pair.Key.X - Min.X)] = FUintVector2(uint32(Pair.Value.X), uint32(Pair.Value.Y));
	}
	Lots.Reset();
}

void FLotsGpu::BaseLotsIn(const FIntPoint& Tile, TArray<int32>& Out) const
{
	if (const FIntPoint* Range = ByTile.Find(Tile)) for (int32 I = 0; I < Range->Y; I++) Out.Add(Range->X + I);
}

void FLotsGpu::BaseTiles(TArray<FIntPoint>& Out) const
{
	ByTile.GetKeys(Out);
}

void FLotsGpu::PutRoad(uint64 Key, TConstArrayView<FVector> Points, double HalfWidth, double Setback, uint64 Group)
{
	if (RoadSlots.Contains(Key)) RemoveRoad(Key);
	TArray<int32>& Slots = RoadSlots.Add(Key);
	FLotsUpload& Up = Next();
	Up.bSegments = true;
	// The line in stretches as long as it keeps within 2 cm of straight (a straight road is one), each a box: as wide as the road and half its
	// setback each side, and as far past its ends.
	ForEachRoadStretch(Points, HalfWidth, Setback, Group, Frame.Origin, [&](const FUintVector4& Row0, const FUintVector4& Row1, const FUintVector4& Head, const FVector2D& RelMin, const FVector2D& RelMax)
	{
		const int32 Slot = FreeSlots.Num() > 0 ? FreeSlots.Pop(EAllowShrinking::No) : HighWater++;
		if (SlotCells.Num() <= Slot) SlotCells.SetNumZeroed(Slot + 1);
		SlotCells[Slot] = LotsGridCells(RelMin, RelMax);
		Cells += SlotCells[Slot];
		Slots.Add(Slot);
		Up.Write(Slot, Row0, Row1, Head);
	});
	Up.SegmentSlots = HighWater;
	Up.GridCapacity = Cells;
}

void FLotsGpu::RemoveRoad(uint64 Key)
{
	TArray<int32> Slots;
	if (!RoadSlots.RemoveAndCopyValue(Key, Slots)) return;
	FLotsUpload& Up = Next();
	Up.bSegments = true;
	for (const int32 Slot : Slots)
	{
		Up.Write(Slot, FUintVector4(0u, 0u, 0u, 0u), FUintVector4(0u, 0u, 0u, 0u), FUintVector4(0u, 0u, 0u, 0u));
		Cells -= SlotCells.IsValidIndex(Slot) ? SlotCells[Slot] : 0;
		if (SlotCells.IsValidIndex(Slot)) SlotCells[Slot] = 0;
		FreeSlots.Add(Slot);
	}
	Up.SegmentSlots = HighWater;
	Up.GridCapacity = Cells;
}

void FLotsGpu::SetReserved(TConstArrayView<FPolygon> Plots)
{
	ReservedRows.Reset();
	NumReserved = 0;
	// Kept half a Gap from (LayoutLots' ReservedGap); past eight corners, the smallest box round it.
	FVector2D Min;
	FVector2D Max;
	for (const FPolygon& Plot : Plots) if (PackPolygonRows(Plot, Settings.Gap * 0.5, Frame.Origin, ReservedRows, Min, Max)) NumReserved++;
}

void FLotsGpu::SetPaths(TConstArrayView<FGroundPath> Paths)
{
	PathRows.Reset();
	NumPaths = 0;
	for (const FGroundPath& Path : Paths)
	{
		const FVector2D A = Path.A - Frame.Origin;
		const FVector2D B = Path.B - Frame.Origin;
		PathRows.Add(CSCityLots_Row(A.X, A.Y, B.X, B.Y));
		PathRows.Add(CSCityLots_Row(Path.HalfWidth, 0.0, 0.0, 0.0));
		NumPaths++;
	}
}

void FLotsGpu::Derive(TArray<int32>&& Lots, bool bBase, const TSharedPtr<FTerraceFieldGpu>& Terraces, double TerraceStep, TFunction<void(FLotsDerived&&)> Landed)
{
	const TSharedRef<FCSCityLots_Derive> Job = MakeShared<FCSCityLots_Derive>();
	Job->Gpu = InFlight;
	Job->Data = Data;
	Job->Upload = MoveTemp(Pending);
	Pending.Reset();
	Job->Reserved = ReservedRows;
	Job->NumReserved = NumReserved;
	Job->Paths = PathRows;
	Job->NumPaths = NumPaths;
	Job->bBase = bBase;
	Job->Terraces = Terraces;
	Job->TerraceStep = TerraceStep;
	Job->Frame = Frame;
	Job->Settings = Settings;
	Job->Result.BaseSerial = Serial;
	const bool bRead = Lots.Num() > 0 && NumLots > 0;
	if (bRead)
	{
		Job->Result.Lots = Lots;
		Job->Lots = MoveTemp(Lots);
		Job->Landed = MoveTemp(Landed);
	}
	// The macro is more than one statement: braces.
	if (Job->Upload || bRead)
	{
		ENQUEUE_RENDER_COMMAND(CSCityLotsDerive)([Job](FRHICommandListImmediate& RHICmdList) { Job->Run(RHICmdList); });
	}
	if (bRead)
	{
		AddGpuWrite(Job);
		return;
	}
	// Nothing to read back: landed now.
	FLotsDerived Empty;
	Empty.BaseSerial = Serial;
	Empty.bRead = true;
	if (Landed) Landed(MoveTemp(Empty));
}

FLotsPrintInputs FLotsGpu::PrintInputs(const TSharedPtr<FFacadeFieldGpu>& Field, uint64 LotsSeed, uint64 FieldSeed) const
{
	FLotsPrintInputs In;
	In.Data = Data;
	In.Field = Field;
	In.OriginFieldCell = FIntPoint(FMath::RoundToInt32(Frame.Origin.X / 400.0), FMath::RoundToInt32(Frame.Origin.Y / 400.0));
	In.Radius = FMath::Max(Frame.Radius, 1);
	In.LotsSeed = LotsSeed;
	In.FieldSeed = FieldSeed;
	In.Frame = Frame;
	In.Settings = Settings;
	In.Reserved = ReservedRows;
	return In;
}

TArray<FLot> FLotsGpu::ReadBaseForTest() const
{
	TArray<uint32> Words;
	const TSharedRef<FLotsGpuData> Held = Data;
	ENQUEUE_RENDER_COMMAND(CSCityLotsReadBaseForTest)([Held, &Words](FRHICommandListImmediate& RHICmdList)
	{
		if (!Held->Base.IsValid() || Held->NumLots == 0) return;
		const uint32 Bytes = Held->NumLots * CSCityLots_BaseStride * sizeof(FUintVector4);
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityLots.ReadBaseForTest"));
		FRHIGPUBufferReadback Back(TEXT("CSCityLots.BaseReadback"));
		AddEnqueueCopyPass(GraphBuilder, &Back, GraphBuilder.RegisterExternalBuffer(Held->Base), Bytes);
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !Back.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const void* Read = Back.Lock(Bytes))
		{
			Words.SetNumUninitialized(int32(Bytes / sizeof(uint32)));
			FMemory::Memcpy(Words.GetData(), Read, Bytes);
			Back.Unlock();
		}
	});
	FlushRenderingCommands();
	TArray<FLot> Out;
	const int32 Stride = int32(CSCityLots_BaseStride) * 4;
	for (int32 Row = 0; Row + Stride <= Words.Num(); Row += Stride)
	{
		const uint32* W = Words.GetData() + Row;
		auto F = [W](int32 Word) { return CSCityLots_Float(W[Word]); };
		FLot& Lot = Out.AddDefaulted_GetRef();
		const int32 Corners = FMath::Min<int32>(int32(W[18]), 4);
		for (int32 I = 0; I < Corners; I++) Lot.Corners.Add(FVector2D(F(20 + I * 2), F(21 + I * 2)) + Frame.Origin);
		Lot.Front = FVector2D(F(2), F(3));
		Lot.Base = F(8);
		Lot.Height = F(9);
		Lot.FrontHeightStart = F(10);
		Lot.FrontHeightEnd = F(11);
		Lot.FrontRoom = F(12);
		Lot.Drop = F(13);
		Lot.DropX = F(14);
		Lot.DropY = F(15);
		Lot.Id = uint64(W[16]) | (uint64(W[17]) << 32);
		Lot.Centre = FVector2D(F(28), F(29)) + Frame.Origin;
		Lot.Width = F(30);
		Lot.Depth = F(31);
	}
	return Out;
}

void AddLotsPrintPass(FRDGBuilder& GraphBuilder, const FLotsPrintInputs& In, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers)
{
	const int32 Count = Candidates.Num();
	if (Count == 0 || !In.Data) return;
	const FLotsGpuData& D = *In.Data;
	FCSCityLotsTilePrintCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsTilePrintCS::FParameters>();
	Params->LotsPrintCandidates = Buffers.Candidates;
	const bool bLots = D.Derived.IsValid() && D.TileIndex.IsValid() && D.NumLots > 0;
	Params->LotsDerivedIn = bLots ? GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(D.Derived, TEXT("CSCityLots.Derived"))) : CSCityLots_None4(GraphBuilder, TEXT("CSCityLots.NoDerived"));
	if (bLots) Params->LotsTileIndex = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(D.TileIndex, TEXT("CSCityLots.TileIndex")));
	else
	{
		static const TArray<FUintVector2> NoIndex = { FUintVector2(0u, 0u) };
		Params->LotsTileIndex = CSHelper::CreateUploadedStructuredBuffer<FUintVector2>(GraphBuilder, NoIndex, TEXT("CSCityLots.NoTileIndex"), false, true).SRV;
	}
	Params->LotsIndexRect = bLots ? D.IndexRect : FIntVector4(0, 0, 0, 0);
	Params->LotsRadius = In.Radius;
	Params->LotsNumCandidates = uint32(Count);
	const int32 GroupsX = FMath::Min(Count, 65535);
	Params->LotsGroupsX = uint32(GroupsX);
	const FFieldBinding Field = BindField(GraphBuilder, In.Field.Get());
	Params->LotsFieldTable = Field.Table;
	Params->LotsFieldPages = Field.Pages;
	Params->LotsFieldStyles = Field.Styles;
	Params->LotsFieldBox = Field.Box;
	Params->LotsFieldOn = Field.On;
	Params->LotsFieldStylesOn = Field.StylesOn;
	Params->LotsOriginFieldCell = In.OriginFieldCell;
	Params->LotsSeeds = FUintVector4(uint32(In.LotsSeed), uint32(In.LotsSeed >> 32), uint32(In.FieldSeed), uint32(In.FieldSeed >> 32));
	Params->LotsPrints = Buffers.Fingerprints;
	Params->LotsPayloads = Buffers.Payloads;
	TShaderMapRef<FCSCityLotsTilePrintCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.TilePrint (%d tiles)", Count), Shader, Params, FIntVector(GroupsX, FMath::DivideAndRoundUp(Count, GroupsX), 1));
}

void AddLotsAirPasses(FRDGBuilder& GraphBuilder, const FLotsPrintInputs& In, const FAirLotsPlan& Plan, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers)
{
	// With no anchor to lay out, what changed of the anchors still goes in.
	if (Candidates.Num() == 0 || !In.Data || (Plan.IsEmpty() && !Plan.Writes)) return;
	const FLotsGpuData& D = *In.Data;
	FAirLotsGraphInputs Graph;
	// The roads as the derive before this put them (none yet: the plan's own, none).
	if (D.Segments.IsValid() && D.GridOffsets.IsValid() && D.GridItems.IsValid())
	{
		Graph.Segments = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(D.Segments, TEXT("CSCityLots.Segments")));
		Graph.BandOffsets = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(D.GridOffsets, TEXT("CSCityLots.GridOffsets")));
		Graph.BandItems = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(D.GridItems, TEXT("CSCityLots.GridItems")));
		Graph.BandSide = 512;
	}
	if (D.Derived.IsValid() && D.NumLots > 0)
	{
		Graph.Pieces = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(D.Derived, TEXT("CSCityLots.Derived")));
		Graph.NumPieceItems = D.NumLots * uint32(LotPieces);
	}
	Graph.Field = In.Field.Get();
	Graph.OriginFieldCell = In.OriginFieldCell;
	uint32 Words = 0;
	const FRDGBufferRef List = AddAirLotsPasses(GraphBuilder, Plan, Graph, Candidates, Buffers.Fingerprints, uint32(LotsLanes) * 2u, Words);
	if (!List || !Buffers.ExtraOut || !Buffers.ExtraWordsOut) return;
	*Buffers.ExtraOut = List;
	*Buffers.ExtraWordsOut = Words;
}
}
