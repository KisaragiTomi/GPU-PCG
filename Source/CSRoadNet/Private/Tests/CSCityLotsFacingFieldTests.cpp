// CityEditGpu wave 12 D3 (CSCityLotsInterior.h, the facing layer; Saved/CityEditGpu_Wave12/D/design.md 9, the user's answers 2, 3 and 11 of
// 2026-12-08): the interior layer laid out along the facing map in the world's 256 m tiles, and laid out again in part where the building
// maps change. A street along +X at y = 0, 160 m long, on a network at the world's origin (its frame's origin too), as the plots' other tests
// (CSCityLotsInteriorTests.cpp); the base coupled to the roads (CSCity.LotsBaseDecoupled 0), its interior layer on (Lots.bInterior) over the
// 64 m cells within Lots.InteriorReach of the street (squares about its points, a quarter cell more: InteriorRegionAround; with 300 m, x from
// -320 to 512 m, y from -320 to 320 m, the tiles x -2..2, y -2..1), laid out as the facing layer (CSCity.LotsFacingField 1): both switches
// set by code for each test and put back after (one set with a higher priority, as the console's, skips the test with a warning). The
// engine's cube as every building (no kit); plots InteriorDepth 18 m deep, a Gap of 2 m, a frontage of 16 m. Unpainted with FieldAngle 0
// every tile faces +y: its lines run along x at y = (k + 1/2) 20 m, each one's plots south of it, their fronts 1.33 m back from it (two
// thirds of a Gap less a third of a centimetre), in 16 m slots along 256 m pieces from the world's origin (a tile owns the pieces whose
// middles lie in it). A row of the base is a candidate's address: the interior layer's rows come first, a tile's place times its anchors
// and their room on.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFieldActor.h"
#include "CSCityFieldBuildingMaps.h"
#include "CSCityLayout.h"
#include "CSCityLotsGpu.h"
#include "CSCityLotsInterior.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace
{
constexpr double CSCityLotsFacingFieldTests_Length = 16000.0;

// The switches each test sets (the facing layer on; the base coupled to the roads, its interior layer Lots.bInterior's), put back after.
class FCSCityLotsFacingFieldTests_Pin
{
public:
	FCSCityLotsFacingFieldTests_Pin()
	{
		Pin(TEXT("CSCity.LotsFacingField"), 1);
		Pin(TEXT("CSCity.LotsBaseDecoupled"), 0);
	}
	~FCSCityLotsFacingFieldTests_Pin()
	{
		for (const FPin& One : Pins) One.Var->Set(One.Was, ECVF_SetByCode);
	}
	FCSCityLotsFacingFieldTests_Pin(const FCSCityLotsFacingFieldTests_Pin&) = delete;
	FCSCityLotsFacingFieldTests_Pin& operator=(const FCSCityLotsFacingFieldTests_Pin&) = delete;

	// Whether both are there (else an error) and hold what was set (else a warning: one set with a higher priority, as the console's, stays);
	// false: the test is skipped.
	bool Holds(FAutomationTestBase& Test) const
	{
		if (Pins.Num() < 2)
		{
			Test.AddError(TEXT("CSCity.LotsFacingField or CSCity.LotsBaseDecoupled is missing"));
			return false;
		}
		for (const FPin& One : Pins)
		{
			if (One.Var->GetInt() == One.Want) continue;
			Test.AddWarning(FString::Printf(TEXT("%s does not hold %d (set with a higher priority): skipped"), One.Name, One.Want));
			return false;
		}
		return true;
	}

private:
	struct FPin
	{
		const TCHAR* Name = nullptr;
		IConsoleVariable* Var = nullptr;
		int32 Was = 0;
		int32 Want = 0;
	};
	TArray<FPin, TInlineAllocator<2>> Pins;

	void Pin(const TCHAR* Name, int32 Want)
	{
		IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Name);
		if (!Var) return;
		Pins.Add({ Name, Var, Var->GetInt(), Want });
		Var->Set(Want, ECVF_SetByCode);
	}
};

// The switches holding and the road library loaded (else skipped with a warning, or failed with an error).
bool CSCityLotsFacingFieldTests_Begin(FAutomationTestBase& Test, const FCSCityLotsFacingFieldTests_Pin& Pin)
{
	if (!Pin.Holds(Test)) return false;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (Lib.bLoaded) return true;
	Test.AddWarning(Lib.Error + TEXT(" (skipped)"));
	return false;
}

// The engine's cube with Nanite on, so that the plots are drawn as instances with no kit's passes.
UStaticMesh* CSCityLotsFacingFieldTests_Cube(const TCHAR* Name)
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

// A test's level: the field, and a network over the street building its batch buildings in 64 m tiles, every plot built (no vacancy), the base
// as it was laid out (no reslot), its interior layer within Reach m of the street, its unpainted facing FieldAngle + 90 degrees, no plot under
// MinWidth m; built once.
struct FCSCityLotsFacingFieldTests_Scene
{
	ACSCityFieldActor* Field = nullptr;
	ACSRoadNetworkActor* Network = nullptr;
};

bool CSCityLotsFacingFieldTests_Make(FAutomationTestBase& Test, const TCHAR* Mesh, float Reach, float FieldAngle, float MinWidth, FCSCityLotsFacingFieldTests_Scene& Out)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("editor world"), World)) return false;
	Out.Field = World->SpawnActor<ACSCityFieldActor>();
	if (!Test.TestNotNull(TEXT("field"), Out.Field)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!Test.TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->TileSize = 64.0f;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->bBatchBuildings = true;
	Network->bBuildGround = false;
	Network->Lots.MinWidth = MinWidth;
	Network->Lots.Vacancy = 0.0f;
	Network->Lots.Setback = 3.0f;
	Network->Lots.bReslot = false;
	Network->Lots.bInterior = true;
	Network->Lots.InteriorReach = Reach;
	Network->Lots.FieldAngle = FieldAngle;
	if (UStaticMesh* House = CSCityLotsFacingFieldTests_Cube(Mesh)) Network->BuildingMeshes = { House };
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!Test.TestNotNull(TEXT("street"), Road)) return false;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = TEXT("Small Road");
	Road->Spline->SetSplinePoints({ FVector::ZeroVector, FVector(CSCityLotsFacingFieldTests_Length, 0.0, 0.0) }, ESplineCoordinateSpace::Local);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	Network->Rebuild();
	Test.TestEqual(TEXT("built: error"), Network->LastError, FString());
	Test.TestEqual(TEXT("built: the base laid out once"), Network->LotBasesForTest(), 1);
	Out.Network = Network;
	return true;
}

// The facing layer's measures as PackFacingInteriorLayout takes them (cm): the Gap, its plots' depth, its lines' spacing (as the GPU has it, a
// float), its plots' fronts' setback off their lines, an unpainted slot's pitch.
struct FCSCityLotsFacingFieldTests_Measures
{
	double Gap = 0.0;
	double Depth = 0.0;
	double Spacing = 0.0;
	double Setback = 0.0;
	double Pitch = 0.0;

	explicit FCSCityLotsFacingFieldTests_Measures(const ACSRoadNetworkActor& Network)
	{
		Gap = double(Network.Lots.Gap) * 100.0;
		Depth = FMath::Max(double(FMath::Max(Network.Lots.InteriorDepth, 2.0f)) * 100.0, 200.0);
		Spacing = double(float(Depth + Gap));
		Setback = FMath::Max((2.0 * Gap - 1.0) / 3.0, 0.0);
		Pitch = double(Network.Lots.Frontage) * 100.0;
	}
};

// The interior layer's plots as the base has them (read back: waits for the GPU), by row.
TMap<int32, CSCity::FLot> CSCityLotsFacingFieldTests_Rows(const ACSRoadNetworkActor& Network)
{
	TMap<int32, CSCity::FLot> Out;
	const CSCity::FLotsGpu* Gpu = Network.CurrentLotsGpu();
	if (!Gpu) return Out;
	TArray<int32> Rows;
	TArray<CSCity::FLot> Lots = Gpu->ReadBaseForTest(Gpu->NumInteriorRows(), &Rows);
	for (int32 I = 0; I < Lots.Num() && I < Rows.Num(); I++) Out.Add(Rows[I], MoveTemp(Lots[I]));
	return Out;
}

// The facing layer the base was laid out with (none: not valid), held so that it outlives the base, and its anchors' room (each one's addresses).
TSharedPtr<const CSCity::FFacingInteriorLayout> CSCityLotsFacingFieldTests_Facing(const ACSRoadNetworkActor& Network, uint32& OutRoom)
{
	const CSCity::FLotsGpu* Gpu = Network.CurrentLotsGpu();
	const CSCity::FInteriorLayout* Interior = Gpu ? Gpu->InteriorForTest() : nullptr;
	OutRoom = Interior ? Interior->Room : 0u;
	return Interior ? Interior->Facing : nullptr;
}

// The world tile (256 m) whose anchors a row is of: its place's (MIN_int32 both ways: none).
FIntPoint CSCityLotsFacingFieldTests_TileOf(const CSCity::FFacingInteriorLayout& Facing, uint32 Room, int32 Row)
{
	const int64 PerPlace = int64(Facing.PerTile) * int64(Room);
	const int64 Place = PerPlace > 0 && Row >= 0 ? int64(Row) / PerPlace : -1;
	if (Place < 0 || Place >= int64(Facing.Tiles.Num())) return FIntPoint(MIN_int32, MIN_int32);
	const FIntVector4& Tile = Facing.Tiles[int32(Place)];
	return FIntPoint(Tile.X, Tile.Y);
}

// What the box tool is given to paint the cells of Box exactly (its corners on whole 4 m cells: the tool takes the cells its corners are in,
// both of them).
FBox2D CSCityLotsFacingFieldTests_Told(const FBox2D& Box)
{
	return FBox2D(Box.Min, Box.Max - FVector2D(10.0));
}

// The tiles a stroke the box tool was given Told for traces again: those FacingRelayoutTiles takes first for the box the field tells the
// networks (a cell more all round, ACSCityFieldActor::Changed).
TSet<FIntPoint> CSCityLotsFacingFieldTests_Traced(const CSCity::FFacingInteriorLayout& Facing, const FBox2D& Told)
{
	const FBox2D Box = Told.ExpandBy(ACSCityFieldActor::CellCm);
	TArray<uint32> List;
	uint32 Traced = 0;
	uint32 Resolved = 0;
	CSCity::FacingRelayoutTiles(Facing, MakeArrayView(&Box, 1), List, Traced, Resolved);
	TSet<FIntPoint> Out;
	for (uint32 I = 0; I < Traced && I < uint32(List.Num()); I++)
	{
		const FIntVector4& Tile = Facing.Tiles[int32(List[I])];
		Out.Add(FIntPoint(Tile.X, Tile.Y));
	}
	return Out;
}

// How many rings of tiles round the nearest of Traced a tile lies (MAX_int32: none, or no tile).
int32 CSCityLotsFacingFieldTests_Rings(const FIntPoint& Tile, const TSet<FIntPoint>& Traced)
{
	if (Tile.X == MIN_int32) return MAX_int32;
	int32 Best = MAX_int32;
	for (const FIntPoint& One : Traced) Best = FMath::Min(Best, FMath::Max(FMath::Abs(Tile.X - One.X), FMath::Abs(Tile.Y - One.Y)));
	return Best;
}

// The line a plot of the facing layer stands on, D the way its tile faces: k, the line (k + 1/2) Spacing along D from the origin (its plots'
// fronts Setback back from it). Taken from its front's middle, rounded: a bent line's plots stay well within half a spacing of where it was.
int32 CSCityLotsFacingFieldTests_Line(const CSCity::FLot& Lot, const FVector2D& D, const FCSCityLotsFacingFieldTests_Measures& Measures)
{
	const FVector2D Front = Lot.Front.GetSafeNormal();
	return FMath::RoundToInt32(((Lot.Centre + Front * (Lot.Depth * 0.5)).Dot(D) + Measures.Setback) / Measures.Spacing - 0.5);
}

// Two plots the same bit for bit.
bool CSCityLotsFacingFieldTests_SameLot(const CSCity::FLot& L, const CSCity::FLot& R)
{
	return L.Id == R.Id && L.Corners == R.Corners && L.Centre == R.Centre && L.Front == R.Front && L.Width == R.Width && L.Depth == R.Depth && L.Base == R.Base
		&& L.Height == R.Height && L.FrontHeightStart == R.FrontHeightStart && L.FrontHeightEnd == R.FrontHeightEnd && L.FrontRoom == R.FrontRoom && L.Drop == R.Drop
		&& L.DropX == R.DropX && L.DropY == R.DropY;
}

// What differs first between two plots, with both values (for a message).
FString CSCityLotsFacingFieldTests_Diff(const CSCity::FLot& L, const CSCity::FLot& R)
{
	if (L.Id != R.Id) return FString::Printf(TEXT("id %llx against %llx"), L.Id, R.Id);
	if (L.Corners != R.Corners)
	{
		for (int32 I = 0; I < FMath::Min(L.Corners.Num(), R.Corners.Num()); I++)
		{
			if (L.Corners[I] == R.Corners[I]) continue;
			return FString::Printf(TEXT("corner %d (%.6f, %.6f) against (%.6f, %.6f)"), I, L.Corners[I].X, L.Corners[I].Y, R.Corners[I].X, R.Corners[I].Y);
		}
		return FString::Printf(TEXT("%d corners against %d"), L.Corners.Num(), R.Corners.Num());
	}
	auto Field = [](const TCHAR* Name, double A, double B) { return A != B ? FString::Printf(TEXT("%s %.6f against %.6f"), Name, A, B) : FString(); };
	const FString Fields[] = { Field(TEXT("centre x"), L.Centre.X, R.Centre.X), Field(TEXT("centre y"), L.Centre.Y, R.Centre.Y), Field(TEXT("front x"), L.Front.X, R.Front.X),
		Field(TEXT("front y"), L.Front.Y, R.Front.Y), Field(TEXT("width"), L.Width, R.Width), Field(TEXT("depth"), L.Depth, R.Depth), Field(TEXT("base"), L.Base, R.Base),
		Field(TEXT("height"), L.Height, R.Height), Field(TEXT("front height start"), L.FrontHeightStart, R.FrontHeightStart), Field(TEXT("front height end"), L.FrontHeightEnd, R.FrontHeightEnd),
		Field(TEXT("front room"), L.FrontRoom, R.FrontRoom), Field(TEXT("drop"), L.Drop, R.Drop), Field(TEXT("drop x"), L.DropX, R.DropX), Field(TEXT("drop y"), L.DropY, R.DropY) };
	for (const FString& Why : Fields) if (!Why.IsEmpty()) return Why;
	return FString(TEXT("nothing"));
}

// The plots by id, then by where they stand (two plots of one id come out in the same order either way).
TArray<CSCity::FLot> CSCityLotsFacingFieldTests_Sorted(TArray<CSCity::FLot> Lots)
{
	Lots.Sort([](const CSCity::FLot& A, const CSCity::FLot& B)
	{
		if (A.Id != B.Id) return A.Id < B.Id;
		if (A.Centre.X != B.Centre.X) return A.Centre.X < B.Centre.X;
		return A.Centre.Y < B.Centre.Y;
	});
	return Lots;
}

// Tests that two sets of plots are the same bit for bit, naming the first difference.
void CSCityLotsFacingFieldTests_Expect(FAutomationTestBase& Test, const TCHAR* What, const TArray<CSCity::FLot>& A, const TArray<CSCity::FLot>& B)
{
	const TArray<CSCity::FLot> L = CSCityLotsFacingFieldTests_Sorted(A);
	const TArray<CSCity::FLot> R = CSCityLotsFacingFieldTests_Sorted(B);
	FString Why;
	if (L.Num() != R.Num()) Why = FString::Printf(TEXT("%d plots against %d"), L.Num(), R.Num());
	for (int32 I = 0; Why.IsEmpty() && I < L.Num(); I++)
	{
		if (CSCityLotsFacingFieldTests_SameLot(L[I], R[I])) continue;
		Why = FString::Printf(TEXT("plot %llx at (%.0f, %.0f) differs: %s"), L[I].Id, L[I].Centre.X, L[I].Centre.Y, *CSCityLotsFacingFieldTests_Diff(L[I], R[I]));
	}
	Test.TestTrue(Why.IsEmpty() ? FString(What) : FString::Printf(TEXT("%s (%s)"), What, *Why), Why.IsEmpty());
}

// Whether two sets of rows hold the same plots bit for bit.
bool CSCityLotsFacingFieldTests_SameRows(const TMap<int32, CSCity::FLot>& A, const TMap<int32, CSCity::FLot>& B)
{
	if (A.Num() != B.Num()) return false;
	for (const TPair<int32, CSCity::FLot>& Pair : A)
	{
		const CSCity::FLot* Other = B.Find(Pair.Key);
		if (!Other || !CSCityLotsFacingFieldTests_SameLot(Pair.Value, *Other)) return false;
	}
	return true;
}

// Tests that the rows Keep picks hold the same plots in A and B bit for bit, naming the first few that do not; how many rows it looked at.
int32 CSCityLotsFacingFieldTests_ExpectRows(FAutomationTestBase& Test, const TCHAR* What, const TMap<int32, CSCity::FLot>& A, const TMap<int32, CSCity::FLot>& B,
	TFunctionRef<bool(int32)> Keep)
{
	TSet<int32> Rows;
	for (const TPair<int32, CSCity::FLot>& Pair : A) if (Keep(Pair.Key)) Rows.Add(Pair.Key);
	for (const TPair<int32, CSCity::FLot>& Pair : B) if (Keep(Pair.Key)) Rows.Add(Pair.Key);
	int32 Wrong = 0;
	for (const int32 Row : Rows)
	{
		const CSCity::FLot* L = A.Find(Row);
		const CSCity::FLot* R = B.Find(Row);
		if (L && R && CSCityLotsFacingFieldTests_SameLot(*L, *R)) continue;
		if (Wrong++ >= 4) continue;
		const FString Why = L && R ? FString::Printf(TEXT("plot %llx at (%.0f, %.0f): %s"), L->Id, L->Centre.X, L->Centre.Y, *CSCityLotsFacingFieldTests_Diff(*L, *R))
			: FString(L ? TEXT("lost its plot") : TEXT("has a plot it had not"));
		Test.AddError(FString::Printf(TEXT("%s: row %d %s"), What, Row, *Why));
	}
	Test.TestEqual(FString::Printf(TEXT("%s: rows not as they were"), What), Wrong, 0);
	return Rows.Num();
}

// The middle value of a list (0 with none).
double CSCityLotsFacingFieldTests_Median(TArray<double> Values)
{
	if (Values.Num() == 0) return 0.0;
	Values.Sort();
	return Values[Values.Num() / 2];
}

// The way a plot's front faces (degrees of yaw).
double CSCityLotsFacingFieldTests_Yaw(const CSCity::FLot& Lot)
{
	return FMath::RadiansToDegrees(FMath::Atan2(Lot.Front.Y, Lot.Front.X));
}

// The facing layer laid out straight, every tile facing Degrees (unpainted: Lots.FieldAngle + 90; or painted all one way on its 15 degree step):
// every slot of the world's grid (its lines (k + 1/2) Spacing along d from the origin, t d turned a right angle anticlockwise, its pieces 256 m
// along t from the origin, a pitch's slots from each piece's start) whose plot's middle lies within Within of the street has its plot there
// (5 cm), the pitch less a Gap wide, the depth deep, facing d; and no other plot stands within it: none is lost or doubled where the tiles meet.
void CSCityLotsFacingFieldTests_Grid(FAutomationTestBase& Test, const TCHAR* What, const ACSRoadNetworkActor& Network, const TMap<int32, CSCity::FLot>& Rows, double Degrees,
	double Within)
{
	const FCSCityLotsFacingFieldTests_Measures Measures(Network);
	const int32 Slots = FMath::RoundToInt32(CSCity::InteriorPieceCm / Measures.Pitch);
	const double Back = Measures.Setback + 0.5 * Measures.Depth;
	const double Radians = FMath::DegreesToRadians(Degrees);
	const FVector2D D(FMath::Cos(Radians), FMath::Sin(Radians));
	const FVector2D T(-D.Y, D.X);
	const FVector2D A(0.0, 0.0);
	const FVector2D B(CSCityLotsFacingFieldTests_Length, 0.0);
	auto Off = [&A, &B](const FVector2D& P) { return FVector2D::Distance(P, FMath::ClosestPointOnSegment2D(P, A, B)); };
	// The plots by where they stand (10 m cells), and the one nearest a point (within 5 cm).
	auto CellOf = [](const FVector2D& P) { return FIntPoint(FMath::FloorToInt32(P.X / 1000.0), FMath::FloorToInt32(P.Y / 1000.0)); };
	TMap<FIntPoint, TArray<const CSCity::FLot*>> Cells;
	for (const TPair<int32, CSCity::FLot>& Pair : Rows) Cells.FindOrAdd(CellOf(Pair.Value.Centre)).Add(&Pair.Value);
	auto Nearest = [&Cells, &CellOf](const FVector2D& P)
	{
		const CSCity::FLot* Best = nullptr;
		double BestDistance = 5.0;
		const FIntPoint Cell = CellOf(P);
		for (int32 Y = -1; Y <= 1; Y++)
		{
			for (int32 X = -1; X <= 1; X++)
			{
				const TArray<const CSCity::FLot*>* There = Cells.Find(Cell + FIntPoint(X, Y));
				if (!There) continue;
				for (const CSCity::FLot* Lot : *There)
				{
					const double Distance = FVector2D::Distance(Lot->Centre, P);
					if (Distance >= BestDistance) continue;
					BestDistance = Distance;
					Best = Lot;
				}
			}
		}
		return Best;
	};
	// The grid's lines and pieces over the box round the street's reach.
	double MinU = TNumericLimits<double>::Max();
	double MaxU = -TNumericLimits<double>::Max();
	double MinV = TNumericLimits<double>::Max();
	double MaxV = -TNumericLimits<double>::Max();
	for (const FVector2D& Corner : { FVector2D(-Within, -Within), FVector2D(CSCityLotsFacingFieldTests_Length + Within, -Within), FVector2D(-Within, Within),
		FVector2D(CSCityLotsFacingFieldTests_Length + Within, Within) })
	{
		MinU = FMath::Min(MinU, Corner.Dot(T));
		MaxU = FMath::Max(MaxU, Corner.Dot(T));
		MinV = FMath::Min(MinV, Corner.Dot(D));
		MaxV = FMath::Max(MaxV, Corner.Dot(D));
	}
	const int32 K0 = FMath::FloorToInt32((MinV + Back) / Measures.Spacing - 0.5) - 1;
	const int32 K1 = FMath::CeilToInt32((MaxV + Back) / Measures.Spacing - 0.5) + 1;
	const int32 J0 = FMath::FloorToInt32(MinU / CSCity::InteriorPieceCm) - 1;
	const int32 J1 = FMath::FloorToInt32(MaxU / CSCity::InteriorPieceCm) + 1;
	TSet<const CSCity::FLot*> Found;
	int32 Looked = 0;
	int32 Seams = 0;
	int32 Wrong = 0;
	for (int32 K = K0; K <= K1; K++)
	{
		for (int32 J = J0; J <= J1; J++)
		{
			for (int32 I = 0; I < Slots; I++)
			{
				const FVector2D P = T * (double(J) * CSCity::InteriorPieceCm + (double(I) + 0.5) * Measures.Pitch) + D * ((double(K) + 0.5) * Measures.Spacing - Back);
				if (Off(P) > Within) continue;
				Looked++;
				// Within 20 m of a tile's seam.
				const double InX = P.X - FMath::FloorToDouble(P.X / CSCity::InteriorFacingTileCm) * CSCity::InteriorFacingTileCm;
				const double InY = P.Y - FMath::FloorToDouble(P.Y / CSCity::InteriorFacingTileCm) * CSCity::InteriorFacingTileCm;
				Seams += FMath::Min(FMath::Min(InX, CSCity::InteriorFacingTileCm - InX), FMath::Min(InY, CSCity::InteriorFacingTileCm - InY)) < 2000.0 ? 1 : 0;
				const CSCity::FLot* Lot = Nearest(P);
				if (Lot) Found.Add(Lot);
				const bool bRight = Lot && FMath::Abs(Lot->Width - (Measures.Pitch - Measures.Gap)) < 1.0 && FMath::Abs(Lot->Depth - Measures.Depth) < 1.0
					&& Lot->Front.GetSafeNormal().Dot(D) > 1.0 - 1e-6;
				if (bRight || Wrong++ >= 4) continue;
				Test.AddError(FString::Printf(TEXT("%s: the slot of line %d, piece %d, %d at (%.1f, %.1f): %s"), What, K, J, I, P.X, P.Y, Lot
					? *FString::Printf(TEXT("plot %llx %.2f x %.2f facing (%.6f, %.6f)"), Lot->Id, Lot->Width, Lot->Depth, Lot->Front.X, Lot->Front.Y) : TEXT("no plot")));
			}
		}
	}
	// No plot well within the reach that stands on no slot of the grid.
	int32 Other = 0;
	for (const TPair<int32, CSCity::FLot>& Pair : Rows)
	{
		if (Found.Contains(&Pair.Value) || Off(Pair.Value.Centre) > Within - 10.0) continue;
		if (Other++ < 4) Test.AddError(FString::Printf(TEXT("%s: plot %llx at (%.1f, %.1f) on no slot of the grid"), What, Pair.Value.Id, Pair.Value.Centre.X, Pair.Value.Centre.Y));
	}
	Test.TestTrue(FString::Printf(TEXT("%s: the grid's slots looked at (%d, %d of them by a tile's seam)"), What, Looked, Seams), Looked >= 200 && Seams >= 20);
	Test.TestEqual(FString::Printf(TEXT("%s: the grid's slots without their plot as laid"), What), Wrong, 0);
	Test.TestEqual(FString::Printf(TEXT("%s: plots off the grid"), What), Other, 0);
}

// The density map's byte at the cell under a point (world cm) as the GPU holds the maps (read back; 0: not painted).
int32 CSCityLotsFacingFieldTests_DensityAt(const ACSCityFieldActor& Field, const FVector2D& Point)
{
	const TMap<FIntPoint, TArray<uint32>> Pages = CSCity::ReadBuildingMapsForTest(Field.GpuBuildingMaps());
	const int32 X = FMath::FloorToInt32(Point.X / ACSCityFieldActor::CellCm);
	const int32 Y = FMath::FloorToInt32(Point.Y / ACSCityFieldActor::CellCm);
	const TArray<uint32>* Words = Pages.Find(FIntPoint(X >> 4, Y >> 4));
	const int32 Index = (Y & 15) * CSCity::BuildingPageCells + (X & 15);
	return Words && Words->IsValidIndex(Index) ? int32((*Words)[Index] & 0xFFu) : 0;
}

// A box's corners, counter-clockwise.
CSCity::FPolygon CSCityLotsFacingFieldTests_Square(const FBox2D& Box)
{
	return { Box.Min, FVector2D(Box.Max.X, Box.Min.Y), Box.Max, FVector2D(Box.Min.X, Box.Max.Y) };
}
}

// The maps' bytes the facing layer reads (CSCityFieldBuildingMaps.h): a density below 0 is no-build (255), which reads back as -1; a density is
// kept in whole percent from 1 to 100, 0 or not a number taken off; a facing in 255 steps round the wheel from 1, below 0 taken off.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsFacingFieldNoBuildByteTest, "PCGPlugins.CSRoadNet.City.LotsFacingFieldNoBuildByte",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityLotsFacingFieldNoBuildByteTest::RunTest(const FString& Parameters)
{
	using CSCity::EBuildingMap;
	double NaN = 0.0;
	const uint64 NaNBits = 0x7FF8000000000000ull;
	FMemory::Memcpy(&NaN, &NaNBits, sizeof(NaN));
	TestEqual(TEXT("density -1: no-build"), int32(CSCity::BuildingMapByte(EBuildingMap::Density, -1.0)), int32(CSCity::BuildingNoBuild));
	TestEqual(TEXT("no-build: -1"), CSCity::BuildingMapValue(EBuildingMap::Density, CSCity::BuildingNoBuild), -1.0);
	TestEqual(TEXT("density 60"), int32(CSCity::BuildingMapByte(EBuildingMap::Density, 60.0)), 60);
	TestEqual(TEXT("density 60 back"), CSCity::BuildingMapValue(EBuildingMap::Density, 60), 60.0);
	TestEqual(TEXT("density 250: 100 at most"), int32(CSCity::BuildingMapByte(EBuildingMap::Density, 250.0)), 100);
	TestEqual(TEXT("density 0.3: 1 at least"), int32(CSCity::BuildingMapByte(EBuildingMap::Density, 0.3)), 1);
	TestEqual(TEXT("density 0: taken off"), int32(CSCity::BuildingMapByte(EBuildingMap::Density, 0.0)), 0);
	TestEqual(TEXT("density not a number: taken off"), int32(CSCity::BuildingMapByte(EBuildingMap::Density, NaN)), 0);
	TestEqual(TEXT("facing 45"), int32(CSCity::BuildingMapByte(EBuildingMap::Facing, 45.0)), 33);
	TestEqual(TEXT("facing 120"), int32(CSCity::BuildingMapByte(EBuildingMap::Facing, 120.0)), 86);
	TestEqual(TEXT("facing 120 back"), CSCity::BuildingMapValue(EBuildingMap::Facing, 86), 120.0, 1e-9);
	TestEqual(TEXT("facing -1: taken off"), int32(CSCity::BuildingMapByte(EBuildingMap::Facing, -1.0)), 0);
	return true;
}

// Seven strokes, each laid out again in part as it lands: a tile turned to another step (45 degrees over it), a line bent (110 degrees, too
// small to turn its tile), 75 degrees over a seam, sizes of 32 m, half the density, no-build, the seam's facing taken off. The base never laid
// out afresh, no candidate left out; then the Rebuild button lays all of it out afresh from the maps as they are: the interior layer row by
// row, the base and the plots the same bit for bit as the parts laid out again gave.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsFacingFieldPartialTest, "PCGPlugins.CSRoadNet.City.LotsFacingFieldPartial",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsFacingFieldPartialTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsFacingFieldTests_Pin Pin;
	if (!CSCityLotsFacingFieldTests_Begin(*this, Pin)) return true;
	FCSCityLotsFacingFieldTests_Scene Scene;
	if (!CSCityLotsFacingFieldTests_Make(*this, TEXT("SM_CSCityLotsFacingFieldPartial"), 300.0f, 0.0f, 4.0f, Scene)) return false;
	ACSCityFieldActor* Field = Scene.Field;
	ACSRoadNetworkActor* Network = Scene.Network;
	const CSCity::FLotsGpu* First = Network->CurrentLotsGpu();
	if (!TestNotNull(TEXT("built: the plots on the GPU"), First)) return false;
	const uint32 FirstSerial = First->BaseSerial();
	const TMap<int32, CSCity::FLot> Built = CSCityLotsFacingFieldTests_Rows(*Network);
	TestTrue(FString::Printf(TEXT("built: interior plots (%d)"), Built.Num()), Built.Num() >= 500);

	auto Stroke = [this, Field, Network](const TCHAR* What, TFunctionRef<void()> Paint)
	{
		Paint();
		Field->EnsureCpuCopy();
		Network->Rebuild();
		TestEqual(FString::Printf(TEXT("%s: error"), What), Network->LastError, FString());
		TestEqual(FString::Printf(TEXT("%s: nothing laid out afresh"), What), Network->LotBasesForTest(), 1);
	};
	auto Cells = [](double X0, double Y0, double X1, double Y1) { return CSCityLotsFacingFieldTests_Told(FBox2D(FVector2D(X0, Y0), FVector2D(X1, Y1))); };
	const FBox2D Turned = Cells(-27600.0, -2000.0, 2000.0, 27600.0);
	Stroke(TEXT("tile (-1, 0) turned to 45 degrees"), [&]() { Field->SetBuildingFacingInBox(Turned.Min, Turned.Max, 45.0f); });
	const FBox2D Bent = Cells(34000.0, 12000.0, 36400.0, 14000.0);
	Stroke(TEXT("lines bent by 110 degrees"), [&]() { Field->SetBuildingFacingInBox(Bent.Min, Bent.Max, 110.0f); });
	const FBox2D Seam = Cells(23600.0, -15200.0, 27600.0, -10800.0);
	Stroke(TEXT("75 degrees over a seam"), [&]() { Field->SetBuildingFacingInBox(Seam.Min, Seam.Max, 75.0f); });
	const FBox2D Sized = Cells(6000.0, -20000.0, 20000.0, -6000.0);
	Stroke(TEXT("sizes of 32 m"), [&]() { Field->SetBuildingSizeInBox(Sized.Min, Sized.Max, 32.0f); });
	const FBox2D Thinned = Cells(-20000.0, -20000.0, -10000.0, -12000.0);
	Stroke(TEXT("half the density"), [&]() { Field->SetBuildingDensityInBox(Thinned.Min, Thinned.Max, 50.0f); });
	const FBox2D Empty = Cells(10000.0, 15000.0, 16000.0, 21000.0);
	Stroke(TEXT("no-build"), [&]() { Field->SetBuildingDensityInBox(Empty.Min, Empty.Max, -1.0f); });
	Stroke(TEXT("the seam's facing taken off"), [&]() { Field->SetBuildingFacingInBox(Seam.Min, Seam.Max, -1.0f); });
	const FIntVector Relaid = Network->LotRelayoutsForTest();
	TestTrue(FString::Printf(TEXT("strokes: laid out again in part (%d times, %d rows)"), Relaid.X, Relaid.Y), Relaid.X >= 1 && Relaid.Y >= 1);
	TestEqual(TEXT("strokes: no candidate left out at a limit"), Relaid.Z, 0);
	TestTrue(TEXT("strokes: the same plots on the GPU"), Network->CurrentLotsGpu() && Network->CurrentLotsGpu()->BaseSerial() == FirstSerial);
	const TMap<int32, CSCity::FLot> Partial = CSCityLotsFacingFieldTests_Rows(*Network);
	const TArray<CSCity::FLot> PartialBase = Network->BaseLotsForTest();
	const TArray<CSCity::FLot> PartialPlots = Network->LotsForTest();
	TestFalse(TEXT("strokes: the interior layer changed"), CSCityLotsFacingFieldTests_SameRows(Partial, Built));

	// The Rebuild button: all of it laid out afresh from the maps as they are.
	Network->RebuildAndRelayout();
	TestEqual(TEXT("afresh: error"), Network->LastError, FString());
	TestEqual(TEXT("afresh: laid out afresh"), Network->LotBasesForTest(), 2);
	TestTrue(TEXT("afresh: a new base"), Network->CurrentLotsGpu() && Network->CurrentLotsGpu()->BaseSerial() != FirstSerial);
	TestEqual(TEXT("afresh: no candidate left out at a limit"), Network->LotRelayoutsForTest().Z, 0);
	const int32 Looked = CSCityLotsFacingFieldTests_ExpectRows(*this, TEXT("afresh: the interior layer row by row"), CSCityLotsFacingFieldTests_Rows(*Network), Partial,
		[](int32) { return true; });
	TestTrue(FString::Printf(TEXT("afresh: interior rows with plots (%d)"), Looked), Looked >= 500);
	CSCityLotsFacingFieldTests_Expect(*this, TEXT("afresh: the base the parts laid out again gave"), Network->BaseLotsForTest(), PartialBase);
	CSCityLotsFacingFieldTests_Expect(*this, TEXT("afresh: the plots the parts laid out again gave"), Network->LotsForTest(), PartialPlots);
	return true;
}

// FieldAngle 0, the interior within 300 m of the street (its tiles x -2..2, y -2..1). A stroke of 110 degrees (20 off the unpainted facing, too
// small to turn its tile) in tile (1, 0), 40 m and more off its seams: the rows of the tiles two rings and more round those it traces stay as
// they were bit for bit; in its tile only the lines whose points see it take other ids (their points' windows reach 22 m off it; taken here
// as those within 32 m), every other plot keeps its row and id, and every plot of a line not next to those stays as it was bit for bit (one
// whose back a bent line comes towards may come back shallower, its id kept). Then tile (1, -1) painted whole at 45 degrees (another step):
// its plots well inside it all face 45 degrees on other ids, and again the rows two rings and more round the tiles it traces stay as they were.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsFacingFieldLocalityTest, "PCGPlugins.CSRoadNet.City.LotsFacingFieldLocality",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsFacingFieldLocalityTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsFacingFieldTests_Pin Pin;
	if (!CSCityLotsFacingFieldTests_Begin(*this, Pin)) return true;
	FCSCityLotsFacingFieldTests_Scene Scene;
	if (!CSCityLotsFacingFieldTests_Make(*this, TEXT("SM_CSCityLotsFacingFieldLocality"), 300.0f, 0.0f, 4.0f, Scene)) return false;
	ACSCityFieldActor* Field = Scene.Field;
	ACSRoadNetworkActor* Network = Scene.Network;
	uint32 Room = 0;
	const TSharedPtr<const CSCity::FFacingInteriorLayout> Facing = CSCityLotsFacingFieldTests_Facing(*Network, Room);
	if (!TestTrue(TEXT("built: the facing layer"), Facing.IsValid())) return false;
	auto TileOf = [Facing, Room](int32 Row) { return CSCityLotsFacingFieldTests_TileOf(*Facing, Room, Row); };
	const FCSCityLotsFacingFieldTests_Measures Measures(*Network);
	const TMap<int32, CSCity::FLot> Before = CSCityLotsFacingFieldTests_Rows(*Network);
	TestTrue(FString::Printf(TEXT("built: interior plots (%d)"), Before.Num()), Before.Num() >= 500);

	// 110 degrees over the cells from (340, 120) to (364, 140) m.
	const FIntPoint BrushTile(1, 0);
	const FBox2D Brush(FVector2D(34000.0, 12000.0), FVector2D(36400.0, 14000.0));
	const FBox2D BrushTold = CSCityLotsFacingFieldTests_Told(Brush);
	Field->SetBuildingFacingInBox(BrushTold.Min, BrushTold.Max, 110.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("stroke: error"), Network->LastError, FString());
	TestEqual(TEXT("stroke: nothing laid out afresh"), Network->LotBasesForTest(), 1);
	const FIntVector Relaid = Network->LotRelayoutsForTest();
	TestTrue(FString::Printf(TEXT("stroke: laid out again in part (%d times, %d rows)"), Relaid.X, Relaid.Y), Relaid.X >= 1 && Relaid.Y >= 1);
	TestEqual(TEXT("stroke: no candidate left out at a limit"), Relaid.Z, 0);
	const TMap<int32, CSCity::FLot> After = CSCityLotsFacingFieldTests_Rows(*Network);
	const TSet<FIntPoint> Traced = CSCityLotsFacingFieldTests_Traced(*Facing, BrushTold);
	TestTrue(FString::Printf(TEXT("stroke: its tile among those traced again (%d of them)"), Traced.Num()), Traced.Contains(BrushTile));
	const int32 Far = CSCityLotsFacingFieldTests_ExpectRows(*this, TEXT("stroke: two rings and more round the tiles traced"), Before, After,
		[&TileOf, &Traced](int32 Row) { return CSCityLotsFacingFieldTests_Rings(TileOf(Row), Traced) >= 2; });
	TestTrue(FString::Printf(TEXT("stroke: rows two rings and more round the tiles traced (%d)"), Far), Far >= 40);

	// Its tile's lines whose points can see it: those within 32 m of its cells.
	const FVector2D Up(0.0, 1.0);
	const int32 KLow = FMath::CeilToInt32((Brush.Min.Y - 3200.0) / Measures.Spacing - 0.5);
	const int32 KHigh = FMath::FloorToInt32((Brush.Max.Y + 3200.0) / Measures.Spacing - 0.5);
	TSet<int32> Rows;
	for (const TPair<int32, CSCity::FLot>& Pair : Before) Rows.Add(Pair.Key);
	for (const TPair<int32, CSCity::FLot>& Pair : After) Rows.Add(Pair.Key);
	int32 Moved = 0;
	int32 Others = 0;
	int32 IdsLost = 0;
	int32 Changed = 0;
	for (const int32 Row : Rows)
	{
		const CSCity::FLot* Was = Before.Find(Row);
		const CSCity::FLot* Now = After.Find(Row);
		const int32 K = CSCityLotsFacingFieldTests_Line(Was ? *Was : *Now, Up, Measures);
		const bool bTile = TileOf(Row) == BrushTile;
		const bool bSame = Was && Now && CSCityLotsFacingFieldTests_SameLot(*Was, *Now);
		if (bTile && K >= KLow && K <= KHigh)
		{
			Moved += bSame ? 0 : 1;
			continue;
		}
		Others++;
		if (!Was || !Now || Was->Id != Now->Id)
		{
			const FString Why = Was && Now ? FString::Printf(TEXT("plot %llx took id %llx"), Was->Id, Now->Id) : FString(Was ? TEXT("lost its plot") : TEXT("has a plot it had not"));
			if (IdsLost++ < 4) AddError(FString::Printf(TEXT("stroke: row %d (line %d) %s"), Row, K, *Why));
			continue;
		}
		if (bSame || (bTile && K >= KLow - 1 && K <= KHigh + 1)) continue;
		if (Changed++ < 4) AddError(FString::Printf(TEXT("stroke: row %d (line %d) plot %llx at (%.0f, %.0f) changed: %s"), Row, K, Was->Id, Was->Centre.X, Was->Centre.Y,
			*CSCityLotsFacingFieldTests_Diff(*Was, *Now)));
	}
	TestTrue(FString::Printf(TEXT("stroke: plots of the lines that see it changed (%d, lines %d to %d)"), Moved, KLow, KHigh), Moved >= 1);
	TestTrue(FString::Printf(TEXT("stroke: plots of other lines (%d)"), Others), Others >= 500);
	TestEqual(TEXT("stroke: plots of other lines on other rows or ids"), IdsLost, 0);
	TestEqual(TEXT("stroke: plots of lines not next to those that see it changed"), Changed, 0);

	// Tile (1, -1) painted whole at 45 degrees: its step turns.
	const FIntPoint TurnedTile(1, -1);
	const FBox2D Turned(FVector2D(25600.0, -25600.0), FVector2D(51200.0, 0.0));
	const FBox2D TurnedTold = CSCityLotsFacingFieldTests_Told(Turned);
	Field->SetBuildingFacingInBox(TurnedTold.Min, TurnedTold.Max, 45.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("turned: error"), Network->LastError, FString());
	TestEqual(TEXT("turned: nothing laid out afresh"), Network->LotBasesForTest(), 1);
	TestEqual(TEXT("turned: no candidate left out at a limit"), Network->LotRelayoutsForTest().Z, 0);
	const TMap<int32, CSCity::FLot> Again = CSCityLotsFacingFieldTests_Rows(*Network);
	const TSet<FIntPoint> TracedAgain = CSCityLotsFacingFieldTests_Traced(*Facing, TurnedTold);
	TestTrue(FString::Printf(TEXT("turned: its tile among those traced again (%d of them)"), TracedAgain.Num()), TracedAgain.Contains(TurnedTile));
	const int32 FarAgain = CSCityLotsFacingFieldTests_ExpectRows(*this, TEXT("turned: two rings and more round the tiles traced"), After, Again,
		[&TileOf, &TracedAgain](int32 Row) { return CSCityLotsFacingFieldTests_Rings(TileOf(Row), TracedAgain) >= 2; });
	TestTrue(FString::Printf(TEXT("turned: rows two rings and more round the tiles traced (%d)"), FarAgain), FarAgain >= 40);
	TSet<uint64> WasIds;
	for (const TPair<int32, CSCity::FLot>& Pair : After) if (TileOf(Pair.Key) == TurnedTile) WasIds.Add(Pair.Value.Id);
	const FBox2D Inside = Turned.ExpandBy(-4000.0);
	int32 Inner = 0;
	int32 Kept = 0;
	int32 Askew = 0;
	for (const TPair<int32, CSCity::FLot>& Pair : Again)
	{
		if (TileOf(Pair.Key) != TurnedTile || !Inside.IsInside(Pair.Value.Centre)) continue;
		Inner++;
		Kept += WasIds.Contains(Pair.Value.Id) ? 1 : 0;
		Askew += FMath::Abs(FMath::FindDeltaAngleDegrees(45.0, CSCityLotsFacingFieldTests_Yaw(Pair.Value))) < 0.5 ? 0 : 1;
	}
	TestTrue(FString::Printf(TEXT("turned: plots well inside it (%d)"), Inner), Inner >= 10);
	TestEqual(TEXT("turned: plots well inside it on ids they had"), Kept, 0);
	TestEqual(TEXT("turned: plots well inside it not facing 45 degrees"), Askew, 0);
	return true;
}

// FieldAngle 30, nothing painted: every tile faces 120 degrees, the default, and its lines run straight on the world's grid: every slot within
// 270 m of the street has its plot, those by the tiles' seams too. A stroke at the far corner (165 degrees, 45 off, too small to turn its
// tile): every plot 350 m and more from it stays as it was, row, id and all; taken off, every plot is as it was. Then all of it painted 45
// degrees (on a step of 15 from the default): straight on the grid again, every tile facing 45 degrees.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsFacingFieldUniformTest, "PCGPlugins.CSRoadNet.City.LotsFacingFieldUniform",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsFacingFieldUniformTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsFacingFieldTests_Pin Pin;
	if (!CSCityLotsFacingFieldTests_Begin(*this, Pin)) return true;
	FCSCityLotsFacingFieldTests_Scene Scene;
	if (!CSCityLotsFacingFieldTests_Make(*this, TEXT("SM_CSCityLotsFacingFieldUniform"), 300.0f, 30.0f, 4.0f, Scene)) return false;
	ACSCityFieldActor* Field = Scene.Field;
	ACSRoadNetworkActor* Network = Scene.Network;
	const double Within = double(Network->Lots.InteriorReach) * 100.0 - 3000.0;
	TestEqual(TEXT("unpainted: no candidate left out at a limit"), Network->LotRelayoutsForTest().Z, 0);
	const TMap<int32, CSCity::FLot> Unpainted = CSCityLotsFacingFieldTests_Rows(*Network);
	CSCityLotsFacingFieldTests_Grid(*this, TEXT("unpainted"), *Network, Unpainted, 120.0, Within);

	// The far corner: 165 degrees over the cells from (-216, -216) to (-184, -184) m.
	const FBox2D Corner(FVector2D(-21600.0, -21600.0), FVector2D(-18400.0, -18400.0));
	const FBox2D CornerTold = CSCityLotsFacingFieldTests_Told(Corner);
	Field->SetBuildingFacingInBox(CornerTold.Min, CornerTold.Max, 165.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("corner: error"), Network->LastError, FString());
	TestEqual(TEXT("corner: nothing laid out afresh"), Network->LotBasesForTest(), 1);
	TestEqual(TEXT("corner: no candidate left out at a limit"), Network->LotRelayoutsForTest().Z, 0);
	const TMap<int32, CSCity::FLot> Stroked = CSCityLotsFacingFieldTests_Rows(*Network);
	TestFalse(TEXT("corner: plots by it changed"), CSCityLotsFacingFieldTests_SameRows(Stroked, Unpainted));
	const int32 Far = CSCityLotsFacingFieldTests_ExpectRows(*this, TEXT("corner: plots 350 m and more from it"), Unpainted, Stroked, [&Unpainted, &Stroked, &Corner](int32 Row)
	{
		const CSCity::FLot* Lot = Unpainted.Find(Row);
		if (!Lot) Lot = Stroked.Find(Row);
		return Lot && Corner.ComputeSquaredDistanceToPoint(Lot->Centre) >= FMath::Square(35000.0);
	});
	TestTrue(FString::Printf(TEXT("corner: plots 350 m and more from it (%d)"), Far), Far >= 200);
	Field->SetBuildingFacingInBox(CornerTold.Min, CornerTold.Max, -1.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("corner taken off: error"), Network->LastError, FString());
	CSCityLotsFacingFieldTests_ExpectRows(*this, TEXT("corner taken off: every plot as it was"), Unpainted, CSCityLotsFacingFieldTests_Rows(*Network), [](int32) { return true; });

	// All of it 45 degrees: every tile's own cells and every point its lines reach (the tiles x -2..2, y -2..1, 160 m past them and the 22 m a
	// point's window reads).
	Field->SetBuildingFacingInBox(FVector2D(-72000.0, -72000.0), FVector2D(95990.0, 71990.0), 45.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("painted 45 degrees: error"), Network->LastError, FString());
	TestEqual(TEXT("painted 45 degrees: nothing laid out afresh"), Network->LotBasesForTest(), 1);
	TestEqual(TEXT("painted 45 degrees: no candidate left out at a limit"), Network->LotRelayoutsForTest().Z, 0);
	CSCityLotsFacingFieldTests_Grid(*this, TEXT("painted 45 degrees"), *Network, CSCityLotsFacingFieldTests_Rows(*Network), 45.0, Within);
	return true;
}

// FieldAngle 0, 45 degrees painted north of y = -20 m and 225 south of it (one axis: no line bends where they meet), sizes of 32 m all over:
// the tiles north of y = 0 face 45 degrees, those south of it 225; the plots well north of that seam face 45 degrees, well south 225 (median
// off it under 3 degrees: their fronts the way painted, not along their lines), each the size painted less a Gap wide.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsFacingFieldPaintedTest, "PCGPlugins.CSRoadNet.City.LotsFacingFieldPainted",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsFacingFieldPaintedTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsFacingFieldTests_Pin Pin;
	if (!CSCityLotsFacingFieldTests_Begin(*this, Pin)) return true;
	FCSCityLotsFacingFieldTests_Scene Scene;
	if (!CSCityLotsFacingFieldTests_Make(*this, TEXT("SM_CSCityLotsFacingFieldPainted"), 300.0f, 0.0f, 4.0f, Scene)) return false;
	ACSCityFieldActor* Field = Scene.Field;
	ACSRoadNetworkActor* Network = Scene.Network;
	const FCSCityLotsFacingFieldTests_Measures Measures(*Network);
	Field->SetBuildingFacingInBox(FVector2D(-72000.0, -2000.0), FVector2D(95990.0, 71990.0), 45.0f);
	Field->SetBuildingFacingInBox(FVector2D(-72000.0, -72000.0), FVector2D(95990.0, -2010.0), 225.0f);
	Field->SetBuildingSizeInBox(FVector2D(-72000.0, -72000.0), FVector2D(95990.0, 71990.0), 32.0f);
	Field->EnsureCpuCopy();
	Network->Rebuild();
	TestEqual(TEXT("painted: error"), Network->LastError, FString());
	TestEqual(TEXT("painted: nothing laid out afresh"), Network->LotBasesForTest(), 1);
	TestEqual(TEXT("painted: no candidate left out at a limit"), Network->LotRelayoutsForTest().Z, 0);
	const TMap<int32, CSCity::FLot> Painted = CSCityLotsFacingFieldTests_Rows(*Network);
	// The plots whose middles lie between Y0 and Y1: 130 m and more off the tiles' seam at y = 0 (a piece of a tile across it reaches its
	// plots' middles no more than 90 m past it).
	auto Measure = [this, &Painted, &Measures](const TCHAR* What, double Degrees, double Y0, double Y1)
	{
		TArray<double> Off;
		TArray<double> Widths;
		for (const TPair<int32, CSCity::FLot>& Pair : Painted)
		{
			if (Pair.Value.Centre.Y < Y0 || Pair.Value.Centre.Y > Y1) continue;
			Off.Add(FMath::Abs(FMath::FindDeltaAngleDegrees(Degrees, CSCityLotsFacingFieldTests_Yaw(Pair.Value))));
			Widths.Add(Pair.Value.Width);
		}
		const double OffMedian = CSCityLotsFacingFieldTests_Median(Off);
		const double WidthMedian = CSCityLotsFacingFieldTests_Median(Widths);
		TestTrue(FString::Printf(TEXT("%s: plots (%d)"), What, Off.Num()), Off.Num() >= 50);
		TestTrue(FString::Printf(TEXT("%s: the plots' fronts face the way painted (median %.3f degrees off it)"), What, OffMedian), OffMedian < 3.0);
		TestTrue(FString::Printf(TEXT("%s: the plots as wide as the size painted less a Gap (median %.1f cm)"), What, WidthMedian), FMath::Abs(WidthMedian - (3200.0 - Measures.Gap)) < 50.0);
	};
	Measure(TEXT("45 degrees"), 45.0, 13000.0, 30000.0);
	Measure(TEXT("225 degrees"), 225.0, -30000.0, -15000.0);
	return true;
}

// No-build (the density map's byte 255) painted over the cells from (100, 60) to (160, 120) m: the map holds it; the base has no interior plot
// over them (8 m in from their edges); the plots that went all came near them (their slots' bands reach a Gap and a cell past the plots), the
// others stand on their rows as they were bit for bit, none new. Taken off: the base as it was, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsFacingFieldNoBuildTest, "PCGPlugins.CSRoadNet.City.LotsFacingFieldNoBuild",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsFacingFieldNoBuildTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsFacingFieldTests_Pin Pin;
	if (!CSCityLotsFacingFieldTests_Begin(*this, Pin)) return true;
	FCSCityLotsFacingFieldTests_Scene Scene;
	if (!CSCityLotsFacingFieldTests_Make(*this, TEXT("SM_CSCityLotsFacingFieldNoBuild"), 150.0f, 0.0f, 4.0f, Scene)) return false;
	ACSCityFieldActor* Field = Scene.Field;
	ACSRoadNetworkActor* Network = Scene.Network;
	const FCSCityLotsFacingFieldTests_Measures Measures(*Network);
	const TMap<int32, CSCity::FLot> Before = CSCityLotsFacingFieldTests_Rows(*Network);
	const TArray<CSCity::FLot> BaseBefore = Network->BaseLotsForTest();
	TestTrue(FString::Printf(TEXT("built: interior plots (%d)"), Before.Num()), Before.Num() >= 200);

	const FBox2D Box(FVector2D(10000.0, 6000.0), FVector2D(16000.0, 12000.0));
	const FBox2D BoxTold = CSCityLotsFacingFieldTests_Told(Box);
	Field->SetBuildingDensityInBox(BoxTold.Min, BoxTold.Max, -1.0f);
	Field->EnsureCpuCopy();
	TestEqual(TEXT("no-build: the density map's byte there"), CSCityLotsFacingFieldTests_DensityAt(*Field, Box.GetCenter()), int32(CSCity::BuildingNoBuild));
	Network->Rebuild();
	TestEqual(TEXT("no-build: error"), Network->LastError, FString());
	TestEqual(TEXT("no-build: nothing laid out afresh"), Network->LotBasesForTest(), 1);
	TestEqual(TEXT("no-build: no candidate left out at a limit"), Network->LotRelayoutsForTest().Z, 0);
	const TMap<int32, CSCity::FLot> After = CSCityLotsFacingFieldTests_Rows(*Network);
	const CSCity::FPolygon Over = CSCityLotsFacingFieldTests_Square(Box.ExpandBy(-800.0));
	const CSCity::FPolygon Near = CSCityLotsFacingFieldTests_Square(Box.ExpandBy(Measures.Gap + ACSCityFieldActor::CellCm));
	int32 Standing = 0;
	for (const TPair<int32, CSCity::FLot>& Pair : After)
	{
		if (!CSCity::Overlap(Pair.Value.Corners, Over)) continue;
		if (Standing++ < 4) AddError(FString::Printf(TEXT("no-build: plot %llx at (%.0f, %.0f) over it"), Pair.Value.Id, Pair.Value.Centre.X, Pair.Value.Centre.Y));
	}
	int32 Gone = 0;
	int32 Stray = 0;
	int32 Changed = 0;
	for (const TPair<int32, CSCity::FLot>& Pair : Before)
	{
		const CSCity::FLot* Now = After.Find(Pair.Key);
		if (Now)
		{
			if (!CSCityLotsFacingFieldTests_SameLot(*Now, Pair.Value) && Changed++ < 4) AddError(FString::Printf(TEXT("no-build: row %d plot %llx at (%.0f, %.0f) changed: %s"), Pair.Key,
				Pair.Value.Id, Pair.Value.Centre.X, Pair.Value.Centre.Y, *CSCityLotsFacingFieldTests_Diff(Pair.Value, *Now)));
			continue;
		}
		Gone++;
		if (!CSCity::Overlap(Pair.Value.Corners, Near) && Stray++ < 4) AddError(FString::Printf(TEXT("no-build: plot %llx at (%.0f, %.0f) went, far from it"), Pair.Value.Id,
			Pair.Value.Centre.X, Pair.Value.Centre.Y));
	}
	int32 New = 0;
	for (const TPair<int32, CSCity::FLot>& Pair : After) if (!Before.Contains(Pair.Key) && New++ < 4) AddError(FString::Printf(TEXT("no-build: row %d has plot %llx it had not"), Pair.Key, Pair.Value.Id));
	TestTrue(FString::Printf(TEXT("no-build: plots gone (%d)"), Gone), Gone >= 8);
	TestEqual(TEXT("no-build: plots over it"), Standing, 0);
	TestEqual(TEXT("no-build: plots gone far from it"), Stray, 0);
	TestEqual(TEXT("no-build: plots changed"), Changed, 0);
	TestEqual(TEXT("no-build: plots new"), New, 0);

	// Taken off: everything grows back as it was.
	Field->SetBuildingDensityInBox(BoxTold.Min, BoxTold.Max, 0.0f);
	Field->EnsureCpuCopy();
	TestEqual(TEXT("taken off: the density map's byte there"), CSCityLotsFacingFieldTests_DensityAt(*Field, Box.GetCenter()), 0);
	Network->Rebuild();
	TestEqual(TEXT("taken off: error"), Network->LastError, FString());
	CSCityLotsFacingFieldTests_ExpectRows(*this, TEXT("taken off: every interior row as it was"), Before, CSCityLotsFacingFieldTests_Rows(*Network), [](int32) { return true; });
	CSCityLotsFacingFieldTests_Expect(*this, TEXT("taken off: the base as it was"), Network->BaseLotsForTest(), BaseBefore);
	return true;
}

// InteriorDepth 18 m, then 2 m (lines 20 m, then 4 m apart; Lots.MinWidth 1 m, so that a plot 2 m deep is no less than the least): a tile's
// anchors go from 20 to 92 (as many pieces as can have their middles in it), the interior layer's rows with them (a row for every slot of
// every tile's anchors), its plots more than three times as many, and no candidate is left out at a limit either way.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsFacingFieldCapacityTest, "PCGPlugins.CSRoadNet.City.LotsFacingFieldCapacity",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsFacingFieldCapacityTest::RunTest(const FString& Parameters)
{
	const FCSCityLotsFacingFieldTests_Pin Pin;
	if (!CSCityLotsFacingFieldTests_Begin(*this, Pin)) return true;
	FCSCityLotsFacingFieldTests_Scene Scene;
	if (!CSCityLotsFacingFieldTests_Make(*this, TEXT("SM_CSCityLotsFacingFieldCapacity"), 150.0f, 0.0f, 1.0f, Scene)) return false;
	ACSRoadNetworkActor* Network = Scene.Network;
	// A layout's room: a tile's anchors, its rows (each one's room for every tile's anchors), its plots; none left out at a limit.
	auto Capacity = [this, Network](const TCHAR* What, int32 PerTile, int32& OutRows, int32& OutPlots)
	{
		uint32 Room = 0;
		const TSharedPtr<const CSCity::FFacingInteriorLayout> Facing = CSCityLotsFacingFieldTests_Facing(*Network, Room);
		const CSCity::FLotsGpu* Gpu = Network->CurrentLotsGpu();
		if (!TestTrue(FString::Printf(TEXT("%s: the facing layer"), What), Facing.IsValid() && Gpu != nullptr)) return;
		OutRows = Gpu->NumInteriorRows();
		OutPlots = CSCityLotsFacingFieldTests_Rows(*Network).Num();
		TestEqual(FString::Printf(TEXT("%s: a tile's anchors (%u)"), What, Facing->PerTile), int32(Facing->PerTile), PerTile);
		TestEqual(FString::Printf(TEXT("%s: a row for every slot of every tile's anchors (%d rows, %d tiles, room %u)"), What, OutRows, Facing->Tiles.Num(), Room), int64(OutRows),
			int64(Facing->Tiles.Num()) * int64(Facing->PerTile) * int64(Room));
		TestEqual(FString::Printf(TEXT("%s: no candidate left out at a limit"), What), Network->LotRelayoutsForTest().Z, 0);
	};
	int32 DeepRows = 0;
	int32 DeepPlots = 0;
	Capacity(TEXT("18 m deep"), 20, DeepRows, DeepPlots);
	TestTrue(FString::Printf(TEXT("18 m deep: interior plots (%d)"), DeepPlots), DeepPlots >= 100);

	Network->Lots.InteriorDepth = 2.0f;
	Network->Rebuild();
	TestEqual(TEXT("2 m deep: error"), Network->LastError, FString());
	TestEqual(TEXT("2 m deep: laid out afresh"), Network->LotBasesForTest(), 2);
	int32 ShallowRows = 0;
	int32 ShallowPlots = 0;
	Capacity(TEXT("2 m deep"), 92, ShallowRows, ShallowPlots);
	TestTrue(FString::Printf(TEXT("2 m deep: rows grew with the anchors (%d, were %d)"), ShallowRows, DeepRows), int64(ShallowRows) * 20 >= int64(DeepRows) * 92 * 9 / 10);
	TestTrue(FString::Printf(TEXT("2 m deep: interior plots grew (%d, were %d)"), ShallowPlots, DeepPlots), ShallowPlots >= 3 * DeepPlots);
	return true;
}

#endif
