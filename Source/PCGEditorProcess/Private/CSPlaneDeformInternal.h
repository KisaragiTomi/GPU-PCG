#pragma once
#include "CoreMinimal.h"
#include "RenderGraphResources.h"
#include "RHIGPUReadback.h"
#include "RenderTargetPool.h"
#include "Tasks/Task.h"
#include "MLScatter.h"
class ULandscapeComponent;
namespace PlaneDeformModel { class FTileRollout; struct FPreparedTile; }

// GPU math deliberately retains the source's Y-up metres; conversion happens at the UE boundary.
namespace CSPlaneDeform
{
struct FTeacherTile;
struct FTeacherGeometry;
inline FVector3f ToSource(const FVector& P) { return FVector3f(P.X, P.Z, -P.Y) * .01f; }
inline FVector ToUnreal(const FVector3f& P) { return FVector(P.X, -P.Z, P.Y) * 100.; }
struct FPose { FVector4f X, Y, Z, Origin, IX, IY, IZ, IOrigin; };
struct FNode { FVector4f Lo, Hi; FIntVector4 Link; };
struct FAsset { FVector4f Lo, Hi; FIntVector4 Data, Reference; };
struct FLibrary
{
	TArray<FAsset> Assets;
	TArray<FNode> Nodes;
	TArray<FVector4f> Triangles, Samples, Reference, Flow, Openings;
	TArray<FVector3f> Contacts;
	TArray<FMatrix44f> Frames;
	float Halo = 0;
};
inline constexpr double TileSizeCm = 25600.;
inline constexpr int32 DirtyTileSizeMeters = 32;
inline constexpr double DirtyTileSizeCm = DirtyTileSizeMeters * 100.;
/** Half-open range of 32 m cells covering a positive-area world rectangle, aligned to the Landscape origin. */
FIntRect DirtyTileRange(const FBox2D& Region, const FVector2D& Origin);
FBox2D DirtyTileBounds(FIntPoint Key, const FVector2D& Origin);
// Decimal 200 MB ceiling with >15 MB headroom for driver descriptors/alignment.
inline constexpr uint64 GpuBudgetBytes = 176ull*1024*1024;
inline constexpr uint64 GenerationBudgetBytes = 112ull*1024*1024;
inline constexpr uint64 JobBudgetBytes = 48ull*1024*1024;
inline constexpr uint64 MergeBudgetBytes = 64ull*1024*1024;
struct FTile { FIntRect Core; FBox Bounds; FIntPoint Key=FIntPoint::ZeroValue; int32 Index = 0; uint32 Revision=0; bool bTeacher=false; };
/** True only if some positive-area part of Rect enters or leaves the generation footprint. */
bool BoundsCoverageChanged(const FBox2D& Rect, const FTransform& OldBox, const FVector& OldExtent, const FTransform& NewBox, const FVector& NewExtent);
/** Squared map (XY) distance from the camera; height is ignored so a high camera still ranks tiles by ground distance. */
inline double TileDistance(const FTile& Tile, const FVector& Camera)
{
	return FBox2D(FVector2D(Tile.Bounds.Min),FVector2D(Tile.Bounds.Max)).ComputeSquaredDistanceToPoint(FVector2D(Camera));
}
/** Nearest tile to the camera, whether or not it is in view. */
inline int32 SelectTile(const TArray<FTile>& Tiles, const FVector& Camera)
{
	int32 Best=INDEX_NONE; double BestDistance=DBL_MAX;
	for (int32 I=0;I<Tiles.Num();++I)
	{
		const double Distance=TileDistance(Tiles[I],Camera);
		if (Best==INDEX_NONE || Distance<BestDistance) { Best=I; BestDistance=Distance; }
	}
	return Best;
}
struct FInput
{
	TSharedPtr<FLibrary, ESPMode::ThreadSafe> Library;
	TArray<FPose> Poses, Existing;
	TArray<FVector4f> Terrain, Points, Directions, Openings;
	FVector4f Region = FVector4f(0,0,0,0);
	int32 Resolution = 0;
	float MeanLimit = 3, RaiseWeight = .05f, DistanceWeight = 1, FlowWeight = .5f;
	float TeacherHorizontalLimit = -1;
	// For regional teacher cleanup, context rocks participate in membership but cannot be removed.
	TBitArray<> MutableCleanupPoses;
	bool bQueryMembership = false;
	bool bMerge = false;
};
struct FGpuJob
{
	TSharedPtr<FInput, ESPMode::ThreadSafe> Input;
	// Teacher search regions share the read-only buffers held by this separately reserved job.
	TSharedPtr<FGpuJob, ESPMode::ThreadSafe> Geometry;
	TMap<FName, TRefCountPtr<FRDGPooledBuffer>> Buffers;
	TUniquePtr<FRHIGPUBufferReadback> Readback;
	TAtomic<bool> Pending{false}, Ready{false}, Failed{false};
	FVector4f Result = FVector4f(0,0,0,0);
	TArray<uint32> Membership;
	int32 InitOffset = 0, Iteration = 0, LastScoredIteration = -1;
	uint32 RejectedCandidates = 0;
	bool bInitialized = false;
	uint64 ReservedBytes = 0;
	uint64 AllocatedBytes = 0;
	FGPUFenceRHIRef RetirementFence;
	TRefCountPtr<IPooledRenderTarget> MergeOutput;
	uint64 ReleasedFrame = 0;
};
uint64 EstimateJobBytes(const FInput& Input, int32 Width=0, int32 Height=0);
bool ReserveJob(const TSharedPtr<FGpuJob,ESPMode::ThreadSafe>& Job, int32 Width=0, int32 Height=0);
void RetireJob(TSharedPtr<FGpuJob,ESPMode::ThreadSafe> Job);
void PollRetiredJobs();
uint64 ReservedGpuBytes();
uint64 PeakGpuBytes();
bool LoadLibrary(FLibrary& Out, FString& Error);
bool ReadSculptHeights(ALandscape* Landscape, FGuid BeforeLayer, const FIntRect& InclusiveExtent, TArray<uint16>& Out);
FPose MakePose(const FMatrix44f& Matrix, int32 Asset);
FTransform UnrealPose(const FPose& Pose);
FPose SourcePose(const FMLScatterPlacement& Pose);
void StartJob(const TSharedPtr<FGpuJob, ESPMode::ThreadSafe>& Job, int32 Budget);
void AdvanceJob(const TSharedPtr<FGpuJob, ESPMode::ThreadSafe>& Job, int32 Budget);
TArray<int32> SelectRedundant(const FInput& Input, const TArray<uint32>& Membership, float MinCollision, float MinRepeat);
bool MergeLayer(UE::Landscape::EditLayers::FRenderParams& Params, UE::Landscape::FRDGBuilderRecorder& Recorder,
	const TSharedPtr<FLibrary, ESPMode::ThreadSafe>& Library, const TArray<FPose>& Poses, float ZScale, float ZOffset, float Alpha,
	FVector4f ReductionSettings, FVector4f SmoothingSettings, int32 ReductionIterations, int32 SmoothIterations);
}

struct FCSPlaneDeformTileWork
{
	CSPlaneDeform::FTile Tile;
	// World cm: the tile centre, and Z the window's lowest height (the model's height origin).
	FVector Center=FVector::ZeroVector;
	/** The tile's native rollout (PlaneDeformModel), stepped by Task off the editor thread; null for the test stub. */
	TSharedPtr<PlaneDeformModel::FTileRollout, ESPMode::ThreadSafe> Rollout;
	TSharedPtr<CSPlaneDeform::FTeacherTile, ESPMode::ThreadSafe> Teacher;
	UE::Tasks::FTask Task;
	TArray<FMLScatterPlacement> StubResult;
	int32 Neighbours=0;
	bool bStarted=false, bFinished=false;
	double Started=0;
	TArray<FMLScatterPlacement> Result;
	int32 Published=0;
	double LastPublish=0;
	int32 Outside=0;
	double LastProgressLog=0;
};

struct FCSPlaneDeformHeightWindow
{
	struct FBlock
	{
		FIntRect SourceVertices{0,0,0,0};
		double MinHeight=DBL_MAX;
		bool bDirty=true;
	};
	TArray<FBlock> Blocks;
	TArray<double> WorldHeights;
	TArray<float> Field;
	double Base=DBL_MAX;
	uint64 LastUse=0;
	int32 ResampledVertices=0;
	TSharedPtr<PlaneDeformModel::FPreparedTile,ESPMode::ThreadSafe> Prepared;
};

struct FCSPlaneDeformSession
{
	TMap<FIntPoint,FCSPlaneDeformHeightWindow> HeightWindows;
	uint64 WindowUse=0;
	TSharedPtr<CSPlaneDeform::FLibrary, ESPMode::ThreadSafe> Library;
	TSharedPtr<CSPlaneDeform::FGpuJob, ESPMode::ThreadSafe> Job;
	TArray<CSPlaneDeform::FTile> PendingTiles;
	TArray<CSPlaneDeform::FTile> Tiles;
	TArray<FCSPlaneDeformTileWork> Active;
	// A cancelled worker owns its rollout until the in-flight graph has finished.
	UE::Tasks::FTask RetiringTileTask;
	int32 LastNeighbors=0;
	TArray<FIntRect> InitializationComponents;
	TArray<CSPlaneDeform::FTile> InitializationTiles;
	int32 NextComponent=0, NextTile=0;
	// bRebuildAll: the request came from Regenerate, so finished tiles inside Bounds are rebuilt too.
	bool bInitializing=false, bGenerateRequested=false, bRebuildAll=false;
	bool bTeacherRequest=false;
	TSharedPtr<CSPlaneDeform::FTeacherGeometry,ESPMode::ThreadSafe> TeacherGeometry;
	TSet<uint64> TeacherAdded;
	TArray<TArray<int32>> TeacherCleanupGroups;
	TArray<int32> TeacherCleanupRows;
	TSet<int32> TeacherRemovedRows;
	bool bTeacherCleanup=false;
	// 32 m cells touched by added or removed rocks, batched by model tile until its terrain merge.
	TMap<FIntPoint,TSet<FIntPoint>> TerrainDirty;
	TArray<FIntRect> ChangedRegions;
	TMap<FIntPoint,TWeakObjectPtr<ULandscapeComponent>> LoadedComponents;
	TSet<FIntPoint> DeferredTiles;
	TSet<FIntPoint> DeferredTeacherTiles;
	TMap<FIntPoint,FIntRect> KnownTileCores;
	TWeakObjectPtr<ALandscape> Landscape;
	double ChangeTime = 0;
	bool bMergeRetry = false;
	TArray<uint16> Heights;
	TArray<uint8> Valid;
	FIntRect Extent;
	FTransform LandscapeTransform;
	int32 Width = 0, Height = 0;
	bool bGenerating = false;
};
