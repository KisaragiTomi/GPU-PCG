// Per-tile terrain of the native model (port of AutoregressiveSceneGen ds_inference_terrain.bind, ds_dataset.terrain_features
// and ds_model.windows_for). Coordinates: UE metres around the tile centre, heights in metres above the window minimum.
#pragma once

#include "CoreMinimal.h"

namespace PlaneDeformModel
{
	struct FTileTerrain
	{
		static constexpr float Voxel = 2.f;                     // world grid voxel (m)
		static constexpr int32 Margin = 8;                      // window interior margin (voxels)
		static constexpr int32 CropX = 128, CropY = 128, CropZ = 64;

		int32 Extent = 0;                                       // window side E in metres; the field has E+1 vertices per side
		int32 Core = 0;                                         // tile core side in metres (new rocks anchor in [-Core/2, Core/2)^2)
		TArray<float> Field;                                    // (E+1)^2 vertices; row i at y = E/2 - i, column j at x = j - E/2
		TArray<float> Cells;                                    // E*E 1 m cell-centre heights [x][y] (ds_dataset.Heightmap)
		FVector3f Origin = FVector3f::ZeroVector;               // world grid origin (corner of voxel 0), metres
		FIntVector Shape = FIntVector::ZeroValue;               // world grid voxels; X, Y padded to whole prediction cores
		TArray<FVector4f> Columns0;                             // per grid column [x*Shape.Y + y]: height, normal x, y, z
		TArray<FVector4f> Columns1;                             // slope, rel32, rel128, curvature
		TArray<FIntVector> Windows;                             // crop origins (voxels) in ds_model.windows_for order
		float MinHeight = 0, MaxHeight = 0;                     // of the 2 m grid before padding

		/** Builds everything from the 1 m vertex field. Extent must be even, Core a multiple of 2 not above Extent. */
		bool Build(TArray<float> InField, int32 InExtent, int32 InCore, FString& Error, const FTileTerrain* Previous=nullptr, FIntRect DirtyVertices=FIntRect(), TFunctionRef<bool()> Continue=[] { return true; });
		/** Bilinear 1 m cell height at tile xy (ds_dataset.Heightmap.at). */
		float CellHeight(double X, double Y) const;
		/** Vertex height at integer field coordinates (column u = x + E/2, row v = E/2 - y), clamped. */
		float Vertex(int32 U, int32 V) const;
		/** Height and normal of the 1 m vertex-field triangle under tile xy (ds_contact_rotation.Reference.terrain). */
		void Surface(double X, double Y, double& Height, FVector3d& Normal) const;
		/** Contact inset 2 mm from triangle seams, z unchanged (Reference.stable_contacts). */
		FVector3d StableContact(const FVector3d& P) const;
		/** Whether tile xy lies on the vertex field ([0, E] in field coordinates). */
		bool OnField(double X, double Y) const;
	};

	/** Columns tangent = normalize(z x n) (fallback -x), n x tangent, n, as M[row][col] (ds_contact_rotation.slope_frames). */
	FMatrix44d SlopeFrame(const FVector3d& Normal);
}
