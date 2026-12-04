#include "CSCityTerraceCut.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityTerraceGpu.h"
#include "CSCityTerraceTilesGpu.h"
#include "CSRoadMapCpu.h"
#include "CSRoadNet.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "HAL/PlatformTime.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

#include <atomic>

// Every pass of a stage binds these (CSCityTerraceCut.usf), each its own copy: AddPass clears what its shader does not read.
BEGIN_SHADER_PARAMETER_STRUCT(FCSCityTerraceCutParams, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, TCPaintTable)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, TCPaintPool)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, TCSlotTable)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int4>, TCSlotPages)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, TCCandidates)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, TCTable)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCLevel)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCRoad)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCRegion)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCPiece)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCArea)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCBest)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCDrop)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCVote)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCPick)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCFinal)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCCutPool)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCPrints)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCCounters)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCOut)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCOffsets)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, TCCross)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, TCSquare)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int4>, TCSquareBox)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCWin)
	SHADER_PARAMETER(FIntVector4, TCPaintPages)
	SHADER_PARAMETER(FIntVector4, TCSlotBox)
	SHADER_PARAMETER(uint32, TCNumSlots)
	SHADER_PARAMETER(uint32, TCNumCandidates)
	SHADER_PARAMETER(int32, TCTileCells)
	SHADER_PARAMETER(float, TCStep)
	SHADER_PARAMETER(float, TCRise)
	SHADER_PARAMETER(uint32, TCCapDrops)
	SHADER_PARAMETER(uint32, TCCapCells)
	SHADER_PARAMETER(uint32, TCCapCross)
	SHADER_PARAMETER(float, TCSquareWidth)
	SHADER_PARAMETER(float, TCMaxSquareCut)
	SHADER_PARAMETER(float, TCTolerance)
	SHADER_PARAMETER(float, TCMinPiece)
	SHADER_PARAMETER(float, TCObliqueCos)
	SHADER_PARAMETER(uint32, TCReachLimit)
END_SHADER_PARAMETER_STRUCT()

#define CSCITYTERRACECUT_SHADER(Class, Entry) \
	class Class : public FGlobalShader \
	{ \
	public: \
		DECLARE_GLOBAL_SHADER(Class); \
		SHADER_USE_PARAMETER_STRUCT(Class, FGlobalShader); \
		using FParameters = FCSCityTerraceCutParams; \
		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); } \
	}; \
	IMPLEMENT_GLOBAL_SHADER(Class, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityTerraceCut.usf", Entry, SF_Compute);

CSCITYTERRACECUT_SHADER(FCSCityTerraceCutUnpackCS, "TCUnpackCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutClassifyCS, "TCClassifyCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutStretchBlockCS, "TCStretchBlockCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutStretchUnionCS, "TCStretchUnionCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutStretchRootsCS, "TCStretchRootsCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutStretchFlattenCS, "TCStretchFlattenCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutTouchCS, "TCTouchCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutCutCS, "TCCutCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutBlockCS, "TCBlockCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutUnionCS, "TCUnionCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutRootsCS, "TCRootsCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutFlattenCS, "TCFlattenCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutAreaCS, "TCAreaCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutBestCS, "TCBestCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutTieCS, "TCTieCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutDropCS, "TCDropCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutVoteCS, "TCVoteCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutPickCS, "TCPickCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutMoveCS, "TCMoveCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutShareCS, "TCShareCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutSquareFindCS, "TCSquareFindCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutSquareCutCS, "TCSquareCutCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutSquareMarkCS, "TCSquareMarkCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutSquareMoveCS, "TCSquareMoveCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutPackCS, "TCPackCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutPrintCS, "TCPrintCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutOutScanCS, "TCOutScanCS")
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutOutCellsCS, "TCOutCellsCS")
#undef CSCITYTERRACECUT_SHADER

// The commit (CommitTerraceCut): its own parameters.
class FCSCityTerraceCutCommitCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityTerraceCutCommitCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityTerraceCutCommitCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, TCCommitPrints)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint2>, TCCommits)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCTableRW)
		SHADER_PARAMETER(uint32, TCNumCommits)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FCSCityTerraceCutCommitCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityTerraceCut.usf", "TCCommitCS", SF_Compute);

// CityEditGpu C3 (CSCityTerraceCut.h): a network's road map's pass, its own parameters (a map's each, a pass a network).
BEGIN_SHADER_PARAMETER_STRUCT(FCSCityTerraceCutMapParams, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int4>, TCSlotPages)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, TCMapStats)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCRoad)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TCCounters)
	SHADER_PARAMETER_STRUCT_INCLUDE(FCSRoadMapParameters, Map)
	SHADER_PARAMETER(uint32, TCNumSlots)
END_SHADER_PARAMETER_STRUCT()

class FCSCityTerraceCutMapRoadsCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityTerraceCutMapRoadsCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityTerraceCutMapRoadsCS, FGlobalShader);
	using FParameters = FCSCityTerraceCutMapParams;
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FCSCityTerraceCutMapRoadsCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityTerraceCut.usf", "TCMapRoadsCS", SF_Compute);

namespace CSCity
{
namespace
{
std::atomic<int32> GCSCityTerraceCut_Stages { 0 };

constexpr uint32 CSCityTerraceCut_Threads = 64;
constexpr uint32 CSCityTerraceCut_PageSize = 16384;
constexpr uint32 CSCityTerraceCut_NoneBits = 0x8000u;
constexpr uint32 CSCityTerraceCut_Invalid = 0xFFFFFFFFu;
// The class bits (the shader's TC_*).
constexpr uint32 CSCityTerraceCut_Painted = 0x10000u;
constexpr uint32 CSCityTerraceCut_Under = 0x20000u;
constexpr uint32 CSCityTerraceCut_Cut = 0x40000u;
constexpr uint32 CSCityTerraceCut_Touch = 0x400000u;
// A cell read back (the shader's TC_OUT_*): moved by the cut (its level as cut, before road squaring, not as painted), moved.
constexpr uint32 CSCityTerraceCut_OutCutMoved = 0x10000u;
constexpr uint32 CSCityTerraceCut_OutMoved = 0x20000u;

uint32 CSCityTerraceCut_Div(uint32 A, uint32 B)
{
	return (A + B - 1) / B;
}

// Pages each once, row by row.
TArray<FIntPoint> CSCityTerraceCut_RowByRow(TConstArrayView<FIntPoint> Pages)
{
	TSet<FIntPoint> Unique;
	Unique.Append(Pages);
	TArray<FIntPoint> Out = Unique.Array();
	Out.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	return Out;
}

int32 CSCityTerraceCut_LevelOf(uint32 Bits)
{
	return Bits >= 32768u ? int32(Bits) - 65536 : int32(Bits);
}

// A set's root, the paths halved on the way.
uint32 CSCityTerraceCut_Find(TArray<uint32>& Parent, uint32 X)
{
	while (Parent[X] != X)
	{
		Parent[X] = Parent[Parent[X]];
		X = Parent[X];
	}
	return X;
}

// The greater root under the lesser: a set's root its least cell.
void CSCityTerraceCut_Unite(TArray<uint32>& Parent, uint32 A, uint32 B)
{
	A = CSCityTerraceCut_Find(Parent, A);
	B = CSCityTerraceCut_Find(Parent, B);
	if (A == B) return;
	if (A < B) Parent[B] = A;
	else Parent[A] = B;
}

// Road squaring's twin (the shader's step 10, CSCityTerraceCut.h): its numbers as the shader has them.
constexpr uint32 CSCityTerraceCut_PtsA = 24;
constexpr uint32 CSCityTerraceCut_PtsB = 40;
constexpr uint32 CSCityTerraceCut_Pts = 56;

FIntPoint CSCityTerraceCut_WayOf(uint32 K)
{
	return K == 0u ? FIntPoint(1, 0) : (K == 1u ? FIntPoint(0, 1) : (K == 2u ? FIntPoint(-1, 0) : FIntPoint(0, -1)));
}

FIntPoint CSCityTerraceCut_LeftCell(const FIntPoint& P, uint32 K)
{
	return P + (K == 0u ? FIntPoint(0, 0) : (K == 1u ? FIntPoint(-1, 0) : (K == 2u ? FIntPoint(-1, -1) : FIntPoint(0, -1))));
}

FIntPoint CSCityTerraceCut_RightCell(const FIntPoint& P, uint32 K)
{
	return P + (K == 0u ? FIntPoint(0, -1) : (K == 1u ? FIntPoint(0, 0) : (K == 2u ? FIntPoint(-1, 0) : FIntPoint(-1, -1))));
}

// The shader's TCFitLine, its arithmetic one operation at a time.
void CSCityTerraceCut_FitLine(const FIntPoint* Pts, uint32 First1, uint32 Count1, uint32 First2, uint32 Count2, FVector2f& OutMid, FVector2f& OutDir, float& OutWorst)
{
	const uint32 Count = Count1 + Count2;
	const int32 N = int32(Count);
	int32 Sx = 0;
	int32 Sy = 0;
	int32 Sxx = 0;
	int32 Syy = 0;
	int32 Sxy = 0;
	for (uint32 J = 0; J < Count; J++)
	{
		const FIntPoint& P = Pts[J < Count1 ? First1 + J : First2 + (J - Count1)];
		Sx += P.X;
		Sy += P.Y;
		Sxx += P.X * P.X;
		Syy += P.Y * P.Y;
		Sxy += P.X * P.Y;
	}
	const float Nf = float(N);
	OutMid = FVector2f(float(Sx) / Nf, float(Sy) / Nf);
	OutDir = FVector2f(0.0f, 0.0f);
	OutWorst = 0.0f;
	const int32 A = N * Sxx - Sx * Sx;
	const int32 B = N * Sxy - Sx * Sy;
	const int32 C = N * Syy - Sy * Sy;
	const float T = float(A - C);
	const float B2 = 2.0f * float(B);
	const float TT = T * T;
	const float BB = B2 * B2;
	const float R = FMath::Sqrt(TT + BB);
	const float Vx = T >= 0.0f ? T + R : B2;
	const float Vy = T >= 0.0f ? B2 : R - T;
	const float VxVx = Vx * Vx;
	const float VyVy = Vy * Vy;
	const float L2 = VxVx + VyVy;
	if (!(L2 > 0.0f)) return;
	const float L = FMath::Sqrt(L2);
	OutDir = FVector2f(Vx / L, Vy / L);
	float Worst = 0.0f;
	for (uint32 J = 0; J < Count; J++)
	{
		const FIntPoint& P = Pts[J < Count1 ? First1 + J : First2 + (J - Count1)];
		const float Ay = OutDir.X * float(N * P.Y - Sy);
		const float Ax = OutDir.Y * float(N * P.X - Sx);
		Worst = FMath::Max(Worst, FMath::Abs(Ay - Ax));
	}
	OutWorst = Worst / Nf;
}

// A crossing's cut as the shader's TCSquareCutCS leaves it (bOk false: none).
struct FCSCityTerraceCut_SquareCut
{
	bool bOk = false;
	FVector2f C = FVector2f::ZeroVector;
	FVector2f U = FVector2f::ZeroVector;
	FVector2f N = FVector2f::ZeroVector;
	float Sin = 0.0f;
	float Cos = 0.0f;
	float D = 0.0f;
	float W = 0.0f;
	float Deep = 0.0f;
	uint32 La = 0;
	uint32 Lo = 0;
	// World cells x0, y0, x1, y1.
	FIntVector4 Box = FIntVector4(0, 0, -1, -1);
};

// The shader's TCSquareTakes.
bool CSCityTerraceCut_Takes(float Qx, float Qy, const FCSCityTerraceCut_SquareCut& Cut, float Margin)
{
	const float Rx = Qx - Cut.C.X;
	const float Ry = Qy - Cut.C.Y;
	const float AlongX = Rx * Cut.U.X;
	const float AlongY = Ry * Cut.U.Y;
	const float Along = AlongX + AlongY;
	const float DepthX = Rx * Cut.N.X;
	const float DepthY = Ry * Cut.N.Y;
	const float Depth = DepthX + DepthY;
	const float SideA = Cut.Sin * Along;
	const float SideD = Cut.Cos * Depth;
	const float Side = SideA + SideD;
	return Depth >= -Cut.W - TerraceCut::RoadSquareTie && Depth <= Cut.Deep + TerraceCut::RoadSquareTie && Along <= Cut.D + TerraceCut::RoadSquareTie
		&& Side >= -Margin - TerraceCut::RoadSquareTie;
}

// The shader's TCSquareBoxOf.
FIntVector4 CSCityTerraceCut_BoxOf(const FIntPoint& T, const FCSCityTerraceCut_SquareCut& Cut, float Least)
{
	constexpr float Reach = TerraceCut::RoadSquareBoxReach;
	float LoX = Reach;
	float LoY = Reach;
	float HiX = -Reach;
	float HiY = -Reach;
	for (uint32 J = 0; J < 4u; J++)
	{
		const float Along = (J & 1u) != 0u ? Cut.D : Least;
		const float Depth = (J & 2u) != 0u ? Cut.Deep : -Cut.W;
		const float AUx = Along * Cut.U.X;
		const float DNx = Depth * Cut.N.X;
		const float AUy = Along * Cut.U.Y;
		const float DNy = Depth * Cut.N.Y;
		const float Px = (Cut.C.X + AUx) + DNx;
		const float Py = (Cut.C.Y + AUy) + DNy;
		// The GPU's min and max take the number where one side is a NaN.
		if (Px < LoX) LoX = Px;
		if (Py < LoY) LoY = Py;
		if (Px > HiX) HiX = Px;
		if (Py > HiY) HiY = Py;
	}
	LoX = FMath::Clamp(LoX, -Reach, Reach);
	LoY = FMath::Clamp(LoY, -Reach, Reach);
	HiX = FMath::Clamp(HiX, -Reach, Reach);
	HiY = FMath::Clamp(HiY, -Reach, Reach);
	return FIntVector4(T.X + int32(FMath::FloorToFloat(LoX)) - 1, T.Y + int32(FMath::FloorToFloat(LoY)) - 1, T.X + int32(FMath::CeilToFloat(HiX)) + 1, T.Y + int32(FMath::CeilToFloat(HiY)) + 1);
}

// CityEditGpu wave 9 T8, the bound (CSCityTerraceCut.h's "Bounded"): floor division (B > 0), A negative too.
int32 CSCityTerraceCut_FloorDiv(int32 A, int32 B)
{
	return A >= 0 ? A / B : -((-A + B - 1) / B);
}

// A page of a bounded stage's zone, its margins (CSCityTerraceCut.h's "Bounded"; Side the terrace tiles' cells, Twice twice the reach): the tiles
// compared, within twice the reach of it (OutTiles, if given), and the pages of Pool the layout holds round them, two tiles past those (what the
// vectorizer reads) and twice the reach more.
void CSCityTerraceCut_Margins(const TSet<FIntPoint>& Pool, const FIntPoint& Page, int32 Side, int32 Twice, TSet<FIntPoint>* OutTiles, TSet<FIntPoint>& OutLayout)
{
	const int32 Cells = TerracePageCells;
	const FIntPoint TileLo(CSCityTerraceCut_FloorDiv(Page.X * Cells - Twice, Side), CSCityTerraceCut_FloorDiv(Page.Y * Cells - Twice, Side));
	const FIntPoint TileHi(CSCityTerraceCut_FloorDiv(Page.X * Cells + Cells - 1 + Twice, Side), CSCityTerraceCut_FloorDiv(Page.Y * Cells + Cells - 1 + Twice, Side));
	if (OutTiles) for (int32 Y = TileLo.Y; Y <= TileHi.Y; Y++) for (int32 X = TileLo.X; X <= TileHi.X; X++) OutTiles->Add(FIntPoint(X, Y));
	const FIntPoint ReadLo(CSCityTerraceCut_FloorDiv((TileLo.X - 2) * Side - Twice, Cells), CSCityTerraceCut_FloorDiv((TileLo.Y - 2) * Side - Twice, Cells));
	const FIntPoint ReadHi(CSCityTerraceCut_FloorDiv((TileHi.X + 3) * Side - 1 + Twice, Cells), CSCityTerraceCut_FloorDiv((TileHi.Y + 3) * Side - 1 + Twice, Cells));
	for (int32 Y = ReadLo.Y; Y <= ReadHi.Y; Y++) for (int32 X = ReadLo.X; X <= ReadHi.X; X++) if (Pool.Contains(FIntPoint(X, Y))) OutLayout.Add(FIntPoint(X, Y));
}

// The most pages a bounded stage over Pool may take (FTerraceCutBoundIn's: MostPages, and MostShare of the pool).
int32 CSCityTerraceCut_MostPages(const TSet<FIntPoint>& Pool, int32 MostPages, double MostShare)
{
	return FMath::Min(MostPages, FMath::FloorToInt32(double(Pool.Num()) * MostShare));
}

// The distance (cm) in the plane from a point to a segment.
double CSCityTerraceCut_SegmentDistance(double X, double Y, const FVector& A, const FVector& B)
{
	const double Dx = B.X - A.X;
	const double Dy = B.Y - A.Y;
	const double Length2 = Dx * Dx + Dy * Dy;
	const double T = Length2 > 0.0 ? FMath::Clamp(((X - A.X) * Dx + (Y - A.Y) * Dy) / Length2, 0.0, 1.0) : 0.0;
	return FMath::Sqrt(FMath::Square(X - (A.X + T * Dx)) + FMath::Square(Y - (A.Y + T * Dy)));
}

// The levels of the painted cells within X0..X1, Y0..Y1 (world cells) a triangle (world cm) of a road's surface may stand the rise or more off
// (a wall): in doubles, taking the middles in it and a hair outside, and those within NearCm of it (the stage's floats round the corners, half a
// cm at 80 km from the origin); a wall the rise less Spare off; a triangle as good as flat (thinner than twice NearCm: rounded, it may be a
// sliver of any slope) a wall to every level near it.
void CSCityTerraceCut_WallTriangle(TFunctionRef<int16(int32, int32)> CellAt, const FVector& A, const FVector& B, const FVector& C, int32 X0, int32 Y0, int32 X1, int32 Y1, double Rise, double Spare, double TerraceStep, TSet<int16>& Out)
{
	constexpr double NearCm = 4.0;
	const double Cm = TerraceCellCm;
	const double V0x = B.X - A.X;
	const double V0y = B.Y - A.Y;
	const double V1x = C.X - A.X;
	const double V1y = C.Y - A.Y;
	const double Den = V0x * V1y - V1x * V0y;
	const double Longest = FMath::Max3(FVector2D::Distance(FVector2D(A), FVector2D(B)), FVector2D::Distance(FVector2D(B), FVector2D(C)), FVector2D::Distance(FVector2D(C), FVector2D(A)));
	const bool bThin = !(FMath::Abs(Den) > 2.0 * NearCm * Longest);
	for (int32 Y = Y0; Y <= Y1; Y++)
	{
		for (int32 X = X0; X <= X1; X++)
		{
			const int16 Level = CellAt(X, Y);
			if (Level == TerraceNone || Out.Contains(Level)) continue;
			const double PX = (double(X) + 0.5) * Cm;
			const double PY = (double(Y) + 0.5) * Cm;
			const bool bNear = CSCityTerraceCut_SegmentDistance(PX, PY, A, B) <= NearCm || CSCityTerraceCut_SegmentDistance(PX, PY, B, C) <= NearCm || CSCityTerraceCut_SegmentDistance(PX, PY, C, A) <= NearCm;
			if (bThin)
			{
				if (bNear) Out.Add(Level);
				continue;
			}
			const double V2x = PX - A.X;
			const double V2y = PY - A.Y;
			const double U = (V2x * V1y - V1x * V2y) / Den;
			const double V = (V0x * V2y - V2x * V0y) / Den;
			if (!bNear && (U < -1e-3 || V < -1e-3 || U + V > 1.0 + 1e-3)) continue;
			const double Z = A.Z + U * (B.Z - A.Z) + V * (C.Z - A.Z);
			if (FMath::Abs(Z - double(Level) * TerraceStep) >= Rise - Spare) Out.Add(Level);
		}
	}
}

// CityEditGpu C3: a road map's record's surface (CSRoadMapCpu.h's walk, the stage's chords), its triangles in the world (cm).
void CSCityTerraceCut_RecordTriangles(const FTerraceCutRoadRecord& Record, const FVector2D& Origin, TFunctionRef<void(const FVector&, const FVector&, const FVector&)> Visit)
{
	CSRoad::RoadMapSurfaceCpu(Record.Rows, [](uint32, const FVector2f&, const FVector2f&) { return true; }, [&](const FVector3f& A, const FVector3f& B, const FVector3f& C)
	{
		Visit(FVector(double(A.X) + Origin.X, double(A.Y) + Origin.Y, double(A.Z)), FVector(double(B.X) + Origin.X, double(B.Y) + Origin.Y, double(B.Z)), FVector(double(C.X) + Origin.X, double(C.Y) + Origin.Y, double(C.Z)));
		return true;
	});
}

// A record's box (its row 1, the map's frame) in the world (cm).
FBox2D CSCityTerraceCut_RecordBox(const FTerraceCutRoadRecord& Record, const FVector2D& Origin)
{
	const FVector4f& Box = Record.Rows[1];
	return FBox2D(FVector2D(double(Box.X) + Origin.X, double(Box.Y) + Origin.Y), FVector2D(double(Box.Z) + Origin.X, double(Box.W) + Origin.Y));
}

// CityEditGpu C3 (CSCityTerraceCut.h): the levels of the painted cells within Lo..Hi a road map's road may stand the rise or more off, never
// one too few of those the stage finds, whichever road it takes a cell's from: each of its surface's triangles as above, a wall the rise less
// 2 cm and 2 % of the triangle's own rise off (the GPU's height a few ulp off). Only: the (network, slot) of the roads to take (null: every one).
void CSCityTerraceCut_WallLevelsMap(TFunctionRef<int16(int32, int32)> CellAt, const FTerraceCutRoads& Roads, const TConstArrayView<FIntPoint>* Only, const FIntPoint& Lo, const FIntPoint& Hi, double TerraceStep, TSet<int16>& Out)
{
	const double Rise = TerraceCutRise(TerraceStep);
	const double Cm = TerraceCellCm;
	const FBox2D Reach(FVector2D(Lo) * Cm - FVector2D(Cm), (FVector2D(Hi) + FVector2D(2.0)) * Cm);
	auto One = [&](const FTerraceCutRoadsNet& Net, const FTerraceCutRoadRecord* Record)
	{
		if (!Record || !CSCityTerraceCut_RecordBox(*Record, Net.Origin).Intersect(Reach)) return;
		CSCityTerraceCut_RecordTriangles(*Record, Net.Origin, [&](const FVector& A, const FVector& B, const FVector& C)
		{
			bool bFinite = true;
			for (const FVector* P : { &A, &B, &C }) bFinite &= FMath::IsFinite(P->X) && FMath::IsFinite(P->Y) && FMath::IsFinite(P->Z) && FMath::Abs(P->X) < 1e9 && FMath::Abs(P->Y) < 1e9 && FMath::Abs(P->Z) < 1e9;
			if (!bFinite) return;
			const int32 X0 = FMath::Max(Lo.X, FMath::FloorToInt32(FMath::Min3(A.X, B.X, C.X) / Cm) - 1);
			const int32 Y0 = FMath::Max(Lo.Y, FMath::FloorToInt32(FMath::Min3(A.Y, B.Y, C.Y) / Cm) - 1);
			const int32 X1 = FMath::Min(Hi.X, FMath::FloorToInt32(FMath::Max3(A.X, B.X, C.X) / Cm) + 1);
			const int32 Y1 = FMath::Min(Hi.Y, FMath::FloorToInt32(FMath::Max3(A.Y, B.Y, C.Y) / Cm) + 1);
			if (X1 < X0 || Y1 < Y0) return;
			const double Spare = 2.0 + 0.02 * (FMath::Max3(A.Z, B.Z, C.Z) - FMath::Min3(A.Z, B.Z, C.Z));
			CSCityTerraceCut_WallTriangle(CellAt, A, B, C, X0, Y0, X1, Y1, Rise, Spare, TerraceStep, Out);
		});
	};
	if (Only)
	{
		for (const FIntPoint& Ref : *Only) if (Roads.Nets.IsValidIndex(Ref.X) && Roads.Nets[Ref.X].Slots.IsValidIndex(Ref.Y)) One(Roads.Nets[Ref.X], Roads.Nets[Ref.X].Slots[Ref.Y].Get());
		return;
	}
	for (const FTerraceCutRoadsNet& Net : Roads.Nets) for (const TSharedPtr<const FTerraceCutRoadRecord>& Record : Net.Slots) One(Net, Record.Get());
}

// A surface's height as a cell's road holds it (the shader's TCHeightBits): its bits, but for the one pattern that means no road.
uint32 CSCityTerraceCut_HeightBits(float Z)
{
	uint32 Bits = 0;
	FMemory::Memcpy(&Bits, &Z, sizeof(Bits));
	return Bits == 0xFFFFFFFFu ? 0x7FC00000u : Bits;
}

float CSCityTerraceCut_HeightOf(uint32 Bits)
{
	float Z = 0.0f;
	FMemory::Memcpy(&Z, &Bits, sizeof(Z));
	return Z;
}

// The x (cm) a triangle's edges span within Band of the line y = Y, widening Lo..Hi; whether any edge comes within it.
bool CSCityTerraceCut_TriangleSpan(const FVector3f& A, const FVector3f& B, const FVector3f& C, double Y, double Band, double& Lo, double& Hi)
{
	bool bAny = false;
	const FVector3f* Corners[3] = { &A, &B, &C };
	for (int32 E = 0; E < 3; E++)
	{
		const FVector2D P(Corners[E]->X, Corners[E]->Y);
		const FVector2D Q(Corners[(E + 1) % 3]->X, Corners[(E + 1) % 3]->Y);
		if (FMath::Max(P.Y, Q.Y) < Y - Band || FMath::Min(P.Y, Q.Y) > Y + Band) continue;
		const double Dy = Q.Y - P.Y;
		double T0 = 0.0;
		double T1 = 1.0;
		if (FMath::Abs(Dy) > 1e-9)
		{
			T0 = FMath::Clamp((Y - Band - P.Y) / Dy, 0.0, 1.0);
			T1 = FMath::Clamp((Y + Band - P.Y) / Dy, 0.0, 1.0);
		}
		const double X0 = P.X + T0 * (Q.X - P.X);
		const double X1 = P.X + T1 * (Q.X - P.X);
		Lo = FMath::Min3(Lo, X0, X1);
		Hi = FMath::Max3(Hi, X0, X1);
		bAny = true;
	}
	return bAny;
}

// CityEditGpu C3 (CSCityTerraceCut.h): the layout's cells (First pages, Size pages) under the road maps' roads, each the surface's height over
// its middle (as bits) of the first network's lowest slot whose surface takes it, as the stage's TCMapRoadsCS has it cell for cell: the
// networks, their slots and each road's triangles in order (RoadMapSurfaceCpu, RoadMapOnRoad's walk), each cell taken by the first that takes
// it, through the GPU's tests in its order (the record's box, the strip's, the triangle's: RoadMapInTriangleCpu). The cells a triangle may take
// are found in doubles a cell to spare (a row at a time); whether it takes one is decided as on the GPU.
void CSCityTerraceCut_MapRoads(const FTerraceCutRoads& Roads, const FIntPoint& First, const FIntPoint& Size, TFunctionRef<uint32(const FIntPoint&)> IndexOf, TArray<uint32>& Road)
{
	const double Cm = TerraceCellCm;
	const FIntPoint Lo = First * TerracePageCells;
	const FIntPoint Hi = (First + Size) * TerracePageCells - FIntPoint(1, 1);
	for (const FTerraceCutRoadsNet& Net : Roads.Nets)
	{
		// What SetRoadMapParameters binds for a pass in the world's frame (RoadMapShiftOf): a cell's middle and it are whole cm, their sum exact.
		const FVector2f Shift = FVector2f(FVector2D::ZeroVector - Net.Origin);
		// The cells whose middles (in the map's frame) may lie within Min..Max, a cell to spare each way, within the layout.
		auto Cells = [Cm](double Min, double Max, float ShiftOf, int32 LoCell, int32 HiCell, int32& OutFrom, int32& OutTo)
		{
			OutFrom = FMath::Max(LoCell, int32(FMath::Clamp(FMath::CeilToDouble((Min - double(ShiftOf)) / Cm - 0.5) - 1.0, -2.0e9, 2.0e9)));
			OutTo = FMath::Min(HiCell, int32(FMath::Clamp(FMath::FloorToDouble((Max - double(ShiftOf)) / Cm - 0.5) + 1.0, -2.0e9, 2.0e9)));
		};
		for (int32 Slot = 0; Slot < Net.Slots.Num(); Slot++)
		{
			const FTerraceCutRoadRecord* Record = Net.Slots[Slot].Get();
			if (!Record) continue;
			const FVector4f& Box = Record->Rows[1];
			int32 BoxX0, BoxX1, BoxY0, BoxY1;
			Cells(Box.X, Box.Z, Shift.X, Lo.X, Hi.X, BoxX0, BoxX1);
			Cells(Box.Y, Box.W, Shift.Y, Lo.Y, Hi.Y, BoxY0, BoxY1);
			if (BoxX1 < BoxX0 || BoxY1 < BoxY0) continue;
			FVector2f StripLo(0.0f);
			FVector2f StripHi(0.0f);
			CSRoad::RoadMapSurfaceCpu(Record->Rows, [&](uint32, const FVector2f& InLo, const FVector2f& InHi)
			{
				StripLo = InLo;
				StripHi = InHi;
				return true;
			}, [&](const FVector3f& A, const FVector3f& B, const FVector3f& C)
			{
				int32 X0, X1, Y0, Y1;
				Cells(FMath::Max(double(FMath::Min3(A.X, B.X, C.X)), double(StripLo.X)), FMath::Min(double(FMath::Max3(A.X, B.X, C.X)), double(StripHi.X)), Shift.X, BoxX0, BoxX1, X0, X1);
				Cells(FMath::Max(double(FMath::Min3(A.Y, B.Y, C.Y)), double(StripLo.Y)), FMath::Min(double(FMath::Max3(A.Y, B.Y, C.Y)), double(StripHi.Y)), Shift.Y, BoxY0, BoxY1, Y0, Y1);
				for (int32 Y = Y0; Y <= Y1; Y++)
				{
					const float PY = (float(Y) + 0.5f) * float(Cm);
					const float QY = PY + Shift.Y;
					// Within 10 cm of the row: RoadMapInTriangle takes a point 1e-5 of the triangle's height outside it, 2 cm for one 2 km
					// long (the longest the grid bins); the cells a cell to spare each way.
					double SpanLo = 1.0e300;
					double SpanHi = -1.0e300;
					if (!CSCityTerraceCut_TriangleSpan(A, B, C, double(QY), 10.0, SpanLo, SpanHi)) continue;
					int32 From, To;
					Cells(SpanLo, SpanHi, Shift.X, X0, X1, From, To);
					for (int32 X = From; X <= To; X++)
					{
						const uint32 I = IndexOf(FIntPoint(X, Y));
						if (I == CSCityTerraceCut_Invalid || Road[int32(I)] != CSCityTerraceCut_Invalid) continue;
						const float PX = (float(X) + 0.5f) * float(Cm);
						const FVector2f Q(PX + Shift.X, QY);
						// RoadMapIsRoad's box, then RoadMapOnRoad's strip, then the triangle.
						if (Q.X < Box.X || Q.Y < Box.Y || Q.X > Box.Z || Q.Y > Box.W) continue;
						if (Q.X < StripLo.X || Q.Y < StripLo.Y || Q.X > StripHi.X || Q.Y > StripHi.Y) continue;
						float Z = 0.0f;
						if (CSRoad::RoadMapInTriangleCpu(Q, A, B, C, Z)) Road[int32(I)] = CSCityTerraceCut_HeightBits(Z);
					}
				}
				return true;
			});
		}
	}
}

// Whether a strip's bit is set in a record, and its two curves are the same in two (their control points' rows).
bool CSCityTerraceCut_HasStrip(const FTerraceCutRoadRecord* Record, uint32 Strip)
{
	return Record && (CSRoad::RoadMapFlagsCpu(Record->Rows) & (1u << (CSRoad::RoadMapStripShift + Strip))) != 0u;
}

bool CSCityTerraceCut_SameCurve(const FTerraceCutRoadRecord& A, const FTerraceCutRoadRecord& B, uint32 K)
{
	return FMemory::Memcmp(&A.Rows[3 + K * 3], &B.Rows[3 + K * 3], 3 * sizeof(FVector4f)) == 0;
}

// The box (world cm) round a strip's two curves' control points.
FBox2D CSCityTerraceCut_StripBox(const FTerraceCutRoadRecord& Record, const FVector2D& Origin, uint32 Left, uint32 Right)
{
	FBox2D Box(ForceInit);
	for (const uint32 K : { Left, Right })
	{
		const CSRoad::FRoadMapCpuCurve Curve = CSRoad::RoadMapCurveCpu(Record.Rows, K);
		for (const FVector3f& P : { Curve.A, Curve.B, Curve.C, Curve.D }) Box += FVector2D(double(P.X) + Origin.X, double(P.Y) + Origin.Y);
	}
	return Box;
}

// Whether a box comes within a cell of a page of Pages.
bool CSCityTerraceCut_NearPage(const FBox2D& Box, const TSet<FIntPoint>& Pages)
{
	if (!Box.bIsValid) return false;
	const double PageCm = double(TerracePageCells) * TerraceCellCm;
	const FBox2D Near = Box.ExpandBy(TerraceCellCm);
	if (!(FMath::Abs(Near.Min.X) < 1e9 && FMath::Abs(Near.Min.Y) < 1e9 && FMath::Abs(Near.Max.X) < 1e9 && FMath::Abs(Near.Max.Y) < 1e9)) return true;
	const FIntPoint From(FMath::FloorToInt32(Near.Min.X / PageCm), FMath::FloorToInt32(Near.Min.Y / PageCm));
	const FIntPoint To(FMath::FloorToInt32(Near.Max.X / PageCm), FMath::FloorToInt32(Near.Max.Y / PageCm));
	if (int64(To.X - From.X + 1) * int64(To.Y - From.Y + 1) > int64(Pages.Num()))
	{
		for (const FIntPoint& Page : Pages) if (Page.X >= From.X && Page.X <= To.X && Page.Y >= From.Y && Page.Y <= To.Y) return true;
		return false;
	}
	for (int32 Y = From.Y; Y <= To.Y; Y++) for (int32 X = From.X; X <= To.X; X++) if (Pages.Contains(FIntPoint(X, Y))) return true;
	return false;
}

// Whether a level crosses the border of page P toward P + Step (one of the four ways): it on both sides of the border at one place.
bool CSCityTerraceCut_Linked(TFunctionRef<int16(int32, int32)> CellAt, const FIntPoint& P, const FIntPoint& Step, int16 Level)
{
	const int32 N = TerracePageCells;
	for (int32 K = 0; K < N; K++)
	{
		FIntPoint A;
		if (Step.X == 1) A = FIntPoint(P.X * N + N - 1, P.Y * N + K);
		else if (Step.X == -1) A = FIntPoint(P.X * N, P.Y * N + K);
		else if (Step.Y == 1) A = FIntPoint(P.X * N + K, P.Y * N + N - 1);
		else A = FIntPoint(P.X * N + K, P.Y * N);
		const FIntPoint B = A + Step;
		if (CellAt(A.X, A.Y) == Level && CellAt(B.X, B.Y) == Level) return true;
	}
	return false;
}

// The shader's TCSquareBoxCells: 0 where the box is empty or holds more than RoadSquareBoxMost (each side tested first).
int32 CSCityTerraceCut_BoxCells(const FIntVector4& Box)
{
	const int32 Width = Box.Z - Box.X + 1;
	const int32 Height = Box.W - Box.Y + 1;
	if (Width <= 0 || Height <= 0 || Width > TerraceCut::RoadSquareBoxMost || Height > TerraceCut::RoadSquareBoxMost || Width * Height > TerraceCut::RoadSquareBoxMost) return 0;
	return Width * Height;
}
}

// The roads of a twin's layout (First pages, Size pages): each cell's road (Road, CSCityTerraceCut_Invalid none) the surface's height over its
// middle, as bits; IndexOf a world cell's index (CSCityTerraceCut_Invalid: off the layout), CellOf an index's world cell.
using FCSCityTerraceCut_Raster = TFunctionRef<void(const FIntPoint& First, const FIntPoint& Size, TFunctionRef<uint32(const FIntPoint&)> IndexOf, TFunctionRef<FIntPoint(uint32)> CellOf, TArray<uint32>& Road)>;

// The CPU's twin (CSCityTerraceCut.h): the layout of Pages, the roads over it from Raster, then the stage's 3 to 10.
static FTerraceMoved CSCityTerraceCut_Twin(TFunctionRef<int16(int32, int32)> CellAt, TConstArrayView<FIntPoint> InPages, FCSCityTerraceCut_Raster Raster, double TerraceStep, uint32 Work, int32 ReachLimit, FTerraceCutTwinExtra* OutExtra)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_CutTerracesByRoads);
	FTerraceMoved Out;
	// CityEditGpu wave 9 T8: what the stage would have flagged.
	uint32 Flags = 0;
	if (OutExtra) *OutExtra = FTerraceCutTwinExtra();
	const TArray<FIntPoint> Pages = CSCityTerraceCut_RowByRow(InPages);
	if (Pages.Num() == 0) return Out;
	// The layout, as the stage's.
	FIntPoint First = Pages[0];
	FIntPoint Last = Pages[0];
	for (const FIntPoint& Page : Pages)
	{
		First = First.ComponentMin(Page);
		Last = Last.ComponentMax(Page);
	}
	const FIntPoint Size = Last - First + FIntPoint(1, 1);
	TArray<int32> SlotTable;
	SlotTable.Init(-1, Size.X * Size.Y);
	for (int32 Slot = 0; Slot < Pages.Num(); Slot++) SlotTable[(Pages[Slot].Y - First.Y) * Size.X + (Pages[Slot].X - First.X)] = Slot;
	auto IndexOf = [&](const FIntPoint& Cell) -> uint32
	{
		const FIntPoint Page(Cell.X >> 7, Cell.Y >> 7);
		const FIntPoint At = Page - First;
		if (At.X < 0 || At.Y < 0 || At.X >= Size.X || At.Y >= Size.Y) return CSCityTerraceCut_Invalid;
		const int32 Slot = SlotTable[At.Y * Size.X + At.X];
		if (Slot < 0) return CSCityTerraceCut_Invalid;
		return uint32(Slot) * CSCityTerraceCut_PageSize + uint32(Cell.Y & 127) * 128u + uint32(Cell.X & 127);
	};
	auto CellOf = [&](uint32 I) { return Pages[int32(I >> 14)] * TerracePageCells + FIntPoint(int32(I & 127u), int32((I >> 7) & 127u)); };
	const uint32 N = uint32(Pages.Num()) * CSCityTerraceCut_PageSize;
	TArray<uint32> Class;
	Class.SetNumUninitialized(int32(N));
	for (uint32 I = 0; I < N; I++)
	{
		const FIntPoint Cell = CellOf(I);
		const uint32 Bits = uint32(uint16(CellAt(Cell.X, Cell.Y)));
		Class[int32(I)] = Bits | (Bits != CSCityTerraceCut_NoneBits ? CSCityTerraceCut_Painted : 0u);
	}

	// The roads (CityEditGpu C3, CSCityTerraceCut.h): each cell the surface's height over its middle of the road that cuts there (as bits), and
	// cut where it is the rise or more off its top.
	TArray<uint32> Road;
	Road.Init(CSCityTerraceCut_Invalid, int32(N));
	Raster(First, Size, IndexOf, CellOf, Road);
	const float Step = float(TerraceStep);
	const float Rise = float(TerraceCutRise(TerraceStep));
	// The levels as cut (each cell's bits): the cut's part first (the stage's 3 to 9), road squaring's then (10), each as Work has it.
	TArray<uint32> Final;
	Final.SetNumUninitialized(int32(N));
	for (uint32 I = 0; I < N; I++) Final[int32(I)] = Class[int32(I)] & 0xFFFFu;
	auto CutPart = [&]()
	{
		// Each painted cell under a road: touched where the surface over its middle is within the rise of its top.
		bool bAnyUntouched = false;
		for (uint32 I = 0; I < N; I++)
		{
			const uint32 Bits = Road[int32(I)];
			if ((Class[int32(I)] & CSCityTerraceCut_Painted) == 0u || Bits == CSCityTerraceCut_Invalid) continue;
			const float Z = CSCityTerraceCut_HeightOf(Bits);
			const float Top = float(CSCityTerraceCut_LevelOf(Class[int32(I)] & 0xFFFFu)) * Step;
			const float Off = FMath::Abs(Z - Top);
			Class[int32(I)] |= CSCityTerraceCut_Under | (Off < Rise ? CSCityTerraceCut_Touch : 0u);
			bAnyUntouched |= Off >= Rise;
		}
		if (!bAnyUntouched) return;
		auto Painted = [&Class](uint32 I) { return (Class[int32(I)] & CSCityTerraceCut_Painted) != 0u; };
		auto Level = [&Class](uint32 I) { return Class[int32(I)] & 0xFFFFu; };

		// The stretches: the cells of one level under roads, 4-connected (the stage's stretch passes, 3a). A stretch the road touches nowhere is cut:
		// the road runs off the level's top all along it; touched anywhere, the road runs onto that level there, and none of it is cut.
		{
			auto UnderCell = [&Class](uint32 I) { return (Class[int32(I)] & CSCityTerraceCut_Under) != 0u; };
			TArray<uint32> Stretch;
			Stretch.SetNumUninitialized(int32(N));
			for (uint32 I = 0; I < N; I++) Stretch[int32(I)] = I;
			for (uint32 I = 0; I < N; I++)
			{
				if (!UnderCell(I)) continue;
				const FIntPoint Cell = CellOf(I);
				for (const FIntPoint& Step2 : { FIntPoint(1, 0), FIntPoint(0, 1) })
				{
					const uint32 J = IndexOf(Cell + Step2);
					if (J == CSCityTerraceCut_Invalid || !UnderCell(J) || Level(J) != Level(I)) continue;
					CSCityTerraceCut_Unite(Stretch, I, J);
				}
			}
			TSet<uint32> Touched;
			for (uint32 I = 0; I < N; I++) if ((Class[int32(I)] & CSCityTerraceCut_Touch) != 0u) Touched.Add(CSCityTerraceCut_Find(Stretch, I));
			bool bAnyCut = false;
			for (uint32 I = 0; I < N; I++)
			{
				if (!UnderCell(I) || Touched.Contains(CSCityTerraceCut_Find(Stretch, I))) continue;
				Class[int32(I)] |= CSCityTerraceCut_Cut;
				bAnyCut = true;
			}
			if (!bAnyCut) return;
		}

		// Regions (one level, 4-connected) and pieces (also uncut), a set's root its least cell.
		auto PieceCell = [&Class](uint32 I) { return (Class[int32(I)] & (CSCityTerraceCut_Painted | CSCityTerraceCut_Cut)) == CSCityTerraceCut_Painted; };
		TArray<uint32> Region;
		TArray<uint32> Piece;
		Region.SetNumUninitialized(int32(N));
		Piece.SetNumUninitialized(int32(N));
		for (uint32 I = 0; I < N; I++)
		{
			Region[int32(I)] = I;
			Piece[int32(I)] = I;
		}
		for (uint32 I = 0; I < N; I++)
		{
			if (!Painted(I)) continue;
			const FIntPoint Cell = CellOf(I);
			for (const FIntPoint& Step2 : { FIntPoint(1, 0), FIntPoint(0, 1) })
			{
				const uint32 J = IndexOf(Cell + Step2);
				if (J == CSCityTerraceCut_Invalid || !Painted(J) || Level(J) != Level(I)) continue;
				CSCityTerraceCut_Unite(Region, I, J);
				if (PieceCell(I) && PieceCell(J)) CSCityTerraceCut_Unite(Piece, I, J);
			}
		}
		TArray<uint32> Area;
		Area.Init(0u, int32(N));
		for (uint32 I = 0; I < N; I++)
		{
			if (!Painted(I)) continue;
			Region[int32(I)] = CSCityTerraceCut_Find(Region, I);
			if (!PieceCell(I)) continue;
			Piece[int32(I)] = CSCityTerraceCut_Find(Piece, I);
			Area[int32(Piece[int32(I)])]++;
		}
		// A region's most area and the least root with it: the piece kept.
		TMap<uint32, TPair<uint32, uint32>> Best;
		for (uint32 I = 0; I < N; I++)
		{
			if (!PieceCell(I) || Piece[int32(I)] != I) continue;
			TPair<uint32, uint32>& One = Best.FindOrAdd(Region[int32(I)], TPair<uint32, uint32>(0u, CSCityTerraceCut_Invalid));
			if (Area[int32(I)] > One.Key || (Area[int32(I)] == One.Key && I < One.Value)) One = TPair<uint32, uint32>(Area[int32(I)], I);
		}
		TSet<uint32> HasDrop;
		TMap<uint32, uint32> Pick;
		TMap<uint32, TMap<uint32, uint32>> Votes;
		for (uint32 I = 0; I < N; I++)
		{
			if (!PieceCell(I) || Piece[int32(I)] != I) continue;
			if (Best.FindChecked(Region[int32(I)]).Value == I) continue;
			HasDrop.Add(Region[int32(I)]);
			Votes.Add(I);
		}
		if (Votes.Num() == 0) return;
		// CityEditGpu wave 9 T8: a region that goes on past the layout (a cell beside one of its cells off the layout painted its level: the
		// stage's TCRunsOffLayout) with a piece dropped flags the stage (FlagEdge).
		{
			TSet<uint32> Edge;
			for (uint32 I = 0; I < N; I++)
			{
				if (!Painted(I)) continue;
				const FIntPoint Cell = CellOf(I);
				for (const FIntPoint& Step2 : { FIntPoint(1, 0), FIntPoint(-1, 0), FIntPoint(0, 1), FIntPoint(0, -1) })
				{
					const FIntPoint Beside = Cell + Step2;
					if (IndexOf(Beside) != CSCityTerraceCut_Invalid || uint32(uint16(CellAt(Beside.X, Beside.Y))) != Level(I)) continue;
					Edge.Add(Region[int32(I)]);
					break;
				}
			}
			for (const uint32 R : HasDrop) if (Edge.Contains(R)) Flags |= TerraceCut::FlagEdge;
		}
		// Each dropped piece's sides facing another region or no terrace, by the level beyond; the level most face, a painted one before none, then
		// the lower.
		const FIntPoint Around[4] = { FIntPoint(1, 0), FIntPoint(-1, 0), FIntPoint(0, 1), FIntPoint(0, -1) };
		for (uint32 I = 0; I < N; I++)
		{
			if (!PieceCell(I)) continue;
			TMap<uint32, uint32>* Sides = Votes.Find(Piece[int32(I)]);
			if (!Sides) continue;
			const FIntPoint Cell = CellOf(I);
			for (const FIntPoint& Step2 : Around)
			{
				const uint32 J = IndexOf(Cell + Step2);
				uint32 Bits = CSCityTerraceCut_NoneBits;
				if (J != CSCityTerraceCut_Invalid && Painted(J))
				{
					if (Level(J) == Level(I)) continue;
					Bits = Level(J);
				}
				Sides->FindOrAdd(Bits)++;
			}
		}
		for (const TPair<uint32, TMap<uint32, uint32>>& Pair : Votes)
		{
			bool bAny = false;
			bool bBestPainted = false;
			uint32 BestSides = 0;
			int32 BestLevel = 0;
			uint32 BestBits = 0;
			for (const TPair<uint32, uint32>& Side : Pair.Value)
			{
				const bool bPaintedLevel = Side.Key != CSCityTerraceCut_NoneBits;
				const int32 One = CSCityTerraceCut_LevelOf(Side.Key);
				bool bBetter = !bAny;
				if (bAny && bPaintedLevel != bBestPainted) bBetter = bPaintedLevel;
				else if (bAny) bBetter = Side.Value > BestSides || (Side.Value == BestSides && One < BestLevel);
				if (!bBetter) continue;
				bAny = true;
				bBestPainted = bPaintedLevel;
				BestSides = Side.Value;
				BestLevel = One;
				BestBits = Side.Key;
			}
			// A piece with no side beyond its region (the road all round it) is kept as it is.
			if (bAny) Pick.Add(Pair.Key, BestBits);
		}
		// The dropped pieces' cells, and each cut cell of a region with one dropped with the piece nearest along its row and column.
		for (uint32 I = 0; I < N; I++)
		{
			if (!Painted(I)) continue;
			const FIntPoint Cell = CellOf(I);
			if (PieceCell(I))
			{
				if (const uint32* Bits = Pick.Find(Piece[int32(I)])) Final[int32(I)] = *Bits;
				continue;
			}
			const uint32 R = Region[int32(I)];
			if (!HasDrop.Contains(R)) continue;
			const uint32 Kept = Best.FindChecked(R).Value;
			uint32 Near = CSCityTerraceCut_Invalid;
			int32 NearAt = TerraceCut::ShareReach + 1;
			for (const FIntPoint& Step2 : Around)
			{
				for (int32 S = 1; S <= TerraceCut::ShareReach; S++)
				{
					const uint32 J = IndexOf(Cell + Step2 * S);
					if (J == CSCityTerraceCut_Invalid || !Painted(J) || Level(J) != Level(I)) break;
					if (!PieceCell(J)) continue;
					const uint32 P = Piece[int32(J)];
					if (S < NearAt || (S == NearAt && P != Near && (P == Kept || (Near != Kept && P < Near))))
					{
						NearAt = S;
						Near = P;
					}
					break;
				}
			}
			if (Near == CSCityTerraceCut_Invalid) continue;
			if (const uint32* Bits = Pick.Find(Near)) Final[int32(I)] = *Bits;
		}
	};
	if ((Work & TerraceCut::WorkCut) != 0u) CutPart();
	// CityEditGpu wave 9 T8: the levels as cut, before road squaring: the cells the cut moved (the stage's TC_OUT_CUTMOVED).
	if (OutExtra) for (uint32 I = 0; I < N; I++) if (Final[int32(I)] != (Class[int32(I)] & 0xFFFFu)) OutExtra->CutMoved.Add(CellOf(I));

	// Road squaring (the stage's 10, CSCityTerraceCut.h) from the levels as cut: the crossings (10a), each one's cut worked out from the levels as
	// cut alone (10b), the cells each cut takes, the greatest key winning a cell two take (10c).
	if ((Work & TerraceCut::WorkSquare) != 0u)
	{
		const FTerraceVectorSettings Defaults;
		const float SquareWidth = float(Defaults.SquareWidth);
		const float MaxSquareCut = float(Defaults.MaxSquareCut);
		const float Tolerance = float(Defaults.Tolerance);
		const float ObliqueCos = TerraceCut::RoadSquareCos();
		auto CutLevel = [&](const FIntPoint& C) -> uint32
		{
			const uint32 I = IndexOf(C);
			return I == CSCityTerraceCut_Invalid ? CSCityTerraceCut_NoneBits : (Final[int32(I)] & 0xFFFFu);
		};
		auto RoadAt = [&](const FIntPoint& C)
		{
			const uint32 I = IndexOf(C);
			return I != CSCityTerraceCut_Invalid && Road[int32(I)] != CSCityTerraceCut_Invalid;
		};
		auto ClassAt = [&](const FIntPoint& C, bool bRoad) -> uint32 { return bRoad ? (RoadAt(C) ? 1u : 0u) : CutLevel(C); };
		auto NextSide = [&](FIntPoint& P, uint32& K, uint32 X, uint32 Y, bool bRoad)
		{
			const FIntPoint E = P + CSCityTerraceCut_WayOf(K);
			const FIntPoint LC = CSCityTerraceCut_LeftCell(E, K);
			const FIntPoint RC = CSCityTerraceCut_RightCell(E, K);
			if (bRoad && (IndexOf(LC) == CSCityTerraceCut_Invalid || IndexOf(RC) == CSCityTerraceCut_Invalid)) return false;
			const uint32 AL = ClassAt(LC, bRoad);
			const uint32 AR = ClassAt(RC, bRoad);
			if ((AL != X && AL != Y) || (AR != X && AR != Y) || (AL == Y && AR == X)) return false;
			P = E;
			if (AL == Y) K = (K + 1u) & 3u;
			else if (AR == X) K = (K + 3u) & 3u;
			return true;
		};
		auto CornerOnRoad = [&](const FIntPoint& Q) { return RoadAt(Q + FIntPoint(-1, -1)) || RoadAt(Q + FIntPoint(0, -1)) || RoadAt(Q + FIntPoint(-1, 0)) || RoadAt(Q); };
		// CityEditGpu wave 9 T8: a box past a bounded stage's reach (the shader's TCPastReach).
		auto PastReach = [ReachLimit](const FIntPoint& T, const FIntVector4& Box)
		{
			if (ReachLimit <= 0) return false;
			const int32 R = FMath::Min(ReachLimit, 65536);
			return T.X - Box.X > R || Box.Z - T.X > R || T.Y - Box.Y > R || Box.W - T.Y > R;
		};

		// 10a. The crossings, by cell in the layout's order (the GPU lists them in any order; nothing depends on it).
		struct FCross
		{
			FIntPoint T;
			uint32 K = 0;
			uint32 Key = 0;
		};
		TArray<FCross> Crossings;
		auto FindSide = [&](uint32 I, const FIntPoint& Cell, uint32 Side)
		{
			const FIntPoint P0 = Side == 0u ? Cell + FIntPoint(1, 0) : (Side == 1u ? Cell + FIntPoint(0, 1) : Cell);
			const uint32 K = (Side == 0u || Side == 2u) ? 1u : 0u;
			const FIntPoint A = CSCityTerraceCut_LeftCell(P0, K);
			const FIntPoint B = CSCityTerraceCut_RightCell(P0, K);
			if (RoadAt(A) || RoadAt(B) || CutLevel(A) == CutLevel(B)) return;
			const FIntPoint P1 = P0 + CSCityTerraceCut_WayOf(K);
			const bool bStart = CornerOnRoad(P0);
			if (bStart == CornerOnRoad(P1)) return;
			Crossings.Add({ bStart ? P0 : P1, bStart ? K : ((K + 2u) & 3u), I * 4u + Side });
		};
		for (uint32 I = 0; I < N; I++)
		{
			const FIntPoint Cell = CellOf(I);
			FindSide(I, Cell, 0u);
			FindSide(I, Cell, 1u);
			if (IndexOf(Cell + FIntPoint(-1, 0)) == CSCityTerraceCut_Invalid) FindSide(I, Cell, 2u);
			if (IndexOf(Cell + FIntPoint(0, -1)) == CSCityTerraceCut_Invalid) FindSide(I, Cell, 3u);
		}

		// 10b. A crossing's cut (the shader's TCSquareCutCS, step for step).
		auto CutOf = [&](const FCross& Cross) -> FCSCityTerraceCut_SquareCut
		{
			FCSCityTerraceCut_SquareCut Cut;
			FIntPoint Pts[CSCityTerraceCut_Pts];
			const FIntPoint T = Cross.T;
			const uint32 X = CutLevel(CSCityTerraceCut_LeftCell(T, Cross.K));
			const uint32 Y = CutLevel(CSCityTerraceCut_RightCell(T, Cross.K));
			// The level's edge.
			FIntPoint P = T;
			uint32 K = Cross.K;
			Pts[0] = (P - T) * 2 + CSCityTerraceCut_WayOf(K);
			uint32 NE = 1;
			for (uint32 S = 1; S < TerraceCut::RoadSquareSideMost; S++)
			{
				FIntPoint NP = P;
				uint32 NK = K;
				if (!NextSide(NP, NK, X, Y, false)) break;
				if (RoadAt(CSCityTerraceCut_LeftCell(NP, NK)) || RoadAt(CSCityTerraceCut_RightCell(NP, NK))) break;
				Pts[NE] = (NP - T) * 2 + CSCityTerraceCut_WayOf(NK);
				FVector2f M;
				FVector2f V;
				float Worst = 0.0f;
				CSCityTerraceCut_FitLine(Pts, 0, NE + 1, 0, 0, M, V, Worst);
				if (Worst > 2.0f * Tolerance + TerraceCut::RoadSquareTie) break;
				P = NP;
				K = NK;
				NE++;
			}
			if (NE < TerraceCut::RoadSquareSideLeast) return Cut;
			FVector2f MidE;
			FVector2f DirE;
			float WorstE = 0.0f;
			CSCityTerraceCut_FitLine(Pts, 0, NE, 0, 0, MidE, DirE, WorstE);
			// The road's edge: its two sides at the corner, walked away from it.
			uint32 Found = 0;
			uint32 KA = 0;
			uint32 KB = 0;
			for (uint32 J = 0; J < 4u; J++)
			{
				const FIntPoint LC = CSCityTerraceCut_LeftCell(T, J);
				const FIntPoint RC = CSCityTerraceCut_RightCell(T, J);
				if (IndexOf(LC) == CSCityTerraceCut_Invalid || IndexOf(RC) == CSCityTerraceCut_Invalid || RoadAt(LC) == RoadAt(RC)) continue;
				if (Found == 0u) KA = J;
				else KB = J;
				Found++;
			}
			if (Found != 2u) return Cut;
			uint32 NA = 0;
			uint32 NB = 0;
			for (uint32 Walker = 0; Walker < 2u; Walker++)
			{
				const uint32 First = Walker == 0u ? CSCityTerraceCut_PtsA : CSCityTerraceCut_PtsB;
				uint32 KK = Walker == 0u ? KA : KB;
				FIntPoint Q = T;
				const uint32 RX = RoadAt(CSCityTerraceCut_LeftCell(T, KK)) ? 1u : 0u;
				Pts[First] = (Q - T) * 2 + CSCityTerraceCut_WayOf(KK);
				uint32 Count = 1;
				for (uint32 S = 1; S < TerraceCut::RoadSquareEdgeMost; S++)
				{
					if (!NextSide(Q, KK, RX, 1u - RX, true)) break;
					Pts[First + Count] = (Q - T) * 2 + CSCityTerraceCut_WayOf(KK);
					Count++;
				}
				if (Walker == 0u) NA = Count;
				else NB = Count;
			}
			FVector2f MidR(0.0f, 0.0f);
			FVector2f DirR(0.0f, 0.0f);
			uint32 TA = 0;
			uint32 TB = 0;
			bool bEdge = false;
			for (uint32 Take = TerraceCut::RoadSquareEdgeMost; Take > 0u && !bEdge; Take--)
			{
				TA = FMath::Min(Take, NA);
				TB = FMath::Min(Take, NB);
				if (TA + TB < TerraceCut::RoadSquareEdgeLeast) break;
				float Worst = 0.0f;
				CSCityTerraceCut_FitLine(Pts, CSCityTerraceCut_PtsA, TA, CSCityTerraceCut_PtsB, TB, MidR, DirR, Worst);
				bEdge = Worst <= 2.0f * Tolerance + TerraceCut::RoadSquareTie;
			}
			if (!bEdge) return Cut;
			// Cells from the corner: the edge's way out, across the road's edge into the road (Nn), along it into the acute side (U).
			const FVector2f Me(MidE.X * 0.5f, MidE.Y * 0.5f);
			const FVector2f Mr(MidR.X * 0.5f, MidR.Y * 0.5f);
			const FIntPoint Way = Pts[NE - 1] - Pts[0];
			FVector2f De = DirE;
			const float OutX = De.X * float(Way.X);
			const float OutY = De.Y * float(Way.Y);
			if (OutX + OutY < 0.0f) De = -De;
			FVector2f Nn(-DirR.Y, DirR.X);
			const float NeX = Nn.X * De.X;
			const float NeY = Nn.Y * De.Y;
			if (NeX + NeY > 0.0f) Nn = -Nn;
			const float DrX = De.X * DirR.X;
			const float DrY = De.Y * DirR.Y;
			const FVector2f U = DrX + DrY >= 0.0f ? DirR : -DirR;
			const float CosX = De.X * U.X;
			const float CosY = De.Y * U.Y;
			const float Cos = CosX + CosY;
			const float SinX = De.X * Nn.X;
			const float SinY = De.Y * Nn.Y;
			const float Sin = -(SinX + SinY);
			if (!(Cos > ObliqueCos) || !(Sin > 0.0f)) return Cut;
			// Where the lines meet, near the corner.
			const float DenA = De.X * DirR.Y;
			const float DenB = De.Y * DirR.X;
			const float Den = DenA - DenB;
			const float Gx = Mr.X - Me.X;
			const float Gy = Mr.Y - Me.Y;
			const float NumA = Gx * DirR.Y;
			const float NumB = Gy * DirR.X;
			const float Along = (NumA - NumB) / Den;
			const float CxA = De.X * Along;
			const float CyA = De.Y * Along;
			const FVector2f C(Me.X + CxA, Me.Y + CyA);
			// As the shader writes it: a NaN goes too.
			if (!(FMath::Abs(C.X) <= TerraceCut::RoadSquareNear) || !(FMath::Abs(C.Y) <= TerraceCut::RoadSquareNear)) return Cut;
			// The acute side's level and the other.
			const float LeftA = De.X * U.Y;
			const float LeftB = De.Y * U.X;
			const bool bLeft = LeftA - LeftB > 0.0f;
			const uint32 La = bLeft ? X : Y;
			const uint32 Lo = bLeft ? Y : X;
			// Only where the road stands off the acute side's top by the rise: the road there, a cell in.
			const float AtNx = Nn.X * 0.5f;
			const float AtNy = Nn.Y * 0.5f;
			const float AtUx = U.X * 0.5f;
			const float AtUy = U.Y * 0.5f;
			const float AtX = (C.X + AtNx) + AtUx;
			const float AtY = (C.Y + AtNy) + AtUy;
			const FIntPoint Probe = T + FIntPoint(int32(FMath::FloorToFloat(AtX)), int32(FMath::FloorToFloat(AtY)));
			const uint32 ProbeAt = IndexOf(Probe);
			if (ProbeAt == CSCityTerraceCut_Invalid || Road[int32(ProbeAt)] == CSCityTerraceCut_Invalid) return Cut;
			if (La != CSCityTerraceCut_NoneBits)
			{
				const float Z = CSCityTerraceCut_HeightOf(Road[int32(ProbeAt)]);
				const float Top = float(CSCityTerraceCut_LevelOf(La)) * Step;
				const float Off = FMath::Abs(Z - Top);
				if (Off < Rise) return Cut;
			}
			// How far the edge's fitted sides and the road's edge's run go on from where they meet.
			float Le = 0.0f;
			for (uint32 J = 0; J < NE; J++)
			{
				const float Ax = float(Pts[J].X) * 0.5f - C.X;
				const float Ay = float(Pts[J].Y) * 0.5f - C.Y;
				const float Px = Ax * De.X;
				const float Py = Ay * De.Y;
				Le = FMath::Max(Le, Px + Py);
			}
			float Lr = 0.0f;
			for (uint32 J = 0; J < TA + TB; J++)
			{
				const FIntPoint& Pt = Pts[J < TA ? CSCityTerraceCut_PtsA + J : CSCityTerraceCut_PtsB + (J - TA)];
				const float Ax = float(Pt.X) * 0.5f - C.X;
				const float Ay = float(Pt.Y) * 0.5f - C.Y;
				const float Px = Ax * U.X;
				const float Py = Ay * U.Y;
				Lr = FMath::Max(Lr, Px + Py);
			}
			// The tip: SquareWidth across, at most MaxSquareCut along the road, within the fitted runs.
			float W = SquareWidth;
			float D = W * Cos / Sin;
			if (D > MaxSquareCut)
			{
				D = MaxSquareCut;
				W = D * Sin / Cos;
			}
			if (W > Le * Sin)
			{
				W = Le * Sin;
				D = W * Cos / Sin;
			}
			if (D > Lr)
			{
				D = Lr;
				W = D * Sin / Cos;
			}
			// Under the road: half its depth along Nn from where the lines meet, deeper the nearer square (the shader's TC_RS_DEEP_*).
			int32 Samples = 0;
			for (int32 J = 0; J < TerraceCut::RoadSquareDeepSamples; J++)
			{
				const float Depth = 0.25f + 0.5f * float(J);
				const float SxN = Nn.X * Depth;
				const float SyN = Nn.Y * Depth;
				const FIntPoint Cell = T + FIntPoint(int32(FMath::FloorToFloat(C.X + SxN)), int32(FMath::FloorToFloat(C.Y + SyN)));
				if (!RoadAt(Cell)) break;
				Samples++;
			}
			Cut.C = C;
			Cut.U = U;
			Cut.N = Nn;
			Cut.Sin = Sin;
			Cut.Cos = Cos;
			const float Steep = TerraceCut::RoadSquareDeepSlope * Sin / Cos;
			Cut.Deep = FMath::Min(0.25f * float(Samples), FMath::Max(TerraceCut::RoadSquareDeepLeast, FMath::Min(TerraceCut::RoadSquareDeepMost, Steep)));
			Cut.La = La;
			Cut.Lo = Lo;
			// Another level in the way off the road: halved.
			auto Clear = [&]()
			{
				const float Least = (-Cut.Cos * Cut.Deep) / Cut.Sin;
				const FIntVector4 Box = CSCityTerraceCut_BoxOf(T, Cut, Least);
				if (CSCityTerraceCut_BoxCells(Box) == 0) return false;
				for (int32 BY = Box.Y; BY <= Box.W; BY++)
				{
					for (int32 BX = Box.X; BX <= Box.Z; BX++)
					{
						const FIntPoint Cell(BX, BY);
						if (RoadAt(Cell)) continue;
						const uint32 Level = CutLevel(Cell);
						if (Level == La || Level == Lo) continue;
						if (CSCityTerraceCut_Takes(float(Cell.X - T.X) + 0.5f, float(Cell.Y - T.Y) + 0.5f, Cut, 0.0f)) return false;
					}
				}
				return true;
			};
			bool bClear = false;
			for (int32 H = 0; H <= TerraceCut::RoadSquareHalvings && !bClear; H++)
			{
				if (W < TerraceCut::RoadSquareMinPiece) return Cut;
				Cut.D = D;
				Cut.W = W;
				// CityEditGpu wave 9 T8: what the first test reads past a bounded stage's reach: flagged.
				if (H == 0 && ReachLimit > 0)
				{
					const float Least0 = (-Cut.Cos * Cut.Deep) / Cut.Sin;
					if (PastReach(T, CSCityTerraceCut_BoxOf(T, Cut, Least0))) Flags |= TerraceCut::FlagReach;
				}
				bClear = Clear();
				if (bClear) break;
				W *= 0.5f;
				D *= 0.5f;
			}
			if (!bClear) return Cut;
			const float Least = (-TerraceCut::RoadSquareMargin - Cut.Cos * Cut.Deep) / Cut.Sin;
			const FIntVector4 Box = CSCityTerraceCut_BoxOf(T, Cut, Least);
			if (CSCityTerraceCut_BoxCells(Box) == 0) return Cut;
			if (PastReach(T, Box)) Flags |= TerraceCut::FlagReach;
			Cut.Box = Box;
			Cut.bOk = true;
			return Cut;
		};
		TArray<FCSCityTerraceCut_SquareCut> Cuts;
		Cuts.Reserve(Crossings.Num());
		for (const FCross& Cross : Crossings) Cuts.Add(CutOf(Cross));

		// 10c. The cells each cut takes, marked with the greatest key; then each cell to the level of the cut that won it.
		TArray<uint32> Win;
		Win.Init(0u, int32(N));
		for (int32 X = 0; X < Crossings.Num(); X++)
		{
			const FCSCityTerraceCut_SquareCut& Cut = Cuts[X];
			if (!Cut.bOk) continue;
			const FIntPoint T = Crossings[X].T;
			for (int32 BY = Cut.Box.Y; BY <= Cut.Box.W; BY++)
			{
				for (int32 BX = Cut.Box.X; BX <= Cut.Box.Z; BX++)
				{
					const uint32 I = IndexOf(FIntPoint(BX, BY));
					if (I == CSCityTerraceCut_Invalid || (Final[int32(I)] & 0xFFFFu) != Cut.La) continue;
					if (CSCityTerraceCut_Takes(float(BX - T.X) + 0.5f, float(BY - T.Y) + 0.5f, Cut, TerraceCut::RoadSquareMargin)) Win[int32(I)] = FMath::Max(Win[int32(I)], Crossings[X].Key + 1u);
				}
			}
		}
		for (int32 X = 0; X < Crossings.Num(); X++)
		{
			const FCSCityTerraceCut_SquareCut& Cut = Cuts[X];
			if (!Cut.bOk) continue;
			for (int32 BY = Cut.Box.Y; BY <= Cut.Box.W; BY++)
			{
				for (int32 BX = Cut.Box.X; BX <= Cut.Box.Z; BX++)
				{
					const uint32 I = IndexOf(FIntPoint(BX, BY));
					if (I != CSCityTerraceCut_Invalid && Win[int32(I)] == Crossings[X].Key + 1u) Final[int32(I)] = Cut.Lo;
				}
			}
		}
	}

	// The cells whose level now is not as painted.
	for (uint32 I = 0; I < N; I++) if (Final[int32(I)] != (Class[int32(I)] & 0xFFFFu)) Out.Add(CellOf(I), int16(uint16(Final[int32(I)])));
	if (OutExtra) OutExtra->Flags = Flags;
	return Out;
}

FTerraceMoved CutTerracesByRoads(TFunctionRef<int16(int32, int32)> CellAt, TConstArrayView<FIntPoint> InPages, const FTerraceCutRoads& Roads, double TerraceStep, uint32 Work, int32 ReachLimit, FTerraceCutTwinExtra* OutExtra)
{
	if (Roads.NumRoads() == 0)
	{
		if (OutExtra) *OutExtra = FTerraceCutTwinExtra();
		return FTerraceMoved();
	}
	return CSCityTerraceCut_Twin(CellAt, InPages, [&Roads](const FIntPoint& First, const FIntPoint& Size, TFunctionRef<uint32(const FIntPoint&)> IndexOf, TFunctionRef<FIntPoint(uint32)>, TArray<uint32>& Road)
	{
		CSCityTerraceCut_MapRoads(Roads, First, Size, IndexOf, Road);
	}, TerraceStep, Work, ReachLimit, OutExtra);
}

TMap<FIntPoint, float> TerraceCutRoadCellsForTest(TConstArrayView<FIntPoint> InPages, const FTerraceCutRoads& Roads)
{
	TMap<FIntPoint, float> Out;
	const TArray<FIntPoint> Pages = CSCityTerraceCut_RowByRow(InPages);
	if (Pages.Num() == 0) return Out;
	FIntPoint First = Pages[0];
	FIntPoint Last = Pages[0];
	for (const FIntPoint& Page : Pages)
	{
		First = First.ComponentMin(Page);
		Last = Last.ComponentMax(Page);
	}
	const FIntPoint Size = Last - First + FIntPoint(1, 1);
	TArray<int32> SlotTable;
	SlotTable.Init(-1, Size.X * Size.Y);
	for (int32 Slot = 0; Slot < Pages.Num(); Slot++) SlotTable[(Pages[Slot].Y - First.Y) * Size.X + (Pages[Slot].X - First.X)] = Slot;
	auto IndexOf = [&](const FIntPoint& Cell) -> uint32
	{
		const FIntPoint At = FIntPoint(Cell.X >> 7, Cell.Y >> 7) - First;
		if (At.X < 0 || At.Y < 0 || At.X >= Size.X || At.Y >= Size.Y) return CSCityTerraceCut_Invalid;
		const int32 Slot = SlotTable[At.Y * Size.X + At.X];
		return Slot < 0 ? CSCityTerraceCut_Invalid : uint32(Slot) * CSCityTerraceCut_PageSize + uint32(Cell.Y & 127) * 128u + uint32(Cell.X & 127);
	};
	TArray<uint32> Road;
	Road.Init(CSCityTerraceCut_Invalid, Pages.Num() * int32(CSCityTerraceCut_PageSize));
	CSCityTerraceCut_MapRoads(Roads, First, Size, IndexOf, Road);
	for (int32 I = 0; I < Road.Num(); I++) if (Road[I] != CSCityTerraceCut_Invalid) Out.Add(Pages[I >> 14] * TerracePageCells + FIntPoint(I & 127, (I >> 7) & 127), CSCityTerraceCut_HeightOf(Road[I]));
	return Out;
}

int32 FTerraceCutRoads::NumRoads() const
{
	int32 Count = 0;
	for (const FTerraceCutRoadsNet& Net : Nets) Count += Net.NumRoads;
	return Count;
}

TSharedRef<const FTerraceCutRoads> MakeTerraceCutRoads(TConstArrayView<FTerraceCutNetIn> Nets, const FTerraceCutRoads* Last)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_MakeTerraceCutRoads);
	const TSharedRef<FTerraceCutRoads> Out = MakeShared<FTerraceCutRoads>();
	for (const FTerraceCutNetIn& In : Nets)
	{
		if (!In.Map) continue;
		const CSRoad::FRoadMapMirror& Mirror = In.Map->GetMirror();
		FTerraceCutRoadsNet& Net = Out->Nets.AddDefaulted_GetRef();
		Net.Who = In.Who;
		Net.Serial = Mirror.Serial;
		Net.Origin = Mirror.Origin;
		const int32 Slots = int32(Mirror.RoadSlots);
		Net.Slots.SetNum(Slots);
		// The same network's roads before, of the same map.
		const FTerraceCutRoadsNet* Was = nullptr;
		if (Last) for (const FTerraceCutRoadsNet& One : Last->Nets) if (One.Who == In.Who && (One.Serial >> 32) == (Mirror.Serial >> 32) && One.Origin == Mirror.Origin) Was = &One;
		// The slots to look at: every one, or (the map's change log since) those whose record before or now lies in a box it logged.
		TBitArray<> Look(Was == nullptr, Slots);
		if (Was)
		{
			for (int32 Slot = 0; Slot < FMath::Min(Slots, Was->Slots.Num()); Slot++) Net.Slots[Slot] = Was->Slots[Slot];
			if (Was->Serial != Mirror.Serial)
			{
				const CSRoad::FRoadMapChanges Changes = In.Map->ChangesSince(Was->Serial);
				if (Changes.bAll) Look.Init(true, Slots);
				else
				{
					TArray<uint32> Found;
					for (const FBox2D& Box : Changes.Boxes)
					{
						Found.Reset();
						Mirror.RoadsIn(Box, Found);
						for (const uint32 Slot : Found) if (int32(Slot) < Slots) Look[int32(Slot)] = true;
						for (int32 Slot = 0; Slot < FMath::Min(Slots, Was->Slots.Num()); Slot++) if (Was->Slots[Slot] && CSCityTerraceCut_RecordBox(*Was->Slots[Slot], Was->Origin).Intersect(Box)) Look[Slot] = true;
					}
					// Slots past those before: only those the log names can hold a road (any other is left empty).
				}
			}
		}
		for (int32 Slot = 0; Slot < Slots; Slot++)
		{
			if (!Look[Slot]) continue;
			const FVector4f* Record = CSRoad::RoadMapRecordCpu(Mirror, uint32(Slot));
			const uint32 Flags = Record ? CSRoad::RoadMapFlagsCpu(Record) : 0u;
			const bool bCuts = Record && (Flags & CSRoad::RoadMapFlag::Valid) != 0u && (Flags & (CSRoad::RoadMapFlag::Elevated | CSRoad::RoadMapFlag::Tunnel)) == 0u && CSRoad::RoadMapIsBinnedCpu(Record[1]);
			if (!bCuts)
			{
				Net.Slots[Slot].Reset();
				continue;
			}
			const FTerraceCutRoadRecord* Before = Net.Slots[Slot].Get();
			if (Before && FMemory::Memcmp(Before->Rows, Record, sizeof(Before->Rows)) == 0) continue;
			const TSharedRef<FTerraceCutRoadRecord> Copy = MakeShared<FTerraceCutRoadRecord>();
			FMemory::Memcpy(Copy->Rows, Record, sizeof(Copy->Rows));
			Net.Slots[Slot] = Copy;
		}
		// How many cut, and how many the grid bins nowhere (the field warns of those once).
		for (int32 Slot = 0; Slot < Slots; Slot++)
		{
			if (Net.Slots[Slot])
			{
				Net.NumRoads++;
				continue;
			}
			const FVector4f* Record = CSRoad::RoadMapRecordCpu(Mirror, uint32(Slot));
			const uint32 Flags = Record ? CSRoad::RoadMapFlagsCpu(Record) : 0u;
			if (Record && (Flags & CSRoad::RoadMapFlag::Valid) != 0u && (Flags & (CSRoad::RoadMapFlag::Elevated | CSRoad::RoadMapFlag::Tunnel)) == 0u && !CSRoad::RoadMapIsBinnedCpu(Record[1])) Net.NumUnbinned++;
		}
	}
	return Out;
}

void AddTerraceCutRoadsForTest(FTerraceCutRoads& Out, const FString& Who, const FVector2D& Origin, CSRoad::FRoadMapSerial Serial, TConstArrayView<TArray<FVector4f>> Records)
{
	FTerraceCutRoadsNet& Net = Out.Nets.AddDefaulted_GetRef();
	Net.Who = Who;
	Net.Serial = Serial;
	Net.Origin = Origin;
	Net.Slots.SetNum(Records.Num());
	for (int32 Slot = 0; Slot < Records.Num(); Slot++)
	{
		const TArray<FVector4f>& Rows = Records[Slot];
		if (Rows.Num() < int32(CSRoad::RoadMapRoadStride)) continue;
		const uint32 Flags = CSRoad::RoadMapFlagsCpu(Rows.GetData());
		if ((Flags & CSRoad::RoadMapFlag::Valid) == 0u || (Flags & (CSRoad::RoadMapFlag::Elevated | CSRoad::RoadMapFlag::Tunnel)) != 0u || !CSRoad::RoadMapIsBinnedCpu(Rows[1])) continue;
		const TSharedRef<FTerraceCutRoadRecord> Copy = MakeShared<FTerraceCutRoadRecord>();
		FMemory::Memcpy(Copy->Rows, Rows.GetData(), sizeof(Copy->Rows));
		Net.Slots[Slot] = Copy;
		Net.NumRoads++;
	}
}

bool ChangedRoadsBox(const FTerraceCutRoads& Old, const FTerraceCutRoads& New, const TSet<FIntPoint>& Pages, FBox2D& OutBox, TArray<FIntPoint>* OutSlots)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_ChangedRoadsBox);
	OutBox = FBox2D(ForceInit);
	if (OutSlots) OutSlots->Reset();
	if (Old.Nets.Num() != New.Nets.Num()) return false;
	for (int32 Index = 0; Index < Old.Nets.Num(); Index++)
	{
		const FTerraceCutRoadsNet& A = Old.Nets[Index];
		const FTerraceCutRoadsNet& B = New.Nets[Index];
		if (A.Who != B.Who || (A.Serial >> 32) != (B.Serial >> 32) || A.Origin != B.Origin) return false;
		const int32 Slots = FMath::Max(A.Slots.Num(), B.Slots.Num());
		for (int32 Slot = 0; Slot < Slots; Slot++)
		{
			const FTerraceCutRoadRecord* Was = A.Slots.IsValidIndex(Slot) ? A.Slots[Slot].Get() : nullptr;
			const FTerraceCutRoadRecord* Now = B.Slots.IsValidIndex(Slot) ? B.Slots[Slot].Get() : nullptr;
			if (Was == Now || (Was && Now && FMemory::Memcmp(Was->Rows, Now->Rows, sizeof(Was->Rows)) == 0)) continue;
			// Each strip either has, not the same in both: its curves' boxes as they were and are.
			bool bChanged = false;
			for (uint32 Strip = 0; Strip < CSRoad::RoadMapStrips; Strip++)
			{
				const bool bWas = CSCityTerraceCut_HasStrip(Was, Strip);
				const bool bNow = CSCityTerraceCut_HasStrip(Now, Strip);
				if (!bWas && !bNow) continue;
				uint32 Left = 0;
				uint32 Right = 0;
				CSRoad::RoadMapStripCurvesCpu(Strip, Left, Right);
				if (bWas && bNow && CSCityTerraceCut_SameCurve(*Was, *Now, Left) && CSCityTerraceCut_SameCurve(*Was, *Now, Right)) continue;
				bChanged = true;
				if (bWas)
				{
					const FBox2D Box = CSCityTerraceCut_StripBox(*Was, A.Origin, Left, Right);
					if (CSCityTerraceCut_NearPage(Box, Pages)) OutBox += Box;
				}
				if (bNow)
				{
					const FBox2D Box = CSCityTerraceCut_StripBox(*Now, B.Origin, Left, Right);
					if (CSCityTerraceCut_NearPage(Box, Pages)) OutBox += Box;
				}
			}
			if (bChanged && OutSlots) OutSlots->Add(FIntPoint(Index, Slot));
		}
	}
	return true;
}

bool BoundTerraceCut(TFunctionRef<int16(int32, int32)> CellAt, TFunctionRef<void(const FIntPoint&, TArray<int16>&)> CutLevelsIn, const FTerraceCutBoundIn& In, FTerraceCutBound& Out, FString* OutWhy)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_BoundTerraceCut);
	Out = FTerraceCutBound();
	auto Fail = [OutWhy](const TCHAR* Why)
	{
		if (OutWhy) *OutWhy = Why;
		return false;
	};
	const FBox2D& Changed = In.Changed;
	if (!Changed.bIsValid || In.Pages.Num() == 0) return Fail(TEXT("no road changed over a painted page"));
	if (!(FMath::Abs(Changed.Min.X) < 1e9 && FMath::Abs(Changed.Min.Y) < 1e9 && FMath::Abs(Changed.Max.X) < 1e9 && FMath::Abs(Changed.Max.Y) < 1e9)) return Fail(TEXT("the box of the roads changed is out of reach"));
	TSet<FIntPoint> Pool;
	Pool.Append(In.Pages);
	const int32 MostPages = CSCityTerraceCut_MostPages(Pool, In.MostPages, In.MostShare);
	if (MostPages <= 0) return Fail(TEXT("too few pages to bound"));
	const int32 Cells = TerracePageCells;
	const double Cm = TerraceCellCm;
	// The cells over the box and one round them, and the pages over those (each painted one a seed).
	const FIntPoint Lo(FMath::FloorToInt32(Changed.Min.X / Cm) - 1, FMath::FloorToInt32(Changed.Min.Y / Cm) - 1);
	const FIntPoint Hi(FMath::FloorToInt32(Changed.Max.X / Cm) + 1, FMath::FloorToInt32(Changed.Max.Y / Cm) + 1);
	const FIntPoint PageLo(CSCityTerraceCut_FloorDiv(Lo.X, Cells), CSCityTerraceCut_FloorDiv(Lo.Y, Cells));
	const FIntPoint PageHi(CSCityTerraceCut_FloorDiv(Hi.X, Cells), CSCityTerraceCut_FloorDiv(Hi.Y, Cells));
	if (int64(PageHi.X - PageLo.X + 1) * int64(PageHi.Y - PageLo.Y + 1) > int64(MostPages)) return Fail(TEXT("the roads changed reach too many pages"));
	TArray<FIntPoint> Seeds;
	for (int32 Y = PageLo.Y; Y <= PageHi.Y; Y++) for (int32 X = PageLo.X; X <= PageHi.X; X++) if (Pool.Contains(FIntPoint(X, Y))) Seeds.Add(FIntPoint(X, Y));
	if (Seeds.Num() == 0) return Fail(TEXT("no painted page under the roads changed"));
	const int32 Side = TerraceCut::TileSideOf(In.TileCells);
	const int32 Twice = 2 * FMath::Clamp(In.Reach, 0, 4096);
	// A page of the zone's margins (below).
	auto Margins = [&Pool, Side, Twice](const FIntPoint& Page, TSet<FIntPoint>* OutTiles, TSet<FIntPoint>& OutLayout) { CSCityTerraceCut_Margins(Pool, Page, Side, Twice, OutTiles, OutLayout); };
	// The zone holds the seeds, so the layout holds their margins whatever else it takes: past the most pages with those alone, every page, before
	// a cell is read (the measurement of 11-25: on L_NCCornerTest the wall levels and the regions' closing, worked out only to give up here, were
	// 1.7 ms of every round of a road dragged).
	if (In.bEarly)
	{
		TSet<FIntPoint> Least;
		for (const FIntPoint& Seed : Seeds)
		{
			Margins(Seed, nullptr, Least);
			if (Least.Num() > MostPages) return Fail(TEXT("the margins of the pages under the roads changed hold too many pages"));
		}
	}
	// The levels a road stands off as a wall within those cells, as the roads were and are: their regions are closed from the seeds.
	TSet<int16> Active;
	if (!In.OldRoads || !In.NewRoads) return Fail(TEXT("the roads the cut was worked out with are not known"));
	// CityEditGpu C3: the roads now, every one; and those that changed as they were (the others are the same in both).
	CSCityTerraceCut_WallLevelsMap(CellAt, *In.NewRoads, nullptr, Lo, Hi, In.TerraceStep, Active);
	CSCityTerraceCut_WallLevelsMap(CellAt, *In.OldRoads, &In.ChangedSlots, Lo, Hi, In.TerraceStep, Active);
	TMap<int16, TSet<FIntPoint>> Closed;
	TArray<TPair<FIntPoint, int16>> Asked;
	for (const int16 Level : Active)
	{
		Closed.Add(Level);
		for (const FIntPoint& Seed : Seeds) Asked.Add(TPair<FIntPoint, int16>(Seed, Level));
	}
	static const FIntPoint Ways[4] = { FIntPoint(1, 0), FIntPoint(-1, 0), FIntPoint(0, 1), FIntPoint(0, -1) };
	TSet<FIntPoint> Layout;
	TSet<FIntPoint> Tiles;
	// The pages closed, every level's together (past the most pages the layout takes, every page), and the closings counted (a level a page: a
	// cap on the work, the borders read).
	TSet<FIntPoint> AllClosed;
	int32 ClosedPages = 0;
	for (int32 Round = 0; ; Round++)
	{
		if (Round >= 16) return Fail(TEXT("the regions to close did not settle"));
		// Each level's regions closed over the pages from where it was asked for: across every border it crosses (every region of the level
		// with a cell in a page closed is then closed whole).
		for (const TPair<FIntPoint, int16>& Ask : Asked)
		{
			TSet<FIntPoint>& Set = Closed.FindOrAdd(Ask.Value);
			if (Set.Contains(Ask.Key)) continue;
			TArray<FIntPoint> Queue = { Ask.Key };
			Set.Add(Ask.Key);
			while (Queue.Num() > 0)
			{
				const FIntPoint Page = Queue.Pop(EAllowShrinking::No);
				AllClosed.Add(Page);
				if (++ClosedPages > 16 * MostPages || AllClosed.Num() > MostPages) return Fail(TEXT("the regions to close hold too many pages"));
				for (const FIntPoint& Way : Ways)
				{
					const FIntPoint Next = Page + Way;
					if (!Pool.Contains(Next) || Set.Contains(Next) || !CSCityTerraceCut_Linked(CellAt, Page, Way, Ask.Value)) continue;
					Set.Add(Next);
					Queue.Add(Next);
				}
			}
		}
		Asked.Reset();
		// The zone (the seeds and the walls' levels' closed pages); the tiles compared (within twice the reach of it); the layout: the pages two
		// tiles past those (what the vectorizer reads) and twice the reach more, with every closed page.
		TSet<FIntPoint> Zone;
		Zone.Append(Seeds);
		for (const int16 Level : Active) Zone.Append(Closed.FindChecked(Level));
		Tiles.Reset();
		Layout.Reset();
		for (const FIntPoint& Page : Zone)
		{
			Margins(Page, &Tiles, Layout);
			if (Layout.Num() > MostPages) return Fail(TEXT("the layout holds too many pages"));
		}
		// Every closed page, and the pages beside it: a dropped piece's vote reads the cells beside it (a region closed for a cell the cut moved
		// has no margin of its own).
		for (const TPair<int16, TSet<FIntPoint>>& Pair : Closed)
		{
			for (const FIntPoint& Page : Pair.Value)
			{
				Layout.Add(Page);
				for (const FIntPoint& Way : Ways) if (Pool.Contains(Page + Way)) Layout.Add(Page + Way);
			}
		}
		if (Layout.Num() > MostPages) return Fail(TEXT("the layout holds too many pages"));
		// Every cell in it the cut moved: its region closed too, its level from that page.
		TArray<int16> Levels;
		for (const FIntPoint& Page : Layout)
		{
			Levels.Reset();
			CutLevelsIn(Page, Levels);
			for (const int16 Level : Levels)
			{
				const TSet<FIntPoint>* Set = Closed.Find(Level);
				if (!Set || !Set->Contains(Page)) Asked.Add(TPair<FIntPoint, int16>(Page, Level));
			}
		}
		if (Asked.Num() == 0) break;
	}
	auto RowByRow = [](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; };
	Out.Pages = Layout.Array();
	Out.Pages.Sort(RowByRow);
	Out.Tiles = Tiles.Array();
	Out.Tiles.Sort(RowByRow);
	Closed.GetKeys(Out.Levels);
	Out.Levels.Sort();
	Out.Closed = ClosedPages;
	return true;
}

bool TerraceCutBoundFits(TConstArrayView<FIntPoint> Pages, int32 TileCells, int32 Reach, int32 MostPages, double MostShare)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_TerraceCutBoundFits);
	TSet<FIntPoint> Pool;
	Pool.Append(Pages);
	const int32 Most = CSCityTerraceCut_MostPages(Pool, MostPages, MostShare);
	if (Most <= 0) return false;
	const int32 Side = TerraceCut::TileSideOf(TileCells);
	const int32 Twice = 2 * FMath::Clamp(Reach, 0, 4096);
	TSet<FIntPoint> Layout;
	for (const FIntPoint& Page : Pool)
	{
		Layout.Reset();
		CSCityTerraceCut_Margins(Pool, Page, Side, Twice, nullptr, Layout);
		if (Layout.Num() <= Most) return true;
	}
	return false;
}

int32 FTerraceCutTable::Acquire(const FIntPoint& Key, bool& bOutFresh)
{
	if (const int32* Found = Slots.Find(Key))
	{
		bOutFresh = Fresh[*Found];
		return *Found;
	}
	const int32 Slot = Free.Num() > 0 ? Free.Pop(EAllowShrinking::No) : HighWater++;
	if (Fresh.Num() <= Slot) Fresh.Add(true, Slot + 1 - Fresh.Num());
	Fresh[Slot] = true;
	Slots.Add(Key, Slot);
	bOutFresh = true;
	return Slot;
}

int32 FTerraceCutTable::Find(const FIntPoint& Key) const
{
	const int32* Found = Slots.Find(Key);
	return Found ? *Found : INDEX_NONE;
}

void FTerraceCutTable::Release(const FIntPoint& Key)
{
	int32 Slot = INDEX_NONE;
	if (!Slots.RemoveAndCopyValue(Key, Slot)) return;
	Fresh[Slot] = true;
	Free.Add(Slot);
}

void FTerraceCutTable::Reset()
{
	Slots.Reset();
	Free.Reset();
	Fresh.Reset();
	HighWater = 0;
	Gen++;
}

void FTerraceCutTable::Committed(int32 Slot)
{
	if (Fresh.IsValidIndex(Slot)) Fresh[Slot] = false;
}

void FTerraceCutTable::Keys(TArray<FIntPoint>& Out) const
{
	Slots.GetKeys(Out);
}

FTerraceCutStage::FTerraceCutStage(FTerraceCutStageDesc&& InDesc)
	: D(MoveTemp(InDesc))
{
	// The layout (game thread): the painted pages row by row, a slot each.
	D.Pages = CSCityTerraceCut_RowByRow(D.Pages);
	if (D.Pages.Num() == 0) return;
	First = D.Pages[0];
	FIntPoint Last = D.Pages[0];
	for (const FIntPoint& Page : D.Pages)
	{
		First = First.ComponentMin(Page);
		Last = Last.ComponentMax(Page);
	}
	Size = Last - First + FIntPoint(1, 1);
	SlotTable.Init(-1, Size.X * Size.Y);
	for (int32 Slot = 0; Slot < D.Pages.Num(); Slot++)
	{
		SlotTable[(D.Pages[Slot].Y - First.Y) * Size.X + (D.Pages[Slot].X - First.X)] = Slot;
		SlotPages.Add(FIntVector4(D.Pages[Slot].X, D.Pages[Slot].Y, 0, 0));
	}
	// CityEditGpu C3: the road maps (a pass each map with roads).
	for (const FTerraceCutMap& Map : D.Maps) NumMapRoads += Map.Data.IsValid() ? FMath::Max(Map.NumRoads, 0) : 0;
	Result.LayoutCells = D.Pages.Num() * int32(CSCityTerraceCut_PageSize);
	bTooBig = D.Pages.Num() > TerraceCut::MostSlots;
}

FTerraceCutStage::~FTerraceCutStage()
{
	if (!Readback) return;
	ENQUEUE_RENDER_COMMAND(CSCityTerraceCutReadback)([Readback = Readback](FRHICommandListImmediate&) { delete Readback; });
}

namespace
{
FRDGBufferUAVRef CSCityTerraceCut_Buffer(FRDGBuilder& GraphBuilder, uint32 Count, const TCHAR* Name, FRDGBufferRef* OutBuffer = nullptr, bool bReadable = false, uint32 Stride = sizeof(uint32))
{
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(Stride, FMath::Max(Count, 1u));
	if (bReadable) Desc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Buffer = GraphBuilder.CreateBuffer(Desc, Name);
	if (OutBuffer) *OutBuffer = Buffer;
	return GraphBuilder.CreateUAV(Buffer);
}

template<typename TShaderClass>
void CSCityTerraceCut_Pass(FRDGBuilder& GraphBuilder, const TCHAR* Name, const FCSCityTerraceCutParams& Template, uint32 GroupsX, uint32 GroupsY)
{
	FCSCityTerraceCutParams* Params = GraphBuilder.AllocParameters<FCSCityTerraceCutParams>();
	*Params = Template;
	TShaderMapRef<TShaderClass> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityTerraceCut.%s", Name), Shader, Params, FIntVector(int32(FMath::Max(GroupsX, 1u)), int32(FMath::Max(GroupsY, 1u)), 1));
}

// A group an item, as many as 1024 a row of groups.
FIntPoint CSCityTerraceCut_Groups(uint32 Count)
{
	return FIntPoint(int32(FMath::Clamp(Count, 1u, 1024u)), int32(FMath::Max(CSCityTerraceCut_Div(Count, 1024u), 1u)));
}
}

void FTerraceCutStage::Enqueue(FRHICommandListImmediate& RHICmdList, const FTerraceTilesGpuPages& Painted, TSharedPtr<FTerraceFieldGpu>& OutCut)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_TerraceCutStage);
	GCSCityTerraceCut_Stages.fetch_add(1, std::memory_order_relaxed);
	Result.Runs++;
	SentAt = FPlatformTime::Seconds();
	// CityEditGpu C3: the serial each road map is read at (the render thread runs its updates in order: this run's graph reads the last). A map
	// no update has run on yet holds nothing and its data no serial (0): it is read at its update 0, as the game thread counts it (its map id,
	// no updates: FRoadMapGpu::GetSerial).
	Result.MapSerials.SetNumZeroed(D.Maps.Num());
	for (int32 M = 0; M < D.Maps.Num(); M++)
	{
		const CSRoad::FRoadMapSerial Read = D.Maps[M].Data.IsValid() ? D.Maps[M].Data->Serial : 0u;
		Result.MapSerials[M] = Read != 0u ? Read : D.Maps[M].Serial & ~CSRoad::FRoadMapSerial(0xFFFFFFFFu);
	}
	const uint32 NumSlots = uint32(SlotPages.Num());
	const uint32 NumCand = uint32(D.Candidates.Num());
	if (NumSlots == 0 || bTooBig)
	{
		OutCut.Reset();
		return;
	}
	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityTerraceCut"));
	FCSCityTerraceCutParams P;
	// The painted pages, as the vectorizer binds them (CSCityTerraceTilesGpu.cpp).
	static const TArray<uint32> NoWord = { 0x80008000u };
	static const TArray<uint32> NoPage = { 0u };
	if (Painted.Gpu.IsValid() && Painted.Gpu->Table.IsValid())
	{
		P.TCPaintTable = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Painted.Gpu->Table)));
		P.TCPaintPool = Painted.Gpu->Pool.IsValid() ? GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Painted.Gpu->Pool)))
			: CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, NoWord, TEXT("CSCityTerraceCut.NoPool"), false, true).SRV;
		P.TCPaintPages = FIntVector4(Painted.Gpu->FirstPage.X, Painted.Gpu->FirstPage.Y, Painted.Gpu->TableSize.X, Painted.Gpu->TableSize.Y);
	}
	else
	{
		P.TCPaintTable = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Painted.Table.Num() > 0 ? Painted.Table : NoPage, TEXT("CSCityTerraceCut.PaintTable"), false, true).SRV;
		P.TCPaintPool = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Painted.Pool.Num() > 0 ? Painted.Pool : NoPage, TEXT("CSCityTerraceCut.PaintPool"), false, true).SRV;
		P.TCPaintPages = Painted.Table.Num() > 0 ? FIntVector4(Painted.FirstPage.X, Painted.FirstPage.Y, Painted.TableSize.X, Painted.TableSize.Y) : FIntVector4(0, 0, 0, 0);
	}
	P.TCSlotTable = CSHelper::CreateUploadedStructuredBuffer<int32>(GraphBuilder, SlotTable, TEXT("CSCityTerraceCut.SlotTable"), false, true).SRV;
	P.TCSlotPages = CSHelper::CreateUploadedStructuredBuffer<FIntVector4>(GraphBuilder, SlotPages, TEXT("CSCityTerraceCut.SlotPages"), false, true).SRV;
	TArray<FUintVector4> CandWords;
	for (const FTerraceCutCandidate& Cand : D.Candidates) CandWords.Add(FUintVector4(uint32(Cand.Key.X), uint32(Cand.Key.Y), uint32(Cand.Slot), (Cand.bFresh ? 1u : 0u) | (Cand.bRead ? 2u : 0u)));
	if (CandWords.Num() == 0) CandWords.Add(FUintVector4(0u, 0u, 0u, 1u));
	P.TCCandidates = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, CandWords, TEXT("CSCityTerraceCut.Candidates"), false, true).SRV;
	// The field's table, grown to hold every slot given (what it held kept; a fresh slot is never read).
	FRDGBufferRef Table = nullptr;
	const TSharedPtr<FTerraceCutTable::FGpu> TableGpu = D.Table;
	if (TableGpu.IsValid() && TableGpu->Buffer.IsValid() && TableGpu->Slots >= D.TableSlots) Table = GraphBuilder.RegisterExternalBuffer(TableGpu->Buffer, TEXT("CSCityTerraceCut.Table"));
	else
	{
		const uint32 Slots = FMath::Max3(D.TableSlots, TableGpu.IsValid() ? TableGpu->Slots * 2u : 0u, 64u);
		Table = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Slots * 2u), TEXT("CSCityTerraceCut.Table"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Table), 0u);
		if (TableGpu.IsValid() && TableGpu->Buffer.IsValid() && TableGpu->Slots > 0)
		{
			const FRDGBufferRef Old = GraphBuilder.RegisterExternalBuffer(TableGpu->Buffer, TEXT("CSCityTerraceCut.OldTable"));
			AddCopyBufferPass(GraphBuilder, Table, 0, Old, 0, uint64(TableGpu->Slots) * 2u * sizeof(uint32));
		}
		if (TableGpu.IsValid())
		{
			GraphBuilder.QueueBufferExtraction(Table, &TableGpu->Buffer, ERHIAccess::UAVCompute);
			TableGpu->Slots = Slots;
		}
	}
	P.TCTable = GraphBuilder.CreateSRV(Table);
	const uint32 N = NumSlots * CSCityTerraceCut_PageSize;
	P.TCLevel = CSCityTerraceCut_Buffer(GraphBuilder, N, TEXT("CSCityTerraceCut.Level"));
	P.TCRoad = CSCityTerraceCut_Buffer(GraphBuilder, N, TEXT("CSCityTerraceCut.Road"));
	P.TCRegion = CSCityTerraceCut_Buffer(GraphBuilder, N, TEXT("CSCityTerraceCut.Region"));
	P.TCPiece = CSCityTerraceCut_Buffer(GraphBuilder, N, TEXT("CSCityTerraceCut.Piece"));
	P.TCArea = CSCityTerraceCut_Buffer(GraphBuilder, N, TEXT("CSCityTerraceCut.Area"));
	P.TCBest = CSCityTerraceCut_Buffer(GraphBuilder, 2u * N, TEXT("CSCityTerraceCut.Best"));
	P.TCDrop = CSCityTerraceCut_Buffer(GraphBuilder, N, TEXT("CSCityTerraceCut.Drop"));
	P.TCVote = CSCityTerraceCut_Buffer(GraphBuilder, CapDrops * TerraceCut::VoteLevels * 2u, TEXT("CSCityTerraceCut.Vote"));
	P.TCPick = CSCityTerraceCut_Buffer(GraphBuilder, CapDrops, TEXT("CSCityTerraceCut.Pick"));
	P.TCFinal = CSCityTerraceCut_Buffer(GraphBuilder, N, TEXT("CSCityTerraceCut.Final"));
	FRDGBufferRef CutPool = nullptr;
	P.TCCutPool = CSCityTerraceCut_Buffer(GraphBuilder, NumSlots * TerracePageWords, TEXT("CSCityTerraceCut.CutPool"), &CutPool);
	FRDGBufferRef PrintBuffer = nullptr;
	P.TCPrints = CSCityTerraceCut_Buffer(GraphBuilder, 2u * FMath::Max(NumCand, 1u), TEXT("CSCityTerraceCut.Prints"), &PrintBuffer);
	P.TCCounters = CSCityTerraceCut_Buffer(GraphBuilder, 8u, TEXT("CSCityTerraceCut.Counters"));
	ReadWords = TerraceCut::OutHead + NumCand + 2u * CapCells;
	FRDGBufferRef OutBuffer = nullptr;
	P.TCOut = CSCityTerraceCut_Buffer(GraphBuilder, ReadWords, TEXT("CSCityTerraceCut.Out"), &OutBuffer, true);
	P.TCOffsets = CSCityTerraceCut_Buffer(GraphBuilder, FMath::Max(NumCand, 1u), TEXT("CSCityTerraceCut.Offsets"));
	// Road squaring's (CSCityTerraceCut.h, 10): its crossings, their cuts, each cell's winning cut.
	const bool bCut = (D.Work & TerraceCut::WorkCut) != 0u;
	const bool bSquare = (D.Work & TerraceCut::WorkSquare) != 0u && NumMapRoads > 0;
	if (bSquare)
	{
		P.TCCross = CSCityTerraceCut_Buffer(GraphBuilder, CapCross, TEXT("CSCityTerraceCut.Cross"), nullptr, false, sizeof(FUintVector4));
		P.TCSquare = CSCityTerraceCut_Buffer(GraphBuilder, 3u * CapCross, TEXT("CSCityTerraceCut.Square"), nullptr, false, sizeof(FVector4f));
		P.TCSquareBox = CSCityTerraceCut_Buffer(GraphBuilder, CapCross, TEXT("CSCityTerraceCut.SquareBox"), nullptr, false, sizeof(FIntVector4));
		P.TCWin = CSCityTerraceCut_Buffer(GraphBuilder, N, TEXT("CSCityTerraceCut.Win"));
		AddClearUAVPass(GraphBuilder, P.TCWin, 0u);
	}
	const FTerraceVectorSettings Defaults;
	P.TCCapCross = CapCross;
	P.TCSquareWidth = float(Defaults.SquareWidth);
	P.TCMaxSquareCut = float(Defaults.MaxSquareCut);
	P.TCTolerance = float(Defaults.Tolerance);
	P.TCMinPiece = TerraceCut::RoadSquareMinPiece;
	P.TCObliqueCos = TerraceCut::RoadSquareCos();
	P.TCReachLimit = uint32(FMath::Max(D.ReachLimit, 0));
	P.TCSlotBox = FIntVector4(First.X, First.Y, Size.X, Size.Y);
	P.TCNumSlots = NumSlots;
	P.TCNumCandidates = NumCand;
	P.TCTileCells = D.TileCells;
	P.TCStep = float(D.TerraceStep);
	P.TCRise = float(TerraceCutRise(D.TerraceStep));
	P.TCCapDrops = CapDrops;
	P.TCCapCells = CapCells;
	AddClearUAVPass(GraphBuilder, P.TCCounters, 0u);
	AddClearUAVPass(GraphBuilder, P.TCVote, 0u);
	AddClearUAVPass(GraphBuilder, P.TCOut, 0u);
	// The passes (CSCityTerraceCut.h), in order.
	const uint32 CellGroups = CSCityTerraceCut_PageSize / CSCityTerraceCut_Threads;
	const FIntPoint CandGroups = CSCityTerraceCut_Groups(NumCand);
	CSCityTerraceCut_Pass<FCSCityTerraceCutUnpackCS>(GraphBuilder, TEXT("Unpack"), P, CellGroups, NumSlots);
	// CityEditGpu C3: a pass a network's road map, in the networks' order (a cell taken by the first that has it on a road).
	static const TArray<uint32> NoStats = { 0u, 0u };
	for (const FTerraceCutMap& Map : D.Maps)
	{
		if (!Map.Data.IsValid() || Map.NumRoads <= 0) continue;
		FCSCityTerraceCutMapParams* MapParams = GraphBuilder.AllocParameters<FCSCityTerraceCutMapParams>();
		MapParams->TCSlotPages = P.TCSlotPages;
		MapParams->TCRoad = P.TCRoad;
		MapParams->TCCounters = P.TCCounters;
		MapParams->TCMapStats = Map.Data->Stats.IsValid() ? GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Map.Data->Stats, TEXT("CSCityTerraceCut.MapStats")))
			: CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, NoStats, TEXT("CSCityTerraceCut.NoMapStats"), false, true).SRV;
		CSRoad::SetRoadMapParameters(GraphBuilder, Map.Data.Get(), FVector2D::ZeroVector, MapParams->Map);
		MapParams->TCNumSlots = NumSlots;
		TShaderMapRef<FCSCityTerraceCutMapRoadsCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityTerraceCut.MapRoads"), Shader, MapParams, FIntVector(int32(CellGroups), int32(NumSlots), 1));
	}
	if (bCut)
	{
		CSCityTerraceCut_Pass<FCSCityTerraceCutClassifyCS>(GraphBuilder, TEXT("Classify"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutStretchBlockCS>(GraphBuilder, TEXT("StretchBlock"), P, 64u, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutStretchUnionCS>(GraphBuilder, TEXT("StretchUnion"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutStretchRootsCS>(GraphBuilder, TEXT("StretchRoots"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutStretchFlattenCS>(GraphBuilder, TEXT("StretchFlatten"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutTouchCS>(GraphBuilder, TEXT("Touch"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutCutCS>(GraphBuilder, TEXT("Cut"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutBlockCS>(GraphBuilder, TEXT("Block"), P, 64u, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutUnionCS>(GraphBuilder, TEXT("Union"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutRootsCS>(GraphBuilder, TEXT("Roots"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutFlattenCS>(GraphBuilder, TEXT("Flatten"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutAreaCS>(GraphBuilder, TEXT("Area"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutBestCS>(GraphBuilder, TEXT("Best"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutTieCS>(GraphBuilder, TEXT("Tie"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutDropCS>(GraphBuilder, TEXT("Drop"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutVoteCS>(GraphBuilder, TEXT("Vote"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutPickCS>(GraphBuilder, TEXT("Pick"), P, CSCityTerraceCut_Div(CapDrops, CSCityTerraceCut_Threads), 1u);
		CSCityTerraceCut_Pass<FCSCityTerraceCutMoveCS>(GraphBuilder, TEXT("Move"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutShareCS>(GraphBuilder, TEXT("Share"), P, CellGroups, NumSlots);
	}
	if (bSquare)
	{
		const uint32 CrossGroups = CSCityTerraceCut_Div(CapCross, CSCityTerraceCut_Threads);
		CSCityTerraceCut_Pass<FCSCityTerraceCutSquareFindCS>(GraphBuilder, TEXT("SquareFind"), P, CellGroups, NumSlots);
		CSCityTerraceCut_Pass<FCSCityTerraceCutSquareCutCS>(GraphBuilder, TEXT("SquareCut"), P, CrossGroups, 1u);
		CSCityTerraceCut_Pass<FCSCityTerraceCutSquareMarkCS>(GraphBuilder, TEXT("SquareMark"), P, CrossGroups, 1u);
		CSCityTerraceCut_Pass<FCSCityTerraceCutSquareMoveCS>(GraphBuilder, TEXT("SquareMove"), P, CrossGroups, 1u);
	}
	CSCityTerraceCut_Pass<FCSCityTerraceCutPackCS>(GraphBuilder, TEXT("Pack"), P, TerracePageWords / CSCityTerraceCut_Threads, NumSlots);
	if (NumCand > 0)
	{
		CSCityTerraceCut_Pass<FCSCityTerraceCutPrintCS>(GraphBuilder, TEXT("Print"), P, uint32(CandGroups.X), uint32(CandGroups.Y));
		CSCityTerraceCut_Pass<FCSCityTerraceCutOutScanCS>(GraphBuilder, TEXT("OutScan"), P, 1u, 1u);
		CSCityTerraceCut_Pass<FCSCityTerraceCutOutCellsCS>(GraphBuilder, TEXT("OutCells"), P, uint32(CandGroups.X), uint32(CandGroups.Y));
	}
	else CSCityTerraceCut_Pass<FCSCityTerraceCutOutScanCS>(GraphBuilder, TEXT("OutScan"), P, 1u, 1u);
	if (!Readback) Readback = new FRHIGPUBufferReadback(TEXT("CSCityTerraceCut.Readback"));
	AddEnqueueCopyPass(GraphBuilder, Readback, OutBuffer, ReadWords * sizeof(uint32));
	// The cut copy: a slot a page of the layout, the table over the layout's box.
	TArray<uint32> CutTable;
	CutTable.SetNumZeroed(Size.X * Size.Y);
	for (int32 I = 0; I < SlotTable.Num(); I++) if (SlotTable[I] >= 0) CutTable[I] = uint32(SlotTable[I]) + 1u;
	const TSharedPtr<FTerraceFieldGpu> Cut = MakeShared<FTerraceFieldGpu>();
	Cut->FirstPage = First;
	Cut->TableSize = Size;
	GraphBuilder.QueueBufferExtraction(UploadPageWords(GraphBuilder, CutTable, TEXT("CSCityTerraceCut.CutTable")), &Cut->Table, ERHIAccess::SRVMask);
	GraphBuilder.QueueBufferExtraction(CutPool, &Cut->Pool, ERHIAccess::SRVMask);
	GraphBuilder.QueueBufferExtraction(PrintBuffer, &Prints, ERHIAccess::SRVMask);
	GraphBuilder.Execute();
	OutCut = Cut;
}

bool FTerraceCutStage::Look(FRHICommandListImmediate& RHICmdList, bool bWait, bool bNoRerun, const FTerraceTilesGpuPages& Painted, TSharedPtr<FTerraceFieldGpu>& OutCut)
{
	if (bDone) return true;
	if (SlotPages.Num() == 0)
	{
		// Nothing painted: nothing cut, every tile compared as it was.
		Result.bOk = true;
		bDone = true;
		return true;
	}
	if (bTooBig)
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("CSCityTerraceCut: %d painted pages, more than the GPU's stage takes (%d): the CPU works the terraces cut by roads out"), SlotPages.Num(), TerraceCut::MostSlots);
		Result.Flags = TerraceCut::FlagWork;
		Result.bOk = false;
		bDone = true;
		return true;
	}
	for (int32 Round = 0; bWait && Readback && Round < 2000 && !Readback->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
	if (!Readback || !Readback->IsReady())
	{
		if (!bWait) return false;
		delete Readback;
		Readback = nullptr;
		Result.bOk = false;
		bDone = true;
		return true;
	}
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_TerraceCutLook);
	TArray<uint32> Data;
	if (const uint32* Mapped = static_cast<const uint32*>(Readback->Lock(ReadWords * sizeof(uint32))))
	{
		Data.Append(Mapped, int32(ReadWords));
		Readback->Unlock();
	}
	const uint32 NumCand = uint32(D.Candidates.Num());
	const bool bHead = uint32(Data.Num()) >= TerraceCut::OutHead && Data[3] == NumCand;
	uint32 Flags = bHead ? Data[0] : TerraceCut::FlagWork;
	// CityEditGpu C3: a bounded stage that read a road map at another serial than it was bounded with (a run again, later) is not whole.
	if (D.ReachLimit > 0) for (int32 M = 0; M < D.Maps.Num(); M++) if (!Result.MapSerials.IsValidIndex(M) || Result.MapSerials[M] != D.Maps[M].Serial) Flags |= TerraceCut::FlagStale;
	Result.Flags = Flags;
	// Out of room (not past a cap, which more room never helps): again with what it said it needed, up to the most.
	const uint32 Grows = TerraceCut::FlagCells | TerraceCut::FlagDrops | TerraceCut::FlagCross;
	if (bHead && Flags != 0u && (Flags & ~Grows) == 0u && Result.Runs < 4)
	{
		const uint32 NeedCells = Data[2];
		const uint32 NeedDrops = Data[4];
		const uint32 NeedCross = Data[6];
		const uint32 Cells = (Flags & TerraceCut::FlagCells) != 0u ? FMath::Max(CapCells * 2u, NeedCells + 1024u) : CapCells;
		const uint32 Drops = (Flags & TerraceCut::FlagDrops) != 0u ? FMath::Max(CapDrops * 2u, NeedDrops + 64u) : CapDrops;
		const uint32 Cross = (Flags & TerraceCut::FlagCross) != 0u ? FMath::Max(CapCross * 2u, NeedCross + 256u) : CapCross;
		if (Cells <= TerraceCut::MostCells && Drops <= TerraceCut::MostDrops && Cross <= TerraceCut::MostCross)
		{
			// Inside a scene's render: the next look runs it again (it reads the same readback).
			if (bNoRerun) return false;
			CapCells = Cells;
			CapDrops = Drops;
			CapCross = Cross;
			Enqueue(RHICmdList, Painted, OutCut);
			return false;
		}
	}
	const double BackMs = (FPlatformTime::Seconds() - SentAt) * 1000.0;
	delete Readback;
	Readback = nullptr;
	bDone = true;
	Result.BackMs = BackMs;
	if (!bHead || Flags != 0u)
	{
		// CityEditGpu wave 9 T8: a bounded stage that cannot be shown to come out as every page's (FlagEdge, FlagReach) is the field's to run
		// again over every page, as it is meant to: no warning.
		// (UE_LOG is a block: two ifs, not an if and an else.)
		const bool bBoundOnly = bHead && D.ReachLimit > 0 && (Flags & ~(TerraceCut::FlagEdge | TerraceCut::FlagReach | TerraceCut::FlagStale)) == 0u;
		if (bBoundOnly) UE_LOG(LogCSRoadNet, Log, TEXT("CSCityTerraceCut: a bounded stage over %d pages cannot be shown to come out as every page's (flags %u): the field's next runs over every page"), SlotPages.Num(), Flags);
		if (!bBoundOnly) UE_LOG(LogCSRoadNet, Warning, TEXT("CSCityTerraceCut: the terraces cut by roads over %d pages did not come back whole (flags %u, %d runs; %d roads of %d road maps): the CPU works them out"), SlotPages.Num(), Flags, Result.Runs, NumMapRoads, D.Maps.Num());
		Result.bOk = false;
		return true;
	}
	const uint32 Head = TerraceCut::OutHead + NumCand;
	const int32 S = TerraceCut::TileSideOf(D.TileCells);
	uint32 At = 0;
	for (uint32 C = 0; C < NumCand; C++)
	{
		const uint32 Word = Data[int32(TerraceCut::OutHead + C)];
		const bool bChanged = (Word & 0x80000000u) != 0u;
		const uint32 Count = Word & 0x7FFFFFFFu;
		const FTerraceCutCandidate& Cand = D.Candidates[int32(C)];
		if (bChanged) Result.Changed.Add(Cand.Key);
		if (!bChanged && !Cand.bRead) continue;
		if (Head + 2u * (At + Count) > uint32(Data.Num()))
		{
			Result.bOk = false;
			return true;
		}
		FTerraceMoved& Cells = Result.Cells.Add(Cand.Key);
		const FIntPoint Origin = Cand.Key * S;
		for (uint32 K = 0; K < Count; K++)
		{
			const uint32 Index = Data[int32(Head + 2u * (At + K))];
			const uint32 Bits = Data[int32(Head + 2u * (At + K) + 1u)];
			const FIntPoint Cell = Origin + FIntPoint(int32(Index % uint32(S)), int32(Index / uint32(S)));
			// CityEditGpu wave 9 T8: moved, or moved by the cut (road squaring may have moved it back), or both.
			if ((Bits & CSCityTerraceCut_OutMoved) != 0u) Cells.Add(Cell, int16(uint16(Bits & 0xFFFFu)));
			if ((Bits & CSCityTerraceCut_OutCutMoved) != 0u) Result.CutMoved.FindOrAdd(Cand.Key).Add(Cell);
		}
		At += Count;
	}
	Result.Changed.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	Result.Prints = Prints;
	Result.bOk = true;
	UE_LOG(LogCSRoadNet, Verbose, TEXT("CSCityTerraceCut: %d pages, %d roads of %d road maps, %u tiles compared, %d changed, back after %.1f ms (%d runs)"), SlotPages.Num(), NumMapRoads, D.Maps.Num(), NumCand, Result.Changed.Num(), BackMs, Result.Runs);
	return true;
}

void CommitTerraceCut(FTerraceCutTable& Table, uint32 Generation, const FTerraceCutResult& Result, const TArray<FTerraceCutCandidate>& Candidates, TConstArrayView<int32> Commits)
{
	if (Generation != Table.Generation() || !Result.bOk || !Result.Prints.IsValid() || Commits.Num() == 0) return;
	TArray<FUintVector2> Entries;
	Entries.Reserve(Commits.Num());
	for (const int32 C : Commits)
	{
		if (!Candidates.IsValidIndex(C)) continue;
		Entries.Add(FUintVector2(uint32(Candidates[C].Slot), uint32(C)));
		Table.Committed(Candidates[C].Slot);
	}
	if (Entries.Num() == 0) return;
	ENQUEUE_RENDER_COMMAND(CSCityTerraceCutCommit)([Gpu = Table.Gpu, Prints = Result.Prints, Entries = MoveTemp(Entries)](FRHICommandListImmediate& RHICmdList)
	{
		if (!Gpu->Buffer.IsValid() || !Prints.IsValid()) return;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityTerraceCut.Commit"));
		FCSCityTerraceCutCommitCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityTerraceCutCommitCS::FParameters>();
		Params->TCCommitPrints = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Prints, TEXT("CSCityTerraceCut.CommitPrints")));
		Params->TCCommits = CSHelper::CreateUploadedStructuredBuffer<FUintVector2>(GraphBuilder, Entries, TEXT("CSCityTerraceCut.Commits"), false, true).SRV;
		Params->TCTableRW = GraphBuilder.CreateUAV(GraphBuilder.RegisterExternalBuffer(Gpu->Buffer, TEXT("CSCityTerraceCut.Table")));
		Params->TCNumCommits = uint32(Entries.Num());
		TShaderMapRef<FCSCityTerraceCutCommitCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityTerraceCut.Commit"), Shader, Params, FComputeShaderUtils::GetGroupCount(Entries.Num(), 64));
		GraphBuilder.Execute();
	});
}

int32 TerraceCutStagesForTest()
{
	return GCSCityTerraceCut_Stages.load(std::memory_order_relaxed);
}
}
