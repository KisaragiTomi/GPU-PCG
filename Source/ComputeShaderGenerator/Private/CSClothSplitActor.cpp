#include "CSClothSplitActor.h"

#include "CSClothCurveSet.h"
#include "CSClothSimComponent.h"
#include "CSClothSimRender.h"     // STAT_CSCloth_* / CSV 类 CSCloth
#include "CSGpuMeshTypes.h"
#include "CSMesh.h"
#include "CSMeshOps.h"
#include "CSMeshRenderComponent.h"
#include "CSStaticMeshAssetSink.h"

#include "Animation/AnimationAsset.h"
#include "Animation/AnimSingleNodeInstance.h"
#include "Async/ParallelFor.h"
#include "BoneWeights.h"          // UE::AnimationCore::InvMaxRawBoneWeightFloat
#include "Components/SceneComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "CoreGlobals.h"          // IsRunningCommandlet / GFrameCounter
#include "Engine/Engine.h"        // GEngine（暂停时视口上的提示）
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Materials/MaterialInterface.h"
#include "MeshDescription.h"
#include "Rendering/ColorVertexBuffer.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkinWeightVertexBuffer.h"
#include "RHIGlobals.h"           // GUsingNullRHI
#include "StaticMeshAttributes.h"
#include "StaticMeshResources.h"
#include "UObject/UnrealType.h"   // FPropertyChangedEvent

namespace
{
// Unity/jumbo 构建共享 TU：file-local 名字一律带 CSClothSplit_ 前缀。
TAutoConsoleVariable<int32> CVarCSClothSplitPreDrivePose(
	TEXT("r.CSCloth.PreDrivePose"),
	1,
	TEXT("1 = 演示 actor 停住 / 起身的动画时间在 Body 自己 tick 之前定好，Body 那次求值就是要的姿势，actor 的 tick 里不再同步重求")
	TEXT("（游戏线程每帧省一次骨骼求值）；0 = 照旧在 actor 的 tick 里重求（对照用）。两边姿势逐位相同。"),
	ECVF_Default);

// ---------------------------------------------------------------- 暂停 / 单步（CSCloth.Pause、CSCloth.Step、CSCloth.PauseAt）
// 演示在编辑器视口里一直播，没有 PIE 的暂停键。同一引擎帧里第一次问 CSClothPause::Advance 时定下这一帧走不走，之后的 actor、
// 布料组件拿同一个答案（布料组件排在 actor 之后 tick）。状态只在内存里。
struct FCSClothSplitPauseState
{
	bool bPaused = false;
	int32 PendingSteps = 0;              // 暂停中还要往前走几帧（每帧 1/60 s）
	int32 PauseAtFrame = -1;             // ≥ 0：时间轴走到这一帧（60 fps，重播后）就停；等着的时候每帧固定走 1/60 s
	bool bReplayRequested = false;       // CSCloth.PauseAt：下一帧所有 ACSClothSplitActor 从头重播
	uint64 DecidedFrame = MAX_uint64;    // 这一帧的答案是哪一帧定的（GFrameCounter）
	bool bAdvance = true;
	bool bFixedStep = false;
	bool bReplayFrame = false;
	double LastTime = -1.0;              // 最近一次报上来的时间轴（秒），日志与视口提示用
	TWeakObjectPtr<const UObject> LastOwner;
};

FCSClothSplitPauseState& CSClothSplit_PauseState()
{
	static FCSClothSplitPauseState State;
	return State;
}

constexpr float CSClothSplit_PauseStepSeconds = 1.0f / 60.0f;
constexpr uint64 CSClothSplit_PauseMessageKey = 0x43534C4F5448ull;   // "CSLOTH"：视口提示按它原地替换

FString CSClothSplit_PauseWhere()
{
	const FCSClothSplitPauseState& State = CSClothSplit_PauseState();
	if (State.LastTime < 0.0) return FString();
	const UObject* Owner = State.LastOwner.Get();
	return FString::Printf(TEXT("%s 第 %d 帧（%.3f s，Houdini %.1f）"), Owner ? *Owner->GetName() : TEXT(""),
		int32(FMath::RoundToDouble(State.LastTime * 60.0)), State.LastTime, 1001.0 + State.LastTime * 24.0);
}

FAutoConsoleCommand CSClothSplit_PauseCommand(
	TEXT("CSCloth.Pause"),
	TEXT("暂停 / 继续所有 CS Cloth 的模拟：布、流体、ACSClothSplitActor 的时间轴与 Body 的动画一起停，视口照常画、镜头能动。")
	TEXT("不带参数 = 切换，1 = 暂停，0 = 继续。"),
	FConsoleCommandWithArgsDelegate::CreateLambda([](const TArray<FString>& Args)
	{
		FCSClothSplitPauseState& State = CSClothSplit_PauseState();
		State.bPaused = Args.Num() > 0 ? FCString::Atoi(*Args[0]) != 0 : !State.bPaused;
		State.PendingSteps = 0;
		State.PauseAtFrame = -1;
		State.bReplayRequested = false;
		UE_LOG(LogCSCloth, Display, TEXT("[CSClothPause] %s %s"), State.bPaused ? TEXT("暂停") : TEXT("继续"), *CSClothSplit_PauseWhere());
	}));

FAutoConsoleCommand CSClothSplit_StepCommand(
	TEXT("CSCloth.Step"),
	TEXT("暂停并往前走 N 帧（默认 1；每帧固定 1/60 s，同录像），走完停住。"),
	FConsoleCommandWithArgsDelegate::CreateLambda([](const TArray<FString>& Args)
	{
		FCSClothSplitPauseState& State = CSClothSplit_PauseState();
		const int32 Frames = Args.Num() > 0 ? FMath::Max(FCString::Atoi(*Args[0]), 1) : 1;
		State.bPaused = true;
		State.PauseAtFrame = -1;
		State.bReplayRequested = false;
		State.PendingSteps += Frames;
		UE_LOG(LogCSCloth, Display, TEXT("[CSClothPause] 往前走 %d 帧，从 %s"), Frames, *CSClothSplit_PauseWhere());
	}));

FAutoConsoleCommand CSClothSplit_PauseAtCommand(
	TEXT("CSCloth.PauseAt"),
	TEXT("所有 ACSClothSplitActor 从头重播，每帧固定走 1/60 s（同录像），走到第 N 帧（60 fps，重播后；Houdini 帧 = 1001 + N / 2.5）停住。")
	TEXT("N 要小于循环长度 × 60（RunSplit 270）。-1 取消。"),
	FConsoleCommandWithArgsDelegate::CreateLambda([](const TArray<FString>& Args)
	{
		FCSClothSplitPauseState& State = CSClothSplit_PauseState();
		if (Args.Num() == 0)
		{
			UE_LOG(LogCSCloth, Display, TEXT("[CSClothPause] 用法：CSCloth.PauseAt <帧>（60 fps，重播后），-1 取消"));
			return;
		}
		const int32 Frame = FCString::Atoi(*Args[0]);
		State.PendingSteps = 0;
		if (Frame < 0)
		{
			State.PauseAtFrame = -1;
			State.bReplayRequested = false;
			UE_LOG(LogCSCloth, Display, TEXT("[CSClothPause] 取消「停在某一帧」"));
			return;
		}
		State.PauseAtFrame = Frame;
		State.bReplayRequested = true;
		State.bPaused = false;
		UE_LOG(LogCSCloth, Display, TEXT("[CSClothPause] 从头重播，停在第 %d 帧（%.3f s，Houdini %.1f）"), Frame, Frame / 60.0, 1001.0 + Frame / 2.5);
	}));

/** 暂停系统在管时间时 Body 的动画不自己走：外部控制 tick、不放行更新（ShouldTickAnimation 返回 false），骨骼照样按当前时间刷新。
 *  不用 bPauseAnims：编辑器 world 里 bUpdateAnimationInEditor 的 Body 在 ShouldTickPose 里绕过它，照样按引擎的 dt 播（2026-11-27 实测：
 *  停在第 120 帧以后 Body 的动画时间 1.5 s 里从 3.99 走到 4.6）。交还时只放开这里接管的那些。 */
void CSClothSplit_HoldBodyClock(USkeletalMeshComponent* Body, bool bHold)
{
	static TSet<TWeakObjectPtr<USkeletalMeshComponent>> Held;
	if (!Body) return;
	if (bHold)
	{
		if (!Body->IsUsingExternalTickRateControl())
		{
			Body->EnableExternalTickRateControl(true);
			Body->EnableExternalUpdate(false);
			Held.Add(Body);
		}
	}
	else if (Held.Remove(Body) > 0)
	{
		Body->EnableExternalTickRateControl(false);
	}
}

/** 暂停系统在管时间时 Body 的动画由 actor 推：单节点动画往前走 Seconds × 播放速度（循环的绕回，不循环的夹在两头），当场求骨骼。
 *  停住 / 起身那条路（DriveHeldPose）随后照样按自己的时间设，播放速度是 0 时这里不动。 */
void CSClothSplit_StepBodyAnimation(USkeletalMeshComponent* Body, float Seconds)
{
	UAnimSingleNodeInstance* Single = Body ? Body->GetSingleNodeInstance() : nullptr;
	if (!Single || Single->GetPlayRate() == 0.0f) return;
	const float Length = Single->GetLength();
	float Time = Single->GetCurrentTime() + Seconds * Single->GetPlayRate();
	if (Single->IsLooping() && Length > 0.0f)
	{
		Time = FMath::Fmod(Time, Length);
		if (Time < 0.0f) Time += Length;
	}
	else
	{
		Time = FMath::Clamp(Time, 0.0f, FMath::Max(Length, 0.0f));
	}
	Single->SetPosition(Time, false);
	Body->TickAnimation(0.0f, false);
	Body->RefreshBoneTransforms();
}

/** CSClothSplit_MergePieces 的结果（日志与测试用）。长度是沿长轴的跨度（cm）。 */
struct FCSClothSplit_MergeStats
{
	int32 PiecesBefore = 0;
	int32 PiecesMerged = 0;
	int32 Chains = 0;
	double MergedAreaFraction = 0.0;
	double MeanChainLength = 0.0;
	double MeanPieceLength = 0.0;
};

/**
 * 把一部分碎片沿各自的长轴串成长的大块（ACSClothSplitActor::PieceMergeFraction）：从随机挑的一块起，两头轮流接上与它共切口、
 * 大致顺着整条走向（夹角 < 70°）的邻块，最多 MaxChain 块一条，串够 MergeFraction（按带锚点的块数）为止。
 * 串在一起的块：同一个焊接键 —— 切口两侧位置相同的顶点 setup 时焊成一个粒子，几块连成一片布（块随机数 setup 按连通块算，收回快慢、
 * 晚到与停层自然按一块算）；绳长的随机数（AnchorParams.y）换成代表块的；拉回的先后（StripCoords 的 c）按块的整体错开换成代表块的，
 * 块内的先后不动。
 * 只认焊接键 = 块号的绑定（Shatter 碎片）；两头都在一条里的胶对去掉。Mesh 只读位置与三角。
 */
FCSClothSplit_MergeStats CSClothSplit_MergePieces(const FCSGpuMeshCPUData& Mesh, FCSClothVertexBinding& Binding, float MergeFraction,
	int32 MaxChain, int32 Seed)
{
	FCSClothSplit_MergeStats Stats;
	const int32 NumVertices = Mesh.Positions.Num();
	if (NumVertices == 0 || Binding.WeldKeys.Num() != NumVertices || Binding.AnchorParams.Num() != NumVertices) return Stats;

	// 块：焊接键 → 块下标。
	TMap<uint32, int32> PieceOfKey;
	TArray<int32> PieceOfVertex;
	TArray<uint32> PieceKey;
	PieceOfVertex.SetNumUninitialized(NumVertices);
	for (int32 V = 0; V < NumVertices; ++V)
	{
		const uint32 Key = Binding.WeldKeys[V];
		const int32* Found = PieceOfKey.Find(Key);
		PieceOfVertex[V] = Found ? *Found : PieceOfKey.Add(Key, PieceKey.Add(Key));
	}
	const int32 NumPieces = PieceKey.Num();
	Stats.PiecesBefore = NumPieces;
	if (NumPieces < 2 || MaxChain < 2 || !(MergeFraction > 0.0f)) return Stats;

	// 每块：代表顶点、带不带锚点（有锚点源；AnchorParams.w 这时还是 0，setup 才按焊好的连通块填 1 + 块随机数）、重心、协方差（长轴）、面积。
	TArray<int32> FirstVertex;
	TArray<int32> Count;
	TArray<FVector> Center;
	TArray<bool> bAnchored;
	FirstVertex.Init(INDEX_NONE, NumPieces);
	Count.SetNumZeroed(NumPieces);
	Center.SetNumZeroed(NumPieces);
	const bool bSources = Binding.AnchorSources.Num() == NumVertices;
	bAnchored.Init(!bSources, NumPieces);
	for (int32 V = 0; V < NumVertices; ++V)
	{
		const int32 P = PieceOfVertex[V];
		if (FirstVertex[P] == INDEX_NONE) FirstVertex[P] = V;
		++Count[P];
		Center[P] += FVector(Mesh.Positions[V]);
		if (bSources && Binding.AnchorSources[V].X != INDEX_NONE) bAnchored[P] = true;
	}
	for (int32 P = 0; P < NumPieces; ++P) Center[P] /= double(FMath::Max(Count[P], 1));
	TArray<double> Cov;
	Cov.SetNumZeroed(NumPieces * 6);
	for (int32 V = 0; V < NumVertices; ++V)
	{
		const int32 P = PieceOfVertex[V];
		const FVector D = FVector(Mesh.Positions[V]) - Center[P];
		double* C = &Cov[P * 6];
		C[0] += D.X * D.X; C[1] += D.X * D.Y; C[2] += D.X * D.Z; C[3] += D.Y * D.Y; C[4] += D.Y * D.Z; C[5] += D.Z * D.Z;
	}
	TArray<FVector> Axis;
	Axis.SetNumUninitialized(NumPieces);
	for (int32 P = 0; P < NumPieces; ++P)
	{
		// 幂迭代取最大特征向量。
		const double* C = &Cov[P * 6];
		FVector A = FVector(1.0, 0.618, 0.382).GetSafeNormal();
		for (int32 Iteration = 0; Iteration < 16; ++Iteration)
		{
			const FVector Next(C[0] * A.X + C[1] * A.Y + C[2] * A.Z, C[1] * A.X + C[3] * A.Y + C[4] * A.Z, C[2] * A.X + C[4] * A.Y + C[5] * A.Z);
			if (Next.SizeSquared() < 1e-12) break;
			A = Next.GetSafeNormal();
		}
		Axis[P] = A;
	}
	TArray<double> Area;
	Area.SetNumZeroed(NumPieces);
	for (int32 I = 0; I + 2 < Mesh.Indices.Num(); I += 3)
	{
		const uint32 I0 = Mesh.Indices[I], I1 = Mesh.Indices[I + 1], I2 = Mesh.Indices[I + 2];
		if (I0 >= uint32(NumVertices) || I1 >= uint32(NumVertices) || I2 >= uint32(NumVertices)) continue;
		const FVector A(Mesh.Positions[I0]), B(Mesh.Positions[I1]), C(Mesh.Positions[I2]);
		Area[PieceOfVertex[I0]] += 0.5 * FVector::CrossProduct(B - A, C - A).Size();
	}

	// 邻块：位置（0.01 cm 格）相同、块不同的顶点 —— 切口两侧各一份，数值逐位相同。共用的顶点数近似切口长度。
	TArray<TMap<int32, int32>> Neighbors;
	Neighbors.SetNum(NumPieces);
	{
		TMap<FIntVector, TArray<int32, TInlineAllocator<4>>> PiecesAt;
		PiecesAt.Reserve(NumVertices);
		for (int32 V = 0; V < NumVertices; ++V)
		{
			const FVector3f& X = Mesh.Positions[V];
			const FIntVector Cell(FMath::RoundToInt(X.X * 100.0f), FMath::RoundToInt(X.Y * 100.0f), FMath::RoundToInt(X.Z * 100.0f));
			TArray<int32, TInlineAllocator<4>>& Here = PiecesAt.FindOrAdd(Cell);
			const int32 P = PieceOfVertex[V];
			if (Here.Contains(P)) continue;
			for (const int32 Q : Here)
			{
				++Neighbors[P].FindOrAdd(Q);
				++Neighbors[Q].FindOrAdd(P);
			}
			Here.Add(P);
		}
	}

	// 串：随机的起点，两头轮流往外接邻块，每次挑接上以后整条两端离得最远的那块 —— 串出来是长条，不是一团。
	// （Shatter 的块是切面之间的一片，邻块多半在块的长轴的垂直方向上，按「顺着长轴」挑几乎挑不到，2026-11-30 实测 272 块一块都没串上。）
	// 串够 MergeFraction 的布（按面积）为止：按块数串 40% 时串上的多是大块，面积占了六成（2026-11-30 实测）。
	TArray<int32> Order;
	double AnchoredArea = 0.0;
	for (int32 P = 0; P < NumPieces; ++P)
	{
		if (!bAnchored[P]) continue;
		Order.Add(P);
		AnchoredArea += Area[P];
	}
	FRandomStream Random(Seed);
	for (int32 I = Order.Num() - 1; I > 0; --I) Order.Swap(I, Random.RandRange(0, I));
	const double TargetArea = double(FMath::Clamp(MergeFraction, 0.0f, 1.0f)) * AnchoredArea;
	double MergedArea = 0.0;
	constexpr int32 MinShared = 2;
	TArray<int32> ChainOf;
	ChainOf.Init(INDEX_NONE, NumPieces);
	TArray<TArray<int32>> Chains;
	for (const int32 Start : Order)
	{
		if (MergedArea >= TargetArea) break;
		if (ChainOf[Start] != INDEX_NONE) continue;
		TArray<int32> Chain = { Start };
		bool bGrow[2] = { true, true };
		while (Chain.Num() < MaxChain && (bGrow[0] || bGrow[1]))
		{
			for (int32 Side = 0; Side < 2 && Chain.Num() < MaxChain; ++Side)
			{
				if (!bGrow[Side]) continue;
				const int32 End = Side == 0 ? Chain.Last() : Chain[0];
				const int32 Other = Side == 0 ? Chain[0] : Chain.Last();
				const double Reach = FVector::Dist(Center[End], Center[Other]);
				int32 Best = INDEX_NONE;
				double BestScore = Reach;
				for (const TPair<int32, int32>& Neighbor : Neighbors[End])
				{
					const int32 Q = Neighbor.Key;
					if (Neighbor.Value < MinShared || ChainOf[Q] != INDEX_NONE || !bAnchored[Q] || Chain.Contains(Q)) continue;
					// 一块的时候还没有走向：接共用切口最长的那块（分数按切口长度，只要接得上就行）。
					const double Score = Chain.Num() == 1 ? Reach + double(Neighbor.Value) : FVector::Dist(Center[Q], Center[Other]);
					if (Score > BestScore)
					{
						BestScore = Score;
						Best = Q;
					}
				}
				if (Best == INDEX_NONE)
				{
					bGrow[Side] = false;
					continue;
				}
				if (Side == 0) Chain.Add(Best);
				else Chain.Insert(Best, 0);
			}
		}
		if (Chain.Num() < 2) continue;
		for (const int32 P : Chain)
		{
			ChainOf[P] = Chains.Num();
			MergedArea += Area[P];
		}
		Stats.PiecesMerged += Chain.Num();
		Chains.Add(MoveTemp(Chain));
	}
	Stats.Chains = Chains.Num();
	if (Chains.Num() == 0)
	{
		int32 Links = 0;
		for (const TMap<int32, int32>& Map : Neighbors) Links += Map.Num();
		UE_LOG(LogCSCloth, Warning, TEXT("[CSClothSplit] merge found no chain: %d pieces, %d neighbour links (shared-vertex pairs across cuts)."), NumPieces, Links / 2);
		return Stats;
	}

	// 每块拉回先后的整体错开（Shatter：c = 块内坐标 × 系数 + 每块的 offsetnoise，块内坐标从 0 起）= 块内 c 的最小值。
	const bool bStrip = Binding.StripCoords.Num() == NumVertices;
	TArray<float> StripOffset;
	if (bStrip)
	{
		StripOffset.Init(TNumericLimits<float>::Max(), NumPieces);
		for (int32 V = 0; V < NumVertices; ++V)
		{
			const float S = FMath::Abs(Binding.StripCoords[V]);
			if (S >= 1.0f) StripOffset[PieceOfVertex[V]] = FMath::Min(StripOffset[PieceOfVertex[V]], S - 1.0f);
		}
	}

	// 改写：焊接键、块随机数、拉回先后。顺带量每条沿走向的跨度。
	TArray<FVector> ChainAxis;
	TArray<FVector2D> ChainRange;
	ChainAxis.SetNumUninitialized(Chains.Num());
	ChainRange.Init(FVector2D(TNumericLimits<double>::Max(), TNumericLimits<double>::Lowest()), Chains.Num());
	for (int32 C = 0; C < Chains.Num(); ++C)
	{
		const FVector Span = Center[Chains[C].Last()] - Center[Chains[C][0]];
		ChainAxis[C] = Span.SizeSquared() > 1.0 ? Span.GetSafeNormal() : Axis[Chains[C][0]];
	}
	for (int32 V = 0; V < NumVertices; ++V)
	{
		const int32 P = PieceOfVertex[V];
		const int32 C = ChainOf[P];
		if (C == INDEX_NONE) continue;
		const int32 Lead = Chains[C][0];
		const FVector4f& LeadParams = Binding.AnchorParams[FirstVertex[Lead]];
		Binding.WeldKeys[V] = PieceKey[Lead];
		// 绳长的随机数（Shatter：每块一个）换成代表块的；块随机数（w）setup 按焊好的连通块自己算，一条长布自然只有一个。
		Binding.AnchorParams[V].Y = LeadParams.Y;
		if (bStrip)
		{
			float& S = Binding.StripCoords[V];
			if (FMath::Abs(S) >= 1.0f && StripOffset[P] < TNumericLimits<float>::Max() && StripOffset[Lead] < TNumericLimits<float>::Max())
			{
				const float Coord = FMath::Max(FMath::Abs(S) - 1.0f - StripOffset[P] + StripOffset[Lead], 0.0f);
				S = (S < 0.0f ? -1.0f : 1.0f) * (1.0f + Coord);
			}
		}
		const double Along = FVector::DotProduct(FVector(Mesh.Positions[V]), ChainAxis[C]);
		ChainRange[C].X = FMath::Min(ChainRange[C].X, Along);
		ChainRange[C].Y = FMath::Max(ChainRange[C].Y, Along);
	}
	if (Binding.GluePairs.Num() > 0)
	{
		const bool bEarly = Binding.GlueEarly.Num() == Binding.GluePairs.Num();
		for (int32 G = Binding.GluePairs.Num() - 1; G >= 0; --G)
		{
			const FIntPoint Pair = Binding.GluePairs[G];
			if (!Binding.WeldKeys.IsValidIndex(Pair.X) || !Binding.WeldKeys.IsValidIndex(Pair.Y)) continue;
			if (Binding.WeldKeys[Pair.X] != Binding.WeldKeys[Pair.Y]) continue;
			Binding.GluePairs.RemoveAtSwap(G);
			if (bEarly) Binding.GlueEarly.RemoveAtSwap(G);
		}
	}

	// 统计：并进去的面积占带锚点的布多少、每条与没并的块各自沿长轴的平均跨度。
	Stats.MergedAreaFraction = AnchoredArea > 0.0 ? MergedArea / AnchoredArea : 0.0;
	for (const FVector2D& Range : ChainRange) Stats.MeanChainLength += (Range.Y - Range.X) / double(ChainRange.Num());
	TArray<FVector2D> PieceRange;
	PieceRange.Init(FVector2D(TNumericLimits<double>::Max(), TNumericLimits<double>::Lowest()), NumPieces);
	for (int32 V = 0; V < NumVertices; ++V)
	{
		const int32 P = PieceOfVertex[V];
		if (ChainOf[P] != INDEX_NONE || !bAnchored[P]) continue;
		const double Along = FVector::DotProduct(FVector(Mesh.Positions[V]), Axis[P]);
		PieceRange[P].X = FMath::Min(PieceRange[P].X, Along);
		PieceRange[P].Y = FMath::Max(PieceRange[P].Y, Along);
	}
	int32 Unmerged = 0;
	for (int32 P = 0; P < NumPieces; ++P)
	{
		if (ChainOf[P] != INDEX_NONE || !bAnchored[P] || PieceRange[P].Y < PieceRange[P].X) continue;
		Stats.MeanPieceLength += PieceRange[P].Y - PieceRange[P].X;
		++Unmerged;
	}
	Stats.MeanPieceLength /= double(FMath::Max(Unmerged, 1));
	return Stats;
}
}

bool CSClothPause::Advance(float& InOutDeltaSeconds)
{
	FCSClothSplitPauseState& State = CSClothSplit_PauseState();
	if (State.DecidedFrame != GFrameCounter)
	{
		State.DecidedFrame = GFrameCounter;
		State.bReplayFrame = State.bReplayRequested;
		State.bReplayRequested = false;
		State.bFixedStep = State.bPaused || State.PauseAtFrame >= 0;
		if (State.bReplayFrame)
		{
			State.bAdvance = false;
		}
		else if (State.bPaused)
		{
			State.bAdvance = State.PendingSteps > 0;
			if (State.bAdvance) --State.PendingSteps;
		}
		else
		{
			State.bAdvance = true;
		}
	}
	if (State.bAdvance && State.bFixedStep) InOutDeltaSeconds = CSClothSplit_PauseStepSeconds;
	return State.bAdvance;
}

bool CSClothPause::IsEngaged()
{
	const FCSClothSplitPauseState& State = CSClothSplit_PauseState();
	return State.bPaused || State.PauseAtFrame >= 0;
}

bool CSClothPause::IsReplayFrame()
{
	const FCSClothSplitPauseState& State = CSClothSplit_PauseState();
	return State.DecidedFrame == GFrameCounter && State.bReplayFrame;
}

void CSClothPause::NotifyTimeline(const UObject* Owner, double Before, double After)
{
	FCSClothSplitPauseState& State = CSClothSplit_PauseState();
	State.LastTime = After;
	State.LastOwner = Owner;
	if (State.PauseAtFrame >= 0)
	{
		// 固定 1/60 s 的步长下时间轴正好落在帧上；按半帧判越过，不怕累加的舍入。
		const double Target = (double(State.PauseAtFrame) - 0.5) / 60.0;
		if (Before < Target && After >= Target)
		{
			State.bPaused = true;
			State.PauseAtFrame = -1;
			State.PendingSteps = 0;
			UE_LOG(LogCSCloth, Display, TEXT("[CSClothPause] 停在 %s"), *CSClothSplit_PauseWhere());
		}
	}
	if (State.bPaused && GEngine)
	{
		GEngine->AddOnScreenDebugMessage(CSClothSplit_PauseMessageKey, 0.25f, FColor(255, 200, 80),
			FString::Printf(TEXT("CSCloth 暂停 · %s · CSCloth.Pause 继续 · CSCloth.Step 单步"), *CSClothSplit_PauseWhere()));
	}
}

void FCSClothSplitPoseTickFunction::ExecuteTick(float DeltaTime, ELevelTick TickType, ENamedThreads::Type CurrentThread,
	const FGraphEventRef& MyCompletionGraphEvent)
{
	// 同 FActorTickFunction：只在编辑器视口里 tick 时，看 actor 要不要在那里 tick。
	if (!IsValid(Target) || Target->IsUnreachable()) return;
	if (TickType == LEVELTICK_ViewportsOnly && !Target->ShouldTickIfViewportsOnly()) return;
	Target->PreDriveHeldPose();
}

FString FCSClothSplitPoseTickFunction::DiagnosticMessage()
{
	return Target ? Target->GetFullName() + TEXT("[PreDriveHeldPose]") : FString(TEXT("<null>[PreDriveHeldPose]"));
}

FName FCSClothSplitPoseTickFunction::DiagnosticContext(bool bDetailed)
{
	return Target ? Target->GetClass()->GetFName() : NAME_None;
}

void CSClothSkinning::ComputeSkinnedPositions(const FSkeletalMeshLODRenderData& LODData, const FSkinWeightVertexBuffer& Weights,
	TConstArrayView<FMatrix44f> RefToLocals, TArray<FVector3f>& OutPositions)
{
	OutPositions.SetNumUninitialized(int32(LODData.GetNumVertices()));
	const FPositionVertexBuffer& RefPositions = LODData.StaticVertexBuffers.PositionVertexBuffer;
	const int32 MaxInfluences = Weights.GetMaxBoneInfluences();
	for (const FSkelMeshRenderSection& Section : LODData.RenderSections)
	{
		// 逐顶点同引擎的 GetTypedSkinnedVertexPosition<true>：Σ RefToLocal[BoneMap[i]]·p × w，按影响的顺序累加。
		ParallelFor(TEXT("CSClothSkinning.Positions"), int32(Section.NumVertices), 512, [&](int32 Index)
		{
			const uint32 Vertex = Section.BaseVertexIndex + uint32(Index);
			const FVector3f RefPosition = RefPositions.VertexPosition(Vertex);
			FVector3f Skinned = FVector3f::ZeroVector;
			for (int32 Influence = 0; Influence < MaxInfluences; ++Influence)
			{
				const uint16 RawWeight = Weights.GetBoneWeight(Vertex, uint32(Influence));
				if (RawWeight == 0) continue;
				const int32 BoneMapIndex = int32(Weights.GetBoneIndex(Vertex, uint32(Influence)));
				if (!Section.BoneMap.IsValidIndex(BoneMapIndex)) continue;
				const int32 MeshBone = Section.BoneMap[BoneMapIndex];
				if (!RefToLocals.IsValidIndex(MeshBone)) continue;
				const float Weight = float(RawWeight) * UE::AnimationCore::InvMaxRawBoneWeightFloat;
				Skinned += RefToLocals[MeshBone].TransformPosition(RefPosition) * Weight;
			}
			OutPositions[int32(Vertex)] = Skinned;
		});
	}
}

ACSClothSplitActor::ACSClothSplitActor()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = true;
	// 物理之后：Body 本帧的姿态已经求完；布料组件排在本 actor 之后解算（依赖见 PostRegisterAllComponents）。
	PrimaryActorTick.TickGroup = TG_PostPhysics;
	// 定动画时间的那一半排在 Body 之前（骨骼网格组件默认也在物理之前 tick）。
	PoseTickFunction.bCanEverTick = true;
	PoseTickFunction.bStartWithTickEnabled = true;
	PoseTickFunction.TickGroup = TG_PrePhysics;

	USceneComponent* Root = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
	SetRootComponent(Root);

	Body = CreateDefaultSubobject<USkeletalMeshComponent>(TEXT("Body"));
	Body->SetupAttachment(Root);
	Body->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	// 藏起来以后也要接着求姿态：锚点每帧从它的蒙皮位置来。
	Body->VisibilityBasedAnimTickOption = EVisibilityBasedAnimTickOption::AlwaysTickPoseAndRefreshBones;

	RenderComponent = CreateDefaultSubobject<UCSMeshRenderComponent>(TEXT("SplitRender"));
	RenderComponent->SetupAttachment(Root);
	// 布每帧都在变形而变换不动：VSM 的缓存页按变换失效，不标 Always 影子就停在放开那一刻。
	RenderComponent->ShadowCacheInvalidationBehavior = EShadowCacheInvalidationBehavior::Always;

	ClothComponent = CreateDefaultSubobject<UCSClothSimComponent>(TEXT("ClothSim"));
	// Houdini vellumcloth4 / vellumsolver4 / forces 子网的参数（CSClothBandSplit.h 的「模拟」一节）。
	ClothComponent->Gravity = FVector::ZeroVector;          // gravity 0
	ClothComponent->ArealDensity = 0.1f;                    // density 0.1
	ClothComponent->StretchCompliance = 1.0f / 3.0e6f;      // 拉伸刚度 0.0003 × 1e10
	ClothComponent->CompressionCompliance = 1.0e-3f;        // 压缩刚度 1 × 1e3
	// Houdini 的弯曲刚度 3e-8（角度型）几乎为零，条带在那边仍是平的（均匀 1 cm 网格、6 次约束迭代 + 10 次平滑迭代）；
	// 这里的弯曲是跨边距离、每 substep 只解一次，在 LOD 0 原网格上柔度给到 100 时条带在三角尺度上皱成锯齿
	// （2026-10-28 实测），1 是视觉上的折中。
	ClothComponent->BendCompliance = 1.0f;
	// 小白人的边长约 1.3 cm：格距 ≤ 2 cm 的布要 16 个 substep 才拉得住（CSClothSim.h 的 substep 扫描）。
	ClothComponent->Substeps = 16;
	// Jacobi 而不是上色 GS：Houdini 那边 1 substep × 6 次迭代收敛不足，条带被绳和胀缩拉成细长的弧、整体撑成一个大圆罩；
	// 上色 GS 16 × 1 把边长守得很死，条带保持一圈圈的环，堆成一根细柱。Jacobi 的平均修正正好给出那份「拉得动」，
	// 求解也更省（0.45 vs 0.80 ms）。抖动不是它的问题，是场阻力太弱（见 FieldDrag）—— 2026-11-10 对照渲染选定。
	ClothComponent->Solver = ECSClothConstraintSolver::Jacobi;
	// 比 Houdini 的 1.9~2 m 绳、1.9~2 倍胀缩更大：照搬时 UE 里撑出来的圆罩偏小（用户 2026-11-10「膨胀的程度还是太低」）；
	// 绳 3 m 把圆罩放大约 1.5 倍（粒子到身体中心的中位距离 160 → 240 cm），3 倍胀缩让条带更宽、更像帆。
	ClothComponent->AnchorRestLengthRange = FVector2D(290.0, 300.0);
	ClothComponent->ClothRestScaleRange = FVector2D(2.9, 3.0);
	// 每段条带从中点切成两截、用胶粘住，到点（曲线的 GlueBreakFrames）断开再各自收回（用户 2026-11-10）。改它要重烘 BakedSplit。
	Split.bSplitHalves = true;
	// 圆罩胀开以后的收缩全交给收回段（AnchorReturn）：Houdini 的 restlengthchange 通道（AnchorReelIn）从脚往头一层层
	// 收绳、也收布的胀缩，放开 0.6 s 起整体往里缩（中位绳长 294 → 182 cm，到 1.6 s），用户 2026-11-11 不要这段。
	// 组件默认仍是 Houdini 的曲线。
	FRichCurve* ReelIn = ClothComponent->AnchorReelIn.GetRichCurve();
	ReelIn->Reset();
	ReelIn->AddKey(0.0f, 0.0f);
	// 开口时不留下拉长（2026-11-13 起；11-11 曾取 1）。留下拉长把开口那一刻所有边的长度记成新原长，被拉长的斜边从此不再把
	// 条带两边往里拽，条带停在色带原宽、不会像原片那样被拉细（用户 2026-11-13「三角形向两边拉自然会变细」）。取 0 时条带到
	// 第 110 帧细到色带的 0.58 倍，开口那一帧的跳也没了，圆罩大小与收缩时刻不变。当初取 1 是因为圆罩在顶上要停将近 1 s，
	// 拉长的布往回收（用户 2026-11-11「扩散后会有回收的现象」）；现在胀满就收，那段停留没有了。
	ClothComponent->RingOpenStretchKeep = 0.0f;
	// 按时间走的曲线（绳长、刚度、收回、近约束下限、旋涡 / 往外 / 下沉）、三种力的速度、胶与开口的时刻：FallSplit 那一套
	// （CSClothCurveSet.cpp 的键表，帧号同录像 —— 60 fps、第 30 帧放开；每条曲线按用户哪次要求定的写在键表旁）。关卡里的演示 actor
	// 引用同一套键的曲线资产 /Game/ClothSplitDemo/DA_FallSplitCurves（组件的 CurveSet），在编辑器里调它（用户 2026-11-18「创建一个
	// data set 文件……让效果引用这个文件，我要在引擎中调整」）。2026-11-17 按 Houdini Retime 加的效果时钟已经烘进这些曲线，不再变速。
	CSClothFallSplitCurves::Apply(*ClothComponent);
	// 每一块的收回进度用 EaseOut：一开收就最快、越近家越慢（用户 2026-11-16「我希望加速从刚开始收缩的时候就产生」）。收回曲线自己在
	// 第 110 帧从 0 斜率起步，所有块在头 6 帧里一起加速，不会在起点一帧起速。
	ClothComponent->ReturnEase = ECSClothReturnEase::EaseOut;
	// 下限起作用时绳是双边的（组件默认 AnchorNearPush 1）。这边每块收回的快慢不同（AnchorReturnSpeedVariation 3），不夹的话
	// 原片第 43 帧那一刻还有一成的布在 1 m 以外；近约束段里绳长不超过下限的 4 倍，那时都在 80 cm 以内。
	ClothComponent->AnchorNearCeiling = 4.0f;
	// 只留一个旋流（用户 2026-11-18「能不能将力减少？比如现在有 3 个旋流，能不能减少一些」）：绕身体竖轴的旋涡（曲线的 Forces.X，
	// 放开起 20%、第 60–108 帧变强到全速）。rest 时刻的表面旋流（SwirlSpeed，Houdini BackVel 的表面项，原先放开时占八成、第 108 帧
	// 前被旋涡换掉）与近约束段的旋流（NearSwirlSpeed）关掉。
	ClothComponent->SwirlSpeed = 0.0f;
	ClothComponent->NearSwirlSpeed = 0.0f;
	// 同一回（2026-11-19）实测没有作用的两项也关掉：噪声风（popwind）在 FieldDrag 300 下让粒子位置变不到 0.2 cm（中位，p90 0.6）；
	// 放开时的甩速（ReleaseVelocityScale）乘的是锚点速度，而角色放开时停在蹲姿上、锚点不动，开关它逐帧结果完全相同。
	ClothComponent->ReleaseVelocityScale = 0.0f;
	// 胀缩渐入：效果时钟烘进曲线以后按实际时间 0.31 s 走完（原先是效果时间 0.3 s）。
	ClothComponent->ClothRestScaleRampTime = 0.31f;
	// 只用起身那一段（用户 2026-11-12「我在 Houdini 中这个效果只在起身的时候有做，用那个时间开始播放动画，并且在 100 帧后
	// 开始播放起身动画，缩放动画时间让起身动画播放到三分之一的时候收缩恰好结束」）。角色和布料是两段动画（用户 2026-11-13
	// 「角色动画不用改」）：起身的速度固定成那一版算出来的 —— 第 100 帧起、5.4 s 播完（收回段 1.8 s 走完时播到三分之一），
	// 布料收回的节奏怎么改都不带动它。
	bStartOnHoldPose = true;
	StandUpStartTime = 70.0f / 60.0f;
	StandUpSeconds = 1.8f * 3.0f;
	ClothComponent->Damping = 0.1f;                         // 风速为 0 时 vellum 的 winddrag 0.1 就是线性阻尼
	ClothComponent->bUseTethers = false;
	ClothComponent->WindTurbulence = 0.0f;                  // popwind amp 2.05 m/s：关掉（见上，FieldDrag 300 下没有作用）
	ClothComponent->WindTurbulenceScale = 467.0f;           // swirlsize 4.67 m
	ClothComponent->WindTurbulenceSpeed = 1.0f;             // pulselength 1 s
	ClothComponent->WindNormalDrag = 0.17f;                 // airresist 0.17：POP 风是各向同性的
	ClothComponent->WindTangentialDrag = 0.17f;
}

bool ACSClothSplitActor::CanBuild() const
{
	const UWorld* World = GetWorld();
	if (!World || IsTemplate() || IsRunningCommandlet() || GUsingNullRHI) return false;
	return World->WorldType == EWorldType::Editor || World->WorldType == EWorldType::EditorPreview || World->IsGameWorld();
}

void ACSClothSplitActor::PoseBodyAtStart()
{
	// 锚点按 LOD 0 的顶点序取：别的 LOD 顶点不同，也不保证只在 LOD 0 用到的骨骼（手指）被更新。
	Body->SetForcedLOD(1);
#if WITH_EDITOR
	Body->SetUpdateAnimationInEditor(true);
#endif
	if (Animation)
	{
		Body->PlayAnimation(Animation, bLoopAnimation);
		Body->SetPlayRate(PlayRate);
		Body->SetPosition(StartTime, false);
	}
	Body->TickAnimation(0.0f, false);
	Body->RefreshBoneTransforms();
}

bool ACSClothSplitActor::ComputeBodyPositions(TArray<FVector3f>& OutPositions)
{
	FSkeletalMeshRenderData* RenderData = Body ? Body->GetSkeletalMeshRenderData() : nullptr;
	if (!RenderData || !RenderData->LODRenderData.IsValidIndex(0)) return false;
	FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[0];
	FSkinWeightVertexBuffer* Weights = Body->GetSkinWeightBuffer(0);
	if (!Weights || !Weights->GetNeedsCPUAccess() || !LODData.StaticVertexBuffers.PositionVertexBuffer.GetVertexData())
	{
		if (!bWarnedNoCpuData)
		{
			bWarnedNoCpuData = true;
			UE_LOG(LogCSCloth, Warning, TEXT("[CSClothSplit] %s: the skeletal mesh has no CPU copy of its LOD 0 vertices; enable Allow CPU Access on LOD 0."),
				*GetName());
		}
		return false;
	}
	Body->CacheRefToLocalMatrices(CachedRefToLocals);
	CSClothSkinning::ComputeSkinnedPositions(LODData, *Weights, CachedRefToLocals, OutPositions);
	return OutPositions.Num() == int32(LODData.GetNumVertices());
}

bool ACSClothSplitActor::CaptureBody(FCSGpuMeshCPUData& OutSnapshot)
{
	TArray<FVector3f> Positions;
	if (!ComputeBodyPositions(Positions)) return false;

	FSkeletalMeshLODRenderData& LODData = Body->GetSkeletalMeshRenderData()->LODRenderData[0];
	FSkinWeightVertexBuffer& Weights = *Body->GetSkinWeightBuffer(0);
	TArray<FVector3f> TangentXYZ;   // 每顶点 X、Y、Z 三个
	USkeletalMeshComponent::ComputeSkinnedTangentBasis(Body, TangentXYZ, CachedRefToLocals, LODData, Weights);

	const int32 NumVertices = Positions.Num();
	const FTransform ToWorld = Body->GetComponentTransform();
	const FStaticMeshVertexBuffer& VertexBuffer = LODData.StaticVertexBuffers.StaticMeshVertexBuffer;
	const FColorVertexBuffer& Colors = LODData.StaticVertexBuffers.ColorVertexBuffer;
	const int32 NumUVs = FMath::Clamp(int32(VertexBuffer.GetNumTexCoords()), 1, FCSGpuMeshCPUData::MaxTexCoordChannels);
	const bool bTangents = TangentXYZ.Num() == NumVertices * 3;
	const bool bColors = Colors.GetNumVertices() == uint32(NumVertices);

	OutSnapshot.Reset();
	OutSnapshot.NumTexCoordChannels = NumUVs;
	OutSnapshot.Positions.SetNumUninitialized(NumVertices);
	OutSnapshot.Normals.SetNumUninitialized(NumVertices);
	OutSnapshot.Tangents.SetNumUninitialized(NumVertices);
	OutSnapshot.BinormalSigns.SetNumUninitialized(NumVertices);
	for (int32 Channel = 0; Channel < NumUVs; ++Channel) OutSnapshot.TexCoordChannels[Channel].SetNumUninitialized(NumVertices);
	if (bColors) OutSnapshot.Colors.SetNumUninitialized(NumVertices);

	for (int32 Vertex = 0; Vertex < NumVertices; ++Vertex)
	{
		OutSnapshot.Positions[Vertex] = FVector3f(ToWorld.TransformPosition(FVector(Positions[Vertex])));
		const FVector3f X = bTangents ? TangentXYZ[Vertex * 3 + 0] : FVector3f(1.0f, 0.0f, 0.0f);
		const FVector3f Y = bTangents ? TangentXYZ[Vertex * 3 + 1] : FVector3f(0.0f, 1.0f, 0.0f);
		const FVector3f Z = bTangents ? TangentXYZ[Vertex * 3 + 2] : FVector3f(0.0f, 0.0f, 1.0f);
		OutSnapshot.Normals[Vertex] = FVector3f(ToWorld.TransformVectorNoScale(FVector(Z)).GetSafeNormal());
		OutSnapshot.Tangents[Vertex] = FVector3f(ToWorld.TransformVectorNoScale(FVector(X)).GetSafeNormal());
		// 引擎约定：副切线 = cross(TangentZ, TangentX) × 符号。
		OutSnapshot.BinormalSigns[Vertex] = (FVector3f::CrossProduct(Z, X) | Y) < 0.0f ? -1.0f : 1.0f;
		for (int32 Channel = 0; Channel < NumUVs; ++Channel)
		{
			OutSnapshot.TexCoordChannels[Channel][Vertex] = FVector2f(VertexBuffer.GetVertexUV(Vertex, Channel));
		}
		if (bColors) OutSnapshot.Colors[Vertex] = FVector4f(FLinearColor(Colors.VertexColor(Vertex)));
	}

	// 三角：按渲染段收，关掉的段跳过，每三角记下材质槽。
	TArray<uint32> Indices;
	LODData.MultiSizeIndexContainer.GetIndexBuffer(Indices);
	for (const FSkelMeshRenderSection& Section : LODData.RenderSections)
	{
		if (Section.bDisabled) continue;
		for (uint32 Tri = 0; Tri < Section.NumTriangles; ++Tri)
		{
			const int32 Base = int32(Section.BaseIndex + Tri * 3);
			if (Base + 2 >= Indices.Num()) break;
			OutSnapshot.Indices.Append({ Indices[Base + 0], Indices[Base + 1], Indices[Base + 2] });
			OutSnapshot.TriangleMaterialSlots.Add(int32(Section.MaterialIndex));
		}
	}
	for (int32 Slot = 0; Slot < Body->GetNumMaterials(); ++Slot) OutSnapshot.Materials.Add(Body->GetMaterial(Slot));
	OutSnapshot.SourceSpace = FCSGpuMeshCPUData::ESpace::World;
	OutSnapshot.AttrLayout = FCSGpuMeshCPUData::EAttrLayout::PerVertex;
	return OutSnapshot.IsValid();
}

FTransform ACSClothSplitActor::GetAnchorTransform() const
{
	return Body ? Body->GetComponentTransform() : GetActorTransform();
}

void ACSClothSplitActor::PushAnchors()
{
	CSV_SCOPED_TIMING_STAT(CSCloth, SplitPushAnchors);
	if (!ClothComponent || !ClothComponent->HasAnchors()) return;
	if (bGpuAnchorSkinning && ClothComponent->HasAnchorSkinning() && Body)
	{
		Body->CacheRefToLocalMatrices(CachedRefToLocals);
		ClothComponent->SetAnchorBones(CachedRefToLocals, GetAnchorTransform());
		return;
	}
	if (!ComputeBodyPositions(SkinnedPositions)) return;
	ClothComponent->SetAnchorSourcePositions(SkinnedPositions, GetAnchorTransform());
}

bool ACSClothSplitActor::SendAnchorSkinning()
{
	FSkeletalMeshRenderData* RenderData = Body ? Body->GetSkeletalMeshRenderData() : nullptr;
	if (!RenderData || !RenderData->LODRenderData.IsValidIndex(0)) return false;
	FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[0];
	const FSkinWeightVertexBuffer* Weights = Body->GetSkinWeightBuffer(0);
	const FPositionVertexBuffer& RefPositions = LODData.StaticVertexBuffers.PositionVertexBuffer;
	if (!Weights || !Weights->GetNeedsCPUAccess() || !RefPositions.GetVertexData()) return false;
	// 同 CSClothSkinning::ComputeSkinnedPositions 读的那几样：rest 位置、每个影响的骨骼（按所在段的 BoneMap 换成网格骨骼号）与原始权重。
	const int32 NumVertices = int32(LODData.GetNumVertices());
	const int32 MaxInfluences = Weights->GetMaxBoneInfluences();
	if (NumVertices <= 0 || MaxInfluences <= 0) return false;
	TArray<FVector3f> Positions;
	Positions.SetNumZeroed(NumVertices);
	// rest 顶点法线：剥落前布沿身体的法线往外鼓（UCSClothSimComponent::PeelPuffDistance）要它。切线数据不在 CPU 上时不交（不鼓）。
	const FStaticMeshVertexBuffer& RefTangents = LODData.StaticVertexBuffers.StaticMeshVertexBuffer;
	const bool bNormals = RefTangents.GetTangentData() != nullptr && int32(RefTangents.GetNumVertices()) >= NumVertices;
	TArray<FVector3f> Normals;
	if (bNormals) Normals.SetNumZeroed(NumVertices);
	TArray<uint32> Influences;
	Influences.SetNumZeroed(NumVertices * MaxInfluences);
	for (const FSkelMeshRenderSection& Section : LODData.RenderSections)
	{
		for (uint32 Index = 0; Index < Section.NumVertices; ++Index)
		{
			const uint32 Vertex = Section.BaseVertexIndex + Index;
			if (Vertex >= uint32(NumVertices)) break;
			Positions[Vertex] = RefPositions.VertexPosition(Vertex);
			if (bNormals) Normals[Vertex] = FVector3f(RefTangents.VertexTangentZ(Vertex));
			for (int32 Influence = 0; Influence < MaxInfluences; ++Influence)
			{
				const uint16 RawWeight = Weights->GetBoneWeight(Vertex, uint32(Influence));
				if (RawWeight == 0) continue;
				const int32 BoneMapIndex = int32(Weights->GetBoneIndex(Vertex, uint32(Influence)));
				if (!Section.BoneMap.IsValidIndex(BoneMapIndex)) continue;
				Influences[int32(Vertex) * MaxInfluences + Influence] = uint32(Section.BoneMap[BoneMapIndex]) | (uint32(RawWeight) << 16);
			}
		}
	}
	ClothComponent->SetAnchorSkinning(MoveTemp(Positions), MoveTemp(Influences), MaxInfluences, MoveTemp(Normals));
	return true;
}

void ACSClothSplitActor::Restart()
{
	if (!Body || !RenderComponent || !ClothComponent || !CanBuild()) return;
	bRebuildPending = false;
	TimeSinceRestart = 0.0;
	// 任何一步失败都让角色照常可见。
	Body->SetVisibility(true);
	if (!Body->GetSkeletalMeshAsset()) return;

	PoseBodyAtStart();
	FCSGpuMeshCPUData Mesh;
	FCSClothVertexBinding Binding;
	if (!(BakedSplit ? LoadBakedSplit(Mesh, Binding) : BuildSplit(Mesh, Binding))) return;

	// 网格挂在渲染组件下：显存归它，组件销毁时自己还（见 UCSMeshRenderComponent 的类注释）。
	if (!ClothMesh) ClothMesh = NewObject<UCSMesh>(RenderComponent, NAME_None, RF_Transient);
	if (!UCSMeshOps::CopyFromMeshSnapshot(ClothMesh, Mesh))
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSClothSplit] %s: the split mesh did not upload."), *GetName());
		return;
	}
	RenderComponent->MeshMaterial = Material ? Material.Get() : Body->GetMaterial(0);
	RenderComponent->SetGpuMesh(ClothMesh);

	// 地面：跟着本 actor 走的水平面（局部原点、朝上）。关掉就把它摘掉，不碰别人加的碰撞体。
	const int32 GroundIndex = ClothComponent->Colliders.IndexOfByPredicate([this](const FCSClothCollider& Collider)
	{
		return Collider.Type == ECSClothColliderType::Plane && Collider.FollowActor == this;
	});
	if (bGroundPlane)
	{
		FCSClothCollider& Ground = GroundIndex == INDEX_NONE ? ClothComponent->Colliders.AddDefaulted_GetRef() : ClothComponent->Colliders[GroundIndex];
		Ground.Type = ECSClothColliderType::Plane;
		Ground.Center = FVector::ZeroVector;
		Ground.Axis = FVector::UpVector;
		Ground.FollowActor = this;
	}
	else if (GroundIndex != INDEX_NONE)
	{
		ClothComponent->Colliders.RemoveAt(GroundIndex);
	}

	ClothComponent->SetVertexBinding(Binding);
	ClothComponent->SetTargetMesh(ClothMesh);
	if (!ClothComponent->SetupFromMesh(&Mesh)) return;
	if (!bGpuAnchorSkinning || !SendAnchorSkinning()) ClothComponent->ClearAnchorSkinning();
	PushAnchors();
	Body->SetVisibility(false);
}

bool ACSClothSplitActor::BuildSplit(FCSGpuMeshCPUData& OutMesh, FCSClothVertexBinding& OutBinding)
{
	FCSGpuMeshCPUData Snapshot;
	if (!CaptureBody(Snapshot)) return false;
	TArray<FVector> Seeds;
	for (const FVector& Point : Split.SeedPoints) Seeds.Add(GetActorTransform().TransformPosition(Point));
	// 起点与切面主方向写在本 actor 的局部空间里，快照在世界空间。
	FCSClothBandSplitSettings Settings = Split;
	Settings.ShatterAxis = GetActorTransform().TransformVectorNoScale(Split.ShatterAxis);

	// Houdini：remesh2 → CharSplit 链 → attribwrangle18 的 xyzdist 绑回冻结的角色。不重网格时切的就是 LOD 0，
	// 锚点本来就是它的渲染顶点，不必再绑。
	const bool bRemesh = RemeshEdgeLength > 0.0f;
	FCSGpuMeshCPUData Remeshed;
	if (bRemesh && !CSClothBandSplit::Remesh(Snapshot, RemeshEdgeLength, Remeshed)) return false;
	FCSClothBandSplitResult Result;
	if (!CSClothBandSplit::Split(bRemesh ? Remeshed : Snapshot, Settings, Seeds, Result)) return false;
	if (bRemesh && !CSClothBandSplit::BindToSurface(Snapshot, Result.Mesh, Result.Binding)) return false;
	NumPieces = Result.NumPieces;
	NumBands = Result.NumBands;
	OutMesh = MoveTemp(Result.Mesh);
	OutBinding = MoveTemp(Result.Binding);
	return true;
}

bool ACSClothSplitActor::LoadBakedSplit(FCSGpuMeshCPUData& OutMesh, FCSClothVertexBinding& OutBinding)
{
	const UCSClothSplitBakeData* Data = BakedSplit->GetAssetUserData<UCSClothSplitBakeData>();
	const FStaticMeshRenderData* RenderData = BakedSplit->GetRenderData();
	if (!Data || !RenderData || RenderData->LODResources.IsEmpty())
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSClothSplit] %s: %s is not a baked split (no UCSClothSplitBakeData); bake it with BakeSplit."),
			*GetName(), *BakedSplit->GetName());
		return false;
	}
	const FSkeletalMeshRenderData* BodyData = Body->GetSkeletalMeshRenderData();
	const int32 BodyVertices = BodyData && BodyData->LODRenderData.IsValidIndex(0) ? int32(BodyData->LODRenderData[0].GetNumVertices()) : 0;
	if (Data->SourceNumVertices != BodyVertices)
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSClothSplit] %s: %s was baked against %s (%d LOD 0 vertices) but Body has %d; bake it again."),
			*GetName(), *BakedSplit->GetName(), *Data->SourceMesh.ToString(), Data->SourceNumVertices, BodyVertices);
		return false;
	}

	const FStaticMeshLODResources& LOD = RenderData->LODResources[0];
	const FPositionVertexBuffer& Positions = LOD.VertexBuffers.PositionVertexBuffer;
	const FStaticMeshVertexBuffer& Vertices = LOD.VertexBuffers.StaticMeshVertexBuffer;
	const FColorVertexBuffer& Colors = LOD.VertexBuffers.ColorVertexBuffer;
	const int32 IdChannel = Data->VertexIdChannel;
	TArray<uint32> Indices;
	LOD.IndexBuffer.GetCopy(Indices);
	if (!Positions.GetVertexData() || !Vertices.GetTangentData() || !Vertices.GetTexCoordData() || Indices.IsEmpty()
		|| int32(Vertices.GetNumTexCoords()) <= IdChannel)
	{
		UE_LOG(LogCSCloth, Warning, TEXT("[CSClothSplit] %s: %s has no CPU copy of LOD 0 or lost its vertex id channel; enable Allow CPU Access or bake again."),
			*GetName(), *BakedSplit->GetName());
		return false;
	}

	// 烘焙存的是 Body 组件空间：按 Body 现在的变换摆回世界。每个渲染顶点按它那条 UV 里的烘焙顶点号取回自己的绑定。
	const int32 NumVertices = int32(LOD.GetNumVertices());
	const bool bColors = Colors.GetVertexData() && Colors.GetNumVertices() == uint32(NumVertices);
	const FTransform ToWorld = Body->GetComponentTransform();
	OutMesh.Reset();
	OutMesh.Positions.SetNumUninitialized(NumVertices);
	OutMesh.Normals.SetNumUninitialized(NumVertices);
	OutMesh.Tangents.SetNumUninitialized(NumVertices);
	OutMesh.BinormalSigns.SetNumUninitialized(NumVertices);
	OutMesh.TexCoords().SetNumUninitialized(NumVertices);
	if (bColors) OutMesh.Colors.SetNumUninitialized(NumVertices);
	OutBinding = FCSClothVertexBinding();
	OutBinding.WeldKeys.SetNumUninitialized(NumVertices);
	OutBinding.AnchorSources.SetNumUninitialized(NumVertices);
	OutBinding.AnchorWeights.SetNumUninitialized(NumVertices);
	OutBinding.AnchorParams.SetNumUninitialized(NumVertices);
	OutBinding.SwirlDirs.SetNumUninitialized(NumVertices);
	const bool bStripCoords = Data->StripCoords.Num() == Data->AnchorSources.Num();
	if (bStripCoords) OutBinding.StripCoords.SetNumUninitialized(NumVertices);
	for (int32 Vertex = 0; Vertex < NumVertices; ++Vertex)
	{
		const int32 Id = FMath::RoundToInt(Vertices.GetVertexUV(uint32(Vertex), uint32(IdChannel)).X);
		if (!Data->AnchorSources.IsValidIndex(Id))
		{
			UE_LOG(LogCSCloth, Warning, TEXT("[CSClothSplit] %s: vertex %d of %s carries id %d outside the baked data; bake it again."),
				*GetName(), Vertex, *BakedSplit->GetName(), Id);
			return false;
		}
		const FVector4f TangentX = Vertices.VertexTangentX(uint32(Vertex));
		const FVector4f TangentZ = Vertices.VertexTangentZ(uint32(Vertex));
		OutMesh.Positions[Vertex] = FVector3f(ToWorld.TransformPosition(FVector(Positions.VertexPosition(uint32(Vertex)))));
		OutMesh.Normals[Vertex] = FVector3f(ToWorld.TransformVectorNoScale(FVector(FVector3f(TangentZ))).GetSafeNormal());
		OutMesh.Tangents[Vertex] = FVector3f(ToWorld.TransformVectorNoScale(FVector(FVector3f(TangentX))).GetSafeNormal());
		OutMesh.BinormalSigns[Vertex] = TangentZ.W < 0.0f ? -1.0f : 1.0f;
		OutMesh.TexCoords()[Vertex] = Vertices.GetVertexUV(uint32(Vertex), 0);
		if (bColors) OutMesh.Colors[Vertex] = FVector4f(FLinearColor(Colors.VertexColor(uint32(Vertex))));
		OutBinding.WeldKeys[Vertex] = Data->WeldKeys[Id];
		OutBinding.AnchorSources[Vertex] = Data->AnchorSources[Id];
		OutBinding.AnchorWeights[Vertex] = Data->AnchorWeights[Id];
		OutBinding.AnchorParams[Vertex] = Data->AnchorParams[Id];
		OutBinding.SwirlDirs[Vertex] = Data->SwirlDirs[Id];
		if (bStripCoords) OutBinding.StripCoords[Vertex] = Data->StripCoords[Id];
	}
	// 胶：烘焙顶点号的对 → 渲染顶点的对（每个渲染顶点的号互不相同；构建时丢掉的孤立顶点上的胶跟着丢）。
	if (Data->GluePairs.Num() > 0)
	{
		TMap<int32, int32> VertexOfId;
		VertexOfId.Reserve(NumVertices);
		for (int32 Vertex = 0; Vertex < NumVertices; ++Vertex)
		{
			VertexOfId.Add(FMath::RoundToInt(Vertices.GetVertexUV(uint32(Vertex), uint32(IdChannel)).X), Vertex);
		}
		OutBinding.GluePairs.Reserve(Data->GluePairs.Num());
		const bool bEarly = Data->GlueEarly.Num() == Data->GluePairs.Num();
		for (int32 G = 0; G < Data->GluePairs.Num(); ++G)
		{
			const int32* A = VertexOfId.Find(Data->GluePairs[G].X);
			const int32* B = VertexOfId.Find(Data->GluePairs[G].Y);
			if (!A || !B) continue;
			OutBinding.GluePairs.Add(FIntPoint(*A, *B));
			if (bEarly) OutBinding.GlueEarly.Add(Data->GlueEarly[G]);
		}
	}
	OutMesh.Indices = MoveTemp(Indices);
	OutMesh.TriangleMaterialSlots.SetNumZeroed(OutMesh.Indices.Num() / 3);
	for (const FStaticMeshSection& Section : LOD.Sections)
	{
		for (uint32 Triangle = 0; Triangle < Section.NumTriangles; ++Triangle)
		{
			const int32 Index = int32(Section.FirstIndex / 3 + Triangle);
			if (OutMesh.TriangleMaterialSlots.IsValidIndex(Index)) OutMesh.TriangleMaterialSlots[Index] = Section.MaterialIndex;
		}
	}
	for (const FStaticMaterial& StaticMaterial : BakedSplit->GetStaticMaterials()) OutMesh.Materials.Add(StaticMaterial.MaterialInterface);
	OutMesh.SourceSpace = FCSGpuMeshCPUData::ESpace::World;
	OutMesh.AttrLayout = FCSGpuMeshCPUData::EAttrLayout::PerVertex;
	NumBands = Data->NumBands;
	NumPieces = Data->NumPieces;
	NumMergedPieces = 0;
	NumMergedChains = 0;
	if (PieceMergeFraction > 0.0f && PieceMergeChain >= 2)
	{
		// 一部分碎片串成长的大块（只改绑定：焊接键、块随机数、拉回先后），网格本身不动。
		const FCSClothSplit_MergeStats Merge = CSClothSplit_MergePieces(OutMesh, OutBinding, PieceMergeFraction, PieceMergeChain, PieceMergeSeed);
		NumMergedPieces = Merge.PiecesMerged;
		NumMergedChains = Merge.Chains;
		NumPieces = Merge.PiecesBefore - Merge.PiecesMerged + Merge.Chains;
		UE_LOG(LogCSCloth, Log, TEXT("[CSClothSplit] %s: merged %d of %d pieces into %d long pieces (%.0f%% of the cloth area); mean length %.0f cm vs %.0f cm for single pieces."),
			*GetName(), Merge.PiecesMerged, Merge.PiecesBefore, Merge.Chains, Merge.MergedAreaFraction * 100.0, Merge.MeanChainLength, Merge.MeanPieceLength);
	}
	return OutMesh.IsValid();
}

void ACSClothSplitActor::Replay()
{
	if (!ClothMesh || bRebuildPending || !ClothComponent || ClothComponent->IsHalted() || !ClothComponent->IsSimulationReady())
	{
		Restart();
		return;
	}
	TimeSinceRestart = 0.0;
	PoseBodyAtStart();
	// 布回到 setup 时的 rest 姿态（就是 StartTime 那一刻的身体），放开计时归零；网格被改过之类的失效退回重建。
	if (!ClothComponent->ResetToRestPose())
	{
		Restart();
		return;
	}
	PushAnchors();
}

void ACSClothSplitActor::OnConstruction(const FTransform& Transform)
{
	Super::OnConstruction(Transform);
	// 拖动时 OnConstruction 会连着来：只在还没建过或属性改过时重建，挪动 actor 让锚点带着布走。
	if (!ClothMesh || bRebuildPending) Restart();
}

void ACSClothSplitActor::PostRegisterAllComponents()
{
	Super::PostRegisterAllComponents();
	// 每帧：定动画时间（PoseTickFunction）→ Body 求完姿态 → 本 actor 把蒙皮位置交给布料 → 布料解算。会跑多次，AddPrerequisite 去重。
	if (Body)
	{
		Body->PrimaryComponentTick.AddPrerequisite(this, PoseTickFunction);
		AddTickPrerequisiteComponent(Body);
	}
	if (ClothComponent) ClothComponent->AddTickPrerequisiteActor(this);
}

void ACSClothSplitActor::RegisterActorTickFunctions(bool bRegister)
{
	Super::RegisterActorTickFunctions(bRegister);
	// 同 AActor 登记 PrimaryActorTick 的写法。
	if (bRegister)
	{
		if (PoseTickFunction.bCanEverTick)
		{
			PoseTickFunction.Target = this;
			PoseTickFunction.SetTickFunctionEnable(PoseTickFunction.bStartWithTickEnabled || PoseTickFunction.IsTickFunctionEnabled());
			PoseTickFunction.RegisterTickFunction(GetLevel());
		}
	}
	else if (PoseTickFunction.IsTickFunctionRegistered())
	{
		PoseTickFunction.UnRegisterTickFunction();
	}
}

void ACSClothSplitActor::BeginPlay()
{
	Super::BeginPlay();
	// PIE / 运行时的副本不带 transient 的网格过来：在这里建，动画也从头播。
	Restart();
}

void ACSClothSplitActor::Tick(float DeltaSeconds)
{
	SCOPE_CYCLE_COUNTER(STAT_CSCloth_SplitActorTick);
	CSV_SCOPED_TIMING_STAT(CSCloth, SplitActorTick);
	Super::Tick(DeltaSeconds);
	if (!ClothMesh || bRebuildPending)
	{
		Restart();
		return;
	}
	// 暂停 / 单步（CSCloth.Pause、CSCloth.Step、CSCloth.PauseAt）：暂停时时间轴不走、锚点不推，Body 的动画也停（外部控制 tick）；
	// 单步与「停在第 N 帧」那段每帧固定走 1/60 s，Body 的动画由这里按同一步长推。布料组件在本 actor 之后 tick、拿同一个答案。
	float Step = DeltaSeconds;
	const bool bAdvance = CSClothPause::Advance(Step);
	const bool bEngaged = CSClothPause::IsEngaged();
	CSClothSplit_HoldBodyClock(Body, bEngaged);
	if (CSClothPause::IsReplayFrame())
	{
		Replay();
		CSClothPause::NotifyTimeline(this, 0.0, 0.0);
		return;
	}
	if (!bAdvance)
	{
		CSClothPause::NotifyTimeline(this, TimeSinceRestart, TimeSinceRestart);
		return;
	}
	// 时间轴按布料同样的上限走（UCSClothSimComponent::MaxDeltaTime，布料一帧最多模拟这么久）：编辑器卡一下、从后台切回来、窗口
	// 最小化时一帧几百毫秒，不夹的话锚点的平移（RunSplit 的跑动、起跳、前倾）、换原身体、重播都按整段时间往前走，布料只走 1/30 s，
	// 两边从此错开 —— 人一下子往前跳一截，碎片跟不上，换原身体时碎片还散在外面（2026-11-24 实测：编辑器最小化时每 tick 0.333 s，
	// RunSplit 的跑者一 tick 跳 108 cm，一轮 4.5 s 里布料只模拟了 0.45 s、连放开都没到就重播）。Body 的动画仍按引擎的 dt 播，
	// 卡顿那一帧差的只是跑步动作的相位。
	const float MaxStep = ClothComponent ? FMath::Max(ClothComponent->MaxDeltaTime, 0.001f) : Step;
	const float Advanced = FMath::Min(Step, MaxStep);
	const double Before = TimeSinceRestart;
	TimeSinceRestart += Advanced;
	CSClothPause::NotifyTimeline(this, Before, TimeSinceRestart);
	if (LoopPeriod > 0.0f && TimeSinceRestart >= double(LoopPeriod))
	{
		Replay();
		return;
	}
	if (bEngaged) CSClothSplit_StepBodyAnimation(Body, Advanced);
	DriveHeldPose();
	PushAnchors();
}

void ACSClothSplitActor::PreDriveHeldPose()
{
	PreDrivenFrame = MAX_uint64;
	// 这一帧 Tick 要重建的话由它当场摆姿势，这里不碰。
	if (!ClothMesh || bRebuildPending || !CSClothRender::SavingsOn(CVarCSClothSplitPreDrivePose.GetValueOnGameThread())) return;
	float Time = 0.0f;
	if (!ComputeHeldPoseTime(/*bAllowCapture*/ false, Time)) return;
	// 只交时间、不求值：Body 自己接下来那次 tick（播放速度 0，时间不动）就在这一刻求出姿势。
	Body->SetPlayRate(0.0f);
	Body->SetPosition(Time, false);
	PreDrivenFrame = GFrameCounter;
	PreDrivenTime = Time;
	PreDrivenRevision = Body->GetBoneTransformRevisionNumber();
}

void ACSClothSplitActor::DriveHeldPose()
{
	CSV_SCOPED_TIMING_STAT(CSCloth, SplitDrivePose);
	float Time = 0.0f;
	if (!ComputeHeldPoseTime(/*bAllowCapture*/ true, Time)) return;
	// Body 这一帧已经在同一刻求过姿势：PreDriveHeldPose 在它 tick 之前交了同一个时间，之后它的骨骼版本号变了（版本号每帧只在头一次
	// 求值时前进），时间与播放速度也没被别人动过。不满足就照旧当场重求，结果一样。
	const bool bAlreadyPosed = PreDrivenFrame == GFrameCounter && PreDrivenTime == Time
		&& Body->GetPosition() == Time && Body->GetPlayRate() == 0.0f
		&& Body->GetBoneTransformRevisionNumber() != PreDrivenRevision && !Body->IsRunningParallelEvaluation();
	PreDrivenFrame = MAX_uint64;
	if (bAlreadyPosed)
	{
		++NumReusedPoses;
		return;
	}
	Body->SetPlayRate(0.0f);
	Body->SetPosition(Time, false);
	// 当场求骨骼（不给 tick 函数 = 同步求值），PushAnchors 拿到的就是这一帧的姿势。
	Body->TickAnimation(0.0f, false);
	Body->RefreshBoneTransforms();
}

bool ACSClothSplitActor::ComputeHeldPoseTime(bool bAllowCapture, float& OutTime)
{
	if (!bHoldPoseUntilReturn || !Animation || !Body || !ClothComponent) return false;
	if (!ClothComponent->IsReleased())
	{
		ReleaseAnimTime = -1.0f;
		// 只用起身那一段：放开之前就停在开始起身的那一刻。否则放开那一帧之前 Body 自己按 PlayRate 播。
		if (!(bStartOnHoldPose && HoldPoseTime >= 0.0f)) return false;
		OutTime = HoldPoseTime;
		return true;
	}
	// 放开之后动画时间由这里定：先接着播到停住的那一刻，再站起来。
	if (ReleaseAnimTime < 0.0f)
	{
		if (!bAllowCapture) return false;
		ReleaseAnimTime = Body->GetPosition();
	}
	const float Since = ClothComponent->GetTimeSinceRelease();
	const float Hold = FMath::Max(HoldPoseTime >= 0.0f ? HoldPoseTime : ReleaseAnimTime, ReleaseAnimTime);
	const float End = FMath::Max(StandUpEndTime >= 0.0f ? StandUpEndTime : Animation->GetPlayLength(), Hold);
	// 收回曲线：组件引用了曲线资产时是资产里绳的 Y（横轴是帧）。
	const UCSClothCurveSet* Curves = ClothComponent->CurveSet;
	const FRichCurve* ReturnCurve = Curves ? Curves->Rope.GetRichCurveConst(1) : ClothComponent->AnchorReturn.GetRichCurveConst();
	const auto CurveTime = [Curves](float Seconds) { return Curves ? Curves->ToFrame(Seconds) : Seconds; };
	float Target = FMath::Min(ReleaseAnimTime + Since * PlayRate, Hold);
	if (StandUpStartTime >= 0.0f)
	{
		// 起身按时间匀速播：从 StandUpStartTime 起，StandUpSeconds 秒播完；没给时收回段走完时恰好播到 StandUpAtReturnEnd 成，
		// 之后同一速度播到站直（用户 2026-11-12「100 帧后开始播放起身动画，缩放动画时间让起身动画播放到三分之一的时候收缩恰好结束」）。
		float Rate = 0.0f;
		if (StandUpSeconds > 0.0f)
		{
			Rate = (End - Hold) / StandUpSeconds;
		}
		else
		{
			float FirstKey = 0.0f;
			float LastKey = 0.0f;
			ReturnCurve->GetTimeRange(FirstKey, LastKey);
			const float ReturnEnd = ReturnCurve->GetNumKeys() > 0 ? (Curves ? Curves->ToSeconds(LastKey) : LastKey) : StandUpStartTime + 1.0f;
			Rate = (End - Hold) * FMath::Clamp(StandUpAtReturnEnd, 0.01f, 1.0f) / FMath::Max(ReturnEnd - StandUpStartTime, 1e-3f);
		}
		if (Since > StandUpStartTime) Target = FMath::Min(Hold + (Since - StandUpStartTime) * Rate, End);
	}
	else
	{
		// 收回段里按进度站起来，收回段走完时站直。
		const float Return = FMath::Clamp(ReturnCurve->Eval(CurveTime(Since), 0.0f), 0.0f, 1.0f);
		if (Return > 0.0f) Target = FMath::Lerp(Hold, End, Return);
	}
	OutTime = Target;
	return true;
}

#if WITH_EDITOR
void ACSClothSplitActor::BakeSplit()
{
	BakeSplitToAsset(BakeAssetPath, false);
}

UStaticMesh* ACSClothSplitActor::BakeSplitToAsset(const FString& AssetPath, bool bSaveToDisk)
{
	static const TCHAR* LogPrefix = TEXT("[CSClothSplit] Bake:");
	USkeletalMesh* SourceMesh = Body ? Body->GetSkeletalMeshAsset() : nullptr;
	if (!SourceMesh || !ClothComponent || !CanBuild())
	{
		UE_LOG(LogCSCloth, Warning, TEXT("%s %s needs a skeletal mesh on Body (and a GPU)."), LogPrefix, *GetName());
		return nullptr;
	}
	const FString Path = AssetPath.IsEmpty() ? FString::Printf(TEXT("/Game/ClothSplit/SM_%s_Split"), *SourceMesh->GetName()) : AssetPath;

	// 先只读地探路径；切分成功之后才动资产（PrepareMesh 会就地清空同名资产）。
	FCSStaticMeshAssetTarget Target;
	if (!CSStaticMeshAsset::ResolveTarget(Path, /*bReplaceExisting*/ true, LogPrefix, Target)) return nullptr;
	PoseBodyAtStart();
	FCSGpuMeshCPUData Mesh;
	FCSClothVertexBinding Binding;
	if (!BuildSplit(Mesh, Binding)) return nullptr;
	UStaticMesh* StaticMesh = CSStaticMeshAsset::PrepareMesh(Target, LogPrefix);
	if (!StaticMesh || !WriteBakedSplit(StaticMesh, Mesh, Binding)) return nullptr;
	CSStaticMeshAsset::Finalize(StaticMesh, Target, bSaveToDisk, LogPrefix);
	Modify();
	BakedSplit = StaticMesh;
	bRebuildPending = true;
	return StaticMesh;
}

bool ACSClothSplitActor::BakeSplitInto(UStaticMesh* StaticMesh)
{
	if (!StaticMesh || !Body || !Body->GetSkeletalMeshAsset() || !ClothComponent || !CanBuild()) return false;
	PoseBodyAtStart();
	FCSGpuMeshCPUData Mesh;
	FCSClothVertexBinding Binding;
	if (!BuildSplit(Mesh, Binding) || !WriteBakedSplit(StaticMesh, Mesh, Binding)) return false;
	Modify();
	BakedSplit = StaticMesh;
	bRebuildPending = true;
	return true;
}

bool ACSClothSplitActor::WriteBakedSplit(UStaticMesh* StaticMesh, const FCSGpuMeshCPUData& Mesh, const FCSClothVertexBinding& Binding)
{

	// 存 Body 组件空间：烘出来的布不认 actor 摆在哪，运行时按 Body 当时的变换摆回世界。
	// 每个烘焙顶点一个 MeshDescription 顶点，UV1 = 烘焙顶点号：构建只合并同一顶点上属性相同的角，切口两侧位置相同、
	// 编号不同的顶点不会被并回去；构建重排顶点也不怕，运行时按 UV1 认人。
	const FTransform ToWorld = Body->GetComponentTransform();
	const int32 NumVertices = Mesh.Positions.Num();
	const bool bColors = Mesh.Colors.Num() == NumVertices;
	FMeshDescription Description;
	{
		FStaticMeshAttributes Attributes(Description);
		Attributes.Register();
		TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
		TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
		TVertexInstanceAttributesRef<FVector3f> Tangents = Attributes.GetVertexInstanceTangents();
		TVertexInstanceAttributesRef<float> Signs = Attributes.GetVertexInstanceBinormalSigns();
		TVertexInstanceAttributesRef<FVector4f> InstanceColors = Attributes.GetVertexInstanceColors();
		TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
		UVs.SetNumChannels(2);
		TPolygonGroupAttributesRef<FName> SlotNames = Attributes.GetPolygonGroupMaterialSlotNames();

		TArray<FVertexID> VertexIds;
		VertexIds.SetNumUninitialized(NumVertices);
		Description.ReserveNewVertices(NumVertices);
		for (int32 Vertex = 0; Vertex < NumVertices; ++Vertex)
		{
			VertexIds[Vertex] = Description.CreateVertex();
			Positions[VertexIds[Vertex]] = FVector3f(ToWorld.InverseTransformPosition(FVector(Mesh.Positions[Vertex])));
		}
		TMap<int32, FPolygonGroupID> Groups;
		const int32 NumTriangles = Mesh.Indices.Num() / 3;
		Description.ReserveNewVertexInstances(NumTriangles * 3);
		Description.ReserveNewTriangles(NumTriangles);
		for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
		{
			const int32 Slot = Mesh.TriangleMaterialSlots.IsValidIndex(Triangle) ? Mesh.TriangleMaterialSlots[Triangle] : 0;
			FPolygonGroupID* Group = Groups.Find(Slot);
			if (!Group)
			{
				Group = &Groups.Add(Slot, Description.CreatePolygonGroup());
				SlotNames[*Group] = CSStaticMeshAsset::MaterialSlotName(Slot);
			}
			FVertexInstanceID Corners[3];
			for (int32 Corner = 0; Corner < 3; ++Corner)
			{
				const int32 Vertex = int32(Mesh.Indices[Triangle * 3 + Corner]);
				const FVertexInstanceID Instance = Description.CreateVertexInstance(VertexIds[Vertex]);
				Normals[Instance] = FVector3f(ToWorld.InverseTransformVectorNoScale(FVector(Mesh.Normals[Vertex])).GetSafeNormal());
				Tangents[Instance] = FVector3f(ToWorld.InverseTransformVectorNoScale(FVector(Mesh.Tangents[Vertex])).GetSafeNormal());
				Signs[Instance] = Mesh.BinormalSigns.IsValidIndex(Vertex) ? Mesh.BinormalSigns[Vertex] : 1.0f;
				InstanceColors[Instance] = bColors ? Mesh.Colors[Vertex] : FVector4f(1.0f, 1.0f, 1.0f, 1.0f);
				UVs.Set(Instance, 0, Mesh.TexCoords()[Vertex]);
				UVs.Set(Instance, 1, FVector2f(float(Vertex), 0.0f));
				Corners[Corner] = Instance;
			}
			Description.CreateTriangle(*Group, Corners);
		}
	}

	// 就地重写：材质槽与 section 表按本次网格重新装配，旧的会串到前面（同 CSStaticMeshAsset::PrepareMesh）。
	StaticMesh->GetStaticMaterials().Empty();
	StaticMesh->GetSectionInfoMap().Clear();
	// 法线切线原样保留；不生成光照 UV（它会写到 UV1，把顶点号盖掉）；全精度 UV（半精度在 2048 以上就丢整数）；
	// 留 CPU 副本（运行时从它读几何与顶点号）。
	StaticMesh->SetNumSourceModels(1);
	FMeshBuildSettings& BuildSettings = StaticMesh->GetSourceModel(0).BuildSettings;
	BuildSettings.bRecomputeNormals = false;
	BuildSettings.bRecomputeTangents = false;
	BuildSettings.bGenerateLightmapUVs = false;
	BuildSettings.bUseFullPrecisionUVs = true;
	BuildSettings.bRemoveDegenerates = false;
	StaticMesh->bAllowCPUAccess = true;
	TArray<UMaterialInterface*> Materials;
	for (UMaterialInterface* SlotMaterial : Mesh.Materials) Materials.Add(SlotMaterial);
	if (!CSStaticMeshAsset::PopulateFromDescription(StaticMesh, Description, Materials, Mesh.TriangleMaterialSlots,
		/*bCommitMeshDescription*/ true, /*bEnableNanite*/ false))
	{
		UE_LOG(LogCSCloth, Error, TEXT("[CSClothSplit] Bake: StaticMesh build failed for '%s'."), *StaticMesh->GetPathName());
		return false;
	}

	UCSClothSplitBakeData* Data = StaticMesh->GetAssetUserData<UCSClothSplitBakeData>();
	if (!Data)
	{
		Data = NewObject<UCSClothSplitBakeData>(StaticMesh, NAME_None, RF_Transactional);
		StaticMesh->AddAssetUserData(Data);
	}
	const FSkeletalMeshRenderData* SourceData = Body->GetSkeletalMeshRenderData();
	Data->SourceMesh = Body->GetSkeletalMeshAsset();
	Data->SourceNumVertices = SourceData && SourceData->LODRenderData.IsValidIndex(0) ? int32(SourceData->LODRenderData[0].GetNumVertices()) : 0;
	Data->Animation = Animation;
	Data->StartTime = StartTime;
	Data->RemeshEdgeLength = FMath::Max(RemeshEdgeLength, 0.0f);
	Data->Split = Split;
	Data->NumBands = NumBands;
	Data->NumPieces = NumPieces;
	Data->VertexIdChannel = 1;
	Data->WeldKeys = Binding.WeldKeys;
	Data->AnchorSources = Binding.AnchorSources;
	Data->AnchorWeights = Binding.AnchorWeights;
	Data->AnchorParams = Binding.AnchorParams;
	Data->SwirlDirs = Binding.SwirlDirs;
	Data->StripCoords = Binding.StripCoords;
	Data->GluePairs = Binding.GluePairs;   // 烘焙顶点号就是这里的顶点下标（UV1 = Vertex）
	Data->GlueEarly = Binding.GlueEarly;
	UE_LOG(LogCSCloth, Log, TEXT("[CSClothSplit] Bake: %s: %d vertices, %d triangles, %d bands, %d pieces, %d glue pairs (remesh %.2f cm) -> %d render vertices."),
		*StaticMesh->GetPathName(), NumVertices, Mesh.Indices.Num() / 3, NumBands, NumPieces, Data->GluePairs.Num(), Data->RemeshEdgeLength,
		StaticMesh->GetRenderData() && !StaticMesh->GetRenderData()->LODResources.IsEmpty() ? StaticMesh->GetRenderData()->LODResources[0].GetNumVertices() : 0);
	return true;
}

void ACSClothSplitActor::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	bRebuildPending = true;
}

void ACSClothSplitActor::PostEditUndo()
{
	Super::PostEditUndo();
	bRebuildPending = true;
}
#endif
