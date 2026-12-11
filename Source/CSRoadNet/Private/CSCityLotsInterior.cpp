#include "CSCityLotsInterior.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityFieldBuildingMaps.h"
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

// CityEditGpu wave 12 D3: the facing layer's tiles (CSCityLotsInterior.h, FFacingInteriorLayout).
class FCSCityInteriorFacingCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityInteriorFacingCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityInteriorFacingCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int4>, InteriorFacingTiles)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, InteriorFacingList)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, InteriorFacingDirs)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint2>, InteriorFacingBytes)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, InteriorPointsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, InteriorAnchorsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, InteriorStatsRW)
		SHADER_PARAMETER(uint32, InteriorNumListed)
		SHADER_PARAMETER(uint32, InteriorGroupsX)
		SHADER_PARAMETER(uint32, InteriorPerTile)
		SHADER_PARAMETER(uint32, InteriorRoom)
		SHADER_PARAMETER(uint32, InteriorSerial)
		SHADER_PARAMETER(uint32, InteriorTerrainOn)
		SHADER_PARAMETER(float, InteriorSpacing)
		SHADER_PARAMETER(float, InteriorGap)
		SHADER_PARAMETER(FVector4f, InteriorAnchor)
		SHADER_PARAMETER(FIntPoint, InteriorOriginTile)
		SHADER_PARAMETER(FVector2f, InteriorOriginRem)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsBuildingTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsBuildingCells)
		SHADER_PARAMETER(FIntVector4, LotsBuildingBox)
		SHADER_PARAMETER(uint32, LotsBuildingOn)
		SHADER_PARAMETER(FIntPoint, LotsBuildingOriginCell)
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
		OutEnvironment.SetDefine(TEXT("INTERIOR_PASS"), 2);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityInteriorFacingCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLotsInterior.usf", "InteriorFacingCS", SF_Compute);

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

namespace
{
// A direction's cos and sin in 1/1024, rounded (the facing layer's integer sums; the bytes' table and the directions' both take them from here,
// so that a byte and a direction of the same angle hold the same two numbers exactly).
FIntPoint CSCityLotsInterior_Fixed(double Degrees)
{
	const double Radians = FMath::DegreesToRadians(Degrees);
	return FIntPoint(FMath::RoundToInt32(FMath::Cos(Radians) * 1024.0), FMath::RoundToInt32(FMath::Sin(Radians) * 1024.0));
}

// Two values as an int16 pair (the first low), as CSCityLotsInterior.usf's InteriorUnpack reads them.
uint32 CSCityLotsInterior_Pair(const FIntPoint& Value)
{
	return (uint32(Value.X) & 0xFFFFu) | (uint32(Value.Y) << 16);
}

uint32 CSCityLotsInterior_Bits(double Value)
{
	const float Single = float(Value);
	uint32 Out = 0;
	FMemory::Memcpy(&Out, &Single, sizeof(Out));
	return Out;
}
}

TSharedRef<FFacingInteriorLayout> MakeFacingInteriorLayout(const FInteriorRegion& Region, const FVector2D& Origin, double FieldAngle, double Spacing, double PlotReach,
	uint32 Room, uint32 MaxAddresses, uint32& OutCut)
{
	OutCut = 0;
	const TSharedRef<FFacingInteriorLayout> Out = MakeShared<FFacingInteriorLayout>();
	FFacingInteriorLayout& Facing = *Out;
	// The spacing as the GPU has it (a float), so that the lines' places in the world below are worked out from what it lays them out with.
	const double Across = double(float(FMath::Max(Spacing, 100.0)));
	Facing.Spacing = float(Across);
	// As many pieces as can have their middles in a tile (its diagonal over the spacing, and one more each side), no more than a tile's lines.
	Facing.PerTile = uint32(FMath::Clamp(FMath::FloorToDouble(InteriorFacingTileCm * UE_DOUBLE_SQRT_2 / Across) + 2.0, 1.0, double(InteriorFacingMaxPerTile)));
	Facing.OriginTile = FIntPoint(FMath::FloorToInt32(Origin.X / InteriorFacingTileCm), FMath::FloorToInt32(Origin.Y / InteriorFacingTileCm));
	Facing.OriginRem = FVector2f(float(Origin.X - double(Facing.OriginTile.X) * InteriorFacingTileCm), float(Origin.Y - double(Facing.OriginTile.Y) * InteriorFacingTileCm));
	// Direction F faces the unpainted facing turned 15 F degrees: its frame, where the origin lies on its pieces' and lines' grids (the world's,
	// from the world's origin), its doubled axis (as floats, and as ints from the bytes' rounding: an axis' own, F mod 12, so that the default's
	// is the unpainted byte's exactly).
	const double Default = double(FieldAngle) + 90.0;
	auto FacingOf = [Default](int32 Step) { return Default + 15.0 * double(Step); };
	Facing.Dirs.Reserve(InteriorFacingDirections * InteriorFacingDirRows);
	for (int32 F = 0; F < InteriorFacingDirections; F++)
	{
		const double Radians = FMath::DegreesToRadians(FacingOf(F));
		const FVector2D D(FMath::Cos(Radians), FMath::Sin(Radians));
		const FVector2D T(-D.Y, D.X);
		const double AlongT = Origin.Dot(T);
		const double AlongD = Origin.Dot(D);
		const double J0 = FMath::FloorToDouble(AlongT / InteriorPieceCm);
		const double K0 = FMath::FloorToDouble(AlongD / Across);
		const FIntPoint Axis = CSCityLotsInterior_Fixed(2.0 * FacingOf(F % InteriorFacingAxes));
		Facing.Dirs.Add(FUintVector4(CSCityLotsInterior_Bits(T.X), CSCityLotsInterior_Bits(T.Y), CSCityLotsInterior_Bits(D.X), CSCityLotsInterior_Bits(D.Y)));
		Facing.Dirs.Add(FUintVector4(CSCityLotsInterior_Bits(AlongT - J0 * InteriorPieceCm), CSCityLotsInterior_Bits(AlongD - K0 * Across), CSCityLotsInterior_Bits(FMath::Cos(2.0 * Radians)),
			CSCityLotsInterior_Bits(FMath::Sin(2.0 * Radians))));
		Facing.Dirs.Add(FUintVector4(uint32(int32(J0)), uint32(int32(K0)), uint32(Axis.X), uint32(Axis.Y)));
	}
	// A facing byte's doubled angle and angle (0: unpainted, the default facing; else (byte - 1) x 360 / 255 degrees, CSCityFieldBuildingMaps.h).
	Facing.Bytes.SetNum(256);
	for (int32 Byte = 0; Byte < 256; Byte++)
	{
		const double Theta = Byte == 0 ? FacingOf(0) : double(Byte - 1) * 360.0 / 255.0;
		Facing.Bytes[Byte] = FUintVector2(CSCityLotsInterior_Pair(CSCityLotsInterior_Fixed(2.0 * Theta)), CSCityLotsInterior_Pair(CSCityLotsInterior_Fixed(Theta)));
	}
	// The tiles: every world tile whose square grown by PlotReach meets the region, as long as the addresses last.
	const FBox2D Bounds = Region.Bounds();
	if (!Bounds.bIsValid || Room == 0) return Out;
	const uint64 PerTileAddresses = uint64(Facing.PerTile) * uint64(Room);
	const FIntPoint First(FMath::FloorToInt32((Bounds.Min.X + Origin.X - PlotReach) / InteriorFacingTileCm), FMath::FloorToInt32((Bounds.Min.Y + Origin.Y - PlotReach) / InteriorFacingTileCm));
	const FIntPoint Last(FMath::FloorToInt32((Bounds.Max.X + Origin.X + PlotReach) / InteriorFacingTileCm), FMath::FloorToInt32((Bounds.Max.Y + Origin.Y + PlotReach) / InteriorFacingTileCm));
	// No region is that wide (InteriorRegionOver keeps it under 512 km): a guard on the loop below.
	if (int64(Last.X - First.X + 1) * int64(Last.Y - First.Y + 1) > (int64(1) << 22))
	{
		OutCut = 1;
		return Out;
	}
	for (int32 Y = First.Y; Y <= Last.Y; Y++)
	{
		for (int32 X = First.X; X <= Last.X; X++)
		{
			const FVector2D Min = FVector2D(double(X), double(Y)) * InteriorFacingTileCm - Origin;
			if (!Region.Meets(FBox2D(Min - FVector2D(PlotReach), Min + FVector2D(InteriorFacingTileCm + PlotReach)))) continue;
			if (uint64(Facing.Tiles.Num() + 1) * PerTileAddresses > uint64(MaxAddresses))
			{
				OutCut += Facing.PerTile;
				continue;
			}
			Facing.TileIndex.Add(FIntPoint(X, Y), Facing.Tiles.Num());
			Facing.Tiles.Add(FIntVector4(X, Y, 0, 0));
		}
	}
	return Out;
}

void FacingRelayoutTiles(const FFacingInteriorLayout& Facing, TConstArrayView<FBox2D> WorldBoxes, TArray<uint32>& OutList, uint32& OutTraced, uint32& OutResolved)
{
	OutList.Reset();
	OutTraced = 0;
	OutResolved = 0;
	const int32 Num = Facing.Tiles.Num();
	if (Num == 0) return;
	const int32 Rings = FMath::Clamp(Facing.ResolveRings, 1, 16);
	const int32 Far = 2 * Rings;
	// Each tile's rings from the nearest traced one (Far + 1: farther); the traced, those whose squares grown by Reach meet a box.
	TArray<uint8> Ring;
	Ring.Init(uint8(Far + 1), Num);
	TArray<int32> Traced;
	for (int32 Place = 0; Place < Num; Place++)
	{
		const FIntVector4& Tile = Facing.Tiles[Place];
		const FBox2D Read(FVector2D(double(Tile.X), double(Tile.Y)) * InteriorFacingTileCm - FVector2D(Facing.Reach),
			FVector2D(double(Tile.X) + 1.0, double(Tile.Y) + 1.0) * InteriorFacingTileCm + FVector2D(Facing.Reach));
		for (const FBox2D& Box : WorldBoxes)
		{
			if (!Box.bIsValid || !Read.Intersect(Box)) continue;
			Traced.Add(Place);
			break;
		}
	}
	for (const int32 Place : Traced)
	{
		const FIntVector4& Tile = Facing.Tiles[Place];
		for (int32 Y = -Far; Y <= Far; Y++)
		{
			for (int32 X = -Far; X <= Far; X++)
			{
				const int32* Other = Facing.TileIndex.Find(FIntPoint(Tile.X + X, Tile.Y + Y));
				if (Other) Ring[*Other] = FMath::Min(Ring[*Other], uint8(FMath::Max(FMath::Abs(X), FMath::Abs(Y))));
			}
		}
	}
	// The traced, then those within Rings, then those within Far, each by place.
	for (int32 Place = 0; Place < Num; Place++) if (Ring[Place] == 0) OutList.Add(uint32(Place));
	OutTraced = uint32(OutList.Num());
	for (int32 Place = 0; Place < Num; Place++) if (Ring[Place] > 0 && Ring[Place] <= Rings) OutList.Add(uint32(Place));
	OutResolved = uint32(OutList.Num());
	for (int32 Place = 0; Place < Num; Place++) if (Ring[Place] > Rings && Ring[Place] <= Far) OutList.Add(uint32(Place));
}

void AddInteriorFacingPass(FRDGBuilder& GraphBuilder, const FInteriorLayout& Interior, const FInteriorTerrainParams& Terrain, const FBuildingMapsBinding& Maps,
	const FIntPoint& OriginCell, FRDGBufferRef Anchors, FRDGBufferRef Points, FRDGBufferUAVRef Stats, FRDGBufferSRVRef List, uint32 NumListed, uint32 Serial)
{
	const FFacingInteriorLayout* Facing = Interior.Facing.Get();
	if (!Facing || !List || NumListed == 0 || Facing->Tiles.Num() == 0 || Facing->Dirs.Num() != InteriorFacingDirections * InteriorFacingDirRows || Facing->Bytes.Num() != 256) return;
	FCSCityInteriorFacingCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityInteriorFacingCS::FParameters>();
	Params->InteriorFacingTiles = CSHelper::CreateUploadedStructuredBuffer<FIntVector4>(GraphBuilder, Facing->Tiles, TEXT("CSCityLotsInterior.FacingTiles"), false, true).SRV;
	Params->InteriorFacingList = List;
	Params->InteriorFacingDirs = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Facing->Dirs, TEXT("CSCityLotsInterior.FacingDirs"), false, true).SRV;
	Params->InteriorFacingBytes = CSHelper::CreateUploadedStructuredBuffer<FUintVector2>(GraphBuilder, Facing->Bytes, TEXT("CSCityLotsInterior.FacingBytes"), false, true).SRV;
	Params->InteriorPointsRW = GraphBuilder.CreateUAV(Points);
	Params->InteriorAnchorsRW = GraphBuilder.CreateUAV(Anchors);
	Params->InteriorStatsRW = Stats;
	const uint32 GroupsX = FMath::Min(NumListed, 65535u);
	Params->InteriorNumListed = NumListed;
	Params->InteriorGroupsX = GroupsX;
	Params->InteriorPerTile = Facing->PerTile;
	Params->InteriorRoom = Interior.Room;
	Params->InteriorSerial = Serial;
	Params->InteriorTerrainOn = Interior.bTerrain ? 1u : 0u;
	Params->InteriorSpacing = Facing->Spacing;
	Params->InteriorGap = Interior.Gap;
	Params->InteriorAnchor = Interior.Anchor;
	Params->InteriorOriginTile = Facing->OriginTile;
	Params->InteriorOriginRem = Facing->OriginRem;
	Params->LotsBuildingTable = Maps.Table;
	Params->LotsBuildingCells = Maps.Cells;
	Params->LotsBuildingBox = Maps.Box;
	Params->LotsBuildingOn = Maps.On;
	Params->LotsBuildingOriginCell = OriginCell;
	Params->LayoutTerrainPlayable = Terrain.Playable;
	Params->LayoutTerrainWorld = Terrain.World;
	Params->LayoutTerrainPlayableOffsetSize = Terrain.PlayableOffsetSize;
	Params->LayoutTerrainWorldOffsetSize = Terrain.WorldOffsetSize;
	Params->LayoutTerrainDims = Terrain.Dims;
	Params->LayoutTerrainHeightScaleOffset = Terrain.HeightScaleOffset;
	Params->LayoutToUnity = Terrain.ToUnity;
	Params->LayoutToUnity2 = Terrain.ToUnity2;
	Params->LayoutWorldZ = Terrain.WorldZ;
	TShaderMapRef<FCSCityInteriorFacingCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLotsInterior.Facing (%u tiles%s)", NumListed, Serial != 0u ? TEXT(", again") : TEXT("")), Shader, Params,
		FIntVector(int32(GroupsX), int32(FMath::DivideAndRoundUp(NumListed, GroupsX)), 1));
}
}
