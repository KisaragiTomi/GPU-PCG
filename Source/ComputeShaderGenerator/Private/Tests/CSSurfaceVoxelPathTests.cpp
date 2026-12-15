#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSGpuMemoryBudget.h"
#include "CSGpuMeshComponent.h"      // BuildGpuMeshDescription
#include "CSGpuMeshTypes.h"
#include "CSMesh.h"                  // CSMeshReadback::ReadGraphSync
#include "CSStaticMeshAssetSink.h"   // CSStaticMeshAsset::MaterialSlotName
#include "CSSurfaceVoxelPasses.h"
#include "ComputeShaderMeshGenerator.h"

#include "AssetCompilingManager.h"
#include "Components/BoxComponent.h"
#include "Components/StaticMeshComponent.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "Engine/Blueprint.h"
#include "Engine/MemberReference.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "HAL/PlatformTime.h"
#include "Landscape.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "MeshDescription.h"
#include "Misc/Crc.h"
#include "RenderGraphBuilder.h"
#include "RenderingThread.h"
#include "StaticMeshResources.h"
#include "Tests/AutomationEditorCommon.h"
#include "TextureResource.h"
#include "UObject/Package.h"

// Surface voxels reach callers two ways: the generator's own entry points (PrepareBoxSceneSurfaceVoxelsGPU,
// GetBoxSceneFilteredSurfaceVoxels, ReadbackBoxSceneSurfaceVoxelsSync), which keep their result on the actor,
// and the recorded passes (PrepareSurfaceVoxelPassInputs + AddCSSurfaceVoxelPasses), which vine generation
// records into its own graph. Both batch the scene at 500k triangles. These tests hold the two to the same
// voxels on a scene that needs several batches, and on a scene that has nothing but landscape.

namespace
{
	constexpr float CSSVTest_VoxelSize = 25.0f;

	/**
	 * A square grid in the XY plane, QuadsPerSide quads along each side and SideCm long, with a sine relief
	 * of AmplitudeCm: its voxels get varied normals and the steep parts fill more than one layer.
	 */
	UStaticMesh* CSSVTest_MakeReliefGrid(int32 QuadsPerSide, float SideCm, float AmplitudeCm)
	{
		FCSGpuMeshCPUData Data;
		Data.SourceSpace = FCSGpuMeshCPUData::ESpace::ComponentLocal;
		Data.AttrLayout = FCSGpuMeshCPUData::EAttrLayout::PerVertex;

		const int32 Side = QuadsPerSide + 1;
		const float Step = SideCm / float(QuadsPerSide);
		const float Wave = 2.0f * UE_PI / (SideCm * 0.25f);
		Data.Positions.Reserve(Side * Side);
		Data.Normals.Reserve(Side * Side);
		Data.Tangents.Reserve(Side * Side);
		Data.TexCoords().Reserve(Side * Side);
		for (int32 Y = 0; Y < Side; ++Y)
		{
			for (int32 X = 0; X < Side; ++X)
			{
				const float PX = -0.5f * SideCm + Step * float(X);
				const float PY = -0.5f * SideCm + Step * float(Y);
				const float SinX = FMath::Sin(PX * Wave);
				const float CosX = FMath::Cos(PX * Wave);
				const float SinY = FMath::Sin(PY * Wave);
				const float CosY = FMath::Cos(PY * Wave);
				const float DzDx = AmplitudeCm * Wave * CosX * CosY;
				const float DzDy = -AmplitudeCm * Wave * SinX * SinY;
				Data.Positions.Add(FVector3f(PX, PY, AmplitudeCm * SinX * CosY));
				Data.Normals.Add(FVector3f(-DzDx, -DzDy, 1.0f).GetSafeNormal());
				Data.Tangents.Add(FVector3f(1.0f, 0.0f, DzDx).GetSafeNormal());
				Data.TexCoords().Add(FVector2f(float(X), float(Y)) / float(QuadsPerSide));
			}
		}

		Data.Indices.Reserve(QuadsPerSide * QuadsPerSide * 6);
		for (int32 Y = 0; Y < QuadsPerSide; ++Y)
		{
			for (int32 X = 0; X < QuadsPerSide; ++X)
			{
				const uint32 A = uint32(Y * Side + X);
				const uint32 B = A + 1u;
				const uint32 D = A + uint32(Side);
				const uint32 C = D + 1u;
				// Engine winding: (P2 - P0) x (P1 - P0) points along +Z.
				Data.Indices.Append({ A, C, B, A, D, C });
			}
		}

		FMeshDescription Description;
		if (!UCSGpuMeshComponent::BuildGpuMeshDescription(Data, FTransform::Identity, false, Description)) return nullptr;

		UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(),
			MakeUniqueObjectName(GetTransientPackage(), UStaticMesh::StaticClass(), TEXT("SM_CSSVTestReliefGrid")), RF_Transient);
		Mesh->bAllowCPUAccess = true;
		const FName SlotName = CSStaticMeshAsset::MaterialSlotName(0);
		Mesh->GetStaticMaterials().Add(FStaticMaterial(UMaterial::GetDefaultMaterial(MD_Surface), SlotName, SlotName));

		// The box-scene extraction skips an LOD whose BuffersSize is 0, and only serialization (the
		// derived-data build) assigns it, so a fast-built mesh would never be collected. Build it the way an
		// imported asset is built, minus the steps this test has no use for: the grid carries its own normals
		// and tangents, and lightmap UVs and distance fields only cost time.
		Mesh->SetNumSourceModels(1);
		FMeshBuildSettings& BuildSettings = Mesh->GetSourceModel(0).BuildSettings;
		BuildSettings.bRecomputeNormals = false;
		BuildSettings.bRecomputeTangents = false;
		BuildSettings.bGenerateLightmapUVs = false;
		BuildSettings.DistanceFieldResolutionScale = 0.0f;

		UStaticMesh::FBuildMeshDescriptionsParams Params;
		Params.bFastBuild = false;
		Params.bCommitMeshDescription = true;
		Params.bMarkPackageDirty = false;
		Params.bUseHashAsGuid = true;
		Params.bBuildSimpleCollision = false;
		Params.bAllowCpuAccess = true;
		if (!Mesh->BuildFromMeshDescriptions(TArray<const FMeshDescription*>{ &Description }, Params)) return nullptr;
		FAssetCompilingManager::Get().FinishAllCompilation();
		return Mesh;
	}

	int64 CSSVTest_TriangleCount(const UStaticMesh* Mesh)
	{
		const FStaticMeshRenderData* RenderData = Mesh ? Mesh->GetRenderData() : nullptr;
		return RenderData && RenderData->LODResources.Num() > 0 ? int64(RenderData->LODResources[0].GetNumTriangles()) : 0;
	}

	void CSSVTest_PlaceMesh(UWorld* World, UStaticMesh* Mesh, const FVector& Location)
	{
		AStaticMeshActor* Actor = World->SpawnActor<AStaticMeshActor>(Location, FRotator::ZeroRotator);
		if (Actor) Actor->GetStaticMeshComponent()->SetStaticMesh(Mesh);
	}

	AComputeShaderMeshGenerator* CSSVTest_SpawnGenerator(UWorld* World, const FVector& Center, const FVector& Extent, int32 MaxVoxels)
	{
		AComputeShaderMeshGenerator* Generator = World->SpawnActor<AComputeShaderMeshGenerator>(Center, FRotator::ZeroRotator);
		if (!Generator) return nullptr;
		Generator->GeneratorBounds->SetBoxExtent(Extent);
		Generator->MaxVoxels = MaxVoxels;
		return Generator;
	}

	/** A one-component landscape, 63 quads square at 100 cm per quad, with a relief of about +-6 m. */
	ALandscape* CSSVTest_MakeLandscape(UWorld* World, const FVector& Location, float ReliefPhase)
	{
		constexpr int32 QuadsPerSection = 63;
		constexpr int32 SectionsPerComponent = 1;
		constexpr int32 Size = QuadsPerSection * SectionsPerComponent + 1;

		ALandscape* Landscape = World->SpawnActor<ALandscape>(Location, FRotator::ZeroRotator);
		if (!Landscape) return nullptr;
		Landscape->SetActorRelativeScale3D(FVector(100.0));

		TArray<uint16> Heights;
		Heights.SetNumUninitialized(Size * Size);
		for (int32 Y = 0; Y < Size; ++Y) for (int32 X = 0; X < Size; ++X) Heights[Y * Size + X] = uint16(32768 + FMath::RoundToInt(800.0f * FMath::Sin(float(X) * 0.19f + ReliefPhase) * FMath::Cos(float(Y) * 0.13f)));

		TMap<FGuid, TArray<uint16>> HeightDataPerLayers;
		HeightDataPerLayers.Add(FGuid(), MoveTemp(Heights));
		TMap<FGuid, TArray<FLandscapeImportLayerInfo>> MaterialLayerDataPerLayers;
		MaterialLayerDataPerLayers.Add(FGuid(), TArray<FLandscapeImportLayerInfo>());
		Landscape->Import(FGuid::NewGuid(), 0, 0, Size - 1, Size - 1, SectionsPerComponent, QuadsPerSection, HeightDataPerLayers, TEXT(""),
			MaterialLayerDataPerLayers, ELandscapeImportAlphamapType::Additive, TArrayView<const FLandscapeLayer>());
		return Landscape;
	}

	/** Raw voxel buffers as either path leaves them, before the CPU-side sanitising. */
	struct FCSSVTestRead
	{
		TArray<FVector4f> Positions;
		TArray<FVector4f> Normals;
		TArray<FVector4f> Targets;
		TArray<FIntVector4> Cells;
		uint32 Counter[2] = { 0u, 0u };

		explicit FCSSVTestRead(uint32 Capacity)
		{
			Positions.SetNumZeroed(Capacity);
			Normals.SetNumZeroed(Capacity);
			Targets.SetNumZeroed(Capacity);
			Cells.SetNumZeroed(Capacity);
		}

		void AddReads(TArray<CSMeshReadback::FGraphRead>& Reads, FRDGBufferRef InPositions, FRDGBufferRef InNormals,
			FRDGBufferRef InTargets, FRDGBufferRef InCells, FRDGBufferRef InCounter)
		{
			const uint32 Bytes = uint32(Positions.Num() * sizeof(FVector4f));
			Reads.Add({ InPositions, Bytes, Positions.GetData() });
			Reads.Add({ InNormals, Bytes, Normals.GetData() });
			Reads.Add({ InTargets, Bytes, Targets.GetData() });
			Reads.Add({ InCells, uint32(Cells.Num() * sizeof(FIntVector4)), Cells.GetData() });
			Reads.Add({ InCounter, uint32(sizeof(Counter)), Counter });
		}
	};

	/** The distinct cells in cell order; OutRepeats counts the voxels whose cell is already listed. */
	TArray<FIntVector> CSSVTest_DistinctCells(TArray<FIntVector> Cells, int32& OutRepeats)
	{
		Cells.Sort([](const FIntVector& A, const FIntVector& B)
		{
			if (A.X != B.X) return A.X < B.X;
			if (A.Y != B.Y) return A.Y < B.Y;
			return A.Z < B.Z;
		});
		TArray<FIntVector> Distinct;
		Distinct.Reserve(Cells.Num());
		for (const FIntVector& Cell : Cells) if (Distinct.IsEmpty() || Distinct.Last() != Cell) Distinct.Add(Cell);
		OutRepeats = Cells.Num() - Distinct.Num();
		return Distinct;
	}

	TArray<FIntVector> CSSVTest_DistinctCells(const FCSSVTestRead& Read, int32& OutRepeats)
	{
		const int32 Count = FMath::Min(int32(Read.Counter[0]), Read.Cells.Num());
		TArray<FIntVector> Cells;
		Cells.Reserve(Count);
		for (int32 Index = 0; Index < Count; ++Index) Cells.Add(FIntVector(Read.Cells[Index].X, Read.Cells[Index].Y, Read.Cells[Index].Z));
		return CSSVTest_DistinctCells(MoveTemp(Cells), OutRepeats);
	}

	/** The key AppendSurfaceVoxel files a cell under: HashCell in StaticMeshPointSampler.usf. */
	uint32 CSSVTest_CellKey(const FIntVector& Cell)
	{
		uint32 Value = (uint32(Cell.X) * 73856093u) ^ (uint32(Cell.Y) * 19349663u) ^ (uint32(Cell.Z) * 83492791u);
		Value ^= Value >> 16;
		Value *= 0x7feb352du;
		Value ^= Value >> 15;
		Value *= 0x846ca68bu;
		Value ^= Value >> 16;
		return Value;
	}

	/**
	 * Whether two runs leave the same distinct cells, leaving out the cells whose key another cell of either run
	 * shares; OutSetAside counts those. AppendSurfaceVoxel drops a contribution that finds its key on a slot whose
	 * voxel index is not published yet, before it can tell whose cell the slot holds, so a cell that shares its
	 * key loses whatever arrives while the other cell is being inserted, and now and then all of it. The XOR in
	 * HashCell gives (x, y, z) and (-x, -y, z) one key when x and y end in as many zero bits; such pairs turn up
	 * next to the box's min corner, where triangles that cross the box leave cells with negative coordinates.
	 */
	bool CSSVTest_SameCellsApartFromSharedKeys(const TArray<FIntVector>& A, const TArray<FIntVector>& B, int32& OutSetAside)
	{
		TMap<uint32, TSet<FIntVector>> CellsByKey;
		for (const FIntVector& Cell : A) CellsByKey.FindOrAdd(CSSVTest_CellKey(Cell)).Add(Cell);
		for (const FIntVector& Cell : B) CellsByKey.FindOrAdd(CSSVTest_CellKey(Cell)).Add(Cell);
		TSet<FIntVector> Shared;
		for (const TPair<uint32, TSet<FIntVector>>& Pair : CellsByKey) if (Pair.Value.Num() > 1) Shared.Append(Pair.Value);
		OutSetAside = Shared.Num();
		const auto Kept = [&Shared](const FIntVector& Cell) { return !Shared.Contains(Cell); };
		return A.FilterByPredicate(Kept) == B.FilterByPredicate(Kept);
	}

	/** Runs the recorded passes in a graph of the test's own and reads back what they leave. */
	bool CSSVTest_ReadRecordedPasses(const FCSSurfaceVoxelPassInputs& Inputs, FCSSVTestRead& Out)
	{
		return CSMeshReadback::ReadGraphSync(TEXT("CSSVTest.RecordedPasses"),
			[&Inputs, &Out](FRDGBuilder& GraphBuilder, TArray<CSMeshReadback::FGraphRead>& Reads)
			{
				FCSSurfaceVoxelPassOutputs Voxels;
				if (!AddCSSurfaceVoxelPasses(GraphBuilder, Inputs, Voxels)) return;
				Out.AddReads(Reads, Voxels.Positions, Voxels.Normals, Voxels.TargetPositions, Voxels.Cells, Voxels.Counter);
			});
	}

	/** Reads back the voxel buffers the generator keeps after PrepareBoxSceneSurfaceVoxelsGPU. */
	bool CSSVTest_ReadRetained(const FCSSurfaceVoxelGPUBuffers& Retained, FCSSVTestRead& Out)
	{
		if (!Retained.IsValid()) return false;
		return CSMeshReadback::ReadGraphSync(TEXT("CSSVTest.Retained"),
			[&Retained, &Out](FRDGBuilder& GraphBuilder, TArray<CSMeshReadback::FGraphRead>& Reads)
			{
				Out.AddReads(Reads,
					GraphBuilder.RegisterExternalBuffer(Retained.Positions),
					GraphBuilder.RegisterExternalBuffer(Retained.Normals),
					GraphBuilder.RegisterExternalBuffer(Retained.TargetPositions),
					GraphBuilder.RegisterExternalBuffer(Retained.Cells),
					GraphBuilder.RegisterExternalBuffer(Retained.Counter));
			});
	}

	UTextureRenderTarget2D* CSSVTest_MakeFloatRT(ETextureRenderTargetFormat Format, int32 Size)
	{
		UTextureRenderTarget2D* RT = NewObject<UTextureRenderTarget2D>(GetTransientPackage());
		RT->RenderTargetFormat = Format;
		RT->bCanCreateUAV = true;
		RT->ClearColor = FLinearColor::Black;
		RT->InitAutoFormat(Size, Size);
		RT->UpdateResourceImmediate(true);
		return RT;
	}

	/** Hash of a render target's texels; OutCount counts the texels Counts accepts. */
	uint32 CSSVTest_ReadRTDigest(UTextureRenderTarget2D* RT, TFunctionRef<bool(const FLinearColor&)> Counts, int32& OutCount)
	{
		OutCount = 0;
		TArray<FLinearColor> Texels;
		FTextureRenderTargetResource* Resource = RT ? RT->GameThread_GetRenderTargetResource() : nullptr;
		if (!Resource || !Resource->ReadLinearColorPixels(Texels)) return 0;
		for (const FLinearColor& Texel : Texels) if (Counts(Texel)) ++OutCount;
		return FCrc::MemCrc32(Texels.GetData(), int32(Texels.Num() * sizeof(FLinearColor)));
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSSurfaceVoxelBatchedPathsTest,
	"PCGPlugins.ComputeShaderGenerator.SurfaceVoxels.BatchedPathsMatch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

// Three relief grids of about 260k triangles each: more than one 500k batch whichever way the requests
// are packed, with and without a blur pass (an odd blur count leaves the result in the blur buffers).
// Threads that meet on a cell race in AppendSurfaceVoxel (StaticMeshPointSampler.usf), so the voxel count,
// the drop counter (Counter[1]) and the accumulated normals change from run to run; the set of cells does
// not, apart from cells that share their key with another cell (CSSVTest_SameCellsApartFromSharedKeys).
// The generator's retained buffers and its CPU readback must cover the cells the recorded passes cover.
// The counts and a digest of the cells go to the log.
bool FCSSurfaceVoxelBatchedPathsTest::RunTest(const FString& Parameters)
{
	if (GMaxRHIFeatureLevel < ERHIFeatureLevel::SM5) return true;

	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("Editor test world"), World)) return false;

	UStaticMesh* Grid = CSSVTest_MakeReliefGrid(361, 2000.0f, 120.0f);
	if (!TestNotNull(TEXT("Relief grid mesh"), Grid)) return false;
	const int64 GridTriangles = CSSVTest_TriangleCount(Grid);
	TestTrue(TEXT("The scene needs more than one 500k-triangle batch"), GridTriangles * 3 > 500000 && GridTriangles < 500000);
	for (int32 Index = -1; Index <= 1; ++Index) CSSVTest_PlaceMesh(World, Grid, FVector(2200.0 * Index, 0.0, 0.0));

	AComputeShaderMeshGenerator* Generator = CSSVTest_SpawnGenerator(World, FVector::ZeroVector, FVector(3400.0, 1200.0, 400.0), 1 << 18);
	if (!TestNotNull(TEXT("Compute shader mesh generator"), Generator)) return false;
	World->UpdateWorldComponents(true, false);
	FlushRenderingCommands();

	for (int32 BlurIterations = 0; BlurIterations <= 1; ++BlurIterations)
	{
		Generator->SurfaceVoxelBlurIterations = BlurIterations;
		const FString Label = FString::Printf(TEXT("blur %d"), BlurIterations);

		FCSSurfaceVoxelPassInputs Inputs;
		if (!TestTrue(*(Label + TEXT(": recorded-pass inputs prepared")), Generator->PrepareSurfaceVoxelPassInputs(CSSVTest_VoxelSize, 0.0f, Inputs))) return false;
		const uint32 Capacity = Inputs.GetVoxelCapacity();

		FCSSVTestRead Recorded(Capacity);
		if (!TestTrue(*(Label + TEXT(": recorded passes read back")), CSSVTest_ReadRecordedPasses(Inputs, Recorded))) return false;

		FCSSVTestRead Retained(Capacity);
		if (!TestTrue(*(Label + TEXT(": generator voxel buffers prepared")), Generator->PrepareBoxSceneSurfaceVoxelsGPU(CSSVTest_VoxelSize))) return false;
		if (!TestEqual(*(Label + TEXT(": both paths size the voxel buffers alike")), uint32(Generator->LastSurfaceVoxelGPUBuffers.VoxelCapacity), Capacity)) return false;
		if (!TestTrue(*(Label + TEXT(": generator voxel buffers read back")), CSSVTest_ReadRetained(Generator->LastSurfaceVoxelGPUBuffers, Retained))) return false;

		TestTrue(*(Label + TEXT(": the scene voxelises")), Recorded.Counter[0] > 1000u);
		TestTrue(*(Label + TEXT(": the voxels fit the buffers")), Recorded.Counter[0] < Capacity && Retained.Counter[0] < Capacity);

		int32 RecordedRepeats = 0;
		int32 RetainedRepeats = 0;
		int32 CpuRepeats = 0;
		const TArray<FIntVector> RecordedCells = CSSVTest_DistinctCells(Recorded, RecordedRepeats);
		const TArray<FIntVector> RetainedCells = CSSVTest_DistinctCells(Retained, RetainedRepeats);
		int32 RetainedSetAside = 0;
		TestTrue(*(Label + TEXT(": the generator's GPU buffers cover the same cells")), CSSVTest_SameCellsApartFromSharedKeys(RetainedCells, RecordedCells, RetainedSetAside));

		const FCSSurfaceVoxelData Cpu = Generator->ReadbackBoxSceneSurfaceVoxelsSync(CSSVTest_VoxelSize);
		const TArray<FIntVector> CpuCells = CSSVTest_DistinctCells(Cpu.Cells, CpuRepeats);
		int32 CpuSetAside = 0;
		TestTrue(*(Label + TEXT(": the CPU readback covers the same cells")), CSSVTest_SameCellsApartFromSharedKeys(CpuCells, RecordedCells, CpuSetAside));

		const uint32 CellDigest = FCrc::MemCrc32(RecordedCells.GetData(), int32(RecordedCells.Num() * sizeof(FIntVector)));
		UE_LOG(LogTemp, Display, TEXT("[CSSVPathDigest] Blur=%d Cells=%d/%d/%d SharedKeyCells=%d/%d CellDigest=%08X Voxels/Repeats/Dropped Recorded=%u/%d/%u Retained=%u/%d/%u Cpu=%d/%d"),
			BlurIterations, RecordedCells.Num(), RetainedCells.Num(), CpuCells.Num(), RetainedSetAside, CpuSetAside, CellDigest,
			Recorded.Counter[0], RecordedRepeats, Recorded.Counter[1], Retained.Counter[0], RetainedRepeats, Retained.Counter[1], Cpu.VoxelCount, CpuRepeats);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSSurfaceVoxelLandscapeOnlyTest,
	"PCGPlugins.ComputeShaderGenerator.SurfaceVoxels.LandscapeOnly",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

// A box with landscape and no static mesh. The landscape triangles ride along with the first batch, so
// a scene without static meshes still needs one batch to carry them; every entry point must voxelise it.
// The landscape runs past the box on every side, which leaves cells with negative coordinates next to the
// box's min corner; they share keys with cells nearby (CSSVTest_SameCellsApartFromSharedKeys).
bool FCSSurfaceVoxelLandscapeOnlyTest::RunTest(const FString& Parameters)
{
	if (GMaxRHIFeatureLevel < ERHIFeatureLevel::SM5) return true;

	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("Editor test world"), World)) return false;
	if (!TestNotNull(TEXT("Landscape"), CSSVTest_MakeLandscape(World, FVector::ZeroVector, 0.0f))) return false;

	AComputeShaderMeshGenerator* Generator = CSSVTest_SpawnGenerator(World, FVector(3150.0, 3150.0, 0.0), FVector(1500.0, 1500.0, 1500.0), 1 << 16);
	if (!TestNotNull(TEXT("Compute shader mesh generator"), Generator)) return false;
	World->UpdateWorldComponents(true, false);
	FAssetCompilingManager::Get().FinishAllCompilation();
	FlushRenderingCommands();

	constexpr float VoxelSize = 50.0f;
	FCSSurfaceVoxelPassInputs Inputs;
	if (!TestTrue(TEXT("Landscape alone gives recorded-pass inputs"), Generator->PrepareSurfaceVoxelPassInputs(VoxelSize, 0.0f, Inputs))) return false;
	FCSSVTestRead Recorded(Inputs.GetVoxelCapacity());
	if (!TestTrue(TEXT("Recorded passes read back"), CSSVTest_ReadRecordedPasses(Inputs, Recorded))) return false;
	TestTrue(TEXT("The recorded passes voxelise the landscape"), Recorded.Counter[0] > 100u);

	const FCSSurfaceVoxelData Cpu = Generator->ReadbackBoxSceneSurfaceVoxelsSync(VoxelSize);
	int32 RecordedRepeats = 0;
	int32 CpuRepeats = 0;
	const TArray<FIntVector> RecordedCells = CSSVTest_DistinctCells(Recorded, RecordedRepeats);
	const TArray<FIntVector> CpuCells = CSSVTest_DistinctCells(Cpu.Cells, CpuRepeats);
	int32 SetAside = 0;
	TestTrue(TEXT("The generator's readback covers the landscape's cells as well"), CSSVTest_SameCellsApartFromSharedKeys(CpuCells, RecordedCells, SetAside));
	TestTrue(TEXT("The generator keeps GPU voxel buffers for the landscape"), Generator->LastSurfaceVoxelGPUBuffers.IsValid());
	UE_LOG(LogTemp, Display, TEXT("[CSSVLandscapeOnly] Cells=%d/%d SharedKeyCells=%d Voxels/Repeats Recorded=%u/%d Readback=%d/%d"),
		RecordedCells.Num(), CpuCells.Num(), SetAside, Recorded.Counter[0], RecordedRepeats, Cpu.VoxelCount, CpuRepeats);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSLandscapeCaptureOutputsTest,
	"PCGPlugins.ComputeShaderGenerator.LandscapeCapture.Outputs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

// Two overlapping landscapes through both modes of CaptureLandscapeHeightmap (depth with a min merge, and
// world height with a max merge), and one landscape through RenderLandscapeToNormalHeightRT. Each output
// has to carry landscape texels; the digests in the log let runs before and after a change be compared.
bool FCSLandscapeCaptureOutputsTest::RunTest(const FString& Parameters)
{
	if (GMaxRHIFeatureLevel < ERHIFeatureLevel::SM5) return true;

	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("Editor test world"), World)) return false;
	ALandscape* First = CSSVTest_MakeLandscape(World, FVector::ZeroVector, 0.0f);
	ALandscape* Second = CSSVTest_MakeLandscape(World, FVector(3000.0, 1500.0, 150.0), 1.3f);
	if (!TestNotNull(TEXT("First landscape"), First) || !TestNotNull(TEXT("Second landscape"), Second)) return false;

	AComputeShaderMeshGenerator* Generator = CSSVTest_SpawnGenerator(World, FVector(4500.0, 3900.0, 0.0), FVector(5000.0, 5000.0, 3000.0), 1 << 16);
	if (!TestNotNull(TEXT("Compute shader mesh generator"), Generator)) return false;
	World->UpdateWorldComponents(true, false);
	// RenderHeightmap writes nothing while the heightmap textures are still compiling.
	FAssetCompilingManager::Get().FinishAllCompilation();
	FlushRenderingCommands();

	constexpr int32 Size = 128;
	UTextureRenderTarget2D* DepthRT = CSSVTest_MakeFloatRT(RTF_R32f, Size);
	TestTrue(TEXT("Depth capture"), Generator->CaptureLandscapeHeightmap(DepthRT, false));
	int32 DepthHits = 0;
	const uint32 DepthDigest = CSSVTest_ReadRTDigest(DepthRT, [](const FLinearColor& Texel) { return Texel.R < 1.0e9f; }, DepthHits);
	TestTrue(TEXT("The depth capture holds landscape texels"), DepthHits > Size * Size / 4);

	UTextureRenderTarget2D* HeightRT = CSSVTest_MakeFloatRT(RTF_RGBA32f, Size);
	TestTrue(TEXT("World-height capture"), Generator->CaptureLandscapeHeightmap(HeightRT, true));
	int32 HeightHits = 0;
	const uint32 HeightDigest = CSSVTest_ReadRTDigest(HeightRT, [](const FLinearColor& Texel) { return Texel.A > -1.0e9f; }, HeightHits);
	TestTrue(TEXT("The world-height capture holds landscape texels"), HeightHits > Size * Size / 4);

	UTextureRenderTarget2D* SingleRT = CSSVTest_MakeFloatRT(RTF_RGBA32f, Size);
	TestTrue(TEXT("Single-landscape capture"), Generator->RenderLandscapeToNormalHeightRT(First, FVector(3150.0, 3150.0, 0.0), FVector(3150.0, 3150.0, 0.0), SingleRT));
	int32 SingleRelief = 0;
	const uint32 SingleDigest = CSSVTest_ReadRTDigest(SingleRT, [](const FLinearColor& Texel) { return FMath::Abs(Texel.A) > 1.0f; }, SingleRelief);
	TestTrue(TEXT("The single-landscape capture holds relief"), SingleRelief > Size * Size / 4);

	UE_LOG(LogTemp, Display, TEXT("[CSLandscapeCaptureDigest] Depth=%08X/%d WorldHeight=%08X/%d Single=%08X/%d"),
		DepthDigest, DepthHits, HeightDigest, HeightHits, SingleDigest, SingleRelief);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSVineSourceDebugCallTest,
	"PCGPlugins.ComputeShaderGenerator.Redirects.VineSourceDebugCall",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

// BP_VineSource is kept as saved (no resave) and still calls the generator's debug-triangle draw by an
// older name. Every such call node has to resolve to a live function, through a CoreRedirect when the
// node carries the older name.
bool FCSVineSourceDebugCallTest::RunTest(const FString& Parameters)
{
	UBlueprint* Blueprint = LoadObject<UBlueprint>(nullptr, TEXT("/PCGPlugins/SpaceColonization/BP_VineSource.BP_VineSource"));
	if (!Blueprint)
	{
		AddInfo(TEXT("BP_VineSource is not in the project; nothing to check"));
		return true;
	}

	static const FName MemberReferenceStruct(TEXT("MemberReference"));
	static const FName OlderName(TEXT("SpawnDebugSurfaceTrianglesDynamicMeshActor"));
	static const FName CurrentName(TEXT("DrawDebugBoxSceneSurfaceTrianglesGPU"));
	int32 Calls = 0;
	int32 Resolved = 0;
	TArray<UEdGraph*> Graphs;
	Blueprint->GetAllGraphs(Graphs);
	for (const UEdGraph* Graph : Graphs)
	{
		if (!Graph) continue;
		for (const UEdGraphNode* Node : Graph->Nodes)
		{
			if (!Node) continue;
			const FStructProperty* RefProperty = FindFProperty<FStructProperty>(Node->GetClass(), TEXT("FunctionReference"));
			if (!RefProperty || !RefProperty->Struct || RefProperty->Struct->GetFName() != MemberReferenceStruct) continue;
			const FMemberReference* Ref = RefProperty->ContainerPtrToValuePtr<FMemberReference>(Node);
			if (Ref->GetMemberName() != OlderName && Ref->GetMemberName() != CurrentName) continue;
			++Calls;
			if (Ref->ResolveMember<UFunction>(Blueprint->SkeletonGeneratedClass)) ++Resolved;
		}
	}
	UE_LOG(LogTemp, Display, TEXT("[CSVineSourceDebugCall] Calls=%d Resolved=%d"), Calls, Resolved);
	TestTrue(TEXT("BP_VineSource calls the debug-triangle draw"), Calls > 0);
	TestEqual(TEXT("Every such call resolves to a live function"), Resolved, Calls);
	return true;
}

// ---------------------------------------------------------------------------------------------------------
// On-demand benchmarks (not under PCGPlugins.ComputeShaderGenerator, so the module's test sweep skips them).
// Ten relief grids of 500k triangles each make ten batches. Each run logs the change in the process's local
// video memory use across the first run (new pooled buffers and transient heap growth both count) and the
// wall time of three warm runs, CPU readback of the full voxel capacity included.
// ---------------------------------------------------------------------------------------------------------
namespace
{
	constexpr int32 CSSVBench_GridCount = 10;

	AComputeShaderMeshGenerator* CSSVBench_MakeScene(FAutomationTestBase& Test, int64& OutTriangles)
	{
		OutTriangles = 0;
		UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
		if (!Test.TestNotNull(TEXT("Editor test world"), World)) return nullptr;
		UStaticMesh* Grid = CSSVTest_MakeReliefGrid(500, 2000.0f, 120.0f);
		if (!Test.TestNotNull(TEXT("Relief grid mesh"), Grid)) return nullptr;
		for (int32 Index = 0; Index < CSSVBench_GridCount; ++Index) CSSVTest_PlaceMesh(World, Grid, FVector(2200.0 * (Index % 5 - 2), 2200.0 * (Index / 5) - 1100.0, 0.0));
		OutTriangles = CSSVTest_TriangleCount(Grid) * CSSVBench_GridCount;

		AComputeShaderMeshGenerator* Generator = CSSVTest_SpawnGenerator(World, FVector::ZeroVector, FVector(5600.0, 2300.0, 400.0), 2000000);
		if (!Test.TestNotNull(TEXT("Compute shader mesh generator"), Generator)) return nullptr;
		World->UpdateWorldComponents(true, false);
		FAssetCompilingManager::Get().FinishAllCompilation();
		FlushRenderingCommands();
		return Generator;
	}

	double CSSVBench_UsedVideoMemoryMB()
	{
		const CSGpuMemoryBudget::FMemorySnapshot Snapshot = CSGpuMemoryBudget::QueryMemorySnapshot();
		return Snapshot.bAvailableIsMeasured ? double(Snapshot.TotalVideoMemory - Snapshot.AvailableVideoMemory) / (1024.0 * 1024.0) : -1.0;
	}

	void CSSVBench_Measure(const TCHAR* PathName, int64 Triangles, TFunctionRef<uint32()> RunOnce)
	{
		FlushRenderingCommands();
		const double UsedBefore = CSSVBench_UsedVideoMemoryMB();
		double Start = FPlatformTime::Seconds();
		const uint32 Voxels = RunOnce();
		const double FirstMs = (FPlatformTime::Seconds() - Start) * 1000.0;
		const double UsedAfter = CSSVBench_UsedVideoMemoryMB();

		double WarmMin = TNumericLimits<double>::Max();
		double WarmSum = 0.0;
		for (int32 Run = 0; Run < 3; ++Run)
		{
			Start = FPlatformTime::Seconds();
			RunOnce();
			const double Ms = (FPlatformTime::Seconds() - Start) * 1000.0;
			WarmMin = FMath::Min(WarmMin, Ms);
			WarmSum += Ms;
		}
		UE_LOG(LogTemp, Display, TEXT("[CSSVBench] Path=%s Grids=%d Triangles=%lld Voxels=%u UsedBeforeMB=%.1f UsedAfterFirstMB=%.1f FirstRunDeltaMB=%.1f FirstMs=%.1f WarmMinMs=%.1f WarmAvgMs=%.1f"),
			PathName, CSSVBench_GridCount, Triangles, Voxels, UsedBefore, UsedAfter, UsedAfter - UsedBefore, FirstMs, WarmMin, WarmSum / 3.0);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSSurfaceVoxelBenchGeneratorReadback,
	"PCGPlugins.Bench.SurfaceVoxels.GeneratorReadback",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSSurfaceVoxelBenchGeneratorReadback::RunTest(const FString& Parameters)
{
	if (GMaxRHIFeatureLevel < ERHIFeatureLevel::SM5) return true;
	int64 Triangles = 0;
	AComputeShaderMeshGenerator* Generator = CSSVBench_MakeScene(*this, Triangles);
	if (!Generator) return false;
	CSSVBench_Measure(TEXT("GeneratorReadback"), Triangles, [Generator]()
	{
		TArray<FVector> Positions;
		TArray<FVector> Normals;
		Generator->GetBoxSceneFilteredSurfaceVoxels(CSSVTest_VoxelSize, 0.0f, Positions, Normals);
		return uint32(Positions.Num());
	});
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCSSurfaceVoxelBenchRecordedPasses,
	"PCGPlugins.Bench.SurfaceVoxels.RecordedPasses",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSSurfaceVoxelBenchRecordedPasses::RunTest(const FString& Parameters)
{
	if (GMaxRHIFeatureLevel < ERHIFeatureLevel::SM5) return true;
	int64 Triangles = 0;
	AComputeShaderMeshGenerator* Generator = CSSVBench_MakeScene(*this, Triangles);
	if (!Generator) return false;
	CSSVBench_Measure(TEXT("RecordedPasses"), Triangles, [Generator]()
	{
		FCSSurfaceVoxelPassInputs Inputs;
		if (!Generator->PrepareSurfaceVoxelPassInputs(CSSVTest_VoxelSize, 0.0f, Inputs)) return 0u;
		FCSSVTestRead Read(Inputs.GetVoxelCapacity());
		if (!CSSVTest_ReadRecordedPasses(Inputs, Read)) return 0u;
		return Read.Counter[0];
	});
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
