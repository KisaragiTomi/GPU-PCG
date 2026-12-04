#include "CSRoadBridgePiers.h"

#include "Components/InstancedStaticMeshComponent.h"
#include "CSRoadGraph.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNet.h"
#include "CSRoadNetworkFile.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

static TAutoConsoleVariable<int32> CVarCSRoadBridgeIslands(TEXT("CSRoad.BridgeIslands"), 1,
	TEXT("1 (the default since 12-03): the bridge piers follow the road map, laid out again island by island once edits settle (CSRoadBridgePiers.h); 0: the whole network's preview lays them all out (BuildPreview)."));

static TAutoConsoleVariable<int32> CVarCSRoadBridgeIslandsVerify(TEXT("CSRoad.BridgeIslands.Verify"), 0,
	TEXT("1: after each Apply of the piers that follow the road map, every road held is laid out again at once (Build, the ground traced again) and compared pier for pier; what differs is logged."));

namespace
{
uint32 CSRoadBridgePiers_Word(float Value)
{
	uint32 Out = 0;
	FMemory::Memcpy(&Out, &Value, sizeof(Out));
	return Out;
}

// Control point P (0-3) of curve K of a road's record, in the map's frame (CSRoadMapCommon.ush: a.xyz b.x, b.yz c.xy, c.z d.xyz from row 3 + 3K).
FVector3f CSRoadBridgePiers_Point(const FVector4f* Record, int32 K, int32 P)
{
	const FVector4f* Rows = Record + 3 + K * 3;
	if (P == 0) return FVector3f(Rows[0].X, Rows[0].Y, Rows[0].Z);
	if (P == 1) return FVector3f(Rows[0].W, Rows[1].X, Rows[1].Y);
	if (P == 2) return FVector3f(Rows[1].Z, Rows[1].W, Rows[2].X);
	return FVector3f(Rows[2].Y, Rows[2].Z, Rows[2].W);
}

// A point of the map's frame (world cm relative to Origin, z the world's) back in the network's space (CS2's: metres, y up), undoing what the
// map's write took it through (CSRoadMapGpu.cpp: x, -z, y times 100, the network's transform, less Origin).
CSRoad::float3 CSRoadBridgePiers_Network(const FVector3f& Point, const FVector2D& Origin, const FTransform& Frame)
{
	const FVector Local = Frame.InverseTransformPosition(FVector(double(Point.X) + Origin.X, double(Point.Y) + Origin.Y, double(Point.Z)));
	return CSRoad::float3(float(Local.X * 0.01), float(Local.Z * 0.01), float(-Local.Y * 0.01));
}

CSRoad::Bezier4x3 CSRoadBridgePiers_Curve(const FVector4f* Record, int32 K, const FVector2D& Origin, const FTransform& Frame)
{
	CSRoad::float3 Points[4];
	for (int32 P = 0; P < 4; ++P) Points[P] = CSRoadBridgePiers_Network(CSRoadBridgePiers_Point(Record, K, P), Origin, Frame);
	return CSRoad::Bezier4x3(Points[0], Points[1], Points[2], Points[3]);
}

// What a record's deck and order are made from, word for word (its centre curve and its halves' edges, its half width, the flags the deck
// reads, its deck's bottom), and that bottom (its deck row, the build's metres). False for a slot whose record is not a road's.
bool CSRoadBridgePiers_Source(const FVector4f* Record, std::vector<std::uint32_t>& OutSource, bool& bOutElevated, float& OutBottom)
{
	using namespace CSRoad;
	const uint32 Flags = CSRoadBridgePiers_Word(Record[0].X);
	if ((Flags & RoadMapFlag::Valid) == 0) return false;
	bOutElevated = (Flags & (RoadMapFlag::Elevated | RoadMapFlag::Tunnel)) == RoadMapFlag::Elevated;
	OutBottom = Record[RoadMapDeckRow].X;
	OutSource.clear();
	OutSource.reserve(63);
	for (int32 Row = 3; Row < 3 + 5 * 3; ++Row)
	{
		const FVector4f& Value = Record[Row];
		for (const float Part : { Value.X, Value.Y, Value.Z, Value.W }) OutSource.push_back(CSRoadBridgePiers_Word(Part));
	}
	OutSource.push_back(CSRoadBridgePiers_Word(Record[2].Z));
	OutSource.push_back(Flags & (RoadMapFlag::Valid | RoadMapFlag::Elevated | RoadMapFlag::Tunnel));
	OutSource.push_back(CSRoadBridgePiers_Word(OutBottom));
	return true;
}

// The rest of a record's road once its source is known: its deck in the network's space and its order. Scale: the map's width scale.
void CSRoadBridgePiers_Road(const FVector4f* Record, const FVector2D& Origin, const FTransform& Frame, float Scale, bool bElevated, float Bottom, CSRoadBridge::FRoadIn& Out)
{
	const CSRoad::Bezier4x3 Halves[4] = { CSRoadBridgePiers_Curve(Record, 1, Origin, Frame), CSRoadBridgePiers_Curve(Record, 2, Origin, Frame), CSRoadBridgePiers_Curve(Record, 3, Origin, Frame),
		CSRoadBridgePiers_Curve(Record, 4, Origin, Frame) };
	const float Width = float(double(Record[2].Z) * 2.0 / double(Scale));
	Out.Deck = CSRoadBridgePiers::DeckOfHalves(Halves, Width, Bottom, bElevated);
	const CSRoad::Bezier4x3 Centre = CSRoadBridgePiers_Curve(Record, 0, Origin, Frame);
	int32 Word = 0;
	for (const CSRoad::float3& Point : { Centre.a, Centre.d, Centre.b, Centre.c })
	{
		Out.Order[Word++] = CSRoadBridge::OrderWord(Point.x);
		Out.Order[Word++] = CSRoadBridge::OrderWord(Point.y);
		Out.Order[Word++] = CSRoadBridge::OrderWord(Point.z);
	}
}

bool CSRoadBridgePiers_SameBits(float A, float B)
{
	return CSRoadBridgePiers_Word(A) == CSRoadBridgePiers_Word(B);
}
}

namespace CSRoadBridgePiers
{
bool IslandsOn()
{
	return CVarCSRoadBridgeIslands.GetValueOnGameThread() != 0;
}

CSRoadBridge::FDeck DeckOfHalves(const CSRoad::Bezier4x3 (&Halves)[4], float Width, float Bottom, bool bElevated)
{
	CSRoadBridge::FDeck Out;
	Out.Width = Width;
	Out.Bottom = Bottom;
	Out.bElevated = bElevated;
	Out.Points.reserve(130);
	for (int32 Half = 0; Half < 2; ++Half)
	{
		const CSRoad::Bezier4x3 Center = CSRoad::MathUtils::Lerp(Halves[Half * 2], Halves[Half * 2 + 1], 0.5f);
		for (int32 I = 0; I <= 64; ++I)
		{
			const CSRoad::float3 Point = CSRoad::MathUtils::Position(Center, I / 64.0f);
			Out.Points.push_back({Point.x, Point.y, Point.z});
		}
	}
	return Out;
}

CSRoadBridge::FDeck Deck(const CSRoad::FRoadInstance& Road, const CSRoad::EdgeGeometry& Edge)
{
	using namespace CSRoad;
	const NetCompositionData& Composition = Road.EdgeComposition->Data;
	const Bezier4x3 Halves[4] = { Edge.m_Start.m_Left, Edge.m_Start.m_Right, Edge.m_End.m_Left, Edge.m_End.m_Right };
	const bool bElevated = (Composition.m_Flags.m_General & (CompositionFlags_General_Elevated | CompositionFlags_General_Tunnel)) == CompositionFlags_General_Elevated;
	return DeckOfHalves(Halves, Composition.m_Width, FMath::Min(-0.35f, Composition.m_HeightRange.min), bElevated);
}

float ColumnWidth(float PierWidth)
{
	return FMath::Clamp(PierWidth, 0.5f, 5.0f);
}

CSRoadBridge::FSettings Settings(float Spacing, float MinHeight, float PierWidth)
{
	CSRoadBridge::FSettings Out;
	Out.Spacing = Spacing;
	Out.MinHeight = MinHeight;
	Out.Footprint = ColumnWidth(PierWidth) * 2;
	return Out;
}

FVector Position(CSRoadBridge::FPoint Point)
{
	return FVector(Point.X, -Point.Z, Point.Y) * 100.0;
}

void Instances(const CSRoadBridge::FPier& Pier, float Column, float Footprint, FTransform (&Out)[3])
{
	const FVector Top = Position(Pier.Top);
	const float Height = Pier.Top.Y - Pier.Ground;
	const FQuat Rotation = FRotator(0, FMath::RadiansToDegrees(FMath::Atan2(-Pier.Direction.Z, Pier.Direction.X)), 0).Quaternion();
	const float CapHeight = 0.7f;
	const float ColumnHeight = Height - CapHeight;
	Out[0] = FTransform(Rotation, FVector(Top.X, Top.Y, (Pier.Ground + ColumnHeight * 0.5f) * 100), FVector(Column, Column, ColumnHeight));
	Out[1] = FTransform(Rotation, Top - FVector(0, 0, CapHeight * 50), FVector(Column * 1.4f, FMath::Max(Column, Pier.Width * 0.8f), CapHeight));
	// The footing is embedded 0.35 m, with 0.15 m visible above the sampled ground.
	Out[2] = FTransform(Rotation, FVector(Top.X, Top.Y, Pier.Ground * 100 - 10), FVector(Footprint, Footprint, 0.5));
}

void WriteAll(UInstancedStaticMeshComponent& Component, const TArray<FTransform>& Transforms)
{
	if (Component.GetInstanceCount() != Transforms.Num())
	{
		Component.ClearInstances();
		if (!Transforms.IsEmpty()) Component.AddInstances(Transforms, false, false, false);
	}
	else if (!Transforms.IsEmpty()) Component.BatchUpdateInstancesTransforms(0, Transforms, false, true, true);
}

float FGround::operator()(CSRoadBridge::FPoint Point) const
{
	float Ground = Terrain ? Terrain->Sample(CSRoad::float3(Point.X, Point.Y, Point.Z)) : 0;
	if (!bTrace || !World) return Ground;
	const FVector Start = NetworkToWorld.TransformPosition(Position(Point) - FVector(0, 0, 50));
	const FVector End = NetworkToWorld.TransformPosition(FVector(Point.X * 100, -Point.Z * 100, Ground * 100 - 10000));
	FCollisionQueryParams Query(SCENE_QUERY_STAT(CSRoadBridgeGround), true, Network);
	Query.AddIgnoredActor(Content);
	FHitResult Hit;
	if (World->LineTraceSingleByObjectType(Hit, Start, End, FCollisionObjectQueryParams(ECC_WorldStatic), Query)) Ground = float(NetworkToWorld.InverseTransformPosition(Hit.ImpactPoint).Z * 0.01);
	return Ground;
}

FMirrorView ViewOf(const CSRoad::FRoadMapMirror& Mirror)
{
	const int32 Slots = FMath::Min3(int32(Mirror.RoadSlots), Mirror.Roads.Num() / int32(CSRoad::RoadMapRoadStride), Mirror.RoadKeys.Num());
	FMirrorView Out;
	Out.Serial = Mirror.Serial;
	Out.Origin = Mirror.Origin;
	Out.Roads = TConstArrayView<FVector4f>(Mirror.Roads.GetData(), Slots * int32(CSRoad::RoadMapRoadStride));
	Out.Keys = TConstArrayView<uint64>(Mirror.RoadKeys.GetData(), Slots);
	return Out;
}

float WidthScale(const FTransform& NetworkToWorld)
{
	return float(NetworkToWorld.TransformVector(FVector(100.0, 0.0, 0.0)).Size());
}

bool DeckOfRecord(const FVector4f* Record, uint64 Key, const FVector2D& Origin, const FTransform& Frame, float Scale, CSRoadBridge::FRoadIn& Out)
{
	bool bElevated = false;
	float DeckBottom = 0.0f;
	if (!CSRoadBridgePiers_Source(Record, Out.Source, bElevated, DeckBottom)) return false;
	Out.Key = Key;
	CSRoadBridgePiers_Road(Record, Origin, Frame, Scale, bElevated, DeckBottom, Out);
	return true;
}

void FInstances::Put(UInstancedStaticMeshComponent& Component, int32 Slot) const
{
	FTransform Parts[3];
	Instances(Slots[Slot].Pier, WrittenColumnWidth, WrittenFootprint, Parts);
	for (int32 K = 0; K < 3; ++K) Component.UpdateInstanceTransform(Slot * 3 + K, Parts[K], false, false, true);
}

void FInstances::Rewrite(UInstancedStaticMeshComponent& Component, const CSRoadBridge::FLayout& Layout, float Column, float Footprint)
{
	Slots.Reset();
	SlotOfPier.Reset();
	Layout.ForEachPier([this](std::uint64_t Key, int Span, const CSRoadBridge::FPier& Pier) { Slots.Add({Key, int32(Span), Pier}); });
	// By road and span: the same piers always written the same way.
	Slots.Sort([](const FSlot& A, const FSlot& B) { return A.Key != B.Key ? A.Key < B.Key : A.Span < B.Span; });
	TArray<FTransform> Transforms;
	Transforms.Reserve(Slots.Num() * 3);
	for (int32 Slot = 0; Slot < Slots.Num(); ++Slot)
	{
		FTransform Parts[3];
		Instances(Slots[Slot].Pier, Column, Footprint, Parts);
		Transforms.Append(Parts, 3);
		SlotOfPier.Add(TPair<uint64, int32>(Slots[Slot].Key, Slots[Slot].Span), Slot);
	}
	WriteAll(Component, Transforms);
	Written = &Component;
	WrittenColumnWidth = Column;
	WrittenFootprint = Footprint;
}

bool FInstances::Apply(UInstancedStaticMeshComponent& Component, const std::vector<CSRoadBridge::FPierChange>& Changes, float Column, float Footprint)
{
	if (Written.Get() != &Component || WrittenColumnWidth != Column || WrittenFootprint != Footprint || Component.GetInstanceCount() != Slots.Num() * 3) return false;
	if (Changes.empty()) return true;
	// A pier's last change is what it is now (the settings and then the roads may each have laid it out again).
	TMap<TPair<uint64, int32>, int32> LastOf;
	for (int32 I = 0; I < int32(Changes.size()); ++I) LastOf.Add(TPair<uint64, int32>(Changes[I].Key, Changes[I].Span), I);
	TArray<int32> Final;
	LastOf.GenerateValueArray(Final);
	Final.Sort();
	// The piers that went leave holes; those that came take them, or go after the last; those that moved are written where they are.
	TArray<int32> Holes;
	for (const int32 I : Final)
	{
		const CSRoadBridge::FPierChange& Change = Changes[I];
		int32 Slot = INDEX_NONE;
		if (!Change.bHas && SlotOfPier.RemoveAndCopyValue(TPair<uint64, int32>(Change.Key, Change.Span), Slot)) Holes.Add(Slot);
	}
	TArray<FTransform> Appended;
	for (const int32 I : Final)
	{
		const CSRoadBridge::FPierChange& Change = Changes[I];
		if (!Change.bHas) continue;
		const TPair<uint64, int32> Id(Change.Key, Change.Span);
		int32 Slot = INDEX_NONE;
		if (const int32* Held = SlotOfPier.Find(Id)) Slot = *Held;
		else if (Holes.Num() > 0)
		{
			Slot = Holes.Pop(EAllowShrinking::No);
			SlotOfPier.Add(Id, Slot);
		}
		if (Slot != INDEX_NONE)
		{
			Slots[Slot] = {Change.Key, Change.Span, Change.Pier};
			Put(Component, Slot);
			continue;
		}
		SlotOfPier.Add(Id, Slots.Num());
		Slots.Add({Change.Key, Change.Span, Change.Pier});
		FTransform Parts[3];
		Instances(Change.Pier, Column, Footprint, Parts);
		Appended.Append(Parts, 3);
	}
	if (Appended.Num() > 0) Component.AddInstances(Appended, false, false, false);
	if (Holes.Num() == 0) return true;
	// The holes left filled from the end, lowest first, and the end let go: the instances stay dense, and only the last ones are removed
	// (removing from the end moves no other instance).
	Holes.Sort();
	TSet<int32> Free(Holes);
	int32 Last = Slots.Num() - 1;
	for (const int32 Hole : Holes)
	{
		while (Last > Hole && Free.Contains(Last)) --Last;
		if (Last <= Hole) break;
		Slots[Hole] = Slots[Last];
		SlotOfPier.Add(TPair<uint64, int32>(Slots[Hole].Key, Slots[Hole].Span), Hole);
		Put(Component, Hole);
		Free.Remove(Hole);
		Free.Add(Last);
		--Last;
	}
	const int32 Kept = Slots.Num() - Holes.Num();
	TArray<int32> Tail;
	Tail.Reserve((Slots.Num() - Kept) * 3);
	for (int32 Index = Slots.Num() * 3 - 1; Index >= Kept * 3; --Index) Tail.Add(Index);
	Component.RemoveInstances(Tail, true);
	Slots.SetNum(Kept);
	return true;
}

void FInstances::Reset()
{
	Written.Reset();
	WrittenColumnWidth = -1.0f;
	WrittenFootprint = -1.0f;
	Slots.Reset();
	SlotOfPier.Reset();
}

bool FInstances::Writes(const UInstancedStaticMeshComponent* Component, float Column, float Footprint) const
{
	return Component && Written.Get() == Component && WrittenColumnWidth == Column && WrittenFootprint == Footprint && Component->GetInstanceCount() == Slots.Num() * 3;
}

void FPiers::Note(TConstArrayView<uint64> Affected, TConstArrayView<uint64> Gone)
{
	// Nothing held: the next Rebuild takes every road anyway.
	if (!bValid) return;
	for (const uint64 Key : Affected) Noted.Add(Key);
	for (const uint64 Key : Gone) Noted.Add(Key);
}

bool FPiers::HasWork() const
{
	return bValid && (Noted.Num() > 0 || Layout.HasForgotten());
}

bool FPiers::IsUpToDate(const FInputs& Inputs, uint64 MapSerial) const
{
	if (!bValid || HasWork() || Serial != MapSerial || !Frame.Equals(Inputs.NetworkToWorld, 0.0)) return false;
	if (Inputs.World != TracedWorld || Inputs.Terrain != TracedTerrain || Inputs.bTrace != bTracedTrace) return false;
	const CSRoadBridge::FSettings Next = CSRoadBridge::Clamped(Settings(Inputs.Spacing, Inputs.MinHeight, Inputs.PierWidth));
	const CSRoadBridge::FSettings& Held = Layout.GetSettings();
	if (!CSRoadBridgePiers_SameBits(Next.Spacing, Held.Spacing) || !CSRoadBridgePiers_SameBits(Next.MinHeight, Held.MinHeight) || !CSRoadBridgePiers_SameBits(Next.Footprint, Held.Footprint)) return false;
	const float Column = ColumnWidth(Inputs.PierWidth);
	return Written.Writes(Inputs.Component, Column, Column * 2);
}

CSRoadBridge::FLayout::FGroundAt FPiers::GroundOf(const FInputs& Inputs) const
{
	FGround Ground;
	Ground.World = Inputs.World;
	Ground.NetworkToWorld = Frame;
	Ground.Terrain = Inputs.Terrain;
	Ground.bTrace = Inputs.bTrace;
	Ground.Network = Inputs.Network;
	Ground.Content = Inputs.Content;
	return [Ground](CSRoadBridge::FPoint Point) { return Ground(Point); };
}

void FPiers::Write(const FInputs& Inputs, const std::vector<CSRoadBridge::FPierChange>* Changes)
{
	const float Column = ColumnWidth(Inputs.PierWidth);
	const float Footprint = Column * 2;
	if (!Changes || !Written.Apply(*Inputs.Component, *Changes, Column, Footprint)) Written.Rewrite(*Inputs.Component, Layout, Column, Footprint);
}

bool FPiers::Apply(const FInputs& Inputs)
{
	if (!bValid || !Inputs.Component || !Frame.Equals(Inputs.NetworkToWorld, 0.0)) return false;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoadBridge_Apply);
	const double Start = FPlatformTime::Seconds();
	// Another ground to trace against (the snapshot's terrain, the world, tracing on or off): every candidate asked again.
	if (Inputs.World != TracedWorld || Inputs.Terrain != TracedTerrain || Inputs.bTrace != bTracedTrace)
	{
		Layout.ForgetGround();
		TracedWorld = Inputs.World;
		TracedTerrain = Inputs.Terrain;
		bTracedTrace = Inputs.bTrace;
	}
	const CSRoadBridge::FLayout::FGroundAt Ground = GroundOf(Inputs);
	std::vector<CSRoadBridge::FPierChange> Changes;
	Layout.SetSettings(Settings(Inputs.Spacing, Inputs.MinHeight, Inputs.PierWidth), Ground, &Changes);
	std::vector<CSRoadBridge::FRoadIn> Changed;
	std::vector<std::uint64_t> Gone;
	const int32 NumNoted = Noted.Num();
	if (NumNoted > 0)
	{
		// The noted roads as the mirror holds them: a road in it whose record reads as before is left alone, one not in it went.
		const FMirrorView& Mirror = Inputs.Mirror;
		const int32 Stride = int32(CSRoad::RoadMapRoadStride);
		const int32 NumSlots = FMath::Min(Mirror.Roads.Num() / Stride, Mirror.Keys.Num());
		TSet<uint64> Found;
		for (int32 Slot = 0; Slot < NumSlots; ++Slot)
		{
			const uint64 Key = Mirror.Keys[Slot];
			if (!Noted.Contains(Key)) continue;
			const FVector4f* Record = &Mirror.Roads[Slot * Stride];
			CSRoadBridge::FRoadIn In;
			bool bElevated = false;
			float DeckBottom = 0.0f;
			if (!CSRoadBridgePiers_Source(Record, In.Source, bElevated, DeckBottom)) continue;
			Found.Add(Key);
			if (Layout.Holds(Key, In.Source)) continue;
			In.Key = Key;
			CSRoadBridgePiers_Road(Record, Mirror.Origin, Frame, FrameWidthScale, bElevated, DeckBottom, In);
			Changed.push_back(MoveTemp(In));
		}
		for (const uint64 Key : Noted) if (!Found.Contains(Key)) Gone.push_back(Key);
		std::sort(Gone.begin(), Gone.end());
		Noted.Reset();
	}
	Layout.Update(MoveTemp(Changed), Gone, Ground, &Changes);
	Write(Inputs, &Changes);
	Serial = Inputs.Mirror.Serial;
	// Nothing noted and nothing laid out: nothing to say (Apply may be asked at every settle).
	if (NumNoted == 0 && Changes.empty() && Layout.GetStats().IslandsLaidOut == 0) return true;
	const CSRoadBridge::FLayoutStats& Stats = Layout.GetStats();
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: bridge piers: %d noted roads, %d changed, %d gone; %d islands laid out again (%d roads), %d piers moved, came or went, %d ground traces (%d held); %d piers, %d places skipped; %.2f ms"),
		Inputs.Network ? *Inputs.Network->GetName() : TEXT("Bridge piers"), NumNoted, Stats.Changed, Stats.Gone, Stats.IslandsLaidOut, Stats.RoadsLaidOut, int32(Changes.size()), Stats.GroundCalls,
		Stats.GroundHeld, Stats.Piers, Stats.Skipped, (FPlatformTime::Seconds() - Start) * 1000.0);
	if (CVarCSRoadBridgeIslandsVerify.GetValueOnGameThread() != 0) Verify(Inputs);
	return true;
}

bool FPiers::Rebuild(const FInputs& Inputs)
{
	if (!Inputs.Component) return false;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSRoadBridge_Rebuild);
	const double Start = FPlatformTime::Seconds();
	// Another frame: every deck comes out of the records differently.
	if (!bValid || !Frame.Equals(Inputs.NetworkToWorld, 0.0)) Layout.Reset();
	Frame = Inputs.NetworkToWorld;
	FrameWidthScale = WidthScale(Frame);
	TracedWorld = Inputs.World;
	TracedTerrain = Inputs.Terrain;
	bTracedTrace = Inputs.bTrace;
	const CSRoadBridge::FLayout::FGroundAt Ground = GroundOf(Inputs);
	Layout.SetSettings(Settings(Inputs.Spacing, Inputs.MinHeight, Inputs.PierWidth), Ground, nullptr);
	// Everything laid out again with the ground traced afresh, as a whole build always did; a deck whose record reads as before is kept.
	Layout.ForgetGround();
	const FMirrorView& Mirror = Inputs.Mirror;
	const int32 Stride = int32(CSRoad::RoadMapRoadStride);
	const int32 NumSlots = FMath::Min(Mirror.Roads.Num() / Stride, Mirror.Keys.Num());
	std::vector<CSRoadBridge::FRoadIn> Changed;
	TSet<uint64> Found;
	Found.Reserve(NumSlots);
	for (int32 Slot = 0; Slot < NumSlots; ++Slot)
	{
		const FVector4f* Record = &Mirror.Roads[Slot * Stride];
		CSRoadBridge::FRoadIn In;
		bool bElevated = false;
		float DeckBottom = 0.0f;
		if (!CSRoadBridgePiers_Source(Record, In.Source, bElevated, DeckBottom)) continue;
		const uint64 Key = Mirror.Keys[Slot];
		Found.Add(Key);
		if (Layout.Holds(Key, In.Source)) continue;
		In.Key = Key;
		CSRoadBridgePiers_Road(Record, Mirror.Origin, Frame, FrameWidthScale, bElevated, DeckBottom, In);
		Changed.push_back(MoveTemp(In));
	}
	std::vector<std::uint64_t> Gone;
	for (const std::uint64_t Key : Layout.Keys()) if (!Found.Contains(Key)) Gone.push_back(Key);
	std::sort(Gone.begin(), Gone.end());
	Layout.Update(MoveTemp(Changed), Gone, Ground, nullptr);
	Noted.Reset();
	bValid = true;
	Serial = Mirror.Serial;
	Write(Inputs, nullptr);
	const CSRoadBridge::FLayoutStats& Stats = Layout.GetStats();
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: %d bridge piers under %d elevated roads of %d, %d places skipped; %d islands (the largest %d roads); %d ground traces; %.1f ms"),
		Inputs.Network ? *Inputs.Network->GetName() : TEXT("Bridge piers"), Stats.Piers, Stats.Elevated, Stats.Roads, Stats.Skipped, Stats.Islands, Stats.LargestIsland, Stats.GroundCalls,
		(FPlatformTime::Seconds() - Start) * 1000.0);
	return true;
}

void FPiers::ForgetGround(const FBox& WorldBox)
{
	if (!bValid || !WorldBox.IsValid) return;
	// The box's corners in the network's space (x and z, metres): the box there round them.
	float MinX = TNumericLimits<float>::Max(), MinZ = MinX, MaxX = -MinX, MaxZ = -MinX;
	for (int32 Corner = 0; Corner < 8; ++Corner)
	{
		const FVector World((Corner & 1) ? WorldBox.Max.X : WorldBox.Min.X, (Corner & 2) ? WorldBox.Max.Y : WorldBox.Min.Y, (Corner & 4) ? WorldBox.Max.Z : WorldBox.Min.Z);
		const FVector Local = Frame.InverseTransformPosition(World);
		MinX = FMath::Min(MinX, float(Local.X * 0.01));
		MaxX = FMath::Max(MaxX, float(Local.X * 0.01));
		MinZ = FMath::Min(MinZ, float(-Local.Y * 0.01));
		MaxZ = FMath::Max(MaxZ, float(-Local.Y * 0.01));
	}
	Layout.ForgetGround(MinX, MinZ, MaxX, MaxZ);
}

void FPiers::ForgetGround(const FBox2D& WorldBox)
{
	if (!WorldBox.bIsValid) return;
	const double Z = Frame.GetLocation().Z;
	ForgetGround(FBox(FVector(WorldBox.Min, Z), FVector(WorldBox.Max, Z)));
}

void FPiers::ForgetGround()
{
	if (bValid) Layout.ForgetGround();
}

void FPiers::Reset(UInstancedStaticMeshComponent* Component)
{
	Layout.Reset();
	Written.Reset();
	Noted.Reset();
	bValid = false;
	Serial = 0;
	if (Component) Component->ClearInstances();
}

void FPiers::Verify(const FInputs& Inputs) const
{
	int Skipped = 0;
	const std::vector<CSRoadBridge::FPier> Whole = CSRoadBridge::Build(Layout.DecksInOrder(), Layout.GetSettings(), GroundOf(Inputs), Skipped);
	const std::vector<CSRoadBridge::FPier> Held = Layout.PiersInOrder();
	int32 Differ = FMath::Abs(int32(Whole.size()) - int32(Held.size()));
	for (std::size_t I = 0; I < FMath::Min(Whole.size(), Held.size()); ++I)
	{
		const CSRoadBridge::FPier& A = Whole[I];
		const CSRoadBridge::FPier& B = Held[I];
		const bool bSame = A.Road == B.Road && CSRoadBridgePiers_SameBits(A.Top.X, B.Top.X) && CSRoadBridgePiers_SameBits(A.Top.Y, B.Top.Y) && CSRoadBridgePiers_SameBits(A.Top.Z, B.Top.Z)
			&& CSRoadBridgePiers_SameBits(A.Ground, B.Ground) && CSRoadBridgePiers_SameBits(A.Width, B.Width);
		Differ += bSame ? 0 : 1;
	}
	const FString Name = Inputs.Network ? Inputs.Network->GetName() : FString(TEXT("Bridge piers"));
	if (Differ == 0 && Skipped == Layout.NumSkipped())
	{
		UE_LOG(LogCSRoadNet, Log, TEXT("%s: bridge piers: island by island the same as the whole network at once (%d piers)"), *Name, int32(Held.size()));
		return;
	}
	UE_LOG(LogCSRoadNet, Warning, TEXT("%s: bridge piers: laid out island by island they differ from the whole network laid out at once in %d piers (%d against %d; %d places skipped against %d)"),
		*Name, Differ, int32(Held.size()), int32(Whole.size()), Layout.NumSkipped(), Skipped);
}
}
