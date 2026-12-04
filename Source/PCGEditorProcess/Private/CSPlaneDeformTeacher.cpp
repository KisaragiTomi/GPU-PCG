#include "CSPlaneDeformTeacher.h"
#include "Math/QuatRotationTranslationMatrix.h"
#include "HAL/Event.h"
#include "RenderingThread.h"

namespace CSPlaneDeform
{
namespace
{
struct FSeed { FVector3f Sum=FVector3f::ZeroVector; FVector3f Normal=FVector3f::ZeroVector; float Area=0; TArray<FMatrix44f> Frames; };

FMatrix44f Axes(FVector3f X,FVector3f Y,FVector3f Z)
{
	FMatrix44f Result=FMatrix44f::Identity;
	Result.SetAxes(&X,&Y,&Z);
	return Result;
}
FMatrix44f ContactFrame(FVector3f Normal)
{
	const FVector3f Tangent=FVector3f::CrossProduct(FVector3f(0,1,0),Normal).GetSafeNormal(1e-12f,FVector3f(-1,0,0));
	return Axes(Tangent,FVector3f::CrossProduct(Normal,Tangent),Normal);
}
// Frozen game-teacher profile uses seed-euler with bounded offsets on all three axes.
TArray<FMatrix44f> SeedRotations(FVector3f Normal)
{
	constexpr float Degrees[]={0,-3.75f,3.75f,-7.5f,7.5f};
	const FMatrix44f Base=ContactFrame(Normal);
	const FVector3f Tangent=Base.GetScaledAxis(EAxis::X),Up(0,1,0);
	TArray<FMatrix44f> Frames; Frames.Reserve(125);
	FMatrix44f YawRotations[5];
	for (int32 I=0;I<UE_ARRAY_COUNT(Degrees);++I) YawRotations[I]=FQuatRotationMatrix44f(FQuat4f(Up,FMath::DegreesToRadians(Degrees[I])));
	for (float Pitch:Degrees)
	{
		const auto Tilt=FQuatRotationMatrix44f(FQuat4f(Tangent,FMath::DegreesToRadians(Pitch)));
		for (float Roll:Degrees)
		{
			const auto Twist=FQuatRotationMatrix44f(FQuat4f(Normal,FMath::DegreesToRadians(Roll)));
			const FMatrix44f Pitched=Base*Twist*Tilt;
			for (const auto& Yaw:YawRotations) Frames.Add(Pitched*Yaw);
		}
	}
	return Frames;
}
}

FTeacherGeometry::FTeacherGeometry()
{
	Allocation=MakeShared<FGpuJob,ESPMode::ThreadSafe>();
	Allocation->Input=MakeShared<FInput,ESPMode::ThreadSafe>();
}
FTeacherGeometry::~FTeacherGeometry()
{
	RetireJob(Allocation);
}
bool FTeacherTile::WaitForWork() const
{
	while (Paused.Load() && !Cancelled.Load()) FPlatformProcess::SleepNoStats(.01f);
	return !Cancelled.Load();
}
FVector3f FTeacherTile::GroundNormal(FVector3f P) const
{
	const int32 X=FMath::Clamp(FMath::FloorToInt(P.X),0,Extent-1),Z=FMath::Clamp(FMath::FloorToInt(P.Z),0,Extent-1);
	const int32 I=Z*(Extent+1)+X,N=Extent+1;
	const float A=Field[I],B=Field[I+1],C=Field[I+N],D=Field[I+N+1];
	return (P.X-X+P.Z-Z<=1?FVector3f(A-B,1,A-C):FVector3f(C-D,1,B-D)).GetSafeNormal();
}
bool FTeacherTile::Inside(const FVector3f& P) const
{
	const float Margin=(Extent-256)*.5f;
	if (P.X<Margin || P.X>=Margin+256 || P.Z<=Margin || P.Z>Margin+256) return false;
	if (!LandscapeXY.IsInsideOrOn(FVector2D(P.X,P.Z))) return false;
	FVector World=WorldOrigin+ToUnreal(P); World.Z=Box.GetLocation().Z;
	const FVector Local=Box.InverseTransformPosition(World);
	return FMath::Abs(Local.X)<=BoxExtent.X && FMath::Abs(Local.Y)<=BoxExtent.Y;
}
void FTeacherTile::Run()
{
	const int32 N=Extent+1,Margin=(Extent-256)/2;
	TArray<FSample> Samples;
	auto Vertex=[&](int32 X,int32 Z) { return FVector3f(X,Field[Z*N+X],Z); };
	auto Triangle=[&](FVector3f A,FVector3f B,FVector3f C)
	{
		const FVector3f Cross=FVector3f::CrossProduct(C-A,B-A),Normal=Cross.GetSafeNormal(),P=(A+B+C)/3.f;
		if (Normal.Y>.500001f || !Inside(P)) return;
		Samples.Add({FVector4f(P,Cross.Length()*.5f),Normal});
	};
	for (int32 Z=Margin;Z<Margin+256;++Z)
	{
		if (!WaitForWork()) return;
		for (int32 X=Margin;X<Margin+256;++X)
		{
			const FVector3f A=Vertex(X,Z),B=Vertex(X+1,Z),C=Vertex(X,Z+1),D=Vertex(X+1,Z+1);
			Triangle(A,B,C); Triangle(B,D,C);
		}
	}
	SolveRegion(FIntPoint(Margin,Margin),256,Samples);
}
bool FTeacherTile::Split(FIntPoint Start,int32 Side,TConstArrayView<FSample> Samples)
{
	if (Side<=1) { Error=TEXT("Teacher cell exceeds the GPU memory budget."); return false; }
	const int32 Half=Side/2;
	TArray<FSample> Children[4];
	// Preserve the original terrain traversal order within each quadrant, including seed ties.
	for (const FSample& S:Samples) Children[(S.Point.X>=Start.X+Half)+2*(S.Point.Z>=Start.Y+Half)].Add(S);
	for (int32 I=0;I<4;++I) if (!SolveRegion(Start+FIntPoint((I%2)*Half,(I/2)*Half),Half,Children[I])) return false;
	return true;
}
bool FTeacherTile::SolveRegion(FIntPoint Start,int32 Side,TConstArrayView<FSample> Samples)
{
	if (!WaitForWork()) return false;
	if (Samples.IsEmpty()) return true;
	const int32 N=Extent+1;
	TArray<FSeed> Seeds; TMap<FIntVector,int32> Groups;
	for (const FSample& S:Samples)
	{
		const FVector3f P(S.Point);
		const FIntVector Cell(FMath::FloorToInt(P.X/3),FMath::FloorToInt(P.Y/3),FMath::FloorToInt(P.Z/3));
		int32& Index=Groups.FindOrAdd(Cell,INDEX_NONE);
		if (Index==INDEX_NONE) Index=Seeds.AddDefaulted();
		Seeds[Index].Sum+=P*S.Point.W; Seeds[Index].Normal+=S.Normal*S.Point.W; Seeds[Index].Area+=S.Point.W;
	}
	const int64 Possible=int64(Seeds.Num())*125*10*9;
	const uint64 BytesPerPose=sizeof(FPose)+48+4*FMath::DivideAndRoundUp(Samples.Num(),32);
	if ((Seeds.Num()>850 && Side>32) || (Side>1 && Possible*BytesPerPose>JobBudgetBytes*3/4)) return Split(Start,Side,Samples);
	TSharedPtr<FInput,ESPMode::ThreadSafe> Input=MakeShared<FInput,ESPMode::ThreadSafe>();
	Input->Library=Library; Input->TeacherHorizontalLimit=HorizontalLimit;
	Input->Points.Reserve(Samples.Num()); Input->Directions.Reserve(Samples.Num());
	for (const FSample& S:Samples) { Input->Points.Add(S.Point); Input->Directions.Emplace(S.Normal,0); }
	const int32 Pad=FMath::CeilToInt(Library->Halo)+2;
	const int32 Span=FMath::Min(Extent,Side+2*Pad),R=Span+1;
	const int32 X0=FMath::Clamp(Start.X-Pad,0,Extent-Span),Z0=FMath::Clamp(Start.Y-Pad,0,Extent-Span);
	Input->Resolution=R; Input->Region=FVector4f(X0,Z0,Span,Span);
	Input->Terrain.SetNumUninitialized(R*R);
	for (int32 Z=0;Z<R;++Z) for (int32 X=0;X<R;++X)
	{
		const int32 U=X0+X,V=Z0+Z;
		const float DX=(Field[V*N+FMath::Min(Extent,U+1)]-Field[V*N+FMath::Max(0,U-1)])/(U==0||U==Extent?1.f:2.f);
		const float DZ=(Field[FMath::Min(Extent,V+1)*N+U]-Field[FMath::Max(0,V-1)*N+U])/(V==0||V==Extent?1.f:2.f);
		Input->Terrain[Z*R+X]=FVector4f(Field[V*N+U],FMath::InvSqrt(1+DX*DX+DZ*DZ),LandscapeXY.IsInsideOrOn(FVector2D(U,V))?1.f:0.f,0);
	}
	const FVector2D Low=LandscapeXY.Min.ComponentMax(FVector2D(X0,Z0)),High=LandscapeXY.Max.ComponentMin(FVector2D(X0+Span,Z0+Span));
	for (const FPose& P:Neighbours)
	{
		const FVector2D XY(P.Origin.X,P.Origin.Z);
		if (FBox2D(Low,High).ExpandBy(Library->Halo).IsInsideOrOn(XY)) Input->Existing.Add(P);
	}
	constexpr float AngleCos=.99144256f; // cos(7.501 degrees)
	for (FSeed& Seed:Seeds) Seed.Frames=SeedRotations(Seed.Normal.GetSafeNormal());
	for (int32 Geo=0;Geo<10;++Geo)
	{
		const int32 Asset=Geo%5; const float Scale=Geo<5?1.f:.5f;
		const FAsset& A=Library->Assets[Asset];
		const FVector3f Center=(FVector3f(A.Lo)+FVector3f(A.Hi))*.5f,Half=(FVector3f(A.Hi)-FVector3f(A.Lo))*.5f;
		const FMatrix44f Inverse=Library->Frames[Asset].Inverse();
		for (const FSeed& Seed:Seeds)
		{
			if (!WaitForWork()) return false;
			const FVector3f Anchor=Seed.Sum/Seed.Area;
			for (const auto& Frame:Seed.Frames)
			{
				FMatrix44f M=Inverse*Frame;
				M=M.ApplyScale(Scale);
				const FVector3f Radius=M.GetScaledAxis(EAxis::X).GetAbs()*Half.X+M.GetScaledAxis(EAxis::Y).GetAbs()*Half.Y+M.GetScaledAxis(EAxis::Z).GetAbs()*Half.Z;
				if (2*Radius.X>High.X-Low.X || 2*Radius.Z>High.Y-Low.Y) continue;
				FVector3f C=Anchor+FVector3f(M.TransformVector(Center-Library->Contacts[Asset]));
				C.X=FMath::Clamp(double(C.X),Low.X+Radius.X,High.X-Radius.X); C.Z=FMath::Clamp(double(C.Z),Low.Y+Radius.Z,High.Y-Radius.Z);
				const FVector3f Origin=C-FVector3f(M.TransformVector(Center));
				if (!Inside(Origin)) continue;
				const FVector3f Normal=GroundNormal(Origin+FVector3f(M.TransformVector(Library->Contacts[Asset])));
				const FVector3f Face=M.TransformVector(Library->Frames[Asset].GetScaledAxis(EAxis::Z));
				const FVector3f Up=M.TransformVector(Library->Frames[Asset].GetScaledAxis(EAxis::Y));
				const FVector3f Actual=(Up-Normal*FVector3f::DotProduct(Up,Normal)).GetSafeNormal();
				const FVector3f Expected=(FVector3f(0,1,0)-Normal*Normal.Y).GetSafeNormal(1e-8f,FVector3f(0,0,1));
				if (FVector3f::DotProduct(Face.GetSafeNormal(),Normal)<AngleCos || FVector3f::DotProduct(Actual,Expected)<AngleCos) continue;
				M.SetOrigin(Origin);
				const FPose Surface=MakePose(M,Asset);
				for (int32 Depth=0;Depth<=8;++Depth)
				{
					FPose& Pose=Input->Poses.Add_GetRef(Surface);
					Pose.Origin.Y=Origin.Y-Depth*3.f;
					Pose.IOrigin+=Surface.IY*(Surface.Origin.Y-Pose.Origin.Y);
				}
			}
		}
	}
	if (Input->Poses.IsEmpty()) return true;
	if (EstimateJobBytes(*Input)>JobBudgetBytes) { Input.Reset(); return Split(Start,Side,Samples); }
	auto Job=MakeShared<FGpuJob,ESPMode::ThreadSafe>();
	Job->Input=Input; Job->Geometry=Geometry->Allocation;
	FEventRef Submitted(EEventMode::AutoReset);
	while (WaitForWork())
	{
		AdvanceJob(Job,GroupBudget);
		ENQUEUE_RENDER_COMMAND(TeacherSubmitted)([&Submitted](FRHICommandListImmediate&) { Submitted->Trigger(); });
		Submitted->Wait();
		if (Job->Failed.Load()) { Error=TEXT("Teacher GPU readback failed."); break; }
		if (!Job->Ready.Load()) { FPlatformProcess::SleepNoStats(.001f); continue; }
		Job->Ready.Store(false);
		++DecisionReadbacks;
		if (Job->Result.X<0) break;
		if (Job->Result.X!=1) continue;
		const int32 Winner=FMath::RoundToInt(Job->Result.Y);
		if (!Input->Poses.IsValidIndex(Winner)) { Error=TEXT("Invalid teacher candidate index."); break; }
		const FPose& Pose=Input->Poses[Winner];
		Neighbours.Add(Pose);
		FMLScatterPlacement Placement; Placement.Tile=Owner; Placement.AssetIndex=FMath::RoundToInt(Pose.Origin.W);
		Placement.Transform=UnrealPose(Pose); Placement.Transform.AddToTranslation(WorldOrigin);
		Published.Enqueue(Placement); ++Accepted; ++Job->Iteration;
	}
	CachedReselections+=Job->RejectedCandidates;
	RetireJob(Job); ++Regions;
	return Error.IsEmpty() && !Cancelled.Load();
}
}
