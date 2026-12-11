// CityEditGpu wave 11 L (the user's rulings of 2026-12-07): a batch plot's id from its slot's middle (CSCityLotsLayoutGpu.h's bCentreIds: the
// world's 2 m cell the middle lies in, the eighth its side faces, its layer), and the least plot a size painted makes (MinWidth, 4 m and three
// of the widest bay of the network's kits: ACSRoadNetworkActor::BuildBatchBuildings). What a reslot does to the ids (a road moved has new ones,
// moved back the old ones again) is City.LotsReslot's and City.LotsFreedLandReslot's.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFacadeKit.h"
#include "CSCityFieldActor.h"
#include "CSCityLayout.h"
#include "CSCityLotsCoupledPin.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace
{
constexpr double CSCityLotsCentreIdTests_Length = 16000.0;
// How deep a plot may differ from its namesake's and still look the same (cm): the floats of a layout among roads put in another order.
constexpr double CSCityLotsCentreIdTests_Float = 0.01;

// The engine's cube with Nanite on, so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityLotsCentreIdTests_Cube(const TCHAR* Name)
{
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (!Cube) return nullptr;
	UStaticMesh* Mesh = DuplicateObject<UStaticMesh>(Cube, GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UStaticMesh::StaticClass(), Name));
	FMeshNaniteSettings Settings = Mesh->GetNaniteSettings();
	Settings.bEnabled = true;
	Mesh->SetNaniteSettings(Settings);
	TArray<FText> Errors;
	Mesh->Build(/*bInSilent*/ true, &Errors);
	return Mesh;
}

// A network at the world's origin, as the plots' other tests have it: no reslot (the Rebuild button lays the base out again), the interior
// layer as asked (straight rows), House its building mesh (none: its kit).
ACSRoadNetworkActor* CSCityLotsCentreIdTests_Network(UWorld* World, UStaticMesh* House, bool bInterior)
{
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!Network) return nullptr;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->bBatchBuildings = true;
	Network->bBuildGround = false;
	Network->Lots.MinWidth = 4.0f;
	Network->Lots.Vacancy = 0.0f;
	Network->Lots.Setback = 3.0f;
	Network->Lots.bReslot = false;
	Network->Lots.bInterior = bInterior;
	Network->Lots.InteriorReach = 100.0f;
	Network->Lots.FieldWave = 0.0f;
	if (House) Network->BuildingMeshes = { House };
	return Network;
}

// A straight Small Road under the network (its space is the world's) from A to B, or moved there.
void CSCityLotsCentreIdTests_Place(ACSRoadSplineActor* Road, const FVector& A, const FVector& B)
{
	Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::Local);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
}

// Its actor named Name if one is given (null if the level has an actor of that name).
ACSRoadSplineActor* CSCityLotsCentreIdTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const FVector& A, const FVector& B, FName Name = NAME_None)
{
	FActorSpawnParameters Params;
	Params.Name = Name;
	Params.NameMode = FActorSpawnParameters::ESpawnActorNameMode::Required_ErrorAndReturnNull;
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>(Params);
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = TEXT("Small Road");
	CSCityLotsCentreIdTests_Place(Road, A, B);
	return Road;
}

TSet<uint64> CSCityLotsCentreIdTests_Ids(const TArray<CSCity::FLot>& Lots)
{
	TSet<uint64> Out;
	for (const CSCity::FLot& Lot : Lots) Out.Add(Lot.Id);
	return Out;
}

// Every field of two plots bit for bit; what differs first, for the message.
bool CSCityLotsCentreIdTests_SameLot(const CSCity::FLot& A, const CSCity::FLot& B, FString& OutWhy)
{
	auto Field = [&OutWhy, &A](const TCHAR* Name, bool bSame)
	{
		if (!bSame && OutWhy.IsEmpty()) OutWhy = FString::Printf(TEXT("plot %llx: %s differs"), A.Id, Name);
		return bSame;
	};
	return Field(TEXT("id"), A.Id == B.Id) && Field(TEXT("corners"), A.Corners == B.Corners) && Field(TEXT("centre"), A.Centre == B.Centre) && Field(TEXT("front"), A.Front == B.Front)
		&& Field(TEXT("width"), A.Width == B.Width) && Field(TEXT("depth"), A.Depth == B.Depth) && Field(TEXT("base"), A.Base == B.Base) && Field(TEXT("height"), A.Height == B.Height)
		&& Field(TEXT("front heights"), A.FrontHeightStart == B.FrontHeightStart && A.FrontHeightEnd == B.FrontHeightEnd) && Field(TEXT("front room"), A.FrontRoom == B.FrontRoom)
		&& Field(TEXT("drop"), A.Drop == B.Drop && A.DropX == B.DropX && A.DropY == B.DropY);
}

// Two sets of plots (each by id) the same bit for bit; the first difference in OutWhy.
bool CSCityLotsCentreIdTests_Same(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, FString& OutWhy)
{
	OutWhy.Reset();
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++) if (!CSCityLotsCentreIdTests_SameLot(A[I], B[I], OutWhy)) return false;
	return true;
}

// Two sets of plots (each by id) of the same ids, each as tall and as deep as its namesake (CSCityLotsCentreIdTests_Float): the same looks.
// The first difference in OutWhy.
bool CSCityLotsCentreIdTests_SameLooks(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, FString& OutWhy)
{
	OutWhy.Reset();
	if (A.Num() != B.Num())
	{
		OutWhy = FString::Printf(TEXT("%d plots against %d"), A.Num(), B.Num());
		return false;
	}
	for (int32 I = 0; I < A.Num(); I++)
	{
		const CSCity::FLot& L = A[I];
		const CSCity::FLot& R = B[I];
		if (L.Id == R.Id && FMath::Abs(L.Height - R.Height) <= CSCityLotsCentreIdTests_Float && FMath::Abs(L.Depth - R.Depth) <= CSCityLotsCentreIdTests_Float) continue;
		OutWhy = FString::Printf(TEXT("plot %llx at (%.0f, %.0f), %.2f deep, %.2f tall, against plot %llx at (%.0f, %.0f), %.2f deep, %.2f tall"), L.Id, L.Centre.X, L.Centre.Y, L.Depth,
			L.Height, R.Id, R.Centre.X, R.Centre.Y, R.Depth, R.Height);
		return false;
	}
	return true;
}

// The street layer's base plots: the base's, less the interior layer's.
TArray<CSCity::FLot> CSCityLotsCentreIdTests_StreetBase(const ACSRoadNetworkActor* Network)
{
	const TSet<uint64> Interior = CSCityLotsCentreIdTests_Ids(Network->InteriorLotsForTest(true));
	return Network->BaseLotsForTest().FilterByPredicate([&Interior](const CSCity::FLot& Lot) { return !Interior.Contains(Lot.Id); });
}

// The street's own base plots off the crossing at its middle, by id: those whose centres lie 32 m and more from it along the street (its 16 m
// slots but the two either side of the crossing; none of the cross street's plots, which lie within 25 m of it).
TSet<uint64> CSCityLotsCentreIdTests_FarIds(const ACSRoadNetworkActor* Network)
{
	TSet<uint64> Out;
	for (const CSCity::FLot& Lot : CSCityLotsCentreIdTests_StreetBase(Network)) if (FMath::Abs(Lot.Centre.X - 0.5 * CSCityLotsCentreIdTests_Length) >= 3200.0) Out.Add(Lot.Id);
	return Out;
}
}

// The plots' ids from their slots' middles: a street along +X at y = 0, 160 m long, and a cross street along +Y at x = 80 m, the interior
// layer on (straight rows). Every plot standing (both layers, every piece the derive cut) and every base plot has an id of its own; the
// Rebuild button again gives every plot as it was, bit for bit. Laid out again (the Rebuild button) with the street's actor renamed, or taken
// away and drawn again where it was by an actor of another name: the same plots by id, each as tall and as deep; drawn the other way: the same
// base plots by id (its slots' middles where they were); its prefab a wider one: the street's plots off the crossing by the same ids (the
// slots' middles lie on the street's centre line). The network moved 100 m east with its roads: the base laid out afresh, the street layer's
// plots all with ids they had not; moved back, every plot as before, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsCentreIdsTest, "PCGPlugins.CSRoadNet.City.LotsCentreIds",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsCentreIdsTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsCoupledPin Coupled;
	if (!Coupled.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsCentreIdTests_Network(World, CSCityLotsCentreIdTests_Cube(TEXT("SM_CSCityLotsCentreIds")), true);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	const FVector From(0.0, 0.0, 0.0);
	const FVector To(CSCityLotsCentreIdTests_Length, 0.0, 0.0);
	ACSRoadSplineActor* Street = CSCityLotsCentreIdTests_Road(World, Network, From, To, FName(TEXT("CSCityLotsCentreIds_Street")));
	if (!TestNotNull(TEXT("street"), Street)) return false;
	if (!TestNotNull(TEXT("cross street"), CSCityLotsCentreIdTests_Road(World, Network, FVector(8000.0, -6000.0, 0.0), FVector(8000.0, 6000.0, 0.0), FName(TEXT("CSCityLotsCentreIds_Cross"))))) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	const TArray<CSCity::FLot> Base = Network->BaseLotsForTest();
	const int32 InteriorBase = Network->InteriorLotsForTest(true).Num();
	const TSet<uint64> BaseIds = CSCityLotsCentreIdTests_Ids(Base);
	const TSet<uint64> StreetIds = CSCityLotsCentreIdTests_Ids(CSCityLotsCentreIdTests_StreetBase(Network));
	const TSet<uint64> FarIds = CSCityLotsCentreIdTests_FarIds(Network);
	const int32 Pieces = Before.FilterByPredicate([&BaseIds](const CSCity::FLot& Lot) { return !BaseIds.Contains(Lot.Id); }).Num();
	AddInfo(FString::Printf(TEXT("built: %d plots standing, %d of them pieces past a plot's first; %d base plots, %d of the interior layer, %d of the street's off the crossing"), Before.Num(),
		Pieces, Base.Num(), InteriorBase, FarIds.Num()));
	TestTrue(FString::Printf(TEXT("built: interior plots in the base (%d)"), InteriorBase), InteriorBase >= 40);
	TestTrue(FString::Printf(TEXT("built: street plots in the base (%d)"), StreetIds.Num()), StreetIds.Num() >= 20);
	TestTrue(FString::Printf(TEXT("built: the street's plots off the crossing (%d)"), FarIds.Num()), FarIds.Num() >= 8);
	TestEqual(TEXT("built: plots standing with an id of their own"), CSCityLotsCentreIdTests_Ids(Before).Num(), Before.Num());
	TestEqual(TEXT("built: base plots with an id of their own"), BaseIds.Num(), Base.Num());

	// The Rebuild button again: every plot as it was.
	Network->RebuildAndRelayout();
	TestEqual(TEXT("again: error"), Network->LastError, FString());
	TestEqual(TEXT("again: laid out afresh"), Network->LotBasesForTest(), 2);
	FString Why;
	bool bSame = CSCityLotsCentreIdTests_Same(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("again: every plot as it was (%s)"), *Why), bSame);

	// The street's actor renamed (its spline another), laid out again.
	Street->Rename(TEXT("CSCityLotsCentreIds_Renamed"), nullptr, REN_DontCreateRedirectors);
	Network->RebuildAndRelayout();
	TestEqual(TEXT("renamed: error"), Network->LastError, FString());
	bSame = CSCityLotsCentreIdTests_SameLooks(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("renamed: the same plots by id, as tall and as deep (%s)"), *Why), bSame);

	// Taken away and drawn again where it was by an actor of another name, laid out again.
	Street->Destroy();
	Street = CSCityLotsCentreIdTests_Road(World, Network, From, To, FName(TEXT("CSCityLotsCentreIds_Redrawn")));
	if (!TestNotNull(TEXT("street drawn again"), Street)) return false;
	Network->RebuildAndRelayout();
	TestEqual(TEXT("drawn again: error"), Network->LastError, FString());
	bSame = CSCityLotsCentreIdTests_SameLooks(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("drawn again: the same plots by id, as tall and as deep (%s)"), *Why), bSame);

	// Drawn the other way, laid out again: its slots split it evenly from either end.
	CSCityLotsCentreIdTests_Place(Street, To, From);
	Network->RebuildAndRelayout();
	TestEqual(TEXT("reversed: error"), Network->LastError, FString());
	const TSet<uint64> Reversed = CSCityLotsCentreIdTests_Ids(Network->BaseLotsForTest());
	TestTrue(FString::Printf(TEXT("reversed: the same base plots by id (%d, were %d)"), Reversed.Num(), BaseIds.Num()), Reversed.Num() == BaseIds.Num() && Reversed.Includes(BaseIds));
	CSCityLotsCentreIdTests_Place(Street, From, To);

	// A wider prefab, laid out again: the plots along it further back, by the same ids (by the crossing, where the two roads' plots give way to
	// each other, some may come or go).
	Street->Spline->Prefab = TEXT("Medium Road");
	Network->RebuildAndRelayout();
	TestEqual(TEXT("wider: error"), Network->LastError, FString());
	const TSet<uint64> Wider = CSCityLotsCentreIdTests_FarIds(Network);
	TestTrue(FString::Printf(TEXT("wider: the street's plots off the crossing by the same ids (%d, were %d; %d new)"), Wider.Num(), FarIds.Num(), Wider.Difference(FarIds).Num()),
		Wider.Num() == FarIds.Num() && Wider.Includes(FarIds));
	TestFalse(TEXT("wider: the plots laid out along the wider road"), CSCityLotsCentreIdTests_Same(Network->LotsForTest(), Before, Why));
	Street->Spline->Prefab = TEXT("Small Road");
	Network->RebuildAndRelayout();
	TestEqual(TEXT("narrow again: error"), Network->LastError, FString());
	bSame = CSCityLotsCentreIdTests_SameLooks(Network->LotsForTest(), Before, Why);
	TestTrue(FString::Printf(TEXT("narrow again: the same plots by id, as tall and as deep (%s)"), *Why), bSame);

	// The network moved 100 m east with its roads: the base laid out afresh, every slot's middle moved.
	const TArray<CSCity::FLot> Placed = Network->LotsForTest();
	const TSet<uint64> PlacedStreet = CSCityLotsCentreIdTests_Ids(CSCityLotsCentreIdTests_StreetBase(Network));
	const int32 Bases = Network->LotBasesForTest();
	Network->SetActorLocation(FVector(10000.0, 0.0, 0.0));
	Network->Rebuild();
	TestEqual(TEXT("moved: error"), Network->LastError, FString());
	TestEqual(TEXT("moved: laid out afresh"), Network->LotBasesForTest(), Bases + 1);
	const TSet<uint64> MovedStreet = CSCityLotsCentreIdTests_Ids(CSCityLotsCentreIdTests_StreetBase(Network));
	TestTrue(FString::Printf(TEXT("moved: street plots (%d, were %d)"), MovedStreet.Num(), PlacedStreet.Num()), MovedStreet.Num() * 4 >= PlacedStreet.Num() * 3);
	TestEqual(TEXT("moved: street plots with an id one had before"), MovedStreet.Intersect(PlacedStreet).Num(), 0);

	// Moved back: every plot as before.
	Network->SetActorLocation(FVector::ZeroVector);
	Network->Rebuild();
	TestEqual(TEXT("back: error"), Network->LastError, FString());
	TestEqual(TEXT("back: laid out afresh"), Network->LotBasesForTest(), Bases + 2);
	bSame = CSCityLotsCentreIdTests_Same(Network->LotsForTest(), Placed, Why);
	TestTrue(FString::Printf(TEXT("back: every plot as before (%s)"), *Why), bSame);
	return true;
}

// The least plot a size painted makes (CityEditGpu wave 11 L, the user's ruling of 2026-12-07: scaled down to no less than three window
// modules along): the network's MinWidth (10 m), 4 m and three of the widest bay of its kit and style kits at least (no bays with building
// meshes). A 160 m street with the least size painted along all of it: each side has as many plots as slots of the least plot and a Gap fit
// along it, none left out for being too shallow (a size scales a plot's depth down to no less than the least plot, or than it was drawn), each
// at least the least plot wide and deep (MinDepth the least plot, so that none is drawn shallower). The default kit (3 m bays: 10 m); a kit of
// 4 m bays (12 m); that kit with a style kit of 5 m bays (15 m), then that style painted over half the street with every plot as it was, bit
// for bit (a style painted moves no plot); that kit with the cube as the network's mesh (10 m).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsSizeFloorTest, "PCGPlugins.CSRoadNet.City.LotsSizeFloor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsSizeFloorTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsCoupledPin Coupled;
	if (!Coupled.Holds(*this)) return true;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UCSCityFacadeKit* Kit = UCSCityFacadeKit::Default();
	if (!TestNotNull(TEXT("the default kit (Scripts/CS2Road/MakeFacadeKit.py)"), Kit)) return false;
	// The default kit's modules with bays of 4 m and of 5 m, held across the maps.
	const TStrongObjectPtr<UCSCityFacadeKit> Kit4(DuplicateObject<UCSCityFacadeKit>(Kit, GetTransientPackage()));
	Kit4->BayWidth = 400.0f;
	const TStrongObjectPtr<UCSCityFacadeKit> Kit5(DuplicateObject<UCSCityFacadeKit>(Kit, GetTransientPackage()));
	Kit5->BayWidth = 500.0f;
	UStaticMesh* Cube = CSCityLotsCentreIdTests_Cube(TEXT("SM_CSCityLotsSizeFloor"));
	if (!TestNotNull(TEXT("cube"), Cube)) return false;
	const double MinWidth = 1000.0;
	auto Bays = [](const UCSCityFacadeKit& Of) { return 3.0 * FMath::Max(double(Of.BayWidth), 50.0); };

	// One case: a map of its own with a field, the network's kit (and a style kit, or the cube), the street with the least size painted along
	// it; Floor the least plot. With bStyle, then the style painted over its west half.
	auto Case = [&](const TCHAR* Name, UCSCityFacadeKit* Building, UCSCityFacadeKit* Style, UStaticMesh* House, double Floor, bool bStyle)
	{
		const FString What(Name);
		UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
		if (!TestNotNull(What + TEXT(": editor world"), World)) return;
		ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
		ACSRoadNetworkActor* Network = CSCityLotsCentreIdTests_Network(World, House, false);
		if (!TestNotNull(What + TEXT(": field"), Field) || !TestNotNull(What + TEXT(": network"), Network)) return;
		Network->BuildingKit = Building;
		if (Style) Network->StyleKits = { Style };
		Network->Lots.MinWidth = float(MinWidth * 0.01);
		Network->Lots.MinDepth = float(Floor * 0.01);
		Network->Lots.MaxDepth = FMath::Max(Network->Lots.MaxDepth, Network->Lots.MinDepth);
		if (!TestNotNull(What + TEXT(": street"), CSCityLotsCentreIdTests_Road(World, Network, FVector(0.0, 0.0, 0.0), FVector(CSCityLotsCentreIdTests_Length, 0.0, 0.0)))) return;
		// A metre: the least size there is, which the layout takes as its least plot and a Gap.
		Field->SetBuildingSizeInBox(FVector2D(-2000.0, -4000.0), FVector2D(CSCityLotsCentreIdTests_Length + 2000.0, 4000.0), 1.0f);
		Field->EnsureCpuCopy();
		Network->Rebuild();
		CSMeshWrite::LandMeshWrites();
		TestEqual(What + TEXT(": error"), Network->LastError, FString());
		const TArray<CSCity::FLot> Lots = Network->LotsForTest();
		const double Gap = double(Network->Lots.Gap) * 100.0;
		const int32 Slots = FMath::FloorToInt32(CSCityLotsCentreIdTests_Length / (Floor + Gap + 1.0));
		const int32 North = Lots.FilterByPredicate([](const CSCity::FLot& Lot) { return Lot.Centre.Y > 0.0; }).Num();
		const int32 South = Lots.FilterByPredicate([](const CSCity::FLot& Lot) { return Lot.Centre.Y < 0.0; }).Num();
		double Narrowest = TNumericLimits<double>::Max();
		double Shallowest = TNumericLimits<double>::Max();
		for (const CSCity::FLot& Lot : Lots)
		{
			Narrowest = FMath::Min(Narrowest, Lot.Width);
			Shallowest = FMath::Min(Shallowest, Lot.Depth);
		}
		AddInfo(FString::Printf(TEXT("%s: the least plot %.0f cm; %d plots north, %d south (%d slots a side); the narrowest %.1f cm, the shallowest %.1f cm"), *What, Floor, North, South, Slots,
			Narrowest, Shallowest));
		TestEqual(What + TEXT(": plots north, one a slot"), North, Slots);
		TestEqual(What + TEXT(": plots south, one a slot"), South, Slots);
		TestTrue(FString::Printf(TEXT("%s: no plot narrower than the least (%.1f)"), *What, Narrowest), Lots.Num() > 0 && Narrowest >= Floor - 0.5);
		TestTrue(FString::Printf(TEXT("%s: no plot shallower than the least (%.1f)"), *What, Shallowest), Lots.Num() > 0 && Shallowest >= Floor - 0.5);
		if (!bStyle) return;
		Field->SetBuildingStyleInBox(FVector2D(-2000.0, -4000.0), FVector2D(CSCityLotsCentreIdTests_Length * 0.5, 4000.0), 1);
		Field->EnsureCpuCopy();
		Network->Rebuild();
		CSMeshWrite::LandMeshWrites();
		TestEqual(What + TEXT(", styled: error"), Network->LastError, FString());
		FString Why;
		const bool bSame = CSCityLotsCentreIdTests_Same(Network->LotsForTest(), Lots, Why);
		TestTrue(FString::Printf(TEXT("%s, styled: every plot as it was (%s)"), *What, *Why), bSame);
	};
	Case(TEXT("default kit"), Kit, nullptr, nullptr, FMath::Max(MinWidth, Bays(*Kit)), false);
	Case(TEXT("4 m bays"), Kit4.Get(), nullptr, nullptr, FMath::Max(MinWidth, Bays(*Kit4)), false);
	Case(TEXT("4 m bays, a style of 5 m"), Kit4.Get(), Kit5.Get(), nullptr, FMath::Max(MinWidth, FMath::Max(Bays(*Kit4), Bays(*Kit5))), true);
	Case(TEXT("4 m bays, the cube"), Kit4.Get(), nullptr, Cube, MinWidth, false);
	return true;
}

#endif
