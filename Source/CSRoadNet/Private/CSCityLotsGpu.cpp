#include "CSCityLotsGpu.h"

#include "CSCityAirLotsGpu.h"
#include "ComputeShaderGenerateHelper.h"
#include "CSCityFieldBuildingMaps.h"
#include "CSCityGpuWrite.h"
#include "CSCityGround.h"
#include "CSCityLotsLayoutGpu.h"
#include "CSCityTerraceGpu.h"
#include "CSRoadNet.h"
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
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsCountIn)
		SHADER_PARAMETER(uint32, LotsCountAt)
		SHADER_PARAMETER(uint32, LotsGroupsX)
		SHADER_PARAMETER(uint32, LotsBaseMode)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsGridOffsets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsGridItems)
		SHADER_PARAMETER(uint32, LotsGridCapacity)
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
		// CityEditGpu wave 8 L8: the building maps' storeys (CSCityFieldBuildingMaps.h).
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsBuildingTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsBuildingCells)
		SHADER_PARAMETER(FIntVector4, LotsBuildingBox)
		SHADER_PARAMETER(uint32, LotsBuildingOn)
		SHADER_PARAMETER(FIntPoint, LotsBuildingOriginCell)
		SHADER_PARAMETER(float, LotsStoreyHeight)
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
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsOrder)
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

bool PackPolygonRows(const FPolygon& Polygon, double GrowBy, const FVector2D& Origin, TArray<FUintVector4>& Out, FVector2D& OutRelMin, FVector2D& OutRelMax, uint32 Kind)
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
	Out.Add(FUintVector4(uint32(Count), Kind, 0u, 0u));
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

// The plots' buffers, render thread only (CSCityLotsGpu.h). A row of Base, Aux and Derived is a candidate address of the layout (NumLots of
// them, the base's rows), its plot's or none; Order the rows with a plot by base tile, TileIndex where each base tile's rows start in it. The
// layout's inputs, slots and candidates (Layout), and the roads' stretches and grid as they were when it was laid out (R0: what a row laid out
// again has its columns kept among), for laying parts of it out again.
class FLotsGpuData
{
public:
	TRefCountPtr<FRDGPooledBuffer> Base;
	TRefCountPtr<FRDGPooledBuffer> Aux;
	TRefCountPtr<FRDGPooledBuffer> Derived;
	TRefCountPtr<FRDGPooledBuffer> Order;
	TRefCountPtr<FRDGPooledBuffer> TileIndex;
	TRefCountPtr<FRDGPooledBuffer> Segments;
	TRefCountPtr<FRDGPooledBuffer> GridOffsets;
	TRefCountPtr<FRDGPooledBuffer> GridItems;
	FLotsLayoutResident Layout;
	TRefCountPtr<FRDGPooledBuffer> BaseSegments;
	TRefCountPtr<FRDGPooledBuffer> BaseGridOffsets;
	TRefCountPtr<FRDGPooledBuffer> BaseGridItems;
	uint32 NumLots = 0;
	uint32 SegmentSlots = 0;
	uint32 LiveSlots = 0;
	uint32 GridCapacity = 0;
	FIntVector4 IndexRect = FIntVector4(0, 0, 0, 0);
};

// What goes up with a derive or a layout: the stretches that came or went since the last.
struct FLotsUpload
{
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
// The stretches that came or went into their slots (grown first, what they held kept), then the grid binned again from every slot.
void CSCityLots_AddUploadPasses(FRDGBuilder& GraphBuilder, FLotsGpuData& D, const FLotsUpload* Upload, FRDGBufferRef& Segments, FRDGBufferRef& Offsets, FRDGBufferRef& Items)
{
	if (!Upload || !Upload->bSegments) return;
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
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.SegmentWrite (%u)", Writes), Shader, Params, FComputeShaderUtils::GetGroupCountWrapped(int32(Writes), 64));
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
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.GridCount"), Shader, Params, FComputeShaderUtils::GetGroupCountWrapped(int32(D.LiveSlots), 64));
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
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.GridFill"), Shader, Params, FComputeShaderUtils::GetGroupCountWrapped(int32(D.LiveSlots), 64));
	}
	else AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Items), 0u);
	GraphBuilder.QueueBufferExtraction(Offsets, &D.GridOffsets);
	GraphBuilder.QueueBufferExtraction(Items, &D.GridItems);
	D.GridCapacity = Capacity;
}

// What the derive pass reads besides the rows it derives (FLotsGpu's, as a job took them).
struct FCSCityLots_Obstacles
{
	TArray<FUintVector4> Reserved;
	int32 NumReserved = 0;
	TArray<FUintVector4> Paths;
	int32 NumPaths = 0;
	TSharedPtr<FTerraceFieldGpu> Terraces;
	double TerraceStep = 75.0;
	TSharedPtr<FBuildingMapsGpu> BuildingMaps;
	double StoreyHeight = 400.0;
	FLotsTileFrame Frame;
	FLotsGpuSettings Settings;
};

// Rows to derive as a list made on the GPU (a relayout's changed rows): at most Capacity of them, their count Counts[CountAt].
struct FCSCityLots_GpuList
{
	FRDGBufferSRVRef Rows = nullptr;
	uint32 Capacity = 0;
	FRDGBufferRef Counts = nullptr;
	uint32 CountAt = 0;
};

// The derive pass over the rows Lots, or GpuList's (LotsDeriveCS): Mode as LotsBaseMode, Out the list read back (with Mode 2 none is written:
// a stand-in).
void CSCityLots_AddDerivePass(FRDGBuilder& GraphBuilder, FRDGBufferRef Segments, FRDGBufferRef Offsets, FRDGBufferRef Items, FRDGBufferRef Base, FRDGBufferRef Aux, FRDGBufferRef Derived,
	FRDGBufferRef Out, const TArray<uint32>& Lots, uint32 Mode, const FCSCityLots_Obstacles& In, const FCSCityLots_GpuList* GpuList = nullptr)
{
	const int32 Count = GpuList ? int32(GpuList->Capacity) : Lots.Num();
	if (Count == 0) return;
	const FCSCityLots_Shape Shape = CSCityLots_ShapeOf(In.Frame, In.Settings);
	if (!Out) Out = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), LotPieces * CSCityLots_PieceStride), TEXT("CSCityLots.NoOut"));
	FCSCityLotsDeriveCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsDeriveCS::FParameters>();
	Params->LotsSegments = Segments ? GraphBuilder.CreateSRV(Segments) : CSCityLots_None4(GraphBuilder, TEXT("CSCityLots.NoSegments"));
	Params->LotsInvCell = float(1.0 / LotsGridCellCm);
	Params->LotsBase = GraphBuilder.CreateSRV(Base);
	Params->LotsAux = GraphBuilder.CreateUAV(Aux);
	Params->LotsDerived = GraphBuilder.CreateUAV(Derived);
	Params->LotsOut = GraphBuilder.CreateUAV(Out);
	Params->LotsCandidates = GpuList ? GpuList->Rows : CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Lots, TEXT("CSCityLots.Candidates"), false, true).SRV;
	Params->LotsNumCandidates = uint32(Count);
	Params->LotsCountIn = GpuList ? GraphBuilder.CreateSRV(GpuList->Counts) : CSCityLots_None1(GraphBuilder, TEXT("CSCityLots.NoCount"));
	Params->LotsCountAt = GpuList ? GpuList->CountAt + 1u : 0u;
	const int32 GroupsX = FMath::Min(Count, 65535);
	Params->LotsGroupsX = uint32(GroupsX);
	Params->LotsBaseMode = Mode;
	// With no road yet, every bucket reads as empty (past the one-element buffer, a read gives 0).
	Params->LotsGridOffsets = Offsets ? GraphBuilder.CreateSRV(Offsets) : CSCityLots_None1(GraphBuilder, TEXT("CSCityLots.NoOffsets"));
	Params->LotsGridItems = Items ? GraphBuilder.CreateSRV(Items) : CSCityLots_None1(GraphBuilder, TEXT("CSCityLots.NoItems"));
	// The items the grid holds: a bucket's past them were never written (the fill drops them; the derive then counts its plot overflowed).
	Params->LotsGridCapacity = Items ? Items->Desc.NumElements : 1u;
	Params->LotsReserved = In.NumReserved > 0 ? CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, In.Reserved, TEXT("CSCityLots.Reserved"), false, true).SRV : CSCityLots_None4(GraphBuilder, TEXT("CSCityLots.NoReserved"));
	Params->LotsNumReserved = uint32(In.NumReserved);
	Params->LotsPaths = In.NumPaths > 0 ? CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, In.Paths, TEXT("CSCityLots.Paths"), false, true).SRV : CSCityLots_None4(GraphBuilder, TEXT("CSCityLots.NoPaths"));
	Params->LotsNumPaths = uint32(In.NumPaths);
	const FTerraceBinding Bound = BindTerraces(GraphBuilder, In.Terraces.Get());
	Params->LotsTerraceTable = Bound.Table;
	Params->LotsTerracePool = Bound.Pool;
	Params->LotsTerracePages = Bound.Pages;
	Params->LotsTerraceOn = In.Terraces ? 1u : 0u;
	Params->LotsTerraceStep = float(In.TerraceStep);
	Params->LotsOriginTerraceCell = Shape.OriginTerraceCell;
	Params->LotsTileFrame = Shape.TileFrame;
	Params->LotsTileFrame2 = Shape.TileFrame2;
	Params->LotsSizes = Shape.Sizes;
	Params->LotsSizes2 = Shape.Sizes2;
	const FBuildingMapsBinding Maps = BindBuildingMaps(GraphBuilder, In.BuildingMaps.Get());
	Params->LotsBuildingTable = Maps.Table;
	Params->LotsBuildingCells = Maps.Cells;
	Params->LotsBuildingBox = Maps.Box;
	Params->LotsBuildingOn = Maps.On;
	Params->LotsBuildingOriginCell = FIntPoint(FMath::RoundToInt32(In.Frame.Origin.X / 400.0), FMath::RoundToInt32(In.Frame.Origin.Y / 400.0));
	Params->LotsStoreyHeight = float(In.StoreyHeight);
	TShaderMapRef<FCSCityLotsDeriveCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.Derive (%d plots, mode %u)", Count, Mode), Shader, Params, FIntVector(GroupsX, FMath::DivideAndRoundUp(Count, GroupsX), 1));
}

// A derive on its way: run on the render thread when started, looked at with the city's GPU writes, landed on the game thread.
class FCSCityLots_Derive : public FGpuWrite
{
public:
	TSharedPtr<FLotsGpuData> Data;
	TSharedPtr<FLotsUpload> Upload;
	FCSCityLots_Obstacles Obstacles;
	TArray<int32> Lots;
	bool bBase = false;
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
		auto Registered = [&GraphBuilder](const TRefCountPtr<FRDGPooledBuffer>& Pooled, const TCHAR* Name) { return Pooled.IsValid() ? GraphBuilder.RegisterExternalBuffer(Pooled, Name) : FRDGBufferRef(nullptr); };
		const FRDGBufferRef Base = Registered(D.Base, TEXT("CSCityLots.Base"));
		const FRDGBufferRef Aux = Registered(D.Aux, TEXT("CSCityLots.Aux"));
		const FRDGBufferRef Derived = Registered(D.Derived, TEXT("CSCityLots.Derived"));
		FRDGBufferRef Segments = Registered(D.Segments, TEXT("CSCityLots.Segments"));
		FRDGBufferRef Offsets = Registered(D.GridOffsets, TEXT("CSCityLots.GridOffsets"));
		FRDGBufferRef Items = Registered(D.GridItems, TEXT("CSCityLots.GridItems"));
		CSCityLots_AddUploadPasses(GraphBuilder, D, Upload.Get(), Segments, Offsets, Items);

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
			CSCityLots_AddDerivePass(GraphBuilder, Segments, Offsets, Items, Base, Aux, Derived, Out, Candidates, bBase ? 1u : 0u, Obstacles);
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
					if (!CSCityLots_Piece(Words + (uint32(C) * LotPieces + uint32(Piece)) * Stride, Obstacles.Frame.Origin, One)) continue;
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

// The base on the GPU being laid out (FLotsGpu::LayOut): the stretches up, the layout's passes writing the base's rows (CSCityLotsLayoutGpu.h,
// the building maps read; what it reads kept), the base pass keeping each plot's columns (no pieces: the derive after it), the roads' stretches
// as they are then copied (R0), the rows by tile; each row's base tile read back. Or part of it laid out again (FLotsGpu::Relayout): the passes
// over what was kept, the rows that changed rewritten and listed, their columns kept again among R0 and the reserved plots the base had, the
// rows by tile again; the list read back. Or every row's columns kept again and the whole registry read back (FLotsGpu::Relist).
class FCSCityLots_Layout : public FGpuWrite
{
public:
	enum class EMode : uint8 { LayOut, Relayout, Relist };
	EMode Mode = EMode::LayOut;
	TSharedPtr<FLotsGpuData> Data;
	TSharedPtr<FLotsUpload> Upload;
	TSharedPtr<FLotsLayoutInputs> Inputs;
	TSharedPtr<FBuildingMapsGpu> Maps;
	FCSCityLots_Obstacles Obstacles;
	FIntVector4 Rect = FIntVector4(0, 0, 1, 1);
	// Laying out again: the boxes, room for the rows that change.
	FLotsRelayoutPass Pass;
	TFunction<void(FLotsLaidOut&&)> Landed;
	FLotsLaidOut Result;
	FRHIGPUBufferReadback* ListReadback = nullptr;
	FRHIGPUBufferReadback* StatsReadback = nullptr;
	uint32 Rows = 0;
	uint32 ListRows = 0;

	virtual ~FCSCityLots_Layout() override
	{
		if (!ListReadback && !StatsReadback) return;
		ENQUEUE_RENDER_COMMAND(CSCityLotsLayoutReadback)([ListReadback = ListReadback, StatsReadback = StatsReadback](FRHICommandListImmediate&)
		{
			delete ListReadback;
			delete StatsReadback;
		});
	}

	void Run(FRHICommandListImmediate& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsLayOut);
		FLotsGpuData& D = *Data;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityLots.LayOut"));
		auto Registered = [&GraphBuilder](const TRefCountPtr<FRDGPooledBuffer>& Pooled, const TCHAR* Name) { return Pooled.IsValid() ? GraphBuilder.RegisterExternalBuffer(Pooled, Name) : FRDGBufferRef(nullptr); };
		FRDGBufferRef Segments = Registered(D.Segments, TEXT("CSCityLots.Segments"));
		FRDGBufferRef Offsets = Registered(D.GridOffsets, TEXT("CSCityLots.GridOffsets"));
		FRDGBufferRef Items = Registered(D.GridItems, TEXT("CSCityLots.GridItems"));
		CSCityLots_AddUploadPasses(GraphBuilder, D, Upload.Get(), Segments, Offsets, Items);
		Rows = Inputs->NumAddresses;
		const uint32 Count = FMath::Max(Rows, 1u);
		if (Mode != EMode::LayOut)
		{
			// Of the base as it is: nothing when it has no rows (nothing read back).
			if (!D.Base.IsValid() || !D.Aux.IsValid() || !D.Derived.IsValid() || !D.Layout.Registry.IsValid() || Rows == 0 || D.NumLots != Rows)
			{
				GraphBuilder.Execute();
				return;
			}
			const FRDGBufferRef Base = Registered(D.Base, TEXT("CSCityLots.Base"));
			const FRDGBufferRef Aux = Registered(D.Aux, TEXT("CSCityLots.Aux"));
			const FRDGBufferRef Derived = Registered(D.Derived, TEXT("CSCityLots.Derived"));
			const FRDGBufferRef BaseSegments = Registered(D.BaseSegments, TEXT("CSCityLots.BaseSegments"));
			const FRDGBufferRef BaseOffsets = Registered(D.BaseGridOffsets, TEXT("CSCityLots.BaseGridOffsets"));
			const FRDGBufferRef BaseItems = Registered(D.BaseGridItems, TEXT("CSCityLots.BaseGridItems"));
			FRDGBufferRef Registry = nullptr;
			FRDGBufferRef List = nullptr;
			FRDGBufferRef Stats = nullptr;
			if (Mode == EMode::Relayout)
			{
				// The rows that changed rewritten in place and listed; their columns kept among R0 (a thread group a row of the list, its count the
				// layout's Changed stat).
				const FLotsLayoutBuffers Laid = AddLotsLayoutPasses(GraphBuilder, *Inputs, Base, Maps.Get(), &D.Layout, &Pass);
				FCSCityLots_GpuList Changed;
				Changed.Rows = GraphBuilder.CreateSRV(Laid.ChangedRows);
				Changed.Capacity = FMath::Max(Pass.ChangedCapacity, 1u);
				Changed.Counts = Laid.Stats;
				Changed.CountAt = uint32(ELotsLayoutStat::Changed);
				CSCityLots_AddDerivePass(GraphBuilder, BaseSegments, BaseOffsets, BaseItems, Base, Aux, Derived, nullptr, TArray<uint32>(), 2u, Obstacles, &Changed);
				Registry = Laid.Registry;
				List = Laid.Changed;
				Stats = Laid.Stats;
				ListRows = Changed.Capacity;
			}
			else
			{
				// Every row's columns kept again among R0; the registry as the relayouts left it.
				TArray<uint32> Every;
				Every.SetNumUninitialized(int32(Rows));
				for (uint32 Row = 0; Row < Rows; Row++) Every[int32(Row)] = Row;
				CSCityLots_AddDerivePass(GraphBuilder, BaseSegments, BaseOffsets, BaseItems, Base, Aux, Derived, nullptr, Every, 2u, Obstacles);
				Registry = GraphBuilder.RegisterExternalBuffer(D.Layout.Registry, TEXT("CSCityLotsLayout.Registry"));
				List = Registry;
				ListRows = Rows;
			}
			const FLotsOrderBuffers Ordered = AddLotsOrderPasses(GraphBuilder, Registry, Rows, D.IndexRect);
			GraphBuilder.QueueBufferExtraction(Ordered.Order, &D.Order);
			GraphBuilder.QueueBufferExtraction(Ordered.TileIndex, &D.TileIndex);
			ListReadback = new FRHIGPUBufferReadback(TEXT("CSCityLots.LayoutListReadback"));
			AddEnqueueCopyPass(GraphBuilder, ListReadback, List, ListRows * sizeof(FUintVector4));
			if (Stats)
			{
				StatsReadback = new FRHIGPUBufferReadback(TEXT("CSCityLots.LayoutStatsReadback"));
				AddEnqueueCopyPass(GraphBuilder, StatsReadback, Stats, uint32(ELotsLayoutStat::Num) * sizeof(uint32));
			}
			GraphBuilder.Execute();
			return;
		}

		// The rows: the candidates' addresses, each its plot's or none; their columns, their pieces (none yet). What the layout reads is kept.
		FRDGBufferDesc BaseDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Count * CSCityLots_BaseStride);
		BaseDesc.Usage |= EBufferUsageFlags::SourceCopy;
		const FRDGBufferRef Base = GraphBuilder.CreateBuffer(BaseDesc, TEXT("CSCityLots.Base"));
		D.Layout = FLotsLayoutResident();
		const FLotsLayoutBuffers Laid = AddLotsLayoutPasses(GraphBuilder, *Inputs, Base, Maps.Get(), &D.Layout);
		const FRDGBufferRef Aux = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Count * CSCityLots_AuxStride), TEXT("CSCityLots.Aux"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Aux), 0u);
		const FRDGBufferRef Derived = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Count * LotPieces * CSCityLots_PieceStride), TEXT("CSCityLots.Derived"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Derived), 0u);
		if (Rows > 0)
		{
			TArray<uint32> Every;
			Every.SetNumUninitialized(int32(Rows));
			for (uint32 Row = 0; Row < Rows; Row++) Every[int32(Row)] = Row;
			CSCityLots_AddDerivePass(GraphBuilder, Segments, Offsets, Items, Base, Aux, Derived, nullptr, Every, 2u, Obstacles);
		}
		// R0: the roads' stretches and their grid as they are now, what the rows laid out again later keep their columns among.
		D.BaseSegments.SafeRelease();
		D.BaseGridOffsets.SafeRelease();
		D.BaseGridItems.SafeRelease();
		auto KeepCopy = [&GraphBuilder](FRDGBufferRef From, TRefCountPtr<FRDGPooledBuffer>& To)
		{
			if (!From) return;
			const FRDGBufferRef Copy = GraphBuilder.CreateBuffer(From->Desc, TEXT("CSCityLots.R0"));
			AddCopyBufferPass(GraphBuilder, Copy, From);
			GraphBuilder.QueueBufferExtraction(Copy, &To);
		};
		KeepCopy(Segments, D.BaseSegments);
		KeepCopy(Offsets, D.BaseGridOffsets);
		KeepCopy(Items, D.BaseGridItems);
		const FLotsOrderBuffers Ordered = AddLotsOrderPasses(GraphBuilder, Laid.Registry, Rows, Rect);
		GraphBuilder.QueueBufferExtraction(Base, &D.Base);
		GraphBuilder.QueueBufferExtraction(Aux, &D.Aux);
		GraphBuilder.QueueBufferExtraction(Derived, &D.Derived);
		GraphBuilder.QueueBufferExtraction(Ordered.Order, &D.Order);
		GraphBuilder.QueueBufferExtraction(Ordered.TileIndex, &D.TileIndex);
		D.NumLots = Rows;
		D.IndexRect = LotsIndexRectOf(Rect);
		ListRows = Count;
		ListReadback = new FRHIGPUBufferReadback(TEXT("CSCityLots.RegistryReadback"));
		AddEnqueueCopyPass(GraphBuilder, ListReadback, Laid.Registry, Count * sizeof(FUintVector4));
		StatsReadback = new FRHIGPUBufferReadback(TEXT("CSCityLots.LayoutStatsReadback"));
		AddEnqueueCopyPass(GraphBuilder, StatsReadback, Laid.Stats, uint32(ELotsLayoutStat::Num) * sizeof(uint32));
		GraphBuilder.Execute();
	}

	virtual void Look(FRHICommandListImmediate& RHICmdList) override
	{
		if (State.load(std::memory_order_relaxed) != 0) return;
		// Nothing was asked of the GPU: it lands with nothing read.
		if (!ListReadback)
		{
			Result.bRead = false;
			State.store(1, std::memory_order_release);
			return;
		}
		if (!ListReadback->IsReady() || (StatsReadback && !StatsReadback->IsReady())) return;
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsLayoutLook);
		if (StatsReadback)
		{
			if (const uint32* Counts = static_cast<const uint32*>(StatsReadback->Lock(uint32(ELotsLayoutStat::Num) * sizeof(uint32))))
			{
				for (int32 I = 0; I < int32(ELotsLayoutStat::Num); I++) Result.Stats.Counts[I] = Counts[I];
				StatsReadback->Unlock();
			}
			if (Mode == EMode::LayOut && Inputs) Result.Stats.Counts[uint8(ELotsLayoutStat::Cut)] += Inputs->Cut;
		}
		Result.bPartial = Mode == EMode::Relayout;
		if (const FUintVector4* List = static_cast<const FUintVector4*>(ListReadback->Lock(ListRows * sizeof(FUintVector4))))
		{
			if (Result.bPartial)
			{
				// The rows that changed: (row, has a plot, its base tile), in no order.
				const uint32 Changed = Result.Stats.Get(ELotsLayoutStat::Changed);
				Result.bOverflow = Changed > ListRows;
				for (uint32 I = 0; I < FMath::Min(Changed, ListRows); I++)
				{
					const FUintVector4& Entry = List[I];
					if (Entry.Y != 0u) Result.Rows.Add(TPair<int32, FIntPoint>(int32(Entry.X), FIntPoint(int32(Entry.Z), int32(Entry.W))));
					else Result.Gone.Add(int32(Entry.X));
				}
			}
			else for (uint32 Row = 0; Row < Rows; Row++) if (List[Row].X != 0u) Result.Rows.Add(TPair<int32, FIntPoint>(int32(Row), FIntPoint(int32(List[Row].Y), int32(List[Row].Z))));
			ListReadback->Unlock();
			Result.bRead = true;
		}
		State.store(1, std::memory_order_release);
	}

	virtual void Land() override
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsLayoutLand);
		if (Landed) Landed(MoveTemp(Result));
	}
};
}

FLotsGpu::FLotsGpu(const FLotsTileFrame& InFrame, const FLotsGpuSettings& InSettings)
	: Frame(InFrame), Settings(InSettings), Data(MakeShared<FLotsGpuData>()), InFlight(MakeShared<FFacadeGpu>()), Serial(++LastSerial)
{
	if (Frame.Radius > LotsMaxRadius) UE_LOG(LogCSRoadNet, Warning, TEXT("CSCity lots: pieces can land %d tiles from their base tile, the tiles' fingerprints look %d round (LotsMaxRadius)"), Frame.Radius, LotsMaxRadius);
}

FLotsGpu::~FLotsGpu() = default;

FLotsUpload& FLotsGpu::Next()
{
	if (!Pending) Pending = MakeShared<FLotsUpload>();
	return *Pending;
}

void FLotsGpu::LayOut(const TSharedRef<FLotsLayoutInputs>& Inputs, const FIntRect& TileRect, const TSharedPtr<FBuildingMapsGpu>& Maps, TFunction<void(FLotsLaidOut&&)> Landed)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsLayOut);
	Rows = int32(Inputs->NumAddresses);
	NumLots = 0;
	ByTile.Reset();
	RowTiles.Init(FIntPoint(MIN_int32, MIN_int32), Rows);
	BaseBounds = FBox2D(ForceInit);
	bLanded = false;
	LayoutInputs = Inputs;
	const FIntVector4 Asked(TileRect.Min.X, TileRect.Min.Y, TileRect.Max.X - TileRect.Min.X + 1, TileRect.Max.Y - TileRect.Min.Y + 1);
	IndexRect = LotsIndexRectOf(Asked);
	if (IndexRect.Z < Asked.Z || IndexRect.W < Asked.W)
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("CSCity lots: the base's %d x %d tiles listed as %d x %d (LotsMaxIndexSide): the rows past them by the edge's tiles"), Asked.Z, Asked.W,
			IndexRect.Z, IndexRect.W);
	}
	// The reserved plots as the base pass keeps the columns among them, then and whenever part of it is laid out again.
	BaseReserved = ReservedRows;
	NumBaseReserved = NumReserved;
	const TSharedRef<FCSCityLots_Layout> Job = MakeShared<FCSCityLots_Layout>();
	Job->Gpu = InFlight;
	Job->Data = Data;
	Job->Upload = MoveTemp(Pending);
	Pending.Reset();
	Job->Inputs = Inputs;
	Job->Maps = Maps;
	// The base pass keeps each plot's columns among the roads and the streets' reserved plots, as the derives after it take them.
	Job->Obstacles.Reserved = BaseReserved;
	Job->Obstacles.NumReserved = NumBaseReserved;
	Job->Obstacles.Frame = Frame;
	Job->Obstacles.Settings = Settings;
	Job->Rect = IndexRect;
	Job->Result.BaseSerial = Serial;
	Job->Landed = MoveTemp(Landed);
	ENQUEUE_RENDER_COMMAND(CSCityLotsLayOut)([Job](FRHICommandListImmediate& RHICmdList) { Job->Run(RHICmdList); });
	AddGpuWrite(Job);
}

int32 FLotsGpu::RelayoutBound(TConstArrayView<FBox2D> WorldBoxes) const
{
	if (!LayoutInputs || Rows == 0) return 0;
	const FLotsLayoutInputs& In = *LayoutInputs;
	// A side a box reaches (within a side reach of its anchor's box) has its candidates made again; one of another anchor changes only when one
	// of those is in its way or it in theirs: its anchor's box within two candidates' reach and a Gap of the first's, each candidate within a
	// side reach of its anchor's box.
	const double Grow = 3.0 * double(In.SideReach);
	int64 Bound = 0;
	for (int32 Anchor = 0; Anchor < In.AnchorBoxes.Num() && Anchor * 4 + 3 < In.Anchors.Num(); Anchor++)
	{
		const FBox2D Reach = In.AnchorBoxes[Anchor].ExpandBy(Grow);
		for (const FBox2D& Box : WorldBoxes)
		{
			if (!Box.bIsValid || !Reach.Intersect(FBox2D(Box.Min - In.Origin, Box.Max - In.Origin))) continue;
			Bound += 2 * int64(In.Anchors[Anchor * 4 + 3].W);
			break;
		}
	}
	return int32(FMath::Min<int64>(Bound, Rows));
}

bool FLotsGpu::Relayout(TConstArrayView<FBox2D> WorldBoxes, const TSharedPtr<FBuildingMapsGpu>& Maps, TFunction<void(FLotsLaidOut&&)> Landed)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsRelayout);
	if (!bLanded || !LayoutInputs || Rows == 0) return false;
	// The boxes, as one round them all past the most a pass takes; relative to the origin.
	TArray<FBox2D> Used;
	FBox2D All(ForceInit);
	for (const FBox2D& Box : WorldBoxes)
	{
		if (!Box.bIsValid) continue;
		All += Box;
		Used.Add(Box);
	}
	if (Used.Num() == 0) return false;
	if (Used.Num() > 64) Used = { All };
	TArray<FVector4f> Boxes;
	for (const FBox2D& Box : Used) Boxes.Add(FVector4f(float(Box.Min.X - Frame.Origin.X), float(Box.Min.Y - Frame.Origin.Y), float(Box.Max.X - Frame.Origin.X), float(Box.Max.Y - Frame.Origin.Y)));
	const TSharedRef<FCSCityLots_Layout> Job = MakeShared<FCSCityLots_Layout>();
	Job->Mode = FCSCityLots_Layout::EMode::Relayout;
	Job->Gpu = InFlight;
	Job->Data = Data;
	Job->Upload = MoveTemp(Pending);
	Pending.Reset();
	Job->Inputs = LayoutInputs;
	Job->Maps = Maps;
	Job->Obstacles.Reserved = BaseReserved;
	Job->Obstacles.NumReserved = NumBaseReserved;
	Job->Obstacles.Frame = Frame;
	Job->Obstacles.Settings = Settings;
	Job->Pass.Boxes = MoveTemp(Boxes);
	Job->Pass.ChangedCapacity = uint32(FMath::Max(RelayoutBound(Used), 1));
	Job->Result.BaseSerial = Serial;
	Job->Landed = MoveTemp(Landed);
	ENQUEUE_RENDER_COMMAND(CSCityLotsRelayout)([Job](FRHICommandListImmediate& RHICmdList) { Job->Run(RHICmdList); });
	AddGpuWrite(Job);
	return true;
}

void FLotsGpu::Relist(TFunction<void(FLotsLaidOut&&)> Landed)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsRelist);
	const TSharedRef<FCSCityLots_Layout> Job = MakeShared<FCSCityLots_Layout>();
	Job->Mode = FCSCityLots_Layout::EMode::Relist;
	Job->Gpu = InFlight;
	Job->Data = Data;
	Job->Upload = MoveTemp(Pending);
	Pending.Reset();
	Job->Inputs = LayoutInputs.IsValid() ? LayoutInputs : TSharedPtr<FLotsLayoutInputs>(MakeShared<FLotsLayoutInputs>());
	Job->Obstacles.Reserved = BaseReserved;
	Job->Obstacles.NumReserved = NumBaseReserved;
	Job->Obstacles.Frame = Frame;
	Job->Obstacles.Settings = Settings;
	Job->Result.BaseSerial = Serial;
	Job->Landed = MoveTemp(Landed);
	ENQUEUE_RENDER_COMMAND(CSCityLotsRelist)([Job](FRHICommandListImmediate& RHICmdList) { Job->Run(RHICmdList); });
	AddGpuWrite(Job);
}

void FLotsGpu::GrowBaseBounds(const FIntPoint& Tile)
{
	// The tile grown by as far as a piece can land from it, in the world: the tile frame turned back (Local = L0 + Lx x + Ly y).
	const double Det = Frame.Lx.X * Frame.Ly.Y - Frame.Ly.X * Frame.Lx.Y;
	if (FMath::Abs(Det) < UE_SMALL_NUMBER) return;
	auto World = [this, Det](double LocalX, double LocalY)
	{
		const double DX = LocalX - Frame.L0.X;
		const double DY = LocalY - Frame.L0.Y;
		return Frame.Origin + FVector2D((DX * Frame.Ly.Y - DY * Frame.Ly.X) / Det, (DY * Frame.Lx.X - DX * Frame.Lx.Y) / Det);
	};
	const int32 Radius = FMath::Max(Frame.Radius, 1);
	// A tile (x, y) holds local x in [x, x + 1) tiles and local y in (-(y + 1), -y] tiles (ACSRoadNetworkActor's TileOf).
	const double X0 = (Tile.X - Radius) * Frame.TileCm;
	const double X1 = (Tile.X + 1 + Radius) * Frame.TileCm;
	const double Y0 = -(Tile.Y + 1 + Radius) * Frame.TileCm;
	const double Y1 = -(Tile.Y - Radius) * Frame.TileCm;
	for (const FVector2D& Corner : { World(X0, Y0), World(X1, Y0), World(X1, Y1), World(X0, Y1) }) BaseBounds += Corner;
}

bool FLotsGpu::LandLayout(const FLotsLaidOut& Result)
{
	if (Result.BaseSerial != Serial) return false;
	if (Result.bPartial)
	{
		// Part of it laid out again: the rows that changed out of their base tiles, into their new ones (the box round them only grows).
		if (!Result.bRead || Result.bOverflow) return false;
		auto TakeOut = [this](int32 Row)
		{
			if (!RowTiles.IsValidIndex(Row) || RowTiles[Row].X == MIN_int32) return;
			if (TArray<int32>* There = ByTile.Find(RowTiles[Row]))
			{
				There->Remove(Row);
				if (There->Num() == 0) ByTile.Remove(RowTiles[Row]);
			}
			RowTiles[Row] = FIntPoint(MIN_int32, MIN_int32);
			NumLots--;
		};
		for (const int32 Row : Result.Gone) TakeOut(Row);
		for (const TPair<int32, FIntPoint>& Row : Result.Rows)
		{
			if (!RowTiles.IsValidIndex(Row.Key)) continue;
			TakeOut(Row.Key);
			RowTiles[Row.Key] = Row.Value;
			ByTile.FindOrAdd(Row.Value).Add(Row.Key);
			NumLots++;
			GrowBaseBounds(Row.Value);
		}
		return true;
	}
	// Not read back: what was held stays (a new base's: none, LayOut let it go).
	if (!Result.bRead) return false;
	ByTile.Reset();
	NumLots = 0;
	RowTiles.Init(FIntPoint(MIN_int32, MIN_int32), Rows);
	BaseBounds = FBox2D(ForceInit);
	bLanded = true;
	for (const TPair<int32, FIntPoint>& Row : Result.Rows)
	{
		if (!RowTiles.IsValidIndex(Row.Key)) continue;
		ByTile.FindOrAdd(Row.Value).Add(Row.Key);
		RowTiles[Row.Key] = Row.Value;
		NumLots++;
	}
	for (const TPair<FIntPoint, TArray<int32>>& Pair : ByTile) GrowBaseBounds(Pair.Key);
	return true;
}

bool FLotsGpu::BaseTileOf(int32 Row, FIntPoint& Out) const
{
	if (!RowTiles.IsValidIndex(Row) || RowTiles[Row].X == MIN_int32) return false;
	Out = RowTiles[Row];
	return true;
}

void FLotsGpu::BaseLotsIn(const FIntPoint& Tile, TArray<int32>& Out) const
{
	if (const TArray<int32>* Here = ByTile.Find(Tile)) Out.Append(*Here);
}

void FLotsGpu::BaseTiles(TArray<FIntPoint>& Out) const
{
	ByTile.GetKeys(Out);
}

TArray<int32> FLotsGpu::BaseLots() const
{
	TArray<int32> Out;
	Out.Reserve(NumLots);
	for (const TPair<FIntPoint, TArray<int32>>& Pair : ByTile) Out.Append(Pair.Value);
	Out.Sort();
	return Out;
}

FLotsCurrentSet FLotsGpu::CurrentSet() const
{
	FLotsCurrentSet Set;
	Set.Origin = Frame.Origin;
	Set.Data = Data;
	return Set;
}

bool FLotsCurrentSet::Get(TRefCountPtr<FRDGPooledBuffer>& OutDerived, uint32& OutRows) const
{
	if (!Data || !Data->Derived.IsValid() || Data->NumLots == 0) return false;
	OutDerived = Data->Derived;
	OutRows = Data->NumLots;
	return true;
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

void FLotsGpu::SetReserved(TConstArrayView<FPolygon> Plots, TConstArrayView<ELotsReserved> Kinds)
{
	ReservedRows.Reset();
	NumReserved = 0;
	// Kept half a Gap from (LayoutLots' ReservedGap); past eight corners, the smallest box round it. Each of its kind (a street's where none
	// is given).
	FVector2D Min;
	FVector2D Max;
	for (int32 I = 0; I < Plots.Num(); I++)
	{
		const ELotsReserved Kind = Kinds.IsValidIndex(I) ? Kinds[I] : ELotsReserved::Street;
		if (PackPolygonRows(Plots[I], Settings.Gap * 0.5, Frame.Origin, ReservedRows, Min, Max, uint32(Kind))) NumReserved++;
	}
}

void FLotsGpu::SetPaths(TConstArrayView<FGroundPath> Paths)
{
	PathRows.Reset();
	NumPaths = 0;
	if (Paths.Num() > LotsMaxPaths) UE_LOG(LogCSRoadNet, Warning, TEXT("CSCity lots: %d ground paths, the plots kept off the first %d (LotsMaxPaths)"), Paths.Num(), LotsMaxPaths);
	for (const FGroundPath& Path : Paths.Left(LotsMaxPaths))
	{
		const FVector2D A = Path.A - Frame.Origin;
		const FVector2D B = Path.B - Frame.Origin;
		PathRows.Add(CSCityLots_Row(A.X, A.Y, B.X, B.Y));
		PathRows.Add(CSCityLots_Row(Path.HalfWidth, 0.0, 0.0, 0.0));
		NumPaths++;
	}
}

void FLotsGpu::Derive(TArray<int32>&& Lots, bool bBase, const TSharedPtr<FTerraceFieldGpu>& Terraces, double TerraceStep, const TSharedPtr<FBuildingMapsGpu>& BuildingMaps,
	double StoreyHeight, TFunction<void(FLotsDerived&&)> Landed)
{
	const TSharedRef<FCSCityLots_Derive> Job = MakeShared<FCSCityLots_Derive>();
	Job->Gpu = InFlight;
	Job->Data = Data;
	Job->Upload = MoveTemp(Pending);
	Pending.Reset();
	FCSCityLots_Obstacles& Obstacles = Job->Obstacles;
	Obstacles.Reserved = ReservedRows;
	Obstacles.NumReserved = NumReserved;
	Obstacles.Paths = PathRows;
	Obstacles.NumPaths = NumPaths;
	Obstacles.Terraces = Terraces;
	Obstacles.TerraceStep = TerraceStep;
	Obstacles.BuildingMaps = BuildingMaps;
	Obstacles.StoreyHeight = FMath::Max(StoreyHeight, 1.0);
	Obstacles.Frame = Frame;
	Obstacles.Settings = Settings;
	Job->bBase = bBase;
	Job->Result.BaseSerial = Serial;
	const bool bRead = Lots.Num() > 0 && Rows > 0;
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
	// The rows with a plot, by id (a row is a candidate's address: their order says nothing).
	TArray<FLot> Out;
	const int32 Stride = int32(CSCityLots_BaseStride) * 4;
	for (int32 Row = 0; Row + Stride <= Words.Num(); Row += Stride)
	{
		FLot Lot;
		if (LotFromBaseRow(Words.GetData() + Row, Frame.Origin, Lot)) Out.Add(MoveTemp(Lot));
	}
	Out.Sort([](const FLot& A, const FLot& B) { return A.Id < B.Id; });
	return Out;
}

void AddLotsPrintPass(FRDGBuilder& GraphBuilder, const FLotsPrintInputs& In, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers)
{
	const int32 Count = Candidates.Num();
	if (Count == 0 || !In.Data) return;
	const FLotsGpuData& D = *In.Data;
	FCSCityLotsTilePrintCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsTilePrintCS::FParameters>();
	Params->LotsPrintCandidates = Buffers.Candidates;
	const bool bLots = D.Derived.IsValid() && D.Order.IsValid() && D.TileIndex.IsValid() && D.NumLots > 0;
	Params->LotsDerivedIn = bLots ? GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(D.Derived, TEXT("CSCityLots.Derived"))) : CSCityLots_None4(GraphBuilder, TEXT("CSCityLots.NoDerived"));
	Params->LotsOrder = bLots ? GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(D.Order, TEXT("CSCityLots.Order"))) : CSCityLots_None1(GraphBuilder, TEXT("CSCityLots.NoOrder"));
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
