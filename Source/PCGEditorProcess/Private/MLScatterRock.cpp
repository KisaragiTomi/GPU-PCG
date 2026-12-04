#include "MLScatterRock.h"
#include "MLScatter.h"
#include "Components/StaticMeshComponent.h"

AMLScatterRock::AMLScatterRock()
{
#if WITH_EDITORONLY_DATA
	// Attached under the always-loaded generator, so it streams with it.
	bIsSpatiallyLoaded=false;
#endif
}

void AMLScatterRock::UpdateTileIndex()
{
	AMLScatter* Generator=IsActorBeingDestroyed()?nullptr:Cast<AMLScatter>(GetAttachParentActor());
	if (IndexedGenerator.Get()!=Generator)
	{
		if (auto* Previous=IndexedGenerator.Get()) Previous->UnindexRock(this);
		IndexedGenerator=Generator;
	}
	if (Generator) Generator->IndexRock(this);
}

void AMLScatterRock::PostRegisterAllComponents()
{
	Super::PostRegisterAllComponents();
	auto* Mesh=GetStaticMeshComponent();
	if (!Mesh) return;
	if (!Mesh->TransformUpdated.IsBoundToObject(this)) Mesh->TransformUpdated.AddWeakLambda(this,[this](USceneComponent*,EUpdateTransformFlags,ETeleportType) { UpdateTileIndex(); });
#if WITH_EDITOR
	if (!Mesh->OnStaticMeshChanged().IsBoundToObject(this)) Mesh->OnStaticMeshChanged().AddWeakLambda(this,[this](UStaticMeshComponent*) { UpdateTileIndex(); });
#endif
	UpdateTileIndex();
}

void AMLScatterRock::PostUnregisterAllComponents()
{
	if (auto* Previous=IndexedGenerator.Get()) Previous->UnindexRock(this);
	IndexedGenerator.Reset();
	Super::PostUnregisterAllComponents();
}

void AMLScatterRock::Destroyed()
{
	if (auto* Previous=IndexedGenerator.Get()) Previous->UnindexRock(this);
	IndexedGenerator.Reset();
	Super::Destroyed();
}

#if WITH_EDITOR
void AMLScatterRock::PostEditUndo()
{
	Super::PostEditUndo();
	UpdateTileIndex();
}
#endif
