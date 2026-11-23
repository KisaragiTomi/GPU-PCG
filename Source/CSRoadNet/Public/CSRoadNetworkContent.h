// What an ACSRoadNetworkActor builds, held apart from it: the road mesh or tiles and their Nanite bakes, the
// markings, the batch buildings and the bridge piers (the traffic's two components hang on the network itself, CityEditGpu C4,
// CSRoadNetworkActor.h TrafficBodies, and so do the decal pool's, CityEditGpu B3, MarkingComponents). A network the size of Palmsland makes
// thousands of components; on the network itself, selecting it in the editor built a details tree of them
// all and drew every one of them with the selection outline (about a second, then four times the frame time
// while selected). The network keeps the settings and the operations, the manager's part.
//
// The network spawns its content when it first builds, at its own placement and attached to it. The content
// is never saved, copied, listed in the outliner or selected (clicking a road selects nothing); it goes with
// the network.
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "CSRoadNetworkContent.generated.h"

class UCSMeshRenderComponent;
class UInstancedStaticMeshComponent;
namespace CSRoad
{
struct FDecalTile;
}

UCLASS(NotPlaceable, Transient)
class CSROADNET_API ACSRoadNetworkContent : public AActor
{
	GENERATED_BODY()

public:
	ACSRoadNetworkContent();

	/** The whole network's road mesh, when it is not built in tiles. */
	UPROPERTY(VisibleAnywhere, Category = "CS2 Road")
	TObjectPtr<UCSMeshRenderComponent> RoadMesh;

	// The decals of a whole build: its rows in the network's decal pool (CityEditGpu B3, CSRoadDecalInstances.h; tiles have their own), drawn
	// by the pool's instanced components on the network itself. Handed back when the build goes in tiles, or with this content.
	TSharedPtr<CSRoad::FDecalTile> MarkingDecals;

	/** Columns, caps and footings, generated as one instanced component. */
	UPROPERTY(VisibleAnywhere, Category = "CS2 Road")
	TObjectPtr<UInstancedStaticMeshComponent> BridgePiers;

#if WITH_EDITOR
	virtual bool IsSelectable() const override { return false; }
	virtual bool IsListedInSceneOutliner() const override { return false; }
#endif
};
