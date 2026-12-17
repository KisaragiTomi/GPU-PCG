#include "CSCityLotCells.h"

namespace CSCity
{
namespace
{
uint32 CSCityLotCells_Bits(float Value)
{
	uint32 Bits = 0;
	FMemory::Memcpy(&Bits, &Value, sizeof(Bits));
	return Bits;
}

float CSCityLotCells_Float(uint32 Bits)
{
	float Value = 0.0f;
	FMemory::Memcpy(&Value, &Bits, sizeof(Value));
	return Value;
}
}

uint32 AddLotCells(TArray<uint32>& Words, const FLotCells& Shape, const FVector2D& Origin, uint32 Slots)
{
	if (!Shape.IsValid()) return 0;
	if (Words.Num() < int32(LotCellsHeaderWords)) Words.SetNumZeroed(LotCellsHeaderWords);
	const uint32 Ref = uint32(Words.Num());
	const uint32 Entry = LotCellsEntryWords(Shape.Columns, Shape.Rows);
	Words.AddZeroed(int32(Entry * (Slots + 1)));
	const FVector2D Corner = Shape.Corner - Origin;
	const FVector2D Axis = Shape.Axis.GetSafeNormal();
	Words[Ref] = uint32(Shape.Columns) | (uint32(Shape.Rows) << 16);
	Words[Ref + 1] = CSCityLotCells_Bits(float(Shape.Cell));
	Words[Ref + 2] = CSCityLotCells_Bits(float(Corner.X));
	Words[Ref + 3] = CSCityLotCells_Bits(float(Corner.Y));
	Words[Ref + 4] = CSCityLotCells_Bits(float(Axis.X));
	Words[Ref + 5] = CSCityLotCells_Bits(float(Axis.Y));
	Words[Ref + 6] = Slots;
	Words[Ref + 7] = 0;
	const uint32 RowWords = uint32((Shape.Columns + 3) / 4);
	for (int32 Row = 0; Row < Shape.Rows; Row++) for (int32 Column = 0; Column < Shape.Columns; Column++)
	{
		Words[Ref + LotCellsHeaderWords + uint32(Row) * RowWords + uint32(Column / 4)] |= uint32(Shape.At(Column, Row)) << ((Column & 3) * 8);
	}
	return Ref;
}

bool ReadLotCells(TConstArrayView<uint32> Words, uint32 Ref, const FVector2D& Origin, FLotCells& Out)
{
	Out = FLotCells();
	if (Ref < LotCellsHeaderWords || uint64(Ref) + LotCellsHeaderWords > uint64(Words.Num())) return false;
	const int32 Columns = int32(Words[Ref] & 0xFFFFu);
	const int32 Rows = int32(Words[Ref] >> 16);
	if (Columns <= 0 || Rows <= 0 || Columns > LotCellsMaxSide || Rows > LotCellsMaxSide) return false;
	if (uint64(Ref) + LotCellsEntryWords(Columns, Rows) > uint64(Words.Num())) return false;
	Out.Columns = Columns;
	Out.Rows = Rows;
	Out.Cell = CSCityLotCells_Float(Words[Ref + 1]);
	Out.Corner = FVector2D(CSCityLotCells_Float(Words[Ref + 2]), CSCityLotCells_Float(Words[Ref + 3])) + Origin;
	Out.Axis = FVector2D(CSCityLotCells_Float(Words[Ref + 4]), CSCityLotCells_Float(Words[Ref + 5]));
	Out.Hash = Words[Ref + 7];
	Out.Storeys.SetNumZeroed(Columns * Rows);
	const uint32 RowWords = uint32((Columns + 3) / 4);
	for (int32 Row = 0; Row < Rows; Row++) for (int32 Column = 0; Column < Columns; Column++)
	{
		Out.Storeys[Row * Columns + Column] = uint8(Words[Ref + LotCellsHeaderWords + uint32(Row) * RowWords + uint32(Column / 4)] >> ((Column & 3) * 8));
	}
	return Out.Cell > 0.0;
}
}
