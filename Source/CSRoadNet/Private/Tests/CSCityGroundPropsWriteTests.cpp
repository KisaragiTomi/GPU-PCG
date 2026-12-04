#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFieldActor.h"
#include "CSCityFieldProps.h"
#include "CSCityGround.h"
#include "CSCityGroundProps.h"
#include "CSCityGroundPropsWrite.h"
#include "CSCityPathActor.h"
#include "CSRoadMapGpu.h"
#include "Components/SplineComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"

namespace
{
using namespace CSCity;

// As City.Ground's scene: a road 10 m wide along X through y = 60 m, the height map painted at 0 all round, a plot and a path; and a square
// raised 1.5 m, whose sides are steps.
constexpr double GroundPropsWriteTests_RoadY = 6000.0;
constexpr double GroundPropsWriteTests_HalfWidth = 500.0;
const FVector2D GroundPropsWriteTests_PaintMin(-3000.0, -3000.0);
const FVector2D GroundPropsWriteTests_PaintMax(18000.0, 18000.0);
const FBox2D GroundPropsWriteTests_Plot(FVector2D(7000.0, 1000.0), FVector2D(9000.0, 3000.0));
const FVector2D GroundPropsWriteTests_PathA(1000.0, 9500.0);
const FVector2D GroundPropsWriteTests_PathB(11000.0, 9500.0);
constexpr double GroundPropsWriteTests_PathHalfWidth = 150.0;

// A square tile of the scene (cm), its inputs as a network's tile takes them: the road a straight one from x = -60 m to 180 m on a road map of
// its own (CityEditGpu C3; the map's data outlives the map, the tile holding it).
FGroundTile GroundPropsWriteTests_Tile(UWorld* World, const FVector2D& Min, double Size)
{
	FGroundTile Tile;
	Tile.Min = Min;
	Tile.Size = Size;
	CSRoad::FRoadMapGpu Map(FVector2D::ZeroVector);
	CSRoad::FRoadMapSyntheticRoad Road;
	Road.Key = 1;
	Road.StartNode = 1;
	Road.EndNode = 2;
	Road.Start = FVector(-6000.0, GroundPropsWriteTests_RoadY, 0.0);
	Road.End = FVector(18000.0, GroundPropsWriteTests_RoadY, 0.0);
	Road.HalfWidth = GroundPropsWriteTests_HalfWidth;
	Map.WriteSyntheticForTest({ Road });
	Tile.RoadMap = Map.GetData();
	FGroundLot& Lot = Tile.Lots.AddDefaulted_GetRef();
	Lot.Centre = GroundPropsWriteTests_Plot.GetCenter();
	Lot.Front = FVector2D(0.0, -1.0);
	Lot.HalfWidth = GroundPropsWriteTests_Plot.GetExtent().X;
	Lot.HalfDepth = GroundPropsWriteTests_Plot.GetExtent().Y;
	GroundTerracesAndPaths(World, FBox2D(Min, Min + FVector2D(Size)).ExpandBy(GroundTileMargin), Tile);
	return Tile;
}

// A profile of Mesh serving Types from Dirtiness to MaxDirtiness, its box Size (x, y, z) round its middle on the ground.
UCSCityGroundPropProfile* GroundPropsWriteTests_Profile(UStaticMesh* Mesh, std::initializer_list<int32> Types, int32 Dirtiness, int32 MaxDirtiness, const FVector& Size, float Clearance, ECSCityPropFacing Facing)
{
	UCSCityGroundPropProfile* Profile = NewObject<UCSCityGroundPropProfile>();
	Profile->Mesh = Mesh;
	Profile->Types = TArray<int32>(Types);
	Profile->Dirtiness = Dirtiness;
	Profile->MaxDirtiness = MaxDirtiness;
	Profile->bOverrideBounds = true;
	Profile->Bounds = FBox(FVector(-Size.X * 0.5, -Size.Y * 0.5, 0.0), FVector(Size.X * 0.5, Size.Y * 0.5, Size.Z));
	Profile->Clearance = Clearance;
	Profile->Facing = Facing;
	return Profile;
}

// How far a point is from the plot (0 in it).
double GroundPropsWriteTests_PlotDist(const FVector2D& P)
{
	const FVector2D Out(FMath::Max3(GroundPropsWriteTests_Plot.Min.X - P.X, P.X - GroundPropsWriteTests_Plot.Max.X, 0.0), FMath::Max3(GroundPropsWriteTests_Plot.Min.Y - P.Y, P.Y - GroundPropsWriteTests_Plot.Max.Y, 0.0));
	return Out.Size();
}

// A candidate's footprint's corners (its box once turned, round its point).
TArray<FVector2D> GroundPropsWriteTests_Corners(const FGroundPropTable& Table, const FGroundPropCandidate& C)
{
	const FVector Size = Table.Props[C.Prop].Bounds.GetSize();
	const FVector2D X = C.Along * (Size.X * 0.5);
	const FVector2D Y = FVector2D(-C.Along.Y, C.Along.X) * (Size.Y * 0.5);
	return { C.Point - X - Y, C.Point + X - Y, C.Point + X + Y, C.Point - X + Y };
}

// How far apart two candidates' footprints are (0 where they overlap): the nearest of each one's corners to the other's sides, unless an axis
// of either does not part them (separating axes). The placement keeps this at least the larger clearance; its own test (the shader's PropMeet)
// is stricter where two corners face each other, never looser.
double GroundPropsWriteTests_Gap(const FGroundPropTable& Table, const FGroundPropCandidate& A, const FGroundPropCandidate& B)
{
	const FVector SizeA = Table.Props[A.Prop].Bounds.GetSize() * 0.5;
	const FVector SizeB = Table.Props[B.Prop].Bounds.GetSize() * 0.5;
	const FVector2D YA(-A.Along.Y, A.Along.X);
	const FVector2D YB(-B.Along.Y, B.Along.X);
	const FVector2D D = B.Point - A.Point;
	bool bParted = false;
	for (const FVector2D& Axis : { A.Along, YA, B.Along, YB })
	{
		const double Reach = SizeA.X * FMath::Abs(A.Along.Dot(Axis)) + SizeA.Y * FMath::Abs(YA.Dot(Axis)) + SizeB.X * FMath::Abs(B.Along.Dot(Axis)) + SizeB.Y * FMath::Abs(YB.Dot(Axis));
		bParted |= FMath::Abs(D.Dot(Axis)) >= Reach;
	}
	if (!bParted) return 0.0;
	const TArray<FVector2D> CornersA = GroundPropsWriteTests_Corners(Table, A);
	const TArray<FVector2D> CornersB = GroundPropsWriteTests_Corners(Table, B);
	double Best = TNumericLimits<double>::Max();
	for (int32 I = 0; I < 4; I++)
	{
		for (int32 J = 0; J < 4; J++)
		{
			Best = FMath::Min(Best, FVector2D::Distance(CornersA[I], FMath::ClosestPointOnSegment2D(CornersA[I], CornersB[J], CornersB[(J + 1) % 4])));
			Best = FMath::Min(Best, FVector2D::Distance(CornersB[I], FMath::ClosestPointOnSegment2D(CornersB[I], CornersA[J], CornersA[(J + 1) % 4])));
		}
	}
	return Best;
}

// The kept candidates in the tile, as written.
TArray<const FGroundPropCandidate*> GroundPropsWriteTests_Kept(const FGroundPropLayout& Out)
{
	TArray<const FGroundPropCandidate*> Kept;
	for (const FGroundPropCandidate& C : Out.Candidates) if (C.bInTile && C.State == EGroundPropState::Kept) Kept.Add(&C);
	return Kept;
}

// How many of the kept ones of Prop stand in a box.
int32 GroundPropsWriteTests_CountIn(const TArray<const FGroundPropCandidate*>& Kept, int32 Prop, const FBox2D& Box)
{
	int32 Count = 0;
	for (const FGroundPropCandidate* C : Kept) Count += C->Prop == Prop && Box.IsInside(C->Point) ? 1 : 0;
	return Count;
}
}

// The ground props' placement on the GPU (CSCityGroundPropsWrite.h): the props come only from the bucket the CPU's twin of the tags gives
// at each point, and the GPU's tags and scores are the CPU's; dirt shifts the mix; a quarter of the density makes a quarter of the tries;
// no two footprints meet, nor two of a spacing group nearer than its spacing; none stands on a road, a plot or a path or across a step, all
// on the ground; what is written is what was kept in the tile; a prop facing away from the kerb does; the same twice over, and the same
// when the tile is split in four (the tiles are square).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundPropsTest, "PCGPlugins.CSRoadNet.City.GroundProps",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundPropsTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Field->SetTerraceInBox(GroundPropsWriteTests_PaintMin, GroundPropsWriteTests_PaintMax, 0.0f);
	Field->SetTerraceInPolygon({ FVector2D(3000.0, 8000.0), FVector2D(6000.0, 8000.0), FVector2D(6000.0, 11000.0), FVector2D(3000.0, 11000.0) }, 150.0f);
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("path"), Path)) return false;
	Path->Width = float(GroundPropsWriteTests_PathHalfWidth * 2.0 / 100.0);
	Path->Path->SetSplinePoints({ FVector(GroundPropsWriteTests_PathA, 0.0), FVector(GroundPropsWriteTests_PathB, 0.0) }, ESplineCoordinateSpace::World);

	// Each prop a mesh of its own (MinSameSpacing goes by the mesh). Type 1 south of the road: a planter clean (0..1), a bin dirty (2..),
	// a sign near the kerb at any dirt; type 2 north of it: a crate at any dirt, litter dirty.
	const TCHAR* Shapes[] = { TEXT("/Engine/BasicShapes/Cube.Cube"), TEXT("/Engine/BasicShapes/Cylinder.Cylinder"), TEXT("/Engine/BasicShapes/Sphere.Sphere"), TEXT("/Engine/BasicShapes/Cone.Cone"), TEXT("/Engine/BasicShapes/Plane.Plane") };
	UStaticMesh* Meshes[5] = {};
	for (int32 K = 0; K < 5; K++)
	{
		Meshes[K] = LoadObject<UStaticMesh>(nullptr, Shapes[K]);
		if (!TestNotNull(Shapes[K], Meshes[K])) return false;
	}
	UCSCityGroundPropSet* Set = NewObject<UCSCityGroundPropSet>();
	for (int32 Type = 0; Type < 3; Type++)
	{
		FCSCityGroundPropType& Row = Set->Types.AddDefaulted_GetRef();
		Row.Name = *FString::Printf(TEXT("Type%d"), Type);
		Row.AttemptsPerM2 = Type == 0 ? 0.0f : 0.4f;
		Row.DefaultDensity = 1.0f;
		Row.DefaultDirtiness = 0;
		Row.BuildingClearance = 100.0f;
		Row.RoadClearance = 100.0f;
	}
	Set->AutoType = 0;
	Set->AutoDensity = 0.0f;
	Set->CandidatePitch = 100.0f;
	Set->Seed = 7;
	UCSCityGroundPropProfile* Planter = GroundPropsWriteTests_Profile(Meshes[0], { 1 }, 0, 1, FVector(160.0, 80.0, 80.0), 20.0f, ECSCityPropFacing::BackToKerb);
	UCSCityGroundPropProfile* Bin = GroundPropsWriteTests_Profile(Meshes[1], { 1 }, 2, 15, FVector(50.0, 50.0, 100.0), 10.0f, ECSCityPropFacing::BackToNearestEdge);
	Bin->SpacingGroup = TEXT("Bin");
	Bin->GroupSpacing = 300.0f;
	UCSCityGroundPropProfile* Crate = GroundPropsWriteTests_Profile(Meshes[2], { 2 }, 0, 15, FVector(80.0, 80.0, 60.0), 10.0f, ECSCityPropFacing::Random);
	Crate->MinSameSpacing = 30.0f;
	UCSCityGroundPropProfile* Litter = GroundPropsWriteTests_Profile(Meshes[3], { 2 }, 2, 15, FVector(30.0, 20.0, 10.0), 0.0f, ECSCityPropFacing::Random);
	Litter->YawJitter = 30.0f;
	UCSCityGroundPropProfile* Sign = GroundPropsWriteTests_Profile(Meshes[4], { 1 }, 0, 15, FVector(40.0, 20.0, 200.0), 10.0f, ECSCityPropFacing::BackToKerb);
	Sign->Weight = 0.5f;
	FCSCityPropTerm& Near = Sign->Terms.AddDefaulted_GetRef();
	Near.Measure = ECSCityPropMeasure::KerbDist;
	Near.A = 100.0f;
	Near.B = 150.0f;
	Near.C = 400.0f;
	Near.D = 600.0f;
	Set->Props = { Planter, Bin, Crate, Litter, Sign };
	TArray<FString> Problems;
	const FGroundPropTable Table = GroundPropTable(*Set, &Problems);
	if (!TestEqual(TEXT("table: every prop in it"), Table.Props.Num(), 5)) return false;
	const int32 PlanterProp = 0;
	const int32 BinProp = 1;
	const int32 CrateProp = 2;
	const int32 LitterProp = 3;
	const int32 SignProp = 4;

	// The layers: type 1 south of the road, 2 north, none on it; clean west of x = 60 m, dirt 3 east; density 1.
	auto Paint = [&](float Density, bool bSouth)
	{
		Field->SetPropTypeInBox(GroundPropsWriteTests_PaintMin, FVector2D(GroundPropsWriteTests_PaintMax.X, 4999.0), bSouth ? 1 : 0);
		Field->SetPropTypeInBox(FVector2D(GroundPropsWriteTests_PaintMin.X, 7000.0), GroundPropsWriteTests_PaintMax, 2);
		Field->SetPropDirtInBox(GroundPropsWriteTests_PaintMin, FVector2D(5999.0, GroundPropsWriteTests_PaintMax.Y), 0.0f);
		Field->SetPropDirtInBox(FVector2D(6000.0, GroundPropsWriteTests_PaintMin.Y), GroundPropsWriteTests_PaintMax, 3.0f);
		Field->SetPropDensityInBox(GroundPropsWriteTests_PaintMin, GroundPropsWriteTests_PaintMax, Density);
	};
	Paint(1.0f, true);
	const FGroundTile Tile = GroundPropsWriteTests_Tile(World, FVector2D::ZeroVector, 12000.0);
	const FGroundPropLayout Out = LayoutGroundProps(Table, Tile, Field->PropField(), Field->GpuField());
	const TArray<const FGroundPropCandidate*> Kept = GroundPropsWriteTests_Kept(Out);
	AddInfo(FString::Printf(TEXT("%u cells in the tile, %u tries, %u with room, %d kept, %d written; margin %.0f cm"), Out.Cells, Out.Attempts, Out.Live, Kept.Num(), Out.Instances.Num(), Out.Margin));
	if (!TestTrue(TEXT("candidates read back"), Out.Candidates.Num() > 0) || !TestTrue(TEXT("props kept"), Kept.Num() > 100)) return false;

	// The twins: the GPU's tags are the CPU's (GroundPropTagsAt), its prop from the bucket of its tags, its score the CPU's of its measures.
	{
		int32 TagsOff = 0;
		int32 NotInBucket = 0;
		int32 ScoresOff = 0;
		int32 Scored = 0;
		FString First;
		for (const FGroundPropCandidate& C : Out.Candidates)
		{
			if (!C.bInTile) continue;
			const FGroundPropTags Cpu = GroundPropTagsAt(Field, Table, C.Point);
			// A dirt within a thousandth of a tag's edge may round either way in the two.
			const bool bEdge = FMath::Abs(FMath::Frac(Cpu.Dirt) - 0.5f) < 1e-3f;
			if (Cpu.Type != C.Type || (!bEdge && Cpu.DirtTag != C.DirtTag) || !FMath::IsNearlyEqual(Cpu.Dirt, C.Dirt, 1e-3f) || !FMath::IsNearlyEqual(Cpu.Density, C.Density, 1e-4f))
			{
				if (TagsOff++ == 0) First = FString::Printf(TEXT("(%.1f, %.1f): GPU type %d dirt %.4f density %.4f, CPU %d %.4f %.4f"), C.Point.X, C.Point.Y, C.Type, C.Dirt, C.Density, Cpu.Type, Cpu.Dirt, Cpu.Density);
			}
			if (C.Prop == INDEX_NONE) continue;
			if (!Table.Bucket(C.Type, C.DirtTag).Contains(C.Prop)) NotInBucket++;
			if (!C.bAttempt) continue;
			FGroundPropMeasures Measures;
			Measures[ECSCityPropMeasure::KerbDist] = C.KerbDist;
			Measures[ECSCityPropMeasure::WallDist] = C.WallDist;
			Measures[ECSCityPropMeasure::Dirt] = C.Dirt;
			Scored++;
			ScoresOff += FMath::IsNearlyEqual(Table.Score(C.Prop, GroundPropZoneV1, Measures), C.Score, 1e-5f) ? 0 : 1;
		}
		TestEqual(FString::Printf(TEXT("twins: tags the CPU's %s"), *First), TagsOff, 0);
		TestEqual(TEXT("twins: props from their tags' bucket"), NotInBucket, 0);
		TestTrue(TEXT("twins: scores compared"), Scored > 100);
		TestEqual(TEXT("twins: scores the CPU's"), ScoresOff, 0);
	}

	// Dirt shifts the mix, well away from the dirt's edge at x = 60 m and the type's at the road: the planter only clean, the bin only dirty;
	// litter only dirty.
	{
		const FBox2D SouthClean(FVector2D(500.0, 500.0), FVector2D(5200.0, 4500.0));
		const FBox2D SouthDirty(FVector2D(6800.0, 500.0), FVector2D(11500.0, 4500.0));
		const FBox2D NorthClean(FVector2D(500.0, 7500.0), FVector2D(5200.0, 11500.0));
		const FBox2D NorthDirty(FVector2D(6800.0, 7500.0), FVector2D(11500.0, 11500.0));
		TestTrue(TEXT("dirt: planters where clean"), GroundPropsWriteTests_CountIn(Kept, PlanterProp, SouthClean) > 0);
		TestEqual(TEXT("dirt: no bins where clean"), GroundPropsWriteTests_CountIn(Kept, BinProp, SouthClean), 0);
		TestTrue(TEXT("dirt: bins where dirty"), GroundPropsWriteTests_CountIn(Kept, BinProp, SouthDirty) > 0);
		TestEqual(TEXT("dirt: no planters where dirty"), GroundPropsWriteTests_CountIn(Kept, PlanterProp, SouthDirty), 0);
		TestEqual(TEXT("dirt: no litter where clean"), GroundPropsWriteTests_CountIn(Kept, LitterProp, NorthClean), 0);
		TestTrue(TEXT("dirt: litter where dirty"), GroundPropsWriteTests_CountIn(Kept, LitterProp, NorthDirty) > 0);
		TestTrue(TEXT("dirt: crates either way"), GroundPropsWriteTests_CountIn(Kept, CrateProp, NorthClean) > 0 && GroundPropsWriteTests_CountIn(Kept, CrateProp, NorthDirty) > 0);
	}

	// No two kept ones meet: footprints apart by the larger clearance (two of one mesh its MinSameSpacing more), a group's apart by its spacing.
	{
		int32 Meet = 0;
		int32 Grouped = 0;
		FString First;
		for (int32 I = 0; I < Kept.Num(); I++)
		{
			const FGroundPropCandidate& A = *Kept[I];
			const FGroundProp& PA = Table.Props[A.Prop];
			for (int32 J = I + 1; J < Kept.Num(); J++)
			{
				const FGroundPropCandidate& B = *Kept[J];
				const FGroundProp& PB = Table.Props[B.Prop];
				const double Apart = FVector2D::Distance(A.Point, B.Point);
				if (Apart > 2000.0) continue;
				if (PA.SpacingGroup != INDEX_NONE && PA.SpacingGroup == PB.SpacingGroup && Apart < FMath::Max(PA.GroupSpacing, PB.GroupSpacing) - 0.05) Grouped++;
				const double M = FMath::Max(PA.Clearance, PB.Clearance) + (PA.Mesh == PB.Mesh ? FMath::Max(PA.MinSameSpacing, PB.MinSameSpacing) : 0.0f);
				const double Gap = GroundPropsWriteTests_Gap(Table, A, B);
				if (Gap >= M - 0.05) continue;
				if (Meet++ == 0) First = FString::Printf(TEXT("(%.1f, %.1f) and (%.1f, %.1f), %.2f cm apart where %.2f is due"), A.Point.X, A.Point.Y, B.Point.X, B.Point.Y, Gap, M);
			}
		}
		TestEqual(FString::Printf(TEXT("room: footprints that meet %s"), *First), Meet, 0);
		TestEqual(TEXT("room: bins nearer than their spacing"), Grouped, 0);
	}

	// None on a road, by a plot or on the path by less than its type's clearances, every corner on the ground at its point's height (none
	// across a step); and what is written is what was kept, each on the ground.
	{
		int32 OnRoad = 0;
		int32 ByPlot = 0;
		int32 OnPath = 0;
		TArray<FVector2D> Points;
		TArray<double> Heights;
		for (const FGroundPropCandidate* C : Kept)
		{
			const FGroundPropTypeRow& Row = Table.Types[C->Type];
			const TArray<FVector2D> Corners = GroundPropsWriteTests_Corners(Table, *C);
			for (const FVector2D& Corner : Corners)
			{
				OnRoad += FMath::Abs(Corner.Y - GroundPropsWriteTests_RoadY) - GroundPropsWriteTests_HalfWidth < Row.RoadClearance - 0.5 ? 1 : 0;
				ByPlot += GroundPropsWriteTests_PlotDist(Corner) < Row.BuildingClearance - 0.5 ? 1 : 0;
				OnPath += FVector2D::Distance(Corner, FMath::ClosestPointOnSegment2D(Corner, GroundPropsWriteTests_PathA, GroundPropsWriteTests_PathB)) < GroundPropsWriteTests_PathHalfWidth - 0.5 ? 1 : 0;
				Points.Add(Corner);
				Heights.Add(C->Height);
			}
			Points.Add(C->Point);
			Heights.Add(C->Height);
		}
		TestEqual(TEXT("ground: corners near the road"), OnRoad, 0);
		TestEqual(TEXT("ground: corners by the plot"), ByPlot, 0);
		TestEqual(TEXT("ground: corners on the path"), OnPath, 0);
		const TArray<double> Map = GroundHeights(FGroundKitShape(), Tile, Points);
		int32 Across = 0;
		for (int32 I = 0; I < Map.Num() && I < Heights.Num(); I++) Across += FMath::IsNearlyEqual(Map[I], Heights[I], 0.5) ? 0 : 1;
		TestEqual(TEXT("ground: heights read"), Map.Num(), Points.Num());
		TestEqual(TEXT("ground: corners off their point's level (across a step, or off the map)"), Across, 0);
		int32 OnRaised = 0;
		for (const FGroundPropCandidate* C : Kept) OnRaised += FMath::IsNearlyEqual(C->Height, 150.0, 0.5) ? 1 : 0;
		TestTrue(TEXT("ground: props on the raised square too"), OnRaised > 0);

		// Written: a prop's instances as many as its kept ones in the tile, each one's box's middle over a kept one's point, its bottom on the ground.
		int32 Unmatched = 0;
		TMap<int32, int32> PerProp;
		for (const FGroundPropCandidate* C : Kept) PerProp.FindOrAdd(C->Prop)++;
		TMap<int32, int32> Written;
		for (const FGroundPropInstance& One : Out.Instances)
		{
			Written.FindOrAdd(One.Prop)++;
			const FVector Size = Table.Props[One.Prop].Bounds.GetSize();
			const FGroundPropCandidate* const* Match = Kept.FindByPredicate([&One, &Size](const FGroundPropCandidate* C)
			{
				return C->Prop == One.Prop && FVector2D::Distance(C->Point, FVector2D(One.Centre)) < 0.05 && FMath::IsNearlyEqual(One.Centre.Z - Size.Z * 0.5, C->Height, 0.05);
			});
			Unmatched += Match ? 0 : 1;
		}
		TestTrue(TEXT("written: each prop's instances as many as its kept ones"), PerProp.OrderIndependentCompareEqual(Written));
		TestEqual(TEXT("written: instances on no kept one's point and ground"), Unmatched, 0);
	}

	// Facing: the planters turn their backs to the kerb (no jitter), the signs stand within their term's reach of it.
	{
		int32 Planters = 0;
		int32 Wrong = 0;
		int32 FarSigns = 0;
		for (const FGroundPropCandidate* C : Kept)
		{
			const FVector2D Front(-C->Along.Y, C->Along.X);
			const FVector2D ToRoad(0.0, GroundPropsWriteTests_RoadY > C->Point.Y ? 1.0 : -1.0);
			if (C->Prop == PlanterProp)
			{
				Planters++;
				Wrong += Front.Dot(ToRoad) < -0.999 ? 0 : 1;
			}
			if (C->Prop == SignProp) FarSigns += C->KerbDist > 100.0f && C->KerbDist < 600.0f ? 0 : 1;
		}
		TestTrue(TEXT("facing: planters"), Planters > 0);
		TestEqual(TEXT("facing: planters not facing away from the kerb"), Wrong, 0);
		TestEqual(TEXT("score: signs outside their term"), FarSigns, 0);
	}

	// The same twice over: every cell, and every instance (sorted, as atomics write them in any order).
	{
		const FGroundPropLayout Again = LayoutGroundProps(Table, Tile, Field->PropField(), Field->GpuField());
		bool bSame = Again.Candidates.Num() == Out.Candidates.Num() && Again.Instances.Num() == Out.Instances.Num();
		for (int32 I = 0; bSame && I < Out.Candidates.Num(); I++)
		{
			const FGroundPropCandidate& A = Out.Candidates[I];
			const FGroundPropCandidate& B = Again.Candidates[I];
			bSame = A.Cell == B.Cell && A.Point == B.Point && A.Height == B.Height && A.Along == B.Along && A.Prop == B.Prop && A.State == B.State && A.Score == B.Score;
		}
		auto Sorted = [](TArray<FGroundPropInstance> Instances)
		{
			Instances.Sort([](const FGroundPropInstance& L, const FGroundPropInstance& R) { return L.Prop != R.Prop ? L.Prop < R.Prop : L.Centre.X != R.Centre.X ? L.Centre.X < R.Centre.X : L.Centre.Y < R.Centre.Y; });
			return Instances;
		};
		const TArray<FGroundPropInstance> First = Sorted(Out.Instances);
		const TArray<FGroundPropInstance> Second = Sorted(Again.Instances);
		for (int32 I = 0; bSame && I < First.Num(); I++) bSame = First[I].Prop == Second[I].Prop && First[I].Frame.Equals(Second[I].Frame, 0.0) && First[I].Random == Second[I].Random;
		TestTrue(TEXT("again: the same, cell for cell and instance for instance"), bSame);
	}

	// A quarter of the density: a quarter of the tries (each cell's try is the same draw, so these are some of those).
	{
		Paint(0.25f, true);
		const FGroundPropLayout Quarter = LayoutGroundProps(Table, Tile, Field->PropField(), Field->GpuField());
		const double Ratio = Quarter.Attempts > 0 ? double(Out.Attempts) / double(Quarter.Attempts) : 0.0;
		AddInfo(FString::Printf(TEXT("density 1: %u tries, 0.25: %u (%.2f to 1)"), Out.Attempts, Quarter.Attempts, Ratio));
		TestTrue(FString::Printf(TEXT("density: 0.25 makes about a quarter of the tries (%.2f to 1)"), Ratio), Ratio > 3.6 && Ratio < 4.4);
	}

	// Split in four: the four tiles' kept ones are the whole tile's, cell for cell, prop for prop, where they stand. Sparse (density 0.1, type 2
	// only), so that no chain of props that meet runs past a margin.
	{
		Paint(0.1f, false);
		auto Keys = [](const FGroundPropLayout& Layout)
		{
			TMap<FIntPoint, const FGroundPropCandidate*> Found;
			for (const FGroundPropCandidate& C : Layout.Candidates) if (C.bInTile && C.State == EGroundPropState::Kept) Found.Add(C.Cell, &C);
			return Found;
		};
		const FGroundPropLayout Whole = LayoutGroundProps(Table, Tile, Field->PropField(), Field->GpuField());
		const TMap<FIntPoint, const FGroundPropCandidate*> WholeKept = Keys(Whole);
		TArray<FGroundPropLayout> Quarters;
		for (const FVector2D Min : { FVector2D(0.0, 0.0), FVector2D(6000.0, 0.0), FVector2D(0.0, 6000.0), FVector2D(6000.0, 6000.0) }) Quarters.Add(LayoutGroundProps(Table, GroundPropsWriteTests_Tile(World, Min, 6000.0), Field->PropField(), Field->GpuField()));
		int32 Count = 0;
		int32 Missing = 0;
		int32 Moved = 0;
		FString First;
		for (const FGroundPropLayout& Part : Quarters)
		{
			for (const TPair<FIntPoint, const FGroundPropCandidate*>& Pair : Keys(Part))
			{
				Count++;
				const FGroundPropCandidate* const* Same = WholeKept.Find(Pair.Key);
				if (!Same || (*Same)->Prop != Pair.Value->Prop)
				{
					if (Missing++ == 0) First = FString::Printf(TEXT("cell (%d, %d)"), Pair.Key.X, Pair.Key.Y);
					continue;
				}
				Moved += FVector2D::Distance((*Same)->Point, Pair.Value->Point) < 0.05 && FMath::Abs((*Same)->Height - Pair.Value->Height) < 0.05 && (*Same)->Along.Equals(Pair.Value->Along, 1e-3) ? 0 : 1;
			}
		}
		AddInfo(FString::Printf(TEXT("split: %d kept in the whole tile, %d in its quarters"), WholeKept.Num(), Count));
		TestTrue(TEXT("split: props"), WholeKept.Num() > 20);
		TestEqual(TEXT("split: as many in the quarters as in the whole"), Count, WholeKept.Num());
		TestEqual(FString::Printf(TEXT("split: kept in a quarter but not in the whole %s"), *First), Missing, 0);
		TestEqual(TEXT("split: kept in both, but not where the whole has it"), Moved, 0);
	}
	return true;
}

#endif
