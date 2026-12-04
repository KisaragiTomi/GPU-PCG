#include "CSCityLotsInterior.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityLayout.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "Hash/xxhash.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "ShaderParameterStruct.h"

// The passes of CSCityLotsInterior.usf (CSCityLotsInterior.h), each its own INTERIOR_PASS.
class FCSCityInteriorWaveCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityInteriorWaveCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityInteriorWaveCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, InteriorTable)
		SHADER_PARAMETER(uint32, InteriorNumPieces)
		SHADER_PARAMETER(FVector4f, InteriorWaveFrame)
		SHADER_PARAMETER(FVector4f, InteriorWaveShape)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, InteriorPointsRW)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("INTERIOR_PASS"), 0);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityInteriorWaveCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotsInterior.usf", "InteriorWaveCS", SF_Compute);

class FCSCityInteriorPieceCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityInteriorPieceCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityInteriorPieceCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, InteriorTable)
		SHADER_PARAMETER(uint32, InteriorNumPieces)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, InteriorPointsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, InteriorAnchorsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, InteriorSegmentsRW)
		SHADER_PARAMETER(uint32, InteriorGroupsX)
		SHADER_PARAMETER(uint32, InteriorRoom)
		SHADER_PARAMETER(uint32, InteriorTerrainOn)
		SHADER_PARAMETER(FVector4f, InteriorAnchor)
		SHADER_PARAMETER(float, InteriorGap)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutTerrainPlayable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutTerrainWorld)
		SHADER_PARAMETER(FVector4f, LayoutTerrainPlayableOffsetSize)
		SHADER_PARAMETER(FVector4f, LayoutTerrainWorldOffsetSize)
		SHADER_PARAMETER(FIntVector4, LayoutTerrainDims)
		SHADER_PARAMETER(FVector2f, LayoutTerrainHeightScaleOffset)
		SHADER_PARAMETER(FVector4f, LayoutToUnity)
		SHADER_PARAMETER(FVector4f, LayoutToUnity2)
		SHADER_PARAMETER(FVector4f, LayoutWorldZ)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("INTERIOR_PASS"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityInteriorPieceCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotsInterior.usf", "InteriorPieceCS", SF_Compute);

namespace CSCity
{
namespace
{
// splitmix64.
uint64 CSCityLotsInterior_Mix(uint64 X)
{
	X += 0x9E3779B97F4A7C15ull;
	X = (X ^ (X >> 30)) * 0xBF58476D1CE4E5B9ull;
	X = (X ^ (X >> 27)) * 0x94D049BB133111EBull;
	return X ^ (X >> 31);
}

FIntPoint CSCityLotsInterior_CellOf(const FVector2D& Point)
{
	return FIntPoint(FMath::FloorToInt32(Point.X / InteriorRegionCellCm), FMath::FloorToInt32(Point.Y / InteriorRegionCellCm));
}

// A region over the cells of a box (relative to the origin), none set yet.
FInteriorRegion CSCityLotsInterior_Empty(const FBox2D& Box)
{
	FInteriorRegion Region;
	if (!Box.bIsValid) return Region;
	Region.First = CSCityLotsInterior_CellOf(Box.Min);
	Region.Size = CSCityLotsInterior_CellOf(Box.Max) - Region.First + FIntPoint(1, 1);
	// A region past 8 k cells each way (512 km) is none: no network is that wide.
	if (Region.Size.X > 8192 || Region.Size.Y > 8192)
	{
		Region = FInteriorRegion();
		return Region;
	}
	Region.Bits.SetNumZeroed((Region.Size.X * Region.Size.Y + 31) / 32);
	return Region;
}
}

bool FInteriorRegion::Contains(const FIntPoint& Cell) const
{
	const FIntPoint Local = Cell - First;
	if (Local.X < 0 || Local.Y < 0 || Local.X >= Size.X || Local.Y >= Size.Y) return false;
	const int32 Index = Local.Y * Size.X + Local.X;
	return ((Bits[Index >> 5] >> (Index & 31)) & 1u) != 0u;
}

void FInteriorRegion::Set(const FIntPoint& Cell)
{
	const FIntPoint Local = Cell - First;
	if (Local.X < 0 || Local.Y < 0 || Local.X >= Size.X || Local.Y >= Size.Y) return;
	const int32 Index = Local.Y * Size.X + Local.X;
	Bits[Index >> 5] |= 1u << (Index & 31);
}

bool FInteriorRegion::Meets(const FBox2D& Box) const
{
	if (!Box.bIsValid || IsEmpty()) return false;
	const FIntPoint Min = CSCityLotsInterior_CellOf(Box.Min).ComponentMax(First);
	const FIntPoint Max = CSCityLotsInterior_CellOf(Box.Max).ComponentMin(First + Size - FIntPoint(1, 1));
	for (int32 Y = Min.Y; Y <= Max.Y; Y++) for (int32 X = Min.X; X <= Max.X; X++) if (Contains(FIntPoint(X, Y))) return true;
	return false;
}

FBox2D FInteriorRegion::Bounds() const
{
	if (IsEmpty()) return FBox2D(ForceInit);
	return FBox2D(FVector2D(First) * InteriorRegionCellCm, FVector2D(First + Size) * InteriorRegionCellCm);
}

FInteriorRegion InteriorRegionAround(TConstArrayView<FRoadLine> Lines, const FVector2D& Origin, double Reach)
{
	FBox2D Box(ForceInit);
	for (const FRoadLine& Line : Lines) for (const FVector& Point : Line.Points) Box += FVector2D(Point) - Origin;
	// Every cell whose square meets a square Reach about a point of a line: marked round points a half cell apart along each line (its ends
	// too), a quarter cell more each way (every point of the line lies within a quarter cell of one of them).
	const double Step = 0.5 * InteriorRegionCellCm;
	const double Marked = Reach + 0.5 * Step;
	FInteriorRegion Region = CSCityLotsInterior_Empty(Box.bIsValid ? Box.ExpandBy(Marked) : Box);
	if (Region.IsEmpty()) return Region;
	auto Mark = [&Region, Marked](const FVector2D& Point)
	{
		const FIntPoint Min = CSCityLotsInterior_CellOf(Point - FVector2D(Marked));
		const FIntPoint Max = CSCityLotsInterior_CellOf(Point + FVector2D(Marked));
		for (int32 Y = Min.Y; Y <= Max.Y; Y++) for (int32 X = Min.X; X <= Max.X; X++) Region.Set(FIntPoint(X, Y));
	};
	for (const FRoadLine& Line : Lines)
	{
		if (Line.Points.Num() == 0) continue;
		// Along the line, a point every Step of its length.
		FVector2D Last = FVector2D(Line.Points[0]) - Origin;
		Mark(Last);
		double Since = 0.0;
		for (int32 I = 1; I < Line.Points.Num(); I++)
		{
			const FVector2D A = FVector2D(Line.Points[I - 1]) - Origin;
			const FVector2D B = FVector2D(Line.Points[I]) - Origin;
			const double Length = FVector2D::Distance(A, B);
			// A segment longer than a step: marked a step apart along it (4096 steps at most: no road segment is 130 km).
			const int32 Steps = FMath::Clamp(FMath::FloorToInt32((Since + Length) / Step), 0, 4096);
			for (int32 S = 1; S <= Steps; S++) Mark(FMath::Lerp(A, B, FMath::Clamp((double(S) * Step - Since) / FMath::Max(Length, UE_DOUBLE_SMALL_NUMBER), 0.0, 1.0)));
			Since = Steps > 0 ? FMath::Max(Since + Length - double(Steps) * Step, 0.0) : Since + Length;
			Last = B;
		}
		Mark(Last);
	}
	return Region;
}

FInteriorRegion InteriorRegionOver(const FBox2D& Box)
{
	FInteriorRegion Region = CSCityLotsInterior_Empty(Box);
	for (uint32& Word : Region.Bits) Word = 0xFFFFFFFFu;
	return Region;
}

FWaveInteriorField::FWaveInteriorField(double AngleDegrees, double InWave, double InWavelength, double InSpacing, int32 Seed)
{
	const double Radians = FMath::DegreesToRadians(AngleDegrees);
	Along = FVector2D(FMath::Cos(Radians), FMath::Sin(Radians));
	Across = FVector2D(-Along.Y, Along.X);
	Spacing = FMath::Max(InSpacing, 100.0);
	Wave = FMath::Max(InWave, 0.0);
	Wavelength = FMath::Max(InWavelength, 100.0);
	const uint64 Drawn = CSCityLotsInterior_Mix(uint64(uint32(Seed)) ^ 0x57A7E5EEDull);
	Phase = double(Drawn >> 11) * (UE_DOUBLE_TWO_PI / 9007199254740992.0);
	const double Values[] = { AngleDegrees, Wave, Wavelength, Spacing, double(Seed), 1.0 };
	Hash = FXxHash64::HashBuffer(Values, sizeof(Values)).Hash;
}

double FWaveInteriorField::MaxStep() const
{
	// A step along the main direction, the line swinging across it as steeply as the wave turns it (and never more than the wave's whole swing),
	// a centimetre more for the floats' rounding.
	const double Slope = Wave * UE_DOUBLE_TWO_PI / Wavelength;
	const double Swing = FMath::Min(InteriorStepCm * Slope, 2.0 * Wave);
	return FMath::Sqrt(InteriorStepCm * InteriorStepCm + Swing * Swing) + 1.0;
}

void FWaveInteriorField::ListPieces(const FInteriorRegion& Region, double Reach, TArray<FInteriorPiece>& Out) const
{
	Out.Reset();
	const FBox2D Bounds = Region.Bounds();
	if (!Bounds.bIsValid) return;
	const FBox2D Grown = Bounds.ExpandBy(Reach);
	// The region's box in the field's frame: t along, s across.
	double T0 = TNumericLimits<double>::Max();
	double T1 = TNumericLimits<double>::Lowest();
	double S0 = T0;
	double S1 = T1;
	for (const FVector2D& Corner : { Grown.Min, FVector2D(Grown.Max.X, Grown.Min.Y), Grown.Max, FVector2D(Grown.Min.X, Grown.Max.Y) })
	{
		const double T = Corner.Dot(Along);
		const double S = Corner.Dot(Across);
		T0 = FMath::Min(T0, T);
		T1 = FMath::Max(T1, T);
		S0 = FMath::Min(S0, S);
		S1 = FMath::Max(S1, S);
	}
	// The lines whose band (their offset Wave either way) meets it, and along each the pieces over it.
	const int64 FirstLine = FMath::FloorToInt64((S0 - Wave) / Spacing - 0.5);
	const int64 LastLine = FMath::CeilToInt64((S1 + Wave) / Spacing - 0.5);
	const int64 FirstPiece = FMath::FloorToInt64(T0 / InteriorPieceCm);
	const int64 LastPiece = FMath::FloorToInt64(T1 / InteriorPieceCm);
	// No region that wide (CSCityLotsInterior_Empty keeps it under 512 km): a guard on the loop below.
	if ((LastLine - FirstLine + 1) * (LastPiece - FirstPiece + 1) > (int64(1) << 24)) return;
	for (int64 Line = FirstLine; Line <= LastLine; Line++)
	{
		const double S = (double(Line) + 0.5) * Spacing;
		const uint64 Group = CSCityLotsInterior_Mix(Hash ^ (uint64(uint32(int32(Line))) * 0xD1B54A32D192ED03ull));
		for (int64 Index = FirstPiece; Index <= LastPiece; Index++)
		{
			const double TA = double(Index) * InteriorPieceCm;
			const double TB = TA + InteriorPieceCm;
			// The parallelogram round the piece's points (its line's offset Wave either way), its plots Reach either side of it.
			FBox2D Box(ForceInit);
			for (const double T : { TA, TB }) for (const double Off : { S - Wave, S + Wave }) Box += Along * T + Across * Off;
			Box = Box.ExpandBy(Reach);
			if (!Region.Meets(Box)) continue;
			FInteriorPiece& Piece = Out.AddDefaulted_GetRef();
			Piece.Line = int32(Line);
			Piece.Index = int32(Index);
			Piece.Group = Group;
			Piece.Id = CSCityLotsInterior_Mix(Group ^ (uint64(uint32(int32(Index))) * 0x9E3779B97F4A7C15ull) ^ 0x1D);
			Piece.Box = Box;
		}
	}
}

void FWaveInteriorField::AddPointsPass(FRDGBuilder& GraphBuilder, FRDGBufferSRVRef Table, uint32 NumPieces, FRDGBufferUAVRef Points) const
{
	FCSCityInteriorWaveCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityInteriorWaveCS::FParameters>();
	Params->InteriorTable = Table;
	Params->InteriorNumPieces = NumPieces;
	Params->InteriorWaveFrame = FVector4f(float(Along.X), float(Along.Y), float(Spacing), float(InteriorStepCm));
	Params->InteriorWaveShape = FVector4f(float(Wave), float(UE_DOUBLE_TWO_PI / Wavelength), float(Phase), 0.0f);
	Params->InteriorPointsRW = Points;
	TShaderMapRef<FCSCityInteriorWaveCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsInterior.Wave (%u pieces)", NumPieces), Shader, Params,
		FComputeShaderUtils::GetGroupCountWrapped(int32(NumPieces) * InteriorPiecePoints, 64));
}

void AddInteriorAnchorPasses(FRDGBuilder& GraphBuilder, const FInteriorLayout& Interior, const FInteriorTerrainParams& Terrain, FRDGBufferRef Anchors, FRDGBufferRef Points,
	FRDGBufferRef Segments)
{
	const uint32 NumPieces = uint32(Interior.NumPieces);
	if (NumPieces == 0 || !Interior.Field)
	{
		for (const FRDGBufferRef Buffer : { Anchors, Points, Segments }) AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Buffer), 0u);
		return;
	}
	const FRDGBufferSRVRef Table = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Interior.Table, TEXT("CSCityLotsInterior.Table"), false, true).SRV;
	Interior.Field->AddPointsPass(GraphBuilder, Table, NumPieces, GraphBuilder.CreateUAV(Points));
	FCSCityInteriorPieceCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityInteriorPieceCS::FParameters>();
	Params->InteriorTable = Table;
	Params->InteriorNumPieces = NumPieces;
	Params->InteriorPointsRW = GraphBuilder.CreateUAV(Points);
	Params->InteriorAnchorsRW = GraphBuilder.CreateUAV(Anchors);
	Params->InteriorSegmentsRW = GraphBuilder.CreateUAV(Segments);
	const uint32 GroupsX = FMath::Min(NumPieces, 65535u);
	Params->InteriorGroupsX = GroupsX;
	Params->InteriorRoom = Interior.Room;
	Params->InteriorTerrainOn = Interior.bTerrain ? 1u : 0u;
	Params->InteriorAnchor = Interior.Anchor;
	Params->InteriorGap = Interior.Gap;
	Params->LayoutTerrainPlayable = Terrain.Playable;
	Params->LayoutTerrainWorld = Terrain.World;
	Params->LayoutTerrainPlayableOffsetSize = Terrain.PlayableOffsetSize;
	Params->LayoutTerrainWorldOffsetSize = Terrain.WorldOffsetSize;
	Params->LayoutTerrainDims = Terrain.Dims;
	Params->LayoutTerrainHeightScaleOffset = Terrain.HeightScaleOffset;
	Params->LayoutToUnity = Terrain.ToUnity;
	Params->LayoutToUnity2 = Terrain.ToUnity2;
	Params->LayoutWorldZ = Terrain.WorldZ;
	TShaderMapRef<FCSCityInteriorPieceCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsInterior.Pieces (%u)", NumPieces), Shader, Params,
		FIntVector(int32(GroupsX), int32(FMath::DivideAndRoundUp(NumPieces, GroupsX)), 1));
}
}
