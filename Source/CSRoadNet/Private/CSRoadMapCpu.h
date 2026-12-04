// The road map's CPU twin (CSRoadMapGpu.h): CSRoadMap.ush's and CSRoadMapCommon.ush's functions over records, step for step, in floats,
// compiled precise (CSRoadMapCpu.cpp). One set for every CPU reader (the queries here, the ground's and the terraces' twins): whatever
// decides (how many chords a curve takes and where, whether a point is in a triangle, which cells a box takes, whether the grid bins it)
// comes out bit for bit as on the GPU; what divides or takes a square root (distances, feet, heights) within a few ulp (CSRoadMapCommon.ush,
// "Bit for bit"). Every function mirrors the shader's of the name without "Cpu". A record is a road's RoadMapRoadStride rows as the GPU holds
// them (a mirror's slot, or RoadMapSyntheticRecordForTest's); positions are in the map's frame (world cm less its origin).
#pragma once

#include "CSRoadMapGpu.h"

namespace CSRoad
{
// A curve of a record (CSRoadMapCommon.ush's FRoadMapCurve): its control points.
struct FRoadMapCpuCurve
{
	FVector3f A = FVector3f::ZeroVector;
	FVector3f B = FVector3f::ZeroVector;
	FVector3f C = FVector3f::ZeroVector;
	FVector3f D = FVector3f::ZeroVector;
};

// Road slot Road's record in a mirror (null past its roads), and a record's flags (RoadMapFlag, its strips' and outer edges' bits).
const FVector4f* RoadMapRecordCpu(const FRoadMapMirror& Mirror, uint32 Road);
uint32 RoadMapFlagsCpu(const FVector4f* Record);
// RoadMapCurveOf: curve K (0 .. 14, CSRoadMapCommon.ush) of a record.
FRoadMapCpuCurve RoadMapCurveCpu(const FVector4f* Record, uint32 K);

// Chords. RoadMapSteps: how many equal steps of the parameter keep a curve's chords within ROADMAP_TOLERANCE (1 .. RoadMapMaxSteps).
// RoadMapStepT: the parameter at step S of Steps (S times the float nearest 1 / Steps). RoadMapPointOn: the point at T. RoadMapChordPoint:
// the chords' S'th point of Steps (S of 0 .. Steps): the start, the end, RoadMapPointOnCpu at RoadMapStepTCpu between.
uint32 RoadMapStepsCpu(const FRoadMapCpuCurve& K);
float RoadMapStepTCpu(uint32 S, uint32 Steps);
FVector3f RoadMapPointOnCpu(const FRoadMapCpuCurve& K, float T);
FVector3f RoadMapChordPointCpu(const FRoadMapCpuCurve& K, uint32 S, uint32 Steps);
// RoadMapShareSteps: the steps every strip of a record's share of a junction takes (bEnd: the share at its end). RoadMapStripSteps: the
// steps both curves of strip Strip (0 .. RoadMapStrips - 1) are taken at.
uint32 RoadMapShareStepsCpu(const FVector4f* Record, bool bEnd);
uint32 RoadMapStripStepsCpu(const FVector4f* Record, uint32 Strip);
// RoadMapStripCurves, RoadMapBorderCurve, RoadMapStripPart, RoadMapBorderPart: a strip's two curves, an outer edge's curve, and the part of
// its road each is of (0 its stretch, 1 its share of the junction at its start, 2 at its end).
void RoadMapStripCurvesCpu(uint32 Strip, uint32& OutLeft, uint32& OutRight);
uint32 RoadMapBorderCurveCpu(uint32 Border);
uint32 RoadMapStripPartCpu(uint32 Strip);
uint32 RoadMapBorderPartCpu(uint32 Border);

// RoadMapInTriangle: P inside triangle ABC seen from above (bit for bit), OutZ its height there (a few ulp; 0 outside).
bool RoadMapInTriangleCpu(const FVector2f& P, const FVector3f& A, const FVector3f& B, const FVector3f& C, float& OutZ);
// RoadMapOnRoad's walk over a record's surface: every strip it has, in order, with its box (the xy box of its two curves' control points);
// unless OnStrip says to pass it over (false: as RoadMapOnRoad does a strip whose box a point is outside), its triangles in order, each
// chord step's L0, R0, R1 then L0, R1, L1, their points bit for bit the GPU's. OnTriangle false stops the walk: whether it was stopped.
bool RoadMapSurfaceCpu(const FVector4f* Record, TFunctionRef<bool(uint32 Strip, const FVector2f& Lo, const FVector2f& Hi)> OnStrip,
	TFunctionRef<bool(const FVector3f& A, const FVector3f& B, const FVector3f& C)> OnTriangle);

// Cells. RoadMapFinite: a number and finite (from its bits). RoadMapCellOf, a way: the cell a position times RoadMapInvCellCpu falls in,
// clamped to RoadMapCellLimit first. RoadMapInvCellCpu: the inverse cell as SetRoadMapParameters binds it. RoadMapCells: whether the grid
// bins a record's box (its row 1: xy lowest, xy highest) anywhere: finite, with a size, under RoadMapMaxCells cells a way.
bool RoadMapFiniteCpu(float X);
int32 RoadMapCellOfCpu(float At);
float RoadMapInvCellCpu();
bool RoadMapIsBinnedCpu(const FVector4f& Box);

// RoadMapAt and RoadMapIsRoad over a mirror, step for step, from the functions above: P in the caller's frame, Shift what
// SetRoadMapParameters would bind for it (RoadMapShiftOf), so that the point the GPU asks about is the same float. OnRoad, OnPart and
// RoadMapIsRoadCpu's road come out as the GPU's bit for bit; Dist, Foot, Along and SurfaceZ within a few ulp; Road and Part as the GPU's
// but at a near tie. A point or reach not a number or infinite, or a reach below zero, finds nothing. The grid's limits are taken as the
// GPU's are (a road binned nowhere is never found; a reach past 4 cells is cut at RoadMapQueryCells from its lowest cell); a grid that
// dropped items is not.
struct FRoadMapCpuHit
{
	float Dist = 1.0e9f;                    // to the nearest outer edge within reach, negative on a road; 1e9 with none
	FVector3f Foot = FVector3f::ZeroVector; // that edge's nearest point (xy in the caller's frame, z)
	FVector2f Along = FVector2f(1.0f, 0.0f);
	uint32 Road = RoadMapNone;
	uint32 Part = 0;
	uint32 OnRoad = RoadMapNone;            // the lowest slot of the roads the point is on
	uint32 OnPart = 0;
	float SurfaceZ = 0.0f;
};
FVector2f RoadMapShiftOf(const FRoadMapMirror& Mirror, const FVector2D& CallerOrigin);
FRoadMapCpuHit RoadMapAtCpu(const FRoadMapMirror& Mirror, const FVector2f& P, const FVector2f& Shift, float Reach, uint32 Exclude);
bool RoadMapIsRoadCpu(const FRoadMapMirror& Mirror, const FVector2f& P, const FVector2f& Shift, uint32 Exclude, uint32& OutRoad, float& OutZ);
}
