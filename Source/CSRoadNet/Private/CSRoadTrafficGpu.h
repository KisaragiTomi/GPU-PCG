// The road network's traffic on the GPU (CityEditGpu C4, 2026-11-19; CityEditGpu_Plan.md 3.3): passenger cars following the whole network's
// lanes (CSRoadLanes.h), a preview, not CS2's citizen, destination or service simulation. It replaced the CPU simulation
// (CSRoadTrafficSimulation.h, deleted with the two instanced static meshes it drew through) because the user decided on 11-18 that traffic keeps
// running in the editor all the time: the game thread now only counts the fixed steps that are due and hands them to the render thread
// (FSimulation::Advance), whatever the number of cars. Shaders: CSRoadTraffic.usf. Tests: Tests/CSRoadTrafficTests.cpp (PCGPlugins.CSRoadNet.Traffic.*).
//
// What lives where:
//  - The lanes: a 48-byte FGpuLane each (length, speed limit, flags, junction, signal, successors, first curve, first arc length, and a lane
//    table's nodes and source; CSRoadLanesGpu.h), the successors, the curves (three float4 a Bezier4x3, Unity metres) and the arc-length tables
//    (64 entries a curve and one more a lane, FRoadLane::Distances' rule; the record says where each part starts). From one of two sources: a
//    lane table on the GPU (CityEditGpu C3, CSRoadLanesGpu.h; UseLanes, UpdateLanes), made and kept up to date there road by road, in slots;
//    or a table of the CPU's lanes (FLaneTable, SetLanes), uploaded whole and packed: the tests' lanes and, while CSRoad.LanesGpu is 0, the
//    preview's (ACSRoadNetworkActor::BuildPreview). Where a road is split into segments, its lanes meet end to start through a connector
//    shorter than 1 cm, which is not driveable: there the lane before leads straight on to the lane after, no junction in between. Until the
//    fix of 2026-11-19 (and in the CPU version) that connector was the lane's only way on, so every car left the network at the end of its
//    segment and none reached a real junction (Traffic.Network: 54 of 80 connectors, 64 of 74 edge lanes dead ends; now 10).
//  - The cars (FGpuCar, 64 bytes): one slot each, at most 4,096 (capacity: the vehicle count rounded up to 64); id, lane, next lane, distance,
//    speed and up to four tails. Only the GPU holds them; tests read them back.
//  - The instances: two pairs of instance rows and counters (CSGpuSharedLayout.ush, five float4 a slot; the counter is the capacity, an empty
//    slot's row is hidden) that UCSGpuInstancedMeshComponent draws through SetInstanceSourceGPU: the body (the vehicle mesh, or SM_TrafficBox)
//    and the cabin (SM_TrafficBox, only without a vehicle mesh). The component reads them where the steps write them.
//
// Starting and another vehicle count wait for nothing (since 2026-11-19; before, every level open waited for the render thread 5 times, from
// 15 ms to 1.5 s at an open, and each new count 5 times more, 16-46 ms). The cars', counters' and instance buffers are made once, for 4,096 cars
// (0.9 MB), by the first Reset's first render command (FSimulation::EnsureBuffers): every command after it finds them, render commands running
// in order, and the game thread hands the instance buffers to the components when it sees them made (PollBuffers, a tick or two later; until
// then the cars drive undrawn). A new count changes only the slots the passes use, so the components keep what they were given. The default
// body and cabin are SM_TrafficBox (/PCGPlugins/CSRoadNet/Traffic, the engine's cube with Nanite on, made by Saved/CityEditGpu_Wave3/C/
// MakeTrafficBox.py): a Nanite base mesh puts the instanced components on their Nanite path, which draws the asset's own Nanite data through
// GPU-Scene and builds no mesh of its own. Their other path (a vehicle mesh without Nanite; the engine's cube when the box is missing) builds
// one, an allocation and an upload with a wait each, a component, when it is first handed the rows: those were 4 of the 5 waits, the 5th the
// buffers made and waited for here. The box draws as the cube did (its material, BasicShapeMaterial, is used with Nanite already).
//
// A fixed step of 1/30 s (the game thread's clock catches up 0.25 s at most, so a hitch runs 8 steps at most) is four compute passes, seven once a
// second: clear the lanes' occupant lists and the junctions; occupy (each car lists its front and each tail's front on their lanes, and a car on a
// connector holds its junction: the lowest id wins, atomics); plan (each car works out its move as below as if the junctions it reaches were free
// and bids for each junction it would enter, atomic minimum of the ids); move (the same again, now a junction is open only to the car whose bid won
// it: one car per junction, the lowest id first, as the CPU's car order had it); and every 30th step clear, occupy and spawn (one group of 256).
// A car reads only what occupy copied of the others, so nothing depends on the order the threads run in, and 30 and 60 frames a second run the
// same steps bit for bit. A frame's steps and one more pass, which writes the instance rows (each car sampled on its lane's curve by the arc-length
// table, FRoadLane::Sample's rule), go in one render command; nothing comes back but the counters, read back without waiting once a second
// (NumTrafficVehicles). Measuring: Insights scopes CSRoadTraffic_Tick (the game thread's whole share a frame), CSRoadTraffic_Step (counting and
// enqueueing the steps), CSRoadTraffic_Gpu (the render thread's graph); TrafficGameThreadMs on the network; CSRoad.Traffic.Log 1 logs it a second.
//
// A car's move, the CPU's rules kept (metres and seconds): it may go as far as the nearest occupant ahead less a separation (4.2 m car + Gap,
// 0.5-20 m, default 2), looking over up to 8 lanes ahead while the lane has exactly one successor; before a connector it slows to
// sqrt(v_turn^2 + 8 d) (connector speed limit 8 m/s) and stops 2.35 m before the lane's end unless it may enter: green, the junction open to it,
// and room for the whole car on the connector's exit. Speed: min(limit, sqrt(8 x free distance)), changed by at most -6 / +2.5 m/s a second, and
// the move never past the free distance. Through every lane end it reaches: a lane leading nowhere ends its trip (the slot is freed and counted
// as completed); a connector it may not enter stops it there; else the lane left becomes a tail and the next lane is chosen at random among the
// driveable successors. A tail goes once the front is a separation past its lane's end; a fifth tail drops the oldest.
// Signals: each approach of a junction with traffic lights (its road's composition) has 8 s of green in each 10, then 2 s of all red, in turn
// (integer steps: 300 a phase, 240 of them green). Spawning: every second, at most one car on each driveable lane that is not a connector, its
// front two separations from the start (SpawnDistance: 12.4 m with the default gap), where no car or tail is within a separation and a metre;
// lanes in order until the vehicle count is reached; a reset does up to 256 rounds, each 20 m (or a separation, if longer) further along. A car
// enters a lane only once the lane's first car is two separations in, so a new car put there still lets the junction behind it through (the CPU
// version put it one separation in, which closed the lane to the junction until the new car drove off, and with cars to spare each second's spawn
// closed the lane starts again: in Traffic.Network 10 s in, 7 of the 10 cars waiting at a lane's end waited on such a lane, 2 now; lane changes
// and completions otherwise the same). A lane takes a new car from 18.6 m long (12.4 before), so that network's reset places 232 cars, not 256,
// and the spawns of the next seconds fill the count (256 at 10 s). Random choices hash the car's id, the step, the lane and the seed (PCG): a car turns the
// same way whichever thread runs it.
//
// Lanes rebuilt. A table of the CPU's (a new preview, FSimulation::SetLanes): a lane is known by a hash of its curves, length and flags
// (FLaneTable::Keys). With the same settings the cars are carried over: a car on a lane whose key is still there keeps its place, speed and id on
// that lane's new index, its next lane while that is still a successor (else it chooses again) and its tails on unchanged lanes; a car on a
// changed lane goes, and the next spawn fills the count up again. Otherwise (first time, settings changed) the traffic starts afresh. A lane
// table on the GPU (UpdateLanes, each time an edit's roads land; CityEditGpu C3): the same rule group by group, in the update's own graph
// (TrafficRepairCS): a car on a lane the update rewrote or let go goes to the lane of the same road or node whose content key its lane had, or
// is taken out. Switching between the two sources carries no car over (another index space), nor does a table reset since the cars came onto
// it (FLanesGpu::Reset forgets the groups the repair goes by): the traffic waits for the next Reset.
// What changed with the lane table on the GPU (the user, 11-30): its lanes are in slot order, not FRoadLanes' order, so the spawns go lane by
// lane in another order and a car's random turns (hashed with the lane's index) are other than on the CPU's table, both as deterministic; and
// while a road is dragged its edits land every round, so the cars on the lanes whose geometry changes go every round and the spawns bring the
// count back (on the CPU's table, once the edits had settled).
//
// Differences from the CPU version: random turns are hashed, not a sequence (different routes for the same seed); a car looking ahead sees the bid
// of a car entering a junction in the same step whatever their ids (the CPU's car order showed it only to the cars after), so a lower id may brake
// a step earlier; entering, the lowest id wins as before. A road's segments join into one way on, and new cars go two separations in, not one
// (above). Spawns come every 30 steps exactly (the CPU's double clock drifted to 31 now and then); signal phases are counted in whole steps; a car
// keeps at most four tails; a car crosses at most 16 lane ends a step; the cars draw at the last step's positions (30 Hz, as before). The draw
// rows are network space (cm), the components hang under the network's root.
#pragma once

#include "CoreMinimal.h"
#include "CSRoadCore.h"
#include "CSRoadLanesGpu.h"
#include "RenderGraphDefinitions.h"
#include "RenderGraphResources.h"

namespace CSRoadTraffic
{
inline constexpr float CarLength = 4.2f;
inline constexpr double StepSeconds = 1.0 / 30.0;
// A frame catches up at most this much simulated time (seconds), so that an editor hitch does not teleport the cars.
inline constexpr double MaxCatchUp = 0.25;
inline constexpr int32 StepsPerSpawn = 30;
inline constexpr int32 MaxCars = 4096;
inline constexpr int32 MaxTails = 4;
inline constexpr int32 CurveSteps = 64;
inline constexpr int32 ResetRounds = 256;
inline constexpr float DefaultSpeedLimit = 13.888889f;

// A lane as the passes read it (CSRoadTraffic.usf FTrafficLane): a lane table's record (CSRoadLanesGpu.h); a CPU table's leaves its nodes and
// source none and numbers its junctions densely.
using FGpuLane = CSRoad::FGpuLane;

// A car as the GPU holds it (CSRoadTraffic.usf FTrafficCar); Id 0xFFFFFFFF is an empty slot.
struct FGpuCar
{
	uint32 Id = MAX_uint32;
	int32 Lane = INDEX_NONE;
	int32 Next = INDEX_NONE;
	float Distance = 0.0f;
	float Speed = 0.0f;
	uint32 TailCount = 0;
	int32 TailLane[MaxTails] = { INDEX_NONE, INDEX_NONE, INDEX_NONE, INDEX_NONE };
	float TailTravel[MaxTails] = { 0.0f, 0.0f, 0.0f, 0.0f };
	uint32 Pad[2] = { 0, 0 };

	bool IsEmpty() const { return Id == MAX_uint32; }
};
static_assert(sizeof(FGpuCar) == 64, "FGpuCar must match CSRoadTraffic.usf");

// What the simulation reads of a lane besides its curves.
struct FLane
{
	float Length = 0.0f;
	float SpeedLimit = DefaultSpeedLimit;
	bool bDriveable = true;
	bool bConnector = false;
	// The node a connector crosses (0: none; only connectors reserve).
	int32 Junction = 0;
	int32 SignalGroup = INDEX_NONE;
	int32 SignalGroups = 0;
	TArray<int32, TInlineAllocator<4>> Next;
};

// The lanes as uploaded, in the preview's order.
class FLaneTable
{
public:
	// A lane with its curves (Unity metres, travel order) and its arc-length table (CurveSteps entries a curve and one more). Without curves, a
	// straight lane of its length along +x at z = 10 m x its index (the tests' lanes).
	void Add(const FLane& Lane, TConstArrayView<CSRoad::Bezier4x3> LaneCurves = {}, TConstArrayView<float> LaneDistances = {});
	int32 Num() const { return Lanes.Num(); }

	TArray<FGpuLane> Lanes;
	TArray<uint32> Next;
	TArray<FVector4f> Curves;
	TArray<float> Distances;
	// A lane's identity across rebuilds: a hash of its curves, length, and whether it is driveable and a connector.
	TArray<uint64> Keys;
	int32 NumJunctions = 0;
	// The curves' control points, network space (cm).
	FBox Bounds = FBox(ForceInit);

private:
	TMap<int32, int32> Junctions;
};

// How the cars are drawn, in the car's frame (cm; x along the lane, z up): each part's scale of its mesh, where the mesh's origin goes, and the
// culling sphere (centre, radius).
struct FShape
{
	FVector3f BodyScale = FVector3f(4.2f, 1.8f, 0.9f);
	FVector3f BodyOffset = FVector3f(0.0f, 0.0f, 55.0f);
	FVector4f BodySphere = FVector4f(0.0f, 0.0f, 55.0f, 232.9f);
	FVector3f CabinScale = FVector3f(2.1f, 1.5f, 0.6f);
	FVector3f CabinOffset = FVector3f(-25.0f, 0.0f, 120.0f);
	FVector4f CabinSphere = FVector4f(-25.0f, 0.0f, 120.0f, 132.5f);
	bool bCabins = true;

	// The old preview's look: a vehicle mesh (+X forward) fitted to 4.2 x 1.8 x 1.5 m, or without one a 4.2 x 1.8 x 0.9 m body and a
	// 2.1 x 1.5 x 0.6 m cabin of the cube (MeshBounds: the body mesh's, CabinBounds: the cabin mesh's), 10 cm above the lane.
	static FShape Make(const FBox& MeshBounds, bool bVehicleMesh, const FBox& CabinBounds);
};

// The GPU's counters (FSimulation::ReadStatsForTest).
struct FTrafficStats
{
	int32 Alive = 0;
	int32 Completed = 0;
	int32 Transitions = 0;
	int32 NextId = 0;
	int32 Spawned = 0;
};

// The render thread's side (CSRoadTrafficGpu.cpp): the lanes', cars' and instances' buffers; and what one render command does.
class FGpuState;
struct FCommand;

// One network's traffic. Game thread; it only enqueues render commands and never waits for one.
class FSimulation
{
public:
	FSimulation();
	~FSimulation();
	FSimulation(const FSimulation&) = delete;
	FSimulation& operator=(const FSimulation&) = delete;

	// m/s, clamped to 0-55 by Reset; m, clamped to 0.5-20 by Reset.
	float MaxSpeed = DefaultSpeedLimit;
	float Gap = 2.0f;
	bool bSignals = true;
	FShape Shape;

	// New lanes. bCarryOver: the cars driving now stay where their lanes are unchanged (else the traffic stops until Reset). Before the first
	// Reset the lanes wait for it.
	void SetLanes(FLaneTable&& Table, bool bCarryOver);
	// CityEditGpu C3: the cars drive on Lanes' table from now on (a table on the GPU, CSRoadLanesGpu.h); HasLanes and the bounds follow it.
	// Coming from another table, or from this one before its last FLanesGpu::Reset, the cars are not carried over: the traffic stops until Reset.
	void UseLanes(const CSRoad::FLanesGpu& Lanes);
	// CityEditGpu C3: Lanes updated (FLanesGpu::Update) and, in the same graph, the cars driving on it carried over (TrafficRepairCS) and drawn
	// again; then UseLanes. False: Lanes refused the update (nothing changed; OutError says why).
	bool UpdateLanes(CSRoad::FLanesGpu& Lanes, CSRoad::FLaneUpdate&& Update, FString& OutError);
	// The lanes are gone (the network's preview is being made again): nothing drives or shows until SetLanes, the cars are kept for it.
	void RetireLanes();
	// Every car gone and Count placed afresh (at most MaxCars), the clock at 0. The first has the buffers made, for MaxCars, on the render thread
	// (EnsureBuffers); after it a count only changes the slots the passes use.
	void Reset(int32 Count, uint32 Seed);
	// True once, the first call after the buffers the first Reset asked for have been made: GetRows and GetCounter are valid from then on, and
	// the components can be handed them. Until then the commands are on their way behind the buffers' and the cars drive, undrawn.
	bool PollBuffers();
	// The fixed steps Seconds brings (bounded catch-up; NaN and negative ignored) enqueued with the instances' rewrite. Returns how many.
	int32 Advance(double Seconds);
	// The stats read back with the next step (no wait; GetAliveEstimate a frame or two later).
	void RequestStats() { bWantStats = true; }

	bool IsRunning() const { return bRunning; }
	bool HasLanes() const { return bLanes; }
	uint64 GetSteps() const { return Steps; }
	int32 GetTargetPopulation() const { return Target; }
	// The slots the passes use: the vehicle count rounded up to 64 (the counter the components read says as many).
	uint32 GetCapacity() const { return Capacity; }
	// The slots the instance buffers have room for, whatever the count: what the components are told.
	static uint32 GetRowCapacity() { return uint32(MaxCars); }
	int32 GetAliveEstimate() const;
	// Whether the buffers have been asked for (the first Reset): commands go to the GPU from then on.
	bool HasGpuState() const { return bBuffersRequested; }
	// The instance rows and counter of the bodies (bCabins false) or the cabins: valid once PollBuffers has seen them made.
	const TRefCountPtr<FRDGPooledBuffer>& GetRows(bool bCabins) const { return bCabins ? CabinRows : BodyRows; }
	const TRefCountPtr<FRDGPooledBuffer>& GetCounter(bool bCabins) const { return bCabins ? CabinCounter : BodyCounter; }
	// Where the cars can be (network space, cm): the lanes' bounds grown by a car.
	FBox GetBounds() const { return Bounds; }

	// What the game thread handed the render thread since the simulation was made: render commands, and bytes of data (lanes, remaps, tests' cars;
	// a step hands none).
	int64 GetCommandsEnqueued() const { return CommandsEnqueued; }
	int64 GetBytesHandedOver() const { return BytesHandedOver; }

	// Where a new car's front goes on its lane (m): two separations in. A car enters a lane only once the lane's first car is that far in
	// (TrafficCanEnter), so a new car put there leaves the lane open to the junction behind it.
	static float SpawnDistance(float InGap);

	// Tests, blocking: the cars slot by slot, the counters, a part's instance rows; cars written into slots 0.. (the rest emptied), the rows drawn;
	// the lanes on the GPU, their successors and curves.
	TArray<FGpuCar> ReadCarsForTest() const;
	FTrafficStats ReadStatsForTest() const;
	TArray<FVector4f> ReadRowsForTest(bool bCabins) const;
	void WriteCarsForTest(TConstArrayView<FGpuCar> Cars);
	void ReadLanesForTest(TArray<FGpuLane>& OutLanes, TArray<uint32>& OutNext, TArray<FVector4f>& OutCurves) const;

private:
	TSharedPtr<FGpuState, ESPMode::ThreadSafe> Gpu;
	// The lanes waiting for the first Reset.
	TUniquePtr<FLaneTable> Pending;
	// The lane table on the GPU the cars drive on (UseLanes); none: the simulation's own table (SetLanes).
	TSharedPtr<CSRoad::FLanesGpuData, ESPMode::ThreadSafe> LaneSource;
	// Its FLanesGpu::GetResets when the cars came onto it: a reset since forgets the groups the repair finds lanes by.
	uint32 LaneResets = 0;
	// The keys of the lanes on the GPU (or pending).
	TArray<uint64> Keys;
	FBox Bounds = FBox(ForceInit);
	TRefCountPtr<FRDGPooledBuffer> BodyRows;
	TRefCountPtr<FRDGPooledBuffer> BodyCounter;
	TRefCountPtr<FRDGPooledBuffer> CabinRows;
	TRefCountPtr<FRDGPooledBuffer> CabinCounter;
	double Remainder = 0.0;
	uint64 Steps = 0;
	int32 SpawnClock = 0;
	int32 Target = 0;
	uint32 Seed = 1;
	uint32 Capacity = 0;
	bool bLanes = false;
	bool bRunning = false;
	bool bWantStats = false;
	bool bBuffersRequested = false;
	int64 CommandsEnqueued = 0;
	int64 BytesHandedOver = 0;

	// The cars', counters' and instance buffers, for MaxCars, asked of the render thread the first time (one command, no wait).
	void EnsureBuffers();
	void UploadLanes(FLaneTable&& Table);
	// A command with the settings as they are now; enqueued (counted in CommandsEnqueued).
	FCommand MakeCommand() const;
	void Enqueue(FCommand&& Command);
	// What a lane table's update runs after its passes: the cars carried over and drawn again (UpdateLanes).
	CSRoad::FLanesAfter MakeRepair() const;
};
}
