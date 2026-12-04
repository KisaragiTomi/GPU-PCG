// Policy input assembly on RDG (Shaders/Private/PlaneDeformModel/PDAssemble.usf).
#pragma once

#include "CoreMinimal.h"
#include "RenderGraphResources.h"

class FRDGBuilder;

namespace PlaneDeformModel
{
	class FPackage;
	struct FTileTerrain;

	/** A placed rock as the kernels read it (PDCommon.ush PDRow): rotation rows with the translation in w, geo / class. */
	struct FRow
	{
		FVector4f R0 = FVector4f(0, 0, 0, 0), R1 = FVector4f(0, 0, 0, 0), R2 = FVector4f(0, 0, 0, 0);
		FIntVector4 Info = FIntVector4(0, 0, 0, 0);
	};
	static_assert(sizeof(FRow) == 64, "PDRow layout");

	/** Row of a rock at a tile pose (UE metres around the tile centre, quaternion x y z w as in the model's rows). */
	FRow MakeRow(const FVector3d& Position, const FQuat4d& Rotation, int32 Geo, int32 Class);

	/** Tile terrain as RDG buffers: the padded 2 m columns and the 1 m cell heights. */
	struct FTerrainBuffers
	{
		FRDGBufferRef Columns0 = nullptr, Columns1 = nullptr, Cells = nullptr;
	};
	FTerrainBuffers UploadTerrain(FRDGBuilder& Graph, const FTileTerrain& Terrain);

	/** Adds the passes that write the 28-channel input of the crop at Lo into Output ([28,128,128,64] float32, typed R32F),
	 *  drawing rows [0, RowCount) of Rows. FillIterations bounds the cavity fill (each iteration is skipped on the GPU once nothing grows). */
	void AddAssemblePasses(FRDGBuilder& Graph, const FPackage& Package, const FTileTerrain& Terrain, const FTerrainBuffers& TerrainBuffers,
		FRDGBufferRef Rows, uint32 RowCount, const FIntVector& Lo, FRDGBufferRef Output, int32 FillIterations = 12);
}
