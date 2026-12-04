#pragma once
#include "CSPlaneDeformInternal.h"
#include "Containers/Queue.h"

namespace CSPlaneDeform
{
struct FTeacherGeometry
{
	FTeacherGeometry();
	~FTeacherGeometry();
	TSharedPtr<FGpuJob,ESPMode::ThreadSafe> Allocation;
};
// One manual teacher tile. Only value snapshots cross from the editor to the worker.
struct FTeacherTile
{
	TSharedPtr<FLibrary,ESPMode::ThreadSafe> Library;
	TSharedPtr<FTeacherGeometry,ESPMode::ThreadSafe> Geometry;
	TArray<float> Field;
	int32 Extent=0, GroupBudget=512;
	float HorizontalLimit=4;
	FVector WorldOrigin=FVector::ZeroVector; // source (0,0,0) in UE cm
	FBox2D LandscapeXY{ForceInit}; // source x/z metres
	FTransform Box;
	FVector BoxExtent=FVector::ZeroVector;
	FIntPoint Owner;
	TArray<FPose> Neighbours;
	TQueue<FMLScatterPlacement> Published;
	TAtomic<bool> Cancelled{false}, Paused{false};
	TAtomic<int32> Regions{0}, Accepted{0};
	int32 CachedReselections=0, DecisionReadbacks=0; // worker-owned until Run completes
	FString Error; // read only after Run completes
	void Run();
	FString ProgressDescription() const { return FString::Printf(TEXT("teacher: %d regions, %d accepted"),Regions.Load(),Accepted.Load()); }
private:
	struct FSample { FVector4f Point; FVector3f Normal; };
	bool WaitForWork() const;
	bool SolveRegion(FIntPoint Start,int32 Side,TConstArrayView<FSample> Samples);
	bool Split(FIntPoint Start,int32 Side,TConstArrayView<FSample> Samples);
	FVector3f GroundNormal(FVector3f Point) const;
	bool Inside(const FVector3f& Point) const;
};
}
