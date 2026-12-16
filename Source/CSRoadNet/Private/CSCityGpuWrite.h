// What the city's GPU writers share (CSCityFacade.h, CSCityGround.h, CSCityGroundPropsWrite.h): the city's field as the passes read it,
// the numbers their passes have alike, a module's box turned as they turn its mesh, the instance buffers one owner writes, and a write on
// its way: its counts come back without waiting, then it writes that many, then it lands on the game thread. Nothing here waits for the
// render thread or the GPU (CSMeshWrite::LandMeshWrites does, for tests) but the helpers at the end, for tests and blocking entry points.
#pragma once

#include "CoreMinimal.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"

#include <atomic>

class AActor;
class FRDGBuilder;
class FRHICommandListImmediate;
class FRHIGPUBufferReadback;
class UCSGpuInstancedMeshComponent;
class UStaticMesh;
class USceneComponent;

namespace CSCity
{
// The facade's 37 module slots (with the pipes' 4) and 16 attachment meshes (CSCityFacade.h, CSCity::FacadeAllSlots).
inline constexpr int32 MaxGpuWriteSlots = 53;

// What the facade's and the ground props' writes (CSCityFacade.cpp, CSCityGroundPropsWrite.cpp) pass alike. A dispatch writes the rows
// of at most GpuWriteSlotsPerPass meshes: that many row UAVs, their ids and capacities a uint4 and a uint, as both shaders bind them
// (more would be more UAVs than a shader may have). The candidates are settled in GpuWriteResolveRounds rounds, each reading one state
// buffer and writing the other: random priorities settle nearly every candidate in a handful, the last drops what is left, and an even
// number leaves the states in the first buffer (each write asserts that where it reads them).
inline constexpr int32 GpuWriteSlotsPerPass = 5;
inline constexpr int32 GpuWriteResolveRounds = 8;

// A module's box turned by its quarter turns about Z, counter-clockwise from above (a turn takes (x, y) to (-y, x)): as the facade's, the
// ground's and the ground props' writes turn its mesh, the box their passes stretch and place it by.
inline FBox TurnedBox(const FBox& Box, int32 Turns)
{
	FBox Out(ForceInit);
	for (const FVector& Corner : { Box.Min, Box.Max, FVector(Box.Min.X, Box.Max.Y, Box.Min.Z), FVector(Box.Max.X, Box.Min.Y, Box.Max.Z) })
	{
		FVector P = Corner;
		for (int32 Turn = 0; Turn < (Turns & 3); Turn++) P = FVector(-P.Y, P.X, P.Z);
		Out += P;
	}
	return Out;
}

// The GPU copy of a field: only the render thread looks inside once it is uploaded. Its cells and building styles, which the passes
// read; its heights never go up (the ground takes its height from the terraces, and the heights only bias a fill of the height map).
class FFacadeFieldGpu
{
public:
	TRefCountPtr<FRDGPooledBuffer> Table;
	TRefCountPtr<FRDGPooledBuffer> Pages;
	// The building styles, laid out as the pages (none when no page has one).
	TRefCountPtr<FRDGPooledBuffer> Styles;
	FIntPoint FirstPage = FIntPoint::ZeroValue;
	FIntPoint TableSize = FIntPoint::ZeroValue;
};

// A field as a pass binds it (with none, one-element buffers that are never read).
struct FFieldBinding
{
	FRDGBufferSRVRef Table = nullptr;
	FRDGBufferSRVRef Pages = nullptr;
	FRDGBufferSRVRef Styles = nullptr;
	FIntVector4 Box = FIntVector4(0, 0, 0, 0);
	uint32 On = 0;
	uint32 StylesOn = 0;
};
FFieldBinding BindField(FRDGBuilder& GraphBuilder, const FFacadeFieldGpu* Field);

// The instance buffers of one owner's writes, slot by slot, which only the render thread touches.
class FFacadeGpu
{
public:
	// Rows for Capacity instances and, in the row past them, the count their component draws by (CountOffset; CityEditGpu item 14: a
	// counter buffer of its own took a 64 KiB page of the RDG pool for its 4 B).
	struct FSlot
	{
		TRefCountPtr<FRDGPooledBuffer> Rows;
		uint32 Capacity = 0;
	};
	// Render thread only.
	FSlot Slots[MaxGpuWriteSlots];
	// The last write asked for: an older one still on its way comes to nothing.
	std::atomic<uint32> Latest { 0 };
	// Game thread only: writes on their way.
	int32 InFlight = 0;
	// A write in banks (a facade write with style kits, CSCityFacade.h; a ground props write's sets, CSCityGroundPropsWrite.cpp): each
	// bank after the first writes into slots of its own, made on the game thread when the write starts; only the render thread looks
	// inside them. Latest and InFlight stay this one's.
	TArray<TSharedPtr<FFacadeGpu>> Banks;
};

// A slot's buffers grown to take Count modules (a quarter more, so that a building or two more does not grow them again) or, with
// none, let go. Render thread.
void GrowSlot(FFacadeGpu::FSlot& Slot, uint32 Count);

// Where the count of rows for Capacity instances is (FFacadeGpu::FSlot, FCSGpuInstanceSourceGPU::CounterOffset): the row past them, in
// bytes. The capacities leave that row inside the step they take, so a buffer a whole number of 64 KiB pages takes no other.
uint32 CountOffset(uint32 Capacity);
// Rows for Capacity instances and their count. Render thread.
TRefCountPtr<FRDGPooledBuffer> AllocateRows(uint32 Capacity);
// A counter for a write to append through, at 0: what it comes to goes into the rows' count by CopyCount (a typed UAV cannot start
// inside the rows). Graph.
FRDGBufferRef CreateCounter(FRDGBuilder& GraphBuilder, const TCHAR* Name);
// The count of Rows (for Capacity instances) set to Value, or copied from the uint at Index of From. Graph.
void SetCount(FRDGBuilder& GraphBuilder, FRDGBufferRef Rows, uint32 Capacity, uint32 Value);
void CopyCount(FRDGBuilder& GraphBuilder, FRDGBufferRef Rows, uint32 Capacity, FRDGBufferRef From, uint32 Index);

// One write on its way.
struct FGpuWrite
{
	virtual ~FGpuWrite() = default;
	// Render thread: the counts, if they are back, and on with the write. Sets State.
	virtual void Look(FRHICommandListImmediate& RHICmdList) = 0;
	// Game thread, once State is 1: the components take what landed.
	virtual void Land() = 0;

	TSharedPtr<FFacadeGpu> Gpu;
	uint32 Serial = 0;
	// 0: on its way, 1: landed, 2: superseded or could not be read.
	std::atomic<int32> State { 0 };
};
// Watched until it lands; counted by CSMeshWrite::MeshWritesInFlight, and CSMeshWrite::LandMeshWrites brings it on.
void AddGpuWrite(const TSharedRef<FGpuWrite>& Write);

// For tests and the blocking entry points, on the render thread (they flush the rendering commands after): a write whose count graph was
// just added, given to the GPU and waited for with each graph its Look adds (on once the counts are back, or counted again for want of
// room) until it lands or comes to nothing (State not 0), 1000 rounds at most; then the GPU waited for again, so that what it reads back
// is there.
void WaitUntilLanded(FRHICommandListImmediate& RHICmdList, FGpuWrite& Write);
// The same callers' readbacks, the GPU waited for: one waited for until it is ready, a second at most; with ReadBackWaited, then its first
// Bytes copied Into, only when they could be read: false with no readback, nothing to read or nothing locked.
void WaitForReadback(FRHIGPUBufferReadback& Readback);
bool ReadBackWaited(FRHIGPUBufferReadback* Readback, uint32 Bytes, void* Into);

// A slot's component after a write: made if it has modules and none yet, given the buffers that landed, or destroyed with none. Following its
// parent, with ParentAtWrite (where the parent was when the write was asked for): put where the write put it relative to the parent then, so that
// a write landing while the parent moves on (a building dragged) keeps its place by it; else at Origin.
void LandSlot(AActor& Owner, USceneComponent* Parent, const FString& Name, bool bFollowParent, const FVector& Origin, const FBox& Bounds, UStaticMesh* Mesh, uint32 Count, const FFacadeGpu::FSlot& Landed, TObjectPtr<UCSGpuInstancedMeshComponent>& Component,
	const FTransform* ParentAtWrite = nullptr);
}
