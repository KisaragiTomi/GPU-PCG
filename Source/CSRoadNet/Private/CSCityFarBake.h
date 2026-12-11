// CityEditGpu wave 12 N: a facade page baked into one transient Nanite static mesh, its far view while the page is unloaded
// (Saved/CityEditGpu_Wave12/N/design.md). Editor only: the editor builds Nanite, and nothing here is saved.
//
// A bake (FFarBake) never waits on the GPU and keeps the game thread to well under a millisecond a step:
//  - Start (game thread): the page's families as its components hold them now (each module's LOD0 as the component's snapshot has it, its
//    material slots, the asset's own vertex colours) and their rows' copies queued on the render thread after whatever is queued there, so
//    that a release of the page queued after Start leaves the copies their buffers;
//  - the copies polled from the render thread a tick until they land;
//  - on a worker: every drawn instance put together into a mesh description in the page's space (DescribeFarBake), committed to the mesh
//    (serialized into its bulk data and hashed: 1.1 s a million triangles, which on the game thread would be a frame of that), and the cached
//    description dropped at once (kept, the build's PreBuildInternal walks it on the game thread: 39-76 ms a page);
//  - game thread: the mesh's Nanite settings (its fallback capped, its trim) and UStaticMesh::Build; the editor's static mesh compiler builds
//    it on its threads and puts it in the DDC; the build's end (FinishCompilation) as soon as its worker is done;
//  - what the build read freed on a worker: the description it cached again from the bulk data (StaticMeshBuilder.cpp,
//    GetOrCacheMeshDescription; freed on the game thread, ClearMeshDescriptions took about 24 ms a million triangles, N2) and the bulk data
//    (16-22 ms a page: a free of 100-260 MB). A DDC hit caches no description: the build reads none.
// Measured on Palmsland (2026-12-09, N/report.md): about 26 s a million triangles cold, nearly all the Nanite build, 2.4 s on a DDC hit; the
// process's private memory up by about 1.25 GB a million triangles at the peak.
//
// The mesh's own Nanite fallback (what a view without Nanite, or hardware ray tracing, would draw: neither does in this editor) is capped at
// FFarBakeSettings::FallbackTriangles (FallbackTarget PercentTriangles; the builder keeps at least 64). Built to a relative error, as the road
// tiles' bakes are, it kept 14-21% of a page's triangles (the modules are boxes apart from each other: the DAG's error grows fast and its
// triangles fall slowly), 13-15 MB of video memory a million triangles, and its simplification was 10 of a build's 26 s.
//
// With bStableId the families are taken in a fixed order (the module's path, the bank, the slot) and each family's rows sorted bytewise, so that
// a page makes the same description whatever order the GPU wrote its rows in; the description's hash is then its id, and the same page baked
// again is the same build, from the DDC. Tests: City.FarBakeOrder, City.FarBakeNaniteSettings.
//
// N5 (design 4.3): a page too dense to bake whole is split once its copies have landed (FFarBake::Split): a part a cell of a grid over the
// page (the network's: its building tiles), each describing the rows whose origin falls in its cell from the whole's copies (read back once),
// each a mesh of its own. Test: City.FarBakeCells.
//
// N7 (2026-12-10, the plugin's HLOD cull, CSMeshVisibilityCull.h, done the far view's way: CSCityFarCull.h): once its copies have landed,
// a bake finds which of its rows' triangles any far view sees (Culling) and describes those alone (a triangle sharing a module vertex with
// one seen kept too); what it lands with (LandedTriangles, which a split and the memory estimate go by) is what was seen. The facade
// modules are boxes, most of whose faces lie against a wall, a neighbour or the module's own other boxes: on Palmsland's pages the Nanite
// build took 19-26 s a million triangles, all of them built before. Off (FFarBakeSettings::bCull), or a cull that fails: all kept, as before.
// Tests: City.FarBakeKeep (the description), City.FarCull (the GPU).
#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR
#include "Engine/EngineTypes.h"
#include "Tasks/Task.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/WeakObjectPtr.h"

class AActor;
class UCSGpuInstancedMeshComponent;
class UMaterialInterface;
class UStaticMesh;
struct FMeshDescription;

namespace CSCity
{
class FFacadePage;
struct FFarBakeShared;

// How a page's triangles are culled (N7, CSCityFarCull.h; the far view's CSCity.FarViewCull* console variables).
struct FFarCullSettings
{
	// Directions it is looked at from, each an orthographic view of the page's sphere, spread evenly (by area) over the elevations between
	// these (degrees: below the horizon, a page seen from lower ground or under its own roofs from afar).
	int32 Directions = 128;
	float MinElevation = -15.0f;
	float MaxElevation = 90.0f;
	// Pixels a side of each view (2048: about 0.36 m a pixel on a 512 m page, finer than a screen's pixel where a far view begins).
	int32 Resolution = 2048;
	// What a tick runs on the GPU at most: rows' triangles drawn in a view's pass (two passes a view; a family's pass at least one a tick).
	int64 TrianglesPerTick = 4000000;
};

// What a page's landed rows' triangles the cull saw: a bit a (row, triangle), family after family (Base: each family's first bit, its rows
// as they landed, hidden ones too: never seen), row after row.
struct FFarBakeKeep
{
	TArray<uint32> Bits;
	TArray<int64> Base;
	// A triangle sharing a module vertex with one seen kept too: a sliver no pixel centre fell in, a quad's other half.
	bool bNeighbors = true;

	bool IsSet() const { return Bits.Num() > 0 && Base.Num() > 0; }
	bool Seen(int64 Bit) const { return Bit >= 0 && (Bit >> 5) < Bits.Num() && ((Bits[int32(Bit >> 5)] >> uint32(Bit & 31)) & 1u) != 0u; }
	// The seen triangles of a family's row (NumTriangles its family's), and of every row.
	int32 SeenOfRow(int32 Family, int32 Row, int32 NumTriangles) const;
	int64 SeenTotal() const;
};

// How a page's far mesh is made.
struct FFarBakeSettings
{
	// The mesh's own Nanite fallback: at most this many triangles (the builder keeps at least 64). Below 0: CSMeshBake::NewNaniteMesh's
	// (CSMesh.NaniteFallbackError's relative error).
	int32 FallbackTriangles = 4096;
	// Nanite's TrimRelativeError: no detail finer than this times 1% of the square root of the page's surface is kept (0.1 is about 0.8 m on a
	// 512 m page; on Palmsland's pages every level above the leaves errs more than that, so 0.1 trims nothing).
	float Trim = 0.0f;
	// Families and rows in a fixed order and the description's hash its id (the DDC then has a page baked before); else a new id each time.
	bool bStableId = true;
	// A page with more triangles is not baked (Skipped): its description alone would take GBs.
	int64 MaxTriangles = 8000000;
	// N7: only what a far view sees described (FFarCullSettings). Off unless asked for: the far view sets it (CSCity.FarViewCull), the trial
	// (CSCityFarBakeTrial.cpp) bakes as it did.
	bool bCull = false;
	FFarCullSettings Cull;
};

// The Nanite settings a far mesh of Triangles triangles is built with: From (what CSMeshBake::NewNaniteMesh gave it) with Settings' trim and, unless
// FallbackTriangles is below 0, its fallback cut to that many triangles (all of them for a page with no more).
FMeshNaniteSettings FarBakeNaniteSettings(const FMeshNaniteSettings& From, const FFarBakeSettings& Settings, int64 Triangles);

// One family of a page (a bank, slot and mesh: CSCityFacade.h) as a description is made of it.
struct FFarBakeFamily
{
	// Its place in a stable order: the module's path name, the bank and the slot.
	FString Key;
	// The module: the base mesh's LOD0 as the component holds it (FCSGpuInstancedBaseMesh), its indices from 0, and each triangle's slot of
	// the page's mesh. TangentBasis: two packed snorm8888 a vertex (x, then z with the bitangent's sign in w); TexCoords: NumTexCoordSets a vertex.
	TArray<FVector3f> Positions;
	TArray<uint32> TangentBasis;
	TArray<FVector2f> TexCoords;
	int32 NumTexCoordSets = 1;
	TArray<uint32> Indices;
	TArray<int32> TriangleSlots;
	// The asset's own LOD0 colours, packed ARGB; empty when it has none or they are all white.
	TArray<uint32> Colors;
	// Its component's space in the page's (the first family's component).
	FMatrix44f ToPage = FMatrix44f::Identity;
	// Its live rows as they landed: CS_GPU_INSTANCED_ROW_FLOAT4S float4s each (three rows of rotation and scale, the origin with the random in w,
	// below 0 for a hidden instance; the culling sphere).
	TArray<FVector4f> Rows;
};

struct FFarBakeCounts
{
	int64 Instances = 0;
	int64 Hidden = 0;
	int64 Vertices = 0;
	int64 Triangles = 0;
	// N7: the drawn instances' triangles not kept (no far view saw them, nor one beside them), and the drawn instances with none kept.
	int64 Culled = 0;
	int64 CulledInstances = 0;
};

// A cell of a grid laid over a page's space about its origin (its middle): Cells a side, CellCm each, the first at the page's least x and y.
struct FFarBakeCell
{
	int32 Cells = 0;
	double CellCm = 0.0;
	FIntPoint Cell = FIntPoint::ZeroValue;
};
// The cell of such a grid a family's row is in, by its origin in the page's space; a row outside the grid is in the cell nearest it.
FIntPoint FarBakeCellOf(const FFarBakeFamily& Family, int32 Row, int32 Cells, double CellCm);

// Families' drawn instances (not hidden) put together into Out in the page's space: each instance's module transformed (normals by the inverse
// transpose; a mirrored instance's triangles and tangent frame turned over), a vertex and a vertex instance a module vertex (nothing welded or
// recomputed), a polygon group a slot (Slot_<n>, as CSMeshBake::NewNaniteMesh names its materials), as many UV sets as the most any module has.
// bStable: each family's rows sorted bytewise first, so that the same rows in any order make the same description (the families' own order is
// the caller's). Cell: only the rows in that cell (FarBakeCellOf), the others not counted at all. Keep (N7, set): only the triangles it keeps,
// and only the module vertices they use; a row with none adds nothing. False with nothing to describe, or with more than MaxTriangles
// (bOutTooBig); OutWhy says. Any thread (a worker's, or a test's); Families only read.
bool DescribeFarBake(const TArray<FFarBakeFamily>& Families, int32 NumSlots, bool bStable, int64 MaxTriangles, FMeshDescription& Out, FFarBakeCounts& OutCounts,
	FString& OutWhy, bool& bOutTooBig, const FFarBakeCell* Cell = nullptr, const FFarBakeKeep* Keep = nullptr);

// What a bake took and made.
struct FFarBakeStats
{
	int32 Families = 0;
	int32 FamiliesSkipped = 0;
	int32 Materials = 0;
	FFarBakeCounts Counts;
	// The triangles its copies hold once they have landed, hidden instances too (at most Counts.Triangles': what a caller weighs the memory its
	// description and build would take by, before it begins); culled (N7), those a far view saw.
	int64 LandedTriangles = 0;
	// N7: the triangles its copies held (hidden instances too) before the cull; its views, the ticks it ran on the GPU, its layout on a worker
	// (ms), when it began and ended (FPlatformTime::Seconds); whether it took (else everything was kept: CullWhy says).
	int64 CopiedTriangles = 0;
	int32 CullViews = 0;
	int32 CullTicks = 0;
	double CullLayoutMs = 0.0;
	double CullSec = 0.0;
	double CulledSec = 0.0;
	bool bCulled = false;
	FString CullWhy;
	int64 BulkBytes = 0;
	// Game thread (ms): the page gathered, Build called, the build's end (below 0: the compiler's own pass ended it), the release launched.
	double GatherMs = 0.0;
	double BuildCallMs = 0.0;
	double FinishMs = -1.0;
	double ReleaseCallMs = 0.0;
	// Workers (ms): the description put together, committed, dropped; the source freed (the description the build cached, the bulk data).
	double ExpandMs = 0.0;
	double CommitMs = 0.0;
	double DropMs = 0.0;
	double ReleaseMs = 0.0;
	// When (FPlatformTime::Seconds) it started, its copies landed, its description began and ended, its build began, its worker was done, it was
	// built (drawable) and its source freed.
	double StartSec = 0.0;
	double LandedSec = 0.0;
	double DescribeSec = 0.0;
	double DescribedSec = 0.0;
	double BuildSec = 0.0;
	double WorkerDoneSec = 0.0;
	double BuiltSec = 0.0;
	double ReleasedSec = 0.0;
	// The fallback's share of the triangles the build was asked for (below 0: a relative error instead).
	float FallbackPercent = -1.0f;
	// What the build made: Nanite's clusters and the triangles it kept (after trim), its root pages (and their size on the GPU), streaming pages
	// (their data wherever it is, what of it the mesh holds in memory: in the editor the build drops it once it is in the DDC), hierarchy, and
	// the fallback mesh.
	uint32 Clusters = 0;
	uint32 KeptTriangles = 0;
	uint32 RootPages = 0;
	int64 RootBytes = 0;
	int64 RootGpuBytes = 0;
	int32 StreamingPages = 0;
	int64 StreamableBytes = 0;
	int64 StreamableInMemory = 0;
	bool bStreamingInDdc = false;
	int64 HierarchyBytes = 0;
	int32 FallbackTriangles = 0;
	int64 FallbackBytes = 0;

	// What stays in video memory while the mesh is drawn (Nanite's streaming pool aside): the fallback's buffers, the root pages, the hierarchy.
	int64 ResidentBytes() const { return FallbackBytes + RootGpuBytes + HierarchyBytes; }
};

class FFarBake
{
public:
	enum class EStage : uint8 { Copying, Culling, Landed, Describing, Compiling, Built, Releasing, Done, Failed, Skipped };

	FFarBake();
	// Waits for its workers: they fill and free the mesh it holds.
	~FFarBake();
	FFarBake(const FFarBake&) = delete;
	FFarBake& operator=(const FFarBake&) = delete;

	// Game thread, once a bake (a new page, a new FFarBake): Page's families as its components hold them now, their rows' copies queued; the
	// mesh (Name, made unique, in the transient package) made. False when there is nothing to bake (Skipped; GetWhy says).
	bool Start(const FFacadePage& Page, const FFarBakeSettings& InSettings, const FString& Name);
	// Game thread, once a tick: on as far as it goes without waiting (its copies may land and its description begin in the same call).
	// bMayDescribe: a landed page may begin its description (the caller paces the bakes by IsBusy: one from its description's start to its
	// source freed holds its description's memory, then the build's). bMayCull (N7): its cull may draw its next views this tick (the far
	// view lets one bake a tick, WantsCullStep); its bits on their way back are polled whatever it says. A described bake hands its mesh to
	// the compiler once CSMeshBake::MayLaunchBuild lets it.
	EStage Tick(bool bMayDescribe, bool bMayCull = true);
	// N7, game thread: its cull laid out with views left to draw (a step of it wanted this tick).
	bool WantsCullStep() const;
	// Game thread: the build's end now if its worker is done (else the next Tick, or the compiler's own pass, gets there).
	void TryFinish();
	// Game thread: a bake whose description has not begun ends (Failed, InWhy; its cull, N7, dropped where it is); false once its workers have
	// it (it goes on to its end).
	bool Abandon(const FString& InWhy);
	// Game thread: its result is not wanted. Not begun its description: it ends now (Failed). Else it goes on, with no build if that has not
	// begun (the description's bulk data freed on a worker instead), its source freed as ever, and ends Failed, its mesh let go. Its caller keeps
	// ticking it to its end rather than destroying it: the destructor waits for its workers (seconds while it describes).
	void Void();
	// N5, game thread: a landed bake (its copies on the CPU, its description not begun) as parts, one a cell of a grid of Cells a side, CellCm
	// each, over the page's space (FFarBakeCell, FarBakeCellOf): each landed already, describing only its cell's rows from this bake's copies, with
	// a mesh of its own (Name_C<x>_<y>, its materials this one's), its stats this one's but for its landed triangles; a cell with no row has
	// none. With two parts or more this bake ends (Skipped: "split") and they go on in its place; else none is made and it goes on as it was.
	TArray<TUniquePtr<FFarBake>> Split(int32 Cells, double CellCm, const FString& Name);

	EStage Stage() const { return Current; }
	// Its copies on their way back, or being culled (N7), or landed: what a far view lets one page at a time be.
	bool IsLanding() const { return Current == EStage::Copying || Current == EStage::Culling || Current == EStage::Landed; }
	// From its description's start to its source freed: its description's memory, then the build's (N2: the build's end is not the end of it;
	// counted to the release, a page landing as another releases did not begin beside it).
	bool IsBusy() const { return Current == EStage::Describing || Current == EStage::Compiling || Current == EStage::Built || Current == EStage::Releasing; }
	// Its mesh built (its source may still be being freed: draw it once Done).
	bool IsBuilt() const { return Current == EStage::Releasing || Current == EStage::Done; }
	bool IsFinished() const { return Current == EStage::Done || Current == EStage::Failed || Current == EStage::Skipped; }
	bool IsVoided() const { return bVoided; }
	// Ended with nothing to draw (no family with rows to copy, or no live instance among them: Skipped, or Failed): the page, or the part's cell,
	// draws nothing. A part of a split bake (Split), and its cell ((-1, -1) for a whole page's).
	bool IsEmpty() const { return bEmpty; }
	bool IsPart() const { return Cell.Cells > 0; }
	FIntPoint GetCell() const { return Cell.Cells > 0 ? Cell.Cell : FIntPoint(-1, -1); }
	UStaticMesh* GetMesh() const { return Mesh.Get(); }
	// The page's space (its first family's component: the page's origin, unturned), where its mesh goes.
	const FTransform& GetSpace() const { return Space; }
	// The actor the page's components belong to, and the components as gathered.
	AActor* GetOwner() const { return Owner.Get(); }
	const TArray<TWeakObjectPtr<UCSGpuInstancedMeshComponent>>& GetPageComponents() const { return PageComponents; }
	const FString& GetWhy() const { return Why; }
	const FFarBakeStats& GetStats() const { return Stats; }
	static const TCHAR* StageName(EStage Stage);

private:
	void Gather(const FFacadePage& Page, TArray<UMaterialInterface*>& OutMaterials);
	// N7: its copies landed: the cull laid out on a worker (Culling), stepped on the GPU a tick (TickCull), then Land; or landed as they are.
	void StartCull();
	void TickCull(bool bMayStep);
	void Land();
	void StartBuild();
	void Complete();
	// What the mesh's source holds freed on a worker (Releasing); once it is, the bake ends: Done, or Failed with FailAfterRelease.
	void ReleaseSource();
	void End(EStage Stage, const FString& InWhy);

	FFarBakeSettings Settings;
	TSharedPtr<FFarBakeShared, ESPMode::ThreadSafe> Shared;
	TStrongObjectPtr<UStaticMesh> Mesh;
	FTransform Space = FTransform::Identity;
	TWeakObjectPtr<AActor> Owner;
	TArray<TWeakObjectPtr<UCSGpuInstancedMeshComponent>> PageComponents;
	UE::Tasks::FTask CullTask;
	UE::Tasks::FTask DescribeTask;
	UE::Tasks::FTask ReleaseTask;
	EStage Current = EStage::Skipped;
	FString Why;
	FFarBakeStats Stats;
	bool bVoided = false;
	bool bEmpty = false;
	// A part's cell (Cells 0: a whole page's bake).
	FFarBakeCell Cell;
	// Set when the bake is to end Failed once its source is freed (made void, or a build with no Nanite data).
	FString FailAfterRelease;
};
}
#endif
