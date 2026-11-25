#include "CSCityBuildingActor.h"

#include "CSCityBuildingPrint.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityLayout.h"
#include "CSCityStreetActor.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSRoadNetworkActor.h"
#include "Hash/xxhash.h"

namespace
{
// Where a building stands among the paths and the terraces (CSCity::FootprintSite), the CPU's still (CSCityBuildingPrint.h).
CSCity::ELotSite CSCityBuildingActor_Site(const ACSCityBuildingActor& Building)
{
	double Top = 0.0;
	return CSCity::FootprintSite(Building.Footprint(), CSCity::GroundLotObstacles(Building.GetWorld()), Top);
}
}

UCSCityOutlineComponent::UCSCityOutlineComponent(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	// A 20 x 14 m rectangle to start from.
	ClearSplinePoints(false);
	for (const FVector& Corner : { FVector(-1000.0, -700.0, 0.0), FVector(1000.0, -700.0, 0.0), FVector(1000.0, 700.0, 0.0), FVector(-1000.0, 700.0, 0.0) })
	{
		AddSplinePoint(Corner, ESplineCoordinateSpace::Local, false);
		SetSplinePointType(GetNumberOfSplinePoints() - 1, ESplinePointType::Linear, false);
	}
	SetClosedLoop(true, false);
	UpdateSpline();
}

void UCSCityOutlineComponent::UpdateSpline()
{
	Super::UpdateSpline();
	if (IsTemplate()) return;
	if (ACSCityBuildingActor* Building = Cast<ACSCityBuildingActor>(GetOwner())) Building->Rebuild();
}

ACSCityBuildingActor::ACSCityBuildingActor()
{
	PrimaryActorTick.bCanEverTick = false;
	Outline = CreateDefaultSubobject<UCSCityOutlineComponent>(TEXT("Outline"));
	RootComponent = Outline;
}

TArray<FVector2D> ACSCityBuildingActor::Footprint() const
{
	TArray<FVector2D> Points;
	if (!Outline) return Points;
	for (int32 I = 0; I < Outline->GetNumberOfSplinePoints(); I++) Points.Add(FVector2D(Outline->GetLocationAtSplinePoint(I, ESplineCoordinateSpace::World)));
	return CSCity::ConvexHull(Points);
}

TArray<FVector2D> ACSCityBuildingActor::Reservation() const
{
	return CSCity::Grow(Footprint(), double(Setback) * 100.0);
}

bool ACSCityBuildingActor::GarageDoor(FVector& OutDoor, FVector& OutFacing) const
{
	const TArray<FVector2D> Hull = Footprint();
	if (!bHasGarage || Hull.Num() < 3) return false;
	FVector2D Centre = FVector2D::ZeroVector;
	for (const FVector2D& Corner : Hull) Centre += Corner / Hull.Num();
	const FVector2D Mark(GetActorTransform().TransformPosition(GarageLocation));
	double Best = TNumericLimits<double>::Max();
	for (int32 I = 0; I < Hull.Num(); I++)
	{
		const FVector2D& A = Hull[I];
		const FVector2D& B = Hull[(I + 1) % Hull.Num()];
		const FVector2D Door = FMath::ClosestPointOnSegment2D(Mark, A, B);
		const double Distance = FVector2D::Distance(Mark, Door);
		FVector2D Out = FVector2D(B.Y - A.Y, A.X - B.X).GetSafeNormal();
		if (Distance >= Best || Out.IsNearlyZero()) continue;
		if (FVector2D::DotProduct(Out, Door - Centre) < 0.0) Out = -Out;
		Best = Distance;
		OutDoor = FVector(Door, GetActorLocation().Z);
		OutFacing = FVector(Out, 0.0);
	}
	return Best < TNumericLimits<double>::Max();
}

TArray<FString> ACSCityBuildingActor::GetRoadPrefabOptions() const
{
	return ACSRoadNetworkActor::RoadPrefabNames(ACSRoadNetworkActor::NetworkOf(this));
}

void ACSCityBuildingActor::Rebuild()
{
	if (!Outline || IsTemplate() || !GetWorld()) return;
	WriteModules();
	NotifyNetwork();
}

void ACSCityBuildingActor::StartPrintScan(bool bRecord)
{
	const TArray<FVector2D> Hull = Footprint();
	if (Hull.Num() < 3) return;
	if (!PrintTable) PrintTable = CSCity::MakeBuildingPrintTable();
	CSCity::FBuildingPrintInputs In;
	const ACSCityFieldActor* Field = ACSCityFieldActor::Find(GetWorld());
	In.Field = Field ? Field->GpuField() : nullptr;
	In.Box = FBox2D(Hull);
	// Changed: written again, the fingerprint the scan stored being what the write reads (but for a change since, which scans again).
	TFunction<void(bool)> Landed;
	if (!bRecord) Landed = [Self = TWeakObjectPtr<ACSCityBuildingActor>(this)](bool bChanged) { if (ACSCityBuildingActor* This = Self.Get(); This && bChanged) This->WriteModules(/*bScanned*/ true); };
	CSCity::StartBuildingPrintScan(*PrintTable, MoveTemp(In), MoveTemp(Landed));
}

void ACSCityBuildingActor::WriteModules(bool bScanned)
{
	if (!Outline || IsTemplate() || !GetWorld()) return;
	// Never over a path or across a terrace's side, as every building on the ground (CSCityGround.h): not built there. Where it stands
	// stays the user's: on a terrace too, at the actor's height.
	const CSCity::ELotSite Where = CSCityBuildingActor_Site(*this);
	WrittenSite = uint8(Where);
	const bool bBuildable = Where != CSCity::ELotSite::None;
	Status = bBuildable ? FString() : FString(TEXT("Not built: over a path, or across a terrace's side"));
	UCSCityFacadeKit* Used = Kit ? Kit.Get() : UCSCityFacadeKit::Default();
	if (!Used || !bBuildable)
	{
		if (FacadePage) CSCity::RemoveFacadeKey(*FacadePage, FIntPoint::ZeroValue);
		return;
	}
	// The kit's tables (CityEditGpu A5): while a mesh its attachments need is on its way, what it last wrote stays, and it writes once they
	// are in.
	const TSharedPtr<const CSCity::FFacadeKitTables> Tables = CSCity::FindKitTables(*Used, this, [Self = TWeakObjectPtr<ACSCityBuildingActor>(this)]()
	{
		if (ACSCityBuildingActor* Waiting = Self.Get()) Waiting->WriteModules();
	});
	if (!Tables) return;
	CSCity::FFacadeBuilding Building;
	Building.Block = CSCity::HullBlock(Footprint(), GetActorLocation().Z, double(Height) * 100.0);
	// Its windows drawn from its actor name, the same in every session.
	const FString Identity = GetPathName(GetOuter());
	Building.Seed = uint32(FXxHash64::HashBuffer(*Identity, Identity.Len() * sizeof(TCHAR)).Hash);
	Building.Shape = MassShape;
	Building.Stack = MassStack;
	Building.Overhang = MassOverhang;
	Building.bLockMassing = MassStack != ECSCityMassStack::Auto;
	Building.CornerStyle = CornerStyle;
	// The door on the side facing the garage, where the garage is along it; else in the middle of the front.
	FVector Door;
	FVector Facing;
	if (GarageDoor(Door, Facing))
	{
		CSCity::FBlock& Block = Building.Block;
		const FVector2D Front = Block.Front.GetSafeNormal();
		// The sides' outward directions: the front, the building's +X, the back, its -X.
		const FVector2D Out[4] = { Front, FVector2D(Front.Y, -Front.X), -Front, FVector2D(-Front.Y, Front.X) };
		int32 Best = 0;
		for (int32 Side = 1; Side < 4; Side++) if (FVector2D::DotProduct(Out[Side], FVector2D(Facing)) > FVector2D::DotProduct(Out[Best], FVector2D(Facing))) Best = Side;
		if (Best % 2 == 1) Swap(Block.Width, Block.Depth);
		Block.Front = Out[Best];
		const FVector2D Along(Block.Front.Y, -Block.Front.X);
		Building.DoorAt = Block.Width > 0.0 ? FMath::Clamp((FVector2D(Door - Block.Base).Dot(Along) + 0.5 * Block.Width) / Block.Width, 0.0, 1.0) : 0.5;
	}
	if (!FacadePage)
	{
		// One key (CityEditGpu C7): the components follow the building while it is dragged, until the next write puts them at its base.
		CSCity::FFacadePageSetup Setup;
		Setup.Owner = this;
		Setup.Parent = Outline.Get();
		Setup.Name = TEXT("Facade");
		Setup.bFollowParent = true;
		Setup.OnComponents = [Self = TWeakObjectPtr<ACSCityBuildingActor>(this)](TConstArrayView<UCSGpuInstancedMeshComponent*> Components)
		{
			ACSCityBuildingActor* This = Self.Get();
			if (!This) return;
			This->Facade.Reset(Components.Num());
			for (UCSGpuInstancedMeshComponent* Component : Components) This->Facade.Add(Component);
		};
		FacadePage = CSCity::MakeFacadePage(MoveTemp(Setup));
	}
	const TSharedRef<const CSCity::FFacadeKitTables> Banks[] = { Tables.ToSharedRef() };
	CSCity::WriteFacade(*FacadePage, FIntPoint::ZeroValue, Building.Block.Base, MakeArrayView(Banks), MakeArrayView(&Building, 1));
	Writes++;
	// What the write reads of the field, stored on the GPU for the next change to be weighed against (CSCityBuildingPrint.h); a scan that
	// asked for it stored it already.
	if (!bScanned) StartPrintScan(/*bRecord*/ true);
}

void ACSCityBuildingActor::FieldChanged(const FBox2D& Box)
{
	if (!Outline || IsTemplate() || !GetWorld()) return;
	const TArray<FVector2D> Hull = Footprint();
	if (Hull.Num() < 3 || !FBox2D(Hull).Intersect(Box)) return;
	// A path or a terrace's side came or went under it: written again (or let go) there and then.
	const CSCity::ELotSite Where = CSCityBuildingActor_Site(*this);
	if (uint8(Where) != WrittenSite)
	{
		WriteModules();
		return;
	}
	// Not built where it stands: nothing the field's cells say changes that.
	if (Where == CSCity::ELotSite::None) return;
	// The field's cells it reads: written again once the GPU finds them changed since its last write (CityEditGpu, CSCityBuildingPrint.h).
	StartPrintScan(/*bRecord*/ false);
}

void ACSCityBuildingActor::NotifyNetwork() const
{
	// Its network builds again; with no network the streets make way themselves.
	ACSCityStreetActor::LayoutAfter(*this);
}

void ACSCityBuildingActor::OnConstruction(const FTransform& Transform)
{
	Super::OnConstruction(Transform);
	Rebuild();
}

void ACSCityBuildingActor::PostRegisterAllComponents()
{
	Super::PostRegisterAllComponents();
	// The modules are made at build time and never saved: a loaded or copied building writes them (none asked for yet).
	if (!IsTemplate() && GetWorld() && (!FacadePage || CSCity::FacadeKeyState(*FacadePage, FIntPoint::ZeroValue) == CSCity::EFacadeKeyState::None)) Rebuild();
}

void ACSCityBuildingActor::Destroyed()
{
	CSCity::ReleaseFacadePage(FacadePage);
	NotifyNetwork();
	Super::Destroyed();
}

#if WITH_EDITOR
void ACSCityBuildingActor::PostEditMove(bool bFinished)
{
	Super::PostEditMove(bFinished);
	Rebuild();
}

void ACSCityBuildingActor::PostEditUndo()
{
	Super::PostEditUndo();
	Rebuild();
}
#endif
