// The city's grids, one set nested by powers of two (CityTiles_Plan.md; the user's ruling of 2026-11-27: align on 64 m). Every grid and
// tile of the city runs from the world's origin along the world's x and y, so the lines of each lie on the lines of every coarser one:
//
//   0.5 m terrace cells  x8 -> 4 m field cells  x8 -> 32 m grid cells  x2 -> 64 m pages  x2^k -> tiles  xR -> facade pages
//
//  - Grid cells (GridCellCm): the ground's cells (the roots of its quadtrees), the road map's cells, the plots' obstacle grid.
//  - Pages (GridPageCm): the field's pages of every layer, the terrace pages, the map preview's pages, the interior plots' region cells;
//    the frames the GPU passes work relative to are whole numbers of them.
//  - Tiles: road, building, ground and terrace tiles are each GridCellCm times a power of two (GridTileCm), sized apart or not; a larger
//    one is a whole number of the smaller, so the tiles of one set never straddle those of another.
#pragma once

#include "CoreMinimal.h"

namespace CSCity
{
inline constexpr double GridCellCm = 3200.0;
inline constexpr double GridPageCm = 6400.0;
// The widest a tile is taken (cm): 2^16 grid cells.
inline constexpr double GridTileMostCm = GridCellCm * 65536.0;

// A tile width asked for (cm) as the city's tiles take it: GridCellCm times a power of two, the nearest by ratio (past sqrt(2) times one,
// the next), GridCellCm at the least.
inline double GridTileCm(double AskedCm)
{
	double Size = GridCellCm;
	while (Size < GridTileMostCm && AskedCm > UE_SQRT_2 * Size) Size *= 2.0;
	return Size;
}
}
