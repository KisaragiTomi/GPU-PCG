// A batch plot's drawn shape (CityBitmapLayout_Plan.md, step 1): a grid of square cells in the plot's own frame, each holding the storeys drawn
// there (0: none), kept in its network's pool on the GPU (FLotsGpu's; a uint buffer, CSCityLotCells.ush has its words). A base row names its
// shape (FLot::Cells); its derive cuts it for each piece (CSCityLots.usf's LotsCellsCut): the cells whose middles lie in the piece's rectangle,
// opened by a square of the least plot width (what is narrower than that goes: the user's ruling of 2026-12-16), the rectangle shrunk to the
// cells left; the piece's height the most storeys among them (the kit's storey each), the cells written into a slot after the base's entry,
// which the piece names. A piece keeps its paths and terraces off its cells, not off its rectangle (LotsCellsSite), and is never pushed.
#pragma once

#include "CoreMinimal.h"

namespace CSCity
{
// The words before an entry's cells (CSCityLotCells.ush's LOT_CELLS_HEADER); the most cells a side (LOT_CELLS_MAX_SIDE). A pool's first
// LotCellsHeaderWords words are no entry's: a reference of 0 is none.
inline constexpr uint32 LotCellsHeaderWords = 8;
inline constexpr int32 LotCellsMaxSide = 64;

// A drawn shape: Columns by Rows cells Cell cm square, the outer corner of column 0 and row 0 at Corner (world cm), its columns along Axis (a
// unit vector), its rows along Axis turned a quarter counter-clockwise; Storeys a byte a cell (0: none), row 0 first, column 0 first in a row.
// Hash: a cut shape's (the derive's; a base's 0).
struct FLotCells
{
	FVector2D Corner = FVector2D::ZeroVector;
	FVector2D Axis = FVector2D::UnitX();
	int32 Columns = 0;
	int32 Rows = 0;
	double Cell = 100.0;
	TArray<uint8> Storeys;
	uint32 Hash = 0;

	uint8 At(int32 Column, int32 Row) const { return Column >= 0 && Row >= 0 && Column < Columns && Row < Rows ? Storeys[Row * Columns + Column] : uint8(0); }
	bool IsValid() const
	{
		return Columns > 0 && Rows > 0 && Columns <= LotCellsMaxSide && Rows <= LotCellsMaxSide && Cell > 0.0 && Storeys.Num() == Columns * Rows;
	}
	// A cell's middle and a point of the grid (columns and rows from its corner) in the world.
	FVector2D Point(double Column, double Row) const { return Corner + (Axis * Column + FVector2D(-Axis.Y, Axis.X) * Row) * Cell; }
};

// The words of an entry Columns by Rows; a slot after it is as long.
inline uint32 LotCellsEntryWords(int32 Columns, int32 Rows)
{
	return LotCellsHeaderWords + uint32(Rows) * uint32((Columns + 3) / 4);
}

// Appends Shape to a pool (Words; LotCellsHeaderWords zeros first where it is empty) as a base row's entry with Slots slots after it (LotPieces,
// one a piece's cut shape, which the derive writes), Origin the network's (the GPU's points are relative to it). Its reference; 0 for a shape
// that is not valid.
uint32 AddLotCells(TArray<uint32>& Words, const FLotCells& Shape, const FVector2D& Origin, uint32 Slots);
// The entry at Ref of a pool, back in the world (false: none, or not whole).
bool ReadLotCells(TConstArrayView<uint32> Words, uint32 Ref, const FVector2D& Origin, FLotCells& Out);
}
