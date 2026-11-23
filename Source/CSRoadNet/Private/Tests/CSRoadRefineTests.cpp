#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSRoadGpuMesh.h"
#include "CSRoadNetworkFile.h"
#include "CSRoadTestUtils.h"
#include "Misc/Paths.h"

using namespace CSRoad;

namespace
{
static const TCHAR* CSRoadRefineTests_Kinds[3] = { nullptr, TEXT("startInstance"), TEXT("endInstance") };

// Per node instance, the refined triangle count against the golden export's RoadMeshRefinement.Refine.
// Each split compares a chord error with 1 cm, so a decision near the threshold flips with the
// geometry's rounding: an export with the inputs moved by at most one ulp changes the C#
// reference's own count on 27% of the Palmsland node instances, by 0.14% of all triangles summed
// over instances. The budget is on that sum.
struct FCSRoadRefineTests_Counts
{
	int64 Instances = 0;
	int64 Mismatches = 0;
	int64 AbsoluteDifference = 0;
	int64 Triangles = 0;
	int64 GoldenTriangles = 0;
	int64 Midpoints = 0;
	int64 GoldenVertices = 0;
	int32 Logged = 0;

	void Add(FAutomationTestBase& Test, const FString& Label, const FGpuRoadMeshInput& Mesh, const FGpuMeshInstance& Instance, const TSharedPtr<FJsonObject>& Golden)
	{
		const TSharedPtr<FJsonObject>* Refined = nullptr;
		if (!Golden->TryGetObjectField(TEXT("refined"), Refined)) return;
		const int64 Expected = int64((*Refined)->GetNumberField(TEXT("triangles")));
		Instances++;
		Triangles += Instance.RefinedTriangleCount;
		GoldenTriangles += Expected;
		Midpoints += Instance.RefinedVertexCount;
		GoldenVertices += int64((*Refined)->GetNumberField(TEXT("vertices"))) - int64(Mesh.Meshes[Instance.Mesh].VertexCount);
		if (int64(Instance.RefinedTriangleCount) == Expected) return;
		Mismatches++;
		AbsoluteDifference += FMath::Abs(int64(Instance.RefinedTriangleCount) - Expected);
		if (Logged++ < 20) Test.AddInfo(FString::Printf(TEXT("%s: %u refined triangles, golden has %lld"), *Label, Instance.RefinedTriangleCount, Expected));
	}

	bool Report(FAutomationTestBase& Test, const FString& Name) const
	{
		const double Share = Instances > 0 ? double(Mismatches) / double(Instances) : 0.0;
		const double Difference = GoldenTriangles > 0 ? double(AbsoluteDifference) / double(GoldenTriangles) : 0.0;
		Test.AddInfo(FString::Printf(TEXT("%s: %lld refined node instances, %lld triangles (golden %lld), %lld midpoints (golden %lld new vertices); %lld instances differ (%.2f%%) by %lld triangles in all (%.4f%%)"),
			*Name, Instances, Triangles, GoldenTriangles, Midpoints, GoldenVertices, Mismatches, Share * 100.0, AbsoluteDifference, Difference * 100.0));
		if (Difference <= 0.0025) return true;
		Test.AddError(FString::Printf(TEXT("%s: the refined triangle counts differ by %.4f%% of the golden triangles (budget 0.25%%)"), *Name, Difference * 100.0));
		return false;
	}
};

bool CSRoadRefineTests_Prepare(FAutomationTestBase& Test, const FString& Id, const TArray<FRoadSpec>& Specs, const TArray<FSavedNode>& Nodes, bool bLeftHand,
	const FSavedTerrain* Terrain, TSharedPtr<FJsonObject>& OutGolden, TArray64<uint8>& OutBin, FGraph& Graph, FGpuGeometryInput& Geometry, FGpuRoadMeshInput& Mesh)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!CSRoadTest::LoadGolden(Id, OutGolden, OutBin))
	{
		Test.AddError(FString::Printf(TEXT("%s: golden data missing"), *Id));
		return false;
	}
	Graph.bLeftHandTraffic = bLeftHand;
	FString Error;
	if (!Graph.Build(Lib.Assets, Specs, Nodes, Error) || !Geometry.Build(Graph, Lib.Assets, Terrain, Error) || !Mesh.Build(Graph, Lib.Assets, Error)
		|| !RunRefineCountsBlocking(Geometry, Mesh, Error))
	{
		Test.AddError(FString::Printf(TEXT("%s: %s"), *Id, *Error));
		return false;
	}
	if (Mesh.NumUnconverged > 0) Test.AddWarning(FString::Printf(TEXT("%s: %u leaves did not converge"), *Id, Mesh.NumUnconverged));
	if (OutGolden->GetArrayField(TEXT("edges")).Num() != Graph.Roads.Num())
	{
		Test.AddError(FString::Printf(TEXT("%s: %d roads, golden has %d"), *Id, Graph.Roads.Num(), OutGolden->GetArrayField(TEXT("edges")).Num()));
		return false;
	}
	return true;
}
}

// Refined and deformed node meshes against the golden export: per node instance the triangle count, and
// for instances that agree, every refined triangle's corners (Unity-space position, normal, UV) in
// Refine's triangle order. RoadLab shares a midpoint between the triangles of an edge, the GPU
// creates one per split, so only triangles (not vertex lists) are comparable.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadRefineScenariosTest, "PCGPlugins.CSRoadNet.Refine.Scenarios",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadRefineScenariosTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	const TArray<FString> Ids = CSRoadTest::GoldenScenarioIds();
	if (Ids.Num() == 0)
	{
		AddWarning(TEXT("No golden data in Data/CS2Road/Golden (skipped)"));
		return true;
	}
	FCSRoadRefineTests_Counts Counts;
	// As the deform test: every vertex of an instance inherits its geometry, so the symmetric tie in
	// elevated-cross alone puts some corners far off.
	CSRoadTest::FBudgetCompare Positions;
	CSRoadTest::FBudgetCompare Normals;
	CSRoadTest::FBudgetCompare UVs;
	Positions.OutlierBudget = Normals.OutlierBudget = UVs.OutlierBudget = 0.0025;
	for (const FString& Id : Ids)
	{
		TSharedPtr<FJsonObject> Golden;
		TArray64<uint8> Bin;
		CSRoadTest::LoadGolden(Id, Golden, Bin);
		FGraph Graph;
		FGpuGeometryInput Geometry;
		FGpuRoadMeshInput Mesh;
		if (!CSRoadRefineTests_Prepare(*this, Id, CSRoadTest::ScenarioSpecs(Golden), TArray<FSavedNode>(), Golden->GetBoolField(TEXT("leftHand")), nullptr, Golden, Bin, Graph, Geometry, Mesh)) continue;
		FString Error;
		TArray<float> Vertices;
		TArray<uint32> Indices;
		if (!RunDeformBlocking(Geometry, Mesh, Vertices, nullptr, &Indices, Error))
		{
			AddError(FString::Printf(TEXT("%s: %s"), *Id, *Error));
			continue;
		}
		const TArray<TSharedPtr<FJsonValue>>& Edges = Golden->GetArrayField(TEXT("edges"));
		for (int32 Road = 0; Road < Edges.Num(); Road++)
		{
			for (int32 Kind = 1; Kind <= 2; Kind++)
			{
				const TSharedPtr<FJsonObject> GoldenInstance = Edges[Road]->AsObject()->GetObjectField(CSRoadRefineTests_Kinds[Kind]);
				const FGpuMeshInstance& Instance = Mesh.Instances[Road * 3 + Kind];
				const FString Label = FString::Printf(TEXT("%s.road%d.%s"), *Id, Road, CSRoadRefineTests_Kinds[Kind]);
				const int64 MismatchesBefore = Counts.Mismatches;
				Counts.Add(*this, Label, Mesh, Instance, GoldenInstance);
				const TSharedPtr<FJsonObject>* Refined = nullptr;
				if (Counts.Mismatches != MismatchesBefore || !GoldenInstance->TryGetObjectField(TEXT("refined"), Refined)) continue;
				const int64 Offset = int64((*Refined)->GetNumberField(TEXT("corners")));
				TArray<double> MineP, GoldenP, MineN, GoldenN, MineUV, GoldenUV;
				for (uint32 Triangle = 0; Triangle < Instance.RefinedTriangleCount; Triangle++)
				{
					// The index stream holds corners 0, 2, 1 (UE winding).
					const uint32* Written = Indices.GetData() + Instance.IndexOffset + Triangle * 3u;
					const uint32 Corners[3] = { Written[0], Written[2], Written[1] };
					for (int32 Corner = 0; Corner < 3; Corner++)
					{
						float G[8];
						FMemory::Memcpy(G, Bin.GetData() + Offset + (int64(Triangle) * 3 + Corner) * int64(sizeof(G)), sizeof(G));
						const float* M = Vertices.GetData() + int64(Corners[Corner]) * 8;
						for (int32 C = 0; C < 3; C++)
						{
							MineP.Add(M[C]);
							GoldenP.Add(G[C]);
							MineN.Add(M[3 + C]);
							GoldenN.Add(G[3 + C]);
						}
						MineUV.Append({ M[6], M[7] });
						GoldenUV.Append({ G[6], G[7] });
					}
				}
				Positions.Add(*this, Label + TEXT(".position"), MineP, GoldenP);
				Normals.Add(*this, Label + TEXT(".normal"), MineN, GoldenN);
				UVs.Add(*this, Label + TEXT(".uv"), MineUV, GoldenUV);
			}
		}
	}
	const bool bCounts = Counts.Report(*this, FString::Printf(TEXT("%d scenarios"), Ids.Num()));
	const bool bPositions = Positions.Report(*this, TEXT("refined corner positions (m)"), 0.0);
	const bool bNormals = Normals.Report(*this, TEXT("refined corner normals"), 0.0);
	const bool bUVs = UVs.Report(*this, TEXT("refined corner uvs"), 0.0);
	return bCounts && bPositions && bNormals && bUVs;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadRefinePalmslandTest, "PCGPlugins.CSRoadNet.Refine.Palmsland",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadRefinePalmslandTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	const FString Path = CSRoadTest::PalmslandNetwork();
	if (!Lib.bLoaded || !FPaths::FileExists(Path) || !FPaths::FileExists(FPaths::Combine(CSRoadTest::GoldenDir(), TEXT("palmsland.json"))))
	{
		AddWarning(TEXT("Palmsland network or golden data missing (skipped)"));
		return true;
	}
	FSavedNetwork Network;
	FString Error;
	if (!Network.Load(Path, &Lib.Assets, true, Error))
	{
		AddError(Error);
		return false;
	}
	TSharedPtr<FJsonObject> Golden;
	TArray64<uint8> Bin;
	FGraph Graph;
	FGpuGeometryInput Geometry;
	FGpuRoadMeshInput Mesh;
	const double Start = FPlatformTime::Seconds();
	if (!CSRoadRefineTests_Prepare(*this, TEXT("palmsland"), Network.Roads, Network.Nodes, Network.bLeftHandTraffic, &Network.Terrain, Golden, Bin, Graph, Geometry, Mesh)) return false;
	const double Milliseconds = (FPlatformTime::Seconds() - Start) * 1000.0;
	FCSRoadRefineTests_Counts Counts;
	const TArray<TSharedPtr<FJsonValue>>& Edges = Golden->GetArrayField(TEXT("edges"));
	for (int32 Road = 0; Road < Edges.Num(); Road++)
	{
		for (int32 Kind = 1; Kind <= 2; Kind++)
		{
			Counts.Add(*this, FString::Printf(TEXT("palmsland.road%d.%s"), Road, CSRoadRefineTests_Kinds[Kind]), Mesh, Mesh.Instances[Road * 3 + Kind],
				Edges[Road]->AsObject()->GetObjectField(CSRoadRefineTests_Kinds[Kind]));
		}
	}
	AddInfo(FString::Printf(TEXT("palmsland: graph, geometry, composition meshes and the refinement count graph took %.0f ms"), Milliseconds));
	return Counts.Report(*this, FString::Printf(TEXT("palmsland, %d roads"), Network.Roads.Num()));
}

namespace
{
// The junctions the level-by-level refinement (CityEditGpu B8) is held against the depth-first one on.
static const TCHAR* CSRoadRefineTests_Junctions[] = { TEXT("cross"), TEXT("tee"), TEXT("five-way"), TEXT("six-way@Medium_Road_Divided"), TEXT("elevated-cross"),
	TEXT("asymmetric-tee@Highway_Twoway_-_2_lanes"), TEXT("sloped-junction"), TEXT("acute-y") };

// A mesh input drawn as the tests read it back: the Unity-space vertices (8 floats each) and the refined instances' indices.
struct FCSRoadRefineTests_Drawn
{
	TArray<float> Vertices;
	TArray<uint32> Indices;
};

bool CSRoadRefineTests_Draw(FAutomationTestBase& Test, const FString& Label, const FGpuGeometryInput& Geometry, const FGpuRoadMeshInput& Mesh, FCSRoadRefineTests_Drawn& Out)
{
	FString Error;
	if (RunDeformBlocking(Geometry, Mesh, Out.Vertices, nullptr, &Out.Indices, Error)) return true;
	Test.AddError(FString::Printf(TEXT("%s: %s"), *Label, *Error));
	return false;
}

// How many sizes differ between two inputs laid out over the same instances: each refined instance's leaves and midpoints, and the
// unconverged leaves; the first few logged.
int32 CSRoadRefineTests_SizeDifferences(FAutomationTestBase& Test, const FString& Label, const FGpuRoadMeshInput& Mine, const FGpuRoadMeshInput& Theirs)
{
	if (Mine.Instances.Num() != Theirs.Instances.Num())
	{
		Test.AddError(FString::Printf(TEXT("%s: %d instances, the depth-first input has %d"), *Label, Mine.Instances.Num(), Theirs.Instances.Num()));
		return 1;
	}
	int32 Differences = Mine.NumUnconverged != Theirs.NumUnconverged ? 1 : 0;
	for (int32 I = 0; I < Mine.Instances.Num(); I++)
	{
		const FGpuMeshInstance& A = Mine.Instances[I];
		const FGpuMeshInstance& B = Theirs.Instances[I];
		if (A.RefinedTriangleCount == B.RefinedTriangleCount && A.RefinedVertexCount == B.RefinedVertexCount) continue;
		if (Differences++ < 3) Test.AddInfo(FString::Printf(TEXT("%s: instance %d has %u leaves and %u midpoints, depth first %u and %u"), *Label, I, A.RefinedTriangleCount,
			A.RefinedVertexCount, B.RefinedTriangleCount, B.RefinedVertexCount));
	}
	return Differences;
}

// How many vertex floats (bit for bit) and indices differ between two drawings of inputs with the same layout; the first few logged.
int32 CSRoadRefineTests_DrawnDifferences(FAutomationTestBase& Test, const FString& Label, const FCSRoadRefineTests_Drawn& Mine, const FCSRoadRefineTests_Drawn& Theirs)
{
	if (Mine.Vertices.Num() != Theirs.Vertices.Num() || Mine.Indices.Num() != Theirs.Indices.Num())
	{
		Test.AddError(FString::Printf(TEXT("%s: %d vertex floats and %d indices, depth first %d and %d"), *Label, Mine.Vertices.Num(), Mine.Indices.Num(), Theirs.Vertices.Num(),
			Theirs.Indices.Num()));
		return 1;
	}
	int32 Differences = 0;
	for (int32 I = 0; I < Mine.Vertices.Num(); I++)
	{
		if (FMemory::Memcmp(&Mine.Vertices[I], &Theirs.Vertices[I], sizeof(float)) == 0) continue;
		if (Differences++ < 3) Test.AddInfo(FString::Printf(TEXT("%s: vertex %d float %d is %.9g, depth first %.9g"), *Label, I / 8, I % 8, Mine.Vertices[I], Theirs.Vertices[I]));
	}
	for (int32 I = 0; I < Mine.Indices.Num(); I++)
	{
		if (Mine.Indices[I] == Theirs.Indices[I]) continue;
		if (Differences++ < 6) Test.AddInfo(FString::Printf(TEXT("%s: index %d (triangle %d) is %u, depth first %u"), *Label, I, I / 3, Mine.Indices[I], Theirs.Indices[I]));
	}
	return Differences;
}

int32 CSRoadRefineTests_Leaves(const FGpuRoadMeshInput& Mesh)
{
	int32 Leaves = 0;
	for (const FGpuMeshInstance& Instance : Mesh.Instances) Leaves += int32(Instance.RefinedTriangleCount);
	return Leaves;
}
}

// The level-by-level refinement (CityEditGpu B8, CSRoadGpuMesh.h) against the depth-first one it replaced, on a few junctions: the
// same sizes for every refined instance and the same deformed vertices (bit for bit) and indices, so the same triangles in the same
// order. For each junction:
//  - the whole graph, counted and drawn each way;
//  - a tile's share (the even roads drawn, the odd roads' node instances as context) drawn from the whole graph's count, as the road
//    tiles of a round are (ApplyRefinementFrom), against the same share counted and drawn depth first; it is drawn before the whole
//    graph, so its graph is the one that writes the shared refinement and the whole graph's copies from it;
//  - counted with room for only 64 split triangles, waiting (RunRefineCountsBlocking) and without (FRefineCountsReadback, with an
//    FRefineCountsExtra that leaves the tables out and copies the edge table back instead): it counts again with more room and comes out
//    the same, and the extra copy that landed with the first round trip is the edge table.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadRefineLevelByLevelTest, "PCGPlugins.CSRoadNet.Refine.LevelByLevel",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadRefineLevelByLevelTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	int32 Compared = 0;
	for (const TCHAR* Id : CSRoadRefineTests_Junctions)
	{
		TSharedPtr<FJsonObject> Golden;
		TArray64<uint8> Bin;
		if (!CSRoadTest::LoadGolden(Id, Golden, Bin))
		{
			AddWarning(FString::Printf(TEXT("%s: golden data missing (skipped)"), Id));
			continue;
		}
		FGraph Graph;
		Graph.bLeftHandTraffic = Golden->GetBoolField(TEXT("leftHand"));
		FGpuGeometryInput Geometry;
		FString Error;
		if (!Graph.Build(Lib.Assets, CSRoadTest::ScenarioSpecs(Golden), TArray<FSavedNode>(), Error) || !Geometry.Build(Graph, Lib.Assets, nullptr, Error))
		{
			AddError(FString::Printf(TEXT("%s: %s"), Id, *Error));
			continue;
		}
		const FString Name(Id);

		// The whole graph, counted each way.
		FGpuRoadMeshInput DepthFirst;
		FGpuRoadMeshInput Levels;
		DepthFirst.bLegacyRefine = true;
		if (!DepthFirst.Build(Graph, Lib.Assets, Error) || !RunRefineCountsBlocking(Geometry, DepthFirst, Error) || !Levels.Build(Graph, Lib.Assets, Error)
			|| !RunRefineCountsBlocking(Geometry, Levels, Error))
		{
			AddError(FString::Printf(TEXT("%s: %s"), Id, *Error));
			continue;
		}
		if (!TestTrue(Name + TEXT(": refined instances"), DepthFirst.RefineInstances.Num() > 0)) continue;
		TestEqual(Name + TEXT(": sizes that differ, whole graph"), CSRoadRefineTests_SizeDifferences(*this, Name + TEXT(" whole"), Levels, DepthFirst), 0);

		// A tile's share, drawn from the whole graph's refinement (first: its graph writes it), against the share counted depth first.
		TArray<FGpuInstanceRef> Drawn;
		TArray<FGpuInstanceRef> Context;
		for (int32 Road = 0; Road < Graph.Roads.Num(); Road++)
		{
			if (Road % 2 == 0) for (int32 Kind = 0; Kind < 3; Kind++) Drawn.Add({ Road, Kind });
			else Context.Append({ FGpuInstanceRef{ Road, 1 }, FGpuInstanceRef{ Road, 2 } });
		}
		FGpuRoadMeshInput ShareDepthFirst;
		FGpuRoadMeshInput Share;
		ShareDepthFirst.bLegacyRefine = true;
		if (!ShareDepthFirst.BuildSubset(Graph, Lib.Assets, Drawn, Context, nullptr, Error) || !RunRefineCountsBlocking(Geometry, ShareDepthFirst, Error)
			|| !Share.BuildSubset(Graph, Lib.Assets, Drawn, Context, nullptr, Error) || !Share.ApplyRefinementFrom(Levels, Error))
		{
			AddError(FString::Printf(TEXT("%s share: %s"), Id, *Error));
			continue;
		}
		TestTrue(Name + TEXT(": the share draws from the whole graph's refinement"), Share.Refinement.IsValid() && Share.Refinement == Levels.Refinement);
		TestEqual(Name + TEXT(": sizes that differ, share"), CSRoadRefineTests_SizeDifferences(*this, Name + TEXT(" share"), Share, ShareDepthFirst), 0);
		FCSRoadRefineTests_Drawn ShareDrawn;
		FCSRoadRefineTests_Drawn ShareDepthFirstDrawn;
		const bool bShareDrawn = CSRoadRefineTests_Draw(*this, Name + TEXT(" share"), Geometry, Share, ShareDrawn)
			&& CSRoadRefineTests_Draw(*this, Name + TEXT(" share depth first"), Geometry, ShareDepthFirst, ShareDepthFirstDrawn);
		if (bShareDrawn) TestEqual(Name + TEXT(": vertex floats and indices that differ, share"), CSRoadRefineTests_DrawnDifferences(*this, Name + TEXT(" share"), ShareDrawn, ShareDepthFirstDrawn), 0);

		// The whole graph drawn each way (the level-by-level one copies what the share's graph wrote).
		FCSRoadRefineTests_Drawn LevelsDrawn;
		FCSRoadRefineTests_Drawn DepthFirstDrawn;
		const bool bWholeDrawn = CSRoadRefineTests_Draw(*this, Name + TEXT(" whole"), Geometry, Levels, LevelsDrawn)
			&& CSRoadRefineTests_Draw(*this, Name + TEXT(" whole depth first"), Geometry, DepthFirst, DepthFirstDrawn);
		if (bWholeDrawn) TestEqual(Name + TEXT(": vertex floats and indices that differ, whole graph"), CSRoadRefineTests_DrawnDifferences(*this, Name + TEXT(" whole"), LevelsDrawn, DepthFirstDrawn), 0);

		// Short of room, waiting: counted again with more, the same sizes and drawing.
		FGpuRoadMeshInput Short;
		if (!Short.Build(Graph, Lib.Assets, Error))
		{
			AddError(FString::Printf(TEXT("%s: %s"), Id, *Error));
			continue;
		}
		Short.RefineRoomForTest = 64;
		if (!RunRefineCountsBlocking(Geometry, Short, Error)) AddError(FString::Printf(TEXT("%s short of room: %s"), Id, *Error));
		else
		{
			TestTrue(Name + TEXT(": short of room, counted again"), Short.NumRefineRecounts > 0);
			TestEqual(Name + TEXT(": sizes that differ, short of room"), CSRoadRefineTests_SizeDifferences(*this, Name + TEXT(" short of room"), Short, DepthFirst), 0);
			FCSRoadRefineTests_Drawn ShortDrawn;
			if (bWholeDrawn && CSRoadRefineTests_Draw(*this, Name + TEXT(" short of room"), Geometry, Short, ShortDrawn)) TestEqual(Name + TEXT(": vertex floats and indices that differ, short of room"),
				CSRoadRefineTests_DrawnDifferences(*this, Name + TEXT(" short of room"), ShortDrawn, DepthFirstDrawn), 0);
		}

		// Short of room without waiting, with an extra copy instead of the tables (CityEditGpu B1's hook).
		FGpuRoadMeshInput Async;
		FGpuGeometryResult Tables;
		if (!Async.Build(Graph, Lib.Assets, Error) || !RunRefineCountsBlocking(Geometry, DepthFirst, Error, &Tables))
		{
			AddError(FString::Printf(TEXT("%s: %s"), Id, *Error));
			continue;
		}
		Async.RefineRoomForTest = 64;
		const uint32 TableWords = Geometry.NumEntities * uint32(sizeof(EdgeGeometry) / sizeof(uint32));
		FRefineCountsExtra Extra;
		Extra.bTables = false;
		Extra.Words.Add(TableWords);
		Extra.AddPasses = [](FRDGBuilder&, const FGpuGeometryOutput& GeometryOut) { return TArray<FRDGBufferRef>{ GeometryOut.EdgeGeometry }; };
		FRefineCountsReadback Readback(FGpuGeometryInput(Geometry), MoveTemp(Async), TSharedPtr<const void>(), MoveTemp(Extra));
		Readback.Wait();
		FGpuGeometryInput Back;
		FGpuRoadMeshInput Landed;
		FGpuGeometryResult Result;
		FPooledGeometry Kept;
		TArray<TArray<uint32>> Copies;
		if (!Readback.Finish(Back, Landed, Result, Kept, Error, &Copies)) AddError(FString::Printf(TEXT("%s without waiting: %s"), Id, *Error));
		else
		{
			TestTrue(Name + TEXT(": short of room without waiting, counted again"), Landed.NumRefineRecounts > 0);
			TestEqual(Name + TEXT(": sizes that differ, short of room without waiting"), CSRoadRefineTests_SizeDifferences(*this, Name + TEXT(" without waiting"), Landed, DepthFirst), 0);
			TestEqual(Name + TEXT(": without waiting, no tables"), Result.Edges.Num(), 0);
			TestTrue(Name + TEXT(": without waiting, the extra copy is the edge table"), Copies.Num() == 1 && Copies[0].Num() == int32(TableWords) && Tables.Edges.Num() == int32(Geometry.NumEntities)
				&& FMemory::Memcmp(Copies[0].GetData(), Tables.Edges.GetData(), TableWords * sizeof(uint32)) == 0);
		}
		AddInfo(FString::Printf(TEXT("%s: %d refined instances, %d leaves, %u midpoints, %u unconverged; level by level counted again %u times (short of room: %u, without waiting: %u)"),
			Id, Levels.RefineInstances.Num(), CSRoadRefineTests_Leaves(Levels), Levels.NumMidpoints, Levels.NumUnconverged, Levels.NumRefineRecounts, Short.NumRefineRecounts,
			Landed.NumRefineRecounts));
		Compared++;
	}
	TestTrue(TEXT("junctions compared"), Compared > 0 || !FPaths::DirectoryExists(CSRoadTest::GoldenDir()));
	return true;
}

#endif
