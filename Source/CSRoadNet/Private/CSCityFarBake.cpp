#include "CSCityFarBake.h"

#if WITH_EDITOR
#include "CSCityFacade.h"
#include "CSCityFarCull.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSMeshBake.h"
#include "Engine/StaticMesh.h"
#include "MeshDescription.h"
#include "PhysicsEngine/BodySetup.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "ProfilingDebugging/ResourceSize.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "Rendering/NaniteResources.h"
#include "RenderingThread.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshResources.h"
#include "UObject/Package.h"

#include <atomic>

namespace CSCity
{
namespace
{
constexpr int32 FarBakeRowFloat4s = CS_GPU_INSTANCED_ROW_FLOAT4S;

// PackSnorm8888's inverse (Shaders/Private/CSPackedVertex.ush; the CPU twin in ComputeShaderGenerator's
// CSPackedVertex.h is private to that module): x in the low byte.
FVector4f FarBake_Unpack(uint32 Packed)
{
	auto Component = [](uint32 Byte) { return FMath::Clamp(float(int8(Byte & 0xffu)) / 127.0f, -1.0f, 1.0f); };
	return FVector4f(Component(Packed), Component(Packed >> 8), Component(Packed >> 16), Component(Packed >> 24));
}

// ToPackedARGB's inverse.
FColor FarBake_Color(uint32 Packed)
{
	return FColor(uint8((Packed >> 16) & 0xffu), uint8((Packed >> 8) & 0xffu), uint8(Packed & 0xffu), uint8((Packed >> 24) & 0xffu));
}

// The slot names CSMeshBake::NewNaniteMesh gives its materials: a polygon group named so lands on that slot.
FName FarBake_Slot(int32 Slot)
{
	return FName(*FString::Printf(TEXT("Slot_%d"), Slot));
}

double FarBake_Ms(double Since)
{
	return (FPlatformTime::Seconds() - Since) * 1000.0;
}

// N7: which of a row's triangles a description keeps (Kept: 1 seen, 2 beside one seen, 0 not), from Keep's bits at RowBit on; how many.
// Marks: scratch, a module vertex each.
int32 FarBake_KeptOfRow(const FFarBakeKeep& Keep, int64 RowBit, const TArray<uint32>& Indices, int32 NumVerts, TArray<uint8>& Marks, TArray<uint8>& Kept)
{
	const int32 NumTriangles = Indices.Num() / 3;
	Kept.SetNumUninitialized(NumTriangles);
	int32 Count = 0;
	for (int32 Triangle = 0; Triangle < NumTriangles; Triangle++)
	{
		Kept[Triangle] = Keep.Seen(RowBit + Triangle) ? 1 : 0;
		Count += Kept[Triangle];
	}
	if (!Keep.bNeighbors || Count == 0 || Count == NumTriangles) return Count;
	if (Marks.Num() < NumVerts) Marks.SetNumUninitialized(NumVerts);
	FMemory::Memzero(Marks.GetData(), NumVerts);
	for (int32 Triangle = 0; Triangle < NumTriangles; Triangle++)
	{
		if (!Kept[Triangle]) continue;
		for (int32 Corner = 0; Corner < 3; Corner++) if (Indices[Triangle * 3 + Corner] < uint32(NumVerts)) Marks[Indices[Triangle * 3 + Corner]] = 1;
	}
	for (int32 Triangle = 0; Triangle < NumTriangles; Triangle++)
	{
		if (Kept[Triangle]) continue;
		bool bBeside = false;
		for (int32 Corner = 0; Corner < 3 && !bBeside; Corner++) bBeside = Indices[Triangle * 3 + Corner] < uint32(NumVerts) && Marks[Indices[Triangle * 3 + Corner]] != 0;
		if (!bBeside) continue;
		Kept[Triangle] = 2;
		Count++;
	}
	return Count;
}
}

int32 FFarBakeKeep::SeenOfRow(int32 Family, int32 Row, int32 NumTriangles) const
{
	if (!IsSet() || !Base.IsValidIndex(Family)) return NumTriangles;
	const int64 First = Base[Family] + int64(Row) * NumTriangles;
	int32 Count = 0;
	for (int32 Triangle = 0; Triangle < NumTriangles; Triangle++) Count += Seen(First + Triangle) ? 1 : 0;
	return Count;
}

int64 FFarBakeKeep::SeenTotal() const
{
	int64 Count = 0;
	for (const uint32 Word : Bits) Count += FMath::CountBits(Word);
	return Count;
}

// What a bake's render commands and workers share with the game thread.
struct FFarBakeShared
{
	// A family's rows and their count on the GPU (in Families' order), and their copies on the way back.
	struct FCopy
	{
		TRefCountPtr<FRDGPooledBuffer> Rows;
		TRefCountPtr<FRDGPooledBuffer> Counter;
		// Where in Counter the count is (FCSGpuInstanceSourceGPU::CounterOffset: a city write's is in its rows, past the capacity).
		uint32 CounterOffset = 0;
		uint32 RowBytes = 0;
		FRHIGPUBufferReadback* RowsReadback = nullptr;
		FRHIGPUBufferReadback* CounterReadback = nullptr;
	};
	TArray<FFarBakeFamily> Families;
	TArray<FCopy> Copies;
	// 0: copying, 1: on the CPU, 2: a copy could not be read.
	std::atomic<int32> Copied { 0 };
	// A part of a split bake (FFarBake::Split): the whole's, whose families (only read, by every part) it describes the cell of; let go once
	// described.
	TSharedPtr<const FFarBakeShared, ESPMode::ThreadSafe> From;
	FFarBakeCell Cell;
	// The describing worker's.
	bool bDescribed = false;
	bool bTooBig = false;
	FString Why;
	FFarBakeCounts Counts;
	int64 BulkBytes = 0;
	double ExpandMs = 0.0;
	double CommitMs = 0.0;
	double DropMs = 0.0;
	// The releasing worker's.
	double ReleaseMs = 0.0;
	// N7, the cull: laid out by a worker (CullInput, bCullLaidOut; CullWhy why not), stepped on the render thread (CullGpu, which frees
	// CullInput once done), what it saw (Keep, the whole's: its parts read it through From). Culled: 0 on its way, 1 Keep set, 2 failed.
	TUniquePtr<FFarCullInput> CullInput;
	bool bCullLaidOut = false;
	FString CullWhy;
	double CullLayoutMs = 0.0;
	FFarCullGpu* CullGpu = nullptr;
	std::atomic<int32> Culled { 0 };
	// The views drawn (the render thread's count, a step behind at most), of CullNumViews (the layout's).
	std::atomic<int32> CullViews { 0 };
	int32 CullNumViews = 0;
	FFarBakeKeep Keep;

	~FFarBakeShared()
	{
		// A cull still on the GPU (the bake went first): its buffers and copy let go on the render thread.
		if (CullGpu)
		{
			FFarCullGpu* Gpu = CullGpu;
			CullGpu = nullptr;
			ENQUEUE_RENDER_COMMAND(CSCityFarCullRelease)([Gpu](FRHICommandListImmediate&) { delete Gpu; });
		}
		// Copies still out only when the bake went before they landed (Poll lets them go once they have): from the game thread or the render
		// thread, which run nothing else of the bake then.
		TArray<FRHIGPUBufferReadback*> Readbacks;
		for (FCopy& Copy : Copies)
		{
			if (Copy.RowsReadback) Readbacks.Add(Copy.RowsReadback);
			if (Copy.CounterReadback) Readbacks.Add(Copy.CounterReadback);
		}
		if (Readbacks.Num() == 0) return;
		// On the render thread, after any command that still reads them.
		ENQUEUE_RENDER_COMMAND(CSCityFarBakeRelease)([Readbacks](FRHICommandListImmediate&) { for (FRHIGPUBufferReadback* Readback : Readbacks) delete Readback; });
	}

	// Render thread: every family's rows and counter copied back, after whatever writes of them are queued before.
	void EnqueueCopies(FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCity.FarBakeReadback"));
		for (FCopy& Copy : Copies)
		{
			const FRDGBufferRef Rows = GraphBuilder.RegisterExternalBuffer(Copy.Rows);
			const FRDGBufferRef Counter = GraphBuilder.RegisterExternalBuffer(Copy.Counter);
			Copy.RowsReadback = new FRHIGPUBufferReadback(TEXT("CSCity.FarBakeRows"));
			Copy.CounterReadback = new FRHIGPUBufferReadback(TEXT("CSCity.FarBakeCounter"));
			AddEnqueueCopyPass(GraphBuilder, Copy.RowsReadback, Rows, Copy.RowBytes);
			// The readback copies from a buffer's start: a count further in is copied out first.
			FRDGBufferRef Count = Counter;
			if (Copy.CounterOffset > 0)
			{
				FRDGBufferDesc CountDesc = FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1);
				CountDesc.Usage |= EBufferUsageFlags::SourceCopy;
				Count = GraphBuilder.CreateBuffer(CountDesc, TEXT("CSCity.FarBakeCount"));
				AddCopyBufferPass(GraphBuilder, Count, 0, Counter, Copy.CounterOffset, sizeof(uint32));
			}
			AddEnqueueCopyPass(GraphBuilder, Copy.CounterReadback, Count, sizeof(uint32));
			// The instanced components' passes only read them, and leave their state to whoever wrote them (CSCityFacade.cpp): left as found.
			GraphBuilder.SetBufferAccessFinal(Rows, ERHIAccess::SRVMask);
			GraphBuilder.SetBufferAccessFinal(Counter, ERHIAccess::SRVMask);
		}
		GraphBuilder.Execute();
	}

	// Render thread: the copies taken once all have landed (nothing waits on the GPU), then let go with the buffers they were made of.
	void Poll()
	{
		if (Copied.load(std::memory_order_relaxed) != 0) return;
		for (const FCopy& Copy : Copies) if (!Copy.RowsReadback || !Copy.RowsReadback->IsReady() || !Copy.CounterReadback || !Copy.CounterReadback->IsReady()) return;
		int32 Result = 1;
		for (int32 Index = 0; Index < Copies.Num() && Result == 1; Index++)
		{
			FCopy& Copy = Copies[Index];
			const uint32* Count = static_cast<const uint32*>(Copy.CounterReadback->Lock(sizeof(uint32)));
			if (!Count)
			{
				Result = 2;
				break;
			}
			const uint32 NumRows = *Count;
			Copy.CounterReadback->Unlock();
			const void* Raw = Copy.RowsReadback->Lock(Copy.RowBytes);
			if (!Raw)
			{
				Result = 2;
				break;
			}
			// The live rows only: a capacity holds more than its count.
			const uint64 Float4s = FMath::Min(uint64(NumRows) * FarBakeRowFloat4s, uint64(Copy.RowBytes / sizeof(FVector4f)));
			TArray<FVector4f>& Rows = Families[Index].Rows;
			Rows.SetNumUninitialized(int32(Float4s));
			FMemory::Memcpy(Rows.GetData(), Raw, Float4s * sizeof(FVector4f));
			Copy.RowsReadback->Unlock();
		}
		for (FCopy& Copy : Copies)
		{
			delete Copy.RowsReadback;
			delete Copy.CounterReadback;
			Copy.RowsReadback = nullptr;
			Copy.CounterReadback = nullptr;
			Copy.Rows.SafeRelease();
			Copy.Counter.SafeRelease();
		}
		Copied.store(Result, std::memory_order_release);
	}

	// Render thread, a tick while it culls: the next views' passes, or the bits once they have landed (then the GPU's share let go).
	void StepCull(FRHICommandListImmediate& RHICmdList, int64 Budget)
	{
		if (Culled.load(std::memory_order_relaxed) != 0 || !CullInput) return;
		if (!CullGpu) CullGpu = new FFarCullGpu();
		TArray<uint32> Bits;
		bool bOk = false;
		if (!CullGpu->Poll(*CullInput, Bits, bOk))
		{
			CullGpu->Step(RHICmdList, *CullInput, Budget);
			CullViews.store(CullGpu->ViewsDrawn(), std::memory_order_relaxed);
			return;
		}
		if (bOk)
		{
			Keep.Bits = MoveTemp(Bits);
			Keep.Base = CullInput->KeepBase;
		}
		delete CullGpu;
		CullGpu = nullptr;
		CullInput.Reset();
		Culled.store(bOk ? 1 : 2, std::memory_order_release);
	}

	// Worker: the description made and committed to the mesh's LOD0, then dropped (the build reads it back from the bulk data).
	void Describe(UStaticMesh& Mesh, bool bStable, int64 MaxTriangles, int32 NumSlots)
	{
		FMeshDescription Description;
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarBake_Describe);
			const double Start = FPlatformTime::Seconds();
			// N7: what the cull kept, the whole's for a part.
			const FFarBakeKeep& Seen = From.IsValid() ? From->Keep : Keep;
			bDescribed = DescribeFarBake(From.IsValid() ? From->Families : Families, NumSlots, bStable, MaxTriangles, Description, Counts, Why, bTooBig, Cell.Cells > 0 ? &Cell : nullptr,
				Seen.IsSet() ? &Seen : nullptr);
			// The modules and rows are in the description now (or of no use): freed here rather than with the bake (a part's: with the last part
			// to let the whole's go).
			Families.Empty();
			Keep = FFarBakeKeep();
			From.Reset();
			ExpandMs = FarBake_Ms(Start);
		}
		if (!bDescribed) return;
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarBake_Commit);
			const double Start = FPlatformTime::Seconds();
			Mesh.CreateMeshDescription(0, MoveTemp(Description));
			UStaticMesh::FCommitMeshDescriptionParams Params;
			Params.bMarkPackageDirty = false;
			Params.bUseHashAsGuid = bStable;
			Mesh.CommitMeshDescription(0, Params);
			CommitMs = FarBake_Ms(Start);
		}
		if (FMeshDescriptionBulkData* Bulk = Mesh.GetSourceModel(0).GetMeshDescriptionBulkData()) BulkBytes = Bulk->GetBulkDataSize();
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarBake_Drop);
		const double Start = FPlatformTime::Seconds();
		Mesh.ClearMeshDescriptions();
		DropMs = FarBake_Ms(Start);
	}
};

namespace
{
// Whatever of a bake's copies has landed, taken on the render thread (a function of its own: the macro is two statements).
void FarBake_EnqueuePoll(const TSharedPtr<FFarBakeShared, ESPMode::ThreadSafe>& Shared)
{
	ENQUEUE_RENDER_COMMAND(CSCityFarBakePoll)([Shared](FRHICommandListImmediate&) { Shared->Poll(); });
}

// A far mesh to be described and built: transient, Nanite as the road tiles' bakes (CSMeshBake::NewNaniteMesh: a slot a material, Slot_<n>);
// named for the log's "Built static mesh" lines (a build the DDC did not have), behind the bakes' prefix (CSMeshBake::MeshName: no distance
// field or Lumen cards made; Lumen does not reach it), no collision cooked, no navigation data.
UStaticMesh* FarBake_NewMesh(const TArray<UMaterialInterface*>& Materials, const FString& Name)
{
	UStaticMesh* Made = CSMeshBake::NewNaniteMesh(GetTransientPackage(), Materials);
	// The name kept whole (no number): FName reads a trailing "_<digits>" (the page's y) as its number, which MakeUniqueObjectName replaces.
	Made->Rename(*MakeUniqueObjectName(GetTransientPackage(), UStaticMesh::StaticClass(), FName(*CSMeshBake::MeshName(Name), NAME_NO_NUMBER_INTERNAL)).ToString(), nullptr, REN_DontCreateRedirectors | REN_NonTransactional | REN_DoNotDirty);
	Made->GetSourceModel(0).BuildSettings.MaxLumenMeshCards = 0;
	Made->CreateBodySetup();
	if (UBodySetup* Body = Made->GetBodySetup()) Body->bNeverNeedsCookedCollisionData = true;
	Made->MarkAsNotHavingNavigationData();
	return Made;
}
}

FIntPoint FarBakeCellOf(const FFarBakeFamily& Family, int32 Row, int32 Cells, double CellCm)
{
	const FVector4f& Origin = Family.Rows[Row * FarBakeRowFloat4s + 3];
	const FVector3f At = Family.ToPage.TransformPosition(FVector3f(Origin.X, Origin.Y, Origin.Z));
	// From the page's least corner: its origin is its middle.
	auto Index = [Cells, CellCm](float Value) { return FMath::Clamp(FMath::FloorToInt32(double(Value) / CellCm + double(Cells) * 0.5), 0, Cells - 1); };
	return FIntPoint(Index(At.X), Index(At.Y));
}

FMeshNaniteSettings FarBakeNaniteSettings(const FMeshNaniteSettings& From, const FFarBakeSettings& Settings, int64 Triangles)
{
	FMeshNaniteSettings Out = From;
	Out.TrimRelativeError = FMath::Max(Settings.Trim, 0.0f);
	if (Settings.FallbackTriangles < 0) return Out;
	// A share of the triangles, whatever error that comes to (NaniteBuilder.cpp, BuildCoarseRepresentation: at least 64 kept); the relative error
	// unused then (Nanite::CorrectFallbackSettings zeroes it too), set so that the settings say what is built. The builder takes the share of
	// the triangles it kept: with a trim that is fewer than the cap.
	Out.FallbackTarget = ENaniteFallbackTarget::PercentTriangles;
	Out.FallbackPercentTriangles = Triangles > 0 ? float(FMath::Clamp(double(Settings.FallbackTriangles) / double(Triangles), 0.0, 1.0)) : 1.0f;
	Out.FallbackRelativeError = 0.0f;
	return Out;
}

bool DescribeFarBake(const TArray<FFarBakeFamily>& Families, int32 NumSlots, bool bStable, int64 MaxTriangles, FMeshDescription& Out, FFarBakeCounts& OutCounts,
	FString& OutWhy, bool& bOutTooBig, const FFarBakeCell* Cell, const FFarBakeKeep* Keep)
{
	OutCounts = FFarBakeCounts();
	bOutTooBig = false;
	const bool bCell = Cell && Cell->Cells > 0 && Cell->CellCm > 0.0;
	// N7: a family the cull laid out (its bits from its base on) keeps what it saw; one it did not (none, or more families than it had), all.
	auto KeepOf = [Keep](int32 Family) { return Keep && Keep->IsSet() && Keep->Base.IsValidIndex(Family) ? Keep : nullptr; };
	TArray<uint8> Marks;
	TArray<uint8> Kept;
	TArray<uint8> Used;
	// The module vertices a row's kept triangles use (Used), and how many.
	auto UsedOf = [&Kept, &Used](const TArray<uint32>& Indices, int32 NumVerts)
	{
		Used.SetNumZeroed(NumVerts);
		FMemory::Memzero(Used.GetData(), NumVerts);
		int32 Count = 0;
		for (int32 Triangle = 0; Triangle < Kept.Num(); Triangle++)
		{
			if (!Kept[Triangle]) continue;
			for (int32 Corner = 0; Corner < 3; Corner++)
			{
				const uint32 Vertex = Indices[Triangle * 3 + Corner];
				if (Vertex >= uint32(NumVerts) || Used[Vertex]) continue;
				Used[Vertex] = 1;
				Count++;
			}
		}
		return Count;
	};
	// The rows drawn: not hidden ([3].w below 0, the components' contract); with a cell, only the rows in it.
	TArray<TArray<int32>> Live;
	Live.SetNum(Families.Num());
	int32 NumChannels = 1;
	bool bColored = false;
	for (int32 Index = 0; Index < Families.Num(); Index++)
	{
		const FFarBakeFamily& Family = Families[Index];
		const FVector4f* Rows = Family.Rows.GetData();
		const int32 NumRows = Family.Rows.Num() / FarBakeRowFloat4s;
		TArray<int32>& Drawn = Live[Index];
		Drawn.Reserve(NumRows);
		for (int32 Row = 0; Row < NumRows; Row++)
		{
			if (bCell && FarBakeCellOf(Family, Row, Cell->Cells, Cell->CellCm) != Cell->Cell) continue;
			if (Rows[Row * FarBakeRowFloat4s + 3].W < 0.0f)
			{
				OutCounts.Hidden++;
				continue;
			}
			Drawn.Add(Row);
		}
		// Bytewise, a total order: the same rows in whatever order the GPU wrote them make the same description.
		if (bStable) Drawn.Sort([Rows](int32 A, int32 B) { return FMemory::Memcmp(Rows + A * FarBakeRowFloat4s, Rows + B * FarBakeRowFloat4s, FarBakeRowFloat4s * sizeof(FVector4f)) < 0; });
		OutCounts.Instances += Drawn.Num();
		if (const FFarBakeKeep* Seen = KeepOf(Index))
		{
			const int32 NumTriangles = Family.Indices.Num() / 3;
			for (const int32 Row : Drawn)
			{
				const int32 Count = FarBake_KeptOfRow(*Seen, Seen->Base[Index] + int64(Row) * NumTriangles, Family.Indices, Family.Positions.Num(), Marks, Kept);
				OutCounts.Triangles += Count;
				OutCounts.Culled += NumTriangles - Count;
				if (Count == 0) OutCounts.CulledInstances++;
				else OutCounts.Vertices += UsedOf(Family.Indices, Family.Positions.Num());
			}
		}
		else
		{
			OutCounts.Vertices += int64(Drawn.Num()) * Family.Positions.Num();
			OutCounts.Triangles += int64(Drawn.Num()) * (Family.Indices.Num() / 3);
		}
		NumChannels = FMath::Max(NumChannels, Family.NumTexCoordSets);
		bColored = bColored || Family.Colors.Num() > 0;
	}
	NumChannels = FMath::Min(NumChannels, int32(MAX_MESH_TEXTURE_COORDS_MD));
	if (OutCounts.Triangles == 0)
	{
		OutWhy = OutCounts.Culled > 0 ? TEXT("no triangle seen") : TEXT("no live instance");
		return false;
	}
	if (OutCounts.Triangles > MaxTriangles || OutCounts.Vertices > int64(MAX_int32 / 2))
	{
		bOutTooBig = true;
		OutWhy = FString::Printf(TEXT("%lld triangles, more than %lld"), OutCounts.Triangles, MaxTriangles);
		return false;
	}

	FStaticMeshAttributes Attributes(Out);
	Attributes.Register();
	TVertexAttributesRef<FVector3f> VertexPositions = Attributes.GetVertexPositions();
	TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
	TVertexInstanceAttributesRef<FVector3f> TangentXs = Attributes.GetVertexInstanceTangents();
	TVertexInstanceAttributesRef<float> Signs = Attributes.GetVertexInstanceBinormalSigns();
	TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
	TVertexInstanceAttributesRef<FVector4f> VertexColors = Attributes.GetVertexInstanceColors();
	UVs.SetNumChannels(NumChannels);
	TArray<FPolygonGroupID> Groups;
	for (int32 Slot = 0; Slot < FMath::Max(NumSlots, 1); Slot++)
	{
		Groups.Add(Out.CreatePolygonGroup());
		Attributes.GetPolygonGroupMaterialSlotNames()[Groups.Last()] = FarBake_Slot(Slot);
	}
	Out.ReserveNewVertices(int32(OutCounts.Vertices));
	Out.ReserveNewVertexInstances(int32(OutCounts.Vertices));
	Out.ReserveNewTriangles(int32(OutCounts.Triangles));
	TArray<FVertexInstanceID> Corners;
	for (int32 Index = 0; Index < Families.Num(); Index++)
	{
		const FFarBakeFamily& Family = Families[Index];
		const int32 NumVerts = Family.Positions.Num();
		const int32 Sets = FMath::Max(Family.NumTexCoordSets, 1);
		if (Family.TangentBasis.Num() < NumVerts * 2 || Family.TexCoords.Num() < NumVerts * Sets || Family.TriangleSlots.Num() < Family.Indices.Num() / 3) continue;
		Corners.SetNumUninitialized(NumVerts);
		const FFarBakeKeep* Seen = KeepOf(Index);
		for (const int32 Row : Live[Index])
		{
			// N7: only the triangles kept, and the vertices they use.
			if (Seen)
			{
				if (FarBake_KeptOfRow(*Seen, Seen->Base[Index] + int64(Row) * (Family.Indices.Num() / 3), Family.Indices, NumVerts, Marks, Kept) == 0) continue;
				UsedOf(Family.Indices, NumVerts);
			}
			const FVector4f* R = Family.Rows.GetData() + Row * FarBakeRowFloat4s;
			// Row vectors, as LocalVertexFactory.ush's GetInstanceTransform: P' = P.x * R0 + P.y * R1 + P.z * R2 + origin; then the family's
			// component space into the page's.
			const FMatrix44f InstanceToComponent(FPlane4f(R[0].X, R[0].Y, R[0].Z, 0.0f), FPlane4f(R[1].X, R[1].Y, R[1].Z, 0.0f), FPlane4f(R[2].X, R[2].Y, R[2].Z, 0.0f),
				FPlane4f(R[3].X, R[3].Y, R[3].Z, 1.0f));
			const FMatrix44f ToPage = InstanceToComponent * Family.ToPage;
			// Normals by the inverse transpose (the modules are scaled unevenly); a mirrored instance turns its triangles and its tangent frame's
			// handedness over, so that they still face out.
			const FMatrix44f NormalToPage = ToPage.Inverse().GetTransposed();
			const bool bMirrored = ToPage.Determinant() < 0.0f;
			for (int32 V = 0; V < NumVerts; V++)
			{
				if (Seen && !Used[V])
				{
					Corners[V] = FVertexInstanceID();
					continue;
				}
				const FVertexID Vertex = Out.CreateVertex();
				VertexPositions[Vertex] = FVector3f(ToPage.TransformPosition(Family.Positions[V]));
				const FVertexInstanceID Corner = Out.CreateVertexInstance(Vertex);
				const FVector4f TangentX = FarBake_Unpack(Family.TangentBasis[V * 2 + 0]);
				const FVector4f TangentZ = FarBake_Unpack(Family.TangentBasis[V * 2 + 1]);
				TangentXs[Corner] = FVector3f(ToPage.TransformVector(FVector3f(TangentX))).GetSafeNormal();
				Normals[Corner] = FVector3f(NormalToPage.TransformVector(FVector3f(TangentZ))).GetSafeNormal();
				Signs[Corner] = (TangentZ.W < 0.0f) != bMirrored ? -1.0f : 1.0f;
				for (int32 Set = 0; Set < NumChannels; Set++) UVs.Set(Corner, Set, Set < Family.NumTexCoordSets ? Family.TexCoords[V * Sets + Set] : FVector2f::ZeroVector);
				// The static mesh build turns the description's linear colour into sRGB bytes: given what the asset's bytes decode to, it gives them
				// back as they were (CSMeshBake.cpp).
				if (bColored) VertexColors[Corner] = Family.Colors.IsValidIndex(V) ? FVector4f(FLinearColor(FarBake_Color(Family.Colors[V]))) : FVector4f(1.0f, 1.0f, 1.0f, 1.0f);
				Corners[V] = Corner;
			}
			const int32 NumTriangles = Family.Indices.Num() / 3;
			for (int32 Triangle = 0; Triangle < NumTriangles; Triangle++)
			{
				if (Seen && !Kept[Triangle]) continue;
				const uint32 A = Family.Indices[Triangle * 3 + 0];
				const uint32 B = Family.Indices[Triangle * 3 + (bMirrored ? 2 : 1)];
				const uint32 D = Family.Indices[Triangle * 3 + (bMirrored ? 1 : 2)];
				if (A >= uint32(NumVerts) || B >= uint32(NumVerts) || D >= uint32(NumVerts) || A == B || B == D || A == D) continue;
				const FVertexInstanceID Triangle3[3] = { Corners[A], Corners[B], Corners[D] };
				Out.CreateTriangle(Groups[FMath::Clamp(Family.TriangleSlots[Triangle], 0, Groups.Num() - 1)], Triangle3);
			}
		}
	}
	if (Out.Triangles().Num() > 0) return true;
	OutWhy = TEXT("no triangle left");
	return false;
}

FFarBake::FFarBake() = default;

FFarBake::~FFarBake()
{
	if (CullTask.IsValid()) CullTask.Wait();
	if (DescribeTask.IsValid()) DescribeTask.Wait();
	if (ReleaseTask.IsValid()) ReleaseTask.Wait();
}

const TCHAR* FFarBake::StageName(EStage Stage)
{
	switch (Stage)
	{
	case EStage::Copying: return TEXT("copying");
	case EStage::Culling: return TEXT("culling");
	case EStage::Landed: return TEXT("landed");
	case EStage::Describing: return TEXT("describing");
	case EStage::Compiling: return TEXT("compiling");
	case EStage::Built: return TEXT("built");
	case EStage::Releasing: return TEXT("releasing");
	case EStage::Done: return TEXT("done");
	case EStage::Failed: return TEXT("failed");
	case EStage::Skipped: return TEXT("skipped");
	default: return TEXT("?");
	}
}

bool FFarBake::Start(const FFacadePage& Page, const FFarBakeSettings& InSettings, const FString& Name)
{
	check(IsInGameThread());
	check(!CullTask.IsValid() && !DescribeTask.IsValid() && !ReleaseTask.IsValid());
	Settings = InSettings;
	Shared = MakeShared<FFarBakeShared, ESPMode::ThreadSafe>();
	Stats = FFarBakeStats();
	Stats.StartSec = FPlatformTime::Seconds();
	Why.Reset();
	bVoided = false;
	bEmpty = false;
	Cell = FFarBakeCell();
	FailAfterRelease.Reset();
	Space = FTransform::Identity;
	Owner.Reset();
	PageComponents.Reset();
	TArray<UMaterialInterface*> Materials;
	Gather(Page, Materials);
	if (Shared->Families.Num() == 0)
	{
		bEmpty = true;
		End(EStage::Skipped, TEXT("no family with a module and GPU rows"));
		return false;
	}
	Mesh.Reset(FarBake_NewMesh(Materials, Name));
	Current = EStage::Copying;
	// After the writes already queued: the rows as drawn.
	ENQUEUE_RENDER_COMMAND(CSCityFarBakeCopy)([Shared = Shared](FRHICommandListImmediate& RHICmdList) { Shared->EnqueueCopies(RHICmdList); });
	return true;
}

void FFarBake::Gather(const FFacadePage& Page, TArray<UMaterialInterface*>& OutMaterials)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarBake_Gather);
	const double Start = FPlatformTime::Seconds();
	FFarBakeShared& Into = *Shared;
	const TArray<FFacadeFamilyForTest> Made = FacadePageFamiliesForTest(Page);
	TArray<FString> Keys;
	TArray<int32> Order;
	for (int32 Index = 0; Index < Made.Num(); Index++)
	{
		Keys.Add(FString::Printf(TEXT("%s|%d|%d"), *GetPathNameSafe(Made[Index].Mesh), Made[Index].Bank, Made[Index].Slot));
		Order.Add(Index);
	}
	// The families as the page's writes made them come in no fixed order: sorted (case and all: a total order), so are the material slots, for
	// a stable id.
	if (Settings.bStableId) Order.Sort([&Keys](int32 A, int32 B) { return Keys[A].Compare(Keys[B], ESearchCase::CaseSensitive) < 0; });
	TMap<UMaterialInterface*, int32> SlotOf;
	auto SlotFor = [&OutMaterials, &SlotOf](UMaterialInterface* Material)
	{
		if (const int32* Found = SlotOf.Find(Material)) return *Found;
		const int32 Slot = OutMaterials.Add(Material);
		SlotOf.Add(Material, Slot);
		return Slot;
	};
	bool bSpace = false;
	for (const int32 Index : Order)
	{
		UCSGpuInstancedMeshComponent* Component = Made[Index].Component;
		if (!IsValid(Component)) continue;
		PageComponents.Add(Component);
		const FCSGpuInstancedBaseMesh& Snapshot = Component->GetBaseMeshSnapshot();
		const FCSGpuInstanceSourceGPU& Source = Component->GetInstanceSourceGPU();
		if (!Snapshot.IsValid() || !Source.IsValid())
		{
			Stats.FamiliesSkipped++;
			continue;
		}
		const FCSGpuInstancedLODRange& LOD0 = Snapshot.LODs[0];
		const int32 First = int32(LOD0.BaseVertex);
		const int32 NumVerts = Snapshot.LODs.Num() > 1 ? int32(Snapshot.LODs[1].BaseVertex) - First : Snapshot.Positions.Num() - First;
		const int32 NumIndices = int32(LOD0.NumIndices - LOD0.NumIndices % 3u);
		const uint32 RowBytes = uint32(FMath::Min(uint64(Source.Capacity) * FarBakeRowFloat4s * sizeof(FVector4f), uint64(Source.PackedInstances->GetSize())));
		if (NumVerts < 3 || NumIndices < 3 || First + NumVerts > Snapshot.Positions.Num() || int64(LOD0.FirstIndex) + NumIndices > Snapshot.Indices.Num()
			|| RowBytes < FarBakeRowFloat4s * sizeof(FVector4f))
		{
			Stats.FamiliesSkipped++;
			continue;
		}
		if (!bSpace)
		{
			bSpace = true;
			Space = Component->GetComponentTransform();
			Owner = Component->GetOwner();
		}
		FFarBakeFamily& Family = Into.Families.AddDefaulted_GetRef();
		Family.Key = Keys[Index];
		const int32 Sets = FMath::Max(Snapshot.NumTexCoordSets, 1);
		Family.Positions = TArray<FVector3f>(Snapshot.Positions.GetData() + First, NumVerts);
		Family.TangentBasis = TArray<uint32>(Snapshot.TangentBasis.GetData() + First * 2, NumVerts * 2);
		Family.NumTexCoordSets = Sets;
		Family.TexCoords = TArray<FVector2f>(Snapshot.TexCoords.GetData() + First * Sets, NumVerts * Sets);
		Family.Indices = TArray<uint32>(Snapshot.Indices.GetData() + LOD0.FirstIndex, NumIndices);
		// Each LOD0 triangle on the slot of its section's material (an override on the component wins, as it draws).
		const int32 NumTriangles = NumIndices / 3;
		Family.TriangleSlots.Init(INDEX_NONE, NumTriangles);
		for (const FCSGpuInstancedSection& Section : Snapshot.Sections)
		{
			if (Section.LodIndex != 0 || Section.FirstIndex < LOD0.FirstIndex) continue;
			const int32 Slot = SlotFor(Component->ResolveSlotMaterial(Section.MaterialIndex));
			const int32 FirstTriangle = int32((Section.FirstIndex - LOD0.FirstIndex) / 3u);
			const int32 EndTriangle = FMath::Min(FirstTriangle + int32(Section.NumIndices / 3u), NumTriangles);
			for (int32 Triangle = FirstTriangle; Triangle < EndTriangle; Triangle++) Family.TriangleSlots[Triangle] = Slot;
		}
		int32 Unsectioned = INDEX_NONE;
		for (int32& Slot : Family.TriangleSlots)
		{
			if (Slot != INDEX_NONE) continue;
			if (Unsectioned == INDEX_NONE) Unsectioned = SlotFor(Component->ResolveSlotMaterial(0));
			Slot = Unsectioned;
		}
		// The asset's own colours: the Nanite path draws the asset, alpha and all (the component's copy has its alpha cleared: the classic
		// path's random).
		const UStaticMesh* BaseMesh = Component->BaseMesh.Get();
		const FStaticMeshRenderData* RenderData = BaseMesh ? BaseMesh->GetRenderData() : nullptr;
		if (RenderData && RenderData->LODResources.Num() > 0)
		{
			const FColorVertexBuffer& Colors = RenderData->LODResources[0].VertexBuffers.ColorVertexBuffer;
			if (Colors.GetNumVertices() == uint32(NumVerts) && Colors.GetVertexData())
			{
				bool bWhite = true;
				for (int32 V = 0; V < NumVerts && bWhite; V++) bWhite = Colors.VertexColor(uint32(V)) == FColor::White;
				if (!bWhite)
				{
					Family.Colors.SetNumUninitialized(NumVerts);
					for (int32 V = 0; V < NumVerts; V++) Family.Colors[V] = Colors.VertexColor(uint32(V)).ToPackedARGB();
				}
			}
		}
		Family.ToPage = FMatrix44f(Component->GetComponentTransform().GetRelativeTransform(Space).ToMatrixWithScale());
		FFarBakeShared::FCopy& Copy = Into.Copies.AddDefaulted_GetRef();
		Copy.Rows = Source.PackedInstances;
		Copy.Counter = Source.Counter;
		Copy.CounterOffset = Source.CounterOffset;
		Copy.RowBytes = RowBytes;
	}
	Stats.Families = Into.Families.Num();
	Stats.Materials = OutMaterials.Num();
	Stats.GatherMs = FarBake_Ms(Start);
}

FFarBake::EStage FFarBake::Tick(bool bMayDescribe, bool bMayCull)
{
	check(IsInGameThread());
	if (Current == EStage::Copying)
	{
		const int32 Copied = Shared->Copied.load(std::memory_order_acquire);
		if (Copied == 2) End(EStage::Failed, TEXT("a readback could not be read"));
		else if (Copied == 0) FarBake_EnqueuePoll(Shared);
		else
		{
			Stats.LandedSec = FPlatformTime::Seconds();
			// What its copies hold, hidden instances too (the render thread wrote them before it said so; nothing touches them until the
			// description begins, but for the cull's layout, which only reads).
			for (const FFarBakeFamily& Family : Shared->Families) Stats.CopiedTriangles += int64(Family.Rows.Num() / FarBakeRowFloat4s) * (Family.Indices.Num() / 3);
			if (Settings.bCull) StartCull();
			else Land();
		}
	}
	if (Current == EStage::Culling) TickCull(bMayCull);
	if (Current == EStage::Landed && bMayDescribe)
	{
		Stats.DescribeSec = FPlatformTime::Seconds();
		DescribeTask = UE::Tasks::Launch(UE_SOURCE_LOCATION, [Shared = Shared, Target = Mesh.Get(), bStable = Settings.bStableId, MaxTriangles = Settings.MaxTriangles, Slots = Stats.Materials]()
		{
			Shared->Describe(*Target, bStable, MaxTriangles, Slots);
		});
		Current = EStage::Describing;
	}
	if (Current == EStage::Describing && DescribeTask.IsCompleted())
	{
		const FFarBakeShared& Worker = *Shared;
		if (Stats.DescribedSec <= 0.0)
		{
			Stats.DescribedSec = FPlatformTime::Seconds();
			Stats.Counts = Worker.Counts;
			Stats.BulkBytes = Worker.BulkBytes;
			Stats.ExpandMs = Worker.ExpandMs;
			Stats.CommitMs = Worker.CommitMs;
			Stats.DropMs = Worker.DropMs;
			// No live instance (or none seen): nothing to draw (its page, or its cell).
			bEmpty = !Worker.bDescribed && !Worker.bTooBig && Worker.Counts.Triangles == 0;
		}
		if (!Worker.bDescribed) End(Worker.bTooBig ? EStage::Skipped : EStage::Failed, Worker.Why);
		// Made void meanwhile: no build; the bulk data the commit left freed on a worker all the same.
		else if (bVoided)
		{
			FailAfterRelease = TEXT("made void");
			ReleaseSource();
		}
		// N7: one Nanite build of the plugin's bakes at a time (CSMeshBake::MayLaunchBuild): else the next tick asks again.
		else if (CSMeshBake::MayLaunchBuild()) StartBuild();
	}
	if (Current == EStage::Compiling) TryFinish();
	if (Current == EStage::Built) Complete();
	if (Current == EStage::Releasing && ReleaseTask.IsCompleted())
	{
		Stats.ReleasedSec = FPlatformTime::Seconds();
		Stats.ReleaseMs = Shared->ReleaseMs;
		if (bVoided && FailAfterRelease.IsEmpty()) FailAfterRelease = TEXT("made void");
		if (FailAfterRelease.IsEmpty()) Current = EStage::Done;
		else End(EStage::Failed, FailAfterRelease);
	}
	return Current;
}

void FFarBake::StartCull()
{
	Stats.CullSec = FPlatformTime::Seconds();
	// The families only read (as the description will, later): laid out on a worker, a page's rows put in its space.
	CullTask = UE::Tasks::Launch(UE_SOURCE_LOCATION, [Shared = Shared, Cull = Settings.Cull]()
	{
		const double Start = FPlatformTime::Seconds();
		TUniquePtr<FFarCullInput> Input = MakeUnique<FFarCullInput>();
		if (FarCullLayout(Shared->Families, Cull, *Input, Shared->CullWhy))
		{
			Shared->CullNumViews = Input->NumViews;
			Shared->CullInput = MoveTemp(Input);
			Shared->bCullLaidOut = true;
		}
		Shared->CullLayoutMs = FarBake_Ms(Start);
	});
	Current = EStage::Culling;
}

bool FFarBake::WantsCullStep() const
{
	return Current == EStage::Culling && CullTask.IsCompleted() && Shared->bCullLaidOut && Shared->Culled.load(std::memory_order_acquire) == 0 &&
		Shared->CullViews.load(std::memory_order_relaxed) < Shared->CullNumViews;
}

void FFarBake::TickCull(bool bMayStep)
{
	if (!CullTask.IsCompleted()) return;
	Stats.CullLayoutMs = Shared->CullLayoutMs;
	int32 State = Shared->bCullLaidOut ? Shared->Culled.load(std::memory_order_acquire) : 2;
	if (State == 0)
	{
		// Views left: a step on the render thread when the caller lets it (the GPU then runs a step's worth a frame). All drawn: the copy back
		// polled each tick (it lands a frame or two after the last view).
		if (!bMayStep && Shared->CullViews.load(std::memory_order_relaxed) < Shared->CullNumViews) return;
		Stats.CullTicks++;
		ENQUEUE_RENDER_COMMAND(CSCityFarCullStep)([Shared = Shared, Budget = Settings.Cull.TrianglesPerTick](FRHICommandListImmediate& RHICmdList) { Shared->StepCull(RHICmdList, Budget); });
		return;
	}
	Stats.CulledSec = FPlatformTime::Seconds();
	Stats.CullViews = Shared->CullViews.load(std::memory_order_relaxed);
	Stats.bCulled = State == 1 && Shared->Keep.IsSet();
	Stats.CullWhy = Stats.bCulled ? FString() : Shared->CullWhy.IsEmpty() ? FString(TEXT("the bits could not be read back")) : Shared->CullWhy;
	Land();
}

void FFarBake::Land()
{
	// What a far view saw (the cull's), or what the copies hold.
	Stats.LandedTriangles = Shared->Keep.IsSet() ? Shared->Keep.SeenTotal() : Stats.CopiedTriangles;
	Current = EStage::Landed;
}

void FFarBake::StartBuild()
{
	UStaticMesh* Target = Mesh.Get();
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarBake_Build);
	const double Start = FPlatformTime::Seconds();
	// Its fallback and trim now that its size is known (part of the build's DDC key, as the description's id is).
	const FMeshNaniteSettings Nanite = FarBakeNaniteSettings(Target->GetNaniteSettings(), Settings, Stats.Counts.Triangles);
	Stats.FallbackPercent = Settings.FallbackTriangles < 0 ? -1.0f : Nanite.FallbackPercentTriangles;
	Target->SetNaniteSettings(Nanite);
	// The editor's static mesh compiler builds it on its threads.
	Target->Build(true);
	CSMeshBake::NoteBuild(Target);
	Stats.BuildCallMs = FarBake_Ms(Start);
	Stats.BuildSec = FPlatformTime::Seconds();
	Current = EStage::Compiling;
}

void FFarBake::TryFinish()
{
	if (Current != EStage::Compiling) return;
	UStaticMesh* Target = Mesh.Get();
	if (!Target)
	{
		End(EStage::Failed, TEXT("the mesh went"));
		return;
	}
	if (!Target->IsCompiling())
	{
		if (Stats.WorkerDoneSec <= 0.0) Stats.WorkerDoneSec = FPlatformTime::Seconds();
		Current = EStage::Built;
		return;
	}
	if (!Target->IsAsyncTaskComplete()) return;
	Stats.WorkerDoneSec = FPlatformTime::Seconds();
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarBake_Finish);
	const double Start = FPlatformTime::Seconds();
	TArray<UStaticMesh*> One = { Target };
	FStaticMeshCompilingManager::Get().FinishCompilation(One);
	Stats.FinishMs = FarBake_Ms(Start);
	Current = EStage::Built;
}

void FFarBake::Complete()
{
	UStaticMesh* Target = Mesh.Get();
	if (!Target)
	{
		End(EStage::Failed, TEXT("the mesh went"));
		return;
	}
	// Nothing to draw: its source freed all the same (else the garbage collection frees it, on the game thread), then it fails.
	if (!Target->HasValidNaniteData())
	{
		FailAfterRelease = TEXT("the build made no Nanite data");
		ReleaseSource();
		return;
	}
	Stats.BuiltSec = FPlatformTime::Seconds();
	if (const FStaticMeshRenderData* RenderData = Target->GetRenderData())
	{
		if (const Nanite::FResources* Resources = RenderData->NaniteResourcesPtr.Get())
		{
			Stats.Clusters = Resources->NumClusters;
			Stats.KeptTriangles = Resources->NumInputTriangles;
			Stats.RootPages = Resources->NumRootPages;
			Stats.RootBytes = Resources->RootData.Num();
			Stats.RootGpuBytes = int64(Resources->NumRootPages) * NANITE_ROOT_PAGE_GPU_SIZE;
			Stats.StreamingPages = FMath::Max(Resources->PageStreamingStates.Num() - int32(Resources->NumRootPages), 0);
			for (int32 Page = int32(Resources->NumRootPages); Page < Resources->PageStreamingStates.Num(); Page++) Stats.StreamableBytes += Resources->PageStreamingStates[Page].BulkSize;
			Stats.StreamableInMemory = Resources->StreamablePages.GetBulkDataSize();
			Stats.bStreamingInDdc = (Resources->ResourceFlags & NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC) != 0;
			Stats.HierarchyBytes = int64(Resources->HierarchyNodes.Num()) * int64(sizeof(Nanite::FPackedHierarchyNode));
		}
		if (RenderData->LODResources.Num() > 0)
		{
			const FStaticMeshLODResources& LOD = RenderData->LODResources[0];
			Stats.FallbackTriangles = LOD.GetNumTriangles();
			FResourceSizeEx Size(EResourceSizeMode::Exclusive);
			LOD.GetResourceSizeEx(Size);
			Stats.FallbackBytes = int64(Size.GetTotalMemoryBytes());
		}
	}
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarBake_Release);
	const double Start = FPlatformTime::Seconds();
	ReleaseSource();
	Stats.ReleaseCallMs = FarBake_Ms(Start);
}

void FFarBake::ReleaseSource()
{
	// What the build read goes, all of it on a worker: the description it cached again (the bake's own went once committed, but a build that
	// misses the DDC reads the bulk data back into one: StaticMeshBuilder.cpp, GetOrCacheMeshDescription), which the game thread took about
	// 24 ms a million triangles to free (N1's ClearMeshDescriptions there: CSCity_FarBake_Release 28.9-35.5 ms on Palmsland's 1.2-1.5 M
	// pages, nothing on a DDC hit), and the bulk data (as large: 100-260 MB a page, 16-22 ms). Nothing reads either again: the mesh is
	// transient and never built again, and it is held until the worker is done. The source models are taken here, the build over (no lock
	// held on them: GetSourceModel would wait for it), so that the worker calls nothing of the mesh; each model clears its description under
	// its own lock, as the build's workers take it.
	TArray<FStaticMeshSourceModel*> Models;
	if (UStaticMesh* Target = Mesh.Get()) for (int32 Index = 0; Index < Target->GetNumSourceModels(); Index++) Models.Add(&Target->GetSourceModel(Index));
	ReleaseTask = UE::Tasks::Launch(UE_SOURCE_LOCATION, [Shared = Shared, Models = MoveTemp(Models)]()
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarBake_ReleaseWorker);
		const double ReleaseStart = FPlatformTime::Seconds();
		for (FStaticMeshSourceModel* Model : Models)
		{
			Model->ClearMeshDescription();
			if (FMeshDescriptionBulkData* Bulk = Model->GetMeshDescriptionBulkData()) Bulk->Empty();
		}
		Shared->ReleaseMs = FarBake_Ms(ReleaseStart);
	});
	Current = EStage::Releasing;
}

bool FFarBake::Abandon(const FString& InWhy)
{
	check(IsInGameThread());
	if (!IsLanding()) return false;
	// Copies still on their way are let go on the render thread with the shared state.
	End(EStage::Failed, InWhy);
	return true;
}

void FFarBake::Void()
{
	check(IsInGameThread());
	if (IsFinished() || bVoided) return;
	bVoided = true;
	// Not begun: nothing of it on a worker. Else Tick takes it to its end (a build begun cannot be called off: it ends, and its mesh goes).
	Abandon(TEXT("made void"));
}

TArray<TUniquePtr<FFarBake>> FFarBake::Split(int32 Cells, double CellCm, const FString& Name)
{
	check(IsInGameThread());
	TArray<TUniquePtr<FFarBake>> Out;
	UStaticMesh* Whole = Mesh.Get();
	if (Current != EStage::Landed || IsPart() || Cells < 1 || CellCm <= 0.0 || !Whole || !Shared) return Out;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FarBake_Split);
	// Each cell's triangles as LandedTriangles counts them (every row its copies hold, hidden ones too; culled, N7, those seen).
	TArray<int64> Triangles;
	Triangles.Init(0, Cells * Cells);
	const FFarBakeKeep& Seen = Shared->Keep;
	for (int32 Index = 0; Index < Shared->Families.Num(); Index++)
	{
		const FFarBakeFamily& Family = Shared->Families[Index];
		const int32 PerRow = Family.Indices.Num() / 3;
		const int32 NumRows = Family.Rows.Num() / FarBakeRowFloat4s;
		for (int32 Row = 0; Row < NumRows; Row++)
		{
			const FIntPoint At = FarBakeCellOf(Family, Row, Cells, CellCm);
			Triangles[At.Y * Cells + At.X] += Seen.IsSet() ? Seen.SeenOfRow(Index, Row, PerRow) : PerRow;
		}
	}
	int32 Filled = 0;
	for (const int64 Count : Triangles) Filled += Count > 0 ? 1 : 0;
	if (Filled < 2) return Out;
	TArray<UMaterialInterface*> Materials;
	for (const FStaticMaterial& Material : Whole->GetStaticMaterials()) Materials.Add(Material.MaterialInterface);
	// The copies as they landed, shared by the parts (none changes them) and freed with the last one's description.
	const TSharedPtr<const FFarBakeShared, ESPMode::ThreadSafe> Landed = Shared;
	for (int32 Y = 0; Y < Cells; Y++)
	{
		for (int32 X = 0; X < Cells; X++)
		{
			if (Triangles[Y * Cells + X] == 0) continue;
			TUniquePtr<FFarBake> Part = MakeUnique<FFarBake>();
			Part->Settings = Settings;
			Part->Cell.Cells = Cells;
			Part->Cell.CellCm = CellCm;
			Part->Cell.Cell = FIntPoint(X, Y);
			Part->Shared = MakeShared<FFarBakeShared, ESPMode::ThreadSafe>();
			Part->Shared->From = Landed;
			Part->Shared->Cell = Part->Cell;
			Part->Shared->Copied.store(1, std::memory_order_relaxed);
			Part->Stats = Stats;
			Part->Stats.LandedTriangles = Triangles[Y * Cells + X];
			Part->Space = Space;
			Part->Owner = Owner;
			Part->PageComponents = PageComponents;
			Part->Mesh.Reset(FarBake_NewMesh(Materials, FString::Printf(TEXT("%s_C%d_%d"), *Name, X, Y)));
			Part->Current = EStage::Landed;
			Out.Add(MoveTemp(Part));
		}
	}
	End(EStage::Skipped, FString::Printf(TEXT("split into %d parts"), Out.Num()));
	return Out;
}

void FFarBake::End(EStage Stage, const FString& InWhy)
{
	Current = Stage;
	if (!InWhy.IsEmpty()) Why = InWhy;
	// Nothing to draw of it: its mesh goes with the next garbage collection (a build on its way holds it until it ends).
	if (Stage != EStage::Done) Mesh.Reset();
}
}
#endif
