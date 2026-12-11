// The editor's outline boxes over a road network's batch plots (CityEditGpu wave 8 H8, 2026-11-23). The user: 「Rebuild 时整网重排 并且追加边界
// 提示，使用方框+透明材质根据屏幕深度做渐隐。传输鼠标位置给 mesh customdata 仅在靠近的时候出现。」; the boundary: 「每块地块 / 楼的外框」.
//
// What is drawn (the network's LotHints, FCSCityLotHintSettings)
//  - A box over every piece of the plots' current set (CSCityLotsGpu.h): the box round its corners in its own frame, along its front (its
//    building's +X) and towards its road, so that a slanted back's deepest side bounds it; from the lowest ground under its plinth (its base less
//    the most its seat's drop plane falls within its Width by Depth rectangle) to its building's top (Base + Height, no lower than
//    LotHintMinHeight).
//  - Not drawn: air blocks (CSCityAirLotsGpu.h: laid out in each scan's graph, no standing set of them on the GPU), hand-placed buildings and the
//    streets' plots (laid out on the CPU).
//  - Near the mouse only, in the level viewport the mouse is over (perspective; orthographic ones too with bOrthographic), in editor worlds only
//    (not PIE, games, previews or commandlets); with bOnlySelected only while the network, or an actor under it, is selected.
//  - The materials (M_CityLotHint additive, M_CityLotHintTranslucent; Scripts/CS2Road/MakeLotHintMaterial.py): unlit, both sides, no depth test.
//    The vertex shader finds the point under the cursor (the ray through it projected back onto the view, the scene depth read there) and how far
//    each box's footprint lies from it; a box past Radius is folded onto its origin by its world position offset, so nothing of it is
//    rasterised and the translucent overdraw stays with the few boxes near the mouse; in a view whose camera is not the one the cursor was taken
//    in (another viewport, a capture) every box is folded. The pixel shader draws faint faces and edges a constant number of pixels wide, fades a
//    box in as its footprint comes from Radius to half of it, and fades what lies behind what is drawn by how far behind (PixelDepth -
//    SceneDepth over Fade).
//
// How
//  - One UCSGpuInstancedMeshComponent a network, made on the network itself (never saved, copied, selected, outlined or undone; out of
//    navigation, shadows, Lumen, distance fields, ray tracing and scene captures); its base mesh a unit box given as GPU data, so never the
//    Nanite path, which draws no translucency. It stands at the plots' frame's origin, its transform absolute: its rows hold the plots' own floats.
//  - The rows: LotHintsWriteCS (CSCityLotHints.usf), a thread a piece of the current set as the render thread has it then (FLotsCurrentSet),
//    the boxes packed by an atomic, their count left on the GPU for the component's cull (which clamps it to the capacity). Written when plots land
//    (LandLots calls UpdateLotHints: a render command, behind the derive that wrote them), when the hints come on and when the pick moves on.
//  - The capacity: the layout's rows (FLotsGpu::NumRows, fixed for a whole layout's life, a base row's pieces at most LotPieces) x LotPieces in
//    whole 4096s, no more than CSCity.LotHintsCap (wave 12 D4, 2026-12-08; the design the user approved, D/design.md 9.1: 「提示框容量封顶，只画
//    相机附近的」): set when a whole layout (a new FLotsGpu::BaseSerial) first lands or the cap changes, kept while it needs no more, at least
//    half and within the cap. Making the rows (a render command waited for) and handing them to the component (its first rows or a new capacity
//    rebuild its GPU mesh: about four flushes) are the hints' only waits: at a whole layout's landing (the first build, the plots' settings,
//    Batch Buildings on, the tile size, the network moved, Rebuild's relayout), when the hints come on or when the cap is changed, never in a
//    drag or a stroke, whose landings keep the layout.
//  - Past the cap (more pieces than the rows hold): the write picks, the nearest first and the rest counted; under it, what is drawn is what
//    was drawn before, bit for bit. Every piece is keyed by the squared distance of its box's middle from the focus (the camera of the
//    view the mouse is in, on the ground plane; with the mouse in none, where it was last; at first, a level viewport's camera), the key the
//    capacity falls at found from a two-level histogram of the keys' bits (LotHintsPickCS), and the boxes nearer than it written, and of those
//    as near as it as many as there is room for (the first to take a ticket): exactly the capacity's nearest, the atomics choosing only among
//    those as near as the cut. The rest are left out and counted. When every box keyed fits, every one is written.
//  - Under the cap the boxes are the same, bit for bit, as before it: the same entry and the same code work out a box whether it is keyed,
//    picked or written as it always was (the key is not precise, which would reach back into the box's middle); with the pick's modes pinned to
//    a plain write it compiles to the old code (Saved/CityEditGpu_Wave12/D/Shaders/D4/dxc/check_d4.sh).
//  - The pick's words come back without a wait (CSCityLotHints_Poll on the render thread, asked each tick till they are in; a write with no pick
//    settles at once): the boxes keyed, those left out (told once in the log) and how far the cut is. The pick follows the camera: once it has
//    gone a quarter of the way from where the last write measured to the farthest box kept (a metre at least), the boxes are written again from
//    where it is now.
//  - The mouse: each tick of the network (TickWork calls TickLotHints), the ray through the cursor of the viewport the mouse is over (a scene view
//    of it made and the cursor deprojected only when the mouse, the viewport or its camera moved), with the settings, into the component's custom
//    primitive data (LotHintData), written only when it changed: Scene->UpdateCustomPrimitiveData, no render state made again, nothing dirtied,
//    nothing waits. The camera is the view's as the network ticked, a frame before the viewport moves it: a camera moving more than a metre a frame
//    shows no boxes until it slows.
//  - Gone (hints off, Batch Buildings off, the plots gone with the content, a world that shows none): the component without a wait (its GPU mesh
//    handed to the render thread, CSRoad::DestroyDecalComponent), the rows with the hints' state on the render thread.
//
// Numbers (estimates, not measured): a box 80 B of rows and 4 B of the cull's, NumRows x 3 of them up to the cap (Palmsland: ~60 k rows, ~15 MB;
// the cap's 262144 boxes ~21 MiB, where the whole playable area's ~3.8 M pieces would take ~0.32 GB). The write, a thread a piece when plots
// land: ~0.05 ms. The pick, past the cap: three passes over the pieces (key, low count, write) and two one-group ones, 4 B a piece and 512 KiB
// while it runs (~15 MB over the whole playable area). Each frame: the component's cull over its capacity, the boxes in view through the vertex
// shader (24 vertices, a depth read each), the pixel shader only for the boxes near the mouse. Nothing with the hints off.
// Tests: City.LotHintsBoxes, City.LotHintsDragNoWait, City.LotHintsCursor, City.LotHintsEditorOnly, City.LotHintsCap.
#pragma once

#include "CoreMinimal.h"
#include "UObject/WeakObjectPtr.h"

#if WITH_EDITOR

class UMaterialInterface;
class UWorld;

namespace CSCity
{
class FLotsGpu;

// The custom primitive data the hints' materials read (five float4s; Scripts/CS2Road/MakeLotHintMaterial.py).
namespace LotHintData
{
constexpr int32 Camera = 0;        // 3: the camera of the view the cursor was taken in (world cm)
constexpr int32 Radius = 3;        // cm; 0: no boxes
constexpr int32 Ray = 4;           // 3: the ray through the cursor (unit)
constexpr int32 Fade = 7;          // cm behind what is drawn a box's surface fades out over
constexpr int32 Origin = 8;        // 3: where the ray starts (world cm): the camera in perspective, the cursor's point in orthographic views
constexpr int32 EdgeWidth = 11;    // pixels
constexpr int32 Color = 12;        // 3
constexpr int32 FaceOpacity = 15;
constexpr int32 EdgeOpacity = 16;
constexpr int32 Count = 20;
}

// No box lower than this (cm).
inline constexpr double LotHintMinHeight = 100.0;

// The mouse as the hints take it: the camera of the view it is in and the ray through the cursor (world).
struct FLotHintCursor
{
	bool bValid = false;
	FVector Camera = FVector::ZeroVector;
	FVector Origin = FVector::ZeroVector;
	FVector Ray = FVector(0.0, 0.0, -1.0);
};

// Whether a world shows hints: an editor world (not PIE, a game or a preview), outside commandlets.
bool LotHintsWorld(const UWorld* World);

// One network's hints (game thread; the rows are the render thread's).
class FLotHints
{
public:
	FLotHints();
	~FLotHints();

	// The rows and their counter, made on the render thread and read there by every write (CSCityLotHints.cpp).
	struct FGpu;
	TSharedPtr<FGpu, ESPMode::ThreadSafe> Gpu;

	// The whole layout the rows were last fitted to (FLotsGpu::BaseSerial; 0: none), the cap they were fitted under (CSCity.LotHintsCap; 0: none)
	// and the boxes they hold.
	uint32 FittedFor = 0;
	uint32 FittedCap = 0;
	uint32 Capacity = 0;
	// The pick (past the cap): where it measures from (world xy; bFocused: set once), the writes sent and where the last measured from; the last
	// write whose report is in, and what it said: the boxes keyed and left out, how far from where it measured every box was kept (cm; none cut:
	// the largest double).
	FVector2D Focus = FVector2D::ZeroVector;
	bool bFocused = false;
	uint32 Writes = 0;
	FVector2D SentFocus = FVector2D::ZeroVector;
	uint32 Reported = 0;
	uint32 Keyed = 0;
	uint32 LeftOut = 0;
	double Reach = TNumericLimits<double>::Max();
	// Tests: how many times the pick followed the camera.
	int32 Refocuses = 0;
	// Where the component stands (the plots' frame's origin) and the bounds it was given (about it).
	FVector2D Origin = FVector2D::ZeroVector;
	FBox Bounds = FBox(ForceInit);
	// The materials of the two blends, once loaded.
	TWeakObjectPtr<UMaterialInterface> Materials[2];
	// What was last written into the component's custom primitive data.
	float Written[LotHintData::Count] = {};
	bool bWritten = false;
	// The viewport the cursor was last taken from as it was then, and what was found (made again only when any of it moved).
	struct FView
	{
		const void* Client = nullptr;
		FIntPoint Mouse = FIntPoint(-1, -1);
		FIntPoint Size = FIntPoint::ZeroValue;
		FVector Location = FVector::ZeroVector;
		FRotator Rotation = FRotator::ZeroRotator;
		float Fov = 0.0f;
		float OrthoZoom = 0.0f;
		FLotHintCursor Cursor;
	} View;
	// Tests: a cursor taken in place of the mouse's; how many times the cursor was written and rows handed to the component.
	TOptional<FLotHintCursor> TestCursor;
	int32 CursorWrites = 0;
	int32 Handovers = 0;
	// Told once: boxes left out past the cap, no material.
	bool bToldCap = false;
	bool bToldMaterial = false;
};

// The ray through the cursor of the level viewport of World the mouse is over (perspective; orthographic too with bOrthographic). View: the one
// found last, asked again only when the mouse, the viewport or its camera moved. False: the mouse is over none.
bool LotHintCursorOf(const UWorld* World, bool bOrthographic, FLotHints::FView& View, FLotHintCursor& Out);
}

#endif
