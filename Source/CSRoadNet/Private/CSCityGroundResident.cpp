#include "CSCityGroundResident.h"

#include "Algo/BinarySearch.h"
#include "ComputeShaderGenerateHelper.h"
#include "CSCityFieldActor.h"
#include "CSCityGroundGpuInputs.h"
#include "CSCityPathActor.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceTiles.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GlobalShader.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

#include <atomic>

// A tile's slice of a set packed into the rows its passes read (CSCityGroundResident.usf), a thread an entry.
class FCSCityGroundResidentPackCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundResidentPackCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundResidentPackCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, InputData)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, InputEntries)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, InputOut)
		SHADER_PARAMETER(FIntVector4, InputTile)
		SHADER_PARAMETER(uint32, InputFirst)
		SHADER_PARAMETER(uint32, InputCount)
		SHADER_PARAMETER(uint32, InputKind)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundResidentPackCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundResident.usf", "GroundResidentPackCS", SF_Compute);

// CityEditGpu G3, wave 6 G6: a set's update written where it goes (CSCityGroundResident.usf), a thread a word: its records and values,
class FCSCityGroundResidentPatchCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundResidentPatchCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundResidentPatchCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, PatchOffsets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, PatchValues)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, PatchData)
		SHADER_PARAMETER(uint32, PatchCount)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("GROUND_RESIDENT_PATCH"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundResidentPatchCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundResident.usf", "GroundResidentPatchCS", SF_Compute);

// and its index (CityEditGpu wave 6 G6: written on the GPU, a thread group a work item; before, the CPU's words uploaded).
class FCSCityGroundResidentIndexCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundResidentIndexCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundResidentIndexCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, IndexData)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, IndexWork)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, IndexEntries)
		SHADER_PARAMETER(uint32, IndexWorkCount)
		SHADER_PARAMETER(uint32, IndexGroupsX)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("GROUND_RESIDENT_PATCH"), 2);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundResidentIndexCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundResident.usf", "GroundResidentIndexCS", SF_Compute);

namespace CSCity
{
namespace
{
// Each kind's rows and constants (CSCityGroundResident.h), in EGroundInput's order.
constexpr uint32 CSCityGroundResident_Rows[GroundInputKinds] = { 4u, 2u, 2u, 3u, 2u };
constexpr uint32 CSCityGroundResident_Consts[GroundInputKinds] = { 1u, 1u, 1u, 2u, 1u };
// As CSCityGroundGpuInputs.cpp's: a side of an outline edge with no terrace (the shader's TERRACE_NONE).
constexpr float CSCityGroundResident_NoTerrace = -1e9f;
const TCHAR* const CSCityGroundResident_Names[GroundInputKinds] = { TEXT("CSCityGroundResident.Surfaces"), TEXT("CSCityGroundResident.Borders"), TEXT("CSCityGroundResident.Lots"),
	TEXT("CSCityGroundResident.TerraceEdges"), TEXT("CSCityGroundResident.Paths") };
// CityEditGpu wave 6 G6: a descriptor's flag (the shader's INDEX_SEGMENT): within its columns, only the rows given a column reach it.
constexpr uint32 CSCityGroundResident_Segment = 1u;
// The plots' owner of the reserved blocks: after every building tile.
constexpr uint64 CSCityGroundResident_Reserved = MAX_uint64;
// The work items a dispatch's row takes at the most (a thread group each).
constexpr int32 CSCityGroundResident_GroupsX = 65535;

std::atomic<uint32> GCSCityGroundResident_Paths { 1u };

uint32 CSCityGroundResident_Bits(float Value)
{
	uint32 Out = 0;
	FMemory::Memcpy(&Out, &Value, sizeof(Out));
	return Out;
}

FUintVector4 CSCityGroundResident_Floats(float X, float Y, float Z, float W)
{
	return FUintVector4(CSCityGroundResident_Bits(X), CSCityGroundResident_Bits(Y), CSCityGroundResident_Bits(Z), CSCityGroundResident_Bits(W));
}

// The tiles along one axis whose box (the tile and Reach round it, as GroundTileRound makes it: its corner less Reach, its far side and Reach)
// the span Lo..Hi reaches, touching counting as FBox2D::Intersect has it. None: OutFirst > OutLast. Both ends only grow with the tile, so the
// first and the last are found from a guess a step at a time, each step the very test the gathering makes.
void CSCityGroundResident_Span(double Lo, double Hi, double TileCm, double Reach, int32& OutFirst, int32& OutLast)
{
	OutFirst = 1;
	OutLast = 0;
	if (!FMath::IsFinite(Lo) || !FMath::IsFinite(Hi) || !(TileCm > 0.0)) return;
	auto BoxMin = [TileCm, Reach](int32 K) { return double(K) * TileCm - Reach; };
	auto BoxMax = [TileCm, Reach](int32 K) { return double(K) * TileCm + TileCm + Reach; };
	int32 First = FMath::FloorToInt32((Lo - Reach) / TileCm) - 1;
	for (int32 Guard = 0; Guard < 64 && !(Lo <= BoxMax(First)); Guard++) First++;
	for (int32 Guard = 0; Guard < 64 && Lo <= BoxMax(First - 1); Guard++) First--;
	int32 Last = FMath::FloorToInt32((Hi + Reach) / TileCm) + 1;
	for (int32 Guard = 0; Guard < 64 && !(BoxMin(Last) <= Hi); Guard++) Last--;
	for (int32 Guard = 0; Guard < 64 && BoxMin(Last + 1) <= Hi; Guard++) Last++;
	OutFirst = First;
	OutLast = Last;
}

// The tiles a box reaches with Reach round each tile (as a tile's gathering tests a piece of road or of path), within Within if given: a box of
// tiles, both corners in (none: Max < Min).
FIntRect CSCityGroundResident_RectOf(const FBox2D& Box, double TileCm, double Reach, const FIntRect* Within)
{
	int32 X0, X1, Y0, Y1;
	CSCityGroundResident_Span(Box.Min.X, Box.Max.X, TileCm, Reach, X0, X1);
	CSCityGroundResident_Span(Box.Min.Y, Box.Max.Y, TileCm, Reach, Y0, Y1);
	if (Within)
	{
		X0 = FMath::Max(X0, Within->Min.X);
		Y0 = FMath::Max(Y0, Within->Min.Y);
		X1 = FMath::Min(X1, Within->Max.X);
		Y1 = FMath::Min(Y1, Within->Max.Y);
	}
	return FIntRect(X0, Y0, X1, Y1);
}

// What moves with the tile: each point's x relative to the middle of each column of tiles in Box, then its y to each row's, in double and then
// rounded, as CSCityGround_Inputs makes them of a tile's corner and half its size.
void CSCityGroundResident_Values(const double* Xs, const double* Ys, int32 NumPoints, const FIntRect& Box, double TileCm, TArray<FUintVector4>& Out)
{
	for (int32 X = Box.Min.X; X <= Box.Max.X; X++)
	{
		const double Middle = double(X) * TileCm + TileCm * 0.5;
		float V[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		for (int32 P = 0; P < NumPoints; P++) V[P] = float(Xs[P] - Middle);
		Out.Add(CSCityGroundResident_Floats(V[0], V[1], V[2], V[3]));
	}
	for (int32 Y = Box.Min.Y; Y <= Box.Max.Y; Y++)
	{
		const double Middle = double(Y) * TileCm + TileCm * 0.5;
		float V[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		for (int32 P = 0; P < NumPoints; P++) V[P] = float(Ys[P] - Middle);
		Out.Add(CSCityGroundResident_Floats(V[0], V[1], V[2], V[3]));
	}
}

// CityEditGpu G3: blocks of a buffer given out and taken back, a power of two long (at least 4); a free list a length. A block let go is given
// again only once no version of the set that may read it is held (it is let go at the first version that does not).
class FCSCityGroundResident_Blocks
{
public:
	uint32 End = 0;

	uint32 Allocate(uint32 Need, uint32& OutSize)
	{
		OutSize = FMath::RoundUpToPowerOfTwo(FMath::Max(Need, 4u));
		if (TArray<uint32>* List = Free.Find(OutSize); List && List->Num() > 0) return List->Pop(EAllowShrinking::No);
		const uint32 At = End;
		End += OutSize;
		return At;
	}

	void Retire(uint32 At, uint32 Size, uint32 Version)
	{
		if (Size > 0) Retired.Add({ At, Size, Version });
	}

	// The blocks let go at Oldest or before: no version still held reads them.
	void Reclaim(uint32 Oldest)
	{
		for (int32 I = 0; I < Retired.Num();)
		{
			if (Retired[I].Version > Oldest)
			{
				I++;
				continue;
			}
			Free.FindOrAdd(Retired[I].Size).Add(Retired[I].At);
			Retired.RemoveAtSwap(I, EAllowShrinking::No);
		}
	}

	void Reset()
	{
		End = 0;
		Free.Reset();
		Retired.Reset();
	}

private:
	struct FRetired
	{
		uint32 At = 0;
		uint32 Size = 0;
		uint32 Version = 0;
	};
	TMap<uint32, TArray<uint32>> Free;
	TArray<FRetired> Retired;
};

// CityEditGpu G3, wave 6 G6: an element as its owner gives it: its constants, its points (world cm), the tiles it reaches (a box, both corners in;
// none: Max < Min; and a segment's rows a column of it, the first and the last: none, the first past the last), its ends (a segment's, for
// the tests' reference) and its heights (borders); a road's piece's box round its points.
struct FCSCityGroundResident_Element
{
	FUintVector4 Consts[2] = { FUintVector4(0u, 0u, 0u, 0u), FUintVector4(0u, 0u, 0u, 0u) };
	double Xs[4] = {};
	double Ys[4] = {};
	int32 NumPoints = 0;
	FIntRect Tiles = FIntRect(0, 0, -1, -1);
	bool bSegment = false;
	TArray<FIntPoint, TInlineAllocator<4>> Rows;
	FVector2D A = FVector2D::ZeroVector;
	FVector2D B = FVector2D::ZeroVector;
	double ZLow = 0.0;
	double ZHigh = 0.0;
	FBox2D Box = FBox2D(ForceInit);

	bool HasTiles() const { return Tiles.Min.X <= Tiles.Max.X && Tiles.Min.Y <= Tiles.Max.Y; }
	bool Reaches(int32 X, int32 Y) const
	{
		if (X < Tiles.Min.X || X > Tiles.Max.X || Y < Tiles.Min.Y || Y > Tiles.Max.Y) return false;
		if (!bSegment) return true;
		const FIntPoint& Run = Rows[X - Tiles.Min.X];
		return Y >= Run.X && Y <= Run.Y;
	}
};

// CityEditGpu wave 6 G6: the ground tiles a segment passes through with GroundTileMargin round each, by the gathering's own test
// (GroundSegmentReachesBox), of those it looked at: the tiles round the segment's box and one more each way, should rounding let it through
// there. In a column the rows it passes through are one run (the test's bounds only grow with the row, and each of its steps is monotonic), so
// they are found from either end: a few tests a column, where every tile was tested.
void CSCityGroundResident_SegmentTiles(const FVector2D& A, const FVector2D& B, double TileCm, FCSCityGroundResident_Element& Out)
{
	Out.bSegment = true;
	Out.A = A;
	Out.B = B;
	Out.Rows.Reset();
	Out.Tiles = FIntRect(0, 0, -1, -1);
	int32 X0, X1, Y0, Y1;
	CSCityGroundResident_Span(FMath::Min(A.X, B.X), FMath::Max(A.X, B.X), TileCm, GroundTileMargin, X0, X1);
	CSCityGroundResident_Span(FMath::Min(A.Y, B.Y), FMath::Max(A.Y, B.Y), TileCm, GroundTileMargin, Y0, Y1);
	if (X0 > X1 || Y0 > Y1) return;
	auto In = [&A, &B, TileCm](int32 X, int32 Y) { return GroundSegmentReachesBox(A, B, GroundTileRound(FIntPoint(X, Y), TileCm)); };
	TArray<FIntPoint, TInlineAllocator<8>> Runs;
	FIntRect Box(MAX_int32, MAX_int32, MIN_int32, MIN_int32);
	for (int32 X = X0 - 1; X <= X1 + 1; X++)
	{
		int32 First = Y0 - 1;
		while (First <= Y1 + 1 && !In(X, First)) First++;
		int32 Last = Y1 + 1;
		while (Last >= First && !In(X, Last)) Last--;
		Runs.Add(FIntPoint(First, Last));
		if (First > Last) continue;
		Box.Min = Box.Min.ComponentMin(FIntPoint(X, First));
		Box.Max = Box.Max.ComponentMax(FIntPoint(X, Last));
	}
	if (Box.Min.X > Box.Max.X) return;
	Out.Tiles = Box;
	for (int32 X = Box.Min.X; X <= Box.Max.X; X++) Out.Rows.Add(Runs[X - (X0 - 1)]);
}

// A road's surface quads or outer edges as the road sets take them, each with the tiles its box reaches with the road's reach round each, of
// those the road's control points reach.
void CSCityGroundResident_RoadElements(EGroundInput Kind, const FGroundResidentRoad& Road, double TileCm, TArray<FCSCityGroundResident_Element>& Out)
{
	Out.Reset();
	if (Kind == EGroundInput::Surfaces && Road.Surfaces)
	{
		for (const FGroundSurface& Surface : *Road.Surfaces)
		{
			FCSCityGroundResident_Element& One = Out.AddDefaulted_GetRef();
			for (int32 P = 0; P < 4; P++)
			{
				One.Xs[P] = Surface.P[P].X;
				One.Ys[P] = Surface.P[P].Y;
				One.Box += FVector2D(Surface.P[P]);
			}
			One.NumPoints = 4;
			One.Consts[0] = CSCityGroundResident_Floats(float(Surface.P[0].Z), float(Surface.P[1].Z), float(Surface.P[2].Z), float(Surface.P[3].Z));
		}
	}
	if (Kind == EGroundInput::Borders && Road.Borders)
	{
		for (const FGroundBorder& Border : *Road.Borders)
		{
			FCSCityGroundResident_Element& One = Out.AddDefaulted_GetRef();
			One.Xs[0] = Border.A.X;
			One.Ys[0] = Border.A.Y;
			One.Xs[1] = Border.B.X;
			One.Ys[1] = Border.B.Y;
			One.NumPoints = 2;
			One.Box += FVector2D(Border.A);
			One.Box += FVector2D(Border.B);
			One.Consts[0] = CSCityGroundResident_Floats(float(Border.A.Z), float(Border.B.Z), 0.0f, 0.0f);
			One.ZLow = FMath::Min(Border.A.Z, Border.B.Z);
			One.ZHigh = FMath::Max(Border.A.Z, Border.B.Z);
		}
	}
	for (FCSCityGroundResident_Element& One : Out) One.Tiles = CSCityGroundResident_RectOf(One.Box, TileCm, Road.Reach, &Road.Tiles);
}

// An outline's edges: their ways before and after, the tops either side, taken by the tiles their segments pass through.
void CSCityGroundResident_EdgeElements(TConstArrayView<FGroundTerraceEdge> Edges, double TileCm, TArray<FCSCityGroundResident_Element>& Out)
{
	Out.Reset();
	for (const FGroundTerraceEdge& Edge : Edges)
	{
		FCSCityGroundResident_Element& One = Out.AddDefaulted_GetRef();
		One.Consts[0] = CSCityGroundResident_Floats(float(Edge.Prev.X), float(Edge.Prev.Y), float(Edge.Next.X), float(Edge.Next.Y));
		One.Consts[1] = CSCityGroundResident_Floats(Edge.bLeft ? float(Edge.Left) : CSCityGroundResident_NoTerrace, Edge.bRight ? float(Edge.Right) : CSCityGroundResident_NoTerrace, 0.0f, 0.0f);
		One.Xs[0] = Edge.A.X;
		One.Ys[0] = Edge.A.Y;
		One.Xs[1] = Edge.B.X;
		One.Ys[1] = Edge.B.Y;
		One.NumPoints = 2;
		CSCityGroundResident_SegmentTiles(Edge.A, Edge.B, TileCm, One);
	}
}

// Plots: their front's way, half width and depth, taken by the tiles GroundLotTiles gives.
void CSCityGroundResident_LotElements(TConstArrayView<FGroundLot> Lots, double LotReach, double TileCm, TArray<FCSCityGroundResident_Element>& Out)
{
	Out.Reset();
	for (const FGroundLot& Lot : Lots)
	{
		FCSCityGroundResident_Element& One = Out.AddDefaulted_GetRef();
		const FVector2D Front = Lot.Front.GetSafeNormal();
		One.Consts[0] = CSCityGroundResident_Floats(float(Front.X), float(Front.Y), float(Lot.HalfWidth), float(Lot.HalfDepth));
		One.Xs[0] = Lot.Centre.X;
		One.Ys[0] = Lot.Centre.Y;
		One.NumPoints = 1;
		One.Tiles = GroundLotTiles(Lot, LotReach, TileCm);
	}
}

// A path's pieces: their half width, taken by the tiles whose box and margin a piece's box and half width reach.
void CSCityGroundResident_PathElements(TConstArrayView<FGroundPath> Pieces, double TileCm, TArray<FCSCityGroundResident_Element>& Out)
{
	Out.Reset();
	for (const FGroundPath& Piece : Pieces)
	{
		FCSCityGroundResident_Element& One = Out.AddDefaulted_GetRef();
		FBox2D Around(ForceInit);
		Around += Piece.A;
		Around += Piece.B;
		One.Tiles = CSCityGroundResident_RectOf(Around.ExpandBy(Piece.HalfWidth), TileCm, GroundTileMargin, nullptr);
		One.Consts[0] = CSCityGroundResident_Floats(float(Piece.HalfWidth), 0.0f, 0.0f, 0.0f);
		One.Xs[0] = Piece.A.X;
		One.Ys[0] = Piece.A.Y;
		One.Xs[1] = Piece.B.X;
		One.Ys[1] = Piece.B.Y;
		One.NumPoints = 2;
	}
}

// What an owner is made of as its kind compares it (plots, path pieces: plain doubles, no padding).
template <typename T>
TArray<uint8> CSCityGroundResident_Source(TConstArrayView<T> Items)
{
	TArray<uint8> Out;
	Out.SetNumUninitialized(Items.Num() * int32(sizeof(T)));
	if (Items.Num() > 0) FMemory::Memcpy(Out.GetData(), Items.GetData(), Out.Num());
	return Out;
}

template <typename T>
bool CSCityGroundResident_SameSource(const TArray<uint8>* Was, TConstArrayView<T> Items)
{
	return Was && Was->Num() == Items.Num() * int32(sizeof(T)) && (Items.Num() == 0 || FMemory::Memcmp(Was->GetData(), Items.GetData(), Was->Num()) == 0);
}

// The set must hold Need: grown (what it held copied) if it is shorter.
FRDGBufferRef CSCityGroundResident_Grow(FRDGBuilder& GraphBuilder, const TRefCountPtr<FRDGPooledBuffer>& Pooled, uint32 BytesPerElement, uint32 Need, const TCHAR* Name)
{
	const uint32 Had = Pooled.IsValid() ? Pooled->Desc.NumElements : 0u;
	if (Pooled.IsValid() && Had >= FMath::Max(Need, 1u)) return GraphBuilder.RegisterExternalBuffer(Pooled, Name);
	const uint32 Size = FMath::Max3(Need, Had * 2u, 256u);
	// Copied from when it grows again, and read back by the tests.
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(BytesPerElement, Size);
	Desc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Grown = GraphBuilder.CreateBuffer(Desc, Name);
	if (Pooled.IsValid() && Had > 0) AddCopyBufferPass(GraphBuilder, Grown, 0, GraphBuilder.RegisterExternalBuffer(Pooled, Name), 0, uint64(Had) * BytesPerElement);
	else AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Grown), 0u);
	return Grown;
}
}

// CityEditGpu G3 (the roads), wave 6 G6 (every kind): one kind's set kept by owner (CSCityGroundResident.h). An owner's elements are a block of
// their own: their descriptors (a uint4 each: its record, the columns and rows of tiles its values cover, its flags), then each element's record
// and its columns' and rows' values right after it, and a segment's rows a column after those. A tile's entries are a run of their own, the
// owners that reach it in the order of their keys, each owner's elements in theirs; the GPU writes them (GroundResidentIndexCS) from the work
// items the CPU lists: an owner's share of a tile, where in the run it goes and how many it takes.
class FGroundKeyedSetLive
{
public:
	explicit FGroundKeyedSetLive(EGroundInput InKind) : Kind(InKind), Stride(1u + CSCityGroundResident_Consts[int32(InKind)]) {}

	const EGroundInput Kind;
	const uint32 Stride;
	double TileCm = 0.0;
	uint32 Version = 0;
	bool bMade = false;
	// Made anew since the last update (or never made): the next update is the whole set's.
	bool bAnew = true;
	TSharedRef<FGroundInputSetGpu> Gpu = MakeShared<FGroundInputSetGpu>();

	// How many of an owner's elements reach a tile, and their heights (borders).
	struct FOwnerTile
	{
		uint32 Count = 0;
		double ZLow = 0.0;
		double ZHigh = 0.0;
	};
	// An element as the tests' reference index takes it: its record, its tiles, and a segment's ends (where they are in its owner's Ends).
	struct FRef
	{
		uint32 Record = 0;
		FIntRect Tiles;
		int32 Ends = INDEX_NONE;
	};
	// An owner: its block (where, as given, as used), how many descriptors start it, the tiles its elements reach, what it was made of (as its
	// kind compares it; empty for the others), its elements for the tests' reference (and its segments' ends, two each).
	struct FOwner
	{
		uint32 Block = 0;
		uint32 Size = 0;
		uint32 Rows = 0;
		uint32 Elements = 0;
		TMap<FIntPoint, FOwnerTile> Tiles;
		TArray<uint8> Source;
		TArray<FRef> Refs;
		TArray<FVector2D> Ends;
	};
	TMap<uint64, FOwner> Owners;
	// A tile: its owners in the order of their keys (how many of each one's elements reach it, their heights), how many in all, its run in the
	// index, its heights.
	struct FTileOwner
	{
		uint64 Owner = 0;
		uint32 Count = 0;
		double ZLow = 0.0;
		double ZHigh = 0.0;
	};
	struct FTile
	{
		TArray<FTileOwner> Owners;
		uint32 Count = 0;
		uint32 Block = 0;
		uint32 Size = 0;
		FVector2D Heights = FVector2D::ZeroVector;
	};
	TMap<FIntPoint, FTile> Tiles;
	FCSCityGroundResident_Blocks Data;
	FCSCityGroundResident_Blocks Index;
	int32 NumElements = 0;
	int64 Rows = 0;
	// What the next flush writes: the records' and values' words, and the index's work items (two uint4s each).
	TArray<uint32> DataAt;
	TArray<FUintVector4> DataValues;
	TArray<FUintVector4> Work;
	// The versions made, while one may still be held.
	TArray<TPair<uint32, TWeakPtr<const FGroundInputSet>>> Made;
	// The update on: the version it makes, the tiles it touched, what it did.
	uint32 Next = 0;
	TSet<FIntPoint> Touched;
	FGroundRoadUpdateStats Stats;

	void Reset(double InTileCm)
	{
		TileCm = InTileCm;
		Version = 0;
		bMade = false;
		Owners.Reset();
		Tiles.Reset();
		Data.Reset();
		Index.Reset();
		NumElements = 0;
		Rows = 0;
		DataAt.Reset();
		DataValues.Reset();
		Work.Reset();
		Made.Reset();
		Touched.Reset();
		bAnew = true;
		// Versions still held keep the buffers they hold: these are new ones.
		Gpu = MakeShared<FGroundInputSetGpu>();
	}

	// The oldest version still held (Now if none is).
	uint32 Oldest(uint32 Now)
	{
		uint32 Out = Now;
		for (int32 I = 0; I < Made.Num();)
		{
			if (!Made[I].Value.IsValid())
			{
				Made.RemoveAtSwap(I, EAllowShrinking::No);
				continue;
			}
			Out = FMath::Min(Out, Made[I].Key);
			I++;
		}
		return Out;
	}

	// An update starts: what no version still held reads is free again.
	void Begin()
	{
		Next = Version + 1;
		const uint32 Held = Oldest(Next);
		Data.Reclaim(Held);
		Index.Reclaim(Held);
		Touched.Reset();
		Stats = FGroundRoadUpdateStats();
		Stats.bWhole = bAnew;
		bAnew = false;
	}

	const TArray<uint8>* SourceOf(uint64 Key) const
	{
		const FOwner* Of = Owners.Find(Key);
		return Of ? &Of->Source : nullptr;
	}

	// An owner taken out (if it is in): its block let go, its counts taken off its tiles.
	void Remove(uint64 Key)
	{
		FOwner Gone;
		if (!Owners.RemoveAndCopyValue(Key, Gone)) return;
		for (const TPair<FIntPoint, FOwnerTile>& Pair : Gone.Tiles)
		{
			Touched.Add(Pair.Key);
			FTile* Of = Tiles.Find(Pair.Key);
			if (!Of) continue;
			const int32 At = Algo::LowerBoundBy(Of->Owners, Key, &FTileOwner::Owner);
			if (!Of->Owners.IsValidIndex(At) || Of->Owners[At].Owner != Key) continue;
			Of->Count -= Of->Owners[At].Count;
			Of->Owners.RemoveAt(At, EAllowShrinking::No);
		}
		Data.Retire(Gone.Block, Gone.Size, Next);
		Rows -= Gone.Rows;
		NumElements -= int32(Gone.Elements);
		Stats.Removed++;
	}

	// An owner put in (not in yet): its elements that reach any tile in a block of their own (descriptors, records, values, a segment's rows),
	// written by the next flush, and counted in each tile they reach.
	void Add(uint64 Key, TConstArrayView<FCSCityGroundResident_Element> Elements, TArray<uint8>&& Source)
	{
		FOwner& Into = Owners.Add(Key);
		Into.Source = MoveTemp(Source);
		Stats.Added++;
		uint32 Count = 0;
		uint32 Need = 0;
		for (const FCSCityGroundResident_Element& One : Elements)
		{
			if (!One.HasTiles()) continue;
			const uint32 Columns = uint32(One.Tiles.Max.X - One.Tiles.Min.X + 1);
			const uint32 TileRows = uint32(One.Tiles.Max.Y - One.Tiles.Min.Y + 1);
			Count++;
			Need += 1u + Stride + Columns + TileRows + (One.bSegment ? Columns : 0u);
		}
		if (Count == 0) return;
		Into.Block = Data.Allocate(Need, Into.Size);
		Into.Rows = Need;
		Into.Elements = Count;
		Into.Refs.Reserve(int32(Count));
		uint32 Desc = Into.Block;
		uint32 At = Into.Block + Count;
		TArray<FUintVector4> Values;
		for (const FCSCityGroundResident_Element& One : Elements)
		{
			if (!One.HasTiles()) continue;
			const FIntRect& Box = One.Tiles;
			const uint32 Columns = uint32(Box.Max.X - Box.Min.X + 1);
			const uint32 TileRows = uint32(Box.Max.Y - Box.Min.Y + 1);
			// Its descriptor; its record (where its values start, absolute), its constants; its values right after it.
			DataAt.Add(Desc++);
			DataValues.Add(FUintVector4(At, Columns, TileRows, One.bSegment ? CSCityGroundResident_Segment : 0u));
			DataAt.Add(At);
			DataValues.Add(FUintVector4(uint32(Box.Min.X), uint32(Box.Min.Y), At + Stride, At + Stride + Columns));
			for (uint32 C = 1; C < Stride; C++)
			{
				DataAt.Add(At + C);
				DataValues.Add(One.Consts[C - 1]);
			}
			Values.Reset();
			CSCityGroundResident_Values(One.Xs, One.Ys, One.NumPoints, Box, TileCm, Values);
			for (int32 V = 0; V < Values.Num(); V++)
			{
				DataAt.Add(At + Stride + uint32(V));
				DataValues.Add(Values[V]);
			}
			const uint32 After = At + Stride + uint32(Values.Num());
			// A segment's rows a column, as int: the index pass's alone (the pack and the fingerprint never read them).
			for (int32 C = 0; One.bSegment && C < One.Rows.Num(); C++)
			{
				DataAt.Add(After + uint32(C));
				DataValues.Add(FUintVector4(uint32(One.Rows[C].X), uint32(One.Rows[C].Y), 0u, 0u));
			}
			for (int32 Y = Box.Min.Y; Y <= Box.Max.Y; Y++)
			{
				for (int32 X = Box.Min.X; X <= Box.Max.X; X++)
				{
					if (!One.Reaches(X, Y)) continue;
					FOwnerTile& Here = Into.Tiles.FindOrAdd(FIntPoint(X, Y));
					Here.ZLow = Here.Count == 0 ? One.ZLow : FMath::Min(Here.ZLow, One.ZLow);
					Here.ZHigh = Here.Count == 0 ? One.ZHigh : FMath::Max(Here.ZHigh, One.ZHigh);
					Here.Count++;
				}
			}
			FRef& Ref = Into.Refs.AddDefaulted_GetRef();
			Ref.Record = At;
			Ref.Tiles = Box;
			if (One.bSegment)
			{
				Ref.Ends = Into.Ends.Num();
				Into.Ends.Add(One.A);
				Into.Ends.Add(One.B);
			}
			At = After + (One.bSegment ? Columns : 0u);
		}
		Stats.RowsUploaded += Need;
		Rows += Need;
		NumElements += int32(Count);
		for (const TPair<FIntPoint, FOwnerTile>& Pair : Into.Tiles)
		{
			FTile& Of = Tiles.FindOrAdd(Pair.Key);
			const int32 Place = Algo::LowerBoundBy(Of.Owners, Key, &FTileOwner::Owner);
			Of.Owners.Insert(FTileOwner{ Key, Pair.Value.Count, Pair.Value.ZLow, Pair.Value.ZHigh }, Place);
			Of.Count += Pair.Value.Count;
			Touched.Add(Pair.Key);
		}
	}

	// A tile whose owners changed: a run of its own (gone with none), and a work item an owner for the GPU to fill it with.
	void Remake(const FIntPoint& Key)
	{
		FTile* Of = Tiles.Find(Key);
		if (!Of) return;
		Index.Retire(Of->Block, Of->Size, Next);
		Of->Size = 0;
		if (Of->Count == 0)
		{
			Tiles.Remove(Key);
			return;
		}
		Of->Block = Index.Allocate(Of->Count, Of->Size);
		Of->Heights = FVector2D(Of->Owners[0].ZLow, Of->Owners[0].ZHigh);
		uint32 At = Of->Block;
		for (const FTileOwner& One : Of->Owners)
		{
			const FOwner& Owner = Owners.FindChecked(One.Owner);
			Work.Add(FUintVector4(Owner.Block, Owner.Elements, At, One.Count));
			Work.Add(FUintVector4(uint32(Key.X), uint32(Key.Y), 0u, 0u));
			At += One.Count;
			Of->Heights.X = FMath::Min(Of->Heights.X, One.ZLow);
			Of->Heights.Y = FMath::Max(Of->Heights.Y, One.ZHigh);
		}
		Stats.EntriesUploaded += Of->Count;
		Stats.WorkItems += Of->Owners.Num();
	}

	// The update's end: the tiles it touched made again, and a version of the set published and flushed. Null when nothing changed (a set never
	// made is made, empty or not).
	TSharedPtr<FGroundInputSet> End()
	{
		if (bMade && Stats.Added + Stats.Removed == 0) return nullptr;
		Version = Next;
		bMade = true;
		for (const FIntPoint& Key : Touched) Remake(Key);
		Stats.TilesTouched = Touched.Num();
		Stats.Rows = Rows;
		Stats.Owners = Owners.Num();
		const TSharedRef<FGroundInputSet> Set = Publish(Version);
		Flush();
		return Set;
	}

	// The set as it stands, a version that shares the buffers.
	TSharedRef<FGroundInputSet> Publish(uint32 InVersion)
	{
		const TSharedRef<FGroundInputSet> Set = MakeShared<FGroundInputSet>();
		Set->Kind = Kind;
		Set->TileCm = TileCm;
		Set->NumElements = NumElements;
		Set->Gpu = Gpu;
		Set->Tiles.Reserve(Tiles.Num());
		for (const TPair<FIntPoint, FTile>& Pair : Tiles)
		{
			Set->Tiles.Add(Pair.Key, FGroundInputSlice{ Pair.Value.Block, Pair.Value.Count });
			if (Kind == EGroundInput::Borders) Set->Heights.Add(Pair.Key, Pair.Value.Heights);
		}
		Made.Add({ InVersion, Set });
		return Set;
	}

	// What changed written into the buffers (grown first), on the render thread before anything that reads this version: the blocks' words,
	// then the index's runs by the GPU.
	void Flush()
	{
		const int32 NumWork = Work.Num() / 2;
		ENQUEUE_RENDER_COMMAND(CSCityGroundResidentUpdate)([Gpu = Gpu, DataEnd = Data.End, IndexEnd = Index.End, DataAt = MoveTemp(DataAt), DataValues = MoveTemp(DataValues),
			Work = MoveTemp(Work), NumWork, Name = CSCityGroundResident_Names[int32(Kind)]](FRHICommandListImmediate& RHICmdList)
		{
			FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityGroundResident.Update"));
			const FRDGBufferRef DataBuffer = CSCityGroundResident_Grow(GraphBuilder, Gpu->Data, sizeof(FUintVector4), DataEnd, Name);
			const FRDGBufferRef IndexBuffer = CSCityGroundResident_Grow(GraphBuilder, Gpu->Entries, sizeof(uint32), IndexEnd, TEXT("CSCityGroundResident.Entries"));
			FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GMaxRHIFeatureLevel);
			if (DataAt.Num() > 0)
			{
				FCSCityGroundResidentPatchCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGroundResidentPatchCS::FParameters>();
				Params->PatchOffsets = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, DataAt, TEXT("CSCityGroundResident.PatchOffsets"), false, true).SRV;
				Params->PatchValues = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, DataValues, TEXT("CSCityGroundResident.PatchValues"), false, true).SRV;
				Params->PatchData = GraphBuilder.CreateUAV(DataBuffer);
				Params->PatchCount = uint32(DataAt.Num());
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGroundResident.Patch"), TShaderMapRef<FCSCityGroundResidentPatchCS>(ShaderMap), Params, FComputeShaderUtils::GetGroupCount(DataAt.Num(), 64));
			}
			if (NumWork > 0)
			{
				// A thread group a work item, in rows of at most 65535.
				const int32 GroupsX = FMath::Min(NumWork, CSCityGroundResident_GroupsX);
				FCSCityGroundResidentIndexCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGroundResidentIndexCS::FParameters>();
				Params->IndexData = GraphBuilder.CreateSRV(DataBuffer);
				Params->IndexWork = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Work, TEXT("CSCityGroundResident.Work"), false, true).SRV;
				Params->IndexEntries = GraphBuilder.CreateUAV(IndexBuffer);
				Params->IndexWorkCount = uint32(NumWork);
				Params->IndexGroupsX = uint32(GroupsX);
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGroundResident.Index (%d)", NumWork), TShaderMapRef<FCSCityGroundResidentIndexCS>(ShaderMap), Params,
					FIntVector(GroupsX, FMath::DivideAndRoundUp(NumWork, GroupsX), 1));
			}
			GraphBuilder.QueueBufferExtraction(DataBuffer, &Gpu->Data, ERHIAccess::SRVMask);
			GraphBuilder.QueueBufferExtraction(IndexBuffer, &Gpu->Entries, ERHIAccess::SRVMask);
			GraphBuilder.Execute();
		});
		DataAt.Reset();
		DataValues.Reset();
		Work.Reset();
	}
};

uint32 GroundInputRows(EGroundInput Kind)
{
	return CSCityGroundResident_Rows[int32(Kind)];
}

uint32 GroundInputConsts(EGroundInput Kind)
{
	return CSCityGroundResident_Consts[int32(Kind)];
}

FGroundInputSlice FGroundInputSet::Slice(const FIntPoint& Key) const
{
	const FGroundInputSlice* Found = Tiles.Find(Key);
	return Found ? *Found : FGroundInputSlice();
}

FGroundInputSlice FGroundInputsSnapshot::Slice(EGroundInput Kind, const FIntPoint& Key) const
{
	const FGroundInputSet* Of = Set(Kind);
	return Of ? Of->Slice(Key) : FGroundInputSlice();
}

bool FGroundInputsSnapshot::BorderHeights(const FIntPoint& Key, double& OutLow, double& OutHigh) const
{
	const FGroundInputSet* Borders = Set(EGroundInput::Borders);
	const FVector2D* Range = Borders ? Borders->Heights.Find(Key) : nullptr;
	if (!Range) return false;
	OutLow = Range->X;
	OutHigh = Range->Y;
	return true;
}

FBox2D GroundTileRound(const FIntPoint& Key, double TileCm)
{
	// As ACSRoadNetworkActor::WriteGroundTiles makes a tile's box and its round.
	const FVector2D Min(Key.X * TileCm, Key.Y * TileCm);
	const FBox2D Over(Min, Min + FVector2D(TileCm));
	return Over.ExpandBy(GroundTileMargin);
}

FIntRect GroundLotTiles(const FGroundLot& Lot, double LotReach, double TileCm)
{
	// As the network's TilesAround has the box of its middle and its radius and the reach round it.
	const double Reach = FMath::Sqrt(FMath::Square(Lot.HalfWidth) + FMath::Square(Lot.HalfDepth)) + LotReach;
	return FIntRect(FMath::FloorToInt32((Lot.Centre.X - Reach) / TileCm), FMath::FloorToInt32((Lot.Centre.Y - Reach) / TileCm), FMath::FloorToInt32((Lot.Centre.X + Reach) / TileCm),
		FMath::FloorToInt32((Lot.Centre.Y + Reach) / TileCm));
}

uint64 GroundTileOwnerKey(const FIntPoint& Tile)
{
	// Each coordinate's sign bit turned over, so that the keys' order is the signed rows' and then columns'.
	return (uint64(uint32(Tile.Y) ^ 0x80000000u) << 32) | uint64(uint32(Tile.X) ^ 0x80000000u);
}

void PathsChanged()
{
	GCSCityGroundResident_Paths.fetch_add(1u, std::memory_order_relaxed);
}

uint32 PathsRevision()
{
	return GCSCityGroundResident_Paths.load(std::memory_order_relaxed);
}

FGroundInputsResident::FGroundInputsResident() = default;
FGroundInputsResident::~FGroundInputsResident() = default;

FGroundKeyedSetLive& FGroundInputsResident::LiveOf(EGroundInput Kind)
{
	TUniquePtr<FGroundKeyedSetLive>& Slot = Live[int32(Kind)];
	if (!Slot) Slot = MakeUnique<FGroundKeyedSetLive>(Kind);
	return *Slot;
}

void FGroundInputsResident::Made(EGroundInput Kind, const TSharedRef<FGroundInputSet>& Set)
{
	Sets[int32(Kind)] = Set;
	Uploads[int32(Kind)]++;
	Last.Reset();
}

bool FGroundInputsResident::Finish(EGroundInput Kind, TSet<FIntPoint>* OutTiles)
{
	FGroundKeyedSetLive& Set = LiveOf(Kind);
	const TSharedPtr<FGroundInputSet> Version = Set.End();
	if (!Version) return false;
	const int32 K = int32(Kind);
	Stats[K] = Set.Stats;
	FGroundRoadUpdateStats& Total = Totals[K];
	Total.Kept++;
	Total.Added += Set.Stats.Added;
	Total.Removed += Set.Stats.Removed;
	Total.RowsUploaded += Set.Stats.RowsUploaded;
	Total.EntriesUploaded += Set.Stats.EntriesUploaded;
	Total.WorkItems += Set.Stats.WorkItems;
	Total.bWhole |= Set.Stats.bWhole;
	Total.Rows = Set.Stats.Rows;
	Total.Owners = Set.Stats.Owners;
	TotalTouched[K].Append(Set.Touched);
	Total.TilesTouched = TotalTouched[K].Num();
	if (OutTiles) OutTiles->Append(Set.Touched);
	Made(Kind, Version.ToSharedRef());
	return true;
}

void FGroundInputsResident::MarkForTest()
{
	for (int32 K = 0; K < GroundInputKinds; K++)
	{
		Totals[K] = FGroundRoadUpdateStats();
		TotalTouched[K].Reset();
	}
}

void FGroundInputsResident::Reset()
{
	for (TSharedPtr<const FGroundInputSet>& Set : Sets) Set.Reset();
	for (TUniquePtr<FGroundKeyedSetLive>& Set : Live) Set.Reset();
	Last.Reset();
	PathWorld.Reset();
	PathKeys.Reset();
	EdgeField.Reset();
	bEdges = false;
	EdgeTileCells = 0;
	LotReach = -1.0;
}

bool FGroundInputsResident::UpdatePaths(const UWorld* World, double InTileCm, TSet<FIntPoint>* OutTiles)
{
	// The paths in the order of their keys (GatherGroundTerraces' order).
	TArray<const ACSCityPathActor*> Paths;
	if (World) for (const ACSCityPathActor* Path : TActorRange<ACSCityPathActor>(const_cast<UWorld*>(World))) if (IsValid(Path)) Paths.Add(Path);
	Paths.Sort([](const ACSCityPathActor& A, const ACSCityPathActor& B) { return GroundPathKey(A) < GroundPathKey(B); });
	TArray<uint64> Keys;
	Keys.Reserve(Paths.Num());
	for (const ACSCityPathActor* Path : Paths) Keys.Add(GroundPathKey(*Path));
	const uint32 Revision = PathsRevision();
	FGroundKeyedSetLive& Set = LiveOf(EGroundInput::Paths);
	const bool bWhole = !Set.bMade || Set.TileCm != InTileCm || PathWorld.Get() != World;
	if (!bWhole && PathRevision == Revision && PathKeys == Keys) return false;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityGroundResident_Paths);
	// CityEditGpu wave 6 G6: path by path, those whose pieces changed put in again; made anew, every tile it had looked at again too.
	if (bWhole)
	{
		if (OutTiles) for (const TPair<FIntPoint, FGroundKeyedSetLive::FTile>& Pair : Set.Tiles) OutTiles->Add(Pair.Key);
		Set.Reset(InTileCm);
	}
	PathWorld = World;
	PathRevision = Revision;
	PathKeys = Keys;
	Set.Begin();
	TSet<uint64> Listed;
	Listed.Append(Keys);
	TArray<uint64> Gone;
	for (const TPair<uint64, FGroundKeyedSetLive::FOwner>& Pair : Set.Owners) if (!Listed.Contains(Pair.Key)) Gone.Add(Pair.Key);
	for (const uint64 Key : Gone) Set.Remove(Key);
	TArray<FGroundPath> Pieces;
	TArray<FCSCityGroundResident_Element> Elements;
	for (int32 I = 0; I < Paths.Num(); I++)
	{
		GroundPathPieces(*Paths[I], Pieces);
		if (CSCityGroundResident_SameSource<FGroundPath>(Set.SourceOf(Keys[I]), Pieces))
		{
			Set.Stats.Kept++;
			continue;
		}
		Set.Remove(Keys[I]);
		CSCityGroundResident_PathElements(Pieces, InTileCm, Elements);
		Set.Add(Keys[I], Elements, CSCityGroundResident_Source<FGroundPath>(Pieces));
	}
	return Finish(EGroundInput::Paths, OutTiles);
}

bool FGroundInputsResident::UpdateTerraceEdges(const ACSCityFieldActor* Field, double InTileCm, TSet<FIntPoint>* OutTiles, bool* bOutEvery)
{
	// The field's outlines only where it has terraces, as GatherGroundTerraces takes them, kept a terrace tile at a time (CityEditGpu wave 6
	// G6): the tiles that came out different since the set was made put in again.
	if (bOutEvery) *bOutEvery = false;
	const ACSCityFieldActor* Terraced = Field && Field->HasTerraces() ? Field : nullptr;
	uint32 Revision = 0;
	const FTerraceTileCache* Cache = nullptr;
	if (Terraced)
	{
		Terraced->TerraceChains();
		Revision = Terraced->TerraceOutlineRevision();
		Cache = Terraced->TerraceTileCacheForGround();
	}
	const double Step = Terraced ? double(Terraced->TerraceStep) : 0.0;
	const int32 TileCells = Cache ? Cache->GetTileCells() : 0;
	FGroundKeyedSetLive& Set = LiveOf(EGroundInput::TerraceEdges);
	const bool bSameField = Set.bMade && Set.TileCm == InTileCm && EdgeField.Get() == Terraced && bEdges == (Terraced != nullptr) && TerraceStep == Step && EdgeTileCells == TileCells;
	if (bSameField && OutlineRevision == Revision) return false;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityGroundResident_TerraceEdges);
	// CityEditGpu B4 (wave 4 W): the terrace tiles that came out different since the set was last made (at the top of CSCityGroundResident.h):
	// their edges are made again (wave 6 G6), and the ground tiles they reach, each tile's box TerraceTileReach round it and the ground tile's
	// margin, looked at for the cells their cuts moved; every terrace tile's edges, and every ground tile, when the field cannot say, or the set
	// was made for another field, tile size or step, or none.
	TArray<FIntPoint> Changed;
	int32 Cells = 0;
	const bool bPatch = bSameField && Terraced && Cache && Terraced->TerraceTilesChangedSince(OutlineRevision, Changed, Cells) && Cells == TileCells;
	if (bPatch && OutTiles)
	{
		for (const FIntPoint& Tile : Changed)
		{
			const FIntRect Reached = CSCityGroundResident_RectOf(TerraceTileBox(Tile, Cells).ExpandBy(TerraceTileReach * TerraceCellCm), InTileCm, GroundTileMargin, nullptr);
			for (int32 Y = Reached.Min.Y; Y <= Reached.Max.Y; Y++) for (int32 X = Reached.Min.X; X <= Reached.Max.X; X++) OutTiles->Add(FIntPoint(X, Y));
		}
	}
	if (bOutEvery) *bOutEvery = !bPatch;
	EdgeField = Terraced;
	bEdges = Terraced != nullptr;
	OutlineRevision = Revision;
	TerraceStep = Step;
	EdgeTileCells = TileCells;
	if (!bPatch)
	{
		if (OutTiles) for (const TPair<FIntPoint, FGroundKeyedSetLive::FTile>& Pair : Set.Tiles) OutTiles->Add(Pair.Key);
		Set.Reset(InTileCm);
		Changed = Cache ? Cache->Keys() : TArray<FIntPoint>();
	}
	auto EdgesOf = [Terraced, Cache](const FIntPoint& Tile, TArray<FGroundTerraceEdge>& Out)
	{
		Out.Reset();
		if (Terraced && Cache) GroundTerraceTileEdges(*Terraced, *Cache, Tile, Out);
	};
	return PatchTerraceTiles(Changed, EdgesOf, OutTiles);
}

bool FGroundInputsResident::PatchTerraceTiles(TConstArrayView<FIntPoint> Tiles, TFunctionRef<void(const FIntPoint&, TArray<FGroundTerraceEdge>&)> EdgesOf, TSet<FIntPoint>* OutTiles)
{
	FGroundKeyedSetLive& Set = LiveOf(EGroundInput::TerraceEdges);
	Set.Begin();
	TArray<FGroundTerraceEdge> Edges;
	TArray<FCSCityGroundResident_Element> Elements;
	for (const FIntPoint& Tile : Tiles)
	{
		const uint64 Key = GroundTileOwnerKey(Tile);
		Set.Remove(Key);
		EdgesOf(Tile, Edges);
		if (Edges.Num() == 0) continue;
		CSCityGroundResident_EdgeElements(Edges, Set.TileCm, Elements);
		Set.Add(Key, Elements, TArray<uint8>());
	}
	return Finish(EGroundInput::TerraceEdges, OutTiles);
}

bool FGroundInputsResident::UpdateLots(const TMap<FIntPoint, TArray<FGroundLot>>& ByTile, TConstArrayView<FGroundLot> Reserved, double InLotReach, double InTileCm, TSet<FIntPoint>* OutTiles)
{
	FGroundKeyedSetLive& Set = LiveOf(EGroundInput::Lots);
	// CityEditGpu wave 6 G6: a building tile at a time (and the reserved blocks as one), those whose plots changed put in again; made anew with
	// another tile size or reach, every tile it had looked at again too.
	const bool bWhole = !Set.bMade || Set.TileCm != InTileCm || LotReach != InLotReach;
	if (bWhole)
	{
		if (OutTiles) for (const TPair<FIntPoint, FGroundKeyedSetLive::FTile>& Pair : Set.Tiles) OutTiles->Add(Pair.Key);
		Set.Reset(InTileCm);
		LotReach = InLotReach;
	}
	Set.Begin();
	TSet<uint64> Listed;
	Listed.Reserve(ByTile.Num() + 1);
	for (const TPair<FIntPoint, TArray<FGroundLot>>& Pair : ByTile) Listed.Add(GroundTileOwnerKey(Pair.Key));
	if (Reserved.Num() > 0) Listed.Add(CSCityGroundResident_Reserved);
	TArray<uint64> Gone;
	for (const TPair<uint64, FGroundKeyedSetLive::FOwner>& Pair : Set.Owners) if (!Listed.Contains(Pair.Key)) Gone.Add(Pair.Key);
	for (const uint64 Key : Gone) Set.Remove(Key);
	TArray<FCSCityGroundResident_Element> Elements;
	auto Put = [&](uint64 Key, TConstArrayView<FGroundLot> Lots)
	{
		if (CSCityGroundResident_SameSource<FGroundLot>(Set.SourceOf(Key), Lots))
		{
			Set.Stats.Kept++;
			return;
		}
		Set.Remove(Key);
		if (Lots.Num() == 0) return;
		CSCityGroundResident_LotElements(Lots, InLotReach, InTileCm, Elements);
		Set.Add(Key, Elements, CSCityGroundResident_Source<FGroundLot>(Lots));
	};
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityGroundResident_Lots);
	for (const TPair<FIntPoint, TArray<FGroundLot>>& Pair : ByTile) Put(GroundTileOwnerKey(Pair.Key), Pair.Value);
	if (Reserved.Num() > 0) Put(CSCityGroundResident_Reserved, Reserved);
	return Finish(EGroundInput::Lots, OutTiles);
}

bool FGroundInputsResident::UpdateRoads(TConstArrayView<FGroundResidentRoad> Roads, double InTileCm, TSet<FIntPoint>& OutTiles)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityGroundResident_Roads);
	TMap<uint64, const FGroundResidentRoad*> ByKey;
	ByKey.Reserve(Roads.Num());
	for (const FGroundResidentRoad& Road : Roads) ByKey.Add(Road.Key, &Road);
	bool bChanged = false;
	TArray<FCSCityGroundResident_Element> Elements;
	for (int32 K = 0; K < 2; K++)
	{
		const EGroundInput Kind = K == 0 ? EGroundInput::Surfaces : EGroundInput::Borders;
		FGroundKeyedSetLive& Set = LiveOf(Kind);
		// Another tile size: every road taken anew (the versions still held keep their buffers).
		if (!Set.bMade || Set.TileCm != InTileCm) Set.Reset(InTileCm);
		Set.Begin();
		// Gone or changed: taken out.
		TArray<uint64> Out;
		for (const TPair<uint64, FGroundKeyedSetLive::FOwner>& Pair : Set.Owners)
		{
			const FGroundResidentRoad* const* Now = ByKey.Find(Pair.Key);
			if (!Now || (*Now)->bChanged) Out.Add(Pair.Key);
		}
		for (const uint64 Key : Out) Set.Remove(Key);
		// New or changed: put in.
		for (const FGroundResidentRoad& Road : Roads)
		{
			if (Set.Owners.Contains(Road.Key))
			{
				Set.Stats.Kept++;
				continue;
			}
			CSCityGroundResident_RoadElements(Kind, Road, InTileCm, Elements);
			Set.Add(Road.Key, Elements, TArray<uint8>());
		}
		if (!Finish(Kind, &OutTiles)) continue;
		bChanged = true;
		RoadStats[K] = Stats[int32(Kind)];
	}
	return bChanged;
}

TSharedRef<const FGroundInputsSnapshot> FGroundInputsResident::Snapshot()
{
	if (Last) return Last.ToSharedRef();
	const TSharedRef<FGroundInputsSnapshot> Made = MakeShared<FGroundInputsSnapshot>();
	for (int32 Kind = 0; Kind < GroundInputKinds; Kind++)
	{
		Made->Sets[Kind] = Sets[Kind];
		if (Sets[Kind]) Made->TileCm = Sets[Kind]->TileCm;
	}
	Last = Made;
	return Made;
}

bool FGroundInputsResident::IndexForTest(EGroundInput Kind, TMap<FIntPoint, TArray<uint32>>& OutCpu, TMap<FIntPoint, TArray<uint32>>& OutGpu) const
{
	OutCpu.Reset();
	OutGpu.Reset();
	const FGroundKeyedSetLive* Set = Live[int32(Kind)].Get();
	if (!Set || !Set->bMade) return false;
	// The CPU's: each tile's owners in their keys' order, each owner's elements in theirs, those its test has reach the tile (a box, or a
	// segment through the tile's box and margin, as the gathering tests it).
	for (const TPair<FIntPoint, FGroundKeyedSetLive::FTile>& Pair : Set->Tiles)
	{
		TArray<uint32>& Into = OutCpu.Add(Pair.Key);
		const FBox2D Round = GroundTileRound(Pair.Key, Set->TileCm);
		for (const FGroundKeyedSetLive::FTileOwner& One : Pair.Value.Owners)
		{
			const FGroundKeyedSetLive::FOwner* Owner = Set->Owners.Find(One.Owner);
			if (!Owner) continue;
			for (const FGroundKeyedSetLive::FRef& Ref : Owner->Refs)
			{
				const FIntRect& Box = Ref.Tiles;
				const bool bBox = Pair.Key.X >= Box.Min.X && Pair.Key.X <= Box.Max.X && Pair.Key.Y >= Box.Min.Y && Pair.Key.Y <= Box.Max.Y;
				if (bBox && (Ref.Ends == INDEX_NONE || GroundSegmentReachesBox(Owner->Ends[Ref.Ends], Owner->Ends[Ref.Ends + 1], Round))) Into.Add(Ref.Record);
			}
		}
	}
	// The GPU's: the whole index read back (the GPU idle first), each tile's run.
	TArray<uint32> Words;
	ENQUEUE_RENDER_COMMAND(CSCityGroundResidentIndexForTest)([Gpu = Set->Gpu, &Words](FRHICommandListImmediate& RHICmdList)
	{
		if (!Gpu->Entries.IsValid()) return;
		const uint32 Bytes = Gpu->Entries->Desc.NumElements * Gpu->Entries->Desc.BytesPerElement;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityGroundResident.IndexForTest"));
		TUniquePtr<FRHIGPUBufferReadback> Back = MakeUnique<FRHIGPUBufferReadback>(TEXT("CSCityGroundResident.IndexReadback"));
		AddEnqueueCopyPass(GraphBuilder, Back.Get(), GraphBuilder.RegisterExternalBuffer(Gpu->Entries, TEXT("CSCityGroundResident.Entries")), Bytes);
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !Back->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const void* Data = Back->Lock(Bytes))
		{
			Words.SetNumUninitialized(int32(Bytes / sizeof(uint32)));
			FMemory::Memcpy(Words.GetData(), Data, Bytes);
			Back->Unlock();
		}
	});
	FlushRenderingCommands();
	if (Words.Num() == 0) return false;
	for (const TPair<FIntPoint, FGroundKeyedSetLive::FTile>& Pair : Set->Tiles)
	{
		TArray<uint32>& Into = OutGpu.Add(Pair.Key);
		const int64 First = Pair.Value.Block;
		for (int64 I = First; I < First + int64(Pair.Value.Count); I++) Into.Add(Words.IsValidIndex(int32(I)) ? Words[int32(I)] : MAX_uint32);
	}
	return true;
}

FRDGBufferRef PackGroundInput(FRDGBuilder& GraphBuilder, const FGroundInputSet& Set, const FIntPoint& Key, bool bReadable)
{
	const FGroundInputSlice Slice = Set.Slice(Key);
	if (Slice.Count == 0) return nullptr;
	if (!ensureMsgf(Set.Gpu->Data.IsValid() && Set.Gpu->Entries.IsValid(), TEXT("CSCityGroundResident: a set read before its upload ran"))) return nullptr;
	const int32 Kind = int32(Set.Kind);
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), Slice.Count * CSCityGroundResident_Rows[Kind]);
	if (bReadable) Desc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Out = GraphBuilder.CreateBuffer(Desc, CSCityGroundResident_Names[Kind]);
	FCSCityGroundResidentPackCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGroundResidentPackCS::FParameters>();
	Params->InputData = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Set.Gpu->Data, TEXT("CSCityGroundResident.Data")));
	Params->InputEntries = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Set.Gpu->Entries, TEXT("CSCityGroundResident.Index")));
	Params->InputOut = GraphBuilder.CreateUAV(Out);
	Params->InputTile = FIntVector4(Key.X, Key.Y, 0, 0);
	Params->InputFirst = Slice.First;
	Params->InputCount = Slice.Count;
	Params->InputKind = uint32(Kind);
	TShaderMapRef<FCSCityGroundResidentPackCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGroundResident.Pack"), Shader, Params, FComputeShaderUtils::GetGroupCount(int32(Slice.Count), 64));
	return Out;
}

FGroundPackedInputs PackGroundInputsForTest(const FGroundTile& Tile)
{
	FGroundPackedInputs Out;
	FGroundGpuInputs Job;
	CSCityGround_Inputs(FGroundKitShape(), Tile, Job);
	// CityEditGpu C3 (P2): with a road map the roads' rows the passes read are the map's, made for the tile on the GPU (read back here).
	auto MapRoads = [&Tile](FGroundPackedInputs& Into)
	{
		if (!Tile.RoadMap) return;
		FGroundRoadRowsRead Roads = ReadGroundRoadRowsForTest(Tile.RoadMap, Tile.Min + FVector2D(Tile.Size * 0.5), Tile.Size);
		Into.Rows[int32(EGroundInput::Surfaces)] = MoveTemp(Roads.Surfaces);
		Into.Rows[int32(EGroundInput::Borders)] = MoveTemp(Roads.Borders);
	};
	if (!Job.Resident)
	{
		Out.Rows[int32(EGroundInput::Surfaces)] = Job.RoadSurfaces;
		Out.Rows[int32(EGroundInput::Borders)] = Job.RoadBorders;
		Out.Rows[int32(EGroundInput::Lots)] = Job.Lots;
		Out.Rows[int32(EGroundInput::TerraceEdges)] = Job.TerraceEdges;
		Out.Rows[int32(EGroundInput::Paths)] = Job.Paths;
		MapRoads(Out);
		return Out;
	}
	ENQUEUE_RENDER_COMMAND(CSCityGroundResidentReadForTest)([Inputs = Job.Resident, Key = Job.ResidentKey, &Out](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityGroundResident.ReadForTest"));
		TUniquePtr<FRHIGPUBufferReadback> Backs[GroundInputKinds];
		uint32 Bytes[GroundInputKinds] = {};
		for (int32 Kind = 0; Kind < GroundInputKinds; Kind++)
		{
			const FGroundInputSet* Set = Inputs->Set(EGroundInput(Kind));
			const FRDGBufferRef Packed = Set ? PackGroundInput(GraphBuilder, *Set, Key, /*bReadable*/ true) : nullptr;
			if (!Packed) continue;
			Bytes[Kind] = Set->Slice(Key).Count * CSCityGroundResident_Rows[Kind] * uint32(sizeof(FVector4f));
			Backs[Kind] = MakeUnique<FRHIGPUBufferReadback>(TEXT("CSCityGroundResident.Readback"));
			AddEnqueueCopyPass(GraphBuilder, Backs[Kind].Get(), Packed, Bytes[Kind]);
		}
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Kind = 0; Kind < GroundInputKinds; Kind++)
		{
			FRHIGPUBufferReadback* Back = Backs[Kind].Get();
			if (!Back) continue;
			for (int32 Round = 0; Round < 1000 && !Back->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
			if (const void* Data = Back->Lock(Bytes[Kind]))
			{
				Out.Rows[Kind].SetNumUninitialized(int32(Bytes[Kind] / sizeof(FVector4f)));
				FMemory::Memcpy(Out.Rows[Kind].GetData(), Data, Bytes[Kind]);
				Back->Unlock();
			}
		}
	});
	FlushRenderingCommands();
	MapRoads(Out);
	return Out;
}
}
