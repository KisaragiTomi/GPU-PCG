#include "CSCityBuildingActor.h"

#include "CSCityBuildingPrint.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityFacadeResidency.h"
#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityLayout.h"
#include "CSCityLotEditActor.h"
#include "CSCityManualLot.h"
#include "CSCityStreetActor.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSRoadNetworkActor.h"
#include "Hash/xxhash.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

namespace
{
// The convex hull of its outline's points (world cm, counter-clockwise from above).
CSCity::FPolygon CSCityBuildingActor_Hull(const ACSCityBuildingActor& Actor)
{
	TArray<FVector2D> Points;
	if (!Actor.Outline) return Points;
	for (int32 I = 0; I < Actor.Outline->GetNumberOfSplinePoints(); I++) Points.Add(FVector2D(Actor.Outline->GetLocationAtSplinePoint(I, ESplineCoordinateSpace::World)));
	return CSCity::ConvexHull(Points);
}

// Its box: the smallest round its hull, from its base up, widened about its middle to the least size across and deep of a building of its
// kit with its corners (CityEditGpu wave 12 W2, the user's ruling of 2026-12-10: no building laid out by hand under two bays and what its
// corners take either way; FacadeLeastSize). Not widened while its kit's tables wait for a load (it is written once they are in). bOutWidened:
// whether it was.
CSCity::FBlock CSCityBuildingActor_Box(const ACSCityBuildingActor& Actor, const CSCity::FPolygon& Hull, bool* bOutWidened = nullptr)
{
	CSCity::FBlock Block = CSCity::HullBlock(Hull, Actor.GetActorLocation().Z, double(Actor.Height) * 100.0);
	const UCSCityFacadeKit* Used = Actor.Kit ? Actor.Kit.Get() : UCSCityFacadeKit::Default();
	const TSharedPtr<const CSCity::FFacadeKitTables> Tables = Hull.Num() >= 3 && Used ? CSCity::FindKitTables(*Used) : nullptr;
	const double Least = Tables ? Tables->LeastSize(Actor.CornerStyle) : 0.0;
	const bool bWidened = Block.Width < Least || Block.Depth < Least;
	Block.Width = FMath::Max(Block.Width, Least);
	Block.Depth = FMath::Max(Block.Depth, Least);
	if (bOutWidened) *bOutWidened = bWidened;
	return Block;
}

// Its outline as drawn where its box was widened to its kit's least size (CityEditGpu wave 12 W2), else none: what the paths are kept off in
// its footprint's stead (the user's 2026-12-11, W2's third question: 「手放楼放大后压到小路时 让它压上去就行」, a path its widening reaches does
// not stop it). A terrace's side is still kept off its footprint (11-18: 「贴地的楼都不压小路不跨台地边」, the widening's no exception there).
CSCity::FPolygon CSCityBuildingActor_Drawn(const ACSCityBuildingActor& Actor)
{
	const CSCity::FPolygon Hull = CSCityBuildingActor_Hull(Actor);
	bool bWidened = false;
	CSCityBuildingActor_Box(Actor, Hull, &bWidened);
	return bWidened ? Hull : CSCity::FPolygon();
}

// Its building, as its write puts it together: its box (CSCityBuildingActor_Box), its windows drawn from its actor name (the same in every
// session), what is asked of its massing, and its door on the side facing its garage, where the garage is along it (else in the middle of the
// front). What a manual building taken in from it keeps (MakeManualLot), so that it looks as it did.
CSCity::FFacadeBuilding CSCityBuildingActor_Building(const ACSCityBuildingActor& Actor)
{
	CSCity::FFacadeBuilding Building;
	Building.Block = CSCityBuildingActor_Box(Actor, CSCityBuildingActor_Hull(Actor));
	const FString Identity = Actor.GetPathName(Actor.GetOuter());
	Building.Seed = uint32(FXxHash64::HashBuffer(*Identity, Identity.Len() * sizeof(TCHAR)).Hash);
	Building.Shape = Actor.MassShape;
	Building.Stack = Actor.MassStack;
	Building.Overhang = Actor.MassOverhang;
	Building.bLockMassing = Actor.MassStack != ECSCityMassStack::Auto;
	Building.CornerStyle = Actor.CornerStyle;
	FVector Door;
	FVector Facing;
	if (Actor.GarageDoor(Door, Facing))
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
	return Building;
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
	const CSCity::FPolygon Hull = CSCityBuildingActor_Hull(*this);
	bool bWidened = false;
	const CSCity::FBlock Block = CSCityBuildingActor_Box(*this, Hull, &bWidened);
	if (!bWidened) return Hull;
	// Widened: its box's corners, counter-clockwise from above (as a batch plot's rectangle).
	const FVector2D Front = Block.Front.GetSafeNormal();
	const FVector2D Along(Front.Y, -Front.X);
	const FVector2D Middle(Block.Base);
	const FVector2D W = Along * (Block.Width * 0.5);
	const FVector2D D = Front * (Block.Depth * 0.5);
	return { Middle - W - D, Middle + W - D, Middle + W + D, Middle - W + D };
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
	StartPrintScan(/*bEdit*/ true);
	NotifyNetwork();
}

void ACSCityBuildingActor::StartPrintScan(bool bEdit)
{
	const TArray<FVector2D> Hull = Footprint();
	const CSCity::FPolygon Drawn = CSCityBuildingActor_Drawn(*this);
	if (bEdit) Edits++;
	const uint32 Scan = ++Scans;
	// No footprint: on the ground, as the rule has it, and nothing to read the field over.
	if (Hull.Num() < 3)
	{
		Site = uint8(CSCity::ELotSite::Ground);
		SiteScan = Scan;
		if (bEdit) WriteModules();
		return;
	}
	if (!PrintTable) PrintTable = CSCity::MakeBuildingPrintTable();
	// Back: where it stands, if the scan says (with a change) and no later scan said already; a scan that says nothing read what the one
	// before it read, whether or not that one wrote. Then written if it was an edit's or found a change, the fingerprints the scan stored
	// being what the write reads (but for a change since, which scans again). A scan that an edit of its own has since followed writes
	// nothing: that edit's scan writes, whatever it finds.
	const uint32 Edit = Edits;
	CSCity::StartBuildingPrintScan(*PrintTable, GetWorld(), Hull, [Self = TWeakObjectPtr<ACSCityBuildingActor>(this), Edit, Scan, bEdit](const CSCity::FBuildingPrintResult& Result)
	{
		ACSCityBuildingActor* This = Self.Get();
		if (!This) return;
		if (Result.bSite && Scan > This->SiteScan)
		{
			This->Site = uint8(Result.Site);
			This->SiteScan = Scan;
		}
		if (This->Edits != Edit) return;
		if (bEdit || Result.bChanged) This->WriteModules();
	}, Drawn);
}

void ACSCityBuildingActor::WriteModules()
{
	if (!Outline || IsTemplate() || !GetWorld()) return;
	// Never over a path or across a terrace's side, as every building on the ground (CSCitySiteGpu.h; the GPU's verdict, CSCityBuildingPrint.h):
	// not built there. Widened to its kit's least size, the paths are kept off its outline as drawn (CSCityBuildingActor_Drawn). Where it
	// stands stays the user's: on a terrace too, at the actor's height.
	const bool bBuildable = CSCity::ELotSite(Site) != CSCity::ELotSite::None;
	Status = bBuildable ? FString() : FString(TEXT("Not built: over a path, or across a terrace's side"));
	if (!bBuildable && CSCityBuildingActor_Drawn(*this).Num() >= 3)
	{
		const CSCity::FBlock Box = CSCityBuildingActor_Box(*this, CSCityBuildingActor_Hull(*this));
		Status = FString::Printf(TEXT("Not built: its outline as drawn over a path, or its box (widened to %.1f x %.1f m, its kit's least) across a terrace's side"),
			Box.Width / 100.0, Box.Depth / 100.0);
	}
	UCSCityFacadeKit* Used = Kit ? Kit.Get() : UCSCityFacadeKit::Default();
	if (!Used || !bBuildable)
	{
		if (FacadePage) CSCity::RemoveFacadeKey(*FacadePage, FIntPoint::ZeroValue);
		return;
	}
	// CityEditGpu wave 11 U (CSCityFacade.h, "Residency"): its ticker started (an editor world's), and its page, while it has none, decided on:
	// unloaded past the radius from every view. Unloaded, nothing is written; its ticker writes it as a view comes near.
	if (!ResidencyTicker.IsValid())
	{
		ResidencyTicker = CSCity::AddFacadeResidencyTicker(GetWorld(), GetName(), [Self = TWeakObjectPtr<ACSCityBuildingActor>(this)]()
		{
			ACSCityBuildingActor* This = Self.Get();
			return This && This->TickResidency();
		});
	}
	if (!FacadePage && ResidencyTicker.IsValid()) bFacadeUnloaded |= CSCity::FacadeOneUnloaded(GetWorld(), FBox2D(Footprint()), /*bUnloaded*/ true);
	if (bFacadeUnloaded) return;
	// The kit's tables (CityEditGpu A5): while a mesh its attachments need is on its way, what it last wrote stays, and it writes once they
	// are in.
	const TSharedPtr<const CSCity::FFacadeKitTables> Tables = CSCity::FindKitTables(*Used, this, [Self = TWeakObjectPtr<ACSCityBuildingActor>(this)]()
	{
		if (ACSCityBuildingActor* Waiting = Self.Get()) Waiting->WriteModules();
	});
	if (!Tables) return;
	const CSCity::FFacadeBuilding Building = CSCityBuildingActor_Building(*this);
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
}

bool ACSCityBuildingActor::TickResidency()
{
	if (!Outline || IsTemplate() || !GetWorld()) return false;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FacadeResidency);
	const bool bUnload = CSCity::FacadeOneUnloaded(GetWorld(), FBox2D(Footprint()), bFacadeUnloaded);
	if (bUnload == bFacadeUnloaded) return true;
	bFacadeUnloaded = bUnload;
	// Unloaded: its components destroyed and its rows let go now, a write on its way landing on nothing. Back: written from where it stands and
	// the last scan's verdict, with no scan again and nothing told (it is no edit).
	if (bUnload) CSCity::ReleaseFacadePage(FacadePage);
	else WriteModules();
	return true;
}

bool ACSCityBuildingActor::MakeManualLot(FCSCityManualLot& Out) const
{
	const TArray<FVector2D> Hull = Footprint();
	if (Hull.Num() < 3) return false;
	const CSCity::FFacadeBuilding Building = CSCityBuildingActor_Building(*this);
	Out = FCSCityManualLot();
	Out.Origin = ECSCityManualLotOrigin::Placed;
	Out.Seed = Building.Seed;
	Out.Corners = Hull;
	// Widened: its outline as drawn, about its box's middle, what the paths are kept off (CSCityBuildingActor_Drawn).
	for (const FVector2D& Corner : CSCityBuildingActor_Drawn(*this)) Out.Drawn.Add(Corner - FVector2D(Building.Block.Base));
	Out.Setback = double(Setback) * 100.0;
	Out.Base = Building.Block.Base.Z;
	Out.Height = Building.Block.Height;
	Out.Centre = FVector2D(Building.Block.Base);
	Out.Front = Building.Block.Front;
	Out.Width = Building.Block.Width;
	Out.Depth = Building.Block.Depth;
	Out.DoorAt = Building.DoorAt;
	Out.Kit = Kit;
	Out.Shape = Building.Shape;
	Out.Stack = Building.Stack;
	Out.Overhang = Building.Overhang;
	Out.bLockMassing = Building.bLockMassing;
	Out.CornerStyle = Building.CornerStyle;
	Out.bHasGarage = bHasGarage;
	Out.GarageLocation = GetActorTransform().TransformPosition(GarageLocation);
	Out.GarageRoad = GarageRoad;
	Out.GarageReach = GarageReach;
	// The driveway's id as AddGarageRoads gave it, and the network that joined it.
	const FString Identity = GetPathName(GetOuter()) + TEXT(".Garage");
	Out.GarageId = FXxHash64::HashBuffer(*Identity, Identity.Len() * sizeof(TCHAR)).Hash;
	Out.GarageNetwork = ACSRoadNetworkActor::NetworkOf(this);
	return true;
}

void ACSCityBuildingActor::JoinGpuTable()
{
	ACSCityLotEditActor* Manager = ACSCityLotEditActor::Active(GetWorld(), /*bWarn*/ true);
	if (!Manager)
	{
		ACSCityLotEditActor::Warn(GetWorld(), FText::FromString(TEXT("No BP_CityLotEdit in the level: place one to take buildings into the GPU table.")));
		return;
	}
	Manager->TakeIn({ this });
}

void ACSCityBuildingActor::FieldChanged(const FBox2D& Box)
{
	if (!Outline || IsTemplate() || !GetWorld()) return;
	const TArray<FVector2D> Hull = Footprint();
	if (Hull.Num() < 3 || !FBox2D(Hull).Intersect(Box)) return;
	// What its write reads there, the field's cells and whether it can be built (a path or a terrace's side that came or went under it):
	// written again, or let go, once the GPU finds that changed since its last write (CSCityBuildingPrint.h).
	StartPrintScan(/*bEdit*/ false);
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
	// The modules are made at build time and never saved: a loaded or copied building writes them (none asked for yet; unloaded, they wait for
	// a view).
	if (!IsTemplate() && GetWorld() && !bFacadeUnloaded && (!FacadePage || CSCity::FacadeKeyState(*FacadePage, FIntPoint::ZeroValue) == CSCity::EFacadeKeyState::None)) Rebuild();
}

void ACSCityBuildingActor::Destroyed()
{
	// Its ticker gone with it; brought back by an undo, its page is decided on again.
	FTSTicker::RemoveTicker(ResidencyTicker);
	ResidencyTicker.Reset();
	bFacadeUnloaded = false;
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
