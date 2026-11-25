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
//    (LandLots calls UpdateLotHints: a render command, behind the derive that wrote them) and when the hints come on.
//  - The capacity: the layout's rows (FLotsGpu::NumRows, fixed for a whole layout's life, a base row's pieces at most LotPieces) x LotPieces, set
//    when a whole layout (a new FLotsGpu::BaseSerial) first lands, kept while it needs no more and at least half. Making the rows (a render command
//    waited for) and handing them to the component (its first rows or a new capacity rebuild its GPU mesh: about four flushes) are the hints' only
//    waits: at a whole layout's landing (the first build, the plots' settings, Batch Buildings on, the tile size, the network moved, Rebuild's
//    relayout) or when the hints come on, never in a drag or a stroke, whose landings keep the layout.
//  - The mouse: each tick of the network (TickWork calls TickLotHints), the ray through the cursor of the viewport the mouse is over (a scene view
//    of it made and the cursor deprojected only when the mouse, the viewport or its camera moved), with the settings, into the component's custom
//    primitive data (LotHintData), written only when it changed: Scene->UpdateCustomPrimitiveData, no render state made again, nothing dirtied,
//    nothing waits. The camera is the view's as the network ticked, a frame before the viewport moves it: a camera moving more than a metre a frame
//    shows no boxes until it slows.
//  - Gone (hints off, Batch Buildings off, the plots gone with the content, a world that shows none): the component without a wait (its GPU mesh
//    handed to the render thread, CSRoad::DestroyDecalComponent), the rows with the hints' state on the render thread.
//
// Numbers (estimates, not measured): a box 80 B of rows and 4 B of the cull's, NumRows x 3 of them (Palmsland: ~60 k rows, ~15 MB). The write, a
// thread a piece when plots land: ~0.05 ms. Each frame: the component's cull over its capacity, the boxes in view through the vertex shader (24
// vertices, a depth read each), the pixel shader only for the boxes near the mouse. Nothing with the hints off.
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

	// The whole layout the rows were last fitted to (FLotsGpu::BaseSerial; 0: none) and the boxes they hold.
	uint32 FittedFor = 0;
	uint32 Capacity = 0;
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
	// Told once: rows too few for a layout's pieces (never, as layouts go), no material.
	bool bToldShort = false;
	bool bToldMaterial = false;
};

// The ray through the cursor of the level viewport of World the mouse is over (perspective; orthographic too with bOrthographic). View: the one
// found last, asked again only when the mouse, the viewport or its camera moved. False: the mouse is over none.
bool LotHintCursorOf(const UWorld* World, bool bOrthographic, FLotHints::FView& View, FLotHintCursor& Out);
}

#endif
