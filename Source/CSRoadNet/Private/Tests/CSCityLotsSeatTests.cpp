// CityEditGpu wave 12 D1 (CSCityLotsGpu.h, Seat): the derive seats every piece it writes where it now stands. CSCity.LotsSeatInDerive is set
// by each test and put back after (a setting that does not hold, as under one made with a higher priority, skips what needs it with a
// warning). Small Roads on a network at the world's origin, the engine's cube as every building (no kit: no plinth); where a test needs a
// terrain, a snapshot of no roads written for it (Saved/CSCityTests/LotsSeat), which lends the plots its heights.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityLayout.h"
#include "CSCityLotsCoupledPin.h"
#include "CSCityLotsGpu.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadNetworkFile.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
// The seat's switch set for a test, as it was after. Set and Is: whether it holds a value (one set with a higher priority, say the console's,
// stays). The switches of package D that change the base pinned to 0 for the test (CSCityLotsCoupledPin.h): these tests lay the base out as
// coupled to the roads.
struct FCSCityLotsSeatTests_Switch
{
	IConsoleVariable* Var = nullptr;
	int32 Was = 0;
	FCSCityLotsCoupledPin Coupled;

	explicit FCSCityLotsSeatTests_Switch(int32 Value)
		: Var(IConsoleManager::Get().FindConsoleVariable(TEXT("CSCity.LotsSeatInDerive")))
	{
		Was = Var ? Var->GetInt() : 0;
		Set(Value);
	}
	~FCSCityLotsSeatTests_Switch()
	{
		if (Var) Var->Set(Was, ECVF_SetByCode);
	}
	bool Set(int32 Value) const
	{
		if (Var) Var->Set(Value, ECVF_SetByCode);
		return Is(Value);
	}
	bool Is(int32 Value) const
	{
		return Var && Var->GetInt() == Value;
	}
};

// The engine's cube with Nanite on, as every building: no kit, so no plinth.
UStaticMesh* CSCityLotsSeatTests_Cube(const TCHAR* Name)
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

// A network at the world's origin building its batch buildings in 64 m tiles: every plot built, 3 m setbacks, plots 4 m wide at least; the
// street layer laid out again once edits settle (bReslot) or only by the Rebuild button; with the interior layer (bInterior: straight rows
// along +X, 150 m round the roads) or without; its terrain the snapshot at Snapshot (empty: none).
ACSRoadNetworkActor* CSCityLotsSeatTests_Network(UWorld* World, const TCHAR* Mesh, bool bReslot, bool bInterior, const FString& Snapshot)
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
	Network->Lots.bReslot = bReslot;
	Network->Lots.bInterior = bInterior;
	Network->Lots.InteriorReach = 150.0f;
	Network->Lots.FieldAngle = 0.0f;
	Network->Lots.FieldWave = 0.0f;
	Network->NetworkFile.FilePath = Snapshot;
	if (UStaticMesh* House = CSCityLotsSeatTests_Cube(Mesh)) Network->BuildingMeshes = { House };
	return Network;
}

// A Small Road under the network (its space the world's), straight from point to point, or moved there.
void CSCityLotsSeatTests_Place(ACSRoadSplineActor* Road, const TArray<FVector>& Points)
{
	Road->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::Local);
	for (int32 I = 0; I < Points.Num(); I++) Road->Spline->SetSplinePointType(I, ESplinePointType::Linear, I + 1 == Points.Num());
}

ACSRoadSplineActor* CSCityLotsSeatTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const TArray<FVector>& Points)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Road) return nullptr;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = TEXT("Small Road");
	CSCityLotsSeatTests_Place(Road, Points);
	return Road;
}

// The snapshots' height scale (m): their R16 maps span 0 to this.
constexpr double CSCityLotsSeatTests_HeightScale = 200.0;

// A snapshot of no roads whose terrain is HeightCm (world cm under a world point, the network at the world's origin; 0 to 200 m), written to
// Saved/CSCityTests/LotsSeat/Name (the playable map 512 texels over 1 km, the world's 128 over 4 km): its path, and the same terrain in
// OutTerrain to sample. Empty: not written.
FString CSCityLotsSeatTests_Snapshot(const TCHAR* Name, TFunctionRef<double(double X, double Y)> HeightCm, CSRoad::FSavedTerrain& OutTerrain)
{
	auto Fill = [&HeightCm](CSRoad::FSavedTerrain::FMap& Map, int32 Side, float Offset, float Size)
	{
		Map.Width = Side;
		Map.Height = Side;
		Map.Offset = CSRoad::float2(Offset, Offset);
		Map.Size = CSRoad::float2(Size, Size);
		Map.Data.SetNum(Side * Side);
		for (int32 Y = 0; Y < Side; Y++)
		{
			for (int32 X = 0; X < Side; X++)
			{
				// A texel's middle in Unity metres (x the world's x, z against its y), as FSavedTerrain::Sample takes it.
				const double UX = Offset + (X + 0.5) * Size / Side;
				const double UZ = Offset + (Y + 0.5) * Size / Side;
				const double Metres = HeightCm(UX * 100.0, -UZ * 100.0) / 100.0;
				Map.Data[Y * Side + X] = uint16(FMath::Clamp(FMath::RoundToInt32(Metres / CSCityLotsSeatTests_HeightScale * 65535.0), 0, 65535));
			}
		}
	};
	OutTerrain = CSRoad::FSavedTerrain();
	Fill(OutTerrain.Playable, 512, -500.0f, 1000.0f);
	Fill(OutTerrain.World, 128, -2000.0f, 4000.0f);
	OutTerrain.HeightScaleOffset = CSRoad::float2(float(CSCityLotsSeatTests_HeightScale), 0.0f);
	OutTerrain.Serial = 1;
	const FString Directory = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("CSCityTests"), TEXT("LotsSeat"), Name));
	IFileManager::Get().MakeDirectory(*Directory, true);
	auto Save = [&Directory](const TCHAR* File, const TArray<uint16>& Data)
	{
		return FFileHelper::SaveArrayToFile(TArrayView64<const uint8>(reinterpret_cast<const uint8*>(Data.GetData()), int64(Data.Num()) * int64(sizeof(uint16))), *FPaths::Combine(Directory, File));
	};
	const FString Json = FString::Printf(TEXT("{ \"format\": \"cs2-road-network-v1\", \"source\": {}, \"nodes\": [], \"roads\": [], \"terrain\": { \"heightScaleOffset\": [%.1f, 0.0], ")
		TEXT("\"playable\": { \"width\": 512, \"height\": 512, \"file\": \"playable.r16\" }, \"playableOffset\": [-500.0, -500.0], \"playableArea\": [1000.0, 1000.0], ")
		TEXT("\"world\": { \"width\": 128, \"height\": 128, \"file\": \"world.r16\" }, \"worldOffset\": [-2000.0, -2000.0], \"worldSize\": [4000.0, 4000.0] } }\n"), CSCityLotsSeatTests_HeightScale);
	const FString Path = FPaths::Combine(Directory, TEXT("network.json"));
	if (!Save(TEXT("playable.r16"), OutTerrain.Playable.Data) || !Save(TEXT("world.r16"), OutTerrain.World.Data) || !FFileHelper::SaveStringToFile(Json, *Path)) return FString();
	return Path;
}

// The snapshot's ground (world z, cm) under a world point, the network at the world's origin.
double CSCityLotsSeatTests_Ground(const CSRoad::FSavedTerrain& Terrain, const FVector2D& P)
{
	return Terrain.Sample(CSRoad::float3(static_cast<float>(P.X / 100.0), 0.0f, static_cast<float>(-P.Y / 100.0))) * 100.0;
}

// The lowest (X) and highest (Y) ground under a plot's corners.
FVector2D CSCityLotsSeatTests_Under(const CSRoad::FSavedTerrain& Terrain, const CSCity::FLot& Lot)
{
	FVector2D Range(TNumericLimits<double>::Max(), -TNumericLimits<double>::Max());
	for (const FVector2D& Corner : Lot.Corners)
	{
		const double Ground = CSCityLotsSeatTests_Ground(Terrain, Corner);
		Range.X = FMath::Min(Range.X, Ground);
		Range.Y = FMath::Max(Range.Y, Ground);
	}
	return Range;
}

// A plot's front's ends, as the derive seats it: the -X end (its FrontHeightStart's) and the +X end (FrontHeightEnd's), +X its front turned
// clockwise.
void CSCityLotsSeatTests_Ends(const CSCity::FLot& Lot, FVector2D& OutStart, FVector2D& OutEnd)
{
	const FVector2D Front = Lot.Front.GetSafeNormal();
	const FVector2D X(Front.Y, -Front.X);
	const FVector2D Middle = Lot.Centre + Front * (Lot.Depth * 0.5);
	OutStart = Middle - X * (Lot.Width * 0.5);
	OutEnd = Middle + X * (Lot.Width * 0.5);
}

// The road surface the derive seats a front's end on: the road map's centre curve's z at End's foot on the nearest ground road running across
// Front (its way at most 60 degrees off square to it: a road the plot faces, not one beside it), within 30 m. False: none.
bool CSCityLotsSeatTests_RoadZ(const CSRoad::FRoadMapMirror& Mirror, const FVector2D& End, const FVector2D& Front, double& OutZ)
{
	double Best = 3000.0;
	bool bFound = false;
	for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++)
	{
		const uint32 Flags = Mirror.RoadFlags(Slot);
		if ((Flags & CSRoad::RoadMapFlag::Valid) == 0u || (Flags & (CSRoad::RoadMapFlag::Elevated | CSRoad::RoadMapFlag::Tunnel)) != 0u) continue;
		FVector Curve[4];
		Mirror.RoadCurve(Slot, 0u, Curve);
		FVector A = Curve[0];
		for (int32 S = 1; S <= 256; S++)
		{
			const double T = double(S) / 256.0;
			const double U = 1.0 - T;
			const FVector B = Curve[0] * (U * U * U) + Curve[1] * (3.0 * U * U * T) + Curve[2] * (3.0 * U * T * T) + Curve[3] * (T * T * T);
			const FVector2D D = FVector2D(B) - FVector2D(A);
			const double Length = D.Size();
			if (Length > 1.0e-3 && FMath::Abs(FVector2D::DotProduct(D / Length, Front)) < 0.5)
			{
				const double Along = FMath::Clamp(FVector2D::DotProduct(End - FVector2D(A), D) / (Length * Length), 0.0, 1.0);
				const double Distance = FVector2D::Distance(End, FVector2D(A) + D * Along);
				if (Distance < Best)
				{
					Best = Distance;
					OutZ = FMath::Lerp(A.Z, B.Z, Along);
					bFound = true;
				}
			}
			A = B;
		}
	}
	return bFound;
}

TMap<uint64, CSCity::FLot> CSCityLotsSeatTests_ById(const TArray<CSCity::FLot>& Lots)
{
	TMap<uint64, CSCity::FLot> Out;
	for (const CSCity::FLot& Lot : Lots) Out.Add(Lot.Id, Lot);
	return Out;
}

TSet<uint64> CSCityLotsSeatTests_Ids(const TArray<CSCity::FLot>& Lots)
{
	TSet<uint64> Out;
	for (const CSCity::FLot& Lot : Lots) Out.Add(Lot.Id);
	return Out;
}

// Every plot of A in B (by id) with the same shape bit for bit: its corners, middle, front, width and depth. The first that is not, in OutWhy.
bool CSCityLotsSeatTests_SameShapes(const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B, FString& OutWhy)
{
	OutWhy.Reset();
	const TMap<uint64, CSCity::FLot> InB = CSCityLotsSeatTests_ById(B);
	for (const CSCity::FLot& Lot : A)
	{
		const CSCity::FLot* Other = InB.Find(Lot.Id);
		if (!Other)
		{
			OutWhy = FString::Printf(TEXT("plot %llx at (%.0f, %.0f) gone"), Lot.Id, Lot.Centre.X, Lot.Centre.Y);
			return false;
		}
		if (Lot.Corners == Other->Corners && Lot.Centre == Other->Centre && Lot.Front == Other->Front && Lot.Width == Other->Width && Lot.Depth == Other->Depth) continue;
		OutWhy = FString::Printf(TEXT("plot %llx at (%.0f, %.0f) reshaped"), Lot.Id, Lot.Centre.X, Lot.Centre.Y);
		return false;
	}
	return true;
}

// How many plots stand otherwise than Expect has them (its base, its front's heights at the -X and +X ends, each within Tolerance cm; no drop,
// as with no plinth), or where it has nothing to say; the first few told.
int32 CSCityLotsSeatTests_Off(FAutomationTestBase& Test, const TCHAR* What, const TArray<CSCity::FLot>& Lots, double Tolerance,
	TFunctionRef<bool(const CSCity::FLot& Lot, FVector& OutExpected)> Expect)
{
	int32 Off = 0;
	for (const CSCity::FLot& Lot : Lots)
	{
		FVector Expected = FVector::ZeroVector;
		const bool bKnown = Expect(Lot, Expected);
		const bool bOff = !bKnown || FMath::Abs(Lot.Base - Expected.X) > Tolerance || FMath::Abs(Lot.FrontHeightStart - Expected.Y) > Tolerance
			|| FMath::Abs(Lot.FrontHeightEnd - Expected.Z) > Tolerance || Lot.Drop != 0.0 || Lot.DropX != 0.0 || Lot.DropY != 0.0;
		if (!bOff) continue;
		if (Off++ < 4)
		{
			const FString Wanted = bKnown ? FString::Printf(TEXT("base %.2f, front %.2f to %.2f"), Expected.X, Expected.Y, Expected.Z) : FString(TEXT("nothing known"));
			Test.AddInfo(FString::Printf(TEXT("%s: plot %llx at (%.0f, %.0f), %.0f by %.0f cm: base %.2f, front %.2f to %.2f, drop %.2f; expected %s"), What, Lot.Id, Lot.Centre.X,
				Lot.Centre.Y, Lot.Width, Lot.Depth, Lot.Base, Lot.FrontHeightStart, Lot.FrontHeightEnd, Lot.Drop, *Wanted));
		}
	}
	return Off;
}

// The road library (else skipped, with a warning) and the switch at Value (else skipped, with a warning; no switch: failed). False: skipped,
// or failed.
bool CSCityLotsSeatTests_Begin(FAutomationTestBase& Test, const FCSCityLotsSeatTests_Switch& Switch, int32 Value)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		Test.AddWarning(Lib.Error + TEXT(" (skipped)"));
		return false;
	}
	if (!Test.TestNotNull(TEXT("CSCity.LotsSeatInDerive"), Switch.Var)) return false;
	if (!Switch.Coupled.Holds(Test)) return false;
	if (Switch.Is(Value)) return true;
	Test.AddWarning(FString::Printf(TEXT("CSCity.LotsSeatInDerive does not hold %d (set with a higher priority): skipped"), Value));
	return false;
}
}

// A street along +X at y = 0, 160 m long, every plot facing it, no terrain. Seated at rest, every plot stands as it was laid out (the road's
// height at its front's ends, half a metre under their middle). The road raised 1 m where it is, the edit not settled (the street's reslot still
// to come): every plot where it was (ids and shapes bit for bit), its front 1 m higher and its base with it, no drop. Lowered back: every plot
// as at first. The switch off (every plot derived again at the next build): as laid out, and the road raised again leaves them there.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsSeatFollowsRoadTest, "PCGPlugins.CSRoadNet.City.LotsSeatFollowsRoad",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsSeatFollowsRoadTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsSeatTests_Switch Switch(1);
	if (!CSCityLotsSeatTests_Begin(*this, Switch, 1)) return Switch.Var != nullptr;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsSeatTests_Network(World, TEXT("SM_CSCityLotsSeatFollowsRoad"), true, false, FString());
	if (!TestNotNull(TEXT("network"), Network)) return false;
	ACSRoadSplineActor* Road = CSCityLotsSeatTests_Road(World, Network, { FVector(0.0, 0.0, 0.0), FVector(16000.0, 0.0, 0.0) });
	if (!TestNotNull(TEXT("road"), Road)) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: plots (%d)"), Before.Num()), Before.Num() >= 16);
	const TMap<uint64, CSCity::FLot> Laid = CSCityLotsSeatTests_ById(Network->BaseLotsForTest());
	auto AsLaid = [&Laid](const CSCity::FLot& Lot, FVector& Out)
	{
		const CSCity::FLot* Base = Laid.Find(Lot.Id);
		if (!Base) return false;
		Out = FVector(Base->Base, Base->FrontHeightStart, Base->FrontHeightEnd);
		return true;
	};
	TestEqual(TEXT("built: plots seated otherwise than laid out"), CSCityLotsSeatTests_Off(*this, TEXT("built"), Before, 0.5, AsLaid), 0);

	// Raised 1 m, the edit not settled.
	CSCityLotsSeatTests_Place(Road, { FVector(0.0, 0.0, 100.0), FVector(16000.0, 0.0, 100.0) });
	Network->Rebuild();
	TestEqual(TEXT("raised: error"), Network->LastError, FString());
	TestTrue(TEXT("raised: the edit not settled (the street's reslot to come)"), Network->IsReslotPendingForTest());
	const TArray<CSCity::FLot> Raised = Network->LotsForTest();
	FString Why;
	bool bSame = CSCityLotsSeatTests_SameShapes(Before, Raised, Why);
	TestTrue(FString::Printf(TEXT("raised: every plot where it was (%s)"), *Why), bSame);
	TestEqual(TEXT("raised: as many plots"), Raised.Num(), Before.Num());
	TestEqual(TEXT("raised: plots off the road's new height"), CSCityLotsSeatTests_Off(*this, TEXT("raised"), Raised, 0.5, [](const CSCity::FLot&, FVector& Out)
	{
		Out = FVector(50.0, 100.0, 100.0);
		return true;
	}), 0);

	// Lowered back: as at first.
	CSCityLotsSeatTests_Place(Road, { FVector(0.0, 0.0, 0.0), FVector(16000.0, 0.0, 0.0) });
	Network->Rebuild();
	TestEqual(TEXT("lowered: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Lowered = Network->LotsForTest();
	bSame = CSCityLotsSeatTests_SameShapes(Before, Lowered, Why);
	TestTrue(FString::Printf(TEXT("lowered: every plot where it was (%s)"), *Why), bSame);
	TestEqual(TEXT("lowered: as many plots"), Lowered.Num(), Before.Num());
	const TMap<uint64, CSCity::FLot> First = CSCityLotsSeatTests_ById(Before);
	TestEqual(TEXT("lowered: plots off where they stood at first"), CSCityLotsSeatTests_Off(*this, TEXT("lowered"), Lowered, 0.01, [&First](const CSCity::FLot& Lot, FVector& Out)
	{
		const CSCity::FLot* Was = First.Find(Lot.Id);
		if (!Was) return false;
		Out = FVector(Was->Base, Was->FrontHeightStart, Was->FrontHeightEnd);
		return true;
	}), 0);

	// The switch off: as laid out, whatever the road does.
	if (!Switch.Set(0))
	{
		AddWarning(TEXT("CSCity.LotsSeatInDerive does not hold 0 (set with a higher priority): the switch off not looked at"));
		return true;
	}
	Network->Rebuild();
	TestEqual(TEXT("off: error"), Network->LastError, FString());
	TestEqual(TEXT("off: plots otherwise than laid out"), CSCityLotsSeatTests_Off(*this, TEXT("off"), Network->LotsForTest(), 0.001, AsLaid), 0);
	CSCityLotsSeatTests_Place(Road, { FVector(0.0, 0.0, 100.0), FVector(16000.0, 0.0, 100.0) });
	Network->Rebuild();
	TestEqual(TEXT("off, raised: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> OffRaised = Network->LotsForTest();
	bSame = CSCityLotsSeatTests_SameShapes(Before, OffRaised, Why);
	TestTrue(FString::Printf(TEXT("off, raised: every plot where it was (%s)"), *Why), bSame);
	TestEqual(TEXT("off, raised: plots otherwise than laid out"), CSCityLotsSeatTests_Off(*this, TEXT("off, raised"), OffRaised, 0.001, AsLaid), 0);
	return true;
}

// A street along +X at y = 0 over a terrain flat at 0 (the snapshot's), the street's reslot off (it would lay the street out again by the
// layout's own rule). Every plot seated on it as laid out (the road's height at its front's ends, half a metre into the ground under its
// lowest corner). The road raised 2.5 m where it is: every plot where it was, its front on the road, its base where it was. Raised 4 m (no
// bridge: under 8 m only its sides are raised, which the road map does not flag): more than 3 m over the ground under every plot facing it,
// none of them stands. Lowered back: every plot as at first. The switch off and the road 4 m up again: every plot stands, as laid out.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsSeatSteepTest, "PCGPlugins.CSRoadNet.City.LotsSeatSteep",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsSeatSteepTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsSeatTests_Switch Switch(1);
	if (!CSCityLotsSeatTests_Begin(*this, Switch, 1)) return Switch.Var != nullptr;
	CSRoad::FSavedTerrain Terrain;
	const FString Snapshot = CSCityLotsSeatTests_Snapshot(TEXT("Flat"), [](double, double) { return 0.0; }, Terrain);
	if (!TestFalse(TEXT("the terrain's snapshot written"), Snapshot.IsEmpty())) return false;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsSeatTests_Network(World, TEXT("SM_CSCityLotsSeatSteep"), false, false, Snapshot);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	ACSRoadSplineActor* Road = CSCityLotsSeatTests_Road(World, Network, { FVector(-8000.0, 0.0, 0.0), FVector(8000.0, 0.0, 0.0) });
	if (!TestNotNull(TEXT("road"), Road)) return false;
	auto At = [Network, Road](double Z)
	{
		CSCityLotsSeatTests_Place(Road, { FVector(-8000.0, 0.0, Z), FVector(8000.0, 0.0, Z) });
		Network->Rebuild();
	};
	auto OnRoad = [](double Z)
	{
		return [Z](const CSCity::FLot&, FVector& Out)
		{
			Out = FVector(-50.0, Z, Z);
			return true;
		};
	};
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: plots (%d)"), Before.Num()), Before.Num() >= 16);
	TestEqual(TEXT("built: plots off the road and the ground"), CSCityLotsSeatTests_Off(*this, TEXT("built"), Before, 0.5, OnRoad(0.0)), 0);

	// 2.5 m up: every plot stands, its front on the road.
	At(250.0);
	TestEqual(TEXT("2.5 m up: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Up = Network->LotsForTest();
	FString Why;
	bool bSame = CSCityLotsSeatTests_SameShapes(Before, Up, Why);
	TestTrue(FString::Printf(TEXT("2.5 m up: every plot where it was (%s)"), *Why), bSame);
	TestEqual(TEXT("2.5 m up: as many plots"), Up.Num(), Before.Num());
	TestEqual(TEXT("2.5 m up: plots off the road and the ground"), CSCityLotsSeatTests_Off(*this, TEXT("2.5 m up"), Up, 0.5, OnRoad(250.0)), 0);

	// 4 m up: none stands.
	At(400.0);
	TestEqual(TEXT("4 m up: error"), Network->LastError, FString());
	TestEqual(TEXT("4 m up: plots standing"), Network->LotsForTest().Num(), 0);

	// Lowered back: as at first.
	At(0.0);
	TestEqual(TEXT("lowered: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Back = Network->LotsForTest();
	bSame = CSCityLotsSeatTests_SameShapes(Before, Back, Why);
	TestTrue(FString::Printf(TEXT("lowered: every plot where it was (%s)"), *Why), bSame);
	TestEqual(TEXT("lowered: as many plots"), Back.Num(), Before.Num());
	TestEqual(TEXT("lowered: plots off the road and the ground"), CSCityLotsSeatTests_Off(*this, TEXT("lowered"), Back, 0.5, OnRoad(0.0)), 0);

	// The switch off, 4 m up: every plot stands as laid out.
	if (!Switch.Set(0))
	{
		AddWarning(TEXT("CSCity.LotsSeatInDerive does not hold 0 (set with a higher priority): the switch off not looked at"));
		return true;
	}
	At(400.0);
	TestEqual(TEXT("off, 4 m up: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> OffUp = Network->LotsForTest();
	bSame = CSCityLotsSeatTests_SameShapes(Before, OffUp, Why);
	TestTrue(FString::Printf(TEXT("off, 4 m up: every plot where it was (%s)"), *Why), bSame);
	TestEqual(TEXT("off, 4 m up: as many plots"), OffUp.Num(), Before.Num());
	TestEqual(TEXT("off, 4 m up: plots otherwise than laid out"), CSCityLotsSeatTests_Off(*this, TEXT("off, 4 m up"), OffUp, 0.5, OnRoad(0.0)), 0);
	return true;
}

// A street A along +X from the origin, 160 m long, at 0, no terrain. Then a road B from the west and one C to the north, each drawn ending
// where A starts but 60 cm higher (within the network's snap distance): the three share a node there, at B's end (B's points sort first), and
// A's start is pulled up to it, A's spline untouched (its anchors as they were: no reslot of its own; B and C have no plots until edits settle,
// which is not asked for here). Every plot stands on A as the road map now has it: its front's ends at the centre curve's height at their feet
// on the road it faces, its base half a metre under their middle (within 1 cm; 5 cm with an end within 15 m of the node, where a column may
// face B's or C's chord's end, at the node's height); the plots near the node rose.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsSeatJunctionTest, "PCGPlugins.CSRoadNet.City.LotsSeatJunction",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsSeatJunctionTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsSeatTests_Switch Switch(1);
	if (!CSCityLotsSeatTests_Begin(*this, Switch, 1)) return Switch.Var != nullptr;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsSeatTests_Network(World, TEXT("SM_CSCityLotsSeatJunction"), true, false, FString());
	if (!TestNotNull(TEXT("network"), Network)) return false;
	if (!TestNotNull(TEXT("street"), CSCityLotsSeatTests_Road(World, Network, { FVector(0.0, 0.0, 0.0), FVector(16000.0, 0.0, 0.0) }))) return false;
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> Before = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("built: plots (%d)"), Before.Num()), Before.Num() >= 16);
	TestEqual(TEXT("built: plots off the road"), CSCityLotsSeatTests_Off(*this, TEXT("built"), Before, 0.5, [](const CSCity::FLot&, FVector& Out)
	{
		Out = FVector(-50.0, 0.0, 0.0);
		return true;
	}), 0);

	// B and C, ending 60 cm over A's start.
	if (!TestNotNull(TEXT("road from the west"), CSCityLotsSeatTests_Road(World, Network, { FVector(-16000.0, 0.0, 60.0), FVector(0.0, 0.0, 60.0) }))) return false;
	if (!TestNotNull(TEXT("road to the north"), CSCityLotsSeatTests_Road(World, Network, { FVector(0.0, 0.0, 60.0), FVector(0.0, 12000.0, 60.0) }))) return false;
	Network->Rebuild();
	TestEqual(TEXT("joined: error"), Network->LastError, FString());
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("road map"), Map)) return false;
	TestTrue(TEXT("joined: the road map's mirror caught up"), Map->CatchUpMirror());
	const CSRoad::FRoadMapMirror& Mirror = Map->GetMirror();
	double Start = 0.0;
	const bool bStart = CSCityLotsSeatTests_RoadZ(Mirror, FVector2D(50.0, 1000.0), FVector2D(0.0, -1.0), Start);
	TestTrue(FString::Printf(TEXT("joined: the street's start pulled up to the node (%.2f cm)"), Start), bStart && FMath::Abs(Start - 60.0) < 1.0);

	const TArray<CSCity::FLot> After = Network->LotsForTest();
	TestTrue(FString::Printf(TEXT("joined: plots (%d)"), After.Num()), After.Num() >= 12);
	auto OnMap = [&Mirror](const CSCity::FLot& Lot, FVector& Out)
	{
		FVector2D A;
		FVector2D B;
		CSCityLotsSeatTests_Ends(Lot, A, B);
		const FVector2D Front = Lot.Front.GetSafeNormal();
		double ZA = 0.0;
		double ZB = 0.0;
		if (!CSCityLotsSeatTests_RoadZ(Mirror, A, Front, ZA) || !CSCityLotsSeatTests_RoadZ(Mirror, B, Front, ZB)) return false;
		Out = FVector(0.5 * (ZA + ZB) - 50.0, ZA, ZB);
		return true;
	};
	auto NearNode = [](const CSCity::FLot& Lot)
	{
		FVector2D A;
		FVector2D B;
		CSCityLotsSeatTests_Ends(Lot, A, B);
		return FMath::Min(A.Size(), B.Size()) < 1500.0;
	};
	const TArray<CSCity::FLot> Near = After.FilterByPredicate(NearNode);
	const TArray<CSCity::FLot> Far = After.FilterByPredicate([&NearNode](const CSCity::FLot& Lot) { return !NearNode(Lot); });
	TestEqual(TEXT("joined: plots off the street's surface"), CSCityLotsSeatTests_Off(*this, TEXT("joined"), Far, 1.0, OnMap), 0);
	TestEqual(TEXT("joined: plots by the node off the street's surface"), CSCityLotsSeatTests_Off(*this, TEXT("joined, by the node"), Near, 5.0, OnMap), 0);
	const TMap<uint64, CSCity::FLot> First = CSCityLotsSeatTests_ById(Before);
	int32 Rose = 0;
	for (const CSCity::FLot& Lot : After)
	{
		const CSCity::FLot* Was = First.Find(Lot.Id);
		if (Was && FMath::Max(Lot.FrontHeightStart - Was->FrontHeightStart, Lot.FrontHeightEnd - Was->FrontHeightEnd) >= 20.0) Rose++;
	}
	TestTrue(FString::Printf(TEXT("joined: plots that rose 20 cm or more (%d)"), Rose), Rose >= 4);
	return true;
}

// The interior layer (straight rows along +X, their fronts across them) round a street along +Y at x = -60 m, over a terrain flat where x < 0
// and rising 30 cm a metre past it: an interior plot there (16 m wide at most) has its corners' ground up to 4.8 m apart, but only half that
// from the ground under its slot's middle, which the layout keeps. The switch off: those plots stand as laid out. On (every plot derived again
// at the next build): an interior plot whose corners' ground spans more than 3 m does not stand (the user's ruling of 2026-12-08; 5 cm spared
// either way), the rest stand where they were (shapes bit for bit), half a metre under their lowest corner's ground, their fronts' ends on the
// ground there, no drop; the street's plots (flat ground) all stand where they were, on the road and half a metre into the ground.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsSeatSlopeTest, "PCGPlugins.CSRoadNet.City.LotsSeatSlope",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsSeatSlopeTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsSeatTests_Switch Switch(0);
	if (!CSCityLotsSeatTests_Begin(*this, Switch, 0)) return Switch.Var != nullptr;
	CSRoad::FSavedTerrain Terrain;
	const FString Snapshot = CSCityLotsSeatTests_Snapshot(TEXT("Slope"), [](double X, double) { return X > 0.0 ? 0.3 * X : 0.0; }, Terrain);
	if (!TestFalse(TEXT("the terrain's snapshot written"), Snapshot.IsEmpty())) return false;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = CSCityLotsSeatTests_Network(World, TEXT("SM_CSCityLotsSeatSlope"), false, true, Snapshot);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	if (!TestNotNull(TEXT("street"), CSCityLotsSeatTests_Road(World, Network, { FVector(-6000.0, -8000.0, 0.0), FVector(-6000.0, 8000.0, 0.0) }))) return false;
	Network->Rebuild();
	TestEqual(TEXT("off: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> InteriorOff = Network->InteriorLotsForTest(false);
	const TSet<uint64> InteriorIds = CSCityLotsSeatTests_Ids(InteriorOff);
	const TArray<CSCity::FLot> StreetOff = Network->LotsForTest().FilterByPredicate([&InteriorIds](const CSCity::FLot& Lot) { return !InteriorIds.Contains(Lot.Id); });
	TestTrue(FString::Printf(TEXT("off: street plots (%d)"), StreetOff.Num()), StreetOff.Num() >= 8);
	auto Spread = [&Terrain](const CSCity::FLot& Lot)
	{
		const FVector2D Under = CSCityLotsSeatTests_Under(Terrain, Lot);
		return Under.Y - Under.X;
	};
	int32 Steep = 0;
	int32 Gentle = 0;
	for (const CSCity::FLot& Lot : InteriorOff)
	{
		const double Span = Spread(Lot);
		if (Span > 305.0) Steep++;
		else if (Span < 295.0) Gentle++;
	}
	TestTrue(FString::Printf(TEXT("off: interior plots whose corners' ground spans more than 3 m (%d)"), Steep), Steep >= 4);
	TestTrue(FString::Printf(TEXT("off: interior plots whose corners' ground spans less (%d)"), Gentle), Gentle >= 4);

	// On: every plot derived again.
	if (!Switch.Set(1))
	{
		AddWarning(TEXT("CSCity.LotsSeatInDerive does not hold 1 (set with a higher priority): the seat not looked at"));
		return true;
	}
	Network->Rebuild();
	TestEqual(TEXT("on: error"), Network->LastError, FString());
	const TArray<CSCity::FLot> InteriorOn = Network->InteriorLotsForTest(false);
	FString Why;
	bool bSame = CSCityLotsSeatTests_SameShapes(InteriorOn, InteriorOff, Why);
	TestTrue(FString::Printf(TEXT("on: every interior plot one there was, where it was (%s)"), *Why), bSame);
	const TSet<uint64> Standing = CSCityLotsSeatTests_Ids(InteriorOn);
	int32 SteepStanding = 0;
	int32 GentleGone = 0;
	for (const CSCity::FLot& Lot : InteriorOff)
	{
		const double Span = Spread(Lot);
		const bool bStands = Standing.Contains(Lot.Id);
		if (Span > 305.0 && bStands && SteepStanding++ < 4) AddInfo(FString::Printf(TEXT("on: interior plot %llx at (%.0f, %.0f), its corners' ground %.1f cm apart, stands"), Lot.Id, Lot.Centre.X, Lot.Centre.Y, Span));
		if (Span < 295.0 && !bStands && GentleGone++ < 4) AddInfo(FString::Printf(TEXT("on: interior plot %llx at (%.0f, %.0f), its corners' ground %.1f cm apart, gone"), Lot.Id, Lot.Centre.X, Lot.Centre.Y, Span));
	}
	TestEqual(TEXT("on: interior plots standing whose corners' ground spans more than 3 m"), SteepStanding, 0);
	TestEqual(TEXT("on: interior plots gone whose corners' ground spans less"), GentleGone, 0);
	TestEqual(TEXT("on: interior plots off the ground"), CSCityLotsSeatTests_Off(*this, TEXT("on, interior"), InteriorOn, 1.0, [&Terrain](const CSCity::FLot& Lot, FVector& Out)
	{
		FVector2D A;
		FVector2D B;
		CSCityLotsSeatTests_Ends(Lot, A, B);
		Out = FVector(CSCityLotsSeatTests_Under(Terrain, Lot).X - 50.0, CSCityLotsSeatTests_Ground(Terrain, A), CSCityLotsSeatTests_Ground(Terrain, B));
		return true;
	}), 0);
	const TArray<CSCity::FLot> StreetOn = Network->LotsForTest().FilterByPredicate([&InteriorIds](const CSCity::FLot& Lot) { return !InteriorIds.Contains(Lot.Id); });
	bSame = CSCityLotsSeatTests_SameShapes(StreetOff, StreetOn, Why);
	TestTrue(FString::Printf(TEXT("on: every street plot where it was (%s)"), *Why), bSame);
	TestEqual(TEXT("on: as many street plots"), StreetOn.Num(), StreetOff.Num());
	TestEqual(TEXT("on: street plots off the road and the ground"), CSCityLotsSeatTests_Off(*this, TEXT("on, street"), StreetOn, 0.5, [](const CSCity::FLot&, FVector& Out)
	{
		Out = FVector(-50.0, 0.0, 0.0);
		return true;
	}), 0);
	return true;
}

#endif
