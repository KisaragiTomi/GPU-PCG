#include "CSClothBandSplit.h"

#include "Algo/BinarySearch.h"
#include "Async/ParallelFor.h"
#include "Distance/DistPoint3Triangle3.h"
#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMesh/DynamicMeshAABBTree3.h"
#include "DynamicMesh/MeshNormals.h"
#include "GeometryScript/MeshRemeshFunctions.h"
#include "Math/RandomStream.h"
#include "UDynamicMesh.h"
#include "UObject/Package.h"   // GetTransientPackage

namespace
{
// Unity/jumbo 构建共享 TU：本文件的 file-local 名字一律带 CSClothSplit_ 前缀。

uint64 CSClothSplit_EdgeKey(int32 A, int32 B)
{
	return A < B ? (uint64(uint32(A)) << 32) | uint64(uint32(B)) : (uint64(uint32(B)) << 32) | uint64(uint32(A));
}

/** 无向图（CSR），边权 = 边长。 */
struct FCSClothSplitGraph
{
	TArray<int32> Offsets;
	TArray<int32> Neighbors;
	TArray<float> Lengths;

	void Build(int32 NumNodes, const TArray<FIntVector>& Triangles, TFunctionRef<float(int32, int32)> Length,
		const TMap<uint64, float>* Shortcuts = nullptr)
	{
		TMap<uint64, float> Edges;
		Edges.Reserve(Triangles.Num() * 2 + (Shortcuts ? Shortcuts->Num() : 0));
		auto AddEdge = [&Edges, &Length](int32 A, int32 B)
		{
			const uint64 Key = CSClothSplit_EdgeKey(A, B);
			if (!Edges.Contains(Key)) Edges.Add(Key, Length(A, B));
		};
		for (const FIntVector& T : Triangles)
		{
			AddEdge(T.X, T.Y);
			AddEdge(T.Y, T.Z);
			AddEdge(T.Z, T.X);
		}
		if (Shortcuts)
		{
			for (const TPair<uint64, float>& Shortcut : *Shortcuts)
			{
				float& Existing = Edges.FindOrAdd(Shortcut.Key, Shortcut.Value);
				Existing = FMath::Min(Existing, Shortcut.Value);
			}
		}
		Offsets.Init(0, NumNodes + 1);
		for (const TPair<uint64, float>& Edge : Edges)
		{
			++Offsets[int32(Edge.Key >> 32) + 1];
			++Offsets[int32(Edge.Key & 0xffffffffu) + 1];
		}
		for (int32 Node = 0; Node < NumNodes; ++Node) Offsets[Node + 1] += Offsets[Node];
		TArray<int32> Cursor = Offsets;
		Neighbors.SetNumUninitialized(Offsets[NumNodes]);
		Lengths.SetNumUninitialized(Offsets[NumNodes]);
		for (const TPair<uint64, float>& Edge : Edges)
		{
			const int32 A = int32(Edge.Key >> 32);
			const int32 B = int32(Edge.Key & 0xffffffffu);
			Neighbors[Cursor[A]] = B;
			Lengths[Cursor[A]++] = Edge.Value;
			Neighbors[Cursor[B]] = A;
			Lengths[Cursor[B]++] = Edge.Value;
		}
	}
};

/**
 * 跨一条内边的捷径：把两个相邻三角摊平到同一平面，两个对顶点之间的直线若穿过这条公共边，它就是一段曲面上的
 * 直线路径，长度 = 摊平后的距离。只沿网格边走的 Dijkstra 在规则网格上最多把距离多算约 41%（斜边走反的方向），
 * 等距线成了菱形；加上这些捷径，误差降到几个百分点，条带才是圆的。返回 < 0 表示直线不穿过公共边。
 */
float CSClothSplit_UnfoldedDistance(const FVector3f& A, const FVector3f& B, const FVector3f& C, const FVector3f& D)
{
	const FVector3f Edge = B - A;
	const float EdgeLength = Edge.Size();
	if (!(EdgeLength > 1e-6f)) return -1.0f;
	const FVector3f U = Edge / EdgeLength;
	const float CX = (C - A) | U;
	const float CY = ((C - A) - U * CX).Size();
	const float DX = (D - A) | U;
	const float DY = ((D - A) - U * DX).Size();
	if (!(CY + DY > 1e-6f)) return -1.0f;
	const float Cross = CX + (DX - CX) * (CY / (CY + DY));
	if (Cross < 0.0f || Cross > EdgeLength) return -1.0f;
	return FMath::Sqrt(FMath::Square(DX - CX) + FMath::Square(CY + DY));
}

struct FCSClothSplitHeapNode
{
	float Distance;
	int32 Node;
	bool operator<(const FCSClothSplitHeapNode& Other) const { return Distance < Other.Distance; }
};

constexpr float CSClothSplit_Unreached = TNumericLimits<float>::Max();

/**
 * 多源 Dijkstra。调用前 Distance 里没走到的节点必须是 CSClothSplit_Unreached；本函数只写走到的节点并记进 OutVisited，
 * 调用方据此复位（逐块跑的时候不必每次把整张表重刷一遍）。超过 MaxDistance 不再展开。Nearest 可选：每个节点最近的源。
 */
void CSClothSplit_Dijkstra(const FCSClothSplitGraph& Graph, TConstArrayView<int32> Sources, float MaxDistance,
	TArray<float>& Distance, TArray<int32>* Nearest, TArray<int32>& OutVisited)
{
	TArray<FCSClothSplitHeapNode> Heap;
	for (const int32 Source : Sources)
	{
		if (Distance[Source] == 0.0f) continue;
		if (Distance[Source] == CSClothSplit_Unreached) OutVisited.Add(Source);
		Distance[Source] = 0.0f;
		if (Nearest) (*Nearest)[Source] = Source;
		Heap.HeapPush(FCSClothSplitHeapNode{ 0.0f, Source });
	}
	while (Heap.Num() > 0)
	{
		FCSClothSplitHeapNode Top;
		Heap.HeapPop(Top, EAllowShrinking::No);
		if (Top.Distance > Distance[Top.Node]) continue;
		for (int32 Edge = Graph.Offsets[Top.Node]; Edge < Graph.Offsets[Top.Node + 1]; ++Edge)
		{
			const int32 Next = Graph.Neighbors[Edge];
			const float Candidate = Top.Distance + Graph.Lengths[Edge];
			if (Candidate >= Distance[Next] || Candidate > MaxDistance) continue;
			if (Distance[Next] == CSClothSplit_Unreached) OutVisited.Add(Next);
			Distance[Next] = Candidate;
			if (Nearest) (*Nearest)[Next] = (*Nearest)[Top.Node];
			Heap.HeapPush(FCSClothSplitHeapNode{ Candidate, Next });
		}
	}
}

int32 CSClothSplit_FindRoot(TArray<int32>& Parent, int32 X)
{
	while (Parent[X] != X)
	{
		Parent[X] = Parent[Parent[X]];
		X = Parent[X];
	}
	return X;
}

/** 焊接后的源网格：渲染顶点 → 节点（UV 缝两侧是同一个节点），以及剔除了退化三角的节点三角（记着来自哪个源三角）。 */
struct FCSClothSplitWeld
{
	TArray<uint32> VertexToNode;
	TArray<int32> NodeSource;
	TArray<FVector3f> NodePos;
	TArray<FIntVector> Triangles;
	TArray<int32> TriangleSource;
};

/** 两种切法共用的第一步。源网格无效或全退化时写日志、返回 false。 */
bool CSClothSplit_Weld(const FCSGpuMeshCPUData& Source, FCSClothSplitWeld& Out)
{
	if (Source.AttrLayout != FCSGpuMeshCPUData::EAttrLayout::PerVertex || !Source.IsValid())
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSClothSplit] Refused: the source must be a valid per-vertex triangle mesh."));
		return false;
	}
	CSClothSetup::WeldPositions(Source.Positions, 0.01f, nullptr, Out.VertexToNode, Out.NodeSource);
	const int32 NumNodes = Out.NodeSource.Num();
	Out.NodePos.SetNumUninitialized(NumNodes);
	for (int32 Node = 0; Node < NumNodes; ++Node) Out.NodePos[Node] = Source.Positions[Out.NodeSource[Node]];

	const int32 NumSourceTriangles = Source.Indices.Num() / 3;
	Out.Triangles.Reset(NumSourceTriangles);
	Out.TriangleSource.Reset(NumSourceTriangles);
	for (int32 Tri = 0; Tri < NumSourceTriangles; ++Tri)
	{
		const int32 A = int32(Out.VertexToNode[Source.Indices[Tri * 3 + 0]]);
		const int32 B = int32(Out.VertexToNode[Source.Indices[Tri * 3 + 1]]);
		const int32 C = int32(Out.VertexToNode[Source.Indices[Tri * 3 + 2]]);
		if (A == B || B == C || A == C) continue;
		Out.Triangles.Add(FIntVector(A, B, C));
		Out.TriangleSource.Add(Tri);
	}
	if (Out.Triangles.IsEmpty())
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSClothSplit] Refused: every triangle is degenerate after welding."));
		return false;
	}
	return true;
}

/**
 * 背面：同一批位置、法线取反、副切线符号跟着翻（UV 没变，世界里的副切线不动），绕序反过来；绑定原样复制，
 * setup 把它焊到正面的同一批粒子上，并按「同一组粒子的重复三角」把它从约束与法线累加里剔掉。
 */
void CSClothSplit_AppendBackFaces(FCSClothBandSplitResult& Result)
{
	FCSGpuMeshCPUData& Mesh = Result.Mesh;
	FCSClothVertexBinding& Binding = Result.Binding;
	const int32 Front = Mesh.Positions.Num();
	const bool bColors = Mesh.Colors.Num() == Front;
	for (int32 Vertex = 0; Vertex < Front; ++Vertex)
	{
		// 先拷成局部值：TArray::Add 不收来自自身的引用（扩容会把它搬走）。
		const FVector3f Position = Mesh.Positions[Vertex];
		const FVector3f Normal = Mesh.Normals[Vertex];
		const FVector3f Tangent = Mesh.Tangents[Vertex];
		const float Sign = Mesh.BinormalSigns[Vertex];
		Mesh.Positions.Add(Position);
		Mesh.Normals.Add(-Normal);
		Mesh.Tangents.Add(Tangent);
		Mesh.BinormalSigns.Add(-Sign);
		for (int32 Channel = 0; Channel < Mesh.NumTexCoordChannels; ++Channel)
		{
			const FVector2f UV = Mesh.TexCoordChannels[Channel][Vertex];
			Mesh.TexCoordChannels[Channel].Add(UV);
		}
		if (bColors)
		{
			const FVector4f Color = Mesh.Colors[Vertex];
			Mesh.Colors.Add(Color);
		}
		const uint32 WeldKey = Binding.WeldKeys[Vertex];
		const FIntVector AnchorSource = Binding.AnchorSources[Vertex];
		const FVector3f AnchorWeight = Binding.AnchorWeights[Vertex];
		const FVector4f AnchorParams = Binding.AnchorParams[Vertex];
		const FVector3f SwirlDir = Binding.SwirlDirs[Vertex];
		const float StripCoord = Binding.StripCoords[Vertex];
		const float Distance = Result.Distance[Vertex];
		const int32 Piece = Result.PieceIds[Vertex];
		Binding.WeldKeys.Add(WeldKey);
		Binding.AnchorSources.Add(AnchorSource);
		Binding.AnchorWeights.Add(AnchorWeight);
		Binding.AnchorParams.Add(AnchorParams);
		Binding.SwirlDirs.Add(SwirlDir);
		Binding.StripCoords.Add(StripCoord);
		Result.Distance.Add(Distance);
		Result.PieceIds.Add(Piece);
	}
	const int32 FrontIndices = Mesh.Indices.Num();
	const uint32 Offset = uint32(Front);
	for (int32 Index = 0; Index < FrontIndices; Index += 3)
	{
		const uint32 A = Mesh.Indices[Index + 0] + Offset;
		const uint32 B = Mesh.Indices[Index + 1] + Offset;
		const uint32 C = Mesh.Indices[Index + 2] + Offset;
		Mesh.Indices.Append({ A, C, B });
		const int32 Slot = Mesh.TriangleMaterialSlots[Index / 3];
		Mesh.TriangleMaterialSlots.Add(Slot);
	}
}

/** 三角面上线性插值的标量场在面内的梯度：g·E1 = F1 − F0、g·E2 = F2 − F0。退化三角返回零。 */
FVector3f CSClothSplit_TriangleGradient(const FVector3f& P0, const FVector3f& P1, const FVector3f& P2, float F0, float F1, float F2)
{
	const FVector3f E1 = P1 - P0;
	const FVector3f E2 = P2 - P0;
	const float A = E1 | E1;
	const float B = E1 | E2;
	const float C = E2 | E2;
	const float Det = A * C - B * B;
	if (!(FMath::Abs(Det) > 1e-12f)) return FVector3f::ZeroVector;
	const float D1 = F1 - F0;
	const float D2 = F2 - F0;
	return E1 * ((D1 * C - D2 * B) / Det) + E2 * ((D2 * A - D1 * B) / Det);
}

/**
 * 起伏斜面切大块（ECSClothSplitMode::Shatter）。Houdini AnimetionRunSplit：scatter24（表面每 m² 20 个点、松弛）→ copytopoints5 把
 * 10 m 见方的 grid6 放到每个点上（斜面，再绕跑动方向随机转）→ mountain3（起伏 0.14 m）→ boolean2 shatter → attribtransfer8 把碎块号
 * 传回原三角 → primitivesplit12 沿块号拆点。这里三角按重心落在每个切面（沿法线按 Perlin 起伏）的哪一侧定一个位串，位串相同、
 * 共边的三角是一块；每块是一片独立的布（焊接键 = 块号）。
 *
 * 绑定：AnchorParams = (放开顺序 [0, 1]（1 最先）, 这一块的随机数（挑绳长）, 1, 0)；StripCoords = 1 + c（拉回的先后，见
 * ShatterReturnCoordScale）；SwirlDirs 为零；没有胶。Distance 存块内沿表面离拉回起点的距离（cm）。
 */
bool CSClothSplit_Shatter(const FCSGpuMeshCPUData& Source, const FCSClothBandSplitSettings& Settings, FCSClothBandSplitResult& OutResult)
{
	FCSClothSplitWeld Weld;
	if (!CSClothSplit_Weld(Source, Weld)) return false;
	const int32 NumVertices = Source.Positions.Num();
	const int32 NumSourceTriangles = Source.Indices.Num() / 3;
	const TArray<FVector3f>& NodePos = Weld.NodePos;
	const TArray<FIntVector>& Triangles = Weld.Triangles;
	const int32 NumNodes = NodePos.Num();
	const int32 NumTriangles = Triangles.Num();
	FRandomStream Random(Settings.Seed);

	// --- 1. 切面：表面按面积撒点（每个点试 8 个候选、取离已有点最远的那个，近似 Houdini 撒点后的松弛）；法线从主方向偏开
	// ShatterTilt，再绕主方向随机转一圈；每个切面一份噪声相位。
	TArray<float> TriangleArea;
	TArray<float> CumulativeArea;
	TriangleArea.SetNumUninitialized(NumTriangles);
	CumulativeArea.SetNumUninitialized(NumTriangles);
	double TotalArea = 0.0;
	for (int32 Tri = 0; Tri < NumTriangles; ++Tri)
	{
		const FIntVector& T = Triangles[Tri];
		TriangleArea[Tri] = 0.5f * FVector3f::CrossProduct(NodePos[T.Y] - NodePos[T.X], NodePos[T.Z] - NodePos[T.X]).Size();
		TotalArea += double(TriangleArea[Tri]);
		CumulativeArea[Tri] = float(TotalArea);
	}
	const int32 NumPlanes = FMath::Clamp(FMath::RoundToInt32(double(FMath::Max(Settings.ShatterPlaneDensity, 0.0f)) * TotalArea * 1e-4), 1, 256);
	auto SamplePoint = [&]()
	{
		const float Pick = Random.FRand() * float(TotalArea);
		const int32 Tri = FMath::Clamp(int32(Algo::LowerBound(CumulativeArea, Pick)), 0, NumTriangles - 1);
		float U = Random.FRand();
		float V = Random.FRand();
		if (U + V > 1.0f)
		{
			U = 1.0f - U;
			V = 1.0f - V;
		}
		const FIntVector& T = Triangles[Tri];
		return NodePos[T.X] + (NodePos[T.Y] - NodePos[T.X]) * U + (NodePos[T.Z] - NodePos[T.X]) * V;
	};
	const FVector3f Axis(Settings.ShatterAxis.GetSafeNormal(UE_SMALL_NUMBER, FVector::ForwardVector));
	FVector3f AxisU;
	FVector3f AxisV;
	Axis.FindBestAxisVectors(AxisU, AxisV);
	const float Tilt = FMath::DegreesToRadians(FMath::Clamp(Settings.ShatterTilt, 0.0f, 90.0f));
	TArray<FVector3f> PlanePoints;
	TArray<FVector3f> PlaneNormals;
	TArray<FVector> PlanePhases;
	for (int32 Plane = 0; Plane < NumPlanes; ++Plane)
	{
		FVector3f Best = SamplePoint();
		float BestGap = -1.0f;
		for (int32 Candidate = 0; Candidate < 8 && PlanePoints.Num() > 0; ++Candidate)
		{
			const FVector3f Point = Candidate == 0 ? Best : SamplePoint();
			float Gap = TNumericLimits<float>::Max();
			for (const FVector3f& Other : PlanePoints) Gap = FMath::Min(Gap, FVector3f::DistSquared(Point, Other));
			if (Gap > BestGap)
			{
				BestGap = Gap;
				Best = Point;
			}
		}
		const float Phi = Random.FRand() * 2.0f * UE_PI;
		PlanePoints.Add(Best);
		PlaneNormals.Add((Axis * FMath::Cos(Tilt) + (AxisU * FMath::Cos(Phi) + AxisV * FMath::Sin(Phi)) * FMath::Sin(Tilt)).GetSafeNormal());
		PlanePhases.Add(FVector(Random.FRandRange(0.0f, 97.0f), Random.FRandRange(0.0f, 97.0f), Random.FRandRange(0.0f, 97.0f)));
	}

	// --- 2. 每个三角的位串：重心在每个切面的哪一侧。起伏按重心在切面上的投影点取（mountain 推的是网格自己的点）。
	const int32 Words = (NumPlanes + 63) / 64;
	TArray<uint64> Bits;
	Bits.SetNumZeroed(NumTriangles * Words);
	const float Amplitude = FMath::Max(Settings.ShatterNoiseAmplitude, 0.0f);
	const float InvSize = 1.0f / FMath::Max(Settings.ShatterNoiseSize, 1.0f);
	ParallelFor(TEXT("CSClothSplit.ShatterSides"), NumTriangles, 1024, [&](int32 Tri)
	{
		const FIntVector& T = Triangles[Tri];
		const FVector3f Center = (NodePos[T.X] + NodePos[T.Y] + NodePos[T.Z]) / 3.0f;
		for (int32 Plane = 0; Plane < NumPlanes; ++Plane)
		{
			const float Height = (Center - PlanePoints[Plane]) | PlaneNormals[Plane];
			const FVector3f OnPlane = Center - PlaneNormals[Plane] * Height;
			const float Bump = Amplitude > 0.0f ? Amplitude * FMath::PerlinNoise3D(FVector(OnPlane) * InvSize + PlanePhases[Plane]) : 0.0f;
			if (Height > Bump) Bits[Tri * Words + Plane / 64] |= uint64(1) << (Plane % 64);
		}
	});

	// --- 3. 块：位串相同、共边的三角并成一块。不同部件（衣服、头发……）之间不共边，自然分开。
	struct FSharedEdge
	{
		int32 A;
		int32 B;
		float Length;
	};
	TArray<FSharedEdge> SharedEdges;
	SharedEdges.Reserve(NumTriangles * 3 / 2);
	TArray<int32> Parent;
	Parent.SetNumUninitialized(NumTriangles);
	for (int32 Tri = 0; Tri < NumTriangles; ++Tri) Parent[Tri] = Tri;
	{
		TMap<uint64, int32> EdgeFirst;
		EdgeFirst.Reserve(NumTriangles * 2);
		for (int32 Tri = 0; Tri < NumTriangles; ++Tri)
		{
			const int32 Corners[3] = { Triangles[Tri].X, Triangles[Tri].Y, Triangles[Tri].Z };
			for (int32 Side = 0; Side < 3; ++Side)
			{
				const int32 From = Corners[Side];
				const int32 To = Corners[(Side + 1) % 3];
				const uint64 Key = CSClothSplit_EdgeKey(From, To);
				const int32* Other = EdgeFirst.Find(Key);
				if (!Other)
				{
					EdgeFirst.Add(Key, Tri);
					continue;
				}
				SharedEdges.Add(FSharedEdge{ *Other, Tri, FVector3f::Dist(NodePos[From], NodePos[To]) });
				bool bSame = true;
				for (int32 Word = 0; Word < Words && bSame; ++Word) bSame = Bits[Tri * Words + Word] == Bits[*Other * Words + Word];
				if (bSame) Parent[CSClothSplit_FindRoot(Parent, Tri)] = CSClothSplit_FindRoot(Parent, *Other);
			}
		}
	}

	// --- 3b. 碎屑并进邻块（ShatterMinPieceArea）：两个切面挨得比三角还近时，夹在中间的三角只共顶点、按共边碎成单三角的块。
	// 每轮按面积从小到大，把小块并进与它共边最长的邻块（这一轮里邻块已被并走就跟到它的根上）；重算面积与边界，直到没有可并的。
	int32 NumMerged = 0;
	const double MinPieceArea = FMath::Max(double(Settings.ShatterMinPieceArea), 0.0);
	if (MinPieceArea > 0.0)
	{
		TArray<double> RootArea;
		TMap<uint64, float> Boundary;
		TMap<int32, TPair<int32, float>> BestNeighbor;   // 小块的根 → (共边最长的邻块的根, 共边长度)
		for (int32 Round = 0; Round < 16; ++Round)
		{
			RootArea.Init(0.0, NumTriangles);
			for (int32 Tri = 0; Tri < NumTriangles; ++Tri) RootArea[CSClothSplit_FindRoot(Parent, Tri)] += double(TriangleArea[Tri]);
			Boundary.Reset();
			for (const FSharedEdge& Edge : SharedEdges)
			{
				const int32 A = CSClothSplit_FindRoot(Parent, Edge.A);
				const int32 B = CSClothSplit_FindRoot(Parent, Edge.B);
				if (A != B) Boundary.FindOrAdd(CSClothSplit_EdgeKey(A, B), 0.0f) += Edge.Length;
			}
			BestNeighbor.Reset();
			auto Offer = [&](int32 Small, int32 Neighbor, float Length)
			{
				if (RootArea[Small] >= MinPieceArea) return;
				TPair<int32, float>* Best = BestNeighbor.Find(Small);
				if (!Best) BestNeighbor.Add(Small, TPair<int32, float>(Neighbor, Length));
				else if (Length > Best->Value) *Best = TPair<int32, float>(Neighbor, Length);
			};
			for (const TPair<uint64, float>& Pair : Boundary)
			{
				const int32 A = int32(Pair.Key >> 32);
				const int32 B = int32(Pair.Key & 0xffffffffull);
				Offer(A, B, Pair.Value);
				Offer(B, A, Pair.Value);
			}
			if (BestNeighbor.IsEmpty()) break;
			TArray<int32> Smalls;
			BestNeighbor.GenerateKeyArray(Smalls);
			Smalls.Sort([&RootArea](int32 A, int32 B) { return RootArea[A] < RootArea[B]; });
			int32 MergedThisRound = 0;
			for (const int32 Small : Smalls)
			{
				const int32 From = CSClothSplit_FindRoot(Parent, Small);
				const int32 Into = CSClothSplit_FindRoot(Parent, BestNeighbor[Small].Key);
				if (From == Into) continue;
				Parent[From] = Into;
				++MergedThisRound;
			}
			NumMerged += MergedThisRound;
			if (MergedThisRound == 0) break;
		}
	}
	TArray<int32> TriPiece;
	TriPiece.SetNumUninitialized(NumTriangles);
	int32 NumPieces = 0;
	{
		TMap<int32, int32> PieceOfRoot;
		for (int32 Tri = 0; Tri < NumTriangles; ++Tri)
		{
			const int32 Root = CSClothSplit_FindRoot(Parent, Tri);
			if (const int32* Found = PieceOfRoot.Find(Root))
			{
				TriPiece[Tri] = *Found;
			}
			else
			{
				TriPiece[Tri] = NumPieces;
				PieceOfRoot.Add(Root, NumPieces++);
			}
		}
	}

	// --- 4. 单元 = (节点, 块)：切口上的节点按两侧的块各出一个，同一个面的三个单元相连。
	TMap<uint64, int32> UnitOf;
	UnitOf.Reserve(NumNodes + NumNodes / 4);
	TArray<int32> UnitNode;
	TArray<int32> UnitPiece;
	TArray<FIntVector> UnitTriangles;
	UnitTriangles.SetNumUninitialized(NumTriangles);
	for (int32 Tri = 0; Tri < NumTriangles; ++Tri)
	{
		const int32 Corners[3] = { Triangles[Tri].X, Triangles[Tri].Y, Triangles[Tri].Z };
		int32 Units[3];
		for (int32 K = 0; K < 3; ++K)
		{
			const uint64 Key = (uint64(uint32(Corners[K])) << 32) | uint64(uint32(TriPiece[Tri]));
			if (const int32* Found = UnitOf.Find(Key))
			{
				Units[K] = *Found;
			}
			else
			{
				Units[K] = UnitNode.Add(Corners[K]);
				UnitPiece.Add(TriPiece[Tri]);
				UnitOf.Add(Key, Units[K]);
			}
		}
		UnitTriangles[Tri] = FIntVector(Units[0], Units[1], Units[2]);
	}
	const int32 NumUnits = UnitNode.Num();

	// --- 5. 每块的随机数：挑绳长、放开顺序的错开、拉回的错开（Houdini restlengthnoise / highnoise / offsetnoise 都是每块一个）。
	TArray<float> PieceRope;
	TArray<float> PieceNoise;
	TArray<float> PieceOffset;
	PieceRope.SetNumUninitialized(NumPieces);
	PieceNoise.SetNumUninitialized(NumPieces);
	PieceOffset.SetNumUninitialized(NumPieces);
	for (int32 Piece = 0; Piece < NumPieces; ++Piece)
	{
		PieceRope[Piece] = Random.GetFraction();
		PieceNoise[Piece] = (Random.GetFraction() - 0.5f) * FMath::Max(Settings.ShatterPieceNoise, 0.0f);
		PieceOffset[Piece] = Random.GetFraction() * FMath::Clamp(Settings.ShatterReturnOffset, 0.0f, 1.0f);
	}

	// --- 6. 放开顺序（Houdini FitValue20 → attribwrangle58 → FitValue35）：high = 5·(1 − 全身高度) + 块内高度 + 块噪声，再反过来归一 ——
	// 头先、脚后，同一块里块底先于块顶。UE 是 Z 朝上。
	float MinZ = TNumericLimits<float>::Max();
	float MaxZ = -TNumericLimits<float>::Max();
	for (const FVector3f& P : NodePos)
	{
		MinZ = FMath::Min(MinZ, P.Z);
		MaxZ = FMath::Max(MaxZ, P.Z);
	}
	TArray<FVector2f> PieceZ;   // (最低, 最高)
	PieceZ.Init(FVector2f(TNumericLimits<float>::Max(), -TNumericLimits<float>::Max()), NumPieces);
	for (int32 Unit = 0; Unit < NumUnits; ++Unit)
	{
		FVector2f& Range = PieceZ[UnitPiece[Unit]];
		const float Z = NodePos[UnitNode[Unit]].Z;
		Range = FVector2f(FMath::Min(Range.X, Z), FMath::Max(Range.Y, Z));
	}
	TArray<float> UnitRelease;
	UnitRelease.SetNumUninitialized(NumUnits);
	float MinHigh = TNumericLimits<float>::Max();
	float MaxHigh = -TNumericLimits<float>::Max();
	for (int32 Unit = 0; Unit < NumUnits; ++Unit)
	{
		const float Z = NodePos[UnitNode[Unit]].Z;
		const FVector2f& Range = PieceZ[UnitPiece[Unit]];
		const float Body = MaxZ > MinZ ? (Z - MinZ) / (MaxZ - MinZ) : 0.0f;
		const float InPiece = Range.Y > Range.X ? (Z - Range.X) / (Range.Y - Range.X) : 0.0f;
		const float High = 5.0f * (1.0f - Body) + InPiece + PieceNoise[UnitPiece[Unit]];
		UnitRelease[Unit] = High;
		MinHigh = FMath::Min(MinHigh, High);
		MaxHigh = FMath::Max(MaxHigh, High);
	}
	for (float& Value : UnitRelease) Value = MaxHigh > MinHigh ? 1.0f - (Value - MinHigh) / (MaxHigh - MinHigh) : 1.0f;

	// --- 7. 拉回的先后（Houdini attribwrangle67/68 → distancealonggeometry8 → FitValue36 → ×0.28，再加 offsetnoise）：每块从离身体竖轴
	// 最近的那个单元起，沿块内的边走测地距离、按这一块的最大值归一。Houdini 是在 1047 帧飞出去的碎片上、离那一刻身体质心最近的点起，
	// 这里在 rest 姿态上取，离身体近的那头先被拽。
	FVector2f AxisXY = FVector2f::ZeroVector;
	for (const FVector3f& P : NodePos) AxisXY += FVector2f(P.X, P.Y);
	AxisXY /= float(FMath::Max(NumNodes, 1));
	TArray<int32> PieceStart;
	PieceStart.Init(INDEX_NONE, NumPieces);
	for (int32 Unit = 0; Unit < NumUnits; ++Unit)
	{
		int32& Start = PieceStart[UnitPiece[Unit]];
		const FVector3f& P = NodePos[UnitNode[Unit]];
		if (Start == INDEX_NONE || FVector2f::DistSquared(FVector2f(P.X, P.Y), AxisXY)
			< FVector2f::DistSquared(FVector2f(NodePos[UnitNode[Start]].X, NodePos[UnitNode[Start]].Y), AxisXY))
		{
			Start = Unit;
		}
	}
	FCSClothSplitGraph UnitGraph;
	UnitGraph.Build(NumUnits, UnitTriangles,
		[&NodePos, &UnitNode](int32 A, int32 B) { return FVector3f::Dist(NodePos[UnitNode[A]], NodePos[UnitNode[B]]); });
	TArray<float> Along;
	Along.Init(CSClothSplit_Unreached, NumUnits);
	{
		TArray<int32> Visited;
		CSClothSplit_Dijkstra(UnitGraph, PieceStart, CSClothSplit_Unreached, Along, nullptr, Visited);
	}
	TArray<float> PieceLongest;
	PieceLongest.Init(0.0f, NumPieces);
	for (int32 Unit = 0; Unit < NumUnits; ++Unit)
	{
		if (Along[Unit] == CSClothSplit_Unreached) Along[Unit] = 0.0f;
		PieceLongest[UnitPiece[Unit]] = FMath::Max(PieceLongest[UnitPiece[Unit]], Along[Unit]);
	}
	const float CoordScale = FMath::Clamp(Settings.ShatterReturnCoordScale, 0.0f, 1.0f);
	TArray<float> UnitReturn;
	UnitReturn.SetNumUninitialized(NumUnits);
	for (int32 Unit = 0; Unit < NumUnits; ++Unit)
	{
		const float Longest = PieceLongest[UnitPiece[Unit]];
		const float CurveU = Longest > 1e-4f ? Along[Unit] / Longest : 0.0f;
		UnitReturn[Unit] = FMath::Clamp(CoordScale * CurveU + PieceOffset[UnitPiece[Unit]], 0.0f, 1.0f);
	}

	// --- 8. 输出：顶点键 = (源渲染顶点, 块)。同一块里的 UV 缝副本照旧分开（setup 按位置 + 焊接键焊回一个粒子），切口两侧焊接键不同。
	FCSGpuMeshCPUData& Mesh = OutResult.Mesh;
	Mesh.Reset();
	Mesh.NumTexCoordChannels = FMath::Clamp(Source.NumTexCoordChannels, 1, FCSGpuMeshCPUData::MaxTexCoordChannels);
	Mesh.Materials = Source.Materials;
	Mesh.SourceSpace = Source.SourceSpace;
	Mesh.AttrLayout = FCSGpuMeshCPUData::EAttrLayout::PerVertex;
	const bool bNormals = Source.Normals.Num() == NumVertices;
	const bool bTangents = Source.Tangents.Num() == NumVertices;
	const bool bSigns = Source.BinormalSigns.Num() == NumVertices;
	const bool bColors = Source.Colors.Num() == NumVertices;
	const bool bSlots = Source.TriangleMaterialSlots.Num() == NumSourceTriangles;
	FCSClothVertexBinding& Binding = OutResult.Binding;
	TMap<uint64, int32> OutputOf;
	OutputOf.Reserve(NumVertices + NumVertices / 4);
	auto Emit = [&](int32 SourceVertex, int32 Unit)
	{
		const int32 Piece = UnitPiece[Unit];
		const uint64 Key = (uint64(uint32(SourceVertex)) << 32) | uint64(uint32(Piece));
		if (const int32* Found = OutputOf.Find(Key)) return *Found;
		const int32 Node = UnitNode[Unit];
		const int32 Index = Mesh.Positions.Add(NodePos[Node]);
		Mesh.Normals.Add(bNormals ? Source.Normals[SourceVertex] : FVector3f::UnitZ());
		Mesh.Tangents.Add(bTangents ? Source.Tangents[SourceVertex] : FVector3f(1.0f, 0.0f, 0.0f));
		Mesh.BinormalSigns.Add(bSigns ? Source.BinormalSigns[SourceVertex] : 1.0f);
		for (int32 Channel = 0; Channel < Mesh.NumTexCoordChannels; ++Channel)
		{
			const TArray<FVector2f>& UVs = Source.TexCoordChannels[Channel];
			Mesh.TexCoordChannels[Channel].Add(UVs.IsValidIndex(SourceVertex) ? UVs[SourceVertex] : FVector2f::ZeroVector);
		}
		if (bColors) Mesh.Colors.Add(Source.Colors[SourceVertex]);
		Binding.WeldKeys.Add(uint32(Piece));
		Binding.AnchorSources.Add(FIntVector(SourceVertex, INDEX_NONE, INDEX_NONE));
		Binding.AnchorWeights.Add(FVector3f(1.0f, 0.0f, 0.0f));
		Binding.AnchorParams.Add(FVector4f(UnitRelease[Unit], PieceRope[Piece], 1.0f, 0.0f));
		Binding.SwirlDirs.Add(FVector3f::ZeroVector);
		Binding.StripCoords.Add(1.0f + UnitReturn[Unit]);
		OutResult.Distance.Add(Along[Unit]);
		OutResult.PieceIds.Add(Piece);
		OutputOf.Add(Key, Index);
		return Index;
	};
	Mesh.Indices.Reserve(NumTriangles * 3 * (Settings.bDoubleSided ? 2 : 1));
	for (int32 Tri = 0; Tri < NumTriangles; ++Tri)
	{
		const int32 SourceTri = Weld.TriangleSource[Tri];
		const int32 Units[3] = { UnitTriangles[Tri].X, UnitTriangles[Tri].Y, UnitTriangles[Tri].Z };
		for (int32 K = 0; K < 3; ++K) Mesh.Indices.Add(uint32(Emit(int32(Source.Indices[SourceTri * 3 + K]), Units[K])));
		Mesh.TriangleMaterialSlots.Add(bSlots ? Source.TriangleMaterialSlots[SourceTri] : 0);
	}
	if (Settings.bDoubleSided) CSClothSplit_AppendBackFaces(OutResult);

	OutResult.NumBands = NumPlanes;
	OutResult.NumPieces = NumPieces;
	UE_LOG(LogCSCloth, Log, TEXT("[CSClothSplit] Shatter: %d source vertices, %.2f m2 -> %d planes, %d pieces (%d slivers under %.0f cm2 merged), %d output vertices."),
		NumVertices, TotalArea * 1e-4, NumPlanes, NumPieces, NumMerged, MinPieceArea, Mesh.Positions.Num());
	return true;
}
}

namespace CSClothBandSplit
{
bool Split(const FCSGpuMeshCPUData& Source, const FCSClothBandSplitSettings& Settings, const TArray<FVector>& SeedPoints,
	FCSClothBandSplitResult& OutResult)
{
	OutResult = FCSClothBandSplitResult();
	if (Settings.Mode == ECSClothSplitMode::Shatter) return CSClothSplit_Shatter(Source, Settings, OutResult);

	// --- 1. 焊接：渲染顶点 → 节点。UV 缝两侧是同一个节点，测地距离才连得过去。
	// --- 2. 节点三角（剔除焊接后退化的），记着来自哪个源三角
	FCSClothSplitWeld Weld;
	if (!CSClothSplit_Weld(Source, Weld)) return false;
	const int32 NumVertices = Source.Positions.Num();
	const int32 NumSourceTriangles = Source.Indices.Num() / 3;
	const TArray<uint32>& VertexToNode = Weld.VertexToNode;
	const int32 NumNodes = Weld.NodeSource.Num();
	const TArray<FVector3f>& NodePos = Weld.NodePos;
	const TArray<FIntVector>& Triangles = Weld.Triangles;
	const TArray<int32>& TriangleSource = Weld.TriangleSource;
	const int32 NumTriangles = Triangles.Num();

	TArray<FVector3f> NodeNormal;
	NodeNormal.SetNumZeroed(NumNodes);
	if (Source.Normals.Num() == NumVertices)
	{
		for (int32 Vertex = 0; Vertex < NumVertices; ++Vertex) NodeNormal[VertexToNode[Vertex]] += Source.Normals[Vertex];
	}
	else
	{
		for (const FIntVector& Tri : Triangles)
		{
			// 引擎正面口径：cross(C−A, B−A)。
			const FVector3f Face = FVector3f::CrossProduct(NodePos[Tri.Z] - NodePos[Tri.X], NodePos[Tri.Y] - NodePos[Tri.X]);
			NodeNormal[Tri.X] += Face;
			NodeNormal[Tri.Y] += Face;
			NodeNormal[Tri.Z] += Face;
		}
	}
	for (FVector3f& Normal : NodeNormal) Normal = Normal.GetSafeNormal();

	// 边 → 两侧的面（切口、开放边界、捷径都要它）。
	TMap<uint64, FIntPoint> EdgeFaces;
	EdgeFaces.Reserve(NumTriangles * 2);
	for (int32 Tri = 0; Tri < NumTriangles; ++Tri)
	{
		const int32 Corners[3] = { Triangles[Tri].X, Triangles[Tri].Y, Triangles[Tri].Z };
		for (int32 Side = 0; Side < 3; ++Side)
		{
			const uint64 Key = CSClothSplit_EdgeKey(Corners[Side], Corners[(Side + 1) % 3]);
			if (FIntPoint* Faces = EdgeFaces.Find(Key)) Faces->Y = Tri;
			else EdgeFaces.Add(Key, FIntPoint(Tri, INDEX_NONE));
		}
	}
	auto OppositeCorner = [&Triangles](int32 Tri, int32 A, int32 B)
	{
		const FIntVector& T = Triangles[Tri];
		return (T.X != A && T.X != B) ? T.X : ((T.Y != A && T.Y != B) ? T.Y : T.Z);
	};

	// 开放边界上的节点：切口平滑不动它们（否则会被拉出原网格的范围，锚点再也贴不回去）。
	TArray<bool> OnBorder;
	OnBorder.Init(false, NumNodes);
	TMap<uint64, float> Shortcuts;
	Shortcuts.Reserve(EdgeFaces.Num());
	for (const TPair<uint64, FIntPoint>& Edge : EdgeFaces)
	{
		const int32 A = int32(Edge.Key >> 32);
		const int32 B = int32(Edge.Key & 0xffffffffu);
		if (Edge.Value.Y == INDEX_NONE)
		{
			OnBorder[A] = true;
			OnBorder[B] = true;
			continue;
		}
		const int32 C = OppositeCorner(Edge.Value.X, A, B);
		const int32 D = OppositeCorner(Edge.Value.Y, A, B);
		if (C == D) continue;
		const float Length = CSClothSplit_UnfoldedDistance(NodePos[A], NodePos[B], NodePos[C], NodePos[D]);
		if (Length > 0.0f)
		{
			float& Existing = Shortcuts.FindOrAdd(CSClothSplit_EdgeKey(C, D), Length);
			Existing = FMath::Min(Existing, Length);
		}
	}

	FCSClothSplitGraph Graph;
	Graph.Build(NumNodes, Triangles, [&NodePos](int32 A, int32 B) { return FVector3f::Dist(NodePos[A], NodePos[B]); }, &Shortcuts);

	// --- 3. 起点：起点附近 SeedRadius 以内的节点；一个都没罩住就取最近的那个；没有起点取最高点
	TArray<int32> Seeds;
	{
		TSet<int32> SeedSet;
		const float RadiusSq = FMath::Square(FMath::Max(Settings.SeedRadius, 0.1f));
		for (const FVector& SeedPoint : SeedPoints)
		{
			const FVector3f Seed(SeedPoint);
			int32 Nearest = INDEX_NONE;
			float NearestSq = TNumericLimits<float>::Max();
			bool bCaptured = false;
			for (int32 Node = 0; Node < NumNodes; ++Node)
			{
				const float DistSq = FVector3f::DistSquared(NodePos[Node], Seed);
				if (DistSq <= RadiusSq)
				{
					SeedSet.Add(Node);
					bCaptured = true;
				}
				if (DistSq < NearestSq)
				{
					NearestSq = DistSq;
					Nearest = Node;
				}
			}
			if (!bCaptured && Nearest != INDEX_NONE) SeedSet.Add(Nearest);
		}
		if (SeedSet.IsEmpty())
		{
			int32 Top = 0;
			for (int32 Node = 1; Node < NumNodes; ++Node) if (NodePos[Node].Z > NodePos[Top].Z) Top = Node;
			SeedSet.Add(Top);
		}
		Seeds = SeedSet.Array();
	}

	// --- 4. 测地距离。与起点不连通的碎块（眼球、单独的配件）退化成到最近起点的直线距离。
	TArray<float> Dist;
	Dist.Init(CSClothSplit_Unreached, NumNodes);
	{
		TArray<int32> Visited;
		CSClothSplit_Dijkstra(Graph, Seeds, CSClothSplit_Unreached, Dist, nullptr, Visited);
	}
	for (int32 Node = 0; Node < NumNodes; ++Node)
	{
		if (Dist[Node] != CSClothSplit_Unreached) continue;
		float Best = CSClothSplit_Unreached;
		for (const int32 Seed : Seeds) Best = FMath::Min(Best, FVector3f::Dist(NodePos[Node], NodePos[Seed]));
		Dist[Node] = Best;
	}

	// --- 5. 条带号 floor((dist + 噪声) / 带宽)；面取三个角的最小值（attribpromote 的 min）
	FRandomStream Random(Settings.Seed);
	const FVector NoiseOffset(Random.FRandRange(0.0f, 97.0f), Random.FRandRange(0.0f, 97.0f), Random.FRandRange(0.0f, 97.0f));
	const float Width = FMath::Max(Settings.BandWidth, 0.5f);
	const float InvPeriod = 1.0f / FMath::Max(Settings.BoundaryNoisePeriod, 0.1f);
	TArray<int32> NodeBand;
	NodeBand.SetNumUninitialized(NumNodes);
	TArray<float> NodeBandValue;   // (dist + 噪声) / 带宽：整数部分是条带号，小数部分是带内横向坐标（0 = 离起点近的那条边界）
	NodeBandValue.SetNumUninitialized(NumNodes);
	for (int32 Node = 0; Node < NumNodes; ++Node)
	{
		const float Noise = Settings.BoundaryNoise > 0.0f
			? Settings.BoundaryNoise * FMath::PerlinNoise3D(FVector(NodePos[Node]) * InvPeriod + NoiseOffset) : 0.0f;
		NodeBandValue[Node] = (Dist[Node] + Noise) / Width;
		NodeBand[Node] = FMath::FloorToInt32(NodeBandValue[Node]);
	}
	TArray<int32> FaceBand;
	FaceBand.SetNumUninitialized(NumTriangles);
	int32 MinBand = MAX_int32;
	int32 MaxBand = MIN_int32;
	for (int32 Tri = 0; Tri < NumTriangles; ++Tri)
	{
		const FIntVector& T = Triangles[Tri];
		FaceBand[Tri] = FMath::Min3(NodeBand[T.X], NodeBand[T.Y], NodeBand[T.Z]);
		MinBand = FMath::Min(MinBand, FaceBand[Tri]);
		MaxBand = FMath::Max(MaxBand, FaceBand[Tri]);
	}

	// --- 6. 切口平滑：切口曲线（两侧面的条带号不同的边）沿自身做拉普拉斯，再带动 SmoothFalloff 以内的点。
	// 开放边界上的节点一律不动。
	TArray<FVector3f> Smoothed = NodePos;
	{
		TArray<TArray<int32, TInlineAllocator<2>>> CutNeighbors;
		CutNeighbors.SetNum(NumNodes);
		TArray<int32> CutNodes;
		for (const TPair<uint64, FIntPoint>& Edge : EdgeFaces)
		{
			if (Edge.Value.Y == INDEX_NONE || FaceBand[Edge.Value.X] == FaceBand[Edge.Value.Y]) continue;
			const int32 A = int32(Edge.Key >> 32);
			const int32 B = int32(Edge.Key & 0xffffffffu);
			if (CutNeighbors[A].IsEmpty()) CutNodes.Add(A);
			if (CutNeighbors[B].IsEmpty()) CutNodes.Add(B);
			CutNeighbors[A].Add(B);
			CutNeighbors[B].Add(A);
		}

		const float Step = FMath::Clamp(Settings.BoundarySmoothStep, 0.0f, 1.0f);
		if (Settings.BoundarySmoothIterations > 0 && Step > 0.0f && CutNodes.Num() > 0)
		{
			TArray<FVector3f> Next;
			for (int32 Iteration = 0; Iteration < Settings.BoundarySmoothIterations; ++Iteration)
			{
				Next = Smoothed;
				for (const int32 Node : CutNodes)
				{
					// 只平滑曲线中间的点：端点（1 个邻居）与三岔口（≥ 3 个）固定，切口不缩短、岔口不被拉散。
					if (CutNeighbors[Node].Num() != 2 || OnBorder[Node]) continue;
					const FVector3f Mid = (Smoothed[CutNeighbors[Node][0]] + Smoothed[CutNeighbors[Node][1]]) * 0.5f;
					Next[Node] = Smoothed[Node] + (Mid - Smoothed[Node]) * Step;
				}
				Smoothed = MoveTemp(Next);
			}

			// 附近的点跟着最近的切口节点挪同一个向量 × 线性衰减（Houdini 是把它们往平滑后的曲线上拉，
			// 那样会把切口两侧的三角压扁；平移不改三角形状）。
			const float Falloff = FMath::Max(Settings.SmoothFalloff, 0.0f);
			if (Falloff > 0.0f)
			{
				TArray<float> Near;
				Near.Init(CSClothSplit_Unreached, NumNodes);
				TArray<int32> NearCut;
				NearCut.Init(INDEX_NONE, NumNodes);
				TArray<int32> Reached;
				CSClothSplit_Dijkstra(Graph, CutNodes, Falloff, Near, &NearCut, Reached);
				for (const int32 Node : Reached)
				{
					if (!CutNeighbors[Node].IsEmpty() || OnBorder[Node] || NearCut[Node] == INDEX_NONE) continue;
					const int32 Cut = NearCut[Node];
					Smoothed[Node] = NodePos[Node] + (Smoothed[Cut] - NodePos[Cut]) * (1.0f - Near[Node] / Falloff);
				}
			}
		}
	}

	// --- 7. 旋流方向：Houdini BackVel 的表面项 v = cross(N, up)，up = 沿表面离开起点的方向（测地距离的梯度）。
	TArray<FVector3f> Swirl;
	Swirl.SetNumZeroed(NumNodes);
	{
		TArray<FVector3f> Gradient;
		Gradient.SetNumZeroed(NumNodes);
		for (const FIntVector& T : Triangles)
		{
			const FVector3f G = CSClothSplit_TriangleGradient(NodePos[T.X], NodePos[T.Y], NodePos[T.Z], Dist[T.X], Dist[T.Y], Dist[T.Z]);
			const float Area = 0.5f * FVector3f::CrossProduct(NodePos[T.Y] - NodePos[T.X], NodePos[T.Z] - NodePos[T.X]).Size();
			Gradient[T.X] += G * Area;
			Gradient[T.Y] += G * Area;
			Gradient[T.Z] += G * Area;
		}
		for (int32 Node = 0; Node < NumNodes; ++Node)
		{
			const FVector3f& N = NodeNormal[Node];
			const FVector3f Up = (Gradient[Node] - N * (N | Gradient[Node])).GetSafeNormal();
			if (!Up.IsNearlyZero()) Swirl[Node] = FVector3f::CrossProduct(N, Up).GetSafeNormal();
		}
	}

	// --- 8. 归一化高度（Houdini KaLou_faceattrib 的 high = @P.y，再 FitValue 到 [0, 1]；UE 是 Z 朝上）与逐点随机数
	float MinZ = TNumericLimits<float>::Max();
	float MaxZ = -TNumericLimits<float>::Max();
	for (const FVector3f& P : NodePos)
	{
		MinZ = FMath::Min(MinZ, P.Z);
		MaxZ = FMath::Max(MaxZ, P.Z);
	}
	const float InvHeight = MaxZ > MinZ ? 1.0f / (MaxZ - MinZ) : 0.0f;
	TArray<float> NodeRandom;
	NodeRandom.SetNumUninitialized(NumNodes);
	for (float& Value : NodeRandom) Value = Random.GetFraction();

	// --- 9. 块与沿条带的参数。单元 = (节点, 条带)：切口上的节点按两侧条带各算一个单元，同一个面的三个单元相连。
	TMap<uint64, int32> UnitOf;
	UnitOf.Reserve(NumNodes + NumNodes / 4);
	TArray<int32> UnitNode;
	TArray<int32> UnitBand;
	TArray<FIntVector> UnitTriangles;
	UnitTriangles.SetNumUninitialized(NumTriangles);
	auto UnitKey = [MinBand](int32 Node, int32 Band) { return (uint64(uint32(Node)) << 32) | uint64(uint32(Band - MinBand)); };
	for (int32 Tri = 0; Tri < NumTriangles; ++Tri)
	{
		const int32 Corners[3] = { Triangles[Tri].X, Triangles[Tri].Y, Triangles[Tri].Z };
		int32 Units[3];
		for (int32 K = 0; K < 3; ++K)
		{
			const uint64 Key = UnitKey(Corners[K], FaceBand[Tri]);
			if (const int32* Found = UnitOf.Find(Key)) Units[K] = *Found;
			else
			{
				Units[K] = UnitNode.Add(Corners[K]);
				UnitBand.Add(FaceBand[Tri]);
				UnitOf.Add(Key, Units[K]);
			}
		}
		UnitTriangles[Tri] = FIntVector(Units[0], Units[1], Units[2]);
	}
	const int32 NumUnits = UnitNode.Num();

	TArray<int32> Parent;
	Parent.SetNumUninitialized(NumUnits);
	for (int32 Unit = 0; Unit < NumUnits; ++Unit) Parent[Unit] = Unit;
	for (const FIntVector& T : UnitTriangles)
	{
		Parent[CSClothSplit_FindRoot(Parent, T.Y)] = CSClothSplit_FindRoot(Parent, T.X);
		Parent[CSClothSplit_FindRoot(Parent, T.Z)] = CSClothSplit_FindRoot(Parent, T.X);
	}
	TArray<int32> UnitPiece;
	UnitPiece.SetNumUninitialized(NumUnits);
	TArray<int32> PieceFirstUnit;
	{
		TMap<int32, int32> PieceOfRoot;
		for (int32 Unit = 0; Unit < NumUnits; ++Unit)
		{
			const int32 Root = CSClothSplit_FindRoot(Parent, Unit);
			if (const int32* Found = PieceOfRoot.Find(Root)) UnitPiece[Unit] = *Found;
			else
			{
				UnitPiece[Unit] = PieceFirstUnit.Add(Unit);
				PieceOfRoot.Add(Root, UnitPiece[Unit]);
			}
		}
	}

	// 每块做两次「最远点」扫描（kalou_createcurveuv 的近似）：u = 到一端的距离 / 到两端的距离之和；
	// Houdini 把 curvev < 0.5 的那一半的放开速度取反，条带两半往相反方向甩。u 本身留着做沿条带的坐标（收回时先拽哪一端）。
	TArray<float> UnitSign;
	UnitSign.Init(1.0f, NumUnits);
	TArray<float> UnitU;
	UnitU.Init(0.5f, NumUnits);
	FCSClothSplitGraph UnitGraph;
	UnitGraph.Build(NumUnits, UnitTriangles,
		[&Smoothed, &UnitNode](int32 A, int32 B) { return FVector3f::Dist(Smoothed[UnitNode[A]], Smoothed[UnitNode[B]]); });
	{
		TArray<float> Sweep;
		Sweep.Init(CSClothSplit_Unreached, NumUnits);
		TArray<float> FromA;
		FromA.SetNumZeroed(NumUnits);
		TArray<float> FromB;
		FromB.SetNumZeroed(NumUnits);
		TArray<int32> Visited;
		auto Farthest = [&UnitGraph, &Sweep, &Visited](int32 Start, TArray<float>* Keep)
		{
			Visited.Reset();
			CSClothSplit_Dijkstra(UnitGraph, TConstArrayView<int32>(&Start, 1), CSClothSplit_Unreached, Sweep, nullptr, Visited);
			int32 Far = Start;
			for (const int32 Unit : Visited)
			{
				if (Sweep[Unit] > Sweep[Far]) Far = Unit;
				if (Keep) (*Keep)[Unit] = Sweep[Unit];
			}
			for (const int32 Unit : Visited) Sweep[Unit] = CSClothSplit_Unreached;
			return Far;
		};
		for (const int32 First : PieceFirstUnit)
		{
			const int32 EndA = Farthest(First, nullptr);
			const int32 EndB = Farthest(EndA, &FromA);
			Farthest(EndB, &FromB);
		}
		for (int32 Unit = 0; Unit < NumUnits; ++Unit)
		{
			const float Total = FromA[Unit] + FromB[Unit];
			if (Total > 1e-6f) UnitU[Unit] = FromA[Unit] / Total;
			UnitSign[Unit] = (Total > 1e-6f && UnitU[Unit] < 0.5f) ? -1.0f : 1.0f;
		}
	}

	// --- 10. 被平滑挪动过的节点：锚点落在原网格上离它最近的三角里（在节点自己与一圈邻居的三角里找），
	// 宿主每帧交原网格的动画位置，锚点按重心坐标插值 —— 与 Houdini 用 sourceprim / sourceprimuv 绑回动画角色同理。
	TArray<FIntVector> NodeAnchor;
	NodeAnchor.Init(FIntVector(INDEX_NONE), NumNodes);
	TArray<FVector3f> NodeAnchorWeight;
	NodeAnchorWeight.Init(FVector3f(1.0f, 0.0f, 0.0f), NumNodes);
	{
		TArray<int32> TriOffsets;
		TriOffsets.Init(0, NumNodes + 1);
		for (const FIntVector& T : Triangles) { ++TriOffsets[T.X + 1]; ++TriOffsets[T.Y + 1]; ++TriOffsets[T.Z + 1]; }
		for (int32 Node = 0; Node < NumNodes; ++Node) TriOffsets[Node + 1] += TriOffsets[Node];
		TArray<int32> Cursor = TriOffsets;
		TArray<int32> NodeTriangles;
		NodeTriangles.SetNumUninitialized(TriOffsets[NumNodes]);
		for (int32 Tri = 0; Tri < NumTriangles; ++Tri)
		{
			NodeTriangles[Cursor[Triangles[Tri].X]++] = Tri;
			NodeTriangles[Cursor[Triangles[Tri].Y]++] = Tri;
			NodeTriangles[Cursor[Triangles[Tri].Z]++] = Tri;
		}

		for (int32 Node = 0; Node < NumNodes; ++Node)
		{
			if (FVector3f::DistSquared(Smoothed[Node], NodePos[Node]) < 1e-8f) continue;
			++OutResult.NumSmoothedVertices;
			const FVector Point(Smoothed[Node]);
			double BestSq = TNumericLimits<double>::Max();
			auto TryTriangles = [&](int32 Around)
			{
				for (int32 I = TriOffsets[Around]; I < TriOffsets[Around + 1]; ++I)
				{
					const int32 Tri = NodeTriangles[I];
					const FVector A(NodePos[Triangles[Tri].X]), B(NodePos[Triangles[Tri].Y]), C(NodePos[Triangles[Tri].Z]);
					const FVector Closest = FMath::ClosestPointOnTriangleToPoint(Point, A, B, C);
					const double DistSq = FVector::DistSquared(Closest, Point);
					if (DistSq >= BestSq) continue;
					const FVector Bary = FMath::ComputeBaryCentric2D(Closest, A, B, C);
					if (Bary.ContainsNaN()) continue;
					BestSq = DistSq;
					const int32 SourceTri = TriangleSource[Tri];
					NodeAnchor[Node] = FIntVector(int32(Source.Indices[SourceTri * 3 + 0]), int32(Source.Indices[SourceTri * 3 + 1]),
						int32(Source.Indices[SourceTri * 3 + 2]));
					NodeAnchorWeight[Node] = FVector3f(Bary);
				}
			};
			TryTriangles(Node);
			for (int32 Edge = Graph.Offsets[Node]; Edge < Graph.Offsets[Node + 1]; ++Edge) TryTriangles(Graph.Neighbors[Edge]);
		}
	}

	// --- 11. 输出：顶点键 = (源渲染顶点, 条带)。同一条带里的 UV 缝副本照旧分开（setup 按位置 + 焊接键焊回一个粒子），
	// 切口两侧焊接键不同，焊不回去。
	FCSGpuMeshCPUData& Mesh = OutResult.Mesh;
	Mesh.Reset();
	Mesh.NumTexCoordChannels = FMath::Clamp(Source.NumTexCoordChannels, 1, FCSGpuMeshCPUData::MaxTexCoordChannels);
	Mesh.Materials = Source.Materials;
	Mesh.SourceSpace = Source.SourceSpace;
	Mesh.AttrLayout = FCSGpuMeshCPUData::EAttrLayout::PerVertex;
	const bool bNormals = Source.Normals.Num() == NumVertices;
	const bool bTangents = Source.Tangents.Num() == NumVertices;
	const bool bSigns = Source.BinormalSigns.Num() == NumVertices;
	const bool bColors = Source.Colors.Num() == NumVertices;
	const bool bSlots = Source.TriangleMaterialSlots.Num() == NumSourceTriangles;
	FCSClothVertexBinding& Binding = OutResult.Binding;

	// 两截（bSplitHalves）：每个三角按三个角的放开正负号多数归一截（0 = 负、1 = 正）；切口上的节点按两截各出一个顶点，
	// 焊接键不同、焊不回去，同一个 (源顶点, 条带) 的两截顶点记成一对胶。
	TArray<uint8> TriHalf;
	TriHalf.Init(0, NumTriangles);
	if (Settings.bSplitHalves)
	{
		for (int32 Tri = 0; Tri < NumTriangles; ++Tri)
		{
			const float Sum = UnitSign[UnitTriangles[Tri].X] + UnitSign[UnitTriangles[Tri].Y] + UnitSign[UnitTriangles[Tri].Z];
			TriHalf[Tri] = Sum < 0.0f ? 0 : 1;
		}
	}

	// 闭合的环先开的那条切口改斜（RingCutSpan，用户 2026-11-12「每个环形布料切口改斜并且切口横跨三分之一的周长」）。
	// 逐块按输出后同一条规则（切口单元 = 两截三角都挂着的单元，同一块里节点相同或相邻的聚成一簇；半边块 = 同一截里三角连着的
	// 单元；簇按大小做 Kruskal，加之前两截已经连通的那簇让块绕成环）找出这块里唯一会绕成环的那条切口。从它往两边量沿环的距离
	// d（单元图上的 Dijkstra），σ = 所在那一截的正负号 × d，t = 带内横向坐标，L = 2 × 这一块里离切口最远的 d（环长）：
	// 窗口里的单元按 σ > (t − 0.5)·Span·L 重新判正负、三角按三个角的多数归截 —— 新的分界从 t = 0 处的 σ = −Span·L/2 斜到
	// t = 1 处的 +Span·L/2，窗口外怎么判都落回原来那截，另一条切口不动。斜口离这块的其他切口至少留三条边；改完再按同一条
	// 规则验一遍，这块要是不再恰好有一条绕成环的切口、或者绕成环的不是斜的那条，就退回直切（小环、带孔的块）。
	TArray<uint8> UnitSlantZone;   // 1 = 在某条斜切口的范围里：输出后的 Kruskal 把带这些单元的切口排到最后，先断的就是它
	UnitSlantZone.Init(0, NumUnits);
	const float RingCutSpan = FMath::Clamp(Settings.RingCutSpan, 0.0f, 0.9f);
	int32 NumSlantedCuts = 0;
	int32 NumStraightRings = 0;
	int32 NumIslandTrianglesFlipped = 0;
	if (Settings.bSplitHalves && RingCutSpan > 0.0f)
	{
		auto UniteRoots = [](TArray<int32>& Parents, int32 A, int32 B)
		{
			A = CSClothSplit_FindRoot(Parents, A);
			B = CSClothSplit_FindRoot(Parents, B);
			if (A == B) return false;
			Parents[FMath::Max(A, B)] = FMath::Min(A, B);
			return true;
		};
		auto FindIn = [](TMap<int32, int32>& Parents, int32 X)
		{
			int32 Root = X;
			while (Parents[Root] != Root) Root = Parents[Root];
			while (Parents[X] != Root)
			{
				const int32 Next = Parents[X];
				Parents[X] = Root;
				X = Next;
			}
			return Root;
		};
		auto UniteIn = [&FindIn](TMap<int32, int32>& Parents, int32 A, int32 B)
		{
			A = FindIn(Parents, A);
			B = FindIn(Parents, B);
			if (A == B) return;
			Parents[FMath::Max(A, B)] = FMath::Min(A, B);
		};

		// 一块的切口簇与其中会绕成环的那几簇（按处理顺序：斜切口范围里的簇排最后，其余从小到大）。
		struct FSeamCluster
		{
			TArray<int32> Units;
			bool bZone = false;
		};
		auto FindRingSeams = [&](const TArray<int32>& Tris, TArray<FSeamCluster>& OutClusters, TArray<int32>& OutClosing)
		{
			OutClusters.Reset();
			OutClosing.Reset();
			TMap<int32, uint8> Halves;
			for (const int32 Tri : Tris)
			{
				const FIntVector& T = UnitTriangles[Tri];
				const uint8 Bit = uint8(1 << TriHalf[Tri]);
				Halves.FindOrAdd(T.X) |= Bit;
				Halves.FindOrAdd(T.Y) |= Bit;
				Halves.FindOrAdd(T.Z) |= Bit;
			}
			TArray<int32> SeamList;
			TMultiMap<int32, int32> SeamAtNode;
			TMap<int32, int32> SeamParents;
			for (const TPair<int32, uint8>& Unit : Halves)
			{
				if (Unit.Value != 3) continue;
				SeamList.Add(Unit.Key);
				SeamAtNode.Add(UnitNode[Unit.Key], Unit.Key);
				SeamParents.Add(Unit.Key, Unit.Key);
			}
			TArray<int32> Near;
			for (const int32 Unit : SeamList)
			{
				const int32 Node = UnitNode[Unit];
				Near.Reset();
				SeamAtNode.MultiFind(Node, Near);
				for (int32 Edge = Graph.Offsets[Node]; Edge < Graph.Offsets[Node + 1]; ++Edge) SeamAtNode.MultiFind(Graph.Neighbors[Edge], Near);
				for (const int32 Other : Near)
				{
					if (UnitPiece[Other] == UnitPiece[Unit]) UniteIn(SeamParents, Unit, Other);
				}
			}
			TMap<int32, int32> ClusterOfRoot;
			for (const int32 Unit : SeamList)
			{
				const int32 Root = FindIn(SeamParents, Unit);
				int32 Index;
				if (const int32* Found = ClusterOfRoot.Find(Root)) Index = *Found;
				else
				{
					Index = OutClusters.AddDefaulted();
					ClusterOfRoot.Add(Root, Index);
				}
				OutClusters[Index].Units.Add(Unit);
				if (UnitSlantZone[Unit]) OutClusters[Index].bZone = true;
			}
			TMap<int32, int32> HalfParents;
			for (const TPair<int32, uint8>& Unit : Halves)
			{
				for (int32 Half = 0; Half < 2; ++Half)
				{
					if (Unit.Value & (1 << Half)) HalfParents.Add(Unit.Key * 2 + Half, Unit.Key * 2 + Half);
				}
			}
			for (const int32 Tri : Tris)
			{
				const FIntVector& T = UnitTriangles[Tri];
				const int32 Half = TriHalf[Tri];
				UniteIn(HalfParents, T.X * 2 + Half, T.Y * 2 + Half);
				UniteIn(HalfParents, T.X * 2 + Half, T.Z * 2 + Half);
			}
			TArray<int32> Order;
			for (int32 Index = 0; Index < OutClusters.Num(); ++Index) Order.Add(Index);
			Order.Sort([&OutClusters](int32 A, int32 B)
			{
				if (OutClusters[A].bZone != OutClusters[B].bZone) return OutClusters[B].bZone;
				const int32 SizeA = OutClusters[A].Units.Num();
				const int32 SizeB = OutClusters[B].Units.Num();
				return SizeA != SizeB ? SizeA < SizeB : OutClusters[A].Units[0] < OutClusters[B].Units[0];
			});
			for (const int32 Index : Order)
			{
				bool bCloses = false;
				for (const int32 Unit : OutClusters[Index].Units)
				{
					if (FindIn(HalfParents, Unit * 2 + 0) == FindIn(HalfParents, Unit * 2 + 1)) { bCloses = true; break; }
				}
				for (const int32 Unit : OutClusters[Index].Units) UniteIn(HalfParents, Unit * 2 + 0, Unit * 2 + 1);
				if (bCloses) OutClosing.Add(Index);
			}
		};

		TArray<uint8> UnitHalves;   // bit 0 = 挂着第 0 截的三角，bit 1 = 第 1 截（改斜之前）
		UnitHalves.Init(0, NumUnits);
		TArray<TArray<int32>> PieceTriangles;
		PieceTriangles.SetNum(PieceFirstUnit.Num());
		for (int32 Tri = 0; Tri < NumTriangles; ++Tri)
		{
			const FIntVector& T = UnitTriangles[Tri];
			const uint8 Bit = uint8(1 << TriHalf[Tri]);
			UnitHalves[T.X] |= Bit;
			UnitHalves[T.Y] |= Bit;
			UnitHalves[T.Z] |= Bit;
			PieceTriangles[UnitPiece[T.X]].Add(Tri);
		}

		// 带内横向坐标 t：0 = 离起点近的那条边界、1 = 远的那条。取到两条边界（与前后条带共用的节点）的距离之比，
		// 边界上恰好是 0 / 1、跟着带噪声的边界弯。直接用 (dist + 噪声) / 带宽 的小数部分时，最低一排节点可能落在
		// 0.3、最高一排是被夹到 1 的下一条带，斜线两头被截掉一截（2026-11-12 实测只跨 32–91°，目标 120°）。
		TArray<int32> NodeMinBand;
		NodeMinBand.Init(MAX_int32, NumNodes);
		TArray<int32> NodeMaxBand;
		NodeMaxBand.Init(MIN_int32, NumNodes);
		for (int32 Unit = 0; Unit < NumUnits; ++Unit)
		{
			NodeMinBand[UnitNode[Unit]] = FMath::Min(NodeMinBand[UnitNode[Unit]], UnitBand[Unit]);
			NodeMaxBand[UnitNode[Unit]] = FMath::Max(NodeMaxBand[UnitNode[Unit]], UnitBand[Unit]);
		}
		TArray<int32> LowerUnits;
		TArray<int32> UpperUnits;
		TArray<uint8> PieceSides;   // bit 0 = 这一块挨着前一条带，bit 1 = 挨着后一条带
		PieceSides.Init(0, PieceFirstUnit.Num());
		for (int32 Unit = 0; Unit < NumUnits; ++Unit)
		{
			const int32 Node = UnitNode[Unit];
			if (NodeMinBand[Node] < UnitBand[Unit])
			{
				LowerUnits.Add(Unit);
				PieceSides[UnitPiece[Unit]] |= 1;
			}
			if (NodeMaxBand[Node] > UnitBand[Unit])
			{
				UpperUnits.Add(Unit);
				PieceSides[UnitPiece[Unit]] |= 2;
			}
		}
		// 网格的开放边界补上缺的那一侧（圆筒最上、最下那条带只有一侧挨着别的条带）：只挨着前一条带的，边界是远的那侧；
		// 只挨着后一条带的，是近的那侧；两侧都挨或都不挨时按小数部分归。不能一律按小数部分 —— 最后一条带往往不满一个
		// 带宽，底边的小数部分不到 0.5，会和近侧边界一起算成 0，斜线被压扁、在中间碰到底边（2026-11-12 实测）。
		for (int32 Unit = 0; Unit < NumUnits; ++Unit)
		{
			const int32 Node = UnitNode[Unit];
			if (!OnBorder[Node] || NodeMinBand[Node] < UnitBand[Unit] || NodeMaxBand[Node] > UnitBand[Unit]) continue;
			const uint8 Sides = PieceSides[UnitPiece[Unit]];
			const bool bUpper = Sides == 1 ? true : Sides == 2 ? false : NodeBandValue[Node] - float(UnitBand[Unit]) >= 0.5f;
			(bUpper ? UpperUnits : LowerUnits).Add(Unit);
		}
		TArray<float> ToLower;
		ToLower.Init(CSClothSplit_Unreached, NumUnits);
		TArray<float> ToUpper;
		ToUpper.Init(CSClothSplit_Unreached, NumUnits);
		{
			TArray<int32> Reached;
			CSClothSplit_Dijkstra(UnitGraph, LowerUnits, CSClothSplit_Unreached, ToLower, nullptr, Reached);
			Reached.Reset();
			CSClothSplit_Dijkstra(UnitGraph, UpperUnits, CSClothSplit_Unreached, ToUpper, nullptr, Reached);
		}
		TArray<float> UnitT;
		UnitT.SetNumUninitialized(NumUnits);
		for (int32 Unit = 0; Unit < NumUnits; ++Unit)
		{
			const float Low = ToLower[Unit];
			const float High = ToUpper[Unit];
			UnitT[Unit] = (Low != CSClothSplit_Unreached && High != CSClothSplit_Unreached && Low + High > 1e-6f)
				? Low / (Low + High)
				: FMath::Clamp(NodeBandValue[UnitNode[Unit]] - float(UnitBand[Unit]), 0.0f, 1.0f);
		}
		double EdgeSum = 0.0;
		for (const float Length : UnitGraph.Lengths) EdgeSum += Length;
		const float MeanEdge = UnitGraph.Lengths.Num() > 0 ? float(EdgeSum / UnitGraph.Lengths.Num()) : 1.0f;

		TArray<float> Along;
		Along.Init(CSClothSplit_Unreached, NumUnits);
		TArray<int32> Visited;
		TArray<FSeamCluster> Clusters;
		TArray<int32> Closing;
		TArray<uint8> SavedHalves;
		for (int32 Piece = 0; Piece < PieceTriangles.Num(); ++Piece)
		{
			const TArray<int32>& RingTriangles = PieceTriangles[Piece];
			FindRingSeams(RingTriangles, Clusters, Closing);
			if (Closing.Num() != 1) continue;   // 开口的条带一条都没有；带孔的块不止一条，不斜
			const int32 RingCluster = Closing[0];
			const TArray<int32> RingUnits = Clusters[RingCluster].Units;
			Visited.Reset();
			CSClothSplit_Dijkstra(UnitGraph, RingUnits, CSClothSplit_Unreached, Along, nullptr, Visited);
			float Farthest = 0.0f;
			for (const int32 Unit : Visited) Farthest = FMath::Max(Farthest, Along[Unit]);
			float NearestOther = CSClothSplit_Unreached;
			for (int32 Index = 0; Index < Clusters.Num(); ++Index)
			{
				if (Index == RingCluster) continue;
				for (const int32 Unit : Clusters[Index].Units) NearestOther = FMath::Min(NearestOther, Along[Unit]);
			}
			// 环长 L：另一条切口在环的对面（两条都是 u = 0.5 的等值线），L ≈ 2 × 到它的距离；没有另一条时退回
			// 2 × 离切口最远的点 —— 块上带着一坨（肩、胯处的条带）时最远点不在环上，L 会大出一截，切口跨到七成多（2026-11-12 实测）。
			const float RingLength = 2.0f * (NearestOther != CSClothSplit_Unreached ? NearestOther : Farthest);
			float Span = RingCutSpan * RingLength;
			if (NearestOther != CSClothSplit_Unreached) Span = FMath::Min(Span, 2.0f * (NearestOther - 3.0f * MeanEdge));
			if (Span < 3.0f * MeanEdge)
			{
				++NumStraightRings;
				for (const int32 Unit : Visited) Along[Unit] = CSClothSplit_Unreached;
				continue;
			}

			// 逐单元判正负（切口单元两截都挂、σ = 0），再像原来那样按三个角的多数归截：同一个四边形的两个三角
			// 用的是同一批角，分界沿零等值线走成一条干净的阶梯；按三角重心判时两个三角的 t 不同、阈值不同，
			// 沿斜线交替成棋盘格，切口碎成好几段（2026-11-12 实测 9 个环只有 3 个开得了口）。
			SavedHalves.Reset();
			for (const int32 Tri : RingTriangles) SavedHalves.Add(TriHalf[Tri]);
			const float Window = 0.5f * Span + 2.0f * MeanEdge;
			for (const int32 Unit : Visited)
			{
				if (Along[Unit] > Window) continue;
				UnitSlantZone[Unit] = 1;
				const float Side = UnitHalves[Unit] == 2 ? 1.0f : UnitHalves[Unit] == 1 ? -1.0f : 0.0f;
				UnitSign[Unit] = Side * Along[Unit] > (UnitT[Unit] - 0.5f) * Span ? 1.0f : -1.0f;
			}
			for (const int32 Tri : RingTriangles)
			{
				const FIntVector& T = UnitTriangles[Tri];
				if (Along[T.X] > Window || Along[T.Y] > Window || Along[T.Z] > Window) continue;
				TriHalf[Tri] = UnitSign[T.X] + UnitSign[T.Y] + UnitSign[T.Z] < 0.0f ? 0 : 1;
			}

			// 各单元的 t 不完全齐，阶梯拐角处偶尔剩下一两个归错截的孤立三角：它们的胶会并进斜切口那一簇，让整簇看起来是在
			// 「连新块」而不是「绕成环」，环就开不了口。同截、共单元的三角连成块，每截只留最大的一块，其余全在斜切口范围里的
			// 小块翻到另一截。
			TArray<int32> TriParent;
			TriParent.SetNumUninitialized(RingTriangles.Num());
			for (int32 Index = 0; Index < RingTriangles.Num(); ++Index) TriParent[Index] = Index;
			TMap<int32, int32> FirstAtUnit;   // 单元 × 2 + 截 → 第一个碰到的三角（RingTriangles 里的下标）
			for (int32 Index = 0; Index < RingTriangles.Num(); ++Index)
			{
				const FIntVector& T = UnitTriangles[RingTriangles[Index]];
				const int32 Half = TriHalf[RingTriangles[Index]];
				for (const int32 Unit : { T.X, T.Y, T.Z })
				{
					if (const int32* First = FirstAtUnit.Find(Unit * 2 + Half)) UniteRoots(TriParent, Index, *First);
					else FirstAtUnit.Add(Unit * 2 + Half, Index);
				}
			}
			TMap<int32, int32> ComponentSize;
			for (int32 Index = 0; Index < RingTriangles.Num(); ++Index) ++ComponentSize.FindOrAdd(CSClothSplit_FindRoot(TriParent, Index));
			int32 Largest[2] = { INDEX_NONE, INDEX_NONE };
			for (const TPair<int32, int32>& Component : ComponentSize)
			{
				const int32 Half = TriHalf[RingTriangles[Component.Key]];
				if (Largest[Half] == INDEX_NONE || Component.Value > ComponentSize[Largest[Half]]) Largest[Half] = Component.Key;
			}
			TMap<int32, bool> InZone;   // 小块是不是整个都在斜切口范围里
			for (int32 Index = 0; Index < RingTriangles.Num(); ++Index)
			{
				const int32 Root = CSClothSplit_FindRoot(TriParent, Index);
				const FIntVector& T = UnitTriangles[RingTriangles[Index]];
				const bool bInside = Along[T.X] <= Window && Along[T.Y] <= Window && Along[T.Z] <= Window;
				bool& bAll = InZone.FindOrAdd(Root, true);
				bAll = bAll && bInside;
			}
			int32 Flipped = 0;
			for (int32 Index = 0; Index < RingTriangles.Num(); ++Index)
			{
				const int32 Root = CSClothSplit_FindRoot(TriParent, Index);
				const int32 Tri = RingTriangles[Index];
				if (Root == Largest[TriHalf[Tri]] || !InZone[Root]) continue;
				TriHalf[Tri] = TriHalf[Tri] ? 0 : 1;
				++Flipped;
			}

			// 改完验一遍：这块要恰好有一条绕成环的切口，而且就是斜的那条；否则退回直切。
			FindRingSeams(RingTriangles, Clusters, Closing);
			if (Closing.Num() == 1 && Clusters[Closing[0]].bZone)
			{
				++NumSlantedCuts;
				NumIslandTrianglesFlipped += Flipped;
			}
			else
			{
				for (int32 Index = 0; Index < RingTriangles.Num(); ++Index) TriHalf[RingTriangles[Index]] = SavedHalves[Index];
				for (const int32 Unit : Visited) UnitSlantZone[Unit] = 0;
				++NumStraightRings;
			}
			for (const int32 Unit : Visited) Along[Unit] = CSClothSplit_Unreached;
		}
	}
	TMap<uint64, FIntPoint> HalfOutputs;   // (源顶点, 条带) → 两截各自的输出顶点（没有为 INDEX_NONE）
	TMap<uint64, FIntPoint> HalfNodeUnit;  // 同一个键 → (节点, 单元)：把胶聚成一条条切口用

	TMap<uint64, int32> OutputOf;
	OutputOf.Reserve(NumVertices + NumVertices / 4);
	auto Emit = [&](int32 SourceVertex, int32 Node, int32 Unit, int32 Band, int32 Half)
	{
		const uint64 Pair = (uint64(uint32(SourceVertex)) << 32) | uint64(uint32(Band - MinBand));
		const uint64 Key = (uint64(uint32(SourceVertex)) << 32) | (uint64(uint32(Band - MinBand)) << 1) | uint64(Half);
		if (const int32* Found = OutputOf.Find(Key)) return *Found;
		const int32 Index = Mesh.Positions.Add(Smoothed[Node]);
		Mesh.Normals.Add(bNormals ? Source.Normals[SourceVertex] : NodeNormal[Node]);
		Mesh.Tangents.Add(bTangents ? Source.Tangents[SourceVertex] : FVector3f(1.0f, 0.0f, 0.0f));
		Mesh.BinormalSigns.Add(bSigns ? Source.BinormalSigns[SourceVertex] : 1.0f);
		for (int32 Channel = 0; Channel < Mesh.NumTexCoordChannels; ++Channel)
		{
			const TArray<FVector2f>& UVs = Source.TexCoordChannels[Channel];
			Mesh.TexCoordChannels[Channel].Add(UVs.IsValidIndex(SourceVertex) ? UVs[SourceVertex] : FVector2f::ZeroVector);
		}
		if (bColors) Mesh.Colors.Add(Source.Colors[SourceVertex]);

		Binding.WeldKeys.Add(Settings.bSplitHalves ? uint32(Band - MinBand) * 2u + uint32(Half) : uint32(Band - MinBand));
		if (NodeAnchor[Node].X == INDEX_NONE)
		{
			Binding.AnchorSources.Add(FIntVector(SourceVertex, INDEX_NONE, INDEX_NONE));
			Binding.AnchorWeights.Add(FVector3f(1.0f, 0.0f, 0.0f));
		}
		else
		{
			Binding.AnchorSources.Add(NodeAnchor[Node]);
			Binding.AnchorWeights.Add(NodeAnchorWeight[Node]);
		}
		const float Sign = Settings.bSplitHalves ? (Half != 0 ? 1.0f : -1.0f) : UnitSign[Unit];
		Binding.AnchorParams.Add(FVector4f((NodePos[Node].Z - MinZ) * InvHeight, NodeRandom[Node], Sign, 0.0f));
		Binding.SwirlDirs.Add(Swirl[Node]);
		// 沿条带的坐标 S（先存不带号的，等这一段的上下游定了再打包）：两截各自从外端 0 走到切口 1；不切两截时就是整段的 u。
		const float U = UnitU[Unit];
		Binding.StripCoords.Add(Settings.bSplitHalves ? 1.0f - FMath::Abs(2.0f * U - 1.0f) : U);
		OutResult.Distance.Add(Dist[Node]);
		OutResult.PieceIds.Add(Settings.bSplitHalves ? UnitPiece[Unit] * 2 + Half : UnitPiece[Unit]);
		OutputOf.Add(Key, Index);
		if (Settings.bSplitHalves)
		{
			FIntPoint& Halves = HalfOutputs.FindOrAdd(Pair, FIntPoint(INDEX_NONE, INDEX_NONE));
			(Half != 0 ? Halves.Y : Halves.X) = Index;
			HalfNodeUnit.FindOrAdd(Pair, FIntPoint(Node, Unit));
		}
		return Index;
	};

	Mesh.Indices.Reserve(NumTriangles * 3 * (Settings.bDoubleSided ? 2 : 1));
	for (int32 Tri = 0; Tri < NumTriangles; ++Tri)
	{
		const int32 SourceTri = TriangleSource[Tri];
		const int32 Corners[3] = { Triangles[Tri].X, Triangles[Tri].Y, Triangles[Tri].Z };
		const int32 Units[3] = { UnitTriangles[Tri].X, UnitTriangles[Tri].Y, UnitTriangles[Tri].Z };
		for (int32 K = 0; K < 3; ++K)
		{
			Mesh.Indices.Add(uint32(Emit(int32(Source.Indices[SourceTri * 3 + K]), Corners[K], Units[K], FaceBand[Tri], TriHalf[Tri])));
		}
		Mesh.TriangleMaterialSlots.Add(bSlots ? Source.TriangleMaterialSlots[SourceTri] : 0);
	}
	TArray<int32> GlueNode;
	TArray<int32> GlueUnit;
	for (const TPair<uint64, FIntPoint>& Halves : HalfOutputs)
	{
		if (Halves.Value.X == INDEX_NONE || Halves.Value.Y == INDEX_NONE) continue;
		const FIntPoint NodeUnit = HalfNodeUnit.FindChecked(Halves.Key);
		Binding.GluePairs.Add(Halves.Value);
		GlueNode.Add(NodeUnit.X);
		GlueUnit.Add(NodeUnit.Y);
	}

	// 每个闭合的圈留一个口（用户 2026-11-11「扩散到最大值后断开，每一个圈都需要有一个断口」）。
	// 切口 = 同一块里节点相同或相邻的胶；半边块 = 同一截里靠三角连着的单元。把切口当成连半边块的边，按胶对数从少到多做 Kruskal：
	// 能连上两个还没连通的半边块的切口留着（照旧按 GlueBreakTimeRange 断），只有会绕成环的切口标成先断（GlueEarly）。
	// 闭合的圈切两截后两条切口连的是同一对半边块，后处理的那条先断（上面改斜过的排在最后；没改斜时是胶多的那条），
	// 圈从此是开口的、不再像橡皮筋一样往回收；开口的条带（含被边界噪声掐断的圈、带孤岛的条带）切口成树，一条都不先断。
	if (Binding.GluePairs.Num() > 0)
	{
		const int32 NumGlue = Binding.GluePairs.Num();
		auto Unite = [](TArray<int32>& Parents, int32 A, int32 B)
		{
			A = CSClothSplit_FindRoot(Parents, A);
			B = CSClothSplit_FindRoot(Parents, B);
			if (A == B) return false;
			Parents[FMath::Max(A, B)] = FMath::Min(A, B);
			return true;
		};

		TMultiMap<int32, int32> GlueOfNode;
		for (int32 G = 0; G < NumGlue; ++G) GlueOfNode.Add(GlueNode[G], G);
		TArray<int32> SeamParent;
		SeamParent.SetNumUninitialized(NumGlue);
		for (int32 G = 0; G < NumGlue; ++G) SeamParent[G] = G;
		TArray<int32> Near;
		for (int32 G = 0; G < NumGlue; ++G)
		{
			const int32 Node = GlueNode[G];
			Near.Reset();
			GlueOfNode.MultiFind(Node, Near);
			for (int32 Edge = Graph.Offsets[Node]; Edge < Graph.Offsets[Node + 1]; ++Edge) GlueOfNode.MultiFind(Graph.Neighbors[Edge], Near);
			for (const int32 Other : Near)
			{
				if (UnitPiece[GlueUnit[Other]] == UnitPiece[GlueUnit[G]]) Unite(SeamParent, G, Other);
			}
		}
		TMap<int32, TArray<int32>> SeamGlue;   // 切口根 → 它的胶
		for (int32 G = 0; G < NumGlue; ++G) SeamGlue.FindOrAdd(CSClothSplit_FindRoot(SeamParent, G)).Add(G);
		TArray<int32> Seams;
		SeamGlue.GenerateKeyArray(Seams);
		TSet<int32> SlantedSeams;   // 上面改斜的切口：排到最后，环上先断的一定是它
		for (const TPair<int32, TArray<int32>>& Seam : SeamGlue)
		{
			for (const int32 G : Seam.Value)
			{
				if (UnitSlantZone[GlueUnit[G]]) { SlantedSeams.Add(Seam.Key); break; }
			}
		}
		Seams.Sort([&SeamGlue, &SlantedSeams](int32 A, int32 B)
		{
			const bool bSlantA = SlantedSeams.Contains(A);
			const bool bSlantB = SlantedSeams.Contains(B);
			if (bSlantA != bSlantB) return bSlantB;
			const int32 SizeA = SeamGlue[A].Num();
			const int32 SizeB = SeamGlue[B].Num();
			return SizeA != SizeB ? SizeA < SizeB : A < B;
		});

		TArray<int32> HalfParent;   // (单元, 截) → 半边块
		HalfParent.SetNumUninitialized(NumUnits * 2);
		for (int32 Index = 0; Index < NumUnits * 2; ++Index) HalfParent[Index] = Index;
		for (int32 Tri = 0; Tri < NumTriangles; ++Tri)
		{
			const int32 Half = TriHalf[Tri];
			Unite(HalfParent, UnitTriangles[Tri].X * 2 + Half, UnitTriangles[Tri].Y * 2 + Half);
			Unite(HalfParent, UnitTriangles[Tri].X * 2 + Half, UnitTriangles[Tri].Z * 2 + Half);
		}
		Binding.GlueEarly.SetNumZeroed(NumGlue);
		for (const int32 Seam : Seams)
		{
			// 按加这一簇之前的状态判：它某一对胶的两截已经连通 ⇒ 这一簇让块绕成环，先断。同一簇里还连着别的小块时
			// （斜切口旁没清干净的孤岛）也先断，否则这个环就开不了口。
			bool bCloses = false;
			for (const int32 G : SeamGlue[Seam])
			{
				if (CSClothSplit_FindRoot(HalfParent, GlueUnit[G] * 2 + 0) == CSClothSplit_FindRoot(HalfParent, GlueUnit[G] * 2 + 1)) { bCloses = true; break; }
			}
			for (const int32 G : SeamGlue[Seam]) Unite(HalfParent, GlueUnit[G] * 2 + 0, GlueUnit[G] * 2 + 1);
			if (!bCloses) continue;
			for (const int32 G : SeamGlue[Seam]) Binding.GlueEarly[G] = 1;
			++OutResult.NumRingOpenings;
		}
	}

	// 每一段（PieceIds）的上下游：从外端（S 最小的顶点）指向另一端（S 最大的顶点）的弦与这一段旋流方向之和同向 ⇒ 旋流从外端
	// 流向另一端、外端在上游，打包成正号。沿着半圈条带的切向加起来正好平行于这条弦，所以弦就够判断了。
	{
		struct FSegment
		{
			FVector3f SwirlSum = FVector3f::ZeroVector;
			float MinS = TNumericLimits<float>::Max();
			float MaxS = TNumericLimits<float>::Lowest();
			FVector3f AtMin = FVector3f::ZeroVector;
			FVector3f AtMax = FVector3f::ZeroVector;
		};
		TMap<int32, FSegment> Segments;
		for (int32 Vertex = 0; Vertex < Binding.StripCoords.Num(); ++Vertex)
		{
			FSegment& Segment = Segments.FindOrAdd(OutResult.PieceIds[Vertex]);
			const float S = Binding.StripCoords[Vertex];
			Segment.SwirlSum += Binding.SwirlDirs[Vertex];
			if (S < Segment.MinS) { Segment.MinS = S; Segment.AtMin = Mesh.Positions[Vertex]; }
			if (S > Segment.MaxS) { Segment.MaxS = S; Segment.AtMax = Mesh.Positions[Vertex]; }
		}
		for (int32 Vertex = 0; Vertex < Binding.StripCoords.Num(); ++Vertex)
		{
			const FSegment& Segment = Segments.FindChecked(OutResult.PieceIds[Vertex]);
			const bool bOuterUpstream = FVector3f::DotProduct(Segment.AtMax - Segment.AtMin, Segment.SwirlSum) >= 0.0f;
			Binding.StripCoords[Vertex] = (1.0f + FMath::Clamp(Binding.StripCoords[Vertex], 0.0f, 1.0f)) * (bOuterUpstream ? 1.0f : -1.0f);
		}
	}

	if (Settings.bDoubleSided) CSClothSplit_AppendBackFaces(OutResult);

	OutResult.NumBands = MaxBand - MinBand + 1;
	OutResult.NumPieces = Settings.bSplitHalves ? TSet<int32>(OutResult.PieceIds).Num() : PieceFirstUnit.Num();
	OutResult.NumSeedVertices = Seeds.Num();
	UE_LOG(LogCSCloth, Log, TEXT("[CSClothSplit] %d source vertices -> %d bands, %d pieces (%d closed rings open early: %d along a slanted cut, %d kept straight; %d stray triangles moved to the other half), %d output vertices (%d seed vertices, %d smoothed)."),
		NumVertices, OutResult.NumBands, OutResult.NumPieces, OutResult.NumRingOpenings, NumSlantedCuts, NumStraightRings, NumIslandTrianglesFlipped, Mesh.Positions.Num(),
		OutResult.NumSeedVertices, OutResult.NumSmoothedVertices);
	return true;
}

bool Remesh(const FCSGpuMeshCPUData& Source, float TargetEdgeLength, FCSGpuMeshCPUData& OutMesh)
{
	using namespace UE::Geometry;
	OutMesh.Reset();
	if (Source.AttrLayout != FCSGpuMeshCPUData::EAttrLayout::PerVertex || !Source.IsValid() || !(TargetEdgeLength > 0.0f))
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSClothSplit] Remesh refused: needs a valid per-vertex mesh and a positive edge length."));
		return false;
	}

	// UV 缝两侧的渲染顶点同位置：先焊成连通的一张面（Houdini remesh2 的 hardenuvseams 也是关的）。
	// 非流形的三角（第三个三角挂上同一条边）进不了 FDynamicMesh3，丢掉：重网格只要一张走得通的面。
	TArray<uint32> VertexToNode;
	TArray<int32> NodeSource;
	CSClothSetup::WeldPositions(Source.Positions, 0.01f, nullptr, VertexToNode, NodeSource);
	FDynamicMesh3 Input;
	for (const int32 Vertex : NodeSource) Input.AppendVertex(FVector3d(Source.Positions[Vertex]));
	int32 Rejected = 0;
	for (int32 Index = 0; Index + 2 < Source.Indices.Num(); Index += 3)
	{
		const int32 A = int32(VertexToNode[Source.Indices[Index + 0]]);
		const int32 B = int32(VertexToNode[Source.Indices[Index + 1]]);
		const int32 C = int32(VertexToNode[Source.Indices[Index + 2]]);
		if (A == B || B == C || A == C || Input.AppendTriangle(A, B, C) < 0) ++Rejected;
	}
	const int32 InputTriangles = Input.TriangleCount();
	if (InputTriangles == 0)
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSClothSplit] Remesh refused: no manifold triangle survived welding."));
		return false;
	}

	UDynamicMesh* Work = NewObject<UDynamicMesh>(GetTransientPackage());
	Work->SetMesh(MoveTemp(Input));
	FGeometryScriptRemeshOptions RemeshOptions;
	RemeshOptions.bDiscardAttributes = true;
	FGeometryScriptUniformRemeshOptions UniformOptions;
	UniformOptions.TargetType = EGeometryScriptUniformRemeshTargetType::TargetEdgeLength;
	UniformOptions.TargetEdgeLength = TargetEdgeLength;
	UGeometryScriptLibrary_RemeshingFunctions::ApplyUniformRemesh(Work, RemeshOptions, UniformOptions, nullptr);

	Work->ProcessMesh([&OutMesh](const FDynamicMesh3& Result)
	{
		FMeshNormals Normals(&Result);
		Normals.ComputeVertexNormals();
		TArray<int32> Compact;
		Compact.Init(INDEX_NONE, Result.MaxVertexID());
		for (const int32 Vertex : Result.VertexIndicesItr())
		{
			Compact[Vertex] = OutMesh.Positions.Num();
			const FVector3f Normal = FVector3f(Normals[Vertex]).GetSafeNormal(UE_SMALL_NUMBER, FVector3f::UnitZ());
			// 切线取任意一条与法线垂直的：布不用法线贴图，SkinBack 只要求它与法线正交。
			const FVector3f Axis = FMath::Abs(Normal.Z) < 0.9f ? FVector3f::UnitZ() : FVector3f::UnitX();
			OutMesh.Positions.Add(FVector3f(Result.GetVertex(Vertex)));
			OutMesh.Normals.Add(Normal);
			OutMesh.Tangents.Add(FVector3f::CrossProduct(Axis, Normal).GetSafeNormal());
			OutMesh.BinormalSigns.Add(1.0f);
			OutMesh.TexCoords().Add(FVector2f::ZeroVector);
		}
		for (const int32 Triangle : Result.TriangleIndicesItr())
		{
			const FIndex3i Tri = Result.GetTriangle(Triangle);
			OutMesh.Indices.Append({ uint32(Compact[Tri.A]), uint32(Compact[Tri.B]), uint32(Compact[Tri.C]) });
			OutMesh.TriangleMaterialSlots.Add(0);
		}
	});
	Work->MarkAsGarbage();
	OutMesh.Materials = Source.Materials;
	OutMesh.SourceSpace = Source.SourceSpace;
	OutMesh.AttrLayout = FCSGpuMeshCPUData::EAttrLayout::PerVertex;
	UE_LOG(LogCSCloth, Log, TEXT("[CSClothSplit] Remeshed %d nodes / %d triangles at %.2f cm -> %d vertices / %d triangles (%d source triangles dropped)."),
		NodeSource.Num(), InputTriangles, TargetEdgeLength, OutMesh.Positions.Num(), OutMesh.Indices.Num() / 3, Rejected);
	return OutMesh.IsValid();
}

bool BindToSurface(const FCSGpuMeshCPUData& Surface, FCSGpuMeshCPUData& InOutMesh, FCSClothVertexBinding& InOutBinding)
{
	using namespace UE::Geometry;
	if (Surface.AttrLayout != FCSGpuMeshCPUData::EAttrLayout::PerVertex || !Surface.IsValid() || !InOutMesh.IsValid())
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSClothSplit] BindToSurface refused: needs two valid per-vertex meshes."));
		return false;
	}

	// 三角汤：每个三角自己的三个顶点，非流形也建得起来，三角号 = Surface 的三角号。
	const int32 NumSurfaceTriangles = Surface.Indices.Num() / 3;
	FDynamicMesh3 Soup;
	for (int32 Triangle = 0; Triangle < NumSurfaceTriangles; ++Triangle)
	{
		const int32 A = Soup.AppendVertex(FVector3d(Surface.Positions[Surface.Indices[Triangle * 3 + 0]]));
		const int32 B = Soup.AppendVertex(FVector3d(Surface.Positions[Surface.Indices[Triangle * 3 + 1]]));
		const int32 C = Soup.AppendVertex(FVector3d(Surface.Positions[Surface.Indices[Triangle * 3 + 2]]));
		Soup.AppendTriangle(A, B, C);
	}
	const FDynamicMeshAABBTree3 Tree(&Soup, true);

	const int32 NumVertices = InOutMesh.Positions.Num();
	const int32 NumChannels = FMath::Clamp(Surface.NumTexCoordChannels, 1, FCSGpuMeshCPUData::MaxTexCoordChannels);
	const bool bColors = Surface.Colors.Num() == Surface.Positions.Num();
	InOutBinding.AnchorSources.SetNumUninitialized(NumVertices);
	InOutBinding.AnchorWeights.SetNumUninitialized(NumVertices);
	for (int32 Channel = 0; Channel < NumChannels; ++Channel) InOutMesh.TexCoordChannels[Channel].SetNumZeroed(NumVertices);
	InOutMesh.NumTexCoordChannels = NumChannels;
	if (bColors) InOutMesh.Colors.SetNumUninitialized(NumVertices);
	TArray<int32> VertexTriangle;
	VertexTriangle.Init(INDEX_NONE, NumVertices);
	ParallelFor(TEXT("CSClothSplit.BindToSurface"), NumVertices, 256, [&](int32 Vertex)
	{
		const FVector3d Point(InOutMesh.Positions[Vertex]);
		double DistanceSqr = 0.0;
		const int32 Triangle = Tree.FindNearestTriangle(Point, DistanceSqr);
		if (!Soup.IsTriangle(Triangle)) return;
		const FIndex3i Corners = Soup.GetTriangle(Triangle);
		FDistPoint3Triangle3d Query(Point, FTriangle3d(Soup.GetVertex(Corners.A), Soup.GetVertex(Corners.B), Soup.GetVertex(Corners.C)));
		Query.GetSquared();
		const FVector3f Weights(Query.TriangleBaryCoords);
		const FIntVector Sources(int32(Surface.Indices[Triangle * 3 + 0]), int32(Surface.Indices[Triangle * 3 + 1]), int32(Surface.Indices[Triangle * 3 + 2]));
		InOutBinding.AnchorSources[Vertex] = Sources;
		InOutBinding.AnchorWeights[Vertex] = Weights;
		VertexTriangle[Vertex] = Triangle;
		for (int32 Channel = 0; Channel < NumChannels; ++Channel)
		{
			const TArray<FVector2f>& UVs = Surface.TexCoordChannels[Channel];
			InOutMesh.TexCoordChannels[Channel][Vertex] = UVs[Sources.X] * Weights.X + UVs[Sources.Y] * Weights.Y + UVs[Sources.Z] * Weights.Z;
		}
		if (bColors)
		{
			InOutMesh.Colors[Vertex] = Surface.Colors[Sources.X] * Weights.X + Surface.Colors[Sources.Y] * Weights.Y + Surface.Colors[Sources.Z] * Weights.Z;
		}
	});
	if (VertexTriangle.Contains(INDEX_NONE))
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSClothSplit] BindToSurface: some vertices found no surface triangle."));
		return false;
	}

	const bool bSlots = Surface.TriangleMaterialSlots.Num() == NumSurfaceTriangles;
	InOutMesh.TriangleMaterialSlots.SetNumUninitialized(InOutMesh.Indices.Num() / 3);
	for (int32 Triangle = 0; Triangle < InOutMesh.TriangleMaterialSlots.Num(); ++Triangle)
	{
		InOutMesh.TriangleMaterialSlots[Triangle] = bSlots ? Surface.TriangleMaterialSlots[VertexTriangle[InOutMesh.Indices[Triangle * 3]]] : 0;
	}
	InOutMesh.Materials = Surface.Materials;
	return true;
}
}
