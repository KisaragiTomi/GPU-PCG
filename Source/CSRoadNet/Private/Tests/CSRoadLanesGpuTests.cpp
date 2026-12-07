#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Async/TaskGraphInterfaces.h"
#include "CSMesh.h"
#include "CSMeshWrite.h"
#include "CSRoadCurves.h"
#include "CSRoadGpuMesh.h"
#include "CSRoadLanes.h"
#include "CSRoadLanesGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadNetworkFile.h"
#include "CSRoadNetworkPreview.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "CSRoadTiles.h"
#include "CSRoadTrafficGpu.h"
#include "Engine/World.h"
#include "Misc/Paths.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"

// The traffic's lane table on the GPU (CityEditGpu C3 P5, CSRoadLanesGpu.h). Lanes.GpuParity*: the GPU's lanes against FRoadLanes' from the same
// geometry (the topology exactly, the curves within 1 mm, lengths and arc lengths within 1e-5 relative and 1 mm). Lanes.GpuIncremental: a table
// kept up to date road by road through edits, as a build in tiles does, bit for bit the table written whole from the network it ends as.
// Lanes.GpuSlots: slots let go, given again, a node's room changing, the buffers growing. Lanes.GpuSync: what the table refuses.
// Lanes.GpuNetwork: a network's table as its builds in tiles keep it; Lanes.GpuResync: written whole once edits settle when an update left it
// out of step (CityEditGpu C3 P7). Traffic.LanesGpu, Traffic.LanesRepair: the cars on such a table, and carried over through its updates.

using namespace CSRoad;

namespace
{
// A network's (sub-)graph of the roads Taken, its geometry run on the GPU, kept there and read back (FRoadLanes reads the tables).
struct FCSRoadLanesGpuTests_Built
{
	FGraph Graph;
	FGpuGeometryInput Input;
	FGpuGeometryResult Result;
	FPooledGeometry Shared;
	// The spec of each of the graph's SpecIndex (the roads taken, in their order).
	TArray<int32> Specs;
	// The graph's road of each spec it holds.
	TMap<int32, int32> RoadOfSpec;
};

bool CSRoadLanesGpuTests_Build(const TArray<FRoadSpec>& Specs, const TArray<FSavedNode>& Nodes, bool bLeftHand, const TArray<int32>& Taken, FCSRoadLanesGpuTests_Built& Out, FString& Error)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	TArray<FRoadSpec> Part;
	Part.Reserve(Taken.Num());
	for (const int32 Spec : Taken) Part.Add(Specs[Spec]);
	Out.Specs = Taken;
	Out.Graph.bLeftHandTraffic = bLeftHand;
	FGpuRoadMeshInput NoMesh;
	if (!Out.Graph.Build(Lib.Assets, Part, Nodes, Error) || !Out.Input.Build(Out.Graph, Lib.Assets, nullptr, Error) || !RunRefineCountsBlocking(Out.Input, NoMesh, Error, &Out.Result, &Out.Shared)) return false;
	for (int32 Road = 0; Road < Out.Graph.Roads.Num(); Road++) Out.RoadOfSpec.Add(Taken[Out.Graph.Roads[Road].SpecIndex], Road);
	return true;
}

TArray<int32> CSRoadLanesGpuTests_All(int32 Num)
{
	TArray<int32> Out;
	for (int32 I = 0; I < Num; I++) Out.Add(I);
	return Out;
}

FRoadSpec CSRoadLanesGpuTests_Road(const TCHAR* Prefab, float3 A, float3 B)
{
	FRoadSpec Spec;
	Spec.Prefab = Prefab;
	Spec.Curve = Bezier4x3(A, math::lerp(A, B, 1.0f / 3.0f), math::lerp(A, B, 2.0f / 3.0f), B);
	return Spec;
}

// A grid of Cells x Cells cells of Size m (Unity x and z), each side between two corners its own road (they meet where their ends do), Medium
// Roads along x and Small Roads along z; and a stub leading out at the first corner.
TArray<FRoadSpec> CSRoadLanesGpuTests_Grid(int32 Cells, float Size)
{
	TArray<FRoadSpec> Out;
	auto At = [Size](int32 X, int32 Z) { return float3(float(X) * Size, 0.0f, float(Z) * Size); };
	for (int32 Z = 0; Z <= Cells; Z++) for (int32 X = 0; X < Cells; X++) Out.Add(CSRoadLanesGpuTests_Road(TEXT("Medium Road"), At(X, Z), At(X + 1, Z)));
	for (int32 X = 0; X <= Cells; X++) for (int32 Z = 0; Z < Cells; Z++) Out.Add(CSRoadLanesGpuTests_Road(TEXT("Small Road"), At(X, Z), At(X, Z + 1)));
	Out.Add(CSRoadLanesGpuTests_Road(TEXT("Small Road"), At(0, 0), float3(-Size, 0.0f, 0.0f)));
	return Out;
}

// A lane by what it is, not where it is: an edge lane by its road's key and its place among the road's lanes, a connector by its node's key and
// its place among the node's connector slots.
struct FCSRoadLanesGpuTests_Id
{
	uint64 Key = 0;
	int32 Ordinal = INDEX_NONE;
	bool bNode = false;

	bool operator==(const FCSRoadLanesGpuTests_Id& Other) const { return Key == Other.Key && Ordinal == Other.Ordinal && bNode == Other.bNode; }
	friend uint32 GetTypeHash(const FCSRoadLanesGpuTests_Id& Id) { return HashCombine(GetTypeHash(Id.Key), ::GetTypeHash(Id.Ordinal * 2 + (Id.bNode ? 1 : 0))); }
	FString ToString() const { return FString::Printf(TEXT("%s %016llx #%d"), bNode ? TEXT("node") : TEXT("road"), Key, Ordinal); }
};

// A table's slots by identity and back, its node slots' keys.
struct FCSRoadLanesGpuTests_Ids
{
	TMap<int32, FCSRoadLanesGpuTests_Id> OfSlot;
	TMap<FCSRoadLanesGpuTests_Id, int32> SlotOf;
	TMap<int32, uint64> NodeOfSlot;
	// A group's slots: a road's or a node's, by its key.
	TMap<uint64, TArray<int32>> RoadSlots;
	TMap<uint64, TArray<int32>> NodeSlots;
};

FCSRoadLanesGpuTests_Ids CSRoadLanesGpuTests_Identify(const FLanesGpu& Lanes)
{
	FCSRoadLanesGpuTests_Ids Out;
	for (const uint64 Key : Lanes.RoadKeysForTest())
	{
		const TArray<int32> Slots = Lanes.RoadSlotsForTest(Key);
		Out.RoadSlots.Add(Key, Slots);
		for (int32 O = 0; O < Slots.Num(); O++)
		{
			const FCSRoadLanesGpuTests_Id Id{ Key, O, false };
			Out.OfSlot.Add(Slots[O], Id);
			Out.SlotOf.Add(Id, Slots[O]);
		}
	}
	for (const uint64 Key : Lanes.NodeKeysForTest())
	{
		int32 NodeSlot = INDEX_NONE;
		const TArray<int32> Slots = Lanes.NodeSlotsForTest(Key, NodeSlot);
		Out.NodeSlots.Add(Key, Slots);
		Out.NodeOfSlot.Add(NodeSlot, Key);
		for (int32 K = 0; K < Slots.Num(); K++)
		{
			const FCSRoadLanesGpuTests_Id Id{ Key, K, true };
			Out.OfSlot.Add(Slots[K], Id);
			Out.SlotOf.Add(Id, Slots[K]);
		}
	}
	return Out;
}

uint32 CSRoadLanesGpuTests_Bits(float Value)
{
	uint32 Bits;
	FMemory::Memcpy(&Bits, &Value, sizeof(Bits));
	return Bits;
}

float CSRoadLanesGpuTests_Float(uint32 Bits)
{
	float Value;
	FMemory::Memcpy(&Value, &Bits, sizeof(Value));
	return Value;
}

// Value Steps units in the last place further from zero (nearer, Steps negative); zero stays.
float CSRoadLanesGpuTests_Ulps(float Value, int32 Steps)
{
	if (Value == 0.0f || Steps == 0) return Value;
	return CSRoadLanesGpuTests_Float(uint32(int64(CSRoadLanesGpuTests_Bits(Value)) + Steps));
}

// Why a connector's curve is off the CPU's: what FitCurve took on the CPU (its source lane's end, its target lane's start, their unit tangents;
// CSRoadLanes.cpp:199-204), how far out the curve is (an ulp of its coordinates) and how far its control points are from its ends, and which
// one-ulp changes of the two unit tangents make the CPU's FitCurve give the GPU's curve bit for bit (their dot products, square roots and
// quotients are what the GPU may round otherwise).
void CSRoadLanesGpuTests_Explain(FAutomationTestBase& Test, const FString& Name, const FRoadLanes& Cpu, int32 Lane, const float (&Gpu)[12])
{
	const FRoadLane& Connector = Cpu.Lanes[Lane];
	if (!Cpu.Lanes.IsValidIndex(Connector.From) || !Cpu.Lanes.IsValidIndex(Connector.To)) return;
	const FRoadLane& Source = Cpu.Lanes[Connector.From];
	const FRoadLane& Target = Cpu.Lanes[Connector.To];
	if (!Source.EndComposition || !Target.StartComposition) return;
	float3 P;
	float3 PTangent;
	float3 Q;
	float3 QTangent;
	Source.Sample(Source.Length, P, PTangent);
	Target.Sample(0.0f, Q, QTangent);
	auto Make = [&](float3 A, float3 B)
	{
		Bezier4x3 Curve = math::distance(P, Q) >= 0.1f ? NetUtils::FitCurve(P, A, B, Q) : NetUtils::StraightCurve(P, Q);
		LaneSystem::ModifyCurveHeight(Curve, P.y - Source.Definition.m_Position.y, Q.y - Target.Definition.m_Position.y, Source.EndComposition->Data, Target.StartComposition->Data);
		return Curve;
	};
	auto Vector = [](float3 V)
	{
		return FString::Printf(TEXT("(%.9g, %.9g, %.9g) [%08x %08x %08x]"), V.x, V.y, V.z, CSRoadLanesGpuTests_Bits(V.x), CSRoadLanesGpuTests_Bits(V.y), CSRoadLanesGpuTests_Bits(V.z));
	};
	auto Points = [](const float (&V)[12])
	{
		return FString::Printf(TEXT("a (%.6f, %.6f, %.6f) b (%.6f, %.6f, %.6f) c (%.6f, %.6f, %.6f) d (%.6f, %.6f, %.6f)"), V[0], V[1], V[2], V[3], V[4], V[5], V[6], V[7], V[8], V[9], V[10],
			V[11]);
	};
	const Bezier4x3 Mine = Make(PTangent, QTangent);
	const float Want[12] = { Mine.a.x, Mine.a.y, Mine.a.z, Mine.b.x, Mine.b.y, Mine.b.z, Mine.c.x, Mine.c.y, Mine.c.z, Mine.d.x, Mine.d.y, Mine.d.z };
	const float Out = FMath::Max(FMath::Abs(P.x), FMath::Abs(P.z));
	Test.AddInfo(FString::Printf(TEXT("%s, at node %d: from lane %d's end %s, unit tangent %s, to lane %d's start %s, unit tangent %s; %.0f m out, where an ulp is %.3g m; b %.3f m from a, c %.3f m from d"),
		*Name, Connector.Junction, Connector.From, *Vector(P), *Vector(PTangent), Connector.To, *Vector(Q), *Vector(QTangent), Out, CSRoadLanesGpuTests_Ulps(Out, 1) - Out,
		math::distance(Mine.a, Mine.b), math::distance(Mine.c, Mine.d)));
	Test.AddInfo(FString::Printf(TEXT("%s: CPU %s"), *Name, *Points(Want)));
	Test.AddInfo(FString::Printf(TEXT("%s: GPU %s"), *Name, *Points(Gpu)));
	// Every change of each tangent's three components by -1, 0 or +1 ulp: those that give the GPU's curve bit for bit, and the one that comes
	// nearest (the GPU's own FitCurve rounds too, so its curve may be a few ulp off even from the right tangents).
	auto Furthest = [&Gpu](const Bezier4x3& C)
	{
		const float Got[12] = { C.a.x, C.a.y, C.a.z, C.b.x, C.b.y, C.b.z, C.c.x, C.c.y, C.c.z, C.d.x, C.d.y, C.d.z };
		double Worst = 0.0;
		for (int32 K = 0; K < 12; K++) Worst = FMath::Max(Worst, FMath::Abs(double(Got[K]) - double(Gpu[K])));
		return Worst;
	};
	auto Describe = [](const int32 (&Steps)[6])
	{
		return FString::Printf(TEXT("the source tangent's components moved (%+d, %+d, %+d) ulp, the target's (%+d, %+d, %+d)"), Steps[0], Steps[1], Steps[2], Steps[3], Steps[4], Steps[5]);
	};
	const double Before = Furthest(Mine);
	int32 Found = 0;
	FString First;
	double Nearest = Before;
	FString NearestSteps = TEXT("no change");
	for (int32 Code = 0; Code < 729; Code++)
	{
		int32 Steps[6];
		int32 Rest = Code;
		for (int32 K = 0; K < 6; K++)
		{
			Steps[K] = Rest % 3 - 1;
			Rest /= 3;
		}
		const float3 A(CSRoadLanesGpuTests_Ulps(PTangent.x, Steps[0]), CSRoadLanesGpuTests_Ulps(PTangent.y, Steps[1]), CSRoadLanesGpuTests_Ulps(PTangent.z, Steps[2]));
		const float3 B(CSRoadLanesGpuTests_Ulps(QTangent.x, Steps[3]), CSRoadLanesGpuTests_Ulps(QTangent.y, Steps[4]), CSRoadLanesGpuTests_Ulps(QTangent.z, Steps[5]));
		const double Worst = Furthest(Make(A, B));
		if (Worst < Nearest)
		{
			Nearest = Worst;
			NearestSteps = Describe(Steps);
		}
		if (Worst == 0.0 && Found++ == 0) First = Describe(Steps);
	}
	if (Found > 0) Test.AddInfo(FString::Printf(TEXT("%s: the GPU's curve, bit for bit, is the CPU's FitCurve with %s (%d of the 729 one-ulp changes give it)"), *Name, *First, Found));
	else Test.AddInfo(FString::Printf(TEXT("%s: no one-ulp change of the two tangents gives the GPU's curve bit for bit; the nearest, %s, brings it from %.3g m to %.3g m"), *Name,
		*NearestSteps, Before, Nearest));
}

// What a slot holds with every slot it names as an identity: the record's other fields, curves, arc lengths and key as bits.
FString CSRoadLanesGpuTests_Describe(const FLanesTableForTest& Table, const FCSRoadLanesGpuTests_Ids& Ids, int32 Slot)
{
	const FGpuLane& Lane = Table.Lanes[Slot];
	auto Name = [&Ids](uint32 Other) { const FCSRoadLanesGpuTests_Id* Id = Ids.OfSlot.Find(int32(Other)); return Id ? Id->ToString() : FString::Printf(TEXT("slot %u"), Other); };
	auto NodeName = [&Ids](uint32 NodeSlot) { const uint64* Key = Ids.NodeOfSlot.Find(int32(NodeSlot)); return Key ? FString::Printf(TEXT("%016llx"), *Key) : FString::Printf(TEXT("node slot %u"), NodeSlot); };
	FString Out = FString::Printf(TEXT("len %08x speed %08x flags %08x signal %08x next %u key %08x%08x"), CSRoadLanesGpuTests_Bits(Lane.Length), CSRoadLanesGpuTests_Bits(Lane.SpeedLimit),
		Lane.Flags, Lane.Signal, Lane.NextCount, Table.Keys.IsValidIndex(Slot) ? Table.Keys[Slot].X : 0u, Table.Keys.IsValidIndex(Slot) ? Table.Keys[Slot].Y : 0u);
	if ((Lane.Flags & LaneFlag::Live) == 0) return Out;
	Out += FString::Printf(TEXT(" junction %s nodes %s %s"), Lane.Junction > 0 ? *NodeName(Lane.Junction - 1u) : TEXT("-"), *NodeName(Lane.StartNode), *NodeName(Lane.EndNode));
	if (Lane.Source != LanesNone) Out += TEXT(" source ") + Name(Lane.Source);
	// A connector's exit is written for a join too.
	const uint32 Successors = (Lane.Flags & LaneFlag::Connector) != 0 ? 1u : FMath::Min(Lane.NextCount, LanesSuccessors);
	for (uint32 K = 0; K < Successors; K++) Out += TEXT(" > ") + Name(Table.Next[Lane.NextFirst + K]);
	const uint32 Curves = (Lane.Flags >> 8) & 0xFFu;
	for (uint32 C = 0; C < Curves * 3; C++)
	{
		const FVector4f& V = Table.Curves[Lane.CurveFirst * 3 + C];
		Out += FString::Printf(TEXT(" %08x%08x%08x%08x"), CSRoadLanesGpuTests_Bits(V.X), CSRoadLanesGpuTests_Bits(V.Y), CSRoadLanesGpuTests_Bits(V.Z), CSRoadLanesGpuTests_Bits(V.W));
	}
	for (uint32 E = 0; E <= Curves * LanesSteps; E++) Out += FString::Printf(TEXT(" %08x"), CSRoadLanesGpuTests_Bits(Table.Distances[Lane.DistanceFirst + E]));
	return Out;
}

// Two tables the same lane for lane, by identity (slots aside), bit for bit. Returns the lanes that differ (the first few logged).
int32 CSRoadLanesGpuTests_Differences(FAutomationTestBase& Test, const FString& Label, const FLanesGpu& A, const FLanesGpu& B)
{
	FLanesTableForTest TableA;
	FLanesTableForTest TableB;
	A.ReadTableForTest(TableA);
	B.ReadTableForTest(TableB);
	const FCSRoadLanesGpuTests_Ids IdsA = CSRoadLanesGpuTests_Identify(A);
	const FCSRoadLanesGpuTests_Ids IdsB = CSRoadLanesGpuTests_Identify(B);
	int32 Differences = 0;
	auto Report = [&](const FString& What)
	{
		if (Differences++ < 6) Test.AddInfo(FString::Printf(TEXT("%s: %s"), *Label, *What));
	};
	if (A.RoadKeysForTest() != B.RoadKeysForTest()) Report(TEXT("the roads held differ"));
	if (A.NodeKeysForTest() != B.NodeKeysForTest()) Report(TEXT("the nodes held differ"));
	for (const TPair<FCSRoadLanesGpuTests_Id, int32>& Pair : IdsA.SlotOf)
	{
		const int32* Other = IdsB.SlotOf.Find(Pair.Key);
		if (!Other)
		{
			Report(Pair.Key.ToString() + TEXT(": not in the other table"));
			continue;
		}
		if (!TableA.Lanes.IsValidIndex(Pair.Value) || !TableB.Lanes.IsValidIndex(*Other))
		{
			Report(Pair.Key.ToString() + TEXT(": past the slots read"));
			continue;
		}
		const FString One = CSRoadLanesGpuTests_Describe(TableA, IdsA, Pair.Value);
		const FString Two = CSRoadLanesGpuTests_Describe(TableB, IdsB, *Other);
		if (One != Two) Report(FString::Printf(TEXT("%s differs:\n  %s\n  %s"), *Pair.Key.ToString(), *One.Left(400), *Two.Left(400)));
	}
	if (IdsA.SlotOf.Num() != IdsB.SlotOf.Num()) Report(FString::Printf(TEXT("%d lanes against %d"), IdsA.SlotOf.Num(), IdsB.SlotOf.Num()));
	return Differences;
}

// No slot that no group holds keeps a lane, and the GPU's checks are clean: no successor dangling, nothing dropped.
void CSRoadLanesGpuTests_Clean(FAutomationTestBase& Test, const FString& Label, const FLanesGpu& Lanes)
{
	FLanesTableForTest Table;
	Lanes.ReadTableForTest(Table);
	const FCSRoadLanesGpuTests_Ids Ids = CSRoadLanesGpuTests_Identify(Lanes);
	int32 Stray = 0;
	for (int32 Slot = 0; Slot < Table.Lanes.Num(); Slot++) Stray += !Ids.OfSlot.Contains(Slot) && Table.Lanes[Slot].Flags != 0 ? 1 : 0;
	Test.TestEqual(Label + TEXT(": slots no group holds that are not empty"), Stray, 0);
	const FLanesStats Stats = Lanes.ReadStatsForTest();
	Test.TestEqual(Label + TEXT(": dangling successors"), Stats.Dangling, 0);
	Test.TestEqual(Label + TEXT(": successors dropped"), Stats.SuccessorOverflow, 0);
	Test.TestEqual(Label + TEXT(": connectors dropped"), Stats.ConnectorOverflow, 0);
	Test.TestEqual(Label + TEXT(": lanes dropped"), Stats.LaneOverflow, 0);
	Test.TestEqual(Label + TEXT(": lanes not finite"), Stats.NonFinite, 0);
}

// The lane table brought up to Specs as a build in tiles brings it (CSRoadNetworkActor's AdvanceTiles): the roads that came and two rings round
// them and round the nodes of those that went written, from a graph of the whole network (which holds every road they need); those that went
// taken out. Whole: a whole update. Last: the roads of the previous round by key.
bool CSRoadLanesGpuTests_Round(FAutomationTestBase& Test, const FString& Label, FLanesGpu& Lanes, const TArray<FRoadSpec>& Specs, TMap<uint64, FTileRoad>& Last, bool bWhole,
	CSRoadTraffic::FSimulation* Traffic = nullptr)
{
	FTileNetwork Tiles;
	Tiles.Build(Specs, TArray<FSavedNode>(), FTileFrame());
	FCSRoadLanesGpuTests_Built Built;
	FString Error;
	if (!Test.TestTrue(Label + TEXT(": builds"), CSRoadLanesGpuTests_Build(Specs, TArray<FSavedNode>(), false, CSRoadLanesGpuTests_All(Specs.Num()), Built, Error)))
	{
		Test.AddError(Error);
		return false;
	}
	FLaneUpdate Update;
	Update.Graph = &Built.Graph;
	Update.Geometry = Built.Shared;
	Update.Keys = LaneKeys(Built.Graph, Built.Specs, Tiles);
	Update.Network = &Tiles;
	Update.bReplaceAll = bWhole;
	if (!bWhole)
	{
		TArray<int32> Came;
		TSet<uint64> GoneNodes;
		for (int32 Spec = 0; Spec < Tiles.Roads.Num(); Spec++) if (!Last.Contains(Tiles.Roads[Spec].Key)) Came.Add(Spec);
		for (const TPair<uint64, FTileRoad>& Pair : Last)
		{
			if (Tiles.ContainsKey(Pair.Key)) continue;
			GoneNodes.Add(Pair.Value.StartNode);
			GoneNodes.Add(Pair.Value.EndNode);
		}
		for (const int32 Spec : Tiles.Around(Came, GoneNodes, 2)) Update.Write.Add(Built.RoadOfSpec.FindChecked(Spec));
		Update.Remove = LanesGone(Tiles, Lanes);
	}
	const int64 Waits = UCSMesh::GetBlockingFlushCount();
	const bool bUpdated = Traffic ? Traffic->UpdateLanes(Lanes, MoveTemp(Update), Error) : Lanes.Update(MoveTemp(Update), Error);
	Test.TestEqual(Label + TEXT(": the update waits for nothing"), UCSMesh::GetBlockingFlushCount() - Waits, int64(0));
	if (!Test.TestTrue(Label + TEXT(": updated"), bUpdated)) Test.AddError(Error);
	Last.Reset();
	for (const FTileRoad& Road : Tiles.Roads) Last.Add(Road.Key, Road);
	return bUpdated;
}

// What the GPU's lanes are against FRoadLanes' (CSRoadLanesGpu.h, the tolerances).
struct FCSRoadLanesGpuTests_Parity
{
	int32 EdgeLanes = 0;
	int32 Connectors = 0;
	int32 BitwiseCurves = 0;
	int32 Curves = 0;
	double MaxPoint = 0.0;
	double MaxLength = 0.0;
	double MaxDistance = 0.0;
	int32 Mismatches = 0;
	// Nodes whose connectors or successors differ (the topology), logged.
	TArray<FString> Nodes;
};

bool CSRoadLanesGpuTests_Near(double Got, double Want, double Relative, double Absolute)
{
	return FMath::IsFinite(Got) && FMath::Abs(Got - Want) <= Relative * FMath::Abs(Want) + Absolute;
}

// The GPU's lanes against FRoadLanes::Build's from the same geometry: every edge lane by its road and place; every connector by its node, its source
// and its exit, in the node's order; then the values of the lanes matched.
void CSRoadLanesGpuTests_Compare(FAutomationTestBase& Test, const FString& Label, const FGraph& Graph, const TArray<FLaneRoadKeys>& Keys, const FRoadLanes& Cpu, const FLanesGpu& Gpu,
	FCSRoadLanesGpuTests_Parity& Out)
{
	FLanesTableForTest Table;
	Gpu.ReadTableForTest(Table);
	TMap<int32, uint64> NodeKeyOf;
	for (int32 Road = 0; Road < Graph.Roads.Num(); Road++)
	{
		const Edge& Ends = Graph.EdgeData[Graph.Roads[Road].Entity];
		NodeKeyOf.Add(Ends.m_Start, Keys[Road].StartNode);
		NodeKeyOf.Add(Ends.m_End, Keys[Road].EndNode);
	}
	auto Mismatch = [&](const FString& What)
	{
		if (Out.Mismatches++ < 8) Test.AddInfo(FString::Printf(TEXT("%s: %s"), *Label, *What));
	};
	// Edge lanes: the road's slots in order.
	TArray<int32> SlotOfLane;
	SlotOfLane.Init(INDEX_NONE, Cpu.Lanes.Num());
	TMap<int32, int32> Placed;
	for (int32 I = 0; I < Cpu.Lanes.Num(); I++)
	{
		const FRoadLane& Lane = Cpu.Lanes[I];
		if (Lane.bConnector) continue;
		Out.EdgeLanes++;
		const int32 Ordinal = Placed.FindOrAdd(Lane.Road)++;
		const TArray<int32> Slots = Gpu.RoadSlotsForTest(Keys[Lane.Road].Key);
		if (Slots.IsValidIndex(Ordinal)) SlotOfLane[I] = Slots[Ordinal];
		else Mismatch(FString::Printf(TEXT("road %d: no slot for its lane %d"), Lane.Road, Ordinal));
	}
	for (const TPair<int32, int32>& Pair : Placed)
	{
		if (Gpu.RoadSlotsForTest(Keys[Pair.Key].Key).Num() != Pair.Value) Mismatch(FString::Printf(TEXT("road %d: %d lanes on the GPU, %d on the CPU"), Pair.Key, Gpu.RoadSlotsForTest(Keys[Pair.Key].Key).Num(), Pair.Value));
	}
	// Connectors, node by node, in order.
	TMap<int32, TArray<int32>> AtJunction;
	for (int32 I = 0; I < Cpu.Lanes.Num(); I++) if (Cpu.Lanes[I].bConnector) AtJunction.FindOrAdd(Cpu.Lanes[I].Junction).Add(I);
	TSet<int32> Differing;
	TSet<uint64> Seen;
	for (const TPair<int32, TArray<int32>>& Pair : AtJunction)
	{
		const uint64* NodeKey = NodeKeyOf.Find(Pair.Key);
		int32 NodeSlot = INDEX_NONE;
		const TArray<int32> Slots = NodeKey ? Gpu.NodeSlotsForTest(*NodeKey, NodeSlot) : TArray<int32>();
		if (NodeKey) Seen.Add(*NodeKey);
		TArray<int32> Live;
		for (const int32 Slot : Slots) if (Table.Lanes.IsValidIndex(Slot) && (Table.Lanes[Slot].Flags & LaneFlag::Live) != 0) Live.Add(Slot);
		bool bSame = Live.Num() == Pair.Value.Num();
		for (int32 K = 0; bSame && K < Live.Num(); K++)
		{
			const FRoadLane& Lane = Cpu.Lanes[Pair.Value[K]];
			const FGpuLane& Record = Table.Lanes[Live[K]];
			bSame = Record.Source == uint32(SlotOfLane[Lane.From]) && Table.Next[Record.NextFirst] == uint32(SlotOfLane[Lane.To]) && Record.Junction == uint32(NodeSlot) + 1u;
		}
		if (!bSame)
		{
			Differing.Add(Pair.Key);
			const float3 At = Graph.NodeData.IsValidIndex(Pair.Key) ? Graph.NodeData[Pair.Key].m_Position : float3(0.0f);
			Out.Nodes.Add(FString::Printf(TEXT("node %d at (%.2f, %.2f, %.2f): %d connectors on the CPU, %d on the GPU"), Pair.Key, At.x, At.y, At.z, Pair.Value.Num(), Live.Num()));
			continue;
		}
		for (int32 K = 0; K < Live.Num(); K++) SlotOfLane[Pair.Value[K]] = Live[K];
	}
	// Nodes where the GPU has connectors and the CPU has none.
	for (const uint64 Key : Gpu.NodeKeysForTest())
	{
		if (Seen.Contains(Key)) continue;
		int32 NodeSlot = INDEX_NONE;
		int32 Live = 0;
		for (const int32 Slot : Gpu.NodeSlotsForTest(Key, NodeSlot)) Live += Table.Lanes.IsValidIndex(Slot) && (Table.Lanes[Slot].Flags & LaneFlag::Live) != 0 ? 1 : 0;
		if (Live > 0) Out.Nodes.Add(FString::Printf(TEXT("node %016llx: no connectors on the CPU, %d on the GPU"), Key, Live));
	}

	// What the preview reads of them (CSRoadNetworkPreview.cpp:227-281): signals, successors, speed limits, whether driveable.
	TMap<int32, TArray<int32>> Approaches;
	for (const FRoadLane& Lane : Cpu.Lanes)
	{
		if (!Lane.bConnector || !Cpu.Lanes.IsValidIndex(Lane.From)) continue;
		const FRoadLane& From = Cpu.Lanes[Lane.From];
		if (From.EndComposition && (From.EndComposition->Data.m_Flags.m_General & CompositionFlags_General_TrafficLights) != 0) Approaches.FindOrAdd(Lane.Junction).AddUnique(From.Road);
	}
	TArray<TArray<int32>> Successors;
	Successors.SetNum(Cpu.Lanes.Num());
	for (int32 I = 0; I < Cpu.Lanes.Num(); I++)
	{
		const FRoadLane& Lane = Cpu.Lanes[I];
		if (!Lane.bConnector) continue;
		if (Lane.Length <= 0.01f) Successors[Lane.From].Add(Lane.To);
		else
		{
			Successors[Lane.From].Add(I);
			Successors[I].Add(Lane.To);
		}
	}
	// The connectors past the tolerance explained, the first few.
	int32 Explained = 0;
	for (int32 I = 0; I < Cpu.Lanes.Num(); I++)
	{
		const FRoadLane& Lane = Cpu.Lanes[I];
		const int32 Slot = SlotOfLane[I];
		if (Slot == INDEX_NONE || !Table.Lanes.IsValidIndex(Slot)) continue;
		Out.Connectors += Lane.bConnector ? 1 : 0;
		const FGpuLane& Record = Table.Lanes[Slot];
		const FString Name = FString::Printf(TEXT("lane %d (%s of road %d)"), I, Lane.bConnector ? TEXT("connector") : TEXT("edge lane"), Lane.Road);
		const bool bDriveable = Lane.Length > 0.01f && (Lane.Definition.m_Flags & (LaneFlags_PublicOnly | LaneFlags_Twoway)) == 0 && FMath::IsFinite(Lane.Length);
		const uint32 Flags = (bDriveable ? LaneFlag::Valid : 0u) | (Lane.bConnector ? LaneFlag::Connector : 0u) | LaneFlag::Live | (Lane.bConnector && Lane.Length <= 0.01f ? LaneFlag::Join : 0u)
			| (uint32(Lane.Curves.Num()) << 8);
		if (Record.Flags != Flags) Mismatch(FString::Printf(TEXT("%s: flags %x, want %x"), *Name, Record.Flags, Flags));
		float Speed = Graph.Roads.IsValidIndex(Lane.Road) ? FMath::Max(1.0f, Graph.PrefabRoad[Graph.PrefabRef[Graph.Roads[Lane.Road].Entity]].m_SpeedLimit) : CSRoadTraffic::DefaultSpeedLimit;
		uint32 Signal = 0xFFFFu;
		if (Lane.bConnector)
		{
			Speed = FMath::Min(Speed, 8.0f);
			if (const TArray<int32>* Groups = Approaches.Find(Lane.Junction))
			{
				const int32 Group = Groups->Find(Lane.Road);
				Signal = (Group >= 0 ? uint32(Group) : 0xFFFFu) | (uint32(Groups->Num()) << 16);
			}
		}
		if (Record.SpeedLimit != Speed) Mismatch(FString::Printf(TEXT("%s: speed limit %f, want %f"), *Name, Record.SpeedLimit, Speed));
		if (Record.Signal != Signal) Mismatch(FString::Printf(TEXT("%s: signal %x, want %x"), *Name, Record.Signal, Signal));
		const double LengthError = FMath::Abs(double(Record.Length) - double(Lane.Length));
		Out.MaxLength = FMath::Max(Out.MaxLength, LengthError);
		if (!CSRoadLanesGpuTests_Near(Record.Length, Lane.Length, 1e-5, 1e-3)) Mismatch(FString::Printf(TEXT("%s: length %.6f, want %.6f"), *Name, Record.Length, Lane.Length));
		bool bBitwise = true;
		for (int32 C = 0; C < Lane.Curves.Num() && C < int32(LanesCurves); C++)
		{
			const Bezier4x3& Want = Lane.Curves[C];
			const float WantPoints[12] = { Want.a.x, Want.a.y, Want.a.z, Want.b.x, Want.b.y, Want.b.z, Want.c.x, Want.c.y, Want.c.z, Want.d.x, Want.d.y, Want.d.z };
			float GotPoints[12];
			bool bPast = false;
			for (int32 P = 0; P < 12; P++)
			{
				const FVector4f& Row = Table.Curves[(Record.CurveFirst + uint32(C)) * 3 + uint32(P / 4)];
				const float Got = Row[P % 4];
				GotPoints[P] = Got;
				bBitwise &= CSRoadLanesGpuTests_Bits(Got) == CSRoadLanesGpuTests_Bits(WantPoints[P]);
				const double Error = FMath::Abs(double(Got) - double(WantPoints[P]));
				Out.MaxPoint = FMath::Max(Out.MaxPoint, Error);
				if (Error <= 1e-3) continue;
				// Points in the order a.x .. d.z.
				Mismatch(FString::Printf(TEXT("%s: curve %d point %c.%c: %.6f, want %.6f"), *Name, C, TEXT("abcd")[P / 3], TEXT("xyz")[P % 3], Got, WantPoints[P]));
				bPast = true;
			}
			if (bPast && Lane.bConnector && Explained++ < 4) CSRoadLanesGpuTests_Explain(Test, Name, Cpu, I, GotPoints);
		}
		Out.Curves++;
		Out.BitwiseCurves += bBitwise ? 1 : 0;
		for (int32 E = 0; E < Lane.Distances.Num(); E++)
		{
			const float Got = Table.Distances[Record.DistanceFirst + uint32(E)];
			Out.MaxDistance = FMath::Max(Out.MaxDistance, FMath::Abs(double(Got) - double(Lane.Distances[E])));
			if (!CSRoadLanesGpuTests_Near(Got, Lane.Distances[E], 1e-5, 1e-3)) Mismatch(FString::Printf(TEXT("%s: arc length %d: %.6f, want %.6f"), *Name, E, Got, Lane.Distances[E]));
		}
		// Successors, in order, where the node they are at is the same on both.
		const int32 Node = Lane.bConnector ? Lane.Junction : Lane.EndNode;
		if (Differing.Contains(Node)) continue;
		TArray<uint32> Want;
		for (const int32 Next : Successors[I]) Want.Add(SlotOfLane.IsValidIndex(Next) ? uint32(SlotOfLane[Next]) : LanesNone);
		TArray<uint32> Got;
		if (!(Record.Flags & LaneFlag::Join)) for (uint32 K = 0; K < Record.NextCount; K++) Got.Add(Table.Next[Record.NextFirst + K]);
		if (Got != Want) Mismatch(FString::Printf(TEXT("%s: %d successors, want %d (or another order)"), *Name, Got.Num(), Want.Num()));
	}
}

// Every road's lanes made from a whole network's geometry on both the CPU and the GPU, compared.
bool CSRoadLanesGpuTests_Parity(FAutomationTestBase& Test, const FString& Label, const TArray<FRoadSpec>& Specs, const TArray<FSavedNode>& Nodes, bool bLeftHand, FCSRoadLanesGpuTests_Parity& Out)
{
	FCSRoadLanesGpuTests_Built Built;
	FString Error;
	if (!Test.TestTrue(Label + TEXT(": builds"), CSRoadLanesGpuTests_Build(Specs, Nodes, bLeftHand, CSRoadLanesGpuTests_All(Specs.Num()), Built, Error)))
	{
		Test.AddError(Error);
		return false;
	}
	FRoadLanes Cpu;
	Cpu.Build(Built.Graph, CSRoadTest::Library().Assets, Built.Result);
	FTileNetwork Tiles;
	Tiles.Build(Specs, Nodes, FTileFrame());
	FLanesGpu Gpu;
	FLaneUpdate Update;
	Update.Graph = &Built.Graph;
	Update.Geometry = Built.Shared;
	Update.Keys = LaneKeys(Built.Graph, Built.Specs, Tiles);
	Update.bReplaceAll = true;
	Update.Network = &Tiles;
	const TArray<FLaneRoadKeys> Keys = Update.Keys;
	if (!Test.TestTrue(Label + TEXT(": the GPU's lanes made"), Gpu.Update(MoveTemp(Update), Error)))
	{
		Test.AddError(Error);
		return false;
	}
	CSRoadLanesGpuTests_Compare(Test, Label, Built.Graph, Keys, Cpu, Gpu, Out);
	Test.TestEqual(Label + TEXT(": roundabouts left out"), Gpu.NumUnsupportedRoundabouts(), Cpu.UnsupportedRoundaboutNodes);
	CSRoadLanesGpuTests_Clean(Test, Label, Gpu);
	return true;
}

FString CSRoadLanesGpuTests_Summary(const FCSRoadLanesGpuTests_Parity& Parity)
{
	return FString::Printf(TEXT("%d edge lanes, %d connectors matched; curves bit for bit %d of %d; largest differences: point %.3g m, length %.3g m, arc length %.3g m; %d values past the tolerance; %d nodes differ"),
		Parity.EdgeLanes, Parity.Connectors, Parity.BitwiseCurves, Parity.Curves, Parity.MaxPoint, Parity.MaxLength, Parity.MaxDistance, Parity.Mismatches, Parity.Nodes.Num());
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadLanesGpuParityTest, "PCGPlugins.CSRoadNet.Lanes.GpuParity",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadLanesGpuParityTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	const TArray<FString> Ids = CSRoadTest::GoldenScenarioIds();
	if (Ids.Num() == 0)
	{
		AddWarning(TEXT("No golden data in Data/CS2Road/Golden (skipped)"));
		return true;
	}
	FCSRoadLanesGpuTests_Parity All;
	for (const FString& Id : Ids)
	{
		TSharedPtr<FJsonObject> Golden;
		TArray64<uint8> Bin;
		if (!CSRoadTest::LoadGolden(Id, Golden, Bin)) continue;
		FCSRoadLanesGpuTests_Parity Parity;
		if (!CSRoadLanesGpuTests_Parity(*this, Id, CSRoadTest::ScenarioSpecs(Golden), TArray<FSavedNode>(), Golden->GetBoolField(TEXT("leftHand")), Parity)) continue;
		for (const FString& Node : Parity.Nodes) AddInfo(Id + TEXT(": ") + Node);
		All.EdgeLanes += Parity.EdgeLanes;
		All.Connectors += Parity.Connectors;
		All.BitwiseCurves += Parity.BitwiseCurves;
		All.Curves += Parity.Curves;
		All.MaxPoint = FMath::Max(All.MaxPoint, Parity.MaxPoint);
		All.MaxLength = FMath::Max(All.MaxLength, Parity.MaxLength);
		All.MaxDistance = FMath::Max(All.MaxDistance, Parity.MaxDistance);
		All.Mismatches += Parity.Mismatches;
		All.Nodes.Append(Parity.Nodes);
	}
	AddInfo(FString::Printf(TEXT("%d scenarios: %s"), Ids.Num(), *CSRoadLanesGpuTests_Summary(All)));
	TestEqual(TEXT("values past the tolerance"), All.Mismatches, 0);
	TestEqual(TEXT("nodes whose connectors differ"), All.Nodes.Num(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadLanesGpuParityPalmslandTest, "PCGPlugins.CSRoadNet.Lanes.GpuParityPalmsland",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadLanesGpuParityPalmslandTest::RunTest(const FString& Parameters)
{
	// Where IsTurn's thresholds, FitCurve's 0.1 m or the joins' 1 cm fall between the CPU's and the GPU's rounding, a node's connectors could
	// differ: none did on the first run (11-30), and since then the GPU takes those decisions with the CPU's exact arithmetic (CSRoadLanes.usf).
	// Each node that differs is logged.
	constexpr int32 NodeBudget = 0;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	const FString Path = CSRoadTest::PalmslandNetwork();
	if (!Lib.bLoaded || !FPaths::FileExists(Path))
	{
		AddWarning(TEXT("Palmsland network missing (skipped)"));
		return true;
	}
	FSavedNetwork Network;
	FString Error;
	if (!Network.Load(Path, &Lib.Assets, false, Error))
	{
		AddError(Error);
		return false;
	}
	FCSRoadLanesGpuTests_Parity Parity;
	if (!CSRoadLanesGpuTests_Parity(*this, TEXT("palmsland"), Network.Roads, Network.Nodes, Network.bLeftHandTraffic, Parity)) return false;
	for (const FString& Node : Parity.Nodes) AddInfo(TEXT("palmsland: ") + Node);
	AddInfo(TEXT("palmsland: ") + CSRoadLanesGpuTests_Summary(Parity));
	TestEqual(TEXT("values past the tolerance"), Parity.Mismatches, 0);
	TestTrue(FString::Printf(TEXT("nodes whose connectors differ: %d, at most %d"), Parity.Nodes.Num(), NodeBudget), Parity.Nodes.Num() <= NodeBudget);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadLanesGpuIncrementalTest, "PCGPlugins.CSRoadNet.Lanes.GpuIncremental",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadLanesGpuIncrementalTest::RunTest(const FString& Parameters)
{
	// Palmsland edited as a build in tiles would see it (CSRoadNetworkActor's AdvanceTiles): each round, the roads affected by the edit and the
	// detection's sub-graph round them (the candidate tiles' roads and three rings), their lanes written from that sub-graph's geometry, the roads
	// gone taken out. In the end the table is the one written whole from the network it ends as, lane for lane, bit for bit.
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	const FString Path = CSRoadTest::PalmslandNetwork();
	if (!Lib.bLoaded || !FPaths::FileExists(Path))
	{
		AddWarning(TEXT("Palmsland network missing (skipped)"));
		return true;
	}
	TSharedPtr<FSavedNetwork> Snapshot = MakeShared<FSavedNetwork>();
	FString Error;
	if (!Snapshot->Load(Path, &Lib.Assets, false, Error))
	{
		AddError(Error);
		return false;
	}
	const FTileFrame Frame(FTransform::Identity, 25600.0);
	FTileState State;
	FLanesGpu Lanes;
	int32 RoundsDone = 0;
	auto Round = [&](const FString& Label, bool bWhole)
	{
		FTileNetwork Tiles;
		State.Prepare(Snapshot, nullptr, Frame, Tiles);
		const TArray<FRoadSpec>& Specs = Snapshot->Roads;
		TArray<int32> Affected = bWhole ? CSRoadLanesGpuTests_All(Specs.Num()) : State.Affected(Tiles);
		TArray<int32> Taken = Affected;
		if (!bWhole)
		{
			TSet<FIntPoint> Reach;
			Reach.Append(State.Candidates(Tiles, Affected));
			Taken = Tiles.Around(Tiles.InTiles(Reach), {}, 3);
		}
		FCSRoadLanesGpuTests_Built Built;
		FLaneUpdate Update;
		if (Taken.Num() > 0)
		{
			if (!TestTrue(Label + TEXT(": the sub-graph builds"), CSRoadLanesGpuTests_Build(Specs, Snapshot->Nodes, Snapshot->bLeftHandTraffic, Taken, Built, Error)))
			{
				AddError(Error);
				return false;
			}
			Update.Graph = &Built.Graph;
			Update.Geometry = Built.Shared;
			Update.Keys = LaneKeys(Built.Graph, Built.Specs, Tiles);
			for (const int32 Spec : Affected) Update.Write.Add(Built.RoadOfSpec.FindChecked(Spec));
		}
		Update.Remove = LanesGone(Tiles, Lanes);
		Update.bReplaceAll = bWhole;
		Update.Network = &Tiles;
		AddInfo(FString::Printf(TEXT("%s: %d roads affected, a sub-graph of %d, %d gone"), *Label, Affected.Num(), Taken.Num(), Update.Remove.Num()));
		if (!TestTrue(Label + TEXT(": updated"), Lanes.Update(MoveTemp(Update), Error)))
		{
			AddError(Error);
			return false;
		}
		TestFalse(Label + TEXT(": in step with the network"), Lanes.NeedsReplaceAll());
		State.Commit(Tiles, 1u, TMap<FIntPoint, TArray<int32>>(), 0, TArray<FIntPoint>());
		State.KeepNetwork(MoveTemp(Tiles), Snapshot);
		CSRoadLanesGpuTests_Clean(*this, Label, Lanes);
		RoundsDone++;
		return true;
	};
	// Each edit on a copy, as a spline edit makes a new snapshot.
	auto Edit = [&](TFunctionRef<void(TArray<FRoadSpec>&)> Change)
	{
		TSharedPtr<FSavedNetwork> Next = MakeShared<FSavedNetwork>(*Snapshot);
		Change(Next->Roads);
		Snapshot = Next;
	};
	if (!Round(TEXT("whole"), true)) return false;
	const int32 Count = Snapshot->Roads.Num();
	// A road's middle moved, its ends where they were.
	Edit([Count](TArray<FRoadSpec>& Specs) { FRoadSpec& Spec = Specs[Count / 3]; Spec.Curve.b += float3(3.0f, 0.0f, 3.0f); Spec.Curve.c += float3(3.0f, 0.0f, 3.0f); });
	if (!Round(TEXT("moved"), false)) return false;
	// Another road made of another prefab.
	Edit([Count](TArray<FRoadSpec>& Specs)
	{
		FRoadSpec& Spec = Specs[Count / 2];
		for (const FRoadSpec& Other : Specs) if (Other.Prefab != Spec.Prefab && Other.bHasElevation == Spec.bHasElevation)
		{
			Spec.Prefab = Other.Prefab;
			break;
		}
	});
	if (!Round(TEXT("another prefab"), false)) return false;
	// A road taken out.
	Edit([Count](TArray<FRoadSpec>& Specs) { Specs.RemoveAt(Count * 2 / 3); });
	if (!Round(TEXT("removed"), false)) return false;
	// A road of its own far from the rest, moved whole, then taken out (no sub-graph: only a removal).
	const FString Prefab = Snapshot->Roads[0].Prefab;
	auto Apart = [&Prefab](float Shift) { return CSRoadLanesGpuTests_Road(*Prefab, float3(9000.0f + Shift, 0.0f, 9000.0f), float3(9200.0f + Shift, 0.0f, 9050.0f)); };
	Edit([&Apart](TArray<FRoadSpec>& Specs) { Specs.Add(Apart(0.0f)); });
	if (!Round(TEXT("a road apart added"), false)) return false;
	Edit([&Apart](TArray<FRoadSpec>& Specs) { Specs.Last() = Apart(300.0f); });
	if (!Round(TEXT("the road apart moved whole"), false)) return false;
	Edit([](TArray<FRoadSpec>& Specs) { Specs.Pop(); });
	if (!Round(TEXT("the road apart removed"), false)) return false;

	// The same network written whole.
	FCSRoadLanesGpuTests_Built Built;
	if (!TestTrue(TEXT("whole: builds"), CSRoadLanesGpuTests_Build(Snapshot->Roads, Snapshot->Nodes, Snapshot->bLeftHandTraffic, CSRoadLanesGpuTests_All(Snapshot->Roads.Num()), Built, Error))) return false;
	FTileNetwork Tiles;
	Tiles.Build(Snapshot->Roads, Snapshot->Nodes, Frame);
	FLanesGpu Whole;
	FLaneUpdate Update;
	Update.Graph = &Built.Graph;
	Update.Geometry = Built.Shared;
	Update.Keys = LaneKeys(Built.Graph, Built.Specs, Tiles);
	Update.bReplaceAll = true;
	if (!TestTrue(TEXT("whole: updated"), Whole.Update(MoveTemp(Update), Error))) return false;
	const int32 Differences = CSRoadLanesGpuTests_Differences(*this, TEXT("kept up to date against written whole"), Lanes, Whole);
	AddInfo(FString::Printf(TEXT("%d rounds; %d roads, %d nodes; %lld bytes handed over in all"), RoundsDone, Lanes.NumRoads(), Lanes.NumNodes(), Lanes.GetBytesHandedOver()));
	TestEqual(TEXT("lanes that differ from the table written whole"), Differences, 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadLanesGpuSlotsTest, "PCGPlugins.CSRoadNet.Lanes.GpuSlots",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadLanesGpuSlotsTest::RunTest(const FString& Parameters)
{
	// A small grid kept up to date through edits that let slots go, give them again, change a node's room (a join becomes a junction and back)
	// and grow the buffers (a smallest capacity of 4 lanes, 2 nodes): after each, the table written whole from the same network is the same lane
	// for lane, and every slot no group holds is empty.
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	TArray<FRoadSpec> Specs = CSRoadLanesGpuTests_Grid(2, 120.0f);
	FLanesGpu Lanes;
	Lanes.SetMinCapacityForTest(4, 2);
	TMap<uint64, FTileRoad> Last;
	auto Check = [&](const FString& Label, bool bWhole)
	{
		if (!CSRoadLanesGpuTests_Round(*this, Label, Lanes, Specs, Last, bWhole)) return false;
		CSRoadLanesGpuTests_Clean(*this, Label, Lanes);
		FLanesGpu Whole;
		TMap<uint64, FTileRoad> Fresh;
		if (!CSRoadLanesGpuTests_Round(*this, Label + TEXT(" (whole)"), Whole, Specs, Fresh, true)) return false;
		TestEqual(Label + TEXT(": lanes that differ from the table written whole"), CSRoadLanesGpuTests_Differences(*this, Label, Lanes, Whole), 0);
		return true;
	};
	if (!Check(TEXT("grid"), true)) return false;
	// A road through the middle of a side: the join at the side's middle becomes a junction, its other end a dead end.
	const float3 Middle(60.0f, 0.0f, 0.0f);
	Specs[0] = CSRoadLanesGpuTests_Road(TEXT("Medium Road"), float3(0.0f), Middle);
	Specs.Insert(CSRoadLanesGpuTests_Road(TEXT("Medium Road"), Middle, float3(120.0f, 0.0f, 0.0f)), 1);
	if (!Check(TEXT("a side split"), false)) return false;
	Specs.Add(CSRoadLanesGpuTests_Road(TEXT("Small Road"), Middle, float3(60.0f, 0.0f, 60.0f)));
	if (!Check(TEXT("a junction made"), false)) return false;
	Specs.Pop();
	if (!Check(TEXT("the junction undone"), false)) return false;
	// A road taken out and another added in the same round: the slots let go are given again.
	Specs.RemoveAt(Specs.Num() - 2);
	Specs.Add(CSRoadLanesGpuTests_Road(TEXT("Small Road"), float3(240.0f, 0.0f, 0.0f), float3(240.0f, 0.0f, 120.0f)));
	Specs.Add(CSRoadLanesGpuTests_Road(TEXT("Medium Road"), float3(120.0f, 0.0f, 0.0f), float3(240.0f, 0.0f, 0.0f)));
	if (!Check(TEXT("slots given again"), false)) return false;
	// Everything gone, then back.
	TArray<FRoadSpec> Kept = Specs;
	Specs.Reset();
	FLaneUpdate Empty;
	Empty.bReplaceAll = true;
	FString Error;
	TestTrue(TEXT("emptied"), Lanes.Update(MoveTemp(Empty), Error));
	TestEqual(TEXT("emptied: roads"), Lanes.NumRoads(), 0);
	TestEqual(TEXT("emptied: nodes"), Lanes.NumNodes(), 0);
	CSRoadLanesGpuTests_Clean(*this, TEXT("emptied"), Lanes);
	Last.Reset();
	Specs = Kept;
	return Check(TEXT("back"), true);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadLanesGpuSyncTest, "PCGPlugins.CSRoadNet.Lanes.GpuSync",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadLanesGpuSyncTest::RunTest(const FString& Parameters)
{
	// What the table refuses, changing nothing: an edit's update before it was ever written whole; a sub-graph that does not hold every road at
	// a node it touches. Both leave it asking for a whole update, which puts it right.
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	const TArray<FRoadSpec> Specs = CSRoadLanesGpuTests_Grid(2, 120.0f);
	FTileNetwork Tiles;
	Tiles.Build(Specs, TArray<FSavedNode>(), FTileFrame());
	FCSRoadLanesGpuTests_Built Whole;
	FString Error;
	if (!TestTrue(TEXT("builds"), CSRoadLanesGpuTests_Build(Specs, TArray<FSavedNode>(), false, CSRoadLanesGpuTests_All(Specs.Num()), Whole, Error))) return false;
	FLanesGpu Lanes;
	auto Edit = [&](const FCSRoadLanesGpuTests_Built& Built, const TArray<int32>& Write)
	{
		FLaneUpdate Update;
		Update.Graph = &Built.Graph;
		Update.Geometry = Built.Shared;
		Update.Keys = LaneKeys(Built.Graph, Built.Specs, Tiles);
		Update.Write = Write;
		Update.Network = &Tiles;
		return Lanes.Update(MoveTemp(Update), Error);
	};
	TestFalse(TEXT("never written whole: refused"), Edit(Whole, { 0 }));
	TestTrue(TEXT("never written whole: asks for a whole update"), Lanes.NeedsReplaceAll());
	TestEqual(TEXT("never written whole: nothing held"), Lanes.NumRoads(), 0);
	TMap<uint64, FTileRoad> First;
	CSRoadLanesGpuTests_Round(*this, TEXT("written whole"), Lanes, Specs, First, true);
	TestFalse(TEXT("written whole: in step"), Lanes.NeedsReplaceAll());
	FLanesGpu Before;
	TMap<uint64, FTileRoad> Unused;
	CSRoadLanesGpuTests_Round(*this, TEXT("reference"), Before, Specs, Unused, true);
	// A sub-graph of the first road alone: its nodes have other roads it does not hold.
	FCSRoadLanesGpuTests_Built Part;
	if (!TestTrue(TEXT("a part builds"), CSRoadLanesGpuTests_Build(Specs, TArray<FSavedNode>(), false, { 0 }, Part, Error))) return false;
	TestFalse(TEXT("a sub-graph short of roads: refused"), Edit(Part, { 0 }));
	AddInfo(TEXT("refused: ") + Error);
	TestTrue(TEXT("a sub-graph short of roads: asks for a whole update"), Lanes.NeedsReplaceAll());
	TestEqual(TEXT("a sub-graph short of roads: nothing changed"), CSRoadLanesGpuTests_Differences(*this, TEXT("after the refusal"), Lanes, Before), 0);
	// Out of step, the table still takes an edit's update over a complete sub-graph (it only asks for a whole one).
	TestTrue(TEXT("out of step: an edit over a complete sub-graph taken"), Edit(Whole, { 0 }));
	TestTrue(TEXT("out of step: still asks for a whole update"), Lanes.NeedsReplaceAll());
	TMap<uint64, FTileRoad> Again;
	CSRoadLanesGpuTests_Round(*this, TEXT("written whole again"), Lanes, Specs, Again, true);
	TestFalse(TEXT("written whole again: in step"), Lanes.NeedsReplaceAll());
	return true;
}

namespace
{
// The rules a step must keep (as Traffic.*'s CSRoadTrafficTests_Broken): every car on a driveable lane, within it; no two closer than a separation
// on a lane nor to a tail; never two cars on connectors of one junction. Returns the rules broken.
int32 CSRoadLanesGpuTests_Broken(const TArray<FGpuLane>& Lanes, const TArray<CSRoadTraffic::FGpuCar>& Cars, float Gap)
{
	const float Separation = CSRoadTraffic::CarLength + Gap;
	auto Valid = [&Lanes](int32 Lane) { return Lanes.IsValidIndex(Lane) && (Lanes[Lane].Flags & LaneFlag::Valid) != 0; };
	int32 Broken = 0;
	for (const CSRoadTraffic::FGpuCar& A : Cars)
	{
		if (!Valid(A.Lane))
		{
			Broken++;
			continue;
		}
		const FGpuLane& Lane = Lanes[A.Lane];
		Broken += FMath::IsFinite(A.Distance) && A.Distance >= 0.0f && A.Distance <= Lane.Length + 0.001f ? 0 : 1;
		for (const CSRoadTraffic::FGpuCar& B : Cars)
		{
			if (A.Id == B.Id || !Valid(B.Lane)) continue;
			if (A.Lane == B.Lane && FMath::Abs(A.Distance - B.Distance) < Separation - 0.002f) Broken++;
			for (uint32 Tail = 0; Tail < B.TailCount && Tail < uint32(CSRoadTraffic::MaxTails); Tail++) if (B.TailLane[Tail] == A.Lane && Lane.Length + B.TailTravel[Tail] - A.Distance < Separation - 0.002f) Broken++;
			const FGpuLane& Other = Lanes[B.Lane];
			if ((Lane.Flags & LaneFlag::Connector) != 0 && (Other.Flags & LaneFlag::Connector) != 0 && Lane.Junction == Other.Junction) Broken++;
		}
	}
	return Broken;
}

TArray<CSRoadTraffic::FGpuCar> CSRoadLanesGpuTests_Cars(const CSRoadTraffic::FSimulation& Simulation)
{
	TArray<CSRoadTraffic::FGpuCar> Out = Simulation.ReadCarsForTest();
	Out.RemoveAll([](const CSRoadTraffic::FGpuCar& Car) { return Car.IsEmpty(); });
	return Out;
}

TArray<FGpuLane> CSRoadLanesGpuTests_Lanes(const CSRoadTraffic::FSimulation& Simulation, TArray<uint32>& OutNext)
{
	TArray<FGpuLane> Lanes;
	TArray<FVector4f> Curves;
	Simulation.ReadLanesForTest(Lanes, OutNext, Curves);
	return Lanes;
}

// The traffic's table of the CPU's lanes (FLaneTable), as the network's preview made it before its traffic drove on the lane table on the GPU:
// signal groups, successors (a join's source leads straight to its target), driveable lanes and speed limits.
CSRoadTraffic::FLaneTable CSRoadLanesGpuTests_CpuTable(const FGraph& Graph, const FRoadLanes& Lanes)
{
	TMap<int32, TArray<int32>> Approaches;
	for (const FRoadLane& Lane : Lanes.Lanes)
	{
		if (!Lane.bConnector || !Lanes.Lanes.IsValidIndex(Lane.From)) continue;
		const FRoadLane& From = Lanes.Lanes[Lane.From];
		if (From.EndComposition && (From.EndComposition->Data.m_Flags.m_General & CompositionFlags_General_TrafficLights) != 0) Approaches.FindOrAdd(Lane.Junction).AddUnique(From.Road);
	}
	TArray<TArray<int32, TInlineAllocator<4>>> Successors;
	Successors.SetNum(Lanes.Lanes.Num());
	for (int32 I = 0; I < Lanes.Lanes.Num(); I++)
	{
		const FRoadLane& Lane = Lanes.Lanes[I];
		if (!Lane.bConnector || !Lanes.Lanes.IsValidIndex(Lane.From) || !Lanes.Lanes.IsValidIndex(Lane.To)) continue;
		if (Lane.Length <= 0.01f)
		{
			Successors[Lane.From].Add(Lane.To);
			continue;
		}
		Successors[Lane.From].Add(I);
		Successors[I].Add(Lane.To);
	}
	CSRoadTraffic::FLaneTable Table;
	for (int32 I = 0; I < Lanes.Lanes.Num(); I++)
	{
		const FRoadLane& Lane = Lanes.Lanes[I];
		CSRoadTraffic::FLane Out;
		Out.Length = Lane.Length;
		Out.bConnector = Lane.bConnector;
		Out.Junction = Lane.Junction;
		Out.bDriveable = Lane.Length > 0.01f && (Lane.Definition.m_Flags & (LaneFlags_PublicOnly | LaneFlags_Twoway)) == 0;
		if (Graph.Roads.IsValidIndex(Lane.Road)) Out.SpeedLimit = FMath::Max(1.0f, Graph.PrefabRoad[Graph.PrefabRef[Graph.Roads[Lane.Road].Entity]].m_SpeedLimit);
		if (Lane.bConnector)
		{
			Out.SpeedLimit = FMath::Min(Out.SpeedLimit, 8.0f);
			if (const TArray<int32>* Groups = Approaches.Find(Lane.Junction))
			{
				Out.SignalGroup = Groups->Find(Lane.Road);
				Out.SignalGroups = Groups->Num();
			}
		}
		Out.Next = Successors[I];
		Table.Add(Out, Lane.Curves, Lane.Distances);
	}
	return Table;
}

// Whether the car's next lane is none or one of its lane's successors.
bool CSRoadLanesGpuTests_NextKept(const TArray<FGpuLane>& Lanes, const TArray<uint32>& Next, const CSRoadTraffic::FGpuCar& Car)
{
	if (Car.Next < 0) return true;
	if (!Lanes.IsValidIndex(Car.Lane)) return false;
	const FGpuLane& Lane = Lanes[Car.Lane];
	for (uint32 K = 0; K < Lane.NextCount && K < LanesSuccessors; K++) if (Next.IsValidIndex(int32(Lane.NextFirst + K)) && Next[Lane.NextFirst + K] == uint32(Car.Next)) return true;
	return false;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTrafficLanesGpuTest, "PCGPlugins.CSRoadNet.Traffic.LanesGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTrafficLanesGpuTest::RunTest(const FString& Parameters)
{
	// Cars on a lane table on the GPU: a grid of 2 x 2 cells (3 x 3 corners) and a stub, 64 cars for 20 s, every tenth step read back and checked;
	// they go on from lane to lane through the junctions (Transitions: a lane end crossed onto the next lane, a connector's included), turn and
	// leave at the stub's dead end. How many lane ends they cross is held against the same cars on the CPU's lanes of the same network
	// (CSRoadLanesGpuTests_CpuTable): there the spawns go in another order and the random turns are others (CSRoadTrafficGpu.h), the flow
	// through the junctions (one car on a junction at a time) is the same kind. The table's own checks are clean.
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	const TArray<FRoadSpec> Specs = CSRoadLanesGpuTests_Grid(2, 150.0f);
	FLanesGpu Lanes;
	CSRoadTraffic::FSimulation Simulation;
	TMap<uint64, FTileRoad> Last;
	if (!CSRoadLanesGpuTests_Round(*this, TEXT("lanes"), Lanes, Specs, Last, true, &Simulation)) return false;
	CSRoadLanesGpuTests_Clean(*this, TEXT("lanes"), Lanes);
	TestTrue(TEXT("the traffic has the lanes"), Simulation.HasLanes());
	Simulation.Reset(64, 11);
	TArray<uint32> Next;
	const TArray<FGpuLane> Table = CSRoadLanesGpuTests_Lanes(Simulation, Next);
	TestTrue(TEXT("the traffic reads the table"), Table.Num() > 0);
	TestTrue(FString::Printf(TEXT("cars placed (%d)"), CSRoadLanesGpuTests_Cars(Simulation).Num()), CSRoadLanesGpuTests_Cars(Simulation).Num() > 0);
	int32 Broken = 0;
	int32 Lost = 0;
	for (int32 Step = 0; Step < 600 && Broken == 0; Step++)
	{
		Simulation.Advance(CSRoadTraffic::StepSeconds);
		if (Step % 10 != 0) continue;
		const TArray<CSRoadTraffic::FGpuCar> Cars = CSRoadLanesGpuTests_Cars(Simulation);
		Broken += CSRoadLanesGpuTests_Broken(Table, Cars, Simulation.Gap);
		for (const CSRoadTraffic::FGpuCar& Car : Cars) Lost += CSRoadLanesGpuTests_NextKept(Table, Next, Car) ? 0 : 1;
	}
	const CSRoadTraffic::FTrafficStats Stats = Simulation.ReadStatsForTest();

	FCSRoadLanesGpuTests_Built Built;
	FString Error;
	if (!TestTrue(TEXT("the CPU's lanes: builds"), CSRoadLanesGpuTests_Build(Specs, TArray<FSavedNode>(), false, CSRoadLanesGpuTests_All(Specs.Num()), Built, Error)))
	{
		AddError(Error);
		return false;
	}
	FRoadLanes CpuLanes;
	CpuLanes.Build(Built.Graph, Lib.Assets, Built.Result);
	CSRoadTraffic::FSimulation Cpu;
	Cpu.SetLanes(CSRoadLanesGpuTests_CpuTable(Built.Graph, CpuLanes), false);
	Cpu.Reset(64, 11);
	for (int32 Step = 0; Step < 600; Step++) Cpu.Advance(CSRoadTraffic::StepSeconds);
	const CSRoadTraffic::FTrafficStats CpuStats = Cpu.ReadStatsForTest();

	AddInfo(FString::Printf(TEXT("20 s on the GPU's table: %d alive, %d spawned, %d completed, %d lane ends crossed; on the CPU's: %d, %d, %d, %d"), Stats.Alive, Stats.Spawned,
		Stats.Completed, Stats.Transitions, CpuStats.Alive, CpuStats.Spawned, CpuStats.Completed, CpuStats.Transitions));
	TestEqual(TEXT("rules broken"), Broken, 0);
	TestEqual(TEXT("next lanes that are no successor"), Lost, 0);
	TestTrue(FString::Printf(TEXT("cars went on from lane to lane (%d lane ends crossed), at least half as often as on the CPU's table (%d)"), Stats.Transitions, CpuStats.Transitions),
		Stats.Transitions > 0 && 2 * Stats.Transitions >= CpuStats.Transitions);
	TestTrue(TEXT("cars left at the dead end and new ones came"), Stats.Completed > 0 && Stats.Spawned > 64);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTrafficLanesRepairTest, "PCGPlugins.CSRoadNet.Traffic.LanesRepair",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTrafficLanesRepairTest::RunTest(const FString& Parameters)
{
	// Cars carried over through the table's updates (TrafficRepairCS): a road's middle moved, then a road taken out and another added in the same
	// round (its slots given again). A car whose lane is still in its road's or node's group with the same content key stays, bit for bit, on
	// that lane; every other is taken out; every next lane left is a successor; the count comes back with the spawns. Then the table reset and
	// written whole: nothing carried over, the traffic waits for its Reset.
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	TArray<FRoadSpec> Specs = CSRoadLanesGpuTests_Grid(2, 150.0f);
	FLanesGpu Lanes;
	CSRoadTraffic::FSimulation Simulation;
	TMap<uint64, FTileRoad> Last;
	if (!CSRoadLanesGpuTests_Round(*this, TEXT("lanes"), Lanes, Specs, Last, true, &Simulation)) return false;
	Simulation.Reset(96, 5);
	for (int32 Step = 0; Step < 150; Step++) Simulation.Advance(CSRoadTraffic::StepSeconds);

	// A round: the cars and the table before and after; each car's lane looked up as the repair should.
	auto Repaired = [&](const FString& Label, TFunctionRef<void()> Change, TSet<uint32>* OutGone)
	{
		FLanesTableForTest Before;
		Lanes.ReadTableForTest(Before);
		const FCSRoadLanesGpuTests_Ids IdsBefore = CSRoadLanesGpuTests_Identify(Lanes);
		const TArray<CSRoadTraffic::FGpuCar> CarsBefore = CSRoadLanesGpuTests_Cars(Simulation);
		Change();
		if (!CSRoadLanesGpuTests_Round(*this, Label, Lanes, Specs, Last, false, &Simulation)) return false;
		FLanesTableForTest After;
		Lanes.ReadTableForTest(After);
		const FCSRoadLanesGpuTests_Ids IdsAfter = CSRoadLanesGpuTests_Identify(Lanes);
		const TArray<CSRoadTraffic::FGpuCar> CarsAfter = CSRoadLanesGpuTests_Cars(Simulation);
		TArray<uint32> Next;
		const TArray<FGpuLane> Table = CSRoadLanesGpuTests_Lanes(Simulation, Next);
		int32 Kept = 0;
		int32 Taken = 0;
		int32 Wrong = 0;
		for (const CSRoadTraffic::FGpuCar& Was : CarsBefore)
		{
			// Where the repair should put it: the lane of its group now with the content key its lane had.
			int32 Expected = INDEX_NONE;
			if (const FCSRoadLanesGpuTests_Id* Id = IdsBefore.OfSlot.Find(Was.Lane))
			{
				const TArray<int32>* Group = Id->bNode ? IdsAfter.NodeSlots.Find(Id->Key) : IdsAfter.RoadSlots.Find(Id->Key);
				int32 Matches = 0;
				if (Group) for (const int32 Slot : *Group)
				{
					if (!After.Lanes.IsValidIndex(Slot) || (After.Lanes[Slot].Flags & LaneFlag::Live) == 0 || After.Keys[Slot] != Before.Keys[Was.Lane]) continue;
					Expected = Slot;
					Matches++;
				}
				if (Matches != 1 || (After.Lanes[Expected].Flags & LaneFlag::Valid) == 0) Expected = INDEX_NONE;
			}
			const CSRoadTraffic::FGpuCar* Now = CarsAfter.FindByPredicate([&Was](const CSRoadTraffic::FGpuCar& Car) { return Car.Id == Was.Id; });
			if (Expected == INDEX_NONE)
			{
				Taken++;
				Wrong += Now ? 1 : 0;
				if (OutGone) OutGone->Add(Was.Id);
				continue;
			}
			Kept++;
			Wrong += Now && Now->Lane == Expected && Now->Distance == Was.Distance && Now->Speed == Was.Speed ? 0 : 1;
		}
		int32 Lost = 0;
		for (const CSRoadTraffic::FGpuCar& Car : CarsAfter) Lost += CSRoadLanesGpuTests_NextKept(Table, Next, Car) ? 0 : 1;
		AddInfo(FString::Printf(TEXT("%s: %d cars kept, %d taken out"), *Label, Kept, Taken));
		TestTrue(Label + TEXT(": cars kept"), Kept > 0);
		TestEqual(Label + TEXT(": cars moved, lost, or kept where they should have gone"), Wrong, 0);
		TestEqual(Label + TEXT(": next lanes that are no successor"), Lost, 0);
		TestEqual(Label + TEXT(": counted alive"), Simulation.ReadStatsForTest().Alive, CarsAfter.Num());
		TestEqual(Label + TEXT(": rules broken"), CSRoadLanesGpuTests_Broken(Table, CarsAfter, Simulation.Gap), 0);
		return true;
	};
	// The middle of the first side moved: its lanes and those of the junctions at its ends change.
	if (!Repaired(TEXT("a road moved"), [&Specs]() { Specs[0].Curve.b += float3(0.0f, 0.0f, 8.0f); Specs[0].Curve.c += float3(0.0f, 0.0f, 8.0f); }, nullptr)) return false;
	// The stub taken out, a road apart added: the stub's slots are given again.
	TSet<uint32> Gone;
	if (!Repaired(TEXT("a road taken out, another added"), [&Specs]()
	{
		Specs.Pop();
		Specs.Add(CSRoadLanesGpuTests_Road(TEXT("Small Road"), float3(600.0f, 0.0f, 600.0f), float3(800.0f, 0.0f, 650.0f)));
	}, &Gone)) return false;
	TArray<uint32> Next;
	const TArray<FGpuLane> Table = CSRoadLanesGpuTests_Lanes(Simulation, Next);
	int32 Reused = 0;
	for (const CSRoadTraffic::FGpuCar& Car : CSRoadLanesGpuTests_Cars(Simulation)) Reused += Gone.Contains(Car.Id) ? 1 : 0;
	TestEqual(TEXT("cars taken out that are still there (on a slot given again)"), Reused, 0);
	const int32 Alive = Simulation.ReadStatsForTest().Alive;
	for (int32 Step = 0; Step < 300; Step++) Simulation.Advance(CSRoadTraffic::StepSeconds);
	const int32 Later = Simulation.ReadStatsForTest().Alive;
	TestTrue(FString::Printf(TEXT("the count comes back (%d after the edits, %d 10 s later)"), Alive, Later), Later > Alive);

	// The table reset and written whole again: its groups forgotten, no car is carried over (the slots are taken again untagged); the traffic
	// stops until its Reset, which places the cars afresh.
	Lanes.Reset();
	Last.Reset();
	if (!CSRoadLanesGpuTests_Round(*this, TEXT("reset, written whole"), Lanes, Specs, Last, true, &Simulation)) return false;
	CSRoadLanesGpuTests_Clean(*this, TEXT("reset, written whole"), Lanes);
	TestTrue(TEXT("reset: the traffic has the lanes"), Simulation.HasLanes());
	TestFalse(TEXT("reset: the traffic waits for its Reset"), Simulation.IsRunning());
	Simulation.Reset(96, 5);
	for (int32 Step = 0; Step < 30; Step++) Simulation.Advance(CSRoadTraffic::StepSeconds);
	TArray<uint32> NextAfter;
	const TArray<FGpuLane> TableAfter = CSRoadLanesGpuTests_Lanes(Simulation, NextAfter);
	const TArray<CSRoadTraffic::FGpuCar> CarsAfter = CSRoadLanesGpuTests_Cars(Simulation);
	TestTrue(FString::Printf(TEXT("reset: cars placed afresh (%d)"), CarsAfter.Num()), CarsAfter.Num() > 0);
	TestEqual(TEXT("reset: rules broken"), CSRoadLanesGpuTests_Broken(TableAfter, CarsAfter, Simulation.Gap), 0);
	int32 LostAfter = 0;
	for (const CSRoadTraffic::FGpuCar& Car : CarsAfter) LostAfter += CSRoadLanesGpuTests_NextKept(TableAfter, NextAfter, Car) ? 0 : 1;
	TestEqual(TEXT("reset: next lanes that are no successor"), LostAfter, 0);
	return true;
}

namespace
{
// Lanes.GpuNetwork's and Lanes.GpuResync's network (CityEditGpu C3 P5, P7), in a new map, building in tiles of 128 m with no markings: a medium
// road and a small one east to west, crossed north to south by a small road (OutCross), and a small road apart from them all. Null (the test
// failed) when the map or the network could not be made.
ACSRoadNetworkActor* CSRoadLanesGpuTests_Network(FAutomationTestBase& Test, ACSRoadSplineActor*& OutCross)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("editor world"), World)) return nullptr;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(20000.0, -10000.0, 0.0), FRotator(0.0, 20.0, 0.0));
	if (!Test.TestNotNull(TEXT("network actor"), Network)) return nullptr;
	Network->bBuildOnLoad = false;
	Network->bBuildMarkings = false;
	Network->MinFreeVideoMemory = 0;
	Network->TileSize = 128.0f;
	Network->MaxTilesPerBatch = 0;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	auto Road = [&](const TArray<FVector>& Points, const TCHAR* Prefab)
	{
		ACSRoadSplineActor* Spline = World->SpawnActor<ACSRoadSplineActor>();
		Spline->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
		Spline->Spline->Prefab = Prefab;
		Spline->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::Local);
		return Spline;
	};
	Road({ FVector(-30000.0, 0.0, 0.0), FVector(30000.0, 0.0, 0.0) }, TEXT("Medium Road"));
	OutCross = Road({ FVector(0.0, -30000.0, 0.0), FVector(0.0, 30000.0, 0.0) }, TEXT("Small Road"));
	Road({ FVector(-30000.0, 15000.0, 0.0), FVector(30000.0, 15000.0, 0.0) }, TEXT("Small Road"));
	// A road of its own, apart from the others (the cross road ends 150 m short of it): Unity z -450 m in the network's space.
	Road({ FVector(-20000.0, 45000.0, 0.0), FVector(20000.0, 45000.0, 0.0) }, TEXT("Small Road"));
	return Network;
}

// Frames as the editor runs them, 30 a second, the network's tick then the render thread and the game thread's tasks, until the build's tiles
// have landed (edits settling is not waited for).
void CSRoadLanesGpuTests_Drive(ACSRoadNetworkActor& Network)
{
	for (int32 Frame = 0; Frame < 3000; Frame++)
	{
		Network.Tick(1.0f / 30.0f);
		if (!Network.IsBuilding() && !Network.IsUpdatePending() && Network.PendingTiles == 0 && CSMeshWrite::MeshWritesInFlight() == 0) break;
		FlushRenderingCommands();
		if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		FPlatformProcess::Sleep(0.002f);
	}
}

// Count frames, 30 a second: the network's tick, then the render thread.
void CSRoadLanesGpuTests_Frames(ACSRoadNetworkActor& Network, int32 Count)
{
	for (int32 Frame = 0; Frame < Count; Frame++)
	{
		Network.Tick(1.0f / 30.0f);
		FlushRenderingCommands();
	}
}

// The network's traffic lane table against the one written whole from the network its last build built, and the cars on it: lane for lane and
// bit for bit, no successor dangling, every car's next lane a successor of its lane, no rule broken (Lanes.GpuNetwork, Lanes.GpuResync).
void CSRoadLanesGpuTests_Check(FAutomationTestBase& Test, const FString& Label, const ACSRoadNetworkActor& Network, const FCSRoadNetworkPreview& Preview)
{
	FString Error;
	const FSavedNetwork* Roads = Network.RoadsForTest();
	if (!Test.TestNotNull(Label + TEXT(": the network built"), Roads)) return;
	FCSRoadLanesGpuTests_Built Built;
	if (!Test.TestTrue(Label + TEXT(": the whole network builds"), CSRoadLanesGpuTests_Build(Roads->Roads, Roads->Nodes, Roads->bLeftHandTraffic, CSRoadLanesGpuTests_All(Roads->Roads.Num()),
		Built, Error)))
	{
		Test.AddError(Error);
		return;
	}
	FTileNetwork Tiles;
	Tiles.Build(Roads->Roads, Roads->Nodes, FTileFrame());
	FLanesGpu Whole;
	FLaneUpdate Update;
	Update.Graph = &Built.Graph;
	Update.Geometry = Built.Shared;
	Update.Keys = LaneKeys(Built.Graph, Built.Specs, Tiles);
	Update.bReplaceAll = true;
	if (!Test.TestTrue(Label + TEXT(": written whole"), Whole.Update(MoveTemp(Update), Error))) Test.AddError(Error);
	Test.TestEqual(Label + TEXT(": lanes that differ from the table written whole"), CSRoadLanesGpuTests_Differences(Test, Label, Preview.Lanes, Whole), 0);
	CSRoadLanesGpuTests_Clean(Test, Label, Preview.Lanes);
	TArray<uint32> Next;
	const TArray<FGpuLane> Table = CSRoadLanesGpuTests_Lanes(Preview.Traffic, Next);
	const TArray<CSRoadTraffic::FGpuCar> Cars = CSRoadLanesGpuTests_Cars(Preview.Traffic);
	int32 Lost = 0;
	for (const CSRoadTraffic::FGpuCar& Car : Cars) Lost += CSRoadLanesGpuTests_NextKept(Table, Next, Car) ? 0 : 1;
	const CSRoadTraffic::FTrafficStats Stats = Preview.Traffic.ReadStatsForTest();
	Test.AddInfo(FString::Printf(TEXT("%s: %d roads, %d lanes in the table (update %u); %d cars, %d spawned, %d completed, %d lane ends crossed"), *Label, Preview.Lanes.NumRoads(),
		Table.Num(), Preview.Lanes.GetSerial(), Cars.Num(), Stats.Spawned, Stats.Completed, Stats.Transitions));
	Test.TestTrue(Label + TEXT(": cars driving"), Cars.Num() > 0);
	Test.TestEqual(Label + TEXT(": next lanes that are no successor"), Lost, 0);
	Test.TestEqual(Label + TEXT(": rules broken"), CSRoadLanesGpuTests_Broken(Table, Cars, Preview.Traffic.Gap), 0);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadLanesGpuNetworkTest, "PCGPlugins.CSRoadNet.Lanes.GpuNetwork",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadLanesGpuNetworkTest::RunTest(const FString& Parameters)
{
	// A network building in tiles (CSRoadNetworkPreview.h), its cross road dragged step by step, each step's build driven until its tiles have
	// landed and no further (edits do not settle): after each, the traffic's lane table on the GPU is already the network that build built, lane
	// for lane and bit for bit the table written whole from it, no successor dangling (the edit's own update wrote it; a table in step is not
	// written whole once edits settle). The cars drive on, every next lane a successor of their lane; those on the road apart, which no drag
	// reaches, stay on its lanes (the long roads are split anew at each step, their cars go and the spawns bring others). Once edits settle the
	// table is left as it is, the cars go on from lane to lane, and the network's count of driveable lanes is the table's.
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	// The network of both tests (CSRoadLanesGpuTests_Network), its frames until a build's tiles have landed (Drive), and frames as they come.
	ACSRoadSplineActor* Cross = nullptr;
	ACSRoadNetworkActor* Network = CSRoadLanesGpuTests_Network(*this, Cross);
	if (!Network) return false;
	auto Drive = [&]() { CSRoadLanesGpuTests_Drive(*Network); };
	auto Frames = [&](int32 Count) { CSRoadLanesGpuTests_Frames(*Network, Count); };
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	Drive();
	const FCSRoadNetworkPreview* Preview = Network->PreviewForTest();
	if (!TestNotNull(TEXT("built: the preview"), Preview)) return false;
	// The traffic starts on the table a tick or two later (its first reset, its buffers), and drives two seconds.
	for (int32 Frame = 0; Frame < 120 && !Preview->Traffic.IsRunning(); Frame++) Frames(1);
	TestTrue(TEXT("built: the cars drive on the table"), Preview->Traffic.HasLanes() && Preview->Traffic.IsRunning());
	TestTrue(TEXT("built: the table holds the network, in step"), Preview->Lanes.NumRoads() > 0 && !Preview->Lanes.NeedsReplaceAll());
	Frames(60);

	// The table against the one written whole from the network the last build built, and the cars on it (CSRoadLanesGpuTests_Check).
	auto Check = [&](const FString& Label) { CSRoadLanesGpuTests_Check(*this, Label, *Network, *Preview); };
	Check(TEXT("built"));

	// The slots of the road apart's lanes in the table.
	auto ApartSlots = [&]()
	{
		TSet<int32> Out;
		const FSavedNetwork* Roads = Network->RoadsForTest();
		if (!Roads) return Out;
		FTileNetwork Tiles;
		Tiles.Build(Roads->Roads, Roads->Nodes, FTileFrame());
		for (int32 Spec = 0; Spec < Roads->Roads.Num(); Spec++)
		{
			const Bezier4x3& Curve = Roads->Roads[Spec].Curve;
			if (FMath::Abs(Curve.a.z + 450.0f) > 10.0f || FMath::Abs(Curve.d.z + 450.0f) > 10.0f) continue;
			for (const int32 Slot : Preview->Lanes.RoadSlotsForTest(Tiles.Roads[Spec].Key)) Out.Add(Slot);
		}
		return Out;
	};

	// The cross road's north end dragged east, 3 m a step: it crosses the long roads elsewhere each time, and they are split anew.
	int32 Unsettled = 0;
	int32 Watched = 0;
	for (int32 Step = 1; Step <= 4; Step++)
	{
		const FString Label = FString::Printf(TEXT("dragged %d m"), 3 * Step);
		const uint32 Before = Preview->Lanes.GetSerial();
		const int32 Resyncs = Network->LaneResyncsForTest();
		// The cars on the road apart with 40 m or more of their lane ahead (none reaches its end during the step).
		const TSet<int32> Apart = ApartSlots();
		TArray<uint32> Staying;
		{
			TArray<uint32> Next;
			const TArray<FGpuLane> Table = CSRoadLanesGpuTests_Lanes(Preview->Traffic, Next);
			for (const CSRoadTraffic::FGpuCar& Car : CSRoadLanesGpuTests_Cars(Preview->Traffic))
			{
				if (Apart.Contains(Car.Lane) && Table.IsValidIndex(Car.Lane) && Table[Car.Lane].Length - Car.Distance > 40.0f) Staying.Add(Car.Id);
			}
		}
		Cross->Spline->SetLocationAtSplinePoint(1, FVector(300.0 * Step, 30000.0, 0.0), ESplineCoordinateSpace::Local);
		Drive();
		TestEqual(Label + TEXT(": error"), Network->LastError, FString());
		TestTrue(Label + TEXT(": the table written as the edit landed, in step"), Preview->Lanes.GetSerial() > Before && !Preview->Lanes.NeedsReplaceAll());
		Unsettled += Network->IsPreviewPending() && Network->LaneResyncsForTest() == Resyncs ? 1 : 0;
		const TArray<CSRoadTraffic::FGpuCar> Cars = CSRoadLanesGpuTests_Cars(Preview->Traffic);
		int32 Gone = 0;
		for (const uint32 Id : Staying) Gone += Cars.ContainsByPredicate([&Apart, Id](const CSRoadTraffic::FGpuCar& Car) { return Car.Id == Id && Apart.Contains(Car.Lane); }) ? 0 : 1;
		TestEqual(FString::Printf(TEXT("%s: cars on the road apart taken out (of %d)"), *Label, Staying.Num()), Gone, 0);
		Watched += Staying.Num();
		Check(Label);
	}
	TestTrue(FString::Printf(TEXT("dragged: the table written before edits settled (%d of 4 steps)"), Unsettled), Unsettled > 0);
	TestTrue(FString::Printf(TEXT("dragged: cars on the road apart watched (%d)"), Watched), Watched > 0);

	// Edits settled: the lane table, in step, not written again; the cars go on from lane to lane; the counts are the table's.
	const uint32 Dragged = Preview->Lanes.GetSerial();
	for (const double Until = FPlatformTime::Seconds() + 20.0; Network->IsPreviewPending() && FPlatformTime::Seconds() < Until;)
	{
		Frames(1);
		FPlatformProcess::Sleep(0.01f);
	}
	TestFalse(TEXT("settled: edits settled"), Network->IsPreviewPending());
	TestEqual(TEXT("settled: the table not written again"), Preview->Lanes.GetSerial(), Dragged);
	const int32 Crossed = Preview->Traffic.ReadStatsForTest().Transitions;
	Frames(300);
	TestTrue(TEXT("settled: the cars went on from lane to lane"), Preview->Traffic.ReadStatsForTest().Transitions > Crossed);
	const int32 Driveable = Preview->Lanes.ReadStatsForTest().Driveable;
	for (int32 Frame = 0; Frame < 60 && Network->NumTrafficLanes != Driveable; Frame++) Frames(1);
	TestTrue(FString::Printf(TEXT("settled: the network counts the table's driveable lanes (%d, the table %d)"), Network->NumTrafficLanes, Driveable), Driveable > 0 && Network->NumTrafficLanes == Driveable);
	Check(TEXT("settled"));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadLanesGpuResyncTest, "PCGPlugins.CSRoadNet.Lanes.GpuResync",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadLanesGpuResyncTest::RunTest(const FString& Parameters)
{
	// CityEditGpu C3 P7 (CSRoadNetworkPreview.h): Lanes.GpuNetwork's network, built, its traffic's lane table on the GPU then left out of step
	// as an update it refused leaves it (BreakLaneTableForTest). Its cross road dragged 3 m: the edit's own update is taken, the table stays out
	// of step, and once edits settle it is written whole from the network as last built, once (StartLaneResync, LaneResyncsForTest): lane for
	// lane and bit for bit the table written whole from that network. Dragged 3 m more, the table in step, edits settling leaves it as the
	// edit's own update wrote it. The cars drive on from lane to lane all along.
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	// The network of both tests (CSRoadLanesGpuTests_Network), its frames until a build's tiles have landed (Drive), and frames as they come.
	ACSRoadSplineActor* Cross = nullptr;
	ACSRoadNetworkActor* Network = CSRoadLanesGpuTests_Network(*this, Cross);
	if (!Network) return false;
	auto Drive = [&]() { CSRoadLanesGpuTests_Drive(*Network); };
	auto Frames = [&](int32 Count) { CSRoadLanesGpuTests_Frames(*Network, Count); };
	// Frames until the build an edit asked for has landed (Drive), then on until edits have settled and what that asked for has landed (20 s at
	// most).
	auto Settle = [&](const FString& Label)
	{
		Drive();
		TestEqual(Label + TEXT(": error"), Network->LastError, FString());
		for (const double Until = FPlatformTime::Seconds() + 20.0; Network->IsPreviewPending() && FPlatformTime::Seconds() < Until;)
		{
			Frames(1);
			FPlatformProcess::Sleep(0.01f);
		}
		TestFalse(Label + TEXT(": edits settled"), Network->IsPreviewPending());
	};
	Network->Rebuild();
	Settle(TEXT("built"));
	const FCSRoadNetworkPreview* Preview = Network->PreviewForTest();
	if (!TestNotNull(TEXT("built: the preview"), Preview)) return false;
	// The traffic starts on the table a tick or two later (its first reset, its buffers), and drives two seconds.
	for (int32 Frame = 0; Frame < 120 && !Preview->Traffic.IsRunning(); Frame++) Frames(1);
	TestTrue(TEXT("built: the cars drive on the table"), Preview->Traffic.HasLanes() && Preview->Traffic.IsRunning());
	TestTrue(TEXT("built: the table holds the network, in step"), Preview->Lanes.NumRoads() > 0 && !Preview->Lanes.NeedsReplaceAll());
	TestEqual(TEXT("built: the table written whole once edits settled"), Network->LaneResyncsForTest(), 0);
	Frames(60);

	// The table against the one written whole from the network the last build built, and the cars on it (CSRoadLanesGpuTests_Check).
	auto Check = [&](const FString& Label) { CSRoadLanesGpuTests_Check(*this, Label, *Network, *Preview); };
	Check(TEXT("built"));

	// Out of step, as an update the table refused leaves it (CSRoadLanesGpu.h): only a whole update puts it right.
	Network->BreakLaneTableForTest();
	TestTrue(TEXT("marked: the table out of step"), Preview->Lanes.NeedsReplaceAll());
	const uint32 Marked = Preview->Lanes.GetSerial();
	// The cross road's north end dragged east, 3 m a step, as Lanes.GpuNetwork drags it.
	auto Drag = [&](int32 Step) { Cross->Spline->SetLocationAtSplinePoint(1, FVector(300.0 * Step, 30000.0, 0.0), ESplineCoordinateSpace::Local); };
	// The edit's own update taken, the table still out of step: written whole once edits settle, from the network as last built.
	Drag(1);
	Settle(TEXT("dragged 3 m"));
	TestEqual(TEXT("dragged 3 m: the table written whole once edits settled"), Network->LaneResyncsForTest(), 1);
	TestTrue(TEXT("dragged 3 m: the table written since it was marked, in step"), Preview->Lanes.GetSerial() > Marked && !Preview->Lanes.NeedsReplaceAll());
	Check(TEXT("dragged 3 m"));
	// In step: edits settling leaves the table as the edit's own update wrote it.
	Drag(2);
	Settle(TEXT("dragged 6 m"));
	TestEqual(TEXT("dragged 6 m: the table written whole once edits settled"), Network->LaneResyncsForTest(), 1);
	TestFalse(TEXT("dragged 6 m: the table out of step"), Preview->Lanes.NeedsReplaceAll());
	Check(TEXT("dragged 6 m"));
	// The cars go on from lane to lane.
	const int32 Crossed = Preview->Traffic.ReadStatsForTest().Transitions;
	Frames(300);
	TestTrue(TEXT("settled: the cars went on from lane to lane"), Preview->Traffic.ReadStatsForTest().Transitions > Crossed);
	return true;
}

#endif
