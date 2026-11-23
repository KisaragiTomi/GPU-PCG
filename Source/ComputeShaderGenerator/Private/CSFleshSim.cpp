#include "CSFleshSim.h"

#include "CSFleshLayout.ush"   // CS_FLESH_*（与 CSFleshSim.usf 同一份）

#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"

DEFINE_LOG_CATEGORY(LogCSFlesh);

// -----------------------------------------------------------------------------
// setup 的 CPU 半程（Docs/GpuFleshSim_Survey.md「Pass 序」的 setup 段）
// -----------------------------------------------------------------------------

namespace
{
// Unity/jumbo 构建共享 TU：file-local 名字一律带 CSFlesh_ 前缀。

/** 6 倍有向体积 = det[b − a, c − a, d − a]。 */
double CSFlesh_Volume6(const FVector3d& A, const FVector3d& B, const FVector3d& C, const FVector3d& D)
{
	return FVector3d::DotProduct(B - A, FVector3d::CrossProduct(C - A, D - A));
}

double CSFlesh_Volume6(TConstArrayView<FVector3f> Positions, const FIntVector4& Tet)
{
	return CSFlesh_Volume6(FVector3d(Positions[Tet.X]), FVector3d(Positions[Tet.Y]), FVector3d(Positions[Tet.Z]), FVector3d(Positions[Tet.W]));
}

FVector3d CSFlesh_P3d(const FVector4f& V)
{
	return FVector3d(V.X, V.Y, V.Z);
}

FVector3d CSFlesh_ClampedExtent(const FCSFleshBodySpec& Spec)
{
	return FVector3d(Spec.Extent).ComponentMax(FVector3d(0.1));
}

/** 局部空间的有向距离（负 = 在里面）。椭球用 IQ 的一阶近似，零等值面是精确的。 */
double CSFlesh_ShapeSdf(const FCSFleshBodySpec& Spec, const FVector3d& P)
{
	const FVector3d E = CSFlesh_ClampedExtent(Spec);
	switch (Spec.Shape)
	{
	case ECSFleshShape::Box:
	{
		const FVector3d Q = P.GetAbs() - E;
		const FVector3d Outside(FMath::Max(Q.X, 0.0), FMath::Max(Q.Y, 0.0), FMath::Max(Q.Z, 0.0));
		return Outside.Length() + FMath::Min(FMath::Max3(Q.X, Q.Y, Q.Z), 0.0);
	}
	case ECSFleshShape::Sphere:
		return P.Length() - E.X;
	case ECSFleshShape::Ellipsoid:
	{
		const double K0 = FVector3d(P.X / E.X, P.Y / E.Y, P.Z / E.Z).Length();
		const double K1 = FVector3d(P.X / (E.X * E.X), P.Y / (E.Y * E.Y), P.Z / (E.Z * E.Z)).Length();
		if (K1 < 1e-12) return -FMath::Min3(E.X, E.Y, E.Z);
		return K0 * (K0 - 1.0) / K1;
	}
	case ECSFleshShape::Capsule:
	{
		const double HalfLength = FMath::Max(double(Spec.Extent.Z), 0.0);
		FVector3d Q = P;
		Q.Z -= FMath::Clamp(Q.Z, -HalfLength, HalfLength);
		return Q.Length() - E.X;
	}
	}
	return 0.0;
}

FVector3d CSFlesh_ShapeHalfBounds(const FCSFleshBodySpec& Spec)
{
	const FVector3d E = CSFlesh_ClampedExtent(Spec);
	switch (Spec.Shape)
	{
	case ECSFleshShape::Sphere:
		return FVector3d(E.X);
	case ECSFleshShape::Capsule:
		return FVector3d(E.X, E.X, FMath::Max(double(Spec.Extent.Z), 0.0) + E.X);
	default:
		return E;
	}
}

/** 有向距离场（负 = 在里面）与它的数值梯度步长（按场的分辨率给：解析形状取很小，体素场取半个体素）。 */
struct FCSFleshSdf
{
	TFunction<double(const FVector3d&)> Eval;
	double GradientStep = 1e-3;
};

FCSFleshSdf CSFlesh_ShapeSdfFunction(const FCSFleshBodySpec& Spec)
{
	FCSFleshSdf Sdf;
	Sdf.Eval = [Spec](const FVector3d& P) { return CSFlesh_ShapeSdf(Spec, P); };
	Sdf.GradientStep = 1e-4 * FMath::Max(CSFlesh_ShapeHalfBounds(Spec).GetMax(), 1.0);
	return Sdf;
}

/** 沿梯度把点投到零等值面上（数值梯度，几步牛顿）。 */
FVector3d CSFlesh_ProjectToShape(const FCSFleshSdf& Sdf, FVector3d P)
{
	const double Step = Sdf.GradientStep;
	for (int32 It = 0; It < 4; ++It)
	{
		const double D = Sdf.Eval(P);
		const FVector3d G(
			Sdf.Eval(P + FVector3d(Step, 0, 0)) - Sdf.Eval(P - FVector3d(Step, 0, 0)),
			Sdf.Eval(P + FVector3d(0, Step, 0)) - Sdf.Eval(P - FVector3d(0, Step, 0)),
			Sdf.Eval(P + FVector3d(0, 0, Step)) - Sdf.Eval(P - FVector3d(0, 0, Step)));
		const FVector3d Gradient = G / (2.0 * Step);
		const double LenSq = Gradient.SquaredLength();
		if (LenSq < 1e-12) break;
		P -= Gradient * (D / LenSq);
		if (FMath::Abs(D) < 1e-5) break;
	}
	return P;
}

/**
 * 删掉投影压出来的表面薄片：四个顶点全在表面上、体积不到格四面体 Threshold 倍的四面体，再删掉因此没有四面体挂着的顶点。
 * 格角上的四面体四个顶点全被投到体表上时会被压成薄片（投影只保证 ≥ 格四面体的一成）。薄片几乎没有体积、也撑不住形状：
 * 手指一按、摩擦把表面点拖着走就翻过去，翻了还会卡住回不来 —— Human.Grab 里翻转的四面体全是这种（rest 体积是格四面体的
 * 0.10–0.18、四个顶点都在表面上），关掉胶囊摩擦就几乎不翻（2026-11-12）。删掉它们只露出底下的面，体积少得可以忽略。
 * 返回删掉的四面体数。
 */
int32 CSFlesh_RemoveSurfaceSlivers(FCSFleshTetMesh& Mesh, double LatticeTetVolume, double Threshold)
{
	TArray<FIntVector3> Surface;
	CSFleshSetup::ExtractSurface(Mesh.Tets, Surface);
	TBitArray<> bBoundary(false, Mesh.Positions.Num());
	for (const FIntVector3& Tri : Surface)
	{
		bBoundary[Tri.X] = true;
		bBoundary[Tri.Y] = true;
		bBoundary[Tri.Z] = true;
	}
	TArray<FIntVector4> Kept;
	Kept.Reserve(Mesh.Tets.Num());
	const double MinVolume6 = 6.0 * Threshold * LatticeTetVolume;
	for (const FIntVector4& Tet : Mesh.Tets)
	{
		const bool bAllBoundary = bBoundary[Tet.X] && bBoundary[Tet.Y] && bBoundary[Tet.Z] && bBoundary[Tet.W];
		if (bAllBoundary && CSFlesh_Volume6(Mesh.Positions, Tet) < MinVolume6) continue;
		Kept.Add(Tet);
	}
	const int32 Removed = Mesh.Tets.Num() - Kept.Num();
	if (Removed == 0) return 0;

	TArray<int32> Remap;
	Remap.Init(INDEX_NONE, Mesh.Positions.Num());
	for (const FIntVector4& Tet : Kept)
	{
		Remap[Tet.X] = 0;
		Remap[Tet.Y] = 0;
		Remap[Tet.Z] = 0;
		Remap[Tet.W] = 0;
	}
	TArray<FVector3f> Positions;
	Positions.Reserve(Mesh.Positions.Num());
	for (int32 V = 0; V < Mesh.Positions.Num(); ++V)
	{
		if (Remap[V] == INDEX_NONE) continue;
		Remap[V] = Positions.Num();
		Positions.Add(Mesh.Positions[V]);
	}
	for (FIntVector4& Tet : Kept) Tet = FIntVector4(Remap[Tet.X], Remap[Tet.Y], Remap[Tet.Z], Remap[Tet.W]);
	Mesh.Positions = MoveTemp(Positions);
	Mesh.Tets = MoveTemp(Kept);
	return Removed;
}

/**
 * 把台阶状的表面点投到形状的零等值面上。逐点试「全投 / 半投 / 四分之一投」，相邻四面体的体积都不低于
 * 格四面体体积的一成才接受；扫几遍，先被挡住的点等邻居挪开以后还有机会。内部点不动。
 */
void CSFlesh_SnapSurface(const FCSFleshSdf& Spec, const FVector3d& Spacing, FCSFleshTetMesh& Mesh)
{
	TArray<FIntVector3> Surface;
	CSFleshSetup::ExtractSurface(Mesh.Tets, Surface);

	TArray<int32> SurfaceVertices;
	{
		TBitArray<> bOnSurface(false, Mesh.Positions.Num());
		for (const FIntVector3& Tri : Surface)
		{
			bOnSurface[Tri.X] = true;
			bOnSurface[Tri.Y] = true;
			bOnSurface[Tri.Z] = true;
		}
		for (TConstSetBitIterator<> It(bOnSurface); It; ++It) SurfaceVertices.Add(It.GetIndex());
	}

	TArray<TArray<int32>> VertexTets;
	VertexTets.SetNum(Mesh.Positions.Num());
	for (int32 T = 0; T < Mesh.Tets.Num(); ++T)
	{
		const FIntVector4& Tet = Mesh.Tets[T];
		VertexTets[Tet.X].Add(T);
		VertexTets[Tet.Y].Add(T);
		VertexTets[Tet.Z].Add(T);
		VertexTets[Tet.W].Add(T);
	}

	// 邻接：表面点 → 表面邻居（切向松弛用），内部点 → 四面体邻居（让位用）
	TBitArray<> bSurface(false, Mesh.Positions.Num());
	for (const int32 V : SurfaceVertices) bSurface[V] = true;
	TArray<TArray<int32>> SurfaceNeighbors;
	TArray<TArray<int32>> TetNeighbors;
	SurfaceNeighbors.SetNum(Mesh.Positions.Num());
	TetNeighbors.SetNum(Mesh.Positions.Num());
	for (const FIntVector3& Tri : Surface)
	{
		const int32 C[3] = { Tri.X, Tri.Y, Tri.Z };
		for (int32 K = 0; K < 3; ++K)
		{
			SurfaceNeighbors[C[K]].AddUnique(C[(K + 1) % 3]);
			SurfaceNeighbors[C[K]].AddUnique(C[(K + 2) % 3]);
		}
	}
	for (const FIntVector4& Tet : Mesh.Tets)
	{
		const int32 C[4] = { Tet.X, Tet.Y, Tet.Z, Tet.W };
		for (int32 A = 0; A < 4; ++A)
		{
			for (int32 B = 0; B < 4; ++B)
			{
				if (A != B) TetNeighbors[C[A]].AddUnique(C[B]);
			}
		}
	}

	// 格四面体的 6 倍体积 = 一格的体积；任何一步都不许把相邻四面体压到它的一成以下
	const double MinVolume6 = 0.1 * Spacing.X * Spacing.Y * Spacing.Z;
	auto TryMove = [&](int32 V, const FVector3d& Target)
	{
		static const double Fractions[] = { 1.0, 0.5, 0.25 };
		const FVector3d Current(Mesh.Positions[V]);
		if (FVector3d::DistSquared(Current, Target) < 1e-10) return;
		for (const double Fraction : Fractions)
		{
			const FVector3f Saved = Mesh.Positions[V];
			Mesh.Positions[V] = FVector3f(Current + (Target - Current) * Fraction);
			bool bAccept = true;
			for (const int32 T : VertexTets[V])
			{
				if (CSFlesh_Volume6(Mesh.Positions, Mesh.Tets[T]) < MinVolume6)
				{
					bAccept = false;
					break;
				}
			}
			if (bAccept) return;
			Mesh.Positions[V] = Saved;
		}
	};
	auto Mean = [&Mesh](const TArray<int32>& Neighbors, const FVector3d& Fallback)
	{
		if (Neighbors.IsEmpty()) return Fallback;
		FVector3d Sum = FVector3d::ZeroVector;
		for (const int32 N : Neighbors) Sum += FVector3d(Mesh.Positions[N]);
		return Sum / double(Neighbors.Num());
	};

	// 先直接投；之后每遍：表面点向表面邻居的平均位置挪半步再投回隐式面（台阶的棱角处投出来的尖刺、凹坑被抹平），
	// 内部点向四面体邻居的平均位置挪半步（给卡住的表面点让位）。只有守住体积下限的那一步才接受。
	// （只投一次时被体积下限挡住的点停在半路，球面上一圈小尖刺和 X 形折痕，2026-11-12 出图看到的。）
	for (const int32 V : SurfaceVertices) TryMove(V, CSFlesh_ProjectToShape(Spec, FVector3d(Mesh.Positions[V])));
	for (int32 Pass = 0; Pass < 8; ++Pass)
	{
		for (const int32 V : SurfaceVertices)
		{
			const FVector3d Current(Mesh.Positions[V]);
			const FVector3d Relaxed = 0.5 * (Current + Mean(SurfaceNeighbors[V], Current));
			TryMove(V, CSFlesh_ProjectToShape(Spec, Relaxed));
		}
		for (int32 V = 0; V < Mesh.Positions.Num(); ++V)
		{
			if (bSurface[V]) continue;
			const FVector3d Current(Mesh.Positions[V]);
			TryMove(V, 0.5 * (Current + Mean(TetNeighbors[V], Current)));
		}
	}
	// 最后再投一遍：松弛完以后表面点都离面不远，能投满的投满
	for (const int32 V : SurfaceVertices) TryMove(V, CSFlesh_ProjectToShape(Spec, FVector3d(Mesh.Positions[V])));
}

// --- 标签体素体（Scripts/bp3d_voxelize_body.py 的输出）--------------------------------------

/** 标签：0 = 体外，1 = 软组织，2 = 肌肉，3 = 骨，4 = 器官。Sdf 是体素中心到体表的有向距离（cm，负 = 体内）。 */
struct FCSFleshLabelVolume
{
	FIntVector Dims = FIntVector::ZeroValue;
	FVector3d Origin = FVector3d::ZeroVector;
	double Voxel = 0.5;
	TArray<uint8> Labels;
	TArray<float> Sdf;

	int64 Index(int32 X, int32 Y, int32 Z) const { return (int64(Z) * Dims.Y + Y) * Dims.X + X; }

	uint8 LabelAt(const FVector3d& P) const
	{
		const FVector3d G = (P - Origin) / Voxel;
		const int32 X = FMath::FloorToInt32(G.X);
		const int32 Y = FMath::FloorToInt32(G.Y);
		const int32 Z = FMath::FloorToInt32(G.Z);
		if (X < 0 || Y < 0 || Z < 0 || X >= Dims.X || Y >= Dims.Y || Z >= Dims.Z) return 0;
		return Labels[Index(X, Y, Z)];
	}

	/** 体素中心之间三线性插值；网格外再加上到网格的距离。 */
	double SdfAt(const FVector3d& P) const
	{
		const FVector3d G = (P - Origin) / Voxel - FVector3d(0.5);
		const FVector3d Clamped(FMath::Clamp(G.X, 0.0, double(Dims.X - 1)), FMath::Clamp(G.Y, 0.0, double(Dims.Y - 1)),
			FMath::Clamp(G.Z, 0.0, double(Dims.Z - 1)));
		const double Outside = FVector3d::Dist(G, Clamped) * Voxel;
		const int32 X0 = FMath::Min(FMath::FloorToInt32(Clamped.X), Dims.X - 2);
		const int32 Y0 = FMath::Min(FMath::FloorToInt32(Clamped.Y), Dims.Y - 2);
		const int32 Z0 = FMath::Min(FMath::FloorToInt32(Clamped.Z), Dims.Z - 2);
		const double FX = Clamped.X - X0;
		const double FY = Clamped.Y - Y0;
		const double FZ = Clamped.Z - Z0;
		auto S = [this](int32 X, int32 Y, int32 Z) { return double(Sdf[Index(X, Y, Z)]); };
		const double C00 = FMath::Lerp(S(X0, Y0, Z0), S(X0 + 1, Y0, Z0), FX);
		const double C10 = FMath::Lerp(S(X0, Y0 + 1, Z0), S(X0 + 1, Y0 + 1, Z0), FX);
		const double C01 = FMath::Lerp(S(X0, Y0, Z0 + 1), S(X0 + 1, Y0, Z0 + 1), FX);
		const double C11 = FMath::Lerp(S(X0, Y0 + 1, Z0 + 1), S(X0 + 1, Y0 + 1, Z0 + 1), FX);
		return FMath::Lerp(FMath::Lerp(C00, C10, FY), FMath::Lerp(C01, C11, FY), FZ) + Outside;
	}

	FBox3d Bounds() const { return FBox3d(Origin, Origin + FVector3d(Dims.X, Dims.Y, Dims.Z) * Voxel); }
};

/** 一维平方距离变换（Felzenszwalb & Huttenlocher）：D[q] = min_p (q − p)² + F[p]。 */
void CSFlesh_Edt1D(const double* F, int32 N, double* D, int32* V, double* Z)
{
	int32 K = 0;
	V[0] = 0;
	Z[0] = -1e30;
	Z[1] = 1e30;
	for (int32 Q = 1; Q < N; ++Q)
	{
		double S = ((F[Q] + double(Q) * Q) - (F[V[K]] + double(V[K]) * V[K])) / (2.0 * Q - 2.0 * V[K]);
		while (S <= Z[K] && K > 0)
		{
			--K;
			S = ((F[Q] + double(Q) * Q) - (F[V[K]] + double(V[K]) * V[K])) / (2.0 * Q - 2.0 * V[K]);
		}
		if (S <= Z[K])
		{
			// K = 0 且新抛物线完全压住旧的：直接替换
			V[0] = Q;
			Z[0] = -1e30;
			Z[1] = 1e30;
			continue;
		}
		++K;
		V[K] = Q;
		Z[K] = S;
		Z[K + 1] = 1e30;
	}
	K = 0;
	for (int32 Q = 0; Q < N; ++Q)
	{
		while (Z[K + 1] < Q) ++K;
		D[Q] = double(Q - V[K]) * (Q - V[K]) + F[V[K]];
	}
}

/** 三维平方距离变换：bFeature 为真的体素距离 0，其余是到最近 feature 体素中心的平方距离（体素单位）。 */
void CSFlesh_Edt3D(const FIntVector& Dims, TFunctionRef<bool(int64)> bFeature, TArray<double>& OutSquared)
{
	const int64 Count = int64(Dims.X) * Dims.Y * Dims.Z;
	OutSquared.SetNumUninitialized(Count);
	for (int64 I = 0; I < Count; ++I) OutSquared[I] = bFeature(I) ? 0.0 : 1e20;
	const int32 MaxN = FMath::Max3(Dims.X, Dims.Y, Dims.Z);
	TArray<double> F, D, Z;
	TArray<int32> V;
	F.SetNumUninitialized(MaxN);
	D.SetNumUninitialized(MaxN);
	Z.SetNumUninitialized(MaxN + 1);
	V.SetNumUninitialized(MaxN);
	auto Pass = [&](int32 N, int64 Stride, TFunctionRef<int64(int32, int32)> Base, int32 LinesA, int32 LinesB)
	{
		for (int32 A = 0; A < LinesA; ++A)
		{
			for (int32 B = 0; B < LinesB; ++B)
			{
				const int64 Start = Base(A, B);
				for (int32 Q = 0; Q < N; ++Q) F[Q] = OutSquared[Start + Q * Stride];
				CSFlesh_Edt1D(F.GetData(), N, D.GetData(), V.GetData(), Z.GetData());
				for (int32 Q = 0; Q < N; ++Q) OutSquared[Start + Q * Stride] = D[Q];
			}
		}
	};
	const int64 SX = 1;
	const int64 SY = Dims.X;
	const int64 SZ = int64(Dims.X) * Dims.Y;
	Pass(Dims.X, SX, [&](int32 Y, int32 Z) { return Y * SY + Z * SZ; }, Dims.Y, Dims.Z);
	Pass(Dims.Y, SY, [&](int32 X, int32 Z) { return X * SX + Z * SZ; }, Dims.X, Dims.Z);
	Pass(Dims.Z, SZ, [&](int32 X, int32 Y) { return X * SX + Y * SY; }, Dims.X, Dims.Y);
}

bool CSFlesh_LoadLabelVolume(const FString& Path, FCSFleshLabelVolume& Out)
{
	TArray<uint8> Bytes;
	if (!FFileHelper::LoadFileToArray(Bytes, *Path) || Bytes.Num() < 36 || FMemory::Memcmp(Bytes.GetData(), "CSFV", 4) != 0) return false;
	int32 Header[4];
	float Frame[4];
	FMemory::Memcpy(Header, Bytes.GetData() + 4, sizeof(Header));
	FMemory::Memcpy(Frame, Bytes.GetData() + 20, sizeof(Frame));
	if (Header[0] != 1 || Header[1] <= 1 || Header[2] <= 1 || Header[3] <= 1) return false;
	const int64 Count = int64(Header[1]) * Header[2] * Header[3];
	if (Bytes.Num() < 36 + Count) return false;
	Out.Dims = FIntVector(Header[1], Header[2], Header[3]);
	Out.Origin = FVector3d(Frame[0], Frame[1], Frame[2]);
	Out.Voxel = Frame[3];
	Out.Labels.SetNumUninitialized(Count);
	FMemory::Memcpy(Out.Labels.GetData(), Bytes.GetData() + 36, Count);

	// 体表的有向距离：体内体素到最近体外体素、体外体素到最近体内体素，各减半个体素（界面在两个体素中心之间）
	TArray<double> ToOutside;
	TArray<double> ToInside;
	CSFlesh_Edt3D(Out.Dims, [&Out](int64 I) { return Out.Labels[I] == 0; }, ToOutside);
	CSFlesh_Edt3D(Out.Dims, [&Out](int64 I) { return Out.Labels[I] != 0; }, ToInside);
	Out.Sdf.SetNumUninitialized(Count);
	for (int64 I = 0; I < Count; ++I)
	{
		Out.Sdf[I] = Out.Labels[I] != 0
			? float(-(FMath::Sqrt(ToOutside[I]) - 0.5) * Out.Voxel)
			: float((FMath::Sqrt(ToInside[I]) - 0.5) * Out.Voxel);
	}
	return true;
}

/** 同一个文件只读、只算一次距离场（几百万体素，EDT 要一两秒）。 */
TSharedPtr<const FCSFleshLabelVolume> CSFlesh_GetLabelVolume(const FString& Path)
{
	static FCriticalSection Lock;
	static TMap<FString, TSharedPtr<const FCSFleshLabelVolume>> Cache;
	FScopeLock Scope(&Lock);
	if (const TSharedPtr<const FCSFleshLabelVolume>* Found = Cache.Find(Path)) return *Found;
	TSharedPtr<FCSFleshLabelVolume> Volume = MakeShared<FCSFleshLabelVolume>();
	if (!CSFlesh_LoadLabelVolume(Path, *Volume)) return nullptr;
	Cache.Add(Path, Volume);
	return Volume;
}

/** 渲染皮肤（bp3d_voxelize_body.py 的 export_outer_skin）：b"CSFM"、版本、顶点数、三角数、float32 位置（cm）、uint32 三角。 */
bool CSFlesh_LoadSkinMesh(const FString& Path, TArray<FVector3f>& OutPositions, TArray<FIntVector3>& OutTriangles)
{
	TArray<uint8> Bytes;
	if (!FFileHelper::LoadFileToArray(Bytes, *Path) || Bytes.Num() < 16 || FMemory::Memcmp(Bytes.GetData(), "CSFM", 4) != 0) return false;
	int32 Header[3];
	FMemory::Memcpy(Header, Bytes.GetData() + 4, sizeof(Header));
	if (Header[0] != 1 || Header[1] <= 0 || Header[2] <= 0) return false;
	const int64 Need = 16 + int64(Header[1]) * 12 + int64(Header[2]) * 12;
	if (Bytes.Num() < Need) return false;
	OutPositions.SetNumUninitialized(Header[1]);
	FMemory::Memcpy(OutPositions.GetData(), Bytes.GetData() + 16, int64(Header[1]) * 12);
	TArray<uint32> Indices;
	Indices.SetNumUninitialized(Header[2] * 3);
	FMemory::Memcpy(Indices.GetData(), Bytes.GetData() + 16 + int64(Header[1]) * 12, int64(Header[2]) * 12);
	OutTriangles.SetNumUninitialized(Header[2]);
	for (int32 T = 0; T < Header[2]; ++T)
	{
		if (Indices[T * 3] >= uint32(Header[1]) || Indices[T * 3 + 1] >= uint32(Header[1]) || Indices[T * 3 + 2] >= uint32(Header[1])) return false;
		OutTriangles[T] = FIntVector3(Indices[T * 3], Indices[T * 3 + 1], Indices[T * 3 + 2]);
	}
	return true;
}

/** 规则格的 Kuhn 六分：Inside(格心) 为真的格各出 6 个四面体，相邻格的剖分天然协调。 */
void CSFlesh_BuildLattice(const FIntVector& Dims, const FVector3d& Origin, const FVector3d& Spacing,
	TFunctionRef<bool(const FVector3d&)> Inside, FCSFleshTetMesh& Out)
{
	const FIntVector NodeDims = Dims + FIntVector(1);
	TArray<int32> NodeIndex;
	NodeIndex.Init(INDEX_NONE, NodeDims.X * NodeDims.Y * NodeDims.Z);
	auto Node = [&](const FIntVector& C) -> int32
	{
		int32& Index = NodeIndex[(C.Z * NodeDims.Y + C.Y) * NodeDims.X + C.X];
		if (Index == INDEX_NONE) Index = Out.Positions.Add(FVector3f(Origin + FVector3d(C.X, C.Y, C.Z) * Spacing));
		return Index;
	};
	static const int32 Perms[6][3] = { { 0, 1, 2 }, { 0, 2, 1 }, { 1, 0, 2 }, { 1, 2, 0 }, { 2, 0, 1 }, { 2, 1, 0 } };
	for (int32 Z = 0; Z < Dims.Z; ++Z)
	{
		for (int32 Y = 0; Y < Dims.Y; ++Y)
		{
			for (int32 X = 0; X < Dims.X; ++X)
			{
				if (!Inside(Origin + (FVector3d(X, Y, Z) + FVector3d(0.5)) * Spacing)) continue;
				const FIntVector C(X, Y, Z);
				for (const int32 (&Perm)[3] : Perms)
				{
					FIntVector P1 = C;
					P1[Perm[0]] += 1;
					FIntVector P2 = P1;
					P2[Perm[1]] += 1;
					FIntVector4 Tet(Node(C), Node(P1), Node(P2), Node(C + FIntVector(1)));
					if (CSFlesh_Volume6(Out.Positions, Tet) < 0.0) Swap(Tet.Z, Tet.W);
					Out.Tets.Add(Tet);
				}
			}
		}
	}
}

/** 点在四面体里的重心坐标（Dm⁻¹ 的三行 + x0）：返回 (b0, b1, b2, b3)。 */
FVector4d CSFlesh_TetBarycentric(const FVector4f Rows[3], const FVector3d& X0, const FVector3d& P)
{
	const FVector3d D = P - X0;
	const double B1 = Rows[0].X * D.X + Rows[0].Y * D.Y + Rows[0].Z * D.Z;
	const double B2 = Rows[1].X * D.X + Rows[1].Y * D.Y + Rows[1].Z * D.Z;
	const double B3 = Rows[2].X * D.X + Rows[2].Y * D.Y + Rows[2].Z * D.Z;
	return FVector4d(1.0 - B1 - B2 - B3, B1, B2, B3);
}

/** 双精度 3×3 求逆（列 = 两行的叉积 / 行列式）。 */
bool CSFlesh_Invert3x3(const FVector3d Rows[3], FVector3d OutRows[3])
{
	const FVector3d C0 = FVector3d::CrossProduct(Rows[1], Rows[2]);
	const FVector3d C1 = FVector3d::CrossProduct(Rows[2], Rows[0]);
	const FVector3d C2 = FVector3d::CrossProduct(Rows[0], Rows[1]);
	const double Det = FVector3d::DotProduct(Rows[0], C0);
	if (FMath::Abs(Det) < 1e-18) return false;
	// 逆矩阵的列是 C0、C1、C2（÷ Det），所以第 r 行 = (C0[r], C1[r], C2[r]) / Det
	for (int32 R = 0; R < 3; ++R) OutRows[R] = FVector3d(C0[R], C1[R], C2[R]) / Det;
	return true;
}

// --- 与 SolveCS 同一套 float 运算的 3×3（CPU 参考步进用）------------------------------

struct FCSFleshMat3
{
	FVector3f R[3] = { FVector3f::ZeroVector, FVector3f::ZeroVector, FVector3f::ZeroVector };

	static FCSFleshMat3 Identity(float S = 1.0f)
	{
		FCSFleshMat3 M;
		M.R[0] = FVector3f(S, 0, 0);
		M.R[1] = FVector3f(0, S, 0);
		M.R[2] = FVector3f(0, 0, S);
		return M;
	}
	static FCSFleshMat3 Outer(const FVector3f& A, const FVector3f& B)
	{
		FCSFleshMat3 M;
		M.R[0] = B * A.X;
		M.R[1] = B * A.Y;
		M.R[2] = B * A.Z;
		return M;
	}
	FCSFleshMat3& operator+=(const FCSFleshMat3& O)
	{
		R[0] += O.R[0];
		R[1] += O.R[1];
		R[2] += O.R[2];
		return *this;
	}
	FCSFleshMat3 operator*(float S) const
	{
		FCSFleshMat3 M;
		M.R[0] = R[0] * S;
		M.R[1] = R[1] * S;
		M.R[2] = R[2] * S;
		return M;
	}
	FVector3f operator*(const FVector3f& V) const
	{
		return FVector3f(FVector3f::DotProduct(R[0], V), FVector3f::DotProduct(R[1], V), FVector3f::DotProduct(R[2], V));
	}
};

bool CSFlesh_Solve3x3(const FCSFleshMat3& H, const FVector3f& B, FVector3f& OutX)
{
	const FVector3f C0 = FVector3f::CrossProduct(H.R[1], H.R[2]);
	const FVector3f C1 = FVector3f::CrossProduct(H.R[2], H.R[0]);
	const FVector3f C2 = FVector3f::CrossProduct(H.R[0], H.R[1]);
	const float Det = FVector3f::DotProduct(H.R[0], C0);
	const float Scale = FMath::Abs(H.R[0].X) + FMath::Abs(H.R[1].Y) + FMath::Abs(H.R[2].Z);
	OutX = FVector3f::ZeroVector;
	if (!(FMath::Abs(Det) > 1e-12f * Scale * Scale * Scale)) return false;
	OutX = (C0 * B.X + C1 * B.Y + C2 * B.Z) / Det;
	return !OutX.ContainsNaN() && OutX.GetAbsMax() < 1e30f;
}

float CSFlesh_FrictionScale(float Mu, float NormalForce, float Slip, float Eps)
{
	if (!(Mu > 0.0f) || !(NormalForce > 0.0f)) return 0.0f;
	Eps = FMath::Max(Eps, 1e-6f);
	if (Slip > Eps) return Mu * NormalForce / Slip;
	return Mu * NormalForce * (2.0f / Eps - Slip / (Eps * Eps));
}

/** 线段 PQ 与三角 ABC 相交（Möller–Trumbore，含端点；共面不算）。 */
bool CSFlesh_SegmentHitsTriangle(const FVector3d& P, const FVector3d& Q, const FVector3d& A, const FVector3d& B, const FVector3d& C)
{
	const FVector3d Dir = Q - P;
	const FVector3d E1 = B - A;
	const FVector3d E2 = C - A;
	const FVector3d PVec = FVector3d::CrossProduct(Dir, E2);
	const double Det = FVector3d::DotProduct(E1, PVec);
	if (FMath::Abs(Det) < 1e-14) return false;
	const double InvDet = 1.0 / Det;
	const FVector3d TVec = P - A;
	const double U = FVector3d::DotProduct(TVec, PVec) * InvDet;
	if (U < 0.0 || U > 1.0) return false;
	const FVector3d QVec = FVector3d::CrossProduct(TVec, E1);
	const double V = FVector3d::DotProduct(Dir, QVec) * InvDet;
	if (V < 0.0 || U + V > 1.0) return false;
	const double T = FVector3d::DotProduct(E2, QVec) * InvDet;
	return T >= 0.0 && T <= 1.0;
}

bool CSFlesh_TrianglesIntersect(const FVector3d T1[3], const FVector3d T2[3])
{
	for (int32 E = 0; E < 3; ++E)
	{
		if (CSFlesh_SegmentHitsTriangle(T1[E], T1[(E + 1) % 3], T2[0], T2[1], T2[2])) return true;
		if (CSFlesh_SegmentHitsTriangle(T2[E], T2[(E + 1) % 3], T1[0], T1[1], T1[2])) return true;
	}
	return false;
}
}

// -----------------------------------------------------------------------------

int64 FCSFleshSetupData::GetGpuBytes() const
{
	const int64 N = NumParticles;
	const int64 T = Tets.Num();
	const int64 S = SurfVerts.Num();
	const int64 F = SurfTris.Num();
	const int64 R = NumRenderVertices;
	int64 Bytes = 0;
	Bytes += N * 16 * 7;                                   // 位置、x_t、惯性目标、速度、检测位置、快照、rest
	Bytes += N * 4 * 4;                                    // 最近距离、表面槽、肉体号、区域
	Bytes += T * (16 + 48);                                // 四面体 + Dm⁻¹
	Bytes += (N + 1) * 4 + T * 4 * 4;                      // 顶点 → 四面体
	Bytes += S * (8 + 4 + 4 * CS_FLESH_MAX_VT) + (S + 1) * 4 + F * 3 * 4;
	Bytes += F * (16 + 4 + 4 * CS_FLESH_MAX_TV);
	Bytes += int64(FMath::RoundUpToPowerOfTwo(uint32(FMath::Max<int64>(F * 4, 4096)))) * 4 * (1 + CS_FLESH_BUCKET_SLOTS);
	Bytes += R * (16 + 16 + 12 + 16 + 16 + 8) + RenderTriangles.Num() * 4;
	return Bytes;
}

namespace CSFleshSetup
{
void LameParameters(float YoungsModulusKPa, float PoissonRatio, float& OutMu, float& OutLambda)
{
	// Pa → kg/(cm·s²)：1 Pa = 1 kg/(m·s²) = 0.01 kg/(cm·s²)
	const double E = double(FMath::Max(YoungsModulusKPa, 1e-3f)) * 1000.0 * 0.01;
	const double Nu = FMath::Clamp(double(PoissonRatio), 0.0, 0.495);
	OutMu = float(E / (2.0 * (1.0 + Nu)));
	OutLambda = float(E * Nu / ((1.0 + Nu) * (1.0 - 2.0 * Nu)));
}

FVector4f MaterialRow(const FCSFleshBodySpec& Spec)
{
	float Mu = 0.0f;
	float Lambda = 0.0f;
	LameParameters(Spec.YoungsModulusKPa, Spec.PoissonRatio, Mu, Lambda);
	return FVector4f(Mu, Lambda, FMath::Max(Spec.Damping, 0.0f), 0.0f);
}

void AppendMaterialRows(const FCSFleshBodySpec& Spec, TArray<FVector4f>& OutRows)
{
	OutRows.Add(MaterialRow(Spec));
	if (Spec.Shape != ECSFleshShape::LabelVolume) return;
	// 层 1 肌肉、2 器官、3 骨（骨的顶点全是运动学点，这一行不参与求解，给个硬的占位）
	const float Moduli[3] = { Spec.MuscleYoungsModulusKPa, Spec.OrganYoungsModulusKPa, 1000.0f };
	for (const float Modulus : Moduli)
	{
		float Mu = 0.0f;
		float Lambda = 0.0f;
		LameParameters(Modulus, Spec.PoissonRatio, Mu, Lambda);
		OutRows.Add(FVector4f(Mu, Lambda, FMath::Max(Spec.Damping, 0.0f), 0.0f));
	}
}

FString ResolveVolumePath(const FString& Path)
{
	if (Path.IsEmpty()) return Path;
	return FPaths::IsRelative(Path) ? FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectDir(), Path)) : Path;
}

void AnimRows(const FTransform& RestToCurrent, const FVector& SimOrigin, FVector4f OutRows[3])
{
	// sim' = M·(p + O) + t − O = M·p + (M·O + t − O)，M = 旋转·缩放
	const FMatrix M = RestToCurrent.ToMatrixWithScale();
	const FVector Offset = RestToCurrent.TransformPosition(SimOrigin) - SimOrigin;
	for (int32 R = 0; R < 3; ++R)
	{
		// FMatrix 是行向量约定（p' = p·M）：sim 空间里第 R 个分量 = Σ_c M[c][R]·p_c
		OutRows[R] = FVector4f(float(M.M[0][R]), float(M.M[1][R]), float(M.M[2][R]), float(Offset[R]));
	}
}

void ExtractSurface(TConstArrayView<FIntVector4> Tets, TArray<FIntVector3>& OutTriangles)
{
	OutTriangles.Reset();

	// 正向四面体 (a, b, c, d) 的四个面、朝外的绕序（右手定则）：(a, c, b)、(a, b, d)、(a, d, c)、(b, c, d)。
	// 只出现一次的面就是表面。按（排序后的三个顶点）排序再扫，顺序与哈希无关。
	struct FFace
	{
		int32 Key[3];
		FIntVector3 Oriented;
		int32 Order;
	};
	TArray<FFace> Faces;
	Faces.Reserve(Tets.Num() * 4);
	for (int32 T = 0; T < Tets.Num(); ++T)
	{
		const FIntVector4& Tet = Tets[T];
		const FIntVector3 Oriented[4] = {
			FIntVector3(Tet.X, Tet.Z, Tet.Y),
			FIntVector3(Tet.X, Tet.Y, Tet.W),
			FIntVector3(Tet.X, Tet.W, Tet.Z),
			FIntVector3(Tet.Y, Tet.Z, Tet.W),
		};
		for (int32 K = 0; K < 4; ++K)
		{
			FFace& Face = Faces.AddDefaulted_GetRef();
			int32 V[3] = { Oriented[K].X, Oriented[K].Y, Oriented[K].Z };
			if (V[0] > V[1]) Swap(V[0], V[1]);
			if (V[1] > V[2]) Swap(V[1], V[2]);
			if (V[0] > V[1]) Swap(V[0], V[1]);
			Face.Key[0] = V[0];
			Face.Key[1] = V[1];
			Face.Key[2] = V[2];
			Face.Oriented = Oriented[K];
			Face.Order = T * 4 + K;
		}
	}
	Faces.Sort([](const FFace& A, const FFace& B)
	{
		if (A.Key[0] != B.Key[0]) return A.Key[0] < B.Key[0];
		if (A.Key[1] != B.Key[1]) return A.Key[1] < B.Key[1];
		if (A.Key[2] != B.Key[2]) return A.Key[2] < B.Key[2];
		return A.Order < B.Order;
	});

	TArray<TPair<int32, FIntVector3>> Boundary;
	for (int32 Begin = 0; Begin < Faces.Num();)
	{
		int32 End = Begin + 1;
		while (End < Faces.Num() && Faces[End].Key[0] == Faces[Begin].Key[0] && Faces[End].Key[1] == Faces[Begin].Key[1]
			&& Faces[End].Key[2] == Faces[Begin].Key[2])
		{
			++End;
		}
		if (End - Begin == 1) Boundary.Emplace(Faces[Begin].Order, Faces[Begin].Oriented);
		Begin = End;
	}
	Boundary.Sort([](const TPair<int32, FIntVector3>& A, const TPair<int32, FIntVector3>& B) { return A.Key < B.Key; });
	OutTriangles.Reserve(Boundary.Num());
	for (const TPair<int32, FIntVector3>& Face : Boundary) OutTriangles.Add(Face.Value);
}

bool BuildBodyTetMesh(const FCSFleshBodySpec& Spec, FCSFleshTetMesh& Out)
{
	if (Spec.Shape == ECSFleshShape::LabelVolume) return BuildVolumeTetMesh(Spec, Out);
	Out = FCSFleshTetMesh();

	const FVector3d Half = CSFlesh_ShapeHalfBounds(Spec);
	const double Cell = FMath::Max(double(Spec.CellSize), 0.25);
	const bool bBox = Spec.Shape == ECSFleshShape::Box;

	FIntVector Dims;
	FVector3d Spacing;
	FVector3d Origin;
	if (bBox)
	{
		// 盒子：每轴格数取整，格长按轴微调，表面落在格面上（精确）
		Dims = FIntVector(
			FMath::Max(1, FMath::CeilToInt32(2.0 * Half.X / Cell)),
			FMath::Max(1, FMath::CeilToInt32(2.0 * Half.Y / Cell)),
			FMath::Max(1, FMath::CeilToInt32(2.0 * Half.Z / Cell)));
		Spacing = FVector3d(2.0 * Half.X / Dims.X, 2.0 * Half.Y / Dims.Y, 2.0 * Half.Z / Dims.Z);
		Origin = -Half;
	}
	else
	{
		// 隐式形状：格比包围盒每边多一格；收「格心在形状里」的格，再把表面点投到面上
		Dims = FIntVector(
			FMath::CeilToInt32(2.0 * Half.X / Cell) + 2,
			FMath::CeilToInt32(2.0 * Half.Y / Cell) + 2,
			FMath::CeilToInt32(2.0 * Half.Z / Cell) + 2);
		Spacing = FVector3d(Cell);
		Origin = -0.5 * FVector3d(Dims.X, Dims.Y, Dims.Z) * Cell;
	}

	const int64 NumCells = int64(Dims.X) * Dims.Y * Dims.Z;
	if (NumCells > 2000000)
	{
		UE_LOG(LogCSFlesh, Warning, TEXT("[CSFlesh] Body skipped: %lld lattice cells (extent %s, cell %.2f cm) exceed the 2M limit."),
			NumCells, *Spec.Extent.ToString(), Cell);
		return false;
	}

	const FCSFleshSdf Sdf = CSFlesh_ShapeSdfFunction(Spec);
	CSFlesh_BuildLattice(Dims, Origin, Spacing, [&](const FVector3d& Center) { return bBox || Sdf.Eval(Center) < 0.0; }, Out);
	if (Out.Tets.IsEmpty())
	{
		UE_LOG(LogCSFlesh, Warning, TEXT("[CSFlesh] Body skipped: no lattice cell inside the shape (extent %s, cell %.2f cm)."),
			*Spec.Extent.ToString(), Cell);
		return false;
	}

	if (!bBox) CSFlesh_SnapSurface(Sdf, Spacing, Out);
	Out.TetLayers.Init(0, Out.Tets.Num());
	Out.Kinematic.Init(0, Out.Positions.Num());
	return true;
}

bool BuildVolumeTetMesh(const FCSFleshBodySpec& Spec, FCSFleshTetMesh& Out)
{
	Out = FCSFleshTetMesh();
	const FString Path = ResolveVolumePath(Spec.LabelVolume);
	const TSharedPtr<const FCSFleshLabelVolume> Volume = CSFlesh_GetLabelVolume(Path);
	if (!Volume.IsValid())
	{
		UE_LOG(LogCSFlesh, Warning, TEXT("[CSFlesh] Body skipped: cannot read the label volume '%s'."), *Path);
		return false;
	}

	// 格覆盖整个标签体（体素化时已留了两个体素的边）；收「格心在体内」的格，表面点投到体表的距离场上
	const double Cell = FMath::Max(double(Spec.CellSize), Volume->Voxel);
	const FBox3d Bounds = Volume->Bounds();
	const FVector3d Size = Bounds.GetSize();
	const FIntVector Dims(FMath::CeilToInt32(Size.X / Cell), FMath::CeilToInt32(Size.Y / Cell), FMath::CeilToInt32(Size.Z / Cell));
	if (int64(Dims.X) * Dims.Y * Dims.Z > 4000000)
	{
		UE_LOG(LogCSFlesh, Warning, TEXT("[CSFlesh] Body skipped: cell %.2f cm is too fine for the label volume (%d x %d x %d cells)."), Cell, Dims.X, Dims.Y, Dims.Z);
		return false;
	}
	FCSFleshSdf Sdf;
	Sdf.Eval = [Volume](const FVector3d& P) { return Volume->SdfAt(P); };
	Sdf.GradientStep = 0.5 * Volume->Voxel;
	CSFlesh_BuildLattice(Dims, Bounds.Min, FVector3d(Cell), [&](const FVector3d& Center) { return Volume->SdfAt(Center) < 0.0; }, Out);
	if (Out.Tets.IsEmpty()) return false;
	CSFlesh_SnapSurface(Sdf, FVector3d(Cell), Out);
	const int32 Slivers = CSFlesh_RemoveSurfaceSlivers(Out, Cell * Cell * Cell / 6.0, 0.3);
	if (Out.Tets.IsEmpty()) return false;
	UE_LOG(LogCSFlesh, Log, TEXT("[CSFlesh] Label volume '%s': cell %.2f cm, %d tets after removing %d surface slivers."), *Path, Cell, Out.Tets.Num(), Slivers);

	// 每四面体按重心处的标签分层：1 软组织 → 0，2 肌肉 → 1，4 器官 → 2，3 骨 → 3；投出体外的边角按软组织算
	static const uint8 LayerOfLabel[5] = { 0, 0, 1, 3, 2 };
	Out.TetLayers.SetNumUninitialized(Out.Tets.Num());
	Out.Kinematic.Init(0, Out.Positions.Num());
	for (int32 T = 0; T < Out.Tets.Num(); ++T)
	{
		const FIntVector4& Tet = Out.Tets[T];
		const FVector3d Centroid = 0.25 * (FVector3d(Out.Positions[Tet.X]) + FVector3d(Out.Positions[Tet.Y]) + FVector3d(Out.Positions[Tet.Z])
			+ FVector3d(Out.Positions[Tet.W]));
		const uint8 Label = Volume->LabelAt(Centroid);
		const uint8 Layer = LayerOfLabel[FMath::Min<uint8>(Label, 4)];
		Out.TetLayers[T] = Layer;
		if (Layer == 3)
		{
			// 骨四面体的四个顶点都钉在骨上：跟着动画走，肉通过共享这些顶点挂在骨头上
			Out.Kinematic[Tet.X] = 1;
			Out.Kinematic[Tet.Y] = 1;
			Out.Kinematic[Tet.Z] = 1;
			Out.Kinematic[Tet.W] = 1;
		}
	}

	// 渲染皮肤：同目录的 body_skin.bin（整张双层皮肤，没有就画四面体表面）
	const FString SkinPath = FPaths::Combine(FPaths::GetPath(Path), TEXT("body_skin.bin"));
	if (FPaths::FileExists(SkinPath) && !CSFlesh_LoadSkinMesh(SkinPath, Out.SkinPositions, Out.SkinTriangles))
	{
		UE_LOG(LogCSFlesh, Warning, TEXT("[CSFlesh] '%s' is not a valid skin mesh; drawing the tet surface instead."), *SkinPath);
		Out.SkinPositions.Reset();
		Out.SkinTriangles.Reset();
	}
	return true;
}

bool BuildSetupData(const FCSFleshSetupOptions& Options, FCSFleshSetupData& Out)
{
	Out = FCSFleshSetupData();
	if (Options.Bodies.IsEmpty()) return false;

	// --- 1. 每块肉的四面体网格 → sim 空间，拼成一个域（粒子号先按块连续）--------------------
	TArray<FVector3f> Positions;
	TArray<FVector3f> Velocities;
	TArray<uint32> Body;
	TArray<uint8> Kinematic;
	TArray<FIntVector4> Tets;
	TArray<uint8> TetLayers;
	TArray<FCSFleshTetMesh> Meshes;   // 留着渲染皮肤（第 8 步嵌入）
	Meshes.SetNum(Options.Bodies.Num());
	for (int32 B = 0; B < Options.Bodies.Num(); ++B)
	{
		const FCSFleshBodySpec& Spec = Options.Bodies[B];
		FCSFleshTetMesh& Mesh = Meshes[B];
		if (!BuildBodyTetMesh(Spec, Mesh)) return false;

		const FTransform ToWorld = Spec.Transform * Options.HostTransform;
		const int32 Base = Positions.Num();
		bool bHasKinematic = false;
		for (int32 V = 0; V < Mesh.Positions.Num(); ++V)
		{
			Positions.Add(FVector3f(ToWorld.TransformPosition(FVector(Mesh.Positions[V])) - Options.SimOrigin));
			Velocities.Add(FVector3f(Spec.InitialVelocity));
			Body.Add(uint32(B));
			const uint8 bKinematic = Mesh.Kinematic.IsValidIndex(V) ? Mesh.Kinematic[V] : 0;
			Kinematic.Add(bKinematic);
			bHasKinematic |= bKinematic != 0;
		}
		const int32 TetBase = Tets.Num();
		for (int32 T = 0; T < Mesh.Tets.Num(); ++T)
		{
			const FIntVector4& Local = Mesh.Tets[T];
			FIntVector4 Tet(Local.X + Base, Local.Y + Base, Local.Z + Base, Local.W + Base);
			// 负缩放（镜像）会把四面体翻过来：变换之后再定一次朝向
			if (CSFlesh_Volume6(Positions, Tet) < 0.0) Swap(Tet.Z, Tet.W);
			Tets.Add(Tet);
			TetLayers.Add(Mesh.TetLayers.IsValidIndex(T) ? Mesh.TetLayers[T] : 0);
		}
		Out.BodyTetRanges.Add(FIntPoint(TetBase, Mesh.Tets.Num()));
		Out.BodyMaterialOffsets.Add(Out.Materials.Num());
		AppendMaterialRows(Spec, Out.Materials);
		Out.BodyFlags.Add(bHasKinematic ? uint32(CS_FLESH_BODY_KINEMATIC) : 0u);
	}
	const int32 N = Positions.Num();
	Out.NumBodies = Options.Bodies.Num();
	Out.NumParticles = N;

	// --- 2. 每四面体的 Dm⁻¹ 与体积，集中质量 ---------------------------------------------
	TArray<double> Mass;
	Mass.Init(0.0, N);
	TArray<FVector4f> TetRest;
	TetRest.SetNumUninitialized(Tets.Num() * 3);
	Out.BodyRestVolumes.Init(0.0, Out.NumBodies);
	Out.BodyMasses.Init(0.0, Out.NumBodies);
	for (int32 B = 0; B < Out.NumBodies; ++B)
	{
		const double Density = double(FMath::Max(Options.Bodies[B].DensityKgPerM3, 1.0f)) * 1e-6;   // kg/cm³
		const FIntPoint Range = Out.BodyTetRanges[B];
		for (int32 T = Range.X; T < Range.X + Range.Y; ++T)
		{
			const FIntVector4& Tet = Tets[T];
			const FVector3d X0(Positions[Tet.X]);
			// Dm 的三列是三条边；FVector3d 数组按行存，所以先装 Dmᵀ 的行（= Dm 的列）再转置
			const FVector3d E1 = FVector3d(Positions[Tet.Y]) - X0;
			const FVector3d E2 = FVector3d(Positions[Tet.Z]) - X0;
			const FVector3d E3 = FVector3d(Positions[Tet.W]) - X0;
			const FVector3d DmRows[3] = { FVector3d(E1.X, E2.X, E3.X), FVector3d(E1.Y, E2.Y, E3.Y), FVector3d(E1.Z, E2.Z, E3.Z) };
			FVector3d InvRows[3];
			const double Volume = CSFlesh_Volume6(X0, X0 + E1, X0 + E2, X0 + E3) / 6.0;
			if (!(Volume > 1e-9) || !CSFlesh_Invert3x3(DmRows, InvRows))
			{
				UE_LOG(LogCSFlesh, Warning, TEXT("[CSFlesh] Setup refused: body %d has a degenerate tetrahedron (volume %g cm^3)."), B, Volume);
				return false;
			}
			const uint32 MaterialIndex = uint32(Out.BodyMaterialOffsets[B] + TetLayers[T]);
			TetRest[T * 3 + 0] = FVector4f(FVector3f(InvRows[0]), float(Volume));
			TetRest[T * 3 + 1] = FVector4f(FVector3f(InvRows[1]), FMath::AsFloat(MaterialIndex));
			TetRest[T * 3 + 2] = FVector4f(FVector3f(InvRows[2]), 0.0f);

			const double CornerMass = Density * Volume * 0.25;
			Mass[Tet.X] += CornerMass;
			Mass[Tet.Y] += CornerMass;
			Mass[Tet.Z] += CornerMass;
			Mass[Tet.W] += CornerMass;
			Out.BodyRestVolumes[B] += Volume;
			Out.BodyMasses[B] += Density * Volume;
		}
	}

	// --- 3. 每块肉的外表面（原粒子号）-------------------------------------------------------
	TArray<FIntVector4> SurfTrisOld;   // (a, b, c, 块号)
	for (int32 B = 0; B < Out.NumBodies; ++B)
	{
		const FIntPoint Range = Out.BodyTetRanges[B];
		TArray<FIntVector3> Surface;
		ExtractSurface(TConstArrayView<FIntVector4>(Tets.GetData() + Range.X, Range.Y), Surface);
		Out.BodySurfTriRanges.Add(FIntPoint(SurfTrisOld.Num(), Surface.Num()));
		for (const FIntVector3& Tri : Surface) SurfTrisOld.Add(FIntVector4(Tri.X, Tri.Y, Tri.Z, B));
	}

	// --- 4. 顶点上色：共四面体的两个顶点不同色（贪心，按粒子号）---------------------------------
	TArray<TArray<int32>> Neighbors;
	Neighbors.SetNum(N);
	for (const FIntVector4& Tet : Tets)
	{
		const int32 V[4] = { Tet.X, Tet.Y, Tet.Z, Tet.W };
		for (int32 A = 0; A < 4; ++A)
		{
			for (int32 B = 0; B < 4; ++B)
			{
				if (A != B) Neighbors[V[A]].AddUnique(V[B]);
			}
		}
	}
	// 运动学点（骨）不解，不占颜色：排在全部颜色之后，求解派发碰不到它们
	constexpr int32 KinematicColor = TNumericLimits<int32>::Max();
	TArray<int32> Color;
	Color.Init(INDEX_NONE, N);
	int32 NumColors = 0;
	{
		TArray<uint8> Used;
		for (int32 V = 0; V < N; ++V)
		{
			if (Kinematic[V])
			{
				Color[V] = KinematicColor;
				continue;
			}
			Used.Reset();
			Used.SetNumZeroed(NumColors + 1);
			for (const int32 Other : Neighbors[V])
			{
				if (Color[Other] != INDEX_NONE && Color[Other] != KinematicColor) Used[Color[Other]] = 1;
			}
			int32 Pick = 0;
			while (Used[Pick]) ++Pick;
			Color[V] = Pick;
			NumColors = FMath::Max(NumColors, Pick + 1);
		}
	}

	// --- 5. 按（颜色, 原粒子号）重排 -------------------------------------------------------
	TArray<int32> OldOf;
	OldOf.SetNumUninitialized(N);
	for (int32 V = 0; V < N; ++V) OldOf[V] = V;
	OldOf.Sort([&Color](int32 A, int32 B) { return Color[A] != Color[B] ? Color[A] < Color[B] : A < B; });
	TArray<int32> NewOf;
	NewOf.SetNumUninitialized(N);
	for (int32 New = 0; New < N; ++New) NewOf[OldOf[New]] = New;
	for (int32 New = 0; New < N;)
	{
		int32 End = New + 1;
		while (End < N && Color[OldOf[End]] == Color[OldOf[New]]) ++End;
		if (Color[OldOf[New]] != KinematicColor) Out.ColorRanges.Add(FIntPoint(New, End - New));
		New = End;
	}

	Out.RestPositions.SetNumUninitialized(N);
	Out.InitialVelocities.SetNumUninitialized(N);
	Out.ParticleBody.SetNumUninitialized(N);
	for (int32 New = 0; New < N; ++New)
	{
		const int32 Old = OldOf[New];
		Out.RestPositions[New] = FVector4f(Positions[Old], Kinematic[Old] ? 0.0f : float(1.0 / FMath::Max(Mass[Old], 1e-12)));
		Out.InitialVelocities[New] = FVector4f(Velocities[Old], 1.0f);
		Out.ParticleBody[New] = Body[Old];
		Out.RestBounds += Positions[Old];
	}

	// 每块肉的粒子表（CSR，新粒子号升序）：动量校正按块归约
	Out.BodyParticleOffsets.Init(0, Out.NumBodies + 1);
	for (int32 New = 0; New < N; ++New) ++Out.BodyParticleOffsets[Out.ParticleBody[New] + 1];
	for (int32 B = 0; B < Out.NumBodies; ++B) Out.BodyParticleOffsets[B + 1] += Out.BodyParticleOffsets[B];
	Out.BodyParticles.SetNumUninitialized(N);
	{
		TArray<uint32> Cursor(Out.BodyParticleOffsets.GetData(), Out.NumBodies);
		for (int32 New = 0; New < N; ++New) Out.BodyParticles[Cursor[Out.ParticleBody[New]]++] = uint32(New);
	}

	Out.Tets.SetNumUninitialized(Tets.Num());
	for (int32 T = 0; T < Tets.Num(); ++T)
	{
		const FIntVector4& Tet = Tets[T];
		Out.Tets[T] = FUintVector4(uint32(NewOf[Tet.X]), uint32(NewOf[Tet.Y]), uint32(NewOf[Tet.Z]), uint32(NewOf[Tet.W]));
	}
	Out.TetRest = MoveTemp(TetRest);

	// --- 6. 顶点 → 四面体（CSR，按四面体号、角号）------------------------------------------
	{
		TArray<uint32> Counts;
		Counts.Init(0, N);
		for (const FUintVector4& Tet : Out.Tets)
		{
			++Counts[Tet.X];
			++Counts[Tet.Y];
			++Counts[Tet.Z];
			++Counts[Tet.W];
		}
		Out.VertexTetOffsets.SetNumUninitialized(N + 1);
		Out.VertexTetOffsets[0] = 0;
		for (int32 V = 0; V < N; ++V)
		{
			Out.VertexTetOffsets[V + 1] = Out.VertexTetOffsets[V] + Counts[V];
			Out.MaxTetsPerVertex = FMath::Max(Out.MaxTetsPerVertex, int32(Counts[V]));
		}
		Out.VertexTetEntries.SetNumUninitialized(Out.VertexTetOffsets[N]);
		TArray<uint32> Cursor(Out.VertexTetOffsets.GetData(), N);
		for (int32 T = 0; T < Out.Tets.Num(); ++T)
		{
			const FUintVector4& Tet = Out.Tets[T];
			const uint32 Ids[4] = { Tet.X, Tet.Y, Tet.Z, Tet.W };
			for (uint32 K = 0; K < 4; ++K) Out.VertexTetEntries[Cursor[Ids[K]]++] = (uint32(T) << 2) | K;
		}
	}

	// --- 7. 表面：三角改新号、表面槽、槽 → 三角（CSR）---------------------------------------
	Out.SurfTris.SetNumUninitialized(SurfTrisOld.Num());
	TBitArray<> bSurface(false, N);
	for (int32 F = 0; F < SurfTrisOld.Num(); ++F)
	{
		const FIntVector4& Old = SurfTrisOld[F];
		const FUintVector4 Tri(uint32(NewOf[Old.X]), uint32(NewOf[Old.Y]), uint32(NewOf[Old.Z]), uint32(Old.W));
		Out.SurfTris[F] = Tri;
		bSurface[Tri.X] = true;
		bSurface[Tri.Y] = true;
		bSurface[Tri.Z] = true;
	}
	Out.ParticleSurfSlot.Init(CS_FLESH_NOT_SURFACE, N);
	for (TConstSetBitIterator<> It(bSurface); It; ++It)
	{
		const int32 P = It.GetIndex();
		Out.ParticleSurfSlot[P] = uint32(Out.SurfVerts.Num());
		Out.SurfVerts.Add(FUintVector2(uint32(P), Out.ParticleBody[P]));
	}
	const int32 S = Out.SurfVerts.Num();
	{
		TArray<uint32> Counts;
		Counts.Init(0, S);
		for (const FUintVector4& Tri : Out.SurfTris)
		{
			++Counts[Out.ParticleSurfSlot[Tri.X]];
			++Counts[Out.ParticleSurfSlot[Tri.Y]];
			++Counts[Out.ParticleSurfSlot[Tri.Z]];
		}
		Out.VertexTriOffsets.SetNumUninitialized(S + 1);
		Out.VertexTriOffsets[0] = 0;
		for (int32 Slot = 0; Slot < S; ++Slot) Out.VertexTriOffsets[Slot + 1] = Out.VertexTriOffsets[Slot] + Counts[Slot];
		Out.VertexTriEntries.SetNumUninitialized(Out.VertexTriOffsets[S]);
		TArray<uint32> Cursor(Out.VertexTriOffsets.GetData(), S);
		for (int32 F = 0; F < Out.SurfTris.Num(); ++F)
		{
			const FUintVector4& Tri = Out.SurfTris[F];
			Out.VertexTriEntries[Cursor[Out.ParticleSurfSlot[Tri.X]]++] = uint32(F);
			Out.VertexTriEntries[Cursor[Out.ParticleSurfSlot[Tri.Y]]++] = uint32(F);
			Out.VertexTriEntries[Cursor[Out.ParticleSurfSlot[Tri.Z]]++] = uint32(F);
		}
	}

	// --- 7.5 局部模拟的区域：rest 位置（宿主局部空间）落在哪个盒子里，盒外 RegionBlendWidth 内与「其余部分」平滑过渡 ---
	Out.NumRegions = 1 + FMath::Min(Options.Regions.Num(), CS_FLESH_MAX_REGIONS - 1);
	Out.ParticleRegions.Init(0u, N);
	if (Out.NumRegions > 1)
	{
		const double Width = FMath::Max(double(Options.RegionBlendWidth), 1e-3);
		for (int32 P = 0; P < N; ++P)
		{
			const FVector Local = Options.HostTransform.InverseTransformPosition(FVector(Out.RestPositions[P].X, Out.RestPositions[P].Y,
				Out.RestPositions[P].Z) + Options.SimOrigin);
			// 每个区域的隶属度：盒内 1，盒外按到盒的距离 smoothstep 降到 0；区域 0（其余部分）= 1 − 最大隶属度
			int32 Best = 0;
			int32 Second = 0;
			double BestWeight = 0.0;
			double SecondWeight = 0.0;
			for (int32 R = 1; R < Out.NumRegions; ++R)
			{
				const FBox& Box = Options.Regions[R - 1].Box;
				const double Distance = FMath::Sqrt(Box.ComputeSquaredDistanceToPoint(Local));
				const double T = FMath::Clamp(Distance / Width, 0.0, 1.0);
				const double Weight = 1.0 - T * T * (3.0 - 2.0 * T);
				if (Weight > BestWeight)
				{
					Second = Best;
					SecondWeight = BestWeight;
					Best = R;
					BestWeight = Weight;
				}
				else if (Weight > SecondWeight)
				{
					Second = R;
					SecondWeight = Weight;
				}
			}
			// 「其余部分」也参加比较：权重 1 − 最大隶属度
			const double RestWeight = 1.0 - BestWeight;
			if (RestWeight > SecondWeight)
			{
				Second = 0;
				SecondWeight = RestWeight;
			}
			if (BestWeight <= 0.0)
			{
				Best = 0;
				BestWeight = 1.0;
				SecondWeight = 0.0;
			}
			const double Blend = SecondWeight / FMath::Max(BestWeight + SecondWeight, 1e-9);
			Out.ParticleRegions[P] = uint32(Best) | (uint32(Second) << 8) | (uint32(FMath::RoundToInt(Blend * 255.0)) << 16);
		}
	}

	// --- 8. 渲染：每块肉要么画四面体表面（渲染顶点 = 表面槽），要么画嵌进四面体的皮肤；三角换成引擎绕序 ----------
	TArray<FVector3f> RenderPositions;   // sim 空间
	TArray<int32> RenderBody;
	auto AddEngineTriangle = [&Out](uint32 A, uint32 B, uint32 C)
	{
		// (a, b, c) 右手朝外 → 引擎正面 cross(C − A, B − A) 朝外 ⇒ (A, B, C) = (a, c, b)
		Out.RenderTriangles.Add(A);
		Out.RenderTriangles.Add(C);
		Out.RenderTriangles.Add(B);
	};
	double WorstEmbed = 0.0;
	for (int32 B = 0; B < Out.NumBodies; ++B)
	{
		const FCSFleshTetMesh& Mesh = Meshes[B];
		const uint32 RenderBase = uint32(RenderPositions.Num());
		if (Mesh.SkinPositions.IsEmpty())
		{
			// 表面槽 → 渲染顶点（本块的）
			TMap<uint32, uint32> SlotToRender;
			const FIntPoint Range = Out.BodySurfTriRanges[B];
			for (int32 F = Range.X; F < Range.X + Range.Y; ++F)
			{
				const FUintVector4& Tri = Out.SurfTris[F];
				uint32 Corner[3];
				const uint32 Particles[3] = { Tri.X, Tri.Y, Tri.Z };
				for (int32 K = 0; K < 3; ++K)
				{
					const uint32 P = Particles[K];
					if (const uint32* Found = SlotToRender.Find(P))
					{
						Corner[K] = *Found;
						continue;
					}
					const uint32 Render = uint32(RenderPositions.Num());
					SlotToRender.Add(P, Render);
					RenderPositions.Add(FVector3f(Out.RestPositions[P].X, Out.RestPositions[P].Y, Out.RestPositions[P].Z));
					RenderBody.Add(B);
					Out.EmbedIndices.Add(FUintVector4(P, P, P, P));
					Out.EmbedWeights.Add(FVector4f(1.0f, 0.0f, 0.0f, 0.0f));
					Corner[K] = Render;
				}
				AddEngineTriangle(Corner[0], Corner[1], Corner[2]);
			}
			continue;
		}

		// 皮肤嵌入：每个皮肤顶点找它所在（或最近）的四面体，存四个粒子号与重心坐标（可以略出界：皮肤比四面体表面细）
		const FCSFleshBodySpec& Spec = Options.Bodies[B];
		const FTransform ToWorld = Spec.Transform * Options.HostTransform;
		const double GridCell = FMath::Max(double(Spec.CellSize), 0.5);
		const FIntPoint TetRange = Out.BodyTetRanges[B];
		TMap<FIntVector, TArray<int32>> Grid;
		for (int32 T = TetRange.X; T < TetRange.X + TetRange.Y; ++T)
		{
			const FUintVector4& Tet = Out.Tets[T];
			FBox3d Box(ForceInit);
			const uint32 Ids[4] = { Tet.X, Tet.Y, Tet.Z, Tet.W };
			for (const uint32 Id : Ids) Box += CSFlesh_P3d(Out.RestPositions[Id]);
			const FIntVector Lo(FMath::FloorToInt32(Box.Min.X / GridCell), FMath::FloorToInt32(Box.Min.Y / GridCell), FMath::FloorToInt32(Box.Min.Z / GridCell));
			const FIntVector Hi(FMath::FloorToInt32(Box.Max.X / GridCell), FMath::FloorToInt32(Box.Max.Y / GridCell), FMath::FloorToInt32(Box.Max.Z / GridCell));
			for (int32 Z = Lo.Z; Z <= Hi.Z; ++Z)
			{
				for (int32 Y = Lo.Y; Y <= Hi.Y; ++Y)
				{
					for (int32 X = Lo.X; X <= Hi.X; ++X) Grid.FindOrAdd(FIntVector(X, Y, Z)).Add(T);
				}
			}
		}
		for (const FVector3f& Local : Mesh.SkinPositions)
		{
			const FVector3d P = ToWorld.TransformPosition(FVector(Local)) - Options.SimOrigin;
			const FIntVector Cell(FMath::FloorToInt32(P.X / GridCell), FMath::FloorToInt32(P.Y / GridCell), FMath::FloorToInt32(P.Z / GridCell));
			int32 BestTet = INDEX_NONE;
			double BestScore = -1e30;
			FVector4d BestBary(1.0, 0.0, 0.0, 0.0);
			// 由近及远一圈圈找：在某个四面体里就停；在外面的（四面体网格没覆盖到的指尖、耳廓）多看一圈再停，最多 8 圈
			for (int32 Ring = 0; Ring <= 8; ++Ring)
			{
				if (BestScore >= -1e-6 || (BestTet != INDEX_NONE && Ring >= 2)) break;
				for (int32 DZ = -Ring; DZ <= Ring; ++DZ)
				{
					for (int32 DY = -Ring; DY <= Ring; ++DY)
					{
						for (int32 DX = -Ring; DX <= Ring; ++DX)
						{
							if (FMath::Max3(FMath::Abs(DX), FMath::Abs(DY), FMath::Abs(DZ)) != Ring) continue;
							const TArray<int32>* Candidates = Grid.Find(Cell + FIntVector(DX, DY, DZ));
							if (!Candidates) continue;
							for (const int32 T : *Candidates)
							{
								const FVector4f Rows[3] = { Out.TetRest[T * 3 + 0], Out.TetRest[T * 3 + 1], Out.TetRest[T * 3 + 2] };
								const FVector4d Bary = CSFlesh_TetBarycentric(Rows, CSFlesh_P3d(Out.RestPositions[Out.Tets[T].X]), P);
								const double Score = FMath::Min(FMath::Min(Bary.X, Bary.Y), FMath::Min(Bary.Z, Bary.W));
								if (Score > BestScore)
								{
									BestScore = Score;
									BestTet = T;
									BestBary = Bary;
								}
							}
						}
					}
				}
			}
			if (BestTet == INDEX_NONE)
			{
				UE_LOG(LogCSFlesh, Warning, TEXT("[CSFlesh] Setup refused: body %d has a skin vertex more than eight cells away from every tet."), B);
				return false;
			}
			WorstEmbed = FMath::Max(WorstEmbed, -BestScore);
			const FUintVector4& Tet = Out.Tets[BestTet];
			Out.EmbedIndices.Add(Tet);
			Out.EmbedWeights.Add(FVector4f(float(BestBary.X), float(BestBary.Y), float(BestBary.Z), float(BestBary.W)));
			RenderPositions.Add(FVector3f(P));
			RenderBody.Add(B);
		}
		for (const FIntVector3& Tri : Mesh.SkinTriangles) AddEngineTriangle(RenderBase + Tri.X, RenderBase + Tri.Y, RenderBase + Tri.Z);
	}
	const int32 R = RenderPositions.Num();
	Out.NumRenderVertices = R;

	FCSGpuMeshCPUData& Snapshot = Out.RenderSnapshot;
	Snapshot.Reset();
	Snapshot.Positions.SetNumUninitialized(R);
	TArray<FVector3f> NormalSum;
	NormalSum.Init(FVector3f::ZeroVector, R);
	for (int32 V = 0; V < R; ++V)
	{
		Snapshot.Positions[V] = FVector3f(FVector(RenderPositions[V]) + Options.SimOrigin);
	}
	for (int32 T = 0; T + 2 < Out.RenderTriangles.Num(); T += 3)
	{
		const uint32 I[3] = { Out.RenderTriangles[T], Out.RenderTriangles[T + 1], Out.RenderTriangles[T + 2] };
		const FVector3f A = Snapshot.Positions[I[0]];
		const FVector3f B = Snapshot.Positions[I[1]];
		const FVector3f C = Snapshot.Positions[I[2]];
		const FVector3f Face = FVector3f::CrossProduct(C - A, B - A).GetSafeNormal();
		const FVector3f Corners[3] = { A, B, C };
		for (int32 K = 0; K < 3; ++K)
		{
			const FVector3f E1 = (Corners[(K + 1) % 3] - Corners[K]).GetSafeNormal();
			const FVector3f E2 = (Corners[(K + 2) % 3] - Corners[K]).GetSafeNormal();
			NormalSum[I[K]] += Face * FMath::Acos(FMath::Clamp(FVector3f::DotProduct(E1, E2), -1.0f, 1.0f));
		}
	}
	for (int32 V = 0; V < R; ++V)
	{
		const FVector3f Normal = NormalSum[V].GetSafeNormal(UE_SMALL_NUMBER, FVector3f::UpVector);
		const FVector3f Helper = FMath::Abs(Normal.Z) < 0.9f ? FVector3f::UpVector : FVector3f::ForwardVector;
		Snapshot.Normals.Add(Normal);
		Snapshot.Tangents.Add(FVector3f::CrossProduct(Helper, Normal).GetSafeNormal());
		Snapshot.BinormalSigns.Add(1.0f);
		const FVector3f& P = Snapshot.Positions[V];
		Snapshot.TexCoords().Add(FVector2f(P.X * 0.05f, P.Y * 0.05f));
		const FLinearColor& Tint = Options.Bodies[RenderBody[V]].Color;
		Snapshot.Colors.Add(FVector4f(Tint.R, Tint.G, Tint.B, Tint.A));
	}
	Snapshot.Indices = Out.RenderTriangles;
	Snapshot.TriangleMaterialSlots.Init(0, Out.RenderTriangles.Num() / 3);
	Snapshot.SourceSpace = FCSGpuMeshCPUData::ESpace::World;
	Snapshot.AttrLayout = FCSGpuMeshCPUData::EAttrLayout::PerVertex;

	int32 NumKinematic = 0;
	for (const uint8 Flag : Kinematic) NumKinematic += Flag ? 1 : 0;
	UE_LOG(LogCSFlesh, Log, TEXT("[CSFlesh] Setup: %d bodies, %d particles (%d on the surface, %d kinematic), %d tets, %d surface triangles, %d colors, max %d tets per vertex, %d render vertices (worst embedding %.3f outside its tet), %d regions."),
		Out.NumBodies, N, S, NumKinematic, Out.Tets.Num(), Out.SurfTris.Num(), Out.ColorRanges.Num(), Out.MaxTetsPerVertex, R, WorstEmbed, Out.NumRegions);
	return true;
}

double BodyVolume(const FCSFleshSetupData& Data, int32 Body, TConstArrayView<FVector4f> Positions)
{
	if (!Data.BodyTetRanges.IsValidIndex(Body) || Positions.Num() != Data.NumParticles) return 0.0;
	const FIntPoint Range = Data.BodyTetRanges[Body];
	double Sum = 0.0;
	for (int32 T = Range.X; T < Range.X + Range.Y; ++T)
	{
		const FUintVector4& Tet = Data.Tets[T];
		Sum += CSFlesh_Volume6(CSFlesh_P3d(Positions[Tet.X]), CSFlesh_P3d(Positions[Tet.Y]),
			CSFlesh_P3d(Positions[Tet.Z]), CSFlesh_P3d(Positions[Tet.W]));
	}
	return Sum / 6.0;
}

FVector3d BodyCenterOfMass(const FCSFleshSetupData& Data, int32 Body, TConstArrayView<FVector4f> Positions)
{
	FVector3d Sum = FVector3d::ZeroVector;
	double MassSum = 0.0;
	if (Positions.Num() != Data.NumParticles) return Sum;
	for (int32 P = 0; P < Data.NumParticles; ++P)
	{
		if (int32(Data.ParticleBody[P]) != Body) continue;
		const float InvMass = Data.RestPositions[P].W;
		if (!(InvMass > 0.0f)) continue;
		const double M = 1.0 / double(InvMass);
		Sum += FVector3d(Positions[P].X, Positions[P].Y, Positions[P].Z) * M;
		MassSum += M;
	}
	return MassSum > 0.0 ? Sum / MassSum : Sum;
}

int32 CountInvertedTets(const FCSFleshSetupData& Data, TConstArrayView<FVector4f> Positions)
{
	if (Positions.Num() != Data.NumParticles) return -1;
	int32 Count = 0;
	for (const FUintVector4& Tet : Data.Tets)
	{
		const double V6 = CSFlesh_Volume6(CSFlesh_P3d(Positions[Tet.X]), CSFlesh_P3d(Positions[Tet.Y]),
			CSFlesh_P3d(Positions[Tet.Z]), CSFlesh_P3d(Positions[Tet.W]));
		if (!(V6 > 0.0)) ++Count;
	}
	return Count;
}

int32 CountInterBodyIntersections(const FCSFleshSetupData& Data, TConstArrayView<FVector4f> Positions)
{
	if (Positions.Num() != Data.NumParticles) return -1;
	const int32 F = Data.SurfTris.Num();
	TArray<FBox3d> Boxes;
	Boxes.SetNumUninitialized(F);
	for (int32 T = 0; T < F; ++T)
	{
		const FUintVector4& Tri = Data.SurfTris[T];
		FBox3d Box(ForceInit);
		Box += CSFlesh_P3d(Positions[Tri.X]);
		Box += CSFlesh_P3d(Positions[Tri.Y]);
		Box += CSFlesh_P3d(Positions[Tri.Z]);
		Boxes[T] = Box;
	}
	int32 Count = 0;
	for (int32 A = 0; A < F; ++A)
	{
		const FUintVector4& TA = Data.SurfTris[A];
		for (int32 B = A + 1; B < F; ++B)
		{
			const FUintVector4& TB = Data.SurfTris[B];
			if (TA.W == TB.W || !Boxes[A].Intersect(Boxes[B])) continue;
			const FVector3d PA[3] = { CSFlesh_P3d(Positions[TA.X]), CSFlesh_P3d(Positions[TA.Y]), CSFlesh_P3d(Positions[TA.Z]) };
			const FVector3d PB[3] = { CSFlesh_P3d(Positions[TB.X]), CSFlesh_P3d(Positions[TB.Y]), CSFlesh_P3d(Positions[TB.Z]) };
			if (CSFlesh_TrianglesIntersect(PA, PB)) ++Count;
		}
	}
	return Count;
}

double NeoHookeanEnergy(const FVector3d X[4], const FVector3d DmInvRows[3], double Volume, double Mu, double Lambda)
{
	const FVector3d E1 = X[1] - X[0];
	const FVector3d E2 = X[2] - X[0];
	const FVector3d E3 = X[3] - X[0];
	const FVector3d F0 = E1 * DmInvRows[0].X + E2 * DmInvRows[1].X + E3 * DmInvRows[2].X;
	const FVector3d F1 = E1 * DmInvRows[0].Y + E2 * DmInvRows[1].Y + E3 * DmInvRows[2].Y;
	const FVector3d F2 = E1 * DmInvRows[0].Z + E2 * DmInvRows[1].Z + E3 * DmInvRows[2].Z;
	const double J = FVector3d::DotProduct(F0, FVector3d::CrossProduct(F1, F2));
	const double Alpha = Lambda > 0.0 ? 1.0 + Mu / Lambda : 1.0;
	const double NormSq = F0.SquaredLength() + F1.SquaredLength() + F2.SquaredLength();
	return Volume * (0.5 * Mu * (NormSq - 3.0) + 0.5 * Lambda * FMath::Square(J - Alpha));
}

void NeoHookeanVertexDerivatives(const FVector3d X[4], const FVector3d DmInvRows[3], double Volume, double Mu, double Lambda,
	int32 Corner, FVector3d& OutGradient, FMatrix& OutHessian)
{
	const FVector3d E1 = X[1] - X[0];
	const FVector3d E2 = X[2] - X[0];
	const FVector3d E3 = X[3] - X[0];
	const FVector3d F0 = E1 * DmInvRows[0].X + E2 * DmInvRows[1].X + E3 * DmInvRows[2].X;
	const FVector3d F1 = E1 * DmInvRows[0].Y + E2 * DmInvRows[1].Y + E3 * DmInvRows[2].Y;
	const FVector3d F2 = E1 * DmInvRows[0].Z + E2 * DmInvRows[1].Z + E3 * DmInvRows[2].Z;
	FVector3d G;
	switch (Corner)
	{
	case 0: G = -(DmInvRows[0] + DmInvRows[1] + DmInvRows[2]); break;
	case 1: G = DmInvRows[0]; break;
	case 2: G = DmInvRows[1]; break;
	default: G = DmInvRows[2]; break;
	}
	const FVector3d C0 = FVector3d::CrossProduct(F1, F2);
	const FVector3d C1 = FVector3d::CrossProduct(F2, F0);
	const FVector3d C2 = FVector3d::CrossProduct(F0, F1);
	const double J = FVector3d::DotProduct(F0, C0);
	const double Alpha = Lambda > 0.0 ? 1.0 + Mu / Lambda : 1.0;
	const FVector3d FG = F0 * G.X + F1 * G.Y + F2 * G.Z;
	const FVector3d DJ = C0 * G.X + C1 * G.Y + C2 * G.Z;
	OutGradient = Volume * (Mu * FG + Lambda * (J - Alpha) * DJ);
	OutHessian = FMatrix(EForceInit::ForceInitToZero);
	const double GG = FVector3d::DotProduct(G, G);
	for (int32 R = 0; R < 3; ++R)
	{
		for (int32 C = 0; C < 3; ++C)
		{
			OutHessian.M[R][C] = Volume * ((R == C ? Mu * GG : 0.0) + Lambda * DJ[R] * DJ[C]);
		}
	}
}

bool StepReferenceCpu(const FCSFleshSetupData& Data, const FCSFleshFrameParams& Params, TArray<FVector4f>& Positions, TArray<FVector4f>& Velocities)
{
	const int32 N = Data.NumParticles;
	if (Params.bContacts || Positions.Num() != N || Velocities.Num() != N || Params.Materials.Num() < Data.NumBodies) return false;

	const int32 Substeps = FMath::Clamp(Params.Substeps, 1, 64);
	const int32 Iterations = FMath::Clamp(Params.Iterations, 1, 32);
	const float Dt = FMath::Max(Params.SubstepDt, 1e-6f);
	const float InvDt = 1.0f / Dt;
	const float InvDtSq = 1.0f / (Dt * Dt);
	const FVector3f Gravity = Params.Gravity;
	TArray<FVector4f> PlaneRows;   // 同 GPU：法线单位化，最多 CS_FLESH_MAX_PLANES 个
	for (const FVector4f& Plane : Params.Planes)
	{
		if (PlaneRows.Num() >= CS_FLESH_MAX_PLANES) break;
		const FVector3f Normal(Plane.X, Plane.Y, Plane.Z);
		const float Length = Normal.Length();
		if (Length > UE_SMALL_NUMBER) PlaneRows.Add(FVector4f(Normal / Length, Plane.W / Length));
	}
	const float FrictionEps = FMath::Max(Params.FrictionVelocity, 1e-3f) * Dt;

	TArray<FVector3f> Prev;
	TArray<FVector3f> Inertia;
	TArray<FVector3f> Allowed;   // 最后一次迭代每个顶点允许的力（动量校正用，同 GPU 的 AllowedForces）
	Prev.SetNumUninitialized(N);
	Inertia.SetNumUninitialized(N);
	Allowed.Init(FVector3f::ZeroVector, N);

	for (int32 Substep = 0; Substep < Substeps; ++Substep)
	{
		// PredictCS
		for (int32 I = 0; I < N; ++I)
		{
			const FVector4f XW = Positions[I];
			const FVector3f X(XW.X, XW.Y, XW.Z);
			Prev[I] = X;
			if (!(XW.W > 0.0f))
			{
				Inertia[I] = X;
				continue;
			}
			const FVector4f V = Velocities[I];
			const float DtSq = Dt * Dt;
			const FVector3f Drift = X + FVector3f(V.X, V.Y, V.Z) * Dt;
			Inertia[I] = Drift + Gravity * DtSq;
			const FVector3f Init = Drift + Gravity * (DtSq * FMath::Clamp(V.W, 0.0f, 1.0f));
			Positions[I] = FVector4f(Init, XW.W);
		}

		// SolveCS（无接触）：逐色，色内顺序无关；颜色顺序与 GPU 同一规则（对称时奇数次迭代倒着走）
		for (int32 Iteration = 0; Iteration < Iterations; ++Iteration)
		{
			const bool bReverse = Params.bSymmetricSweeps && ((Substep * Iterations + Iteration) & 1) != 0;
			for (int32 Step = 0; Step < Data.ColorRanges.Num(); ++Step)
			{
				const FIntPoint& ColorRange = Data.ColorRanges[bReverse ? Data.ColorRanges.Num() - 1 - Step : Step];
				for (int32 I = ColorRange.X; I < ColorRange.X + ColorRange.Y; ++I)
				{
					const FVector4f XW = Positions[I];
					if (!(XW.W > 0.0f)) continue;
					const FVector3f X(XW.X, XW.Y, XW.Z);
					const FVector3f Xt = Prev[I];
					const float MassOverDtSq = InvDtSq / XW.W;
					FVector3f Force = (X - Inertia[I]) * -MassOverDtSq;
					FCSFleshMat3 H = FCSFleshMat3::Identity(MassOverDtSq);
					FVector3f IntForce = FVector3f::ZeroVector;
					FCSFleshMat3 IntH;

					for (uint32 K = Data.VertexTetOffsets[I]; K < Data.VertexTetOffsets[I + 1]; ++K)
					{
						const uint32 Entry = Data.VertexTetEntries[K];
						const uint32 T = Entry >> 2;
						const uint32 Corner = Entry & 3u;
						const FUintVector4& Ids = Data.Tets[T];
						FVector3f Xs[4] = {
							FVector3f(Positions[Ids.X].X, Positions[Ids.X].Y, Positions[Ids.X].Z),
							FVector3f(Positions[Ids.Y].X, Positions[Ids.Y].Y, Positions[Ids.Y].Z),
							FVector3f(Positions[Ids.Z].X, Positions[Ids.Z].Y, Positions[Ids.Z].Z),
							FVector3f(Positions[Ids.W].X, Positions[Ids.W].Y, Positions[Ids.W].Z),
						};
						FVector3f Ps[4] = { Prev[Ids.X], Prev[Ids.Y], Prev[Ids.Z], Prev[Ids.W] };
						Xs[Corner] = X;
						Ps[Corner] = Xt;
						const FVector4f& R0 = Data.TetRest[T * 3 + 0];
						const FVector4f& R1 = Data.TetRest[T * 3 + 1];
						const FVector4f& R2 = Data.TetRest[T * 3 + 2];
						const float Volume = R0.W;
						const FVector4f& Mat = Params.Materials[FMath::AsUInt(R1.W)];
						const float Mu = Mat.X;
						const float Lambda = Mat.Y;
						const FVector3f E1 = Xs[1] - Xs[0];
						const FVector3f E2 = Xs[2] - Xs[0];
						const FVector3f E3 = Xs[3] - Xs[0];
						const FVector3f F0 = E1 * R0.X + E2 * R1.X + E3 * R2.X;
						const FVector3f F1 = E1 * R0.Y + E2 * R1.Y + E3 * R2.Y;
						const FVector3f F2 = E1 * R0.Z + E2 * R1.Z + E3 * R2.Z;
						FVector3f G;
						if (Corner == 0) G = -(FVector3f(R0.X, R0.Y, R0.Z) + FVector3f(R1.X, R1.Y, R1.Z) + FVector3f(R2.X, R2.Y, R2.Z));
						else if (Corner == 1) G = FVector3f(R0.X, R0.Y, R0.Z);
						else if (Corner == 2) G = FVector3f(R1.X, R1.Y, R1.Z);
						else G = FVector3f(R2.X, R2.Y, R2.Z);
						const FVector3f C0 = FVector3f::CrossProduct(F1, F2);
						const FVector3f C1 = FVector3f::CrossProduct(F2, F0);
						const FVector3f C2 = FVector3f::CrossProduct(F0, F1);
						const float J = FVector3f::DotProduct(F0, C0);
						const float Alpha = Lambda > 0.0f ? 1.0f + Mu / Lambda : 1.0f;
						const FVector3f FG = F0 * G.X + F1 * G.Y + F2 * G.Z;
						const FVector3f DJ = C0 * G.X + C1 * G.Y + C2 * G.Z;

						// 阻尼：Kelvin–Voigt 黏性，按 Green 应变增量 Ê = sym(Fᵀ·dF)（同 CSFlesh_AccumulateTet）
						const FVector3f DE1 = (Xs[1] - Ps[1]) - (Xs[0] - Ps[0]);
						const FVector3f DE2 = (Xs[2] - Ps[2]) - (Xs[0] - Ps[0]);
						const FVector3f DE3 = (Xs[3] - Ps[3]) - (Xs[0] - Ps[0]);
						const FVector3f DF0 = DE1 * R0.X + DE2 * R1.X + DE3 * R2.X;
						const FVector3f DF1 = DE1 * R0.Y + DE2 * R1.Y + DE3 * R2.Y;
						const FVector3f DF2 = DE1 * R0.Z + DE2 * R1.Z + DE3 * R2.Z;
						const float E00 = FVector3f::DotProduct(F0, DF0);
						const float E11 = FVector3f::DotProduct(F1, DF1);
						const float E22 = FVector3f::DotProduct(F2, DF2);
						const float E01 = 0.5f * (FVector3f::DotProduct(F0, DF1) + FVector3f::DotProduct(F1, DF0));
						const float E02 = 0.5f * (FVector3f::DotProduct(F0, DF2) + FVector3f::DotProduct(F2, DF0));
						const float E12 = 0.5f * (FVector3f::DotProduct(F1, DF2) + FVector3f::DotProduct(F2, DF1));
						const float TraceE = E00 + E11 + E22;
						const float LambdaD = FMath::Max(Lambda - Mu, 0.0f);   // 线性化后的 Lamé λ（见 CSFlesh_AccumulateTet）
						const FVector3f SG(
							2.0f * Mu * (E00 * G.X + E01 * G.Y + E02 * G.Z) + LambdaD * TraceE * G.X,
							2.0f * Mu * (E01 * G.X + E11 * G.Y + E12 * G.Z) + LambdaD * TraceE * G.Y,
							2.0f * Mu * (E02 * G.X + E12 * G.Y + E22 * G.Z) + LambdaD * TraceE * G.Z);
						const float DampingOverDt = Mat.Z * InvDt;
						const float GG = FVector3f::DotProduct(G, G);

						IntForce -= (FG * Mu + DJ * (Lambda * (J - Alpha))) * Volume;
						IntForce -= (F0 * SG.X + F1 * SG.Y + F2 * SG.Z) * (DampingOverDt * Volume);
						FCSFleshMat3 HT = FCSFleshMat3::Identity(Mu * GG);
						HT += FCSFleshMat3::Outer(DJ, DJ) * Lambda;
						IntH += HT * Volume;
						FCSFleshMat3 HD = FCSFleshMat3::Outer(F0, F0) * (Mu * GG);
						HD += FCSFleshMat3::Outer(F1, F1) * (Mu * GG);
						HD += FCSFleshMat3::Outer(F2, F2) * (Mu * GG);
						HD += FCSFleshMat3::Outer(FG, FG) * (Mu + LambdaD);
						IntH += HD * (DampingOverDt * Volume);
					}

					// 外力（地面 / 墙；重力已在惯性目标里）
					FVector3f ExtForce = FVector3f::ZeroVector;
					FCSFleshMat3 ExtH;
					for (const FVector4f& Plane : PlaneRows)
					{
						const FVector3f Normal(Plane.X, Plane.Y, Plane.Z);
						const float Dist = FVector3f::DotProduct(Normal, X) - Plane.W;
						if (!(Dist < Params.ContactRadius)) continue;
						const float Depth = Params.ContactRadius - Dist;
						const FCSFleshMat3 NN = FCSFleshMat3::Outer(Normal, Normal);
						const FVector3f U = X - Xt;
						const FVector3f UT = U - Normal * FVector3f::DotProduct(Normal, U);
						const float S = CSFlesh_FrictionScale(Params.GroundFriction, Params.GroundStiffness * Depth, UT.Length(), FrictionEps);
						ExtForce += Normal * (Params.GroundStiffness * Depth) - UT * S;
						ExtH += NN * Params.GroundStiffness;
						FCSFleshMat3 T = FCSFleshMat3::Identity(S);
						T += NN * -S;
						ExtH += T;
					}
					Force += IntForce + ExtForce;
					H += IntH;
					H += ExtH;

					FVector3f XNew = X;
					FVector3f Delta;
					if (CSFlesh_Solve3x3(H, Force, Delta))
					{
						XNew = X + Delta;
						if (XNew.ContainsNaN() || XNew.GetAbsMax() >= 1e30f) XNew = X;
					}
					Positions[I] = FVector4f(XNew, XW.W);
					if (Iteration == Iterations - 1)
					{
						const FVector3f Moved = XNew - X;
						Allowed[I] = Gravity * (1.0f / XW.W) + (ExtForce - ExtH * Moved) - (Force - H * Moved);
					}
				}
			}
		}

		// MomentumReduceCS：同一算法（速度补到「上一步 + h × 允许的冲量」）
		TArray<FVector3d> Corrections;
		Corrections.Init(FVector3d::ZeroVector, Data.NumBodies * 3);
		if (Params.bConserveMomentum)
		{
			for (int32 Body = 0; Body < Data.NumBodies; ++Body)
			{
				const uint32 Begin = Data.BodyParticleOffsets[Body];
				const uint32 End = Data.BodyParticleOffsets[Body + 1];
				double Mass = 0.0;
				FVector3d MX = FVector3d::ZeroVector, MXt = FVector3d::ZeroVector, PNew = FVector3d::ZeroVector;
				FVector3d POld = FVector3d::ZeroVector, Force = FVector3d::ZeroVector;
				for (uint32 K = Begin; K < End; ++K)
				{
					const uint32 P = Data.BodyParticles[K];
					const FVector4f XW = Positions[P];
					if (!(XW.W > 0.0f)) continue;
					const double M = 1.0 / double(XW.W);
					const FVector3d X(XW.X, XW.Y, XW.Z);
					Mass += M;
					MX += X * M;
					MXt += FVector3d(Prev[P]) * M;
					PNew += (X - FVector3d(Prev[P])) * (M * InvDt);
					POld += FVector3d(Velocities[P].X, Velocities[P].Y, Velocities[P].Z) * M;
					Force += FVector3d(Allowed[P]);
				}
				if (!(Mass > 0.0)) continue;
				const FVector3d Center = MX / Mass;
				const FVector3d CenterT = MXt / Mass;
				FVector3d LNew = FVector3d::ZeroVector, LOld = FVector3d::ZeroVector, Torque = FVector3d::ZeroVector;
				FMatrix InertiaTensor(EForceInit::ForceInitToZero);
				for (uint32 K = Begin; K < End; ++K)
				{
					const uint32 P = Data.BodyParticles[K];
					const FVector4f XW = Positions[P];
					if (!(XW.W > 0.0f)) continue;
					const double M = 1.0 / double(XW.W);
					const FVector3d X(XW.X, XW.Y, XW.Z);
					const FVector3d R = X - Center;
					LNew += FVector3d::CrossProduct(R, (X - FVector3d(Prev[P])) * InvDt) * M;
					LOld += FVector3d::CrossProduct(FVector3d(Prev[P]) - CenterT, FVector3d(Velocities[P].X, Velocities[P].Y, Velocities[P].Z)) * M;
					Torque += FVector3d::CrossProduct(R, FVector3d(Allowed[P]));
					const double RR = R.SquaredLength();
					for (int32 A = 0; A < 3; ++A)
					{
						for (int32 B = 0; B < 3; ++B) InertiaTensor.M[A][B] += M * ((A == B ? RR : 0.0) - R[A] * R[B]);
					}
				}
				const FVector3d DeltaV = (POld + Force * double(Dt) - PNew) / Mass;
				const FVector3d DeltaL = LOld + Torque * double(Dt) - LNew;
				const FVector3d Rows[3] = { FVector3d(InertiaTensor.M[0][0], InertiaTensor.M[0][1], InertiaTensor.M[0][2]),
					FVector3d(InertiaTensor.M[1][0], InertiaTensor.M[1][1], InertiaTensor.M[1][2]), FVector3d(InertiaTensor.M[2][0], InertiaTensor.M[2][1], InertiaTensor.M[2][2]) };
				FVector3d InvRows[3];
				FVector3d DeltaW = FVector3d::ZeroVector;
				if (CSFlesh_Invert3x3(Rows, InvRows))
				{
					DeltaW = FVector3d(FVector3d::DotProduct(InvRows[0], DeltaL), FVector3d::DotProduct(InvRows[1], DeltaL), FVector3d::DotProduct(InvRows[2], DeltaL));
				}
				Corrections[Body * 3 + 0] = DeltaV;
				Corrections[Body * 3 + 1] = DeltaW;
				Corrections[Body * 3 + 2] = Center;
			}
		}

		// UpdateVelocityCS
		const float GravitySq = Gravity.SizeSquared();
		for (int32 I = 0; I < N; ++I)
		{
			const FVector4f XW = Positions[I];
			if (!(XW.W > 0.0f))
			{
				Velocities[I] = FVector4f(0, 0, 0, 0);
				continue;
			}
			const FVector3f Old(Velocities[I].X, Velocities[I].Y, Velocities[I].Z);
			FVector3f V = (FVector3f(XW.X, XW.Y, XW.Z) - Prev[I]) * InvDt;
			if (Params.bConserveMomentum)
			{
				const int32 Body = int32(Data.ParticleBody[I]);
				const FVector3d R = FVector3d(XW.X, XW.Y, XW.Z) - Corrections[Body * 3 + 2];
				V += FVector3f(Corrections[Body * 3 + 0] + FVector3d::CrossProduct(Corrections[Body * 3 + 1], R));
			}
			float Ratio = GravitySq > 0.0f ? FVector3f::DotProduct((V - Old) * InvDt, Gravity) / GravitySq : 0.0f;
			const float Speed = V.Length();
			if (Speed > Params.MaxSpeed) V *= Params.MaxSpeed / Speed;
			if (V.ContainsNaN()) V = FVector3f::ZeroVector;
			if (!(FMath::Abs(Ratio) < 1e30f)) Ratio = 0.0f;
			Velocities[I] = FVector4f(V, Ratio);
		}
	}
	return true;
}
}
