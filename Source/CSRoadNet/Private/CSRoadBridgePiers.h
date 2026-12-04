// The bridge piers as the network draws them (CityEditGpu C3 P6, 2026-11-30): the decks the layout (CSRoadBridgePlacement.h) is made from,
// the ground under them, a pier's three instances, and FPiers, the piers that follow the road map's CPU mirror (CSRoadMapGpu.h) and are laid
// out again island by island once edits settle.
//
// Rules (what is implemented):
//  - A deck is the centre line of a road's two halves (the middle of their left and right edges, 65 points each), its width, the bottom of
//    its deck (its edge composition's lowest, at least 0.35 m below the road) and whether it is elevated and not a tunnel. BuildPreview takes
//    it from the build's EdgeGeometry and composition (Deck). FPiers takes it from the road map's record (DeckOfRecord): the halves' edges are
//    its curves 1-4, out of the map's frame into the network's; the width is its half width; the flags are the record's; the bottom is its
//    deck row (CSRoad::RoadMapDeckRow, written from the same composition, bit for bit as Deck's). The two decks differ by the rounding of the
//    frames alone (on Palmsland about a millimetre, Bridge.IslandsPalmsland).
//  - FPiers' order, the layout's: a road's centre curve's control points in the network's space, A, D, B then C (the order the spline network
//    keeps its edges in, CSRoadSplineNetwork_RecordBefore), then its key. It is read from the record, so it never waits for the network's
//    index, which a build may already have moved past what the mirror holds.
//  - When (user 10-28, kept 11-30): edits do not move the piers. After each build's detection has landed, the roads it affected and those
//    that went are noted by key (Note); once edits settle (no build for 0.3 s, as RefreshPreview waits) and the mirror has caught up with
//    the map, Apply takes the noted roads from it and lays out again only the islands they reach. A whole build (a build of everything, or
//    the whole network built at once) takes every road from the mirror once it has caught up with its Replace, and lays everything out again,
//    the ground traced afresh (Rebuild).
//  - The frame (the network's transform) is the one Rebuild took: the map writes its records in the network's frame then, and a new
//    transform is in the tile signature, so the next build is a whole one. Apply with another transform does nothing and says so.
//  - The ground is traced once a candidate, kept until Rebuild or ForgetGround: a world that changes under piers that do not move is not
//    traced again (user 11-30: accepted; the terrain layer forgets the boxes it changes, and a button forgets everything).
//  - The instances: three a pier (column, cap, footing), a pier's side by side, kept dense (a pier that goes takes the last pier into its
//    place). Apply moves only the instances of piers that changed (UpdateInstanceTransform without making the render state again: the
//    instance data manager sends just those); Rebuild, another component or other widths write them all, as BuildPreview writes them.
#pragma once

#include "CoreMinimal.h"
#include "CSRoadBridgePlacement.h"
#include "CSRoadCore.h"
#include "UObject/WeakObjectPtr.h"

class AActor;
class UInstancedStaticMeshComponent;
class UWorld;

namespace CSRoad
{
struct FRoadInstance;
struct FRoadMapMirror;
struct FSavedTerrain;
}

namespace CSRoadBridgePiers
{
// CSRoad.BridgeIslands: the piers follow the road map (FPiers) instead of the whole network's preview (BuildPreview).
bool IslandsOn();

// The deck BuildPreview takes of a road of the build.
CSRoadBridge::FDeck Deck(const CSRoad::FRoadInstance& Road, const CSRoad::EdgeGeometry& Edge);
// A deck from its halves' edges (the start half's left and right, the end half's; the network's space, metres).
CSRoadBridge::FDeck DeckOfHalves(const CSRoad::Bezier4x3 (&Halves)[4], float Width, float Bottom, bool bElevated);
// A column's width and the layout's settings from the network's.
float ColumnWidth(float PierWidth);
CSRoadBridge::FSettings Settings(float Spacing, float MinHeight, float PierWidth);
// A point of the network's space (CS2's metres, y up) in the network's frame (cm), as the piers are placed.
FVector Position(CSRoadBridge::FPoint Point);
// A pier's column, cap and footing in the network's frame, its column Column wide.
void Instances(const CSRoadBridge::FPier& Pier, float Column, float Footprint, FTransform (&Out)[3]);
// The component made to draw Transforms, all of them (BuildPreview's write).
void WriteAll(UInstancedStaticMeshComponent& Component, const TArray<FTransform>& Transforms);

// The ground under a point of the network's space: the snapshot's terrain (0 without), and with bTrace the world's static collision below
// it, the network and its content left out.
struct FGround
{
	const UWorld* World = nullptr;
	FTransform NetworkToWorld = FTransform::Identity;
	const CSRoad::FSavedTerrain* Terrain = nullptr;
	bool bTrace = true;
	const AActor* Network = nullptr;
	const AActor* Content = nullptr;

	float operator()(CSRoadBridge::FPoint Point) const;
};

// What FPiers reads of the road map's CPU mirror (CSRoadMapGpu.h, FRoadMapMirror): its serial and frame, its road slots' records
// (RoadMapRoadStride float4s a slot, CSRoadMapCommon.ush's layout) and their keys.
struct FMirrorView
{
	uint64 Serial = 0;
	FVector2D Origin = FVector2D::ZeroVector;
	TConstArrayView<FVector4f> Roads;
	TConstArrayView<uint64> Keys;
};
// A road map's mirror as FPiers reads it (FRoadMapGpu::GetMirror), good until the mirror next changes (a readback landing, on the game thread).
FMirrorView ViewOf(const CSRoad::FRoadMapMirror& Mirror);

// A road map record as the layout takes it: its deck in the network's space (Frame: the network's transform; Scale: the map's width scale,
// the length of 1 m of the network in the world, in cm), its order and its source (the words of the record the deck and the order come
// from). False for a slot whose record is not a road's.
bool DeckOfRecord(const FVector4f* Record, uint64 Key, const FVector2D& Origin, const FTransform& Frame, float Scale, CSRoadBridge::FRoadIn& Out);
// The map's WidthScale for a network's transform (CSRoadMapGpu.cpp: the length of the network's x, 1 m, in the world).
float WidthScale(const FTransform& NetworkToWorld);

// The piers on one instanced component, three instances a pier side by side, kept dense.
class FInstances
{
public:
	// Every pier Layout holds (Column: a column's width).
	void Rewrite(UInstancedStaticMeshComponent& Component, const CSRoadBridge::FLayout& Layout, float Column, float Footprint);
	// Changes applied, moving only their piers' instances. False (nothing done) when Component is not the one last written, the widths are
	// other, or its instances are not as they were left: the caller rewrites.
	bool Apply(UInstancedStaticMeshComponent& Component, const std::vector<CSRoadBridge::FPierChange>& Changes, float Column, float Footprint);
	void Reset();
	int32 NumPiers() const { return Slots.Num(); }
	// Whether Component is the one last written, with these widths, its instances as they were left (Apply would take changes).
	bool Writes(const UInstancedStaticMeshComponent* Component, float Column, float Footprint) const;

private:
	// The pier (its road's key, its span, where it stands) each slot of three instances holds, and a pier's slot.
	struct FSlot
	{
		uint64 Key = 0;
		int32 Span = 0;
		CSRoadBridge::FPier Pier;
	};
	TWeakObjectPtr<UInstancedStaticMeshComponent> Written;
	float WrittenColumnWidth = -1.0f;
	float WrittenFootprint = -1.0f;
	TArray<FSlot> Slots;
	TMap<TPair<uint64, int32>, int32> SlotOfPier;

	void Put(UInstancedStaticMeshComponent& Component, int32 Slot) const;
};

// The piers that follow a network's road map (the rules above).
class FPiers
{
public:
	struct FInputs
	{
		// The mirror, caught up with the map (FRoadMapGpu::IsMirrorAt(GetSerial())).
		FMirrorView Mirror;
		// The network's transform now.
		FTransform NetworkToWorld = FTransform::Identity;
		// The network's pier settings.
		float Spacing = 30.0f;
		float MinHeight = 3.0f;
		float PierWidth = 1.5f;
		// What the ground is traced against (FGround; its frame is the piers').
		const UWorld* World = nullptr;
		const CSRoad::FSavedTerrain* Terrain = nullptr;
		bool bTrace = true;
		const AActor* Network = nullptr;
		const AActor* Content = nullptr;
		// What draws the piers (the content's BridgePiers).
		UInstancedStaticMeshComponent* Component = nullptr;
	};

	// After a build's detection has landed: the roads it affected and those that went, by key, held for the next Apply.
	void Note(TConstArrayView<uint64> Affected, TConstArrayView<uint64> Gone);
	// Whether there is anything for Apply to do: noted roads, or ground forgotten.
	bool HasWork() const;
	// Whether Apply would leave everything as it is: nothing noted, no ground forgotten, MapSerial (the map's now) the serial last taken, and
	// the transform, the settings, what the ground is traced against and the component as they were.
	bool IsUpToDate(const FInputs& Inputs, uint64 MapSerial) const;
	// Nothing held yet (or let go): Rebuild, not Apply.
	bool IsValid() const { return bValid; }
	// Edits settled: the noted roads taken from the mirror and the islands they reach laid out again (and everything when the settings
	// changed), only the instances that changed written. False when nothing was done: not valid, no component, or another transform.
	bool Apply(const FInputs& Inputs);
	// A whole build: every road taken from the mirror, everything laid out again with the ground traced afresh, the instances written whole.
	bool Rebuild(const FInputs& Inputs);
	// The ground under a box of the world, or under every pier, traced again at the next Apply. A 2D box (world cm: the terrain layer's,
	// ACSRoadNetworkActor::TakeTerrainGroundChanges) is taken at the height of the network's origin.
	void ForgetGround(const FBox& WorldBox);
	void ForgetGround(const FBox2D& WorldBox);
	void ForgetGround();
	// Everything let go, the component's instances with it.
	void Reset(UInstancedStaticMeshComponent* Component);

	const CSRoadBridge::FLayout& GetLayout() const { return Layout; }
	uint64 GetSerial() const { return Serial; }
	int32 NumNoted() const { return Noted.Num(); }
	int32 NumPiers() const { return Layout.NumPiers(); }
	int32 NumSkipped() const { return Layout.NumSkipped(); }

private:
	CSRoadBridge::FLayout Layout;
	FInstances Written;
	TSet<uint64> Noted;
	bool bValid = false;
	uint64 Serial = 0;
	// The frame Rebuild took, the map's width scale in it, and what the ground was last traced against.
	FTransform Frame = FTransform::Identity;
	float FrameWidthScale = 100.0f;
	const UWorld* TracedWorld = nullptr;
	const CSRoad::FSavedTerrain* TracedTerrain = nullptr;
	bool bTracedTrace = true;

	CSRoadBridge::FLayout::FGroundAt GroundOf(const FInputs& Inputs) const;
	void Write(const FInputs& Inputs, const std::vector<CSRoadBridge::FPierChange>* Changes);
	void Verify(const FInputs& Inputs) const;
};
}
