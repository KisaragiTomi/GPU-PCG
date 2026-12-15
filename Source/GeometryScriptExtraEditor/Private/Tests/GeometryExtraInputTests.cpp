#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMesh/DynamicMeshAttributeSet.h"
#include "Generators/MinimalBoxMeshGenerator.h"
#include "GeometryAsync.h"
#include "GeometryGeneral.h"
#include "GeometryGenerate.h"
#include "GeometryMathUtils.h"
#include "UDynamicMesh.h"

// -----------------------------------------------------------------------------
// Blueprint-callable geometry helpers on inputs a Blueprint passes easily, which used to crash or write out of
// bounds (Docs/Review_CodeRedundancy.md P0 #7-#12, #16, #24 and what the 12-15 pass found next to them):
//  1. A None mesh: every helper returns without touching anything.
//  2. PrimNormal on an empty mesh found no nearest triangle and read triangle -1. Now the normal is zero.
//  3. UVAttribTransf: a UV layer either mesh lacks used to be dereferenced as null, and a target with fewer UV
//     elements than the source was read and written past its end. Now both report failure; the elements the
//     target does have still get the source's values, and matching meshes transfer exactly as before.
//  4. ColorAttribTransf on meshes without a color layer (the default) dereferenced a null overlay.
//  5. FillUVData with a negative layer count asserted in the engine, and without layer 2 or a color layer it
//     dereferenced null. Now both warn and leave the mesh alone.
//  6. WindDataForTree on an empty mesh divided by zero looking for a texture layout. Now it writes nothing.
//  7. UPolyLine on a default poly path (no point array) dereferenced null; ResampleByCount with no samples wrote
//     index -1, and with a one-point path read index 1. Now they return empty paths; ordinary paths unchanged.
//  8. ProcessAsync with a batch size of 0 divided by zero. Ordinary batches still come back whole and in order.
// -----------------------------------------------------------------------------

namespace
{
	/** NumTriangles separate triangles, each corner with its own element in UV layer 0: U = Offset + t + 0.1 k. */
	UDynamicMesh* GeometryExtraInputs_Mesh(int32 NumTriangles, float Offset)
	{
		UDynamicMesh* Mesh = NewObject<UDynamicMesh>();
		Mesh->EditMesh([NumTriangles, Offset](FDynamicMesh3& Edit)
		{
			Edit.EnableAttributes();
			FDynamicMeshUVOverlay* UVs = Edit.Attributes()->GetUVLayer(0);
			for (int32 t = 0; t < NumTriangles; ++t)
			{
				const int32 A = Edit.AppendVertex(FVector3d(200.0 * t, 0, 0));
				const int32 B = Edit.AppendVertex(FVector3d(200.0 * t + 100, 0, 0));
				const int32 C = Edit.AppendVertex(FVector3d(200.0 * t, 100, 0));
				const int32 Triangle = Edit.AppendTriangle(A, B, C);
				FIndex3i Elements;
				for (int32 k = 0; k < 3; ++k) Elements[k] = UVs->AppendElement(FVector2f(Offset + t + 0.1f * k, 0.5f * k));
				UVs->SetTriangle(Triangle, Elements);
			}
		});
		return Mesh;
	}

	TArray<FVector2f> GeometryExtraInputs_UVs(UDynamicMesh* Mesh)
	{
		TArray<FVector2f> Out;
		Mesh->ProcessMesh([&Out](const FDynamicMesh3& Read)
		{
			const FDynamicMeshUVOverlay* UVs = Read.Attributes()->GetUVLayer(0);
			for (int32 Element : UVs->ElementIndicesItr()) Out.Add(UVs->GetElement(Element));
		});
		return Out;
	}

	FGeometryScriptPolyPath GeometryExtraInputs_Path(int32 NumPoints)
	{
		FGeometryScriptPolyPath Path;
		Path.Reset();
		for (int32 i = 0; i < NumPoints; ++i) Path.Path->Add(FVector(100.0 * i, 0, 0));
		return Path;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FGeometryExtraInputsTest,
	"PCGPlugins.GeometryScriptExtraEditor.Inputs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FGeometryExtraInputsTest::RunTest(const FString& Parameters)
{
	// 1. None meshes.
	bool Success = true;
	FVector Normal(1, 2, 3);
	TestNull(TEXT("BlurVertexNormals(None)"), UGeometryGeneral::BlurVertexNormals(nullptr));
	TestNull(TEXT("PrimNormal(None)"), UGeometryGeneral::PrimNormal(nullptr, FVector::ZeroVector, Normal));
	TestNull(TEXT("FillUVData(None)"), UGeometryGeneral::FillUVData(nullptr, 3));
	UGeometryGeneral::UVAttribTransf(nullptr, nullptr, Success, 0);
	TestFalse(TEXT("UVAttribTransf(None) reports failure"), Success);
	Success = true;
	UGeometryGeneral::ColorAttribTransf(nullptr, nullptr, Success);
	TestFalse(TEXT("ColorAttribTransf(None) reports failure"), Success);

	// 2. Empty mesh.
	UDynamicMesh* Empty = NewObject<UDynamicMesh>();
	UGeometryGeneral::PrimNormal(Empty, FVector(0, 0, 100), Normal);
	TestEqual(TEXT("PrimNormal on an empty mesh gives a zero normal"), Normal, FVector::ZeroVector);

	// 3. UV transfer.
	{
		UDynamicMesh* Source = GeometryExtraInputs_Mesh(2, 10.0f);
		UDynamicMesh* Same = GeometryExtraInputs_Mesh(2, 0.0f);
		UGeometryGeneral::UVAttribTransf(Source, Same, Success, 0);
		TestTrue(TEXT("matching meshes: the transfer succeeds"), Success);
		TestTrue(TEXT("matching meshes: the target now holds the source's UVs"), GeometryExtraInputs_UVs(Same) == GeometryExtraInputs_UVs(Source));

		UDynamicMesh* Smaller = GeometryExtraInputs_Mesh(1, 0.0f);
		UGeometryGeneral::UVAttribTransf(Source, Smaller, Success, 0);
		TestFalse(TEXT("a target with fewer UV elements: the transfer reports failure"), Success);
		const TArray<FVector2f> SourceUVs = GeometryExtraInputs_UVs(Source);
		const TArray<FVector2f> SmallerUVs = GeometryExtraInputs_UVs(Smaller);
		if (TestEqual(TEXT("a target with fewer UV elements keeps its own element count"), SmallerUVs.Num(), 3))
		{
			TestTrue(TEXT("the elements the target has get the source's values"), SmallerUVs == TArray<FVector2f>(SourceUVs.GetData(), 3));
		}

		UDynamicMesh* Target = GeometryExtraInputs_Mesh(2, 0.0f);
		UGeometryGeneral::UVAttribTransf(Source, Target, Success, 1);
		TestFalse(TEXT("a UV layer the source lacks: the transfer reports failure"), Success);
		UGeometryGeneral::UVAttribTransf(Source, Target, Success, -1);
		TestFalse(TEXT("a negative UV layer: the transfer reports failure"), Success);
		TestTrue(TEXT("failed transfers leave the target's UVs alone"), GeometryExtraInputs_UVs(Target) == GeometryExtraInputs_UVs(GeometryExtraInputs_Mesh(2, 0.0f)));

		// 4. Neither mesh has a color layer.
		Success = true;
		UGeometryGeneral::ColorAttribTransf(Source, Target, Success);
		TestFalse(TEXT("ColorAttribTransf without color layers reports failure"), Success);
	}

	// 5. FillUVData.
	{
		UDynamicMesh* Mesh = GeometryExtraInputs_Mesh(1, 0.0f);
		AddExpectedMessage(TEXT("FillUVData: UVLayerNum -1 is negative"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
		TestTrue(TEXT("FillUVData with a negative layer count returns the mesh"), UGeometryGeneral::FillUVData(Mesh, -1) == Mesh);
		AddExpectedMessage(TEXT("FillUVData: TargetMesh needs UV layer 2"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
		UGeometryGeneral::FillUVData(Mesh, 1);
		TestTrue(TEXT("FillUVData without layer 2 leaves layer 0 alone"), GeometryExtraInputs_UVs(Mesh) == GeometryExtraInputs_UVs(GeometryExtraInputs_Mesh(1, 0.0f)));
	}

	// 6. WindDataForTree on an empty mesh.
	{
		TArray<FLinearColor> PivotIndex = { FLinearColor::Red };
		TArray<FLinearColor> DirExtent = { FLinearColor::Red };
		int32 SizeX = 7;
		int32 SizeY = 7;
		TArray<FVector> Holes;
		TMap<int, FVector> DebugClasses;
		AddExpectedMessage(TEXT("WindDataForTree: TargetMesh has no non-leaf components"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
		UGeometryGeneral::WindDataForTree(NewObject<UDynamicMesh>(), PivotIndex, DirExtent, SizeX, SizeY, Holes, DebugClasses);
		TestTrue(TEXT("WindDataForTree on an empty mesh writes an empty 0x0 layout"), PivotIndex.Num() == 0 && DirExtent.Num() == 0 && SizeX == 0 && SizeY == 0);
	}

	// 7. Poly paths.
	{
		const FGeometryScriptPolyPath NoPoints;
		const auto IsEmptyPath = [](const FGeometryScriptPolyPath& Path) { return !Path.Path.IsValid() || Path.Path->Num() == 0; };
		TestTrue(TEXT("ResampleByCount on a path with no point array is empty"), IsEmptyPath(UPolyLine::ResampleByCount(NoPoints, 10)));
		TestTrue(TEXT("ResampleByLength on a path with no point array is empty"), IsEmptyPath(UPolyLine::ResampleByLength(NoPoints, 50)));
		TestEqual(TEXT("ConvertPolyPathToTransforms on a path with no point array"), UPolyLine::ConvertPolyPathToTransforms(NoPoints, true).Num(), 0);
		TestEqual(TEXT("CurveU on a path with no point array"), UPolyLine::CurveU(NoPoints, true).Num(), 0);

		const FGeometryScriptPolyPath Line = GeometryExtraInputs_Path(5);
		TestTrue(TEXT("ResampleByCount with no samples is empty"), IsEmptyPath(UPolyLine::ResampleByCount(Line, 0)));
		TestTrue(TEXT("ResampleByCount of a one-point path is empty"), IsEmptyPath(UPolyLine::ResampleByCount(GeometryExtraInputs_Path(1), 5)));
		const FGeometryScriptPolyPath Resampled = UPolyLine::ResampleByCount(Line, 9);
		if (TestTrue(TEXT("ResampleByCount of a 400 cm line into 9 samples"), Resampled.Path.IsValid() && Resampled.Path->Num() == 9))
		{
			int32 Off = 0;
			for (int32 i = 0; i < 9; ++i) if (!(*Resampled.Path)[i].Equals(FVector(50.0 * i, 0, 0), 0.01)) ++Off;
			TestEqual(TEXT("the samples sit every 50 cm along the line"), Off, 0);
		}
	}

	// 8. ProcessAsync.
	{
		const TFunction<int32(int32)> Double = [](int32 i) { return 2 * i; };
		TestEqual(TEXT("ProcessAsync with a batch size of 0 does nothing"), ProcessAsync::ProcessAsync<int32>(100, 0, Double).Num(), 0);
		const TArray<int32> Doubled = ProcessAsync::ProcessAsync<int32>(100, 10, Double);
		if (TestEqual(TEXT("ProcessAsync returns every result"), Doubled.Num(), 100))
		{
			int32 Wrong = 0;
			for (int32 i = 0; i < 100; ++i) if (Doubled[i] != 2 * i) ++Wrong;
			TestEqual(TEXT("ProcessAsync keeps the results in input order"), Wrong, 0);
		}
	}
	return true;
}

// -----------------------------------------------------------------------------
// Ordinary outputs of helpers the 12-15 pass cleared of dead code:
//  1. WeldDynamicMesh: a quad whose second triangle has its own copies of the diagonal's corners welds back to 4
//     vertices and the quad's 4 boundary edges, but only within the tolerance: copies 0.5 cm away stay apart at
//     0.001 cm and weld at 1 cm.
//  2. WeldDynamicMesh: a mesh with nothing to weld keeps its counts.
//  3. VoxelMergeMeshs: the voxel union of a closed 100 cm box is a non-empty mesh about as large as the box.
//  4. FillUVData: UV layer 2 gets |0.02 * position.xy| / (element count) per corner, and the color elements the
//     UV element IDs name get the corner positions.
// -----------------------------------------------------------------------------

namespace
{
	/** The quad (0,0)-(100,100) as two triangles; the second has its own copies of the diagonal's corners, Gap cm up in Z. */
	UDynamicMesh* GeometryExtraWeld_SplitQuad(double Gap)
	{
		UDynamicMesh* Mesh = NewObject<UDynamicMesh>();
		Mesh->EditMesh([Gap](FDynamicMesh3& Edit)
		{
			const int32 P0 = Edit.AppendVertex(FVector3d(0, 0, 0));
			const int32 P1 = Edit.AppendVertex(FVector3d(100, 0, 0));
			const int32 P2 = Edit.AppendVertex(FVector3d(100, 100, 0));
			const int32 P3 = Edit.AppendVertex(FVector3d(0, 100, 0));
			const int32 Q0 = Edit.AppendVertex(FVector3d(0, 0, Gap));
			const int32 Q2 = Edit.AppendVertex(FVector3d(100, 100, Gap));
			Edit.AppendTriangle(P0, P1, P2);
			Edit.AppendTriangle(Q0, Q2, P3);
		});
		return Mesh;
	}

	FString GeometryExtraWeld_Counts(UDynamicMesh* Mesh)
	{
		FString Counts;
		Mesh->ProcessMesh([&Counts](const FDynamicMesh3& Read)
		{
			int32 Boundary = 0;
			for (int32 Edge : Read.EdgeIndicesItr()) if (Read.IsBoundaryEdge(Edge)) ++Boundary;
			Counts = FString::Printf(TEXT("%d vertices, %d triangles, %d boundary edges"), Read.VertexCount(), Read.TriangleCount(), Boundary);
		});
		return Counts;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FGeometryExtraOutputsTest,
	"PCGPlugins.GeometryScriptExtraEditor.Outputs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FGeometryExtraOutputsTest::RunTest(const FString& Parameters)
{
	const FString Split = TEXT("6 vertices, 2 triangles, 6 boundary edges");
	const FString Welded = TEXT("4 vertices, 2 triangles, 4 boundary edges");

	// 1. Duplicated diagonal corners.
	TestEqual(TEXT("the split quad before welding"), GeometryExtraWeld_Counts(GeometryExtraWeld_SplitQuad(0.0)), Split);
	TestEqual(TEXT("exact copies weld"), GeometryExtraWeld_Counts(UGeometryGeneral::WeldDynamicMesh(GeometryExtraWeld_SplitQuad(0.0), 0.001f)), Welded);
	TestEqual(TEXT("copies 0.5 cm away stay apart at a 0.001 cm tolerance"), GeometryExtraWeld_Counts(UGeometryGeneral::WeldDynamicMesh(GeometryExtraWeld_SplitQuad(0.5), 0.001f)), Split);
	TestEqual(TEXT("copies 0.5 cm away weld at a 1 cm tolerance"), GeometryExtraWeld_Counts(UGeometryGeneral::WeldDynamicMesh(GeometryExtraWeld_SplitQuad(0.5), 1.0f)), Welded);

	// 2. Nothing to weld.
	{
		UDynamicMesh* Quad = NewObject<UDynamicMesh>();
		Quad->EditMesh([](FDynamicMesh3& Edit)
		{
			const int32 P0 = Edit.AppendVertex(FVector3d(0, 0, 0));
			const int32 P1 = Edit.AppendVertex(FVector3d(100, 0, 0));
			const int32 P2 = Edit.AppendVertex(FVector3d(100, 100, 0));
			const int32 P3 = Edit.AppendVertex(FVector3d(0, 100, 0));
			Edit.AppendTriangle(P0, P1, P2);
			Edit.AppendTriangle(P0, P2, P3);
		});
		TestEqual(TEXT("a quad with shared corners welds to itself"), GeometryExtraWeld_Counts(UGeometryGeneral::WeldDynamicMesh(Quad, 0.001f)), Welded);
	}

	// 3. Voxel union of a closed box.
	{
		UDynamicMesh* Box = NewObject<UDynamicMesh>();
		Box->EditMesh([](FDynamicMesh3& Edit)
		{
			UE::Geometry::FMinimalBoxMeshGenerator Generator;
			Generator.Box = UE::Geometry::FOrientedBox3d(FVector3d::Zero(), FVector3d(50, 50, 50));
			Edit.Copy(&Generator.Generate());
		});
		UGeometryGenerate::VoxelMergeMeshs(Box, 10.0f);
		int32 Triangles = 0;
		FVector Size = FVector::ZeroVector;
		Box->ProcessMesh([&Triangles, &Size](const FDynamicMesh3& Read)
		{
			Triangles = Read.TriangleCount();
			Size = Read.GetBounds(true).Diagonal();
		});
		TestTrue(TEXT("the voxel union of a box has triangles"), Triangles > 0);
		TestTrue(FString::Printf(TEXT("the voxel union of a 100 cm box is about 100 cm on each side (got %s)"), *Size.ToString()),
			FMath::IsNearlyEqual(Size.X, 100.0, 20.0) && FMath::IsNearlyEqual(Size.Y, 100.0, 20.0) && FMath::IsNearlyEqual(Size.Z, 100.0, 20.0));
	}

	// 4. FillUVData on one triangle (0,0,0), (100,0,0), (0,100,0) with three UV elements and three color elements.
	{
		UDynamicMesh* Mesh = GeometryExtraInputs_Mesh(1, 0.0f);
		Mesh->EditMesh([](FDynamicMesh3& Edit)
		{
			Edit.Attributes()->EnablePrimaryColors();
			FDynamicMeshColorOverlay* Colors = Edit.Attributes()->PrimaryColors();
			FIndex3i Elements;
			for (int32 k = 0; k < 3; ++k) Elements[k] = Colors->AppendElement(FVector4f(1, 1, 1, 1));
			Colors->SetTriangle(0, Elements);
		});
		UGeometryGeneral::FillUVData(Mesh, 3);
		const FVector2f ExpectedUVs[3] = { FVector2f(0, 0), FVector2f(2.0f / 3.0f, 0), FVector2f(0, 2.0f / 3.0f) };
		const FVector4f ExpectedColors[3] = { FVector4f(0, 0, 0, 0), FVector4f(100, 0, 0, 0), FVector4f(0, 100, 0, 0) };
		int32 Layers = 0;
		int32 WrongUVs = 0;
		int32 WrongColors = 0;
		Mesh->ProcessMesh([&](const FDynamicMesh3& Read)
		{
			Layers = Read.Attributes()->NumUVLayers();
			if (Layers < 3) return;
			const FDynamicMeshUVOverlay* UVs = Read.Attributes()->GetUVLayer(2);
			const FDynamicMeshColorOverlay* Colors = Read.Attributes()->PrimaryColors();
			const FIndex3i UVElements = UVs->GetTriangle(0);
			for (int32 k = 0; k < 3; ++k)
			{
				if (!UVs->GetElement(UVElements[k]).Equals(ExpectedUVs[k], 1e-5f)) ++WrongUVs;
				if (!Colors->GetElement(UVElements[k]).Equals(ExpectedColors[k], 1e-3f)) ++WrongColors;
			}
		});
		if (TestEqual(TEXT("FillUVData sets the requested number of UV layers"), Layers, 3))
		{
			TestEqual(TEXT("FillUVData writes |0.02 * xy| / 3 into UV layer 2"), WrongUVs, 0);
			TestEqual(TEXT("FillUVData writes the corner positions into the color elements"), WrongColors, 0);
		}
	}
	return true;
}

#endif
