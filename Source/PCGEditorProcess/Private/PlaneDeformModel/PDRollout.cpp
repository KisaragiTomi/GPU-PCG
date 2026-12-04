#include "PlaneDeformModel/PDRollout.h"
#include "IPlaneDeformInference.h"

#include "PlaneDeformModel/PDHeads.h"
#include "PlaneDeformModel/PDModelPackage.h"
#include "PlaneDeformModel/PDRefine.h"
#include "HAL/Event.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "RHIGPUReadback.h"

namespace PlaneDeformModel
{
	BEGIN_SHADER_PARAMETER_STRUCT(FPolicyOutputAccess, )
		RDG_BUFFER_ACCESS(Heat, ERHIAccess::UAVCompute)
		RDG_BUFFER_ACCESS(Features, ERHIAccess::UAVCompute)
	END_SHADER_PARAMETER_STRUCT()

	struct FTileRollout::FPolicyBuffers
	{
		TRefCountPtr<FRDGPooledBuffer> X, Heat, Features;
	};

	struct FTileRollout::FGpuState
	{
		TRefCountPtr<FRDGPooledBuffer> Columns0, Columns1, Cells, EdgeMask, CoverageColumns;
		FRuleState Rules;
	};

	/** A candidate or repair alternative of the current window. */
	struct FTileRollout::FItem
	{
		FRow Row;
		int32 Geo = 0, Class = 0, Kind = -1;        // Kind: -1 candidate, 0 rotation, 1 nudge, 2 smaller asset
		FVector3d Contact = FVector3d::ZeroVector;
		FVector3d Degrees = FVector3d::ZeroVector;  // residual deflection
		int32 Status = 0;
		FGate Gate;                                 // per-rock gate values
	};

	namespace
	{
		TAutoConsoleVariable<float> CVarRefineProbeSpacing(TEXT("pcg.PlaneDeform.RefineProbeSpacing"), 1.f,
			TEXT("Refine horizontal rays from covered terrain points: X/Y spacing in metres (0.125..4); 0 uses the legacy triangle samples."));
		constexpr int32 Classes = 10;
		constexpr int32 MaxSceneBatch = 256;        // candidates per placement-context evaluation (roof lattice memory)

		/** Readback of Count elements of Buffer into Out, applied after the graph has completed. */
		template<typename T>
		TFunction<void()> Read(FRDGBuilder& Graph, FRDGBufferRef Buffer, int32 Count, TArray<T>& Out)
		{
			if (Count <= 0)
			{
				Out.Reset();
				return [] {};
			}
			const TSharedRef<FRHIGPUBufferReadback> Readback = MakeShared<FRHIGPUBufferReadback>(TEXT("PD.Rollout.Readback"));
			AddEnqueueCopyPass(Graph, &Readback.Get(), Buffer, Count*sizeof(T));
			TArray<T>* Target = &Out;
			return [Readback, Count, Target]
			{
				Target->SetNumZeroed(Count);
				if (!ensureMsgf(Readback->IsReady(), TEXT("PlaneDeform rollout readback not ready"))) return;
				FMemory::Memcpy(Target->GetData(), Readback->Lock(Count*sizeof(T)), Count*sizeof(T));
				Readback->Unlock();
			};
		}

		FMatrix44d RowMatrix(const FRow& Row)
		{
			FMatrix44d M = FMatrix44d::Identity;
			const FVector4f Rows[3] = {Row.R0, Row.R1, Row.R2};
			for (int32 R = 0; R < 3; ++R)
				for (int32 C = 0; C < 3; ++C) M.M[R][C] = Rows[R][C];
			return M;
		}

		FVector3d Apply(const FMatrix44d& M, const FVector3d& V)
		{
			return FVector3d(M.M[0][0]*V.X+M.M[0][1]*V.Y+M.M[0][2]*V.Z, M.M[1][0]*V.X+M.M[1][1]*V.Y+M.M[1][2]*V.Z, M.M[2][0]*V.X+M.M[2][1]*V.Y+M.M[2][2]*V.Z);
		}

		FMatrix44d Multiply(const FMatrix44d& A, const FMatrix44d& B)
		{
			FMatrix44d M = FMatrix44d::Identity;
			for (int32 R = 0; R < 3; ++R)
				for (int32 C = 0; C < 3; ++C) M.M[R][C] = A.M[R][0]*B.M[0][C]+A.M[R][1]*B.M[1][C]+A.M[R][2]*B.M[2][C];
			return M;
		}

		FMatrix44d Transpose3(const FMatrix44d& A)
		{
			FMatrix44d M = FMatrix44d::Identity;
			for (int32 R = 0; R < 3; ++R)
				for (int32 C = 0; C < 3; ++C) M.M[R][C] = A.M[C][R];
			return M;
		}

		FRow MakeGpuRow(const FMatrix44d& R, const FVector3d& Position, int32 Geo, int32 Class, int32 Flags = 0, int32 Tag = 0)
		{
			FRow Row;
			Row.R0 = FVector4f(float(R.M[0][0]), float(R.M[0][1]), float(R.M[0][2]), float(Position.X));
			Row.R1 = FVector4f(float(R.M[1][0]), float(R.M[1][1]), float(R.M[1][2]), float(Position.Y));
			Row.R2 = FVector4f(float(R.M[2][0]), float(R.M[2][1]), float(R.M[2][2]), float(Position.Z));
			Row.Info = FIntVector4(Geo, Class, Flags, Tag);
			return Row;
		}

		/** Unit quaternion of a column-vector rotation matrix (UE FMatrix uses rows, hence the transpose). */
		FQuat4d ToQuat(const FMatrix44d& R)
		{
			return FQuat4d(Transpose3(R)).GetNormalized();
		}

		FMatrix44d FromQuat(const FQuat4d& Q)
		{
			return Transpose3(Q.GetNormalized().ToMatrix());
		}

		FVector3d Vec3(const FArray* A, int32 I)
		{
			const TConstArrayView64<float> V = A->View<float>();
			return FVector3d(V[3*I], V[3*I+1], V[3*I+2]);
		}

		double Sigmoid(double X) { return 1./(1.+FMath::Exp(-X)); }

		uint32 Mix(uint32 X)
		{
			X ^= X >> 16; X *= 0x7FEB352Du; X ^= X >> 15; X *= 0x846CA68Bu;
			return X^(X >> 16);
		}
	}

	FTileRollout::~FTileRollout()
	{
		// The pooled tile buffers go back to the render thread's pool there (graphs only run inside Step).
		if (!Gpu.IsValid()) return;
		ENQUEUE_RENDER_COMMAND(PlaneDeformRolloutRelease)([State = MoveTemp(Gpu)](FRHICommandListImmediate&) {});
	}

	FString FTileRollout::ProgressDescription() const
	{
		static const TCHAR* Phases[] = {TEXT("setup"), TEXT("encoding"), TEXT("policy"), TEXT("repair"), TEXT("scene checks"), TEXT("refining"), TEXT("done"), TEXT("cancelled")};
		return FString::Printf(TEXT("%s; round %d, window %d/%d, accepted %d, proposed %d, repaired %d"),
			Phases[int32(ProgressPhase.load())], ProgressRoundValue.load()+1, ProgressWindowValue.load(), ProgressWindowsValue.load(),
			ProgressRocksValue.load(), ProgressProposedValue.load(), ProgressRepairedValue.load());
	}

	void FTileRollout::SetSculptPaused(bool bPaused)
	{
		if (bSculptPaused.load()==bPaused) return;
		if (bPaused) SculptResumed->Reset();
		bSculptPaused=bPaused;
		if (!bPaused) SculptResumed->Trigger();
	}

	bool FTileRollout::WaitForWork()
	{
		while (bSculptPaused.load() && !bCancel.load()) SculptResumed->Wait();
		return !bCancel.load();
	}

	void FTileRollout::RunGraph(TFunction<TFunction<void()>(FRDGBuilder&)> Build)
	{
		check(!IsInRenderingThread());
		if (!WaitForWork()) return;
		TArray<FRow> Adds = MoveTemp(PendingSceneAdds);
		PendingSceneAdds.Reset();
		FSharedEventRef Submitted;
		FGPUFenceRHIRef Fence;
		TFunction<void()> Finish;
		ENQUEUE_RENDER_COMMAND(PlaneDeformRolloutGraph)([this, Build = MoveTemp(Build), Adds = MoveTemp(Adds), &Fence, &Finish, Submitted](FRHICommandListImmediate& RHICmdList)
		{
			FRDGBuilder Graph(RHICmdList);
			if (Adds.Num())
			{
				FRDGBufferRef AddPoses = CreateStructuredBuffer(Graph, TEXT("PD.Rollout.SceneAdds"), Adds);
				for (int32 I = 0; I < Adds.Num(); ++I) AddSceneAdd(Graph, *Package, Gpu->Rules, AddPoses, I, Adds.Num(), Adds);
			}
			if (Build) Finish = Build(Graph);
			Graph.Execute();
			Fence = RHICreateGPUFence(TEXT("PlaneDeform.RolloutComplete"));
			RHICmdList.WriteGPUFence(Fence);
			RHICmdList.ImmediateFlush(EImmediateFlushType::DispatchToRHIThread);
			Submitted->Trigger();
		});
		// Only the rollout caller waits. Submission progresses independently of game/editor ticks,
		// including while a synchronous automation test or editor shutdown is draining this worker.
		Submitted->Wait();
		while (!Fence->Poll()) FPlatformProcess::SleepNoStats(.002f);
		if (Finish)
		{
			FSharedEventRef Copied;
			ENQUEUE_RENDER_COMMAND(PlaneDeformRolloutReadback)([Finish = MoveTemp(Finish), Copied](FRHICommandListImmediate&)
			{
				Finish();
				Copied->Trigger();
			});
			Copied->Wait();
		}
		WaitForWork();
	}

	bool FPackage::BuildRolloutTables(FString& Error)
	{
		GridRelative.Reset(); GeoRadius.Reset(); Smaller.Reset(); CoverageReach=0; PivotReach=0;
		SurfaceRanges=Ranges(TEXT("asset/surface_ptr"));
		GridDegrees = GridOffsetsDegrees();
		for (const FVector3d& D : GridDegrees)
			GridRelative.Add(RelativeMatrix(FVector3d(FMath::DegreesToRadians(D.X), FMath::DegreesToRadians(D.Y), FMath::DegreesToRadians(D.Z))));
		// Asset sizes: clone radius (half the box diagonal) and the smaller-asset fallback order.
		const FArray* BMin = Find(TEXT("asset/bmin"));
		const FArray* BMax = Find(TEXT("asset/bmax"));
		const FArray* Contacts = Find(TEXT("asset/contacts"));
		const FArray* CollisionMin = Find(TEXT("rules/col_lo"));
		const FArray* CollisionMax = Find(TEXT("rules/col_hi"));
		if (!BMin || !BMax || !Contacts || !CollisionMin || !CollisionMax || !Find(TEXT("asset/frames")) || !Find(TEXT("asset/class_of_geo")))
		{
			Error = TEXT("Model package lacks the asset tables");
			return false;
		}
		TArray<double> Size;
		for (int32 G = 0; G < Classes; ++G)
		{
			const FVector3d Contact = Vec3(Contacts, G);
			const FVector3d L = Vec3(CollisionMin, G), H = Vec3(CollisionMax, G);
			// Collision boxes are in Godot axes. Rotate around the actual UE contact, including off-centre pivots.
			const FVector3d Lo = FVector3d(L.X, -H.Z, L.Y) - Contact, Hi = FVector3d(H.X, -L.Z, H.Y) - Contact;
			CoverageReach = FMath::Max(CoverageReach, Lo.GetAbs().ComponentMax(Hi.GetAbs()).Length());
			PivotReach = FMath::Max(PivotReach, Contact.Length());
			const FVector3d Extent3 = Vec3(BMax, G)-Vec3(BMin, G);
			GeoRadius.Add(float(Extent3.Length()*.5));
			Size.Add(Extent3.GetMax());
		}
		Smaller.SetNum(Classes);
		for (int32 G = 0; G < Classes; ++G)
		{
			for (int32 H = 0; H < Classes; ++H) if (Size[H] < Size[G]) Smaller[G].Add(H);
			Smaller[G].StableSort([&Size](int32 A, int32 B) { return Size[A] > Size[B]; });
		}
		return true;
	}

	bool FTileRollout::Start(const TSharedPtr<FPackage, ESPMode::ThreadSafe>& InPackage, TArray<float> Field, int32 Extent,
		const TArray<FRolloutRock>& Neighbours, const FRolloutSettings& InSettings, FString& Error, TSharedPtr<FPreparedTile,ESPMode::ThreadSafe> Previous)
	{
		check(IsInGameThread());
		Package = InPackage;
		Settings = InSettings;
		if (!Package.IsValid())
		{
			Error = TEXT("No model package");
			return false;
		}
		if (Extent<=0 || Extent%4 || Field.Num()!=int64(Extent+1)*(Extent+1) || Settings.Core<=0 || Settings.Core>Extent || Settings.Core%2)
		{
			Error=TEXT("Invalid model height field or core size."); return false;
		}
		Prepared=Previous?MoveTemp(Previous):MakeShared<FPreparedTile,ESPMode::ThreadSafe>();
		FieldExtent=Extent; PendingField=MoveTemp(Field);
		Gpu = MakeShared<FGpuState, ESPMode::ThreadSafe>();
		PendingNeighbours = Neighbours;
		Stage=EStage::Setup;
		return true;
	}

	bool FTileRollout::PrepareTerrain()
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_PrepareTerrain);
		TSharedPtr<FTileTerrain,ESPMode::ThreadSafe> OldTerrain;
		TSharedPtr<FTileRules,ESPMode::ThreadSafe> OldRules;
		{
			FScopeLock Guard(&Prepared->Lock);
			OldTerrain=Prepared->Terrain; OldRules=Prepared->Rules;
		}
		const int32 N=FieldExtent+1;
		FIntRect Dirty(0,0,N,N);
		if (OldTerrain && OldTerrain->Extent==FieldExtent && OldTerrain->Core==Settings.Core)
		{
			const TArray<float>& Old=OldTerrain->Field;
			Dirty=FIntRect(N,N,0,0);
			for (int32 Y=0;Y<N;++Y)
			{
				const float* A=PendingField.GetData()+Y*N;
				const float* B=Old.GetData()+Y*N;
				if (FMemory::Memcmp(A,B,N*sizeof(float))==0) continue;
				int32 First=0,Last=N-1;
				while (First<Last && A[First]==B[First]) ++First;
				while (Last>First && A[Last]==B[Last]) --Last;
				Dirty.Min=Dirty.Min.ComponentMin(FIntPoint(First,Y));
				Dirty.Max=Dirty.Max.ComponentMax(FIntPoint(Last+1,Y+1));
			}
		}
		else { OldTerrain.Reset(); OldRules.Reset(); }
		if (Dirty.Min.X>=Dirty.Max.X)
		{
			Terrain=OldTerrain; Rules=OldRules; PendingField.Empty();
		}
		else
		{
			FString Error;
			Terrain=MakeShared<FTileTerrain,ESPMode::ThreadSafe>();
			if (!Terrain->Build(MoveTemp(PendingField),FieldExtent,Settings.Core,Error,OldTerrain.Get(),Dirty,[this] { return WaitForWork(); })) { Stats.StopReason=Error; return false; }
			if (!WaitForWork()) return false;
			Rules=MakeShared<FTileRules,ESPMode::ThreadSafe>();
			Rules->Build(*Terrain,OldRules.Get(),Dirty,[this] { return WaitForWork(); });
			if (!WaitForWork()) return false;
		}
		{
			FScopeLock Guard(&Prepared->Lock);
			Prepared->Terrain=Terrain; Prepared->Rules=Rules;
		}
		WindowDirty.Init(true, Terrain->Windows.Num());
		WindowCount.Init(0.f, Terrain->Windows.Num());
		WindowMore.Init(0.f, Terrain->Windows.Num());
		return true;
	}

	void FTileRollout::Footprint(const FRow& Row, int32 Geo, FIntVector& Lo, FIntVector& Hi) const
	{
		const FArray* Points = Package->Find(TEXT("asset/surface_points"));
		const auto& Ranges=Package->SurfaceRanges;
		Lo = FIntVector(MAX_int32);
		Hi = FIntVector(MIN_int32);
		if (!Points || !Ranges.IsValidIndex(Geo)) return;
		const FMatrix44d R = RowMatrix(Row);
		const FVector3d T(Row.R0.W, Row.R1.W, Row.R2.W);
		for (int32 S = Ranges[Geo].X; S < Ranges[Geo].X+Ranges[Geo].Y; ++S)
		{
			const FVector3d P = (Apply(R, Vec3(Points, S))+T-FVector3d(Terrain->Origin))/FTileTerrain::Voxel;
			const FIntVector V(FMath::FloorToInt32(P.X), FMath::FloorToInt32(P.Y), FMath::FloorToInt32(P.Z));
			Lo = FIntVector(FMath::Min(Lo.X, V.X), FMath::Min(Lo.Y, V.Y), FMath::Min(Lo.Z, V.Z));
			Hi = FIntVector(FMath::Max(Hi.X, V.X), FMath::Max(Hi.Y, V.Y), FMath::Max(Hi.Z, V.Z));
		}
	}

	void FTileRollout::AddRock(const FRolloutRock& Rock, const FRow& Row, int32 Class)
	{
		const int32 Index = Rocks.Add(Rock);
		if (Rock.Round >= 0) ++ProgressRocksValue;
		GpuRows.Add(Row);
		RockClass.Add(Class);
		FIntVector Lo, Hi;
		Footprint(Row, Rock.Geo, Lo, Hi);
		FootLo.Add(Lo);
		FootHi.Add(Hi);
		const FIntVector Cell(FMath::FloorToInt32(Rock.Anchor.X/8.), FMath::FloorToInt32(Rock.Anchor.Y/8.), FMath::FloorToInt32(Rock.Anchor.Z/8.));
		CloneCells[FMath::Clamp(Class, 0, Classes-1)].FindOrAdd(Cell).Add(Index);
		PendingSceneAdds.Add(Row);
		const double Half = Settings.Core*.5;
		if (!Settings.bRefine && !bCancel.load() && Rock.Round >= 0 && FMath::Abs(Rock.Anchor.X) < Half && FMath::Abs(Rock.Anchor.Y) < Half) AcceptedRocks.Enqueue(Rock);
	}

	bool FTileRollout::IsClone(int32 Class, const FVector3d& Anchor, const FMatrix44d& R, int32 Geo) const
	{
		const double Threshold = Settings.CloneDistance*Package->GeoRadius[Geo];
		const FIntVector Lo(FMath::FloorToInt32((Anchor.X-Threshold)/8.), FMath::FloorToInt32((Anchor.Y-Threshold)/8.), FMath::FloorToInt32((Anchor.Z-Threshold)/8.));
		const FIntVector Hi(FMath::FloorToInt32((Anchor.X+Threshold)/8.), FMath::FloorToInt32((Anchor.Y+Threshold)/8.), FMath::FloorToInt32((Anchor.Z+Threshold)/8.));
		const double MaxCos = FMath::Cos(FMath::DegreesToRadians(double(Settings.CloneAngle)));
		for (int32 X = Lo.X; X <= Hi.X; ++X)
			for (int32 Y = Lo.Y; Y <= Hi.Y; ++Y)
				for (int32 Z = Lo.Z; Z <= Hi.Z; ++Z)
				{
					const TArray<int32>* Cell = CloneCells[Class].Find(FIntVector(X, Y, Z));
					if (!Cell) continue;
					for (int32 I : *Cell)
					{
						if ((Rocks[I].Anchor-Anchor).Length() >= Threshold) continue;
						// Rotation angle of R_a^T R: trace = 1 + 2 cos(angle).
						const FMatrix44d Ra = RowMatrix(GpuRows[I]);
						double Trace = 0;
						for (int32 K = 0; K < 3; ++K)
							for (int32 J = 0; J < 3; ++J) Trace += Ra.M[J][K]*R.M[J][K];
						if ((Trace-1)*.5 > MaxCos) return true;
					}
				}
		return false;
	}

	void FTileRollout::Setup()
	{
		const double Start = FPlatformTime::Seconds();
		const int32 N = PendingNeighbours.Num();
		const FArray* Contacts = Package->Find(TEXT("asset/contacts"));
		const TConstArrayView64<int32> ClassOf = Package->Find(TEXT("asset/class_of_geo"))->View<int32>();
		TArray<FRow> NeighbourRows;
		for (const FRolloutRock& Rock : PendingNeighbours)
			NeighbourRows.Add(MakeGpuRow(FromQuat(Rock.Rotation), Rock.Position, Rock.Geo, ClassOf[Rock.Geo], 1));
		TArray<FGate> Gates;
		FGateSettings Check;
		Check.HorizontalCap = Settings.HorizontalCap;
		Check.DeformationLimit = Settings.DeformationLimit;
		RunGraph([this, &NeighbourRows, &Gates, N, Check](FRDGBuilder& Graph) -> TFunction<void()>
		{
			const FTerrainBuffers T = UploadTerrain(Graph, *Terrain);
			Gpu->Columns0 = Graph.ConvertToExternalBuffer(T.Columns0);
			Gpu->Columns1 = Graph.ConvertToExternalBuffer(T.Columns1);
			Gpu->Cells = Graph.ConvertToExternalBuffer(T.Cells);
			Gpu->Rules.Create(Graph, *Rules);
			const FRDGBufferRef Field=Graph.RegisterExternalBuffer(Gpu->Rules.Field);
			Gpu->EdgeMask = Graph.ConvertToExternalBuffer(AddEdgeMask(Graph, *Package, *Terrain, Field));
			if (!N) return {};
			FRDGBufferRef Poses = CreateStructuredBuffer(Graph, TEXT("PD.Rollout.Neighbours"), NeighbourRows);
			FRDGBufferRef Out = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FGate), N), TEXT("PD.Rollout.NeighbourGates"));
			AddPerRockGates(Graph, *Package, Gpu->Rules, Poses, 0, N, Out, Check);
			return Read(Graph, Out, N, Gates);
		});
		// During a local edit, all surviving neighbours still occupy their original space.
		if (bCancel) return;
		for (int32 I = 0; I < N; ++I)
		{
			if (!PendingNeighbours[I].bKeepAsFixedContext && Gates[I].Status != int32(EGateStatus::Pass))
			{
				++Stats.InitialDropped;
				continue;
			}
			FRolloutRock Rock = PendingNeighbours[I];
			Rock.Round = -1;
			Rock.Anchor = Rock.Position+Apply(FromQuat(Rock.Rotation), Vec3(Contacts, Rock.Geo));
			FRow Row = NeighbourRows[I];
			Row.Info.Z = 0;
			AddRock(Rock, Row, ClassOf[Rock.Geo]);
		}
		Snapshot = Rocks.Num();
		Stats.SecondsSetup += FPlatformTime::Seconds()-Start;
	}

	bool FTileRollout::InferWindow(int32 Window, TConstArrayView<FRow> Rows, bool bDecode, FPolicyBuffers& Buffers, float& Count, float& More)
	{
		RunGraph([&](FRDGBuilder& Graph) -> TFunction<void()>
		{
			FTerrainBuffers T;
			T.Columns0 = Graph.RegisterExternalBuffer(Gpu->Columns0);
			T.Columns1 = Graph.RegisterExternalBuffer(Gpu->Columns1);
			T.Cells = Graph.RegisterExternalBuffer(Gpu->Cells);
			FRDGBufferRef RowBuffer = Rows.Num() ? CreateStructuredBuffer(Graph, TEXT("PD.Rollout.Rows"), Rows) : nullptr;
			FRDGBufferRef X = FPackage::CreateTensor(Graph, Shape::Input, 4, TEXT("PD.ML.Input"));
			AddAssemblePasses(Graph, *Package, *Terrain, T, RowBuffer, Rows.Num(), Terrain->Windows[Window], X);
			Graph.QueueBufferExtraction(X, &Buffers.X, ERHIAccess::UAVCompute);
			if (bDecode)
			{
				FRDGBufferRef Heat = FPackage::CreateTensor(Graph, Shape::Heat, 4, TEXT("PD.ML.Heat"));
				FRDGBufferRef Features = FPackage::CreateTensor(Graph, Shape::Feature, Package->BytesOf(TEXT("features")), TEXT("PD.ML.Features"));
				auto* Outputs = Graph.AllocParameters<FPolicyOutputAccess>();
				Outputs->Heat = Heat;
				Outputs->Features = Features;
				// Establish UAV access for the external writer. The worker submits it after this graph's fence.
				Graph.AddPass(RDG_EVENT_NAME("PlaneDeform.PrepareInferenceOutputs"), Outputs, ERDGPassFlags::Compute, [](FRHIComputeCommandList&) {});
				Graph.QueueBufferExtraction(Heat, &Buffers.Heat, ERHIAccess::UAVCompute);
				Graph.QueueBufferExtraction(Features, &Buffers.Features, ERHIAccess::UAVCompute);
			}
			return {};
		});
		if (bCancel) return false;
		const float Condition[2] = {1.f, float(FMath::Loge(1.+Settings.HorizontalCap)/FMath::Loge(9.))};
		FString Error;
		if (!Package->Inference->Run(Package->Directory, Buffers.X->GetRHI(), Condition,
			bDecode ? Buffers.Heat->GetRHI() : nullptr, bDecode ? Buffers.Features->GetRHI() : nullptr, Count, More, Error, [this] { return WaitForWork(); }))
		{
			if (bCancel) return false;
			Stats.StopReason = FString::Printf(TEXT("ML inference failed: %s"), *Error);
			UE_LOG(LogTemp, Error, TEXT("PlaneDeform %s"), *Stats.StopReason);
			Stage = EStage::Done;
			return false;
		}
		return !bCancel;
	}

	TArray<int32> FTileRollout::CoverageWindows()
	{
		const int32 NX = Terrain->Shape.X, NY = Terrain->Shape.Y, Stride = NY+1;
		constexpr double Voxel = FTileTerrain::Voxel;
		// The pose head offsets up to half a voxel per axis, repairs nudge up to 2 m, then contacts snap off seams.
		constexpr double AnchorSlack = Voxel*.5 + 2. + .01;
		const double Radius = Package->CoverageReach + AnchorSlack;
		const FVector2D First(Terrain->Origin.X + Voxel*.5, Terrain->Origin.Y + Voxel*.5);
		const bool NeedsArea = Settings.MinNewArea > 0;
		TArray<uint32> Covered;
		if (NeedsArea && !Rocks.IsEmpty() && !Rules->Targets.IsEmpty())
		{
			// RunGraph applies pending scene additions before reading the same counts used by the new-area gate.
			RunGraph([&](FRDGBuilder& Graph) { return Read(Graph, Graph.RegisterExternalBuffer(Gpu->Rules.TargetCount), Rules->Targets.Num(), Covered); });
		}
		TArray<int32> Windows;
		if (bCancel || (NeedsArea && Rules->Targets.IsEmpty())) return Windows;

		// Rasterize the union of all reachable XY rectangles in O(targets + columns), independent of asset radius.
		TArray<int32> Delta;
		Delta.SetNumZeroed((NX+1)*Stride);
		const double HalfField = Terrain->Extent*.5;
		if (NeedsArea) for (int32 I = 0; I < Rules->Targets.Num(); ++I)
		{
			if ((I & 255) == 0 && !WaitForWork()) return {};
			if (!Covered.IsEmpty() && Covered[I]) continue;
			const FVector4f& P = Rules->Targets[I];
			const double X = P.X-HalfField-First.X, Y = HalfField-P.Z-First.Y;
			const int32 X0 = FMath::Clamp(FMath::CeilToInt((X-Radius)/Voxel), 0, NX), X1 = FMath::Clamp(FMath::FloorToInt((X+Radius)/Voxel)+1, 0, NX);
			const int32 Y0 = FMath::Clamp(FMath::CeilToInt((Y-Radius)/Voxel), 0, NY), Y1 = FMath::Clamp(FMath::FloorToInt((Y+Radius)/Voxel)+1, 0, NY);
			++Delta[X0*Stride+Y0]; --Delta[X0*Stride+Y1]; --Delta[X1*Stride+Y0]; ++Delta[X1*Stride+Y1];
		}
		const bool BuildEditMask = EditableColumns.IsEmpty();
		if (BuildEditMask) EditableColumns.Init(false, NX*NY);
		CoverageColumns.SetNumUninitialized(NX*NY);
		const double Half = Terrain->Core*.5;
		for (int32 X = 0; X < NX; ++X)
		{
			if (!WaitForWork()) return {};
			int32 Sum = 0;
			for (int32 Y = 0; Y < NY; ++Y)
			{
				const int32 I = X*NY+Y, D = X*Stride+Y;
				Sum += Delta[D];
				Delta[D] = Sum + (X ? Delta[D-Stride] : 0);
				if (BuildEditMask)
				{
					const FVector2D Center = First + Voxel*FVector2D(X,Y);
					const FVector2D Ext(Package->PivotReach + AnchorSlack);
					EditableColumns[I] = Center.X >= -Half && Center.X < Half && Center.Y >= -Half && Center.Y < Half
						&& (!Settings.CanPlaceIn || Settings.CanPlaceIn(FBox2D(Center-Ext, Center+Ext)));
				}
				CoverageColumns[I] = EditableColumns[I] && (!NeedsArea || Delta[D] > 0);
			}
		}
		const FVector2f Lift = SampleLiftRange(*Package);
		for (int32 W = 0; W < Terrain->Windows.Num(); ++W)
		{
			const FIntVector Lo = Terrain->Windows[W];
			const float Bottom = Terrain->Origin.Z + (Lo.Z+.5f)*Voxel, Top = Bottom + (FTileTerrain::CropZ-1)*Voxel;
			bool Found = false;
			for (int32 X = Lo.X+FTileTerrain::Margin; !Found && X < Lo.X+FTileTerrain::CropX-FTileTerrain::Margin; ++X)
				for (int32 Y = Lo.Y+FTileTerrain::Margin; Y < Lo.Y+FTileTerrain::CropY-FTileTerrain::Margin; ++Y)
				{
					const int32 I = X*NY+Y;
					const float H = Terrain->Columns0[I].X;
					if (CoverageColumns[I] && Bottom-H <= Lift.Y && Top-H >= Lift.X) { Found = true; break; }
				}
			if (Found) Windows.Add(W);
		}
		return Windows;
	}

	void FTileRollout::RunEncoders()
	{
		ProgressPhase = EProgress::Encoding;
		ProgressWindowValue = 0;
		const double FilterStart = FPlatformTime::Seconds();
		const TArray<int32> Eligible = CoverageWindows();
		const double Start = FPlatformTime::Seconds();
		Stats.SecondsCoverageFilter += Start-FilterStart;
		if (bCancel) return;
		if (Eligible.IsEmpty()) Stats.StopReason = TEXT("no_reachable_coverage");
		TArray<int32> Todo;
		Stats.WindowsFiltered += Terrain->Windows.Num()-Eligible.Num();
		for (const int32 W : Eligible) if (WindowDirty[W]) Todo.Add(W);
		Stats.EncoderRuns += Todo.Num();
		Stats.EncoderReused += Eligible.Num()-Todo.Num();
		ProgressWindowsValue = Todo.Num();
		const TConstArrayView<FRow> Rows(GpuRows.GetData(), Snapshot);
		for (const int32 Window : Todo)
		{
			if (bCancel) return;
			FPolicyBuffers Buffers;
			if (!InferWindow(Window, Rows, false, Buffers, WindowCount[Window], WindowMore[Window])) return;
			WindowDirty[Window] = false;
			++ProgressWindowValue;
		}
		// count_mode current: every window re-estimates its remaining count; budget = min(per crop, max(1, ceil(fraction * lambda))).
		Requested.Reset();
		int32 CountStop = 0;
		for (const int32 W : Eligible)
		{
			const double Lambda = FMath::Exp(double(WindowCount[W]));
			if (Sigmoid(WindowMore[W]) < Settings.MoreThreshold || Lambda < Settings.MinRemaining)
			{
				++CountStop;
				continue;
			}
			Requested.Add(W);
		}
		Stats.WindowsRequested += Requested.Num();
		ProgressWindowsValue = Requested.Num();
		Stats.RoundLog.Add(FString::Printf(TEXT("round %d: %d/%d windows reach coverage, %d requested, %d stopped, %d encoders run"),
			Round, Eligible.Num(), Terrain->Windows.Num(), Requested.Num(), CountStop, Todo.Num()));
		Stats.SecondsEncoders += FPlatformTime::Seconds()-Start;
	}

	TArray<FGate> FTileRollout::EvaluateScene(const TArray<FRow>& Poses)
	{
		const double Start = FPlatformTime::Seconds();
		TArray<FGate> Out;
		FGateSettings Context;
		Context.HorizontalCap = Context.DeformationLimit = -1;
		TArray<FRow> Rows = Poses;
		for (FRow& Row : Rows) Row.Info.Z |= 1;                  // footprint and angle already passed
		RunGraph([this, &Rows, &Out, Context](FRDGBuilder& Graph) -> TFunction<void()>
		{
			FRDGBufferRef PoseBuffer = CreateStructuredBuffer(Graph, TEXT("PD.Rollout.ScenePoses"), Rows);
			FRDGBufferRef Gates = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FGate), Rows.Num()), TEXT("PD.Rollout.SceneGates"));
			AddPerRockGates(Graph, *Package, Gpu->Rules, PoseBuffer, 0, Rows.Num(), Gates, Context);
			AddSceneEvaluate(Graph, *Package, Gpu->Rules, PoseBuffer, 0, Rows.Num(), Gates, Context, Rows);
			return Read(Graph, Gates, Rows.Num(), Out);
		});
		++Stats.SceneEvaluations;
		Stats.SecondsScene += FPlatformTime::Seconds()-Start;
		return Out;
	}

	void FTileRollout::RunWindow(int32 Window)
	{
		ProgressPhase = EProgress::Policy;
		ProgressWindowValue = NextWindow;
		const double Start = FPlatformTime::Seconds();
		const FIntVector Lo = Terrain->Windows[Window];
		const double Lambda = FMath::Exp(double(WindowCount[Window]));
		const int32 Budget = FMath::Min(Settings.PerCrop, FMath::Max(1, FMath::CeilToInt32(Lambda*Settings.Fraction)));
		const FArray* Contacts = Package->Find(TEXT("asset/contacts"));
		const FArray* Frames = Package->Find(TEXT("asset/frames"));
		const TConstArrayView64<int32> ClassOf = Package->Find(TEXT("asset/class_of_geo"))->View<int32>();
		auto AssetFrame = [Frames](int32 Geo)
		{
			FMatrix44d A = FMatrix44d::Identity;
			for (int32 R = 0; R < 3; ++R)
				for (int32 C = 0; C < 3; ++C) A.M[R][C] = Frames->View<float>()[9*Geo+3*R+C];
			return A;
		};

		// 1. Policy, sampling, pose head, critic ranking and the per-rock gates of the picks.
		TArray<uint32> PickCount, Order;
		TArray<FRow> Candidates;
		TArray<FVector4f> Info;
		TArray<FGate> Gates;
		const TArray<FRow> Rows = GpuRows;
		FPolicyBuffers Buffers;
		float Count, More;
		if (!InferWindow(Window, MakeArrayView(Rows.GetData(), Snapshot), true, Buffers, Count, More)) return;
		FSampleSettings Sample;
		Sample.Temperature = Settings.Temperature;
		Sample.MaxPicks = uint32(FMath::Min(Budget*Settings.Candidates, MaxPicks));
		Sample.Seed = Mix(Mix(Settings.Seed^0x9E3779B9u)+uint32(Round)*0x85EBCA6Bu+uint32(Window)*0xC2B2AE35u);
		FGateSettings Check;
		Check.HorizontalCap = Settings.HorizontalCap;
		Check.DeformationLimit = Settings.DeformationLimit;
		RunGraph([&](FRDGBuilder& Graph) -> TFunction<void()>
		{
			FTerrainBuffers T;
			T.Columns0 = Graph.RegisterExternalBuffer(Gpu->Columns0);
			T.Columns1 = Graph.RegisterExternalBuffer(Gpu->Columns1);
			T.Cells = Graph.RegisterExternalBuffer(Gpu->Cells);
			FRDGBufferRef Field = Graph.RegisterExternalBuffer(Gpu->Rules.Field);
			FRDGBufferRef Edge = Graph.RegisterExternalBuffer(Gpu->EdgeMask);
			FRDGBufferRef RowBuffer = Rows.Num() ? CreateStructuredBuffer(Graph, TEXT("PD.Rollout.Rows"), Rows) : nullptr;
			FRDGBufferRef X = Graph.RegisterExternalBuffer(Buffers.X);
			FRDGBufferRef Heat = Graph.RegisterExternalBuffer(Buffers.Heat);
			FRDGBufferRef Features = Graph.RegisterExternalBuffer(Buffers.Features);
			const uint32 FeatureBytes = Package->BytesOf(TEXT("features"));
			if (NextWindow == 1) Gpu->CoverageColumns = Graph.ConvertToExternalBuffer(CreateStructuredBuffer(Graph, TEXT("PD.Rollout.CoverageColumns"), CoverageColumns));
			const FPicks Picks = AddSample(Graph, *Package, *Terrain, Heat, T.Columns0, Edge, Lo, Sample, Graph.RegisterExternalBuffer(Gpu->CoverageColumns));
			FRDGBufferRef CandidateBuffer = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FRow), MaxPicks), TEXT("PD.Rollout.Candidates"));
			FRDGBufferRef InfoBuffer = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(16, 2*MaxPicks), TEXT("PD.Rollout.CandidateInfo"));
			AddClearUAVPass(Graph, Graph.CreateUAV(CandidateBuffer), 0u);
			AddClearUAVPass(Graph, Graph.CreateUAV(InfoBuffer), 0u);
			AddPoseHead(Graph, *Package, *Terrain, Field, X, Features, FeatureBytes, Lo, Picks, CandidateBuffer, InfoBuffer);
			FRDGBufferRef Canvas = FPackage::CreateTensor(Graph, Shape::Input, 4, TEXT("PD.Rollout.Canvas"));
			AddAssemblePasses(Graph, *Package, *Terrain, T, RowBuffer, Rows.Num(), Lo, Canvas);
			FRDGBufferRef CriticOut = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(16, MaxPicks), TEXT("PD.Rollout.CriticOut"));
			AddClearUAVPass(Graph, Graph.CreateUAV(CriticOut), 0u);
			AddCritic(Graph, *Package, *Terrain, Field, Canvas, Lo, CandidateBuffer, MaxPicks, Picks.Count, true, CriticOut);
			FRDGBufferRef OrderBuffer = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, MaxPicks), TEXT("PD.Rollout.Order"));
			AddClearUAVPass(Graph, Graph.CreateUAV(OrderBuffer), 0u);
			AddRank(Graph, *Package, *Terrain, Picks, InfoBuffer, CriticOut, OrderBuffer);
			const TFunction<void()> Reads[] = {Read(Graph, Picks.Count, 1, PickCount), Read(Graph, OrderBuffer, MaxPicks, Order),
				Read(Graph, CandidateBuffer, MaxPicks, Candidates), Read(Graph, InfoBuffer, 2*MaxPicks, Info)};
			return [Reads] { for (const TFunction<void()>& R : Reads) R(); };
		});
		if (bCancel) return;
		const int32 K = PickCount.Num() ? int32(FMath::Min<uint32>(PickCount[0], MaxPicks)) : 0;
		if (K > 0)
		{
			// The policy fence has completed. Only its K sampled poses have geometry to validate.
			RunGraph([&](FRDGBuilder& Graph) -> TFunction<void()>
			{
				const FRDGBufferRef Poses = CreateStructuredBuffer(Graph, TEXT("PD.Rollout.PickedPoses"), TConstArrayView<FRow>(Candidates.GetData(), K));
				FRDGBufferRef GateBuffer = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FGate), K), TEXT("PD.Rollout.Gates"));
				AddPerRockGates(Graph, *Package, Gpu->Rules, Poses, 0, K, GateBuffer, Check);
				return Read(Graph, GateBuffer, K, Gates);
			});
			if (bCancel) return;
		}
		TArray<FItem> Items;                                     // candidates [0, K), then the repair alternatives
		for (int32 I = 0; I < K; ++I)
		{
			FItem Item;
			Item.Row = Candidates[I];
			Item.Geo = Candidates[I].Info.X;
			Item.Class = Candidates[I].Info.Y;
			Item.Contact = FVector3d(Info[2*I].X, Info[2*I].Y, Info[2*I].Z);
			Item.Degrees = FVector3d(Info[2*I+1].X, Info[2*I+1].Y, Info[2*I+1].Z);
			Item.Status = Gates[I].Status;
			Item.Gate = Gates[I];
			Items.Add(Item);
		}
		const double RepairStart = FPlatformTime::Seconds();
		ProgressPhase = EProgress::Repair;

		// 2. Repair alternatives of the candidates the per-rock gates rejected for deformation or horizontal distance:
		//    the 39 grid deflections at the same contact (deformation: likely valid first by the critic, pruned), contacts
		//    moved 1-2 m along the terrain, then strictly smaller assets (Guidance._alternatives).
		TArray<TArray<int32>> Alternatives;
		Alternatives.SetNum(K);
		TArray<int32> DeformationFailures;
		for (int32 I = 0; I < K; ++I) if (Items[I].Status == int32(EGateStatus::Deformation)) DeformationFailures.Add(I);
		TArray<double> Probability;
		auto RotationPose = [&](int32 Geo, const FMatrix44d& Frame, const FMatrix44d& Relative, const FVector3d& Contact)
		{
			const FMatrix44d R = Multiply(Multiply(Frame, Relative), Transpose3(AssetFrame(Geo)));
			return MakeGpuRow(R, Contact-Apply(R, Vec3(Contacts, Geo)), Geo, ClassOf[Geo]);
		};
		if (DeformationFailures.Num())
		{
			TArray<FRow> RotationRows;
			for (int32 I : DeformationFailures)
			{
				double H;
				FVector3d Normal;
				Terrain->Surface(Items[I].Contact.X, Items[I].Contact.Y, H, Normal);
				const FMatrix44d Frame = SlopeFrame(Normal);
				for (const FMatrix44d& Rel : Package->GridRelative) RotationRows.Add(RotationPose(Items[I].Geo, Frame, Rel, Items[I].Contact));
			}
			TArray<FVector4f> Logits;
			const TArray<FRow> Rows2 = RotationRows;
			RunGraph([&](FRDGBuilder& Graph) -> TFunction<void()>
			{
				FRDGBufferRef Poses = CreateStructuredBuffer(Graph, TEXT("PD.Rollout.RepairRotations"), Rows2);
				FRDGBufferRef Out = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(16, Rows2.Num()), TEXT("PD.Rollout.RepairCritic"));
				AddCritic(Graph, *Package, *Terrain, Graph.RegisterExternalBuffer(Gpu->Rules.Field), nullptr, Lo, Poses, Rows2.Num(), nullptr, false, Out);
				return Read(Graph, Out, Rows2.Num(), Logits);
			});
			if (bCancel) return;
			for (const FVector4f& L : Logits) Probability.Add(Sigmoid(L.X));
		}
		for (int32 I = 0; I < K; ++I)
		{
			const int32 Status = Items[I].Status;
			if (Status != int32(EGateStatus::Deformation) && Status != int32(EGateStatus::Horizontal)) continue;
			const FItem Source = Items[I];
			double H;
			FVector3d Normal;
			Terrain->Surface(Source.Contact.X, Source.Contact.Y, H, Normal);
			const FMatrix44d Frame = SlopeFrame(Normal);
			TArray<int32> Ranked;
			for (int32 G = 0; G < Package->GridDegrees.Num(); ++G) Ranked.Add(G);
			Ranked.StableSort([&](int32 A, int32 B) { return (Package->GridDegrees[A]-Source.Degrees).Length() < (Package->GridDegrees[B]-Source.Degrees).Length(); });
			if (Status == int32(EGateStatus::Deformation))
			{
				const int32 Base = DeformationFailures.IndexOfByKey(I)*Package->GridDegrees.Num();
				Ranked.StableSort([&](int32 A, int32 B) { return Probability[Base+A] > Probability[Base+B]; });
				const int32 Kept = Ranked.FilterByPredicate([&](int32 G) { return Probability[Base+G] >= Settings.RepairPrune; }).Num();
				Stats.RepairPruned += Ranked.Num()-Kept;
				Ranked.SetNum(Kept);
			}
			auto AddAlternative = [&](int32 Kind, int32 Geo, const FMatrix44d& AltFrame, const FMatrix44d& Relative, const FVector3d& Degrees, const FVector3d& Contact)
			{
				FItem Alt;
				Alt.Row = RotationPose(Geo, AltFrame, Relative, Contact);
				Alt.Geo = Geo;
				Alt.Class = ClassOf[Geo];
				Alt.Kind = Kind;
				Alt.Contact = Contact;
				Alt.Degrees = Degrees;
				Alternatives[I].Add(Items.Add(Alt));
			};
			for (int32 G : Ranked) AddAlternative(0, Source.Geo, Frame, Package->GridRelative[G], Package->GridDegrees[G], Source.Contact);
			const FMatrix44d Predicted = RelativeMatrix(FVector3d(FMath::DegreesToRadians(Source.Degrees.X), FMath::DegreesToRadians(Source.Degrees.Y), FMath::DegreesToRadians(Source.Degrees.Z)));
			const FVector3d N = Normal.GetSafeNormal();
			FVector3d Tangent = FVector3d::CrossProduct(FVector3d(0, 0, 1), N);
			Tangent = Tangent.Length() > 1e-9 ? Tangent.GetSafeNormal() : FVector3d(-1, 0, 0);
			const FVector3d Uphill = FVector3d::CrossProduct(N, Tangent);
			for (double Distance : {1., 2.})
				for (int32 Step = 0; Step < 8; ++Step)
				{
					const double Angle = FMath::DegreesToRadians(45.*Step);
					const FVector3d Moved = Terrain->StableContact(Source.Contact+Distance*(FMath::Cos(Angle)*Tangent+FMath::Sin(Angle)*Uphill));
					if (!Terrain->OnField(Moved.X, Moved.Y)) continue;
					double MovedHeight;
					FVector3d MovedNormal;
					Terrain->Surface(Moved.X, Moved.Y, MovedHeight, MovedNormal);
					AddAlternative(1, Source.Geo, SlopeFrame(MovedNormal), Predicted, Source.Degrees, Moved);
				}
			for (int32 G : Package->Smaller[Source.Geo]) AddAlternative(2, G, Frame, Predicted, Source.Degrees, Source.Contact);
		}
		if (Items.Num() > K)
		{
			TArray<FRow> AltRows;
			for (int32 I = K; I < Items.Num(); ++I) AltRows.Add(Items[I].Row);
			TArray<FGate> AltGates;
			RunGraph([&](FRDGBuilder& Graph) -> TFunction<void()>
			{
				FRDGBufferRef Poses = CreateStructuredBuffer(Graph, TEXT("PD.Rollout.Alternatives"), AltRows);
				FRDGBufferRef Out = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FGate), AltRows.Num()), TEXT("PD.Rollout.AlternativeGates"));
				AddPerRockGates(Graph, *Package, Gpu->Rules, Poses, 0, AltRows.Num(), Out, Check);
				return Read(Graph, Out, AltRows.Num(), AltGates);
			});
			if (bCancel) return;
			for (int32 I = K; I < Items.Num(); ++I)
			{
				Items[I].Status = AltGates[I-K].Status;
				Items[I].Gate = AltGates[I-K];
			}
		}
		Stats.SecondsRepair += FPlatformTime::Seconds()-RepairStart;
		ProgressPhase = EProgress::Scene;

		// 3. The walk (ds_model.rollout candidate loop): placement-context gates in batches between accepts.
		TArray<bool> Visited;
		Visited.Init(false, Items.Num());
		TMap<int32, FGate> Scene;
		bool bSceneValid = false;
		enum class EReason { Pass, Angle, Deformation, Horizontal, Redundant, NoArea, Outside };
		auto Decide = [&](int32 Item) -> EReason
		{
			const FRow& Row=Items[Item].Row;
			if (Settings.CanPlaceAt && !Settings.CanPlaceAt(Items[Item].Geo,FVector3d(Row.R0.W,Row.R1.W,Row.R2.W),ToQuat(RowMatrix(Row)))) return EReason::Outside;
			switch (EGateStatus(Items[Item].Status))
			{
			case EGateStatus::Pass: break;
			case EGateStatus::Deformation: return EReason::Deformation;
			case EGateStatus::Horizontal: return EReason::Horizontal;
			default: return EReason::Angle;
			}
			if (!bSceneValid || !Scene.Contains(Item))
			{
				// The item and the next unvisited per-rock passes, so most later decisions reuse this evaluation.
				TArray<int32> Pending = {Item};
				for (int32 I = 0; I < Items.Num() && Pending.Num() < MaxSceneBatch; ++I)
					if (I != Item && !Visited[I] && Items[I].Status == int32(EGateStatus::Pass)) Pending.Add(I);
				TArray<FRow> Poses;
				for (int32 I : Pending) Poses.Add(Items[I].Row);
				const TArray<FGate> Out = EvaluateScene(Poses);
				if (bCancel) return EReason::Outside;
				Scene.Reset();
				for (int32 J = 0; J < Pending.Num(); ++J) Scene.Add(Pending[J], Out[J]);
				bSceneValid = true;
			}
			const FGate& G = Scene[Item];
			if (G.Redundant()) return EReason::Redundant;
			return G.NewArea < Settings.MinNewArea ? EReason::NoArea : EReason::Pass;
		};
		auto Reject = [&](EReason Reason)
		{
			switch (Reason)
			{
			case EReason::Angle: ++Stats.RejectedAngle; break;
			case EReason::Deformation: ++Stats.RejectedDeformation; break;
			case EReason::Horizontal: ++Stats.RejectedHorizontal; break;
			case EReason::Redundant: ++Stats.RejectedRedundant; break;
			case EReason::NoArea: ++Stats.RejectedNoArea; break;
			default: break;
			}
		};
		int32 Accepted = 0;
		auto Accept = [&](int32 Item)
		{
			const FItem& It = Items[Item];
			FRolloutRock Rock;
			Rock.Geo = It.Geo;
			Rock.Position = FVector3d(It.Row.R0.W, It.Row.R1.W, It.Row.R2.W);
			Rock.Rotation = ToQuat(RowMatrix(It.Row));
			Rock.Anchor = It.Contact;
			Rock.Round = Round;
			Rock.Repair = It.Kind;
			Rock.Deformation = It.Gate.Deformation;
			Rock.Horizontal = It.Gate.HorizontalHits ? It.Gate.HorizontalSum/It.Gate.HorizontalHits : -1.f;
			Rock.NewArea = Scene.Contains(Item) ? Scene[Item].NewArea : -1.f;
			FRow Row = It.Row;
			Row.Info = FIntVector4(It.Geo, It.Class, 0, 0);
			AddRock(Rock, Row, It.Class);
			bSceneValid = false;
			++Accepted;
			++RoundAccepted;
			++Stats.Accepted;
		};
		auto Repair = [&](int32 Candidate) -> int32
		{
			++Stats.RepairAttempted;
			int32 AreaChecks = 0;
			for (int32 Alt : Alternatives[Candidate])
			{
				Visited[Alt] = true;
				if (IsClone(Items[Alt].Class, Items[Alt].Contact, RowMatrix(Items[Alt].Row), Items[Alt].Geo))
				{
					++Stats.RepairSkipped;
					continue;
				}
				++Stats.RepairAlternatives;
				const EReason Reason = Decide(Alt);
				if (Reason == EReason::Pass)
				{
					++Stats.Repaired;
					ProgressRepairedValue = Stats.Repaired;
					return Alt;
				}
				if ((Reason == EReason::Redundant || Reason == EReason::NoArea) && ++AreaChecks >= Settings.RepairAreaChecks) break;
			}
			++Stats.RepairFailed;
			return INDEX_NONE;
		};
		TArray<int32> Deferred;
		int32 Retried = 0;
		const int32 Pool = FMath::Min(K, Order.Num());
		for (int32 Position = 0; Position < Pool+Deferred.Num(); ++Position)
		{
			if (!WaitForWork()) return;
			if (Accepted >= Budget) break;
			if (Position >= Pool)
			{
				// Deferred horizontal-distance rejections: repaired after the pool, into slots left empty.
				const int32 C = Deferred[Position-Pool];
				++Retried;
				const int32 Alt = Repair(C);
				if (Alt != INDEX_NONE) Accept(Alt);
				else Reject(EReason::Horizontal);
				continue;
			}
			const int32 C = int32(Order[Position]);
			if (C < 0 || C >= K) continue;
			Visited[C] = true;
			++Stats.Proposed;
			ProgressProposedValue = Stats.Proposed;
			if (IsClone(Items[C].Class, Items[C].Contact, RowMatrix(Items[C].Row), Items[C].Geo))
			{
				++Stats.Clones;
				continue;
			}
			const EReason Reason = Decide(C);
			if (Reason == EReason::Pass) Accept(C);
			else if (Reason == EReason::Horizontal) Deferred.Add(C);
			else if (Reason == EReason::Deformation)
			{
				const int32 Alt = Repair(C);
				if (Alt != INDEX_NONE) Accept(Alt);
				else Reject(Reason);
			}
			else Reject(Reason);
		}
		for (int32 I = Retried; I < Deferred.Num(); ++I) Reject(EReason::Horizontal);
		Stats.SecondsWindows += FPlatformTime::Seconds()-Start;
	}

	void FTileRollout::FinishRound()
	{
		Stats.RoundLog.Add(FString::Printf(TEXT("round %d: accepted %d, total %d"), Round, RoundAccepted, Rocks.Num()));
		++Stats.Rounds;
		ProgressRoundValue = Stats.Rounds;
		// Windows whose crop meets a rock placed this round get a new policy input next round.
		for (int32 W = 0; W < Terrain->Windows.Num(); ++W)
		{
			const FIntVector Lo = Terrain->Windows[W], Hi = Lo+FIntVector(FTileTerrain::CropX, FTileTerrain::CropY, FTileTerrain::CropZ);
			for (int32 I = Snapshot; I < Rocks.Num() && !WindowDirty[W]; ++I)
				WindowDirty[W] = FootHi[I].X >= Lo.X && FootHi[I].Y >= Lo.Y && FootHi[I].Z >= Lo.Z && FootLo[I].X < Hi.X && FootLo[I].Y < Hi.Y && FootLo[I].Z < Hi.Z;
		}
		if (RoundAccepted == 0)
		{
			if (Stats.StopReason.IsEmpty()) Stats.StopReason = Requested.Num() ? TEXT("no_accepted_candidates") : TEXT("model_stop");
			FinishWalk();
		}
		else if (++Round >= Settings.Rounds)
		{
			Stats.StopReason = TEXT("round_limit");
			FinishWalk();
		}
		else Stage = EStage::Encoders;
		RoundAccepted = 0;
		Snapshot = Rocks.Num();
	}

	void FTileRollout::FinishWalk()
	{
		if (PendingSceneAdds.Num()) RunGraph({});
		const double Half = Settings.Core*.5;
		ResultIndices.Reset();
		for (int32 I = 0; I < Rocks.Num(); ++I)
			if (Rocks[I].Round >= 0 && FMath::Abs(Rocks[I].Anchor.X) < Half && FMath::Abs(Rocks[I].Anchor.Y) < Half) ResultIndices.Add(I);
		Stage = Settings.bRefine && ResultIndices.Num() ? EStage::Refine : EStage::Done;
		ProgressPhase = Stage == EStage::Refine ? EProgress::Refining : EProgress::Done;
	}

	bool FTileRollout::Step()
	{
		if (!WaitForWork() && Stage != EStage::Done)
		{
			Stats.StopReason = TEXT("cancelled");
			ProgressPhase = EProgress::Cancelled;
			Stage = EStage::Done;
		}
		switch (Stage)
		{
		case EStage::Setup:
			if (!PrepareTerrain() || !WaitForWork())
			{
				Stats.StopReason=bCancel?TEXT("cancelled"):FString::Printf(TEXT("Terrain preparation failed: %s"),*Stats.StopReason);
				Stage=EStage::Done; return false;
			}
			Setup();
			Stage = EStage::Encoders;
			return true;
		case EStage::Encoders:
			RunEncoders();
			if (Stage == EStage::Done) return false;
			if (bCancel) return true;
			NextWindow = 0;
			if (Requested.IsEmpty()) FinishRound();
			else Stage = EStage::Windows;
			return Stage != EStage::Done;
		case EStage::Windows:
			RunWindow(Requested[NextWindow++]);
			if (Stage == EStage::Done) return false;
			if (bCancel) return true;
			if (NextWindow >= Requested.Num()) FinishRound();
			return Stage != EStage::Done;
		case EStage::Refine:
			Refine();
			Stage = EStage::Done;
			return false;
		default:
			return false;
		}
	}

	TArray<FRolloutRock> FTileRollout::NewRocks() const
	{
		TArray<FRolloutRock> Out;
		for (int32 I : ResultIndices) Out.Add(Rocks[I]);
		return Out;
	}

	void FTileRollout::Refine()
	{
		const double Start = FPlatformTime::Seconds();
		const FArray* Contacts = Package->Find(TEXT("asset/contacts"));
		const FArray* Frames = Package->Find(TEXT("asset/frames"));
		const TConstArrayView64<int32> ClassOf = Package->Find(TEXT("asset/class_of_geo"))->View<int32>();
		// Rock r < Frozen: a validated neighbour, held in place; then the new rocks in the core.
		TArray<int32> Index;
		for (int32 I = 0; I < Rocks.Num(); ++I) if (Rocks[I].Round < 0) Index.Add(I);
		const int32 Frozen = Index.Num();
		Index.Append(ResultIndices);
		const int32 R = Index.Num(), G = Package->GridDegrees.Num(), K = 1+27*G;
		auto AboveTerrain = [this](const FVector3d& P)
		{
			double Height;
			FVector3d Normal;
			Terrain->Surface(P.X, P.Y, Height, Normal);
			return P.Z-Height;
		};
		TArray<double> Limit;
		for (int32 I : Index) Limit.Add(AboveTerrain(Rocks[I].Anchor)+Settings.RefineLift);
		// Candidates (ds_layout_refine.local_poses): slot 0 the current pose, then 27 contacts within 1/3 voxel of its contact
		// (sub index = (ix * 3 + iy) * 3 + iz over the steps 0, -1, +1) x the 39 grid deflections. Known: the status where
		// the CPU decides it (a frozen rock's moves, contacts off the field or above the lift limit), -1 for the GPU gates.
		TArray<FRow> Cand;
		TArray<FVector3d> CandContact;
		TArray<int32> Known;
		Cand.SetNum(R*K);
		CandContact.SetNum(R*K);
		Known.Init(-1, R*K);
		const float Offsets[3] = {0.f, -1.f/3, 1.f/3};
		const int32 Step[3] = {0, -1, 1};
		auto Build = [&](int32 Rk, const FRow& Pose, const FVector3d& Anchor)
		{
			const int32 Geo = Pose.Info.X;
			FMatrix44d A = FMatrix44d::Identity;
			for (int32 Row = 0; Row < 3; ++Row)
				for (int32 Col = 0; Col < 3; ++Col) A.M[Row][Col] = Frames->View<float>()[9*Geo+3*Row+Col];
			const FMatrix44d At = Transpose3(A);
			const FVector3d Local = Vec3(Contacts, Geo);
			FRow Base = Pose;
			Base.Info = FIntVector4(Geo, ClassOf[Geo], 0, 0);
			Cand[Rk*K] = Base;
			CandContact[Rk*K] = Anchor;
			Known[Rk*K] = -1;
			int32 Slot = Rk*K+1;
			for (float Ox : Offsets)
				for (float Oy : Offsets)
					for (float Oz : Offsets)
					{
						const FVector3d Contact = Terrain->StableContact(Anchor+FVector3d(Ox, Oy, Oz)*FTileTerrain::Voxel);
						const bool bOn = Terrain->OnField(Contact.X, Contact.Y);
						FMatrix44d Frame = FMatrix44d::Identity;
						if (bOn)
						{
							double Height;
							FVector3d Normal;
							Terrain->Surface(Contact.X, Contact.Y, Height, Normal);
							Frame = SlopeFrame(Normal);
						}
						const int32 Flags = bOn && AboveTerrain(Contact) > Limit[Rk]+1e-6 ? 2 : 0;
						const int32 Decided = Rk < Frozen || !bOn ? int32(EGateStatus::Footprint) : Flags ? int32(EGateStatus::Lift) : -1;
						for (int32 D = 0; D < G; ++D, ++Slot)
						{
							const FMatrix44d Rot = Multiply(Multiply(Frame, Package->GridRelative[D]), At);
							Cand[Slot] = MakeGpuRow(Rot, Contact-Apply(Rot, Local), Geo, ClassOf[Geo], Flags);
							if (!bOn) Cand[Slot].R0.X = std::numeric_limits<float>::quiet_NaN();
							CandContact[Slot] = Contact;
							Known[Slot] = Decided;
						}
					}
		};
		for (int32 Rk = 0; Rk < R; ++Rk)
		{
			if (!WaitForWork()) return;
			Build(Rk, GpuRows[Index[Rk]], Rocks[Index[Rk]].Anchor);
		}
		Stats.SecondsRefineBuild += FPlatformTime::Seconds()-Start;

		// The candidates' records (gate status, cover list) live on the GPU; the CPU only decides which slots to evaluate.
		TArray<uint32> Area;
		uint64 TotalArea = 0;
		for (const FVector4f& T : Rules->Targets)
		{
			Area.Add(uint32(FMath::RoundToInt64(double(T.W)*1e4)));
			TotalArea += Area.Last();
		}
		FRefineBuffers Buffers;
		Buffers.Rocks = uint32(R);
		Buffers.Slots = uint32(K);
		Buffers.Targets = uint32(Area.Num());
		{
			// The current poses (slot 0) get every gate now; the other candidates get the horizontal-distance gate only when
			// a rock chooses them (it costs most of the gate time and rejects few).
			TArray<int32> Initial = Known;
			for (int32& Status : Initial) if (Status < 0) Status = int32(EGateStatus::Footprint);
			TArray<uint32> Checked;
			Checked.Init(0u, R*K);
			for (int32 Rk = 0; Rk < R; ++Rk) Checked[Rk*K] = 1;
			RunGraph([&](FRDGBuilder& Graph) -> TFunction<void()>
			{
				Buffers.Create(Graph, Initial, Checked, Area);
				return {};
			});
		}
		uint32 PoolSize = 0;
		FGateSettings Check;                                      // every gate
		Check.HorizontalCap = Settings.HorizontalCap;
		Check.DeformationLimit = Settings.DeformationLimit;
		FGateSettings Unprobed = Check, ProbeOnly = Check;        // all but the horizontal-distance gate; that gate alone
		Unprobed.HorizontalCap = -1;
		ProbeOnly.DeformationLimit = -1;
		const float ProbeSpacing = CVarRefineProbeSpacing.GetValueOnAnyThread();
		auto AddGates = [&](FRDGBuilder& Graph, FRDGBufferRef Poses, FRDGBufferRef GateBuffer, const TArray<FRow>& Rows, const FGateSettings& GateSettings)
		{
			FGateSettings Initial = GateSettings;
			if (ProbeSpacing > 0) Initial.HorizontalCap = -1;
			AddPerRockGates(Graph, *Package, Gpu->Rules, Poses, 0, Rows.Num(), GateBuffer, Initial);
			if (ProbeSpacing > 0 && GateSettings.HorizontalCap >= 0) AddCoveredPointProbe(Graph, *Package, Gpu->Rules, Poses, 0, Rows.Num(), GateBuffer, GateSettings, Rows, ProbeSpacing);
		};
		constexpr int32 Batch = 8192;
		constexpr uint32 EntriesPerCandidate = 128, EntriesSlack = 1u << 18;   // pool estimate; a pass that overflows is repeated at the exact size
		// Gates and cover lists of the listed slots, in graphs of a bounded size and without reading anything back but the
		// pool cursor at the end.
		auto Evaluate = [&](const TArray<int32>& List, const FGateSettings& Gates)
		{
			if (List.IsEmpty()) return;
			const double GateStart = FPlatformTime::Seconds();
			Stats.RefineCandidates += List.Num();
			uint32 Capacity = FMath::Max(Buffers.PoolCapacity, PoolSize+EntriesPerCandidate*uint32(List.Num())+EntriesSlack);
			while (!bCancel)
			{
				TArray<uint32> Cursor;
				for (int32 B0 = 0; B0 < List.Num() && !bCancel; B0 += Batch)
				{
					const int32 N = FMath::Min(Batch, List.Num()-B0);
					const bool bLast = B0+Batch >= List.Num();
					TArray<FRow> Rows;
					TArray<uint32> Slots;
					for (int32 I = 0; I < N; ++I)
					{
						Rows.Add(Cand[List[B0+I]]);
						Slots.Add(uint32(List[B0+I]));
					}
					RunGraph([&](FRDGBuilder& Graph) -> TFunction<void()>
					{
						FRoofCoverOutput Out;
						Out.Pool = B0 == 0 ? Buffers.PreparePool(Graph, PoolSize, Capacity) : Graph.RegisterExternalBuffer(Buffers.Pool);
						Out.Cursor = Graph.RegisterExternalBuffer(Buffers.Cursor);
						Out.Status = Graph.RegisterExternalBuffer(Buffers.Status);
						Out.Offsets = Graph.RegisterExternalBuffer(Buffers.CoverOffset);
						Out.Counts = Graph.RegisterExternalBuffer(Buffers.CoverCount);
						Out.Capacity = Capacity;
						Out.Slots = CreateStructuredBuffer(Graph, TEXT("PD.Refine.Slots"), Slots);
						FRDGBufferRef Poses = CreateStructuredBuffer(Graph, TEXT("PD.Refine.Candidates"), Rows);
						FRDGBufferRef GateBuffer = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FGate), N), TEXT("PD.Refine.Gates"));
						AddGates(Graph, Poses, GateBuffer, Rows, Gates);
						AddRoofCover(Graph, *Package, Gpu->Rules, Poses, N, GateBuffer, Out);
						return bLast ? Read(Graph, Out.Cursor, 1, Cursor) : TFunction<void()>();
					});
				}
				if (Cursor.IsEmpty()) break;
				if (Cursor[0] <= Capacity)
				{
					PoolSize = Cursor[0];
					break;
				}
				Capacity = Cursor[0];
				++Stats.RefinePoolRetries;
			}
			Stats.SecondsRefineGates += FPlatformTime::Seconds()-GateStart;
		};
		{
			TArray<int32> Poses, List;
			for (int32 Slot = 0; Slot < R*K; ++Slot)
			{
				if (Slot%K == 0) Poses.Add(Slot);
				else if (Known[Slot] < 0) List.Add(Slot);
				else if (Slot/K >= Frozen) ++Stats.RefineSkipped;
			}
			Evaluate(Poses, Check);
			Evaluate(List, Unprobed);
		}
		if (bCancel)
		{
			Stats.StopReason = TEXT("cancelled");
			return;
		}
		RunGraph([&](FRDGBuilder& Graph) -> TFunction<void()>
		{
			Buffers.AddTotals(Graph);
			return {};
		});

		// Parallel best responses until no rock moves, then rebuild the candidates of rocks whose contact moved.
		constexpr int32 MinGain = 100;                            // 0.01 m2
		uint64 Before = 0, After = 0;
		TArray<uint32> Current;
		Current.Init(0, R);
		TArray<bool> Moved;
		Moved.Init(false, R);
		// A rebuilt candidate coincides with an earlier one of the rock when the contacts agree to 0.1 mm (they differ only
		// by float rounding) and so do the poses; it then keeps that earlier pose and its record.
		auto Same = [](const FRow& A, const FVector3d& ContactA, const FRow& B, const FVector3d& ContactB)
		{
			if (!(ContactA-ContactB).IsNearlyZero(1e-4) || A.Info != B.Info) return false;
			const bool bOffA = FMath::IsNaN(A.R0.X), bOffB = FMath::IsNaN(B.R0.X);
			if (bOffA || bOffB) return bOffA && bOffB;
			const FVector4f* RowsA[3] = {&A.R0, &A.R1, &A.R2};
			const FVector4f* RowsB[3] = {&B.R0, &B.R1, &B.R2};
			for (int32 Row = 0; Row < 3; ++Row)
			{
				for (int32 Col = 0; Col < 3; ++Col) if (FMath::Abs((*RowsA[Row])[Col]-(*RowsB[Row])[Col]) > 1e-6f) return false;
				if (FMath::Abs(RowsA[Row]->W-RowsB[Row]->W) > 2e-4f) return false;
			}
			return true;
		};
		auto SubOf = [](const FIntVector& V)
		{
			auto At = [](int32 S) { return S == 0 ? 0 : S < 0 ? 1 : 2; };
			return (At(V.X)*3+At(V.Y))*3+At(V.Z);
		};
		for (int32 Pass = 0; Pass <= Settings.RefineRecenter && !bCancel; ++Pass)
		{
			const double SettleStart = FPlatformTime::Seconds();
			for (int32 Steps = 0; Steps < 4096 && !bCancel; ++Steps)
			{
				TArray<uint32> Counters, Pending;
				auto Choose = [&](bool bRecount, const TArray<FIntVector4>& Marks)
				{
					RunGraph([&](FRDGBuilder& Graph) -> TFunction<void()>
					{
						Buffers.AddMarks(Graph, Marks);
						AddRefineStep(Graph, Buffers, MinGain, bRecount);
						const TFunction<void()> ReadCounters = Read(Graph, Graph.RegisterExternalBuffer(Buffers.Counters), 4, Counters);
						const TFunction<void()> ReadPending = Read(Graph, Graph.RegisterExternalBuffer(Buffers.Pending), R, Pending);
						return [ReadCounters, ReadPending] { ReadCounters(); ReadPending(); };
					});
				};
				Choose(true, {});
				if (bCancel) break;
				++Stats.RefineSteps;
				if (Stats.RefineSteps == 1) Before = Counters[2];
				After = Counters[2];
				// Probe the horizontal distance of the chosen candidates that lack it, then choose again; nothing has moved yet.
				while (Counters[3] > 0 && !bCancel)
				{
					const int32 M = int32(FMath::Min<uint32>(Counters[3], uint32(R)));
					TArray<FRow> Rows;
					for (int32 I = 0; I < M; ++I) Rows.Add_GetRef(Cand[Pending[I]]).Info.Z |= 1;
					TArray<FGate> Probed;
					RunGraph([&](FRDGBuilder& Graph) -> TFunction<void()>
					{
						FRDGBufferRef Poses = CreateStructuredBuffer(Graph, TEXT("PD.Refine.Probe"), Rows);
						FRDGBufferRef GateBuffer = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FGate), M), TEXT("PD.Refine.ProbeGates"));
						AddGates(Graph, Poses, GateBuffer, Rows, ProbeOnly);
						return Read(Graph, GateBuffer, M, Probed);
					});
					TArray<FIntVector4> Marks;
					if (bCancel) break;
					for (int32 I = 0; I < M; ++I)
						Marks.Add(FIntVector4(int32(Pending[I]), 0, Probed[I].Status == int32(EGateStatus::Pass) ? int32(EGateStatus::Pass) : int32(EGateStatus::Horizontal), 0));
					Stats.RefineProbed += M;
					Choose(false, Marks);
				}
				Stats.RefineMoves += Counters[0];
				if (Counters[0] == 0) break;
			}
			RunGraph([&](FRDGBuilder& Graph) -> TFunction<void()> { return Read(Graph, Graph.RegisterExternalBuffer(Buffers.Current), R, Current); });
			if (bCancel) break;
			Stats.SecondsRefineSettle += FPlatformTime::Seconds()-SettleStart;
			if (Pass == Settings.RefineRecenter) break;
			TArray<int32> Shifted;
			for (int32 Rk = Frozen; Rk < R; ++Rk) if (Current[Rk] > 0 && (int32(Current[Rk])-1)/G != 0) Shifted.Add(Rk);
			if (Shifted.IsEmpty()) break;
			Stats.RefineRecentered += Shifted.Num();
			const double BuildStart = FPlatformTime::Seconds();
			TArray<FIntVector4> Updates;                          // x: slot, y: slot whose record it takes or -1, z: status without one
			TArray<int32> List;
			for (int32 Rk : Shifted)
			{
				const int32 Chosen = int32(Current[Rk]), Sub0 = (Chosen-1)/G;
				const FIntVector Shift(Step[Sub0/9], Step[(Sub0/3)%3], Step[Sub0%3]);
				const TArray<FRow> OldCand(&Cand[Rk*K], K);
				const TArray<FVector3d> OldContact(&CandContact[Rk*K], K);
				Build(Rk, OldCand[Chosen], OldContact[Chosen]);
				Updates.Add(FIntVector4(Rk*K, Rk*K+Chosen, 0, 0));
				for (int32 Sub = 0; Sub < 27; ++Sub)
				{
					// The new contact at this step is the old one at step + shift, when that was among the old 27.
					const FIntVector Old = FIntVector(Step[Sub/9], Step[(Sub/3)%3], Step[Sub%3])+Shift;
					const int32 First = Rk*K+1+Sub*G, OldFirst = 1+SubOf(Old)*G;
					const bool bReuse = FMath::Abs(Old.X) <= 1 && FMath::Abs(Old.Y) <= 1 && FMath::Abs(Old.Z) <= 1
						&& Same(Cand[First], CandContact[First], OldCand[OldFirst], OldContact[OldFirst]);
					for (int32 D = 0; D < G; ++D)
					{
						const int32 Slot = First+D;
						if (bReuse)
						{
							Cand[Slot] = OldCand[OldFirst+D];
							CandContact[Slot] = OldContact[OldFirst+D];
							Updates.Add(FIntVector4(Slot, Rk*K+OldFirst+D, 0, 0));
							++Stats.RefineReused;
						}
						else if (Known[Slot] >= 0)
						{
							Updates.Add(FIntVector4(Slot, -1, Known[Slot], 0));
							++Stats.RefineSkipped;
						}
						else
						{
							// Evaluated below; the update clears the slot's old record first (unprobed, no cover).
							Updates.Add(FIntVector4(Slot, -1, int32(EGateStatus::Footprint), 0));
							List.Add(Slot);
						}
					}
				}
				Current[Rk] = 0;
				Moved[Rk] = true;
			}
			Stats.SecondsRefineBuild += FPlatformTime::Seconds()-BuildStart;
			RunGraph([&](FRDGBuilder& Graph) -> TFunction<void()>
			{
				Buffers.AddUpdates(Graph, Updates);
				return {};
			});
			Evaluate(List, Unprobed);
			if (bCancel) break;
			RunGraph([&](FRDGBuilder& Graph) -> TFunction<void()>
			{
				Buffers.SetCurrent(Graph, Current);
				Buffers.AddTotals(Graph);
				return {};
			});
		}
		if (bCancel)
		{
			Stats.StopReason = TEXT("cancelled");
			return;
		}
		// The moved rocks take their chosen candidate pose.
		for (int32 Rk = Frozen; Rk < R; ++Rk)
		{
			const int32 C = Rk*K+int32(Current[Rk]);
			if (!Moved[Rk] && Current[Rk] == 0) continue;
			FRolloutRock& Rock = Rocks[Index[Rk]];
			Rock.Position = FVector3d(Cand[C].R0.W, Cand[C].R1.W, Cand[C].R2.W);
			Rock.Rotation = ToQuat(RowMatrix(Cand[C]));
			Rock.Anchor = CandContact[C];
			GpuRows[Index[Rk]] = Cand[C];
			GpuRows[Index[Rk]].Info.Z = 0;
			++Stats.RefineMoved;
		}
		Stats.RefineCoverageBefore = TotalArea ? double(Before)/TotalArea : 0;
		Stats.RefineCoverageAfter = TotalArea ? double(After)/TotalArea : 0;
		Stats.RefineCoverEntries = PoolSize;
		{
			TArray<int32> Final;
			RunGraph([&](FRDGBuilder& Graph) -> TFunction<void()> { return Read(Graph, Graph.RegisterExternalBuffer(Buffers.Status), R*K, Final); });
			for (int32 Slot = Frozen*K; Slot < Final.Num(); ++Slot) ++Stats.RefineStatus[FMath::Clamp(Final[Slot], 0, 5)];
		}

		const double PruneStart = FPlatformTime::Seconds();
		// Moves can leave a rock whose cover the others now hold, or a redundant one. Replay the placement order on a fresh
		// placement context (neighbours first) and drop rocks that fail the context gates: they add no coverage of their own.
		RunGraph([&](FRDGBuilder& Graph) -> TFunction<void()>
		{
			Gpu->Rules.Create(Graph, *Rules);
			return {};
		});
		for (int32 Rk = 0; Rk < Frozen; ++Rk) PendingSceneAdds.Add(GpuRows[Index[Rk]]);
		// Two rocks interact in the placement context only where their collision boxes overlap in plan (coverage is counted
		// under a roof whatever the height): a padded circle around each box. A rock's level is one more than the highest
		// level among the earlier rocks it overlaps, so the rocks of one level are independent of each other and of every
		// later rock, and each level is one evaluation.
		const FArray* ColLo = Package->Find(TEXT("rules/col_lo"));
		const FArray* ColHi = Package->Find(TEXT("rules/col_hi"));
		const int32 N = ResultIndices.Num();
		TArray<FBox2D> Boxes;
		TArray<int32> Level;
		int32 Levels = 0;
		for (int32 P = 0; P < N; ++P)
		{
			const FRow& Row = GpuRows[ResultIndices[P]];
			const int32 Geo = Row.Info.X;
			const FVector3d Lo = Vec3(ColLo, Geo), Hi = Vec3(ColHi, Geo), Mid = (Lo+Hi)*.5;
			const FVector3d Center = Apply(RowMatrix(Row), FVector3d(Mid.X, -Mid.Z, Mid.Y))+FVector3d(Row.R0.W, Row.R1.W, Row.R2.W);
			const double Radius = (Hi-Lo).Length()*.5+1.;
			Boxes.Add(FBox2D(FVector2D(Center.X-Radius, Center.Y-Radius), FVector2D(Center.X+Radius, Center.Y+Radius)));
			int32 Mine = 0;
			for (int32 Q = 0; Q < P; ++Q) if (Level[Q] >= Mine && Boxes[P].Intersect(Boxes[Q])) Mine = Level[Q]+1;
			Level.Add(Mine);
			Levels = FMath::Max(Levels, Mine+1);
		}
		Stats.RefineLevels = Levels;
		TArray<bool> Keep;
		Keep.Init(false, N);
		for (int32 L = 0; L < Levels && !bCancel; ++L)
		{
			TArray<int32> Members;
			for (int32 P = 0; P < N; ++P) if (Level[P] == L) Members.Add(P);
			for (int32 M0 = 0; M0 < Members.Num() && !bCancel; M0 += MaxSceneBatch)
			{
				const int32 Count = FMath::Min(MaxSceneBatch, Members.Num()-M0);
				TArray<FRow> Poses;
				for (int32 I = 0; I < Count; ++I) Poses.Add(GpuRows[ResultIndices[Members[M0+I]]]);
				const TArray<FGate> Context = EvaluateScene(Poses);
				if (bCancel) break;
				for (int32 I = 0; I < Count; ++I)
				{
					const int32 P = Members[M0+I];
					if (Context[I].Redundant()) ++Stats.RefinePrunedRedundant;
					else if (Context[I].NewArea < Settings.MinNewArea) ++Stats.RefinePrunedNoArea;
					else
					{
						Keep[P] = true;
						PendingSceneAdds.Add(GpuRows[ResultIndices[P]]);
					}
				}
			}
		}
		if (bCancel)
		{
			Stats.StopReason = TEXT("cancelled");
			return;
		}
		if (PendingSceneAdds.Num()) RunGraph({});
		TArray<int32> Kept;
		for (int32 P = 0; P < N; ++P) if (Keep[P]) Kept.Add(ResultIndices[P]);
		ResultIndices = MoveTemp(Kept);
		Stats.SecondsRefinePrune = FPlatformTime::Seconds()-PruneStart;
		Stats.SecondsRefine = FPlatformTime::Seconds()-Start;
	}
}
