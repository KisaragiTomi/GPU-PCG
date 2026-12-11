#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/SplineComponent.h"
#include "Containers/Ticker.h"
#include "CSCityBuildingActor.h"
#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityGroundKit.h"
#include "CSCityGroundResident.h"
#include "CSCityPathActor.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"

// CityEditGpu G2 (CSCityGroundResident.h): the ground's inputs kept on the GPU, a set of each kind for the world and an index of it by ground
// tile, against what the CPU gathered for each tile before.

namespace
{
using namespace CSCity;

const TCHAR* const CSCityGroundResidentTests_Kinds[GroundInputKinds] = { TEXT("plots"), TEXT("edges"), TEXT("paths") };

// How many of A's triangles have no triangle of B with the same material whose corners are A's within Tolerance (cm), each of B's taken once.
// The mesh's passes put its vertices and triangles where atomics do, so two runs on the same pieces differ in their order; since CityEditGpu
// G3 nothing else (a corner welds to the first of its kind at its place by where it is), so the same inputs match at a Tolerance of 0.
int32 CSCityGroundResidentTests_Unmatched(const FGroundMeshData& A, const FGroundMeshData& B, double Tolerance)
{
	constexpr double Cell = 25.0;
	auto Corners = [](const FGroundMeshData& Mesh, int32 T, FVector (&Out)[3])
	{
		for (int32 K = 0; K < 3; K++)
		{
			const uint32 I = Mesh.Indices[T * 3 + K];
			Out[K] = Mesh.Positions.IsValidIndex(int32(I)) ? FVector(Mesh.Positions[int32(I)]) : FVector(1e30);
		}
	};
	auto CellOf = [](const FVector (&C)[3]) { const FVector M = (C[0] + C[1] + C[2]) / 3.0; return FIntVector(FMath::FloorToInt32(M.X / Cell), FMath::FloorToInt32(M.Y / Cell), FMath::FloorToInt32(M.Z / Cell)); };
	TMultiMap<FIntVector, int32> ByCell;
	const int32 NumB = B.Indices.Num() / 3;
	for (int32 T = 0; T < NumB; T++)
	{
		FVector C[3];
		Corners(B, T, C);
		ByCell.Add(CellOf(C), T);
	}
	TBitArray<> Taken(false, NumB);
	int32 Unmatched = 0;
	TArray<int32> Found;
	const int32 NumA = A.Indices.Num() / 3;
	for (int32 T = 0; T < NumA; T++)
	{
		FVector C[3];
		Corners(A, T, C);
		const uint32 Material = A.Materials.IsValidIndex(T) ? A.Materials[T] : 0u;
		const FIntVector Middle = CellOf(C);
		bool bFound = false;
		for (int32 Z = -1; Z <= 1 && !bFound; Z++)
		{
			for (int32 Y = -1; Y <= 1 && !bFound; Y++)
			{
				for (int32 X = -1; X <= 1 && !bFound; X++)
				{
					Found.Reset();
					ByCell.MultiFind(Middle + FIntVector(X, Y, Z), Found);
					for (const int32 Other : Found)
					{
						if (Taken[Other] || (B.Materials.IsValidIndex(Other) ? B.Materials[Other] : 0u) != Material) continue;
						FVector D[3];
						Corners(B, Other, D);
						// Corner for corner, each of D's once: a triangle with two corners at one place must not take a neighbour that has
						// that place and the third (with any of D's corners allowed, a mesh left 23 of its 531 triangles unmatched against itself).
						static const int32 Orders[6][3] = { { 0, 1, 2 }, { 0, 2, 1 }, { 1, 0, 2 }, { 1, 2, 0 }, { 2, 0, 1 }, { 2, 1, 0 } };
						bool bSame = false;
						for (int32 P = 0; P < 6 && !bSame; P++) bSame = FVector::Dist(C[0], D[Orders[P][0]]) <= Tolerance && FVector::Dist(C[1], D[Orders[P][1]]) <= Tolerance && FVector::Dist(C[2], D[Orders[P][2]]) <= Tolerance;
						if (!bSame) continue;
						Taken[Other] = true;
						bFound = true;
						break;
					}
				}
			}
		}
		Unmatched += bFound ? 0 : 1;
	}
	return Unmatched;
}

bool CSCityGroundResidentTests_SameRows(const TArray<FVector4f>& A, const TArray<FVector4f>& B)
{
	return A.Num() == B.Num() && (A.Num() == 0 || FMemory::Memcmp(A.GetData(), B.GetData(), A.Num() * sizeof(FVector4f)) == 0);
}
}

// On a network with two roads crossing, batch buildings, a building placed by hand (its block kept), the height map filled from the roads and
// terraces painted on it, after each edit: every ground tile's inputs as its passes read them, packed on the GPU from its slices of the sets
// kept there, are bit for bit, kind by kind, what the CPU's gathering for the tile packs (as the write took them before CityEditGpu G2), the
// tile's box, cells and step the same; and from either, the same ground: as many instances in each slot, as many pieces, faces and triangles,
// the triangles where the other's are (to the weld); the roads either way the road map's rows (CSCityGroundRoads.h). The sets are uploaded again
// only when what they are made of changed: a build with nothing changed uploads none; a terrace stroke the edges and not the paths; a path the
// paths and not the edges; a road moved neither, the map's changes having the tiles by it looked at; another tile size every set.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundResidentTest, "PCGPlugins.CSRoadNet.City.GroundResident",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityGroundResidentTest::RunTest(const FString& Parameters)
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
	Network->Lots.BaseSide = 350.0f; // the default base box (a square about the roads) only as wide as these roads need
	Network->bBuildGround = true;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	Network->Lots.Seed = 3;
	auto AddRoad = [&](const FVector& A, const FVector& B)
	{
		ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
		if (!Road) return Road;
		Road->AttachToActor(Network, FAttachmentTransformRules::KeepWorldTransform);
		Road->Spline->Prefab = TEXT("Medium Road");
		Road->Spline->SetSplinePoints({ A, B }, ESplineCoordinateSpace::World);
		Road->Spline->SetSplinePointType(0, ESplinePointType::Linear, false);
		Road->Spline->SetSplinePointType(1, ESplinePointType::Linear);
		return Road;
	};
	ACSRoadSplineActor* Along = AddRoad(FVector(0.0, 0.0, 0.0), FVector(18000.0, 0.0, 300.0));
	ACSRoadSplineActor* Across = AddRoad(FVector(9000.0, -7000.0, 0.0), FVector(11000.0, 9000.0, 0.0));
	if (!TestNotNull(TEXT("roads"), Along) || !TestNotNull(TEXT("roads"), Across)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	auto Build = [&]()
	{
		Network->Rebuild();
		Network->FinishWrites();
	};
	// CityEditGpu wave 8 T8: a road's change has the roads' stage work the terraces' cut and squaring out again without anything waiting for it
	// (CSCityTerraceCut.h): the network writes the ground with them as they were, and again where they changed once the field has told it (its
	// ticker's GroundChanged). The edit as the editor has it once that has settled (nothing to do while CSCity.TerraceRoadCut and
	// CSCity.TerraceRoadSquare are off).
	auto Settle = [&]()
	{
		for (int32 Round = 0; Round < 4; Round++)
		{
			Field->SettleTerracesForTest();
			FTSTicker::GetCoreTicker().Tick(0.0f);
			Build();
			if (!ACSCityFieldActor::IsReadbackPending(World)) break;
		}
		Field->SettleTerracesForTest();
	};
	Build();
	Network->FillGroundHeightMap();
	// A terrace by the roads, and a building placed by hand beside the first (its block kept from the plots and the ground's props).
	Field->SetTerraceInBox(FVector2D(2000.0, 1500.0), FVector2D(7000.0, 4500.0), 225.0f);
	ACSCityBuildingActor* Building = World->SpawnActor<ACSCityBuildingActor>(FVector(14000.0, -3000.0, 0.0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("building"), Building)) return false;
	Building->Rebuild();
	Build();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	if (!TestTrue(TEXT("built: ground tiles"), Network->NumGroundTiles > 1)) return false;

	const FGroundKitShape Shape = GroundKitShape(*Kit);
	// Every tile, its inputs both ways; every Every'th tile's ground both ways. How many of each kind all the tiles read.
	auto Compare = [&](const FString& What, int32 Every)
	{
		TArray<FIntPoint> Keys;
		Network->GroundHashesForTest().GetKeys(Keys);
		Keys.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
		int32 Read[GroundInputKinds] = {};
		// The road map's quads and pieces the tiles read (CSCityGroundRoads.h).
		int32 Roads[2] = {};
		int32 Wrong = 0;
		int32 Meshes = 0;
		for (int32 Index = 0; Index < Keys.Num(); Index++)
		{
			const FIntPoint& Key = Keys[Index];
			FGroundTile Cpu;
			FGroundTile Gpu;
			const FString Tile = FString::Printf(TEXT("%s: tile (%d, %d)"), *What, Key.X, Key.Y);
			if (!TestTrue(Tile + TEXT(": inputs gathered"), Network->GroundTileInputsForTest(Key, false, Cpu)) || !TestTrue(Tile + TEXT(": inputs kept on the GPU"), Network->GroundTileInputsForTest(Key, true, Gpu))) continue;
			TestTrue(Tile + TEXT(": kept on the GPU"), Gpu.Inputs.IsValid());
			const bool bBox = Cpu.Min == Gpu.Min && Cpu.Size == Gpu.Size && Cpu.TerraceStep == Gpu.TerraceStep && Cpu.Terraces == Gpu.Terraces;
			const FGroundTerraceWindow& WA = Cpu.TerraceWindow;
			const FGroundTerraceWindow& WB = Gpu.TerraceWindow;
			const bool bWindow = WA.First == WB.First && WA.Size == WB.Size;
			if (!bBox || !bWindow)
			{
				if (Wrong++ < 6) AddError(Tile + TEXT(": its box, cells or step differ"));
				continue;
			}
			// What the passes read of each kind, packed on the CPU from the gathering and on the GPU from the sets.
			const FGroundPackedInputs A = PackGroundInputsForTest(Cpu);
			const FGroundPackedInputs B = PackGroundInputsForTest(Gpu);
			for (int32 Kind = 0; Kind < GroundInputKinds; Kind++)
			{
				const int32 Rows = int32(GroundInputRows(EGroundInput(Kind)));
				Read[Kind] += A.Rows[Kind].Num() / Rows;
				const int32 Slice = int32(Gpu.Inputs->Slice(EGroundInput(Kind), Key).Count);
				if (Slice * Rows != A.Rows[Kind].Num() && Wrong++ < 6) AddError(FString::Printf(TEXT("%s: %d %s gathered, %d in its slice"), *Tile, A.Rows[Kind].Num() / Rows, CSCityGroundResidentTests_Kinds[Kind], Slice));
				if (CSCityGroundResidentTests_SameRows(A.Rows[Kind], B.Rows[Kind])) continue;
				if (Wrong++ >= 6) continue;
				int32 First = 0;
				while (First < A.Rows[Kind].Num() && First < B.Rows[Kind].Num() && FMemory::Memcmp(&A.Rows[Kind][First], &B.Rows[Kind][First], sizeof(FVector4f)) == 0) First++;
				AddError(FString::Printf(TEXT("%s: %s: %d rows gathered, %d packed on the GPU, the first that differs %d (%s against %s)"), *Tile, CSCityGroundResidentTests_Kinds[Kind], A.Rows[Kind].Num(),
					B.Rows[Kind].Num(), First, A.Rows[Kind].IsValidIndex(First) ? *A.Rows[Kind][First].ToString() : TEXT("none"), B.Rows[Kind].IsValidIndex(First) ? *B.Rows[Kind][First].ToString() : TEXT("none")));
			}
			// The roads either way the road map's rows made for the tile.
			Roads[0] += A.Roads[0].Num() / 4;
			Roads[1] += A.Roads[1].Num() / 2;
			if ((!CSCityGroundResidentTests_SameRows(A.Roads[0], B.Roads[0]) || !CSCityGroundResidentTests_SameRows(A.Roads[1], B.Roads[1])) && Wrong++ < 6) AddError(Tile + TEXT(": the road map's rows differ"));
			if (Index % Every != 0) continue;
			// The ground from either.
			Meshes++;
			const FGroundLayout LayoutA = LayoutGround(Shape, Cpu);
			const FGroundLayout LayoutB = LayoutGround(Shape, Gpu);
			bool bSame = LayoutA.EdgeWalls.Num() == LayoutB.EdgeWalls.Num() && LayoutA.Tops() == LayoutB.Tops();
			for (int32 Slot = 0; Slot < GroundSlots; Slot++) bSame &= LayoutA.Counts[Slot] == LayoutB.Counts[Slot];
			if (!bSame && Wrong++ < 6) AddError(FString::Printf(TEXT("%s: the ground's instances or pieces differ (%d faces, %u tops; %d faces, %u tops)"), *Tile, LayoutA.EdgeWalls.Num(), LayoutA.Tops(), LayoutB.EdgeWalls.Num(), LayoutB.Tops()));
			const FGroundMeshData MeshA = MeshGround(Shape, Cpu);
			const FGroundMeshData MeshB = MeshGround(Shape, Gpu);
			const int32 Unmatched = MeshA.Indices.Num() == MeshB.Indices.Num() ? CSCityGroundResidentTests_Unmatched(MeshA, MeshB, 0.1) : -1;
			if (Unmatched != 0 && Wrong++ < 6)
			{
				AddError(FString::Printf(TEXT("%s: the ground's meshes differ (%d and %d triangles, %d and %d vertices, %d triangles unmatched)"), *Tile, MeshA.Indices.Num() / 3, MeshB.Indices.Num() / 3,
					MeshA.Positions.Num(), MeshB.Positions.Num(), Unmatched));
			}
			// CityEditGpu G3: the same inputs again, the very same mesh (the same vertices and triangles, in whatever order).
			const FGroundMeshData MeshAgain = MeshGround(Shape, Gpu);
			const int32 Again = MeshAgain.Indices.Num() == MeshB.Indices.Num() && MeshAgain.Positions.Num() == MeshB.Positions.Num() ? CSCityGroundResidentTests_Unmatched(MeshAgain, MeshB, 0.0) : -1;
			if (Again != 0 && Wrong++ < 6)
			{
				AddError(FString::Printf(TEXT("%s: the same inputs twice, two meshes (%d and %d triangles, %d and %d vertices, %d triangles unmatched)"), *Tile, MeshAgain.Indices.Num() / 3, MeshB.Indices.Num() / 3,
					MeshAgain.Positions.Num(), MeshB.Positions.Num(), Again));
			}
		}
		AddInfo(FString::Printf(TEXT("%s: %d tiles (%d meshes made both ways); read %d road quads and %d road pieces (the road map's), %d plots, %d edges, %d paths"), *What, Keys.Num(),
			Meshes, Roads[0], Roads[1], Read[0], Read[1], Read[2]));
		TestEqual(What + TEXT(": every tile's inputs and ground the same either way"), Wrong, 0);
		TArray<int32> Out;
		Out.Append(Read, GroundInputKinds);
		Out.Append(Roads, 2);
		return Out;
	};
	auto Uploads = [&]() { return Network->GroundInputUploadsForTest(); };
	auto Kind = [](EGroundInput Of) { return int32(Of); };

	const TArray<int32> Built = Compare(TEXT("built"), 1);
	// After each kind's count, the road map's quads and pieces.
	TestTrue(TEXT("built: the road map's quads and pieces read"), Built[GroundInputKinds] > 0 && Built[GroundInputKinds + 1] > 0);
	TestTrue(TEXT("built: plots read"), Built[Kind(EGroundInput::Lots)] > 0);
	TestTrue(TEXT("built: outline edges read"), Built[Kind(EGroundInput::TerraceEdges)] > 0);

	// Nothing changed: nothing uploaded.
	Build();
	const TArray<int32> Settled = Uploads();
	Build();
	TestTrue(TEXT("unchanged: nothing uploaded"), Uploads() == Settled);

	// A terrace stroke over the first road's side: the outlines' edges again, not the paths.
	Field->BrushChannel = ECSCityFieldChannel::Terrace;
	Field->BrushRadius = 4.0f;
	Field->BrushTerraceLevels = 2;
	Field->BeginTerraceStroke(FVector(4000.0, -2500.0, 0.0));
	for (double X = 3000.0; X <= 6000.0; X += 500.0) Field->PaintDab(FVector2D(X, -2500.0));
	Field->EndPaintStroke();
	Build();
	{
		const TArray<int32> Now = Uploads();
		TestTrue(TEXT("stroke: the edges uploaded again"), Now[Kind(EGroundInput::TerraceEdges)] > Settled[Kind(EGroundInput::TerraceEdges)]);
		TestEqual(TEXT("stroke: the paths not"), Now[Kind(EGroundInput::Paths)], Settled[Kind(EGroundInput::Paths)]);
	}
	Compare(TEXT("stroke"), 2);

	// A path up onto the terrace (stairs in a well): the paths again, not the edges.
	const TArray<int32> BeforePath = Uploads();
	ACSCityPathActor* Path = World->SpawnActor<ACSCityPathActor>();
	if (!TestNotNull(TEXT("path"), Path)) return false;
	Path->Width = 3.0f;
	Path->Path->SetSplinePoints({ FVector(4500.0, 900.0, 0.0), FVector(4500.0, 3600.0, 0.0) }, ESplineCoordinateSpace::World);
	Build();
	{
		const TArray<int32> Now = Uploads();
		TestTrue(TEXT("path: the paths uploaded again"), Now[Kind(EGroundInput::Paths)] > BeforePath[Kind(EGroundInput::Paths)]);
		TestEqual(TEXT("path: the edges not"), Now[Kind(EGroundInput::TerraceEdges)], BeforePath[Kind(EGroundInput::TerraceEdges)]);
	}
	const TArray<int32> WithPath = Compare(TEXT("path"), 2);
	TestTrue(TEXT("path: paths read"), WithPath[Kind(EGroundInput::Paths)] > 0);

	// The crossing road moved: the road map's changes have the tiles by it looked at (CSCityGroundRoads.h); the paths and the edges not uploaded
	// again.
	const TArray<int32> BeforeRoad = Uploads();
	Network->MarkGroundForTest();
	Across->Spline->SetSplinePoints({ FVector(10000.0, -7000.0, 0.0), FVector(11500.0, 9000.0, 0.0) }, ESplineCoordinateSpace::World);
	Build();
	{
		const TArray<int32> Now = Uploads();
		TestTrue(TEXT("road moved: the map's changes had tiles looked at"), Network->GroundRoadMapTilesSinceMarkForTest().Num() > 0);
		TestEqual(TEXT("road moved: the paths not"), Now[Kind(EGroundInput::Paths)], BeforeRoad[Kind(EGroundInput::Paths)]);
		TestEqual(TEXT("road moved: the edges not"), Now[Kind(EGroundInput::TerraceEdges)], BeforeRoad[Kind(EGroundInput::TerraceEdges)]);
	}
	Settle();
	Compare(TEXT("road moved"), 2);

	// A triangle whose point squaring cuts off (the cells under it moved), far from the rest.
	Field->SetTerraceInPolygon({ FVector2D(12500.0, 3000.0), FVector2D(15500.0, 2196.0), FVector2D(15500.0, 3804.0) }, 300.0f);
	Build();
	Compare(TEXT("triangle"), 3);

	// Ground tiles of another size: every set made again for them.
	const TArray<int32> BeforeSize = Uploads();
	Network->GroundTileSize = 32.0f;
	Build();
	{
		const TArray<int32> Now = Uploads();
		for (int32 Of = 0; Of < GroundInputKinds; Of++) TestTrue(FString::Printf(TEXT("another tile size: the %s uploaded again"), CSCityGroundResidentTests_Kinds[Of]), Now[Of] > BeforeSize[Of]);
	}
	Settle();
	Compare(TEXT("another tile size"), 4);
	return true;
}

#endif
