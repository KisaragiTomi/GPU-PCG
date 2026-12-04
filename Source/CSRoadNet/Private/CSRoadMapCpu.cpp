#include "CSRoadMapCpu.h"

// The CPU's twin of CSRoadMap.ush and CSRoadMapCommon.ush (CSRoadMapCpu.h), over records: every step in the shader's order, in floats. What
// decides (the chords, the triangles a point is in, the cells, the binning) is products, sums and comparisons alone, marked precise there and
// compiled precise here (the module builds with /fp:precise, CSRoadNet.Build.cs; the pragma keeps this file so whatever the module says: no
// contractions, no reordering), so it comes out bit for bit as the GPU's; what passes a division or a square root (distances, feet, heights)
// is within a few ulp (CSRoadMapCommon.ush, "Bit for bit"). The queries look at the roads in slot order, every one whose box the GPU's grid
// would have them look at, and decide whether a point is on one by the same walk over its surface the ground's and the terraces' twins take
// (RoadMapSurfaceCpu): the same answers, ties to the lower slot as there.

#if defined(_MSC_VER) || defined(__clang__)
#pragma float_control(precise, on, push)
#endif

namespace CSRoad
{
namespace
{
// As CSRoadMapCommon.ush: 1 / N as the nearest float (its bits), and (0.75 / ROADMAP_TOLERANCE)^2.
constexpr uint32 CSRoadMapCpu_RcpBits[33] =
{
	0x00000000u, 0x3F800000u, 0x3F000000u, 0x3EAAAAABu, 0x3E800000u, 0x3E4CCCCDu, 0x3E2AAAABu, 0x3E124925u, 0x3E000000u,
	0x3DE38E39u, 0x3DCCCCCDu, 0x3DBA2E8Cu, 0x3DAAAAABu, 0x3D9D89D9u, 0x3D924925u, 0x3D888889u, 0x3D800000u,
	0x3D70F0F1u, 0x3D638E39u, 0x3D579436u, 0x3D4CCCCDu, 0x3D430C31u, 0x3D3A2E8Cu, 0x3D321643u, 0x3D2AAAABu,
	0x3D23D70Au, 0x3D1D89D9u, 0x3D17B426u, 0x3D124925u, 0x3D0D3DCBu, 0x3D088889u, 0x3D042108u, 0x3D000000u
};
constexpr float CSRoadMapCpu_StepScale = 0.140625f;

float CSRoadMapCpu_AsFloat(uint32 Bits)
{
	float Value;
	FMemory::Memcpy(&Value, &Bits, sizeof(Value));
	return Value;
}

uint32 CSRoadMapCpu_AsUint(float Value)
{
	uint32 Bits;
	FMemory::Memcpy(&Bits, &Value, sizeof(Bits));
	return Bits;
}

// HLSL's min and max (IEEE minNum, maxNum: a NaN gives way to the other) and saturate (NaN to 0).
float CSRoadMapCpu_Min(float A, float B)
{
	if (A != A) return B;
	if (B != B) return A;
	return A < B ? A : B;
}

float CSRoadMapCpu_Max(float A, float B)
{
	if (A != A) return B;
	if (B != B) return A;
	return A > B ? A : B;
}

float CSRoadMapCpu_Saturate(float X)
{
	return X > 0.0f ? (X < 1.0f ? X : 1.0f) : 0.0f;
}

// RoadMapSkips.
bool CSRoadMapCpu_Skips(uint32 Flags, uint32 Exclude)
{
	return (Flags & RoadMapFlag::Valid) == 0u || (Flags & Exclude) != 0u;
}

// RoadMapOutside.
bool CSRoadMapCpu_Outside(const FVector2f& P, const FRoadMapCpuCurve& K, float Margin)
{
	const float LoX = CSRoadMapCpu_Min(CSRoadMapCpu_Min(K.A.X, K.B.X), CSRoadMapCpu_Min(K.C.X, K.D.X)) - Margin;
	const float LoY = CSRoadMapCpu_Min(CSRoadMapCpu_Min(K.A.Y, K.B.Y), CSRoadMapCpu_Min(K.C.Y, K.D.Y)) - Margin;
	const float HiX = CSRoadMapCpu_Max(CSRoadMapCpu_Max(K.A.X, K.B.X), CSRoadMapCpu_Max(K.C.X, K.D.X)) + Margin;
	const float HiY = CSRoadMapCpu_Max(CSRoadMapCpu_Max(K.A.Y, K.B.Y), CSRoadMapCpu_Max(K.C.Y, K.D.Y)) + Margin;
	return P.X < LoX || P.Y < LoY || P.X > HiX || P.Y > HiY;
}

// RoadMapOnRoad: the first triangle of the record's surface P is in (the strips whose box it is outside passed over), its height and part.
bool CSRoadMapCpu_OnRoad(const FVector4f* Record, const FVector2f& P, float& Z, uint32& Part)
{
	Z = 0.0f;
	Part = 0u;
	uint32 Strip = 0u;
	bool bOn = false;
	RoadMapSurfaceCpu(Record,
		[&P, &Strip](uint32 InStrip, const FVector2f& Lo, const FVector2f& Hi)
		{
			Strip = InStrip;
			return !(P.X < Lo.X || P.Y < Lo.Y || P.X > Hi.X || P.Y > Hi.Y);
		},
		[&P, &Z, &Part, &Strip, &bOn](const FVector3f& A, const FVector3f& B, const FVector3f& C)
		{
			if (!RoadMapInTriangleCpu(P, A, B, C, Z)) return true;
			Part = RoadMapStripPartCpu(Strip);
			bOn = true;
			return false;
		});
	return bOn;
}

// RoadMapNearestEdgeOf.
void CSRoadMapCpu_NearestEdgeOf(const FVector4f* Record, uint32 Flags, const FVector2f& P, float& Best, FVector3f& Foot, FVector2f& Along, uint32& Part, bool& bFound)
{
	Foot = FVector3f(P.X, P.Y, 0.0f);
	Along = FVector2f(1.0f, 0.0f);
	Part = 0u;
	bFound = false;
	for (uint32 Border = 0u; Border < RoadMapBorders; Border++)
	{
		if ((Flags & (1u << (RoadMapBorderShift + Border))) == 0u) continue;
		const FRoadMapCpuCurve K = RoadMapCurveCpu(Record, RoadMapBorderCurveCpu(Border));
		if (CSRoadMapCpu_Outside(P, K, Best)) continue;
		const uint32 Steps = RoadMapStepsCpu(K);
		FVector3f A = K.A;
		for (uint32 S = 1u; S <= Steps; S++)
		{
			const FVector3f B = RoadMapChordPointCpu(K, S, Steps);
			const float ABX = B.X - A.X;
			const float ABY = B.Y - A.Y;
			const float Span = ABX * ABX + ABY * ABY;
			const float APX = P.X - A.X;
			const float APY = P.Y - A.Y;
			const float Dot = APX * ABX + APY * ABY;
			const float T = Span > 1e-6f ? CSRoadMapCpu_Saturate(Dot / Span) : 0.0f;
			const float AtX = A.X + ABX * T;
			const float AtY = A.Y + ABY * T;
			const float OffX = P.X - AtX;
			const float OffY = P.Y - AtY;
			const float Dist = FMath::Sqrt(OffX * OffX + OffY * OffY);
			if (Dist < Best || (Dist == Best && !bFound))
			{
				const float FootZ = A.Z + T * (B.Z - A.Z);
				Best = Dist;
				Foot = FVector3f(AtX, AtY, FootZ);
				const float Inv = Span > 1e-6f ? 1.0f / FMath::Sqrt(Span) : 0.0f;
				Along = Span > 1e-6f ? FVector2f(ABX * Inv, ABY * Inv) : FVector2f(1.0f, 0.0f);
				Part = RoadMapBorderPartCpu(Border);
				bFound = true;
			}
			A = B;
		}
	}
}
}

// ---------------------------------------------------------------------------------------------------------------------
// Records, chords, triangles, cells and binning (CSRoadMapCommon.ush, CSRoadMap.ush, CSRoadMap.usf's RoadMapCells).
// ---------------------------------------------------------------------------------------------------------------------

const FVector4f* RoadMapRecordCpu(const FRoadMapMirror& Mirror, uint32 Road)
{
	if (Road >= Mirror.RoadSlots || Mirror.Roads.Num() < int32((Road + 1u) * RoadMapRoadStride)) return nullptr;
	return &Mirror.Roads[int32(Road * RoadMapRoadStride)];
}

uint32 RoadMapFlagsCpu(const FVector4f* Record)
{
	return Record ? CSRoadMapCpu_AsUint(Record[0].X) : 0u;
}

FRoadMapCpuCurve RoadMapCurveCpu(const FVector4f* Record, uint32 K)
{
	FRoadMapCpuCurve C;
	if (!Record || K >= 15u) return C;
	const FVector4f& R0 = Record[3u + K * 3u];
	const FVector4f& R1 = Record[4u + K * 3u];
	const FVector4f& R2 = Record[5u + K * 3u];
	C.A = FVector3f(R0.X, R0.Y, R0.Z);
	C.B = FVector3f(R0.W, R1.X, R1.Y);
	C.C = FVector3f(R1.Z, R1.W, R2.X);
	C.D = FVector3f(R2.Y, R2.Z, R2.W);
	return C;
}

uint32 RoadMapStepsCpu(const FRoadMapCpuCurve& K)
{
	const FVector3f D1(K.A.X - 2.0f * K.B.X + K.C.X, K.A.Y - 2.0f * K.B.Y + K.C.Y, K.A.Z - 2.0f * K.B.Z + K.C.Z);
	const FVector3f D2(K.B.X - 2.0f * K.C.X + K.D.X, K.B.Y - 2.0f * K.C.Y + K.D.Y, K.B.Z - 2.0f * K.C.Z + K.D.Z);
	const float M1 = D1.X * D1.X + D1.Y * D1.Y + D1.Z * D1.Z;
	const float M2 = D2.X * D2.X + D2.Y * D2.Y + D2.Z * D2.Z;
	const float M = CSRoadMapCpu_Max(M1, M2);
	if (!(M < 1.0e18f)) return 1u;
	const float Need = M * CSRoadMapCpu_StepScale;
	uint32 Steps = 1u;
	for (; Steps < RoadMapMaxSteps; Steps++)
	{
		const float N = float(Steps);
		const float N2 = N * N;
		const float N4 = N2 * N2;
		if (N4 >= Need) break;
	}
	return Steps;
}

float RoadMapStepTCpu(uint32 S, uint32 Steps)
{
	return float(S) * CSRoadMapCpu_AsFloat(CSRoadMapCpu_RcpBits[FMath::Min(Steps, RoadMapMaxSteps)]);
}

FVector3f RoadMapPointOnCpu(const FRoadMapCpuCurve& K, float T)
{
	// The weights first, then the sum in order (RoadMapPointOn).
	const float U = 1.0f - T;
	const float WA = U * U * U;
	const float WB = 3.0f * U * U * T;
	const float WC = 3.0f * U * T * T;
	const float WD = T * T * T;
	return FVector3f(K.A.X * WA + K.B.X * WB + K.C.X * WC + K.D.X * WD, K.A.Y * WA + K.B.Y * WB + K.C.Y * WC + K.D.Y * WD,
		K.A.Z * WA + K.B.Z * WB + K.C.Z * WC + K.D.Z * WD);
}

FVector3f RoadMapChordPointCpu(const FRoadMapCpuCurve& K, uint32 S, uint32 Steps)
{
	if (S == 0u) return K.A;
	if (S >= Steps) return K.D;
	return RoadMapPointOnCpu(K, RoadMapStepTCpu(S, Steps));
}

uint32 RoadMapShareStepsCpu(const FVector4f* Record, bool bEnd)
{
	const uint32 Flags = RoadMapFlagsCpu(Record);
	const uint32 First = bEnd ? 10u : 5u;
	uint32 Steps = 1u;
	for (uint32 K = 0u; K < 4u; K++) Steps = FMath::Max(Steps, RoadMapStepsCpu(RoadMapCurveCpu(Record, First + K)));
	// The middle curve, where there is one (its strips' bits: 4, 5 at the start, 9, 10 at the end).
	if ((Flags & (1u << (RoadMapStripShift + (bEnd ? 9u : 4u)))) != 0u) Steps = FMath::Max(Steps, RoadMapStepsCpu(RoadMapCurveCpu(Record, First + 4u)));
	return Steps;
}

uint32 RoadMapStripStepsCpu(const FVector4f* Record, uint32 Strip)
{
	const uint32 Of = RoadMapStripPartCpu(Strip);
	if (Of != 0u) return RoadMapShareStepsCpu(Record, Of == 2u);
	uint32 LeftK, RightK;
	RoadMapStripCurvesCpu(Strip, LeftK, RightK);
	return FMath::Max(RoadMapStepsCpu(RoadMapCurveCpu(Record, LeftK)), RoadMapStepsCpu(RoadMapCurveCpu(Record, RightK)));
}

void RoadMapStripCurvesCpu(uint32 Strip, uint32& OutLeft, uint32& OutRight)
{
	const uint32 Word = Strip < 4u ? 0x87654321u : (Strip < 8u ? 0xBA767996u : 0xCBCEEBDCu);
	const uint32 Byte = (Word >> ((Strip & 3u) * 8u)) & 0xFFu;
	OutLeft = Byte & 15u;
	OutRight = Byte >> 4u;
}

uint32 RoadMapBorderCurveCpu(uint32 Border)
{
	return (0xDA854321u >> (Border * 4u)) & 15u;
}

uint32 RoadMapStripPartCpu(uint32 Strip)
{
	return Strip < 2u ? 0u : (Strip < 7u ? 1u : 2u);
}

uint32 RoadMapBorderPartCpu(uint32 Border)
{
	return Border < 4u ? 0u : (Border < 6u ? 1u : 2u);
}

bool RoadMapInTriangleCpu(const FVector2f& P, const FVector3f& A, const FVector3f& B, const FVector3f& C, float& OutZ)
{
	OutZ = 0.0f;
	const float V0X = B.X - A.X;
	const float V0Y = B.Y - A.Y;
	const float V1X = C.X - A.X;
	const float V1Y = C.Y - A.Y;
	const float V2X = P.X - A.X;
	const float V2Y = P.Y - A.Y;
	const float Den = V0X * V1Y - V1X * V0Y;
	if (FMath::Abs(Den) < 1e-2f) return false;
	const float NU = V2X * V1Y - V1X * V2Y;
	const float NV = V0X * V2Y - V2X * V0Y;
	// U = NU / Den and V = NV / Den, compared without dividing: Den's sign taken out.
	const float Sign = Den < 0.0f ? -1.0f : 1.0f;
	const float SU = NU * Sign;
	const float SV = NV * Sign;
	const float AD = Den * Sign;
	const float Low = -1e-5f * AD;
	const float High = 1.00001f * AD;
	const float Sum = SU + SV;
	if (SU < Low || SV < Low || Sum > High) return false;
	const float U = NU / Den;
	const float V = NV / Den;
	OutZ = A.Z + U * (B.Z - A.Z) + V * (C.Z - A.Z);
	return true;
}

bool RoadMapSurfaceCpu(const FVector4f* Record, TFunctionRef<bool(uint32 Strip, const FVector2f& Lo, const FVector2f& Hi)> OnStrip,
	TFunctionRef<bool(const FVector3f& A, const FVector3f& B, const FVector3f& C)> OnTriangle)
{
	if (!Record) return false;
	const uint32 Flags = RoadMapFlagsCpu(Record);
	// Each share's steps, once it is needed (0: not yet), as RoadMapOnRoad keeps them.
	uint32 StartSteps = 0u;
	uint32 EndSteps = 0u;
	for (uint32 Strip = 0u; Strip < RoadMapStrips; Strip++)
	{
		if ((Flags & (1u << (RoadMapStripShift + Strip))) == 0u) continue;
		uint32 LeftK, RightK;
		RoadMapStripCurvesCpu(Strip, LeftK, RightK);
		const FRoadMapCpuCurve L = RoadMapCurveCpu(Record, LeftK);
		const FRoadMapCpuCurve R = RoadMapCurveCpu(Record, RightK);
		// The box of both curves' control points (RoadMapOnRoad passes a strip over when a point is outside it).
		const FVector2f Lo(CSRoadMapCpu_Min(CSRoadMapCpu_Min(CSRoadMapCpu_Min(L.A.X, L.B.X), CSRoadMapCpu_Min(L.C.X, L.D.X)), CSRoadMapCpu_Min(CSRoadMapCpu_Min(R.A.X, R.B.X), CSRoadMapCpu_Min(R.C.X, R.D.X))),
			CSRoadMapCpu_Min(CSRoadMapCpu_Min(CSRoadMapCpu_Min(L.A.Y, L.B.Y), CSRoadMapCpu_Min(L.C.Y, L.D.Y)), CSRoadMapCpu_Min(CSRoadMapCpu_Min(R.A.Y, R.B.Y), CSRoadMapCpu_Min(R.C.Y, R.D.Y))));
		const FVector2f Hi(CSRoadMapCpu_Max(CSRoadMapCpu_Max(CSRoadMapCpu_Max(L.A.X, L.B.X), CSRoadMapCpu_Max(L.C.X, L.D.X)), CSRoadMapCpu_Max(CSRoadMapCpu_Max(R.A.X, R.B.X), CSRoadMapCpu_Max(R.C.X, R.D.X))),
			CSRoadMapCpu_Max(CSRoadMapCpu_Max(CSRoadMapCpu_Max(L.A.Y, L.B.Y), CSRoadMapCpu_Max(L.C.Y, L.D.Y)), CSRoadMapCpu_Max(CSRoadMapCpu_Max(R.A.Y, R.B.Y), CSRoadMapCpu_Max(R.C.Y, R.D.Y))));
		if (!OnStrip(Strip, Lo, Hi)) continue;
		const uint32 Of = RoadMapStripPartCpu(Strip);
		uint32 Steps;
		if (Of == 0u) Steps = FMath::Max(RoadMapStepsCpu(L), RoadMapStepsCpu(R));
		else if (Of == 1u)
		{
			if (StartSteps == 0u) StartSteps = RoadMapShareStepsCpu(Record, false);
			Steps = StartSteps;
		}
		else
		{
			if (EndSteps == 0u) EndSteps = RoadMapShareStepsCpu(Record, true);
			Steps = EndSteps;
		}
		FVector3f L0 = L.A;
		FVector3f R0 = R.A;
		for (uint32 S = 1u; S <= Steps; S++)
		{
			const FVector3f L1 = RoadMapChordPointCpu(L, S, Steps);
			const FVector3f R1 = RoadMapChordPointCpu(R, S, Steps);
			if (!OnTriangle(L0, R0, R1) || !OnTriangle(L0, R1, L1)) return true;
			L0 = L1;
			R0 = R1;
		}
	}
	return false;
}

bool RoadMapFiniteCpu(float X)
{
	return (CSRoadMapCpu_AsUint(X) & 0x7F800000u) != 0x7F800000u;
}

int32 RoadMapCellOfCpu(float At)
{
	// HLSL's clamp: max, then min.
	return FMath::FloorToInt32(CSRoadMapCpu_Min(CSRoadMapCpu_Max(At, -RoadMapCellLimit), RoadMapCellLimit));
}

float RoadMapInvCellCpu()
{
	return float(1.0 / RoadMapCellCm);
}

bool RoadMapIsBinnedCpu(const FVector4f& Box)
{
	if (!RoadMapFiniteCpu(Box.X) || !RoadMapFiniteCpu(Box.Y) || !RoadMapFiniteCpu(Box.Z) || !RoadMapFiniteCpu(Box.W)) return false;
	if (!(Box.X <= Box.Z && Box.Y <= Box.W)) return false;
	const float InvCell = RoadMapInvCellCpu();
	const float FirstX = Box.X * InvCell;
	const float FirstY = Box.Y * InvCell;
	const float LastX = Box.Z * InvCell;
	const float LastY = Box.W * InvCell;
	return RoadMapCellOfCpu(LastX) - RoadMapCellOfCpu(FirstX) < RoadMapMaxCells && RoadMapCellOfCpu(LastY) - RoadMapCellOfCpu(FirstY) < RoadMapMaxCells;
}

// ---------------------------------------------------------------------------------------------------------------------
// The queries (CSRoadMap.ush's RoadMapAt, RoadMapIsRoad).
// ---------------------------------------------------------------------------------------------------------------------

FVector2f RoadMapShiftOf(const FRoadMapMirror& Mirror, const FVector2D& CallerOrigin)
{
	return FVector2f(CallerOrigin - Mirror.Origin);
}

FRoadMapCpuHit RoadMapAtCpu(const FRoadMapMirror& Mirror, const FVector2f& P, const FVector2f& Shift, float Reach, uint32 Exclude)
{
	FRoadMapCpuHit Hit;
	Hit.Foot = FVector3f(P.X, P.Y, 0.0f);
	if (Mirror.RoadSlots == 0 || Mirror.Roads.Num() < int32(Mirror.RoadSlots * RoadMapRoadStride)) return Hit;
	const float InvCell = RoadMapInvCellCpu();
	const FVector2f Q(P.X + Shift.X, P.Y + Shift.Y);
	// Not a number, infinite or a reach below zero: nothing found. A far one's cells are clamped.
	if (!RoadMapFiniteCpu(Q.X) || !RoadMapFiniteCpu(Q.Y) || !RoadMapFiniteCpu(Reach) || !(Reach >= 0.0f)) return Hit;
	const FVector2f QLo(Q.X - Reach, Q.Y - Reach);
	const FVector2f QHi(Q.X + Reach, Q.Y + Reach);
	const float FirstAtX = QLo.X * InvCell;
	const float FirstAtY = QLo.Y * InvCell;
	const float LastAtX = QHi.X * InvCell;
	const float LastAtY = QHi.Y * InvCell;
	const FIntPoint First(RoadMapCellOfCpu(FirstAtX), RoadMapCellOfCpu(FirstAtY));
	const FIntPoint Last(FMath::Min(RoadMapCellOfCpu(LastAtX), First.X + (RoadMapQueryCells - 1)), FMath::Min(RoadMapCellOfCpu(LastAtY), First.Y + (RoadMapQueryCells - 1)));
	float Best = Reach;
	FVector3f Foot(Q.X, Q.Y, 0.0f);
	for (uint32 Road = 0; Road < Mirror.RoadSlots; Road++)
	{
		const FVector4f* Record = RoadMapRecordCpu(Mirror, Road);
		const uint32 Flags = RoadMapFlagsCpu(Record);
		// Binned nowhere (an empty slot, a box too big or not finite): the GPU's grid never lists it.
		if ((Flags & RoadMapFlag::Valid) == 0u) continue;
		const FVector4f& Box = Record[1];
		if (!RoadMapIsBinnedCpu(Box)) continue;
		if (Box.X > QHi.X || Box.Y > QHi.Y || Box.Z < QLo.X || Box.W < QLo.Y) continue;
		// Looked at in the cell where its box first meets the query's: within the cells the GPU looks at (at most RoadMapQueryCells a way).
		const float OwnAtX = CSRoadMapCpu_Max(Box.X, QLo.X) * InvCell;
		const float OwnAtY = CSRoadMapCpu_Max(Box.Y, QLo.Y) * InvCell;
		if (RoadMapCellOfCpu(OwnAtX) > Last.X || RoadMapCellOfCpu(OwnAtY) > Last.Y) continue;
		if (CSRoadMapCpu_Skips(Flags, Exclude)) continue;
		float RoadBest = Best;
		FVector3f RoadFoot;
		FVector2f RoadAlong;
		uint32 RoadPart;
		bool bFound;
		CSRoadMapCpu_NearestEdgeOf(Record, Flags, Q, RoadBest, RoadFoot, RoadAlong, RoadPart, bFound);
		if (bFound && (RoadBest < Best || Hit.Road == RoadMapNone || Road < Hit.Road))
		{
			Best = RoadBest;
			Foot = RoadFoot;
			Hit.Road = Road;
			Hit.Part = RoadPart;
			Hit.Along = RoadAlong;
		}
		float Z;
		uint32 OnPart;
		if (Road < Hit.OnRoad && Q.X >= Box.X && Q.Y >= Box.Y && Q.X <= Box.Z && Q.Y <= Box.W && CSRoadMapCpu_OnRoad(Record, Q, Z, OnPart))
		{
			Hit.OnRoad = Road;
			Hit.OnPart = OnPart;
			Hit.SurfaceZ = Z;
		}
	}
	if (Hit.Road != RoadMapNone)
	{
		Hit.Dist = Best;
		Hit.Foot = FVector3f(Foot.X - Shift.X, Foot.Y - Shift.Y, Foot.Z);
	}
	if (Hit.OnRoad != RoadMapNone) Hit.Dist = -CSRoadMapCpu_Min(Hit.Dist, Reach);
	return Hit;
}

bool RoadMapIsRoadCpu(const FRoadMapMirror& Mirror, const FVector2f& P, const FVector2f& Shift, uint32 Exclude, uint32& OutRoad, float& OutZ)
{
	OutRoad = RoadMapNone;
	OutZ = 0.0f;
	if (Mirror.RoadSlots == 0 || Mirror.Roads.Num() < int32(Mirror.RoadSlots * RoadMapRoadStride)) return false;
	const FVector2f Q(P.X + Shift.X, P.Y + Shift.Y);
	// Not a number or infinite: on no road.
	if (!RoadMapFiniteCpu(Q.X) || !RoadMapFiniteCpu(Q.Y)) return false;
	// The lowest slot it is on: the first, in slot order.
	for (uint32 Road = 0; Road < Mirror.RoadSlots; Road++)
	{
		const FVector4f* Record = RoadMapRecordCpu(Mirror, Road);
		const uint32 Flags = RoadMapFlagsCpu(Record);
		if ((Flags & RoadMapFlag::Valid) == 0u) continue;
		const FVector4f& Box = Record[1];
		if (!RoadMapIsBinnedCpu(Box)) continue;
		if (Q.X < Box.X || Q.Y < Box.Y || Q.X > Box.Z || Q.Y > Box.W) continue;
		if (CSRoadMapCpu_Skips(Flags, Exclude)) continue;
		float Height;
		uint32 Part;
		if (CSRoadMapCpu_OnRoad(Record, Q, Height, Part))
		{
			OutRoad = Road;
			OutZ = Height;
			return true;
		}
	}
	return false;
}
}

#if defined(_MSC_VER) || defined(__clang__)
#pragma float_control(pop)
#endif
