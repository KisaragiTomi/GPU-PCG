#include "CSCityTerraceCut.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityTerraceGpu.h"
#include "CSCityTerraceTilesGpu.h"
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
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, TCQuads)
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
	SHADER_PARAMETER(uint32, TCNumQuads)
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
CSCITYTERRACECUT_SHADER(FCSCityTerraceCutRoadsCS, "TCRoadsCS")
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
// The cells of a page a side, as cm.
constexpr double CSCityTerraceCut_PageCm = TerracePageCells * TerraceCellCm;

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

// A quad as the shader takes it: corners 0 and 1, 2 and 3 (xy relative to Corner, cm, rounded to floats), their heights.
void CSCityTerraceCut_QuadWords(const FGroundSurface& Quad, const FVector2D& Corner, FVector4f* Out)
{
	const FVector2D C0 = FVector2D(Quad.P[0]) - Corner;
	const FVector2D C1 = FVector2D(Quad.P[1]) - Corner;
	const FVector2D C2 = FVector2D(Quad.P[2]) - Corner;
	const FVector2D C3 = FVector2D(Quad.P[3]) - Corner;
	Out[0] = FVector4f(float(C0.X), float(C0.Y), float(C1.X), float(C1.Y));
	Out[1] = FVector4f(float(C2.X), float(C2.Y), float(C3.X), float(C3.Y));
	Out[2] = FVector4f(float(Quad.P[0].Z), float(Quad.P[1].Z), float(Quad.P[2].Z), float(Quad.P[3].Z));
}

// The quads whose boxes reach the layout's (First pages, Size), as the shader takes them, in their order; one whose corners are not finite (as
// floats) cuts nothing.
TArray<FVector4f> CSCityTerraceCut_Quads(TConstArrayView<FGroundSurface> Quads, const FIntPoint& First, const FIntPoint& Size, uint32& OutCount)
{
	TArray<FVector4f> Out;
	OutCount = 0;
	const FVector2D Corner = FVector2D(First) * CSCityTerraceCut_PageCm;
	const FBox2D Layout(Corner, Corner + FVector2D(Size) * CSCityTerraceCut_PageCm);
	for (const FGroundSurface& Quad : Quads)
	{
		FVector4f Words[3];
		CSCityTerraceCut_QuadWords(Quad, Corner, Words);
		bool bFinite = true;
		for (const FVector4f& Word : Words) bFinite &= FMath::IsFinite(Word.X) && FMath::IsFinite(Word.Y) && FMath::IsFinite(Word.Z) && FMath::IsFinite(Word.W);
		if (!bFinite) continue;
		FBox2D Box(ForceInit);
		for (const FVector& P : Quad.P) Box += FVector2D(P);
		if (!Box.Intersect(Layout)) continue;
		Out.Append(Words, 3);
		OutCount++;
	}
	return Out;
}

// The shader's TCInTriangle, its arithmetic in floats, one operation at a time.
bool CSCityTerraceCut_InTriangle(float PX, float PY, const FVector3f& A, const FVector3f& B, const FVector3f& C, float& OutZ)
{
	OutZ = 0.0f;
	const float V0x = B.X - A.X;
	const float V0y = B.Y - A.Y;
	const float V1x = C.X - A.X;
	const float V1y = C.Y - A.Y;
	const float V2x = PX - A.X;
	const float V2y = PY - A.Y;
	const float Den = V0x * V1y - V1x * V0y;
	if (FMath::Abs(Den) < 1e-2f) return false;
	const float U = (V2x * V1y - V1x * V2y) / Den;
	const float V = (V0x * V2y - V2x * V0y) / Den;
	if (U < -1e-5f || V < -1e-5f || U + V > 1.0f + 1e-5f) return false;
	OutZ = A.Z + U * (B.Z - A.Z) + V * (C.Z - A.Z);
	return true;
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

// The shader's TCSquareBoxCells: 0 where the box is empty or holds more than RoadSquareBoxMost (each side tested first).
int32 CSCityTerraceCut_BoxCells(const FIntVector4& Box)
{
	const int32 Width = Box.Z - Box.X + 1;
	const int32 Height = Box.W - Box.Y + 1;
	if (Width <= 0 || Height <= 0 || Width > TerraceCut::RoadSquareBoxMost || Height > TerraceCut::RoadSquareBoxMost || Width * Height > TerraceCut::RoadSquareBoxMost) return 0;
	return Width * Height;
}
}

FTerraceMoved CutTerracesByRoads(TFunctionRef<int16(int32, int32)> CellAt, TConstArrayView<FIntPoint> InPages, TConstArrayView<FGroundSurface> Quads, double TerraceStep, uint32 Work)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_CutTerracesByRoads);
	FTerraceMoved Out;
	const TArray<FIntPoint> Pages = CSCityTerraceCut_RowByRow(InPages);
	if (Pages.Num() == 0 || Quads.Num() == 0) return Out;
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

	// The roads: each cell the least quad's whose triangles take its middle, and cut where its surface there is the rise or more off its top.
	uint32 NumQuads = 0;
	const TArray<FVector4f> Words = CSCityTerraceCut_Quads(Quads, First, Size, NumQuads);
	TArray<uint32> Road;
	Road.Init(CSCityTerraceCut_Invalid, int32(N));
	const FIntPoint Base = First * TerracePageCells;
	auto Middle = [&Base](const FIntPoint& Cell, float& OutX, float& OutY)
	{
		OutX = (float(Cell.X - Base.X) + 0.5f) * float(TerraceCellCm);
		OutY = (float(Cell.Y - Base.Y) + 0.5f) * float(TerraceCellCm);
	};
	auto QuadOf = [&Words](uint32 Q, FVector3f* C)
	{
		const FVector4f& A = Words[int32(Q) * 3];
		const FVector4f& B = Words[int32(Q) * 3 + 1];
		const FVector4f& Z = Words[int32(Q) * 3 + 2];
		C[0] = FVector3f(A.X, A.Y, Z.X);
		C[1] = FVector3f(A.Z, A.W, Z.Y);
		C[2] = FVector3f(B.X, B.Y, Z.Z);
		C[3] = FVector3f(B.Z, B.W, Z.W);
	};
	for (uint32 Q = 0; Q < NumQuads; Q++)
	{
		FVector3f C[4];
		QuadOf(Q, C);
		const float LoX = FMath::Min(FMath::Min(C[0].X, C[1].X), FMath::Min(C[2].X, C[3].X));
		const float LoY = FMath::Min(FMath::Min(C[0].Y, C[1].Y), FMath::Min(C[2].Y, C[3].Y));
		const float HiX = FMath::Max(FMath::Max(C[0].X, C[1].X), FMath::Max(C[2].X, C[3].X));
		const float HiY = FMath::Max(FMath::Max(C[0].Y, C[1].Y), FMath::Max(C[2].Y, C[3].Y));
		// The cells whose middles lie in its box, of the layout's (the stage's TCRoadsCS takes the same, and of them only those within its
		// edges' reach of each row, where the test below can pass).
		const float CellsX = float(Size.X * TerracePageCells);
		const float CellsY = float(Size.Y * TerracePageCells);
		const int32 FromX = int32(FMath::Clamp(FMath::CeilToFloat(LoX / float(TerraceCellCm) - 0.5f), 0.0f, CellsX));
		const int32 FromY = int32(FMath::Clamp(FMath::CeilToFloat(LoY / float(TerraceCellCm) - 0.5f), 0.0f, CellsY));
		const int32 ToX = int32(FMath::Clamp(FMath::FloorToFloat(HiX / float(TerraceCellCm) - 0.5f), -1.0f, CellsX - 1.0f));
		const int32 ToY = int32(FMath::Clamp(FMath::FloorToFloat(HiY / float(TerraceCellCm) - 0.5f), -1.0f, CellsY - 1.0f));
		for (int32 Y = FromY; Y <= ToY; Y++)
		{
			for (int32 X = FromX; X <= ToX; X++)
			{
				const FIntPoint Cell = Base + FIntPoint(X, Y);
				const uint32 I = IndexOf(Cell);
				if (I == CSCityTerraceCut_Invalid || Road[int32(I)] != CSCityTerraceCut_Invalid) continue;
				float PX = 0.0f;
				float PY = 0.0f;
				Middle(Cell, PX, PY);
				float Z = 0.0f;
				if (CSCityTerraceCut_InTriangle(PX, PY, C[0], C[1], C[2], Z) || CSCityTerraceCut_InTriangle(PX, PY, C[0], C[2], C[3], Z)) Road[int32(I)] = Q;
			}
		}
	}
	const float Step = float(TerraceStep);
	const float Rise = float(TerraceCutRise(TerraceStep));
	// The levels as cut (each cell's bits): the cut's part first (the stage's 3 to 9), road squaring's then (10), each as Work has it.
	TArray<uint32> Final;
	Final.SetNumUninitialized(int32(N));
	for (uint32 I = 0; I < N; I++) Final[int32(I)] = Class[int32(I)] & 0xFFFFu;
	auto CutPart = [&]()
	{
		// Each painted cell under a road: touched where the surface over its middle (the first triangle that takes it) is within the rise of its top.
		bool bAnyUntouched = false;
		for (uint32 I = 0; I < N; I++)
		{
			const uint32 Q = Road[int32(I)];
			if ((Class[int32(I)] & CSCityTerraceCut_Painted) == 0u || Q == CSCityTerraceCut_Invalid) continue;
			FVector3f C[4];
			QuadOf(Q, C);
			float PX = 0.0f;
			float PY = 0.0f;
			Middle(CellOf(I), PX, PY);
			float Z = 0.0f;
			if (!CSCityTerraceCut_InTriangle(PX, PY, C[0], C[1], C[2], Z)) CSCityTerraceCut_InTriangle(PX, PY, C[0], C[2], C[3], Z);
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
				FVector3f Q4[4];
				QuadOf(Road[int32(ProbeAt)], Q4);
				float PX = 0.0f;
				float PY = 0.0f;
				Middle(Probe, PX, PY);
				float Z = 0.0f;
				if (!CSCityTerraceCut_InTriangle(PX, PY, Q4[0], Q4[1], Q4[2], Z)) CSCityTerraceCut_InTriangle(PX, PY, Q4[0], Q4[2], Q4[3], Z);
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
				bClear = Clear();
				if (bClear) break;
				W *= 0.5f;
				D *= 0.5f;
			}
			if (!bClear) return Cut;
			const float Least = (-TerraceCut::RoadSquareMargin - Cut.Cos * Cut.Deep) / Cut.Sin;
			const FIntVector4 Box = CSCityTerraceCut_BoxOf(T, Cut, Least);
			if (CSCityTerraceCut_BoxCells(Box) == 0) return Cut;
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
	return Out;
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
	// The layout (game thread): the painted pages row by row, a slot each, and the quads within it.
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
	QuadWords = CSCityTerraceCut_Quads(D.Quads, First, Size, NumQuads);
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
	static const TArray<FVector4f> NoQuad = { FVector4f(0.0f), FVector4f(0.0f), FVector4f(0.0f) };
	P.TCQuads = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, QuadWords.Num() > 0 ? QuadWords : NoQuad, TEXT("CSCityTerraceCut.Quads"), false, true).SRV;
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
	const bool bSquare = (D.Work & TerraceCut::WorkSquare) != 0u && NumQuads > 0;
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
	P.TCSlotBox = FIntVector4(First.X, First.Y, Size.X, Size.Y);
	P.TCNumSlots = NumSlots;
	P.TCNumQuads = NumQuads;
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
	const FIntPoint QuadGroups = CSCityTerraceCut_Groups(NumQuads);
	const FIntPoint CandGroups = CSCityTerraceCut_Groups(NumCand);
	CSCityTerraceCut_Pass<FCSCityTerraceCutUnpackCS>(GraphBuilder, TEXT("Unpack"), P, CellGroups, NumSlots);
	if (NumQuads > 0) CSCityTerraceCut_Pass<FCSCityTerraceCutRoadsCS>(GraphBuilder, TEXT("Roads"), P, uint32(QuadGroups.X), uint32(QuadGroups.Y));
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
	const uint32 Flags = bHead ? Data[0] : TerraceCut::FlagWork;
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
		UE_LOG(LogCSRoadNet, Warning, TEXT("CSCityTerraceCut: the terraces cut by roads over %d pages did not come back whole (flags %u, %d runs; %u quads): the CPU works them out"), SlotPages.Num(), Flags, Result.Runs, NumQuads);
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
			Cells.Add(Origin + FIntPoint(int32(Index % uint32(S)), int32(Index / uint32(S))), int16(uint16(Bits)));
		}
		At += Count;
	}
	Result.Changed.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	Result.Prints = Prints;
	Result.bOk = true;
	UE_LOG(LogCSRoadNet, Verbose, TEXT("CSCityTerraceCut: %d pages, %u quads, %u tiles compared, %d changed, back after %.1f ms (%d runs)"), SlotPages.Num(), NumQuads, NumCand, Result.Changed.Num(), BackMs, Result.Runs);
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
