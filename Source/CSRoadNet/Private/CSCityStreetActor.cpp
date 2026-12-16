#include "CSCityStreetActor.h"

#include "CSCityAirLots.h"
#include "CSCityAirLotsGpu.h"
#include "CSCityBuildingActor.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityFacadeResidency.h"
#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityLayout.h"
#include "CSCityLotsLayoutGpu.h"
#include "CSCitySiteGpu.h"
#include "CSCityStreetLotsGpu.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSMeshWrite.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNet.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "HAL/IConsoleManager.h"
#include "Hash/xxhash.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#if WITH_EDITOR
#include "ScopedTransaction.h"
#endif

// What a layout of the street was started with, for when it is back (LandLots).
struct FCSCityStreetActor_Request
{
	// Started after every one before it; an edit of the street's (written whatever comes back).
	uint32 Serial = 0;
	bool bEdit = false;
	// Its one anchor (the street's centre line) and the settings it was laid out with; what stood in its way (the air blocks keep off that
	// too) and the strips of ground it keeps; whether its kit has a plinth and whether it follows a road.
	CSCity::FRoadLine Anchor;
	CSCity::FLotSettings Settings;
	TArray<CSCity::FPolygon> Reserved;
	TArray<CSCity::FPolygon> Strips;
	bool bPlinth = false;
	bool bFollowsRoad = false;
	// CityEditGpu wave 13 C13: the roads it was laid out among, its network's road map as the network last made it ready (PlotRoads; null:
	// none), which its air blocks keep off too.
	TSharedPtr<const CSCity::FLotsLayoutRoadMap> Roads;
};

// What the street was last laid out from and into.
struct FCSCityStreetActor_Layout
{
	// The plots of the latest layout back (sorted by id), and the ground it keeps: its strips as last laid out, and those plots.
	TArray<CSCity::FLot> Lots;
	TArray<CSCity::FPolygon> Reservations;
	// What stands on the plots and over the street: the plots' buildings and the air blocks to write; Plots' lines, and each building's
	// line (DescribeMassing adds to them).
	TArray<CSCity::FFacadeBuilding> PlotBuildings;
	TArray<CSCity::FFacadeBuilding> AirBuildings;
	TArray<FString> Lines;
	TArray<int32> BuildingLines;
	// On the GPU, what its writes read (CSCityStreetLotsGpu.h). The layouts started, the latest back and what it was started with; the
	// lanes found changed since the last write, and CSCityStreet_Edited for an edit of its own since.
	TSharedPtr<CSCity::FGpuDirtyTable> Table;
	uint32 Started = 0;
	uint32 Landed = 0;
	TSharedPtr<const FCSCityStreetActor_Request> Current;
	uint32 Pending = 0;
	// Whether the air blocks it has are those of its plots and inputs as they are (else a write lays them out again first); the runs started:
	// only the latest's lands.
	bool bAirCurrent = false;
	uint32 AirRun = 0;
	// A layout landing while the network waits for it (UpdateFromNetwork with bWait): the network reads its ground next, so it asks for no
	// build.
	bool bForNetwork = false;
	// Layouts started again in a row because their plots did not come back.
	int32 Retries = 0;
	// CityEditGpu wave 13 C13. Tests: the road map's serial when the latest layout started (0: no map), the lanes the latest back found changed.
	uint64 StartedMapSerial = 0;
	uint32 LandedMask = 0;
};

namespace
{
// Pending's mark of an edit of the street's own: written whatever its layout finds.
constexpr uint32 CSCityStreet_Edited = 1u << 31;

// CityEditGpu wave 13 S (CityEditGpu_Plan.md 6.11): whether the streets read the field's building maps (CSCityStreetLotsGpu.h, Maps).
TAutoConsoleVariable<int32> CVarCSCityStreetBuildingMaps(
	TEXT("CSCity.StreetBuildingMaps"),
	1,
	TEXT("1 (the default): a city street's plot built on takes the storeys painted under it on the field's storeys map (the batch plots' rule: the ")
	TEXT("count painted most, the smaller of two as often; not held to Min/MaxStoreys nor scaled by the spline), and stands open where any cell ")
	TEXT("under it is painted no-build; a plot's Overrides come first. Density 1..100 %, size and facing are not read: the street's plots stay ")
	TEXT("where its own settings lay them. 0: the streets as before, bit for bit. A street takes it at its next layout (an edit, a stroke over it, ")
	TEXT("its network's next build)."),
	ECVF_Default);

uint64 CSCityStreet_Hash(const FString& Text)
{
	return FXxHash64::HashBuffer(*Text, Text.Len() * sizeof(TCHAR)).Hash;
}

uint64 CSCityStreet_Mix(uint64 A, uint64 B)
{
	const uint64 Values[] = { A, B };
	return FXxHash64::HashBuffer(Values, sizeof(Values)).Hash;
}

// [0, 1) from a hash.
double CSCityStreet_Unit(uint64 Hash)
{
	return double(Hash >> 11) * (1.0 / 9007199254740992.0);
}

// A spline's points about 2 m apart, world space, from From to To along it (cm).
TArray<FVector> CSCityStreet_Sample(const USplineComponent& Spline, double From, double To)
{
	TArray<FVector> Points;
	if (To - From < 1.0) return Points;
	const int32 Steps = FMath::Clamp(FMath::CeilToInt32((To - From) / 200.0), 1, 4096);
	for (int32 S = 0; S <= Steps; S++) Points.Add(Spline.GetLocationAtDistanceAlongSpline(FMath::Lerp(From, To, double(S) / Steps), ESplineCoordinateSpace::World));
	return Points;
}

const TCHAR* CSCityStreet_ShapeName(ECSCityMassShape Shape)
{
	switch (Shape)
	{
	case ECSCityMassShape::L: return TEXT("L");
	case ECSCityMassShape::U: return TEXT("U");
	case ECSCityMassShape::T: return TEXT("T");
	case ECSCityMassShape::Courtyard: return TEXT("courtyard");
	default: return TEXT("box");
	}
}

const TCHAR* CSCityStreet_StackName(ECSCityMassStack Stack)
{
	switch (Stack)
	{
	case ECSCityMassStack::Setback: return TEXT(", setback");
	case ECSCityMassStack::PodiumTower: return TEXT(", tower on a podium");
	case ECSCityMassStack::Overhang: return TEXT(", overhang on columns");
	default: return TEXT("");
	}
}

// The box of the ground a street keeps (its strips and plots as last laid out; world XY, cm): what its residency weighs (CityEditGpu wave
// 11 U). Invalid before its first layout.
FBox2D CSCityStreet_KeptBox(const ACSCityStreetActor& Street)
{
	FBox2D Box(ForceInit);
	for (const TArray<FVector2D>& Piece : Street.Reservations()) for (const FVector2D& Point : Piece) Box += Point;
	return Box;
}
}

UCSCityStreetSplineComponent::UCSCityStreetSplineComponent(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	// A straight 60 m street to start from.
	ClearSplinePoints(false);
	AddSplinePoint(FVector(-3000.0, 0.0, 0.0), ESplineCoordinateSpace::Local, false);
	AddSplinePoint(FVector(3000.0, 0.0, 0.0), ESplineCoordinateSpace::Local, false);
	UpdateSpline();
}

void UCSCityStreetSplineComponent::UpdateSpline()
{
	Super::UpdateSpline();
	if (IsTemplate()) return;
	if (ACSCityStreetActor* Owner = Cast<ACSCityStreetActor>(GetOwner())) Owner->Rebuild();
}

ACSCityStreetActor::ACSCityStreetActor()
{
	PrimaryActorTick.bCanEverTick = false;
	Street = CreateDefaultSubobject<UCSCityStreetSplineComponent>(TEXT("Street"));
	RootComponent = Street;
}

ACSCityStreetActor::~ACSCityStreetActor() = default;

ACSCityStreetActor::ACSCityStreetActor(FVTableHelper& Helper)
	: Super(Helper)
{
}

ACSRoadSplineActor* ACSCityStreetActor::FollowedRoad() const
{
	ACSRoadSplineActor* Road = bFollowRoad ? Cast<ACSRoadSplineActor>(GetAttachParentActor()) : nullptr;
	return Road && Road->Spline && Road->Spline->GetNumberOfSplinePoints() >= 2 ? Road : nullptr;
}

TArray<FVector> ACSCityStreetActor::CentreLine() const
{
	if (const ACSRoadSplineActor* Road = FollowedRoad())
	{
		const double Length = Road->Spline->GetSplineLength();
		const double From = FMath::Clamp(double(FollowFrom) * 100.0, 0.0, Length);
		const double To = FollowTo > 0.0f ? FMath::Clamp(double(FollowTo) * 100.0, From, Length) : Length;
		return CSCityStreet_Sample(*Road->Spline, From, To);
	}
	return Street && Street->GetNumberOfSplinePoints() >= 2 ? CSCityStreet_Sample(*Street, 0.0, Street->GetSplineLength()) : TArray<FVector>();
}

const TArray<TArray<FVector2D>>& ACSCityStreetActor::Reservations() const
{
	static const TArray<TArray<FVector2D>> None;
	return Layout ? Layout->Reservations : None;
}

TArray<TArray<FVector2D>> ACSCityStreetActor::PlotCorners() const
{
	TArray<TArray<FVector2D>> Out;
	if (Layout) for (const CSCity::FLot& Lot : Layout->Lots) Out.Add(Lot.Corners);
	return Out;
}

int32 ACSCityStreetActor::LayoutsStartedForTest() const
{
	return Layout ? int32(Layout->Started) : 0;
}

uint64 ACSCityStreetActor::LayoutMapSerialForTest() const
{
	return Layout ? Layout->StartedMapSerial : 0u;
}

uint32 ACSCityStreetActor::LayoutMaskForTest() const
{
	return Layout ? Layout->LandedMask : 0u;
}

TArray<TArray<FVector2D>> ACSCityStreetActor::AirBlockCornersForTest() const
{
	TArray<TArray<FVector2D>> Out;
	if (!Layout) return Out;
	// A block's box as the GPU laid it out (CSCityAirLots.usf): Base its footprint's middle, Front towards the road's middle, Width across it.
	for (const CSCity::FFacadeBuilding& Air : Layout->AirBuildings)
	{
		const CSCity::FBlock& Block = Air.Block;
		const FVector2D Middle(Block.Base);
		const FVector2D Front = Block.Front.GetSafeNormal() * (Block.Depth * 0.5);
		const FVector2D Along = FVector2D(Block.Front.Y, -Block.Front.X).GetSafeNormal() * (Block.Width * 0.5);
		Out.Add({ Middle - Along - Front, Middle + Along - Front, Middle + Along + Front, Middle - Along + Front });
	}
	return Out;
}

void ACSCityStreetActor::Rebuild()
{
	if (!Street || IsTemplate() || !GetWorld()) return;
	// The layout after it follows once this one is back (LandLots). The roads are its network's road map's as it stands (none with no network).
	Relayout(/*bEdit*/ true);
}

void ACSCityStreetActor::LayoutAfter(const AActor& Changed, const ACSCityStreetActor* After)
{
	if (ACSRoadNetworkActor* Network = ACSRoadNetworkActor::NetworkOf(&Changed)) Network->RequestRebuild();
	// With no network the streets make way themselves: those after a street (by name), all of them after anything else.
	else RelayoutStreets(Changed.GetLevel(), After);
}

bool ACSCityStreetActor::UpdateFromNetwork(bool bWait)
{
	if (!Layout) Layout = MakeUnique<FCSCityStreetActor_Layout>();
	if (!bWait) return Relayout(/*bEdit*/ false);
	// The network reads its ground next: the layout and its air blocks back before that, and no build asked for by them.
	const int32 WritesBefore = Writes;
	Layout->bForNetwork = true;
	Relayout(/*bEdit*/ false);
	CSMeshWrite::LandMeshWrites();
	if (Layout) Layout->bForNetwork = false;
	return Writes != WritesBefore;
}

void ACSCityStreetActor::RelayoutStreets(const ULevel* Level, const ACSCityStreetActor* After)
{
	UWorld* World = Level ? Level->GetWorld() : nullptr;
	if (!World) return;
	// A street gives way to the plots of those before it (by name): only those after After change.
	const FString From = After ? After->GetPathName() : FString();
	TArray<ACSCityStreetActor*> Streets;
	for (ACSCityStreetActor* Street : TActorRange<ACSCityStreetActor>(World)) if (Street != After && Street->GetLevel() == Level && (!After || Street->GetPathName() > From)) Streets.Add(Street);
	Streets.Sort([](const ACSCityStreetActor& A, const ACSCityStreetActor& B) { return A.GetPathName() < B.GetPathName(); });
	for (ACSCityStreetActor* Street : Streets) Street->Relayout(/*bEdit*/ false);
}

bool ACSCityStreetActor::Relayout(bool bEdit)
{
	if (!Street || IsTemplate() || !GetWorld()) return false;
	if (!Layout) Layout = MakeUnique<FCSCityStreetActor_Layout>();
	FCSCityStreetActor_Layout& State = *Layout;
	UCSCityFacadeKit* Used = Kit ? Kit.Get() : UCSCityFacadeKit::Default();
	const ACSRoadSplineActor* Road = FollowedRoad();
	const FString Identity = GetPathName(GetOuter());
	const TSharedRef<FCSCityStreetActor_Request> Request = MakeShared<FCSCityStreetActor_Request>();
	Request->bEdit = bEdit;
	// CityEditGpu wave 13 C13: its network's roads, as the network last made them ready from its road map (none before its first build, or with
	// no network), read on the GPU by the layout and the air blocks alike.
	const ACSRoadNetworkActor* Network = ACSRoadNetworkActor::NetworkOf(this);
	Request->Roads = Network ? Network->PlotRoads() : nullptr;

	// The street: its centre line, its half width and its own road (a plot never makes way for that).
	CSCity::FRoadLine& Anchor = Request->Anchor;
	Anchor.Id = CSCityStreet_Hash(Identity);
	Anchor.Points = CentreLine();
	Anchor.Setback = double(Setback) * 100.0;
	Anchor.Sides = Sides == ECSCityStreetSides::Right ? 1 : Sides == ECSCityStreetSides::Left ? 2 : 3;
	double HalfWidth = double(StreetWidth) * 50.0;
	if (Road)
	{
		const USplineComponent* RoadSpline = Road->Spline;
		// As the network names the spline it builds (its roads' group).
		Anchor.Group = CSCityStreet_Hash(RoadSpline->GetPathName(Road->GetOuter()));
		const double Width = ACSRoadNetworkActor::RoadWidth(Network, Road->Spline->Prefab);
		HalfWidth = Width * 0.5;
		const double Length = RoadSpline->GetSplineLength() * 0.01;
		Status = FString::Printf(TEXT("Follows %s (%s, %.1f m wide) from %.0f to %.0f m"), *Road->GetActorNameOrLabel(), *Road->Spline->Prefab, Width * 0.01, FMath::Min(double(FollowFrom), Length),
			FollowTo > 0.0f ? FMath::Clamp(double(FollowTo), double(FollowFrom), Length) : Length);
		if (Width <= 0.0) Status += TEXT(" (no width known for its prefab: lined from its centre)");
	}
	else
	{
		Status = FString::Printf(TEXT("Own spline, %.0f m"), Street->GetSplineLength() * 0.01);
		if (bFollowRoad && GetAttachParentActor()) Status += TEXT(" (hung under no road to follow)");
	}
	Anchor.HalfWidth = HalfWidth;

	// The kits its plots and air blocks are written with: its kit's tables, then a style kit's each (A5; while one waits for a load, none,
	// and it is laid out again once they are in).
	TArray<const UCSCityFacadeKit*> Styles;
	for (const TObjectPtr<UCSCityFacadeKit>& Style : StyleKits) Styles.Add(Style.Get());
	TArray<TSharedRef<const CSCity::FFacadeKitTables>> Banks;
	const bool bBanks = !Used || CSCity::FindKitBanks(*Used, Styles, Banks, this, [Self = TWeakObjectPtr<ACSCityStreetActor>(this)]()
	{
		if (ACSCityStreetActor* Waiting = Self.Get()) Waiting->Relayout(/*bEdit*/ true);
	});
	// No building of it under two bays and what its corners take across or deep (CityEditGpu wave 12 W2, the user's ruling of 2026-12-10):
	// the least size of a building of any of those kits with its own corners (FacadeLeastSize; a plot asked for, or painted by the field with,
	// a corner style that takes more is left to CSCityFacade.usf's MassLeastGrid, which may make its corners fall back). Its plots' frontage no
	// less than that and a Gap, their least depth no less than it, and a plot that comes out narrower or shallower left out
	// (FLotSettings::MinSize; the layout splits a side into no more slots than such plots fit, CSCityLotsLayoutGpu.cpp's split); its air blocks
	// as many bays. The frontage and depth drawn a centimetre over it, so that no plot of them is left out for a float's rounding on the GPU.
	double Least = 0.0;
	for (const TSharedRef<const CSCity::FFacadeKitTables>& Bank : Banks) Least = FMath::Max(Least, Bank->LeastSize(ECSCityCornerStyle::Auto));
	const double Drawn = Least > 0.0 ? Least + 1.0 : 0.0;

	CSCity::FLotSettings& Settings = Request->Settings;
	Settings.Frontage = double(Frontage) * 100.0;
	Settings.Gap = FMath::Min(double(Gap), double(Frontage) * 0.5) * 100.0;
	if (Settings.Frontage > Settings.Gap) Settings.Frontage = FMath::Max(Settings.Frontage, Settings.Gap + Drawn);
	Settings.Setback = double(Setback) * 100.0;
	Settings.MinDepth = FMath::Max(double(MinDepth) * 100.0, Drawn);
	Settings.MaxDepth = FMath::Max(double(FMath::Max(MinDepth, MaxDepth)) * 100.0, Settings.MinDepth);
	Settings.MinSize = Least;
	Settings.bFill = true;
	Settings.FillDepth = Settings.MaxDepth;
	Settings.Seed = Seed;

	// What stands in the way: the network's roads, the special buildings' plots and those of the streets before it.
	TArray<CSCity::FPolygon>& Reserved = Request->Reserved;
	UWorld* World = GetWorld();
	for (ACSCityBuildingActor* Building : TActorRange<ACSCityBuildingActor>(World))
	{
		if (Building->GetLevel() != GetLevel()) continue;
		CSCity::FPolygon Plot = Building->Reservation();
		if (Plot.Num() >= 3) Reserved.Add(MoveTemp(Plot));
	}
	// CityLotEdit: and the field's manual buildings (CSCityManualLot.h).
	if (const ACSCityFieldActor* Field = ACSCityFieldActor::Find(World)) Field->ManualReservations(Reserved);
	const FString Mine = GetPathName();
	for (ACSCityStreetActor* Other : TActorRange<ACSCityStreetActor>(World))
	{
		if (Other == this || Other->GetLevel() != GetLevel() || !(Other->GetPathName() < Mine)) continue;
		for (CSCity::FPolygon& Plot : Other->PlotCorners()) if (Plot.Num() >= 3) Reserved.Add(MoveTemp(Plot));
	}

	// The ground it keeps: its strip on each side it builds on, in pieces about 8 m along, from the street's edge back as
	// deep as a plot may be and a Gap; and its plots, which a curve may carry past the strip (those of the latest layout back until this
	// one is).
	const double Near = HalfWidth;
	const double Far = HalfWidth + Settings.Setback + Settings.MaxDepth + Settings.Gap;
	const int32 Every = 4;
	for (int32 I = 0; I + 1 < Anchor.Points.Num(); I += Every)
	{
		const FVector2D A(Anchor.Points[I]);
		const FVector2D B(Anchor.Points[FMath::Min(I + Every, Anchor.Points.Num() - 1)]);
		const FVector2D Tangent = (B - A).GetSafeNormal();
		if (Tangent.IsNearlyZero()) continue;
		const FVector2D Right(-Tangent.Y, Tangent.X);
		for (const double Side : { 1.0, -1.0 })
		{
			if ((Anchor.Sides & (Side > 0.0 ? 1 : 2)) == 0) continue;
			const FVector2D N = Right * Side;
			CSCity::FPolygon Piece = CSCity::ConvexHull({ A + N * Near, B + N * Near, B + N * Far, A + N * Far });
			if (Piece.Num() >= 3) Request->Strips.Add(MoveTemp(Piece));
		}
	}
	State.Reservations = Request->Strips;
	for (const CSCity::FLot& Lot : State.Lots) if (Lot.Corners.Num() >= 3) State.Reservations.Add(Lot.Corners);
	Request->bPlinth = Used && Used->Plinth.Mesh;
	Request->bFollowsRoad = Road != nullptr;
	Request->Serial = ++State.Started;

	if (Anchor.Points.Num() < 2 || Settings.Frontage <= Settings.Gap)
	{
		// Nothing to lay out along: no plot, nothing over the street, what was written let go; whatever is on its way is of before.
		const bool bHad = State.Lots.Num() > 0;
		State.Landed = Request->Serial;
		State.Current = Request;
		State.Lots.Reset();
		State.Reservations = Request->Strips;
		State.PlotBuildings.Reset();
		State.AirBuildings.Reset();
		State.bAirCurrent = false;
		State.Lines.Reset();
		State.BuildingLines.Reset();
		NumBuildings = 0;
		NumAirBlocks = 0;
		Plots.Reset();
		if (State.Table) State.Table->Reset();
		State.Pending |= CSCityStreet_Edited;
		WriteModules();
		if (bHad && !State.bForNetwork) LayoutAfter(*this, this);
		return false;
	}

	// On the GPU (CSCityStreetLotsGpu.h): laid out as LayoutLots lays out, framed at the anchor's first point (to a whole 64 m page, as a
	// run of its own is), its Place the network's on the street's own heights (seated where it stands once back: PutPlots); every plot
	// built on (the street draws its open ones itself, Overrides first).
	const FVector2D Origin(FMath::RoundToDouble(Anchor.Points[0].X / 6400.0) * 6400.0, FMath::RoundToDouble(Anchor.Points[0].Y / 6400.0) * 6400.0);
	CSCity::FLotsLayoutPlace Place;
	Place.bPlinth = Request->bPlinth;
	CSCity::FStreetLotsRequest Scan;
	// CityEditGpu wave 13 C13: its roads read from its network's road map on the GPU (none: no road), no road line packed.
	Scan.Layout = CSCity::PackLotsLayout({ Anchor }, {}, Reserved, Settings, 0.0, Place, Origin, 0.0, 0.0, nullptr, Request->Roads);
	Scan.AnchorId = Anchor.Id;
	// Sited among the paths within reach of any plot it may lay out (a curve may carry one past its strips by a frontage).
	FBox2D Reach(ForceInit);
	for (const FVector& Point : Anchor.Points) Reach += FVector2D(Point);
	Scan.Site = CSCity::GatherSiteInputs(World, Origin, Reach.ExpandBy(HalfWidth + Settings.Setback + Settings.MaxDepth + Settings.Gap + Settings.Frontage));
	const ACSCityFieldActor* Field = ACSCityFieldActor::Find(World);
	Scan.Field = Field ? Field->GpuField() : nullptr;
	// CityEditGpu wave 13 S: the building maps' copy, whose storeys and no-build the scan gives each plot built on (its maps lane); the CPU never
	// reads them. None with CSCity.StreetBuildingMaps 0, or none painted: every plot as before.
	if (Field && CVarCSCityStreetBuildingMaps.GetValueOnGameThread() != 0) Scan.Maps = Field->GpuBuildingMaps();
	// The inputs lane, what its writes read that the plots do not show: the kits' tables (A5's hash of each, or that they are still loading:
	// it is laid out again once they are in) and where it is written from.
	if (!bBanks) Scan.Inputs.Add(FUintVector4(0u, 0u, 0u, 1u));
	for (int32 Bank = 0; Bank < Banks.Num(); Bank++) Scan.Inputs.Add(FUintVector4(uint32(Banks[Bank]->Hash), uint32(Banks[Bank]->Hash >> 32), uint32(Bank), 2u));
	const FVector Written = GetActorLocation();
	for (int32 Axis = 0; Axis < 3; Axis++)
	{
		const double Value = Written[Axis];
		uint64 Bits = 0;
		FMemory::Memcpy(&Bits, &Value, sizeof(Bits));
		Scan.Inputs.Add(FUintVector4(uint32(Bits), uint32(Bits >> 32), uint32(Axis), 3u));
	}
	// With air blocks, what they read that its plots do not show: the plots in their way (the layout's rows of them), the field's cells over
	// the street between its building lines and a little behind (their votes), every 4 points along it, and (CityEditGpu wave 13 C13) the
	// roads near each of those bands as the road map has them, hashed on the GPU, the street's own road (as its air blocks' run has it: its
	// anchor's group, else its id) left out.
	if (AirBlocks.bEnabled && Used)
	{
		const double StoreyHeight = FMath::Max(double(Used->StoreyHeight), 100.0);
		const CSCity::FAirLotSettings Air = CSCity::AirLotSettings(AirBlocks, Settings.Setback, StoreyHeight, Settings.MinSize);
		Scan.Inputs.Add(FUintVector4(1u, 0u, 0u, 4u));
		Scan.Inputs.Append(Scan.Layout->Reserved);
		Scan.AirRoads = Request->Roads;
		Scan.AirGroup = Anchor.Group != 0 ? Anchor.Group : Anchor.Id;
		Scan.AirMargin = Air.JunctionMargin;
		const double Out = HalfWidth + Settings.Setback + Air.Embed;
		for (int32 I = 0; I + 1 < Anchor.Points.Num(); I += Every)
		{
			FBox2D Band(ForceInit);
			Band += FVector2D(Anchor.Points[I]);
			Band += FVector2D(Anchor.Points[FMath::Min(I + Every, Anchor.Points.Num() - 1)]);
			Band = Band.ExpandBy(Out);
			Scan.Bands.Add(FVector4f(float(Band.Min.X - Origin.X), float(Band.Min.Y - Origin.Y), float(Band.Max.X - Origin.X), float(Band.Max.Y - Origin.Y)));
		}
	}
	if (Scan.Inputs.Num() > CSCity::StreetMaxInputs || Scan.Bands.Num() > CSCity::StreetMaxBands)
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %d inputs and %d bands to fingerprint, only the first %d and %d looked at"), *GetName(), Scan.Inputs.Num(), Scan.Bands.Num(), CSCity::StreetMaxInputs,
			CSCity::StreetMaxBands);
	}
	if (!State.Table) State.Table = CSCity::MakeStreetLotsTable();
	const CSRoad::FRoadMapGpu* Map = Network ? Network->GetRoadMap() : nullptr;
	State.StartedMapSerial = Map ? Map->GetSerial() : 0u;
	CSCity::StartStreetLotsScan(*State.Table, MoveTemp(Scan), [Self = TWeakObjectPtr<ACSCityStreetActor>(this), Request](CSCity::FStreetLotsResult&& Result)
	{
		ACSCityStreetActor* This = Self.Get();
		if (This && This->Layout) This->LandLots(Request, MoveTemp(Result));
	});
	return true;
}

void ACSCityStreetActor::LandLots(const TSharedRef<const FCSCityStreetActor_Request>& Request, CSCity::FStreetLotsResult&& Result)
{
	FCSCityStreetActor_Layout& State = *Layout;
	State.Pending |= Result.Mask | (Request->bEdit ? CSCityStreet_Edited : 0u);
	State.LandedMask = Result.Mask;
	// One that lands after a later one (or after there was nothing to lay out) only adds what it found to what is to be written.
	if (Request->Serial <= State.Landed)
	{
		WritePending();
		return;
	}
	// Its plots did not come back: laid out again (twice in a row at most), the plots as they were meanwhile.
	if (!Result.bPlotsRead)
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: a layout's plots did not come back from the GPU%s"), *GetName(), State.Retries < 2 ? TEXT(", laid out again") : TEXT(""));
		if (State.Retries++ < 2) Relayout(/*bEdit*/ true);
		return;
	}
	State.Retries = 0;
	State.Landed = Request->Serial;
	State.Current = Request;
	// Its plots changed (or it was edited): taken in, and what comes after it follows them.
	if (Request->bEdit || (Result.Mask & CSCity::StreetLanePlots) != 0)
	{
		const uint32 Dropped = Result.Stats.Dropped();
		if (Dropped > 0) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %u plots left out at a limit of the GPU's layout (CSCityLotsLayoutGpu.h)"), *GetName(), Dropped);
		PutPlots(*Request, MoveTemp(Result.Plots));
		if (!State.bForNetwork) LayoutAfter(*this, this);
	}
	// Only the building maps' verdicts changed (CityEditGpu wave 13 S): the plots taken in again for their storeys and which of them stand
	// open, nothing after it told: the plots and the ground it keeps are as they were (an open plot still keeps its ground).
	else if ((Result.Mask & CSCity::StreetLaneMaps) != 0) PutPlots(*Request, MoveTemp(Result.Plots));
	WritePending();
}

void ACSCityStreetActor::PutPlots(const FCSCityStreetActor_Request& Request, TArray<CSCity::FStreetPlot>&& Landed)
{
	FCSCityStreetActor_Layout& State = *Layout;
	UWorld* World = GetWorld();
	UCSCityFacadeKit* Used = Kit ? Kit.Get() : UCSCityFacadeKit::Default();
	const ACSRoadSplineActor* Road = FollowedRoad();

	// Each building stands level. Wholly on a terrace, on its top as the GPU sited it (CSCitySiteGpu.h): with a plinth seated there, else
	// half a metre into it, its front taken to be there too. Else with a plinth, its base at the top of what is along its front: the road it
	// follows, else the ground (or, with none under it, the street); without one, half a metre into the ground at its lowest, so that nothing
	// shows under it, or with no ground found at the street's height (the layout put it half a metre under that: put back).
	FCollisionQueryParams Query(SCENE_QUERY_STAT(CSCityStreetGround), false, this);
	if (Road) Query.AddIgnoredActor(Road);
	State.Lots.Reset(Landed.Num());
	// Which plot is which, alongside: its side and slot as the layout gave them (CSCityStreetLotsGpu.h), what Overrides are by; and the
	// building maps' verdict on it (FStreetPlot: the storeys painted under it, whether it is painted no-build).
	TArray<TPair<ECSCityStreetSide, int32>> Keys;
	Keys.Reserve(Landed.Num());
	TArray<TPair<int32, bool>> Painted;
	Painted.Reserve(Landed.Num());
	for (CSCity::FStreetPlot& One : Landed)
	{
		CSCity::FLot& Lot = One.Lot;
		Keys.Emplace(One.bRight ? ECSCityStreetSide::Right : ECSCityStreetSide::Left, One.Slot);
		Painted.Emplace(One.PaintedStoreys, One.bNoBuild);
		if (One.Site == CSCity::ELotSite::Terrace)
		{
			const double Top = One.Top;
			Lot.FrontHeightStart = Top;
			Lot.FrontHeightEnd = Top;
			if (Request.bPlinth) CSCity::SeatLot(Lot, Top, [Top](const FVector2D&) { return Top; });
			else Lot.Base = Top - 50.0;
			State.Lots.Add(MoveTemp(Lot));
			continue;
		}
		const double NearBase = Request.bPlinth ? Lot.Base : Lot.Base + 50.0;
		auto Trace = [&](const FVector2D& Point, double& OutHeight)
		{
			FHitResult Hit;
			if (!bOnGround || !World->LineTraceSingleByChannel(Hit, FVector(Point, NearBase + 5000.0), FVector(Point, NearBase - 10000.0), ECC_WorldStatic, Query)) return false;
			OutHeight = Hit.ImpactPoint.Z;
			return true;
		};
		if (!Request.bPlinth)
		{
			double Lowest = TNumericLimits<double>::Max();
			TArray<FVector2D> Probes = Lot.Corners;
			Probes.Add(Lot.Centre);
			for (const FVector2D& Probe : Probes)
			{
				double Height = 0.0;
				if (Trace(Probe, Height)) Lowest = FMath::Min(Lowest, Height);
			}
			Lot.Base = Lowest < TNumericLimits<double>::Max() ? Lowest - 50.0 : NearBase;
		}
		else
		{
			auto Ground = [&](const FVector2D& Point)
			{
				double Height = 0.0;
				return Trace(Point, Height) ? Height : CSCity::LotRoadHeight(Lot, Point);
			};
			const FVector2D Front = Lot.Front.GetSafeNormal();
			const FVector2D HalfX = FVector2D(Front.Y, -Front.X) * (Lot.Width * 0.5);
			const FVector2D FrontMiddle = Lot.Centre + Front * (Lot.Depth * 0.5);
			const double Top = Request.bFollowsRoad ? FMath::Max(Lot.FrontHeightStart, Lot.FrontHeightEnd) : FMath::Max(Ground(FrontMiddle - HalfX), Ground(FrontMiddle + HalfX));
			CSCity::SeatLot(Lot, Top, Ground);
		}
		State.Lots.Add(MoveTemp(Lot));
	}

	// What stands on each: its storeys (drawn log-normal between the median and the tenth from the top, scaled by the
	// own spline's points), its massing, and whether it stands at all; a plot's Overrides before any of it is drawn, and the building maps'
	// verdict before the draws (CityEditGpu wave 13 S; set by hand > the field > the seed, the house session's ruling of 2026-11-22).
	const double StoreyHeight = Used ? FMath::Max(double(Used->StoreyHeight), 100.0) : 400.0;
	const double Median = FMath::Max(double(MedianStoreys), 1.0);
	const double Spread = FMath::Loge(FMath::Max(double(P90Storeys) / Median, 1.0)) / 1.2815516;
	const uint64 Salt = CSCityStreet_Mix(uint64(uint32(Seed)), 0x57EE7ull);
	TArray<CSCity::FFacadeBuilding>& Buildings = State.PlotBuildings;
	Buildings.Reset();
	State.Lines.Reset();
	// Each building's line in Plots, for what the GPU draws of it (DescribeMassing).
	State.BuildingLines.Reset();
	for (int32 Index = 0; Index < State.Lots.Num(); Index++)
	{
		CSCity::FLot& Lot = State.Lots[Index];
		const TPair<ECSCityStreetSide, int32>* Key = Keys[Index].Value != INDEX_NONE ? &Keys[Index] : nullptr;
		const FCSCityStreetLot* Override = Key ? Overrides.FindByPredicate([Key](const FCSCityStreetLot& One) { return One.Side == Key->Key && One.Slot == Key->Value; }) : nullptr;
		const FString Name = Key ? FString::Printf(TEXT("%s%d"), Key->Key == ECSCityStreetSide::Right ? TEXT("R") : TEXT("L"), Key->Value) : TEXT("?");
		const uint64 Draw = CSCityStreet_Mix(Lot.Id, Salt);
		// Open as its row of Overrides says; with none, where a cell under it is painted no-build (told so in its line), else as Vacancy draws.
		const bool bNoBuild = !Override && Painted[Index].Value;
		const bool bOpen = Override ? Override->bEmpty : bNoBuild || CSCityStreet_Unit(CSCityStreet_Mix(Draw, 1)) < double(Vacancy);
		if (bOpen || !Used)
		{
			State.Lines.Add(FString::Printf(TEXT("%s: open%s, %.1f x %.1f m"), *Name, bNoBuild ? TEXT(" (no-build)") : TEXT(""), Lot.Width * 0.01, Lot.Depth * 0.01));
			continue;
		}
		// Its Overrides' storeys; else those painted under it, as the batch plots take them (CSCityLotsStoreys.ush), not held to Min/MaxStoreys
		// (as the batch plots' painted heights, the user's 2026-12-09) nor scaled by the spline (a count painted is a count); else drawn.
		const bool bSetStoreys = Override && Override->Storeys > 0;
		const bool bPaintedStoreys = !bSetStoreys && Painted[Index].Key > 0;
		int32 Storeys = bSetStoreys ? Override->Storeys : Painted[Index].Key;
		if (Storeys == 0)
		{
			// Box-Muller: a standard normal from two draws.
			const double U1 = FMath::Max(CSCityStreet_Unit(CSCityStreet_Mix(Draw, 2)), 1e-12);
			const double U2 = CSCityStreet_Unit(CSCityStreet_Mix(Draw, 3));
			const double Z = FMath::Sqrt(-2.0 * FMath::Loge(U1)) * FMath::Cos(2.0 * UE_DOUBLE_PI * U2);
			double Scale = 1.0;
			if (!Road && Street) Scale = FMath::Max(double(Street->GetScaleAtSplineInputKey(Street->FindInputKeyClosestToWorldLocation(FVector(Lot.Centre, Lot.Base))).Z), 0.0);
			Storeys = FMath::Clamp(FMath::RoundToInt32(Median * FMath::Exp(Z * Spread) * Scale), MinStoreys, FMath::Max(MinStoreys, MaxStoreys));
		}
		Lot.Height = Storeys * StoreyHeight;
		CSCity::FFacadeBuilding Building = CSCity::LotBuilding(Lot);
		Building.Seed = uint32(Draw ^ (Draw >> 32));
		Building.DoorAt = FMath::Lerp(0.2, 0.8, CSCityStreet_Unit(CSCityStreet_Mix(Draw, 4)));
		Building.Shape = Override ? Override->MassShape : ECSCityMassShape::Auto;
		Building.Stack = Override ? Override->MassStack : ECSCityMassStack::Auto;
		Building.Overhang = Override ? Override->MassOverhang : ECSCityMassOverhang::Auto;
		Building.bLockMassing = Override && Override->MassStack != ECSCityMassStack::Auto;
		Building.CornerStyle = Override ? Override->CornerStyle : ECSCityCornerStyle::Auto;
		if (Building.Stack == ECSCityMassStack::Auto && bOverrideStacking)
		{
			if (Storeys >= 6 && CSCityStreet_Unit(CSCityStreet_Mix(Draw, 5)) < double(PodiumChance))
			{
				Building.Stack = ECSCityMassStack::PodiumTower;
				// A tower rises from a whole podium, as the kit's own draw has it.
				if (Building.Shape == ECSCityMassShape::Auto) Building.Shape = ECSCityMassShape::Box;
			}
			else if (Storeys >= 3 && CSCityStreet_Unit(CSCityStreet_Mix(Draw, 7)) < double(OverhangChance))
			{
				Building.Stack = ECSCityMassStack::Overhang;
				if (Building.Shape == ECSCityMassShape::Auto) Building.Shape = ECSCityMassShape::Box;
			}
			else Building.Stack = Storeys >= 4 && CSCityStreet_Unit(CSCityStreet_Mix(Draw, 6)) < double(SetbackChance) ? ECSCityMassStack::Setback : ECSCityMassStack::None;
		}
		State.BuildingLines.Add(State.Lines.Add(FString::Printf(TEXT("%s: %d storeys%s, %.1f x %.1f m"), *Name, Storeys, bPaintedStoreys ? TEXT(" (painted)") : TEXT(""), Lot.Width * 0.01,
			Lot.Depth * 0.01)));
		Buildings.Add(Building);
	}
	NumBuildings = Buildings.Num();
	Plots = State.Lines;

	// The ground it keeps: its strips, and its plots.
	State.Reservations = Request.Strips;
	for (const CSCity::FLot& Lot : State.Lots) if (Lot.Corners.Num() >= 3) State.Reservations.Add(Lot.Corners);
}

void ACSCityStreetActor::WritePending()
{
	FCSCityStreetActor_Layout& State = *Layout;
	if (State.Pending == 0 || !State.Current) return;
	const FCSCityStreetActor_Request& Request = *State.Current;
	UCSCityFacadeKit* Used = Kit ? Kit.Get() : UCSCityFacadeKit::Default();
	if (!AirBlocks.bEnabled || !Used || Request.Anchor.Points.Num() < 2)
	{
		State.AirBuildings.Reset();
		State.bAirCurrent = false;
		NumAirBlocks = 0;
		WriteModules();
		return;
	}
	// Boxes over the street, an object of their own, clear of the plots (its own and those in its way) and of the roads it does not follow
	// (CityEditGpu C2): laid out again before the write when what they read may have changed (its plots, its inputs, an edit), the modules
	// written once they are back, with them.
	if (State.bAirCurrent && (State.Pending & (CSCityStreet_Edited | CSCity::StreetLanePlots | CSCity::StreetLaneInputs)) == 0)
	{
		WriteModules();
		return;
	}
	State.bAirCurrent = false;
	const uint32 Run = ++State.AirRun;
	TArray<CSCity::FPolygon> Standing = Request.Reserved;
	for (const CSCity::FLot& Lot : State.Lots) if (Lot.Corners.Num() >= 3) Standing.Add(Lot.Corners);
	const double StoreyHeight = FMath::Max(double(Used->StoreyHeight), 100.0);
	// As many bays as its buildings' least size takes, what its plots were laid out with (Relayout); the roads those were laid out among
	// (CityEditGpu wave 13 C13: its network's road map as the GPU has it when the run runs).
	CSCity::StartAirLotsRun({ Request.Anchor }, Request.Roads, Standing, CSCity::AirLotSettings(AirBlocks, Request.Settings.Setback, StoreyHeight, Request.Settings.MinSize),
		[Self = TWeakObjectPtr<ACSCityStreetActor>(this), Run](TArray<CSCity::FAirLot>&& Air)
	{
		ACSCityStreetActor* Landed = Self.Get();
		if (Landed && Landed->Layout && Landed->Layout->AirRun == Run) Landed->LandAirBlocks(MoveTemp(Air));
	});
}

void ACSCityStreetActor::LandAirBlocks(TArray<CSCity::FAirLot>&& Air)
{
	FCSCityStreetActor_Layout& State = *Layout;
	State.AirBuildings.Reset(Air.Num());
	for (const CSCity::FAirLot& One : Air) State.AirBuildings.Add(CSCity::AirBuilding(One));
	NumAirBlocks = Air.Num();
	State.bAirCurrent = true;
	WriteModules();
}

bool ACSCityStreetActor::WriteModules()
{
	FCSCityStreetActor_Layout& State = *Layout;
	// CityEditGpu wave 11 U (CSCityFacade.h, "Residency"): its ticker started (an editor world's), and its page, while it has none, decided on:
	// unloaded past the radius from every view. Unloaded, nothing is written (what is to be is its layout as it stands): its ticker writes it as
	// a view comes near.
	if (!ResidencyTicker.IsValid())
	{
		ResidencyTicker = CSCity::AddFacadeResidencyTicker(GetWorld(), GetName(), [Self = TWeakObjectPtr<ACSCityStreetActor>(this)]()
		{
			ACSCityStreetActor* This = Self.Get();
			return This && This->TickResidency();
		});
	}
	if (!FacadePage && ResidencyTicker.IsValid()) bFacadeUnloaded |= CSCity::FacadeOneUnloaded(GetWorld(), CSCityStreet_KeptBox(*this), /*bUnloaded*/ true);
	if (bFacadeUnloaded)
	{
		State.Pending = 0;
		return true;
	}
	UCSCityFacadeKit* Used = Kit ? Kit.Get() : UCSCityFacadeKit::Default();
	TArray<CSCity::FFacadeBuilding> Buildings = State.PlotBuildings;
	Buildings.Append(State.AirBuildings);
	// The kits' tables (CityEditGpu A5): while a mesh one's attachments need is on its way, what was written last stays, and it is laid out
	// again once they are in (their tables then in its inputs).
	TArray<TSharedRef<const CSCity::FFacadeKitTables>> Banks;
	if (Used && Buildings.Num() > 0)
	{
		TArray<const UCSCityFacadeKit*> Styles;
		for (const TObjectPtr<UCSCityFacadeKit>& Style : StyleKits) Styles.Add(Style.Get());
		const bool bReady = CSCity::FindKitBanks(*Used, Styles, Banks, this, [Self = TWeakObjectPtr<ACSCityStreetActor>(this)]()
		{
			if (ACSCityStreetActor* Waiting = Self.Get()) Waiting->Relayout(/*bEdit*/ true);
		});
		if (!bReady) return false;
	}
	State.Pending = 0;
	Writes++;
	if (!Used || Buildings.Num() == 0)
	{
		if (FacadePage) CSCity::RemoveFacadeKey(*FacadePage, FIntPoint::ZeroValue);
		return true;
	}
	if (!FacadePage)
	{
		// One key: the components follow the street while it is dragged, until the next write puts them at its origin.
		CSCity::FFacadePageSetup Setup;
		Setup.Owner = this;
		Setup.Parent = Street.Get();
		Setup.Name = TEXT("Facade");
		Setup.bFollowParent = true;
		Setup.OnComponents = [Self = TWeakObjectPtr<ACSCityStreetActor>(this)](TConstArrayView<UCSGpuInstancedMeshComponent*> Components)
		{
			ACSCityStreetActor* This = Self.Get();
			if (!This) return;
			This->Facade.Reset(Components.Num());
			for (UCSGpuInstancedMeshComponent* Component : Components) This->Facade.Add(Component);
		};
		FacadePage = CSCity::MakeFacadePage(MoveTemp(Setup));
	}
	// What the GPU draws of them is not read back with the write (CityEditGpu A7): DescribeMassing adds it to Plots on demand.
	CSCity::WriteFacade(*FacadePage, FIntPoint::ZeroValue, GetActorLocation(), Banks, Buildings);
	return true;
}

bool ACSCityStreetActor::TickResidency()
{
	if (!Street || IsTemplate() || !GetWorld()) return false;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FacadeResidency);
	const bool bUnload = CSCity::FacadeOneUnloaded(GetWorld(), CSCityStreet_KeptBox(*this), bFacadeUnloaded);
	if (bUnload == bFacadeUnloaded) return true;
	bFacadeUnloaded = bUnload;
	// Unloaded: its components destroyed and its rows let go now, a write on its way landing on nothing. Back: written from its layout as it
	// stands (its plots' buildings and air blocks), not laid out again and nothing after it told (it is no edit).
	if (bUnload) CSCity::ReleaseFacadePage(FacadePage);
	else if (Layout) WriteModules();
	return true;
}

void ACSCityStreetActor::DescribeMassing()
{
	if (!Layout || !GetWorld()) return;
	const FCSCityStreetActor_Layout& State = *Layout;
	Plots = State.Lines;
	UCSCityFacadeKit* Used = Kit ? Kit.Get() : UCSCityFacadeKit::Default();
	TArray<CSCity::FFacadeBuilding> Buildings = State.PlotBuildings;
	Buildings.Append(State.AirBuildings);
	if (!Used || Buildings.Num() == 0) return;
	// The banks of its write, waiting for any load: a button's, never an edit's.
	TArray<TSharedRef<const CSCity::FFacadeKitTables>> Banks;
	Banks.Add(CSCity::KitTablesNow(*Used));
	for (int32 Style = 0; Style < FMath::Min(StyleKits.Num(), ACSCityFieldActor::MaxBuildingStyle); Style++) Banks.Add(StyleKits[Style] ? CSCity::KitTablesNow(*StyleKits[Style]) : Banks[0]);
	const ACSCityFieldActor* Field = ACSCityFieldActor::Find(GetWorld());
	const TSharedPtr<CSCity::FFacadeFieldGpu> FieldGpu = Field ? Field->GpuField() : nullptr;
	// Each bank tells of the buildings it draws (a building of another bank's style has no tiers in it).
	for (int32 Bank = 0; Bank < Banks.Num(); Bank++)
	{
		const TArray<CSCity::FFacadeMassing> Massing = CSCity::MassFacades(Banks[Bank]->Shape, Buildings, FieldGpu, Bank, Banks.Num() - 1);
		for (int32 I = 0; I < Massing.Num() && I < State.BuildingLines.Num(); I++)
		{
			if (!Plots.IsValidIndex(State.BuildingLines[I])) continue;
			// Dropped by its own bank as too narrow for its corners (FFacadeMassing::bDropped): no tiers in any.
			if (Massing[I].bDropped && Massing[I].Style == Bank) Plots[State.BuildingLines[I]] += TEXT(", dropped: its corners take a whole side");
			if (Massing[I].Tiers.Num() == 0) continue;
			FString& Line = Plots[State.BuildingLines[I]];
			Line += FString::Printf(TEXT(", %s%s"), CSCityStreet_ShapeName(Massing[I].Shape), CSCityStreet_StackName(Massing[I].Stack));
			if (Massing[I].Style > 0) Line += FString::Printf(TEXT(", style %d"), Massing[I].Style);
			// The corners its box made it take (CityEditGpu wave 12 W2: no room for the bays its own take; FFacadeMassing::CornerFallback).
			static const TCHAR* const Fallbacks[] = { TEXT("own"), TEXT("square"), TEXT("chamfer"), TEXT("round"), TEXT("large round"), TEXT("plain") };
			static_assert(UE_ARRAY_COUNT(Fallbacks) == CSCity::FacadePlainCorner + 1, "a name for each corner a building may be made to take");
			if (Massing[I].CornerFallback >= 0 && Massing[I].CornerFallback <= CSCity::FacadePlainCorner) Line += FString::Printf(TEXT(", %s corners"), Fallbacks[Massing[I].CornerFallback]);
		}
	}
}

void ACSCityStreetActor::FieldChanged(const FBox2D& Box)
{
	// What it builds reads the field, the paths and the terraces over its strips (every plot it may lay out lies in them) and the street
	// between them (its air blocks): a change clear of all that changes nothing here.
	FBox2D Mine(ForceInit);
	for (const TArray<FVector2D>& Piece : Reservations()) for (const FVector2D& Point : Piece) Mine += Point;
	for (const FVector& Point : CentreLine()) Mine += FVector2D(Point);
	if (!Mine.bIsValid || !Box.bIsValid || Mine.ExpandBy(double(StreetWidth) * 50.0).Intersect(Box)) Relayout(/*bEdit*/ false);
}

void ACSCityStreetActor::ApplyFabric(ECSCityFabric Preset)
{
	// From the fabrics' plot coverage and roof heights (median and nine in ten, 4 m storeys) as Scripts/NightCity/nc_fabric.py measured them.
	struct FFabric
	{
		float Frontage, Gap, Setback, MinDepth, MaxDepth, Vacancy, Median, P90;
		int32 MinStoreys, MaxStoreys;
		float Podium, Stepped;
	};
	FFabric Values;
	switch (Preset)
	{
	case ECSCityFabric::LowScatter: Values = { 14.0f, 6.0f, 4.0f, 8.0f, 12.0f, 0.35f, 2.25f, 3.5f, 1, 4, 0.0f, 0.1f }; break;
	case ECSCityFabric::MidMixed: Values = { 18.0f, 3.0f, 3.0f, 10.0f, 18.0f, 0.2f, 4.0f, 9.0f, 1, 14, 0.1f, 0.35f }; break;
	case ECSCityFabric::StreetWall: Values = { 15.0f, 0.0f, 2.0f, 14.0f, 22.0f, 0.03f, 6.25f, 16.75f, 3, 30, 0.1f, 0.45f }; break;
	case ECSCityFabric::HighCore: Values = { 30.0f, 0.0f, 3.0f, 24.0f, 36.0f, 0.0f, 22.25f, 44.5f, 6, 80, 0.6f, 0.3f }; break;
	default: return;
	}
	Frontage = Values.Frontage;
	Gap = Values.Gap;
	Setback = Values.Setback;
	MinDepth = Values.MinDepth;
	MaxDepth = Values.MaxDepth;
	Vacancy = Values.Vacancy;
	MedianStoreys = Values.Median;
	P90Storeys = Values.P90;
	MinStoreys = Values.MinStoreys;
	MaxStoreys = Values.MaxStoreys;
	bOverrideStacking = true;
	PodiumChance = Values.Podium;
	SetbackChance = Values.Stepped;
}

void ACSCityStreetActor::FollowNearestRoad()
{
	UWorld* World = GetWorld();
	if (!World || !Street) return;
	const FVector Start = Street->GetLocationAtSplinePoint(0, ESplineCoordinateSpace::World);
	ACSRoadSplineActor* Best = nullptr;
	double BestDistance = TNumericLimits<double>::Max();
	for (ACSRoadSplineActor* Road : TActorRange<ACSRoadSplineActor>(World))
	{
		if (Road->GetLevel() != GetLevel() || !Road->Spline || Road->Spline->GetNumberOfSplinePoints() < 2) continue;
		const double Distance = FVector::Dist2D(Start, Road->Spline->FindLocationClosestToWorldLocation(Start, ESplineCoordinateSpace::World));
		if (Distance < BestDistance)
		{
			BestDistance = Distance;
			Best = Road;
		}
	}
	if (!Best)
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: no road in the level to follow"), *GetName());
		return;
	}
#if WITH_EDITOR
	const FScopedTransaction Transaction(NSLOCTEXT("CSRoadNet", "FollowNearestRoad", "Follow Nearest Road"));
#endif
	Modify();
	AttachToActor(Best, FAttachmentTransformRules::KeepWorldTransform);
	bFollowRoad = true;
	Rebuild();
}

void ACSCityStreetActor::OnConstruction(const FTransform& Transform)
{
	Super::OnConstruction(Transform);
	Rebuild();
}

void ACSCityStreetActor::PostRegisterAllComponents()
{
	Super::PostRegisterAllComponents();
	// The modules are made at build time and never saved: a loaded or copied street writes them (none asked for yet; unloaded, they wait for a
	// view).
	if (!IsTemplate() && GetWorld() && !bFacadeUnloaded && (!FacadePage || CSCity::FacadeKeyState(*FacadePage, FIntPoint::ZeroValue) == CSCity::EFacadeKeyState::None)) Rebuild();
}

void ACSCityStreetActor::Destroyed()
{
	// Its ticker gone with it; brought back by an undo, its page is decided on again.
	FTSTicker::RemoveTicker(ResidencyTicker);
	ResidencyTicker.Reset();
	bFacadeUnloaded = false;
	CSCity::ReleaseFacadePage(FacadePage);
	if (Layout)
	{
		// Its ground let go; what is on its way is of before.
		Layout->Lots.Reset();
		Layout->Reservations.Reset();
		Layout->PlotBuildings.Reset();
		Layout->AirBuildings.Reset();
		Layout->Pending = 0;
		Layout->Landed = ++Layout->Started;
	}
	LayoutAfter(*this, this);
	Super::Destroyed();
}

#if WITH_EDITOR
void ACSCityStreetActor::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	// Before the construction script runs again (in Super), which lays the street out.
	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(ACSCityStreetActor, Fabric)) ApplyFabric(Fabric);
	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void ACSCityStreetActor::PostEditMove(bool bFinished)
{
	Super::PostEditMove(bFinished);
	Rebuild();
}

void ACSCityStreetActor::PostEditUndo()
{
	Super::PostEditUndo();
	Rebuild();
}
#endif
