// Road networks drawn as splines (ACSRoadSplineActor, or any USplineComponent): every spline point
// a node, every segment one edge, as a USplineComponent segment is a cubic Hermite curve and so
// exactly one cubic Bezier. Points that meet share a node, roads crossing at about the same height
// or ending on another one form junctions there, and the segments of adjustable splines are split
// where too long or turning too much and merged where too short. The result is the snapshot form
// (nodes, and edges naming them by index) that FGraph::Build takes, the edges in an order of their
// own content: the same roads give the same network whatever order the splines come in.
//
// ChainNetwork goes the other way: a snapshot as splines that build back into the same edges.
#pragma once

#include "CSRoadNetworkFile.h"

namespace CSRoad
{
// What a spline point says about its node and about the segment that starts there. Unset values
// are measured (elevation above the ground) or chosen as RoadWorld does (node prefab).
struct FSplinePointData
{
	// Where the node is, from the point: CS2 roads may end off their node's centre.
	FVector3d NodeOffset = FVector3d::ZeroVector;
	FString NodePrefab;
	bool bNodeElevation = false;
	float2 NodeElevation;
	CompositionFlags NodeUpgrade{};
	// The node is an outside connection: its road runs off the map, with no end there.
	bool bOutside = false;
	bool bSegmentElevation = false;
	float2 SegmentElevation;
	// An alley end cut under a main road: its node joins the road it lies on, however many roads end
	// there (two, where an alley crossing straight over meets it).
	bool bJoin = false;

	bool HasNodeOverrides() const { return !NodeOffset.IsZero() || !NodePrefab.IsEmpty() || bNodeElevation || !IsDefault(NodeUpgrade) || bOutside; }
};

// One spline in the network's space (Unity metres, y up). Point i's segment runs to point i + 1;
// a closed spline's last one runs back to point 0.
struct FSplineRoad
{
	// For messages.
	FString Name;
	// Tells the spline apart from the network's others for what derives from it (the batch buildings'
	// plots); 0 when unknown.
	uint64 Id = 0;
	FString Prefab;
	// Every segment's upgrades.
	CompositionFlags Upgrade{};
	// Split and merge its segments, and join roads it crosses or ends on.
	bool bAdjust = true;
	// An alley: where a main road (any road that is not an alley) covers it, it is cut away and its
	// ends join that road. The spline itself never changes, so the alley is back once the road goes.
	bool bAlley = false;
	// Batch buildings stand along it where its road has plots (CSCityGarage's driveways have none). Not the network's
	// concern: the conversion ignores it.
	bool bPlots = true;
	bool bClosed = false;
	TArray<FVector3d> Points;
	// Hermite tangents per unit of the segment parameter, as a USplineComponent keeps them.
	TArray<FVector3d> Arrive;
	TArray<FVector3d> Leave;
	// Per segment: a straight line whatever the tangents.
	TArray<bool> Linear;
	TArray<FSplinePointData> Data;
};

// A spline segment as the network reads it: the cubic Bezier its Hermite tangents make. Splines are worked on in double: a fixed
// spline's points and tangents, read back as they were written, give its edges' float control points bit for bit.
struct FCSRoadSplineNetwork_Curve
{
	FVector3d A = FVector3d::ZeroVector;
	FVector3d B = FVector3d::ZeroVector;
	FVector3d C = FVector3d::ZeroVector;
	FVector3d D = FVector3d::ZeroVector;

	FVector3d Position(double T) const
	{
		const double S = 1.0 - T;
		return A * (S * S * S) + B * (3.0 * S * S * T) + C * (3.0 * S * T * T) + D * (T * T * T);
	}

	FVector3d Tangent(double T) const
	{
		const double S = 1.0 - T;
		return (B - A) * (3.0 * S * S) + (C - B) * (6.0 * S * T) + (D - C) * (3.0 * T * T);
	}

	FVector3d Curvature(double T) const { return ((C - B * 2.0 + A) * (1.0 - T) + (D - C * 2.0 + B) * T) * 6.0; }

	void Split(double T, FCSRoadSplineNetwork_Curve& Left, FCSRoadSplineNetwork_Curve& Right) const
	{
		const FVector3d AB = FMath::Lerp(A, B, T);
		const FVector3d BC = FMath::Lerp(B, C, T);
		const FVector3d CD = FMath::Lerp(C, D, T);
		const FVector3d ABC = FMath::Lerp(AB, BC, T);
		const FVector3d BCD = FMath::Lerp(BC, CD, T);
		const FVector3d P = FMath::Lerp(ABC, BCD, T);
		Left = { A, AB, ABC, P };
		Right = { P, BCD, CD, D };
	}

	// The part from T0 to T1.
	FCSRoadSplineNetwork_Curve Cut(double T0, double T1) const
	{
		FCSRoadSplineNetwork_Curve Head = *this;
		FCSRoadSplineNetwork_Curve Tail;
		if (T1 < 1.0) Split(T1, Head, Tail);
		if (T0 <= 0.0) return Head;
		FCSRoadSplineNetwork_Curve Part;
		Head.Split(T0 / T1, Tail, Part);
		return Part;
	}

	// Moves an end together with its control point, so the end tangent stays.
	void MoveStart(const FVector3d& To)
	{
		B += To - A;
		A = To;
	}

	void MoveEnd(const FVector3d& To)
	{
		C += To - D;
		D = To;
	}

	// A straight segment's control points: a third and two thirds of the way from its start to its end.
	void Straighten()
	{
		B = FMath::Lerp(A, D, 1.0 / 3.0);
		C = FMath::Lerp(A, D, 2.0 / 3.0);
	}

	FBox3d Box() const
	{
		FBox3d Result(A, A);
		Result += B;
		Result += C;
		Result += D;
		return Result;
	}
};

// Segment I of a spline (to the next point; a closed spline's last back to point 0) as its piece starts out: its control points a third
// of its end tangents in, a straight one's (Linear) on the line between its ends. Every point needs both tangents.
inline FCSRoadSplineNetwork_Curve CSRoadSplineNetwork_Segment(const FSplineRoad& Road, int32 I)
{
	const int32 J = (I + 1) % Road.Points.Num();
	FCSRoadSplineNetwork_Curve Curve;
	Curve.A = Road.Points[I];
	Curve.B = Road.Points[I] + Road.Leave[I] / 3.0;
	Curve.C = Road.Points[J] - Road.Arrive[J] / 3.0;
	Curve.D = Road.Points[J];
	if (Road.Linear.IsValidIndex(I) && Road.Linear[I]) Curve.Straighten();
	return Curve;
}

struct FSplineNetworkSettings
{
	// Longer segments are split (0: never).
	double MaxEdgeLength = 96.0;
	// Segments whose heading changes by more (radians) are split (0: never).
	double MaxEdgeTurn = UE_DOUBLE_PI / 6.0;
	// Segments whose ends are closer are merged into their neighbour where the point between them is
	// a plain bend of one spline; splits never go below it.
	double MinEdgeLength = 8.0;
	// Points or compatible end-of-lane ports this close share a node; a road ending this close to another joins it. Points
	// of fixed splines only ever share a node within a centimetre.
	double SnapDistance = 1.0;
	// Roads crossing at most this far apart in height meet in a junction; farther, one passes over.
	double JunctionHeight = 2.0;
	// Lane ports use the same handedness as the rendered edge composition.
	bool bLeftHandTraffic = false;
	// An alley is cut back this far from a main road's edge, past its own half width.
	double AlleyClearance = 1.0;
	// The ground is made under the roads (a network that builds its own ground, CSCityGround.h): a road no spline lifts stands on it,
	// its elevation 0, whatever the terrain says. Off: elevations are measured from the terrain, or the plane y = 0, and a road over
	// it is a bridge, its deck and rails with it.
	bool bOnGround = false;
};

// One physical driving-lane port at an open spline end, in the road's coordinate space (metres, y up).
// A two-way lane still has one port, allowing both travel directions. Sidewalks/parking are excluded.
struct FSplineLanePort
{
	int32 Point = 0;
	int32 Lane = 0;
	FVector3d Position = FVector3d::ZeroVector;
	FVector3d Outward = FVector3d::ZeroVector;
	bool bIncoming = false;
	bool bOutgoing = false;
};

TArray<FSplineLanePort> BuildSplineLanePorts(FAssets& Assets, const FSplineRoad& Road, bool bLeftHandTraffic = false);

struct FSplineNetworkStats
{
	// Made where splines cross or one ends on another.
	int32 Junctions = 0;
	// Segments added by splitting for length or turn.
	int32 Splits = 0;
	// Segments merged away for being short.
	int32 Merges = 0;
	// Segments shorter than the snap distance, left out.
	int32 Dropped = 0;
	// Stretches of alley cut away under main roads.
	int32 AlleyCuts = 0;
	// Milliseconds: ordering the splines, alleys giving way, points to nodes, roads ending on roads,
	// crossings, merging and splitting, and the snapshot form.
	double SortMs = 0.0;
	double AlleyMs = 0.0;
	double NodeMs = 0.0;
	double JoinMs = 0.0;
	double CrossMs = 0.0;
	double ShapeMs = 0.0;
	double OutputMs = 0.0;
	// With a cache (BuildSplineNetwork): whether every spline was converted (else only those around the
	// ones that changed, and the counts above are theirs), how many splines changed, how many were
	// converted and in how many rounds; milliseconds finding what changed (with every spline converted
	// after all, trying not to) and putting the edges made again among the others.
	bool bWhole = true;
	int32 Changed = 0;
	int32 Converted = 0;
	int32 Rounds = 0;
	double DiffMs = 0.0;
	double MergeMs = 0.0;
	// Source comparisons and spatial candidates, rather than the size of the cached network.
	bool bInputDelta = false;
	int32 ComparedSplines = 0;
	int32 QueriedSplines = 0;
	// Cached edge records tested for influence, and unchanged boundary neighbours found by adjacency.
	int32 QueriedEdges = 0;
	int32 BoundaryEdges = 0;
	// Persistent snapshots: records written in their existing slots, without assembling the network.
	bool bPatchedSlots = false;
	int32 WrittenRoads = 0;
	int32 WrittenNodes = 0;
	int32 CopiedSnapshotRecords = 0;
	// With bVerify: values that differ from converting every spline, which is then used instead.
	int32 Mismatches = 0;
};

// What a build changed against the one before it, by content: an edge or node that moved or changed is
// one removed and one added. Indices into this build's output (added) and the last one's (removed), in
// order.
struct FSplineNetworkDiff
{
	// Against the build before; otherwise everything is new.
	bool bValid = false;
	// BuildSnapshot only: unchanged records retain their slots, against this exact snapshot.
	// Weak ownership keeps the two-buffer snapshot pool reusable by downstream consumers.
	bool bStableSlots = false;
	TWeakPtr<const FSavedNetwork> BaseSnapshot;
	TArray<int32> AddedRoads;
	TArray<int32> RemovedRoads;
	TArray<int32> AddedNodes;
	TArray<int32> RemovedNodes;
	// Source edits for consumers whose inputs are the drawn curves, including plot-only changes.
	// Changed indices address the current spline array; removed ids address the previous cache.
	bool bSplineChangesValid = false;
	TArray<int32> ChangedSplines;
	TArray<uint64> RemovedSplines;
};

// Changes since the cache's last successful build. Updated also includes unchanged inputs whose
// array index moved (RemoveAtSwap, for example). Unlisted inputs retain both content and index.
// Keep accumulating until a build succeeds; pass nullptr when this contract cannot be guaranteed.
struct FSplineInputDelta
{
	TMap<uint64, int32> Updated;
	TSet<uint64> Removed;

	void Update(uint64 Id, int32 Index) { Removed.Remove(Id); Updated.Add(Id, Index); }
	void Remove(uint64 Id) { Updated.Remove(Id); Removed.Add(Id); }
	void Reset() { Updated.Reset(); Removed.Reset(); }
};

// What a build leaves for the next one (BuildSplineNetwork with a cache): the splines, told apart by
// FSplineRoad::Id, and the network they made, so that the next build converts only around the splines
// that changed.
class FSplineNetworkCache
{
public:
	FSplineNetworkCache();
	~FSplineNetworkCache();
	void Reset();
	// Immutable output for asynchronous consumers. Reuses an unreferenced older buffer, catching it up
	// with the last delta. Ordinary edits patch slots; structural edits may assemble a fresh snapshot.
	bool BuildSnapshot(FAssets& Assets, const TArray<FSplineRoad>& Splines, const FSplineNetworkSettings& Settings, const FSavedTerrain* Terrain,
		TSharedPtr<FSavedNetwork>& Out, FSplineNetworkStats& Stats, FString& Error, bool bVerify = false, const FSplineInputDelta* InputDelta = nullptr);
	// Geometry's deterministic processing order, independent of persistent record slots. Only sorts
	// the requested subset, and only when Roads belongs to this cache's current snapshot.
	bool OrderRoads(const TArray<FRoadSpec>& Roads, TArray<int32>& Indices) const;

	// What the last build changed against the one before it.
	FSplineNetworkDiff Diff;

	struct FState;
	TUniquePtr<FState> State;

private:
	TSharedPtr<FSavedNetwork> CurrentOutput;
	TSharedPtr<FSavedNetwork> SpareOutput;
	TArray<int32> OutputRoadChanges;
	TArray<int32> OutputNodeChanges;
	bool bSpareDelta = false;
};

// Terrain (optional) is the ground elevations are measured from; without it, the plane y = 0.
// Alleys give way first: the stretches a main road covers (at most JunctionHeight apart in height)
// are cut away, and the cut ends are pulled onto the main road, where they join it like any road
// ending on another one; an alley crossing straight over meets it in one crossing.
//
// Cache (optional) holds the last build. When that was of the same prefab data, settings and terrain, and
// every spline has an id of its own, only the splines around those that changed are converted again: the
// edges near the change are made again from them, the others are taken as the last build made them, and
// the network comes out as converting every spline makes it (bVerify converts every spline as well and
// compares; on a difference it logs it and keeps that conversion). The cache then holds this build, and
// its Diff what this build changed.
bool BuildSplineNetwork(FAssets& Assets, const TArray<FSplineRoad>& Splines, const FSplineNetworkSettings& Settings, const FSavedTerrain* Terrain,
	TArray<FSavedNode>& OutNodes, TArray<FRoadSpec>& OutRoads, FSplineNetworkStats& OutStats, FString& OutError, FSplineNetworkCache* Cache = nullptr,
	bool bVerify = false, const FSplineInputDelta* InputDelta = nullptr);

// A snapshot (nodes and the source edges referencing them) as fixed splines. Edges are chained
// where the road goes on: same prefab and upgrades, the next edge starting where the last one
// ended, and at a junction only straight on. Every node's and edge's data is kept, so the splines build
// back into the same edges, in their content order rather than the snapshot's.
void ChainNetwork(const TArray<FSavedNode>& Nodes, const TArray<FRoadSpec>& Roads, TArray<FSplineRoad>& OutSplines);
}

// The network's space (Unity metres, y up) to an actor's (cm, z up) and back, both exact: ACSRoadNetworkActor's splines are read and
// what is built from them is placed with these.
inline FVector CSRoadNetworkActor_ToUnreal(const FVector3d& V) { return FVector(V.X, -V.Z, V.Y) * 100.0; }
inline FVector3d CSRoadNetworkActor_ToUnity(const FVector& V) { return FVector3d(V.X, V.Z, -V.Y) / 100.0; }
