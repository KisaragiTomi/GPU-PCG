#include "CSClothSim.h"

#include "CSGpuMeshTypes.h"
#include "CSClothLayout.ush"   // CS_CLOTH_FREE_PARTICLE / CS_CLOTH_CONSTRAINT_*（与 CSClothSim.usf 同一份）

#include "Algo/Sort.h"

DEFINE_LOG_CATEGORY(LogCSCloth);

namespace
{
// Unity/jumbo 构建共享 TU：本文件的 file-local 名字一律带 CSCloth_ 前缀（CSMB_ 的教训）。

uint32 CSCloth_FloatBits(float Value)
{
	uint32 Bits = 0;
	FMemory::Memcpy(&Bits, &Value, sizeof(Bits));
	return Bits;
}

uint64 CSCloth_EdgeKey(uint32 A, uint32 B)
{
	return A < B ? (uint64(A) << 32) | uint64(B) : (uint64(B) << 32) | uint64(A);
}

/** 块号 → [0, 1) 的随机数（murmur3 的 32 位收尾混合），同一块每次 setup 都一样。 */
float CSCloth_PieceRandom(uint32 Piece)
{
	uint32 H = Piece * 0x9E3779B9u + 0x85EBCA6Bu;
	H ^= H >> 16;
	H *= 0x85EBCA6Bu;
	H ^= H >> 13;
	H *= 0xC2B2AE35u;
	H ^= H >> 16;
	return float(H >> 8) * (1.0f / 16777216.0f);
}

/** 一条边两侧的对顶点。非流形边（≥ 3 个三角）只记前两个，并且不出弯曲约束。 */
struct FCSClothEdgeAdjacency
{
	uint32 Opposite[2] = { 0, 0 };
	int32 TriangleCount = 0;
};

float CSCloth_ColorChannel(const FVector4f& Color, ECSClothPinColorChannel Channel)
{
	switch (Channel)
	{
	case ECSClothPinColorChannel::Red:   return Color.X;
	case ECSClothPinColorChannel::Green: return Color.Y;
	case ECSClothPinColorChannel::Blue:  return Color.Z;
	case ECSClothPinColorChannel::Alpha: return Color.W;
	default:                             return 0.0f;
	}
}

/** 绑定里的每条非空数组都必须逐渲染顶点；对不上就整份不用（宿主交的绑定与回读的网格不是同一份）。 */
bool CSCloth_BindingMatches(const FCSClothVertexBinding& Binding, int32 NumVertices)
{
	auto Fits = [NumVertices](int32 Count) { return Count == 0 || Count == NumVertices; };
	const bool bAnchorArrays = Binding.AnchorParams.Num() == 0
		|| (Binding.AnchorSources.Num() == Binding.AnchorParams.Num() && Binding.AnchorWeights.Num() == Binding.AnchorParams.Num())
		|| (Binding.AnchorSources.IsEmpty() && Binding.AnchorWeights.IsEmpty());
	return Fits(Binding.WeldKeys.Num()) && Fits(Binding.AnchorParams.Num()) && Fits(Binding.SwirlDirs.Num())
		&& Fits(Binding.StripCoords.Num()) && bAnchorArrays;
}

/** 多源 Dijkstra：从全部钉住粒子出发沿拉伸边走，得到每个粒子到最近钉点的测地距离与那个钉点。 */
void CSCloth_GeodesicFromPins(int32 NumParticles, const TArray<FUintVector4>& StretchConstraints,
	const TArray<float>& InvMass, TArray<float>& OutDistance, TArray<int32>& OutAnchor)
{
	// CSR 邻接表。
	TArray<int32> Offsets;
	Offsets.SetNumZeroed(NumParticles + 1);
	for (const FUintVector4& C : StretchConstraints) { ++Offsets[C.X + 1]; ++Offsets[C.Y + 1]; }
	for (int32 P = 0; P < NumParticles; ++P) Offsets[P + 1] += Offsets[P];

	TArray<int32> Cursor = Offsets;
	TArray<int32> Neighbor;
	TArray<float> Weight;
	Neighbor.SetNumUninitialized(Offsets[NumParticles]);
	Weight.SetNumUninitialized(Offsets[NumParticles]);
	for (const FUintVector4& C : StretchConstraints)
	{
		float Rest = 0.0f;
		FMemory::Memcpy(&Rest, &C.Z, sizeof(Rest));
		Neighbor[Cursor[C.X]] = int32(C.Y); Weight[Cursor[C.X]++] = Rest;
		Neighbor[Cursor[C.Y]] = int32(C.X); Weight[Cursor[C.Y]++] = Rest;
	}

	OutDistance.Init(TNumericLimits<float>::Max(), NumParticles);
	OutAnchor.Init(INDEX_NONE, NumParticles);

	struct FNode
	{
		float Distance;
		int32 Particle;
		bool operator<(const FNode& Other) const { return Distance < Other.Distance; }
	};
	TArray<FNode> Heap;
	for (int32 P = 0; P < NumParticles; ++P)
	{
		if (InvMass[P] > 0.0f) continue;
		OutDistance[P] = 0.0f;
		OutAnchor[P] = P;
		Heap.HeapPush(FNode{ 0.0f, P });
	}

	while (Heap.Num() > 0)
	{
		FNode Node;
		Heap.HeapPop(Node, EAllowShrinking::No);
		if (Node.Distance > OutDistance[Node.Particle]) continue;
		for (int32 Edge = Offsets[Node.Particle]; Edge < Offsets[Node.Particle + 1]; ++Edge)
		{
			const int32 Next = Neighbor[Edge];
			const float Candidate = Node.Distance + Weight[Edge];
			if (Candidate >= OutDistance[Next]) continue;
			OutDistance[Next] = Candidate;
			OutAnchor[Next] = OutAnchor[Node.Particle];
			Heap.HeapPush(FNode{ Candidate, Next });
		}
	}
}

/**
 * 贪心上色 [First, First + Count) 这一段约束，颜色号从 ColorBase 起，结果写进 OutColor。返回用掉的颜色数，
 * 超出上限（某个可动粒子挂了 ≥ 256 条约束，不是布）返回 INDEX_NONE。
 *
 * 只有**可动**端点算冲突：钉住的粒子只读不写，任意多条同色约束共享它都没有竞争。
 */
int32 CSCloth_GreedyColor(int32 NumParticles, const TArray<float>& InvMass, const TArray<FUintVector4>& Constraints,
	int32 First, int32 Count, int32 ColorBase, TArray<int32>& OutColor)
{
	constexpr int32 Words = 4;   // 256 种颜色
	TArray<uint64> Used;
	Used.SetNumZeroed(NumParticles * Words);
	int32 NumColors = 0;
	for (int32 C = First; C < First + Count; ++C)
	{
		const FUintVector4& Record = Constraints[C];
		const bool bMoveA = InvMass[Record.X] > 0.0f;
		const bool bMoveB = InvMass[Record.Y] > 0.0f;
		int32 Chosen = INDEX_NONE;
		for (int32 Word = 0; Word < Words && Chosen == INDEX_NONE; ++Word)
		{
			uint64 Taken = 0;
			if (bMoveA) Taken |= Used[Record.X * Words + Word];
			if (bMoveB) Taken |= Used[Record.Y * Words + Word];
			if (Taken != ~0ull) Chosen = Word * 64 + int32(FMath::CountTrailingZeros64(~Taken));
		}
		if (Chosen == INDEX_NONE) return INDEX_NONE;

		const uint64 Bit = 1ull << (Chosen % 64);
		if (bMoveA) Used[Record.X * Words + Chosen / 64] |= Bit;
		if (bMoveB) Used[Record.Y * Words + Chosen / 64] |= Bit;
		OutColor[C] = ColorBase + Chosen;
		NumColors = FMath::Max(NumColors, Chosen + 1);
	}
	return NumColors;
}
}

int64 FCSClothSetupData::GetGpuBytes() const
{
	// 粒子域：Positions / PrevPositions / RestPositions / ParticleNormals / RestNormals 各 float4，
	// NormalAccum int3，DeltaAccum int4（Jacobi），PinGroups uint。约束域：uint4 记录 + float λ + float RestCapture。
	// 映射域：CornerToParticle uint + RestTangents 2 uint。三角：3 uint。见 CSClothSimRender.cpp 的分配。
	// 带锚点时另有 AnchorParams / FieldDirs / AnchorTargets / PrevAnchorTargets 各 float4，约束另有一份每帧的有效原长 float。
	const int64 PerParticle = 5 * 16 + 12 + 16 + 4 + (HasAnchors() ? 4 * 16 : 0);
	const int64 PerConstraint = 16 + 4 + 4 + (HasAnchors() ? 4 : 0);
	const int64 PerRenderVertex = 4 + 8;
	return int64(NumParticles) * PerParticle
		+ int64(Constraints.Num()) * PerConstraint
		+ int64(NumRenderVertices) * PerRenderVertex
		+ int64(TriangleParticles.Num()) * 4
		+ 64;
}

namespace CSClothSetup
{
/**
 * UV 缝与硬边两侧的副本逐位相等，所以命中的几乎都是同一格；查邻格只为容差内但恰好跨格的那一点点浮点噪声。
 * 带焊接键时同一格里键不同的点各成一簇（带状分块的切口两侧就是这样分开的）。
 */
void WeldPositions(const TArray<FVector3f>& Positions, float Tolerance, const TArray<uint32>* Keys,
	TArray<uint32>& OutCornerToParticle, TArray<int32>& OutParticleSource)
{
	const double Cell = FMath::Max(double(Tolerance), 1e-6);
	const double ToleranceSq = Cell * Cell;
	const bool bKeyed = Keys && Keys->Num() == Positions.Num();

	TMap<FIntVector, TArray<int32, TInlineAllocator<2>>> Grid;
	Grid.Reserve(Positions.Num());
	OutCornerToParticle.SetNumUninitialized(Positions.Num());
	OutParticleSource.Reset();

	for (int32 Vertex = 0; Vertex < Positions.Num(); ++Vertex)
	{
		const FVector P(Positions[Vertex]);
		const FIntVector Key(
			FMath::FloorToInt32(P.X / Cell), FMath::FloorToInt32(P.Y / Cell), FMath::FloorToInt32(P.Z / Cell));

		int32 Found = INDEX_NONE;
		for (int32 DZ = -1; DZ <= 1 && Found == INDEX_NONE; ++DZ)
		for (int32 DY = -1; DY <= 1 && Found == INDEX_NONE; ++DY)
		for (int32 DX = -1; DX <= 1 && Found == INDEX_NONE; ++DX)
		{
			const TArray<int32, TInlineAllocator<2>>* Bucket = Grid.Find(Key + FIntVector(DX, DY, DZ));
			if (!Bucket) continue;
			for (const int32 Particle : *Bucket)
			{
				const int32 Source = OutParticleSource[Particle];
				if (bKeyed && (*Keys)[Source] != (*Keys)[Vertex]) continue;
				if (FVector::DistSquared(FVector(Positions[Source]), P) <= ToleranceSq)
				{
					Found = Particle;
					break;
				}
			}
		}

		if (Found == INDEX_NONE)
		{
			Found = OutParticleSource.Add(Vertex);
			Grid.FindOrAdd(Key).Add(Found);
		}
		OutCornerToParticle[Vertex] = uint32(Found);
	}
}

bool BuildFromSnapshot(const FCSGpuMeshCPUData& Snapshot, const FCSClothSetupOptions& Options, FCSClothSetupData& OutData)
{
	OutData = FCSClothSetupData();

	if (Snapshot.AttrLayout != FCSGpuMeshCPUData::EAttrLayout::PerVertex)
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSCloth] Setup refused: the snapshot is per-corner; the cloth needs the per-vertex layout UCSMesh::ReadbackMeshSync produces."));
		return false;
	}
	const int32 NumVertices = Snapshot.Positions.Num();
	if (NumVertices < 3 || Snapshot.Indices.Num() < 3 || Snapshot.Indices.Num() % 3 != 0)
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSCloth] Setup refused: %d vertices / %d indices is not a triangle mesh."),
			NumVertices, Snapshot.Indices.Num());
		return false;
	}

	const FCSClothVertexBinding* Binding = Options.Binding;
	if (Binding && !CSCloth_BindingMatches(*Binding, NumVertices))
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSCloth] Setup ignores the vertex binding: its arrays do not match the %d vertices of the mesh."), NumVertices);
		Binding = nullptr;
	}

	// --- 焊接：渲染顶点 → 粒子
	TArray<int32> ParticleSource;   // 每粒子取哪个渲染顶点的位置
	WeldPositions(Snapshot.Positions, Options.WeldTolerance, Binding && Binding->WeldKeys.Num() > 0 ? &Binding->WeldKeys : nullptr,
		OutData.CornerToParticle, ParticleSource);
	const int32 NumParticles = ParticleSource.Num();
	OutData.NumParticles = NumParticles;
	OutData.NumRenderVertices = NumVertices;

	TArray<FVector3f> SimPositions;
	SimPositions.SetNumUninitialized(NumParticles);
	for (int32 P = 0; P < NumParticles; ++P)
	{
		SimPositions[P] = FVector3f(FVector(Snapshot.Positions[ParticleSource[P]]) - Options.SimOrigin);
		OutData.RestBounds += SimPositions[P];
	}

	// --- 三角：映射到粒子，剔除退化与重复（双面网格的背面）
	TSet<FIntVector> SeenTriangles;
	SeenTriangles.Reserve(Snapshot.Indices.Num() / 3);
	OutData.TriangleParticles.Reserve(Snapshot.Indices.Num());
	for (int32 Corner = 0; Corner + 2 < Snapshot.Indices.Num(); Corner += 3)
	{
		const uint32 I0 = Snapshot.Indices[Corner + 0];
		const uint32 I1 = Snapshot.Indices[Corner + 1];
		const uint32 I2 = Snapshot.Indices[Corner + 2];
		if (int32(I0) >= NumVertices || int32(I1) >= NumVertices || int32(I2) >= NumVertices)
		{
			UE_LOG(LogCSCloth, Warning, TEXT("[CSCloth] Setup refused: index %d points past the %d vertices."), Corner, NumVertices);
			OutData = FCSClothSetupData();
			return false;
		}
		const uint32 A = OutData.CornerToParticle[I0];
		const uint32 B = OutData.CornerToParticle[I1];
		const uint32 C = OutData.CornerToParticle[I2];
		if (A == B || B == C || A == C) continue;

		uint32 Sorted[3] = { A, B, C };
		Algo::Sort(Sorted);
		bool bAlreadySeen = false;
		SeenTriangles.Add(FIntVector(int32(Sorted[0]), int32(Sorted[1]), int32(Sorted[2])), &bAlreadySeen);
		if (bAlreadySeen) continue;

		OutData.TriangleParticles.Append({ A, B, C });
	}
	const int32 NumTriangles = OutData.TriangleParticles.Num() / 3;
	if (NumTriangles == 0)
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSCloth] Setup refused: every triangle is degenerate after welding (tolerance %.4f cm)."),
			Options.WeldTolerance);
		OutData = FCSClothSetupData();
		return false;
	}

	// --- 块：三角连通的粒子归一块（带状分块里就是一段条带），用胶粘着的两截也算同一块。根取块里最小的粒子号，
	// 结果与三角的顺序无关。锚点的逐块随机数（绳的刚度 / 收回快慢的差别）与胶的逐条带断开时刻都按它算。
	// 两截各拿各的随机数时，断开前一截的绳可以比另一截硬到 8 倍，两截被往两边扯，胶合不上（2026-11-10 实测）；
	// 同一块随机数则断开前整条带一起动、断开后两截仍按这条带的快慢收回。
	TArray<int32> PieceRoot;
	PieceRoot.SetNumUninitialized(NumParticles);
	for (int32 P = 0; P < NumParticles; ++P) PieceRoot[P] = P;
	auto FindRoot = [&PieceRoot](int32 P)
	{
		while (PieceRoot[P] != P)
		{
			PieceRoot[P] = PieceRoot[PieceRoot[P]];
			P = PieceRoot[P];
		}
		return P;
	};
	{
		auto Unite = [&PieceRoot, &FindRoot](int32 X, int32 Y)
		{
			X = FindRoot(X);
			Y = FindRoot(Y);
			if (X != Y) PieceRoot[FMath::Max(X, Y)] = FMath::Min(X, Y);
		};
		for (int32 Tri = 0; Tri < NumTriangles; ++Tri)
		{
			Unite(int32(OutData.TriangleParticles[Tri * 3 + 0]), int32(OutData.TriangleParticles[Tri * 3 + 1]));
			Unite(int32(OutData.TriangleParticles[Tri * 3 + 0]), int32(OutData.TriangleParticles[Tri * 3 + 2]));
		}
		if (Binding)
		{
			for (const FIntPoint& Pair : Binding->GluePairs)
			{
				if (!OutData.CornerToParticle.IsValidIndex(Pair.X) || !OutData.CornerToParticle.IsValidIndex(Pair.Y)) continue;
				Unite(int32(OutData.CornerToParticle[Pair.X]), int32(OutData.CornerToParticle[Pair.Y]));
			}
		}
	}

	// --- 质量：相邻三角面积的 1/3（cm² → m²）
	TArray<double> Mass;
	Mass.SetNumZeroed(NumParticles);
	TMap<uint64, FCSClothEdgeAdjacency> Edges;
	Edges.Reserve(NumTriangles * 2);
	const double KgPerCm2 = double(FMath::Max(Options.ArealDensity, 1e-4f)) * 1e-4;
	for (int32 Tri = 0; Tri < NumTriangles; ++Tri)
	{
		const uint32 V[3] = { OutData.TriangleParticles[Tri * 3 + 0], OutData.TriangleParticles[Tri * 3 + 1], OutData.TriangleParticles[Tri * 3 + 2] };
		const FVector PA(SimPositions[V[0]]), PB(SimPositions[V[1]]), PC(SimPositions[V[2]]);
		const double Area = 0.5 * FVector::CrossProduct(PB - PA, PC - PA).Size();
		for (const uint32 Particle : V) Mass[Particle] += Area * KgPerCm2 / 3.0;

		for (int32 Side = 0; Side < 3; ++Side)
		{
			FCSClothEdgeAdjacency& Adjacency = Edges.FindOrAdd(CSCloth_EdgeKey(V[Side], V[(Side + 1) % 3]));
			if (Adjacency.TriangleCount < 2) Adjacency.Opposite[Adjacency.TriangleCount] = V[(Side + 2) % 3];
			++Adjacency.TriangleCount;
		}
	}

	// --- 钉点：钉盒（先到先得），再顶点色遮罩
	OutData.PinGroups.Init(CS_CLOTH_FREE_PARTICLE, NumParticles);
	const int32 NumGroups = FMath::Max(Options.NumPinGroups, 1);
	for (int32 P = 0; P < NumParticles; ++P)
	{
		const FVector World(Snapshot.Positions[ParticleSource[P]]);
		for (const FCSClothSetupOptions::FPinBox& Pin : Options.PinBoxes)
		{
			if (!Pin.WorldBox.IsValid || !Pin.WorldBox.IsInsideOrOn(World)) continue;
			OutData.PinGroups[P] = FMath::Min(Pin.Group, uint32(NumGroups - 1));
			break;
		}
	}
	if (Options.PinColorChannel != ECSClothPinColorChannel::None && Snapshot.Colors.Num() == NumVertices)
	{
		for (int32 Vertex = 0; Vertex < NumVertices; ++Vertex)
		{
			const uint32 Particle = OutData.CornerToParticle[Vertex];
			if (OutData.PinGroups[Particle] != CS_CLOTH_FREE_PARTICLE) continue;
			if (CSCloth_ColorChannel(Snapshot.Colors[Vertex], Options.PinColorChannel) >= Options.PinColorThreshold)
				OutData.PinGroups[Particle] = 0;
		}
	}

	TArray<float> InvMass;
	InvMass.SetNumUninitialized(NumParticles);
	OutData.RestPositions.SetNumUninitialized(NumParticles);
	for (int32 P = 0; P < NumParticles; ++P)
	{
		// 不属于任何三角的粒子（孤立顶点、只在退化三角里出现的顶点）没有质量，也不是布：
		// 当成钉在组 0 上，跟着宿主走，永远不会被积分出 NaN。
		if (Mass[P] <= 0.0 && OutData.PinGroups[P] == CS_CLOTH_FREE_PARTICLE) OutData.PinGroups[P] = 0;
		const bool bPinned = OutData.PinGroups[P] != CS_CLOTH_FREE_PARTICLE;
		InvMass[P] = bPinned ? 0.0f : float(1.0 / Mass[P]);
		OutData.RestPositions[P] = FVector4f(SimPositions[P], InvMass[P]);
		OutData.TotalMassKg += Mass[P];
		if (bPinned) ++OutData.NumPinned;
	}

	// --- 约束：拉伸（每条唯一边）| 弯曲（流形内边两侧对顶点之间的跨边距离）| tether
	OutData.Constraints.Reserve(Edges.Num() * 2 + NumParticles);
	for (const TPair<uint64, FCSClothEdgeAdjacency>& Edge : Edges)
	{
		const uint32 A = uint32(Edge.Key >> 32);
		const uint32 B = uint32(Edge.Key & 0xffffffffu);
		if (InvMass[A] <= 0.0f && InvMass[B] <= 0.0f) continue;   // 两端都钉死：约束永远解不动
		const float Rest = FVector3f::Dist(SimPositions[A], SimPositions[B]);
		OutData.Constraints.Add(FUintVector4(A, B, CSCloth_FloatBits(Rest), CS_CLOTH_CONSTRAINT_STRETCH));
	}
	OutData.NumStretch = OutData.Constraints.Num();

	// 测地距离要走全部边（包括两端都钉死的那些），所以另建一份完整的边表。
	TArray<FUintVector4> AllEdges;
	AllEdges.Reserve(Edges.Num());
	for (const TPair<uint64, FCSClothEdgeAdjacency>& Edge : Edges)
	{
		const uint32 A = uint32(Edge.Key >> 32);
		const uint32 B = uint32(Edge.Key & 0xffffffffu);
		AllEdges.Add(FUintVector4(A, B, CSCloth_FloatBits(FVector3f::Dist(SimPositions[A], SimPositions[B])), 0));
	}

	TSet<uint64> BendPairs;
	BendPairs.Reserve(Edges.Num());
	for (const TPair<uint64, FCSClothEdgeAdjacency>& Edge : Edges)
	{
		if (Edge.Value.TriangleCount != 2) continue;
		const uint32 A = Edge.Value.Opposite[0];
		const uint32 B = Edge.Value.Opposite[1];
		if (A == B || (InvMass[A] <= 0.0f && InvMass[B] <= 0.0f)) continue;
		bool bDuplicate = false;
		BendPairs.Add(CSCloth_EdgeKey(A, B), &bDuplicate);
		if (bDuplicate) continue;
		const float Rest = FVector3f::Dist(SimPositions[A], SimPositions[B]);
		OutData.Constraints.Add(FUintVector4(A, B, CSCloth_FloatBits(Rest), CS_CLOTH_CONSTRAINT_BEND));
	}
	OutData.NumBend = OutData.Constraints.Num() - OutData.NumStretch;

	// --- 胶：绑定给的渲染顶点对 → 粒子对，长度 0。断开时刻按条带取：两截各是一块，块对相同的胶拿同一个随机比例，
	// 一条带的整条切口同时断开。
	if (Binding && Binding->GluePairs.Num() > 0)
	{
		TSet<uint64> GlueSeen;
		GlueSeen.Reserve(Binding->GluePairs.Num());
		const bool bEarlyFlags = Binding->GlueEarly.Num() == Binding->GluePairs.Num();
		for (int32 PairIndex = 0; PairIndex < Binding->GluePairs.Num(); ++PairIndex)
		{
			const FIntPoint& Pair = Binding->GluePairs[PairIndex];
			if (!OutData.CornerToParticle.IsValidIndex(Pair.X) || !OutData.CornerToParticle.IsValidIndex(Pair.Y)) continue;
			const uint32 A = OutData.CornerToParticle[Pair.X];
			const uint32 B = OutData.CornerToParticle[Pair.Y];
			if (A == B || (InvMass[A] <= 0.0f && InvMass[B] <= 0.0f)) continue;
			bool bDuplicate = false;
			GlueSeen.Add(CSCloth_EdgeKey(A, B), &bDuplicate);
			if (bDuplicate) continue;
			// 闭合的圈上先断的那条切口存 −1（shader 按 GlueRingOpenTime 断），其余存这一条带的断开比例 [0, 1)。
			const uint32 RootA = uint32(FindRoot(int32(A)));
			const uint32 RootB = uint32(FindRoot(int32(B)));
			const bool bEarly = bEarlyFlags && Binding->GlueEarly[PairIndex] != 0;
			const float Break = bEarly ? -1.0f : CSCloth_PieceRandom(HashCombineFast(FMath::Min(RootA, RootB), FMath::Max(RootA, RootB)));
			OutData.Constraints.Add(FUintVector4(A, B, CSCloth_FloatBits(Break), CS_CLOTH_CONSTRAINT_GLUE));
		}
	}
	OutData.NumGlue = OutData.Constraints.Num() - OutData.NumStretch - OutData.NumBend;

	TArray<float> Geodesic;
	TArray<int32> Anchor;
	CSCloth_GeodesicFromPins(NumParticles, AllEdges, InvMass, Geodesic, Anchor);

	const float TetherScale = FMath::Max(Options.TetherScale, 1.0f);
	if (Options.bBuildTethers && OutData.NumPinned > 0)
	{
		for (int32 P = 0; P < NumParticles; ++P)
		{
			if (InvMass[P] <= 0.0f || Anchor[P] == INDEX_NONE || Geodesic[P] <= UE_KINDA_SMALL_NUMBER) continue;
			OutData.Constraints.Add(FUintVector4(uint32(P), uint32(Anchor[P]),
				CSCloth_FloatBits(Geodesic[P] * TetherScale), CS_CLOTH_CONSTRAINT_TETHER));
		}
	}
	OutData.NumTether = OutData.Constraints.Num() - OutData.NumStretch - OutData.NumBend - OutData.NumGlue;

	// --- Gauss-Seidel 上色：三段各自上色、各自占一组颜色，按求解顺序 —— 拉伸 + 弯曲在前；tether 其次，
	// 「把超出上限的拉回来」（长程约束的惯常用法）；胶最后，每次迭代都以把切口粘死收尾。胶不能排在 tether 前面：
	// tether 只沿网格边走、过不了切口，只有连着钉点的那一截有，它把这一截往回拽、另一截不动，切口又裂开
	// （2026-11-10 实测，胶排在 tether 前时断开前最大裂缝 5.8 cm）。切口上的粒子只有一个胶伙伴、每个自由粒子
	// 只有一条 tether，所以这两段通常各占一种颜色。
	TArray<int32> Color;
	Color.SetNumUninitialized(OutData.Constraints.Num());
	const int32 NumDistance = OutData.NumStretch + OutData.NumBend;
	const int32 DistanceColors = CSCloth_GreedyColor(NumParticles, InvMass, OutData.Constraints, 0, NumDistance, 0, Color);
	const int32 TetherColors = DistanceColors == INDEX_NONE ? INDEX_NONE
		: CSCloth_GreedyColor(NumParticles, InvMass, OutData.Constraints, NumDistance + OutData.NumGlue, OutData.NumTether,
			DistanceColors, Color);
	const int32 GlueColors = TetherColors == INDEX_NONE ? INDEX_NONE
		: CSCloth_GreedyColor(NumParticles, InvMass, OutData.Constraints, NumDistance, OutData.NumGlue,
			DistanceColors + TetherColors, Color);
	if (GlueColors == INDEX_NONE)
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSCloth] Setup refused: a particle carries more than 256 constraints, which is not a cloth mesh."));
		OutData = FCSClothSetupData();
		return false;
	}
	OutData.GlueColorBegin = DistanceColors + TetherColors;
	OutData.GlueColorEnd = OutData.GlueColorBegin + GlueColors;

	// 按颜色稳定排序（计数排序），同色约束连续存放；ColorRanges 就是每次派发的 [Offset, Count)。
	const int32 NumColors = DistanceColors + GlueColors + TetherColors;
	TArray<int32> Cursor;
	Cursor.SetNumZeroed(NumColors);
	for (const int32 C : Color) ++Cursor[C];
	OutData.ColorRanges.SetNumUninitialized(NumColors);
	int32 Offset = 0;
	for (int32 K = 0; K < NumColors; ++K)
	{
		OutData.ColorRanges[K] = FIntPoint(Offset, Cursor[K]);
		const int32 Size = Cursor[K];
		Cursor[K] = Offset;
		Offset += Size;
	}
	TArray<FUintVector4> Sorted;
	Sorted.SetNumUninitialized(OutData.Constraints.Num());
	for (int32 C = 0; C < OutData.Constraints.Num(); ++C) Sorted[Cursor[Color[C]]++] = OutData.Constraints[C];
	OutData.Constraints = MoveTemp(Sorted);

	// --- 包围盒素材：每钉组的钉住部分与可达半径；连不到钉点的粒子另记
	OutData.PinGroupRestBounds.Init(FBox3f(ForceInit), NumGroups);
	OutData.PinGroupReach.Init(0.0f, NumGroups);
	// 没有 tether 时拉伸约束不是硬上限（柔度 > 0 时布可以被拉长），可达半径按 1.5 倍测地距离保守估计。
	const float ReachScale = (Options.bBuildTethers && OutData.NumPinned > 0) ? TetherScale : 1.5f;
	for (int32 P = 0; P < NumParticles; ++P)
	{
		if (OutData.PinGroups[P] != CS_CLOTH_FREE_PARTICLE)
		{
			OutData.PinGroupRestBounds[OutData.PinGroups[P]] += SimPositions[P];
			continue;
		}
		if (Anchor[P] == INDEX_NONE)
		{
			OutData.UnanchoredRestBounds += SimPositions[P];
			continue;
		}
		const uint32 Group = OutData.PinGroups[Anchor[P]];
		OutData.PinGroupReach[Group] = FMath::Max(OutData.PinGroupReach[Group], Geodesic[P] * ReachScale);
	}

	// --- 锚点与场：每粒子取它焊接簇里第一个渲染顶点的绑定。钉住的粒子不挂锚点（它们已经是运动学的了）。
	if (Binding && Binding->HasAnchors())
	{
		// 每一块（一段条带）一个随机数，打包进 w = 1 + 它（> 0.5 仍表示有锚点）：收回段按它让一部分条带的绳更硬、收得更快。
		const bool bSources = Binding->AnchorSources.Num() == NumVertices;
		const bool bField = Binding->SwirlDirs.Num() == NumVertices;
		const bool bStrip = Binding->StripCoords.Num() == NumVertices;
		OutData.AnchorParams.SetNumUninitialized(NumParticles);
		OutData.FieldDirs.SetNumZeroed(NumParticles);
		OutData.AnchorSources.Init(FIntVector(INDEX_NONE), NumParticles);
		OutData.AnchorWeights.Init(FVector3f::ZeroVector, NumParticles);
		for (int32 P = 0; P < NumParticles; ++P)
		{
			const int32 Vertex = ParticleSource[P];
			const FVector4f& Params = Binding->AnchorParams[Vertex];
			const bool bAnchored = InvMass[P] > 0.0f;
			OutData.AnchorParams[P] = FVector4f(FMath::Clamp(Params.X, 0.0f, 1.0f), FMath::Clamp(Params.Y, 0.0f, 1.0f),
				Params.Z < 0.0f ? -1.0f : 1.0f, bAnchored ? 1.0f + CSCloth_PieceRandom(uint32(FindRoot(P))) : 0.0f);
			if (bAnchored) ++OutData.NumAnchored;
			if (bField) OutData.FieldDirs[P] = FVector4f(Binding->SwirlDirs[Vertex].GetSafeNormal(), 0.0f);
			if (bStrip) OutData.FieldDirs[P].W = Binding->StripCoords[Vertex];
			if (bSources)
			{
				OutData.AnchorSources[P] = Binding->AnchorSources[Vertex];
				OutData.AnchorWeights[P] = Binding->AnchorWeights[Vertex];
			}
		}

		// 剥落时块内的先后：每一块沿自己的长轴（相距最远的两点）从一端排到另一端，哪端先按块号哈希挑。三遍扫全部粒子：
		// 质心 → 离质心最远的 A → 离 A 最远的 B；坐标 = 在 AB 上的投影，按块里的最小 / 最大值归一化。
		{
			OutData.PeelCoords.Init(0.0f, NumParticles);
			TArray<int32> Root;
			Root.SetNumUninitialized(NumParticles);
			TMap<int32, int32> Slot;
			for (int32 P = 0; P < NumParticles; ++P)
			{
				Root[P] = OutData.AnchorParams[P].W > 0.5f ? FindRoot(P) : INDEX_NONE;
				if (Root[P] != INDEX_NONE && !Slot.Contains(Root[P])) Slot.Add(Root[P], Slot.Num());
			}
			const int32 NumPieces = Slot.Num();
			TArray<FVector> Centroid;
			TArray<int32> Count;
			TArray<FVector> EndA, EndB;
			TArray<double> Farthest;
			Centroid.Init(FVector::ZeroVector, NumPieces);
			Count.Init(0, NumPieces);
			for (int32 P = 0; P < NumParticles; ++P)
			{
				if (Root[P] == INDEX_NONE) continue;
				const int32 S = Slot[Root[P]];
				Centroid[S] += FVector(SimPositions[P]);
				++Count[S];
			}
			for (int32 S = 0; S < NumPieces; ++S) Centroid[S] /= double(FMath::Max(Count[S], 1));
			auto FarthestFrom = [&](const TArray<FVector>& From, TArray<FVector>& OutEnd)
			{
				OutEnd = From;
				Farthest.Init(-1.0, NumPieces);
				for (int32 P = 0; P < NumParticles; ++P)
				{
					if (Root[P] == INDEX_NONE) continue;
					const int32 S = Slot[Root[P]];
					const double D = FVector::DistSquared(FVector(SimPositions[P]), From[S]);
					if (D > Farthest[S]) { Farthest[S] = D; OutEnd[S] = FVector(SimPositions[P]); }
				}
			};
			FarthestFrom(Centroid, EndA);
			FarthestFrom(EndA, EndB);
			TArray<double> MinT, MaxT;
			MinT.Init(TNumericLimits<double>::Max(), NumPieces);
			MaxT.Init(TNumericLimits<double>::Lowest(), NumPieces);
			TArray<double> T;
			T.Init(0.0, NumParticles);
			for (int32 P = 0; P < NumParticles; ++P)
			{
				if (Root[P] == INDEX_NONE) continue;
				const int32 S = Slot[Root[P]];
				T[P] = FVector::DotProduct(FVector(SimPositions[P]) - EndA[S], EndB[S] - EndA[S]);
				MinT[S] = FMath::Min(MinT[S], T[P]);
				MaxT[S] = FMath::Max(MaxT[S], T[P]);
			}
			for (int32 P = 0; P < NumParticles; ++P)
			{
				if (Root[P] == INDEX_NONE) continue;
				const int32 S = Slot[Root[P]];
				const double Range = MaxT[S] - MinT[S];
				const float Coord = Range > 1e-6 ? float((T[P] - MinT[S]) / Range) : 0.0f;
				// 先松开哪一端：块号的另一个哈希（不和块随机数同一个值）。
				const bool bFlip = CSCloth_PieceRandom(uint32(Root[P]) ^ 0x5BD1E995u) < 0.5f;
				OutData.PeelCoords[P] = bFlip ? 1.0f - Coord : Coord;
			}
		}

		// 场绕竖轴的转向：每个粒子的 rest 场方向投到「绕质心竖轴的单位切向」上，按和的正负取（带状分块的旋流在身体上基本同向地绕着转）。
		if (bField)
		{
			FVector2D Centroid = FVector2D::ZeroVector;
			for (int32 P = 0; P < NumParticles; ++P) Centroid += FVector2D(SimPositions[P].X, SimPositions[P].Y);
			Centroid /= double(FMath::Max(NumParticles, 1));
			double Turn = 0.0;
			for (int32 P = 0; P < NumParticles; ++P)
			{
				const FVector2D Radial = FVector2D(SimPositions[P].X, SimPositions[P].Y) - Centroid;
				const double Len = Radial.Size();
				if (Len < 1e-3) continue;
				Turn += (double(OutData.FieldDirs[P].Y) * Radial.X - double(OutData.FieldDirs[P].X) * Radial.Y) / Len;   // dir · (Z × r̂)
			}
			OutData.VortexSense = Turn >= 0.0 ? 1.0f : -1.0f;
		}
	}

	return true;
}

void BuildGridSnapshot(const FVector2D& Size, const FIntPoint& Quads, const FTransform& Transform, bool bDoubleSided,
	FCSGpuMeshCPUData& OutSnapshot)
{
	OutSnapshot.Reset();
	const int32 QX = FMath::Max(Quads.X, 1);
	const int32 QY = FMath::Max(Quads.Y, 1);
	const int32 VertsX = QX + 1;
	const int32 VertsY = QY + 1;
	const int32 SideVertices = VertsX * VertsY;
	const int32 Sides = bDoubleSided ? 2 : 1;

	const FVector3f Normal = FVector3f(Transform.TransformVectorNoScale(FVector::UpVector).GetSafeNormal());
	const FVector3f Tangent = FVector3f(Transform.TransformVectorNoScale(FVector::ForwardVector).GetSafeNormal());

	OutSnapshot.Positions.Reserve(SideVertices * Sides);
	for (int32 Side = 0; Side < Sides; ++Side)
	{
		for (int32 Y = 0; Y < VertsY; ++Y)
		{
			for (int32 X = 0; X < VertsX; ++X)
			{
				const FVector Local(
					(double(X) / QX - 0.5) * Size.X,
					(double(Y) / QY - 0.5) * Size.Y,
					0.0);
				OutSnapshot.Positions.Add(FVector3f(Transform.TransformPosition(Local)));
				OutSnapshot.Normals.Add(Side == 0 ? Normal : -Normal);
				OutSnapshot.Tangents.Add(Tangent);
				// 背面法线反了而 UV 没变：副切线（沿 V 的方向）在世界里不动，sign 就得跟着翻，法线贴图才不反。
				OutSnapshot.BinormalSigns.Add(Side == 0 ? 1.0f : -1.0f);
				OutSnapshot.TexCoords().Add(FVector2f(float(X) / QX, float(Y) / QY));
				OutSnapshot.Colors.Add(FVector4f(1.0f, 1.0f, 1.0f, 1.0f));
			}
		}
	}

	// 引擎绕序：正面 = cross(C−A, B−A) 朝法线（与 CSGroundActor 的地面网格同一口径）。
	// 背面用同一批角点、反过来的绕序。
	OutSnapshot.Indices.Reserve(QX * QY * 6 * Sides);
	for (int32 Side = 0; Side < Sides; ++Side)
	{
		const uint32 Base = uint32(Side * SideVertices);
		for (int32 Y = 0; Y < QY; ++Y)
		{
			for (int32 X = 0; X < QX; ++X)
			{
				const uint32 V00 = Base + uint32(Y * VertsX + X);
				const uint32 V10 = V00 + 1;
				const uint32 V01 = V00 + uint32(VertsX);
				const uint32 V11 = V01 + 1;
				if (Side == 0) OutSnapshot.Indices.Append({ V00, V01, V10, V10, V01, V11 });
				else           OutSnapshot.Indices.Append({ V00, V10, V01, V10, V11, V01 });
			}
		}
	}
	OutSnapshot.TriangleMaterialSlots.Init(0, OutSnapshot.Indices.Num() / 3);
	OutSnapshot.SourceSpace = FCSGpuMeshCPUData::ESpace::World;
	OutSnapshot.AttrLayout = FCSGpuMeshCPUData::EAttrLayout::PerVertex;
}
}
