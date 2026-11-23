#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Async/TaskGraphInterfaces.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSGpuInstancedNaniteComponent.h"
#include "CSMesh.h"
#include "CSMeshWrite.h"
#include "CSRoadBridgePlacement.h"
#include "CSRoadLanes.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadNetworkContent.h"
#include "CSRoadNetworkPreview.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "CSRoadTrafficGpu.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/PlatformTime.h"
#include "Misc/ScopeExit.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"

#include <limits>

// The traffic on the GPU (CityEditGpu C4, CSRoadTrafficGpu.h). Traffic.* are the checks of the standalone TrafficBridgeTests.cpp (built with cl.exe
// against the CPU simulation until it was deleted), run on the GPU simulation and read back after every step: no overlap on a lane or across a lane
// end, one car a junction, 30 and 60 frames a second the same bit for bit, braking behind a short boundary, a blocked exit, signals, a merge under
// sustained load. Then what is new: cars carried over to rebuilt lanes, the rows the cars are drawn with, the game thread doing no work a car, and
// a network opened with traffic on, or given another count, waiting for nothing (Traffic.NoWait).
// Bridge.Placement is the standalone file's other half (CSRoadBridgePlacement.h, the CPU's), moved here with it.

namespace
{
CSRoadTraffic::FLane CSRoadTrafficTests_Lane(float Length, bool bConnector = false, int32 Junction = 0)
{
	CSRoadTraffic::FLane Lane;
	Lane.Length = Length;
	Lane.bConnector = bConnector;
	Lane.Junction = Junction;
	return Lane;
}

CSRoadTraffic::FGpuCar CSRoadTrafficTests_Car(uint32 Id, int32 Lane, float Distance, int32 Next, float Speed = 0.0f)
{
	CSRoadTraffic::FGpuCar Car;
	Car.Id = Id;
	Car.Lane = Lane;
	Car.Distance = Distance;
	Car.Next = Next;
	Car.Speed = Speed;
	return Car;
}

// A straight lane of Length along +x at height 0 and z = Z (Unity metres).
CSRoad::Bezier4x3 CSRoadTrafficTests_Straight(float Length, float Z)
{
	return CSRoad::Bezier4x3(CSRoad::float3(0.0f, 0.0f, Z), CSRoad::float3(Length / 3.0f, 0.0f, Z), CSRoad::float3(Length * 2.0f / 3.0f, 0.0f, Z), CSRoad::float3(Length, 0.0f, Z));
}

// The lanes uploaded without carrying anything over, and Count cars placed afresh.
void CSRoadTrafficTests_Start(CSRoadTraffic::FSimulation& Simulation, const TArray<CSRoadTraffic::FLane>& Lanes, int32 Count, uint32 Seed)
{
	CSRoadTraffic::FLaneTable Table;
	for (const CSRoadTraffic::FLane& Lane : Lanes) Table.Add(Lane);
	Simulation.SetLanes(MoveTemp(Table), false);
	Simulation.Reset(Count, Seed);
}

TArray<CSRoadTraffic::FGpuCar> CSRoadTrafficTests_Driving(const CSRoadTraffic::FSimulation& Simulation)
{
	TArray<CSRoadTraffic::FGpuCar> Out = Simulation.ReadCarsForTest();
	Out.RemoveAll([](const CSRoadTraffic::FGpuCar& Car) { return Car.IsEmpty(); });
	return Out;
}

// The CPU tests' Safe: every car on a lane, within it; no two closer than a separation on a lane, nor a car closer to the tail of another that left
// its lane; never two cars on connectors of the same junction. Returns the rules broken (each pair counted from both sides).
int32 CSRoadTrafficTests_Broken(const TArray<CSRoadTraffic::FLane>& Lanes, const TArray<CSRoadTraffic::FGpuCar>& Cars, float Gap)
{
	const float Separation = CSRoadTraffic::CarLength + Gap;
	int32 Broken = 0;
	for (const CSRoadTraffic::FGpuCar& A : Cars)
	{
		if (!Lanes.IsValidIndex(A.Lane))
		{
			Broken++;
			continue;
		}
		const CSRoadTraffic::FLane& Lane = Lanes[A.Lane];
		Broken += FMath::IsFinite(A.Distance) && A.Distance >= 0.0f && A.Distance <= Lane.Length + 0.001f ? 0 : 1;
		for (const CSRoadTraffic::FGpuCar& B : Cars)
		{
			if (A.Id == B.Id || !Lanes.IsValidIndex(B.Lane)) continue;
			if (A.Lane == B.Lane && FMath::Abs(A.Distance - B.Distance) < Separation - 0.002f) Broken++;
			for (uint32 Tail = 0; Tail < B.TailCount && Tail < uint32(CSRoadTraffic::MaxTails); Tail++) if (B.TailLane[Tail] == A.Lane && Lane.Length + B.TailTravel[Tail] - A.Distance < Separation - 0.002f) Broken++;
			if (Lane.bConnector && Lanes[B.Lane].bConnector && Lane.Junction == Lanes[B.Lane].Junction) Broken++;
		}
	}
	return Broken;
}

// Steps one at a time, every one read back and checked; the first broken step logged. Returns whether none broke a rule.
bool CSRoadTrafficTests_Run(FAutomationTestBase& Test, const FString& What, CSRoadTraffic::FSimulation& Simulation, const TArray<CSRoadTraffic::FLane>& Lanes, int32 Steps)
{
	for (int32 Step = 0; Step < Steps; Step++)
	{
		Simulation.Advance(CSRoadTraffic::StepSeconds);
		const int32 Broken = CSRoadTrafficTests_Broken(Lanes, CSRoadTrafficTests_Driving(Simulation), Simulation.Gap);
		if (Broken == 0) continue;
		Test.AddError(FString::Printf(TEXT("%s: step %d breaks %d rules (overlap, a tail run into, two cars in a junction)"), *What, Step, Broken));
		return false;
	}
	return true;
}

// Whether the signal of an approach (group of groups) is green before the step Steps: 8 s of each 10 its group's (CSRoadTrafficGpu.h).
bool CSRoadTrafficTests_Green(uint64 Steps, int32 Group, int32 Groups)
{
	const uint64 Phase = Steps % (uint64(Groups) * 300u);
	return int32(Phase / 300u) == Group && Phase % 300u < 240u;
}

// What the traffic of a network does, read back from the GPU (blocking): its lanes, its cars and why those standing at a lane's end wait.
struct FCSRoadTrafficTests_Look
{
	int32 Lanes = 0;
	int32 Connectors = 0;
	int32 Valid = 0;
	int32 EdgeLanes = 0;
	int32 DeadEnds = 0;
	int32 Cars = 0;
	int32 OnConnectors = 0;
	int32 Moving = 0;
	int32 Leaving = 0;
	int32 Waiting = 0;
	// Of those waiting, those whose way on is a lane whose first car is within two separations of its start (closed to the junction).
	int32 WaitingForRoom = 0;
	CSRoadTraffic::FTrafficStats Stats;
	TArray<CSRoadTraffic::FGpuCar> Driving;
	// The heading (Unity xz, unit) of the edge lane each car drives on, by car id; the start and end (Unity metres) of every lane.
	TMap<uint32, FVector2D> Heading;
	TArray<FVector> LaneStart;
	TArray<FVector> LaneEnd;
	FString Text;
};

FCSRoadTrafficTests_Look CSRoadTrafficTests_LookAt(const CSRoadTraffic::FSimulation& Simulation, const FString& When)
{
	FCSRoadTrafficTests_Look Out;
	TArray<CSRoadTraffic::FGpuLane> Lanes;
	TArray<uint32> Next;
	TArray<FVector4f> Curves;
	Simulation.ReadLanesForTest(Lanes, Next, Curves);
	Out.Driving = CSRoadTrafficTests_Driving(Simulation);
	Out.Stats = Simulation.ReadStatsForTest();
	auto Valid = [&Lanes](int32 Lane) { return Lanes.IsValidIndex(Lane) && (Lanes[Lane].Flags & 1u) != 0u; };
	auto IsConnector = [&Lanes](int32 Lane) { return Lanes.IsValidIndex(Lane) && (Lanes[Lane].Flags & 2u) != 0u; };
	for (int32 Lane = 0; Lane < Lanes.Num(); Lane++)
	{
		const CSRoadTraffic::FGpuLane& Here = Lanes[Lane];
		const uint32 First = Here.CurveFirst * 3u;
		const uint32 Last = (Here.CurveFirst + FMath::Max((Here.Flags >> 8) & 0xFFu, 1u) - 1u) * 3u + 2u;
		const bool bCurves = Curves.IsValidIndex(int32(Last));
		Out.LaneStart.Add(bCurves ? FVector(Curves[First].X, Curves[First].Y, Curves[First].Z) : FVector::ZeroVector);
		Out.LaneEnd.Add(bCurves ? FVector(Curves[Last].Y, Curves[Last].Z, Curves[Last].W) : FVector::ZeroVector);
		Out.Lanes++;
		Out.Connectors += IsConnector(Lane) ? 1 : 0;
		Out.Valid += Valid(Lane) ? 1 : 0;
		if (!Valid(Lane) || IsConnector(Lane)) continue;
		Out.EdgeLanes++;
		bool bLeads = false;
		for (uint32 Successor = 0; Successor < Here.NextCount; Successor++) bLeads |= Next.IsValidIndex(int32(Here.NextFirst + Successor)) && Valid(int32(Next[Here.NextFirst + Successor]));
		Out.DeadEnds += bLeads ? 0 : 1;
	}
	TArray<float> FirstFront;
	FirstFront.Init(TNumericLimits<float>::Max(), Lanes.Num());
	for (const CSRoadTraffic::FGpuCar& Car : Out.Driving) if (Lanes.IsValidIndex(Car.Lane)) FirstFront[Car.Lane] = FMath::Min(FirstFront[Car.Lane], Car.Distance);
	const float Separation = CSRoadTraffic::CarLength + Simulation.Gap;
	for (const CSRoadTraffic::FGpuCar& Car : Out.Driving)
	{
		Out.Cars++;
		if (!Lanes.IsValidIndex(Car.Lane)) continue;
		Out.OnConnectors += IsConnector(Car.Lane) ? 1 : 0;
		Out.Moving += Car.Speed > 0.5f ? 1 : 0;
		Out.Leaving += Car.Next < 0 ? 1 : 0;
		if (!IsConnector(Car.Lane))
		{
			const FVector Along = Out.LaneEnd[Car.Lane] - Out.LaneStart[Car.Lane];
			Out.Heading.Add(Car.Id, FVector2D(Along.X, Along.Z).GetSafeNormal());
		}
		if (Car.Speed > 0.1f || Lanes[Car.Lane].Length - Car.Distance > 3.0f) continue;
		Out.Waiting++;
		if (!IsConnector(Car.Next) || Lanes[Car.Next].NextCount == 0u || !Next.IsValidIndex(int32(Lanes[Car.Next].NextFirst))) continue;
		const int32 Exit = int32(Next[Lanes[Car.Next].NextFirst]);
		Out.WaitingForRoom += FirstFront.IsValidIndex(Exit) && FirstFront[Exit] < Separation + Separation ? 1 : 0;
	}
	Out.Text = FString::Printf(TEXT("%s: %d lanes (%d connectors, %d driveable, %d dead ends of %d driveable edge lanes); %d cars: %d on connectors, %d moving, %d heading out of the network, %d waiting at a lane's end (%d of them for a lane whose first car is within two separations of its start); %d spawned, %d completed, %d lane changes"),
		*When, Out.Lanes, Out.Connectors, Out.Valid, Out.DeadEnds, Out.EdgeLanes, Out.Cars, Out.OnConnectors, Out.Moving, Out.Leaving, Out.Waiting, Out.WaitingForRoom, Out.Stats.Spawned, Out.Stats.Completed, Out.Stats.Transitions);
	return Out;
}

// Cars on an edge lane now and at Before whose lane heads more than 45 degrees another way: they turned at a junction since.
int32 CSRoadTrafficTests_Turned(const FCSRoadTrafficTests_Look& Before, const FCSRoadTrafficTests_Look& After)
{
	int32 Turned = 0;
	for (const TPair<uint32, FVector2D>& Pair : After.Heading)
	{
		const FVector2D* Was = Before.Heading.Find(Pair.Key);
		Turned += Was && FVector2D::DotProduct(*Was, Pair.Value) < 0.7 ? 1 : 0;
	}
	return Turned;
}

// Cars on an edge lane both now and at Before.
int32 CSRoadTrafficTests_Kept(const FCSRoadTrafficTests_Look& Before, const FCSRoadTrafficTests_Look& After)
{
	int32 Kept = 0;
	for (const TPair<uint32, FVector2D>& Pair : After.Heading) Kept += Before.Heading.Contains(Pair.Key) ? 1 : 0;
	return Kept;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTrafficPopulationTest, "PCGPlugins.CSRoadNet.Traffic.Population",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTrafficPopulationTest::RunTest(const FString& Parameters)
{
	CSRoadTraffic::FSimulation Simulation;
	TArray<CSRoadTraffic::FLane> Lanes = { CSRoadTrafficTests_Lane(200.0f) };
	CSRoadTrafficTests_Start(Simulation, Lanes, 99999, 42);
	TestEqual(TEXT("population: the count capped"), Simulation.GetTargetPopulation(), CSRoadTraffic::MaxCars);
	TestEqual(TEXT("population: the capacity"), Simulation.GetCapacity(), uint32(CSRoadTraffic::MaxCars));
	TArray<CSRoadTraffic::FGpuCar> Cars = CSRoadTrafficTests_Driving(Simulation);
	// Round by round, 20 m apart from two separations in, while a whole separation is left before the lane's end: 10 on 200 m.
	TestEqual(TEXT("population: capped by what the lane holds"), Cars.Num(), 10);
	TestEqual(TEXT("population: rules broken"), CSRoadTrafficTests_Broken(Lanes, Cars, Simulation.Gap), 0);
	const CSRoadTraffic::FTrafficStats Stats = Simulation.ReadStatsForTest();
	TestEqual(TEXT("population: counted alive"), Stats.Alive, Cars.Num());
	TestEqual(TEXT("population: ids handed out"), Stats.NextId, Cars.Num());
	TSet<uint32> Ids;
	for (const CSRoadTraffic::FGpuCar& Car : Cars) Ids.Add(Car.Id);
	TestEqual(TEXT("population: every id once"), Ids.Num(), Cars.Num());

	Lanes = { CSRoadTrafficTests_Lane(200.0f), CSRoadTrafficTests_Lane(200.0f) };
	Lanes[1].bDriveable = false;
	CSRoadTrafficTests_Start(Simulation, Lanes, 100, 42);
	Cars = CSRoadTrafficTests_Driving(Simulation);
	TestTrue(TEXT("restricted: some cars"), Cars.Num() > 0);
	int32 Restricted = 0;
	for (const CSRoadTraffic::FGpuCar& Car : Cars) Restricted += Car.Lane == 0 ? 0 : 1;
	TestEqual(TEXT("restricted: no car on a lane that is not driveable"), Restricted, 0);

	// A car that leaves the network is replaced at the next spawn (every 30 steps): from rest it leaves the 30 m lane in about 115 steps.
	Lanes = { CSRoadTrafficTests_Lane(30.0f) };
	CSRoadTrafficTests_Start(Simulation, Lanes, 1, 9);
	TestTrue(TEXT("replenished: run"), CSRoadTrafficTests_Run(*this, TEXT("replenished"), Simulation, Lanes, 450));
	const CSRoadTraffic::FTrafficStats After = Simulation.ReadStatsForTest();
	TestTrue(FString::Printf(TEXT("replenished: cars left the 30 m lane (%d) and came again (%d spawned)"), After.Completed, After.Spawned), After.Completed >= 2 && After.Spawned >= After.Completed);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTrafficFrameRateTest, "PCGPlugins.CSRoadNet.Traffic.FrameRate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTrafficFrameRateTest::RunTest(const FString& Parameters)
{
	CSRoadTraffic::FSimulation A;
	CSRoadTraffic::FSimulation B;
	const TArray<CSRoadTraffic::FLane> Lanes = { CSRoadTrafficTests_Lane(2000.0f) };
	CSRoadTrafficTests_Start(A, Lanes, 10, 7);
	CSRoadTrafficTests_Start(B, Lanes, 10, 7);
	const TArray<CSRoadTraffic::FGpuCar> Placed = A.ReadCarsForTest();
	for (int32 Frame = 0; Frame < 600; Frame++) A.Advance(1.0 / 60.0);
	for (int32 Frame = 0; Frame < 300; Frame++) B.Advance(1.0 / 30.0);
	TestEqual(TEXT("frame rate: the same steps"), A.GetSteps(), B.GetSteps());
	TestEqual(TEXT("frame rate: ten seconds of steps"), A.GetSteps(), uint64(300));
	const TArray<CSRoadTraffic::FGpuCar> CarsA = A.ReadCarsForTest();
	const TArray<CSRoadTraffic::FGpuCar> CarsB = B.ReadCarsForTest();
	if (!TestEqual(TEXT("frame rate: the same slots"), CarsA.Num(), CarsB.Num())) return false;
	int32 Different = 0;
	int32 Moved = 0;
	int32 Driving = 0;
	for (int32 Slot = 0; Slot < CarsA.Num(); Slot++)
	{
		const CSRoadTraffic::FGpuCar& One = CarsA[Slot];
		const CSRoadTraffic::FGpuCar& Two = CarsB[Slot];
		Different += One.Id == Two.Id && One.Lane == Two.Lane && One.Next == Two.Next && One.Distance == Two.Distance && One.Speed == Two.Speed ? 0 : 1;
		if (One.IsEmpty()) continue;
		Driving++;
		Moved += Placed.IsValidIndex(Slot) && One.Distance > Placed[Slot].Distance + 50.0f ? 1 : 0;
	}
	TestEqual(TEXT("frame rate: the same trajectories, bit for bit"), Different, 0);
	TestEqual(TEXT("frame rate: the cars"), Driving, 10);
	TestEqual(TEXT("frame rate: every car drove on"), Moved, 10);
	TestEqual(TEXT("NaN: no step"), A.Advance(std::numeric_limits<double>::quiet_NaN()), 0);
	TestEqual(TEXT("NaN: the steps"), A.GetSteps(), B.GetSteps());
	TestEqual(TEXT("negative: no step"), A.Advance(-1.0), 0);
	const int32 CaughtUp = A.Advance(10.0);
	TestTrue(FString::Printf(TEXT("hitch: catch-up bounded (%d steps)"), CaughtUp), CaughtUp > 0 && CaughtUp <= 8 && A.GetSteps() - B.GetSteps() <= 8);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTrafficFollowingTest, "PCGPlugins.CSRoadNet.Traffic.Following",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTrafficFollowingTest::RunTest(const FString& Parameters)
{
	// A parked leader just past a 20 cm lane: the follower sees it across both lane ends and stops a separation behind it.
	CSRoadTraffic::FSimulation Simulation;
	TArray<CSRoadTraffic::FLane> Lanes = { CSRoadTrafficTests_Lane(50.0f), CSRoadTrafficTests_Lane(0.2f), CSRoadTrafficTests_Lane(200.0f) };
	Lanes[0].Next = { 1 };
	Lanes[1].Next = { 2 };
	Lanes[2].SpeedLimit = 0.0f;
	CSRoadTrafficTests_Start(Simulation, Lanes, 0, 7);
	Simulation.WriteCarsForTest({ CSRoadTrafficTests_Car(0, 0, 20.0f, 1, 13.0f), CSRoadTrafficTests_Car(1, 2, 8.0f, INDEX_NONE) });
	TestTrue(TEXT("short boundary: run"), CSRoadTrafficTests_Run(*this, TEXT("short boundary"), Simulation, Lanes, 900));
	const TArray<CSRoadTraffic::FGpuCar> Cars = Simulation.ReadCarsForTest();
	if (!TestTrue(TEXT("short boundary: two slots read"), Cars.Num() >= 2)) return false;
	TestEqual(TEXT("short boundary: the follower crossed both lane ends"), Cars[0].Lane, 2);
	TestTrue(FString::Printf(TEXT("short boundary: the follower stopped behind the leader (at %.3f m, %.4f m/s)"), Cars[0].Distance, Cars[0].Speed), Cars[0].Distance < 2.0f && Cars[0].Speed < 0.01f);
	TestEqual(TEXT("short boundary: the leader stayed"), Cars[1].Distance, 8.0f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTrafficJunctionTest, "PCGPlugins.CSRoadNet.Traffic.Junction",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTrafficJunctionTest::RunTest(const FString& Parameters)
{
	// Two approaches meeting at one junction, the cars level with each other: the lower id goes first, the other waits for the junction, both complete.
	CSRoadTraffic::FSimulation Simulation;
	TArray<CSRoadTraffic::FLane> Lanes = { CSRoadTrafficTests_Lane(50.0f), CSRoadTrafficTests_Lane(50.0f), CSRoadTrafficTests_Lane(12.0f, true, 1), CSRoadTrafficTests_Lane(12.0f, true, 1),
		CSRoadTrafficTests_Lane(200.0f), CSRoadTrafficTests_Lane(200.0f) };
	Lanes[0].Next = { 2 };
	Lanes[1].Next = { 3 };
	Lanes[2].Next = { 4 };
	Lanes[3].Next = { 5 };
	CSRoadTrafficTests_Start(Simulation, Lanes, 0, 7);
	Simulation.WriteCarsForTest({ CSRoadTrafficTests_Car(0, 0, 30.0f, 2, 8.0f), CSRoadTrafficTests_Car(1, 1, 30.0f, 3, 8.0f) });
	TestTrue(TEXT("junction: run"), CSRoadTrafficTests_Run(*this, TEXT("junction"), Simulation, Lanes, 1200));
	const CSRoadTraffic::FTrafficStats Stats = Simulation.ReadStatsForTest();
	TestEqual(TEXT("junction: lane changes"), Stats.Transitions, 4);
	TestEqual(TEXT("junction: both approaches completed"), Stats.Completed, 2);

	// The exit blocked by a parked car: the approaching car holds before the stop line.
	Lanes[4].SpeedLimit = 0.0f;
	CSRoadTrafficTests_Start(Simulation, Lanes, 0, 7);
	Simulation.WriteCarsForTest({ CSRoadTrafficTests_Car(0, 0, 30.0f, 2, 8.0f), CSRoadTrafficTests_Car(1, 4, 3.0f, INDEX_NONE) });
	for (int32 Step = 0; Step < 300; Step++) Simulation.Advance(CSRoadTraffic::StepSeconds);
	const TArray<CSRoadTraffic::FGpuCar> Held = Simulation.ReadCarsForTest();
	if (!TestTrue(TEXT("blocked exit: read"), Held.Num() >= 2)) return false;
	TestTrue(FString::Printf(TEXT("blocked exit: held before the stop line (lane %d at %.3f m)"), Held[0].Lane, Held[0].Distance), Held[0].Lane == 0 && Held[0].Distance <= 47.66f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTrafficSignalsTest, "PCGPlugins.CSRoadNet.Traffic.Signals",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTrafficSignalsTest::RunTest(const FString& Parameters)
{
	// The approach is the second of two signal groups: red for the first 10 s, then 8 s green.
	CSRoadTraffic::FSimulation Simulation;
	TArray<CSRoadTraffic::FLane> Lanes = { CSRoadTrafficTests_Lane(50.0f), CSRoadTrafficTests_Lane(50.0f), CSRoadTrafficTests_Lane(12.0f, true, 1), CSRoadTrafficTests_Lane(12.0f, true, 1),
		CSRoadTrafficTests_Lane(200.0f), CSRoadTrafficTests_Lane(200.0f) };
	Lanes[0].Next = { 2 };
	Lanes[1].Next = { 3 };
	Lanes[2].Next = { 4 };
	Lanes[3].Next = { 5 };
	Lanes[2].SignalGroup = 1;
	Lanes[2].SignalGroups = 2;
	CSRoadTrafficTests_Start(Simulation, Lanes, 0, 7);
	Simulation.WriteCarsForTest({ CSRoadTrafficTests_Car(0, 0, 30.0f, 2, 8.0f) });
	for (int32 Step = 0; Step < 270; Step++) Simulation.Advance(CSRoadTraffic::StepSeconds);
	TestFalse(TEXT("red: the approach's signal"), CSRoadTrafficTests_Green(Simulation.GetSteps(), 1, 2));
	TArray<CSRoadTraffic::FGpuCar> Cars = Simulation.ReadCarsForTest();
	TestTrue(TEXT("red and all red: the car waits on its lane"), Cars.Num() > 0 && Cars[0].Lane == 0);
	for (int32 Step = 0; Step < 300; Step++) Simulation.Advance(CSRoadTraffic::StepSeconds);
	TestTrue(TEXT("green: the waiting car goes through"), Simulation.ReadStatsForTest().Transitions >= 2);

	// Signals off: the same car goes through what would be red.
	Simulation.bSignals = false;
	CSRoadTrafficTests_Start(Simulation, Lanes, 0, 7);
	Simulation.WriteCarsForTest({ CSRoadTrafficTests_Car(0, 0, 30.0f, 2, 8.0f) });
	for (int32 Step = 0; Step < 240; Step++) Simulation.Advance(CSRoadTraffic::StepSeconds);
	TestFalse(TEXT("signals off: it would be red"), CSRoadTrafficTests_Green(Simulation.GetSteps() - 1, 1, 2));
	TestTrue(TEXT("signals off: the car goes through"), Simulation.ReadStatsForTest().Transitions >= 2);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTrafficMergingTest, "PCGPlugins.CSRoadNet.Traffic.Merging",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTrafficMergingTest::RunTest(const FString& Parameters)
{
	// Continuous arrivals at two approaches merging through 3 m connectors of one junction, for four minutes: no rule ever broken, the flow sustained.
	CSRoadTraffic::FSimulation Simulation;
	TArray<CSRoadTraffic::FLane> Lanes = { CSRoadTrafficTests_Lane(120.0f), CSRoadTrafficTests_Lane(120.0f), CSRoadTrafficTests_Lane(3.0f, true, 1), CSRoadTrafficTests_Lane(3.0f, true, 1), CSRoadTrafficTests_Lane(100.0f) };
	Lanes[0].Next = { 2 };
	Lanes[1].Next = { 3 };
	Lanes[2].Next = { 4 };
	Lanes[3].Next = { 4 };
	CSRoadTrafficTests_Start(Simulation, Lanes, 20, 123);
	TestTrue(TEXT("merging: run"), CSRoadTrafficTests_Run(*this, TEXT("merging"), Simulation, Lanes, 7200));
	const CSRoadTraffic::FTrafficStats Stats = Simulation.ReadStatsForTest();
	TestTrue(FString::Printf(TEXT("merging: sustained flow and replenishment (%d completed)"), Stats.Completed), Stats.Completed > 20);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTrafficCarryOverTest, "PCGPlugins.CSRoadNet.Traffic.CarryOver",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTrafficCarryOverTest::RunTest(const FString& Parameters)
{
	// Three lanes side by side; rebuilt in another order with the middle one shorter: the cars on the two unchanged lanes keep everything but their
	// lane's index, those on the changed one go.
	// Each lane: its length (X) and where it lies (Z, Unity metres).
	auto Table = [](const TArray<FVector2f>& LengthAndZ)
	{
		CSRoadTraffic::FLaneTable Out;
		for (const FVector2f& One : LengthAndZ)
		{
			const CSRoad::Bezier4x3 Curve = CSRoadTrafficTests_Straight(One.X, One.Y);
			Out.Add(CSRoadTrafficTests_Lane(One.X), MakeArrayView(&Curve, 1));
		}
		return Out;
	};
	const TArray<CSRoadTraffic::FLane> After = { CSRoadTrafficTests_Lane(300.0f), CSRoadTrafficTests_Lane(300.0f), CSRoadTrafficTests_Lane(250.0f) };
	CSRoadTraffic::FSimulation Simulation;
	Simulation.SetLanes(Table({ FVector2f(300.0f, 0.0f), FVector2f(300.0f, 20.0f), FVector2f(300.0f, 40.0f) }), false);
	Simulation.Reset(12, 5);
	TestTrue(TEXT("carry-over: running"), Simulation.IsRunning());
	for (int32 Step = 0; Step < 60; Step++) Simulation.Advance(CSRoadTraffic::StepSeconds);
	const TArray<CSRoadTraffic::FGpuCar> Driving = CSRoadTrafficTests_Driving(Simulation);
	TestEqual(TEXT("carry-over: four cars a lane"), Driving.Num(), 12);
	const uint64 Steps = Simulation.GetSteps();

	// The old lane 2 (z 40) is now 0, the old 0 (z 0) is 1; the old 1 (z 20) is now 250 m long.
	Simulation.RetireLanes();
	TestFalse(TEXT("retired: no lanes"), Simulation.HasLanes());
	TestEqual(TEXT("retired: no step"), Simulation.Advance(1.0), 0);
	const TArray<FVector2f> Rebuilt = { FVector2f(300.0f, 40.0f), FVector2f(300.0f, 0.0f), FVector2f(250.0f, 20.0f) };
	Simulation.SetLanes(Table(Rebuilt), true);
	TestTrue(TEXT("carried over: still running"), Simulation.IsRunning());
	TestEqual(TEXT("carried over: the clock goes on"), Simulation.GetSteps(), Steps);
	const TArray<CSRoadTraffic::FGpuCar> Carried = CSRoadTrafficTests_Driving(Simulation);
	const int32 NewIndex[3] = { 1, INDEX_NONE, 0 };
	int32 Kept = 0;
	int32 Wrong = 0;
	for (const CSRoadTraffic::FGpuCar& Was : Driving)
	{
		const CSRoadTraffic::FGpuCar* Now = Carried.FindByPredicate([&Was](const CSRoadTraffic::FGpuCar& Car) { return Car.Id == Was.Id; });
		if (NewIndex[Was.Lane] == INDEX_NONE)
		{
			Wrong += Now ? 1 : 0;
			continue;
		}
		if (!Now)
		{
			Wrong++;
			continue;
		}
		Kept++;
		Wrong += Now->Lane == NewIndex[Was.Lane] && Now->Distance == Was.Distance && Now->Speed == Was.Speed ? 0 : 1;
	}
	TestEqual(TEXT("carried over: the cars of the two unchanged lanes"), Kept, 8);
	TestEqual(TEXT("carried over: cars on the wrong lane, moved, or kept on the changed lane"), Wrong, 0);
	TestEqual(TEXT("carried over: counted alive"), Simulation.ReadStatsForTest().Alive, Carried.Num());
	int32 Shown = 0;
	const TArray<FVector4f> Rows = Simulation.ReadRowsForTest(false);
	for (int32 Row = 3; Row < Rows.Num(); Row += CS_GPU_INSTANCED_ROW_FLOAT4S) Shown += Rows[Row].W >= 0.0f ? 1 : 0;
	TestEqual(TEXT("carried over: every car drawn again"), Shown, Carried.Num());
	TestTrue(TEXT("carried over: drives on"), CSRoadTrafficTests_Run(*this, TEXT("carried over"), Simulation, After, 90));

	// The same lanes again: nothing moves; other settings (no carry-over): stopped until the next reset.
	const TArray<CSRoadTraffic::FGpuCar> Again = Simulation.ReadCarsForTest();
	Simulation.SetLanes(Table(Rebuilt), true);
	const TArray<CSRoadTraffic::FGpuCar> Same = Simulation.ReadCarsForTest();
	int32 Changed = 0;
	for (int32 Slot = 0; Slot < Again.Num() && Slot < Same.Num(); Slot++) Changed += FMemory::Memcmp(&Again[Slot], &Same[Slot], sizeof(CSRoadTraffic::FGpuCar)) == 0 ? 0 : 1;
	TestEqual(TEXT("same lanes: no car changed"), Changed, 0);
	Simulation.SetLanes(Table(Rebuilt), false);
	TestFalse(TEXT("other settings: stopped"), Simulation.IsRunning());
	TestEqual(TEXT("other settings: no step"), Simulation.Advance(1.0), 0);
	Simulation.Reset(3, 5);
	TestEqual(TEXT("other settings: afresh"), CSRoadTrafficTests_Driving(Simulation).Num(), 3);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTrafficInstancesTest, "PCGPlugins.CSRoadNet.Traffic.Instances",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTrafficInstancesTest::RunTest(const FString& Parameters)
{
	// A straight lane along Unity +x: a car 30 m along stands at UE (3000, 0) cm, its body (the cube as 4.2 x 1.8 x 0.9 m) 55 cm up, its cabin
	// (2.1 x 1.5 x 0.6 m) 25 cm behind and 120 cm up; an empty slot is hidden.
	const FBox Cube(FVector(-50.0), FVector(50.0));
	CSRoadTraffic::FSimulation Simulation;
	Simulation.Shape = CSRoadTraffic::FShape::Make(Cube, false, Cube);
	CSRoadTraffic::FLaneTable Straight;
	const CSRoad::Bezier4x3 Line = CSRoadTrafficTests_Straight(100.0f, 0.0f);
	Straight.Add(CSRoadTrafficTests_Lane(100.0f), MakeArrayView(&Line, 1));
	Simulation.SetLanes(MoveTemp(Straight), false);
	Simulation.Reset(0, 1);
	Simulation.WriteCarsForTest({ CSRoadTrafficTests_Car(0, 0, 30.0f, INDEX_NONE) });
	TArray<FVector4f> Body = Simulation.ReadRowsForTest(false);
	TArray<FVector4f> Cabin = Simulation.ReadRowsForTest(true);
	if (!TestTrue(TEXT("rows read"), Body.Num() >= 2 * CS_GPU_INSTANCED_ROW_FLOAT4S && Cabin.Num() >= 2 * CS_GPU_INSTANCED_ROW_FLOAT4S)) return false;
	auto Near = [this](const TCHAR* What, const FVector4f& Got, const FVector4f& Want, float Tolerance)
	{
		const bool bNear = FMath::Abs(Got.X - Want.X) <= Tolerance && FMath::Abs(Got.Y - Want.Y) <= Tolerance && FMath::Abs(Got.Z - Want.Z) <= Tolerance && FMath::Abs(Got.W - Want.W) <= Tolerance;
		TestTrue(FString::Printf(TEXT("%s: (%.3f, %.3f, %.3f, %.3f), want (%.3f, %.3f, %.3f, %.3f)"), What, Got.X, Got.Y, Got.Z, Got.W, Want.X, Want.Y, Want.Z, Want.W), bNear);
	};
	Near(TEXT("body: x row"), Body[0], FVector4f(4.2f, 0.0f, 0.0f, 0.0f), 1e-4f);
	Near(TEXT("body: y row"), Body[1], FVector4f(0.0f, 1.8f, 0.0f, 0.0f), 1e-4f);
	Near(TEXT("body: z row"), Body[2], FVector4f(0.0f, 0.0f, 0.9f, 0.0f), 1e-4f);
	Near(TEXT("body: origin"), FVector4f(Body[3].X, Body[3].Y, Body[3].Z, 0.0f), FVector4f(3000.0f, 0.0f, 55.0f, 0.0f), 0.05f);
	TestTrue(TEXT("body: shown, its random in [0, 1)"), Body[3].W >= 0.0f && Body[3].W < 1.0f);
	Near(TEXT("body: culling sphere"), Body[4], FVector4f(3000.0f, 0.0f, 55.0f, float(FVector(210.0, 90.0, 45.0).Size())), 0.05f);
	Near(TEXT("cabin: x row"), Cabin[0], FVector4f(2.1f, 0.0f, 0.0f, 0.0f), 1e-4f);
	Near(TEXT("cabin: origin"), FVector4f(Cabin[3].X, Cabin[3].Y, Cabin[3].Z, 0.0f), FVector4f(2975.0f, 0.0f, 120.0f, 0.0f), 0.05f);
	TestTrue(TEXT("empty slot: body hidden"), Body[CS_GPU_INSTANCED_ROW_FLOAT4S + 3].W < 0.0f);
	TestTrue(TEXT("empty slot: cabin hidden"), Cabin[CS_GPU_INSTANCED_ROW_FLOAT4S + 3].W < 0.0f);

	// A vehicle mesh 4.2 x 1.8 x 1.5 m whose box sits 10 cm off centre and on its floor: unscaled, the box's middle 85 cm up; no cabins.
	Simulation.Shape = CSRoadTraffic::FShape::Make(FBox(FVector(-200.0, -90.0, 0.0), FVector(220.0, 90.0, 150.0)), true, Cube);
	Simulation.WriteCarsForTest({ CSRoadTrafficTests_Car(0, 0, 30.0f, INDEX_NONE) });
	Body = Simulation.ReadRowsForTest(false);
	Cabin = Simulation.ReadRowsForTest(true);
	Near(TEXT("vehicle mesh: x row"), Body[0], FVector4f(1.0f, 0.0f, 0.0f, 0.0f), 1e-4f);
	Near(TEXT("vehicle mesh: origin"), FVector4f(Body[3].X, Body[3].Y, Body[3].Z, 0.0f), FVector4f(2990.0f, 0.0f, 10.0f, 0.0f), 0.05f);
	TestTrue(TEXT("vehicle mesh: cabins hidden"), Cabin[3].W < 0.0f);

	// A curved lane with its own arc-length table: the GPU's car stands where FRoadLane::Sample puts it, turned along its tangent.
	CSRoad::FRoadLane Curved;
	Curved.Curves.Add(CSRoad::Bezier4x3(CSRoad::float3(0.0f, 0.0f, 0.0f), CSRoad::float3(30.0f, 1.0f, 0.0f), CSRoad::float3(60.0f, 2.0f, 15.0f), CSRoad::float3(70.0f, 3.0f, 50.0f)));
	Curved.Curves.Add(CSRoad::Bezier4x3(CSRoad::float3(70.0f, 3.0f, 50.0f), CSRoad::float3(80.0f, 4.0f, 85.0f), CSRoad::float3(60.0f, 4.0f, 110.0f), CSRoad::float3(30.0f, 4.0f, 130.0f)));
	Curved.Measure();
	CSRoadTraffic::FLane CurvedLane = CSRoadTrafficTests_Lane(Curved.Length);
	CSRoadTraffic::FLaneTable CurvedTable;
	CurvedTable.Add(CurvedLane, Curved.Curves, Curved.Distances);
	Simulation.Shape = CSRoadTraffic::FShape::Make(Cube, false, Cube);
	Simulation.SetLanes(MoveTemp(CurvedTable), false);
	Simulation.Reset(0, 1);
	int32 Off = 0;
	for (const float At : { 0.0f, 13.7f, Curved.Length * 0.5f, Curved.Length - 0.3f })
	{
		Simulation.WriteCarsForTest({ CSRoadTrafficTests_Car(0, 0, At, INDEX_NONE) });
		Body = Simulation.ReadRowsForTest(false);
		CSRoad::float3 Position;
		CSRoad::float3 Tangent;
		Curved.Sample(At, Position, Tangent);
		const FVector P = FVector(Position.x, -Position.z, Position.y) * 100.0;
		const FVector X = FVector(Tangent.x, -Tangent.z, Tangent.y).GetSafeNormal();
		const FVector Origin = FVector(Body[3].X, Body[3].Y, Body[3].Z);
		const FVector Axis = FVector(Body[0].X, Body[0].Y, Body[0].Z) / 4.2;
		// The body's middle is 55 cm up the car's z, which the lane's slope tilts a little.
		const bool bThere = FVector::Dist(Origin, P) < 56.0 && FVector::Dist2D(Origin, P) < 15.0 && FVector::DotProduct(Axis, X) > 0.9999;
		if (!bThere) AddInfo(FString::Printf(TEXT("curved lane at %.2f m: GPU %s, CPU %s, axis %s vs %s"), At, *Origin.ToString(), *P.ToString(), *Axis.ToString(), *X.ToString()));
		Off += bThere ? 0 : 1;
	}
	TestEqual(TEXT("curved lane: cars off FRoadLane::Sample"), Off, 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTrafficGameThreadTest, "PCGPlugins.CSRoadNet.Traffic.GameThread",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTrafficGameThreadTest::RunTest(const FString& Parameters)
{
	// The game thread does no work a car: 64 and 4,096 cars on 64 lanes of 2 km, 240 frames each at 60 a second. A frame hands the render thread one
	// command and no bytes, never waits for it, and takes as long with 4,096 cars as with 64.
	TArray<CSRoadTraffic::FLane> Lanes;
	for (int32 Lane = 0; Lane < 64; Lane++) Lanes.Add(CSRoadTrafficTests_Lane(2000.0f));
	double Medians[2] = { 0.0, 0.0 };
	const int32 Counts[2] = { 64, CSRoadTraffic::MaxCars };
	for (int32 Case = 0; Case < 2; Case++)
	{
		const FString Name = FString::Printf(TEXT("%d cars"), Counts[Case]);
		CSRoadTraffic::FSimulation Simulation;
		CSRoadTrafficTests_Start(Simulation, Lanes, Counts[Case], 3);
		TestEqual(Name + TEXT(": placed"), Simulation.ReadStatsForTest().Alive, Counts[Case]);
		for (int32 Frame = 0; Frame < 30; Frame++) Simulation.Advance(1.0 / 60.0);
		FlushRenderingCommands();
		const int64 Waits = UCSMesh::GetBlockingFlushCount();
		const int64 Commands = Simulation.GetCommandsEnqueued();
		const int64 Bytes = Simulation.GetBytesHandedOver();
		int32 Stepped = 0;
		TArray<double> Times;
		for (int32 Frame = 0; Frame < 240; Frame++)
		{
			const double Start = FPlatformTime::Seconds();
			Stepped += Simulation.Advance(1.0 / 60.0) > 0 ? 1 : 0;
			Times.Add((FPlatformTime::Seconds() - Start) * 1000.0);
			// The render thread and the GPU catch up outside the measured part, as a frame's rendering would.
			FlushRenderingCommands();
		}
		TestEqual(Name + TEXT(": waits for the render thread"), UCSMesh::GetBlockingFlushCount() - Waits, int64(0));
		TestEqual(Name + TEXT(": bytes handed over"), Simulation.GetBytesHandedOver() - Bytes, int64(0));
		TestEqual(Name + TEXT(": a command a frame that steps"), Simulation.GetCommandsEnqueued() - Commands, int64(Stepped));
		TestEqual(Name + TEXT(": 270 frames at 60 a second, 135 steps"), Simulation.GetSteps(), uint64(135));
		const TArray<CSRoadTraffic::FGpuCar> Cars = CSRoadTrafficTests_Driving(Simulation);
		int32 Moving = 0;
		for (const CSRoadTraffic::FGpuCar& Car : Cars) Moving += Car.Speed > 1.0f ? 1 : 0;
		TestTrue(FString::Printf(TEXT("%s: driving (%d of %d moving)"), *Name, Moving, Cars.Num()), Cars.Num() == Counts[Case] && Moving > Counts[Case] / 2);
		Times.Sort();
		Medians[Case] = Times[Times.Num() / 2];
		AddInfo(FString::Printf(TEXT("%s: game thread %.4f ms a frame (median), %.4f ms (90th)"), *Name, Medians[Case], Times[Times.Num() * 9 / 10]));
	}
	TestTrue(FString::Printf(TEXT("the game thread's time does not grow with the cars (%.4f ms for 64, %.4f ms for 4096)"), Medians[0], Medians[1]), Medians[1] <= Medians[0] * 4.0 + 0.05);
	TestTrue(TEXT("the game thread's time a frame under the 0.5 ms target"), Medians[1] < 0.5);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTrafficNetworkTest, "PCGPlugins.CSRoadNet.Traffic.Network",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTrafficNetworkTest::RunTest(const FString& Parameters)
{
	// A network as the editor runs it: traffic on by default, drawn by two GPU instanced components on the network (none on its content, no CPU
	// instances); its ticks never wait for the render thread and hand it no bytes. The cars get through the junctions (none waits for good at a
	// lane's end, they change lanes and turn) and leave at the dead ends; hidden the traffic pauses, shown it goes on. A road moved alone keeps
	// every car of the others where it was; moving the cross road splits the long roads anew, so their cars go and the spawns fill the count up
	// again; a new vehicle count starts it afresh.
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(20000.0, -10000.0, 0.0), FRotator(0.0, 20.0, 0.0));
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->bBuildOnLoad = false;
	Network->bBuildMarkings = false;
	Network->MinFreeVideoMemory = 0;
	TestTrue(TEXT("traffic on by default"), Network->bShowTraffic);
	auto Road = [&](const TArray<FVector>& Points, const TCHAR* Prefab)
	{
		ACSRoadSplineActor* Spline = World->SpawnActor<ACSRoadSplineActor>();
		Spline->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
		Spline->Spline->Prefab = Prefab;
		Spline->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::Local);
		return Spline;
	};
	Road({ FVector(-30000.0, 0.0, 0.0), FVector(30000.0, 0.0, 0.0) }, TEXT("Medium Road"));
	ACSRoadSplineActor* Cross = Road({ FVector(0.0, -30000.0, 0.0), FVector(0.0, 30000.0, 0.0) }, TEXT("Small Road"));
	Road({ FVector(-30000.0, 15000.0, 0.0), FVector(30000.0, 15000.0, 0.0) }, TEXT("Small Road"));
	// A road of its own, apart from the others (the cross road ends 150 m short of it): Unity z -450 m in the network's space.
	ACSRoadSplineActor* Apart = Road({ FVector(-20000.0, 45000.0, 0.0), FVector(20000.0, 45000.0, 0.0) }, TEXT("Small Road"));
	// Settled: the build, and whatever it left asked for (a spline that registered during it), done before anything is measured.
	auto Settle = [&]()
	{
		for (int32 Frame = 0; Frame < 600 && (Network->IsBuilding() || Network->IsPreviewPending() || Network->IsUpdatePending()); Frame++)
		{
			Network->Tick(0.0f);
			FlushRenderingCommands();
			FPlatformProcess::Sleep(0.002f);
		}
	};
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	Settle();
	// The components are handed the rows a tick or two after the first start, once the render thread has made them (no step: no time passes).
	for (int32 Frame = 0; Frame < 60 && !(Network->TrafficBodies && Network->TrafficBodies->HasInstanceSourceGPU()); Frame++)
	{
		Network->Tick(0.0f);
		FlushRenderingCommands();
	}
	TestTrue(TEXT("built: traffic lanes"), Network->NumTrafficLanes > 0);
	UCSGpuInstancedMeshComponent* Bodies = Network->TrafficBodies;
	UCSGpuInstancedMeshComponent* Cabins = Network->TrafficCabins;
	const FCSRoadNetworkPreview* Preview = Network->PreviewForTest();
	if (!TestNotNull(TEXT("built: the bodies' component"), Bodies) || !TestNotNull(TEXT("built: the cabins' component"), Cabins) || !TestNotNull(TEXT("built: the preview"), Preview)) return false;
	TestTrue(TEXT("built: on the network"), Bodies->GetOwner() == Network && Cabins->GetOwner() == Network);
	TestTrue(TEXT("built: drawn from the GPU"), Bodies->HasInstanceSourceGPU() && Cabins->HasInstanceSourceGPU());
	TestEqual(TEXT("built: no CPU instances"), Bodies->GetInstanceCount() + Cabins->GetInstanceCount(), 0);
	TestTrue(TEXT("built: shown"), Bodies->IsVisible() && Cabins->IsVisible());
	TestTrue(TEXT("built: never selected or outlined"), !Bodies->bSelectable && !Cabins->bSelectable);
	TestEqual(TEXT("built: rows for the most cars"), Bodies->GetInstanceSourceGPU().Capacity, uint32(CSRoadTraffic::MaxCars));
	TestEqual(TEXT("built: the slots of the default count"), Preview->Traffic.GetCapacity(), uint32(Network->TrafficVehicleCount));
	int32 OnContent = 0;
	for (const UCSGpuInstancedMeshComponent* Component : CSRoadTest::Built<UCSGpuInstancedMeshComponent>(Network)) OnContent += Component->GetName().StartsWith(TEXT("Traffic")) ? 1 : 0;
	TestEqual(TEXT("built: none on the content"), OnContent, 0);
	int32 Alive = 0;
	int32 Completed = 0;
	int32 Transitions = 0;
	int64 Steps = 0;
	int64 Commands = 0;
	int64 Bytes = 0;
	if (!TestTrue(TEXT("built: running"), Network->TrafficStatsForTest(Alive, Completed, Transitions, Steps, Commands, Bytes))) return false;
	TestTrue(FString::Printf(TEXT("built: cars placed (%d)"), Alive), Alive > 0);
	TestEqual(TEXT("built: drawn"), Bodies->DebugReadDrawnInstanceCountSync(), Network->TrafficVehicleCount);
	const FCSRoadTrafficTests_Look Start = CSRoadTrafficTests_LookAt(Preview->Traffic, TEXT("built"));
	AddInfo(Start.Text);
	// The cars leave only at the roads' ends: the lanes of a road split into segments lead on from one segment to the next.
	TestTrue(FString::Printf(TEXT("built: dead ends only where the roads end (%d of %d edge lanes)"), Start.DeadEnds, Start.EdgeLanes), Start.DeadEnds > 0 && Start.DeadEnds * 4 < Start.EdgeLanes);

	// Ten seconds of 30 ticks a second.
	auto Drive = [&](int32 Frames)
	{
		int64 Waits = 0;
		for (int32 Frame = 0; Frame < Frames; Frame++)
		{
			const int64 Before = UCSMesh::GetBlockingFlushCount();
			Network->Tick(1.0f / 30.0f);
			Waits += UCSMesh::GetBlockingFlushCount() - Before;
			FlushRenderingCommands();
		}
		return Waits;
	};
	const int64 BytesBefore = Bytes;
	const int64 CommandsBefore = Commands;
	TestEqual(TEXT("driven: waits in the ticks"), Drive(300), int64(0));
	Network->TrafficStatsForTest(Alive, Completed, Transitions, Steps, Commands, Bytes);
	TestEqual(TEXT("driven: steps"), Steps, int64(300));
	TestEqual(TEXT("driven: bytes handed over"), Bytes - BytesBefore, int64(0));
	TestTrue(FString::Printf(TEXT("driven: a command a tick at most (%lld)"), Commands - CommandsBefore), Commands - CommandsBefore <= 300);
	TestTrue(FString::Printf(TEXT("driven: cars changed lanes (%d) and stayed (%d)"), Transitions, Alive), Transitions > 0 && Alive > 0);
	TestEqual(TEXT("driven: still no CPU instances"), Bodies->GetInstanceCount() + Cabins->GetInstanceCount(), 0);
	AddInfo(CSRoadTrafficTests_LookAt(Preview->Traffic, TEXT("after 10 s")).Text);

	// Hidden: paused; shown again: on from where it was.
	Network->SetShowTraffic(false);
	TestFalse(TEXT("hidden: not shown"), Bodies->IsVisible() || Cabins->IsVisible());
	Drive(30);
	int64 Paused = 0;
	Network->TrafficStatsForTest(Alive, Completed, Transitions, Paused, Commands, Bytes);
	TestEqual(TEXT("hidden: paused"), Paused, Steps);
	Network->SetShowTraffic(true);
	TestTrue(TEXT("shown: shown"), Bodies->IsVisible() && Cabins->IsVisible());
	Drive(30);
	Network->TrafficStatsForTest(Alive, Completed, Transitions, Steps, Commands, Bytes);
	TestEqual(TEXT("shown: on from where it was"), Steps, Paused + 30);

	// Twenty seconds more: cars that started out on one road drive another now, and those that reached a road's end left the network while new
	// ones came.
	Drive(600);
	Network->TrafficStatsForTest(Alive, Completed, Transitions, Steps, Commands, Bytes);
	const FCSRoadTrafficTests_Look Later = CSRoadTrafficTests_LookAt(Preview->Traffic, TEXT("after 32 s"));
	AddInfo(Later.Text);
	const int32 Turned = CSRoadTrafficTests_Turned(Start, Later);
	AddInfo(FString::Printf(TEXT("after 32 s: %d of the %d cars placed at the start that still drive on an edge lane drive another way now"), Turned, CSRoadTrafficTests_Kept(Start, Later)));
	TestTrue(FString::Printf(TEXT("later: cars turned at the junctions (%d of the cars placed at the start drive another way now)"), Turned), Turned > 0);
	TestTrue(FString::Printf(TEXT("later: cars left at the dead ends (%d) and new ones came (%d spawned since the start)"), Later.Stats.Completed, Later.Stats.Spawned - Start.Stats.Spawned),
		Later.Stats.Completed > 0 && Later.Stats.Spawned > Start.Stats.Spawned);

	// The road apart moved alone: its own lanes change and its cars go; every other car stays where it was, on its lane's new index.
	const FRDGPooledBuffer* Rows = Bodies->GetInstanceSourceGPU().PackedInstances.GetReference();
	const FCSRoadTrafficTests_Look BeforeMove = CSRoadTrafficTests_LookAt(Preview->Traffic, TEXT("before the road apart moved"));
	Apart->Spline->SetLocationAtSplinePoint(1, FVector(20000.0, 48000.0, 0.0), ESplineCoordinateSpace::Local);
	Network->Rebuild();
	TestEqual(TEXT("moved apart: error"), Network->LastError, FString());
	Settle();
	Network->TrafficStatsForTest(Alive, Completed, Transitions, Paused, Commands, Bytes);
	TestEqual(TEXT("moved apart: the clock goes on"), Paused, Steps);
	const FCSRoadTrafficTests_Look AfterMove = CSRoadTrafficTests_LookAt(Preview->Traffic, TEXT("after the road apart moved"));
	AddInfo(AfterMove.Text);
	int32 Others = 0;
	int32 OthersKept = 0;
	int32 ApartKept = 0;
	for (const CSRoadTraffic::FGpuCar& Was : BeforeMove.Driving)
	{
		// On the road apart: Unity z -450 m (its lanes lie within 10 m of the line).
		const bool bApart = BeforeMove.LaneStart.IsValidIndex(Was.Lane) && FMath::Abs(BeforeMove.LaneStart[Was.Lane].Z + 450.0) < 10.0 && FMath::Abs(BeforeMove.LaneEnd[Was.Lane].Z + 450.0) < 10.0;
		const CSRoadTraffic::FGpuCar* Now = AfterMove.Driving.FindByPredicate([&Was](const CSRoadTraffic::FGpuCar& Car) { return Car.Id == Was.Id; });
		if (bApart)
		{
			ApartKept += Now ? 1 : 0;
			continue;
		}
		Others++;
		OthersKept += Now && Now->Distance == Was.Distance && Now->Speed == Was.Speed && AfterMove.LaneStart.IsValidIndex(Now->Lane) && AfterMove.LaneStart[Now->Lane] == BeforeMove.LaneStart[Was.Lane] ? 1 : 0;
	}
	TestTrue(FString::Printf(TEXT("moved apart: the other roads' cars (%d) all kept where they were (%d)"), Others, OthersKept), Others > 0 && OthersKept == Others);
	TestEqual(TEXT("moved apart: none kept on the road that moved"), ApartKept, 0);
	TestTrue(TEXT("moved apart: the same components and rows"), Network->TrafficBodies == Bodies && Bodies->GetInstanceSourceGPU().PackedInstances.GetReference() == Rows);

	// The cross road moved: it crosses the long roads elsewhere, which are split anew, so none of their lanes is what it was and their cars go;
	// the spawns fill the count up again within a few seconds.
	Cross->Spline->SetLocationAtSplinePoint(1, FVector(3000.0, 30000.0, 0.0), ESplineCoordinateSpace::Local);
	Network->Rebuild();
	TestEqual(TEXT("cross road moved: error"), Network->LastError, FString());
	Settle();
	int32 Left = 0;
	Network->TrafficStatsForTest(Left, Completed, Transitions, Paused, Commands, Bytes);
	TestEqual(TEXT("cross road moved: the clock goes on"), Paused, Steps);
	Drive(150);
	Network->TrafficStatsForTest(Alive, Completed, Transitions, Steps, Commands, Bytes);
	AddInfo(FString::Printf(TEXT("cross road moved: %d cars kept (on lanes that stayed as they were), %d five seconds later"), Left, Alive));
	TestTrue(FString::Printf(TEXT("cross road moved: the count filled up again (%d kept, %d five seconds later)"), Left, Alive), Alive > Left);

	// Another count: afresh, in the slots it takes, drawn from the rows the components already have.
	Network->TrafficVehicleCount = 100;
	Drive(1);
	Network->TrafficStatsForTest(Alive, Completed, Transitions, Steps, Commands, Bytes);
	TestTrue(FString::Printf(TEXT("new count: afresh (%lld steps)"), Steps), Steps <= 1);
	TestEqual(TEXT("new count: the slots in use"), Preview->Traffic.GetCapacity(), uint32(128));
	TestTrue(TEXT("new count: the same components and rows"), Network->TrafficBodies == Bodies && Bodies->GetInstanceSourceGPU().PackedInstances.GetReference() == Rows);
	TestTrue(FString::Printf(TEXT("new count: at most the count (%d)"), Alive), Alive > 0 && Alive <= 100);
	TestEqual(TEXT("new count: drawn"), Bodies->DebugReadDrawnInstanceCountSync(), 128);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTrafficNoWaitTest, "PCGPlugins.CSRoadNet.Traffic.NoWait",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTrafficNoWaitTest::RunTest(const FString& Parameters)
{
	// Opening a network with traffic on, another vehicle count, hiding and showing it wait for nothing (CSRoadTrafficGpu.h): no wait counted
	// by UCSMesh and no FlushRenderingCommands at all, whoever calls it, in what the editor runs a frame: the network spawned as a level load
	// makes it (built by its ticks, in tiles), its ticks, the game thread's tasks and the end-of-frame updates. The render thread catches up
	// between frames, uncounted, as a frame's rendering would. The default cars go through the instanced components' Nanite path. Then what a
	// small network takes of 4,096 cars: the reset's rounds, then each second a car on each lane whose start is clear.
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	int64 Waits = 0;
	int64 Flushes = 0;
	bool bCounting = false;
	// Every FlushRenderingCommands while counting (UCSMesh's counted waits go through it too); the first ones say where they came from.
	const FDelegateHandle Counter = FCoreRenderDelegates::OnFlushRenderingCommandsStart.AddLambda([&Flushes, &bCounting]()
	{
		if (!bCounting) return;
		if (Flushes++ < 3) FDebug::DumpStackTraceToLog(TEXT("Traffic.NoWait: a flush while counting"), ELogVerbosity::Display);
	});
	ON_SCOPE_EXIT { FCoreRenderDelegates::OnFlushRenderingCommandsStart.Remove(Counter); };
	auto Counted = [&](TFunctionRef<void()> Work)
	{
		const int64 Before = UCSMesh::GetBlockingFlushCount();
		bCounting = true;
		Work();
		bCounting = false;
		Waits += UCSMesh::GetBlockingFlushCount() - Before;
	};
	// The counting itself: a counted wait is both, a bare FlushRenderingCommands only the second.
	Counted([]() { UCSMesh::CountedBlockingFlush(); });
	Counted([]() { FlushRenderingCommands(); });
	if (!TestTrue(FString::Printf(TEXT("counting: a counted wait and a bare flush seen (%lld waits, %lld flushes)"), Waits, Flushes), Waits == 1 && Flushes == 2)) return false;
	Waits = Flushes = 0;

	// Spawned as a level load makes it, its settings set before it registers: it asks for a build (bBuildOnLoad), which its ticks run, in tiles.
	ACSRoadNetworkActor* Network = nullptr;
	const FTransform Place(FRotator(0.0, 20.0, 0.0), FVector(20000.0, -10000.0, 0.0));
	Counted([&]()
	{
		Network = World->SpawnActorDeferred<ACSRoadNetworkActor>(ACSRoadNetworkActor::StaticClass(), Place);
		if (!Network) return;
		Network->bLocalUpdate = true;
		Network->TileSize = 128.0f;
		Network->bBakeNanite = false;
		Network->bBuildMarkings = false;
		Network->MinFreeVideoMemory = 0;
		Network->FinishSpawning(Place);
		auto Road = [&](const TArray<FVector>& Points, const TCHAR* Prefab)
		{
			ACSRoadSplineActor* Spline = World->SpawnActor<ACSRoadSplineActor>();
			Spline->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
			Spline->Spline->Prefab = Prefab;
			Spline->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::Local);
		};
		Road({ FVector(-30000.0, 0.0, 0.0), FVector(30000.0, 0.0, 0.0) }, TEXT("Medium Road"));
		Road({ FVector(0.0, -30000.0, 0.0), FVector(0.0, 30000.0, 0.0) }, TEXT("Small Road"));
		Road({ FVector(-30000.0, 15000.0, 0.0), FVector(30000.0, 15000.0, 0.0) }, TEXT("Small Road"));
	});
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	TestTrue(TEXT("traffic on by default"), Network->bShowTraffic);

	// A frame as the editor runs it, counted: the network's tick, the game thread's tasks (the GPU's round trips landing), the end-of-frame
	// updates. Then, uncounted, the render thread caught up.
	int32 Frames = 0;
	auto Frame = [&]()
	{
		Counted([&]()
		{
			Network->Tick(1.0f / 30.0f);
			if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			World->SendAllEndOfFrameUpdates();
		});
		FlushRenderingCommands();
		Frames++;
	};
	auto Drawn = [&]() { return Network->TrafficBodies && Network->TrafficCabins && Network->TrafficBodies->HasInstanceSourceGPU() && Network->TrafficCabins->HasInstanceSourceGPU(); };
	auto Settled = [&]() { return !Network->IsBuilding() && !Network->IsPreviewPending() && !Network->IsUpdatePending() && Network->PendingTiles == 0 && CSMeshWrite::MeshWritesInFlight() == 0; };
	const double OpenStart = FPlatformTime::Seconds();
	while (Frames < 3000 && !(Settled() && Drawn() && Network->NumTrafficVehicles > 0)) Frame();
	AddInfo(FString::Printf(TEXT("opened: the cars drawn after %d frames (%.0f ms, %d cars, %d lanes): %lld waits counted by UCSMesh, %lld FlushRenderingCommands"),
		Frames, (FPlatformTime::Seconds() - OpenStart) * 1000.0, Network->NumTrafficVehicles, Network->NumTrafficLanes, Waits, Flushes));
	TestTrue(FString::Printf(TEXT("opened: built, the cars drawn and counted (%d frames)"), Frames), Frames < 3000);
	TestEqual(TEXT("opened: error"), Network->LastError, FString());
	TestEqual(TEXT("opened: waits counted by UCSMesh"), Waits, int64(0));
	TestEqual(TEXT("opened: FlushRenderingCommands"), Flushes, int64(0));
	if (!TestTrue(TEXT("opened: the components have the rows"), Drawn())) return false;
	UCSGpuInstancedMeshComponent* Bodies = Network->TrafficBodies;
	UCSGpuInstancedMeshComponent* Cabins = Network->TrafficCabins;
	TestTrue(TEXT("opened: the box through Nanite"), Bodies->IsNaniteRenderPath() && Cabins->IsNaniteRenderPath());
	TestEqual(TEXT("opened: the box's material drawable"), Bodies->GetMaterialUndrawableReason(), FString());
	const UPrimitiveComponent* StandIn = Bodies->GetNaniteComponent();
	TestTrue(TEXT("opened: the Nanite stand-in never selected or outlined"), StandIn && !StandIn->bSelectable);
	// Blocking, uncounted: the stand-ins' proxies are Nanite's and were written to.
	TestEqual(TEXT("opened: the bodies drawn as asked"), Bodies->DebugGetDrawnAssetMismatchSync(), FString());
	TestEqual(TEXT("opened: the cabins drawn as asked"), Cabins->DebugGetDrawnAssetMismatchSync(), FString());

	// What the components waited for before (CSRoadTrafficGpu.h), measured: one on its GPU cull path (the engine's cube, no Nanite) handed the
	// same rows builds a mesh of its own, and again for another capacity.
	{
		UCSGpuInstancedMeshComponent* Culled = NewObject<UCSGpuInstancedMeshComponent>(Network, NAME_None, RF_Transient);
		Culled->SetupAttachment(Network->GetRootComponent());
		Culled->bAffectDynamicIndirectLighting = false;
		Culled->bAffectDistanceFieldLighting = false;
		Waits = Flushes = 0;
		Counted([&]()
		{
			Culled->RegisterComponent();
			Culled->SetBaseMesh(LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube")));
			Culled->SetInstanceSourceGPU(Bodies->GetInstanceSourceGPU());
		});
		const int64 FirstWaits = Waits;
		const int64 FirstFlushes = Flushes;
		FCSGpuInstanceSourceGPU Smaller = Bodies->GetInstanceSourceGPU();
		Smaller.Capacity = 256;
		Waits = Flushes = 0;
		Counted([&]() { Culled->SetInstanceSourceGPU(Smaller); });
		AddInfo(FString::Printf(TEXT("the GPU cull path (the engine's cube): handed the rows %lld waits counted by UCSMesh (%lld flushes); another capacity %lld (%lld)"),
			FirstWaits, FirstFlushes, Waits, Flushes));
		TestFalse(TEXT("the GPU cull path: not Nanite's"), Culled->IsNaniteRenderPath());
		Culled->DestroyComponent();
	}

	// 4,096 cars, written as Blueprint or Python write it (the next tick starts it afresh): the same rows, nothing handed over again.
	const FRDGPooledBuffer* Rows = Bodies->GetInstanceSourceGPU().PackedInstances.GetReference();
	const FCSRoadNetworkPreview* Preview = Network->PreviewForTest();
	if (!TestNotNull(TEXT("the preview"), Preview)) return false;
	Waits = Flushes = 0;
	Network->TrafficVehicleCount = CSRoadTraffic::MaxCars;
	double Longest = 0.0;
	for (int32 Frame30 = 0; Frame30 < 30; Frame30++)
	{
		const double FrameStart = FPlatformTime::Seconds();
		Frame();
		Longest = FMath::Max(Longest, FPlatformTime::Seconds() - FrameStart);
	}
	AddInfo(FString::Printf(TEXT("4096 cars: the longest of the 30 frames after %.2f ms (the render thread's catching up included)"), Longest * 1000.0));
	TestEqual(TEXT("4096 cars: waits counted by UCSMesh"), Waits, int64(0));
	TestEqual(TEXT("4096 cars: FlushRenderingCommands"), Flushes, int64(0));
	TestEqual(TEXT("4096 cars: the slots in use"), Preview->Traffic.GetCapacity(), uint32(CSRoadTraffic::MaxCars));
	TestTrue(TEXT("4096 cars: the same components and rows"), Network->TrafficBodies == Bodies && Bodies->GetInstanceSourceGPU().PackedInstances.GetReference() == Rows);

	// Hidden and shown again, as the details panel does it.
	Waits = Flushes = 0;
	Counted([&]() { Network->SetShowTraffic(false); });
	for (int32 Frame3 = 0; Frame3 < 3; Frame3++) Frame();
	Counted([&]() { Network->SetShowTraffic(true); });
	for (int32 Frame3 = 0; Frame3 < 3; Frame3++) Frame();
	TestEqual(TEXT("hidden and shown: waits counted by UCSMesh"), Waits, int64(0));
	TestEqual(TEXT("hidden and shown: FlushRenderingCommands"), Flushes, int64(0));

	// A minute of 4,096 asked for: how many cars the network takes, against what its lanes hold.
	TArray<CSRoadTraffic::FGpuLane> Lanes;
	TArray<uint32> Next;
	TArray<FVector4f> Curves;
	Preview->Traffic.ReadLanesForTest(Lanes, Next, Curves);
	const float Separation = CSRoadTraffic::CarLength + Network->TrafficGap;
	const float Stride = FMath::Max(20.0f, Separation);
	double Metres = 0.0;
	int32 Bumper = 0;
	int32 ResetRoom = 0;
	int32 EdgeLanes = 0;
	for (const CSRoadTraffic::FGpuLane& Lane : Lanes)
	{
		if ((Lane.Flags & 1u) == 0u || (Lane.Flags & 2u) != 0u) continue;
		EdgeLanes++;
		Metres += Lane.Length;
		Bumper += FMath::FloorToInt32(Lane.Length / Separation);
		for (float At = CSRoadTraffic::FSimulation::SpawnDistance(Network->TrafficGap); At + Separation <= Lane.Length; At += Stride) ResetRoom++;
	}
	int32 Alive = 0;
	int32 Completed = 0;
	int32 Transitions = 0;
	int64 Steps = 0;
	int64 Commands = 0;
	int64 Bytes = 0;
	Waits = Flushes = 0;
	FString Curve;
	int32 Last = 0;
	for (const int32 Second : { 1, 5, 10, 20, 30, 45, 60 })
	{
		while (Frames < 3000 + 30 * 60 && Network->TrafficSteps < Second * 30) Frame();
		Network->TrafficStatsForTest(Alive, Completed, Transitions, Steps, Commands, Bytes);
		Curve += FString::Printf(TEXT("%s%d s: %d"), Curve.IsEmpty() ? TEXT("") : TEXT(", "), Second, Alive);
		Last = Alive;
	}
	AddInfo(FString::Printf(TEXT("4096 asked: %s cars (%d completed); %d edge lanes, %.1f km: %d cars bumper to bumper, %d where a reset places them"),
		*Curve, Completed, EdgeLanes, Metres / 1000.0, Bumper, ResetRoom));
	TestEqual(TEXT("a minute of 4096 cars: waits counted by UCSMesh"), Waits, int64(0));
	TestEqual(TEXT("a minute of 4096 cars: FlushRenderingCommands"), Flushes, int64(0));
	TestTrue(FString::Printf(TEXT("4096 asked: no more than the lanes hold (%d of %d)"), Last, Bumper), Last > 0 && Last <= Bumper);
	return true;
}

// The bridge supports' layout (CSRoadBridgePlacement.h): what the standalone TrafficBridgeTests.cpp checked of it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadBridgePlacementTest, "PCGPlugins.CSRoadNet.Bridge.Placement",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadBridgePlacementTest::RunTest(const FString& Parameters)
{
	using namespace CSRoadBridge;
	FDeck Bridge;
	Bridge.bElevated = true;
	Bridge.Points = { { -60, 12, 0 }, { 60, 12, 0 } };
	int Skipped = 0;
	auto Flat = [](FPoint) { return 0.0f; };
	std::vector<FPier> Piers = Build(std::vector<FDeck>{ Bridge }, FSettings{}, Flat, Skipped);
	TestTrue(TEXT("regular elevated supports"), Piers.size() == 4 && Skipped == 0);
	for (const FPier& Pier : Piers) TestTrue(TEXT("deck underside and ground anchoring"), FMath::Abs(Pier.Top.Y - 11.3f) < 0.001f && Pier.Ground == 0.0f);
	Bridge.bElevated = false;
	TestTrue(TEXT("ground road has no piers"), Build(std::vector<FDeck>{ Bridge }, FSettings{}, Flat, Skipped).empty());
	Bridge.bElevated = true;
	TestTrue(TEXT("low ramp has no stub pier"), Build(std::vector<FDeck>{ Bridge }, FSettings{}, [](FPoint) { return 10.0f; }, Skipped).empty());
	Bridge.Points = { { -18, 12, 0 }, { 18, 12, 0 } };
	FDeck Underpass;
	Underpass.Width = 12;
	Underpass.Points = { { 0, 0, -30 }, { 0, 0, 30 } };
	std::vector<FDeck> Decks{ Bridge, Underpass };
	Piers = Build(Decks, FSettings{}, Flat, Skipped);
	if (TestTrue(TEXT("pier shifts away from lower road"), Piers.size() == 1 && FMath::Abs(Piers[0].Top.X) > 9.0f))
	{
		TestFalse(TEXT("shifted footing clears entire roadway"), Obstructed(Piers[0].Top, 0, 2.13f, 0, Decks));
	}
	Underpass.Width = 100;
	TestTrue(TEXT("blocked span reported instead of intersecting road"), Build(std::vector<FDeck>{ Bridge, Underpass }, FSettings{}, Flat, Skipped).empty() && Skipped == 1);
	Bridge.Points = { { -60, 12, 0 }, { 0, 18, 20 }, { 60, 25, 0 } };
	Piers = Build(std::vector<FDeck>{ Bridge }, FSettings{}, [](FPoint P) { return 2 + P.X * 0.03f; }, Skipped);
	TestTrue(TEXT("curved sloped viaduct supported"), Piers.size() >= 4);
	for (const FPier& Pier : Piers) TestTrue(TEXT("each support samples its own terrain"), FMath::Abs(Pier.Ground - (2 + Pier.Top.X * 0.03f)) < 0.001f && Pier.Top.Y > Pier.Ground + 3);
	Piers = Build(std::vector<FDeck>{ Bridge, Bridge }, FSettings{}, Flat, Skipped);
	int32 Duplicates = 0;
	for (int32 I = 0; I < int32(Piers.size()); I++) for (int32 J = I + 1; J < int32(Piers.size()); J++) Duplicates += Distance(Piers[I].Top, Piers[J].Top) >= 5.9f ? 0 : 1;
	TestEqual(TEXT("duplicate supports suppressed"), Duplicates, 0);
	std::vector<FDeck> City;
	for (int32 I = 0; I < 6000; I++)
	{
		FDeck Deck;
		Deck.bElevated = true;
		const float X = float(I % 100) * 140;
		const float Z = float(I / 100) * 40;
		Deck.Points = { { X, 12, Z }, { X + 100, 12, Z } };
		City.push_back(Deck);
	}
	const double Start = FPlatformTime::Seconds();
	Piers = Build(City, FSettings{}, Flat, Skipped);
	TestTrue(TEXT("large network retains all valid supports"), Piers.size() == 18000 && Skipped == 0);
	AddInfo(FString::Printf(TEXT("bridge layout: 6000 roads, %d piers, %.1f ms"), int32(Piers.size()), (FPlatformTime::Seconds() - Start) * 1000.0));
	return true;
}

#endif
