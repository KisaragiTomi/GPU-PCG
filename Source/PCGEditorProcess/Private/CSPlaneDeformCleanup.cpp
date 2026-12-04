#include "CSPlaneDeformInternal.h"
#include "Landscape.h"
#include "LandscapeInfo.h"
#include "LandscapeComponent.h"
#include "Engine/StaticMesh.h"
#include "LandscapeEdit.h"
#include "LandscapeEditLayer.h"
#include "ScopedTransaction.h"

namespace CSPlaneDeform
{
TArray<int32> SelectRedundant(const FInput& Input,const TArray<uint32>& Membership,float MinCollision,float MinRepeat)
{
	const int32 N=Input.Poses.Num(),P=Input.Points.Num(),Words=FMath::DivideAndRoundUp(P,32);
	TArray<int32> Kept;
	if (Membership.Num()!=N*Words) return Kept;
	TArray<TArray<int32>> Owners,IDs; Owners.SetNum(P); IDs.SetNum(N);
	TArray<int32> Counts,VolumeSize,Overlapped; Counts.Init(0,P); VolumeSize.Init(0,N); Overlapped.Init(0,N);
	TArray<FVector2D> Areas,Unique; Areas.Init(FVector2D::ZeroVector,N); Unique.Init(FVector2D::ZeroVector,N);
	TArray<bool> Active; Active.Init(true,N);
	for (int32 J=0;J<N;++J) for (int32 K=0;K<P;++K) if ((Membership[J*Words+K/32]&(1u<<(K%32)))!=0)
	{
		Owners[K].Add(J); IDs[J].Add(K); ++Counts[K];
		if (Input.Points[K].W>=0) Areas[J][FMath::RoundToInt(Input.Directions[K].W)]+=Input.Points[K].W;
	}
	for (int32 K=0;K<P;++K)
	{
		const float Weight=Input.Points[K].W;
		if (Weight<0)
		{
			const int32 Owner=FMath::RoundToInt(-Weight)-1; ++VolumeSize[Owner];
			if (Counts[K]>0) ++Overlapped[Owner];
		}
		else if (Counts[K]==1) Unique[Owners[K][0]][FMath::RoundToInt(Input.Directions[K].W)]+=Weight;
	}
	for (int32 Remaining=N;Remaining>1;--Remaining)
	{
		int32 Winner=INDEX_NONE; double BestCost=DBL_MAX,BestLoss=DBL_MAX;
		for (int32 J=0;J<N;++J)
		{
			if (!Active[J] || (Input.MutableCleanupPoses.Num() && !Input.MutableCleanupPoses[J])) continue;
			const double Overlap=double(Overlapped[J])/FMath::Max(1,VolumeSize[J]);
			if (Overlap+.000001<MinCollision) continue;
			double Cost=0,Loss=0; bool Allowed=true;
			for (int32 F=0;F<2;++F)
			{
				const double Contribution=FMath::Clamp(Unique[J][F],0.,Areas[J][F]);
				const double Share=Areas[J][F]>.000001?Contribution/Areas[J][F]:0;
				Cost+=Share; Loss+=Contribution;
				if (1-Share+.000001<MinRepeat) Allowed=false;
			}
			Cost/=FMath::Max(Overlap,.000001);
			if (Allowed && (Cost<BestCost-1e-9 || (FMath::IsNearlyEqual(Cost,BestCost,1e-9)&&Loss<BestLoss)))
			{
				Winner=J; BestCost=Cost; BestLoss=Loss;
			}
		}
		if (Winner==INDEX_NONE) break;
		Active[Winner]=false;
		for (int32 K:IDs[Winner])
		{
			--Counts[K]; const float Weight=Input.Points[K].W;
			if (Weight<0)
			{
				const int32 Owner=FMath::RoundToInt(-Weight)-1;
				if (Counts[K]==0) --Overlapped[Owner];
			}
			else if (Counts[K]==1) for (int32 Owner:Owners[K]) if (Active[Owner]) Unique[Owner][FMath::RoundToInt(Input.Directions[K].W)]+=Weight;
		}
	}
	for (int32 J=0;J<N;++J) if (Active[J]) Kept.Add(J);
	return Kept;
}
static bool BuildCleanupSamples(FInput& Input,ALandscape* L,FGuid Layer,const FIntRect& Extent,float SteepSlope)
{
	const int32 Width=Extent.Width()+1,Height=Extent.Height()+1;
	FLandscapeEditDataInterface Edit(L->GetLandscapeInfo()); TArray<uint16> Heights; Heights.SetNumUninitialized(Width*Height);
	const FTransform Transform=L->GetTransform();
	for (int32 Field=0;Field<2;++Field)
	{
		if (Field==0) { if (!ReadSculptHeights(L,Layer,Extent,Heights)) return false; }
		else { Edit.SetEditLayer(FGuid()); Edit.GetHeightDataFast(Extent.Min.X,Extent.Min.Y,Extent.Max.X,Extent.Max.Y,Heights.GetData(),0); }
		auto Point=[&](int32 X,int32 Y) { return ToSource(Transform.TransformPosition(FVector(Extent.Min.X+X,Extent.Min.Y+Y,LandscapeDataAccess::GetLocalHeight(Heights[Y*Width+X])))); };
		auto Triangle=[&](FVector3f A,FVector3f B,FVector3f C)
		{
			FVector3f Cross=FVector3f::CrossProduct(C-A,B-A); if (Cross.Y<0) Cross=-Cross;
			const float Area=Cross.Size()*.5f; if (Area<.000001f) return;
			const FVector3f Normal=Cross.GetSafeNormal();
			if (Normal.Y>FMath::Cos(FMath::DegreesToRadians(SteepSlope))+.000001f) return;
			const FVector3f Weights[]={FVector3f(.6f,.2f,.2f),FVector3f(.2f,.6f,.2f),FVector3f(.2f,.2f,.6f),FVector3f(.45f,.45f,.1f)};
			for (const FVector3f& W:Weights) { Input.Points.Add(FVector4f(A*W.X+B*W.Y+C*W.Z,Area/4)); Input.Directions.Add(FVector4f(Normal,float(Field))); }
		};
		for (int32 Y=0;Y<Height-1;++Y) for (int32 X=0;X<Width-1;++X)
		{
			Triangle(Point(X,Y+1),Point(X+1,Y+1),Point(X,Y)); Triangle(Point(X+1,Y+1),Point(X+1,Y),Point(X,Y));
		}
	}
	for (int32 J=0;J<Input.Poses.Num();++J)
	{
		if (Input.MutableCleanupPoses.Num() && !Input.MutableCleanupPoses[J]) continue;
		const auto& Pose=Input.Poses[J]; const auto& A=Input.Library->Assets[FMath::RoundToInt(Pose.Origin.W)];
		for (int32 K=0;K<A.Data.Z;++K)
		{
			const auto V=Input.Library->Samples[A.Data.Y+K];
			const FVector3f P=FVector3f(Pose.X)*V.X+FVector3f(Pose.Y)*V.Y+FVector3f(Pose.Z)*V.Z+FVector3f(Pose.Origin);
			Input.Points.Add(FVector4f(P,-float(J+1))); Input.Directions.Add(FVector4f(0,0,0,0));
		}
	}
	return true;
}

}

void AMLScatter::CleanOverlaps()
{
	using namespace CSPlaneDeform;
	StopWork(); ALandscape* L=FindLandscape();
	if (!L || !L->GetLandscapeInfo() || Placements.Num()<2) { SetStatus(TEXT("Cleanup needs a Landscape and at least two rocks.")); return; }
	if (!Session) Session=MakeShared<FCSPlaneDeformSession,ESPMode::ThreadSafe>();
	if (!Session->Library)
	{
		Session->Library=MakeShared<FLibrary,ESPMode::ThreadSafe>(); FString Error;
		if (!LoadLibrary(*Session->Library,Error)) { Session->Library.Reset(); SetStatus(Error); return; }
	}
	auto I=MakeShared<FInput,ESPMode::ThreadSafe>(); I->Library=Session->Library; I->bQueryMembership=true; I->FlowWeight=0;
	for (const auto& P:Placements)
	{
		if (P.AssetIndex<0 || P.AssetIndex>=5 || !P.Transform.IsValid()) { SetStatus(TEXT("Cleanup found an invalid rock transform or asset index.")); return; }
		I->Poses.Add(SourcePose(P));
	}
	L->ForceLayersFullUpdate();
	FIntRect Extent; if (!L->GetLandscapeInfo()->GetLandscapeExtent(Extent)) return;
	int64 LoadedQuads=0;
	for (const auto& Pair:L->GetLandscapeInfo()->XYtoComponentMap) if (Pair.Value) LoadedQuads+=int64(Pair.Value->ComponentSizeQuads)*Pair.Value->ComponentSizeQuads;
	if (LoadedQuads!=int64(Extent.Width())*Extent.Height()) { SetStatus(TEXT("Overlap cleanup needs a contiguous loaded Landscape region.")); return; }
	const int32 Width=Extent.Width()+1,Height=Extent.Height()+1;
	if (int64(Width)*Height>4194304) { SetStatus(TEXT("Load a Landscape region of at most four million vertices for overlap cleanup.")); return; }
	const FLandscapeLayer* Base=L->GetLayerConst(0);
	if (!Base || !Base->EditLayer) return;
	if (!BuildCleanupSamples(*I,L,OwnedEditLayerGuid,Extent,GetSettings().SteepSlope)) { SetStatus(TEXT("Could not read the Landscape for cleanup.")); return; }
	if (I->Poses.Num()>65535 || EstimateJobBytes(*I)>JobBudgetBytes) { SetStatus(TEXT("Cleanup exceeds its GPU reservation (including membership readback); load a smaller Landscape region.")); return; }
	Session->Job=MakeShared<FGpuJob,ESPMode::ThreadSafe>(); Session->Job->Input=I; Session->bGenerating=true;
	SetStatus(TEXT("GPU overlap cleanup: checking collision and both fixed terrain surfaces."));
	StartJob(Session->Job,FMath::Clamp(GetSettings().CandidateGroupsPerTick,1,8192));
}

void AMLScatter::AdvanceTeacherCleanup()
{
	using namespace CSPlaneDeform;
	auto& S=*Session;
	auto* L=S.Landscape.Get();
	if (!L) { Cancel(); SetStatus(TEXT("Teacher cleanup lost its Landscape.")); return; }
	if (S.TeacherCleanupGroups.IsEmpty())
	{
		const int32 Removed=S.TeacherRemovedRows.Num();
		if (Removed)
		{
			Modify();
			auto Rows=S.TeacherRemovedRows.Array(); Rows.Sort();
			for (int32 Row:Rows) MarkRockTerrainDirty(Placements[Row]);
			RemoveIndexedPlacements(Rows); ReconcileRocks();
			for (const auto& Pair:S.TerrainDirty) UpdateTileLandscape(Pair.Value);
			S.TerrainDirty.Reset();
			PublishedRocks=FMath::Max(0,PublishedRocks-Removed);
		}
		S.TeacherRemovedRows.Reset(); S.bTeacherCleanup=false; S.bGenerating=false; bIsGenerating=false;
		SetStatus(FString::Printf(TEXT("Complete: %d tiles, %d rocks. Teacher cleanup removed %d."),CompletedTiles,Placements.Num(),Removed));
		return;
	}
	auto Mutable=S.TeacherCleanupGroups.Pop(EAllowShrinking::No);
	FBox2D Area(ForceInit);
	for (int32 Row:Mutable)
	{
		const auto& P=Placements[Row];
		const FBox Bounds=RockMeshes[P.AssetIndex]->GetBoundingBox().TransformBy(P.Transform);
		Area+=FVector2D(Bounds.Min); Area+=FVector2D(Bounds.Max);
	}
	// Include all rocks that can affect the candidates' collision and repeat ratios.
	const FBox2D Query=Area.ExpandBy(S.Library->Halo*100.);
	S.TeacherCleanupRows=FindPlacements(DirtyTileRange(Query,PlacementGridOrigin.GetValue()));
	S.TeacherCleanupRows.RemoveAll([&](int32 Row) { return S.TeacherRemovedRows.Contains(Row); });
	if (S.TeacherCleanupRows.Num()<2) return;
	const FVector Lo=S.LandscapeTransform.InverseTransformPosition(FVector(Area.Min,0)),Hi=S.LandscapeTransform.InverseTransformPosition(FVector(Area.Max,0));
	FIntRect Rect(FMath::FloorToInt(Lo.X)-1,FMath::FloorToInt(Lo.Y)-1,FMath::CeilToInt(Hi.X)+1,FMath::CeilToInt(Hi.Y)+1);
	Rect.Clip(S.Extent);
	if (Rect.Width()<=0 || Rect.Height()<=0) return;
	auto Input=MakeShared<FInput,ESPMode::ThreadSafe>(); Input->Library=S.Library; Input->bQueryMembership=true; Input->FlowWeight=0;
	const TSet<int32> Eligible(Mutable);
	for (int32 Row:S.TeacherCleanupRows)
	{
		Input->Poses.Add(SourcePose(Placements[Row]));
		Input->MutableCleanupPoses.Add(Eligible.Contains(Row));
	}
	if (!BuildCleanupSamples(*Input,L,OwnedEditLayerGuid,Rect,60.f)) { Cancel(); SetStatus(TEXT("Teacher cleanup could not read the Landscape.")); return; }
	if (EstimateJobBytes(*Input)>JobBudgetBytes || Input->Poses.Num()>65535)
	{
		if (Mutable.Num()==1) { Cancel(); SetStatus(TEXT("Teacher cleanup: one rock exceeds the GPU memory budget.")); return; }
		const int32 Half=Mutable.Num()/2;
		TArray<int32> Tail(Mutable.GetData()+Half,Mutable.Num()-Half); Mutable.SetNum(Half);
		S.TeacherCleanupGroups.Add(MoveTemp(Tail)); S.TeacherCleanupGroups.Add(MoveTemp(Mutable)); return;
	}
	S.Job=MakeShared<FGpuJob,ESPMode::ThreadSafe>(); S.Job->Input=Input;
	SetStatus(FString::Printf(TEXT("Teacher cleanup: %d groups remaining, %d neighbours and candidates."),S.TeacherCleanupGroups.Num(),Input->Poses.Num()));
	StartJob(S.Job,FMath::Clamp(GetSettings().CandidateGroupsPerTick,1,8192));
}

void AMLScatter::FinishCleanup()
{
	using namespace CSPlaneDeform;
	const auto Kept=SelectRedundant(*Session->Job->Input,Session->Job->Membership,FMath::Clamp(GetSettings().MinCollisionOverlap,0.f,1.f),FMath::Clamp(GetSettings().MinTerrainRepeat,0.f,1.f));
	if (Kept.IsEmpty()) { Cancel(); SetStatus(TEXT("Cleanup returned no valid membership data; rocks retained.")); return; }
	if (Session->bTeacherCleanup)
	{
		const TSet<int32> Survivors(Kept);
		for (int32 Local=0;Local<Session->TeacherCleanupRows.Num();++Local) if (!Survivors.Contains(Local)) Session->TeacherRemovedRows.Add(Session->TeacherCleanupRows[Local]);
		RetireJob(Session->Job); Session->Job.Reset(); return;
	}
	const FScopedTransaction Transaction(NSLOCTEXT("PlaneDeform","Cleanup","Clean overlapping MLScatter rocks"));
	Modify(); TArray<FMLScatterPlacement> Remaining;
	for (int32 J:Kept) Remaining.Add(Placements[J]);
	const int32 Removed=Placements.Num()-Remaining.Num(); Placements=MoveTemp(Remaining);
	StopWork(); RefreshRocks(); SetStatus(FString::Printf(TEXT("Cleanup removed %d redundant rocks; %d remain. Undo restores them."),Removed,Placements.Num()));
}
