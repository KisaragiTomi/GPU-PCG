#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/BoxComponent.h"
#include "CSCityFieldActor.h"
#include "CSCityFieldGpu.h"
#include "CSCityFieldProps.h"
#include "CSCityGroundProps.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceGpu.h"
#include "CSMesh.h"
#include "Editor.h"
#include "Engine/World.h"
#include "RenderingThread.h"
#include "ScopedTransaction.h"
#include "Tests/AutomationEditorCommon.h"

// CityEditGpu G4 (CityEditGpu_Plan.md 3.4, step 3): the box tools and the props' layers written on the GPU, each by the rule its CPU loop had
// before, and the map's preview of a stroke drawn from the pages (its terraces' edges and its fills against what the CPU's copy makes of the
// same cells).

namespace
{
using namespace CSCity;

constexpr double CSCityFieldBoxTests_Cell = ACSCityFieldActor::CellCm;

// The CPU's rules before G4, over a rectangle of cells each, read from the field (the CPU's copy, caught up first).
struct FCSCityFieldBoxTests_Field
{
	FIntPoint First = FIntPoint::ZeroValue;
	FIntPoint Size = FIntPoint::ZeroValue;
	// Three bytes a cell: the cell, the building style, the height.
	TArray<uint8> Bytes;

	void Read(const ACSCityFieldActor& Field)
	{
		Field.EnsureCpuCopy();
		Bytes.SetNumZeroed(Size.X * Size.Y * 3);
		for (int32 Y = 0; Y < Size.Y; Y++) for (int32 X = 0; X < Size.X; X++) for (int32 Layer = 0; Layer < 3; Layer++) Bytes[(Y * Size.X + X) * 3 + Layer] = Field.FieldByteForTest(First.X + X, First.Y + Y, Layer);
	}

	// Fill, FillHeights, FillStyles: the cells the box's corners are in and all between.
	void Box(const FVector2D& Min, const FVector2D& Max, int32 Layer, uint8 Mask, uint8 Value)
	{
		for (int32 Y = FMath::FloorToInt32(Min.Y / CSCityFieldBoxTests_Cell); Y <= FMath::FloorToInt32(Max.Y / CSCityFieldBoxTests_Cell); Y++)
		{
			for (int32 X = FMath::FloorToInt32(Min.X / CSCityFieldBoxTests_Cell); X <= FMath::FloorToInt32(Max.X / CSCityFieldBoxTests_Cell); X++)
			{
				const FIntPoint At = FIntPoint(X, Y) - First;
				if (At.X < 0 || At.Y < 0 || At.X >= Size.X || At.Y >= Size.Y) continue;
				uint8& Byte = Bytes[(At.Y * Size.X + At.X) * 3 + Layer];
				Byte = (Byte & ~Mask) | (Value & Mask);
			}
		}
	}
};

struct FCSCityFieldBoxTests_Terraces
{
	FIntPoint First = FIntPoint::ZeroValue;
	FIntPoint Size = FIntPoint::ZeroValue;
	TArray<int16> Levels;

	void Read(const ACSCityFieldActor& Field)
	{
		Levels.SetNumUninitialized(Size.X * Size.Y);
		for (int32 Y = 0; Y < Size.Y; Y++) for (int32 X = 0; X < Size.X; X++) Levels[Y * Size.X + X] = Field.TerraceCell(First.X + X, First.Y + Y);
	}

	// SetTerraceInBox, ClearTerraceInBox: the cells whose middles lie in the box.
	void Box(const FVector2D& A, const FVector2D& B, int16 Level)
	{
		const FVector2D Min = A.ComponentMin(B);
		const FVector2D Max = A.ComponentMax(B);
		for (int32 Y = FMath::CeilToInt32(Min.Y / TerraceCellCm - 0.5); Y <= FMath::FloorToInt32(Max.Y / TerraceCellCm - 0.5); Y++)
		{
			for (int32 X = FMath::CeilToInt32(Min.X / TerraceCellCm - 0.5); X <= FMath::FloorToInt32(Max.X / TerraceCellCm - 0.5); X++)
			{
				const FIntPoint At = FIntPoint(X, Y) - First;
				if (At.X >= 0 && At.Y >= 0 && At.X < Size.X && At.Y < Size.Y) Levels[At.Y * Size.X + At.X] = Level;
			}
		}
	}
};

// The prop layers: a type, a density and a dirt a cell (-1 unset); the brush's rule with its stroke's memory of what each cell held and the
// most it gave it.
struct FCSCityFieldBoxTests_Props
{
	FIntPoint First = FIntPoint::ZeroValue;
	FIntPoint Size = FIntPoint::ZeroValue;
	TArray<FVector3f> Values;
	TMap<FIntVector, FVector2f> Stroke;

	FVector2D Middle(int32 X, int32 Y) const { return FVector2D((X + 0.5) * PropCellCm, (Y + 0.5) * PropCellCm); }

	void Read(const ACSCityFieldActor& Field)
	{
		Values.SetNumUninitialized(Size.X * Size.Y);
		for (int32 Y = 0; Y < Size.Y; Y++)
		{
			for (int32 X = 0; X < Size.X; X++)
			{
				const FVector2D At = Middle(First.X + X, First.Y + Y);
				const int32 Type = Field.PropTypeAt(At);
				Values[Y * Size.X + X] = FVector3f(Type < 0 ? -1.0f : float(Type), Field.PropDensityAt(At), Field.PropDirtAt(At));
			}
		}
	}

	float* At(int32 X, int32 Y, int32 Layer)
	{
		const FIntPoint In = FIntPoint(X, Y) - First;
		if (In.X < 0 || In.Y < 0 || In.X >= Size.X || In.Y >= Size.Y) return nullptr;
		return &Values[In.Y * Size.X + In.X][Layer];
	}

	// FillProps: the cells the box's corners are in and all between.
	void Box(const FVector2D& A, const FVector2D& B, int32 Layer, float Value)
	{
		const FVector2D Min = A.ComponentMin(B);
		const FVector2D Max = A.ComponentMax(B);
		for (int32 Y = FMath::FloorToInt32(Min.Y / PropCellCm); Y <= FMath::FloorToInt32(Max.Y / PropCellCm); Y++)
		{
			for (int32 X = FMath::FloorToInt32(Min.X / PropCellCm); X <= FMath::FloorToInt32(Max.X / PropCellCm); X++) if (float* Cell = At(X, Y, Layer)) *Cell = Value;
		}
	}

	// PaintPropDab before G4, in double where it was.
	void Dab(const FVector2D& World, float BrushRadius, int32 Layer, float Value, float Softness)
	{
		const double Radius = FMath::Max(double(BrushRadius), 0.5) * 100.0;
		const double Soft = Layer == 0 || Value < 0.0f ? 0.0 : FMath::Clamp(double(Softness), 0.0, 1.0) * Radius;
		for (int32 Y = FMath::FloorToInt32((World.Y - Radius) / PropCellCm); Y <= FMath::FloorToInt32((World.Y + Radius) / PropCellCm); Y++)
		{
			for (int32 X = FMath::FloorToInt32((World.X - Radius) / PropCellCm); X <= FMath::FloorToInt32((World.X + Radius) / PropCellCm); X++)
			{
				const FVector2D Mid = Middle(X, Y);
				if (FVector2D::DistSquared(Mid, World) > Radius * Radius) continue;
				float* Cell = At(X, Y, Layer);
				if (!Cell) continue;
				if (Soft <= 0.0)
				{
					*Cell = Value;
					continue;
				}
				const double Weight = FMath::Min((Radius - FVector2D::Distance(Mid, World)) / Soft, 1.0);
				FVector2f* Seen = Stroke.Find(FIntVector(X, Y, Layer));
				if (!Seen) Seen = &Stroke.Add(FIntVector(X, Y, Layer), FVector2f(FMath::Max(*Cell, 0.0f), 0.0f));
				if (Weight <= double(Seen->Y)) continue;
				Seen->Y = float(Weight);
				*Cell = Weight >= 1.0 ? Value : Seen->X + (Value - Seen->X) * float(Weight);
			}
		}
	}

	void EndStroke() { Stroke.Reset(); }
};

// How many of the bytes, levels or prop values differ, the first few told.
int32 CSCityFieldBoxTests_Differ(FAutomationTestBase& Test, const FString& What, const FCSCityFieldBoxTests_Field& Want, const FCSCityFieldBoxTests_Field& Got)
{
	int32 Count = 0;
	for (int32 I = 0; I < Want.Bytes.Num(); I++)
	{
		if (Want.Bytes[I] == Got.Bytes[I]) continue;
		const int32 Cell = I / 3;
		if (Count++ < 4) Test.AddError(FString::Printf(TEXT("%s: cell (%d, %d) layer %d is %d, the CPU's loop made %d"), *What, Want.First.X + Cell % Want.Size.X, Want.First.Y + Cell / Want.Size.X, I % 3, Got.Bytes[I], Want.Bytes[I]));
	}
	return Count;
}

int32 CSCityFieldBoxTests_Differ(FAutomationTestBase& Test, const FString& What, const FCSCityFieldBoxTests_Terraces& Want, const FCSCityFieldBoxTests_Terraces& Got)
{
	int32 Count = 0;
	for (int32 I = 0; I < Want.Levels.Num(); I++)
	{
		if (Want.Levels[I] == Got.Levels[I]) continue;
		if (Count++ < 4) Test.AddError(FString::Printf(TEXT("%s: terrace cell (%d, %d) is %d, the CPU's loop made %d"), *What, Want.First.X + I % Want.Size.X, Want.First.Y + I / Want.Size.X, Got.Levels[I], Want.Levels[I]));
	}
	return Count;
}

// The type exactly; density and dirt within Tolerance (the GPU works in floats where the CPU's loop worked in doubles), set or unset alike.
int32 CSCityFieldBoxTests_Differ(FAutomationTestBase& Test, const FString& What, const FCSCityFieldBoxTests_Props& Want, const FCSCityFieldBoxTests_Props& Got, float Tolerance = 1.0e-5f)
{
	int32 Count = 0;
	for (int32 I = 0; I < Want.Values.Num(); I++)
	{
		for (int32 Layer = 0; Layer < 3; Layer++)
		{
			const float A = Want.Values[I][Layer];
			const float B = Got.Values[I][Layer];
			const bool bSame = (A < 0.0f) == (B < 0.0f) && (A < 0.0f || (Layer == 0 ? A == B : FMath::Abs(A - B) <= Tolerance));
			if (bSame) continue;
			if (Count++ < 4) Test.AddError(FString::Printf(TEXT("%s: prop cell (%d, %d) layer %d is %f, the CPU's loop made %f"), *What, Want.First.X + I % Want.Size.X, Want.First.Y + I / Want.Size.X, Layer, B, A));
		}
	}
	return Count;
}

// The props' copy on the GPU against the CPU's copy (the field's accessors), every cell of every page in it.
int32 CSCityFieldBoxTests_PropCopyWrong(FAutomationTestBase& Test, const ACSCityFieldActor& Field, const FString& What)
{
	const TMap<FIntPoint, TArray<FVector4f>> Read = ReadPropFieldForTest(Field.PropField());
	int32 Count = Read.Num() == Field.NumPropPages ? 0 : 1;
	if (Count > 0) Test.AddError(FString::Printf(TEXT("%s: %d prop pages on the GPU, %d on the CPU"), *What, Read.Num(), Field.NumPropPages));
	for (const TPair<FIntPoint, TArray<FVector4f>>& Pair : Read)
	{
		for (int32 Cell = 0; Cell < Pair.Value.Num(); Cell++)
		{
			const FVector2D At((Pair.Key.X * 16 + Cell % 16 + 0.5) * PropCellCm, (Pair.Key.Y * 16 + Cell / 16 + 0.5) * PropCellCm);
			const int32 Type = Field.PropTypeAt(At);
			const FVector3f Want(Type < 0 ? -1.0f : float(Type), Field.PropDensityAt(At), Field.PropDirtAt(At));
			const FVector3f Got(Pair.Value[Cell].X, Pair.Value[Cell].Y, Pair.Value[Cell].Z);
			bool bSame = true;
			for (int32 Layer = 0; Layer < 3; Layer++) bSame &= (Want[Layer] < 0.0f && Got[Layer] < 0.0f) || Want[Layer] == Got[Layer];
			if (bSame) continue;
			if (Count++ < 4) Test.AddError(FString::Printf(TEXT("%s: prop cell %d of page (%d, %d) reads %s on the GPU, %s on the CPU"), *What, Cell, Pair.Key.X, Pair.Key.Y, *Got.ToString(), *Want.ToString()));
		}
	}
	return Count;
}

// The preview's quads as the test compares them: a fill's world box and colour (exact: the map's own), an edge's axis, line, run and level,
// as text.
TArray<FString> CSCityFieldBoxTests_Fills(const TArray<FMapPreviewQuad>& Quads)
{
	TArray<FString> Out;
	for (const FMapPreviewQuad& Quad : Quads) Out.Add(FString::Printf(TEXT("%lld,%lld,%lld,%lld,%08x"), FMath::RoundToInt64(Quad.Min.X), FMath::RoundToInt64(Quad.Min.Y), FMath::RoundToInt64(Quad.Max.X), FMath::RoundToInt64(Quad.Max.Y), Quad.Color.DWColor()));
	Out.Sort();
	return Out;
}

TArray<FString> CSCityFieldBoxTests_Edges(const TArray<FMapPreviewQuad>& Quads, double Step)
{
	TArray<FString> Out;
	for (const FMapPreviewQuad& Quad : Quads)
	{
		const FVector2D Size = Quad.Max - Quad.Min;
		const FVector2D Centre = (Quad.Min + Quad.Max) * 0.5;
		const int32 Axis = Size.X < Size.Y ? 0 : 1;
		const double Line = Axis == 0 ? Centre.X : Centre.Y;
		const double Along = Axis == 0 ? Centre.Y : Centre.X;
		const double Half = (Axis == 0 ? Size.Y : Size.X) * 0.5;
		const int64 Level = FMath::RoundToInt64((Quad.Z - 10.0) / Step);
		Out.Add(FString::Printf(TEXT("%d,%lld,%lld,%lld,%lld"), Axis, FMath::RoundToInt64(Line / TerraceCellCm), FMath::RoundToInt64((Along - Half) / TerraceCellCm), FMath::RoundToInt64((Along + Half) / TerraceCellCm), Level));
	}
	Out.Sort();
	return Out;
}

// The pages' step edges as the CPU's copy has their cells (the outline the CPU drew while a stroke was on before G4, CityEditGpu A2): along
// each line of cell sides of each page, its four sides included, each run of sides where the two cells' levels differ and the higher stays
// the same; a page's far side left to the page beyond when that is one of them.
TArray<FString> CSCityFieldBoxTests_StepEdges(const ACSCityFieldActor& Field, const TArray<FIntPoint>& Pages)
{
	constexpr int32 N = TerracePageCells;
	TArray<FString> Out;
	for (const FIntPoint& Key : Pages)
	{
		const FIntPoint First = Key * N;
		for (int32 Axis = 0; Axis < 2; Axis++)
		{
			for (int32 Across = 0; Across <= N; Across++)
			{
				if (Across == N && Pages.Contains(Key + (Axis == 0 ? FIntPoint(1, 0) : FIntPoint(0, 1)))) continue;
				int32 Run = -1;
				int32 RunKey = 0;
				for (int32 Along = 0; Along <= N; Along++)
				{
					bool bSide = false;
					int32 Higher = 0;
					if (Along < N)
					{
						const int16 A = Axis == 0 ? Field.TerraceCell(First.X + Across - 1, First.Y + Along) : Field.TerraceCell(First.X + Along, First.Y + Across - 1);
						const int16 B = Axis == 0 ? Field.TerraceCell(First.X + Across, First.Y + Along) : Field.TerraceCell(First.X + Along, First.Y + Across);
						bSide = A != B;
						Higher = FMath::Max(int32(A), int32(B));
					}
					if (Run >= 0 && (!bSide || Higher != RunKey))
					{
						const int32 Line = (Axis == 0 ? First.X : First.Y) + Across;
						const int32 Base = Axis == 0 ? First.Y : First.X;
						Out.Add(FString::Printf(TEXT("%d,%d,%d,%d,%d"), Axis, Line, Base + Run, Base + Along, RunKey));
						Run = -1;
					}
					if (bSide && Run < 0)
					{
						Run = Along;
						RunKey = Higher;
					}
				}
			}
		}
	}
	Out.Sort();
	return Out;
}

// The map's own tiles over the pages, as the preview should draw them (BuildMap of the CPU's copy, caught up first).
TArray<FString> CSCityFieldBoxTests_Tiles(const ACSCityFieldActor& Field, const TArray<FIntPoint>& Pages)
{
	Field.EnsureCpuCopy();
	TArray<FString> Out;
	for (const ACSCityFieldActor::FMapTile& Tile : Field.BuildMap())
	{
		const FIntPoint Page(FMath::FloorToInt32(Tile.Box.GetCenter().X / MapPreviewPageCm), FMath::FloorToInt32(Tile.Box.GetCenter().Y / MapPreviewPageCm));
		if (!Pages.Contains(Page)) continue;
		Out.Add(FString::Printf(TEXT("%lld,%lld,%lld,%lld,%08x"), FMath::RoundToInt64(Tile.Box.Min.X), FMath::RoundToInt64(Tile.Box.Min.Y), FMath::RoundToInt64(Tile.Box.Max.X), FMath::RoundToInt64(Tile.Box.Max.Y), Tile.Color.DWColor()));
	}
	Out.Sort();
	return Out;
}

// How many entries one list has that the other does not, the first few told.
int32 CSCityFieldBoxTests_ListsDiffer(FAutomationTestBase& Test, const FString& What, const TArray<FString>& Want, const TArray<FString>& Got)
{
	TMap<FString, int32> Count;
	for (const FString& One : Want) Count.FindOrAdd(One)++;
	for (const FString& One : Got) Count.FindOrAdd(One)--;
	int32 Differ = 0;
	for (const TPair<FString, int32>& Pair : Count)
	{
		if (Pair.Value == 0) continue;
		if (Differ++ < 4) Test.AddError(FString::Printf(TEXT("%s: %s %s"), *What, *Pair.Key, Pair.Value > 0 ? TEXT("missing from the GPU's") : TEXT("only in the GPU's")));
	}
	return Differ;
}
}

// Each box tool writes on the GPU (a pass a layer) what its CPU loop wrote before: the 4 m field's four (over painted pages and fresh ones,
// across pages, a box's corner on a cell's side, writing 0), the terraces' (set and cleared, cells by their middles), the props' three, and
// Erase Box, all at once. The CPU's copy follows, the copies on the GPU are the CPU's, and emptied pages go.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFieldBoxGpuTest, "PCGPlugins.CSRoadNet.City.FieldBoxGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFieldBoxGpuTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;

	// --- The 4 m field.
	FCSCityFieldBoxTests_Field Want;
	Want.First = FIntPoint(-20, -20);
	Want.Size = FIntPoint(56, 56);
	Want.Read(*Field);
	struct FBox
	{
		FVector2D Min;
		FVector2D Max;
		int32 Layer;
		uint8 Mask;
		uint8 Value;
	};
	const FBox Boxes[] = {
		// Fresh ground, across four pages.
		{ FVector2D(-3000.0, -3000.0), FVector2D(3000.0, 3000.0), 0, 7 << 2, uint8(uint8(ECSCityCornerStyle::Chamfer) << 2) },
		// Over it, another layer's bits; a corner on a cell's side (6400: the next page's first cell counts).
		{ FVector2D(-1000.0, 1200.0), FVector2D(6400.0, 2000.0), 0, 3, uint8(ECSCityOverhangField::Always) },
		// The same layer's, another value.
		{ FVector2D(-2200.0, -2200.0), FVector2D(-1000.0, -1000.0), 0, 7 << 2, uint8(uint8(ECSCityCornerStyle::Round) << 2) },
		// The heights and the styles, layers of their own.
		{ FVector2D(500.0, 500.0), FVector2D(1700.0, 1300.0), 2, 0xFF, uint8(int8(-5)) },
		{ FVector2D(-2500.0, 300.0), FVector2D(-900.0, 2100.0), 1, 0xFF, 7 },
		// 0 over painted cells and over fresh ground (no page made).
		{ FVector2D(-400.0, -400.0), FVector2D(400.0, 400.0), 0, 7 << 2, 0 },
		{ FVector2D(9000.0, 9000.0), FVector2D(9800.0, 9800.0), 1, 0xFF, 0 },
	};
	for (const FBox& Box : Boxes)
	{
		switch (Box.Layer)
		{
		case 1: Field->SetBuildingStyleInBox(Box.Min, Box.Max, int32(Box.Value)); break;
		case 2: Field->SetElevationInBox(Box.Min, Box.Max, float(int8(Box.Value)) * 0.5f); break;
		default:
			if (Box.Mask == 3) Field->SetOverhangInBox(Box.Min, Box.Max, ECSCityOverhangField(Box.Value));
			else Field->SetCornerStyleInBox(Box.Min, Box.Max, ECSCityCornerStyle(Box.Value >> 2));
			break;
		}
		Want.Box(Box.Min, Box.Max, Box.Layer, Box.Mask, Box.Value);
	}
	TestTrue(TEXT("4 m boxes: on their way"), Field->IsReadbackPending());
	FCSCityFieldBoxTests_Field Got = Want;
	Got.Read(*Field);
	TestEqual(TEXT("4 m boxes: the CPU's loop's cells"), CSCityFieldBoxTests_Differ(*this, TEXT("4 m boxes"), Want, Got), 0);
	const TMap<FIntPoint, TArray<uint8>> Copy = ReadFieldForTest(*Field->FieldResidentForTest(), Field->GpuField());
	int32 CopyWrong = Copy.Num() == Field->NumPages ? 0 : 1;
	for (const TPair<FIntPoint, TArray<uint8>>& Pair : Copy)
	{
		for (int32 Index = 0; Index < 3 * 256; Index++)
		{
			const FIntPoint Cell = Pair.Key * 16 + FIntPoint((Index % 256) % 16, (Index % 256) / 16);
			if (Pair.Value[Index] != Field->FieldByteForTest(Cell.X, Cell.Y, Index / 256)) CopyWrong++;
		}
	}
	TestEqual(TEXT("4 m boxes: the copy on the GPU is the CPU's"), CopyWrong, 0);

	// --- The terraces: a page all one level, a box across pages, and cleared in part.
	FCSCityFieldBoxTests_Terraces WantTerraces;
	WantTerraces.First = FIntPoint(-20, -20);
	WantTerraces.Size = FIntPoint(300, 160);
	WantTerraces.Read(*Field);
	Field->SetTerraceInBox(FVector2D(0.0, 0.0), FVector2D(6400.0, 6400.0), 300.0f);
	WantTerraces.Box(FVector2D(0.0, 0.0), FVector2D(6400.0, 6400.0), 4);
	Field->SetTerraceInBox(FVector2D(9012.0, 1000.0), FVector2D(5980.0, 3037.0), 150.0f);
	WantTerraces.Box(FVector2D(9012.0, 1000.0), FVector2D(5980.0, 3037.0), 2);
	Field->ClearTerraceInBox(FVector2D(2000.0, -500.0), FVector2D(2525.0, 7000.0));
	WantTerraces.Box(FVector2D(2000.0, -500.0), FVector2D(2525.0, 7000.0), TerraceNone);
	FCSCityFieldBoxTests_Terraces GotTerraces = WantTerraces;
	GotTerraces.Read(*Field);
	TestEqual(TEXT("terrace boxes: the CPU's loop's cells"), CSCityFieldBoxTests_Differ(*this, TEXT("terrace boxes"), WantTerraces, GotTerraces), 0);
	int32 TerraceWrong = 0;
	const TMap<FIntPoint, TArray<int16>> TerraceCopy = ReadTerracesForTest(Field->GpuTerraces());
	for (const TPair<FIntPoint, TArray<int16>>& Pair : TerraceCopy)
	{
		for (int32 Index = 0; Index < TerracePageSize; Index++)
		{
			const FIntPoint Cell = Pair.Key * TerracePageCells + FIntPoint(Index % TerracePageCells, Index / TerracePageCells);
			if (Pair.Value[Index] != Field->SquaredTerraceCell(Cell.X, Cell.Y)) TerraceWrong++;
		}
	}
	TestEqual(TEXT("terrace boxes: the copy on the GPU is TerraceAt's"), TerraceWrong, 0);
	TestEqual(TEXT("terrace boxes: two pages"), Field->NumTerracePages, 2);

	// --- The props' three.
	FCSCityFieldBoxTests_Props WantProps;
	WantProps.First = FIntPoint(-20, -20);
	WantProps.Size = FIntPoint(56, 56);
	WantProps.Read(*Field);
	Field->SetPropTypeInBox(FVector2D(-3000.0, -1000.0), FVector2D(2999.0, 1000.0), 3);
	WantProps.Box(FVector2D(-3000.0, -1000.0), FVector2D(2999.0, 1000.0), 0, 3.0f);
	Field->SetPropDensityInBox(FVector2D(-1200.0, -6000.0), FVector2D(1200.0, 6400.0), 0.35f);
	WantProps.Box(FVector2D(-1200.0, -6000.0), FVector2D(1200.0, 6400.0), 1, 0.35f);
	Field->SetPropDirtInBox(FVector2D(800.0, 800.0), FVector2D(-800.0, -800.0), 2.0f);
	WantProps.Box(FVector2D(800.0, 800.0), FVector2D(-800.0, -800.0), 2, 2.0f);
	Field->SetPropTypeInBox(FVector2D(-400.0, -400.0), FVector2D(400.0, 400.0), -1);
	WantProps.Box(FVector2D(-400.0, -400.0), FVector2D(400.0, 400.0), 0, -1.0f);
	FCSCityFieldBoxTests_Props GotProps = WantProps;
	GotProps.Read(*Field);
	TestEqual(TEXT("prop boxes: the CPU's loop's cells"), CSCityFieldBoxTests_Differ(*this, TEXT("prop boxes"), WantProps, GotProps, 0.0f), 0);
	TestEqual(TEXT("prop boxes: the copy on the GPU is the CPU's"), CSCityFieldBoxTests_PropCopyWrong(*this, *Field, TEXT("prop boxes")), 0);

	// --- Erase Box: every layer off over its cells, each by its own rule.
	const FVector2D Location(1000.0, 1500.0);
	const FVector Extent(2300.0, 1700.0, 1000.0);
	Field->SetActorLocation(FVector(Location, 0.0));
	Field->Brush->SetBoxExtent(Extent);
	const FVector2D EraseMin = Location - FVector2D(Extent);
	const FVector2D EraseMax = Location + FVector2D(Extent);
	const uint32 Changes = Field->ChangesForTest();
	Field->EraseBox();
	TestEqual(TEXT("erase box: told once"), int32(Field->ChangesForTest() - Changes), 1);
	for (int32 Layer = 0; Layer < 3; Layer++) Want.Box(EraseMin, EraseMax, Layer, 0xFF, 0);
	WantTerraces.Box(EraseMin, EraseMax, TerraceNone);
	for (int32 Layer = 0; Layer < 3; Layer++) WantProps.Box(EraseMin, EraseMax, Layer, -1.0f);
	Got.Read(*Field);
	GotTerraces.Read(*Field);
	GotProps.Read(*Field);
	TestEqual(TEXT("erase box: the 4 m field's cells"), CSCityFieldBoxTests_Differ(*this, TEXT("erase box"), Want, Got), 0);
	TestEqual(TEXT("erase box: the terraces' cells"), CSCityFieldBoxTests_Differ(*this, TEXT("erase box"), WantTerraces, GotTerraces), 0);
	TestEqual(TEXT("erase box: the props' cells"), CSCityFieldBoxTests_Differ(*this, TEXT("erase box"), WantProps, GotProps, 0.0f), 0);
	TestEqual(TEXT("erase box: the props' copy on the GPU"), CSCityFieldBoxTests_PropCopyWrong(*this, *Field, TEXT("erase box")), 0);
	return true;
}

// The props' layers painted on the GPU come to what the CPU's loop made of the same dabs before G4: a type hard (cells at the radius counted,
// across pages); density soft, the stroke passing again and again (never built up, from what the cells held before the stroke); dirt soft
// over dirt set before; density 0 soft over unset cells (set to 0 where the brush gave them any weight); a layer taken off. The copy on the GPU
// is the CPU's, and the map's preview of a prop stroke draws the map's own tiles of its pages.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFieldPropsGpuTest, "PCGPlugins.CSRoadNet.City.FieldPropsGpu",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFieldPropsGpuTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	FCSCityFieldBoxTests_Props Want;
	Want.First = FIntPoint(-24, -24);
	Want.Size = FIntPoint(64, 64);
	Want.Read(*Field);
	// Dirt set before the strokes, in part of where they go.
	Field->SetPropDirtInBox(FVector2D(-2000.0, -2000.0), FVector2D(1999.0, 1999.0), 1.0f);
	Want.Box(FVector2D(-2000.0, -2000.0), FVector2D(1999.0, 1999.0), 2, 1.0f);
	// The box's readback landed before the strokes (it is not theirs: no dab reads anything back).
	Field->EnsureCpuCopy();

	struct FStroke
	{
		ECSCityFieldChannel Channel;
		float Value;
		float Radius;
		float Softness;
		TArray<FVector2D> Dabs;
	};
	const FStroke Strokes[] = {
		// A type at a cell's middle, 12 m: the cells 12 m off its middle count; across four pages.
		{ ECSCityFieldChannel::PropType, 4.0f, 12.0f, 0.0f, { FVector2D(200.0, 200.0) } },
		// Density, half the radius soft, passing over and again.
		{ ECSCityFieldChannel::PropDensity, 0.8f, 10.0f, 0.5f, { FVector2D(-500.0, 300.0), FVector2D(100.0, 300.0), FVector2D(-500.0, 300.0), FVector2D(700.0, 900.0), FVector2D(100.0, 300.0) } },
		// Dirt, all of the radius soft, over the dirt set before and fresh cells.
		{ ECSCityFieldChannel::PropDirt, 6.0f, 14.0f, 1.0f, { FVector2D(1500.0, -700.0), FVector2D(2300.0, -900.0) } },
		// Density 0 soft over unset cells: set to 0 where the brush gave them weight.
		{ ECSCityFieldChannel::PropDensity, 0.0f, 6.0f, 0.75f, { FVector2D(-6000.0, 5200.0) } },
		// A type taken off, hard.
		{ ECSCityFieldChannel::PropType, -1.0f, 5.0f, 1.0f, { FVector2D(600.0, -400.0) } },
	};
	int32 Index = 0;
	for (const FStroke& Stroke : Strokes)
	{
		const FString What = FString::Printf(TEXT("stroke %d"), Index++);
		const int32 Layer = Stroke.Channel == ECSCityFieldChannel::PropType ? 0 : Stroke.Channel == ECSCityFieldChannel::PropDensity ? 1 : 2;
		Field->BrushChannel = Stroke.Channel;
		Field->BrushRadius = Stroke.Radius;
		Field->BrushPropSoftness = Stroke.Softness;
		Field->BrushPropType = int32(Stroke.Value);
		Field->BrushPropDensity = Stroke.Value;
		Field->BrushPropDirt = Stroke.Value;
		for (const FVector2D& Dab : Stroke.Dabs)
		{
			Field->PaintDab(Dab);
			Want.Dab(Dab, Stroke.Radius, Layer, Stroke.Value, Stroke.Softness);
			TestEqual(What + TEXT(": no dab read back"), Field->ReadbacksForTest(), 0);
		}
		Field->EndPaintStroke();
		Want.EndStroke();
		FCSCityFieldBoxTests_Props Got = Want;
		Got.Read(*Field);
		TestEqual(What + TEXT(": the CPU's loop's cells"), CSCityFieldBoxTests_Differ(*this, What, Want, Got), 0);
	}
	TestEqual(TEXT("props: the copy on the GPU is the CPU's"), CSCityFieldBoxTests_PropCopyWrong(*this, *Field, TEXT("props")), 0);

	// The preview of a prop stroke: its pages' fills are the map's own tiles of them.
	Field->BrushChannel = ECSCityFieldChannel::PropType;
	Field->BrushPropType = 7;
	Field->BrushRadius = 9.0f;
	Field->PaintDab(FVector2D(6300.0, 6500.0));
	Field->UpdateMapPreview();
	const TArray<FIntPoint> Pages = Field->MapPreviewPagesForTest();
	TestTrue(TEXT("preview: the stroke's pages"), Pages.Num() >= 2);
	const TArray<FString> Fills = CSCityFieldBoxTests_Fills(ReadMapPreviewForTest(Field->MapPreviewForTest(), false));
	TestTrue(TEXT("preview: fills"), Fills.Num() > 0);
	TestEqual(TEXT("preview: the map's own tiles of its pages"), CSCityFieldBoxTests_ListsDiffer(*this, TEXT("prop preview"), CSCityFieldBoxTests_Tiles(*Field, Pages), Fills), 0);
	TestEqual(TEXT("preview: no edges"), ReadMapPreviewForTest(Field->MapPreviewForTest(), true).Num(), 0);
	Field->EndPaintStroke();
	return true;
}

// The map's preview of a stroke, drawn from the pages on the GPU: a terrace stroke over a page all one level, one painted in part and fresh
// ones (its edges cross pages, and a side two of its pages share is drawn once): its edges are the pages' step edges as the CPU's copy has
// their cells, and it has no fills (the map draws no tile of the terraces since 2026-12-07: the ground draws their levels); nothing is read
// back for it, and the stroke's end, once back, takes it away. A 4 m stroke's preview draws its pages' tiles, run for run and in the very
// colours the map draws them in, and no edges. CityEditGpu G4, 11-19: a stroke whose preview grows its meshes waits for the render thread
// nowhere (no FlushRenderingCommands at all, counted by UCSMesh or not), and draws what the map would; and undoing and redoing a stroke
// painted as the brush paints leaves the field the components it had (the preview drew with two of its own before, which an undo left
// behind).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFieldMapPreviewTest, "PCGPlugins.CSRoadNet.City.FieldMapPreview",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFieldMapPreviewTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	Field->TerraceStep = 75.0f;
	Field->BrushChannel = ECSCityFieldChannel::Terrace;
	Field->SetTerraceInBox(FVector2D(0.0, 0.0), FVector2D(6400.0, 6400.0), 300.0f);
	Field->SetTerraceInBox(FVector2D(7000.0, 1000.0), FVector2D(9000.0, 3000.0), 150.0f);
	Field->SetTerraceInBox(FVector2D(1000.0, 7000.0), FVector2D(2000.0, 8000.0), -75.0f);
	Field->EnsureCpuCopy();

	Field->BrushRadius = 3.0f;
	Field->BrushTerraceLevels = 1;
	Field->BeginTerraceStroke(FVector(3200.0, 3200.0, 0.0));
	for (double X = 5000.0; X <= 8000.0; X += 300.0) Field->PaintDab(FVector2D(X, 3200.0));
	Field->PaintDab(FVector2D(6400.0, 6400.0));
	Field->PaintDab(FVector2D(1500.0, 6600.0));
	TestEqual(TEXT("stroke: nothing read back"), Field->ReadbacksForTest(), 0);
	Field->UpdateMapPreview();
	const TArray<FIntPoint> Pages = Field->MapPreviewPagesForTest();
	TestTrue(FString::Printf(TEXT("stroke: its pages (%d)"), Pages.Num()), Pages.Num() >= 4);
	TestEqual(TEXT("preview: nothing read back for it"), Field->ReadbacksForTest(), 0);
	const TArray<FString> Edges = CSCityFieldBoxTests_Edges(ReadMapPreviewForTest(Field->MapPreviewForTest(), true), Field->TerraceStep);
	const TArray<FString> Fills = CSCityFieldBoxTests_Fills(ReadMapPreviewForTest(Field->MapPreviewForTest(), false));
	AddInfo(FString::Printf(TEXT("preview: %d pages, %d edges, %d fills"), Pages.Num(), Edges.Num(), Fills.Num()));
	// The CPU's copy of what the stroke has written so far (a reader in its middle reads it back).
	Field->EnsureCpuCopy();
	const TArray<FString> StepEdges = CSCityFieldBoxTests_StepEdges(*Field, Pages);
	TestTrue(TEXT("preview: edges"), StepEdges.Num() > 0);
	TestEqual(TEXT("preview: the pages' step edges"), CSCityFieldBoxTests_ListsDiffer(*this, TEXT("terrace edges"), StepEdges, Edges), 0);
	TestEqual(TEXT("preview: no fills for the terraces"), Fills.Num(), 0);
	TestEqual(TEXT("preview: no tile of the terraces on the map either"), CSCityFieldBoxTests_Tiles(*Field, Pages).Num(), 0);

	// A dab after what was read back; the stroke's end reads it back once. Once that is back, the map is its own again and the preview draws
	// nothing.
	Field->PaintDab(FVector2D(8000.0, 3500.0));
	Field->EndPaintStroke();
	TestEqual(TEXT("end: read back once"), Field->ReadbacksForTest(), 1);
	Field->EnsureCpuCopy();
	TestEqual(TEXT("end: no pages left to the preview"), Field->MapPreviewPagesForTest().Num(), 0);
	Field->UpdateMapPreview();
	TestEqual(TEXT("end: no edges"), ReadMapPreviewForTest(Field->MapPreviewForTest(), true).Num(), 0);
	TestEqual(TEXT("end: no fills"), ReadMapPreviewForTest(Field->MapPreviewForTest(), false).Num(), 0);

	// A 4 m stroke: its pages' tiles, no edges.
	Field->BrushChannel = ECSCityFieldChannel::BuildingStyle;
	Field->BrushStyle = 6;
	Field->BrushRadius = 10.0f;
	Field->PaintDab(FVector2D(6400.0, 200.0));
	Field->UpdateMapPreview();
	const TArray<FIntPoint> FieldPages = Field->MapPreviewPagesForTest();
	TestTrue(TEXT("4 m stroke: its pages"), FieldPages.Num() >= 2);
	const TArray<FString> FieldFills = CSCityFieldBoxTests_Fills(ReadMapPreviewForTest(Field->MapPreviewForTest(), false));
	TestTrue(TEXT("4 m stroke: fills"), FieldFills.Num() > 0);
	TestEqual(TEXT("4 m stroke: the map's own tiles of its pages"), CSCityFieldBoxTests_ListsDiffer(*this, TEXT("4 m fills"), CSCityFieldBoxTests_Tiles(*Field, FieldPages), FieldFills), 0);
	TestEqual(TEXT("4 m stroke: no edges"), ReadMapPreviewForTest(Field->MapPreviewForTest(), true).Num(), 0);
	Field->EndPaintStroke();

	// --- A terrace stroke over more pages than the edges' mesh first had room for (two dabs of 150 m, some 30 pages): it grows, and nothing on
	// its way waits for the render thread, whether through UCSMesh's counted flush or straight (each FlushRenderingCommands tells
	// OnFlushRenderingCommandsStart). Its preview is its pages' step edges still, and no fills.
	Field->EnsureCpuCopy();
	Field->BrushChannel = ECSCityFieldChannel::Terrace;
	Field->BrushRadius = 150.0f;
	const TSharedPtr<FMapPreviewGpu> Gpu = Field->MapPreviewForTest();
	const uint32 RoomBefore = Gpu ? Gpu->AskedEdges : 0u;
	int32 Flushes = 0;
	const FDelegateHandle Counting = FCoreRenderDelegates::OnFlushRenderingCommandsStart.AddLambda([&Flushes]() { Flushes++; });
	const int64 Counted = UCSMesh::GetBlockingFlushCount();
	const FVector2D Far(-40000.0, -40000.0);
	Field->BeginTerraceStroke(FVector(Far, 0.0));
	Field->PaintDab(Far);
	Field->UpdateMapPreview();
	Field->PaintDab(Far + FVector2D(1000.0, 0.0));
	Field->UpdateMapPreview();
	const int64 CountedAfter = UCSMesh::GetBlockingFlushCount();
	FCoreRenderDelegates::OnFlushRenderingCommandsStart.Remove(Counting);
	const uint32 RoomAfter = Field->MapPreviewForTest() ? Field->MapPreviewForTest()->AskedEdges : 0u;
	TestTrue(FString::Printf(TEXT("grow: the edges' mesh grew (%u to %u quads)"), RoomBefore, RoomAfter), RoomAfter > FMath::Max(RoomBefore, MapPreviewFirstQuads));
	TestEqual(TEXT("grow: no flush counted by UCSMesh"), int32(CountedAfter - Counted), 0);
	TestEqual(TEXT("grow: no FlushRenderingCommands at all"), Flushes, 0);
	const TArray<FIntPoint> FarPages = Field->MapPreviewPagesForTest();
	const TArray<FString> FarEdges = CSCityFieldBoxTests_Edges(ReadMapPreviewForTest(Field->MapPreviewForTest(), true), Field->TerraceStep);
	const int32 FarFills = ReadMapPreviewForTest(Field->MapPreviewForTest(), false).Num();
	AddInfo(FString::Printf(TEXT("grow: %d pages, %d edges, %d fills"), FarPages.Num(), FarEdges.Num(), FarFills));
	TestEqual(TEXT("grow: no fills"), FarFills, 0);
	Field->EnsureCpuCopy();
	const TArray<FString> FarStepEdges = CSCityFieldBoxTests_StepEdges(*Field, FarPages);
	TestTrue(TEXT("grow: edges"), FarStepEdges.Num() > 0);
	TestEqual(TEXT("grow: the pages' step edges"), CSCityFieldBoxTests_ListsDiffer(*this, TEXT("grown edges"), FarStepEdges, FarEdges), 0);
	Field->EndPaintStroke();
	Field->EnsureCpuCopy();

	// --- Undo and redo of a stroke painted as the brush paints (a transaction that took the field before its first dab), on a field of its
	// own: it was read back once, at its end; the field's components are those it had; and the next stroke's preview draws.
	if (!GEditor)
	{
		AddWarning(TEXT("No editor: undo not tried."));
		return true;
	}
	ACSCityFieldActor* Fresh = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("undo: a field of its own"), Fresh)) return false;
	TArray<UActorComponent*> Had;
	Fresh->GetComponents(Had);
	Fresh->TerraceStep = 75.0f;
	Fresh->BrushChannel = ECSCityFieldChannel::Terrace;
	Fresh->BrushRadius = 3.0f;
	Fresh->BrushTerraceLevels = 1;
	const FVector2D Away(-20000.0, -20000.0);
	{
		FScopedTransaction Transaction(NSLOCTEXT("CSCityFieldBoxTests", "PreviewStroke", "Paint City Field"));
		Fresh->Modify();
		Fresh->BeginTerraceStroke(FVector(Away, 0.0));
		Fresh->PaintDab(Away);
		Fresh->UpdateMapPreview();
		Fresh->PaintDab(Away + FVector2D(400.0, 0.0));
		Fresh->EndPaintStroke();
	}
	TestEqual(TEXT("undo: the stroke read back once"), Fresh->ReadbacksForTest(), 1);
	auto Same = [&](const TCHAR* What)
	{
		TArray<UActorComponent*> Now;
		Fresh->GetComponents(Now);
		bool bSame = Now.Num() == Had.Num();
		for (UActorComponent* One : Had) bSame &= Now.Contains(One);
		TestTrue(FString::Printf(TEXT("%s: the field's components as they were"), What), bSame);
	};
	TestTrue(TEXT("undo: undone"), GEditor->UndoTransaction());
	Same(TEXT("undo"));
	TestTrue(TEXT("redo: redone"), GEditor->RedoTransaction());
	Same(TEXT("redo"));
	Fresh->BeginTerraceStroke(FVector(Away, 0.0));
	Fresh->PaintDab(Away + FVector2D(0.0, 2000.0));
	Fresh->UpdateMapPreview();
	TestTrue(TEXT("after: the next stroke's preview draws (its edges)"), ReadMapPreviewForTest(Fresh->MapPreviewForTest(), true).Num() > 0);
	Same(TEXT("after"));
	Fresh->EndPaintStroke();
	return true;
}

#endif
