#include "CSMeshBake.h"

#if WITH_EDITOR
#include "CSGpuMeshTypes.h"
#include "CSMesh.h"
#include "Containers/Ticker.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "MeshDescription.h"
#include "Misc/CoreDelegates.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "StaticMeshAttributes.h"
#include "UObject/StrongObjectPtr.h"

#include <atomic>

DEFINE_LOG_CATEGORY_STATIC(LogCSMeshBake, Log, All);

namespace
{
// A stream the bake reads, and its copy on the way back.
struct FCSMeshBakeStream
{
	ECSGpuMeshSemantic Semantic = ECSGpuMeshSemantic::None;
	ECSGpuStreamRole Role = ECSGpuStreamRole::AuxVertex;
	ECSGpuCountSource CountSource = ECSGpuCountSource::PerVertex;
	// A UV stream: the first set it carries and how many, interleaved a vertex.
	int32 FirstSet = 0;
	int32 NumSets = 1;
	uint32 Bytes = 0;
	// Per vertex, index or triangle.
	uint32 UnitBytes = 0;
	TRefCountPtr<FRDGPooledBuffer> Pooled;
	FRHIGPUBufferReadback* Readback = nullptr;
	TArray<uint8> Data;
};

float CSMeshBake_Snorm8(uint32 Packed, uint32 Byte)
{
	return FMath::Clamp(float(int8((Packed >> (Byte * 8u)) & 0xffu)) / 127.0f, -1.0f, 1.0f);
}

FVector3f CSMeshBake_Unpack(uint32 Packed)
{
	return FVector3f(CSMeshBake_Snorm8(Packed, 0), CSMeshBake_Snorm8(Packed, 1), CSMeshBake_Snorm8(Packed, 2)).GetSafeNormal();
}

FName CSMeshBake_Slot(int32 Slot)
{
	return FName(*FString::Printf(TEXT("Slot_%d"), Slot));
}

bool CSMeshBake_Reads(ECSGpuMeshSemantic Semantic)
{
	return Semantic == ECSGpuMeshSemantic::Position || Semantic == ECSGpuMeshSemantic::TangentBasis || Semantic == ECSGpuMeshSemantic::TexCoord || Semantic == ECSGpuMeshSemantic::Color
		|| Semantic == ECSGpuMeshSemantic::Index || Semantic == ECSGpuMeshSemantic::MaterialId;
}

TAutoConsoleVariable<float> CVarCSMeshNaniteFallbackError(TEXT("CSMesh.NaniteFallbackError"), 1.0f,
	TEXT("Relative error of the fallback meshes of GPU meshes baked into Nanite (what ray tracing and non-Nanite views draw): the build stops simplifying at this times 1% of the square root of the mesh's area."));

TAutoConsoleVariable<int32> CVarCSMeshNaniteBuildsInFlight(TEXT("CSMesh.NaniteBuildsInFlight"), 1,
	TEXT("A bake hands its static mesh to the editor's compiler only while fewer of the plugin's bakes' builds than this are still running there (road tiles, far views; 0: no limit). ")
	TEXT("A Nanite build spreads its reduce step over every background worker; two or more at once stretch the frames most (Wave12 N7)."));

// The meshes the bakes handed the compiler (CSMeshBake::NoteBuild), until their builds' work is done; game thread.
TArray<TWeakObjectPtr<UStaticMesh>> GCSMeshBuildsInFlight;
}

struct FCSMeshBake::FShared
{
	TArray<FCSMeshBakeStream> Streams;
	// The mesh's counters, copied first when the counts are the GPU's to say.
	TRefCountPtr<FRDGPooledBuffer> Counters;
	FRHIGPUBufferReadback* CountersReadback = nullptr;
	uint32 VertexCapacity = 0;
	uint32 IndexCapacity = 0;
	// Set before the copies are queued (Start, or the render thread once the counters are back).
	uint32 NumVertices = 0;
	uint32 NumIndices = 0;
	// -1: counting, 0: copying, 1: on the CPU, 2: a copy could not be read, or the mesh is empty.
	std::atomic<int32> Copied { 0 };
	// The description task's: where the mesh's local space sits, and whether it was committed.
	FVector Origin = FVector::ZeroVector;
	bool bDescribed = false;

	const FCSMeshBakeStream* Find(ECSGpuMeshSemantic Semantic) const
	{
		return Streams.FindByPredicate([Semantic](const FCSMeshBakeStream& Stream) { return Stream.Semantic == Semantic; });
	}

	~FShared()
	{
		TArray<FRHIGPUBufferReadback*> Readbacks;
		for (FCSMeshBakeStream& Stream : Streams) if (Stream.Readback) Readbacks.Add(Stream.Readback);
		if (CountersReadback) Readbacks.Add(CountersReadback);
		if (Readbacks.Num() == 0) return;
		// On the render thread, after any command that still reads them.
		ENQUEUE_RENDER_COMMAND(CSMeshBakeRelease)([Readbacks](FRHICommandListImmediate&) { for (FRHIGPUBufferReadback* Readback : Readbacks) delete Readback; });
	}

	// Render thread: the first NumVertices / NumIndices of every stream copied back.
	void EnqueueCopies(FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSMesh.BakeReadback"));
		for (FCSMeshBakeStream& Stream : Streams)
		{
			Stream.Bytes = CSGpuMeshStreams::UnitsForCountSource(Stream.CountSource, NumVertices, NumIndices) * Stream.UnitBytes;
			Stream.Readback = new FRHIGPUBufferReadback(TEXT("CSMesh.BakeReadback"));
			FRDGBufferRef Buffer = GraphBuilder.RegisterExternalBuffer(Stream.Pooled);
			AddEnqueueCopyPass(GraphBuilder, Stream.Readback, Buffer, Stream.Bytes);
			CSGpuMeshStreams::SetStreamAccessFinal(GraphBuilder, Buffer, Stream.Role);
		}
		GraphBuilder.Execute();
	}

	// Render thread: takes whatever has landed; nothing waits on the GPU.
	void Poll(FRHICommandListImmediate& RHICmdList)
	{
		const int32 State = Copied.load(std::memory_order_relaxed);
		if (State == -1)
		{
			if (!CountersReadback || !CountersReadback->IsReady()) return;
			const uint32* Counts = static_cast<const uint32*>(CountersReadback->Lock(sizeof(uint32) * 2u));
			if (!Counts)
			{
				Copied.store(2, std::memory_order_release);
				return;
			}
			const uint32 Vertices = Counts[0];
			const uint32 Indices = Counts[1] / 3u * 3u;
			CountersReadback->Unlock();
			if (Vertices < 3 || Indices < 3 || Vertices > VertexCapacity || Indices > IndexCapacity)
			{
				Copied.store(2, std::memory_order_release);
				return;
			}
			NumVertices = Vertices;
			NumIndices = Indices;
			EnqueueCopies(RHICmdList);
			Copied.store(0, std::memory_order_release);
			return;
		}
		if (State != 0) return;
		for (const FCSMeshBakeStream& Stream : Streams) if (!Stream.Readback || !Stream.Readback->IsReady()) return;
		for (FCSMeshBakeStream& Stream : Streams)
		{
			const void* Raw = Stream.Readback->Lock(Stream.Bytes);
			if (!Raw)
			{
				Copied.store(2, std::memory_order_release);
				return;
			}
			Stream.Data.SetNumUninitialized(int32(Stream.Bytes));
			FMemory::Memcpy(Stream.Data.GetData(), Raw, Stream.Bytes);
			Stream.Readback->Unlock();
		}
		Copied.store(1, std::memory_order_release);
	}

	// The copies as a mesh description committed to Mesh, in the space of its vertices' box centre: a vertex instance a
	// vertex, with whatever the GPU mesh carries a vertex (every UV set, colours unless all are white) and a triangle.
	void Describe(UStaticMesh& Mesh)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSMeshBake_Describe);
		const FCSMeshBakeStream* Positions = Find(ECSGpuMeshSemantic::Position);
		const FCSMeshBakeStream* Tangents = Find(ECSGpuMeshSemantic::TangentBasis);
		const FCSMeshBakeStream* Indices = Find(ECSGpuMeshSemantic::Index);
		const FCSMeshBakeStream* Colors = Find(ECSGpuMeshSemantic::Color);
		const FCSMeshBakeStream* Materials = Find(ECSGpuMeshSemantic::MaterialId);
		const float* P = reinterpret_cast<const float*>(Positions->Data.GetData());
		const uint32* T = reinterpret_cast<const uint32*>(Tangents->Data.GetData());
		const uint32* I = reinterpret_cast<const uint32*>(Indices->Data.GetData());
		const uint32* C = Colors ? reinterpret_cast<const uint32*>(Colors->Data.GetData()) : nullptr;
		const uint32* M = Materials ? reinterpret_cast<const uint32*>(Materials->Data.GetData()) : nullptr;
		int32 NumChannels = 1;
		for (const FCSMeshBakeStream& Stream : Streams) if (Stream.Semantic == ECSGpuMeshSemantic::TexCoord) NumChannels = FMath::Max(NumChannels, Stream.FirstSet + Stream.NumSets);
		NumChannels = FMath::Min(NumChannels, int32(MAX_MESH_TEXTURE_COORDS_MD));
		// White is the attribute's default: a mesh that never coloured its vertices makes the description it always made.
		bool bColored = false;
		for (uint32 V = 0; C && V < NumVertices && !bColored; V++) bColored = C[V] != 0xffffffffu;

		// On whole centimetres: meshes side by side (tiles) then quantize the points they share alike.
		FBox Box(ForceInit);
		for (uint32 V = 0; V < NumVertices; V++) Box += FVector(P[V * 3 + 0], P[V * 3 + 1], P[V * 3 + 2]);
		const FVector Centre = Box.GetCenter();
		Origin = FVector(FMath::RoundToDouble(Centre.X), FMath::RoundToDouble(Centre.Y), FMath::RoundToDouble(Centre.Z));

		FMeshDescription Description;
		FStaticMeshAttributes Attributes(Description);
		Attributes.Register();
		TVertexAttributesRef<FVector3f> VertexPositions = Attributes.GetVertexPositions();
		TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
		TVertexInstanceAttributesRef<FVector3f> TangentXs = Attributes.GetVertexInstanceTangents();
		TVertexInstanceAttributesRef<float> Signs = Attributes.GetVertexInstanceBinormalSigns();
		TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
		TVertexInstanceAttributesRef<FVector4f> VertexColors = Attributes.GetVertexInstanceColors();
		UVs.SetNumChannels(NumChannels);
		const int32 NumSlots = FMath::Max(1, Mesh.GetStaticMaterials().Num());
		TArray<FPolygonGroupID> Groups;
		for (int32 Slot = 0; Slot < NumSlots; Slot++)
		{
			Groups.Add(Description.CreatePolygonGroup());
			Attributes.GetPolygonGroupMaterialSlotNames()[Groups.Last()] = CSMeshBake_Slot(Slot);
		}
		Description.ReserveNewVertices(int32(NumVertices));
		Description.ReserveNewVertexInstances(int32(NumVertices));
		Description.ReserveNewTriangles(int32(NumIndices / 3));
		TArray<FVertexInstanceID> Corners;
		Corners.SetNumUninitialized(int32(NumVertices));
		for (uint32 V = 0; V < NumVertices; V++)
		{
			const FVertexID Vertex = Description.CreateVertex();
			VertexPositions[Vertex] = FVector3f(FVector(P[V * 3 + 0], P[V * 3 + 1], P[V * 3 + 2]) - Origin);
			const FVertexInstanceID Corner = Description.CreateVertexInstance(Vertex);
			// TangentX, then TangentZ (the normal) with the binormal's sign in w.
			TangentXs[Corner] = CSMeshBake_Unpack(T[V * 2 + 0]);
			Normals[Corner] = CSMeshBake_Unpack(T[V * 2 + 1]);
			Signs[Corner] = CSMeshBake_Snorm8(T[V * 2 + 1], 3) < 0.0f ? -1.0f : 1.0f;
			// Packed BGRA, as the vertex factory reads it. The static mesh build turns the description's linear colour
			// into sRGB bytes, so it is given what those bytes decode to and the bytes come out as they went in.
			if (bColored) VertexColors[Corner] = FVector4f(FLinearColor(FColor(uint8((C[V] >> 16) & 0xffu), uint8((C[V] >> 8) & 0xffu), uint8(C[V] & 0xffu), uint8((C[V] >> 24) & 0xffu))));
			Corners[V] = Corner;
		}
		for (const FCSMeshBakeStream& Stream : Streams)
		{
			if (Stream.Semantic != ECSGpuMeshSemantic::TexCoord) continue;
			const float* UV = reinterpret_cast<const float*>(Stream.Data.GetData());
			for (int32 Set = 0; Set < Stream.NumSets && Stream.FirstSet + Set < NumChannels; Set++)
			{
				for (uint32 V = 0; V < NumVertices; V++)
				{
					const uint32 At = (V * uint32(Stream.NumSets) + uint32(Set)) * 2u;
					UVs.Set(Corners[V], Stream.FirstSet + Set, FVector2f(UV[At + 0], UV[At + 1]));
				}
			}
		}
		for (uint32 Triangle = 0; Triangle < NumIndices / 3; Triangle++)
		{
			const uint32 A = I[Triangle * 3 + 0];
			const uint32 B = I[Triangle * 3 + 1];
			const uint32 D = I[Triangle * 3 + 2];
			if (A >= NumVertices || B >= NumVertices || D >= NumVertices || A == B || B == D || A == D) continue;
			// Ids past the slots (none: ~0u) fall back to the first, as the GPU mesh draws them; so does a mesh without ids.
			const int32 Slot = M && M[Triangle] < uint32(NumSlots) ? int32(M[Triangle]) : 0;
			const FVertexInstanceID Triangle3[3] = { Corners[A], Corners[B], Corners[D] };
			Description.CreateTriangle(Groups[Slot], Triangle3);
		}
		if (Description.Triangles().Num() == 0) return;
		TRACE_CPUPROFILER_EVENT_SCOPE(CSMeshBake_Commit);
		Mesh.CreateMeshDescription(0, MoveTemp(Description));
		// Any thread with the package left alone; the hash keys the DDC by content.
		UStaticMesh::FCommitMeshDescriptionParams Commit;
		Commit.bMarkPackageDirty = false;
		Commit.bUseHashAsGuid = true;
		Mesh.CommitMeshDescription(0, Commit);
		bDescribed = true;
	}
};

namespace
{
// Bakes let go while their description was still being made (an edit landing on a tile being baked): each one's task and the mesh it fills,
// held until the task is done instead of waited for in the bake's destructor, which held the game thread up to 0.9 s (Palmsland,
// 2026-12-10, Wave12 N7: descriptions took 63 ms on average). Waited for where the mesh may not live on: the engine's exit, and the clean-up
// of the world it is in (a mesh keeps its outer, an actor there, alive).
struct FCSMeshBakeOrphan
{
	UE::Tasks::FTask Describe;
	TStrongObjectPtr<UStaticMesh> Mesh;
};

TArray<FCSMeshBakeOrphan>& CSMeshBake_Orphans()
{
	static TArray<FCSMeshBakeOrphan> Orphans;
	return Orphans;
}

// Game thread: the orphans whose tasks are done let go; those left.
int32 CSMeshBake_DropDone()
{
	TArray<FCSMeshBakeOrphan>& Orphans = CSMeshBake_Orphans();
	Orphans.RemoveAll([](const FCSMeshBakeOrphan& Orphan) { return Orphan.Describe.IsCompleted(); });
	return Orphans.Num();
}

// Game thread: the orphans Pick picks, their tasks waited for, let go.
void CSMeshBake_ReleaseOrphans(TFunctionRef<bool(const FCSMeshBakeOrphan&)> Pick)
{
	TArray<FCSMeshBakeOrphan>& Orphans = CSMeshBake_Orphans();
	for (int32 Index = Orphans.Num() - 1; Index >= 0; Index--)
	{
		if (!Pick(Orphans[Index])) continue;
		Orphans[Index].Describe.Wait();
		Orphans.RemoveAt(Index);
	}
}

// Game thread: Describe handed over with Mesh held, false where it cannot be (then the caller waits for it).
bool CSMeshBake_Adopt(const UE::Tasks::FTask& Describe, UStaticMesh* Mesh)
{
	if (!Mesh || !IsInGameThread() || IsEngineExitRequested() || IsGarbageCollecting() || Mesh->IsUnreachable()) return false;
	static bool bHooked = false;
	if (!bHooked)
	{
		bHooked = true;
		FCoreDelegates::OnEnginePreExit.AddLambda([]() { CSMeshBake_ReleaseOrphans([](const FCSMeshBakeOrphan&) { return true; }); });
		FWorldDelegates::OnWorldCleanup.AddLambda([](UWorld* World, bool, bool)
		{
			CSMeshBake_ReleaseOrphans([World](const FCSMeshBakeOrphan& Orphan) { return !Orphan.Mesh || Orphan.Mesh->IsIn(World); });
		});
	}
	CSMeshBake_Orphans().Add({ Describe, TStrongObjectPtr<UStaticMesh>(Mesh) });
	static bool bTicking = false;
	if (bTicking) return true;
	bTicking = true;
	FTSTicker::GetCoreTicker().AddTicker(TEXT("CSMeshBakeOrphans"), 0.0f, [](float)
	{
		bTicking = CSMeshBake_DropDone() > 0;
		return bTicking;
	});
	return true;
}
}

FCSMeshBake::~FCSMeshBake()
{
	// The task fills the static mesh: it may not outlive it.
	if (Describe.IsValid() && !Describe.IsCompleted() && !CSMeshBake_Adopt(Describe, Target.Get())) Describe.Wait();
}

bool FCSMeshBake::Start(const UCSMesh& Mesh, int32 NumVertices, int32 NumIndices, UStaticMesh* InTarget)
{
	Current = EStage::Failed;
	const FCSMeshResident* Resident = Mesh.GetResidentPtr();
	const bool bCounted = NumVertices != INDEX_NONE && NumIndices != INDEX_NONE;
	if (!Resident || !Resident->IsAllocated() || !InTarget || (bCounted && (NumVertices < 3 || NumIndices < 3))) return false;
	TSharedPtr<FShared, ESPMode::ThreadSafe> State = MakeShared<FShared, ESPMode::ThreadSafe>();
	State->VertexCapacity = Resident->VertexCapacity;
	State->IndexCapacity = Resident->IndexCapacity;
	for (const FCSMeshResident::FStream& Stream : Resident->Streams)
	{
		const ECSGpuMeshSemantic Semantic = Stream.Desc.CpuSemantic;
		if (!Stream.Desc.bReadback || !Stream.Pooled.IsValid() || !CSMeshBake_Reads(Semantic)) continue;
		// One stream a semantic, but for the UVs: a stream a run of sets.
		if (Semantic != ECSGpuMeshSemantic::TexCoord && State->Find(Semantic)) continue;
		FCSMeshBakeStream& Read = State->Streams.AddDefaulted_GetRef();
		Read.Semantic = Semantic;
		Read.Role = Stream.Desc.Role;
		Read.CountSource = Stream.Desc.CountSource;
		Read.Pooled = Stream.Pooled;
		Read.UnitBytes = Stream.Desc.ElementsPerUnit * Stream.Desc.BytesPerElement;
		if (Semantic == ECSGpuMeshSemantic::TexCoord)
		{
			Read.FirstSet = int32(Stream.Desc.TexCoordIndex);
			Read.NumSets = FMath::Max(int32(Stream.Desc.ElementsPerUnit) / 2, 1);
		}
	}
	for (const ECSGpuMeshSemantic Needed : { ECSGpuMeshSemantic::Position, ECSGpuMeshSemantic::TangentBasis, ECSGpuMeshSemantic::Index }) if (!State->Find(Needed)) return false;
	if (bCounted)
	{
		State->NumVertices = FMath::Min(uint32(NumVertices), State->VertexCapacity);
		State->NumIndices = FMath::Min(uint32(NumIndices), State->IndexCapacity) / 3u * 3u;
		// After the edits already queued: the mesh as written.
		ENQUEUE_RENDER_COMMAND(CSMeshBakeCopy)([State](FRHICommandListImmediate& RHICmdList) { State->EnqueueCopies(RHICmdList); });
	}
	else
	{
		// What the mesh's own edits counted, first: its copies follow from the render thread once that is back (Poll).
		const FCSMeshResident::FStream* Counters = Resident->FindStream(ECSGpuStreamRole::MeshCounters);
		if (!Counters || !Counters->Pooled.IsValid()) return false;
		State->Counters = Counters->Pooled;
		State->Copied.store(-1, std::memory_order_relaxed);
		ENQUEUE_RENDER_COMMAND(CSMeshBakeCount)([State](FRHICommandListImmediate& RHICmdList)
		{
			FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSMesh.BakeCounters"));
			State->CountersReadback = new FRHIGPUBufferReadback(TEXT("CSMesh.BakeCounters"));
			FRDGBufferRef Buffer = GraphBuilder.RegisterExternalBuffer(State->Counters);
			AddEnqueueCopyPass(GraphBuilder, State->CountersReadback, Buffer, sizeof(uint32) * 2u);
			CSGpuMeshStreams::SetStreamAccessFinal(GraphBuilder, Buffer, ECSGpuStreamRole::MeshCounters);
			GraphBuilder.Execute();
		});
	}
	Shared = State;
	Target = InTarget;
	Current = EStage::Copying;
	return true;
}

FCSMeshBake::EStage FCSMeshBake::Tick(bool bMayLaunch)
{
	UStaticMesh* Mesh = Target.Get();
	if (!Mesh && Current != EStage::Done) Current = EStage::Failed;
	switch (Current)
	{
	case EStage::Copying:
	{
		const int32 Copied = Shared->Copied.load(std::memory_order_acquire);
		if (Copied == 2)
		{
			Current = EStage::Failed;
			break;
		}
		if (Copied != 1)
		{
			// Read whatever has landed; nothing waits on the GPU.
			ENQUEUE_RENDER_COMMAND(CSMeshBakePoll)([State = Shared](FRHICommandListImmediate& RHICmdList) { State->Poll(RHICmdList); });
			break;
		}
		Describe = UE::Tasks::Launch(UE_SOURCE_LOCATION, [State = Shared, Mesh]() { State->Describe(*Mesh); });
		Current = EStage::Describing;
		break;
	}
	case EStage::Describing:
		if (!Describe.IsCompleted() || !bMayLaunch || !CSMeshBake::MayLaunchBuild()) break;
		if (!Shared->bDescribed)
		{
			Current = EStage::Failed;
			break;
		}
		{
			// The editor's static mesh compiler builds it on its threads (or here, when it may not).
			TRACE_CPUPROFILER_EVENT_SCOPE(CSMeshBake_Build);
			Mesh->Build(true);
			CSMeshBake::NoteBuild(Mesh);
		}
		Current = EStage::Compiling;
		break;
	case EStage::Compiling:
	{
		if (Mesh->IsCompiling()) break;
		Current = Mesh->HasValidNaniteData() ? EStage::Done : EStage::Failed;
		// What the build read, about 9 MB a Palmsland road tile: the mesh is never built again (an edit bakes
		// a new one), so its source goes.
		TRACE_CPUPROFILER_EVENT_SCOPE(CSMeshBake_Release);
		Mesh->ClearMeshDescriptions();
		if (FMeshDescriptionBulkData* Source = Mesh->GetSourceModel(0).GetMeshDescriptionBulkData()) Source->Empty();
		break;
	}
	default:
		break;
	}
	return Current;
}

bool FCSMeshBake::IsDescribed() const
{
	return Current == EStage::Describing && Describe.IsCompleted() && Shared && Shared->bDescribed;
}

FVector FCSMeshBake::Origin() const
{
	return Shared ? Shared->Origin : FVector::ZeroVector;
}

namespace CSMeshBake
{
FString MeshName(const FString& Name)
{
	return TEXT("LandscapeNaniteMesh_") + Name;
}

int32 LetGoBakesHeld()
{
	check(IsInGameThread());
	return CSMeshBake_DropDone();
}

UStaticMesh* NewNaniteMesh(UObject* Outer, const TArray<UMaterialInterface*>& Materials, bool bFullPrecisionUVs)
{
	UStaticMesh* Mesh = NewObject<UStaticMesh>(Outer, MakeUniqueObjectName(Outer, UStaticMesh::StaticClass(), FName(*MeshName(TEXT("CSBake")))), RF_Transient);
	Mesh->NeverStream = true;
	const int32 NumSlots = FMath::Max(1, Materials.Num());
	for (int32 Slot = 0; Slot < NumSlots; Slot++) Mesh->GetStaticMaterials().Add(FStaticMaterial(Materials.IsValidIndex(Slot) ? Materials[Slot] : nullptr, CSMeshBake_Slot(Slot), CSMeshBake_Slot(Slot)));
	Mesh->SetNumSourceModels(1);
	FMeshBuildSettings& Build = Mesh->GetSourceModel(0).BuildSettings;
	Build.bRecomputeNormals = false;
	Build.bRecomputeTangents = false;
	Build.bComputeWeightedNormals = false;
	Build.bRemoveDegenerates = true;
	Build.bBuildReversedIndexBuffer = false;
	Build.bGenerateLightmapUVs = false;
	Build.bUseFullPrecisionUVs = bFullPrecisionUVs;
	Build.bUseHighPrecisionTangentBasis = false;
	Build.DistanceFieldResolutionScale = 0.0f;
	FMeshNaniteSettings Nanite = Mesh->GetNaniteSettings();
	Nanite.bEnabled = true;
	// Steps of 1/16 cm on every mesh alike (their origins are whole centimetres).
	Nanite.PositionPrecision = 4;
	// The fallback is what ray tracing (Lumen's hardware path) and non-Nanite views draw: kept coarse.
	Nanite.GenerateFallback = ENaniteGenerateFallback::Enabled;
	Nanite.FallbackTarget = ENaniteFallbackTarget::RelativeError;
	Nanite.FallbackRelativeError = CVarCSMeshNaniteFallbackError.GetValueOnGameThread();
	Mesh->SetNaniteSettings(Nanite);
	return Mesh;
}

int32 BuildsInFlight()
{
	check(IsInGameThread());
	// Done: its work on the compiler's threads over (finished by the engine or not yet), or the mesh gone.
	GCSMeshBuildsInFlight.RemoveAll([](const TWeakObjectPtr<UStaticMesh>& One)
	{
		const UStaticMesh* Mesh = One.Get();
		return !Mesh || !Mesh->IsCompiling() || Mesh->IsAsyncTaskComplete();
	});
	return GCSMeshBuildsInFlight.Num();
}

bool MayLaunchBuild()
{
	const int32 Limit = CVarCSMeshNaniteBuildsInFlight.GetValueOnGameThread();
	return Limit <= 0 || BuildsInFlight() < Limit;
}

void NoteBuild(UStaticMesh* Mesh)
{
	check(IsInGameThread());
	if (Mesh && Mesh->IsCompiling()) GCSMeshBuildsInFlight.AddUnique(Mesh);
}

void RedrawShadowsOnStreaming()
{
	static bool bChecked = false;
	if (bChecked) return;
	bChecked = true;
	IConsoleVariable* Redraw = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Nanite.VSMInvalidateOnLODDelta"));
	if (!Redraw || (Redraw->GetFlags() & ECVF_SetByMask) != ECVF_SetByConstructor) return;
	Redraw->Set(1, ECVF_SetByProjectSetting);
	UE_LOG(LogCSMeshBake, Log, TEXT("r.Nanite.VSMInvalidateOnLODDelta set to 1 for the GPU meshes baked into Nanite: shadow pages drawn before a bake's finer clusters stream in are drawn again once they have"));
}
}
#endif
