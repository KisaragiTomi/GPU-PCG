// CityEditGpu wave 12 N7 (2026-12-10): which of a far page's triangles any far view sees, so that its bake describes and builds those alone
// (CSCityFarBake.h). The plugin's HLOD cull (UCSMeshVisibilityOps::CullHiddenTriangles, CSMeshVisibilityCull.h) done the far view's way:
//  - the triangles are the page's rows times their modules' (FFarBakeFamily), never a mesh of them all: a GPU thread a (row, triangle) of a
//    family, the row's transform applied as it goes (a page's 3 M triangles laid out whole would be ~100 MB on the GPU, made and freed again);
//  - views orthographic only (a far page is seen from far), over a band of elevations, each of the page's sphere;
//  - nothing waits: the layout on a worker, the views' passes a step a tick (FFarCullSettings::TrianglesPerTick, 64 passes at most), one
//    page's a tick (the far view gives the step to the bake it would describe first, FFarBake::WantsCullStep), the bits copied back as they
//    land (the HLOD cull reads its flags back at once and draws every view in one go: seconds of a frame on a page);
//  - its neighbour rule (CullOptions.bKeepNeighbors) applied on the worker that describes the page (FFarBakeKeep::bNeighbors), within a
//    row's module.
// The HLOD scheme's other steps do not apply: a Nanite cut (CSNaniteCut.h) of a module of at most 120 triangles is its root cluster, the
// module itself; its texture bake (CSNaniteCutBake.h, MaterialBaking) a far view does not take (2026-12-03: none on the game thread).
#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR
#include "CSCityFarBake.h"
#include "RenderGraphResources.h"

class FRHICommandListImmediate;
class FRHIGPUBufferReadback;

namespace CSCity
{
// A page as the cull's passes read it (FarCullLayout).
struct FFarCullInput
{
	// The families' module vertices (xyz) and triangles (into them), family after family.
	TArray<float> Positions;
	TArray<uint32> Indices;
	// Three a row (every landed row, family after family): its module's space to the page's about the page's middle, an output axis each
	// (x = dot(T0, (P, 1)) and so on); a hidden row's all zero.
	TArray<FVector4f> Transforms;
	// Three a view: (page about its middle, 1) to x, y in [-1, 1] and a depth in [0, 1] that grows away from the view.
	TArray<FVector4f> Views;
	struct FFamily
	{
		uint32 FirstRow = 0;
		uint32 NumRows = 0;
		uint32 FirstIndex = 0;
		uint32 NumTriangles = 0;
		uint32 KeepBase = 0;
	};
	TArray<FFamily> Families;
	// Each family's first bit (FFarBakeKeep::Base), the bits in all.
	TArray<int64> KeepBase;
	uint32 NumBits = 0;
	int32 Resolution = 0;
	int32 NumViews = 0;
	// The page's middle (its space) and the radius of a sphere about it holding every live row's module box.
	FVector3f Center = FVector3f::ZeroVector;
	float Radius = 0.0f;
};

// Families laid out for the cull (any thread; only read). False with no live row (or more than 2^31 triangles in all): OutWhy says.
bool FarCullLayout(const TArray<FFarBakeFamily>& Families, const FFarCullSettings& Settings, FFarCullInput& Out, FString& OutWhy);

// The cull of one page on the GPU, stepped from the render thread (FFarBake: a step a tick); deleted there.
class FFarCullGpu
{
public:
	FFarCullGpu() = default;
	~FFarCullGpu();
	FFarCullGpu(const FFarCullGpu&) = delete;
	FFarCullGpu& operator=(const FFarCullGpu&) = delete;

	// Render thread: the next of Input's views' passes, until Budget rows' triangles are drawn (a family's pass at least); the first step
	// lays Input on the GPU, once the shader's pipeline is compiled (steps before then do nothing). Once every view is drawn the bits' copy
	// back is queued, and further steps do nothing.
	void Step(FRHICommandListImmediate& RHICmdList, const FFarCullInput& Input, int64 Budget);
	// Render thread: true once the copy has landed: OutBits Input's NumBits (bOutOk), or nothing (it could not be read).
	bool Poll(const FFarCullInput& Input, TArray<uint32>& OutBits, bool& bOutOk);
	// The views drawn whole so far.
	int32 ViewsDrawn() const { return View; }
	// Input is on the GPU (the pipeline was compiled).
	bool HasBegun() const { return bBegun; }

private:
	TRefCountPtr<FRDGPooledBuffer> Positions;
	TRefCountPtr<FRDGPooledBuffer> Indices;
	TRefCountPtr<FRDGPooledBuffer> Transforms;
	TRefCountPtr<FRDGPooledBuffer> Views;
	TRefCountPtr<FRDGPooledBuffer> Depth;
	TRefCountPtr<FRDGPooledBuffer> Keep;
	FRHIGPUBufferReadback* Readback = nullptr;
	// Where the passes are: the view, its pass (0 depth, 1 mark), the family.
	int32 View = 0;
	int32 Mode = 0;
	int32 Family = 0;
	bool bBegun = false;
};

// Tests (game thread): Families culled start to end, waiting on the render thread and the GPU. False with nothing culled (OutWhy says).
bool FarCullForTest(const TArray<FFarBakeFamily>& Families, const FFarCullSettings& Settings, FFarBakeKeep& OutKeep, FString& OutWhy);
}
#endif
