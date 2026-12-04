#include "MLScatter.h"
#include "CSPlaneDeformInternal.h"
#include "MLScatterRock.h"
#include "Components/BoxComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Landscape.h"
#include "LandscapeInfo.h"
#include "LandscapeSubsystem.h"
#include "LandscapeComponent.h"
#include "LandscapeEdit.h"
#include "LandscapeEditLayer.h"
#include "LandscapeEditLayerMergeRenderContext.h"
#include "Editor.h"
#include "Editor/TransBuffer.h"
#include "EditorViewportClient.h"
#include "LevelEditorViewport.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Dom/JsonObject.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "ScopedTransaction.h"
#include "RenderingThread.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "LandscapeStreamingProxy.h"
#include "WorldPartition/WorldPartition.h"
#include "WorldPartition/WorldPartitionActorDescInstance.h"
#include "WorldPartition/WorldPartitionHelpers.h"
#include "PlaneDeformModel/PDModelPackage.h"
#include "CSPlaneDeformTeacher.h"
#include "PlaneDeformModel/PDRollout.h"
#include "Algo/BinarySearch.h"
#include "HAL/IConsoleManager.h"

using namespace CSPlaneDeform;
namespace
{
TAutoConsoleVariable<FString> CVarDumpTiles(TEXT("PlaneDeform.DumpTiles"), TEXT(""),
	TEXT("Validation: folder that receives each finished model tile's window field (tile_<x>_<y>.f32) and its kept rocks and fixed ")
	TEXT("neighbours in the model's tile frame (tile_<x>_<y>.json, for AutoregressiveSceneGen tools/audit_ue_native.py). Empty: off."));
TAutoConsoleVariable<float> CVarProgressLogInterval(TEXT("pcg.PlaneDeform.ProgressLogInterval"),1.f,
	TEXT("Seconds between generation progress log lines; 0 disables periodic logs."));

/** Tile-frame JSON of a rock (metres around the tile centre, heights above the window base; quaternion x y z w). */
FString RockJson(int32 Geo,const FVector& Position,const FQuat& Rotation)
{
	return FString::Printf(TEXT("{\"geo\": %d, \"pos\": [%.6f, %.6f, %.6f], \"quat\": [%.9f, %.9f, %.9f, %.9f]}"),Geo,Position.X,Position.Y,Position.Z,
		Rotation.X,Rotation.Y,Rotation.Z,Rotation.W);
}
const TCHAR* RockNames[]={TEXT("3e1d085efb53b987"),TEXT("a86424ce42ddfbb2"),TEXT("ce5b57a77677ea93"),TEXT("c835aa7b8fd57e9e"),TEXT("ab021d4c52322630")};
// The model's ten geometries are these five library meshes and their exact half-size variants (geo = asset + 5).
constexpr int32 LibraryAssets=5;
FName TileTag(FIntPoint Key) { return FName(*FString::Printf(TEXT("PD_%d_%d"),Key.X,Key.Y)); }
void RemoveThrottleOverride(const AMLScatter* Actor)
{
	if (GEditor) GEditor->ShouldDisableCPUThrottlingDelegates.RemoveAll([Actor](const auto& D) { return D.IsBoundToObject(Actor); });
}
/** Separating-axis test of an axis-aligned XY rectangle against a parallelogram (corners in order). */
bool Overlaps(const FBox2D& Rect,const FVector2D (&Q)[4])
{
	const FVector2D R[4]={Rect.Min,FVector2D(Rect.Max.X,Rect.Min.Y),Rect.Max,FVector2D(Rect.Min.X,Rect.Max.Y)};
	auto Separated=[&](const FVector2D& Axis)
	{
		double A0=DBL_MAX,A1=-DBL_MAX,B0=DBL_MAX,B1=-DBL_MAX;
		for (int32 K=0;K<4;++K)
		{
			const double A=R[K]|Axis,B=Q[K]|Axis;
			A0=FMath::Min(A0,A); A1=FMath::Max(A1,A); B0=FMath::Min(B0,B); B1=FMath::Max(B1,B);
		}
		return A1<=B0+.001 || B1<=A0+.001; // Touching is not overlapping: a box on a tile edge excludes the neighbour.
	};
	const FVector2D E0=Q[1]-Q[0],E1=Q[3]-Q[0];
	return !Separated(FVector2D(1,0)) && !Separated(FVector2D(0,1)) && !Separated(FVector2D(-E0.Y,E0.X)) && !Separated(FVector2D(-E1.Y,E1.X));
}
using FFootprint=TArray<FVector2D,TInlineAllocator<12>>;
/** Clip in the same local XY half-planes as InBox; keeps rotated and scaled bounds exact. */
FFootprint ClipFootprint(FFootprint Polygon,const FTransform& Box,const FVector& Extent)
{
	for (int32 Axis=0;Axis<2;++Axis) for (double Sign:{-1.,1.})
	{
		if (Polygon.IsEmpty()) return Polygon;
		auto Distance=[&](const FVector2D& P) { return Extent[Axis]-Sign*Box.InverseTransformPosition(FVector(P,Box.GetLocation().Z))[Axis]; };
		FFootprint Clipped;
		FVector2D Previous=Polygon.Last(); double Before=Distance(Previous);
		for (const FVector2D& Current:Polygon)
		{
			const double After=Distance(Current);
			if ((Before>=0)!=(After>=0)) Clipped.Add(Previous+(Current-Previous)*(Before/(Before-After)));
			if (After>=0) Clipped.Add(Current);
			Previous=Current; Before=After;
		}
		Polygon=MoveTemp(Clipped);
	}
	return Polygon;
}
double FootprintArea(const FFootprint& Polygon)
{
	double TwiceArea=0;
	for (int32 I=1;I+1<Polygon.Num();++I) TwiceArea+=(Polygon[I]-Polygon[0])^(Polygon[I+1]-Polygon[0]);
	return FMath::Abs(TwiceArea)*.5;
}
FFootprint TilePolygon(const FBox2D& Rect)
{
	return {Rect.Min,FVector2D(Rect.Max.X,Rect.Min.Y),Rect.Max,FVector2D(Rect.Min.X,Rect.Max.Y)};
}
FBox2D RockFootprint(const FTransform& Pose,const FBox& LocalMeshBounds)
{
	const FBox World=LocalMeshBounds.TransformBy(Pose);
	return FBox2D(FVector2D(World.Min),FVector2D(World.Max));
}
bool TouchesSculpt(const FBox2D& Footprint,const TArray<FBox2D>& Regions)
{
	return Regions.ContainsByPredicate([&](const FBox2D& Region) { return Footprint.Intersect(Region); });
}
FIntRect TouchingTileRange(const FBox2D& Region,const FVector2D& Origin)
{
	const FVector2D Min=(Region.Min-Origin)/DirtyTileSizeCm,Max=(Region.Max-Origin)/DirtyTileSizeCm;
	return FIntRect(FMath::CeilToInt(Min.X)-1,FMath::CeilToInt(Min.Y)-1,FMath::FloorToInt(Max.X)+1,FMath::FloorToInt(Max.Y)+1);
}
FIntRect RockDirtyTileRange(const FTransform& Pose,const UStaticMesh* Mesh,const FVector2D& Origin)
{
	if (Mesh)
	{
		const FIntRect Range=DirtyTileRange(RockFootprint(Pose,Mesh->GetBoundingBox()),Origin);
		if (!Range.IsEmpty()) return Range;
	}
	const FVector2D P=(FVector2D(Pose.GetLocation())-Origin)/DirtyTileSizeCm;
	const FIntPoint Key(FMath::FloorToInt(P.X),FMath::FloorToInt(P.Y));
	return FIntRect(Key,Key+FIntPoint(1,1));
}
struct FSculptDirtyGrid
{
	FVector2D Origin;
	TMap<FIntPoint,TArray<FBox2D>> Cells;

	void Add(const FBox2D& Region)
	{
		const FIntRect Range=DirtyTileRange(Region,Origin);
		for (int32 Y=Range.Min.Y;Y<Range.Max.Y;++Y) for (int32 X=Range.Min.X;X<Range.Max.X;++X)
		{
			const FIntPoint Key(X,Y);
			Cells.FindOrAdd(Key).Add(DirtyTileBounds(Key,Origin).Overlap(Region));
		}
	}
	// Include both sides of an exact cell edge for rocks whose bounding box touches a changed sample.
	bool FindRegions(const FBox2D& Footprint,TArray<FBox2D>* Out=nullptr) const
	{
		const FIntRect Range=TouchingTileRange(Footprint,Origin);
		bool Found=false;
		for (int32 Y=Range.Min.Y;Y<Range.Max.Y;++Y) for (int32 X=Range.Min.X;X<Range.Max.X;++X)
		{
			const auto* Regions=Cells.Find(FIntPoint(X,Y)); if (!Regions) continue;
			for (const FBox2D& Region:*Regions) if (Footprint.Intersect(Region))
			{
				if (!Out) return true;
				Found=true; Out->Add(Region);
			}
		}
		return Found;
	}
};
/** World Z (cm) of the snapshot's sculpt input at Landscape-local (X, Y), bilinear; false where a corner is unloaded. */
bool HeightAt(const FCSPlaneDeformSession& S,double X,double Y,double& Out,FIntRect& Sources)
{
	X=FMath::Clamp(X,double(S.Extent.Min.X),double(S.Extent.Max.X)); Y=FMath::Clamp(Y,double(S.Extent.Min.Y),double(S.Extent.Max.Y));
	const int32 X0=FMath::Clamp(FMath::FloorToInt(X),S.Extent.Min.X,FMath::Max(S.Extent.Min.X,S.Extent.Max.X-1));
	const int32 Y0=FMath::Clamp(FMath::FloorToInt(Y),S.Extent.Min.Y,FMath::Max(S.Extent.Min.Y,S.Extent.Max.Y-1));
	const double FX=FMath::Clamp(X-X0,0.,1.),FY=FMath::Clamp(Y-Y0,0.,1.);
	double H=0;
	for (int32 K=0;K<4;++K)
	{
		const int32 SX=FMath::Min(X0+K%2,S.Extent.Max.X),SY=FMath::Min(Y0+K/2,S.Extent.Max.Y);
		const int32 Id=(SY-S.Extent.Min.Y)*S.Width+SX-S.Extent.Min.X;
		if (!S.Valid[Id]) return false;
		H+=LandscapeDataAccess::GetLocalHeight(S.Heights[Id])*(K%2?FX:1-FX)*(K/2?FY:1-FY);
	}
	Sources.Min=Sources.Min.ComponentMin(FIntPoint(X0,Y0));
	Sources.Max=Sources.Max.ComponentMax(FIntPoint(X0+2,Y0+2));
	Out=S.LandscapeTransform.TransformPosition(FVector(X,Y,H)).Z; return true;
}
FCSPlaneDeformHeightWindow* UpdateHeightWindow(FCSPlaneDeformSession& S,const FTile& Tile,const FVector& Center,int32 Extent,FString& Error)
{
	const int32 N=Extent+1;
	const auto& T=S.LandscapeTransform;
	const FIntRect& Core=Tile.Core;
	// Keep the four most recently used model windows. Cached blocks record actual source
	// vertices including edge fallback, so edits invalidate the same samples a cold run reads.
	if (!S.HeightWindows.Contains(Tile.Key) && S.HeightWindows.Num()>=4)
	{
		FIntPoint Oldest=S.HeightWindows.CreateConstIterator().Key();
		for (const auto& Pair:S.HeightWindows) if (Pair.Value.LastUse<S.HeightWindows.FindChecked(Oldest).LastUse) Oldest=Pair.Key;
		S.HeightWindows.Remove(Oldest);
	}
	auto& Window=S.HeightWindows.FindOrAdd(Tile.Key);
	Window.LastUse=++S.WindowUse;
	constexpr int32 BlockSize=16;
	const int32 Across=FMath::DivideAndRoundUp(N,BlockSize);
	if (Window.Field.Num()!=N*N)
	{
		Window.Prepared.Reset(); Window.Blocks.Reset(); Window.Blocks.SetNum(Across*Across);
		Window.WorldHeights.SetNumUninitialized(N*N); Window.Field.SetNumUninitialized(N*N);
		Window.Base=DBL_MAX;
	}
	double Base=DBL_MAX;
	Window.ResampledVertices=0;
	for (int32 B=0;B<Window.Blocks.Num();++B)
	{
		auto& Block=Window.Blocks[B];
		if (Block.bDirty)
		{
			const int32 X=B%Across*BlockSize,Y=B/Across*BlockSize;
			Block.MinHeight=DBL_MAX;
			Block.SourceVertices=FIntRect(FIntPoint(MAX_int32,MAX_int32),FIntPoint(MIN_int32,MIN_int32));
			for (int32 I=Y;I<FMath::Min(Y+BlockSize,N);++I) for (int32 J=X;J<FMath::Min(X+BlockSize,N);++J)
			{
				const FVector Local=T.InverseTransformPosition(FVector(Center.X+(J-Extent/2)*100.,Center.Y+(Extent/2-I)*100.,0));
				double H=0;
				if (!HeightAt(S,Local.X,Local.Y,H,Block.SourceVertices) && !HeightAt(S,FMath::Clamp(Local.X,double(Core.Min.X),double(Core.Max.X)),FMath::Clamp(Local.Y,double(Core.Min.Y),double(Core.Max.Y)),H,Block.SourceVertices))
				{
					Error=FString::Printf(TEXT("Tile %s has unloaded terrain inside its core."),*Tile.Key.ToString()); return nullptr;
				}
				Window.WorldHeights[I*N+J]=H; Block.MinHeight=FMath::Min(Block.MinHeight,H);
			}
			Window.ResampledVertices+=FMath::Min(BlockSize,N-X)*FMath::Min(BlockSize,N-Y);
		}
		Base=FMath::Min(Base,Block.MinHeight);
	}
	for (int32 B=0;B<Window.Blocks.Num();++B)
	{
		auto& Block=Window.Blocks[B];
		if (!Block.bDirty && Base==Window.Base) continue;
		const int32 X=B%Across*BlockSize,Y=B/Across*BlockSize;
		for (int32 I=Y;I<FMath::Min(Y+BlockSize,N);++I) for (int32 J=X;J<FMath::Min(X+BlockSize,N);++J) Window.Field[I*N+J]=float((Window.WorldHeights[I*N+J]-Base)*.01);
		Block.bDirty=false;
	}
	Window.Base=Base;
	return &Window;
}
/** Drop the stale result immediately. The next tile can start once the previous worker has drained. */
void AbortTileWork(FCSPlaneDeformSession& Session, FCSPlaneDeformTileWork& Work)
{
	if (Work.Rollout) Work.Rollout->RequestCancel();
	if (Work.Teacher) Work.Teacher->Cancelled.Store(true);
	if (Work.Task.IsValid()) Session.RetiringTileTask=MoveTemp(Work.Task);
	Work.Rollout.Reset();
}
}

bool CSPlaneDeform::BoundsCoverageChanged(const FBox2D& Rect,const FTransform& OldBox,const FVector& OldExtent,const FTransform& NewBox,const FVector& NewExtent)
{
	const FFootprint Tile=TilePolygon(Rect);
	const FFootprint Old=ClipFootprint(Tile,OldBox,OldExtent),New=ClipFootprint(Tile,NewBox,NewExtent);
	const double OldArea=FootprintArea(Old),NewArea=FootprintArea(New),CommonArea=FootprintArea(ClipFootprint(Old,NewBox,NewExtent));
	return OldArea+NewArea-2*CommonArea>FMath::Max(1.,FMath::Max(OldArea,NewArea)*1e-9);
}

FIntRect CSPlaneDeform::DirtyTileRange(const FBox2D& Region,const FVector2D& Origin)
{
	if (!Region.bIsValid || Region.Min.X>=Region.Max.X || Region.Min.Y>=Region.Max.Y) return FIntRect(0,0,0,0);
	const FVector2D Min=(Region.Min-Origin)/DirtyTileSizeCm,Max=(Region.Max-Origin)/DirtyTileSizeCm;
	return FIntRect(FMath::FloorToInt(Min.X),FMath::FloorToInt(Min.Y),FMath::CeilToInt(Max.X),FMath::CeilToInt(Max.Y));
}

FBox2D CSPlaneDeform::DirtyTileBounds(FIntPoint Key,const FVector2D& Origin)
{
	const FVector2D Min=Origin+FVector2D(Key)*DirtyTileSizeCm;
	return FBox2D(Min,Min+FVector2D(DirtyTileSizeCm));
}

bool FMLScatterRetainedArea::Contains(const FVector2D& Point) const
{
	if (Vertices.Num()<3) return false;
	FVector2D Previous=Vertices.Last();
	for (const FVector2D& Current:Vertices)
	{
		if (((Current-Previous)^(Point-Previous)) < -UE_DOUBLE_KINDA_SMALL_NUMBER) return false;
		Previous=Current;
	}
	return true;
}
bool FMLScatterRetainedArea::Allows(const FTransform& Pose,const FBox& LocalMeshBounds) const
{
	return !Contains(FVector2D(Pose.GetLocation())) || (!SculptRegions.IsEmpty() && TouchesSculpt(RockFootprint(Pose,LocalMeshBounds),SculptRegions));
}

AMLScatter::AMLScatter()
{
	// Editor work must advance even when the level viewport has realtime disabled.
	PrimaryActorTick.bCanEverTick=false;
	PrimaryActorTick.bStartWithTickEnabled=false;
	SetIsSpatiallyLoaded(false); // The procedural layer must remain available for every loaded Landscape proxy.
	if (!GetRootComponent()) SetRootComponent(CreateDefaultSubobject<USceneComponent>(TEXT("PlaneDeformRoot")));
	// Rock actors are static, and UE attaches static children only under a static parent.
	GetRootComponent()->Mobility=EComponentMobility::Static;
	GetRootComponent()->bEditableWhenInherited=true;
	GeneratorBounds->bEditableWhenInherited=true;
	// Temporary footprint until a new actor can resolve its Landscape.
	GeneratorBounds->SetBoxExtent(FVector(12800,12800,25600));
}
AMLScatter::~AMLScatter() = default;
void AMLScatter::PostActorCreated()
{
	Super::PostActorCreated();
	if (!GetWorld() || GetWorld()->WorldType!=EWorldType::Editor || IsTemplate()) return;
	// EditorActorSubsystem applies the final placement transform after SpawnActor returns.
	InitialRelativeBox=GeneratorBounds->GetRelativeTransform();
	bFitAfterPlacement=true;
}

void AMLScatter::FitInitialBoxToLandscape(ALandscape* Landscape)
{
	if (!InitialRelativeBox.IsSet() || !Landscape) return;
	const auto* DefaultBox=CastChecked<UBoxComponent>(GeneratorBounds->GetArchetype());
	if (!GeneratorBounds->GetRelativeTransform().Equals(InitialRelativeBox.GetValue()) || !GeneratorBounds->GetUnscaledBoxExtent().Equals(DefaultBox->GetUnscaledBoxExtent()))
	{
		InitialRelativeBox.Reset();
		return;
	}
	FitGenerationBoundsToLandscape();
}
bool AMLScatter::FitGenerationBoundsToLandscape()
{
	const ALandscape* Landscape=FindLandscape();
	if (!Landscape) return false;
	const FBox Bounds=Landscape->GetCompleteBounds();
	if (!Bounds.IsValid || Bounds.GetSize().X<=0 || Bounds.GetSize().Y<=0) return false;
	InitialRelativeBox.Reset();
	const FTransform Box=GeneratorBounds->GetComponentTransform();
	const FVector Center(Bounds.GetCenter().X,Bounds.GetCenter().Y,Box.GetLocation().Z);
	FVector Half(0,0,GeneratorBounds->GetUnscaledBoxExtent().Z);
	for (double X:{Bounds.Min.X,Bounds.Max.X}) for (double Y:{Bounds.Min.Y,Bounds.Max.Y})
	{
		const FVector Corner=Box.InverseTransformVector(FVector(X,Y,Center.Z)-Center).GetAbs();
		Half.X=FMath::Max(Half.X,Corner.X); Half.Y=FMath::Max(Half.Y,Corner.Y);
	}
	GeneratorBounds->SetWorldLocation(Center);
	GeneratorBounds->SetBoxExtent(Half);
	SyncGenerationSize();
	return true;
}
void AMLScatter::SyncGenerationSize()
{
	if (!GeneratorBounds) return;
	const FVector Extent=GeneratorBounds->GetScaledBoxExtent();
	GenerationSizeMeters=FVector2D(Extent.X,Extent.Y)*.02;
}
bool AMLScatter::CheckBoundsChanges()
{
	if (!GeneratorBounds) return false;
	FTransform Box=GeneratorBounds->GetComponentTransform();
	FVector Location=Box.GetLocation(),Extent=GeneratorBounds->GetUnscaledBoxExtent();
	Location.Z=0; Box.SetLocation(Location); Extent.Z=0; // Generation only uses the horizontal footprint.
	const bool Changed=bObservedBounds && (!ObservedBoundsTransform.Equals(Box,.0001) || !ObservedBoundsExtent.Equals(Extent,.0001));
	ObservedBoundsTransform=Box; ObservedBoundsExtent=Extent; bObservedBounds=true;
	if (!GetSettings().bAutoRegenerate)
	{
		if (bBoundsChangePending) bIsGenerating=false;
		bBoundsChangePending=false; return false;
	}
	if (Changed)
	{
		if (!bBoundsChangePending)
		{
			if (Session && (Session->Job || Session->bTeacherCleanup)) StopWork(); // A cleanup operation cannot follow a bounds edit.
			SetStatus(TEXT("Bounds changed: waiting for the edit to settle, then generating affected tiles."));
		}
		bBoundsChangePending=true; BoundsChangeTime=FPlatformTime::Seconds(); bIsGenerating=true;
	}
	if (!bBoundsChangePending) return false;
	if (FPlatformTime::Seconds()-BoundsChangeTime<.15) return true;
	if (!Session || !Session->Landscape.IsValid()) Generate();
	else
	{
		// Keep the snapshot and unchanged active/pending tiles. Reconcile only the footprint difference below.
		bBoundsChangePending=false; bAutoPaused=false; Session->bGenerateRequested=true;
	}
	return false;
}
const UMLScatterSettings& AMLScatter::GetSettings() const
{
	if (!Configuration) const_cast<AMLScatter*>(this)->Configuration=LoadObject<UMLScatterSettings>(nullptr,TEXT("/PCGPlugins/PlaneDeform/DA_PlaneDeformSettings.DA_PlaneDeformSettings"),nullptr,LOAD_NoWarn|LOAD_Quiet);
	return Configuration?*Configuration:*GetDefault<UMLScatterSettings>();
}
void AMLScatter::CopyLegacyConfiguration(UMLScatterSettings* Target) const
{
	if (!Target) return;
	Target->Modify(); Target->RockMeshes=RockMeshes; Target->EditLayerAlpha=EditLayerAlpha;
	Target->SteepSlope=SteepSlope;
	Target->MaxNormalAngle=MaxNormalAngle;
	Target->MaxTwist=MaxTwist;
	Target->RotationStep=RotationStep;
	Target->UndergroundLayers=UndergroundLayers;
	Target->MaxMeanDeformation=MaxMeanDeformation;
	Target->RaisePenalty=RaisePenalty;
	Target->DistancePenalty=DistancePenalty;
	Target->FlowPenalty=FlowPenalty;
	Target->MaxRocksPerTile=MaxRocksPerTile;
	Target->CandidateGroupsPerTick=CandidateGroupsPerTick;
	Target->bPrioritizeViewport=bPrioritizeViewport;
	Target->MaxConcurrentTiles=MaxConcurrentTiles;
	Target->bAutoRegenerate=bAutoRegenerate;
	Target->RaiseReductionStrength=RaiseReductionStrength;
	Target->FeatherSlope=FeatherSlope;
	Target->PreserveRaise=PreserveRaise;
	Target->FullDecayHeight=FullDecayHeight;
	Target->OpeningRadius=OpeningRadius;
	Target->ReductionIterations=ReductionIterations;
	Target->SmoothingRadius=SmoothingRadius;
	Target->SmoothingStrength=SmoothingStrength;
	Target->SmoothingIterations=SmoothingIterations;
	Target->MinCollisionOverlap=MinCollisionOverlap;
	Target->MinTerrainRepeat=MinTerrainRepeat;
}
void AMLScatter::SetStatus(const FString& Message) { Status=Message; UE_LOG(LogTemp,Log,TEXT("MLScatter: %s"),*Message); }

bool AMLScatter::InitializeTiles(bool bIncremental)
{
	TileSize=256;
	if (!Session) Session=MakeShared<FCSPlaneDeformSession,ESPMode::ThreadSafe>();
	if (!Session->Library)
	{
		Session->Library=MakeShared<FLibrary,ESPMode::ThreadSafe>(); FString Error;
		if (!LoadLibrary(*Session->Library,Error)) { Session->Library.Reset(); SetStatus(Error); return false; }
	}
	ALandscape* L=FindLandscape();
	if (!L || !L->GetLandscapeInfo()) return false;
	if (InitialRelativeBox.IsSet()) FitInitialBoxToLandscape(L);
	const FTransform T=L->GetTransform(); const FVector Scale=T.GetScale3D();
	if (!T.GetRotation().Equals(FQuat::Identity,.0001) || Scale.X<=0 || Scale.Z<=0 || !FMath::IsNearlyEqual(Scale.X,Scale.Y))
	{
		SetStatus(TEXT("MLScatter requires an unrotated Landscape with equal positive X/Y scale.")); return false;
	}
	auto& S=*Session;
	if (!L->GetLandscapeInfo()->GetLandscapeExtent(S.Extent)) return false;
	S.Width=S.Extent.Width()+1; S.Height=S.Extent.Height()+1; S.LandscapeTransform=T; S.Landscape=L;
	if (int64(S.Width)*S.Height>67108864) { SetStatus(TEXT("Loaded Landscape exceeds 64 million height samples.")); return false; }
	const auto* Base=L->GetLayerConst(0);
	if (!Base || !Base->EditLayer || Base->EditLayer->GetGuid()==OwnedEditLayerGuid) return false;
	PlacementGridOrigin.Reset(); S.HeightWindows.Reset();
	S.Heights.Init(32768,S.Width*S.Height); S.Valid.Init(0,S.Width*S.Height);
	S.Tiles.Reset(); S.ChangedRegions.Reset(); S.LoadedComponents.Reset(); S.InitializationComponents.Reset(); S.InitializationTiles.Reset();
	S.NextComponent=0; S.NextTile=0; S.bInitializing=true;
	for (const auto& Pair:L->GetLandscapeInfo()->XYtoComponentMap)
	{
		const auto* C=Pair.Value; if (!C) continue;
		S.LoadedComponents.Add(Pair.Key,Pair.Value);
		S.InitializationComponents.Add(FIntRect(C->GetSectionBase(),C->GetSectionBase()+FIntPoint(C->ComponentSizeQuads,C->ComponentSizeQuads)));
	}
	const double RawQuads=TileSizeCm/Scale.X;
	const double Quads=FMath::IsNearlyEqual(RawQuads,FMath::RoundToDouble(RawQuads),.0001)?FMath::RoundToDouble(RawQuads):RawQuads;
	const int32 X0=FMath::FloorToInt(S.Extent.Min.X/Quads),Y0=FMath::FloorToInt(S.Extent.Min.Y/Quads);
	const int32 X1=FMath::CeilToInt(S.Extent.Max.X/Quads),Y1=FMath::CeilToInt(S.Extent.Max.Y/Quads);
	for (int32 Y=Y0;Y<Y1;++Y) for (int32 X=X0;X<X1;++X)
	{
		FTile Tile; Tile.Key=FIntPoint(X,Y);
		Tile.Core=FIntRect(FMath::Max(S.Extent.Min.X,FMath::CeilToInt(X*Quads)),FMath::Max(S.Extent.Min.Y,FMath::CeilToInt(Y*Quads)),FMath::Min(S.Extent.Max.X,FMath::CeilToInt((X+1)*Quads)),FMath::Min(S.Extent.Max.Y,FMath::CeilToInt((Y+1)*Quads)));
		if (Tile.Core.Width()>0 && Tile.Core.Height()>0) S.InitializationTiles.Add(Tile);
	}
	// Unowned rocks were imported or placed by hand: their tiles count as generated, so auto mode keeps them.
	for (auto& P:Placements) if (P.Tile.X==MIN_int32)
	{
		const FVector Local=T.InverseTransformPosition(P.Transform.GetLocation());
		P.Tile=FIntPoint(FMath::FloorToInt(Local.X/Quads),FMath::FloorToInt(Local.Y/Quads)); GeneratedTiles.AddUnique(P.Tile);
	}
	BindLandscapeNotifications();
	if (!bIncremental) AdvanceInitialization(DBL_MAX); // Synchronous import/automation compatibility only.
	return true;
}
void AMLScatter::AdvanceInitialization(double BudgetSeconds)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_AdvanceInitialization);
	auto& S=*Session; auto* L=S.Landscape.Get(); if (!L || !S.bInitializing) return;
	const double End=FPlatformTime::Seconds()+BudgetSeconds;
	while (S.NextComponent<S.InitializationComponents.Num())
	{
		const FIntRect Region=S.InitializationComponents[S.NextComponent++]; TArray<uint16> H;
		if (!ReadSculptHeights(L,OwnedEditLayerGuid,Region,H)) { S.bInitializing=false; Cancel(); SetStatus(TEXT("Unable to read Landscape sculpt input.")); return; }
		for (int32 Y=Region.Min.Y;Y<=Region.Max.Y;++Y)
		{
			const int32 Dst=(Y-S.Extent.Min.Y)*S.Width+Region.Min.X-S.Extent.Min.X;
			FMemory::Memcpy(S.Heights.GetData()+Dst,H.GetData()+(Y-Region.Min.Y)*(Region.Width()+1),(Region.Width()+1)*sizeof(uint16));
			FMemory::Memset(S.Valid.GetData()+Dst,1,Region.Width()+1);
		}
		if (FPlatformTime::Seconds()>=End) return;
	}
	while (S.NextTile<S.InitializationTiles.Num())
	{
		FTile Tile=S.InitializationTiles[S.NextTile++]; Tile.Index=S.Tiles.Num(); Tile.Bounds=FBox(ForceInit); bool FullyLoaded=true;
		for (int32 Y=Tile.Core.Min.Y;Y<=Tile.Core.Max.Y;++Y) for (int32 X=Tile.Core.Min.X;X<=Tile.Core.Max.X;++X)
		{
			const int32 Id=(Y-S.Extent.Min.Y)*S.Width+X-S.Extent.Min.X;
			if (S.Valid[Id]) Tile.Bounds+=S.LandscapeTransform.TransformPosition(FVector(X,Y,LandscapeDataAccess::GetLocalHeight(S.Heights[Id])));
			else FullyLoaded=false;
		}
		if (FullyLoaded && Tile.Bounds.IsValid) { S.Tiles.Add(Tile); S.KnownTileCores.Add(Tile.Key,Tile.Core); }
		if (FPlatformTime::Seconds()>=End) return;
	}
	S.bInitializing=false; S.InitializationComponents.Reset(); S.InitializationTiles.Reset();
	for (const auto& Tile:S.Tiles) if (S.DeferredTiles.Remove(Tile.Key)) QueueTile(Tile.Index,S.DeferredTeacherTiles.Remove(Tile.Key)>0);
}
void AMLScatter::RefreshLoadedLandscape()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_RefreshLoadedLandscape);
	if (!Session || !GetWorld()->GetWorldPartition()) return;
	auto& S=*Session; auto* L=S.Landscape.Get();
	if (!L || !L->GetLandscapeInfo()) return;
	const auto& Components=L->GetLandscapeInfo()->XYtoComponentMap;
	bool Changed=Components.Num()!=S.LoadedComponents.Num();
	for (const auto& Pair:Components)
	{
		const auto* Previous=S.LoadedComponents.Find(Pair.Key);
		if (!Previous || Previous->Get()!=Pair.Value) { Changed=true; break; }
	}
	if (!Changed) return;
	// Streaming changes the sample inventory, not the saved result. Resume only work
	// that was already requested, retaining unloaded requests until their proxies return.
	TSet<FIntPoint> Requested=S.DeferredTiles;
	for (const auto& Tile:S.PendingTiles) Requested.Add(Tile.Key);
	for (const auto& Work:S.Active) Requested.Add(Work.Tile.Key);
	// A missing proxy is not a height edit. Compare pending sculpt notifications
	// only where both the old snapshot and the current loaded components exist.
	const TArray<uint8> PreviousValid=MoveTemp(S.Valid); S.Valid.Init(0,S.Width*S.Height);
	for (const auto& Pair:Components)
	{
		const auto* C=Pair.Value; if (!C) continue;
		const auto First=C->GetSectionBase();
		for (int32 Y=FMath::Max(First.Y,S.Extent.Min.Y);Y<=FMath::Min(First.Y+C->ComponentSizeQuads,S.Extent.Max.Y);++Y) for (int32 X=FMath::Max(First.X,S.Extent.Min.X);X<=FMath::Min(First.X+C->ComponentSizeQuads,S.Extent.Max.X);++X)
		{
			const int32 Id=(Y-S.Extent.Min.Y)*S.Width+X-S.Extent.Min.X; S.Valid[Id]=PreviousValid[Id];
		}
	}
	S.ChangeTime=0;
	CheckLandscapeChanges();
	Requested.Append(S.DeferredTiles);
	for (const auto& Tile:S.PendingTiles) Requested.Add(Tile.Key);
	TSet<FIntPoint> TeacherTiles=MoveTemp(S.DeferredTeacherTiles);
	for (const auto& Work:S.Active) if (Work.Tile.bTeacher) TeacherTiles.Add(Work.Tile.Key);
	for (const auto& Tile:S.PendingTiles)
	{
		if (Tile.bTeacher) TeacherTiles.Add(Tile.Key);
		else TeacherTiles.Remove(Tile.Key);
	}
	// A changed snapshot invalidates the teacher's in-flight search and cleanup membership.
	const bool RestartTeacher=S.bTeacherRequest || S.bTeacherCleanup || !S.TeacherAdded.IsEmpty();
	const bool AllRequested=S.bGenerateRequested || RestartTeacher,RebuildAll=S.bRebuildAll || RestartTeacher;
	StopWork(); S.Tiles.Reset(); S.LoadedComponents.Reset();
	S.DeferredTiles=MoveTemp(Requested); S.DeferredTeacherTiles=MoveTemp(TeacherTiles);
	S.bGenerateRequested=AllRequested; S.bRebuildAll=RebuildAll; S.bTeacherRequest=RestartTeacher;
	InitializeTiles(true);
}
void AMLScatter::Generate()
{
	if (InitialRelativeBox.IsSet()) FitInitialBoxToLandscape(FindLandscape());
	bObservedBounds=false; bBoundsChangePending=false;
	StopWork(); bAutoPaused=false;
	if (!Session) Session=MakeShared<FCSPlaneDeformSession,ESPMode::ThreadSafe>();
	Session->Landscape.Reset(); Session->bInitializing=false;
	Session->bGenerateRequested=true; bIsGenerating=true; CompletedTiles=0; TotalTiles=0; PublishedRocks=0;
	SetStatus(TEXT("Generation queued: reading the terrain under Bounds across editor ticks, then one model job per tile."));
}
void AMLScatter::Regenerate() { Generate(); Session->bRebuildAll=true; }
void AMLScatter::GenerateTeacherLayout()
{
	Regenerate();
	Session->bTeacherRequest=true;
	SetStatus(TEXT("Teacher layout queued: searching the Landscape inside the generation box."));
}
void AMLScatter::QueueTile(int32 Index,bool bTeacher)
{
	auto& S=*Session; auto& Tile=S.Tiles[Index]; ++Tile.Revision; bIsGenerating=true;
	if (!S.bGenerating) { CompletedTiles=0; TotalTiles=0; PublishedRocks=0; S.bGenerating=true; }
	const bool Active=S.Active.ContainsByPredicate([&](const auto& W) { return W.Tile.Index==Index; });
	const int32 Pending=S.PendingTiles.IndexOfByPredicate([&](const auto& T) { return T.Index==Index; });
	FTile Request=Tile; Request.bTeacher=bTeacher;
	if (Pending!=INDEX_NONE) S.PendingTiles[Pending]=Request;
	else { S.PendingTiles.Add(Request); if (!Active) ++TotalTiles; }
}
void AMLScatter::BindLandscapeNotifications()
{
	if (!SculptTransactionHandle.IsValid() && GEditor && GetWorld() && GetWorld()->WorldType==EWorldType::Editor && !HasAnyFlags(RF_ClassDefaultObject|RF_ArchetypeObject))
	{
		if (auto* Buffer=Cast<UTransBuffer>(GEditor->Trans))
		{
			SculptTransactionHandle=Buffer->OnTransactionStateChanged().AddUObject(this,&AMLScatter::SculptTransactionChanged);
			if (GUndo) SculptTransactionChanged(GUndo->GetContext(),ETransactionStateEventType::TransactionStarted);
		}
	}
	if (LandscapeChangedHandle.IsValid() || !GetWorld() || HasAnyFlags(RF_ClassDefaultObject|RF_ArchetypeObject)) return;
	if (auto* Subsystem=GetWorld()->GetSubsystem<ULandscapeSubsystem>()) LandscapeChangedHandle=Subsystem->OnLandscapeProxyComponentDataChanged().AddUObject(this,&AMLScatter::LandscapeChanged);
	SculptModifiedHandle=FCoreUObjectDelegates::OnObjectModified.AddUObject(this,&AMLScatter::SculptObjectModified);
	SculptTransactedHandle=FCoreUObjectDelegates::OnObjectTransacted.AddUObject(this,&AMLScatter::SculptObjectTransacted);
}
void AMLScatter::UnbindLandscapeNotifications()
{
	if (GEditor) if (auto* Buffer=Cast<UTransBuffer>(GEditor->Trans)) Buffer->OnTransactionStateChanged().Remove(SculptTransactionHandle);
	SculptTransactionHandle.Reset();
	SculptTransactionId.Invalidate();
	if (GetWorld()) if (auto* Subsystem=GetWorld()->GetSubsystem<ULandscapeSubsystem>()) Subsystem->OnLandscapeProxyComponentDataChanged().Remove(LandscapeChangedHandle);
	FCoreUObjectDelegates::OnObjectModified.Remove(SculptModifiedHandle); FCoreUObjectDelegates::OnObjectTransacted.Remove(SculptTransactedHandle);
	LandscapeChangedHandle.Reset(); SculptModifiedHandle.Reset(); SculptTransactedHandle.Reset();
}
void AMLScatter::SculptTransactionChanged(const FTransactionContext& Context,ETransactionStateEventType Event)
{
	if (Event==ETransactionStateEventType::TransactionStarted)
	{
		// Landscape brushes use this localized format in BeginStroke, in every editor language.
		TArray<FHistoricTextFormatData> Formats;
		FTextInspector::GetHistoricFormatData(Context.Title,Formats);
		const FTextId BrushFormat(TEXT("UnrealEd"),TEXT("LandscapeMode_EditTransaction"));
		if (!Formats.ContainsByPredicate([&](const auto& Format) { return FTextInspector::GetTextId(Format.SourceFmt.GetSourceText())==BrushFormat; })) return;
		SculptTransactionId=Context.TransactionId;
		if (Session) for (auto& Work:Session->Active)
		{
			if (Work.Rollout) Work.Rollout->SetSculptPaused(true);
			if (Work.Teacher) Work.Teacher->Paused.Store(true);
		}
	}
	else if (SculptTransactionId.IsValid() && SculptTransactionId==Context.TransactionId &&
		(Event==ETransactionStateEventType::PostTransactionFinalized || Event==ETransactionStateEventType::TransactionCanceled))
	{
		SculptTransactionId.Invalidate();
		bSculptEnded=true;
	}
}
void AMLScatter::SculptObjectTransacted(UObject* Object,const FTransactionObjectEvent& Event) { SculptObjectModified(Object); }
void AMLScatter::SculptObjectModified(UObject* Object)
{
	if (Object && Object->IsA<UStaticMesh>() && RockMeshes.Contains(Cast<UStaticMesh>(Object))) PlacementGridOrigin.Reset();
	if (Object && Object==Configuration) { StopWork(); bAutoPaused=false; bRestorePending=true; return; }
	if (!GetSettings().bAutoRegenerate || !Session || !Object || (!Object->IsA<UTexture2D>()&&!Object->IsA<ULandscapeEditLayer>())) return;
	if (SculptTransactionId.IsValid()) { DeferredSculptObjects.Add(Object); return; }
	auto* L=Session->Landscape.Get(); if (!L || !L->GetLandscapeInfo()) return;
	bool Changed=false;
	for (const auto& Layer:L->GetLayersConst())
	{
		if (!Layer.EditLayer) continue;
		if (Layer.EditLayer->GetGuid()==OwnedEditLayerGuid) break;
		if (!Layer.EditLayer->IsA<ULandscapeEditLayer>()) continue;
		for (const auto& Pair:L->GetLandscapeInfo()->XYtoComponentMap)
		{
			const auto* C=Pair.Value; if (!C) continue;
			const auto* Data=C->GetLayerData(Layer.EditLayer->GetGuid());
			if (Object!=Layer.EditLayer && (!Data || Object!=Data->HeightmapData.Texture)) continue;
			const auto Start=C->GetSectionBase(); Session->ChangedRegions.AddUnique(FIntRect(Start,Start+FIntPoint(C->ComponentSizeQuads+1,C->ComponentSizeQuads+1))); Changed=true;
		}
	}
	// Direct texture edits also catch sculpting hidden by a rock's raised surface:
	// the final merged heightmap can be unchanged and emit no component notification.
	if (Changed) Session->ChangeTime=FPlatformTime::Seconds();
}
void AMLScatter::LandscapeChanged(ALandscapeProxy* Proxy,const FLandscapeProxyComponentDataChangedParams& Change)
{
	if (!GetSettings().bAutoRegenerate || !Session || !Proxy || Proxy->GetLandscapeActor()!=Session->Landscape.Get()) return;
	Change.ForEachComponent([&](const ULandscapeComponent* C)
	{
		const auto Start=C->GetSectionBase(); Session->ChangedRegions.AddUnique(FIntRect(Start,Start+FIntPoint(C->ComponentSizeQuads+1,C->ComponentSizeQuads+1)));
	});
	Session->ChangeTime=FPlatformTime::Seconds();
}
void AMLScatter::CheckLandscapeChanges()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_CheckLandscapeChanges);
	auto& S=*Session;
	if (!GetSettings().bAutoRegenerate) { S.ChangedRegions.Reset(); return; }
	if (S.ChangedRegions.IsEmpty() || FPlatformTime::Seconds()-S.ChangeTime<.15) return;
	auto* L=S.Landscape.Get(); if (!L || !L->GetLandscapeInfo()) return;
	const auto* Base=L->GetLayerConst(0); if (!Base || !Base->EditLayer) return;
	TArray<FBox2D> ChangedGround;
	const FTransform& LandscapeTransform=S.LandscapeTransform;
	for (auto Region:S.ChangedRegions)
	{
		Region.Clip(FIntRect(S.Extent.Min,S.Extent.Max+FIntPoint(1,1)));
		if (Region.IsEmpty()) continue;
		TArray<uint16> Current;
		if (!ReadSculptHeights(L,OwnedEditLayerGuid,FIntRect(Region.Min,Region.Max-FIntPoint(1,1)),Current)) continue;
		// Combine equal runs on consecutive rows. Two distant dabs never dirty the ground between them.
		FIntRect ChangedVertices(Region.Max,Region.Min);
		TMap<FIntPoint,int32> PreviousRuns;
		for (int32 Y=Region.Min.Y;Y<Region.Max.Y;++Y)
		{
			TMap<FIntPoint,int32> Runs;
			int32 RunStart=Region.Max.X;
			for (int32 X=Region.Min.X;X<=Region.Max.X;++X)
			{
				if (X<Region.Max.X)
				{
					const int32 Id=(Y-S.Extent.Min.Y)*S.Width+X-S.Extent.Min.X;
					const uint16 H=Current[(Y-Region.Min.Y)*Region.Width()+X-Region.Min.X];
					if (S.Valid[Id] && H!=S.Heights[Id])
					{
						S.Heights[Id]=H;
						if (RunStart==Region.Max.X) RunStart=X;
						continue;
					}
				}
				if (RunStart==Region.Max.X) continue;
				ChangedVertices.Min=ChangedVertices.Min.ComponentMin(FIntPoint(RunStart,Y));
				ChangedVertices.Max=ChangedVertices.Max.ComponentMax(FIntPoint(X,Y+1));
				const FIntPoint Span(RunStart,X);
				// Bilinear interpolation uses a changed vertex in the four cells that meet there.
				const FVector2D Max(LandscapeTransform.TransformPosition(FVector(X,Y+1,0)));
				if (const int32* Above=PreviousRuns.Find(Span))
				{
					ChangedGround[*Above].Max.Y=Max.Y; Runs.Add(Span,*Above);
				}
				else
				{
					const FVector2D Min(LandscapeTransform.TransformPosition(FVector(RunStart-1,Y-1,0)));
					Runs.Add(Span,ChangedGround.Emplace(Min,Max));
				}
				RunStart=Region.Max.X;
			}
			PreviousRuns=MoveTemp(Runs);
		}
		if (ChangedVertices.Min.X<ChangedVertices.Max.X)
		{
			for (auto& Window:S.HeightWindows) for (auto& Block:Window.Value.Blocks) if (!Block.bDirty && Block.SourceVertices.Intersect(ChangedVertices)) Block.bDirty=true;
		}
	}
	S.ChangedRegions.Reset();
	if (ChangedGround.IsEmpty()) return;
	if (S.bTeacherCleanup) StopWork();
	const FVector2D GridOrigin(LandscapeTransform.GetLocation());
	const FBox2D LandscapeBounds(FVector2D(LandscapeTransform.TransformPosition(FVector(S.Extent.Min.X,S.Extent.Min.Y,0))),
		FVector2D(LandscapeTransform.TransformPosition(FVector(S.Extent.Max.X,S.Extent.Max.Y,0))));
	FSculptDirtyGrid DirtyGrid{GridOrigin};
	for (const FBox2D& Region:ChangedGround) DirtyGrid.Add(LandscapeBounds.Overlap(Region));

	// A neighbouring tile can supply a rock across its edge. Use the geometry's maximum reach
	// only to select workers; removal and acceptance use each actual mesh pose.
	double Reach=0;
	TArray<FBox> MeshBounds;
	for (const auto& Mesh:RockMeshes)
	{
		const FBox Bounds=Mesh?Mesh->GetBoundingBox():FBox(FVector::ZeroVector,FVector::ZeroVector);
		MeshBounds.Add(Bounds);
		Reach=FMath::Max(Reach,Bounds.Min.GetAbs().ComponentMax(Bounds.Max.GetAbs()).Size());
	}
	auto Affected=[&](int32 Asset,const FTransform& Pose)
	{
		const FBox Local=MeshBounds.IsValidIndex(Asset)?MeshBounds[Asset]:FBox(FVector::ZeroVector,FVector::ZeroVector);
		return DirtyGrid.FindRegions(RockFootprint(Pose,Local));
	};
	TSet<FIntPoint> Wanted(GeneratedTiles);
	for (const auto& Pair:RetainedTileAreas) Wanted.Add(Pair.Key);
	EnsurePlacementIndex();
	for (const auto& Pair:PlacementsByOwner) Wanted.Add(Pair.Key);
	for (const auto& Tile:S.PendingTiles) Wanted.Add(Tile.Key);
	for (const auto& Work:S.Active) Wanted.Add(Work.Tile.Key);
	Wanted.Append(S.DeferredTiles);

	Modify();
	TSet<FIntPoint> RemovedFrom;
	TSet<FIntPoint> CandidateCells;
	for (const auto& Pair:DirtyGrid.Cells) for (const FBox2D& Region:Pair.Value)
	{
		const FIntRect Range=TouchingTileRange(Region,GridOrigin);
		for (int32 Y=Range.Min.Y;Y<Range.Max.Y;++Y) for (int32 X=Range.Min.X;X<Range.Max.X;++X) CandidateCells.Add(FIntPoint(X,Y));
	}
	TArray<int32> Rows=FindPlacements(CandidateCells);
	Rows.RemoveAll([&](int32 I) { return !Affected(Placements[I].AssetIndex,Placements[I].Transform); });
	for (int32 I:Rows) { MarkRockTerrainDirty(Placements[I]); RemovedFrom.Add(Placements[I].Tile); }
	const int32 Removed=Rows.Num();
	if (Removed)
	{
		RemoveIndexedPlacements(Rows);
		EnsureRockIndex();
		TSet<TWeakObjectPtr<AMLScatterRock>> Candidates;
		for (const FIntPoint& Cell:CandidateCells) if (const auto* Bucket=RocksByDirtyTile.Find(Cell)) Candidates.Append(*Bucket);
		for (const auto& Weak:Candidates) if (auto* Rock=Weak.Get(); Rock && RemovedFrom.Contains(Rock->Tile) && Affected(Rock->AssetIndex,Rock->GetActorTransform())) Rock->Destroy();
		bHasResult=!Placements.IsEmpty();
	}
	if (S.Job) { RetireJob(S.Job); S.Job.Reset(); S.bGenerating=false; }
	const FTransform Box=GeneratorBounds->GetComponentTransform();
	const FVector Extent=GeneratorBounds->GetUnscaledBoxExtent();
	int32 Rebuilt=0;
	for (const FIntPoint& Key:Wanted)
	{
		if (!TileInBounds(Key)) continue;
		const FBox2D Core=TileRect(Key);
		TArray<FBox2D> LocalChanges;
		DirtyGrid.FindRegions(Core.ExpandBy(Reach),&LocalChanges);
		LocalChanges.RemoveAll([&](const FBox2D& Region)
		{
			const FBox2D Nearby=Core.Overlap(Region.ExpandBy(Reach));
			return !Nearby.bIsValid || FootprintArea(ClipFootprint(TilePolygon(Nearby),Box,Extent))<=0.;
		});
		if (LocalChanges.IsEmpty() && !RemovedFrom.Contains(Key)) continue;
		auto& Kept=RetainedTileAreas.FindOrAdd(Key);
		if (GeneratedTiles.Remove(Key))
		{
			// A pending box edit may already have moved the component. Only its last completed footprint is known.
			const bool HasCompletedBounds=!GeneratedBoundsExtent.IsZero();
			Kept.Vertices.Reset();
			Kept.Vertices.Append(ClipFootprint(TilePolygon(Core),HasCompletedBounds?GeneratedBoundsTransform:Box,HasCompletedBounds?GeneratedBoundsExtent:Extent));
		}
		if (LocalChanges.IsEmpty()) LocalChanges=ChangedGround;
		for (const FBox2D& Region:LocalChanges) Kept.SculptRegions.AddUnique(Region);
		if (const auto* Tile=S.Tiles.FindByPredicate([&](const auto& T) { return T.Key==Key; })) QueueTile(Tile->Index);
		else { S.DeferredTiles.Add(Key); S.DeferredTeacherTiles.Remove(Key); }
		++Rebuilt;
	}
	if (Rebuilt) SetStatus(FString::Printf(TEXT("Landscape sculpt: %d dirty %d m cells, %d model tiles queued, %d rocks removed, %d retained."),DirtyGrid.Cells.Num(),DirtyTileSizeMeters,Rebuilt,Removed,Placements.Num()));
}
void AMLScatter::Cancel()
{
	bObservedBounds=false; bBoundsChangePending=false;
	bAutoPaused=true; StopWork();
	if (!Session) return;
	// Unfinished tiles end here: merge once so the terrain matches the rocks Cancel retains.
	TSet<FIntPoint> DirtyCells;
	for (const auto& Pair:Session->TerrainDirty) DirtyCells.Append(Pair.Value);
	if (!DirtyCells.IsEmpty()) UpdateTileLandscape(DirtyCells);
	Session->TerrainDirty.Reset();
}
void AMLScatter::StopWork()
{
	bIsGenerating=false;
	if (!Session) return;
	auto& S=*Session;
	S.bGenerateRequested=false; S.bRebuildAll=false; S.bTeacherRequest=false;
	S.TeacherGeometry.Reset();
	S.bTeacherCleanup=false; S.TeacherAdded.Reset(); S.TeacherCleanupGroups.Reset(); S.TeacherRemovedRows.Reset(); S.TeacherCleanupRows.Reset();
	S.bGenerating=false; S.PendingTiles.Reset(); S.ChangedRegions.Reset(); S.DeferredTiles.Reset(); S.DeferredTeacherTiles.Reset();
	RetireJob(S.Job); S.Job.Reset();
	// A running tile ends after its current GPU step rather than finishing a result nobody reads.
	for (auto& W:S.Active) AbortTileWork(S,W);
	S.Active.Reset(); ActiveTiles=0;
}
void AMLScatter::ClearRocks()
{
	const FScopedTransaction Transaction(NSLOCTEXT("PlaneDeform","Clear","Clear MLScatter rocks"));
	Cancel(); Modify(); Placements.Reset(); GeneratedTiles.Reset(); RetainedTileAreas.Reset(); RefreshRocks(); SetStatus(TEXT("Rocks cleared; procedural terrain restored. Generate rebuilds them."));
}
TArray<AMLScatterRock*> AMLScatter::GetRocks() const
{
	TArray<AActor*> Attached; GetAttachedActors(Attached,true,false);
	TArray<AMLScatterRock*> Out;
	for (AActor* A:Attached) if (auto* Rock=Cast<AMLScatterRock>(A); IsValid(Rock)) Out.Add(Rock);
	return Out;
}
void AMLScatter::RemoveTileRocks(FIntPoint Key)
{
	for (AMLScatterRock* Rock:GetRocks()) if (Rock->Tile==Key) Rock->Destroy();
}
FIntRect AMLScatter::PlacementCellRange(const FMLScatterPlacement& P) const
{
	if (!P.Transform.IsValid()) return FIntRect(0,0,0,0);
	const FVector2D Origin=PlacementGridOrigin.GetValue();
	const UStaticMesh* Mesh=RockMeshes.IsValidIndex(P.AssetIndex)?RockMeshes[P.AssetIndex].Get():nullptr;
	FIntRect Range=RockDirtyTileRange(P.Transform,Mesh,Origin);
	const FVector2D XY=(FVector2D(P.Transform.GetLocation())-Origin)/DirtyTileSizeCm;
	const FIntPoint Pivot(FMath::FloorToInt(XY.X),FMath::FloorToInt(XY.Y));
	Range.Min=Range.Min.ComponentMin(Pivot); Range.Max=Range.Max.ComponentMax(Pivot+FIntPoint(1,1));
	return Range;
}
void AMLScatter::AddToPlacementIndex(FMLScatterPlacement& P)
{
	P.SpatialId=++NextPlacementId;
	if (P.Transform.IsValid()) MaxPlacementScale=FMath::Max(MaxPlacementScale,P.Transform.GetScale3D().GetAbsMax());
	const FIntRect Range=PlacementCellRange(P);
	for (int32 Y=Range.Min.Y;Y<Range.Max.Y;++Y) for (int32 X=Range.Min.X;X<Range.Max.X;++X) PlacementCells.FindOrAdd(FIntPoint(X,Y)).Add(P.SpatialId);
	PlacementsByOwner.FindOrAdd(P.Tile).Add(P.SpatialId); ++IndexedPlacements;
}
void AMLScatter::EnsurePlacementIndex()
{
	const FVector2D Origin=Session && Session->Landscape.IsValid()?FVector2D(Session->LandscapeTransform.GetLocation()):FVector2D::ZeroVector;
	if (PlacementGridOrigin.IsSet() && PlacementGridOrigin.GetValue()==Origin && IndexedPlacements==Placements.Num()) return;
	PlacementCells.Reset(); PlacementsByOwner.Reset(); NextPlacementId=0; IndexedPlacements=0; MaxPlacementScale=0; PlacementGridOrigin=Origin;
	for (auto& P:Placements) AddToPlacementIndex(P);
}
TArray<int32> AMLScatter::FindPlacements(const TSet<FIntPoint>& Cells) const
{
	TSet<uint64> Ids;
	for (FIntPoint Cell:Cells) if (const auto* Bucket=PlacementCells.Find(Cell)) Ids.Append(*Bucket);
	return PlacementRows(Ids);
}
TArray<int32> AMLScatter::FindPlacements(const FIntRect& Cells) const
{
	TSet<uint64> Ids;
	for (int32 Y=Cells.Min.Y;Y<Cells.Max.Y;++Y) for (int32 X=Cells.Min.X;X<Cells.Max.X;++X)
		if (const auto* Bucket=PlacementCells.Find(FIntPoint(X,Y))) Ids.Append(*Bucket);
	return PlacementRows(Ids);
}
TArray<int32> AMLScatter::PlacementRows(const TSet<uint64>& Ids) const
{
	TArray<int32> Rows;
	Rows.Reserve(Ids.Num());
	for (uint64 Id:Ids)
	{
		const int32 Row=Algo::LowerBoundBy(Placements,Id,&FMLScatterPlacement::SpatialId);
		check(Placements.IsValidIndex(Row) && Placements[Row].SpatialId==Id);
		Rows.Add(Row);
	}
	Rows.Sort(); // Model neighbour order must match the saved placement order.
	return Rows;
}
void AMLScatter::RemoveIndexedPlacements(const TArray<int32>& Rows)
{
	if (Rows.IsEmpty()) return;
	for (int32 Row:Rows)
	{
		const auto& P=Placements[Row];
		const FIntRect Range=PlacementCellRange(P);
		for (int32 Y=Range.Min.Y;Y<Range.Max.Y;++Y) for (int32 X=Range.Min.X;X<Range.Max.X;++X)
		{
			const FIntPoint Cell(X,Y); auto& Bucket=PlacementCells.FindChecked(Cell);
			Bucket.Remove(P.SpatialId); if (Bucket.IsEmpty()) PlacementCells.Remove(Cell);
		}
		auto& BucketByOwner=PlacementsByOwner.FindChecked(P.Tile); BucketByOwner.Remove(P.SpatialId);
		if (BucketByOwner.IsEmpty()) PlacementsByOwner.Remove(P.Tile);
	}
	// Stable compaction of the saved array. Each surviving span moves at most once;
	// its spatial IDs stay valid, so other cells need no index updates.
	int32 Write=Rows[0];
	for (int32 I=0;I<Rows.Num();++I)
	{
		const int32 Read=Rows[I]+1;
		const int32 End=I+1<Rows.Num()?Rows[I+1]:Placements.Num();
		if (End>Read) MoveAssignItems(Placements.GetData()+Write,Placements.GetData()+Read,End-Read);
		Write+=End-Read;
	}
	Placements.SetNum(Write,EAllowShrinking::No);
	IndexedPlacements=Write;
}
void AMLScatter::EnsureRockIndex()
{
	const auto* L=Session && Session->Landscape.IsValid()?Session->Landscape.Get():FindLandscape();
	const FVector2D Origin=L?FVector2D(L->GetActorLocation()):FVector2D::ZeroVector;
	if (RockGridOrigin.IsSet() && RockGridOrigin.GetValue()==Origin) return;
	RockGridOrigin=Origin; RocksByDirtyTile.Reset(); CellsByRock.Reset();
	for (AMLScatterRock* Rock:GetRocks()) Rock->UpdateTileIndex();
}
void AMLScatter::UnindexRock(AMLScatterRock* Rock)
{
	FIntRect Previous;
	if (!CellsByRock.RemoveAndCopyValue(Rock,Previous)) return;
	for (int32 Y=Previous.Min.Y;Y<Previous.Max.Y;++Y) for (int32 X=Previous.Min.X;X<Previous.Max.X;++X)
	{
		const FIntPoint Key(X,Y);
		if (auto* Bucket=RocksByDirtyTile.Find(Key))
		{
			Bucket->Remove(Rock);
			if (Bucket->IsEmpty()) RocksByDirtyTile.Remove(Key);
		}
	}
}
void AMLScatter::IndexRock(AMLScatterRock* Rock)
{
	if (!RockGridOrigin.IsSet()) return;
	const auto* Component=Rock->GetStaticMeshComponent();
	if (!Component || !Component->IsRegistered() || !Component->GetStaticMesh()) { UnindexRock(Rock); return; }
	const FIntRect Range=RockDirtyTileRange(Component->GetComponentTransform(),Component->GetStaticMesh(),RockGridOrigin.GetValue());
	if (const FIntRect* Previous=CellsByRock.Find(Rock); Previous && *Previous==Range) return;
	UnindexRock(Rock); CellsByRock.Add(Rock,Range);
	for (int32 Y=Range.Min.Y;Y<Range.Max.Y;++Y) for (int32 X=Range.Min.X;X<Range.Max.X;++X) RocksByDirtyTile.FindOrAdd(FIntPoint(X,Y)).Add(Rock);
}
TArray<AMLScatterRock*> AMLScatter::GetRocksInDirtyTile(FIntPoint Cell)
{
	EnsureRockIndex();
	TArray<AMLScatterRock*> Result;
	if (const auto* Bucket=RocksByDirtyTile.Find(Cell)) for (const auto& Weak:*Bucket) if (auto* Rock=Weak.Get()) Result.Add(Rock);
	return Result;
}
void AMLScatter::SpawnRocks(TConstArrayView<FMLScatterPlacement> Added)
{
	UWorld* World=GetWorld(); if (!World) return;
	for (const auto& P:Added)
	{
		if (!RockMeshes.IsValidIndex(P.AssetIndex) || !RockMeshes[P.AssetIndex]) continue;
		FActorSpawnParameters Params; Params.OverrideLevel=GetLevel(); Params.ObjectFlags|=RF_Transactional; Params.bDeferConstruction=true;
		Params.SpawnCollisionHandlingOverride=ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		auto* Rock=World->SpawnActor<AMLScatterRock>(AMLScatterRock::StaticClass(),P.Transform,Params);
		if (!Rock) continue;
		Rock->Tile=P.Tile; Rock->AssetIndex=P.AssetIndex; Rock->HorizontalDistanceCap=P.HorizontalDistanceCap; Rock->Tags.Add(TileTag(P.Tile));
		Rock->GetStaticMeshComponent()->SetStaticMesh(RockMeshes[P.AssetIndex]);
		Rock->FinishSpawning(P.Transform);
		// Absolute, so the rock keeps its world placement (matching the edit layer) when the generator box moves.
		Rock->GetRootComponent()->SetAbsolute(true,true,true);
		Rock->AttachToComponent(GetRootComponent(),FAttachmentTransformRules::KeepRelativeTransform);
		Rock->UpdateTileIndex();
		Rock->SetActorLabel(FString::Printf(TEXT("PD_%d_%d_%s"),P.Tile.X,P.Tile.Y,*RockMeshes[P.AssetIndex]->GetName()),false);
	}
}
void AMLScatter::ReconcileRocks()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_ReconcileRocks);
	const TArray<AMLScatterRock*> Existing=GetRocks();
	TMultiMap<uint32,int32> ByTile;
	for (int32 K=0;K<Existing.Num();++K) ByTile.Add(HashCombine(GetTypeHash(Existing[K]->Tile),GetTypeHash(Existing[K]->AssetIndex)),K);
	TArray<bool> Used; Used.Init(false,Existing.Num());
	TArray<FMLScatterPlacement> Missing; TArray<int32> Candidates;
	for (const auto& P:Placements)
	{
		bool Found=false; Candidates.Reset(); ByTile.MultiFind(HashCombine(GetTypeHash(P.Tile),GetTypeHash(P.AssetIndex)),Candidates);
		for (int32 K:Candidates)
		{
			const AMLScatterRock* Rock=Existing[K];
			if (Used[K] || Rock->Tile!=P.Tile || Rock->AssetIndex!=P.AssetIndex || !RockMeshes.IsValidIndex(P.AssetIndex) || Rock->GetStaticMeshComponent()->GetStaticMesh()!=RockMeshes[P.AssetIndex]
				|| !Rock->GetRootComponent()->GetComponentTransform().Equals(P.Transform,KINDA_SMALL_NUMBER)) continue;
			Used[K]=Found=true; break;
		}
		if (!Found) Missing.Add(P);
	}
	for (int32 K=0;K<Existing.Num();++K) if (!Used[K]) Existing[K]->Destroy();
	SpawnRocks(Missing);
}
void AMLScatter::RefreshRocks()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_RefreshRocks);
	if (HasAnyFlags(RF_ClassDefaultObject|RF_ArchetypeObject) || !GetWorld()) return;
	SetEditLayerAlpha(GetSettings().EditLayerAlpha);
	if (!GetSettings().RockMeshes.IsEmpty()) RockMeshes=GetSettings().RockMeshes;
	if (RockMeshes.IsEmpty()) for (const TCHAR* Name:RockNames) RockMeshes.Add(LoadObject<UStaticMesh>(nullptr,*FString::Printf(TEXT("/PCGPlugins/PlaneDeform/Rocks/SM_%s.SM_%s"),Name,Name)));
	if (auto* L=FindLandscape()) for (auto& P:Placements) if (P.Tile.X==MIN_int32)
	{
		const FVector Local=L->GetTransform().InverseTransformPosition(P.Transform.GetLocation())*L->GetActorScale3D();
		P.Tile=FIntPoint(FMath::FloorToInt(Local.X/TileSizeCm),FMath::FloorToInt(Local.Y/TileSizeCm)); GeneratedTiles.AddUnique(P.Tile);
	}
	// Results saved before rock actors were StaticMesh components on this actor: replace them.
	for (UStaticMeshComponent* C:RockComponents) if (IsValid(C)) C->DestroyComponent();
	RockComponents.Reset();
	PlacementGridOrigin.Reset();
	ReconcileRocks();
	RockGridOrigin.Reset(); EnsureRockIndex();
	TileLayoutVersion=2; bHasResult=!Placements.IsEmpty(); bRestorePending=false; RequestLandscapeUpdate(true);
}
void AMLScatter::MarkRockTerrainDirty(const FMLScatterPlacement& P)
{
	if (!Session) return;
	const FVector2D Origin(Session->LandscapeTransform.GetLocation());
	auto& DirtyCells=Session->TerrainDirty.FindOrAdd(P.Tile);
	const FIntRect Cells=RockDirtyTileRange(P.Transform,RockMeshes.IsValidIndex(P.AssetIndex)?RockMeshes[P.AssetIndex].Get():nullptr,Origin);
	for (int32 Y=Cells.Min.Y;Y<Cells.Max.Y;++Y) for (int32 X=Cells.Min.X;X<Cells.Max.X;++X) DirtyCells.Add(FIntPoint(X,Y));
}
void AMLScatter::UpdateTileLandscape(const TSet<FIntPoint>& DirtyCells)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_UpdateTileLandscape);
	auto* L=FindLandscape(); if (!L || !L->GetLandscapeInfo() || !Session) return;
	const double Reach=Session->Library->Halo*100;
	TArray<FBox2D> Affected;
	for (const FIntPoint& Cell:DirtyCells) Affected.Add(DirtyTileBounds(Cell,FVector2D::ZeroVector).ExpandBy(Reach));
	for (const auto& Pair:L->GetLandscapeInfo()->XYtoComponentMap)
	{
		auto* C=Pair.Value; if (!C) continue;
		const FVector2D Min=FVector2D(C->GetSectionBase())*L->GetActorScale3D().X;
		const FBox2D Component(Min,Min+FVector2D(C->ComponentSizeQuads*L->GetActorScale3D().X));
		if (TouchesSculpt(Component,Affected)) C->RequestHeightmapUpdate(true,true,true);
	}
	L->RequestLayersContentUpdate(ELandscapeLayerUpdateMode::Update_Heightmap_All);
}
FBox2D AMLScatter::TileRect(FIntPoint Key) const
{
	const FTransform T=Session&&Session->Landscape.IsValid()?Session->LandscapeTransform:(FindLandscape()?FindLandscape()->GetTransform():FTransform::Identity);
	const double Quads=TileSizeCm/FMath::Max(1.,T.GetScale3D().X);
	const FIntRect* Core=Session?Session->KnownTileCores.Find(Key):nullptr;
	const FVector A=T.TransformPosition(Core?FVector(Core->Min.X,Core->Min.Y,0):FVector(Key.X*Quads,Key.Y*Quads,0));
	const FVector B=T.TransformPosition(Core?FVector(Core->Max.X,Core->Max.Y,0):FVector((Key.X+1)*Quads,(Key.Y+1)*Quads,0));
	return FBox2D(FVector2D(FMath::Min(A.X,B.X),FMath::Min(A.Y,B.Y)),FVector2D(FMath::Max(A.X,B.X),FMath::Max(A.Y,B.Y)));
}
bool AMLScatter::InBox(const FTransform& Box,const FVector& Extent,const FVector& World)
{
	const FVector Local=Box.InverseTransformPosition(FVector(World.X,World.Y,Box.GetLocation().Z));
	return FMath::Abs(Local.X)<=Extent.X && FMath::Abs(Local.Y)<=Extent.Y;
}
bool AMLScatter::InBounds(const FVector& World) const { return InBox(GeneratorBounds->GetComponentTransform(),GeneratorBounds->GetUnscaledBoxExtent(),World); }
bool AMLScatter::TileInBounds(FIntPoint Key) const
{
	const FTransform Box=GeneratorBounds->GetComponentTransform(); const FVector E=GeneratorBounds->GetUnscaledBoxExtent();
	const FVector2D Q[4]={FVector2D(Box.TransformPosition(FVector(-E.X,-E.Y,0))),FVector2D(Box.TransformPosition(FVector(E.X,-E.Y,0))),
		FVector2D(Box.TransformPosition(FVector(E.X,E.Y,0))),FVector2D(Box.TransformPosition(FVector(-E.X,E.Y,0)))};
	return Overlaps(TileRect(Key),Q);
}
bool AMLScatter::SameBounds() const
{
	return !GeneratedBoundsExtent.IsZero() && GeneratedBoundsExtent.Equals(GeneratorBounds->GetUnscaledBoxExtent(),.01)
		&& GeneratedBoundsTransform.Equals(GeneratorBounds->GetComponentTransform(),.0001);
}
void AMLScatter::PinBoundsLandscape()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_PinBoundsLandscape);
	// Pinning, not a private loader: the engine releases pins with the map and never unloads behind the undo buffer.
	UWorldPartition* Partition=GetWorld()->GetWorldPartition(); ALandscape* L=FindLandscape();
	if (!Partition || !Partition->IsInitialized() || !L || GetWorld()->WorldType!=EWorldType::Editor || (GEditor && GEditor->PlayWorld)) return;
	// A tile overlapping the box must be loaded whole, plus the context margin its job reads around it.
	const double Reach=TileSizeCm+FMath::Clamp(GetSettings().ContextMargin,0.f,128.f)*100;
	const FBox Box=GeneratorBounds->CalcBounds(GeneratorBounds->GetComponentTransform()).GetBox();
	const FBox2D Area(FVector2D(Box.Min)-FVector2D(Reach),FVector2D(Box.Max)+FVector2D(Reach));
	TArray<FGuid> Unloaded;
	FWorldPartitionHelpers::ForEachActorDescInstance<ALandscapeStreamingProxy>(Partition,[&](const FWorldPartitionActorDescInstance* D)
	{
		if (D->IsLoaded() || D->GetSceneOutlinerParent()!=L->GetActorGuid()) return true;
		const FBox B=D->GetEditorBounds();
		if (Area.Intersect(FBox2D(FVector2D(B.Min),FVector2D(B.Max)))) Unloaded.Add(D->GetGuid());
		return true;
	});
	if (Unloaded.IsEmpty()) return;
	SetStatus(FString::Printf(TEXT("Pinning %d unloaded Landscape proxies under Bounds."),Unloaded.Num()));
	Partition->PinActors(Unloaded);
}
FVector AMLScatter::ViewLocation() const
{
	// The focused level viewport, else any perspective one in this world; the actor stands in when none exists.
	if (GCurrentLevelEditingViewportClient && GCurrentLevelEditingViewportClient->GetWorld()==GetWorld()) return GCurrentLevelEditingViewportClient->GetViewLocation();
	if (GEditor) for (const FLevelEditorViewportClient* Client:GEditor->GetLevelViewportClients()) if (Client && Client->GetWorld()==GetWorld() && Client->IsPerspective()) return Client->GetViewLocation();
	return GetActorLocation();
}
void AMLScatter::ClearTile(FIntPoint Key)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_ClearTile);
	EnsurePlacementIndex();
	const auto* Owned=PlacementsByOwner.Find(Key);
	if (!Owned && !GeneratedTiles.Contains(Key) && !RetainedTileAreas.Contains(Key)) return;
	Modify(); GeneratedTiles.Remove(Key); RetainedTileAreas.Remove(Key);
	if (!Owned) return;
	const auto Rows=PlacementRows(*Owned);
	for (int32 Row:Rows) MarkRockTerrainDirty(Placements[Row]);
	RemoveIndexedPlacements(Rows); RemoveTileRocks(Key);
	bHasResult=!Placements.IsEmpty();
}
void AMLScatter::ClipTileToBounds(FIntPoint Key,const FTransform& PreviousBox,const FVector& PreviousExtent)
{
	if (!TileInBounds(Key)) { ClearTile(Key); return; }
	const FTransform CurrentBox=GeneratorBounds->GetComponentTransform();
	const FVector CurrentExtent=GeneratorBounds->GetUnscaledBoxExtent();
	const FFootprint Tile=TilePolygon(TileRect(Key));
	FFootprint Covered;
	if (GeneratedTiles.Contains(Key)) Covered=ClipFootprint(Tile,PreviousBox,PreviousExtent);
	else if (const auto* Partial=RetainedTileAreas.Find(Key)) Covered.Append(Partial->Vertices);
	Covered=ClipFootprint(MoveTemp(Covered),CurrentBox,CurrentExtent);
	const double KnownArea=FootprintArea(Covered);
	const double RequestedArea=FootprintArea(ClipFootprint(Tile,CurrentBox,CurrentExtent));
	const auto* Partial=RetainedTileAreas.Find(Key);
	if ((!Partial || Partial->SculptRegions.IsEmpty()) && RequestedArea-KnownArea<=FMath::Max(1.,RequestedArea*1e-9))
	{
		GeneratedTiles.AddUnique(Key); RetainedTileAreas.Remove(Key);
	}
	else
	{
		GeneratedTiles.Remove(Key);
		auto& Vertices=RetainedTileAreas.FindOrAdd(Key).Vertices;
		Vertices.Reset(); if (KnownArea>0.) Vertices.Append(Covered);
	}
	EnsurePlacementIndex();
	if (const auto* BucketByOwner=PlacementsByOwner.Find(Key))
	{
		auto Rows=PlacementRows(*BucketByOwner);
		Rows.RemoveAll([&](int32 Row) { return InBounds(Placements[Row].Transform.GetLocation()); });
		for (int32 Row:Rows) MarkRockTerrainDirty(Placements[Row]);
		RemoveIndexedPlacements(Rows); bHasResult=!Placements.IsEmpty();
	}
}
void AMLScatter::AppendResult(FCSPlaneDeformTileWork& Work,FMLScatterPlacement P)
{
	const FVector Location=P.Transform.GetLocation(),Local=Session->LandscapeTransform.InverseTransformPosition(Location);
	if (Local.X<Work.Tile.Core.Min.X || Local.X>=Work.Tile.Core.Max.X || Local.Y<Work.Tile.Core.Min.Y || Local.Y>=Work.Tile.Core.Max.Y || !InBounds(Location)) { ++Work.Outside; return; }
	if (const auto* Kept=RetainedTileAreas.Find(Work.Tile.Key))
	{
		const FBox MeshBounds=RockMeshes.IsValidIndex(P.AssetIndex) && RockMeshes[P.AssetIndex]?RockMeshes[P.AssetIndex]->GetBoundingBox():FBox(FVector::ZeroVector,FVector::ZeroVector);
		if (!Kept->Allows(P.Transform,MeshBounds)) return;
		// A stopped run can also have published rocks in the unfinished strip.
		EnsurePlacementIndex();
		const FVector2D XY(Location);
		const FIntRect Range=TouchingTileRange(FBox2D(XY-FVector2D(.001),XY+FVector2D(.001)),PlacementGridOrigin.GetValue());
		for (int32 Row:FindPlacements(Range))
		{
			const auto& Existing=Placements[Row];
			if (Existing.Tile==Work.Tile.Key && Existing.AssetIndex==P.AssetIndex && Existing.Transform.Equals(P.Transform,.001)) return;
		}
	}
	P.Tile=Work.Tile.Key; P.HorizontalDistanceCap=FMath::Clamp(GetSettings().HorizontalDistanceCap,2.f,8.f); Work.Result.Add(P);
}
void AMLScatter::DrainResults(FCSPlaneDeformTileWork& Work)
{
	if (Work.Teacher)
	{
		FMLScatterPlacement P;
		while (Work.Teacher->Published.Dequeue(P)) AppendResult(Work,MoveTemp(P));
	}
	if (!Work.Rollout) return;
	PlaneDeformModel::FRolloutRock Rock;
	while (Work.Rollout->DequeueRock(Rock))
	{
		FMLScatterPlacement P; P.AssetIndex=Rock.Geo%LibraryAssets;
		P.Transform=FTransform(FQuat(Rock.Rotation).GetNormalized(),Work.Center+FVector(Rock.Position)*100.,FVector(Rock.Geo>=LibraryAssets?.5:1.));
		AppendResult(Work,MoveTemp(P));
	}
}
void AMLScatter::PublishResults(FCSPlaneDeformTileWork& Work,int32& Budget)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_PublishResults);
	if (Budget<=0 || Work.Published==Work.Result.Num()) return;
	const double Now=FPlatformTime::Seconds();
	if (Work.Published>0 && Now-Work.LastPublish<FMath::Clamp(GetSettings().ResultUpdateInterval,0.f,2.f)) return;
	Modify();
	const int32 Count=FMath::Min(Budget,Work.Result.Num()-Work.Published);
	const TConstArrayView<FMLScatterPlacement> Added(Work.Result.GetData()+Work.Published,Count);
	EnsurePlacementIndex();
	const int32 First=Placements.Num();
	Placements.Append(Added);
	for (int32 I=First;I<Placements.Num();++I)
	{
		AddToPlacementIndex(Placements[I]);
		if (Work.Teacher) Session->TeacherAdded.Add(Placements[I].SpatialId);
	}
	SpawnRocks(Added);
	Work.Published+=Count; PublishedRocks+=Count; Budget-=Count; Work.LastPublish=Now;
	bHasResult=true;
	for (const auto& P:Added) MarkRockTerrainDirty(P);
}
bool AMLScatter::StartTile(FCSPlaneDeformTileWork& Work,FString& Error)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_StartTile);
	using namespace PlaneDeformModel;
	auto& S=*Session; const auto& C=GetSettings(); const FTransform& T=S.LandscapeTransform;
	const double Quads=TileSizeCm/T.GetScale3D().X; const FIntRect& Core=Work.Tile.Core;
	const FVector Center=T.TransformPosition(FVector((Work.Tile.Key.X+.5)*Quads,(Work.Tile.Key.Y+.5)*Quads,0));
	const int32 Margin=Work.Tile.bTeacher?72:FMath::Clamp(FMath::RoundToInt(C.ContextMargin),0,128),Extent=256+2*Margin,N=Extent+1;
	// A 1 m lattice in the model's tile frame: row i is y = E/2 - i, column j is x = j - E/2 metres from the tile centre.
	auto* Cached=UpdateHeightWindow(S,Work.Tile,Center,Extent,Error);
	if (!Cached) return false;
	auto& Window=*Cached;
	const double Base=Window.Base;
	const TArray<float>& Field=Window.Field;
	Work.Center=FVector(Center.X,Center.Y,Base);
	Work.bStarted=true; Work.Started=FPlatformTime::Seconds();
	const uint32 Seed=(uint32(C.Seed)+GetTypeHash(Work.Tile.Key))&0x7fffffff;
	// Rocks already placed in the window are fixed context: the library mesh at unit scale (geo = asset) or half size (geo = asset + 5).
	TArray<FRolloutRock> Neighbours; const double Half=Extent*50.;
	const auto* Retained=RetainedTileAreas.Find(Work.Tile.Key);
	EnsurePlacementIndex();
	const FVector2D CenterXY(Work.Center);
	const FIntRect Cells=DirtyTileRange(FBox2D(CenterXY-FVector2D(Half),CenterXY+FVector2D(Half)),PlacementGridOrigin.GetValue());
	for (int32 Row:FindPlacements(Cells))
	{
		const auto& P=Placements[Row];
		if (P.AssetIndex<0 || P.AssetIndex>=LibraryAssets) continue;
		const FVector D=P.Transform.GetLocation()-Work.Center; const FVector Scale=P.Transform.GetScale3D();
		if (FMath::Abs(D.X)>=Half || FMath::Abs(D.Y)>=Half || !Scale.AllComponentsEqual(.001)) continue;
		const bool bHalf=FMath::IsNearlyEqual(Scale.X,.5,.01);
		if (!bHalf && !FMath::IsNearlyEqual(Scale.X,1.,.01)) continue;
		FRolloutRock Rock; Rock.Geo=P.AssetIndex+(bHalf?LibraryAssets:0); Rock.Position=FVector3d(D*.01);
		Rock.Rotation=FQuat4d(P.Transform.GetRotation().GetNormalized());
		Rock.bKeepAsFixedContext=Retained!=nullptr;
		Neighbours.Add(Rock);
	}
	if (Work.Tile.bTeacher)
	{
		auto Teacher=MakeShared<FTeacherTile,ESPMode::ThreadSafe>();
		if (!S.TeacherGeometry) S.TeacherGeometry=MakeShared<FTeacherGeometry,ESPMode::ThreadSafe>();
		Teacher->Geometry=S.TeacherGeometry;
		Teacher->Library=S.Library; Teacher->Extent=Extent; Teacher->Field=Field;
		Teacher->WorldOrigin=Work.Center+FVector(-Extent*.5,Extent*.5,0)*100.;
		Teacher->Box=GeneratorBounds->GetComponentTransform(); Teacher->BoxExtent=GeneratorBounds->GetUnscaledBoxExtent();
		Teacher->Owner=Work.Tile.Key; Teacher->HorizontalLimit=FMath::Clamp(C.HorizontalDistanceCap,2.f,8.f);
		Teacher->GroupBudget=FMath::Clamp(C.CandidateGroupsPerTick,1,8192);
		const auto SourceXY=[&](FIntPoint P)
		{
			const FVector3f Local=ToSource(T.TransformPosition(FVector(P.X,P.Y,0))-Teacher->WorldOrigin);
			return FVector2D(Local.X,Local.Z);
		};
		Teacher->LandscapeXY+=SourceXY(S.Extent.Min); Teacher->LandscapeXY+=SourceXY(S.Extent.Max);
		for (const auto& Rock:Neighbours)
		{
			FMLScatterPlacement P; P.AssetIndex=Rock.Geo%LibraryAssets;
			P.Transform=FTransform(Rock.Rotation,Work.Center-Teacher->WorldOrigin+Rock.Position*100.,FVector(Rock.Geo>=LibraryAssets?.5:1.));
			Teacher->Neighbours.Add(SourcePose(P));
		}
		Work.Neighbours=Neighbours.Num(); Work.Teacher=Teacher;
		Work.Task=UE::Tasks::Launch(UE_SOURCE_LOCATION,[Teacher]() { Teacher->Run(); },UE::Tasks::ETaskPriority::BackgroundNormal);
		return true;
	}
	if (TestStubSeconds>=0)
	{
		for (int32 K=0;K<3;++K)
		{
			const int32 X=96*(K-1);
			FMLScatterPlacement P; P.AssetIndex=K; P.Tile=Work.Tile.Key;
			P.Transform=FTransform(FQuat::Identity,Work.Center+FVector(X,0,Field[(Extent/2)*N+X+Extent/2])*100.,FVector(K==2?.5:1.));
			Work.StubResult.Add(P);
		}
		Work.Neighbours=Neighbours.Num();
		const float Seconds=TestStubSeconds;
		Work.Task=UE::Tasks::Launch(UE_SOURCE_LOCATION,[Seconds]() { FPlatformProcess::Sleep(Seconds); });
		return true;
	}
	FString PackageError;
	const TSharedPtr<FPackage,ESPMode::ThreadSafe> Package=FPackage::Get(&PackageError);
	if (!Package) { Error=FString::Printf(TEXT("MLScatter model: %s"),*PackageError); return false; }
	FRolloutSettings Settings; Settings.HorizontalCap=FMath::Clamp(C.HorizontalDistanceCap,2.f,8.f); Settings.Seed=Seed; Settings.Core=256; Settings.bRefine=C.bRefineWithGpu;
	const FTransform Box=GeneratorBounds->GetComponentTransform();
	const FVector BoxExtent=GeneratorBounds->GetUnscaledBoxExtent();
	// AppendResult tests pivot ownership in Landscape coordinates. For a level Landscape, its XY tile can also be clipped here.
	const FVector LandscapeUp=T.GetUnitAxis(EAxis::Z);
	const bool LevelLandscape=LandscapeUp.X==0. && LandscapeUp.Y==0.;
	const FVector CoreExtent((Core.Max.X-Core.Min.X)*.5,(Core.Max.Y-Core.Min.Y)*.5,0.);
	const FTransform CoreBox(T.GetRotation(),T.TransformPosition(FVector(Core.Min.X+CoreExtent.X,Core.Min.Y+CoreExtent.Y,0.)),T.GetScale3D());
	TSharedPtr<const FMLScatterRetainedArea,ESPMode::ThreadSafe> Known;
	if (Retained) Known=MakeShared<FMLScatterRetainedArea,ESPMode::ThreadSafe>(*Retained);
	TArray<FBox> MeshBounds;
	double MeshReachCm=0.;
	FBox2D SculptBounds(ForceInit);
	if (Known)
	{
		for (const auto& Mesh:RockMeshes)
		{
			const FBox Bounds=Mesh->GetBoundingBox();
			MeshBounds.Add(Bounds);
			MeshReachCm=FMath::Max(MeshReachCm,Bounds.Min.GetAbs().ComponentMax(Bounds.Max.GetAbs()).Length());
		}
		for (const FBox2D& Region:Known->SculptRegions) SculptBounds+=Region;
	}
	Settings.CanPlaceIn=[Known,Origin=FVector2D(Work.Center),Box,BoxExtent,CoreBox,CoreExtent,LevelLandscape,MeshReachCm,SculptBounds](const FBox2D& Pivots)
	{
		const FBox2D World(Origin+100.*Pivots.Min,Origin+100.*Pivots.Max);
		FFootprint Polygon=ClipFootprint(TilePolygon(World),Box,BoxExtent);
		if (LevelLandscape) Polygon=ClipFootprint(MoveTemp(Polygon),CoreBox,CoreExtent);
		if (Polygon.IsEmpty()) return false;
		if (!Known) return true;
		for (const FVector2D& P:Polygon) if (!Known->Contains(P)) return true;
		const FBox2D Footprint=World.ExpandBy(MeshReachCm);
		return SculptBounds.bIsValid && Footprint.Intersect(SculptBounds) && TouchesSculpt(Footprint,Known->SculptRegions);
	};
	if (Known)
	{
		Settings.CanPlaceAt=[Known,Box,BoxExtent,Origin=Work.Center,MeshBounds=MoveTemp(MeshBounds)](int32 Geo,const FVector3d& Position,const FQuat4d& Rotation)
		{
			const FTransform Pose(Rotation,Origin+100.*Position,FVector(Geo>=LibraryAssets?.5:1.));
			return InBox(Box,BoxExtent,Pose.GetLocation()) && Known->Allows(Pose,MeshBounds[Geo%LibraryAssets]);
		};
	}
	const TSharedRef<FTileRollout,ESPMode::ThreadSafe> Rollout=MakeShared<FTileRollout,ESPMode::ThreadSafe>();
	if (!Rollout->Start(Package,Field,Extent,Neighbours,Settings,Error,Window.Prepared)) return false;
	Window.Prepared=Rollout->PreparedTile();
	Work.Rollout=Rollout; Work.Neighbours=Neighbours.Num();
	// The worker only queues value copies. Actor creation and result publication stay on the editor thread.
	Work.Task=UE::Tasks::Launch(UE_SOURCE_LOCATION,[Rollout]() { while (Rollout->Step()) {} });
	UE_LOG(LogTemp,Log,TEXT("MLScatter: tile %s started (%d neighbours, base %.1f cm, seed %u; resampled %d/%d heights)."),*Work.Tile.Key.ToString(),Neighbours.Num(),Base,Seed,Window.ResampledVertices,Window.Field.Num());
	return true;
}
bool AMLScatter::FinishTile(FCSPlaneDeformTileWork& Work,FString& Error)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_FinishTile);
	using namespace PlaneDeformModel;
	auto& S=*Session;
	TArray<FMLScatterPlacement> Rocks=MoveTemp(Work.StubResult);
	FString Summary=TEXT("test stub"); S.LastNeighbors=Work.Neighbours;
	if (Work.Teacher)
	{
		if (!Work.Teacher->Error.IsEmpty()) { Error=Work.Teacher->Error; return false; }
		DrainResults(Work);
		Summary=FString::Printf(TEXT("native teacher: %d search regions, %d accepted, %d reselections reused cached scores, %d decision readbacks"),
			Work.Teacher->Regions.Load(),Work.Teacher->Accepted.Load(),Work.Teacher->CachedReselections,Work.Teacher->DecisionReadbacks);
	}
	if (Work.Rollout)
	{
		const FTileRollout& Rollout=*Work.Rollout; const FRolloutStats& Stats=Rollout.Stats;
		if (Stats.StopReason.StartsWith(TEXT("ML inference failed")) || Stats.StopReason.StartsWith(TEXT("Terrain preparation failed"))) { Error=Stats.StopReason; return false; }
		if (!Rollout.IsDone() || Stats.StopReason==TEXT("cancelled")) { Error=FString::Printf(TEXT("The model stopped on tile %s."),*Work.Tile.Key.ToString()); return false; }
		DrainResults(Work); // Drain the last accepts after task completion; streamed rocks must not be appended twice.
		if (!Rollout.StreamsResults()) for (const FRolloutRock& Rock:Rollout.NewRocks())
		{
			FMLScatterPlacement P; P.AssetIndex=Rock.Geo%LibraryAssets;
			P.Transform=FTransform(FQuat(Rock.Rotation).GetNormalized(),Work.Center+FVector(Rock.Position)*100.,FVector(Rock.Geo>=LibraryAssets?.5:1.));
			Rocks.Add(P);
		}
		S.LastNeighbors=Work.Neighbours-Stats.InitialDropped;
		Summary=FString::Printf(TEXT("%d rounds (%s), %d proposed, %d repaired; refine moved %d (coverage %.3f -> %.3f); encoders %.1f s (%d runs), coverage filter %.1f ms (%d windows skipped), windows %.1f s, refine %.1f s"),
			Stats.Rounds,*Stats.StopReason,Stats.Proposed,Stats.Repaired,Stats.RefineMoved,Stats.RefineCoverageBefore,Stats.RefineCoverageAfter,Stats.SecondsEncoders,
			Stats.EncoderRuns,1000.*Stats.SecondsCoverageFilter,Stats.WindowsFiltered,Stats.SecondsWindows,Stats.SecondsRefine);
	}
	for (FMLScatterPlacement& P:Rocks) AppendResult(Work,MoveTemp(P));
	if (const FString Folder=CVarDumpTiles.GetValueOnGameThread(); !Folder.IsEmpty() && (Work.Rollout || Work.Teacher))
	{
		using namespace PlaneDeformModel;
		const FString Name=FString::Printf(TEXT("tile_%d_%d"),Work.Tile.Key.X,Work.Tile.Key.Y);
		const TArray<float>& Field=Work.Teacher?Work.Teacher->Field:Work.Rollout->Field();
		FFileHelper::SaveArrayToFile(TArrayView<const uint8>(reinterpret_cast<const uint8*>(Field.GetData()),Field.Num()*sizeof(float)),*(Folder/Name+TEXT(".f32")));
		TArray<FString> Kept,Fixed;
		for (const FMLScatterPlacement& P:Work.Result)
			Kept.Add(RockJson(P.AssetIndex+(P.Transform.GetScale3D().X<.75?LibraryAssets:0),(P.Transform.GetLocation()-Work.Center)*.01,P.Transform.GetRotation()));
		FRolloutStats Stats;
		int32 Extent;
		if (Work.Teacher)
		{
			Extent=Work.Teacher->Extent;
			Stats.Rounds=Work.Teacher->Regions.Load(); Stats.StopReason=TEXT("teacher_search_complete");
			for (int32 I=0;I<Work.Neighbours;++I)
			{
				const auto& P=Work.Teacher->Neighbours[I]; const FTransform Pose=UnrealPose(P);
				Fixed.Add(RockJson(FMath::RoundToInt(P.Origin.W)+(Pose.GetScale3D().X<.75?LibraryAssets:0),(Work.Teacher->WorldOrigin+Pose.GetLocation()-Work.Center)*.01,Pose.GetRotation()));
			}
		}
		else
		{
			Extent=Work.Rollout->Extent(); Stats=Work.Rollout->Stats;
			for (const FRolloutRock& Rock:Work.Rollout->AllRocks()) if (Rock.Round<0) Fixed.Add(RockJson(Rock.Geo,FVector(Rock.Position),FQuat(Rock.Rotation)));
		}
		FFileHelper::SaveStringToFile(FString::Printf(TEXT("{\"tile\": [%d, %d], \"extent\": %d, \"core\": 256, \"field\": \"%s\", \"center_cm\": [%.3f, %.3f, %.3f], ")
			TEXT("\"seconds\": %.3f, \"rounds\": %d, \"stop\": \"%s\", \"refine_moved\": %d, \"refine_pruned\": %d,\n\"rocks\": [\n  %s],\n\"neighbours\": [\n  %s]}\n"),
			Work.Tile.Key.X,Work.Tile.Key.Y,Extent,*(Folder/Name+TEXT(".f32")),Work.Center.X,Work.Center.Y,Work.Center.Z,FPlatformTime::Seconds()-Work.Started,
			Stats.Rounds,*Stats.StopReason,Stats.RefineMoved,Stats.RefinePrunedNoArea+Stats.RefinePrunedRedundant,*FString::Join(Kept,TEXT(",\n  ")),*FString::Join(Fixed,TEXT(",\n  "))),
			*(Folder/Name+TEXT(".json")));
	}
	UE_LOG(LogTemp,Log,TEXT("MLScatter: tile %s: %d rocks (%d outside the tile or Bounds), %d neighbours, %.1f s; %s."),*Work.Tile.Key.ToString(),Work.Result.Num(),Work.Outside,
		S.LastNeighbors,FPlatformTime::Seconds()-Work.Started,*Summary);
	Work.bFinished=true; Work.Task={}; Work.Rollout.Reset(); return true;
}
void AMLScatter::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	BindLandscapeNotifications();
	if (SculptTransactionId.IsValid()) return;
	if (bFitAfterPlacement)
	{
		bFitAfterPlacement=false;
		if (InitialRelativeBox.IsSet()) FitInitialBoxToLandscape(FindLandscape());
	}
	TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_Tick);
	PollRetiredJobs();
	if (bSculptEnded)
	{
		bSculptEnded=false;
		for (const auto& Object:DeferredSculptObjects) if (Object.IsValid()) SculptObjectModified(Object.Get());
		DeferredSculptObjects.Reset();
		if (Session) Session->ChangeTime=0;
		for (const auto& Component:DeferredLayerComponents) if (Component.IsValid()) Component->RequestHeightmapUpdate(true,true,false);
		DeferredLayerComponents.Reset();
	}
	SyncGenerationSize();
	if (CheckBoundsChanges()) return;
	ReservedGpuMB=float(ReservedGpuBytes())/1000000; PeakGpuMB=float(CSPlaneDeform::PeakGpuBytes())/1000000;
	if (bRestorePending) RefreshRocks();
	const bool Requested=Session && Session->bGenerateRequested;
	if (Requested) PinBoundsLandscape();
	if ((GetSettings().bAutoRegenerate || Requested) && (!Session || !Session->Landscape.IsValid()))
	{
		// Auto mode retries each tick until a usable Landscape appears, so report the reason once and stay unpaused.
		const TCHAR* Message=TEXT("Generate requires a loaded Landscape with a persistent base height layer.");
		if (!InitializeTiles(true)) { StopWork(); if (Status!=Message) SetStatus(Message); return; }
	}
	if (!Session) return;
	auto& S=*Session;
	RefreshLoadedLandscape();
	if (S.bInitializing)
	{
		AdvanceInitialization(FMath::Clamp(GetSettings().SnapshotBudgetMs,.5f,8.f)*.001);
		if (S.bGenerateRequested) Status=FString::Printf(TEXT("Reading terrain: %d/%d components, %d/%d tiles"),S.NextComponent,S.InitializationComponents.Num(),S.NextTile,S.InitializationTiles.Num());
		return;
	}
	if (S.bMergeRetry && ReservedGpuBytes()<GenerationBudgetBytes) { S.bMergeRetry=false; RequestLandscapeUpdate(false); }
	CheckLandscapeChanges();
	if (!S.Job && S.bGenerateRequested)
	{
		if (RockMeshes.Num()!=LibraryAssets || RockMeshes.Contains(nullptr)) { Cancel(); SetStatus(TEXT("Configure the five rock meshes in the MLScatter settings asset.")); return; }
		const bool All=S.bRebuildAll,TeacherRequest=S.bTeacherRequest; S.bGenerateRequested=false; S.bRebuildAll=false; S.bTeacherRequest=false;
		if (!SameBounds())
		{
			// Keep the overlap, clip published rocks and schedule only missing coverage.
			const FTransform OldBox=GeneratedBoundsTransform,NewBox=GeneratorBounds->GetComponentTransform();
			const FVector OldExtent=GeneratedBoundsExtent,NewExtent=GeneratorBounds->GetUnscaledBoxExtent();
			auto Changed=[&](FIntPoint Key)
			{
				return OldExtent.IsZero() || BoundsCoverageChanged(TileRect(Key),OldBox,OldExtent,NewBox,NewExtent);
			};
			for (int32 I=S.Active.Num()-1;I>=0;--I) if (Changed(S.Active[I].Tile.Key) || !TileInBounds(S.Active[I].Tile.Key))
			{
				AbortTileWork(S,S.Active[I]);
				PublishedRocks=FMath::Max(0,PublishedRocks-S.Active[I].Published); S.Active.RemoveAt(I);
				TotalTiles=FMath::Max(CompletedTiles,TotalTiles-1);
			}
			const int32 Removed=S.PendingTiles.RemoveAll([&](const auto& Tile) { return Changed(Tile.Key) || !TileInBounds(Tile.Key); });
			TotalTiles=FMath::Max(CompletedTiles,TotalTiles-Removed);
			for (auto It=S.DeferredTiles.CreateIterator();It;++It) if (!TileInBounds(*It)) { S.DeferredTeacherTiles.Remove(*It); It.RemoveCurrent(); }
			EnsurePlacementIndex();
			TSet<FIntPoint> Owned(GeneratedTiles); for (const auto& Pair:PlacementsByOwner) Owned.Add(Pair.Key);
			for (const auto& Pair:RetainedTileAreas) Owned.Add(Pair.Key);
			Modify();
			const int32 CountBeforeClip=Placements.Num();
			for (const FIntPoint& Key:Owned)
			{
				if (!TileInBounds(Key) || (!OldExtent.IsZero() && Changed(Key))) ClipTileToBounds(Key,OldBox,OldExtent);
				else if (!OldExtent.IsZero() && !GeneratedTiles.Contains(Key)) RetainedTileAreas.FindOrAdd(Key);
			}
			if (Placements.Num()!=CountBeforeClip) for (AMLScatterRock* Rock:GetRocks()) if (!InBounds(Rock->GetActorLocation())) Rock->Destroy();
			GeneratedBoundsTransform=NewBox; GeneratedBoundsExtent=NewExtent;
			// Shrinking can remove tiles without queuing a replacement. Remove their terrain contribution too.
			for (auto It=S.TerrainDirty.CreateIterator();It;++It) if (!TileInBounds(It.Key()) || GeneratedTiles.Contains(It.Key())) { UpdateTileLandscape(It.Value()); It.RemoveCurrent(); }
		}
		const TSet<FIntPoint> Done(GeneratedTiles); int32 Queued=0,Inside=0;
		if (All) { Modify(); RetainedTileAreas.Reset(); }
		for (int32 J=0;J<S.Tiles.Num();++J)
		{
			const FIntPoint Key=S.Tiles[J].Key;
			if (!TileInBounds(Key)) continue;
			++Inside;
			if (!All && (Done.Contains(Key) || S.PendingTiles.ContainsByPredicate([&](const auto& T) { return T.Key==Key; })
				|| S.Active.ContainsByPredicate([&](const auto& W) { return W.Tile.Key==Key; }))) continue;
			QueueTile(J,TeacherRequest); ++Queued;
		}
		if (Queued) SetStatus(FString::Printf(TEXT("Queued %d of %d tiles inside Bounds (%s)."),Queued,Inside,TeacherRequest?TEXT("geometric teacher"):TEXT("ML policy")));
		else if (S.Active.IsEmpty() && S.PendingTiles.IsEmpty())
		{
			bIsGenerating=false;
			SetStatus(Inside?FString::Printf(TEXT("All %d tiles inside Bounds already have results; Regenerate rebuilds them."),Inside):FString(TEXT("No loaded Landscape tile overlaps Bounds.")));
		}
	}
	if (!S.bGenerating) { bIsGenerating=false; return; }
	// Pending sculpt input must be compared before any stale result can be published.
	if (!S.ChangedRegions.IsEmpty()) return;
	if (S.Job)
	{
		if (S.Job->Failed.Load()) { Cancel(); SetStatus(TEXT("GPU cleanup readback failed.")); return; }
		if (S.Job->Ready.Load()) FinishCleanup();
		else AdvanceJob(S.Job,FMath::Clamp(GetSettings().CandidateGroupsPerTick,1,8192));
		return;
	}
	if (S.bTeacherCleanup) { AdvanceTeacherCleanup(); return; }
	int32 PublishBudget=FMath::Clamp(GetSettings().ResultsPerUpdate,1,1024);
	for (int32 J=S.Active.Num()-1;J>=0;--J)
	{
		auto& Work=S.Active[J];
		if (Work.Tile.Revision!=S.Tiles[Work.Tile.Index].Revision)
		{
			// Discard unpublished work computed against the old terrain.
			AbortTileWork(S,Work);
			PublishedRocks=FMath::Max(0,PublishedRocks-Work.Published); S.Active.RemoveAt(J); continue;
		}
		FString Error;
		if (Work.Rollout) Work.Rollout->SetSculptPaused(false);
		if (Work.Teacher) Work.Teacher->Paused.Store(false);
		if (!Work.bStarted)
		{
			if (S.RetiringTileTask.IsValid() && !S.RetiringTileTask.IsCompleted()) continue;
			S.RetiringTileTask={};
			if (!StartTile(Work,Error)) { Cancel(); SetStatus(Error); return; }
		}
		else if (!Work.bFinished)
		{
			DrainResults(Work);
			if (Work.Task.IsCompleted() && !FinishTile(Work,Error)) { Cancel(); SetStatus(Error); return; }
		}
		PublishResults(Work,PublishBudget);
		const double Now=FPlatformTime::Seconds(); const float LogInterval=CVarProgressLogInterval.GetValueOnGameThread();
		if (LogInterval>0 && Now-Work.LastProgressLog>=FMath::Max(.1f,LogInterval))
		{
			Work.LastProgressLog=Now;
			UE_LOG(LogTemp,Log,TEXT("MLScatter progress: tiles %d/%d; tile %s %.1f s; %s; visible %d, queued %d; total visible %d"),
				CompletedTiles,TotalTiles,*Work.Tile.Key.ToString(),Now-Work.Started,
				*(Work.Teacher?Work.Teacher->ProgressDescription():Work.Rollout?Work.Rollout->ProgressDescription():FString(Work.bFinished?TEXT("publishing"):TEXT("starting"))),Work.Published,Work.Result.Num()-Work.Published,PublishedRocks);
		}
		if (Work.bFinished && Work.Published==Work.Result.Num())
		{
			// The tile's single terrain merge: covers its old rocks' removal and every rock it published.
			TSet<FIntPoint> DirtyCells;
			if (S.TerrainDirty.RemoveAndCopyValue(Work.Tile.Key,DirtyCells)) UpdateTileLandscape(DirtyCells);
			Modify(); GeneratedTiles.AddUnique(Work.Tile.Key); RetainedTileAreas.Remove(Work.Tile.Key); ++CompletedTiles; S.Active.RemoveAt(J);
		}
	}
	// One tile at a time: the next job needs this tile's rocks as its fixed neighbours.
	if (S.Active.IsEmpty() && !S.PendingTiles.IsEmpty())
	{
		const int32 Best=GetSettings().bPrioritizeViewport?SelectTile(S.PendingTiles,ViewLocation()):0;
		FCSPlaneDeformTileWork Work; Work.Tile=S.PendingTiles[Best]; S.PendingTiles.RemoveAt(Best);
		if (!RetainedTileAreas.Contains(Work.Tile.Key)) ClearTile(Work.Tile.Key);
		S.Active.Add(MoveTemp(Work));
	}
	ActiveTiles=S.Active.Num();
	FString Stage;
	if (!S.Active.IsEmpty())
	{
		const auto& Work=S.Active[0];
		if (Work.bFinished) Stage=FString::Printf(TEXT("; spawning tile %s"),*Work.Tile.Key.ToString());
		else if (Work.Teacher) Stage=FString::Printf(TEXT("; tile %s, %s"),*Work.Tile.Key.ToString(),*Work.Teacher->ProgressDescription());
		else if (Work.bStarted) Stage=FString::Printf(TEXT("; tile %s %.0f s; %s"),*Work.Tile.Key.ToString(),FPlatformTime::Seconds()-Work.Started,
			*(Work.Rollout?Work.Rollout->ProgressDescription():FString(TEXT("starting"))));
	}
	Status=FString::Printf(TEXT("Generating: %d/%d tiles, %d rocks published%s"),CompletedTiles,TotalTiles,PublishedRocks,*Stage);
	if (S.Active.IsEmpty() && S.PendingTiles.IsEmpty())
	{
		S.bTeacherRequest=false;
		S.TeacherGeometry.Reset();
		if (S.TeacherAdded.Num() && Placements.Num()>1)
		{
			TMap<FIntPoint,TArray<int32>> Groups;
			for (int32 I=0;I<Placements.Num();++I) if (S.TeacherAdded.Contains(Placements[I].SpatialId))
			{
				const FVector P=Placements[I].Transform.GetLocation();
				Groups.FindOrAdd(FIntPoint(FMath::FloorToInt(P.X/DirtyTileSizeCm),FMath::FloorToInt(P.Y/DirtyTileSizeCm))).Add(I);
			}
			TArray<FIntPoint> Keys; Groups.GetKeys(Keys);
			Keys.Sort([](FIntPoint A,FIntPoint B) { return A.Y==B.Y?A.X>B.X:A.Y>B.Y; });
			for (FIntPoint Key:Keys) S.TeacherCleanupGroups.Add(MoveTemp(Groups.FindChecked(Key)));
			S.TeacherAdded.Reset(); S.bTeacherCleanup=true;
			if (ALandscape* L=S.Landscape.Get()) L->ForceLayersFullUpdate();
			SetStatus(TEXT("Teacher layout: checking collision and coverage on original and deformed terrain."));
			return;
		}
		S.TeacherAdded.Reset();
		S.bGenerating=false; bIsGenerating=false; SetStatus(FString::Printf(TEXT("Complete: %d tiles, %d rocks."),CompletedTiles,Placements.Num()));
	}
}
void AMLScatter::UpgradeTileLayout()
{
	if (TileLayoutVersion==0) for (auto& P:Placements) if (P.Tile.X!=MIN_int32) P.Tile=FIntPoint(FMath::FloorToInt(P.Tile.X/4.),FMath::FloorToInt(P.Tile.Y/4.));
	// Results saved before completion tracking stay: their owner tiles count as generated.
	if (TileLayoutVersion<2) for (const auto& P:Placements) if (P.Tile.X!=MIN_int32) GeneratedTiles.AddUnique(P.Tile);
	TileLayoutVersion=2; TileSize=256;
}
void AMLScatter::PostLoad() { Super::PostLoad(); UpgradeTileLayout(); SyncGenerationSize(); bRestorePending=true; bHasResult=!Placements.IsEmpty(); }
void AMLScatter::PostRegisterAllComponents()
{
	Super::PostRegisterAllComponents(); bRestorePending=true;
	if (!EditorTickerHandle.IsValid() && GetWorld() && GetWorld()->WorldType==EWorldType::Editor && !HasAnyFlags(RF_ClassDefaultObject|RF_ArchetypeObject))
	{
		BindLandscapeNotifications();
		if (GEngine && !GEngine->OnLevelActorAttached().IsBoundToObject(this))
		{
			GEngine->OnLevelActorAttached().AddWeakLambda(this,[this](AActor* Child,const AActor* Parent)
			{
				if (Parent==this) if (auto* Rock=Cast<AMLScatterRock>(Child)) Rock->UpdateTileIndex();
			});
			GEngine->OnLevelActorDetached().AddWeakLambda(this,[this](AActor* Child,const AActor* Parent)
			{
				if (Parent==this) if (auto* Rock=Cast<AMLScatterRock>(Child)) UnindexRock(Rock);
			});
		}
		EditorTickerHandle=FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateWeakLambda(this,[this](float DeltaSeconds)
		{
			if (!IsActorBeingDestroyed() && GEditor && GetWorld()==GEditor->GetEditorWorldContext().World()) Tick(DeltaSeconds);
			return true;
		}));
		// A background editor drops to a few frames per second; whole-map work keeps the full rate until it is done.
		auto* Throttle=GEditor?&GEditor->ShouldDisableCPUThrottlingDelegates:nullptr;
		if (Throttle && !Throttle->ContainsByPredicate([this](const auto& D) { return D.IsBoundToObject(this); })) Throttle->Add(UEditorEngine::FShouldDisableCPUThrottling::CreateWeakLambda(this,[this]() { return bIsGenerating || (Session && (Session->bInitializing || Session->bGenerating)); }));
	}
}
void AMLScatter::BeginDestroy()
{
	FTSTicker::RemoveTicker(EditorTickerHandle); EditorTickerHandle.Reset(); RemoveThrottleOverride(this);
	StopWork();
	if (Session && Session->RetiringTileTask.IsValid()) Session->RetiringTileTask.Wait();
	UnbindLandscapeNotifications(); Super::BeginDestroy();
}
void AMLScatter::Destroyed()
{
	// Not a user Cancel: undoing the deletion resumes automatic generation.
	FTSTicker::RemoveTicker(EditorTickerHandle); EditorTickerHandle.Reset(); RemoveThrottleOverride(this);
	StopWork(); UnbindLandscapeNotifications();
	// The rocks belong to this generator and its raise layer: they go with it, and undo restores both.
	if (UWorld* World=GetWorld(); World && !World->bIsTearingDown) for (AMLScatterRock* Rock:GetRocks()) Rock->Destroy();
	Super::Destroyed();
}
#if WITH_EDITOR
// Rock actors are reconciled on the next editor tick rather than inside the property or undo notification.
void AMLScatter::PostEditChangeProperty(FPropertyChangedEvent& Event)
{
	const bool BoundsEdit=Event.GetMemberPropertyName()==GET_MEMBER_NAME_CHECKED(AMLScatter,GenerationSizeMeters);
	if (BoundsEdit && GeneratorBounds)
	{
		const FVector Scale=GeneratorBounds->GetComponentScale().GetAbs();
		FVector Extent=GeneratorBounds->GetUnscaledBoxExtent();
		if (Scale.X>SMALL_NUMBER && FMath::IsFinite(GenerationSizeMeters.X)) Extent.X=FMath::Max(1.,GenerationSizeMeters.X)*50./Scale.X;
		if (Scale.Y>SMALL_NUMBER && FMath::IsFinite(GenerationSizeMeters.Y)) Extent.Y=FMath::Max(1.,GenerationSizeMeters.Y)*50./Scale.Y;
		GeneratorBounds->Modify(); GeneratorBounds->SetBoxExtent(Extent);
	}
	Super::PostEditChangeProperty(Event); SyncGenerationSize(); TileSize=256;
	if (!BoundsEdit) { PlacementGridOrigin.Reset(); StopWork(); bRestorePending=true; }
}
void AMLScatter::PostEditUndo() { Super::PostEditUndo(); PlacementGridOrigin.Reset(); SyncGenerationSize(); StopWork(); bRestorePending=true; }
TArray<UE::Landscape::EditLayers::FEditLayerRenderItem> AMLScatter::GetRenderItems(const UE::Landscape::EditLayers::FMergeContext* Context) const
{
	using namespace UE::Landscape::EditLayers;
	FEditLayerTargetTypeState State(Context,ELandscapeToolTargetTypeFlags::Heightmap);
	if (SculptTransactionId.IsValid()) return {FEditLayerRenderItem(State,FInputWorldArea::CreateLocalComponent(),FOutputWorldArea::CreateLocalComponent(),false)};
	const auto* L=FindLandscape();
	const double Spacing=L?FMath::Max(1.,L->GetActorScale3D().X):100.;
	const double Halo=Session&&Session->Library?Session->Library->Halo*100.:12800.;
	const int32 Border=FMath::Clamp(FMath::CeilToInt(FMath::Max(Halo,(GetSettings().OpeningRadius+GetSettings().SmoothingRadius+8)*100)/Spacing),2,192);
	const int32 Neighbors=FMath::DivideAndRoundUp(Border,FMath::Max(1,L?L->ComponentSizeQuads:63));
	return {FEditLayerRenderItem(State,FInputWorldArea::CreateLocalComponent(FIntRect(-Neighbors,-Neighbors,Neighbors,Neighbors)),FOutputWorldArea::CreateLocalComponent(),false)};
}
bool AMLScatter::RenderLayer(UE::Landscape::EditLayers::FRenderParams& Params,UE::Landscape::FRDGBuilderRecorder& Recorder)
{
	if (!Params.MergeRenderContext->IsHeightmapMerge() || Placements.IsEmpty()) return false;
	if (SculptTransactionId.IsValid())
	{
		for (const auto& Info:Params.SortedComponentMergeRenderInfos) DeferredLayerComponents.Add(Info.Component);
		return false;
	}
	TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_RenderLayer);
	ALandscape* L=FindLandscape(); if (!L) return false;
	if (!Session) Session=MakeShared<FCSPlaneDeformSession,ESPMode::ThreadSafe>();
	if (!Session->Library)
	{
		Session->Library=MakeShared<FLibrary,ESPMode::ThreadSafe>(); FString Error;
		if (!LoadLibrary(*Session->Library,Error)) { Session->Library.Reset(); SetStatus(Error); return false; }
	}
	TArray<FPose> Poses;
	const auto Size=Params.RenderAreaSectionRect.Size();
	const FVector Begin=Params.RenderAreaWorldTransform.GetLocation();
	const FVector End=Params.RenderAreaWorldTransform.TransformPosition(FVector(Size.X-1,Size.Y-1,0));
	const FBox2D Area{FVector2D(Begin),FVector2D(End)};
	EnsurePlacementIndex();
	// Include a full deformation halo even when the render region misses the mesh bounds.
	const auto Cells=TouchingTileRange(Area.ExpandBy(Session->Library->Halo*100*MaxPlacementScale),PlacementGridOrigin.GetValue());
	for (int32 Row:FindPlacements(Cells))
	{
		const auto& P=Placements[Row];
		if (P.AssetIndex<0 || P.AssetIndex>=5 || !P.Transform.IsValid()) continue;
		const double Reach=Session->Library->Halo*100*P.Transform.GetScale3D().GetAbsMax();
		const FVector2D Origin(P.Transform.GetLocation());
		if (Area.Intersect(FBox2D(Origin-FVector2D(Reach),Origin+FVector2D(Reach)))) Poses.Add(SourcePose(P));
	}
	if (Poses.IsEmpty()) return false;
	const FVector4f Reduction(FMath::Tan(FMath::DegreesToRadians(FMath::Clamp(GetSettings().FeatherSlope,10.f,50.f))),FMath::Clamp(GetSettings().RaiseReductionStrength,0.f,1.f),FMath::Max(0.f,GetSettings().PreserveRaise),FMath::Max(GetSettings().PreserveRaise+.001f,GetSettings().FullDecayHeight));
	const FVector4f Smooth(FMath::Max(.1f,GetSettings().OpeningRadius),FMath::Clamp(GetSettings().SmoothingRadius,0.f,8.f),FMath::Clamp(GetSettings().SmoothingStrength,0.f,1.f),0);
	const bool Merged=MergeLayer(Params,Recorder,Session->Library,Poses,L->GetActorScale3D().Z,L->GetActorLocation().Z,EditLayerAlpha,Reduction,Smooth,FMath::Clamp(GetSettings().ReductionIterations,1,256),FMath::Clamp(GetSettings().SmoothingIterations,0,64));
	Session->bMergeRetry|=!Merged; return Merged;
}
#endif

ALandscape* AMLScatter::CreateLandscapeFromHeightfield(const FString& File,FIntPoint Size,FVector Origin,float SpacingCm,int32 ComponentQuads)
{
	if (FindLandscape()) { SetStatus(TEXT("A Landscape already exists; use it or import into a new level.")); return nullptr; }
	TArray<uint8> Bytes;
	if (Size.X<64 || Size.Y<64 || Size.X>8129 || Size.Y>8129 || (ComponentQuads!=63 && ComponentQuads!=127) || (Size.X-1)%ComponentQuads || (Size.Y-1)%ComponentQuads || SpacingCm<=0
		|| !FFileHelper::LoadFileToArray(Bytes,*File) || Bytes.Num()!=int64(Size.X)*Size.Y*4)
	{
		SetStatus(TEXT("Expected finite float32 world-cm heights and dimensions ComponentQuads*N+1 (64..8129), with 63 or 127 quads per component.")); return nullptr;
	}
	TArray<float> Heights; Heights.SetNumUninitialized(Size.X*Size.Y); FMemory::Memcpy(Heights.GetData(),Bytes.GetData(),Bytes.Num());
	float Min=FLT_MAX,Max=-FLT_MAX;
	for (float H:Heights) { if (!FMath::IsFinite(H)) { SetStatus(TEXT("Non-finite input height.")); return nullptr; } Min=FMath::Min(Min,H); Max=FMath::Max(Max,H); }
	Origin.Z=(Min+Max)*.5; const float ZScale=FMath::Max(1.f,(Max-Min)/511.f);
	TMap<FGuid,TArray<uint16>> HeightData; auto& Encoded=HeightData.Add(FGuid()); Encoded.Reserve(Heights.Num());
	for (float H:Heights) Encoded.Add(LandscapeDataAccess::GetTexHeight((H-Origin.Z)/ZScale));
	TMap<FGuid,TArray<FLandscapeImportLayerInfo>> Materials; Materials.Add(FGuid());
	const FScopedTransaction Transaction(NSLOCTEXT("PlaneDeform","ImportLandscape","Import MLScatter Landscape"));
	ALandscape* L=GetWorld()->SpawnActor<ALandscape>();
	if (!L) return nullptr;
	L->SetActorLocation(Origin); L->SetActorScale3D(FVector(SpacingCm,SpacingCm,ZScale));
	L->Import(FGuid::NewGuid(),0,0,Size.X-1,Size.Y-1,1,ComponentQuads,HeightData,nullptr,Materials,ELandscapeImportAlphamapType::Additive,TArrayView<const FLandscapeLayer>());
	if (auto* Partition=GetWorld()->GetWorldPartition())
	{
		Partition->SetEnableStreaming(true);
		GetWorld()->GetSubsystem<ULandscapeSubsystem>()->ChangeGridSize(L->GetLandscapeInfo(),FMath::Max(1,FMath::RoundToInt(TileSizeCm/(ComponentQuads*SpacingCm))));
	}
	L->SetActorLabel(TEXT("MLScatter Landscape")); L->MarkPackageDirty();
	FitInitialBoxToLandscape(L);
	RequestLandscapeUpdate(true); SetStatus(TEXT("Native Landscape imported; Generate places model rocks inside Bounds and raises the terrain under them."));
	return L;
}
