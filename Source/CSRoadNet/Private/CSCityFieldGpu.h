// The city field's layers kept on the GPU, a 64 m page at a time in slots of a pool (CityEditGpu A1, G1, G4; CityEditGpu_Plan.md 3.4):
// the terraces' 0.5 m cells (CSCityTerraceGpu.h), the 4 m field's three byte layers (FFieldResident: its cells, building styles and heights),
// the ground props' three floats a cell, kept as a float4 (FPropResident, CSCityFieldProps.h), (CityEditGpu wave 8 L8) the four building
// maps, a 32-bit word a cell (FBuildingMapsResident, CSCityFieldBuildingMaps.h), and (CityBitmapLayout step 3) the building bitmap, a byte a
// 1 m cell (FBuildingBitmapResident, CSCityFieldBuildingBitmap.h). The brush and the box tools write them
// there (CSCityFieldBrush.usf); the CPU's copy, ACSCityFieldActor's pages, follows by readback and serves saving, undo and the readers that
// are still on the CPU.
//
// A pool holds pages in slots, a buffer a layer. A copy is a table over the pages' entries (a slot + 1; for the terraces also a page all one
// level in the entry itself) made with the pool's buffers as they then are: the passes bind a copy, and a copy held reads the same cells
// whatever is written after it. So a slot a held copy reads is never written: a page written again goes into a free slot (no held copy,
// no entry and no stroke reads it), and with none free the pool grows into a bigger one, on the GPU, every slot copied over; the copies
// made before keep the old one.
//
// A stroke (ACSCityFieldActor::PaintDab): each dab is one pass. The CPU finds the pages the dab reaches, gives each a slot of the stroke's
// the first time (the pass copies the page's cells into it first) and lists them; the pass writes the dab's cells, the same rule as the
// CPU's loop had (a cell whose middle is within the radius), in floats relative to each page's corner. Nothing else sees the stroke's slots
// until it ends (EndStroke): then they become the pages' entries. A box tool (Set...InBox, Erase Box) is a stroke of one dab of its own, a
// pass a layer, whose cells are those of the box by the rule each tool's CPU loop had (FPageDab::EShape::Box): its cells First .. Last (the
// 4 m field's and the props': the cells the box's corners are in and all between; the terraces': the cells whose middles lie in it).
// CityEditGpu B4 (wave 4 W): the terraces' last two writes on the CPU are such strokes too (EShape::Polygon, SetTerraceInPolygon; EShape::Fill,
// FillEmptyTerraceCells), by the rules their CPU loops had; the polygon's in floats (a cell whose middle lies within a float's rounding of a
// side may come out the other way than the CPU's doubles had it: the GPU's is the field's, CityEditGpu_Plan.md 3.4).
//
// CityEditGpu G4: what a stroke wrote comes back to the CPU once, at its end (ReadStroke: one readback of all its slots); a reader that
// cannot wait for the end (EnsureCpuCopy in the middle of a stroke) reads what it has so far back the same way, at most once a dab. The map
// shows the stroke meanwhile from the pages themselves (DrawMapPreview, CSCityFieldMap.usf): every frame something changed, passes write
// two meshes the map's own proxy draws (CollectMapPreview; the fills, a quad a run of cells of one colour a row; the terraces' edges, a strip
// a run of cell sides between two levels), which nothing reads back. The fills are drawn as the map draws its own tiles: the same material
// (the engine's debug mesh material, coloured), a draw a colour, at the map's height, in its depth group (CityEditGpu G4, 11-19: drawn over
// everything before, so that a stroke's pages showed a tinted square the map then never had); the edges over everything, as the map's
// lines, in M_CityFieldMap (the debug mesh material without it). The terraces have edges and no fills (the user, 2026-12-07: the map draws
// no fill for them, the ground's mesh drawing their levels; ACSCityFieldActor::MapSets): their palette is empty, and DrawMapPreview decides
// the fills and the edges each on its own. Numbers: a terrace page may take 1024 edges, a 4 m, props or building map page 256 fills, a
// building bitmap page 2048 (half the runs its 4096 cells could make: a drawn building's rows are a run or two each); the meshes have room
// for 16384 quads each at first, at most 2^17 (more are dropped from the preview, never from the pages); an edge is 15 cm wide, 10 cm over
// the higher level's top.
//
// Nothing on a stroke's way waits for the render thread (CityEditGpu G4, 11-19: a stroke whose preview grew flushed 4 to 5 times, one of
// them 411 ms on the editor's first stroke, behind a compute pipeline made cold): the meshes grow on the render thread, the draws enqueued
// after it using them; and the compute pipelines a stroke uses are made in the background when the first field registers
// (WarmFieldPipelines).
#pragma once

#include "CoreMinimal.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"

#include <atomic>

class FMaterialRenderProxy;
class FMeshElementCollector;
class FRHIGPUBufferReadback;
struct FCSCityFieldPage;

namespace CSCity
{
class FFacadeFieldGpu;

// The pools, which a readback and the map's preview tell apart (CityEditGpu wave 8 L8: the four building maps', a word a cell,
// CSCityFieldBuildingMaps.h; CityBitmapLayout step 3: the building bitmap's, a byte a 1 m cell, CSCityFieldBuildingBitmap.h).
enum class EPageKind : uint8
{
	Field,
	Terrace,
	Props,
	Building,
	Bitmap,
};
inline constexpr int32 NumPageKinds = 5;

// A pool's buffers, a layer each (render thread, once the command that makes them has run).
class FPagePoolBuffers
{
public:
	TArray<TRefCountPtr<FRDGPooledBuffer>> Layers;
};

// Pages read back: the layers read of each, row by row, in the order of Pages.
class FPageReadback
{
public:
	~FPageReadback();
	EPageKind Kind = EPageKind::Field;
	TArray<FIntPoint> Pages;
	int32 Layers = 1;
	int32 Words = 0;
	// Pages x Layers x Words, once read (State 1).
	TArray<uint32> Data;
	// 0 on its way, 1 read, 2 could not be read.
	std::atomic<int32> State { 0 };
	// Render thread.
	FRHIGPUBufferReadback* Readback = nullptr;
	// Render thread: read, if it is back. Whether it is no longer on its way (with bWait, always: after the GPU has gone idle, one not
	// back by then is given up on, State 2).
	bool Look(bool bWait);
};

// What a dab writes (CSCityFieldBrush.usf): in Layer, the cells that are its (a disc's: whose middle is within Radius of Centre, world cm; a
// box's: First to Last, the pool's cells, both in). A pool of bits (FieldDabCS): the bits of Mask of each, set to Value's. A pool of floats
// (PropDabCS): FloatValue, hard; or, Soft cm > 0 (a disc only), faded over Soft in from the radius as far as the most the stroke has given.
// CityEditGpu B4 (wave 4 W), pools of bits only: a polygon's cells (First to Last the cells round it), those whose middles are inside Points (in
// cells from First) by the crossings of a ray along +X, set as a box's are; a fill's, First to Last, each given its own value in Fill (row by row
// over them; the pool's empty cell value where none is given), which it takes only where it holds the empty value (the terraces: no terrace).
// A fill reaches only the pages it gives a cell of a value to. Fill is read while Dab runs, not kept. A polygon of more than MaxPoints corners
// is not written (logged: the shader's DAB_MAX_POINTS, the GPU rules of 2026-11-24).
struct FPageDab
{
	static constexpr int32 MaxPoints = 4096;
	enum class EShape : uint8 { Disc, Box, Polygon, Fill };
	EShape Shape = EShape::Disc;
	FVector2D Centre = FVector2D::ZeroVector;
	double Radius = 0.0;
	FIntPoint First = FIntPoint::ZeroValue;
	FIntPoint Last = FIntPoint::ZeroValue;
	int32 Layer = 0;
	uint32 Mask = 0;
	uint32 Value = 0;
	float FloatValue = -1.0f;
	double Soft = 0.0;
	TArray<FVector2f> Points;
	TConstArrayView<int16> Fill;
};

class FPagePool
{
public:
	struct FConfig
	{
		int32 Layers = 1;
		// Cells a side of a page, a cell's bits (16, 8, or 128 for the props' four floats), a cell's side (cm).
		int32 Side = 0;
		int32 Bits = 0;
		double CellCm = 0.0;
		// A word of a page there is none of.
		uint32 Empty = 0;
		// An entry may be a page all one value: TerraceUniformEntry and the value.
		bool bUniform = false;
		// A cell is a float4, written by PropDabCS (the props: layer 0 the cells, 1 the stroke's weights).
		bool bFloat = false;
		// The buffers' structured stride (bytes): 4 a word, 16 a float4 (so that a pass binds the props' cells as float4s).
		int32 Stride = 4;
		// The layers a readback takes (the first ones; 0: all).
		int32 ReadLayers = 0;
		const TCHAR* Name = TEXT("CSCityPages");
		int32 Words() const { return Side * Side * Bits / 32; }
		int32 LayersRead() const { return ReadLayers > 0 ? FMath::Min(ReadLayers, Layers) : Layers; }
	};
	explicit FPagePool(const FConfig& InConfig) : Config(InConfig) {}

	const FConfig Config;
	// Each page's entry (above); no entry, no page.
	TMap<FIntPoint, uint32> Entries;
	// The buffers now (commands enqueued from here on use them).
	TSharedPtr<FPagePoolBuffers> Buffers;
	int32 Capacity = 0;
	// Since the last copy: pages given slots of their own, and whether the pool grew (for tests).
	int32 Written = 0;
	bool bGrew = false;

	// Slots for Need pages more: those no copy held, no entry, no stroke and nothing in Also (other entries over the same pool) reads;
	// the pool grows first when there are too few.
	void BeginSlots(int32 Need, const TMap<FIntPoint, uint32>* Also = nullptr);
	int32 AllocateSlot();
	// Pages' words (Layers x Words each, page after page) written into their slots.
	void Upload(const TArray<int32>& Slots, TArray<uint32> Words);
	// The table over the entries (Over taken over them where it has a page; CityEditGpu B4, wave 5 X: bWithStroke, a stroke's slots over those
	// of the pages it has reached, as View reads them), and the slots it reads.
	struct FTable
	{
		FIntPoint First = FIntPoint::ZeroValue;
		FIntPoint Size = FIntPoint::ZeroValue;
		TArray<uint32> Words;
		TArray<int32> Slots;
	};
	FTable MakeTable(const TMap<FIntPoint, uint32>* Over = nullptr, bool bWithStroke = false) const;
	// CityEditGpu B4 (wave 5 X): the pages there are as View reads them: those with an entry and those a stroke on has reached.
	TArray<FIntPoint> ViewedPages() const;
	// A copy made of Table: its slots stay taken while IsHeld.
	void Hold(TFunction<bool()> IsHeld, TArray<int32> Slots);

	// A stroke (above): a dab of it, and its end. Dab says whether it reached a page it changes (OutReached: those it reached); Also as for
	// BeginSlots.
	bool IsStroke() const { return bStroke; }
	bool Dab(const FPageDab& Dab, const TMap<FIntPoint, uint32>* Also = nullptr, TArray<FIntPoint>* OutReached = nullptr);
	// CityEditGpu G4: what the stroke on has written so far, every page of it, read back (the layers Config reads); null with none. Whether
	// that was read since its last dab that wrote.
	TSharedPtr<FPageReadback> ReadStroke(EPageKind Kind);
	bool IsStrokeRead() const { return ReadDabs == StrokeDabs; }
	// The stroke's slots made its pages' entries; the pages, none if it wrote none.
	TArray<FIntPoint> EndStroke();
	// CityEditGpu G4: how a page reads now, as the map's preview reads it: the stroke's slot + 1 where the stroke has one, else its entry
	// (0: none).
	uint32 View(const FIntPoint& Key) const;

private:
	struct FHolder
	{
		TFunction<bool()> IsHeld;
		TArray<int32> Slots;
	};
	TArray<FHolder> Holders;
	TBitArray<> Taken;
	int32 NextFree = 0;
	TMap<FIntPoint, int32> Stroke;
	bool bStroke = false;
	// The stroke's dabs that wrote, and how many of them the last ReadStroke had.
	int32 StrokeDabs = 0;
	int32 ReadDabs = 0;
	void Grow(int32 NewCapacity);
};

// The 4 m field on the GPU (above): three byte layers a page of 16 x 16 cells, 256 bytes a layer, laid out as FFacadeFieldGpu's pages so that
// the facade, ground and ground prop passes read its copies as they read the old whole-field upload: the cells (Pages), the building styles
// (Styles) and the heights, which no pass reads (the brush writes them, and they come back with the rest).
class FFieldResident
{
public:
	FFieldResident();
	FPagePool Pool;
	// The CPU copy of a page changed (an edit there, not a stroke; or the page went), or of every page (a load, an undo, a clear): written
	// again from it (or its entry dropped) at the next copy, or before the next stroke builds on it (Sync).
	void Touch(const FIntPoint& Page) { Dirty.Add(Page); }
	void TouchAll() { bAll = true; }
	bool HasCpuChanges() const { return bAll || Dirty.Num() > 0; }
	void Republish() { bPublish = true; }
	// What changed on the CPU written into the pool (Pages: the CPU's copy, which must have caught up with the GPU), without a copy: a
	// stroke's first dab does it, so that the stroke builds on it.
	void Sync(const TMap<FIntPoint, FCSCityFieldPage>& Pages);
	// The copy of the pages as they are: the last one while a stroke is on or nothing changed. Null with no page.
	TSharedPtr<FFacadeFieldGpu> Update(const TMap<FIntPoint, FCSCityFieldPage>& Pages);
	TSharedPtr<FFacadeFieldGpu> Latest;
	// What the last copy made took, for tests, as FTerraceResident's: pages given slots of their own since the one before (by a stroke or
	// written from the CPU), whether the pool grew, and the pool's slots.
	int32 LastWritten = 0;
	bool bLastNewPool = false;
	int32 Capacity = 0;

private:
	TSet<FIntPoint> Dirty;
	bool bAll = true;
	bool bPublish = false;
};

// CityEditGpu G4: the map's preview of a stroke (above). A page of it: its views of the pool (FPagePool::View): its own and, for the
// terraces' edges, its left, right, lower and upper neighbours'; whether the pages beyond its right and upper sides are the preview's too.
struct FMapPreviewPage
{
	FIntPoint Key = FIntPoint::ZeroValue;
	uint32 Views[5] = {};
	bool bRight = false;
	bool bUp = false;
};

// One of the preview's two meshes (CSCityFieldGpu.cpp): its vertex streams, its colours' draws and the vertex factory over them.
class FMapPreviewMesh;

// The preview's meshes (above), the fills and the terraces' edges: made, grown and written on the render thread, and drawn there by the map's
// proxy; the game thread only enqueues what does it. Let go of on the render thread, wherever the last reference goes.
class FMapPreviewGpu
{
public:
	FMapPreviewGpu();
	~FMapPreviewGpu();
	// Game thread: the quads each mesh was last made to hold (GrowMapPreview).
	uint32 AskedFills = 0;
	uint32 AskedEdges = 0;
	// Render thread: the meshes (null before the first grow), and whether the last draw had pages.
	TUniquePtr<FMapPreviewMesh> Fills;
	TUniquePtr<FMapPreviewMesh> Edges;
	bool bDrawn = false;
};

// What the preview draws: the pool's kind and the layer it colours (the 4 m field: 0 cells, 1 building styles, 2 heights; the props: 0
// type, 1 density, 2 dirt; the building maps: the byte of a cell's word, CSCityFieldBuildingMaps.h; the building bitmap: 0, its one byte
// layer), the colours the map draws its tiles in (each a draw of the fills) and each value's place among them (a 4 m byte's, a building
// map's or the building bitmap's; a prop layer's sixteen tags or eleven tenths; MapNoSlot: not drawn; none at all for the terraces, which
// have no fills), the pages, the fills' height (the map's), the terraces' step and the edges' width (cm).
struct FMapPreviewDraw
{
	EPageKind Kind = EPageKind::Field;
	int32 Layer = 0;
	TArray<FColor> Palette;
	TArray<uint32> Slots;
	TArray<FMapPreviewPage> Pages;
	float FillZ = 0.0f;
	float Step = 75.0f;
	float EdgeWidth = 15.0f;
};

// A value the map does not draw.
inline constexpr uint32 MapNoSlot = 0xFFFFFFFFu;
// The quads each page of a kind may take in a mesh of the preview (above), the room a mesh has at first and the most it grows to, and the
// colours a mesh draws at most (a 4 m byte's 256).
inline constexpr uint32 MapPreviewTerraceQuads = 1024;
inline constexpr uint32 MapPreviewFieldQuads = 256;
inline constexpr uint32 MapPreviewBitmapQuads = 2048;
inline constexpr uint32 MapPreviewFirstQuads = 16384;
inline constexpr uint32 MapPreviewMostQuads = 1u << 17;
inline constexpr uint32 MapPreviewMostColors = 256;
// The page side the preview's pages are (cm): every pool's pages are the same 64 m squares.
inline constexpr double MapPreviewPageCm = 6400.0;

// Game thread: Gpu's meshes made to hold Fills and Edges quads (rounded up to powers of two, from MapPreviewFirstQuads to
// MapPreviewMostQuads; never smaller), on the render thread: nothing waits, and the draws enqueued after it use them. Whether one grew.
bool GrowMapPreview(const TSharedRef<FMapPreviewGpu>& Gpu, uint32 Fills, uint32 Edges);
// Game thread: the passes enqueued, writing the preview's meshes from Pool as it is when they run (no page: none drawn).
void DrawMapPreview(const TSharedRef<FMapPreviewGpu>& Gpu, const FPagePool& Pool, const FMapPreviewDraw& Draw);
// Render thread (the map's proxy, CSCityFieldActor.cpp): the preview's draws for a view, as the map's tiles are drawn: the fills a colour a
// draw in FillMaterial coloured (the map's), the edges in EdgeMaterial, white.
void CollectMapPreview(const FMapPreviewGpu& Gpu, int32 ViewIndex, FMeshElementCollector& Collector, const FMaterialRenderProxy* FillMaterial, const FMaterialRenderProxy* EdgeMaterial);
// Game thread, once a process (a field registering in an editor): the compute pipelines a stroke and its preview use made in the
// background, nothing waiting for them.
void WarmFieldPipelines();
// Tests: the quads a mesh holds now (it waits for the GPU), each its box (world cm), height and colour, colour after colour.
struct FMapPreviewQuad
{
	FVector2D Min = FVector2D::ZeroVector;
	FVector2D Max = FVector2D::ZeroVector;
	double Z = 0.0;
	FColor Color;
};
TArray<FMapPreviewQuad> ReadMapPreviewForTest(const TSharedPtr<FMapPreviewGpu>& Gpu, bool bEdges);

// Render thread: words uploaded into a structured buffer of their own (one zero word with none), which a copy may read from.
FRDGBufferRef UploadPageWords(FRDGBuilder& GraphBuilder, const TArray<uint32>& Words, const TCHAR* Name);

// Tests: a copy of the 4 m field read back with the heights from the pool now (read it before the pool changes again), each page's three
// layers, 256 bytes each: cells, styles, heights.
TMap<FIntPoint, TArray<uint8>> ReadFieldForTest(const FFieldResident& Resident, const TSharedPtr<FFacadeFieldGpu>& Copy);
// Tests: pooled buffers read back as words (it waits for the GPU); a null one, none.
TArray<TArray<uint32>> ReadBuffersForTest(const TArray<TRefCountPtr<FRDGPooledBuffer>>& Buffers);
}
