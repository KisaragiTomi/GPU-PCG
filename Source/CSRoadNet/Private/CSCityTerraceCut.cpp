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
}

FTerraceMoved CutTerracesByRoads(TFunctionRef<int16(int32, int32)> CellAt, TConstArrayView<FIntPoint> InPages, TConstArrayView<FGroundSurface> Quads, double TerraceStep)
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
	// Each painted cell under a road: touched where the surface over its middle (the first triangle that takes it) is within the rise of its top.
	const float Step = float(TerraceStep);
	const float Rise = float(TerraceCutRise(TerraceStep));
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
	if (!bAnyUntouched) return Out;
	auto Painted = [&Class](uint32 I) { return (Class[int32(I)] & CSCityTerraceCut_Painted) != 0u; };
	auto Level = [&Class](uint32 I) { return Class[int32(I)] & 0xFFFFu; };

	// The stretches: the cells of one level under roads, 4-connected (the shader's under mode). A stretch the road touches nowhere is cut: the
	// road runs off the level's top all along it; touched anywhere, the road runs onto that level there, and none of it is cut.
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
		if (!bAnyCut) return Out;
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
	if (Votes.Num() == 0) return Out;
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
			if (const uint32* Bits = Pick.Find(Piece[int32(I)])) Out.Add(Cell, int16(uint16(*Bits)));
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
		if (const uint32* Bits = Pick.Find(Near)) Out.Add(Cell, int16(uint16(*Bits)));
	}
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
}

FTerraceCutStage::~FTerraceCutStage()
{
	if (!Readback) return;
	ENQUEUE_RENDER_COMMAND(CSCityTerraceCutReadback)([Readback = Readback](FRHICommandListImmediate&) { delete Readback; });
}

namespace
{
FRDGBufferUAVRef CSCityTerraceCut_Buffer(FRDGBuilder& GraphBuilder, uint32 Count, const TCHAR* Name, FRDGBufferRef* OutBuffer = nullptr, bool bReadable = false)
{
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), FMath::Max(Count, 1u));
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
	if (NumSlots == 0)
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
	CSCityTerraceCut_Pass<FCSCityTerraceCutClassifyCS>(GraphBuilder, TEXT("Classify"), P, CellGroups, NumSlots);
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
	const uint32 Grows = TerraceCut::FlagCells | TerraceCut::FlagDrops;
	if (bHead && Flags != 0u && (Flags & ~Grows) == 0u && Result.Runs < 4)
	{
		const uint32 NeedCells = Data[2];
		const uint32 NeedDrops = Data[4];
		const uint32 Cells = (Flags & TerraceCut::FlagCells) != 0u ? FMath::Max(CapCells * 2u, NeedCells + 1024u) : CapCells;
		const uint32 Drops = (Flags & TerraceCut::FlagDrops) != 0u ? FMath::Max(CapDrops * 2u, NeedDrops + 64u) : CapDrops;
		if (Cells <= TerraceCut::MostCells && Drops <= TerraceCut::MostDrops)
		{
			// Inside a scene's render: the next look runs it again (it reads the same readback).
			if (bNoRerun) return false;
			CapCells = Cells;
			CapDrops = Drops;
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
	const int32 S = FMath::Max(D.TileCells, 16);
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
