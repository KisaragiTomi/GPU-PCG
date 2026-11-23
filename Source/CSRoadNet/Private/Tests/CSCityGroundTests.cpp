#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "AssetCompilingManager.h"
#include "CSCityBuildingActor.h"
#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityGroundKit.h"
#include "CSCityLayout.h"
#include "CSCityPathActor.h"
#include "CSCityStreetActor.h"
#include "CSCityTerrace.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSMesh.h"
#include "CSMeshRenderComponent.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Components/SplineComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Rendering/NaniteResources.h"
#include "RenderingThread.h"
#include "StaticMeshResources.h"
#include "Tests/AutomationEditorCommon.h"

namespace
{
using namespace CSCity;

constexpr double CSCityGroundTests_RoadY = 6000.0;
constexpr double CSCityGroundTests_HalfWidth = 500.0;
// A box of the height map well round the test tile's cells and their margin.
const FVector2D CSCityGroundTests_PaintMin(-3000.0, -3000.0);
const FVector2D CSCityGroundTests_PaintMax(18000.0, 18000.0);

// The kit's boxes without any mesh: the passes only need its shape.
FGroundKitShape CSCityGroundTests_Kit()
{
	FGroundKitShape Kit;
	// Planter, Planter2, CartShop, CartShop2, Stair, Path (EGroundSlot).
	const FBox Boxes[GroundSlots] = {
		FBox(FVector(0.0, 0.0, 0.0), FVector(300.0, 150.0, 100.0)),
		FBox(FVector(0.0, 0.0, 0.0), FVector(200.0, 200.0, 500.0)),
		FBox(FVector(0.0, 0.0, 0.0), FVector(240.0, 150.0, 260.0)),
		FBox(FVector(0.0, 0.0, 0.0), FVector(300.0, 150.0, 280.0)),
		FBox(FVector(0.0, 0.0, -300.0), FVector(300.0, 150.0, 0.0)),
		FBox(FVector(0.0, 0.0, -10.0), FVector(300.0, 300.0, 0.0)),
	};
	for (int32 Slot = 0; Slot < GroundSlots; Slot++)
	{
		Kit.bHas[Slot] = true;
		Kit.Bounds[Slot] = Boxes[Slot];
	}
	return Kit;
}

// A 120 m square at the origin with a road 10 m wide along X through its middle, rising Slope per cm: its pieces, and its surface and outer
// edges made of them, which are all the ground knows of it; and the height map, the terraces' edges and the paths of World round it, as a
// network's tile takes them.
FGroundTile CSCityGroundTests_Tile(UWorld* World, double Slope = 0.0)
{
	FGroundTile Tile;
	Tile.Min = FVector2D::ZeroVector;
	Tile.Size = 12000.0;
	for (double X = -6000.0; X < 18000.0; X += 800.0)
	{
		FGroundRoad& Piece = Tile.Roads.AddDefaulted_GetRef();
		Piece.A = FVector(X, CSCityGroundTests_RoadY, X * Slope);
		Piece.B = FVector(X + 800.0, CSCityGroundTests_RoadY, (X + 800.0) * Slope);
		Piece.HalfWidth = CSCityGroundTests_HalfWidth;
	}
	GroundSurfacesOfPieces(Tile.Roads, Tile.Surfaces, Tile.Borders);
	// A network's tile is a whole number of the 36 m cells; this one is not, and its last cells reach past it: the map round all of them, or
	// past the window they would find it unpainted and split all along there.
	const double Cells = FMath::CeilToDouble(Tile.Size / 3600.0) * 3600.0;
	GroundTerracesAndPaths(World, FBox2D(Tile.Min, Tile.Min + FVector2D(Cells)).ExpandBy(GroundTileMargin), Tile);
	return Tile;
}

FGroundLot CSCityGroundTests_Lot(double MinX, double MaxX, double MinY, double MaxY)
{
	FGroundLot Lot;
	Lot.Centre = FVector2D((MinX + MaxX) * 0.5, (MinY + MaxY) * 0.5);
	Lot.Front = FVector2D(0.0, -1.0);
	Lot.HalfWidth = (MaxX - MinX) * 0.5;
	Lot.HalfDepth = (MaxY - MinY) * 0.5;
	return Lot;
}

TArray<FBox> CSCityGroundTests_Props(const FGroundLayout& Layout)
{
	TArray<FBox> Out;
	for (const EGroundSlot Slot : { EGroundSlot::Planter, EGroundSlot::Planter2, EGroundSlot::CartShop, EGroundSlot::CartShop2 }) Out.Append(Layout.Boxes[int32(Slot)]);
	return Out;
}

double CSCityGroundTests_DistToOutline(const TArray<FVector2D>& Polygon, const FVector2D& P)
{
	double Best = TNumericLimits<double>::Max();
	for (int32 I = 0; I < Polygon.Num(); I++) Best = FMath::Min(Best, FVector2D::Distance(P, FMath::ClosestPointOnSegment2D(P, Polygon[I], Polygon[(I + 1) % Polygon.Num()])));
	return Best;
}

// How far a point is from the test road's outer edges (negative on it).
double CSCityGroundTests_RoadDist(const FVector2D& P)
{
	return FMath::Abs(P.Y - CSCityGroundTests_RoadY) - CSCityGroundTests_HalfWidth;
}

// Whether a face faces the test road's middle (the ground stands over the road there).
bool CSCityGroundTests_FacesRoad(const FGroundEdgePiece& Wall)
{
	return Wall.Facing.Y * (CSCityGroundTests_RoadY - Wall.A.Y) > 0.0;
}

// As the shader's ROAD_SINK: how far a face goes under a road's edge where the road is its lower side (on ground it ends on the top, CSCityGround.h
// 19.11).
constexpr double CSCityGroundTests_Sink = 5.0;

// The faces not on an edge of the map's ground as it is there (CSCityGround.h): two centimetres behind each, off the road, the map's
// height must be its top, where that is level; two in front of it, off the road, its bottom, where that is level (19.11: no sink into ground).
int32 CSCityGroundTests_FacesOff(const FGroundKitShape& Kit, const FGroundTile& Tile, const FGroundLayout& Out)
{
	TArray<FVector2D> Points;
	TArray<double> Levels;
	TArray<int32> Owners;
	for (int32 Index = 0; Index < Out.EdgeWalls.Num(); Index++)
	{
		const FGroundEdgePiece& Wall = Out.EdgeWalls[Index];
		const FVector2D Middle = 0.5 * (Wall.A + Wall.B);
		const FVector2D Behind = Middle - Wall.Facing * 2.0;
		const FVector2D Before = Middle + Wall.Facing * 2.0;
		if (FMath::IsNearlyEqual(Wall.TopA, Wall.TopB, 0.01) && CSCityGroundTests_RoadDist(Behind) > 1.0)
		{
			Points.Add(Behind);
			Levels.Add(Wall.TopA);
			Owners.Add(Index);
		}
		if (FMath::IsNearlyEqual(Wall.BottomA, Wall.BottomB, 0.01) && CSCityGroundTests_RoadDist(Before) > 1.0)
		{
			Points.Add(Before);
			Levels.Add(Wall.BottomA);
			Owners.Add(Index);
		}
	}
	const TArray<double> Heights = GroundHeights(Kit, Tile, Points);
	TSet<int32> Off;
	for (int32 I = 0; I < Heights.Num() && I < Levels.Num(); I++) if (!FMath::IsNearlyEqual(Heights[I], Levels[I], 0.5)) Off.Add(Owners[I]);
	return Off.Num();
}

// The highest of the drawn tops a point is in (cm), or none: by the pieces' own corners, not their boxes.
TOptional<double> CSCityGroundTests_TopIn(const FGroundLayout& Layout, const FVector2D& P)
{
	TOptional<double> Top;
	for (int32 I = 0; I + 4 <= Layout.TopCorners.Num(); I += 4)
	{
		// Convex, its corners round it either way: in it when on one side of every edge.
		bool bLeft = false;
		bool bRight = false;
		for (int32 K = 0; K < 4; K++)
		{
			const FVector2D A(Layout.TopCorners[I + K]);
			const FVector2D B(Layout.TopCorners[I + (K + 1) % 4]);
			const double Length = FVector2D::Distance(A, B);
			if (Length < 0.01) continue;
			const double Side = FVector2D::CrossProduct(B - A, P - A) / Length;
			bLeft |= Side > 0.01;
			bRight |= Side < -0.01;
		}
		if (!(bLeft && bRight)) Top = FMath::Max(Top.Get(TNumericLimits<double>::Lowest()), Layout.TopCorners[I].Z);
	}
	return Top;
}

// Points two centimetres either side of the lines the ground is cut along in the tile, every half metre: the map's levels' edges where the levels
// differ, and the test road's edges.
TArray<FVector2D> CSCityGroundTests_NearLines(const FGroundTile& Tile)
{
	TArray<FVector2D> Out;
	const FBox2D Box(Tile.Min, Tile.Min + FVector2D(Tile.Size));
	auto Along = [&Out, &Box](const FVector2D& A, const FVector2D& B)
	{
		const double Length = FVector2D::Distance(A, B);
		if (Length < 1.0) return;
		const FVector2D Dir = (B - A) / Length;
		const FVector2D Left(-Dir.Y, Dir.X);
		for (double T = 25.0; T < Length; T += 50.0) for (const double Off : { -2.0, 2.0 }) if (Box.IsInside(A + Dir * T + Left * Off)) Out.Add(A + Dir * T + Left * Off);
	};
	for (const FGroundTerraceEdge& Edge : Tile.TerraceEdges) if (Edge.bLeft && Edge.bRight && FMath::Abs(Edge.Left - Edge.Right) > 0.5) Along(Edge.A, Edge.B);
	for (const double Y : { CSCityGroundTests_RoadY - CSCityGroundTests_HalfWidth, CSCityGroundTests_RoadY + CSCityGroundTests_HalfWidth }) Along(FVector2D(Tile.Min.X, Y), FVector2D(Tile.Min.X + Tile.Size, Y));
	return Out;
}

// How many of Points the drawn tops have otherwise than the map (CSCityGround.h): off the road by more than a centimetre, in a piece at
// the map's height there, or in none where the map has none; on the road, in none. First: the first such, said.
int32 CSCityGroundTests_TopsOff(const FGroundKitShape& Kit, const FGroundTile& Tile, const FGroundLayout& Out, const TArray<FVector2D>& Points, FString& First)
{
	const TArray<double> Heights = GroundHeights(Kit, Tile, Points);
	int32 Off = 0;
	for (int32 I = 0; I < Points.Num() && I < Heights.Num(); I++)
	{
		const double Road = CSCityGroundTests_RoadDist(Points[I]);
		if (FMath::Abs(Road) <= 1.0) continue;
		const TOptional<double> Top = CSCityGroundTests_TopIn(Out, Points[I]);
		const bool bNone = Road < 0.0 || Heights[I] < GroundNone * 0.5;
		if (bNone ? !Top.IsSet() : Top.IsSet() && FMath::IsNearlyEqual(Top.GetValue(), Heights[I], 0.5)) continue;
		if (Off++ == 0) First = FString::Printf(TEXT("(%.1f, %.1f): map %.1f, drawn %s"), Points[I].X, Points[I].Y, Heights[I], Top.IsSet() ? *FString::Printf(TEXT("%.1f"), Top.GetValue()) : TEXT("none"));
	}
	return Off;
}
}

// The ground on its own, from the passes (CSCityGround.h): the field's height map and nothing else, the simplest mesh of it (19.9). Nothing
// painted, no ground; a level painted, its tops at its height wherever it is painted and never on the road, exactly to the road's edges, in big
// pieces away from it, a face on each of the road's edges where it stands over them, facing the road; level with the road, no faces; over a
// sloping road the faces change sides where the road passes the level's height; two levels, a face between them facing the lower, the tops
// exactly to it; half painted, none on the other half; free ground with planters, none on the road or by a plot.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundTest, "PCGPlugins.CSRoadNet.City.Ground",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	FGroundKitShape Kit = CSCityGroundTests_Kit();
	Kit.AutoPlanterChance = 0.0;
	const FVector2D South(3000.0, 3000.0);
	const FVector2D North(3000.0, 9000.0);

	// Nothing painted.
	{
		const FGroundTile Tile = CSCityGroundTests_Tile(World);
		const FGroundLayout Out = LayoutGround(Kit, Tile);
		TestEqual(TEXT("empty: no ground"), Out.Tops(), 0u);
		TestEqual(TEXT("empty: no walls"), Out.EdgeWalls.Num(), 0);
		const TArray<double> Heights = GroundHeights(Kit, Tile, { South });
		if (TestEqual(TEXT("empty: heights"), Heights.Num(), 1)) TestTrue(FString::Printf(TEXT("empty: none there (%.0f)"), Heights[0]), Heights[0] < GroundNone * 0.5);
	}

	// A level 1.5 m up all over.
	Field->SetTerraceInBox(CSCityGroundTests_PaintMin, CSCityGroundTests_PaintMax, 150.0f);
	{
		const FGroundTile Tile = CSCityGroundTests_Tile(World);
		const FGroundLayout Out = LayoutGround(Kit, Tile);
		int32 Holes = 0;
		int32 Off = 0;
		int32 OnRoad = 0;
		for (double Y = 75.0; Y < 12000.0; Y += 150.0)
		{
			for (double X = 75.0; X < 12000.0; X += 150.0)
			{
				const FVector2D P(X, Y);
				const TOptional<double> Top = CSCityGroundTests_TopIn(Out, P);
				const double Road = CSCityGroundTests_RoadDist(P);
				if (Road < -10.0) OnRoad += Top.IsSet() ? 1 : 0;
				if (Road < 10.0) continue;
				Holes += Top.IsSet() ? 0 : 1;
				Off += Top.IsSet() && FMath::Abs(Top.GetValue() - 150.0) > 0.5 ? 1 : 0;
			}
		}
		TestEqual(TEXT("level: holes off the road"), Holes, 0);
		TestEqual(TEXT("level: tops off its height"), Off, 0);
		TestEqual(TEXT("level: tops on the road"), OnRoad, 0);
		int32 Big = 0;
		for (int32 I = 0; I + 4 <= Out.TopCorners.Num(); I += 4)
		{
			FBox Box(ForceInit);
			for (int32 K = 0; K < 4; K++) Box += Out.TopCorners[I + K];
			Big += Box.GetSize().X > 1700.0 ? 1 : 0;
		}
		AddInfo(FString::Printf(TEXT("level: %u pieces of the ground's top, %d of 18 m or more"), Out.Tops(), Big));
		TestTrue(TEXT("level: 18 m pieces or bigger away from the road"), Big >= 4);
		TestTrue(TEXT("level: few pieces"), Out.Tops() < 300u);
		FString First;
		const int32 TopsOff = CSCityGroundTests_TopsOff(Kit, Tile, Out, CSCityGroundTests_NearLines(Tile), First);
		TestEqual(FString::Printf(TEXT("level: tops not exactly to the road's edges %s"), *First), TopsOff, 0);
		// On the road's two edges, facing the road, from under the road's edge up to the level.
		double Length = 0.0;
		int32 Stray = 0;
		int32 Facing = 0;
		int32 Tops = 0;
		for (const FGroundEdgePiece& Wall : Out.EdgeWalls)
		{
			Stray += FMath::Abs(CSCityGroundTests_RoadDist(Wall.A)) > 1.0 || FMath::Abs(CSCityGroundTests_RoadDist(Wall.B)) > 1.0 ? 1 : 0;
			Facing += CSCityGroundTests_FacesRoad(Wall) ? 0 : 1;
			Tops += FMath::IsNearlyEqual(Wall.TopA, 150.0, 0.5) && FMath::IsNearlyEqual(Wall.TopB, 150.0, 0.5) && FMath::IsNearlyEqual(Wall.BottomA, -CSCityGroundTests_Sink, 0.5) ? 0 : 1;
			Length += FVector2D::Distance(Wall.A, Wall.B);
		}
		AddInfo(FString::Printf(TEXT("level: %d faces, %.0f cm"), Out.EdgeWalls.Num(), Length));
		TestEqual(TEXT("level: faces off the road's edges"), Stray, 0);
		TestEqual(TEXT("level: faces facing away from the road"), Facing, 0);
		TestEqual(TEXT("level: faces not from the road up to the level"), Tops, 0);
		TestTrue(FString::Printf(TEXT("level: faces all along both edges in the tile (%.0f of 24000 cm)"), Length), FMath::Abs(Length - 24000.0) < 300.0);
		const TArray<double> Heights = GroundHeights(Kit, Tile, { South });
		if (TestEqual(TEXT("level: heights"), Heights.Num(), 1)) TestTrue(FString::Printf(TEXT("level: its height (%.1f)"), Heights[0]), FMath::IsNearlyEqual(Heights[0], 150.0, 0.5));
	}

	// Level with the road's edges.
	Field->SetTerraceInBox(CSCityGroundTests_PaintMin, CSCityGroundTests_PaintMax, 0.0f);
	{
		const FGroundLayout Out = LayoutGround(Kit, CSCityGroundTests_Tile(World));
		const TOptional<double> Top = CSCityGroundTests_TopIn(Out, South);
		if (TestTrue(TEXT("road's level: ground"), Top.IsSet())) TestTrue(FString::Printf(TEXT("road's level: at 0 (%.1f)"), Top.GetValue()), FMath::Abs(Top.GetValue()) < 0.5);
		TestEqual(TEXT("road's level: no faces"), Out.EdgeWalls.Num(), 0);
	}

	// A road rising 5 % (0 to 6 m across the tile), the level at 3 m: west of the middle the ground stands over the road's edges, faces hold it
	// up facing the road, their tops level; east the road stands over the ground, faces close its edges facing out, their tops along them.
	Field->SetTerraceInBox(CSCityGroundTests_PaintMin, CSCityGroundTests_PaintMax, 300.0f);
	{
		const FGroundLayout Out = LayoutGround(Kit, CSCityGroundTests_Tile(World, 0.05));
		double Over = 0.0;
		double Under = 0.0;
		int32 OverEast = 0;
		int32 UnderWest = 0;
		int32 Tops = 0;
		for (const FGroundEdgePiece& Wall : Out.EdgeWalls)
		{
			const double X = 0.5 * (Wall.A.X + Wall.B.X);
			const double Length = FVector2D::Distance(Wall.A, Wall.B);
			if (!CSCityGroundTests_FacesRoad(Wall))
			{
				Under += Length;
				UnderWest += X < 5950.0 ? 1 : 0;
				Tops += FMath::IsNearlyEqual(Wall.TopA, Wall.A.X * 0.05, 1.0) && FMath::IsNearlyEqual(Wall.TopB, Wall.B.X * 0.05, 1.0) ? 0 : 1;
			}
			else
			{
				Over += Length;
				OverEast += X > 6050.0 ? 1 : 0;
				Tops += FMath::IsNearlyEqual(Wall.TopA, 300.0, 0.5) && FMath::IsNearlyEqual(Wall.TopB, 300.0, 0.5) ? 0 : 1;
			}
		}
		AddInfo(FString::Printf(TEXT("sloping road: %.0f cm of face holding the ground up, %.0f cm closing the road's edges"), Over, Under));
		TestTrue(FString::Printf(TEXT("sloping road: the ground held up west of the middle (%.0f of 12000 cm)"), Over), FMath::Abs(Over - 12000.0) < 400.0);
		TestTrue(FString::Printf(TEXT("sloping road: the road's edges closed east of it (%.0f of 12000 cm)"), Under), FMath::Abs(Under - 12000.0) < 400.0);
		TestEqual(TEXT("sloping road: ground held up east of where the road passes it"), OverEast, 0);
		TestEqual(TEXT("sloping road: the road's edges closed west of it"), UnderWest, 0);
		TestEqual(TEXT("sloping road: faces' tops"), Tops, 0);
	}

	// Two levels: 1.5 m west of x = 60 m, 3 m east of it. A face along it off the road, facing west, from 1.5 m up to 3 m; the tops exactly to it.
	Field->SetTerraceInBox(CSCityGroundTests_PaintMin, FVector2D(6000.0, CSCityGroundTests_PaintMax.Y), 150.0f);
	Field->SetTerraceInBox(FVector2D(6000.0, CSCityGroundTests_PaintMin.Y), CSCityGroundTests_PaintMax, 300.0f);
	{
		const FGroundTile Tile = CSCityGroundTests_Tile(World);
		const FGroundLayout Out = LayoutGround(Kit, Tile);
		TestEqual(TEXT("two levels: faces off the map's edges"), CSCityGroundTests_FacesOff(Kit, Tile, Out), 0);
		FString First;
		const int32 TopsOff = CSCityGroundTests_TopsOff(Kit, Tile, Out, CSCityGroundTests_NearLines(Tile), First);
		TestEqual(FString::Printf(TEXT("two levels: tops not exactly to the lines %s"), *First), TopsOff, 0);
		double Length = 0.0;
		int32 Facing = 0;
		int32 Tops = 0;
		int32 OnRoad = 0;
		for (const FGroundEdgePiece& Wall : Out.EdgeWalls)
		{
			if (FMath::Abs(Wall.A.X - 6000.0) > 1.0 || FMath::Abs(Wall.B.X - 6000.0) > 1.0) continue;
			Length += FVector2D::Distance(Wall.A, Wall.B);
			Facing += Wall.Facing.X < -0.99 ? 0 : 1;
			Tops += FMath::IsNearlyEqual(Wall.TopA, 300.0, 0.5) && FMath::IsNearlyEqual(Wall.BottomA, 150.0, 0.5) ? 0 : 1;
			OnRoad += CSCityGroundTests_RoadDist(0.5 * (Wall.A + Wall.B)) < 0.0 ? 1 : 0;
		}
		AddInfo(FString::Printf(TEXT("two levels: %.0f cm of face between them"), Length));
		TestTrue(FString::Printf(TEXT("two levels: a face between them all along, but over the road (%.0f of 11000 cm)"), Length), FMath::Abs(Length - 11000.0) < 100.0);
		TestEqual(TEXT("two levels: faces not facing the lower"), Facing, 0);
		TestEqual(TEXT("two levels: faces not from the lower up to the higher"), Tops, 0);
		TestEqual(TEXT("two levels: faces on the road"), OnRoad, 0);
		const TOptional<double> West = CSCityGroundTests_TopIn(Out, South);
		const TOptional<double> East = CSCityGroundTests_TopIn(Out, FVector2D(9000.0, 3000.0));
		TestTrue(TEXT("two levels: the lower west"), West.IsSet() && FMath::IsNearlyEqual(West.GetValue(), 150.0, 0.5));
		TestTrue(TEXT("two levels: the higher east"), East.IsSet() && FMath::IsNearlyEqual(East.GetValue(), 300.0, 0.5));
	}

	// A level's edge across the road at a slant (CSCityGround.h), at each of several angles to it through (60 m, 60 m): the higher
	// level in the acute angle at one road's edge and in the obtuse one at the other. Every face stands on an edge of the map's ground as it is
	// there, none over the road; the tops go exactly to the road's edges and the level's.
	for (const double Degrees : { 15.0, 35.0, 60.0, 90.0, 120.0, 160.0 })
	{
		Field->SetTerraceInBox(CSCityGroundTests_PaintMin, CSCityGroundTests_PaintMax, 150.0f);
		const FString Case = FString::Printf(TEXT("slant %.0f"), Degrees);
		const FVector2D Through(6000.0, 6000.0);
		const FVector2D Way(FMath::Cos(FMath::DegreesToRadians(Degrees)), FMath::Sin(FMath::DegreesToRadians(Degrees)));
		const FVector2D Right(Way.Y, -Way.X);
		// East of the line, a long way along it each way: 3 m.
		Field->SetTerraceInPolygon({ Through - Way * 30000.0, Through + Way * 30000.0, Through + Way * 30000.0 + Right * 30000.0, Through - Way * 30000.0 + Right * 30000.0 }, 300.0f);
		const FGroundTile Tile = CSCityGroundTests_Tile(World);
		const FGroundLayout Out = LayoutGround(Kit, Tile);
		int32 OverRoad = 0;
		for (const FGroundEdgePiece& Wall : Out.EdgeWalls)
		{
			int32 Points = 0;
			for (const FVector2D& P : { Wall.A, Wall.B, 0.5 * (Wall.A + Wall.B) }) Points += CSCityGroundTests_RoadDist(P) < -1.0 ? 1 : 0;
			OverRoad += Points;
			if (Points > 0) AddInfo(FString::Printf(TEXT("%s: over the road: (%.1f, %.1f) - (%.1f, %.1f), facing (%.2f, %.2f), tops %.1f %.1f"), *Case, Wall.A.X, Wall.A.Y, Wall.B.X, Wall.B.Y,
				Wall.Facing.X, Wall.Facing.Y, Wall.TopA, Wall.TopB));
		}
		const int32 Off = CSCityGroundTests_FacesOff(Kit, Tile, Out);
		FString First;
		const int32 TopsOff = CSCityGroundTests_TopsOff(Kit, Tile, Out, CSCityGroundTests_NearLines(Tile), First);
		AddInfo(FString::Printf(TEXT("%s: %d faces, %u pieces of the tops, %d over the road, %d off the map's edges, %d points of the tops off %s"), *Case, Out.EdgeWalls.Num(), Out.Tops(), OverRoad, Off,
			TopsOff, *First));
		TestEqual(Case + TEXT(": faces over the road"), OverRoad, 0);
		TestEqual(Case + TEXT(": faces off the map's edges"), Off, 0);
		TestEqual(Case + TEXT(": tops not exactly to the lines"), TopsOff, 0);
	}
	// At 60 degrees, closely: the faces on the road's edges end where the level's edge crosses them, at their own levels' heights, and none goes
	// across it; there is a face along it.
	Field->SetTerraceInBox(CSCityGroundTests_PaintMin, CSCityGroundTests_PaintMax, 150.0f);
	{
		const FVector2D Through(6000.0, 6000.0);
		auto XAt = [&Through](double Y) { return Through.X + (Y - Through.Y) / FMath::Sqrt(3.0); };
		const double YLo = CSCityGroundTests_PaintMin.Y;
		const double YHi = CSCityGroundTests_PaintMax.Y;
		Field->SetTerraceInPolygon({ FVector2D(XAt(YLo), YLo), FVector2D(CSCityGroundTests_PaintMax.X, YLo), FVector2D(CSCityGroundTests_PaintMax.X, YHi), FVector2D(XAt(YHi), YHi) }, 300.0f);
		const FGroundTile Tile = CSCityGroundTests_Tile(World);
		// The level's edge as the map has it, straightened from its cells (CSCityTerrace.h): its pieces between the two levels near the road.
		TArray<const FGroundTerraceEdge*> Lines;
		for (const FGroundTerraceEdge& Edge : Tile.TerraceEdges)
		{
			if (!Edge.bLeft || !Edge.bRight || FMath::Abs(Edge.Left - Edge.Right) < 100.0) continue;
			if (FMath::Max(Edge.A.Y, Edge.B.Y) < CSCityGroundTests_RoadY - 2000.0 || FMath::Min(Edge.A.Y, Edge.B.Y) > CSCityGroundTests_RoadY + 2000.0) continue;
			Lines.Add(&Edge);
		}
		if (!TestTrue(TEXT("slant: the level's edge across the road"), Lines.Num() > 0)) return false;
		const FVector2D Way = (Lines[0]->B - Lines[0]->A).GetSafeNormal();
		// How far P is from the level's edge, by its nearest piece: positive on the higher level's side.
		auto Side = [&Lines](const FVector2D& P)
		{
			double Best = TNumericLimits<double>::Max();
			double Out = 0.0;
			for (const FGroundTerraceEdge* Edge : Lines)
			{
				const double Dist = FVector2D::Distance(P, FMath::ClosestPointOnSegment2D(P, Edge->A, Edge->B));
				if (Dist >= Best) continue;
				Best = Dist;
				const FVector2D Along = (Edge->B - Edge->A).GetSafeNormal();
				const FVector2D Higher = Edge->Left > Edge->Right ? FVector2D(-Along.Y, Along.X) : FVector2D(Along.Y, -Along.X);
				Out = FVector2D::DotProduct(P - Edge->A, Higher);
			}
			return Out;
		};
		const FGroundLayout Out = LayoutGround(Kit, Tile);
		int32 OverRoad = 0;
		int32 Across = 0;
		int32 Tops = 0;
		int32 AlongLine = 0;
		double Nearest[2] = { 1e9, 1e9 };
		for (const FGroundEdgePiece& Wall : Out.EdgeWalls)
		{
			for (const FVector2D& P : { Wall.A, Wall.B }) OverRoad += CSCityGroundTests_RoadDist(P) < -1.0 ? 1 : 0;
			const double SA = Side(Wall.A);
			const double SB = Side(Wall.B);
			if (FMath::Abs(CSCityGroundTests_RoadDist(Wall.A)) < 1.0 && FMath::Abs(CSCityGroundTests_RoadDist(Wall.B)) < 1.0)
			{
				// On a road's edge: one level's, ending where the level's edge crosses.
				Across += (SA < -1.0 && SB > 1.0) || (SA > 1.0 && SB < -1.0) ? 1 : 0;
				const bool bHigh = SA + SB > 0.0;
				Tops += FMath::IsNearlyEqual(Wall.TopA, bHigh ? 300.0 : 150.0, 0.5) ? 0 : 1;
				const int32 Edge = Wall.A.Y > CSCityGroundTests_RoadY ? 1 : 0;
				Nearest[Edge] = FMath::Min(Nearest[Edge], FMath::Min(FMath::Abs(SA), FMath::Abs(SB)));
				continue;
			}
			if (FMath::Abs(SA) > 1.0 || FMath::Abs(SB) > 1.0) continue;
			AlongLine++;
		}
		AddInfo(FString::Printf(TEXT("slant: the level's edge at %.1f degrees to the road, in %d pieces near it; %d faces, %d along it; the road's edges' faces end %.2f and %.2f cm from it"),
			FMath::RadiansToDegrees(FMath::Atan2(FMath::Abs(Way.Y), FMath::Abs(Way.X))), Lines.Num(), Out.EdgeWalls.Num(), AlongLine, Nearest[0], Nearest[1]));
		for (const FGroundTerraceEdge* Edge : Lines) AddInfo(FString::Printf(TEXT("slant: level's edge piece (%.1f, %.1f) - (%.1f, %.1f)"), Edge->A.X, Edge->A.Y, Edge->B.X, Edge->B.Y));
		for (const FGroundEdgePiece& Wall : Out.EdgeWalls)
		{
			if (FMath::Abs(CSCityGroundTests_RoadDist(Wall.A)) >= 1.0 || FMath::Abs(CSCityGroundTests_RoadDist(Wall.B)) >= 1.0) continue;
			if (FMath::Min(FMath::Abs(Side(Wall.A)), FMath::Abs(Side(Wall.B))) > 50.0) continue;
			AddInfo(FString::Printf(TEXT("slant: road's edge face (%.2f, %.2f) - (%.2f, %.2f), sides %.2f %.2f, facing (%.2f, %.2f), top %.1f"), Wall.A.X, Wall.A.Y, Wall.B.X, Wall.B.Y,
				Side(Wall.A), Side(Wall.B), Wall.Facing.X, Wall.Facing.Y, Wall.TopA));
		}
		FString First;
		const int32 TopsOff = CSCityGroundTests_TopsOff(Kit, Tile, Out, CSCityGroundTests_NearLines(Tile), First);
		TestEqual(TEXT("slant: faces over the road"), OverRoad, 0);
		TestEqual(TEXT("slant: faces on a road's edge across the level's edge"), Across, 0);
		TestEqual(TEXT("slant: faces on a road's edge not at their level"), Tops, 0);
		TestTrue(TEXT("slant: a face along the level's edge"), AlongLine > 0);
		TestEqual(TEXT("slant: faces off the map's edges"), CSCityGroundTests_FacesOff(Kit, Tile, Out), 0);
		TestEqual(FString::Printf(TEXT("slant: tops not exactly to the lines %s"), *First), TopsOff, 0);
		TestTrue(FString::Printf(TEXT("slant: faces on the road's edges end at the level's edge (%.2f, %.2f cm)"), Nearest[0], Nearest[1]), Nearest[0] < 1.0 && Nearest[1] < 1.0);
	}

	// Half painted, north of the road's middle: no ground south, and no face there.
	Field->ClearField();
	Field->SetTerraceInBox(FVector2D(CSCityGroundTests_PaintMin.X, CSCityGroundTests_RoadY), CSCityGroundTests_PaintMax, 150.0f);
	{
		const FGroundLayout Out = LayoutGround(Kit, CSCityGroundTests_Tile(World));
		TestFalse(TEXT("half: no ground south"), CSCityGroundTests_TopIn(Out, South).IsSet());
		const TOptional<double> Top = CSCityGroundTests_TopIn(Out, North);
		TestTrue(TEXT("half: ground north"), Top.IsSet() && FMath::IsNearlyEqual(Top.GetValue(), 150.0, 0.5));
		int32 Southern = 0;
		for (const FGroundEdgePiece& Wall : Out.EdgeWalls) Southern += Wall.A.Y < CSCityGroundTests_RoadY || Wall.B.Y < CSCityGroundTests_RoadY ? 1 : 0;
		TestEqual(TEXT("half: faces south"), Southern, 0);
		TestTrue(TEXT("half: faces on the north edge"), Out.EdgeWalls.Num() > 0);
	}

	// Free ground at the road's level: planters, none on the road or within the clearances, none by a plot, all on the ground.
	Field->SetTerraceInBox(CSCityGroundTests_PaintMin, CSCityGroundTests_PaintMax, 0.0f);
	{
		FGroundKitShape Planting = Kit;
		Planting.AutoPlanterChance = 1.0;
		FGroundTile Tile = CSCityGroundTests_Tile(World);
		const FGroundLot Plot = CSCityGroundTests_Lot(7000.0, 9000.0, 1000.0, 3000.0);
		Tile.Lots.Add(Plot);
		const FGroundLayout Out = LayoutGround(Planting, Tile);
		const TArray<FBox> Props = CSCityGroundTests_Props(Out);
		int32 NearRoad = 0;
		int32 ByPlot = 0;
		int32 Floating = 0;
		for (const FBox& Box : Props)
		{
			const FVector2D Centre(Box.GetCenter());
			NearRoad += CSCityGroundTests_RoadDist(Centre) < Planting.RoadClearance - 1.0 ? 1 : 0;
			const FVector2D Outside(FMath::Max(FMath::Abs(Centre.X - Plot.Centre.X) - Plot.HalfWidth, 0.0), FMath::Max(FMath::Abs(Centre.Y - Plot.Centre.Y) - Plot.HalfDepth, 0.0));
			ByPlot += Outside.Size() < Planting.BuildingClearance - 1.0 ? 1 : 0;
			Floating += FMath::Abs(Box.Min.Z) > 1.0 ? 1 : 0;
		}
		AddInfo(FString::Printf(TEXT("free ground: %d planters"), Props.Num()));
		TestTrue(TEXT("free ground: planters"), Props.Num() > 10);
		TestEqual(TEXT("free ground: planters near the road"), NearRoad, 0);
		TestEqual(TEXT("free ground: planters by the plot"), ByPlot, 0);
		TestEqual(TEXT("free ground: planters off the ground"), Floating, 0);
	}
	return true;
}

// The brush's side of the field: a dab paints the channel chosen within its radius and draws it on the map at once; each channel comes back as painted;
// painting Auto takes it off.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFieldBrushTest, "PCGPlugins.CSRoadNet.City.FieldBrush",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityFieldBrushTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	TestEqual(TEXT("nothing painted: an empty map"), Field->MapTiles(), 0);

	const FVector2D At(3200.0, 3200.0);
	Field->BrushRadius = 12.0f;
	Field->BrushChannel = ECSCityFieldChannel::GapStyle;
	Field->BrushGap = ECSCityGapStyle::NightMarket;
	Field->PaintDab(At);
	TestEqual(TEXT("dab: the middle"), Field->GapStyleAt(At), ECSCityGapStyle::NightMarket);
	TestEqual(TEXT("dab: within the radius"), Field->GapStyleAt(At + FVector2D(1000.0, 0.0)), ECSCityGapStyle::NightMarket);
	TestEqual(TEXT("dab: out of it"), Field->GapStyleAt(At + FVector2D(1600.0, 0.0)), ECSCityGapStyle::Auto);
	TestEqual(TEXT("dab: round, not its corner"), Field->GapStyleAt(At + FVector2D(1100.0, 1100.0)), ECSCityGapStyle::Auto);
	const int32 Tiles = Field->MapTiles();
	TestTrue(TEXT("dab: on the map at once"), Tiles > 0);
	Field->EndPaintStroke();
	TestTrue(TEXT("dab: on the GPU"), Field->GpuBytes() > 0);

	// A dab of another channel leaves the first alone, and its own map shows it.
	Field->BrushChannel = ECSCityFieldChannel::CornerStyle;
	Field->BrushCorner = ECSCityCornerStyle::Round;
	TestEqual(TEXT("corner channel: nothing on its map yet"), Field->MapTiles(), 0);
	Field->PaintDab(At);
	TestEqual(TEXT("corner channel: painted"), Field->CornerStyleAt(At), ECSCityCornerStyle::Round);
	TestEqual(TEXT("corner channel: the gap style left alone"), Field->GapStyleAt(At), ECSCityGapStyle::NightMarket);
	TestTrue(TEXT("corner channel: on its map"), Field->MapTiles() > 0);
	Field->BrushChannel = ECSCityFieldChannel::Overhang;
	Field->BrushOverhang = ECSCityOverhangField::Never;
	Field->PaintDab(At);
	TestEqual(TEXT("overhang channel: painted"), Field->OverhangAt(At), ECSCityOverhangField::Never);
	Field->BrushChannel = ECSCityFieldChannel::Elevation;
	Field->BrushElevation = -2.5f;
	Field->PaintDab(At);
	TestEqual(TEXT("elevation channel: painted"), Field->ElevationAt(At), -2.5f);
	TestEqual(TEXT("elevation channel: goes as low as it says"), Field->MaxElevation(), 250.0);
	Field->EndPaintStroke();

	// Painting the off value takes it off, and an empty page goes.
	Field->BrushElevation = 0.0f;
	Field->PaintDab(At);
	Field->BrushChannel = ECSCityFieldChannel::Overhang;
	Field->BrushOverhang = ECSCityOverhangField::Unset;
	Field->PaintDab(At);
	Field->BrushChannel = ECSCityFieldChannel::CornerStyle;
	Field->BrushCorner = ECSCityCornerStyle::Auto;
	Field->PaintDab(At);
	Field->BrushChannel = ECSCityFieldChannel::GapStyle;
	Field->BrushGap = ECSCityGapStyle::Auto;
	Field->PaintDab(At);
	Field->EndPaintStroke();
	TestEqual(TEXT("off again: a clear map"), Field->MapTiles(), 0);
	TestEqual(TEXT("off again: no pages"), Field->NumPages, 0);
	return true;
}

// On a network (CSCityGround.h): nothing painted, no ground; the height map filled from the roads (what was painted before left as it was,
// by the road its height in whole levels, none past the kit's reach), ground tiles over it, drawn, and the height there; an unchanged rebuild
// writes none; painting the field's gap style writes only the tiles near it; vacant plots leave fewer buildings; off, it goes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundNetworkTest, "PCGPlugins.CSRoadNet.City.GroundNetwork",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundNetworkTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UCSCityGroundKit* Kit = UCSCityGroundKit::Default();
	if (!Kit)
	{
		AddWarning(TEXT("no ground kit: run Scripts/NightCity/MakeNCSimpleModules.py (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->TileSize = 64.0f;
	Network->bBatchBuildings = true;
	Network->bBuildGround = true;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->Lots.Seed = 3;

	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!TestNotNull(TEXT("road"), Road)) return false;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = TEXT("Medium Road");
	Road->Spline->SetSplinePoints({ FVector(0.0, 0.0, 0.0), FVector(12000.0, 0.0, 600.0) }, ESplineCoordinateSpace::World);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);

	// The ground's tops are the tiles' meshes, with the walls (CSCityGround.h).
	auto GroundTriangles = [&]()
	{
		CSMeshWrite::LandMeshWrites();
		int32 Count = 0;
		for (UCSMeshRenderComponent* Component : CSRoadTest::Built<UCSMeshRenderComponent>(Network)) if (Component->GetName().StartsWith(TEXT("GroundTile")) && Component->GetGpuMesh()) Count += Component->GetGpuMesh()->GetTriangleCountSync();
		return Count;
	};

	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	TestEqual(TEXT("nothing painted: no ground tiles"), Network->NumGroundTiles, 0);
	TestEqual(TEXT("nothing painted: no ground drawn"), GroundTriangles(), 0);

	// Painted before the fill: a square sunk 75 cm by the road, which stays as it is.
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Field->SetTerraceInBox(FVector2D(3000.0, 3000.0), FVector2D(4000.0, 4000.0), -75.0f);
	Network->FillGroundHeightMap();
	TestEqual(TEXT("filled: error"), Network->LastError, FString());
	float Top = 0.0f;
	TestTrue(TEXT("filled: what was painted stays"), Field->TerraceAt(FVector2D(3500.0, 3500.0), Top) && FMath::IsNearlyEqual(Top, -75.0f));
	// By the road where it is 3 m up: the map at 3 m to the nearest of the kit's levels.
	const double Expected = FMath::RoundToDouble(300.0 / FMath::Max(double(Kit->LevelStep), 10.0)) * FMath::Max(double(Kit->LevelStep), 10.0);
	if (TestTrue(TEXT("filled: by the road"), Field->TerraceAt(FVector2D(6000.0, 2000.0), Top))) TestTrue(FString::Printf(TEXT("filled: at the road's height in whole levels (%.0f, %.0f)"), Top, Expected), FMath::IsNearlyEqual(double(Top), Expected, 0.5));
	TestFalse(TEXT("filled: none past its reach"), Field->TerraceAt(FVector2D(6000.0, 20000.0), Top));

	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const int32 Tiles = Network->NumGroundTiles;
	TestTrue(TEXT("built: ground tiles"), Tiles >= 4);
	TestEqual(TEXT("built: every one written"), Network->GroundTilesRebuilt, Tiles);
	const int32 Triangles = GroundTriangles();
	AddInfo(FString::Printf(TEXT("%d ground tiles, %d triangles of ground, %d buildings"), Tiles, Triangles, Network->NumBuildings));
	TestTrue(TEXT("built: the ground drawn, as the tiles' meshes"), Triangles > 1000);
	double Height = 0.0;
	if (TestTrue(TEXT("query: answered"), Network->GroundHeightAt(FVector2D(6000.0, 2000.0), Height))) TestTrue(FString::Printf(TEXT("query: the map's height (%.1f)"), Height), FMath::IsNearlyEqual(Height, Expected, 0.5));
	const int32 Everyone = Network->NumBuildings;
	TestTrue(TEXT("built: buildings"), Everyone > 0);

	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("again: nothing written"), Network->GroundTilesRebuilt, 0);

	// The gap style painted over part of it, and the ground over that written again, not all of it.
	Field->SetGapStyleInBox(FVector2D(1000.0, 1500.0), FVector2D(1800.0, 2300.0), ECSCityGapStyle::NightMarket);
	Network->Rebuild();
	Network->FinishWrites();
	const int32 Painted = Network->GroundTilesRebuilt;
	AddInfo(FString::Printf(TEXT("painted a 8 m square: %d of %d ground tiles written"), Painted, Tiles));
	TestTrue(TEXT("painted: written again"), Painted > 0);
	TestTrue(TEXT("painted: only those near it"), Painted < Tiles);

	// Tile sizes of their own for the ground and the buildings, changed while it stands, by a tick's build (which does not wait): the old
	// tiles are still drawn while the new ones are on their way, and go once those have landed; the same buildings stand.
	auto GroundMeshes = [&]()
	{
		int32 Count = 0;
		for (UCSMeshRenderComponent* Component : CSRoadTest::Built<UCSMeshRenderComponent>(Network)) Count += Component->GetName().StartsWith(TEXT("GroundTile")) && Component->GetGpuMesh() ? 1 : 0;
		return Count;
	};
	const int32 Standing = Network->NumBuildings;
	const int32 MeshesBefore = GroundMeshes();
	TestEqual(TEXT("before resizing: the ground tiles' size from the roads'"), Network->GroundTileSizeInUse, 72.0f);
	TestEqual(TEXT("before resizing: no old tiles"), Network->NumOldTiles, 0);
	Network->GroundTileSize = 36.0f;
	Network->BuildingTileSize = 32.0f;
	Network->RequestRebuild();
	Network->Tick(0.0f);
	Network->Tick(0.0f);
	TestTrue(TEXT("resized, on its way: the old tiles kept"), Network->NumOldTiles > 0);
	TestTrue(TEXT("resized, on its way: the old ground still drawn"), MeshesBefore > 0 && GroundMeshes() >= MeshesBefore);
	CSRoadTest::TickBuild(Network);
	Network->FinishWrites();
	TestEqual(TEXT("resized: error"), Network->LastError, FString());
	TestEqual(TEXT("resized: no old tiles left"), Network->NumOldTiles, 0);
	TestEqual(TEXT("resized: the ground tiles' size in use"), Network->GroundTileSizeInUse, 36.0f);
	TestTrue(FString::Printf(TEXT("resized: more ground tiles, %d after %d"), Network->NumGroundTiles, Tiles), Network->NumGroundTiles > Tiles);
	TestTrue(TEXT("resized: the ground drawn"), GroundTriangles() > 1000);
	TestEqual(TEXT("resized: a mesh a tile at most"), GroundMeshes() <= Network->NumGroundTiles, true);
	TestEqual(TEXT("resized: the same buildings"), Network->NumBuildings, Standing);
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("resized, again: nothing written"), Network->GroundTilesRebuilt, 0);

	// Plots left empty.
	Network->Lots.Vacancy = 0.5f;
	Network->Rebuild();
	Network->FinishWrites();
	TestTrue(FString::Printf(TEXT("vacant: fewer buildings, %d of %d"), Network->NumBuildings, Everyone), Network->NumBuildings < Everyone && Network->NumBuildings > 0);

	Network->bBuildGround = false;
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("off: no ground tiles"), Network->NumGroundTiles, 0);
	CSMeshWrite::LandMeshWrites();
	int32 Left = 0;
	for (const UCSGpuInstancedMeshComponent* Component : CSRoadTest::Built<UCSGpuInstancedMeshComponent>(Network)) Left += Component->GetName().StartsWith(TEXT("GroundTile")) ? 1 : 0;
	TestEqual(TEXT("off: no components"), Left, 0);
	TestEqual(TEXT("off: no ground meshes"), GroundTriangles(), 0);
	return true;
}

// On a network, a road steeper than the kit's StepSlope (30 %): the height map's fill by it stands in levels, each the road's own level height
// apart (CSCityGround.h, 19). The road's grade is its network curve's, in the network's units: read as the world's it came to 0 (17.6).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundSteepRoadTest, "PCGPlugins.CSRoadNet.City.GroundSteepRoad",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundSteepRoadTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UCSCityGroundKit* Kit = UCSCityGroundKit::Default();
	if (!Kit)
	{
		AddWarning(TEXT("no ground kit: run Scripts/NightCity/MakeNCSimpleModules.py (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->TileSize = 64.0f;
	Network->bBatchBuildings = true;
	Network->bBuildGround = true;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->Lots.Seed = 3;
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!TestNotNull(TEXT("road"), Road)) return false;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = TEXT("Medium Road");
	Road->Spline->SetSplinePoints({ FVector(0.0, 0.0, 0.0), FVector(9000.0, 0.0, 2700.0) }, ESplineCoordinateSpace::World);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	Network->FillGroundHeightMap();
	TestEqual(TEXT("filled: error"), Network->LastError, FString());

	// 45 m off its middle, along it: steps of 0.3 x LevelSpacing in whole flights (at least LevelStep), nothing else jumps.
	const double Flight = FMath::Max(double(Kit->StairRise), 1.0);
	const double Want = FMath::Max(double(Kit->LevelStep), FMath::CeilToDouble(0.3 * Kit->LevelSpacing * 100.0 / Flight - 0.01) * Flight);
	int32 Steps = 0;
	int32 Off = 0;
	int32 Asked = 0;
	double Last = 0.0;
	bool bLast = false;
	for (double X = 1500.0; X <= 7500.0; X += 25.0)
	{
		double Height = 0.0;
		if (!Network->GroundHeightAt(FVector2D(X, 4500.0), Height)) continue;
		Asked++;
		const double Jump = FMath::Abs(Height - Last);
		if (bLast && Jump > 50.0)
		{
			Steps++;
			Off += FMath::IsNearlyEqual(Jump, Want, 1.0) ? 0 : 1;
		}
		Last = Height;
		bLast = true;
	}
	AddInfo(FString::Printf(TEXT("steep: %d heights, %d steps (%d not %.0f cm)"), Asked, Steps, Off, Want));
	TestTrue(TEXT("steep: heights answered"), Asked > 200);
	TestTrue(TEXT("steep: the map by it in levels"), Steps >= 4);
	TestEqual(TEXT("steep: each step the road's own level height"), Off, 0);
	return true;
}

// Terraces in the ground (CSCityGround.h, 19), over a level painted at the road's height: a raised square's top is level at its height
// and the ground round it at the road's; its sides are walls along its outline facing out, as long as it goes round, and no wall of the grid's;
// turned 30 degrees, every wall runs at 30 or 120; sunk, the walls face in; cut by the road, walls on the road's edges where it crosses them and
// none on the road; a path over its side gets as many flights as the drop takes, going down from the edge, and paving.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceGroundTest, "PCGPlugins.CSRoadNet.City.TerraceGround",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceGroundTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	FGroundKitShape Kit = CSCityGroundTests_Kit();
	Kit.AutoPlanterChance = 0.0;
	auto Base = [&]()
	{
		Field->ClearField();
		Field->SetTerraceInBox(CSCityGroundTests_PaintMin, CSCityGroundTests_PaintMax, 0.0f);
	};

	const TArray<FVector2D> Square = { FVector2D(3000.0, 8000.0), FVector2D(6000.0, 8000.0), FVector2D(6000.0, 11000.0), FVector2D(3000.0, 11000.0) };
	const FVector2D Middle(4500.0, 9500.0);
	Base();
	Field->SetTerraceInPolygon(Square, 150.0f);
	{
		const FGroundTile Tile = CSCityGroundTests_Tile(World);
		TestEqual(TEXT("raised: four straight edges"), Tile.TerraceEdges.Num(), 4);
		const TArray<double> Heights = GroundHeights(Kit, Tile, { Middle, FVector2D(4500.0, 7600.0) });
		if (TestEqual(TEXT("raised: heights"), Heights.Num(), 2))
		{
			TestTrue(FString::Printf(TEXT("raised: its top level at 150 (%.1f)"), Heights[0]), FMath::IsNearlyEqual(Heights[0], 150.0, 1.0));
			TestTrue(FString::Printf(TEXT("raised: the ground before it at the road's (%.1f)"), Heights[1]), FMath::Abs(Heights[1]) < 1.0);
		}
		const FGroundLayout Out = LayoutGround(Kit, Tile);
		const TOptional<double> Top = CSCityGroundTests_TopIn(Out, Middle);
		if (TestTrue(TEXT("raised: ground on it"), Top.IsSet())) TestTrue(FString::Printf(TEXT("raised: on its top (%.1f)"), Top.GetValue()), FMath::IsNearlyEqual(Top.GetValue(), 150.0, 1.0));
		double Highest = TNumericLimits<double>::Lowest();
		for (const FVector& Corner : Out.TopCorners) Highest = FMath::Max(Highest, Corner.Z);
		TestTrue(FString::Printf(TEXT("raised: no ground over its top (%.1f)"), Highest), Highest < 151.0);
		double Length = 0.0;
		int32 Off = 0;
		int32 Inward = 0;
		for (const FGroundEdgePiece& Wall : Out.EdgeWalls)
		{
			const FVector2D Centre = 0.5 * (Wall.A + Wall.B);
			Length += FVector2D::Distance(Wall.A, Wall.B);
			Off += CSCityGroundTests_DistToOutline(Square, Centre) > 60.0 ? 1 : 0;
			Inward += Wall.Facing.Dot(Centre - Middle) < 0.0 ? 1 : 0;
		}
		AddInfo(FString::Printf(TEXT("raised: %d faces, %.0f cm of face round 12000 cm"), Out.EdgeWalls.Num(), Length));
		TestTrue(TEXT("raised: walls"), Out.EdgeWalls.Num() > 0);
		TestTrue(FString::Printf(TEXT("raised: walls all the way round (%.0f)"), Length), Length > 11400.0 && Length < 12600.0);
		TestEqual(TEXT("raised: walls off its outline"), Off, 0);
		TestEqual(TEXT("raised: walls facing in"), Inward, 0);
		FString First;
		const int32 TopsOff = CSCityGroundTests_TopsOff(Kit, Tile, Out, CSCityGroundTests_NearLines(Tile), First);
		TestEqual(FString::Printf(TEXT("raised: tops not exactly to its outline %s"), *First), TopsOff, 0);
	}

	// A path up its south side: two flights for 150 cm, cut into it from the edge north (the stairs stay within the terrace), in a well walled
	// on both sides and at its top end, no ground of the top over it; and paving.
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("path"), Path)) return false;
	Path->Width = 3.0f;
	Path->Path->SetSplinePoints({ FVector(4500.0, 7000.0, 0.0), FVector(4500.0, 9500.0, 0.0) }, ESplineCoordinateSpace::World);
	{
		const FGroundLayout Out = LayoutGround(Kit, CSCityGroundTests_Tile(World));
		TestEqual(TEXT("path: two flights for 150 cm"), Out.Stairs(), 2u);
		const double Run = 2.0 * Kit.Bounds[int32(EGroundSlot::Stair)].GetSize().Y;
		int32 Misplaced = 0;
		for (const FBox& Box : Out.Boxes[int32(EGroundSlot::Stair)]) Misplaced += FMath::Abs(Box.GetCenter().X - 4500.0) > 30.0 || Box.Min.Y < 7995.0 || Box.Max.Y > 8000.0 + Run + 5.0 ? 1 : 0;
		TestEqual(TEXT("path: flights within the terrace, up north from its edge"), Misplaced, 0);
		double TopStep = TNumericLimits<double>::Lowest();
		for (const FBox& Box : Out.Boxes[int32(EGroundSlot::Stair)]) TopStep = FMath::Max(TopStep, Box.Max.Z);
		TestTrue(FString::Printf(TEXT("path: the top step at the top (%.1f)"), TopStep), FMath::IsNearlyEqual(TopStep, 150.0, 1.0));
		const TOptional<double> InWell = CSCityGroundTests_TopIn(Out, FVector2D(4500.0, 8000.0 + Run * 0.5));
		if (TestTrue(TEXT("path: ground in the well"), InWell.IsSet())) TestTrue(FString::Printf(TEXT("path: the well's floor at the ground's, not the top (%.1f)"), InWell.GetValue()), FMath::Abs(InWell.GetValue()) < 3.0);
		const TOptional<double> Beyond = CSCityGroundTests_TopIn(Out, FVector2D(4500.0, 8000.0 + Run + 100.0));
		if (TestTrue(TEXT("path: the top past the stairs"), Beyond.IsSet())) TestTrue(FString::Printf(TEXT("path: the top past the stairs (%.1f)"), Beyond.GetValue()), FMath::IsNearlyEqual(Beyond.GetValue(), 150.0, 2.0));
		// The well's walls: along both its sides and across its top end; none across its mouth.
		int32 Sides = 0;
		int32 End = 0;
		int32 Mouth = 0;
		for (const FGroundEdgePiece& Wall : Out.EdgeWalls)
		{
			const FVector2D Centre = 0.5 * (Wall.A + Wall.B);
			const bool bAlongY = FMath::Abs(Wall.B.X - Wall.A.X) < 0.02 * FVector2D::Distance(Wall.A, Wall.B);
			Sides += bAlongY && FMath::Abs(FMath::Abs(Centre.X - 4500.0) - 150.0) < 5.0 && Centre.Y > 8000.0 && Centre.Y < 8000.0 + Run + 60.0 ? 1 : 0;
			End += !bAlongY && FMath::Abs(Centre.Y - (8000.0 + Run)) < 5.0 && FMath::Abs(Centre.X - 4500.0) < 30.0 ? 1 : 0;
			Mouth += !bAlongY && FMath::Abs(Centre.Y - 8000.0) < 5.0 && FMath::Abs(Centre.X - 4500.0) < 140.0 ? 1 : 0;
		}
		TestTrue(FString::Printf(TEXT("path: the well walled along its sides (%d)"), Sides), Sides >= 2);
		TestTrue(FString::Printf(TEXT("path: the well walled at its top end (%d)"), End), End >= 1);
		TestEqual(TEXT("path: no wall across the well's mouth"), Mouth, 0);
		TestTrue(TEXT("path: paving"), Out.Paths() > 0u);
	}
	Path->Destroy();

	// Turned 30 degrees: every wall at 30 or 120.
	Base();
	TArray<FVector2D> Turned;
	for (const FVector2D& Corner : { FVector2D(-1500.0, -900.0), FVector2D(1500.0, -900.0), FVector2D(1500.0, 900.0), FVector2D(-1500.0, 900.0) }) Turned.Add(Middle + Corner.GetRotated(30.0));
	Field->SetTerraceInPolygon(Turned, 225.0f);
	{
		const FGroundTile Tile = CSCityGroundTests_Tile(World);
		const FGroundLayout Out = LayoutGround(Kit, Tile);
		int32 Askew = 0;
		for (const FGroundEdgePiece& Wall : Out.EdgeWalls)
		{
			const FVector2D X = Wall.B - Wall.A;
			double Angle = FMath::RadiansToDegrees(FMath::Atan2(X.Y, X.X));
			Angle = FMath::Fmod(Angle + 360.0, 90.0);
			Askew += FMath::Min(FMath::Abs(Angle - 30.0), FMath::Abs(Angle + 60.0 - 90.0)) > 1.5 ? 1 : 0;
		}
		TestTrue(TEXT("turned: walls"), Out.EdgeWalls.Num() > 0);
		TestEqual(TEXT("turned: walls not at 30 or 120 degrees"), Askew, 0);
		FString First;
		const int32 TopsOff = CSCityGroundTests_TopsOff(Kit, Tile, Out, CSCityGroundTests_NearLines(Tile), First);
		AddInfo(FString::Printf(TEXT("turned: %u pieces of the tops, %d faces"), Out.Tops(), Out.EdgeWalls.Num()));
		TestEqual(FString::Printf(TEXT("turned: tops not exactly to its outline %s"), *First), TopsOff, 0);
	}

	// Sunk 150 cm: level at the bottom, the walls facing in.
	Base();
	Field->SetTerraceInPolygon(Square, -150.0f);
	{
		const FGroundTile Tile = CSCityGroundTests_Tile(World);
		const TArray<double> Heights = GroundHeights(Kit, Tile, { Middle });
		if (TestEqual(TEXT("sunk: heights"), Heights.Num(), 1)) TestTrue(FString::Printf(TEXT("sunk: its bottom at -150 (%.1f)"), Heights[0]), FMath::IsNearlyEqual(Heights[0], -150.0, 1.0));
		const FGroundLayout Out = LayoutGround(Kit, Tile);
		int32 Outward = 0;
		for (const FGroundEdgePiece& Wall : Out.EdgeWalls)
		{
			const FVector2D Centre = 0.5 * (Wall.A + Wall.B);
			Outward += Wall.Facing.Dot(Middle - Centre) < 0.0 ? 1 : 0;
		}
		TestTrue(TEXT("sunk: walls"), Out.EdgeWalls.Num() > 0);
		TestEqual(TEXT("sunk: walls facing out"), Outward, 0);
		FString First;
		const int32 TopsOff = CSCityGroundTests_TopsOff(Kit, Tile, Out, CSCityGroundTests_NearLines(Tile), First);
		TestEqual(FString::Printf(TEXT("sunk: tops not exactly to its outline %s"), *First), TopsOff, 0);
	}

	// Cut by the road (along y = 60 m, 5 m each side of its middle), 2 m up: walls on the road's edges where it crosses them, none on the road.
	Base();
	const TArray<FVector2D> Across = { FVector2D(3000.0, 4000.0), FVector2D(6000.0, 4000.0), FVector2D(6000.0, 8000.0), FVector2D(3000.0, 8000.0) };
	Field->SetTerraceInPolygon(Across, 200.0f);
	{
		const FGroundLayout Out = LayoutGround(Kit, CSCityGroundTests_Tile(World));
		double AlongRoad = 0.0;
		int32 OnRoad = 0;
		for (const FGroundEdgePiece& Wall : Out.EdgeWalls)
		{
			const FVector2D Centre = 0.5 * (Wall.A + Wall.B);
			if (FMath::Abs(CSCityGroundTests_RoadDist(Centre)) < 2.0 && FMath::Abs(Wall.B.Y - Wall.A.Y) < 1.0) AlongRoad += FVector2D::Distance(Wall.A, Wall.B);
			OnRoad += CSCityGroundTests_RoadDist(Centre) < -20.0 ? 1 : 0;
		}
		AddInfo(FString::Printf(TEXT("cut: %.0f cm of wall on the road's edges, of %d pieces"), AlongRoad, Out.EdgeWalls.Num()));
		TestTrue(FString::Printf(TEXT("cut: walls on the road's edges where it crosses them (%.0f of 6000 cm)"), AlongRoad), FMath::Abs(AlongRoad - 6000.0) < 200.0);
		TestEqual(TEXT("cut: walls on the road"), OnRoad, 0);
	}
	return true;
}

// Plots among paths and terraces (CSCityGround.h): none is built over a path or within its clearance; one wholly on a terrace stands on
// its top; one across a terrace's side is left empty; the rest as ever.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotSitesTest, "PCGPlugins.CSRoadNet.City.LotSites",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityLotSitesTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;

	// Plots 18 m wide along both sides of a street on y = 0, from 8 m off its middle.
	FRoadLine Street;
	Street.Id = 7;
	Street.HalfWidth = 500.0;
	for (int32 S = 0; S <= 15; S++) Street.Points.Add(FVector(800.0 * S, 0.0, 0.0));
	FLotSettings Settings;
	Settings.Frontage = 1800.0;
	Settings.Gap = 0.0;
	Settings.bFill = false;
	const TArray<FLot> Lots = LayoutLots({ Street }, {}, {}, Settings);
	if (!TestTrue(TEXT("plots"), Lots.Num() >= 10)) return false;

	{
		double Top = 0.0;
		int32 NotGround = 0;
		const FLotObstacles None = GroundLotObstacles(World);
		for (const FLot& Lot : Lots) NotGround += LotSite(Lot, None, Top) == ELotSite::Ground ? 0 : 1;
		TestEqual(TEXT("nothing painted, no path: every plot as ever"), NotGround, 0);
	}

	// A terrace over the north side's first plots and part of the next, and a path north from the street at x = 90 m.
	const double Edge = 5000.0;
	Field->SetTerraceInBox(FVector2D(-2000.0, 300.0), FVector2D(Edge, 4000.0), 150.0f);
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("path"), Path)) return false;
	Path->Width = 3.0f;
	Path->Path->SetSplinePoints({ FVector(9000.0, 400.0, 0.0), FVector(9000.0, 4000.0, 0.0) }, ESplineCoordinateSpace::World);
	const FLotObstacles Obstacles = GroundLotObstacles(World);
	TestTrue(TEXT("the path's pieces"), Obstacles.Paths.Num() > 0);

	int32 OnTerrace = 0;
	int32 WrongTop = 0;
	int32 Straddling = 0;
	int32 Built = 0;
	int32 OverPath = 0;
	int32 SouthTouched = 0;
	for (const FLot& Lot : Lots)
	{
		double Top = 0.0;
		const ELotSite Site = LotSite(Lot, Obstacles, Top);
		FBox2D Box(ForceInit);
		for (const FVector2D& Corner : Lot.Corners) Box += Corner;
		const bool bNorth = Lot.Centre.Y > 0.0;
		const bool bNearPath = bNorth && Box.Min.X < 9000.0 + 150.0 + LotPathClearance && Box.Max.X > 9000.0 - 150.0 - LotPathClearance;
		const bool bAcross = bNorth && Box.Min.X < Edge && Box.Max.X > Edge;
		const bool bUnder = bNorth && Box.Max.X <= Edge;
		if (!bNorth)
		{
			SouthTouched += Site == ELotSite::Ground ? 0 : 1;
			continue;
		}
		if (bNearPath)
		{
			OverPath += Site == ELotSite::None ? 0 : 1;
			continue;
		}
		if (bAcross) Straddling += Site == ELotSite::None ? 1 : 0;
		if (bUnder)
		{
			OnTerrace += Site == ELotSite::Terrace ? 1 : 0;
			WrongTop += Site == ELotSite::Terrace && !FMath::IsNearlyEqual(Top, 150.0, 0.01) ? 1 : 0;
		}
		Built += !bAcross && !bUnder && Site == ELotSite::Ground ? 1 : 0;
	}
	AddInfo(FString::Printf(TEXT("%d plots: %d on the terrace, %d across its side left empty, %d as ever"), Lots.Num(), OnTerrace, Straddling, Built));
	TestTrue(TEXT("plots wholly on the terrace stand on it"), OnTerrace >= 2);
	TestEqual(TEXT("plots on the terrace at another height"), WrongTop, 0);
	TestTrue(TEXT("the plot across the terrace's side is left empty"), Straddling >= 1);
	TestEqual(TEXT("plots built over the path or within its clearance"), OverPath, 0);
	TestTrue(TEXT("the rest of the north side as ever"), Built >= 1);
	TestEqual(TEXT("the south side touched"), SouthTouched, 0);
	return true;
}

// The rule for every building on the ground (the user, 2026-11-18): a street's plots and a building placed by hand keep off paths and
// terrace sides as the batch plots do, and follow by themselves when a terrace is painted or a path drawn (ACSCityFieldActor::
// GroundChanged); a plot wholly on a terrace stands level on its top (CSCity::SiteLot).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundRulesTest, "PCGPlugins.CSRoadNet.City.GroundRulesEveryBuilding",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundRulesTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;

	// A street of no network along +X, its plots on the right (+Y), all 15 m deep, so that each plot is its building's rectangle.
	ACSCityStreetActor* Street = World->SpawnActor<ACSCityStreetActor>();
	if (!TestNotNull(TEXT("street"), Street)) return false;
	Street->ApplyFabric(ECSCityFabric::StreetWall);
	Street->Vacancy = 0.0f;
	Street->Sides = ECSCityStreetSides::Right;
	Street->StreetWidth = 10.0f;
	Street->MinDepth = 15.0f;
	Street->MaxDepth = 15.0f;
	Street->bOnGround = false;
	Street->Street->SetSplinePoints({ FVector(0.0, 0.0, 0.0), FVector(14000.0, 0.0, 0.0) }, ESplineCoordinateSpace::World);
	Street->Rebuild();
	const int32 Before = Street->PlotCorners().Num();
	if (!TestTrue(TEXT("plots"), Before >= 6)) return false;
	auto Across = [](const TArray<FPolygon>& Plots, double X)
	{
		int32 Count = 0;
		for (const FPolygon& Plot : Plots) Count += FBox2D(Plot).Min.X < X - 1.0 && FBox2D(Plot).Max.X > X + 1.0 ? 1 : 0;
		return Count;
	};

	// A terrace over the west of the plots, its side across them at x = 50 m: the street follows the stroke by itself.
	const double Edge = 5000.0;
	const int32 AcrossBefore = Across(Street->PlotCorners(), Edge);
	Field->SetTerraceInBox(FVector2D(-2000.0, 300.0), FVector2D(Edge, 6000.0), 150.0f);
	const TArray<FPolygon> Terraced = Street->PlotCorners();
	int32 OnTop = 0;
	for (const FPolygon& Plot : Terraced) OnTop += FBox2D(Plot).Max.X <= Edge ? 1 : 0;
	AddInfo(FString::Printf(TEXT("%d plots, %d across x = %.0f before the terrace; %d after it, %d on it"), Before, AcrossBefore, Edge, Terraced.Num(), OnTop));
	TestEqual(TEXT("street: no plot across the terrace's side"), Across(Terraced, Edge), 0);
	TestTrue(TEXT("street: the plots wholly on the terrace stand"), OnTop >= 1);

	// A path north from the street at x = 100 m: no plot over it or within its clearance, again by itself.
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("path"), Path)) return false;
	Path->Width = 3.0f;
	Path->Path->SetSplinePoints({ FVector(10000.0, 400.0, 0.0), FVector(10000.0, 6000.0, 0.0) }, ESplineCoordinateSpace::World);
	const double Reach = 150.0 + LotPathClearance - 1.0;
	int32 NearPath = 0;
	for (const FPolygon& Plot : Street->PlotCorners()) NearPath += FBox2D(Plot).Min.X < 10000.0 + Reach && FBox2D(Plot).Max.X > 10000.0 - Reach ? 1 : 0;
	TestEqual(TEXT("street: no plot over the path or within its clearance"), NearPath, 0);

	// SiteLot: wholly on the terrace, level on its top and half a metre into it; across its side, left out.
	{
		FLot On;
		On.Centre = FVector2D(1000.0, 2000.0);
		On.Front = FVector2D(0.0, -1.0);
		On.Width = 1200.0;
		On.Depth = 1000.0;
		bool bSeated = false;
		const FLotObstacles Obstacles = GroundLotObstacles(World);
		const bool bPlaced = SiteLot(On, Obstacles, false, bSeated);
		TestTrue(FString::Printf(TEXT("SiteLot: on the terrace, on its top (base %.1f)"), On.Base), bPlaced && bSeated && FMath::IsNearlyEqual(On.Base, 100.0, 0.01) && FMath::IsNearlyEqual(On.FrontHeightStart, 150.0, 0.01));
		FLot Off = On;
		Off.Centre.X = Edge;
		TestFalse(TEXT("SiteLot: across the terrace's side, left out"), SiteLot(Off, Obstacles, false, bSeated));
	}

	// A building placed by hand (a 20 x 14 m outline round its location): across the terrace's side or over the path, not built, and its
	// Status says why; wholly on the terrace, built where it is put.
	ACSCityBuildingActor* Building = World->SpawnActor<ACSCityBuildingActor>(FVector(Edge, 4500.0, 0.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("building"), Building)) return false;
	Building->Rebuild();
	TestFalse(TEXT("by hand, across the terrace's side: not built"), Building->Status.IsEmpty());
	Building->SetActorLocation(FVector(10000.0, 4500.0, 0.0));
	Building->Rebuild();
	TestFalse(TEXT("by hand, over the path: not built"), Building->Status.IsEmpty());
	Building->SetActorLocation(FVector(2000.0, 4500.0, 150.0));
	Building->Rebuild();
	TestTrue(FString::Printf(TEXT("by hand, wholly on the terrace: built (%s)"), *Building->Status), Building->Status.IsEmpty());
	// The terrace painted away under its east half: across a side now, by the stroke alone.
	Field->SetTerraceInBox(FVector2D(2000.0, 3000.0), FVector2D(Edge, 6000.0), 0.0f);
	TestFalse(TEXT("by hand: a terrace's side painted under it, not built"), Building->Status.IsEmpty());
	return true;
}

// The terraces of the field: a box fills cells to a step's height; a page all one height draws as one tile; outlines come back; a stroke takes
// its top from where it starts and keeps it, on a terrace builds on it, and 0 takes terraces away; another step size moves them all.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceFieldTest, "PCGPlugins.CSRoadNet.City.TerraceField",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityTerraceFieldTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Field->BrushChannel = ECSCityFieldChannel::Terrace;
	float Top = 0.0f;

	// One whole page.
	Field->SetTerraceInBox(FVector2D(0.0, 0.0), FVector2D(6400.0, 6400.0), 300.0f);
	// CityEditGpu G4: a box is written on the GPU, the CPU's copy (and its count of pages) following when it is back.
	Field->EnsureCpuCopy();
	TestEqual(TEXT("box: one page"), Field->NumTerracePages, 1);
	TestEqual(TEXT("box: a page all one height, one tile"), Field->MapTiles(), 1);
	TestTrue(TEXT("box: there"), Field->TerraceAt(FVector2D(100.0, 100.0), Top) && FMath::IsNearlyEqual(Top, 300.0f));
	TestFalse(TEXT("box: not past it"), Field->TerraceAt(FVector2D(7000.0, 100.0), Top));
	int32 Stretches = 0;
	int32 Corners = 0;
	Field->TerraceOutlineStats(Stretches, Corners);
	TestTrue(FString::Printf(TEXT("box: one loop of four (%d, %d)"), Stretches, Corners), Stretches == 1 && Corners == 4);
	TestTrue(TEXT("box: its outline on the map"), Field->BuildMapLines().Num() == 4);
	Field->SetTerraceInBox(FVector2D(1000.0, 1000.0), FVector2D(2000.0, 2000.0), 450.0f);
	Field->TerraceOutlineStats(Stretches, Corners);
	TestEqual(TEXT("box on box: two loops"), Stretches, 2);
	TestTrue(TEXT("box on box: more tiles"), Field->MapTiles() > 1);
	Field->ClearTerraceInBox(FVector2D(-100.0, -100.0), FVector2D(7000.0, 7000.0));
	Field->EnsureCpuCopy();
	TestEqual(TEXT("cleared: no pages"), Field->NumTerracePages, 0);

	// A triangle with a 30 degree point: as painted its corners are sharp, as the ground has them none is (CSCityTerrace.h); its point
	// stays painted but reads as no terrace, and so do the cells the ground is given there.
	Field->SetTerraceInPolygon({ FVector2D(0.0, 0.0), FVector2D(3000.0, -804.0), FVector2D(3000.0, 804.0) }, 300.0f);
	int32 AsPainted = 0;
	int32 AsBuilt = 0;
	Field->TerraceSharpCorners(AsPainted, AsBuilt);
	TestTrue(FString::Printf(TEXT("triangle: sharp as painted, none as built (%d, %d)"), AsPainted, AsBuilt), AsPainted >= 3 && AsBuilt == 0);
	TestTrue(TEXT("triangle: painted to its point"), Field->TerraceCell(3, 0) != CSCity::TerraceNone);
	TestFalse(TEXT("triangle: its point reads as no terrace"), Field->TerraceAt(FVector2D(175.0, 25.0), Top));
	TestTrue(TEXT("triangle: the rest as painted"), Field->TerraceAt(FVector2D(2000.0, 0.0), Top) && FMath::IsNearlyEqual(Top, 300.0f));
	{
		FIntPoint First;
		FIntPoint Size;
		TArray<uint32> Cells;
		const bool bWindow = Field->TerraceWindow(FBox2D(FVector2D(0.0, 0.0), FVector2D(400.0, 400.0)), First, Size, Cells);
		const int32 I = (0 - First.Y) * Size.X + (3 - First.X);
		const int16 Given = bWindow && I >= 0 && I / 2 < Cells.Num() ? int16(uint16((Cells[I >> 1] >> ((I & 1) * 16)) & 0xFFFFu)) : 0;
		TestEqual(TEXT("triangle: the ground is given its point as no terrace"), Given, CSCity::TerraceNone);
	}
	Field->ClearTerraceInBox(FVector2D(-100.0, -1000.0), FVector2D(3100.0, 1000.0));
	Field->EnsureCpuCopy();
	TestEqual(TEXT("triangle cleared: no pages"), Field->NumTerracePages, 0);

	// A stroke with no network: from the height it came down on, 100, two steps up: 75 + 150.
	Field->BrushRadius = 2.0f;
	Field->BrushTerraceLevels = 2;
	Field->BeginTerraceStroke(FVector(500.0, 500.0, 100.0));
	Field->PaintDab(FVector2D(500.0, 500.0));
	Field->PaintDab(FVector2D(900.0, 500.0));
	Field->EndPaintStroke();
	TestTrue(TEXT("stroke: two steps up"), Field->TerraceAt(FVector2D(500.0, 500.0), Top) && FMath::IsNearlyEqual(Top, 225.0f));
	TestTrue(TEXT("stroke: level along it"), Field->TerraceAt(FVector2D(900.0, 500.0), Top) && FMath::IsNearlyEqual(Top, 225.0f));
	// Another on it: on the terrace, one more.
	Field->BrushTerraceLevels = 1;
	Field->BeginTerraceStroke(FVector(500.0, 500.0, 0.0));
	Field->PaintDab(FVector2D(500.0, 500.0));
	Field->EndPaintStroke();
	TestTrue(TEXT("stroke on a terrace: one more"), Field->TerraceAt(FVector2D(500.0, 500.0), Top) && FMath::IsNearlyEqual(Top, 300.0f));
	Field->BrushTerraceLevels = 0;
	Field->BeginTerraceStroke(FVector(500.0, 500.0, 0.0));
	Field->PaintDab(FVector2D(500.0, 500.0));
	Field->PaintDab(FVector2D(900.0, 500.0));
	Field->EndPaintStroke();
	TestFalse(TEXT("0: taken away"), Field->TerraceAt(FVector2D(500.0, 500.0), Top));

	// Kept as steps: a step of 50 moves a 150 terrace to 100.
	Field->SetTerraceInBox(FVector2D(0.0, 0.0), FVector2D(1000.0, 1000.0), 150.0f);
	Field->TerraceStep = 50.0f;
	TestTrue(TEXT("step 50: moved"), Field->TerraceAt(FVector2D(500.0, 500.0), Top) && FMath::IsNearlyEqual(Top, 100.0f));
	Field->ClearField();
	TestEqual(TEXT("cleared: nothing"), Field->NumTerracePages, 0);
	return true;
}

// On a network: the height map filled, a terrace and a path near its road draw walls and stairs; the ground's height there for the brush is the
// map's, and a stroke there builds on it; a terrace painted far off writes only the ground near it again; a path moved, the same.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityTerraceNetworkTest, "PCGPlugins.CSRoadNet.City.TerraceNetwork",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityTerraceNetworkTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UCSCityGroundKit* Kit = UCSCityGroundKit::Default();
	if (!Kit || !Kit->Stair.Mesh)
	{
		AddWarning(TEXT("no ground kit with terrace pieces: run Scripts/NightCity/MakeNCSimpleModules.py (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->TileSize = 64.0f;
	Network->bBatchBuildings = true;
	Network->bBuildGround = true;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->Lots.Vacancy = 1.0f;
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!TestNotNull(TEXT("road"), Road)) return false;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = TEXT("Medium Road");
	Road->Spline->SetSplinePoints({ FVector(0.0, 0.0, 0.0), FVector(18000.0, 0.0, 0.0) }, ESplineCoordinateSpace::World);
	Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
	Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;

	auto Drawn = [&](const UStaticMesh* Mesh)
	{
		CSMeshWrite::LandMeshWrites();
		int32 Count = 0;
		for (const UCSGpuInstancedMeshComponent* Component : CSRoadTest::Built<UCSGpuInstancedMeshComponent>(Network)) if (Component->GetName().StartsWith(TEXT("GroundTile")) && Component->HasInstanceSourceGPU() && Component->BaseMesh == Mesh) Count += Component->DebugReadDrawnInstanceCountSync();
		return Count;
	};
	auto Build = [&]()
	{
		Network->Rebuild();
		Network->FinishWrites();
	};
	// The walls where the ground steps are the ground tiles' edges' meshes, not instances (CSCityGround.h); the ground's tops too
	// (17.6).
	auto EdgeTriangles = [&]()
	{
		CSMeshWrite::LandMeshWrites();
		int32 Count = 0;
		for (UCSMeshRenderComponent* Component : CSRoadTest::Built<UCSMeshRenderComponent>(Network)) if (Component->GetName().StartsWith(TEXT("GroundTile")) && Component->GetGpuMesh()) Count += Component->GetGpuMesh()->GetTriangleCountSync();
		return Count;
	};

	Build();
	Network->FillGroundHeightMap();
	Build();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const int32 Tiles = Network->NumGroundTiles;
	TestTrue(TEXT("built: ground"), Tiles > 0);
	const int32 Plain = EdgeTriangles();
	TestTrue(TEXT("built: the ground's tops drawn, as the edges' mesh"), Plain > 0);

	// A terrace by the road, 1.5 m up, and a path onto it.
	Field->SetTerraceInBox(FVector2D(3000.0, 1500.0), FVector2D(9000.0, 4500.0), 150.0f);
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("path"), Path)) return false;
	Path->Width = 3.0f;
	Path->Path->SetSplinePoints({ FVector(6000.0, 900.0, 0.0), FVector(6000.0, 3000.0, 0.0) }, ESplineCoordinateSpace::World);
	Build();
	const int32 Written = Network->GroundTilesRebuilt;
	AddInfo(FString::Printf(TEXT("terrace and path: %d of %d ground tiles written"), Written, Tiles));
	TestTrue(TEXT("terrace: written again near it"), Written > 0 && Written < Tiles);
	const int32 Triangles = EdgeTriangles();
	AddInfo(FString::Printf(TEXT("terrace: the edges' meshes have %d triangles, %d before"), Triangles, Plain));
	TestTrue(TEXT("terrace: walls drawn, as the edges' mesh"), Triangles > Plain);
	TestEqual(TEXT("path: two flights drawn"), Drawn(Kit->Stair.Mesh), 2);

	// The brush: the ground's height there, and a stroke on the terrace building on it.
	double Height = 0.0;
	if (TestTrue(TEXT("query: answered"), Network->GroundHeightAt(FVector2D(6000.0, 3500.0), Height))) TestTrue(FString::Printf(TEXT("query: the terrace's top (%.1f)"), Height), FMath::IsNearlyEqual(Height, 150.0, 1.0));
	Field->BrushChannel = ECSCityFieldChannel::Terrace;
	Field->BrushTerraceLevels = 1;
	Field->BrushRadius = 2.0f;
	Field->BeginTerraceStroke(FVector(6000.0, 3500.0, -500.0));
	Field->PaintDab(FVector2D(6000.0, 3500.0));
	Field->EndPaintStroke();
	float Top = 0.0f;
	TestTrue(TEXT("stroke on it: one step over its top, not over where the brush came down"), Field->TerraceAt(FVector2D(6000.0, 3500.0), Top) && FMath::IsNearlyEqual(Top, 225.0f));

	// Far along the road: only the ground near it again.
	Build();
	// Within one 72 m ground tile (two of the 36 m cells, CSCityGround.h: x from 144 m) and more than its 15 m margin from the others.
	Field->SetTerraceInBox(FVector2D(16000.0, -4300.0), FVector2D(17500.0, -1700.0), -75.0f);
	Build();
	AddInfo(FString::Printf(TEXT("far terrace: %d of %d ground tiles written"), Network->GroundTilesRebuilt, Network->NumGroundTiles));
	TestEqual(TEXT("far terrace: only the tile it is in"), Network->GroundTilesRebuilt, 1);

	// The path moved off the terrace: no stairs.
	Path->Path->SetSplinePoints({ FVector(1000.0, 900.0, 0.0), FVector(1000.0, 3000.0, 0.0) }, ESplineCoordinateSpace::World);
	Build();
	TestEqual(TEXT("path moved off: no stairs"), Drawn(Kit->Stair.Mesh), 0);
	return true;
}


namespace
{
// What is wrong with the ground's mesh (CSCityGround.h): T-joints (a vertex lying inside a triangle's side, not at its ends); tops not
// level or faces not upright (what the sides under the tops were); a place twice among the tops' vertices (pieces not joined there); and its tops'
// area against the pieces' the write listed.
struct FCSCityGroundTests_MeshCheck
{
	int32 Triangles = 0;
	int32 Vertices = 0;
	int32 TJoints = 0;
	int32 Tilted = 0;
	int32 Twice = 0;
	double TopArea = 0.0;
	double PieceArea = 0.0;
	FString First;
};

FCSCityGroundTests_MeshCheck CSCityGroundTests_CheckMesh(const FGroundMeshData& Mesh, const FGroundLayout& Layout)
{
	FCSCityGroundTests_MeshCheck Out;
	Out.Triangles = Mesh.Indices.Num() / 3;
	Out.Vertices = Mesh.Positions.Num();
	// As the shader's MESH_ON: this close to a side, and further than this from its ends, a vertex lies on it.
	constexpr double On = 0.05;
	TMultiMap<FIntPoint, int32> Bins;
	auto BinOf = [](double X, double Y) { return FIntPoint(FMath::FloorToInt32(X / 100.0), FMath::FloorToInt32(Y / 100.0)); };
	for (int32 V = 0; V < Mesh.Positions.Num(); V++) Bins.Add(BinOf(Mesh.Positions[V].X, Mesh.Positions[V].Y), V);
	TSet<uint64> Seen;
	TArray<int32> Found;
	for (int32 T = 0; T < Out.Triangles; T++)
	{
		const uint32 I[3] = { Mesh.Indices[T * 3], Mesh.Indices[T * 3 + 1], Mesh.Indices[T * 3 + 2] };
		if (I[0] >= uint32(Out.Vertices) || I[1] >= uint32(Out.Vertices) || I[2] >= uint32(Out.Vertices))
		{
			if (Out.Tilted++ == 0) Out.First = FString::Printf(TEXT("triangle %d past the vertices"), T);
			continue;
		}
		const FVector P[3] = { FVector(Mesh.Positions[I[0]]), FVector(Mesh.Positions[I[1]]), FVector(Mesh.Positions[I[2]]) };
		const FVector Cross = FVector::CrossProduct(P[1] - P[0], P[2] - P[0]);
		const bool bTop = Mesh.Materials.IsValidIndex(T) && Mesh.Materials[T] == 1;
		const bool bLevel = FMath::IsNearlyEqual(P[0].Z, P[1].Z, On) && FMath::IsNearlyEqual(P[0].Z, P[2].Z, On);
		// A face under a road's edge leans back up to a tenth of its height (the shader's ROAD_LEAN_SLOPE); the rest are upright.
		if (bTop ? !bLevel : FMath::Abs(Cross.GetSafeNormal().Z) > 0.12)
		{
			if (Out.Tilted++ == 0 && Out.First.IsEmpty()) Out.First = FString::Printf(TEXT("%s not %s at (%.1f, %.1f, %.1f)"), bTop ? TEXT("top") : TEXT("face"), bTop ? TEXT("level") : TEXT("upright"), P[0].X, P[0].Y, P[0].Z);
		}
		if (bTop) Out.TopArea += 0.5 * Cross.Size();
		for (int32 K = 0; K < 3; K++)
		{
			const uint32 IA = I[K];
			const uint32 IB = I[(K + 1) % 3];
			bool bAlready = false;
			Seen.Add((uint64(FMath::Min(IA, IB)) << 32) | uint64(FMath::Max(IA, IB)), &bAlready);
			if (bAlready) continue;
			const FVector A(Mesh.Positions[IA]);
			const FVector D = FVector(Mesh.Positions[IB]) - A;
			const double Len = D.Size();
			if (Len < On) continue;
			const FIntPoint Lo = BinOf(FMath::Min(A.X, A.X + D.X) - On, FMath::Min(A.Y, A.Y + D.Y) - On);
			const FIntPoint Hi = BinOf(FMath::Max(A.X, A.X + D.X) + On, FMath::Max(A.Y, A.Y + D.Y) + On);
			for (int32 Y = Lo.Y; Y <= Hi.Y; Y++)
			{
				for (int32 X = Lo.X; X <= Hi.X; X++)
				{
					Found.Reset();
					Bins.MultiFind(FIntPoint(X, Y), Found);
					for (const int32 V : Found)
					{
						const FVector Q(Mesh.Positions[V]);
						const double S = FVector::DotProduct(Q - A, D) / (Len * Len);
						if (S * Len <= On || (1.0 - S) * Len <= On || FVector::Dist(A + D * S, Q) > On) continue;
						if (Out.TJoints++ == 0) Out.First = FString::Printf(TEXT("T-joint: (%.2f, %.2f, %.2f) on (%.2f, %.2f, %.2f) - (%.2f, %.2f, %.2f)"), Q.X, Q.Y, Q.Z, A.X, A.Y, A.Z, A.X + D.X, A.Y + D.Y, A.Z + D.Z);
					}
				}
			}
		}
	}
	// The tops' vertices (their normals up), by place to a twentieth of a millimetre.
	TMap<FIntVector, int32> TopPlaces;
	for (int32 V = 0; V < Mesh.Positions.Num(); V++)
	{
		if (!Mesh.Normals.IsValidIndex(V) || Mesh.Normals[V].Z < 0.9f) continue;
		const FVector3f& P = Mesh.Positions[V];
		int32& Count = TopPlaces.FindOrAdd(FIntVector(FMath::RoundToInt32(P.X * 20.0f), FMath::RoundToInt32(P.Y * 20.0f), FMath::RoundToInt32(P.Z * 20.0f)));
		Out.Twice += Count++ > 0 ? 1 : 0;
	}
	for (int32 I = 0; I + 4 <= Layout.TopCorners.Num(); I += 4)
	{
		const FVector* C = &Layout.TopCorners[I];
		Out.PieceArea += 0.5 * (FVector::CrossProduct(C[1] - C[0], C[2] - C[0]).Size() + FVector::CrossProduct(C[2] - C[0], C[3] - C[0]).Size());
	}
	return Out;
}
}

// The ground's mesh (CSCityGround.h): one layer, its pieces joined at their vertices. On each of a few grounds (a level over the road, the
// road sloping past a level, two levels, a level's edge across the road at a slant, a terrace with a path up it into its stairs' well, one turned,
// one sunk): no T-joints, its tops level and its faces upright (but for those under a road's edge, leaning back a little; no sides under the tops),
// no place twice among the tops' vertices, the tops' area the pieces', and fewer vertices than the pieces have corners.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundMeshTest, "PCGPlugins.CSRoadNet.City.GroundMesh",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundMeshTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	FGroundKitShape Kit = CSCityGroundTests_Kit();
	Kit.AutoPlanterChance = 0.0;
	auto Check = [&](const FString& Case, double Slope)
	{
		const FGroundTile Tile = CSCityGroundTests_Tile(World, Slope);
		const FGroundLayout Layout = LayoutGround(Kit, Tile);
		const FGroundMeshData Mesh = MeshGround(Kit, Tile);
		const FCSCityGroundTests_MeshCheck Out = CSCityGroundTests_CheckMesh(Mesh, Layout);
		const int32 Corners = 4 * (int32(Layout.Tops()) + Layout.EdgeWalls.Num());
		AddInfo(FString::Printf(TEXT("%s: %d pieces of the tops and %d faces as listed; %d triangles, %d vertices (%d corners); tops %.0f of %.0f cm2. %s"), *Case, int32(Layout.Tops()),
			Layout.EdgeWalls.Num(), Out.Triangles, Out.Vertices, Corners, Out.TopArea, Out.PieceArea, *Out.First));
		TestTrue(Case + TEXT(": a mesh"), Out.Triangles > 0);
		TestEqual(Case + TEXT(": T-joints"), Out.TJoints, 0);
		TestEqual(Case + TEXT(": tops not level or faces not upright"), Out.Tilted, 0);
		TestEqual(Case + TEXT(": places twice among the tops' vertices"), Out.Twice, 0);
		TestTrue(FString::Printf(TEXT("%s: the tops' area the pieces' (%.0f, %.0f)"), *Case, Out.TopArea, Out.PieceArea), FMath::Abs(Out.TopArea - Out.PieceArea) <= 1e-3 * FMath::Max(Out.PieceArea, 1.0));
		TestTrue(FString::Printf(TEXT("%s: corners joined (%d vertices, %d corners)"), *Case, Out.Vertices, Corners), Out.Vertices < Corners);
	};

	// A level 1.5 m up all over: faces down to the road on its edges.
	Field->SetTerraceInBox(CSCityGroundTests_PaintMin, CSCityGroundTests_PaintMax, 150.0f);
	Check(TEXT("level"), 0.0);

	// The road rising 5 % past the level at 3 m: faces holding the ground up west of where they cross, under the road's edge east of it (those
	// leaning back under the road).
	Field->SetTerraceInBox(CSCityGroundTests_PaintMin, CSCityGroundTests_PaintMax, 300.0f);
	Check(TEXT("sloping road"), 0.05);
	Field->SetTerraceInBox(CSCityGroundTests_PaintMin, CSCityGroundTests_PaintMax, 150.0f);

	// Two levels, 1.5 m west of x = 60 m and 3 m east of it.
	Field->SetTerraceInBox(FVector2D(6000.0, CSCityGroundTests_PaintMin.Y), CSCityGroundTests_PaintMax, 300.0f);
	Check(TEXT("two levels"), 0.0);

	// The higher level's edge across the road at 35 degrees through (60 m, 60 m).
	Field->SetTerraceInBox(CSCityGroundTests_PaintMin, CSCityGroundTests_PaintMax, 150.0f);
	{
		const FVector2D Through(6000.0, 6000.0);
		const FVector2D Way(FMath::Cos(FMath::DegreesToRadians(35.0)), FMath::Sin(FMath::DegreesToRadians(35.0)));
		const FVector2D Right(Way.Y, -Way.X);
		Field->SetTerraceInPolygon({ Through - Way * 30000.0, Through + Way * 30000.0, Through + Way * 30000.0 + Right * 30000.0, Through - Way * 30000.0 + Right * 30000.0 }, 300.0f);
	}
	Check(TEXT("slant"), 0.0);

	// A terrace 1.5 m up north of the road, and a path up it: its stairs cut into it in a well.
	const TArray<FVector2D> Square = { FVector2D(3000.0, 8000.0), FVector2D(6000.0, 8000.0), FVector2D(6000.0, 11000.0), FVector2D(3000.0, 11000.0) };
	Field->ClearField();
	Field->SetTerraceInBox(CSCityGroundTests_PaintMin, CSCityGroundTests_PaintMax, 0.0f);
	Field->SetTerraceInPolygon(Square, 150.0f);
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("path"), Path)) return false;
	Path->Width = 3.0f;
	Path->Path->SetSplinePoints({ FVector(4500.0, 7000.0, 0.0), FVector(4500.0, 9500.0, 0.0) }, ESplineCoordinateSpace::World);
	Check(TEXT("terrace and stairs"), 0.0);
	Path->Destroy();

	// Turned 30 degrees.
	Field->ClearField();
	Field->SetTerraceInBox(CSCityGroundTests_PaintMin, CSCityGroundTests_PaintMax, 0.0f);
	TArray<FVector2D> Turned;
	for (const FVector2D& Corner : { FVector2D(-1500.0, -900.0), FVector2D(1500.0, -900.0), FVector2D(1500.0, 900.0), FVector2D(-1500.0, 900.0) }) Turned.Add(FVector2D(4500.0, 9500.0) + Corner.GetRotated(30.0));
	Field->SetTerraceInPolygon(Turned, 225.0f);
	Check(TEXT("turned"), 0.0);

	// Sunk 1.5 m.
	Field->ClearField();
	Field->SetTerraceInBox(CSCityGroundTests_PaintMin, CSCityGroundTests_PaintMax, 0.0f);
	Field->SetTerraceInPolygon(Square, -150.0f);
	Check(TEXT("sunk"), 0.0);
	return true;
}

// The ground's meshes baked into Nanite once they stand, as the road tiles are (CSTiledMeshSet.h): every ground tile's mesh ends up drawn from
// its bake, over the same box and with the triangles the GPU mesh drew, its GPU mesh freed; the field painted again writes the tiles there as
// GPU meshes once more while the others keep their bakes, and those are baked in turn.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundNaniteTest, "PCGPlugins.CSRoadNet.City.GroundNanite",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundNaniteTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	if (!UCSCityGroundKit::Default())
	{
		AddWarning(TEXT("no ground kit: run Scripts/NightCity/MakeNCSimpleModules.py (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>();
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = true;
	Network->TileSize = 64.0f;
	Network->bBatchBuildings = true;
	Network->bBuildGround = true;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	if (!TestNotNull(TEXT("road"), Road)) return false;
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
	Road->Spline->Prefab = TEXT("Medium Road");
	Road->Spline->SetSplinePoints({ FVector(0.0, 0.0, 0.0), FVector(12000.0, 0.0, 0.0) }, ESplineCoordinateSpace::World);
	// Ground on both sides of the road, a terrace a level up on one.
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Field->SetTerraceInBox(FVector2D(1000.0, -5000.0), FVector2D(11000.0, 5000.0), 0.0f);
	Field->SetTerraceInBox(FVector2D(3000.0, 2500.0), FVector2D(6000.0, 4500.0), 150.0f);

	// The ground's GPU meshes: how many, their triangles, and the box of their vertices in the world.
	struct FDrawn
	{
		int32 Meshes = 0;
		int32 Triangles = 0;
		FBox Bounds = FBox(ForceInit);
	};
	auto Gpu = [&]()
	{
		CSMeshWrite::LandMeshWrites();
		FDrawn Out;
		for (UCSMeshRenderComponent* Component : CSRoadTest::Built<UCSMeshRenderComponent>(Network))
		{
			if (!Component->GetName().StartsWith(TEXT("GroundTile")) || !Component->GetGpuMesh()) continue;
			FCSGpuMeshCPUData Data;
			if (!Component->GetGpuMesh()->ReadbackMeshSync(Data)) continue;
			Out.Meshes++;
			Out.Triangles += Data.Indices.Num() / 3;
			// Of the vertices its triangles use: a bake holds no others.
			for (const uint32 Index : Data.Indices) if (Data.Positions.IsValidIndex(int32(Index))) Out.Bounds += Component->GetComponentTransform().TransformPosition(FVector(Data.Positions[int32(Index)]));
		}
		return Out;
	};
	// Their bakes: the components drawing one, the triangles their Nanite data was built from, their bounds, and those without Nanite data.
	auto Baked = [&](int32& OutInvalid)
	{
		FDrawn Out;
		OutInvalid = 0;
		for (const UStaticMeshComponent* Component : CSRoadTest::Built<UStaticMeshComponent>(Network))
		{
			if (!Component->GetName().StartsWith(TEXT("GroundNanite")) || !Component->GetStaticMesh()) continue;
			UStaticMesh* Mesh = Component->GetStaticMesh();
			Out.Meshes++;
			OutInvalid += Mesh->HasValidNaniteData() ? 0 : 1;
			if (Mesh->GetRenderData() && Mesh->GetRenderData()->NaniteResourcesPtr.IsValid()) Out.Triangles += int32(Mesh->GetRenderData()->NaniteResourcesPtr->NumInputTriangles);
			Out.Bounds += Component->Bounds.GetBox();
		}
		return Out;
	};
	// The editor's frames: the network's tick, the render thread (the bakes' copies) and the static mesh compiler.
	auto Drive = [&](double Seconds, TFunctionRef<bool()> Done)
	{
		const double End = FPlatformTime::Seconds() + Seconds;
		while (FPlatformTime::Seconds() < End)
		{
			Network->Tick(0.0f);
			if (Done()) return true;
			FlushRenderingCommands();
			FAssetCompilingManager::Get().ProcessAsyncTasks(false);
			FPlatformProcess::Sleep(0.01f);
		}
		return Done();
	};

	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const FDrawn Drawn = Gpu();
	TestTrue(FString::Printf(TEXT("built: ground tiles with meshes (%d tiles, %d meshes, %d triangles)"), Network->NumGroundTiles, Drawn.Meshes, Drawn.Triangles), Network->NumGroundTiles >= 4 && Drawn.Meshes >= 2 && Drawn.Triangles >= 100);
	TestEqual(TEXT("built: none baked yet"), Network->NumNaniteGroundTiles, 0);
	TestTrue(TEXT("built: their GPU meshes counted"), Network->GroundGpuMeshMiB > 0.0f);
	if (HasAnyErrors()) return false;

	TestTrue(TEXT("baked within two minutes"), Drive(120.0, [&]() { return Network->NumNaniteGroundTiles == Drawn.Meshes; }));
	int32 Invalid = 0;
	const FDrawn Bakes = Baked(Invalid);
	TestEqual(TEXT("baked: a bake a mesh"), Bakes.Meshes, Drawn.Meshes);
	TestEqual(TEXT("baked: every bake holds Nanite data"), Invalid, 0);
	TestEqual(TEXT("baked: GPU meshes freed"), Gpu().Meshes, 0);
	TestEqual(TEXT("baked: nothing left in their count"), Network->GroundGpuMeshMiB, 0.0f);
	// The static mesh build drops triangles with two corners in one place.
	TestTrue(FString::Printf(TEXT("baked: the GPU meshes' triangles (%d of %d)"), Bakes.Triangles, Drawn.Triangles), Bakes.Triangles <= Drawn.Triangles && Bakes.Triangles >= Drawn.Triangles * 9 / 10);
	TestTrue(FString::Printf(TEXT("baked: over the GPU meshes' vertices (%s, %s)"), *Bakes.Bounds.ToString(), *Drawn.Bounds.ToString()), Bakes.Bounds.Min.Equals(Drawn.Bounds.Min, 1.0) && Bakes.Bounds.Max.Equals(Drawn.Bounds.Max, 1.0));
	AddInfo(FString::Printf(TEXT("%d ground meshes baked: %d triangles of the GPU meshes' %d"), Bakes.Meshes, Bakes.Triangles, Drawn.Triangles));

	// The terrace widened: the tiles there are GPU meshes again, the others keep their bakes.
	Field->SetTerraceInBox(FVector2D(6000.0, 2500.0), FVector2D(7000.0, 4500.0), 150.0f);
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("painted: error"), Network->LastError, FString());
	const int32 Rewritten = Gpu().Meshes;
	TestTrue(FString::Printf(TEXT("painted: some tiles written again, %d of %d"), Rewritten, Drawn.Meshes), Rewritten > 0 && Rewritten < Drawn.Meshes && Rewritten <= Network->GroundTilesRebuilt);
	TestEqual(TEXT("painted: the others keep their bakes"), Network->NumNaniteGroundTiles, Drawn.Meshes - Rewritten);
	TestEqual(TEXT("painted: the rewritten tiles' bakes no longer drawn"), Baked(Invalid).Meshes, Drawn.Meshes - Rewritten);
	TestTrue(TEXT("painted: baked again"), Drive(120.0, [&]() { return Network->NumNaniteGroundTiles == Drawn.Meshes; }));
	TestEqual(TEXT("painted, baked again: GPU meshes freed"), Gpu().Meshes, 0);
	return true;
}

#endif
