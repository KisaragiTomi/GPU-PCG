#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Algo/Reverse.h"
#include "CSCityFieldActor.h"
#include "CSCityGrid.h"
#include "CSCityGround.h"
#include "CSCityGroundRoads.h"
#include "CSRoadMapCpu.h"
#include "CSRoadMapGpu.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"

// The ground's roads from a road map (CityEditGpu C3, P2; CSCityGroundRoads.h), on synthetic maps (FRoadMapGpu::WriteSyntheticForTest): the rows
// the GPU makes for a tile are the CPU twin's bit for bit, leave bridges and tunnels out, never depend on the map's slots and say when their room
// was short; the ground made from them is the ground made from the same road given as pieces, is not cut under a bridge, and comes out the same
// when its count had to run again for room.

namespace
{
using namespace CSCity;

CSRoad::FRoadMapSyntheticRoad CSCityGroundRoadsTests_Road(uint64 Key, uint64 StartNode, uint64 EndNode, const FVector& Start, const FVector& End, double HalfWidth,
	uint32 Flags = 0u)
{
	CSRoad::FRoadMapSyntheticRoad Out;
	Out.Key = Key;
	Out.StartNode = StartNode;
	Out.EndNode = EndNode;
	Out.Start = Start;
	Out.End = End;
	Out.HalfWidth = HalfWidth;
	Out.Flags = Flags;
	return Out;
}

// A T of three roads (node 102 theirs), one rising across it at a slant, a viaduct and a tunnel across its arms, a road north-west of it that
// only a tile's margin reaches, and one far off.
TArray<CSRoad::FRoadMapSyntheticRoad> CSCityGroundRoadsTests_Roads()
{
	return {
		CSCityGroundRoadsTests_Road(1, 101, 102, FVector(0.0, 0.0, 0.0), FVector(10000.0, 0.0, 0.0), 500.0),
		CSCityGroundRoadsTests_Road(2, 102, 103, FVector(10000.0, 0.0, 0.0), FVector(20000.0, 0.0, 50.0), 500.0),
		CSCityGroundRoadsTests_Road(3, 102, 104, FVector(10000.0, 0.0, 0.0), FVector(10000.0, 9000.0, 300.0), 350.0),
		CSCityGroundRoadsTests_Road(4, 105, 106, FVector(3000.0, -4000.0, 200.0), FVector(17000.0, 7000.0, 900.0), 400.0),
		CSCityGroundRoadsTests_Road(5, 107, 108, FVector(15000.0, -6000.0, 800.0), FVector(15000.0, 6000.0, 800.0), 600.0, CSRoad::RoadMapFlag::Elevated),
		CSCityGroundRoadsTests_Road(6, 109, 110, FVector(5000.0, -6000.0, -900.0), FVector(5000.0, 6000.0, -900.0), 600.0, CSRoad::RoadMapFlag::Tunnel),
		CSCityGroundRoadsTests_Road(7, 111, 112, FVector(-30000.0, 14000.0, 0.0), FVector(-10000.0, 14000.0, 0.0), 300.0),
		CSCityGroundRoadsTests_Road(8, 113, 114, FVector(90000.0, 90000.0, 0.0), FVector(110000.0, 90000.0, 0.0), 300.0),
	};
}

// The maps' origin: a whole number of 64 m pages away from the world's, as a network's is.
const FVector2D CSCityGroundRoadsTests_Origin(12800.0, -6400.0);

struct FCSCityGroundRoadsTests_Tile
{
	FVector2D Middle;
	double Size;
	const TCHAR* Name;
};

const FCSCityGroundRoadsTests_Tile CSCityGroundRoadsTests_Tiles[] = {
	{ FVector2D(6400.0, 0.0), 12800.0, TEXT("the T's west") },
	{ FVector2D(19200.0, 0.0), 12800.0, TEXT("the T's east") },
	{ FVector2D(12800.0, 0.0), 25600.0, TEXT("a 256 m tile over the T") },
	{ FVector2D(0.0, 0.0), 6400.0, TEXT("across the origin") },
	{ FVector2D(-25600.0, 6400.0), 12800.0, TEXT("a road only in its margin") },
	{ FVector2D(-25600.0, 4800.0), 12800.0, TEXT("its margin short of a road") },
	{ FVector2D(100000.0, -100000.0), 25600.0, TEXT("no road") },
};

bool CSCityGroundRoadsTests_Same(const FGroundRoadRowsRead& A, const FGroundRoadRowsRead& B)
{
	return A.Surfaces.Num() == B.Surfaces.Num() && A.Borders.Num() == B.Borders.Num()
		&& FMemory::Memcmp(A.Surfaces.GetData(), B.Surfaces.GetData(), A.Surfaces.Num() * sizeof(FVector4f)) == 0
		&& FMemory::Memcmp(A.Borders.GetData(), B.Borders.GetData(), A.Borders.Num() * sizeof(FVector4f)) == 0
		&& FMemory::Memcmp(A.Info, B.Info, sizeof(A.Info)) == 0;
}

FString CSCityGroundRoadsTests_Info(const FGroundRoadRowsRead& Rows)
{
	return FString::Printf(TEXT("%u/%u quads, %u/%u pieces, z %08x..%08x, flags %u, %u roads"), Rows.Info[0], Rows.Info[2], Rows.Info[1], Rows.Info[3], Rows.Info[4],
		Rows.Info[5], Rows.Info[6], Rows.Info[7]);
}

// Every test tile's rows from Map, as the GPU makes them.
TArray<FGroundRoadRowsRead> CSCityGroundRoadsTests_Read(const CSRoad::FRoadMapGpu& Map)
{
	TArray<FGroundRoadRowsRead> Out;
	for (const FCSCityGroundRoadsTests_Tile& Tile : CSCityGroundRoadsTests_Tiles) Out.Add(ReadGroundRoadRowsForTest(Map.GetData(), Tile.Middle, Tile.Size));
	return Out;
}

// The kit's boxes without any mesh: the passes only need its shape (as City.Ground's).
FGroundKitShape CSCityGroundRoadsTests_Kit()
{
	FGroundKitShape Kit;
	const FBox Boxes[GroundSlots] = {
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

// City.Ground's scene: a 120 m tile at the origin, a road 10 m wide along X through y = 60 m rising Slope per cm, from x = -60 m to 180 m.
constexpr double CSCityGroundRoadsTests_RoadY = 6000.0;
constexpr double CSCityGroundRoadsTests_HalfWidth = 500.0;
const FVector2D CSCityGroundRoadsTests_PaintMin(-3000.0, -3000.0);
const FVector2D CSCityGroundRoadsTests_PaintMax(18000.0, 18000.0);

// The tile, the map round it as City.Ground's helper takes it, and no road yet.
FGroundTile CSCityGroundRoadsTests_SceneTile(UWorld* World)
{
	FGroundTile Tile;
	Tile.Min = FVector2D::ZeroVector;
	Tile.Size = 12000.0;
	const double Cells = FMath::CeilToDouble(Tile.Size / GridCellCm) * GridCellCm;
	GroundTerracesAndPaths(World, FBox2D(Tile.Min, Tile.Min + FVector2D(Cells)).ExpandBy(GroundTileMargin), Tile);
	return Tile;
}

// The scene's road as pieces of 8 m, the ground's surfaces and outer edges made of them on the CPU (the old way).
void CSCityGroundRoadsTests_Pieces(FGroundTile& Tile, double Slope)
{
	for (double X = -6000.0; X < 18000.0; X += 800.0)
	{
		FGroundRoad& Piece = Tile.Roads.AddDefaulted_GetRef();
		Piece.A = FVector(X, CSCityGroundRoadsTests_RoadY, X * Slope);
		Piece.B = FVector(X + 800.0, CSCityGroundRoadsTests_RoadY, (X + 800.0) * Slope);
		Piece.HalfWidth = CSCityGroundRoadsTests_HalfWidth;
	}
	GroundSurfacesOfPieces(Tile.Roads, Tile.Surfaces, Tile.Borders);
}

// The scene's road on a road map of its own, and Extra besides (the map's data outlives the map, the tile holding it).
void CSCityGroundRoadsTests_OnMap(FGroundTile& Tile, double Slope, TConstArrayView<CSRoad::FRoadMapSyntheticRoad> Extra = {})
{
	CSRoad::FRoadMapGpu Map(FVector2D::ZeroVector);
	TArray<CSRoad::FRoadMapSyntheticRoad> Put = { CSCityGroundRoadsTests_Road(1, 1, 2, FVector(-6000.0, CSCityGroundRoadsTests_RoadY, -6000.0 * Slope),
		FVector(18000.0, CSCityGroundRoadsTests_RoadY, 18000.0 * Slope), CSCityGroundRoadsTests_HalfWidth) };
	Put.Append(Extra.GetData(), Extra.Num());
	Map.WriteSyntheticForTest(Put);
	Tile.RoadMap = Map.GetData();
}

// The highest of the drawn tops a point is in (cm), or none: by the pieces' own corners (as City.Ground's).
TOptional<double> CSCityGroundRoadsTests_TopIn(const FGroundLayout& Layout, const FVector2D& P)
{
	TOptional<double> Top;
	for (int32 I = 0; I + 4 <= Layout.TopCorners.Num(); I += 4)
	{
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

// How far a point is from the scene road's outer edges (negative on it).
double CSCityGroundRoadsTests_RoadDist(const FVector2D& P)
{
	return FMath::Abs(P.Y - CSCityGroundRoadsTests_RoadY) - CSCityGroundRoadsTests_HalfWidth;
}

// A layout's faces and tops as sorted lists of their numbers (the write lists them in whatever order its atomics take).
TArray<TArray<double>> CSCityGroundRoadsTests_Sorted(const FGroundLayout& Layout)
{
	TArray<TArray<double>> Out;
	for (const FGroundEdgePiece& Wall : Layout.EdgeWalls) Out.Add({ 0.0, Wall.A.X, Wall.A.Y, Wall.B.X, Wall.B.Y, Wall.TopA, Wall.TopB, Wall.BottomA, Wall.BottomB, Wall.Facing.X, Wall.Facing.Y });
	for (int32 I = 0; I + 4 <= Layout.TopCorners.Num(); I += 4)
	{
		TArray<double>& Row = Out.Add_GetRef({ 1.0 });
		for (int32 K = 0; K < 4; K++) Row.Append({ Layout.TopCorners[I + K].X, Layout.TopCorners[I + K].Y, Layout.TopCorners[I + K].Z });
	}
	Out.Sort([](const TArray<double>& A, const TArray<double>& B)
	{
		for (int32 I = 0; I < FMath::Min(A.Num(), B.Num()); I++) if (A[I] != B[I]) return A[I] < B[I];
		return A.Num() < B.Num();
	});
	return Out;
}

// The faces' length in all, and of those facing the road's middle (the ground standing over the road there).
FVector2D CSCityGroundRoadsTests_WallLength(const FGroundLayout& Layout)
{
	FVector2D Out = FVector2D::ZeroVector;
	for (const FGroundEdgePiece& Wall : Layout.EdgeWalls)
	{
		const double Length = FVector2D::Distance(Wall.A, Wall.B);
		Out.X += Length;
		Out.Y += Wall.Facing.Y * (CSCityGroundRoadsTests_RoadY - Wall.A.Y) > 0.0 ? Length : 0.0;
	}
	return Out;
}
}

// The rows a tile's passes read, made on the GPU from a synthetic map: bit for bit as the CPU's twin makes them from the map's mirror, in every
// kind of tile (roads in it, past it, only in its margin, none); bridges and tunnels never in them (the same rows with and without them, none
// from a map of only them); the same whatever slots the roads hold; cut at their room with the totals and the flags saying so; their pieces'
// z range as the info has it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundRoadRowsTest, "PCGPlugins.CSRoadNet.City.GroundRoadRows",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundRoadRowsTest::RunTest(const FString& Parameters)
{
	using namespace CSRoad;
	const TArray<FRoadMapSyntheticRoad> Roads = CSCityGroundRoadsTests_Roads();
	FRoadMapGpu Map(CSCityGroundRoadsTests_Origin);
	Map.WriteSyntheticForTest(Roads);
	if (!TestTrue(TEXT("the mirror caught up"), Map.CatchUpMirror())) return false;
	const TArray<FGroundRoadRowsRead> Gpu = CSCityGroundRoadsTests_Read(Map);
	const int32 NumTiles = int32(UE_ARRAY_COUNT(CSCityGroundRoadsTests_Tiles));
	if (!TestEqual(TEXT("a read a tile"), Gpu.Num(), NumTiles)) return false;

	// The CPU's twin, and what each tile has.
	for (int32 T = 0; T < NumTiles; T++)
	{
		const FCSCityGroundRoadsTests_Tile& Tile = CSCityGroundRoadsTests_Tiles[T];
		const FGroundRoadRowsRead Cpu = GroundRoadRowsCpu(Map.GetMirror(), Tile.Middle, Tile.Size);
		AddInfo(FString::Printf(TEXT("%s: GPU %s; CPU %s"), Tile.Name, *CSCityGroundRoadsTests_Info(Gpu[T]), *CSCityGroundRoadsTests_Info(Cpu)));
		TestTrue(FString::Printf(TEXT("%s: the GPU's rows the CPU twin's, bit for bit"), Tile.Name), CSCityGroundRoadsTests_Same(Gpu[T], Cpu));
		TestEqual(FString::Printf(TEXT("%s: no flag"), Tile.Name), Gpu[T].Info[6], 0u);
		TestEqual(FString::Printf(TEXT("%s: quads, 4 rows each"), Tile.Name), uint32(Gpu[T].Surfaces.Num()), Gpu[T].Info[0] * 4u);
		TestEqual(FString::Printf(TEXT("%s: pieces, 2 rows each"), Tile.Name), uint32(Gpu[T].Borders.Num()), Gpu[T].Info[1] * 2u);
		// The z range: the written pieces' lowest and highest.
		if (Gpu[T].Borders.Num() > 0)
		{
			float Low = TNumericLimits<float>::Max();
			float High = TNumericLimits<float>::Lowest();
			for (const FVector4f& Row : Gpu[T].Borders)
			{
				Low = FMath::Min(Low, Row.Z);
				High = FMath::Max(High, Row.Z);
			}
			TestTrue(FString::Printf(TEXT("%s: the info's z range (%.2f..%.2f) the pieces' (%.2f..%.2f)"), Tile.Name, GroundRoadOrderedToFloat(Gpu[T].Info[4]),
				GroundRoadOrderedToFloat(Gpu[T].Info[5]), Low, High), GroundRoadOrderedToFloat(Gpu[T].Info[4]) == Low && GroundRoadOrderedToFloat(Gpu[T].Info[5]) == High);
		}
	}
	TestEqual(TEXT("the T's west: the T's three roads and the slanting one, no viaduct, no tunnel"), Gpu[0].Info[7], 4u);
	TestTrue(TEXT("a 256 m tile over the T: quads and pieces"), Gpu[2].Info[0] > 0u && Gpu[2].Info[1] > 0u);
	if (TestEqual(TEXT("a road only in its margin: that road"), Gpu[4].Info[7], 1u))
	{
		bool bOutside = Gpu[4].Surfaces.Num() > 0;
		for (const FVector4f& Row : Gpu[4].Surfaces) bOutside &= Row.Y > 6400.0f - 0.01f;
		TestTrue(TEXT("a road only in its margin: all its quads past the tile"), bOutside);
	}
	TestTrue(TEXT("its margin short of a road: none"), Gpu[5].Info[7] == 0u && Gpu[5].Surfaces.Num() == 0 && Gpu[5].Borders.Num() == 0);
	TestTrue(TEXT("no road: none"), Gpu[6].Info[7] == 0u && Gpu[6].Surfaces.Num() == 0 && Gpu[6].Borders.Num() == 0 && Gpu[6].Info[4] == 0xFFFFFFFFu && Gpu[6].Info[5] == 0u);

	// Bridges and tunnels: the same rows without them; none from them alone.
	{
		FRoadMapGpu Without(CSCityGroundRoadsTests_Origin);
		TArray<FRoadMapSyntheticRoad> Ground;
		TArray<FRoadMapSyntheticRoad> Above;
		for (const FRoadMapSyntheticRoad& Road : Roads) ((Road.Flags & (RoadMapFlag::Elevated | RoadMapFlag::Tunnel)) != 0u ? Above : Ground).Add(Road);
		Without.WriteSyntheticForTest(Ground);
		const TArray<FGroundRoadRowsRead> Rows = CSCityGroundRoadsTests_Read(Without);
		for (int32 T = 0; T < NumTiles && T < Rows.Num(); T++) TestTrue(FString::Printf(TEXT("%s: the same rows without the viaduct and the tunnel"), CSCityGroundRoadsTests_Tiles[T].Name), CSCityGroundRoadsTests_Same(Rows[T], Gpu[T]));
		FRoadMapGpu Only(CSCityGroundRoadsTests_Origin);
		Only.WriteSyntheticForTest(Above);
		const TArray<FGroundRoadRowsRead> None = CSCityGroundRoadsTests_Read(Only);
		int32 Any = 0;
		for (const FGroundRoadRowsRead& One : None) Any += One.Surfaces.Num() + One.Borders.Num() + int32(One.Info[7]);
		TestEqual(TEXT("the viaduct and the tunnel alone: no rows anywhere"), Any, 0);
	}

	// Slots: other roads first, these in the other order, the others taken out again: other slots, the same rows.
	{
		FRoadMapGpu Shuffled(CSCityGroundRoadsTests_Origin);
		TArray<FRoadMapSyntheticRoad> Others;
		for (uint64 Key = 1001; Key <= 1005; Key++) Others.Add(CSCityGroundRoadsTests_Road(Key, Key * 10, Key * 10 + 1, FVector(-50000.0, double(Key) * 1000.0, 0.0), FVector(-40000.0, double(Key) * 1000.0, 0.0), 300.0));
		Shuffled.WriteSyntheticForTest(Others);
		TArray<FRoadMapSyntheticRoad> Backwards = Roads;
		Algo::Reverse(Backwards);
		Shuffled.WriteSyntheticForTest(Backwards);
		TArray<uint64> Keys;
		for (const FRoadMapSyntheticRoad& Other : Others) Keys.Add(Other.Key);
		Shuffled.WriteSyntheticForTest({}, Keys);
		int32 Moved = 0;
		for (const FRoadMapSyntheticRoad& Road : Roads) Moved += Shuffled.SlotOf(Road.Key) != Map.SlotOf(Road.Key) ? 1 : 0;
		AddInfo(FString::Printf(TEXT("slots: %d of %d roads in another slot"), Moved, Roads.Num()));
		TestTrue(TEXT("slots: the roads in other slots"), Moved > Roads.Num() / 2);
		const TArray<FGroundRoadRowsRead> Rows = CSCityGroundRoadsTests_Read(Shuffled);
		for (int32 T = 0; T < NumTiles && T < Rows.Num(); T++) TestTrue(FString::Printf(TEXT("%s: the same rows from other slots"), CSCityGroundRoadsTests_Tiles[T].Name), CSCityGroundRoadsTests_Same(Rows[T], Gpu[T]));
	}

	// Too little room: as many written as there is room for, the first of them, the totals and the flags saying so.
	{
		const FCSCityGroundRoadsTests_Tile& Tile = CSCityGroundRoadsTests_Tiles[2];
		const FGroundRoadRowsRead& All = Gpu[2];
		const FGroundRoadRowsRead Cut = ReadGroundRoadRowsForTest(Map.GetData(), Tile.Middle, Tile.Size, FUintVector2(2u, 3u));
		AddInfo(FString::Printf(TEXT("room for 2 quads and 3 pieces: %s"), *CSCityGroundRoadsTests_Info(Cut)));
		TestTrue(TEXT("short room: so many written"), Cut.Info[0] == 2u && Cut.Info[1] == 3u && Cut.Surfaces.Num() == 8 && Cut.Borders.Num() == 6);
		TestTrue(TEXT("short room: the totals"), Cut.Info[2] == All.Info[2] && Cut.Info[3] == All.Info[3]);
		TestEqual(TEXT("short room: the flags"), Cut.Info[6], GroundRoadFlag::QuadsPast | GroundRoadFlag::BordersPast);
		TestTrue(TEXT("short room: the first rows"), All.Surfaces.Num() >= 8 && All.Borders.Num() >= 6 && FMemory::Memcmp(Cut.Surfaces.GetData(), All.Surfaces.GetData(), 8 * sizeof(FVector4f)) == 0
			&& FMemory::Memcmp(Cut.Borders.GetData(), All.Borders.GetData(), 6 * sizeof(FVector4f)) == 0);
		TestEqual(TEXT("short room: the roads"), Cut.Info[7], All.Info[7]);
	}
	const FUintVector2 Drops = Map.DropsForTest();
	TestTrue(TEXT("nothing dropped from the map's grid"), Drops.X == 0u && Drops.Y == 0u);
	return true;
}

// The ground made from the road map's rows and from the same road given as pieces (the old way): the same tops, at the same heights, the same
// length of faces each way, on a level all over and over a sloping road; and the ground whose count ran again for room (one row of room to
// start with) the same, piece for piece, as with room enough.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundRoadRowsMatchPiecesTest, "PCGPlugins.CSRoadNet.City.GroundRoadRowsMatchPieces",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundRoadRowsMatchPiecesTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	const FGroundKitShape Kit = CSCityGroundRoadsTests_Kit();
	struct FScene
	{
		const TCHAR* Name;
		float Level;
		double Slope;
	};
	for (const FScene& Scene : { FScene{ TEXT("level"), 150.0f, 0.0 }, FScene{ TEXT("sloping road"), 300.0f, 0.05 } })
	{
		Field->SetTerraceInBox(CSCityGroundRoadsTests_PaintMin, CSCityGroundRoadsTests_PaintMax, Scene.Level);
		FGroundTile Old = CSCityGroundRoadsTests_SceneTile(World);
		CSCityGroundRoadsTests_Pieces(Old, Scene.Slope);
		FGroundTile New = CSCityGroundRoadsTests_SceneTile(World);
		CSCityGroundRoadsTests_OnMap(New, Scene.Slope);
		FGroundTile Again = New;
		Again.RoadRoom = FUintVector2(1u, 1u);
		const FGroundLayout A = LayoutGround(Kit, Old);
		const FGroundLayout B = LayoutGround(Kit, New);
		const FGroundLayout C = LayoutGround(Kit, Again);
		AddInfo(FString::Printf(TEXT("%s: as pieces %u tops, %d faces; from the map %u tops, %d faces"), Scene.Name, A.Tops(), A.EdgeWalls.Num(), B.Tops(), B.EdgeWalls.Num()));
		int32 Points = 0;
		int32 Differ = 0;
		FString First;
		for (double Y = 75.0; Y < 12000.0; Y += 150.0)
		{
			for (double X = 75.0; X < 12000.0; X += 150.0)
			{
				const FVector2D P(X, Y);
				if (FMath::Abs(CSCityGroundRoadsTests_RoadDist(P)) < 2.0) continue;
				Points++;
				const TOptional<double> TopA = CSCityGroundRoadsTests_TopIn(A, P);
				const TOptional<double> TopB = CSCityGroundRoadsTests_TopIn(B, P);
				if (TopA.IsSet() == TopB.IsSet() && (!TopA.IsSet() || FMath::IsNearlyEqual(TopA.GetValue(), TopB.GetValue(), 0.01))) continue;
				if (Differ++ == 0) First = FString::Printf(TEXT("(%.0f, %.0f): %s against %s"), X, Y, TopA.IsSet() ? *FString::Printf(TEXT("%.2f"), TopA.GetValue()) : TEXT("none"),
					TopB.IsSet() ? *FString::Printf(TEXT("%.2f"), TopB.GetValue()) : TEXT("none"));
			}
		}
		TestEqual(FString::Printf(TEXT("%s: tops otherwise at %d points %s"), Scene.Name, Points, *First), Differ, 0);
		const FVector2D LengthA = CSCityGroundRoadsTests_WallLength(A);
		const FVector2D LengthB = CSCityGroundRoadsTests_WallLength(B);
		TestTrue(FString::Printf(TEXT("%s: faces as long (%.1f, %.1f facing the road; %.1f, %.1f)"), Scene.Name, LengthA.X, LengthA.Y, LengthB.X, LengthB.Y),
			FMath::Abs(LengthA.X - LengthB.X) < 1.0 && FMath::Abs(LengthA.Y - LengthB.Y) < 1.0 && LengthB.X > 1000.0);
		TestTrue(FString::Printf(TEXT("%s: counted again for room, the same pieces (%u tops, %d faces)"), Scene.Name, C.Tops(), C.EdgeWalls.Num()),
			CSCityGroundRoadsTests_Sorted(B) == CSCityGroundRoadsTests_Sorted(C));
	}
	return true;
}

// Bridges and tunnels do not cut the ground (the user's 11-30): a level all over, a ground road along X, a viaduct and a tunnel across it.
// Tops under the viaduct and over the tunnel at the level; none on the ground road, there too; every face on the ground road's edges; the
// tile's rows of the one road.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundUnderBridgeTest, "PCGPlugins.CSRoadNet.City.GroundUnderBridge",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundUnderBridgeTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Field->SetTerraceInBox(CSCityGroundRoadsTests_PaintMin, CSCityGroundRoadsTests_PaintMax, 150.0f);
	const FGroundKitShape Kit = CSCityGroundRoadsTests_Kit();
	FGroundTile Tile = CSCityGroundRoadsTests_SceneTile(World);
	CSCityGroundRoadsTests_OnMap(Tile, 0.0, {
		CSCityGroundRoadsTests_Road(2, 3, 4, FVector(4000.0, -6000.0, 800.0), FVector(4000.0, 18000.0, 800.0), 600.0, CSRoad::RoadMapFlag::Elevated),
		CSCityGroundRoadsTests_Road(3, 5, 6, FVector(8000.0, -6000.0, -600.0), FVector(8000.0, 18000.0, -600.0), 600.0, CSRoad::RoadMapFlag::Tunnel) });
	const FGroundRoadRowsRead Rows = ReadGroundRoadRowsForTest(Tile.RoadMap, Tile.Min + FVector2D(Tile.Size * 0.5), Tile.Size);
	TestEqual(TEXT("the rows: the ground road's alone"), Rows.Info[7], 1u);
	const FGroundLayout Out = LayoutGround(Kit, Tile);
	for (const FVector2D& P : { FVector2D(4000.0, 3000.0), FVector2D(4000.0, 9000.0), FVector2D(4500.0, 3000.0), FVector2D(8000.0, 3000.0), FVector2D(8000.0, 9000.0), FVector2D(7500.0, 9000.0) })
	{
		const TOptional<double> Top = CSCityGroundRoadsTests_TopIn(Out, P);
		TestTrue(FString::Printf(TEXT("(%.0f, %.0f), under the viaduct or over the tunnel: the level (%s)"), P.X, P.Y, Top.IsSet() ? *FString::Printf(TEXT("%.2f"), Top.GetValue()) : TEXT("none")),
			Top.IsSet() && FMath::IsNearlyEqual(Top.GetValue(), 150.0, 0.5));
	}
	for (const FVector2D& P : { FVector2D(2000.0, 6000.0), FVector2D(4000.0, 6000.0), FVector2D(8000.0, 6000.0) }) TestFalse(FString::Printf(TEXT("(%.0f, %.0f), on the ground road: no top"), P.X, P.Y), CSCityGroundRoadsTests_TopIn(Out, P).IsSet());
	int32 Stray = 0;
	double Length = 0.0;
	for (const FGroundEdgePiece& Wall : Out.EdgeWalls)
	{
		Stray += FMath::Abs(CSCityGroundRoadsTests_RoadDist(Wall.A)) > 1.0 || FMath::Abs(CSCityGroundRoadsTests_RoadDist(Wall.B)) > 1.0 ? 1 : 0;
		Length += FVector2D::Distance(Wall.A, Wall.B);
	}
	TestEqual(TEXT("faces off the ground road's edges (along the viaduct or the tunnel)"), Stray, 0);
	TestTrue(FString::Printf(TEXT("faces all along both of the ground road's edges (%.0f of 24000 cm)"), Length), FMath::Abs(Length - 24000.0) < 300.0);
	return true;
}

#endif
