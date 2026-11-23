// The field's ground prop layers (ACSCityFieldActor, CSCityGroundProps.h) on the GPU (CityEditGpu G4; CSCityFieldGpu.h): a type, a density
// and a dirt a 4 m cell, floats (-1 unset), kept in a pool of 64 m pages of their own as the field's other layers are (FPropResident), which
// the brush and the box tools write (PropDabCS, CSCityFieldBrush.usf) and the CPU's copy (the field's PropPages) follows by readback, once a
// stroke. Two layers a slot, a float4 a cell (a structured buffer of float4s, so that a pass binds a layer as it bound the CPU's upload
// before): the cells (type, density, dirt, 0), and the weights a soft stroke has given the density and the dirt so far (0, density, dirt, 0;
// only a stroke's own slots hold them; a readback takes the cells only). The ground props' passes and the ground's fingerprints read a copy
// (CSCityGroundProps.usf's PropFieldCell): a page table laid out as the field's (the table's first page and size, each entry a page's slot
// + 1, 0 none) over the pool's cells as they are when it is made, 256 a slot row by row.
#pragma once

#include "CoreMinimal.h"
#include "CSCityFieldGpu.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"

class FRDGBuilder;
struct FCSCityPropPage;

namespace CSCity
{
// A copy (above): made on the game thread with its box, its buffers set on the render thread by its upload; only the render thread looks
// at them.
class FPropFieldGpu
{
public:
	TRefCountPtr<FRDGPooledBuffer> Table;
	// The pool's cells: a float4 a cell.
	TRefCountPtr<FRDGPooledBuffer> Cells;
	FIntPoint FirstPage = FIntPoint::ZeroValue;
	FIntPoint TableSize = FIntPoint::ZeroValue;
};

// The prop layers as a pass binds them (with none, one-element buffers that are never read: On 0).
struct FPropFieldBinding
{
	FRDGBufferSRVRef Table = nullptr;
	FRDGBufferSRVRef Cells = nullptr;
	// First page x, y; table size x, y.
	FIntVector4 Box = FIntVector4(0, 0, 0, 0);
	uint32 On = 0;
};
// Render thread, in the graph of the pass that reads it.
FPropFieldBinding BindPropField(FRDGBuilder& GraphBuilder, const FPropFieldGpu* Field);

// The prop layers on the GPU, on the game thread (above; as FFieldResident).
class FPropResident
{
public:
	FPropResident();
	FPagePool Pool;
	// The CPU copy of a page changed (a load, an undo, a clear; or the page went), or of every page: written again from it (or its entry
	// dropped) at the next copy, or before the next stroke builds on it (Sync).
	void Touch(const FIntPoint& Page) { Dirty.Add(Page); }
	void TouchAll() { bAll = true; }
	bool HasCpuChanges() const { return bAll || Dirty.Num() > 0; }
	void Republish() { bPublish = true; }
	// What changed on the CPU written into the pool (Pages: the CPU's copy, which must have caught up with the GPU), without a copy.
	void Sync(const TMap<FIntPoint, FCSCityPropPage>& Pages);
	// The copy of the pages as they are: the last one while a stroke is on or nothing changed. Null with no page.
	TSharedPtr<FPropFieldGpu> Update(const TMap<FIntPoint, FCSCityPropPage>& Pages);
	// What the last copy made took, for tests (as FFieldResident's).
	int32 LastWritten = 0;
	bool bLastNewPool = false;
	int32 Capacity = 0;

private:
	TSharedPtr<FPropFieldGpu> Latest;
	TSet<FIntPoint> Dirty;
	bool bAll = true;
	bool bPublish = false;
};

// A cell of a page there is none of: -1, unset, in each of the three.
inline constexpr float PropUnset = -1.0f;

// Tests: a copy read back (it waits for the GPU), each page's cells by page, a float4 a cell (type, density, dirt, 0), row by row.
TMap<FIntPoint, TArray<FVector4f>> ReadPropFieldForTest(const TSharedPtr<FPropFieldGpu>& Field);
}
